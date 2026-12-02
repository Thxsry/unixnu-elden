/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Phase 2: Monitor-Free Native WCN7861 "Peach" HW2.0 DBS Apple AWDL L2
 * Engine backing XNU `awdl0` (`IFEF_AWDL`).
 * STA-only vdev1 on 2.4GHz Ch 6 (true 2-LMAC DBS concurrent with 5GHz en0 on
 * vdev0; zero WMI_VDEV_TYPE_MONITOR / zero rx_mac_buf_ring touching), dynamic
 * TDLS peer AST for REO Data RX (src=2) + WMI_MGMT_RX (src=0) + WBM-err
 * fallback (src=3), 218B+ spec-valid AWDL MIF keepalive, inbound TLV 0x01 ->
 * IPv6/UDP/mDNS QM query synthesis for Mac->Tablet AirDrop, and 32-slot
 * WMI_MGMT_TX (1400B IPv6 MTU) + 2-slot full-MTU multicast repeater +
 * unicast mDNS QR=1 response duplicate.
 * 100% gated on boot-arg `awdl-probe=1` (0 = completely inert). */
#ifdef NW_AWDL_HOST_TEST
#include <stdint.h>
#include <string.h>
#include "nw_awdl_probe.h"
#else
#include "lx_plat.h"
#include <net/mac80211.h>
#include "core.h"
#include "wmi.h"
#include "dp.h"
#include "dp_tx.h"
#include "dp_peer.h"
#include "peer.h"
#include "wifi7/dp_tx.h"
#include "wifi7/hal_tx.h"
#include "wifi7/hal_desc.h"
#include "nw_abi.h"
#include "nw_awdl_probe.h"
#endif

#define AWDL_SETTLE_MS       4000u
#define AWDL_DARK_DELAY_MS   1500u  /* screenOff >= 1.5s before dark-suspend */
#define AWDL_XFER_GRACE_MS  10000u  /* defer dark-suspend if rx_data/tx_ok within 10s */
#define AWDL_RETRY_DELAY_MS  2000u  /* backoff between transient vdev open retries */
#define AWDL_OPEN_RETRY_MAX     3u
#define AWDL_MIF_GAP_MS        80u
#define AWDL_MCAST_REPS        18u  /* 18 * 15ms = 270ms > 262ms Mac superframe */
#define AWDL_MCAST_GAP_MS      15u
#define AWDL_MCAST_MAX_LEN   1414u
#define AWDL_MCAST_SLOTS        2u
#define AWDL_SREQ_RL_SLOTS     16u
#define AWDL_SREQ_RL_MS      1000u
#define AWDL_SREQ_MAX_PER_FRM   8u
#define AWDL_STAT_TICK_MS    5000u
#define AWDL_STAT_FAST_MS   30000u
#define AWDL_STAT_SLOW_MS   60000u
#define AWDL_TX_SLOTS          32
#define AWDL_MAX_PEERS          8
#define AWDL_DEDUP_SLOTS        8
#define AWDL_CH                 6u
#define AWDL_FREQ            2437u
#define AWDL_OPC             0x51u
#define OUI_AWDL_LE   0x08f21700u /* 00:17:f2:08 LE */

static const uint8_t k_mdns_dst[16] = {
	0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb
};
static const uint8_t k_mdns_mcast_mac[6] = {
	0x33, 0x33, 0x00, 0x00, 0x00, 0xfb
};

/* ---------------- Pure-C AWDL TLV 0x01 / IPv6 / mDNS Helpers ---------------- */

static void awdl_make_eui64_ll(const uint8_t mac[6], uint8_t out_ip6[16])
{
	memset(out_ip6, 0, 16u);
	out_ip6[0] = 0xfeu;
	out_ip6[1] = 0x80u;
	out_ip6[8] = (uint8_t)(mac[0] ^ 0x02u);
	out_ip6[9] = mac[1];
	out_ip6[10] = mac[2];
	out_ip6[11] = 0xffu;
	out_ip6[12] = 0xfeu;
	out_ip6[13] = mac[3];
	out_ip6[14] = mac[4];
	out_ip6[15] = mac[5];
}

/* RFC 8200 Section 8.1 UDPv6 checksum (skips udp[6..7]; maps 0x0000 -> 0xffff). */
static uint16_t awdl_udpv6_checksum(const uint8_t *ip, uint32_t udp_len)
{
	const uint8_t *udp = ip + 40u;
	uint32_t sum = udp_len + 17u, i;
	uint16_t csum;

	for (i = 8u; i < 40u; i += 2u)
		sum += ((uint32_t)ip[i] << 8) | ip[i + 1u];
	for (i = 0u; i + 1u < udp_len; i += 2u) {
		if (i == 6u)
			continue;
		sum += ((uint32_t)udp[i] << 8) | udp[i + 1u];
	}
	if (udp_len & 1u)
		sum += (uint32_t)udp[udp_len - 1u] << 8;
	while (sum >> 16)
		sum = (sum & 0xffffu) + (sum >> 16);
	csum = (uint16_t)(~sum);
	return csum ? csum : 0xffffu;
}

/* Strictly bounds-checked DNS wire name expansion for AWDL D2D fixed pointers:
 *   0xc00c -> ._tcp.local.
 *   0xc011 -> .local.
 *   0xc017 -> ._udp.local.
 * Returns expanded wire name length (including trailing 0x00), or 0 on error. */
static uint32_t awdl_expand_d2d_name(const uint8_t *src, uint32_t src_len,
				     uint8_t *out, uint32_t out_cap,
				     uint32_t *consumed_out)
{
	static const uint8_t k_tcp_local[12] = {
		4, '_', 't', 'c', 'p', 5, 'l', 'o', 'c', 'a', 'l', 0
	};
	static const uint8_t k_local[7] = {
		5, 'l', 'o', 'c', 'a', 'l', 0
	};
	static const uint8_t k_udp_local[12] = {
		4, '_', 'u', 'd', 'p', 5, 'l', 'o', 'c', 'a', 'l', 0
	};
	uint32_t pos = 0u, opos = 0u;
	uint32_t max_out = out_cap < 255u ? out_cap : 255u;
	int done = 0;

	if (!src || !out || !consumed_out || src_len == 0u || max_out < 2u)
		return 0u;
	*consumed_out = 0u;

	while (pos < src_len) {
		uint8_t b = src[pos];
		if (b == 0u) {
			if (opos + 1u > max_out)
				return 0u;
			out[opos++] = 0u;
			pos++;
			done = 1;
			break;
		}
		if ((b & 0xc0u) == 0xc0u) {
			const uint8_t *sfx = (const uint8_t *)0;
			uint32_t slen = 0u;
			uint16_t ptr;

			if (pos + 2u > src_len)
				return 0u;
			ptr = (uint16_t)(((uint16_t)b << 8) | src[pos + 1u]);
			if (ptr == 0xc00cu) {
				sfx = k_tcp_local; slen = sizeof(k_tcp_local);
			} else if (ptr == 0xc011u) {
				sfx = k_local; slen = sizeof(k_local);
			} else if (ptr == 0xc017u) {
				sfx = k_udp_local; slen = sizeof(k_udp_local);
			} else {
				return 0u;
			}
			if (opos + slen > max_out)
				return 0u;
			memcpy(out + opos, sfx, slen);
			opos += slen;
			pos += 2u;
			done = 1;
			break;
		}
		if (b & 0xc0u)
			return 0u;
		if (pos + 1u + (uint32_t)b > src_len || opos + 1u + (uint32_t)b > max_out)
			return 0u;
		for (uint32_t j = 0u; j < (uint32_t)b; j++) {
			if (src[pos + 1u + j] == 0u)
				return 0u;
		}
		memcpy(out + opos, src + pos, 1u + (uint32_t)b);
		opos += 1u + (uint32_t)b;
		pos += 1u + (uint32_t)b;
	}

	if (!done || opos < 2u || out[opos - 1u] != 0u)
		return 0u;
	*consumed_out = pos;
	return opos;
}

static int awdl_parse_d2d_key_tail(const uint8_t *tail, uint32_t rem,
				   uint16_t *out_qtype, uint8_t *out_flags)
{
	uint16_t qt = 0u;
	uint8_t fl = 0u;

	if (rem == 3u) {
		qt = (uint16_t)(((uint16_t)tail[0] << 8) | tail[1]);
		fl = tail[2];
	} else if (rem == 2u) {
		qt = (uint16_t)(((uint16_t)tail[0] << 8) | tail[1]);
	} else if (rem == 1u) {
		qt = tail[0];
	} else {
		return -1;
	}
	if (qt == 0u || qt > 255u)
		return -1;
	*out_qtype = qt;
	if (out_flags)
		*out_flags = fl;
	return 0;
}

/* Parse inbound AWDL TLV 0x01 (NW_AWDL_TLV_SVC_REQ) value payload into an
 * expanded RFC 1035 wire QNAME + QTYPE + flags. Strictly bounds-checked.
 * Supports:
 *   1) Apple 4B header (req_offset=0 LE, req_length LE) + D2D key
 *      (exact wire inverse of nw_awdl_encode_tlv_svc_req)
 *   2) u16 LE len-prefixed name + rr_type [+ flags] (TLV 0x02 twin)
 *   3) Unprefixed D2D key (<name> <be16 qtype> <u8 flags>) */
static int awdl_parse_tlv_svc_req(const uint8_t *val, uint32_t val_len,
				  uint8_t *out_qname, uint32_t out_cap,
				  uint32_t *out_qname_len,
				  uint16_t *out_qtype, uint8_t *out_flags)
{
	uint32_t qlen = 0u, consumed = 0u;
	uint16_t qt = 0u;
	uint8_t fl = 0u;

	if (!val || !out_qname || !out_qname_len || !out_qtype || val_len < 4u || out_cap < 2u)
		return -1;
	*out_qname_len = 0u;
	*out_qtype = 0u;
	if (out_flags)
		*out_flags = 0u;

	/* Format 1: u16 req_offset (must be 0) + u16 req_length + D2D key */
	if (val_len >= 7u && nw_awdl_rd16_le(val) == 0u) {
		uint16_t req_len = nw_awdl_rd16_le(val + 2u);
		if (req_len == 0u || (4u + (uint32_t)req_len <= val_len)) {
			const uint8_t *key = val + 4u;
			uint32_t klen = req_len ? (uint32_t)req_len : (val_len - 4u);
			qlen = awdl_expand_d2d_name(key, klen, out_qname, out_cap, &consumed);
			if (qlen > 0u && consumed < klen &&
			    awdl_parse_d2d_key_tail(key + consumed, klen - consumed, &qt, &fl) == 0) {
				*out_qname_len = qlen;
				*out_qtype = qt;
				if (out_flags)
					*out_flags = fl;
				return 0;
			}
		}
		return -1;
	}

	/* Format 2: u16 LE name_len_plus_1 / key_len prefix + compressed name + qtype */
	if (val_len >= 5u) {
		uint16_t plen = nw_awdl_rd16_le(val);
		if (plen >= 2u && 2u + (uint32_t)plen <= val_len) {
			qlen = awdl_expand_d2d_name(val + 2u, plen, out_qname, out_cap, &consumed);
			if (qlen > 0u) {
				uint32_t inside_rem = (uint32_t)plen - consumed;
				uint32_t after_rem = val_len - (2u + (uint32_t)plen);
				int ok = -1;

				if (inside_rem >= 1u && inside_rem <= 3u) {
					ok = awdl_parse_d2d_key_tail(val + 2u + consumed, inside_rem, &qt, &fl);
					if (ok == 0 && inside_rem < 3u && after_rem >= 1u)
						fl = val[2u + plen];
				} else if (inside_rem == 0u && after_rem >= 1u && after_rem <= 3u) {
					if (after_rem >= 2u && val[2u + plen] == 0u) {
						ok = awdl_parse_d2d_key_tail(val + 2u + plen, after_rem, &qt, &fl);
					} else {
						qt = val[2u + plen];
						fl = after_rem >= 2u ? val[2u + plen + 1u] : 0u;
						ok = (qt >= 1u && qt <= 255u) ? 0 : -1;
					}
				}
				if (ok == 0) {
					*out_qname_len = qlen;
					*out_qtype = qt;
					if (out_flags)
						*out_flags = fl;
					return 0;
				}
			}
		}
	}

	/* Format 3: Direct unprefixed D2D key (<name> <be16 qtype> <u8 flags>) */
	qlen = awdl_expand_d2d_name(val, val_len, out_qname, out_cap, &consumed);
	if (qlen > 0u && consumed < val_len &&
	    awdl_parse_d2d_key_tail(val + consumed, val_len - consumed, &qt, &fl) == 0) {
		*out_qname_len = qlen;
		*out_qtype = qt;
		if (out_flags)
			*out_flags = fl;
		return 0;
	}

	return -1;
}

/* Synthesize a valid RFC 6762 IPv6/UDP/mDNS QM (QU=0) query from a peer's
 * MAC + parsed QNAME/QTYPE for injection into XNU awdl0. Returns IPv6 packet
 * length (64 + qname_len <= 319), or 0 on invalid inputs. */
static uint32_t awdl_synth_mdns_query(const uint8_t peer_mac[6],
				      const uint8_t *qname, uint32_t qname_len,
				      uint16_t qtype,
				      uint8_t *out_ip6, uint32_t out_cap)
{
	uint32_t dns_len, udp_len, total_len;
	uint8_t *udp, *dns;
	uint16_t csum;

	if (!peer_mac || !qname || !out_ip6 || qname_len < 2u || qname_len > 255u || qtype == 0u)
		return 0u;
	dns_len = 12u + qname_len + 4u;
	udp_len = 8u + dns_len;
	total_len = 40u + udp_len;
	if (total_len > out_cap)
		return 0u;

	/* IPv6 header (40B) */
	memset(out_ip6, 0, 40u);
	out_ip6[0] = 0x60u;
	out_ip6[4] = (uint8_t)(udp_len >> 8);
	out_ip6[5] = (uint8_t)(udp_len & 0xffu);
	out_ip6[6] = 17u;   /* IPPROTO_UDP */
	out_ip6[7] = 255u;  /* RFC 6762 mDNS Hop Limit = 255 */
	awdl_make_eui64_ll(peer_mac, out_ip6 + 8u);
	memcpy(out_ip6 + 24u, k_mdns_dst, 16u);

	/* UDP header (8B) */
	udp = out_ip6 + 40u;
	udp[0] = (uint8_t)(5353u >> 8);
	udp[1] = (uint8_t)(5353u & 0xffu);
	udp[2] = (uint8_t)(5353u >> 8);
	udp[3] = (uint8_t)(5353u & 0xffu);
	udp[4] = (uint8_t)(udp_len >> 8);
	udp[5] = (uint8_t)(udp_len & 0xffu);
	udp[6] = 0u;
	udp[7] = 0u;

	/* mDNS header (12B) + 1 QM Question (QU=0, QCLASS=0x0001) */
	dns = udp + 8u;
	memset(dns, 0, 12u);
	dns[5] = 1u; /* QDCOUNT = 1 */
	memcpy(dns + 12u, qname, qname_len);
	dns[12u + qname_len] = (uint8_t)(qtype >> 8);
	dns[12u + qname_len + 1u] = (uint8_t)(qtype & 0xffu);
	dns[12u + qname_len + 2u] = 0x00u; /* QU=0 (QM) */
	dns[12u + qname_len + 3u] = 0x01u; /* QCLASS=IN */

	csum = awdl_udpv6_checksum(out_ip6, udp_len);
	udp[6] = (uint8_t)(csum >> 8);
	udp[7] = (uint8_t)(csum & 0xffu);
	return total_len;
}

/* RFC 6762 Section 5.4: set the QU (unicast-response) bit on outbound IPv6 mDNS
 * queries sent over awdl0 so peers reply unicast directly to our link-local MAC
 * (received at 100% reliability via WCN7861 STA+TDLS REO unicast path). */
static void awdl_patch_mdns_qu(uint8_t *ip, uint32_t ip_len)
{
	uint8_t *udp, *dns;
	uint32_t udp_len, dns_len, pos, i;
	uint16_t dport, qd, csum;
	int changed = 0;

	if (ip_len < 60u || (ip[0] >> 4) != 6u || ip[6] != 17u)
		return;
	if (memcmp(ip + 24u, k_mdns_dst, 16u) != 0)
		return;
	udp = ip + 40u;
	dport = (uint16_t)(((uint16_t)udp[2] << 8) | udp[3]);
	udp_len = (uint32_t)(((uint32_t)udp[4] << 8) | udp[5]);
	if (dport != 5353u || udp_len < 20u || 40u + udp_len > ip_len)
		return;
	dns = udp + 8u;
	dns_len = udp_len - 8u;
	if (dns[2] & 0x80u)
		return;
	qd = (uint16_t)(((uint16_t)dns[4] << 8) | dns[5]);
	if (!qd || qd > 16u)
		return;
	pos = 12u;
	for (i = 0u; i < qd; i++) {
		while (pos < dns_len) {
			uint8_t l = dns[pos];
			if (l == 0u) { pos++; break; }
			if ((l & 0xc0u) == 0xc0u) { pos += 2u; break; }
			if (l & 0xc0u) return;
			pos += 1u + (uint32_t)l;
		}
		if (pos + 4u > dns_len)
			return;
		if (!(dns[pos + 2u] & 0x80u)) {
			dns[pos + 2u] |= 0x80u;
			changed = 1;
		}
		pos += 4u;
	}
	if (changed) {
		csum = awdl_udpv6_checksum(ip, udp_len);
		udp[6] = (uint8_t)(csum >> 8);
		udp[7] = (uint8_t)(csum & 0xffu);
	}
}

/* Return 1 iff IPv6 payload is an outbound multicast mDNS QR=1 response
 * (dst == ff02::fb, dport == 5353, (dns[2] & 0x80) != 0). */
static int awdl_is_mdns_mcast_resp(const uint8_t *ip, uint32_t ip_len)
{
	const uint8_t *udp, *dns;
	uint32_t udp_len;
	uint16_t dport;

	if (!ip || ip_len < 60u || (ip[0] >> 4) != 6u || ip[6] != 17u)
		return 0;
	if (memcmp(ip + 24u, k_mdns_dst, 16u) != 0)
		return 0;
	udp = ip + 40u;
	dport = (uint16_t)(((uint16_t)udp[2] << 8) | udp[3]);
	udp_len = (uint32_t)(((uint32_t)udp[4] << 8) | udp[5]);
	if (dport != 5353u || udp_len < 20u || 40u + udp_len > ip_len)
		return 0;
	dns = udp + 8u;
	return (dns[2] & 0x80u) != 0u ? 1 : 0;
}

/* Rewrite an outbound multicast mDNS QR=1 response in-place into a unicast
 * duplicate addressed to fe80::eui64(peer_mac):5353 with fresh RFC 8200 UDPv6 csum. */
static int awdl_rewrite_mdns_ucast_ip6(uint8_t *ip, uint32_t ip_len, const uint8_t peer_mac[6])
{
	uint8_t *udp;
	uint32_t udp_len;
	uint16_t csum;

	if (!peer_mac || !awdl_is_mdns_mcast_resp(ip, ip_len))
		return -1;
	udp = ip + 40u;
	udp_len = (uint32_t)(((uint32_t)udp[4] << 8) | udp[5]);
	awdl_make_eui64_ll(peer_mac, ip + 24u);
	csum = awdl_udpv6_checksum(ip, udp_len);
	udp[6] = (uint8_t)(csum >> 8);
	udp[7] = (uint8_t)(csum & 0xffu);
	return 0;
}

/* Select a slot in the 2-slot multicast repeater while protecting in-flight
 * mDNS QR=1 responses from being overwritten by ND/MLD/query packets. */
static int awdl_select_mcast_slot(const uint8_t rem[AWDL_MCAST_SLOTS],
				  const uint8_t is_resp[AWDL_MCAST_SLOTS],
				  uint8_t new_is_resp)
{
	if (!rem[0]) return 0;
	if (!rem[1]) return 1;
	if (!is_resp[0]) return 0;
	if (!is_resp[1]) return 1;
	if (new_is_resp)
		return rem[0] <= rem[1] ? 0 : 1;
	return -1; /* Both slots hold active mDNS QR=1 responses; protect them. */
}

static int awdl_should_log_stat(uint64_t now, uint64_t up_ms, uint64_t last_stat_ms, int changed)
{
	if ((now - up_ms) < AWDL_STAT_FAST_MS)
		return 1;
	if (changed)
		return 1;
	return (now - last_stat_ms) >= AWDL_STAT_SLOW_MS ? 1 : 0;
}

/* ---------------- Pure-C AWDL Dark-Suspend & S2Idle PM State Machine ---------------- */

enum { AS_OFF = 0, AS_SETTLE, AS_OPEN, AS_ACTIVE, AS_SUSPENDED, AS_ERR };

/* Suspend hold reason bitmask (awdl0 resumes only when susp_mask == 0). */
#define AWDL_SUSP_DARK  (1u << 0) /* display is off (screenOff == 1) */
#define AWDL_SUSP_PM    (1u << 1) /* S2Idle WoW/M3 system sleep */

/* Allocated FW/DP resource bitmask in awdl_pm_state.vfl (exact reverse teardown). */
#define VFL_CREATED     (1u << 0)
#define VFL_TX_ATTACHED (1u << 1)
#define VFL_BSSID_DP    (1u << 2)
#define VFL_BSSID_PEER  (1u << 3)
#define VFL_STARTED     (1u << 4)
#define VFL_UP          (1u << 5)

enum {
	AWDL_ACT_NONE = 0,
	AWDL_ACT_TEARDOWN_DARK,
	AWDL_ACT_TEARDOWN_PM,
	AWDL_ACT_RESUME_OPEN
};

struct awdl_pm_state {
	uint8_t  st;            /* AS_OFF .. AS_ERR */
	uint8_t  vfl;           /* VFL_* bitmask of allocated FW/DP resources */
	uint8_t  dark_screen;   /* 1 while display is off (screenOff == 1) */
	uint8_t  susp_mask;     /* AWDL_SUSP_DARK | AWDL_SUSP_PM */
	uint8_t  has_xfer;      /* 1 once AirDrop rx_data or tx_ok observed while active */
	uint8_t  pm_pending;    /* 1 when pre-WoW PM suspend requested teardown */
	uint8_t  open_retries;  /* consecutive transient vdev_up_one failures */
	uint8_t  busy;          /* mirrors nw_awdl_probe_busy */
	uint64_t dark_since;    /* ms timestamp when dark_screen transitioned 0->1 */
	uint64_t last_xfer_ms;  /* ms timestamp of most recent rx_data / tx_ok */
};

static int awdl_should_dark_suspend(const struct awdl_pm_state *pm, uint64_t now)
{
	if (!pm || !pm->dark_screen)
		return 0;
	if (now < pm->dark_since || (now - pm->dark_since) < AWDL_DARK_DELAY_MS)
		return 0;
	if (pm->has_xfer) {
		if (now < pm->last_xfer_ms || (now - pm->last_xfer_ms) < AWDL_XFER_GRACE_MS)
			return 0;
	}
	return 1;
}

static void awdl_pm_enable(struct awdl_pm_state *pm)
{
	if (!pm || pm->st != AS_OFF)
		return;
	pm->st = AS_SETTLE;
	pm->busy = 1u;
}

static void awdl_pm_note_xfer(struct awdl_pm_state *pm, uint64_t now)
{
	if (!pm || pm->st != AS_ACTIVE)
		return;
	pm->has_xfer = 1u;
	pm->last_xfer_ms = now;
}

static void awdl_pm_on_screen_off(struct awdl_pm_state *pm, uint64_t now)
{
	if (!pm || pm->st == AS_OFF || pm->st == AS_ERR)
		return;
	if (!pm->dark_screen) {
		pm->dark_screen = 1u;
		pm->dark_since = now;
	}
	if (pm->st == AS_SUSPENDED) {
		pm->susp_mask |= AWDL_SUSP_DARK;
		pm->busy = 0u;
	}
}

static int awdl_pm_on_screen_on(struct awdl_pm_state *pm)
{
	if (!pm || pm->st == AS_OFF || pm->st == AS_ERR)
		return AWDL_ACT_NONE;
	pm->dark_screen = 0u;
	pm->dark_since = 0u;
	pm->susp_mask &= (uint8_t)~AWDL_SUSP_DARK;
	if (pm->st == AS_SUSPENDED && pm->susp_mask == 0u) {
		pm->st = AS_OPEN;
		pm->open_retries = 0u;
		pm->busy = 1u;
		return AWDL_ACT_RESUME_OPEN;
	}
	return AWDL_ACT_NONE;
}

static void awdl_pm_request_pm_suspend(struct awdl_pm_state *pm)
{
	if (!pm || pm->st == AS_OFF || pm->st == AS_ERR)
		return;
	pm->susp_mask |= AWDL_SUSP_PM;
	if (pm->dark_screen)
		pm->susp_mask |= AWDL_SUSP_DARK;
	if (pm->st == AS_SUSPENDED && !pm->vfl) {
		pm->pm_pending = 0u;
		pm->busy = 0u;
		return;
	}
	pm->pm_pending = 1u;
}

static int awdl_pm_commit_suspend(struct awdl_pm_state *pm, uint8_t reason)
{
	int was_suspended, need_teardown;

	if (!pm || pm->st == AS_OFF || pm->st == AS_ERR)
		return AWDL_ACT_NONE;
	pm->susp_mask |= reason;
	if (reason & AWDL_SUSP_PM)
		pm->pm_pending = 0u;
	if (pm->dark_screen)
		pm->susp_mask |= AWDL_SUSP_DARK;
	was_suspended = (pm->st == AS_SUSPENDED);
	need_teardown = (pm->vfl != 0u);
	pm->st = AS_SUSPENDED;
	pm->busy = 0u;
	if (was_suspended && !need_teardown)
		return AWDL_ACT_NONE;
	return (reason & AWDL_SUSP_PM) ? AWDL_ACT_TEARDOWN_PM : AWDL_ACT_TEARDOWN_DARK;
}

static int awdl_pm_on_pm_resume(struct awdl_pm_state *pm)
{
	if (!pm || pm->st == AS_OFF || pm->st == AS_ERR)
		return AWDL_ACT_NONE;
	pm->pm_pending = 0u;
	pm->susp_mask &= (uint8_t)~AWDL_SUSP_PM;
	if (pm->st != AS_SUSPENDED)
		return AWDL_ACT_NONE;
	if (pm->dark_screen) {
		/* Keep awdl0 suspended across dark/watchdog S2Idle wakes until screenOff == 0. */
		pm->susp_mask |= AWDL_SUSP_DARK;
		pm->busy = 0u;
		return AWDL_ACT_NONE;
	}
	if (pm->susp_mask == 0u) {
		pm->st = AS_OPEN;
		pm->open_retries = 0u;
		pm->busy = 1u;
		return AWDL_ACT_RESUME_OPEN;
	}
	return AWDL_ACT_NONE;
}

static int awdl_pm_step_check(const struct awdl_pm_state *pm, uint64_t now)
{
	if (!pm || pm->st == AS_OFF || pm->st == AS_ERR || pm->st == AS_SUSPENDED)
		return AWDL_ACT_NONE;
	if (pm->pm_pending)
		return AWDL_ACT_TEARDOWN_PM;
	if (pm->st == AS_ACTIVE) {
		if (awdl_should_dark_suspend(pm, now))
			return AWDL_ACT_TEARDOWN_DARK;
	} else if (pm->dark_screen) {
		if (pm->st == AS_OPEN || awdl_should_dark_suspend(pm, now))
			return AWDL_ACT_TEARDOWN_DARK;
	}
	return AWDL_ACT_NONE;
}

#ifndef NW_AWDL_HOST_TEST

struct u16p { u16 v; } __packed;
struct u32p { u32 v; } __packed;
struct mac6p { u32 lo; u16 hi; } __packed;

static inline u16 rd16(const void *p) { return ((const struct u16p *)p)->v; }
static inline u32 rd32(const void *p) { return ((const struct u32p *)p)->v; }
static inline void wr32(void *p, u32 v) { ((struct u32p *)p)->v = v; }
static inline int eq6(const void *a, const void *b)
{
	const struct mac6p *x = a, *y = b;
	return x->lo == y->lo && x->hi == y->hi;
}

static const u8 k_bssid[6] = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };
static const u8 k_llc[8]   = { 0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00 };

static const struct ath12k_wmi_vdev_create_arg k_carg = {
	.mbssid_flags = WMI_VDEV_MBSSID_FLAGS_NON_MBSSID_AP,
	.if_stats_id = ATH12K_INVAL_VDEV_STATS_ID,
	.chains = { { 2, 2 }, { 2, 2 } },
};

static const struct wmi_vdev_start_req_arg k_sarg = {
	.max_power = 20, .max_reg_power = 20,
	.pref_tx_streams = 2, .pref_rx_streams = 2,
	.punct_bitmap = ~0u, .bcn_intval = 100, .dtim_period = 1,
	.ssid = (u8 *)"awdl", .ssid_len = 4, .hidden_ssid = true,
	.mbssid_flags = WMI_VDEV_MBSSID_FLAGS_NON_MBSSID_AP,
};

static const struct ath12k_wmi_peer_assoc_arg k_pa = {
	.peer_new_assoc = 1, .peer_associd = 1, .peer_nss = 1,
	.peer_listen_intval = 100,
	.is_wme_set = true, .qos_flag = true, .auth_flag = true, .is_assoc = true,
	.peer_legacy_rates = { .num_rates = 8, .rates = { 12, 18, 24, 36, 48, 72, 96, 108 } },
};

/* Spec-valid 218B Apple AWDL MIF (subtype=0x03, Ch 6 OpClass 0x51, HT Cap 0x07, DataPathState 0x0c) */
static const u8 k_mif_tpl[218] = {
	0xd0, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0, 0, 0, 0, 0, 0, 0x00, 0x25, 0x00, 0xff, 0x94, 0x73, 0x10, 0,
	0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x03, 0x00, 0, 0, 0, 0, 0, 0, 0, 0,
	/* [40..115] TLV 0x04 SyncParams (len=73, enc=3 OpClass) */
	0x04, 73, 0, AWDL_CH, 0, 0, AWDL_CH, 0, 16, 0, 110, 0, 0, 0x18, 16, 0, 16, 0, 14, 0,
	3, 3, 3, 3, 0, 0, 0, 0, 0, 0, 4, 0, 1, 0, 0, 0,
	15, 3, 0, 3, 0xff, 0xff,
	AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC,
	AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC,
	AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC,
	AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC,
	0, 0,
	/* [116..139] TLV 0x05 ElectionParams (len=21) */
	0x05, 21, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	60, 0, 0, 0, 60, 0, 0, 0, 0, 0,
	/* [140..183] TLV 0x12 ChanSeq (len=41, enc=3 OpClass) */
	0x12, 41, 0, 15, 3, 0, 3, 0xff, 0xff,
	AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC,
	AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC,
	AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC,
	AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC, AWDL_CH, AWDL_OPC,
	0, 0, 0,
	/* [184..194] TLV 0x07 HT Capabilities (len=8 -> have HTorVHT:1) */
	0x07, 8, 0, 0x00, 0x00, 0xce, 0x11, 0x1b, 0xff, 0x00, 0x00,
	/* [195..212] TLV 0x0c DataPathState (len=15 -> country CN, social Ch 6 only) */
	0x0c, 15, 0, 0x24, 0x8f, 'C', 'N', 0, 0x01, 0x00,
	0, 0, 0, 0, 0, 0, 0x00, 0x00,
	/* [213..217] TLV 0x15 Version (len=2) */
	0x15, 2, 0, 0x42, 0x01,
};

struct awdl_sreq_rl {
	u32 hash;
	u64 last_ms;
};

struct awdl_mcast_slot {
	u8  eth[AWDL_MCAST_MAX_LEN];
	u16 len;
	u8  rem;
	u8  is_mdns_resp;
	u64 next_ms;
};

/* Heap-allocated state (0B static __DATA): 2-slot full-MTU multicast repeater,
 * TX slot timestamps, and per-(peer, qname, qtype) TLV 0x01 rate-limit table. */
struct awdl_heap {
	struct awdl_mcast_slot mcast[AWDL_MCAST_SLOTS];
	u16 mgmt_ts[AWDL_TX_SLOTS];
	struct awdl_sreq_rl sreq_rl[AWDL_SREQ_RL_SLOTS];
	u8  sreq_rl_idx;
};

u8 nw_awdl_probe_busy;

struct awdl_ctx {
	struct awdl_pm_state pm;
	u8 vdev_type, mgmt_cnt, peer_cnt, peer_dirty, peer_ast_pending, peer_ast_added, dedup_idx, last_peers, sreq_logged;
	u16 seq, svc_update_ind;
	int vdev_id;
	u64 deadline, next_mif, next_stat, last_act_fwd, up_ms, last_stat_ms;
	u8 mac[6];
	u8 peers[AWDL_MAX_PEERS][6];
	u32 dedup_sa[AWDL_DEDUP_SLOTS];
	u16 dedup_sc[AWDL_DEDUP_SLOTS];
	u32 mgmt_id[AWDL_TX_SLOTS];
	u8  mgmt_used[AWDL_TX_SLOTS];
	u32 rx_act, rx_data, rx_s0, rx_s2, rx_s3, tx_ok, tx_err;
	u32 last_rx, last_tx_ok, last_tx_err;
	struct ath12k *ar;
	const struct nw_awdl_ops *ops;
	struct awdl_heap *heap; /* heap-allocated via kzalloc (0B static __DATA) */
	spinlock_t svc_lock;
	struct nw_awdl_svc_entry *svc_tbl; /* heap-allocated on demand (0B static __DATA) */

	union {
		struct ieee80211_vif vif;
		u8 raw[sizeof(struct ieee80211_vif) + sizeof(struct ath12k_vif)];
	} v __aligned(8);

	union {
		struct ath12k_wmi_vdev_create_arg carg;
		struct wmi_vdev_start_req_arg sarg;
		struct ath12k_wmi_peer_assoc_arg pa;
		struct ath12k_wmi_vdev_up_params up;
		struct ath12k_dp_peer_create_params dpp;
		struct ath12k_wmi_peer_create_arg pc;
	} u;
};

static struct awdl_ctx g_a;

void nw_wifi_awdl_probe_set(int enabled)
{
	struct awdl_ctx *p = &g_a;

	asm("" : "+r"(p));
	if (enabled == NW_AWDL_CMD_SCREEN_OFF) {
		awdl_pm_on_screen_off(&p->pm, lx_plat ? lx_now_ms() : 0u);
		nw_awdl_probe_busy = p->pm.busy;
		return;
	}
	if (enabled == NW_AWDL_CMD_SCREEN_ON) {
		int act = awdl_pm_on_screen_on(&p->pm);
		nw_awdl_probe_busy = p->pm.busy;
		if (act == AWDL_ACT_RESUME_OPEN)
			lx_log(6, "ELDEN-AWDL-PROBE: dark-resume");
		return;
	}
	if (enabled == NW_AWDL_CMD_PM_SUSPEND) {
		awdl_pm_request_pm_suspend(&p->pm);
		nw_awdl_probe_busy = p->pm.busy;
		return;
	}
	if (enabled == NW_AWDL_CMD_PM_RESUME) {
		int act = awdl_pm_on_pm_resume(&p->pm);
		nw_awdl_probe_busy = p->pm.busy;
		if (act == AWDL_ACT_RESUME_OPEN)
			lx_log(6, "ELDEN-AWDL-PROBE: dark-resume");
		return;
	}
	if (enabled > 0) {
		awdl_pm_enable(&p->pm);
		nw_awdl_probe_busy = p->pm.busy;
	}
}

void nw_wifi_awdl_set_ops(const struct nw_awdl_ops *ops)
{
	g_a.ops = ops;
}

int nw_wifi_awdl_service_req(uint8_t is_remove, const uint8_t *data, uint32_t data_len)
{
	struct awdl_ctx *p = &g_a;
	struct nw_awdl_svc_entry *tbl, *fresh = NULL;
	uint8_t op = 0;
	const uint8_t *key = NULL, *val = NULL;
	uint16_t klen = 0, vlen = 0;
	uint32_t i;

	asm("" : "+r"(p));
	if (nw_awdl_parse_ioc120_payload(data, data_len, &op, &key, &klen, &val, &vlen) != 0)
		return -EINVAL;
	if (!is_remove && op == 2u && vlen == 0u)
		return -EINVAL;

	if (data_len == 0u) {
		lx_shared_spin_lock(&p->svc_lock);
		if (p->svc_tbl) {
			memset(p->svc_tbl, 0, NW_AWDL_SVC_MAX_ENTRIES * sizeof(*p->svc_tbl));
			p->svc_update_ind++;
		}
		lx_shared_spin_unlock(&p->svc_lock);
		if (p->pm.st == AS_ACTIVE)
			p->next_mif = 0;
		return 0;
	}

	if (!__atomic_load_n(&p->svc_tbl, __ATOMIC_ACQUIRE)) {
		if (is_remove)
			return 0;
		fresh = kzalloc(NW_AWDL_SVC_MAX_ENTRIES * sizeof(*fresh), GFP_KERNEL);
		if (!fresh)
			return -ENOMEM;
	}

	lx_shared_spin_lock(&p->svc_lock);
	if (fresh) {
		if (!p->svc_tbl) {
			__atomic_store_n(&p->svc_tbl, fresh, __ATOMIC_RELEASE);
			fresh = NULL;
		}
	}
	tbl = p->svc_tbl;
	if (tbl) {
		int match = -1, free_idx = -1;
		for (i = 0u; i < NW_AWDL_SVC_MAX_ENTRIES; i++) {
			if (tbl[i].used) {
				if (tbl[i].op == op && tbl[i].key_len == klen &&
				    memcmp(tbl[i].key, key, klen) == 0) {
					match = (int)i;
					break;
				}
			} else if (free_idx < 0) {
				free_idx = (int)i;
			}
		}
		if (is_remove) {
			if (match >= 0) {
				memset(&tbl[match], 0, sizeof(tbl[match]));
				p->svc_update_ind++;
			}
		} else {
			int dst = match >= 0 ? match :
				  (free_idx >= 0 ? free_idx : (int)(p->svc_update_ind % NW_AWDL_SVC_MAX_ENTRIES));
			memset(&tbl[dst], 0, sizeof(tbl[dst]));
			tbl[dst].used = 1u;
			tbl[dst].op = op;
			tbl[dst].key_len = klen;
			tbl[dst].val_len = vlen;
			memcpy(tbl[dst].key, key, klen);
			if (vlen && val)
				memcpy(tbl[dst].val, val, vlen);
			p->svc_update_ind++;
		}
	}
	lx_shared_spin_unlock(&p->svc_lock);
	if (fresh)
		kfree(fresh);
	if (p->pm.st == AS_ACTIVE)
		p->next_mif = 0;
	return 0;
}

static noinline int wait_c(struct completion *c)
{
	return wait_for_completion_timeout(c, 3 * HZ) != 0;
}

bool nw_awdl_probe_owns_vdev(u32 vdev_id)
{
	struct awdl_ctx *p = &g_a;

	asm("" : "+r"(p));
	return p->pm.vfl && p->vdev_id >= 0 && vdev_id == (u32)p->vdev_id;
}

static void note_peer(struct awdl_ctx *p, const u8 *mac)
{
	int i;
	if (eq6(mac, p->mac) || eq6(mac, k_bssid)) return;
	for (i = 0; i < p->peer_cnt; i++)
		if (eq6(p->peers[i], mac)) return;
	if (p->peer_cnt >= AWDL_MAX_PEERS) return;
	i = p->peer_cnt++;
	memcpy(p->peers[i], mac, 6);
	p->peer_dirty |= (u8)(1u << i);
	p->peer_ast_pending |= (u8)(1u << i);
}

static bool awdl_sreq_allow(struct awdl_heap *h, const u8 peer[6],
			    const u8 *qname, u32 qname_len, u16 qtype, u64 now)
{
	u32 hash = 2166136261u, i;
	int empty = -1;

	for (i = 0u; i < 6u; i++) { hash ^= peer[i]; hash *= 16777619u; }
	for (i = 0u; i < qname_len; i++) { hash ^= qname[i]; hash *= 16777619u; }
	hash ^= (u8)(qtype >> 8); hash *= 16777619u;
	hash ^= (u8)(qtype & 0xffu); hash *= 16777619u;
	if (!hash) hash = 1u;

	for (i = 0u; i < AWDL_SREQ_RL_SLOTS; i++) {
		if (h->sreq_rl[i].hash == hash) {
			if (now - h->sreq_rl[i].last_ms < AWDL_SREQ_RL_MS)
				return false;
			h->sreq_rl[i].last_ms = now;
			return true;
		}
		if (empty < 0 && h->sreq_rl[i].hash == 0u)
			empty = (int)i;
	}
	i = (empty >= 0) ? (u32)empty : ((u32)(h->sreq_rl_idx++) & (AWDL_SREQ_RL_SLOTS - 1u));
	h->sreq_rl[i].hash = hash;
	h->sreq_rl[i].last_ms = now;
	return true;
}

static noinline void awdl_handle_svc_req_frame(struct awdl_ctx *p, const u8 *d, u32 len)
{
	u32 off = 40u, injected = 0u;
	u64 now = lx_now_ms();
	u8 qname[256];
	u8 synth_ip6[320];

	while (off + 3u <= len && injected < AWDL_SREQ_MAX_PER_FRM) {
		u8 t = d[off];
		u16 tl = nw_awdl_rd16_le(d + off + 1u);
		if (off + 3u + (u32)tl > len)
			break;
		if (t == NW_AWDL_TLV_SVC_REQ && tl >= 4u) {
			u32 qname_len = 0u;
			u16 qtype = 0u;
			u8 flags = 0u;
			if (awdl_parse_tlv_svc_req(d + off + 3u, tl, qname, sizeof(qname),
						   &qname_len, &qtype, &flags) == 0 &&
			    awdl_sreq_allow(p->heap, d + 10, qname, qname_len, qtype, now)) {
				u32 synth_len = awdl_synth_mdns_query(d + 10, qname, qname_len, qtype,
								      synth_ip6, sizeof(synth_ip6));
				if (synth_len > 0u) {
					p->ops->on_rx(k_mdns_mcast_mac, d + 10, synth_ip6, synth_len);
					injected++;
					if (p->sreq_logged < 8u) {
						p->sreq_logged++;
						lx_log(6, "ELDEN-AWDL-PROBE: SREQ->mDNS peer=%02x:%02x:%02x:%02x:%02x:%02x qt=%u fl=%u len=%u",
						       d[10], d[11], d[12], d[13], d[14], d[15],
						       (unsigned)qtype, (unsigned)flags, (unsigned)synth_len);
					}
				}
			}
		}
		off += 3u + (u32)tl;
	}
}

bool nw_awdl_probe_rx(u8 src, const u8 *d, u32 len, u32 freq, s32 sig)
{
	struct awdl_ctx *p = &g_a;
	u16 fc;

	(void)freq;
	(void)sig;
	asm("" : "+r"(p));
	if (!p->pm.vfl || !d || len < 24) return false;
	fc = rd16(d);

	if (len >= 32 && (fc & 0xfc) == 0xd0 && d[24] == 0x7f && rd32(d + 25) == OUI_AWDL_LE) {
		int has_svc = 0;
		if (p->pm.st != AS_ACTIVE || eq6(d + 10, p->mac)) return true;
		if (src == 0) p->rx_s0++;
		else if (src == 2) p->rx_s2++;
		else if (src == 3) p->rx_s3++;
		p->rx_act++;
		note_peer(p, d + 10);
		if (len > 40u)
			has_svc = nw_awdl_frame_has_svc_tlv(d, len);
		if (src == 0 && has_svc && eq6(d + 16, k_bssid) && p->ops && p->ops->on_rx && p->heap)
			awdl_handle_svc_req_frame(p, d, len);
		if (p->ops && p->ops->on_action_rx) {
			u64 now = lx_now_ms();
			if (has_svc || (now - p->last_act_fwd >= 1000u)) {
				if (!has_svc)
					p->last_act_fwd = now;
				p->ops->on_action_rx(d + 10, d + 16, d + 24, len - 24u);
			}
		}
		return true;
	}

	if ((fc & 0x0c) == 0x08 && len >= 42 && eq6(d + 16, k_bssid)) {
		if (p->pm.st != AS_ACTIVE || eq6(d + 10, p->mac)) return true;
		if (src == 0) p->rx_s0++;
		else if (src == 2) p->rx_s2++;
		else if (src == 3) p->rx_s3++;
		if (eq6(d + 4, p->mac) || (d[4] & 1)) {
			u32 sa_lo = rd32(d + 10), off;
			u16 sc = rd16(d + 22);
			int i;
			for (i = 0; i < AWDL_DEDUP_SLOTS; i++)
				if (p->dedup_sc[i] == sc && p->dedup_sa[i] == sa_lo) return true;
			i = (p->dedup_idx++) & (AWDL_DEDUP_SLOTS - 1);
			p->dedup_sa[i] = sa_lo; p->dedup_sc[i] = sc;
			for (off = 24; off <= 30 && off + 56 <= len; off += 2) {
				if (!memcmp(d + off, k_llc, 8) && d[off + 14] == 0x86 && d[off + 15] == 0xdd) {
					const u8 *ip = d + off + 16;
					u32 ip_len = 40u + (((u32)ip[4] << 8) | ip[5]);
					if ((ip[0] >> 4) == 6 && ip_len <= 1480u && off + 16 + ip_len <= len) {
						p->rx_data++;
						awdl_pm_note_xfer(&p->pm, lx_now_ms());
						note_peer(p, d + 10);
						if (p->ops && p->ops->on_rx)
							p->ops->on_rx(d + 4, d + 10, ip, ip_len);
					}
					break;
				}
			}
		}
		return true;
	}
	return false;
}

bool nw_awdl_probe_mgmt_compl(u32 desc_id, u32 status, u32 ack_rssi)
{
	struct awdl_ctx *p = &g_a;
	int i;

	(void)ack_rssi;
	asm("" : "+r"(p));
	if (!p->mgmt_cnt) return false;
	for (i = 0; i < AWDL_TX_SLOTS; i++) {
		if (p->mgmt_used[i] && p->mgmt_id[i] == desc_id) {
			u8 k = p->mgmt_used[i];
			p->mgmt_used[i] = 0; p->mgmt_cnt--;
			if (k == 2) {
				if (!status) {
					p->tx_ok++;
					awdl_pm_note_xfer(&p->pm, lx_now_ms());
				} else {
					p->tx_err++;
				}
			}
			return true;
		}
	}
	return false;
}

bool nw_awdl_probe_dp_compl(struct sk_buff *msdu,
			    struct hal_wbm_completion_ring_tx *tx_st,
			    struct hal_tx_status *ts)
{
	(void)msdu; (void)tx_st; (void)ts;
	return false;
}

static noinline void vdev_down_all(struct awdl_ctx *p);

static noinline int vdev_up_try(struct ath12k *ar, u32 vtype)
{
	struct awdl_ctx *p = &g_a;
	struct ath12k_base *ab = ar->ab;
	struct ath12k_vif *ahvif;
	struct ath12k_link_vif *arvif;
	struct ath12k_dp_link_vif *dlv;
	int rc, vid;

	asm("" : "+r"(p));
	if (!ab->free_vdev_map) return -ENOSPC;
	vid = __ffs64(ab->free_vdev_map);
	ahvif = ath12k_vif_to_ahvif(&p->v.vif);
	arvif = &ahvif->deflink;
	memset(&p->v, 0, sizeof(p->v));
	p->vdev_id = vid;
	p->vdev_type = (u8)vtype;
	p->v.vif.type = (vtype == WMI_VDEV_TYPE_IBSS) ? NL80211_IFTYPE_ADHOC : NL80211_IFTYPE_STATION;
	memcpy(p->v.vif.addr, p->mac, 6);
	ahvif->ah = ar->ah; ahvif->vif = &p->v.vif; ahvif->vdev_type = vtype;
	arvif->ahvif = ahvif; arvif->ar = ar; arvif->vdev_id = vid;
	memcpy(arvif->bssid, k_bssid, 6);
	INIT_LIST_HEAD(&arvif->list);
	ahvif->link[0] = (struct ath12k_link_vif __rcu *)arvif;

	p->u.carg = k_carg;
	p->u.carg.if_id = vid;
	p->u.carg.type = vtype;
	p->u.carg.pdev_id = ar->pdev->pdev_id;
	if ((rc = ath12k_wmi_vdev_create(ar, p->mac, &p->u.carg))) goto out;
	p->pm.vfl = VFL_CREATED;
	ar->allocated_vdev_map |= 1ULL << vid; ab->free_vdev_map &= ~(1ULL << vid);
	ar->num_created_vdevs++;

	dlv = ath12k_dp_vif_to_dp_link_vif(&ahvif->dp_vif, 0);
	dlv->vdev_id = vid; dlv->lmac_id = ar->lmac_id; dlv->pdev_idx = ar->pdev_idx; dlv->bank_id = DP_INVALID_BANK_ID;
	ahvif->dp_vif.tx_encap_type = HAL_TCL_ENCAP_TYPE_NATIVE_WIFI;
	(void)ath12k_wmi_vdev_set_param_cmd(ar, vid, WMI_VDEV_PARAM_TX_ENCAP_TYPE, ATH12K_HW_TXRX_NATIVE_WIFI);
	(void)ath12k_wmi_vdev_set_param_cmd(ar, vid, WMI_VDEV_PARAM_RX_DECAP_TYPE, ATH12K_HW_TXRX_NATIVE_WIFI);
	(void)ath12k_wmi_vdev_set_param_cmd(ar, vid, WMI_VDEV_PARAM_DROP_UNENCRY, 0);
	(void)ath12k_wmi_vdev_set_param_cmd(ar, vid, WMI_VDEV_PARAM_MCAST_INDICATE, 1);
	(void)ath12k_wmi_vdev_set_param_cmd(ar, vid, WMI_VDEV_PARAM_RX_FILTER, 0);
	(void)ath12k_wmi_vdev_set_param_cmd(ar, vid, WMI_VDEV_PARAM_ROAM_FW_OFFLOAD, 0);
	(void)ath12k_wmi_vdev_set_param_cmd(ar, vid, WMI_VDEV_PARAM_BMISS_COUNT_MAX, 0xffffffffu);
	(void)ath12k_wmi_vdev_set_param_cmd(ar, vid, WMI_VDEV_PARAM_BMISS_FIRST_BCNT, 0xffffffffu);
	(void)ath12k_wmi_vdev_set_param_cmd(ar, vid, WMI_VDEV_PARAM_BMISS_FINAL_BCNT, 0xffffffffu);
	ath12k_dp_vdev_tx_attach(ar, arvif);
	p->pm.vfl |= VFL_TX_ATTACHED;
	memset(&p->u, 0, sizeof(p->u.dpp));
	if ((rc = ath12k_dp_peer_create(&ar->ah->dp_hw, (u8 *)k_bssid, &p->u.dpp))) goto out;
	p->pm.vfl |= VFL_BSSID_DP;
	memset(&p->u, 0, sizeof(p->u.pc));
	p->u.pc.vdev_id = vid; p->u.pc.peer_addr = k_bssid;
	if ((rc = ath12k_peer_create(ar, arvif, NULL, &p->u.pc))) goto out;
	p->pm.vfl |= VFL_BSSID_PEER;

	p->u.sarg = k_sarg;
	p->u.sarg.vdev_id = vid; p->u.sarg.freq = p->u.sarg.band_center_freq1 = AWDL_FREQ;
	p->u.sarg.mode = MODE_11G;
	reinit_completion(&ar->vdev_setup_done);
	if ((rc = ath12k_wmi_vdev_start(ar, &p->u.sarg, false))) goto out;
	if (!wait_c(&ar->vdev_setup_done) || ar->last_wmi_vdev_start_status) { rc = -EIO; goto out; }
	p->pm.vfl |= VFL_STARTED;

	p->u.pa = k_pa;
	p->u.pa.vdev_id = vid; p->u.pa.peer_phymode = MODE_11G;
	memcpy(p->u.pa.peer_mac, k_bssid, 6);
	(void)ath12k_wmi_send_peer_assoc_cmd(ar, &p->u.pa);
	(void)ath12k_wmi_set_peer_param(ar, k_bssid, vid, WMI_PEER_AUTHORIZE, 1);

	memset(&p->u, 0, sizeof(p->u.up));
	p->u.up.vdev_id = vid; p->u.up.bssid = k_bssid; p->u.up.aid = (vtype == WMI_VDEV_TYPE_IBSS) ? 0 : 1;
	if ((rc = ath12k_wmi_vdev_up(ar, &p->u.up))) goto out;
	p->pm.vfl |= VFL_UP;
out:
	lx_log(6, "ELDEN-AWDL-PROBE: OPEN id=%d type=%u rc=%d", vid, vtype, rc);
	return rc;
}

static noinline int vdev_up_one(struct ath12k *ar)
{
	/* WCN7861 Peach HW2.0 asserts FW on WMI_VDEV_TYPE_IBSS peer_assoc; use STA vdev1 (2-LMAC DBS). */
	return vdev_up_try(ar, WMI_VDEV_TYPE_STA);
}

static noinline void reap_slot(struct awdl_ctx *p, int slot)
{
	struct ath12k *ar = p->ar;
	struct sk_buff *skb;
	int num_mgmt;

	spin_lock_bh(&ar->txmgmt_idr_lock);
	skb = idr_remove(&ar->txmgmt_idr, p->mgmt_id[slot]);
	spin_unlock_bh(&ar->txmgmt_idr_lock);
	p->mgmt_used[slot] = 0;
	if (p->mgmt_cnt > 0)
		p->mgmt_cnt--;
	if (skb) {
		dma_unmap_single(ar->ab->dev, ATH12K_SKB_CB(skb)->paddr, skb->len, DMA_TO_DEVICE);
		dev_kfree_skb_any(skb);
		num_mgmt = atomic_dec_if_positive(&ar->num_pending_mgmt_tx);
		if (num_mgmt == 0)
			wake_up(&ar->txmgmt_empty_waitq);
	}
}

/* Symmetric teardown of AWDL STA VDEV + TDLS peer ASTs (caller holds wiphy_lock).
 * Tears down vdev1 FIRST so firmware flushes in-flight WMI_MGMT_TX frames cleanly
 * before any uncompleted mgmt_id slots are reaped (zero DMA UAF, zero pending leaks). */
static noinline void vdev_down_all(struct awdl_ctx *p)
{
	struct ath12k *ar = p->ar;
	struct ath12k_base *ab;
	int i;

	if (!ar || !ar->ab) return;
	ab = ar->ab;
	if (p->heap) {
		for (i = 0; i < (int)AWDL_MCAST_SLOTS; i++) {
			p->heap->mcast[i].rem = 0;
			p->heap->mcast[i].len = 0;
			p->heap->mcast[i].is_mdns_resp = 0;
			p->heap->mcast[i].next_ms = 0;
		}
		memset(p->heap->sreq_rl, 0, sizeof(p->heap->sreq_rl));
		p->heap->sreq_rl_idx = 0;
	}
	memset(p->dedup_sa, 0, sizeof(p->dedup_sa));
	memset(p->dedup_sc, 0, sizeof(p->dedup_sc));
	p->dedup_idx = 0;
	p->pm.has_xfer = 0;
	p->pm.last_xfer_ms = 0;

	if (p->pm.vfl) {
		int vid = p->vdev_id;
		u8 vfl = p->pm.vfl;
		struct ath12k_vif *ahvif = ath12k_vif_to_ahvif(&p->v.vif);
		struct ath12k_dp_link_vif *dlv = ath12k_dp_vif_to_dp_link_vif(&ahvif->dp_vif, 0);
		if (vid >= 0) {
			if (vfl & VFL_UP)
				(void)ath12k_wmi_vdev_down(ar, vid);
			if (vfl & VFL_STARTED) {
				reinit_completion(&ar->vdev_setup_done);
				if (!ath12k_wmi_vdev_stop(ar, vid))
					(void)wait_c(&ar->vdev_setup_done);
			}
			for (i = 0; i < AWDL_MAX_PEERS; i++) {
				if (p->peer_ast_added & (1u << i)) {
					(void)ath12k_peer_delete(ar, vid, p->peers[i]);
					ath12k_dp_peer_delete(&ar->ah->dp_hw, p->peers[i], NULL);
				}
			}
			p->peer_ast_added = 0;
			p->peer_ast_pending = 0;
			p->peer_cnt = 0;
			p->peer_dirty = 0;
			if (vfl & VFL_BSSID_PEER)
				(void)ath12k_peer_delete(ar, vid, (u8 *)k_bssid);
			if (vfl & VFL_BSSID_DP)
				ath12k_dp_peer_delete(&ar->ah->dp_hw, (u8 *)k_bssid, NULL);
			if ((vfl & VFL_TX_ATTACHED) && dlv->bank_id != DP_INVALID_BANK_ID) {
				ath12k_dp_tx_put_bank_profile(ath12k_ab_to_dp(ab), dlv->bank_id);
				dlv->bank_id = DP_INVALID_BANK_ID;
			}
			if (vfl & VFL_CREATED) {
				reinit_completion(&ar->vdev_delete_done);
				if (!ath12k_wmi_vdev_delete(ar, vid))
					(void)wait_c(&ar->vdev_delete_done);
				ar->allocated_vdev_map &= ~(1ULL << vid);
				ab->free_vdev_map |= 1ULL << vid;
				if (ar->num_created_vdevs > 0) ar->num_created_vdevs--;
			}
			p->vdev_id = -1;
		}
		p->pm.vfl = 0;
	}
	p->peer_ast_added = 0;
	p->peer_ast_pending = 0;

	/* Drain in-flight WMI_MGMT_TX completions flushed by vdev_stop/vdev_delete, then
	 * reap any remaining slots so ar->num_pending_mgmt_tx never leaks into WoW suspend. */
	if (p->mgmt_cnt) {
		u64 drain_end = lx_now_ms() + 20u;
		while (p->mgmt_cnt && lx_now_ms() < drain_end) {
			if (!lx_pump())
				lx_idle(1);
		}
		for (i = 0; i < AWDL_TX_SLOTS; i++)
			if (p->mgmt_used[i])
				reap_slot(p, i);
	}
	(void)lx_pump();
	lx_log(6, "ELDEN-AWDL-PROBE: AWDL-DOWN map=%llx v=%u",
	       (unsigned long long)ab->free_vdev_map, ar->num_created_vdevs);
}

void nw_awdl_probe_suspend(struct ieee80211_hw *hw)
{
	struct awdl_ctx *p = &g_a;
	int act;

	asm("" : "+r"(p));
	act = awdl_pm_commit_suspend(&p->pm, AWDL_SUSP_PM);
	nw_awdl_probe_busy = p->pm.busy;
	if (act == AWDL_ACT_NONE)
		return;
	if (p->pm.vfl && hw)
		vdev_down_all(p);
	lx_log(6, "ELDEN-AWDL-PROBE: dark-suspend reason=pm rx=%u tx=%u", p->rx_data, p->tx_ok);
}

void nw_awdl_probe_resume(void)
{
	struct awdl_ctx *p = &g_a;
	int act;

	asm("" : "+r"(p));
	act = awdl_pm_on_pm_resume(&p->pm);
	nw_awdl_probe_busy = p->pm.busy;
	if (act == AWDL_ACT_RESUME_OPEN)
		lx_log(6, "ELDEN-AWDL-PROBE: dark-resume");
}

static int wmi_tx_frame(struct awdl_ctx *p, u8 kind, struct sk_buff *skb)
{
	struct ath12k *ar = p->ar;
	struct ath12k_link_vif *arvif = &ath12k_vif_to_ahvif(&p->v.vif)->deflink;
	dma_addr_t pa;
	int slot = -1, i, bid = -1, rc = -ENOMEM;

	for (i = 0; i < AWDL_TX_SLOTS; i++)
		if (!p->mgmt_used[i]) { slot = i; break; }
	if (slot < 0) { dev_kfree_skb_any(skb); return -EBUSY; }

	memset(IEEE80211_SKB_CB(skb), 0, sizeof(struct ieee80211_tx_info));
	IEEE80211_SKB_CB(skb)->flags = IEEE80211_TX_CTL_NO_ACK;
	ATH12K_SKB_CB(skb)->vif = &p->v.vif;

	pa = dma_map_single(ar->ab->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (!dma_mapping_error(ar->ab->dev, pa)) {
		ATH12K_SKB_CB(skb)->paddr = pa;
		spin_lock_bh(&ar->txmgmt_idr_lock);
		bid = idr_alloc(&ar->txmgmt_idr, skb, 0, ATH12K_TX_MGMT_NUM_PENDING_MAX, GFP_ATOMIC);
		spin_unlock_bh(&ar->txmgmt_idr_lock);
		if (bid >= 0) {
			atomic_inc(&ar->num_pending_mgmt_tx);
			p->mgmt_id[slot] = (u32)bid; p->mgmt_used[slot] = kind; p->mgmt_cnt++;
			if (p->heap) p->heap->mgmt_ts[slot] = (u16)lx_now_ms();
			rc = ath12k_wmi_mgmt_send(arvif, (u32)bid, skb);
			if (rc) { reap_slot(p, slot); return rc; }
			return 0;
		}
		dma_unmap_single(ar->ab->dev, pa, skb->len, DMA_TO_DEVICE);
	}
	dev_kfree_skb_any(skb);
	return rc;
}

static int tx_eth_once(struct awdl_ctx *p, const u8 *eth, u32 eth_len, const u8 *ucast_peer)
{
	struct sk_buff *skb;
	u8 *b;
	u16 sn = (++p->seq) & 0x0fffu;
	bool has_svc = !eth && (__atomic_load_n(&p->svc_tbl, __ATOMIC_ACQUIRE) != NULL);
	u32 alloc_len = eth ? (42u + (eth_len - 14u)) : (has_svc ? NW_AWDL_MIF_MAX_LEN : (u32)sizeof(k_mif_tpl));
	u32 flen = eth ? (42u + (eth_len - 14u)) : (u32)sizeof(k_mif_tpl);

	skb = dev_alloc_skb(alloc_len + 64u);
	if (!skb) return -ENOMEM;
	skb_reserve(skb, 32);
	b = skb_put(skb, flen);
	if (eth) {
		memset(b, 0, 42);
		b[0] = 0x88;
		memcpy(b + 4, ucast_peer ? ucast_peer : eth, 6);
		memcpy(b + 10, p->mac, 6);
		memcpy(b + 16, k_bssid, 6);
		memcpy(b + 26, k_llc, 8);
		wr32(b + 34, 0x00000403u | ((u32)sn << 16));
		b[40] = 0x86; b[41] = 0xdd;
		memcpy(b + 42, eth + 14, eth_len - 14u);
		if (ucast_peer) {
			if (awdl_rewrite_mdns_ucast_ip6(b + 42, eth_len - 14u, ucast_peer) != 0) {
				dev_kfree_skb_any(skb);
				return -EINVAL;
			}
		} else {
			awdl_patch_mdns_qu(b + 42, eth_len - 14u);
		}
	} else {
		u32 ts = (u32)(lx_now_ms() * 1000u);
		memcpy(b, k_mif_tpl, sizeof(k_mif_tpl));
		memcpy(b + 10, p->mac, 6);
		memcpy(b + 64, p->mac, 6);
		memcpy(b + 124, p->mac, 6);
		memcpy(b + 205, p->mac, 6);
		wr32(b + 32, ts); wr32(b + 36, ts);
		if (has_svc) {
			u32 extra = 0;
			lx_shared_spin_lock(&p->svc_lock);
			if (p->svc_tbl)
				extra = nw_awdl_encode_svc_tlvs(b + sizeof(k_mif_tpl),
								NW_AWDL_MIF_MAX_LEN - (u32)sizeof(k_mif_tpl),
								p->svc_tbl, NW_AWDL_SVC_MAX_ENTRIES,
								p->svc_update_ind);
			lx_shared_spin_unlock(&p->svc_lock);
			if (extra)
				(void)skb_put(skb, extra);
		}
	}
	b[22] = (u8)(sn << 4); b[23] = (u8)(sn >> 4);
	return wmi_tx_frame(p, eth ? 2 : 1, skb);
}

int nw_wifi_awdl_tx_eth(const u8 *eth, u32 eth_len)
{
	struct awdl_ctx *p = &g_a;
	int rc, is_mdns_resp;

	asm("" : "+r"(p));
	if (p->pm.st != AS_ACTIVE || !p->ar || !eth || eth_len < 54u || eth_len > 1414u)
		return -EINVAL;
	if (eth[12] != 0x86 || eth[13] != 0xdd)
		return 0;
	is_mdns_resp = (eth[0] & 1u) ? awdl_is_mdns_mcast_resp(eth + 14u, eth_len - 14u) : 0;
	rc = tx_eth_once(p, eth, eth_len, NULL);
	if (!rc && (eth[0] & 1u) && p->heap && eth_len <= AWDL_MCAST_MAX_LEN) {
		u8 rems[AWDL_MCAST_SLOTS] = { p->heap->mcast[0].rem, p->heap->mcast[1].rem };
		u8 resps[AWDL_MCAST_SLOTS] = { p->heap->mcast[0].is_mdns_resp, p->heap->mcast[1].is_mdns_resp };
		int slot = awdl_select_mcast_slot(rems, resps, (u8)is_mdns_resp);
		if (slot >= 0) {
			struct awdl_mcast_slot *ms = &p->heap->mcast[slot];
			memcpy(ms->eth, eth, eth_len);
			ms->len = (u16)eth_len;
			ms->rem = AWDL_MCAST_REPS;
			ms->is_mdns_resp = (u8)is_mdns_resp;
			ms->next_ms = lx_now_ms() + AWDL_MCAST_GAP_MS;
		}
	}
	if (!rc && is_mdns_resp) {
		int i;
		for (i = 0; i < p->peer_cnt; i++) {
			if (p->mgmt_cnt >= AWDL_TX_SLOTS - 4)
				break;
			(void)tx_eth_once(p, eth, eth_len, p->peers[i]);
		}
	}
	return rc;
}

void nw_awdl_probe_step(struct ieee80211_hw *hw)
{
	struct awdl_ctx *p = &g_a;
	struct ath12k *ar;
	u64 now;
	int pm_act;

	asm("" : "+r"(p));
	if (p->pm.st == AS_OFF || p->pm.st == AS_ERR || p->pm.st == AS_SUSPENDED ||
	    !hw || !hw->priv || nw_wifi_stats.stage < 4)
		return;
	ar = ath12k_ah_to_ar(hw->priv, 0);
	if (!ar || !ar->ab || !ar->wmi || !ar->wmi->wmi_ab) return;
	now = lx_now_ms();

	/* Check screen-off dark-suspend (>= 1.5s & >= 10s AirDrop xfer idle) and pre-WoW PM teardown. */
	pm_act = awdl_pm_step_check(&p->pm, now);
	if (pm_act == AWDL_ACT_TEARDOWN_DARK || pm_act == AWDL_ACT_TEARDOWN_PM) {
		u8 reason = (pm_act == AWDL_ACT_TEARDOWN_PM) ? AWDL_SUSP_PM : AWDL_SUSP_DARK;
		if (p->pm.vfl) {
			if (mutex_is_locked(&hw->wiphy->mtx))
				return;
			wiphy_lock(hw->wiphy);
			(void)awdl_pm_commit_suspend(&p->pm, reason);
			nw_awdl_probe_busy = p->pm.busy;
			vdev_down_all(p);
			wiphy_unlock(hw->wiphy);
			lx_log(6, "ELDEN-AWDL-PROBE: dark-suspend reason=%s rx=%u tx=%u",
			       (pm_act == AWDL_ACT_TEARDOWN_PM) ? "pm" : "screen-off",
			       p->rx_data, p->tx_ok);
		} else {
			(void)awdl_pm_commit_suspend(&p->pm, reason);
			nw_awdl_probe_busy = p->pm.busy;
			lx_log(6, "ELDEN-AWDL-PROBE: dark-suspend reason=%s idle=1",
			       (pm_act == AWDL_ACT_TEARDOWN_PM) ? "pm" : "screen-off");
		}
		return;
	}

	if (p->pm.st == AS_ACTIVE) {
		int i;
		struct nw_wifi_status st;
		nw_wifi_status_get(&st);
		if ((st.state == NW_STA_OFF || !(ar->allocated_vdev_map & 1ULL) ||
		     (st.state >= NW_STA_AUTH && st.state < NW_STA_UP)) &&
		    !mutex_is_locked(&hw->wiphy->mtx)) {
			wiphy_lock(hw->wiphy);
			p->pm.st = AS_SETTLE;
			p->pm.busy = 0u;
			nw_awdl_probe_busy = 0u;
			vdev_down_all(p);
			wiphy_unlock(hw->wiphy);
			p->deadline = 0;
			return;
		}
		if (p->mgmt_cnt && p->heap) {
			for (i = 0; i < AWDL_TX_SLOTS; i++)
				if (p->mgmt_used[i] && (u16)((u16)now - p->heap->mgmt_ts[i]) > 1500u) {
					reap_slot(p, i); p->tx_err++;
				}
		}
		if (p->peer_ast_pending && p->pm.vfl && p->vdev_id >= 0 &&
		    ar->scan.state == ATH12K_SCAN_IDLE && !mutex_is_locked(&hw->wiphy->mtx)) {
			struct ath12k_vif *ahvif = ath12k_vif_to_ahvif(&p->v.vif);
			u8 pend = p->peer_ast_pending;
			p->peer_ast_pending = 0;
			wiphy_lock(hw->wiphy);
			for (i = 0; i < AWDL_MAX_PEERS; i++) {
				u8 *pmac;
				int rc;
				if (!(pend & (1u << i)) || (p->peer_ast_added & (1u << i)))
					continue;
				pmac = p->peers[i];
				memset(&p->u, 0, sizeof(p->u.dpp));
				rc = ath12k_dp_peer_create(&ar->ah->dp_hw, pmac, &p->u.dpp);
				if (!rc) {
					memset(&p->u, 0, sizeof(p->u.pc));
					p->u.pc.vdev_id = p->vdev_id;
					p->u.pc.peer_addr = pmac;
					p->u.pc.peer_type = (p->vdev_type == WMI_VDEV_TYPE_IBSS) ? WMI_PEER_TYPE_DEFAULT : WMI_PEER_TYPE_TDLS;
					rc = ath12k_peer_create(ar, &ahvif->deflink, NULL, &p->u.pc);
					if (!rc) {
						p->u.pa = k_pa;
						p->u.pa.vdev_id = p->vdev_id;
						p->u.pa.peer_associd = (u32)(i + 2);
						p->u.pa.peer_phymode = MODE_11G;
						memcpy(p->u.pa.peer_mac, pmac, 6);
						(void)ath12k_wmi_send_peer_assoc_cmd(ar, &p->u.pa);
						(void)ath12k_wmi_set_peer_param(ar, pmac, p->vdev_id, WMI_PEER_AUTHORIZE, 1);
						p->peer_ast_added |= (u8)(1u << i);
					} else {
						ath12k_dp_peer_delete(&ar->ah->dp_hw, pmac, NULL);
					}
				}
				lx_log(6, "ELDEN-AWDL-PROBE: PEER-AST mac=%02x:%02x:%02x:%02x:%02x:%02x rc=%d",
				       pmac[0], pmac[1], pmac[2], pmac[3], pmac[4], pmac[5], rc);
			}
			wiphy_unlock(hw->wiphy);
		}
		if (p->peer_dirty && p->ops && p->ops->on_peer) {
			u8 dm = p->peer_dirty;
			p->peer_dirty = 0;
			for (i = 0; i < AWDL_MAX_PEERS; i++)
				if (dm & (1u << i)) p->ops->on_peer(p->peers[i]);
		}
		if (ar->scan.state == ATH12K_SCAN_IDLE) {
			if (p->ops && p->ops->pull_tx) p->ops->pull_tx();
			if (p->heap) {
				for (i = 0; i < (int)AWDL_MCAST_SLOTS; i++) {
					struct awdl_mcast_slot *ms = &p->heap->mcast[i];
					if (ms->rem && now >= ms->next_ms && p->mgmt_cnt < AWDL_TX_SLOTS - 2) {
						ms->rem--;
						ms->next_ms = now + AWDL_MCAST_GAP_MS;
						(void)tx_eth_once(p, ms->eth, ms->len, NULL);
					}
				}
			}
			if (now >= p->next_mif) {
				p->next_mif = now + AWDL_MIF_GAP_MS;
				(void)tx_eth_once(p, NULL, 0, NULL);
			}
		}
		if (now >= p->next_stat) {
			int changed = (p->peer_cnt != p->last_peers) ||
				      (p->rx_data != p->last_rx) ||
				      (p->tx_ok != p->last_tx_ok) ||
				      (p->tx_err != p->last_tx_err);
			p->next_stat = now + AWDL_STAT_TICK_MS;
			if (awdl_should_log_stat(now, p->up_ms, p->last_stat_ms, changed)) {
				p->last_stat_ms = now;
				p->last_peers = p->peer_cnt;
				p->last_rx = p->rx_data;
				p->last_tx_ok = p->tx_ok;
				p->last_tx_err = p->tx_err;
				lx_log(6, "ELDEN-AWDL-PROBE: MGMT-TX-COMPL stat peers=%u act=%u rx=%u s=%u/%u/%u tx=%u/%u mc=%u",
				       p->peer_cnt, p->rx_act, p->rx_data, p->rx_s0, p->rx_s2, p->rx_s3, p->tx_ok, p->tx_err, p->mgmt_cnt);
			}
		}
		return;
	}

	if (ar->scan.state != ATH12K_SCAN_IDLE || mutex_is_locked(&hw->wiphy->mtx)) return;

	if (p->pm.st == AS_SETTLE) {
		struct nw_wifi_status st;
		nw_wifi_status_get(&st);
		if (st.state == NW_STA_OFF || !(ar->allocated_vdev_map & 1ULL) ||
		    (st.state >= NW_STA_AUTH && st.state < NW_STA_UP)) {
			p->deadline = 0;
			p->pm.busy = 0u;
			nw_awdl_probe_busy = 0u;
			return;
		}
		if (p->pm.dark_screen)
			return;
		if (!p->deadline) { p->deadline = now + AWDL_SETTLE_MS; return; }
		if (now < p->deadline) return;
		p->pm.st = AS_OPEN;
		p->pm.busy = 1u;
		nw_awdl_probe_busy = 1u;
		return;
	}

	if (p->pm.st == AS_OPEN) {
		struct nw_wifi_status st;
		nw_wifi_status_get(&st);
		if (st.state == NW_STA_OFF || !(ar->allocated_vdev_map & 1ULL) ||
		    (st.state >= NW_STA_AUTH && st.state < NW_STA_UP)) {
			p->pm.st = AS_SETTLE;
			p->deadline = 0;
			p->pm.busy = 0u;
			nw_awdl_probe_busy = 0u;
			return;
		}
		p->ar = ar;
		memcpy(p->mac, ar->mac_addr, 6);
		p->mac[0] = (u8)((p->mac[0] | 0x02u) & ~0x01u);
		p->mac[5] ^= 0x01u;
		if (!p->heap) p->heap = kzalloc(sizeof(*p->heap), GFP_KERNEL);
		wiphy_lock(hw->wiphy);
		if (vdev_up_one(ar)) {
			vdev_down_all(p);
			wiphy_unlock(hw->wiphy);
			if (++p->pm.open_retries < AWDL_OPEN_RETRY_MAX) {
				p->pm.st = AS_SETTLE;
				p->deadline = now + AWDL_RETRY_DELAY_MS;
				p->pm.busy = 0u;
				nw_awdl_probe_busy = 0u;
			} else {
				p->pm.st = AS_ERR;
				p->pm.busy = 0u;
				nw_awdl_probe_busy = 0u;
			}
			return;
		}
		wiphy_unlock(hw->wiphy);
		p->pm.open_retries = 0u;
		p->up_ms = now;
		p->last_stat_ms = now;
		p->last_peers = p->peer_cnt;
		p->last_rx = p->rx_data;
		p->last_tx_ok = p->tx_ok;
		p->last_tx_err = p->tx_err;
		p->next_mif = now; p->next_stat = now + AWDL_STAT_TICK_MS;
		p->pm.st = AS_ACTIVE;
		p->pm.busy = 1u;
		nw_awdl_probe_busy = 1u;
		lx_log(6, "ELDEN-AWDL-PROBE: AWDL-UP mac=%02x:%02x:%02x:%02x:%02x:%02x ch=%u",
		       p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5], AWDL_CH);
		if (p->ops && p->ops->on_start) p->ops->on_start(p->mac);
	}
}

#endif /* !NW_AWDL_HOST_TEST */

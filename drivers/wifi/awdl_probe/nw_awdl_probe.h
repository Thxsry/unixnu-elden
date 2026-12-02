/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef NW_AWDL_PROBE_H
#define NW_AWDL_PROBE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nw_awdl_ops {
	void (*on_start)(const uint8_t mac[6]);
	void (*on_peer)(const uint8_t mac[6]);
	void (*on_rx)(const uint8_t da[6], const uint8_t sa[6], const uint8_t *ip6, uint32_t ip6_len);
	void (*pull_tx)(void);
	void (*on_action_rx)(const uint8_t sa[6], const uint8_t bssid[6], const uint8_t *body, uint32_t body_len);
};

extern uint8_t nw_awdl_probe_busy;
/* Control commands for nw_wifi_awdl_probe_set(int cmd):
 *   0                      : disabled (inert)
 *   1                      : enable AWDL engine (awdl-probe=1)
 *   NW_AWDL_CMD_SCREEN_OFF : display turned off (arm 1.5s / 10s-xfer dark-suspend)
 *   NW_AWDL_CMD_SCREEN_ON  : display turned on (cancel holdoff / immediate resume)
 *   NW_AWDL_CMD_PM_SUSPEND : S2Idle pre-WoW suspend request (synchronous teardown)
 *   NW_AWDL_CMD_PM_RESUME  : release PM hold (stays dark-suspended if screenOff) */
#define NW_AWDL_CMD_SCREEN_OFF 0x100
#define NW_AWDL_CMD_SCREEN_ON  0x101
#define NW_AWDL_CMD_PM_SUSPEND 0x102
#define NW_AWDL_CMD_PM_RESUME  0x103
void nw_wifi_awdl_probe_set(int enabled);
void nw_wifi_awdl_set_ops(const struct nw_awdl_ops *ops);
int nw_wifi_awdl_tx_eth(const uint8_t *eth, uint32_t eth_len);
int nw_wifi_awdl_service_req(uint8_t is_remove, const uint8_t *data, uint32_t data_len);

/* Pure-C wire AWDL Service TLV + IOUC 48B circular event ring helpers
 * (shared by nw_awdl_probe.c, WifiNet.cpp, and host unit test test_awdl_tlv.c). */
#define NW_AWDL_SVC_MAX_ENTRIES   8u
#define NW_AWDL_SVC_KEY_MAX     128u
#define NW_AWDL_SVC_VAL_MAX     256u
#define NW_AWDL_MIF_MAX_LEN    1200u
#define NW_AWDL_TLV_SVC_REQ     0x01u
#define NW_AWDL_TLV_SVC_RESP    0x02u
#define NW_AWDL_TLV_SVC_PARAM   0x06u
#define NW_AWDL_RING_STATE_VALID 0x57u /* 'W' */
#define NW_AWDL_RING_STATE_PAD   0x50u /* 'P' */
#define NW_AWDL_RING_MAX_PAYLOAD 0xff0u

struct nw_awdl_svc_entry {
	uint8_t  used;
	uint8_t  op;       /* 1 = Browse (TLV 0x01), 2 = Advertise (TLV 0x02) */
	uint16_t key_len;
	uint16_t val_len;
	uint8_t  key[NW_AWDL_SVC_KEY_MAX];
	uint8_t  val[NW_AWDL_SVC_VAL_MAX];
};

struct nw_awdl_ring_meta {
	uint32_t read_off;
	uint32_t write_off;
};

struct nw_awdl_ring_hdr {
	uint32_t state;       /* +0x00: 0x57 ('W') valid; 0x50 ('P') 4B skip-to-wrap pad */
	uint16_t flags;       /* +0x04: 0 */
	uint16_t seq;         /* +0x06: monotonic counter */
	uint64_t ts_sec;      /* +0x08 */
	uint64_t ts_usec;     /* +0x10 */
	uint16_t payload_len; /* +0x18: <= 0xff0 */
	uint16_t padding;     /* +0x1a: 0..3 so (0x30 + payload_len + padding) % 4 == 0 */
	uint32_t event_code;  /* +0x1c: APPLE80211_M_* */
	char     ifname[16];  /* +0x20: "awdl0\0" or "en0\0" */
};

static inline uint16_t nw_awdl_rd16_le(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline void nw_awdl_wr16_le(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)(v >> 8);
}

static inline int nw_awdl_parse_ioc120_payload(const uint8_t *data, uint32_t data_len,
					       uint8_t *out_op,
					       const uint8_t **out_key, uint16_t *out_key_len,
					       const uint8_t **out_val, uint16_t *out_val_len)
{
	uint8_t op;
	uint16_t klen, vlen;

	if (!out_op || !out_key || !out_key_len || !out_val || !out_val_len)
		return -1;
	*out_op = 0u;
	*out_key = (const uint8_t *)0;
	*out_key_len = 0u;
	*out_val = (const uint8_t *)0;
	*out_val_len = 0u;
	if (data_len == 0u)
		return 0;
	if (!data)
		return -1;
	op = data[0];
	if (op == 1u) {
		if (data_len < 7u)
			return -1;
		klen = nw_awdl_rd16_le(data + 1u);
		if (klen == 0u || klen > NW_AWDL_SVC_KEY_MAX || 7u + (uint32_t)klen > data_len)
			return -1;
		*out_op = 1u;
		*out_key = data + 7u;
		*out_key_len = klen;
		return 0;
	}
	if (op == 2u) {
		if (data_len < 9u)
			return -1;
		klen = nw_awdl_rd16_le(data + 1u);
		vlen = nw_awdl_rd16_le(data + 3u);
		if (klen < 4u || klen > NW_AWDL_SVC_KEY_MAX || vlen > NW_AWDL_SVC_VAL_MAX)
			return -1;
		if (9u + (uint32_t)klen + (uint32_t)vlen > data_len)
			return -1;
		*out_op = 2u;
		*out_key = data + 5u;
		*out_key_len = klen;
		*out_val = vlen ? (data + 9u + klen) : (const uint8_t *)0;
		*out_val_len = vlen;
		return 0;
	}
	return -1;
}

static inline uint32_t nw_awdl_encode_tlv_svc_param(uint8_t *dst, uint32_t cap, uint16_t svc_update_ind)
{
	if (!dst || cap < 12u)
		return 0u;
	dst[0] = NW_AWDL_TLV_SVC_PARAM;
	nw_awdl_wr16_le(dst + 1u, 9u);
	dst[3] = 0u;           /* flags */
	dst[4] = 0u; dst[5] = 0u; /* dwell_time */
	nw_awdl_wr16_le(dst + 6u, svc_update_ind);
	dst[8] = 0u; dst[9] = 0u; dst[10] = 0u; dst[11] = 0u; /* ssth_hdr */
	return 12u;
}

static inline uint32_t nw_awdl_encode_tlv_svc_req(uint8_t *dst, uint32_t cap,
						  const uint8_t *key, uint16_t key_len)
{
	uint32_t total;

	if (!dst || !key || key_len == 0u || key_len > NW_AWDL_SVC_KEY_MAX)
		return 0u;
	total = 7u + (uint32_t)key_len;
	if (total > cap)
		return 0u;
	dst[0] = NW_AWDL_TLV_SVC_REQ;
	nw_awdl_wr16_le(dst + 1u, (uint16_t)(4u + key_len));
	dst[3] = 0u; dst[4] = 0u; /* req_offset = 0 */
	dst[5] = 0u; dst[6] = 0u; /* req_length = 0 */
	__builtin_memcpy(dst + 7u, key, key_len);
	return total;
}

static inline uint32_t nw_awdl_encode_tlv_svc_resp(uint8_t *dst, uint32_t cap,
						   const uint8_t *key, uint16_t key_len,
						   const uint8_t *val, uint16_t val_len)
{
	uint16_t name_len, name_len_plus_1, tlv_len;
	uint32_t total;
	uint8_t rr_type;

	if (!dst || !key || !val || key_len < 4u || key_len > NW_AWDL_SVC_KEY_MAX || val_len == 0u)
		return 0u;
	name_len = (uint16_t)(key_len - 3u);
	name_len_plus_1 = (uint16_t)(name_len + 1u);
	if (name_len_plus_1 == 0u || name_len_plus_1 > 0x100u)
		return 0u;
	rr_type = key[key_len - 2u];
	/* TLV value = u16 name_len_plus_1 (2) + name[name_len] + u8 rr_type (1) +
	 *             u16 total_val_len (2) + u16 frag_offset (2) + val[val_len]
	 *           = 2 + (name_len + 1) + 4 + val_len = name_len + 7 + val_len. */
	tlv_len = (uint16_t)(2u + name_len_plus_1 + 4u + val_len);
	total = 3u + (uint32_t)tlv_len;
	if (total > cap)
		return 0u;
	dst[0] = NW_AWDL_TLV_SVC_RESP;
	nw_awdl_wr16_le(dst + 1u, tlv_len);
	nw_awdl_wr16_le(dst + 3u, name_len_plus_1);
	__builtin_memcpy(dst + 5u, key, name_len);
	dst[5u + name_len] = rr_type;
	nw_awdl_wr16_le(dst + 6u + name_len, val_len);
	dst[8u + name_len] = 0u;
	dst[9u + name_len] = 0u; /* frag_offset = 0 */
	__builtin_memcpy(dst + 10u + name_len, val, val_len);
	return total;
}

static inline uint32_t nw_awdl_encode_svc_tlvs(uint8_t *dst, uint32_t cap,
					       const struct nw_awdl_svc_entry *entries,
					       uint32_t max_entries, uint16_t svc_update_ind)
{
	uint32_t i, active = 0u, pos = 0u;

	if (!dst || !entries || max_entries == 0u)
		return 0u;
	for (i = 0u; i < max_entries; i++)
		if (entries[i].used)
			active++;
	if (!active)
		return 0u;
	pos = nw_awdl_encode_tlv_svc_param(dst, cap, svc_update_ind);
	if (!pos)
		return 0u;
	for (i = 0u; i < max_entries; i++) {
		uint32_t n = 0u;
		if (!entries[i].used)
			continue;
		if (entries[i].op == 1u)
			n = nw_awdl_encode_tlv_svc_req(dst + pos, cap - pos,
						       entries[i].key, entries[i].key_len);
		else if (entries[i].op == 2u)
			n = nw_awdl_encode_tlv_svc_resp(dst + pos, cap - pos,
							entries[i].key, entries[i].key_len,
							entries[i].val, entries[i].val_len);
		pos += n;
	}
	return pos;
}

static inline int nw_awdl_frame_has_svc_tlv(const uint8_t *frame, uint32_t len)
{
	uint32_t off = 40u;

	if (!frame)
		return 0;
	while (off + 3u <= len) {
		uint8_t t = frame[off];
		uint16_t tl = nw_awdl_rd16_le(frame + off + 1u);
		if (off + 3u + (uint32_t)tl > len)
			break;
		if (t == NW_AWDL_TLV_SVC_REQ || t == NW_AWDL_TLV_SVC_RESP)
			return 1;
		off += 3u + (uint32_t)tl;
	}
	return 0;
}

static inline int nw_awdl_ring_push(uint8_t *ring, uint32_t ring_size,
				    struct nw_awdl_ring_meta *meta, uint16_t *seq_p,
				    uint64_t ts_sec, uint64_t ts_usec,
				    uint32_t event_code, const char *ifname,
				    const void *payload, uint16_t len)
{
	uint32_t r, w, avail, ent, pos, new_w;
	uint16_t pad;
	struct nw_awdl_ring_hdr hdr;
	uint32_t i;

	if (!ring || !meta || !seq_p || ring_size < 0x1000u || (ring_size & 3u) != 0u)
		return -1;
	if (len > NW_AWDL_RING_MAX_PAYLOAD || (len > 0u && !payload))
		return -1;

	r = __atomic_load_n(&meta->read_off, __ATOMIC_ACQUIRE);
	w = __atomic_load_n(&meta->write_off, __ATOMIC_RELAXED);
	if (r >= ring_size || w >= ring_size || (r & 3u) != 0u || (w & 3u) != 0u)
		return -1;

	pad = (uint16_t)((4u - (len & 3u)) & 3u);
	ent = (uint32_t)sizeof(hdr) + (uint32_t)len + (uint32_t)pad;
	avail = (r > w) ? (r - w) : (ring_size - w + r);
	pos = w;

	if (w + ent > ring_size) {
		uint32_t tail_pad = ring_size - w;
		uint32_t p;
		if (tail_pad + ent >= avail)
			return -1;
		for (p = w; p < ring_size; p += 4u) {
			uint32_t mark = NW_AWDL_RING_STATE_PAD;
			__builtin_memcpy(ring + p, &mark, 4u);
		}
		pos = 0u;
	} else {
		if (ent >= avail)
			return -1;
	}

	__builtin_memset(&hdr, 0, sizeof(hdr));
	hdr.state = NW_AWDL_RING_STATE_VALID;
	hdr.flags = 0u;
	hdr.seq = (uint16_t)(++(*seq_p));
	hdr.ts_sec = ts_sec;
	hdr.ts_usec = ts_usec;
	hdr.payload_len = len;
	hdr.padding = pad;
	hdr.event_code = event_code;
	if (ifname) {
		for (i = 0u; i < 15u && ifname[i] != '\0'; i++)
			hdr.ifname[i] = ifname[i];
	}

	__builtin_memcpy(ring + pos, &hdr, sizeof(hdr));
	if (len > 0u)
		__builtin_memcpy(ring + pos + sizeof(hdr), payload, len);
	if (pad > 0u)
		__builtin_memset(ring + pos + sizeof(hdr) + len, 0, pad);

	new_w = (pos + ent == ring_size) ? 0u : (pos + ent);
	__atomic_store_n(&meta->write_off, new_w, __ATOMIC_RELEASE);
	return 0;
}

#if !defined(__cplusplus) && !defined(NW_AWDL_HOST_TEST)
struct ieee80211_hw;
struct sk_buff;
struct hal_wbm_completion_ring_tx;
struct hal_tx_status;

void nw_awdl_probe_step(struct ieee80211_hw *hw);
void nw_awdl_probe_suspend(struct ieee80211_hw *hw);
void nw_awdl_probe_resume(void);
bool nw_awdl_probe_owns_vdev(u32 vdev_id);
bool nw_awdl_probe_rx(u8 src, const u8 *d, u32 len, u32 freq, s32 sig);
bool nw_awdl_probe_mgmt_compl(u32 desc_id, u32 status, u32 ack_rssi);
bool nw_awdl_probe_dp_compl(struct sk_buff *msdu,
			    struct hal_wbm_completion_ring_tx *tx_st,
			    struct hal_tx_status *ts);
#endif

#ifdef __cplusplus
}
#endif

#endif

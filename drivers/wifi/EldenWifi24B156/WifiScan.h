// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Apple80211 scan surface of WifiNet.cpp, as IO80211 26C5035r uses it. Host-tested by tests/wifi_scan_host.c.
// - The card capabilities (request 12): a bitmap, bit n in byte n / 8. Apple80211Scan keeps it at its context + 0x58 and tests two bits
//   before a scan: 22 (byte 2 bit 6), without which a scan that names networks fails at once with -3903 and never reaches the driver,
//   and 46 (byte 5 bit 6), with which the framework waits for the scan-done event (up to 20 s) before it reads the results.
//   airportd looks for a saved network it counts as hidden only by name, so without 22 such a network is never found and never joined.
// - The scan that names networks (request 86, 0x14e8 bytes, filled by __getScanData): 0x8 the number of SSID entries, 0xc the entries
//   (40 bytes each: version, length, 32 bytes), at most 9 names and one more, zeroed entry, the wildcard that asks every network to
//   answer; 0x19c/0x1a0 the BSSIDs; 0x200 the scan type (3: the results already held); 0x210/0x214 the channels.
#ifndef SHENG_WIFI_SCAN_H
#define SHENG_WIFI_SCAN_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SHENG_WIFI_CAPS_BYTES 24u
// AES, AES-CCM, power management, short slot and preamble, WPA2, WME, short guard interval at 20 MHz, scans that name networks,
// AWDL (bit 32 = caps[4] |= 0x01; keep bit 72 / NAN = 0), and the end of a scan reported by the scan-done event.
#define SHENG_WIFI_CAP_NAMED_SCAN 22u
#define SHENG_WIFI_CAP_AWDL 32u
#define SHENG_WIFI_CAP_SCAN_DONE_EVENT 46u

static inline void sheng_wifi_caps_fill(uint8_t caps[SHENG_WIFI_CAPS_BYTES])
{
    static const uint8_t has[] = {2, 3, 6, 9, 10, 14, 17, 19, SHENG_WIFI_CAP_NAMED_SCAN, SHENG_WIFI_CAP_AWDL, SHENG_WIFI_CAP_SCAN_DONE_EVENT};
    memset(caps, 0, SHENG_WIFI_CAPS_BYTES);
    for (size_t i = 0; i < sizeof has; ++i) caps[has[i] / 8] |= (uint8_t)(1u << (has[i] % 8));
}

#define SHENG_WIFI_SCAN_MULTIPLE_BYTES 0x14e8u
#define SHENG_WIFI_SCAN_SSID_COUNT 0x8u
#define SHENG_WIFI_SCAN_SSIDS 0xcu
#define SHENG_WIFI_SCAN_SSID_ENTRY 40u
#define SHENG_WIFI_SCAN_SSID_MAX 10u   // 9 names and the wildcard
#define SHENG_WIFI_SCAN_TYPE 0x200u
#define SHENG_WIFI_SCAN_TYPE_CACHED 3u

struct sheng_wifi_scan_multiple {
    uint32_t named;      // entries with a name, in ssid[0..named)
    uint32_t wildcard;   // an entry without a name was given
    uint32_t scan_type;
    uint8_t length[SHENG_WIFI_SCAN_SSID_MAX];
    uint8_t ssid[SHENG_WIFI_SCAN_SSID_MAX][32];
};

static inline uint32_t sheng_wifi_scan_u32(const uint8_t *at) {uint32_t v; memcpy(&v, at, 4); return v;}

// 0 and *out filled, or -1 for a request shorter than its scan type, with more than SHENG_WIFI_SCAN_SSID_MAX entries or a name longer
// than 32 bytes.
static inline int sheng_wifi_scan_multiple_parse(const uint8_t *req, size_t size, struct sheng_wifi_scan_multiple *out)
{
    memset(out, 0, sizeof *out);
    if (!req || size < SHENG_WIFI_SCAN_TYPE + 4u) return -1;
    const uint32_t count = sheng_wifi_scan_u32(req + SHENG_WIFI_SCAN_SSID_COUNT);
    if (count > SHENG_WIFI_SCAN_SSID_MAX) return -1;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *entry = req + SHENG_WIFI_SCAN_SSIDS + i * SHENG_WIFI_SCAN_SSID_ENTRY;
        const uint32_t length = sheng_wifi_scan_u32(entry + 4);
        if (length > 32) return -1;
        if (!length) {out->wildcard = 1; continue;}
        out->length[out->named] = (uint8_t)length;
        memcpy(out->ssid[out->named], entry + 8, length);
        ++out->named;
    }
    out->scan_type = sheng_wifi_scan_u32(req + SHENG_WIFI_SCAN_TYPE);
    return 0;
}

// What the radio probes for (nw_wifi_scan takes one name or none): every network when the request has the wildcard or no name, the one
// name when it asks for exactly that one. Several names without the wildcard: every network too, which finds those that broadcast; a
// hidden one answers only a probe with its name, which takes probing for each name (not done).
static inline void sheng_wifi_scan_multiple_target(const struct sheng_wifi_scan_multiple *s, const uint8_t **ssid, uint32_t *length)
{
    if (s->named == 1 && !s->wildcard) {*ssid = s->ssid[0]; *length = s->length[0]; return;}
    *ssid = NULL;
    *length = 0;
}


// The channels a scan asks for (both requests, as __getScanData fills them): request 10 has their count at 0x44 and the list from
// 0x48, request 86 at 0x210 and from 0x214; 12 bytes each {version, channel, flags}, flags 0x8 2.4 GHz and 0x10 5 GHz (WifiNet.cpp
// fill_channel). They go to the radio as MHz (Ath12kWifi nw_wifi_scan_frequencies, at most 32): airportd's auto-join scans name two to
// eighteen, and a scan of every band instead took about 15.7 s on WCN7850, past the 12 s it is waited for, so each one ended empty.
#define SHENG_WIFI_SCAN_ONE_CHANNEL_COUNT 0x44u
#define SHENG_WIFI_SCAN_ONE_CHANNELS 0x48u
#define SHENG_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT 0x210u
#define SHENG_WIFI_SCAN_MULTIPLE_CHANNELS 0x214u
#define SHENG_WIFI_SCAN_CHANNEL_ENTRY 12u
#define SHENG_WIFI_SCAN_CHANNELS_READ 64u   // entries read; a longer list is every band anyway
#define SHENG_WIFI_SCAN_FREQUENCIES 32u     // Ath12kWifi NW_WIFI_SCAN_FREQUENCIES_MAX
#define SHENG_WIFI_CHANNEL_20MHZ  0x2u
#define SHENG_WIFI_CHANNEL_40MHZ  0x4u
#define SHENG_WIFI_CHANNEL_2GHZ   0x8u
#define SHENG_WIFI_CHANNEL_5GHZ   0x10u
#define SHENG_WIFI_CHANNEL_ACTIVE 0x80u
#define SHENG_WIFI_CHANNEL_DFS    0x100u
#define SHENG_WIFI_CHANNEL_80MHZ  0x400u
#define SHENG_WIFI_CHANNEL_160MHZ 0x800u
#define SHENG_WIFI_CHANNEL_6GHZ   0x2000u

/* Apple80211 PHY mode bitmask (apple80211_var.h): AUTO=0x1, 11a=0x2, 11b=0x4, 11g=0x8,
 * 11n=0x10, 11ac=0x80, 11ax=0x100, 11be=0x200. */
#define SHENG_WIFI_PHY_AUTO 0x001u
#define SHENG_WIFI_PHY_11A  0x002u
#define SHENG_WIFI_PHY_11B  0x004u
#define SHENG_WIFI_PHY_11G  0x008u
#define SHENG_WIFI_PHY_11N  0x010u
#define SHENG_WIFI_PHY_11AC 0x080u
#define SHENG_WIFI_PHY_11AX 0x100u
#define SHENG_WIFI_PHY_11BE 0x200u
#define SHENG_WIFI_PHY_SUPPORTED_MASK \
    (SHENG_WIFI_PHY_AUTO | SHENG_WIFI_PHY_11A | SHENG_WIFI_PHY_11B | SHENG_WIFI_PHY_11G | \
     SHENG_WIFI_PHY_11N | SHENG_WIFI_PHY_11AC | SHENG_WIFI_PHY_11AX | SHENG_WIFI_PHY_11BE)

/* Map nw_abi.h NW_PHY_* value to Apple80211 active PHY mode bit. */
static inline uint32_t sheng_wifi_apple_phymode(uint32_t nw_phy, uint32_t freq_mhz)
{
    switch (nw_phy) {
    case 7u: return SHENG_WIFI_PHY_11BE;
    case 6u: return SHENG_WIFI_PHY_11AX;
    case 5u: return SHENG_WIFI_PHY_11AC;
    case 4u: return SHENG_WIFI_PHY_11N;
    case 3u: return SHENG_WIFI_PHY_11G;
    case 2u: return SHENG_WIFI_PHY_11B;
    case 1u: return SHENG_WIFI_PHY_11A;
    default:
        if (freq_mhz >= 5925u) return SHENG_WIFI_PHY_11AX;
        if (freq_mhz >= 4900u) return SHENG_WIFI_PHY_11AC;
        return freq_mhz > 0u ? SHENG_WIFI_PHY_11N : 0u;
    }
}

/* MHz of a channel this driver reports (2.4, 5, and 6 GHz), 0 for unknown. */
static inline uint32_t sheng_wifi_channel_mhz(uint32_t channel, uint32_t flags)
{
    if (flags & SHENG_WIFI_CHANNEL_6GHZ) {
        if (channel == 2u) return 5935u;
        return (channel >= 1u && channel <= 233u) ? (5950u + 5u * channel) : 0u;
    }
    if (flags & SHENG_WIFI_CHANNEL_2GHZ) return channel == 14u ? 2484u : (channel >= 1u && channel <= 13u) ? (2407u + 5u * channel) : 0u;
    if (flags & SHENG_WIFI_CHANNEL_5GHZ) return (channel >= 1u && channel <= 196u) ? (5000u + 5u * channel) : 0u;
    return 0u;
}

/* Convert center frequency (MHz) + optional NW_CHAN_FLAG_* bits to Apple80211 channel & flags. */
static inline int sheng_wifi_mhz_to_channel(uint32_t mhz, uint32_t nw_flags, uint32_t *out_chan, uint32_t *out_flags)
{
    if (!out_chan || !out_flags) return -1;
    uint32_t ch = 0u;
    uint32_t fl = SHENG_WIFI_CHANNEL_20MHZ;
    if (mhz == 5935u) {
        ch = 2u;
        fl |= SHENG_WIFI_CHANNEL_6GHZ;
    } else if (mhz >= 5955u && mhz <= 7115u && ((mhz - 5950u) % 5u) == 0u) {
        ch = (mhz - 5950u) / 5u;
        fl |= SHENG_WIFI_CHANNEL_6GHZ;
    } else if (mhz >= 4900u && mhz < 5925u && ((mhz - 5000u) % 5u) == 0u) {
        ch = (mhz - 5000u) / 5u;
        fl |= SHENG_WIFI_CHANNEL_5GHZ;
        if ((nw_flags & 2u /* NW_CHAN_FLAG_RADAR */) || (ch >= 52u && ch <= 144u))
            fl |= SHENG_WIFI_CHANNEL_DFS;
    } else if (mhz == 2484u) {
        ch = 14u;
        fl |= SHENG_WIFI_CHANNEL_2GHZ;
    } else if (mhz >= 2412u && mhz <= 2472u && ((mhz - 2407u) % 5u) == 0u) {
        ch = (mhz - 2407u) / 5u;
        fl |= SHENG_WIFI_CHANNEL_2GHZ;
    } else {
        return -1;
    }
    if (!(fl & SHENG_WIFI_CHANNEL_DFS) && !(nw_flags & 4u /* NW_CHAN_FLAG_NO_IR */))
        fl |= SHENG_WIFI_CHANNEL_ACTIVE;
    *out_chan = ch;
    *out_flags = fl;
    return 0;
}

/* Pure-C TX checksum request translator (XNU MBUF_CSUM_REQ_* -> NW_CSUM_TX_*). */
static inline uint32_t sheng_wifi_tx_csum_flags(uint32_t mbuf_csum_req)
{
    uint32_t out = 0u;
    if (mbuf_csum_req & 0x0001u /* MBUF_CSUM_REQ_IP */)      out |= 1u << 0;
    if (mbuf_csum_req & 0x0002u /* MBUF_CSUM_REQ_TCP */)     out |= 1u << 1;
    if (mbuf_csum_req & 0x0004u /* MBUF_CSUM_REQ_UDP */)     out |= 1u << 2;
    if (mbuf_csum_req & 0x0020u /* MBUF_CSUM_REQ_TCPIPV6 */) out |= 1u << 3;
    if (mbuf_csum_req & 0x0040u /* MBUF_CSUM_REQ_UDPIPV6 */) out |= 1u << 4;
    return out;
}

/* Pure-C RX HW-verified checksum classifier (NW_CSUM_RX_VERIFIED -> XNU MBUF_CSUM_DID_* flags + value).
 * Guards against non-IP, fragmented IPv4, IPv6 extension headers, and non-TCP/UDP frames. */
static inline uint32_t sheng_wifi_rx_csum_performed(const uint8_t *eth, size_t len, uint32_t nw_rx_csum, uint32_t *out_val)
{
    if (out_val) *out_val = 0u;
    if (!(nw_rx_csum & 1u /* NW_CSUM_RX_VERIFIED */) || !eth || len < 34u) return 0u;
    const uint16_t etype = (uint16_t)(((uint16_t)eth[12] << 8) | eth[13]);
    if (etype == 0x0800u) {
        const uint8_t *ip = eth + 14u;
        const size_t ihl = (size_t)(ip[0] & 0x0fu) * 4u;
        if ((ip[0] >> 4) != 4u || ihl < 20u || 14u + ihl > len) return 0u;
        const uint16_t frag = (uint16_t)(((uint16_t)ip[6] << 8) | ip[7]);
        if (frag & 0x3fffu) return 0u;
        uint32_t performed = 0x0100u /* MBUF_CSUM_DID_IP */ | 0x0200u /* MBUF_CSUM_IP_GOOD */;
        const uint8_t proto = ip[9];
        if ((proto == 6u && 14u + ihl + 20u <= len) || (proto == 17u && 14u + ihl + 8u <= len)) {
            performed |= 0x0400u /* MBUF_CSUM_DID_DATA */ | 0x0800u /* MBUF_CSUM_PSEUDO_HDR */;
            if (out_val) *out_val = 0xffffu;
        }
        return performed;
    }
    if (etype == 0x86ddu && len >= 54u) {
        const uint8_t *ip6 = eth + 14u;
        if ((ip6[0] >> 4) != 6u) return 0u;
        const uint8_t nxt = ip6[6];
        if ((nxt == 6u && 54u + 20u <= len) || (nxt == 17u && 54u + 8u <= len)) {
            if (out_val) *out_val = 0xffffu;
            return 0x0400u /* MBUF_CSUM_DID_DATA */ | 0x0800u /* MBUF_CSUM_PSEUDO_HDR */;
        }
    }
    return 0u;
}

// The distinct frequencies asked for, in order, into mhz; 0 for every band: no list, none this driver reports, more entries than
// SHENG_WIFI_SCAN_CHANNELS_READ or distinct frequencies than SHENG_WIFI_SCAN_FREQUENCIES, or a list past the size copied.
static inline uint32_t sheng_wifi_scan_frequencies(const uint8_t *req, size_t size, uint32_t count_at, uint32_t list_at,
                                                   uint32_t mhz[SHENG_WIFI_SCAN_FREQUENCIES])
{
    if (!req || size < (size_t)count_at + 4u) return 0;
    const uint32_t count = sheng_wifi_scan_u32(req + count_at);
    if (!count || count > SHENG_WIFI_SCAN_CHANNELS_READ || size < (size_t)list_at + (size_t)count * SHENG_WIFI_SCAN_CHANNEL_ENTRY) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *entry = req + list_at + i * SHENG_WIFI_SCAN_CHANNEL_ENTRY;
        const uint32_t f = sheng_wifi_channel_mhz(sheng_wifi_scan_u32(entry + 4), sheng_wifi_scan_u32(entry + 8));
        if (!f) continue;
        uint32_t seen = 0;
        for (uint32_t k = 0; k < n; ++k) seen |= mhz[k] == f;
        if (seen) continue;
        if (n == SHENG_WIFI_SCAN_FREQUENCIES) return 0;
        mhz[n++] = f;
    }
    return n;
}

#endif

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan unit test for Native 24B156 AirDrop Kernel Bridge:
 *  - WifiScan.h 24B kCardCaps (bit 32 AWDL = 1, bit 72 NAN = 0)
 *  - Wire AWDL TLV 0x01 (ServiceRequest), TLV 0x02 (ServiceResponse PTR/TXT/SRV),
 *    TLV 0x06 (ServiceParameter), and IOC 120 payload parser
 *  - IO80211APIUserClient 48B (0x30) circular event ring ('W'/'P' wrap + bounds) */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NW_AWDL_HOST_TEST 1
#include "nw_awdl_probe.h"
#include "nw_awdl_probe.c"
#include "../EldenWifi24B156/WifiScan.h"

static void test_card_caps(void)
{
	uint8_t caps[SHENG_WIFI_CAPS_BYTES];
	static const uint8_t expected_bits[] = { 2, 3, 6, 9, 10, 14, 17, 19, 22, 32, 46 };
	size_t i;

	assert(SHENG_WIFI_CAPS_BYTES == 24u);
	memset(caps, 0xaa, sizeof(caps));
	sheng_wifi_caps_fill(caps);

	/* Bit 32 = APPLE80211_CAP_AWDL MUST be set */
	assert((caps[4] & 0x01u) == 0x01u);
	/* Bit 72 = APPLE80211_CAP_NAN MUST stay 0 (and upper bytes 6..23 zero) */
	assert((caps[9] & 0x01u) == 0x00u);
	for (i = 6u; i < SHENG_WIFI_CAPS_BYTES; i++)
		assert(caps[i] == 0u);

	/* Exact bit-for-bit verification of every enabled bit */
	for (i = 0u; i < sizeof(expected_bits); i++) {
		uint8_t b = expected_bits[i];
		assert((caps[b / 8u] & (uint8_t)(1u << (b % 8u))) != 0u);
	}
	assert(caps[0] == 0x4cu);
	assert(caps[1] == 0x46u);
	assert(caps[2] == 0x4au);
	assert(caps[3] == 0x00u);
	assert(caps[4] == 0x01u);
	assert(caps[5] == 0x40u);
	printf("[PASS] test_card_caps (24B, bit32=1, bit72=0)\n");
}

static void test_tlv_0x06_svc_param(void)
{
	uint8_t buf[16];
	static const uint8_t expect[12] = {
		0x06, 0x09, 0x00, /* type=0x06, tlv_len=9 LE */
		0x00,             /* flags=0 */
		0x00, 0x00,       /* dwell_time=0 */
		0x34, 0x12,       /* svc_update_ind=0x1234 LE */
		0x00, 0x00, 0x00, 0x00 /* ssth_hdr=0 */
	};
	assert(nw_awdl_encode_tlv_svc_param(buf, 11u, 0x1234u) == 0u);
	assert(nw_awdl_encode_tlv_svc_param(buf, sizeof(buf), 0x1234u) == 12u);
	assert(memcmp(buf, expect, 12u) == 0);
	printf("[PASS] test_tlv_0x06_svc_param (12B exact)\n");
}

static void test_tlv_0x01_svc_req_and_ioc120_browse(void)
{
	/* D2D key for _airdrop._tcp.local. PTR (14B):
	 * "\x08_airdrop\xc0\x0c" (11B) + 0x000c (PTR BE) + 0x01 (ver) */
	static const uint8_t key[14] = {
		0x08, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c,
		0x00, 0x0c, 0x01
	};
	uint8_t ioc[7 + 14];
	uint8_t op = 0;
	const uint8_t *pk = NULL, *pv = NULL;
	uint16_t klen = 0, vlen = 0;
	uint8_t wire[32];
	static const uint8_t expect[21] = {
		0x01, 0x12, 0x00, /* type=0x01, tlv_len=18 LE (4 + 14) */
		0x00, 0x00,       /* req_offset=0 */
		0x00, 0x00,       /* req_length=0 */
		0x08, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c,
		0x00, 0x0c, 0x01
	};

	memset(ioc, 0, sizeof(ioc));
	ioc[0] = 1u;
	nw_awdl_wr16_le(ioc + 1u, sizeof(key));
	memcpy(ioc + 7u, key, sizeof(key));

	assert(nw_awdl_parse_ioc120_payload(ioc, sizeof(ioc), &op, &pk, &klen, &pv, &vlen) == 0);
	assert(op == 1u && klen == 14u && vlen == 0u && pv == NULL);
	assert(memcmp(pk, key, 14u) == 0);

	assert(nw_awdl_encode_tlv_svc_req(wire, 20u, pk, klen) == 0u);
	assert(nw_awdl_encode_tlv_svc_req(wire, sizeof(wire), pk, klen) == 21u);
	assert(memcmp(wire, expect, 21u) == 0);

	/* Truncated / malformed browse payloads rejected */
	assert(nw_awdl_parse_ioc120_payload(ioc, 6u, &op, &pk, &klen, &pv, &vlen) == -1);
	assert(nw_awdl_parse_ioc120_payload(ioc, sizeof(ioc) - 1u, &op, &pk, &klen, &pv, &vlen) == -1);
	printf("[PASS] test_tlv_0x01_svc_req_and_ioc120_browse (21B exact)\n");
}

static void test_tlv_0x02_svc_resp_ptr_txt_srv(void)
{
	uint8_t wire[128];
	uint8_t ioc[128];
	uint8_t op = 0;
	const uint8_t *pk = NULL, *pv = NULL;
	uint16_t klen = 0, vlen = 0;

	/* 1) PTR: _airdrop._tcp.local. -> \x0c123456789abc\xc0\x27 (15B rdata) */
	static const uint8_t ptr_key[14] = {
		0x08, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c,
		0x00, 0x0c, 0x01
	};
	static const uint8_t ptr_val[15] = {
		0x0c, '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 0xc0, 0x27
	};
	/* tlv_len = 2 + (11+1) + 4 + 15 = 33 (0x21); total wire = 3 + 33 = 36 */
	static const uint8_t expect_ptr[36] = {
		0x02, 0x21, 0x00,             /* type=0x02, tlv_len=33 LE */
		0x0c, 0x00,                   /* name_len_plus_1 = 12 LE */
		0x08, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c, /* 11B name */
		0x0c,                         /* rr_type = PTR */
		0x0f, 0x00,                   /* total_val_len = 15 LE */
		0x00, 0x00,                   /* frag_offset = 0 */
		0x0c, '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 0xc0, 0x27
	};

	memset(ioc, 0, sizeof(ioc));
	ioc[0] = 2u;
	nw_awdl_wr16_le(ioc + 1u, sizeof(ptr_key));
	nw_awdl_wr16_le(ioc + 3u, sizeof(ptr_val));
	memcpy(ioc + 5u, ptr_key, sizeof(ptr_key));
	memcpy(ioc + 9u + sizeof(ptr_key), ptr_val, sizeof(ptr_val));

	assert(nw_awdl_parse_ioc120_payload(ioc, 9u + sizeof(ptr_key) + sizeof(ptr_val),
					    &op, &pk, &klen, &pv, &vlen) == 0);
	assert(op == 2u && klen == 14u && vlen == 15u);
	assert(nw_awdl_encode_tlv_svc_resp(wire, 35u, pk, klen, pv, vlen) == 0u);
	assert(nw_awdl_encode_tlv_svc_resp(wire, sizeof(wire), pk, klen, pv, vlen) == 36u);
	assert(memcmp(wire, expect_ptr, 36u) == 0);

	/* 2) TXT: \x0c123456789abc\x08_airdrop\xc0\x0c (24B name) + 0x0010 (TXT) + 0x01 */
	static const uint8_t txt_key[27] = {
		0x0c, '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c',
		0x08, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c,
		0x00, 0x10, 0x01
	};
	static const uint8_t txt_val[8] = { 0x07, 'f', 'l', 'a', 'g', 's', '=', '1' };
	/* tlv_len = 2 + 25 + 4 + 8 = 39 (0x27); total = 42 */
	assert(nw_awdl_encode_tlv_svc_resp(wire, sizeof(wire), txt_key, sizeof(txt_key), txt_val, sizeof(txt_val)) == 42u);
	assert(wire[0] == 0x02u);
	assert(nw_awdl_rd16_le(wire + 1u) == 39u);
	assert(nw_awdl_rd16_le(wire + 3u) == 25u);
	assert(memcmp(wire + 5u, txt_key, 24u) == 0);
	assert(wire[29] == 0x10u);
	assert(nw_awdl_rd16_le(wire + 30u) == 8u);
	assert(nw_awdl_rd16_le(wire + 32u) == 0u);
	assert(memcmp(wire + 34u, txt_val, 8u) == 0);

	/* 3) SRV: same owner name + 0x0021 (SRV) + 0x01; port 8770 (0x2242 BE) */
	uint8_t srv_key[27];
	memcpy(srv_key, txt_key, sizeof(srv_key));
	srv_key[25] = 0x21u;
	static const uint8_t srv_val[14] = {
		0x00, 0x00, /* prio=0 */
		0x00, 0x00, /* weight=0 */
		0x22, 0x42, /* port=8770 BE */
		0x05, 'e', 'l', 'd', 'e', 'n', 0xc0, 0x11 /* elden.local. */
	};
	/* tlv_len = 2 + 25 + 4 + 14 = 45; total = 48 */
	assert(nw_awdl_encode_tlv_svc_resp(wire, sizeof(wire), srv_key, sizeof(srv_key), srv_val, sizeof(srv_val)) == 48u);
	assert(wire[0] == 0x02u);
	assert(nw_awdl_rd16_le(wire + 1u) == 45u);
	assert(nw_awdl_rd16_le(wire + 3u) == 25u);
	assert(wire[29] == 0x21u);
	assert(nw_awdl_rd16_le(wire + 30u) == 14u);
	assert(nw_awdl_rd16_le(wire + 32u) == 0u);
	assert(memcmp(wire + 34u, srv_val, 14u) == 0);

	/* 4) Combined MIF TLV encoding + frame scanner */
	struct nw_awdl_svc_entry entries[NW_AWDL_SVC_MAX_ENTRIES];
	memset(entries, 0, sizeof(entries));
	entries[0].used = 1u; entries[0].op = 1u; entries[0].key_len = sizeof(ptr_key);
	memcpy(entries[0].key, ptr_key, sizeof(ptr_key));
	entries[1].used = 1u; entries[1].op = 2u; entries[1].key_len = sizeof(ptr_key); entries[1].val_len = sizeof(ptr_val);
	memcpy(entries[1].key, ptr_key, sizeof(ptr_key));
	memcpy(entries[1].val, ptr_val, sizeof(ptr_val));

	uint8_t mif[NW_AWDL_MIF_MAX_LEN];
	memset(mif, 0, sizeof(mif));
	/* Synthetic 40B header + 12B TLV 0x06 only -> scanner returns 0 */
	assert(nw_awdl_encode_tlv_svc_param(mif + 40u, 12u, 1u) == 12u);
	assert(nw_awdl_frame_has_svc_tlv(mif, 52u) == 0);

	/* Combined TLV 0x06 (12) + TLV 0x01 (21) + TLV 0x02 (36) = 69B -> scanner returns 1 */
	uint32_t enc = nw_awdl_encode_svc_tlvs(mif + 40u, sizeof(mif) - 40u, entries, NW_AWDL_SVC_MAX_ENTRIES, 7u);
	assert(enc == 12u + 21u + 36u);
	assert(nw_awdl_frame_has_svc_tlv(mif, 40u + enc) == 1);
	assert(mif[40u] == 0x06u && nw_awdl_rd16_le(mif + 46u) == 7u);
	assert(mif[52u] == 0x01u && mif[52u + 21u] == 0x02u);

	/* Clear-all IOC 120 payload (data_len == 0) */
	assert(nw_awdl_parse_ioc120_payload(NULL, 0u, &op, &pk, &klen, &pv, &vlen) == 0);
	assert(op == 0u && klen == 0u && vlen == 0u);
	printf("[PASS] test_tlv_0x02_svc_resp_ptr_txt_srv (PTR 36B / TXT 42B / SRV 48B / MIF 69B)\n");
}

/* Exact replica of IO80211 __Apple80211EventMonitoringHelper ring consumer
 * (verified at 0x28c5e3a4c..0x28c5e3dc8): skips 4B per 'P' marker, reads 48B 'W' hdr + payload. */
static int sim_iouc_ring_pop(const uint8_t *ring, uint32_t ring_size, struct nw_awdl_ring_meta *meta,
			     struct nw_awdl_ring_hdr *out_hdr, uint8_t *out_payload, uint16_t out_cap)
{
	for (;;) {
		uint32_t r = __atomic_load_n(&meta->read_off, __ATOMIC_RELAXED);
		uint32_t w = __atomic_load_n(&meta->write_off, __ATOMIC_ACQUIRE);
		uint32_t state = 0;

		if (r == w)
			return 0; /* empty */
		assert((r & 3u) == 0u && r < ring_size);
		memcpy(&state, ring + r, 4u);
		if (state == NW_AWDL_RING_STATE_PAD || (ring_size - r) < sizeof(struct nw_awdl_ring_hdr)) {
			uint32_t next_r = (r + 4u) % ring_size;
			__atomic_store_n(&meta->read_off, next_r, __ATOMIC_RELEASE);
			continue;
		}
		assert(state == NW_AWDL_RING_STATE_VALID);
		memcpy(out_hdr, ring + r, sizeof(*out_hdr));
		assert(out_hdr->payload_len <= NW_AWDL_RING_MAX_PAYLOAD);
		assert(out_hdr->payload_len <= out_cap);
		assert(((sizeof(*out_hdr) + out_hdr->payload_len + out_hdr->padding) & 3u) == 0u);
		assert(r + sizeof(*out_hdr) + out_hdr->payload_len + out_hdr->padding <= ring_size);
		if (out_hdr->payload_len > 0u)
			memcpy(out_payload, ring + r + sizeof(*out_hdr), out_hdr->payload_len);
		uint32_t next_r = (r + (uint32_t)sizeof(*out_hdr) + out_hdr->payload_len + out_hdr->padding) % ring_size;
		__atomic_store_n(&meta->read_off, next_r, __ATOMIC_RELEASE);
		return 1;
	}
}

static void test_ring_buffer_wrap_and_bounds(void)
{
	const uint32_t ring_size = 32768u;
	uint8_t *ring = (uint8_t *)calloc(1, ring_size);
	struct nw_awdl_ring_meta meta = { 0u, 0u };
	uint16_t seq = 0u;
	struct nw_awdl_ring_hdr hdr;
	uint8_t payload_in[4096], payload_out[4096];
	uint32_t iter;

	assert(ring != NULL);
	/* Exact 48-byte (0x30) ABI layout checks */
	assert(sizeof(struct nw_awdl_ring_hdr) == 0x30u);
	assert(offsetof(struct nw_awdl_ring_hdr, state) == 0x00u);
	assert(offsetof(struct nw_awdl_ring_hdr, flags) == 0x04u);
	assert(offsetof(struct nw_awdl_ring_hdr, seq) == 0x06u);
	assert(offsetof(struct nw_awdl_ring_hdr, ts_sec) == 0x08u);
	assert(offsetof(struct nw_awdl_ring_hdr, ts_usec) == 0x10u);
	assert(offsetof(struct nw_awdl_ring_hdr, payload_len) == 0x18u);
	assert(offsetof(struct nw_awdl_ring_hdr, padding) == 0x1au);
	assert(offsetof(struct nw_awdl_ring_hdr, event_code) == 0x1cu);
	assert(offsetof(struct nw_awdl_ring_hdr, ifname) == 0x20u);

	/* 1) Push M_46 (0B), M_47 (68B), M_48 (72 + 219 = 291B -> pad=1) */
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 100u, 200u, 46u, "awdl0", NULL, 0u) == 0);
	memset(payload_in, 0x5a, 68u);
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 101u, 201u, 47u, "awdl0", payload_in, 68u) == 0);
	for (iter = 0u; iter < 291u; iter++)
		payload_in[iter] = (uint8_t)(iter ^ 0xa5u);
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 102u, 202u, 48u, "awdl0", payload_in, 291u) == 0);

	assert(sim_iouc_ring_pop(ring, ring_size, &meta, &hdr, payload_out, sizeof(payload_out)) == 1);
	assert(hdr.event_code == 46u && hdr.payload_len == 0u && hdr.padding == 0u && hdr.seq == 1u);
	assert(strcmp(hdr.ifname, "awdl0") == 0);

	assert(sim_iouc_ring_pop(ring, ring_size, &meta, &hdr, payload_out, sizeof(payload_out)) == 1);
	assert(hdr.event_code == 47u && hdr.payload_len == 68u && hdr.padding == 0u && hdr.seq == 2u);
	assert(payload_out[0] == 0x5au && payload_out[67] == 0x5au);

	assert(sim_iouc_ring_pop(ring, ring_size, &meta, &hdr, payload_out, sizeof(payload_out)) == 1);
	assert(hdr.event_code == 48u && hdr.payload_len == 291u && hdr.padding == 1u && hdr.seq == 3u);
	assert(memcmp(payload_out, payload_in, 291u) == 0);
	assert(sim_iouc_ring_pop(ring, ring_size, &meta, &hdr, payload_out, sizeof(payload_out)) == 0);

	/* 2) Explicit wrap boundary test: r == w == 32740, push 68B (ent = 116 > 28 remaining) */
	meta.read_off = 32740u;
	meta.write_off = 32740u;
	memset(payload_in, 0x33, 68u);
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 200u, 300u, 47u, "awdl0", payload_in, 68u) == 0);
	assert(meta.write_off == 116u);
	/* Every 4B word in [32740 .. 32768) MUST be 'P' (0x50) so IO80211 skips 4B at a time to 0 */
	for (uint32_t p = 32740u; p < ring_size; p += 4u) {
		uint32_t wv = 0;
		memcpy(&wv, ring + p, 4u);
		assert(wv == NW_AWDL_RING_STATE_PAD);
	}
	assert(sim_iouc_ring_pop(ring, ring_size, &meta, &hdr, payload_out, sizeof(payload_out)) == 1);
	assert(hdr.event_code == 47u && hdr.payload_len == 68u && meta.read_off == 116u);
	assert(memcmp(payload_out, payload_in, 68u) == 0);

	/* 3) Full-ring / overwrite-protection boundary checks */
	/* 3a: r == 0, w == 32740 -> wrapping would overwrite unread data at 0! MUST reject (-1) */
	meta.read_off = 0u;
	meta.write_off = 32740u;
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 0, 0, 46u, "awdl0", NULL, 0u) == -1);
	assert(meta.write_off == 32740u);

	/* 3b: r == 64, w == 32740, ent = 116 (> r) -> MUST reject (-1) */
	meta.read_off = 64u;
	meta.write_off = 32740u;
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 0, 0, 47u, "awdl0", payload_in, 68u) == -1);

	/* 3c: r == 32752 > w == 32740 -> r sits inside tail! MUST reject (-1) */
	meta.read_off = 32752u;
	meta.write_off = 32740u;
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 0, 0, 47u, "awdl0", payload_in, 68u) == -1);

	/* 3d: Exact-end fit (w + ent == ring_size): rejected when r == 0, accepted when r == 48 */
	meta.read_off = 0u;
	meta.write_off = ring_size - 48u;
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 0, 0, 46u, "awdl0", NULL, 0u) == -1);
	meta.read_off = 48u;
	meta.write_off = ring_size - 48u;
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 0, 0, 46u, "awdl0", NULL, 0u) == 0);
	assert(meta.write_off == 0u);

	/* 3e: Oversized payload (> 0xff0) rejected */
	meta.read_off = 0u;
	meta.write_off = 0u;
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 0, 0, 48u, "awdl0", payload_in, 0xff1u) == -1);
	assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, 0, 0, 48u, "awdl0", payload_in, 0xff0u) == 0);
	assert(sim_iouc_ring_pop(ring, ring_size, &meta, &hdr, payload_out, sizeof(payload_out)) == 1);
	assert(hdr.payload_len == 0xff0u);

	/* 4) Stress 2,000 push/pop cycles across dozens of wraps with odd/even lengths */
	meta.read_off = 0u;
	meta.write_off = 0u;
	uint16_t expect_seq = seq;
	for (iter = 0u; iter < 2000u; iter++) {
		uint16_t len = (uint16_t)((iter * 137u) % 1403u);
		uint32_t j;
		for (j = 0u; j < len; j++)
			payload_in[j] = (uint8_t)((iter + j) & 0xffu);
		assert(nw_awdl_ring_push(ring, ring_size, &meta, &seq, iter, iter * 10u,
					 46u + (iter % 3u), "awdl0", len ? payload_in : NULL, len) == 0);
		expect_seq++;
		assert(sim_iouc_ring_pop(ring, ring_size, &meta, &hdr, payload_out, sizeof(payload_out)) == 1);
		assert(hdr.seq == expect_seq && hdr.payload_len == len && hdr.event_code == 46u + (iter % 3u));
		if (len)
			assert(memcmp(payload_out, payload_in, len) == 0);
	}
	assert(meta.read_off == meta.write_off);

	free(ring);
	printf("[PASS] test_ring_buffer_wrap_and_bounds (2000 wraps + boundary guards)\n");
}

/* Independent RFC 8200 UDPv6 checksum verifier: summing pseudo-header + all
 * UDP octets (including udp[6..7]) folded to 16 bits MUST equal 0xFFFF. */
static uint16_t verify_udpv6_csum_ffff(const uint8_t *ip, uint32_t ip_len)
{
	uint32_t udp_len, sum, i;
	const uint8_t *udp;

	assert(ip_len >= 48u && (ip[0] >> 4) == 6u && ip[6] == 17u);
	udp = ip + 40u;
	udp_len = ((uint32_t)udp[4] << 8) | udp[5];
	assert(udp_len >= 8u && 40u + udp_len <= ip_len);
	assert((udp[6] | udp[7]) != 0u); /* RFC 8200: UDPv6 checksum must never be 0x0000 */

	sum = udp_len + 17u;
	for (i = 8u; i < 40u; i += 2u)
		sum += ((uint32_t)ip[i] << 8) | ip[i + 1u];
	for (i = 0u; i + 1u < udp_len; i += 2u)
		sum += ((uint32_t)udp[i] << 8) | udp[i + 1u];
	if (udp_len & 1u)
		sum += (uint32_t)udp[udp_len - 1u] << 8;
	while (sum >> 16)
		sum = (sum & 0xffffu) + (sum >> 16);
	return (uint16_t)sum;
}

static void test_tlv_0x01_parse_and_mdns_synth(void)
{
	static const uint8_t peer_mac[6] = { 0xac, 0xde, 0x48, 0x11, 0x22, 0x33 };
	static const uint8_t expect_src_ip6[16] = {
		0xfe, 0x80, 0, 0, 0, 0, 0, 0,
		0xae, 0xde, 0x48, 0xff, 0xfe, 0x11, 0x22, 0x33
	};
	static const uint8_t expect_dst_ip6[16] = {
		0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb
	};
	uint8_t qname[256], synth[320], wire[64];
	uint32_t qlen = 0u, slen = 0u;
	uint16_t qtype = 0u;
	uint8_t flags = 0u;

	/* 1) Format 1 (nw_awdl_encode_tlv_svc_req round-trip): _airdrop._tcp.local. PTR (0xc00c) */
	static const uint8_t key_tcp[14] = {
		0x08, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c,
		0x00, 0x0c, 0x01
	};
	static const uint8_t expect_airdrop[21] = {
		0x08, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p',
		0x04, '_', 't', 'c', 'p',
		0x05, 'l', 'o', 'c', 'a', 'l', 0x00
	};
	uint32_t wlen = nw_awdl_encode_tlv_svc_req(wire, sizeof(wire), key_tcp, sizeof(key_tcp));
	assert(wlen == 21u && wire[0] == NW_AWDL_TLV_SVC_REQ);
	assert(awdl_parse_tlv_svc_req(wire + 3u, nw_awdl_rd16_le(wire + 1u),
				      qname, sizeof(qname), &qlen, &qtype, &flags) == 0);
	assert(qlen == sizeof(expect_airdrop) && memcmp(qname, expect_airdrop, qlen) == 0);
	assert(qtype == 12u && flags == 1u);

	/* Synthesize RFC 6762 QM (QU=0) IPv6/UDP/mDNS query (odd qlen=21 exercises odd-byte csum) */
	slen = awdl_synth_mdns_query(peer_mac, qname, qlen, qtype, synth, sizeof(synth));
	assert(slen == 64u + sizeof(expect_airdrop));
	assert(synth[0] == 0x60u && synth[6] == 17u && synth[7] == 255u);
	assert((((uint32_t)synth[4] << 8) | synth[5]) == slen - 40u);
	assert(memcmp(synth + 8u, expect_src_ip6, 16u) == 0);
	assert(memcmp(synth + 24u, expect_dst_ip6, 16u) == 0);
	assert((((uint16_t)synth[40] << 8) | synth[41]) == 5353u);
	assert((((uint16_t)synth[42] << 8) | synth[43]) == 5353u);
	assert((((uint32_t)synth[44] << 8) | synth[45]) == slen - 40u);
	assert(synth[48] == 0u && synth[49] == 0u && synth[50] == 0u && synth[51] == 0u); /* ID=0, QR=0 */
	assert(synth[52] == 0u && synth[53] == 1u); /* QDCOUNT=1 */
	assert(memcmp(synth + 60u, expect_airdrop, sizeof(expect_airdrop)) == 0);
	assert(synth[60u + qlen] == 0x00u && synth[60u + qlen + 1u] == 0x0cu); /* QTYPE=PTR */
	assert(synth[60u + qlen + 2u] == 0x00u && synth[60u + qlen + 3u] == 0x01u); /* QU=0, IN */
	assert(verify_udpv6_csum_ffff(synth, slen) == 0xffffu);

	/* 2) 0xc011 (.local.) expansion + even qlen=14 AAAA query */
	static const uint8_t key_local[12] = {
		0x06, 'm', 'y', 'h', 'o', 's', 't', 0xc0, 0x11,
		0x00, 0x1c, 0x01
	};
	static const uint8_t expect_local[14] = {
		0x06, 'm', 'y', 'h', 'o', 's', 't',
		0x05, 'l', 'o', 'c', 'a', 'l', 0x00
	};
	wlen = nw_awdl_encode_tlv_svc_req(wire, sizeof(wire), key_local, sizeof(key_local));
	assert(wlen == 19u);
	assert(awdl_parse_tlv_svc_req(wire + 3u, nw_awdl_rd16_le(wire + 1u),
				      qname, sizeof(qname), &qlen, &qtype, &flags) == 0);
	assert(qlen == sizeof(expect_local) && memcmp(qname, expect_local, qlen) == 0);
	assert(qtype == 28u && flags == 1u);
	slen = awdl_synth_mdns_query(peer_mac, qname, qlen, qtype, synth, sizeof(synth));
	assert(slen == 64u + sizeof(expect_local));
	assert(verify_udpv6_csum_ffff(synth, slen) == 0xffffu);

	/* 3) 0xc017 (._udp.local.) expansion + non-zero req_length in Format 1 */
	static const uint8_t val_udp[17] = {
		0x00, 0x00, /* req_offset=0 */
		0x0d, 0x00, /* req_length=13 */
		0x07, '_', 'd', 'n', 's', '-', 's', 'd', 0xc0, 0x17,
		0x00, 0x0c, 0x02
	};
	static const uint8_t expect_udp[20] = {
		0x07, '_', 'd', 'n', 's', '-', 's', 'd',
		0x04, '_', 'u', 'd', 'p',
		0x05, 'l', 'o', 'c', 'a', 'l', 0x00
	};
	assert(awdl_parse_tlv_svc_req(val_udp, sizeof(val_udp),
				      qname, sizeof(qname), &qlen, &qtype, &flags) == 0);
	assert(qlen == sizeof(expect_udp) && memcmp(qname, expect_udp, qlen) == 0);
	assert(qtype == 12u && flags == 2u);
	slen = awdl_synth_mdns_query(peer_mac, qname, qlen, qtype, synth, sizeof(synth));
	assert(slen == 64u + sizeof(expect_udp));
	assert(verify_udpv6_csum_ffff(synth, slen) == 0xffffu);

	/* 4) Format 2 (len-prefixed name_len_plus_1 + rr_type + flags) & Format 3 (unprefixed) */
	static const uint8_t val_fmt2[15] = {
		0x0c, 0x00, /* name_len_plus_1 = 12 */
		0x08, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c,
		0x0c,       /* PTR */
		0x01        /* flags */
	};
	assert(awdl_parse_tlv_svc_req(val_fmt2, sizeof(val_fmt2),
				      qname, sizeof(qname), &qlen, &qtype, &flags) == 0);
	assert(qlen == sizeof(expect_airdrop) && memcmp(qname, expect_airdrop, qlen) == 0);
	assert(qtype == 12u && flags == 1u);

	assert(awdl_parse_tlv_svc_req(key_tcp, sizeof(key_tcp),
				      qname, sizeof(qname), &qlen, &qtype, &flags) == 0);
	assert(qlen == sizeof(expect_airdrop) && qtype == 12u && flags == 1u);

	/* Uncompressed root-terminated name */
	static const uint8_t val_uncomp[18] = {
		0x00, 0x00, 0x00, 0x00,
		0x03, 'f', 'o', 'o', 0x05, 'l', 'o', 'c', 'a', 'l', 0x00,
		0x00, 0x21, 0x01 /* SRV */
	};
	assert(awdl_parse_tlv_svc_req(val_uncomp, sizeof(val_uncomp),
				      qname, sizeof(qname), &qlen, &qtype, &flags) == 0);
	assert(qlen == 11u && qtype == 33u && flags == 1u);

	/* 5) Malformed / truncated / out-of-bounds inputs MUST all be rejected cleanly */
	static const uint8_t bad_trunc_ptr[] = { 0, 0, 0, 0, 0x03, 'a', 'b', 'c', 0xc0 };
	static const uint8_t bad_unk_ptr[]   = { 0, 0, 0, 0, 0x03, 'a', 'b', 'c', 0xc0, 0x27, 0x00, 0x0c, 0x01 };
	static const uint8_t bad_res_lbl[]   = { 0, 0, 0, 0, 0x45, 'a', 'b', 'c', 'd', 'e', 0x00, 0x00, 0x0c, 0x01 };
	static const uint8_t bad_trunc_lbl[] = { 0, 0, 0, 0, 0x10, 'a', 'b', 'c' };
	static const uint8_t bad_empty_nm[]  = { 0, 0, 0, 0, 0x00, 0x00, 0x0c, 0x01 };
	static const uint8_t bad_nul_lbl[]   = { 0, 0, 0, 0, 0x03, 'a', 0x00, 'c', 0x00, 0x00, 0x0c, 0x01 };
	static const uint8_t bad_nz_off[]    = { 0x01, 0x00, 0x00, 0x00, 0x08, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c, 0x00, 0x0c, 0x01 };
	static const uint8_t bad_big_rlen[]  = { 0x00, 0x00, 0xff, 0x00, 0x03, 'a', 'b', 'c', 0xc0, 0x11, 0x00, 0x0c, 0x01 };
	static const uint8_t bad_zero_qt[]   = { 0, 0, 0, 0, 0x03, 'a', 'b', 'c', 0xc0, 0x11, 0x00, 0x00, 0x01 };
	static const uint8_t bad_hi_qt[]     = { 0, 0, 0, 0, 0x03, 'a', 'b', 'c', 0xc0, 0x11, 0x01, 0x00, 0x01 };
	static const uint8_t bad_no_tail[]   = { 0, 0, 0, 0, 0x03, 'a', 'b', 'c', 0xc0, 0x11 };

	assert(awdl_parse_tlv_svc_req(NULL, 10u, qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(wire + 3u, 3u, qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_trunc_ptr, sizeof(bad_trunc_ptr), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_unk_ptr, sizeof(bad_unk_ptr), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_res_lbl, sizeof(bad_res_lbl), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_trunc_lbl, sizeof(bad_trunc_lbl), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_empty_nm, sizeof(bad_empty_nm), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_nul_lbl, sizeof(bad_nul_lbl), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_nz_off, sizeof(bad_nz_off), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_big_rlen, sizeof(bad_big_rlen), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_zero_qt, sizeof(bad_zero_qt), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_hi_qt, sizeof(bad_hi_qt), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(bad_no_tail, sizeof(bad_no_tail), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);
	assert(awdl_parse_tlv_svc_req(wire + 3u, nw_awdl_rd16_le(wire + 1u), qname, 10u, &qlen, &qtype, &flags) == -1);

	/* Over-255B expanded DNS name rejected */
	uint8_t huge_tlv[4 + 5 * 61 + 2 + 3];
	memset(huge_tlv, 0, sizeof(huge_tlv));
	for (uint32_t i = 0u; i < 5u; i++) {
		huge_tlv[4u + i * 61u] = 60u;
		memset(huge_tlv + 4u + i * 61u + 1u, 'a', 60u);
	}
	huge_tlv[4u + 5u * 61u] = 0xc0u;
	huge_tlv[4u + 5u * 61u + 1u] = 0x0cu;
	huge_tlv[4u + 5u * 61u + 3u] = 0x0cu;
	huge_tlv[4u + 5u * 61u + 4u] = 0x01u;
	assert(awdl_parse_tlv_svc_req(huge_tlv, sizeof(huge_tlv), qname, sizeof(qname), &qlen, &qtype, &flags) == -1);

	/* Tight output capacity on awdl_synth_mdns_query rejected */
	assert(awdl_synth_mdns_query(peer_mac, expect_airdrop, sizeof(expect_airdrop), 12u, synth, 84u) == 0u);

	/* Exhaustive truncation sweep (ASan/UBSan bounds check on every prefix length) */
	for (uint32_t trunc = 0u; trunc < nw_awdl_rd16_le(wire + 1u); trunc++) {
		int rc = awdl_parse_tlv_svc_req(wire + 3u, trunc, qname, sizeof(qname), &qlen, &qtype, &flags);
		if (trunc < 15u) /* key_local (16B): need 4B hdr + 9B name + 2B BE qtype */
			assert(rc == -1);
	}
	wlen = nw_awdl_encode_tlv_svc_req(wire, sizeof(wire), key_tcp, sizeof(key_tcp));
	assert(wlen == 21u);
	for (uint32_t trunc = 0u; trunc < nw_awdl_rd16_le(wire + 1u); trunc++) {
		int rc = awdl_parse_tlv_svc_req(wire + 3u, trunc, qname, sizeof(qname), &qlen, &qtype, &flags);
		if (trunc < 17u) /* key_tcp (18B): need 4B hdr + 11B name + 2B BE qtype */
			assert(rc == -1);
	}
	for (uint32_t trunc = 0u; trunc < sizeof(val_fmt2); trunc++) {
		int rc = awdl_parse_tlv_svc_req(val_fmt2, trunc, qname, sizeof(qname), &qlen, &qtype, &flags);
		if (trunc < 14u) /* val_fmt2 (15B): need 2B plen + 11B name + 1B rr_type */
			assert(rc == -1);
	}
	printf("[PASS] test_tlv_0x01_parse_and_mdns_synth (0xc00c/0xc011/0xc017 + QM UDPv6 0xFFFF + bounds)\n");
}

static void test_mdns_resp_ucast_dup_and_qu_query(void)
{
	static const uint8_t tablet_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	static const uint8_t mac_peer[6]   = { 0x6a, 0x7b, 0x8c, 0x9d, 0xae, 0xbf };
	static const uint8_t expect_peer_ip6[16] = {
		0xfe, 0x80, 0, 0, 0, 0, 0, 0,
		0x68, 0x7b, 0x8c, 0xff, 0xfe, 0x9d, 0xae, 0xbf
	};
	uint8_t ip[1400], orig[1400];
	const uint32_t resp_lens[2] = { 733u, 1180u }; /* odd and even large AirDrop responses (>512B!) */

	for (uint32_t t = 0u; t < 2u; t++) {
		uint32_t ip_len = resp_lens[t];
		uint32_t udp_len = ip_len - 40u;
		memset(ip, 0, ip_len);
		ip[0] = 0x60u;
		ip[4] = (uint8_t)(udp_len >> 8);
		ip[5] = (uint8_t)(udp_len & 0xffu);
		ip[6] = 17u;
		ip[7] = 255u;
		awdl_make_eui64_ll(tablet_mac, ip + 8u);
		memcpy(ip + 24u, k_mdns_dst, 16u);
		ip[40] = (uint8_t)(5353u >> 8); ip[41] = (uint8_t)(5353u & 0xffu);
		ip[42] = (uint8_t)(5353u >> 8); ip[43] = (uint8_t)(5353u & 0xffu);
		ip[44] = (uint8_t)(udp_len >> 8); ip[45] = (uint8_t)(udp_len & 0xffu);
		ip[50] = 0x84u; /* QR=1, AA=1 (mDNS Response) */
		ip[55] = 0x03u; /* ANCOUNT=3 */
		for (uint32_t k = 60u; k < ip_len; k++)
			ip[k] = (uint8_t)((k * 37u + t) & 0xffu);
		uint16_t csum = awdl_udpv6_checksum(ip, udp_len);
		ip[46] = (uint8_t)(csum >> 8);
		ip[47] = (uint8_t)(csum & 0xffu);
		assert(verify_udpv6_csum_ffff(ip, ip_len) == 0xffffu);

		/* Must classify as mDNS QR=1 response and be untouched by awdl_patch_mdns_qu */
		assert(awdl_is_mdns_mcast_resp(ip, ip_len) == 1);
		memcpy(orig, ip, ip_len);
		awdl_patch_mdns_qu(ip, ip_len);
		assert(memcmp(ip, orig, ip_len) == 0);

		/* Unicast duplicate rewrite -> dst=fe80::eui64(mac_peer):5353, checksum == 0xFFFF */
		assert(awdl_rewrite_mdns_ucast_ip6(ip, ip_len, mac_peer) == 0);
		assert(memcmp(ip + 24u, expect_peer_ip6, 16u) == 0);
		assert((((uint16_t)ip[42] << 8) | ip[43]) == 5353u);
		assert(memcmp(ip + 48u, orig + 48u, ip_len - 48u) == 0); /* DNS payload intact */
		assert(verify_udpv6_csum_ffff(ip, ip_len) == 0xffffu);
	}

	/* Outbound mDNS Query (QR=0, QU=0, 2 questions): NOT classified as response, QU=1 patched cleanly */
	static const uint8_t q1[] = { 0x08, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0x04, '_', 't', 'c', 'p', 0x05, 'l', 'o', 'c', 'a', 'l', 0x00 };
	static const uint8_t q2[] = { 0x06, 'i', 'p', 'a', 'd', '2', '7', 0x05, 'l', 'o', 'c', 'a', 'l', 0x00 };
	uint32_t dns_len = 12u + (uint32_t)sizeof(q1) + 4u + (uint32_t)sizeof(q2) + 4u;
	uint32_t udp_len = 8u + dns_len;
	uint32_t ip_len = 40u + udp_len;
	memset(ip, 0, ip_len);
	ip[0] = 0x60u;
	ip[4] = (uint8_t)(udp_len >> 8); ip[5] = (uint8_t)(udp_len & 0xffu);
	ip[6] = 17u; ip[7] = 255u;
	awdl_make_eui64_ll(tablet_mac, ip + 8u);
	memcpy(ip + 24u, k_mdns_dst, 16u);
	ip[40] = (uint8_t)(5353u >> 8); ip[41] = (uint8_t)(5353u & 0xffu);
	ip[42] = (uint8_t)(5353u >> 8); ip[43] = (uint8_t)(5353u & 0xffu);
	ip[44] = (uint8_t)(udp_len >> 8); ip[45] = (uint8_t)(udp_len & 0xffu);
	ip[53] = 2u; /* QDCOUNT=2, QR=0 */
	uint32_t off = 60u;
	memcpy(ip + off, q1, sizeof(q1)); off += (uint32_t)sizeof(q1);
	ip[off] = 0x00u; ip[off + 1u] = 0x0cu; ip[off + 2u] = 0x00u; ip[off + 3u] = 0x01u;
	uint32_t q1_cls_off = off + 2u;
	off += 4u;
	memcpy(ip + off, q2, sizeof(q2)); off += (uint32_t)sizeof(q2);
	ip[off] = 0x00u; ip[off + 1u] = 0x1cu; ip[off + 2u] = 0x00u; ip[off + 3u] = 0x01u;
	uint32_t q2_cls_off = off + 2u;
	uint16_t qcsum = awdl_udpv6_checksum(ip, udp_len);
	ip[46] = (uint8_t)(qcsum >> 8); ip[47] = (uint8_t)(qcsum & 0xffu);
	assert(verify_udpv6_csum_ffff(ip, ip_len) == 0xffffu);

	assert(awdl_is_mdns_mcast_resp(ip, ip_len) == 0);
	assert(awdl_rewrite_mdns_ucast_ip6(ip, ip_len, mac_peer) == -1);
	awdl_patch_mdns_qu(ip, ip_len);
	assert(ip[q1_cls_off] == 0x80u && ip[q1_cls_off + 1u] == 0x01u); /* QU=1 */
	assert(ip[q2_cls_off] == 0x80u && ip[q2_cls_off + 1u] == 0x01u); /* QU=1 */
	assert(verify_udpv6_csum_ffff(ip, ip_len) == 0xffffu);

	/* RFC 8200 zero-checksum corner case (~sum == 0 -> transmitted as 0xFFFF) */
	uint8_t zbuf[60];
	memset(zbuf, 0, sizeof(zbuf));
	zbuf[0] = 0x60u; zbuf[5] = 20u; zbuf[6] = 17u; zbuf[7] = 255u;
	awdl_make_eui64_ll(tablet_mac, zbuf + 8u);
	memcpy(zbuf + 24u, k_mdns_dst, 16u);
	zbuf[40] = 0x14u; zbuf[41] = 0xe9u;
	zbuf[42] = 0x14u; zbuf[43] = 0xe9u;
	zbuf[45] = 20u;
	uint16_t raw_c = awdl_udpv6_checksum(zbuf, 20u);
	/* Put raw_c into DNS payload [58..59] so remaining sum becomes 0xFFFF -> ~sum == 0x0000 */
	zbuf[58] = (uint8_t)(raw_c >> 8);
	zbuf[59] = (uint8_t)(raw_c & 0xffu);
	uint16_t zero_mapped = awdl_udpv6_checksum(zbuf, 20u);
	assert(zero_mapped == 0xffffu);
	zbuf[46] = (uint8_t)(zero_mapped >> 8);
	zbuf[47] = (uint8_t)(zero_mapped & 0xffu);
	assert(verify_udpv6_csum_ffff(zbuf, sizeof(zbuf)) == 0xffffu);
	printf("[PASS] test_mdns_resp_ucast_dup_and_qu_query (QR=1 ucast dup 0xFFFF + QU=1 query intact)\n");
}

static void test_mcast_repeater_and_stat_ratelimit(void)
{
	assert(AWDL_MCAST_MAX_LEN == 1414u);
	assert(AWDL_MCAST_SLOTS == 2u);

	/* Both empty -> slot 0 */
	uint8_t rem0[2] = { 0u, 0u }, resp0[2] = { 0u, 0u };
	assert(awdl_select_mcast_slot(rem0, resp0, 1u) == 0);

	/* Slot 0 active mDNS QR=1 response -> ND/MLD MUST take slot 1 (never clobber slot 0) */
	uint8_t rem1[2] = { 12u, 0u }, resp1[2] = { 1u, 0u };
	assert(awdl_select_mcast_slot(rem1, resp1, 0u) == 1);

	/* Slot 0 active mDNS resp, slot 1 active ND/MLD -> second mDNS resp preempts ND/MLD slot 1 */
	uint8_t rem2[2] = { 12u, 15u }, resp2[2] = { 1u, 0u };
	assert(awdl_select_mcast_slot(rem2, resp2, 1u) == 1);

	/* Both slots active mDNS QR=1 responses -> ND/MLD rejected (-1); newer mDNS resp replaces older (smaller rem) */
	uint8_t rem3[2] = { 5u, 14u }, resp3[2] = { 1u, 1u };
	assert(awdl_select_mcast_slot(rem3, resp3, 0u) == -1);
	assert(awdl_select_mcast_slot(rem3, resp3, 1u) == 0);
	uint8_t rem4[2] = { 16u, 3u }, resp4[2] = { 1u, 1u };
	assert(awdl_select_mcast_slot(rem4, resp4, 1u) == 1);

	/* AWDL 5s/60s stat rate-limit predicate */
	assert(awdl_should_log_stat(15000u, 10000u, 10000u, 0) == 1);  /* first 30s -> log every 5s */
	assert(awdl_should_log_stat(35000u, 10000u, 30000u, 0) == 1);  /* 25s < 30s -> log */
	assert(awdl_should_log_stat(40000u, 10000u, 35000u, 0) == 0);  /* >= 30s, unchanged, 5s < 60s -> skip */
	assert(awdl_should_log_stat(40000u, 10000u, 35000u, 1) == 1);  /* >= 30s, changed -> log */
	assert(awdl_should_log_stat(94999u, 10000u, 35000u, 0) == 0);  /* 59.999s < 60s -> skip */
	assert(awdl_should_log_stat(95000u, 10000u, 35000u, 0) == 1);  /* 60s -> log */
	printf("[PASS] test_mcast_repeater_and_stat_ratelimit (1414B 2-slot QR=1 guard + 5s/60s stat)\n");
}

static void test_dark_suspend_resume_and_pm_state_machine(void)
{
	struct awdl_pm_state pm;
	uint32_t i;

	/* Command constants must be disjoint from boolean boot-arg values (0 / 1). */
	assert(NW_AWDL_CMD_SCREEN_OFF == 0x100);
	assert(NW_AWDL_CMD_SCREEN_ON == 0x101);
	assert(NW_AWDL_CMD_PM_SUSPEND == 0x102);
	assert(NW_AWDL_CMD_PM_RESUME == 0x103);

	/* 1) Completely inert when disabled (AS_OFF, awdl-probe=0). */
	memset(&pm, 0, sizeof(pm));
	awdl_pm_on_screen_off(&pm, 5000u);
	assert(pm.st == AS_OFF && pm.busy == 0u && pm.dark_screen == 0u);
	assert(awdl_pm_on_screen_on(&pm) == AWDL_ACT_NONE && pm.st == AS_OFF);
	awdl_pm_request_pm_suspend(&pm);
	assert(pm.st == AS_OFF && pm.pm_pending == 0u && pm.susp_mask == 0u);
	assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_PM) == AWDL_ACT_NONE && pm.st == AS_OFF);
	assert(awdl_pm_on_pm_resume(&pm) == AWDL_ACT_NONE && pm.st == AS_OFF);
	assert(awdl_pm_step_check(&pm, 10000u) == AWDL_ACT_NONE);
	awdl_pm_note_xfer(&pm, 10000u);
	assert(pm.has_xfer == 0u);

	/* 2) Early-boot dark-suspend with zero prior AirDrop xfer (now < 10000ms):
	 *    must suspend right at 1.5s, NOT falsely wait for 10s! */
	awdl_pm_enable(&pm);
	assert(pm.st == AS_SETTLE && pm.busy == 1u);
	pm.st = AS_ACTIVE;
	pm.vfl = VFL_CREATED | VFL_TX_ATTACHED | VFL_BSSID_DP | VFL_BSSID_PEER | VFL_STARTED | VFL_UP;
	awdl_pm_on_screen_off(&pm, 5000u);
	assert(pm.dark_screen == 1u && pm.dark_since == 5000u);
	/* Redundant screen-off call must NOT reset dark_since */
	awdl_pm_on_screen_off(&pm, 6000u);
	assert(pm.dark_since == 5000u);
	/* Underflow guard: now < dark_since -> 0 */
	assert(awdl_should_dark_suspend(&pm, 4999u) == 0);
	assert(awdl_pm_step_check(&pm, 6499u) == AWDL_ACT_NONE);
	assert(awdl_pm_step_check(&pm, 6500u) == AWDL_ACT_TEARDOWN_DARK);

	/* Commit dark-suspend + simulated vdev_down_all */
	assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_DARK) == AWDL_ACT_TEARDOWN_DARK);
	assert(pm.st == AS_SUSPENDED && pm.busy == 0u && pm.susp_mask == AWDL_SUSP_DARK);
	pm.vfl = 0u;
	pm.has_xfer = 0u;
	pm.last_xfer_ms = 0u;
	/* Double-suspend guard: already AS_SUSPENDED + vfl==0 -> AWDL_ACT_NONE */
	assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_DARK) == AWDL_ACT_NONE);
	assert(awdl_pm_step_check(&pm, 9000u) == AWDL_ACT_NONE);

	/* Immediate dark-resume on screenOff == 0 -> AS_OPEN + busy == 1 */
	assert(awdl_pm_on_screen_on(&pm) == AWDL_ACT_RESUME_OPEN);
	assert(pm.st == AS_OPEN && pm.busy == 1u && pm.dark_screen == 0u && pm.susp_mask == 0u);
	/* Double screen-on is a no-op */
	assert(awdl_pm_on_screen_on(&pm) == AWDL_ACT_NONE && pm.st == AS_OPEN);

	/* 3) Active AirDrop transfer deferral (10s grace after last rx_data / tx_ok) */
	pm.st = AS_ACTIVE;
	pm.vfl = VFL_CREATED | VFL_UP;
	awdl_pm_note_xfer(&pm, 20000u);
	assert(pm.has_xfer == 1u && pm.last_xfer_ms == 20000u);
	awdl_pm_on_screen_off(&pm, 21000u);
	/* At 22500: screenOff >= 1.5s, but xfer was 2.5s ago (< 10s) -> DEFER! */
	assert(awdl_pm_step_check(&pm, 22500u) == AWDL_ACT_NONE);
	/* Mid-transfer packet extends grace window */
	awdl_pm_note_xfer(&pm, 28000u);
	assert(awdl_should_dark_suspend(&pm, 27999u) == 0); /* underflow guard */
	assert(awdl_pm_step_check(&pm, 37999u) == AWDL_ACT_NONE);
	assert(awdl_pm_step_check(&pm, 38000u) == AWDL_ACT_TEARDOWN_DARK);
	assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_DARK) == AWDL_ACT_TEARDOWN_DARK);
	pm.vfl = 0u;
	pm.has_xfer = 0u;

	/* 4) S2Idle WoW/M3 while already dark-suspended + 15s watchdog wake (screenOff == 1) */
	awdl_pm_request_pm_suspend(&pm);
	assert(pm.pm_pending == 0u && pm.susp_mask == (AWDL_SUSP_DARK | AWDL_SUSP_PM) && pm.busy == 0u);
	assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_PM) == AWDL_ACT_NONE);
	/* 15s watchdog wake with screenOff STILL 1: MUST stay AS_SUSPENDED & busy == 0! */
	awdl_pm_on_screen_off(&pm, 53000u);
	assert(awdl_pm_on_pm_resume(&pm) == AWDL_ACT_NONE);
	assert(pm.st == AS_SUSPENDED && pm.susp_mask == AWDL_SUSP_DARK && pm.busy == 0u);
	/* Second S2Idle cycle + screen-ON wake (screen flips ON before nw_wifi_pm_resume runs):
	 * on_screen_on must NOT resume prematurely while AWDL_SUSP_PM is still held! */
	awdl_pm_request_pm_suspend(&pm);
	assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_PM) == AWDL_ACT_NONE);
	assert(awdl_pm_on_screen_on(&pm) == AWDL_ACT_NONE);
	assert(pm.st == AS_SUSPENDED && pm.susp_mask == AWDL_SUSP_PM && pm.busy == 0u);
	assert(awdl_pm_on_pm_resume(&pm) == AWDL_ACT_RESUME_OPEN);
	assert(pm.st == AS_OPEN && pm.susp_mask == 0u && pm.busy == 1u);

	/* 5) S2Idle WoW/M3 suspend while awdl0 is STILL active (active transfer / < 1.5s dark) */
	pm.st = AS_ACTIVE;
	pm.vfl = VFL_CREATED | VFL_STARTED | VFL_UP;
	awdl_pm_note_xfer(&pm, 60000u);
	awdl_pm_on_screen_off(&pm, 60500u);
	assert(awdl_pm_step_check(&pm, 60600u) == AWDL_ACT_NONE);
	awdl_pm_request_pm_suspend(&pm);
	assert(pm.pm_pending == 1u);
	assert(awdl_pm_step_check(&pm, 60600u) == AWDL_ACT_TEARDOWN_PM);
	assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_PM) == AWDL_ACT_TEARDOWN_PM);
	assert(pm.st == AS_SUSPENDED && pm.pm_pending == 0u && pm.busy == 0u);
	assert(pm.susp_mask == (AWDL_SUSP_DARK | AWDL_SUSP_PM));
	pm.vfl = 0u;
	pm.has_xfer = 0u;
	/* Safety-net nw_awdl_probe_suspend inside nw_wifi_pm_suspend is now an idempotent no-op */
	assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_PM) == AWDL_ACT_NONE);
	/* Watchdog wake with screenOff == 1 keeps awdl0 suspended */
	assert(awdl_pm_on_pm_resume(&pm) == AWDL_ACT_NONE);
	assert(pm.st == AS_SUSPENDED && pm.susp_mask == AWDL_SUSP_DARK && pm.busy == 0u);

	/* 6) Failed WoW suspend recovery with screen ON vs screen OFF */
	assert(awdl_pm_on_screen_on(&pm) == AWDL_ACT_RESUME_OPEN);
	pm.st = AS_ACTIVE;
	pm.vfl = VFL_CREATED | VFL_UP;
	awdl_pm_request_pm_suspend(&pm);
	assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_PM) == AWDL_ACT_TEARDOWN_PM);
	pm.vfl = 0u;
	/* WoW suspend failed with screen ON -> NW_AWDL_CMD_PM_RESUME immediately recovers to AS_OPEN */
	assert(awdl_pm_on_pm_resume(&pm) == AWDL_ACT_RESUME_OPEN);
	assert(pm.st == AS_OPEN && pm.susp_mask == 0u && pm.busy == 1u);

	/* 7) Rapid lock/unlock stress (100 cycles: short <1.5s bounces + AS_OPEN bounce + full cycles) */
	pm.st = AS_ACTIVE;
	pm.vfl = VFL_CREATED | VFL_UP;
	for (i = 0u; i < 100u; i++) {
		uint64_t t = 100000u + (uint64_t)i * 5000u;
		/* Short <1.5s bounce must NOT tear down vdev1 */
		awdl_pm_on_screen_off(&pm, t);
		assert(awdl_pm_step_check(&pm, t + 1000u) == AWDL_ACT_NONE);
		assert(awdl_pm_on_screen_on(&pm) == AWDL_ACT_NONE);
		assert(pm.st == AS_ACTIVE && pm.vfl != 0u && pm.busy == 1u);

		/* Full >=1.5s dark-suspend -> unlock -> re-lock before AS_OPEN completes -> unlock */
		awdl_pm_on_screen_off(&pm, t + 1500u);
		assert(awdl_pm_step_check(&pm, t + 3000u) == AWDL_ACT_TEARDOWN_DARK);
		assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_DARK) == AWDL_ACT_TEARDOWN_DARK);
		pm.vfl = 0u;
		assert(awdl_pm_on_screen_on(&pm) == AWDL_ACT_RESUME_OPEN);
		assert(pm.st == AS_OPEN && pm.busy == 1u);
		/* Screen turns back OFF before AS_OPEN runs -> immediately cancel open without vdev_up */
		awdl_pm_on_screen_off(&pm, t + 3010u);
		assert(awdl_pm_step_check(&pm, t + 3010u) == AWDL_ACT_TEARDOWN_DARK);
		assert(awdl_pm_commit_suspend(&pm, AWDL_SUSP_DARK) == AWDL_ACT_TEARDOWN_DARK);
		assert(pm.st == AS_SUSPENDED && pm.busy == 0u);
		/* Final unlock completes cycle cleanly */
		assert(awdl_pm_on_screen_on(&pm) == AWDL_ACT_RESUME_OPEN);
		assert(pm.st == AS_OPEN && pm.busy == 1u);
		pm.st = AS_ACTIVE;
		pm.vfl = VFL_CREATED | VFL_UP;
	}
	printf("[PASS] test_dark_suspend_resume_and_pm_state_machine (1.5s dark + 10s xfer grace + S2Idle + 100x lock/unlock)\n");
}

int main(void)
{
	test_card_caps();
	test_tlv_0x06_svc_param();
	test_tlv_0x01_svc_req_and_ioc120_browse();
	test_tlv_0x02_svc_resp_ptr_txt_srv();
	test_ring_buffer_wrap_and_bounds();
	test_tlv_0x01_parse_and_mdns_synth();
	test_mdns_resp_ucast_dup_and_qu_query();
	test_mcast_repeater_and_stat_ratelimit();
	test_dark_suspend_resume_and_pm_state_machine();
	printf("ALL NATIVE 24B156 AIRDROP BRIDGE UNIT TESTS PASSED!\n");
	return 0;
}

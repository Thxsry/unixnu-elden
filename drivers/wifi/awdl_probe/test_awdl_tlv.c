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

int main(void)
{
	test_card_caps();
	test_tlv_0x06_svc_param();
	test_tlv_0x01_svc_req_and_ioc120_browse();
	test_tlv_0x02_svc_resp_ptr_txt_srv();
	test_ring_buffer_wrap_and_bounds();
	printf("ALL NATIVE 24B156 AIRDROP BRIDGE UNIT TESTS PASSED!\n");
	return 0;
}

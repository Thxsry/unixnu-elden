/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan test suite for SM8750P Iris VPU35 H.264 & HEVC Hardware Video Encoding.
 * Covers:
 *   1. VPU35 (iris_vpu33_buf_size) encoder buffer sizes at 720p/1080p/4K (H.264 & HEVC, STAGE_1 & STAGE_2)
 *   2. HFIv2 encoder property packet byte layout, ports, payload types & endianness
 *   3. Annex-B -> AVCC/HVCC + avcC/hvcC box builders including HEVC SPS 00 00 03 EPB unescaping
 *   4. Base64 + VTPV 'sbuf' atom tree parser & verification (first IDR 'fdsc' vs P-frame 'sary' NotSync)
 *   5. 'Eemt' 16 KiB fragmentation & byte-exact reassembly (1-chunk, exact-boundary, >64 KiB multi-chunk)
 *   6. Malformed/fault input bounds & overflow guards */
#include "EldenIrisEncHfi.h"
#include "EldenIrisHfi.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint64_t rd_be64(const uint8_t *p)
{
    return ((uint64_t)rd_be32(p) << 32) | rd_be32(p + 4u);
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4u) << 32);
}

/* ---------------- Test 1: SM8750 VPU35 (iris_vpu33_buf_size) Reference Verification ---------------- */

static uint32_t ref_align(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }

static uint32_t ref_bin_bs(uint32_t w, uint32_t h, uint32_t rc)
{
    uint32_t ah = ref_align(h, 32u), aw = ref_align(w, 32u);
    uint64_t fs = (uint64_t)w * h * 3ULL;
    uint32_t mbs = (ref_align(ah, 16u) * ref_align(aw, 16u)) / 256u;
    if (mbs < 3680u) fs <<= 1;
    else if (mbs <= 36864u) fs >>= 2;
    else fs >>= 3;
    if (rc == ELDEN_IRIS_ENC_RC_OFF || rc == ELDEN_IRIS_ENC_RC_CQ) fs <<= 1;
    fs = (fs * 5ULL) / 4ULL;
    return ref_align((uint32_t)fs, 4096u);
}

static void test_vpu35_buffer_sizes(void)
{
    const struct { uint32_t w, h; const char *name; } cases[3] = {
        { 1280u, 720u,  "720p"  },
        { 1920u, 1080u, "1080p" },
        { 3840u, 2160u, "4K"    },
    };
    const uint32_t codecs[2] = { IRIS_HFI_CODEC_ENC_AVC, IRIS_HFI_CODEC_ENC_HEVC };
    const uint32_t stages[2] = { IRIS_HFI_STAGE_1, IRIS_HFI_STAGE_2 };

    for (unsigned c = 0u; c < 2u; ++c) {
        const uint32_t codec = codecs[c];
        const int is_hevc = (codec == IRIS_HFI_CODEC_ENC_HEVC);
        const uint32_t lcu = is_hevc ? 32u : 16u;
        uint32_t prev_dpb = 0u, prev_line = 0u, prev_comv = 0u;

        for (unsigned r = 0u; r < 3u; ++r) {
            const uint32_t w = cases[r].w, h = cases[r].h;
            const uint32_t cw = ref_align(w, lcu), ch = ref_align(h, lcu);

            for (unsigned s = 0u; s < 2u; ++s) {
                const uint32_t st = stages[s];
                const uint32_t rc = (st == IRIS_HFI_STAGE_1)
                    ? ELDEN_IRIS_ENC_RC_CBR_CFR : ELDEN_IRIS_ENC_RC_VBR_CFR;
                EldenIrisEncBufSizes sz;
                CHECK(elden_iris_vpu35_enc_buf_sizes(codec, w, h, st, rc, &sz) == 0);
                CHECK(sz.coded_w == cw);
                CHECK(sz.coded_h == ch);
                CHECK(sz.arp == 204800u);
                CHECK(sz.bitstream_count == 4u);
                CHECK((sz.bitstream & 4095u) == 0u);
                CHECK((sz.nv12_size & 4095u) == 0u);
                CHECK(sz.nv12_stride == ref_align(w, 256u));
                CHECK(sz.nv12_scan_y == ref_align(h, 32u));
                CHECK(sz.nv12_scan_uv == sz.nv12_scan_y / 2u);

                /* Independent Linux iris_vpu33_buf_size verification for BIN */
                uint32_t bs = ref_align(ref_bin_bs(cw, ch, rc), 256u);
                uint32_t total = (st == IRIS_HFI_STAGE_2) ? 3u : 1u;
                uint32_t bitbin = (st == IRIS_HFI_STAGE_2)
                    ? ref_align((uint32_t)((uint64_t)bs * 17ULL / 10ULL), 256u)
                    : ref_align(cw * ch * 3u, 256u);
                uint32_t single = ref_align(bitbin / 2u, 256u);
                uint32_t sao = 64u * (((cw + 32u) * (ch + 32u)) >> 10) + 384u;
                uint32_t exp_bin = ref_align(ref_align(sao + single, 256u) * 4u, 256u) * total + 512u;
                CHECK(sz.bin == exp_bin);

                /* Independent verification for DPB (8-bit UBWC recon, num_ref=1 -> *4 + 4096) */
                uint32_t ah32 = ref_align(ch, 32u), ch32 = ref_align(ch >> 1, 32u);
                uint32_t aw128 = ref_align(cw, 128u);
                uint32_t mstr = ref_align((cw + 31u) / 32u, 64u);
                uint32_t mh = ref_align((ch + 7u) / 8u, 16u);
                uint32_t msz = ref_align(mstr * mh, 4096u);
                uint32_t exp_dpb = ((ah32 + ch32) * aw128 + 2u * msz) * 4u + 4096u;
                CHECK(sz.dpb == exp_dpb);

                /* Independent verification for output BITSTREAM size */
                uint32_t aw32 = ref_align(cw, 32u), ah32o = ref_align(ch, 32u);
                uint64_t area = (uint64_t)aw32 * ah32o;
                uint64_t obs = area * 3ULL;
                if (area > 4096ULL * 2176ULL) obs >>= 3;
                else if (area > 1280ULL * 720ULL) obs >>= 2;
                CHECK(sz.bitstream == ref_align((uint32_t)obs, 4096u));

                /* Sanity bounds: positive and non-absurd */
                CHECK(sz.comv > 0u && sz.comv < (64u << 20));
                CHECK(sz.non_comv > 100000u && sz.non_comv < (64u << 20));
                CHECK(sz.line > 500000u && sz.line < (64u << 20));

                /* Verify CQ / RC_OFF doubles bitstream (before 4K align) when smaller than YUV size */
                if (r >= 1u) {
                    EldenIrisEncBufSizes sz_cq;
                    CHECK(elden_iris_vpu35_enc_buf_sizes(codec, w, h, st, ELDEN_IRIS_ENC_RC_CQ, &sz_cq) == 0);
                    CHECK(sz_cq.bitstream == ref_align((uint32_t)(obs << 1), 4096u));
                }
            }

            /* Monotonicity across 720p -> 1080p -> 4K */
            EldenIrisEncBufSizes s2;
            CHECK(elden_iris_vpu35_enc_buf_sizes(codec, w, h, IRIS_HFI_STAGE_2, ELDEN_IRIS_ENC_RC_VBR_CFR, &s2) == 0);
            CHECK(s2.dpb > prev_dpb);
            CHECK(s2.line > prev_line);
            CHECK(s2.comv > prev_comv);
            prev_dpb = s2.dpb;
            prev_line = s2.line;
            prev_comv = s2.comv;

            printf("  [VPU35] %-4s %-5s: bin=%u comv=%u non_comv=%u line=%u dpb=%u bs=%u nv12=%u\n",
                   is_hevc ? "HEVC" : "H264", cases[r].name,
                   s2.bin, s2.comv, s2.non_comv, s2.line, s2.dpb, s2.bitstream, s2.nv12_size);
        }
    }

    /* HEVC NON_COMV includes +256 SIZE_ONE_SLICE_BUF difference vs AVC on 1920x1088 */
    EldenIrisEncBufSizes avc1080, hevc1080;
    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_AVC, 1920u, 1080u, IRIS_HFI_STAGE_2, 0u, &avc1080) == 0);
    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_HEVC, 1920u, 1080u, IRIS_HFI_STAGE_2, 0u, &hevc1080) == 0);
    CHECK(avc1080.coded_w == 1920u && avc1080.coded_h == 1088u);
    CHECK(hevc1080.coded_w == 1920u && hevc1080.coded_h == 1088u);
    CHECK(avc1080.dpb == hevc1080.dpb);
}

/* ---------------- Test 2: HFIv2 Encoder Property Packet Layout & Endianness ---------------- */

typedef struct FoundProp {
    int      found;
    uint32_t port;
    uint32_t pinfo;
    uint32_t pay_len;
    uint32_t u0;
    uint32_t u1;
} FoundProp;

static FoundProp find_hfi_prop(const uint8_t *buf, uint32_t len, uint32_t want_type)
{
    FoundProp fp;
    memset(&fp, 0, sizeof(fp));
    CHECK(len >= sizeof(IrisHfiHeader));
    IrisHfiHeader hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    CHECK(hdr.size == len);
    uint32_t off = (uint32_t)sizeof(IrisHfiHeader);
    uint32_t seen = 0u;
    while (off + sizeof(IrisHfiPacket) <= len) {
        IrisHfiPacket pkt;
        memcpy(&pkt, buf + off, sizeof(pkt));
        CHECK(pkt.size >= sizeof(IrisHfiPacket));
        CHECK((pkt.size & 3u) == 0u);
        CHECK(off + pkt.size <= len);
        const uint32_t plen = pkt.size - (uint32_t)sizeof(IrisHfiPacket);
        if (pkt.type == want_type) {
            fp.found = 1;
            fp.port = pkt.port;
            fp.pinfo = pkt.payload_info;
            fp.pay_len = plen;
            if (plen >= 4u) fp.u0 = rd_le32(buf + off + sizeof(IrisHfiPacket));
            if (plen >= 8u) fp.u1 = rd_le32(buf + off + sizeof(IrisHfiPacket) + 4u);
        }
        off += pkt.size;
        seen++;
    }
    CHECK(off == len);
    CHECK(seen == hdr.num_packets);
    return fp;
}

static void test_hfi_packets(void)
{
    EldenIrisHfi hfi;
    memset(&hfi, 0, sizeof(hfi));
    uint8_t pkt[4096];

    /* 2a. H.264 1080p VBR (STAGE_2, High profile -> CABAC=1, BT.709 limited) */
    EldenIrisEncConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = ELDEN_IRIS_ENC_CODEC_H264;
    cfg.width = 1920u;
    cfg.height = 1080u;
    cfg.fpsNum = 60000u;
    cfg.fpsDen = 1001u;
    cfg.bitrate = 8000000u;
    cfg.peakBitrate = 12000000u;
    cfg.gopFrames = 120u;
    cfg.profile = ELDEN_IRIS_ENC_H264_PROF_HIGH;
    cfg.level = 0u; /* auto -> 4.2 (13) */
    cfg.rcMode = ELDEN_IRIS_ENC_RC_VBR_CFR;
    cfg.colorPrimaries = 1u;
    cfg.transferFn = 1u;
    cfg.ycbcrMatrix = 1u;
    cfg.fullRange = 0u;

    uint32_t n = elden_iris_enc_hfi_build_port_none(&hfi, 7u, &cfg, pkt, sizeof(pkt));
    CHECK(n == sizeof(IrisHfiHeader) + 3u * (sizeof(IrisHfiPacket) + 4u));
    IrisHfiHeader hdr;
    memcpy(&hdr, pkt, sizeof(hdr));
    CHECK(hdr.session_id == 7u && hdr.num_packets == 3u);
    FoundProp fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_CODEC);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_NONE && fp.pinfo == IRIS_HFI_PAYLOAD_U32_ENUM && fp.u0 == IRIS_HFI_CODEC_ENC_AVC);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_STAGE);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_NONE && fp.pinfo == IRIS_HFI_PAYLOAD_U32 && fp.u0 == IRIS_HFI_STAGE_2);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_PIPE);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_NONE && fp.pinfo == IRIS_HFI_PAYLOAD_U32 && fp.u0 == 4u);

    n = elden_iris_enc_hfi_build_port_raw(&hfi, 7u, &cfg, 2048u, 1088u, pkt, sizeof(pkt));
    CHECK(n > 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_COLOR_FORMAT);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.pinfo == IRIS_HFI_PAYLOAD_U32_ENUM && fp.u0 == IRIS_HFI_COLOR_FMT_NV12);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_RAW_RESOLUTION);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.pinfo == IRIS_HFI_PAYLOAD_32_PACKED && fp.u0 == ((1920u << 16) | 1080u));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_CROP_OFFSETS);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.pinfo == IRIS_HFI_PAYLOAD_64_PACKED && fp.u0 == 0u && fp.u1 == 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_LINEAR_STRIDE_SCAN);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.pinfo == IRIS_HFI_PAYLOAD_64_PACKED &&
          fp.u0 == ((2048u << 16) | 1088u) && fp.u1 == ((2048u << 16) | 544u));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_SIGNAL_COLOR_INFO);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.pinfo == IRIS_HFI_PAYLOAD_32_PACKED);
    /* BT.709: matrix=1, transfer=1, primaries=1, cdp=1(bit24), fr=0(bit25), vfmt=5(bits28:26), vstp=1(bit29) */
    CHECK(fp.u0 == (1u | (1u << 8) | (1u << 16) | (1u << 24) | (5u << 26) | (1u << 29)));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_BUF_HOST_MAX_COUNT);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.u0 == 64u);

    n = elden_iris_enc_hfi_build_rc_caps(&hfi, 7u, &cfg, pkt, sizeof(pkt));
    CHECK(n > 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_TOTAL_BITRATE);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.u0 == 8000000u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_TOTAL_PEAK_BITRATE);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.u0 == 12000000u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_MAX_GOP_FRAMES);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.u0 == 120u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_MIN_QP_PACKED);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.u0 == (1u | (1u << 8) | (1u << 16) | (7u << 24)));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_MAX_QP_PACKED);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.u0 == (51u | (51u << 8) | (51u << 16) | (7u << 24)));

    n = elden_iris_enc_hfi_build_port_bitstream(&hfi, 7u, &cfg, pkt, sizeof(pkt));
    CHECK(n > 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_BITSTREAM_RES);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.pinfo == IRIS_HFI_PAYLOAD_32_PACKED &&
          fp.u0 == ((1920u << 16) | 1088u));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_CROP_OFFSETS);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.pinfo == IRIS_HFI_PAYLOAD_64_PACKED &&
          fp.u0 == 0u && fp.u1 == 8u); /* 1088 - 1080 = 8 bottom crop */
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_FRAME_RATE);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.pinfo == IRIS_HFI_PAYLOAD_Q16 &&
          fp.u0 == (uint32_t)((60000ULL << 16) / 1001ULL));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_PROFILE);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.pinfo == IRIS_HFI_PAYLOAD_U32_ENUM && fp.u0 == 4u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_LEVEL);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.pinfo == IRIS_HFI_PAYLOAD_U32_ENUM && fp.u0 == 13u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_RATE_CONTROL);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.pinfo == IRIS_HFI_PAYLOAD_U32_ENUM && fp.u0 == 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_TIME_DELTA_RC);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.pinfo == IRIS_HFI_PAYLOAD_U32 && fp.u0 == 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_MAX_B_FRAMES);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.u0 == 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_SEQ_HEADER_MODE);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.pinfo == IRIS_HFI_PAYLOAD_U32_ENUM && fp.u0 == 4u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_CABAC_SESSION);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.u0 == 1u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_BUF_HOST_MAX_COUNT);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.u0 == 64u);

    /* 2b. HEVC 720p CBR (STAGE_1, 32-aligned height -> 736, cropB=16, NO CABAC) */
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = ELDEN_IRIS_ENC_CODEC_HEVC;
    cfg.width = 1280u;
    cfg.height = 720u;
    cfg.fpsNum = 30u;
    cfg.fpsDen = 1u;
    cfg.bitrate = 3000000u;
    cfg.rcMode = ELDEN_IRIS_ENC_RC_CBR_CFR;
    cfg.fullRange = 1u;

    n = elden_iris_enc_hfi_build_port_none(&hfi, 9u, &cfg, pkt, sizeof(pkt));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_CODEC);
    CHECK(fp.found && fp.u0 == IRIS_HFI_CODEC_ENC_HEVC);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_STAGE);
    CHECK(fp.found && fp.u0 == IRIS_HFI_STAGE_1);

    n = elden_iris_enc_hfi_build_port_raw(&hfi, 9u, &cfg, 1280u, 736u, pkt, sizeof(pkt));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_SIGNAL_COLOR_INFO);
    CHECK(fp.found && ((fp.u0 >> 25) & 1u) == 1u && ((fp.u0 >> 29) & 1u) == 1u);

    n = elden_iris_enc_hfi_build_rc_caps(&hfi, 9u, &cfg, pkt, sizeof(pkt));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_TOTAL_PEAK_BITRATE);
    CHECK(fp.found && fp.u0 == 3000000u); /* CBR auto peak >= bitrate */
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_CABAC_SESSION);
    CHECK(!fp.found); /* H.264 only! */

    n = elden_iris_enc_hfi_build_port_bitstream(&hfi, 9u, &cfg, pkt, sizeof(pkt));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_BITSTREAM_RES);
    CHECK(fp.found && fp.u0 == ((1280u << 16) | 736u));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_CROP_OFFSETS);
    CHECK(fp.found && fp.u0 == 0u && fp.u1 == 16u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_CABAC_SESSION);
    CHECK(!fp.found); /* H.264 only! */

    /* 2c. COMV count + dynamic param packets */
    n = elden_iris_enc_hfi_build_comv_count(&hfi, 9u, 4u, pkt, sizeof(pkt));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_COMV_BUFFER_COUNT);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_BITSTREAM && fp.u0 == 4u);

    n = elden_iris_enc_hfi_build_dyn_param(&hfi, 9u, ELDEN_IRIS_ENC_PARAM_REQUEST_SYNC_FRAME, 2u, pkt, sizeof(pkt));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_REQ_SYNC_FRAME);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.pinfo == IRIS_HFI_PAYLOAD_U32_ENUM && fp.u0 == 2u);

    n = elden_iris_enc_hfi_build_dyn_param(&hfi, 9u, ELDEN_IRIS_ENC_PARAM_BITRATE, 6000000u, pkt, sizeof(pkt));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_TOTAL_BITRATE);
    CHECK(fp.found && fp.port == IRIS_HFI_PORT_RAW && fp.u0 == 6000000u);
}

/* ---------------- Test 3: Annex-B -> AVCC/HVCC + avcC / hvcC (with HEVC 00 00 03 EPB!) ---------------- */

static void test_annexb_and_config_boxes(void)
{
    /* 3a. H.264 IDR with 4B & 3B start codes: SPS (7) + PPS (8) + SEI (6) + IDR (5) */
    const uint8_t h264_annex[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28, 0xac, 0xd9, 0x40, /* SPS: High L4.0 (7B) */
        0x00, 0x00, 0x01,       0x68, 0xeb, 0xe3, 0xcb, 0x22,             /* PPS (5B) */
        0x00, 0x00, 0x01,       0x06, 0x05, 0x01, 0xaa,                   /* SEI (4B) */
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x11, 0x22        /* IDR (6B) */
    };
    uint8_t avcc_out[128];
    EldenIrisEncNaluInfo ni;
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_H264, h264_annex, sizeof(h264_annex),
                                        avcc_out, sizeof(avcc_out), &ni) == 0);
    CHECK(ni.nal_count == 4u);
    CHECK(ni.is_keyframe == 1u);
    CHECK(ni.has_sps == 1u && ni.sps_len == 7u);
    CHECK(ni.has_pps == 1u && ni.pps_len == 5u);
    /* Parameter sets stripped -> only SEI (4+4) + IDR (4+6) = 18 bytes */
    CHECK(ni.avcc_len == 18u);
    CHECK(rd_be32(avcc_out + 0u) == 4u && avcc_out[4] == 0x06u);
    CHECK(rd_be32(avcc_out + 8u) == 6u && avcc_out[12] == 0x65u);

    /* Build avcC & round-trip via elden_iris_parse_avcc */
    uint8_t avcc_box[64];
    uint32_t avcc_box_len = elden_iris_enc_build_avcc(
        h264_annex + ni.sps_off, ni.sps_len,
        h264_annex + ni.pps_off, ni.pps_len,
        avcc_box, sizeof(avcc_box));
    CHECK(avcc_box_len == 11u + 7u + 5u + 4u); /* High profile (0x64) includes 4B ISO 14496-15 chroma/bitdepth ext */
    CHECK(avcc_box[0] == 1u && avcc_box[1] == 0x64u && avcc_box[2] == 0x00u && avcc_box[3] == 0x28u);
    CHECK(avcc_box[4] == 0xffu && avcc_box[5] == 0xe1u);
    CHECK(rd_be16(avcc_box + 6u) == 7u);
    CHECK(rd_be16(avcc_box + 8u + 7u + 1u) == 5u);
    uint8_t rt_annex[64];
    uint8_t rt_nls = 0u;
    uint32_t rt_len = elden_iris_parse_avcc(avcc_box, avcc_box_len, rt_annex, sizeof(rt_annex), &rt_nls);
    CHECK(rt_nls == 4u && rt_len == (4u + 7u + 4u + 5u));
    CHECK(memcmp(rt_annex + 4u, h264_annex + ni.sps_off, 7u) == 0);
    CHECK(memcmp(rt_annex + 15u, h264_annex + ni.pps_off, 5u) == 0);

    /* 3b. H.264 P-frame (type 1) */
    const uint8_t h264_p[] = { 0x00, 0x00, 0x01, 0x41, 0x9a, 0x01, 0x02, 0x03 };
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_H264, h264_p, sizeof(h264_p),
                                        avcc_out, sizeof(avcc_out), &ni) == 0);
    CHECK(ni.is_keyframe == 0u && ni.has_sps == 0u && ni.has_pps == 0u && ni.avcc_len == 9u);

    /* 3c. HEVC IDR with realistic 00 00 03 emulation-prevention bytes inside SPS profile_tier_level!
     * Unescaped SPS RBSP:
     *   [0]     = 0x01  (vps_id=0, max_sub_layers_m1=0, temporal_id_nesting=1)
     *   [1]     = 0x01  (profile_space=0, tier=0, profile_idc=1 Main)
     *   [2..5]  = 60 00 00 00 (general_profile_compatibility_flags -> has 00 00 00 -> 00 00 03 00 in NAL!)
     *   [6..11] = 90 00 00 00 00 00 (constraint flags -> 90 00 00 03 00 00 03 00 in NAL!)
     *   [12]    = 0x78  (general_level_idc = 120 = Level 4.0)
     *   [13..]  = ue(0)=1, ue(1)=010 (chroma=1 4:2:0), ue(1920), ue(1088), conf=0, ue(0)=1, ue(0)=1
     *             Minimal bits: 1 010 1 1 0 1 1 -> 10101101 10000000 -> 0xad, 0x80 (for w=0,h=0 test) */
    const uint8_t hevc_sps_nal[] = {
        0x42, 0x01,                         /* NAL header: type 33 (SPS) */
        0x01,                               /* vps_id=0, max_sub_layers_m1=0, nesting=1 */
        0x01,                               /* profile_idc=1 Main */
        0x60, 0x00, 0x00, 0x03, 0x00,       /* compat 60 00 00 00 with EPB 03! */
        0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, /* constraint 90 00 00 00 00 00 with 2 EPBs! */
        0x78,                               /* general_level_idc = 120 (Level 4.0) */
        0xad, 0x80                          /* sps_id=0, chroma=1, w,h,conf=0, bd_luma=0, bd_chroma=0 */
    };
    const uint8_t expected_ptl[12] = {
        0x01, 0x60, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x78
    };
    const uint8_t hevc_vps_nal[] = { 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff }; /* type 32 */
    const uint8_t hevc_pps_nal[] = { 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x62 }; /* type 34 */
    const uint8_t hevc_idr_nal[] = { 0x26, 0x01, 0xaf, 0x01, 0x02, 0x03 }; /* type 19 (IDR_W_RADL) */

    uint8_t hevc_annex[128];
    uint32_t p = 0u;
    const uint8_t sc4[4] = { 0, 0, 0, 1 };
    const uint8_t sc3[3] = { 0, 0, 1 };
    memcpy(hevc_annex + p, sc4, 4u); p += 4u;
    memcpy(hevc_annex + p, hevc_vps_nal, sizeof(hevc_vps_nal)); p += sizeof(hevc_vps_nal);
    memcpy(hevc_annex + p, sc4, 4u); p += 4u;
    memcpy(hevc_annex + p, hevc_sps_nal, sizeof(hevc_sps_nal)); p += sizeof(hevc_sps_nal);
    memcpy(hevc_annex + p, sc3, 3u); p += 3u;
    memcpy(hevc_annex + p, hevc_pps_nal, sizeof(hevc_pps_nal)); p += sizeof(hevc_pps_nal);
    memcpy(hevc_annex + p, sc4, 4u); p += 4u;
    memcpy(hevc_annex + p, hevc_idr_nal, sizeof(hevc_idr_nal)); p += sizeof(hevc_idr_nal);

    uint8_t hvcc_sdat[64];
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_HEVC, hevc_annex, p,
                                        hvcc_sdat, sizeof(hvcc_sdat), &ni) == 0);
    CHECK(ni.nal_count == 4u && ni.is_keyframe == 1u);
    CHECK(ni.has_vps && ni.vps_len == sizeof(hevc_vps_nal));
    CHECK(ni.has_sps && ni.sps_len == sizeof(hevc_sps_nal));
    CHECK(ni.has_pps && ni.pps_len == sizeof(hevc_pps_nal));
    CHECK(ni.avcc_len == 4u + sizeof(hevc_idr_nal));
    CHECK(rd_be32(hvcc_sdat) == sizeof(hevc_idr_nal));
    CHECK(memcmp(hvcc_sdat + 4u, hevc_idr_nal, sizeof(hevc_idr_nal)) == 0);

    uint8_t hvcc_box[128];
    uint32_t hvcc_len = elden_iris_enc_build_hvcc(
        hevc_annex + ni.vps_off, ni.vps_len,
        hevc_annex + ni.sps_off, ni.sps_len,
        hevc_annex + ni.pps_off, ni.pps_len,
        hvcc_box, sizeof(hvcc_box));
    CHECK(hvcc_len == 23u + (5u + sizeof(hevc_vps_nal)) + (5u + sizeof(hevc_sps_nal)) + (5u + sizeof(hevc_pps_nal)));
    CHECK(hvcc_box[0] == 1u);
    /* CRITICAL: verify EPB-unescaped profile_tier_level bytes match expected_ptl! */
    CHECK(memcmp(hvcc_box + 1u, expected_ptl, 12u) == 0);
    CHECK((hvcc_box[16] & 3u) == 1u); /* chroma 4:2:0 */
    CHECK((hvcc_box[17] & 7u) == 0u); /* 8-bit luma */
    CHECK((hvcc_box[18] & 7u) == 0u); /* 8-bit chroma */
    CHECK((hvcc_box[21] & 3u) == 3u); /* 4B NAL length */
    CHECK(((hvcc_box[21] >> 2) & 1u) == 1u); /* temporalIdNested */
    CHECK(((hvcc_box[21] >> 3) & 7u) == 1u); /* numTemporalLayers */
    CHECK(hvcc_box[22] == 3u);

    /* Round-trip through elden_iris_parse_hvcc */
    uint8_t rt_hevc[128];
    uint32_t rt_hlen = elden_iris_parse_hvcc(hvcc_box, hvcc_len, rt_hevc, sizeof(rt_hevc), &rt_nls);
    CHECK(rt_nls == 4u && rt_hlen == (4u + sizeof(hevc_vps_nal) + 4u + sizeof(hevc_sps_nal) + 4u + sizeof(hevc_pps_nal)));

    /* Also check HEVC IDR_N_LP (20), CRA_NUT (21), and TRAIL_R (1) */
    const uint8_t hevc_cra[] = { 0x00, 0x00, 0x01, 0x2a, 0x01, 0x55 }; /* (0x2a>>1)&0x3f = 21 */
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_HEVC, hevc_cra, sizeof(hevc_cra),
                                        hvcc_sdat, sizeof(hvcc_sdat), &ni) == 0);
    CHECK(ni.is_keyframe == 1u);
    const uint8_t hevc_p[] = { 0x00, 0x00, 0x01, 0x02, 0x01, 0x55 }; /* type 1 */
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_HEVC, hevc_p, sizeof(hevc_p),
                                        hvcc_sdat, sizeof(hvcc_sdat), &ni) == 0);
    CHECK(ni.is_keyframe == 0u);
}

/* ---------------- Test 4: Base64 + 'sbuf' Atom Tree Parser & Verification ---------------- */

static int find_child_atom(const uint8_t *buf, uint32_t len, uint32_t want_fourcc,
                           const uint8_t **out_pay, uint32_t *out_len)
{
    uint32_t off = 0u;
    while (off + 8u <= len) {
        const uint32_t sz = rd_be32(buf + off);
        const uint32_t cc = rd_be32(buf + off + 4u);
        CHECK(sz >= 8u && off + sz <= len);
        if (cc == want_fourcc) {
            if (out_pay) *out_pay = buf + off + 8u;
            if (out_len) *out_len = sz - 8u;
            return 1;
        }
        off += sz;
    }
    CHECK(off == len);
    return 0;
}

static void test_base64_and_sbuf(void)
{
    /* RFC 4648 vectors */
    char b64[64];
    CHECK(elden_iris_enc_base64((const uint8_t *)"", 0u, b64, sizeof(b64)) == 0u && b64[0] == '\0');
    CHECK(elden_iris_enc_base64((const uint8_t *)"f", 1u, b64, sizeof(b64)) == 4u && strcmp(b64, "Zg==") == 0);
    CHECK(elden_iris_enc_base64((const uint8_t *)"fo", 2u, b64, sizeof(b64)) == 4u && strcmp(b64, "Zm8=") == 0);
    CHECK(elden_iris_enc_base64((const uint8_t *)"foo", 3u, b64, sizeof(b64)) == 4u && strcmp(b64, "Zm9v") == 0);
    CHECK(elden_iris_enc_base64((const uint8_t *)"foob", 4u, b64, sizeof(b64)) == 8u && strcmp(b64, "Zm9vYg==") == 0);
    CHECK(elden_iris_enc_base64((const uint8_t *)"fooba", 5u, b64, sizeof(b64)) == 8u && strcmp(b64, "Zm9vYmE=") == 0);
    CHECK(elden_iris_enc_base64((const uint8_t *)"foobar", 6u, b64, sizeof(b64)) == 8u && strcmp(b64, "Zm9vYmFy") == 0);

    /* 4a. First H.264 IDR with 'fdsc' */
    const uint8_t cfg_box[] = { 0x01, 0x64, 0x00, 0x28, 0xff, 0xe1, 0x00, 0x04, 0x67, 0x64, 0x00, 0x28, 0x01, 0x00, 0x02, 0x68, 0xee };
    const uint8_t sdat[]    = { 0x00, 0x00, 0x00, 0x04, 0x65, 0x88, 0x01, 0x02 };
    EldenIrisSbufParams sp;
    memset(&sp, 0, sizeof(sp));
    sp.codec = ELDEN_IRIS_ENC_CODEC_H264;
    sp.width = 1920u;
    sp.height = 1080u;
    sp.include_fdsc = 1u;
    sp.is_keyframe = 1u;
    sp.config_box = cfg_box;
    sp.config_len = sizeof(cfg_box);
    sp.sdat = sdat;
    sp.sdat_len = sizeof(sdat);
    sp.timing.duration = (EldenIrisCmTime){ 3000, 90000, 1u, 0 };
    sp.timing.pts      = (EldenIrisCmTime){ 9000, 90000, 1u, 0 };
    sp.timing.dts      = (EldenIrisCmTime){ 9000, 90000, 1u, 0 };

    uint8_t sbuf[2048];
    uint32_t sbuf_len = elden_iris_enc_build_sbuf(&sp, sbuf, sizeof(sbuf));
    CHECK(sbuf_len > 0u);
    CHECK(rd_be32(sbuf) == sbuf_len && rd_be32(sbuf + 4u) == 0x73627566u /* 'sbuf' */);

    const uint8_t *body = sbuf + 8u;
    const uint32_t blen = sbuf_len - 8u;
    const uint8_t *p = NULL;
    uint32_t plen = 0u;

    /* Verify 'fdsc' subtree */
    CHECK(find_child_atom(body, blen, 0x66647363u /* 'fdsc' */, &p, &plen));
    const uint8_t *q = NULL; uint32_t qlen = 0u;
    CHECK(find_child_atom(p, plen, 0x6d646961u /* 'mdia' */, &q, &qlen) && qlen == 4u && rd_le32(q) == 0x76696465u);
    CHECK(find_child_atom(p, plen, 0x7664696du /* 'vdim' */, &q, &qlen) && qlen == 8u && rd_le32(q) == 1920u && rd_le32(q + 4u) == 1080u);
    CHECK(find_child_atom(p, plen, 0x636f6463u /* 'codc' */, &q, &qlen) && qlen == 4u && rd_le32(q) == 0x61766331u);
    CHECK(find_child_atom(p, plen, 0x6578746eu /* 'extn' */, &q, &qlen));
    CHECK(find_child_atom(q, qlen, 0x64696374u /* 'dict' */, &q, &qlen));
    CHECK(find_child_atom(q, qlen, 0x6b657976u /* 'keyv' */, &q, &qlen));
    const uint8_t *k1 = NULL; uint32_t k1len = 0u;
    CHECK(find_child_atom(q, qlen, 0x7374726bu /* 'strk' */, &k1, &k1len));
    CHECK(strstr((const char *)k1, "<string>SampleDescriptionExtensionAtoms</string>") != NULL);
    CHECK(find_child_atom(q, qlen, 0x64696374u /* inner 'dict' */, &q, &qlen));
    CHECK(find_child_atom(q, qlen, 0x6b657976u /* inner 'keyv' */, &q, &qlen));
    CHECK(find_child_atom(q, qlen, 0x7374726bu /* 'strk' */, &k1, &k1len));
    CHECK(strstr((const char *)k1, "<string>avcC</string>") != NULL);
    CHECK(find_child_atom(q, qlen, 0x64617476u /* 'datv' */, &k1, &k1len));
    char exp_b64[64];
    elden_iris_enc_base64(cfg_box, sizeof(cfg_box), exp_b64, sizeof(exp_b64));
    CHECK(memcmp(k1, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><data>", 65u) == 0);
    CHECK(memcmp(k1 + 65u, exp_b64, strlen(exp_b64)) == 0);

    /* Verify 'stia' (72B LE), 'sdat', 'nsmp'=1, 'ssiz'=sizeof(sdat), NO 'sary' */
    CHECK(find_child_atom(body, blen, 0x73746961u /* 'stia' */, &p, &plen) && plen == 72u);
    CHECK(rd_le64(p + 0u) == 3000ULL && rd_le32(p + 8u) == 90000u && rd_le32(p + 12u) == 1u);
    CHECK(rd_le64(p + 24u) == 9000ULL && rd_le64(p + 48u) == 9000ULL);
    CHECK(find_child_atom(body, blen, 0x73646174u /* 'sdat' */, &p, &plen) && plen == sizeof(sdat) && memcmp(p, sdat, plen) == 0);
    CHECK(find_child_atom(body, blen, 0x6e736d70u /* 'nsmp' */, &p, &plen) && plen == 4u && rd_le32(p) == 1u);
    CHECK(find_child_atom(body, blen, 0x7373697au /* 'ssiz' */, &p, &plen) && plen == 4u && rd_le32(p) == sizeof(sdat));
    CHECK(!find_child_atom(body, blen, 0x73617279u /* 'sary' */, &p, &plen));

    /* 4b. First HEVC IDR with 'fdsc' ('hvc1' + 'hvcC') */
    const uint8_t hvc_cfg[] = { 0x01, 0x01, 0x60, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x78 };
    sp.codec = ELDEN_IRIS_ENC_CODEC_HEVC;
    sp.width = 3840u;
    sp.height = 2160u;
    sp.include_fdsc = 1u;
    sp.is_keyframe = 1u;
    sp.config_box = hvc_cfg;
    sp.config_len = sizeof(hvc_cfg);
    sbuf_len = elden_iris_enc_build_sbuf(&sp, sbuf, sizeof(sbuf));
    CHECK(sbuf_len > 0u);
    body = sbuf + 8u;
    const uint32_t hblen = sbuf_len - 8u;
    CHECK(find_child_atom(body, hblen, 0x66647363u /* 'fdsc' */, &p, &plen));
    CHECK(find_child_atom(p, plen, 0x7664696du /* 'vdim' */, &q, &qlen) && qlen == 8u && rd_le32(q) == 3840u && rd_le32(q + 4u) == 2160u);
    CHECK(find_child_atom(p, plen, 0x636f6463u /* 'codc' */, &q, &qlen) && qlen == 4u && rd_le32(q) == 0x68766331u /* 'hvc1' */);
    CHECK(find_child_atom(p, plen, 0x6578746eu /* 'extn' */, &q, &qlen));
    CHECK(find_child_atom(q, qlen, 0x64696374u /* 'dict' */, &q, &qlen));
    CHECK(find_child_atom(q, qlen, 0x6b657976u /* 'keyv' */, &q, &qlen));
    CHECK(find_child_atom(q, qlen, 0x64696374u /* inner 'dict' */, &q, &qlen));
    CHECK(find_child_atom(q, qlen, 0x6b657976u /* inner 'keyv' */, &q, &qlen));
    CHECK(find_child_atom(q, qlen, 0x7374726bu /* 'strk' */, &k1, &k1len));
    CHECK(memcmp(k1 + 67u, "hvcC</string></plist>", 21u) == 0);
    CHECK(find_child_atom(q, qlen, 0x64617476u /* 'datv' */, &k1, &k1len));
    elden_iris_enc_base64(hvc_cfg, sizeof(hvc_cfg), exp_b64, sizeof(exp_b64));
    CHECK(memcmp(k1 + 65u, exp_b64, strlen(exp_b64)) == 0);

    /* 4c. Non-keyframe P-frame: NO 'fdsc', YES 'sary' NotSync=true */
    sp.codec = ELDEN_IRIS_ENC_CODEC_H264;
    sp.width = 1920u;
    sp.height = 1080u;
    sp.include_fdsc = 0u;
    sp.is_keyframe = 0u;
    sbuf_len = elden_iris_enc_build_sbuf(&sp, sbuf, sizeof(sbuf));
    CHECK(sbuf_len > 0u);
    body = sbuf + 8u;
    const uint32_t pblen = sbuf_len - 8u;
    CHECK(!find_child_atom(body, pblen, 0x66647363u /* 'fdsc' */, &p, &plen));
    CHECK(find_child_atom(body, pblen, 0x73617279u /* 'sary' */, &p, &plen));
    CHECK(find_child_atom(p, plen, 0x61726179u /* 'aray' */, &p, &plen));
    CHECK(find_child_atom(p, plen, 0x64696374u /* 'dict' */, &p, &plen));
    CHECK(find_child_atom(p, plen, 0x6b657976u /* 'keyv' */, &p, &plen));
    CHECK(find_child_atom(p, plen, 0x7374726bu /* 'strk' */, &q, &qlen));
    CHECK(memcmp(q + 67u, "NotSync</string></plist>", 24u) == 0);
    CHECK(find_child_atom(p, plen, 0x62756c76u /* 'bulv' */, &q, &qlen));
    CHECK(memcmp(q, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><true/></plist>", 74u) == 0);
}

/* ---------------- Test 5: 'Eemt' 16 KiB Fragmentation & Reassembly ---------------- */

static void verify_eemt_roundtrip(uint32_t sbuf_len, int with_uui, uint32_t expect_chunks)
{
    uint8_t *src = sbuf_len ? (uint8_t *)malloc(sbuf_len) : NULL;
    for (uint32_t i = 0u; i < sbuf_len; ++i)
        src[i] = (uint8_t)((i * 37u + 13u) & 0xffu);

    const uint8_t guuid[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    const uint8_t ruuid[16] = { 0xa0,0xa1,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xab,0xac,0xad,0xae,0xaf };
    const uint64_t final_rid = 0x123456789abcdef0ULL;

    EldenIrisEemtChunker ch;
    CHECK(elden_iris_enc_eemt_init(&ch, guuid, 42ULL, 0, 0u,
                                   with_uui ? ruuid : NULL, src, sbuf_len) == 0);

    uint8_t *reasm = sbuf_len ? (uint8_t *)malloc(sbuf_len) : NULL;
    uint32_t reasm_pos = 0u;
    uint8_t pkt[ELDEN_IRIS_EEMT_MAX_ENTRY];
    uint32_t chunks = 0u;

    while (!ch.done) {
        uint8_t is_final = 0u;
        uint32_t plen = elden_iris_enc_eemt_next(&ch, final_rid, pkt, sizeof(pkt), &is_final);
        CHECK(plen >= ELDEN_IRIS_VTPV_HDR_BYTES && plen <= ELDEN_IRIS_EEMT_MAX_ENTRY);
        CHECK(rd_be32(pkt + 0x00u) == ELDEN_IRIS_VTPV_HDR_BYTES);
        CHECK(rd_be32(pkt + 0x04u) == 0x76747076u /* 'vtpv' */);
        CHECK(rd_be32(pkt + 0x08u) == 0x45656d74u /* 'Eemt' */);
        CHECK(memcmp(pkt + 0x10u, guuid, 16u) == 0);

        const uint32_t flags = rd_be32(pkt + 0x0cu);
        const uint64_t rid = rd_be64(pkt + 0x20u);
        if (is_final) {
            CHECK(flags == ELDEN_IRIS_VTPV_FLAG_H2G_REPLY);
            CHECK(rid == final_rid);
        } else {
            CHECK(flags == ELDEN_IRIS_VTPV_FLAG_MORE_FRAGS);
            CHECK(rid == 0ULL);
        }

        /* Parse all 'para' boxes in this chunk */
        uint32_t off = ELDEN_IRIS_VTPV_HDR_BYTES;
        int saw_frm = 0, saw_err = 0, saw_efl = 0, saw_uui = 0, saw_sbf = 0;
        while (off + 16u <= plen) {
            const uint32_t bsz = rd_be32(pkt + off);
            const uint32_t bt  = rd_be32(pkt + off + 4u);
            const uint32_t pk  = rd_be32(pkt + off + 8u);
            const uint32_t pt  = rd_be32(pkt + off + 12u);
            CHECK(bt == 0x70617261u /* 'para' */);
            CHECK(bsz >= 16u && off + bsz <= plen);
            const uint32_t dlen = bsz - 16u;
            const uint8_t *dp = pkt + off + 16u;
            if (pk == 0x2c66726du) { CHECK(pt == 0x3d733634u && dlen == 8u && rd_be64(dp) == 42ULL); saw_frm = 1; }
            else if (pk == 0x2c657272u) { CHECK(pt == 0x3d733332u && dlen == 4u && rd_be32(dp) == 0u); saw_err = 1; }
            else if (pk == 0x2c65666cu) { CHECK(pt == 0x3d753332u && dlen == 4u && rd_be32(dp) == 0u); saw_efl = 1; }
            else if (pk == 0x2c757569u) { CHECK(pt == 0x3d757569u && dlen == 16u && memcmp(dp, ruuid, 16u) == 0); saw_uui = 1; }
            else if (pk == 0x2c736266u) {
                CHECK(pt == 0x3d736266u && reasm_pos + dlen <= sbuf_len);
                memcpy(reasm + reasm_pos, dp, dlen);
                reasm_pos += dlen;
                saw_sbf = 1;
            }
            off += bsz;
        }
        CHECK(off == plen);
        if (chunks == 0u) {
            CHECK(saw_frm && saw_err && saw_efl);
            CHECK(saw_uui == with_uui);
        } else {
            CHECK(!saw_frm && !saw_err && !saw_efl && !saw_uui);
        }
        CHECK(saw_sbf == (sbuf_len > 0u ? 1 : 0));
        chunks++;
    }

    CHECK(chunks == expect_chunks);
    CHECK(reasm_pos == sbuf_len);
    if (sbuf_len > 0u)
        CHECK(memcmp(reasm, src, sbuf_len) == 0);
    /* Calling next again after done returns 0 */
    CHECK(elden_iris_enc_eemt_next(&ch, final_rid, pkt, sizeof(pkt), NULL) == 0u);

    free(reasm);
    free(src);
}

static void test_eemt_fragmentation(void)
{
    verify_eemt_roundtrip(0u,     1, 1u); /* Error-only emission */
    verify_eemt_roundtrip(512u,   1, 1u); /* Single small frame */
    verify_eemt_roundtrip(16224u, 1, 1u); /* Exact 16384 B chunk-0 boundary with ',uui' */
    verify_eemt_roundtrip(16225u, 1, 2u); /* Exact boundary + 1 byte -> 2 chunks */
    verify_eemt_roundtrip(16256u, 0, 1u); /* Exact chunk-0 boundary without ',uui' */
    verify_eemt_roundtrip(16224u + 16256u, 1, 2u); /* Exact 2-chunk boundary */
    verify_eemt_roundtrip(73451u, 1, 5u); /* >64 KiB bitstream (5 chunks) */
}

/* ---------------- Test 6: Fault & Malformed Input Bounds Guards ---------------- */

static void test_fault_bounds(void)
{
    EldenIrisEncBufSizes sz;
    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_AVC, 0u, 720u, 2u, 0u, &sz) < 0);
    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_AVC, 32u, 32u, 2u, 0u, &sz) < 0);
    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_AVC, 8192u, 4320u, 2u, 0u, &sz) < 0);
    CHECK(elden_iris_vpu35_enc_buf_sizes(99u, 1280u, 720u, 2u, 0u, &sz) < 0);
    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_AVC, 1280u, 720u, 2u, 0u, NULL) < 0);

    /* Malformed Annex-B inputs */
    uint8_t out[16];
    EldenIrisEncNaluInfo ni;
    const uint8_t no_sc[] = { 0x65, 0x88, 0x01, 0x02 };
    const uint8_t dangling_sc[] = { 0x00, 0x00, 0x01, 0x65, 0x00, 0x00, 0x01 };
    const uint8_t empty_nal[] = { 0x00, 0x00, 0x01, 0x00, 0x00, 0x01, 0x65 };
    const uint8_t short_hevc[] = { 0x00, 0x00, 0x00, 0x01, 0x26 }; /* 1-byte HEVC NAL! */
    const uint8_t ok_h264[] = { 0x00, 0x00, 0x00, 0x01, 0x65, 1,2,3,4,5,6,7,8 };
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_H264, no_sc, sizeof(no_sc), out, sizeof(out), &ni) < 0);
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_H264, dangling_sc, sizeof(dangling_sc), out, sizeof(out), &ni) < 0);
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_H264, empty_nal, sizeof(empty_nal), out, sizeof(out), &ni) < 0);
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_HEVC, short_hevc, sizeof(short_hevc), out, sizeof(out), &ni) < 0);
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_H264, ok_h264, sizeof(ok_h264), out, 8u, &ni) == -28); /* overflow */
    CHECK(elden_iris_enc_annexb_to_avcc(ELDEN_IRIS_ENC_CODEC_H264, NULL, 10u, out, sizeof(out), &ni) < 0);

    /* Truncated / tiny cap config boxes */
    const uint8_t tiny[3] = { 0x67, 0x64, 0x00 };
    CHECK(elden_iris_enc_build_avcc(tiny, 3u, tiny, 2u, out, sizeof(out)) == 0u);
    CHECK(elden_iris_enc_build_hvcc(tiny, 2u, tiny, 3u, tiny, 2u, out, sizeof(out)) == 0u);
    CHECK(elden_iris_enc_rbsp_unescape(tiny, 3u, out, 2u) == 0u);

    /* Base64 & sbuf & Eemt overflow guards */
    char b4[4];
    CHECK(elden_iris_enc_base64(ok_h264, 3u, b4, sizeof(b4)) == 0u); /* needs 5 incl NUL */
    EldenIrisSbufParams sp;
    memset(&sp, 0, sizeof(sp));
    sp.codec = ELDEN_IRIS_ENC_CODEC_H264;
    sp.width = 0u; sp.height = 720u;
    sp.sdat = ok_h264; sp.sdat_len = sizeof(ok_h264);
    CHECK(elden_iris_enc_build_sbuf(&sp, out, sizeof(out)) == 0u);
    sp.width = 1280u;
    CHECK(elden_iris_enc_build_sbuf(&sp, out, sizeof(out)) == 0u); /* cap too small */

    EldenIrisEemtChunker ch;
    const uint8_t u[16] = {0};
    CHECK(elden_iris_enc_eemt_init(&ch, u, 1u, 0, 0u, NULL, NULL, 100u) < 0);
    CHECK(elden_iris_enc_eemt_init(&ch, u, 1u, 0, 0u, u, ok_h264, sizeof(ok_h264)) == 0);
    CHECK(elden_iris_enc_eemt_next(&ch, 1u, out, sizeof(out), NULL) == 0u); /* out_cap too small */

    /* HFI tiny cap */
    EldenIrisHfi hfi;
    memset(&hfi, 0, sizeof(hfi));
    EldenIrisEncConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = ELDEN_IRIS_ENC_CODEC_H264; cfg.width = 1280u; cfg.height = 720u;
    CHECK(elden_iris_enc_hfi_build_port_none(&hfi, 1u, &cfg, out, 16u) == 0u);
    CHECK(elden_iris_enc_hfi_build_port_raw(&hfi, 1u, &cfg, 1280u, 736u, out, 16u) == 0u);
    CHECK(elden_iris_enc_hfi_build_port_bitstream(&hfi, 1u, &cfg, out, 16u) == 0u);
    CHECK(elden_iris_enc_hfi_build_dyn_param(&hfi, 1u, 999u, 1u, out, 16u) == 0u);
}

/* ---------------- Test 7: Portrait (1904x3040 / 2304x4096) & 120 fps HEVC L5.2/6.0 ---------------- */

static void test_portrait_and_high_fps_levels(void)
{
    EldenIrisHfi hfi;
    memset(&hfi, 0, sizeof(hfi));
    uint8_t pkt[4096];

    /* 7a. Native TB322FC portrait 1904x3040 (H.264 & HEVC) buffer sizing + 120 fps HEVC L5.2 */
    EldenIrisEncBufSizes sz_hevc, sz_avc;
    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_HEVC, 1904u, 3040u,
                                         IRIS_HFI_STAGE_2, ELDEN_IRIS_ENC_RC_VBR_CFR, &sz_hevc) == 0);
    CHECK(sz_hevc.coded_w == 1920u && sz_hevc.coded_h == 3040u);
    CHECK(sz_hevc.nv12_stride == 2048u && sz_hevc.nv12_scan_y == 3040u && sz_hevc.nv12_scan_uv == 1520u);
    CHECK(sz_hevc.bin > 0u && sz_hevc.dpb > 0u && sz_hevc.bitstream > 0u);
    CHECK((sz_hevc.bitstream & 4095u) == 0u && (sz_hevc.nv12_size & 4095u) == 0u);

    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_AVC, 1904u, 3040u,
                                         IRIS_HFI_STAGE_2, ELDEN_IRIS_ENC_RC_VBR_CFR, &sz_avc) == 0);
    CHECK(sz_avc.coded_w == 1904u && sz_avc.coded_h == 3040u);

    /* Level ladder for portrait 1904x3040: HEVC 30/60/120 fps -> L5.0(7) / L5.1(8) / L5.2(9) */
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_HEVC, 1904u, 3040u, 30u, 1u) == 7u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_HEVC, 1904u, 3040u, 60u, 1u) == 8u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_HEVC, 1904u, 3040u, 120u, 1u) == 9u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_H264, 1904u, 3040u, 30u, 1u) == 15u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_H264, 1904u, 3040u, 60u, 1u) == 16u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_H264, 1904u, 3040u, 120u, 1u) == 16u);

    EldenIrisEncConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = ELDEN_IRIS_ENC_CODEC_HEVC;
    cfg.width = 1904u;
    cfg.height = 3040u;
    cfg.fpsNum = 120u;
    cfg.fpsDen = 1u;
    cfg.bitrate = 15000000u;
    cfg.rcMode = ELDEN_IRIS_ENC_RC_VBR_CFR;

    uint32_t n = elden_iris_enc_hfi_build_port_raw(&hfi, 11u, &cfg, sz_hevc.nv12_stride, sz_hevc.nv12_scan_y,
                                                   pkt, sizeof(pkt));
    CHECK(n > 0u);
    FoundProp fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_RAW_RESOLUTION);
    CHECK(fp.found && fp.u0 == ((1904u << 16) | 3040u));

    n = elden_iris_enc_hfi_build_port_bitstream(&hfi, 11u, &cfg, pkt, sizeof(pkt));
    CHECK(n > 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_BITSTREAM_RES);
    CHECK(fp.found && fp.u0 == ((1920u << 16) | 3040u));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_CROP_OFFSETS);
    CHECK(fp.found && fp.u0 == 0u && fp.u1 == (16u << 16)); /* 1920 - 1904 = 16 right crop */
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_FRAME_RATE);
    CHECK(fp.found && fp.u0 == (120u << 16));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_LEVEL);
    CHECK(fp.found && fp.u0 == 9u); /* HEVC L5.2 */

    /* 7b. Max portrait 2304x4096 & max landscape 4096x2304 -> HEVC L6.0 (10) */
    EldenIrisEncBufSizes sz_p4k, sz_l4k;
    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_HEVC, 2304u, 4096u,
                                         IRIS_HFI_STAGE_2, ELDEN_IRIS_ENC_RC_VBR_CFR, &sz_p4k) == 0);
    CHECK(sz_p4k.coded_w == 2304u && sz_p4k.coded_h == 4096u);
    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_AVC, 2304u, 4096u,
                                         IRIS_HFI_STAGE_2, ELDEN_IRIS_ENC_RC_VBR_CFR, &sz_avc) == 0);
    CHECK(sz_avc.coded_w == 2304u && sz_avc.coded_h == 4096u);
    CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_HEVC, 4096u, 2304u,
                                         IRIS_HFI_STAGE_2, ELDEN_IRIS_ENC_RC_VBR_CFR, &sz_l4k) == 0);
    CHECK(sz_l4k.coded_w == 4096u && sz_l4k.coded_h == 2304u);

    /* Exceeds HEVC L5.x MaxLumaPs (8,912,896 = 4096*2176) -> L6.0 (10) regardless of fps */
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_HEVC, 2304u, 4096u, 30u, 1u) == 10u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_HEVC, 2304u, 4096u, 60u, 1u) == 10u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_HEVC, 2304u, 4096u, 120u, 1u) == 10u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_HEVC, 4096u, 2304u, 60u, 1u) == 10u);

    cfg.width = 2304u;
    cfg.height = 4096u;
    cfg.fpsNum = 60u;
    cfg.fpsDen = 1u;
    n = elden_iris_enc_hfi_build_port_raw(&hfi, 12u, &cfg, sz_p4k.nv12_stride, sz_p4k.nv12_scan_y,
                                          pkt, sizeof(pkt));
    CHECK(n > 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_RAW_RESOLUTION);
    CHECK(fp.found && fp.u0 == ((2304u << 16) | 4096u));
    n = elden_iris_enc_hfi_build_port_bitstream(&hfi, 12u, &cfg, pkt, sizeof(pkt));
    CHECK(n > 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_BITSTREAM_RES);
    CHECK(fp.found && fp.u0 == ((2304u << 16) | 4096u));
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_CROP_OFFSETS);
    CHECK(fp.found && fp.u0 == 0u && fp.u1 == 0u);
    fp = find_hfi_prop(pkt, n, IRIS_HFI_PROP_LEVEL);
    CHECK(fp.found && fp.u0 == 10u); /* HEVC L6.0 */

    /* 7c. Slim tall frame (720x2560: area <= 1080p, but max_dim > 2048 -> L5.0/5.1/5.2) */
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_HEVC, 720u, 2560u, 30u, 1u) == 7u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_HEVC, 720u, 2560u, 60u, 1u) == 8u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_HEVC, 720u, 2560u, 120u, 1u) == 9u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_H264, 720u, 2560u, 30u, 1u) == 15u);
    CHECK(elden_iris_enc_default_level(ELDEN_IRIS_ENC_CODEC_H264, 720u, 2560u, 60u, 1u) == 16u);

    /* 7d. Reject dimensions exceeding VPU35 4K area budget (4096*2304) or >4096 side */
    const struct { uint32_t w, h; } bad_dims[] = {
        { 2305u, 4096u },
        { 4096u, 2305u },
        { 3040u, 3200u },
        { 1904u, 4128u },
        { 4128u, 1904u },
    };
    for (unsigned i = 0u; i < sizeof(bad_dims) / sizeof(bad_dims[0]); ++i) {
        CHECK(elden_iris_vpu35_enc_buf_sizes(IRIS_HFI_CODEC_ENC_HEVC, bad_dims[i].w, bad_dims[i].h,
                                             IRIS_HFI_STAGE_2, ELDEN_IRIS_ENC_RC_VBR_CFR, &sz_hevc) == -22);
        cfg.width = bad_dims[i].w;
        cfg.height = bad_dims[i].h;
        CHECK(elden_iris_enc_hfi_build_port_raw(&hfi, 13u, &cfg,
                                                ref_align(cfg.width, 256u), ref_align(cfg.height, 32u),
                                                pkt, sizeof(pkt)) == 0u);
        CHECK(elden_iris_enc_hfi_build_port_bitstream(&hfi, 13u, &cfg, pkt, sizeof(pkt)) == 0u);
    }
}

int main(void)
{
    printf("=== SM8750P Iris VPU35 Hardware Video Encoder Host Tests ===\n");
    test_vpu35_buffer_sizes();
    printf("[PASS] 1. VPU35 encoder buffer sizes (720p/1080p/4K H.264 & HEVC STAGE_1/2)\n");
    test_hfi_packets();
    printf("[PASS] 2. HFIv2 encoder property packets (PORT_NONE/RAW/BITSTREAM/COMV/DYN)\n");
    test_annexb_and_config_boxes();
    printf("[PASS] 3. Annex-B -> AVCC/HVCC + avcC/hvcC + HEVC 00 00 03 EPB unescaping\n");
    test_base64_and_sbuf();
    printf("[PASS] 4. Base64 + VTPV 'sbuf' atom tree ('fdsc' IDR vs 'sary' NotSync P-frame)\n");
    test_eemt_fragmentation();
    printf("[PASS] 5. 'Eemt' 16 KiB fragmentation & reassembly (0B/512B/boundary/>64KiB)\n");
    test_fault_bounds();
    printf("[PASS] 6. Fault & malformed input bounds/overflow guards\n");
    test_portrait_and_high_fps_levels();
    printf("[PASS] 7. Portrait 1904x3040 / 2304x4096 & 120 fps HEVC L5.2/6.0 regression\n");
    printf("ALL HOST TESTS PASSED (%d assertions)\n", g_checks);
    return 0;
}

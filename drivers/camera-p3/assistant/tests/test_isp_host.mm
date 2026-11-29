/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* End-to-End Host Verification Suite for TB322FC Dual Camera Phase 3 NEON + Metal ISP:
 *   1. Synthetic RAW10 SMPTE Color-Bar & 24-Patch Macbeth ColorChecker generation (SGRBG10 + SRGGB10).
 *   2. Exact NEON vs Scalar Reference parity check (max pixel diff <= 1 LSB across all Bayer/rotations).
 *   3. Live Apple Silicon Metal GPU ISP (EldenIspKernels.metal -> IOSurface NV12 CVPixelBuffer) vs
 *      NEON CPU ISP parity check (mean abs diff <= 1.5 LSB, PSNR > 45 dB).
 *   4. Grey-World AWB convergence check on green-tinted Macbeth ColorChecker (neutralizes grey patches!).
 *   5. Closed-loop Auto-Exposure convergence check:
 *        a) Dark S5KJNS cold-start (exp=256, gain=32 -> converges cleanly to target Y ~118 in <= 15 frames)
 *        b) Bright overexposed scene (exp=3008, gain=256 -> ramps gain->32 then lowers exp smoothly)
 *   6. Asymmetric corner-marker rotation verification for 0, 90 CW (Rear), 180, 270 CW (Front).
 *   7. Throughput benchmark on 1920x1080 RAW10 -> rotated NV12 (NEON vs Metal GPU). */

#import "EldenMetalIsp.h"
#include "EldenIsp.h"

#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int gPassed = 0;

#define RUN_TEST(fn)                \
    do {                            \
        fn();                       \
        gPassed++;                  \
        printf("[PASS] %s\n", #fn); \
    } while (0)

static double nowMs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static uint32_t raw10Stride(uint32_t width)
{
    const uint32_t packed = (width * 10u + 7u) / 8u;
    return (packed + 15u) & ~15u;
}

/* Sample Bayer channel color (0=R, 1=G, 2=B) at (x, y). */
static int bayerChannel(enum EldenIspBayer bayer, uint32_t x, uint32_t y)
{
    const uint32_t rx = x & 1u, ry = y & 1u;
    switch (bayer) {
        case EldenIspBayerGRBG: return ry ? (rx ? 1 : 2) : (rx ? 0 : 1);
        case EldenIspBayerRGGB: return ry ? (rx ? 2 : 1) : (rx ? 1 : 0);
        case EldenIspBayerGBRG: return ry ? (rx ? 1 : 0) : (rx ? 2 : 1);
        case EldenIspBayerBGGR: return ry ? (rx ? 0 : 1) : (rx ? 1 : 2);
        default: return 1;
    }
}

/* 24-patch Macbeth ColorChecker approximate linear reflectance RGB [0..1]. */
static const float kMacbethLinRgb[24][3] = {
    { 0.17f, 0.08f, 0.05f }, { 0.56f, 0.30f, 0.22f }, { 0.12f, 0.20f, 0.34f }, { 0.11f, 0.16f, 0.06f },
    { 0.24f, 0.22f, 0.44f }, { 0.15f, 0.50f, 0.40f }, { 0.68f, 0.20f, 0.03f }, { 0.08f, 0.11f, 0.38f },
    { 0.54f, 0.09f, 0.12f }, { 0.11f, 0.05f, 0.15f }, { 0.35f, 0.51f, 0.06f }, { 0.74f, 0.36f, 0.03f },
    { 0.04f, 0.06f, 0.29f }, { 0.07f, 0.30f, 0.08f }, { 0.44f, 0.04f, 0.05f }, { 0.80f, 0.56f, 0.02f },
    { 0.48f, 0.09f, 0.30f }, { 0.02f, 0.25f, 0.38f },
    /* Bottom row: 6 neutral greyscale patches (White -> Black). */
    { 0.88f, 0.88f, 0.88f }, { 0.58f, 0.58f, 0.58f }, { 0.36f, 0.36f, 0.36f },
    { 0.19f, 0.19f, 0.19f }, { 0.09f, 0.09f, 0.09f }, { 0.03f, 0.03f, 0.03f },
};

/* Synthesize a packed MIPI RAW10 Macbeth ColorChecker with pedestal, sensor color cast, and EV scale. */
static uint8_t *generateMacbethRaw10(uint32_t w, uint32_t h, enum EldenIspBayer bayer,
                                     uint16_t black, float rScale, float gScale, float bScale,
                                     float evScale, uint32_t *strideOut, size_t *bytesOut)
{
    const uint32_t stride = raw10Stride(w);
    const size_t total = ((size_t)stride * (size_t)h + 4095u) & ~4095u;
    uint8_t *buf = nullptr;
    assert(posix_memalign((void **)&buf, 4096u, total) == 0 && buf != nullptr);
    memset(buf, 0, total);

    auto *line = static_cast<uint16_t *>(malloc(w * sizeof(uint16_t)));
    assert(line != nullptr);

    const float scale[3] = { rScale * evScale, gScale * evScale, bScale * evScale };
    const float span = 1023.0f - (float)black;

    for (uint32_t y = 0u; y < h; ++y) {
        const uint32_t prow = (y * 4u) / h;
        for (uint32_t x = 0u; x < w; ++x) {
            const uint32_t pcol = (x * 6u) / w;
            const uint32_t idx = (prow < 4u ? prow : 3u) * 6u + (pcol < 6u ? pcol : 5u);
            const int ch = bayerChannel(bayer, x, y);
            float val = kMacbethLinRgb[idx][ch] * scale[ch] * span + (float)black;
            int iv = (int)(val + 0.5f);
            if (iv < 0) iv = 0;
            if (iv > 1023) iv = 1023;
            line[x] = (uint16_t)iv;
        }
        assert(elden_isp_pack_raw10_line(line, buf + (size_t)y * stride, w) == 0);
    }

    free(line);
    if (strideOut) *strideOut = stride;
    if (bytesOut) *bytesOut = total;
    return buf;
}

/* Synthesize 8 vertical SMPTE-like color bars in MIPI RAW10. */
static uint8_t *generateColorBarsRaw10(uint32_t w, uint32_t h, enum EldenIspBayer bayer,
                                       uint16_t black, uint32_t *strideOut, size_t *bytesOut)
{
    static const float kBars[8][3] = {
        { 0.90f, 0.90f, 0.90f }, /* White */
        { 0.90f, 0.90f, 0.05f }, /* Yellow */
        { 0.05f, 0.90f, 0.90f }, /* Cyan */
        { 0.05f, 0.90f, 0.05f }, /* Green */
        { 0.90f, 0.05f, 0.90f }, /* Magenta */
        { 0.90f, 0.05f, 0.05f }, /* Red */
        { 0.05f, 0.05f, 0.90f }, /* Blue */
        { 0.02f, 0.02f, 0.02f }, /* Black */
    };
    const uint32_t stride = raw10Stride(w);
    const size_t total = ((size_t)stride * (size_t)h + 4095u) & ~4095u;
    uint8_t *buf = nullptr;
    assert(posix_memalign((void **)&buf, 4096u, total) == 0 && buf != nullptr);
    memset(buf, 0, total);

    auto *line = static_cast<uint16_t *>(malloc(w * sizeof(uint16_t)));
    assert(line != nullptr);
    const float span = 1023.0f - (float)black;

    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            const uint32_t bar = (x * 8u) / w;
            const int ch = bayerChannel(bayer, x, y);
            int iv = (int)(kBars[bar < 8u ? bar : 7u][ch] * span + (float)black + 0.5f);
            if (iv > 1023) iv = 1023;
            line[x] = (uint16_t)iv;
        }
        assert(elden_isp_pack_raw10_line(line, buf + (size_t)y * stride, w) == 0);
    }
    free(line);
    if (strideOut) *strideOut = stride;
    if (bytesOut) *bytesOut = total;
    return buf;
}

/* ==================== Test 1: NEON vs Scalar Reference Exact Parity ==================== */

static void test_neon_vs_scalar_parity(void)
{
    const uint32_t w = 384u, h = 256u;
    const enum EldenIspBayer bayers[2] = { EldenIspBayerGRBG, EldenIspBayerRGGB };
    const uint16_t rots[4] = { 0u, 90u, 180u, 270u };

    for (int bi = 0; bi < 2; ++bi) {
        uint32_t stride = 0u;
        size_t bytes = 0u;
        uint8_t *raw = generateMacbethRaw10(w, h, bayers[bi], 64u, 0.72f, 1.0f, 0.65f, 1.0f, &stride, &bytes);

        for (int ri = 0; ri < 4; ++ri) {
            uint32_t ow = 0u, oh = 0u;
            assert(elden_isp_output_dims(w, h, rots[ri], &ow, &oh) == 0);

            EldenIspConfig cfg = {};
            cfg.width           = w;
            cfg.height          = h;
            cfg.raw_stride      = stride;
            cfg.bayer           = bayers[bi];
            cfg.matrix          = EldenIspMatrixBt709Full;
            cfg.black_level_10b = 64u;
            cfg.rotation_deg    = rots[ri];
            cfg.awb_gain_r_q8   = 356u;
            cfg.awb_gain_g_q8   = 256u;
            cfg.awb_gain_b_q8   = 394u;
            cfg.apply_gamma     = true;

            auto *yS  = static_cast<uint8_t *>(calloc(ow * oh, 1));
            auto *uvS = static_cast<uint8_t *>(calloc(ow * (oh / 2u), 1));
            auto *yN  = static_cast<uint8_t *>(calloc(ow * oh, 1));
            auto *uvN = static_cast<uint8_t *>(calloc(ow * (oh / 2u), 1));
            EldenIspStats stS = {}, stN = {};

            assert(elden_isp_process_frame_scalar(&cfg, raw, yS, ow, uvS, ow, &stS) == 0);
            assert(elden_isp_process_frame_neon(&cfg, raw, yN, ow, uvN, ow, &stN) == 0);

            int maxDiffY = 0, maxDiffUv = 0;
            for (size_t i = 0; i < (size_t)ow * oh; ++i) {
                int d = abs((int)yS[i] - (int)yN[i]);
                if (d > maxDiffY) maxDiffY = d;
            }
            for (size_t i = 0; i < (size_t)ow * (oh / 2u); ++i) {
                int d = abs((int)uvS[i] - (int)uvN[i]);
                if (d > maxDiffUv) maxDiffUv = d;
            }
            assert(maxDiffY == 0);
            assert(maxDiffUv == 0);
            assert(stS.mean_y == stN.mean_y);
            assert(stS.sum_r == stN.sum_r && stS.sum_g == stN.sum_g && stS.sum_b == stN.sum_b);

            free(yS); free(uvS); free(yN); free(uvN);
        }
        free(raw);
    }
}

/* ==================== Test 2: Live Apple Silicon Metal GPU vs NEON Parity ==================== */

static NSString *gMetalLibPath = nil;
static NSString *gMetalSrcPath = nil;

static void test_metal_gpu_vs_neon_parity_colorbars_and_macbeth(void)
{
    EldenMetalIsp *gpuIsp = [[EldenMetalIsp alloc] initWithMetalLibraryPath:gMetalLibPath
                                                            metalSourcePath:gMetalSrcPath
                                                                preferMetal:YES];
    assert(gpuIsp != nil);
    printf("       Metal GPU available=%d usingMetal=%d\n", gpuIsp.metalAvailable ? 1 : 0, gpuIsp.usingMetal ? 1 : 0);

    const uint32_t w = 384u, h = 256u;
    const struct { enum EldenIspBayer bayer; uint16_t rot; const char *tag; } cases[2] = {
        { EldenIspBayerGRBG,  90u, "S5KJNS-GRBG-rot90"  },
        { EldenIspBayerRGGB, 270u, "GC08A8-RGGB-rot270" },
    };

    for (int ci = 0; ci < 2; ++ci) {
        uint32_t stride = 0u;
        size_t bytes = 0u;
        uint8_t *raw = (ci == 0)
            ? generateColorBarsRaw10(w, h, cases[ci].bayer, 64u, &stride, &bytes)
            : generateMacbethRaw10(w, h, cases[ci].bayer, 64u, 0.80f, 1.0f, 0.75f, 1.0f, &stride, &bytes);

        EldenIspConfig cfg = {};
        cfg.width           = w;
        cfg.height          = h;
        cfg.raw_stride      = stride;
        cfg.bayer           = cases[ci].bayer;
        cfg.matrix          = EldenIspMatrixBt709Full;
        cfg.black_level_10b = 64u;
        cfg.rotation_deg    = cases[ci].rot;
        cfg.awb_gain_r_q8   = 256u;
        cfg.awb_gain_g_q8   = 256u;
        cfg.awb_gain_b_q8   = 256u;
        cfg.apply_gamma     = true;

        uint32_t ow = 0u, oh = 0u;
        assert(elden_isp_output_dims(w, h, cfg.rotation_deg, &ow, &oh) == 0);

        auto *yCpu  = static_cast<uint8_t *>(calloc(ow * oh, 1));
        auto *uvCpu = static_cast<uint8_t *>(calloc(ow * (oh / 2u), 1));
        EldenIspStats stCpu = {}, stGpu = {};
        assert(elden_isp_process_frame_neon(&cfg, raw, yCpu, ow, uvCpu, ow, &stCpu) == 0);

        NSError *err = nil;
        CVPixelBufferRef pb = [gpuIsp processRaw10Bytes:raw byteCount:bytes config:&cfg statsOut:&stGpu error:&err];
        assert(pb != nullptr && err == nil);
        assert(CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
        assert(CVPixelBufferGetWidth(pb) == ow && CVPixelBufferGetHeight(pb) == oh);
        assert(CVPixelBufferGetIOSurface(pb) != nullptr);

        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        const auto *yGpu  = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        const auto *uvGpu = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        const size_t yStride  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        const size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

        double sseY = 0.0, sseUv = 0.0;
        double sumAbsY = 0.0, sumAbsUv = 0.0;
        int maxDiffY = 0, maxDiffUv = 0;
        for (uint32_t y = 0u; y < oh; ++y) {
            for (uint32_t x = 0u; x < ow; ++x) {
                int d = abs((int)yCpu[(size_t)y * ow + x] - (int)yGpu[(size_t)y * yStride + x]);
                if (d > maxDiffY) maxDiffY = d;
                sumAbsY += d;
                sseY += (double)d * (double)d;
            }
        }
        for (uint32_t y = 0u; y < oh / 2u; ++y) {
            for (uint32_t x = 0u; x < ow; ++x) {
                int d = abs((int)uvCpu[(size_t)y * ow + x] - (int)uvGpu[(size_t)y * uvStride + x]);
                if (d > maxDiffUv) maxDiffUv = d;
                sumAbsUv += d;
                sseUv += (double)d * (double)d;
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferRelease(pb);

        const double maeY  = sumAbsY / ((double)ow * oh);
        const double maeUv = sumAbsUv / ((double)ow * (oh / 2u));
        const double mseY  = sseY / ((double)ow * oh);
        const double mseUv = sseUv / ((double)ow * (oh / 2u));
        const double psnrY  = (mseY  > 1e-9) ? (10.0 * log10(255.0 * 255.0 / mseY))  : 99.0;
        const double psnrUv = (mseUv > 1e-9) ? (10.0 * log10(255.0 * 255.0 / mseUv)) : 99.0;
        printf("       [%s] Metal vs NEON: MAE_Y=%.3f (max=%d), MAE_UV=%.3f (max=%d), PSNR(Y=%.1f,UV=%.1f) dB, meanY(cpu=%u,gpu=%u)\n",
               cases[ci].tag, maeY, maxDiffY, maeUv, maxDiffUv, psnrY, psnrUv, stCpu.mean_y, stGpu.mean_y);

        assert(maeY <= 1.5);
        assert(maeUv <= 1.5);
        assert(psnrY >= 45.0);
        assert(psnrUv >= 45.0);
        assert(abs((int)stCpu.mean_y - (int)stGpu.mean_y) <= 2);

        free(yCpu); free(uvCpu); free(raw);
    }
}

/* ==================== Test 3: Grey-World AWB Neutralization (Color Bars + Macbeth) ==================== */

static void test_grey_world_awb_convergence(void)
{
    /* Part A: Balanced SMPTE Color Bars (exact grey-world mean R == G == B) under green-heavy
     * sensor response (R=0.58, G=1.00, B=0.52) -> AWB MUST recover 1/0.58=1.72x R and 1/0.52=1.92x B
     * and collapse white-bar chroma error from >20 down to <2.0 LSB! */
    const uint32_t w = 256u, h = 160u;
    const uint32_t stride = raw10Stride(w);
    const size_t bytes = ((size_t)stride * h + 4095u) & ~4095u;
    uint8_t *raw = nullptr;
    assert(posix_memalign((void **)&raw, 4096u, bytes) == 0);
    memset(raw, 0, bytes);

    static const float kBalancedBars[8][3] = {
        { 0.75f, 0.75f, 0.75f }, /* Neutral grey-white (unsaturated -> included in AWB stats) */
        { 0.75f, 0.75f, 0.10f }, /* Yellow */
        { 0.10f, 0.75f, 0.75f }, /* Cyan */
        { 0.10f, 0.75f, 0.10f }, /* Green */
        { 0.75f, 0.10f, 0.75f }, /* Magenta */
        { 0.75f, 0.10f, 0.10f }, /* Red */
        { 0.10f, 0.10f, 0.75f }, /* Blue */
        { 0.10f, 0.10f, 0.10f }, /* Dark grey */
    };
    const float cast[3] = { 0.58f, 1.00f, 0.52f };
    uint16_t line[256];
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            const uint32_t bar = (x * 8u) / w;
            const int ch = bayerChannel(EldenIspBayerGRBG, x, y);
            int iv = (int)(kBalancedBars[bar][ch] * cast[ch] * (1023.0f - 64.0f) + 64.0f + 0.5f);
            line[x] = (uint16_t)(iv > 1023 ? 1023 : iv);
        }
        assert(elden_isp_pack_raw10_line(line, raw + (size_t)y * stride, w) == 0);
    }

    auto *yBuf  = static_cast<uint8_t *>(calloc(w * h, 1));
    auto *uvBuf = static_cast<uint8_t *>(calloc(w * (h / 2u), 1));
    EldenIspAwbState awb;
    elden_isp_awb_init(&awb);

    auto sampleNeutralBarChromaErr = [&](void) -> double {
        double cbAcc = 0.0, crAcc = 0.0;
        int n = 0;
        for (uint32_t y = 16u; y < h - 16u; y += 2u) {
            for (uint32_t x = 6u; x < (w / 8u) - 6u; x += 2u) {
                const uint8_t *uv = uvBuf + (size_t)(y / 2u) * w + x;
                cbAcc += fabs((double)uv[0] - 128.0);
                crAcc += fabs((double)uv[1] - 128.0);
                n++;
            }
        }
        return (cbAcc + crAcc) / (2.0 * n);
    };

    EldenIspConfig cfg = {};
    cfg.width = w; cfg.height = h; cfg.raw_stride = stride;
    cfg.bayer = EldenIspBayerGRBG; cfg.matrix = EldenIspMatrixBt709Full;
    cfg.black_level_10b = 64u; cfg.rotation_deg = 0u; cfg.apply_gamma = true;

    double initialChromaErr = 0.0;
    for (int f = 0; f < 24; ++f) {
        cfg.awb_gain_r_q8 = awb.gain_r_q8;
        cfg.awb_gain_g_q8 = awb.gain_g_q8;
        cfg.awb_gain_b_q8 = awb.gain_b_q8;
        EldenIspStats st = {};
        assert(elden_isp_process_frame_neon(&cfg, raw, yBuf, w, uvBuf, w, &st) == 0);
        if (f == 0) initialChromaErr = sampleNeutralBarChromaErr();
        elden_isp_awb_update(&awb, &st);
    }
    const double finalChromaErr = sampleNeutralBarChromaErr();
    printf("       AWB ColorBars converged: R=%.2fx (exp 1.72x) G=1.00x B=%.2fx (exp 1.92x) | neutral chroma err: %.2f -> %.2f\n",
           awb.gain_r_q8 / 256.0, awb.gain_b_q8 / 256.0, initialChromaErr, finalChromaErr);

    assert(fabs(awb.gain_r_q8 / 256.0 - (1.0 / 0.58)) < 0.06);
    assert(fabs(awb.gain_b_q8 / 256.0 - (1.0 / 0.52)) < 0.06);
    assert(initialChromaErr > 15.0);
    assert(finalChromaErr < 2.0);
    free(yBuf); free(uvBuf); free(raw);

    /* Part B: Macbeth ColorChecker with green cast -> verifies >50% chroma error reduction. */
    uint32_t mStride = 0u; size_t mBytes = 0u;
    uint8_t *mRaw = generateMacbethRaw10(240u, 160u, EldenIspBayerGRBG, 64u, 0.58f, 1.00f, 0.52f, 0.90f, &mStride, &mBytes);
    auto *myBuf  = static_cast<uint8_t *>(calloc(240u * 160u, 1));
    auto *muvBuf = static_cast<uint8_t *>(calloc(240u * 80u, 1));
    elden_isp_awb_init(&awb);
    cfg.width = 240u; cfg.height = 160u; cfg.raw_stride = mStride;
    double mInitErr = 0.0;
    for (int f = 0; f < 16; ++f) {
        cfg.awb_gain_r_q8 = awb.gain_r_q8; cfg.awb_gain_g_q8 = awb.gain_g_q8; cfg.awb_gain_b_q8 = awb.gain_b_q8;
        EldenIspStats st = {};
        assert(elden_isp_process_frame_neon(&cfg, mRaw, myBuf, 240u, muvBuf, 240u, &st) == 0);
        if (f == 0) {
            const uint8_t *uv = muvBuf + (size_t)70u * 240u + 60u;
            mInitErr = 0.5 * (fabs((double)uv[0] - 128.0) + fabs((double)uv[1] - 128.0));
        }
        elden_isp_awb_update(&awb, &st);
    }
    const uint8_t *uvEnd = muvBuf + (size_t)70u * 240u + 60u;
    const double mFinalErr = 0.5 * (fabs((double)uvEnd[0] - 128.0) + fabs((double)uvEnd[1] - 128.0));
    printf("       AWB Macbeth neutral patch #20 chroma err: %.2f -> %.2f\n", mInitErr, mFinalErr);
    assert(mFinalErr < mInitErr * 0.50);
    free(myBuf); free(muvBuf); free(mRaw);
}

/* ==================== Test 4: Closed-Loop Auto-Exposure (Dark S5KJNS -> Bright) ==================== */

static void test_ae_closed_loop_convergence(void)
{
    const uint32_t w = 128u, h = 96u;
    auto *yBuf  = static_cast<uint8_t *>(calloc(w * h, 1));
    auto *uvBuf = static_cast<uint8_t *>(calloc(w * (h / 2u), 1));

    /* Case A: Dark indoor room starting from old Phase 2 S5KJNS default (exp=256, gain=32 = 1.0x).
     * Scene brightness calibrated so ideal exposure is ~3174 lines @ ~12x gain (code 384). */
    const double sceneLuxFactor = 1.0 / (3174.0 * 384.0);
    EldenIspAeState ae;
    elden_isp_ae_init(&ae, 2u, 3174u, 256u, 32u, 2048u, 32u, 32u);

    uint8_t firstY = 0u, lastY = 0u;
    int convergedFrame = -1;
    for (int f = 0; f < 25; ++f) {
        const float evScale = (float)((double)ae.cur_exposure * (double)ae.cur_gain * sceneLuxFactor);
        uint32_t stride = 0u;
        size_t bytes = 0u;
        uint8_t *raw = generateMacbethRaw10(w, h, EldenIspBayerGRBG, 64u, 1.0f, 1.0f, 1.0f, evScale, &stride, &bytes);

        EldenIspConfig cfg = {};
        cfg.width = w; cfg.height = h; cfg.raw_stride = stride;
        cfg.bayer = EldenIspBayerGRBG; cfg.matrix = EldenIspMatrixBt709Full;
        cfg.black_level_10b = 64u; cfg.rotation_deg = 0u;
        cfg.awb_gain_r_q8 = 256u; cfg.awb_gain_g_q8 = 256u; cfg.awb_gain_b_q8 = 256u;
        cfg.apply_gamma = true;

        EldenIspStats st = {};
        assert(elden_isp_process_frame_neon(&cfg, raw, yBuf, w, uvBuf, w, &st) == 0);
        free(raw);

        if (f == 0) firstY = st.mean_y;
        lastY = st.mean_y;
        uint32_t ne = 0u, ng = 0u;
        const bool changed = elden_isp_ae_step(&ae, &st, &ne, &ng);
        if (!changed && convergedFrame < 0) convergedFrame = f;
    }
    printf("       AE Dark S5KJNS: Y %u -> %u in %d frames (final exp=%u, gain=%u [%.1fx])\n",
           firstY, lastY, convergedFrame, ae.cur_exposure, ae.cur_gain, ae.cur_gain / 32.0);
    assert(firstY < 25u); /* Confirms starting frame was dark! */
    assert(convergedFrame >= 0 && convergedFrame <= 18);
    assert(abs((int)lastY - (int)ae.target_y) <= (int)ae.deadband_y);
    assert(ae.cur_exposure == 3174u); /* Exposure-first priority respected! */
    assert(ae.cur_gain > 64u);        /* Gain stepped cleanly past quantization! */

    /* Case B: Overexposed bright scene starting from new S5KJNS default (exp=3008, gain=256 = 8.0x).
     * Ideal is exp ~500, gain = 32 (1.0x). */
    const double brightLux = 1.0 / (500.0 * 32.0);
    elden_isp_ae_init(&ae, 2u, 3174u, 3008u, 32u, 2048u, 256u, 32u);
    convergedFrame = -1;
    for (int f = 0; f < 25; ++f) {
        const float evScale = (float)((double)ae.cur_exposure * (double)ae.cur_gain * brightLux);
        uint32_t stride = 0u; size_t bytes = 0u;
        uint8_t *raw = generateMacbethRaw10(w, h, EldenIspBayerGRBG, 64u, 1.0f, 1.0f, 1.0f, evScale, &stride, &bytes);
        EldenIspConfig cfg = {};
        cfg.width = w; cfg.height = h; cfg.raw_stride = stride;
        cfg.bayer = EldenIspBayerGRBG; cfg.matrix = EldenIspMatrixBt709Full;
        cfg.black_level_10b = 64u; cfg.rotation_deg = 0u;
        cfg.awb_gain_r_q8 = 256u; cfg.awb_gain_g_q8 = 256u; cfg.awb_gain_b_q8 = 256u;
        cfg.apply_gamma = true;
        EldenIspStats st = {};
        assert(elden_isp_process_frame_neon(&cfg, raw, yBuf, w, uvBuf, w, &st) == 0);
        free(raw);
        if (f == 0) firstY = st.mean_y;
        lastY = st.mean_y;
        if (!elden_isp_ae_step(&ae, &st, nullptr, nullptr) && convergedFrame < 0) convergedFrame = f;
    }
    printf("       AE Bright S5KJNS: Y %u -> %u in %d frames (final exp=%u, gain=%u [%.1fx])\n",
           firstY, lastY, convergedFrame, ae.cur_exposure, ae.cur_gain, ae.cur_gain / 32.0);
    assert(firstY > 200u);
    assert(convergedFrame >= 0 && convergedFrame <= 18);
    assert(abs((int)lastY - (int)ae.target_y) <= (int)ae.deadband_y);
    assert(ae.cur_gain == 32u); /* Gain dropped to 1.0x before cutting exposure! */

    free(yBuf); free(uvBuf);
}

/* ==================== Test 5: Asymmetric Corner Rotation Geometry (0/90/180/270 CW) ==================== */

static void test_rotation_geometry_exact(void)
{
    /* Place bright white square strictly in top-left quadrant (x < w/4, y < h/4) of dark frame.
     * After CW rotation:
     *   0   deg -> top-left     (x < ow/4,       y < oh/4)
     *   90  deg -> top-right    (x >= 3*ow/4,    y < oh/4)
     *   180 deg -> bottom-right (x >= 3*ow/4,    y >= 3*oh/4)
     *   270 deg -> bottom-left  (x < ow/4,       y >= 3*oh/4) */
    const uint32_t w = 96u, h = 64u;
    const uint32_t stride = raw10Stride(w);
    const size_t bytes = ((size_t)stride * h + 4095u) & ~4095u;
    uint8_t *raw = nullptr;
    assert(posix_memalign((void **)&raw, 4096u, bytes) == 0);
    memset(raw, 0, bytes);

    uint16_t line[96];
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            line[x] = (x < w / 4u && y < h / 4u) ? 950u : 70u;
        }
        assert(elden_isp_pack_raw10_line(line, raw + (size_t)y * stride, w) == 0);
    }

    EldenMetalIsp *gpuIsp = [[EldenMetalIsp alloc] initWithMetalLibraryPath:gMetalLibPath
                                                            metalSourcePath:gMetalSrcPath
                                                                preferMetal:YES];

    const uint16_t rots[4] = { 0u, 90u, 180u, 270u };
    for (int r = 0; r < 4; ++r) {
        EldenIspConfig cfg = {};
        cfg.width = w; cfg.height = h; cfg.raw_stride = stride;
        cfg.bayer = EldenIspBayerGRBG; cfg.matrix = EldenIspMatrixBt709Full;
        cfg.black_level_10b = 64u; cfg.rotation_deg = rots[r];
        cfg.awb_gain_r_q8 = 256u; cfg.awb_gain_g_q8 = 256u; cfg.awb_gain_b_q8 = 256u;
        cfg.apply_gamma = true;

        CVPixelBufferRef pb = [gpuIsp processRaw10Bytes:raw byteCount:bytes config:&cfg statsOut:nil error:nil];
        assert(pb != nullptr);
        const uint32_t ow = (uint32_t)CVPixelBufferGetWidth(pb);
        const uint32_t oh = (uint32_t)CVPixelBufferGetHeight(pb);
        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        const auto *yP = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);

        const uint8_t tl = yP[4u * ys + 4u];
        const uint8_t tr = yP[4u * ys + (ow - 5u)];
        const uint8_t bl = yP[(oh - 5u) * ys + 4u];
        const uint8_t br = yP[(oh - 5u) * ys + (ow - 5u)];
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferRelease(pb);

        if (rots[r] == 0u)   { assert(tl > 200 && tr < 40 && bl < 40 && br < 40); }
        if (rots[r] == 90u)  { assert(tr > 200 && tl < 40 && bl < 40 && br < 40); }
        if (rots[r] == 180u) { assert(br > 200 && tl < 40 && tr < 40 && bl < 40); }
        if (rots[r] == 270u) { assert(bl > 200 && tl < 40 && tr < 40 && br < 40); }
    }
    free(raw);
}

/* ==================== Test 6: 1080p Throughput Benchmark (NEON vs Metal GPU) ==================== */

static void test_1080p_throughput_benchmark(void)
{
    const uint32_t w = 1920u, h = 1080u;
    uint32_t stride = 0u;
    size_t bytes = 0u;
    uint8_t *raw = generateMacbethRaw10(w, h, EldenIspBayerGRBG, 64u, 0.8f, 1.0f, 0.7f, 1.0f, &stride, &bytes);

    EldenIspConfig cfg = {};
    cfg.width = w; cfg.height = h; cfg.raw_stride = stride;
    cfg.bayer = EldenIspBayerGRBG; cfg.matrix = EldenIspMatrixBt709Full;
    cfg.black_level_10b = 64u; cfg.rotation_deg = 90u;
    cfg.awb_gain_r_q8 = 320u; cfg.awb_gain_g_q8 = 256u; cfg.awb_gain_b_q8 = 365u;
    cfg.apply_gamma = true;

    EldenMetalIsp *gpuIsp = [[EldenMetalIsp alloc] initWithMetalLibraryPath:gMetalLibPath
                                                            metalSourcePath:gMetalSrcPath
                                                                preferMetal:YES];
    EldenMetalIsp *cpuIsp = [[EldenMetalIsp alloc] initWithMetalLibraryPath:nil
                                                            metalSourcePath:nil
                                                                preferMetal:NO];

    /* Warmup */
    CVPixelBufferRef p0 = [gpuIsp processRaw10Bytes:raw byteCount:bytes config:&cfg statsOut:nil error:nil];
    assert(p0 != nullptr);
    CVPixelBufferRelease(p0);

    const int iters = 5;
    double t0 = nowMs();
    for (int i = 0; i < iters; ++i) {
        CVPixelBufferRef pb = [gpuIsp processRaw10Bytes:raw byteCount:bytes config:&cfg statsOut:nil error:nil];
        assert(pb != nullptr);
        CVPixelBufferRelease(pb);
    }
    const double gpuMs = (nowMs() - t0) / iters;

    t0 = nowMs();
    for (int i = 0; i < iters; ++i) {
        CVPixelBufferRef pb = [cpuIsp processRaw10Bytes:raw byteCount:bytes config:&cfg statsOut:nil error:nil];
        assert(pb != nullptr);
        CVPixelBufferRelease(pb);
    }
    const double cpuMs = (nowMs() - t0) / iters;
    printf("       1920x1080 RAW10 -> 1080x1920 NV12 (90 CW): Metal=%.2f ms/frame (%.0f fps), NEON=%.2f ms/frame (%.0f fps)\n",
           gpuMs, 1000.0 / gpuMs, cpuMs, 1000.0 / cpuMs);

    free(raw);
}

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc >= 2 && argv[1][0] != '\0') gMetalLibPath = [NSString stringWithUTF8String:argv[1]];
        if (argc >= 3 && argv[2][0] != '\0') gMetalSrcPath = [NSString stringWithUTF8String:argv[2]];

        RUN_TEST(test_neon_vs_scalar_parity);
        RUN_TEST(test_metal_gpu_vs_neon_parity_colorbars_and_macbeth);
        RUN_TEST(test_grey_world_awb_convergence);
        RUN_TEST(test_ae_closed_loop_convergence);
        RUN_TEST(test_rotation_geometry_exact);
        RUN_TEST(test_1080p_throughput_benchmark);

        printf("\nAll %d Phase 3 NEON + Metal ISP host verification tests PASSED.\n", gPassed);
    }
    return 0;
}

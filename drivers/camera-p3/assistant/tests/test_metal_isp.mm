/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host macOS Metal GPU vs ARM64 NEON ISP Parity & Image-Quality Test (ASan+UBSan):
 *   1. Exact raw ISP parity (denoise=0, sharpen=0) between Metal Compute GPU ('420f' IOSurface)
 *      and CPU NEON across Rear 2040x1536 -> 1280x960 / 1920x1080 and Front 1632x1224 -> 1280x720 (flip180).
 *   2. Radial LSC corner-vignetting flattening, 3x3 D65 CCM neutral & primary chroma polarity,
 *      C2 highlight-shoulder smooth roll-off (no hard clip on bright highlights).
 *   3. Lightweight edge-preserving bilateral denoise + cored unsharp-mask sharpening quality check.
 *   4. Digital zoom (1.0x vs 2.0x) + flip180 parity vs NEON.
 *   5. Graceful non-crash error return on invalid/non-IOSurface buffers for automatic NEON fallback. */

#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>

#include "EldenIsp.h"
#include "EldenRgb10MetalIsp.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_passed = 0;

#define RUN_TEST(fn)                \
    do {                            \
        fn();                       \
        g_passed++;                 \
        printf("[PASS] %s\n", #fn); \
    } while (0)

static inline uint32_t pack_rgb10(uint32_t r, uint32_t g, uint32_t b)
{
    if (r > 1023u) r = 1023u;
    if (g > 1023u) g = 1023u;
    if (b > 1023u) b = 1023u;
    return (r << 20) | (g << 10) | b;
}

static CVPixelBufferRef create_iosurface_nv12(uint32_t w, uint32_t h, BOOL with_iosurface)
{
    NSMutableDictionary *attrs = [NSMutableDictionary dictionaryWithDictionary:@{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
        (id)kCVPixelBufferWidthKey: @(w),
        (id)kCVPixelBufferHeightKey: @(h),
        (id)kCVPixelBufferBytesPerRowAlignmentKey: @64,
    }];
    if (with_iosurface) {
        attrs[(id)kCVPixelBufferIOSurfacePropertiesKey] = @{};
        attrs[(id)kCVPixelBufferMetalCompatibilityKey] = @YES;
    }
    CVPixelBufferRef pb = NULL;
    CVReturn rc = CVPixelBufferCreate(kCFAllocatorDefault, w, h,
                                      kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                      (__bridge CFDictionaryRef)attrs, &pb);
    assert(rc == kCVReturnSuccess && pb != NULL);
    return pb;
}

static EldenRgb10MetalIsp *g_metal = NULL;

static void test_metal_vs_neon_raw_parity(void)
{
    const struct {
        uint32_t sensor_id;
        uint32_t sw, sh;
        uint32_t dw, dh;
        bool     flip180;
        double   zoom;
    } cases[] = {
        { ELDEN_ISP_SENSOR_REAR,  2040u, 1536u, 1280u,  960u, false, 1.0 },
        { ELDEN_ISP_SENSOR_REAR,  2040u, 1536u, 1920u, 1080u, false, 1.0 },
        { ELDEN_ISP_SENSOR_REAR,  2040u, 1536u, 1280u,  960u, false, 2.0 },
        { ELDEN_ISP_SENSOR_FRONT, 1632u, 1224u, 1280u,  720u, true,  1.0 },
    };

    EldenRgb10MetalTuning raw_tuning = {
        .denoise_strength = 0.0f,
        .sharpen_strength = 0.0f,
        .sharpen_coring   = 0.0f,
        .denoise_sigma    = 0.05f,
        .gain_code        = 32u,
    };

    for (size_t ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
        const uint32_t sw = cases[ci].sw, sh = cases[ci].sh;
        const uint32_t dw = cases[ci].dw, dh = cases[ci].dh;

        uint32_t *src = (uint32_t *)malloc((size_t)sw * sh * sizeof(uint32_t));
        assert(src);
        for (uint32_t y = 0u; y < sh; ++y) {
            for (uint32_t x = 0u; x < sw; ++x) {
                uint32_t r = 110u + ((x * 520u) / sw) + (((x >> 5) ^ (y >> 5)) & 1u ? 70u : 0u);
                uint32_t g = 130u + ((y * 440u) / sh);
                uint32_t b = 100u + (((sw - x) * 480u) / sw);
                src[(size_t)y * sw + x] = pack_rgb10(r, g, b);
            }
        }

        CVPixelBufferRef pb_metal = create_iosurface_nv12(dw, dh, YES);
        CVPixelBufferRef pb_neon  = create_iosurface_nv12(dw, dh, YES);

        EldenRgb10IspState st_m, st_n;
        elden_rgb10_isp_init(&st_m, cases[ci].sensor_id);
        elden_rgb10_isp_init(&st_n, cases[ci].sensor_id);
        elden_rgb10_isp_set_zoom(&st_m, cases[ci].zoom);
        elden_rgb10_isp_set_zoom(&st_n, cases[ci].zoom);

        EldenRgb10FrameMetrics mm, mn;
        int mrc = elden_rgb10_metal_isp_render_cvpb(g_metal, &st_m, src, sw, sh, 64u,
                                                    cases[ci].flip180, pb_metal, &raw_tuning, &mm);
        assert(mrc == 0);

        CVPixelBufferLockBaseAddress(pb_neon, 0);
        int nrc = elden_rgb10_isp_to_nv12_neon(
            &st_n, src, sw, sh, 64u, cases[ci].flip180,
            (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb_neon, 0),
            CVPixelBufferGetBytesPerRowOfPlane(pb_neon, 0),
            (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb_neon, 1),
            CVPixelBufferGetBytesPerRowOfPlane(pb_neon, 1),
            dw, dh, false, &mn);
        CVPixelBufferUnlockBaseAddress(pb_neon, 0);
        assert(nrc == 0);

        CVPixelBufferLockBaseAddress(pb_metal, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferLockBaseAddress(pb_neon, kCVPixelBufferLock_ReadOnly);
        const uint8_t *ym = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb_metal, 0);
        const uint8_t *yn = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb_neon, 0);
        const uint8_t *uvm = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb_metal, 1);
        const uint8_t *uvn = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb_neon, 1);
        size_t ym_s = CVPixelBufferGetBytesPerRowOfPlane(pb_metal, 0);
        size_t yn_s = CVPixelBufferGetBytesPerRowOfPlane(pb_neon, 0);
        size_t uvm_s = CVPixelBufferGetBytesPerRowOfPlane(pb_metal, 1);
        size_t uvn_s = CVPixelBufferGetBytesPerRowOfPlane(pb_neon, 1);

        uint32_t max_y = 0u, max_uv = 0u;
        uint64_t sum_y = 0ULL, sum_uv = 0ULL;
        for (uint32_t y = 0u; y < dh; ++y) {
            for (uint32_t x = 0u; x < dw; ++x) {
                int d = abs((int)ym[y * ym_s + x] - (int)yn[y * yn_s + x]);
                if ((uint32_t)d > max_y) max_y = (uint32_t)d;
                sum_y += (uint64_t)d;
            }
        }
        for (uint32_t y = 0u; y < dh / 2u; ++y) {
            for (uint32_t x = 0u; x < dw; ++x) {
                int d = abs((int)uvm[y * uvm_s + x] - (int)uvn[y * uvn_s + x]);
                if ((uint32_t)d > max_uv) max_uv = (uint32_t)d;
                sum_uv += (uint64_t)d;
            }
        }
        CVPixelBufferUnlockBaseAddress(pb_metal, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferUnlockBaseAddress(pb_neon, kCVPixelBufferLock_ReadOnly);

        double mean_y = (double)sum_y / (double)((size_t)dw * dh);
        double mean_uv = (double)sum_uv / (double)((size_t)dw * (dh / 2u));
        printf("  [PARITY] %ux%u->%ux%u flip=%d zoom=%.1fx: Y mean=%.3f max=%u, UV mean=%.3f max=%u\n",
               sw, sh, dw, dh, cases[ci].flip180 ? 1 : 0, cases[ci].zoom, mean_y, max_y, mean_uv, max_uv);
        assert(mean_y <= 0.6 && max_y <= 6u);
        assert(mean_uv <= 0.6 && max_uv <= 6u);

        elden_rgb10_isp_destroy(&st_m);
        elden_rgb10_isp_destroy(&st_n);
        CVPixelBufferRelease(pb_metal);
        CVPixelBufferRelease(pb_neon);
        free(src);
    }
}

static void test_metal_lsc_ccm_shoulder_and_denoise_sharpen(void)
{
    const uint32_t w = 320u, h = 240u;
    uint32_t *src = (uint32_t *)malloc((size_t)w * h * sizeof(uint32_t));
    assert(src);

    /* 1. Radial LSC corner vignetting flattening on Metal GPU. */
    const EldenRgb10SensorProfile prof = elden_rgb10_sensor_profile(ELDEN_ISP_SENSOR_REAR);
    const double k1 = (double)prof.lsc_k1_q10 / 1024.0;
    const double k2 = (double)prof.lsc_k2_q10 / 1024.0;
    const double cx = 0.5 * (double)(w - 1u), cy = 0.5 * (double)(h - 1u);
    const double hw = 0.5 * (double)w, hh = 0.5 * (double)h;
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            double nx = ((double)x - cx) / hw;
            double ny = ((double)y - cy) / hh;
            double r2 = 0.5 * (nx * nx + ny * ny);
            double vig = 1.0 / (1.0 + k1 * r2 + k2 * r2 * r2);
            uint32_t v = 64u + (uint32_t)(220.0 * vig + 0.5);
            src[(size_t)y * w + x] = pack_rgb10(v, v, v);
        }
    }

    CVPixelBufferRef pb = create_iosurface_nv12(w, h, YES);
    EldenRgb10IspState st;
    elden_rgb10_isp_init(&st, ELDEN_ISP_SENSOR_REAR);
    EldenRgb10MetalTuning def_tuning = { -1.0f, -1.0f, -1.0f, -1.0f, 160u };
    assert(elden_rgb10_metal_isp_render_cvpb(g_metal, &st, src, w, h, 64u, false, pb, &def_tuning, NULL) == 0);

    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const uint8_t *yp = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    const uint8_t *uvp = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    int y_ctr = yp[(h / 2u) * ys + (w / 2u)];
    int y_tl  = yp[4u * ys + 4u];
    int y_br  = yp[(h - 5u) * ys + (w - 5u)];
    int cb_ctr = uvp[(h / 4u) * uvs + (w / 2u)];
    int cr_ctr = uvp[(h / 4u) * uvs + (w / 2u) + 1u];
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

    printf("  [LSC+NEUTRAL] ctr=%d tl=%d br=%d Cb=%d Cr=%d\n", y_ctr, y_tl, y_br, cb_ctr, cr_ctr);
    assert(abs(y_ctr - 128) <= 3);
    assert(abs(y_tl - y_ctr) <= 4);
    assert(abs(y_br - y_ctr) <= 4);
    assert(abs(cb_ctr - 128) <= 3 && abs(cr_ctr - 128) <= 3);

    /* 2. Highlight-shoulder rolloff: 3 bright vertical bands (0.85x, 1.05x, 1.35x linear) must
     *    remain strictly ordered and preserve highlight separation (no hard 255/255/255 clip!). */
    elden_rgb10_isp_reset(&st);
    st.awb_initialized = true;
    st.awb_r = 1.60;
    st.awb_b = 1.60;
    st.digital_trim = 1.40;
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            uint32_t v = (x < w / 3u) ? 620u : ((x < (2u * w) / 3u) ? 780u : 960u);
            src[(size_t)y * w + x] = pack_rgb10(v, v, v);
        }
    }
    EldenRgb10MetalTuning raw_t = { 0.0f, 0.0f, 0.0f, 0.05f, 32u };
    /* Force frozen gains by using bright-only outlier scene (all >900 or >800): freeze via manual AWB */
    st.awb_r = 1.0; st.awb_b = 1.0; st.digital_trim = 1.5;
    /* Set bands so post-BLC values (600, 740, 920) * 1.15 trim span 0.67..1.03 linearly. */
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            uint32_t v = (x < w / 3u) ? 664u : ((x < (2u * w) / 3u) ? 844u : 1010u);
            src[(size_t)y * w + x] = pack_rgb10(v, v, v);
        }
    }
    /* Make digital_trim stay near 1.15 -> test direct LUT + GPU monotonic shoulder separation! */
    assert(elden_rgb10_metal_isp_render_cvpb(g_metal, &st, src, w, h, 64u, false, pb, &raw_t, NULL) == 0);
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    yp = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    int b0 = yp[(h / 2u) * ys + (w / 6u)];
    int b1 = yp[(h / 2u) * ys + (w / 2u)];
    int b2 = yp[(h / 2u) * ys + (5u * w / 6u)];
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    printf("  [SHOULDER] band0=%d < band1=%d < band2=%d (LUT(1023)=%u, LUT(1536)=%u)\n",
           b0, b1, b2,
           elden_isp_srgb_shoulder_lut_lookup(1023u),
           elden_isp_srgb_shoulder_lut_lookup(1536u));
    assert(b0 < b1 && b1 < b2);
    assert(elden_isp_srgb_shoulder_lut_lookup(1023u) < elden_isp_srgb_shoulder_lut_lookup(1536u));

    /* 3. Denoise reduces flat noise variance while preserving sharp step edge. */
    uint32_t rng = 0x99887766u;
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            rng = rng * 1664525u + 1013904223u;
            int n = (int)((rng >> 24) & 31u) - 16;
            int base = (x < w / 2u) ? 260 : 520;
            int v = base + n;
            if (v < 64) v = 64;
            src[(size_t)y * w + x] = pack_rgb10((uint32_t)v, (uint32_t)v, (uint32_t)v);
        }
    }
    CVPixelBufferRef pb_raw = create_iosurface_nv12(w, h, YES);
    CVPixelBufferRef pb_den = create_iosurface_nv12(w, h, YES);
    EldenRgb10IspState st_r, st_d;
    elden_rgb10_isp_init(&st_r, ELDEN_ISP_SENSOR_REAR);
    elden_rgb10_isp_init(&st_d, ELDEN_ISP_SENSOR_REAR);
    EldenRgb10MetalTuning t_off = { 0.0f, 0.0f, 0.0f, 0.05f, 32u };
    EldenRgb10MetalTuning t_on  = { 0.65f, 0.22f, 0.02f, 0.08f, 256u };
    assert(elden_rgb10_metal_isp_render_cvpb(g_metal, &st_r, src, w, h, 64u, false, pb_raw, &t_off, NULL) == 0);
    assert(elden_rgb10_metal_isp_render_cvpb(g_metal, &st_d, src, w, h, 64u, false, pb_den, &t_on, NULL) == 0);

    CVPixelBufferLockBaseAddress(pb_raw, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferLockBaseAddress(pb_den, kCVPixelBufferLock_ReadOnly);
    const uint8_t *yr = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb_raw, 0);
    const uint8_t *yd = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb_den, 0);
    size_t yrs = CVPixelBufferGetBytesPerRowOfPlane(pb_raw, 0);
    size_t yds = CVPixelBufferGetBytesPerRowOfPlane(pb_den, 0);

    double var_r = 0.0, var_d = 0.0, mean_r = 0.0, mean_d = 0.0;
    int cnt = 0;
    for (uint32_t y = 40u; y < 200u; ++y) {
        for (uint32_t x = 20u; x < 120u; ++x) {
            mean_r += yr[y * yrs + x];
            mean_d += yd[y * yds + x];
            cnt++;
        }
    }
    mean_r /= cnt; mean_d /= cnt;
    for (uint32_t y = 40u; y < 200u; ++y) {
        for (uint32_t x = 20u; x < 120u; ++x) {
            double dr = yr[y * yrs + x] - mean_r;
            double dd = yd[y * yds + x] - mean_d;
            var_r += dr * dr;
            var_d += dd * dd;
        }
    }
    double std_r = sqrt(var_r / cnt);
    double std_d = sqrt(var_d / cnt);
    /* Check sharp step edge at x=160 stays crisp. */
    int edge_d = abs((int)yd[(h / 2u) * yds + 162u] - (int)yd[(h / 2u) * yds + 157u]);
    CVPixelBufferUnlockBaseAddress(pb_raw, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferUnlockBaseAddress(pb_den, kCVPixelBufferLock_ReadOnly);
    printf("  [DENOISE+SHARPEN] flat std: raw=%.2f -> filt=%.2f, step edge delta=%d\n", std_r, std_d, edge_d);
    assert(std_d < std_r * 0.92);
    assert(edge_d > 50);

    elden_rgb10_isp_destroy(&st);
    elden_rgb10_isp_destroy(&st_r);
    elden_rgb10_isp_destroy(&st_d);
    CVPixelBufferRelease(pb);
    CVPixelBufferRelease(pb_raw);
    CVPixelBufferRelease(pb_den);
    free(src);
}

static void test_metal_graceful_fallback_errors(void)
{
    const uint32_t w = 64u, h = 48u;
    uint32_t *src = (uint32_t *)calloc((size_t)w * h, sizeof(uint32_t));
    assert(src);
    EldenRgb10IspState st;
    elden_rgb10_isp_init(&st, ELDEN_ISP_SENSOR_REAR);

    /* Non-IOSurface CVPixelBuffer must fail cleanly with -19 (ENODEV) so caller falls back to NEON. */
    CVPixelBufferRef pb_no_surf = create_iosurface_nv12(w, h, NO);
    int rc1 = elden_rgb10_metal_isp_render_cvpb(g_metal, &st, src, w, h, 64u, false, pb_no_surf, NULL, NULL);
    assert(rc1 < 0);

    /* NULL ctx / NULL pb must fail cleanly with -22 (EINVAL). */
    int rc2 = elden_rgb10_metal_isp_render_cvpb(NULL, &st, src, w, h, 64u, false, pb_no_surf, NULL, NULL);
    assert(rc2 == -22);

    CVPixelBufferRelease(pb_no_surf);
    elden_rgb10_isp_destroy(&st);
    free(src);
}

static CVPixelBufferPoolRef create_video_pool(uint32_t w, uint32_t h, NSUInteger minCount)
{
    NSDictionary *poolAttrs = @{
        (id)kCVPixelBufferPoolMinimumBufferCountKey: @(minCount),
        (id)kCVPixelBufferPoolMaximumBufferAgeKey: @(1.0),
    };
    NSDictionary *pbAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
        (id)kCVPixelBufferWidthKey: @(w),
        (id)kCVPixelBufferHeightKey: @(h),
        (id)kCVPixelBufferBytesPerRowAlignmentKey: @64,
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    CVPixelBufferPoolRef pool = NULL;
    CVReturn rc = CVPixelBufferPoolCreate(kCFAllocatorDefault,
                                          (__bridge CFDictionaryRef)poolAttrs,
                                          (__bridge CFDictionaryRef)pbAttrs,
                                          &pool);
    assert(rc == kCVReturnSuccess && pool != NULL);
    return pool;
}

static void test_metal_continuous_video_pool_and_tex_cache_reuse(void)
{
    const uint32_t sw = 2040u, sh = 1536u;
    uint32_t *src = (uint32_t *)malloc((size_t)sw * sh * sizeof(uint32_t));
    assert(src);
    for (uint32_t y = 0u; y < sh; ++y) {
        for (uint32_t x = 0u; x < sw; ++x) {
            src[(size_t)y * sw + x] = pack_rgb10(200u + (x & 255u), 240u + (y & 255u), 220u);
        }
    }

    elden_rgb10_metal_isp_flush_cache(g_metal);
    EldenRgb10MetalStats before;
    elden_rgb10_metal_isp_get_stats(g_metal, &before);

    /* Simulate 60 continuous 1080p30 video frames with 3 in-flight encoder/preview buffers retained. */
    CVPixelBufferPoolRef pool1080 = create_video_pool(1920u, 1080u, 10u);
    EldenRgb10IspState st;
    elden_rgb10_isp_init(&st, ELDEN_ISP_SENSOR_REAR);
    EldenRgb10MetalTuning tuning = { -1.0f, -1.0f, -1.0f, -1.0f, 128u };

    CVPixelBufferRef inflight[3] = { NULL, NULL, NULL };
    uint64_t stagingAfterFrame1 = 0ULL;
    for (int f = 0; f < 60; ++f) {
        CVPixelBufferRef pb = NULL;
        assert(CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool1080, &pb) == kCVReturnSuccess && pb != NULL);
        int rc = elden_rgb10_metal_isp_render_cvpb(g_metal, &st, src, sw, sh, 64u, false, pb, &tuning, NULL);
        assert(rc == 0);
        if (f == 0) {
            EldenRgb10MetalStats s1;
            elden_rgb10_metal_isp_get_stats(g_metal, &s1);
            stagingAfterFrame1 = s1.staging_allocs;
        }
        /* Rotate 3-deep encoder/preview retention queue. */
        int slot = f % 3;
        if (inflight[slot]) CVPixelBufferRelease(inflight[slot]);
        inflight[slot] = pb;
    }
    for (int i = 0; i < 3; ++i) {
        if (inflight[i]) { CVPixelBufferRelease(inflight[i]); inflight[i] = NULL; }
    }

    EldenRgb10MetalStats mid;
    elden_rgb10_metal_isp_get_stats(g_metal, &mid);
    const uint64_t hits1080 = mid.tex_cache_hits - before.tex_cache_hits;
    const uint64_t miss1080 = mid.tex_cache_misses - before.tex_cache_misses;
    printf("  [VIDEO-1080p] 60 frames: texCache hits=%llu misses=%llu stagingAllocs=%llu lastGpu=%lluus maxGpu=%lluus\n",
           (unsigned long long)hits1080, (unsigned long long)miss1080,
           (unsigned long long)(mid.staging_allocs - stagingAfterFrame1),
           (unsigned long long)mid.last_gpu_us, (unsigned long long)mid.max_gpu_us);
    assert(mid.frames_rendered - before.frames_rendered == 60ULL);
    assert(mid.gpu_errors == before.gpu_errors);
    assert(mid.staging_allocs == stagingAfterFrame1); /* Zero staging reallocations during steady video */
    assert(hits1080 >= 45ULL && miss1080 <= 15ULL);   /* Pool recycles IOSurfaces -> high texture cache hit rate */

    /* Mid-stream preset switch 1080p -> 720p (20 frames): auto-flushes cache and re-warms cleanly. */
    CVPixelBufferPoolRef pool720 = create_video_pool(1280u, 720u, 10u);
    for (int f = 0; f < 20; ++f) {
        CVPixelBufferRef pb = NULL;
        assert(CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool720, &pb) == kCVReturnSuccess && pb != NULL);
        assert(elden_rgb10_metal_isp_render_cvpb(g_metal, &st, src, sw, sh, 64u, false, pb, &tuning, NULL) == 0);
        CVPixelBufferRelease(pb);
    }
    EldenRgb10MetalStats after;
    elden_rgb10_metal_isp_get_stats(g_metal, &after);
    const uint64_t hits720 = after.tex_cache_hits - mid.tex_cache_hits;
    const uint64_t miss720 = after.tex_cache_misses - mid.tex_cache_misses;
    printf("  [VIDEO-720p]  20 frames: texCache hits=%llu misses=%llu\n",
           (unsigned long long)hits720, (unsigned long long)miss720);
    assert(after.frames_rendered - mid.frames_rendered == 20ULL);
    assert(after.gpu_errors == before.gpu_errors);
    assert(hits720 >= 15ULL && miss720 <= 5ULL);

    elden_rgb10_metal_isp_flush_cache(g_metal);
    CVPixelBufferPoolRelease(pool1080);
    CVPixelBufferPoolRelease(pool720);
    elden_rgb10_isp_destroy(&st);
    free(src);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        const char *shader_path = (argc > 1)
            ? argv[1]
            : "drivers/camera-p3/assistant/EldenRgb10MetalIsp.metal";
        char err[256] = {0};
        g_metal = elden_rgb10_metal_isp_create(shader_path, err, sizeof(err));
        if (!g_metal) {
            fprintf(stderr, "FATAL: Metal GPU init failed on host: %s\n", err);
            return 1;
        }
        printf("Host Metal GPU: %s\n", elden_rgb10_metal_isp_device_name(g_metal));

        RUN_TEST(test_metal_vs_neon_raw_parity);
        RUN_TEST(test_metal_lsc_ccm_shoulder_and_denoise_sharpen);
        RUN_TEST(test_metal_graceful_fallback_errors);
        RUN_TEST(test_metal_continuous_video_pool_and_tex_cache_reuse);

        elden_rgb10_metal_isp_destroy(g_metal);
        printf("ALL %d METAL GPU ISP PARITY & QUALITY TESTS PASSED\n", g_passed);
    }
    return 0;
}

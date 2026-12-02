/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan & Release Benchmark tests for Camera Phase C2 Userspace NEON ISP + CDAF:
 *   1. ARM64 NEON vs Scalar bit-accuracy (<= 1 LSB) across ALL Rear & Front Apple presets
 *      (1920x1080, 1440x1080, 1280x720, 640x480), aspect-preserving center crop, and 0/180 flip.
 *   2. Temporal IIR AWB (alpha=0.15) convergence, dark (<24) & saturated (>900) outlier rejection,
 *      and gentle [0.90..1.15] trim (no fighting 6x digital lift).
 *   3. Per-sensor radial quadratic LSC corner-vignetting flattening, 3x3 D65 CCM neutral/primary
 *      accuracy, exact IEC 61966-2-1 sRGB (1/2.4) LUT, and BT.709 full-range NV12 (420f).
 *   4. CDAF coarse-to-fine hill-climb (64 -> 16 -> 4, bounds [64..960]) across 5 distinct peaks,
 *      end-to-end blurred NV12 -> Tenengrad/Sobel ROI sharpness convergence, and auto-retrigger
 *      (>18% delta persisting for 6 consecutive frames, immune to 5-frame & transient glitches).
 *   5. EldenCamIsp.h (unixnu-appinstd /cam/snap header) RGBA8 (0/90/180/270) + NV12 compatibility.
 */

#include "EldenIsp.h"
#include "EldenCamWire.h"
#include "EldenCamIsp.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_passed = 0;

#define RUN_TEST(fn)                                    \
    do {                                                \
        fn();                                           \
        g_passed++;                                     \
        printf("[PASS] %s\n", #fn);                     \
    } while (0)

static inline uint32_t pack_rgb10(uint32_t r, uint32_t g, uint32_t b)
{
    if (r > 1023u) r = 1023u;
    if (g > 1023u) g = 1023u;
    if (b > 1023u) b = 1023u;
    return (r << 20) | (g << 10) | b;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* ==================== Test 1: NEON vs Scalar Bit-Accuracy, Presets & 180 Flip ==================== */

static void test_neon_vs_scalar_all_presets_and_flip(void)
{
    const struct {
        uint32_t sensor_id;
        uint32_t sw, sh;
        uint32_t dw, dh;
        bool     flip180;
    } cases[] = {
        { ELDEN_CAM_SENSOR_REAR,  2040u, 1536u, 1920u, 1080u, false },
        { ELDEN_CAM_SENSOR_REAR,  2040u, 1536u, 1440u, 1080u, false },
        { ELDEN_CAM_SENSOR_REAR,  2040u, 1536u, 1280u,  720u, false },
        { ELDEN_CAM_SENSOR_REAR,  2040u, 1536u,  640u,  480u, false },
        { ELDEN_CAM_SENSOR_FRONT, 1632u, 1224u, 1280u,  720u, true  },
        { ELDEN_CAM_SENSOR_FRONT, 1632u, 1224u, 1440u, 1080u, true  },
        { ELDEN_CAM_SENSOR_FRONT, 1632u, 1224u,  640u,  480u, true  },
    };

    uint32_t *rear_src = (uint32_t *)malloc((size_t)2040u * 1536u * sizeof(uint32_t));
    uint32_t *front_src = (uint32_t *)malloc((size_t)1632u * 1224u * sizeof(uint32_t));
    assert(rear_src && front_src);

    /* Fill synthetic rich test charts with gradients, color patches, and crisp checkerboard edges. */
    for (uint32_t y = 0u; y < 1536u; ++y) {
        for (uint32_t x = 0u; x < 2040u; ++x) {
            uint32_t r = 120u + ((x * 500u) / 2040u) + (((x >> 4) ^ (y >> 4)) & 1u ? 90u : 0u);
            uint32_t g = 140u + ((y * 420u) / 1536u) + (((x >> 5) & 1u) ? 70u : 0u);
            uint32_t b = 110u + (((2040u - x) * 460u) / 2040u);
            rear_src[(size_t)y * 2040u + x] = pack_rgb10(r, g, b);
        }
    }
    for (uint32_t y = 0u; y < 1224u; ++y) {
        for (uint32_t x = 0u; x < 1632u; ++x) {
            uint32_t r = 130u + ((x * 420u) / 1632u);
            uint32_t g = 150u + ((y * 380u) / 1224u);
            uint32_t b = 120u + (((x + y) * 200u) / 2856u);
            front_src[(size_t)y * 1632u + x] = pack_rgb10(r, g, b);
        }
    }

    for (size_t ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
        const uint32_t sw = cases[ci].sw, sh = cases[ci].sh;
        const uint32_t dw = cases[ci].dw, dh = cases[ci].dh;
        const uint32_t *src = (cases[ci].sensor_id == ELDEN_CAM_SENSOR_REAR) ? rear_src : front_src;

        /* Deliberately use non-trivial padded strides (+64 B) to catch stride/bounds bugs under ASan. */
        const size_t y_stride = (size_t)dw + 64u;
        const size_t uv_stride = (size_t)dw + 64u;
        uint8_t *yn  = (uint8_t *)calloc(y_stride * dh, 1u);
        uint8_t *uvn = (uint8_t *)calloc(uv_stride * (dh >> 1), 1u);
        uint8_t *ys  = (uint8_t *)calloc(y_stride * dh, 1u);
        uint8_t *uvs = (uint8_t *)calloc(uv_stride * (dh >> 1), 1u);
        assert(yn && uvn && ys && uvs);

        EldenRgb10IspState st_n, st_s;
        elden_rgb10_isp_init(&st_n, cases[ci].sensor_id);
        elden_rgb10_isp_init(&st_s, cases[ci].sensor_id);

        EldenRgb10FrameMetrics mn, ms;
        assert(elden_rgb10_isp_to_nv12_neon(&st_n, src, sw, sh, 64u, cases[ci].flip180,
                                            yn, y_stride, uvn, uv_stride, dw, dh, true, &mn) == 0);
        assert(elden_rgb10_isp_to_nv12_scalar(&st_s, src, sw, sh, 64u, cases[ci].flip180,
                                              ys, y_stride, uvs, uv_stride, dw, dh, true, &ms) == 0);

        /* Verify aspect-preserving center crop for 16:9 outputs from 4:3 inputs. */
        if (dw == 1920u && dh == 1080u) {
            assert(st_n.crop_x == 0u && st_n.crop_w == 2040u);
            assert(st_n.crop_h == 1146u && st_n.crop_y == 195u);
        } else if (dw == 1440u && dh == 1080u) {
            /* 2040x1536 is 85:64 -> 2040x1530 exact 4:3; 1632x1224 is exact 4:3 -> uncropped. */
            const uint32_t exp_ch = (sw == 2040u) ? 1530u : sh;
            assert(st_n.crop_x == 0u && st_n.crop_w == sw && st_n.crop_h == exp_ch);
        }

        uint32_t max_y_diff = 0u, max_uv_diff = 0u;
        for (uint32_t y = 0u; y < dh; ++y) {
            for (uint32_t x = 0u; x < dw; ++x) {
                int d = (int)yn[(size_t)y * y_stride + x] - (int)ys[(size_t)y * y_stride + x];
                if (d < 0) d = -d;
                if ((uint32_t)d > max_y_diff) max_y_diff = (uint32_t)d;
            }
        }
        for (uint32_t y = 0u; y < (dh >> 1); ++y) {
            for (uint32_t x = 0u; x < dw; ++x) {
                int d = (int)uvn[(size_t)y * uv_stride + x] - (int)uvs[(size_t)y * uv_stride + x];
                if (d < 0) d = -d;
                if ((uint32_t)d > max_uv_diff) max_uv_diff = (uint32_t)d;
            }
        }
        assert(max_y_diff <= 1u);
        assert(max_uv_diff <= 1u);
        assert(mn.cdaf_sharpness > 0ULL && ms.cdaf_sharpness > 0ULL);
        uint64_t sdiff = (mn.cdaf_sharpness > ms.cdaf_sharpness)
                             ? (mn.cdaf_sharpness - ms.cdaf_sharpness)
                             : (ms.cdaf_sharpness - mn.cdaf_sharpness);
        assert(sdiff * 100ULL <= ms.cdaf_sharpness * 2ULL); /* <= 2% CDAF metric parity */

        elden_rgb10_isp_destroy(&st_n);
        elden_rgb10_isp_destroy(&st_s);
        free(yn); free(uvn); free(ys); free(uvs);
    }

    /* Verify 180-degree flip geometry: bright top-left quadrant maps to bottom-right quadrant. */
    const uint32_t fw = 128u, fh = 96u;
    uint32_t *fsrc = (uint32_t *)calloc((size_t)fw * fh, sizeof(uint32_t));
    uint8_t *y0 = (uint8_t *)calloc((size_t)fw * fh, 1u);
    uint8_t *uv0 = (uint8_t *)calloc((size_t)fw * (fh >> 1), 1u);
    uint8_t *y180 = (uint8_t *)calloc((size_t)fw * fh, 1u);
    uint8_t *uv180 = (uint8_t *)calloc((size_t)fw * (fh >> 1), 1u);
    assert(fsrc && y0 && uv0 && y180 && uv180);
    for (uint32_t y = 0u; y < fh; ++y) {
        for (uint32_t x = 0u; x < fw; ++x) {
            uint32_t v = (x < 32u && y < 24u) ? 700u : 220u;
            fsrc[(size_t)y * fw + x] = pack_rgb10(v, v, v);
        }
    }
    EldenRgb10IspState st_f;
    elden_rgb10_isp_init(&st_f, ELDEN_CAM_SENSOR_FRONT);
    assert(elden_rgb10_isp_to_nv12_neon(&st_f, fsrc, fw, fh, 64u, false, y0, fw, uv0, fw, fw, fh, false, NULL) == 0);
    elden_rgb10_isp_reset(&st_f);
    assert(elden_rgb10_isp_to_nv12_neon(&st_f, fsrc, fw, fh, 64u, true, y180, fw, uv180, fw, fw, fh, false, NULL) == 0);
    /* Top-left bright marker at (10,10) in 0-deg appears at bottom-right (fw-11, fh-11) in 180-deg. */
    assert(y0[10u * fw + 10u] > 200u && y0[(fh - 11u) * fw + (fw - 11u)] < 160u);
    assert(y180[(fh - 11u) * fw + (fw - 11u)] > 200u && y180[10u * fw + 10u] < 160u);

    elden_rgb10_isp_destroy(&st_f);
    free(fsrc); free(y0); free(uv0); free(y180); free(uv180);
    free(rear_src); free(front_src);
}

/* ==================== Test 2: Temporal IIR AWB, Outlier Rejection & Gentle Trim ==================== */

static void test_temporal_iir_awb_and_outlier_rejection(void)
{
    const uint32_t w = 128u, h = 96u;
    uint32_t *src = (uint32_t *)malloc((size_t)w * h * sizeof(uint32_t));
    uint8_t *yp = (uint8_t *)malloc((size_t)w * h);
    uint8_t *uvp = (uint8_t *)malloc((size_t)w * (h >> 1));
    assert(src && yp && uvp);

    /* Warm neutral scene: after bl=64 -> r=300, g=256, b=140 -> target wbR=0.8533, wbB=1.8286. */
    for (uint32_t i = 0u; i < w * h; ++i) src[i] = pack_rgb10(364u, 320u, 204u);

    EldenRgb10IspState st;
    elden_rgb10_isp_init(&st, ELDEN_CAM_SENSOR_REAR);
    EldenRgb10FrameMetrics m0;
    assert(elden_rgb10_isp_to_nv12_neon(&st, src, w, h, 64u, false, yp, w, uvp, w, w, h, false, &m0) == 0);
    assert(fabs(m0.awb_gain_r - (256.0 / 300.0)) < 0.01);
    assert(fabs(m0.awb_gain_b - (256.0 / 140.0)) < 0.01);
    assert(fabs(m0.digital_trim - 1.0) < 0.001); /* Inside HW AE deadband [150..260] -> 1.0x! */

    /* Center pixel chroma must be neutral gray (Cb=128±3, Cr=128±3). */
    const size_t c_uv = (size_t)(h / 4u) * w + (w / 2u);
    assert(abs((int)uvp[c_uv] - 128) <= 3);
    assert(abs((int)uvp[c_uv + 1u] - 128) <= 3);

    /* Inject 20% pitch-black (net < 24) and 20% saturated red (net > 900) outlier pixels.
     * Outlier rejection MUST keep AWB gains completely unchanged! */
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            if (y < h / 5u) src[(size_t)y * w + x] = pack_rgb10(72u, 70u, 68u);       /* dark outlier */
            else if (y >= (h * 4u) / 5u) src[(size_t)y * w + x] = pack_rgb10(1020u, 150u, 150u); /* sat outlier */
        }
    }
    EldenRgb10FrameMetrics m_out;
    assert(elden_rgb10_isp_to_nv12_neon(&st, src, w, h, 64u, false, yp, w, uvp, w, w, h, false, &m_out) == 0);
    assert(fabs(m_out.awb_gain_r - m0.awb_gain_r) < 0.005);
    assert(fabs(m_out.awb_gain_b - m0.awb_gain_b) < 0.005);

    /* Switch illuminant to cool daylight (r=200, g=256, b=300 -> wbR=1.28, wbB=0.8533):
     * Verify temporal IIR alpha=0.15 step on frame 1 and smooth convergence after 25 frames. */
    for (uint32_t i = 0u; i < w * h; ++i) src[i] = pack_rgb10(264u, 320u, 364u);
    EldenRgb10FrameMetrics m1;
    assert(elden_rgb10_isp_to_nv12_neon(&st, src, w, h, 64u, false, yp, w, uvp, w, w, h, false, &m1) == 0);
    const double exp_r1 = 0.85 * m_out.awb_gain_r + 0.15 * (256.0 / 200.0);
    const double exp_b1 = 0.85 * m_out.awb_gain_b + 0.15 * (256.0 / 300.0);
    assert(fabs(m1.awb_gain_r - exp_r1) < 0.005);
    assert(fabs(m1.awb_gain_b - exp_b1) < 0.005);

    EldenRgb10FrameMetrics m_conv = m1;
    for (int f = 0; f < 25; ++f) {
        assert(elden_rgb10_isp_to_nv12_neon(&st, src, w, h, 64u, false, yp, w, uvp, w, w, h, false, &m_conv) == 0);
    }
    assert(fabs(m_conv.awb_gain_r - 1.28) < 0.02);
    assert(fabs(m_conv.awb_gain_b - (256.0 / 300.0)) < 0.02);

    /* Very dark scene (net G=25) -> trim MUST clamp cleanly at <= 1.15 (NEVER 6.0x digital lift!). */
    for (uint32_t i = 0u; i < w * h; ++i) src[i] = pack_rgb10(89u, 89u, 89u);
    EldenRgb10FrameMetrics m_dark;
    assert(elden_rgb10_isp_to_nv12_neon(&st, src, w, h, 64u, false, yp, w, uvp, w, w, h, false, &m_dark) == 0);
    assert(m_dark.digital_trim >= 0.90 && m_dark.digital_trim <= 1.151);

    /* Very bright scene (net G=700) -> trim clamps cleanly at >= 0.90. */
    for (uint32_t i = 0u; i < w * h; ++i) src[i] = pack_rgb10(764u, 764u, 764u);
    EldenRgb10FrameMetrics m_hi;
    assert(elden_rgb10_isp_to_nv12_neon(&st, src, w, h, 64u, false, yp, w, uvp, w, w, h, false, &m_hi) == 0);
    assert(m_hi.digital_trim >= 0.899 && m_hi.digital_trim <= 1.15);

    elden_rgb10_isp_destroy(&st);
    free(src); free(yp); free(uvp);
}

/* ==================== Test 3: Radial LSC Flattening, 3x3 CCM, sRGB & BT.709 ==================== */

static void test_radial_lsc_ccm_srgb_and_bt709(void)
{
    const uint32_t w = 320u, h = 240u;
    uint32_t *src = (uint32_t *)malloc((size_t)w * h * sizeof(uint32_t));
    uint8_t *yp = (uint8_t *)malloc((size_t)w * h);
    uint8_t *uvp = (uint8_t *)malloc((size_t)w * (h >> 1));
    assert(src && yp && uvp);

    /* Synthesize a uniformly illuminated wall with realistic S5KJNS corner vignetting matching
     * 1 / (1 + k1*r^2 + k2*r^4) so corners fall to ~62.5% of center luminance. */
    const EldenRgb10SensorProfile prof = elden_rgb10_sensor_profile(ELDEN_CAM_SENSOR_REAR);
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

    EldenRgb10IspState st;
    elden_rgb10_isp_init(&st, ELDEN_CAM_SENSOR_REAR);
    assert(elden_rgb10_isp_to_nv12_neon(&st, src, w, h, 64u, false, yp, w, uvp, w, w, h, false, NULL) == 0);

    const int y_ctr = yp[(h / 2u) * w + (w / 2u)];
    const int y_tl  = yp[2u * w + 2u];
    const int y_tr  = yp[2u * w + (w - 3u)];
    const int y_bl  = yp[(h - 3u) * w + 2u];
    const int y_br  = yp[(h - 3u) * w + (w - 3u)];
    assert(abs(y_tl - y_ctr) <= 3);
    assert(abs(y_tr - y_ctr) <= 3);
    assert(abs(y_bl - y_ctr) <= 3);
    assert(abs(y_br - y_ctr) <= 3);

    /* Verify exact IEC 61966-2-1 sRGB (1/2.4) response on center pixel:
     * linear 220/1023 = 0.21505 -> sRGB = 1.055 * 0.21505^(1/2.4) - 0.055 = 0.5008 -> Y = 128! */
    assert(abs(y_ctr - 128) <= 3);

    /* Verify BT.709 full-range primary chroma polarity + CCM saturation (freeze neutral AWB=1.0). */
    elden_rgb10_isp_reset(&st);
    st.awb_initialized = true;
    st.awb_r = 1.0;
    st.awb_b = 1.0;

    /* Create 3 horizontal primary strips (R, G, B) of equal area so Grey-World AWB stays ~1.0. */
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            if (y < h / 3u) src[(size_t)y * w + x] = pack_rgb10(464u, 74u, 74u);       /* Red */
            else if (y < (2u * h) / 3u) src[(size_t)y * w + x] = pack_rgb10(74u, 464u, 74u); /* Green */
            else src[(size_t)y * w + x] = pack_rgb10(74u, 74u, 464u);                  /* Blue */
        }
    }
    assert(elden_rgb10_isp_to_nv12_neon(&st, src, w, h, 64u, false, yp, w, uvp, w, w, h, false, NULL) == 0);
    const size_t uv_red = (size_t)(h / 12u) * w + (w / 2u);
    const size_t uv_grn = (size_t)(h / 4u)  * w + (w / 2u);
    const size_t uv_blu = (size_t)((5u * h) / 12u) * w + (w / 2u);
    /* Red strip: Cr >> 128, Cb < 128. */
    assert(uvp[uv_red + 1u] > 180u && uvp[uv_red] < 120u);
    /* Green strip: Cb < 110, Cr < 110. */
    assert(uvp[uv_grn] < 110u && uvp[uv_grn + 1u] < 110u);
    /* Blue strip: Cb >> 128, Cr < 128. */
    assert(uvp[uv_blu] > 180u && uvp[uv_blu + 1u] < 125u);

    elden_rgb10_isp_destroy(&st);
    free(src); free(yp); free(uvp);
}

/* ==================== Test 4: CDAF Hill-Climb, End-to-End Blur & Auto-Retrigger ==================== */

static uint64_t synthetic_focus_curve(uint16_t dac, double peak_dac)
{
    double d = ((double)dac - peak_dac) / 95.0;
    return (uint64_t)(50000.0 + 2000000.0 * exp(-d * d));
}

static void render_blurred_checker_y(uint8_t *y_buf, uint32_t w, uint32_t h, double sigma)
{
    uint8_t *tmp = (uint8_t *)malloc((size_t)w * h);
    assert(tmp);
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            bool chk = (((x / 10u) ^ (y / 10u)) & 1u) != 0u;
            tmp[(size_t)y * w + x] = chk ? 230u : 25u;
        }
    }
    if (sigma < 0.25) {
        memcpy(y_buf, tmp, (size_t)w * h);
        free(tmp);
        return;
    }
    /* Separable Gaussian optical defocus PSF (strictly monotone MTF, no box-sinc sidelobes). */
    int rad = (int)ceil(sigma * 2.5);
    if (rad > 16) rad = 16;
    double kern[33];
    double ksum = 0.0;
    for (int d = -rad; d <= rad; ++d) {
        kern[d + rad] = exp(-0.5 * ((double)d / sigma) * ((double)d / sigma));
        ksum += kern[d + rad];
    }
    for (int i = 0; i <= 2 * rad; ++i) kern[i] /= ksum;

    double *horiz = (double *)malloc((size_t)w * h * sizeof(double));
    assert(horiz);
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            double acc = 0.0;
            for (int dx = -rad; dx <= rad; ++dx) {
                int xx = (int)x + dx;
                if (xx < 0) xx = 0;
                if (xx >= (int)w) xx = (int)w - 1;
                acc += kern[dx + rad] * (double)tmp[(size_t)y * w + (uint32_t)xx];
            }
            horiz[(size_t)y * w + x] = acc;
        }
    }
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            double acc = 0.0;
            for (int dy = -rad; dy <= rad; ++dy) {
                int yy = (int)y + dy;
                if (yy < 0) yy = 0;
                if (yy >= (int)h) yy = (int)h - 1;
                acc += kern[dy + rad] * horiz[(size_t)yy * w + x];
            }
            int v = (int)(acc + 0.5);
            if (v < 0) v = 0; else if (v > 255) v = 255;
            y_buf[(size_t)y * w + x] = (uint8_t)v;
        }
    }
    free(horiz);
    free(tmp);
}

static void test_cdaf_hill_climb_and_retrigger(void)
{
    /* 1. Analytical Gaussian peak sweep across full actuator range from hyperfocal 512. */
    const double peaks[5] = { 180.0, 310.0, 520.0, 700.0, 860.0 };
    for (unsigned pi = 0u; pi < 5u; ++pi) {
        EldenCdafState af;
        elden_cdaf_init(&af, 512u);
        elden_cdaf_trigger(&af);

        uint16_t dac = af.cur_dac;
        int iter = 0;
        while (af.phase != EldenCdafLocked && iter < 24) {
            uint64_t score = synthetic_focus_curve(dac, peaks[pi]);
            uint16_t next = dac;
            if (elden_cdaf_step(&af, score, 128u, &next)) {
                assert(next >= 64u && next <= 960u);
                dac = next;
            }
            iter++;
        }
        assert(af.phase == EldenCdafLocked);
        int err = (int)af.cur_dac - (int)peaks[pi];
        if (err < 0) err = -err;
        printf("  [CDAF] peak=%3.0f -> locked=%u (err=%d DAC, steps=%u)\n",
               peaks[pi], af.cur_dac, err, af.steps_taken);
        assert(err <= 4);
        assert(af.steps_taken <= 14u);
    }

    /* 2. End-to-end synthetic NV12 image defocus -> Tenengrad/Sobel ROI sharpness -> CDAF lock. */
    const uint32_t w = 320u, h = 240u;
    uint8_t *y_img = (uint8_t *)malloc((size_t)w * h);
    assert(y_img);

    EldenCdafState img_af;
    elden_cdaf_init(&img_af, 512u);
    elden_cdaf_trigger(&img_af);
    uint16_t cur = img_af.cur_dac;
    for (int iter = 0; iter < 24 && img_af.phase != EldenCdafLocked; ++iter) {
        int dist = (int)cur - 340;
        if (dist < 0) dist = -dist;
        double sigma = (double)dist / 50.0;
        render_blurred_checker_y(y_img, w, h, sigma);
        uint8_t roi_luma = 0u;
        uint64_t sharp = elden_isp_cdaf_roi_sharpness(y_img, w, w, h, &roi_luma);
        assert(roi_luma > 100u && roi_luma < 160u);
        uint16_t next = cur;
        if (elden_cdaf_step(&img_af, sharp, roi_luma, &next)) cur = next;
    }
    printf("  [CDAF-IMG] synthetic Gaussian blur target=340 -> locked=%u (steps=%u)\n",
           img_af.cur_dac, img_af.steps_taken);
    assert(img_af.phase == EldenCdafLocked);
    assert(abs((int)img_af.cur_dac - 340) <= 8);

    /* 3. Auto-retrigger verification: >18% sharpness or luma delta for 6 consecutive frames. */
    const uint64_t lock_s = img_af.locked_sharpness;
    const uint8_t lock_y = img_af.locked_luma;
    uint16_t next_dac = img_af.cur_dac;

    /* 5 consecutive frames with 25% sharpness drop -> must NOT trigger yet. */
    for (int f = 0; f < 5; ++f) {
        assert(!elden_cdaf_step(&img_af, (lock_s * 75ULL) / 100ULL, lock_y, &next_dac));
        assert(img_af.phase == EldenCdafLocked);
    }
    /* Single normal frame resets streak cleanly. */
    assert(!elden_cdaf_step(&img_af, lock_s, lock_y, &next_dac));
    assert(img_af.change_streak == 0u);

    /* 5 frames with >18% luma jump -> still locked; 6th frame retriggers! */
    const uint8_t shifted_y = (uint8_t)(lock_y + 35u);
    for (int f = 0; f < 5; ++f) {
        assert(!elden_cdaf_step(&img_af, lock_s, shifted_y, &next_dac));
        assert(img_af.phase == EldenCdafLocked);
    }
    assert(elden_cdaf_step(&img_af, lock_s, shifted_y, &next_dac));
    assert(img_af.phase == EldenCdafProbeDir);
    assert(next_dac != cur);

    free(y_img);
}

/* ==================== Test 5: EldenCamIsp.h (/cam/snap header) Compatibility ==================== */

static void test_header_isp_compat(void)
{
    const uint32_t w = 64u, h = 48u;
    EldenCamFrameHdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = ELDEN_CAM_FRAME_MAGIC;
    hdr.version = ELDEN_CAM_FRAME_VERSION;
    hdr.sensor_id = ELDEN_CAM_SENSOR_REAR;
    hdr.width = w;
    hdr.height = h;
    hdr.black_level = 64u;

    uint32_t *pix = (uint32_t *)malloc((size_t)w * h * sizeof(uint32_t));
    uint8_t *rgba = (uint8_t *)malloc((size_t)w * h * 4u);
    uint8_t *yp = (uint8_t *)malloc((size_t)w * h);
    uint8_t *uvp = (uint8_t *)malloc((size_t)w * (h >> 1));
    assert(pix && rgba && yp && uvp);

    for (uint32_t i = 0u; i < w * h; ++i) pix[i] = pack_rgb10(340u, 320u, 220u);

    const uint32_t rots[4] = { 0u, 90u, 180u, 270u };
    for (unsigned ri = 0u; ri < 4u; ++ri) {
        uint32_t ow = 0u, oh = 0u;
        eldenCamIspToRgba8(&hdr, pix, rots[ri], rgba, &ow, &oh);
        if (rots[ri] == 90u || rots[ri] == 270u) assert(ow == h && oh == w);
        else assert(ow == w && oh == h);
        assert(rgba[3] == 255u);
        assert(abs((int)rgba[0] - (int)rgba[1]) <= 6);
        assert(abs((int)rgba[2] - (int)rgba[1]) <= 6);
    }

    eldenCamIspToNv12(&hdr, pix, yp, w, uvp, w);
    const size_t c_uv = (size_t)(h / 4u) * w + (w / 2u);
    assert(abs((int)uvp[c_uv] - 128) <= 4);
    assert(abs((int)uvp[c_uv + 1u] - 128) <= 4);

    free(pix); free(rgba); free(yp); free(uvp);
}

/* ==================== Test 6: Digital Zoom & Still RGBA NEON/Scalar Parity ==================== */

static void test_zoom_and_still_rgba_neon_parity(void)
{
    const uint32_t sw = 320u, sh = 240u;
    const uint32_t dw = 320u, dh = 180u; /* 16:9 from 4:3 */
    const size_t rgba_stride = (size_t)dw * 4u + 64u;
    uint32_t *src = (uint32_t *)malloc((size_t)sw * sh * sizeof(uint32_t));
    uint8_t *rn = (uint8_t *)calloc(rgba_stride * dh, 1u);
    uint8_t *rs = (uint8_t *)calloc(rgba_stride * dh, 1u);
    assert(src && rn && rs);

    /* Bright central box inside [120..200, 90..150], darker gradient surround. */
    for (uint32_t y = 0u; y < sh; ++y) {
        for (uint32_t x = 0u; x < sw; ++x) {
            bool center = (x >= 120u && x < 200u && y >= 90u && y < 150u);
            uint32_t r = center ? 640u : (130u + (x & 63u));
            uint32_t g = center ? 600u : (140u + (y & 63u));
            uint32_t b = center ? 520u : (120u + ((x + y) & 63u));
            src[(size_t)y * sw + x] = pack_rgb10(r, g, b);
        }
    }

    EldenRgb10IspState st_n, st_s;
    elden_rgb10_isp_init(&st_n, ELDEN_CAM_SENSOR_REAR);
    elden_rgb10_isp_init(&st_s, ELDEN_CAM_SENSOR_REAR);

    /* Verify zoom clamping (NaN, <1.0, >5.0). */
    elden_rgb10_isp_set_zoom(&st_n, 0.25);
    assert(st_n.zoom_factor == 1.0);
    elden_rgb10_isp_set_zoom(&st_n, NAN);
    assert(st_n.zoom_factor == 1.0);
    elden_rgb10_isp_set_zoom(&st_n, 9.5);
    assert(st_n.zoom_factor == 5.0);

    /* 1.0x baseline crop for 320x240 -> 320x180: crop_w=320, crop_h=180. */
    elden_rgb10_isp_set_zoom(&st_n, 1.0);
    elden_rgb10_isp_set_zoom(&st_s, 1.0);
    assert(elden_rgb10_isp_to_rgba_neon(&st_n, src, sw, sh, 64u, false, rn, rgba_stride, dw, dh) == 0);
    assert(st_n.crop_w == 320u && st_n.crop_h == 180u && st_n.crop_x == 0u && st_n.crop_y == 30u);

    /* Preserve already-converged AWB across still capture; test 2.0x zoom + flip180 NEON vs scalar. */
    st_n.awb_initialized = true;
    st_n.awb_r = 1.12;
    st_n.awb_b = 1.38;
    st_n.digital_trim = 1.04;
    st_s.awb_initialized = true;
    st_s.awb_r = 1.12;
    st_s.awb_b = 1.38;
    st_s.digital_trim = 1.04;

    elden_rgb10_isp_set_zoom(&st_n, 2.0);
    elden_rgb10_isp_set_zoom(&st_s, 2.0);
    assert(elden_rgb10_isp_to_rgba_neon(&st_n, src, sw, sh, 64u, true, rn, rgba_stride, dw, dh) == 0);
    assert(elden_rgb10_isp_to_rgba_scalar(&st_s, src, sw, sh, 64u, true, rs, rgba_stride, dw, dh) == 0);

    /* 2.0x zoom inside 320x180 -> 160x90 centered at (80, 75). */
    assert(st_n.crop_w == 160u && st_n.crop_h == 90u && st_n.crop_x == 80u && st_n.crop_y == 75u);
    /* Converged AWB gains must remain untouched when awb_initialized was already true. */
    assert(fabs(st_n.awb_r - 1.12) < 1e-9 && fabs(st_n.awb_b - 1.38) < 1e-9);

    uint32_t max_diff = 0u;
    for (uint32_t y = 0u; y < dh; ++y) {
        for (uint32_t x = 0u; x < dw; ++x) {
            const uint8_t *pn = rn + (size_t)y * rgba_stride + (size_t)x * 4u;
            const uint8_t *ps = rs + (size_t)y * rgba_stride + (size_t)x * 4u;
            assert(pn[3] == 255u && ps[3] == 255u);
            for (int c = 0; c < 3; ++c) {
                int d = (int)pn[c] - (int)ps[c];
                if (d < 0) d = -d;
                if ((uint32_t)d > max_diff) max_diff = (uint32_t)d;
            }
        }
    }
    assert(max_diff <= 1u);

    /* At 2x zoom, center box [120..200, 90..150] maps to output [80..240, 30..150]:
     * pixel (100, 90) is bright inside the magnified box, while (10, 10) is darker surround. */
    const uint8_t *p_in  = rn + (size_t)90u * rgba_stride + (size_t)100u * 4u;
    const uint8_t *p_out = rn + (size_t)10u * rgba_stride + (size_t)10u * 4u;
    assert(p_in[1] > 180u && p_out[1] < 140u);

    elden_rgb10_isp_destroy(&st_n);
    elden_rgb10_isp_destroy(&st_s);
    free(src); free(rn); free(rs);
}

#ifdef ELDEN_BENCH
static void bench_full_hd_neon_isp(void)
{
    const uint32_t sw = 2040u, sh = 1536u, dw = 1920u, dh = 1080u;
    uint32_t *src = (uint32_t *)malloc((size_t)sw * sh * sizeof(uint32_t));
    uint8_t *yp = (uint8_t *)malloc((size_t)dw * dh);
    uint8_t *uvp = (uint8_t *)malloc((size_t)dw * (dh >> 1));
    assert(src && yp && uvp);
    for (uint32_t i = 0u; i < sw * sh; ++i) src[i] = pack_rgb10(320u + (i & 127u), 300u, 240u);

    EldenRgb10IspState st;
    elden_rgb10_isp_init(&st, ELDEN_CAM_SENSOR_REAR);
    EldenRgb10FrameMetrics m;
    /* Warm-up */
    assert(elden_rgb10_isp_to_nv12_neon(&st, src, sw, sh, 64u, false, yp, dw, uvp, dw, dw, dh, true, &m) == 0);

    const int runs = 20;
    uint64_t t0 = now_ns();
    for (int r = 0; r < runs; ++r) {
        assert(elden_rgb10_isp_to_nv12_neon(&st, src, sw, sh, 64u, false, yp, dw, uvp, dw, dw, dh, true, &m) == 0);
    }
    uint64_t t1 = now_ns();
    double ms_neon = (double)(t1 - t0) / ((double)runs * 1e6);

    uint64_t t2 = now_ns();
    uint8_t rl = 0u;
    uint64_t sh_val = 0ULL;
    for (int r = 0; r < runs; ++r) {
        sh_val += elden_isp_cdaf_roi_sharpness(yp, dw, dw, dh, &rl);
    }
    uint64_t t3 = now_ns();
    double ms_cdaf = (double)(t3 - t2) / ((double)runs * 1e6);
    printf("[BENCH] 2040x1536 -> 1920x1080 NEON ISP + CDAF: %.2f ms/frame (CDAF ROI alone: %.2f ms, sharp=%llu)\n",
           ms_neon, ms_cdaf, (unsigned long long)(sh_val / (uint64_t)runs));

    elden_rgb10_isp_destroy(&st);
    free(src); free(yp); free(uvp);
}
#endif

int main(void)
{
    RUN_TEST(test_neon_vs_scalar_all_presets_and_flip);
    RUN_TEST(test_temporal_iir_awb_and_outlier_rejection);
    RUN_TEST(test_radial_lsc_ccm_srgb_and_bt709);
    RUN_TEST(test_cdaf_hill_climb_and_retrigger);
    RUN_TEST(test_header_isp_compat);
    RUN_TEST(test_zoom_and_still_rgba_neon_parity);
#ifdef ELDEN_BENCH
    bench_full_hd_neon_isp();
#else
    (void)now_ns;
#endif
    printf("ALL %d PHASE C2 NEON ISP + CDAF HOST TESTS PASSED\n", g_passed);
    return 0;
}

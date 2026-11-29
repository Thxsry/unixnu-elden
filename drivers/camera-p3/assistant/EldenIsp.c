/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Fast ARM64 NEON + Scalar Reference Userspace ISP for TB322FC Dual Camera Phase 3:
 *   MIPI RAW10 unpack -> Black-Level Subtraction -> Malvar-He-Cutler 5x5 Debayer
 *   -> Grey-World AWB -> sRGB Gamma 2.2 LUT -> 0/90/180/270 CW Rotation -> NV12 (420f)
 *   + Closed-Loop Auto-Exposure (AE) controller. */

#include "EldenIsp.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define ELDEN_ISP_HAS_NEON 1
#else
#define ELDEN_ISP_HAS_NEON 0
#endif

/* ==================== Precomputed sRGB OETF LUT (10-bit linear -> 8-bit sRGB) ==================== */

static uint8_t g_srgb_lut[1024];
static int g_srgb_lut_ready = 0;

static void ensure_srgb_lut(void)
{
    if (__atomic_load_n(&g_srgb_lut_ready, __ATOMIC_ACQUIRE)) return;
    for (uint32_t i = 0u; i < 1024u; ++i) {
        const double x = (double)i / 1023.0;
        double y;
        if (x <= 0.0031308) {
            y = 12.92 * x;
        } else {
            y = 1.055 * pow(x, 1.0 / 2.4) - 0.055;
        }
        int v = (int)(y * 255.0 + 0.5);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        g_srgb_lut[i] = (uint8_t)v;
    }
    __atomic_store_n(&g_srgb_lut_ready, 1, __ATOMIC_RELEASE);
}

uint8_t elden_isp_srgb_lut_lookup(uint16_t linear10)
{
    ensure_srgb_lut();
    return g_srgb_lut[(linear10 > 1023u) ? 1023u : linear10];
}

int elden_isp_output_dims(uint32_t in_w, uint32_t in_h, uint16_t rotation_deg,
                          uint32_t *out_w, uint32_t *out_h)
{
    if (in_w < 8u || in_h < 8u || (in_w & 1u) || (in_h & 1u) || !out_w || !out_h) return -22;
    if (rotation_deg == 0u || rotation_deg == 180u) {
        *out_w = in_w;
        *out_h = in_h;
        return 0;
    }
    if (rotation_deg == 90u || rotation_deg == 270u) {
        *out_w = in_h;
        *out_h = in_w;
        return 0;
    }
    return -22;
}

int elden_isp_pack_raw10_line(const uint16_t *in_px, uint8_t *out_mipi, uint32_t width)
{
    if (!in_px || !out_mipi || width == 0u || (width & 3u)) return -22;
    for (uint32_t x = 0u, o = 0u; x < width; x += 4u, o += 5u) {
        const uint16_t p0 = in_px[x + 0u] & 0x3ffu;
        const uint16_t p1 = in_px[x + 1u] & 0x3ffu;
        const uint16_t p2 = in_px[x + 2u] & 0x3ffu;
        const uint16_t p3 = in_px[x + 3u] & 0x3ffu;
        out_mipi[o + 0u] = (uint8_t)(p0 >> 2);
        out_mipi[o + 1u] = (uint8_t)(p1 >> 2);
        out_mipi[o + 2u] = (uint8_t)(p2 >> 2);
        out_mipi[o + 3u] = (uint8_t)(p3 >> 2);
        out_mipi[o + 4u] = (uint8_t)((p0 & 3u) | ((p1 & 3u) << 2) |
                                     ((p2 & 3u) << 4) | ((p3 & 3u) << 6));
    }
    return 0;
}

/* ==================== Stage 1: MIPI RAW10 Unpack + Black-Level Subtraction ==================== */

static inline uint32_t blc_scale_q12(uint16_t black)
{
    const uint32_t eff_black = (black >= 1022u) ? 0u : black;
    const uint32_t span = 1023u - eff_black;
    return (1023u * 4096u + span / 2u) / span;
}

int elden_isp_unpack_blc_line_scalar(const uint8_t *in_mipi, uint16_t *out_lin10,
                                     uint32_t width, uint16_t black_level_10b)
{
    if (!in_mipi || !out_lin10 || width == 0u || (width & 3u)) return -22;
    const uint16_t bl = (black_level_10b >= 1022u) ? 0u : black_level_10b;
    const uint32_t scale = blc_scale_q12(bl);

    for (uint32_t x = 0u, i = 0u; x < width; x += 4u, i += 5u) {
        const uint8_t lsb = in_mipi[i + 4u];
        uint16_t p[4] = {
            (uint16_t)(((uint16_t)in_mipi[i + 0u] << 2) | ((lsb >> 0) & 3u)),
            (uint16_t)(((uint16_t)in_mipi[i + 1u] << 2) | ((lsb >> 2) & 3u)),
            (uint16_t)(((uint16_t)in_mipi[i + 2u] << 2) | ((lsb >> 4) & 3u)),
            (uint16_t)(((uint16_t)in_mipi[i + 3u] << 2) | ((lsb >> 6) & 3u)),
        };
        for (int k = 0; k < 4; ++k) {
            uint32_t v = (p[k] > bl) ? (uint32_t)(p[k] - bl) : 0u;
            v = (v * scale + 2048u) >> 12;
            if (v > 1023u) v = 1023u;
            out_lin10[x + (uint32_t)k] = (uint16_t)v;
        }
    }
    return 0;
}

int elden_isp_unpack_blc_line_neon(const uint8_t *in_mipi, uint16_t *out_lin10,
                                   uint32_t width, uint16_t black_level_10b)
{
#if ELDEN_ISP_HAS_NEON
    if (!in_mipi || !out_lin10 || width == 0u || (width & 3u)) return -22;
    const uint16_t bl = (black_level_10b >= 1022u) ? 0u : black_level_10b;
    const uint32_t scale = blc_scale_q12(bl);

    const uint16x8_t v_bl = vdupq_n_u16(bl);
    const uint32x4_t v_scale = vdupq_n_u32(scale);
    const uint32x4_t v_round = vdupq_n_u32(2048u);
    const uint16x8_t v_max10 = vdupq_n_u16(1023u);

    uint32_t x = 0u, i = 0u;
    /* Process 8 pixels (10 bytes) per NEON iteration. */
    for (; x + 8u <= width; x += 8u, i += 10u) {
        const uint8_t l0 = in_mipi[i + 4u];
        const uint8_t l1 = in_mipi[i + 9u];
        const uint16_t tmp[8] = {
            (uint16_t)(((uint16_t)in_mipi[i + 0u] << 2) | ((l0 >> 0) & 3u)),
            (uint16_t)(((uint16_t)in_mipi[i + 1u] << 2) | ((l0 >> 2) & 3u)),
            (uint16_t)(((uint16_t)in_mipi[i + 2u] << 2) | ((l0 >> 4) & 3u)),
            (uint16_t)(((uint16_t)in_mipi[i + 3u] << 2) | ((l0 >> 6) & 3u)),
            (uint16_t)(((uint16_t)in_mipi[i + 5u] << 2) | ((l1 >> 0) & 3u)),
            (uint16_t)(((uint16_t)in_mipi[i + 6u] << 2) | ((l1 >> 2) & 3u)),
            (uint16_t)(((uint16_t)in_mipi[i + 7u] << 2) | ((l1 >> 4) & 3u)),
            (uint16_t)(((uint16_t)in_mipi[i + 8u] << 2) | ((l1 >> 6) & 3u)),
        };
        uint16x8_t vraw = vld1q_u16(tmp);
        uint16x8_t vsub = vqsubq_u16(vraw, v_bl);
        uint32x4_t lo = vshrq_n_u32(vaddq_u32(vmulq_u32(vmovl_u16(vget_low_u16(vsub)), v_scale), v_round), 12);
        uint32x4_t hi = vshrq_n_u32(vaddq_u32(vmulq_u32(vmovl_u16(vget_high_u16(vsub)), v_scale), v_round), 12);
        uint16x8_t vout = vminq_u16(vcombine_u16(vmovn_u32(lo), vmovn_u32(hi)), v_max10);
        vst1q_u16(out_lin10 + x, vout);
    }
    if (x < width) {
        return elden_isp_unpack_blc_line_scalar(in_mipi + i, out_lin10 + x, width - x, black_level_10b);
    }
    return 0;
#else
    return elden_isp_unpack_blc_line_scalar(in_mipi, out_lin10, width, black_level_10b);
#endif
}

/* ==================== Stage 2: Malvar-He-Cutler 5x5 Debayer ==================== */

/* CFA color at (x, y): 0=R, 1=Gr (G on R-row), 2=Gb (G on B-row), 3=B. */
static inline int bayer_phase(enum EldenIspBayer bayer, uint32_t x, uint32_t y)
{
    const uint32_t rx = x & 1u;
    const uint32_t ry = y & 1u;
    switch (bayer) {
        case EldenIspBayerGRBG: return ry ? (rx ? 2 : 3) : (rx ? 0 : 1);
        case EldenIspBayerRGGB: return ry ? (rx ? 3 : 2) : (rx ? 1 : 0);
        case EldenIspBayerGBRG: return ry ? (rx ? 1 : 0) : (rx ? 3 : 2);
        case EldenIspBayerBGGR: return ry ? (rx ? 0 : 1) : (rx ? 2 : 3);
        default: return 0;
    }
}

static inline int clamp10(int v)
{
    return (v < 0) ? 0 : ((v > 1023) ? 1023 : v);
}

static inline int clamp8(int v)
{
    return (v < 0) ? 0 : ((v > 255) ? 255 : v);
}

static inline void mhc_5x5_pixel(const uint16_t *r0, const uint16_t *r1, const uint16_t *r2,
                                 const uint16_t *r3, const uint16_t *r4,
                                 uint32_t p, int phase,
                                 uint16_t *out_r, uint16_t *out_g, uint16_t *out_b)
{
    /* p is padded column index (>= 2). */
    const int c  = (int)r2[p];
    const int n  = (int)r1[p];
    const int s  = (int)r3[p];
    const int w  = (int)r2[p - 1u];
    const int e  = (int)r2[p + 1u];
    const int n2 = (int)r0[p];
    const int s2 = (int)r4[p];
    const int w2 = (int)r2[p - 2u];
    const int e2 = (int)r2[p + 2u];
    const int nw = (int)r1[p - 1u];
    const int ne = (int)r1[p + 1u];
    const int sw = (int)r3[p - 1u];
    const int se = (int)r3[p + 1u];

    int r, g, b;
    if (phase == 0) {
        /* R site: G via Kernel 1 (/8), B via Kernel 4 (/16). */
        r = c;
        g = (4 * c + 2 * (n + s + w + e) - (n2 + s2 + w2 + e2) + 4) >> 3;
        b = (12 * c + 4 * (nw + ne + sw + se) - 3 * (n2 + s2 + w2 + e2) + 8) >> 4;
    } else if (phase == 3) {
        /* B site: G via Kernel 1 (/8), R via Kernel 4 (/16). */
        b = c;
        g = (4 * c + 2 * (n + s + w + e) - (n2 + s2 + w2 + e2) + 4) >> 3;
        r = (12 * c + 4 * (nw + ne + sw + se) - 3 * (n2 + s2 + w2 + e2) + 8) >> 4;
    } else if (phase == 1) {
        /* Gr site (G on R-row): R horizontal (Kernel 2 /16), B vertical (Kernel 3 /16). */
        g = c;
        r = (10 * c + 8 * (w + e) + (n2 + s2) - 2 * (nw + ne + sw + se + w2 + e2) + 8) >> 4;
        b = (10 * c + 8 * (n + s) + (w2 + e2) - 2 * (nw + ne + sw + se + n2 + s2) + 8) >> 4;
    } else {
        /* Gb site (G on B-row): B horizontal (Kernel 2 /16), R vertical (Kernel 3 /16). */
        g = c;
        b = (10 * c + 8 * (w + e) + (n2 + s2) - 2 * (nw + ne + sw + se + w2 + e2) + 8) >> 4;
        r = (10 * c + 8 * (n + s) + (w2 + e2) - 2 * (nw + ne + sw + se + n2 + s2) + 8) >> 4;
    }

    *out_r = (uint16_t)clamp10(r);
    *out_g = (uint16_t)clamp10(g);
    *out_b = (uint16_t)clamp10(b);
}

#if ELDEN_ISP_HAS_NEON
/* Vectorized Malvar-He-Cutler row debayer for 8 consecutive pixels at a time (2-pixel alternating phases). */
static void mhc_5x5_row_neon(const uint16_t *r0, const uint16_t *r1, const uint16_t *r2,
                             const uint16_t *r3, const uint16_t *r4,
                             uint32_t width, int phase_even, int phase_odd,
                             uint16_t *out_r, uint16_t *out_g, uint16_t *out_b)
{
    const int16x8_t v_zero = vdupq_n_s16(0);
    const int16x8_t v_1023 = vdupq_n_s16(1023);
    const int16x8_t v_4    = vdupq_n_s16(4);
    const int16x8_t v_8    = vdupq_n_s16(8);
    /* Alternating selection mask: lanes 0,2,4,6 = 0xffff (even x), lanes 1,3,5,7 = 0x0000 (odd x). */
    const uint16_t even_mask_arr[8] = { 0xffffu, 0u, 0xffffu, 0u, 0xffffu, 0u, 0xffffu, 0u };
    const uint16x8_t v_even_mask = vld1q_u16(even_mask_arr);

    /* Determine whether this row is an R-row (phases {0,1}) or B-row (phases {2,3}). */
    const bool is_r_row = (phase_even == 0 || phase_even == 1);
    const bool even_is_rb = (phase_even == 0 || phase_even == 3);

    uint32_t x = 0u;
    for (; x + 8u <= width; x += 8u) {
        const uint32_t p = x + 2u;
        const int16x8_t c  = vreinterpretq_s16_u16(vld1q_u16(r2 + p));
        const int16x8_t n  = vreinterpretq_s16_u16(vld1q_u16(r1 + p));
        const int16x8_t s  = vreinterpretq_s16_u16(vld1q_u16(r3 + p));
        const int16x8_t w  = vreinterpretq_s16_u16(vld1q_u16(r2 + p - 1u));
        const int16x8_t e  = vreinterpretq_s16_u16(vld1q_u16(r2 + p + 1u));
        const int16x8_t n2 = vreinterpretq_s16_u16(vld1q_u16(r0 + p));
        const int16x8_t s2 = vreinterpretq_s16_u16(vld1q_u16(r4 + p));
        const int16x8_t w2 = vreinterpretq_s16_u16(vld1q_u16(r2 + p - 2u));
        const int16x8_t e2 = vreinterpretq_s16_u16(vld1q_u16(r2 + p + 2u));
        const int16x8_t nw = vreinterpretq_s16_u16(vld1q_u16(r1 + p - 1u));
        const int16x8_t ne = vreinterpretq_s16_u16(vld1q_u16(r1 + p + 1u));
        const int16x8_t sw = vreinterpretq_s16_u16(vld1q_u16(r3 + p - 1u));
        const int16x8_t se = vreinterpretq_s16_u16(vld1q_u16(r3 + p + 1u));

        const int16x8_t sum_ns   = vaddq_s16(n, s);
        const int16x8_t sum_we   = vaddq_s16(w, e);
        const int16x8_t sum_n2s2 = vaddq_s16(n2, s2);
        const int16x8_t sum_w2e2 = vaddq_s16(w2, e2);
        const int16x8_t sum_c2   = vaddq_s16(sum_n2s2, sum_w2e2);
        const int16x8_t sum_diag = vaddq_s16(vaddq_s16(nw, ne), vaddq_s16(sw, se));

        /* Kernel 1: G at R/B = (4*c + 2*(ns+we) - c2 + 4) >> 3 */
        int16x8_t k1 = vshrq_n_s16(
            vaddq_s16(vsubq_s16(vaddq_s16(vshlq_n_s16(c, 2),
                                          vshlq_n_s16(vaddq_s16(sum_ns, sum_we), 1)),
                                sum_c2),
                      v_4), 3);
        k1 = vminq_s16(vmaxq_s16(k1, v_zero), v_1023);

        /* Kernel 4: opposite R/B at B/R = (12*c + 4*diag - 3*c2 + 8) >> 4 */
        int16x8_t c12 = vaddq_s16(vshlq_n_s16(c, 3), vshlq_n_s16(c, 2));
        int16x8_t c2_3 = vaddq_s16(vshlq_n_s16(sum_c2, 1), sum_c2);
        int16x8_t k4 = vshrq_n_s16(
            vaddq_s16(vsubq_s16(vaddq_s16(c12, vshlq_n_s16(sum_diag, 2)), c2_3), v_8), 4);
        k4 = vminq_s16(vmaxq_s16(k4, v_zero), v_1023);

        /* Kernel 2 (horizontal at G): (10*c + 8*we + n2s2 - 2*(diag + w2e2) + 8) >> 4 */
        int16x8_t c10 = vaddq_s16(vshlq_n_s16(c, 3), vshlq_n_s16(c, 1));
        int16x8_t k2 = vshrq_n_s16(
            vaddq_s16(vsubq_s16(vaddq_s16(vaddq_s16(c10, vshlq_n_s16(sum_we, 3)), sum_n2s2),
                                vshlq_n_s16(vaddq_s16(sum_diag, sum_w2e2), 1)),
                      v_8), 4);
        k2 = vminq_s16(vmaxq_s16(k2, v_zero), v_1023);

        /* Kernel 3 (vertical at G): (10*c + 8*ns + w2e2 - 2*(diag + n2s2) + 8) >> 4 */
        int16x8_t k3 = vshrq_n_s16(
            vaddq_s16(vsubq_s16(vaddq_s16(vaddq_s16(c10, vshlq_n_s16(sum_ns, 3)), sum_w2e2),
                                vshlq_n_s16(vaddq_s16(sum_diag, sum_n2s2), 1)),
                      v_8), 4);
        k3 = vminq_s16(vmaxq_s16(k3, v_zero), v_1023);

        /* Select per-lane (even vs odd) R, G, B. */
        const uint16x8_t rb_mask = even_is_rb ? v_even_mask : vmvnq_u16(v_even_mask);
        int16x8_t vr, vg, vb;
        vg = vbslq_s16(rb_mask, k1, c);
        if (is_r_row) {
            vr = vbslq_s16(rb_mask, c, k2);
            vb = vbslq_s16(rb_mask, k4, k3);
        } else {
            vb = vbslq_s16(rb_mask, c, k2);
            vr = vbslq_s16(rb_mask, k4, k3);
        }

        vst1q_u16(out_r + x, vreinterpretq_u16_s16(vr));
        vst1q_u16(out_g + x, vreinterpretq_u16_s16(vg));
        vst1q_u16(out_b + x, vreinterpretq_u16_s16(vb));
    }

    for (; x < width; ++x) {
        const int ph = (x & 1u) ? phase_odd : phase_even;
        mhc_5x5_pixel(r0, r1, r2, r3, r4, x + 2u, ph, out_r + x, out_g + x, out_b + x);
    }
}
#endif

/* ==================== Stage 3..5: AWB + Gamma + Rotation + NV12 ==================== */

static inline void rgb8_to_ycbcr_full(int r, int g, int b, enum EldenIspMatrix mat,
                                      uint8_t *y_out, int *cb_out, int *cr_out)
{
    int y, cb, cr;
    if (mat == EldenIspMatrixBt601Full) {
        y  = ( 77 * r + 150 * g +  29 * b + 128) >> 8;
        cb = ((-43 * r -  85 * g + 128 * b + 128) >> 8) + 128;
        cr = ((128 * r - 107 * g -  21 * b + 128) >> 8) + 128;
    } else {
        /* BT.709 Full-Range (iPadOS 420f standard). */
        y  = ( 54 * r + 183 * g +  19 * b + 128) >> 8;
        cb = ((-29 * r -  99 * g + 128 * b + 128) >> 8) + 128;
        cr = ((128 * r - 116 * g -  12 * b + 128) >> 8) + 128;
    }
    *y_out = (uint8_t)clamp8(y);
    *cb_out = clamp8(cb);
    *cr_out = clamp8(cr);
}

static inline void map_rotated_coord(uint32_t sx, uint32_t sy, uint32_t w, uint32_t h,
                                     uint16_t rot, uint32_t *dx, uint32_t *dy)
{
    switch (rot) {
        case 90u:
            *dx = (h - 1u) - sy;
            *dy = sx;
            break;
        case 180u:
            *dx = (w - 1u) - sx;
            *dy = (h - 1u) - sy;
            break;
        case 270u:
            *dx = sy;
            *dy = (w - 1u) - sx;
            break;
        default:
            *dx = sx;
            *dy = sy;
            break;
    }
}

static void fill_padded_row(const uint8_t *raw10, uint32_t width, uint32_t height,
                            uint32_t raw_stride, int row_y, uint16_t black,
                            bool use_neon, uint16_t *padded_dst)
{
    /* Mirror out-of-bounds rows by 2 to preserve Bayer parity! */
    int sy = row_y;
    if (sy < 0) sy = -sy;
    if (sy >= (int)height) sy = 2 * (int)height - 2 - sy;
    if (sy < 0) sy = 0;
    if (sy >= (int)height) sy = (int)height - 1;

    const uint8_t *src = raw10 + (size_t)sy * (size_t)raw_stride;
    if (use_neon) {
        (void)elden_isp_unpack_blc_line_neon(src, padded_dst + 2u, width, black);
    } else {
        (void)elden_isp_unpack_blc_line_scalar(src, padded_dst + 2u, width, black);
    }
    /* Mirror 2-pixel left/right halo preserving Bayer parity (offset by 2). */
    padded_dst[0] = padded_dst[4];
    padded_dst[1] = padded_dst[3];
    padded_dst[width + 2u] = padded_dst[width];
    padded_dst[width + 3u] = padded_dst[width - 1u];
}

static int process_frame_impl(const EldenIspConfig *cfg,
                              const uint8_t *raw10,
                              uint8_t *nv12_y, uint32_t y_stride,
                              uint8_t *nv12_uv, uint32_t uv_stride,
                              bool use_neon,
                              EldenIspStats *stats_out)
{
    if (!cfg || !raw10 || !nv12_y || !nv12_uv) return -22;
    uint32_t out_w = 0u, out_h = 0u;
    if (elden_isp_output_dims(cfg->width, cfg->height, cfg->rotation_deg, &out_w, &out_h) != 0) {
        return -22;
    }
    if ((cfg->width & 3u) != 0u || cfg->raw_stride < (cfg->width * 5u) / 4u) return -22;
    if (y_stride < out_w || uv_stride < out_w) return -22;

    ensure_srgb_lut();

    const uint32_t w = cfg->width;
    const uint32_t h = cfg->height;
    const uint32_t pad_w = w + 4u;
    const uint32_t gain_r = cfg->awb_gain_r_q8 ? cfg->awb_gain_r_q8 : ELDEN_ISP_AWB_UNITY_Q8;
    const uint32_t gain_g = cfg->awb_gain_g_q8 ? cfg->awb_gain_g_q8 : ELDEN_ISP_AWB_UNITY_Q8;
    const uint32_t gain_b = cfg->awb_gain_b_q8 ? cfg->awb_gain_b_q8 : ELDEN_ISP_AWB_UNITY_Q8;

    /* 5-row sliding window of unpacked BLC pixels + 2 debayered RGB rows (for 2x2 UV averaging). */
    uint16_t *ring_rows = (uint16_t *)malloc(5u * (size_t)pad_w * sizeof(uint16_t));
    uint16_t *rgb_buf   = (uint16_t *)malloc(6u * (size_t)w * sizeof(uint16_t));
    if (!ring_rows || !rgb_buf) {
        free(ring_rows);
        free(rgb_buf);
        return -12;
    }

    uint16_t *row_r[2] = { rgb_buf + 0u * w, rgb_buf + 3u * w };
    uint16_t *row_g[2] = { rgb_buf + 1u * w, rgb_buf + 4u * w };
    uint16_t *row_b[2] = { rgb_buf + 2u * w, rgb_buf + 5u * w };

    EldenIspStats stats;
    memset(&stats, 0, sizeof(stats));

    /* Prime sliding window for y = -2, -1, 0, 1, 2. */
    for (int r = -2; r <= 2; ++r) {
        const uint32_t slot = (uint32_t)((r + 5) % 5);
        fill_padded_row(raw10, w, h, cfg->raw_stride, r, cfg->black_level_10b,
                        use_neon, ring_rows + (size_t)slot * pad_w);
    }

    for (uint32_t y = 0u; y < h; y += 2u) {
        /* Debayer a pair of consecutive rows (y and y+1) so 2x2 chroma averages cleanly in both
         * native and rotated (0/90/180/270) coordinates! */
        for (uint32_t dy = 0u; dy < 2u; ++dy) {
            const uint32_t cur_y = y + dy;
            if (cur_y > 0u) {
                /* Load cur_y + 2 into the evicted slot. */
                const uint32_t load_slot = (cur_y + 2u) % 5u;
                fill_padded_row(raw10, w, h, cfg->raw_stride, (int)cur_y + 2,
                                cfg->black_level_10b, use_neon,
                                ring_rows + (size_t)load_slot * pad_w);
            }
            const uint16_t *r0 = ring_rows + (size_t)((cur_y + 3u) % 5u) * pad_w;
            const uint16_t *r1 = ring_rows + (size_t)((cur_y + 4u) % 5u) * pad_w;
            const uint16_t *r2 = ring_rows + (size_t)((cur_y + 0u) % 5u) * pad_w;
            const uint16_t *r3 = ring_rows + (size_t)((cur_y + 1u) % 5u) * pad_w;
            const uint16_t *r4 = ring_rows + (size_t)((cur_y + 2u) % 5u) * pad_w;

            const int ph0 = bayer_phase(cfg->bayer, 0u, cur_y);
            const int ph1 = bayer_phase(cfg->bayer, 1u, cur_y);
#if ELDEN_ISP_HAS_NEON
            if (use_neon) {
                mhc_5x5_row_neon(r0, r1, r2, r3, r4, w, ph0, ph1, row_r[dy], row_g[dy], row_b[dy]);
            } else
#endif
            {
                for (uint32_t x = 0u; x < w; ++x) {
                    const int ph = (x & 1u) ? ph1 : ph0;
                    mhc_5x5_pixel(r0, r1, r2, r3, r4, x + 2u, ph,
                                  row_r[dy] + x, row_g[dy] + x, row_b[dy] + x);
                }
            }
        }

        /* Process 2x2 quads: accumulate linear AWB stats, apply AWB + sRGB LUT, rotate, emit Y + UV. */
        for (uint32_t x = 0u; x < w; x += 2u) {
            int cb_sum = 0;
            int cr_sum = 0;
            uint32_t uv_dx = 0u, uv_dy = 0u;

            for (uint32_t qy = 0u; qy < 2u; ++qy) {
                for (uint32_t qx = 0u; qx < 2u; ++qx) {
                    const uint32_t sx = x + qx;
                    const uint32_t sy = y + qy;
                    const uint16_t lin_r = row_r[qy][sx];
                    const uint16_t lin_g = row_g[qy][sx];
                    const uint16_t lin_b = row_b[qy][sx];

                    /* Accumulate linear Grey-World stats on unsaturated non-black pixels. */
                    if (qx == 0u && qy == 0u) {
                        const uint16_t mx = (lin_r > lin_g) ? ((lin_r > lin_b) ? lin_r : lin_b)
                                                            : ((lin_g > lin_b) ? lin_g : lin_b);
                        if (mx >= 16u && mx <= 960u) {
                            stats.sum_r += lin_r;
                            stats.sum_g += lin_g;
                            stats.sum_b += lin_b;
                            stats.awb_samples++;
                        }
                    }

                    uint32_t wr = ((uint32_t)lin_r * gain_r + 128u) >> 8;
                    uint32_t wg = ((uint32_t)lin_g * gain_g + 128u) >> 8;
                    uint32_t wb = ((uint32_t)lin_b * gain_b + 128u) >> 8;
                    if (wr > 1023u) wr = 1023u;
                    if (wg > 1023u) wg = 1023u;
                    if (wb > 1023u) wb = 1023u;

                    const uint8_t r8 = cfg->apply_gamma ? g_srgb_lut[wr] : (uint8_t)(wr >> 2);
                    const uint8_t g8 = cfg->apply_gamma ? g_srgb_lut[wg] : (uint8_t)(wg >> 2);
                    const uint8_t b8 = cfg->apply_gamma ? g_srgb_lut[wb] : (uint8_t)(wb >> 2);

                    uint8_t y8 = 0u;
                    int cb8 = 128, cr8 = 128;
                    rgb8_to_ycbcr_full(r8, g8, b8, cfg->matrix, &y8, &cb8, &cr8);
                    cb_sum += cb8;
                    cr_sum += cr8;

                    uint32_t dx = 0u, dy_dst = 0u;
                    map_rotated_coord(sx, sy, w, h, cfg->rotation_deg, &dx, &dy_dst);
                    nv12_y[(size_t)dy_dst * (size_t)y_stride + dx] = y8;
                    if (qx == 0u && qy == 0u) {
                        uv_dx = dx >> 1;
                        uv_dy = dy_dst >> 1;
                    }

                    stats.luma_sum += y8;
                    stats.luma_samples++;
                    stats.hist[y8 >> 4]++;
                }
            }

            uint8_t *uv_dst = nv12_uv + (size_t)uv_dy * (size_t)uv_stride + (size_t)uv_dx * 2u;
            uv_dst[0] = (uint8_t)((cb_sum + 2) >> 2);
            uv_dst[1] = (uint8_t)((cr_sum + 2) >> 2);
        }
    }

    free(rgb_buf);
    free(ring_rows);

    if (stats_out) {
        if (stats.luma_samples > 0u) {
            stats.mean_y = (uint8_t)(stats.luma_sum / stats.luma_samples);
            uint64_t half = stats.luma_samples / 2u;
            uint64_t acc = 0u;
            for (uint32_t b = 0u; b < ELDEN_ISP_HIST_BINS; ++b) {
                acc += stats.hist[b];
                if (acc >= half) {
                    stats.p50_y = (uint8_t)(b * 16u + 8u);
                    break;
                }
            }
        }
        *stats_out = stats;
    }
    return 0;
}

int elden_isp_process_frame_scalar(const EldenIspConfig *cfg,
                                   const uint8_t *raw10,
                                   uint8_t *nv12_y, uint32_t y_stride,
                                   uint8_t *nv12_uv, uint32_t uv_stride,
                                   EldenIspStats *stats_out)
{
    return process_frame_impl(cfg, raw10, nv12_y, y_stride, nv12_uv, uv_stride, false, stats_out);
}

int elden_isp_process_frame_neon(const EldenIspConfig *cfg,
                                 const uint8_t *raw10,
                                 uint8_t *nv12_y, uint32_t y_stride,
                                 uint8_t *nv12_uv, uint32_t uv_stride,
                                 EldenIspStats *stats_out)
{
    return process_frame_impl(cfg, raw10, nv12_y, y_stride, nv12_uv, uv_stride, true, stats_out);
}

/* ==================== Grey-World AWB Controller ==================== */

void elden_isp_awb_init(EldenIspAwbState *awb)
{
    if (!awb) return;
    awb->gain_r_q8  = ELDEN_ISP_AWB_UNITY_Q8;
    awb->gain_g_q8  = ELDEN_ISP_AWB_UNITY_Q8;
    awb->gain_b_q8  = ELDEN_ISP_AWB_UNITY_Q8;
    awb->smooth_num = 1u;
    awb->smooth_den = 4u;
}

void elden_isp_awb_update(EldenIspAwbState *awb, const EldenIspStats *stats)
{
    if (!awb || !stats || stats->awb_samples < 16u) return;
    if (stats->sum_r == 0ULL || stats->sum_g == 0ULL || stats->sum_b == 0ULL) return;

    uint64_t tgt_r = (stats->sum_g * (uint64_t)ELDEN_ISP_AWB_UNITY_Q8) / stats->sum_r;
    uint64_t tgt_b = (stats->sum_g * (uint64_t)ELDEN_ISP_AWB_UNITY_Q8) / stats->sum_b;
    if (tgt_r < ELDEN_ISP_AWB_MIN_Q8) tgt_r = ELDEN_ISP_AWB_MIN_Q8;
    if (tgt_r > ELDEN_ISP_AWB_MAX_Q8) tgt_r = ELDEN_ISP_AWB_MAX_Q8;
    if (tgt_b < ELDEN_ISP_AWB_MIN_Q8) tgt_b = ELDEN_ISP_AWB_MIN_Q8;
    if (tgt_b > ELDEN_ISP_AWB_MAX_Q8) tgt_b = ELDEN_ISP_AWB_MAX_Q8;

    const uint32_t den = (awb->smooth_den == 0u) ? 4u : awb->smooth_den;
    const uint32_t num = (awb->smooth_num == 0u || awb->smooth_num > den) ? 1u : awb->smooth_num;
    awb->gain_r_q8 = (uint16_t)(((uint64_t)awb->gain_r_q8 * (den - num) + tgt_r * num + den / 2u) / den);
    awb->gain_g_q8 = ELDEN_ISP_AWB_UNITY_Q8;
    awb->gain_b_q8 = (uint16_t)(((uint64_t)awb->gain_b_q8 * (den - num) + tgt_b * num + den / 2u) / den);
}

/* ==================== Closed-Loop Auto-Exposure (AE) Controller ==================== */

void elden_isp_ae_init(EldenIspAeState *ae,
                       uint32_t exp_min, uint32_t exp_max, uint32_t exp_init,
                       uint32_t gain_min, uint32_t gain_max, uint32_t gain_init,
                       uint32_t gain_unit_1x)
{
    if (!ae) return;
    memset(ae, 0, sizeof(*ae));
    ae->exposure_min = (exp_min > 0u) ? exp_min : 1u;
    ae->exposure_max = (exp_max >= ae->exposure_min) ? exp_max : ae->exposure_min;
    ae->gain_min     = (gain_min > 0u) ? gain_min : 1u;
    ae->gain_max     = (gain_max >= ae->gain_min) ? gain_max : ae->gain_min;
    ae->gain_unit_1x = (gain_unit_1x > 0u) ? gain_unit_1x : ae->gain_min;
    ae->target_y     = 118u; /* ~46% post-gamma luma (~18% linear mid-grey) */
    ae->deadband_y   = 10u;  /* +/-10 Y hysteresis prevents hunting */

    ae->cur_exposure = exp_init;
    if (ae->cur_exposure < ae->exposure_min) ae->cur_exposure = ae->exposure_min;
    if (ae->cur_exposure > ae->exposure_max) ae->cur_exposure = ae->exposure_max;
    ae->cur_gain = gain_init;
    if (ae->cur_gain < ae->gain_min) ae->cur_gain = ae->gain_min;
    if (ae->cur_gain > ae->gain_max) ae->cur_gain = ae->gain_max;
}

bool elden_isp_ae_step(EldenIspAeState *ae, const EldenIspStats *stats,
                       uint32_t *next_exp_out, uint32_t *next_gain_out)
{
    if (!ae || !stats) return false;

    const int err = (int)ae->target_y - (int)stats->mean_y;
    if (err >= -(int)ae->deadband_y && err <= (int)ae->deadband_y) {
        ae->frames_settled++;
        if (next_exp_out) *next_exp_out = ae->cur_exposure;
        if (next_gain_out) *next_gain_out = ae->cur_gain;
        return false;
    }
    ae->frames_settled = 0u;

    /* Convert post-gamma sRGB luma ratio to approximate linear light ratio (gamma ~2.2).
     * Clamp measured floor to 4 to avoid div-by-zero on pitch-black startup frames. */
    const double meas_y = (stats->mean_y < 4u) ? 4.0 : (double)stats->mean_y;
    const double tgt_y  = (double)ae->target_y;
    double lin_ratio = pow(tgt_y / meas_y, 2.2);

    /* Damped multiplicative step per frame (capped to [0.55x .. 2.0x]) for smooth, rapid convergence. */
    double step = pow(lin_ratio, 0.55);
    if (step > 2.0) step = 2.0;
    if (step < 0.55) step = 0.55;

    const double cur_ev = (double)ae->cur_exposure * (double)ae->cur_gain;
    const double min_ev = (double)ae->exposure_min * (double)ae->gain_min;
    const double max_ev = (double)ae->exposure_max * (double)ae->gain_max;
    double tgt_ev = cur_ev * step;
    if (tgt_ev < min_ev) tgt_ev = min_ev;
    if (tgt_ev > max_ev) tgt_ev = max_ev;

    /* Exposure-first split (maximizes SNR): ramp exposure up to exposure_max before raising gain;
     * ramp gain down to gain_min before shortening exposure. */
    uint32_t new_exp, new_gain;
    const double ev_at_max_exp_min_gain = (double)ae->exposure_max * (double)ae->gain_min;
    if (tgt_ev <= ev_at_max_exp_min_gain) {
        new_gain = ae->gain_min;
        new_exp  = (uint32_t)(tgt_ev / (double)ae->gain_min + 0.5);
    } else {
        new_exp  = ae->exposure_max;
        new_gain = (uint32_t)(tgt_ev / (double)ae->exposure_max + 0.5);
    }

    if (new_exp < ae->exposure_min) new_exp = ae->exposure_min;
    if (new_exp > ae->exposure_max) new_exp = ae->exposure_max;
    if (new_gain < ae->gain_min) new_gain = ae->gain_min;
    if (new_gain > ae->gain_max) new_gain = ae->gain_max;

    /* Quantization-survival guard (TB322FC lesson): guarantee progress if still outside deadband. */
    if (new_exp == ae->cur_exposure && new_gain == ae->cur_gain) {
        const uint32_t min_gstep = (ae->gain_unit_1x >= 4u) ? (ae->gain_unit_1x / 4u) : 1u;
        if (err > 0) {
            if (ae->cur_exposure < ae->exposure_max) {
                new_exp = ae->cur_exposure + 1u;
            } else if (ae->cur_gain < ae->gain_max) {
                new_gain = (ae->cur_gain + min_gstep <= ae->gain_max)
                               ? (ae->cur_gain + min_gstep)
                               : ae->gain_max;
            }
        } else {
            if (ae->cur_gain > ae->gain_min) {
                new_gain = (ae->cur_gain > ae->gain_min + min_gstep)
                               ? (ae->cur_gain - min_gstep)
                               : ae->gain_min;
            } else if (ae->cur_exposure > ae->exposure_min) {
                new_exp = ae->cur_exposure - 1u;
            }
        }
    }

    const bool changed = (new_exp != ae->cur_exposure || new_gain != ae->cur_gain);
    ae->cur_exposure = new_exp;
    ae->cur_gain     = new_gain;
    if (next_exp_out) *next_exp_out = new_exp;
    if (next_gain_out) *next_gain_out = new_gain;
    return changed;
}

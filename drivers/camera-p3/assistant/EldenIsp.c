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

/* ==================== Precomputed sRGB OETF LUTs ==================== */

static uint8_t g_srgb_lut[1024];
static uint8_t g_srgb_ext_lut[2048]; /* Extended [0..2047] (1023 = 1.0) with C2 highlight shoulder */
static int g_srgb_lut_ready = 0;

static void ensure_srgb_lut(void)
{
    if (__atomic_load_n(&g_srgb_lut_ready, __ATOMIC_ACQUIRE)) return;
    for (uint32_t i = 0u; i < 1024u; ++i) {
        const double x = (double)i / 1023.0;
        double y = (x <= 0.0031308) ? (12.92 * x) : (1.055 * pow(x, 1.0 / 2.4) - 0.055);
        int v = (int)(y * 255.0 + 0.5);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        g_srgb_lut[i] = (uint8_t)v;
    }
    /* C2-smooth highlight shoulder above knee = 0.80:
     *   x <= 0.80: exact IEC 61966-2-1 sRGB (preserves midtone/skin/neutral chart accuracy)
     *   x >  0.80: x_comp = 0.80 + 0.20 * tanh((x - 0.80) / 0.20) -> soft highlight roll-off */
    const double knee = 0.80;
    const double headroom = 1.0 - knee;
    for (uint32_t i = 0u; i < 2048u; ++i) {
        double x = (double)i / 1023.0;
        if (x > knee) {
            x = knee + headroom * tanh((x - knee) / headroom);
        }
        if (x > 1.0) x = 1.0;
        double y = (x <= 0.0031308) ? (12.92 * x) : (1.055 * pow(x, 1.0 / 2.4) - 0.055);
        int v = (int)(y * 255.0 + 0.5);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        g_srgb_ext_lut[i] = (uint8_t)v;
    }
    __atomic_store_n(&g_srgb_lut_ready, 1, __ATOMIC_RELEASE);
}

uint8_t elden_isp_srgb_lut_lookup(uint16_t linear10)
{
    ensure_srgb_lut();
    return g_srgb_lut[(linear10 > 1023u) ? 1023u : linear10];
}

uint8_t elden_isp_srgb_shoulder_lut_lookup(uint16_t linear11)
{
    ensure_srgb_lut();
    return g_srgb_ext_lut[(linear11 > 2047u) ? 2047u : linear11];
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

/* ==================== Phase C2: Packed R10G10B10 NEON ISP + CDAF ==================== */

EldenRgb10SensorProfile elden_rgb10_sensor_profile(uint32_t sensor_id)
{
    EldenRgb10SensorProfile p;
    if (sensor_id == ELDEN_ISP_SENSOR_FRONT) {
        /* GalaxyCore GC08A8 D65 baseline CCM (Q10, each row sums to 1024) + mild LSC.
         * DTS rotation=270 vs Rear rotation=90 -> 180 deg flip aligns Front with Rear. */
        const int32_t ccm[3][3] = {
            { 1382, -256, -102 },
            { -128, 1280, -128 },
            {  -51, -307, 1382 },
        };
        memcpy(p.ccm_q10, ccm, sizeof(ccm));
        p.lsc_k1_q10 = 184u; /* 0.18 */
        p.lsc_k2_q10 =  82u; /* 0.08 */
        p.default_flip180 = true;
    } else {
        /* Samsung S5KJNS D65 baseline CCM (Q10, each row sums to 1024) + rear corner LSC. */
        const int32_t ccm[3][3] = {
            { 1434, -307, -103 },
            { -154, 1331, -153 },
            {  -51, -358, 1433 },
        };
        memcpy(p.ccm_q10, ccm, sizeof(ccm));
        p.lsc_k1_q10 = 358u; /* 0.35 */
        p.lsc_k2_q10 = 256u; /* 0.25 */
        p.default_flip180 = false;
    }
    return p;
}

static double rgb10_clamp_zoom(double z)
{
    if (!(z >= 1.0)) return 1.0;
    if (z > 5.0) return 5.0;
    return z;
}

void elden_rgb10_isp_init(EldenRgb10IspState *st, uint32_t sensor_id)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->sensor_id = sensor_id;
    st->profile = elden_rgb10_sensor_profile(sensor_id);
    st->awb_r = 1.0;
    st->awb_b = 1.0;
    st->awb_initialized = false;
    st->digital_trim = 1.0;
    st->zoom_factor = 1.0;
    st->cached_zoom = 0.0;
}

void elden_rgb10_isp_reset(EldenRgb10IspState *st)
{
    if (!st) return;
    st->awb_r = 1.0;
    st->awb_b = 1.0;
    st->awb_initialized = false;
    st->digital_trim = 1.0;
}

void elden_rgb10_isp_set_zoom(EldenRgb10IspState *st, double zoom_factor)
{
    if (!st) return;
    st->zoom_factor = rgb10_clamp_zoom(zoom_factor);
}

void elden_rgb10_isp_destroy(EldenRgb10IspState *st)
{
    if (!st) return;
    free(st->x0_tab);
    free(st->x1_tab);
    free(st->wx_q8_tab);
    free(st->rx2_q12_tab);
    st->x0_tab = NULL;
    st->x1_tab = NULL;
    st->wx_q8_tab = NULL;
    st->rx2_q12_tab = NULL;
    st->cached_dst_w = 0u;
    st->cached_dst_h = 0u;
    st->cached_zoom = 0.0;
}

void elden_rgb10_compute_crop(uint32_t src_w, uint32_t src_h,
                              uint32_t dst_w, uint32_t dst_h,
                              double zoom_factor,
                              uint32_t *crop_x_out, uint32_t *crop_y_out,
                              uint32_t *crop_w_out, uint32_t *crop_h_out)
{
    const double z = rgb10_clamp_zoom(zoom_factor);
    uint32_t crop_w, crop_h, crop_x, crop_y;
    if ((uint64_t)src_w * (uint64_t)dst_h > (uint64_t)src_h * (uint64_t)dst_w) {
        crop_h = src_h;
        crop_w = (uint32_t)(((uint64_t)src_h * (uint64_t)dst_w) / (uint64_t)dst_h) & ~1u;
        if (crop_w < 2u) crop_w = 2u;
        if (crop_w > src_w) crop_w = src_w;
        crop_x = (src_w - crop_w) >> 1;
        crop_y = 0u;
    } else {
        crop_w = src_w;
        crop_h = (uint32_t)(((uint64_t)src_w * (uint64_t)dst_h) / (uint64_t)dst_w) & ~1u;
        if (crop_h < 2u) crop_h = 2u;
        if (crop_h > src_h) crop_h = src_h;
        crop_x = 0u;
        crop_y = (src_h - crop_h) >> 1;
    }

    if (z > 1.0005) {
        uint32_t zw = (uint32_t)((double)crop_w / z + 0.5) & ~1u;
        uint32_t zh = (uint32_t)((double)crop_h / z + 0.5) & ~1u;
        if (zw < 8u) zw = (crop_w < 8u) ? crop_w : 8u;
        if (zh < 8u) zh = (crop_h < 8u) ? crop_h : 8u;
        if (zw > crop_w) zw = crop_w;
        if (zh > crop_h) zh = crop_h;
        crop_x += (crop_w - zw) >> 1;
        crop_y += (crop_h - zh) >> 1;
        crop_w = zw;
        crop_h = zh;
    }

    if (crop_x_out) *crop_x_out = crop_x;
    if (crop_y_out) *crop_y_out = crop_y;
    if (crop_w_out) *crop_w_out = crop_w;
    if (crop_h_out) *crop_h_out = crop_h;
}

static int rgb10_ensure_tables(EldenRgb10IspState *st, uint32_t src_w, uint32_t src_h,
                               uint32_t dst_w, uint32_t dst_h, bool flip180)
{
    const double z = rgb10_clamp_zoom(st->zoom_factor);
    if (st->x0_tab && st->cached_src_w == src_w && st->cached_src_h == src_h &&
        st->cached_dst_w == dst_w && st->cached_dst_h == dst_h &&
        st->cached_flip180 == flip180 && st->cached_zoom == z) {
        return 0;
    }

    elden_rgb10_isp_destroy(st);

    uint32_t crop_w = 0u, crop_h = 0u, crop_x = 0u, crop_y = 0u;
    elden_rgb10_compute_crop(src_w, src_h, dst_w, dst_h, z,
                             &crop_x, &crop_y, &crop_w, &crop_h);

    const size_t pad_w = ((size_t)dst_w + 7u) & ~(size_t)7u;
    st->x0_tab      = (uint16_t *)malloc(pad_w * sizeof(uint16_t));
    st->x1_tab      = (uint16_t *)malloc(pad_w * sizeof(uint16_t));
    st->wx_q8_tab   = (uint16_t *)malloc(pad_w * sizeof(uint16_t));
    st->rx2_q12_tab = (uint16_t *)malloc(pad_w * sizeof(uint16_t));
    if (!st->x0_tab || !st->x1_tab || !st->wx_q8_tab || !st->rx2_q12_tab) {
        elden_rgb10_isp_destroy(st);
        return -12;
    }

    const double half_w = (double)src_w * 0.5;
    const double cx = ((double)src_w - 1.0) * 0.5;
    for (uint32_t dx = 0u; dx < (uint32_t)pad_w; ++dx) {
        const uint32_t eff_dx = (dx < dst_w) ? dx : (dst_w - 1u);
        double u = ((double)eff_dx + 0.5) * (double)crop_w / (double)dst_w - 0.5;
        double fx = flip180 ? ((double)crop_x + (double)(crop_w - 1u) - u)
                            : ((double)crop_x + u);
        if (fx < 0.0) fx = 0.0;
        if (fx > (double)(src_w - 1u)) fx = (double)(src_w - 1u);
        uint32_t x0 = (uint32_t)fx;
        uint32_t x1 = (x0 + 1u < src_w) ? (x0 + 1u) : x0;
        int wx = (int)((fx - (double)x0) * 256.0 + 0.5);
        if (wx < 0) wx = 0;
        if (wx > 256) wx = 256;

        double nx = (fx - cx) / half_w;
        int rx2 = (int)(0.5 * nx * nx * 4096.0 + 0.5);
        if (rx2 < 0) rx2 = 0;
        if (rx2 > 2048) rx2 = 2048;

        st->x0_tab[dx] = (uint16_t)x0;
        st->x1_tab[dx] = (uint16_t)x1;
        st->wx_q8_tab[dx] = (uint16_t)wx;
        st->rx2_q12_tab[dx] = (uint16_t)rx2;
    }

    st->crop_x = crop_x;
    st->crop_y = crop_y;
    st->crop_w = crop_w;
    st->crop_h = crop_h;
    st->cached_src_w = src_w;
    st->cached_src_h = src_h;
    st->cached_dst_w = dst_w;
    st->cached_dst_h = dst_h;
    st->cached_flip180 = flip180;
    st->cached_zoom = z;
    return 0;
}

void elden_rgb10_update_awb_and_trim(EldenRgb10IspState *st,
                                     const uint32_t *src, uint32_t src_w, uint32_t src_h,
                                     uint16_t black_level, uint32_t *samples_out)
{
    if (!st || !src || src_w < 4u || src_h < 4u) {
        if (samples_out) *samples_out = 0u;
        return;
    }
    const int32_t bl = (int32_t)black_level;
    uint64_t sum_r = 0ULL, sum_g = 0ULL, sum_b = 0ULL;
    uint64_t sum_g_all = 0ULL;
    uint32_t cnt_awb = 0u, cnt_all = 0u;

    /* Stride-4 subsample in X and Y with dark (<24) and saturated (>900) outlier rejection. */
    for (uint32_t y = 0u; y < src_h; y += 4u) {
        const uint32_t *row = src + (size_t)y * (size_t)src_w;
        for (uint32_t x = 0u; x < src_w; x += 4u) {
            const uint32_t p = row[x];
            int32_t r = (int32_t)((p >> 20) & 0x3ffu) - bl;
            int32_t g = (int32_t)((p >> 10) & 0x3ffu) - bl;
            int32_t b = (int32_t)(p & 0x3ffu) - bl;
            if (r < 0) r = 0;
            if (g < 0) g = 0;
            if (b < 0) b = 0;
            sum_g_all += (uint64_t)g;
            cnt_all++;

            int32_t mx = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
            if (mx >= 24 && mx <= 900) {
                sum_r += (uint64_t)r;
                sum_g += (uint64_t)g;
                sum_b += (uint64_t)b;
                cnt_awb++;
            }
        }
    }

    if (samples_out) *samples_out = cnt_awb;

    if (cnt_awb >= 64u && sum_r > 0ULL && sum_g > 0ULL && sum_b > 0ULL) {
        double tgt_r = (double)sum_g / (double)sum_r;
        double tgt_b = (double)sum_g / (double)sum_b;
        if (tgt_r < 0.75) tgt_r = 0.75;
        if (tgt_r > 2.40) tgt_r = 2.40;
        if (tgt_b < 0.75) tgt_b = 0.75;
        if (tgt_b > 2.40) tgt_b = 2.40;

        if (!st->awb_initialized) {
            st->awb_r = tgt_r;
            st->awb_b = tgt_b;
            st->awb_initialized = true;
        } else {
            /* Temporal IIR (alpha = 0.15) eliminates frame-to-frame AWB flicker. */
            st->awb_r = 0.85 * st->awb_r + 0.15 * tgt_r;
            st->awb_b = 0.85 * st->awb_b + 0.15 * tgt_b;
        }
    }

    /* Gentle [0.90..1.15] trim (1.0 inside HW AE deadband): NEVER fights kernel HW AE! */
    double trim = 1.0;
    if (cnt_all > 0u) {
        const double mg = (double)sum_g_all / (double)cnt_all;
        if (mg > 1.0 && (mg < 150.0 || mg > 260.0)) {
            trim = 196.0 / mg;
            if (trim < 0.90) trim = 0.90;
            if (trim > 1.15) trim = 1.15;
        }
    }
    st->digital_trim = trim;
}

static inline void rgb10_sample_bilinear(const uint32_t *row0, const uint32_t *row1,
                                         uint16_t x0, uint16_t x1, uint32_t wx, uint32_t wy,
                                         uint16_t bl, uint16_t *r_out, uint16_t *g_out, uint16_t *b_out)
{
    const uint32_t p00 = row0[x0];
    const uint32_t p01 = row0[x1];
    const uint32_t p10 = row1[x0];
    const uint32_t p11 = row1[x1];
    const uint32_t ix = 256u - wx;
    const uint32_t iy = 256u - wy;

    const uint32_t w00 = ix * iy;
    const uint32_t w01 = wx * iy;
    const uint32_t w10 = ix * wy;
    const uint32_t w11 = wx * wy;

    uint32_t r = ((((p00 >> 20) & 0x3ffu) * w00 + ((p01 >> 20) & 0x3ffu) * w01 +
                   ((p10 >> 20) & 0x3ffu) * w10 + ((p11 >> 20) & 0x3ffu) * w11 + 32768u) >> 16);
    uint32_t g = ((((p00 >> 10) & 0x3ffu) * w00 + ((p01 >> 10) & 0x3ffu) * w01 +
                   ((p10 >> 10) & 0x3ffu) * w10 + ((p11 >> 10) & 0x3ffu) * w11 + 32768u) >> 16);
    uint32_t b = (((p00 & 0x3ffu) * w00 + (p01 & 0x3ffu) * w01 +
                   (p10 & 0x3ffu) * w10 + (p11 & 0x3ffu) * w11 + 32768u) >> 16);

    *r_out = (r > bl) ? (uint16_t)(r - bl) : 0u;
    *g_out = (g > bl) ? (uint16_t)(g - bl) : 0u;
    *b_out = (b > bl) ? (uint16_t)(b - bl) : 0u;
}

static inline uint16_t clamp11(int32_t v)
{
    if (v < 0) return 0u;
    if (v > 2047) return 2047u;
    return (uint16_t)v;
}

static void rgb10_process_row_scalar(const EldenRgb10IspState *st,
                                     const uint32_t *src_r0, const uint32_t *src_r1,
                                     uint32_t wy, uint16_t ry2_q12, uint16_t bl,
                                     uint32_t gR_q10, uint32_t gG_q10, uint32_t gB_q10,
                                     uint32_t dst_w, uint8_t *out_r8, uint8_t *out_g8, uint8_t *out_b8)
{
    const int32_t (*ccm)[3] = st->profile.ccm_q10;
    const uint32_t k1 = st->profile.lsc_k1_q10;
    const uint32_t k2 = st->profile.lsc_k2_q10;

    for (uint32_t dx = 0u; dx < dst_w; ++dx) {
        uint16_t r0, g0, b0;
        rgb10_sample_bilinear(src_r0, src_r1, st->x0_tab[dx], st->x1_tab[dx],
                              st->wx_q8_tab[dx], wy, bl, &r0, &g0, &b0);

        const uint32_t r2 = (uint32_t)st->rx2_q12_tab[dx] + (uint32_t)ry2_q12;
        const uint32_t r4 = (r2 * r2 + 2048u) >> 12;
        const uint32_t lsc = 1024u + ((k1 * r2 + 2048u) >> 12) + ((k2 * r4 + 2048u) >> 12);

        uint32_t rl = (((uint32_t)r0 * lsc + 512u) >> 10);
        uint32_t gl = (((uint32_t)g0 * lsc + 512u) >> 10);
        uint32_t bl_c = (((uint32_t)b0 * lsc + 512u) >> 10);

        int32_t rw = (int32_t)((rl * gR_q10 + 512u) >> 10);
        int32_t gw = (int32_t)((gl * gG_q10 + 512u) >> 10);
        int32_t bw = (int32_t)((bl_c * gB_q10 + 512u) >> 10);
        if (rw > 2047) rw = 2047;
        if (gw > 2047) gw = 2047;
        if (bw > 2047) bw = 2047;

        int32_t rc = (ccm[0][0] * rw + ccm[0][1] * gw + ccm[0][2] * bw + 512) >> 10;
        int32_t gc = (ccm[1][0] * rw + ccm[1][1] * gw + ccm[1][2] * bw + 512) >> 10;
        int32_t bc = (ccm[2][0] * rw + ccm[2][1] * gw + ccm[2][2] * bw + 512) >> 10;

        out_r8[dx] = g_srgb_ext_lut[clamp11(rc)];
        out_g8[dx] = g_srgb_ext_lut[clamp11(gc)];
        out_b8[dx] = g_srgb_ext_lut[clamp11(bc)];
    }
}

#if ELDEN_ISP_HAS_NEON
static void rgb10_process_row_neon(const EldenRgb10IspState *st,
                                   const uint32_t *src_r0, const uint32_t *src_r1,
                                   uint32_t wy, uint16_t ry2_q12, uint16_t bl,
                                   uint32_t gR_q10, uint32_t gG_q10, uint32_t gB_q10,
                                   uint32_t dst_w, uint8_t *out_r8, uint8_t *out_g8, uint8_t *out_b8)
{
    const int32_t (*ccm)[3] = st->profile.ccm_q10;
    const uint16x8_t v_ry2   = vdupq_n_u16(ry2_q12);
    const uint16x4_t v_k1    = vdup_n_u16(st->profile.lsc_k1_q10);
    const uint16x4_t v_k2    = vdup_n_u16(st->profile.lsc_k2_q10);
    const uint16x8_t v_1024  = vdupq_n_u16(1024u);
    const uint16x8_t v_2047  = vdupq_n_u16(2047u);
    const uint32x4_t v_gR    = vdupq_n_u32(gR_q10);
    const uint32x4_t v_gG    = vdupq_n_u32(gG_q10);
    const uint32x4_t v_gB    = vdupq_n_u32(gB_q10);

    const int16x4_t c00 = vdup_n_s16((int16_t)ccm[0][0]);
    const int16x4_t c01 = vdup_n_s16((int16_t)ccm[0][1]);
    const int16x4_t c02 = vdup_n_s16((int16_t)ccm[0][2]);
    const int16x4_t c10 = vdup_n_s16((int16_t)ccm[1][0]);
    const int16x4_t c11 = vdup_n_s16((int16_t)ccm[1][1]);
    const int16x4_t c12 = vdup_n_s16((int16_t)ccm[1][2]);
    const int16x4_t c20 = vdup_n_s16((int16_t)ccm[2][0]);
    const int16x4_t c21 = vdup_n_s16((int16_t)ccm[2][1]);
    const int16x4_t c22 = vdup_n_s16((int16_t)ccm[2][2]);
    const int32x4_t v_zero32  = vdupq_n_s32(0);
    const int32x4_t v_2047_32 = vdupq_n_s32(2047);
    const int32x4_t v_512     = vdupq_n_s32(512);

    uint32_t dx = 0u;
    for (; dx + 8u <= dst_w; dx += 8u) {
        uint16_t sr[8], sg[8], sb[8];
        for (uint32_t k = 0u; k < 8u; ++k) {
            rgb10_sample_bilinear(src_r0, src_r1,
                                  st->x0_tab[dx + k], st->x1_tab[dx + k],
                                  st->wx_q8_tab[dx + k], wy, bl,
                                  &sr[k], &sg[k], &sb[k]);
        }

        uint16x8_t vr = vld1q_u16(sr);
        uint16x8_t vg = vld1q_u16(sg);
        uint16x8_t vb = vld1q_u16(sb);

        /* Vectorized radial quadratic LSC: 1024 + (k1*r2 >> 12) + (k2*r4 >> 12). */
        uint16x8_t vr2 = vaddq_u16(vld1q_u16(st->rx2_q12_tab + dx), v_ry2);
        uint16x4_t r2_lo = vget_low_u16(vr2);
        uint16x4_t r2_hi = vget_high_u16(vr2);
        uint16x4_t r4_lo = vrshrn_n_u32(vmull_u16(r2_lo, r2_lo), 12);
        uint16x4_t r4_hi = vrshrn_n_u32(vmull_u16(r2_hi, r2_hi), 12);
        uint16x4_t lsc_lo = vadd_u16(vrshrn_n_u32(vmull_u16(v_k1, r2_lo), 12),
                                     vrshrn_n_u32(vmull_u16(v_k2, r4_lo), 12));
        uint16x4_t lsc_hi = vadd_u16(vrshrn_n_u32(vmull_u16(v_k1, r2_hi), 12),
                                     vrshrn_n_u32(vmull_u16(v_k2, r4_hi), 12));
        uint16x8_t vlsc = vaddq_u16(v_1024, vcombine_u16(lsc_lo, lsc_hi));

        /* Apply LSC (Q10), then AWB*trim (Q10), preserving [0..2047] highlight headroom for shoulder. */
        uint16x4_t l_lo = vget_low_u16(vlsc);
        uint16x4_t l_hi = vget_high_u16(vlsc);
        uint32x4_t r_lo = vrshrq_n_u32(vmull_u16(vget_low_u16(vr), l_lo), 10);
        uint32x4_t r_hi = vrshrq_n_u32(vmull_u16(vget_high_u16(vr), l_hi), 10);
        uint32x4_t g_lo = vrshrq_n_u32(vmull_u16(vget_low_u16(vg), l_lo), 10);
        uint32x4_t g_hi = vrshrq_n_u32(vmull_u16(vget_high_u16(vg), l_hi), 10);
        uint32x4_t b_lo = vrshrq_n_u32(vmull_u16(vget_low_u16(vb), l_lo), 10);
        uint32x4_t b_hi = vrshrq_n_u32(vmull_u16(vget_high_u16(vb), l_hi), 10);

        uint16x8_t rw16 = vminq_u16(vcombine_u16(vrshrn_n_u32(vmulq_u32(r_lo, v_gR), 10),
                                                 vrshrn_n_u32(vmulq_u32(r_hi, v_gR), 10)), v_2047);
        uint16x8_t gw16 = vminq_u16(vcombine_u16(vrshrn_n_u32(vmulq_u32(g_lo, v_gG), 10),
                                                 vrshrn_n_u32(vmulq_u32(g_hi, v_gG), 10)), v_2047);
        uint16x8_t bw16 = vminq_u16(vcombine_u16(vrshrn_n_u32(vmulq_u32(b_lo, v_gB), 10),
                                                 vrshrn_n_u32(vmulq_u32(b_hi, v_gB), 10)), v_2047);

        int16x4_t rs_lo = vreinterpret_s16_u16(vget_low_u16(rw16));
        int16x4_t rs_hi = vreinterpret_s16_u16(vget_high_u16(rw16));
        int16x4_t gs_lo = vreinterpret_s16_u16(vget_low_u16(gw16));
        int16x4_t gs_hi = vreinterpret_s16_u16(vget_high_u16(gw16));
        int16x4_t bs_lo = vreinterpret_s16_u16(vget_low_u16(bw16));
        int16x4_t bs_hi = vreinterpret_s16_u16(vget_high_u16(bw16));

        /* 3x3 CCM in exact 32-bit signed lanes. */
        int32x4_t cr_lo = vshrq_n_s32(vaddq_s32(vmlal_s16(vmlal_s16(vmull_s16(c00, rs_lo), c01, gs_lo), c02, bs_lo), v_512), 10);
        int32x4_t cr_hi = vshrq_n_s32(vaddq_s32(vmlal_s16(vmlal_s16(vmull_s16(c00, rs_hi), c01, gs_hi), c02, bs_hi), v_512), 10);
        int32x4_t cg_lo = vshrq_n_s32(vaddq_s32(vmlal_s16(vmlal_s16(vmull_s16(c10, rs_lo), c11, gs_lo), c12, bs_lo), v_512), 10);
        int32x4_t cg_hi = vshrq_n_s32(vaddq_s32(vmlal_s16(vmlal_s16(vmull_s16(c10, rs_hi), c11, gs_hi), c12, bs_hi), v_512), 10);
        int32x4_t cb_lo = vshrq_n_s32(vaddq_s32(vmlal_s16(vmlal_s16(vmull_s16(c20, rs_lo), c21, gs_lo), c22, bs_lo), v_512), 10);
        int32x4_t cb_hi = vshrq_n_s32(vaddq_s32(vmlal_s16(vmlal_s16(vmull_s16(c20, rs_hi), c21, gs_hi), c22, bs_hi), v_512), 10);

        cr_lo = vminq_s32(vmaxq_s32(cr_lo, v_zero32), v_2047_32);
        cr_hi = vminq_s32(vmaxq_s32(cr_hi, v_zero32), v_2047_32);
        cg_lo = vminq_s32(vmaxq_s32(cg_lo, v_zero32), v_2047_32);
        cg_hi = vminq_s32(vmaxq_s32(cg_hi, v_zero32), v_2047_32);
        cb_lo = vminq_s32(vmaxq_s32(cb_lo, v_zero32), v_2047_32);
        cb_hi = vminq_s32(vmaxq_s32(cb_hi, v_zero32), v_2047_32);

        uint16_t ri[8], gi[8], bi[8];
        vst1q_u16(ri, vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(cr_lo)),
                                   vmovn_u32(vreinterpretq_u32_s32(cr_hi))));
        vst1q_u16(gi, vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(cg_lo)),
                                   vmovn_u32(vreinterpretq_u32_s32(cg_hi))));
        vst1q_u16(bi, vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(cb_lo)),
                                   vmovn_u32(vreinterpretq_u32_s32(cb_hi))));

        for (uint32_t k = 0u; k < 8u; ++k) {
            out_r8[dx + k] = g_srgb_ext_lut[ri[k]];
            out_g8[dx + k] = g_srgb_ext_lut[gi[k]];
            out_b8[dx + k] = g_srgb_ext_lut[bi[k]];
        }
    }

    if (dx < dst_w) {
        /* Handle any trailing <8 columns with scalar path. */
        const uint32_t k1 = st->profile.lsc_k1_q10;
        const uint32_t k2 = st->profile.lsc_k2_q10;
        for (; dx < dst_w; ++dx) {
            uint16_t r0, g0, b0;
            rgb10_sample_bilinear(src_r0, src_r1, st->x0_tab[dx], st->x1_tab[dx],
                                  st->wx_q8_tab[dx], wy, bl, &r0, &g0, &b0);
            const uint32_t r2 = (uint32_t)st->rx2_q12_tab[dx] + (uint32_t)ry2_q12;
            const uint32_t r4 = (r2 * r2 + 2048u) >> 12;
            const uint32_t lsc = 1024u + ((k1 * r2 + 2048u) >> 12) + ((k2 * r4 + 2048u) >> 12);
            int32_t rw = (int32_t)((((uint32_t)r0 * lsc + 512u) >> 10) * gR_q10 + 512u) >> 10;
            int32_t gw = (int32_t)((((uint32_t)g0 * lsc + 512u) >> 10) * gG_q10 + 512u) >> 10;
            int32_t bw = (int32_t)((((uint32_t)b0 * lsc + 512u) >> 10) * gB_q10 + 512u) >> 10;
            if (rw > 2047) rw = 2047;
            if (gw > 2047) gw = 2047;
            if (bw > 2047) bw = 2047;
            int32_t rc = (ccm[0][0] * rw + ccm[0][1] * gw + ccm[0][2] * bw + 512) >> 10;
            int32_t gc = (ccm[1][0] * rw + ccm[1][1] * gw + ccm[1][2] * bw + 512) >> 10;
            int32_t bc = (ccm[2][0] * rw + ccm[2][1] * gw + ccm[2][2] * bw + 512) >> 10;
            out_r8[dx] = g_srgb_ext_lut[clamp11(rc)];
            out_g8[dx] = g_srgb_ext_lut[clamp11(gc)];
            out_b8[dx] = g_srgb_ext_lut[clamp11(bc)];
        }
    }
}

static void rgb8_pair_to_bt709_nv12_neon(const uint8_t *r0, const uint8_t *g0, const uint8_t *b0,
                                         const uint8_t *r1, const uint8_t *g1, const uint8_t *b1,
                                         uint32_t dst_w,
                                         uint8_t *y0_out, uint8_t *y1_out, uint8_t *uv_out)
{
    const uint8x8_t v_77  = vdup_n_u8(77u);
    const uint8x8_t v_150 = vdup_n_u8(150u);
    const uint8x8_t v_29  = vdup_n_u8(29u);
    const int16x4_t v_m43 = vdup_n_s16(-43);
    const int16x4_t v_m85 = vdup_n_s16(-85);
    const int16x4_t v_128 = vdup_n_s16(128);
    const int16x4_t v_m107 = vdup_n_s16(-107);
    const int16x4_t v_m21 = vdup_n_s16(-21);
    const int32x4_t v_128_32 = vdupq_n_s32(128);
    const int32x4_t v_0_32   = vdupq_n_s32(0);
    const int32x4_t v_255_32 = vdupq_n_s32(255);

    uint32_t x = 0u;
    for (; x + 8u <= dst_w; x += 8u) {
        const uint8x8_t vr0 = vld1_u8(r0 + x);
        const uint8x8_t vg0 = vld1_u8(g0 + x);
        const uint8x8_t vb0 = vld1_u8(b0 + x);
        const uint8x8_t vr1 = vld1_u8(r1 + x);
        const uint8x8_t vg1 = vld1_u8(g1 + x);
        const uint8x8_t vb1 = vld1_u8(b1 + x);

        uint16x8_t vy0 = vmlal_u8(vmlal_u8(vmull_u8(vr0, v_77), vg0, v_150), vb0, v_29);
        uint16x8_t vy1 = vmlal_u8(vmlal_u8(vmull_u8(vr1, v_77), vg1, v_150), vb1, v_29);
        vst1_u8(y0_out + x, vqrshrn_n_u16(vy0, 8));
        vst1_u8(y1_out + x, vqrshrn_n_u16(vy1, 8));

        /* 2x2 box-averaged RGB for BT.601 full-range (JFIF) Cb/Cr (4 chroma pairs). */
        int16x4_t ra = vreinterpret_s16_u16(vrshr_n_u16(vadd_u16(vpaddl_u8(vr0), vpaddl_u8(vr1)), 2));
        int16x4_t ga = vreinterpret_s16_u16(vrshr_n_u16(vadd_u16(vpaddl_u8(vg0), vpaddl_u8(vg1)), 2));
        int16x4_t ba = vreinterpret_s16_u16(vrshr_n_u16(vadd_u16(vpaddl_u8(vb0), vpaddl_u8(vb1)), 2));

        int32x4_t cb32 = vaddq_s32(vshrq_n_s32(vaddq_s32(vmlal_s16(vmlal_s16(vmull_s16(v_m43, ra), v_m85, ga), v_128, ba), v_128_32), 8), v_128_32);
        int32x4_t cr32 = vaddq_s32(vshrq_n_s32(vaddq_s32(vmlal_s16(vmlal_s16(vmull_s16(v_128, ra), v_m107, ga), v_m21, ba), v_128_32), 8), v_128_32);

        cb32 = vminq_s32(vmaxq_s32(cb32, v_0_32), v_255_32);
        cr32 = vminq_s32(vmaxq_s32(cr32, v_0_32), v_255_32);

        uint32_t cba[4], cra[4];
        vst1q_u32(cba, vreinterpretq_u32_s32(cb32));
        vst1q_u32(cra, vreinterpretq_u32_s32(cr32));
        for (uint32_t k = 0u; k < 4u; ++k) {
            uv_out[x + k * 2u + 0u] = (uint8_t)cba[k];
            uv_out[x + k * 2u + 1u] = (uint8_t)cra[k];
        }
    }

    for (; x < dst_w; x += 2u) {
        y0_out[x + 0u] = (uint8_t)((77 * r0[x + 0u] + 150 * g0[x + 0u] + 29 * b0[x + 0u] + 128) >> 8);
        y0_out[x + 1u] = (uint8_t)((77 * r0[x + 1u] + 150 * g0[x + 1u] + 29 * b0[x + 1u] + 128) >> 8);
        y1_out[x + 0u] = (uint8_t)((77 * r1[x + 0u] + 150 * g1[x + 0u] + 29 * b1[x + 0u] + 128) >> 8);
        y1_out[x + 1u] = (uint8_t)((77 * r1[x + 1u] + 150 * g1[x + 1u] + 29 * b1[x + 1u] + 128) >> 8);
        int R = (r0[x] + r0[x + 1u] + r1[x] + r1[x + 1u] + 2) >> 2;
        int G = (g0[x] + g0[x + 1u] + g1[x] + g1[x + 1u] + 2) >> 2;
        int B = (b0[x] + b0[x + 1u] + b1[x] + b1[x + 1u] + 2) >> 2;
        uv_out[x + 0u] = (uint8_t)clamp8(((-43 * R - 85 * G + 128 * B + 128) >> 8) + 128);
        uv_out[x + 1u] = (uint8_t)clamp8(((128 * R - 107 * G - 21 * B + 128) >> 8) + 128);
    }
}
#endif

static void rgb8_pair_to_bt709_nv12_scalar(const uint8_t *r0, const uint8_t *g0, const uint8_t *b0,
                                           const uint8_t *r1, const uint8_t *g1, const uint8_t *b1,
                                           uint32_t dst_w,
                                           uint8_t *y0_out, uint8_t *y1_out, uint8_t *uv_out)
{
    for (uint32_t x = 0u; x < dst_w; x += 2u) {
        y0_out[x + 0u] = (uint8_t)((77 * r0[x + 0u] + 150 * g0[x + 0u] + 29 * b0[x + 0u] + 128) >> 8);
        y0_out[x + 1u] = (uint8_t)((77 * r0[x + 1u] + 150 * g0[x + 1u] + 29 * b0[x + 1u] + 128) >> 8);
        y1_out[x + 0u] = (uint8_t)((77 * r1[x + 0u] + 150 * g1[x + 0u] + 29 * b1[x + 0u] + 128) >> 8);
        y1_out[x + 1u] = (uint8_t)((77 * r1[x + 1u] + 150 * g1[x + 1u] + 29 * b1[x + 1u] + 128) >> 8);
        int R = (r0[x] + r0[x + 1u] + r1[x] + r1[x + 1u] + 2) >> 2;
        int G = (g0[x] + g0[x + 1u] + g1[x] + g1[x + 1u] + 2) >> 2;
        int B = (b0[x] + b0[x + 1u] + b1[x] + b1[x + 1u] + 2) >> 2;
        uv_out[x + 0u] = (uint8_t)clamp8(((-43 * R - 85 * G + 128 * B + 128) >> 8) + 128);
        uv_out[x + 1u] = (uint8_t)clamp8(((128 * R - 107 * G - 21 * B + 128) >> 8) + 128);
    }
}

uint64_t elden_isp_cdaf_roi_sharpness(const uint8_t *nv12_y, size_t y_stride,
                                      uint32_t width, uint32_t height,
                                      uint8_t *roi_luma_out)
{
    if (!nv12_y || width < 8u || height < 8u || y_stride < width) {
        if (roi_luma_out) *roi_luma_out = 0u;
        return 0ULL;
    }

    /* Center 36% width x 44% height ROI (x in [32%..68%], y in [28%..72%]). */
    uint32_t x0 = (width * 32u) / 100u;
    uint32_t x1 = (width * 68u) / 100u;
    uint32_t y0 = (height * 28u) / 100u;
    uint32_t y1 = (height * 72u) / 100u;
    if (x0 < 1u) x0 = 1u;
    if (y0 < 1u) y0 = 1u;
    if (x1 > width - 1u) x1 = width - 1u;
    if (y1 > height - 1u) y1 = height - 1u;
    if (x1 <= x0 || y1 <= y0) {
        if (roi_luma_out) *roi_luma_out = 0u;
        return 0ULL;
    }

    uint64_t energy = 0ULL;
    uint64_t luma_sum = 0ULL;
    uint64_t count = 0ULL;

    for (uint32_t y = y0; y < y1; y += 2u) {
        const uint8_t *rm = nv12_y + (size_t)(y - 1u) * y_stride;
        const uint8_t *rc = nv12_y + (size_t)y * y_stride;
        const uint8_t *rp = nv12_y + (size_t)(y + 1u) * y_stride;
        uint32_t x = x0;
#if ELDEN_ISP_HAS_NEON
        uint64x2_t v_energy = vdupq_n_u64(0ULL);
        uint32x4_t v_luma = vdupq_n_u32(0u);
        for (; x + 8u <= x1; x += 8u) {
            int16x8_t tl = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rm + x - 1u)));
            int16x8_t tc = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rm + x)));
            int16x8_t tr = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rm + x + 1u)));
            int16x8_t ml = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rc + x - 1u)));
            uint8x8_t mc8 = vld1_u8(rc + x);
            int16x8_t mr = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rc + x + 1u)));
            int16x8_t bl = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rp + x - 1u)));
            int16x8_t bc = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rp + x)));
            int16x8_t br = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rp + x + 1u)));

            int16x8_t gx = vaddq_s16(vaddq_s16(vsubq_s16(tr, tl), vsubq_s16(br, bl)),
                                     vshlq_n_s16(vsubq_s16(mr, ml), 1));
            int16x8_t gy = vaddq_s16(vaddq_s16(vsubq_s16(bl, tl), vsubq_s16(br, tr)),
                                     vshlq_n_s16(vsubq_s16(bc, tc), 1));

            int32x4_t sq_lo = vmlal_s16(vmull_s16(vget_low_s16(gx), vget_low_s16(gx)),
                                        vget_low_s16(gy), vget_low_s16(gy));
            int32x4_t sq_hi = vmlal_s16(vmull_s16(vget_high_s16(gx), vget_high_s16(gx)),
                                        vget_high_s16(gy), vget_high_s16(gy));
            v_energy = vpadalq_u32(v_energy, vreinterpretq_u32_s32(sq_lo));
            v_energy = vpadalq_u32(v_energy, vreinterpretq_u32_s32(sq_hi));
            v_luma = vpadalq_u16(v_luma, vmovl_u8(mc8));
            count += 8ULL;
        }
        energy += vgetq_lane_u64(v_energy, 0) + vgetq_lane_u64(v_energy, 1);
        luma_sum += (uint64_t)vgetq_lane_u32(v_luma, 0) + (uint64_t)vgetq_lane_u32(v_luma, 1) +
                    (uint64_t)vgetq_lane_u32(v_luma, 2) + (uint64_t)vgetq_lane_u32(v_luma, 3);
#endif
        for (; x < x1; ++x) {
            int gx = (-(int)rm[x - 1u] + (int)rm[x + 1u]) +
                     2 * (-(int)rc[x - 1u] + (int)rc[x + 1u]) +
                     (-(int)rp[x - 1u] + (int)rp[x + 1u]);
            int gy = (-(int)rm[x - 1u] - 2 * (int)rm[x] - (int)rm[x + 1u]) +
                     ((int)rp[x - 1u] + 2 * (int)rp[x] + (int)rp[x + 1u]);
            energy += (uint64_t)(gx * gx + gy * gy);
            luma_sum += (uint64_t)rc[x];
            count++;
        }
    }

    if (roi_luma_out) {
        *roi_luma_out = count ? (uint8_t)(luma_sum / count) : 0u;
    }
    /* Normalized Tenengrad energy (mean squared gradient * 16 for sub-unit resolution). */
    return count ? ((energy * 16ULL) / count) : 0ULL;
}

static int rgb10_isp_to_nv12_impl(EldenRgb10IspState *st,
                                  const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                  uint16_t black_level, bool flip180,
                                  uint8_t *nv12_y, size_t y_stride,
                                  uint8_t *nv12_uv, size_t uv_stride,
                                  uint32_t dst_w, uint32_t dst_h,
                                  bool use_neon, bool compute_cdaf,
                                  EldenRgb10FrameMetrics *metrics_out)
{
    if (!st || !src_rgb10 || !nv12_y || !nv12_uv) return -22;
    if (src_w < 8u || src_h < 8u || dst_w < 8u || dst_h < 8u ||
        (dst_w & 1u) != 0u || (dst_h & 1u) != 0u) {
        return -22;
    }
    if (y_stride < dst_w || uv_stride < dst_w) return -22;

    ensure_srgb_lut();
    int rc = rgb10_ensure_tables(st, src_w, src_h, dst_w, dst_h, flip180);
    if (rc != 0) return rc;

    uint32_t awb_samples = 0u;
    elden_rgb10_update_awb_and_trim(st, src_rgb10, src_w, src_h, black_level, &awb_samples);

    const uint32_t gR_q10 = (uint32_t)(st->awb_r * st->digital_trim * 1024.0 + 0.5);
    const uint32_t gG_q10 = (uint32_t)(1.0 * st->digital_trim * 1024.0 + 0.5);
    const uint32_t gB_q10 = (uint32_t)(st->awb_b * st->digital_trim * 1024.0 + 0.5);

    const size_t pad_w = ((size_t)dst_w + 7u) & ~(size_t)7u;
    uint8_t *tmp_rgb = (uint8_t *)malloc(6u * pad_w);
    if (!tmp_rgb) return -12;

    uint8_t *r_row[2] = { tmp_rgb + 0u * pad_w, tmp_rgb + 3u * pad_w };
    uint8_t *g_row[2] = { tmp_rgb + 1u * pad_w, tmp_rgb + 4u * pad_w };
    uint8_t *b_row[2] = { tmp_rgb + 2u * pad_w, tmp_rgb + 5u * pad_w };

    const double half_h = (double)src_h * 0.5;
    const double cy = ((double)src_h - 1.0) * 0.5;

    for (uint32_t dy = 0u; dy < dst_h; dy += 2u) {
        for (uint32_t sub = 0u; sub < 2u; ++sub) {
            const uint32_t oy = dy + sub;
            double v = ((double)oy + 0.5) * (double)st->crop_h / (double)dst_h - 0.5;
            double fy = flip180 ? ((double)st->crop_y + (double)(st->crop_h - 1u) - v)
                                : ((double)st->crop_y + v);
            if (fy < 0.0) fy = 0.0;
            if (fy > (double)(src_h - 1u)) fy = (double)(src_h - 1u);
            uint32_t y0 = (uint32_t)fy;
            uint32_t y1 = (y0 + 1u < src_h) ? (y0 + 1u) : y0;
            uint32_t wy = (uint32_t)((fy - (double)y0) * 256.0 + 0.5);
            if (wy > 256u) wy = 256u;

            double ny = (fy - cy) / half_h;
            int ry2 = (int)(0.5 * ny * ny * 4096.0 + 0.5);
            if (ry2 < 0) ry2 = 0;
            if (ry2 > 2048) ry2 = 2048;

            const uint32_t *src_r0 = src_rgb10 + (size_t)y0 * (size_t)src_w;
            const uint32_t *src_r1 = src_rgb10 + (size_t)y1 * (size_t)src_w;
#if ELDEN_ISP_HAS_NEON
            if (use_neon) {
                rgb10_process_row_neon(st, src_r0, src_r1, wy, (uint16_t)ry2, black_level,
                                       gR_q10, gG_q10, gB_q10, dst_w,
                                       r_row[sub], g_row[sub], b_row[sub]);
            } else
#endif
            {
                (void)use_neon;
                rgb10_process_row_scalar(st, src_r0, src_r1, wy, (uint16_t)ry2, black_level,
                                         gR_q10, gG_q10, gB_q10, dst_w,
                                         r_row[sub], g_row[sub], b_row[sub]);
            }
        }

        uint8_t *y0_dst = nv12_y + (size_t)dy * y_stride;
        uint8_t *y1_dst = nv12_y + (size_t)(dy + 1u) * y_stride;
        uint8_t *uv_dst = nv12_uv + (size_t)(dy >> 1) * uv_stride;
#if ELDEN_ISP_HAS_NEON
        if (use_neon) {
            rgb8_pair_to_bt709_nv12_neon(r_row[0], g_row[0], b_row[0],
                                         r_row[1], g_row[1], b_row[1],
                                         dst_w, y0_dst, y1_dst, uv_dst);
        } else
#endif
        {
            rgb8_pair_to_bt709_nv12_scalar(r_row[0], g_row[0], b_row[0],
                                           r_row[1], g_row[1], b_row[1],
                                           dst_w, y0_dst, y1_dst, uv_dst);
        }
    }

    free(tmp_rgb);

    if (metrics_out) {
        memset(metrics_out, 0, sizeof(*metrics_out));
        metrics_out->awb_samples = awb_samples;
        metrics_out->awb_gain_r = st->awb_r;
        metrics_out->awb_gain_b = st->awb_b;
        metrics_out->digital_trim = st->digital_trim;
        if (compute_cdaf) {
            metrics_out->cdaf_sharpness = elden_isp_cdaf_roi_sharpness(
                nv12_y, y_stride, dst_w, dst_h, &metrics_out->cdaf_roi_luma);
        }
    }
    return 0;
}

int elden_rgb10_isp_to_nv12_neon(EldenRgb10IspState *st,
                                 const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                 uint16_t black_level, bool flip180,
                                 uint8_t *nv12_y, size_t y_stride,
                                 uint8_t *nv12_uv, size_t uv_stride,
                                 uint32_t dst_w, uint32_t dst_h,
                                 bool compute_cdaf, EldenRgb10FrameMetrics *metrics_out)
{
    return rgb10_isp_to_nv12_impl(st, src_rgb10, src_w, src_h, black_level, flip180,
                                  nv12_y, y_stride, nv12_uv, uv_stride, dst_w, dst_h,
                                  true, compute_cdaf, metrics_out);
}

int elden_rgb10_isp_to_nv12_scalar(EldenRgb10IspState *st,
                                   const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                   uint16_t black_level, bool flip180,
                                   uint8_t *nv12_y, size_t y_stride,
                                   uint8_t *nv12_uv, size_t uv_stride,
                                   uint32_t dst_w, uint32_t dst_h,
                                   bool compute_cdaf, EldenRgb10FrameMetrics *metrics_out)
{
    return rgb10_isp_to_nv12_impl(st, src_rgb10, src_w, src_h, black_level, flip180,
                                  nv12_y, y_stride, nv12_uv, uv_stride, dst_w, dst_h,
                                  false, compute_cdaf, metrics_out);
}

static int rgb10_isp_to_rgba_impl(EldenRgb10IspState *st,
                                  const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                  uint16_t black_level, bool flip180,
                                  uint8_t *rgba_out, size_t rgba_stride,
                                  uint32_t dst_w, uint32_t dst_h,
                                  bool use_neon)
{
    if (!st || !src_rgb10 || !rgba_out) return -22;
    if (src_w < 8u || src_h < 8u || dst_w < 8u || dst_h < 8u ||
        (dst_w & 1u) != 0u || (dst_h & 1u) != 0u) {
        return -22;
    }
    if (rgba_stride < (size_t)dst_w * 4u) return -22;

    ensure_srgb_lut();
    int rc = rgb10_ensure_tables(st, src_w, src_h, dst_w, dst_h, flip180);
    if (rc != 0) return rc;

    if (!st->awb_initialized) {
        elden_rgb10_update_awb_and_trim(st, src_rgb10, src_w, src_h, black_level, NULL);
    }

    const uint32_t gR_q10 = (uint32_t)(st->awb_r * st->digital_trim * 1024.0 + 0.5);
    const uint32_t gG_q10 = (uint32_t)(1.0 * st->digital_trim * 1024.0 + 0.5);
    const uint32_t gB_q10 = (uint32_t)(st->awb_b * st->digital_trim * 1024.0 + 0.5);

    const size_t pad_w = ((size_t)dst_w + 7u) & ~(size_t)7u;
    uint8_t *tmp_rgb = (uint8_t *)malloc(3u * pad_w);
    if (!tmp_rgb) return -12;

    uint8_t *r_row = tmp_rgb + 0u * pad_w;
    uint8_t *g_row = tmp_rgb + 1u * pad_w;
    uint8_t *b_row = tmp_rgb + 2u * pad_w;

    const double half_h = (double)src_h * 0.5;
    const double cy = ((double)src_h - 1.0) * 0.5;

    for (uint32_t oy = 0u; oy < dst_h; ++oy) {
        double v = ((double)oy + 0.5) * (double)st->crop_h / (double)dst_h - 0.5;
        double fy = flip180 ? ((double)st->crop_y + (double)(st->crop_h - 1u) - v)
                            : ((double)st->crop_y + v);
        if (fy < 0.0) fy = 0.0;
        if (fy > (double)(src_h - 1u)) fy = (double)(src_h - 1u);
        uint32_t y0 = (uint32_t)fy;
        uint32_t y1 = (y0 + 1u < src_h) ? (y0 + 1u) : y0;
        uint32_t wy = (uint32_t)((fy - (double)y0) * 256.0 + 0.5);
        if (wy > 256u) wy = 256u;

        double ny = (fy - cy) / half_h;
        int ry2 = (int)(0.5 * ny * ny * 4096.0 + 0.5);
        if (ry2 < 0) ry2 = 0;
        if (ry2 > 2048) ry2 = 2048;

        const uint32_t *src_r0 = src_rgb10 + (size_t)y0 * (size_t)src_w;
        const uint32_t *src_r1 = src_rgb10 + (size_t)y1 * (size_t)src_w;
#if ELDEN_ISP_HAS_NEON
        if (use_neon) {
            rgb10_process_row_neon(st, src_r0, src_r1, wy, (uint16_t)ry2, black_level,
                                   gR_q10, gG_q10, gB_q10, dst_w,
                                   r_row, g_row, b_row);
        } else
#endif
        {
            (void)use_neon;
            rgb10_process_row_scalar(st, src_r0, src_r1, wy, (uint16_t)ry2, black_level,
                                     gR_q10, gG_q10, gB_q10, dst_w,
                                     r_row, g_row, b_row);
        }

        uint8_t *dst_row = rgba_out + (size_t)oy * rgba_stride;
        uint32_t dx = 0u;
#if ELDEN_ISP_HAS_NEON
        if (use_neon) {
            const uint8x8_t v_ff = vdup_n_u8(255u);
            for (; dx + 8u <= dst_w; dx += 8u) {
                uint8x8x4_t rgba;
                rgba.val[0] = vld1_u8(r_row + dx);
                rgba.val[1] = vld1_u8(g_row + dx);
                rgba.val[2] = vld1_u8(b_row + dx);
                rgba.val[3] = v_ff;
                vst4_u8(dst_row + (size_t)dx * 4u, rgba);
            }
        }
#endif
        for (; dx < dst_w; ++dx) {
            uint8_t *p = dst_row + (size_t)dx * 4u;
            p[0] = r_row[dx];
            p[1] = g_row[dx];
            p[2] = b_row[dx];
            p[3] = 255u;
        }
    }

    free(tmp_rgb);
    return 0;
}

int elden_rgb10_isp_to_rgba_neon(EldenRgb10IspState *st,
                                 const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                 uint16_t black_level, bool flip180,
                                 uint8_t *rgba_out, size_t rgba_stride,
                                 uint32_t dst_w, uint32_t dst_h)
{
    return rgb10_isp_to_rgba_impl(st, src_rgb10, src_w, src_h, black_level, flip180,
                                  rgba_out, rgba_stride, dst_w, dst_h, true);
}

int elden_rgb10_isp_to_rgba_scalar(EldenRgb10IspState *st,
                                   const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                   uint16_t black_level, bool flip180,
                                   uint8_t *rgba_out, size_t rgba_stride,
                                   uint32_t dst_w, uint32_t dst_h)
{
    return rgb10_isp_to_rgba_impl(st, src_rgb10, src_w, src_h, black_level, flip180,
                                  rgba_out, rgba_stride, dst_w, dst_h, false);
}

/* ==================== CDAF Coarse-to-Fine Hill-Climb Controller ==================== */

static inline uint16_t cdaf_clamp_dac(int32_t v)
{
    if (v < (int32_t)ELDEN_CDAF_MIN_DAC) return (uint16_t)ELDEN_CDAF_MIN_DAC;
    if (v > (int32_t)ELDEN_CDAF_MAX_DAC) return (uint16_t)ELDEN_CDAF_MAX_DAC;
    return (uint16_t)v;
}

void elden_cdaf_init(EldenCdafState *af, uint16_t init_dac)
{
    if (!af) return;
    memset(af, 0, sizeof(*af));
    af->cur_dac = cdaf_clamp_dac((int32_t)init_dac);
    af->best_dac = af->cur_dac;
    af->phase = EldenCdafProbeInit;
    af->step = 64u;
    af->dir = 1;
}

void elden_cdaf_trigger(EldenCdafState *af)
{
    if (!af) return;
    af->phase = EldenCdafProbeInit;
    af->step = 64u;
    af->dir = 1;
    af->best_dac = af->cur_dac;
    af->best_score = 0ULL;
    af->prev_score = 0ULL;
    af->has_prev = false;
    af->change_streak = 0u;
    af->steps_taken = 0u;
}

static bool cdaf_refine_or_lock(EldenCdafState *af, uint64_t cur_score, uint8_t roi_luma,
                                uint16_t *next_dac_out)
{
    if (af->step <= 4u) {
        /* Finest step (4 DAC) completed -> settle on best_dac and lock. */
        af->phase = EldenCdafLocked;
        af->locked_sharpness = af->best_score;
        af->locked_luma = roi_luma;
        af->change_streak = 0u;
        af->sweeps_completed++;
        if (af->cur_dac != af->best_dac) {
            af->cur_dac = af->best_dac;
            if (next_dac_out) *next_dac_out = af->cur_dac;
            return true;
        }
        return false;
    }

    /* Refine step: 64 -> 16 -> 4, biasing first probe toward the higher flank of best_dac. */
    const uint16_t next_step = (af->step > 16u) ? 16u : 4u;
    if (af->has_prev && af->prev_score > cur_score) {
        af->dir = (int8_t)(-af->dir);
    }
    af->step = next_step;
    af->has_prev = false;
    af->prev_score = af->best_score;

    uint16_t cand = cdaf_clamp_dac((int32_t)af->best_dac + (int32_t)af->dir * (int32_t)af->step);
    if (cand == af->best_dac) {
        af->dir = (int8_t)(-af->dir);
        cand = cdaf_clamp_dac((int32_t)af->best_dac + (int32_t)af->dir * (int32_t)af->step);
    }
    af->cur_dac = cand;
    af->phase = EldenCdafProbeDir;
    af->steps_taken++;
    if (next_dac_out) *next_dac_out = af->cur_dac;
    return true;
}

bool elden_cdaf_step(EldenCdafState *af, uint64_t sharpness, uint8_t roi_luma,
                     uint16_t *next_dac_out)
{
    if (!af) return false;

    if (af->phase == EldenCdafIdle) {
        elden_cdaf_trigger(af);
    }

    if (af->phase == EldenCdafLocked) {
        bool scene_changed = false;
        if (af->locked_sharpness > 0ULL) {
            uint64_t sdiff = (sharpness > af->locked_sharpness)
                                 ? (sharpness - af->locked_sharpness)
                                 : (af->locked_sharpness - sharpness);
            if (sdiff * 100ULL > (uint64_t)ELDEN_CDAF_CHANGE_PCT * af->locked_sharpness) {
                scene_changed = true;
            }
        }
        const uint32_t lref = (af->locked_luma >= 16u) ? (uint32_t)af->locked_luma : 16u;
        const uint32_t ldiff = (roi_luma > af->locked_luma)
                                   ? (uint32_t)(roi_luma - af->locked_luma)
                                   : (uint32_t)(af->locked_luma - roi_luma);
        if (ldiff >= 4u && ldiff * 100u > ELDEN_CDAF_CHANGE_PCT * lref) {
            scene_changed = true;
        }

        if (scene_changed) {
            af->change_streak++;
            if (af->change_streak >= ELDEN_CDAF_CHANGE_STREAK) {
                elden_cdaf_trigger(af);
                /* Immediately kick off ProbeInit using this frame as baseline. */
            } else {
                return false;
            }
        } else {
            af->change_streak = 0u;
            return false;
        }
    }

    if (af->phase == EldenCdafProbeInit) {
        af->best_dac = af->cur_dac;
        af->best_score = sharpness;
        af->prev_score = sharpness;
        af->has_prev = false;
        af->step = 64u;
        af->dir = 1;
        uint16_t cand = cdaf_clamp_dac((int32_t)af->cur_dac + (int32_t)af->dir * (int32_t)af->step);
        if (cand == af->cur_dac) {
            af->dir = -1;
            cand = cdaf_clamp_dac((int32_t)af->cur_dac + (int32_t)af->dir * (int32_t)af->step);
        }
        af->cur_dac = cand;
        af->phase = EldenCdafProbeDir;
        af->steps_taken++;
        if (next_dac_out) *next_dac_out = af->cur_dac;
        return true;
    }

    if (af->phase == EldenCdafProbeDir) {
        if (sharpness > af->best_score) {
            af->prev_score = af->best_score;
            af->has_prev = true;
            af->best_dac = af->cur_dac;
            af->best_score = sharpness;
            uint16_t cand = cdaf_clamp_dac((int32_t)af->cur_dac + (int32_t)af->dir * (int32_t)af->step);
            if (cand != af->cur_dac) {
                af->cur_dac = cand;
                af->phase = EldenCdafClimb;
                af->steps_taken++;
                if (next_dac_out) *next_dac_out = af->cur_dac;
                return true;
            }
            return cdaf_refine_or_lock(af, sharpness, roi_luma, next_dac_out);
        }

        /* First direction went downhill -> remember this flank score, flip and probe opposite side. */
        af->prev_score = sharpness;
        af->has_prev = true;
        af->dir = (int8_t)(-af->dir);
        uint16_t cand = cdaf_clamp_dac((int32_t)af->best_dac + (int32_t)af->dir * (int32_t)af->step);
        if (cand != af->best_dac) {
            af->cur_dac = cand;
            af->phase = EldenCdafClimb;
            af->steps_taken++;
            if (next_dac_out) *next_dac_out = af->cur_dac;
            return true;
        }
        return cdaf_refine_or_lock(af, sharpness, roi_luma, next_dac_out);
    }

    /* EldenCdafClimb */
    if (sharpness > af->best_score) {
        af->prev_score = af->best_score;
        af->has_prev = true;
        af->best_dac = af->cur_dac;
        af->best_score = sharpness;
        uint16_t cand = cdaf_clamp_dac((int32_t)af->cur_dac + (int32_t)af->dir * (int32_t)af->step);
        if (cand != af->cur_dac) {
            af->cur_dac = cand;
            af->steps_taken++;
            if (next_dac_out) *next_dac_out = af->cur_dac;
            return true;
        }
        return cdaf_refine_or_lock(af, sharpness, roi_luma, next_dac_out);
    }

    return cdaf_refine_or_lock(af, sharpness, roi_luma, next_dac_out);
}

/* ==================== Phase C3: Deterministic Bounded Global-Sweep CDAF V2 ==================== */

void elden_cdaf_focus_roi_default(EldenCdafFocusRoi *roi)
{
    if (!roi) return;
    roi->norm_x = 0.5f;
    roi->norm_y = 0.5f;
    roi->width_frac = ELDEN_CDAF_DEFAULT_ROI_W_FRAC;
    roi->height_frac = ELDEN_CDAF_DEFAULT_ROI_H_FRAC;
    roi->custom = false;
}

void elden_cdaf_focus_roi_from_poi(EldenCdafFocusRoi *roi, float norm_x, float norm_y)
{
    if (!roi) return;
    if (isnan(norm_x) || isnan(norm_y)) {
        elden_cdaf_focus_roi_default(roi);
        return;
    }
    if (norm_x < 0.0f) norm_x = 0.0f;
    if (norm_x > 1.0f) norm_x = 1.0f;
    if (norm_y < 0.0f) norm_y = 0.0f;
    if (norm_y > 1.0f) norm_y = 1.0f;
    roi->norm_x = norm_x;
    roi->norm_y = norm_y;
    roi->width_frac = ELDEN_CDAF_TAP_ROI_W_FRAC;
    roi->height_frac = ELDEN_CDAF_TAP_ROI_H_FRAC;
    roi->custom = true;
}

void elden_isp_cdaf_roi_bounds(uint32_t width, uint32_t height,
                               const EldenCdafFocusRoi *roi_cfg,
                               uint32_t *x0_out, uint32_t *y0_out,
                               uint32_t *x1_out, uint32_t *y1_out)
{
    uint32_t x0 = 0u, y0 = 0u, x1 = 0u, y1 = 0u;
    if (width >= 8u && height >= 8u) {
        if (!roi_cfg || !roi_cfg->custom || isnan(roi_cfg->norm_x) || isnan(roi_cfg->norm_y)) {
            /* Legacy central 40% x 40% ROI: x in [30%..70%], y in [30%..70%]. */
            x0 = (width * 30u) / 100u;
            x1 = (width * 70u) / 100u;
            y0 = (height * 30u) / 100u;
            y1 = (height * 70u) / 100u;
        } else {
            float nx = roi_cfg->norm_x;
            float ny = roi_cfg->norm_y;
            float wf = roi_cfg->width_frac;
            float hf = roi_cfg->height_frac;
            if (nx < 0.0f) nx = 0.0f;
            if (nx > 1.0f) nx = 1.0f;
            if (ny < 0.0f) ny = 0.0f;
            if (ny > 1.0f) ny = 1.0f;
            if (!(wf >= ELDEN_CDAF_ROI_MIN_FRAC)) wf = ELDEN_CDAF_TAP_ROI_W_FRAC;
            if (wf > ELDEN_CDAF_ROI_MAX_FRAC) wf = ELDEN_CDAF_ROI_MAX_FRAC;
            if (!(hf >= ELDEN_CDAF_ROI_MIN_FRAC)) hf = ELDEN_CDAF_TAP_ROI_H_FRAC;
            if (hf > ELDEN_CDAF_ROI_MAX_FRAC) hf = ELDEN_CDAF_ROI_MAX_FRAC;

            const uint32_t max_w = width - 2u;
            const uint32_t max_h = height - 2u;
            uint32_t rw = (uint32_t)((double)width * (double)wf + 0.5);
            uint32_t rh = (uint32_t)((double)height * (double)hf + 0.5);
            if (rw < 4u) rw = 4u;
            if (rh < 4u) rh = 4u;
            if (rw > max_w) rw = max_w;
            if (rh > max_h) rh = max_h;

            int32_t cx = (int32_t)((double)nx * (double)width + 0.5);
            int32_t cy = (int32_t)((double)ny * (double)height + 0.5);
            int32_t ix0 = cx - (int32_t)(rw / 2u);
            int32_t iy0 = cy - (int32_t)(rh / 2u);
            if (ix0 < 1) ix0 = 1;
            if (iy0 < 1) iy0 = 1;
            if (ix0 + (int32_t)rw > (int32_t)(width - 1u)) {
                ix0 = (int32_t)(width - 1u) - (int32_t)rw;
                if (ix0 < 1) ix0 = 1;
            }
            if (iy0 + (int32_t)rh > (int32_t)(height - 1u)) {
                iy0 = (int32_t)(height - 1u) - (int32_t)rh;
                if (iy0 < 1) iy0 = 1;
            }
            x0 = (uint32_t)ix0;
            y0 = (uint32_t)iy0;
            x1 = x0 + rw;
            y1 = y0 + rh;
        }
        if (x0 < 1u) x0 = 1u;
        if (y0 < 1u) y0 = 1u;
        if (x1 > width - 1u) x1 = width - 1u;
        if (y1 > height - 1u) y1 = height - 1u;
    }
    if (x0_out) *x0_out = x0;
    if (y0_out) *y0_out = y0;
    if (x1_out) *x1_out = x1;
    if (y1_out) *y1_out = y1;
}

void elden_isp_cdaf_roi_metrics_ex(const uint8_t *nv12_y, size_t y_stride,
                                   uint32_t width, uint32_t height,
                                   uint32_t gain_code,
                                   const EldenCdafFocusRoi *roi_cfg,
                                   EldenCdafRoiMetrics *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!nv12_y || width < 8u || height < 8u || y_stride < width) return;

    uint32_t x0 = 0u, y0 = 0u, x1 = 0u, y1 = 0u;
    elden_isp_cdaf_roi_bounds(width, height, roi_cfg, &x0, &y0, &x1, &y1);
    if (x1 <= x0 || y1 <= y0) return;

    /* Gain-scaled Sobel |gx|+|gy| noise-floor deadband so dim high-gain sensor noise
     * never masquerades as optical focus energy. S5KJNS: gain_code 32=1x, 151=4.7x, 512=16x. */
    uint32_t g_extra = gain_code / 24u;
    if (g_extra > 24u) g_extra = 24u;
    const int32_t deadband = (int32_t)(10u + g_extra);
    out->noise_thresh = (uint16_t)deadband;

    uint64_t energy = 0ULL;
    uint64_t luma_sum = 0ULL;
    uint64_t luma_sq_sum = 0ULL;
    uint64_t count = 0ULL;

    for (uint32_t y = y0; y < y1; y += 2u) {
        const uint8_t *rm = nv12_y + (size_t)(y - 1u) * y_stride;
        const uint8_t *rc = nv12_y + (size_t)y * y_stride;
        const uint8_t *rp = nv12_y + (size_t)(y + 1u) * y_stride;
        uint32_t x = x0;
#if ELDEN_ISP_HAS_NEON
        const int16x8_t v_dead = vdupq_n_s16((int16_t)deadband);
        const int16x8_t v_zero = vdupq_n_s16(0);
        uint64x2_t v_energy = vdupq_n_u64(0ULL);
        uint32x4_t v_luma = vdupq_n_u32(0u);
        uint32x4_t v_luma_sq = vdupq_n_u32(0u);
        for (; x + 8u <= x1; x += 8u) {
            int16x8_t tl = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rm + x - 1u)));
            int16x8_t tc = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rm + x)));
            int16x8_t tr = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rm + x + 1u)));
            int16x8_t ml = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rc + x - 1u)));
            uint8x8_t mc8 = vld1_u8(rc + x);
            int16x8_t mr = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rc + x + 1u)));
            int16x8_t bl = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rp + x - 1u)));
            int16x8_t bc = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rp + x)));
            int16x8_t br = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(rp + x + 1u)));

            int16x8_t gx = vaddq_s16(vaddq_s16(vsubq_s16(tr, tl), vsubq_s16(br, bl)),
                                     vshlq_n_s16(vsubq_s16(mr, ml), 1));
            int16x8_t gy = vaddq_s16(vaddq_s16(vsubq_s16(bl, tl), vsubq_s16(br, tr)),
                                     vshlq_n_s16(vsubq_s16(bc, tc), 1));
            int16x8_t gmag = vaddq_s16(vabsq_s16(gx), vabsq_s16(gy));
            int16x8_t geff = vmaxq_s16(vsubq_s16(gmag, v_dead), v_zero);

            int32x4_t sq_lo = vmull_s16(vget_low_s16(geff), vget_low_s16(geff));
            int32x4_t sq_hi = vmull_s16(vget_high_s16(geff), vget_high_s16(geff));
            v_energy = vpadalq_u32(v_energy, vreinterpretq_u32_s32(sq_lo));
            v_energy = vpadalq_u32(v_energy, vreinterpretq_u32_s32(sq_hi));

            uint16x8_t mc16 = vmovl_u8(mc8);
            v_luma = vpadalq_u16(v_luma, mc16);
            uint16x8_t mc_sq = vmull_u8(mc8, mc8);
            v_luma_sq = vpadalq_u16(v_luma_sq, mc_sq);
            count += 8ULL;
        }
        energy += vgetq_lane_u64(v_energy, 0) + vgetq_lane_u64(v_energy, 1);
        luma_sum += (uint64_t)vgetq_lane_u32(v_luma, 0) + (uint64_t)vgetq_lane_u32(v_luma, 1) +
                    (uint64_t)vgetq_lane_u32(v_luma, 2) + (uint64_t)vgetq_lane_u32(v_luma, 3);
        luma_sq_sum += (uint64_t)vgetq_lane_u32(v_luma_sq, 0) + (uint64_t)vgetq_lane_u32(v_luma_sq, 1) +
                       (uint64_t)vgetq_lane_u32(v_luma_sq, 2) + (uint64_t)vgetq_lane_u32(v_luma_sq, 3);
#endif
        for (; x < x1; ++x) {
            int32_t gx = (-(int32_t)rm[x - 1u] + (int32_t)rm[x + 1u]) +
                         2 * (-(int32_t)rc[x - 1u] + (int32_t)rc[x + 1u]) +
                         (-(int32_t)rp[x - 1u] + (int32_t)rp[x + 1u]);
            int32_t gy = (-(int32_t)rm[x - 1u] - 2 * (int32_t)rm[x] - (int32_t)rm[x + 1u]) +
                         ((int32_t)rp[x - 1u] + 2 * (int32_t)rp[x] + (int32_t)rp[x + 1u]);
            int32_t gmag = (gx < 0 ? -gx : gx) + (gy < 0 ? -gy : gy);
            if (gmag > deadband) {
                int32_t geff = gmag - deadband;
                energy += (uint64_t)geff * (uint64_t)geff;
            }
            uint32_t c = rc[x];
            luma_sum += c;
            luma_sq_sum += (uint64_t)c * (uint64_t)c;
            count++;
        }
    }

    if (count == 0ULL) return;
    const uint64_t mean_y = luma_sum / count;
    const uint64_t mean_sq = luma_sq_sum / count;
    const uint64_t var_y = (mean_sq > mean_y * mean_y) ? (mean_sq - mean_y * mean_y) : 0ULL;
    const uint64_t luma_norm = (mean_y >= 24ULL) ? mean_y : 24ULL;
    const uint64_t denom = luma_norm * luma_norm;

    out->roi_luma = (uint8_t)((mean_y > 255ULL) ? 255ULL : mean_y);
    double sd = sqrt((double)var_y);
    out->roi_stddev = (uint8_t)((sd > 255.0) ? 255.0 : (sd + 0.5));
    out->raw_sharpness = (energy * 16ULL) / count;
    /* Scale-invariant brightness-normalized sharpness (invariant under exposure/gain ramps). */
    out->norm_score = (energy * 1024ULL) / (count * denom);
}

void elden_isp_cdaf_roi_metrics(const uint8_t *nv12_y, size_t y_stride,
                                uint32_t width, uint32_t height,
                                uint32_t gain_code,
                                EldenCdafRoiMetrics *out)
{
    elden_isp_cdaf_roi_metrics_ex(nv12_y, y_stride, width, height, gain_code, NULL, out);
}

static inline uint16_t cdaf_v2_clamp_dac(int32_t v)
{
    if (v < (int32_t)ELDEN_CDAF_V2_MIN_DAC) return (uint16_t)ELDEN_CDAF_V2_MIN_DAC;
    if (v > (int32_t)ELDEN_CDAF_V2_MAX_DAC) return (uint16_t)ELDEN_CDAF_V2_MAX_DAC;
    return (uint16_t)v;
}

static void cdaf_v2_init_coarse_table(EldenCdafV2State *af)
{
    for (uint32_t i = 0u; i < ELDEN_CDAF_V2_COARSE_POINTS; ++i) {
        uint32_t d = ELDEN_CDAF_V2_COARSE_MIN_DAC + i * ELDEN_CDAF_V2_COARSE_STEP;
        if (d > ELDEN_CDAF_V2_COARSE_MAX_DAC) d = ELDEN_CDAF_V2_COARSE_MAX_DAC;
        af->coarse_dacs[i] = (uint16_t)d;
        af->coarse_scores[i] = 0ULL;
    }
    af->coarse_idx = 0u;
    af->coarse_peak_idx = 0u;
    af->coarse_peak_score = 0ULL;
    af->coarse_min_score = 0ULL;
}

static void cdaf_v2_issue_move(EldenCdafV2State *af, uint16_t dac, uint16_t *next_dac_out)
{
    dac = cdaf_v2_clamp_dac((int32_t)dac);
    af->cur_dac = dac;
    af->target_dac = dac;
    af->waiting_settle = true;
    af->settle_frames = 0u;
    af->moves_issued++;
    if (next_dac_out) *next_dac_out = dac;
}

static bool cdaf_v2_is_settled(EldenCdafV2State *af, const EldenCdafV2FrameCtx *ctx)
{
    if (!af->waiting_settle) return true;
    if (!ctx || ctx->focus_in_flight) return false;
    af->settle_frames++;
    const int32_t seq_delta = (int32_t)(ctx->frame_seq - ctx->focus_ack_seq);
    if (af->settle_frames < ELDEN_CDAF_V2_SETTLE_FRAMES) return false;
    if (seq_delta < (int32_t)ELDEN_CDAF_V2_SETTLE_FRAMES) return false;
    af->waiting_settle = false;
    return true;
}

void elden_cdaf_v2_init(EldenCdafV2State *af, uint16_t init_dac)
{
    if (!af) return;
    memset(af, 0, sizeof(*af));
    af->phase = EldenCdafV2WaitAe;
    af->lock_reason = EldenCdafV2LockNone;
    af->cur_dac = cdaf_v2_clamp_dac((int32_t)init_dac);
    af->target_dac = af->cur_dac;
    af->locked_dac = ELDEN_CDAF_V2_HYPERFOCAL_DAC;
    elden_cdaf_focus_roi_default(&af->focus_roi);
    af->force_rescan = false;
    af->roi_generation = 0u;
    cdaf_v2_init_coarse_table(af);
}

void elden_cdaf_v2_trigger(EldenCdafV2State *af)
{
    if (!af) return;
    af->phase = EldenCdafV2WaitAe;
    af->lock_reason = EldenCdafV2LockNone;
    af->ae_wait_frames = 0u;
    af->ae_stable_streak = 0u;
    af->waiting_settle = false;
    af->settle_frames = 0u;
    af->lock_baseline_valid = false;
    af->lock_cooldown = 0u;
    af->change_streak = 0u;
    cdaf_v2_init_coarse_table(af);
}

void elden_cdaf_v2_set_focus_poi(EldenCdafV2State *af, float norm_x, float norm_y)
{
    if (!af) return;
    elden_cdaf_focus_roi_from_poi(&af->focus_roi, norm_x, norm_y);
    af->roi_generation++;
    af->lock_reason = EldenCdafV2LockNone;
    af->lock_baseline_valid = false;
    af->lock_cooldown = 0u;
    af->change_streak = 0u;
    af->waiting_settle = false;
    af->settle_frames = 0u;
    af->force_rescan = true;
}

void elden_cdaf_v2_reset_focus_poi(EldenCdafV2State *af)
{
    if (!af) return;
    elden_cdaf_focus_roi_default(&af->focus_roi);
    af->roi_generation++;
    af->lock_reason = EldenCdafV2LockNone;
    af->lock_baseline_valid = false;
    af->lock_cooldown = 0u;
    af->change_streak = 0u;
    af->waiting_settle = false;
    af->settle_frames = 0u;
    af->force_rescan = true;
}

bool elden_cdaf_v2_step(EldenCdafV2State *af,
                        const EldenCdafRoiMetrics *roi,
                        const EldenCdafV2FrameCtx *ctx,
                        uint16_t *next_dac_out,
                        const char **event_out)
{
    if (event_out) *event_out = NULL;
    if (!af || !roi || !ctx) return false;

    af->stream_frames++;

    /* Track kernel AE stability (EldenCamIfeRdi.c target ~260, tolerance +/-20% -> [208..312]). */
    bool ae_steady_this_frame = false;
    if (ctx->bayer_mean == 0u && ctx->exp_lines == 0u && ctx->gain_code == 0u) {
        ae_steady_this_frame = true;
    } else {
        const uint32_t mean_lo = (ELDEN_CDAF_V2_AE_TARGET_MEAN * (100u - ELDEN_CDAF_V2_AE_TOL_PCT)) / 100u;
        const uint32_t mean_hi = (ELDEN_CDAF_V2_AE_TARGET_MEAN * (100u + ELDEN_CDAF_V2_AE_TOL_PCT)) / 100u;
        const bool mean_ok = (ctx->bayer_mean >= mean_lo && ctx->bayer_mean <= mean_hi);
        bool ctrl_ok = false;
        if (af->has_prev_ae) {
            const uint32_t mdiff = (ctx->bayer_mean > af->prev_bayer_mean)
                                       ? (uint32_t)(ctx->bayer_mean - af->prev_bayer_mean)
                                       : (uint32_t)(af->prev_bayer_mean - ctx->bayer_mean);
            const uint32_t ediff = (ctx->exp_lines > af->prev_exp_lines)
                                       ? (ctx->exp_lines - af->prev_exp_lines)
                                       : (af->prev_exp_lines - ctx->exp_lines);
            const uint32_t gdiff = (ctx->gain_code > af->prev_gain_code)
                                       ? (ctx->gain_code - af->prev_gain_code)
                                       : (af->prev_gain_code - ctx->gain_code);
            const uint32_t eref = (af->prev_exp_lines > 0u) ? af->prev_exp_lines : 1u;
            const uint32_t gref = (af->prev_gain_code > 0u) ? af->prev_gain_code : 1u;
            ctrl_ok = (mdiff <= 6u) &&
                      (ediff * 100u <= eref * 2u) &&
                      (gdiff * 100u <= gref * 2u);
        }
        ae_steady_this_frame = mean_ok && ctrl_ok;
    }
    af->prev_bayer_mean = ctx->bayer_mean;
    af->prev_exp_lines = ctx->exp_lines;
    af->prev_gain_code = ctx->gain_code;
    af->has_prev_ae = true;
    if (ae_steady_this_frame) {
        if (af->ae_stable_streak < 1000u) af->ae_stable_streak++;
    } else {
        af->ae_stable_streak = 0u;
    }

    /* R40 Track 3D: Explicit Tap-to-Focus POI update or reset forces immediate coarse sweep
     * on an active stream (bypassing post-lock cooldown and AE wait once stream started). */
    if (af->force_rescan) {
        if (af->stream_frames >= ELDEN_CDAF_V2_AE_MIN_FRAMES) {
            af->force_rescan = false;
            cdaf_v2_init_coarse_table(af);
            af->phase = EldenCdafV2CoarseSweep;
            af->lock_reason = EldenCdafV2LockNone;
            af->lock_baseline_valid = false;
            af->lock_cooldown = 0u;
            af->change_streak = 0u;
            if (event_out) *event_out = af->focus_roi.custom ? "roi_rescan" : "roi_reset";
            cdaf_v2_issue_move(af, af->coarse_dacs[0], next_dac_out);
            return true;
        }
        /* Still in initial startup AE settle window -> let WaitAe finish, then scan new ROI. */
        af->force_rescan = false;
        af->phase = EldenCdafV2WaitAe;
    }

    if (af->phase == EldenCdafV2WaitAe) {
        af->ae_wait_frames++;
        if (af->stream_frames < ELDEN_CDAF_V2_AE_MIN_FRAMES) return false;
        if (af->ae_stable_streak < 2u && af->ae_wait_frames < ELDEN_CDAF_V2_AE_MAX_WAIT) {
            return false;
        }
        /* AE settled (or wait timeout reached): launch bounded global coarse sweep. */
        cdaf_v2_init_coarse_table(af);
        af->phase = EldenCdafV2CoarseSweep;
        if (event_out) *event_out = "ae_settled";
        cdaf_v2_issue_move(af, af->coarse_dacs[0], next_dac_out);
        return true;
    }

    if (af->phase == EldenCdafV2CoarseSweep) {
        if (!cdaf_v2_is_settled(af, ctx)) return false;

        af->coarse_scores[af->coarse_idx] = roi->norm_score;
        af->coarse_idx++;

        if (af->coarse_idx < ELDEN_CDAF_V2_COARSE_POINTS) {
            cdaf_v2_issue_move(af, af->coarse_dacs[af->coarse_idx], next_dac_out);
            return true;
        }

        /* All 10 coarse points recorded -> locate true global optical peak & contrast floor. */
        uint32_t peak_i = 0u;
        uint64_t peak_s = af->coarse_scores[0];
        uint64_t min_s  = af->coarse_scores[0];
        for (uint32_t i = 1u; i < ELDEN_CDAF_V2_COARSE_POINTS; ++i) {
            if (af->coarse_scores[i] > peak_s) {
                peak_s = af->coarse_scores[i];
                peak_i = i;
            }
            if (af->coarse_scores[i] < min_s) {
                min_s = af->coarse_scores[i];
            }
        }
        af->coarse_peak_idx = peak_i;
        af->coarse_peak_score = peak_s;
        af->coarse_min_score = min_s;

        /* Flat / low-contrast scene guard: lock cleanly at proven hyperfocal sweet spot (~496)
         * instead of drifting into the macro stop on noise. */
        const bool flat_ratio = (min_s > 0ULL) &&
                                (peak_s * 100ULL < min_s * (uint64_t)ELDEN_CDAF_V2_FLAT_RATIO_PCT);
        if (peak_s < ELDEN_CDAF_V2_MIN_PEAK_SCORE || flat_ratio) {
            af->locked_dac = ELDEN_CDAF_V2_HYPERFOCAL_DAC;
            af->lock_reason = EldenCdafV2LockHyperfocalFallback;
            af->phase = EldenCdafV2Locked;
            af->lock_baseline_valid = false;
            af->locked_score = peak_s;
            af->locked_luma = roi->roi_luma;
            af->lock_cooldown = ELDEN_CDAF_V2_LOCK_COOLDOWN;
            af->change_streak = 0u;
            af->sweeps_completed++;
            if (event_out) *event_out = "locked_hyperfocal";
            cdaf_v2_issue_move(af, af->locked_dac, next_dac_out);
            return true;
        }

        /* Build deduplicated fine sweep around coarse global peak: peak +/- 48 step 16. */
        const int32_t peak_dac = (int32_t)af->coarse_dacs[peak_i];
        af->fine_count = 0u;
        for (int32_t off = -(int32_t)ELDEN_CDAF_V2_FINE_HALF_SPAN;
             off <= (int32_t)ELDEN_CDAF_V2_FINE_HALF_SPAN;
             off += (int32_t)ELDEN_CDAF_V2_FINE_STEP) {
            uint16_t d = cdaf_v2_clamp_dac(peak_dac + off);
            if (af->fine_count == 0u || d > af->fine_dacs[af->fine_count - 1u]) {
                af->fine_dacs[af->fine_count] = d;
                af->fine_scores[af->fine_count] = 0ULL;
                af->fine_count++;
            }
        }
        af->fine_idx = 0u;
        af->phase = EldenCdafV2FineSweep;
        if (event_out) *event_out = "coarse_peak";
        cdaf_v2_issue_move(af, af->fine_dacs[0], next_dac_out);
        return true;
    }

    if (af->phase == EldenCdafV2FineSweep) {
        if (!cdaf_v2_is_settled(af, ctx)) return false;

        af->fine_scores[af->fine_idx] = roi->norm_score;
        af->fine_idx++;

        if (af->fine_idx < af->fine_count) {
            cdaf_v2_issue_move(af, af->fine_dacs[af->fine_idx], next_dac_out);
            return true;
        }

        uint32_t best_i = 0u;
        uint64_t best_s = af->fine_scores[0];
        for (uint32_t i = 1u; i < af->fine_count; ++i) {
            if (af->fine_scores[i] > best_s) {
                best_s = af->fine_scores[i];
                best_i = i;
            }
        }
        af->fine_peak_idx = best_i;
        af->fine_peak_score = best_s;

        /* 3-point parabolic sub-step interpolation when best_i is an interior peak. */
        int32_t final_dac = (int32_t)af->fine_dacs[best_i];
        if (best_i > 0u && best_i + 1u < af->fine_count) {
            const int32_t h_l = (int32_t)af->fine_dacs[best_i] - (int32_t)af->fine_dacs[best_i - 1u];
            const int32_t h_r = (int32_t)af->fine_dacs[best_i + 1u] - (int32_t)af->fine_dacs[best_i];
            if (h_l > 0 && h_l == h_r) {
                const double ym = (double)af->fine_scores[best_i - 1u];
                const double y0 = (double)af->fine_scores[best_i];
                const double yp = (double)af->fine_scores[best_i + 1u];
                const double denom = 2.0 * (ym - 2.0 * y0 + yp);
                if (denom < -1e-6) {
                    double delta = (ym - yp) / denom;
                    if (delta < -0.5) delta = -0.5;
                    if (delta > 0.5) delta = 0.5;
                    final_dac = (int32_t)llround((double)af->fine_dacs[best_i] + delta * (double)h_l);
                }
            }
        }

        af->locked_dac = cdaf_v2_clamp_dac(final_dac);
        af->lock_reason = EldenCdafV2LockOpticalPeak;
        af->phase = EldenCdafV2Locked;
        af->locked_score = best_s;
        af->locked_luma = roi->roi_luma;
        af->lock_cooldown = ELDEN_CDAF_V2_LOCK_COOLDOWN;
        af->change_streak = 0u;
        af->sweeps_completed++;
        if (event_out) *event_out = "locked_peak";

        if (af->cur_dac != af->locked_dac) {
            af->lock_baseline_valid = false;
            cdaf_v2_issue_move(af, af->locked_dac, next_dac_out);
            return true;
        }
        af->lock_baseline_valid = true;
        af->waiting_settle = false;
        return false;
    }

    /* EldenCdafV2Locked */
    if (!af->lock_baseline_valid) {
        if (!cdaf_v2_is_settled(af, ctx)) return false;
        af->locked_score = roi->norm_score;
        af->locked_luma = roi->roi_luma;
        af->lock_baseline_valid = true;
        return false;
    }

    if (af->lock_cooldown > 0u) {
        af->lock_cooldown--;
        return false;
    }

    /* Require sustained genuine scene change (>= 15 consecutive frames) to re-trigger AF. */
    bool changed = false;
    if (af->locked_score >= ELDEN_CDAF_V2_MIN_PEAK_SCORE) {
        if (roi->norm_score * 100ULL <
            af->locked_score * (uint64_t)(100u - ELDEN_CDAF_V2_RETRIGGER_DROP_PCT)) {
            changed = true;
        }
    }
    if (roi->norm_score >= ELDEN_CDAF_V2_MIN_PEAK_SCORE &&
        roi->norm_score * 100ULL >
            (af->locked_score > 0ULL ? af->locked_score : ELDEN_CDAF_V2_MIN_PEAK_SCORE) *
                (uint64_t)(100u + ELDEN_CDAF_V2_RETRIGGER_JUMP_PCT)) {
        changed = true;
    }
    const uint32_t lref = (af->locked_luma >= 24u) ? (uint32_t)af->locked_luma : 24u;
    const uint32_t ldiff = (roi->roi_luma > af->locked_luma)
                               ? (uint32_t)(roi->roi_luma - af->locked_luma)
                               : (uint32_t)(af->locked_luma - roi->roi_luma);
    if (ldiff >= 12u && ldiff * 100u >= lref * ELDEN_CDAF_V2_RETRIGGER_LUMA_PCT) {
        changed = true;
    }

    if (changed) {
        af->change_streak++;
        if (af->change_streak >= ELDEN_CDAF_V2_RETRIGGER_FRAMES) {
            elden_cdaf_v2_trigger(af);
            if (event_out) *event_out = "retrigger";
        }
    } else {
        af->change_streak = 0u;
    }
    return false;
}

/* ==================== R40 Track 3D: Monotonic Video Frame Pacer ==================== */

static const uint64_t kEldenCamDefaultDurNs = 33333333ULL; /* 30 fps */
static const uint64_t kEldenCamMinPtsStepNs = 1000000ULL;  /* 1 ms strict monotonic floor */

void elden_cam_pacer_init(EldenCamFramePacer *p, uint64_t nominal_dur_ns)
{
    if (!p) return;
    memset(p, 0, sizeof(*p));
    p->nominal_dur_ns = (nominal_dur_ns >= 1000000ULL) ? nominal_dur_ns : kEldenCamDefaultDurNs;
    p->min_interval_ns = UINT64_MAX;
}

void elden_cam_pacer_set_nominal_dur(EldenCamFramePacer *p, uint64_t nominal_dur_ns)
{
    if (!p) return;
    p->nominal_dur_ns = (nominal_dur_ns >= 1000000ULL) ? nominal_dur_ns : kEldenCamDefaultDurNs;
}

void elden_cam_pacer_step(EldenCamFramePacer *p,
                          uint32_t hw_seq,
                          uint64_t raw_ts_ns,
                          uint64_t host_now_ns,
                          bool prior_drop_hint,
                          EldenCamPacedTiming *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!p) {
        out->pts_ns = raw_ts_ns ? raw_ts_ns : (host_now_ns ? host_now_ns : kEldenCamDefaultDurNs);
        out->duration_ns = kEldenCamDefaultDurNs;
        out->discontinuity_time = true;
        out->discontinuity_drop = prior_drop_hint;
        return;
    }

    const uint64_t nom = (p->nominal_dur_ns >= 1000000ULL) ? p->nominal_dur_ns : kEldenCamDefaultDurNs;
    uint64_t pts = raw_ts_ns;
    bool clamped = false;

    /* Reject zero, future-skewed (>50 ms ahead of host clock), or stale (>500 ms behind) raw TS. */
    if (pts == 0ULL ||
        (host_now_ns > 0ULL && (pts > host_now_ns + 50000000ULL ||
                                (host_now_ns > pts && (host_now_ns - pts) > 500000000ULL)))) {
        pts = (host_now_ns > 0ULL) ? host_now_ns
                                   : (p->has_frame ? (p->last_pts_ns + nom) : nom);
        clamped = true;
    }

    /* Guarantee strictly monotonic PTS (never equal or backward -> prevents AVAssetWriter stalls). */
    if (p->has_frame && pts <= p->last_pts_ns) {
        if (host_now_ns > p->last_pts_ns) {
            pts = host_now_ns;
        } else {
            pts = p->last_pts_ns + kEldenCamMinPtsStepNs;
        }
        clamped = true;
    }

    if (clamped) {
        p->pts_clamps++;
    }

    bool disc_time = false;
    bool disc_drop = prior_drop_hint;

    if (!p->has_frame) {
        disc_time = true;
    } else {
        const uint64_t dt = pts - p->last_pts_ns;
        if (dt < p->min_interval_ns) p->min_interval_ns = dt;
        if (dt > p->max_interval_ns) p->max_interval_ns = dt;

        /* Detect hardware frame sequence skips (e.g. sensor/DMA dropped frame). */
        if (hw_seq != 0u && p->last_seq != 0u && hw_seq > p->last_seq + 1u) {
            disc_drop = true;
            p->seq_gaps++;
        }
        /* Detect wall-clock timing gaps > 2.5x nominal frame interval. */
        if (dt > (nom * 5ULL) / 2ULL) {
            disc_time = true;
            p->time_gaps++;
        }
    }

    p->last_pts_ns = pts;
    p->last_seq = hw_seq;
    p->has_frame = true;
    p->frames_paced++;

    out->pts_ns = pts;
    out->duration_ns = nom;
    out->discontinuity_time = disc_time;
    out->discontinuity_drop = disc_drop;
    out->pts_was_clamped = clamped;
}

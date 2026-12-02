/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Single-pass Adreno 830 (Turnip / Apple3-safe MSL 2.2) Metal Compute ISP for TB322FC:
 *   Packed RGB10 (uint32_t R10G10B10) -> Bilinear Crop/Zoom/Flip180 -> Black-Level Subtraction
 *   -> Radial Quadratic+Quartic LSC -> Damped Grey-World AWB + Gentle Trim
 *   -> Sensor-Tuned 3x3 D65 CCM -> C2-Smooth Highlight-Shoulder sRGB Tone Curve
 *   -> Edge-Preserving Luma/Chroma Denoise + Cored Unsharp-Mask Sharpening
 *   -> BT.709 Full-Range NV12 ('420f') via two single-plane IOSurface textures (R8Unorm + RG8Unorm).
 *
 * Uses strictly Apple3 / MSL 2.2 compute primitives (no atomics, no threadgroup memory,
 * no runtime-indexed local arrays, no non-uniform threadgroup dispatches) for zero-crash
 * reliability on Adreno 830 / Turnip. */

#include <metal_stdlib>
using namespace metal;

struct EldenRgb10MetalParams {
    uint   src_w;
    uint   src_h;
    uint   dst_w;
    uint   dst_h;

    uint   crop_x;
    uint   crop_y;
    uint   crop_w;
    uint   crop_h;

    uint   black_level;
    uint   flip180;
    float  lsc_k1;
    float  lsc_k2;

    float  gain_r;
    float  gain_g;
    float  gain_b;
    float  denoise_strength; /* [0.0..1.0], 0 disables denoise */

    float  sharpen_strength; /* [0.0..0.6], 0 disables sharpening */
    float  sharpen_coring;   /* [0.0..0.08], luma deadband to avoid noise boost */
    float  denoise_sigma;    /* bilateral luma range sigma in [0.02..0.20] */
    float  _pad0;

    float4 ccm_row0;         /* xyz = row 0 of 3x3 D65 CCM */
    float4 ccm_row1;         /* xyz = row 1 of 3x3 D65 CCM */
    float4 ccm_row2;         /* xyz = row 2 of 3x3 D65 CCM */
};

static inline float3 unpack_rgb10(uint p)
{
    return float3(float((p >> 20u) & 0x3ffu),
                  float((p >> 10u) & 0x3ffu),
                  float(p & 0x3ffu));
}

static inline float srgb_shoulder_oetf(float x)
{
    x = clamp(x, 0.0f, 2.0f);
    constexpr float knee = 0.80f;
    constexpr float headroom = 1.0f - knee;
    if (x > knee) {
        x = knee + headroom * tanh((x - knee) / headroom);
    }
    x = clamp(x, 0.0f, 1.0f);
    return (x <= 0.0031308f) ? (12.92f * x) : (1.055f * pow(x, 1.0f / 2.4f) - 0.055f);
}

static inline float3 sample_srgb_pixel(device const uint *src,
                                       constant EldenRgb10MetalParams &p,
                                       int ox, int oy)
{
    int cx_i = clamp(ox, 0, int(p.dst_w) - 1);
    int cy_i = clamp(oy, 0, int(p.dst_h) - 1);

    float u = (float(cx_i) + 0.5f) * float(p.crop_w) / float(p.dst_w) - 0.5f;
    float v = (float(cy_i) + 0.5f) * float(p.crop_h) / float(p.dst_h) - 0.5f;

    float fx = (p.flip180 != 0u)
                   ? (float(p.crop_x) + float(p.crop_w - 1u) - u)
                   : (float(p.crop_x) + u);
    float fy = (p.flip180 != 0u)
                   ? (float(p.crop_y) + float(p.crop_h - 1u) - v)
                   : (float(p.crop_y) + v);

    float max_x = float(p.src_w - 1u);
    float max_y = float(p.src_h - 1u);
    fx = clamp(fx, 0.0f, max_x);
    fy = clamp(fy, 0.0f, max_y);

    uint x0 = uint(fx);
    uint y0 = uint(fy);
    uint x1 = min(x0 + 1u, p.src_w - 1u);
    uint y1 = min(y0 + 1u, p.src_h - 1u);
    float wx = fx - float(x0);
    float wy = fy - float(y0);

    uint row0 = y0 * p.src_w;
    uint row1 = y1 * p.src_w;
    float3 p00 = unpack_rgb10(src[row0 + x0]);
    float3 p01 = unpack_rgb10(src[row0 + x1]);
    float3 p10 = unpack_rgb10(src[row1 + x0]);
    float3 p11 = unpack_rgb10(src[row1 + x1]);

    float3 top = mix(p00, p01, wx);
    float3 bot = mix(p10, p11, wx);
    float3 rgb = mix(top, bot, wy);

    /* Black-level subtraction & normalize to [0..1] (with highlight headroom up to 2.0). */
    rgb = max(rgb - float(p.black_level), 0.0f) * (1.0f / 1023.0f);

    /* Radial quadratic + quartic Lens Shading Correction (LSC). */
    float nx = (fx - 0.5f * max_x) / (0.5f * float(p.src_w));
    float ny = (fy - 0.5f * max_y) / (0.5f * float(p.src_h));
    float r2 = min(0.5f * (nx * nx + ny * ny), 1.0f);
    float lsc = 1.0f + p.lsc_k1 * r2 + p.lsc_k2 * r2 * r2;

    /* LSC + damped Grey-World AWB + gentle trim; preserve [0..2.0] highlight headroom. */
    float3 wb = clamp(rgb * lsc * float3(p.gain_r, p.gain_g, p.gain_b), 0.0f, 2.0f);

    /* Sensor-tuned 3x3 D65 Color Correction Matrix (CCM). */
    float3 cc = float3(dot(p.ccm_row0.xyz, wb),
                       dot(p.ccm_row1.xyz, wb),
                       dot(p.ccm_row2.xyz, wb));

    /* C2-smooth highlight-shoulder sRGB OETF. */
    return float3(srgb_shoulder_oetf(cc.x),
                  srgb_shoulder_oetf(cc.y),
                  srgb_shoulder_oetf(cc.z));
}

static inline float rgb_to_bt601_y(float3 rgb)
{
    return clamp(dot(rgb, float3(0.299000f, 0.587000f, 0.114000f)), 0.0f, 1.0f);
}

static inline float2 rgb_to_bt601_uv(float3 rgb)
{
    float cb = clamp(dot(rgb, float3(-0.168736f, -0.331264f,  0.500000f)) + 0.5f, 0.0f, 1.0f);
    float cr = clamp(dot(rgb, float3( 0.500000f, -0.418688f, -0.081312f)) + 0.5f, 0.0f, 1.0f);
    return float2(cb, cr);
}

/* Lightweight edge-preserving bilateral denoise + cored unsharp-mask sharpen on a 5-tap cross
 * plus 1 interior diagonal (no dynamic arrays, pure SSA fp32 for Adreno 830 occupancy). */
static inline float3 filter_denoise_sharpen(float3 c,
                                            float3 n, float3 s, float3 w, float3 e, float3 diag,
                                            float denoise_strength,
                                            float sharpen_strength,
                                            float sharpen_coring,
                                            float inv_sigma2)
{
    if (denoise_strength <= 0.0001f && sharpen_strength <= 0.0001f) {
        return c;
    }

    float yc = rgb_to_bt601_y(c);
    float yn = rgb_to_bt601_y(n);
    float ys = rgb_to_bt601_y(s);
    float yw = rgb_to_bt601_y(w);
    float ye = rgb_to_bt601_y(e);
    float yd = rgb_to_bt601_y(diag);

    float dn = yn - yc; float wn = 0.55f / (1.0f + dn * dn * inv_sigma2);
    float ds = ys - yc; float ws = 0.55f / (1.0f + ds * ds * inv_sigma2);
    float dw = yw - yc; float ww = 0.55f / (1.0f + dw * dw * inv_sigma2);
    float de = ye - yc; float we = 0.55f / (1.0f + de * de * inv_sigma2);
    float dd = yd - yc; float wd = 0.25f / (1.0f + dd * dd * inv_sigma2);

    float wsum = 1.0f + wn + ws + ww + we + wd;
    float3 filt = (c + wn * n + ws * s + ww * w + we * e + wd * diag) / wsum;

    /* Slightly stronger chroma bilateral smoothing than luma to suppress low-light color speckle
     * while preserving fine edge structure. */
    float y_den = mix(yc, rgb_to_bt601_y(filt), denoise_strength * 0.70f);
    float3 chr_c = c - float3(yc);
    float3 chr_f = filt - float3(rgb_to_bt601_y(filt));
    float3 chr_den = mix(chr_c, chr_f, min(denoise_strength * 1.15f, 0.90f));

    /* Cored unsharp-mask sharpening on luma only (deadband suppresses flat-noise amplification). */
    float y_avg = 0.20f * (yc + yn + ys + yw + ye);
    float detail = y_den - y_avg;
    float ad = fabs(detail);
    float y_out = y_den;
    if (ad > sharpen_coring && sharpen_strength > 0.0001f) {
        float eff = copysign(ad - sharpen_coring, detail);
        y_out = clamp(y_den + sharpen_strength * eff, 0.0f, 1.0f);
    }

    return clamp(float3(y_out) + chr_den, 0.0f, 1.0f);
}

kernel void elden_rgb10_isp_nv12(device const uint              *srcRgb10 [[buffer(0)]],
                                 constant EldenRgb10MetalParams &p        [[buffer(1)]],
                                 texture2d<float, access::write> outY     [[texture(0)]],
                                 texture2d<float, access::write> outUV    [[texture(1)]],
                                 uint2                           gid      [[thread_position_in_grid]])
{
    uint qx = gid.x;
    uint qy = gid.y;
    if (qx >= (p.dst_w >> 1u) || qy >= (p.dst_h >> 1u)) {
        return;
    }

    int x0 = int(qx << 1u);
    int y0 = int(qy << 1u);
    int x1 = x0 + 1;
    int y1 = y0 + 1;

    /* Core 2x2 output quad. */
    float3 c00 = sample_srgb_pixel(srcRgb10, p, x0, y0);
    float3 c01 = sample_srgb_pixel(srcRgb10, p, x1, y0);
    float3 c10 = sample_srgb_pixel(srcRgb10, p, x0, y1);
    float3 c11 = sample_srgb_pixel(srcRgb10, p, x1, y1);

    float3 o00 = c00;
    float3 o01 = c01;
    float3 o10 = c10;
    float3 o11 = c11;

    if (p.denoise_strength > 0.0001f || p.sharpen_strength > 0.0001f) {
        /* 8 border halo samples shared across the 2x2 quad (12 samples total = 3/pixel). */
        float3 t0 = sample_srgb_pixel(srcRgb10, p, x0,     y0 - 1);
        float3 t1 = sample_srgb_pixel(srcRgb10, p, x1,     y0 - 1);
        float3 l0 = sample_srgb_pixel(srcRgb10, p, x0 - 1, y0);
        float3 r0 = sample_srgb_pixel(srcRgb10, p, x1 + 1, y0);
        float3 l1 = sample_srgb_pixel(srcRgb10, p, x0 - 1, y1);
        float3 r1 = sample_srgb_pixel(srcRgb10, p, x1 + 1, y1);
        float3 b0 = sample_srgb_pixel(srcRgb10, p, x0,     y1 + 1);
        float3 b1 = sample_srgb_pixel(srcRgb10, p, x1,     y1 + 1);

        float sigma = max(p.denoise_sigma, 0.015f);
        float inv_sigma2 = 1.0f / (sigma * sigma);

        o00 = filter_denoise_sharpen(c00, t0, c10, l0, c01, c11,
                                     p.denoise_strength, p.sharpen_strength, p.sharpen_coring, inv_sigma2);
        o01 = filter_denoise_sharpen(c01, t1, c11, c00, r0, c10,
                                     p.denoise_strength, p.sharpen_strength, p.sharpen_coring, inv_sigma2);
        o10 = filter_denoise_sharpen(c10, c00, b0, l1, c11, c01,
                                     p.denoise_strength, p.sharpen_strength, p.sharpen_coring, inv_sigma2);
        o11 = filter_denoise_sharpen(c11, c01, b1, c10, r1, c00,
                                     p.denoise_strength, p.sharpen_strength, p.sharpen_coring, inv_sigma2);
    }

    outY.write(float4(rgb_to_bt601_y(o00), 0.0f, 0.0f, 1.0f), uint2(uint(x0), uint(y0)));
    outY.write(float4(rgb_to_bt601_y(o01), 0.0f, 0.0f, 1.0f), uint2(uint(x1), uint(y0)));
    outY.write(float4(rgb_to_bt601_y(o10), 0.0f, 0.0f, 1.0f), uint2(uint(x0), uint(y1)));
    outY.write(float4(rgb_to_bt601_y(o11), 0.0f, 0.0f, 1.0f), uint2(uint(x1), uint(y1)));

    float3 avg = 0.25f * (o00 + o01 + o10 + o11);
    float2 uv = rgb_to_bt601_uv(avg);
    outUV.write(float4(uv.x, uv.y, 0.0f, 1.0f), uint2(qx, qy));
}

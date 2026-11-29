/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Metal Compute ISP Shaders for TB322FC Dual Camera Phase 3 (/usr/libexec/EldenCamAssistant).
 *
 * Single-pass fused compute pipeline:
 *   MIPI RAW10 buffer (zero-copy from kernel DMA ring) ->
 *   Threadgroup 20x20 padded tile unpack + Black-Level Subtraction ->
 *   Malvar-He-Cutler 5x5 High-Quality Linear Debayer (GRBG / RGGB / GBRG / BGGR) ->
 *   Grey-World AWB Gains -> sRGB OETF Gamma ->
 *   BT.709 / BT.601 Full-Range Y'CbCr -> 0 / 90 / 180 / 270 CW Rotation ->
 *   Zero-copy IOSurface-backed NV12 (r8Unorm Y + rg8Unorm UV) + Parallel AWB/AE Stats. */

#include <metal_stdlib>
using namespace metal;

struct EldenIspParams {
    uint width;             /* Input sensor width (even, multiple of 4) */
    uint height;            /* Input sensor height (even) */
    uint raw_stride;        /* Input MIPI RAW10 stride in bytes */
    uint bayer_order;       /* 0=GRBG, 1=RGGB, 2=GBRG, 3=BGGR */
    uint matrix;            /* 0=BT.709 Full, 1=BT.601 Full */
    uint black_level_10b;   /* Nominal 64 */
    uint rotation_deg;      /* 0, 90, 180, 270 CW */
    uint apply_gamma;       /* 1 => sRGB OETF, 0 => linear >> 2 */
    float gain_r;           /* Grey-World AWB R multiplier */
    float gain_g;           /* 1.0 */
    float gain_b;           /* Grey-World AWB B multiplier */
    float blc_scale;        /* 1023.0 / (1023.0 - black_level) */
};

struct EldenIspGpuStats {
    atomic_uint sum_r_lo;
    atomic_uint sum_g_lo;
    atomic_uint sum_b_lo;
    atomic_uint awb_samples;
    atomic_uint luma_sum_lo;
    atomic_uint luma_samples;
    atomic_uint hist[16];
};

static inline int mirror_coord(int v, int limit)
{
    if (v < 0) v = -v;
    if (v >= limit) v = 2 * limit - 2 - v;
    return clamp(v, 0, limit - 1);
}

static inline uint unpack_raw10_blc(device const uchar *raw10,
                                    int sx, int sy,
                                    constant EldenIspParams &p)
{
    const int mx = mirror_coord(sx, int(p.width));
    const int my = mirror_coord(sy, int(p.height));
    const uint group = uint(mx) >> 2;
    const uint lane  = uint(mx) & 3u;
    const uint off   = uint(my) * p.raw_stride + group * 5u;
    const uint hi8   = uint(raw10[off + lane]);
    const uint lsb2  = (uint(raw10[off + 4u]) >> (lane * 2u)) & 3u;
    const uint raw   = (hi8 << 2) | lsb2;
    const int  sub   = max(0, int(raw) - int(p.black_level_10b));
    const uint scaled = uint(float(sub) * p.blc_scale + 0.5f);
    return min(scaled, 1023u);
}

static inline uint bayer_phase(uint order, uint x, uint y)
{
    const uint rx = x & 1u;
    const uint ry = y & 1u;
    if (order == 0u) return ry ? (rx ? 2u : 3u) : (rx ? 0u : 1u); /* GRBG */
    if (order == 1u) return ry ? (rx ? 3u : 2u) : (rx ? 1u : 0u); /* RGGB */
    if (order == 2u) return ry ? (rx ? 1u : 0u) : (rx ? 3u : 2u); /* GBRG */
    return                  ry ? (rx ? 0u : 1u) : (rx ? 2u : 3u); /* BGGR */
}

static inline float3 mhc_5x5_debayer(threadgroup const ushort tile[20][20],
                                     uint lx, uint ly, uint phase)
{
    const uint tx = lx + 2u;
    const uint ty = ly + 2u;

    const float c  = float(tile[ty    ][tx    ]);
    const float n  = float(tile[ty - 1][tx    ]);
    const float s  = float(tile[ty + 1][tx    ]);
    const float w  = float(tile[ty    ][tx - 1]);
    const float e  = float(tile[ty    ][tx + 1]);
    const float n2 = float(tile[ty - 2][tx    ]);
    const float s2 = float(tile[ty + 2][tx    ]);
    const float w2 = float(tile[ty    ][tx - 2]);
    const float e2 = float(tile[ty    ][tx + 2]);
    const float nw = float(tile[ty - 1][tx - 1]);
    const float ne = float(tile[ty - 1][tx + 1]);
    const float sw = float(tile[ty + 1][tx - 1]);
    const float se = float(tile[ty + 1][tx + 1]);

    float r, g, b;
    if (phase == 0u) {
        r = c;
        g = (4.0f * c + 2.0f * (n + s + w + e) - (n2 + s2 + w2 + e2)) * 0.125f;
        b = (12.0f * c + 4.0f * (nw + ne + sw + se) - 3.0f * (n2 + s2 + w2 + e2)) * 0.0625f;
    } else if (phase == 3u) {
        b = c;
        g = (4.0f * c + 2.0f * (n + s + w + e) - (n2 + s2 + w2 + e2)) * 0.125f;
        r = (12.0f * c + 4.0f * (nw + ne + sw + se) - 3.0f * (n2 + s2 + w2 + e2)) * 0.0625f;
    } else if (phase == 1u) {
        g = c;
        r = (10.0f * c + 8.0f * (w + e) + (n2 + s2) - 2.0f * (nw + ne + sw + se + w2 + e2)) * 0.0625f;
        b = (10.0f * c + 8.0f * (n + s) + (w2 + e2) - 2.0f * (nw + ne + sw + se + n2 + s2)) * 0.0625f;
    } else {
        g = c;
        b = (10.0f * c + 8.0f * (w + e) + (n2 + s2) - 2.0f * (nw + ne + sw + se + w2 + e2)) * 0.0625f;
        r = (10.0f * c + 8.0f * (n + s) + (w2 + e2) - 2.0f * (nw + ne + sw + se + n2 + s2)) * 0.0625f;
    }
    return clamp(float3(r, g, b), 0.0f, 1023.0f);
}

static inline float srgb_oetf(float lin01)
{
    if (lin01 <= 0.0031308f) return 12.92f * lin01;
    return 1.055f * pow(lin01, 1.0f / 2.4f) - 0.055f;
}

static inline float3 rgb_to_ycbcr_full(float3 rgb01, uint matrix)
{
    float y, cb, cr;
    if (matrix == 1u) {
        /* BT.601 Full-Range */
        y  =  0.299000f * rgb01.r + 0.587000f * rgb01.g + 0.114000f * rgb01.b;
        cb = -0.168736f * rgb01.r - 0.331264f * rgb01.g + 0.500000f * rgb01.b + 0.5f;
        cr =  0.500000f * rgb01.r - 0.418688f * rgb01.g - 0.081312f * rgb01.b + 0.5f;
    } else {
        /* BT.709 Full-Range (iPadOS 420f) */
        y  =  0.212600f * rgb01.r + 0.715200f * rgb01.g + 0.072200f * rgb01.b;
        cb = -0.114572f * rgb01.r - 0.385428f * rgb01.g + 0.500000f * rgb01.b + 0.5f;
        cr =  0.500000f * rgb01.r - 0.454153f * rgb01.g - 0.045847f * rgb01.b + 0.5f;
    }
    return clamp(float3(y, cb, cr), 0.0f, 1.0f);
}

static inline uint2 map_rotated(uint sx, uint sy, uint w, uint h, uint rot)
{
    if (rot == 90u)  return uint2((h - 1u) - sy, sx);
    if (rot == 180u) return uint2((w - 1u) - sx, (h - 1u) - sy);
    if (rot == 270u) return uint2(sy, (w - 1u) - sx);
    return uint2(sx, sy);
}

/* Dispatch with threadsPerThreadgroup = (8, 8, 1); each thread computes one 2x2 pixel quad
 * inside a 16x16 active tile (20x20 padded tile in threadgroup memory).
 * Grid size = (width / 2, height / 2, 1). */
kernel void elden_isp_raw10_to_nv12(
    device const uchar        *raw10     [[buffer(0)]],
    constant EldenIspParams   &p         [[buffer(1)]],
    device EldenIspGpuStats   *stats     [[buffer(2)]],
    texture2d<float, access::write> outY  [[texture(0)]],
    texture2d<float, access::write> outUV [[texture(1)]],
    uint2 gid                            [[thread_position_in_grid]],
    uint2 tid                            [[thread_position_in_threadgroup]],
    uint2 tgid                           [[threadgroup_position_in_grid]])
{
    threadgroup ushort tile[20][20];
    threadgroup atomic_uint tg_r, tg_g, tg_b, tg_awb_n, tg_y_sum, tg_y_n;
    threadgroup atomic_uint tg_hist[16];

    const uint flat_tid = tid.y * 8u + tid.x; /* 0..63 */
    if (flat_tid == 0u) {
        atomic_store_explicit(&tg_r, 0u, memory_order_relaxed);
        atomic_store_explicit(&tg_g, 0u, memory_order_relaxed);
        atomic_store_explicit(&tg_b, 0u, memory_order_relaxed);
        atomic_store_explicit(&tg_awb_n, 0u, memory_order_relaxed);
        atomic_store_explicit(&tg_y_sum, 0u, memory_order_relaxed);
        atomic_store_explicit(&tg_y_n, 0u, memory_order_relaxed);
    }
    if (flat_tid < 16u) {
        atomic_store_explicit(&tg_hist[flat_tid], 0u, memory_order_relaxed);
    }

    /* Cooperatively populate 20x20 = 400 tile pixels across 64 threads (~6.25 loads/thread). */
    const int base_x = int(tgid.x * 16u) - 2;
    const int base_y = int(tgid.y * 16u) - 2;
    for (uint idx = flat_tid; idx < 400u; idx += 64u) {
        const uint ty = idx / 20u;
        const uint tx = idx - ty * 20u;
        tile[ty][tx] = ushort(unpack_raw10_blc(raw10, base_x + int(tx), base_y + int(ty), p));
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    const uint qx0 = gid.x * 2u;
    const uint qy0 = gid.y * 2u;
    if (qx0 + 1u < p.width && qy0 + 1u < p.height) {
        const uint lx0 = tid.x * 2u;
        const uint ly0 = tid.y * 2u;
        float2 uv_acc = float2(0.0f);
        uint2 uv_coord = uint2(0u);
        uint local_y_sum = 0u;
        uint local_r = 0u, local_g = 0u, local_b = 0u, local_awb = 0u;

        for (uint dy = 0u; dy < 2u; ++dy) {
            for (uint dx = 0u; dx < 2u; ++dx) {
                const uint sx = qx0 + dx;
                const uint sy = qy0 + dy;
                const uint ph = bayer_phase(p.bayer_order, sx, sy);
                const float3 lin = mhc_5x5_debayer(tile, lx0 + dx, ly0 + dy, ph);

                if (dx == 0u && dy == 0u) {
                    const float mx = max(lin.r, max(lin.g, lin.b));
                    if (mx >= 16.0f && mx <= 960.0f) {
                        /* Scale by >> 2 inside 32-bit atomic accumulator to avoid overflow at 4080x3072. */
                        local_r = uint(lin.r + 0.5f) >> 2;
                        local_g = uint(lin.g + 0.5f) >> 2;
                        local_b = uint(lin.b + 0.5f) >> 2;
                        local_awb = 1u;
                    }
                }

                float3 wb = clamp(lin * float3(p.gain_r, p.gain_g, p.gain_b), 0.0f, 1023.0f) / 1023.0f;
                float3 rgb01 = p.apply_gamma ? float3(srgb_oetf(wb.r), srgb_oetf(wb.g), srgb_oetf(wb.b)) : wb;
                float3 yuv = rgb_to_ycbcr_full(rgb01, p.matrix);

                const uint2 dst = map_rotated(sx, sy, p.width, p.height, p.rotation_deg);
                outY.write(float4(yuv.x, 0.0f, 0.0f, 1.0f), dst);
                if (dx == 0u && dy == 0u) {
                    uv_coord = dst >> 1;
                }
                uv_acc += yuv.yz;

                const uint y8 = uint(yuv.x * 255.0f + 0.5f);
                local_y_sum += y8;
                if (dx == 0u && dy == 0u) {
                    atomic_fetch_add_explicit(&tg_hist[min(y8 >> 4, 15u)], 1u, memory_order_relaxed);
                }
            }
        }
        outUV.write(float4(uv_acc.x * 0.25f, uv_acc.y * 0.25f, 0.0f, 1.0f), uv_coord);

        /* Threadgroup-level reduction of AWB/AE stats (1 global atomic per 16x16 tile). */
        atomic_fetch_add_explicit(&tg_y_sum, local_y_sum, memory_order_relaxed);
        atomic_fetch_add_explicit(&tg_y_n, 4u, memory_order_relaxed);
        if (local_awb != 0u) {
            atomic_fetch_add_explicit(&tg_r, local_r, memory_order_relaxed);
            atomic_fetch_add_explicit(&tg_g, local_g, memory_order_relaxed);
            atomic_fetch_add_explicit(&tg_b, local_b, memory_order_relaxed);
            atomic_fetch_add_explicit(&tg_awb_n, 1u, memory_order_relaxed);
        }
    }

    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (stats != nullptr) {
        if (flat_tid == 0u) {
            atomic_fetch_add_explicit(&stats->sum_r_lo, atomic_load_explicit(&tg_r, memory_order_relaxed), memory_order_relaxed);
            atomic_fetch_add_explicit(&stats->sum_g_lo, atomic_load_explicit(&tg_g, memory_order_relaxed), memory_order_relaxed);
            atomic_fetch_add_explicit(&stats->sum_b_lo, atomic_load_explicit(&tg_b, memory_order_relaxed), memory_order_relaxed);
            atomic_fetch_add_explicit(&stats->awb_samples, atomic_load_explicit(&tg_awb_n, memory_order_relaxed), memory_order_relaxed);
            atomic_fetch_add_explicit(&stats->luma_sum_lo, atomic_load_explicit(&tg_y_sum, memory_order_relaxed) >> 2, memory_order_relaxed);
            atomic_fetch_add_explicit(&stats->luma_samples, atomic_load_explicit(&tg_y_n, memory_order_relaxed) >> 2, memory_order_relaxed);
        }
        if (flat_tid < 16u) {
            const uint hbin = atomic_load_explicit(&tg_hist[flat_tid], memory_order_relaxed);
            if (hbin != 0u) {
                atomic_fetch_add_explicit(&stats->hist[flat_tid], hbin, memory_order_relaxed);
            }
        }
    }
}

// SPDX-License-Identifier: MIT
// Adreno 830 GPU scanout scaling & 10-bit Display P3 conversion kernels.
// Compiled to air64_v28 metallib for NativeAdrenoMetal / GpuScanoutPresenter.h.
#include <metal_stdlib>
using namespace metal;

struct ScanoutScaleParams {
    uint dstW;
    uint dstH;
    uint srcW;
    uint srcH;
    uint srcStride;   // source row pitch in uint32 words
    uint dstStride;   // destination row pitch in uint32 words
    uint stepX;       // ((uint64_t)srcW << 19) / dstW   (<= 0x80000)
    uint stepY;       // ((uint64_t)srcH << 19) / dstH   (<= 0x80000)
    uint flags;       // bit 0: 10-bit XRGB2101010; bit 1: apply M_sRGB_to_P3; bit 2: bilinear scale
    uint pad0;
    uint pad1;
    uint pad2;
};

static inline uint expand8to10(uint c) {
    return (c << 2) | (c >> 6);
}

static inline float encodeP3Oetf(float v) {
    float c = clamp(v, 0.0f, 1.0f);
    bool isLin = (c <= 0.0031308f);
    float safe = max(c, 0.0031308f);
    return isLin ? (c * 12.92f) : (1.055f * powr(safe, 1.0f / 2.4f) - 0.055f);
}

static inline float3 loadHalfLinear(device const uint *src, device const float *lut,
                                    uint srcStride, uint x, uint y) {
    ulong si = (ulong)y * (ulong)srcStride + ((ulong)x << 1);
    uint lo = src[si];
    uint hi = src[si + 1];
    return float3(lut[lo & 0xffffu], lut[lo >> 16], lut[hi & 0xffffu]);
}

kernel void scanout_scale_opaque(
    device const uint *src [[buffer(0)]],
    device uint *dst [[buffer(1)]],
    constant ScanoutScaleParams &p [[buffer(3)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.dstW || gid.y >= p.dstH) return;
    const bool out10 = (p.flags & 1u) != 0u;
    const bool scaled = (p.flags & 4u) != 0u;
    uint outPx;
    if (!scaled) {
        uint px = src[(ulong)gid.y * (ulong)p.srcStride + (ulong)gid.x];
        if (!out10) {
            outPx = px | 0xff000000u;
        } else {
            uint b10 = expand8to10(px & 0xffu);
            uint g10 = expand8to10((px >> 8) & 0xffu);
            uint r10 = expand8to10((px >> 16) & 0xffu);
            outPx = 0xc0000000u | (r10 << 20) | (g10 << 10) | b10;
        }
    } else {
        uint cx = ((2u * gid.x + 1u) * p.stepX) >> 1;
        uint u = (cx > 0x40000u) ? (cx - 0x40000u) : 0u;
        uint maxU = (p.srcW - 1u) << 19;
        u = min(u, maxU);
        uint x0 = u >> 19;
        uint x1 = min(x0 + 1u, p.srcW - 1u);
        uint wx = (u >> 11) & 0xffu;
        uint w0x = 256u - wx;

        uint cy = ((2u * gid.y + 1u) * p.stepY) >> 1;
        uint v = (cy > 0x40000u) ? (cy - 0x40000u) : 0u;
        uint maxV = (p.srcH - 1u) << 19;
        v = min(v, maxV);
        uint y0 = v >> 19;
        uint y1 = min(y0 + 1u, p.srcH - 1u);
        uint wy = (v >> 11) & 0xffu;
        uint w0y = 256u - wy;

        ulong row0 = (ulong)y0 * (ulong)p.srcStride;
        ulong row1 = (ulong)y1 * (ulong)p.srcStride;
        uint p00 = src[row0 + x0];
        uint p10 = src[row0 + x1];
        uint p01 = src[row1 + x0];
        uint p11 = src[row1 + x1];

        uint w00 = w0x * w0y;
        uint w10 = wx * w0y;
        uint w01 = w0x * wy;
        uint w11 = wx * wy;

        if (!out10) {
            uint b = ((p00 & 0xffu) * w00 + (p10 & 0xffu) * w10 +
                      (p01 & 0xffu) * w01 + (p11 & 0xffu) * w11 + 32768u) >> 16;
            uint g = (((p00 >> 8) & 0xffu) * w00 + ((p10 >> 8) & 0xffu) * w10 +
                      ((p01 >> 8) & 0xffu) * w01 + ((p11 >> 8) & 0xffu) * w11 + 32768u) >> 16;
            uint r = (((p00 >> 16) & 0xffu) * w00 + ((p10 >> 16) & 0xffu) * w10 +
                      ((p01 >> 16) & 0xffu) * w01 + ((p11 >> 16) & 0xffu) * w11 + 32768u) >> 16;
            outPx = 0xff000000u | (r << 16) | (g << 8) | b;
        } else {
            uint b = (expand8to10(p00 & 0xffu) * w00 + expand8to10(p10 & 0xffu) * w10 +
                      expand8to10(p01 & 0xffu) * w01 + expand8to10(p11 & 0xffu) * w11 + 32768u) >> 16;
            uint g = (expand8to10((p00 >> 8) & 0xffu) * w00 + expand8to10((p10 >> 8) & 0xffu) * w10 +
                      expand8to10((p01 >> 8) & 0xffu) * w01 + expand8to10((p11 >> 8) & 0xffu) * w11 + 32768u) >> 16;
            uint r = (expand8to10((p00 >> 16) & 0xffu) * w00 + expand8to10((p10 >> 16) & 0xffu) * w10 +
                      expand8to10((p01 >> 16) & 0xffu) * w01 + expand8to10((p11 >> 16) & 0xffu) * w11 + 32768u) >> 16;
            outPx = 0xc0000000u | (r << 20) | (g << 10) | b;
        }
    }
    dst[(ulong)gid.y * (ulong)p.dstStride + (ulong)gid.x] = outPx;
}

kernel void scanout_convert_p3_10bit(
    device const uint *src [[buffer(0)]],
    device uint *dst [[buffer(1)]],
    device const float *lut [[buffer(2)]],
    constant ScanoutScaleParams &p [[buffer(3)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.dstW || gid.y >= p.dstH) return;
    const bool out10 = (p.flags & 1u) != 0u;
    const bool applyMat = (p.flags & 2u) != 0u;
    const bool scaled = (p.flags & 4u) != 0u;
    const bool encoded = (p.flags & 8u) != 0u;

    if (encoded && !scaled && !applyMat) {
        // Fast 1:1 path for already-OETF-encoded Display P3 RGBA16F (fb-half=2, elden-scanout-10bit=2):
        // decodeSrgb -> encodeP3Oetf is identity on [0, 1]; skips 3 LUT lookups and 3 pow() calls per pixel.
        const ulong off = (ulong)gid.y * (ulong)p.srcStride + (ulong)gid.x * 2ul;
        half2 rg = as_type<half2>(src[off]);
        half2 ba = as_type<half2>(src[off + 1ul]);
        float r0 = float(rg.x), g0 = float(rg.y), b0 = float(ba.x);
        float er = (r0 > 0.0f) ? min(r0, 1.0f) : 0.0f;
        float eg = (g0 > 0.0f) ? min(g0, 1.0f) : 0.0f;
        float eb = (b0 > 0.0f) ? min(b0, 1.0f) : 0.0f;
        uint outPx;
        if (out10) {
            uint r10 = min((uint)(er * 1023.0f + 0.5f), 1023u);
            uint g10 = min((uint)(eg * 1023.0f + 0.5f), 1023u);
            uint b10 = min((uint)(eb * 1023.0f + 0.5f), 1023u);
            outPx = 0xc0000000u | (r10 << 20) | (g10 << 10) | b10;
        } else {
            uint r8 = min((uint)(er * 255.0f + 0.5f), 255u);
            uint g8 = min((uint)(eg * 255.0f + 0.5f), 255u);
            uint b8 = min((uint)(eb * 255.0f + 0.5f), 255u);
            outPx = 0xff000000u | (r8 << 16) | (g8 << 8) | b8;
        }
        dst[(ulong)gid.y * (ulong)p.dstStride + (ulong)gid.x] = outPx;
        return;
    }

    float3 rgb;
    if (!scaled) {
        rgb = loadHalfLinear(src, lut, p.srcStride, gid.x, gid.y);
    } else {
        uint cx = ((2u * gid.x + 1u) * p.stepX) >> 1;
        uint u = (cx > 0x40000u) ? (cx - 0x40000u) : 0u;
        uint maxU = (p.srcW - 1u) << 19;
        u = min(u, maxU);
        uint x0 = u >> 19;
        uint x1 = min(x0 + 1u, p.srcW - 1u);
        float fx = float((u >> 11) & 0xffu) * (1.0f / 256.0f);

        uint cy = ((2u * gid.y + 1u) * p.stepY) >> 1;
        uint v = (cy > 0x40000u) ? (cy - 0x40000u) : 0u;
        uint maxV = (p.srcH - 1u) << 19;
        v = min(v, maxV);
        uint y0 = v >> 19;
        uint y1 = min(y0 + 1u, p.srcH - 1u);
        float fy = float((v >> 11) & 0xffu) * (1.0f / 256.0f);

        float3 c00 = loadHalfLinear(src, lut, p.srcStride, x0, y0);
        float3 c10 = loadHalfLinear(src, lut, p.srcStride, x1, y0);
        float3 c01 = loadHalfLinear(src, lut, p.srcStride, x0, y1);
        float3 c11 = loadHalfLinear(src, lut, p.srcStride, x1, y1);
        float3 top = c00 + (c10 - c00) * fx;
        float3 bot = c01 + (c11 - c01) * fx;
        rgb = top + (bot - top) * fy;
    }

    if (applyMat) {
        float rl = rgb.x, gl = rgb.y, bl = rgb.z;
        rgb = float3(
            0.822461963f * rl + 0.177538037f * gl,
            0.0331941992f * rl + 0.966805816f * gl,
            0.0170826316f * rl + 0.0723974407f * gl + 0.910519958f * bl
        );
    }

    float er = encodeP3Oetf(rgb.x);
    float eg = encodeP3Oetf(rgb.y);
    float eb = encodeP3Oetf(rgb.z);

    uint outPx;
    if (out10) {
        uint r10 = min((uint)(er * 1023.0f + 0.5f), 1023u);
        uint g10 = min((uint)(eg * 1023.0f + 0.5f), 1023u);
        uint b10 = min((uint)(eb * 1023.0f + 0.5f), 1023u);
        outPx = 0xc0000000u | (r10 << 20) | (g10 << 10) | b10;
    } else {
        uint r8 = min((uint)(er * 255.0f + 0.5f), 255u);
        uint g8 = min((uint)(eg * 255.0f + 0.5f), 255u);
        uint b8 = min((uint)(eb * 255.0f + 0.5f), 255u);
        outPx = 0xff000000u | (r8 << 16) | (g8 << 8) | b8;
    }
    dst[(ulong)gid.y * (ulong)p.dstStride + (ulong)gid.x] = outPx;
}

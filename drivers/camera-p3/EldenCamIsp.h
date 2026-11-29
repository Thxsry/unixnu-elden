// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fast userspace ISP for TB322FC Dual Camera Phase 3:
//   - Input:  EldenCamFrameHdr + packed 10-bit RGB (R10G10B10) from kern.elden_cam_frame
//   - Pipeline: Black-level subtraction (64) -> Grey-World AWB + auto-exposure digital lift ->
//               sRGB 2.2 Gamma LUT -> optional 0/90/180/270 deg rotation -> NV12 (420f) or RGBA8.
#pragma once

#include "EldenCamWire.h"
#include <math.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

static uint8_t gEldenSrgbLut[1024];
static int gEldenSrgbLutReady = 0;

static inline void eldenCamIspInitLut(void)
{
    if (gEldenSrgbLutReady) return;
    for (int i = 0; i < 1024; ++i) {
        double x = (double)i / 1023.0;
        double y = (x <= 0.0031308) ? (12.92 * x) : (1.055 * pow(x, 1.0 / 2.2) - 0.055);
        int v = (int)(y * 255.0 + 0.5);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        gEldenSrgbLut[i] = (uint8_t)v;
    }
    gEldenSrgbLutReady = 1;
}

typedef struct {
    int32_t gR_q10;
    int32_t gG_q10;
    int32_t gB_q10;
    int32_t black;
} EldenCamIspGains;

static inline EldenCamIspGains eldenCamComputeAwbGains(const EldenCamFrameHdr *hdr, const uint32_t *pix)
{
    eldenCamIspInitLut();
    const uint32_t n = hdr->width * hdr->height;
    const int32_t bl = (int32_t)hdr->black_level;
    uint64_t sumR = 0, sumG = 0, sumB = 0;
    uint32_t cnt = 0;
    /* Sample every 8th pixel for < 0.1 ms grey-world AWB & digital gain computation */
    for (uint32_t i = 0; i < n; i += 8u) {
        uint32_t p = pix[i];
        int32_t r = (int32_t)((p >> 20) & 0x3ffu) - bl;
        int32_t g = (int32_t)((p >> 10) & 0x3ffu) - bl;
        int32_t b = (int32_t)(p & 0x3ffu) - bl;
        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        sumR += (uint64_t)r;
        sumG += (uint64_t)g;
        sumB += (uint64_t)b;
        cnt++;
    }
    if (cnt == 0) cnt = 1;
    double mR = (double)sumR / (double)cnt;
    double mG = (double)sumG / (double)cnt;
    double mB = (double)sumB / (double)cnt;
    if (mR < 1.0) mR = 1.0;
    if (mG < 1.0) mG = 1.0;
    if (mB < 1.0) mB = 1.0;

    /* Mild grey-world white balance anchored on green, clamped to prevent color-cast blowups */
    double wbR = mG / mR;
    double wbB = mG / mB;
    if (wbR < 0.75) wbR = 0.75;
    if (wbR > 2.40) wbR = 2.40;
    if (wbB < 0.75) wbB = 0.75;
    if (wbB > 2.40) wbB = 2.40;

    /* Digital exposure lift if scene is dim (target linear mean ~240/1023 -> sRGB ~135/255) */
    double lift = 240.0 / mG;
    if (lift < 0.65) lift = 0.65;
    if (lift > 6.00) lift = 6.00;

    EldenCamIspGains out;
    out.black = bl;
    out.gR_q10 = (int32_t)(wbR * lift * 1024.0 + 0.5);
    out.gG_q10 = (int32_t)(1.0 * lift * 1024.0 + 0.5);
    out.gB_q10 = (int32_t)(wbB * lift * 1024.0 + 0.5);
    return out;
}

static inline void eldenCamMapRgb(uint32_t p, const EldenCamIspGains *g,
                                  uint8_t *rOut, uint8_t *gOut, uint8_t *bOut)
{
    int32_t r = (int32_t)((p >> 20) & 0x3ffu) - g->black;
    int32_t gv = (int32_t)((p >> 10) & 0x3ffu) - g->black;
    int32_t b = (int32_t)(p & 0x3ffu) - g->black;
    if (r < 0) r = 0;
    if (gv < 0) gv = 0;
    if (b < 0) b = 0;
    r  = (r  * g->gR_q10) >> 10;
    gv = (gv * g->gG_q10) >> 10;
    b  = (b  * g->gB_q10) >> 10;
    if (r > 1023) r = 1023;
    if (gv > 1023) gv = 1023;
    if (b > 1023) b = 1023;
    *rOut = gEldenSrgbLut[r];
    *gOut = gEldenSrgbLut[gv];
    *bOut = gEldenSrgbLut[b];
}

/* Convert packed R10G10B10 frame directly into RGBA8 (rotDeg: 0, 90, 180, 270 CW).
 * Caller supplies outRgba of size w*h*4 bytes; outW/outH receive rotated dimensions. */
static inline void eldenCamIspToRgba8(const EldenCamFrameHdr *hdr, const uint32_t *pix,
                                      uint32_t rotDeg, uint8_t *outRgba,
                                      uint32_t *outW, uint32_t *outH)
{
    const EldenCamIspGains g = eldenCamComputeAwbGains(hdr, pix);
    const uint32_t sw = hdr->width;
    const uint32_t sh = hdr->height;
    const uint32_t dw = (rotDeg == 90u || rotDeg == 270u) ? sh : sw;
    const uint32_t dh = (rotDeg == 90u || rotDeg == 270u) ? sw : sh;
    if (outW) *outW = dw;
    if (outH) *outH = dh;

    for (uint32_t sy = 0; sy < sh; ++sy) {
        const uint32_t *row = pix + (size_t)sy * sw;
        for (uint32_t sx = 0; sx < sw; ++sx) {
            uint8_t r, gv, b;
            eldenCamMapRgb(row[sx], &g, &r, &gv, &b);
            uint32_t dx, dy;
            if (rotDeg == 90u) {
                dx = sh - 1u - sy;
                dy = sx;
            } else if (rotDeg == 270u) {
                dx = sy;
                dy = sw - 1u - sx;
            } else if (rotDeg == 180u) {
                dx = sw - 1u - sx;
                dy = sh - 1u - sy;
            } else {
                dx = sx;
                dy = sy;
            }
            uint8_t *dst = outRgba + ((size_t)dy * dw + dx) * 4u;
            dst[0] = r;
            dst[1] = gv;
            dst[2] = b;
            dst[3] = 255u;
        }
    }
}

/* Convert packed R10G10B10 frame directly into NV12 full-range (420f) with 0 deg (landscape native).
 * Fast 2x2 block conversion (< 2 ms for 1020x768). */
static inline void eldenCamIspToNv12(const EldenCamFrameHdr *hdr, const uint32_t *pix,
                                     uint8_t *yPlane, size_t yStride,
                                     uint8_t *uvPlane, size_t uvStride)
{
    const EldenCamIspGains g = eldenCamComputeAwbGains(hdr, pix);
    const uint32_t w = hdr->width;
    const uint32_t h = hdr->height;

    for (uint32_t y = 0; y < h; y += 2u) {
        const uint32_t *r0 = pix + (size_t)y * w;
        const uint32_t *r1 = pix + (size_t)(y + 1u) * w;
        uint8_t *y0 = yPlane + (size_t)y * yStride;
        uint8_t *y1 = yPlane + (size_t)(y + 1u) * yStride;
        uint8_t *uv = uvPlane + (size_t)(y >> 1) * uvStride;
        for (uint32_t x = 0; x < w; x += 2u) {
            uint8_t R00, G00, B00, R01, G01, B01, R10, G10, B10, R11, G11, B11;
            eldenCamMapRgb(r0[x],      &g, &R00, &G00, &B00);
            eldenCamMapRgb(r0[x + 1u], &g, &R01, &G01, &B01);
            eldenCamMapRgb(r1[x],      &g, &R10, &G10, &B10);
            eldenCamMapRgb(r1[x + 1u], &g, &R11, &G11, &B11);

            /* BT.601 full-range Y (Q8) */
            y0[x]      = (uint8_t)((77 * R00 + 150 * G00 + 29 * B00 + 128) >> 8);
            y0[x + 1u] = (uint8_t)((77 * R01 + 150 * G01 + 29 * B01 + 128) >> 8);
            y1[x]      = (uint8_t)((77 * R10 + 150 * G10 + 29 * B10 + 128) >> 8);
            y1[x + 1u] = (uint8_t)((77 * R11 + 150 * G11 + 29 * B11 + 128) >> 8);

            int R = (R00 + R01 + R10 + R11 + 2) >> 2;
            int G = (G00 + G01 + G10 + G11 + 2) >> 2;
            int B = (B00 + B01 + B10 + B11 + 2) >> 2;
            int U = ((-43 * R - 85 * G + 128 * B + 128) >> 8) + 128;
            int V = ((128 * R - 107 * G - 21 * B + 128) >> 8) + 128;
            if (U < 0) U = 0; else if (U > 255) U = 255;
            if (V < 0) V = 0; else if (V > 255) V = 255;
            uv[x]      = (uint8_t)U;
            uv[x + 1u] = (uint8_t)V;
        }
    }
}

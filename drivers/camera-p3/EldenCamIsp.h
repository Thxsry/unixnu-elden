// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fast userspace ISP header for TB322FC Dual Camera Phase 3 (used by unixnu-appinstd /cam/snap):
//   - Input:  EldenCamFrameHdr + packed 10-bit RGB (R10G10B10) from kern.elden_cam_frame
//   - Pipeline: Black-level subtraction (64) -> Per-sensor radial quadratic LSC ->
//               Outlier-rejected Grey-World AWB + gentle [0.90..1.15] trim (no fighting 6x lift) ->
//               Per-sensor D65 3x3 CCM -> exact IEC 61966-2-1 sRGB (1/2.4) LUT ->
//               optional 0/90/180/270 deg rotation -> BT.709 full-range NV12 (420f) or RGBA8.
#pragma once

#include "EldenCamWire.h"
#include <math.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

static uint8_t gEldenSrgbLut[2048];
static int gEldenSrgbLutReady = 0;

static inline void eldenCamIspInitLut(void)
{
    if (gEldenSrgbLutReady) return;
    const double knee = 0.80;
    const double headroom = 1.0 - knee;
    for (int i = 0; i < 2048; ++i) {
        double x = (double)i / 1023.0;
        if (x > knee) {
            x = knee + headroom * tanh((x - knee) / headroom);
        }
        if (x > 1.0) x = 1.0;
        double y = (x <= 0.0031308) ? (12.92 * x) : (1.055 * pow(x, 1.0 / 2.4) - 0.055);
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
    int32_t ccm_q10[3][3];
    uint32_t lsc_k1_q10;
    uint32_t lsc_k2_q10;
} EldenCamIspGains;

static inline EldenCamIspGains eldenCamComputeAwbGains(const EldenCamFrameHdr *hdr, const uint32_t *pix)
{
    eldenCamIspInitLut();
    const uint32_t n = hdr->width * hdr->height;
    const int32_t bl = (int32_t)hdr->black_level;
    uint64_t sumR = 0, sumG = 0, sumB = 0, sumGAll = 0;
    uint32_t cnt = 0, cntAll = 0;
    /* Sample every 8th pixel with dark (<24) and saturated (>900) outlier rejection. */
    for (uint32_t i = 0; i < n; i += 8u) {
        uint32_t p = pix[i];
        int32_t r = (int32_t)((p >> 20) & 0x3ffu) - bl;
        int32_t g = (int32_t)((p >> 10) & 0x3ffu) - bl;
        int32_t b = (int32_t)(p & 0x3ffu) - bl;
        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        sumGAll += (uint64_t)g;
        cntAll++;
        int32_t mx = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
        if (mx >= 24 && mx <= 900) {
            sumR += (uint64_t)r;
            sumG += (uint64_t)g;
            sumB += (uint64_t)b;
            cnt++;
        }
    }

    double wbR = 1.0, wbB = 1.0;
    if (cnt >= 32u && sumR > 0 && sumG > 0 && sumB > 0) {
        wbR = (double)sumG / (double)sumR;
        wbB = (double)sumG / (double)sumB;
        if (wbR < 0.75) wbR = 0.75;
        if (wbR > 2.40) wbR = 2.40;
        if (wbB < 0.75) wbB = 0.75;
        if (wbB > 2.40) wbB = 2.40;
    }

    /* Gentle [0.90..1.15] trim (pure HW AE owns exposure; no fighting 6x digital lift). */
    double trim = 1.0;
    if (cntAll > 0u) {
        double mG = (double)sumGAll / (double)cntAll;
        if (mG > 1.0 && (mG < 150.0 || mG > 260.0)) {
            trim = 196.0 / mG;
            if (trim < 0.90) trim = 0.90;
            if (trim > 1.15) trim = 1.15;
        }
    }

    EldenCamIspGains out;
    out.black = bl;
    out.gR_q10 = (int32_t)(wbR * trim * 1024.0 + 0.5);
    out.gG_q10 = (int32_t)(1.0 * trim * 1024.0 + 0.5);
    out.gB_q10 = (int32_t)(wbB * trim * 1024.0 + 0.5);

    if (hdr->sensor_id == ELDEN_CAM_SENSOR_FRONT) {
        const int32_t ccm[3][3] = {
            { 1382, -256, -102 },
            { -128, 1280, -128 },
            {  -51, -307, 1382 },
        };
        memcpy(out.ccm_q10, ccm, sizeof(ccm));
        out.lsc_k1_q10 = 184u;
        out.lsc_k2_q10 =  82u;
    } else {
        const int32_t ccm[3][3] = {
            { 1434, -307, -103 },
            { -154, 1331, -153 },
            {  -51, -358, 1433 },
        };
        memcpy(out.ccm_q10, ccm, sizeof(ccm));
        out.lsc_k1_q10 = 358u;
        out.lsc_k2_q10 = 256u;
    }
    return out;
}

static inline void eldenCamMapRgbLsc(uint32_t p, const EldenCamIspGains *g, uint32_t lsc_q10,
                                     uint8_t *rOut, uint8_t *gOut, uint8_t *bOut)
{
    int32_t r = (int32_t)((p >> 20) & 0x3ffu) - g->black;
    int32_t gv = (int32_t)((p >> 10) & 0x3ffu) - g->black;
    int32_t b = (int32_t)(p & 0x3ffu) - g->black;
    if (r < 0) r = 0;
    if (gv < 0) gv = 0;
    if (b < 0) b = 0;

    r  = (int32_t)((((uint32_t)r  * lsc_q10 + 512u) >> 10) * (uint32_t)g->gR_q10 + 512u) >> 10;
    gv = (int32_t)((((uint32_t)gv * lsc_q10 + 512u) >> 10) * (uint32_t)g->gG_q10 + 512u) >> 10;
    b  = (int32_t)((((uint32_t)b  * lsc_q10 + 512u) >> 10) * (uint32_t)g->gB_q10 + 512u) >> 10;
    if (r > 2047) r = 2047;
    if (gv > 2047) gv = 2047;
    if (b > 2047) b = 2047;

    int32_t rc = (g->ccm_q10[0][0] * r + g->ccm_q10[0][1] * gv + g->ccm_q10[0][2] * b + 512) >> 10;
    int32_t gc = (g->ccm_q10[1][0] * r + g->ccm_q10[1][1] * gv + g->ccm_q10[1][2] * b + 512) >> 10;
    int32_t bc = (g->ccm_q10[2][0] * r + g->ccm_q10[2][1] * gv + g->ccm_q10[2][2] * b + 512) >> 10;
    if (rc < 0) rc = 0; else if (rc > 2047) rc = 2047;
    if (gc < 0) gc = 0; else if (gc > 2047) gc = 2047;
    if (bc < 0) bc = 0; else if (bc > 2047) bc = 2047;

    *rOut = gEldenSrgbLut[rc];
    *gOut = gEldenSrgbLut[gc];
    *bOut = gEldenSrgbLut[bc];
}

static inline uint32_t eldenCamLscGainQ10(const EldenCamIspGains *g,
                                          uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh)
{
    const int64_t dx = (int64_t)(sx * 2u) - (int64_t)(sw - 1u);
    const int64_t dy = (int64_t)(sy * 2u) - (int64_t)(sh - 1u);
    const uint64_t rx2 = (uint64_t)(dx * dx * 2048LL) / ((uint64_t)sw * (uint64_t)sw);
    const uint64_t ry2 = (uint64_t)(dy * dy * 2048LL) / ((uint64_t)sh * (uint64_t)sh);
    uint32_t r2 = (uint32_t)(rx2 + ry2);
    if (r2 > 4096u) r2 = 4096u;
    const uint32_t r4 = (r2 * r2 + 2048u) >> 12;
    return 1024u + ((g->lsc_k1_q10 * r2 + 2048u) >> 12) + ((g->lsc_k2_q10 * r4 + 2048u) >> 12);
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
            uint32_t lsc = eldenCamLscGainQ10(&g, sx, sy, sw, sh);
            eldenCamMapRgbLsc(row[sx], &g, lsc, &r, &gv, &b);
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

/* Convert packed R10G10B10 frame directly into BT.709 full-range NV12 (420f). */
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
            const uint32_t lsc = eldenCamLscGainQ10(&g, x, y, w, h);
            eldenCamMapRgbLsc(r0[x],      &g, lsc, &R00, &G00, &B00);
            eldenCamMapRgbLsc(r0[x + 1u], &g, lsc, &R01, &G01, &B01);
            eldenCamMapRgbLsc(r1[x],      &g, lsc, &R10, &G10, &B10);
            eldenCamMapRgbLsc(r1[x + 1u], &g, lsc, &R11, &G11, &B11);

            /* BT.709 full-range Y (Q8) */
            y0[x]      = (uint8_t)((54 * R00 + 183 * G00 + 19 * B00 + 128) >> 8);
            y0[x + 1u] = (uint8_t)((54 * R01 + 183 * G01 + 19 * B01 + 128) >> 8);
            y1[x]      = (uint8_t)((54 * R10 + 183 * G10 + 19 * B10 + 128) >> 8);
            y1[x + 1u] = (uint8_t)((54 * R11 + 183 * G11 + 19 * B11 + 128) >> 8);

            int R = (R00 + R01 + R10 + R11 + 2) >> 2;
            int G = (G00 + G01 + G10 + G11 + 2) >> 2;
            int B = (B00 + B01 + B10 + B11 + 2) >> 2;
            int U = ((-29 * R - 99 * G + 128 * B + 128) >> 8) + 128;
            int V = ((128 * R - 116 * G - 12 * B + 128) >> 8) + 128;
            if (U < 0) U = 0; else if (U > 255) U = 255;
            if (V < 0) V = 0; else if (V > 255) V = 255;
            uv[x]      = (uint8_t)U;
            uv[x + 1u] = (uint8_t)V;
        }
    }
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 830 Metal GPU Compute ISP for packed RGB10 -> IOSurface NV12 ('420f')
 * with automatic zero-crash NEON CPU fallback. */
#pragma once

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "EldenIsp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EldenRgb10MetalIsp EldenRgb10MetalIsp;

typedef struct {
    float denoise_strength; /* [0.0..1.0], negative => auto gain-adaptive default */
    float sharpen_strength; /* [0.0..0.6], negative => default (0.22) */
    float sharpen_coring;   /* [0.0..0.08], negative => default (0.015) */
    float denoise_sigma;    /* [0.02..0.20], negative => auto gain-adaptive default */
    uint32_t gain_code;     /* Sensor gain code for adaptive denoise (0 => nominal 1x) */
} EldenRgb10MetalTuning;

typedef struct {
    uint64_t frames_rendered;
    uint64_t tex_cache_hits;
    uint64_t tex_cache_misses;
    uint64_t staging_allocs;
    uint64_t gpu_errors;
    uint64_t last_gpu_us;
    uint64_t max_gpu_us;
} EldenRgb10MetalStats;

/* Create Metal compute ISP context (loads embedded precompiled .metallib via dispatch_data).
 * Returns NULL cleanly if Metal is unavailable, disabled, or pipeline init fails. */
EldenRgb10MetalIsp *elden_rgb10_metal_isp_create(const char *optional_source_path,
                                                 char *err_buf, size_t err_buf_len);

/* Destroy Metal ISP context and release GPU resources. */
void elden_rgb10_metal_isp_destroy(EldenRgb10MetalIsp *ctx);

/* Release cached IOSurface MTLTexture wrappers (call on stream stop or pool rebuild so
 * zero IOSurface references remain pinned while camera is idle). */
void elden_rgb10_metal_isp_flush_cache(EldenRgb10MetalIsp *ctx);

/* Query human-readable GPU device name (e.g. "Qualcomm Adreno 830" / "Apple M..."). */
const char *elden_rgb10_metal_isp_device_name(const EldenRgb10MetalIsp *ctx);

/* Snapshot Metal ISP reuse & timing telemetry. */
void elden_rgb10_metal_isp_get_stats(const EldenRgb10MetalIsp *ctx, EldenRgb10MetalStats *out);

/* Render packed RGB10 frame into an IOSurface-backed '420f' CVPixelBuffer on the Metal GPU.
 * Updates st->awb_r/b + digital_trim identically to NEON, runs single-pass Metal compute
 * (bilinear crop/zoom/flip180 + BLC + radial LSC + AWB + 3x3 CCM + highlight-shoulder sRGB
 * + edge-preserving denoise + cored USM sharpen -> BT.709 NV12), waits for GPU completion,
 * and returns 0 on success or negative errno on any GPU/IOSurface error (caller falls back to NEON).
 *
 * NOTE: Caller should NOT hold CVPixelBufferLockBaseAddress during this call. */
int elden_rgb10_metal_isp_render_cvpb(EldenRgb10MetalIsp *ctx,
                                      EldenRgb10IspState *st,
                                      const uint32_t *src_rgb10,
                                      uint32_t src_w, uint32_t src_h,
                                      uint16_t black_level,
                                      bool flip180,
                                      CVPixelBufferRef dst_pb,
                                      const EldenRgb10MetalTuning *tuning,
                                      EldenRgb10FrameMetrics *metrics_out);

#ifdef __cplusplus
}
#endif

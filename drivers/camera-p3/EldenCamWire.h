/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared kernel <-> userspace binary frame wire format for TB322FC Dual Camera Phase 3.
 * Zero FP/SIMD; pure integer layout identical in arm64e XNU kernel and arm64e iPadOS userspace. */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_CAM_FRAME_MAGIC       0x4D414345u /* "ECAM" */
#define ELDEN_CAM_FRAME_VERSION     1u

#define ELDEN_CAM_SENSOR_NONE       0u
#define ELDEN_CAM_SENSOR_REAR       1u /* Samsung S5KJNS (4080x3072 -> 2040x1536 R10G10B10) */
#define ELDEN_CAM_SENSOR_FRONT      2u /* GalaxyCore GC08A8 (3264x2448 -> 1632x1224 R10G10B10) */

#define ELDEN_CAM_REAR_OUT_W        2040u
#define ELDEN_CAM_REAR_OUT_H        1536u
#define ELDEN_CAM_FRONT_OUT_W       1632u
#define ELDEN_CAM_FRONT_OUT_H       1224u
#define ELDEN_CAM_MAX_OUT_PIXELS    (ELDEN_CAM_REAR_OUT_W * ELDEN_CAM_REAR_OUT_H)
#define ELDEN_CAM_MAX_FRAME_BYTES   (64u + ELDEN_CAM_MAX_OUT_PIXELS * 4u)

/* 64-byte header followed by width*height uint32_t packed pixels:
 *   pixel = ((R10 & 0x3ff) << 20) | ((G10 & 0x3ff) << 10) | (B10 & 0x3ff) */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;
    uint32_t sensor_id;
    uint32_t width;
    uint32_t height;
    uint32_t rotation_deg;
    uint32_t black_level;
    uint32_t bayer_min;
    uint32_t bayer_max;
    uint32_t bayer_mean;
    uint32_t exp_lines;
    uint32_t gain_code;
    uint32_t payload_bytes;
    uint64_t timestamp_ns;
} EldenCamFrameHdr;

#ifdef __cplusplus
}
#endif

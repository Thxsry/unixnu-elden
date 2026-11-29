/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared Kernel <-> Userspace ABI for TB322FC Dual Camera Phase 3
 * (EldenCameraService / EldenCameraUserClient <-> /usr/libexec/EldenCamAssistant).
 *
 * Pure C11/C++17 fixed-layout ABI header with zero XNU-only or Foundation-only dependencies.
 * Every structure is explicitly padded and static-asserted so kernel and userspace never drift. */
#pragma once

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_CAM_ABI_MAGIC                 0x4543414du /* 'ECAM' */
#define ELDEN_CAM_ABI_VERSION               1u

#define ELDEN_CAM_SERVICE_CLASS_NAME        "EldenCameraService"
#define ELDEN_CAM_USERCLIENT_CLASS_NAME     "EldenCameraUserClient"

#define ELDEN_CAM_RING_SLOTS                4u
#define ELDEN_CAM_RING_HEADER_BYTES         4096u
#define ELDEN_CAM_RING_DMA_ALIGN            256u
#define ELDEN_CAM_MAX_SENSORS               2u
#define ELDEN_CAM_MAX_DEQUEUE_TIMEOUT_MS    5000u

/* Sensor indices exposed over IOUserClient. */
enum EldenCamAbiSensorId {
    ELDEN_CAM_SENSOR_REAR_S5KJNS  = 0u, /* 4080x3072 / 1920x1080 GRBG10, rot 90 CW, GT9764 AF */
    ELDEN_CAM_SENSOR_FRONT_GC08A8 = 1u, /* 3264x2448 / 1632x1224 RGGB10, rot 270 CW, fixed focus */
};

/* Mode indices aligned 1:1 with Phase 2 enum EldenCamModeId. */
enum EldenCamAbiModeId {
    ELDEN_CAM_MODE_S5KJNS_4080x3072 = 0u,
    ELDEN_CAM_MODE_S5KJNS_1920x1080 = 1u,
    ELDEN_CAM_MODE_GC08A8_3264x2448 = 2u,
    ELDEN_CAM_MODE_GC08A8_1632x1224 = 3u,
    ELDEN_CAM_MODE_COUNT            = 4u,
};

/* Bayer CFA order aligned 1:1 with Phase 2 enum EldenCamBayerOrder. */
enum EldenCamAbiBayer {
    ELDEN_CAM_BAYER_GRBG = 0u,
    ELDEN_CAM_BAYER_RGGB = 1u,
    ELDEN_CAM_BAYER_GBRG = 2u,
    ELDEN_CAM_BAYER_BGGR = 3u,
};

/* Shared memory mapping types passed to IOConnectMapMemory64 / clientMemoryForType.
 * All mappings are strictly READ-ONLY (kIOMapReadOnly) in userspace; state transitions
 * occur exclusively through validated IOUserClient external methods. */
enum EldenCamMemType {
    ELDEN_CAM_MEM_RING_HEADER = 0u, /* 4096 B EldenCamSharedRingHeader */
    ELDEN_CAM_MEM_SLOT_0      = 1u, /* Physically contiguous 256 B aligned RAW10 DMA slot 0 */
    ELDEN_CAM_MEM_SLOT_1      = 2u, /* Slot 1 */
    ELDEN_CAM_MEM_SLOT_2      = 3u, /* Slot 2 */
    ELDEN_CAM_MEM_SLOT_3      = 4u, /* Slot 3 */
    ELDEN_CAM_MEM_TYPE_COUNT  = 5u,
};
#define ELDEN_CAM_MEM_SLOT(idx)             (1u + (uint32_t)(idx))

/* Ring slot ownership state (kernel-authoritative). */
enum EldenCamSlotState {
    ELDEN_CAM_SLOT_FREE        = 0u, /* Available to submit to VFE-gen4 RDI DMA */
    ELDEN_CAM_SLOT_QUEUED_HW   = 1u, /* Programmed/queued in CSID/IFE DMA engine */
    ELDEN_CAM_SLOT_READY_USER  = 2u, /* DMA completed; waiting in ready FIFO for dequeue */
    ELDEN_CAM_SLOT_IN_USE_USER = 3u, /* Dequeued by userspace ISP; awaiting requeue */
};

/* Per-frame flags in EldenCamRingSlotMeta.flags. */
#define ELDEN_CAM_FRAME_FLAG_ERROR          (1u << 0)
#define ELDEN_CAM_FRAME_FLAG_DISCONTINUITY  (1u << 1)
#define ELDEN_CAM_FRAME_FLAG_OVERFLOW_REC   (1u << 2)
#define ELDEN_CAM_FRAME_FLAG_DROPPED_PRIOR  (1u << 3)

/* IOUserClient externalMethod selector indices. */
enum EldenCamUcSelector {
    ELDEN_CAM_UC_OPEN_SENSOR      = 0u, /* scalarIn[1]={sensor_id}, structOut=EldenCamSensorCaps */
    ELDEN_CAM_UC_CLOSE_SENSOR     = 1u, /* scalarIn[1]={sensor_id} */
    ELDEN_CAM_UC_START_STREAM     = 2u, /* structIn=EldenCamStreamStartReq, structOut=EldenCamStreamInfo */
    ELDEN_CAM_UC_STOP_STREAM      = 3u, /* scalarIn[1]={sensor_id} */
    ELDEN_CAM_UC_GET_RING_INFO    = 4u, /* scalarIn[1]={sensor_id}, structOut=EldenCamRingInfo */
    ELDEN_CAM_UC_DEQUEUE_FRAME    = 5u, /* scalarIn[2]={sensor_id, timeout_ms}, structOut=EldenCamRingSlotMeta */
    ELDEN_CAM_UC_REQUEUE_FRAME    = 6u, /* scalarIn[2]={sensor_id, slot_index} */
    ELDEN_CAM_UC_SET_EXP_GAIN     = 7u, /* structIn=EldenCamExpGainReq, structOut=EldenCamExpGainResp */
    ELDEN_CAM_UC_SET_FOCUS        = 8u, /* scalarIn[2]={sensor_id, pos}, scalarOut[1]={applied_pos} */
    ELDEN_CAM_UC_REGISTER_NOTIFY  = 9u, /* async: scalarIn[1]={sensor_id} (OSAsyncReference64 wakeup) */
    ELDEN_CAM_UC_SET_TEST_PATTERN = 10u,/* scalarIn[2]={sensor_id, pattern} */
    ELDEN_CAM_UC_GET_STATS        = 11u,/* scalarIn[1]={sensor_id}, structOut=EldenCamStreamStats */
    ELDEN_CAM_UC_SELECTOR_COUNT   = 12u,
};

/* Async frame-ready notification args delivered via IOUserClient::sendAsyncResult64WithOptions:
 *   args[0] = sensor_id
 *   args[1] = slot_index (0..3)
 *   args[2] = sequence
 *   args[3] = sof_host_ns */
#define ELDEN_CAM_ASYNC_NOTIFY_ARGS         4u

/* ==================== Fixed-Layout ABI Structures ==================== */

typedef struct {
    uint32_t abi_magic;
    uint32_t abi_version;
    uint32_t sensor_id;
    uint32_t has_vcm_af;            /* 1 for Rear S5KJNS (GT9764), 0 for Front GC08A8 */
    uint32_t full_width;
    uint32_t full_height;
    uint32_t preview_width;
    uint32_t preview_height;
    uint32_t bayer_order;
    uint32_t rotation_deg;          /* 90 CW rear, 270 CW front */
    uint32_t black_level_10b;       /* 64 */
    uint32_t default_fps;           /* 30 */
    uint32_t exposure_min;
    uint32_t exposure_max;
    uint32_t exposure_default;
    uint32_t gain_min;              /* Raw sensor code: S5KJNS 32, GC08A8 1024 */
    uint32_t gain_max;              /* Raw sensor code: S5KJNS 2048, GC08A8 16384 */
    uint32_t gain_default;
    uint32_t gain_unit_1x;          /* 32 for S5KJNS, 1024 for GC08A8 */
    uint32_t focus_max;             /* 1023 for GT9764, 0 for Front */
    uint32_t focus_default;         /* 512 for GT9764, 0 for Front */
    uint32_t chip_id;               /* Verified chip ID (0x38ee or 0x08a8) */
} EldenCamSensorCaps;

typedef struct {
    uint32_t sensor_id;
    uint32_t mode_id;
    uint32_t initial_exposure;      /* 0 => mode default */
    uint32_t initial_gain;          /* 0 => mode default */
    uint32_t initial_focus;         /* 0xffffffff => default (512) */
    uint32_t flags;                 /* Reserved (must be 0) */
} EldenCamStreamStartReq;

typedef struct {
    uint32_t sensor_id;
    uint32_t mode_id;
    uint32_t width;
    uint32_t height;
    uint32_t stride;                /* 16-byte aligned MIPI RAW10 bytes per line */
    uint32_t frame_bytes;           /* stride * height */
    uint32_t slot_bytes;            /* Actual allocated bytes per DMA slot (>= frame_bytes) */
    uint32_t slot_count;            /* ELDEN_CAM_RING_SLOTS (4) */
    uint32_t bayer_order;
    uint32_t rotation_deg;
    uint32_t black_level_10b;
    uint32_t fps;
    uint32_t vts;
    uint32_t exposure_lines;
    uint32_t analog_gain;
    uint32_t lens_position;
} EldenCamStreamInfo;

typedef struct {
    uint32_t abi_magic;
    uint32_t abi_version;
    uint32_t sensor_id;
    uint32_t mode_id;
    uint32_t slot_count;            /* 4 */
    uint32_t header_bytes;          /* 4096 */
    uint32_t slot_bytes;
    uint32_t frame_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t streaming;
} EldenCamRingInfo;

typedef struct {
    uint32_t sensor_id;
    uint32_t exposure_lines;        /* Desired coarse integration lines */
    uint32_t analog_gain_code;      /* Desired raw sensor gain code */
    uint32_t vts_opt;               /* 0 => keep current VTS */
} EldenCamExpGainReq;

typedef struct {
    uint32_t applied_vts;
    uint32_t applied_exposure;
    uint32_t applied_gain;
    uint32_t reserved;
} EldenCamExpGainResp;

typedef struct {
    uint64_t frames_captured;
    uint64_t frames_delivered;
    uint64_t frames_dropped_overrun;
    uint64_t frames_error;
    uint64_t csid_sof_count;
    uint64_t csid_eof_count;
    uint64_t overflow_recoveries;
    uint32_t hw_queued_count;
    uint32_t ready_count;
    uint32_t user_in_use_count;
    uint32_t free_count;
} EldenCamStreamStats;

/* Per-slot metadata block (exact 96 bytes, 8-byte aligned). */
typedef struct {
    uint32_t slot_index;            /* 0..3 */
    uint32_t state;                 /* enum EldenCamSlotState */
    uint32_t sequence;              /* Monotonic frame sequence number */
    uint32_t sensor_id;
    uint32_t mode_id;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t bytes_used;
    uint32_t data_size;
    uint32_t bayer_order;
    uint32_t black_level_10b;
    uint32_t rotation_deg;
    uint32_t exposure_lines;
    uint32_t analog_gain;
    uint32_t lens_position;
    uint32_t flags;                 /* ELDEN_CAM_FRAME_FLAG_* */
    uint32_t reserved0;
    uint64_t sof_host_ns;           /* Host monotonic timestamp (ns) at CSID SOF */
    uint64_t eof_host_ns;           /* Host monotonic timestamp (ns) at CSID EOF/BUF_DONE */
    uint64_t frame_id;              /* Monotonic kernel publication counter */
} EldenCamRingSlotMeta;

/* Shared 4096-byte control header mapped read-only into userspace (ELDEN_CAM_MEM_RING_HEADER). */
typedef struct {
    uint32_t magic;                 /* ELDEN_CAM_ABI_MAGIC */
    uint32_t version;               /* ELDEN_CAM_ABI_VERSION */
    uint32_t sensor_id;
    uint32_t mode_id;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t frame_bytes;
    uint32_t slot_bytes;
    uint32_t slot_count;            /* ELDEN_CAM_RING_SLOTS (4) */
    uint32_t bayer_order;
    uint32_t black_level_10b;
    uint32_t rotation_deg;
    uint32_t streaming;             /* 1 while stream is active */
    uint64_t produce_seq;           /* Incremented (release) whenever a frame becomes READY_USER */
    uint64_t consume_seq;           /* Incremented whenever userspace dequeues a frame */
    uint64_t drops_overrun;         /* Stale READY_USER slots reclaimed to feed HW ping-pong */
    uint64_t error_frames;
    uint64_t overflow_recoveries;
    EldenCamRingSlotMeta slots[ELDEN_CAM_RING_SLOTS];
} EldenCamSharedRingHeader;

#if defined(__cplusplus)
#define ELDEN_CAM_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define ELDEN_CAM_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

ELDEN_CAM_STATIC_ASSERT(sizeof(EldenCamSensorCaps) == 88u, "EldenCamSensorCaps ABI size");
ELDEN_CAM_STATIC_ASSERT(sizeof(EldenCamStreamStartReq) == 24u, "EldenCamStreamStartReq ABI size");
ELDEN_CAM_STATIC_ASSERT(sizeof(EldenCamStreamInfo) == 64u, "EldenCamStreamInfo ABI size");
ELDEN_CAM_STATIC_ASSERT(sizeof(EldenCamRingInfo) == 48u, "EldenCamRingInfo ABI size");
ELDEN_CAM_STATIC_ASSERT(sizeof(EldenCamExpGainReq) == 16u, "EldenCamExpGainReq ABI size");
ELDEN_CAM_STATIC_ASSERT(sizeof(EldenCamExpGainResp) == 16u, "EldenCamExpGainResp ABI size");
ELDEN_CAM_STATIC_ASSERT(sizeof(EldenCamStreamStats) == 72u, "EldenCamStreamStats ABI size");
ELDEN_CAM_STATIC_ASSERT(sizeof(EldenCamRingSlotMeta) == 96u, "EldenCamRingSlotMeta ABI size");
ELDEN_CAM_STATIC_ASSERT(sizeof(EldenCamSharedRingHeader) <= ELDEN_CAM_RING_HEADER_BYTES,
                        "EldenCamSharedRingHeader must fit in one 4096 B page");

#ifdef __cplusplus
}
#endif

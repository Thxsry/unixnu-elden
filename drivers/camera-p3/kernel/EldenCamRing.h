/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11 4-slot Shared DMA Ring State Machine for TB322FC Dual Camera Phase 3.
 *
 * Guarantees:
 *   - Strict ownership transitions: FREE -> QUEUED_HW -> READY_USER -> IN_USE_USER -> FREE.
 *   - Hardware ping-pong starvation immunity: if userspace stalls, oldest READY_USER frame can
 *     be atomically reclaimed (READY_USER -> FREE, drops_overrun++) so VFE-gen4 always keeps
 *     >= 2 buffers queued without overflowing or touching any IN_USE_USER buffer.
 *   - Strict bounds checks on every slot index; rejects double-requeue / wrong-state transitions.
 *   - Updates shared EldenCamSharedRingHeader (mapped RO to userspace) with release semantics.
 *
 * Zero FP/SIMD, zero heap allocation, zero __DATA_rw globals. */
#pragma once

#include "EldenCameraAbi.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    EldenCamSharedRingHeader *hdr; /* Caller-owned 4096 B shared page (may be DMA/IOMemory) */
    uint64_t slot_iova[ELDEN_CAM_RING_SLOTS];
    uint32_t slot_size[ELDEN_CAM_RING_SLOTS];
    uint32_t slot_state[ELDEN_CAM_RING_SLOTS];

    /* Circular FIFO of READY_USER slot indices (capacity = ELDEN_CAM_RING_SLOTS). */
    uint8_t  ready_fifo[ELDEN_CAM_RING_SLOTS];
    uint8_t  ready_head;
    uint8_t  ready_tail;
    uint8_t  ready_count;

    uint8_t  free_count;
    uint8_t  hw_queued_count;
    uint8_t  user_in_use_count;
    bool     initialized;
    bool     drop_flag_pending;

    uint64_t frames_captured;
    uint64_t frames_delivered;
    uint64_t frames_dropped_overrun;
    uint64_t frames_error;
    uint64_t overflow_recoveries;
    uint64_t next_frame_id;

    /* R40 Track 3D: Monotonic video timestamp & sequence-gap guard (pure integer, 0 ABI impact). */
    uint64_t last_sof_ns;
    uint64_t last_eof_ns;
    uint32_t last_sequence;
    bool     has_completed_frame;
    uint64_t pts_clamps;
    uint64_t seq_gaps;
    uint64_t max_frame_interval_ns;
} EldenCamRing;

typedef struct {
    uint32_t sensor_id;
    uint32_t mode_id;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t frame_bytes;
    uint32_t bayer_order;
    uint32_t black_level_10b;
    uint32_t rotation_deg;
    uint64_t slot_iova[ELDEN_CAM_RING_SLOTS];
    uint32_t slot_size[ELDEN_CAM_RING_SLOTS];
} EldenCamRingGeometry;

/* Initialize 4-slot ring and populate shared header page. Validates 256 B IOVA alignment
 * and slot_size[i] >= frame_bytes for all 4 slots. */
int elden_cam_ring_init(EldenCamRing *ring, EldenCamSharedRingHeader *hdr,
                        const EldenCamRingGeometry *geom);

/* Reset all 4 slots back to FREE and clear ready FIFO (for stop / overflow recovery). */
int elden_cam_ring_reset(EldenCamRing *ring, bool keep_stats);

/* Mark ring streaming flag in shared header. */
void elden_cam_ring_set_streaming(EldenCamRing *ring, bool streaming);

/* Claim one FREE slot for hardware DMA submission (FREE -> QUEUED_HW).
 * Returns 0 on success, -11 (EAGAIN) if no FREE slot exists. */
int elden_cam_ring_claim_for_hw(EldenCamRing *ring, uint32_t *slot_idx_out,
                                uint64_t *iova_out, uint32_t *size_out);

/* Reclaim the oldest READY_USER slot back to FREE (READY_USER -> FREE, drops_overrun++)
 * when hardware needs a buffer to keep ping-pong DMA fed. Never touches IN_USE_USER slots.
 * Returns 0 on success, -11 (EAGAIN) if no READY_USER slot exists. */
int elden_cam_ring_reclaim_oldest_ready(EldenCamRing *ring, uint32_t *slot_idx_out);

/* Roll back a QUEUED_HW slot back to FREE if hardware queue submission failed (QUEUED_HW -> FREE). */
int elden_cam_ring_cancel_hw(EldenCamRing *ring, uint32_t slot_idx);

/* Complete a hardware DMA slot (QUEUED_HW -> READY_USER), publishing metadata into shared header. */
int elden_cam_ring_on_hw_complete(EldenCamRing *ring, uint32_t slot_idx,
                                  uint32_t sequence, uint64_t sof_host_ns, uint64_t eof_host_ns,
                                  uint32_t exposure_lines, uint32_t analog_gain,
                                  uint32_t lens_position, uint32_t flags);

/* Dequeue oldest completed frame for userspace (READY_USER -> IN_USE_USER).
 * Returns 0 on success, -11 (EAGAIN) if no completed frame is ready. */
int elden_cam_ring_dequeue_user(EldenCamRing *ring, EldenCamRingSlotMeta *meta_out);

/* Return a userspace-consumed slot back to FREE (IN_USE_USER -> FREE).
 * Rejects out-of-range slot_idx (-22) or wrong state / double-requeue (-16). */
int elden_cam_ring_requeue_user(EldenCamRing *ring, uint32_t slot_idx);

/* Record an overflow recovery event in ring stats & shared header. */
void elden_cam_ring_note_overflow_recovery(EldenCamRing *ring);

/* Snapshot counters into ABI EldenCamStreamStats. */
void elden_cam_ring_get_stats(const EldenCamRing *ring, uint64_t sof_count, uint64_t eof_count,
                              EldenCamStreamStats *out);

/* Snapshot monotonic timestamp / sequence-gap diagnostics. */
void elden_cam_ring_get_timing_stats(const EldenCamRing *ring,
                                     uint64_t *pts_clamps_out,
                                     uint64_t *seq_gaps_out,
                                     uint64_t *max_interval_ns_out);

#ifdef __cplusplus
}
#endif

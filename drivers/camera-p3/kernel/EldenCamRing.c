/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11 4-slot Shared DMA Ring State Machine for TB322FC Dual Camera Phase 3.
 * Zero FP/SIMD, zero dynamic allocation, zero __DATA_rw globals. */

#include "EldenCamRing.h"

static void zero_bytes(void *ptr, size_t len)
{
    uint8_t *p = (uint8_t *)ptr;
    for (size_t i = 0; i < len; ++i) p[i] = 0u;
}

static bool geom_valid(const EldenCamRingGeometry *g)
{
    if (!g) return false;
    if (g->sensor_id >= ELDEN_CAM_MAX_SENSORS) return false;
    if (g->mode_id >= ELDEN_CAM_MODE_COUNT) return false;
    if (g->width == 0u || g->height == 0u || g->stride == 0u || g->frame_bytes == 0u) return false;
    if ((uint64_t)g->stride * (uint64_t)g->height > (uint64_t)g->frame_bytes) return false;
    for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
        if (g->slot_iova[i] == 0ULL) return false;
        if ((g->slot_iova[i] & (ELDEN_CAM_RING_DMA_ALIGN - 1u)) != 0ULL) return false;
        if (g->slot_size[i] < g->frame_bytes) return false;
    }
    return true;
}

int elden_cam_ring_init(EldenCamRing *ring, EldenCamSharedRingHeader *hdr,
                        const EldenCamRingGeometry *geom)
{
    if (!ring || !hdr || !geom_valid(geom)) return -22;

    zero_bytes(ring, sizeof(*ring));
    zero_bytes(hdr, ELDEN_CAM_RING_HEADER_BYTES);

    ring->hdr = hdr;
    hdr->magic           = ELDEN_CAM_ABI_MAGIC;
    hdr->version         = ELDEN_CAM_ABI_VERSION;
    hdr->sensor_id       = geom->sensor_id;
    hdr->mode_id         = geom->mode_id;
    hdr->width           = geom->width;
    hdr->height          = geom->height;
    hdr->stride          = geom->stride;
    hdr->frame_bytes     = geom->frame_bytes;
    hdr->slot_bytes      = geom->slot_size[0];
    hdr->slot_count      = ELDEN_CAM_RING_SLOTS;
    hdr->bayer_order     = geom->bayer_order;
    hdr->black_level_10b = geom->black_level_10b;
    hdr->rotation_deg    = geom->rotation_deg;
    hdr->streaming       = 0u;

    for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
        ring->slot_iova[i]  = geom->slot_iova[i];
        ring->slot_size[i]  = geom->slot_size[i];
        ring->slot_state[i] = ELDEN_CAM_SLOT_FREE;
        if (geom->slot_size[i] < hdr->slot_bytes) {
            hdr->slot_bytes = geom->slot_size[i];
        }
        EldenCamRingSlotMeta *m = &hdr->slots[i];
        m->slot_index      = i;
        m->state           = ELDEN_CAM_SLOT_FREE;
        m->sensor_id       = geom->sensor_id;
        m->mode_id         = geom->mode_id;
        m->width           = geom->width;
        m->height          = geom->height;
        m->stride          = geom->stride;
        m->data_size       = geom->slot_size[i];
        m->bayer_order     = geom->bayer_order;
        m->black_level_10b = geom->black_level_10b;
        m->rotation_deg    = geom->rotation_deg;
    }

    ring->free_count = ELDEN_CAM_RING_SLOTS;
    ring->next_frame_id = 1ULL;
    ring->initialized = true;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return 0;
}

int elden_cam_ring_reset(EldenCamRing *ring, bool keep_stats)
{
    if (!ring || !ring->initialized || !ring->hdr) return -22;

    ring->ready_head = 0u;
    ring->ready_tail = 0u;
    ring->ready_count = 0u;
    ring->hw_queued_count = 0u;
    ring->user_in_use_count = 0u;
    ring->free_count = ELDEN_CAM_RING_SLOTS;
    ring->drop_flag_pending = false;
    ring->last_sof_ns = 0ULL;
    ring->last_eof_ns = 0ULL;
    ring->last_sequence = 0u;
    ring->has_completed_frame = false;

    for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
        ring->slot_state[i] = ELDEN_CAM_SLOT_FREE;
        ring->hdr->slots[i].state = ELDEN_CAM_SLOT_FREE;
        ring->hdr->slots[i].bytes_used = 0u;
        ring->hdr->slots[i].flags = 0u;
    }

    if (!keep_stats) {
        ring->frames_captured = 0ULL;
        ring->frames_delivered = 0ULL;
        ring->frames_dropped_overrun = 0ULL;
        ring->frames_error = 0ULL;
        ring->overflow_recoveries = 0ULL;
        ring->next_frame_id = 1ULL;
        ring->pts_clamps = 0ULL;
        ring->seq_gaps = 0ULL;
        ring->max_frame_interval_ns = 0ULL;
        ring->hdr->produce_seq = 0ULL;
        ring->hdr->consume_seq = 0ULL;
        ring->hdr->drops_overrun = 0ULL;
        ring->hdr->error_frames = 0ULL;
        ring->hdr->overflow_recoveries = 0ULL;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return 0;
}

void elden_cam_ring_set_streaming(EldenCamRing *ring, bool streaming)
{
    if (!ring || !ring->initialized || !ring->hdr) return;
    __atomic_store_n(&ring->hdr->streaming, streaming ? 1u : 0u, __ATOMIC_RELEASE);
}

int elden_cam_ring_claim_for_hw(EldenCamRing *ring, uint32_t *slot_idx_out,
                                uint64_t *iova_out, uint32_t *size_out)
{
    if (!ring || !ring->initialized || !slot_idx_out) return -22;
    if (ring->free_count == 0u) return -11; /* EAGAIN */

    for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
        if (ring->slot_state[i] == ELDEN_CAM_SLOT_FREE) {
            ring->slot_state[i] = ELDEN_CAM_SLOT_QUEUED_HW;
            ring->free_count--;
            ring->hw_queued_count++;
            __atomic_store_n(&ring->hdr->slots[i].state, ELDEN_CAM_SLOT_QUEUED_HW, __ATOMIC_RELEASE);
            *slot_idx_out = i;
            if (iova_out) *iova_out = ring->slot_iova[i];
            if (size_out) *size_out = ring->slot_size[i];
            return 0;
        }
    }
    return -11;
}

int elden_cam_ring_reclaim_oldest_ready(EldenCamRing *ring, uint32_t *slot_idx_out)
{
    if (!ring || !ring->initialized) return -22;
    if (ring->ready_count == 0u) return -11; /* EAGAIN */

    const uint32_t idx = ring->ready_fifo[ring->ready_head];
    ring->ready_head = (uint8_t)((ring->ready_head + 1u) % ELDEN_CAM_RING_SLOTS);
    ring->ready_count--;

    if (idx >= ELDEN_CAM_RING_SLOTS || ring->slot_state[idx] != ELDEN_CAM_SLOT_READY_USER) {
        return -5; /* Internal invariant fault */
    }

    ring->slot_state[idx] = ELDEN_CAM_SLOT_FREE;
    ring->free_count++;
    ring->frames_dropped_overrun++;
    ring->drop_flag_pending = true;
    __atomic_store_n(&ring->hdr->slots[idx].state, ELDEN_CAM_SLOT_FREE, __ATOMIC_RELEASE);
    __atomic_store_n(&ring->hdr->drops_overrun, ring->frames_dropped_overrun, __ATOMIC_RELEASE);

    if (slot_idx_out) *slot_idx_out = idx;
    return 0;
}

int elden_cam_ring_cancel_hw(EldenCamRing *ring, uint32_t slot_idx)
{
    if (!ring || !ring->initialized || slot_idx >= ELDEN_CAM_RING_SLOTS) return -22;
    if (ring->slot_state[slot_idx] != ELDEN_CAM_SLOT_QUEUED_HW) return -16;

    ring->slot_state[slot_idx] = ELDEN_CAM_SLOT_FREE;
    ring->hw_queued_count--;
    ring->free_count++;
    __atomic_store_n(&ring->hdr->slots[slot_idx].state, ELDEN_CAM_SLOT_FREE, __ATOMIC_RELEASE);
    return 0;
}

int elden_cam_ring_on_hw_complete(EldenCamRing *ring, uint32_t slot_idx,
                                  uint32_t sequence, uint64_t sof_host_ns, uint64_t eof_host_ns,
                                  uint32_t exposure_lines, uint32_t analog_gain,
                                  uint32_t lens_position, uint32_t flags)
{
    if (!ring || !ring->initialized || !ring->hdr || slot_idx >= ELDEN_CAM_RING_SLOTS) return -22;
    if (ring->slot_state[slot_idx] != ELDEN_CAM_SLOT_QUEUED_HW) return -16;
    if (ring->ready_count >= ELDEN_CAM_RING_SLOTS) return -28;

    ring->hw_queued_count--;
    ring->frames_captured++;

    if (ring->drop_flag_pending) {
        flags |= ELDEN_CAM_FRAME_FLAG_DROPPED_PRIOR | ELDEN_CAM_FRAME_FLAG_DISCONTINUITY;
        ring->drop_flag_pending = false;
    }

    /* R40 Track 3D: Guarantee strictly monotonic SOF/EOF timestamps and flag sequence gaps
     * so continuous 30fps video recording never sees regressed PTS or silent drops. */
    if (ring->has_completed_frame) {
        if (sof_host_ns <= ring->last_sof_ns) {
            sof_host_ns = ring->last_sof_ns + 1000000ULL; /* +1 ms minimum monotonic increment */
            ring->pts_clamps++;
        }
        const uint64_t interval_ns = sof_host_ns - ring->last_sof_ns;
        if (interval_ns > ring->max_frame_interval_ns) {
            ring->max_frame_interval_ns = interval_ns;
        }
        if (sequence > ring->last_sequence + 1u) {
            flags |= ELDEN_CAM_FRAME_FLAG_DROPPED_PRIOR | ELDEN_CAM_FRAME_FLAG_DISCONTINUITY;
            ring->seq_gaps++;
        }
    }
    if (eof_host_ns < sof_host_ns) {
        eof_host_ns = sof_host_ns;
        ring->pts_clamps++;
    }
    ring->last_sof_ns = sof_host_ns;
    ring->last_eof_ns = eof_host_ns;
    ring->last_sequence = sequence;
    ring->has_completed_frame = true;

    if (flags & ELDEN_CAM_FRAME_FLAG_ERROR) {
        ring->frames_error++;
        __atomic_store_n(&ring->hdr->error_frames, ring->frames_error, __ATOMIC_RELEASE);
    }

    EldenCamRingSlotMeta *m = &ring->hdr->slots[slot_idx];
    m->sequence       = sequence;
    m->bytes_used     = ring->hdr->frame_bytes;
    m->exposure_lines = exposure_lines;
    m->analog_gain    = analog_gain;
    m->lens_position  = lens_position;
    m->flags          = flags;
    m->sof_host_ns    = sof_host_ns;
    m->eof_host_ns    = eof_host_ns;
    m->frame_id       = ring->next_frame_id++;

    ring->slot_state[slot_idx] = ELDEN_CAM_SLOT_READY_USER;
    ring->ready_fifo[ring->ready_tail] = (uint8_t)slot_idx;
    ring->ready_tail = (uint8_t)((ring->ready_tail + 1u) % ELDEN_CAM_RING_SLOTS);
    ring->ready_count++;

    __atomic_store_n(&m->state, ELDEN_CAM_SLOT_READY_USER, __ATOMIC_RELEASE);
    __atomic_store_n(&ring->hdr->produce_seq, ring->frames_captured, __ATOMIC_RELEASE);
    return 0;
}

int elden_cam_ring_dequeue_user(EldenCamRing *ring, EldenCamRingSlotMeta *meta_out)
{
    if (!ring || !ring->initialized || !ring->hdr || !meta_out) return -22;
    if (ring->ready_count == 0u) return -11; /* EAGAIN */

    const uint32_t idx = ring->ready_fifo[ring->ready_head];
    ring->ready_head = (uint8_t)((ring->ready_head + 1u) % ELDEN_CAM_RING_SLOTS);
    ring->ready_count--;

    if (idx >= ELDEN_CAM_RING_SLOTS || ring->slot_state[idx] != ELDEN_CAM_SLOT_READY_USER) {
        return -5;
    }

    ring->slot_state[idx] = ELDEN_CAM_SLOT_IN_USE_USER;
    ring->user_in_use_count++;
    ring->frames_delivered++;

    EldenCamRingSlotMeta *m = &ring->hdr->slots[idx];
    __atomic_store_n(&m->state, ELDEN_CAM_SLOT_IN_USE_USER, __ATOMIC_RELEASE);
    __atomic_store_n(&ring->hdr->consume_seq, ring->frames_delivered, __ATOMIC_RELEASE);

    *meta_out = *m;
    return 0;
}

int elden_cam_ring_requeue_user(EldenCamRing *ring, uint32_t slot_idx)
{
    if (!ring || !ring->initialized || !ring->hdr || slot_idx >= ELDEN_CAM_RING_SLOTS) return -22;
    if (ring->slot_state[slot_idx] != ELDEN_CAM_SLOT_IN_USE_USER) return -16; /* EBUSY / double requeue */

    ring->slot_state[slot_idx] = ELDEN_CAM_SLOT_FREE;
    ring->user_in_use_count--;
    ring->free_count++;
    __atomic_store_n(&ring->hdr->slots[slot_idx].state, ELDEN_CAM_SLOT_FREE, __ATOMIC_RELEASE);
    return 0;
}

void elden_cam_ring_note_overflow_recovery(EldenCamRing *ring)
{
    if (!ring || !ring->initialized || !ring->hdr) return;
    ring->overflow_recoveries++;
    __atomic_store_n(&ring->hdr->overflow_recoveries, ring->overflow_recoveries, __ATOMIC_RELEASE);
}

void elden_cam_ring_get_stats(const EldenCamRing *ring, uint64_t sof_count, uint64_t eof_count,
                              EldenCamStreamStats *out)
{
    if (!ring || !out) return;
    out->frames_captured        = ring->frames_captured;
    out->frames_delivered       = ring->frames_delivered;
    out->frames_dropped_overrun = ring->frames_dropped_overrun;
    out->frames_error           = ring->frames_error;
    out->csid_sof_count         = sof_count;
    out->csid_eof_count         = eof_count;
    out->overflow_recoveries    = ring->overflow_recoveries;
    out->hw_queued_count        = ring->hw_queued_count;
    out->ready_count            = ring->ready_count;
    out->user_in_use_count      = ring->user_in_use_count;
    out->free_count             = ring->free_count;
}

void elden_cam_ring_get_timing_stats(const EldenCamRing *ring,
                                     uint64_t *pts_clamps_out,
                                     uint64_t *seq_gaps_out,
                                     uint64_t *max_interval_ns_out)
{
    if (!ring) return;
    if (pts_clamps_out) *pts_clamps_out = ring->pts_clamps;
    if (seq_gaps_out) *seq_gaps_out = ring->seq_gaps;
    if (max_interval_ns_out) *max_interval_ns_out = ring->max_frame_interval_ns;
}

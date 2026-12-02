/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan unit tests for TB322FC Phase 3 Shared 4-slot DMA Ring & Kernel ABI. */

#include "EldenCamRing.h"
#include "EldenCameraAbi.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_passed = 0;

#define RUN_TEST(fn)                \
    do {                            \
        fn();                       \
        g_passed++;                 \
        printf("[PASS] %s\n", #fn); \
    } while (0)

static EldenCamRingGeometry make_rear_geom(void)
{
    EldenCamRingGeometry g;
    memset(&g, 0, sizeof(g));
    g.sensor_id       = ELDEN_CAM_SENSOR_REAR_S5KJNS;
    g.mode_id         = ELDEN_CAM_MODE_S5KJNS_4080x3072;
    g.width           = 4080u;
    g.height          = 3072u;
    g.stride          = 5104u;
    g.frame_bytes     = 5104u * 3072u;
    g.bayer_order     = ELDEN_CAM_BAYER_GRBG;
    g.black_level_10b = 64u;
    g.rotation_deg    = 90u;
    for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
        g.slot_iova[i] = 0x90000000ULL + (uint64_t)i * 0x01000000ULL;
        g.slot_size[i] = 0x01000000u; /* 16 MiB > 15,679,488 B */
    }
    return g;
}

static void assert_ring_conservation(const EldenCamRing *r)
{
    const uint32_t total = (uint32_t)r->free_count + (uint32_t)r->hw_queued_count +
                           (uint32_t)r->ready_count + (uint32_t)r->user_in_use_count;
    assert(total == ELDEN_CAM_RING_SLOTS);
    uint32_t c_free = 0u, c_hw = 0u, c_rdy = 0u, c_usr = 0u;
    for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
        assert(r->slot_state[i] == r->hdr->slots[i].state);
        switch (r->slot_state[i]) {
            case ELDEN_CAM_SLOT_FREE:        c_free++; break;
            case ELDEN_CAM_SLOT_QUEUED_HW:   c_hw++; break;
            case ELDEN_CAM_SLOT_READY_USER:  c_rdy++; break;
            case ELDEN_CAM_SLOT_IN_USE_USER: c_usr++; break;
            default: assert(0);
        }
    }
    assert(c_free == r->free_count);
    assert(c_hw == r->hw_queued_count);
    assert(c_rdy == r->ready_count);
    assert(c_usr == r->user_in_use_count);
}

static void test_abi_and_geometry_validation(void)
{
    uint8_t page[ELDEN_CAM_RING_HEADER_BYTES];
    EldenCamSharedRingHeader *hdr = (EldenCamSharedRingHeader *)page;
    EldenCamRing ring;
    EldenCamRingGeometry g = make_rear_geom();

    assert(elden_cam_ring_init(&ring, hdr, &g) == 0);
    assert(hdr->magic == ELDEN_CAM_ABI_MAGIC);
    assert(hdr->version == ELDEN_CAM_ABI_VERSION);
    assert(hdr->slot_count == 4u);
    assert(hdr->frame_bytes == 5104u * 3072u);
    assert_ring_conservation(&ring);

    /* Unaligned IOVA (not 256-byte aligned) rejected. */
    EldenCamRingGeometry bad = g;
    bad.slot_iova[2] += 128u;
    assert(elden_cam_ring_init(&ring, hdr, &bad) == -22);

    /* Undersized DMA slot rejected. */
    bad = g;
    bad.slot_size[3] = g.frame_bytes - 16u;
    assert(elden_cam_ring_init(&ring, hdr, &bad) == -22);

    /* Invalid sensor / mode rejected. */
    bad = g;
    bad.sensor_id = ELDEN_CAM_MAX_SENSORS;
    assert(elden_cam_ring_init(&ring, hdr, &bad) == -22);
}

static void test_full_steady_state_wraparound_1000_frames(void)
{
    uint8_t page[ELDEN_CAM_RING_HEADER_BYTES];
    EldenCamSharedRingHeader *hdr = (EldenCamSharedRingHeader *)page;
    EldenCamRing ring;
    EldenCamRingGeometry g = make_rear_geom();
    assert(elden_cam_ring_init(&ring, hdr, &g) == 0);
    elden_cam_ring_set_streaming(&ring, true);
    assert(hdr->streaming == 1u);

    /* Prime 2 HW ping-pong slots (0 and 1). */
    uint32_t hw_fifo[4];
    uint32_t hw_head = 0u, hw_tail = 0u, hw_n = 0u;
    for (int i = 0; i < 2; ++i) {
        uint32_t idx = 99u;
        uint64_t iova = 0ULL;
        uint32_t sz = 0u;
        assert(elden_cam_ring_claim_for_hw(&ring, &idx, &iova, &sz) == 0);
        assert(iova == g.slot_iova[idx] && sz == g.slot_size[idx]);
        hw_fifo[hw_tail] = idx;
        hw_tail = (hw_tail + 1u) % 4u;
        hw_n++;
    }
    assert_ring_conservation(&ring);

    for (uint32_t seq = 1u; seq <= 1000u; ++seq) {
        /* Claim 3rd buffer for HW before completing oldest HW slot. */
        uint32_t next_idx = 99u;
        assert(elden_cam_ring_claim_for_hw(&ring, &next_idx, NULL, NULL) == 0);
        hw_fifo[hw_tail] = next_idx;
        hw_tail = (hw_tail + 1u) % 4u;
        hw_n++;

        /* Complete oldest HW slot. */
        const uint32_t done_idx = hw_fifo[hw_head];
        hw_head = (hw_head + 1u) % 4u;
        hw_n--;
        const uint64_t sof = (uint64_t)seq * 33333333ULL;
        const uint64_t eof = sof + 15000000ULL;
        assert(elden_cam_ring_on_hw_complete(&ring, done_idx, seq, sof, eof,
                                             3008u, 256u, 512u, 0u) == 0);
        assert_ring_conservation(&ring);

        /* Userspace dequeues and requeues immediately. */
        EldenCamRingSlotMeta meta;
        assert(elden_cam_ring_dequeue_user(&ring, &meta) == 0);
        assert(meta.slot_index == done_idx);
        assert(meta.sequence == seq);
        assert(meta.state == ELDEN_CAM_SLOT_IN_USE_USER);
        assert(meta.exposure_lines == 3008u && meta.analog_gain == 256u && meta.lens_position == 512u);
        assert(meta.sof_host_ns == sof && meta.eof_host_ns == eof);
        assert(meta.flags == 0u);
        assert_ring_conservation(&ring);

        assert(elden_cam_ring_requeue_user(&ring, meta.slot_index) == 0);
        assert_ring_conservation(&ring);
    }

    assert(hw_n == 2u);
    EldenCamStreamStats st;
    elden_cam_ring_get_stats(&ring, 1000u, 1000u, &st);
    assert(st.frames_captured == 1000u);
    assert(st.frames_delivered == 1000u);
    assert(st.frames_dropped_overrun == 0u);
    assert(st.hw_queued_count == 2u && st.free_count == 2u);
}

static void test_slow_consumer_reclaim_and_drop_flags(void)
{
    uint8_t page[ELDEN_CAM_RING_HEADER_BYTES];
    EldenCamSharedRingHeader *hdr = (EldenCamSharedRingHeader *)page;
    EldenCamRing ring;
    EldenCamRingGeometry g = make_rear_geom();
    assert(elden_cam_ring_init(&ring, hdr, &g) == 0);

    /* Claim all 4 slots into HW, complete 2 -> ready_count=2, hw_queued=2, free=0. */
    uint32_t s[4];
    for (int i = 0; i < 4; ++i) assert(elden_cam_ring_claim_for_hw(&ring, &s[i], NULL, NULL) == 0);
    assert(elden_cam_ring_claim_for_hw(&ring, &s[0], NULL, NULL) == -11); /* No free slots */

    assert(elden_cam_ring_on_hw_complete(&ring, s[0], 1u, 100u, 200u, 1000u, 64u, 512u, 0u) == 0);
    assert(elden_cam_ring_on_hw_complete(&ring, s[1], 2u, 300u, 400u, 1000u, 64u, 512u, 0u) == 0);
    assert_ring_conservation(&ring);

    /* Userspace holds slot s[0] IN_USE_USER (slow ISP!). */
    EldenCamRingSlotMeta m0;
    assert(elden_cam_ring_dequeue_user(&ring, &m0) == 0);
    assert(m0.slot_index == s[0] && m0.sequence == 1u);

    /* Hardware needs a free slot: reclaim oldest READY_USER -> must reclaim s[1], NEVER s[0]! */
    uint32_t reclaimed = 99u;
    assert(elden_cam_ring_reclaim_oldest_ready(&ring, &reclaimed) == 0);
    assert(reclaimed == s[1]);
    assert(ring.slot_state[s[0]] == ELDEN_CAM_SLOT_IN_USE_USER);
    assert(ring.frames_dropped_overrun == 1u);
    assert_ring_conservation(&ring);

    /* Next reclaimed attempt fails (-11) since ready FIFO is empty (never steals IN_USE_USER!). */
    assert(elden_cam_ring_reclaim_oldest_ready(&ring, &reclaimed) == -11);

    /* Re-claim s[1] for HW and complete s[2]: next frame MUST carry DROPPED_PRIOR | DISCONTINUITY. */
    uint32_t next_hw = 99u;
    assert(elden_cam_ring_claim_for_hw(&ring, &next_hw, NULL, NULL) == 0);
    assert(next_hw == s[1]);
    assert(elden_cam_ring_on_hw_complete(&ring, s[2], 3u, 500u, 600u, 1200u, 128u, 500u, 0u) == 0);

    EldenCamRingSlotMeta m2;
    assert(elden_cam_ring_dequeue_user(&ring, &m2) == 0);
    assert(m2.slot_index == s[2] && m2.sequence == 3u);
    assert((m2.flags & ELDEN_CAM_FRAME_FLAG_DROPPED_PRIOR) != 0u);
    assert((m2.flags & ELDEN_CAM_FRAME_FLAG_DISCONTINUITY) != 0u);
    assert_ring_conservation(&ring);
}

static void test_malicious_requeue_cancel_and_reset(void)
{
    uint8_t page[ELDEN_CAM_RING_HEADER_BYTES];
    EldenCamSharedRingHeader *hdr = (EldenCamSharedRingHeader *)page;
    EldenCamRing ring;
    EldenCamRingGeometry g = make_rear_geom();
    assert(elden_cam_ring_init(&ring, hdr, &g) == 0);

    /* Out-of-bounds and wrong-state requeue attempts must be rejected cleanly. */
    assert(elden_cam_ring_requeue_user(&ring, 4u) == -22);
    assert(elden_cam_ring_requeue_user(&ring, 0xffffffffu) == -22);
    assert(elden_cam_ring_requeue_user(&ring, 0u) == -16); /* FREE, not IN_USE_USER */

    uint32_t idx = 99u;
    assert(elden_cam_ring_claim_for_hw(&ring, &idx, NULL, NULL) == 0);
    assert(elden_cam_ring_requeue_user(&ring, idx) == -16); /* QUEUED_HW, not IN_USE_USER */

    /* Cancel HW submission rollback -> FREE. */
    assert(elden_cam_ring_cancel_hw(&ring, idx) == 0);
    assert(ring.free_count == 4u && ring.hw_queued_count == 0u);
    assert(elden_cam_ring_cancel_hw(&ring, idx) == -16); /* Double cancel rejected */

    /* Complete -> dequeue -> requeue -> double requeue rejected! */
    assert(elden_cam_ring_claim_for_hw(&ring, &idx, NULL, NULL) == 0);
    assert(elden_cam_ring_on_hw_complete(&ring, idx, 7u, 10u, 20u, 200u, 32u, 512u,
                                         ELDEN_CAM_FRAME_FLAG_ERROR) == 0);
    assert(ring.frames_error == 1u);
    assert(elden_cam_ring_requeue_user(&ring, idx) == -16); /* READY_USER, not IN_USE_USER */

    EldenCamRingSlotMeta m;
    assert(elden_cam_ring_dequeue_user(&ring, &m) == 0);
    assert(elden_cam_ring_requeue_user(&ring, idx) == 0);
    assert(elden_cam_ring_requeue_user(&ring, idx) == -16); /* Double requeue rejected! */

    /* Overflow recovery note & reset preserves stats when keep_stats=true. */
    elden_cam_ring_note_overflow_recovery(&ring);
    assert(elden_cam_ring_reset(&ring, true) == 0);
    assert(ring.free_count == 4u && ring.overflow_recoveries == 1u && hdr->overflow_recoveries == 1u);
    assert(elden_cam_ring_reset(&ring, false) == 0);
    assert(ring.frames_captured == 0u && ring.overflow_recoveries == 0u);
    assert_ring_conservation(&ring);
}

static void test_video_timestamp_monotonicity_and_seq_gaps(void)
{
    uint8_t page[ELDEN_CAM_RING_HEADER_BYTES];
    EldenCamSharedRingHeader *hdr = (EldenCamSharedRingHeader *)page;
    EldenCamRing ring;
    EldenCamRingGeometry g = make_rear_geom();
    assert(elden_cam_ring_init(&ring, hdr, &g) == 0);
    elden_cam_ring_set_streaming(&ring, true);

    const struct {
        uint32_t seq;
        uint64_t sof;
        uint64_t eof;
        bool     expect_drop_flag;
    } cases[] = {
        { 1u, 1000000000ULL, 1015000000ULL, false },
        { 2u, 1033333333ULL, 1048333333ULL, false },
        /* Regressed SOF (< prev SOF) & inverted EOF (< SOF) -> clamped strictly monotonic! */
        { 3u, 1020000000ULL, 1010000000ULL, false },
        /* Duplicate SOF (== prev clamped SOF) -> bumped by +1 ms! */
        { 4u, 1034333333ULL, 1050000000ULL, false },
        /* Hardware sequence skip (4 -> 7) -> DROPPED_PRIOR | DISCONTINUITY flagged! */
        { 7u, 1166666666ULL, 1180000000ULL, true  },
    };

    uint64_t prev_sof = 0ULL;
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint32_t idx = 99u;
        assert(elden_cam_ring_claim_for_hw(&ring, &idx, NULL, NULL) == 0);
        assert(elden_cam_ring_on_hw_complete(&ring, idx, cases[i].seq,
                                             cases[i].sof, cases[i].eof,
                                             3008u, 128u, 496u, 0u) == 0);
        EldenCamRingSlotMeta m;
        assert(elden_cam_ring_dequeue_user(&ring, &m) == 0);
        assert(m.sof_host_ns > prev_sof);
        assert(m.eof_host_ns >= m.sof_host_ns);
        if (cases[i].expect_drop_flag) {
            assert((m.flags & ELDEN_CAM_FRAME_FLAG_DROPPED_PRIOR) != 0u);
            assert((m.flags & ELDEN_CAM_FRAME_FLAG_DISCONTINUITY) != 0u);
        } else {
            assert((m.flags & ELDEN_CAM_FRAME_FLAG_DROPPED_PRIOR) == 0u);
        }
        prev_sof = m.sof_host_ns;
        assert(elden_cam_ring_requeue_user(&ring, m.slot_index) == 0);
        assert_ring_conservation(&ring);
    }

    uint64_t clamps = 0ULL, seq_gaps = 0ULL, max_int = 0ULL;
    elden_cam_ring_get_timing_stats(&ring, &clamps, &seq_gaps, &max_int);
    assert(clamps >= 3ULL);   /* regressed SOF + inverted EOF + duplicate SOF */
    assert(seq_gaps == 1ULL); /* seq 4 -> 7 */
    assert(max_int > 100000000ULL);

    /* Reset with keep_stats=false clears timing telemetry too. */
    assert(elden_cam_ring_reset(&ring, false) == 0);
    elden_cam_ring_get_timing_stats(&ring, &clamps, &seq_gaps, &max_int);
    assert(clamps == 0ULL && seq_gaps == 0ULL && max_int == 0ULL);
}

int main(void)
{
    RUN_TEST(test_abi_and_geometry_validation);
    RUN_TEST(test_full_steady_state_wraparound_1000_frames);
    RUN_TEST(test_slow_consumer_reclaim_and_drop_flags);
    RUN_TEST(test_malicious_requeue_cancel_and_reset);
    RUN_TEST(test_video_timestamp_monotonicity_and_seq_gaps);
    printf("\nAll %d Phase 3 DMA Ring & ABI host tests PASSED (ASan/UBSan clean).\n", g_passed);
    return 0;
}

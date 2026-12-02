/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan+UBSan Simulation Tests for TB322FC GT9764 Rear CDAF V2 Controller:
 *   1. Live failure replay (AE ramp mean 346->224, gain 256->151 + 3-frame VCM/DMA lag + noise)
 *      proving convergence near 512 instead of drifting into blurry macro 896.
 *   2. Multi-peak 2D optical defocus convergence (320, 480, 620, 740) with 3-frame lag + noise
 *      and parabolic sub-step interpolation.
 *   3. Brightness-normalized sharpness invariance under exposure changes + gain noise deadband.
 *   4. Flat / low-contrast noisy wall -> clean hyperfocal sweet-spot lock (496), never macro wall.
 *   5. Post-lock cooldown (45 frames), transient glitch immunity (<15 frames), and genuine
 *      sustained scene-change retrigger (>=15 frames) converging to a new distance. */

#include "EldenIsp.h"

#include <assert.h>
#include <math.h>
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

/* Deterministic LCG PRNG for reproducible sensor noise under ASan/UBSan. */
static uint32_t g_rng = 0x12345678u;
static inline float rand_signed_unit(void)
{
    g_rng = g_rng * 1664525u + 1013904223u;
    /* Sum of 2 uniforms -> triangular zero-mean noise in [-1..+1]. */
    float u1 = (float)((g_rng >> 8) & 0xffffu) / 65535.0f;
    g_rng = g_rng * 1664525u + 1013904223u;
    float u2 = (float)((g_rng >> 8) & 0xffffu) / 65535.0f;
    return (u1 + u2) - 1.0f;
}

static void render_defocused_scene_y(uint8_t *y_buf, uint32_t w, uint32_t h,
                                     double sigma, double brightness_scale,
                                     double noise_amp, bool textured)
{
    uint8_t *tmp = (uint8_t *)malloc((size_t)w * h);
    assert(tmp);

    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            double base = 128.0;
            if (textured) {
                bool chk = (((x / 12u) ^ (y / 12u)) & 1u) != 0u;
                bool stripe = ((x % 14u) < 7u) && (y > h / 3u && y < (2u * h) / 3u);
                base = chk ? 185.0 : 72.0;
                if (stripe) base = (base > 128.0) ? 205.0 : 52.0;
            }
            double v = base * brightness_scale;
            if (v < 0.0) v = 0.0;
            if (v > 255.0) v = 255.0;
            tmp[(size_t)y * w + x] = (uint8_t)(v + 0.5);
        }
    }

    if (sigma < 0.25 || !textured) {
        for (size_t i = 0u; i < (size_t)w * h; ++i) {
            double v = (double)tmp[i] + noise_amp * (double)rand_signed_unit();
            if (v < 0.0) v = 0.0;
            if (v > 255.0) v = 255.0;
            y_buf[i] = (uint8_t)(v + 0.5);
        }
        free(tmp);
        return;
    }

    int rad = (int)ceil(sigma * 2.5);
    if (rad > 14) rad = 14;
    double kern[29];
    double ksum = 0.0;
    for (int d = -rad; d <= rad; ++d) {
        kern[d + rad] = exp(-0.5 * ((double)d / sigma) * ((double)d / sigma));
        ksum += kern[d + rad];
    }
    for (int i = 0; i <= 2 * rad; ++i) kern[i] /= ksum;

    double *horiz = (double *)malloc((size_t)w * h * sizeof(double));
    assert(horiz);
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            double acc = 0.0;
            for (int dx = -rad; dx <= rad; ++dx) {
                int xx = (int)x + dx;
                if (xx < 0) xx = 0;
                if (xx >= (int)w) xx = (int)w - 1;
                acc += kern[dx + rad] * (double)tmp[(size_t)y * w + (uint32_t)xx];
            }
            horiz[(size_t)y * w + x] = acc;
        }
    }
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            double acc = 0.0;
            for (int dy = -rad; dy <= rad; ++dy) {
                int yy = (int)y + dy;
                if (yy < 0) yy = 0;
                if (yy >= (int)h) yy = (int)h - 1;
                acc += kern[dy + rad] * horiz[(size_t)yy * w + x];
            }
            acc += noise_amp * (double)rand_signed_unit();
            if (acc < 0.0) acc = 0.0;
            if (acc > 255.0) acc = 255.0;
            y_buf[(size_t)y * w + x] = (uint8_t)(acc + 0.5);
        }
    }
    free(horiz);
    free(tmp);
}

/* Simulates full 3-frame TB322FC VCM pipeline lag:
 *   Frame f issues focus:D -> async sysctl acks at frame f+1 -> lens mechanically settles &
 *   sensor integrates next exposure -> visible in DMA frame f+3! */
typedef struct {
    uint16_t hist[8];
    uint32_t head;
    uint16_t cmd_dac;
    uint32_t ack_seq;
    bool     in_flight;
    uint32_t pending_ack_frame;
} VcmPipelineSim;

static void sim_init(VcmPipelineSim *sim, uint16_t init_dac)
{
    memset(sim, 0, sizeof(*sim));
    for (int i = 0; i < 8; ++i) sim->hist[i] = init_dac;
    sim->cmd_dac = init_dac;
}

static uint16_t sim_tick_and_get_optical_dac(VcmPipelineSim *sim, uint32_t frame_seq)
{
    if (sim->in_flight && frame_seq >= sim->pending_ack_frame) {
        sim->in_flight = false;
        sim->ack_seq = frame_seq;
    }
    sim->hist[sim->head & 7u] = sim->cmd_dac;
    /* Optical frame seen at frame_seq reflects lens position from 3 frames earlier! */
    uint16_t opt_dac = sim->hist[(sim->head - 3u) & 7u];
    sim->head++;
    return opt_dac;
}

static void sim_issue_move(VcmPipelineSim *sim, uint16_t new_dac, uint32_t frame_seq)
{
    sim->cmd_dac = new_dac;
    sim->in_flight = true;
    sim->pending_ack_frame = frame_seq + 1u;
}

/* ==================== Test 1: Live Failure Replay (AE Ramp + Lag + Noise) ==================== */

static void test_live_ae_ramp_replay_no_macro_drift(void)
{
    const uint32_t w = 240u, h = 180u;
    uint8_t *y_buf = (uint8_t *)malloc((size_t)w * h);
    assert(y_buf);

    EldenCdafV2State af;
    elden_cdaf_v2_init(&af, ELDEN_CDAF_INIT_DAC);
    VcmPipelineSim sim;
    sim_init(&sim, ELDEN_CDAF_INIT_DAC);

    const double true_peak = 512.0;
    uint32_t moved_during_ae_ramp = 0u;

    for (uint32_t f = 1u; f <= 160u; ++f) {
        uint16_t opt_dac = sim_tick_and_get_optical_dac(&sim, f);

        /* Replay exact live TB322FC AE ramp over frames 1..12:
         * mean 346 -> 224, exp 3008 -> 2871, gain 256 -> 151. */
        double t = (f <= 12u) ? ((double)(f - 1u) / 11.0) : 1.0;
        uint16_t bayer_mean = (uint16_t)(346.0 - 122.0 * t + 0.5);
        uint32_t exp_lines  = (uint32_t)(3008.0 - 137.0 * t + 0.5);
        uint32_t gain_code  = (uint32_t)(256.0 - 105.0 * t + 0.5);
        double bright_scale = (double)bayer_mean / 224.0;
        double noise_amp = 2.0 + (double)gain_code / 40.0;

        double sigma = fabs((double)opt_dac - true_peak) / 55.0;
        render_defocused_scene_y(y_buf, w, h, sigma, bright_scale, noise_amp, true);

        EldenCdafRoiMetrics roi;
        elden_isp_cdaf_roi_metrics(y_buf, w, w, h, gain_code, &roi);

        EldenCdafV2FrameCtx ctx;
        ctx.frame_seq = f;
        ctx.bayer_mean = bayer_mean;
        ctx.exp_lines = exp_lines;
        ctx.gain_code = gain_code;
        ctx.focus_ack_seq = sim.ack_seq;
        ctx.focus_in_flight = sim.in_flight;

        uint16_t next_dac = af.cur_dac;
        const char *ev = NULL;
        if (elden_cdaf_v2_step(&af, &roi, &ctx, &next_dac, &ev)) {
            if (f <= 10u) moved_during_ae_ramp++;
            assert(next_dac >= ELDEN_CDAF_V2_MIN_DAC && next_dac <= ELDEN_CDAF_V2_MAX_DAC);
            sim_issue_move(&sim, next_dac, f);
        }
        if (af.phase == EldenCdafV2Locked && af.lock_baseline_valid) break;
    }

    printf("  [REPLAY] AE-ramp moves=%u locked=%u reason=%d (target=512, moves=%u)\n",
           moved_during_ae_ramp, af.locked_dac, (int)af.lock_reason, af.moves_issued);
    assert(moved_during_ae_ramp == 0u);
    assert(af.phase == EldenCdafV2Locked);
    assert(af.lock_reason == EldenCdafV2LockOpticalPeak);
    assert(abs((int)af.locked_dac - 512) <= 10);

    free(y_buf);
}

/* ==================== Test 2: Multi-Peak Convergence with Lag + Parabolic Peak ==================== */

static void test_multi_peak_convergence_with_lag_and_noise(void)
{
    const uint32_t w = 240u, h = 180u;
    uint8_t *y_buf = (uint8_t *)malloc((size_t)w * h);
    assert(y_buf);

    const int peaks[4] = { 320, 480, 620, 740 };
    for (int pi = 0; pi < 4; ++pi) {
        EldenCdafV2State af;
        elden_cdaf_v2_init(&af, ELDEN_CDAF_INIT_DAC);
        VcmPipelineSim sim;
        sim_init(&sim, ELDEN_CDAF_INIT_DAC);

        for (uint32_t f = 1u; f <= 160u; ++f) {
            uint16_t opt_dac = sim_tick_and_get_optical_dac(&sim, f);
            double sigma = fabs((double)opt_dac - (double)peaks[pi]) / 52.0;
            render_defocused_scene_y(y_buf, w, h, sigma, 1.0, 4.5, true);

            EldenCdafRoiMetrics roi;
            elden_isp_cdaf_roi_metrics(y_buf, w, w, h, 160u, &roi);

            EldenCdafV2FrameCtx ctx = {
                .frame_seq = f,
                .bayer_mean = 256u,
                .exp_lines = 2800u,
                .gain_code = 160u,
                .focus_ack_seq = sim.ack_seq,
                .focus_in_flight = sim.in_flight,
            };
            uint16_t next_dac = af.cur_dac;
            if (elden_cdaf_v2_step(&af, &roi, &ctx, &next_dac, NULL)) {
                sim_issue_move(&sim, next_dac, f);
            }
            if (af.phase == EldenCdafV2Locked && af.lock_baseline_valid) break;
        }

        int err = abs((int)af.locked_dac - peaks[pi]);
        printf("  [MULTI-PEAK] true=%d -> locked=%u (err=%d DAC, moves=%u)\n",
               peaks[pi], af.locked_dac, err, af.moves_issued);
        assert(af.phase == EldenCdafV2Locked);
        assert(af.lock_reason == EldenCdafV2LockOpticalPeak);
        assert(err <= 10);
    }

    free(y_buf);
}

/* ==================== Test 3: Brightness Invariance & Noise Deadband ==================== */

static void test_brightness_normalization_and_noise_deadband(void)
{
    const uint32_t w = 240u, h = 180u;
    uint8_t *y_dim = (uint8_t *)malloc((size_t)w * h);
    uint8_t *y_mid = (uint8_t *)malloc((size_t)w * h);
    uint8_t *y_hi  = (uint8_t *)malloc((size_t)w * h);
    uint8_t *y_flat_noisy = (uint8_t *)malloc((size_t)w * h);
    assert(y_dim && y_mid && y_hi && y_flat_noisy);

    render_defocused_scene_y(y_dim, w, h, 1.5, 0.60, 0.0, true);
    render_defocused_scene_y(y_mid, w, h, 1.5, 1.00, 0.0, true);
    render_defocused_scene_y(y_hi,  w, h, 1.5, 1.30, 0.0, true);
    render_defocused_scene_y(y_flat_noisy, w, h, 0.0, 0.50, 4.0, false);

    EldenCdafRoiMetrics m_dim, m_mid, m_hi, m_noise;
    elden_isp_cdaf_roi_metrics(y_dim, w, w, h, 64u,  &m_dim);
    elden_isp_cdaf_roi_metrics(y_mid, w, w, h, 64u,  &m_mid);
    elden_isp_cdaf_roi_metrics(y_hi,  w, w, h, 64u,  &m_hi);
    elden_isp_cdaf_roi_metrics(y_flat_noisy, w, w, h, 480u, &m_noise);

    /* Raw unnormalized energy jumps >4x across brightness; norm_score stays tightly bounded! */
    double raw_ratio = (double)m_hi.raw_sharpness / (double)(m_dim.raw_sharpness ? m_dim.raw_sharpness : 1ULL);
    double norm_ratio = (double)m_hi.norm_score / (double)(m_dim.norm_score ? m_dim.norm_score : 1ULL);
    printf("  [NORM] raw hi/dim=%.2fx, norm hi/dim=%.2fx, flat-noisy high-gain norm=%llu\n",
           raw_ratio, norm_ratio, (unsigned long long)m_noise.norm_score);
    assert(raw_ratio > 3.0);
    assert(norm_ratio > 0.70 && norm_ratio < 1.45);
    /* High-gain flat noisy wall MUST be crushed below absolute contrast floor! */
    assert(m_noise.norm_score < ELDEN_CDAF_V2_MIN_PEAK_SCORE);

    free(y_dim); free(y_mid); free(y_hi); free(y_flat_noisy);
}

/* ==================== Test 4: Flat / Low-Contrast Hyperfocal Fallback ==================== */

static void test_flat_scene_hyperfocal_fallback(void)
{
    const uint32_t w = 240u, h = 180u;
    uint8_t *y_buf = (uint8_t *)malloc((size_t)w * h);
    assert(y_buf);

    EldenCdafV2State af;
    elden_cdaf_v2_init(&af, ELDEN_CDAF_INIT_DAC);
    VcmPipelineSim sim;
    sim_init(&sim, ELDEN_CDAF_INIT_DAC);

    for (uint32_t f = 1u; f <= 140u; ++f) {
        (void)sim_tick_and_get_optical_dac(&sim, f);
        /* Blank noisy indoor wall -> zero optical edges regardless of VCM DAC! */
        render_defocused_scene_y(y_buf, w, h, 0.0, 0.90, 5.0, false);

        EldenCdafRoiMetrics roi;
        elden_isp_cdaf_roi_metrics(y_buf, w, w, h, 240u, &roi);
        EldenCdafV2FrameCtx ctx = {
            .frame_seq = f,
            .bayer_mean = 250u,
            .exp_lines = 2900u,
            .gain_code = 240u,
            .focus_ack_seq = sim.ack_seq,
            .focus_in_flight = sim.in_flight,
        };
        uint16_t next_dac = af.cur_dac;
        if (elden_cdaf_v2_step(&af, &roi, &ctx, &next_dac, NULL)) {
            sim_issue_move(&sim, next_dac, f);
        }
        if (af.phase == EldenCdafV2Locked && af.lock_baseline_valid) break;
    }

    printf("  [FLAT-WALL] locked=%u reason=%d (expected hyperfocal=%u)\n",
           af.locked_dac, (int)af.lock_reason, ELDEN_CDAF_V2_HYPERFOCAL_DAC);
    assert(af.phase == EldenCdafV2Locked);
    assert(af.lock_reason == EldenCdafV2LockHyperfocalFallback);
    assert(af.locked_dac == ELDEN_CDAF_V2_HYPERFOCAL_DAC);

    free(y_buf);
}

/* ==================== Test 5: Cooldown, Glitch Immunity & Sustained Scene Retrigger ==================== */

static void test_cooldown_glitch_immunity_and_retrigger(void)
{
    const uint32_t w = 240u, h = 180u;
    uint8_t *y_buf = (uint8_t *)malloc((size_t)w * h);
    assert(y_buf);

    EldenCdafV2State af;
    elden_cdaf_v2_init(&af, ELDEN_CDAF_INIT_DAC);
    VcmPipelineSim sim;
    sim_init(&sim, ELDEN_CDAF_INIT_DAC);

    double cur_true_peak = 360.0;
    uint32_t f = 1u;

    /* 1. Converge to initial peak 360. */
    for (; f <= 160u; ++f) {
        uint16_t opt_dac = sim_tick_and_get_optical_dac(&sim, f);
        double sigma = fabs((double)opt_dac - cur_true_peak) / 52.0;
        render_defocused_scene_y(y_buf, w, h, sigma, 1.0, 3.0, true);
        EldenCdafRoiMetrics roi;
        elden_isp_cdaf_roi_metrics(y_buf, w, w, h, 128u, &roi);
        EldenCdafV2FrameCtx ctx = { f, 256u, 2800u, 128u, sim.ack_seq, sim.in_flight };
        uint16_t next_dac = af.cur_dac;
        if (elden_cdaf_v2_step(&af, &roi, &ctx, &next_dac, NULL)) sim_issue_move(&sim, next_dac, f);
        if (af.phase == EldenCdafV2Locked && af.lock_baseline_valid) { f++; break; }
    }
    assert(af.phase == EldenCdafV2Locked && abs((int)af.locked_dac - 360) <= 10);

    /* 2. Burn through cooldown (45 frames) on steady scene -> must stay locked! */
    for (uint32_t c = 0u; c < ELDEN_CDAF_V2_LOCK_COOLDOWN; ++c, ++f) {
        uint16_t opt_dac = sim_tick_and_get_optical_dac(&sim, f);
        double sigma = fabs((double)opt_dac - cur_true_peak) / 52.0;
        render_defocused_scene_y(y_buf, w, h, sigma, 1.0, 3.0, true);
        EldenCdafRoiMetrics roi;
        elden_isp_cdaf_roi_metrics(y_buf, w, w, h, 128u, &roi);
        EldenCdafV2FrameCtx ctx = { f, 256u, 2800u, 128u, sim.ack_seq, sim.in_flight };
        uint16_t next_dac = af.cur_dac;
        assert(!elden_cdaf_v2_step(&af, &roi, &ctx, &next_dac, NULL));
        assert(af.phase == EldenCdafV2Locked);
    }

    /* 3. Inject 14 frames of severe transient defocus (1 frame short of threshold 15) -> stay locked! */
    for (uint32_t g = 0u; g < ELDEN_CDAF_V2_RETRIGGER_FRAMES - 1u; ++g, ++f) {
        (void)sim_tick_and_get_optical_dac(&sim, f);
        render_defocused_scene_y(y_buf, w, h, 6.0, 1.0, 3.0, true);
        EldenCdafRoiMetrics roi;
        elden_isp_cdaf_roi_metrics(y_buf, w, w, h, 128u, &roi);
        EldenCdafV2FrameCtx ctx = { f, 256u, 2800u, 128u, sim.ack_seq, sim.in_flight };
        uint16_t next_dac = af.cur_dac;
        assert(!elden_cdaf_v2_step(&af, &roi, &ctx, &next_dac, NULL));
        assert(af.phase == EldenCdafV2Locked);
    }
    /* One sharp frame resets change_streak to 0! */
    {
        uint16_t opt_dac = sim_tick_and_get_optical_dac(&sim, f);
        render_defocused_scene_y(y_buf, w, h, fabs((double)opt_dac - cur_true_peak) / 52.0, 1.0, 3.0, true);
        EldenCdafRoiMetrics roi;
        elden_isp_cdaf_roi_metrics(y_buf, w, w, h, 128u, &roi);
        EldenCdafV2FrameCtx ctx = { f, 256u, 2800u, 128u, sim.ack_seq, sim.in_flight };
        uint16_t next_dac = af.cur_dac;
        assert(!elden_cdaf_v2_step(&af, &roi, &ctx, &next_dac, NULL));
        assert(af.change_streak == 0u);
        f++;
    }

    /* 4. Genuine scene distance shift: 360 -> 660 sustained -> retriggers & locks near 660! */
    cur_true_peak = 660.0;
    bool retriggered = false;
    uint32_t end_f = f + 220u;
    for (; f < end_f; ++f) {
        uint16_t opt_dac = sim_tick_and_get_optical_dac(&sim, f);
        double sigma = fabs((double)opt_dac - cur_true_peak) / 52.0;
        render_defocused_scene_y(y_buf, w, h, sigma, 1.0, 3.0, true);
        EldenCdafRoiMetrics roi;
        elden_isp_cdaf_roi_metrics(y_buf, w, w, h, 128u, &roi);
        EldenCdafV2FrameCtx ctx = { f, 256u, 2800u, 128u, sim.ack_seq, sim.in_flight };
        uint16_t next_dac = af.cur_dac;
        const char *ev = NULL;
        if (elden_cdaf_v2_step(&af, &roi, &ctx, &next_dac, &ev)) {
            sim_issue_move(&sim, next_dac, f);
        }
        if (ev && strcmp(ev, "retrigger") == 0) retriggered = true;
        if (retriggered && af.phase == EldenCdafV2Locked && af.lock_baseline_valid) break;
    }

    printf("  [RETRIGGER] retriggered=%d new_locked=%u (target=660, sweeps=%u)\n",
           retriggered ? 1 : 0, af.locked_dac, af.sweeps_completed);
    assert(retriggered);
    assert(af.phase == EldenCdafV2Locked);
    assert(af.sweeps_completed == 2u);
    assert(abs((int)af.locked_dac - 660) <= 10);

    free(y_buf);
}

int main(void)
{
    RUN_TEST(test_live_ae_ramp_replay_no_macro_drift);
    RUN_TEST(test_multi_peak_convergence_with_lag_and_noise);
    RUN_TEST(test_brightness_normalization_and_noise_deadband);
    RUN_TEST(test_flat_scene_hyperfocal_fallback);
    RUN_TEST(test_cooldown_glitch_immunity_and_retrigger);
    printf("ALL %d CDAF V2 SIMULATION TESTS PASSED\n", g_passed);
    return 0;
}

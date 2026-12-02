/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Userspace NEON + Scalar Reference ISP Pipeline for TB322FC Dual Camera Phase 3:
 *   MIPI BAYER10 unpack -> Black-Level Subtraction -> Malvar-He-Cutler 5x5 Debayer
 *   -> Grey-World AWB -> sRGB Gamma 2.2 LUT -> 0/90/180/270 CW Rotation -> NV12 (420f)
 *   + Closed-Loop Auto-Exposure (AE) feedback controller.
 *
 * Shared between EldenCamAssistant (CPU NEON fallback + AE/AWB control math) and host unit tests. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_ISP_AWB_UNITY_Q8      256u  /* 1.0x in Q8.8 fixed point */
#define ELDEN_ISP_AWB_MIN_Q8        128u  /* 0.5x clamp */
#define ELDEN_ISP_AWB_MAX_Q8        1024u /* 4.0x clamp */
#define ELDEN_ISP_HIST_BINS         16u

enum EldenIspBayer {
    EldenIspBayerGRBG = 0, /* Rear S5KJNS */
    EldenIspBayerRGGB = 1, /* Front GC08A8 */
    EldenIspBayerGBRG = 2,
    EldenIspBayerBGGR = 3,
};

enum EldenIspMatrix {
    EldenIspMatrixBt709Full = 0, /* Default for iPadOS 420f / AVFoundation */
    EldenIspMatrixBt601Full = 1,
};

typedef struct {
    uint32_t width;             /* Input sensor width (even, >= 8) */
    uint32_t height;            /* Input sensor height (even, >= 8) */
    uint32_t raw_stride;        /* MIPI RAW10 input row stride in bytes */
    enum EldenIspBayer bayer;
    enum EldenIspMatrix matrix;
    uint16_t black_level_10b;   /* Nominal 64 */
    uint16_t rotation_deg;      /* 0, 90, 180, or 270 (clockwise) */
    uint16_t awb_gain_r_q8;     /* Q8.8 fixed-point R gain (256 = 1.0x; 0 => 256) */
    uint16_t awb_gain_g_q8;     /* Q8.8 fixed-point G gain (256 = 1.0x; 0 => 256) */
    uint16_t awb_gain_b_q8;     /* Q8.8 fixed-point B gain (256 = 1.0x; 0 => 256) */
    bool     apply_gamma;       /* true => sRGB 2.2 OETF LUT */
} EldenIspConfig;

typedef struct {
    uint64_t sum_r;             /* Linear post-BLC R sum across non-clipped samples */
    uint64_t sum_g;             /* Linear post-BLC G sum */
    uint64_t sum_b;             /* Linear post-BLC B sum */
    uint64_t awb_samples;       /* Number of grey-world samples included */
    uint64_t luma_sum;          /* Sum of output 8-bit Y values */
    uint64_t luma_samples;      /* Total output Y pixels counted */
    uint32_t hist[ELDEN_ISP_HIST_BINS]; /* 16-bin histogram of output Y (bin = Y >> 4) */
    uint8_t  mean_y;            /* Average output Y [0..255] */
    uint8_t  p50_y;             /* Approximate median output Y from 16-bin histogram */
} EldenIspStats;

typedef struct {
    uint16_t gain_r_q8;
    uint16_t gain_g_q8;
    uint16_t gain_b_q8;
    uint8_t  smooth_num;        /* Temporal blend numerator (default 1 of 4 => 25% step/frame) */
    uint8_t  smooth_den;
} EldenIspAwbState;

typedef struct {
    uint32_t exposure_min;
    uint32_t exposure_max;
    uint32_t gain_min;          /* Raw sensor code (S5KJNS: 32, GC08A8: 1024) */
    uint32_t gain_max;          /* Raw sensor code (S5KJNS: 2048, GC08A8: 16384) */
    uint32_t gain_unit_1x;      /* Raw code per 1.0x gain (S5KJNS: 32, GC08A8: 1024) */
    uint8_t  target_y;          /* Target post-gamma mean Y (default 118 / 255) */
    uint8_t  deadband_y;        /* Hysteresis +/- deadband around target_y (default 10) */

    uint32_t cur_exposure;
    uint32_t cur_gain;
    uint32_t frames_settled;
} EldenIspAeState;

/* Compute output NV12 dimensions after 0/90/180/270 CW rotation. Returns 0 on success. */
int elden_isp_output_dims(uint32_t in_w, uint32_t in_h, uint16_t rotation_deg,
                          uint32_t *out_w, uint32_t *out_h);

/* Exact sRGB 10-bit linear [0..1023] -> 8-bit sRGB [0..255] LUT lookup. */
uint8_t elden_isp_srgb_lut_lookup(uint16_t linear10);

/* Extended 11-bit linear [0..2047] (1023 = 1.0) -> 8-bit sRGB with smooth C2 highlight
 * shoulder roll-off above 0.80 (exact IEC 61966-2-1 sRGB for x <= 0.80). */
uint8_t elden_isp_srgb_shoulder_lut_lookup(uint16_t linear11);

/* Unpack one MIPI RAW10 line (5 bytes / 4 pixels) and subtract black level + rescale to [0..1023].
 * Uses ARM64 NEON when available; scalar fallback otherwise. */
int elden_isp_unpack_blc_line_neon(const uint8_t *in_mipi, uint16_t *out_lin10,
                                   uint32_t width, uint16_t black_level_10b);
int elden_isp_unpack_blc_line_scalar(const uint8_t *in_mipi, uint16_t *out_lin10,
                                     uint32_t width, uint16_t black_level_10b);

/* Full frame ISP: RAW10 -> BLC -> Malvar-He-Cutler 5x5 debayer -> AWB -> Gamma -> Rotation -> NV12.
 * Writes optional AWB/AE statistics into *stats_out if non-NULL.
 * Output buffer dimensions MUST match elden_isp_output_dims(cfg->width, cfg->height, cfg->rotation_deg). */
int elden_isp_process_frame_scalar(const EldenIspConfig *cfg,
                                   const uint8_t *raw10,
                                   uint8_t *nv12_y, uint32_t y_stride,
                                   uint8_t *nv12_uv, uint32_t uv_stride,
                                   EldenIspStats *stats_out);

int elden_isp_process_frame_neon(const EldenIspConfig *cfg,
                                 const uint8_t *raw10,
                                 uint8_t *nv12_y, uint32_t y_stride,
                                 uint8_t *nv12_uv, uint32_t uv_stride,
                                 EldenIspStats *stats_out);

/* Initialize and update Grey-World AWB controller from frame statistics. */
void elden_isp_awb_init(EldenIspAwbState *awb);
void elden_isp_awb_update(EldenIspAwbState *awb, const EldenIspStats *stats);

/* Initialize and step closed-loop Auto-Exposure (AE) controller.
 * Returns true if exposure or gain changed and should be pushed to sensor over CCI. */
void elden_isp_ae_init(EldenIspAeState *ae,
                       uint32_t exp_min, uint32_t exp_max, uint32_t exp_init,
                       uint32_t gain_min, uint32_t gain_max, uint32_t gain_init,
                       uint32_t gain_unit_1x);
bool elden_isp_ae_step(EldenIspAeState *ae, const EldenIspStats *stats,
                       uint32_t *next_exp_out, uint32_t *next_gain_out);

/* Utility: pack 10-bit pixel line to MIPI RAW10 (used by synthetic test generators). */
int elden_isp_pack_raw10_line(const uint16_t *in_px, uint8_t *out_mipi, uint32_t width);

/* ==================== Phase C2: Packed R10G10B10 NEON ISP + CDAF ==================== */

#define ELDEN_ISP_SENSOR_REAR       1u /* Samsung S5KJNS */
#define ELDEN_ISP_SENSOR_FRONT      2u /* GalaxyCore GC08A8 */

#define ELDEN_CDAF_MIN_DAC          64u
#define ELDEN_CDAF_MAX_DAC          960u
#define ELDEN_CDAF_INIT_DAC         512u
#define ELDEN_CDAF_CHANGE_PCT       18u
#define ELDEN_CDAF_CHANGE_STREAK    6u

typedef struct {
    int32_t  ccm_q10[3][3]; /* Per-sensor D65 3x3 CCM in Q10 (each row sums to 1024) */
    uint16_t lsc_k1_q10;    /* Radial LSC linear r^2 coefficient (Q10) */
    uint16_t lsc_k2_q10;    /* Radial LSC quartic r^4 coefficient (Q10) */
    bool     default_flip180;
} EldenRgb10SensorProfile;

typedef struct {
    uint32_t sensor_id;
    EldenRgb10SensorProfile profile;
    double   awb_r;          /* Temporal IIR R gain (alpha = 0.15) */
    double   awb_b;          /* Temporal IIR B gain (alpha = 0.15) */
    bool     awb_initialized;
    double   digital_trim;   /* Gentle [0.90..1.15] trim (1.0 inside AE deadband) */
    double   zoom_factor;    /* Digital center-crop zoom factor in [1.0..5.0] */

    /* Cached horizontal bilinear & LSC tables for zero-overhead per-frame reuse. */
    uint32_t cached_src_w;
    uint32_t cached_src_h;
    uint32_t cached_dst_w;
    uint32_t cached_dst_h;
    bool     cached_flip180;
    double   cached_zoom;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t crop_w;
    uint32_t crop_h;
    uint16_t *x0_tab;
    uint16_t *x1_tab;
    uint16_t *wx_q8_tab;
    uint16_t *rx2_q12_tab;
} EldenRgb10IspState;

typedef struct {
    uint64_t cdaf_sharpness; /* Tenengrad/Sobel focus energy over center 36%x44% ROI */
    uint8_t  cdaf_roi_luma;  /* Mean 8-bit Y inside center 36%x44% ROI */
    uint32_t awb_samples;
    double   awb_gain_r;
    double   awb_gain_b;
    double   digital_trim;
} EldenRgb10FrameMetrics;

enum EldenCdafPhase {
    EldenCdafIdle = 0,
    EldenCdafProbeInit,
    EldenCdafProbeDir,
    EldenCdafClimb,
    EldenCdafLocked,
};

typedef struct {
    enum EldenCdafPhase phase;
    uint16_t cur_dac;
    uint16_t best_dac;
    uint16_t step;
    int8_t   dir;
    uint64_t best_score;
    uint64_t prev_score;
    bool     has_prev;
    uint64_t locked_sharpness;
    uint8_t  locked_luma;
    uint8_t  change_streak;
    uint32_t steps_taken;
    uint32_t sweeps_completed;
} EldenCdafState;

/* Return canonical per-sensor CCM + radial quadratic LSC + orientation profile. */
EldenRgb10SensorProfile elden_rgb10_sensor_profile(uint32_t sensor_id);

/* Initialize / reset / destroy packed R10G10B10 ISP state (frees cached resize tables). */
void elden_rgb10_isp_init(EldenRgb10IspState *st, uint32_t sensor_id);
void elden_rgb10_isp_reset(EldenRgb10IspState *st);
void elden_rgb10_isp_set_zoom(EldenRgb10IspState *st, double zoom_factor);
void elden_rgb10_isp_destroy(EldenRgb10IspState *st);

/* Aspect-preserving center crop + bilinear resize + 0/180 flip + radial LSC + temporal IIR AWB
 * + 3x3 CCM + exact IEC 61966-2-1 sRGB 1/2.4 LUT -> BT.709 full-range NV12 (420f)
 * + optional Tenengrad/Sobel sharpness metric over center 36%x44% ROI. */
int elden_rgb10_isp_to_nv12_neon(EldenRgb10IspState *st,
                                 const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                 uint16_t black_level, bool flip180,
                                 uint8_t *nv12_y, size_t y_stride,
                                 uint8_t *nv12_uv, size_t uv_stride,
                                 uint32_t dst_w, uint32_t dst_h,
                                 bool compute_cdaf, EldenRgb10FrameMetrics *metrics_out);

int elden_rgb10_isp_to_nv12_scalar(EldenRgb10IspState *st,
                                   const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                   uint16_t black_level, bool flip180,
                                   uint8_t *nv12_y, size_t y_stride,
                                   uint8_t *nv12_uv, size_t uv_stride,
                                   uint32_t dst_w, uint32_t dst_h,
                                   bool compute_cdaf, EldenRgb10FrameMetrics *metrics_out);

/* High-resolution still capture ISP path: identical zoom/crop/flip/LSC/AWB/CCM/sRGB pipeline -> RGBA8888.
 * Preserves converged AWB/trim when st->awb_initialized is already true; runs AWB otherwise. */
int elden_rgb10_isp_to_rgba_neon(EldenRgb10IspState *st,
                                 const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                 uint16_t black_level, bool flip180,
                                 uint8_t *rgba_out, size_t rgba_stride,
                                 uint32_t dst_w, uint32_t dst_h);

int elden_rgb10_isp_to_rgba_scalar(EldenRgb10IspState *st,
                                   const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                   uint16_t black_level, bool flip180,
                                   uint8_t *rgba_out, size_t rgba_stride,
                                   uint32_t dst_w, uint32_t dst_h);

/* Compute aspect-preserving center crop + digital zoom rectangle (shared by NEON & Metal ISP). */
void elden_rgb10_compute_crop(uint32_t src_w, uint32_t src_h,
                              uint32_t dst_w, uint32_t dst_h,
                              double zoom_factor,
                              uint32_t *crop_x_out, uint32_t *crop_y_out,
                              uint32_t *crop_w_out, uint32_t *crop_h_out);

/* Stride-4 damped Grey-World AWB + gentle [0.90..1.15] trim update (shared by NEON & Metal ISP). */
void elden_rgb10_update_awb_and_trim(EldenRgb10IspState *st,
                                     const uint32_t *src_rgb10, uint32_t src_w, uint32_t src_h,
                                     uint16_t black_level, uint32_t *samples_out);

/* Compute Tenengrad/Sobel focus sharpness & mean luma over center 36%x44% ROI of an NV12 Y plane. */
uint64_t elden_isp_cdaf_roi_sharpness(const uint8_t *nv12_y, size_t y_stride,
                                      uint32_t width, uint32_t height,
                                      uint8_t *roi_luma_out);

/* Legacy CDAF coarse-to-fine hill-climb controller (kept for test_isp_c2 compatibility). */
void elden_cdaf_init(EldenCdafState *af, uint16_t init_dac);
void elden_cdaf_trigger(EldenCdafState *af);
bool elden_cdaf_step(EldenCdafState *af, uint64_t sharpness, uint8_t roi_luma,
                     uint16_t *next_dac_out);

/* ==================== Phase C3: Deterministic Bounded Global-Sweep CDAF V2 ==================== */

#define ELDEN_CDAF_V2_MIN_DAC             240u
#define ELDEN_CDAF_V2_MAX_DAC             848u
#define ELDEN_CDAF_V2_COARSE_MIN_DAC      256u
#define ELDEN_CDAF_V2_COARSE_MAX_DAC      832u
#define ELDEN_CDAF_V2_COARSE_STEP          64u
#define ELDEN_CDAF_V2_COARSE_POINTS        10u /* 256, 320, 384, 448, 512, 576, 640, 704, 768, 832 */
#define ELDEN_CDAF_V2_FINE_HALF_SPAN       48u
#define ELDEN_CDAF_V2_FINE_STEP            16u
#define ELDEN_CDAF_V2_FINE_MAX_POINTS       7u /* peak -48..+48 step 16 */
#define ELDEN_CDAF_V2_HYPERFOCAL_DAC      496u /* Proven razor-sharp 1.5-3m sweet spot (~460-512) */
#define ELDEN_CDAF_V2_SETTLE_FRAMES         3u /* >= 3 frames after VCM sysctl ack */
#define ELDEN_CDAF_V2_AE_MIN_FRAMES         5u
#define ELDEN_CDAF_V2_AE_MAX_WAIT          24u
#define ELDEN_CDAF_V2_AE_TARGET_MEAN      260u /* Kernel AE target center (EldenCamIfeRdi.c) */
#define ELDEN_CDAF_V2_AE_TOL_PCT           20u /* [208..312] */
#define ELDEN_CDAF_V2_FLAT_RATIO_PCT      115u /* peak/min < 1.15 => flat scene hyperfocal lock */
#define ELDEN_CDAF_V2_MIN_PEAK_SCORE       80ULL
#define ELDEN_CDAF_V2_RETRIGGER_DROP_PCT   25u
#define ELDEN_CDAF_V2_RETRIGGER_JUMP_PCT   45u
#define ELDEN_CDAF_V2_RETRIGGER_LUMA_PCT   22u
#define ELDEN_CDAF_V2_RETRIGGER_FRAMES     15u
#define ELDEN_CDAF_V2_LOCK_COOLDOWN        45u

/* Tap-to-Focus ROI metering fractions */
#define ELDEN_CDAF_DEFAULT_ROI_W_FRAC      0.40f /* Default central 40% x 40% ROI */
#define ELDEN_CDAF_DEFAULT_ROI_H_FRAC      0.40f
#define ELDEN_CDAF_TAP_ROI_W_FRAC          0.24f /* Focused 24% x 24% window around tapped (x, y) */
#define ELDEN_CDAF_TAP_ROI_H_FRAC          0.24f
#define ELDEN_CDAF_ROI_MIN_FRAC            0.10f
#define ELDEN_CDAF_ROI_MAX_FRAC            0.80f

typedef struct {
    float norm_x;      /* Normalized ROI center X in [0.0..1.0] (0.5 = image center) */
    float norm_y;      /* Normalized ROI center Y in [0.0..1.0] (0.5 = image center) */
    float width_frac;  /* ROI width fraction of frame width in [0.10..0.80] */
    float height_frac; /* ROI height fraction of frame height in [0.10..0.80] */
    bool  custom;      /* false = default center 40%x40%, true = tap-to-focus ROI */
} EldenCdafFocusRoi;

typedef struct {
    uint64_t norm_score;    /* Brightness-normalized, deadband-filtered Tenengrad energy */
    uint64_t raw_sharpness; /* Unnormalized deadband-filtered Tenengrad energy */
    uint8_t  roi_luma;      /* Mean Y in active CDAF ROI */
    uint8_t  roi_stddev;    /* Stddev of Y in active CDAF ROI */
    uint16_t noise_thresh;  /* Effective gradient deadband applied */
} EldenCdafRoiMetrics;

enum EldenCdafV2Phase {
    EldenCdafV2WaitAe = 0,
    EldenCdafV2CoarseSweep,
    EldenCdafV2FineSweep,
    EldenCdafV2Locked,
};

enum EldenCdafV2LockReason {
    EldenCdafV2LockNone = 0,
    EldenCdafV2LockOpticalPeak,
    EldenCdafV2LockHyperfocalFallback,
};

typedef struct {
    uint32_t frame_seq;       /* Current sensor frame sequence (hdr->seq) */
    uint16_t bayer_mean;      /* Kernel AE weighted/bayer 10-bit mean (target ~260) */
    uint32_t exp_lines;       /* Active sensor exposure lines */
    uint32_t gain_code;       /* Active sensor gain code (S5KJNS: 32 = 1x) */
    uint32_t focus_ack_seq;   /* Latest frame_seq when last focus:<dac> sysctl completed */
    bool     focus_in_flight; /* True while focus:<dac> sysctl is still running async */
} EldenCdafV2FrameCtx;

typedef struct {
    enum EldenCdafV2Phase phase;
    enum EldenCdafV2LockReason lock_reason;
    uint16_t cur_dac;
    uint16_t target_dac;
    uint16_t locked_dac;

    /* AE stability tracking */
    uint32_t stream_frames;
    uint32_t ae_wait_frames;
    uint32_t ae_stable_streak;
    uint16_t prev_bayer_mean;
    uint32_t prev_exp_lines;
    uint32_t prev_gain_code;
    bool     has_prev_ae;

    /* Pipeline settle tracking */
    uint32_t settle_frames;
    bool     waiting_settle;

    /* Bounded global coarse sweep table */
    uint16_t coarse_dacs[ELDEN_CDAF_V2_COARSE_POINTS];
    uint64_t coarse_scores[ELDEN_CDAF_V2_COARSE_POINTS];
    uint32_t coarse_idx;
    uint32_t coarse_peak_idx;
    uint64_t coarse_peak_score;
    uint64_t coarse_min_score;

    /* Fine sweep around coarse peak + parabolic interpolation */
    uint16_t fine_dacs[ELDEN_CDAF_V2_FINE_MAX_POINTS];
    uint64_t fine_scores[ELDEN_CDAF_V2_FINE_MAX_POINTS];
    uint32_t fine_count;
    uint32_t fine_idx;
    uint32_t fine_peak_idx;
    uint64_t fine_peak_score;

    /* Lock state & scene-change hysteresis */
    bool     lock_baseline_valid;
    uint64_t locked_score;
    uint8_t  locked_luma;
    uint32_t lock_cooldown;
    uint32_t change_streak;
    uint32_t sweeps_completed;
    uint32_t moves_issued;

    /* R40 Track 3D: Tap-to-Focus ROI + immediate forced AF rescan */
    EldenCdafFocusRoi focus_roi;
    bool              force_rescan;
    uint32_t          roi_generation;
} EldenCdafV2State;

/* Initialize default center 40%x40% focus ROI or normalized tap-to-focus ROI (clamped to [0..1]). */
void elden_cdaf_focus_roi_default(EldenCdafFocusRoi *roi);
void elden_cdaf_focus_roi_from_poi(EldenCdafFocusRoi *roi, float norm_x, float norm_y);

/* Resolve safe in-bounds [1..width-1] x [1..height-1] pixel rectangle for Sobel CDAF ROI.
 * Passing roi_cfg == NULL or !roi_cfg->custom yields exact legacy central [30%..70%] ROI. */
void elden_isp_cdaf_roi_bounds(uint32_t width, uint32_t height,
                               const EldenCdafFocusRoi *roi_cfg,
                               uint32_t *x0_out, uint32_t *y0_out,
                               uint32_t *x1_out, uint32_t *y1_out);

/* Brightness-normalized, gain-deadband Tenengrad metric over configurable (or default center) ROI. */
void elden_isp_cdaf_roi_metrics_ex(const uint8_t *nv12_y, size_t y_stride,
                                   uint32_t width, uint32_t height,
                                   uint32_t gain_code,
                                   const EldenCdafFocusRoi *roi_cfg,
                                   EldenCdafRoiMetrics *out);

/* Brightness-normalized, gain-deadband Tenengrad metric over central 40%x40% ROI. */
void elden_isp_cdaf_roi_metrics(const uint8_t *nv12_y, size_t y_stride,
                                uint32_t width, uint32_t height,
                                uint32_t gain_code,
                                EldenCdafRoiMetrics *out);

void elden_cdaf_v2_init(EldenCdafV2State *af, uint16_t init_dac);
void elden_cdaf_v2_trigger(EldenCdafV2State *af);
/* Set normalized Tap-to-Focus POI (x, y in [0..1]) and force an immediate AF rescan
 * bypassing lock cooldown and post-startup AE wait. */
void elden_cdaf_v2_set_focus_poi(EldenCdafV2State *af, float norm_x, float norm_y);
/* Reset Tap-to-Focus ROI cleanly back to default center 40%x40% window and trigger AF rescan. */
void elden_cdaf_v2_reset_focus_poi(EldenCdafV2State *af);
/* Step CDAF V2 on each frame. Returns true and writes *next_dac_out when VCM should move.
 * Writes optional short transition event string (e.g., "ae_settled", "roi_rescan",
 * "coarse_peak", "locked_peak", "locked_hyperfocal", "retrigger") into event_out. */
bool elden_cdaf_v2_step(EldenCdafV2State *af,
                        const EldenCdafRoiMetrics *roi,
                        const EldenCdafV2FrameCtx *ctx,
                        uint16_t *next_dac_out,
                        const char **event_out);

/* ==================== R40 Track 3D: Monotonic Video Frame Pacer ==================== */

typedef struct {
    uint64_t nominal_dur_ns;    /* Active nominal frame period (default 33,333,333 ns = 30 fps) */
    uint64_t last_pts_ns;       /* Last emitted strictly monotonic PTS (ns) */
    uint32_t last_seq;          /* Last emitted hardware sequence number */
    bool     has_frame;         /* True once at least one frame has been paced */
    uint64_t frames_paced;
    uint64_t pts_clamps;        /* Count of invalid/stale/regressed raw timestamps corrected */
    uint64_t seq_gaps;          /* Count of hw_seq > last_seq + 1 drop discontinuities */
    uint64_t time_gaps;         /* Count of dt > 2.5 * nominal_dur_ns time discontinuities */
    uint64_t min_interval_ns;
    uint64_t max_interval_ns;
} EldenCamFramePacer;

typedef struct {
    uint64_t pts_ns;            /* Strictly monotonic host-clock PTS (ns) */
    uint64_t duration_ns;       /* Valid non-zero CMSampleTimingInfo duration (ns) */
    bool     discontinuity_time;/* Set on first frame or large time gap (> 2.5x nominal) */
    bool     discontinuity_drop;/* Set on sequence gap or upstream drop hint */
    bool     pts_was_clamped;   /* True if raw_ts_ns was missing/out-of-range/regressed */
} EldenCamPacedTiming;

void elden_cam_pacer_init(EldenCamFramePacer *p, uint64_t nominal_dur_ns);
void elden_cam_pacer_set_nominal_dur(EldenCamFramePacer *p, uint64_t nominal_dur_ns);
void elden_cam_pacer_step(EldenCamFramePacer *p,
                          uint32_t hw_seq,
                          uint64_t raw_ts_ns,
                          uint64_t host_now_ns,
                          bool prior_drop_hint,
                          EldenCamPacedTiming *out);

#ifdef __cplusplus
}
#endif

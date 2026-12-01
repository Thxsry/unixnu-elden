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

    /* Cached horizontal bilinear & LSC tables for zero-overhead per-frame reuse. */
    uint32_t cached_src_w;
    uint32_t cached_src_h;
    uint32_t cached_dst_w;
    uint32_t cached_dst_h;
    bool     cached_flip180;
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

/* Compute Tenengrad/Sobel focus sharpness & mean luma over center 36%x44% ROI of an NV12 Y plane. */
uint64_t elden_isp_cdaf_roi_sharpness(const uint8_t *nv12_y, size_t y_stride,
                                      uint32_t width, uint32_t height,
                                      uint8_t *roi_luma_out);

/* CDAF coarse-to-fine hill-climb controller (step 64 -> 16 -> 4, bounds [64..960],
 * auto-retrigger on >18% sharpness or luma delta persisting for 6 consecutive frames).
 * Returns true and writes *next_dac_out when the lens actuator should move. */
void elden_cdaf_init(EldenCdafState *af, uint16_t init_dac);
void elden_cdaf_trigger(EldenCdafState *af);
bool elden_cdaf_step(EldenCdafState *af, uint64_t sharpness, uint8_t roi_luma,
                     uint16_t *next_dac_out);

#ifdef __cplusplus
}
#endif

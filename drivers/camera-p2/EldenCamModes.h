/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11 streaming mode descriptors & CCI register programming helpers
 * for Lenovo Legion Y700 Gen 4 (TB322FC / SM8750P) dual camera sensors:
 *
 *   1. Rear Samsung S5KJNS (samsung,s5kjns @ CCI0 Master 0, 7-bit 0x56, MCLK3 19.2 MHz):
 *      - Silicon-verified 4080x3072 2x2 Tetrapixel binned RAW10 (SGRBG10, DT 0x2b) @ 30 fps,
 *        4-lane D-PHY <1 2 3 4> @ 672 MHz link freq (HTS=5840, VTS=3184, PCLK=558.933 MHz).
 *      - Derived 1920x1080 centered cropped/binned preview descriptor @ 30 fps (same 672 MHz
 *        4-lane D-PHY PLL & timing; window crop override on top of verified 4080x3072 table).
 *      - 16-bit big-endian register addresses, 16-bit big-endian mode values, 8-bit group hold
 *        (0x0104) & exposure (0x0202) / analog gain (0x0204, 1/32x steps, 32..2048) / VTS
 *        (0x0340) / test pattern (0x0601) under page 0x6028 = 0x4000.
 *
 *   2. Front GalaxyCore GC08A8 (galaxycore,gc08a8 @ CCI1 Master 0, 7-bit 0x31, MCLK4 19.2 MHz):
 *      - Silicon-verified 3264x2448 RAW10 (SRGGB10, DT 0x2b) @ 30 fps,
 *        4-lane D-PHY <1 2 3 4> @ 336 MHz link freq (HTS=3652, VTS=2548, PCLK=281.600 MHz).
 *      - Derived 1632x1224 2x2 binned preview descriptor @ 30 fps (same 336 MHz 4-lane D-PHY).
 *      - 16-bit big-endian register addresses, 8-bit values, group hold (0x0104), exposure
 *        (0x0202..0x0203, 4..2532), analog gain (0x0204..0x0205, 1/1024x steps, 1024..16384),
 *        VTS (0x0340..0x0341). */
#pragma once

#include "EldenCamCci.h"
#include "EldenCamSensor.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* MIPI CSI-2 Data Type for RAW10. */
#define ELDEN_CSI2_DT_RAW10                 0x2bu

/* S5KJNS verified constants (drivers/media/i2c/s5kjns.c). */
#define ELDEN_S5KJNS_FULL_WIDTH             4080u
#define ELDEN_S5KJNS_FULL_HEIGHT            3072u
#define ELDEN_S5KJNS_FULL_HTS               5840u
#define ELDEN_S5KJNS_FULL_VTS               3184u
#define ELDEN_S5KJNS_PREVIEW_WIDTH          1920u
#define ELDEN_S5KJNS_PREVIEW_HEIGHT         1080u
#define ELDEN_S5KJNS_LINK_FREQ_HZ           672000000ULL
#define ELDEN_S5KJNS_PIXEL_RATE_HZ          558933333u
#define ELDEN_S5KJNS_EXPOSURE_MIN           2u
#define ELDEN_S5KJNS_EXPOSURE_MARGIN        10u
/* 3008 lines = 31.43 ms @ HTS=5840 / PCLK=558.933 MHz (94.5% of VTS=3184, 30.06 fps).
 * Previous 0x0100 (256 lines = 2.67 ms) + 1.0x gain produced pedestal-only frames
 * (min=59 max=75, y=0) indoors; 3008 lines @ 8.0x yields ~94x higher Frame-0 signal
 * while remaining safely inside [2, VTS-10=3174] and [32..2048] (1x..64x). */
#define ELDEN_S5KJNS_EXPOSURE_DEFAULT       0x0bc0u /* 3008 lines (31.43 ms) */
#define ELDEN_S5KJNS_GAIN_MIN               32u     /* 1.0x (1/32 steps) */
#define ELDEN_S5KJNS_GAIN_MAX               2048u   /* 64.0x */
#define ELDEN_S5KJNS_GAIN_DEFAULT           256u    /* 8.0x (8 * 32) */
#define ELDEN_S5KJNS_DIG_GAIN_UNITY         0x0100u /* 1.0x Q8.8 digital gain */
#define ELDEN_S5KJNS_RESET_DELAY_US         13000u

/* S5KJNS control registers (under page 0x6028 = 0x4000). */
#define ELDEN_S5KJNS_REG_PAGE_SEL           0x6028u
#define ELDEN_S5KJNS_PAGE_DIRECT            0x4000u
#define ELDEN_S5KJNS_REG_STREAM             0x0100u
#define ELDEN_S5KJNS_REG_GROUP_HOLD         0x0104u
#define ELDEN_S5KJNS_REG_EXPOSURE           0x0202u
#define ELDEN_S5KJNS_REG_ANALOG_GAIN        0x0204u
#define ELDEN_S5KJNS_REG_DIG_GAIN_GR        0x020eu
#define ELDEN_S5KJNS_REG_VTS                0x0340u
#define ELDEN_S5KJNS_REG_TEST_PATTERN       0x0601u

/* GC08A8 verified constants (drivers/media/i2c/gc08a8.c). */
#define ELDEN_GC08A8_FULL_WIDTH             3264u
#define ELDEN_GC08A8_FULL_HEIGHT            2448u
#define ELDEN_GC08A8_FULL_HTS               3652u
#define ELDEN_GC08A8_FULL_VTS               2548u
#define ELDEN_GC08A8_PREVIEW_WIDTH          1632u
#define ELDEN_GC08A8_PREVIEW_HEIGHT         1224u
#define ELDEN_GC08A8_LINK_FREQ_HZ           336000000ULL
#define ELDEN_GC08A8_PIXEL_RATE_HZ          281600000u
#define ELDEN_GC08A8_EXPOSURE_MIN           4u
#define ELDEN_GC08A8_EXPOSURE_MARGIN        16u
#define ELDEN_GC08A8_EXPOSURE_DEFAULT       0x0904u
#define ELDEN_GC08A8_GAIN_MIN               1024u   /* 1.0x (1/1024 steps) */
#define ELDEN_GC08A8_GAIN_MAX               16384u  /* 16.0x */
#define ELDEN_GC08A8_GAIN_DEFAULT           1024u

/* GC08A8 control registers (16-bit addr, 8-bit big-endian data). */
#define ELDEN_GC08A8_REG_STREAM             0x0100u
#define ELDEN_GC08A8_REG_GROUP_HOLD         0x0104u
#define ELDEN_GC08A8_REG_EXPOSURE_HI        0x0202u
#define ELDEN_GC08A8_REG_ANALOG_GAIN_HI     0x0204u
#define ELDEN_GC08A8_REG_VTS_HI             0x0340u

enum EldenCamBayerOrder {
    EldenBayerGRBG = 0, /* Rear S5KJNS: MEDIA_BUS_FMT_SGRBG10_1X10 */
    EldenBayerRGGB = 1, /* Front GC08A8: MEDIA_BUS_FMT_SRGGB10_1X10 */
    EldenBayerGBRG = 2,
    EldenBayerBGGR = 3,
};

enum EldenCamModeId {
    EldenCamModeS5kjns4080x3072 = 0, /* Silicon-verified rear 2x2 binned full mode @ 30 fps */
    EldenCamModeS5kjns1920x1080 = 1, /* Derived rear 1080p centered crop preview @ 30 fps */
    EldenCamModeGc08a8_3264x2448 = 2,/* Silicon-verified front full mode @ 30 fps */
    EldenCamModeGc08a8_1632x1224 = 3,/* Derived front 2x2 binned preview @ 30 fps */
    EldenCamModeCount = 4,
};

enum EldenCamTestPattern {
    EldenCamTestPatternOff = 0,
    EldenCamTestPatternSolidColor = 1,
    EldenCamTestPatternColorBars = 2,
    EldenCamTestPatternFadeToGrey = 3,
    EldenCamTestPatternPn9 = 4,
};

typedef struct {
    uint16_t reg;
    uint16_t val;
} EldenCamReg16;

typedef struct {
    uint16_t reg;
    uint8_t  val;
} EldenCamReg8;

typedef struct {
    enum EldenCamModeId mode_id;
    enum EldenCamSensorId sensor_id;
    const char *name;
    uint8_t cci_index;
    uint8_t cci_master;
    uint8_t i2c_addr;
    uint8_t csiphy_id;          /* Rear=3, Front=4 (sm8750-lenovo-elden.dts) */
    uint8_t num_data_lanes;     /* 4 */
    uint8_t sensor_lanes[4];    /* 1-based DTS endpoint data-lanes: <1 2 3 4> */
    uint8_t csi2_dt;            /* 0x2b (RAW10) */
    uint8_t bpp;                /* 10 */
    enum EldenCamBayerOrder bayer_order;
    uint16_t rotation_deg;      /* Rear=90, Front=270 */
    uint8_t orientation;        /* 1=back, 0=front */

    uint32_t width;
    uint32_t height;
    uint32_t hts;
    uint32_t vts;
    uint32_t fps;
    uint64_t link_freq_hz;
    uint32_t pixel_rate_hz;

    uint32_t exposure_min;
    uint32_t exposure_margin;
    uint32_t exposure_default;
    uint32_t gain_min;
    uint32_t gain_max;
    uint32_t gain_default;
    uint16_t black_level_10b;   /* Nominal 10-bit pedestal (64) */

    bool uses_reg16_val;        /* true for S5KJNS mode tables, false for GC08A8 */
    bool silicon_verified;      /* true for TB322FC silicon-verified full modes */
    uint32_t post_reset_delay_us;

    const EldenCamReg16 *reset_seq16;
    size_t reset_seq16_count;
    const EldenCamReg16 *init_seq16;
    size_t init_seq16_count;
    const EldenCamReg16 *mode_seq16;
    size_t mode_seq16_count;
    const EldenCamReg16 *override_seq16;
    size_t override_seq16_count;

    const EldenCamReg8 *init_seq8;
    size_t init_seq8_count;
    const EldenCamReg8 *mode_seq8;
    size_t mode_seq8_count;
    const EldenCamReg8 *override_seq8;
    size_t override_seq8_count;
} EldenCamModeDesc;

/* Return canonical immutable descriptor for a mode ID (NULL if out of range). */
const EldenCamModeDesc *elden_cam_mode_get(enum EldenCamModeId id);

/* Program full reset + init + mode + override register tables plus default VTS/exposure/gain
 * over the sensor's CCI bus. Sensor must already be powered on (Phase 1 elden_cam_sensor_power_on). */
int elden_cam_mode_apply(EldenCamCci *cci, const EldenCamModeDesc *mode,
                         void (*delay_us)(void *ctx, unsigned us), void *delay_ctx);

/* Start or stop MIPI CSI-2 streaming on the sensor. */
int elden_cam_mode_set_stream(EldenCamCci *cci, const EldenCamModeDesc *mode, bool enable);

/* Program exposure integration lines (clamped to [exposure_min, vts - exposure_margin])
 * inside sensor group-parameter hold (0x0104). Always releases group hold even on error. */
int elden_cam_mode_set_exposure(EldenCamCci *cci, const EldenCamModeDesc *mode,
                                uint32_t vts_active, uint32_t lines, uint32_t *applied_out);

/* Program analog gain register code (clamped to [gain_min, gain_max]) inside group hold.
 * S5KJNS: gain_code = gain * 32 (32..2048); GC08A8: gain_code = gain * 1024 (1024..16384). */
int elden_cam_mode_set_analog_gain(EldenCamCci *cci, const EldenCamModeDesc *mode,
                                   uint32_t gain_code, uint32_t *applied_out);

/* Program vertical total size (frame_length_lines / VTS) inside group hold.
 * Clamps to [height + exposure_margin, 0xffff]. */
int elden_cam_mode_set_vts(EldenCamCci *cci, const EldenCamModeDesc *mode,
                           uint32_t vts, uint32_t *applied_out);

/* Atomically program exposure, analog gain, and optional VTS (if vts_opt != 0) inside a single
 * sensor group-parameter hold (0x0104) window so exposure & gain always latch on the same frame. */
int elden_cam_mode_set_exposure_gain(EldenCamCci *cci, const EldenCamModeDesc *mode,
                                     uint32_t vts_opt, uint32_t lines, uint32_t gain_code,
                                     uint32_t *applied_vts_out,
                                     uint32_t *applied_exp_out,
                                     uint32_t *applied_gain_out);

/* Read back current exposure lines and analog gain code over CCI (diagnostic / verification). */
int elden_cam_mode_read_exposure_gain(EldenCamCci *cci, const EldenCamModeDesc *mode,
                                      uint16_t *exp_out, uint16_t *gain_out);

/* Enable or disable sensor internal test pattern generator (supported on S5KJNS). */
int elden_cam_mode_set_test_pattern(EldenCamCci *cci, const EldenCamModeDesc *mode,
                                    enum EldenCamTestPattern pattern);

#ifdef __cplusplus
}
#endif

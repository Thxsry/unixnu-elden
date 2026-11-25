/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure hardware-abstracted C11 sensor bring-up & chip-ID verification for TB322FC cameras:
 *
 *   1. Rear Samsung S5KJNS (50 MP Tetrapixel, 4080x3072 binned RAW10 SGRBG10 @ 30 fps):
 *      - Bus:   CCI0 (0x0ac7b000) Master 0, 400 kHz, 7-bit addr 0x56 (GPIO 113 SDA / 114 SCL)
 *      - Rails: DOVDD = WL2868C LDO7 (1.800 V), DVDD = LDO1 (1.128 V), AVDD = LDO4 (2.824 V)
 *      - MCLK:  CAM_BIST_MCLK_CC MCLK3 = 19.2 MHz (GPIO 92, cam_mclk)
 *      - Reset: TLMM GPIO 11 (ACTIVE_LOW)
 *      - Order: assert RST -> DOVDD -> DVDD -> AVDD -> deassert RST -> MCLK3 on -> 15 ms
 *      - ID:    16-bit reg 0x0000 == 0x38ee
 *      - Off:   MCLK3 off (10 ms) -> assert RST (1 ms) -> AVDD off -> DVDD off -> DOVDD off
 *
 *   2. Front GalaxyCore GC08A8 (8 MP, 3264x2448 RAW10 SRGGB10 @ 30 fps):
 *      - Bus:   CCI1 (0x0ac7c000) Master 0, 400 kHz, 7-bit addr 0x31 (GPIO 117 SDA / 118 SCL)
 *      - Rails: DOVDD = WL2868C LDO7 (1.800 V), DVDD = LDO2 (1.288 V), AVDD = LDO3 (2.816 V)
 *      - MCLK:  CAM_BIST_MCLK_CC MCLK4 = 19.2 MHz (GPIO 93, cam_aon_mclk4)
 *      - Reset: TLMM GPIO 7 (ACTIVE_LOW)
 *      - Order: assert RST -> DOVDD -> DVDD -> AVDD -> MCLK4 on (10 ms) -> deassert RST (3 ms)
 *      - ID:    16-bit reg 0x03f0 == 0x08a8
 *      - Off:   assert RST (3 ms) -> MCLK4 off (10 ms) -> AVDD off -> DVDD off -> DOVDD off */
#pragma once

#include "EldenCamCci.h"
#include "EldenWl2868c.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Rear Samsung S5KJNS verified constants (sm8750-lenovo-elden.dts + s5kjns.c). */
#define ELDEN_S5KJNS_CCI_INDEX          0u
#define ELDEN_S5KJNS_CCI_MASTER         0u
#define ELDEN_S5KJNS_I2C_ADDR           0x56u
#define ELDEN_S5KJNS_MCLK_ID            3u
#define ELDEN_S5KJNS_MCLK_HZ            19200000u
#define ELDEN_S5KJNS_MCLK_GPIO          92u
#define ELDEN_S5KJNS_RESET_GPIO         11u
#define ELDEN_S5KJNS_REG_CHIP_ID        0x0000u
#define ELDEN_S5KJNS_CHIP_ID_EXPECTED   0x38eeu

/* Front GalaxyCore GC08A8 verified constants (sm8750-lenovo-elden.dts + gc08a8.c). */
#define ELDEN_GC08A8_CCI_INDEX          1u
#define ELDEN_GC08A8_CCI_MASTER         0u
#define ELDEN_GC08A8_I2C_ADDR           0x31u
#define ELDEN_GC08A8_MCLK_ID            4u
#define ELDEN_GC08A8_MCLK_HZ            19200000u
#define ELDEN_GC08A8_MCLK_GPIO          93u
#define ELDEN_GC08A8_RESET_GPIO         7u
#define ELDEN_GC08A8_REG_CHIP_ID        0x03f0u
#define ELDEN_GC08A8_CHIP_ID_EXPECTED   0x08a8u

enum EldenCamSensorId {
    EldenCamSensorRearS5kjns = 0,
    EldenCamSensorFrontGc08a8 = 1,
    EldenCamSensorCount = 2,
};

typedef struct {
    enum EldenCamSensorId id;
    const char *name;
    uint8_t cci_index;
    uint8_t cci_master;
    uint8_t i2c_addr;
    uint8_t mclk_id;
    uint32_t mclk_hz;
    uint8_t reset_gpio;

    /* Ordered power-on rails: [0] = DOVDD, [1] = DVDD, [2] = AVDD. */
    enum EldenWl2868cLdo rails[3];
    uint32_t rail_uv[3];

    /* Sensor-specific sequencing order & delays (microseconds, from s5kjns.c & gc08a8.c). */
    bool mclk_before_reset_release;
    uint32_t rail_settle_us;
    uint32_t post_reset_assert_on_us;
    uint32_t post_reset_release_us;
    uint32_t post_mclk_on_us;
    uint32_t post_reset_assert_off_us;
    uint32_t post_mclk_off_us;

    uint16_t chip_id_reg;
    uint16_t chip_id_expected;
} EldenCamSensorSpec;

typedef struct {
    void *ctx;
    /* assert_reset=true drives ACTIVE_LOW reset pin LOW; false drives HIGH. */
    int (*set_reset)(void *ctx, uint8_t gpio, bool assert_reset);
    /* enable=true turns on MCLK at hz (19.2 MHz); false gates MCLK off. */
    int (*set_mclk)(void *ctx, uint8_t mclk_id, bool enable, uint32_t hz);
    void (*delay_us)(void *ctx, unsigned us);
} EldenCamSensorOps;

typedef struct {
    EldenCamSensorSpec spec;
    EldenCamSensorOps ops;
    EldenWl2868c *pmic;
    EldenCamCci *cci;
    bool powered;
    bool mclk_enabled;
    bool reset_released;
    uint8_t rails_enabled_count;
    uint16_t last_chip_id;
} EldenCamSensor;

/* Return canonical verified descriptors for TB322FC rear S5KJNS and front GC08A8. */
EldenCamSensorSpec elden_cam_sensor_s5kjns_spec(void);
EldenCamSensorSpec elden_cam_sensor_gc08a8_spec(void);

/* Bind sensor instance to its spec, PMIC, CCI controller, and GPIO/MCLK callbacks. */
int elden_cam_sensor_init(EldenCamSensor *sensor, const EldenCamSensorSpec *spec,
                          EldenWl2868c *pmic, EldenCamCci *cci,
                          const EldenCamSensorOps *ops);

/* Power up sensor in exact datasheet/driver order; automatically rolls back in reverse on any failure. */
int elden_cam_sensor_power_on(EldenCamSensor *sensor);

/* Power down sensor cleanly in strict reverse order (safe to call if already powered off). */
int elden_cam_sensor_power_off(EldenCamSensor *sensor);

/* Read 16-bit chip ID register over CCI while sensor is powered on and compare against expected ID. */
int elden_cam_sensor_read_chip_id(EldenCamSensor *sensor, uint16_t *chip_id_out);

/* Full Phase 1 probe cycle: power_on -> read & verify chip ID -> ALWAYS clean power_off.
 * Returns 0 iff power-on, CCI read, chip ID verification, and clean power-off all succeed. */
int elden_cam_sensor_probe_id(EldenCamSensor *sensor, uint16_t *chip_id_out);

#ifdef __cplusplus
}
#endif

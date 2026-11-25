/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Rear Samsung S5KJNS & Front GalaxyCore GC08A8 bring-up & chip-ID verification (pure C11). */
#include "EldenCamSensor.h"
#include <string.h>

#define CAM_ERR_NODEV   (-19)
#define CAM_ERR_INVAL   (-22)

static inline void udelay(const EldenCamSensor *s, unsigned us)
{
    if (s->ops.delay_us && us > 0u) {
        s->ops.delay_us(s->ops.ctx, us);
    }
}

EldenCamSensorSpec elden_cam_sensor_s5kjns_spec(void)
{
    const EldenCamSensorSpec s = {
        .id = EldenCamSensorRearS5kjns,
        .name = "s5kjns",
        .cci_index = ELDEN_S5KJNS_CCI_INDEX,
        .cci_master = ELDEN_S5KJNS_CCI_MASTER,
        .i2c_addr = ELDEN_S5KJNS_I2C_ADDR,
        .mclk_id = ELDEN_S5KJNS_MCLK_ID,
        .mclk_hz = ELDEN_S5KJNS_MCLK_HZ,
        .reset_gpio = ELDEN_S5KJNS_RESET_GPIO,
        /* Verified from sm8750-lenovo-elden.dts + s5kjns.c: dovdd, dvdd, avdd. */
        .rails = { EldenWl2868cLdo7, EldenWl2868cLdo1, EldenWl2868cLdo4 },
        .rail_uv = {
            ELDEN_WL2868C_TB322FC_LDO7_UV, /* 1.800 V */
            ELDEN_WL2868C_TB322FC_LDO1_UV, /* 1.128 V */
            ELDEN_WL2868C_TB322FC_LDO4_UV, /* 2.824 V */
        },
        /* s5kjns_power_on: RST=1 (1ms) -> rails (1ms ea) -> RST=0 (1ms) -> MCLK3 on (15ms). */
        .mclk_before_reset_release = false,
        .rail_settle_us = 1000u,
        .post_reset_assert_on_us = 1000u,
        .post_reset_release_us = 1000u,
        .post_mclk_on_us = 15000u,
        .post_reset_assert_off_us = 1000u,
        .post_mclk_off_us = 10000u,
        .chip_id_reg = ELDEN_S5KJNS_REG_CHIP_ID,
        .chip_id_expected = ELDEN_S5KJNS_CHIP_ID_EXPECTED,
    };
    return s;
}

EldenCamSensorSpec elden_cam_sensor_gc08a8_spec(void)
{
    const EldenCamSensorSpec s = {
        .id = EldenCamSensorFrontGc08a8,
        .name = "gc08a8",
        .cci_index = ELDEN_GC08A8_CCI_INDEX,
        .cci_master = ELDEN_GC08A8_CCI_MASTER,
        .i2c_addr = ELDEN_GC08A8_I2C_ADDR,
        .mclk_id = ELDEN_GC08A8_MCLK_ID,
        .mclk_hz = ELDEN_GC08A8_MCLK_HZ,
        .reset_gpio = ELDEN_GC08A8_RESET_GPIO,
        /* Verified from sm8750-lenovo-elden.dts + gc08a8.c: dovdd, dvdd, avdd. */
        .rails = { EldenWl2868cLdo7, EldenWl2868cLdo2, EldenWl2868cLdo3 },
        .rail_uv = {
            ELDEN_WL2868C_TB322FC_LDO7_UV, /* 1.800 V */
            ELDEN_WL2868C_TB322FC_LDO2_UV, /* 1.288 V */
            ELDEN_WL2868C_TB322FC_LDO3_UV, /* 2.816 V */
        },
        /* gc08a8_power_on: RST=1 (1ms) -> rails (1ms ea) -> MCLK4 on (10ms) -> RST=0 (3ms). */
        .mclk_before_reset_release = true,
        .rail_settle_us = 1000u,
        .post_reset_assert_on_us = 1000u,
        .post_reset_release_us = 3000u,
        .post_mclk_on_us = 10000u,
        .post_reset_assert_off_us = 3000u,
        .post_mclk_off_us = 10000u,
        .chip_id_reg = ELDEN_GC08A8_REG_CHIP_ID,
        .chip_id_expected = ELDEN_GC08A8_CHIP_ID_EXPECTED,
    };
    return s;
}

int elden_cam_sensor_init(EldenCamSensor *sensor, const EldenCamSensorSpec *spec,
                          EldenWl2868c *pmic, EldenCamCci *cci,
                          const EldenCamSensorOps *ops)
{
    if (!sensor || !spec || !pmic || !cci || !ops || !ops->set_reset || !ops->set_mclk) {
        return CAM_ERR_INVAL;
    }
    memset(sensor, 0, sizeof(*sensor));
    sensor->spec = *spec;
    sensor->ops = *ops;
    sensor->pmic = pmic;
    sensor->cci = cci;
    return 0;
}

static int unwind_power(EldenCamSensor *s)
{
    int first_err = 0;

    if (s->spec.mclk_before_reset_release) {
        /* GC08A8 reverse order: assert reset -> MCLK off -> rails reverse. */
        if (s->reset_released) {
            int rc = s->ops.set_reset(s->ops.ctx, s->spec.reset_gpio, true);
            if (rc != 0 && first_err == 0) first_err = rc;
            s->reset_released = false;
            udelay(s, s->spec.post_reset_assert_off_us);
        }
        if (s->mclk_enabled) {
            int rc = s->ops.set_mclk(s->ops.ctx, s->spec.mclk_id, false, 0u);
            if (rc != 0 && first_err == 0) first_err = rc;
            s->mclk_enabled = false;
            udelay(s, s->spec.post_mclk_off_us);
        }
    } else {
        /* S5KJNS reverse order: MCLK off -> assert reset -> rails reverse. */
        if (s->mclk_enabled) {
            int rc = s->ops.set_mclk(s->ops.ctx, s->spec.mclk_id, false, 0u);
            if (rc != 0 && first_err == 0) first_err = rc;
            s->mclk_enabled = false;
            udelay(s, s->spec.post_mclk_off_us);
        }
        if (s->reset_released) {
            int rc = s->ops.set_reset(s->ops.ctx, s->spec.reset_gpio, true);
            if (rc != 0 && first_err == 0) first_err = rc;
            s->reset_released = false;
            udelay(s, s->spec.post_reset_assert_off_us);
        }
    }

    while (s->rails_enabled_count > 0u) {
        s->rails_enabled_count--;
        const uint8_t idx = s->rails_enabled_count;
        int rc = elden_wl2868c_disable(s->pmic, s->spec.rails[idx]);
        if (rc != 0 && first_err == 0) first_err = rc;
        udelay(s, s->spec.rail_settle_us);
    }

    s->powered = false;
    return first_err;
}

int elden_cam_sensor_power_on(EldenCamSensor *sensor)
{
    if (!sensor || !sensor->pmic || !sensor->ops.set_reset || !sensor->ops.set_mclk) {
        return CAM_ERR_INVAL;
    }
    if (sensor->powered) return 0;

    /* 1. Hold reset asserted (ACTIVE_LOW -> LOW) before applying any power rails. */
    int rc = sensor->ops.set_reset(sensor->ops.ctx, sensor->spec.reset_gpio, true);
    if (rc != 0) return rc;
    sensor->reset_released = false;
    udelay(sensor, sensor->spec.post_reset_assert_on_us);

    /* 2. Bring up rails in strict order: DOVDD -> DVDD -> AVDD. */
    for (uint8_t i = 0; i < 3u; ++i) {
        rc = elden_wl2868c_configure_and_enable(sensor->pmic, sensor->spec.rails[i], sensor->spec.rail_uv[i]);
        if (rc != 0) {
            (void)unwind_power(sensor);
            return rc;
        }
        sensor->rails_enabled_count = (uint8_t)(i + 1u);
        udelay(sensor, sensor->spec.rail_settle_us);
    }

    /* 3. Sensor-specific MCLK and reset release ordering. */
    if (sensor->spec.mclk_before_reset_release) {
        /* GC08A8: enable MCLK4 (10 ms) -> release reset (3 ms). */
        rc = sensor->ops.set_mclk(sensor->ops.ctx, sensor->spec.mclk_id, true, sensor->spec.mclk_hz);
        if (rc != 0) {
            (void)unwind_power(sensor);
            return rc;
        }
        sensor->mclk_enabled = true;
        udelay(sensor, sensor->spec.post_mclk_on_us);

        rc = sensor->ops.set_reset(sensor->ops.ctx, sensor->spec.reset_gpio, false);
        if (rc != 0) {
            (void)unwind_power(sensor);
            return rc;
        }
        sensor->reset_released = true;
        udelay(sensor, sensor->spec.post_reset_release_us);
    } else {
        /* S5KJNS: release reset (1 ms) -> enable MCLK3 (15 ms). */
        rc = sensor->ops.set_reset(sensor->ops.ctx, sensor->spec.reset_gpio, false);
        if (rc != 0) {
            (void)unwind_power(sensor);
            return rc;
        }
        sensor->reset_released = true;
        udelay(sensor, sensor->spec.post_reset_release_us);

        rc = sensor->ops.set_mclk(sensor->ops.ctx, sensor->spec.mclk_id, true, sensor->spec.mclk_hz);
        if (rc != 0) {
            (void)unwind_power(sensor);
            return rc;
        }
        sensor->mclk_enabled = true;
        udelay(sensor, sensor->spec.post_mclk_on_us);
    }

    sensor->powered = true;
    return 0;
}

int elden_cam_sensor_power_off(EldenCamSensor *sensor)
{
    if (!sensor || !sensor->pmic || !sensor->ops.set_reset || !sensor->ops.set_mclk) {
        return CAM_ERR_INVAL;
    }
    if (!sensor->powered && !sensor->mclk_enabled && !sensor->reset_released &&
        sensor->rails_enabled_count == 0u) {
        return 0;
    }
    return unwind_power(sensor);
}

int elden_cam_sensor_read_chip_id(EldenCamSensor *sensor, uint16_t *chip_id_out)
{
    if (!sensor || !sensor->cci || !sensor->powered) return CAM_ERR_INVAL;
    uint16_t id = 0;
    int rc = elden_cci_read_reg16_val16(sensor->cci, sensor->spec.cci_master,
                                        sensor->spec.i2c_addr, sensor->spec.chip_id_reg, &id);
    if (rc != 0) return rc;
    sensor->last_chip_id = id;
    if (chip_id_out) *chip_id_out = id;
    return (id == sensor->spec.chip_id_expected) ? 0 : CAM_ERR_NODEV;
}

int elden_cam_sensor_probe_id(EldenCamSensor *sensor, uint16_t *chip_id_out)
{
    if (!sensor) return CAM_ERR_INVAL;
    if (chip_id_out) *chip_id_out = 0u;

    int rc = elden_cam_sensor_power_on(sensor);
    if (rc != 0) return rc;

    int id_rc = elden_cam_sensor_read_chip_id(sensor, chip_id_out);
    int off_rc = elden_cam_sensor_power_off(sensor);
    return (id_rc != 0) ? id_rc : off_rc;
}

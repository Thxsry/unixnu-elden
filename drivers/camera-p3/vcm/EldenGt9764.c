/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11 Giantec GT9764 Rear VCM Autofocus Driver for TB322FC (SM8750P).
 * Zero FP/SIMD, zero heap allocation, zero __DATA_rw globals. */

#include "EldenGt9764.h"

static void vcm_delay(const EldenGt9764 *vcm, unsigned us)
{
    if (us > 0u && vcm->io.delay_us) {
        vcm->io.delay_us(vcm->io.ctx, us);
    }
}

/* ==================== Built-in CCI0 I2C Adapter ==================== */

static int gt9764_cci_write_reg8(void *ctx, uint8_t addr7, uint8_t reg8, uint8_t val)
{
    EldenGt9764 *vcm = (EldenGt9764 *)ctx;
    if (!vcm || !vcm->cci) return -22;
    uint8_t buf[2];
    buf[0] = reg8;
    buf[1] = val;
    return elden_cci_write(vcm->cci, vcm->cfg.cci_master, addr7, buf, sizeof(buf));
}

static int gt9764_cci_write_reg16be(void *ctx, uint8_t addr7, uint8_t reg8, uint16_t val)
{
    EldenGt9764 *vcm = (EldenGt9764 *)ctx;
    if (!vcm || !vcm->cci) return -22;
    uint8_t buf[3];
    buf[0] = reg8;
    buf[1] = (uint8_t)((val >> 8) & 0xffu);
    buf[2] = (uint8_t)(val & 0xffu);
    return elden_cci_write(vcm->cci, vcm->cfg.cci_master, addr7, buf, sizeof(buf));
}

static int gt9764_cci_read_reg8(void *ctx, uint8_t addr7, uint8_t reg8, uint8_t *val_out)
{
    EldenGt9764 *vcm = (EldenGt9764 *)ctx;
    if (!vcm || !vcm->cci || !val_out) return -22;
    int rc = elden_cci_write(vcm->cci, vcm->cfg.cci_master, addr7, &reg8, 1u);
    if (rc != 0) return rc;
    return elden_cci_read(vcm->cci, vcm->cfg.cci_master, addr7, val_out, 1u);
}

/* ==================== Internal Power & Wire Helpers ==================== */

static int vcm_rail_vddio(EldenGt9764 *vcm, bool enable)
{
    if (enable == vcm->vddio_on) return 0;
    int rc = 0;
    if (vcm->pmic) {
        if (enable) {
            rc = elden_wl2868c_configure_and_enable(vcm->pmic, vcm->cfg.vddio_ldo, vcm->cfg.vddio_uv);
        } else {
            rc = elden_wl2868c_disable(vcm->pmic, vcm->cfg.vddio_ldo);
        }
    } else if (vcm->io.set_vddio) {
        rc = vcm->io.set_vddio(vcm->io.ctx, enable);
    }
    if (rc == 0) vcm->vddio_on = enable;
    return rc;
}

static int vcm_rail_vdd(EldenGt9764 *vcm, bool enable)
{
    if (enable == vcm->vdd_on) return 0;
    int rc = 0;
    if (vcm->pmic) {
        if (enable) {
            rc = elden_wl2868c_configure_and_enable(vcm->pmic, vcm->cfg.vdd_ldo, vcm->cfg.vdd_uv);
        } else {
            rc = elden_wl2868c_disable(vcm->pmic, vcm->cfg.vdd_ldo);
        }
    } else if (vcm->io.set_vdd) {
        rc = vcm->io.set_vdd(vcm->io.ctx, enable);
    }
    if (rc == 0) vcm->vdd_on = enable;
    return rc;
}

static int vcm_write_pos_hw(EldenGt9764 *vcm, uint16_t pos, uint32_t settle_us)
{
    const uint16_t clamped = elden_gt9764_clamp_position(pos);
    int rc = 0;
    if (vcm->io.write_reg16be) {
        rc = vcm->io.write_reg16be(vcm->io.ctx, vcm->cfg.i2c_addr,
                                   ELDEN_GT9764_REG_POSITION_MSB, clamped);
    } else {
        uint8_t msb = 0u, lsb = 0u;
        elden_gt9764_encode_position(clamped, &msb, &lsb);
        rc = vcm->io.write_reg8(vcm->io.ctx, vcm->cfg.i2c_addr, ELDEN_GT9764_REG_POSITION_MSB, msb);
        if (rc == 0) {
            rc = vcm->io.write_reg8(vcm->io.ctx, vcm->cfg.i2c_addr, ELDEN_GT9764_REG_POSITION_LSB, lsb);
        }
    }
    if (rc == 0) {
        vcm->position = clamped;
        vcm->moves++;
        if (settle_us > 0u) vcm_delay(vcm, settle_us);
    }
    return rc;
}

static void vcm_disable_rails_and_cooldown(EldenGt9764 *vcm)
{
    /* Strict reverse power-off order: VDD (LDO5) first, then shared VDDIO (LDO7). */
    (void)vcm_rail_vdd(vcm, false);
    (void)vcm_rail_vddio(vcm, false);
    vcm->powered = false;
    if (!vcm->defer_off_cooldown) {
        vcm_delay(vcm, vcm->cfg.off_cooldown_us);
    }
}

/* ==================== Public API ==================== */

EldenGt9764Config elden_gt9764_tb322fc_config(void)
{
    EldenGt9764Config cfg;
    cfg.cci_master        = ELDEN_GT9764_CCI_MASTER;
    cfg.i2c_addr          = ELDEN_GT9764_I2C_ADDR;
    cfg.aac_mode          = ELDEN_GT9764_TB322FC_AAC_MODE;
    cfg.aac_timing        = ELDEN_GT9764_TB322FC_AAC_TIMING;
    cfg.settling_time_us  = ELDEN_GT9764_TB322FC_SETTLE_US;
    cfg.init_position     = ELDEN_GT9764_POS_INIT;
    cfg.soft_land_step    = ELDEN_GT9764_DEFAULT_SOFT_STEP;
    cfg.soft_land_step_us = ELDEN_GT9764_TB322FC_SETTLE_US;
    cfg.off_cooldown_us   = ELDEN_GT9764_AN971_OFF_COOLDOWN_US;
    cfg.vddio_ldo         = EldenWl2868cLdo7;
    cfg.vddio_uv          = ELDEN_WL2868C_TB322FC_LDO7_UV;
    cfg.vdd_ldo           = EldenWl2868cLdo5;
    cfg.vdd_uv            = ELDEN_WL2868C_TB322FC_LDO5_UV;
    return cfg;
}

uint16_t elden_gt9764_clamp_position(uint32_t position)
{
    return (position > ELDEN_GT9764_POS_MAX) ? (uint16_t)ELDEN_GT9764_POS_MAX : (uint16_t)position;
}

void elden_gt9764_encode_position(uint16_t position, uint8_t *msb_out, uint8_t *lsb_out)
{
    const uint16_t clamped = elden_gt9764_clamp_position(position);
    if (msb_out) *msb_out = (uint8_t)((clamped >> 8) & 0x03u);
    if (lsb_out) *lsb_out = (uint8_t)(clamped & 0xffu);
}

int elden_gt9764_init(EldenGt9764 *vcm, const EldenGt9764Config *cfg,
                      EldenWl2868c *pmic, const EldenGt9764Io *io)
{
    if (!vcm || !cfg || !io || !io->write_reg8) return -22;
    if (cfg->i2c_addr == 0u || cfg->i2c_addr > 0x7fu) return -22;
    if (cfg->settling_time_us == 0u) return -22;
    if (cfg->init_position > ELDEN_GT9764_POS_MAX) return -22;

    uint8_t *raw = (uint8_t *)vcm;
    for (size_t i = 0; i < sizeof(*vcm); ++i) raw[i] = 0u;

    vcm->cfg = *cfg;
    if (vcm->cfg.soft_land_step == 0u) {
        vcm->cfg.soft_land_step = ELDEN_GT9764_DEFAULT_SOFT_STEP;
    }
    if (vcm->cfg.soft_land_step_us == 0u) {
        vcm->cfg.soft_land_step_us = vcm->cfg.settling_time_us;
    }
    if (vcm->cfg.off_cooldown_us == 0u) {
        vcm->cfg.off_cooldown_us = ELDEN_GT9764_AN971_OFF_COOLDOWN_US;
    }
    vcm->io = *io;
    vcm->pmic = pmic;
    vcm->cci = NULL;
    vcm->position = vcm->cfg.init_position;
    vcm->target_pos = vcm->cfg.init_position;
    vcm->initialized = true;
    return 0;
}

static void gt9764_cci_delay_bridge(void *ctx, unsigned us)
{
    EldenGt9764 *vcm = (EldenGt9764 *)ctx;
    if (!vcm) return;
    if (vcm->cci_delay_us) {
        vcm->cci_delay_us(vcm->cci_delay_ctx, us);
    } else if (vcm->cci && vcm->cci->io.delay_us) {
        vcm->cci->io.delay_us(vcm->cci->io.ctx, us);
    }
}

int elden_gt9764_init_cci(EldenGt9764 *vcm, const EldenGt9764Config *cfg,
                          EldenWl2868c *pmic, EldenCamCci *cci,
                          void (*delay_us)(void *ctx, unsigned us), void *delay_ctx)
{
    if (!vcm || !cfg || !cci || !cci->initialized) return -22;

    EldenGt9764Io io;
    io.ctx           = vcm;
    io.write_reg8    = gt9764_cci_write_reg8;
    io.write_reg16be = gt9764_cci_write_reg16be;
    io.read_reg8     = gt9764_cci_read_reg8;
    io.set_vddio     = NULL;
    io.set_vdd       = NULL;
    io.delay_us      = gt9764_cci_delay_bridge;

    int rc = elden_gt9764_init(vcm, cfg, pmic, &io);
    if (rc != 0) return rc;
    vcm->cci = cci;
    vcm->cci_delay_us = delay_us;
    vcm->cci_delay_ctx = delay_ctx;
    return 0;
}

int elden_gt9764_power_on(EldenGt9764 *vcm)
{
    if (!vcm || !vcm->initialized) return -22;
    if (vcm->powered) return 0;

    int rc = vcm_rail_vddio(vcm, true);
    if (rc != 0) return rc;

    rc = vcm_rail_vdd(vcm, true);
    if (rc != 0) {
        (void)vcm_rail_vddio(vcm, false);
        return rc;
    }

    vcm_delay(vcm, ELDEN_GT9764_POWER_ON_DELAY_US);

    /* Exact TB322FC / gt9764.c init sequence:
     *   0x02 CONTROL     = 0x02 (RING_EN, PD=0)
     *   0x03 VCM_MSB     = init_position >> 8
     *   0x04 VCM_LSB     = init_position & 0xff
     *   0x06 AAC_MODE    = 0x40
     *   0x07 AAC_TIMING  = 0x7c
     * with 100 us inter-write spacing. */
    uint8_t init_msb = 0u, init_lsb = 0u;
    elden_gt9764_encode_position(vcm->cfg.init_position, &init_msb, &init_lsb);

    const struct { uint8_t reg; uint8_t val; } init_seq[5] = {
        { ELDEN_GT9764_REG_CONTROL,      ELDEN_GT9764_CTRL_RING_EN },
        { ELDEN_GT9764_REG_POSITION_MSB, init_msb },
        { ELDEN_GT9764_REG_POSITION_LSB, init_lsb },
        { ELDEN_GT9764_REG_AAC_MODE,     vcm->cfg.aac_mode },
        { ELDEN_GT9764_REG_AAC_TIMING,   vcm->cfg.aac_timing },
    };

    for (size_t i = 0; i < 5u; ++i) {
        rc = vcm->io.write_reg8(vcm->io.ctx, vcm->cfg.i2c_addr, init_seq[i].reg, init_seq[i].val);
        if (rc != 0) {
            vcm_disable_rails_and_cooldown(vcm);
            return rc;
        }
        vcm_delay(vcm, ELDEN_GT9764_INIT_WRITE_DELAY_US);
    }

    vcm->position = vcm->cfg.init_position;
    vcm_delay(vcm, vcm->cfg.settling_time_us);

    /* Optional best-effort IC info/version readback for diagnostics. */
    if (vcm->io.read_reg8) {
        uint8_t info = 0u, ver = 0u;
        if (vcm->io.read_reg8(vcm->io.ctx, vcm->cfg.i2c_addr, ELDEN_GT9764_REG_IC_INFO, &info) == 0) {
            vcm->ic_info = info;
        }
        if (vcm->io.read_reg8(vcm->io.ctx, vcm->cfg.i2c_addr, ELDEN_GT9764_REG_IC_VERSION, &ver) == 0) {
            vcm->ic_version = ver;
        }
    }

    vcm->powered = true;

    if (vcm->target_pos != vcm->position) {
        rc = vcm_write_pos_hw(vcm, vcm->target_pos, vcm->cfg.settling_time_us);
        if (rc != 0) {
            (void)elden_gt9764_power_off(vcm);
            return rc;
        }
    }
    return 0;
}

int elden_gt9764_set_position(EldenGt9764 *vcm, uint32_t position, uint16_t *applied_out)
{
    if (!vcm || !vcm->initialized) return -22;
    const uint16_t clamped = elden_gt9764_clamp_position(position);
    vcm->target_pos = clamped;

    if (!vcm->powered) {
        if (applied_out) *applied_out = clamped;
        return 0;
    }

    int rc = vcm_write_pos_hw(vcm, clamped, vcm->cfg.settling_time_us);
    if (rc == 0 && applied_out) *applied_out = vcm->position;
    return rc;
}

int elden_gt9764_ramp_position(EldenGt9764 *vcm, uint32_t target, uint16_t max_step,
                               uint16_t *applied_out)
{
    if (!vcm || !vcm->initialized) return -22;
    const uint16_t clamped = elden_gt9764_clamp_position(target);
    vcm->target_pos = clamped;

    if (!vcm->powered) {
        if (applied_out) *applied_out = clamped;
        return 0;
    }

    const uint16_t step = (max_step == 0u) ? vcm->cfg.soft_land_step : max_step;
    unsigned guard = 0u;
    while (vcm->position != clamped && guard < ELDEN_GT9764_MAX_SOFT_STEPS) {
        uint16_t next;
        if (clamped > vcm->position) {
            const uint32_t diff = (uint32_t)(clamped - vcm->position);
            next = (diff > step) ? (uint16_t)(vcm->position + step) : clamped;
        } else {
            const uint32_t diff = (uint32_t)(vcm->position - clamped);
            next = (diff > step) ? (uint16_t)(vcm->position - step) : clamped;
        }
        int rc = vcm_write_pos_hw(vcm, next, vcm->cfg.settling_time_us);
        if (rc != 0) return rc;
        guard++;
    }
    if (vcm->position != clamped) {
        int rc = vcm_write_pos_hw(vcm, clamped, vcm->cfg.settling_time_us);
        if (rc != 0) return rc;
    }
    if (applied_out) *applied_out = vcm->position;
    return 0;
}

uint16_t elden_gt9764_get_position(const EldenGt9764 *vcm)
{
    if (!vcm || !vcm->initialized) return 0u;
    return vcm->powered ? vcm->position : vcm->target_pos;
}

int elden_gt9764_power_off(EldenGt9764 *vcm)
{
    if (!vcm || !vcm->initialized) return -22;
    if (!vcm->powered && !vcm->vdd_on && !vcm->vddio_on) return 0;

    int first_err = 0;
    vcm->soft_steps = 0u;

    /* 1. Safe soft-landing ramp smoothly down toward 0 to avoid VCM coil click/slam. */
    if (vcm->powered && vcm->position > 0u) {
        const uint16_t step = (vcm->cfg.soft_land_step > 0u)
                                  ? vcm->cfg.soft_land_step
                                  : ELDEN_GT9764_DEFAULT_SOFT_STEP;
        uint16_t cur = vcm->position;
        unsigned guard = 0u;
        while (cur > 0u && guard < ELDEN_GT9764_MAX_SOFT_STEPS) {
            cur = (cur > step) ? (uint16_t)(cur - step) : 0u;
            int rc = vcm_write_pos_hw(vcm, cur, vcm->cfg.soft_land_step_us);
            if (rc != 0) {
                if (first_err == 0) first_err = rc;
                break;
            }
            vcm->soft_steps++;
            guard++;
        }
        if (cur > 0u && first_err == 0) {
            int rc = vcm_write_pos_hw(vcm, 0u, vcm->cfg.soft_land_step_us);
            if (rc == 0) vcm->soft_steps++;
            else first_err = rc;
        }
    }

    /* 2. Assert hardware Power-Down (CONTROL = 0x01) before removing analog VDD. */
    if (vcm->powered) {
        int pd_rc = vcm->io.write_reg8(vcm->io.ctx, vcm->cfg.i2c_addr,
                                       ELDEN_GT9764_REG_CONTROL, ELDEN_GT9764_CTRL_PD);
        if (pd_rc != 0 && first_err == 0) first_err = pd_rc;
        vcm_delay(vcm, ELDEN_GT9764_PD_DELAY_US);
    }

    /* 3. Disable VDD (LDO5) then shared VDDIO (LDO7) and enforce AN971 100 ms off cooldown. */
    int vdd_rc = vcm_rail_vdd(vcm, false);
    if (vdd_rc != 0 && first_err == 0) first_err = vdd_rc;
    int vddio_rc = vcm_rail_vddio(vcm, false);
    if (vddio_rc != 0 && first_err == 0) first_err = vddio_rc;

    vcm->powered = false;
    if (!vcm->defer_off_cooldown) {
        vcm_delay(vcm, vcm->cfg.off_cooldown_us);
    }
    return first_err;
}

void elden_gt9764_set_deferred_cooldown(EldenGt9764 *vcm, bool defer)
{
    if (!vcm) return;
    vcm->defer_off_cooldown = defer;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Willsemi WL2868C 7-LDO Camera PMIC driver implementation (pure C11). */
#include "EldenWl2868c.h"
#include <string.h>

#define WL_ERR_IO       (-5)
#define WL_ERR_NODEV    (-19)
#define WL_ERR_INVAL    (-22)
#define WL_ERR_RANGE    (-34)
#define WL_ERR_OVERFLOW (-75)

typedef struct {
    uint8_t vsel_reg;
    uint8_t vsel_mask;
    uint32_t min_uv;
    uint32_t max_uv;
} WlLdoHwSpec;

static const WlLdoHwSpec kLdoSpecs[EldenWl2868cLdoCount] = {
    [EldenWl2868cLdo1] = { ELDEN_WL2868C_REG_LDO1_VOUT, 0x7fu, ELDEN_WL2868C_DVDD_MIN_UV, ELDEN_WL2868C_DVDD_MAX_UV },
    [EldenWl2868cLdo2] = { ELDEN_WL2868C_REG_LDO2_VOUT, 0x7fu, ELDEN_WL2868C_DVDD_MIN_UV, ELDEN_WL2868C_DVDD_MAX_UV },
    [EldenWl2868cLdo3] = { ELDEN_WL2868C_REG_LDO3_VOUT, 0xffu, ELDEN_WL2868C_AVDD_MIN_UV, ELDEN_WL2868C_AVDD_MAX_UV },
    [EldenWl2868cLdo4] = { ELDEN_WL2868C_REG_LDO4_VOUT, 0xffu, ELDEN_WL2868C_AVDD_MIN_UV, ELDEN_WL2868C_AVDD_MAX_UV },
    [EldenWl2868cLdo5] = { ELDEN_WL2868C_REG_LDO5_VOUT, 0xffu, ELDEN_WL2868C_AVDD_MIN_UV, ELDEN_WL2868C_AVDD_MAX_UV },
    [EldenWl2868cLdo6] = { ELDEN_WL2868C_REG_LDO6_VOUT, 0xffu, ELDEN_WL2868C_AVDD_MIN_UV, ELDEN_WL2868C_AVDD_MAX_UV },
    [EldenWl2868cLdo7] = { ELDEN_WL2868C_REG_LDO7_VOUT, 0xffu, ELDEN_WL2868C_AVDD_MIN_UV, ELDEN_WL2868C_AVDD_MAX_UV },
};

static inline bool valid_ldo(enum EldenWl2868cLdo ldo)
{
    return (unsigned)ldo < (unsigned)EldenWl2868cLdoCount;
}

static inline void udelay(const EldenWl2868c *dev, unsigned us)
{
    if (dev->io.delay_us && us > 0u) {
        dev->io.delay_us(dev->io.ctx, us);
    }
}

int elden_wl2868c_uv_to_code(enum EldenWl2868cLdo ldo, uint32_t uv, uint8_t *code_out)
{
    if (!valid_ldo(ldo) || !code_out) return WL_ERR_INVAL;
    const WlLdoHwSpec *s = &kLdoSpecs[ldo];
    if (uv < s->min_uv || uv > s->max_uv) return WL_ERR_RANGE;

    /* Round down to 8 mV step so actual output NEVER exceeds requested voltage. */
    const uint32_t code = (uv - s->min_uv) / ELDEN_WL2868C_STEP_UV;
    if (code > (uint32_t)s->vsel_mask) return WL_ERR_RANGE;
    *code_out = (uint8_t)code;
    return 0;
}

int elden_wl2868c_code_to_uv(enum EldenWl2868cLdo ldo, uint8_t code, uint32_t *uv_out)
{
    if (!valid_ldo(ldo) || !uv_out) return WL_ERR_INVAL;
    const WlLdoHwSpec *s = &kLdoSpecs[ldo];
    const uint32_t masked = (uint32_t)(code & s->vsel_mask);
    const uint32_t uv = s->min_uv + masked * ELDEN_WL2868C_STEP_UV;
    *uv_out = uv;
    return 0;
}

uint32_t elden_wl2868c_clamp_uv(const EldenWl2868c *dev, enum EldenWl2868cLdo ldo, uint32_t uv)
{
    if (!valid_ldo(ldo)) return 0u;
    const WlLdoHwSpec *s = &kLdoSpecs[ldo];
    uint32_t lo = s->min_uv;
    uint32_t hi = s->max_uv;
    if (dev) {
        if (!dev->limits[ldo].allowed) return 0u;
        if (dev->limits[ldo].min_uv > lo) lo = dev->limits[ldo].min_uv;
        if (dev->limits[ldo].max_uv < hi) hi = dev->limits[ldo].max_uv;
        if (lo > hi) return 0u;
    }
    if (uv < lo) uv = lo;
    if (uv > hi) uv = hi;
    /* Align down to hardware 8 mV grid, but never drop below lo. */
    const uint32_t steps = (uv - s->min_uv) / ELDEN_WL2868C_STEP_UV;
    uint32_t quantized = s->min_uv + steps * ELDEN_WL2868C_STEP_UV;
    if (quantized < lo) {
        const uint32_t min_steps = (lo - s->min_uv + ELDEN_WL2868C_STEP_UV - 1u) / ELDEN_WL2868C_STEP_UV;
        quantized = s->min_uv + min_steps * ELDEN_WL2868C_STEP_UV;
        if (quantized > hi) return 0u;
    }
    return quantized;
}

int elden_wl2868c_init(EldenWl2868c *dev, const EldenWl2868cIo *io, uint8_t addr, bool check_id_only)
{
    if (!dev || !io || !io->read8 || !io->write8) return WL_ERR_INVAL;
    if (addr == 0u || addr > 0x7fu) return WL_ERR_INVAL;

    memset(dev, 0, sizeof(*dev));
    dev->io = *io;
    dev->addr = addr;

    for (unsigned i = 0; i < EldenWl2868cLdoCount; ++i) {
        dev->limits[i].min_uv = kLdoSpecs[i].min_uv;
        dev->limits[i].max_uv = kLdoSpecs[i].max_uv;
        dev->limits[i].allowed = true;
    }

    if (dev->io.set_reset) {
        int rc = dev->io.set_reset(dev->io.ctx, true);
        if (rc != 0) return rc;
        udelay(dev, ELDEN_WL2868C_RESET_RELEASE_US);
        rc = dev->io.set_reset(dev->io.ctx, false);
        if (rc != 0) return rc;
        dev->reset_released = true;
        udelay(dev, ELDEN_WL2868C_STARTUP_US);
    }

    uint8_t id = 0;
    int rc = dev->io.read8(dev->io.ctx, dev->addr, ELDEN_WL2868C_REG_DEVICE_ID, &id);
    if (rc != 0) return rc;
    dev->chip_id = id;
    if (id != ELDEN_WL2868C_DEVICE_ID_VALUE) return WL_ERR_NODEV;

    if (check_id_only) {
        dev->initialized = true;
        return 0;
    }

    /* Clear LDO1..7 sequencer slots (0x0a..0x0d) to 0 so 0x0e owns every LDO. */
    for (uint8_t reg = ELDEN_WL2868C_REG_LDO_SEQ0;
         reg < (uint8_t)(ELDEN_WL2868C_REG_LDO_SEQ0 + ELDEN_WL2868C_LDO_SEQ_COUNT);
         ++reg) {
        rc = dev->io.write8(dev->io.ctx, dev->addr, reg, 0x00u);
        if (rc != 0) return rc;
    }

    /* Seed enabled_mask ONLY if SYS_EN is already set (upstream wl2868c-v12 safety rule:
     * when SYS_EN is clear, per-LDO bits are firmware presets for outputs that are OFF). */
    uint8_t en = 0;
    rc = dev->io.read8(dev->io.ctx, dev->addr, ELDEN_WL2868C_REG_LDO_ENABLE, &en);
    if (rc != 0) return rc;
    if (en & ELDEN_WL2868C_SYS_EN) {
        dev->inherited_mask = (uint8_t)(en & ELDEN_WL2868C_LDO_MASK);
        dev->enabled_mask = dev->inherited_mask;
    } else {
        dev->inherited_mask = 0u;
        dev->enabled_mask = 0u;
    }

    dev->initialized = true;
    return 0;
}

int elden_wl2868c_set_rail_limit(EldenWl2868c *dev, enum EldenWl2868cLdo ldo,
                                 uint32_t min_uv, uint32_t max_uv, bool allowed)
{
    if (!dev || !valid_ldo(ldo)) return WL_ERR_INVAL;
    const WlLdoHwSpec *s = &kLdoSpecs[ldo];
    if (!allowed) {
        dev->limits[ldo].allowed = false;
        dev->limits[ldo].min_uv = s->min_uv;
        dev->limits[ldo].max_uv = s->min_uv;
        return 0;
    }
    if (min_uv < s->min_uv || max_uv > s->max_uv || min_uv > max_uv) {
        return WL_ERR_RANGE;
    }
    dev->limits[ldo].min_uv = min_uv;
    dev->limits[ldo].max_uv = max_uv;
    dev->limits[ldo].allowed = true;
    return 0;
}

void elden_wl2868c_apply_tb322fc_limits(EldenWl2868c *dev)
{
    if (!dev) return;
    /* Tight safe envelopes around TB322FC DTS voltages so no sensor can ever be over-volted. */
    (void)elden_wl2868c_set_rail_limit(dev, EldenWl2868cLdo1, 1056000u, 1200000u, true);  /* S5KJNS DVDD 1.128 V */
    (void)elden_wl2868c_set_rail_limit(dev, EldenWl2868cLdo2, 1200000u, 1360000u, true);  /* GC08A8 DVDD 1.288 V */
    (void)elden_wl2868c_set_rail_limit(dev, EldenWl2868cLdo3, 2704000u, 2904000u, true);  /* GC08A8 AVDD 2.816 V */
    (void)elden_wl2868c_set_rail_limit(dev, EldenWl2868cLdo4, 2704000u, 2904000u, true);  /* S5KJNS AVDD 2.824 V */
    (void)elden_wl2868c_set_rail_limit(dev, EldenWl2868cLdo5, 2704000u, 2904000u, true);  /* GT9764 VCM  2.808 V */
    (void)elden_wl2868c_set_rail_limit(dev, EldenWl2868cLdo6, 1504000u, 1504000u, false); /* Unwired on TB322FC */
    (void)elden_wl2868c_set_rail_limit(dev, EldenWl2868cLdo7, 1704000u, 1896000u, true);  /* Shared DOVDD 1.800 V */
}

int elden_wl2868c_set_voltage_uv(EldenWl2868c *dev, enum EldenWl2868cLdo ldo, uint32_t uv)
{
    if (!dev || !dev->initialized || !valid_ldo(ldo)) return WL_ERR_INVAL;
    const EldenWl2868cRailLimit *lim = &dev->limits[ldo];
    if (!lim->allowed || uv < lim->min_uv || uv > lim->max_uv) return WL_ERR_RANGE;

    uint8_t code = 0;
    int rc = elden_wl2868c_uv_to_code(ldo, uv, &code);
    if (rc != 0) return rc;

    uint32_t actual_uv = 0;
    (void)elden_wl2868c_code_to_uv(ldo, code, &actual_uv);
    if (actual_uv < lim->min_uv || actual_uv > lim->max_uv) return WL_ERR_RANGE;

    const WlLdoHwSpec *s = &kLdoSpecs[ldo];
    rc = dev->io.write8(dev->io.ctx, dev->addr, s->vsel_reg, code);
    if (rc != 0) return rc;

    uint8_t readback = 0;
    rc = dev->io.read8(dev->io.ctx, dev->addr, s->vsel_reg, &readback);
    if (rc != 0) return rc;
    if ((readback & s->vsel_mask) != code) return WL_ERR_IO;

    dev->set_uv[ldo] = actual_uv;
    return 0;
}

int elden_wl2868c_get_voltage_uv(const EldenWl2868c *dev, enum EldenWl2868cLdo ldo, uint32_t *uv_out)
{
    if (!dev || !dev->initialized || !valid_ldo(ldo) || !uv_out) return WL_ERR_INVAL;
    const WlLdoHwSpec *s = &kLdoSpecs[ldo];
    uint8_t raw = 0;
    int rc = dev->io.read8(dev->io.ctx, dev->addr, s->vsel_reg, &raw);
    if (rc != 0) return rc;
    return elden_wl2868c_code_to_uv(ldo, raw, uv_out);
}

int elden_wl2868c_enable(EldenWl2868c *dev, enum EldenWl2868cLdo ldo)
{
    if (!dev || !dev->initialized || !valid_ldo(ldo)) return WL_ERR_INVAL;
    if (!dev->limits[ldo].allowed) return WL_ERR_RANGE;
    if (dev->refcnt[ldo] == UINT8_MAX) return WL_ERR_OVERFLOW;

    const uint8_t bit = (uint8_t)(1u << (unsigned)ldo);
    if (dev->refcnt[ldo] > 0u && (dev->enabled_mask & bit) != 0u) {
        dev->refcnt[ldo]++;
        return 0;
    }

    const uint8_t next_mask = (uint8_t)((dev->enabled_mask | bit) & ELDEN_WL2868C_LDO_MASK);
    const uint8_t reg_val = (uint8_t)(ELDEN_WL2868C_SYS_EN | next_mask);
    int rc = dev->io.write8(dev->io.ctx, dev->addr, ELDEN_WL2868C_REG_LDO_ENABLE, reg_val);
    if (rc != 0) return rc;

    uint8_t rb = 0;
    rc = dev->io.read8(dev->io.ctx, dev->addr, ELDEN_WL2868C_REG_LDO_ENABLE, &rb);
    if (rc != 0) return rc;
    if ((rb & (ELDEN_WL2868C_SYS_EN | bit)) != (ELDEN_WL2868C_SYS_EN | bit)) return WL_ERR_IO;

    dev->enabled_mask = next_mask;
    dev->refcnt[ldo]++;
    udelay(dev, ELDEN_WL2868C_ENABLE_RAMP_US);
    return 0;
}

int elden_wl2868c_disable(EldenWl2868c *dev, enum EldenWl2868cLdo ldo)
{
    if (!dev || !dev->initialized || !valid_ldo(ldo)) return WL_ERR_INVAL;
    if (dev->refcnt[ldo] == 0u) return WL_ERR_INVAL;

    if (dev->refcnt[ldo] > 1u) {
        dev->refcnt[ldo]--;
        return 0;
    }

    const uint8_t bit = (uint8_t)(1u << (unsigned)ldo);
    /* Preserve inherited firmware bit if any? Only clear bit if not inherited, or consumer owns it. */
    const uint8_t next_mask = (uint8_t)((dev->enabled_mask & (uint8_t)~bit) & ELDEN_WL2868C_LDO_MASK);
    const uint8_t reg_val = next_mask ? (uint8_t)(ELDEN_WL2868C_SYS_EN | next_mask) : 0x00u;

    /* Commit software state ONLY after hardware write succeeds (upstream wl2868c-v12 rule). */
    int rc = dev->io.write8(dev->io.ctx, dev->addr, ELDEN_WL2868C_REG_LDO_ENABLE, reg_val);
    if (rc != 0) return rc;

    dev->enabled_mask = next_mask;
    dev->refcnt[ldo] = 0u;
    return 0;
}

int elden_wl2868c_configure_and_enable(EldenWl2868c *dev, enum EldenWl2868cLdo ldo, uint32_t uv)
{
    if (!dev || !dev->initialized || !valid_ldo(ldo)) return WL_ERR_INVAL;
    /* If rail is already enabled by another consumer (e.g. shared LDO7), verify voltage matches! */
    if (dev->refcnt[ldo] > 0u) {
        uint8_t cur_code = 0, req_code = 0;
        int rc = elden_wl2868c_uv_to_code(ldo, uv, &req_code);
        if (rc != 0) return rc;
        if (dev->set_uv[ldo] != 0u) {
            (void)elden_wl2868c_uv_to_code(ldo, dev->set_uv[ldo], &cur_code);
            if (cur_code != req_code) return WL_ERR_RANGE;
        }
        return elden_wl2868c_enable(dev, ldo);
    }

    int rc = elden_wl2868c_set_voltage_uv(dev, ldo, uv);
    if (rc != 0) return rc;
    return elden_wl2868c_enable(dev, ldo);
}

int elden_wl2868c_is_enabled(const EldenWl2868c *dev, enum EldenWl2868cLdo ldo, bool *enabled_out)
{
    if (!dev || !dev->initialized || !valid_ldo(ldo) || !enabled_out) return WL_ERR_INVAL;
    uint8_t val = 0;
    int rc = dev->io.read8(dev->io.ctx, dev->addr, ELDEN_WL2868C_REG_LDO_ENABLE, &val);
    if (rc != 0) return rc;
    const uint8_t mask = (uint8_t)(ELDEN_WL2868C_SYS_EN | (1u << (unsigned)ldo));
    *enabled_out = ((val & mask) == mask);
    return 0;
}

int elden_wl2868c_shutdown_all(EldenWl2868c *dev, bool assert_reset)
{
    if (!dev || !dev->initialized) return WL_ERR_INVAL;
    int rc = dev->io.write8(dev->io.ctx, dev->addr, ELDEN_WL2868C_REG_LDO_ENABLE, 0x00u);
    if (rc == 0) {
        dev->enabled_mask = 0u;
        dev->inherited_mask = 0u;
        memset(dev->refcnt, 0, sizeof(dev->refcnt));
    }
    if (assert_reset && dev->io.set_reset) {
        int rrc = dev->io.set_reset(dev->io.ctx, true);
        if (rrc == 0) {
            dev->reset_released = false;
            dev->initialized = false;
        }
        if (rc == 0) rc = rrc;
    }
    return rc;
}

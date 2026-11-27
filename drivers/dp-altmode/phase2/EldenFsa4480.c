/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ON Semiconductor FSA4480 USB Type-C Analog Audio & DP SBU/AUX Polarity Switch Driver.
 * Pure freestanding C11 (-mgeneral-regs-only); zero heap allocs; zero mutable globals.
 */
#include "EldenFsa4480.h"
#include <string.h>

static int fsa_read8(const EldenFsa4480Dev *dev, uint8_t reg, uint8_t *out)
{
    if (!dev || !dev->ops.read8 || !out) return ELDEN_FSA4480_ERR_INVAL;
    return dev->ops.read8(dev->ops.ctx, dev->i2c_addr, reg, out);
}

static int fsa_write8(const EldenFsa4480Dev *dev, uint8_t reg, uint8_t val)
{
    if (!dev || !dev->ops.write8) return ELDEN_FSA4480_ERR_INVAL;
    return dev->ops.write8(dev->ops.ctx, dev->i2c_addr, reg, val);
}

static void fsa_delay(const EldenFsa4480Dev *dev, unsigned us)
{
    if (dev && dev->ops.delay_us) {
        dev->ops.delay_us(dev->ops.ctx, us);
    }
}

int elden_fsa4480_read_id(EldenFsa4480Dev *dev, uint8_t *out_id)
{
    if (!dev || !out_id) return ELDEN_FSA4480_ERR_INVAL;
    uint8_t id = 0u;
    int rc = fsa_read8(dev, ELDEN_FSA4480_REG_DEVICE_ID, &id);
    if (rc != ELDEN_FSA4480_OK) return rc;
    if (id == 0x00u || id == 0xffu) return ELDEN_FSA4480_ERR_NODEV;
    dev->device_id = id;
    *out_id = id;
    return ELDEN_FSA4480_OK;
}

int elden_fsa4480_init(EldenFsa4480Dev *dev,
                       const EldenFsa4480Ops *ops,
                       uint8_t i2c_addr,
                       bool supports_dp,
                       bool swap_sbu_lanes)
{
    if (!dev || !ops || !ops->read8 || !ops->write8) {
        return ELDEN_FSA4480_ERR_INVAL;
    }
    if (i2c_addr != ELDEN_FSA4480_ADDR_LONG_EDGE &&
        i2c_addr != ELDEN_FSA4480_ADDR_SHORT_EDGE) {
        return ELDEN_FSA4480_ERR_INVAL;
    }

    memset(dev, 0, sizeof(*dev));
    dev->ops            = *ops;
    dev->i2c_addr       = i2c_addr;
    dev->supports_dp    = supports_dp;
    dev->swap_sbu_lanes = swap_sbu_lanes;
    dev->mode           = EldenFsa4480ModeUsbSafe;

    uint8_t id = 0u;
    int rc = elden_fsa4480_read_id(dev, &id);
    if (rc != ELDEN_FSA4480_OK) return rc;

    uint8_t en = 0u, sel = 0u;
    rc = fsa_read8(dev, ELDEN_FSA4480_REG_SWITCH_ENABLE, &en);
    if (rc != ELDEN_FSA4480_OK) return rc;
    rc = fsa_read8(dev, ELDEN_FSA4480_REG_SWITCH_SELECT, &sel);
    if (rc != ELDEN_FSA4480_OK) return rc;

    dev->cur_enable = en;
    dev->cur_select = sel;
    dev->probed     = true;
    return ELDEN_FSA4480_OK;
}

int elden_fsa4480_set_mode(EldenFsa4480Dev *dev, enum EldenFsa4480Mode mode)
{
    if (!dev || !dev->probed) return ELDEN_FSA4480_ERR_INVAL;

    uint8_t sel = ELDEN_FSA4480_VAL_SEL_USB_SAFE;
    uint8_t en  = ELDEN_FSA4480_VAL_EN_USB_SAFE;

    switch (mode) {
    case EldenFsa4480ModeUsbSafe:
        sel = ELDEN_FSA4480_VAL_SEL_USB_SAFE;
        en  = ELDEN_FSA4480_VAL_EN_USB_SAFE;
        break;
    case EldenFsa4480ModeDpNormal:
        if (!dev->supports_dp) return ELDEN_FSA4480_ERR_UNSUPP;
        sel = dev->swap_sbu_lanes ? ELDEN_FSA4480_VAL_SEL_DP_FLIPPED
                                  : ELDEN_FSA4480_VAL_SEL_DP_NORMAL;
        en  = ELDEN_FSA4480_VAL_EN_DP_ACTIVE;
        break;
    case EldenFsa4480ModeDpFlipped:
        if (!dev->supports_dp) return ELDEN_FSA4480_ERR_UNSUPP;
        sel = dev->swap_sbu_lanes ? ELDEN_FSA4480_VAL_SEL_DP_NORMAL
                                  : ELDEN_FSA4480_VAL_SEL_DP_FLIPPED;
        en  = ELDEN_FSA4480_VAL_EN_DP_ACTIVE;
        break;
    case EldenFsa4480ModeAudioNormal:
        sel = ELDEN_FSA4480_VAL_SEL_AUDIO_NORMAL;
        en  = ELDEN_FSA4480_VAL_EN_AUDIO_ACTIVE;
        break;
    case EldenFsa4480ModeAudioFlipped:
        sel = ELDEN_FSA4480_VAL_SEL_AUDIO_FLIPPED;
        en  = ELDEN_FSA4480_VAL_EN_AUDIO_ACTIVE;
        break;
    case EldenFsa4480ModeOpen:
        sel = ELDEN_FSA4480_VAL_SEL_USB_SAFE;
        en  = ELDEN_FSA4480_VAL_EN_OPEN;
        break;
    default:
        return ELDEN_FSA4480_ERR_INVAL;
    }

    /* Break-before-make: disable SBU/audio switches before switching selector if SBU/audio
     * path polarity or function is changing, matching Linux fsa4480_switch_event(). */
    const uint8_t safe_en = (uint8_t)(dev->cur_enable & ~(ELDEN_FSA4480_EN_SBU | ELDEN_FSA4480_EN_AUDIO_SBU));
    if (sel != dev->cur_select && safe_en != dev->cur_enable) {
        int rc = fsa_write8(dev, ELDEN_FSA4480_REG_SWITCH_ENABLE, safe_en | ELDEN_FSA4480_EN_DEVICE);
        if (rc != ELDEN_FSA4480_OK) return rc;
    }

    int rc = fsa_write8(dev, ELDEN_FSA4480_REG_SWITCH_SELECT, sel);
    if (rc != ELDEN_FSA4480_OK) return rc;

    rc = fsa_write8(dev, ELDEN_FSA4480_REG_SWITCH_ENABLE, en);
    if (rc != ELDEN_FSA4480_OK) return rc;

    fsa_delay(dev, ELDEN_FSA4480_SWITCH_SETTLE_US);

    /* Verify both SWITCH_SELECT and SWITCH_ENABLE latched cleanly. */
    uint8_t rb_sel = 0u, rb_en = 0u;
    rc = fsa_read8(dev, ELDEN_FSA4480_REG_SWITCH_SELECT, &rb_sel);
    if (rc != ELDEN_FSA4480_OK) return rc;
    rc = fsa_read8(dev, ELDEN_FSA4480_REG_SWITCH_ENABLE, &rb_en);
    if (rc != ELDEN_FSA4480_OK) return rc;
    if (rb_sel != sel || rb_en != en) {
        return ELDEN_FSA4480_ERR_IO;
    }

    dev->cur_select = rb_sel;
    dev->cur_enable = rb_en;
    dev->mode       = mode;
    ++dev->mode_changes;
    return ELDEN_FSA4480_OK;
}

int elden_fsa4480_reset(EldenFsa4480Dev *dev)
{
    if (!dev || !dev->probed) return ELDEN_FSA4480_ERR_INVAL;

    int rc = fsa_write8(dev, ELDEN_FSA4480_REG_RESET, ELDEN_FSA4480_RESET_CMD);
    if (rc != ELDEN_FSA4480_OK) return rc;
    fsa_delay(dev, ELDEN_FSA4480_RESET_SETTLE_US);

    /* Disable autonomous jack detection so software controls SBU/audio switches deterministically. */
    rc = fsa_write8(dev, ELDEN_FSA4480_REG_FUNCTION_ENABLE, 0x00u);
    if (rc != ELDEN_FSA4480_OK) return rc;

    dev->cur_select = 0u;
    dev->cur_enable = ELDEN_FSA4480_EN_DEVICE;
    return elden_fsa4480_set_mode(dev, EldenFsa4480ModeUsbSafe);
}

int elden_fsa4480_set_dp_orientation(EldenFsa4480Dev *dev, bool flipped)
{
    return elden_fsa4480_set_mode(dev, flipped ? EldenFsa4480ModeDpFlipped
                                               : EldenFsa4480ModeDpNormal);
}

int elden_fsa4480_read_status(const EldenFsa4480Dev *dev, EldenFsa4480Status *out)
{
    if (!dev || !dev->probed || !out) return ELDEN_FSA4480_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    int rc;
    if ((rc = fsa_read8(dev, ELDEN_FSA4480_REG_DEVICE_ID,      &out->device_id))     != ELDEN_FSA4480_OK) return rc;
    if ((rc = fsa_read8(dev, ELDEN_FSA4480_REG_SWITCH_ENABLE,  &out->switch_enable)) != ELDEN_FSA4480_OK) return rc;
    if ((rc = fsa_read8(dev, ELDEN_FSA4480_REG_SWITCH_SELECT,  &out->switch_select)) != ELDEN_FSA4480_OK) return rc;
    if ((rc = fsa_read8(dev, ELDEN_FSA4480_REG_SWITCH_STATUS0, &out->status0))       != ELDEN_FSA4480_OK) return rc;
    if ((rc = fsa_read8(dev, ELDEN_FSA4480_REG_SWITCH_STATUS1, &out->status1))       != ELDEN_FSA4480_OK) return rc;
    return ELDEN_FSA4480_OK;
}

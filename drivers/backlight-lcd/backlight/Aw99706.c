/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adapted from UniXNU_elden/drivers/EldenBacklight/Aw99706.c.
 * Keep the TB322FC identity, inherited configuration and fault checks. */
#include "Aw99706.h"

enum {
    Mode = 0x00,
    BrightnessHigh = 0x04,
    BrightnessLow = 0x05,
    Config7 = 0x07,
    LedConfig = 0x0d,
    Flags = 0x10,
    Id = 0x11,
    Open = 0x12,
    Short = 0x13,
    Enable = 0x80,
};

static int read_byte(EldenBlPlatform *platform, uint8_t reg, uint8_t *value,
                     uint16_t *valid, enum EldenBacklightValid bit)
{
    int rc = elden_bl_platform_read(platform, reg, value);
    if (!rc)
        *valid |= bit;
    return rc;
}

static int read_power(EldenBlPlatform *platform, EldenBacklightRegisters *chip)
{
    int rc;
    if ((rc = read_byte(platform, BrightnessHigh, &chip->hi, &chip->valid, EldenBlValidHigh)) ||
        (rc = read_byte(platform, BrightnessLow, &chip->lo, &chip->valid, EldenBlValidLow)))
        return rc;
    return read_byte(platform, LedConfig, &chip->config, &chip->valid, EldenBlValidConfig);
}

int elden_aw99706_inspect(EldenBlPlatform *platform, EldenBacklightRegisters *chip)
{
    *chip = (EldenBacklightRegisters){0};
    int rc = read_byte(platform, Id, &chip->id, &chip->valid, EldenBlValidId);
    if (rc)
        return rc;
    if (chip->id != 7)
        return EldenBlIdentity;

    if ((rc = read_byte(platform, Mode, &chip->mode, &chip->valid, EldenBlValidMode)) ||
        (rc = read_power(platform, chip)) ||
        (rc = read_byte(platform, Open, &chip->open, &chip->valid, EldenBlValidOpen)) ||
        (rc = read_byte(platform, Short, &chip->shorted, &chip->valid, EldenBlValidShort)) ||
        (rc = read_byte(platform, Flags, &chip->flags, &chip->valid, EldenBlValidFlags)) ||
        (rc = read_byte(platform, Config7, &chip->config7, &chip->valid, EldenBlValidCfg7)))
        return rc;

    /* LED1..4 and the inherited register brightness mode for this SKU. */
    if ((chip->mode & 3) != 1 || (chip->config & 0x7f) != 0x78 || (chip->config7 & 3) != 1)
        return EldenBlConfiguration;
    if (chip->open || chip->shorted || chip->flags)
        return EldenBlFault;
    return 0;
}

int elden_aw99706_set_enabled(EldenBlPlatform *platform, const EldenBacklightRegisters *chip,
                            bool enabled, EldenBacklightRegisters *readback)
{
    uint8_t wanted = (uint8_t)((chip->config & 0x7f) | (enabled ? Enable : 0));
    if (wanted == chip->config)
        return 0; /* Inspect just confirmed the requested state. */

    int rc = elden_bl_platform_write(platform, LedConfig, wanted);
    if (rc)
        return rc;

    rc = read_power(platform, readback);
    if (rc)
        return rc;
    if (readback->hi != chip->hi || readback->lo != chip->lo || readback->config != wanted)
        return EldenBlVerify;
    return 0;
}

int elden_aw99706_set_level(EldenBlPlatform *platform, const EldenBacklightRegisters *chip,
                            uint16_t level, EldenBacklightRegisters *readback)
{
    if (level > 4095u)
        level = 4095u;
    const uint8_t want_hi = (uint8_t)((chip->hi & 0xf0u) | ((level >> 8) & 0x0fu));
    const uint8_t want_lo = (uint8_t)(level & 0xffu);
    const uint8_t want_cfg = (uint8_t)((chip->config & 0x7fu) | (level ? Enable : 0u));
    if (want_hi == chip->hi && want_lo == chip->lo && want_cfg == chip->config)
        return 0;

    int rc = 0;
    if (want_hi != chip->hi) {
        rc = elden_bl_platform_write(platform, BrightnessHigh, want_hi);
        if (rc)
            return rc;
    }
    if (want_lo != chip->lo || want_hi != chip->hi) {
        rc = elden_bl_platform_write(platform, BrightnessLow, want_lo);
        if (rc)
            return rc;
    }
    if (want_cfg != chip->config) {
        rc = elden_bl_platform_write(platform, LedConfig, want_cfg);
        if (rc)
            return rc;
    }

    rc = read_power(platform, readback);
    if (rc)
        return rc;
    if (readback->hi != want_hi || readback->lo != want_lo || readback->config != want_cfg)
        return EldenBlVerify;
    return 0;
}

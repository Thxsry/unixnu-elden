/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ELDEN_24B156_AW99706_H
#define ELDEN_24B156_AW99706_H

#include "Backlight.h"

static inline EldenBacklightReading elden_aw99706_reading(const EldenBacklightRegisters *chip)
{
    EldenBacklightReading reading = {
        .level = (uint16_t)(((chip->hi & 0x0f) << 8) | chip->lo),
        .enabled = (chip->config & 0x80) != 0,
    };
    return reading;
}

int elden_aw99706_inspect(EldenBlPlatform *platform, EldenBacklightRegisters *chip);
int elden_aw99706_set_enabled(EldenBlPlatform *platform, const EldenBacklightRegisters *chip,
                            bool enabled, EldenBacklightRegisters *readback);
int elden_aw99706_set_level(EldenBlPlatform *platform, const EldenBacklightRegisters *chip,
                            uint16_t level, EldenBacklightRegisters *readback);

#endif

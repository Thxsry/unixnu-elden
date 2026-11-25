// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Backlight.h"

namespace EldenLcdPm {
enum Request : unsigned { None, Off, On };

inline bool observe(Request &pending, unsigned stage, int status, unsigned long ordinal)
{
    if (stage != 4 || status != 0 || ordinal > 1)
        return false;
    __atomic_store_n(&pending, ordinal == 0 ? Off : On, __ATOMIC_RELEASE);
    return true;
}

inline Request drain(Request &pending)
{
    return __atomic_exchange_n(&pending, None, __ATOMIC_ACQ_REL);
}

inline EldenBacklightOperation operation(unsigned mode, Request request, bool qualified)
{
    if (mode < 2 || !qualified || request == None)
        return EldenBacklightRead;
    return request == Off ? EldenBacklightDisable : EldenBacklightEnable;
}

inline uint32_t nextScreenState(uint32_t current, bool sleeping)
{
    return sleeping ? ((current & ~1u) + 1u) : ((current | 1u) + 1u);
}

inline uint16_t updateSavedLevel(uint16_t currentSaved, uint16_t incoming)
{
    if (!incoming)
        return currentSaved;
    return incoming > 4095u ? 4095u : incoming;
}

inline unsigned defaultDsiSleepMode(unsigned lcdMode)
{
    return lcdMode == 3u ? 1u : 0u;
}

inline uint32_t dcsShortWriteWord(uint8_t cmd)
{
    return 0x80050000u | uint32_t(cmd);
}
}

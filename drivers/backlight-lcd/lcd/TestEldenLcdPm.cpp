// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "EldenLcdPm.h"
#include <assert.h>
#include <limits.h>

int main()
{
    using namespace EldenLcdPm;
    Request pending = None;
    assert(!observe(pending, 1, 0, 0));
    assert(!observe(pending, 2, 0, 1));
    assert(!observe(pending, 3, 0, 0));
    assert(!observe(pending, 4, -1, 0));
    assert(!observe(pending, 4, 1000, 1));
    assert(!observe(pending, 4, 0, ULONG_MAX));
    assert(drain(pending) == None);

    assert(observe(pending, 4, 0, 0));
    assert(!observe(pending, 4, -1, 1));
    assert(drain(pending) == Off);
    assert(drain(pending) == None);
    assert(observe(pending, 4, 0, 0));
    assert(observe(pending, 4, 0, 1));
    assert(drain(pending) == On);
    assert(drain(pending) == None);

    assert(operation(0, Off, true) == EldenBacklightRead);
    assert(operation(1, Off, true) == EldenBacklightRead);
    assert(operation(1, On, true) == EldenBacklightRead);
    assert(operation(2, None, true) == EldenBacklightRead);
    assert(operation(2, Off, false) == EldenBacklightRead);
    assert(operation(2, On, false) == EldenBacklightRead);
    assert(operation(2, Off, true) == EldenBacklightDisable);
    assert(operation(2, On, true) == EldenBacklightEnable);

    assert(nextScreenState(0u, true) == 1u);
    assert(nextScreenState(1u, false) == 2u);
    assert(nextScreenState(2u, true) == 3u);
    assert(nextScreenState(3u, false) == 4u);
    assert(nextScreenState(1u, true) == 1u);
    assert(nextScreenState(2u, false) == 4u);

    assert(updateSavedLevel(0u, 1600u) == 1600u);
    assert(updateSavedLevel(1600u, 0u) == 1600u);
    assert(updateSavedLevel(1600u, 2500u) == 2500u);
    assert(updateSavedLevel(2500u, 5000u) == 4095u);

    assert(defaultDsiSleepMode(0u) == 0u);
    assert(defaultDsiSleepMode(1u) == 0u);
    assert(defaultDsiSleepMode(2u) == 0u);
    assert(defaultDsiSleepMode(3u) == 1u);

    assert(dcsShortWriteWord(0x28u) == 0x80050028u);
    assert(dcsShortWriteWord(0x10u) == 0x80050010u);
    assert(dcsShortWriteWord(0x11u) == 0x80050011u);
    assert(dcsShortWriteWord(0x29u) == 0x80050029u);
}

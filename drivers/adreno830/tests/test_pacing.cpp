// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeAdrenoPacing.h"
#include <cassert>
#include <cstdio>
int main() {
    using namespace NativeAdrenoPacing;
    static_assert(visibleHeavyIntervalUs(true,true)==28000);
    static_assert(visibleHeavyIntervalUs(false,true)==66000);
    static_assert(visibleHeavyWaitLimitUs(true,true)==48000);
    static_assert(visibleHeavyWaitLimitUs(false,true)==84000);
    static_assert(visibleHeavyIntervalUs(false,false)==550000);
    static_assert(visibleHeavyWaitLimitUs(false,false)==550000);
    static_assert(focusedUiRole(7) && !focusedUiRole(5) && !focusedUiRole(6) && !focusedUiRole(0));
    static_assert(!focusedSlack(200000,0,0));
    static_assert(!focusedSlack(200000,100000,220000));
    static_assert(focusedSlack(219999,100000,150000));
    static_assert(!focusedSlack(220000,100000,150000));
    static_assert(!animationRecent(true, 250000, 100000));
    static_assert(animationRecent(true, 219999, 100000));
    static_assert(!animationRecent(true, 220000, 100000));
    static_assert(!animationRecent(true, 100000, 0));
    static_assert(!animationRecent(true, 0, 100000));
    static_assert(!visibleHeavyGate(true, false, false, false));
    static_assert(visibleHeavyGate(true, true, false, false));
    static_assert(visibleHeavyGate(true, false, true, false));
    static_assert(!visibleHeavyGate(false, true, true, true));
    static_assert(visibleHeavyGate(true,false,false,true));
    assert(visibleHeavyWaitLimitUs(false,true)>visibleHeavyIntervalUs(false,true));
    std::puts("PASS: visible GPU pacing limits, orientation, post-high window and idle expiry");
}

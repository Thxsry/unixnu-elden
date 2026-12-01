// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeAdrenoPacing.h"
#include <cassert>
#include <cstdio>
int main() {
    using namespace NativeAdrenoPacing;
    static_assert(!samplesExpired(600000,0) && !samplesExpired(9,10));
    static_assert(!samplesExpired(599999,100000) && samplesExpired(600000,100000));
    static_assert(decayedHeavyUs(0,1000,2000)==0);
    static_assert(decayedHeavyUs(20000,0,2000)==0);
    static_assert(decayedHeavyUs(20000,2000,1000)==0);
    static_assert(decayedHeavyUs(20000,1000,1000)==20000);
    static_assert(decayedHeavyUs(20000,1000,5001000)==10000);
    static_assert(decayedHeavyUs(20000,1000,10001000)==0);
    static_assert(prevHeavyActive(20000,1000,1000));
    static_assert(prevHeavyActive(20000,1000,6999000));
    static_assert(!prevHeavyActive(20000,1000,7001000));
    static_assert(!prevHeavyActive(20000,1000,10001000));
    assert(prevHeavyActive(16000,100000,5100000));
    assert(!prevHeavyActive(16000,100000,7000000));
    std::puts("PASS: GPU sample 500 ms expiry and 10 s decayed prev_heavy_us fresh_wake guard");
}

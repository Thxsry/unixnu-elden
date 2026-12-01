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
    static_assert(kPrevHeavyThresholdUs==18000u);
    static_assert(throttleLimitUs(true,true,false,true,true,false)==90000u);
    static_assert(throttleLimitUs(true,true,false,true,false,false)==90000u);
    static_assert(throttleLimitUs(true,false,false,true,true,false)==32000u);
    static_assert(throttleLimitUs(true,false,false,false,true,false)==16000u);
    static_assert(throttleLimitUs(true,true,false,false,true,true)==180000u);
    static_assert(throttleLimitUs(true,true,false,false,true,false)==140000u);
    static_assert(throttleLimitUs(true,true,false,false,false,true)==16000u);
    static_assert(throttleLimitUs(false,false,true,true,true,true)==8000u);
    static_assert(throttleLimitUs(false,false,false,true,true,true)==120000u);
    static_assert(throttleLimitUs(false,false,false,false,true,true)==200000u);
    static_assert(throttleLimitUs(false,false,false,false,true,false)==160000u);
    assert(prevHeavyActive(16000,100000,5100000));
    assert(!prevHeavyActive(16000,100000,7000000));
    std::puts("PASS: GPU sample 500 ms expiry, 10 s decayed prev_heavy_us (>12.8 ms) and throttle_limit_us policy");
}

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
    // Phase 3 adaptive post-HI budget & hysteresis boundary tests:
    static_assert(!renderHeavy(false,5000,3));
    static_assert(!renderHeavy(false,4499,4));
    static_assert(renderHeavy(false,4500,4));
    static_assert(renderHeavy(true,4001,4));
    static_assert(!renderHeavy(true,4000,4));
    static_assert(!renderHeavy(true,6000,3));
    // Zero-window same-tick must explicitly return NoFit (no fake window on retire_age==0):
    static_assert(postHiBudget({6500,1800,8333,6500,0})==LaunchDecision::NoFit);
    static_assert(postHiBudget({6033,1800,8333,6033,0})==LaunchDecision::NoFit);
    // Positive window exact boundaries (render=4800, client=1800, T=8333 -> max_retire=1233):
    static_assert(postHiBudget({4800,1800,8333,6033,1233})==LaunchDecision::Fits);
    static_assert(postHiBudget({4800,1800,8333,6034,1233})==LaunchDecision::NoFit);
    static_assert(postHiBudget({4800,1800,8333,6033,1234})==LaunchDecision::NoFit);
    // Late retire observation (retire_age==0, but issue_age==7000 > T-cost=6033) caught by issue_age:
    static_assert(postHiBudget({4800,1800,8333,7000,0})==LaunchDecision::NoFit);
    // Overdue predicted next render or multi-CB burst falls back to Legacy:
    static_assert(postHiBudget({4800,1800,8333,8333,0})==LaunchDecision::Legacy);
    static_assert(postHiBudget({4800,1800,4000,1000,100})==LaunchDecision::Legacy);
    static_assert(postHiBudget({4800,1800,8333,6000,2801})==LaunchDecision::Legacy);
    // 60 Hz interval clamps T to 8333:
    static_assert(postHiBudget({4800,1800,16666,6033,1233})==LaunchDecision::Fits);
    static_assert(postHiBudget({4800,1800,16666,6033,1234})==LaunchDecision::NoFit);
    // 1-frame adaptive guard expiry boundary (8332 -> 1 us, 8333 -> 0 us):
    static_assert(adaptiveWaitUs(1000,1000+8333)==500u);
    static_assert(adaptiveWaitUs(1000+8332,1000+8333)==1u);
    static_assert(adaptiveWaitUs(1000+8333,1000+8333)==0u);
    static_assert(adaptiveWaitUs(1000+9000,1000+8333)==0u);
    static_assert(adaptiveWaitUs(1000,0)==0u);
    std::puts("PASS: GPU sample 500 ms expiry, 10 s decayed prev_heavy_us, and Phase 3 adaptive post-HI budget");
}

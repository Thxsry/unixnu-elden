// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace NativeAdrenoPacing {
// Active EMA and 4-sample ring expire together after 500 ms of idle so stale
// bursts cannot combine with one fresh sample on resume.
constexpr bool samplesExpired(uint64_t now,uint64_t last) {
    return last && now>=last && now-last>=500000u;
}

// Lightweight decayed historical >18.0 ms GPU-duration hint (~10 s horizon).
// Used purely to withhold the 2-frame fresh_wake bypass after a client has
// already proved >18.0 ms hardware GPU frames, without hardcoding process names.
constexpr uint32_t kPrevHeavyThresholdUs=18000u;
constexpr uint64_t kPrevHeavyDecayUs=10000000u;
constexpr uint32_t kPrevHeavyFloorUs=6000u;

constexpr uint32_t decayedHeavyUs(uint32_t prev_us,uint64_t at_us,uint64_t now_us) {
    if(!prev_us || !at_us || now_us<at_us)return 0u;
    const uint64_t dt=now_us-at_us;
    if(dt>=kPrevHeavyDecayUs)return 0u;
    return static_cast<uint32_t>((uint64_t(prev_us)*(kPrevHeavyDecayUs-dt))/kPrevHeavyDecayUs);
}

constexpr bool prevHeavyActive(uint32_t prev_us,uint64_t at_us,uint64_t now_us) {
    return decayedHeavyUs(prev_us,at_us,now_us)>kPrevHeavyFloorUs;
}

// Anti-starvation discretionary throttle ceiling before allow_throttle switches
// to false (hardware RB1 concurrency caps remain non-bypassable).
constexpr uint64_t throttleLimitUs(bool focal_ui,bool super_heavy_focal,bool light_non_focal,
                                   bool orient_active,bool hi_animating,bool touch_protect) {
    if(!focal_ui) {
        if(light_non_focal)return 8000u;
        if(orient_active)return 120000u;
        return (hi_animating && touch_protect)?200000u:160000u;
    }
    if(super_heavy_focal) {
        if(orient_active)return 90000u;
        if(hi_animating)return touch_protect?180000u:140000u;
        return 16000u;
    }
    return orient_active?32000u:16000u;
}

// Phase 3 adaptive RB0 post-HI launch budget (Level-0, medium external clients).
// Activates only under sustained heavy render load (>=4.5 ms HW EMA, 4+ valid HW samples;
// exits <=4.0 ms) so light workloads such as 120 Hz screen recording (~3.6 ms) stay on the
// proven legacy 2.8 ms post-HI window.
enum class LaunchDecision : uint8_t { Legacy, Fits, NoFit };

struct LaunchBudget {
    uint32_t render_us;
    uint32_t client_us;
    uint32_t interval_us;
    uint64_t issue_age_us;
    uint64_t retire_age_us;
};

constexpr uint32_t kRenderHeavyEnterUs=4500u;
constexpr uint32_t kRenderHeavyExitUs=4000u;
constexpr uint8_t  kRenderHeavyMinSamples=4u;
constexpr uint32_t kAdaptivePeriodCapUs=8333u;
constexpr uint32_t kAdaptiveMinIntervalUs=5500u;
constexpr uint32_t kAdaptiveMarginUs=500u;
constexpr uint32_t kAdaptiveGuardUs=8333u;
constexpr uint32_t kLegacyPostHiWindowUs=2800u;

constexpr bool renderHeavy(bool was_heavy,uint32_t ema_us,uint8_t samples) {
    if(samples<kRenderHeavyMinSamples)return false;
    return was_heavy?(ema_us>kRenderHeavyExitUs):(ema_us>=kRenderHeavyEnterUs);
}

constexpr LaunchDecision postHiBudget(const LaunchBudget &b) {
    if(!b.render_us || !b.client_us || b.interval_us<kAdaptiveMinIntervalUs)
        return LaunchDecision::Legacy;
    const uint64_t T=b.interval_us<kAdaptivePeriodCapUs
        ?uint64_t(b.interval_us):uint64_t(kAdaptivePeriodCapUs);
    if(b.issue_age_us>=T || b.retire_age_us>kLegacyPostHiWindowUs)
        return LaunchDecision::Legacy;
    const uint64_t cost=uint64_t(b.client_us)+kAdaptiveMarginUs;
    if(uint64_t(b.render_us)+cost>=T)
        return LaunchDecision::NoFit;
    const uint64_t max_retire_age=T-uint64_t(b.render_us)-cost;
    const uint64_t max_issue_age=(T>cost)?(T-cost):0u;
    return (b.retire_age_us<=max_retire_age && b.issue_age_us<=max_issue_age)
        ?LaunchDecision::Fits:LaunchDecision::NoFit;
}

constexpr uint32_t adaptiveWaitUs(uint64_t now_us,uint64_t adaptive_until_us) {
    if(!adaptive_until_us || now_us>=adaptive_until_us)return 0u;
    const uint64_t rem=adaptive_until_us-now_us;
    return rem<500u?uint32_t(rem):500u;
}
}

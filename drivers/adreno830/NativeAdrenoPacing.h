// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace NativeAdrenoPacing {
// Active EMA and 4-sample ring expire together after 500 ms of idle so stale
// bursts cannot combine with one fresh sample on resume.
constexpr bool samplesExpired(uint64_t now,uint64_t last) {
    return last && now>=last && now-last>=500000u;
}

// Lightweight decayed historical >12.8 ms GPU-duration hint (~10 s horizon).
// Used purely to withhold the 2-frame fresh_wake bypass after a client has
// already proved >12.8 ms hardware GPU frames, without hardcoding process names.
constexpr uint32_t kPrevHeavyThresholdUs=12800u;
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
}

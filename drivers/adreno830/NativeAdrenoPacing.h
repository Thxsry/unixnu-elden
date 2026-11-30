// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Visible, expensive work is still isolated on RB1 at preemption level 0.
// Limit discretionary pacing without turning the foreground into background
// work. The mandatory dependency/fence waits are not bypassed by these limits.
namespace NativeAdrenoPacing {
// Darwin's UI_FOCAL role is 7 (see NativeAdrenoUserClient::isFocalUiRole).
// Ordinary UI and UI_NON_FOCAL include visible wall/preview/compositor helpers:
// their original isolation must remain in place while a different scene scrolls.
constexpr bool focusedUiRole(int32_t role) { return role == 7; }
// A focused heavy producer may borrow the short pacing window only when
// recent hardware measurements show the compositor is light. Unknown timing
// is conservative; a slow high-priority job holds protection for 120 ms.
constexpr bool focusedSlack(uint64_t now,uint64_t measuredAt,uint64_t protectUntil) {
    return measuredAt && now>=measuredAt && now-measuredAt<120000u && now>=protectUntil;
}
constexpr uint64_t visibleHeavyIntervalUs(bool orientation, bool focused) {
    return orientation ? 28000u : (focused ? 66000u : 550000u);
}
constexpr uint64_t visibleHeavyWaitLimitUs(bool orientation, bool focused) {
    return orientation ? 48000u : (focused ? 84000u : 550000u);
}
constexpr bool animationRecent(bool active, uint64_t now, uint64_t last) {
    return active && last && now >= last && now - last < 120000u;
}
constexpr bool visibleHeavyGate(bool activeGesture, bool withinInterval,
                                 bool outsidePostHighWindow, bool protectOtherUi) {
    return activeGesture && (withinInterval || outsidePostHighWindow || protectOtherUi);
}
}

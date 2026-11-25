// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native Elden NT36536 touch event service: owned subclass of 24B156 IOHIDEventService.
// Dispatches Digitizer Collection + Finger IOHIDEvents directly into IOHIDEventSystem,
// bypassing IOHIDInterface / DriverKit AppleUserHIDDrivers.dext and pairGuard, while
// preserving hardware GPIO 162 IRQ timestamps, full 19040x30400 precision, calibrated
// radii, SurfaceDimensions, and Grape edge-gesture flags (FromEdgeTip).
#pragma once
#include <stdint.h>
extern "C" {
#include "EldenNovatekTouch.h"
}
class IOService;
extern "C" {
// Registers EldenTouchService (preModLoad/static init/postModLoad). IOHIDFamily must already be loaded. 0 on success.
int elden_touch_service_register(void);
// Creates an initialized, unattached EldenTouchService (retained by caller), or nullptr.
IOService *elden_touch_service_create(void);
// Dispatches one touch frame with hardware IRQ timestamp (0 = mach_absolute_time()). 0 on success.
int elden_touch_service_deliver(IOService *service, const struct elden_touch_frame *frame, uint64_t timestamp);
// Counters: [0] events ok [1] events failed [2] contacts begun [3] lifts sent [4] frames with >=2 contacts.
void elden_touch_service_counters(IOService *service, uint32_t out[5]);
}

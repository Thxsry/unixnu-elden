// SPDX-License-Identifier: BSD-2-Clause-Patent
// Elden NT36536 digitizer as an owned subclass of the original iPadOS 27.2.1 IOHIDDevice (ABI: OriginalHidDeviceABI.h).
#pragma once
#include <stdint.h>
extern "C" {
#include "EldenNovatekTouch.h"
}
class IOService;
class IORegistryEntry;
extern "C" {
// Registers the class (preModLoad/static init/postModLoad). IOHIDFamily must already be loaded. 0 on success.
int elden_touch_hid_register(void);
// A new, initialised, not yet attached device (the object is retained by the caller), or nullptr.
IOService *elden_touch_hid_create(bool buttons);
// Deliver one frame as an HID report on the device's own work loop; 0 on success (kIOReturn otherwise).
int elden_touch_hid_deliver(IOService *device, const struct elden_touch_frame *frame);
int elden_touch_hid_buttons(IOService *device, uint8_t mask);
// Counters for logging: [0] reports ok [1] reports failed [2] contacts begun [3] lifts sent [4] frames with >=2 contacts.
void elden_touch_hid_counters(IOService *device, uint32_t out[5]);
}

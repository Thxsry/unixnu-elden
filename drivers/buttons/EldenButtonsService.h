/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Owned IOHIDEventService Consumer Control subclass for TB322FC physical buttons on 24B156.
 * Shares exact 219-slot PAC ABI fixture (hid-event-service-24B156.json) with EldenTouchService;
 * uses existing bound slot 183 (dispatchKeyboardEvent, div 0x189) — zero new IOHIDFamily bindings. */
#pragma once
#include <stdint.h>

class IOService;

#ifdef __cplusplus
extern "C" {
#endif

/* Register EldenButtonsService OSMetaClass (call after IOHIDFamily is loaded). Returns 0 on success. */
int elden_buttons_service_register(void);

/* Create an initialized, unattached EldenButtonsService (retained by caller), or nullptr. */
IOService *elden_buttons_service_create(void);

/* Dispatch one HID Consumer Control key edge (usage 0x30/0xE9/0xEA, value 1=press 0=release). Returns 0 on success. */
int elden_buttons_service_dispatch(IOService *service, uint32_t usage_page, uint32_t usage, uint32_t value, uint64_t timestamp);

/* Counters: [0] events ok, [1] events failed. */
void elden_buttons_service_counters(IOService *service, uint32_t out[2]);

#ifdef __cplusplus
}
#endif

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Physical Buttons kernel entry (Power, Vol+, Vol-).
 * Config via /chosen u32 "elden-btns" OR boot-arg "elden-btns" / "btns" (default 0 = inert):
 *   1 = Phase B0: SPMI observer survey + raw/debounced edge logging only (no HID publish)
 *   2 = Phase B1/B2: Full Consumer Control IOHIDEventService attached to IOHIDResource */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Safe to call once from LegacyDisplayProbe / platform startup; inert unless elden-btns >= 1. */
void elden_buttons_probe(void);

/* Exported key activity counters (matches PaganiInput semantics for cpugov / safe long-press quiesce). */
extern volatile uint32_t pagani_input_key_events;
extern volatile uint32_t pagani_input_power_held;

#ifdef __cplusplus
}
#endif

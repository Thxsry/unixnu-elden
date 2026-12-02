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

/* Inject a Consumer Control HID usage edge (e.g. 0x30 Power). Returns 0 on success. */
int elden_buttons_inject_usage(uint32_t usage, uint32_t pressed);

/* Arm/disarm physical Power Button wake across S2Idle on shared SPMI EE0 INTID 778. */
void elden_buttons_s2idle_arm(uint32_t enable);

/* Optional screen-state change wake hint (e.g. from display PM) to wake dark-IRQ wait immediately. */
void elden_buttons_set_screen_off(uint32_t screen_off);

/* Exported key activity counters (matches PaganiInput semantics for cpugov / safe long-press quiesce). */
extern volatile uint32_t pagani_input_key_events;
extern volatile uint32_t pagani_input_power_held;

#ifdef __cplusplus
}
#endif

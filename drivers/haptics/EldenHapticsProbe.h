/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual X-Axis Haptics (2x AW86937 on I2C6 0x5A/0x5B) Phase 1 kernel entry for iPadOS 27.2.1 (24B156).
 *
 * Config via /chosen u32 OR boot-args (default 0 = 100% inert, zero MMIO, zero threads):
 *   elden-haptics      : 0 = inert (default)
 *                        1 = probe-only (I2C6 + GPIO 127/119 reset + CHIPID/REVID/GLBRD5/SYSINT + SRAM load + standby)
 *                        2 = probe + safe short self-test at t+3s (L 2x tap -> 300 ms -> R 2x tap -> 300 ms -> Dual L+R tap)
 *   elden-haptics-play : 0 = CONT short pulse (default, 25 ms), 1 = inline 107 B RAM click */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_HAPTICS_MASK_LEFT  (1u << 0)
#define ELDEN_HAPTICS_MASK_RIGHT (1u << 1)
#define ELDEN_HAPTICS_MASK_BOTH  (ELDEN_HAPTICS_MASK_LEFT | ELDEN_HAPTICS_MASK_RIGHT)

/* Safe to call once from platform startup; 100% inert unless /chosen or boot-arg elden-haptics >= 1. */
void elden_haptics_probe(void);

/* Simple kernel trigger helper: mask bit0=Left (0x5A), bit1=Right (0x5B); gain 1..0x7f (0 = default 0x60).
 * Returns 0 on success, -19 (-ENODEV) if haptics not probed/ready, or negative error code on failure. */
int elden_haptics_click(unsigned mask, unsigned gain);

#ifdef __cplusplus
}
#endif

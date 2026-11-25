/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual X-Axis Haptics (2x AW86937) Phase 2 system feedback & sysctl interface.
 *
 * Exports:
 *   - SYSCTL_PROC kern.elden_haptics:
 *       READ  (any caller): concise status line ("v=2 ready=3 mode=2 play=0 ...")
 *       WRITE (authorized callers: root or com.elden.haptics.control entitlement):
 *             bounded semantic commands ("selection", "light", "medium", "heavy", "rigid",
 *             "soft", "success", "warning", "error", "left", "right", "sweep",
 *             "sys:<AudioServicesID>", "custom:<gain>:<ms>:<balance>:<mask>", "stop", "play:<0..2>")
 *   - IOService "EldenHaptics" registry entry under IOService::getPlatform() (0 static ctors).
 *   - In-kernel trigger APIs (elden_haptics_trigger_pattern, elden_haptics_trigger_system_sound,
 *     elden_haptics_stop_all) for platform drivers & button/UI hooks. */
#pragma once
#include "EldenAw86937.h"
#include "EldenHapticsPatterns.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Publish Phase 2 sysctl backend & "EldenHaptics" IOService after Phase 1 probe succeeds.
 * hw_lock is the Phase 1 IOLock*; left/right handles must remain live while Phase 2 runs.
 * Returns 0 on success, negative errno on failure. */
int elden_haptics_p2_publish(void *hw_lock,
                             EldenAw86937 *left,
                             EldenAw86937 *right,
                             bool left_ready,
                             bool right_ready,
                             unsigned mode,
                             unsigned play_mode);

/* Run the Phase 2 haptic worker loop on the caller's kernel thread (sleeps with 0% CPU when idle). */
void elden_haptics_p2_run(void);

/* Request clean shutdown of the Phase 2 worker loop (idempotent). */
void elden_haptics_p2_shutdown(void);

/* In-kernel async semantic pattern trigger (non-blocking, duty-cycle bounded).
 *   pattern      : enum EldenHapticPattern (1..12)
 *   intensity    : 0 = default (100%), 1..100 = percentage scale
 *   balance      : -100 (full Left) .. 0 (center) .. +100 (full Right)
 *   channel_mask : 0 = pattern default, else bit0=L | bit1=R
 * Returns 0 if queued, -19 (-ENODEV) if not ready, -11 (-EAGAIN) if throttled, -22 (-EINVAL) if invalid. */
int elden_haptics_trigger_pattern(uint8_t pattern,
                                  uint8_t intensity,
                                  int8_t balance,
                                  uint8_t channel_mask);

/* In-kernel trigger using an Apple AudioServicesSystemSoundID (1104/1519/1520/1521/1522/4095). */
int elden_haptics_trigger_system_sound(uint32_t sound_id, uint8_t intensity, int8_t balance);

/* Immediately cancel any pending/in-flight pattern and issue mandatory 2-step STOP on ready motors. */
int elden_haptics_stop_all(void);

#ifdef __cplusplus
}
#endif

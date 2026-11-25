/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (elden / SM8750P) Dual Camera Subsystem Phase 1 XNU/IOKit Probe.
 *
 * Activation (100% INERT by default):
 *   - Reads /chosen "elden-cam" (uint32) or boot-arg "elden-cam=<N>":
 *       0 (default): Completely inert (zero MMIO, zero allocations, zero threads).
 *       1:           Safe I2C10 WL2868C PMIC chip-ID check (0x2f reg 0x00 == 0x82) ONLY.
 *       2:           Full Phase 1 bring-up: WL2868C init + CAM_CC/MCLK + CCI0/CCI1 +
 *                    Rear S5KJNS (0x56 -> 0x38ee) & Front GC08A8 (0x31 -> 0x08a8) chip-ID
 *                    probe + strict reverse power-down & all-off PMIC shutdown. */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t mode;
    uint8_t  pmic_ok;
    uint8_t  pmic_id;
    uint8_t  rear_ok;
    uint8_t  front_ok;
    uint16_t rear_chip_id;
    uint16_t front_chip_id;
    int32_t  pmic_rc;
    int32_t  rear_rc;
    int32_t  front_rc;
} EldenCamProbeStatus;

/* Safe non-blocking Phase 1 entry point (inert unless elden-cam >= 1). */
void elden_cam_probe(void);

/* Snapshot latest Phase 1 probe status (returns 0 if probe completed, -19 if not started). */
int elden_cam_probe_status(EldenCamProbeStatus *out);

#ifdef __cplusplus
}
#endif

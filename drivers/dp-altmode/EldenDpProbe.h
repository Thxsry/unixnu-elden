/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C DisplayPort Alt-Mode Phase 1 XNU/IOKit Probe.
 *
 * Activation (100% INERT by default):
 *   Reads /chosen "elden-dp" (uint32) or boot-arg "elden-dp=<N>":
 *     0 (default / absent): Completely inert (zero MMIO, zero allocs, zero threads).
 *     1                   : Strictly read-only hardware survey of MDSS top, DISP_CC
 *                           DPTX0 clocks, MDSS DP0 AHB/AUX/LINK/HPD, QMP v8 Combo PHY,
 *                           and TLMM GPIO 61 orientation pin.
 *     2                   : Full Phase 1 bring-up: QMP Combo PHY DP init + AUX DPCD
 *                           capability read + E-DDC EDID 1.4/CTA-861 read & parse +
 *                           DP 1.4 CR+EQ Link Training + integer MSA/TU/MVID calculation
 *                           + clean PHY/AUX teardown back to safe idle.
 *
 * Optional overrides (/chosen u32 or boot-arg):
 *   elden-dp-pin   : 0 = auto (Pin C 4-lane), 1 = Pin C (4-lane DP), 2 = Pin D (2-lane USB3+DP),
 *                    3 = Pin E (4-lane DP).
 *   elden-dp-orient: 0 = read TLMM GPIO 61, 1 = force normal, 2 = force flipped.
 */
#ifndef ELDEN_DP_PROBE_H
#define ELDEN_DP_PROBE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EldenDpProbeSummary {
    uint32_t mode;
    uint32_t dp_hw_version;
    uint32_t hpd_state;
    uint8_t  orientation_flipped;
    uint8_t  pin_assignment;
    uint8_t  dpcd_rev;
    uint8_t  trained_lanes;
    uint32_t trained_rate_khz;
    uint16_t edid_width;
    uint16_t edid_height;
    uint16_t edid_refresh_hz;
    uint8_t  edid_blocks;
    uint8_t  edid_bpc;
    int32_t  survey_rc;
    int32_t  phy_rc;
    int32_t  aux_rc;
    int32_t  edid_rc;
    int32_t  train_rc;
} EldenDpProbeSummary;

/* Safe non-blocking Phase 1 entry point (100% inert unless elden-dp >= 1). */
void elden_dp_probe(void);

/* Snapshot latest Phase 1 probe summary (returns 0 on success, -19 if not run). */
int elden_dp_probe_summary(EldenDpProbeSummary *out);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_DP_PROBE_H */

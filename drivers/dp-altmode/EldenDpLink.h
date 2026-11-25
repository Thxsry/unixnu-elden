/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P DP 1.4 Link Training State Machine & Pure-Integer Mainlink MSA/TU/MVID Calculator.
 * Pure freestanding C11; zero floating-point; zero mutable global state. */
#ifndef ELDEN_DP_LINK_H
#define ELDEN_DP_LINK_H

#include "EldenDpAux.h"
#include "EldenDpPhy.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_DP_MAX_CR_TRIES_PER_LEVEL 5u
#define ELDEN_DP_MAX_EQ_TRIES           5u

typedef struct EldenDpCaps {
    uint8_t  dpcd_rev;             /* 0x11 = DP 1.1, 0x12 = DP 1.2, 0x14 = DP 1.4 */
    uint8_t  max_link_rate_code;   /* 0x06, 0x0a, 0x14, 0x1e */
    uint32_t max_link_rate_khz;    /* 162000, 270000, 540000, 810000 */
    uint8_t  max_lanes;            /* 1, 2, or 4 */
    uint8_t  enhanced_framing;
    uint8_t  tps3_supported;
    uint8_t  tps4_supported;
    uint8_t  max_downspread;
    uint8_t  no_aux_handshake;
    uint8_t  assr_supported;
    uint32_t cr_delay_us;          /* Clock Recovery wait interval (us) */
    uint32_t eq_delay_us;          /* Channel Equalization wait interval (us) */
} EldenDpCaps;

typedef struct EldenDpLinkTrainResult {
    uint32_t link_rate_khz;
    uint8_t  lane_count;
    uint8_t  v_swing[4];
    uint8_t  pre_emph[4];
    uint8_t  tps_eq_pattern;       /* 2, 3, or 4 */
    uint8_t  enhanced_framing;
    uint8_t  assr_enabled;
    uint8_t  fallback_steps;
    uint8_t  cr_attempts;
    uint8_t  eq_attempts;
    uint8_t  link_status[6];       /* Final DPCD 0x0202..0x0207 */
    EldenDpPhyClockInfo phy_clk;
} EldenDpLinkTrainResult;

typedef struct EldenDpMsaTuConfig {
    /* MVID / NVID (pure integer rational approximation matching msm_dp_ctrl_config_msa) */
    uint32_t mvid;
    uint32_t nvid;
    uint32_t pixel_m;
    uint32_t pixel_n;
    uint32_t dispcc_input_rate_khz;
    /* Transfer Unit & valid boundary (pure integer Q32.32 fixed-point matching dp_ctrl.c) */
    uint32_t tu_size;                  /* [32..64] */
    uint32_t tu_size_minus1;
    uint32_t valid_boundary_link;
    uint32_t valid_lower_boundary_link;
    uint32_t upper_boundary_count;
    uint32_t lower_boundary_count;
    uint32_t delay_start_link;
    uint8_t  boundary_moderation_en;
    /* Pre-packed MDSS DP_LINK registers */
    uint32_t reg_dp_tu;
    uint32_t reg_dp_valid_boundary;
    uint32_t reg_dp_valid_boundary_2;
    uint32_t reg_total_hor_ver;
    uint32_t reg_start_hor_ver_from_sync;
    uint32_t reg_hsync_vsync_width_pol;
    uint32_t reg_active_hor_ver;
    uint32_t reg_misc1_misc0;
    uint32_t reg_configuration_ctrl;
} EldenDpMsaTuConfig;

/* Convert between DPCD bandwidth code (0x06/0x0a/0x14/0x1e) and symbol rate kHz. */
uint32_t elden_dp_bw_code_to_rate_khz(uint8_t bw_code);
uint8_t  elden_dp_rate_khz_to_bw_code(uint32_t rate_khz);

/* Parse 16-byte DPCD receiver capability block (0x0000..0x000f). */
int elden_dp_parse_dpcd_caps(const uint8_t dpcd[16], EldenDpCaps *out);

/* Read and parse DPCD 0x0000..0x000f over AUX. */
int elden_dp_read_caps(EldenDpHw *hw, EldenDpCaps *out);

/* Pure 64-bit integer bandwidth check: does (mode, bpc) fit in (rate_khz, lanes) under 8b/10b? */
bool elden_dp_mode_fits_link(const EldenDpVideoMode *mode,
                             uint8_t bpc,
                             uint32_t rate_khz,
                             uint8_t lanes);

/* Full DP 1.4 Link Training:
 *   TPS1 Clock Recovery (up to 5 tries per swing level) ->
 *   TPS2/TPS3/TPS4 Channel Equalization (up to 5 tries) ->
 *   Automatic fallback: HBR3->HBR2->HBR->RBR, then 4->2->1 lanes. */
int elden_dp_link_train(EldenDpHw *hw,
                        const EldenDpCaps *caps,
                        uint32_t desired_rate_khz,
                        uint8_t desired_lanes,
                        enum EldenDpOrientation orient,
                        EldenDpLinkTrainResult *out);

/* Pure-integer (ZERO FP) Mainlink Stream Attributes (MSA), TU size, valid boundary,
 * and MVID/NVID calculation for arbitrary video modes (1080p60, 1440p60/120, 4K60, etc.). */
int elden_dp_calc_msa_tu(const EldenDpVideoMode *mode,
                         uint32_t link_rate_khz,
                         uint8_t lanes,
                         uint8_t bpc,
                         bool enhanced_framing,
                         bool assr_enabled,
                         EldenDpMsaTuConfig *out);

/* Program calculated MSA/TU/MVID/NVID registers into MDSS DP_LINK window. */
int elden_dp_program_msa_tu(const EldenDpHw *hw, const EldenDpMsaTuConfig *msa);

/* Cleanly disable DP mainlink (PUSH_IDLE + clear ENABLE). */
void elden_dp_mainlink_disable(const EldenDpHw *hw);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_DP_LINK_H */

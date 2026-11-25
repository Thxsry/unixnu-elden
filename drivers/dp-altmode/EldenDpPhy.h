/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P QMP v8 USB3+DP Combo PHY DisplayPort bring-up & voltage-swing/pre-emphasis driver.
 * Pure freestanding C11; zero floating-point; zero mutable global state. */
#ifndef ELDEN_DP_PHY_H
#define ELDEN_DP_PHY_H

#include "EldenDpRegs.h"

#ifdef __cplusplus
extern "C" {
#endif

enum EldenDpOrientation {
    EldenDpOrientNormal  = 0,
    EldenDpOrientFlipped = 1
};

/* USB-C DisplayPort Alt-Mode Pin Assignments (VESA DP Alt Mode on USB Type-C). */
enum EldenDpPinAssignment {
    EldenDpPinAssignNone = 0,
    EldenDpPinAssignC    = 1, /* 4-lane DP only (QMPPHY_MODE_DP_ONLY) */
    EldenDpPinAssignD    = 2, /* 2-lane DP + USB 3.x (QMPPHY_MODE_USB3DP) */
    EldenDpPinAssignE    = 3  /* 4-lane DP only, DP receptacle adapter (QMPPHY_MODE_DP_ONLY) */
};

typedef struct EldenDpPhyClockInfo {
    uint32_t link_rate_khz;     /* 162000, 270000, 540000, 810000 */
    uint32_t vco_div_reg;       /* 0x1 (RBR/HBR), 0x2 (HBR2), 0x0 (HBR3) */
    uint32_t vco_div_factor;    /* 2, 2, 4, 6 */
    uint32_t pixel_vco_clk_khz; /* DP_VCO_DIV_CLK kHz: 810000 (RBR) or 1350000 (HBR/HBR2/HBR3) */
} EldenDpPhyClockInfo;

typedef struct EldenDpPhySurvey {
    uint32_t mdss_hw_version;
    uint32_t mdss_hw_intr_status;
    uint32_t dp_hw_version;
    uint32_t dp_hpd_status;
    uint32_t dp_aux_ctrl;
    uint32_t dp_mainlink_ctrl;
    uint32_t phy_rev_id;        /* packed rev3:rev2:rev1:rev0 */
    uint32_t com_phy_mode;
    uint32_t com_typec_ctrl;
    uint32_t dp_phy_pd_ctl;
    uint32_t dp_phy_mode;
    uint32_t dp_phy_vco_div;
    uint32_t dp_phy_status;
    uint32_t serdes_cmn_status;
    uint32_t serdes_c_ready;
    uint32_t dispcc_mdss_gdscr;
    uint32_t dispcc_ahb_cbcr;
    uint32_t dispcc_aux_cbcr;
    uint32_t dispcc_link_cbcr;
    uint32_t dispcc_pixel0_cbcr;
    uint32_t tlmm_orient_cfg;
    uint32_t tlmm_orient_io;
    enum EldenDpOrientation detected_orient;
} EldenDpPhySurvey;

/* Returns max DP lanes allowed by USB-C Pin Assignment (4 for C/E, 2 for D, 0 for None). */
uint8_t elden_dp_phy_pin_max_lanes(enum EldenDpPinAssignment pin_assign);

/* Returns true if USB3 lanes remain active alongside DP (Pin Assignment D). */
bool elden_dp_phy_pin_is_combo(enum EldenDpPinAssignment pin_assign);

/* Pure lookup of SM8750P TX voltage-swing & pre-emphasis cursor values (without MUX_EN bit).
 * Returns ELDEN_DP_OK on valid (v_level, p_level) or ELDEN_DP_ERR_INVAL for 0xff entries. */
int elden_dp_phy_lookup_swing_pre(uint32_t rate_khz,
                                  uint8_t v_level,
                                  uint8_t p_level,
                                  uint8_t *out_swing,
                                  uint8_t *out_pre_emph);

/* Pure lookup of QMP v6/v8 DP PHY VCO divider and pixel VCO clock for a given DP link rate. */
int elden_dp_phy_clock_info(uint32_t rate_khz, EldenDpPhyClockInfo *out);

/* Strictly read-only survey of MDSS top, MDSS DP0, QMP PHY, DISP_CC, and TLMM GPIO 61. */
int elden_dp_phy_read_survey(const EldenDpHw *hw, EldenDpPhySurvey *out);

/* Step 1: Initialize QMP Combo PHY COM block (orientation + Pin Assignment C/D/E) and DP AUX PHY. */
int elden_dp_phy_com_init(const EldenDpHw *hw,
                          enum EldenDpOrientation orient,
                          enum EldenDpPinAssignment pin_assign);

/* Step 2: Configure DP SERDES PLL for RBR/HBR/HBR2/HBR3, TXA/TXB lanes (1/2/4 + orientation),
 * VCO divider, and poll SERDES + DP PHY ready with bounded timeouts. */
int elden_dp_phy_configure_rate(const EldenDpHw *hw,
                                uint32_t rate_khz,
                                uint8_t lanes,
                                enum EldenDpOrientation orient,
                                EldenDpPhyClockInfo *out_clk);

/* Step 3: Program SM8750P voltage-swing and pre-emphasis levels onto DP_TXA and DP_TXB. */
int elden_dp_phy_set_swing_pre(const EldenDpHw *hw,
                               uint32_t rate_khz,
                               uint8_t v_level,
                               uint8_t p_level);

/* Step 4: Cleanly power down DP PHY (preserving USB3 lanes when combo_preserve_usb3 is true). */
int elden_dp_phy_power_off(const EldenDpHw *hw, bool combo_preserve_usb3);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_DP_PHY_H */

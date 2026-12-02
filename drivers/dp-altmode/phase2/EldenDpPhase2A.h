/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) DisplayPort Alt-Mode Phase 2A:
 *   1. RPMh power rail sequencer: ldog3 (vdda-phy 1.2 V), ldod2 (vdda-pll 0.88 V),
 *      and mmcx.lvl ARC OPP corner (LOW_SVS / SVS_L1 / NOM) via QcomRpmh TCS protocol
 *   2. DISP_CC DPTX0_* + GCC USB3/DP PHY + TCSRCC clkref clock sequencer
 *      (pure-integer 16-bit M/N/D RCG2 calculator; zero FP/SIMD)
 *   3. FSA4480 @ 0x43 SBU/AUX polarity + DP_P0 Test Pattern Generator (TPG) self-test path
 *
 * Pure freestanding C11 (-mgeneral-regs-only):
 *   - Zero heap allocations
 *   - Zero static mutable globals (__DATA_rw == 0 B)
 *   - Strictly bounded polls on every hardware loop
 */
#ifndef ELDEN_DP_PHASE2A_H
#define ELDEN_DP_PHASE2A_H

#include "EldenDpLink.h"
#include "EldenFsa4480.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- SM8750 RPMh Power Rail Constants ---------------- */
#define ELDEN_DP_RPMH_OWNER_TAG         0x44503050u /* 'DP0P' for sm8750_rpmh_drv2_owner */
#define ELDEN_DP_RPMH_CMD_DB_MAGIC      0x0c0330dbu
#define ELDEN_DP_RPMH_RSC_DRV2_PA       0x16520000ULL /* SM8750 APPS RSC DRV2 (verified EldenIrisRegs.h) */
#define ELDEN_DP_RPMH_RSC_DRV2_BYTES    0x00010000u
#define ELDEN_DP_RPMH_CMD_DB_PA         0x81c60000ULL /* SM8750 RPMh cmd-db physical base */
#define ELDEN_DP_RPMH_CMD_DB_BYTES      0x00020000u
#define ELDEN_DP_MMCX_CLIENT_BIT        0x08u       /* Shared elden_mmcx_set_vote client bit (Disp=1,Iris=2,Cam=4,DP=8) */

/* VRM sub-register offsets from cmd-db resource base address */
#define ELDEN_DP_VRM_OFF_VOLTAGE_MV     0x00u
#define ELDEN_DP_VRM_OFF_ENABLE         0x04u
#define ELDEN_DP_VRM_OFF_MODE           0x08u
#define ELDEN_DP_VRM_MODE_LPM           4u
#define ELDEN_DP_VRM_MODE_HPM           7u

/* TB322FC QMP USB3/DP PHY analog supplies (sm8750-lenovo-elden.dts) */
#define ELDEN_DP_LDOG3_NAME             "ldog3"    /* vdda-phy: 1.2 V */
#define ELDEN_DP_LDOG3_MV               1200u
#define ELDEN_DP_LDOD2_NAME             "ldod2"    /* vdda-pll: 0.88 V */
#define ELDEN_DP_LDOD2_MV               880u
#define ELDEN_DP_MMCX_NAME              "mmcx.lvl" /* MDSS/DP0 OPP rail */

/* RPMh ARC corners for MDSS DP0 link rates */
#define ELDEN_DP_MMCX_LVL_OFF           0u
#define ELDEN_DP_MMCX_LVL_LOW_SVS       64u        /* RBR 162 / HBR 270 MHz */
#define ELDEN_DP_MMCX_LVL_SVS_L1        192u       /* HBR2 540 MHz */
#define ELDEN_DP_MMCX_LVL_NOM           256u       /* HBR3 810 MHz */

/* ---------------- DISP_CC / GCC RCG2 & TPG Constants ---------------- */
#define ELDEN_RCG_OFF_CMD               0x00u
#define ELDEN_RCG_OFF_CFG               0x04u
#define ELDEN_RCG_OFF_M                 0x08u
#define ELDEN_RCG_OFF_N                 0x0cu
#define ELDEN_RCG_OFF_D                 0x10u

#define ELDEN_RCG_CMD_UPDATE            (1u << 0)
#define ELDEN_RCG_CMD_ROOT_EN           (1u << 1)
#define ELDEN_RCG_CMD_ROOT_OFF          (1u << 31)
#define ELDEN_RCG_CFG_SRC_DIV_MASK      0x1fu
#define ELDEN_RCG_CFG_SRC_SEL_SHIFT     8u
#define ELDEN_RCG_CFG_MODE_SHIFT        12u
#define ELDEN_RCG_CFG_MODE_DUAL_EDGE    2u

/* DISP_CC parent indices (drivers/clk/qcom/dispcc-sm8750.c) */
#define ELDEN_DISPCC_PARENT_BI_TCXO     0u /* AUX, LINK, PIXEL0 fallback */
#define ELDEN_DISPCC_PARENT_DP0_LINK    1u /* disp_cc_mdss_dptx0_link_clk_src parent_map_8 */
#define ELDEN_DISPCC_PARENT_DP0_VCO_DIV 2u /* disp_cc_mdss_dptx0_pixel0_clk_src parent_map_5 */

/* TCSR_USB3_CLKREF_EN bit (0x0f204000 + 0x3008) */
#define ELDEN_TCSR_USB3_CLKREF_BIT      (1u << 0)

/* DP_P0 Test Pattern Generator (0x0af56000 + 0x60 / 0x64) */
#define DP_P0_TPG_MAIN_ENABLE           (1u << 0)
#define DP_P0_TPG_PATTERN_CHECKERED     (1u << 1)
#define DP_P0_TPG_PATTERN_COLOR_BAR     (1u << 2)
#define DP_P0_TPG_VIDEO_BPC_6           0u
#define DP_P0_TPG_VIDEO_BPC_8           (1u << 0)
#define DP_P0_TPG_VIDEO_BPC_10          (2u << 0)
#define DP_P0_TPG_VIDEO_RGB             (0u << 2)
#define DP_P0_TPG_VIDEO_RECT_64X64      (1u << 4)

/* ---------------- Data Structures ---------------- */

/* Optional external MMIO windows beyond Phase 1 EldenDpHw (GCC + TCSRCC + RPMh RSC DRV2). */
enum EldenDpP2AWin {
    EldenDpP2AWinGcc = 0,
    EldenDpP2AWinTcsrcc,
    EldenDpP2AWinRscDrv2,
    EldenDpP2AWinCount,
};

typedef struct EldenDpP2AOps {
    void *ctx;
    uint32_t (*read32)(void *ctx, enum EldenDpP2AWin win, uint32_t off);
    void     (*write32)(void *ctx, enum EldenDpP2AWin win, uint32_t off, uint32_t val);
    void     (*delay_us)(void *ctx, unsigned us);
    void     (*barrier)(void *ctx);
    /* Shared sm8750_rpmh_drv2_owner serializer (tag ELDEN_DP_RPMH_OWNER_TAG). */
    int      (*rpmh_lock)(void *ctx, bool acquire);
    /* Optional shared MMCX ARC max-vote arbiter (EldenIris24B156 elden_mmcx_set_vote).
     * Return 0 when arbiter applied vote (skips direct TCS mmcx_addr write),
     * -11 (-EAGAIN) if arbiter unavailable (falls back to direct TCS mmcx_addr). */
    int      (*mmcx_vote)(void *ctx, uint32_t vlvl);
} EldenDpP2AOps;

typedef struct EldenDpRpmhAddrs {
    uint32_t ldog3_addr;
    uint32_t ldod2_addr;
    uint32_t mmcx_addr;
    uint16_t mmcx_levels[16];
    uint32_t mmcx_level_count;
    uint32_t rsc_drv_id; /* RSC DRV_ID register for layout (v2 vs v3) */
    uint32_t tcs_index;  /* Active TCS index (e.g. ELDEN_POWER_ADSP_PROXY_TCS = 2) */
} EldenDpRpmhAddrs;

typedef struct EldenDpRpmhCmdPair {
    uint32_t addr;
    uint32_t value;
} EldenDpRpmhCmdPair;

typedef struct EldenDpPixelRcgConfig {
    uint32_t parent_clk_khz;
    uint32_t target_clk_khz;
    uint32_t achieved_clk_khz;
    uint16_t m_val;
    uint16_t n_val;
    uint16_t reg_m;
    uint16_t reg_n;
    uint16_t reg_d;
    uint32_t reg_cfg;
    bool     uses_mnd;
} EldenDpPixelRcgConfig;

typedef struct EldenDpPhase2AState {
    EldenDpP2AOps   ops;
    EldenDpRpmhAddrs rpmh;
    bool            has_rpmh;
    bool            rails_on;
    bool            mmcx_via_arbiter;
    bool            aux_clocks_on;
    bool            link_clocks_on;
    bool            pixel_clock_on;
    bool            tpg_active;
    uint32_t        active_mmcx_vlvl;
    uint32_t        active_link_rate_khz;
    EldenDpPixelRcgConfig active_pixel_rcg;
} EldenDpPhase2AState;

typedef struct EldenDpPhase2AResult {
    int  rpmh_rc;
    int  fsa_rc;
    int  aux_clk_rc;
    int  phy_rc;
    int  aux_rc;
    int  edid_rc;
    int  train_rc;
    int  link_clk_rc;
    int  pixel_clk_rc;
    int  msa_rc;
    int  tpg_rc;
    bool mainlink_ready;
    EldenDpCaps            caps;
    EldenDpEdidInfo        edid;
    EldenDpLinkTrainResult train;
    EldenDpMsaTuConfig     msa;
} EldenDpPhase2AResult;

/* ---------------- Public API ---------------- */

/* Initialize Phase 2A state in memory (zero MMIO). */
int elden_dp_phase2a_init(EldenDpPhase2AState *st, const EldenDpP2AOps *ops,
                          const EldenDpRpmhAddrs *rpmh_addrs);

/* Parse SM8750 cmd-db blob to resolve ldog3, ldod2, and mmcx.lvl addresses & level table. */
int elden_dp_rpmh_resolve_cmd_db(const uint8_t *cmd_db, size_t cmd_db_bytes,
                                 uint32_t rsc_drv_id, uint32_t tcs_index,
                                 EldenDpRpmhAddrs *out);

/* Return required SM8750 MMCX OPP corner for a given DP link rate (kHz). */
uint32_t elden_dp_mmcx_corner_for_rate(uint32_t link_rate_khz);

/* Build active-only RPMh VRM + ARC address/value command pairs (max 8 pairs). */
unsigned elden_dp_rpmh_build_votes(const EldenDpRpmhAddrs *addrs, bool enable,
                                   uint32_t mmcx_vlvl,
                                   EldenDpRpmhCmdPair *out_pairs, unsigned capacity);

/* Execute RPMh power-on (ldog3 1.2V + ldod2 0.88V + mmcx.lvl) or power-off via RSC DRV2 TCS. */
int elden_dp_rpmh_set_power(EldenDpPhase2AState *st, bool enable, uint32_t link_rate_khz);

/* Compute pure-integer 16-bit M/N/D & CFG_RCGR for DISP_CC DPTX0_PIXEL0_CMD_RCGR.
 * When `widebus` is true (SM8750 DPU 12.0 2-pixels/clock), target clock is `pixel_clock_khz / 2`. */
int elden_dp_calc_pixel0_rcg(uint32_t pixel_clock_khz,
                             uint32_t link_rate_khz,
                             bool widebus,
                             EldenDpPixelRcgConfig *out);

/* DISP_CC + GCC + TCSRCC clock sequencer (strictly bounded polls). */
int elden_dp_clocks_aux_enable(EldenDpPhase2AState *st, const EldenDpHw *dp_hw);
int elden_dp_clocks_link_enable(EldenDpPhase2AState *st, const EldenDpHw *dp_hw,
                                uint32_t link_rate_khz);
int elden_dp_clocks_pixel0_enable(EldenDpPhase2AState *st, const EldenDpHw *dp_hw,
                                  const EldenDpPixelRcgConfig *rcg);
void elden_dp_clocks_disable_all(EldenDpPhase2AState *st, const EldenDpHw *dp_hw);

/* DP_P0 Test Pattern Generator (TPG) enable & disable (checkered or color-bar). */
int elden_dp_tpg_enable(EldenDpPhase2AState *st, const EldenDpHw *dp_hw,
                        uint8_t bpc, bool color_bars, bool widebus);
void elden_dp_tpg_disable(EldenDpPhase2AState *st, const EldenDpHw *dp_hw);

/* Full Phase 2A self-test sequence:
 *   RPMh rails -> AUX clocks -> FSA4480 @ 0x43 SBU polarity -> QMP PHY COM + AUX ->
 *   DPCD + EDID -> Link Train -> DISP_CC Link + Pixel0 clocks -> MSA/TU -> DP_P0 TPG ->
 *   (optional clean reverse teardown when `teardown_after` is true). */
int elden_dp_phase2a_self_test(EldenDpPhase2AState *st,
                               EldenDpHw *dp_hw,
                               EldenFsa4480Dev *fsa_long,
                               enum EldenDpOrientation orient,
                               enum EldenDpPinAssignment pin,
                               bool widebus,
                               bool teardown_after,
                               EldenDpPhase2AResult *out);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_DP_PHASE2A_H */

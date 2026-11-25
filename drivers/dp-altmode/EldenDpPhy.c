/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) QMP v8 USB3+DP Combo PHY DisplayPort driver.
 *
 * Register tables & sequencing verified against:
 *   - Linux drivers/phy/qualcomm/phy-qcom-qmp-combo.c (sm8750_usb3dpphy_cfg,
 *     qmp_v6_dp_serdes_tbl*, qmp_v6_dp_tx_tbl, qmp_dp_v6_* & qmp_dp_v5_* swing tables,
 *     qmp_v4_dp_aux_init, qmp_v4_configure_dp_tx, qmp_v3_configure_dp_clocks,
 *     qmp_v456_configure_dp_phy, qmp_v4_configure_dp_phy)
 *   - TB322FC stock-elden.dts fragment@50 (sde_dp@af54000 / sde_dp_pll@88eb000)
 *
 * Pure freestanding C11; zero floating-point; zero mutable global state.
 */
#include "EldenDpPhy.h"

typedef struct QmpRegInit {
    uint16_t off;
    uint8_t  val;
} QmpRegInit;

/* qmp_v6_dp_serdes_tbl (phy-qcom-qmp-combo.c) */
static const QmpRegInit kDpSerdesInitTbl[] = {
    { QMP_DP_COM_SVS_MODE_CLK_SEL,     0x15u },
    { QMP_DP_COM_SYSCLK_EN_SEL,        0x3bu },
    { QMP_DP_COM_SYS_CLK_CTRL,         0x02u },
    { QMP_DP_COM_CLK_ENABLE1,          0x0cu },
    { QMP_DP_COM_SYSCLK_BUF_ENABLE,    0x06u },
    { QMP_DP_COM_CLK_SELECT,           0x30u },
    { QMP_DP_COM_PLL_IVCO,             0x0fu },
    { QMP_DP_COM_PLL_CCTRL_M0,         0x36u },
    { QMP_DP_COM_PLL_RCTRL_M0,         0x16u },
    { QMP_DP_COM_CP_CTRL_M0,           0x06u },
    { QMP_DP_COM_DIV_FRAC_START1_M0,   0x00u },
    { QMP_DP_COM_CMN_CONFIG_1,         0x12u },
    { QMP_DP_COM_INTEGLOOP_GAIN0_M0,   0x3fu },
    { QMP_DP_COM_INTEGLOOP_GAIN1_M0,   0x00u },
    { QMP_DP_COM_VCO_TUNE_MAP,         0x00u },
    { QMP_DP_COM_BG_TIMER,             0x0au },
    { QMP_DP_COM_PLL_CORE_CLK_DIV_M0,  0x14u },
    { QMP_DP_COM_VCO_TUNE_CTRL,        0x00u },
    { QMP_DP_COM_BIAS_EN_CLKBUFLR_EN,  0x17u },
    { QMP_DP_COM_CORE_CLK_EN,          0x0fu },
};

/* qmp_v6_dp_serdes_tbl_rbr (1.62 Gbps) */
static const QmpRegInit kDpSerdesRbrTbl[] = {
    { QMP_DP_COM_HSCLK_SEL_1,              0x05u },
    { QMP_DP_COM_DEC_START_M0,             0x34u },
    { QMP_DP_COM_DIV_FRAC_START2_M0,       0xc0u },
    { QMP_DP_COM_DIV_FRAC_START3_M0,       0x0bu },
    { QMP_DP_COM_LOCK_CMP1_M0,             0x37u },
    { QMP_DP_COM_LOCK_CMP2_M0,             0x04u },
    { QMP_DP_COM_LOCK_CMP_EN,              0x04u },
    { QMP_DP_COM_BIN_VCOCAL_CMP_CODE1_M0,  0x71u },
    { QMP_DP_COM_BIN_VCOCAL_CMP_CODE2_M0,  0x0cu },
};

/* qmp_v6_dp_serdes_tbl_hbr (2.70 Gbps) */
static const QmpRegInit kDpSerdesHbrTbl[] = {
    { QMP_DP_COM_HSCLK_SEL_1,              0x03u },
    { QMP_DP_COM_DEC_START_M0,             0x34u },
    { QMP_DP_COM_DIV_FRAC_START2_M0,       0xc0u },
    { QMP_DP_COM_DIV_FRAC_START3_M0,       0x0bu },
    { QMP_DP_COM_LOCK_CMP1_M0,             0x07u },
    { QMP_DP_COM_LOCK_CMP2_M0,             0x07u },
    { QMP_DP_COM_LOCK_CMP_EN,              0x08u },
    { QMP_DP_COM_BIN_VCOCAL_CMP_CODE1_M0,  0x71u },
    { QMP_DP_COM_BIN_VCOCAL_CMP_CODE2_M0,  0x0cu },
};

/* qmp_v6_dp_serdes_tbl_hbr2 (5.40 Gbps) */
static const QmpRegInit kDpSerdesHbr2Tbl[] = {
    { QMP_DP_COM_HSCLK_SEL_1,              0x01u },
    { QMP_DP_COM_DEC_START_M0,             0x46u },
    { QMP_DP_COM_DIV_FRAC_START2_M0,       0x00u },
    { QMP_DP_COM_DIV_FRAC_START3_M0,       0x05u },
    { QMP_DP_COM_LOCK_CMP1_M0,             0x0fu },
    { QMP_DP_COM_LOCK_CMP2_M0,             0x0eu },
    { QMP_DP_COM_LOCK_CMP_EN,              0x08u },
    { QMP_DP_COM_BIN_VCOCAL_CMP_CODE1_M0,  0x97u },
    { QMP_DP_COM_BIN_VCOCAL_CMP_CODE2_M0,  0x10u },
};

/* qmp_v6_dp_serdes_tbl_hbr3 (8.10 Gbps) */
static const QmpRegInit kDpSerdesHbr3Tbl[] = {
    { QMP_DP_COM_HSCLK_SEL_1,              0x00u },
    { QMP_DP_COM_DEC_START_M0,             0x34u },
    { QMP_DP_COM_DIV_FRAC_START2_M0,       0xc0u },
    { QMP_DP_COM_DIV_FRAC_START3_M0,       0x0bu },
    { QMP_DP_COM_LOCK_CMP1_M0,             0x17u },
    { QMP_DP_COM_LOCK_CMP2_M0,             0x15u },
    { QMP_DP_COM_LOCK_CMP_EN,              0x08u },
    { QMP_DP_COM_BIN_VCOCAL_CMP_CODE1_M0,  0x71u },
    { QMP_DP_COM_BIN_VCOCAL_CMP_CODE2_M0,  0x0cu },
};

/* qmp_v6_dp_tx_tbl (written to both DP_TXA +0x3400 and DP_TXB +0x3800) */
static const QmpRegInit kDpTxInitTbl[] = {
    { QMP_DP_TX_VMODE_CTRL1,               0x40u },
    { QMP_DP_TX_PRE_STALL_LDO_BOOST_EN,    0x30u },
    { QMP_DP_TX_INTERFACE_SELECT,          0x3bu },
    { QMP_DP_TX_CLKBUF_ENABLE,             0x0fu },
    { QMP_DP_TX_RESET_TSYNC_EN,            0x03u },
    { QMP_DP_TX_TRAN_DRVR_EMP_EN,          0x0fu },
    { QMP_DP_TX_PARRATE_REC_DET_IDLE_EN,   0x00u },
    { QMP_DP_TX_INTERFACE_MODE,            0x00u },
    { QMP_DP_TX_RES_CODE_LANE_OFFSET_TX,   0x0cu },
    { QMP_DP_TX_RES_CODE_LANE_OFFSET_RX,   0x0cu },
    { QMP_DP_TX_BAND,                      0x04u },
};

/* qmp_v4_dp_aux_init AUX_CFG0..9 (identical to stock-elden.dts fragment@50) */
static const uint8_t kDpAuxCfgVals[10] = {
    0x00u, 0x13u, 0xa4u, 0x00u, 0x0au,
    0x26u, 0x0au, 0x03u, 0xb7u, 0x03u,
};

/* SM8750P TX voltage swing & pre-emphasis tables (verified identical to stock-elden.dts
 * fragment@50 qcom,hbr-rbr-* / qcom,hbr2-3-* and phy-qcom-qmp-combo.c qmp_dp_v6/v5_*). */
static const uint8_t kSwingHbrRbr[4][4] = {
    { 0x27u, 0x2fu, 0x36u, 0x3fu },
    { 0x31u, 0x3eu, 0x3fu, 0xffu },
    { 0x36u, 0x3fu, 0xffu, 0xffu },
    { 0x3fu, 0xffu, 0xffu, 0xffu },
};

static const uint8_t kPreEmphHbrRbr[4][4] = {
    { 0x20u, 0x2du, 0x34u, 0x3au },
    { 0x20u, 0x2eu, 0x35u, 0xffu },
    { 0x20u, 0x2eu, 0xffu, 0xffu },
    { 0x22u, 0xffu, 0xffu, 0xffu },
};

static const uint8_t kSwingHbr3Hbr2[4][4] = {
    { 0x22u, 0x32u, 0x36u, 0x3au },
    { 0x29u, 0x39u, 0x3fu, 0xffu },
    { 0x30u, 0x3fu, 0xffu, 0xffu },
    { 0x3fu, 0xffu, 0xffu, 0xffu },
};

static const uint8_t kPreEmphHbr3Hbr2[4][4] = {
    { 0x20u, 0x2cu, 0x35u, 0x3bu },
    { 0x22u, 0x2eu, 0x36u, 0xffu },
    { 0x22u, 0x31u, 0xffu, 0xffu },
    { 0x24u, 0xffu, 0xffu, 0xffu },
};

static void qmp_write_tbl(const EldenDpHw *hw, uint32_t sub_base,
                          const QmpRegInit *tbl, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        elden_dp_write32(hw, EldenDpWinQmpPhy, sub_base + tbl[i].off, tbl[i].val);
    }
}

static void qmp_setbits(const EldenDpHw *hw, uint32_t off, uint32_t mask)
{
    uint32_t v = elden_dp_read32(hw, EldenDpWinQmpPhy, off);
    elden_dp_write32(hw, EldenDpWinQmpPhy, off, v | mask);
}

static void qmp_clrbits(const EldenDpHw *hw, uint32_t off, uint32_t mask)
{
    uint32_t v = elden_dp_read32(hw, EldenDpWinQmpPhy, off);
    elden_dp_write32(hw, EldenDpWinQmpPhy, off, v & ~mask);
}

static int qmp_poll_set(const EldenDpHw *hw, uint32_t off, uint32_t mask,
                        unsigned step_us, unsigned max_iters)
{
    for (unsigned i = 0; i < max_iters; ++i) {
        if ((elden_dp_read32(hw, EldenDpWinQmpPhy, off) & mask) == mask) {
            return ELDEN_DP_OK;
        }
        elden_dp_delay_us(hw, step_us);
    }
    return ELDEN_DP_ERR_TIMEOUT;
}

uint8_t elden_dp_phy_pin_max_lanes(enum EldenDpPinAssignment pin_assign)
{
    switch (pin_assign) {
    case EldenDpPinAssignC:
    case EldenDpPinAssignE:
        return 4u;
    case EldenDpPinAssignD:
        return 2u;
    default:
        return 0u;
    }
}

bool elden_dp_phy_pin_is_combo(enum EldenDpPinAssignment pin_assign)
{
    return pin_assign == EldenDpPinAssignD;
}

int elden_dp_phy_lookup_swing_pre(uint32_t rate_khz,
                                  uint8_t v_level,
                                  uint8_t p_level,
                                  uint8_t *out_swing,
                                  uint8_t *out_pre_emph)
{
    if (v_level > 3u || p_level > 3u || !out_swing || !out_pre_emph) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (rate_khz != ELDEN_DP_RATE_RBR_KHZ &&
        rate_khz != ELDEN_DP_RATE_HBR_KHZ &&
        rate_khz != ELDEN_DP_RATE_HBR2_KHZ &&
        rate_khz != ELDEN_DP_RATE_HBR3_KHZ) {
        return ELDEN_DP_ERR_INVAL;
    }

    uint8_t sw;
    uint8_t pe;
    if (rate_khz <= ELDEN_DP_RATE_HBR_KHZ) {
        sw = kSwingHbrRbr[v_level][p_level];
        pe = kPreEmphHbrRbr[v_level][p_level];
    } else {
        sw = kSwingHbr3Hbr2[v_level][p_level];
        pe = kPreEmphHbr3Hbr2[v_level][p_level];
    }

    if (sw == 0xffu || pe == 0xffu) {
        return ELDEN_DP_ERR_INVAL;
    }
    *out_swing = sw;
    *out_pre_emph = pe;
    return ELDEN_DP_OK;
}

int elden_dp_phy_clock_info(uint32_t rate_khz, EldenDpPhyClockInfo *out)
{
    if (!out) return ELDEN_DP_ERR_INVAL;

    switch (rate_khz) {
    case ELDEN_DP_RATE_RBR_KHZ:
        out->link_rate_khz     = ELDEN_DP_RATE_RBR_KHZ;
        out->vco_div_reg       = 0x1u;
        out->vco_div_factor    = 2u;
        out->pixel_vco_clk_khz = 810000u;  /* 1.62 GHz / 2 */
        return ELDEN_DP_OK;
    case ELDEN_DP_RATE_HBR_KHZ:
        out->link_rate_khz     = ELDEN_DP_RATE_HBR_KHZ;
        out->vco_div_reg       = 0x1u;
        out->vco_div_factor    = 2u;
        out->pixel_vco_clk_khz = 1350000u; /* 2.70 GHz / 2 */
        return ELDEN_DP_OK;
    case ELDEN_DP_RATE_HBR2_KHZ:
        out->link_rate_khz     = ELDEN_DP_RATE_HBR2_KHZ;
        out->vco_div_reg       = 0x2u;
        out->vco_div_factor    = 4u;
        out->pixel_vco_clk_khz = 1350000u; /* 5.40 GHz / 4 */
        return ELDEN_DP_OK;
    case ELDEN_DP_RATE_HBR3_KHZ:
        out->link_rate_khz     = ELDEN_DP_RATE_HBR3_KHZ;
        out->vco_div_reg       = 0x0u;
        out->vco_div_factor    = 6u;
        out->pixel_vco_clk_khz = 1350000u; /* 8.10 GHz / 6 */
        return ELDEN_DP_OK;
    default:
        return ELDEN_DP_ERR_INVAL;
    }
}

int elden_dp_phy_read_survey(const EldenDpHw *hw, EldenDpPhySurvey *out)
{
    if (!hw || !hw->ops || !hw->ops->read32 || !out) {
        return ELDEN_DP_ERR_INVAL;
    }

    out->mdss_hw_version     = elden_dp_read32(hw, EldenDpWinMdssTop, ELDEN_MDSS_HW_VERSION);
    out->mdss_hw_intr_status = elden_dp_read32(hw, EldenDpWinMdssTop, ELDEN_MDSS_HW_INTR_STATUS);
    out->dp_hw_version       = elden_dp_read32(hw, EldenDpWinDpAhb, DP_AHB_HW_VERSION);
    out->dp_hpd_status       = elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_HPD_INT_STATUS);
    out->dp_aux_ctrl         = elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_CTRL);
    out->dp_mainlink_ctrl    = elden_dp_read32(hw, EldenDpWinDpLink, DP_LINK_MAINLINK_CTRL);

    uint32_t r0 = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_REVISION_ID0) & 0xffu;
    uint32_t r1 = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_REVISION_ID1) & 0xffu;
    uint32_t r2 = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_REVISION_ID2) & 0xffu;
    uint32_t r3 = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_REVISION_ID3) & 0xffu;
    out->phy_rev_id          = (r3 << 24) | (r2 << 16) | (r1 << 8) | r0;

    out->com_phy_mode        = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_COM + QMP_DP_COM_PHY_MODE_CTRL);
    out->com_typec_ctrl      = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_COM + QMP_DP_COM_TYPEC_CTRL);
    out->dp_phy_pd_ctl       = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_PD_CTL);
    out->dp_phy_mode         = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_MODE);
    out->dp_phy_vco_div      = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_VCO_DIV);
    out->dp_phy_status       = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_STATUS);
    out->serdes_cmn_status   = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_V8_CMN_STATUS);
    out->serdes_c_ready      = elden_dp_read32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_V8_C_READY_STATUS);

    out->dispcc_mdss_gdscr   = elden_dp_read32(hw, EldenDpWinDispcc, ELDEN_DISPCC_MDSS_GDSCR);
    out->dispcc_ahb_cbcr     = elden_dp_read32(hw, EldenDpWinDispcc, ELDEN_DISPCC_MDSS_AHB_CBCR);
    out->dispcc_aux_cbcr     = elden_dp_read32(hw, EldenDpWinDispcc, ELDEN_DISPCC_DPTX0_AUX_CBCR);
    out->dispcc_link_cbcr    = elden_dp_read32(hw, EldenDpWinDispcc, ELDEN_DISPCC_DPTX0_LINK_CBCR);
    out->dispcc_pixel0_cbcr  = elden_dp_read32(hw, EldenDpWinDispcc, ELDEN_DISPCC_DPTX0_PIXEL0_CBCR);

    out->tlmm_orient_cfg     = elden_dp_read32(hw, EldenDpWinTlmmOrient, ELDEN_TLMM_GPIO_CFG_OFF);
    out->tlmm_orient_io      = elden_dp_read32(hw, EldenDpWinTlmmOrient, ELDEN_TLMM_GPIO_IN_OUT_OFF);
    out->detected_orient     = (out->tlmm_orient_io & 1u) ? EldenDpOrientFlipped : EldenDpOrientNormal;

    return ELDEN_DP_OK;
}

int elden_dp_phy_com_init(const EldenDpHw *hw,
                          enum EldenDpOrientation orient,
                          enum EldenDpPinAssignment pin_assign)
{
    if (!hw || !hw->ops || !hw->ops->read32 || !hw->ops->write32) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (elden_dp_phy_pin_max_lanes(pin_assign) == 0u) {
        return ELDEN_DP_ERR_INVAL;
    }

    const bool combo = elden_dp_phy_pin_is_combo(pin_assign);

    /* 1. Power up COM block and assert SW reset overrides (qmp_combo_com_init). */
    qmp_setbits(hw, ELDEN_QMP_OFF_COM + QMP_DP_COM_POWER_DOWN_CTRL, QMP_DP_COM_SW_PWRDN);
    qmp_setbits(hw, ELDEN_QMP_OFF_COM + QMP_DP_COM_RESET_OVRD_CTRL,
                QMP_DP_COM_SW_DPPHY_RESET_MUX | QMP_DP_COM_SW_DPPHY_RESET |
                QMP_DP_COM_SW_USB3PHY_RESET_MUX | QMP_DP_COM_SW_USB3PHY_RESET);

    /* 2. Software-controlled Type-C orientation select. */
    uint32_t typec = QMP_DP_COM_SW_PORTSELECT_MUX;
    if (orient == EldenDpOrientFlipped) {
        typec |= QMP_DP_COM_SW_PORTSELECT_VAL;
    }
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_COM + QMP_DP_COM_TYPEC_CTRL, typec);

    /* 3. Mode select (DP-only for Pin C/E; USB3+DP combo for Pin D) & release resets. */
    if (combo) {
        elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_COM + QMP_DP_COM_PHY_MODE_CTRL,
                         QMP_DP_COM_MODE_USB3 | QMP_DP_COM_MODE_DP);
        qmp_clrbits(hw, ELDEN_QMP_OFF_COM + QMP_DP_COM_RESET_OVRD_CTRL,
                    QMP_DP_COM_SW_DPPHY_RESET_MUX | QMP_DP_COM_SW_DPPHY_RESET |
                    QMP_DP_COM_SW_USB3PHY_RESET_MUX | QMP_DP_COM_SW_USB3PHY_RESET);
    } else {
        elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_COM + QMP_DP_COM_PHY_MODE_CTRL,
                         QMP_DP_COM_MODE_DP);
        qmp_clrbits(hw, ELDEN_QMP_OFF_COM + QMP_DP_COM_RESET_OVRD_CTRL,
                    QMP_DP_COM_SW_DPPHY_RESET_MUX | QMP_DP_COM_SW_DPPHY_RESET);
    }

    qmp_clrbits(hw, ELDEN_QMP_OFF_COM + QMP_DP_COM_SWI_CTRL, 0x03u);
    qmp_clrbits(hw, ELDEN_QMP_OFF_COM + QMP_DP_COM_SW_RESET, QMP_DP_COM_SW_RESET_BIT);
    qmp_setbits(hw, ELDEN_QMP_OFF_USB3_PCS + QMP_V8_PCS_POWER_DOWN_CONTROL, QMP_DP_COM_SW_PWRDN);
    elden_dp_barrier(hw);

    /* 4. DP AUX PHY analog initialization (qmp_v4_dp_aux_init). */
    const uint32_t aux_pd = QMP_DP_PHY_PD_PWRDN | QMP_DP_PHY_PD_PSR_PWRDN |
                            QMP_DP_PHY_PD_AUX_PWRDN | QMP_DP_PHY_PD_PLL_PWRDN |
                            QMP_DP_PHY_PD_CLAMP_EN;
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_PD_CTL, aux_pd);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_BIAS_EN_CLKBUFLR_EN, 0x17u);

    for (uint32_t i = 0; i < 10u; ++i) {
        elden_dp_write32(hw, EldenDpWinQmpPhy,
                         ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_AUX_CFG0 + i * 4u,
                         kDpAuxCfgVals[i]);
    }
    elden_dp_write32(hw, EldenDpWinQmpPhy,
                     ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_AUX_INT_MASK,
                     QMP_DP_PHY_AUX_ERR_MASK_ALL);
    elden_dp_barrier(hw);

    return ELDEN_DP_OK;
}

int elden_dp_phy_configure_rate(const EldenDpHw *hw,
                                uint32_t rate_khz,
                                uint8_t lanes,
                                enum EldenDpOrientation orient,
                                EldenDpPhyClockInfo *out_clk)
{
    if (!hw || !hw->ops || !hw->ops->read32 || !hw->ops->write32) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (lanes != 1u && lanes != 2u && lanes != 4u) {
        return ELDEN_DP_ERR_INVAL;
    }

    EldenDpPhyClockInfo clk;
    int rc = elden_dp_phy_clock_info(rate_khz, &clk);
    if (rc != ELDEN_DP_OK) {
        return rc;
    }

    const QmpRegInit *rate_tbl = NULL;
    size_t rate_cnt = 0u;
    switch (rate_khz) {
    case ELDEN_DP_RATE_RBR_KHZ:
        rate_tbl = kDpSerdesRbrTbl;
        rate_cnt = sizeof(kDpSerdesRbrTbl) / sizeof(kDpSerdesRbrTbl[0]);
        break;
    case ELDEN_DP_RATE_HBR_KHZ:
        rate_tbl = kDpSerdesHbrTbl;
        rate_cnt = sizeof(kDpSerdesHbrTbl) / sizeof(kDpSerdesHbrTbl[0]);
        break;
    case ELDEN_DP_RATE_HBR2_KHZ:
        rate_tbl = kDpSerdesHbr2Tbl;
        rate_cnt = sizeof(kDpSerdesHbr2Tbl) / sizeof(kDpSerdesHbr2Tbl[0]);
        break;
    case ELDEN_DP_RATE_HBR3_KHZ:
        rate_tbl = kDpSerdesHbr3Tbl;
        rate_cnt = sizeof(kDpSerdesHbr3Tbl) / sizeof(kDpSerdesHbr3Tbl[0]);
        break;
    default:
        return ELDEN_DP_ERR_INVAL;
    }

    /* 1. Program common DP SERDES & rate-specific PLL dividers (qmp_combo_dp_serdes_init). */
    qmp_write_tbl(hw, ELDEN_QMP_OFF_DP_SERDES, kDpSerdesInitTbl,
                  sizeof(kDpSerdesInitTbl) / sizeof(kDpSerdesInitTbl[0]));
    qmp_write_tbl(hw, ELDEN_QMP_OFF_DP_SERDES, rate_tbl, rate_cnt);

    /* 2. Program DP TXA & TXB analog init tables (qmp_v6_dp_tx_tbl). */
    qmp_write_tbl(hw, ELDEN_QMP_OFF_DP_TXA, kDpTxInitTbl,
                  sizeof(kDpTxInitTbl) / sizeof(kDpTxInitTbl[0]));
    qmp_write_tbl(hw, ELDEN_QMP_OFF_DP_TXB, kDpTxInitTbl,
                  sizeof(kDpTxInitTbl) / sizeof(kDpTxInitTbl[0]));

    /* Default swing/pre-emphasis before training (qmp_v4_configure_dp_tx). */
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_DRV_LVL, 0x27u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_DRV_LVL, 0x27u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_EMP_POST1_LVL, 0x20u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_EMP_POST1_LVL, 0x20u);

    /* 3. DP PHY mode, lane power-down mask, and VCO divider (qmp_v456_configure_dp_phy). */
    const bool flipped = (orient == EldenDpOrientFlipped);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_CFG_1, 0x0fu);

    uint32_t pd_ctl = QMP_DP_PHY_PD_PWRDN | QMP_DP_PHY_PD_AUX_PWRDN |
                      QMP_DP_PHY_PD_PLL_PWRDN | QMP_DP_PHY_PD_CLAMP_EN;
    if (lanes == 4u || flipped)  pd_ctl |= QMP_DP_PHY_PD_LANE_0_1_PWRDN;
    if (lanes == 4u || !flipped) pd_ctl |= QMP_DP_PHY_PD_LANE_2_3_PWRDN;
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_PD_CTL, pd_ctl);

    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_MODE,
                     flipped ? QMP_DP_PHY_MODE_FLIPPED : QMP_DP_PHY_MODE_NORMAL);

    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_AUX_CFG1, 0x13u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_AUX_CFG2, 0xa4u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_TX0_TX1_LANE_CTL, 0x05u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_TX2_TX3_LANE_CTL, 0x05u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_VCO_DIV, clk.vco_div_reg);

    /* 4. Kick DP PHY calibration FSM and poll SERDES/PLL/PHY ready (bounded 10 ms each). */
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_CFG, 0x01u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_CFG, 0x05u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_CFG, 0x01u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_CFG, 0x09u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_RESETSM_CNTRL, 0x20u);
    elden_dp_barrier(hw);

    rc = qmp_poll_set(hw, ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_V8_C_READY_STATUS, 0x01u, 500u, 20u);
    if (rc != ELDEN_DP_OK) return rc;
    rc = qmp_poll_set(hw, ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_V8_CMN_STATUS, 0x01u, 500u, 20u);
    if (rc != ELDEN_DP_OK) return rc;
    rc = qmp_poll_set(hw, ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_V8_CMN_STATUS, 0x02u, 500u, 20u);
    if (rc != ELDEN_DP_OK) return rc;

    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_CFG, 0x19u);
    elden_dp_barrier(hw);

    rc = qmp_poll_set(hw, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_STATUS, 0x01u, 500u, 20u);
    if (rc != ELDEN_DP_OK) return rc;
    rc = qmp_poll_set(hw, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_STATUS, 0x02u, 500u, 20u);
    if (rc != ELDEN_DP_OK) return rc;

    /* 5. Configure per-lane transceiver bias & High-Z driver enables (qmp_v4_configure_dp_phy). */
    uint32_t bias0, bias1, drvr0, drvr1;
    if (lanes == 1u) {
        bias0 = flipped ? 0x3eu : 0x15u;
        bias1 = flipped ? 0x15u : 0x3eu;
        drvr0 = flipped ? 0x13u : 0x10u;
        drvr1 = flipped ? 0x10u : 0x13u;
    } else if (lanes == 2u) {
        bias0 = flipped ? 0x3fu : 0x15u;
        bias1 = flipped ? 0x15u : 0x3fu;
        drvr0 = 0x10u;
        drvr1 = 0x10u;
    } else {
        bias0 = 0x3fu;
        bias1 = 0x3fu;
        drvr0 = 0x10u;
        drvr1 = 0x10u;
    }

    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_HIGHZ_DRVR_EN, drvr0);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_TRANSCEIVER_BIAS_EN, bias0);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_HIGHZ_DRVR_EN, drvr1);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_TRANSCEIVER_BIAS_EN, bias1);

    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_CFG, 0x18u);
    elden_dp_delay_us(hw, 2000u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_CFG, 0x19u);
    elden_dp_barrier(hw);

    rc = qmp_poll_set(hw, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_STATUS, 0x02u, 500u, 20u);
    if (rc != ELDEN_DP_OK) return rc;

    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_POL_INV, 0x0au);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_POL_INV, 0x0au);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_DRV_LVL, 0x27u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_DRV_LVL, 0x27u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_EMP_POST1_LVL, 0x20u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_EMP_POST1_LVL, 0x20u);
    elden_dp_barrier(hw);

    if (out_clk) {
        *out_clk = clk;
    }
    return ELDEN_DP_OK;
}

int elden_dp_phy_set_swing_pre(const EldenDpHw *hw,
                               uint32_t rate_khz,
                               uint8_t v_level,
                               uint8_t p_level)
{
    if (!hw || !hw->ops || !hw->ops->write32) {
        return ELDEN_DP_ERR_INVAL;
    }

    uint8_t sw = 0u, pe = 0u;
    int rc = elden_dp_phy_lookup_swing_pre(rate_khz, v_level, p_level, &sw, &pe);
    if (rc != ELDEN_DP_OK) {
        return rc;
    }

    const uint32_t sw_reg = (uint32_t)sw | QMP_DP_TX_DRV_MUX_EN;
    const uint32_t pe_reg = (uint32_t)pe | QMP_DP_TX_EMP_MUX_EN;

    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_DRV_LVL, sw_reg);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_EMP_POST1_LVL, pe_reg);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_DRV_LVL, sw_reg);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_EMP_POST1_LVL, pe_reg);
    elden_dp_barrier(hw);

    return ELDEN_DP_OK;
}

int elden_dp_phy_power_off(const EldenDpHw *hw, bool combo_preserve_usb3)
{
    if (!hw || !hw->ops || !hw->ops->read32 || !hw->ops->write32) {
        return ELDEN_DP_ERR_INVAL;
    }

    /* Assert DP PHY power down (qmp_combo_dp_power_off). */
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_AUX_INT_MASK, 0u);
    elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_PD_CTL,
                     QMP_DP_PHY_PD_PSR_PWRDN);

    /* Hold DP PHY reset override; preserve USB3 mode when sharing combo PHY (Pin D). */
    qmp_setbits(hw, ELDEN_QMP_OFF_COM + QMP_DP_COM_RESET_OVRD_CTRL,
                QMP_DP_COM_SW_DPPHY_RESET_MUX | QMP_DP_COM_SW_DPPHY_RESET);
    if (combo_preserve_usb3) {
        qmp_clrbits(hw, ELDEN_QMP_OFF_COM + QMP_DP_COM_PHY_MODE_CTRL, QMP_DP_COM_MODE_DP);
    } else {
        elden_dp_write32(hw, EldenDpWinQmpPhy, ELDEN_QMP_OFF_COM + QMP_DP_COM_PHY_MODE_CTRL, 0u);
        qmp_clrbits(hw, ELDEN_QMP_OFF_COM + QMP_DP_COM_POWER_DOWN_CTRL, QMP_DP_COM_SW_PWRDN);
    }
    elden_dp_barrier(hw);
    return ELDEN_DP_OK;
}

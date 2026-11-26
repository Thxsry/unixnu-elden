/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11 SM8750 MIPI D-PHY CSIPHY v2.4.0 driver.
 *
 * Register map & 103-entry SM8750 2-phase lane table verified against:
 *   - sm8750.dtsi (CSIPHY3 @ 0x0adaf000, CSIPHY4 @ 0x0adb1000)
 *   - Linux camss-csiphy-3ph-1-0.c & phy-qcom-mipi-csi2-3ph-dphy.c
 *   - Vendor csiphy_2ph_v2_4_0_reg (103/103 match) & csiphy_v2_4_0 (status base 0x1138).
 * Zero __DATA_rw footprint (all tables static const), zero FP/SIMD. */

#include "EldenCamCsiphy.h"

enum CsiphyParamType {
    CsiphyParamDefault = 0,
    CsiphyParamSettleLower = 2,
    CsiphyParamSkewCal = 7,
};

typedef struct {
    uint16_t reg_addr;
    uint8_t  reg_data;
    uint8_t  delay_us;
    uint8_t  param_type;
} CsiphyLaneReg;

/* SM8750 3nm 2-phase v2.4.0 4-lane D-PHY table (103 entries: LN0, LN2, LN4, LN6, LN CLK).
 * Matches vendor csiphy_2ph_v2_4_0_reg entry for entry:
 *   - 0x0000/0x0400/0x0800/0x0c00 = 0x8c (v2.3.0/2.4.0, vs 0x8e on v2.1.2)
 *   - 0x0008/0x0408/0x0808/0x0c08/0x0e08 = runtime settle_cnt (table default 0x19)
 *   - 0x005c/0x045c/0x085c/0x0c5c = 0x00, 0x0060.. = 0xfd (SKEW_CAL, skipped unless opted in). */
static const CsiphyLaneReg kSm8750LaneRegsV240[ELDEN_CSIPHY_V240_TABLE_LEN] = {
    /* LN 0 (data lane 0) */
    { 0x0094u, 0x00u, 0u, CsiphyParamDefault },
    { 0x00a0u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0090u, 0x0fu, 0u, CsiphyParamDefault },
    { 0x0098u, 0x08u, 0u, CsiphyParamDefault },
    { 0x0094u, 0x07u, 0xd1u, CsiphyParamDefault },
    { 0x0030u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0000u, 0x8cu, 0u, CsiphyParamDefault },
    { 0x0038u, 0xfeu, 0u, CsiphyParamDefault },
    { 0x002cu, 0x01u, 0u, CsiphyParamDefault },
    { 0x0034u, 0x0fu, 0u, CsiphyParamDefault },
    { 0x001cu, 0x0au, 0u, CsiphyParamDefault },
    { 0x0014u, 0x60u, 0u, CsiphyParamDefault },
    { 0x003cu, 0xb8u, 0u, CsiphyParamDefault },
    { 0x0004u, 0x0cu, 0u, CsiphyParamDefault },
    { 0x0020u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0008u, 0x19u, 0u, CsiphyParamSettleLower },
    { 0x0010u, 0x52u, 0u, CsiphyParamDefault },
    { 0x0094u, 0xd7u, 0u, CsiphyParamSkewCal },
    { 0x005cu, 0x00u, 0u, CsiphyParamSkewCal },
    { 0x0060u, 0xfdu, 0u, CsiphyParamSkewCal },
    { 0x0064u, 0x7fu, 0u, CsiphyParamSkewCal },

    /* LN 2 (data lane 1) */
    { 0x0494u, 0x00u, 0u, CsiphyParamDefault },
    { 0x04a0u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0490u, 0x0fu, 0u, CsiphyParamDefault },
    { 0x0498u, 0x08u, 0u, CsiphyParamDefault },
    { 0x0494u, 0x07u, 0xd1u, CsiphyParamDefault },
    { 0x0430u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0400u, 0x8cu, 0u, CsiphyParamDefault },
    { 0x0438u, 0xfeu, 0u, CsiphyParamDefault },
    { 0x042cu, 0x01u, 0u, CsiphyParamDefault },
    { 0x0434u, 0x0fu, 0u, CsiphyParamDefault },
    { 0x041cu, 0x0au, 0u, CsiphyParamDefault },
    { 0x0414u, 0x60u, 0u, CsiphyParamDefault },
    { 0x043cu, 0xb8u, 0u, CsiphyParamDefault },
    { 0x0404u, 0x0cu, 0u, CsiphyParamDefault },
    { 0x0420u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0408u, 0x19u, 0u, CsiphyParamSettleLower },
    { 0x0410u, 0x52u, 0u, CsiphyParamDefault },
    { 0x0494u, 0xd7u, 0u, CsiphyParamSkewCal },
    { 0x045cu, 0x00u, 0u, CsiphyParamSkewCal },
    { 0x0460u, 0xfdu, 0u, CsiphyParamSkewCal },
    { 0x0464u, 0x7fu, 0u, CsiphyParamSkewCal },

    /* LN 4 (data lane 2) */
    { 0x0894u, 0x00u, 0u, CsiphyParamDefault },
    { 0x08a0u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0890u, 0x0fu, 0u, CsiphyParamDefault },
    { 0x0898u, 0x08u, 0u, CsiphyParamDefault },
    { 0x0894u, 0x07u, 0xd1u, CsiphyParamDefault },
    { 0x0830u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0800u, 0x8cu, 0u, CsiphyParamDefault },
    { 0x0838u, 0xfeu, 0u, CsiphyParamDefault },
    { 0x082cu, 0x01u, 0u, CsiphyParamDefault },
    { 0x0834u, 0x0fu, 0u, CsiphyParamDefault },
    { 0x081cu, 0x0au, 0u, CsiphyParamDefault },
    { 0x0814u, 0x60u, 0u, CsiphyParamDefault },
    { 0x083cu, 0xb8u, 0u, CsiphyParamDefault },
    { 0x0804u, 0x0cu, 0u, CsiphyParamDefault },
    { 0x0820u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0808u, 0x19u, 0u, CsiphyParamSettleLower },
    { 0x0810u, 0x52u, 0u, CsiphyParamDefault },
    { 0x0894u, 0xd7u, 0u, CsiphyParamSkewCal },
    { 0x085cu, 0x00u, 0u, CsiphyParamSkewCal },
    { 0x0860u, 0xfdu, 0u, CsiphyParamSkewCal },
    { 0x0864u, 0x7fu, 0u, CsiphyParamSkewCal },

    /* LN 6 (data lane 3) */
    { 0x0c94u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0ca0u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0c90u, 0x0fu, 0u, CsiphyParamDefault },
    { 0x0c98u, 0x08u, 0u, CsiphyParamDefault },
    { 0x0c94u, 0x07u, 0xd1u, CsiphyParamDefault },
    { 0x0c30u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0c00u, 0x8cu, 0u, CsiphyParamDefault },
    { 0x0c38u, 0xfeu, 0u, CsiphyParamDefault },
    { 0x0c2cu, 0x01u, 0u, CsiphyParamDefault },
    { 0x0c34u, 0x0fu, 0u, CsiphyParamDefault },
    { 0x0c1cu, 0x0au, 0u, CsiphyParamDefault },
    { 0x0c14u, 0x60u, 0u, CsiphyParamDefault },
    { 0x0c3cu, 0xb8u, 0u, CsiphyParamDefault },
    { 0x0c04u, 0x0cu, 0u, CsiphyParamDefault },
    { 0x0c20u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0c08u, 0x19u, 0u, CsiphyParamSettleLower },
    { 0x0c10u, 0x52u, 0u, CsiphyParamDefault },
    { 0x0c94u, 0xd7u, 0u, CsiphyParamSkewCal },
    { 0x0c5cu, 0x00u, 0u, CsiphyParamSkewCal },
    { 0x0c60u, 0xfdu, 0u, CsiphyParamSkewCal },
    { 0x0c64u, 0x7fu, 0u, CsiphyParamSkewCal },

    /* LN CLK (clock lane) */
    { 0x0e94u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0ea0u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0e90u, 0x0fu, 0u, CsiphyParamDefault },
    { 0x0e98u, 0x08u, 0u, CsiphyParamDefault },
    { 0x0e94u, 0x07u, 0xd1u, CsiphyParamDefault },
    { 0x0e30u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0e28u, 0x04u, 0u, CsiphyParamDefault },
    { 0x0e00u, 0x80u, 0u, CsiphyParamDefault },
    { 0x0e0cu, 0xffu, 0u, CsiphyParamDefault },
    { 0x0e38u, 0x1fu, 0u, CsiphyParamDefault },
    { 0x0e2cu, 0x01u, 0u, CsiphyParamDefault },
    { 0x0e34u, 0x0fu, 0u, CsiphyParamDefault },
    { 0x0e1cu, 0x0au, 0u, CsiphyParamDefault },
    { 0x0e14u, 0x60u, 0u, CsiphyParamDefault },
    { 0x0e3cu, 0xb8u, 0u, CsiphyParamDefault },
    { 0x0e04u, 0x0cu, 0u, CsiphyParamDefault },
    { 0x0e20u, 0x00u, 0u, CsiphyParamDefault },
    { 0x0e08u, 0x19u, 0u, CsiphyParamSettleLower },
    { 0x0e10u, 0x52u, 0u, CsiphyParamDefault },
};

static const uint64_t kCsiphyPhysBases[ELDEN_CSIPHY_COUNT] = {
    ELDEN_CSIPHY0_PA,
    ELDEN_CSIPHY1_PA,
    ELDEN_CSIPHY2_PA,
    ELDEN_CSIPHY3_PA,
    ELDEN_CSIPHY4_PA,
    ELDEN_CSIPHY5_PA,
};

uint64_t elden_csiphy_phys_base(uint8_t csiphy_id)
{
    if (csiphy_id >= ELDEN_CSIPHY_COUNT) return 0ULL;
    return kCsiphyPhysBases[csiphy_id];
}

int elden_csiphy_map_lanes(const uint8_t *sensor_lanes, uint8_t num_lanes,
                           EldenCsiphyLaneMap *out)
{
    if (!sensor_lanes || !out || num_lanes == 0u || num_lanes > ELDEN_CSIPHY_MAX_DATA_LANES) {
        return -22;
    }

    uint8_t seen = 0u;
    uint8_t ctrl5 = (uint8_t)CSIPHY_CMN_CTRL5_CLK_ENABLE;
    uint16_t lane_assign = 0u;

    for (uint8_t i = 0u; i < ELDEN_CSIPHY_MAX_DATA_LANES; ++i) {
        out->phy_lanes[i] = 0u;
    }

    for (uint8_t i = 0u; i < num_lanes; ++i) {
        /* DTS sensor endpoint data-lanes are 1-based (<1 2 3 4>); CSIPHY positions are 0-based (<0 1 2 3>). */
        if (sensor_lanes[i] < 1u || sensor_lanes[i] > ELDEN_CSIPHY_MAX_DATA_LANES) {
            return -22;
        }
        const uint8_t pos = (uint8_t)(sensor_lanes[i] - 1u);
        if (seen & (uint8_t)(1u << pos)) return -22; /* Duplicate lane assignment */
        seen |= (uint8_t)(1u << pos);
        out->phy_lanes[i] = pos;
        ctrl5 |= (uint8_t)(1u << (pos * 2u));
        lane_assign |= (uint16_t)((uint16_t)(pos & 0x7u) << (i * 4u));
    }

    out->num_data_lanes = num_lanes;
    out->ctrl5_lane_mask = ctrl5;
    out->csid_lane_assign = lane_assign;
    return 0;
}

uint8_t elden_csiphy_calc_settle_cnt(uint64_t link_freq_hz, uint32_t timer_clk_hz)
{
    if (link_freq_hz == 0ULL || timer_clk_hz == 0u) return 0u;

    /* Pure 64-bit integer implementation of Linux camss-csiphy-3ph-1-0.c:
     *   ui_ps          = (10^12 / link_freq_hz) / 2
     *   t_hs_settle_ps = 85000 + 6 * ui_ps
     *   timer_period   = 10^12 / timer_clk_hz
     *   settle_cnt     = t_hs_settle_ps / timer_period - 6 */
    const uint64_t ui_ps = (1000000000000ULL / link_freq_hz) / 2ULL;
    const uint64_t t_hs_settle_ps = 85000ULL + 6ULL * ui_ps;
    const uint64_t timer_period_ps = 1000000000000ULL / (uint64_t)timer_clk_hz;
    if (timer_period_ps == 0ULL) return 0xffu;

    const uint64_t ticks = t_hs_settle_ps / timer_period_ps;
    if (ticks <= 6ULL) return 1u;
    const uint64_t settle = ticks - 6ULL;
    return (settle > 0xffULL) ? 0xffu : (uint8_t)settle;
}

uint8_t elden_csiphy_calc_settle_cnt_mhz(uint32_t link_freq_mhz, uint32_t timer_clk_mhz)
{
    if (link_freq_mhz == 0u || timer_clk_mhz == 0u) return 0u;
    return elden_csiphy_calc_settle_cnt((uint64_t)link_freq_mhz * 1000000ULL,
                                        timer_clk_mhz * 1000000u);
}

int elden_csiphy_reset(EldenCamCsiphy *phy)
{
    if (!phy || !phy->io.write32 || !phy->io.delay_us) return -22;

    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(0), CSIPHY_CMN_CTRL0_SW_RESET);
    phy->io.delay_us(phy->io.ctx, 5000u);
    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(0), 0u);
    return 0;
}

int elden_csiphy_read_hw_version(EldenCamCsiphy *phy, uint32_t *version_out)
{
    if (!phy || !phy->io.read32 || !phy->io.write32) return -22;

    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(6), CSIPHY_CMN_CTRL6_SHOW_REV_ID);
    const uint32_t b0 = phy->io.read32(phy->io.ctx, CSIPHY_CMN_STATUS(12)) & 0xffu;
    const uint32_t b1 = phy->io.read32(phy->io.ctx, CSIPHY_CMN_STATUS(13)) & 0xffu;
    const uint32_t b2 = phy->io.read32(phy->io.ctx, CSIPHY_CMN_STATUS(14)) & 0xffu;
    const uint32_t b3 = phy->io.read32(phy->io.ctx, CSIPHY_CMN_STATUS(15)) & 0xffu;
    const uint32_t ver = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
    phy->hw_version = ver;
    if (version_out) *version_out = ver;
    return 0;
}

int elden_csiphy_init(EldenCamCsiphy *phy, uint8_t csiphy_id, const EldenCsiphyIo *io)
{
    if (!phy || !io || !io->read32 || !io->write32 || !io->delay_us) return -22;
    if (csiphy_id >= ELDEN_CSIPHY_COUNT) return -22;

    phy->io = *io;
    phy->csiphy_id = csiphy_id;
    phy->hw_version = 0u;
    phy->settle_cnt = 0u;
    phy->irq_clear_count = 0u;
    phy->initialized = false;
    phy->enabled = false;
    for (uint32_t i = 0u; i < ELDEN_CSIPHY_IRQ_STATUS_REGS; ++i) {
        phy->last_irq_status[i] = 0u;
    }

    int rc = elden_csiphy_reset(phy);
    if (rc != 0) return rc;
    rc = elden_csiphy_read_hw_version(phy, NULL);
    if (rc != 0) return rc;

    phy->initialized = true;
    return 0;
}

static void program_2ph_gen2_lanes(EldenCamCsiphy *phy, uint8_t settle_cnt, bool enable_skew_cal)
{
    for (size_t i = 0u; i < ELDEN_CSIPHY_V240_TABLE_LEN; ++i) {
        const CsiphyLaneReg *r = &kSm8750LaneRegsV240[i];
        uint32_t val = r->reg_data;

        if (r->param_type == CsiphyParamSettleLower) {
            val = (uint32_t)settle_cnt;
        } else if (r->param_type == CsiphyParamSkewCal) {
            if (!enable_skew_cal) continue;
        }

        phy->io.write32(phy->io.ctx, r->reg_addr, val);
        if (r->delay_us > 0u) {
            phy->io.delay_us(phy->io.ctx, r->delay_us);
        }
    }
}

static void program_3ph_gen1_lanes(EldenCamCsiphy *phy, const EldenCsiphyLaneMap *map,
                                   uint8_t settle_cnt)
{
    for (uint8_t i = 0u; i <= map->num_data_lanes; ++i) {
        const uint8_t l = (i == map->num_data_lanes) ? 7u : (uint8_t)(map->phy_lanes[i] * 2u);
        phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_CFG1(l), 0xc0u | 0x17u);
        phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_CFG2(l), 0x08u);
        phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_CFG3(l), settle_cnt);
        phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_CFG5(l), 0x52u);
        phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_CFG6(l), 0x01u);
        phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_CFG7(l), 0x02u);
        phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_CFG8(l), 0x03u);
        phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_CFG9(l), 0x01u);
        phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_TEST_IMP(l), 0x0au);
        phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_LANE_CTRL15(l), 0xb8u);
    }
    /* Clock lane (index 7) overrides. */
    phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_CFG1(7u), 0xc0u);
    phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_CFG4(7u), 0xa4u);
    phy->io.write32(phy->io.ctx, CSIPHY_3PH_LNn_MISC1(7u), 0x04u);
}

int elden_csiphy_enable(EldenCamCsiphy *phy, const EldenCsiphyConfig *cfg)
{
    if (!phy || !cfg || !phy->initialized) return -22;
    if (cfg->csiphy_id != phy->csiphy_id) return -22;

    EldenCsiphyLaneMap map;
    int rc = elden_csiphy_map_lanes(cfg->sensor_lanes, cfg->num_data_lanes, &map);
    if (rc != 0) return rc;

    const uint32_t timer_hz = (cfg->timer_clk_hz != 0u) ? cfg->timer_clk_hz
                                                        : ELDEN_CSIPHY_DEFAULT_TIMER_CLK_HZ;
    const uint8_t settle = elden_csiphy_calc_settle_cnt(cfg->link_freq_hz, timer_hz);
    if (settle == 0u) return -22;

    /* Common power-up sequence matching Linux csiphy_lanes_enable(). */
    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(5), map.ctrl5_lane_mask);
    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(6), CSIPHY_CMN_CTRL6_COMMON_PWRDN_B);
    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(7), 0x02u);
    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(0), 0x00u);

    if (cfg->phase == EldenCsiphyMode2PhGen2) {
        program_2ph_gen2_lanes(phy, settle, cfg->enable_skew_cal);
    } else if (cfg->phase == EldenCsiphyMode3PhGen1) {
        program_3ph_gen1_lanes(phy, &map, settle);
    } else {
        return -22;
    }

    /* Mask all CSIPHY interrupts (COMMON_CTRL11..21 = 0). */
    for (uint32_t i = 11u; i < 22u; ++i) {
        phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(i), 0u);
    }

    phy->lane_map = map;
    phy->settle_cnt = settle;
    phy->enabled = true;
    return 0;
}

int elden_csiphy_clear_irqs(EldenCamCsiphy *phy, uint32_t *any_irq_out)
{
    if (!phy || !phy->initialized) return -22;

    uint32_t acc = 0u;
    for (uint32_t i = 0u; i < ELDEN_CSIPHY_IRQ_STATUS_REGS; ++i) {
        const uint32_t st = phy->io.read32(phy->io.ctx, CSIPHY_CMN_STATUS(i)) & 0xffu;
        phy->last_irq_status[i] = st;
        acc |= st;
        phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(i + 22u), st);
    }

    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(10), CSIPHY_CMN_CTRL10_IRQ_CLEAR_CMD);
    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(10), 0u);

    for (uint32_t i = 22u; i < 33u; ++i) {
        phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(i), 0u);
    }

    phy->irq_clear_count++;
    if (any_irq_out) *any_irq_out = acc;
    return 0;
}

int elden_csiphy_read_diag(const EldenCamCsiphy *phy, EldenCsiphyDiag *out)
{
    if (!phy || !out || !phy->initialized || !phy->io.read32) return -22;

    uint32_t acc = 0u;
    for (uint32_t i = 0u; i < ELDEN_CSIPHY_IRQ_STATUS_REGS; ++i) {
        const uint32_t st = phy->io.read32(phy->io.ctx, CSIPHY_CMN_STATUS(i)) & 0xffu;
        out->common_status[i] = st;
        acc |= st;
    }
    out->status_or = acc;
    out->mipi_status = phy->io.read32(phy->io.ctx, CSIPHY_SM8750_MIPI_STATUS_OFFSET);
    return 0;
}

int elden_csiphy_disable(EldenCamCsiphy *phy)
{
    if (!phy || !phy->initialized) return -22;

    (void)elden_csiphy_clear_irqs(phy, NULL);
    for (uint32_t i = 11u; i < 22u; ++i) {
        phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(i), 0u);
    }
    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(5), 0u);
    phy->io.write32(phy->io.ctx, CSIPHY_CMN_CTRL(6), 0u);
    phy->enabled = false;
    return 0;
}

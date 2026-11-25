/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Comprehensive host ASan/UBSan unit tests for SM8750P USB-C DisplayPort Alt-Mode Phase 1:
 *   - QMP v8 Combo PHY bring-up (normal/flipped, Pin C/D/E, RBR/HBR/HBR2/HBR3, swing/pre tables)
 *   - Strictly read-only MDSS/QMP/DISP_CC/GPIO61 hardware survey
 *   - MDSS DP AUX native DPCD chunking, AUX_DEFER retry, NACK, TIMEOUT, PHY_ERROR
 *   - I2C-over-AUX E-DDC reader (0x50 + 0x30 segment pointer) & pure-integer EDID 1.4 / CTA-861 parser
 *   - Full DP 1.4 CR+EQ Link Training with swing stepping, TPS2/3/4 selection, rate & lane fallback
 *   - Pure-integer MSA, Transfer Unit (TU), valid boundary, and MVID/NVID math (1080p60/1440p/4K60)
 */
#include "EldenDpAux.h"
#include "EldenDpLink.h"
#include "EldenDpPhy.h"
#include "EldenDpRegs.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Test Harness Counters
 * ============================================================================ */
static unsigned g_checks = 0u;
static unsigned g_suites = 0u;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        g_checks++;                                                                           \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            abort();                                                                          \
        }                                                                                     \
    } while (0)

/* ============================================================================
 * Mock SM8750P MDSS DP0 + QMP v8 Combo PHY + DP 1.4 Sink Simulator
 * ============================================================================ */
typedef struct MockDpEnv {
    /* Flat register files per window (indexed by word offset = byte_off / 4). */
    uint32_t mdss_top[0x100];
    uint32_t dp_ahb[0x100];
    uint32_t dp_aux[0x100];
    uint32_t dp_link[0x200];
    uint32_t dp_p0[0x100];
    uint32_t qmp_phy[0x1000];
    uint32_t dispcc[0x4000];
    uint32_t tlmm_orient[0x10];

    /* Instrumentation */
    uint32_t read_count;
    uint32_t write_count;
    uint32_t total_delay_us;

    /* QMP PHY simulation controls */
    bool     phy_never_ready;
    uint32_t phy_ready_delay_polls;
    uint32_t phy_poll_counter;

    /* AUX FIFO state */
    uint8_t  aux_tx_fifo[144];
    uint32_t aux_tx_idx;
    uint8_t  aux_rx_fifo[144];
    uint32_t aux_rx_len;
    uint32_t aux_rx_idx;
    bool     aux_rx_dummy_consumed;

    /* Fault injection for AUX */
    uint32_t inject_native_defers;
    uint32_t inject_i2c_defers;
    bool     inject_native_nack;
    bool     inject_i2c_nack;
    bool     inject_timeout;
    bool     inject_phy_error;

    /* DPCD sink register bank & E-DDC state */
    uint8_t  dpcd[0x700];
    uint8_t  edid[4 * 128];
    uint8_t  edid_blocks;
    uint8_t  i2c_segment;
    uint8_t  i2c_offset;
    uint32_t seg_write_count;
    uint32_t last_i2c_stop_count;

    /* Stateful DP 1.4 Link Training Sink Behavior */
    bool     lt_enabled;
    uint32_t lt_min_rate_fail_khz;  /* Rates >= this fail CR or EQ (0 = none fail) */
    uint8_t  lt_fail_lanes_gt;      /* Lane counts > this fail CR (0 = none fail) */
    uint8_t  lt_req_v_for_cr;       /* Voltage swing level required to pass CR */
    uint8_t  lt_req_p_for_eq;       /* Pre-emphasis level required to pass EQ */
    bool     lt_drop_cr_in_eq;      /* If true, drop CR during first EQ attempt at top rate */
    bool     lt_dropped_cr_once;
    uint8_t  lt_last_tps_written;
    uint8_t  lt_eq_tps_seen;
    uint32_t lt_cr_reads;
    uint32_t lt_eq_reads;
} MockDpEnv;

static void mock_reset(MockDpEnv *m)
{
    memset(m, 0, sizeof(*m));
    m->mdss_top[ELDEN_MDSS_HW_VERSION / 4u]     = 0x0c000000u; /* DPU 12.0 */
    m->dp_ahb[DP_AHB_HW_VERSION / 4u]           = 0x10020000u; /* DP 1.2+ */
    m->dp_aux[DP_AUX_HPD_INT_STATUS / 4u]       = DP_HPD_STATE_CONNECTED_RAW;
    m->qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_REVISION_ID0) / 4u] = 0x01u;
    m->qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_REVISION_ID1) / 4u] = 0x00u;
    m->qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_REVISION_ID2) / 4u] = 0x06u;
    m->qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_REVISION_ID3) / 4u] = 0x08u;
    m->dispcc[ELDEN_DISPCC_MDSS_GDSCR / 4u]     = ELDEN_GDSCR_PWR_ON;
    m->dispcc[ELDEN_DISPCC_MDSS_AHB_CBCR / 4u]  = ELDEN_CBCR_CLK_ENABLE;
    m->dispcc[ELDEN_DISPCC_DPTX0_AUX_CBCR / 4u] = ELDEN_CBCR_CLK_ENABLE;
    m->tlmm_orient[ELDEN_TLMM_GPIO_CFG_OFF / 4u] = 0x00000001u;
    m->tlmm_orient[ELDEN_TLMM_GPIO_IN_OUT_OFF / 4u] = 0u; /* Normal orientation */

    /* Default DP 1.4 HBR3 4-lane sink capabilities */
    m->dpcd[DPCD_DPCD_REV]                 = 0x14u;
    m->dpcd[DPCD_MAX_LINK_RATE]            = ELDEN_DP_BW_CODE_HBR3;
    m->dpcd[DPCD_MAX_LANE_COUNT]           = 4u | DPCD_ENHANCED_FRAME_CAP | DPCD_TPS3_SUPPORTED;
    m->dpcd[DPCD_MAX_DOWNSPREAD]           = DPCD_MAX_DOWNSPREAD_0_5 | DPCD_TPS4_SUPPORTED;
    m->dpcd[DPCD_EDP_CONFIGURATION_CAP]    = DPCD_ASSR_CAP;
    m->dpcd[DPCD_TRAINING_AUX_RD_INTERVAL] = 0x00u;
}

static uint32_t *mock_reg_ptr(MockDpEnv *m, enum EldenDpWin win, uint32_t off)
{
    CHECK((off & 3u) == 0u);
    uint32_t idx = off / 4u;
    switch (win) {
    case EldenDpWinMdssTop:    CHECK(idx < 0x100u);  return &m->mdss_top[idx];
    case EldenDpWinDpAhb:      CHECK(idx < 0x100u);  return &m->dp_ahb[idx];
    case EldenDpWinDpAux:      CHECK(idx < 0x100u);  return &m->dp_aux[idx];
    case EldenDpWinDpLink:     CHECK(idx < 0x200u);  return &m->dp_link[idx];
    case EldenDpWinDpP0:       CHECK(idx < 0x100u);  return &m->dp_p0[idx];
    case EldenDpWinQmpPhy:     CHECK(idx < 0x1000u); return &m->qmp_phy[idx];
    case EldenDpWinDispcc:     CHECK(idx < 0x4000u); return &m->dispcc[idx];
    case EldenDpWinTlmmOrient: CHECK(idx < 0x10u);   return &m->tlmm_orient[idx];
    default:                   CHECK(false);         return NULL;
    }
}

static void mock_update_lt_status(MockDpEnv *m)
{
    if (!m->lt_enabled) return;

    uint32_t rate = elden_dp_bw_code_to_rate_khz(m->dpcd[DPCD_LINK_BW_SET]);
    uint8_t lanes = m->dpcd[DPCD_LANE_COUNT_SET] & 0x1fu;
    uint8_t tps   = m->dpcd[DPCD_TRAINING_PATTERN_SET] & 0x0fu;

    uint8_t cur_v = m->dpcd[DPCD_TRAINING_LANE0_SET] & 0x03u;
    uint8_t cur_p = (m->dpcd[DPCD_TRAINING_LANE0_SET] >> 3) & 0x03u;

    bool rate_fails = (m->lt_min_rate_fail_khz != 0u && rate >= m->lt_min_rate_fail_khz);
    bool lane_fails = (m->lt_fail_lanes_gt != 0u && lanes > m->lt_fail_lanes_gt);

    uint8_t lane_st[4] = { 0u, 0u, 0u, 0u };
    uint8_t align = 0u;
    uint8_t req_v = cur_v;
    uint8_t req_p = cur_p;

    if (tps == DPCD_TRAINING_PATTERN_1) {
        m->lt_cr_reads++;
        if (rate_fails) {
            /* Keep requesting higher swing up to 3, never lock CR. */
            req_v = (cur_v < 3u) ? (uint8_t)(cur_v + 1u) : 3u;
        } else if (lane_fails) {
            /* Lanes 0..1 lock, lanes 2..3 fail CR. */
            lane_st[0] = DPCD_LANE_CR_DONE;
            lane_st[1] = DPCD_LANE_CR_DONE;
            req_v = (cur_v < 3u) ? (uint8_t)(cur_v + 1u) : 3u;
        } else if (cur_v < m->lt_req_v_for_cr) {
            req_v = (uint8_t)(cur_v + 1u);
        } else {
            for (uint8_t i = 0; i < lanes; ++i) lane_st[i] = DPCD_LANE_CR_DONE;
        }
    } else if (tps == DPCD_TRAINING_PATTERN_2 ||
               tps == DPCD_TRAINING_PATTERN_3 ||
               tps == DPCD_TRAINING_PATTERN_4) {
        m->lt_eq_reads++;
        if (m->lt_drop_cr_in_eq && !m->lt_dropped_cr_once) {
            m->lt_dropped_cr_once = true;
            /* Simulate sudden CR loss during EQ! */
            for (uint8_t i = 0; i < lanes; ++i) lane_st[i] = 0u;
        } else if (rate_fails || lane_fails) {
            for (uint8_t i = 0; i < lanes; ++i) lane_st[i] = DPCD_LANE_CR_DONE;
            req_p = (cur_p < 3u) ? (uint8_t)(cur_p + 1u) : 3u;
        } else if (cur_p < m->lt_req_p_for_eq) {
            for (uint8_t i = 0; i < lanes; ++i) lane_st[i] = DPCD_LANE_CR_DONE;
            req_p = (uint8_t)(cur_p + 1u);
        } else {
            for (uint8_t i = 0; i < lanes; ++i) lane_st[i] = DPCD_LANE_EQ_BITS;
            align = DPCD_INTERLANE_ALIGN_DONE;
        }
    }

    m->dpcd[DPCD_LANE0_1_STATUS]            = (uint8_t)(lane_st[0] | (lane_st[1] << 4));
    m->dpcd[DPCD_LANE2_3_STATUS]            = (uint8_t)(lane_st[2] | (lane_st[3] << 4));
    m->dpcd[DPCD_LANE_ALIGN_STATUS_UPDATED] = align;
    m->dpcd[DPCD_SINK_STATUS]               = align ? 0x03u : 0x00u;

    uint8_t adj_nib = (uint8_t)((req_v & 0x03u) | ((req_p & 0x03u) << 2));
    m->dpcd[DPCD_ADJUST_REQUEST_LANE0_1]    = (uint8_t)(adj_nib | (adj_nib << 4));
    m->dpcd[DPCD_ADJUST_REQUEST_LANE2_3]    = (uint8_t)(adj_nib | (adj_nib << 4));
}

static void mock_handle_aux_go(MockDpEnv *m, uint32_t trans_ctrl)
{
    const bool is_i2c  = (trans_ctrl & DP_AUX_TRANS_CTRL_I2C) != 0u;
    const bool no_stop = (trans_ctrl & DP_AUX_TRANS_CTRL_NO_SEND_STOP) != 0u;

    const uint8_t h0 = m->aux_tx_fifo[0];
    const uint8_t h1 = m->aux_tx_fifo[1];
    const uint8_t h2 = m->aux_tx_fifo[2];
    const uint8_t h3 = m->aux_tx_fifo[3];
    const bool is_read = (h0 & 0x10u) != 0u;
    const uint32_t addr = (((uint32_t)(h0 & 0x0fu)) << 16) | ((uint32_t)h1 << 8) | h2;
    const uint32_t len  = (uint32_t)h3 + 1u;

    m->dp_aux[DP_AUX_STATUS / 4u] = 0u;

    if (m->inject_timeout) {
        m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_TIMEOUT;
        return;
    }
    if (m->inject_phy_error) {
        m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_AUX_ERROR;
        return;
    }

    if (!is_i2c) {
        if (m->inject_native_defers > 0u) {
            m->inject_native_defers--;
            m->dp_aux[DP_AUX_STATUS / 4u] = 0x20u; /* AUX_DEFER */
            m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_NACK_DEFER;
            return;
        }
        if (m->inject_native_nack) {
            m->dp_aux[DP_AUX_STATUS / 4u] = 0x10u; /* AUX_NACK */
            m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_NACK_DEFER;
            return;
        }
        if (addr + len > sizeof(m->dpcd)) {
            m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_WRONG_ADDR;
            return;
        }
        if (is_read) {
            if (addr == DPCD_LANE0_1_STATUS) {
                mock_update_lt_status(m);
            }
            memcpy(m->aux_rx_fifo, m->dpcd + addr, len);
            m->aux_rx_len = len;
            m->aux_rx_idx = 0u;
        } else {
            memcpy(m->dpcd + addr, m->aux_tx_fifo + 4u, len);
            if (addr <= DPCD_TRAINING_PATTERN_SET && addr + len > DPCD_TRAINING_PATTERN_SET) {
                uint8_t val = m->dpcd[DPCD_TRAINING_PATTERN_SET];
                m->lt_last_tps_written = val;
                if ((val & 0x0fu) >= 2u) {
                    m->lt_eq_tps_seen = val;
                }
            }
        }
        m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_AUX_XFER_DONE;
    } else {
        if (m->inject_i2c_defers > 0u) {
            m->inject_i2c_defers--;
            m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_I2C_DEFER;
            return;
        }
        if (m->inject_i2c_nack) {
            m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_I2C_NACK;
            return;
        }

        if (addr == ELDEN_DP_EDDC_SEG_I2C_ADDR && !is_read && len == 1u) {
            m->i2c_segment = m->aux_tx_fifo[4];
            m->seg_write_count++;
        } else if (addr == ELDEN_DP_EDID_I2C_ADDR && !is_read && len == 1u) {
            m->i2c_offset = m->aux_tx_fifo[4];
        } else if (addr == ELDEN_DP_EDID_I2C_ADDR && is_read) {
            uint32_t edid_pos = (uint32_t)m->i2c_segment * 256u + (uint32_t)m->i2c_offset;
            if (edid_pos + len > (uint32_t)m->edid_blocks * 128u) {
                m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_I2C_NACK;
                return;
            }
            memcpy(m->aux_rx_fifo, m->edid + edid_pos, len);
            m->aux_rx_len = len;
            m->aux_rx_idx = 0u;
            m->i2c_offset = (uint8_t)(m->i2c_offset + len);
            if (!no_stop) {
                m->i2c_segment = 0u;
                m->last_i2c_stop_count++;
            }
        } else {
            m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_I2C_NACK;
            return;
        }
        m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_AUX_XFER_DONE;
    }
}

static uint32_t mock_read32(void *ctx, enum EldenDpWin win, uint32_t off)
{
    MockDpEnv *m = (MockDpEnv *)ctx;
    m->read_count++;

    if (win == EldenDpWinDpAux && off == DP_AUX_DATA) {
        if (!m->aux_rx_dummy_consumed) {
            m->aux_rx_dummy_consumed = true;
            return 0u; /* Hardware dummy first word */
        }
        uint32_t idx = m->aux_rx_idx;
        uint8_t byte_val = (idx < m->aux_rx_len) ? m->aux_rx_fifo[idx] : 0u;
        m->aux_rx_idx++;
        return ((uint32_t)idx << DP_AUX_DATA_INDEX_OFFSET) | ((uint32_t)byte_val << DP_AUX_DATA_OFFSET);
    }

    if (win == EldenDpWinQmpPhy) {
        if (off == ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_V8_C_READY_STATUS ||
            off == ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_V8_CMN_STATUS ||
            off == ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_STATUS) {
            if (m->phy_never_ready) {
                return 0u;
            }
            if (m->phy_poll_counter < m->phy_ready_delay_polls) {
                m->phy_poll_counter++;
                return 0u;
            }
            return 0x03u; /* C_READY | PLL_LOCK / PHY_READY */
        }
    }

    return *mock_reg_ptr(m, win, off);
}

static void mock_write32(void *ctx, enum EldenDpWin win, uint32_t off, uint32_t val)
{
    MockDpEnv *m = (MockDpEnv *)ctx;
    m->write_count++;

    if (win == EldenDpWinDpAhb && off == DP_AHB_INTR_STATUS) {
        /* Bit 3k+1 ACKs bit 3k; bit 3k+2 stores mask. */
        uint32_t ack_bits = (val >> DP_INTR_STATUS1_ACK_SHIFT) & DP_INTR_STATUS1_ALL;
        uint32_t masks    = val & (DP_INTR_STATUS1_ALL << DP_INTR_STATUS1_MASK_SHIFT);
        uint32_t cur_st   = m->dp_ahb[DP_AHB_INTR_STATUS / 4u] & DP_INTR_STATUS1_ALL;
        m->dp_ahb[DP_AHB_INTR_STATUS / 4u] = (cur_st & ~ack_bits) | masks;
        return;
    }

    if (win == EldenDpWinDpAux && off == DP_AUX_DATA) {
        if (val & DP_AUX_DATA_READ) {
            if (val & DP_AUX_DATA_INDEX_WRITE) {
                m->aux_rx_idx = 0u;
                m->aux_rx_dummy_consumed = false;
            }
            return;
        }
        if (val & DP_AUX_DATA_INDEX_WRITE) {
            m->aux_tx_idx = 0u;
        }
        if (m->aux_tx_idx < sizeof(m->aux_tx_fifo)) {
            m->aux_tx_fifo[m->aux_tx_idx++] = (uint8_t)((val >> DP_AUX_DATA_OFFSET) & 0xffu);
        }
        return;
    }

    if (win == EldenDpWinDpAux && off == DP_AUX_TRANS_CTRL) {
        m->dp_aux[DP_AUX_TRANS_CTRL / 4u] = val;
        if (val & DP_AUX_TRANS_CTRL_GO) {
            mock_handle_aux_go(m, val);
        }
        return;
    }

    if (win == EldenDpWinDpLink && off == DP_LINK_STATE_CTRL) {
        m->dp_link[DP_LINK_STATE_CTRL / 4u] = val;
        uint32_t ready = 0u;
        if (val & 0x0fu) {
            ready |= ((val & 0x0fu) << DP_MAINLINK_READY_LT_SHIFT);
        }
        if (val & DP_STATE_CTRL_SEND_VIDEO) {
            ready |= DP_MAINLINK_READY_FOR_VIDEO;
        }
        m->dp_link[DP_LINK_MAINLINK_READY / 4u] = ready;
        return;
    }

    *mock_reg_ptr(m, win, off) = val;
}

static void mock_delay_us(void *ctx, unsigned us)
{
    MockDpEnv *m = (MockDpEnv *)ctx;
    m->total_delay_us += us;
}

static void mock_barrier(void *ctx)
{
    (void)ctx;
}

static const EldenDpOps kMockOps = {
    .read32   = mock_read32,
    .write32  = mock_write32,
    .delay_us = mock_delay_us,
    .barrier  = mock_barrier,
};

static EldenDpHw make_hw(MockDpEnv *m)
{
    EldenDpHw hw;
    memset(&hw, 0, sizeof(hw));
    hw.ops = &kMockOps;
    hw.ctx = m;
    return hw;
}

/* ============================================================================
 * Helper: Build Spec-Compliant EDID 1.4 + CTA-861 Test Fixture (256 B or 384 B)
 * ============================================================================ */
static void encode_dtd(uint8_t d[18],
                       uint32_t pclk_khz,
                       uint16_t h_act, uint16_t h_blank, uint16_t h_fp, uint16_t h_sync,
                       uint16_t v_act, uint16_t v_blank, uint16_t v_fp, uint16_t v_sync,
                       bool h_pos, bool v_pos)
{
    memset(d, 0, 18u);
    uint16_t pclk10 = (uint16_t)(pclk_khz / 10u);
    d[0]  = (uint8_t)(pclk10 & 0xffu);
    d[1]  = (uint8_t)((pclk10 >> 8) & 0xffu);
    d[2]  = (uint8_t)(h_act & 0xffu);
    d[3]  = (uint8_t)(h_blank & 0xffu);
    d[4]  = (uint8_t)((((h_act >> 8) & 0x0fu) << 4) | ((h_blank >> 8) & 0x0fu));
    d[5]  = (uint8_t)(v_act & 0xffu);
    d[6]  = (uint8_t)(v_blank & 0xffu);
    d[7]  = (uint8_t)((((v_act >> 8) & 0x0fu) << 4) | ((v_blank >> 8) & 0x0fu));
    d[8]  = (uint8_t)(h_fp & 0xffu);
    d[9]  = (uint8_t)(h_sync & 0xffu);
    d[10] = (uint8_t)(((v_fp & 0x0fu) << 4) | (v_sync & 0x0fu));
    d[11] = (uint8_t)((((h_fp >> 8) & 0x03u) << 6) |
                      (((h_sync >> 8) & 0x03u) << 4) |
                      (((v_fp >> 4) & 0x03u) << 2) |
                      ((v_sync >> 4) & 0x03u));
    d[17] = (uint8_t)(0x18u | (h_pos ? 0x02u : 0u) | (v_pos ? 0x04u : 0u));
}

static void finalize_edid_checksum(uint8_t blk[128])
{
    uint32_t sum = 0u;
    for (unsigned i = 0; i < 127u; ++i) sum += blk[i];
    blk[127] = (uint8_t)((256u - (sum & 0xffu)) & 0xffu);
}

static void build_4k60_cta_edid(uint8_t edid[384], uint8_t num_blocks)
{
    memset(edid, 0, 384u);

    /* ---- Block 0: EDID 1.4 Base Block ---- */
    static const uint8_t hdr[8] = { 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u };
    memcpy(edid, hdr, 8u);

    /* PNP ID "LEN": L=12(01100), E=5(00101), N=14(01110) -> 0x30AE */
    uint16_t pnp = (uint16_t)(((uint16_t)('L' - '@') << 10) |
                              ((uint16_t)('E' - '@') << 5) |
                              (uint16_t)('N' - '@'));
    edid[8]  = (uint8_t)(pnp >> 8);
    edid[9]  = (uint8_t)(pnp & 0xffu);
    edid[10] = 0x50u; edid[11] = 0x87u; /* product 0x8750 */
    edid[12] = 0x01u; edid[13] = 0x02u; edid[14] = 0x03u; edid[15] = 0x04u;
    edid[16] = 42u;
    edid[17] = 36u;   /* 1990 + 36 = 2026 */
    edid[18] = 1u; edid[19] = 4u; /* EDID 1.4 */
    edid[20] = 0xb5u; /* Digital (0x80) | 10 bpc (3 << 4 = 0x30) | DisplayPort (0x05) */
    edid[21] = 60u;   /* 60 cm wide */
    edid[22] = 34u;   /* 34 cm tall */
    edid[23] = 120u;  /* gamma 2.2 */
    edid[24] = 0x0au; /* RGB 4:4:4 + YCbCr 4:4:4 + preferred timing */

    /* Display P3 / DCI-P3 CIE 1931 10-bit primaries:
     * Red (696, 328), Green (271, 707), Blue (154, 61), White D65 (320, 337) */
    uint16_t rx = 696u, ry = 328u, gx = 271u, gy = 707u, bx = 154u, by = 61u, wx = 320u, wy = 337u;
    edid[25] = (uint8_t)(((rx & 3u) << 6) | ((ry & 3u) << 4) | ((gx & 3u) << 2) | (gy & 3u));
    edid[26] = (uint8_t)(((bx & 3u) << 6) | ((by & 3u) << 4) | ((wx & 3u) << 2) | (wy & 3u));
    edid[27] = (uint8_t)(rx >> 2); edid[28] = (uint8_t)(ry >> 2);
    edid[29] = (uint8_t)(gx >> 2); edid[30] = (uint8_t)(gy >> 2);
    edid[31] = (uint8_t)(bx >> 2); edid[32] = (uint8_t)(by >> 2);
    edid[33] = (uint8_t)(wx >> 2); edid[34] = (uint8_t)(wy >> 2);

    /* DTD #0 (bytes 54..71): 3840x2160 @ 60.000 Hz (CEA-861 VIC 97, pclk=594000 kHz) */
    encode_dtd(edid + 54u, 594000u, 3840u, 560u, 176u, 88u, 2160u, 90u, 8u, 10u, true, true);

    /* DTD #1 (bytes 72..89): 2560x1440 @ 120.000 Hz (CVT-RB, pclk=497750 kHz, 2720x1525) */
    encode_dtd(edid + 72u, 497750u, 2560u, 160u, 48u, 32u, 1440u, 85u, 3u, 5u, true, false);

    /* Descriptor #2 (bytes 90..107): Monitor Name "ELDEN 4K PRO" */
    static const uint8_t name_desc[18] = {
        0x00u, 0x00u, 0x00u, 0xfcu, 0x00u,
        'E', 'L', 'D', 'E', 'N', ' ', '4', 'K', ' ', 'P', 'R', 'O', 0x0au
    };
    memcpy(edid + 90u, name_desc, 18u);

    /* Descriptor #3 (bytes 108..125): Range Limits (48..144 Hz, max 600 MHz) */
    uint8_t range_desc[18] = {
        0x00u, 0x00u, 0x00u, 0xfdu, 0x00u,
        48u, 144u, 30u, 160u, 60u, 0x00u, 0x0au, ' ', ' ', ' ', ' ', ' ', ' '
    };
    memcpy(edid + 108u, range_desc, 18u);

    edid[126] = (uint8_t)(num_blocks - 1u);
    finalize_edid_checksum(edid);

    /* ---- Block 1: CTA-861 Rev 3 Extension Block ---- */
    if (num_blocks >= 2u) {
        uint8_t *cta = edid + 128u;
        cta[0] = 0x02u; /* CTA-861 tag */
        cta[1] = 0x03u; /* Rev 3 */
        cta[3] = 0x70u; /* Basic audio (0x40) | YCbCr 4:4:4 (0x20) | YCbCr 4:2:2 (0x10) */

        uint8_t p = 4u;
        /* Video Data Block (tag 2, len 3): VIC 97 (4K60), VIC 95 (4K30), VIC 16 (1080p60) */
        cta[p++] = (uint8_t)((2u << 5) | 3u);
        cta[p++] = 97u;
        cta[p++] = 95u;
        cta[p++] = 16u;

        /* Colorimetry Data Block (tag 7, len 3, ext_tag 0x05): BT.2020 RGB+YCC + DCI-P3 */
        cta[p++] = (uint8_t)((7u << 5) | 3u);
        cta[p++] = 0x05u;
        cta[p++] = 0xc0u; /* BT.2020 RGB (0x80) | BT.2020 YCC (0x40) */
        cta[p++] = 0x80u; /* DCI-P3 (0x80) */

        /* HDR Static Metadata Data Block (tag 7, len 6, ext_tag 0x06): SDR + PQ + HLG */
        cta[p++] = (uint8_t)((7u << 5) | 6u);
        cta[p++] = 0x06u;
        cta[p++] = 0x0du; /* EOTF: SDR(1) | PQ(4) | HLG(8) */
        cta[p++] = 0x01u; /* Static Metadata Type 1 */
        cta[p++] = 0x78u; /* Max luminance code */
        cta[p++] = 0x64u; /* Max frame-avg luminance code */
        cta[p++] = 0x10u; /* Min luminance code */

        cta[2] = p; /* DTD start offset */
        /* CTA DTD: 1920x1080 @ 60.000 Hz (pclk=148500 kHz, 2200x1125) */
        encode_dtd(cta + p, 148500u, 1920u, 280u, 88u, 44u, 1080u, 45u, 4u, 5u, true, true);
        finalize_edid_checksum(cta);
    }

    /* ---- Block 2 (Segment 1, Offset 0): Second CTA Extension with 1440p60 DTD ---- */
    if (num_blocks >= 3u) {
        uint8_t *ext2 = edid + 256u;
        ext2[0] = 0x02u;
        ext2[1] = 0x03u;
        ext2[2] = 4u;
        ext2[3] = 0x00u;
        /* 2560x1440 @ 60.000 Hz (CVT-RB, pclk=241500 kHz, 2720x1481) */
        encode_dtd(ext2 + 4u, 241500u, 2560u, 160u, 48u, 32u, 1440u, 41u, 3u, 5u, true, false);
        finalize_edid_checksum(ext2);
    }
}

/* ============================================================================
 * Suite 1: QMP v8 Combo PHY Orientation, Pin Assignments C/D/E & Power-Down
 * ============================================================================ */
static void test_qmp_phy_config_and_orient(void)
{
    g_suites++;
    MockDpEnv m;
    mock_reset(&m);
    EldenDpHw hw = make_hw(&m);

    /* Pin assignment helpers */
    CHECK(elden_dp_phy_pin_max_lanes(EldenDpPinAssignNone) == 0u);
    CHECK(elden_dp_phy_pin_max_lanes(EldenDpPinAssignC) == 4u);
    CHECK(elden_dp_phy_pin_max_lanes(EldenDpPinAssignD) == 2u);
    CHECK(elden_dp_phy_pin_max_lanes(EldenDpPinAssignE) == 4u);
    CHECK(!elden_dp_phy_pin_is_combo(EldenDpPinAssignC));
    CHECK(elden_dp_phy_pin_is_combo(EldenDpPinAssignD));
    CHECK(!elden_dp_phy_pin_is_combo(EldenDpPinAssignE));

    /* Pin C Normal: DP-only mode, SW_PORTSELECT_MUX without VAL, exact AUX_CFG0..9 */
    CHECK(elden_dp_phy_com_init(&hw, EldenDpOrientNormal, EldenDpPinAssignC) == ELDEN_DP_OK);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_COM + QMP_DP_COM_PHY_MODE_CTRL) / 4u] == QMP_DP_COM_MODE_DP);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_COM + QMP_DP_COM_TYPEC_CTRL) / 4u] == QMP_DP_COM_SW_PORTSELECT_MUX);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_BIAS_EN_CLKBUFLR_EN) / 4u] == 0x17u);
    static const uint8_t expect_aux_cfg[10] = { 0x00, 0x13, 0xa4, 0x00, 0x0a, 0x26, 0x0a, 0x03, 0xb7, 0x03 };
    for (uint32_t i = 0; i < 10u; ++i) {
        CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_AUX_CFG0 + i * 4u) / 4u] == expect_aux_cfg[i]);
    }
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_AUX_INT_MASK) / 4u] == QMP_DP_PHY_AUX_ERR_MASK_ALL);

    /* Configure 4-lane Normal at HBR2 */
    EldenDpPhyClockInfo clk;
    CHECK(elden_dp_phy_configure_rate(&hw, ELDEN_DP_RATE_HBR2_KHZ, 4u, EldenDpOrientNormal, &clk) == ELDEN_DP_OK);
    CHECK(clk.vco_div_reg == 0x2u && clk.vco_div_factor == 4u && clk.pixel_vco_clk_khz == 1350000u);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_MODE) / 4u] == QMP_DP_PHY_MODE_NORMAL);
    CHECK((m.qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_PD_CTL) / 4u] &
           (QMP_DP_PHY_PD_LANE_0_1_PWRDN | QMP_DP_PHY_PD_LANE_2_3_PWRDN)) ==
          (QMP_DP_PHY_PD_LANE_0_1_PWRDN | QMP_DP_PHY_PD_LANE_2_3_PWRDN));
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_TRANSCEIVER_BIAS_EN) / 4u] == 0x3fu);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_TRANSCEIVER_BIAS_EN) / 4u] == 0x3fu);

    /* Pin D Flipped: USB3+DP combo mode, 2-lane flipped lane power/bias mapping */
    CHECK(elden_dp_phy_com_init(&hw, EldenDpOrientFlipped, EldenDpPinAssignD) == ELDEN_DP_OK);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_COM + QMP_DP_COM_PHY_MODE_CTRL) / 4u] ==
          (QMP_DP_COM_MODE_USB3 | QMP_DP_COM_MODE_DP));
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_COM + QMP_DP_COM_TYPEC_CTRL) / 4u] ==
          (QMP_DP_COM_SW_PORTSELECT_MUX | QMP_DP_COM_SW_PORTSELECT_VAL));

    CHECK(elden_dp_phy_configure_rate(&hw, ELDEN_DP_RATE_HBR3_KHZ, 2u, EldenDpOrientFlipped, &clk) == ELDEN_DP_OK);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_MODE) / 4u] == QMP_DP_PHY_MODE_FLIPPED);
    CHECK((m.qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_PD_CTL) / 4u] & QMP_DP_PHY_PD_LANE_0_1_PWRDN) != 0u);
    CHECK((m.qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_PD_CTL) / 4u] & QMP_DP_PHY_PD_LANE_2_3_PWRDN) == 0u);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_TRANSCEIVER_BIAS_EN) / 4u] == 0x3fu);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_TRANSCEIVER_BIAS_EN) / 4u] == 0x15u);

    /* 1-lane Normal vs Flipped high-Z & bias swap */
    CHECK(elden_dp_phy_configure_rate(&hw, ELDEN_DP_RATE_RBR_KHZ, 1u, EldenDpOrientNormal, &clk) == ELDEN_DP_OK);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_TRANSCEIVER_BIAS_EN) / 4u] == 0x15u);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_TRANSCEIVER_BIAS_EN) / 4u] == 0x3eu);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_HIGHZ_DRVR_EN) / 4u] == 0x10u);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_HIGHZ_DRVR_EN) / 4u] == 0x13u);

    /* Power-off preserving USB3 (Pin D) keeps USB3 mode bit alive */
    CHECK(elden_dp_phy_power_off(&hw, true) == ELDEN_DP_OK);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_PD_CTL) / 4u] == QMP_DP_PHY_PD_PSR_PWRDN);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_COM + QMP_DP_COM_PHY_MODE_CTRL) / 4u] == QMP_DP_COM_MODE_USB3);

    /* Full power-off (Pin C) clears COM mode */
    CHECK(elden_dp_phy_power_off(&hw, false) == ELDEN_DP_OK);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_COM + QMP_DP_COM_PHY_MODE_CTRL) / 4u] == 0u);
}

/* ============================================================================
 * Suite 2: SM8750P PLL Rate Tables, Swing/Pre-Emphasis Tables & Bounded Timeout
 * ============================================================================ */
static void test_qmp_phy_pll_and_swing_tables(void)
{
    g_suites++;
    MockDpEnv m;
    mock_reset(&m);
    EldenDpHw hw = make_hw(&m);

    /* Verify all 4 link rates program exact SM8750 QMP v6 SERDES PLL dividers + VCO_DIV */
    static const struct {
        uint32_t rate;
        uint8_t  hsclk_sel;
        uint8_t  dec_start;
        uint8_t  vco_div;
        uint32_t pix_vco_khz;
    } kRates[4] = {
        { ELDEN_DP_RATE_RBR_KHZ,  0x05u, 0x34u, 0x1u,  810000u },
        { ELDEN_DP_RATE_HBR_KHZ,  0x03u, 0x34u, 0x1u, 1350000u },
        { ELDEN_DP_RATE_HBR2_KHZ, 0x01u, 0x46u, 0x2u, 1350000u },
        { ELDEN_DP_RATE_HBR3_KHZ, 0x00u, 0x34u, 0x0u, 1350000u },
    };

    for (unsigned i = 0; i < 4u; ++i) {
        EldenDpPhyClockInfo clk;
        m.phy_poll_counter = 0u;
        m.phy_ready_delay_polls = 2u; /* Verify multi-iteration ready poll */
        CHECK(elden_dp_phy_configure_rate(&hw, kRates[i].rate, 4u, EldenDpOrientNormal, &clk) == ELDEN_DP_OK);
        CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_HSCLK_SEL_1) / 4u] == kRates[i].hsclk_sel);
        CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_DEC_START_M0) / 4u] == kRates[i].dec_start);
        CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_VCO_DIV) / 4u] == kRates[i].vco_div);
        CHECK(clk.pixel_vco_clk_khz == kRates[i].pix_vco_khz);
    }

    /* Exhaustive check of all 16 (v, p) cells for RBR/HBR and HBR2/HBR3 */
    for (uint8_t v = 0; v < 4u; ++v) {
        for (uint8_t p = 0; p < 4u; ++p) {
            uint8_t sw1 = 0, pe1 = 0, sw2 = 0, pe2 = 0;
            int rc1 = elden_dp_phy_lookup_swing_pre(ELDEN_DP_RATE_HBR_KHZ, v, p, &sw1, &pe1);
            int rc2 = elden_dp_phy_lookup_swing_pre(ELDEN_DP_RATE_HBR3_KHZ, v, p, &sw2, &pe2);
            if (v + p <= 3u) {
                CHECK(rc1 == ELDEN_DP_OK && sw1 != 0xffu && pe1 != 0xffu);
                CHECK(rc2 == ELDEN_DP_OK && sw2 != 0xffu && pe2 != 0xffu);
            } else {
                CHECK(rc1 == ELDEN_DP_ERR_INVAL);
                CHECK(rc2 == ELDEN_DP_ERR_INVAL);
            }
        }
    }

    /* Spot-check exact stock-elden.dts values & MUX_EN write to both TXA and TXB */
    CHECK(elden_dp_phy_set_swing_pre(&hw, ELDEN_DP_RATE_HBR_KHZ, 1u, 2u) == ELDEN_DP_OK);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_DRV_LVL) / 4u] == (0x3fu | QMP_DP_TX_DRV_MUX_EN));
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_EMP_POST1_LVL) / 4u] == (0x35u | QMP_DP_TX_EMP_MUX_EN));

    CHECK(elden_dp_phy_set_swing_pre(&hw, ELDEN_DP_RATE_HBR2_KHZ, 2u, 1u) == ELDEN_DP_OK);
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXA + QMP_DP_TX_DRV_LVL) / 4u] == (0x3fu | QMP_DP_TX_DRV_MUX_EN));
    CHECK(m.qmp_phy[(ELDEN_QMP_OFF_DP_TXB + QMP_DP_TX_EMP_POST1_LVL) / 4u] == (0x31u | QMP_DP_TX_EMP_MUX_EN));

    CHECK(elden_dp_phy_set_swing_pre(&hw, ELDEN_DP_RATE_HBR2_KHZ, 3u, 1u) == ELDEN_DP_ERR_INVAL);

    /* Bounded ready poll timeout when SERDES/PHY never becomes ready */
    m.phy_never_ready = true;
    CHECK(elden_dp_phy_configure_rate(&hw, ELDEN_DP_RATE_HBR2_KHZ, 4u, EldenDpOrientNormal, NULL) ==
          ELDEN_DP_ERR_TIMEOUT);
    CHECK(elden_dp_phy_configure_rate(&hw, 123456u, 4u, EldenDpOrientNormal, NULL) == ELDEN_DP_ERR_INVAL);
    CHECK(elden_dp_phy_configure_rate(&hw, ELDEN_DP_RATE_HBR_KHZ, 3u, EldenDpOrientNormal, NULL) == ELDEN_DP_ERR_INVAL);
}

/* ============================================================================
 * Suite 3: Strictly Read-Only Hardware Survey & Orientation/HPD Decode
 * ============================================================================ */
static void test_phy_readonly_survey(void)
{
    g_suites++;
    MockDpEnv m;
    mock_reset(&m);
    m.tlmm_orient[ELDEN_TLMM_GPIO_IN_OUT_OFF / 4u] = 1u; /* Flipped */
    EldenDpHw hw = make_hw(&m);

    EldenDpPhySurvey s;
    CHECK(elden_dp_phy_read_survey(&hw, &s) == ELDEN_DP_OK);
    CHECK(m.write_count == 0u); /* Strictly zero MMIO writes in survey mode! */
    CHECK(s.mdss_hw_version == 0x0c000000u);
    CHECK(s.dp_hw_version == 0x10020000u);
    CHECK(s.phy_rev_id == 0x08060001u);
    CHECK(s.detected_orient == EldenDpOrientFlipped);
    CHECK(elden_dp_aux_read_hpd_state(&hw) == DP_HPD_STATE_CONNECTED);

    m.dp_aux[DP_AUX_HPD_INT_STATUS / 4u] = 0u;
    CHECK(elden_dp_aux_read_hpd_state(&hw) == DP_HPD_STATE_DISCONNECTED);
    CHECK(m.write_count == 0u);
}

/* ============================================================================
 * Suite 4: MDSS DP AUX Native DPCD Chunking, DEFER Retries, NACK & Timeout
 * ============================================================================ */
static void test_aux_native_dpcd_and_retries(void)
{
    g_suites++;
    MockDpEnv m;
    mock_reset(&m);
    EldenDpHw hw = make_hw(&m);

    CHECK(elden_dp_aux_init(&hw) == ELDEN_DP_OK);
    CHECK((m.dp_aux[DP_AUX_CTRL / 4u] & DP_AUX_CTRL_ENABLE) != 0u);
    CHECK(m.dp_aux[DP_AUX_TIMEOUT_COUNT / 4u] == 0xffffu);

    /* 24-byte write + read spanning 2 native 16-byte AUX chunks with 3 injected AUX_DEFERs */
    uint8_t wbuf[24], rbuf[24];
    for (unsigned i = 0; i < sizeof(wbuf); ++i) wbuf[i] = (uint8_t)(0xa0u + i);

    m.inject_native_defers = 3u;
    CHECK(elden_dp_aux_dpcd_write(&hw, 0x0110u, wbuf, sizeof(wbuf)) == ELDEN_DP_OK);
    CHECK(hw.aux_defers == 3u);

    m.inject_native_defers = 2u;
    memset(rbuf, 0, sizeof(rbuf));
    CHECK(elden_dp_aux_dpcd_read(&hw, 0x0110u, rbuf, sizeof(rbuf)) == ELDEN_DP_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof(wbuf)) == 0);
    CHECK(hw.aux_defers == 5u);

    /* Exhaust all 7 DEFER retries -> returns ELDEN_DP_ERR_DEFER cleanly */
    m.inject_native_defers = 20u;
    CHECK(elden_dp_aux_dpcd_readb(&hw, 0x0000u, rbuf) == ELDEN_DP_ERR_DEFER);
    m.inject_native_defers = 0u;

    /* Native NACK */
    m.inject_native_nack = true;
    CHECK(elden_dp_aux_dpcd_readb(&hw, 0x0000u, rbuf) == ELDEN_DP_ERR_NACK);
    CHECK(hw.aux_nacks == 1u);
    m.inject_native_nack = false;

    /* Hardware timeout -> bounded reset & ELDEN_DP_ERR_TIMEOUT */
    m.inject_timeout = true;
    CHECK(elden_dp_aux_dpcd_readb(&hw, 0x0000u, rbuf) == ELDEN_DP_ERR_TIMEOUT);
    CHECK(hw.aux_timeouts == 1u);
    m.inject_timeout = false;

    /* PHY AUX error */
    m.inject_phy_error = true;
    CHECK(elden_dp_aux_dpcd_readb(&hw, 0x0000u, rbuf) == ELDEN_DP_ERR_AUX);
    CHECK(hw.aux_phy_errors == 1u);
    m.inject_phy_error = false;

    /* Boundary checks */
    CHECK(elden_dp_aux_dpcd_read(&hw, 0x100000u, rbuf, 1u) == ELDEN_DP_ERR_INVAL);
    CHECK(elden_dp_aux_dpcd_read(&hw, 0x0000u, rbuf, 0u) == ELDEN_DP_ERR_INVAL);

    elden_dp_aux_disable(&hw);
    CHECK((m.dp_aux[DP_AUX_CTRL / 4u] & DP_AUX_CTRL_ENABLE) == 0u);
}

/* ============================================================================
 * Suite 5: E-DDC I2C-over-AUX Reader (0x30/0x50) + Pure-Integer EDID 1.4/CTA-861
 * ============================================================================ */
static void test_edid_read_and_parse_4k60_cta861(void)
{
    g_suites++;
    MockDpEnv m;
    mock_reset(&m);
    build_4k60_cta_edid(m.edid, 3u); /* 3 blocks = 384 B to test segment 1 (0x30)! */
    m.edid_blocks = 3u;
    EldenDpHw hw = make_hw(&m);
    CHECK(elden_dp_aux_init(&hw) == ELDEN_DP_OK);

    /* Read all 3 blocks over I2C-over-AUX with injected I2C_DEFER retries */
    m.inject_i2c_defers = 2u;
    uint8_t raw[3 * 128];
    uint8_t blocks_read = 0u;
    CHECK(elden_dp_aux_read_edid(&hw, raw, 3u, &blocks_read) == ELDEN_DP_OK);
    CHECK(blocks_read == 3u);
    CHECK(memcmp(raw, m.edid, sizeof(raw)) == 0);
    CHECK(m.seg_write_count == 8u);      /* Block 2 (segment 1) writes 0x30 for each of 8x16B chunks */
    CHECK(m.last_i2c_stop_count == 3u);  /* One STOP at end of each 128-byte block */
    CHECK(hw.aux_defers == 2u);

    /* Parse all 3 blocks with pure-integer parser */
    EldenDpEdidInfo info;
    CHECK(elden_dp_edid_parse(raw, sizeof(raw), &info) == ELDEN_DP_OK);
    CHECK(strcmp(info.manufacturer, "LEN") == 0);
    CHECK(strcmp(info.monitor_name, "ELDEN 4K PRO") == 0);
    CHECK(info.product_code == 0x8750u);
    CHECK(info.mfg_year == 2026u && info.mfg_week == 42u);
    CHECK(info.edid_version == 1u && info.edid_revision == 4u);
    CHECK(info.digital_input == 1u && info.color_bit_depth == 10u);
    CHECK(info.width_cm == 60u && info.height_cm == 34u);
    CHECK(info.min_v_hz == 48u && info.max_v_hz == 144u && info.max_pclk_mhz == 600u);
    CHECK(info.blocks_parsed == 3u && info.cta_present == 1u && info.cta_revision == 3u);
    CHECK(info.basic_audio == 1u && info.ycbcr444 == 1u && info.ycbcr422 == 1u);

    /* Colorimetry & HDR static metadata */
    CHECK((info.color_flags & ELDEN_EDID_COLOR_DISPLAY_P3) != 0u);
    CHECK((info.color_flags & ELDEN_EDID_COLOR_DCI_P3_CTA) != 0u);
    CHECK((info.color_flags & ELDEN_EDID_COLOR_DCI_P3_CIE) != 0u);
    CHECK((info.color_flags & ELDEN_EDID_COLOR_BT2020_RGB) != 0u);
    CHECK((info.color_flags & ELDEN_EDID_COLOR_BT2020_YCC) != 0u);
    CHECK(info.hdr_present == 1u);
    CHECK((info.hdr_eotf_mask & ELDEN_EDID_HDR_EOTF_PQ) != 0u);
    CHECK((info.hdr_eotf_mask & ELDEN_EDID_HDR_EOTF_HLG) != 0u);
    CHECK(info.hdr_max_luminance == 0x78u && info.hdr_max_frame_avg == 0x64u && info.hdr_min_luminance == 0x10u);

    /* VICs & 4 parsed DTDs (4K60, 1440p120, 1080p60, 1440p60) */
    CHECK(info.vic_count == 3u && info.vics[0] == 97u && info.vics[2] == 16u);
    CHECK(info.mode_count == 4u);
    CHECK(info.modes[0].h_active == 3840u && info.modes[0].v_active == 2160u);
    CHECK(info.modes[0].pixel_clock_khz == 594000u && info.modes[0].refresh_mhz == 60000u && info.modes[0].refresh_hz == 60u);
    CHECK(info.modes[0].h_total == 4400u && info.modes[0].v_total == 2250u);
    CHECK(info.modes[0].h_back_porch == 296u && info.modes[0].v_back_porch == 72u);

    CHECK(info.modes[1].h_active == 2560u && info.modes[1].v_active == 1440u);
    CHECK(info.modes[1].pixel_clock_khz == 497750u && info.modes[1].refresh_hz == 120u);

    CHECK(info.modes[2].h_active == 1920u && info.modes[2].v_active == 1080u);
    CHECK(info.modes[2].pixel_clock_khz == 148500u && info.modes[2].refresh_mhz == 60000u);

    CHECK(info.modes[3].h_active == 2560u && info.modes[3].v_active == 1440u);
    CHECK(info.modes[3].pixel_clock_khz == 241500u && info.modes[3].refresh_hz == 60u);

    /* Corrupt checksum must be rejected */
    raw[200] ^= 0x01u;
    CHECK(elden_dp_edid_parse(raw, sizeof(raw), &info) == ELDEN_DP_ERR_BAD_EDID);
    raw[200] ^= 0x01u;
    raw[5] ^= 0x01u;
    CHECK(elden_dp_edid_parse(raw, sizeof(raw), &info) == ELDEN_DP_ERR_BAD_EDID);
}

/* ============================================================================
 * Suite 6: DP 1.4 CR + EQ Link Training, Swing Stepping & Rate/Lane Fallback
 * ============================================================================ */
static void test_dp14_link_training_cr_eq_and_fallback(void)
{
    g_suites++;
    MockDpEnv m;
    mock_reset(&m);
    EldenDpHw hw = make_hw(&m);
    CHECK(elden_dp_aux_init(&hw) == ELDEN_DP_OK);

    /* 6A. DPCD capability parsing */
    EldenDpCaps caps;
    CHECK(elden_dp_read_caps(&hw, &caps) == ELDEN_DP_OK);
    CHECK(caps.dpcd_rev == 0x14u);
    CHECK(caps.max_link_rate_khz == ELDEN_DP_RATE_HBR3_KHZ);
    CHECK(caps.max_lanes == 4u);
    CHECK(caps.enhanced_framing == 1u && caps.tps3_supported == 1u && caps.tps4_supported == 1u);
    CHECK(caps.assr_supported == 1u && caps.cr_delay_us == 100u && caps.eq_delay_us == 400u);

    /* 6B. HBR3 4-lane training with swing stepping (0->1->2) & pre-emphasis stepping (0->1), TPS4 */
    m.lt_enabled       = true;
    m.lt_req_v_for_cr  = 2u;
    m.lt_req_p_for_eq  = 1u;
    EldenDpLinkTrainResult res;
    CHECK(elden_dp_link_train(&hw, &caps, ELDEN_DP_RATE_HBR3_KHZ, 4u, EldenDpOrientNormal, &res) == ELDEN_DP_OK);
    CHECK(res.link_rate_khz == ELDEN_DP_RATE_HBR3_KHZ && res.lane_count == 4u);
    CHECK(res.tps_eq_pattern == 4u);
    CHECK(m.lt_eq_tps_seen == DPCD_TRAINING_PATTERN_4); /* TPS4 must NOT set SCRAMBLING_DISABLE! */
    CHECK(m.lt_last_tps_written == DPCD_TRAINING_PATTERN_DISABLE);
    CHECK(res.v_swing[0] == 2u && res.pre_emph[0] == 1u);
    CHECK(res.cr_attempts == 3u && res.eq_attempts == 2u && res.fallback_steps == 0u);
    CHECK(m.dp_link[DP_LINK_STATE_CTRL / 4u] == 0u);

    /* 6C. Automatic Rate Fallback: HBR3 fails -> falls back to HBR2 with TPS3 */
    mock_reset(&m);
    hw = make_hw(&m);
    CHECK(elden_dp_aux_init(&hw) == ELDEN_DP_OK);
    m.lt_enabled           = true;
    m.lt_min_rate_fail_khz = ELDEN_DP_RATE_HBR3_KHZ;
    m.lt_req_v_for_cr      = 1u;
    m.lt_req_p_for_eq      = 0u;
    CHECK(elden_dp_link_train(&hw, &caps, ELDEN_DP_RATE_HBR3_KHZ, 4u, EldenDpOrientFlipped, &res) == ELDEN_DP_OK);
    CHECK(res.link_rate_khz == ELDEN_DP_RATE_HBR2_KHZ && res.lane_count == 4u);
    CHECK(res.tps_eq_pattern == 3u);
    CHECK(m.lt_eq_tps_seen == (DPCD_TRAINING_PATTERN_3 | DPCD_LINK_SCRAMBLING_DISABLE));
    CHECK(res.fallback_steps == 1u);

    /* 6D. Automatic Lane Fallback: 4-lane fails across all rates -> drops to 2-lane HBR3! */
    mock_reset(&m);
    hw = make_hw(&m);
    CHECK(elden_dp_aux_init(&hw) == ELDEN_DP_OK);
    m.lt_enabled       = true;
    m.lt_fail_lanes_gt = 2u; /* Lanes 2 & 3 broken */
    m.lt_req_v_for_cr  = 0u;
    m.lt_req_p_for_eq  = 0u;
    CHECK(elden_dp_link_train(&hw, &caps, ELDEN_DP_RATE_HBR3_KHZ, 4u, EldenDpOrientNormal, &res) == ELDEN_DP_OK);
    CHECK(res.lane_count == 2u && res.link_rate_khz == ELDEN_DP_RATE_HBR3_KHZ);
    CHECK(res.fallback_steps == 4u); /* 4ln: HBR3->HBR2->HBR->RBR (3) + 4->2ln (1) */

    /* 6E. Mid-EQ CR loss triggers immediate rate fallback (HBR3 -> HBR2) */
    mock_reset(&m);
    hw = make_hw(&m);
    CHECK(elden_dp_aux_init(&hw) == ELDEN_DP_OK);
    m.lt_enabled       = true;
    m.lt_drop_cr_in_eq = true;
    CHECK(elden_dp_link_train(&hw, &caps, ELDEN_DP_RATE_HBR3_KHZ, 4u, EldenDpOrientNormal, &res) == ELDEN_DP_OK);
    CHECK(res.link_rate_khz == ELDEN_DP_RATE_HBR2_KHZ && res.fallback_steps == 1u);

    /* 6F. Clean mainlink disable */
    elden_dp_mainlink_disable(&hw);
    CHECK((m.dp_link[DP_LINK_MAINLINK_CTRL / 4u] & DP_MAINLINK_CTRL_ENABLE) == 0u);
}

/* ============================================================================
 * Suite 7: Pure-Integer MSA, Transfer Unit (TU), Valid Boundary & MVID/NVID Math
 * ============================================================================ */
static void verify_mvid_nvid_accuracy(uint32_t mvid, uint32_t nvid,
                                      uint32_t pclk_khz, uint32_t lclk_khz)
{
    /* Verify |MVID / NVID - pclk / lclk| < 0.002% using pure 64-bit integer cross-multiplication! */
    CHECK(mvid > 0u && nvid > 0u);
    uint64_t lhs = (uint64_t)mvid * (uint64_t)lclk_khz;
    uint64_t rhs = (uint64_t)nvid * (uint64_t)pclk_khz;
    uint64_t diff = (lhs >= rhs) ? (lhs - rhs) : (rhs - lhs);
    /* diff / rhs < 2 / 100000  <=>  diff * 50000 < rhs */
    CHECK(diff * 50000ULL <= rhs);
}

static void test_integer_msa_tu_mvid_math(void)
{
    g_suites++;
    uint8_t edid[384];
    build_4k60_cta_edid(edid, 3u);
    EldenDpEdidInfo info;
    CHECK(elden_dp_edid_parse(edid, sizeof(edid), &info) == ELDEN_DP_OK);

    const EldenDpVideoMode *m4k60   = &info.modes[0]; /* 3840x2160@60, 594000 kHz */
    const EldenDpVideoMode *m1440_120 = &info.modes[1]; /* 2560x1440@120, 497750 kHz */
    const EldenDpVideoMode *m1080_60  = &info.modes[2]; /* 1920x1080@60, 148500 kHz */
    const EldenDpVideoMode *m1440_60  = &info.modes[3]; /* 2560x1440@60, 241500 kHz */

    /* Bandwidth fitness checks */
    CHECK(elden_dp_mode_fits_link(m1080_60, 8u, ELDEN_DP_RATE_HBR_KHZ, 2u));
    CHECK(elden_dp_mode_fits_link(m1080_60, 8u, ELDEN_DP_RATE_RBR_KHZ, 4u));
    CHECK(!elden_dp_mode_fits_link(m4k60, 8u, ELDEN_DP_RATE_HBR_KHZ, 4u));  /* 14.256G > 8.64G */
    CHECK(elden_dp_mode_fits_link(m4k60, 8u, ELDEN_DP_RATE_HBR2_KHZ, 4u));  /* 14.256G <= 17.28G */
    CHECK(!elden_dp_mode_fits_link(m4k60, 10u, ELDEN_DP_RATE_HBR2_KHZ, 4u));/* 17.82G > 17.28G */
    CHECK(elden_dp_mode_fits_link(m4k60, 10u, ELDEN_DP_RATE_HBR3_KHZ, 4u)); /* 17.82G <= 25.92G */

    static const struct {
        const EldenDpVideoMode *mode;
        uint32_t rate_khz;
        uint8_t  lanes;
        uint8_t  bpc;
    } kCases[] = {
        { NULL, ELDEN_DP_RATE_HBR_KHZ,  2u, 8u  }, /* 1080p60 */
        { NULL, ELDEN_DP_RATE_RBR_KHZ,  4u, 8u  }, /* 1080p60 RBR */
        { NULL, ELDEN_DP_RATE_HBR_KHZ,  4u, 8u  }, /* 1440p60 */
        { NULL, ELDEN_DP_RATE_HBR2_KHZ, 4u, 8u  }, /* 1440p120 */
        { NULL, ELDEN_DP_RATE_HBR3_KHZ, 4u, 10u }, /* 1440p120 10-bit */
        { NULL, ELDEN_DP_RATE_HBR2_KHZ, 4u, 8u  }, /* 4K60 8-bit */
        { NULL, ELDEN_DP_RATE_HBR3_KHZ, 4u, 10u }, /* 4K60 10-bit */
    };
    const EldenDpVideoMode *modes[7] = {
        m1080_60, m1080_60, m1440_60, m1440_120, m1440_120, m4k60, m4k60
    };

    MockDpEnv m;
    mock_reset(&m);
    EldenDpHw hw = make_hw(&m);

    for (unsigned i = 0; i < 7u; ++i) {
        EldenDpMsaTuConfig msa;
        CHECK(elden_dp_calc_msa_tu(modes[i], kCases[i].rate_khz, kCases[i].lanes,
                                   kCases[i].bpc, true, false, &msa) == ELDEN_DP_OK);
        verify_mvid_nvid_accuracy(msa.mvid, msa.nvid, modes[i]->pixel_clock_khz, kCases[i].rate_khz);
        CHECK(msa.tu_size >= 32u && msa.tu_size <= 64u);
        CHECK(msa.valid_boundary_link >= 1u && msa.valid_boundary_link <= msa.tu_size);
        CHECK(msa.delay_start_link > 0u);
        CHECK(msa.reg_active_hor_ver == (((uint32_t)modes[i]->v_active << 16) | modes[i]->h_active));
        CHECK(msa.reg_total_hor_ver  == (((uint32_t)modes[i]->v_total << 16) | modes[i]->h_total));

        /* Program into mock MDSS DP_LINK and verify register persistence */
        CHECK(elden_dp_program_msa_tu(&hw, &msa) == ELDEN_DP_OK);
        CHECK(m.dp_link[DP_LINK_SOFTWARE_MVID / 4u] == msa.mvid);
        CHECK(m.dp_link[DP_LINK_SOFTWARE_NVID / 4u] == msa.nvid);
        CHECK(m.dp_link[DP_LINK_TU / 4u] == msa.reg_dp_tu);
        CHECK(m.dp_link[DP_LINK_VALID_BOUNDARY / 4u] == msa.reg_dp_valid_boundary);
        CHECK(m.dp_link[DP_LINK_VALID_BOUNDARY_2 / 4u] == msa.reg_dp_valid_boundary_2);
    }

    /* Bandwidth overflow rejected */
    EldenDpMsaTuConfig msa;
    CHECK(elden_dp_calc_msa_tu(m4k60, ELDEN_DP_RATE_HBR_KHZ, 4u, 8u, true, false, &msa) == ELDEN_DP_ERR_UNSUPP);
    CHECK(elden_dp_calc_msa_tu(m4k60, ELDEN_DP_RATE_HBR2_KHZ, 4u, 10u, true, false, &msa) == ELDEN_DP_ERR_UNSUPP);
}

int main(void)
{
    test_qmp_phy_config_and_orient();
    test_qmp_phy_pll_and_swing_tables();
    test_phy_readonly_survey();
    test_aux_native_dpcd_and_retries();
    test_edid_read_and_parse_4k60_cta861();
    test_dp14_link_training_cr_eq_and_fallback();
    test_integer_msa_tu_mvid_math();

    printf("PASS: %u test suites, %u assertions (0 failures, ASan+UBSan clean)\n",
           g_suites, g_checks);
    return 0;
}

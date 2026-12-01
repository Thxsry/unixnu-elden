/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Comprehensive host ASan/UBSan test suite for TB322FC Dual Camera Phase 2:
 *   1. Sensor streaming modes (S5KJNS 4080x3072 & 1920x1080, GC08A8 3264x2448 & 1632x1224):
 *      reset/init/mode sequencing, 13 ms reset delay, exposure/gain/VTS clamping & group-hold
 *      release on fault, stream on/off, test pattern, invalid parameter handling.
 *   2. SM8750 CSIPHY v2.4.0 driver: DTS base addresses, <1 2 3 4> -> <0 1 2 3> lane mapping &
 *      CTRL5/lane_assign, pure-integer settle-count calculation, 103-entry 2-phase table +
 *      3-phase fallback, HW version read via 0x1138, IRQ clear cycle, clean power-down.
 *   3. SM8750 CSID-980 + VFE-gen4 IFE RDI ping-pong DMA engine (Full & Lite):
 *      stride/256B alignment, RAW10 DT=0x2b, VC0 & VC>3, H/V crop, ping-pong priming,
 *      6-frame SOF/EOF/BUF_DONE capture, timestamp ordering (eof < sof), unstarted error flag,
 *      overflow detection + full recovery + post-recovery capture, clean teardown.
 *   4. Synthetic 64x48 GRBG & RGGB MIPI RAW10 pack -> bit-exact unpack (all 1024 codes) ->
 *      Bayer variance stats -> 2x2 bilinear Bayer -> BT.601 & BT.709 NV12 color-bar accuracy. */

#include "EldenCamCci.h"
#include "EldenCamCsiphy.h"
#include "EldenCamIfeRdi.h"
#include "EldenCamModes.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_passed = 0;

#define RUN_TEST(fn)                                    \
    do {                                                \
        fn();                                           \
        g_passed++;                                     \
        printf("[PASS] %s\n", #fn);                     \
    } while (0)

/* ==================== Mock CCI MMIO Bus for Sensor Mode Tests ==================== */

#define MOCK_MAX_WRITES 1024u

typedef struct {
    uint16_t reg;
    uint16_t val;
    uint8_t  val_bytes;
    uint8_t  addr7;
} MockI2cWrite;

typedef struct {
    uint32_t hw_ver;
    uint32_t irq_status;
    uint32_t cmd_words[64];
    size_t   cmd_count;
    uint8_t  active_addr7;

    MockI2cWrite log[MOCK_MAX_WRITES];
    size_t       log_count;
    int          fail_on_write_idx; /* -1 = never fail */
    unsigned     total_delay_us;
} MockCciHw;

static void mock_cci_delay(void *ctx, unsigned us)
{
    MockCciHw *hw = (MockCciHw *)ctx;
    hw->total_delay_us += us;
}

static void decode_cci_queue(MockCciHw *hw)
{
    /* Decode CCI WRITE commands loaded into queue into (reg16, val8/val16) log entries. */
    size_t i = 0u;
    while (i < hw->cmd_count) {
        const uint32_t w0 = hw->cmd_words[i++];
        const uint32_t op = w0 & 0xfu;
        if (op == CCI_CMD_SET_PARAM) {
            hw->active_addr7 = (uint8_t)((w0 >> 4) & 0x7fu);
        } else if (op == CCI_CMD_WRITE || op == CCI_CMD_WRITE_DISABLE_P) {
            const uint32_t len = (w0 >> 4) & 0xfu;
            uint8_t bytes[16];
            memset(bytes, 0, sizeof(bytes));
            size_t bi = 0u;
            if (bi < len) bytes[bi++] = (uint8_t)((w0 >> 8) & 0xffu);
            if (bi < len) bytes[bi++] = (uint8_t)((w0 >> 16) & 0xffu);
            if (bi < len) bytes[bi++] = (uint8_t)((w0 >> 24) & 0xffu);
            while (bi < len && i < hw->cmd_count) {
                const uint32_t wn = hw->cmd_words[i++];
                for (unsigned shift = 0u; shift < 32u && bi < len; shift += 8u) {
                    bytes[bi++] = (uint8_t)((wn >> shift) & 0xffu);
                }
            }
            if (hw->fail_on_write_idx >= 0 && (int)hw->log_count == hw->fail_on_write_idx) {
                hw->irq_status = CCI_IRQ_M0_ERROR;
                hw->fail_on_write_idx = -1;
                return;
            }
            if (len >= 3u && hw->log_count < MOCK_MAX_WRITES) {
                MockI2cWrite *e = &hw->log[hw->log_count++];
                e->addr7 = hw->active_addr7;
                e->reg = (uint16_t)(((uint16_t)bytes[0] << 8) | bytes[1]);
                if (len == 3u) {
                    e->val = bytes[2];
                    e->val_bytes = 1u;
                } else {
                    e->val = (uint16_t)(((uint16_t)bytes[2] << 8) | bytes[3]);
                    e->val_bytes = 2u;
                }
            }
        }
    }
    hw->irq_status = CCI_IRQ_M0_Q0_REPORT | CCI_IRQ_M0_Q1_REPORT;
}

static uint32_t mock_cci_rd(void *ctx, uint32_t off)
{
    MockCciHw *hw = (MockCciHw *)ctx;
    if (off == CCI_HW_VERSION) return hw->hw_ver;
    if (off == CCI_IRQ_STATUS_0) return hw->irq_status;
    if (off == CCI_I2C_Mm_Qn_CUR_WORD_CNT(0, 0) || off == CCI_I2C_Mm_Qn_CUR_WORD_CNT(0, 1)) {
        return (uint32_t)hw->cmd_count;
    }
    return 0u;
}

static void mock_cci_wr(void *ctx, uint32_t off, uint32_t val)
{
    MockCciHw *hw = (MockCciHw *)ctx;
    if (off == CCI_RESET_CMD) {
        hw->irq_status = CCI_IRQ_RST_DONE_ACK;
        hw->cmd_count = 0u;
    } else if (off == CCI_HALT_REQ) {
        hw->irq_status = CCI_IRQ_M0_Q0Q1_HALT_ACK;
    } else if (off == CCI_IRQ_CLEAR_0) {
        hw->irq_status &= ~val;
    } else if (off == CCI_I2C_Mm_Qn_LOAD_DATA(0, 0) || off == CCI_I2C_Mm_Qn_LOAD_DATA(0, 1)) {
        if (hw->cmd_count < 64u) hw->cmd_words[hw->cmd_count++] = val;
    } else if (off == CCI_QUEUE_START) {
        decode_cci_queue(hw);
        hw->cmd_count = 0u;
    }
}

static void init_mock_cci(MockCciHw *hw, EldenCamCci *cci)
{
    memset(hw, 0, sizeof(*hw));
    hw->hw_ver = 0x10080000u;
    hw->fail_on_write_idx = -1;
    const EldenCciIo io = { hw, mock_cci_rd, mock_cci_wr, mock_cci_delay };
    assert(elden_cci_init(cci, &io, EldenCciClk37p5MHz) == 0);
}

static void test_sensor_modes_s5kjns_and_gc08a8(void)
{
    MockCciHw hw;
    EldenCamCci cci;
    init_mock_cci(&hw, &cci);

    /* 1. Rear S5KJNS 4080x3072 full silicon-verified mode. */
    const EldenCamModeDesc *rear_full = elden_cam_mode_get(EldenCamModeS5kjns4080x3072);
    assert(rear_full != NULL);
    assert(rear_full->width == 4080u && rear_full->height == 3072u);
    assert(rear_full->bayer_order == EldenBayerGRBG);
    assert(rear_full->link_freq_hz == 672000000ULL);
    assert(rear_full->csiphy_id == 3u && rear_full->silicon_verified);
    assert(rear_full->reset_seq16_count == 6u);
    assert(rear_full->init_seq16_count == 42u);
    assert(rear_full->mode_seq16_count == 278u);

    assert(elden_cam_mode_apply(&cci, rear_full, mock_cci_delay, &hw) == 0);
    /* Reset(6) + Init(42) + Mode(278) + Atomic(page+gh+vts2+exp2+gain2+gh=9) = 335 writes. */
    assert(hw.log_count == 335u);
    assert(hw.total_delay_us >= ELDEN_S5KJNS_RESET_DELAY_US);
    assert(hw.log[0].addr7 == ELDEN_S5KJNS_I2C_ADDR);
    assert(hw.log[0].reg == 0x6028u && hw.log[0].val == 0x4000u && hw.log[0].val_bytes == 2u);
    assert(hw.log[5].reg == 0x6010u && hw.log[5].val == 0x0001u);

    /* Stream ON (16-bit 0x0100) and OFF (8-bit 0x00). */
    size_t before = hw.log_count;
    assert(elden_cam_mode_set_stream(&cci, rear_full, true) == 0);
    assert(hw.log_count == before + 2u);
    assert(hw.log[before].reg == 0x6028u && hw.log[before].val == 0x4000u);
    assert(hw.log[before + 1u].reg == 0x0100u && hw.log[before + 1u].val == 0x0100u &&
           hw.log[before + 1u].val_bytes == 2u);

    before = hw.log_count;
    assert(elden_cam_mode_set_stream(&cci, rear_full, false) == 0);
    assert(hw.log[before + 1u].reg == 0x0100u && hw.log[before + 1u].val == 0x00u &&
           hw.log[before + 1u].val_bytes == 1u);

    /* Exposure clamping, analog gain clamping, VTS clamping, and test pattern. */
    uint32_t applied = 0u;
    assert(elden_cam_mode_set_exposure(&cci, rear_full, 3184u, 99999u, &applied) == 0);
    assert(applied == 3174u); /* VTS - 10 */
    assert(elden_cam_mode_set_exposure(&cci, rear_full, 3184u, 0u, &applied) == 0);
    assert(applied == 2u);
    assert(elden_cam_mode_set_analog_gain(&cci, rear_full, 5000u, &applied) == 0);
    assert(applied == 2048u);
    assert(elden_cam_mode_set_analog_gain(&cci, rear_full, 1u, &applied) == 0);
    assert(applied == 32u);
    assert(elden_cam_mode_set_vts(&cci, rear_full, 100u, &applied) == 0);
    assert(applied == 3082u); /* height + margin */
    assert(elden_cam_mode_set_test_pattern(&cci, rear_full, EldenCamTestPatternColorBars) == 0);
    assert(hw.log[hw.log_count - 1u].reg == 0x0601u && hw.log[hw.log_count - 1u].val == 2u);

    /* Fault injection inside group hold: verify 0x0104 = 0 release is STILL emitted! */
    before = hw.log_count;
    hw.fail_on_write_idx = (int)(before + 2u); /* Fail on exposure high byte after 0x0104=1 */
    assert(elden_cam_mode_set_exposure(&cci, rear_full, 3184u, 500u, NULL) != 0);
    assert(hw.log[hw.log_count - 1u].reg == 0x0104u && hw.log[hw.log_count - 1u].val == 0u);

    /* 2. Rear S5KJNS 1920x1080 derived preview descriptor. */
    init_mock_cci(&hw, &cci);
    const EldenCamModeDesc *rear_prev = elden_cam_mode_get(EldenCamModeS5kjns1920x1080);
    assert(rear_prev != NULL && rear_prev->width == 1920u && rear_prev->height == 1080u);
    assert(!rear_prev->silicon_verified && rear_prev->override_seq16_count == 10u);
    assert(elden_cam_mode_apply(&cci, rear_prev, mock_cci_delay, &hw) == 0);
    assert(hw.log_count == 335u + 10u);

    /* 3. Front GC08A8 3264x2448 full silicon-verified mode. */
    init_mock_cci(&hw, &cci);
    const EldenCamModeDesc *front_full = elden_cam_mode_get(EldenCamModeGc08a8_3264x2448);
    assert(front_full != NULL && front_full->width == 3264u && front_full->height == 2448u);
    assert(front_full->bayer_order == EldenBayerRGGB && front_full->link_freq_hz == 336000000ULL);
    assert(front_full->csiphy_id == 4u && front_full->silicon_verified);
    assert(front_full->init_seq8_count == 265u && front_full->mode_seq8_count == 173u);
    assert(elden_cam_mode_apply(&cci, front_full, mock_cci_delay, &hw) == 0);
    /* Init(265) + Mode(173) + Atomic(gh+vts2+exp2+gain2+gh=8) = 446 writes. */
    assert(hw.log_count == 446u);
    assert(hw.log[0].addr7 == ELDEN_GC08A8_I2C_ADDR && hw.log[0].val_bytes == 1u);
    assert(elden_cam_mode_set_stream(&cci, front_full, true) == 0);
    assert(hw.log[hw.log_count - 1u].reg == 0x0100u && hw.log[hw.log_count - 1u].val == 1u);
    assert(elden_cam_mode_set_analog_gain(&cci, front_full, 20000u, &applied) == 0);
    assert(applied == 16384u);
    assert(elden_cam_mode_set_test_pattern(&cci, front_full, EldenCamTestPatternColorBars) == -95);

    /* 4. Front GC08A8 1632x1224 derived preview mode & invalid ID check. */
    init_mock_cci(&hw, &cci);
    const EldenCamModeDesc *front_prev = elden_cam_mode_get(EldenCamModeGc08a8_1632x1224);
    assert(front_prev != NULL && front_prev->width == 1632u && front_prev->height == 1224u);
    assert(elden_cam_mode_apply(&cci, front_prev, mock_cci_delay, &hw) == 0);
    assert(hw.log_count == 446u + 12u);
    assert(elden_cam_mode_get(EldenCamModeCount) == NULL);
}

/* ==================== Mock CSIPHY MMIO Tests ==================== */

typedef struct {
    uint32_t regs[ELDEN_CSIPHY_MMIO_BYTES / 4u];
    uint32_t write_count;
    uint32_t ctrl10_strobes;
    uint32_t delay_total_us;
} MockCsiphyHw;

static uint32_t mock_phy_rd(void *ctx, uint32_t off)
{
    MockCsiphyHw *hw = (MockCsiphyHw *)ctx;
    assert((off & 3u) == 0u && off < ELDEN_CSIPHY_MMIO_BYTES);
    return hw->regs[off >> 2];
}

static void mock_phy_wr(void *ctx, uint32_t off, uint32_t val)
{
    MockCsiphyHw *hw = (MockCsiphyHw *)ctx;
    assert((off & 3u) == 0u && off < ELDEN_CSIPHY_MMIO_BYTES);
    hw->regs[off >> 2] = val;
    hw->write_count++;
    if (off == CSIPHY_CMN_CTRL(10) && (val & CSIPHY_CMN_CTRL10_IRQ_CLEAR_CMD)) {
        hw->ctrl10_strobes++;
        for (uint32_t i = 0u; i < ELDEN_CSIPHY_IRQ_STATUS_REGS; ++i) {
            hw->regs[CSIPHY_CMN_STATUS(i) >> 2] &= ~hw->regs[CSIPHY_CMN_CTRL(22u + i) >> 2];
        }
    }
}

static void mock_phy_delay(void *ctx, unsigned us)
{
    ((MockCsiphyHw *)ctx)->delay_total_us += us;
}

static void test_csiphy_sm8750_v240(void)
{
    /* 1. DTS physical addresses. */
    assert(elden_csiphy_phys_base(3u) == 0x0adaf000ULL);
    assert(elden_csiphy_phys_base(4u) == 0x0adb1000ULL);
    assert(elden_csiphy_phys_base(5u) == 0x0adb3000ULL);
    assert(elden_csiphy_phys_base(6u) == 0ULL);

    /* 2. Lane mapping <1 2 3 4> -> <0 1 2 3>, CTRL5 = 0xd5, CSID lane_assign = 0x3210. */
    const uint8_t dts_lanes[4] = { 1u, 2u, 3u, 4u };
    EldenCsiphyLaneMap lmap;
    assert(elden_csiphy_map_lanes(dts_lanes, 4u, &lmap) == 0);
    assert(lmap.phy_lanes[0] == 0u && lmap.phy_lanes[1] == 1u &&
           lmap.phy_lanes[2] == 2u && lmap.phy_lanes[3] == 3u);
    assert(lmap.ctrl5_lane_mask == 0xd5u);
    assert(lmap.csid_lane_assign == 0x3210u);

    /* Reject duplicate or out-of-range lanes. */
    const uint8_t bad_dup[4] = { 1u, 2u, 2u, 4u };
    const uint8_t bad_zero[2] = { 0u, 1u };
    assert(elden_csiphy_map_lanes(bad_dup, 4u, &lmap) == -22);
    assert(elden_csiphy_map_lanes(bad_zero, 2u, &lmap) == -22);

    /* 3. Pure integer settle-count verification (exact Linux camss-csiphy-3ph-1-0.c formula). */
    assert(elden_csiphy_calc_settle_cnt(672000000ULL, 400000000u) == 29u); /* Rear S5KJNS */
    assert(elden_csiphy_calc_settle_cnt(336000000ULL, 400000000u) == 31u); /* Front GC08A8 */
    assert(elden_csiphy_calc_settle_cnt_mhz(672u, 400u) == 29u);
    assert(elden_csiphy_calc_settle_cnt_mhz(336u, 400u) == 31u);
    assert(elden_csiphy_calc_settle_cnt(0ULL, 400000000u) == 0u);
    assert(elden_csiphy_calc_settle_cnt(672000000ULL, 19200000u) == 1u);   /* Lower clamp */
    assert(elden_csiphy_calc_settle_cnt(50000000ULL, 4000000000u) == 0xffu);/* Upper clamp */

    /* 4. Init + HW version read from 0x1138 + 4*(12..15) = 0x1168..0x1174. */
    MockCsiphyHw hw;
    memset(&hw, 0, sizeof(hw));
    hw.regs[CSIPHY_CMN_STATUS(12) >> 2] = 0x00u;
    hw.regs[CSIPHY_CMN_STATUS(13) >> 2] = 0x04u;
    hw.regs[CSIPHY_CMN_STATUS(14) >> 2] = 0x02u;
    hw.regs[CSIPHY_CMN_STATUS(15) >> 2] = 0x01u;

    EldenCamCsiphy phy;
    const EldenCsiphyIo io = { &hw, mock_phy_rd, mock_phy_wr, mock_phy_delay };
    assert(elden_csiphy_init(&phy, 3u, &io) == 0);
    assert(phy.hw_version == 0x01020400u);
    assert(hw.delay_total_us == 5000u);

    /* 5. 2-phase SM8750 v2.4.0 enable (S5KJNS 672 MHz, skew_cal = false). */
    const EldenCsiphyConfig cfg = {
        .csiphy_id = 3u,
        .phase = EldenCsiphyMode2PhGen2,
        .num_data_lanes = 4u,
        .sensor_lanes = { 1u, 2u, 3u, 4u },
        .link_freq_hz = 672000000ULL,
        .timer_clk_hz = 400000000u,
        .enable_skew_cal = false,
    };
    hw.write_count = 0u;
    assert(elden_csiphy_enable(&phy, &cfg) == 0);
    assert(phy.enabled && phy.settle_cnt == 29u);
    /* Verify SM8750 2.4.0 lane delta (0x8c), runtime settle override (29), and skew-cal skipped. */
    assert(hw.regs[0x0000u >> 2] == 0x8cu);
    assert(hw.regs[0x0400u >> 2] == 0x8cu);
    assert(hw.regs[0x0800u >> 2] == 0x8cu);
    assert(hw.regs[0x0c00u >> 2] == 0x8cu);
    assert(hw.regs[0x0008u >> 2] == 29u);
    assert(hw.regs[0x0408u >> 2] == 29u);
    assert(hw.regs[0x0808u >> 2] == 29u);
    assert(hw.regs[0x0c08u >> 2] == 29u);
    assert(hw.regs[0x0e08u >> 2] == 29u);
    assert(hw.regs[0x0060u >> 2] == 0x00u); /* SKEW_CAL skipped when enable_skew_cal == false */
    assert(hw.regs[CSIPHY_CMN_CTRL(5) >> 2] == 0xd5u);
    assert(hw.regs[CSIPHY_CMN_CTRL(6) >> 2] == 0x01u);
    /* Common (4) + 103-16 skew skipped (87) + IRQ masks CTRL11..21 (11) = 102 writes. */
    assert(hw.write_count == 102u);
    /* Verify SM8750 v2.4.0 silicon-verified 0xd1 (209 us) analog settle delay on all 5 lanes. */
    assert(hw.delay_total_us == 5000u + 5u * 0xd1u);

    /* 6. Diagnostic readback (COMMON_STATUS0..10 + MIPI_STATUS 0x1058), IRQ clear, & power-down. */
    hw.regs[CSIPHY_CMN_STATUS(0) >> 2] = 0x5au;
    hw.regs[CSIPHY_CMN_STATUS(3) >> 2] = 0x04u;
    hw.regs[CSIPHY_SM8750_MIPI_STATUS_OFFSET >> 2] = 0x12345678u;
    EldenCsiphyDiag phy_diag;
    assert(elden_csiphy_read_diag(&phy, &phy_diag) == 0);
    assert(phy_diag.common_status[0] == 0x5au);
    assert(phy_diag.common_status[3] == 0x04u);
    assert(phy_diag.status_or == (0x5au | 0x04u));
    assert(phy_diag.mipi_status == 0x12345678u);
    uint32_t any_irq = 0u;
    assert(elden_csiphy_clear_irqs(&phy, &any_irq) == 0);
    assert(any_irq == (0x5au | 0x04u));
    assert(hw.ctrl10_strobes == 1u);
    assert(hw.regs[CSIPHY_CMN_STATUS(0) >> 2] == 0u);
    assert(hw.regs[CSIPHY_CMN_STATUS(3) >> 2] == 0u);

    assert(elden_csiphy_disable(&phy) == 0);
    assert(!phy.enabled);
    assert(hw.regs[CSIPHY_CMN_CTRL(5) >> 2] == 0u);
    assert(hw.regs[CSIPHY_CMN_CTRL(6) >> 2] == 0u);

    /* 7. 3-phase gen1 fallback path on CSIPHY4 (Front GC08A8 336 MHz). */
    memset(&hw, 0, sizeof(hw));
    assert(elden_csiphy_init(&phy, 4u, &io) == 0);
    const EldenCsiphyConfig cfg3ph = {
        .csiphy_id = 4u,
        .phase = EldenCsiphyMode3PhGen1,
        .num_data_lanes = 4u,
        .sensor_lanes = { 1u, 2u, 3u, 4u },
        .link_freq_hz = 336000000ULL,
        .timer_clk_hz = 400000000u,
        .enable_skew_cal = false,
    };
    assert(elden_csiphy_enable(&phy, &cfg3ph) == 0);
    assert(phy.settle_cnt == 31u);
    assert(hw.regs[CSIPHY_3PH_LNn_CFG3(0) >> 2] == 31u);
    assert(hw.regs[CSIPHY_3PH_LNn_MISC1(7) >> 2] == 0x04u);
    assert(elden_csiphy_disable(&phy) == 0);
}

/* ==================== Mock CSID-980 + VFE-gen4 IFE RDI DMA Tests ==================== */

typedef struct {
    bool is_lite;
    uint32_t csid[ELDEN_CSID_FULL_MMIO_BYTES / 4u];
    uint32_t vfe[ELDEN_VFE_FULL_MMIO_BYTES / 4u];
    uint32_t wm_addr_history[32];
    uint32_t aup_at_wm_write[32];
    uint32_t wm_addr_writes;
    uint32_t rup_triggers;
    uint32_t aup_triggers;
    uint32_t reset_count;
} MockIfeHw;

static uint32_t mock_csid_rd(void *ctx, uint32_t off)
{
    MockIfeHw *hw = (MockIfeHw *)ctx;
    assert((off & 3u) == 0u && off < ELDEN_CSID_FULL_MMIO_BYTES);
    return hw->csid[off >> 2];
}

static void mock_csid_wr(void *ctx, uint32_t off, uint32_t val)
{
    MockIfeHw *hw = (MockIfeHw *)ctx;
    assert((off & 3u) == 0u && off < ELDEN_CSID_FULL_MMIO_BYTES);
    hw->csid[off >> 2] = val;

    if (off == CSID980_RST_CMD && (val & CSID980_RST_CMD_HW_RST)) {
        hw->reset_count++;
        hw->csid[CSID980_TOP_IRQ_STATUS(hw->is_lite) >> 2] |= CSID980_TOP_IRQ_RST_DONE;
    } else if (off == CSID980_IRQ_CMD && (val & CSID980_IRQ_CMD_CLEAR)) {
        const uint32_t top_clr = hw->csid[CSID980_TOP_IRQ_CLEAR(hw->is_lite) >> 2];
        const uint32_t rx_clr  = hw->csid[CSID980_CSI2_RX_IRQ_CLEAR(hw->is_lite) >> 2];
        const uint32_t bd_clr  = hw->csid[CSID980_BUF_DONE_IRQ_CLEAR(hw->is_lite) >> 2];
        hw->csid[CSID980_TOP_IRQ_STATUS(hw->is_lite) >> 2] &= ~top_clr;
        hw->csid[CSID980_CSI2_RX_IRQ_STATUS(hw->is_lite) >> 2] &= ~rx_clr;
        hw->csid[CSID980_BUF_DONE_IRQ_STATUS(hw->is_lite) >> 2] &= ~bd_clr;
        for (uint8_t r = 0u; r < 4u; ++r) {
            const uint32_t r_clr = hw->csid[CSID980_RDIN_IRQ_CLEAR(hw->is_lite, r) >> 2];
            hw->csid[CSID980_RDIN_IRQ_STATUS(hw->is_lite, r) >> 2] &= ~r_clr;
        }
    } else if (!hw->is_lite && off == CSID980_FULL_RUP_AUP_CMD && (val & CSID980_FULL_RUP_SET)) {
        if (hw->csid[CSID980_FULL_RUP_CMD >> 2]) hw->rup_triggers++;
        if (hw->csid[CSID980_FULL_AUP_CMD >> 2]) hw->aup_triggers++;
    } else if (hw->is_lite && off == CSID980_LITE_RUP_AUP_CMD) {
        if (val & 0x000000f0u) hw->rup_triggers++;
        if (val & 0x00f00000u) hw->aup_triggers++;
    }
}

static uint32_t mock_vfe_rd(void *ctx, uint32_t off)
{
    MockIfeHw *hw = (MockIfeHw *)ctx;
    assert((off & 3u) == 0u && off < ELDEN_VFE_FULL_MMIO_BYTES);
    return hw->vfe[off >> 2];
}

static void mock_vfe_wr(void *ctx, uint32_t off, uint32_t val)
{
    MockIfeHw *hw = (MockIfeHw *)ctx;
    assert((off & 3u) == 0u && off < ELDEN_VFE_FULL_MMIO_BYTES);
    hw->vfe[off >> 2] = val;

    const uint32_t wm0 = VFEG4_RDI_WM(hw->is_lite, 0u);
    if (off == VFEG4_WM_IMAGE_ADDR(hw->is_lite, wm0) && hw->wm_addr_writes < 32u) {
        hw->aup_at_wm_write[hw->wm_addr_writes] = hw->aup_triggers;
        hw->wm_addr_history[hw->wm_addr_writes++] = val;
    }
}

static void mock_ife_delay(void *ctx, unsigned us)
{
    (void)ctx;
    (void)us;
}

static void inject_csid_ts(MockIfeHw *hw, uint8_t rdi, uint64_t sof_ts, uint64_t eof_ts)
{
    const uint32_t sof_off = CSID980_RDI_SOF_TS(hw->is_lite, rdi);
    const uint32_t eof_off = CSID980_RDI_EOF_TS(hw->is_lite, rdi);
    hw->csid[sof_off >> 2] = (uint32_t)(sof_ts & 0xffffffffu);
    hw->csid[(sof_off + 4u) >> 2] = (uint32_t)(sof_ts >> 32);
    hw->csid[eof_off >> 2] = (uint32_t)(eof_ts & 0xffffffffu);
    hw->csid[(eof_off + 4u) >> 2] = (uint32_t)(eof_ts >> 32);
}

static void test_ife_rdi_pingpong_and_overflow_recovery(void)
{
    /* 1. Stride & 256B alignment geometry checks. */
    assert(elden_cam_raw10_stride(4080u) == 5104u);
    assert(elden_cam_raw10_frame_bytes(4080u, 3072u) == 5104u * 3072u);
    assert((elden_cam_raw10_frame_bytes(4080u, 3072u) & 255u) == 0u);
    assert(elden_cam_raw10_stride(3264u) == 4080u);
    assert((elden_cam_raw10_frame_bytes(3264u, 2448u) & 255u) == 0u);
    assert(elden_cam_raw10_stride(1920u) == 2400u);
    assert(elden_cam_raw10_stride(1632u) == 2048u);
    assert(elden_cam_raw10_stride(64u) == 80u);
    assert(elden_cam_raw10_frame_bytes(64u, 48u) == 3840u);

    /* 2. Full CSID0 + VFE0 RDI0 (WM 23) bring-up & 6-frame ping-pong capture + overflow recovery. */
    MockIfeHw *hw = (MockIfeHw *)calloc(1u, sizeof(MockIfeHw));
    assert(hw != NULL);
    hw->is_lite = false;
    hw->csid[CSID980_HW_VERSION >> 2] = 0x90800000u;

    EldenCamIfeRdi ife;
    const EldenCamIfeIo io = { hw, mock_csid_rd, mock_csid_wr, mock_vfe_rd, mock_vfe_wr, mock_ife_delay };
    assert(elden_cam_ife_init(&ife, false, &io) == 0);
    assert(ife.csid_hw_version == 0x90800000u && hw->reset_count == 1u);

    /* Reject misaligned DMA buffer. */
    const EldenCamDmaBuf bad_buf = { 0x80000180ULL, 16u * 1024u * 1024u, 99u };
    assert(elden_cam_ife_queue_buf(&ife, &bad_buf) == -22);

    /* Queue 5 valid 256-byte aligned ping-pong ring buffers (2 active HW + 3 queued frames). */
    const uint32_t frame_sz = elden_cam_raw10_frame_bytes(4080u, 3072u);
    EldenCamDmaBuf bufs[5];
    for (uint32_t i = 0u; i < 5u; ++i) {
        bufs[i].iova = 0x10000000ULL + (uint64_t)i * 0x02000000ULL;
        bufs[i].size = frame_sz;
        bufs[i].cookie = i;
        assert(elden_cam_ife_queue_buf(&ife, &bufs[i]) == 0);
    }

    const EldenCamIfeStreamCfg cfg = {
        .csiphy_id = 3u,
        .rdi_index = 0u,
        .num_data_lanes = 4u,
        .lane_assign = 0x3210u,
        .csi2_dt = ELDEN_CSI2_DT_RAW10,
        .virtual_channel = 0u,
        .width = 4080u,
        .height = 3072u,
        .crop_enable = true,
        .crop_start_x = 0u,
        .crop_start_y = 0u,
    };
    assert(elden_cam_ife_start(&ife, &cfg) == 0);

    /* Verify exact CSID-980 & VFE-gen4 registers programmed. */
    const uint32_t rx0 = hw->csid[CSID980_CSI2_RX_CFG0(false) >> 2];
    assert((rx0 & 0x3u) == 3u); /* 4 lanes -> 3 */
    assert(((rx0 >> 4) & 0xffffu) == 0x3210u);
    assert(((rx0 >> 20) & 0xfu) == 4u); /* csiphy_id(3) + 1 */

    const uint32_t rdi_cfg0 = hw->csid[CSID980_RDI_CFG0(false, 0) >> 2];
    assert(((rdi_cfg0 >> 12) & 0xfu) == CSID980_DECODE_PAYLOAD_ONLY);
    assert(((rdi_cfg0 >> 16) & 0x3fu) == ELDEN_CSI2_DT_RAW10);
    assert((rdi_cfg0 & CSID980_RDI_CFG0_EN) != 0u);
    assert((hw->csid[CSID980_RDI_CFG1(false, 0) >> 2] &
            (CSID980_RDI_CFG1_PACKING_MIPI | CSID980_RDI_CFG1_H_CROP_EN | CSID980_RDI_CFG1_V_CROP_EN)) ==
           (CSID980_RDI_CFG1_PACKING_MIPI | CSID980_RDI_CFG1_H_CROP_EN | CSID980_RDI_CFG1_V_CROP_EN));
    assert(hw->csid[CSID980_RDI_CROP_H(false, 0) >> 2] == ((4079u << 16) | 0u));
    assert(hw->csid[CSID980_RDI_CROP_V(false, 0) >> 2] == ((3071u << 16) | 0u));

    const uint32_t wm23 = VFEG4_RDI_WM(false, 0);
    assert(wm23 == 23u);
    assert(hw->vfe[VFEG4_WM_FRAME_INCR(false, wm23) >> 2] == (frame_sz >> 8));
    assert(hw->vfe[VFEG4_WM_CFG(false, wm23) >> 2] == (VFEG4_WM_CFG_EN | VFEG4_WM_CFG_MODE));
    assert(hw->wm_addr_writes == 2u);
    assert(hw->wm_addr_history[0] == (uint32_t)(bufs[0].iova >> 8));
    assert(hw->wm_addr_history[1] == (uint32_t)(bufs[1].iova >> 8));
    /* Ping-pong priming MUST interleave AUP after buf[0] before buf[1] overwrites IMAGE_ADDR! */
    assert(hw->aup_at_wm_write[0] == 0u);
    assert(hw->aup_at_wm_write[1] >= 1u);
    assert(hw->aup_triggers >= 2u && hw->rup_triggers >= 2u);
    /* Software AUP/RUP shadow masks must be cleared immediately after RUP_SET (camss-csid-980.c). */
    assert(ife.aup_mask == 0u && ife.rup_mask == 0u);
    assert(hw->csid[CSID980_CSI2_RX_IRQ_MASK(false) >> 2] != 0u);

    /* Verify CSI2_RX IRQ status capture, clear, and diagnostic readback. */
    {
        EldenCamIfeIrqEvent rx_ev;
        hw->csid[CSID980_CSI2_RX_IRQ_STATUS(false) >> 2] = 0x00000105u;
        assert(elden_cam_ife_poll_irq(&ife, &rx_ev) == 0);
        assert(rx_ev.rx_status == 0x00000105u);
        assert(ife.rx_irq_seen == 0x00000105u);
        assert(hw->csid[CSID980_CSI2_RX_IRQ_STATUS(false) >> 2] == 0u);

        EldenCamIfeDiag diag;
        assert(elden_cam_ife_read_diag(&ife, &diag) == 0);
        assert(diag.rx_cfg0 == rx0);
        assert(diag.rdi_cfg0 == rdi_cfg0);
        assert(diag.rdi_ctrl == CSID980_RDI_CTRL_START_CMD);
        assert(diag.rx_irq_seen == 0x00000105u);
        assert(diag.wm_cfg == (VFEG4_WM_CFG_EN | VFEG4_WM_CFG_MODE));
        assert(diag.wm_addr == (uint32_t)(bufs[1].iova >> 8));
    }

    /* Simulate 4 clean frames (including coalesced EOF-before-new-SOF timestamp case on frame 2). */
    for (uint32_t f = 0u; f < 4u; ++f) {
        EldenCamIfeIrqEvent ev;
        if (f == 2u) {
            /* Coalesced IRQ: previous frame EOF (2900) < new SOF (3000), both arrive together! */
            inject_csid_ts(hw, 0u, 3000ULL, 2900ULL);
            hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_SOF | CSID980_RDI_IRQ_RUP_DONE;
            hw->csid[CSID980_BUF_DONE_IRQ_STATUS(false) >> 2] = CSID980_BUF_DONE_RDI_BIT(false, 0);
            assert(elden_cam_ife_poll_irq(&ife, &ev) == 0);
            assert(ev.sof && ev.buf_done && ev.rup_done);
            /* Complete the newly started frame too. */
            inject_csid_ts(hw, 0u, 3000ULL, 3900ULL);
            hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_EOF;
            hw->csid[CSID980_BUF_DONE_IRQ_STATUS(false) >> 2] = CSID980_BUF_DONE_RDI_BIT(false, 0);
            assert(elden_cam_ife_poll_irq(&ife, &ev) == 0);
            break;
        }
        inject_csid_ts(hw, 0u, (uint64_t)(f + 1u) * 1000ULL, (uint64_t)(f + 1u) * 1000ULL + 900ULL);
        hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_SOF | CSID980_RDI_IRQ_RUP_DONE;
        assert(elden_cam_ife_poll_irq(&ife, &ev) == 0);
        assert(ev.sof && !ev.buf_done);

        if (f < 1u) {
            hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_EOF;
            hw->csid[CSID980_BUF_DONE_IRQ_STATUS(false) >> 2] = CSID980_BUF_DONE_RDI_BIT(false, 0);
            assert(elden_cam_ife_poll_irq(&ife, &ev) == 0);
            assert(ev.buf_done && ev.eof);
        }
    }

    /* Drain completed frames & verify monotonically increasing sequence numbers 0, 1, 2. */
    EldenCamFrameDone done;
    for (uint32_t expected_seq = 0u; expected_seq < 3u; ++expected_seq) {
        assert(elden_cam_ife_dequeue_frame(&ife, &done) == 0);
        assert(!done.error && done.sequence == expected_seq);
        assert(done.buf.cookie == expected_seq);
        assert(elden_cam_ife_queue_buf(&ife, &done.buf) == 0);
    }
    assert(elden_cam_ife_dequeue_frame(&ife, &done) == -11); /* EAGAIN */

    /* Inject FIFO OVERFLOW error and verify detection + clean recovery + post-recovery capture! */
    EldenCamIfeIrqEvent oev;
    hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_FIFO_OVERFLOW;
    assert(elden_cam_ife_poll_irq(&ife, &oev) == -5);
    assert(oev.overflow && ife.overflows == 1u);

    const uint32_t resets_before = hw->reset_count;
    assert(elden_cam_ife_recover_overflow(&ife) == 0);
    assert(ife.recoveries == 1u && hw->reset_count == resets_before + 1u);
    assert(ife.streaming && ife.active_count == 2u);

    /* Capture one more frame cleanly after overflow recovery. */
    inject_csid_ts(hw, 0u, 8000ULL, 8900ULL);
    hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_SOF;
    assert(elden_cam_ife_poll_irq(&ife, &oev) == 0);
    hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_EOF;
    hw->csid[CSID980_BUF_DONE_IRQ_STATUS(false) >> 2] = CSID980_BUF_DONE_RDI_BIT(false, 0);
    assert(elden_cam_ife_poll_irq(&ife, &oev) == 0);
    assert(elden_cam_ife_dequeue_frame(&ife, &done) == 0);
    assert(!done.error && ife.frames_done == 4u);

    /* Clean stop teardown. */
    assert(elden_cam_ife_stop(&ife) == 0);
    assert(!ife.streaming);
    assert(hw->vfe[VFEG4_WM_CFG(false, wm23) >> 2] == 0u);
    assert(hw->csid[CSID980_RDI_CTRL(false, 0) >> 2] == 0u);
    assert((hw->csid[CSID980_RDI_CFG0(false, 0) >> 2] & CSID980_RDI_CFG0_EN) == 0u);
    assert(hw->csid[CSID980_CSI2_RX_IRQ_MASK(false) >> 2] == 0u);

    /* 2b. Underrun safety regression test (3-slot ring):
     *     When CPU holds 1 buffer (leaving pending == 0), every BUF_DONE during underrun MUST:
     *       - keep active_count == 2 (never starve HW),
     *       - program a valid non-CPU-held pool buffer address + trigger AUP (preventing
     *         VFE-gen4 WM_FRAME_INCR auto-increment overrun past buffer end),
     *       - resume normal delivery immediately once CPU returns the held buffer. */
    memset(hw, 0, sizeof(*hw));
    hw->is_lite = false;
    hw->csid[CSID980_HW_VERSION >> 2] = 0x90800000u;
    assert(elden_cam_ife_init(&ife, false, &io) == 0);
    for (uint32_t i = 0u; i < ELDEN_CAM_DMA_POOL_SLOTS; ++i) {
        bufs[i].size = frame_sz;
        assert(elden_cam_ife_queue_buf(&ife, &bufs[i]) == 0);
    }
    assert(elden_cam_ife_start(&ife, &cfg) == 0);
    assert(ife.active_count == 2u && ife.pending_count == 1u);

    /* Frame 0 completes cleanly -> bufs[0] delivered to CPU, bufs[2] armed into shadow, pending now 0. */
    {
        EldenCamIfeIrqEvent uev;
        inject_csid_ts(hw, 0u, 1000ULL, 1900ULL);
        hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_SOF;
        assert(elden_cam_ife_poll_irq(&ife, &uev) == 0);
        hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_EOF;
        hw->csid[CSID980_BUF_DONE_IRQ_STATUS(false) >> 2] = CSID980_BUF_DONE_RDI_BIT(false, 0);
        assert(elden_cam_ife_poll_irq(&ife, &uev) == 0);
    }
    EldenCamFrameDone held;
    assert(elden_cam_ife_dequeue_frame(&ife, &held) == 0);
    assert(!held.error && held.buf.cookie == 0u && ife.underruns == 0u);
    assert(ife.active_count == 2u && ife.pending_count == 0u);

    /* Now CPU stalls holding bufs[0] for 5 consecutive frames: every BUF_DONE must recycle
     * bufs[1]/bufs[2] and trigger AUP, NEVER touching bufs[0] and NEVER skipping AUP! */
    const uint32_t aup_before = hw->aup_triggers;
    const uint32_t wm_wr_before = hw->wm_addr_writes;
    for (uint32_t u = 0u; u < 5u; ++u) {
        EldenCamIfeIrqEvent uev;
        inject_csid_ts(hw, 0u, (uint64_t)(u + 2u) * 1000ULL, (uint64_t)(u + 2u) * 1000ULL + 900ULL);
        hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_SOF;
        assert(elden_cam_ife_poll_irq(&ife, &uev) == 0);
        hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_EOF;
        hw->csid[CSID980_BUF_DONE_IRQ_STATUS(false) >> 2] = CSID980_BUF_DONE_RDI_BIT(false, 0);
        assert(elden_cam_ife_poll_irq(&ife, &uev) == 0);
        assert(ife.active_count == 2u);
        assert(hw->aup_triggers == aup_before + u + 1u);
        assert(hw->wm_addr_writes == wm_wr_before + u + 1u);
        const uint32_t last_wm = hw->vfe[VFEG4_WM_IMAGE_ADDR(false, wm23) >> 2];
        assert(last_wm == (uint32_t)(bufs[1].iova >> 8) || last_wm == (uint32_t)(bufs[2].iova >> 8));
        assert(last_wm != (uint32_t)(held.buf.iova >> 8));
        assert(elden_cam_ife_dequeue_frame(&ife, &done) == -11); /* nothing delivered while underrun */
    }
    assert(ife.underruns == 5u);

    /* CPU returns held buffer -> next BUF_DONE resumes clean delivery immediately! */
    assert(elden_cam_ife_queue_buf(&ife, &held.buf) == 0);
    {
        EldenCamIfeIrqEvent uev;
        inject_csid_ts(hw, 0u, 9000ULL, 9900ULL);
        hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_SOF;
        assert(elden_cam_ife_poll_irq(&ife, &uev) == 0);
        hw->csid[CSID980_RDIN_IRQ_STATUS(false, 0) >> 2] = CSID980_RDI_IRQ_CAMIF_EOF;
        hw->csid[CSID980_BUF_DONE_IRQ_STATUS(false) >> 2] = CSID980_BUF_DONE_RDI_BIT(false, 0);
        assert(elden_cam_ife_poll_irq(&ife, &uev) == 0);
        assert(elden_cam_ife_dequeue_frame(&ife, &done) == 0);
        assert(!done.error && (done.buf.cookie == 1u || done.buf.cookie == 2u));
        assert(hw->vfe[VFEG4_WM_IMAGE_ADDR(false, wm23) >> 2] == (uint32_t)(held.buf.iova >> 8));
    }
    assert(elden_cam_ife_stop(&ife) == 0);

    /* 3. Lite CSID_LITE0 + VFE_LITE0 (WM 0) + VC > 3 (VC_MODE) & dt_id == (rdi & 3) verification. */
    memset(hw, 0, sizeof(*hw));
    hw->is_lite = true;
    hw->csid[CSID980_HW_VERSION >> 2] = 0x90800001u;
    assert(elden_cam_ife_init(&ife, true, &io) == 0);
    for (uint32_t i = 0u; i < 2u; ++i) {
        bufs[i].size = elden_cam_raw10_frame_bytes(3264u, 2448u);
        assert(elden_cam_ife_queue_buf(&ife, &bufs[i]) == 0);
    }
    const EldenCamIfeStreamCfg lite_cfg = {
        .csiphy_id = 4u,
        .rdi_index = 0u,
        .num_data_lanes = 4u,
        .lane_assign = 0x3210u,
        .csi2_dt = ELDEN_CSI2_DT_RAW10,
        .virtual_channel = 5u, /* > 3 triggers CSI2_RX_CFG1_VC_MODE */
        .width = 3264u,
        .height = 2448u,
        .crop_enable = false,
    };
    assert(elden_cam_ife_start(&ife, &lite_cfg) == 0);
    assert((hw->csid[CSID980_CSI2_RX_CFG1(true) >> 2] & CSID980_RX_CFG1_VC_MODE) != 0u);
    /* Verify RDI_CFG0 DT_ID (bits 28:27) uses rdi_index & 3 (0), NOT virtual_channel & 3 (1). */
    assert(((hw->csid[CSID980_RDI_CFG0(true, 0) >> 2] >> 27) & 0x3u) == 0u);
    assert(ife.aup_mask == 0u && ife.rup_mask == 0u);
    assert(hw->aup_at_wm_write[0] == 0u && hw->aup_at_wm_write[1] >= 1u);
    assert(VFEG4_RDI_WM(true, 0) == 0u);
    assert(hw->vfe[VFEG4_WM_CFG(true, 0) >> 2] == (VFEG4_WM_CFG_EN | VFEG4_WM_CFG_MODE));
    assert(elden_cam_ife_stop(&ife) == 0);

    free(hw);
}

/* ==================== Synthetic 64x48 RAW10 -> NV12 Color-Bar Tests ==================== */

static void ref_rgb_to_ycbcr(enum EldenCamColorMatrix m, int r, int g, int b,
                             int *y_out, int *cb_out, int *cr_out)
{
    if (m == EldenColorBt601Full) {
        *y_out  = ( 77 * r + 150 * g +  29 * b + 128) >> 8;
        *cb_out = ((-43 * r -  85 * g + 128 * b + 128) >> 8) + 128;
        *cr_out = ((128 * r - 107 * g -  21 * b + 128) >> 8) + 128;
    } else if (m == EldenColorBt601Limited) {
        *y_out  = (( 66 * r + 129 * g +  25 * b + 128) >> 8) + 16;
        *cb_out = ((-38 * r -  74 * g + 112 * b + 128) >> 8) + 128;
        *cr_out = ((112 * r -  94 * g -  18 * b + 128) >> 8) + 128;
    } else if (m == EldenColorBt709Full) {
        *y_out  = ( 54 * r + 183 * g +  19 * b + 128) >> 8;
        *cb_out = ((-29 * r -  99 * g + 128 * b + 128) >> 8) + 128;
        *cr_out = ((128 * r - 116 * g -  12 * b + 128) >> 8) + 128;
    } else {
        *y_out  = (( 47 * r + 157 * g +  16 * b + 128) >> 8) + 16;
        *cb_out = ((-26 * r -  87 * g + 112 * b + 128) >> 8) + 128;
        *cr_out = ((112 * r - 102 * g -  10 * b + 128) >> 8) + 128;
    }
}

static uint16_t u8_to_raw10(uint8_t c, uint16_t black_level)
{
    const uint32_t span = 1023u - (uint32_t)black_level;
    return (uint16_t)(black_level + ((uint32_t)c * span + 127u) / 255u);
}

static void verify_colorbar_pipeline(enum EldenCamBayerOrder bayer,
                                     enum EldenCamColorMatrix matrix,
                                     uint16_t black_level)
{
    /* 8 vertical SMPTE-like color bars across 64x48 (each bar = 8 pixels wide). */
    static const uint8_t kBars[8][3] = {
        { 255u, 255u, 255u }, /* White */
        { 255u, 255u,   0u }, /* Yellow */
        {   0u, 255u, 255u }, /* Cyan */
        {   0u, 255u,   0u }, /* Green */
        { 255u,   0u, 255u }, /* Magenta */
        { 255u,   0u,   0u }, /* Red */
        {   0u,   0u, 255u }, /* Blue */
        {   0u,   0u,   0u }, /* Black */
    };

    const uint32_t W = 64u, H = 48u;
    const uint32_t stride = elden_cam_raw10_stride(W);
    assert(stride == 80u);

    uint8_t raw10[48u * 80u];
    memset(raw10, 0, sizeof(raw10));

    for (uint32_t y = 0u; y < H; ++y) {
        uint16_t line[64];
        for (uint32_t x = 0u; x < W; ++x) {
            const uint32_t bar = x / 8u;
            const uint8_t r8 = kBars[bar][0];
            const uint8_t g8 = kBars[bar][1];
            const uint8_t b8 = kBars[bar][2];
            uint8_t sample8 = 0u;
            if (bayer == EldenBayerGRBG) {
                sample8 = ((y & 1u) == 0u) ? (((x & 1u) == 0u) ? g8 : r8)
                                           : (((x & 1u) == 0u) ? b8 : g8);
            } else { /* EldenBayerRGGB */
                sample8 = ((y & 1u) == 0u) ? (((x & 1u) == 0u) ? r8 : g8)
                                           : (((x & 1u) == 0u) ? g8 : b8);
            }
            line[x] = u8_to_raw10(sample8, black_level);
        }
        assert(elden_cam_raw10_pack_line(line, raw10 + y * stride, W) == 0);
    }

    /* Check Bayer stats show strong non-zero variance. */
    EldenCamBayerStats stats;
    assert(elden_cam_raw10_bayer_stats(raw10, W, H, stride, &stats) == 0);
    assert(stats.pixel_count == (uint64_t)W * H);
    assert(stats.min_val == black_level && stats.max_val == 1023u);
    assert(stats.variance_q8 > 10000ULL);

    /* Convert RAW10 -> NV12. */
    uint8_t nv12_y[48u * 64u];
    uint8_t nv12_uv[24u * 64u];
    assert(elden_cam_raw10_to_nv12(raw10, W, H, stride, bayer, matrix, black_level,
                                   nv12_y, W, nv12_uv, W) == 0);

    /* Verify interior pixel accuracy of ALL 8 bars (x = bar*8 + 2..5, y = 2..45). */
    for (uint32_t bar = 0u; bar < 8u; ++bar) {
        int exp_y = 0, exp_cb = 0, exp_cr = 0;
        ref_rgb_to_ycbcr(matrix, kBars[bar][0], kBars[bar][1], kBars[bar][2],
                         &exp_y, &exp_cb, &exp_cr);
        for (uint32_t y = 2u; y < H - 2u; y += 2u) {
            for (uint32_t x = bar * 8u + 2u; x < bar * 8u + 6u; x += 2u) {
                const int got_y  = nv12_y[y * W + x];
                const int got_cb = nv12_uv[(y / 2u) * W + x];
                const int got_cr = nv12_uv[(y / 2u) * W + x + 1u];
                assert(abs(got_y - exp_y) <= 1);
                assert(abs(got_cb - exp_cb) <= 1);
                assert(abs(got_cr - exp_cr) <= 1);
            }
        }
    }
}

static void test_raw10_pack_unpack_and_nv12_colorbars(void)
{
    /* 1. Bit-exact MIPI RAW10 pack -> unpack round-trip across ALL 1024 10-bit values (0..1023). */
    uint16_t src[1024], dst[1024];
    uint8_t packed[1024u * 5u / 4u];
    for (uint32_t i = 0u; i < 1024u; ++i) src[i] = (uint16_t)i;
    assert(elden_cam_raw10_pack_line(src, packed, 1024u) == 0);
    assert(elden_cam_raw10_unpack_line(packed, dst, 1024u) == 0);
    for (uint32_t i = 0u; i < 1024u; ++i) {
        assert(dst[i] == src[i]);
    }

    /* Flat zero buffer has variance == 0 and nonzero_count == 0. */
    uint8_t flat[48u * 80u];
    memset(flat, 0, sizeof(flat));
    EldenCamBayerStats flat_stats;
    assert(elden_cam_raw10_bayer_stats(flat, 64u, 48u, 80u, &flat_stats) == 0);
    assert(flat_stats.nonzero_count == 0ULL && flat_stats.variance_q8 == 0ULL);

    /* 2. Synthetic 64x48 GRBG (S5KJNS) & RGGB (GC08A8) color bars across BT.601 & BT.709 + pedestal 64. */
    verify_colorbar_pipeline(EldenBayerGRBG, EldenColorBt601Full, 0u);
    verify_colorbar_pipeline(EldenBayerRGGB, EldenColorBt601Full, 0u);
    verify_colorbar_pipeline(EldenBayerGRBG, EldenColorBt601Limited, 64u);
    verify_colorbar_pipeline(EldenBayerRGGB, EldenColorBt709Full, 64u);
    verify_colorbar_pipeline(EldenBayerGRBG, EldenColorBt709Limited, 64u);
}

/* ==================== 5. Persistent Boot-Reserved DMA Pool Tests ==================== */

typedef struct {
    uint32_t bytes;
    uint64_t iova;
    uint8_t *mem;
} MockContigBuf;

typedef struct {
    uint64_t next_iova;
    uint32_t max_allowed_bytes;
    uint32_t fail_after_allocs;
    uint32_t alloc_attempts;
    uint32_t live_allocs;
    uint32_t zero_cleans;
} MockDmaPoolCtx;

static int mock_dma_alloc(void *ctx, uint32_t slot_index, uint32_t bytes, void **handle_out,
                          uint8_t **virt_out, uint64_t *iova_out)
{
    MockDmaPoolCtx *m = (MockDmaPoolCtx *)ctx;
    m->alloc_attempts++;
    if (m->alloc_attempts > m->fail_after_allocs) return -12;
    if (m->max_allowed_bytes > 0u && bytes > m->max_allowed_bytes) return -12;

    MockContigBuf *b = (MockContigBuf *)malloc(sizeof(MockContigBuf));
    assert(b != NULL);
    /* Allocate a small sentinel-backed region in host tests to stay fast under ASan
     * while verifying full logical capacity accounting & zero-clean callbacks. */
    const uint32_t host_sz = (bytes > 65536u) ? 65536u : bytes;
    b->mem = (uint8_t *)malloc(host_sz);
    assert(b->mem != NULL);
    memset(b->mem, 0xCC, host_sz);
    b->bytes = bytes;
    if (slot_index < ELDEN_CAM_DMA_POOL_SLOTS) {
        b->iova = 0x10000000ULL + (uint64_t)slot_index * 0x02000000ULL;
    } else {
        b->iova = m->next_iova;
        m->next_iova += 0x02000000ULL;
    }
    m->live_allocs++;

    *handle_out = b;
    *virt_out = b->mem;
    *iova_out = b->iova;
    return 0;
}

static void mock_dma_free(void *ctx, uint32_t slot_index, void *handle)
{
    (void)slot_index;
    MockDmaPoolCtx *m = (MockDmaPoolCtx *)ctx;
    MockContigBuf *b = (MockContigBuf *)handle;
    assert(b != NULL);
    assert(m->live_allocs > 0u);
    m->live_allocs--;
    free(b->mem);
    free(b);
}

static void mock_dma_zero_clean(void *ctx, uint8_t *virt, uint32_t bytes)
{
    MockDmaPoolCtx *m = (MockDmaPoolCtx *)ctx;
    const uint32_t host_sz = (bytes > 65536u) ? 65536u : bytes;
    memset(virt, 0, host_sz);
    m->zero_cleans++;
}

static void test_dma_pool_boot_reserve_reuse_and_fallback(void)
{
    const uint32_t rear_bytes = elden_cam_raw10_frame_bytes(4080u, 3072u);
    const uint32_t front_bytes = elden_cam_raw10_frame_bytes(3264u, 2448u);
    assert(rear_bytes == 15679488u);  /* 3828 x 4 KiB pages = 14.95 MiB */
    assert(front_bytes == 9987840u);  /* 9.53 MiB */
    assert(elden_cam_dma_pool_max_frame_bytes() == rear_bytes);

    /* 1. Boot reservation (3 isolated SMMU slots) + 20 alternating Rear/Front cycles, 0 runtime allocs. */
    MockDmaPoolCtx ctx = {
        .next_iova = 0x20000000ULL,
        .max_allowed_bytes = 0u,
        .fail_after_allocs = 100u,
    };
    EldenCamDmaPoolOps ops = {
        .ctx = &ctx,
        .alloc_slot = mock_dma_alloc,
        .free_slot = mock_dma_free,
        .prepare_zero_clean = mock_dma_zero_clean,
    };
    EldenCamDmaPool pool;
    elden_cam_dma_pool_init(&pool, 0u);
    assert(pool.slot_target_bytes == rear_bytes);
    assert(elden_cam_dma_pool_reserve(&pool, &ops) == 0);
    assert(pool.alloc_calls == ELDEN_CAM_DMA_POOL_SLOTS);
    assert(ctx.live_allocs == ELDEN_CAM_DMA_POOL_SLOTS);
    /* Second reserve call must be a clean idempotent no-op. */
    assert(elden_cam_dma_pool_reserve(&pool, &ops) == 0);
    assert(pool.alloc_calls == ELDEN_CAM_DMA_POOL_SLOTS);

    const uint64_t boot_iova0 = pool.slots[0].iova;
    const uint64_t boot_iova1 = pool.slots[1].iova;
    const uint64_t boot_iova2 = pool.slots[2].iova;
    assert(boot_iova0 == 0x10000000ULL && boot_iova1 == 0x12000000ULL && boot_iova2 == 0x14000000ULL);

    for (uint32_t iter = 0u; iter < 20u; ++iter) {
        const uint32_t req_bytes = ((iter & 1u) == 0u) ? rear_bytes : front_bytes;
        EldenCamDmaLease lease;
        assert(elden_cam_dma_pool_acquire(&pool, &ops, req_bytes, &lease) == 0);
        assert(lease.active && lease.count == ELDEN_CAM_DMA_POOL_SLOTS);
        assert(lease.buf[0].iova == boot_iova0 && lease.buf[1].iova == boot_iova1 && lease.buf[2].iova == boot_iova2);
        for (uint32_t s = 0u; s < ELDEN_CAM_DMA_POOL_SLOTS; ++s) {
            assert(lease.buf[s].size == req_bytes && lease.buf[s].cookie == s);
            assert(!lease.ephemeral[s]);
            /* Verify prepare_zero_clean wiped previous frame's sentinel bytes. */
            assert(lease.virt[s][0] == 0u && lease.virt[s][4095] == 0u);
            memset(lease.virt[s], (int)(0xA0u + s), 4096u);
        }
        elden_cam_dma_pool_release(&pool, &ops, &lease);
        assert(!lease.active);
        /* Double release must be a safe no-op. */
        elden_cam_dma_pool_release(&pool, &ops, &lease);
        /* Persistent slots remain allocated (retained, never freed on close). */
        assert(ctx.live_allocs == ELDEN_CAM_DMA_POOL_SLOTS);
    }
    assert(pool.alloc_calls == ELDEN_CAM_DMA_POOL_SLOTS); /* ZERO runtime allocs! */
    assert(pool.fallback_allocs == 0u && pool.fallback_frees == 0u);
    assert(pool.reuse_hits == 20u * ELDEN_CAM_DMA_POOL_SLOTS);
    assert(ctx.zero_cleans == 20u * ELDEN_CAM_DMA_POOL_SLOTS);

    /* Invalid arguments must fail cleanly without leaking or corrupting pool state. */
    EldenCamDmaLease bad_lease;
    assert(elden_cam_dma_pool_acquire(&pool, &ops, 0u, &bad_lease) == -22);
    assert(elden_cam_dma_pool_acquire(&pool, &ops, 123u, &bad_lease) == -22); /* unaligned */
    assert(elden_cam_dma_pool_acquire(NULL, &ops, rear_bytes, &bad_lease) == -22);

    elden_cam_dma_pool_destroy(&pool, &ops);
    assert(ctx.live_allocs == 0u);

    /* 2. Boot reserve failure -> runtime fallback promotes persistent pool on first open. */
    MockDmaPoolCtx fb_ctx = {
        .next_iova = 0x20000000ULL,
        .max_allowed_bytes = 0u,
        .fail_after_allocs = 0u, /* fail during boot */
    };
    EldenCamDmaPoolOps fb_ops = {
        .ctx = &fb_ctx,
        .alloc_slot = mock_dma_alloc,
        .free_slot = mock_dma_free,
        .prepare_zero_clean = mock_dma_zero_clean,
    };
    EldenCamDmaPool fb_pool;
    elden_cam_dma_pool_init(&fb_pool, rear_bytes);
    assert(elden_cam_dma_pool_reserve(&fb_pool, &fb_ops) == -12);
    assert(fb_ctx.live_allocs == 0u);

    fb_ctx.fail_after_allocs = 100u; /* memory available on open */
    EldenCamDmaLease fb_lease;
    assert(elden_cam_dma_pool_acquire(&fb_pool, &fb_ops, front_bytes, &fb_lease) == 0);
    for (uint32_t s = 0u; s < ELDEN_CAM_DMA_POOL_SLOTS; ++s) {
        assert(!fb_lease.ephemeral[s]); /* promoted to persistent max-size */
        assert(fb_pool.slots[s].capacity == rear_bytes);
    }
    assert(fb_pool.fallback_allocs == ELDEN_CAM_DMA_POOL_SLOTS &&
           fb_ctx.live_allocs == ELDEN_CAM_DMA_POOL_SLOTS);
    elden_cam_dma_pool_release(&fb_pool, &fb_ops, &fb_lease);

    /* Next Rear open hits the newly promoted slots with 0 extra allocs! */
    assert(elden_cam_dma_pool_acquire(&fb_pool, &fb_ops, rear_bytes, &fb_lease) == 0);
    assert(fb_pool.alloc_calls == ELDEN_CAM_DMA_POOL_SLOTS &&
           fb_pool.reuse_hits == ELDEN_CAM_DMA_POOL_SLOTS);
    elden_cam_dma_pool_release(&fb_pool, &fb_ops, &fb_lease);
    elden_cam_dma_pool_destroy(&fb_pool, &fb_ops);
    assert(fb_ctx.live_allocs == 0u);

    /* 3. Fragmentation fallback: 15 MiB fails, Front 9.99 MiB succeeds as ephemeral & frees on close. */
    MockDmaPoolCtx frag_ctx = {
        .next_iova = 0x20000000ULL,
        .max_allowed_bytes = 10485760u, /* 10 MiB cap: rejects Rear 15 MiB, allows Front 9.99 MiB */
        .fail_after_allocs = 100u,
    };
    EldenCamDmaPoolOps frag_ops = {
        .ctx = &frag_ctx,
        .alloc_slot = mock_dma_alloc,
        .free_slot = mock_dma_free,
        .prepare_zero_clean = mock_dma_zero_clean,
    };
    EldenCamDmaPool frag_pool;
    elden_cam_dma_pool_init(&frag_pool, rear_bytes);
    assert(elden_cam_dma_pool_reserve(&frag_pool, &frag_ops) == -12);
    assert(frag_ctx.live_allocs == 0u);

    EldenCamDmaLease eph_lease;
    assert(elden_cam_dma_pool_acquire(&frag_pool, &frag_ops, front_bytes, &eph_lease) == 0);
    for (uint32_t s = 0u; s < ELDEN_CAM_DMA_POOL_SLOTS; ++s) assert(eph_lease.ephemeral[s]);
    assert(frag_ctx.live_allocs == ELDEN_CAM_DMA_POOL_SLOTS &&
           frag_pool.fallback_allocs == ELDEN_CAM_DMA_POOL_SLOTS);
    elden_cam_dma_pool_release(&frag_pool, &frag_ops, &eph_lease);
    assert(frag_ctx.live_allocs == 0u && frag_pool.fallback_frees == ELDEN_CAM_DMA_POOL_SLOTS);

    /* 4. Partial slot-1 failure unwinds slot 0 cleanly (no stuck in_use, no leak). */
    MockDmaPoolCtx part_ctx = {
        .next_iova = 0x20000000ULL,
        .max_allowed_bytes = 0u,
        .fail_after_allocs = 1u, /* only slot 0 succeeds during boot reserve */
    };
    EldenCamDmaPoolOps part_ops = {
        .ctx = &part_ctx,
        .alloc_slot = mock_dma_alloc,
        .free_slot = mock_dma_free,
        .prepare_zero_clean = mock_dma_zero_clean,
    };
    EldenCamDmaPool part_pool;
    elden_cam_dma_pool_init(&part_pool, rear_bytes);
    assert(elden_cam_dma_pool_reserve(&part_pool, &part_ops) == -12);
    assert(part_pool.slots[0].valid && !part_pool.slots[1].valid && !part_pool.slots[2].valid);
    assert(part_ctx.live_allocs == 1u);

    EldenCamDmaLease fail_lease;
    assert(elden_cam_dma_pool_acquire(&part_pool, &part_ops, rear_bytes, &fail_lease) == -12);
    assert(!fail_lease.active);
    assert(!part_pool.slots[0].in_use); /* slot 0 cleanly unwound! */
    assert(part_ctx.live_allocs == 1u);

    /* Once memory frees up, slot 0 is reused and slots 1..2 promote cleanly. */
    part_ctx.fail_after_allocs = 100u;
    assert(elden_cam_dma_pool_acquire(&part_pool, &part_ops, rear_bytes, &fail_lease) == 0);
    assert(part_pool.slots[0].valid && part_pool.slots[1].valid && part_pool.slots[2].valid);
    elden_cam_dma_pool_release(&part_pool, &part_ops, &fail_lease);
    elden_cam_dma_pool_destroy(&part_pool, &part_ops);
    assert(part_ctx.live_allocs == 0u);
}

/* ==================== Test 6: 2x2 Full-FOV RAW10 -> R10G10B10 & Metering ==================== */

static void fill_bayer_2x2_pixel(uint16_t *r0, uint16_t *r1, uint32_t bx,
                                 enum EldenCamBayerOrder bayer,
                                 uint16_t r, uint16_t gr, uint16_t gb, uint16_t b)
{
    switch (bayer) {
    case EldenBayerGRBG:
        r0[bx] = gr; r0[bx + 1u] = r;
        r1[bx] = b;  r1[bx + 1u] = gb;
        break;
    case EldenBayerRGGB:
        r0[bx] = r;  r0[bx + 1u] = gr;
        r1[bx] = gb; r1[bx + 1u] = b;
        break;
    case EldenBayerGBRG:
        r0[bx] = gb; r0[bx + 1u] = b;
        r1[bx] = r;  r1[bx + 1u] = gr;
        break;
    case EldenBayerBGGR:
        r0[bx] = b;  r0[bx + 1u] = gb;
        r1[bx] = gr; r1[bx + 1u] = r;
        break;
    }
}

static void test_raw10_to_rgb10_2x2_all_bayer_and_metering(void)
{
    const uint32_t sw = 64u, sh = 48u;
    const uint32_t ow = sw >> 1, oh = sh >> 1;
    const uint32_t stride = elden_cam_raw10_stride(sw);
    uint8_t *raw = (uint8_t *)calloc((size_t)sh * stride, 1u);
    uint16_t *line0 = (uint16_t *)calloc(sw, sizeof(uint16_t));
    uint16_t *line1 = (uint16_t *)calloc(sw, sizeof(uint16_t));
    uint32_t *rgb10 = (uint32_t *)calloc((size_t)ow * oh, sizeof(uint32_t));
    assert(raw && line0 && line1 && rgb10);

    /* 1. Color-bar verification for ALL 4 Bayer phases (GRBG rear S5KJNS, RGGB front GC08A8, GBRG, BGGR).
     * Verifies zero R/B swap and exact (Gr + Gb + 1) >> 1 green rounding. */
    const uint16_t bar_r[4]  = { 820u, 110u,  95u, 420u };
    const uint16_t bar_gr[4] = { 121u, 781u, 141u, 421u };
    const uint16_t bar_gb[4] = { 120u, 780u, 140u, 420u };
    const uint16_t bar_b[4]  = {  90u, 130u, 860u, 420u };

    const enum EldenCamBayerOrder orders[4] = {
        EldenBayerGRBG, EldenBayerRGGB, EldenBayerGBRG, EldenBayerBGGR,
    };
    for (unsigned oi = 0u; oi < 4u; ++oi) {
        for (uint32_t oy = 0u; oy < oh; ++oy) {
            for (uint32_t ox = 0u; ox < ow; ++ox) {
                const uint32_t bar = ox / (ow / 4u);
                fill_bayer_2x2_pixel(line0, line1, ox * 2u, orders[oi],
                                     bar_r[bar], bar_gr[bar], bar_gb[bar], bar_b[bar]);
            }
            assert(elden_cam_raw10_pack_line(line0, raw + (size_t)(oy * 2u) * stride, sw) == 0);
            assert(elden_cam_raw10_pack_line(line1, raw + (size_t)(oy * 2u + 1u) * stride, sw) == 0);
        }

        EldenCamRaw2x2Stats st;
        memset(&st, 0, sizeof(st));
        assert(elden_cam_raw10_to_rgb10_2x2(raw, sw, sh, stride, orders[oi], rgb10, &st) == 0);

        for (uint32_t oy = 0u; oy < oh; ++oy) {
            for (uint32_t ox = 0u; ox < ow; ++ox) {
                const uint32_t bar = ox / (ow / 4u);
                const uint32_t p = rgb10[(size_t)oy * ow + ox];
                const uint32_t r = (p >> 20) & 0x3ffu;
                const uint32_t g = (p >> 10) & 0x3ffu;
                const uint32_t b = p & 0x3ffu;
                const uint32_t exp_g = ((uint32_t)bar_gr[bar] + (uint32_t)bar_gb[bar] + 1u) >> 1;
                assert(r == bar_r[bar]);
                assert(g == exp_g);
                assert(b == bar_b[bar]);
            }
        }
        assert(st.bayer_min == 121u);
        assert(st.bayer_max == 781u);
        assert(st.clip_permille == 0u);
    }

    /* 2. Center-50% 3x weighted metering & >960 DN highlight-clip permille verification. */
    for (uint32_t oy = 0u; oy < oh; ++oy) {
        const bool in_cy = (oy >= (oh >> 2) && oy < (oh - (oh >> 2)));
        for (uint32_t ox = 0u; ox < ow; ++ox) {
            const bool in_cx = (ox >= (ow >> 2) && ox < (ow - (ow >> 2)));
            const uint16_t v = (in_cy && in_cx) ? 500u : 100u;
            fill_bayer_2x2_pixel(line0, line1, ox * 2u, EldenBayerGRBG, v, v, v, v);
        }
        assert(elden_cam_raw10_pack_line(line0, raw + (size_t)(oy * 2u) * stride, sw) == 0);
        assert(elden_cam_raw10_pack_line(line1, raw + (size_t)(oy * 2u + 1u) * stride, sw) == 0);
    }
    EldenCamRaw2x2Stats wstats;
    assert(elden_cam_raw10_to_rgb10_2x2(raw, sw, sh, stride, EldenBayerGRBG, rgb10, &wstats) == 0);
    /* Outer = 576 px @ 100, center = 192 px @ 500:
     * unweighted mean = (576*100 + 192*500) / 768 = 200
     * 3x center weighted mean = (576*100 + 192*3*500) / (576 + 192*3) = 300. */
    assert(wstats.bayer_min == 100u && wstats.bayer_max == 500u);
    assert(wstats.mean_g == 200u);
    assert(wstats.weighted_mean_g == 300u);
    assert(wstats.clip_permille == 0u);

    /* Inject 32 pixels with R=961 (>960 -> clipped) and 16 pixels at exact 960 (not clipped). */
    for (uint32_t oy = 0u; oy < 2u; ++oy) {
        for (uint32_t ox = 0u; ox < ow; ++ox) {
            if (oy == 0u) {
                fill_bayer_2x2_pixel(line0, line1, ox * 2u, EldenBayerGRBG, 961u, 200u, 200u, 200u);
            } else if (ox < 16u) {
                fill_bayer_2x2_pixel(line0, line1, ox * 2u, EldenBayerGRBG, 960u, 960u, 960u, 960u);
            } else {
                fill_bayer_2x2_pixel(line0, line1, ox * 2u, EldenBayerGRBG, 100u, 100u, 100u, 100u);
            }
        }
        assert(elden_cam_raw10_pack_line(line0, raw + (size_t)(oy * 2u) * stride, sw) == 0);
        assert(elden_cam_raw10_pack_line(line1, raw + (size_t)(oy * 2u + 1u) * stride, sw) == 0);
    }
    assert(elden_cam_raw10_to_rgb10_2x2(raw, sw, sh, stride, EldenBayerGRBG, rgb10, &wstats) == 0);
    /* 32 / 768 * 1000 = 41 permille (4.1%). */
    assert(wstats.clip_permille == 41u);

    /* 3. Invalid argument guards. */
    assert(elden_cam_raw10_to_rgb10_2x2(NULL, sw, sh, stride, EldenBayerGRBG, rgb10, &wstats) == -22);
    assert(elden_cam_raw10_to_rgb10_2x2(raw, sw, sh, stride, EldenBayerGRBG, NULL, &wstats) == -22);
    assert(elden_cam_raw10_to_rgb10_2x2(raw, 62u, sh, stride, EldenBayerGRBG, rgb10, &wstats) == -22);
    assert(elden_cam_raw10_to_rgb10_2x2(raw, sw, 47u, stride, EldenBayerGRBG, rgb10, &wstats) == -22);
    assert(elden_cam_raw10_to_rgb10_2x2(raw, sw, sh, stride - 16u, EldenBayerGRBG, rgb10, &wstats) == -22);
    assert(elden_cam_raw10_to_rgb10_2x2(raw, sw, sh, stride, (enum EldenCamBayerOrder)99, rgb10, &wstats) == -22);

    free(rgb10);
    free(line1);
    free(line0);
    free(raw);
}

/* ==================== Test 7: 50/60 Hz Anti-Flicker & Highlight-Clip-Guard AE ==================== */

static void test_antiflicker_ae_and_highlight_clip_guard(void)
{
    const EldenCamModeDesc *modes[2] = {
        elden_cam_mode_get(EldenCamModeS5kjns4080x3072),
        elden_cam_mode_get(EldenCamModeGc08a8_3264x2448),
    };
    assert(modes[0] && modes[1]);

    for (unsigned mi = 0u; mi < 2u; ++mi) {
        const EldenCamModeDesc *m = modes[mi];
        const uint32_t max_exp = m->vts - m->exposure_margin;
        const uint32_t band50 = (uint32_t)(((uint64_t)m->pixel_rate_hz + (50ULL * m->hts)) / (100ULL * (uint64_t)m->hts));
        const uint32_t band60 = (uint32_t)(((uint64_t)m->pixel_rate_hz + (60ULL * m->hts)) / (120ULL * (uint64_t)m->hts));
        assert(band50 > 100u && band50 < max_exp);
        assert(band60 > 100u && band60 < band50);

        /* 1. 50 Hz snapping when exp > 1 half-period (even inside luma deadband!) with gain EV comp. */
        const uint32_t unsnapped = band50 + band50 / 3u;
        const uint32_t base_gain = m->gain_min * 4u;
        const uint64_t orig_prod = (uint64_t)unsnapped * (uint64_t)base_gain;
        EldenCamAeResult r50 = elden_cam_ae_compute_next(m, 260u, 0u, 50u, unsnapped, base_gain);
        assert(r50.changed);
        assert((r50.next_exp % band50) == 0u);
        assert(r50.next_exp >= band50 && r50.next_exp <= max_exp);
        const uint64_t prod50 = (uint64_t)r50.next_exp * (uint64_t)r50.next_gain;
        const uint64_t err50 = (prod50 > orig_prod) ? (prod50 - orig_prod) : (orig_prod - prod50);
        assert(err50 * 100ULL <= orig_prod * 2ULL); /* <= 2% EV error after snapping */

        /* Once snapped and inside deadband, next step is stable (changed == false). */
        EldenCamAeResult r50_hold = elden_cam_ae_compute_next(m, 260u, 0u, 50u, r50.next_exp, r50.next_gain);
        assert(!r50_hold.changed);

        /* 2. 60 Hz snapping when exp > 8.333 ms with gain EV compensation. */
        const uint32_t unsnapped60 = band60 * 2u + band60 / 4u;
        const uint64_t orig60 = (uint64_t)unsnapped60 * (uint64_t)base_gain;
        EldenCamAeResult r60 = elden_cam_ae_compute_next(m, 260u, 0u, 60u, unsnapped60, base_gain);
        assert(r60.changed);
        assert((r60.next_exp % band60) == 0u);
        const uint64_t prod60 = (uint64_t)r60.next_exp * (uint64_t)r60.next_gain;
        const uint64_t err60 = (prod60 > orig60) ? (prod60 - orig60) : (orig60 - prod60);
        assert(err60 * 100ULL <= orig60 * 2ULL);

        /* 3. flicker_hz == 0 disables snapping: holds steady inside deadband and steps freely outside. */
        EldenCamAeResult r0_hold = elden_cam_ae_compute_next(m, 260u, 0u, 0u, unsnapped, base_gain);
        assert(!r0_hold.changed);
        EldenCamAeResult r0_step = elden_cam_ae_compute_next(m, 420u, 0u, 0u, unsnapped, m->gain_min);
        assert(r0_step.changed && r0_step.next_exp < unsnapped);

        /* 4. Bright daylight scene (< 1 half-period) is NOT snapped to band_lines. */
        const uint32_t short_exp = band50 / 3u;
        EldenCamAeResult r_bright = elden_cam_ae_compute_next(m, 400u, 0u, 50u, short_exp, m->gain_min);
        assert(r_bright.changed && r_bright.next_exp < short_exp && r_bright.next_exp >= m->exposure_min);

        /* 5. Highlight-clip guard pulls exposure down when >2% pixels exceed 960 DN:
         *    (a) inside normal luma deadband (mean=260, clip=30 permille)
         *    (b) dark room + bright QR screen (mean=130 would lift, clip=50 MUST override downward!) */
        const uint32_t snapped_exp = band50 * 2u;
        const uint64_t snap_prod = (uint64_t)snapped_exp * (uint64_t)base_gain;
        EldenCamAeResult r_clip_db = elden_cam_ae_compute_next(m, 260u, 30u, 50u, snapped_exp, base_gain);
        assert(r_clip_db.changed);
        assert((uint64_t)r_clip_db.next_exp * r_clip_db.next_gain < snap_prod);

        EldenCamAeResult r_clip_qr = elden_cam_ae_compute_next(m, 130u, 50u, 50u, snapped_exp, base_gain);
        assert(r_clip_qr.changed);
        assert((uint64_t)r_clip_qr.next_exp * r_clip_qr.next_gain < snap_prod);

        EldenCamAeResult r_clip_hi = elden_cam_ae_compute_next(m, 260u, 150u, 50u, snapped_exp, base_gain);
        assert(r_clip_hi.changed);
        assert((uint64_t)r_clip_hi.next_exp * r_clip_hi.next_gain <
               (uint64_t)r_clip_db.next_exp * r_clip_db.next_gain);

        /* 6. Anti-oscillation hysteresis: mean < 215 with clip in (15..20] holds steady instead of pumping. */
        EldenCamAeResult r_hyst = elden_cam_ae_compute_next(m, 180u, 18u, 50u, snapped_exp, base_gain);
        assert(!r_hyst.changed);

        /* 7. Pitch-black scene (mean <= ped + 32) is NOT crushed by stray hot-pixel clipping. */
        EldenCamAeResult r_dark = elden_cam_ae_compute_next(m, m->black_level_10b + 10u, 25u, 50u,
                                                            band50, m->gain_min);
        assert(r_dark.changed);
        assert((uint64_t)r_dark.next_exp * r_dark.next_gain > (uint64_t)band50 * m->gain_min);
    }

    /* Invalid inputs return safe no-op. */
    EldenCamAeResult r_bad = elden_cam_ae_compute_next(NULL, 200u, 0u, 50u, 1000u, 64u);
    assert(!r_bad.changed);
}

int main(void)
{
    RUN_TEST(test_sensor_modes_s5kjns_and_gc08a8);
    RUN_TEST(test_csiphy_sm8750_v240);
    RUN_TEST(test_ife_rdi_pingpong_and_overflow_recovery);
    RUN_TEST(test_raw10_pack_unpack_and_nv12_colorbars);
    RUN_TEST(test_dma_pool_boot_reserve_reuse_and_fallback);
    RUN_TEST(test_raw10_to_rgb10_2x2_all_bayer_and_metering);
    RUN_TEST(test_antiflicker_ae_and_highlight_clip_guard);
    printf("ALL %d PHASE 2 HOST TESTS PASSED (ASan + UBSan clean)\n", g_passed);
    return 0;
}

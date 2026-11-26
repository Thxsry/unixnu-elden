/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for Phase 1 + Phase 2 Built-in Dual Analog Microphones (WCD9395 + SoundWire2 +
 * LPASS TX/VA Macro + LPI TLMM single-reg slew + RPMh DRV2 rails + AudioReach TX + MicStats). */
#include "EldenWcd9395.h"
#include "EldenAudioReach.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* ---------------- Mock SM8750 cmd-db + APPS RSC DRV2 + LPI/VA/TX + SWR2 + WCD9395 ---------------- */

struct MockWcdHw {
    uint8_t  cmddb[1024];
    uint32_t rsc_regs[0x2000 / 4];
    uint32_t rst_cfg;
    uint32_t rst_io;
    int      rst_low_seen;
    int      rst_high_seen;
    uint32_t lpi_cfg[24];
    uint32_t va_regs[0x200 / 4];
    uint32_t tx_regs[0x600 / 4];
    uint32_t swr_regs[0x5100 / 4];

    /* Simulated WCD9395 slave register space (0x0000..0x35ff) behind SoundWire2 FIFO. */
    uint8_t  wcd_regs[0x3600];
    uint32_t rd_fifo_val;
    bool     rd_fifo_valid;
    bool     inject_swr_timeout;
    bool     inject_link_timeout;
    bool     inject_rsc_busy;

    int      rpmh_locked;
    int      rpmh_txn_count;
    uint32_t rpmh_addrs[16];
    uint32_t rpmh_datas[16];
    unsigned rpmh_cmd_count;
    unsigned swr_wr_ops;
    unsigned swr_rd_ops;
    unsigned swr_bcast_ops;
    unsigned dp1_prep_polls;
    bool     dp1_hctrl_written;
    bool     vol_written_before_clk;
    bool     sec2_saw_change;
    bool     sec2_saw_zero_gate;
};

static void mock_wcd_setup_cmddb(struct MockWcdHw *m, const char *bob_name)
{
    memset(m->cmddb, 0, sizeof(m->cmddb));
    wr_le32(m->cmddb + 4, 0x0c0330dbu); /* magic */
    /* Slave header 0 at +8: slv_id=4 (VRM), header_offset=0 (table at 144), data_offset=128, cnt=2 */
    wr_le16(m->cmddb + 8 + 0, 4u);
    wr_le16(m->cmddb + 8 + 2, 0u);
    wr_le16(m->cmddb + 8 + 4, 128u);
    wr_le16(m->cmddb + 8 + 6, 2u);
    /* Entry 0 at 144: "ldob15" -> VRM addr 0x00040100 */
    memcpy(m->cmddb + 144, "ldob15", 6);
    wr_le32(m->cmddb + 144 + 16, 0x00040100u);
    /* Entry 1 at 144 + 24: bob_name -> VRM addr 0x00040200 */
    if (bob_name) {
        size_t n = strlen(bob_name);
        if (n > 8) n = 8;
        memcpy(m->cmddb + 144 + 24, bob_name, n);
        wr_le32(m->cmddb + 144 + 24 + 16, 0x00040200u);
    }
}

static void mock_wcd_init(struct MockWcdHw *m, const char *bob_name)
{
    memset(m, 0, sizeof(*m));
    mock_wcd_setup_cmddb(m, bob_name);
    /* APPS RSC DRV2 v3: major=3 at [23:16], NTCS(DRV2)=3 at [17:12], NCMD=16 at [31:27] */
    m->rsc_regs[0x00 / 4] = (3u << 16);
    m->rsc_regs[0x0c / 4] = (16u << 27) | (3u << 12);
    /* Active TCS 0..2 status = 1 (idle) at base + 0x28 */
    for (unsigned s = 0; s < 3u; ++s) {
        m->rsc_regs[(0x0d00u + s * 0x02a0u + 0x28u) / 4] = 1u;
    }
    /* SoundWire2 v2.1.0 HW version */
    m->swr_regs[ELDEN_SWRM_HW_VERSION / 4] = 0x02010000u;
    /* Enumerated slave 1 ID */
    m->swr_regs[ELDEN_SWRM_ENUM_DEV_ID1(1) / 4] = 0x0217010eu;
    m->swr_regs[ELDEN_SWRM_ENUM_DEV_ID2(1) / 4] = 0x0003u;
    /* WCD9395 defaults */
    m->wcd_regs[ELDEN_WCD_REG_SCP_DEVID0] = 0x50u;
    m->wcd_regs[ELDEN_WCD_REG_SCP_DEVID1] = 0x51u;
    m->wcd_regs[ELDEN_WCD_REG_CHIP_ID0] = 0x00u;
    m->wcd_regs[ELDEN_WCD_REG_CHIP_ID1] = 0x01u;
    m->wcd_regs[ELDEN_WCD_REG_EFUSE_REG_0] = 0x0bu;
    m->wcd_regs[ELDEN_WCD_REG_ANA_TX_CH1] = 0x20u;
    m->wcd_regs[ELDEN_WCD_REG_CDC_AMIC_CTL] = 0x0fu;
}

static uint32_t mock_wcd_rd(void *ctx, enum EldenWcdWin win, uint32_t off)
{
    struct MockWcdHw *m = (struct MockWcdHw *)ctx;
    switch (win) {
    case EldenWcdWinCmdDb:
        return (off + 4u <= sizeof(m->cmddb)) ? rd_le32(m->cmddb + off) : 0u;
    case EldenWcdWinRsc:
        if (m->inject_rsc_busy && off >= 0x0d00u && ((off - 0x0d00u) % 0x02a0u) == 0x28u) return 0u;
        return (off < sizeof(m->rsc_regs)) ? m->rsc_regs[off / 4] : 0u;
    case EldenWcdWinResetPin:
        return (off == 0u) ? m->rst_cfg : (off == 4u ? m->rst_io : 0u);
    case EldenWcdWinLpi: {
        uint32_t pin = off / 0x1000u;
        return (pin < 24u && (off & 0xfffu) == 0u) ? m->lpi_cfg[pin] : 0u;
    }
    case EldenWcdWinVa:
        return (off < sizeof(m->va_regs)) ? m->va_regs[off / 4] : 0u;
    case EldenWcdWinTx:
        return (off < sizeof(m->tx_regs)) ? m->tx_regs[off / 4] : 0u;
    case EldenWcdWinSwr2:
        if (off == ELDEN_SWRM_LINK_STATUS) {
            return m->inject_link_timeout ? 0u : m->swr_regs[off / 4];
        }
        if (off == ELDEN_SWRM_FIFO_STATUS) {
            return (m->rd_fifo_valid && !m->inject_swr_timeout) ? (1u << 16) : 0u;
        }
        if (off == ELDEN_SWRM_RD_FIFO) {
            m->rd_fifo_valid = false;
            return m->rd_fifo_val;
        }
        return (off < sizeof(m->swr_regs)) ? m->swr_regs[off / 4] : 0u;
    default:
        return UINT32_MAX;
    }
}

static void mock_wcd_wr(void *ctx, enum EldenWcdWin win, uint32_t off, uint32_t val)
{
    struct MockWcdHw *m = (struct MockWcdHw *)ctx;
    switch (win) {
    case EldenWcdWinRsc:
        assert(m->rpmh_locked == 1);
        if (off < sizeof(m->rsc_regs)) {
            m->rsc_regs[off / 4] = val;
            /* Detect AMC trigger on active TCS 0..2 (base + 0x24 = 0x01010000). */
            if (off >= 0x0d00u && ((off - 0x0d00u) % 0x02a0u) == 0x24u && val == 0x01010000u) {
                uint32_t slot = (off - 0x0d00u) / 0x02a0u;
                uint32_t base = 0x0d00u + slot * 0x02a0u;
                uint32_t en = m->rsc_regs[(base + 0x2cu) / 4];
                m->rpmh_cmd_count = 0;
                for (unsigned i = 0; i < 16u; ++i) {
                    if (!(en & (1u << i))) continue;
                    uint32_t at = base + 0x34u + i * 24u;
                    m->rpmh_addrs[m->rpmh_cmd_count] = m->rsc_regs[(at + 4u) / 4];
                    m->rpmh_datas[m->rpmh_cmd_count] = m->rsc_regs[(at + 8u) / 4];
                    ++m->rpmh_cmd_count;
                    m->rsc_regs[(at + 12u) / 4] = 0x00010100u; /* CMD_COMPLETE */
                }
                m->rsc_regs[(base + 0x28u) / 4] = 1u; /* idle/done */
                ++m->rpmh_txn_count;
            }
        }
        break;
    case EldenWcdWinResetPin:
        if (off == 0u) m->rst_cfg = val;
        else if (off == 4u) {
            m->rst_io = val;
            if (val == 0u) ++m->rst_low_seen;
            if (val == 2u) ++m->rst_high_seen;
        }
        break;
    case EldenWcdWinLpi: {
        uint32_t pin = off / 0x1000u;
        if (pin < 24u && (off & 0xfffu) == 0u) m->lpi_cfg[pin] = val;
        break;
    }
    case EldenWcdWinVa:
        if (off < sizeof(m->va_regs)) m->va_regs[off / 4] = val;
        break;
    case EldenWcdWinTx:
        if (off < sizeof(m->tx_regs)) {
            if (off == 0x40cu && !(m->tx_regs[0x400 / 4] & 0x20u)) m->vol_written_before_clk = true;
            if (off == 0x48cu && !(m->tx_regs[0x480 / 4] & 0x20u)) m->vol_written_before_clk = true;
            if (off == 0x418u && (val & 3u) == 2u) m->sec2_saw_change = true;
            if (off == 0x418u && (val & 3u) == 1u) m->sec2_saw_zero_gate = true;
            m->tx_regs[off / 4] = val;
        }
        break;
    case EldenWcdWinSwr2:
        if (off == ELDEN_SWRM_COMP_CFG && val == 3u) {
            m->swr_regs[ELDEN_SWRM_LINK_STATUS / 4] = 1u;
            m->swr_regs[ELDEN_SWRM_MCP_SLV_STATUS / 4] = (1u << 2); /* dev 1 attached */
        } else if (off == ELDEN_SWRM_WR_CMD) {
            uint16_t reg = (uint16_t)(val & 0xffffu);
            uint8_t  id  = (uint8_t)((val >> 16) & 0xfu);
            uint8_t  dev = (uint8_t)((val >> 20) & 0xfu);
            uint8_t  dat = (uint8_t)(val >> 24);
            if (dev == ELDEN_WCD_SWR_BROADCAST_DEV) {
                assert(id == ELDEN_WCD_SWR_BROADCAST_ID);
                ++m->swr_bcast_ops;
                if (reg == ELDEN_WCD_REG_SCP_FRAMECTRL_B1) {
                    m->swr_regs[ELDEN_SWRM_MCP_STATUS / 4] = 1u;
                } else if (reg == ELDEN_WCD_REG_SCP_FRAMECTRL_B0) {
                    m->swr_regs[ELDEN_SWRM_MCP_STATUS / 4] = 0u;
                }
            } else {
                assert(dev == 1u);
                if (reg == 0x126u || reg == 0x136u || reg == 0x123u || reg == 0x133u ||
                    reg == 0x125u || reg == 0x135u) {
                    m->dp1_hctrl_written = true;
                }
                if (reg < sizeof(m->wcd_regs)) m->wcd_regs[reg] = dat;
            }
            ++m->swr_wr_ops;
        } else if (off == ELDEN_SWRM_RD_CMD) {
            uint16_t reg = (uint16_t)(val & 0xffffu);
            uint8_t  id  = (uint8_t)((val >> 16) & 0xfu);
            uint8_t  dev = (uint8_t)((val >> 20) & 0xfu);
            assert(dev == 1u);
            if (reg == 0x104u) ++m->dp1_prep_polls;
            uint8_t  dat = (reg < sizeof(m->wcd_regs)) ? m->wcd_regs[reg] : 0u;
            m->rd_fifo_val = (uint32_t)dat | ((uint32_t)id << 8);
            m->rd_fifo_valid = true;
            ++m->swr_rd_ops;
        }
        if (off < sizeof(m->swr_regs)) m->swr_regs[off / 4] = val;
        break;
    default:
        break;
    }
}

static void mock_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }

static int mock_rpmh_lock(void *ctx, bool acq)
{
    struct MockWcdHw *m = (struct MockWcdHw *)ctx;
    if (acq) { assert(m->rpmh_locked == 0); m->rpmh_locked = 1; }
    else     { assert(m->rpmh_locked == 1); m->rpmh_locked = 0; }
    return 0;
}

static void test_wcd9395_full_stereo_bringup(void)
{
    struct MockWcdHw m;
    mock_wcd_init(&m, "bobb1");
    const EldenWcdIo io = { &m, mock_wcd_rd, mock_wcd_wr, mock_delay, mock_rpmh_lock };
    EldenWcd9395 w;

    assert(elden_wcd_init(&w, &io) == 0);

    /* 1. RPMh rails ("ldob15" + "bobb1") under DRV2 lock */
    assert(elden_wcd_enable_rails(&w) == 0);
    assert(w.rails_enabled && w.vrm_ldob15 == 0x00040100u && w.vrm_bob1 == 0x00040200u);
    assert(m.rpmh_locked == 0 && m.rpmh_txn_count == 1 && m.rpmh_cmd_count == 6u);
    assert(m.rpmh_addrs[0] == 0x00040108u && m.rpmh_datas[0] == 7u);
    assert(m.rpmh_addrs[1] == 0x00040100u && m.rpmh_datas[1] == 1800u);
    assert(m.rpmh_addrs[2] == 0x00040104u && m.rpmh_datas[2] == 1u);
    assert(m.rpmh_addrs[3] == 0x00040208u && m.rpmh_datas[3] == 7u);
    assert(m.rpmh_addrs[4] == 0x00040200u && m.rpmh_datas[4] == 3296u);
    assert(m.rpmh_addrs[5] == 0x00040204u && m.rpmh_datas[5] == 1u);

    /* 2. GPIO 101 ACTIVE_LOW reset pulse (16 mA, bias-disable, LOW -> HIGH) */
    assert(elden_wcd_reset_codec(&w) == 0);
    assert(m.rst_low_seen == 1 && m.rst_high_seen == 1 && m.rst_io == 2u);
    assert((m.rst_cfg & 0x3fffu) == ((1u << 9) | (7u << 6)));

    /* 3. LPI TLMM single-reg slew + VA/TX macro + SoundWire2 master + WCD9395 enumeration */
    assert(elden_wcd_swr_bringup(&w) == 0);
    assert(w.swr_ready && w.swr_dev_num == 1u && w.efuse0 == 0x0bu && w.scp_dev_id == 0x5150u);
    assert(m.lpi_cfg[0] == 0x0804u);
    assert(m.lpi_cfg[1] == 0x0806u && m.lpi_cfg[2] == 0x0806u && m.lpi_cfg[14] == 0x0806u);
    assert((m.va_regs[0x00 / 4] & 1u) == 1u && (m.va_regs[0x80 / 4] & 2u) == 2u);
    assert((m.va_regs[0x08 / 4] & 3u) == 1u); /* SWR clk on, reset released */
    assert((m.tx_regs[0x00 / 4] & 1u) == 1u && (m.tx_regs[0x90 / 4] & 1u) == 1u);
    assert((m.tx_regs[0x08 / 4] & 3u) == 1u);
    assert(m.wcd_regs[ELDEN_WCD_REG_SCP_CLK_DIV2_B0] == 0x01u);
    assert(m.wcd_regs[ELDEN_WCD_REG_SCP_CLK_DIV2_B1] == 0x01u);

    /* 4. WCD9395 stereo AMIC1(ADC1) + AMIC4(ADC2) + DP1/Port2 + TX Macro DEC0/DEC1 */
    assert(elden_wcd_codec_configure(&w, 2u, 15u) == 0);
    assert(w.codec_ready && w.ch_mask == 0x03u && w.adc_gain == 15u && w.tx_muted);
    assert(m.wcd_regs[ELDEN_WCD_REG_ANA_BIAS] == 0x80u); /* bias on, precharge released */
    assert(m.wcd_regs[ELDEN_WCD_REG_ANA_MICB1] == 0x54u); /* ENABLE(0x40) | 2.0V(0x14) */
    assert(m.wcd_regs[ELDEN_WCD_REG_ANA_MICB4] == 0x54u);
    assert((m.wcd_regs[ELDEN_WCD_REG_TX_NEW_CH12_MUX] & 0x3fu) == ((4u << 3) | 1u)); /* CH1_AMIC1 + CH2_AMIC4 */
    assert(m.wcd_regs[ELDEN_WCD_REG_TX_ANA_MODE_0_1] == 0x55u); /* ADC_LP both ch */
    assert(m.wcd_regs[ELDEN_WCD_REG_SWR_TX_CLK_RATE] == 0x11u); /* 4.8 MHz both banks */
    assert((m.wcd_regs[ELDEN_WCD_REG_ANA_TX_CH1] & 0x1fu) == 15u);
    assert((m.wcd_regs[ELDEN_WCD_REG_ANA_TX_CH2] & 0x7fu) == 15u); /* HPF1/2 init cleared, gain=15 */
    /* SoundWire DP1 enabled on bank 1 (switched via broadcast!) with ch_mask=0x03; DP2..4 forced off */
    assert(w.swr_bank == 1u && m.swr_bcast_ops == 1u);
    assert(m.dp1_prep_polls >= 1u && !m.dp1_hctrl_written);
    assert(m.wcd_regs[0x130] == 0x03u);
    assert(m.wcd_regs[0x132] == 0x01u && m.wcd_regs[0x138] == 0x02u);
    assert(m.wcd_regs[0x230] == 0x00u && m.wcd_regs[0x330] == 0x00u && m.wcd_regs[0x430] == 0x00u);
    /* Master Port 2 bank 1 (0x1264): si=1 | ch_mask<<24, lane=2, hctrl=0xf0 */
    assert(m.swr_regs[ELDEN_SWRM_DP_CTRL(2, 1) / 4] == (0x01u | (0x03u << 24)));
    assert(m.swr_regs[ELDEN_SWRM_DP_CTRL2(2, 1) / 4] == 0x02u);
    assert(m.swr_regs[ELDEN_SWRM_DP_HCTRL(2, 1) / 4] == 0xf0u);
    /* TX Macro DEC0 (SWR_MIC0=1) + DEC1 (SWR_MIC1=2), 48kHz(4), 0dB(0x00) AFTER CLK_EN, HPF SEC2 latch */
    assert(!m.vol_written_before_clk && m.sec2_saw_change && m.sec2_saw_zero_gate);
    assert((m.tx_regs[0x100 / 4] & 0xfu) == 1u && (m.tx_regs[0x104 / 4] & 3u) == 1u);
    assert((m.tx_regs[0x108 / 4] & 0xfu) == 2u && (m.tx_regs[0x10c / 4] & 3u) == 1u);
    assert((m.tx_regs[0x400 / 4] & 0x3fu) == (0x20u | 0x10u | 4u));
    assert((m.tx_regs[0x480 / 4] & 0x3fu) == (0x20u | 0x10u | 4u));
    assert(m.tx_regs[0x40c / 4] == 0u && m.tx_regs[0x48c / 4] == 0u);

    /* 5. Unmute & re-mute DEC0 + DEC1 */
    assert(elden_wcd_set_mute(&w, false) == 0 && !w.tx_muted);
    assert((m.tx_regs[0x400 / 4] & 0x10u) == 0u && (m.tx_regs[0x480 / 4] & 0x10u) == 0u);
    assert(elden_wcd_set_mute(&w, true) == 0 && w.tx_muted);
    assert((m.tx_regs[0x400 / 4] & 0x10u) == 0x10u && (m.tx_regs[0x480 / 4] & 0x10u) == 0x10u);

    /* 6. Bounded timeout error handling (never hang if SWR link or FIFO stalls or RSC busy!) */
    m.inject_swr_timeout = true;
    uint8_t dummy = 0;
    assert(elden_wcd_swr_read(&w, 1u, ELDEN_WCD_REG_EFUSE_REG_0, &dummy) == -110);
    assert(w.swr_timeouts >= 1u);

    mock_wcd_init(&m, "bob1"); /* fallback bob1 name */
    m.inject_rsc_busy = true;
    assert(elden_wcd_init(&w, &io) == 0);
    assert(elden_wcd_enable_rails(&w) == -16);
    assert(m.rpmh_locked == 0);

    mock_wcd_init(&m, "bob1");
    m.inject_link_timeout = true;
    assert(elden_wcd_init(&w, &io) == 0);
    assert(elden_wcd_swr_bringup(&w) == -110);
}

static void test_audioreach_tx_and_mic_stats(void)
{
    uint8_t buf[ELDEN_GPR_MAX_PACKET];

    /* 1. PRM HW core votes (LPASS_HW_MACRO_VOTE=1, DCODEC=2) & TX_CORE_MCLK (0x30C) use src=7 -> dst=2 */
    uint32_t n = elden_ar_prm_hw_vote(buf, sizeof(buf), 101u, ELDEN_AR_HW_MACRO_VOTE, true);
    assert(n == 60u && rd_le32(buf + 8) == 7u && rd_le32(buf + 12) == 2u &&
           rd_le32(buf + 20) == ELDEN_AR_OP_PRM_REQUEST &&
           rd_le32(buf + 44) == 0x08001032u && rd_le32(buf + 48) == 4u && rd_le32(buf + 56) == 1u);

    n = elden_ar_prm_hw_vote(buf, sizeof(buf), 102u, ELDEN_AR_HW_DCODEC_VOTE, false);
    assert(n == 60u && rd_le32(buf + 20) == ELDEN_AR_OP_PRM_RELEASE && rd_le32(buf + 56) == 2u);

    n = elden_ar_prm_clk(buf, sizeof(buf), 103u, ELDEN_AR_CLK_TX_CORE_MCLK, ELDEN_AR_TX_MCLK_HZ, ELDEN_AR_CLK_COUPLE_NO);
    assert(n == 76u && rd_le32(buf + 8) == 7u && rd_le32(buf + 12) == 2u &&
           rd_le32(buf + 20) == ELDEN_AR_OP_PRM_REQUEST &&
           rd_le32(buf + 60) == ELDEN_AR_CLK_TX_CORE_MCLK && rd_le32(buf + 64) == 19200000u);

    /* 2. TX Mic BE (SG 0x4008, CODEC_DMA_SOURCE 0x07001024, IID 0x6080, LPAIF_RXTX=1, TX3=4, mask=0x3) */
    n = elden_ar_open_mic_be(buf, sizeof(buf), 104u);
    assert(n > 24u && n <= ELDEN_GPR_MAX_PACKET && rd_le32(buf + 8) == 3u &&
           rd_le32(buf + 12) == 1u && rd_le32(buf + 20) == ELDEN_AR_OP_GRAPH_OPEN);
    /* Verify SG 0x4008 and CODEC_DMA_SOURCE 0x07001024 appear in packet payload */
    bool found_sg = false, found_mod = false;
    for (uint32_t i = 24; i + 4u <= n; i += 4u) {
        if (rd_le32(buf + i) == ELDEN_AR_SG_MIC) found_sg = true;
        if (rd_le32(buf + i) == ELDEN_AR_MOD_CODEC_DMA_SOURCE) found_mod = true;
    }
    assert(found_sg && found_mod);

    n = elden_ar_config_mic_be(buf, sizeof(buf), 105u, 2u, 0x03u);
    assert(n > 24u && n <= ELDEN_GPR_MAX_PACKET && rd_le32(buf + 8) == 3u && rd_le32(buf + 20) == ELDEN_AR_OP_SET_CFG);
    assert(elden_ar_config_mic_be(buf, sizeof(buf), 105u, 3u, 0x03u) == 0u); /* invalid ch rejected */
    assert(elden_ar_config_mic_be(buf, sizeof(buf), 105u, 2u, 0x00u) == 0u); /* zero mask rejected */

    /* 3. Capture FE (SG 0x4003, PCM_CNV 0x6022 -> PCM_ENC 0x6023 -> RD_SHMEM 0x6024) */
    n = elden_ar_open_capture_fe(buf, sizeof(buf), 106u);
    assert(n > 24u && n <= ELDEN_GPR_MAX_PACKET && rd_le32(buf + 8) == 3u && rd_le32(buf + 20) == ELDEN_AR_OP_GRAPH_OPEN);
    bool found_cap_sg = false, found_rd_mod = false;
    for (uint32_t i = 24; i + 4u <= n; i += 4u) {
        if (rd_le32(buf + i) == ELDEN_AR_SG_CAPTURE) found_cap_sg = true;
        if (rd_le32(buf + i) == ELDEN_AR_MOD_RD_SHMEM) found_rd_mod = true;
    }
    assert(found_cap_sg && found_rd_mod);

    n = elden_ar_config_capture_fe(buf, sizeof(buf), 107u, 2u);
    assert(n > 24u && n <= ELDEN_GPR_MAX_PACKET && rd_le32(buf + 8) == 3u);

    /* 4. DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2 (0x0400100B) targeting +0x8000 DMA half */
    uint64_t cap_dsp = elden_ar_dsp_addr(0xbcc30000ull + ELDEN_AUD_CAP_DMA_OFFSET, 0x1001u);
    assert(cap_dsp == 0x1bcc38000ull);
    n = elden_ar_read_buf(buf, sizeof(buf), 108u, cap_dsp, 0x12345678u, ELDEN_AUD_PERIOD_BYTES);
    assert(n == 56u && rd_le32(buf + 8) == ELDEN_GPR_PORT_CAP_DATA &&
           rd_le32(buf + 12) == ELDEN_AR_IID_CAP_SHMEM &&
           rd_le32(buf + 20) == ELDEN_AR_OP_READ &&
           rd_le32(buf + 24) == 0xbcc38000u && rd_le32(buf + 28) == 1u &&
           rd_le32(buf + 32) == 0x12345678u && rd_le32(buf + 36) == ELDEN_AUD_PERIOD_BYTES);

    /* 5. Parse DATA_CMD_RSP_RD_SH_MEM_EP_DATA_BUFFER_DONE_V2 (0x05001005) */
    uint8_t rsp[48];
    memset(rsp, 0, sizeof(rsp));
    wr_le32(rsp + 0, (6u << 4) | (48u << 8));
    wr_le32(rsp + 8, ELDEN_AR_IID_CAP_SHMEM);
    wr_le32(rsp + 12, ELDEN_GPR_PORT_CAP_DATA);
    wr_le32(rsp + 16, 108u);
    wr_le32(rsp + 20, ELDEN_AR_OP_READ_DONE);
    wr_le32(rsp + 24, 0u);              /* status */
    wr_le32(rsp + 28, 0xbcc38000u);     /* addr lo */
    wr_le32(rsp + 32, 1u);              /* addr hi */
    wr_le32(rsp + 36, 0x12345678u);     /* handle */
    wr_le32(rsp + 40, 1916u);           /* data_bytes (short period) */
    wr_le32(rsp + 44, 4u);              /* offset */
    EldenArReply rep;
    assert(elden_ar_parse_reply(rsp, sizeof(rsp), &rep) == EldenArReadDone);
    assert(rep.token == 108u && rep.status == 0u && rep.address == 0x1bcc38000ull &&
           rep.handle == 0x12345678u && rep.data_bytes == 1916u && rep.offset == 4u);

    /* 6. Integer mic PCM stats: feed 440 Hz Left + 880 Hz Right stereo tone and verify peak/mean/ZCR Hz */
    EldenTone tl, tr;
    elden_tone_init(&tl, 440u, 200u, 18u, EldenToneLeft);
    elden_tone_init(&tr, 880u, 200u, 24u, EldenToneRight);
    int16_t pl[9600 * 2], pr[9600 * 2], stereo[9600 * 2];
    elden_tone_fill(&tl, pl, 9600u);
    elden_tone_fill(&tr, pr, 9600u);
    for (unsigned i = 0; i < 9600u; ++i) {
        stereo[2 * i + 0] = pl[2 * i + 0];
        stereo[2 * i + 1] = pr[2 * i + 1];
    }
    EldenMicStats st;
    elden_mic_stats_init(&st);
    elden_mic_stats_feed(&st, stereo, 9600u, 2u);
    assert(st.frames == 9600u);
    assert(st.peak_l > 4000u && st.peak_l < 4200u);  /* -18 dBFS ~= 4125 */
    assert(st.peak_r > 2000u && st.peak_r < 2150u);  /* -24 dBFS ~= 2067 */
    uint32_t mean_l = elden_mic_stats_mean_abs(st.sum_abs_l, st.frames);
    uint32_t mean_r = elden_mic_stats_mean_abs(st.sum_abs_r, st.frames);
    assert(mean_l > mean_r && mean_l > 2300u && mean_r > 1100u);
    uint32_t hz_l = elden_mic_stats_est_hz(st.zcr_l, st.frames, ELDEN_AUD_RATE);
    uint32_t hz_r = elden_mic_stats_est_hz(st.zcr_r, st.frames, ELDEN_AUD_RATE);
    assert(hz_l >= 430u && hz_l <= 450u);
    assert(hz_r >= 870u && hz_r <= 890u);
}

static void test_soundwire_pack_and_inert_defaults(void)
{
    /* Verify SoundWire v2.0/v2.1 command packing bit positions */
    uint32_t w = elden_swr_pack(0x54u, 1u, 14u, 0x3022u);
    assert((w & 0xffffu) == 0x3022u);
    assert(((w >> 16) & 0xfu) == 14u);
    assert(((w >> 20) & 0xfu) == 1u);
    assert((w >> 24) == 0x54u);

    /* Verify elden-mic=0 inertness contract: EldenWcd9395 never touches MMIO unless invoked, and rejects null/uninit */
    EldenWcd9395 uninit;
    memset(&uninit, 0, sizeof(uninit));
    assert(elden_wcd_codec_configure(&uninit, 2u, 15u) == -19);
    assert(elden_wcd_set_mute(&uninit, false) == -19);
}

int main(void)
{
    test_wcd9395_full_stereo_bringup();
    test_audioreach_tx_and_mic_stats();
    test_soundwire_pack_and_inert_defaults();
    printf("PASS: test_mic (all 3 suites OK: WCD9395/SWR2/RPMh/LPI, AudioReach TX/MicStats, Packing/Inertness)\n");
    return 0;
}

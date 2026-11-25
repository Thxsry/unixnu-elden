/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC SM8750P I2C6 (QUPv3 Wrap1 SE6), GCC 0x52008 vote, and TLMM GPIO implementation. */
#include "EldenHapticsHw.h"
#include <string.h>

static uint32_t rd(const EldenHaptHw *hw, enum EldenHaptWin w, uint32_t off)
{
    return hw->io.read32(hw->io.ctx, w, off);
}

static void wr(const EldenHaptHw *hw, enum EldenHaptWin w, uint32_t off, uint32_t val)
{
    hw->io.write32(hw->io.ctx, w, off, val);
}

static void udelay(const EldenHaptHw *hw, unsigned us)
{
    hw->io.delay_us(hw->io.ctx, us);
}

static int apply_pin(const EldenHaptHw *hw, enum EldenHaptWin w, uint8_t func, uint8_t drive_ma,
                     uint8_t pull, bool output, bool out_high, bool i2c_pull)
{
    const uint32_t before = rd(hw, w, 0u);
    if (before == UINT32_MAX) return -5;
    const uint32_t drive = (drive_ma >= 2u && drive_ma <= 16u) ? ((uint32_t)drive_ma / 2u - 1u) : 0u;
    uint32_t ctl = (before & ~ELDEN_HAPT_TLMM_OWNED_MASK) |
                   (pull & 3u) |
                   (((uint32_t)func & 15u) << ELDEN_HAPT_TLMM_FUNC_SHIFT) |
                   (drive << ELDEN_HAPT_TLMM_DRIVE_SHIFT);
    if (output) ctl |= ELDEN_HAPT_TLMM_OE;
    if (before & ELDEN_HAPT_TLMM_EGPIO_PRESENT) {
        ctl |= ELDEN_HAPT_TLMM_EGPIO_PRESENT | ELDEN_HAPT_TLMM_EGPIO_ENABLE;
    }
    if (i2c_pull) ctl |= ELDEN_HAPT_TLMM_I2C_PULL;

    /* Drive output level BEFORE enabling OE to avoid reset glitches. */
    if (output) wr(hw, w, 4u, out_high ? ELDEN_HAPT_TLMM_IO_OUT : 0u);
    wr(hw, w, 0u, ctl);
    const uint32_t after = rd(hw, w, 0u);
    const uint32_t check = ELDEN_HAPT_TLMM_OWNED_MASK &
                           ~(ELDEN_HAPT_TLMM_EGPIO_PRESENT | ELDEN_HAPT_TLMM_I2C_PULL);
    return ((after & check) == (ctl & check)) ? 0 : -5;
}

static uint32_t geni_rd(void *ctx, uint32_t reg)
{
    return rd((const EldenHaptHw *)ctx, EldenHaptWinSe, reg);
}

static void geni_wr(void *ctx, uint32_t reg, uint32_t val)
{
    /* Poll mode: keep physical GIC SPI 363 masked while status bits still drive geni_i2c_poll. */
    wr((const EldenHaptHw *)ctx, EldenHaptWinSe, reg, (reg == GENI_SE_IRQ_EN) ? 0u : val);
}

static bool branch_running(uint32_t cbcr, bool hw_ctl_ok)
{
    if (cbcr == UINT32_MAX) return false;
    return !(cbcr & 0x80000000u) || (hw_ctl_ok && (cbcr & 2u));
}

static void abort_if_busy(const EldenHaptHw *hw)
{
    if (rd(hw, EldenHaptWinSe, ELDEN_HAPT_GENI_STATUS) & 1u) {
        wr(hw, EldenHaptWinSe, GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
        for (unsigned n = 0; n < 100u && (rd(hw, EldenHaptWinSe, ELDEN_HAPT_GENI_STATUS) & 1u); ++n) {
            udelay(hw, 10u);
        }
        wr(hw, EldenHaptWinSe, GENI_M_IRQ_CLEAR, 0xffffffffu);
    }
}

int elden_hapt_hw_i2c_init(EldenHaptHw *hw, const EldenHaptHwIo *io)
{
    if (!hw || !io || !io->read32 || !io->write32 || !io->delay_us || !io->gcc_lock) return -22;
    memset(hw, 0, sizeof(*hw));
    hw->io = *io;

    /* 1. Ensure RCG gcc_qupv3_wrap1_s6_clk_src (0x18654) is set to 19.2 MHz BI_TCXO bypass. */
    uint32_t rcg_cmd = rd(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_RCG_CMD);
    uint32_t rcg_cfg = rd(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_RCG_CFG);
    if (rcg_cmd == UINT32_MAX || rcg_cfg == UINT32_MAX) return -5;
    if ((rcg_cfg & 0x371fu) > 1u) {
        wr(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_RCG_CMD, rcg_cmd | 2u); /* ROOT_EN */
        wr(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_RCG_CFG, rcg_cfg & ~0x371fu);
        wr(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_RCG_CMD,
           rd(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_RCG_CMD) | 1u); /* UPDATE */
        unsigned n = 0;
        while ((rd(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_RCG_CMD) & 1u) && n++ < 200u) {
            udelay(hw, 10u);
        }
        wr(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_RCG_CMD,
           rd(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_RCG_CMD) & ~2u);
        if (n >= 200u) return -110;
    }

    /* 2. Vote GCC 0x52008: Wrap1 common (BIT 18..21) + SE6 (BIT 28) under sm8750_gcc_vote_owner. */
    if (io->gcc_lock(io->ctx, true) != 0) return -16;
    uint32_t live = rd(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_VOTE);
    if (live == UINT32_MAX) {
        (void)io->gcc_lock(io->ctx, false);
        return -5;
    }
    const uint32_t want_mask = ELDEN_HAPT_GCC_WRAP1_COMMON | ELDEN_HAPT_GCC_SE6_VOTE;
    hw->added_votes = want_mask & ~live;
    const uint32_t next = live | want_mask;
    if (next != live) wr(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_VOTE, next);
    bool vote_ok = (rd(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_VOTE) == next);
    int uerr = io->gcc_lock(io->ctx, false);
    if (!vote_ok || uerr != 0) return -5;
    hw->clocks_on = true;

    /* 3. Poll Wrap1 AHB/Core/SE6 branches until running (bounded 20 ms each). */
    static const struct { uint32_t reg; bool hw_ctl; } branches[5] = {
        { ELDEN_HAPT_GCC_HALT_MAHB, true  },
        { ELDEN_HAPT_GCC_HALT_SAHB, true  },
        { ELDEN_HAPT_GCC_HALT_CORE, false },
        { ELDEN_HAPT_GCC_HALT_C2X,  false },
        { ELDEN_HAPT_GCC_HALT_S6,   false },
    };
    for (unsigned i = 0; i < 5u; ++i) {
        bool up = false;
        for (unsigned n = 0; n < 2000u; ++n) {
            if (branch_running(rd(hw, EldenHaptWinGcc, branches[i].reg), branches[i].hw_ctl)) {
                up = true;
                break;
            }
            udelay(hw, 10u);
        }
        if (!up) {
            (void)elden_hapt_hw_i2c_release(hw);
            return -110;
        }
    }

    /* 4. Configure I2C6 pins: GPIO 56 (SDA), GPIO 57 (SCL), func 1 (qup1_se6), 2 mA, pull-up. */
    if (apply_pin(hw, EldenHaptWinPinSda, 1u, 2u, ELDEN_HAPT_TLMM_PULL_UP, false, false, true) != 0 ||
        apply_pin(hw, EldenHaptWinPinScl, 1u, 2u, ELDEN_HAPT_TLMM_PULL_UP, false, false, true) != 0) {
        (void)elden_hapt_hw_i2c_release(hw);
        return -5;
    }

    /* 5. Verify GENI I2C firmware and initialize 400 kHz timing if ABL left SE6 cold. */
    hw->se_fw = rd(hw, EldenHaptWinSe, GENI_FW_REVISION);
    if (((hw->se_fw >> 8) & 0xffu) != GENI_PROTO_I2C || (rd(hw, EldenHaptWinSe, GENI_IF_DISABLE) & 1u)) {
        (void)elden_hapt_hw_i2c_release(hw);
        return -19;
    }
    abort_if_busy(hw);
    if (!(rd(hw, EldenHaptWinSe, GENI_CLK_CFG) & 1u) || !rd(hw, EldenHaptWinSe, GENI_SCL_COUNTERS)) {
        wr(hw, EldenHaptWinSe, ELDEN_HAPT_GENI_CGC_CTRL,
           rd(hw, EldenHaptWinSe, ELDEN_HAPT_GENI_CGC_CTRL) | 0x7fu);
        wr(hw, EldenHaptWinSe, ELDEN_HAPT_GENI_DMA_GENERAL_CFG,
           rd(hw, EldenHaptWinSe, ELDEN_HAPT_GENI_DMA_GENERAL_CFG) | 0xfu);
        wr(hw, EldenHaptWinSe, ELDEN_HAPT_GENI_OUTPUT_CTRL, 0x7fu);
        wr(hw, EldenHaptWinSe, ELDEN_HAPT_GENI_FORCE_DEFAULT, 1u);
        wr(hw, EldenHaptWinSe, ELDEN_HAPT_GENI_GSI_EVENT_EN, 0u);
        wr(hw, EldenHaptWinSe, ELDEN_HAPT_GENI_CLK_SEL, 0u);
        wr(hw, EldenHaptWinSe, GENI_CLK_CFG, ELDEN_HAPT_GENI_I2C_CLK_CFG);
        wr(hw, EldenHaptWinSe, GENI_SCL_COUNTERS, ELDEN_HAPT_GENI_I2C_SCL_400K);
    }
    wr(hw, EldenHaptWinSe, GENI_M_IRQ_CLEAR, 0xffffffffu);

    const GeniIo gio = { geni_rd, geni_wr, hw };
    if (geni_i2c_prepare(&hw->geni, &gio, 0u, &hw->se_config) != 0) {
        (void)elden_hapt_hw_i2c_release(hw);
        return -19;
    }
    hw->se_ready = true;
    return 0;
}

int elden_hapt_hw_i2c_release(EldenHaptHw *hw)
{
    if (!hw || !hw->clocks_on) return 0;
    hw->se_ready = false;
    hw->clocks_on = false;
    if (!hw->added_votes) return 0;

    if (hw->io.gcc_lock(hw->io.ctx, true) != 0) return -16;
    uint32_t live = rd(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_VOTE);
    uint32_t s7_live = rd(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_VOTE_S7_REG);
    uint32_t drop = hw->added_votes;
    if (live != UINT32_MAX) {
        /* NEVER drop Wrap1 common bits (18..21) while Touch SPI4 (BIT 26) or any Wrap1 sibling is voted! */
        bool sibling_active = ((live & ELDEN_HAPT_GCC_WRAP1_SIBLINGS) != 0u) ||
                              (s7_live != UINT32_MAX && (s7_live & ELDEN_HAPT_GCC_WRAP1_S7_BIT) != 0u);
        if (sibling_active) drop &= ~ELDEN_HAPT_GCC_WRAP1_COMMON;
        uint32_t next = live & ~drop;
        if (next != live) wr(hw, EldenHaptWinGcc, ELDEN_HAPT_GCC_VOTE, next);
    }
    hw->added_votes = 0;
    return hw->io.gcc_lock(hw->io.ctx, false);
}

int elden_hapt_hw_set_reset(EldenHaptHw *hw, uint8_t channel, bool assert_reset)
{
    if (!hw || channel > 1u) return -22;
    const enum EldenHaptWin w = (channel == 0u) ? EldenHaptWinPinRstL : EldenHaptWinPinRstR;
    /* ACTIVE_LOW: assert_reset=true -> drive LOW (0); release -> drive HIGH (1). */
    return apply_pin(hw, w, 0u, 2u, ELDEN_HAPT_TLMM_PULL_UP, true, !assert_reset, false);
}

static int i2c_xfer(EldenHaptHw *hw, uint8_t addr, const uint8_t *tx, uint32_t tx_len,
                    uint32_t rx_len, uint32_t *rx_out)
{
    if (!hw || !hw->se_ready) return -19;
    hw->geni.address = addr;
    ++hw->transfers;
    int st = rx_len ? geni_i2c_start_read_bytes(&hw->geni, tx, tx_len, rx_len)
                    : geni_i2c_start_write_bytes(&hw->geni, tx, tx_len);
    if (st != 0) {
        ++hw->failures;
        hw->last_geni_err = GeniErrBusy;
        return -5;
    }
    for (unsigned stage = 0; stage < 3u; ++stage) {
        for (unsigned i = 0; i < 1000u; ++i) {
            int r = geni_i2c_poll(&hw->geni);
            if (r == GeniDone) {
                if (rx_out) *rx_out = hw->geni.rx;
                return 0;
            }
            if (r == GeniFailed || r == GeniUncertainIrq) {
                ++hw->failures;
                hw->last_geni_err = hw->geni.error;
                hw->last_geni_status = hw->geni.error_status;
                if (r == GeniUncertainIrq) {
                    hw->se_ready = false;
                } else {
                    abort_if_busy(hw);
                }
                return (hw->geni.error == GeniErrTimeout) ? -110 : -5;
            }
            udelay(hw, 10u);
        }
        int tr = geni_i2c_timeout(&hw->geni);
        if (tr == GeniFailed) break;
    }
    ++hw->failures;
    hw->last_geni_err = hw->geni.error ? hw->geni.error : GeniErrTimeout;
    hw->last_geni_status = hw->geni.error_status;
    abort_if_busy(hw);
    return -110;
}

int elden_hapt_hw_i2c_read8(EldenHaptHw *hw, uint8_t addr, uint8_t reg, uint8_t *val)
{
    if (!val) return -22;
    uint32_t rx = 0;
    int rc = i2c_xfer(hw, addr, &reg, 1u, 1u, &rx);
    if (rc != 0) return rc;
    *val = (uint8_t)(rx & 0xffu);
    return 0;
}

int elden_hapt_hw_i2c_write8(EldenHaptHw *hw, uint8_t addr, uint8_t reg, uint8_t val)
{
    const uint8_t buf[2] = { reg, val };
    return i2c_xfer(hw, addr, buf, 2u, 0u, NULL);
}

int elden_hapt_hw_i2c_read_burst(EldenHaptHw *hw, uint8_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
    if (!buf || len == 0u) return -22;
    size_t off = 0;
    while (off < len) {
        uint32_t chunk = (uint32_t)((len - off > 4u) ? 4u : (len - off));
        uint32_t rx = 0;
        int rc = i2c_xfer(hw, addr, &reg, 1u, chunk, &rx);
        if (rc != 0) return rc;
        for (uint32_t i = 0; i < chunk; ++i) {
            buf[off + i] = (uint8_t)((rx >> (8u * i)) & 0xffu);
        }
        off += chunk;
    }
    return 0;
}

int elden_hapt_hw_i2c_write_burst(EldenHaptHw *hw, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t len)
{
    if (!buf || len == 0u) return -22;
    size_t off = 0;
    while (off < len) {
        /* GeniI2c write limit is 8 bytes total (1 reg byte + up to 7 payload bytes). */
        uint32_t chunk = (uint32_t)((len - off > 7u) ? 7u : (len - off));
        uint8_t tx[8];
        tx[0] = reg;
        for (uint32_t i = 0; i < chunk; ++i) tx[1u + i] = buf[off + i];
        int rc = i2c_xfer(hw, addr, tx, 1u + chunk, 0u, NULL);
        if (rc != 0) return rc;
        off += chunk;
    }
    return 0;
}

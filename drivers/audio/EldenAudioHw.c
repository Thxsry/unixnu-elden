/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC SM8750P I2C9, GCC Wrap2 SE1, TLMM, and APPS SMMU bypass implementation. */
#include "EldenAudioHw.h"
#include <string.h>

static const uint16_t kAudioSids[ELDEN_AUD_SID_COUNT] = { 0x1001u, 0x1041u, 0x1061u, 0x1081u };

static uint32_t rd(const EldenAudHw *hw, enum EldenAudWin w, uint32_t off)
{
    return hw->io.read32(hw->io.ctx, w, off);
}

static void wr(const EldenAudHw *hw, enum EldenAudWin w, uint32_t off, uint32_t val)
{
    hw->io.write32(hw->io.ctx, w, off, val);
}

static void udelay(const EldenAudHw *hw, unsigned us)
{
    hw->io.delay_us(hw->io.ctx, us);
}

static int apply_pin(const EldenAudHw *hw, enum EldenAudWin w, uint8_t func, uint8_t drive_ma,
                     uint8_t pull, bool output, bool out_high, bool i2c_pull)
{
    const uint32_t before = rd(hw, w, 0u);
    if (before == UINT32_MAX) return -5;
    const uint32_t drive = (drive_ma >= 2u && drive_ma <= 16u) ? ((uint32_t)drive_ma / 2u - 1u) : 0u;
    uint32_t ctl = (before & ~ELDEN_TLMM_OWNED_MASK) |
                   (pull & 3u) |
                   (((uint32_t)func & 15u) << ELDEN_TLMM_FUNC_SHIFT) |
                   (drive << ELDEN_TLMM_DRIVE_SHIFT);
    if (output) ctl |= ELDEN_TLMM_OE;
    if (before & ELDEN_TLMM_EGPIO_PRESENT) ctl |= ELDEN_TLMM_EGPIO_PRESENT | ELDEN_TLMM_EGPIO_ENABLE;
    if (i2c_pull) ctl |= ELDEN_TLMM_I2C_PULL;

    if (output) wr(hw, w, 4u, out_high ? ELDEN_TLMM_IO_OUT : 0u);
    wr(hw, w, 0u, ctl);
    const uint32_t after = rd(hw, w, 0u);
    const uint32_t check = ELDEN_TLMM_OWNED_MASK & ~(ELDEN_TLMM_EGPIO_PRESENT | ELDEN_TLMM_I2C_PULL);
    return ((after & check) == (ctl & check)) ? 0 : -5;
}

static uint32_t geni_rd(void *ctx, uint32_t reg)
{
    return rd((const EldenAudHw *)ctx, EldenAudWinSe, reg);
}

static void geni_wr(void *ctx, uint32_t reg, uint32_t val)
{
    /* Poll mode: keep physical GIC SPI 583 masked while status bits still drive geni_i2c_poll. */
    wr((const EldenAudHw *)ctx, EldenAudWinSe, reg, (reg == GENI_SE_IRQ_EN) ? 0u : val);
}

static bool branch_running(uint32_t cbcr, bool hw_ctl_ok)
{
    if (cbcr == UINT32_MAX) return false;
    return !(cbcr & 0x80000000u) || (hw_ctl_ok && (cbcr & 2u));
}

int elden_aud_hw_i2c_init(EldenAudHw *hw, const EldenAudHwIo *io)
{
    if (!hw || !io || !io->read32 || !io->write32 || !io->delay_us || !io->gcc_lock) return -22;
    memset(hw, 0, sizeof(*hw));
    hw->io = *io;

    /* 1. Ensure RCG gcc_qupv3_wrap2_s1_clk_src (0x1e150) is set to 19.2 MHz XO bypass. */
    uint32_t rcg_cmd = rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_RCG_CMD);
    uint32_t rcg_cfg = rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_RCG_CFG);
    if (rcg_cmd == UINT32_MAX || rcg_cfg == UINT32_MAX) return -5;
    if ((rcg_cfg & 0x371fu) > 1u) {
        wr(hw, EldenAudWinGcc, ELDEN_AUD_GCC_RCG_CMD, rcg_cmd | 2u); /* ROOT_EN */
        wr(hw, EldenAudWinGcc, ELDEN_AUD_GCC_RCG_CFG, rcg_cfg & ~0x371fu);
        wr(hw, EldenAudWinGcc, ELDEN_AUD_GCC_RCG_CMD, rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_RCG_CMD) | 1u);
        unsigned n = 0;
        while ((rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_RCG_CMD) & 1u) && n++ < 200u) udelay(hw, 10u);
        wr(hw, EldenAudWinGcc, ELDEN_AUD_GCC_RCG_CMD, rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_RCG_CMD) & ~2u);
        if (n >= 200u) return -110;
    }

    /* 2. Vote GCC 0x52010: wrap2 common (0x0f) + SE1 (BIT(5)) under sm8750_gcc_vote_owner. */
    if (io->gcc_lock(io->ctx, true) != 0) return -16;
    uint32_t live = rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_VOTE);
    if (live == UINT32_MAX) {
        (void)io->gcc_lock(io->ctx, false);
        return -5;
    }
    const uint32_t want_mask = ELDEN_AUD_GCC_COMMON | ELDEN_AUD_GCC_SE1_VOTE;
    hw->added_votes = want_mask & ~live;
    const uint32_t next = live | want_mask;
    if (next != live) wr(hw, EldenAudWinGcc, ELDEN_AUD_GCC_VOTE, next);
    bool vote_ok = (rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_VOTE) == next);
    int uerr = io->gcc_lock(io->ctx, false);
    if (!vote_ok || uerr) return -5;
    hw->clocks_on = true;

    /* 3. Poll wrap2 AHB/Core/SE1 branches until running. */
    static const struct { uint32_t reg; bool hw_ctl; } branches[5] = {
        { ELDEN_AUD_GCC_HALT_MAHB, true  },
        { ELDEN_AUD_GCC_HALT_SAHB, true  },
        { ELDEN_AUD_GCC_HALT_CORE, false },
        { ELDEN_AUD_GCC_HALT_C2X,  false },
        { ELDEN_AUD_GCC_HALT_S1,   false },
    };
    for (unsigned i = 0; i < 5u; ++i) {
        bool up = false;
        for (unsigned n = 0; n < 2000u; ++n) {
            if (branch_running(rd(hw, EldenAudWinGcc, branches[i].reg), branches[i].hw_ctl)) {
                up = true;
                break;
            }
            udelay(hw, 10u);
        }
        if (!up) {
            (void)elden_aud_hw_i2c_release(hw);
            return -110;
        }
    }

    /* 4. Configure I2C9 pins: GPIO 4 (SDA), GPIO 5 (SCL), func 1 (qup2_se1), 2 mA, pull-up. */
    if (apply_pin(hw, EldenAudWinPinSda, 1u, 2u, ELDEN_TLMM_PULL_UP, false, false, true) != 0 ||
        apply_pin(hw, EldenAudWinPinScl, 1u, 2u, ELDEN_TLMM_PULL_UP, false, false, true) != 0) {
        (void)elden_aud_hw_i2c_release(hw);
        return -5;
    }

    /* 5. Verify GENI I2C firmware and initialize 400 kHz timing if ABL left SE1 cold. */
    hw->se_fw = rd(hw, EldenAudWinSe, GENI_FW_REVISION);
    if (((hw->se_fw >> 8) & 0xffu) != GENI_PROTO_I2C || (rd(hw, EldenAudWinSe, GENI_IF_DISABLE) & 1u)) {
        (void)elden_aud_hw_i2c_release(hw);
        return -19;
    }
    if (rd(hw, EldenAudWinSe, ELDEN_GENI_STATUS) & 1u) {
        wr(hw, EldenAudWinSe, GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
        for (unsigned n = 0; n < 100u && (rd(hw, EldenAudWinSe, ELDEN_GENI_STATUS) & 1u); ++n) udelay(hw, 10u);
        wr(hw, EldenAudWinSe, GENI_M_IRQ_CLEAR, 0xffffffffu);
    }
    if (!(rd(hw, EldenAudWinSe, GENI_CLK_CFG) & 1u) || !rd(hw, EldenAudWinSe, GENI_SCL_COUNTERS)) {
        wr(hw, EldenAudWinSe, ELDEN_GENI_CGC_CTRL, rd(hw, EldenAudWinSe, ELDEN_GENI_CGC_CTRL) | 0x7fu);
        wr(hw, EldenAudWinSe, ELDEN_GENI_DMA_GENERAL_CFG, rd(hw, EldenAudWinSe, ELDEN_GENI_DMA_GENERAL_CFG) | 0xfu);
        wr(hw, EldenAudWinSe, ELDEN_GENI_OUTPUT_CTRL, 0x7fu);
        wr(hw, EldenAudWinSe, ELDEN_GENI_FORCE_DEFAULT, 1u);
        wr(hw, EldenAudWinSe, ELDEN_GENI_GSI_EVENT_EN, 0u);
        wr(hw, EldenAudWinSe, ELDEN_GENI_CLK_SEL, 0u);
        wr(hw, EldenAudWinSe, GENI_CLK_CFG, ELDEN_GENI_I2C_CLK_CFG);
        wr(hw, EldenAudWinSe, GENI_SCL_COUNTERS, ELDEN_GENI_I2C_SCL_400K);
    }
    wr(hw, EldenAudWinSe, GENI_M_IRQ_CLEAR, 0xffffffffu);

    const GeniIo gio = { geni_rd, geni_wr, hw };
    if (geni_i2c_prepare(&hw->geni, &gio, 0u, &hw->se_config) != 0) {
        (void)elden_aud_hw_i2c_release(hw);
        return -19;
    }
    hw->se_ready = true;
    return 0;
}

int elden_aud_hw_i2c_release(EldenAudHw *hw)
{
    if (!hw || !hw->clocks_on) return 0;
    hw->se_ready = false;
    hw->clocks_on = false;
    if (!hw->added_votes) return 0;

    if (hw->io.gcc_lock(hw->io.ctx, true) != 0) return -16;
    uint32_t live = rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_VOTE);
    uint32_t drop = hw->added_votes;
    if (live != UINT32_MAX) {
        /* Never drop shared wrap2 common bits while backlight (BIT 6), UART14 (BIT 10), or any sibling SE is voted. */
        if (live & ELDEN_AUD_GCC_SIBLINGS) drop &= ~ELDEN_AUD_GCC_COMMON;
        uint32_t next = live & ~drop;
        if (next != live) wr(hw, EldenAudWinGcc, ELDEN_AUD_GCC_VOTE, next);
    }
    hw->added_votes = 0;
    return hw->io.gcc_lock(hw->io.ctx, false);
}

int elden_aud_hw_i2c_suspend(EldenAudHw *hw)
{
    if (!hw || !hw->clocks_on) return 0;
    if (!hw->io.read32 || !hw->io.write32 || !hw->io.gcc_lock) return -22;
    hw->se_ready = false;
    hw->clocks_on = false;

    if (hw->io.gcc_lock(hw->io.ctx, true) != 0) return -16;
    uint32_t live = rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_VOTE);
    uint32_t drop = ELDEN_AUD_GCC_SE1_VOTE | ELDEN_AUD_GCC_COMMON;
    if (live != UINT32_MAX) {
        /* Never drop shared wrap2 common bits while backlight (BIT 6), UART14 (BIT 10), or any sibling SE is voted. */
        if (live & ELDEN_AUD_GCC_SIBLINGS) drop &= ~ELDEN_AUD_GCC_COMMON;
        uint32_t next = live & ~drop;
        if (next != live) wr(hw, EldenAudWinGcc, ELDEN_AUD_GCC_VOTE, next);
    }
    hw->added_votes = 0;
    return hw->io.gcc_lock(hw->io.ctx, false);
}

int elden_aud_hw_i2c_resume(EldenAudHw *hw)
{
    if (!hw || !hw->io.read32 || !hw->io.write32 || !hw->io.delay_us || !hw->io.gcc_lock) return -22;
    if (hw->clocks_on && hw->se_ready) return 0;

    if (hw->io.gcc_lock(hw->io.ctx, true) != 0) return -16;
    uint32_t live = rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_VOTE);
    if (live == UINT32_MAX) {
        (void)hw->io.gcc_lock(hw->io.ctx, false);
        return -5;
    }
    const uint32_t want_mask = ELDEN_AUD_GCC_COMMON | ELDEN_AUD_GCC_SE1_VOTE;
    hw->added_votes = want_mask & ~live;
    const uint32_t next = live | want_mask;
    if (next != live) wr(hw, EldenAudWinGcc, ELDEN_AUD_GCC_VOTE, next);
    bool vote_ok = (rd(hw, EldenAudWinGcc, ELDEN_AUD_GCC_VOTE) == next);
    int uerr = hw->io.gcc_lock(hw->io.ctx, false);
    if (!vote_ok || uerr) return -5;
    hw->clocks_on = true;

    static const struct { uint32_t reg; bool hw_ctl; } branches[5] = {
        { ELDEN_AUD_GCC_HALT_MAHB, true  },
        { ELDEN_AUD_GCC_HALT_SAHB, true  },
        { ELDEN_AUD_GCC_HALT_CORE, false },
        { ELDEN_AUD_GCC_HALT_C2X,  false },
        { ELDEN_AUD_GCC_HALT_S1,   false },
    };
    for (unsigned i = 0; i < 5u; ++i) {
        bool up = false;
        for (unsigned n = 0; n < 2000u; ++n) {
            if (branch_running(rd(hw, EldenAudWinGcc, branches[i].reg), branches[i].hw_ctl)) {
                up = true;
                break;
            }
            udelay(hw, 10u);
        }
        if (!up) {
            (void)elden_aud_hw_i2c_suspend(hw);
            return -110;
        }
    }

    if (rd(hw, EldenAudWinSe, ELDEN_GENI_STATUS) & 1u) {
        wr(hw, EldenAudWinSe, GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
        for (unsigned n = 0; n < 100u && (rd(hw, EldenAudWinSe, ELDEN_GENI_STATUS) & 1u); ++n) udelay(hw, 10u);
        wr(hw, EldenAudWinSe, GENI_M_IRQ_CLEAR, 0xffffffffu);
    }
    if (!(rd(hw, EldenAudWinSe, GENI_CLK_CFG) & 1u) || !rd(hw, EldenAudWinSe, GENI_SCL_COUNTERS)) {
        wr(hw, EldenAudWinSe, ELDEN_GENI_CGC_CTRL, rd(hw, EldenAudWinSe, ELDEN_GENI_CGC_CTRL) | 0x7fu);
        wr(hw, EldenAudWinSe, ELDEN_GENI_DMA_GENERAL_CFG, rd(hw, EldenAudWinSe, ELDEN_GENI_DMA_GENERAL_CFG) | 0xfu);
        wr(hw, EldenAudWinSe, ELDEN_GENI_OUTPUT_CTRL, 0x7fu);
        wr(hw, EldenAudWinSe, ELDEN_GENI_FORCE_DEFAULT, 1u);
        wr(hw, EldenAudWinSe, ELDEN_GENI_GSI_EVENT_EN, 0u);
        wr(hw, EldenAudWinSe, ELDEN_GENI_CLK_SEL, 0u);
        wr(hw, EldenAudWinSe, GENI_CLK_CFG, ELDEN_GENI_I2C_CLK_CFG);
        wr(hw, EldenAudWinSe, GENI_SCL_COUNTERS, ELDEN_GENI_I2C_SCL_400K);
    }
    wr(hw, EldenAudWinSe, GENI_M_IRQ_CLEAR, 0xffffffffu);

    const GeniIo gio = { geni_rd, geni_wr, hw };
    if (geni_i2c_prepare(&hw->geni, &gio, 0u, &hw->se_config) != 0) {
        (void)elden_aud_hw_i2c_suspend(hw);
        return -19;
    }
    hw->se_ready = true;
    return 0;
}

int elden_aud_hw_set_reset(EldenAudHw *hw, uint8_t channel, bool assert_reset)
{
    if (!hw) return -22;
    const enum EldenAudWin w = (channel == 0u) ? EldenAudWinPinRstL : EldenAudWinPinRstR;
    /* ACTIVE_LOW: assert_reset=true -> drive LOW (0); release -> drive HIGH (1). */
    return apply_pin(hw, w, 0u, 2u, ELDEN_TLMM_PULL_NONE, true, !assert_reset, false);
}

int elden_aud_hw_set_mi2s_pins(EldenAudHw *hw, bool active)
{
    if (!hw) return -22;
    const uint8_t func = active ? 1u : 0u;
    const uint8_t drive = active ? 8u : 2u;
    const uint8_t pull = active ? ELDEN_TLMM_PULL_NONE : ELDEN_TLMM_PULL_DOWN;
    int rc = 0;
    rc |= apply_pin(hw, EldenAudWinPinSck, func, drive, pull, false, false, false);
    rc |= apply_pin(hw, EldenAudWinPinWs,  func, drive, pull, false, false, false);
    rc |= apply_pin(hw, EldenAudWinPinSd1, func, drive, pull, false, false, false);
    return rc ? -5 : 0;
}

static int i2c_xfer(EldenAudHw *hw, uint8_t addr, const uint8_t *tx, uint32_t tx_len, uint32_t rx_len, uint32_t *rx_out)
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
                if (r == GeniUncertainIrq) hw->se_ready = false;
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
    return -110;
}

int elden_aud_hw_i2c_read16(EldenAudHw *hw, uint8_t addr, uint8_t reg, uint16_t *val)
{
    if (!val) return -22;
    uint32_t rx = 0;
    int rc = i2c_xfer(hw, addr, &reg, 1u, 2u, &rx);
    if (rc) return rc;
    /* AW88461 is 16-bit BIG-ENDIAN; GeniI2c packs first wire byte in rx[7:0], second in rx[15:8]. */
    *val = (uint16_t)(((rx & 0xffu) << 8) | ((rx >> 8) & 0xffu));
    return 0;
}

int elden_aud_hw_i2c_write16(EldenAudHw *hw, uint8_t addr, uint8_t reg, uint16_t val)
{
    const uint8_t buf[3] = { reg, (uint8_t)(val >> 8), (uint8_t)(val & 0xffu) };
    return i2c_xfer(hw, addr, buf, 3u, 0u, NULL);
}

static unsigned smmu_addr_bits(unsigned code)
{
    switch (code) {
    case 0: return 32; case 1: return 36; case 2: return 40;
    case 3: return 42; case 4: return 44; case 5: return 48;
    default: return 0;
    }
}

int elden_aud_hw_smmu_map_audio(EldenAudHw *hw, uint64_t dma_pa, uint64_t dma_bytes)
{
    if (!hw || !dma_bytes) return -22;
    const uint32_t idr0 = rd(hw, EldenAudWinSmmu, 0x20u);
    const uint32_t idr1 = rd(hw, EldenAudWinSmmu, 0x24u);
    const uint32_t idr2 = rd(hw, EldenAudWinSmmu, 0x28u);
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12))) return -19;
    for (unsigned sh = 0; sh <= 8u; sh += 4u) {
        unsigned bits = smmu_addr_bits((idr2 >> sh) & 15u);
        if (!bits || dma_pa >= (1ull << bits) || dma_bytes > (1ull << bits) - dma_pa) return -19;
    }

    uint32_t count = idr0 & 255u;
    const uint32_t banks = idr1 & 255u;
    const uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || !count || pages > 128u || banks < 2u || banks > 128u ||
        (uint64_t)(pages + banks) * 4096u > ELDEN_AUD_SMMU_BYTES) {
        return -19;
    }
    if (count > ELDEN_AUD_SMMU_GROUPS) count = ELDEN_AUD_SMMU_GROUPS;

    /* Find UFS storage SID 0x60 bypass bank (CB0) and confirm it is truly bypass (never write bank regs). */
    unsigned ufs_matches = 0;
    uint32_t bypass_bank = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t smr = rd(hw, EldenAudWinSmmu, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        uint32_t mask = (smr >> 16) & 0x7fffu;
        if (((smr ^ ELDEN_AUD_SMMU_UFS_SID) & 0x7fffu & ~mask) != 0u) continue;
        uint32_t s2cr = rd(hw, EldenAudWinSmmu, 0xc00u + 4u * i);
        if (++ufs_matches > 1u || mask != 0u || ((s2cr >> 16) & 3u) != 0u || (s2cr & 255u) >= banks) return -1;
        bypass_bank = s2cr & 255u;
    }
    if (ufs_matches != 1u) return -1;
    const uint32_t cb_sctlr = rd(hw, EldenAudWinSmmu, (pages + bypass_bank) * 4096u);
    const uint32_t cb_cbar  = rd(hw, EldenAudWinSmmu, 0x1000u + 4u * bypass_bank);
    const uint32_t cb_cba2r = rd(hw, EldenAudWinSmmu, 0x1800u + 4u * bypass_bank);
    if (cb_sctlr == UINT32_MAX || cb_cbar == UINT32_MAX || cb_cba2r == UINT32_MAX ||
        (cb_sctlr & 1u) != 0u || ((cb_cbar >> 16) & 3u) != 1u || (cb_cba2r & 1u) != 1u) {
        return -1;
    }

    /* Phase 1: Plan all 4 audio SIDs strictly onto free slots >= ELDEN_AUD_SMMU_MIN_SLOT (9) before ANY write! */
    uint32_t plan_slot[ELDEN_AUD_SID_COUNT];
    bool plan_reuse[ELDEN_AUD_SID_COUNT];
    for (unsigned s = 0; s < ELDEN_AUD_SID_COUNT; ++s) {
        const uint16_t sid = kAudioSids[s];
        uint32_t free_slot = 0xffffffffu;
        bool reused = false;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t smr = rd(hw, EldenAudWinSmmu, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (i >= ELDEN_AUD_SMMU_MIN_SLOT && free_slot == 0xffffffffu) {
                    bool taken_by_earlier = false;
                    for (unsigned prev = 0; prev < s; ++prev) {
                        if (plan_slot[prev] == i) taken_by_earlier = true;
                    }
                    if (!taken_by_earlier) free_slot = i;
                }
                continue;
            }
            uint32_t mask = (smr >> 16) & 0x7fffu;
            if (((smr ^ sid) & 0x7fffu & ~mask) != 0u) continue;
            uint32_t s2cr = rd(hw, EldenAudWinSmmu, 0xc00u + 4u * i);
            if (reused || mask != 0u || ((s2cr >> 16) & 3u) != 0u || (s2cr & 255u) != bypass_bank) {
                return -16; /* conflicting foreign mapping */
            }
            reused = true;
            free_slot = i;
        }
        if (free_slot == 0xffffffffu) return -28;
        plan_slot[s] = free_slot;
        plan_reuse[s] = reused;
    }

    /* Phase 2: Commit S2CR before SMR with readback verification. */
    for (unsigned s = 0; s < ELDEN_AUD_SID_COUNT; ++s) {
        const uint32_t slot = plan_slot[s];
        const uint32_t smr = 0x80000000u | kAudioSids[s];
        if (!plan_reuse[s]) {
            wr(hw, EldenAudWinSmmu, 0xc00u + 4u * slot, bypass_bank);
            if (rd(hw, EldenAudWinSmmu, 0xc00u + 4u * slot) != bypass_bank) return -5;
            wr(hw, EldenAudWinSmmu, 0x800u + 4u * slot, smr);
        }
        if (rd(hw, EldenAudWinSmmu, 0x800u + 4u * slot) != smr ||
            rd(hw, EldenAudWinSmmu, 0xc00u + 4u * slot) != bypass_bank) {
            return -5;
        }
        hw->smmu_slots[s] = slot;
        hw->smmu_reused[s] = plan_reuse[s];
    }
    hw->smmu_bank = bypass_bank;
    hw->smmu_mapped = true;
    return 0;
}

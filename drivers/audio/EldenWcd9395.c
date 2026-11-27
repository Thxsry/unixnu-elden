/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) WCD9395 + SoundWire2 + LPASS TX/VA Macro + LPI TLMM + RPMh rails driver. */
#include "EldenWcd9395.h"
#include <string.h>

/* SM8750 cmd-db & APPS RSC DRV2 constants (verified against Sm8750Rpmh.h/.c). */
#define CMDDB_MAGIC           0x0c0330dbu
#define CMDDB_SLAVES          8u
#define CMDDB_DATA_OFF        144u
#define CMDDB_ENTRY_BYTES     24u
#define CMDDB_SLAVE_VRM       4u

#define RSC_ID_OFF            0x00u
#define RSC_CFG_OFF           0x0cu
#define RSC_TCS_BASE          0x0d00u
#define RSC_TCS_STRIDE        0x02a0u
#define RSC_ACTIVE_TCS_CNT    3u
#define RSC_IRQ_ENABLE        (RSC_TCS_BASE + 0x0u)
#define RSC_IRQ_STATUS        (RSC_TCS_BASE + 0x4u)
#define RSC_IRQ_CLEAR         (RSC_TCS_BASE + 0x8u)
#define RSC_MSGID_WRITE       0x00010108u
#define RSC_CMD_COMPLETE      0x00010100u
#define RSC_AMC_ENABLE        0x00010000u
#define RSC_AMC_TRIGGER       0x01000000u

/* AP TLMM bits (matching EldenAudioHw.h). */
#define AP_TLMM_OE            (1u << 9)
#define AP_TLMM_EGPIO_PRESENT (1u << 11)
#define AP_TLMM_EGPIO_ENABLE  (1u << 12)
#define AP_TLMM_OWNED_MASK    0x3fffu
#define AP_TLMM_IO_OUT        (1u << 1)

/* SoundWire slave DPn registers (sdw_registers.h). */
#define SDW_DP_PORTCTRL(n)      (uint16_t)(0x0002u + 0x100u * (n))
#define SDW_DP_BLOCKCTRL1(n)    (uint16_t)(0x0003u + 0x100u * (n))
#define SDW_DP_PREPARESTATUS(n) (uint16_t)(0x0004u + 0x100u * (n))
#define SDW_DP_PREPARECTRL(n)   (uint16_t)(0x0005u + 0x100u * (n))
#define SDW_DP_CHEN(n, b)       (uint16_t)(0x0020u + 0x100u * (n) + 0x10u * (b))
#define SDW_DP_SAMP1(n, b)      (uint16_t)(0x0022u + 0x100u * (n) + 0x10u * (b))
#define SDW_DP_OFF1(n, b)       (uint16_t)(0x0024u + 0x100u * (n) + 0x10u * (b))
#define SDW_DP_LANE(n, b)       (uint16_t)(0x0028u + 0x100u * (n) + 0x10u * (b))

static uint32_t rd(const EldenWcd9395 *w, enum EldenWcdWin win, uint32_t off)
{
    return w->io.read32(w->io.ctx, win, off);
}

static void wr(const EldenWcd9395 *w, enum EldenWcdWin win, uint32_t off, uint32_t val)
{
    w->io.write32(w->io.ctx, win, off, val);
}

static void udelay(const EldenWcd9395 *w, unsigned us)
{
    w->io.delay_us(w->io.ctx, us);
}

static void reg_rmw(const EldenWcd9395 *w, enum EldenWcdWin win, uint32_t off, uint32_t mask, uint32_t val)
{
    uint32_t cur = rd(w, win, off);
    wr(w, win, off, (cur & ~mask) | (val & mask));
}

int elden_wcd_init(EldenWcd9395 *w, const EldenWcdIo *io)
{
    if (!w || !io || !io->read32 || !io->write32 || !io->delay_us || !io->rpmh_lock) {
        return -22;
    }
    memset(w, 0, sizeof(*w));
    w->io = *io;
    w->rpmh_tcs = 0xffffffffu;
    w->tx_muted = true;
    return 0;
}

/* ---------------- SM8750 cmd-db VRM lookup + APPS RSC DRV2 active vote ---------------- */

static int cmddb_find_vrm(const EldenWcd9395 *w, const char *name, uint32_t *out_addr)
{
    if (!name || !out_addr) return -22;
    uint8_t key[8] = {0};
    unsigned len = 0;
    while (len < 8u && name[len]) {
        key[len] = (uint8_t)name[len];
        ++len;
    }
    if (!len || name[len]) return -22;
    if (rd(w, EldenWcdWinCmdDb, 4u) != CMDDB_MAGIC) return -19;

    const uint32_t k0 = (uint32_t)key[0] | ((uint32_t)key[1] << 8) |
                        ((uint32_t)key[2] << 16) | ((uint32_t)key[3] << 24);
    const uint32_t k1 = (uint32_t)key[4] | ((uint32_t)key[5] << 8) |
                        ((uint32_t)key[6] << 16) | ((uint32_t)key[7] << 24);

    for (unsigned s = 0; s < CMDDB_SLAVES; ++s) {
        const uint32_t h0 = rd(w, EldenWcdWinCmdDb, 8u + 16u * s);
        const uint32_t h1 = rd(w, EldenWcdWinCmdDb, 12u + 16u * s);
        const uint32_t slv_id = h0 & 0xffffu;
        if (!slv_id) break;
        if (slv_id != CMDDB_SLAVE_VRM) continue;

        const uint32_t table = CMDDB_DATA_OFF + ((h0 >> 16) & 0xffffu);
        const uint32_t count = (h1 >> 16) & 0xffffu;
        if ((table & 3u) || table > ELDEN_WCD_CMDDB_BYTES ||
            count > (ELDEN_WCD_CMDDB_BYTES - table) / CMDDB_ENTRY_BYTES) {
            return -71;
        }
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t e = table + i * CMDDB_ENTRY_BYTES;
            if (rd(w, EldenWcdWinCmdDb, e) == k0 && rd(w, EldenWcdWinCmdDb, e + 4u) == k1) {
                const uint32_t addr = rd(w, EldenWcdWinCmdDb, e + 16u);
                if ((addr >> 16) != CMDDB_SLAVE_VRM || (addr & 15u) != 0u) return -71;
                *out_addr = addr;
                return 0;
            }
        }
    }
    return -19;
}

static int rsc_wr_checked(const EldenWcd9395 *w, uint32_t reg, uint32_t val)
{
    wr(w, EldenWcdWinRsc, reg, val);
    for (unsigned i = 0; i < 100u; ++i) {
        if (rd(w, EldenWcdWinRsc, reg) == val) return 0;
        udelay(w, 1u);
    }
    return -5;
}

typedef struct { uint32_t addr, data; } RpmhCmd;

static int rsc_send_active(EldenWcd9395 *w, const RpmhCmd *cmds, unsigned n)
{
    if (!cmds || !n || n > 16u) return -22;
    const uint32_t hw = rd(w, EldenWcdWinRsc, RSC_ID_OFF);
    const uint32_t cfg = rd(w, EldenWcdWinRsc, RSC_CFG_OFF);
    const uint32_t major = (hw >> 16) & 0xffu;
    const uint32_t ntcs = (cfg >> 12) & 0x3fu; /* DRV2 field at [17:12] */
    const uint32_t ncmd = (cfg >> 27) & 0x1fu;
    if ((major != 2u && major != 3u) || ntcs < 3u || ntcs > 16u || ncmd < 3u || ncmd > 16u || n > ncmd) {
        return -95;
    }

    const uint32_t o_wait   = (major == 2u) ? 0x10u : 0x20u;
    const uint32_t o_ctrl   = (major == 2u) ? 0x14u : 0x24u;
    const uint32_t o_status = (major == 2u) ? 0x18u : 0x28u;
    const uint32_t o_en     = (major == 2u) ? 0x1cu : 0x2cu;
    const uint32_t o_msgid  = (major == 2u) ? 0x30u : 0x34u;
    const uint32_t stride   = (major == 2u) ? 20u   : 24u;

    uint32_t slot = 0;
    for (; slot < RSC_ACTIVE_TCS_CNT; ++slot) {
        const uint32_t b = RSC_TCS_BASE + slot * RSC_TCS_STRIDE;
        if (!rd(w, EldenWcdWinRsc, b + o_ctrl) && !rd(w, EldenWcdWinRsc, b + o_en) &&
            !rd(w, EldenWcdWinRsc, b + o_wait) && !(rd(w, EldenWcdWinRsc, RSC_IRQ_STATUS) & (1u << slot)) &&
            rd(w, EldenWcdWinRsc, b + o_status) == 1u) {
            break;
        }
    }
    if (slot == RSC_ACTIVE_TCS_CNT) return -16;
    w->rpmh_tcs = slot;

    const uint32_t base = RSC_TCS_BASE + slot * RSC_TCS_STRIDE;
    const uint32_t bit = 1u << slot;
    const uint32_t mask = (1u << n) - 1u;
    const uint32_t irq_saved = rd(w, EldenWcdWinRsc, RSC_IRQ_ENABLE);
    int rc = rsc_wr_checked(w, RSC_IRQ_ENABLE, irq_saved & ~bit);
    if (rc) return rc;

    for (unsigned i = 0; !rc && i < n; ++i) {
        const uint32_t at = base + o_msgid + i * stride;
        rc = rsc_wr_checked(w, at, RSC_MSGID_WRITE);
        if (!rc) rc = rsc_wr_checked(w, at + 4u, cmds[i].addr);
        if (!rc) rc = rsc_wr_checked(w, at + 8u, cmds[i].data);
    }
    if (!rc) rc = rsc_wr_checked(w, base + o_wait, mask);
    if (!rc) rc = rsc_wr_checked(w, base + o_en, mask);
    if (!rc) rc = rsc_wr_checked(w, base + o_ctrl, RSC_AMC_ENABLE);
    if (!rc) {
        wr(w, EldenWcdWinRsc, base + o_ctrl, RSC_AMC_ENABLE | RSC_AMC_TRIGGER);
        rc = -110;
        for (unsigned p = 0; p < 500u; ++p) {
            udelay(w, 1000u);
            if (rd(w, EldenWcdWinRsc, base + o_status) != 1u) continue;
            bool done = true;
            for (unsigned i = 0; i < n; ++i) {
                uint32_t st = rd(w, EldenWcdWinRsc, base + o_msgid + 12u + i * stride);
                if (st == UINT32_MAX || (st & RSC_CMD_COMPLETE) != RSC_CMD_COMPLETE) {
                    done = false;
                    break;
                }
            }
            if (done) {
                rc = 0;
                break;
            }
        }
        /* Leave a timed-out TCS triggered & masked (never reuse an uncompleted TCS). */
        if (rc) return rc;
    }

    if (rsc_wr_checked(w, base + o_ctrl, RSC_AMC_ENABLE) || rsc_wr_checked(w, base + o_ctrl, 0u) ||
        rsc_wr_checked(w, base + o_en, 0u) || rsc_wr_checked(w, base + o_wait, 0u)) {
        return -5;
    }
    wr(w, EldenWcdWinRsc, RSC_IRQ_CLEAR, bit);
    uint32_t cur_irq = rd(w, EldenWcdWinRsc, RSC_IRQ_ENABLE);
    if (rsc_wr_checked(w, RSC_IRQ_ENABLE, (cur_irq & ~bit) | (irq_saved & bit))) return -5;
    return rc;
}

int elden_wcd_enable_rails(EldenWcd9395 *w)
{
    if (!w) return -22;
    uint32_t a_ldo = 0, a_bob = 0, a_ldoi2 = 0;
    int rc = cmddb_find_vrm(w, "ldob15", &a_ldo);
    if (rc != 0) return rc;

    /* PM8550 (pmic-id="b") BOB1 is named "bobb1" in SM8750 cmd-db; fallback to "bob1" / "B1b". */
    if (cmddb_find_vrm(w, "bobb1", &a_bob) != 0 &&
        cmddb_find_vrm(w, "bob1", &a_bob) != 0) {
        (void)cmddb_find_vrm(w, "B1b", &a_bob);
    }
    /* Optional vdd-px-supply (1.2 V IO rail on TB322FC DTS: vreg_l2i_1p2 = "ldoi2"). */
    (void)cmddb_find_vrm(w, "ldoi2", &a_ldoi2);
    w->vrm_ldob15 = a_ldo;
    w->vrm_bob1 = a_bob;
    w->vrm_ldoi2 = a_ldoi2;

    RpmhCmd cmds[9];
    unsigned n = 0;
    /* ldob15: 1.800 V, PMIC5_LDO_MODE_HPM (7), enable (1). */
    cmds[n++] = (RpmhCmd){ a_ldo + 8u, 7u };
    cmds[n++] = (RpmhCmd){ a_ldo + 0u, 1800u };
    cmds[n++] = (RpmhCmd){ a_ldo + 4u, 1u };
    /* bob1 (vdd-mic-bias): 3.296 V (within 3.008..4.000 V), PMIC5_BOB_MODE_PWM/HPM (7), enable (1). */
    if (a_bob) {
        cmds[n++] = (RpmhCmd){ a_bob + 8u, 7u };
        cmds[n++] = (RpmhCmd){ a_bob + 0u, 3296u };
        cmds[n++] = (RpmhCmd){ a_bob + 4u, 1u };
    }
    /* ldoi2 (vdd-px-supply): 1.200 V, PMIC5_LDO_MODE_HPM (7), enable (1). */
    if (a_ldoi2) {
        cmds[n++] = (RpmhCmd){ a_ldoi2 + 8u, 7u };
        cmds[n++] = (RpmhCmd){ a_ldoi2 + 0u, 1200u };
        cmds[n++] = (RpmhCmd){ a_ldoi2 + 4u, 1u };
    }

    if (w->io.rpmh_lock(w->io.ctx, true) != 0) return -16;
    rc = rsc_send_active(w, cmds, n);
    int uerr = w->io.rpmh_lock(w->io.ctx, false);
    if (rc != 0) return rc;
    if (uerr != 0) return uerr;
    udelay(w, 2000u);
    w->rails_enabled = true;
    return 0;
}

/* ---------------- AP TLMM GPIO 101 ACTIVE_LOW Reset ---------------- */

int elden_wcd_reset_codec(EldenWcd9395 *w)
{
    if (!w) return -22;
    const uint32_t before = rd(w, EldenWcdWinResetPin, 0u);
    if (before == UINT32_MAX) return -5;

    /* GPIO func 0, 16 mA (drive=7<<6), bias-disable (pull=0), output enable (BIT 9). */
    uint32_t ctl = (before & ~AP_TLMM_OWNED_MASK) | AP_TLMM_OE | (7u << 6);
    if (before & AP_TLMM_EGPIO_PRESENT) ctl |= AP_TLMM_EGPIO_PRESENT | AP_TLMM_EGPIO_ENABLE;

    wr(w, EldenWcdWinResetPin, 4u, 0u);             /* Assert reset (LOW) */
    wr(w, EldenWcdWinResetPin, 0u, ctl);
    const uint32_t after = rd(w, EldenWcdWinResetPin, 0u);
    const uint32_t check = AP_TLMM_OWNED_MASK & ~AP_TLMM_EGPIO_PRESENT;
    if ((after & check) != (ctl & check)) return -5;

    udelay(w, 20000u);                              /* 20 ms reset pulse */
    wr(w, EldenWcdWinResetPin, 4u, AP_TLMM_IO_OUT); /* Release reset (HIGH) */
    udelay(w, 20000u);                              /* 20 ms post-reset settle */
    return 0;
}

/* ---------------- SoundWire2 Polled Command FIFO ---------------- */

static uint8_t swr_next_id(EldenWcd9395 *w)
{
    w->swr_cmd_id = (w->swr_cmd_id < 14u) ? (uint8_t)(w->swr_cmd_id + 1u) : 0u;
    return w->swr_cmd_id;
}

static int swr_wait_wr_avail(const EldenWcd9395 *w)
{
    for (unsigned i = 0; i < 100u; ++i) {
        uint32_t st = rd(w, EldenWcdWinSwr2, ELDEN_SWRM_FIFO_STATUS);
        if (st == UINT32_MAX) return -5;
        if (((st >> 8) & 0x1fu) < 8u) return 0;
        udelay(w, 50u);
    }
    return -110;
}

static int swr_wait_wr_done(const EldenWcd9395 *w)
{
    for (unsigned i = 0; i < 100u; ++i) {
        uint32_t st = rd(w, EldenWcdWinSwr2, ELDEN_SWRM_FIFO_STATUS);
        if (st == UINT32_MAX) return -5;
        if (((st >> 8) & 0x1fu) == 0u) return 0;
        udelay(w, 500u);
    }
    return -110;
}

int elden_wcd_swr_write(EldenWcd9395 *w, uint8_t dev, uint16_t reg, uint8_t val)
{
    if (!w || !dev || (dev > 11u && dev != ELDEN_WCD_SWR_BROADCAST_DEV)) return -22;
    int rc = swr_wait_wr_avail(w);
    if (rc != 0) {
        ++w->swr_timeouts;
        return rc;
    }
    const bool is_bcast = (dev == ELDEN_WCD_SWR_BROADCAST_DEV);
    const uint8_t id = is_bcast ? ELDEN_WCD_SWR_BROADCAST_ID : swr_next_id(w);
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_WR_CMD, elden_swr_pack(val, dev, id, reg));
    ++w->swr_writes;
    if (is_bcast) {
        (void)swr_wait_wr_done(w);
        udelay(w, 10000u); /* Allow SoundWire broadcast bank switch frame to complete */
    }
    return 0;
}

int elden_wcd_swr_read(EldenWcd9395 *w, uint8_t dev, uint16_t reg, uint8_t *val)
{
    if (!w || !val || !dev || dev > 11u) return -22;
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        int rc = swr_wait_wr_avail(w);
        if (rc != 0) {
            ++w->swr_timeouts;
            return rc;
        }
        const uint8_t id = swr_next_id(w);
        wr(w, EldenWcdWinSwr2, ELDEN_SWRM_RD_CMD, elden_swr_pack(1u, dev, id, reg));
        for (unsigned i = 0; i < 200u; ++i) {
            uint32_t st = rd(w, EldenWcdWinSwr2, ELDEN_SWRM_FIFO_STATUS);
            if (st == UINT32_MAX) return -5;
            if ((st >> 16) & 0x1fu) {
                uint32_t v = rd(w, EldenWcdWinSwr2, ELDEN_SWRM_RD_FIFO);
                if (((v >> 8) & 0xfu) == id) {
                    *val = (uint8_t)(v & 0xffu);
                    ++w->swr_reads;
                    return 0;
                }
                wr(w, EldenWcdWinSwr2, ELDEN_SWRM_CMD_FIFO_CMD, 1u); /* flush stale entry */
                udelay(w, 500u);
                break;
            }
            udelay(w, 50u);
        }
    }
    ++w->swr_timeouts;
    return -110;
}

int elden_wcd_swr_update(EldenWcd9395 *w, uint8_t dev, uint16_t reg, uint8_t mask, uint8_t val)
{
    uint8_t cur = 0;
    int rc = elden_wcd_swr_read(w, dev, reg, &cur);
    if (rc != 0) return rc;
    return elden_wcd_swr_write(w, dev, reg, (uint8_t)((cur & ~mask) | (val & mask)));
}

/* ---------------- LPI TLMM + VA/TX Macro + SoundWire2 Master Bring-Up ---------------- */

int elden_wcd_swr_bringup(EldenWcd9395 *w)
{
    if (!w) return -22;

    /* 1. LPI TLMM (0x07760000): SM8750 uses LPI_FLAG_SLEW_RATE_SAME_REG (slew bits [12:11] in pin CFG!). */
    static const struct { uint32_t pin; uint32_t cfg; } lpi_pins[4] = {
        { 0u,  ELDEN_LPI_SWR_TX_CLK_CFG  }, /* swr_tx_clk:  0x0804 */
        { 1u,  ELDEN_LPI_SWR_TX_DATA_CFG }, /* swr_tx_data: 0x0806 */
        { 2u,  ELDEN_LPI_SWR_TX_DATA_CFG }, /* swr_tx_data: 0x0806 */
        { 14u, ELDEN_LPI_SWR_TX_DATA_CFG }, /* swr_tx_data: 0x0806 */
    };
    for (unsigned i = 0; i < 4u; ++i) {
        const uint32_t off = lpi_pins[i].pin * 0x1000u;
        wr(w, EldenWcdWinLpi, off, lpi_pins[i].cfg);
        if (rd(w, EldenWcdWinLpi, off) == UINT32_MAX) return -5;
    }

    /* 2. VA Macro (0x07660000): fsgen broadcast + mic clk div1 + SWR master clock reset pulse. */
    if (rd(w, EldenWcdWinVa, 0x00u) == UINT32_MAX) return -5;
    reg_rmw(w, EldenWcdWinVa, 0x00u, 1u, 1u);       /* MCLK_CONTROL enable */
    reg_rmw(w, EldenWcdWinVa, 0x04u, 3u, 3u);       /* FS_CNT enable + clear */
    reg_rmw(w, EldenWcdWinVa, 0x04u, 3u, 1u);       /* FS_CNT enable (release clear) */
    reg_rmw(w, EldenWcdWinVa, 0x80u, 2u, 2u);       /* TOP_CFG0 FS_BROADCAST_EN */
    for (uint32_t r = 0xd0u; r <= 0xd8u; r += 4u) {
        reg_rmw(w, EldenWcdWinVa, r, 0xeeu, 0xccu); /* SWR_MIC_CTL0..2 div1 */
    }
    reg_rmw(w, EldenWcdWinVa, 0x08u, 2u, 2u);       /* SWR_RESET assert */
    reg_rmw(w, EldenWcdWinVa, 0x08u, 1u, 1u);       /* SWR_CLK enable */
    reg_rmw(w, EldenWcdWinVa, 0x08u, 2u, 0u);       /* SWR_RESET deassert */

    /* 3. TX Macro (0x06ae0000): 9.6 MHz freq flag + MCLK + FS_CNT + SWR clk reset pulse. */
    if (rd(w, EldenWcdWinTx, 0x00u) == UINT32_MAX) return -5;
    reg_rmw(w, EldenWcdWinTx, 0x90u, 1u, 1u);       /* TOP_CSR_FREQ_MCLK */
    reg_rmw(w, EldenWcdWinTx, 0x00u, 1u, 1u);       /* MCLK_CONTROL enable */
    reg_rmw(w, EldenWcdWinTx, 0x04u, 1u, 1u);       /* FS_CNT_CONTROL enable */
    reg_rmw(w, EldenWcdWinTx, 0x08u, 2u, 2u);       /* SWR_RESET assert */
    reg_rmw(w, EldenWcdWinTx, 0x08u, 1u, 1u);       /* SWR_CLK enable */
    reg_rmw(w, EldenWcdWinTx, 0x08u, 2u, 0u);       /* SWR_RESET deassert */

    /* 4. SoundWire2 Master (0x07630000, qcom,soundwire-v2.1.0). */
    w->swr_ver = rd(w, EldenWcdWinSwr2, ELDEN_SWRM_HW_VERSION);
    if (w->swr_ver == UINT32_MAX || (w->swr_ver >> 24) != 2u) return -19;

    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_SW_RESET, 1u);
    udelay(w, 1000u);
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_FRAME_CTRL(0u), (1u << 3) | 7u); /* 50 rows x 16 cols */
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_FRAME_CTRL(1u), (1u << 3) | 7u);
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_ENUM_CFG, 1u);                   /* Auto enumeration */
    reg_rmw(w, EldenWcdWinSwr2, ELDEN_SWRM_MCP_CFG, 0x1fu << 17, 0x1fu << 17); /* No-ping limit */
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_LINK_MGR_EE, 1u);                /* CPU EE */
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_CLK_CTRL, 1u);                   /* CLK_START */
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_CMD_FIFO_CFG, 7u | (1u << 31));  /* 7 retries + continue on ignore */
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_COMP_CFG, 1u);
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_COMP_CFG, 2u);
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_IRQ_CLEAR, 0xffffffffu);
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_IRQ_CPU_EN, 0x1ffffu);
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_COMP_CFG, 3u);                   /* ENABLE | PULSE */

    bool link_up = false;
    for (unsigned i = 0; i < 500u; ++i) {
        w->swr_link_status = rd(w, EldenWcdWinSwr2, ELDEN_SWRM_LINK_STATUS);
        if (w->swr_link_status != UINT32_MAX && (w->swr_link_status & 1u)) {
            link_up = true;
            break;
        }
        udelay(w, 1000u);
    }
    if (!link_up) return -110;

    /* 5. Wait for WCD9395 TX slave to attach and enumerate (dev_num 1..10). */
    uint32_t slaves = 0;
    for (unsigned i = 0; i < 200u; ++i) {
        slaves = rd(w, EldenWcdWinSwr2, ELDEN_SWRM_MCP_SLV_STATUS);
        if (slaves != UINT32_MAX && (slaves & 0x3fffcu)) break;
        udelay(w, 5000u);
    }
    w->swr_slaves = slaves;
    if (slaves == UINT32_MAX || !(slaves & 0x3fffcu)) return -19;

    uint8_t dev = 0;
    for (uint8_t d = 1u; d <= 10u; ++d) {
        if (((slaves >> (2u * d)) & 3u) != 0u) {
            dev = d;
            break;
        }
    }
    if (!dev) return -19;
    w->swr_dev_num = dev;
    w->swr_dev_id1 = rd(w, EldenWcdWinSwr2, ELDEN_SWRM_ENUM_DEV_ID1(dev));
    w->swr_dev_id2 = rd(w, EldenWcdWinSwr2, ELDEN_SWRM_ENUM_DEV_ID2(dev));

    /* Set WCD host clock div2 ctl on both banks (matches wcd-common.c wcd_bus_config()). */
    (void)elden_wcd_swr_write(w, dev, ELDEN_WCD_REG_SCP_CLK_DIV2_B0, 0x01u);
    (void)elden_wcd_swr_write(w, dev, ELDEN_WCD_REG_SCP_CLK_DIV2_B1, 0x01u);

    /* Probe codec identity registers (non-fatal if one lags, recorded for diagnostics). */
    uint8_t id0 = 0, id1 = 0, s0 = 0, s1 = 0, ef = 0;
    if (elden_wcd_swr_read(w, dev, ELDEN_WCD_REG_EFUSE_REG_0, &ef) == 0) w->efuse0 = ef;
    if (elden_wcd_swr_read(w, dev, ELDEN_WCD_REG_CHIP_ID0, &id0) == 0) w->chip_id0 = id0;
    if (elden_wcd_swr_read(w, dev, ELDEN_WCD_REG_CHIP_ID1, &id1) == 0) w->chip_id1 = id1;
    if (elden_wcd_swr_read(w, dev, ELDEN_WCD_REG_SCP_DEVID0, &s0) == 0 &&
        elden_wcd_swr_read(w, dev, ELDEN_WCD_REG_SCP_DEVID1, &s1) == 0) {
        w->scp_dev_id = (uint16_t)((uint16_t)s0 | ((uint16_t)s1 << 8));
    }
    w->swr_ready = true;
    return 0;
}

/* ---------------- WCD9395 io_init + AMIC1/AMIC4 ADC + SoundWire Port + TX Macro DEC0/1 ---------------- */

int elden_wcd_codec_configure(EldenWcd9395 *w, uint8_t channels, uint8_t adc_gain)
{
    if (!w || !w->swr_ready || !w->swr_dev_num) return -19;
    if (channels != 1u && channels != 2u) channels = 2u;
    if (adc_gain < 1u) adc_gain = ELDEN_WCD_DEFAULT_ADC_GAIN;
    if (adc_gain > 20u) adc_gain = 20u;

    const uint8_t dev = w->swr_dev_num;
    const uint8_t ch_mask = (channels == 2u) ? 0x03u : 0x01u;

    /* 1. WCD9395 io_init() sequence (verified line-for-line against kernel-h0cheung wcd939x.c:361-414). */
    int rc = 0;
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_BIAS, 0x80u, 0x80u); /* ANALOG_BIAS_EN */
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_BIAS, 0x40u, 0x40u); /* PRECHRG_EN */
    if (rc) return -5;
    udelay(w, 10000u); /* 10 ms HW requirement */
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_BIAS, 0x40u, 0x00u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_HPH_RDAC_HD2_L, 0x3fu, 0x15u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_HPH_RDAC_HD2_R, 0x3fu, 0x15u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_CDC_DMIC_CTL, 0x02u, 0x02u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_FE_ICTRL_STG2CASC, 0xffu, 0x14u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_FE_ICTRL_STG2MAIN, 0x1fu, 0x08u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_MICB1_TEST_CTL_1, 0xe0u, 0xe0u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_MICB2_TEST_CTL_1, 0xe0u, 0xe0u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_MICB3_TEST_CTL_1, 0xe0u, 0xe0u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_MICB4_TEST_CTL_1, 0xe0u, 0xe0u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_TX_3_4_TEST_EN2, 0x01u, 0x00u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_HPH_SURGE_EN, 0xc0u, 0x00u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_HPH_OCP_CTL, 0x12u, 0x12u);
    rc |= elden_wcd_swr_write(w, dev, ELDEN_WCD_REG_E_CFG0, 0x05u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_CDC_AMIC_CTL, 0x0fu, 0x0fu); /* AMIC mode */
    if (rc) return -5;

    /* 2. MICBIAS1 (2.0 V, AMIC1) & MICBIAS4 (2.0 V, AMIC4) + TX analog/digital clocks. */
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_MICB1, 0x3fu, ELDEN_WCD_MICBIAS_2P0V_CTL);
    if (channels == 2u) {
        rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_MICB4, 0x3fu, ELDEN_WCD_MICBIAS_2P0V_CTL);
    }
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_CDC_DIG_CLK_CTL, 0xf0u, 0xf0u); /* TXD0..3 CLK */
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_CDC_ANA_CLK_CTL, 0x18u, 0x18u); /* ANA_TX + DIV2 */
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_CDC_ANA_TX_CLK_CTL, 0x01u, 0x01u); /* TXSCBIAS */
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_MICB1_TEST_CTL_2, 0x07u, 0x01u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_MICB2_TEST_CTL_2, 0x07u, 0x01u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_MICB3_TEST_CTL_2, 0x07u, 0x01u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_MICB4_TEST_CTL_2, 0x07u, 0x01u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_MICB1, 0xc0u, 0x40u); /* MICB1 ENABLE */
    if (channels == 2u) {
        rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_MICB4, 0xc0u, 0x40u); /* MICB4 ENABLE */
    }
    if (rc) return -5;

    /* 3. Route AMIC1 -> ADC1 (bits [2:0]=1) and AMIC4 -> ADC2 (bits [5:3]=4 if stereo). */
    const uint8_t ch12_mux = (channels == 2u) ? (uint8_t)((4u << 3) | 1u) : 1u;
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_TX_NEW_CH12_MUX, 0x3fu, ch12_mux);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_CDC_REQ_CTL, 0x03u, 0x02u); /* FS_RATE_4P8=1, NO_NOTCH=0 */
    rc |= elden_wcd_swr_write(w, dev, ELDEN_WCD_REG_SWR_TX_CLK_RATE, ELDEN_WCD_SWR_RATE_4P8M); /* 4.8 MHz both banks */

    /* HPF init pulse + TXD0/TXD1 ADC_LP mode (0x05) + analog PGA gain (1..20; 0 is mute!). */
    const uint8_t hpf_bits = (channels == 2u) ? 0x60u : 0x40u; /* HPF1_INIT | HPF2_INIT */
    const uint8_t mode_val = (channels == 2u)
        ? (uint8_t)((ELDEN_WCD_ADC_MODE_LP << 4) | ELDEN_WCD_ADC_MODE_LP)
        : ELDEN_WCD_ADC_MODE_LP;
    const uint8_t mode_msk = (channels == 2u) ? 0xffu : 0x0fu;
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_TX_CH2, hpf_bits, hpf_bits);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_TX_ANA_MODE_0_1, mode_msk, mode_val);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_CDC_DIG_CLK_CTL,
                               (channels == 2u) ? 0x30u : 0x10u, (channels == 2u) ? 0x30u : 0x10u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_TX_CH2, hpf_bits, 0x00u);
    rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_TX_CH1, 0x1fu, adc_gain);
    if (channels == 2u) {
        rc |= elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_TX_CH2, 0x1fu, adc_gain);
    }
    if (rc) return -5;

    /* 4. SoundWire Slave DP1 (ADC1..4, SDW_DPN_SIMPLE) -> Master Port 2 (TX SWR_INPUT 0..3):
     *    Program the INACTIVE bank, poll PREPARESTATUS(1) == 0, and execute a MIPI SoundWire 1.2
     *    Broadcast Bank Switch (dev=15, cmd_id=15, SCP_FRAMECTRL_B0/B1) so WCD9395 actually activates
     *    PDM TX on Lane 2! Never write HCTRL/SAMP2/OFF2 on SDW_DPN_SIMPLE DP1 (matches stream.c). */
    const uint8_t cur_bank = (uint8_t)(rd(w, EldenWcdWinSwr2, ELDEN_SWRM_MCP_STATUS) & 1u);
    const uint8_t next_bank = (uint8_t)(cur_bank ^ 1u);

    for (uint8_t dp = 2u; dp <= 4u; ++dp) {
        rc |= elden_wcd_swr_write(w, dev, SDW_DP_CHEN(dp, next_bank), 0x00u);
    }
    rc |= elden_wcd_swr_write(w, dev, SDW_DP_PORTCTRL(1u),           0x00u); /* Isoch, Normal */
    rc |= elden_wcd_swr_write(w, dev, SDW_DP_BLOCKCTRL1(1u),         0x00u); /* 1-bit PDM (bps-1=0) */
    rc |= elden_wcd_swr_write(w, dev, SDW_DP_SAMP1(1u, next_bank),   0x01u); /* si=1 (interval=2) */
    rc |= elden_wcd_swr_write(w, dev, SDW_DP_OFF1(1u, next_bank),    0x00u); /* off1=0 */
    rc |= elden_wcd_swr_write(w, dev, SDW_DP_LANE(1u, next_bank),    0x02u); /* Lane 2 */
    rc |= elden_wcd_swr_write(w, dev, SDW_DP_PREPARECTRL(1u),        ch_mask);
    if (rc) return -5;

    for (unsigned i = 0; i < 50u; ++i) {
        uint8_t pst = 0xffu;
        if (elden_wcd_swr_read(w, dev, SDW_DP_PREPARESTATUS(1u), &pst) == 0 && (pst & ch_mask) == 0u) {
            break;
        }
        udelay(w, 1000u);
    }
    rc |= elden_wcd_swr_write(w, dev, SDW_DP_CHEN(1u, next_bank), ch_mask);
    if (rc) return -5;

    /* Master Port 2 (sm8750.dtsi swr2 + qcom,tx-port-mapping = <2 2 3 4>): si=1, off=0, lane=2, hctrl=0xf0. */
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_DP_BCTRL1(2u), 0x00u);
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_DP_CTRL(2u, next_bank),  0x01u | ((uint32_t)ch_mask << 24));
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_DP_CTRL2(2u, next_bank), 0x02u);
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_DP_HCTRL(2u, next_bank), 0xf0u);

    /* Pre-bank-switch (qcom_swrm_pre_bank_switch) + MIPI Broadcast Bank Switch (sdw_bank_switch). */
    const uint8_t frame_val = (uint8_t)((1u << 3) | 7u); /* 50 rows (idx 1) x 16 cols (idx 7) = 0x0f */
    reg_rmw(w, EldenWcdWinSwr2, ELDEN_SWRM_FRAME_CTRL(next_bank), 0xffu, frame_val);
    wr(w, EldenWcdWinSwr2, ELDEN_SWRM_IRQ_CLEAR, ELDEN_SWRM_IRQ_SPECIAL_CMD_DONE);
    rc = elden_wcd_swr_write(w, ELDEN_WCD_SWR_BROADCAST_DEV,
                             next_bank ? ELDEN_WCD_REG_SCP_FRAMECTRL_B1 : ELDEN_WCD_REG_SCP_FRAMECTRL_B0,
                             frame_val);
    if (rc) return -5;
    for (unsigned i = 0; i < 50u; ++i) {
        uint8_t bank_now = (uint8_t)(rd(w, EldenWcdWinSwr2, ELDEN_SWRM_MCP_STATUS) & 1u);
        if (bank_now == next_bank) break;
        udelay(w, 1000u);
    }
    w->swr_bank = (uint8_t)(rd(w, EldenWcdWinSwr2, ELDEN_SWRM_MCP_STATUS) & 1u);

    /* 5. LPASS TX Macro (0x06ae0000): DEC0 <- SWR_MIC0 (ADC1/AMIC1), DEC1 <- SWR_MIC1 (ADC2/AMIC4).
     *    Exact lpass-tx-macro.c order: probe defaults (SEC7 / SWR_AMIC0..1) -> MUX + CFG0 (ADC_DMIC_SEL=0)
     *    -> 48 kHz + MUTE + CLK_EN -> HPF SEC2 latch (6 ms) -> TX_VOL_CTL AFTER CLK_EN (signed S8, 0x00 = 0 dB). */
    reg_rmw(w, EldenWcdWinTx, 0x42cu, 0x3fu, 0x0au); /* CDC_TX0_TX_PATH_SEC7 = 0x0a (lpass-tx-macro probe) */
    wr(w, EldenWcdWinTx, 0xd0u, 0x00u);              /* CDC_TX_TOP_CSR_SWR_AMIC0_CTL = 0 */
    wr(w, EldenWcdWinTx, 0xd4u, 0x00u);              /* CDC_TX_TOP_CSR_SWR_AMIC1_CTL = 0 */
    reg_rmw(w, EldenWcdWinTx, 0x100u, 0x0fu, 1u);   /* ADC_MUX0_CFG0 = SWR_MIC0 (idx 1) */
    reg_rmw(w, EldenWcdWinTx, 0x104u, 0x03u, 1u);   /* ADC_MUX0_CFG1 = SWR_MIC  (idx 1) */
    reg_rmw(w, EldenWcdWinTx, 0x404u, 0x80u | (3u << 5) | (3u << 1), 2u << 5); /* AMIC, 150 Hz HPF, ADC_DEFAULT */
    reg_rmw(w, EldenWcdWinTx, 0x400u, 0x3fu, 4u | 0x10u); /* 48 kHz + PGA_MUTE */
    reg_rmw(w, EldenWcdWinTx, 0x400u, 0x20u, 0x20u);      /* CLK_EN */
    reg_rmw(w, EldenWcdWinTx, 0x418u, 0x03u, 0x02u);      /* TX0_TX_PATH_SEC2 HPF_F_CHANGE */
    reg_rmw(w, EldenWcdWinTx, 0x418u, 0x03u, 0x01u);      /* TX0_TX_PATH_SEC2 HPF_ZERO_GATE */

    if (channels == 2u) {
        reg_rmw(w, EldenWcdWinTx, 0x108u, 0x0fu, 2u); /* ADC_MUX1_CFG0 = SWR_MIC1 (idx 2) */
        reg_rmw(w, EldenWcdWinTx, 0x10cu, 0x03u, 1u); /* ADC_MUX1_CFG1 = SWR_MIC  (idx 1) */
        reg_rmw(w, EldenWcdWinTx, 0x484u, 0x80u | (3u << 5) | (3u << 1), 2u << 5);
        reg_rmw(w, EldenWcdWinTx, 0x480u, 0x3fu, 4u | 0x10u);
        reg_rmw(w, EldenWcdWinTx, 0x480u, 0x20u, 0x20u);
        reg_rmw(w, EldenWcdWinTx, 0x498u, 0x03u, 0x02u);  /* TX1_TX_PATH_SEC2 HPF_F_CHANGE */
        reg_rmw(w, EldenWcdWinTx, 0x498u, 0x03u, 0x01u);  /* TX1_TX_PATH_SEC2 HPF_ZERO_GATE */
    }
    udelay(w, 6000u); /* 6 ms HW spec for TX Macro HPF settling */
    wr(w, EldenWcdWinTx, 0x40cu, 0x00u); /* TX0_TX_VOL_CTL = 0 dB AFTER CLK_EN */
    if (channels == 2u) {
        wr(w, EldenWcdWinTx, 0x48cu, 0x00u); /* TX1_TX_VOL_CTL = 0 dB AFTER CLK_EN */
    }

    w->ch_mask = ch_mask;
    w->adc_gain = adc_gain;
    w->tx_muted = true;
    w->codec_ready = true;
    return 0;
}

int elden_wcd_set_mute(EldenWcd9395 *w, bool muted)
{
    if (!w || !w->codec_ready) return -19;
    const uint32_t mbit = muted ? 0x10u : 0x00u;
    reg_rmw(w, EldenWcdWinTx, 0x400u, 0x10u, mbit);
    if (w->ch_mask & 0x02u) {
        reg_rmw(w, EldenWcdWinTx, 0x480u, 0x10u, mbit);
    }
    w->tx_muted = muted;
    return 0;
}

int elden_wcd_set_hpf(EldenWcd9395 *w, uint8_t hpf_sel)
{
    if (!w || !w->codec_ready) return -19;
    const uint32_t val = ((uint32_t)(hpf_sel & 3u)) << 5;
    reg_rmw(w, EldenWcdWinTx, 0x404u, 3u << 5, val);
    reg_rmw(w, EldenWcdWinTx, 0x418u, 0x03u, 0x02u);
    reg_rmw(w, EldenWcdWinTx, 0x418u, 0x03u, 0x01u);
    if (w->ch_mask & 0x02u) {
        reg_rmw(w, EldenWcdWinTx, 0x484u, 3u << 5, val);
        reg_rmw(w, EldenWcdWinTx, 0x498u, 0x03u, 0x02u);
        reg_rmw(w, EldenWcdWinTx, 0x498u, 0x03u, 0x01u);
    }
    udelay(w, 6000u);
    return 0;
}

int elden_wcd_suspend(EldenWcd9395 *w)
{
    if (!w) return -22;
    if (w->codec_ready && w->swr_ready && w->swr_dev_num) {
        const uint8_t dev = w->swr_dev_num;
        /* 1. Mute & gate LPASS TX Macro DEC0/DEC1 clocks. */
        reg_rmw(w, EldenWcdWinTx, 0x400u, 0x30u, 0x10u); /* PGA_MUTE=1, CLK_EN=0 */
        if (w->ch_mask & 0x02u) {
            reg_rmw(w, EldenWcdWinTx, 0x480u, 0x30u, 0x10u);
        }
        /* 2. Power down WCD9395 MICBIAS1/4, analog/digital TX clocks, and ANA_BIAS over SoundWire2. */
        (void)elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_MICB1, 0xc0u, 0x00u);
        if (w->ch_mask & 0x02u) {
            (void)elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_MICB4, 0xc0u, 0x00u);
        }
        (void)elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_CDC_ANA_TX_CLK_CTL, 0x01u, 0x00u);
        (void)elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_CDC_ANA_CLK_CTL, 0x18u, 0x00u);
        (void)elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_CDC_DIG_CLK_CTL, 0xf0u, 0x00u);
        (void)elden_wcd_swr_update(w, dev, ELDEN_WCD_REG_ANA_BIAS, 0xc0u, 0x00u);
    }
    if (w->swr_ready) {
        /* 3. Stop SoundWire2 Master and gate TX/VA Macro SWR + MCLK clocks before dropping ADSP PRM votes. */
        wr(w, EldenWcdWinSwr2, ELDEN_SWRM_IRQ_CPU_EN, 0u);
        wr(w, EldenWcdWinSwr2, ELDEN_SWRM_COMP_CFG, 0u);
        wr(w, EldenWcdWinSwr2, ELDEN_SWRM_CLK_CTRL, 0u);
        reg_rmw(w, EldenWcdWinTx, 0x08u, 1u, 0u); /* TX SWR_CLK disable */
        reg_rmw(w, EldenWcdWinTx, 0x04u, 1u, 0u); /* TX FS_CNT disable */
        reg_rmw(w, EldenWcdWinTx, 0x00u, 1u, 0u); /* TX MCLK disable */
        reg_rmw(w, EldenWcdWinVa, 0x08u, 1u, 0u); /* VA SWR_CLK disable */
        reg_rmw(w, EldenWcdWinVa, 0x04u, 1u, 0u); /* VA FS_CNT disable */
        reg_rmw(w, EldenWcdWinVa, 0x00u, 1u, 0u); /* VA MCLK disable */
    }
    /* 4. Hold AP TLMM GPIO 101 ACTIVE_LOW reset asserted while WCD9395 is idle. */
    if (rd(w, EldenWcdWinResetPin, 0u) != UINT32_MAX) {
        wr(w, EldenWcdWinResetPin, 4u, 0u);
    }
    w->codec_ready = false;
    w->swr_ready = false;
    w->tx_muted = true;
    return 0;
}

int elden_wcd_disable_rails(EldenWcd9395 *w)
{
    if (!w) return -22;
    if (!w->rails_enabled) return 0;

    RpmhCmd cmds[3];
    unsigned n = 0;
    if (w->vrm_ldob15) cmds[n++] = (RpmhCmd){ w->vrm_ldob15 + 4u, 0u };
    if (w->vrm_bob1)   cmds[n++] = (RpmhCmd){ w->vrm_bob1   + 4u, 0u };
    if (w->vrm_ldoi2)  cmds[n++] = (RpmhCmd){ w->vrm_ldoi2  + 4u, 0u };
    if (!n) {
        w->rails_enabled = false;
        return 0;
    }

    if (w->io.rpmh_lock(w->io.ctx, true) != 0) return -16;
    int rc = rsc_send_active(w, cmds, n);
    int uerr = w->io.rpmh_lock(w->io.ctx, false);
    if (rc != 0) return rc;
    if (uerr != 0) return uerr;
    w->rails_enabled = false;
    return 0;
}

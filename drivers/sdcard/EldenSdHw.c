/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) hardware layer for microSD (sdhc_2 @ 0x08804000).
 * Pure integer C11 (-mgeneral-regs-only, zero FP/SIMD, zero heap allocation). */
#include "EldenSdHw.h"

/* ---------------- cmd-db & RPMh DRV-2 constants (verified from Sm8750Rpmh.h/.c) ---------------- */
#define CMDDB_MAGIC             0x0C0330DBu
#define CMDDB_SLAVES            8u
#define CMDDB_DATA_OFF          144u
#define CMDDB_ENTRY_BYTES       24u
#define CMDDB_SLAVE_VRM         4u

#define RSC_ID_OFF              0x0000u
#define RSC_CONFIG_OFF          0x000Cu
#define RSC_DRV_ID              2u
#define RSC_TCS_BASE            0x0D00u
#define RSC_TCS_STRIDE          0x02A0u
#define RSC_ACTIVE_TCS_COUNT    3u
#define RSC_IRQ_ENABLE          (RSC_TCS_BASE + 0x00u)
#define RSC_IRQ_STATUS          (RSC_TCS_BASE + 0x04u)
#define RSC_IRQ_CLEAR           (RSC_TCS_BASE + 0x08u)
#define RSC_MSGID_WRITE         0x00010108u
#define RSC_CMD_COMPLETE        0x00010100u
#define RSC_AMC_ENABLE          0x00010000u
#define RSC_AMC_TRIGGER         0x01000000u
#define RSC_VRM_MODE_HPM        7u

/* ---------------- SMMU Stage-1 4K constants (verified from EldenSensorsSmmu.c) ---------------- */
#define PTE_TABLE_DESC          3ULL
#define PTE_LEAF_NC_RW          ((3ULL << 53) | (1ULL << 11) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 3ULL)
#define PTE_ADDR_MASK           0x0000FFFFFFFFF000ULL
#define CBAR_S1_BYPASS_S2       0x0001F300u
#define CBA2R_VA64              0x00000001u
#define TCR_32B_4K_NC_EPD1      ((2u << 30) | (1u << 23) | 0x2000u | (64u - 32u))
#define MAIR0_NC_WB             0x0000FF44u
#define SCTLR_ENABLE            0x00001067u
#define SCTLR_REQUIRED_MASK     0x00000065u
#define SCTLR_RO_TOL_MASK       0x00001002u
#define TCR2_TBI_MASK           0x00000060u

static void mem_zero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) p[i] = 0u;
}

static void mem_copy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
}

static inline uint32_t rd32(const EldenSdHw *hw, enum EldenSdHwWin w, uint32_t off)
{
    return hw->io.read32(hw->io.ctx, w, off);
}

static inline uint64_t rd64(const EldenSdHw *hw, enum EldenSdHwWin w, uint32_t off)
{
    return hw->io.read64(hw->io.ctx, w, off);
}

static inline void wr32(const EldenSdHw *hw, enum EldenSdHwWin w, uint32_t off, uint32_t v)
{
    hw->io.write32(hw->io.ctx, w, off, v);
}

static inline void wr64(const EldenSdHw *hw, enum EldenSdHwWin w, uint32_t off, uint64_t v)
{
    hw->io.write64(hw->io.ctx, w, off, v);
}

static inline void dsb(const EldenSdHw *hw)
{
    if (hw->io.barrier) hw->io.barrier(hw->io.ctx);
}

/* ---------------- Streaming cmd-db VRM lookup (zero 128 KiB RAM snapshot) ---------------- */

int elden_sd_hw_cmd_db_find_vrm(const EldenSdHw *hw, const char *name, uint32_t *out_addr)
{
    if (!hw || !name || !out_addr || !hw->io.read32) return ELDEN_SD_EINVAL;

    uint8_t key[8] = {0u};
    unsigned len = 0u;
    while (len < 8u && name[len] != '\0') {
        key[len] = (uint8_t)name[len];
        len++;
    }
    if (len == 0u || name[len] != '\0') return ELDEN_SD_EINVAL;

    uint32_t key_lo = (uint32_t)key[0] | ((uint32_t)key[1] << 8) |
                      ((uint32_t)key[2] << 16) | ((uint32_t)key[3] << 24);
    uint32_t key_hi = (uint32_t)key[4] | ((uint32_t)key[5] << 8) |
                      ((uint32_t)key[6] << 16) | ((uint32_t)key[7] << 24);

    if (rd32(hw, EldenSdWinCmdDb, 4u) != CMDDB_MAGIC) return ELDEN_SD_ENODEV;

    unsigned matches = 0u;
    uint32_t found_addr = 0u;
    for (unsigned s = 0u; s < CMDDB_SLAVES; ++s) {
        uint32_t hdr_off = 8u + 16u * s;
        uint32_t w0 = rd32(hw, EldenSdWinCmdDb, hdr_off);
        uint32_t w1 = rd32(hw, EldenSdWinCmdDb, hdr_off + 4u);
        uint32_t slv_id = w0 & 0xFFFFu;
        uint32_t tbl_off = CMDDB_DATA_OFF + ((w0 >> 16) & 0xFFFFu);
        uint32_t count = (w1 >> 16) & 0xFFFFu;
        if (slv_id == 0u) break;
        if (tbl_off > ELDEN_SD_CMDDB_BYTES ||
            count > (ELDEN_SD_CMDDB_BYTES - tbl_off) / CMDDB_ENTRY_BYTES) {
            return ELDEN_SD_EIO;
        }
        for (uint32_t i = 0u; i < count; ++i) {
            uint32_t e_off = tbl_off + i * CMDDB_ENTRY_BYTES;
            if (rd32(hw, EldenSdWinCmdDb, e_off) == key_lo &&
                rd32(hw, EldenSdWinCmdDb, e_off + 4u) == key_hi) {
                if (slv_id != CMDDB_SLAVE_VRM) return ELDEN_SD_EIO;
                uint32_t addr = rd32(hw, EldenSdWinCmdDb, e_off + 16u);
                if ((addr >> 16) != CMDDB_SLAVE_VRM || (addr & 15u) != 0u) return ELDEN_SD_EIO;
                found_addr = addr;
                matches++;
            }
        }
    }
    if (matches != 1u) return (matches == 0u) ? ELDEN_SD_ENODEV : ELDEN_SD_EIO;
    *out_addr = found_addr;
    return ELDEN_SD_OK;
}

/* ---------------- RPMh DRV-2 ACTIVE TCS transaction (respects sm8750_rpmh_drv2_owner) ---------------- */

typedef struct RpmhCmd {
    uint32_t addr;
    uint32_t data;
} RpmhCmd;

static int rpmh_wr_checked(const EldenSdHw *hw, uint32_t off, uint32_t val)
{
    wr32(hw, EldenSdWinRpmhDrv2, off, val);
    dsb(hw);
    for (unsigned i = 0u; i < 100u; ++i) {
        if (rd32(hw, EldenSdWinRpmhDrv2, off) == val) return ELDEN_SD_OK;
        hw->io.delay_us(hw->io.ctx, 1u);
    }
    return ELDEN_SD_EIO;
}

static int rpmh_send_active(EldenSdHw *hw, const RpmhCmd *cmds, unsigned n)
{
    if (!hw || !cmds || n == 0u || n > 16u) return ELDEN_SD_EINVAL;
    for (unsigned i = 0u; i < n; ++i) {
        if ((cmds[i].addr & 3u) != 0u || (cmds[i].addr >> 16) != CMDDB_SLAVE_VRM || cmds[i].data >= 0x2000u) {
            return ELDEN_SD_EINVAL;
        }
    }

    if (hw->io.rpmh_lock) {
        int lrc = hw->io.rpmh_lock(hw->io.ctx, true);
        if (lrc != 0) {
            hw->rpmh_last_rc = lrc;
            return ELDEN_SD_EBUSY;
        }
    }

    int rc = ELDEN_SD_OK;
    uint32_t rsc_id = rd32(hw, EldenSdWinRpmhDrv2, RSC_ID_OFF);
    uint32_t rsc_cfg = rd32(hw, EldenSdWinRpmhDrv2, RSC_CONFIG_OFF);
    uint32_t major = (rsc_id >> 16) & 0xFFu;
    uint32_t ntcs = (rsc_cfg >> (6u * RSC_DRV_ID)) & 0x3Fu;
    uint32_t ncmd = (rsc_cfg >> 27) & 0x1Fu;
    if ((major != 2u && major != 3u) || ntcs < 3u || ntcs > 16u || ncmd < n || ncmd > 16u) {
        rc = ELDEN_SD_EIO;
        goto out_unlock;
    }

    /* Linux rpmh_rsc_reg_offset_ver_2_7 (major==2) vs _ver_3_0 (major==3, SM8750). */
    const uint32_t off_ctrl   = (major == 2u) ? 0x10u : 0x20u;
    const uint32_t off_status = (major == 2u) ? 0x14u : 0x24u;
    const uint32_t off_enable = (major == 2u) ? 0x18u : 0x28u;
    const uint32_t off_wait   = (major == 2u) ? 0x1Cu : 0x2Cu;
    const uint32_t off_msgid  = (major == 2u) ? 0x30u : 0x34u;
    const uint32_t cmd_stride = (major == 2u) ? 20u   : 24u;

    uint32_t slot = RSC_ACTIVE_TCS_COUNT;
    for (uint32_t s = 0u; s < RSC_ACTIVE_TCS_COUNT; ++s) {
        uint32_t b = RSC_TCS_BASE + s * RSC_TCS_STRIDE;
        if (rd32(hw, EldenSdWinRpmhDrv2, b + off_ctrl) == 0u &&
            rd32(hw, EldenSdWinRpmhDrv2, b + off_enable) == 0u &&
            rd32(hw, EldenSdWinRpmhDrv2, b + off_wait) == 0u &&
            (rd32(hw, EldenSdWinRpmhDrv2, RSC_IRQ_STATUS) & (1u << s)) == 0u &&
            rd32(hw, EldenSdWinRpmhDrv2, b + off_status) == 1u) {
            slot = s;
            break;
        }
    }
    if (slot == RSC_ACTIVE_TCS_COUNT) {
        rc = ELDEN_SD_EBUSY;
        goto out_unlock;
    }

    hw->rpmh_last_tcs = slot;
    const uint32_t base = RSC_TCS_BASE + slot * RSC_TCS_STRIDE;
    const uint32_t bit = 1u << slot;
    const uint32_t all = (1u << n) - 1u;

    const uint32_t orig_irq = rd32(hw, EldenSdWinRpmhDrv2, RSC_IRQ_ENABLE);
    rc = rpmh_wr_checked(hw, RSC_IRQ_ENABLE, orig_irq & ~bit);
    if (rc != ELDEN_SD_OK) goto out_unlock;

    for (unsigned i = 0u; rc == ELDEN_SD_OK && i < n; ++i) {
        uint32_t at = base + off_msgid + i * cmd_stride;
        rc = rpmh_wr_checked(hw, at, RSC_MSGID_WRITE);
        if (rc == ELDEN_SD_OK) rc = rpmh_wr_checked(hw, at + 4u, cmds[i].addr);
        if (rc == ELDEN_SD_OK) rc = rpmh_wr_checked(hw, at + 8u, cmds[i].data);
    }
    if (rc == ELDEN_SD_OK) rc = rpmh_wr_checked(hw, base + off_wait, all);
    if (rc == ELDEN_SD_OK) rc = rpmh_wr_checked(hw, base + off_enable, all);
    if (rc == ELDEN_SD_OK) rc = rpmh_wr_checked(hw, base + off_ctrl, RSC_AMC_ENABLE);

    if (rc == ELDEN_SD_OK) {
        wr32(hw, EldenSdWinRpmhDrv2, base + off_ctrl, RSC_AMC_ENABLE | RSC_AMC_TRIGGER);
        dsb(hw);
        rc = ELDEN_SD_ETIMEDOUT;
        for (uint32_t p = 0u; p < 2000u; ++p) {
            hw->io.delay_us(hw->io.ctx, 1000u);
            uint32_t st = rd32(hw, EldenSdWinRpmhDrv2, base + off_status);
            bool done = (st == 1u);
            for (unsigned i = 0u; i < n; ++i) {
                uint32_t cst = rd32(hw, EldenSdWinRpmhDrv2, base + off_msgid + 12u + i * cmd_stride);
                if (cst == 0xFFFFFFFFu || (cst & RSC_CMD_COMPLETE) != RSC_CMD_COMPLETE) {
                    done = false;
                }
            }
            if (done) {
                rc = ELDEN_SD_OK;
                break;
            }
        }
        /* Retain a timed-out TCS triggered & masked so it is never reused (Sm8750Rpmh invariant). */
        if (rc != ELDEN_SD_OK) goto out_unlock;
    }

    if (rpmh_wr_checked(hw, base + off_ctrl, RSC_AMC_ENABLE) != ELDEN_SD_OK ||
        rpmh_wr_checked(hw, base + off_ctrl, 0u) != ELDEN_SD_OK ||
        rpmh_wr_checked(hw, base + off_enable, 0u) != ELDEN_SD_OK ||
        rpmh_wr_checked(hw, base + off_wait, 0u) != ELDEN_SD_OK) {
        rc = ELDEN_SD_EIO;
        goto out_unlock;
    }
    wr32(hw, EldenSdWinRpmhDrv2, RSC_IRQ_CLEAR, bit);
    dsb(hw);
    uint32_t cur_irq = rd32(hw, EldenSdWinRpmhDrv2, RSC_IRQ_ENABLE);
    if (rpmh_wr_checked(hw, RSC_IRQ_ENABLE, (cur_irq & ~bit) | (orig_irq & bit)) != ELDEN_SD_OK) {
        rc = ELDEN_SD_EIO;
    } else if (rc == ELDEN_SD_OK) {
        hw->rpmh_txns++;
    }

out_unlock:
    hw->rpmh_last_rc = rc;
    if (hw->io.rpmh_lock) (void)hw->io.rpmh_lock(hw->io.ctx, false);
    return rc;
}

int elden_sd_hw_rpmh_vrm_power(EldenSdHw *hw, bool on, uint32_t vmmc_mv, uint32_t vqmmc_mv)
{
    if (!hw) return ELDEN_SD_EINVAL;
    if (!hw->cmd_db_ready || !hw->vrm_ldob9 || !hw->vrm_ldob8) return ELDEN_SD_ENODEV;

    if (on) {
        /* Enforce TB322FC safe bounds (ldob9: 2960..3008 mV; ldob8: 1800..3008 mV). */
        if (vmmc_mv < 2960u || vmmc_mv > 3008u || vqmmc_mv < 1800u || vqmmc_mv > 3008u) {
            return ELDEN_SD_EINVAL;
        }
        RpmhCmd cmds[6] = {
            { hw->vrm_ldob9 + 0u, vmmc_mv          },
            { hw->vrm_ldob9 + 8u, RSC_VRM_MODE_HPM },
            { hw->vrm_ldob9 + 4u, 1u               },
            { hw->vrm_ldob8 + 0u, vqmmc_mv         },
            { hw->vrm_ldob8 + 8u, RSC_VRM_MODE_HPM },
            { hw->vrm_ldob8 + 4u, 1u               },
        };
        int rc = rpmh_send_active(hw, cmds, 6u);
        if (rc == ELDEN_SD_OK) {
            hw->rails_enabled = true;
            hw->vmmc_mv = vmmc_mv;
            hw->vqmmc_mv = vqmmc_mv;
            hw->io.delay_us(hw->io.ctx, 2000u); /* LDO ramp settling */
        }
        return rc;
    } else {
        /* Power off VQMMC (ldob8) first, then VMMC (ldob9). */
        RpmhCmd cmds[2] = {
            { hw->vrm_ldob8 + 4u, 0u },
            { hw->vrm_ldob9 + 4u, 0u },
        };
        int rc = rpmh_send_active(hw, cmds, 2u);
        if (rc == ELDEN_SD_OK) {
            hw->rails_enabled = false;
            hw->vmmc_mv = 0u;
            hw->vqmmc_mv = 0u;
        }
        return rc;
    }
}

/* ---------------- GCC SDCC2 Reset & Clocking (0x00114000) ---------------- */

int elden_sd_hw_gcc_reset(EldenSdHw *hw)
{
    if (!hw) return ELDEN_SD_EINVAL;
    wr32(hw, EldenSdWinGcc, ELDEN_SD_GCC_BCR, 1u);
    dsb(hw);
    hw->io.delay_us(hw->io.ctx, 200u); /* >= 4 sleep clock (32.768 kHz) cycles */
    wr32(hw, EldenSdWinGcc, ELDEN_SD_GCC_BCR, 0u);
    dsb(hw);
    hw->io.delay_us(hw->io.ctx, 200u);
    return ELDEN_SD_OK;
}

static int gcc_cbcr_enable(EldenSdHw *hw, uint32_t off)
{
    uint32_t v = rd32(hw, EldenSdWinGcc, off);
    if (v == 0xFFFFFFFFu) return ELDEN_SD_EIO;
    if ((v & 1u) == 0u) {
        wr32(hw, EldenSdWinGcc, off, v | 1u);
        dsb(hw);
    }
    for (unsigned i = 0u; i < 500u; ++i) {
        v = rd32(hw, EldenSdWinGcc, off);
        if ((v & 0x80000000u) == 0u || ((v >> 28) & 7u) == 2u) return ELDEN_SD_OK;
        hw->io.delay_us(hw->io.ctx, 1u);
    }
    return ELDEN_SD_ETIMEDOUT;
}

int elden_sd_hw_set_clock_hz(EldenSdHw *hw, uint32_t hz)
{
    if (!hw) return ELDEN_SD_EINVAL;
    if (hz == 0u) return elden_sd_hw_clocks_off(hw);

    /* Dedicated AHB CBCR first so SDHCI MMIO is responsive. */
    int rc = gcc_cbcr_enable(hw, ELDEN_SD_GCC_AHB_CBCR);
    if (rc != ELDEN_SD_OK) return rc;

    /* Clamp strictly to TB322FC external level shifter HS ceiling (37.5 MHz). */
    uint32_t cfg = ELDEN_SD_RCG_CFG_400KHZ;
    uint32_t m = 0u, n = 0u, d = 0u;
    uint32_t actual = ELDEN_SD_FREQ_INIT_HZ;

    if (hz <= ELDEN_SD_FREQ_INIT_HZ) {
        cfg = ELDEN_SD_RCG_CFG_400KHZ;
        m = ELDEN_SD_RCG_M_400KHZ;
        n = ELDEN_SD_RCG_N_400KHZ;
        d = ELDEN_SD_RCG_D_400KHZ;
        actual = ELDEN_SD_FREQ_INIT_HZ;
    } else if (hz <= ELDEN_SD_FREQ_DS_HZ) {
        cfg = ELDEN_SD_RCG_CFG_25MHZ;
        actual = ELDEN_SD_FREQ_DS_HZ;
    } else {
        cfg = ELDEN_SD_RCG_CFG_37P5MHZ;
        actual = ELDEN_SD_FREQ_HS_CAP_HZ;
    }

    wr32(hw, EldenSdWinGcc, ELDEN_SD_GCC_APPS_M, m);
    wr32(hw, EldenSdWinGcc, ELDEN_SD_GCC_APPS_N, n);
    wr32(hw, EldenSdWinGcc, ELDEN_SD_GCC_APPS_D, d);
    wr32(hw, EldenSdWinGcc, ELDEN_SD_GCC_APPS_CFG_RCGR, cfg);
    dsb(hw);

    uint32_t cmd = rd32(hw, EldenSdWinGcc, ELDEN_SD_GCC_APPS_CMD_RCGR);
    wr32(hw, EldenSdWinGcc, ELDEN_SD_GCC_APPS_CMD_RCGR, cmd | 1u);
    dsb(hw);

    bool updated = false;
    for (unsigned i = 0u; i < 500u; ++i) {
        if ((rd32(hw, EldenSdWinGcc, ELDEN_SD_GCC_APPS_CMD_RCGR) & 1u) == 0u) {
            updated = true;
            break;
        }
        hw->io.delay_us(hw->io.ctx, 1u);
    }
    if (!updated) return ELDEN_SD_ETIMEDOUT;

    rc = gcc_cbcr_enable(hw, ELDEN_SD_GCC_APPS_CBCR);
    if (rc != ELDEN_SD_OK) return rc;

    hw->cur_clk_hz = actual;
    hw->clocks_enabled = true;
    return ELDEN_SD_OK;
}

int elden_sd_hw_clocks_off(EldenSdHw *hw)
{
    if (!hw) return ELDEN_SD_EINVAL;
    uint32_t apps = rd32(hw, EldenSdWinGcc, ELDEN_SD_GCC_APPS_CBCR);
    if (apps != 0xFFFFFFFFu && (apps & 1u)) {
        wr32(hw, EldenSdWinGcc, ELDEN_SD_GCC_APPS_CBCR, apps & ~1u);
    }
    uint32_t ahb = rd32(hw, EldenSdWinGcc, ELDEN_SD_GCC_AHB_CBCR);
    if (ahb != 0xFFFFFFFFu && (ahb & 1u)) {
        wr32(hw, EldenSdWinGcc, ELDEN_SD_GCC_AHB_CBCR, ahb & ~1u);
    }
    dsb(hw);
    hw->cur_clk_hz = 0u;
    hw->clocks_enabled = false;
    return ELDEN_SD_OK;
}

/* ---------------- TLMM GPIO 55 CD & QDSD Pads (0x0F1DB000) ---------------- */

int elden_sd_hw_init_cd_pin(EldenSdHw *hw)
{
    if (!hw) return ELDEN_SD_EINVAL;
    uint32_t cfg = rd32(hw, EldenSdWinTlmmCd, ELDEN_SD_TLMM_GPIO_CFG);
    if (cfg == 0xFFFFFFFFu) return ELDEN_SD_EIO;
    /* func=0 ([5:2]), drv=2mA ([8:6]=0), OE=0 (bit 9 input), pull=3 ([1:0] pull-up). */
    cfg &= ~0x03FFu;
    cfg |= 0x0003u;
    /* Claim APPS ownership if EGPIO_PRESENT (bit 11) is set. */
    if (cfg & (1u << 11)) cfg |= (1u << 12);
    wr32(hw, EldenSdWinTlmmCd, ELDEN_SD_TLMM_GPIO_CFG, cfg);
    dsb(hw);
    hw->io.delay_us(hw->io.ctx, 10u);
    return ELDEN_SD_OK;
}

int elden_sd_hw_read_cd_raw(EldenSdHw *hw, uint32_t *out_raw)
{
    if (!hw || !out_raw) return ELDEN_SD_EINVAL;
    uint32_t io_reg = rd32(hw, EldenSdWinTlmmCd, ELDEN_SD_TLMM_GPIO_IN_OUT);
    if (io_reg == 0xFFFFFFFFu) return ELDEN_SD_EIO;
    *out_raw = io_reg & 1u;
    return ELDEN_SD_OK;
}

int elden_sd_hw_set_pins(EldenSdHw *hw, bool active)
{
    if (!hw) return ELDEN_SD_EINVAL;
    uint32_t cur = rd32(hw, EldenSdWinQdsd, 0u);
    if (cur == 0xFFFFFFFFu) return ELDEN_SD_EIO;
    uint32_t want = (cur & ~ELDEN_SD_QDSD_MASK) | (active ? ELDEN_SD_QDSD_ACTIVE : ELDEN_SD_QDSD_SLEEP);
    wr32(hw, EldenSdWinQdsd, 0u, want);
    dsb(hw);
    hw->pins_active = active;
    return ELDEN_SD_OK;
}

/* ---------------- APPS SMMU SID 0x540 Stage-1 4K bounce mapping ---------------- */

static unsigned smmu_width_bits(unsigned code)
{
    switch (code) {
    case 0u: return 32u;
    case 1u: return 36u;
    case 2u: return 40u;
    case 3u: return 42u;
    case 4u: return 44u;
    case 5u: return 48u;
    default: return 0u;
    }
}

static int smmu_width_code(unsigned bits)
{
    switch (bits) {
    case 32u: return 0;
    case 36u: return 1;
    case 40u: return 2;
    case 42u: return 3;
    case 44u: return 4;
    case 48u: return 5;
    default:  return -1;
    }
}

static int smmu_sync_tlb_asid(const EldenSdHw *hw, uint32_t cb_off, uint32_t asid)
{
    dsb(hw);
    wr32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TLBIASID, asid);
    wr32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TLBSYNC, 0xFFFFFFFFu);
    dsb(hw);
    for (unsigned i = 0u; i < 4096u; ++i) {
        uint32_t st = rd32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TLBSTATUS);
        if (st == 0xFFFFFFFFu) return ELDEN_SD_EIO;
        if ((st & 1u) == 0u) {
            dsb(hw);
            return ELDEN_SD_OK;
        }
    }
    return ELDEN_SD_ETIMEDOUT;
}

static bool smmu_cb_is_clean(const EldenSdHw *hw, uint32_t cb)
{
    uint32_t cbar  = rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR1_CBAR(cb));
    uint32_t cba2r = rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR1_CBA2R(cb));
    uint32_t cb_off = hw->smmu.cb0_off + cb * hw->smmu.page_stride;
    uint32_t sctlr = rd32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_SCTLR);
    uint32_t fsr   = rd32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_FSR);
    if (cbar == 0xFFFFFFFFu || cba2r == 0xFFFFFFFFu || sctlr == 0xFFFFFFFFu || fsr == 0xFFFFFFFFu) {
        return false;
    }
    return cbar == 0u && cba2r == 0u && ((sctlr & 1u) == 0u) && ((fsr & ELDEN_SD_SMMU_FSR_FAULT_MASK) == 0u);
}

int elden_sd_hw_smmu_survey(EldenSdHw *hw)
{
    if (!hw || !hw->io.read32) return ELDEN_SD_EINVAL;
    EldenSdSmmuState *s = &hw->smmu;
    s->existing_smr_slot = 0xFFFFFFFFu;
    s->existing_smr_val = 0u;
    s->existing_s2cr_val = 0u;

    s->idr0 = rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_IDR0);
    s->idr1 = rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_IDR1);
    s->idr2 = rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_IDR2);
    if (s->idr0 == 0xFFFFFFFFu || s->idr1 == 0xFFFFFFFFu || s->idr2 == 0xFFFFFFFFu) return ELDEN_SD_EIO;
    if (!(s->idr0 & (1u << 30)) || !(s->idr2 & (1u << 12))) return ELDEN_SD_ENODEV;

    uint32_t pages = 1u << (((s->idr1 >> 28) & 7u) + 1u);
    uint32_t stride = (s->idr1 >> 31) ? 65536u : 4096u;
    uint32_t num_smrg = s->idr0 & 0xFFu;
    uint32_t num_cb   = s->idr1 & 0xFFu;
    uint32_t num_s2   = (s->idr1 >> 16) & 0xFFu;
    if (num_smrg == 0u || num_smrg > ELDEN_SD_SMMU_MAX_SMRG || num_cb <= ELDEN_SD_SMMU_MIN_CB ||
        num_cb > pages || num_s2 >= num_cb ||
        (uint64_t)(pages + num_cb) * (uint64_t)stride > ELDEN_SD_SMMU_BYTES) {
        return ELDEN_SD_ENODEV;
    }

    unsigned ias = smmu_width_bits(s->idr2 & 0xFu);
    unsigned oas = smmu_width_bits((s->idr2 >> 4) & 0xFu);
    unsigned ubs = smmu_width_bits((s->idr2 >> 8) & 0xFu);
    if (!ias || !oas || ubs < 32u) return ELDEN_SD_ENODEV;

    s->num_smrg = num_smrg;
    s->num_cb = num_cb;
    s->page_stride = stride;
    s->cb0_off = pages * stride;
    s->out_bits = (ias < oas) ? ias : oas;

    /* Read-only SMR survey across 0..num_smrg-1 for SID 0x540. */
    for (uint32_t slot = 0u; slot < num_smrg; ++slot) {
        uint32_t smr = rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_SMR(slot));
        if (smr == 0xFFFFFFFFu) return ELDEN_SD_EIO;
        if (!(smr & 0x80000000u)) continue;
        uint32_t mask = (smr >> 16) & 0x7FFFu;
        uint32_t id = smr & 0x7FFFu;
        if (((id ^ ELDEN_SD_SMMU_SID) & 0x7FFFu & ~mask) == 0u) {
            s->existing_smr_slot = slot;
            s->existing_smr_val = smr;
            s->existing_s2cr_val = rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_S2CR(slot));
            break;
        }
    }
    return ELDEN_SD_OK;
}

int elden_sd_hw_smmu_setup(EldenSdHw *hw, uint64_t *pt_va, uint64_t pt_pa, uint32_t pt_cap_pages,
                           const uint64_t *arena_page_pas, uint32_t arena_pages,
                           uint8_t *data_va, EldenSdhciAdma64Desc *desc_va)
{
    if (!hw || !pt_va || !arena_page_pas || !data_va || !desc_va ||
        pt_cap_pages < ELDEN_SD_SMMU_PT_PAGES || arena_pages < ELDEN_SD_DMA_TOTAL_PAGES ||
        (pt_pa & 4095ULL) != 0ULL || !hw->io.read64 || !hw->io.write64 || !hw->io.flush_dcache) {
        return ELDEN_SD_EINVAL;
    }

    int rc = elden_sd_hw_smmu_survey(hw);
    if (rc != ELDEN_SD_OK) return rc;

    EldenSdSmmuState *s = &hw->smmu;
    if (s->existing_smr_slot != 0xFFFFFFFFu) {
        /* Refuse to overwrite an existing SID 0x540 SMR; caller falls back cleanly to PIO. */
        return ELDEN_SD_EBUSY;
    }

    /* Phase 1: Select first free SMR slot >= 20 (zero writes yet). */
    uint32_t smr_slot = 0xFFFFFFFFu;
    for (uint32_t slot = ELDEN_SD_SMMU_MIN_SMR_SLOT; slot < s->num_smrg; ++slot) {
        if ((rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_SMR(slot)) & 0x80000000u) == 0u) {
            smr_slot = slot;
            break;
        }
    }
    if (smr_slot == 0xFFFFFFFFu) return ELDEN_SD_ENOMEM;

    /* Pick clean CB top-down 78..75, fallback 74..9. */
    uint32_t min_cb = ((s->idr1 >> 16) & 0xFFu);
    if (min_cb < ELDEN_SD_SMMU_MIN_CB) min_cb = ELDEN_SD_SMMU_MIN_CB;
    uint32_t cb = 0xFFFFFFFFu;
    uint32_t hi = (s->num_cb - 1u < ELDEN_SD_SMMU_PREF_CB_HI) ? (s->num_cb - 1u) : ELDEN_SD_SMMU_PREF_CB_HI;
    for (uint32_t c = hi; c >= min_cb; --c) {
        if (smmu_cb_is_clean(hw, c)) {
            cb = c;
            break;
        }
        if (c == 0u) break;
    }
    if (cb == 0xFFFFFFFFu) return ELDEN_SD_ENOMEM;

    /* Pick unused ASID preferring ELDEN_SD_SMMU_PREF_ASID (4). */
    uint8_t used_asid[256];
    mem_zero(used_asid, sizeof(used_asid));
    used_asid[0] = 1u;
    for (uint32_t c = 0u; c < s->num_cb; ++c) {
        uint32_t off = s->cb0_off + c * s->page_stride;
        uint32_t sctlr = rd32(hw, EldenSdWinSmmu, off + ELDEN_SD_SMMU_CB_SCTLR);
        if (sctlr != 0xFFFFFFFFu && (sctlr & 1u)) {
            uint64_t ttbr0 = rd64(hw, EldenSdWinSmmu, off + ELDEN_SD_SMMU_CB_TTBR0);
            uint32_t a = (uint32_t)((ttbr0 >> 48) & 0xFFFFu);
            if (a < 256u) used_asid[a] = 1u;
        }
    }
    uint32_t asid = 0u;
    if (!used_asid[ELDEN_SD_SMMU_PREF_ASID]) {
        asid = ELDEN_SD_SMMU_PREF_ASID;
    } else {
        for (uint32_t a = 1u; a < 256u; ++a) {
            if (!used_asid[a]) { asid = a; break; }
        }
    }
    if (asid == 0u) return ELDEN_SD_ENOMEM;

    /* Validate physical addresses and build 3-level 4K Stage-1 page tables. */
    int oas_code = smmu_width_code(s->out_bits);
    if (oas_code < 0) return ELDEN_SD_ENODEV;
    uint64_t out_limit = 1ULL << s->out_bits;
    uint64_t pt_bytes = (uint64_t)pt_cap_pages * 4096ULL;
    if (pt_pa >= out_limit || pt_bytes > out_limit - pt_pa) return ELDEN_SD_EINVAL;
    for (uint32_t i = 0u; i < arena_pages; ++i) {
        uint64_t pa = arena_page_pas[i];
        if ((pa & 4095ULL) != 0ULL || pa >= out_limit || 4096ULL > out_limit - pa) return ELDEN_SD_EINVAL;
        if (pa >= pt_pa && pa < pt_pa + pt_bytes) return ELDEN_SD_EINVAL;
    }

    mem_zero(pt_va, (size_t)ELDEN_SD_SMMU_PT_PAGES * 4096u);
    uint32_t next_pt = 1u;
    for (uint32_t i = 0u; i < arena_pages; ++i) {
        uint32_t va = ELDEN_SD_SMMU_IOVA_BASE + i * 4096u;
        uint32_t l1 = (va >> 30) & 3u;
        if (!pt_va[l1]) {
            if (next_pt >= pt_cap_pages) return ELDEN_SD_ENOMEM;
            pt_va[l1] = (pt_pa + (uint64_t)next_pt * 4096ULL) | PTE_TABLE_DESC;
            next_pt++;
        }
        uint32_t l2_pg = (uint32_t)(((pt_va[l1] & PTE_ADDR_MASK) - pt_pa) / 4096ULL);
        uint32_t l2 = (va >> 21) & 511u;
        uint64_t *l2_tbl = &pt_va[(size_t)l2_pg * 512u];
        if (!l2_tbl[l2]) {
            if (next_pt >= pt_cap_pages) return ELDEN_SD_ENOMEM;
            l2_tbl[l2] = (pt_pa + (uint64_t)next_pt * 4096ULL) | PTE_TABLE_DESC;
            next_pt++;
        }
        uint32_t l3_pg = (uint32_t)(((l2_tbl[l2] & PTE_ADDR_MASK) - pt_pa) / 4096ULL);
        uint32_t l3 = (va >> 12) & 511u;
        uint64_t *l3_tbl = &pt_va[(size_t)l3_pg * 512u];
        l3_tbl[l3] = arena_page_pas[i] | PTE_LEAF_NC_RW;
    }
    hw->io.flush_dcache(hw->io.ctx, pt_va, (size_t)next_pt * 4096u);

    /* Program disabled CB, verify readback while M=0, then enable SCTLR. */
    uint32_t cb_off = s->cb0_off + cb * s->page_stride;
    uint32_t want_tcr2 = (7u << 15) | (1u << 4) | (uint32_t)oas_code;
    uint32_t want_tcr  = TCR_32B_4K_NC_EPD1;
    uint64_t want_ttbr0 = ((uint64_t)asid << 48) | pt_pa;
    uint64_t want_ttbr1 = ((uint64_t)asid << 48);

    wr32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_SCTLR, 0u);
    dsb(hw);
    wr32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR1_CBA2R(cb), CBA2R_VA64);
    wr32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR1_CBAR(cb), CBAR_S1_BYPASS_S2);
    wr32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TCR2, want_tcr2);
    wr32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TCR, want_tcr);
    wr64(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TTBR0, want_ttbr0);
    wr64(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TTBR1, want_ttbr1);
    wr32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_MAIR0, MAIR0_NC_WB);
    wr32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_MAIR1, 0u);
    wr32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_FSR, 0xFFFFFFFFu);

    rc = smmu_sync_tlb_asid(hw, cb_off, asid);
    if (rc != ELDEN_SD_OK) goto fail_disable;

    if (rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR1_CBA2R(cb)) != CBA2R_VA64 ||
        rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR1_CBAR(cb)) != CBAR_S1_BYPASS_S2 ||
        ((rd32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TCR2) ^ want_tcr2) & ~TCR2_TBI_MASK) != 0u ||
        rd32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TCR) != want_tcr ||
        rd64(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TTBR0) != want_ttbr0 ||
        rd64(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_TTBR1) != want_ttbr1 ||
        rd32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_MAIR0) != MAIR0_NC_WB ||
        rd32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_SCTLR) != 0u) {
        rc = ELDEN_SD_EIO;
        goto fail_disable;
    }

    dsb(hw);
    wr32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_SCTLR, SCTLR_ENABLE);
    dsb(hw);

    uint32_t obs_sctlr = rd32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_SCTLR);
    uint32_t obs_fsr   = rd32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_FSR);
    if ((obs_sctlr & SCTLR_REQUIRED_MASK) != SCTLR_REQUIRED_MASK ||
        ((obs_sctlr ^ SCTLR_ENABLE) & ~SCTLR_RO_TOL_MASK) != 0u ||
        (obs_fsr & ELDEN_SD_SMMU_FSR_FAULT_MASK) != 0u) {
        rc = ELDEN_SD_EIO;
        goto fail_disable;
    }

    /* Phase 2: S2CR[slot] = cb BEFORE SMR[slot] = 0x80000000 | 0x540. */
    uint32_t smr_val = 0x80000000u | (uint32_t)ELDEN_SD_SMMU_SID;
    wr32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_S2CR(smr_slot), cb);
    dsb(hw);
    if (rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_S2CR(smr_slot)) != cb) {
        rc = ELDEN_SD_EIO;
        goto fail_disable;
    }
    wr32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_SMR(smr_slot), smr_val);
    dsb(hw);
    if (rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_SMR(smr_slot)) != smr_val ||
        rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_S2CR(smr_slot)) != cb) {
        wr32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_SMR(smr_slot), 0u);
        dsb(hw);
        wr32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_S2CR(smr_slot), 0u);
        dsb(hw);
        rc = ELDEN_SD_EIO;
        goto fail_disable;
    }

    s->smr_slot = smr_slot;
    s->cb_index = cb;
    s->cb_off = cb_off;
    s->asid = asid;
    s->pt_pa = pt_pa;
    s->pt_pages_used = next_pt;
    s->configured = true;

    hw->dma_data_va = data_va;
    hw->dma_desc_va = desc_va;
    hw->dma_data_bytes = ELDEN_SD_DMA_DATA_BYTES;
    return ELDEN_SD_OK;

fail_disable:
    wr32(hw, EldenSdWinSmmu, cb_off + ELDEN_SD_SMMU_CB_SCTLR, 0u);
    dsb(hw);
    (void)smmu_sync_tlb_asid(hw, cb_off, asid);
    return rc;
}

void elden_sd_hw_smmu_teardown(EldenSdHw *hw)
{
    if (!hw || !hw->smmu.configured) return;
    EldenSdSmmuState *s = &hw->smmu;
    if (s->smr_slot >= ELDEN_SD_SMMU_MIN_SMR_SLOT && s->smr_slot < s->num_smrg) {
        wr32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_SMR(s->smr_slot), 0u);
        dsb(hw);
        wr32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_S2CR(s->smr_slot), 0u);
        dsb(hw);
    }
    wr32(hw, EldenSdWinSmmu, s->cb_off + ELDEN_SD_SMMU_CB_SCTLR, 0u);
    dsb(hw);
    (void)smmu_sync_tlb_asid(hw, s->cb_off, s->asid);
    s->configured = false;
    hw->dma_data_va = NULL;
    hw->dma_desc_va = NULL;
    hw->dma_data_bytes = 0u;
}

void elden_sd_hw_smmu_read_faults(const EldenSdHw *hw, EldenSdSmmuFaults *out)
{
    if (!out) return;
    mem_zero(out, sizeof(*out));
    if (!hw || !hw->io.read32 || !hw->io.read64) return;
    out->gfsr = rd32(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_GFSR);
    out->gfar = rd64(hw, EldenSdWinSmmu, ELDEN_SD_SMMU_GR0_GFAR);
    if (hw->smmu.configured) {
        out->cb_fsr = rd32(hw, EldenSdWinSmmu, hw->smmu.cb_off + ELDEN_SD_SMMU_CB_FSR);
        out->cb_far = rd64(hw, EldenSdWinSmmu, hw->smmu.cb_off + ELDEN_SD_SMMU_CB_FAR);
        out->cb_fsynr0 = rd32(hw, EldenSdWinSmmu, hw->smmu.cb_off + ELDEN_SD_SMMU_CB_FSYNR0);
    }
}

/* ---------------- Glue callbacks binding EldenSdHw -> EldenSdhciIo ---------------- */

static uint8_t  cb_rd8 (void *ctx, uint32_t r) { EldenSdHw *h = (EldenSdHw *)ctx; return h->io.read8(h->io.ctx, EldenSdWinSdhc2, r); }
static uint16_t cb_rd16(void *ctx, uint32_t r) { EldenSdHw *h = (EldenSdHw *)ctx; return h->io.read16(h->io.ctx, EldenSdWinSdhc2, r); }
static uint32_t cb_rd32(void *ctx, uint32_t r) { EldenSdHw *h = (EldenSdHw *)ctx; return h->io.read32(h->io.ctx, EldenSdWinSdhc2, r); }
static void     cb_wr8 (void *ctx, uint32_t r, uint8_t  v) { EldenSdHw *h = (EldenSdHw *)ctx; h->io.write8(h->io.ctx, EldenSdWinSdhc2, r, v); }
static void     cb_wr16(void *ctx, uint32_t r, uint16_t v) { EldenSdHw *h = (EldenSdHw *)ctx; h->io.write16(h->io.ctx, EldenSdWinSdhc2, r, v); }
static void     cb_wr32(void *ctx, uint32_t r, uint32_t v) { EldenSdHw *h = (EldenSdHw *)ctx; h->io.write32(h->io.ctx, EldenSdWinSdhc2, r, v); }
static void     cb_delay(void *ctx, uint32_t us) { EldenSdHw *h = (EldenSdHw *)ctx; h->io.delay_us(h->io.ctx, us); }

static int cb_gcc_reset(void *ctx) { return elden_sd_hw_gcc_reset((EldenSdHw *)ctx); }
static int cb_set_clk(void *ctx, uint32_t hz) { return elden_sd_hw_set_clock_hz((EldenSdHw *)ctx, hz); }
static int cb_set_pwr(void *ctx, bool on, uint32_t vm, uint32_t vq) { return elden_sd_hw_rpmh_vrm_power((EldenSdHw *)ctx, on, vm, vq); }
static int cb_set_pins(void *ctx, bool active) { return elden_sd_hw_set_pins((EldenSdHw *)ctx, active); }
static int cb_read_cd(void *ctx, uint32_t *raw) { return elden_sd_hw_read_cd_raw((EldenSdHw *)ctx, raw); }

static int cb_dma_prepare(void *ctx, bool is_write, void *host_buf, uint32_t bytes,
                          uint64_t *out_data_iova, EldenSdhciAdma64Desc **out_desc_va,
                          uint64_t *out_desc_iova, uint32_t *out_desc_cap)
{
    EldenSdHw *hw = (EldenSdHw *)ctx;
    if (!hw || !hw->smmu.configured || !hw->dma_data_va || !hw->dma_desc_va ||
        bytes == 0u || bytes > hw->dma_data_bytes) {
        return ELDEN_SD_EINVAL;
    }
    if (is_write) {
        mem_copy(hw->dma_data_va, host_buf, bytes);
    }
    if (hw->io.flush_dcache) {
        hw->io.flush_dcache(hw->io.ctx, hw->dma_data_va, bytes);
    }
    *out_data_iova = ELDEN_SD_DMA_DATA_IOVA;
    *out_desc_va = hw->dma_desc_va;
    *out_desc_iova = ELDEN_SD_DMA_DESC_IOVA;
    *out_desc_cap = 4096u / (uint32_t)sizeof(EldenSdhciAdma64Desc);
    return ELDEN_SD_OK;
}

static void cb_dma_sync_descs(void *ctx, const void *desc_va, uint32_t desc_bytes)
{
    EldenSdHw *hw = (EldenSdHw *)ctx;
    if (hw && hw->io.flush_dcache && desc_va && desc_bytes) {
        hw->io.flush_dcache(hw->io.ctx, desc_va, desc_bytes);
    }
}

static void cb_dma_finish(void *ctx, bool is_write, void *host_buf, uint32_t bytes)
{
    EldenSdHw *hw = (EldenSdHw *)ctx;
    if (!hw || !hw->dma_data_va || bytes == 0u || bytes > hw->dma_data_bytes) return;
    if (!is_write) {
        if (hw->io.flush_dcache) {
            hw->io.flush_dcache(hw->io.ctx, hw->dma_data_va, bytes);
        }
        mem_copy(host_buf, hw->dma_data_va, bytes);
    }
}

int elden_sd_hw_init(EldenSdHw *hw, const EldenSdHwIo *io)
{
    if (!hw || !io || !io->read8 || !io->read16 || !io->read32 ||
        !io->write8 || !io->write16 || !io->write32 || !io->delay_us) {
        return ELDEN_SD_EINVAL;
    }
    mem_zero(hw, sizeof(*hw));
    hw->io = *io;
    hw->rpmh_last_tcs = 0xFFFFFFFFu;
    hw->smmu.existing_smr_slot = 0xFFFFFFFFu;

    (void)elden_sd_hw_init_cd_pin(hw);

    uint32_t v9 = 0u, v8 = 0u;
    if (elden_sd_hw_cmd_db_find_vrm(hw, "ldob9", &v9) == ELDEN_SD_OK &&
        elden_sd_hw_cmd_db_find_vrm(hw, "ldob8", &v8) == ELDEN_SD_OK) {
        hw->vrm_ldob9 = v9;
        hw->vrm_ldob8 = v8;
        hw->cmd_db_ready = true;
    }
    return ELDEN_SD_OK;
}

void elden_sd_hw_bind_sdhci_io(EldenSdHw *hw, EldenSdhciIo *out_io)
{
    if (!hw || !out_io) return;
    mem_zero(out_io, sizeof(*out_io));
    out_io->ctx = hw;
    out_io->read8 = cb_rd8;
    out_io->read16 = cb_rd16;
    out_io->read32 = cb_rd32;
    out_io->write8 = cb_wr8;
    out_io->write16 = cb_wr16;
    out_io->write32 = cb_wr32;
    out_io->delay_us = cb_delay;
    out_io->gcc_reset = cb_gcc_reset;
    out_io->set_clock_hz = cb_set_clk;
    out_io->set_power = cb_set_pwr;
    out_io->set_pins = cb_set_pins;
    out_io->read_cd_raw = cb_read_cd;
    out_io->dma_prepare = cb_dma_prepare;
    out_io->dma_sync_descs = cb_dma_sync_descs;
    out_io->dma_finish = cb_dma_finish;
}

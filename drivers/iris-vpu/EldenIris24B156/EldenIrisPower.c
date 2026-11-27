/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C SM8750 GCC + VIDEOCC + Iris VPU35 power and boot sequencer.
 * Mirrors Linux drivers/clk/qcom/videocc-sm8750.c, gdsc.c, clk-alpha-pll.c,
 * clk-branch.c, and drivers/media/platform/qcom/iris/iris_vpu3x.c. */
#include "EldenIrisPower.h"
#include "EldenIrisRegs.h"
#include <stddef.h>

enum {
    PllOutCtrl    = 1u << 0,
    PllResetN     = 1u << 2,
    PllLockDet    = 1u << 31,
    PllOpmodeRun  = 1u,

    RcgUpdate     = 1u << 0,
    RcgForceEn    = 1u << 1,
    RcgRootOff    = 1u << 31,
    RcgCfgMask    = 0x0010371fu,
    RcgCfgPll0    = 0x00000101u, /* SRC_SEL=1 (PLL0_OUT_MAIN), SRC_DIV=1 (/1 -> 720 MHz) */

    GdscSwColl    = 1u << 0,
    GdscHwCtrl    = 1u << 1,
    GdscSwOver    = 1u << 2,
    GdscRetainFf  = 1u << 11,
    GdscWaitMask  = 0x00fff000u,
    GdscWaitVal   = 0x00226000u, /* en_rest=2, en_few=2, clk_dis=6 */
    CfgGdscPwrUp  = 1u << 16,    /* POLL_CFG_GDSCR: CFG_GDSCR BIT(16) */

    ClkEnable     = 1u << 0,
    ClkHwcg       = 1u << 1,
    ClkAres       = 1u << 2,     /* ARES reset bit in GCC/VIDEOCC CBCRs */
    ClkOff        = 1u << 31,
    ClkFsmMask    = 0x70000000u,
    ClkFsmOn      = 0x20000000u,
    PllOutMask    = 0x7u,        /* VIDEO_CC_PLL0_USER_CTL outputs [2:0] */

    MemInvBit     = 1u << 3,     /* VIDEO_CC_MVS0_FREERUN_CLK mem_enable_invert */
    MemAckMask    = 0x00000c00u, /* GENMASK(11, 10) */
};

static EldenIrisPwrStatus rd32(const EldenIrisPwrIo *io, EldenIrisPwrDiag *d,
                               EldenIrisBlock blk, uint32_t off, uint32_t *out)
{
    d->blk = (uint32_t)blk;
    d->reg = off;
    uint32_t v = UINT32_MAX;
    if (io->read32(io->ctx, blk, off, &v) != 0) {
        d->last_val = v;
        d->status = EldenIrisPwrIoErr;
        return EldenIrisPwrIoErr;
    }
    d->last_val = v;
    *out = v;
    return EldenIrisPwrOk;
}

static EldenIrisPwrStatus wr32(const EldenIrisPwrIo *io, EldenIrisPwrDiag *d,
                               EldenIrisBlock blk, uint32_t off, uint32_t val)
{
    d->blk = (uint32_t)blk;
    d->reg = off;
    d->last_val = val;
    if (io->write32(io->ctx, blk, off, val) != 0) {
        d->status = EldenIrisPwrIoErr;
        return EldenIrisPwrIoErr;
    }
    return EldenIrisPwrOk;
}

static EldenIrisPwrStatus rmw32(const EldenIrisPwrIo *io, EldenIrisPwrDiag *d,
                                EldenIrisBlock blk, uint32_t off, uint32_t mask, uint32_t bits)
{
    uint32_t v = 0;
    EldenIrisPwrStatus s = rd32(io, d, blk, off, &v);
    if (s) return s;
    uint32_t nv = (v & ~mask) | (bits & mask);
    if (nv == v) return EldenIrisPwrOk;
    return wr32(io, d, blk, off, nv);
}

static EldenIrisPwrStatus poll_eq(const EldenIrisPwrIo *io, EldenIrisPwrDiag *d,
                                  EldenIrisBlock blk, uint32_t off,
                                  uint32_t mask, uint32_t want, uint32_t max_us)
{
    for (uint32_t us = 0; ; ++us) {
        uint32_t v = 0;
        EldenIrisPwrStatus s = rd32(io, d, blk, off, &v);
        if (s) return s;
        if ((v & mask) == want) return EldenIrisPwrOk;
        if (us >= max_us) {
            d->status = EldenIrisPwrTimeout;
            return EldenIrisPwrTimeout;
        }
        io->delay_us(io->ctx, 1u);
    }
}

static EldenIrisPwrStatus enable_branch_poll(const EldenIrisPwrIo *io, EldenIrisPwrDiag *d,
                                             EldenIrisBlock blk, uint32_t off, int allow_hwcg_skip)
{
    uint32_t v = 0;
    EldenIrisPwrStatus s = rd32(io, d, blk, off, &v);
    if (s) return s;
    if (!(v & ClkEnable)) {
        v |= ClkEnable;
        s = wr32(io, d, blk, off, v);
        if (s) return s;
    }
    if (allow_hwcg_skip && (v & ClkHwcg)) return EldenIrisPwrOk;
    for (uint32_t us = 0; ; ++us) {
        s = rd32(io, d, blk, off, &v);
        if (s) return s;
        if ((v & ClkOff) == 0u || (v & ClkFsmMask) == ClkFsmOn) return EldenIrisPwrOk;
        if (us >= 200u) {
            d->status = EldenIrisPwrTimeout;
            return EldenIrisPwrTimeout;
        }
        io->delay_us(io->ctx, 1u);
    }
}

static EldenIrisPwrStatus enable_gdsc(const EldenIrisPwrIo *io, EldenIrisPwrDiag *d,
                                      uint32_t gdscr, uint32_t cfg_gdscr)
{
    EldenIrisPwrStatus s;
    /* Configure wait delays and ensure SW control (clear HW_CONTROL & SW_OVERRIDE). */
    s = rmw32(io, d, EldenIrisBlkVideocc, gdscr,
              GdscWaitMask | GdscHwCtrl | GdscSwOver, GdscWaitVal);
    if (s) return s;
    /* Clear SW_COLLAPSE to power on. */
    s = rmw32(io, d, EldenIrisBlkVideocc, gdscr, GdscSwColl, 0u);
    if (s) return s;
    /* POLL_CFG_GDSCR: poll CFG_GDSCR BIT(16) == 1. */
    s = poll_eq(io, d, EldenIrisBlkVideocc, cfg_gdscr, CfgGdscPwrUp, CfgGdscPwrUp, 2000u);
    if (s) return s;
    io->delay_us(io->ctx, 1u);
    /* Enable RETAIN_FF_ENABLE. */
    return rmw32(io, d, EldenIrisBlkVideocc, gdscr, GdscRetainFf, GdscRetainFf);
}

EldenIrisPwrStatus elden_iris_videocc_init(const EldenIrisPwrIo *io, EldenIrisPwrDiag *diag)
{
    if (!io || !io->read32 || !io->write32 || !io->delay_us || !diag)
        return EldenIrisPwrArg;
    *diag = (EldenIrisPwrDiag){0};
    EldenIrisPwrStatus s;

    /* 1. Enable GCC_VIDEO_AHB_CLK and GCC_VIDEO_XO_CLK before touching VIDEOCC. */
    diag->step = 1u;
    if ((s = rmw32(io, diag, EldenIrisBlkGcc, IRIS_GCC_VIDEO_AHB_CLK, ClkEnable, ClkEnable)) ||
        (s = rmw32(io, diag, EldenIrisBlkGcc, IRIS_GCC_VIDEO_XO_CLK, ClkEnable, ClkEnable)))
        return s;
    io->delay_us(io->ctx, 5u);

    /* 2. Configure and lock VIDEO_CC_PLL0 (720 MHz, TAYCAN_ELU) unless already locked & running. */
    diag->step = 2u;
    uint32_t mode = 0, opmode = 0;
    if ((s = rd32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_MODE, &mode)) ||
        (s = rd32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_OPMODE, &opmode)))
        return s;
    if (!((opmode & PllOpmodeRun) && (mode & PllOutCtrl) && (mode & PllLockDet))) {
        if ((s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_OPMODE, 0u)) ||
            (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_MODE, PllOutCtrl, 0u)))
            return s;
        /* Only reprogram L/ALPHA/CONFIG_CTL on cold boot (ResetN==0); warm resume from STANDBY
         * keeps calibration intact and matches Linux alpha_pll_lucid_evo_enable(). */
        if (!(mode & PllResetN)) {
            if ((s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_L_VAL, 0x00440025u)) ||
                (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_ALPHA_VAL, 0x00008000u)) ||
                (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_CONFIG_CTL, 0x19660387u)) ||
                (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_CONFIG_CTL_U, 0x098060a0u)) ||
                (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_CONFIG_CTL_U1, 0xb416cb20u)) ||
                (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_USER_CTL, 0x00000000u)) ||
                (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_USER_CTL_U, 0x00000002u)))
                return s;
        }
        if ((s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_MODE, PllResetN, PllResetN)) ||
            (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_OPMODE, PllOpmodeRun)) ||
            (s = poll_eq(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_MODE, PllLockDet, PllLockDet, 1500u)) ||
            (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_USER_CTL, PllOutMask, PllOutMask)) ||
            (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_MODE, PllOutCtrl, PllOutCtrl)))
            return s;
    }

    /* 3. Enable critical always-on VIDEOCC CBCRs. */
    diag->step = 3u;
    if ((s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_AHB_CLK, ClkEnable, ClkEnable)) ||
        (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_SLEEP_CLK, ClkEnable, ClkEnable)) ||
        (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_XO_CLK, ClkEnable, ClkEnable)))
        return s;

    /* 4. Mandatory SM8750 silicon tuning (clk_sm8750_regs_configure). */
    diag->step = 4u;
    if ((s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_TUNE_REG, 0x03e00000u, 0x03e00000u)) ||
        (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0C_TUNE_REG, 0x03e00000u, 0x03e00000u)) ||
        (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_TUNE_9F24, 1u, 1u)))
        return s;

    /* 5. Configure MVS0_CLK_SRC root clock generator to PLL0 / 1 (720 MHz). */
    diag->step = 5u;
    uint32_t cmd = 0;
    if ((s = rd32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, &cmd)))
        return s;
    if (cmd & (RcgUpdate | RcgForceEn)) {
        diag->status = EldenIrisPwrBusy;
        return EldenIrisPwrBusy;
    }
    if ((s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgForceEn, RcgForceEn)) ||
        (s = poll_eq(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgRootOff | RcgForceEn, RcgForceEn, 500u)) ||
        (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CFG_RCGR, RcgCfgMask, RcgCfgPll0)) ||
        (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgUpdate, RcgUpdate)) ||
        (s = poll_eq(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgUpdate, 0u, 500u)) ||
        (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgForceEn, 0u)) ||
        (s = poll_eq(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgForceEn, 0u, 500u)))
        return s;

    return EldenIrisPwrOk;
}

EldenIrisPwrStatus elden_iris_vpu_power_on(const EldenIrisPwrIo *io, EldenIrisPwrDiag *diag)
{
    if (!io || !io->read32 || !io->write32 || !io->delay_us || !diag)
        return EldenIrisPwrArg;
    *diag = (EldenIrisPwrDiag){0};
    EldenIrisPwrStatus s;

    /* Controller power-on: MVS0C GDSC -> GCC_VIDEO_AXI1 -> MVS0C_FREERUN -> MVS0C_CLK. */
    diag->step = 10u;
    if ((s = enable_gdsc(io, diag, IRIS_VCC_MVS0C_GDSCR, IRIS_VCC_MVS0C_CFG_GDSCR)))
        return s;
    diag->step = 11u;
    if ((s = rmw32(io, diag, EldenIrisBlkGcc, IRIS_GCC_VIDEO_AXI1_CLK, ClkEnable, ClkEnable)))
        return s;
    diag->step = 12u;
    if ((s = enable_branch_poll(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0C_FREERUN_CLK, 0)) ||
        (s = enable_branch_poll(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0C_CLK, 0)))
        return s;

    /* Hardware power-on: MVS0 GDSC -> GCC_VIDEO_AXI0 -> MVS0_FREERUN(clk_mem_branch) -> MVS0_CLK. */
    diag->step = 13u;
    if ((s = enable_gdsc(io, diag, IRIS_VCC_MVS0_GDSCR, IRIS_VCC_MVS0_CFG_GDSCR)))
        return s;
    diag->step = 14u;
    if ((s = rmw32(io, diag, EldenIrisBlkGcc, IRIS_GCC_VIDEO_AXI0_CLK, ClkEnable, ClkEnable)))
        return s;
    diag->step = 15u;
    /* clk_mem_branch with mem_enable_invert=true: CLEAR BIT(3) of +0x8090, poll GENMASK(11,10) != 0. */
    if ((s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_FREERUN_MEM, MemInvBit, 0u)))
        return s;
    for (uint32_t us = 0; ; ++us) {
        uint32_t mv = 0;
        if ((s = rd32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_FREERUN_MEM, &mv)))
            return s;
        if ((mv & MemAckMask) != 0u) break;
        if (us >= 200u) {
            diag->status = EldenIrisPwrTimeout;
            return EldenIrisPwrTimeout;
        }
        io->delay_us(io->ctx, 1u);
    }
    if ((s = enable_branch_poll(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_FREERUN_CLK, 0)))
        return s;
    diag->step = 16u;
    if ((s = enable_branch_poll(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CLK, 1)))
        return s;

    /* Preset register: WRAPPER_CORE_CLOCK_CONFIG = 0 (CORE_CLK_RUN). */
    diag->step = 17u;
    if ((s = wr32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_CORE_CLK_CFG, 0u)))
        return s;
    /* Unmask A2H (BIT(2)) and A2HWD (BIT(3)) interrupts. */
    diag->step = 18u;
    if ((s = rmw32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_INTR_MASK,
                   IRIS_INTR_A2H | IRIS_INTR_A2HWD, 0u)))
        return s;

    return EldenIrisPwrOk;
}

EldenIrisPwrStatus elden_iris_vpu_boot_regs(const EldenIrisPwrIo *io,
                                            uint32_t uc_iova, uint32_t uc_size,
                                            uint32_t qtbl_iova, uint32_t sfr_iova,
                                            EldenIrisPwrDiag *diag)
{
    if (!io || !io->read32 || !io->write32 || !io->delay_us || !diag)
        return EldenIrisPwrArg;
    if (uc_iova < (uint32_t)ELDEN_IRIS_IOVA_MIN || uc_size < ELDEN_IRIS_UC_ALLOC_BYTES ||
        (uc_size & 0xfffffu) != 0u || sfr_iova < uc_iova || sfr_iova >= uc_iova + uc_size)
        return EldenIrisPwrArg;
    *diag = (EldenIrisPwrDiag){0};
    EldenIrisPwrStatus s;

    diag->step = 20u;
    if ((s = wr32(io, diag, EldenIrisBlkIris, IRIS_UC_REGION_ADDR, uc_iova)) ||
        (s = wr32(io, diag, EldenIrisBlkIris, IRIS_UC_REGION_SIZE, uc_size)) ||
        (s = wr32(io, diag, EldenIrisBlkIris, IRIS_QTBL_ADDR, qtbl_iova)) ||
        (s = wr32(io, diag, EldenIrisBlkIris, IRIS_QTBL_INFO, 1u)) ||
        (s = wr32(io, diag, EldenIrisBlkIris, IRIS_SFR_ADDR, sfr_iova | IRIS_VIDEO_ARCH_LX)) ||
        (s = wr32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_SPARE_0, 1u)) ||
        (s = wr32(io, diag, EldenIrisBlkIris, IRIS_CTRL_INIT, 1u)) ||
        (s = wr32(io, diag, EldenIrisBlkIris, IRIS_CPU_CS_SCIACMDARG3, 1u)))
        return s;

    /* Poll CTRL_STATUS != 0 (up to 100 ms in 100 us steps). */
    diag->step = 21u;
    uint32_t st = 0;
    for (uint32_t iter = 0; iter < 1000u; ++iter) {
        if ((s = rd32(io, diag, EldenIrisBlkIris, IRIS_CTRL_STATUS, &st)))
            return s;
        if (st != 0u) break;
        io->delay_us(io->ctx, 100u);
    }
    diag->ctrl_status = st;
    if (st == 0u) {
        diag->status = EldenIrisPwrTimeout;
        return EldenIrisPwrTimeout;
    }
    if ((st & IRIS_CTRL_STATUS_ERR_MASK) == IRIS_CTRL_STATUS_ERR_UC) {
        diag->status = EldenIrisPwrBadUc;
        return EldenIrisPwrBadUc;
    }

    diag->step = 22u;
    if ((s = wr32(io, diag, EldenIrisBlkIris, IRIS_CPU_CS_H2XSOFTINTEN, 1u)) ||
        (s = wr32(io, diag, EldenIrisBlkIris, IRIS_CPU_CS_X2RPMH, 0u)))
        return s;

    /* Switch MVS0_GDSC to HW_CONTROL after firmware boot (matches Linux iris_vpu_set_hwmode). */
    diag->step = 23u;
    if ((s = wr32(io, diag, EldenIrisBlkIris, IRIS_CPU_CS_AHB_SYNC_RESET,
                  IRIS_BRIDGE_SW_RESET | IRIS_BRIDGE_HW_RESET_DIS)) ||
        (s = wr32(io, diag, EldenIrisBlkIris, IRIS_CPU_CS_AHB_SYNC_RESET,
                  IRIS_BRIDGE_HW_RESET_DIS)) ||
        (s = wr32(io, diag, EldenIrisBlkIris, IRIS_CPU_CS_AHB_SYNC_RESET, 0u)) ||
        (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_GDSCR, GdscHwCtrl, GdscHwCtrl)))
        return s;
    io->delay_us(io->ctx, 1u);

    return EldenIrisPwrOk;
}

static EldenIrisPwrStatus disable_branch_poll(const EldenIrisPwrIo *io, EldenIrisPwrDiag *d,
                                              EldenIrisBlock blk, uint32_t off, int allow_hwcg_skip)
{
    uint32_t v = 0;
    EldenIrisPwrStatus s = rd32(io, d, blk, off, &v);
    if (s) return s;
    if (v & ClkEnable) {
        v &= ~ClkEnable;
        s = wr32(io, d, blk, off, v);
        if (s) return s;
    }
    if (allow_hwcg_skip && (v & ClkHwcg)) return EldenIrisPwrOk;
    for (uint32_t us = 0; ; ++us) {
        s = rd32(io, d, blk, off, &v);
        if (s) return s;
        if ((v & ClkOff) != 0u) return EldenIrisPwrOk;
        if (us >= 200u) {
            d->status = EldenIrisPwrTimeout;
            return EldenIrisPwrTimeout;
        }
        io->delay_us(io->ctx, 1u);
    }
}

static EldenIrisPwrStatus disable_gdsc(const EldenIrisPwrIo *io, EldenIrisPwrDiag *d,
                                       uint32_t gdscr, uint32_t cfg_gdscr, int clear_hw_ctrl)
{
    EldenIrisPwrStatus s;
    if (clear_hw_ctrl) {
        uint32_t v = 0;
        if ((s = rd32(io, d, EldenIrisBlkVideocc, gdscr, &v)))
            return s;
        if (v & GdscHwCtrl) {
            if ((s = wr32(io, d, EldenIrisBlkVideocc, gdscr, v & ~GdscHwCtrl)))
                return s;
            io->delay_us(io->ctx, 1u);
            if ((s = poll_eq(io, d, EldenIrisBlkVideocc, cfg_gdscr, CfgGdscPwrUp, CfgGdscPwrUp, 2000u)))
                return s;
        }
    }
    if ((s = rmw32(io, d, EldenIrisBlkVideocc, gdscr, GdscSwColl, GdscSwColl)))
        return s;
    return poll_eq(io, d, EldenIrisBlkVideocc, cfg_gdscr, CfgGdscPwrUp, 0u, 2000u);
}

static EldenIrisPwrStatus noc_lpi_power_down(const EldenIrisPwrIo *io, EldenIrisPwrDiag *d,
                                             uint32_t ctrl_reg, uint32_t stat_reg)
{
    EldenIrisPwrStatus s;
    uint32_t v = 0;
    for (uint32_t count = 0; count < 1000u; ++count) {
        if ((s = wr32(io, d, EldenIrisBlkIris, ctrl_reg, IRIS_NOC_LPI_REQ_DOWN)))
            return s;
        io->delay_us(io->ctx, 15u);
        if ((s = rd32(io, d, EldenIrisBlkIris, stat_reg, &v)))
            return s;
        if ((v & IRIS_NOC_LPI_DONE) || !(v & (IRIS_NOC_LPI_DENY | IRIS_NOC_LPI_ACTIVE)))
            break;
        if ((s = wr32(io, d, EldenIrisBlkIris, ctrl_reg, 0u)))
            return s;
        io->delay_us(io->ctx, 15u);
    }
    s = poll_eq(io, d, EldenIrisBlkIris, stat_reg, IRIS_NOC_LPI_DONE, IRIS_NOC_LPI_DONE, 2000u);
    (void)wr32(io, d, EldenIrisBlkIris, ctrl_reg, 0u);
    return s;
}

EldenIrisPwrStatus elden_iris_vpu_check_pc_ready(const EldenIrisPwrIo *io,
                                                 int *need_cmd,
                                                 uint32_t *out_ctrl,
                                                 uint32_t *out_tz_cpu,
                                                 EldenIrisPwrDiag *diag)
{
    if (!io || !io->read32 || !need_cmd || !diag)
        return EldenIrisPwrArg;
    *diag = (EldenIrisPwrDiag){0};
    *need_cmd = 0;
    uint32_t ctrl = 0, tz = 0;
    EldenIrisPwrStatus s;
    diag->step = 30u;
    if ((s = rd32(io, diag, EldenIrisBlkIris, IRIS_CTRL_STATUS, &ctrl)))
        return s;
    diag->ctrl_status = ctrl;
    if (out_ctrl) *out_ctrl = ctrl;
    if (ctrl & IRIS_CTRL_STATUS_PC_READY) {
        if (out_tz_cpu) (void)rd32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_TZ_CPU_STATUS, out_tz_cpu);
        return EldenIrisPwrOk;
    }
    if ((s = rd32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_TZ_CPU_STATUS, &tz)))
        return s;
    if (out_tz_cpu) *out_tz_cpu = tz;
    if (!(tz & 1u) || !(ctrl & IRIS_CTRL_STATUS_IDLE_BIT)) {
        diag->status = EldenIrisPwrBusy;
        return EldenIrisPwrBusy;
    }
    *need_cmd = 1;
    return EldenIrisPwrOk;
}

EldenIrisPwrStatus elden_iris_vpu_wait_pc_ready(const EldenIrisPwrIo *io, EldenIrisPwrDiag *diag)
{
    if (!io || !io->read32 || !io->delay_us || !diag)
        return EldenIrisPwrArg;
    *diag = (EldenIrisPwrDiag){0};
    EldenIrisPwrStatus s;
    uint32_t v = 0;

    diag->step = 31u;
    for (uint32_t i = 0; i < 20u; ++i) {
        if ((s = rd32(io, diag, EldenIrisBlkIris, IRIS_CTRL_STATUS, &v)))
            return s;
        diag->ctrl_status = v;
        if (v & IRIS_CTRL_STATUS_PC_READY) break;
        io->delay_us(io->ctx, 250u);
    }
    if (!(v & IRIS_CTRL_STATUS_PC_READY)) {
        diag->status = EldenIrisPwrTimeout;
        return EldenIrisPwrTimeout;
    }

    diag->step = 32u;
    for (uint32_t i = 0; i < 20u; ++i) {
        if ((s = rd32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_TZ_CPU_STATUS, &v)))
            return s;
        if (v & 1u) return EldenIrisPwrOk;
        io->delay_us(io->ctx, 250u);
    }
    diag->status = EldenIrisPwrTimeout;
    return EldenIrisPwrTimeout;
}

EldenIrisPwrStatus elden_iris_vpu_mask_irqs(const EldenIrisPwrIo *io, EldenIrisPwrDiag *diag)
{
    if (!io || !io->read32 || !io->write32 || !diag)
        return EldenIrisPwrArg;
    *diag = (EldenIrisPwrDiag){0};
    diag->step = 33u;
    return rmw32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_INTR_MASK,
                 IRIS_INTR_A2H | IRIS_INTR_A2HWD, IRIS_INTR_A2H | IRIS_INTR_A2HWD);
}

EldenIrisPwrStatus elden_iris_vpu_power_off(const EldenIrisPwrIo *io, EldenIrisPwrDiag *diag)
{
    if (!io || !io->read32 || !io->write32 || !io->delay_us || !diag)
        return EldenIrisPwrArg;
    *diag = (EldenIrisPwrDiag){0};
    EldenIrisPwrStatus s = EldenIrisPwrOk;
    EldenIrisPwrStatus first_err = EldenIrisPwrOk;

    /* 1. iris_vpu35_power_off_hw -> iris_vpu33_power_off_hardware */
    diag->step = 40u;
    uint32_t pwr_st = 0;
    if ((s = rd32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_CORE_PWR_STAT, &pwr_st)) == EldenIrisPwrOk &&
        (pwr_st & (1u << 1)) != 0u) {
        uint32_t clk_cfg = 0;
        if (rd32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_CORE_CLK_CFG, &clk_cfg) == EldenIrisPwrOk && clk_cfg)
            (void)wr32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_CORE_CLK_CFG, 0u);
        int pipes_idle = 1;
        for (uint32_t i = 0; i < IRIS_NUM_VPP_PIPES; ++i) {
            if (poll_eq(io, diag, EldenIrisBlkIris, IRIS_VCODEC_SS_IDLE_0 + 4u * i,
                        IRIS_VCODEC_SS_IDLE_BIT, IRIS_VCODEC_SS_IDLE_BIT, 20000u) != EldenIrisPwrOk) {
                pipes_idle = 0;
                break;
            }
        }
        if (pipes_idle &&
            noc_lpi_power_down(io, diag, IRIS_AON_MVP_LPI_CTRL, IRIS_AON_MVP_LPI_STAT) == EldenIrisPwrOk) {
            (void)wr32(io, diag, EldenIrisBlkIris, IRIS_CPU_CS_AHB_SYNC_RESET,
                       IRIS_BRIDGE_SW_RESET | IRIS_BRIDGE_HW_RESET_DIS);
            (void)wr32(io, diag, EldenIrisBlkIris, IRIS_CPU_CS_AHB_SYNC_RESET,
                       IRIS_BRIDGE_HW_RESET_DIS);
            (void)wr32(io, diag, EldenIrisBlkIris, IRIS_CPU_CS_AHB_SYNC_RESET, 0u);
        }
    }

    /* Disable MVS0 HW_CONTROL, gate MVS0_CLK, collapse MVS0_GDSC, gate MVS0_FREERUN(mem) & AXI0. */
    diag->step = 41u;
    {
        uint32_t v = 0;
        if ((s = rd32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_GDSCR, &v)) == EldenIrisPwrOk &&
            (v & GdscHwCtrl)) {
            (void)wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_GDSCR, v & ~GdscHwCtrl);
            io->delay_us(io->ctx, 1u);
            (void)poll_eq(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CFG_GDSCR,
                          CfgGdscPwrUp, CfgGdscPwrUp, 2000u);
        }
    }
    diag->step = 42u;
    (void)disable_branch_poll(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CLK, 1);
    diag->step = 43u;
    if ((s = disable_gdsc(io, diag, IRIS_VCC_MVS0_GDSCR, IRIS_VCC_MVS0_CFG_GDSCR, 0)) && !first_err)
        first_err = s;
    diag->step = 44u;
    /* clk_branch2_mem_disable(mem_enable_invert=true): SET BIT(3) of +0x8090 before branch disable. */
    (void)rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_FREERUN_MEM, MemInvBit, MemInvBit);
    (void)disable_branch_poll(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_FREERUN_CLK, 0);
    diag->step = 45u;
    (void)disable_branch_poll(io, diag, EldenIrisBlkGcc, IRIS_GCC_VIDEO_AXI0_CLK, 0);

    /* 2. iris_vpu35_vpu4x_power_off_controller */
    diag->step = 46u;
    (void)wr32(io, diag, EldenIrisBlkIris, IRIS_CPU_CS_X2RPMH,
               IRIS_X2RPMH_MSK_TENSILICA | IRIS_X2RPMH_MSK_CORE_PWR_ON);
    (void)wr32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_CPU_LPI_CTRL, IRIS_NOC_LPI_REQ_DOWN);
    if (poll_eq(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_CPU_LPI_STAT,
                IRIS_NOC_LPI_DONE, IRIS_NOC_LPI_DONE, 2000u) == EldenIrisPwrOk) {
        (void)wr32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_CPU_LPI_CTRL, 0u);
        diag->step = 47u;
        if (noc_lpi_power_down(io, diag, IRIS_AON_CTL_LPI_CTRL, IRIS_AON_CTL_LPI_STAT) == EldenIrisPwrOk) {
            diag->step = 48u;
            (void)wr32(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_DBG_LPI_CTRL, 0u);
            (void)poll_eq(io, diag, EldenIrisBlkIris, IRIS_WRAPPER_DBG_LPI_STAT, 0xffffffffu, 0u, 2000u);
        }
    }

    diag->step = 49u;
    (void)disable_branch_poll(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0C_CLK, 0);
    (void)disable_branch_poll(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0C_FREERUN_CLK, 0);
    (void)disable_branch_poll(io, diag, EldenIrisBlkGcc, IRIS_GCC_VIDEO_AXI1_CLK, 0);

    diag->step = 50u;
    if ((s = disable_gdsc(io, diag, IRIS_VCC_MVS0C_GDSCR, IRIS_VCC_MVS0C_CFG_GDSCR, 0)) && !first_err)
        first_err = s;

    /* Pulse SM8750 sm8750_clk_reset_table (bus0/AXI0, bus1/AXI1, MVS0C_FREERUN, MVS0_FREERUN ARES). */
    diag->step = 51u;
    (void)rmw32(io, diag, EldenIrisBlkGcc, IRIS_GCC_VIDEO_AXI0_CLK, ClkAres, ClkAres);
    (void)rmw32(io, diag, EldenIrisBlkGcc, IRIS_GCC_VIDEO_AXI1_CLK, ClkAres, ClkAres);
    (void)rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0C_FREERUN_CLK, ClkAres, ClkAres);
    (void)rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_FREERUN_CLK, ClkAres, ClkAres);
    io->delay_us(io->ctx, 2u);
    (void)rmw32(io, diag, EldenIrisBlkGcc, IRIS_GCC_VIDEO_AXI0_CLK, ClkAres, 0u);
    (void)rmw32(io, diag, EldenIrisBlkGcc, IRIS_GCC_VIDEO_AXI1_CLK, ClkAres, 0u);
    (void)rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0C_FREERUN_CLK, ClkAres, 0u);
    (void)rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_FREERUN_CLK, ClkAres, 0u);

    /* 3. Park MVS0_CLK_SRC on safe XO source (clk_rcg2_shared_disable) and put PLL0 in STANDBY. */
    diag->step = 52u;
    if (rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgForceEn, RcgForceEn) == EldenIrisPwrOk &&
        poll_eq(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgRootOff | RcgForceEn, RcgForceEn, 500u) == EldenIrisPwrOk) {
        (void)rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CFG_RCGR, RcgCfgMask, 0u);
        (void)rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgUpdate, RcgUpdate);
        (void)poll_eq(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgUpdate, 0u, 500u);
    }
    (void)rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgForceEn, 0u);
    (void)poll_eq(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_CMD_RCGR, RcgForceEn, 0u, 500u);

    diag->step = 53u;
    (void)rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_MODE, PllOutCtrl, 0u);
    (void)rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_USER_CTL, PllOutMask, 0u);
    (void)wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_OPMODE, 0u);

    return first_err;
}

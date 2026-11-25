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
    ClkOff        = 1u << 31,
    ClkFsmMask    = 0x70000000u,
    ClkFsmOn      = 0x20000000u,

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
            (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_MODE, PllOutCtrl, 0u)) ||
            (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_L_VAL, 0x00440025u)) ||
            (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_ALPHA_VAL, 0x00008000u)) ||
            (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_CONFIG_CTL, 0x19660387u)) ||
            (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_CONFIG_CTL_U, 0x098060a0u)) ||
            (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_CONFIG_CTL_U1, 0xb416cb20u)) ||
            (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_USER_CTL, 0x00000000u)) ||
            (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_USER_CTL_U, 0x00000002u)) ||
            (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_MODE, PllResetN, PllResetN)) ||
            (s = wr32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_OPMODE, PllOpmodeRun)) ||
            (s = poll_eq(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_MODE, PllLockDet, PllLockDet, 1500u)) ||
            (s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_PLL0_USER_CTL, 0x7u, 0x7u)) ||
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

    /* Switch MVS0_GDSC to HW_CONTROL after firmware boot. */
    diag->step = 23u;
    if ((s = rmw32(io, diag, EldenIrisBlkVideocc, IRIS_VCC_MVS0_GDSCR, GdscHwCtrl, GdscHwCtrl)))
        return s;
    io->delay_us(io->ctx, 1u);

    return EldenIrisPwrOk;
}

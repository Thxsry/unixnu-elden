/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C SM8750 GCC + VIDEOCC + Iris VPU35 clock, GDSC, and boot register sequencer. */
#ifndef ELDEN_IRIS_POWER_H
#define ELDEN_IRIS_POWER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EldenIrisBlkGcc = 0,
    EldenIrisBlkVideocc = 1,
    EldenIrisBlkIris = 2,
} EldenIrisBlock;

typedef enum {
    EldenIrisPwrOk = 0,
    EldenIrisPwrArg = -22,
    EldenIrisPwrIoErr = -5,
    EldenIrisPwrTimeout = -110,
    EldenIrisPwrBusy = -16,
    EldenIrisPwrBadUc = -71,
} EldenIrisPwrStatus;

typedef struct EldenIrisPwrIo {
    void *ctx;
    int (*read32)(void *ctx, EldenIrisBlock blk, uint32_t off, uint32_t *val);
    int (*write32)(void *ctx, EldenIrisBlock blk, uint32_t off, uint32_t val);
    void (*delay_us)(void *ctx, uint32_t us);
} EldenIrisPwrIo;

typedef struct EldenIrisPwrDiag {
    uint32_t step;
    uint32_t blk;
    uint32_t reg;
    uint32_t last_val;
    uint32_t ctrl_status;
    int32_t  status;
} EldenIrisPwrDiag;

/* Step 1: GCC always-on clocks + VIDEOCC PLL0 (720 MHz) + SM8750 silicon tuning + MVS0_CLK_SRC. */
EldenIrisPwrStatus elden_iris_videocc_init(const EldenIrisPwrIo *io, EldenIrisPwrDiag *diag);

/* Step 2: MVS0C GDSC + AXI1 + MVS0C_FREERUN + MVS0C_CLK -> MVS0 GDSC + AXI0 + MVS0_FREERUN(mem) + MVS0_CLK. */
EldenIrisPwrStatus elden_iris_vpu_power_on(const EldenIrisPwrIo *io, EldenIrisPwrDiag *diag);

/* Step 3 (after PAS_AUTH_AND_RESET + MEM_PROTECT_VIDEO_VAR, or after PAS_SET_REMOTE_STATE(1,0)):
 * program UC/QTBL/SFR/SPARE_0, trigger CTRL_INIT, poll CTRL_STATUS, enable H2XSOFTINTEN + unmask
 * X2RPMH, pulse AHB_SYNC_RESET, set MVS0_GDSC HW_CONTROL. */
EldenIrisPwrStatus elden_iris_vpu_boot_regs(const EldenIrisPwrIo *io,
                                            uint32_t uc_iova, uint32_t uc_size,
                                            uint32_t qtbl_iova, uint32_t sfr_iova,
                                            EldenIrisPwrDiag *diag);

/* Runtime PM suspend pre-check (mirrors Linux iris_vpu_prepare_pc entry):
 *   *need_cmd = 0, returns Ok   -> CTRL_STATUS already has PC_READY (skip HFI_CMD_POWER_COLLAPSE)
 *   *need_cmd = 1, returns Ok   -> Xtensa idle + WFI (caller should send HFI_CMD_POWER_COLLAPSE)
 *   returns EldenIrisPwrBusy    -> Xtensa still active (retry later) */
EldenIrisPwrStatus elden_iris_vpu_check_pc_ready(const EldenIrisPwrIo *io,
                                                 int *need_cmd,
                                                 uint32_t *out_ctrl,
                                                 uint32_t *out_tz_cpu,
                                                 EldenIrisPwrDiag *diag);

/* Poll CTRL_STATUS PC_READY and WRAPPER_TZ_CPU_STATUS WFI after HFI_CMD_POWER_COLLAPSE. */
EldenIrisPwrStatus elden_iris_vpu_wait_pc_ready(const EldenIrisPwrIo *io, EldenIrisPwrDiag *diag);

/* Mask A2H and A2HWD interrupts before TZ remote-state suspend / GDSC collapse. */
EldenIrisPwrStatus elden_iris_vpu_mask_irqs(const EldenIrisPwrIo *io, EldenIrisPwrDiag *diag);

/* Full SM8750 VPU35 power-off (mirrors Linux iris_vpu35_power_off_hw +
 * iris_vpu35_vpu4x_power_off_controller + clk_rcg2_shared_disable + taycan_elu standby):
 * collapses MVS0_GDSC + MVS0C_GDSC, gates AXI0/AXI1/MVS0/MVS0C clocks, pulses 4 ARES resets,
 * parks MVS0_CLK_SRC on XO, and puts VIDEO_CC_PLL0 into STANDBY. */
EldenIrisPwrStatus elden_iris_vpu_power_off(const EldenIrisPwrIo *io, EldenIrisPwrDiag *diag);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_IRIS_POWER_H */

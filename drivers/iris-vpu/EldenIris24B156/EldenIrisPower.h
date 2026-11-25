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

/* Step 3 (after PAS_AUTH_AND_RESET + MEM_PROTECT_VIDEO_VAR): program UC/QTBL/SFR/SPARE_0,
 * trigger CTRL_INIT, poll CTRL_STATUS, enable H2XSOFTINTEN + unmask X2RPMH, set MVS0_GDSC HW_CONTROL. */
EldenIrisPwrStatus elden_iris_vpu_boot_regs(const EldenIrisPwrIo *io,
                                            uint32_t uc_iova, uint32_t uc_size,
                                            uint32_t qtbl_iova, uint32_t sfr_iova,
                                            EldenIrisPwrDiag *diag);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_IRIS_POWER_H */

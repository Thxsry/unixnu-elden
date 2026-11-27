/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) DPU 12.0 External DisplayPort Scanout Pipeline (Phase 2B).
 *
 * Strictly disjoint hardware allocation from the internal LCD panel (CTL0/VIG0-1/LM0-1/PP0-1/DSC0/INTF_1-2):
 *   - MDP TOP0   : 0x0ae01000 (ONLY touches INTF_0 bits 24/25 in INTR_EN/STATUS/CLEAR & MDP_DP_PHY_INTF_SEL)
 *   - CTL1       : 0x0ae17000 (MDP +0x16000)
 *   - VIG2 / VIG3: 0x0ae09000 / 0x0ae0b000 (MDP +0x08000 / +0x0a000; VIG3 used when width > 2560)
 *   - LM2 / LM3  : 0x0ae47000 / 0x0ae48000 (MDP +0x46000 / +0x47000)
 *   - PP2 / PP3  : 0x0ae6c000 / 0x0ae6d000 (MDP +0x6b000 / +0x6c000)
 *   - MERGE_3D_1 : 0x0ae50000 (MDP +0x4f000; active only in dual-LM mode for width > 2560, e.g. 4K60)
 *   - INTF_0     : 0x0ae35000 (MDP +0x34000; DP0 video-mode timing engine + VSYNC IRQ bit 25)
 *
 * All register offsets & bitmasks verified directly against:
 *   - Linux drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_12_0_sm8750.h
 *   - Linux dpu_hw_ctl.c, dpu_hw_sspp.c, dpu_hw_intf.c, dpu_hw_pingpong.c, dpu_hw_interrupts.c
 *   - TB322FC live-proven LegacyDisplayProbe.cpp DPU 12.0 VIG/LM/CTL register values
 *
 * Pure freestanding C11 (-mgeneral-regs-only):
 *   - Zero heap allocations
 *   - Zero mutable globals (__DATA_rw == 0 B)
 *   - Strictly bounded polls on every wait loop
 */
#ifndef ELDEN_DP_DPU_H
#define ELDEN_DP_DPU_H

#include "EldenDpAux.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- SM8750 DPU 12.0 Physical Addresses ---------------- */
#define ELDEN_DPU_MDP_TOP_PA            0x0ae01000ULL
#define ELDEN_DPU_MDP_TOP_BYTES         0x00001000u
#define ELDEN_DPU_VIG2_PA               0x0ae09000ULL /* MDP + 0x08000 */
#define ELDEN_DPU_VIG3_PA               0x0ae0b000ULL /* MDP + 0x0a000 */
#define ELDEN_DPU_VIG_BYTES             0x00002000u
#define ELDEN_DPU_CTL1_PA               0x0ae17000ULL /* MDP + 0x16000 */
#define ELDEN_DPU_CTL_BYTES             0x00001000u
#define ELDEN_DPU_INTF0_PA              0x0ae35000ULL /* MDP + 0x34000 */
#define ELDEN_DPU_INTF_BYTES            0x00001000u
#define ELDEN_DPU_LM2_PA                0x0ae47000ULL /* MDP + 0x46000 */
#define ELDEN_DPU_LM3_PA                0x0ae48000ULL /* MDP + 0x47000 */
#define ELDEN_DPU_LM_BYTES              0x00001000u
#define ELDEN_DPU_MERGE3D1_PA           0x0ae50000ULL /* MDP + 0x4f000 */
#define ELDEN_DPU_MERGE3D_BYTES         0x00001000u
#define ELDEN_DPU_PP2_PA                0x0ae6c000ULL /* MDP + 0x6b000 */
#define ELDEN_DPU_PP3_PA                0x0ae6d000ULL /* MDP + 0x6c000 */
#define ELDEN_DPU_PP_BYTES              0x00001000u

/* SM8750 DPU 12.0 limits */
#define ELDEN_DPU_MAX_SINGLE_LM_WIDTH   2560u
#define ELDEN_DPU_MAX_DUAL_LM_WIDTH     5120u
#define ELDEN_DPU_MAX_HEIGHT            4320u

/* MDP TOP0 interrupt & DP PHY mux registers (offset from 0x0ae01000) */
#define ELDEN_DPU_TOP_INTR_EN           0x0010u
#define ELDEN_DPU_TOP_INTR_STATUS       0x0014u
#define ELDEN_DPU_TOP_INTR_CLEAR        0x0018u
#define  ELDEN_DPU_IRQ_INTF0_UNDERRUN   (1u << 24)
#define  ELDEN_DPU_IRQ_INTF0_VSYNC      (1u << 25)
#define  ELDEN_DPU_IRQ_INTF0_MASK       (ELDEN_DPU_IRQ_INTF0_UNDERRUN | ELDEN_DPU_IRQ_INTF0_VSYNC)
#define ELDEN_DPU_TOP_DP_PHY_INTF_SEL   0x0460u
#define  ELDEN_DPU_DP_PHY_SEL_INTF0_MASK 0x00000007u

/* CTL1 registers (offset from 0x0ae17000, verified dpu_hw_ctl.c) */
#define ELDEN_DPU_CTL_LAYER_LM2         0x0008u /* (LM_2 - LM_0) * 4 */
#define ELDEN_DPU_CTL_LAYER_LM3         0x000cu /* (LM_3 - LM_0) * 4 */
#define ELDEN_DPU_CTL_TOP               0x0014u
#define  ELDEN_DPU_CTL_TOP_GROUP_NONE   (0xfu << 28)
#define ELDEN_DPU_CTL_FLUSH             0x0018u
#define  ELDEN_DPU_FLUSH_VIG2           (1u << 2)
#define  ELDEN_DPU_FLUSH_LM2            (1u << 8)
#define  ELDEN_DPU_FLUSH_LM3            (1u << 9)
#define  ELDEN_DPU_FLUSH_CTL            (1u << 17)
#define  ELDEN_DPU_FLUSH_VIG3           (1u << 18)
#define  ELDEN_DPU_FLUSH_MERGE_3D       (1u << 23)
#define  ELDEN_DPU_FLUSH_INTF           (1u << 31)
#define ELDEN_DPU_CTL_START             0x001cu
#define ELDEN_DPU_CTL_SW_RESET          0x0030u
#define ELDEN_DPU_CTL_LAYER_EXT_LM2     0x0048u
#define ELDEN_DPU_CTL_LAYER_EXT_LM3     0x004cu
#define ELDEN_DPU_CTL_LAYER_EXT2_LM2    0x0078u
#define ELDEN_DPU_CTL_LAYER_EXT2_LM3    0x007cu
#define ELDEN_DPU_CTL_LAYER_EXT3_LM2    0x00a8u
#define ELDEN_DPU_CTL_LAYER_EXT3_LM3    0x00acu
#define ELDEN_DPU_CTL_LAYER_EXT4_LM2    0x00c0u
#define ELDEN_DPU_CTL_LAYER_EXT4_LM3    0x00c4u
#define ELDEN_DPU_CTL_MERGE_3D_ACTIVE   0x00e4u
#define  ELDEN_DPU_MERGE3D_1_BIT        (1u << 1)
#define ELDEN_DPU_CTL_INTF_ACTIVE       0x00f4u
#define  ELDEN_DPU_INTF_0_BIT           (1u << 0)
#define ELDEN_DPU_CTL_FETCH_PIPE_ACTIVE 0x00fcu
#define ELDEN_DPU_CTL_MERGE_3D_FLUSH    0x0100u
#define ELDEN_DPU_CTL_INTF_FLUSH        0x0110u
#define ELDEN_DPU_CTL_PIPE_ACTIVE       0x012cu
#define  ELDEN_DPU_PIPE_VIG2_BIT        (1u << 18)
#define  ELDEN_DPU_PIPE_VIG3_BIT        (1u << 19)
#define ELDEN_DPU_CTL_LAYER_ACTIVE      0x0130u
#define  ELDEN_DPU_LAYER_LM2_BIT        (1u << 2)
#define  ELDEN_DPU_LAYER_LM3_BIT        (1u << 3)
#define ELDEN_DPU_CTL_INTF_MASTER       0x0134u

#define ELDEN_DPU_CTL_BORDER_OUT        (1u << 24)
#define ELDEN_DPU_CTL_STAGE0_VIG2       (1u << 6)  /* dpu_hw_ctl.c ctl_blend_config[SSPP_VIG2] shift=6 */
#define ELDEN_DPU_CTL_STAGE0_VIG3       (1u << 26) /* dpu_hw_ctl.c ctl_blend_config[SSPP_VIG3] shift=26 */

/* VIG SSPP registers (offset from 0x0ae09000 / 0x0ae0b000, verified LegacyDisplayProbe.cpp) */
#define ELDEN_DPU_SSPP_SRC_SIZE         0x0000u
#define ELDEN_DPU_SSPP_SRC_XY           0x0008u
#define ELDEN_DPU_SSPP_OUT_SIZE         0x000cu
#define ELDEN_DPU_SSPP_OUT_XY           0x0010u
#define ELDEN_DPU_SSPP_SRC0_ADDR        0x0014u
#define ELDEN_DPU_SSPP_SRC1_ADDR        0x0018u
#define ELDEN_DPU_SSPP_SRC2_ADDR        0x001cu
#define ELDEN_DPU_SSPP_SRC3_ADDR        0x0020u
#define ELDEN_DPU_SSPP_SRC_YSTRIDE0     0x0024u
#define ELDEN_DPU_SSPP_SRC_YSTRIDE1     0x0028u
#define ELDEN_DPU_SSPP_SRC_FORMAT       0x0030u
#define  ELDEN_DPU_FMT_BGRA8888         0x000237ffu
#define ELDEN_DPU_SSPP_SRC_UNPACK       0x0034u
#define  ELDEN_DPU_UNPACK_BGRA          0x03020001u
#define ELDEN_DPU_SSPP_SRC_OP_MODE      0x0038u
#define  ELDEN_DPU_OP_PE_OVERRIDE       0x80000000u
#define ELDEN_DPU_SSPP_PIX_EXT_C0_LR    0x0100u
#define ELDEN_DPU_SSPP_PIX_EXT_C0_TB    0x0104u
#define ELDEN_DPU_SSPP_PIX_EXT_C0_REQ   0x0108u
#define ELDEN_DPU_SSPP_PIX_EXT_C12_LR   0x0110u
#define ELDEN_DPU_SSPP_PIX_EXT_C12_TB   0x0114u
#define ELDEN_DPU_SSPP_PIX_EXT_C12_REQ  0x0118u
#define ELDEN_DPU_SSPP_PIX_EXT_C3_LR    0x0120u
#define ELDEN_DPU_SSPP_PIX_EXT_C3_TB    0x0124u
#define ELDEN_DPU_SSPP_PIX_EXT_C3_REQ   0x0128u
#define ELDEN_DPU_SSPP_MULTIRECT_OPMODE 0x0170u
#define ELDEN_DPU_SSPP_QSEED_CONFIG     0x0a04u
#define  ELDEN_DPU_QSEED_BYPASS_8B      0x00004000u
#define ELDEN_DPU_SSPP_CSC10_OP_MODE    0x1a00u

/* Layer Mixer LM2/LM3 registers (offset from 0x0ae47000 / 0x0ae48000) */
#define ELDEN_DPU_LM_OP_MODE            0x0000u
#define  ELDEN_DPU_LM_OP_SPLIT_RIGHT    (1u << 31)
#define ELDEN_DPU_LM_OUT_SIZE           0x0004u
#define ELDEN_DPU_LM_BORDER_COLOR_0     0x0008u
#define ELDEN_DPU_LM_BORDER_COLOR_1     0x000cu
#define ELDEN_DPU_LM_BG_SRC             0x0014u
#define ELDEN_DPU_LM_BLEND0_OP          0x0020u
#define  ELDEN_DPU_LM_BLEND_OPAQUE      0x00000100u
#define ELDEN_DPU_LM_BLEND0_CONST_ALPHA 0x0024u
#define  ELDEN_DPU_LM_ALPHA_FG_255      0x000000ffu
#define ELDEN_DPU_LM_STAGE0_SRC         0x0044u
#define  ELDEN_DPU_LM_SRC_VIG2          ((1u << 6) | 2u) /* 0x42 */
#define  ELDEN_DPU_LM_SRC_VIG3          ((1u << 6) | 3u) /* 0x43 */

/* PingPong PP2/PP3 registers (offset from 0x0ae6c000 / 0x0ae6d000) */
#define ELDEN_DPU_PP_TEAR_CHECK_EN      0x0000u
#define ELDEN_DPU_PP_DSC_MODE           0x00a0u
#define ELDEN_DPU_PP_DITHER_EN          0x00e0u

/* MERGE_3D_1 registers (offset from 0x0ae50000) */
#define ELDEN_DPU_MERGE3D_MUX           0x0000u
#define ELDEN_DPU_MERGE3D_MODE          0x0004u
#define  ELDEN_DPU_MERGE3D_MODE_OFF     0u
#define  ELDEN_DPU_MERGE3D_MODE_H_ROW   1u

/* INTF_0 registers (offset from 0x0ae35000, verified dpu_hw_intf.c) */
#define ELDEN_DPU_INTF_TIMING_EN        0x0000u
#define ELDEN_DPU_INTF_CONFIG           0x0004u
#define ELDEN_DPU_INTF_HSYNC_CTL        0x0008u
#define ELDEN_DPU_INTF_VSYNC_PERIOD_F0  0x000cu
#define ELDEN_DPU_INTF_VSYNC_WIDTH_F0   0x0014u
#define ELDEN_DPU_INTF_DISP_V_START_F0  0x001cu
#define ELDEN_DPU_INTF_DISP_V_END_F0    0x0024u
#define ELDEN_DPU_INTF_DISP_HCTL        0x003cu
#define ELDEN_DPU_INTF_POLARITY_CTL     0x0050u
#define ELDEN_DPU_INTF_UNDERFLOW_COLOR  0x0054u
#define ELDEN_DPU_INTF_HSYNC_SKEW       0x0058u
#define ELDEN_DPU_INTF_CONFIG2          0x0060u
#define  ELDEN_DPU_INTF_CFG2_WIDEN      (1u << 0)
#define  ELDEN_DPU_INTF_CFG2_DATA_HCTL  (1u << 4)
#define ELDEN_DPU_INTF_DISP_DATA_HCTL   0x0064u
#define ELDEN_DPU_INTF_FRAME_LINE_EN    0x00a8u
#define ELDEN_DPU_INTF_FRAME_COUNT      0x00acu
#define ELDEN_DPU_INTF_LINE_COUNT       0x00b0u
#define ELDEN_DPU_INTF_MUX              0x025cu
#define  ELDEN_DPU_INTF_MUX_PP2         2u
#define ELDEN_DPU_INTF_STATUS           0x026cu

/* Status codes (match EldenDpRegs.h) */
#define ELDEN_DPU_OK                    0
#define ELDEN_DPU_ERR_IO                (-5)
#define ELDEN_DPU_ERR_BUSY              (-16)
#define ELDEN_DPU_ERR_INVAL             (-22)
#define ELDEN_DPU_ERR_UNSUPP            (-45)
#define ELDEN_DPU_ERR_TIMEOUT           (-60)

enum EldenDpDpuWin {
    EldenDpDpuWinMdpTop = 0,
    EldenDpDpuWinCtl1,
    EldenDpDpuWinVig2,
    EldenDpDpuWinVig3,
    EldenDpDpuWinLm2,
    EldenDpDpuWinLm3,
    EldenDpDpuWinPp2,
    EldenDpDpuWinPp3,
    EldenDpDpuWinMerge3d1,
    EldenDpDpuWinIntf0,
    EldenDpDpuWinCount,
};

typedef struct EldenDpDpuOps {
    void *ctx;
    uint32_t (*read32)(void *ctx, enum EldenDpDpuWin win, uint32_t off);
    void     (*write32)(void *ctx, enum EldenDpDpuWin win, uint32_t off, uint32_t val);
    void     (*delay_us)(void *ctx, unsigned us);
    void     (*barrier)(void *ctx);
} EldenDpDpuOps;

typedef struct EldenDpDpuState {
    EldenDpDpuOps ops;
    bool          active;
    bool          dual_lm;
    bool          widebus;
    bool          vsync_irq_enabled;
    uint16_t      width;
    uint16_t      height;
    uint16_t      refresh_hz;
    uint32_t      stride;
    uint32_t      current_iova;
    uint32_t      flips;
    uint32_t      vsync_count;
    uint32_t      underrun_count;
} EldenDpDpuState;

/* Initialize state in memory (zero MMIO). */
int elden_dp_dpu_init(EldenDpDpuState *dpu, const EldenDpDpuOps *ops);

/* Program CTL1 + VIG2(/VIG3) + LM2(/LM3) + PP2(/PP3) + MERGE_3D_1 + INTF_0 for `mode`
 * scanning 32-bit BGRA framebuffer at 32-bit SMMU IOVA `fb_iova` with `stride` bytes/row. */
int elden_dp_dpu_configure(EldenDpDpuState *dpu,
                           const EldenDpVideoMode *mode,
                           uint32_t fb_iova,
                           uint32_t stride,
                           bool widebus);

/* Atomic zero-copy BGRA page flip on VIG2(/VIG3) via CTL1_FLUSH (rejects if flush still pending). */
int elden_dp_dpu_flip(EldenDpDpuState *dpu, uint32_t fb_iova, uint32_t stride, bool wait_latch);

/* Enable or disable INTF_0 VSYNC (bit 25) + underrun (bit 24) in MDP_TOP0_INTR_EN.
 * STRICTLY preserves all internal panel bits (bits 26..29). */
int elden_dp_dpu_vsync_irq_enable(EldenDpDpuState *dpu, bool enable);

/* Handle shared MDSS SPI 83 IRQ: inspects MDP_TOP0_INTR_STATUS bits 24/25, clears ONLY those
 * bits via MDP_TOP0_INTR_CLEAR, updates counters, and reports whether INTF_0 VSYNC/underrun fired. */
int elden_dp_dpu_vsync_irq_handle(EldenDpDpuState *dpu, bool *out_vsync, bool *out_underrun);

/* Read INTF_0 live frame & line counters. */
int elden_dp_dpu_read_counters(const EldenDpDpuState *dpu, uint32_t *out_frame, uint32_t *out_line);

/* Clean teardown of CTL1/INTF_0/MERGE_3D_1 leaving internal panel CTL0/INTF_1-2 untouched. */
int elden_dp_dpu_teardown(EldenDpDpuState *dpu);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_DP_DPU_H */

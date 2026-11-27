/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) DPU 12.0 External DisplayPort Scanout Pipeline (Phase 2B).
 * Pure freestanding C11 (-mgeneral-regs-only); zero heap allocs; zero mutable globals.
 */
#include "EldenDpDpu.h"
#include <string.h>

#define DPU_FLUSH_POLL_ITERS 500u
#define DPU_RESET_POLL_ITERS 200u

static inline uint32_t dpu_rd32(const EldenDpDpuState *d, enum EldenDpDpuWin w, uint32_t off)
{
    return d->ops.read32(d->ops.ctx, w, off);
}

static inline void dpu_wr32(const EldenDpDpuState *d, enum EldenDpDpuWin w, uint32_t off, uint32_t val)
{
    d->ops.write32(d->ops.ctx, w, off, val);
}

static inline void dpu_delay(const EldenDpDpuState *d, unsigned us)
{
    if (d->ops.delay_us) d->ops.delay_us(d->ops.ctx, us);
}

static inline void dpu_mb(const EldenDpDpuState *d)
{
    if (d->ops.barrier) d->ops.barrier(d->ops.ctx);
}

static void program_vig_pipe(const EldenDpDpuState *d, enum EldenDpDpuWin win,
                             uint32_t src_x, uint32_t pipe_w, uint32_t h,
                             uint32_t fb_iova, uint32_t stride)
{
    const uint32_t size = (h << 16) | (pipe_w & 0xffffu);

    /* Ensure RGB CSC10 is bypassed and QSEED is bypassed in 8-bit mode. */
    const uint32_t csc = dpu_rd32(d, win, ELDEN_DPU_SSPP_CSC10_OP_MODE);
    if (csc != UINT32_MAX && (csc & 1u) != 0u) {
        dpu_wr32(d, win, ELDEN_DPU_SSPP_CSC10_OP_MODE, csc & ~1u);
    }

    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC_SIZE,         size);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC_XY,           src_x & 0xffffu);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_OUT_SIZE,         size);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_OUT_XY,           0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC0_ADDR,        fb_iova);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC1_ADDR,        0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC2_ADDR,        0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC3_ADDR,        0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC_YSTRIDE0,     stride & 0xffffu);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC_YSTRIDE1,     0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC_FORMAT,       ELDEN_DPU_FMT_BGRA8888);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC_UNPACK,       ELDEN_DPU_UNPACK_BGRA);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_SRC_OP_MODE,      ELDEN_DPU_OP_PE_OVERRIDE);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_MULTIRECT_OPMODE, 0u);

    /* Pixel extension (required when PE_OVERRIDE bit 31 is set). */
    dpu_wr32(d, win, ELDEN_DPU_SSPP_PIX_EXT_C0_LR,  0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_PIX_EXT_C0_TB,  0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_PIX_EXT_C0_REQ, size);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_PIX_EXT_C12_LR, 0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_PIX_EXT_C12_TB, 0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_PIX_EXT_C12_REQ, size);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_PIX_EXT_C3_LR,  0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_PIX_EXT_C3_TB,  0u);
    dpu_wr32(d, win, ELDEN_DPU_SSPP_PIX_EXT_C3_REQ, size);

    dpu_wr32(d, win, ELDEN_DPU_SSPP_QSEED_CONFIG, ELDEN_DPU_QSEED_BYPASS_8B);
}

static void program_lm(const EldenDpDpuState *d, enum EldenDpDpuWin win,
                       uint32_t lm_w, uint32_t h, bool right_split, uint32_t src_slot)
{
    dpu_wr32(d, win, ELDEN_DPU_LM_OP_MODE,            right_split ? ELDEN_DPU_LM_OP_SPLIT_RIGHT : 0u);
    dpu_wr32(d, win, ELDEN_DPU_LM_OUT_SIZE,           (h << 16) | (lm_w & 0xffffu));
    dpu_wr32(d, win, ELDEN_DPU_LM_BORDER_COLOR_0,     0u);
    dpu_wr32(d, win, ELDEN_DPU_LM_BORDER_COLOR_1,     0u);
    dpu_wr32(d, win, ELDEN_DPU_LM_BG_SRC,             0u);
    dpu_wr32(d, win, ELDEN_DPU_LM_BLEND0_OP,          ELDEN_DPU_LM_BLEND_OPAQUE);
    dpu_wr32(d, win, ELDEN_DPU_LM_BLEND0_CONST_ALPHA, ELDEN_DPU_LM_ALPHA_FG_255);
    dpu_wr32(d, win, ELDEN_DPU_LM_STAGE0_SRC,         src_slot);
}

static void program_pp_passthrough(const EldenDpDpuState *d, enum EldenDpDpuWin win)
{
    dpu_wr32(d, win, ELDEN_DPU_PP_TEAR_CHECK_EN, 0u);
    dpu_wr32(d, win, ELDEN_DPU_PP_DSC_MODE,      0u);
    dpu_wr32(d, win, ELDEN_DPU_PP_DITHER_EN,     0u);
}

static void program_intf0_dp_timing(const EldenDpDpuState *d, const EldenDpVideoMode *m, bool widebus)
{
    uint32_t h_active = m->h_active;
    uint32_t h_bp     = m->h_back_porch;
    uint32_t h_fp     = m->h_front_porch;
    uint32_t h_sw     = m->h_sync_width;
    if (widebus) {
        /* Linux dpu_hw_intf.c:173-182: DP widebus (2PPC) halves horizontal timing parameters. */
        h_active >>= 1;
        h_bp     >>= 1;
        h_fp     >>= 1;
        h_sw     >>= 1;
        if (h_sw == 0u) h_sw = 1u;
    }

    const uint32_t hsync_period  = h_bp + h_fp + h_sw + h_active;
    const uint32_t vsync_period  = (uint32_t)m->v_back_porch + (uint32_t)m->v_front_porch +
                                   (uint32_t)m->v_sync_width + (uint32_t)m->v_active;
    const uint32_t disp_v_start  = ((uint32_t)m->v_sync_width + (uint32_t)m->v_back_porch) * hsync_period;
    const uint32_t disp_v_end    = (vsync_period - (uint32_t)m->v_front_porch) * hsync_period - 1u;
    const uint32_t active_h_start = h_sw + h_bp;
    const uint32_t active_h_end   = active_h_start + h_active - 1u;

    const uint32_t hsync_ctl = (hsync_period << 16) | (h_sw & 0xffffu);
    const uint32_t disp_hctl = (active_h_end << 16) | (active_h_start & 0xffffu);
    const uint32_t pol_ctl   = ((m->h_sync_pos ? 0u : 1u) << 0) | ((m->v_sync_pos ? 0u : 1u) << 1);
    const uint32_t cfg2      = ELDEN_DPU_INTF_CFG2_DATA_HCTL |
                               (widebus ? ELDEN_DPU_INTF_CFG2_WIDEN : 0u);

    /* Ensure timing engine stopped before reprogramming timing registers. */
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_TIMING_EN,       0u);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_CONFIG,          0u);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_HSYNC_CTL,       hsync_ctl);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_VSYNC_PERIOD_F0, vsync_period * hsync_period);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_VSYNC_WIDTH_F0,  (uint32_t)m->v_sync_width * hsync_period);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_DISP_V_START_F0, disp_v_start);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_DISP_V_END_F0,   disp_v_end);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_DISP_HCTL,       disp_hctl);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_POLARITY_CTL,    pol_ctl);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_UNDERFLOW_COLOR, 0x00000000u);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_HSYNC_SKEW,      0u);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_CONFIG2,         cfg2);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_DISP_DATA_HCTL,  disp_hctl);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_MUX,             ELDEN_DPU_INTF_MUX_PP2);
    dpu_wr32(d, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_FRAME_LINE_EN,   3u);
}

int elden_dp_dpu_init(EldenDpDpuState *dpu, const EldenDpDpuOps *ops)
{
    if (!dpu || !ops || !ops->read32 || !ops->write32) {
        return ELDEN_DPU_ERR_INVAL;
    }
    memset(dpu, 0, sizeof(*dpu));
    dpu->ops = *ops;
    return ELDEN_DPU_OK;
}

int elden_dp_dpu_configure(EldenDpDpuState *dpu,
                           const EldenDpVideoMode *mode,
                           uint32_t fb_iova,
                           uint32_t stride,
                           bool widebus)
{
    if (!dpu || !mode || fb_iova == 0u ||
        mode->h_active == 0u || mode->v_active == 0u ||
        mode->h_active > ELDEN_DPU_MAX_DUAL_LM_WIDTH ||
        mode->v_active > ELDEN_DPU_MAX_HEIGHT ||
        stride < (uint32_t)mode->h_active * 4u || (stride & 3u) != 0u) {
        return ELDEN_DPU_ERR_INVAL;
    }
    const bool dual_lm = (mode->h_active > ELDEN_DPU_MAX_SINGLE_LM_WIDTH);
    if (dual_lm && (mode->h_active & 1u) != 0u) {
        return ELDEN_DPU_ERR_UNSUPP;
    }
    if (widebus && (mode->h_active & 1u) != 0u) {
        return ELDEN_DPU_ERR_UNSUPP;
    }

    /* 1. Route DP0 PHY to INTF_0 in MDP TOP (preserve bits [31:3]). */
    const uint32_t dp_sel = dpu_rd32(dpu, EldenDpDpuWinMdpTop, ELDEN_DPU_TOP_DP_PHY_INTF_SEL);
    if (dp_sel == UINT32_MAX) return ELDEN_DPU_ERR_IO;
    dpu_wr32(dpu, EldenDpDpuWinMdpTop, ELDEN_DPU_TOP_DP_PHY_INTF_SEL,
             (dp_sel & ~ELDEN_DPU_DP_PHY_SEL_INTF0_MASK) | 1u);

    /* 2. Program VIG2 (+ VIG3 if dual-LM), LM2 (+ LM3), PP2 (+ PP3), and MERGE_3D_1. */
    const uint32_t pipe_w = dual_lm ? ((uint32_t)mode->h_active / 2u) : (uint32_t)mode->h_active;
    program_vig_pipe(dpu, EldenDpDpuWinVig2, 0u, pipe_w, mode->v_active, fb_iova, stride);
    program_lm(dpu, EldenDpDpuWinLm2, pipe_w, mode->v_active, false, ELDEN_DPU_LM_SRC_VIG2);
    program_pp_passthrough(dpu, EldenDpDpuWinPp2);

    if (dual_lm) {
        program_vig_pipe(dpu, EldenDpDpuWinVig3, pipe_w, pipe_w, mode->v_active, fb_iova, stride);
        program_lm(dpu, EldenDpDpuWinLm3, pipe_w, mode->v_active, true, ELDEN_DPU_LM_SRC_VIG3);
        program_pp_passthrough(dpu, EldenDpDpuWinPp3);
        dpu_wr32(dpu, EldenDpDpuWinMerge3d1, ELDEN_DPU_MERGE3D_MUX,  0u);
        dpu_wr32(dpu, EldenDpDpuWinMerge3d1, ELDEN_DPU_MERGE3D_MODE, ELDEN_DPU_MERGE3D_MODE_H_ROW);
    } else {
        dpu_wr32(dpu, EldenDpDpuWinMerge3d1, ELDEN_DPU_MERGE3D_MODE, ELDEN_DPU_MERGE3D_MODE_OFF);
    }

    /* 3. Program INTF_0 DP video-mode timing registers (timing engine still disabled). */
    program_intf0_dp_timing(dpu, mode, widebus);

    /* 4. Configure CTL1 topology (strictly disjoint from panel CTL0). */
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_TOP, ELDEN_DPU_CTL_TOP_GROUP_NONE);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_LM2,
             ELDEN_DPU_CTL_BORDER_OUT | ELDEN_DPU_CTL_STAGE0_VIG2);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_EXT_LM2,  0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_EXT2_LM2, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_EXT3_LM2, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_EXT4_LM2, 0u);

    if (dual_lm) {
        dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_LM3,
                 ELDEN_DPU_CTL_BORDER_OUT | ELDEN_DPU_CTL_STAGE0_VIG3);
    } else {
        dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_LM3, 0u);
    }
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_EXT_LM3,  0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_EXT2_LM3, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_EXT3_LM3, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_EXT4_LM3, 0u);

    const uint32_t pipe_mask  = dual_lm ? (ELDEN_DPU_PIPE_VIG2_BIT | ELDEN_DPU_PIPE_VIG3_BIT)
                                        : ELDEN_DPU_PIPE_VIG2_BIT;
    const uint32_t layer_mask = dual_lm ? (ELDEN_DPU_LAYER_LM2_BIT | ELDEN_DPU_LAYER_LM3_BIT)
                                        : ELDEN_DPU_LAYER_LM2_BIT;
    uint32_t flush_mask = ELDEN_DPU_FLUSH_VIG2 | ELDEN_DPU_FLUSH_LM2 |
                          ELDEN_DPU_FLUSH_CTL | ELDEN_DPU_FLUSH_INTF;
    if (dual_lm) {
        flush_mask |= ELDEN_DPU_FLUSH_VIG3 | ELDEN_DPU_FLUSH_LM3 | ELDEN_DPU_FLUSH_MERGE_3D;
    }

    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_MERGE_3D_ACTIVE,   dual_lm ? ELDEN_DPU_MERGE3D_1_BIT : 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_INTF_ACTIVE,       ELDEN_DPU_INTF_0_BIT);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_INTF_MASTER,       ELDEN_DPU_INTF_0_BIT);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_FETCH_PIPE_ACTIVE, pipe_mask);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_PIPE_ACTIVE,       pipe_mask);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_ACTIVE,      layer_mask);

    /* 5. Commit sub-block flushes, trigger CTL1 flush & start, then enable INTF_0 timing engine. */
    if (dual_lm) {
        dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_MERGE_3D_FLUSH, ELDEN_DPU_MERGE3D_1_BIT);
    }
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_INTF_FLUSH, ELDEN_DPU_INTF_0_BIT);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_FLUSH,      flush_mask);
    dpu_mb(dpu);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_START,      1u);
    dpu_mb(dpu);
    dpu_wr32(dpu, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_TIMING_EN, 1u);
    dpu_mb(dpu);

    dpu->active       = true;
    dpu->dual_lm      = dual_lm;
    dpu->widebus      = widebus;
    dpu->width        = mode->h_active;
    dpu->height       = mode->v_active;
    dpu->refresh_hz   = mode->refresh_hz;
    dpu->stride       = stride;
    dpu->current_iova = fb_iova;
    return ELDEN_DPU_OK;
}

int elden_dp_dpu_flip(EldenDpDpuState *dpu, uint32_t fb_iova, uint32_t stride, bool wait_latch)
{
    if (!dpu || !dpu->active || fb_iova == 0u ||
        stride < (uint32_t)dpu->width * 4u || (stride & 3u) != 0u) {
        return ELDEN_DPU_ERR_INVAL;
    }

    const uint32_t pending = dpu_rd32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_FLUSH);
    if (pending == UINT32_MAX) return ELDEN_DPU_ERR_IO;
    if (pending != 0u) return ELDEN_DPU_ERR_BUSY;

    dpu_wr32(dpu, EldenDpDpuWinVig2, ELDEN_DPU_SSPP_SRC0_ADDR,    fb_iova);
    dpu_wr32(dpu, EldenDpDpuWinVig2, ELDEN_DPU_SSPP_SRC_YSTRIDE0, stride & 0xffffu);
    uint32_t flush_mask = ELDEN_DPU_FLUSH_VIG2;

    if (dpu->dual_lm) {
        dpu_wr32(dpu, EldenDpDpuWinVig3, ELDEN_DPU_SSPP_SRC0_ADDR,    fb_iova);
        dpu_wr32(dpu, EldenDpDpuWinVig3, ELDEN_DPU_SSPP_SRC_YSTRIDE0, stride & 0xffffu);
        flush_mask |= ELDEN_DPU_FLUSH_VIG3;
    }
    dpu_mb(dpu);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_FLUSH, flush_mask);
    dpu_mb(dpu);

    if (wait_latch) {
        bool latched = false;
        for (unsigned i = 0; i < DPU_FLUSH_POLL_ITERS; ++i) {
            if ((dpu_rd32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_FLUSH) & flush_mask) == 0u) {
                latched = true;
                break;
            }
            dpu_delay(dpu, 50u);
        }
        if (!latched) return ELDEN_DPU_ERR_TIMEOUT;
    }

    dpu->current_iova = fb_iova;
    dpu->stride       = stride;
    ++dpu->flips;
    return ELDEN_DPU_OK;
}

int elden_dp_dpu_vsync_irq_enable(EldenDpDpuState *dpu, bool enable)
{
    if (!dpu) return ELDEN_DPU_ERR_INVAL;
    const uint32_t cur = dpu_rd32(dpu, EldenDpDpuWinMdpTop, ELDEN_DPU_TOP_INTR_EN);
    if (cur == UINT32_MAX) return ELDEN_DPU_ERR_IO;

    /* Clear any stale INTF_0 status bits before enabling (NEVER touch panel bits 26..29!). */
    if (enable) {
        dpu_wr32(dpu, EldenDpDpuWinMdpTop, ELDEN_DPU_TOP_INTR_CLEAR, ELDEN_DPU_IRQ_INTF0_MASK);
        dpu_mb(dpu);
    }

    const uint32_t next = enable ? (cur | ELDEN_DPU_IRQ_INTF0_MASK)
                                 : (cur & ~ELDEN_DPU_IRQ_INTF0_MASK);
    dpu_wr32(dpu, EldenDpDpuWinMdpTop, ELDEN_DPU_TOP_INTR_EN, next);
    dpu_mb(dpu);
    dpu->vsync_irq_enabled = enable;
    return ELDEN_DPU_OK;
}

int elden_dp_dpu_vsync_irq_handle(EldenDpDpuState *dpu, bool *out_vsync, bool *out_underrun)
{
    if (!dpu) return ELDEN_DPU_ERR_INVAL;
    if (out_vsync)    *out_vsync = false;
    if (out_underrun) *out_underrun = false;

    const uint32_t st = dpu_rd32(dpu, EldenDpDpuWinMdpTop, ELDEN_DPU_TOP_INTR_STATUS);
    if (st == UINT32_MAX) return ELDEN_DPU_ERR_IO;

    const uint32_t mine = st & ELDEN_DPU_IRQ_INTF0_MASK;
    if (mine == 0u) return ELDEN_DPU_OK;

    /* ACK strictly ONLY INTF_0 bits 24/25 so internal panel bits 26..29 stay intact! */
    dpu_wr32(dpu, EldenDpDpuWinMdpTop, ELDEN_DPU_TOP_INTR_CLEAR, mine);
    dpu_mb(dpu);

    if (mine & ELDEN_DPU_IRQ_INTF0_VSYNC) {
        ++dpu->vsync_count;
        if (out_vsync) *out_vsync = true;
    }
    if (mine & ELDEN_DPU_IRQ_INTF0_UNDERRUN) {
        ++dpu->underrun_count;
        if (out_underrun) *out_underrun = true;
    }
    return ELDEN_DPU_OK;
}

int elden_dp_dpu_read_counters(const EldenDpDpuState *dpu, uint32_t *out_frame, uint32_t *out_line)
{
    if (!dpu) return ELDEN_DPU_ERR_INVAL;
    const uint32_t f = dpu_rd32(dpu, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_FRAME_COUNT);
    const uint32_t l = dpu_rd32(dpu, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_LINE_COUNT);
    if (f == UINT32_MAX || l == UINT32_MAX) return ELDEN_DPU_ERR_IO;
    if (out_frame) *out_frame = f;
    if (out_line)  *out_line  = l & 0xffffu;
    return ELDEN_DPU_OK;
}

int elden_dp_dpu_teardown(EldenDpDpuState *dpu)
{
    if (!dpu) return ELDEN_DPU_ERR_INVAL;

    if (dpu->vsync_irq_enabled) {
        (void)elden_dp_dpu_vsync_irq_enable(dpu, false);
    }

    /* Stop INTF_0 timing engine, clear CTL1 blendstages/active masks, flush & reset CTL1. */
    dpu_wr32(dpu, EldenDpDpuWinIntf0, ELDEN_DPU_INTF_TIMING_EN, 0u);
    dpu_wr32(dpu, EldenDpDpuWinMerge3d1, ELDEN_DPU_MERGE3D_MODE, ELDEN_DPU_MERGE3D_MODE_OFF);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_LM2, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_LM3, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_FETCH_PIPE_ACTIVE, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_PIPE_ACTIVE, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_LAYER_ACTIVE, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_MERGE_3D_ACTIVE, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_INTF_ACTIVE, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_INTF_MASTER, 0u);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_INTF_FLUSH, ELDEN_DPU_INTF_0_BIT);
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_FLUSH,
             ELDEN_DPU_FLUSH_CTL | ELDEN_DPU_FLUSH_INTF | ELDEN_DPU_FLUSH_LM2 |
             (dpu->dual_lm ? (ELDEN_DPU_FLUSH_LM3 | ELDEN_DPU_FLUSH_MERGE_3D) : 0u));
    dpu_mb(dpu);

    /* Issue CTL1 SW reset and wait cleanly (bounded). */
    dpu_wr32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_SW_RESET, 1u);
    dpu_mb(dpu);
    bool reset_ok = false;
    for (unsigned i = 0; i < DPU_RESET_POLL_ITERS; ++i) {
        if ((dpu_rd32(dpu, EldenDpDpuWinCtl1, ELDEN_DPU_CTL_SW_RESET) & 1u) == 0u) {
            reset_ok = true;
            break;
        }
        dpu_delay(dpu, 20u);
    }

    dpu->active       = false;
    dpu->dual_lm      = false;
    dpu->current_iova = 0u;
    return reset_ok ? ELDEN_DPU_OK : ELDEN_DPU_ERR_TIMEOUT;
}

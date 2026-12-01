/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11 SM8750 CAMSS CSID-980 + VFE-gen4 (IFE RDI) ping-pong DMA engine
 * and pure integer MIPI RAW10 -> 2x2 bilinear Bayer -> BT.601/BT.709 NV12 pipeline.
 *
 * Zero FP/SIMD instructions, zero dynamic memory allocations, zero __DATA_rw globals. */

#include "EldenCamIfeRdi.h"

/* ==================== Pure Geometry Helpers ==================== */

uint32_t elden_cam_raw10_stride(uint32_t width)
{
    if (width == 0u || width > 0x0ffffff0u) return 0u;
    const uint32_t packed = (width * 10u + 7u) / 8u;
    return (packed + (ELDEN_CAM_RAW10_STRIDE_ALIGN - 1u)) & ~(ELDEN_CAM_RAW10_STRIDE_ALIGN - 1u);
}

uint32_t elden_cam_raw10_frame_bytes(uint32_t width, uint32_t height)
{
    const uint32_t stride = elden_cam_raw10_stride(width);
    if (stride == 0u || height == 0u) return 0u;
    const uint64_t total = (uint64_t)stride * (uint64_t)height;
    if (total > UINT32_MAX) return 0u;
    return (uint32_t)total;
}

/* ==================== CSID-980 & VFE-gen4 Register Helpers ==================== */

static inline uint32_t csid_rd(const EldenCamIfeRdi *ife, uint32_t off)
{
    return ife->io.csid_read32(ife->io.ctx, off);
}

static inline void csid_wr(const EldenCamIfeRdi *ife, uint32_t off, uint32_t val)
{
    ife->io.csid_write32(ife->io.ctx, off, val);
}

static inline uint32_t vfe_rd(const EldenCamIfeRdi *ife, uint32_t off)
{
    return ife->io.vfe_read32(ife->io.ctx, off);
}

static inline void vfe_wr(const EldenCamIfeRdi *ife, uint32_t off, uint32_t val)
{
    ife->io.vfe_write32(ife->io.ctx, off, val);
}

static uint64_t csid_read_ts64(const EldenCamIfeRdi *ife, uint32_t off)
{
    uint32_t hi = 0u, lo = 0u, hi2 = 0u;
    for (unsigned tries = 0u; tries < 8u; ++tries) {
        hi = csid_rd(ife, off + 4u);
        lo = csid_rd(ife, off);
        hi2 = csid_rd(ife, off + 4u);
        if (hi == hi2) break;
    }
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static void csid_trigger_aup(EldenCamIfeRdi *ife, uint8_t rdi)
{
    if (ife->is_lite) {
        ife->lite_reg_update |= CSID980_LITE_AUP_RDI(rdi);
        csid_wr(ife, CSID980_LITE_RUP_AUP_CMD, ife->lite_reg_update);
        ife->lite_reg_update &= ~CSID980_LITE_AUP_RDI(rdi);
    } else {
        ife->aup_mask |= CSID980_FULL_RUP_AUP_RDI(rdi);
        csid_wr(ife, CSID980_FULL_AUP_CMD, ife->aup_mask);
        csid_wr(ife, CSID980_FULL_RUP_AUP_CMD, CSID980_FULL_RUP_SET);
        ife->aup_mask &= ~CSID980_FULL_RUP_AUP_RDI(rdi);
    }
}

static void csid_trigger_rup(EldenCamIfeRdi *ife, uint8_t rdi)
{
    if (ife->is_lite) {
        ife->lite_reg_update |= CSID980_LITE_RUP_RDI(rdi);
        csid_wr(ife, CSID980_LITE_RUP_AUP_CMD, ife->lite_reg_update);
        ife->lite_reg_update &= ~CSID980_LITE_RUP_RDI(rdi);
    } else {
        ife->rup_mask |= CSID980_FULL_RUP_AUP_RDI(rdi);
        csid_wr(ife, CSID980_FULL_RUP_CMD, ife->rup_mask);
        csid_wr(ife, CSID980_FULL_RUP_AUP_CMD, CSID980_FULL_RUP_SET);
        ife->rup_mask &= ~CSID980_FULL_RUP_AUP_RDI(rdi);
    }
}

static void csid_clear_rup_aup_state(EldenCamIfeRdi *ife, uint8_t rdi)
{
    if (ife->is_lite) {
        ife->lite_reg_update &= ~(CSID980_LITE_RUP_RDI(rdi) | CSID980_LITE_AUP_RDI(rdi));
    } else {
        ife->rup_mask &= ~CSID980_FULL_RUP_AUP_RDI(rdi);
        ife->aup_mask &= ~CSID980_FULL_RUP_AUP_RDI(rdi);
    }
}

static void vfe_wm_program_addr(const EldenCamIfeRdi *ife, uint8_t rdi, uint64_t iova)
{
    const uint32_t wm = VFEG4_RDI_WM(ife->is_lite, rdi);
    vfe_wr(ife, VFEG4_WM_IMAGE_ADDR(ife->is_lite, wm), (uint32_t)(iova >> 8));
}

static void vfe_wm_configure_and_enable(const EldenCamIfeRdi *ife, uint8_t rdi)
{
    const bool lite = ife->is_lite;
    const uint32_t wm = VFEG4_RDI_WM(lite, rdi);

    vfe_wr(ife, VFEG4_BUS_WM_CGC_OVERRIDE(lite), VFEG4_BUS_WM_CGC_OVERRIDE_ALL);
    vfe_wr(ife, VFEG4_BUS_WM_TEST_BUS_CTRL(lite), 0u);
    vfe_wr(ife, VFEG4_WM_FRAME_INCR(lite, wm), ife->frame_bytes >> 8);
    vfe_wr(ife, VFEG4_WM_IMAGE_CFG_0(lite, wm), 0xffffu);
    vfe_wr(ife, VFEG4_WM_IMAGE_CFG_2(lite, wm), 0xffffu);
    vfe_wr(ife, VFEG4_WM_PACKER_CFG(lite, wm), 0u);

    if (!lite) {
        vfe_wr(ife, VFEG4_WM_FRAMEDROP_PERIOD(lite, wm), 0u);
        vfe_wr(ife, VFEG4_WM_FRAMEDROP_PATTERN(lite, wm), 1u);
    }

    vfe_wr(ife, VFEG4_WM_IRQ_SUB_PERIOD(lite, wm), 0u);
    vfe_wr(ife, VFEG4_WM_IRQ_SUB_PATTERN(lite, wm), 1u);
    vfe_wr(ife, VFEG4_WM_MMU_PREFETCH_CFG(lite, wm), 1u);
    vfe_wr(ife, VFEG4_WM_MMU_PREFETCH_MAX(lite, wm), 0xffffffffu);
    vfe_wr(ife, VFEG4_WM_CFG(lite, wm), VFEG4_WM_CFG_EN | VFEG4_WM_CFG_MODE);
}

static void vfe_wm_stop(const EldenCamIfeRdi *ife, uint8_t rdi)
{
    const bool lite = ife->is_lite;
    const uint32_t wm = VFEG4_RDI_WM(lite, rdi);
    vfe_wr(ife, VFEG4_WM_CFG(lite, wm), 0u);
}

static void csid_program_rx_and_rdi(EldenCamIfeRdi *ife, const EldenCamIfeStreamCfg *cfg, bool enable)
{
    const bool lite = ife->is_lite;
    const uint8_t rdi = cfg->rdi_index;

    /* 1. CSI2 RX lane count, lane mux, and CSIPHY port selection. */
    uint32_t rx0 = ((uint32_t)(cfg->num_data_lanes - 1u) & 0x3u);
    rx0 |= ((uint32_t)cfg->lane_assign << CSID980_RX_CFG0_DL0_SEL_SHIFT);
    rx0 |= (((uint32_t)cfg->csiphy_id + CSID980_RX_CFG0_PHY_SEL_BASE) << CSID980_RX_CFG0_PHY_NUM_SHIFT);
    csid_wr(ife, CSID980_CSI2_RX_CFG0(lite), rx0);

    uint32_t rx1 = CSID980_RX_CFG1_ECC_CORR_EN;
    if (cfg->virtual_channel > 3u) rx1 |= CSID980_RX_CFG1_VC_MODE;
    csid_wr(ife, CSID980_CSI2_RX_CFG1(lite), rx1);

    /* 2. Per-RDI IRQ mask (SOF, EOF, RUP_DONE, overflow errors) & top IRQ routing. */
    const uint32_t rdi_irq_bits = CSID980_RDI_IRQ_CAMIF_SOF |
                                  CSID980_RDI_IRQ_CAMIF_EOF |
                                  CSID980_RDI_IRQ_RUP_DONE |
                                  CSID980_RDI_IRQ_ERR_MASK;
    csid_wr(ife, CSID980_RDIN_IRQ_CLEAR(lite, rdi), rdi_irq_bits);
    csid_wr(ife, CSID980_RDIN_IRQ_MASK(lite, rdi), enable ? rdi_irq_bits : 0u);

    uint32_t top_mask = csid_rd(ife, CSID980_TOP_IRQ_MASK(lite));
    const uint32_t top_bits = CSID980_TOP_IRQ_RDI(lite, rdi) | CSID980_TOP_IRQ_BUF_DONE(lite);
    top_mask = enable ? (top_mask | top_bits) : (top_mask & ~top_bits);
    csid_wr(ife, CSID980_TOP_IRQ_MASK(lite), top_mask);

    const uint32_t bd_bit = CSID980_BUF_DONE_RDI_BIT(lite, rdi);
    csid_wr(ife, CSID980_BUF_DONE_IRQ_CLEAR(lite), bd_bit);
    csid_wr(ife, CSID980_BUF_DONE_IRQ_MASK(lite), enable ? bd_bit : 0u);
    csid_wr(ife, CSID980_CSI2_RX_IRQ_CLEAR(lite), 0xffffffffu);
    csid_wr(ife, CSID980_CSI2_RX_IRQ_MASK(lite), enable ? 0xffffffffu : 0u);
    csid_wr(ife, CSID980_IRQ_CMD, CSID980_IRQ_CMD_CLEAR);

    /* 3. RDI packet filter (CSI2_DT_RAW10 = 0x2b, VC, PAYLOAD_ONLY) + optional H/V crop. */
    const uint32_t dt_id = (uint32_t)(rdi & 0x03u);
    uint32_t cfg0 = CSID980_RDI_CFG0_RETIME_BS |
                    CSID980_RDI_CFG0_TIMESTAMP_EN |
                    CSID980_RDI_CFG0_TIMESTAMP_STB_SEL |
                    (CSID980_DECODE_PAYLOAD_ONLY << CSID980_RDI_CFG0_DECODE_SHIFT) |
                    ((uint32_t)(cfg->csi2_dt & 0x3fu) << CSID980_RDI_CFG0_DT_SHIFT) |
                    ((uint32_t)(cfg->virtual_channel & 0x1fu) << CSID980_RDI_CFG0_VC_SHIFT) |
                    (dt_id << CSID980_RDI_CFG0_DT_ID_SHIFT);
    csid_wr(ife, CSID980_RDI_CFG0(lite, rdi), cfg0);

    uint32_t cfg1 = CSID980_RDI_CFG1_PACKING_MIPI;
    if (cfg->crop_enable && cfg->width > 0u && cfg->height > 0u) {
        const uint32_t end_x = (uint32_t)cfg->crop_start_x + cfg->width - 1u;
        const uint32_t end_y = (uint32_t)cfg->crop_start_y + cfg->height - 1u;
        csid_wr(ife, CSID980_RDI_CROP_H(lite, rdi),
                ((end_x & 0xffffu) << 16) | ((uint32_t)cfg->crop_start_x & 0xffffu));
        csid_wr(ife, CSID980_RDI_CROP_V(lite, rdi),
                ((end_y & 0xffffu) << 16) | ((uint32_t)cfg->crop_start_y & 0xffffu));
        cfg1 |= CSID980_RDI_CFG1_H_CROP_EN | CSID980_RDI_CFG1_V_CROP_EN;
    }
    csid_wr(ife, CSID980_RDI_CFG1(lite, rdi), cfg1);
    csid_wr(ife, CSID980_RDI_IRQ_PATTERN(lite, rdi), 1u);
    csid_wr(ife, CSID980_RDI_IRQ_PERIOD(lite, rdi), 0u);

    if (!lite) {
        csid_wr(ife, CSID980_RDI_PIX_STORE_CFG0(rdi),
                (4u << CSID980_RDI_PIX_STORE_MIN_HBI_SHIFT) | CSID980_RDI_PIX_STORE_EN);
    }

    csid_wr(ife, CSID980_RDI_CTRL(lite, rdi), 0u);
    if (enable) {
        cfg0 |= CSID980_RDI_CFG0_EN;
        csid_wr(ife, CSID980_RDI_CFG0(lite, rdi), cfg0);
    }
}

static bool pending_pop(EldenCamIfeRdi *ife, EldenCamDmaBuf *out)
{
    if (ife->pending_count == 0u) return false;
    *out = ife->pending[ife->pending_head];
    ife->pending_head = (uint8_t)((ife->pending_head + 1u) % ELDEN_CAM_DMA_QUEUE_CAP);
    ife->pending_count--;
    return true;
}

static void ready_push(EldenCamIfeRdi *ife, const EldenCamFrameDone *done)
{
    if (ife->ready_count >= ELDEN_CAM_DMA_QUEUE_CAP) {
        /* Drop oldest ready entry to avoid stalling ISR. */
        ife->ready_head = (uint8_t)((ife->ready_head + 1u) % ELDEN_CAM_DMA_QUEUE_CAP);
        ife->ready_count--;
    }
    ife->ready[ife->ready_tail] = *done;
    ife->ready_tail = (uint8_t)((ife->ready_tail + 1u) % ELDEN_CAM_DMA_QUEUE_CAP);
    ife->ready_count++;
}

static void complete_active_frame(EldenCamIfeRdi *ife, uint64_t sof_ts, uint64_t eof_ts,
                                  bool force_error)
{
    if (ife->active_count == 0u) {
        ife->underruns++;
        return;
    }

    /* Pull next queued buffer BEFORE delivering active[0] to ready[].
     * CRITICAL HARDWARE SAFETY (SM8750 VFE-gen4 WM_CFG_MODE + VFEG4_WM_FRAME_INCR):
     * Never leave Write Master without a fresh IMAGE_ADDR + AUP on a frame boundary,
     * otherwise VFE-gen4 auto-advances DMA by +WM_FRAME_INCR past the end of the buffer.
     * On underrun (pending empty), recycle active[0] cleanly into the hardware shadow slot
     * and trigger AUP instead of releasing active[0] to CPU (zero overrun, zero CPU/DMA race). */
    EldenCamDmaBuf next_buf;
    if (!pending_pop(ife, &next_buf)) {
        ife->underruns++;
        const EldenCamDmaBuf recycle = ife->active[0];
        if (ife->active_count == 2u) {
            ife->active[0] = ife->active[1];
            ife->active[1] = recycle;
        }
        vfe_wm_program_addr(ife, ife->cfg.rdi_index, recycle.iova);
        csid_trigger_aup(ife, ife->cfg.rdi_index);
        return;
    }

    EldenCamFrameDone done;
    done.buf = ife->active[0];
    done.sequence = (ife->sequence > 0u) ? (ife->sequence - 1u) : 0u;
    done.sof_ts = sof_ts;
    done.eof_ts = eof_ts;
    done.error = force_error || !ife->frame_started;

    if (done.error) ife->frames_error++;
    else ife->frames_done++;
    ready_push(ife, &done);

    /* Shift shadow slot active[1] -> active[0], load next_buf into shadow slot & arm AUP. */
    if (ife->active_count == 2u) {
        ife->active[0] = ife->active[1];
        ife->active[1] = next_buf;
    } else {
        ife->active[0] = next_buf;
        ife->active_count = 1u;
    }
    vfe_wm_program_addr(ife, ife->cfg.rdi_index, next_buf.iova);
    csid_trigger_aup(ife, ife->cfg.rdi_index);
}

/* ==================== Public CSID/IFE RDI API ==================== */

int elden_cam_ife_reset_csid(EldenCamIfeRdi *ife)
{
    if (!ife || !ife->io.csid_read32 || !ife->io.csid_write32 || !ife->io.delay_us) {
        return -22;
    }

    const bool lite = ife->is_lite;
    const uint32_t top_init = CSID980_TOP_IRQ_RST_DONE | CSID980_TOP_IRQ_BUF_DONE(lite);
    csid_wr(ife, CSID980_TOP_IRQ_CLEAR(lite), top_init);
    csid_wr(ife, CSID980_TOP_IRQ_MASK(lite), top_init);
    csid_wr(ife, CSID980_BUF_DONE_IRQ_CLEAR(lite), 0xffffffffu);
    csid_wr(ife, CSID980_BUF_DONE_IRQ_MASK(lite), 0u);
    csid_wr(ife, CSID980_IRQ_CMD, CSID980_IRQ_CMD_CLEAR);

    csid_wr(ife, CSID980_RST_CFG, CSID980_RST_CFG_LOCATION | CSID980_RST_CFG_MODE);
    csid_wr(ife, CSID980_RST_CMD, CSID980_RST_CMD_HW_RST | CSID980_RST_CMD_IRQ_RST);

    for (unsigned n = 0u; n < 500u; ++n) {
        const uint32_t st = csid_rd(ife, CSID980_TOP_IRQ_STATUS(lite));
        if (st != UINT32_MAX && (st & CSID980_TOP_IRQ_RST_DONE)) {
            csid_wr(ife, CSID980_TOP_IRQ_CLEAR(lite), CSID980_TOP_IRQ_RST_DONE);
            csid_wr(ife, CSID980_IRQ_CMD, CSID980_IRQ_CMD_CLEAR);
            ife->rup_mask = 0u;
            ife->aup_mask = 0u;
            ife->lite_reg_update = 0u;
            return 0;
        }
        ife->io.delay_us(ife->io.ctx, 100u);
    }

    return -110;
}

int elden_cam_ife_init(EldenCamIfeRdi *ife, bool is_lite, const EldenCamIfeIo *io)
{
    if (!ife || !io || !io->csid_read32 || !io->csid_write32 ||
        !io->vfe_read32 || !io->vfe_write32 || !io->delay_us) {
        return -22;
    }

    /* Zero-initialize struct cleanly without libc memset dependency. */
    uint8_t *raw = (uint8_t *)ife;
    for (size_t i = 0u; i < sizeof(*ife); ++i) raw[i] = 0u;

    ife->io = *io;
    ife->is_lite = is_lite;
    ife->csid_hw_version = csid_rd(ife, CSID980_HW_VERSION);
    if (ife->csid_hw_version == UINT32_MAX) return -5;

    int rc = elden_cam_ife_reset_csid(ife);
    if (rc != 0) return rc;

    ife->initialized = true;
    return 0;
}

int elden_cam_ife_queue_buf(EldenCamIfeRdi *ife, const EldenCamDmaBuf *buf)
{
    if (!ife || !buf || !ife->initialized) return -22;
    if (buf->iova == 0ULL || (buf->iova & (ELDEN_CAM_DMA_ALIGN_BYTES - 1u)) != 0ULL) {
        return -22;
    }
    if ((buf->iova >> 8) > 0xffffffffULL) return -22;
    if (buf->size == 0u) return -22;
    if (ife->streaming && buf->size < ife->frame_bytes) return -22;

    if (ife->streaming && ife->active_count < ELDEN_CAM_INIT_BUF_COUNT) {
        ife->active[ife->active_count] = *buf;
        ife->active_count++;
        vfe_wm_program_addr(ife, ife->cfg.rdi_index, buf->iova);
        csid_trigger_aup(ife, ife->cfg.rdi_index);
        return 0;
    }

    if (ife->pending_count >= ELDEN_CAM_DMA_QUEUE_CAP) return -16; /* EBUSY / ring full */
    ife->pending[ife->pending_tail] = *buf;
    ife->pending_tail = (uint8_t)((ife->pending_tail + 1u) % ELDEN_CAM_DMA_QUEUE_CAP);
    ife->pending_count++;
    return 0;
}

int elden_cam_ife_dequeue_frame(EldenCamIfeRdi *ife, EldenCamFrameDone *out)
{
    if (!ife || !out || !ife->initialized) return -22;
    if (ife->ready_count == 0u) return -11; /* EAGAIN */

    *out = ife->ready[ife->ready_head];
    ife->ready_head = (uint8_t)((ife->ready_head + 1u) % ELDEN_CAM_DMA_QUEUE_CAP);
    ife->ready_count--;
    return 0;
}

int elden_cam_ife_start(EldenCamIfeRdi *ife, const EldenCamIfeStreamCfg *cfg)
{
    if (!ife || !cfg || !ife->initialized || ife->streaming) return -22;

    const uint8_t max_rdi = ife->is_lite ? 4u : 5u;
    if (cfg->rdi_index >= max_rdi || cfg->csiphy_id >= 6u) return -22;
    if (cfg->num_data_lanes == 0u || cfg->num_data_lanes > 4u) return -22;
    if (cfg->virtual_channel > 31u) return -22;

    const uint32_t stride = elden_cam_raw10_stride(cfg->width);
    const uint32_t frame_bytes = elden_cam_raw10_frame_bytes(cfg->width, cfg->height);
    if (stride == 0u || frame_bytes == 0u ||
        (frame_bytes & (ELDEN_CAM_DMA_ALIGN_BYTES - 1u)) != 0u) {
        return -22;
    }
    if (ife->pending_count < ELDEN_CAM_INIT_BUF_COUNT) return -12; /* Need 2 ping-pong bufs */

    /* Validate all queued buffers are large enough for this frame geometry. */
    for (uint8_t i = 0u; i < ife->pending_count; ++i) {
        const uint8_t idx = (uint8_t)((ife->pending_head + i) % ELDEN_CAM_DMA_QUEUE_CAP);
        if (ife->pending[idx].size < frame_bytes) return -22;
    }

    ife->cfg = *cfg;
    ife->stride = stride;
    ife->frame_bytes = frame_bytes;
    ife->sequence = 0u;
    ife->frame_started = false;
    ife->active_count = 0u;

    /* 1. Enable VFE-gen4 Write Master & configure CSID-980 RX + RDI (still halted: RDI_CTRL=0). */
    vfe_wm_configure_and_enable(ife, cfg->rdi_index);
    csid_program_rx_and_rdi(ife, cfg, true);

    /* 2. Prime ping-pong WM slots (2 buffers): latch each buffer address with its own AUP+RUP
     *    so buf[1] never overwrites buf[0] in VFE_BUS_WM_IMAGE_ADDR before AUP consumes buf[0]. */
    for (uint8_t k = 0u; k < ELDEN_CAM_INIT_BUF_COUNT; ++k) {
        EldenCamDmaBuf b;
        (void)pending_pop(ife, &b);
        ife->active[k] = b;
        ife->active_count++;
        vfe_wm_program_addr(ife, cfg->rdi_index, b.iova);
        csid_trigger_aup(ife, cfg->rdi_index);
        csid_trigger_rup(ife, cfg->rdi_index);
    }

    /* 3. Start RDI stream. */
    csid_wr(ife, CSID980_RDI_CTRL(ife->is_lite, cfg->rdi_index), CSID980_RDI_CTRL_START_CMD);

    ife->streaming = true;
    return 0;
}

int elden_cam_ife_poll_irq(EldenCamIfeRdi *ife, EldenCamIfeIrqEvent *ev_out)
{
    if (!ife || !ife->initialized) return -22;

    const bool lite = ife->is_lite;
    const uint8_t rdi = ife->cfg.rdi_index;

    const uint32_t top_st = csid_rd(ife, CSID980_TOP_IRQ_STATUS(lite));
    const uint32_t rx_st  = csid_rd(ife, CSID980_CSI2_RX_IRQ_STATUS(lite));
    const uint32_t bd_st  = csid_rd(ife, CSID980_BUF_DONE_IRQ_STATUS(lite));
    const uint32_t rdi_st = csid_rd(ife, CSID980_RDIN_IRQ_STATUS(lite, rdi));
    if (top_st == UINT32_MAX || rx_st == UINT32_MAX || bd_st == UINT32_MAX || rdi_st == UINT32_MAX) {
        return -5;
    }

    if (top_st) csid_wr(ife, CSID980_TOP_IRQ_CLEAR(lite), top_st);
    if (rx_st)  csid_wr(ife, CSID980_CSI2_RX_IRQ_CLEAR(lite), rx_st);
    if (bd_st)  csid_wr(ife, CSID980_BUF_DONE_IRQ_CLEAR(lite), bd_st);
    if (rdi_st) csid_wr(ife, CSID980_RDIN_IRQ_CLEAR(lite, rdi), rdi_st);
    if (top_st || rx_st || bd_st || rdi_st) {
        csid_wr(ife, CSID980_IRQ_CMD, CSID980_IRQ_CMD_CLEAR);
    }

    ife->top_irq_seen |= top_st;
    ife->rx_irq_seen  |= rx_st;
    ife->bd_irq_seen  |= bd_st;
    ife->rdi_irq_seen |= rdi_st;

    EldenCamIfeIrqEvent ev;
    ev.sof = (rdi_st & CSID980_RDI_IRQ_CAMIF_SOF) != 0u;
    ev.eof = (rdi_st & CSID980_RDI_IRQ_CAMIF_EOF) != 0u;
    ev.rup_done = (rdi_st & CSID980_RDI_IRQ_RUP_DONE) != 0u;
    ev.buf_done = (bd_st & CSID980_BUF_DONE_RDI_BIT(lite, rdi)) != 0u;
    ev.overflow = (rdi_st & CSID980_RDI_IRQ_ERR_MASK) != 0u;
    ev.top_status = top_st;
    ev.rx_status = rx_st;
    ev.buf_done_status = bd_st;
    ev.rdi_status = rdi_st;
    ev.sof_ts = 0ULL;
    ev.eof_ts = 0ULL;

    if (!ife->streaming) {
        if (ev_out) *ev_out = ev;
        return 0;
    }

    if (ev.rup_done) {
        ife->rup_count++;
        csid_clear_rup_aup_state(ife, rdi);
    }

    if (ev.sof || ev.eof || ev.buf_done) {
        ev.sof_ts = csid_read_ts64(ife, CSID980_RDI_SOF_TS(lite, rdi));
        ev.eof_ts = csid_read_ts64(ife, CSID980_RDI_EOF_TS(lite, rdi));
    }
    if (ev.eof) ife->eof_count++;

    if (ev.overflow) {
        ife->overflows++;
        if (ev.buf_done) {
            complete_active_frame(ife, ev.sof_ts, ev.eof_ts, true);
        }
        if (ev_out) *ev_out = ev;
        return -5; /* Signal caller to invoke elden_cam_ife_recover_overflow() */
    }

    bool pending_done = ev.buf_done;
    if (ev.sof) {
        /* Exact camss-csid-980.c timestamp reconciliation: if EOF predates the new SOF,
         * finish the previous frame BEFORE advancing the frame sequence number. */
        if (pending_done && ev.eof_ts < ev.sof_ts) {
            complete_active_frame(ife, ev.sof_ts, ev.eof_ts, false);
            pending_done = false;
        }
        ife->sof_count++;
        ife->sequence++;
        ife->frame_started = true;
    }

    if (pending_done) {
        complete_active_frame(ife, ev.sof_ts, ev.eof_ts, false);
    }

    if (ev_out) *ev_out = ev;
    return 0;
}

int elden_cam_ife_recover_overflow(EldenCamIfeRdi *ife)
{
    if (!ife || !ife->initialized || !ife->streaming) return -22;

    const bool lite = ife->is_lite;
    const uint8_t rdi = ife->cfg.rdi_index;

    /* 1. Stop RDI & WM cleanly. */
    csid_wr(ife, CSID980_RDI_CTRL(lite, rdi), 0u);
    vfe_wm_stop(ife, rdi);
    csid_program_rx_and_rdi(ife, &ife->cfg, false);

    /* 2. Reset CSID-980 hardware state machine. */
    int rc = elden_cam_ife_reset_csid(ife);
    if (rc != 0) {
        ife->streaming = false;
        return rc;
    }

    /* 3. Ensure 2 ping-pong buffers are loaded (reuse active slots + refill from pending). */
    while (ife->active_count < ELDEN_CAM_INIT_BUF_COUNT) {
        EldenCamDmaBuf next_buf;
        if (!pending_pop(ife, &next_buf)) break;
        ife->active[ife->active_count] = next_buf;
        ife->active_count++;
    }
    if (ife->active_count == 0u) {
        ife->streaming = false;
        return -12;
    }

    /* 4. Re-enable WM, re-program CSID, latch active ping-pong buffers with AUP+RUP, & restart. */
    ife->frame_started = false;
    vfe_wm_configure_and_enable(ife, rdi);
    csid_program_rx_and_rdi(ife, &ife->cfg, true);
    for (uint8_t k = 0u; k < ife->active_count; ++k) {
        vfe_wm_program_addr(ife, rdi, ife->active[k].iova);
        csid_trigger_aup(ife, rdi);
        csid_trigger_rup(ife, rdi);
    }
    csid_wr(ife, CSID980_RDI_CTRL(lite, rdi), CSID980_RDI_CTRL_START_CMD);

    ife->recoveries++;
    return 0;
}

int elden_cam_ife_stop(EldenCamIfeRdi *ife)
{
    if (!ife || !ife->initialized) return -22;

    const bool lite = ife->is_lite;
    const uint8_t rdi = ife->cfg.rdi_index;

    csid_wr(ife, CSID980_RDI_CTRL(lite, rdi), 0u);
    uint32_t cfg0 = csid_rd(ife, CSID980_RDI_CFG0(lite, rdi));
    if (cfg0 != UINT32_MAX) {
        csid_wr(ife, CSID980_RDI_CFG0(lite, rdi), cfg0 & ~CSID980_RDI_CFG0_EN);
    }
    vfe_wm_stop(ife, rdi);
    if (ife->io.delay_us) ife->io.delay_us(ife->io.ctx, 2000u);

    csid_wr(ife, CSID980_RDIN_IRQ_MASK(lite, rdi), 0u);
    csid_wr(ife, CSID980_CSI2_RX_IRQ_MASK(lite), 0u);
    csid_wr(ife, CSID980_BUF_DONE_IRQ_MASK(lite), 0u);
    csid_wr(ife, CSID980_TOP_IRQ_MASK(lite), 0u);
    csid_wr(ife, CSID980_RDIN_IRQ_CLEAR(lite, rdi), 0xffffffffu);
    csid_wr(ife, CSID980_CSI2_RX_IRQ_CLEAR(lite), 0xffffffffu);
    csid_wr(ife, CSID980_BUF_DONE_IRQ_CLEAR(lite), 0xffffffffu);
    csid_wr(ife, CSID980_TOP_IRQ_CLEAR(lite), 0xffffffffu);
    csid_wr(ife, CSID980_IRQ_CMD, CSID980_IRQ_CMD_CLEAR);

    ife->streaming = false;
    ife->frame_started = false;
    ife->active_count = 0u;
    ife->pending_head = 0u;
    ife->pending_tail = 0u;
    ife->pending_count = 0u;
    return 0;
}

int elden_cam_ife_read_diag(const EldenCamIfeRdi *ife, EldenCamIfeDiag *out)
{
    if (!ife || !out || !ife->initialized) return -22;

    const bool lite = ife->is_lite;
    const uint8_t rdi = ife->cfg.rdi_index;
    const uint32_t wm = VFEG4_RDI_WM(lite, rdi);

    out->rx_cfg0        = csid_rd(ife, CSID980_CSI2_RX_CFG0(lite));
    out->rx_cfg1        = csid_rd(ife, CSID980_CSI2_RX_CFG1(lite));
    out->rdi_cfg0       = csid_rd(ife, CSID980_RDI_CFG0(lite, rdi));
    out->rdi_ctrl       = csid_rd(ife, CSID980_RDI_CTRL(lite, rdi));
    out->top_irq_status = csid_rd(ife, CSID980_TOP_IRQ_STATUS(lite));
    out->rx_irq_status  = csid_rd(ife, CSID980_CSI2_RX_IRQ_STATUS(lite));
    out->bd_irq_status  = csid_rd(ife, CSID980_BUF_DONE_IRQ_STATUS(lite));
    out->rdi_irq_status = csid_rd(ife, CSID980_RDIN_IRQ_STATUS(lite, rdi));
    out->wm_cfg         = vfe_rd(ife, VFEG4_WM_CFG(lite, wm));
    out->wm_addr        = vfe_rd(ife, VFEG4_WM_IMAGE_ADDR(lite, wm));
    out->wm_frame_incr  = vfe_rd(ife, VFEG4_WM_FRAME_INCR(lite, wm));
    out->top_irq_seen   = ife->top_irq_seen;
    out->rx_irq_seen    = ife->rx_irq_seen;
    out->bd_irq_seen    = ife->bd_irq_seen;
    out->rdi_irq_seen   = ife->rdi_irq_seen;
    out->rup_count      = ife->rup_count;
    return 0;
}

/* ==================== Pure Integer MIPI RAW10 Pack / Unpack ==================== */
#ifndef KERNEL

int elden_cam_raw10_pack_line(const uint16_t *in_px, uint8_t *out_mipi, uint32_t width)
{
    if (!in_px || !out_mipi || width == 0u || (width & 3u) != 0u) return -22;

    const uint32_t groups = width >> 2;
    for (uint32_t g = 0u; g < groups; ++g) {
        const uint16_t p0 = in_px[g * 4u + 0u] & 0x3ffu;
        const uint16_t p1 = in_px[g * 4u + 1u] & 0x3ffu;
        const uint16_t p2 = in_px[g * 4u + 2u] & 0x3ffu;
        const uint16_t p3 = in_px[g * 4u + 3u] & 0x3ffu;

        out_mipi[g * 5u + 0u] = (uint8_t)(p0 >> 2);
        out_mipi[g * 5u + 1u] = (uint8_t)(p1 >> 2);
        out_mipi[g * 5u + 2u] = (uint8_t)(p2 >> 2);
        out_mipi[g * 5u + 3u] = (uint8_t)(p3 >> 2);
        out_mipi[g * 5u + 4u] = (uint8_t)((p0 & 3u) |
                                          ((p1 & 3u) << 2) |
                                          ((p2 & 3u) << 4) |
                                          ((p3 & 3u) << 6));
    }
    return 0;
}

int elden_cam_raw10_unpack_line(const uint8_t *in_mipi, uint16_t *out_px, uint32_t width)
{
    if (!in_mipi || !out_px || width == 0u || (width & 3u) != 0u) return -22;

    const uint32_t groups = width >> 2;
    for (uint32_t g = 0u; g < groups; ++g) {
        const uint8_t b0 = in_mipi[g * 5u + 0u];
        const uint8_t b1 = in_mipi[g * 5u + 1u];
        const uint8_t b2 = in_mipi[g * 5u + 2u];
        const uint8_t b3 = in_mipi[g * 5u + 3u];
        const uint8_t lsbs = in_mipi[g * 5u + 4u];

        out_px[g * 4u + 0u] = (uint16_t)(((uint16_t)b0 << 2) | ((lsbs >> 0) & 3u));
        out_px[g * 4u + 1u] = (uint16_t)(((uint16_t)b1 << 2) | ((lsbs >> 2) & 3u));
        out_px[g * 4u + 2u] = (uint16_t)(((uint16_t)b2 << 2) | ((lsbs >> 4) & 3u));
        out_px[g * 4u + 3u] = (uint16_t)(((uint16_t)b3 << 2) | ((lsbs >> 6) & 3u));
    }
    return 0;
}

static inline uint16_t raw10_fetch_px(const uint8_t *row, uint32_t x)
{
    const uint32_t g = x >> 2;
    const uint32_t lane = x & 3u;
    const uint32_t off = g * 5u;
    return (uint16_t)(((uint16_t)row[off + lane] << 2) | ((row[off + 4u] >> (lane * 2u)) & 3u));
}

#endif /* !KERNEL */

int elden_cam_raw10_bayer_stats(const uint8_t *raw10, uint32_t width, uint32_t height,
                                uint32_t raw_stride, EldenCamBayerStats *out)
{
    if (!raw10 || !out || width < 4u || height < 2u || (width & 3u) != 0u) return -22;
    if (raw_stride < (width * 10u) / 8u) return -22;

    uint64_t sum = 0ULL;
    uint64_t sum_sq = 0ULL;
    uint64_t nonzero = 0ULL;
    uint16_t min_v = 1023u;
    uint16_t max_v = 0u;
    const uint64_t n = (uint64_t)width * (uint64_t)height;

    for (uint32_t y = 0u; y < height; ++y) {
        const uint8_t *row = raw10 + (size_t)y * (size_t)raw_stride;
        const uint32_t groups = width >> 2;
        for (uint32_t g = 0u; g < groups; ++g) {
            const uint8_t lsbs = row[g * 5u + 4u];
            for (uint32_t k = 0u; k < 4u; ++k) {
                const uint16_t v = (uint16_t)(((uint16_t)row[g * 5u + k] << 2) |
                                              ((lsbs >> (k * 2u)) & 3u));
                if (v != 0u) nonzero++;
                if (v < min_v) min_v = v;
                if (v > max_v) max_v = v;
                sum += (uint64_t)v;
                sum_sq += (uint64_t)v * (uint64_t)v;
            }
        }
    }

    const uint64_t mean_q8 = (sum * 256ULL) / n;
    /* Var(X) = E[X^2] - E[X]^2; compute in Q8 safely without overflow. */
    const uint64_t ex2_q8 = (sum_sq * 256ULL) / n;
    const uint64_t mean_sq_q8 = (mean_q8 * mean_q8) >> 8;
    const uint64_t var_q8 = (ex2_q8 > mean_sq_q8) ? (ex2_q8 - mean_sq_q8) : 0ULL;

    out->pixel_count = n;
    out->nonzero_count = nonzero;
    out->min_val = min_v;
    out->max_val = max_v;
    out->mean_q8 = (uint32_t)mean_q8;
    out->variance_q8 = var_q8;
    return 0;
}

/* ==================== Pure Integer 2x2 Bilinear Bayer -> NV12 (Host Only) ==================== */
#ifndef KERNEL

/* Channel encoding for 2x2 Bayer phase table: 0=R, 1=Gr(on R row), 2=Gb(on B row), 3=B. */
static const uint8_t kBayerPhase[4][4] = {
    /* [row%2 * 2 + col%2] */
    [EldenBayerGRBG] = { 1u, 0u, 3u, 2u }, /* (0,0)=Gr, (1,0)=R,  (0,1)=B,  (1,1)=Gb */
    [EldenBayerRGGB] = { 0u, 1u, 2u, 3u }, /* (0,0)=R,  (1,0)=Gr, (0,1)=Gb, (1,1)=B  */
    [EldenBayerGBRG] = { 2u, 3u, 0u, 1u }, /* (0,0)=Gb, (1,0)=B,  (0,1)=R,  (1,1)=Gr */
    [EldenBayerBGGR] = { 3u, 2u, 1u, 0u }, /* (0,0)=B,  (1,0)=Gb, (0,1)=Gr, (1,1)=R  */
};

static inline uint32_t raw10_to_u8(uint16_t raw, uint16_t black_level, uint32_t denom)
{
    if (raw <= black_level) return 0u;
    const uint32_t v = (uint32_t)(raw - black_level);
    const uint32_t scaled = (v * 255u + (denom >> 1)) / denom;
    return (scaled > 255u) ? 255u : scaled;
}

static inline uint8_t clamp_u8(int32_t v, int32_t lo, int32_t hi)
{
    if (v < lo) return (uint8_t)lo;
    if (v > hi) return (uint8_t)hi;
    return (uint8_t)v;
}

static void demosaic_px(const uint8_t *raw10, uint32_t width, uint32_t height, uint32_t raw_stride,
                        enum EldenCamBayerOrder bayer, uint16_t black_level, uint32_t denom,
                        uint32_t x, uint32_t y, uint32_t *r_out, uint32_t *g_out, uint32_t *b_out)
{
    const uint32_t xm = (x > 0u) ? (x - 1u) : (x + 1u);
    const uint32_t xp = (x + 1u < width) ? (x + 1u) : (x - 1u);
    const uint32_t ym = (y > 0u) ? (y - 1u) : (y + 1u);
    const uint32_t yp = (y + 1u < height) ? (y + 1u) : (y - 1u);

    const uint8_t *row_m = raw10 + (size_t)ym * (size_t)raw_stride;
    const uint8_t *row_c = raw10 + (size_t)y  * (size_t)raw_stride;
    const uint8_t *row_p = raw10 + (size_t)yp * (size_t)raw_stride;

    const uint32_t c_val = raw10_to_u8(raw10_fetch_px(row_c, x), black_level, denom);
    const uint32_t l_val = raw10_to_u8(raw10_fetch_px(row_c, xm), black_level, denom);
    const uint32_t r_val = raw10_to_u8(raw10_fetch_px(row_c, xp), black_level, denom);
    const uint32_t t_val = raw10_to_u8(raw10_fetch_px(row_m, x), black_level, denom);
    const uint32_t b_val = raw10_to_u8(raw10_fetch_px(row_p, x), black_level, denom);

    const uint8_t phase = kBayerPhase[bayer][((y & 1u) << 1) | (x & 1u)];
    if (phase == 0u) {
        /* R site */
        const uint32_t d0 = raw10_to_u8(raw10_fetch_px(row_m, xm), black_level, denom);
        const uint32_t d1 = raw10_to_u8(raw10_fetch_px(row_m, xp), black_level, denom);
        const uint32_t d2 = raw10_to_u8(raw10_fetch_px(row_p, xm), black_level, denom);
        const uint32_t d3 = raw10_to_u8(raw10_fetch_px(row_p, xp), black_level, denom);
        *r_out = c_val;
        *g_out = (l_val + r_val + t_val + b_val + 2u) >> 2;
        *b_out = (d0 + d1 + d2 + d3 + 2u) >> 2;
    } else if (phase == 3u) {
        /* B site */
        const uint32_t d0 = raw10_to_u8(raw10_fetch_px(row_m, xm), black_level, denom);
        const uint32_t d1 = raw10_to_u8(raw10_fetch_px(row_m, xp), black_level, denom);
        const uint32_t d2 = raw10_to_u8(raw10_fetch_px(row_p, xm), black_level, denom);
        const uint32_t d3 = raw10_to_u8(raw10_fetch_px(row_p, xp), black_level, denom);
        *r_out = (d0 + d1 + d2 + d3 + 2u) >> 2;
        *g_out = (l_val + r_val + t_val + b_val + 2u) >> 2;
        *b_out = c_val;
    } else if (phase == 1u) {
        /* Gr site (R left/right, B top/bottom) */
        *r_out = (l_val + r_val + 1u) >> 1;
        *g_out = c_val;
        *b_out = (t_val + b_val + 1u) >> 1;
    } else {
        /* Gb site (B left/right, R top/bottom) */
        *r_out = (t_val + b_val + 1u) >> 1;
        *g_out = c_val;
        *b_out = (l_val + r_val + 1u) >> 1;
    }
}

static void rgb_to_ycbcr(enum EldenCamColorMatrix matrix, int32_t r, int32_t g, int32_t b,
                         uint8_t *y_out, uint8_t *cb_out, uint8_t *cr_out)
{
    int32_t y = 0, cb = 0, cr = 0;
    int32_t y_lo = 0, y_hi = 255, c_lo = 0, c_hi = 255;

    switch (matrix) {
    case EldenColorBt601Full:
        y  = ( 77 * r + 150 * g +  29 * b + 128) >> 8;
        cb = ((-43 * r -  85 * g + 128 * b + 128) >> 8) + 128;
        cr = ((128 * r - 107 * g -  21 * b + 128) >> 8) + 128;
        break;
    case EldenColorBt601Limited:
        y  = (( 66 * r + 129 * g +  25 * b + 128) >> 8) + 16;
        cb = ((-38 * r -  74 * g + 112 * b + 128) >> 8) + 128;
        cr = ((112 * r -  94 * g -  18 * b + 128) >> 8) + 128;
        y_lo = 16; y_hi = 235; c_lo = 16; c_hi = 240;
        break;
    case EldenColorBt709Full:
        y  = ( 54 * r + 183 * g +  19 * b + 128) >> 8;
        cb = ((-29 * r -  99 * g + 128 * b + 128) >> 8) + 128;
        cr = ((128 * r - 116 * g -  12 * b + 128) >> 8) + 128;
        break;
    case EldenColorBt709Limited:
        y  = (( 47 * r + 157 * g +  16 * b + 128) >> 8) + 16;
        cb = ((-26 * r -  87 * g + 112 * b + 128) >> 8) + 128;
        cr = ((112 * r - 102 * g -  10 * b + 128) >> 8) + 128;
        y_lo = 16; y_hi = 235; c_lo = 16; c_hi = 240;
        break;
    }

    if (y_out)  *y_out  = clamp_u8(y, y_lo, y_hi);
    if (cb_out) *cb_out = clamp_u8(cb, c_lo, c_hi);
    if (cr_out) *cr_out = clamp_u8(cr, c_lo, c_hi);
}

int elden_cam_raw10_to_nv12(const uint8_t *raw10, uint32_t width, uint32_t height,
                            uint32_t raw_stride, enum EldenCamBayerOrder bayer,
                            enum EldenCamColorMatrix matrix, uint16_t black_level,
                            uint8_t *nv12_y, uint32_t y_stride,
                            uint8_t *nv12_uv, uint32_t uv_stride)
{
    if (!raw10 || !nv12_y || !nv12_uv) return -22;
    if (width < 4u || height < 4u || (width & 3u) != 0u || (height & 1u) != 0u) return -22;
    if ((unsigned)bayer > (unsigned)EldenBayerBGGR) return -22;
    if ((unsigned)matrix > (unsigned)EldenColorBt709Limited) return -22;
    if (black_level >= 1023u) return -22;
    if (raw_stride < (width * 10u) / 8u || y_stride < width || uv_stride < width) return -22;

    const uint32_t denom = 1023u - (uint32_t)black_level;

    for (uint32_t y = 0u; y < height; y += 2u) {
        uint8_t *y_row0 = nv12_y + (size_t)y * (size_t)y_stride;
        uint8_t *y_row1 = nv12_y + (size_t)(y + 1u) * (size_t)y_stride;
        uint8_t *uv_row = nv12_uv + (size_t)(y >> 1) * (size_t)uv_stride;

        for (uint32_t x = 0u; x < width; x += 2u) {
            uint32_t r00, g00, b00;
            uint32_t r10, g10, b10;
            uint32_t r01, g01, b01;
            uint32_t r11, g11, b11;

            demosaic_px(raw10, width, height, raw_stride, bayer, black_level, denom,
                        x, y, &r00, &g00, &b00);
            demosaic_px(raw10, width, height, raw_stride, bayer, black_level, denom,
                        x + 1u, y, &r10, &g10, &b10);
            demosaic_px(raw10, width, height, raw_stride, bayer, black_level, denom,
                        x, y + 1u, &r01, &g01, &b01);
            demosaic_px(raw10, width, height, raw_stride, bayer, black_level, denom,
                        x + 1u, y + 1u, &r11, &g11, &b11);

            rgb_to_ycbcr(matrix, (int32_t)r00, (int32_t)g00, (int32_t)b00,
                         &y_row0[x], NULL, NULL);
            rgb_to_ycbcr(matrix, (int32_t)r10, (int32_t)g10, (int32_t)b10,
                         &y_row0[x + 1u], NULL, NULL);
            rgb_to_ycbcr(matrix, (int32_t)r01, (int32_t)g01, (int32_t)b01,
                         &y_row1[x], NULL, NULL);
            rgb_to_ycbcr(matrix, (int32_t)r11, (int32_t)g11, (int32_t)b11,
                         &y_row1[x + 1u], NULL, NULL);

            /* 2x2 subsampled chroma (NV12 interleaved Cb, Cr). */
            const int32_t avg_r = (int32_t)((r00 + r10 + r01 + r11 + 2u) >> 2);
            const int32_t avg_g = (int32_t)((g00 + g10 + g01 + g11 + 2u) >> 2);
            const int32_t avg_b = (int32_t)((b00 + b10 + b01 + b11 + 2u) >> 2);
            rgb_to_ycbcr(matrix, avg_r, avg_g, avg_b, NULL, &uv_row[x], &uv_row[x + 1u]);
        }
    }

    return 0;
}

#endif /* !KERNEL */

/* ==================== Pure Integer 2x2 Full-FOV RAW10 -> R10G10B10 + Metering ==================== */

static inline uint32_t raw10_pack_rgb10_and_meter(uint32_t r, uint32_t g, uint32_t b,
                                                  bool in_center,
                                                  uint32_t *min_g, uint32_t *max_g,
                                                  uint64_t *sum_all_g, uint64_t *sum_ctr_g,
                                                  uint64_t *clipped)
{
    if (g < *min_g) *min_g = g;
    if (g > *max_g) *max_g = g;
    *sum_all_g += g;
    if (in_center) *sum_ctr_g += g;
    if (r > 960u || g > 960u || b > 960u) (*clipped)++;
    return (r << 20) | (g << 10) | b;
}

int elden_cam_raw10_to_rgb10_2x2(const uint8_t *raw10, uint32_t src_w, uint32_t src_h,
                                 uint32_t raw_stride, enum EldenCamBayerOrder bayer,
                                 uint32_t *dst_rgb10, EldenCamRaw2x2Stats *stats_out)
{
    if (!raw10 || !dst_rgb10 || src_w < 4u || src_h < 2u ||
        (src_w & 3u) != 0u || (src_h & 1u) != 0u) {
        return -22;
    }
    if ((unsigned)bayer > (unsigned)EldenBayerBGGR) return -22;
    if (raw_stride < (src_w * 5u) / 4u) return -22;

    const uint32_t out_w = src_w >> 1;
    const uint32_t out_h = src_h >> 1;
    const uint32_t groups = src_w >> 2; /* 4 source pixels (5 bytes) -> 2 output pixels */

    /* Center 50% ROI bounds (weighted 3x relative to outer pixels). */
    const uint32_t cy0 = out_h >> 2;
    const uint32_t cy1 = out_h - cy0;
    const uint32_t cx0_g = groups >> 2;
    const uint32_t cx1_g = groups - cx0_g;

    /* Row swap maps GBRG -> RGGB and BGGR -> GRBG so all 4 phases share 2 fast loops. */
    const bool swap_rows = (bayer == EldenBayerGBRG || bayer == EldenBayerBGGR);
    const bool is_grbg   = (bayer == EldenBayerGRBG || bayer == EldenBayerBGGR);

    uint32_t min_g = 1023u;
    uint32_t max_g = 0u;
    uint64_t sum_all_g = 0ULL;
    uint64_t sum_ctr_g = 0ULL;
    uint64_t ctr_pixels = 0ULL;
    uint64_t clipped = 0ULL;

    for (uint32_t oy = 0u; oy < out_h; ++oy) {
        const size_t base_row = (size_t)(oy << 1) * (size_t)raw_stride;
        const uint8_t *r0 = raw10 + base_row + (swap_rows ? (size_t)raw_stride : 0u);
        const uint8_t *r1 = raw10 + base_row + (swap_rows ? 0u : (size_t)raw_stride);
        uint32_t *out_row = dst_rgb10 + (size_t)oy * (size_t)out_w;
        const bool in_cy = (oy >= cy0 && oy < cy1);
        if (in_cy && cx1_g > cx0_g) {
            ctr_pixels += (uint64_t)(cx1_g - cx0_g) * 2ULL;
        }

        if (is_grbg) {
            for (uint32_t g = 0u; g < groups; ++g) {
                const uint8_t *p0 = r0 + (size_t)g * 5u;
                const uint8_t *p1 = r1 + (size_t)g * 5u;
                const uint32_t l0 = p0[4];
                const uint32_t l1 = p1[4];
                const uint32_t a0 = ((uint32_t)p0[0] << 2) | (l0 & 3u);
                const uint32_t a1 = ((uint32_t)p0[1] << 2) | ((l0 >> 2) & 3u);
                const uint32_t a2 = ((uint32_t)p0[2] << 2) | ((l0 >> 4) & 3u);
                const uint32_t a3 = ((uint32_t)p0[3] << 2) | ((l0 >> 6) & 3u);
                const uint32_t b0 = ((uint32_t)p1[0] << 2) | (l1 & 3u);
                const uint32_t b1 = ((uint32_t)p1[1] << 2) | ((l1 >> 2) & 3u);
                const uint32_t b2 = ((uint32_t)p1[2] << 2) | ((l1 >> 4) & 3u);
                const uint32_t b3 = ((uint32_t)p1[3] << 2) | ((l1 >> 6) & 3u);
                const bool in_ctr = in_cy && (g >= cx0_g && g < cx1_g);

                /* GRBG: row0=(Gr, R), row1=(B, Gb) */
                out_row[g * 2u + 0u] = raw10_pack_rgb10_and_meter(
                    a1, (a0 + b1 + 1u) >> 1, b0, in_ctr,
                    &min_g, &max_g, &sum_all_g, &sum_ctr_g, &clipped);
                out_row[g * 2u + 1u] = raw10_pack_rgb10_and_meter(
                    a3, (a2 + b3 + 1u) >> 1, b2, in_ctr,
                    &min_g, &max_g, &sum_all_g, &sum_ctr_g, &clipped);
            }
        } else {
            for (uint32_t g = 0u; g < groups; ++g) {
                const uint8_t *p0 = r0 + (size_t)g * 5u;
                const uint8_t *p1 = r1 + (size_t)g * 5u;
                const uint32_t l0 = p0[4];
                const uint32_t l1 = p1[4];
                const uint32_t a0 = ((uint32_t)p0[0] << 2) | (l0 & 3u);
                const uint32_t a1 = ((uint32_t)p0[1] << 2) | ((l0 >> 2) & 3u);
                const uint32_t a2 = ((uint32_t)p0[2] << 2) | ((l0 >> 4) & 3u);
                const uint32_t a3 = ((uint32_t)p0[3] << 2) | ((l0 >> 6) & 3u);
                const uint32_t b0 = ((uint32_t)p1[0] << 2) | (l1 & 3u);
                const uint32_t b1 = ((uint32_t)p1[1] << 2) | ((l1 >> 2) & 3u);
                const uint32_t b2 = ((uint32_t)p1[2] << 2) | ((l1 >> 4) & 3u);
                const uint32_t b3 = ((uint32_t)p1[3] << 2) | ((l1 >> 6) & 3u);
                const bool in_ctr = in_cy && (g >= cx0_g && g < cx1_g);

                /* RGGB: row0=(R, Gr), row1=(Gb, B) */
                out_row[g * 2u + 0u] = raw10_pack_rgb10_and_meter(
                    a0, (a1 + b0 + 1u) >> 1, b1, in_ctr,
                    &min_g, &max_g, &sum_all_g, &sum_ctr_g, &clipped);
                out_row[g * 2u + 1u] = raw10_pack_rgb10_and_meter(
                    a2, (a3 + b2 + 1u) >> 1, b3, in_ctr,
                    &min_g, &max_g, &sum_all_g, &sum_ctr_g, &clipped);
            }
        }
    }

    if (stats_out) {
        const uint64_t total = (uint64_t)out_w * (uint64_t)out_h;
        const uint64_t w_sum = sum_all_g + 2ULL * sum_ctr_g;
        const uint64_t w_den = total + 2ULL * ctr_pixels;
        stats_out->bayer_min = min_g;
        stats_out->bayer_max = max_g;
        stats_out->mean_g = total ? (uint32_t)(sum_all_g / total) : 0u;
        stats_out->weighted_mean_g = w_den ? (uint32_t)(w_sum / w_den) : 0u;
        stats_out->clip_permille = total ? (uint32_t)((clipped * 1000ULL) / total) : 0u;
    }
    return 0;
}

/* ==================== Pure Integer Anti-Flicker & Highlight-Clip-Guard AE ==================== */

EldenCamAeResult elden_cam_ae_compute_next(const EldenCamModeDesc *mode,
                                           uint32_t weighted_mean10,
                                           uint32_t clip_permille,
                                           uint32_t flicker_hz,
                                           uint32_t cur_exp,
                                           uint32_t cur_gain)
{
    EldenCamAeResult res;
    res.next_exp = cur_exp;
    res.next_gain = cur_gain;
    res.changed = false;
    if (!mode || cur_exp == 0u || cur_gain == 0u) return res;

    const uint32_t max_exp = (mode->vts > mode->exposure_margin)
                                 ? (mode->vts - mode->exposure_margin)
                                 : mode->exposure_min;
    const uint32_t ped = mode->black_level_10b;

    /* Half-period in lines for 50 Hz (10.0 ms = 100 Hz) or 60 Hz (8.333 ms = 120 Hz). */
    uint32_t band_lines = 0u;
    if ((flicker_hz == 50u || flicker_hz == 60u) && mode->hts > 0u && mode->pixel_rate_hz > 0u) {
        const uint64_t denom = (uint64_t)(flicker_hz * 2u) * (uint64_t)mode->hts;
        band_lines = (uint32_t)(((uint64_t)mode->pixel_rate_hz + (denom >> 1)) / denom);
    }

    const bool clip_pull = (clip_permille > 20u) && (weighted_mean10 > ped + 32u);
    const bool in_deadband = (weighted_mean10 >= 215u && weighted_mean10 <= 315u);
    const bool need_flicker_snap = (band_lines > 0u && cur_exp > band_lines &&
                                    (cur_exp % band_lines) != 0u);

    /* Prevent upward AE oscillation right across the 2% highlight clip boundary. */
    if (!clip_pull && weighted_mean10 > ped + 32u && weighted_mean10 < 215u &&
        clip_permille > 15u && !need_flicker_snap) {
        return res;
    }
    if (!clip_pull && in_deadband && !need_flicker_snap) {
        return res;
    }

    uint32_t step_q8 = 256u;
    if (!in_deadband) {
        const uint32_t sig = (weighted_mean10 > ped + 2u) ? (weighted_mean10 - ped) : 2u;
        uint32_t ratio_q8 = (196u << 8) / sig;
        if (ratio_q8 < 128u) ratio_q8 = 128u; /* 0.5x min per step */
        if (ratio_q8 > 512u) ratio_q8 = 512u; /* 2.0x max per step */
        step_q8 = (256u + 3u * ratio_q8) >> 2;
    }
    if (clip_pull) {
        uint32_t clip_step = 224u; /* 0.875x for 2%..4% clipped */
        if (clip_permille > 100u) clip_step = 160u;      /* 0.625x for >10% clipped */
        else if (clip_permille > 40u) clip_step = 192u;  /* 0.750x for 4%..10% clipped */
        if (clip_step < step_q8) step_q8 = clip_step;
    }

    const uint64_t cur_prod = (uint64_t)cur_exp * (uint64_t)cur_gain;
    uint64_t new_prod = (cur_prod * (uint64_t)step_q8 + 128ULL) >> 8;
    const uint64_t min_prod = (uint64_t)mode->exposure_min * (uint64_t)mode->gain_min;
    const uint64_t max_prod = (uint64_t)max_exp * (uint64_t)mode->gain_max;
    if (new_prod < min_prod) new_prod = min_prod;
    if (new_prod > max_prod) new_prod = max_prod;

    /* Exposure-first split: maximize integration up to max_exp before raising analog gain. */
    uint32_t next_exp = (uint32_t)(new_prod / (uint64_t)mode->gain_min);
    uint32_t next_gain = mode->gain_min;
    if (next_exp > max_exp) {
        next_exp = max_exp;
        next_gain = (uint32_t)((new_prod + (max_exp >> 1)) / (uint64_t)max_exp);
    }

    /* 50/60 Hz anti-flicker snapping for exposure > 1 half-period, compensating residual via gain. */
    if (band_lines > 0u && next_exp > band_lines) {
        const uint32_t k = next_exp / band_lines;
        const uint32_t lo_exp = k * band_lines;
        const uint32_t hi_exp = (k + 1u) * band_lines;
        if (hi_exp <= max_exp &&
            (next_exp - lo_exp) > (band_lines >> 1) &&
            new_prod >= (uint64_t)hi_exp * (uint64_t)mode->gain_min) {
            next_exp = hi_exp;
        } else {
            next_exp = lo_exp;
        }
        next_gain = (uint32_t)((new_prod + (next_exp >> 1)) / (uint64_t)next_exp);
    }

    if (next_exp < mode->exposure_min) next_exp = mode->exposure_min;
    if (next_exp > max_exp) next_exp = max_exp;
    if (next_gain < mode->gain_min) next_gain = mode->gain_min;
    if (next_gain > mode->gain_max) next_gain = mode->gain_max;

    res.next_exp = next_exp;
    res.next_gain = next_gain;
    res.changed = (next_exp != cur_exp || next_gain != cur_gain);
    return res;
}

/* ==================== Persistent RDI0 Ping-Pong DMA Pool ==================== */

static void dma_pool_zero_bytes(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) p[i] = 0u;
}

static bool dma_pool_iova_valid(uint64_t iova)
{
    return iova != 0ULL &&
           (iova & (ELDEN_CAM_DMA_ALIGN_BYTES - 1u)) == 0ULL &&
           (iova >> 8) <= 0xffffffffULL;
}

uint32_t elden_cam_dma_pool_max_frame_bytes(void)
{
    uint32_t max_bytes = 0u;
    for (unsigned id = 0u; id < (unsigned)EldenCamModeCount; ++id) {
        const EldenCamModeDesc *m = elden_cam_mode_get((enum EldenCamModeId)id);
        if (!m) continue;
        const uint32_t fb = elden_cam_raw10_frame_bytes(m->width, m->height);
        if (fb > max_bytes) max_bytes = fb;
    }
    return max_bytes;
}

void elden_cam_dma_pool_init(EldenCamDmaPool *pool, uint32_t slot_target_bytes)
{
    if (!pool) return;
    dma_pool_zero_bytes(pool, sizeof(*pool));
    pool->slot_target_bytes = (slot_target_bytes != 0u)
                                  ? slot_target_bytes
                                  : elden_cam_dma_pool_max_frame_bytes();
    pool->initialized = true;
}

int elden_cam_dma_pool_reserve(EldenCamDmaPool *pool, const EldenCamDmaPoolOps *ops)
{
    if (!pool || !ops || !ops->alloc_slot || !ops->free_slot) return -22;
    if (!pool->initialized) elden_cam_dma_pool_init(pool, 0u);
    if (pool->slot_target_bytes == 0u ||
        (pool->slot_target_bytes & (ELDEN_CAM_DMA_ALIGN_BYTES - 1u)) != 0u) {
        return -22;
    }

    int first_err = 0;
    for (uint32_t i = 0u; i < ELDEN_CAM_DMA_POOL_SLOTS; ++i) {
        EldenCamDmaPoolSlot *s = &pool->slots[i];
        if (s->valid && s->capacity >= pool->slot_target_bytes) continue;
        if (s->in_use) {
            if (first_err == 0) first_err = -16;
            continue;
        }

        void *h = NULL;
        uint8_t *v = NULL;
        uint64_t iova = 0ULL;
        const int rc = ops->alloc_slot(ops->ctx, i, pool->slot_target_bytes, &h, &v, &iova);
        if (rc != 0 || !h || !v || !dma_pool_iova_valid(iova)) {
            if (h) ops->free_slot(ops->ctx, i, h);
            if (first_err == 0) first_err = (rc != 0) ? rc : -12;
            continue;
        }

        if (s->valid && s->handle) {
            ops->free_slot(ops->ctx, i, s->handle);
        }
        s->handle = h;
        s->virt = v;
        s->iova = iova;
        s->capacity = pool->slot_target_bytes;
        s->valid = true;
        s->in_use = false;
        pool->alloc_calls++;
    }
    return first_err;
}

int elden_cam_dma_pool_acquire(EldenCamDmaPool *pool, const EldenCamDmaPoolOps *ops,
                               uint32_t frame_bytes, EldenCamDmaLease *lease_out)
{
    if (!pool || !ops || !ops->alloc_slot || !ops->free_slot || !lease_out) return -22;
    if (frame_bytes == 0u || (frame_bytes & (ELDEN_CAM_DMA_ALIGN_BYTES - 1u)) != 0u) return -22;
    if (!pool->initialized) elden_cam_dma_pool_init(pool, 0u);

    dma_pool_zero_bytes(lease_out, sizeof(*lease_out));

    for (uint32_t i = 0u; i < ELDEN_CAM_DMA_POOL_SLOTS; ++i) {
        /* 1. Fast path: reuse an idle boot-reserved (or previously promoted) persistent slot. */
        int found = -1;
        if (pool->slots[i].valid && !pool->slots[i].in_use &&
            pool->slots[i].capacity >= frame_bytes) {
            found = (int)i;
        } else {
            for (uint32_t j = 0u; j < ELDEN_CAM_DMA_POOL_SLOTS; ++j) {
                if (pool->slots[j].valid && !pool->slots[j].in_use &&
                    pool->slots[j].capacity >= frame_bytes) {
                    found = (int)j;
                    break;
                }
            }
        }

        if (found >= 0) {
            EldenCamDmaPoolSlot *s = &pool->slots[found];
            s->in_use = true;
            pool->reuse_hits++;
            if (ops->prepare_zero_clean) {
                ops->prepare_zero_clean(ops->ctx, s->virt, frame_bytes);
            }
            lease_out->handle[i] = s->handle;
            lease_out->virt[i] = s->virt;
            lease_out->buf[i].iova = s->iova;
            lease_out->buf[i].size = frame_bytes;
            lease_out->buf[i].cookie = i;
            lease_out->ephemeral[i] = false;
            lease_out->slot_index[i] = (uint8_t)found;
            lease_out->count = (uint8_t)(i + 1u);
            continue;
        }

        /* 2. Fallback path: if boot reservation failed for an empty pool slot, try promoting
         *    a full-size persistent slot first so subsequent opens achieve 100% pool reuse. */
        int empty_idx = -1;
        if (!pool->slots[i].valid && !pool->slots[i].in_use) {
            empty_idx = (int)i;
        } else {
            for (uint32_t j = 0u; j < ELDEN_CAM_DMA_POOL_SLOTS; ++j) {
                if (!pool->slots[j].valid && !pool->slots[j].in_use) {
                    empty_idx = (int)j;
                    break;
                }
            }
        }

        const uint32_t promote_bytes = (frame_bytes > pool->slot_target_bytes)
                                           ? frame_bytes
                                           : pool->slot_target_bytes;
        bool promoted = false;
        bool tried_exact = false;
        if (empty_idx >= 0) {
            void *h = NULL;
            uint8_t *v = NULL;
            uint64_t iova = 0ULL;
            if (promote_bytes == frame_bytes) tried_exact = true;
            const int rc = ops->alloc_slot(ops->ctx, (uint32_t)empty_idx, promote_bytes, &h, &v, &iova);
            if (rc == 0 && h && v && dma_pool_iova_valid(iova)) {
                EldenCamDmaPoolSlot *s = &pool->slots[empty_idx];
                s->handle = h;
                s->virt = v;
                s->iova = iova;
                s->capacity = promote_bytes;
                s->valid = true;
                s->in_use = true;
                pool->alloc_calls++;
                pool->fallback_allocs++;
                if (ops->prepare_zero_clean) {
                    ops->prepare_zero_clean(ops->ctx, s->virt, frame_bytes);
                }
                lease_out->handle[i] = s->handle;
                lease_out->virt[i] = s->virt;
                lease_out->buf[i].iova = s->iova;
                lease_out->buf[i].size = frame_bytes;
                lease_out->buf[i].cookie = i;
                lease_out->ephemeral[i] = false;
                lease_out->slot_index[i] = (uint8_t)empty_idx;
                lease_out->count = (uint8_t)(i + 1u);
                promoted = true;
            } else if (h) {
                ops->free_slot(ops->ctx, (uint32_t)empty_idx, h);
            }
        }
        if (promoted) continue;

        /* 3. Last-resort ephemeral fallback (only if exact frame_bytes wasn't already tried):
         *    allocates frame_bytes for this stream only and frees it cleanly on release(). */
        if (!tried_exact) {
            void *h = NULL;
            uint8_t *v = NULL;
            uint64_t iova = 0ULL;
            const uint32_t eph_slot = (empty_idx >= 0) ? (uint32_t)empty_idx : 0xffu;
            const int rc = ops->alloc_slot(ops->ctx, eph_slot, frame_bytes, &h, &v, &iova);
            if (rc == 0 && h && v && dma_pool_iova_valid(iova)) {
                pool->alloc_calls++;
                pool->fallback_allocs++;
                if (ops->prepare_zero_clean) {
                    ops->prepare_zero_clean(ops->ctx, v, frame_bytes);
                }
                lease_out->handle[i] = h;
                lease_out->virt[i] = v;
                lease_out->buf[i].iova = iova;
                lease_out->buf[i].size = frame_bytes;
                lease_out->buf[i].cookie = i;
                lease_out->ephemeral[i] = true;
                lease_out->slot_index[i] = (uint8_t)eph_slot;
                lease_out->count = (uint8_t)(i + 1u);
                continue;
            }
            if (h) ops->free_slot(ops->ctx, eph_slot, h);
        }

        /* Allocation failed: cleanly unwind any slots already acquired for this lease. */
        lease_out->active = true;
        elden_cam_dma_pool_release(pool, ops, lease_out);
        return -12;
    }

    lease_out->active = true;
    return 0;
}

void elden_cam_dma_pool_release(EldenCamDmaPool *pool, const EldenCamDmaPoolOps *ops,
                                EldenCamDmaLease *lease)
{
    if (!pool || !lease || !lease->active) return;

    const uint8_t n = (lease->count <= ELDEN_CAM_DMA_POOL_SLOTS)
                          ? lease->count
                          : (uint8_t)ELDEN_CAM_DMA_POOL_SLOTS;
    for (uint8_t i = 0u; i < n; ++i) {
        if (lease->ephemeral[i]) {
            if (lease->handle[i] && ops && ops->free_slot) {
                ops->free_slot(ops->ctx, lease->slot_index[i], lease->handle[i]);
                pool->fallback_frees++;
            }
        } else if (lease->slot_index[i] < ELDEN_CAM_DMA_POOL_SLOTS) {
            pool->slots[lease->slot_index[i]].in_use = false;
        }
    }
    dma_pool_zero_bytes(lease, sizeof(*lease));
}

void elden_cam_dma_pool_destroy(EldenCamDmaPool *pool, const EldenCamDmaPoolOps *ops)
{
    if (!pool) return;
    for (uint32_t i = 0u; i < ELDEN_CAM_DMA_POOL_SLOTS; ++i) {
        if (pool->slots[i].valid && pool->slots[i].handle && ops && ops->free_slot) {
            ops->free_slot(ops->ctx, i, pool->slots[i].handle);
        }
        dma_pool_zero_bytes(&pool->slots[i], sizeof(pool->slots[i]));
    }
    pool->initialized = false;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11 Qualcomm SM8750 CAMSS CSID-980 + VFE-gen4 (IFE RDI) ping-pong DMA engine
 * and pure integer MIPI RAW10 -> 2x2 bilinear Bayer (GRBG/RGGB) -> BT.601/BT.709 NV12 pipeline.
 *
 * Hardware register layout verified from sm8750.dtsi, camss-csid-980.c, and camss-vfe-gen4.c:
 *   - CSID0..2 (full):   0x0ad27000, 0x0ad2a000, 0x0ad2d000 (0x2b00 bytes; SPI 601, 603, 431)
 *   - CSID_LITE0..1:     0x0ad6d000, 0x0ad72000             (0x0a00 bytes; SPI 605, 376)
 *   - VFE0..2 (IFE0..2): 0x0ac86000, 0x0ac96000, 0x0aca6000 (0x10000 bytes; SPI 433, 436, 457)
 *   - VFE_LITE0..1:      0x0ad6e000, 0x0ad73000             (0x3000 bytes; SPI 606, 377)
 *   - SMMU: apps_smmu SID 0x1c00 (mask 0x00), dma-coherent.
 *   - VFE-gen4 Bus Write Master (WM):
 *       Full IFE RDI0..4 = WM 23..27 (BUS_REG_BASE = 0x800)
 *       Lite IFE RDI0..3 = WM  0..3  (BUS_REG_BASE = 0x200)
 *       IMAGE_ADDR & FRAME_INCR are programmed in 256-byte units (addr >> 8, frame_bytes >> 8).
 *       MIPI RAW10 stride = align16((width * 10 + 7) / 8).
 *   - CSID-980 owns frame IRQs (SOF, EOF, RUP_DONE, BUF_DONE, overflow) and RUP/AUP triggers.
 *
 * Zero FP/SIMD instructions, zero dynamic memory allocations, zero __DATA_rw globals. */
#pragma once

#include "EldenCamModes.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SM8750 CSID & VFE/IFE physical bases & window sizes (sm8750.dtsi). */
#define ELDEN_CSID0_PA                      0x0ad27000ULL
#define ELDEN_CSID1_PA                      0x0ad2a000ULL
#define ELDEN_CSID2_PA                      0x0ad2d000ULL
#define ELDEN_CSID_FULL_MMIO_BYTES          0x2b00u
#define ELDEN_CSID_LITE0_PA                 0x0ad6d000ULL
#define ELDEN_CSID_LITE1_PA                 0x0ad72000ULL
#define ELDEN_CSID_LITE_MMIO_BYTES          0x0a00u

#define ELDEN_VFE0_PA                       0x0ac86000ULL
#define ELDEN_VFE1_PA                       0x0ac96000ULL
#define ELDEN_VFE2_PA                       0x0aca6000ULL
#define ELDEN_VFE_FULL_MMIO_BYTES           0x10000u
#define ELDEN_VFE_LITE0_PA                  0x0ad6e000ULL
#define ELDEN_VFE_LITE1_PA                  0x0ad73000ULL
#define ELDEN_VFE_LITE_MMIO_BYTES           0x3000u

#define ELDEN_CAMSS_SMMU_SID                0x1c00u

/* CSID-980 common registers (camss-csid-980.c). */
#define CSID980_HW_VERSION                  0x000u
#define CSID980_RST_CFG                     0x00cu
#define CSID980_RST_CFG_MODE                (1u << 0)
#define CSID980_RST_CFG_LOCATION            (1u << 4)
#define CSID980_RST_CMD                     0x010u
#define CSID980_RST_CMD_HW_RST              (1u << 0)
#define CSID980_RST_CMD_IRQ_RST             (1u << 2)
#define CSID980_IRQ_CMD                     0x014u
#define CSID980_IRQ_CMD_CLEAR               (1u << 0)

/* Full CSID-980 split RUP/AUP vs Lite CSID-980 combined RUP/AUP. */
#define CSID980_FULL_RUP_CMD                0x018u
#define CSID980_FULL_AUP_CMD                0x01cu
#define CSID980_FULL_RUP_AUP_CMD            0x020u
#define CSID980_FULL_RUP_SET                (1u << 0)
#define CSID980_FULL_RUP_AUP_RDI(r)         ((1u << 8) << (uint32_t)(r))

#define CSID980_LITE_RUP_AUP_CMD            0x018u
#define CSID980_LITE_RUP_RDI(r)             ((1u << 4) << (uint32_t)(r))
#define CSID980_LITE_AUP_RDI(r)             ((1u << 20) << (uint32_t)(r))

/* CSID-980 IRQ registers (full vs lite). */
#define CSID980_TOP_IRQ_STATUS(lite)        ((lite) ? 0x07cu : 0x084u)
#define CSID980_TOP_IRQ_MASK(lite)          ((lite) ? 0x080u : 0x088u)
#define CSID980_TOP_IRQ_CLEAR(lite)         ((lite) ? 0x084u : 0x08cu)
#define CSID980_TOP_IRQ_RST_DONE            (1u << 0)
#define CSID980_TOP_IRQ_CSI2_RX             (1u << 2)
#define CSID980_TOP_IRQ_BUF_DONE(lite)      (1u << ((lite) ? 13u : 3u))
#define CSID980_TOP_IRQ_RDI(lite, r)        (1u << (((lite) ? 8u : 16u) + (uint32_t)(r)))

#define CSID980_BUF_DONE_IRQ_STATUS(lite)   ((lite) ? 0x08cu : 0x0a4u)
#define CSID980_BUF_DONE_IRQ_MASK(lite)     ((lite) ? 0x090u : 0x0a8u)
#define CSID980_BUF_DONE_IRQ_CLEAR(lite)    ((lite) ? 0x094u : 0x0acu)
#define CSID980_BUF_DONE_RDI_BIT(lite, r)   (1u << (((lite) ? 1u : 16u) + (uint32_t)(r)))

#define CSID980_CSI2_RX_IRQ_STATUS(lite)    ((lite) ? 0x09cu : 0x0b4u)
#define CSID980_CSI2_RX_IRQ_MASK(lite)      ((lite) ? 0x0a0u : 0x0b8u)
#define CSID980_CSI2_RX_IRQ_CLEAR(lite)     ((lite) ? 0x0a4u : 0x0bcu)

#define CSID980_RDIN_IRQ_STATUS(lite, r)    (((lite) ? 0x0ecu : 0x114u) + 0x10u * (uint32_t)(r))
#define CSID980_RDIN_IRQ_MASK(lite, r)      (((lite) ? 0x0f0u : 0x118u) + 0x10u * (uint32_t)(r))
#define CSID980_RDIN_IRQ_CLEAR(lite, r)     (((lite) ? 0x0f4u : 0x11cu) + 0x10u * (uint32_t)(r))

/* Per-RDI IRQ status bits (SM8750 CSID-980 / camss-csid-gen3).
 * Note: BIT(9)=INFO_INPUT_EOF, BIT(10)=INFO_SUBSPL_EOF, BIT(11)=INFO_SUBSPL_SOF,
 * BIT(12)=INFO_INPUT_SOF are normal frame-boundary events, NEVER overflow errors. */
#define CSID980_RDI_IRQ_CAMIF_EOF           (1u << 3)
#define CSID980_RDI_IRQ_CAMIF_SOF           (1u << 4)
#define CSID980_RDI_IRQ_INPUT_EOF           (1u << 9)
#define CSID980_RDI_IRQ_INPUT_SOF           (1u << 12)
#define CSID980_RDI_IRQ_OVERFLOW            (1u << 17)
#define CSID980_RDI_IRQ_FIFO_OVERFLOW       (1u << 18)
#define CSID980_RDI_IRQ_CCIF_VIOLATION      (1u << 19)
#define CSID980_RDI_IRQ_ERR_MASK            (CSID980_RDI_IRQ_OVERFLOW | CSID980_RDI_IRQ_FIFO_OVERFLOW | CSID980_RDI_IRQ_CCIF_VIOLATION)
#define CSID980_RDI_IRQ_RUP_DONE            (1u << 23)

/* CSID-980 CSI2 RX & RDI stream configuration. */
#define CSID980_CSI2_RX_CFG0(lite)          ((lite) ? 0x200u : 0x400u)
#define CSID980_CSI2_RX_CFG1(lite)          ((lite) ? 0x204u : 0x404u)
#define CSID980_RX_CFG0_PHY_SEL_BASE        1u
#define CSID980_RX_CFG0_DL0_SEL_SHIFT       4u
#define CSID980_RX_CFG0_PHY_NUM_SHIFT       20u
#define CSID980_RX_CFG1_ECC_CORR_EN         (1u << 0)
#define CSID980_RX_CFG1_VC_MODE             (1u << 2)

#define CSID980_RDI_CFG0(lite, r)           ((lite) ? (0x500u + 0x100u * (uint32_t)(r)) : (0xe00u + 0x200u * (uint32_t)(r)))
#define CSID980_RDI_CTRL(lite, r)           ((lite) ? (0x504u + 0x100u * (uint32_t)(r)) : (0xe04u + 0x200u * (uint32_t)(r)))
#define CSID980_RDI_CFG1(lite, r)           ((lite) ? (0x510u + 0x100u * (uint32_t)(r)) : (0xe10u + 0x200u * (uint32_t)(r)))
#define CSID980_RDI_PIX_STORE_CFG0(r)       (0xe14u + 0x200u * (uint32_t)(r))
#define CSID980_RDI_CROP_H(lite, r)         ((lite) ? (0x538u + 0x100u * (uint32_t)(r)) : (0xe38u + 0x200u * (uint32_t)(r)))
#define CSID980_RDI_CROP_V(lite, r)         ((lite) ? (0x53cu + 0x100u * (uint32_t)(r)) : (0xe3cu + 0x200u * (uint32_t)(r)))
#define CSID980_RDI_IRQ_PATTERN(lite, r)    ((lite) ? (0x548u + 0x100u * (uint32_t)(r)) : (0xe50u + 0x200u * (uint32_t)(r)))
#define CSID980_RDI_IRQ_PERIOD(lite, r)     (CSID980_RDI_IRQ_PATTERN((lite), (r)) + 4u)
#define CSID980_RDI_SOF_TS(lite, r)         ((lite) ? (0x594u + 0x100u * (uint32_t)(r)) : (0xea0u + 0x200u * (uint32_t)(r)))
#define CSID980_RDI_EOF_TS(lite, r)         (CSID980_RDI_SOF_TS((lite), (r)) + 0x10u)

#define CSID980_RDI_CFG0_RETIME_BS          (1u << 5)
#define CSID980_RDI_CFG0_TIMESTAMP_EN       (1u << 6)
#define CSID980_RDI_CFG0_TIMESTAMP_STB_SEL  (1u << 8)
#define CSID980_RDI_CFG0_DECODE_SHIFT       12u
#define CSID980_DECODE_PAYLOAD_ONLY         0xfu
#define CSID980_RDI_CFG0_DT_SHIFT           16u
#define CSID980_RDI_CFG0_VC_SHIFT           22u
#define CSID980_RDI_CFG0_DT_ID_SHIFT        27u
#define CSID980_RDI_CFG0_EN                 (1u << 31)

#define CSID980_RDI_CTRL_START_CMD          (1u << 0)
#define CSID980_RDI_CFG1_H_CROP_EN          (1u << 0)
#define CSID980_RDI_CFG1_V_CROP_EN          (1u << 1)
#define CSID980_RDI_CFG1_PACKING_MIPI       (1u << 15)
#define CSID980_RDI_PIX_STORE_EN            (1u << 0)
#define CSID980_RDI_PIX_STORE_MIN_HBI_SHIFT 1u

/* VFE-gen4 (IFE Bus Write Master) registers (camss-vfe-gen4.c). */
#define VFEG4_BUS_BASE(lite)                ((lite) ? 0x200u : 0x800u)
#define VFEG4_RDI_WM(lite, rdi)             (((lite) ? 0u : 23u) + (uint32_t)(rdi))
#define VFEG4_BUS_WM_CGC_OVERRIDE(lite)     (VFEG4_BUS_BASE(lite) + 0x008u)
#define VFEG4_BUS_WM_CGC_OVERRIDE_ALL       0x07ffffffu
#define VFEG4_BUS_WM_TEST_BUS_CTRL(lite)    (VFEG4_BUS_BASE(lite) + 0x128u)

#define VFEG4_WM_BASE(lite, wm)             (VFEG4_BUS_BASE(lite) + 0x500u + 0x100u * (uint32_t)(wm))
#define VFEG4_WM_CFG(lite, wm)              (VFEG4_WM_BASE((lite), (wm)) + 0x00u)
#define VFEG4_WM_CFG_EN                     (1u << 0)
#define VFEG4_WM_CFG_MODE                   (1u << 16)
#define VFEG4_WM_IMAGE_ADDR(lite, wm)       (VFEG4_WM_BASE((lite), (wm)) + 0x04u)
#define VFEG4_WM_FRAME_INCR(lite, wm)       (VFEG4_WM_BASE((lite), (wm)) + 0x08u)
#define VFEG4_WM_IMAGE_CFG_0(lite, wm)      (VFEG4_WM_BASE((lite), (wm)) + 0x0cu)
#define VFEG4_WM_IMAGE_CFG_2(lite, wm)      (VFEG4_WM_BASE((lite), (wm)) + 0x14u)
#define VFEG4_WM_PACKER_CFG(lite, wm)       (VFEG4_WM_BASE((lite), (wm)) + 0x18u)
#define VFEG4_WM_IRQ_SUB_PERIOD(lite, wm)   (VFEG4_WM_BASE((lite), (wm)) + 0x30u)
#define VFEG4_WM_IRQ_SUB_PATTERN(lite, wm)  (VFEG4_WM_BASE((lite), (wm)) + 0x34u)
#define VFEG4_WM_FRAMEDROP_PERIOD(lite, wm) (VFEG4_WM_BASE((lite), (wm)) + 0x38u)
#define VFEG4_WM_FRAMEDROP_PATTERN(lite, wm)(VFEG4_WM_BASE((lite), (wm)) + 0x3cu)
#define VFEG4_WM_MMU_PREFETCH_CFG(lite, wm) (VFEG4_WM_BASE((lite), (wm)) + 0x60u)
#define VFEG4_WM_MMU_PREFETCH_MAX(lite, wm) (VFEG4_WM_BASE((lite), (wm)) + 0x64u)

#define ELDEN_CAM_INIT_BUF_COUNT            2u
#define ELDEN_CAM_DMA_POOL_SLOTS            3u /* 2 active HW ping-pong + 1 spare for CPU decode */
#define ELDEN_CAM_DMA_QUEUE_CAP             8u
#define ELDEN_CAM_DMA_ALIGN_BYTES           256u /* VFE-gen4 addr >> 8 / frame_incr >> 8 */
#define ELDEN_CAM_RAW10_STRIDE_ALIGN        16u  /* CAMSS_8750 vfe_bpl_align_rdi() = 16 */

enum EldenCamColorMatrix {
    EldenColorBt601Full = 0,
    EldenColorBt601Limited = 1,
    EldenColorBt709Full = 2,
    EldenColorBt709Limited = 3,
};

typedef struct {
    void *ctx;
    uint32_t (*csid_read32)(void *ctx, uint32_t off);
    void (*csid_write32)(void *ctx, uint32_t off, uint32_t val);
    uint32_t (*vfe_read32)(void *ctx, uint32_t off);
    void (*vfe_write32)(void *ctx, uint32_t off, uint32_t val);
    void (*delay_us)(void *ctx, unsigned us);
} EldenCamIfeIo;

typedef struct {
    uint64_t iova;          /* 256-byte aligned DMA address */
    uint32_t size;          /* Must be >= frame_bytes */
    uint32_t cookie;        /* Caller-defined buffer index/tag */
} EldenCamDmaBuf;

typedef struct {
    EldenCamDmaBuf buf;
    uint32_t sequence;
    uint64_t sof_ts;
    uint64_t eof_ts;
    bool error;
} EldenCamFrameDone;

typedef struct {
    uint8_t csiphy_id;      /* 0..5 (3=rear S5KJNS, 4=front GC08A8) */
    uint8_t rdi_index;      /* 0..3 (lite) or 0..4 (full); normally 0 */
    uint8_t num_data_lanes; /* 1..4 */
    uint16_t lane_assign;   /* Nibble-packed from EldenCsiphyLaneMap (0x3210 for 4 lanes) */
    uint8_t csi2_dt;        /* 0x2b (RAW10) */
    uint8_t virtual_channel;/* 0..31 (0 for TB322FC sensors) */
    uint32_t width;         /* Output width in pixels */
    uint32_t height;        /* Output height in lines */
    bool crop_enable;       /* Optional CSID H/V pixel & line crop */
    uint16_t crop_start_x;
    uint16_t crop_start_y;
} EldenCamIfeStreamCfg;

typedef struct {
    bool sof;
    bool eof;
    bool rup_done;
    bool buf_done;
    bool overflow;
    uint32_t top_status;
    uint32_t rx_status;
    uint32_t buf_done_status;
    uint32_t rdi_status;
    uint64_t sof_ts;
    uint64_t eof_ts;
} EldenCamIfeIrqEvent;

typedef struct {
    uint32_t rx_cfg0;
    uint32_t rx_cfg1;
    uint32_t rdi_cfg0;
    uint32_t rdi_ctrl;
    uint32_t top_irq_status;
    uint32_t rx_irq_status;
    uint32_t bd_irq_status;
    uint32_t rdi_irq_status;
    uint32_t wm_cfg;
    uint32_t wm_addr;
    uint32_t wm_frame_incr;
    uint32_t top_irq_seen;
    uint32_t rx_irq_seen;
    uint32_t bd_irq_seen;
    uint32_t rdi_irq_seen;
    uint32_t rup_count;
} EldenCamIfeDiag;

typedef struct {
    EldenCamIfeIo io;
    bool is_lite;
    uint32_t csid_hw_version;

    EldenCamIfeStreamCfg cfg;
    uint32_t stride;
    uint32_t frame_bytes;
    uint32_t rup_mask;
    uint32_t aup_mask;
    uint32_t lite_reg_update;

    /* Ping-pong active HW slots (active[0] = current frame, active[1] = next shadow slot). */
    EldenCamDmaBuf active[ELDEN_CAM_INIT_BUF_COUNT];
    uint8_t active_count;

    /* Pending input ring queue. */
    EldenCamDmaBuf pending[ELDEN_CAM_DMA_QUEUE_CAP];
    uint8_t pending_head;
    uint8_t pending_tail;
    uint8_t pending_count;

    /* Completed frame ring queue. */
    EldenCamFrameDone ready[ELDEN_CAM_DMA_QUEUE_CAP];
    uint8_t ready_head;
    uint8_t ready_tail;
    uint8_t ready_count;

    uint32_t sequence;
    uint32_t sof_count;
    uint32_t eof_count;
    uint32_t rup_count;
    uint32_t frames_done;
    uint32_t frames_error;
    uint32_t underruns;
    uint32_t overflows;
    uint32_t recoveries;
    uint32_t top_irq_seen;
    uint32_t rx_irq_seen;
    uint32_t bd_irq_seen;
    uint32_t rdi_irq_seen;
    bool frame_started;
    bool initialized;
    bool streaming;
} EldenCamIfeRdi;

typedef struct {
    uint64_t pixel_count;
    uint64_t nonzero_count;
    uint16_t min_val;
    uint16_t max_val;
    uint32_t mean_q8;       /* Mean pixel value * 256 (0..261888) */
    uint64_t variance_q8;   /* Variance * 256 (pure integer, 0 iff completely flat) */
} EldenCamBayerStats;

/* Persistent SMMU-isolated RDI0 DMA pool (3 slots: 2 active HW ping-pong + 1 CPU decode).
 * Pre-allocated once at boot using regular 4 KiB wired pages mapped contiguously into isolated
 * 32-bit SMMU IOVAs (zero vm_page_find_contiguous calls, 17 MiB unmapped guard holes after each
 * slot, zero idle camera hardware power draw). */
typedef struct {
    void *ctx;
    int (*alloc_slot)(void *ctx, uint32_t slot_index, uint32_t bytes, void **handle_out,
                      uint8_t **virt_out, uint64_t *iova_out);
    void (*free_slot)(void *ctx, uint32_t slot_index, void *handle);
    void (*prepare_zero_clean)(void *ctx, uint8_t *virt, uint32_t bytes);
} EldenCamDmaPoolOps;

typedef struct {
    void *handle;
    uint8_t *virt;
    uint64_t iova;
    uint32_t capacity;
    bool valid;
    bool in_use;
} EldenCamDmaPoolSlot;

typedef struct {
    EldenCamDmaPoolSlot slots[ELDEN_CAM_DMA_POOL_SLOTS];
    uint32_t slot_target_bytes;
    uint32_t alloc_calls;
    uint32_t reuse_hits;
    uint32_t fallback_allocs;
    uint32_t fallback_frees;
    bool initialized;
} EldenCamDmaPool;

typedef struct {
    void *handle[ELDEN_CAM_DMA_POOL_SLOTS];
    uint8_t *virt[ELDEN_CAM_DMA_POOL_SLOTS];
    EldenCamDmaBuf buf[ELDEN_CAM_DMA_POOL_SLOTS];
    bool ephemeral[ELDEN_CAM_DMA_POOL_SLOTS];
    uint8_t slot_index[ELDEN_CAM_DMA_POOL_SLOTS];
    uint8_t count;
    bool active;
} EldenCamDmaLease;

/* Pure geometry helpers: 16-byte aligned MIPI RAW10 packed stride & frame size. */
uint32_t elden_cam_raw10_stride(uint32_t width);
uint32_t elden_cam_raw10_frame_bytes(uint32_t width, uint32_t height);

/* Maximum single-slot RAW10 DMA byte size across all supported sensor modes (15,679,488 B). */
uint32_t elden_cam_dma_pool_max_frame_bytes(void);

/* Persistent DMA pool lifecycle: init -> boot reserve -> acquire/release across open/close -> destroy. */
void elden_cam_dma_pool_init(EldenCamDmaPool *pool, uint32_t slot_target_bytes);
int elden_cam_dma_pool_reserve(EldenCamDmaPool *pool, const EldenCamDmaPoolOps *ops);
int elden_cam_dma_pool_acquire(EldenCamDmaPool *pool, const EldenCamDmaPoolOps *ops,
                               uint32_t frame_bytes, EldenCamDmaLease *lease_out);
void elden_cam_dma_pool_release(EldenCamDmaPool *pool, const EldenCamDmaPoolOps *ops,
                                EldenCamDmaLease *lease);
void elden_cam_dma_pool_destroy(EldenCamDmaPool *pool, const EldenCamDmaPoolOps *ops);

/* Initialize CSID-980 + VFE-gen4 handle and perform CSID hardware reset (polls INFO_RST_DONE). */
int elden_cam_ife_init(EldenCamIfeRdi *ife, bool is_lite, const EldenCamIfeIo *io);

/* Reset CSID-980 block and wait for INFO_RST_DONE. */
int elden_cam_ife_reset_csid(EldenCamIfeRdi *ife);

/* Enqueue a 256-byte aligned DMA buffer (safe both before start and during streaming). */
int elden_cam_ife_queue_buf(EldenCamIfeRdi *ife, const EldenCamDmaBuf *buf);

/* Dequeue a completed frame (returns 0 if available, -11 EAGAIN if empty). */
int elden_cam_ife_dequeue_frame(EldenCamIfeRdi *ife, EldenCamFrameDone *out);

/* Configure CSID RX/RDI + VFE-gen4 Write Master, prime 2 ping-pong buffers, and start capture. */
int elden_cam_ife_start(EldenCamIfeRdi *ife, const EldenCamIfeStreamCfg *cfg);

/* Poll/handle CSID-980 interrupts: decodes SOF/EOF/RUP/BUF_DONE/overflow and rotates ping-pong DMA. */
int elden_cam_ife_poll_irq(EldenCamIfeRdi *ife, EldenCamIfeIrqEvent *ev_out);

/* Recover from CSID/IFE overflow or epoch violation: stop -> reset CSID -> re-prime -> restart. */
int elden_cam_ife_recover_overflow(EldenCamIfeRdi *ife);

/* Clean stream teardown: stop RDI + WM, mask & clear IRQs, drain queues. */
int elden_cam_ife_stop(EldenCamIfeRdi *ife);

/* Read-only diagnostic snapshot of CSID-980 RX/RDI/IRQ + VFE-gen4 WM registers & seen IRQs. */
int elden_cam_ife_read_diag(const EldenCamIfeRdi *ife, EldenCamIfeDiag *out);

/* Pure integer MIPI CSI-2 RAW10 (4 pixels / 5 bytes) line packer & unpacker. */
int elden_cam_raw10_pack_line(const uint16_t *in_px, uint8_t *out_mipi, uint32_t width);
int elden_cam_raw10_unpack_line(const uint8_t *in_mipi, uint16_t *out_px, uint32_t width);

/* Pure integer Bayer statistics (min, max, mean, variance, non-zero pixel count) directly on RAW10. */
int elden_cam_raw10_bayer_stats(const uint8_t *raw10, uint32_t width, uint32_t height,
                                uint32_t raw_stride, EldenCamBayerStats *out);

/* Pure integer MIPI RAW10 -> 2x2 bilinear Bayer (GRBG/RGGB/GBRG/BGGR) -> BT.601/BT.709 NV12.
 * Zero FP, zero SIMD, zero heap allocation; requires even width >= 4, even height >= 4. */
int elden_cam_raw10_to_nv12(const uint8_t *raw10, uint32_t width, uint32_t height,
                            uint32_t raw_stride, enum EldenCamBayerOrder bayer,
                            enum EldenCamColorMatrix matrix, uint16_t black_level,
                            uint8_t *nv12_y, uint32_t y_stride,
                            uint8_t *nv12_uv, uint32_t uv_stride);

typedef struct {
    uint32_t bayer_min;
    uint32_t bayer_max;
    uint32_t mean_g;          /* Unweighted frame mean G (10-bit 0..1023) */
    uint32_t weighted_mean_g; /* Center-50% 3x weighted mean G (10-bit 0..1023) */
    uint32_t clip_permille;   /* Pixels with max(R,G,B) > 960 DN, in 1/1000ths (20 = 2.0%) */
} EldenCamRaw2x2Stats;

typedef struct {
    uint32_t next_exp;
    uint32_t next_gain;
    bool     changed;
} EldenCamAeResult;

/* Pure-integer 2x2 full-FOV MIPI RAW10 -> packed R10G10B10 downsampler
 * (4080x3072 -> 2040x1536 rear SGRBG10; 3264x2448 -> 1632x1224 front SRGGB10).
 * Computes min/max/mean G, center-50% 3x weighted mean, and >960 DN clip permille in one pass.
 * Zero FP/SIMD, zero heap allocation; requires (src_w & 3) == 0, (src_h & 1) == 0. */
int elden_cam_raw10_to_rgb10_2x2(const uint8_t *raw10, uint32_t src_w, uint32_t src_h,
                                 uint32_t raw_stride, enum EldenCamBayerOrder bayer,
                                 uint32_t *dst_rgb10, EldenCamRaw2x2Stats *stats_out);

/* Pure-integer anti-flicker (50/60/0 Hz) + center-weighted + highlight-clip-guard AE step.
 * Snaps exp_lines > 1 half-period (10.0 ms @ 50 Hz; 8.333 ms @ 60 Hz) to integer multiples
 * while compensating residual exposure via sensor analog gain. */
EldenCamAeResult elden_cam_ae_compute_next(const EldenCamModeDesc *mode,
                                           uint32_t weighted_mean10,
                                           uint32_t clip_permille,
                                           uint32_t flicker_hz,
                                           uint32_t cur_exp,
                                           uint32_t cur_gain);

#ifdef __cplusplus
}
#endif

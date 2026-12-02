/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750 Iris VPU v3.5 (qcom,sm8750-iris / vpu35) registers, SMMU geometry,
 * and HFI Gen2 wire definitions for Elden (TB322FC) iPadOS 27.2.1 (24B156). */
#ifndef ELDEN_IRIS_REGS_H
#define ELDEN_IRIS_REGS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Physical MMIO windows (sm8750.dtsi) */
#define ELDEN_IRIS_GCC_VIDEO_BASE   0x00132000ULL
#define ELDEN_IRIS_GCC_VIDEO_SIZE   0x00001000ULL
#define ELDEN_IRIS_VIDEOCC_BASE     0x0aaf0000ULL
#define ELDEN_IRIS_VIDEOCC_SIZE     0x00010000ULL
#define ELDEN_IRIS_MMIO_BASE        0x0aa00000ULL
#define ELDEN_IRIS_MMIO_SIZE        0x000f0000ULL
#define ELDEN_IRIS_APPS_SMMU_BASE   0x15000000ULL
#define ELDEN_IRIS_APPS_SMMU_SIZE   0x00100000ULL
#define ELDEN_IRIS_RSC_DRV2_BASE    0x16520000ULL
#define ELDEN_IRIS_RSC_DRV2_SIZE    0x00010000ULL
#define ELDEN_IRIS_CMD_DB_BASE      0x81c60000ULL
#define ELDEN_IRIS_CMD_DB_SIZE      0x00020000ULL

/* Reserved carveout video@9c300000 (excluded from XNU RAM map in elden-firmware-memory.dts) */
#define ELDEN_IRIS_FW_PA            0x9c300000ULL
#define ELDEN_IRIS_FW_SIZE          0x00800000ULL

/* TrustZone SCM PAS & Video VAR protection */
#define ELDEN_IRIS_PAS_ID           9u
#define ELDEN_IRIS_SCM_PAS_SHUTDOWN 0x42000206u
#define ELDEN_IRIS_SCM_MP_VIDEO_VAR 0x42000c08u
#define ELDEN_IRIS_CP_START         0x00000000ULL
#define ELDEN_IRIS_CP_SIZE          0x25800000ULL
#define ELDEN_IRIS_CP_NONPIX_START  0x01000000ULL
#define ELDEN_IRIS_CP_NONPIX_SIZE   0x24800000ULL

/* APPS SMMU stream IDs and Stage-1 IOVA geometry */
#define ELDEN_IRIS_SID_NON_PIXEL    0x1940u
#define ELDEN_IRIS_SID_PIXEL        0x1947u
#define ELDEN_IRIS_IOVA_MIN         0x25800000ULL
#define ELDEN_IRIS_IOVA_MAX         0xe0000000ULL
#define ELDEN_IRIS_UC_IOVA          0x30000000ULL
#define ELDEN_IRIS_UC_REGION_SIZE   0x00400000u  /* 4 MiB aligned UC region */
#define ELDEN_IRIS_QTBL_BYTES       0x00301000u  /* 456 B header + 3 x 1 MiB rings, 4 KiB aligned */
#define ELDEN_IRIS_SFR_OFFSET       0x00301000u  /* Inside UC region */
#define ELDEN_IRIS_SFR_BYTES        0x00001000u
#define ELDEN_IRIS_UC_ALLOC_BYTES   (ELDEN_IRIS_QTBL_BYTES + ELDEN_IRIS_SFR_BYTES) /* 0x302000 */

/* Dynamic CB8 Stage-1 IOVA arenas under L1[1] (1 GiB int) + L1[2] (1 GiB out):
 *   L1[1] 0x40000000..0x7fffffff: 1 GiB internal/bitstream/DPB (fits 3+ concurrent 4K10 AV1 sessions)
 *   L1[2] 0x80000000..0xbfffffff: 32 x 32 MiB zero-copy output slots (fits 4K P010 = 23.9..27.0 MiB)
 * Entire range [0x40000000, 0xc0000000) stays strictly within SM8750 Iris IOVA [0x25800000, 0xe0000000). */
#define ELDEN_IRIS_DYN_IOVA_BASE    0x40000000ULL
#define ELDEN_IRIS_INT_IOVA_BASE    0x40000000ULL
#define ELDEN_IRIS_INT_IOVA_SIZE    0x40000000ULL /* 1 GiB internal/bitstream/DPB */
#define ELDEN_IRIS_INT_GRANULE      0x00010000ULL /* 64 KiB allocation granularity */
#define ELDEN_IRIS_INT_CHUNKS       (ELDEN_IRIS_INT_IOVA_SIZE / ELDEN_IRIS_INT_GRANULE) /* 16384 */
#define ELDEN_IRIS_OUT_IOVA_BASE    0x80000000ULL
#define ELDEN_IRIS_OUT_SLOT_SIZE    0x02000000ULL /* 32 MiB per dynamic IOSurface slot (4K P010 = 23.9 MiB) */
#define ELDEN_IRIS_OUT_SLOTS_MAX    32u           /* 1 GiB -> 0x80000000..0xbfffffff */
#define ELDEN_IRIS_OUT_SLOTS_FALLBACK 16u         /* 512 MiB fallback if 4 MiB dyn PT pool OOM */
/* 4K L3 leaf PTE: UXN|PXN (54:53) | nG (11) | AF (10) | SH=3 ISH (9:8) | AP[1]=1 RW (6) | NC Attr0 | Page(3) */
#define ELDEN_IRIS_LEAF_PTE_NC      0x0060000000000f43ULL

/* GIC SPI 174 -> INTID 206 (level-high) */
#define ELDEN_IRIS_GIC_INTID        206u

/* GCC video page offsets (relative to 0x00132000 = GCC + 0x32000) */
#define IRIS_GCC_VIDEO_BCR          0x000u
#define IRIS_GCC_VIDEO_AHB_CLK      0x004u
#define IRIS_GCC_VIDEO_AXI0_CLK     0x018u
#define IRIS_GCC_VIDEO_AXI1_CLK     0x028u
#define IRIS_GCC_VIDEO_XO_CLK       0x038u

/* VIDEOCC offsets (relative to 0x0aaf0000) */
#define IRIS_VCC_PLL0_MODE          0x0000u
#define IRIS_VCC_PLL0_OPMODE        0x0004u
#define IRIS_VCC_PLL0_L_VAL         0x0010u
#define IRIS_VCC_PLL0_ALPHA_VAL     0x0014u
#define IRIS_VCC_PLL0_USER_CTL      0x0018u
#define IRIS_VCC_PLL0_USER_CTL_U    0x001cu
#define IRIS_VCC_PLL0_CONFIG_CTL    0x0020u
#define IRIS_VCC_PLL0_CONFIG_CTL_U  0x0024u
#define IRIS_VCC_PLL0_CONFIG_CTL_U1 0x0028u

#define IRIS_VCC_MVS0_CMD_RCGR      0x8000u
#define IRIS_VCC_MVS0_CFG_RCGR      0x8004u
#define IRIS_VCC_MVS0C_BCR          0x8030u
#define IRIS_VCC_MVS0C_GDSCR        0x8034u
#define IRIS_VCC_MVS0C_CFG_GDSCR    0x8038u
#define IRIS_VCC_MVS0C_TUNE_REG     0x8040u
#define IRIS_VCC_MVS0C_CLK          0x804cu
#define IRIS_VCC_MVS0C_FREERUN_CLK  0x805cu
#define IRIS_VCC_MVS0_BCR           0x8064u
#define IRIS_VCC_MVS0_GDSCR         0x8068u
#define IRIS_VCC_MVS0_CFG_GDSCR     0x806cu
#define IRIS_VCC_MVS0_TUNE_REG      0x8074u
#define IRIS_VCC_MVS0_CLK           0x807cu
#define IRIS_VCC_MVS0_FREERUN_CLK   0x808cu
#define IRIS_VCC_MVS0_FREERUN_MEM   0x8090u
#define IRIS_VCC_AHB_CLK            0x80a4u
#define IRIS_VCC_XO_CLK             0x80d4u
#define IRIS_VCC_SLEEP_CLK          0x80f8u
#define IRIS_VCC_TUNE_9F24          0x9f24u

/* Iris VPU35 MMIO offsets (relative to 0x0aa00000) */
#define IRIS_VCODEC_SS_IDLE_0       0x00070u
#define IRIS_VCODEC_SS_IDLE_BIT     0x00400000u
#define IRIS_NUM_VPP_PIPES          4u
#define IRIS_CPU_CS_A2HSOFTINTCLR   0xa001cu
#define IRIS_CTRL_INIT              0xa0048u
#define IRIS_CTRL_STATUS            0xa004cu
#define IRIS_CTRL_STATUS_PC_READY   0x00000100u
#define IRIS_CTRL_STATUS_IDLE_BIT   (1u << 30)
#define IRIS_QTBL_INFO              0xa0050u
#define IRIS_QTBL_ADDR              0xa0054u
#define IRIS_CPU_CS_SCIACMDARG3     0xa0058u
#define IRIS_SFR_ADDR               0xa005cu
#define IRIS_UC_REGION_ADDR         0xa0064u
#define IRIS_UC_REGION_SIZE         0xa0068u
#define IRIS_CPU_CS_H2XSOFTINTEN    0xa0148u
#define IRIS_CPU_IC_SOFTINT         0xa0150u
#define IRIS_CPU_CS_AHB_SYNC_RESET  0xa0160u
#define IRIS_BRIDGE_SW_RESET        (1u << 0)
#define IRIS_BRIDGE_HW_RESET_DIS    (1u << 1)
#define IRIS_CPU_CS_X2RPMH          0xa0168u
#define IRIS_X2RPMH_MSK_TENSILICA   (1u << 0)
#define IRIS_X2RPMH_MSK_CORE_PWR_ON (1u << 1)

#define IRIS_WRAPPER_INTR_STATUS    0xb000cu
#define IRIS_WRAPPER_INTR_MASK      0xb0010u
#define IRIS_WRAPPER_DBG_LPI_CTRL   0xb0054u
#define IRIS_WRAPPER_DBG_LPI_STAT   0xb0058u
#define IRIS_WRAPPER_CPU_LPI_CTRL   0xb005cu
#define IRIS_WRAPPER_CPU_LPI_STAT   0xb0060u
#define IRIS_WRAPPER_SPARE_0        0xb0078u
#define IRIS_WRAPPER_CORE_PWR_STAT  0xb0080u
#define IRIS_WRAPPER_CORE_CLK_CFG   0xb0088u
#define IRIS_WRAPPER_TZ_CPU_STATUS  0xc0010u

#define IRIS_AON_MVP_LPI_CTRL       0xe0000u
#define IRIS_AON_MVP_LPI_STAT       0xe0004u
#define IRIS_AON_CTL_LPI_CTRL       0xe002cu
#define IRIS_AON_CTL_LPI_STAT       0xe0030u
#define IRIS_NOC_LPI_REQ_DOWN       (1u << 0)
#define IRIS_NOC_LPI_DONE           (1u << 0)
#define IRIS_NOC_LPI_DENY           (1u << 1)
#define IRIS_NOC_LPI_ACTIVE         (1u << 2)

#define IRIS_INTR_A2H               (1u << 2)
#define IRIS_INTR_A2HWD             (1u << 3)
#define IRIS_CTRL_STATUS_ERR_MASK   0x000000feu
#define IRIS_CTRL_STATUS_ERR_UC     0x00000004u
#define IRIS_VIDEO_ARCH_LX          1u

/* HFI Gen2 Queue Table & Packet definitions */
#define IRIS_HFI_NUM_QUEUES         3u
#define IRIS_HFI_Q_CMD              0u
#define IRIS_HFI_Q_MSG              1u
#define IRIS_HFI_Q_DBG              2u
#define IRIS_HFI_QUEUE_BYTES        0x00100000u  /* 1 MiB per ring */
#define IRIS_HFI_QUEUE_DWORDS       (IRIS_HFI_QUEUE_BYTES / 4u)
#define IRIS_HFI_QHDR_TYPE_DFLT     0x0101u
#define IRIS_HFI_CORE_PKT_MAX       4096u

/* HFI Gen2 command & property IDs (verified from Linux iris_hfi_gen2_defines.h) */
#define IRIS_HFI_CMD_BEGIN          0x01000000u
#define IRIS_HFI_CMD_INIT           0x01000001u
#define IRIS_HFI_CMD_POWER_COLLAPSE 0x01000002u
#define IRIS_HFI_CMD_OPEN           0x01000003u
#define IRIS_HFI_CMD_CLOSE          0x01000004u
#define IRIS_HFI_CMD_START          0x01000005u
#define IRIS_HFI_CMD_STOP           0x01000006u
#define IRIS_HFI_CMD_DRAIN          0x01000007u
#define IRIS_HFI_CMD_RESUME         0x01000008u
#define IRIS_HFI_CMD_BUFFER         0x01000009u
#define IRIS_HFI_CMD_SUBSCRIBE_MODE 0x0100000bu
#define IRIS_HFI_CMD_SETTINGS_CHANGE 0x0100000cu
#define IRIS_HFI_CMD_PAUSE          0x01000011u
#define IRIS_HFI_CMD_END            0x01ffffffu

#define IRIS_HFI_PROP_BEGIN         0x03000000u
#define IRIS_HFI_PROP_IMAGE_VERSION 0x03000001u
#define IRIS_HFI_PROP_INTRA_PC      0x03000002u
#define IRIS_HFI_PROP_UBWC_CHANNELS 0x03000003u
#define IRIS_HFI_PROP_UBWC_MAL      0x03000004u
#define IRIS_HFI_PROP_UBWC_HBB      0x03000005u
#define IRIS_HFI_PROP_UBWC_SWZL_L1  0x03000006u
#define IRIS_HFI_PROP_UBWC_SWZL_L2  0x03000007u
#define IRIS_HFI_PROP_UBWC_SWZL_L3  0x03000008u
#define IRIS_HFI_PROP_UBWC_SPREAD   0x03000009u
#define IRIS_HFI_PROP_DEBUG_LOG_LEVEL 0x0300000bu

/* Session properties (iris_hfi_gen2_defines.h) */
#define IRIS_HFI_PROP_CODEC               0x03000100u
#define IRIS_HFI_PROP_COLOR_FORMAT        0x03000101u
#define IRIS_HFI_PROP_BITSTREAM_RES       0x03000103u
#define IRIS_HFI_PROP_LINEAR_STRIDE_SCAN  0x03000104u
#define IRIS_HFI_PROP_CROP_OFFSETS        0x03000105u
#define IRIS_HFI_PROP_PROFILE             0x03000107u
#define IRIS_HFI_PROP_LEVEL               0x03000108u
#define IRIS_HFI_PROP_TIER                0x03000109u
#define IRIS_HFI_PROP_STAGE               0x0300010au
#define IRIS_HFI_PROP_PIPE                0x0300010bu
#define IRIS_HFI_PROP_FRAME_RATE          0x0300010cu
#define IRIS_HFI_PROP_BIT_DEPTH           0x0300010fu
#define IRIS_HFI_PROP_CODED_FRAMES        0x03000120u
#define IRIS_HFI_PROP_CABAC_SESSION       0x03000121u
#define IRIS_HFI_PROP_BUF_HOST_MAX_COUNT  0x03000123u
#define IRIS_HFI_PROP_BUF_FW_MIN_OUT_CNT  0x03000124u
#define IRIS_HFI_PROP_PIC_ORDER_CNT_TYPE  0x03000128u
#define IRIS_HFI_PROP_RATE_CONTROL        0x0300012au
#define IRIS_HFI_PROP_TIME_DELTA_RC       0x0300012bu
#define IRIS_HFI_PROP_CONTENT_ADAPTIVE_CODING 0x0300012cu
#define IRIS_HFI_PROP_BITRATE_BOOST       0x0300012du
#define IRIS_HFI_PROP_QP_PACKED           0x0300012eu
#define IRIS_HFI_PROP_MIN_QP_PACKED       0x0300012fu
#define IRIS_HFI_PROP_MAX_QP_PACKED       0x03000130u
#define IRIS_HFI_PROP_TOTAL_BITRATE       0x0300013bu
#define IRIS_HFI_PROP_REQ_SYNC_FRAME      0x03000145u
#define IRIS_HFI_PROP_MAX_GOP_FRAMES      0x03000146u
#define IRIS_HFI_PROP_MAX_B_FRAMES        0x03000147u
#define IRIS_HFI_PROP_SEQ_HEADER_MODE     0x03000149u
#define IRIS_HFI_PROP_SIGNAL_COLOR_INFO   0x03000155u
#define IRIS_HFI_PROP_DECODE_ORDER_OUTPUT 0x0300015bu
#define IRIS_HFI_PROP_PICTURE_TYPE        0x03000162u
#define IRIS_HFI_PROP_DEC_DEFAULT_HEADER  0x03000168u
#define IRIS_HFI_PROP_DEC_START_RAP       0x03000169u
#define IRIS_HFI_PROP_NO_OUTPUT           0x0300016au
#define IRIS_HFI_PROP_WORST_COMP_RATIO    0x03000174u
#define IRIS_HFI_PROP_WORST_COMPLEXITY    0x03000175u
#define IRIS_HFI_PROP_VBV_DELAY           0x03000176u
#define IRIS_HFI_PROP_RAW_RESOLUTION      0x03000178u
#define IRIS_HFI_PROP_TOTAL_PEAK_BITRATE  0x0300017cu
#define IRIS_HFI_PROP_MAINTAIN_MIN_QUALITY 0x0300017du
#define IRIS_HFI_PROP_AV1_FILM_GRAIN      0x03000180u
#define IRIS_HFI_PROP_AV1_SUPER_BLOCK     0x03000181u
#define IRIS_HFI_PROP_AV1_OP_POINT        0x03000182u
#define IRIS_HFI_PROP_OPB_ENABLE          0x03000184u
#define IRIS_HFI_PROP_AV1_TILE_ROWS_COLS  0x03000187u
#define IRIS_HFI_PROP_AV1_DRAP_CONFIG     0x03000189u
#define IRIS_HFI_PROP_UBWC_STRIDE_SCAN    0x03000190u
#define IRIS_HFI_PROP_COMV_BUFFER_COUNT   0x03000193u
#define IRIS_HFI_PROP_AV1_UNIFORM_TILES   0x03000197u
#define IRIS_HFI_PROP_END                 0x03ffffffu

#define IRIS_HFI_SESS_ERR_BEGIN     0x04000000u
#define IRIS_HFI_SESS_ERR_END       0x04ffffffu

#define IRIS_HFI_SYS_ERROR_BASE     0x05000000u
#define IRIS_HFI_SYS_ERROR_WD       0x05000001u
#define IRIS_HFI_SYS_ERROR_END      0x05ffffffu

#define IRIS_HFI_INFO_BEGIN         0x06000000u
#define IRIS_HFI_INFO_DATA_CORRUPT  0x06000002u
#define IRIS_HFI_INFO_BUF_OVERFLOW  0x06000004u
#define IRIS_HFI_INFO_DRAIN_LAST    0x06000006u
#define IRIS_HFI_INFO_PSC_LAST      0x06000007u
#define IRIS_HFI_INFO_END           0x06ffffffu

/* Subscribe modes, codec enums, color formats, bit depths */
#define IRIS_HFI_MODE_PSC           0x00000001u
#define IRIS_HFI_MODE_PROPERTY      0x00000002u
#define IRIS_HFI_CODEC_DEC_AVC      1u
#define IRIS_HFI_CODEC_ENC_AVC      2u
#define IRIS_HFI_CODEC_DEC_HEVC     3u
#define IRIS_HFI_CODEC_ENC_HEVC     4u
#define IRIS_HFI_CODEC_DEC_VP9      5u
#define IRIS_HFI_CODEC_DEC_AV1      7u
#define IRIS_HFI_COLOR_FMT_NV12     1u
#define IRIS_HFI_COLOR_FMT_NV12_UBWC 2u
#define IRIS_HFI_COLOR_FMT_P010     3u
#define IRIS_HFI_COLOR_FMT_TP10_UBWC 4u
#define IRIS_HFI_BIT_DEPTH_8        0x00080008u
#define IRIS_HFI_BIT_DEPTH_10       0x000a000au
#define IRIS_HFI_CODED_PROGRESSIVE  0x00000001u

/* HFI buffer types */
#define IRIS_HFI_BUF_BITSTREAM      0x01u
#define IRIS_HFI_BUF_RAW            0x02u
#define IRIS_HFI_BUF_PARTIAL        0x05u
#define IRIS_HFI_BUF_DPB            0x06u
#define IRIS_HFI_BUF_BIN            0x07u
#define IRIS_HFI_BUF_LINE           0x08u
#define IRIS_HFI_BUF_ARP            0x09u
#define IRIS_HFI_BUF_COMV           0x0au
#define IRIS_HFI_BUF_NON_COMV       0x0bu
#define IRIS_HFI_BUF_PERSIST        0x0cu
#define IRIS_HFI_BUF_VPSS           0x0du

/* HFI buffer flags */
#define IRIS_HFI_BUF_HOST_RELEASE       0x00000001u
#define IRIS_HFI_BUF_HOST_CODEC_CONFIG  0x00000100u
#define IRIS_HFI_BUF_HOST_CB_NON_SECURE 0x00000200u
#define IRIS_HFI_BUF_FW_RELEASE_DONE    0x00000001u
#define IRIS_HFI_BUF_FW_LAST            0x10000000u
#define IRIS_HFI_BUF_FW_PSC_LAST        0x20000000u

/* HFI packet flags (iris_hfi_common.h / iris_hfi_gen2_defines.h) */
#define IRIS_HFI_HOST_INTR_REQ      0x00000001u
#define IRIS_HFI_HOST_RESP_REQ      0x00000002u
#define IRIS_HFI_HOST_NON_DISC      0x00000004u
#define IRIS_HFI_HOST_GET_PROP      0x00000008u

#define IRIS_HFI_FW_SUCCESS         0x00000001u
#define IRIS_HFI_FW_INFO            0x00000002u
#define IRIS_HFI_FW_SESS_ERROR      0x00000004u
#define IRIS_HFI_FW_SYS_ERROR       0x00000008u

/* HFI payload types (iris_hfi_common.h) */
#define IRIS_HFI_PAYLOAD_NONE       0x00u
#define IRIS_HFI_PAYLOAD_U32        0x01u
#define IRIS_HFI_PAYLOAD_STRUCTURE  0x05u
#define IRIS_HFI_PAYLOAD_BLOB       0x06u
#define IRIS_HFI_PAYLOAD_STRING     0x07u
#define IRIS_HFI_PAYLOAD_Q16        0x08u
#define IRIS_HFI_PAYLOAD_U32_ENUM   0x09u
#define IRIS_HFI_PAYLOAD_32_PACKED  0x0au
#define IRIS_HFI_PAYLOAD_U32_ARRAY  0x0bu
#define IRIS_HFI_PAYLOAD_64_PACKED  0x0du

/* HFI port IDs */
#define IRIS_HFI_PORT_NONE          0u
#define IRIS_HFI_PORT_BITSTREAM     1u
#define IRIS_HFI_PORT_RAW           2u

typedef struct IrisHfiQueueHeader {
    uint32_t status;
    uint32_t start_addr;
    uint16_t queue_type;
    uint16_t header_type;
    uint32_t q_size;
    uint32_t pkt_size;
    uint32_t pkt_drop_cnt;
    uint32_t rx_wm;
    uint32_t tx_wm;
    uint32_t rx_req;
    uint32_t tx_req;
    uint32_t rx_irq_status;
    uint32_t tx_irq_status;
    uint32_t read_idx;
    uint32_t write_idx;
} IrisHfiQueueHeader;

typedef struct IrisHfiQueueTableHeader {
    uint32_t version;
    uint32_t size;
    uint32_t qhdr0_offset;
    uint32_t qhdr_size;
    uint32_t num_q;
    uint32_t num_active_q;
    uint64_t device_addr;
    char     name[256];
    IrisHfiQueueHeader q_hdr[IRIS_HFI_NUM_QUEUES];
} IrisHfiQueueTableHeader;

typedef struct IrisHfiHeader {
    uint32_t size;
    uint32_t session_id;
    uint32_t header_id;
    uint32_t reserved[4];
    uint32_t num_packets;
} IrisHfiHeader;

typedef struct IrisHfiPacket {
    uint32_t size;
    uint32_t type;
    uint32_t flags;
    uint32_t payload_info;
    uint32_t port;
    uint32_t packet_id;
    uint32_t reserved[2];
} IrisHfiPacket;

typedef struct IrisHfiDebugHeader {
    uint32_t size;
    uint32_t debug_level;
    uint32_t reserved[2];
} IrisHfiDebugHeader;

typedef struct IrisHfiBuffer {
    uint32_t type;
    uint32_t index;
    uint64_t base_address;
    uint32_t addr_offset;
    uint32_t buffer_size;
    uint32_t data_offset;
    uint32_t data_size;
    uint64_t timestamp;
    uint32_t flags;
    uint32_t reserved[5];
} IrisHfiBuffer;

#ifdef __cplusplus
static_assert(sizeof(IrisHfiQueueHeader) == 56u, "IrisHfiQueueHeader must be 56 bytes");
static_assert(sizeof(IrisHfiQueueTableHeader) == 456u, "IrisHfiQueueTableHeader must be 456 bytes");
static_assert(sizeof(IrisHfiHeader) == 32u, "IrisHfiHeader must be 32 bytes");
static_assert(sizeof(IrisHfiPacket) == 32u, "IrisHfiPacket must be 32 bytes");
static_assert(sizeof(IrisHfiDebugHeader) == 16u, "IrisHfiDebugHeader must be 16 bytes");
static_assert(sizeof(IrisHfiBuffer) == 64u, "IrisHfiBuffer must be 64 bytes");
static_assert(ELDEN_IRIS_OUT_SLOT_SIZE >= (24ULL << 20), "OUT_SLOT_SIZE must fit 4K P010 (23.9 MiB)");
static_assert(ELDEN_IRIS_INT_IOVA_BASE + ELDEN_IRIS_INT_IOVA_SIZE == ELDEN_IRIS_OUT_IOVA_BASE,
              "Dynamic INT and OUT IOVA arenas must be contiguous");
static_assert(ELDEN_IRIS_OUT_IOVA_BASE + (uint64_t)ELDEN_IRIS_OUT_SLOTS_MAX * ELDEN_IRIS_OUT_SLOT_SIZE <= ELDEN_IRIS_IOVA_MAX,
              "Dynamic OUT IOVA arena must stay within ELDEN_IRIS_IOVA_MAX");
#else
_Static_assert(sizeof(IrisHfiQueueHeader) == 56u, "IrisHfiQueueHeader must be 56 bytes");
_Static_assert(sizeof(IrisHfiQueueTableHeader) == 456u, "IrisHfiQueueTableHeader must be 456 bytes");
_Static_assert(sizeof(IrisHfiHeader) == 32u, "IrisHfiHeader must be 32 bytes");
_Static_assert(sizeof(IrisHfiPacket) == 32u, "IrisHfiPacket must be 32 bytes");
_Static_assert(sizeof(IrisHfiDebugHeader) == 16u, "IrisHfiDebugHeader must be 16 bytes");
_Static_assert(sizeof(IrisHfiBuffer) == 64u, "IrisHfiBuffer must be 64 bytes");
_Static_assert(ELDEN_IRIS_OUT_SLOT_SIZE >= (24ULL << 20), "OUT_SLOT_SIZE must fit 4K P010 (23.9 MiB)");
_Static_assert(ELDEN_IRIS_INT_IOVA_BASE + ELDEN_IRIS_INT_IOVA_SIZE == ELDEN_IRIS_OUT_IOVA_BASE,
               "Dynamic INT and OUT IOVA arenas must be contiguous");
_Static_assert(ELDEN_IRIS_OUT_IOVA_BASE + (uint64_t)ELDEN_IRIS_OUT_SLOTS_MAX * ELDEN_IRIS_OUT_SLOT_SIZE <= ELDEN_IRIS_IOVA_MAX,
               "Dynamic OUT IOVA arena must stay within ELDEN_IRIS_IOVA_MAX");
#endif

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_IRIS_REGS_H */

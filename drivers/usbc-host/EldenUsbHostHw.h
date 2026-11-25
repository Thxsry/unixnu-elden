/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C Host OTG (DWC3 + xHCI + GPIO 29 Mux + PTN3222DUK) Phase 1 HW layer.
 *
 * Pure freestanding C11 (-mgeneral-regs-only):
 *   - Zero heap allocations
 *   - Zero static mutable globals
 *   - Strictly bounded polls on every hardware wait loop
 *
 * Verified TB322FC hardware topology (sm8750.dtsi, sm8750-lenovo-elden.dts, gcc-sm8750.c,
 * pinctrl-sm8750.c, EldenUsbResources.h, EldenUsbRepeater.inc, Root-390/405/418):
 *   - Single DWC_usb31 core @ 0x0a600000 (len 0xe000): xHCI +0x0000..0x7fff, DWC3 globals +0xc100.
 *   - QSCRATCH @ 0x0a6f8800 (page 0x0a6f8000 + 0x800, len 0x100).
 *   - GCC @ 0x00100000 (len 0x60000):
 *       USB30_PRIM @ +0x39000 (BCR +0x00, GDSCR +0x04, MASTER +0x18, MOCK_UTMI +0x28,
 *                              SLEEP +0x2c, PHY_AUX +0x64, PHY_COM_AUX +0x68, PHY_PIPE +0x6c,
 *                              CFG_NOC +0x8c, AGGRE_AXI +0x90).
 *       QUPv3 Wrap1 SE5 (i2c5): vote GCC+0x52008 BIT(27) + Wrap1 common BIT(18..21),
 *                               halt 0x18508, RCG 0x18518/0x1851c, serialized via shared weak
 *                               sm8750_gcc_vote_owner (tag 'USBH' 0x55534248).
 *   - TLMM GPIO 29 @ 0x0f11d000 (2:1 HS port mux, pull-down):
 *       0 = Long-Edge  (connector@0 / C1 / landscape side: USB 3.2 Gen2x1 + HS + DP Alt-Mode)
 *       1 = Short-Edge (connector@1 / C2 / portrait bottom: USB 2.0 HS only)
 *   - NXP PTN3222DUK eUSB2 repeater @ I2C5 0x4f (qupv3_se5_i2c @ 0x00a94000, GPIO 52 SDA / 53 SCL
 *     func 1 = qup1_se5, GIC_SPI 358 masked in poll mode):
 *       ID bytes @ reg 0x14..0x16 = { 0x22, 0x32, 0x11 }
 *       Long-edge C1 tuning overrides: 0x06=0x40, 0x07=0x22, 0x08=0x65, 0x0a=0x03.
 */
#ifndef ELDEN_USB_HOST_HW_H
#define ELDEN_USB_HOST_HW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- Physical MMIO addresses & window sizes ---------------- */
#define ELDEN_USBH_DWC3_PA              0x0a600000ULL
#define ELDEN_USBH_DWC3_BYTES           0x0000e000u
#define ELDEN_USBH_XHCI_BYTES           0x00008000u

#define ELDEN_USBH_QSCRATCH_PAGE_PA     0x0a6f8000ULL
#define ELDEN_USBH_QSCRATCH_PAGE_OFF    0x00000800u
#define ELDEN_USBH_QSCRATCH_PA          (ELDEN_USBH_QSCRATCH_PAGE_PA + ELDEN_USBH_QSCRATCH_PAGE_OFF)
#define ELDEN_USBH_QSCRATCH_BYTES       0x00000100u

#define ELDEN_USBH_GCC_PA               0x00100000ULL
#define ELDEN_USBH_GCC_BYTES            0x00060000u

#define ELDEN_USBH_TLMM_PA              0x0f100000ULL
#define ELDEN_USBH_GPIO_STRIDE          0x00001000u
#define ELDEN_USBH_GPIO_MUX             29u  /* 2:1 HS port mux: 0=Long-Edge, 1=Short-Edge */
#define ELDEN_USBH_GPIO_I2C5_SDA        52u  /* func 1 = qup1_se5 */
#define ELDEN_USBH_GPIO_I2C5_SCL        53u  /* func 1 = qup1_se5 */
#define ELDEN_USBH_TLMM_MUX_PA          (ELDEN_USBH_TLMM_PA + (uint64_t)ELDEN_USBH_GPIO_MUX * ELDEN_USBH_GPIO_STRIDE)
#define ELDEN_USBH_TLMM_I2C5_SDA_PA     (ELDEN_USBH_TLMM_PA + (uint64_t)ELDEN_USBH_GPIO_I2C5_SDA * ELDEN_USBH_GPIO_STRIDE)
#define ELDEN_USBH_TLMM_I2C5_SCL_PA     (ELDEN_USBH_TLMM_PA + (uint64_t)ELDEN_USBH_GPIO_I2C5_SCL * ELDEN_USBH_GPIO_STRIDE)

#define ELDEN_USBH_I2C5_SE_PA           0x00a94000ULL /* qupv3_se5_i2c */
#define ELDEN_USBH_I2C5_SE_BYTES        0x00004000u
#define ELDEN_USBH_PTN3222_I2C_ADDR     0x4fu

#define ELDEN_USBH_SMMU_PA              0x15000000ULL
#define ELDEN_USBH_SMMU_SID             0x40u
#define ELDEN_USBH_IRQ_CORE_SPI         133u
#define ELDEN_USBH_IRQ_CORE_INTID       165u

/* Shared GCC vote serialization tag: 'USBH' */
#define ELDEN_USBH_GCC_OWNER_TAG        0x55534248u

/* ---------------- GCC USB30_PRIM registers (offset from GCC 0x00100000) ---------------- */
#define ELDEN_USBH_GCC_USB30_BCR        0x39000u
#define ELDEN_USBH_GCC_USB30_GDSCR      0x39004u
#define ELDEN_USBH_GCC_USB30_MASTER     0x39018u
#define ELDEN_USBH_GCC_USB30_MOCK_UTMI  0x39028u
#define ELDEN_USBH_GCC_USB30_SLEEP      0x3902cu
#define ELDEN_USBH_GCC_USB30_PHY_AUX    0x39064u
#define ELDEN_USBH_GCC_USB30_PHY_COMAUX 0x39068u
#define ELDEN_USBH_GCC_USB30_PHY_PIPE   0x3906cu
#define ELDEN_USBH_GCC_USB30_CFG_NOC    0x3908cu
#define ELDEN_USBH_GCC_USB30_AGGRE_AXI  0x39090u

#define ELDEN_USBH_GDSCR_PWR_ON         (1u << 31)
#define ELDEN_USBH_GDSCR_SW_COLLAPSE    (1u << 0)
#define ELDEN_USBH_CBCR_CLK_OFF         (1u << 31)
#define ELDEN_USBH_CBCR_HW_CTL          (1u << 1)

/* ---------------- GCC QUPv3 Wrap1 SE5 (i2c5) registers (verified gcc-sm8750.c) ---------------- */
#define ELDEN_USBH_GCC_WRAP1_VOTE       0x52008u
#define ELDEN_USBH_GCC_WRAP1_S7_VOTE    0x52010u
#define ELDEN_USBH_GCC_WRAP1_S7_BIT     (1u << 16)
#define ELDEN_USBH_GCC_WRAP1_COMMON     ((1u << 18) | (1u << 19) | (1u << 20) | (1u << 21))
#define ELDEN_USBH_GCC_WRAP1_SE5_BIT    (1u << 27)
/* Wrap1 siblings on GCC+0x52008 excluding SE5: S0..S4 (bits 22..26, Touch=26) + S6 (bit 28, Haptics). */
#define ELDEN_USBH_GCC_WRAP1_SIBLINGS   ((0x1fu << 22) | (1u << 28))
#define ELDEN_USBH_GCC_WRAP1_HALT_MAHB  0x23140u
#define ELDEN_USBH_GCC_WRAP1_HALT_SAHB  0x23144u
#define ELDEN_USBH_GCC_WRAP1_HALT_CORE  0x23148u
#define ELDEN_USBH_GCC_WRAP1_HALT_C2X   0x2315cu
#define ELDEN_USBH_GCC_WRAP1_HALT_S5    0x18508u
#define ELDEN_USBH_GCC_WRAP1_S5_RCG_CMD 0x18518u
#define ELDEN_USBH_GCC_WRAP1_S5_RCG_CFG 0x1851cu

/* ---------------- TLMM GPIO CFG/IN_OUT bits (pinctrl-sm8750.c) ---------------- */
#define ELDEN_USBH_TLMM_CFG             0x00u
#define ELDEN_USBH_TLMM_IN_OUT          0x04u
#define ELDEN_USBH_TLMM_PULL_NONE       0u
#define ELDEN_USBH_TLMM_PULL_DOWN       1u
#define ELDEN_USBH_TLMM_PULL_UP         3u
#define ELDEN_USBH_TLMM_FUNC_SHIFT      2u
#define ELDEN_USBH_TLMM_DRIVE_SHIFT     6u
#define ELDEN_USBH_TLMM_OE              (1u << 9)
#define ELDEN_USBH_TLMM_EGPIO_PRESENT   (1u << 11)
#define ELDEN_USBH_TLMM_EGPIO_ENABLE    (1u << 12)
#define ELDEN_USBH_TLMM_I2C_PULL        (1u << 13)
#define ELDEN_USBH_TLMM_OWNED_MASK      0x3fffu
#define ELDEN_USBH_TLMM_IO_IN           (1u << 0)
#define ELDEN_USBH_TLMM_IO_OUT          (1u << 1)

/* ---------------- DWC3 Global & Device registers (offset from 0x0a600000) ---------------- */
#define ELDEN_DWC3_GSBUSCFG0            0xc100u
#define ELDEN_DWC3_GSBUSCFG1            0xc104u
#define ELDEN_DWC3_GCTL                 0xc110u
#define ELDEN_DWC3_GSTS                 0xc118u
#define ELDEN_DWC3_GSNPSID              0xc120u
#define ELDEN_DWC3_GUCTL                0xc12cu
#define ELDEN_DWC3_GHWPARAMS0           0xc140u
#define ELDEN_DWC3_GHWPARAMS1           0xc144u
#define ELDEN_DWC3_GHWPARAMS3           0xc14cu
#define ELDEN_DWC3_GHWPARAMS6           0xc158u
#define ELDEN_DWC3_GHWPARAMS7           0xc15cu
#define ELDEN_DWC3_VER_NUMBER           0xc1a0u
#define ELDEN_DWC3_VER_TYPE             0xc1a4u
#define ELDEN_DWC3_GUSB2PHYCFG0         0xc200u
#define ELDEN_DWC3_GUSB3PIPECTL0        0xc2c0u
#define ELDEN_DWC3_DCTL                 0xc704u
#define ELDEN_DWC3_DSTS                 0xc70cu

#define ELDEN_DWC3_IP_DWC3              0x5533u
#define ELDEN_DWC3_IP_DWC31             0x3331u
#define ELDEN_DWC31_VER_190A            0x3139302au
#define ELDEN_DWC3_SM8750_GSNPSID       0x33313130u

#define ELDEN_DWC3_GCTL_CORESOFTRESET   (1u << 11)
#define ELDEN_DWC3_GCTL_PRTCAP_SHIFT    12u
#define ELDEN_DWC3_GCTL_PRTCAP_MASK     (3u << 12)
#define ELDEN_DWC3_PRTCAP_HOST          1u
#define ELDEN_DWC3_PRTCAP_DEVICE        2u
#define ELDEN_DWC3_PRTCAP_OTG           3u

#define ELDEN_DWC3_GUSB2PHYCFG_SUSPHY   (1u << 6)
#define ELDEN_DWC3_GUSB2PHYCFG_ENBLSLPM (1u << 8)
#define ELDEN_DWC3_GUSB2PHYCFG_PHYSOFTRST (1u << 31)
#define ELDEN_DWC3_GUSB3PIPECTL_SUSPHY  (1u << 17)
#define ELDEN_DWC3_GUSB3PIPECTL_PHYSOFTRST (1u << 31)

/* ---------------- QSCRATCH registers (offset from 0x0a6f8800) ---------------- */
#define ELDEN_QSCRATCH_RAM1_REG         0x04u
#define ELDEN_QSCRATCH_GENERAL_CFG      0x08u
#define ELDEN_QSCRATCH_HS_PHY_CTRL      0x10u
#define ELDEN_QSCRATCH_SS_PHY_CTRL      0x30u
#define ELDEN_QSCRATCH_PWR_EVNT_STAT    0x58u
#define ELDEN_QSCRATCH_PWR_EVNT_MASK    0x5cu

#define ELDEN_QSCRATCH_GEN_PIPE_UTMI_CLK_DIS (1u << 8)
#define ELDEN_QSCRATCH_HS_UTMI_OTG_VBUS_VALID (1u << 20)
#define ELDEN_QSCRATCH_HS_SW_SESSVLD_SEL      (1u << 28)
#define ELDEN_QSCRATCH_SS_LANE0_PWR_PRESENT   (1u << 24)

/* ---------------- xHCI Capability & Operational registers (offset from 0x0a600000) ---------------- */
#define ELDEN_XHCI_CAP_CAPLENGTH_VER    0x00u
#define ELDEN_XHCI_CAP_HCSPARAMS1       0x04u
#define ELDEN_XHCI_CAP_HCSPARAMS2       0x08u
#define ELDEN_XHCI_CAP_HCSPARAMS3       0x0cu
#define ELDEN_XHCI_CAP_HCCPARAMS1       0x10u
#define ELDEN_XHCI_CAP_DBOFF            0x14u
#define ELDEN_XHCI_CAP_RTSOFF           0x18u

/* Operational offsets (added to caplength) */
#define ELDEN_XHCI_OP_USBCMD            0x00u
#define ELDEN_XHCI_OP_USBSTS            0x04u
#define ELDEN_XHCI_OP_PAGESIZE          0x08u
#define ELDEN_XHCI_OP_DNCTRL            0x14u
#define ELDEN_XHCI_OP_CRCR              0x18u /* 64-bit */
#define ELDEN_XHCI_OP_DCBAAP            0x30u /* 64-bit */
#define ELDEN_XHCI_OP_CONFIG            0x38u
#define ELDEN_XHCI_OP_PORTSC_BASE       0x400u
#define ELDEN_XHCI_OP_PORT_STRIDE       0x10u

#define ELDEN_XHCI_CMD_RS               (1u << 0)
#define ELDEN_XHCI_CMD_HCRST            (1u << 1)
#define ELDEN_XHCI_CMD_INTE             (1u << 2)
#define ELDEN_XHCI_CMD_HSEE             (1u << 3)

#define ELDEN_XHCI_STS_HCH              (1u << 0)
#define ELDEN_XHCI_STS_HSE              (1u << 2)
#define ELDEN_XHCI_STS_EINT             (1u << 3)
#define ELDEN_XHCI_STS_PCD              (1u << 4)
#define ELDEN_XHCI_STS_CNR              (1u << 11)
#define ELDEN_XHCI_STS_HCE              (1u << 12)

#define ELDEN_XHCI_CRCR_RCS             (1u << 0)
#define ELDEN_XHCI_CRCR_CS              (1u << 1)
#define ELDEN_XHCI_CRCR_CA              (1u << 2)
#define ELDEN_XHCI_CRCR_CRR             (1u << 3)

/* PORTSC bit definitions */
#define ELDEN_XHCI_PORTSC_CCS           (1u << 0)
#define ELDEN_XHCI_PORTSC_PED           (1u << 1)  /* RW1CS: writing 1 disables port! */
#define ELDEN_XHCI_PORTSC_OCA           (1u << 3)
#define ELDEN_XHCI_PORTSC_PR            (1u << 4)
#define ELDEN_XHCI_PORTSC_PLS_SHIFT     5u
#define ELDEN_XHCI_PORTSC_PLS_MASK      (0xfu << 5)
#define ELDEN_XHCI_PORTSC_PP            (1u << 9)
#define ELDEN_XHCI_PORTSC_SPEED_SHIFT   10u
#define ELDEN_XHCI_PORTSC_SPEED_MASK    (0xfu << 10)
#define ELDEN_XHCI_PORTSC_PIC_MASK      (3u << 14)
#define ELDEN_XHCI_PORTSC_LWS           (1u << 16)
#define ELDEN_XHCI_PORTSC_CSC           (1u << 17)
#define ELDEN_XHCI_PORTSC_PEC           (1u << 18)
#define ELDEN_XHCI_PORTSC_WRC           (1u << 19)
#define ELDEN_XHCI_PORTSC_OCC           (1u << 20)
#define ELDEN_XHCI_PORTSC_PRC           (1u << 21)
#define ELDEN_XHCI_PORTSC_PLC           (1u << 22)
#define ELDEN_XHCI_PORTSC_CEC           (1u << 23)
#define ELDEN_XHCI_PORTSC_CAS           (1u << 24)
#define ELDEN_XHCI_PORTSC_WAKE_MASK     (7u << 25)
#define ELDEN_XHCI_PORTSC_DR            (1u << 30)
#define ELDEN_XHCI_PORTSC_WPR           (1u << 31)

#define ELDEN_XHCI_PORTSC_RW1C_MASK \
    (ELDEN_XHCI_PORTSC_CSC | ELDEN_XHCI_PORTSC_PEC | ELDEN_XHCI_PORTSC_WRC | \
     ELDEN_XHCI_PORTSC_OCC | ELDEN_XHCI_PORTSC_PRC | ELDEN_XHCI_PORTSC_PLC | \
     ELDEN_XHCI_PORTSC_CEC)

/* Control bits safe to preserve across PORTSC read-modify-write (excludes PED & all RW1C bits). */
#define ELDEN_XHCI_PORTSC_PRESERVE_MASK \
    (ELDEN_XHCI_PORTSC_PP | ELDEN_XHCI_PORTSC_PIC_MASK | ELDEN_XHCI_PORTSC_WAKE_MASK)

/* ---------------- GENI I2C5 registers (offset from 0x00a94000) ---------------- */
#define ELDEN_GENI_FORCE_DEFAULT        0x20u
#define ELDEN_GENI_OUTPUT_CTRL          0x24u
#define ELDEN_GENI_CGC_CTRL             0x28u
#define ELDEN_GENI_STATUS               0x40u
#define ELDEN_GENI_CLK_CFG              0x48u
#define ELDEN_GENI_IF_DISABLE           0x64u
#define ELDEN_GENI_FW_REVISION          0x68u
#define ELDEN_GENI_CLK_SEL              0x7cu
#define ELDEN_GENI_BYTE_GRAN            0x254u
#define ELDEN_GENI_DMA_MODE             0x258u
#define ELDEN_GENI_TX_PACK0             0x260u
#define ELDEN_GENI_TX_PACK1             0x264u
#define ELDEN_GENI_TX_LEN               0x26cu
#define ELDEN_GENI_RX_LEN               0x270u
#define ELDEN_GENI_SCL_COUNTERS         0x278u
#define ELDEN_GENI_RX_PACK0             0x284u
#define ELDEN_GENI_RX_PACK1             0x288u
#define ELDEN_GENI_M_CMD0               0x600u
#define ELDEN_GENI_M_CMD_CTRL           0x604u
#define ELDEN_GENI_M_IRQ_STATUS         0x610u
#define ELDEN_GENI_M_IRQ_EN             0x614u
#define ELDEN_GENI_M_IRQ_CLEAR          0x618u
#define ELDEN_GENI_TX_FIFO              0x700u
#define ELDEN_GENI_RX_FIFO              0x780u
#define ELDEN_GENI_RX_FIFO_STATUS       0x804u
#define ELDEN_GENI_TX_WATERMARK         0x80cu
#define ELDEN_GENI_GSI_EVENT_EN         0xe18u
#define ELDEN_GENI_SE_IRQ_EN            0xe1cu
#define ELDEN_GENI_DMA_GENERAL_CFG      0xe30u

#define ELDEN_GENI_PROTO_I2C            3u
#define ELDEN_GENI_I2C_CLK_400K         ((2u << 4) | 1u)
#define ELDEN_GENI_I2C_SCL_400K         ((5u << 20) | (11u << 10) | 22u)

/* PTN3222DUK register map (verified from sm8750-lenovo-elden.dts & EldenUsbRepeater.inc) */
#define ELDEN_PTN3222_REG_TUNE_06       0x06u
#define ELDEN_PTN3222_REG_TUNE_07       0x07u
#define ELDEN_PTN3222_REG_TUNE_08       0x08u
#define ELDEN_PTN3222_REG_TUNE_0A       0x0au
#define ELDEN_PTN3222_REG_ID0           0x14u
#define ELDEN_PTN3222_REG_ID1           0x15u
#define ELDEN_PTN3222_REG_ID2           0x16u
#define ELDEN_PTN3222_EXPECTED_ID       0x223211u /* { 0x22, 0x32, 0x11 } */

/* ---------------- Error codes (POSIX-style negative) ---------------- */
#define ELDEN_USBH_OK                   0
#define ELDEN_USBH_ERR_IO               (-5)
#define ELDEN_USBH_ERR_BUSY             (-16)
#define ELDEN_USBH_ERR_NODEV            (-19)
#define ELDEN_USBH_ERR_INVAL            (-22)
#define ELDEN_USBH_ERR_TIMEOUT          (-110)
#define ELDEN_USBH_ERR_BLOCKED          (-1)

/* ---------------- Enums & Data Structures ---------------- */
enum EldenUsbHostWin {
    EldenUsbHostWinDwc3 = 0,
    EldenUsbHostWinQscratch,
    EldenUsbHostWinGcc,
    EldenUsbHostWinTlmmMux,
    EldenUsbHostWinI2c5Se,
    EldenUsbHostWinI2c5Sda,
    EldenUsbHostWinI2c5Scl,
    EldenUsbHostWinCount,
};

/* Verified TLMM GPIO 29 port mapping (sm8750-lenovo-elden.dts + Root-405 + EldenUsbRole.h):
 *   0 = Long-Edge  (connector@0 / C1 / landscape side, USB 3.2 Gen2x1 + HS + DP)
 *   1 = Short-Edge (connector@1 / C2 / portrait bottom, USB 2.0 HS only) */
enum EldenUsbPort {
    EldenUsbPortLongEdge = 0,
    EldenUsbPortShortEdge = 1,
};

enum EldenXhciPortSpeed {
    EldenXhciSpeedUnknown = 0,
    EldenXhciSpeedFull = 1,
    EldenXhciSpeedLow = 2,
    EldenXhciSpeedHigh = 3,
    EldenXhciSpeedSuper = 4,
    EldenXhciSpeedSuperPlus = 5,
};

enum EldenXhciPortResetState {
    EldenXhciResetIdle = 0,
    EldenXhciResetPowerWait,
    EldenXhciResetAsserted,
    EldenXhciResetWaitEnable,
    EldenXhciResetEnabled,
    EldenXhciResetDisconnected,
    EldenXhciResetTimeout,
    EldenXhciResetError,
};

/* Safety-guard decision for Probe policy (host-testable without IOKit). */
enum EldenUsbHostAction {
    EldenUsbHostActionInert = 0,
    EldenUsbHostActionSurveyOnly = 1,
    EldenUsbHostActionRefusedGadgetActive = 2,
    EldenUsbHostActionActiveBringup = 3,
};

typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, enum EldenUsbHostWin win, uint32_t off);
    void (*write32)(void *ctx, enum EldenUsbHostWin win, uint32_t off, uint32_t val);
    void (*delay_us)(void *ctx, unsigned us);
    void (*barrier)(void *ctx);
    int (*gcc_lock)(void *ctx, bool acquire);
} EldenUsbHostIo;

typedef struct {
    uint32_t gdscr;
    uint32_t master_cbcr;
    uint32_t mock_utmi_cbcr;
    uint32_t sleep_cbcr;
    uint32_t cfg_noc_cbcr;
    uint32_t aggre_axi_cbcr;
    bool power_on;
    bool core_clocks_on;

    uint32_t snpsid;
    uint32_t ver_number;
    uint32_t ver_type;
    uint32_t gctl;
    uint32_t gsts;
    uint32_t ghwparams0;
    uint32_t ghwparams1;
    uint32_t gusb2phycfg0;
    uint32_t gusb3pipectl0;
    uint32_t dctl;
    uint32_t dsts;
    uint32_t prtcapdir;
    bool id_valid;

    uint32_t qs_general_cfg;
    uint32_t qs_hs_phy_ctrl;
    uint32_t qs_ss_phy_ctrl;
    uint32_t qs_pwr_evnt_stat;
} EldenDwc3Survey;

typedef struct {
    uint32_t cfg_reg;
    uint32_t in_out_reg;
    bool oe_driven;
    uint8_t level;
    enum EldenUsbPort port;
} EldenUsbMuxState;

typedef struct {
    uint8_t id_bytes[3];
    uint32_t id24;
    bool id_valid;
    uint8_t tune_06;
    uint8_t tune_07;
    uint8_t tune_08;
    uint8_t tune_0a;
} EldenPtn3222State;

typedef struct {
    uint8_t caplength;
    uint16_t hciversion;
    uint32_t hcsparams1;
    uint32_t hcsparams2;
    uint32_t hcsparams3;
    uint32_t hccparams1;
    uint32_t dboff;
    uint32_t rtsoff;

    uint8_t max_slots;
    uint16_t max_intrs;
    uint8_t max_ports;
    uint16_t max_scratchpad_bufs;
    uint8_t ist;
    uint8_t erst_max;
    bool ac64;
    bool csz;
    bool ppc;
    uint16_t xecp;
    bool valid;
} EldenXhciCaps;

typedef struct {
    uint8_t port_index; /* 0-based */
    uint32_t raw;
    bool ccs;
    bool ped;
    bool oca;
    bool pr;
    bool pp;
    uint8_t pls;
    uint8_t speed;
    bool csc;
    bool pec;
    bool wrc;
    bool occ;
    bool prc;
    bool plc;
    bool cec;
    bool cas;
} EldenXhciPortStatus;

typedef struct {
    uint8_t port_index;
    enum EldenXhciPortResetState state;
    uint32_t initial_portsc;
    uint32_t final_portsc;
    uint8_t negotiated_speed;
    uint8_t final_pls;
    unsigned polls_used;
} EldenXhciPortResetResult;

typedef struct {
    EldenUsbHostIo io;

    /* DWC3 / QSCRATCH saved state for clean teardown */
    bool host_mode_active;
    bool xhci_running;
    bool qscratch_modified;
    uint32_t saved_gctl;
    uint32_t saved_gusb2phycfg0;
    uint32_t saved_gusb3pipectl0;
    uint32_t saved_qs_general_cfg;
    uint32_t saved_qs_hs_phy_ctrl;
    uint32_t saved_qs_ss_phy_ctrl;
    uint32_t saved_prtcapdir;

    /* TLMM GPIO 29 mux saved state */
    bool mux_modified;
    uint32_t saved_mux_cfg;
    uint32_t saved_mux_io;

    /* I2C5 (QUPv3 Wrap1 SE5) state */
    bool i2c5_clocks_on;
    bool i2c5_ready;
    uint32_t i2c5_added_votes;
    uint32_t i2c5_se_fw;
    uint32_t i2c5_transfers;
    uint32_t i2c5_failures;
    uint32_t i2c5_last_irq_status;

    /* xHCI operational snapshot */
    EldenXhciCaps caps;
    uint32_t max_slots_en;
    uint64_t dcbaap_pa;
    uint64_t crcr_pa;
} EldenUsbHostHw;

/* ---------------- Public API ---------------- */

/* Initialize context struct (pure in-memory, zero MMIO). */
int elden_usbh_init(EldenUsbHostHw *hw, const EldenUsbHostIo *io);

/* Safety-guard policy evaluator (pure function):
 *   mode == 0 -> Inert
 *   mode == 1 -> SurveyOnly (safe even when elden-usb-early=1!)
 *   mode == 2 -> ActiveBringup (explicit override even when elden-usb-early=1)
 *   mode >= 3 -> ActiveBringup if !usb_early_active, else RefusedGadgetActive */
enum EldenUsbHostAction elden_usbh_policy_evaluate(unsigned host_mode, bool usb_early_active);

/* Strictly read-only DWC3 + QSCRATCH + GCC USB30_PRIM survey. */
int elden_usbh_dwc3_survey(const EldenUsbHostHw *hw, EldenDwc3Survey *out);

/* Verify DWC3 GSNPSID word (accepts DWC3 0x5533xxxx and DWC31 0x3331xxxx). */
bool elden_usbh_dwc3_id_valid(uint32_t snpsid);

/* Configure QSCRATCH (0x0a6f8800) for host mode (clears device VBUS/session overrides). */
int elden_usbh_qscratch_configure_host(EldenUsbHostHw *hw);

/* Switch DWC3 core to Host mode (GCTL.PRTCAPDIR=1) with clean soft reset & SM8750 PHY quirks. */
int elden_usbh_dwc3_set_host_mode(EldenUsbHostHw *hw, bool force_soft_reset);

/* Read-only TLMM GPIO 29 port mux state. */
int elden_usbh_mux_read(const EldenUsbHostHw *hw, EldenUsbMuxState *out);

/* Select 2:1 High-Speed port mux on TLMM GPIO 29 (0=Long-Edge, 1=Short-Edge). */
int elden_usbh_mux_select(EldenUsbHostHw *hw, enum EldenUsbPort port);

/* Acquire/release I2C5 (qupv3_se5_i2c @ 0x00a94000) clocks (serialized via gcc_lock) & GENI engine. */
int elden_usbh_i2c5_init(EldenUsbHostHw *hw);
int elden_usbh_i2c5_release(EldenUsbHostHw *hw);

/* Polled GENI I2C5 register transfers (strictly bounded, abort/cancel on timeout). */
int elden_usbh_i2c5_read_bytes(EldenUsbHostHw *hw, uint8_t addr, uint8_t reg, uint8_t *buf, uint32_t len);
int elden_usbh_i2c5_write8(EldenUsbHostHw *hw, uint8_t addr, uint8_t reg, uint8_t val);

/* NXP PTN3222DUK eUSB2 repeater @ I2C5 0x4f helpers. */
int elden_usbh_ptn3222_read_state(EldenUsbHostHw *hw, EldenPtn3222State *out);
int elden_usbh_ptn3222_apply_long_edge_tuning(EldenUsbHostHw *hw);

/* xHCI MMIO (0x0a600000+0x0000) capability read, reset, operational setup, and start/halt. */
int elden_usbh_xhci_read_caps(EldenUsbHostHw *hw, EldenXhciCaps *out);
int elden_usbh_xhci_reset(EldenUsbHostHw *hw);
int elden_usbh_xhci_configure_op(EldenUsbHostHw *hw, uint8_t max_slots_en,
                                 uint64_t dcbaap_pa, uint64_t crcr_pa, bool crcr_rcs);
int elden_usbh_xhci_start(EldenUsbHostHw *hw);
int elden_usbh_xhci_halt(EldenUsbHostHw *hw);

/* Root-hub PORTSC decoding, port power toggle, and bounded port-reset state machine. */
void elden_usbh_xhci_decode_portsc(uint8_t port_index, uint32_t raw, EldenXhciPortStatus *out);
int elden_usbh_xhci_read_portsc(const EldenUsbHostHw *hw, uint8_t port_index, EldenXhciPortStatus *out);
int elden_usbh_xhci_port_power(const EldenUsbHostHw *hw, uint8_t port_index, bool on);
int elden_usbh_xhci_port_reset(const EldenUsbHostHw *hw, uint8_t port_index,
                               EldenXhciPortResetResult *out);

/* Clean host-to-safe-idle teardown: halts xHCI, restores QSCRATCH/DWC3 device role,
 * restores GPIO 29 mux, and releases I2C5 GCC votes. */
int elden_usbh_teardown(EldenUsbHostHw *hw, bool restore_device_role);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_USB_HOST_HW_H */

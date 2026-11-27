/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) QUPv3 Wrap1 SE5 (i2c5 @ 0x00a94000) Dual-Mode FIFO + SE-DMA Driver.
 *
 * Root cause of boot-time `ptn_rc=-19 id=000000(0)` (EldenUsbHostHw.c:422-427):
 *   On Lenovo Legion Y700 Gen 4 (TB322FC / elden), XBL/TZ qupv3fw loads protocol 3 (I2C)
 *   onto QUPv3 Wrap1 SE5 (0x00a94000) with GENI_IF_DISABLE_RO (+0x64) bit 0
 *   (FIFO_IF_DISABLE) == 1 — identical to Wrap1 SE4 (Touch SPI4 @ 0x00a90000, if_disable=0x1).
 *   This disables PIO FIFO register access on SE5 and requires GENI SE-DMA mode
 *   (SE_GSI_EVENT_EN = 0, SE_GENI_DMA_MODE_EN = 1, TX/RX DMA rings at +0xc30/+0xd30).
 *
 * Shared by BOTH:
 *   - NXP PTN3222DUK eUSB2 repeater @ 0x4f (USB-C Host / Long-Edge HS tuning)
 *   - ON Semi FSA4480 SBU/AUX/Audio switches @ 0x43 (Long-Edge DP AUX) & 0x42 (Short-Edge)
 *
 * Pure freestanding C11 (-mgeneral-regs-only):
 *   - Zero heap allocations
 *   - Zero static mutable globals (__DATA_rw == 0 B)
 *   - Strictly bounded polls on every hardware loop
 *   - Sibling-safe GCC Wrap1 vote release (never drops Wrap1 common while Touch SPI4 BIT 26
 *     or Haptics I2C6 BIT 28 is voted)
 */
#ifndef ELDEN_I2C5_DMA_H
#define ELDEN_I2C5_DMA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- Physical MMIO addresses (sm8750.dtsi / gcc-sm8750.c) ---------------- */
#define ELDEN_I2C5_SE_PA                0x00a94000ULL /* QUPv3 Wrap1 SE5 */
#define ELDEN_I2C5_SE_BYTES             0x00004000u
#define ELDEN_I2C5_GCC_PA               0x00100000ULL
#define ELDEN_I2C5_GCC_BYTES            0x00060000u
#define ELDEN_I2C5_TLMM_SDA_PA          0x0f134000ULL /* GPIO 52, func 1 = qup1_se5 */
#define ELDEN_I2C5_TLMM_SCL_PA          0x0f135000ULL /* GPIO 53, func 1 = qup1_se5 */
#define ELDEN_I2C5_TLMM_STRIDE          0x00001000u
#define ELDEN_I2C5_SMMU_SID             0x00a3u       /* Shared Wrap1 APPS SMMU SID */
#define ELDEN_I2C5_IRQ_SPI              358u

/* Shared GCC vote serialization tag: 'I2C5' (or 'USBH' when invoked via USB host) */
#define ELDEN_I2C5_GCC_OWNER_TAG        0x49324335u

/* GCC Wrap1 SE5 registers (offset from 0x00100000) */
#define ELDEN_I2C5_GCC_WRAP1_VOTE       0x52008u
#define ELDEN_I2C5_GCC_WRAP1_S7_VOTE    0x52010u
#define ELDEN_I2C5_GCC_WRAP1_S7_BIT     (1u << 16)
#define ELDEN_I2C5_GCC_WRAP1_COMMON     ((1u << 18) | (1u << 19) | (1u << 20) | (1u << 21))
#define ELDEN_I2C5_GCC_WRAP1_SE5_BIT    (1u << 27)
#define ELDEN_I2C5_GCC_WRAP1_SIBLINGS   ((0x1fu << 22) | (1u << 28))
#define ELDEN_I2C5_GCC_WRAP1_HALT_MAHB  0x23140u
#define ELDEN_I2C5_GCC_WRAP1_HALT_SAHB  0x23144u
#define ELDEN_I2C5_GCC_WRAP1_HALT_CORE  0x23148u
#define ELDEN_I2C5_GCC_WRAP1_HALT_C2X   0x2315cu
#define ELDEN_I2C5_GCC_WRAP1_HALT_S5    0x18508u
#define ELDEN_I2C5_GCC_WRAP1_S5_RCG_CMD 0x18518u
#define ELDEN_I2C5_GCC_WRAP1_S5_RCG_CFG 0x1851cu

/* TLMM GPIO bits */
#define ELDEN_I2C5_TLMM_CFG             0x00u
#define ELDEN_I2C5_TLMM_PULL_UP         3u
#define ELDEN_I2C5_TLMM_FUNC_SHIFT      2u
#define ELDEN_I2C5_TLMM_DRIVE_SHIFT     6u
#define ELDEN_I2C5_TLMM_EGPIO_PRESENT   (1u << 11)
#define ELDEN_I2C5_TLMM_EGPIO_ENABLE    (1u << 12)
#define ELDEN_I2C5_TLMM_I2C_PULL        (1u << 13)
#define ELDEN_I2C5_TLMM_OWNED_MASK      0x3fffu

/* GENI SE common & I2C protocol registers (offset from 0x00a94000) */
#define ELDEN_I2C5_GENI_FORCE_DEFAULT   0x0020u
#define ELDEN_I2C5_GENI_OUTPUT_CTRL     0x0024u
#define ELDEN_I2C5_GENI_CGC_CTRL        0x0028u
#define ELDEN_I2C5_GENI_STATUS          0x0040u
#define ELDEN_I2C5_GENI_CLK_CFG         0x0048u
#define ELDEN_I2C5_GENI_IF_DISABLE      0x0064u
#define  ELDEN_I2C5_IF_DISABLE_FIFO     (1u << 0)
#define ELDEN_I2C5_GENI_FW_REVISION     0x0068u
#define ELDEN_I2C5_GENI_CLK_SEL         0x007cu
#define ELDEN_I2C5_GENI_BYTE_GRAN       0x0254u
#define ELDEN_I2C5_GENI_DMA_MODE        0x0258u
#define ELDEN_I2C5_GENI_TX_PACK0        0x0260u
#define ELDEN_I2C5_GENI_TX_PACK1        0x0264u
#define ELDEN_I2C5_GENI_TX_LEN          0x026cu
#define ELDEN_I2C5_GENI_RX_LEN          0x0270u
#define ELDEN_I2C5_GENI_SCL_COUNTERS    0x0278u
#define ELDEN_I2C5_GENI_RX_PACK0        0x0284u
#define ELDEN_I2C5_GENI_RX_PACK1        0x0288u
#define ELDEN_I2C5_GENI_M_CMD0          0x0600u
#define ELDEN_I2C5_GENI_M_CMD_CTRL      0x0604u
#define ELDEN_I2C5_GENI_M_IRQ_STATUS    0x0610u
#define ELDEN_I2C5_GENI_M_IRQ_EN        0x0614u
#define ELDEN_I2C5_GENI_M_IRQ_CLEAR     0x0618u
#define ELDEN_I2C5_GENI_TX_FIFO         0x0700u
#define ELDEN_I2C5_GENI_RX_FIFO         0x0780u
#define ELDEN_I2C5_GENI_RX_FIFO_STATUS  0x0804u
#define ELDEN_I2C5_GENI_TX_WATERMARK    0x080cu

/* GENI SE-DMA registers (verified against Qualcomm geni-se.h & QcomGeniSpi/GeniSpi.c) */
#define ELDEN_I2C5_DMA_TX_PTR_L         0x0c30u
#define ELDEN_I2C5_DMA_TX_PTR_H         0x0c34u
#define ELDEN_I2C5_DMA_TX_ATTR          0x0c38u
#define ELDEN_I2C5_DMA_TX_LEN           0x0c3cu
#define ELDEN_I2C5_DMA_TX_IRQ_STAT      0x0c40u
#define ELDEN_I2C5_DMA_TX_IRQ_CLR       0x0c44u
#define ELDEN_I2C5_DMA_TX_IRQ_EN        0x0c48u
#define ELDEN_I2C5_DMA_TX_IRQ_EN_SET    0x0c4cu
#define ELDEN_I2C5_DMA_TX_IRQ_EN_CLR    0x0c50u
#define ELDEN_I2C5_DMA_TX_LEN_IN        0x0c54u
#define ELDEN_I2C5_DMA_TX_FSM_RST       0x0c58u

#define ELDEN_I2C5_DMA_RX_PTR_L         0x0d30u
#define ELDEN_I2C5_DMA_RX_PTR_H         0x0d34u
#define ELDEN_I2C5_DMA_RX_ATTR          0x0d38u
#define ELDEN_I2C5_DMA_RX_LEN           0x0d3cu
#define ELDEN_I2C5_DMA_RX_IRQ_STAT      0x0d40u
#define ELDEN_I2C5_DMA_RX_IRQ_CLR       0x0d44u
#define ELDEN_I2C5_DMA_RX_IRQ_EN        0x0d48u
#define ELDEN_I2C5_DMA_RX_IRQ_EN_SET    0x0d4cu
#define ELDEN_I2C5_DMA_RX_IRQ_EN_CLR    0x0d50u
#define ELDEN_I2C5_DMA_RX_LEN_IN        0x0d54u
#define ELDEN_I2C5_DMA_RX_FSM_RST       0x0d58u

#define ELDEN_I2C5_GSI_EVENT_EN         0x0e18u
#define ELDEN_I2C5_SE_IRQ_EN            0x0e1cu
#define ELDEN_I2C5_DMA_GENERAL_CFG      0x0e30u

/* GENI SE-DMA IRQ bits */
#define ELDEN_I2C5_DMA_DONE             (1u << 0)
#define ELDEN_I2C5_DMA_EOT              (1u << 1)
#define ELDEN_I2C5_DMA_SBE              (1u << 2)
#define ELDEN_I2C5_DMA_RESET_DONE       (1u << 3)
#define ELDEN_I2C5_DMA_IRQ_WANTED       (ELDEN_I2C5_DMA_DONE | ELDEN_I2C5_DMA_EOT | ELDEN_I2C5_DMA_SBE)
#define ELDEN_I2C5_DMA_CFG_DEFAULTS     0x0000001eu /* AHB_SEC_SLV_CLK|DMA_AHB_SLV_CLK|DMA_TX_CLK|DMA_RX_CLK */

/* GENI I2C clock presets at 19.2 MHz BI_TCXO (verified against Linux i2c-qcom-geni.c):
 *   100 kHz: clk_div=7, t_high=10, t_low=11, t_cycle=26 -> 19.2M / (7 * 26) = 105.5 kHz
 *   400 kHz: clk_div=2, t_high=5,  t_low=11, t_cycle=22 -> 19.2M / (2 * 22) = 436 kHz */
#define ELDEN_I2C5_PROTO_I2C            3u
#define ELDEN_I2C5_CLK_100K             ((7u << 4) | 1u)
#define ELDEN_I2C5_SCL_100K             ((10u << 20) | (11u << 10) | 26u)
#define ELDEN_I2C5_CLK_400K             ((2u << 4) | 1u)
#define ELDEN_I2C5_SCL_400K             ((5u << 20) | (11u << 10) | 22u)

#define ELDEN_I2C5_MAX_XFER_BYTES       32u

/* Status codes (match EldenUsbHostHw.h) */
#define ELDEN_I2C5_OK                   0
#define ELDEN_I2C5_ERR_IO               (-5)
#define ELDEN_I2C5_ERR_BUSY             (-16)
#define ELDEN_I2C5_ERR_NODEV            (-19)
#define ELDEN_I2C5_ERR_INVAL            (-22)
#define ELDEN_I2C5_ERR_TIMEOUT          (-110)

enum EldenI2c5Win {
    EldenI2c5WinSe = 0,
    EldenI2c5WinGcc,
    EldenI2c5WinTlmmSda,
    EldenI2c5WinTlmmScl,
    EldenI2c5WinCount,
};

enum EldenI2c5BusMode {
    EldenI2c5ModeUninit = 0,
    EldenI2c5ModeFifo   = 1, /* GENI_IF_DISABLE_RO & 1 == 0 */
    EldenI2c5ModeSeDma  = 2, /* GENI_IF_DISABLE_RO & 1 == 1 (TB322FC live HW state!) */
};

typedef struct EldenI2c5DmaBuf {
    uint8_t *tx_virt;
    uint64_t tx_phys;
    uint8_t *rx_virt;
    uint64_t rx_phys;
    uint32_t capacity; /* >= ELDEN_I2C5_MAX_XFER_BYTES */
} EldenI2c5DmaBuf;

typedef struct EldenI2c5Io {
    void *ctx;
    uint32_t (*read32)(void *ctx, enum EldenI2c5Win win, uint32_t off);
    void     (*write32)(void *ctx, enum EldenI2c5Win win, uint32_t off, uint32_t val);
    void     (*delay_us)(void *ctx, unsigned us);
    void     (*barrier)(void *ctx);
    int      (*gcc_lock)(void *ctx, bool acquire);
    /* Optional cache maintenance for non-coherent SE-DMA bounce buffers. */
    void     (*cache_clean)(void *ctx, uint64_t phys, uint32_t len);
    void     (*cache_invalidate)(void *ctx, uint64_t phys, uint32_t len);
} EldenI2c5Io;

typedef struct EldenI2c5Bus {
    EldenI2c5Io           io;
    EldenI2c5DmaBuf       dma;
    bool                  has_dma_buf;
    bool                  use_100khz;
    bool                  clocks_on;
    bool                  ready;
    enum EldenI2c5BusMode mode;
    uint32_t              added_votes;
    uint32_t              se_fw;
    uint32_t              if_disable;
    uint32_t              transfers;
    uint32_t              failures;
    uint32_t              last_m_irq;
    uint32_t              last_dma_irq;
} EldenI2c5Bus;

/* Initialize bus context in memory (zero MMIO). `dma_buf` may be NULL if only FIFO mode is used. */
int elden_i2c5_init_ctx(EldenI2c5Bus *bus, const EldenI2c5Io *io,
                        const EldenI2c5DmaBuf *dma_buf, bool use_100khz);

/* Acquire GCC Wrap1 SE5 clocks, configure GPIO 52/53, detect FIFO vs SE-DMA via GENI_IF_DISABLE_RO,
 * and bring SE5 ready for polled FIFO or polled SE-DMA transfers. */
int elden_i2c5_acquire(EldenI2c5Bus *bus);

/* Release GCC Wrap1 SE5 votes safely (preserves Wrap1 common clocks while any sibling SE is voted). */
int elden_i2c5_release(EldenI2c5Bus *bus);

/* Polled I2C5 register write (`reg` followed by `len` payload bytes, 1..31) & read (`reg`, then `len` bytes, 1..32). */
int elden_i2c5_write_reg(EldenI2c5Bus *bus, uint8_t addr7, uint8_t reg, const uint8_t *data, uint32_t len);
int elden_i2c5_read_reg(EldenI2c5Bus *bus, uint8_t addr7, uint8_t reg, uint8_t *buf, uint32_t len);

static inline int elden_i2c5_write8(EldenI2c5Bus *bus, uint8_t addr7, uint8_t reg, uint8_t val)
{
    return elden_i2c5_write_reg(bus, addr7, reg, &val, 1u);
}

static inline int elden_i2c5_read8(EldenI2c5Bus *bus, uint8_t addr7, uint8_t reg, uint8_t *val)
{
    return elden_i2c5_read_reg(bus, addr7, reg, val, 1u);
}

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_I2C5_DMA_H */

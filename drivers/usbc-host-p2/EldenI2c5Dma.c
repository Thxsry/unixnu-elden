/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) QUPv3 Wrap1 SE5 (i2c5 @ 0x00a94000) Dual-Mode FIFO + SE-DMA Driver.
 *
 * Pure freestanding C11 (-mgeneral-regs-only):
 *   - Zero heap allocations
 *   - Zero static mutable globals (__DATA_rw == 0 B)
 *   - Strictly bounded polls on every wait loop
 */
#include "EldenI2c5Dma.h"
#include <string.h>

/* GENI M_CMD0 / M_IRQ bits (verified against Linux drivers/i2c/busses/i2c-qcom-geni.c) */
#define GENI_M_CMD_DONE       (1u << 0)
#define GENI_M_CMD_OVERRUN    (1u << 1)
#define GENI_M_ILLEGAL_CMD    (1u << 2)
#define GENI_M_CMD_FAILURE    (1u << 3)
#define GENI_M_CMD_CANCEL     (1u << 4)
#define GENI_M_CMD_ABORT      (1u << 5)
#define GENI_M_GP_IRQ_0       (1u << 9)  /* NACK */
#define GENI_M_GP_IRQ_1       (1u << 10) /* BUS_PROTO */
#define GENI_M_GP_IRQ_3       (1u << 12) /* ARB_LOST */
#define GENI_M_GP_IRQ_4       (1u << 13) /* GP4 */
#define GENI_M_TX_WATERMARK   (1u << 30)
#define GENI_M_RX_WATERMARK   (1u << 26)
#define GENI_M_RX_LAST        (1u << 27)
#define GENI_M_CMD_ACTIVE     (1u << 0)
#define GENI_CMD_CTRL_CANCEL  (1u << 1)
#define GENI_CMD_CTRL_ABORT   (1u << 2)

#define GENI_M_ERRORS \
    (GENI_M_CMD_OVERRUN | GENI_M_ILLEGAL_CMD | GENI_M_CMD_FAILURE | \
     GENI_M_GP_IRQ_0 | GENI_M_GP_IRQ_1 | GENI_M_GP_IRQ_3 | GENI_M_GP_IRQ_4)

#define GENI_M_IRQ_FIFO_WANTED \
    (GENI_M_CMD_DONE | GENI_M_CMD_CANCEL | GENI_M_CMD_ABORT | \
     GENI_M_ERRORS | GENI_M_TX_WATERMARK | GENI_M_RX_WATERMARK | GENI_M_RX_LAST)

#define GENI_M_IRQ_DMA_WANTED \
    (GENI_M_CMD_DONE | GENI_M_CMD_CANCEL | GENI_M_CMD_ABORT | GENI_M_ERRORS)

#define GENI_M_IRQ_OWNED \
    (GENI_M_IRQ_FIFO_WANTED | (1u << 28) | (1u << 29) | (1u << 31))

#define GENI_OP_WRITE         1u
#define GENI_OP_READ          2u
#define GENI_STOP_STRETCH     (1u << 2)

static inline uint32_t rd32(const EldenI2c5Bus *b, enum EldenI2c5Win w, uint32_t off)
{
    return b->io.read32(b->io.ctx, w, off);
}

static inline void wr32(const EldenI2c5Bus *b, enum EldenI2c5Win w, uint32_t off, uint32_t val)
{
    b->io.write32(b->io.ctx, w, off, val);
}

static inline void udelay(const EldenI2c5Bus *b, unsigned us)
{
    if (b->io.delay_us) b->io.delay_us(b->io.ctx, us);
}

static inline void mb(const EldenI2c5Bus *b)
{
    if (b->io.barrier) b->io.barrier(b->io.ctx);
}

static bool cbcr_running(uint32_t v, bool hw_ctl)
{
    return v != UINT32_MAX && (((v & (1u << 31)) == 0u) || (hw_ctl && (v & (1u << 1)) != 0u));
}

static int tlmm_configure_i2c_pin(const EldenI2c5Bus *b, enum EldenI2c5Win w)
{
    const uint32_t cur = rd32(b, w, ELDEN_I2C5_TLMM_CFG);
    if (cur == UINT32_MAX) return ELDEN_I2C5_ERR_IO;
    uint32_t cfg = cur & ~ELDEN_I2C5_TLMM_OWNED_MASK;
    if (cur & ELDEN_I2C5_TLMM_EGPIO_PRESENT) {
        cfg |= ELDEN_I2C5_TLMM_EGPIO_PRESENT | ELDEN_I2C5_TLMM_EGPIO_ENABLE;
    }
    /* func 1 = qup1_se5, 2 mA drive (code 0), pull-up, I2C pull enabled */
    cfg |= (1u << ELDEN_I2C5_TLMM_FUNC_SHIFT) | ELDEN_I2C5_TLMM_PULL_UP | ELDEN_I2C5_TLMM_I2C_PULL;
    if (cfg != cur) {
        wr32(b, w, ELDEN_I2C5_TLMM_CFG, cfg);
        mb(b);
    }
    return ELDEN_I2C5_OK;
}

static void geni_dma_fsm_reset(const EldenI2c5Bus *b, bool is_tx)
{
    const uint32_t rst_reg = is_tx ? ELDEN_I2C5_DMA_TX_FSM_RST : ELDEN_I2C5_DMA_RX_FSM_RST;
    const uint32_t st_reg  = is_tx ? ELDEN_I2C5_DMA_TX_IRQ_STAT : ELDEN_I2C5_DMA_RX_IRQ_STAT;
    const uint32_t clr_reg = is_tx ? ELDEN_I2C5_DMA_TX_IRQ_CLR : ELDEN_I2C5_DMA_RX_IRQ_CLR;

    wr32(b, EldenI2c5WinSe, rst_reg, 1u);
    mb(b);
    for (unsigned n = 0; n < 200u; ++n) {
        const uint32_t st = rd32(b, EldenI2c5WinSe, st_reg);
        if (st != UINT32_MAX && (st & ELDEN_I2C5_DMA_RESET_DONE) != 0u) {
            wr32(b, EldenI2c5WinSe, clr_reg, st);
            return;
        }
        udelay(b, 10u);
    }
    wr32(b, EldenI2c5WinSe, clr_reg, 0xffffffffu);
}

static void geni_abort_if_busy(const EldenI2c5Bus *b)
{
    const uint32_t st = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_STATUS);
    if (st == UINT32_MAX || (st & GENI_M_CMD_ACTIVE) == 0u) {
        return;
    }
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_CMD_CTRL, GENI_CMD_CTRL_CANCEL);
    for (unsigned n = 0; n < 200u; ++n) {
        const uint32_t irq = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_STATUS);
        if (irq != UINT32_MAX && irq != 0u) {
            wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, irq);
            if (irq & GENI_M_CMD_CANCEL) return;
        }
        udelay(b, 10u);
    }
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
    for (unsigned n = 0; n < 200u; ++n) {
        const uint32_t irq = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_STATUS);
        if (irq != UINT32_MAX && irq != 0u) {
            wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, irq);
            if (irq & GENI_M_CMD_ABORT) break;
        }
        udelay(b, 10u);
    }
}

int elden_i2c5_init_ctx(EldenI2c5Bus *bus, const EldenI2c5Io *io,
                        const EldenI2c5DmaBuf *dma_buf, bool use_100khz)
{
    if (!bus || !io || !io->read32 || !io->write32 || !io->gcc_lock) {
        return ELDEN_I2C5_ERR_INVAL;
    }
    memset(bus, 0, sizeof(*bus));
    bus->io = *io;
    bus->use_100khz = use_100khz;
    if (dma_buf && dma_buf->tx_virt && dma_buf->rx_virt &&
        dma_buf->tx_phys != 0ULL && dma_buf->rx_phys != 0ULL &&
        dma_buf->capacity >= ELDEN_I2C5_MAX_XFER_BYTES) {
        bus->dma = *dma_buf;
        bus->has_dma_buf = true;
    }
    return ELDEN_I2C5_OK;
}

int elden_i2c5_acquire(EldenI2c5Bus *bus)
{
    if (!bus || !bus->io.read32 || !bus->io.write32 || !bus->io.gcc_lock) {
        return ELDEN_I2C5_ERR_INVAL;
    }
    if (bus->ready) return ELDEN_I2C5_OK;

    /* 1. Ensure gcc_qupv3_wrap1_s5_clk_src (0x18518) is at 19.2 MHz BI_TCXO bypass. */
    const uint32_t rcg_cmd = rd32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_S5_RCG_CMD);
    const uint32_t rcg_cfg = rd32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_S5_RCG_CFG);
    if (rcg_cmd == UINT32_MAX || rcg_cfg == UINT32_MAX) return ELDEN_I2C5_ERR_IO;
    if ((rcg_cfg & 0x371fu) > 1u) {
        wr32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_S5_RCG_CMD, rcg_cmd | 2u);
        wr32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_S5_RCG_CFG, rcg_cfg & ~0x371fu);
        wr32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_S5_RCG_CMD,
             rd32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_S5_RCG_CMD) | 1u);
        unsigned n = 0;
        while ((rd32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_S5_RCG_CMD) & 1u) && n++ < 200u) {
            udelay(bus, 10u);
        }
        wr32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_S5_RCG_CMD,
             rd32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_S5_RCG_CMD) & ~2u);
        if (n >= 200u) return ELDEN_I2C5_ERR_TIMEOUT;
    }

    /* 2. Vote GCC 0x52008: Wrap1 common (BIT 18..21) + SE5 (BIT 27) under sm8750_gcc_vote_owner. */
    if (bus->io.gcc_lock(bus->io.ctx, true) != 0) return ELDEN_I2C5_ERR_BUSY;
    const uint32_t live = rd32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_VOTE);
    if (live == UINT32_MAX) {
        (void)bus->io.gcc_lock(bus->io.ctx, false);
        return ELDEN_I2C5_ERR_IO;
    }
    const uint32_t want = ELDEN_I2C5_GCC_WRAP1_COMMON | ELDEN_I2C5_GCC_WRAP1_SE5_BIT;
    bus->added_votes = want & ~live;
    const uint32_t next = live | want;
    if (next != live) {
        wr32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_VOTE, next);
        mb(bus);
    }
    const bool vote_ok = (rd32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_VOTE) == next);
    const int uerr = bus->io.gcc_lock(bus->io.ctx, false);
    if (!vote_ok || uerr != 0) {
        bus->added_votes = 0;
        return ELDEN_I2C5_ERR_IO;
    }
    bus->clocks_on = true;

    /* 3. Poll Wrap1 AHB/Core/SE5 branches until running (bounded 20 ms each). */
    static const struct { uint32_t reg; bool hw_ctl; } kBranches[5] = {
        { ELDEN_I2C5_GCC_WRAP1_HALT_MAHB, true  },
        { ELDEN_I2C5_GCC_WRAP1_HALT_SAHB, true  },
        { ELDEN_I2C5_GCC_WRAP1_HALT_CORE, false },
        { ELDEN_I2C5_GCC_WRAP1_HALT_C2X,  false },
        { ELDEN_I2C5_GCC_WRAP1_HALT_S5,   false },
    };
    for (unsigned i = 0; i < 5u; ++i) {
        bool up = false;
        for (unsigned n = 0; n < 2000u; ++n) {
            if (cbcr_running(rd32(bus, EldenI2c5WinGcc, kBranches[i].reg), kBranches[i].hw_ctl)) {
                up = true;
                break;
            }
            udelay(bus, 10u);
        }
        if (!up) {
            (void)elden_i2c5_release(bus);
            return ELDEN_I2C5_ERR_TIMEOUT;
        }
    }

    /* 4. Configure I2C5 pins: GPIO 52 (SDA), GPIO 53 (SCL), func 1 (qup1_se5), 2 mA, pull-up. */
    if (tlmm_configure_i2c_pin(bus, EldenI2c5WinTlmmSda) != ELDEN_I2C5_OK ||
        tlmm_configure_i2c_pin(bus, EldenI2c5WinTlmmScl) != ELDEN_I2C5_OK) {
        (void)elden_i2c5_release(bus);
        return ELDEN_I2C5_ERR_IO;
    }

    /* 5. Verify GENI I2C firmware on SE5 and select FIFO vs GENI SE-DMA based on IF_DISABLE_RO! */
    bus->se_fw = rd32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_FW_REVISION);
    bus->if_disable = rd32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_IF_DISABLE);
    if (bus->se_fw == UINT32_MAX || bus->if_disable == UINT32_MAX ||
        ((bus->se_fw >> 8) & 0xffu) != ELDEN_I2C5_PROTO_I2C) {
        (void)elden_i2c5_release(bus);
        return ELDEN_I2C5_ERR_NODEV;
    }

    const bool fifo_disabled = (bus->if_disable & ELDEN_I2C5_IF_DISABLE_FIFO) != 0u;
    if (fifo_disabled && !bus->has_dma_buf) {
        /* SE5 is DMA-locked on TB322FC and caller supplied no SE-DMA bounce buffer. */
        (void)elden_i2c5_release(bus);
        return ELDEN_I2C5_ERR_NODEV;
    }

    geni_abort_if_busy(bus);

    /* Ensure core/DMA clocks, default output state, and bus timing are initialized. */
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_CGC_CTRL,
         rd32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_CGC_CTRL) | 0x7fu);
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_DMA_GENERAL_CFG,
         rd32(bus, EldenI2c5WinSe, ELDEN_I2C5_DMA_GENERAL_CFG) | ELDEN_I2C5_DMA_CFG_DEFAULTS);
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_OUTPUT_CTRL, 0x7fu);
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_FORCE_DEFAULT, 1u);
    /* Disable GSI event routing so SE5 runs cleanly under APPS polled FIFO or SE-DMA. */
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GSI_EVENT_EN, 0u);
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_CLK_SEL, 0u);

    if ((rd32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_CLK_CFG) & 1u) == 0u ||
        rd32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_SCL_COUNTERS) == 0u) {
        wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_CLK_CFG,
             bus->use_100khz ? ELDEN_I2C5_CLK_100K : ELDEN_I2C5_CLK_400K);
        wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_SCL_COUNTERS,
             bus->use_100khz ? ELDEN_I2C5_SCL_100K : ELDEN_I2C5_SCL_400K);
    }

    /* 8-bit words, 4 bytes per 32-bit word, LSB first (matches Linux i2c-qcom-geni.c). */
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_PACK0, 0x7f8feu);
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_PACK1, 0xffefeu);
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_RX_PACK0, 0x7f8feu);
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_RX_PACK1, 0xffefeu);
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_BYTE_GRAN, 0u);
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_WATERMARK, 0u);
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_SE_IRQ_EN, 0u); /* poll mode: keep GIC SPI 358 masked */
    wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, 0xffffffffu);

    if (fifo_disabled) {
        wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_DMA_MODE, 1u);
        wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_DMA_TX_IRQ_CLR, 0xffffffffu);
        wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_DMA_RX_IRQ_CLR, 0xffffffffu);
        wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_DMA_TX_IRQ_EN_SET, ELDEN_I2C5_DMA_IRQ_WANTED);
        wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_DMA_RX_IRQ_EN_SET, ELDEN_I2C5_DMA_IRQ_WANTED);
        wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_EN, GENI_M_IRQ_DMA_WANTED);
        bus->mode = EldenI2c5ModeSeDma;
    } else {
        wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_DMA_MODE, 0u);
        wr32(bus, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_EN, GENI_M_IRQ_FIFO_WANTED);
        bus->mode = EldenI2c5ModeFifo;
    }
    mb(bus);

    bus->ready = true;
    return ELDEN_I2C5_OK;
}

int elden_i2c5_release(EldenI2c5Bus *bus)
{
    if (!bus || !bus->clocks_on) return ELDEN_I2C5_OK;
    bus->ready = false;
    bus->clocks_on = false;
    bus->mode = EldenI2c5ModeUninit;
    if (!bus->added_votes) return ELDEN_I2C5_OK;

    if (bus->io.gcc_lock(bus->io.ctx, true) != 0) return ELDEN_I2C5_ERR_BUSY;
    const uint32_t live = rd32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_VOTE);
    const uint32_t s7   = rd32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_S7_VOTE);
    uint32_t drop = bus->added_votes;
    if (live != UINT32_MAX) {
        const bool sibling_active = ((live & ELDEN_I2C5_GCC_WRAP1_SIBLINGS) != 0u) ||
                                    (s7 != UINT32_MAX && (s7 & ELDEN_I2C5_GCC_WRAP1_S7_BIT) != 0u);
        if (sibling_active) drop &= ~ELDEN_I2C5_GCC_WRAP1_COMMON;
        const uint32_t next = live & ~drop;
        if (next != live) {
            wr32(bus, EldenI2c5WinGcc, ELDEN_I2C5_GCC_WRAP1_VOTE, next);
            mb(bus);
        }
    }
    bus->added_votes = 0;
    return bus->io.gcc_lock(bus->io.ctx, false) == 0 ? ELDEN_I2C5_OK : ELDEN_I2C5_ERR_IO;
}

/* ---------------- Polled FIFO transfer path (if_disable & 1 == 0) ---------------- */

static int i2c5_fifo_tx(EldenI2c5Bus *b, uint8_t addr7, const uint8_t *bytes,
                        uint32_t len, bool hold_stop)
{
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_LEN, len);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_CMD0,
         (GENI_OP_WRITE << 27) | ((uint32_t)(addr7 & 0x7fu) << 9) |
         (hold_stop ? GENI_STOP_STRETCH : 0u));
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_WATERMARK, 1u);
    mb(b);

    uint32_t sent = 0;
    for (unsigned n = 0; n < 2000u; ++n) {
        const uint32_t st = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_STATUS);
        if (st == UINT32_MAX || (st & ~GENI_M_IRQ_OWNED) != 0u) {
            b->last_m_irq = st;
            b->ready = false;
            return ELDEN_I2C5_ERR_IO;
        }
        if (st) wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, st);
        if (st & GENI_M_ERRORS) {
            b->last_m_irq = st;
            wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_WATERMARK, 0u);
            geni_abort_if_busy(b);
            return ELDEN_I2C5_ERR_IO;
        }
        if (sent < len && (st & GENI_M_TX_WATERMARK)) {
            uint32_t w = 0;
            for (unsigned k = 0; k < 4u && sent < len; ++k, ++sent) {
                w |= ((uint32_t)bytes[sent]) << (8u * k);
            }
            wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_FIFO, w);
            if (sent >= len) {
                wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_WATERMARK, 0u);
            }
        }
        if (st & GENI_M_CMD_DONE) {
            wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_WATERMARK, 0u);
            return (sent == len) ? ELDEN_I2C5_OK : ELDEN_I2C5_ERR_IO;
        }
        udelay(b, 10u);
    }
    b->last_m_irq = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_STATUS);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_WATERMARK, 0u);
    geni_abort_if_busy(b);
    return ELDEN_I2C5_ERR_TIMEOUT;
}

static int i2c5_fifo_rx(EldenI2c5Bus *b, uint8_t addr7, uint8_t *buf, uint32_t len)
{
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_RX_LEN, len);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_CMD0,
         (GENI_OP_READ << 27) | ((uint32_t)(addr7 & 0x7fu) << 9));
    mb(b);

    uint32_t got = 0;
    for (unsigned n = 0; n < 2000u; ++n) {
        const uint32_t st = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_STATUS);
        if (st == UINT32_MAX || (st & ~GENI_M_IRQ_OWNED) != 0u) {
            b->last_m_irq = st;
            b->ready = false;
            return ELDEN_I2C5_ERR_IO;
        }
        if (st) wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, st);
        if (st & GENI_M_ERRORS) {
            b->last_m_irq = st;
            geni_abort_if_busy(b);
            return ELDEN_I2C5_ERR_IO;
        }
        if (st & (GENI_M_RX_WATERMARK | GENI_M_RX_LAST | GENI_M_CMD_DONE)) {
            uint32_t rfs = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_RX_FIFO_STATUS);
            uint32_t words = rfs & 0x1ffffffu;
            while (words > 0u && got < len) {
                const uint32_t w = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_RX_FIFO);
                for (unsigned k = 0; k < 4u && got < len; ++k, ++got) {
                    buf[got] = (uint8_t)((w >> (8u * k)) & 0xffu);
                }
                --words;
            }
        }
        if (st & GENI_M_CMD_DONE) {
            return (got == len) ? ELDEN_I2C5_OK : ELDEN_I2C5_ERR_IO;
        }
        udelay(b, 10u);
    }
    b->last_m_irq = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_STATUS);
    geni_abort_if_busy(b);
    return ELDEN_I2C5_ERR_TIMEOUT;
}

/* ---------------- Polled GENI SE-DMA transfer path (if_disable & 1 == 1) ---------------- */

static int i2c5_sedma_tx(EldenI2c5Bus *b, uint8_t addr7, const uint8_t *bytes,
                         uint32_t len, bool hold_stop)
{
    memcpy(b->dma.tx_virt, bytes, len);
    if (b->io.cache_clean) {
        b->io.cache_clean(b->io.ctx, b->dma.tx_phys, len);
    }
    mb(b);

    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_TX_IRQ_CLR, 0xffffffffu);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_TX_LEN, len);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_CMD0,
         (GENI_OP_WRITE << 27) | ((uint32_t)(addr7 & 0x7fu) << 9) |
         (hold_stop ? GENI_STOP_STRETCH : 0u));

    /* Program GENI SE-DMA TX channel; writing TX_LEN triggers DMA fetch. */
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_TX_PTR_L, (uint32_t)(b->dma.tx_phys & 0xffffffffULL));
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_TX_PTR_H, (uint32_t)(b->dma.tx_phys >> 32));
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_TX_ATTR, 0u);
    mb(b);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_TX_LEN, len);
    mb(b);

    bool dma_done = false;
    bool cmd_done = false;
    for (unsigned n = 0; n < 2000u; ++n) {
        const uint32_t dst = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_TX_IRQ_STAT);
        const uint32_t mst = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_STATUS);
        if (dst == UINT32_MAX || mst == UINT32_MAX) {
            b->last_dma_irq = dst;
            b->last_m_irq = mst;
            b->ready = false;
            return ELDEN_I2C5_ERR_IO;
        }
        if (dst) wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_TX_IRQ_CLR, dst);
        if (mst) wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, mst);

        if ((dst & ELDEN_I2C5_DMA_SBE) != 0u || (mst & GENI_M_ERRORS) != 0u) {
            b->last_dma_irq = dst;
            b->last_m_irq = mst;
            geni_abort_if_busy(b);
            geni_dma_fsm_reset(b, true);
            return ELDEN_I2C5_ERR_IO;
        }
        if (dst & (ELDEN_I2C5_DMA_DONE | ELDEN_I2C5_DMA_EOT)) dma_done = true;
        if (mst & GENI_M_CMD_DONE) cmd_done = true;
        if (dma_done && cmd_done) {
            return ELDEN_I2C5_OK;
        }
        udelay(b, 10u);
    }

    b->last_dma_irq = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_TX_IRQ_STAT);
    b->last_m_irq   = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_STATUS);
    geni_abort_if_busy(b);
    geni_dma_fsm_reset(b, true);
    return ELDEN_I2C5_ERR_TIMEOUT;
}

static int i2c5_sedma_rx(EldenI2c5Bus *b, uint8_t addr7, uint8_t *buf, uint32_t len)
{
    memset(b->dma.rx_virt, 0, len);
    if (b->io.cache_clean) {
        b->io.cache_clean(b->io.ctx, b->dma.rx_phys, len);
    }
    mb(b);

    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_RX_IRQ_CLR, 0xffffffffu);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_RX_LEN, len);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_CMD0,
         (GENI_OP_READ << 27) | ((uint32_t)(addr7 & 0x7fu) << 9));

    /* Program GENI SE-DMA RX channel; writing RX_LEN arms DMA receive buffer. */
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_RX_PTR_L, (uint32_t)(b->dma.rx_phys & 0xffffffffULL));
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_RX_PTR_H, (uint32_t)(b->dma.rx_phys >> 32));
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_RX_ATTR, 0u);
    mb(b);
    wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_RX_LEN, len);
    mb(b);

    bool dma_done = false;
    bool cmd_done = false;
    for (unsigned n = 0; n < 2000u; ++n) {
        const uint32_t dst = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_RX_IRQ_STAT);
        const uint32_t mst = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_STATUS);
        if (dst == UINT32_MAX || mst == UINT32_MAX) {
            b->last_dma_irq = dst;
            b->last_m_irq = mst;
            b->ready = false;
            return ELDEN_I2C5_ERR_IO;
        }
        if (dst) wr32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_RX_IRQ_CLR, dst);
        if (mst) wr32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_CLEAR, mst);

        if ((dst & ELDEN_I2C5_DMA_SBE) != 0u || (mst & GENI_M_ERRORS) != 0u) {
            b->last_dma_irq = dst;
            b->last_m_irq = mst;
            geni_abort_if_busy(b);
            geni_dma_fsm_reset(b, false);
            return ELDEN_I2C5_ERR_IO;
        }
        if (dst & (ELDEN_I2C5_DMA_DONE | ELDEN_I2C5_DMA_EOT)) dma_done = true;
        if (mst & GENI_M_CMD_DONE) cmd_done = true;
        if (dma_done && cmd_done) {
            if (b->io.cache_invalidate) {
                b->io.cache_invalidate(b->io.ctx, b->dma.rx_phys, len);
            }
            mb(b);
            memcpy(buf, b->dma.rx_virt, len);
            return ELDEN_I2C5_OK;
        }
        udelay(b, 10u);
    }

    b->last_dma_irq = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_DMA_RX_IRQ_STAT);
    b->last_m_irq   = rd32(b, EldenI2c5WinSe, ELDEN_I2C5_GENI_M_IRQ_STATUS);
    geni_abort_if_busy(b);
    geni_dma_fsm_reset(b, false);
    return ELDEN_I2C5_ERR_TIMEOUT;
}

int elden_i2c5_write_reg(EldenI2c5Bus *bus, uint8_t addr7, uint8_t reg, const uint8_t *data, uint32_t len)
{
    if (!bus || !data || len == 0u || len >= ELDEN_I2C5_MAX_XFER_BYTES || addr7 > 0x7fu) {
        return ELDEN_I2C5_ERR_INVAL;
    }
    if (!bus->ready) return ELDEN_I2C5_ERR_NODEV;

    uint8_t frame[ELDEN_I2C5_MAX_XFER_BYTES];
    frame[0] = reg;
    memcpy(frame + 1u, data, len);

    ++bus->transfers;
    const int rc = (bus->mode == EldenI2c5ModeSeDma)
                       ? i2c5_sedma_tx(bus, addr7, frame, len + 1u, false)
                       : i2c5_fifo_tx(bus, addr7, frame, len + 1u, false);
    if (rc != ELDEN_I2C5_OK) ++bus->failures;
    return rc;
}

int elden_i2c5_read_reg(EldenI2c5Bus *bus, uint8_t addr7, uint8_t reg, uint8_t *buf, uint32_t len)
{
    if (!bus || !buf || len == 0u || len > ELDEN_I2C5_MAX_XFER_BYTES || addr7 > 0x7fu) {
        return ELDEN_I2C5_ERR_INVAL;
    }
    if (!bus->ready) return ELDEN_I2C5_ERR_NODEV;

    ++bus->transfers;
    int rc = (bus->mode == EldenI2c5ModeSeDma)
                 ? i2c5_sedma_tx(bus, addr7, &reg, 1u, true)
                 : i2c5_fifo_tx(bus, addr7, &reg, 1u, true);
    if (rc != ELDEN_I2C5_OK) {
        ++bus->failures;
        return rc;
    }

    rc = (bus->mode == EldenI2c5ModeSeDma)
             ? i2c5_sedma_rx(bus, addr7, buf, len)
             : i2c5_fifo_rx(bus, addr7, buf, len);
    if (rc != ELDEN_I2C5_OK) ++bus->failures;
    return rc;
}

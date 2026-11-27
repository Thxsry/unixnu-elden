/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan test suite for:
 *   1. Root cause & fix of `ptn_rc=-19` (GENI_IF_DISABLE_RO bit 0 = 1 on QUPv3 Wrap1 SE5 0x00a94000):
 *        - Reproduces -19 when SE-DMA bounce buffer is absent & FIFO_IF_DISABLE=1
 *        - Verifies SE-DMA TX/RX path succeeds for PTN3222 @ 0x4f (ID 0x223211 + tuning readback)
 *          and FSA4480 @ 0x43/0x42 when FIFO_IF_DISABLE=1
 *        - Verifies FIFO path still works when FIFO_IF_DISABLE=0
 *        - Verifies NACK (GP_IRQ_0), DMA SBE (AHB error), and timeout recovery (CANCEL/ABORT/FSM_RST)
 *        - Verifies GCC Wrap1 sibling-safe vote release (preserves common bits 18..21 when
 *          Touch SPI4 bit 26 or Haptics I2C6 bit 28 is active)
 *   2. Real SM8750 PMIC GLINK USBC_PAN (owner 32780, USBC_NOTIFY_IND = 0x16) parsing in EldenUsbTypecRole
 */
#include "EldenI2c5Dma.h"
#include "EldenUsbTypecRole.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_tests = 0;
static unsigned g_checks = 0;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define RUN_TEST(fn) do { ++g_tests; fn(); } while (0)

/* ============================================================================
 * Mock SM8750 QUPv3 Wrap1 SE5 (0x00a94000) supporting BOTH FIFO & SE-DMA
 * ============================================================================ */
typedef struct {
    uint32_t gcc[ELDEN_I2C5_GCC_BYTES / 4u];
    uint32_t tlmm_sda[2];
    uint32_t tlmm_scl[2];
    uint32_t se[ELDEN_I2C5_SE_BYTES / 4u];

    uint8_t  dma_mem[512];
    uint64_t dma_base_pa;
    unsigned cache_clean_calls;
    unsigned cache_inval_calls;

    /* Simulated I2C5 slave register files */
    uint8_t ptn_regs[256]; /* 0x4f: NXP PTN3222DUK */
    uint8_t fsa_regs[256]; /* 0x43: ON Semi FSA4480 */
    uint8_t cur_slave;
    uint8_t cur_reg;
    uint32_t cur_op;
    uint32_t cur_len;
    bool gcc_locked;

    /* Fault injection knobs */
    bool inject_nack;
    bool inject_dma_sbe;
    bool inject_timeout;
    unsigned tx_fsm_resets;
    unsigned rx_fsm_resets;
    unsigned m_cancels;
    unsigned m_aborts;
} MockSe5;

static void mock_se5_init(MockSe5 *m, bool fifo_disabled, uint32_t extra_wrap1_siblings)
{
    memset(m, 0, sizeof(*m));
    m->dma_base_pa = 0x80200000ULL;

    /* Wrap1 branches initially off until GCC vote sets bits */
    m->gcc[ELDEN_I2C5_GCC_WRAP1_VOTE / 4u]      = extra_wrap1_siblings;
    m->gcc[ELDEN_I2C5_GCC_WRAP1_HALT_MAHB / 4u] = (1u << 31);
    m->gcc[ELDEN_I2C5_GCC_WRAP1_HALT_SAHB / 4u] = (1u << 31);
    m->gcc[ELDEN_I2C5_GCC_WRAP1_HALT_CORE / 4u] = (1u << 31);
    m->gcc[ELDEN_I2C5_GCC_WRAP1_HALT_C2X  / 4u] = (1u << 31);
    m->gcc[ELDEN_I2C5_GCC_WRAP1_HALT_S5   / 4u] = (1u << 31);

    /* Authentic TB322FC SE5 firmware revision: proto 3 (I2C) + IF_DISABLE_RO bit 0! */
    m->se[ELDEN_I2C5_GENI_FW_REVISION / 4u] = 0x00000304u;
    m->se[ELDEN_I2C5_GENI_IF_DISABLE / 4u]  = fifo_disabled ? 1u : 0u;

    /* PTN3222DUK @ 0x4f default registers */
    m->ptn_regs[0x14] = 0x22u;
    m->ptn_regs[0x15] = 0x32u;
    m->ptn_regs[0x16] = 0x11u;
    m->ptn_regs[0x06] = 0x10u;
    m->ptn_regs[0x07] = 0x11u;
    m->ptn_regs[0x08] = 0x12u;
    m->ptn_regs[0x0a] = 0x00u;

    /* FSA4480 @ 0x43 default registers */
    m->fsa_regs[0x00] = 0x09u;
    m->fsa_regs[0x04] = 0x98u;
    m->fsa_regs[0x05] = 0x18u;
}

static uint8_t *slave_regs(MockSe5 *m, uint8_t addr)
{
    if (addr == 0x4fu) return m->ptn_regs;
    if (addr == 0x43u) return m->fsa_regs;
    return NULL;
}

static uint8_t *dma_pa_to_ptr(MockSe5 *m, uint64_t pa, uint32_t len)
{
    if (pa < m->dma_base_pa || pa + len > m->dma_base_pa + sizeof(m->dma_mem)) return NULL;
    return m->dma_mem + (pa - m->dma_base_pa);
}

static uint32_t mock_se5_rd32(void *ctx, enum EldenI2c5Win w, uint32_t off)
{
    MockSe5 *m = (MockSe5 *)ctx;
    switch (w) {
    case EldenI2c5WinGcc:     return m->gcc[off / 4u];
    case EldenI2c5WinTlmmSda: return m->tlmm_sda[off / 4u];
    case EldenI2c5WinTlmmScl: return m->tlmm_scl[off / 4u];
    case EldenI2c5WinSe: {
        if (off == ELDEN_I2C5_GENI_RX_FIFO) {
            uint8_t *regs = slave_regs(m, m->cur_slave);
            uint32_t val = 0;
            if (regs) {
                for (unsigned i = 0; i < 4u && i < m->cur_len; ++i) {
                    val |= ((uint32_t)regs[(uint8_t)(m->cur_reg + i)]) << (8u * i);
                }
            }
            m->se[ELDEN_I2C5_GENI_RX_FIFO_STATUS / 4u] = 0u;
            return val;
        }
        return m->se[off / 4u];
    }
    default: return UINT32_MAX;
    }
}

static void mock_se5_wr32(void *ctx, enum EldenI2c5Win w, uint32_t off, uint32_t val)
{
    MockSe5 *m = (MockSe5 *)ctx;
    if (w == EldenI2c5WinGcc) {
        m->gcc[off / 4u] = val;
        if (off == ELDEN_I2C5_GCC_WRAP1_VOTE) {
            if (val & (1u << 18)) m->gcc[ELDEN_I2C5_GCC_WRAP1_HALT_MAHB / 4u] = 0u;
            if (val & (1u << 19)) m->gcc[ELDEN_I2C5_GCC_WRAP1_HALT_SAHB / 4u] = 0u;
            if (val & (1u << 20)) m->gcc[ELDEN_I2C5_GCC_WRAP1_HALT_CORE / 4u] = 0u;
            if (val & (1u << 21)) m->gcc[ELDEN_I2C5_GCC_WRAP1_HALT_C2X  / 4u] = 0u;
            if (val & ELDEN_I2C5_GCC_WRAP1_SE5_BIT) m->gcc[ELDEN_I2C5_GCC_WRAP1_HALT_S5 / 4u] = 0u;
        }
        return;
    }
    if (w == EldenI2c5WinTlmmSda) { m->tlmm_sda[off / 4u] = val; return; }
    if (w == EldenI2c5WinTlmmScl) { m->tlmm_scl[off / 4u] = val; return; }
    if (w != EldenI2c5WinSe) return;

    if (off == ELDEN_I2C5_GENI_M_IRQ_CLEAR) {
        m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] &= ~val;
        return;
    }
    if (off == ELDEN_I2C5_DMA_TX_IRQ_CLR) {
        m->se[ELDEN_I2C5_DMA_TX_IRQ_STAT / 4u] &= ~val;
        return;
    }
    if (off == ELDEN_I2C5_DMA_RX_IRQ_CLR) {
        m->se[ELDEN_I2C5_DMA_RX_IRQ_STAT / 4u] &= ~val;
        return;
    }
    if (off == ELDEN_I2C5_GENI_M_CMD_CTRL) {
        if (val & (1u << 1)) {
            ++m->m_cancels;
            m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] |= (1u << 4);
            m->se[ELDEN_I2C5_GENI_STATUS / 4u] &= ~1u;
        }
        if (val & (1u << 2)) {
            ++m->m_aborts;
            m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] |= (1u << 5);
            m->se[ELDEN_I2C5_GENI_STATUS / 4u] &= ~1u;
        }
        return;
    }
    if (off == ELDEN_I2C5_DMA_TX_FSM_RST && (val & 1u)) {
        ++m->tx_fsm_resets;
        m->se[ELDEN_I2C5_DMA_TX_IRQ_STAT / 4u] |= ELDEN_I2C5_DMA_RESET_DONE;
        return;
    }
    if (off == ELDEN_I2C5_DMA_RX_FSM_RST && (val & 1u)) {
        ++m->rx_fsm_resets;
        m->se[ELDEN_I2C5_DMA_RX_IRQ_STAT / 4u] |= ELDEN_I2C5_DMA_RESET_DONE;
        return;
    }

    m->se[off / 4u] = val;

    if (off == ELDEN_I2C5_GENI_M_CMD0) {
        m->cur_op    = (val >> 27) & 0x1fu;
        m->cur_slave = (uint8_t)((val >> 9) & 0x7fu);
        m->cur_len   = (m->cur_op == 1u) ? m->se[ELDEN_I2C5_GENI_TX_LEN / 4u]
                                         : m->se[ELDEN_I2C5_GENI_RX_LEN / 4u];
        m->se[ELDEN_I2C5_GENI_STATUS / 4u] |= 1u;

        /* FIFO mode triggers on M_CMD0 / TX_WATERMARK */
        if (m->se[ELDEN_I2C5_GENI_DMA_MODE / 4u] == 0u) {
            if (m->inject_timeout) return;
            if (m->inject_nack || !slave_regs(m, m->cur_slave)) {
                m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] = (1u << 9); /* GP_IRQ_0 NACK */
                return;
            }
            if (m->cur_op == 1u) {
                m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] = (1u << 30); /* TX_WATERMARK */
            } else if (m->cur_op == 2u) {
                m->se[ELDEN_I2C5_GENI_RX_FIFO_STATUS / 4u] = 1u;
                m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] = (1u << 0) | (1u << 27);
                m->se[ELDEN_I2C5_GENI_STATUS / 4u] &= ~1u;
            }
        }
        return;
    }

    /* FIFO TX data push */
    if (off == ELDEN_I2C5_GENI_TX_FIFO) {
        uint8_t *regs = slave_regs(m, m->cur_slave);
        if (regs) {
            m->cur_reg = (uint8_t)(val & 0xffu);
            for (uint32_t i = 1u; i < m->cur_len && i < 4u; ++i) {
                regs[(uint8_t)(m->cur_reg + i - 1u)] = (uint8_t)((val >> (8u * i)) & 0xffu);
            }
        }
        m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] = (1u << 0); /* CMD_DONE */
        m->se[ELDEN_I2C5_GENI_STATUS / 4u] &= ~1u;
        return;
    }

    /* GENI SE-DMA TX trigger on DMA_TX_LEN write */
    if (off == ELDEN_I2C5_DMA_TX_LEN && val > 0u) {
        CHECK(m->se[ELDEN_I2C5_GENI_DMA_MODE / 4u] == 1u);
        CHECK(m->se[ELDEN_I2C5_GSI_EVENT_EN / 4u] == 0u);
        if (m->inject_timeout) return;
        if (m->inject_dma_sbe) {
            m->se[ELDEN_I2C5_DMA_TX_IRQ_STAT / 4u] = ELDEN_I2C5_DMA_SBE;
            return;
        }
        uint8_t *regs = slave_regs(m, m->cur_slave);
        if (m->inject_nack || !regs) {
            m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] = (1u << 9); /* NACK */
            return;
        }
        const uint64_t pa = (uint64_t)m->se[ELDEN_I2C5_DMA_TX_PTR_L / 4u] |
                            ((uint64_t)m->se[ELDEN_I2C5_DMA_TX_PTR_H / 4u] << 32);
        uint8_t *src = dma_pa_to_ptr(m, pa, val);
        CHECK(src != NULL);
        m->cur_reg = src[0];
        for (uint32_t i = 1u; i < val; ++i) {
            regs[(uint8_t)(m->cur_reg + i - 1u)] = src[i];
        }
        m->se[ELDEN_I2C5_DMA_TX_IRQ_STAT / 4u]   = ELDEN_I2C5_DMA_DONE | ELDEN_I2C5_DMA_EOT;
        m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] = (1u << 0);
        m->se[ELDEN_I2C5_GENI_STATUS / 4u] &= ~1u;
        return;
    }

    /* GENI SE-DMA RX trigger on DMA_RX_LEN write */
    if (off == ELDEN_I2C5_DMA_RX_LEN && val > 0u) {
        CHECK(m->se[ELDEN_I2C5_GENI_DMA_MODE / 4u] == 1u);
        if (m->inject_timeout) return;
        if (m->inject_dma_sbe) {
            m->se[ELDEN_I2C5_DMA_RX_IRQ_STAT / 4u] = ELDEN_I2C5_DMA_SBE;
            return;
        }
        uint8_t *regs = slave_regs(m, m->cur_slave);
        if (m->inject_nack || !regs) {
            m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] = (1u << 9);
            return;
        }
        const uint64_t pa = (uint64_t)m->se[ELDEN_I2C5_DMA_RX_PTR_L / 4u] |
                            ((uint64_t)m->se[ELDEN_I2C5_DMA_RX_PTR_H / 4u] << 32);
        uint8_t *dst = dma_pa_to_ptr(m, pa, val);
        CHECK(dst != NULL);
        for (uint32_t i = 0u; i < val; ++i) {
            dst[i] = regs[(uint8_t)(m->cur_reg + i)];
        }
        m->se[ELDEN_I2C5_DMA_RX_IRQ_STAT / 4u]   = ELDEN_I2C5_DMA_DONE | ELDEN_I2C5_DMA_EOT;
        m->se[ELDEN_I2C5_GENI_M_IRQ_STATUS / 4u] = (1u << 0);
        m->se[ELDEN_I2C5_GENI_STATUS / 4u] &= ~1u;
        return;
    }
}

static void mock_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }
static void mock_mb(void *ctx) { (void)ctx; }
static int  mock_gcc_lock(void *ctx, bool acq)
{
    MockSe5 *m = (MockSe5 *)ctx;
    if (acq) { if (m->gcc_locked) return -16; m->gcc_locked = true; return 0; }
    CHECK(m->gcc_locked);
    m->gcc_locked = false;
    return 0;
}
static void mock_clean(void *ctx, uint64_t pa, uint32_t len)
{
    (void)pa; (void)len;
    ++((MockSe5 *)ctx)->cache_clean_calls;
}
static void mock_inval(void *ctx, uint64_t pa, uint32_t len)
{
    (void)pa; (void)len;
    ++((MockSe5 *)ctx)->cache_inval_calls;
}

/* ============================================================================
 * Tests
 * ============================================================================ */

static void test_reproduce_ptn_rc_minus19_and_fix_via_sedma(void)
{
    MockSe5 hw;
    /* Touch SPI4 (BIT 26) + Haptics I2C6 (BIT 28) already voted on Wrap1, matching live boot! */
    const uint32_t siblings = ELDEN_I2C5_GCC_WRAP1_COMMON | (1u << 26) | (1u << 28);
    mock_se5_init(&hw, true /* TB322FC FIFO_IF_DISABLE=1! */, siblings);

    const EldenI2c5Io io = {
        &hw, mock_se5_rd32, mock_se5_wr32, mock_delay, mock_mb, mock_gcc_lock,
        mock_clean, mock_inval
    };

    /* 1. Without SE-DMA bounce buffer, FIFO_IF_DISABLE=1 reproduces exact -19 (-ENODEV)! */
    EldenI2c5Bus no_dma;
    CHECK(elden_i2c5_init_ctx(&no_dma, &io, NULL, true) == ELDEN_I2C5_OK);
    CHECK(elden_i2c5_acquire(&no_dma) == ELDEN_I2C5_ERR_NODEV);
    CHECK(no_dma.if_disable == 1u);
    CHECK((hw.gcc[ELDEN_I2C5_GCC_WRAP1_VOTE / 4u] & siblings) == siblings); /* sibling clocks preserved! */

    /* 2. With 32-bit SE-DMA bounce buffer, acquire switches to SE-DMA and reads PTN3222 ID 0x223211! */
    const EldenI2c5DmaBuf dma_buf = {
        hw.dma_mem, hw.dma_base_pa, hw.dma_mem + 256u, hw.dma_base_pa + 256ULL, 256u
    };
    EldenI2c5Bus bus;
    CHECK(elden_i2c5_init_ctx(&bus, &io, &dma_buf, true) == ELDEN_I2C5_OK);
    CHECK(elden_i2c5_acquire(&bus) == ELDEN_I2C5_OK);
    CHECK(bus.mode == EldenI2c5ModeSeDma);
    CHECK(hw.se[ELDEN_I2C5_GENI_DMA_MODE / 4u] == 1u);
    CHECK(hw.se[ELDEN_I2C5_GSI_EVENT_EN / 4u] == 0u);
    CHECK(hw.se[ELDEN_I2C5_GENI_CLK_CFG / 4u] == ELDEN_I2C5_CLK_100K);
    CHECK(hw.se[ELDEN_I2C5_GENI_SCL_COUNTERS / 4u] == ELDEN_I2C5_SCL_100K);

    /* Read PTN3222 3-byte ID @ 0x14..0x16 -> 0x223211 */
    uint8_t id[3] = { 0 };
    CHECK(elden_i2c5_read_reg(&bus, 0x4fu, 0x14u, id, 3u) == ELDEN_I2C5_OK);
    CHECK(id[0] == 0x22u && id[1] == 0x32u && id[2] == 0x11u);
    CHECK(hw.cache_clean_calls >= 2u && hw.cache_inval_calls >= 1u);

    /* Write & readback Long-Edge PTN3222 tuning regs (0x06=0x40, 0x07=0x22, 0x08=0x65, 0x0a=0x03) */
    CHECK(elden_i2c5_write8(&bus, 0x4fu, 0x06u, 0x40u) == ELDEN_I2C5_OK);
    CHECK(elden_i2c5_write8(&bus, 0x4fu, 0x07u, 0x22u) == ELDEN_I2C5_OK);
    CHECK(elden_i2c5_write8(&bus, 0x4fu, 0x08u, 0x65u) == ELDEN_I2C5_OK);
    CHECK(elden_i2c5_write8(&bus, 0x4fu, 0x0au, 0x03u) == ELDEN_I2C5_OK);
    uint8_t rb = 0;
    CHECK(elden_i2c5_read8(&bus, 0x4fu, 0x08u, &rb) == ELDEN_I2C5_OK && rb == 0x65u);

    /* Same SE-DMA bus also talks to FSA4480 @ 0x43 cleanly! */
    uint8_t fsa_id = 0;
    CHECK(elden_i2c5_read8(&bus, 0x43u, 0x00u, &fsa_id) == ELDEN_I2C5_OK && fsa_id == 0x09u);

    /* Release drops ONLY SE5 BIT(27), NEVER Touch BIT(26)/Haptics BIT(28) or Wrap1 common bits! */
    CHECK(elden_i2c5_release(&bus) == ELDEN_I2C5_OK);
    CHECK(hw.gcc[ELDEN_I2C5_GCC_WRAP1_VOTE / 4u] == siblings);
}

static void test_fifo_fallback_and_fault_recovery(void)
{
    /* 1. FIFO fallback when IF_DISABLE_RO == 0 (no DMA buffer needed) */
    MockSe5 hw;
    mock_se5_init(&hw, false /* FIFO enabled */, 0u);
    const EldenI2c5Io io = { &hw, mock_se5_rd32, mock_se5_wr32, mock_delay, mock_mb, mock_gcc_lock, NULL, NULL };

    EldenI2c5Bus fifo_bus;
    CHECK(elden_i2c5_init_ctx(&fifo_bus, &io, NULL, false /* 400 kHz */) == ELDEN_I2C5_OK);
    CHECK(elden_i2c5_acquire(&fifo_bus) == ELDEN_I2C5_OK);
    CHECK(fifo_bus.mode == EldenI2c5ModeFifo);
    CHECK(hw.se[ELDEN_I2C5_GENI_DMA_MODE / 4u] == 0u);
    uint8_t id[3] = { 0 };
    CHECK(elden_i2c5_read_reg(&fifo_bus, 0x4fu, 0x14u, id, 3u) == ELDEN_I2C5_OK);
    CHECK(id[0] == 0x22u && id[1] == 0x32u && id[2] == 0x11u);
    /* No siblings active -> release cleans up all added votes including Wrap1 common bits */
    CHECK(elden_i2c5_release(&fifo_bus) == ELDEN_I2C5_OK);
    CHECK(hw.gcc[ELDEN_I2C5_GCC_WRAP1_VOTE / 4u] == 0u);

    /* 2. SE-DMA NACK, SBE (AHB error), and timeout recovery with FSM_RST + CANCEL */
    mock_se5_init(&hw, true, 0u);
    const EldenI2c5DmaBuf dma_buf = {
        hw.dma_mem, hw.dma_base_pa, hw.dma_mem + 256u, hw.dma_base_pa + 256ULL, 256u
    };
    EldenI2c5Bus dma_bus;
    CHECK(elden_i2c5_init_ctx(&dma_bus, &io, &dma_buf, true) == ELDEN_I2C5_OK);
    CHECK(elden_i2c5_acquire(&dma_bus) == ELDEN_I2C5_OK);

    /* NACK on unknown slave 0x55 */
    uint8_t dummy = 0;
    CHECK(elden_i2c5_read8(&dma_bus, 0x55u, 0x00u, &dummy) == ELDEN_I2C5_ERR_IO);
    CHECK(hw.tx_fsm_resets == 1u);

    /* DMA SBE error on RX */
    hw.inject_dma_sbe = true;
    CHECK(elden_i2c5_write8(&dma_bus, 0x4fu, 0x06u, 0x40u) == ELDEN_I2C5_ERR_IO);
    CHECK(hw.tx_fsm_resets == 2u);
    hw.inject_dma_sbe = false;

    /* Timeout triggers CANCEL + FSM_RST cleanly, then subsequent healthy transfer succeeds! */
    hw.inject_timeout = true;
    CHECK(elden_i2c5_write8(&dma_bus, 0x4fu, 0x06u, 0x40u) == ELDEN_I2C5_ERR_TIMEOUT);
    CHECK(hw.tx_fsm_resets == 3u && hw.m_cancels >= 1u);
    hw.inject_timeout = false;

    CHECK(elden_i2c5_read8(&dma_bus, 0x4fu, 0x14u, &dummy) == ELDEN_I2C5_OK && dummy == 0x22u);
    CHECK(elden_i2c5_release(&dma_bus) == ELDEN_I2C5_OK);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu); p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void test_real_sm8750_usbc_pan_in_typec_role(void)
{
    EldenTypecCoordinator c;
    elden_usb_typec_init(&c);

    /* Verify owner 32778 (BATTMGR) is NEVER misparsed as AltMode! */
    uint8_t batt_msg[32] = { 0 };
    put_le32(batt_msg + 0u, 32778u); /* PMIC_GLINK_OWNER_BATTMGR */
    put_le32(batt_msg + 4u, 2u);
    put_le32(batt_msg + 8u, 0x16u);
    CHECK(elden_usb_typec_parse_glink_message(&c, batt_msg, sizeof(batt_msg), 0u) == EldenTypecParseIgnored);

    /* Real SM8750 USBC_PAN (32780) USB3+DP Combo Flipped on Long-Edge C1 (port 0) */
    uint8_t pan[32] = { 0 };
    put_le32(pan + 0u, ELDEN_GLINK_OWNER_USBC_PAN);
    put_le32(pan + 4u, ELDEN_GLINK_TYPE_NOTIFY);
    put_le32(pan + 8u, (0xff01u << 16) | ELDEN_GLINK_PAN_OP_NOTIFY_IND);
    pan[12] = 0u; /* port 0 = Long-Edge C1 */
    pan[13] = 1u; /* wire 1 = REVERSE / CC2 flipped */
    pan[14] = 3u; /* mux_ctrl 3 = USB3_DP */
    pan[18] = 0x01u; pan[19] = 0xffu; /* SVID 0xff01 */
    pan[20] = 4u | (1u << 6); /* Pin D + HPD=1 */

    CHECK(elden_usb_typec_parse_glink_message(&c, pan, sizeof(pan), 0u) == EldenTypecParseAltmodeEvt);
    EldenTypecDecision dec = elden_usb_typec_arbitrate(&c);
    CHECK(dec.connector == EldenTypecConnLongEdge);
    CHECK(dec.role == EldenTypecRoleHost);
    CHECK(dec.orientation == EldenTypecOrientFlipped);
    CHECK(dec.gpio29_level == 0u);
    CHECK(dec.needs_ptn3222_tuning == true);

    /* Disconnect (mux_ctrl = 0 = NO_CONN) cleanly clears role & orientation */
    pan[13] = 2u; /* NONE */
    pan[14] = 0u; /* NO_CONN */
    CHECK(elden_usb_typec_parse_glink_message(&c, pan, sizeof(pan), 0u) == EldenTypecParseAltmodeEvt);
    dec = elden_usb_typec_arbitrate(&c);
    CHECK(dec.connector == EldenTypecConnNone);
    CHECK(dec.role == EldenTypecRoleNone);
}

int main(void)
{
    RUN_TEST(test_reproduce_ptn_rc_minus19_and_fix_via_sedma);
    RUN_TEST(test_fifo_fallback_and_fault_recovery);
    RUN_TEST(test_real_sm8750_usbc_pan_in_typec_role);
    printf("PASS: %u tests, %u checks (0 failures)\n", g_tests, g_checks);
    return 0;
}

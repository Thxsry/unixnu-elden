/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan tests for SM8750 UART14 (QUPv3 Wrap2 SE6) RX IRQ arming and
 * S2Idle clock-gating suspend/resume in UartPlatform.c. */
#include "UartPlatform.h"
#include "EldenBluetoothBoard.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

#define GLOBAL_IRQ_REG 0xe1cu
#define GENI_IRQ_S_BIT (1u << 3)
#define RCG_ROOT_EN    2u

typedef struct {
    uint32_t gcc[0x60000 / 4];
    uint32_t pins[4];
    uint32_t se[0x4000 / 4];
    uint32_t rx_fifo_words[64];
    unsigned rx_word_head, rx_word_count;
    uint32_t rx_last_bytes; /* 0 or 4 = full last word; 1..3 = partial last word with PB_RX_FIFO_LAST */
    uint8_t  tx_seen[1024];
    unsigned tx_seen_len;
    unsigned tx_remaining;
    unsigned tx_fifo_writes;
    uint64_t us;
    bool     m_active, s_active, locked, foreign_lock, power_valid, radio_stopped;
    unsigned se_ops;
} MockUart;

static uint32_t m_rd(void *p, EldenWcnUartSpace space, uint32_t reg)
{
    MockUart *m = (MockUart *)p;
    m->us++;
    CHECK(!(reg & 3u));
    if (space == EldenWcnUartGcc) {
        CHECK(reg < sizeof(m->gcc));
        const uint32_t halts[] = {
            ELDEN_BT_HALT_M_AHB, ELDEN_BT_HALT_S_AHB, ELDEN_BT_HALT_CORE,
            ELDEN_BT_HALT_CORE_2X, ELDEN_BT_HALT_SE6
        };
        for (unsigned i = 0; i < 5u; ++i) {
            if (reg == halts[i]) {
                return ((m->gcc[ELDEN_BT_GCC_VOTE / 4] & ELDEN_BT_GCC_VOTE_MASK) == ELDEN_BT_GCC_VOTE_MASK &&
                        (m->gcc[ELDEN_BT_RCG / 4] & RCG_ROOT_EN)) ? 0u : 0x80000000u;
            }
        }
        if (reg == ELDEN_BT_RCG) {
            const uint32_t v = m->gcc[reg / 4];
            return v | ((v & RCG_ROOT_EN) ? 0u : 0x80000000u);
        }
        return m->gcc[reg / 4];
    }
    if (space == EldenWcnUartPins) {
        CHECK(reg < 0x4000u && (reg % 0x1000u) == 0u);
        return m->pins[reg / 0x1000u];
    }
    /* CRITICAL HARDWARE INVARIANT: every SE6 MMIO read requires SE6 clocks & RCG ON! */
    CHECK(reg < sizeof(m->se));
    CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & ELDEN_BT_GCC_VOTE_MASK) == ELDEN_BT_GCC_VOTE_MASK);
    CHECK((m->gcc[ELDEN_BT_RCG / 4] & RCG_ROOT_EN) == RCG_ROOT_EN);
    m->se_ops++;
    switch (reg) {
    case PB_SE_STATUS:
        return (m->m_active ? PB_STATUS_M_ACTIVE : 0u) | (m->s_active ? PB_STATUS_S_ACTIVE : 0u);
    case PB_SE_TX_FIFO_STATUS:
        return 0u;
    case PB_SE_RX_FIFO_STATUS: {
        uint32_t st = m->rx_word_count;
        if (m->rx_word_count > 0u && m->rx_last_bytes > 0u && m->rx_last_bytes < PB_BYTES_PER_WORD) {
            st |= PB_RX_FIFO_LAST | (m->rx_last_bytes << PB_RX_FIFO_LAST_SHIFT);
        }
        return st;
    }
    case PB_SE_RX_FIFO: {
        CHECK(m->rx_word_count > 0u);
        CHECK(m->se[PB_SE_RX_PACK0 / 4] == PB_PACK0_4X8 && m->se[PB_SE_RX_PACK1 / 4] == PB_PACK1_4X8);
        const uint32_t w = m->rx_fifo_words[m->rx_word_head];
        m->rx_word_head = (m->rx_word_head + 1u) % 64u;
        m->rx_word_count--;
        if (m->rx_word_count == 0u) m->rx_last_bytes = 0u;
        return w;
    }
    default:
        return m->se[reg / 4];
    }
}

static void m_wr(void *p, EldenWcnUartSpace space, uint32_t reg, uint32_t val)
{
    MockUart *m = (MockUart *)p;
    m->us++;
    CHECK(!(reg & 3u));
    if (space == EldenWcnUartGcc) {
        CHECK(reg < sizeof(m->gcc));
        if (reg == ELDEN_BT_GCC_VOTE) CHECK(m->locked);
        m->gcc[reg / 4] = (reg == ELDEN_BT_RCG) ? (val & ~0x80000001u) : val;
        return;
    }
    if (space == EldenWcnUartPins) {
        CHECK(reg < 0x4000u && (reg % 0x1000u) == 0u);
        m->pins[reg / 0x1000u] = val;
        return;
    }
    /* CRITICAL HARDWARE INVARIANT: every SE6 MMIO write requires SE6 clocks & RCG ON! */
    CHECK(reg < sizeof(m->se));
    CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & ELDEN_BT_GCC_VOTE_MASK) == ELDEN_BT_GCC_VOTE_MASK);
    CHECK((m->gcc[ELDEN_BT_RCG / 4] & RCG_ROOT_EN) == RCG_ROOT_EN);
    m->se_ops++;
    switch (reg) {
    case PB_SE_M_CMD0:
        CHECK(!m->m_active && val == PB_UART_START_TX);
        m->m_active = true;
        m->tx_remaining = m->se[PB_SE_UART_TX_TRANS_LEN / 4];
        CHECK(m->tx_remaining > 0u);
        break;
    case PB_SE_S_CMD0:
        CHECK(!m->s_active && val == PB_UART_START_RX);
        m->s_active = true;
        break;
    case PB_SE_S_CMD_CTRL:
        m->s_active = false;
        m->se[PB_SE_S_IRQ_STATUS / 4] |= PB_IRQ_CANCEL;
        break;
    case PB_SE_M_IRQ_CLEAR:
        m->se[PB_SE_M_IRQ_STATUS / 4] &= ~val;
        break;
    case PB_SE_S_IRQ_CLEAR:
        m->se[PB_SE_S_IRQ_STATUS / 4] &= ~val;
        break;
    case PB_SE_TX_FIFO: {
        CHECK(m->m_active && m->tx_remaining > 0u);
        CHECK(m->se[PB_SE_TX_PACK0 / 4] == PB_PACK0_4X8 && m->se[PB_SE_TX_PACK1 / 4] == PB_PACK1_4X8);
        m->tx_fifo_writes++;
        const unsigned take = m->tx_remaining < PB_BYTES_PER_WORD ? m->tx_remaining : PB_BYTES_PER_WORD;
        for (unsigned i = 0; i < take; ++i) {
            CHECK(m->tx_seen_len < sizeof(m->tx_seen));
            m->tx_seen[m->tx_seen_len++] = (uint8_t)(val >> (8u * i));
        }
        m->tx_remaining -= take;
        if (m->tx_remaining == 0u) {
            m->m_active = false;
            m->se[PB_SE_M_IRQ_STATUS / 4] |= PB_IRQ_DONE;
        }
        break;
    }
    default:
        m->se[reg / 4] = val;
        break;
    }
}

static uint64_t m_now_us(void *p) { return ((MockUart *)p)->us; }
static void m_delay_us(void *p, unsigned us) { ((MockUart *)p)->us += us; }
static int m_admit(void *p, EldenWcnUartAdmission op)
{
    MockUart *m = (MockUart *)p;
    if (op == EldenWcnUartRadioStopped) return m->radio_stopped ? 0 : EldenWcnUartAgain;
    return m->power_valid ? 0 : EldenWcnUartAgain;
}
static uint32_t m_parent_hz(void *p, unsigned src)
{
    (void)p;
    return src == 1u ? 600000000u : 300000000u;
}
static int m_gcc_lock(void *p, bool take)
{
    MockUart *m = (MockUart *)p;
    if (take) {
        if (m->foreign_lock || m->locked) return EldenWcnUartBusy;
        m->locked = true;
    } else {
        CHECK(m->locked);
        m->locked = false;
    }
    return 0;
}

static MockUart *setup_uart(EldenWcnUart *u)
{
    MockUart *m = (MockUart *)calloc(1, sizeof(*m));
    CHECK(m != NULL);
    m->power_valid = true;
    m->gcc[(ELDEN_BT_RCG + 4) / 4] = 0x2601u;
    m->gcc[(ELDEN_BT_RCG + 8) / 4] = 384u;
    m->gcc[(ELDEN_BT_RCG + 12) / 4] = ~(15625u - 384u) & 65535u;
    m->gcc[(ELDEN_BT_RCG + 16) / 4] = ~15625u & 65535u;
    m->gcc[ELDEN_BT_GCC_VOTE / 4] = (1u << 18); /* unrelated consumer */
    m->se[PB_SE_FW_REVISION / 4] = (2u << 8) | 0x66u;
    m->se[PB_SE_HW_PARAM_0 / 4] = (32u << 24) | (64u << 16);
    m->se[PB_SE_HW_PARAM_1 / 4] = (32u << 24) | (64u << 16);
    memset(u, 0, sizeof(*u));
    u->io = (EldenWcnUartIo){ m, m_rd, m_wr, m_now_us, m_delay_us, m_admit, m_parent_hz, m_gcc_lock };
    CHECK(elden_wcn_uart_acquire(u) == 0);
    CHECK(u->acquired && !u->suspended && m->s_active && u->rfr_ready);
    CHECK(m->se[GLOBAL_IRQ_REG / 4] == 0u);
    return m;
}

static void push_rx_bytes(MockUart *m, const uint8_t *data, size_t len)
{
    CHECK(m->rx_word_count == 0u && len > 0u);
    size_t pos = 0;
    while (pos < len) {
        CHECK(m->rx_word_count < 64u);
        uint32_t w = 0xdeadbeefu; /* fill unused upper tail bytes with non-zero poison */
        size_t take = (len - pos) < PB_BYTES_PER_WORD ? (len - pos) : PB_BYTES_PER_WORD;
        for (size_t i = 0; i < take; ++i) {
            w = (w & ~(0xffu << (8u * i))) | ((uint32_t)data[pos + i] << (8u * i));
        }
        m->rx_fifo_words[(m->rx_word_head + m->rx_word_count++) % 64u] = w;
        m->rx_last_bytes = (uint32_t)(take < PB_BYTES_PER_WORD ? take : 0u);
        pos += take;
    }
    m->se[PB_SE_S_IRQ_STATUS / 4] |= PB_IRQ_RX_LAST;
}

static void push_rx_byte(MockUart *m, uint8_t b)
{
    push_rx_bytes(m, &b, 1u);
}

int main(void)
{
    /* 1. Dark-awake RX IRQ arming keeps SE6 clock ON and catches pending FIFO/status */
    {
        EldenWcnUart u;
        MockUart *m = setup_uart(&u);

        /* Clean idle state: arming sets GLOBAL_IRQ = GENI_IRQ_S (0x8), SE6 clock stays ON */
        CHECK(elden_wcn_uart_rx_pending(&u) == 0);
        CHECK(elden_wcn_uart_rx_irq_enable(&u, true) == 0);
        CHECK(m->se[GLOBAL_IRQ_REG / 4] == GENI_IRQ_S_BIT);
        CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & ELDEN_BT_GCC_VOTE_MASK) == ELDEN_BT_GCC_VOTE_MASK);
        CHECK((m->gcc[ELDEN_BT_RCG / 4] & RCG_ROOT_EN) == RCG_ROOT_EN);

        /* Disarming clears GLOBAL_IRQ = 0 */
        CHECK(elden_wcn_uart_rx_irq_enable(&u, false) == 0);
        CHECK(m->se[GLOBAL_IRQ_REG / 4] == 0u);

        /* Stale CANCEL bit is cleared cleanly before arming */
        m->se[PB_SE_S_IRQ_STATUS / 4] |= PB_IRQ_CANCEL;
        CHECK(elden_wcn_uart_rx_irq_enable(&u, true) == 0);
        CHECK((m->se[PB_SE_S_IRQ_STATUS / 4] & PB_IRQ_CANCEL) == 0u);
        CHECK(m->se[GLOBAL_IRQ_REG / 4] == GENI_IRQ_S_BIT);
        CHECK(elden_wcn_uart_rx_irq_enable(&u, false) == 0);

        /* Incoming 0xFD (IBS_WAKE_IND): rx_pending == 1 and rx_irq_enable(true) returns 1 without arming */
        push_rx_byte(m, 0xfdu);
        CHECK(elden_wcn_uart_rx_pending(&u) == 1);
        CHECK(elden_wcn_uart_rx_irq_enable(&u, true) == 1);
        CHECK(m->se[GLOBAL_IRQ_REG / 4] == 0u);
        uint8_t b = 0; size_t got = 0;
        CHECK(elden_wcn_uart_read(&u, &b, 1, &got) == 0 && got == 1 && b == 0xfdu);
        CHECK(elden_wcn_uart_rx_pending(&u) == 0);

        m->radio_stopped = true;
        CHECK(elden_wcn_uart_release(&u) == 0);
        free(m);
    }

    /* 2. S2Idle suspend/resume WITH live Wrap2 sibling (Backlight BIT 6) preserves Wrap2 common 0x0f */
    {
        EldenWcnUart u;
        MockUart *m = setup_uart(&u);
        m->gcc[ELDEN_BT_GCC_VOTE / 4] |= (1u << 6); /* Backlight I2C10 active */
        CHECK(elden_wcn_uart_rx_irq_enable(&u, true) == 0);

        CHECK(elden_wcn_uart_suspend(&u) == 0);
        CHECK(u.suspended && !u.rfr_ready && !m->s_active);
        CHECK(m->se[GLOBAL_IRQ_REG / 4] == 0u);
        CHECK(m->se[PB_SE_UART_MANUAL_RFR / 4] == (PB_UART_RFR_MANUAL | PB_UART_RFR_NOT_READY));
        /* SE6 BIT(10) and RCG ROOT_EN gated; sibling BIT(6), common 0x0f, unrelated BIT(18) preserved */
        CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & (1u << 10)) == 0u);
        CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & 0x0fu) == 0x0fu);
        CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & (1u << 6)) != 0u);
        CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & (1u << 18)) != 0u);
        CHECK((m->gcc[ELDEN_BT_RCG / 4] & RCG_ROOT_EN) == 0u);

        /* Idempotent suspend */
        CHECK(elden_wcn_uart_suspend(&u) == 0);

        /* While suspended: zero SE MMIO touches, returns Busy without quarantining */
        const unsigned se_before = m->se_ops;
        uint8_t byte = 0xfdu; size_t got = 0;
        CHECK(elden_wcn_uart_write(&u, &byte, 1, 100) == EldenWcnUartBusy);
        CHECK(elden_wcn_uart_read(&u, &byte, 1, &got) == EldenWcnUartBusy);
        CHECK(elden_wcn_uart_flow(&u, true) == EldenWcnUartBusy);
        CHECK(elden_wcn_uart_rx_irq_enable(&u, true) == EldenWcnUartBusy);
        CHECK(elden_wcn_uart_rx_pending(&u) == EldenWcnUartBusy);
        CHECK(m->se_ops == se_before && !u.quarantined);

        /* Resume ungates clocks strictly BEFORE SE MMIO (enforced by m_rd/m_wr CHECKs!) */
        CHECK(elden_wcn_uart_resume(&u) == 0);
        CHECK(!u.suspended && u.rfr_ready && m->s_active);
        CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & ELDEN_BT_GCC_VOTE_MASK) == ELDEN_BT_GCC_VOTE_MASK);
        CHECK((m->gcc[ELDEN_BT_RCG / 4] & RCG_ROOT_EN) == RCG_ROOT_EN);
        CHECK(m->se[PB_SE_UART_MANUAL_RFR / 4] == 0u);
        CHECK(m->se[GLOBAL_IRQ_REG / 4] == 0u);

        /* Post-resume TX/RX and RX IRQ work cleanly */
        CHECK(elden_wcn_uart_write(&u, &byte, 1, 100) == 0 && m->tx_seen_len == 1 && m->tx_seen[0] == 0xfdu);
        push_rx_byte(m, 0xfcu);
        CHECK(elden_wcn_uart_read(&u, &byte, 1, &got) == 0 && got == 1 && byte == 0xfcu);
        CHECK(elden_wcn_uart_rx_irq_enable(&u, true) == 0);
        CHECK(elden_wcn_uart_rx_irq_enable(&u, false) == 0);

        /* Idempotent resume */
        CHECK(elden_wcn_uart_resume(&u) == 0);

        m->radio_stopped = true;
        CHECK(elden_wcn_uart_release(&u) == 0);
        free(m);
    }

    /* 3. S2Idle suspend WITHOUT Wrap2 siblings gates BOTH SE6 BIT(10) and Wrap2 common 0x0f;
     *    release while suspended safely ungates first! */
    {
        EldenWcnUart u;
        MockUart *m = setup_uart(&u);
        CHECK(elden_wcn_uart_suspend(&u) == 0);
        CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & ELDEN_BT_GCC_VOTE_MASK) == 0u);
        CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & (1u << 18)) != 0u);
        CHECK((m->gcc[ELDEN_BT_RCG / 4] & RCG_ROOT_EN) == 0u);

        /* Release directly from suspended state ungates clocks first and restores cleanly */
        m->radio_stopped = true;
        CHECK(elden_wcn_uart_release(&u) == 0 && !u.acquired && !u.suspended && !u.quarantined);
        CHECK((m->gcc[ELDEN_BT_GCC_VOTE / 4] & (1u << 18)) != 0u);
        free(m);
    }

    /* 4. Transient gcc_lock contention during suspend rolls back cleanly without quarantining */
    {
        EldenWcnUart u;
        MockUart *m = setup_uart(&u);
        m->foreign_lock = true;
        CHECK(elden_wcn_uart_suspend(&u) == EldenWcnUartBusy);
        CHECK(!u.suspended && !u.quarantined && m->s_active && u.rfr_ready);
        m->foreign_lock = false;
        CHECK(elden_wcn_uart_suspend(&u) == 0 && u.suspended);
        CHECK(elden_wcn_uart_resume(&u) == 0 && !u.suspended);
        m->radio_stopped = true;
        CHECK(elden_wcn_uart_release(&u) == 0);
        free(m);
    }

    /* 5. PACK_4X8 TX & RX partial-word tail handling + 679B A2DP ACL burst + sub-word rx_stash */
    {
        EldenWcnUart u;
        MockUart *m = setup_uart(&u);
        CHECK(m->se[PB_SE_TX_PACK0 / 4] == PB_PACK0_4X8 && m->se[PB_SE_TX_PACK1 / 4] == PB_PACK1_4X8);
        CHECK(m->se[PB_SE_RX_PACK0 / 4] == PB_PACK0_4X8 && m->se[PB_SE_RX_PACK1 / 4] == PB_PACK1_4X8);

        /* 5a. TX lengths 1, 2, 3, 4, 5, 6, 7, 679 (A2DP ACL MTU) verify exact bytes & 4x fewer FIFO writes */
        const size_t tx_lens[] = { 1, 2, 3, 4, 5, 6, 7, 679 };
        uint8_t tx_buf[679];
        for (size_t i = 0; i < sizeof(tx_buf); ++i) tx_buf[i] = (uint8_t)((i * 37u + 0x11u) & 0xffu);
        for (unsigned k = 0; k < sizeof(tx_lens) / sizeof(tx_lens[0]); ++k) {
            const size_t len = tx_lens[k];
            m->tx_seen_len = 0;
            m->tx_fifo_writes = 0;
            CHECK(elden_wcn_uart_write(&u, tx_buf, len, 100) == 0);
            CHECK(m->tx_seen_len == len);
            CHECK(memcmp(m->tx_seen, tx_buf, len) == 0);
            const unsigned exp_words = (unsigned)((len + 3u) / 4u);
            CHECK(m->tx_fifo_writes == exp_words); /* 679B -> 170 FIFO writes (4x reduction vs 679) */
        }

        /* 5b. RX partial tails for 1, 2, 3, 4, 5, 6, 7, 13 bytes (non-zero poison in unused upper bytes!) */
        for (size_t len = 1; len <= 13; ++len) {
            uint8_t expect[13], got_buf[32];
            for (size_t i = 0; i < len; ++i) expect[i] = (uint8_t)(0x40u + len * 7u + i);
            push_rx_bytes(m, expect, len);
            size_t got = 0;
            memset(got_buf, 0xaa, sizeof(got_buf));
            CHECK(elden_wcn_uart_read(&u, got_buf, sizeof(got_buf), &got) == 0);
            CHECK(got == len && memcmp(got_buf, expect, len) == 0);
            CHECK(elden_wcn_uart_rx_pending(&u) == 0);
        }

        /* 5c. Sub-word caller capacity (1B and 3B reads over a 7B partial-tail RX packet) uses rx_stash losslessly */
        const uint8_t seven[7] = { 0x04, 0x13, 0x05, 0x01, 0x0b, 0x00, 0x02 };
        push_rx_bytes(m, seven, sizeof(seven));
        uint8_t out1 = 0; size_t n1 = 0;
        CHECK(elden_wcn_uart_read(&u, &out1, 1u, &n1) == 0 && n1 == 1u && out1 == seven[0]);
        /* Stash now holds 3 residual bytes -> rx_pending == 1, rx_irq_enable == 1, suspend returns Busy */
        CHECK(elden_wcn_uart_rx_pending(&u) == 1);
        CHECK(elden_wcn_uart_rx_irq_enable(&u, true) == 1);
        CHECK(elden_wcn_uart_suspend(&u) == EldenWcnUartBusy && !u.suspended && !u.quarantined);
        uint8_t out_rest[6] = {0}; size_t nr = 0;
        CHECK(elden_wcn_uart_read(&u, out_rest, 3u, &nr) == 0 && nr == 3u && memcmp(out_rest, seven + 1, 3u) == 0);
        CHECK(elden_wcn_uart_read(&u, out_rest, 6u, &nr) == 0 && nr == 3u && memcmp(out_rest, seven + 4, 3u) == 0);
        CHECK(elden_wcn_uart_rx_pending(&u) == 0);

        /* 5d. Release discards both stashed bytes and partial-tail FIFO bytes accurately */
        const uint8_t leftover[6] = { 0xfc, 0x11, 0x22, 0x33, 0x44, 0x55 };
        push_rx_bytes(m, leftover, sizeof(leftover));
        CHECK(elden_wcn_uart_read(&u, &out1, 1u, &n1) == 0 && n1 == 1u && out1 == 0xfcu);
        m->radio_stopped = true;
        CHECK(elden_wcn_uart_release(&u) == 0);
        CHECK(u.discarded_rx == 5u && u.first_discarded_rx == 0x11u);
        free(m);
    }

    printf("PASS UartPlatform PACK_4X8 + RX-IRQ + S2Idle suspend/resume tests (%u assertions)\n", checks);
    return 0;
}

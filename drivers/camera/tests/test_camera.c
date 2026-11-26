/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Comprehensive host ASan/UBSan test suite for TB322FC Dual Camera Phase 1 drivers:
 *   - EldenWl2868c (ID, reset, sequencer clear, preset safety, 8 mV math, strict clamps, refcount, shutdown)
 *   - EldenCamCci  (init/reset, 37.5/19.2 MHz timing, command builder, 16-bit R/W, FIFO 3+4 unpack, NACK/timeout recovery)
 *   - EldenCamSensor (S5KJNS rear & GC08A8 front exact sequencing, chip ID verify, reverse power-down, fault rollback) */
#include "EldenCamCci.h"
#include "EldenCamSensor.h"
#include "EldenWl2868c.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int gTestsPassed = 0;

#define RUN_TEST(fn) do { \
    fn(); \
    gTestsPassed++; \
    printf("  [PASS] %s\n", #fn); \
} while (0)

/* ===================== Mock WL2868C Hardware ===================== */

typedef struct {
    uint8_t regs[0x26];
    uint8_t expected_addr;
    bool reset_asserted;
    unsigned reset_assert_count;
    unsigned reset_release_count;
    unsigned i2c_writes;
    unsigned i2c_reads;
    unsigned delay_total_us;
    int fail_read_after;   /* <0 disabled, 0 fail immediately, >0 countdown */
    int fail_write_after;
    int fail_write_reg;    /* <0 disabled, else fail writes to this register */
    int fail_reset_on;     /* <0 disabled, 0 assert, 1 release */
    bool corrupt_vsel_rb;
    bool corrupt_en_rb;
} MockWl2868c;

static void mock_wl_init(MockWl2868c *m)
{
    memset(m, 0, sizeof(*m));
    m->expected_addr = ELDEN_WL2868C_I2C_ADDR;
    m->regs[ELDEN_WL2868C_REG_DEVICE_ID] = ELDEN_WL2868C_DEVICE_ID_VALUE;
    m->fail_read_after = -1;
    m->fail_write_after = -1;
    m->fail_write_reg = -1;
    m->fail_reset_on = -1;
}

static int mock_wl_read8(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    MockWl2868c *m = (MockWl2868c *)ctx;
    m->i2c_reads++;
    if (addr != m->expected_addr || m->reset_asserted) return -5;
    if (reg >= sizeof(m->regs)) return -22;
    if (m->fail_read_after >= 0) {
        if (m->fail_read_after == 0) return -5;
        m->fail_read_after--;
    }
    uint8_t v = m->regs[reg];
    if (m->corrupt_vsel_rb && reg >= ELDEN_WL2868C_REG_LDO1_VOUT && reg <= ELDEN_WL2868C_REG_LDO7_VOUT) {
        v ^= 0x01u;
    }
    if (m->corrupt_en_rb && reg == ELDEN_WL2868C_REG_LDO_ENABLE) {
        v = 0x00u;
    }
    *val = v;
    return 0;
}

static int mock_wl_write8(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    MockWl2868c *m = (MockWl2868c *)ctx;
    m->i2c_writes++;
    if (addr != m->expected_addr || m->reset_asserted) return -5;
    if (reg >= sizeof(m->regs)) return -22;
    if (m->fail_write_reg >= 0 && reg == (uint8_t)m->fail_write_reg) return -5;
    if (m->fail_write_after >= 0) {
        if (m->fail_write_after == 0) return -5;
        m->fail_write_after--;
    }
    m->regs[reg] = val;
    return 0;
}

static int mock_wl_set_reset(void *ctx, bool assert_reset)
{
    MockWl2868c *m = (MockWl2868c *)ctx;
    if ((assert_reset && m->fail_reset_on == 0) || (!assert_reset && m->fail_reset_on == 1)) {
        return -5;
    }
    m->reset_asserted = assert_reset;
    if (assert_reset) m->reset_assert_count++;
    else m->reset_release_count++;
    return 0;
}

static void mock_wl_delay(void *ctx, unsigned us)
{
    MockWl2868c *m = (MockWl2868c *)ctx;
    m->delay_total_us += us;
}

static EldenWl2868cIo mock_wl_io(MockWl2868c *m)
{
    EldenWl2868cIo io = { m, mock_wl_read8, mock_wl_write8, mock_wl_set_reset, mock_wl_delay };
    return io;
}

/* ===================== Mock SM8750 CCI Controller + I2C Slave ===================== */

typedef struct {
    uint32_t hw_version;
    uint32_t irq_mask_0;
    uint32_t irq_status_0;
    uint32_t scl_ctl[2];
    uint32_t sda_ctl0[2];
    uint32_t sda_ctl1[2];
    uint32_t sda_ctl2[2];
    uint32_t misc_ctl[2];

    uint32_t q_load[2][2][32];
    uint32_t q_cur_cnt[2][2];
    uint32_t q_exec_cnt[2][2];

    uint32_t rx_fifo[2][16];
    uint32_t rx_level[2];
    uint32_t rx_rd_idx[2];

    /* Virtual I2C slave attached to master 0/1. */
    uint8_t slave_addr;
    bool slave_present;
    uint16_t slave_reg_ptr;
    uint8_t slave_mem[0x1000]; /* sparse map for regs 0x0000..0x0fff */

    /* Fault injection controls. */
    bool inject_nack_once;
    bool inject_timeout_once;
    bool inject_bad_buf_level_once;
    bool fail_reset_ack;
    unsigned reset_count;
    unsigned halt_count;
    unsigned delay_us_total;
} MockCci;

static void mock_cci_init(MockCci *m, uint8_t slave_addr)
{
    memset(m, 0, sizeof(*m));
    m->hw_version = 0x10040000u;
    m->slave_addr = slave_addr;
    m->slave_present = true;
}

static void mock_cci_pack_rx(MockCci *m, uint8_t master, uint8_t addr7, const uint8_t *bytes, size_t len)
{
    /* Pack in exact Qualcomm SM8750 CCI FIFO format matching Linux i2c-qcom-cci.c and live silicon:
     * Word 0 holds the I2C read-address byte ((addr7<<1)|1) in bits [7:0] and up to 3 data bytes
     * in bits [15:8], [23:16], [31:24]; subsequent words hold up to 4 data bytes in [31:0]. */
    const uint32_t words = (uint32_t)(len / 4u + 1u);
    memset(m->rx_fifo[master], 0, sizeof(m->rx_fifo[master]));
    size_t idx = 0;
    for (uint32_t w = 0; w < words; ++w) {
        uint32_t word = 0u;
        unsigned start_slot = 0u;
        if (w == 0u) {
            word = (uint32_t)(((addr7 & 0x7fu) << 1) | 1u);
            start_slot = 1u;
        }
        for (unsigned s = start_slot; s < 4u && idx < len; ++s) {
            word |= ((uint32_t)bytes[idx++]) << (8u * s);
        }
        m->rx_fifo[master][w] = word;
    }
    m->rx_level[master] = m->inject_bad_buf_level_once ? (words + 1u) : words;
    m->inject_bad_buf_level_once = false;
    m->rx_rd_idx[master] = 0u;
}

static void mock_cci_exec_queue(MockCci *m, uint8_t master, uint8_t queue)
{
    if (m->inject_timeout_once) {
        m->inject_timeout_once = false;
        return; /* Never sets DONE or ERROR -> triggers driver timeout + halt + reset recovery */
    }
    if (m->inject_nack_once) {
        m->inject_nack_once = false;
        m->irq_status_0 |= (master == 0u) ? (1u << 27) : (1u << 29); /* NACK error bit in M0/M1_ERROR */
        m->q_cur_cnt[master][queue] = 0u;
        return;
    }

    uint8_t cur_addr = 0u;
    uint32_t nwords = m->q_exec_cnt[master][queue];
    uint32_t i = 0;
    while (i < nwords) {
        uint32_t w = m->q_load[master][queue][i++];
        uint8_t op = (uint8_t)(w & 0x0fu);
        if (op == CCI_CMD_SET_PARAM) {
            cur_addr = (uint8_t)((w >> 4) & 0x7fu);
        } else if (op == CCI_CMD_WRITE || op == CCI_CMD_WRITE_DISABLE_P) {
            uint8_t len = (uint8_t)((w >> 4) & 0x0fu);
            uint8_t payload[16] = { 0 };
            uint8_t raw[16] = { 0 };
            size_t total_bytes = 1u + len;
            size_t extra_words = (total_bytes + 3u) / 4u - 1u;
            raw[0] = (uint8_t)(w & 0xffu);
            raw[1] = (uint8_t)((w >> 8) & 0xffu);
            raw[2] = (uint8_t)((w >> 16) & 0xffu);
            raw[3] = (uint8_t)((w >> 24) & 0xffu);
            for (size_t e = 0; e < extra_words && i < nwords; ++e) {
                uint32_t ew = m->q_load[master][queue][i++];
                raw[4u + e * 4u + 0u] = (uint8_t)(ew & 0xffu);
                raw[4u + e * 4u + 1u] = (uint8_t)((ew >> 8) & 0xffu);
                raw[4u + e * 4u + 2u] = (uint8_t)((ew >> 16) & 0xffu);
                raw[4u + e * 4u + 3u] = (uint8_t)((ew >> 24) & 0xffu);
            }
            memcpy(payload, raw + 1, len);
            if (!m->slave_present || cur_addr != m->slave_addr) {
                m->irq_status_0 |= (master == 0u) ? (1u << 27) : (1u << 29);
                m->q_cur_cnt[master][queue] = 0u;
                return;
            }
            if (len >= 2u) {
                m->slave_reg_ptr = (uint16_t)(((uint16_t)payload[0] << 8) | payload[1]);
                for (size_t k = 2u; k < len; ++k) {
                    uint16_t dst = (uint16_t)(m->slave_reg_ptr + (uint16_t)(k - 2u));
                    if (dst < sizeof(m->slave_mem)) m->slave_mem[dst] = payload[k];
                }
            }
        } else if (op == CCI_CMD_READ) {
            uint16_t len = (uint16_t)((w >> 4) & 0x0fffu);
            if (!m->slave_present || cur_addr != m->slave_addr) {
                m->irq_status_0 |= (master == 0u) ? (1u << 27) : (1u << 29);
                m->q_cur_cnt[master][queue] = 0u;
                return;
            }
            uint8_t out[16] = { 0 };
            for (uint16_t k = 0; k < len && k < sizeof(out); ++k) {
                uint16_t src = (uint16_t)(m->slave_reg_ptr + k);
                out[k] = (src < sizeof(m->slave_mem)) ? m->slave_mem[src] : 0xffu;
            }
            mock_cci_pack_rx(m, master, cur_addr, out, len);
            m->irq_status_0 |= (master == 0u) ? CCI_IRQ_M0_RD_DONE : CCI_IRQ_M1_RD_DONE;
        } else if (op == CCI_CMD_REPORT) {
            if (w & CCI_CMD_REPORT_IRQ_EN) {
                if (master == 0u) {
                    m->irq_status_0 |= (queue == 0u) ? CCI_IRQ_M0_Q0_REPORT : CCI_IRQ_M0_Q1_REPORT;
                } else {
                    m->irq_status_0 |= (queue == 0u) ? CCI_IRQ_M1_Q0_REPORT : CCI_IRQ_M1_Q1_REPORT;
                }
            }
        }
    }
    m->q_cur_cnt[master][queue] = 0u;
}

static uint32_t mock_cci_rd32(void *ctx, uint32_t off)
{
    MockCci *m = (MockCci *)ctx;
    if (off == CCI_HW_VERSION) return m->hw_version;
    if (off == CCI_IRQ_MASK_0) return m->irq_mask_0;
    if (off == CCI_IRQ_STATUS_0) return m->irq_status_0;
    for (uint8_t master = 0; master < 2u; ++master) {
        if (off == CCI_I2C_Mm_SCL_CTL(master)) return m->scl_ctl[master];
        if (off == CCI_I2C_Mm_SDA_CTL_0(master)) return m->sda_ctl0[master];
        if (off == CCI_I2C_Mm_SDA_CTL_1(master)) return m->sda_ctl1[master];
        if (off == CCI_I2C_Mm_SDA_CTL_2(master)) return m->sda_ctl2[master];
        if (off == CCI_I2C_Mm_MISC_CTL(master)) return m->misc_ctl[master];
        if (off == CCI_I2C_Mm_READ_BUF_LEVEL(master)) return m->rx_level[master];
        if (off == CCI_I2C_Mm_READ_DATA(master)) {
            uint32_t idx = m->rx_rd_idx[master];
            if (idx < 16u) {
                m->rx_rd_idx[master]++;
                return m->rx_fifo[master][idx];
            }
            return 0u;
        }
        for (uint8_t q = 0; q < 2u; ++q) {
            if (off == CCI_I2C_Mm_Qn_CUR_WORD_CNT(master, q)) return m->q_cur_cnt[master][q];
            if (off == CCI_I2C_Mm_Qn_EXEC_WORD_CNT(master, q)) return m->q_exec_cnt[master][q];
        }
    }
    return 0u;
}

static void mock_cci_wr32(void *ctx, uint32_t off, uint32_t val)
{
    MockCci *m = (MockCci *)ctx;
    if (off == CCI_IRQ_MASK_0) { m->irq_mask_0 = val; return; }
    if (off == CCI_IRQ_CLEAR_0) { m->irq_status_0 &= ~val; return; }
    if (off == CCI_IRQ_GLOBAL_CLEAR_CMD) { return; }
    if (off == CCI_RESET_CMD) {
        m->reset_count++;
        if (val == CCI_RESET_CMD_MASK || val == CCI_RESET_CMD_M0_MASK) {
            m->q_cur_cnt[0][0] = m->q_cur_cnt[0][1] = 0u;
            m->rx_level[0] = m->rx_rd_idx[0] = 0u;
        }
        if (val == CCI_RESET_CMD_MASK || val == CCI_RESET_CMD_M1_MASK) {
            m->q_cur_cnt[1][0] = m->q_cur_cnt[1][1] = 0u;
            m->rx_level[1] = m->rx_rd_idx[1] = 0u;
        }
        if (!m->fail_reset_ack) m->irq_status_0 |= CCI_IRQ_RST_DONE_ACK;
        return;
    }
    if (off == CCI_HALT_REQ) {
        m->halt_count++;
        if (val & CCI_HALT_REQ_I2C_M0_Q0Q1) m->irq_status_0 |= CCI_IRQ_M0_Q0Q1_HALT_ACK;
        if (val & CCI_HALT_REQ_I2C_M1_Q0Q1) m->irq_status_0 |= CCI_IRQ_M1_Q0Q1_HALT_ACK;
        return;
    }
    if (off == CCI_QUEUE_START) {
        for (uint8_t master = 0; master < 2u; ++master) {
            for (uint8_t q = 0; q < 2u; ++q) {
                if (val & (1u << (master * 2u + q))) {
                    mock_cci_exec_queue(m, master, q);
                }
            }
        }
        return;
    }
    for (uint8_t master = 0; master < 2u; ++master) {
        if (off == CCI_I2C_Mm_SCL_CTL(master)) { m->scl_ctl[master] = val; return; }
        if (off == CCI_I2C_Mm_SDA_CTL_0(master)) { m->sda_ctl0[master] = val; return; }
        if (off == CCI_I2C_Mm_SDA_CTL_1(master)) { m->sda_ctl1[master] = val; return; }
        if (off == CCI_I2C_Mm_SDA_CTL_2(master)) { m->sda_ctl2[master] = val; return; }
        if (off == CCI_I2C_Mm_MISC_CTL(master)) { m->misc_ctl[master] = val; return; }
        for (uint8_t q = 0; q < 2u; ++q) {
            if (off == CCI_I2C_Mm_Qn_EXEC_WORD_CNT(master, q)) {
                m->q_exec_cnt[master][q] = val;
                return;
            }
            if (off == CCI_I2C_Mm_Qn_LOAD_DATA(master, q)) {
                uint32_t idx = m->q_cur_cnt[master][q];
                assert(idx < 32u);
                m->q_load[master][q][idx] = val;
                m->q_cur_cnt[master][q] = idx + 1u;
                return;
            }
        }
    }
}

static void mock_cci_delay(void *ctx, unsigned us)
{
    MockCci *m = (MockCci *)ctx;
    m->delay_us_total += us;
}

static EldenCciIo mock_cci_io(MockCci *m)
{
    EldenCciIo io = { m, mock_cci_rd32, mock_cci_wr32, mock_cci_delay };
    return io;
}

/* ===================== Event-Recorded Sensor Platform Harness ===================== */

typedef struct {
    char events[64][32];
    size_t event_count;
    bool reset_state[256];
    bool mclk_state[8];
    uint32_t mclk_hz[8];
    int fail_reset_on_call;
    int fail_mclk_on_call;
    int reset_calls;
    int mclk_calls;
    unsigned delay_us_total;
    MockWl2868c *wl;
    MockCci *cci0;
    MockCci *cci1;
} SensorHarness;

static void harness_record(SensorHarness *h, const char *ev)
{
    if (h->event_count < 64u) {
        snprintf(h->events[h->event_count], sizeof(h->events[0]), "%s", ev);
        h->event_count++;
    }
}

static void harness_update_sensor_power(SensorHarness *h)
{
    /* S5KJNS answers on CCI0 only when DOVDD(LDO7)+DVDD(LDO1)+AVDD(LDO4)+SYS_EN are on,
     * RST11 is released (false), and MCLK3 is running at 19.2 MHz. */
    uint8_t en = h->wl->regs[ELDEN_WL2868C_REG_LDO_ENABLE];
    if (h->cci0) {
        const uint8_t s5k_mask = ELDEN_WL2868C_SYS_EN | (1u << EldenWl2868cLdo7) |
                                 (1u << EldenWl2868cLdo1) | (1u << EldenWl2868cLdo4);
        h->cci0->slave_present = ((en & s5k_mask) == s5k_mask) &&
                                 !h->reset_state[ELDEN_S5KJNS_RESET_GPIO] &&
                                 h->mclk_state[ELDEN_S5KJNS_MCLK_ID] &&
                                 (h->mclk_hz[ELDEN_S5KJNS_MCLK_ID] == 19200000u);
    }
    if (h->cci1) {
        const uint8_t gc_mask = ELDEN_WL2868C_SYS_EN | (1u << EldenWl2868cLdo7) |
                                (1u << EldenWl2868cLdo2) | (1u << EldenWl2868cLdo3);
        h->cci1->slave_present = ((en & gc_mask) == gc_mask) &&
                                 !h->reset_state[ELDEN_GC08A8_RESET_GPIO] &&
                                 h->mclk_state[ELDEN_GC08A8_MCLK_ID] &&
                                 (h->mclk_hz[ELDEN_GC08A8_MCLK_ID] == 19200000u);
    }
}

static int harness_set_reset(void *ctx, uint8_t gpio, bool assert_reset)
{
    SensorHarness *h = (SensorHarness *)ctx;
    h->reset_calls++;
    if (h->fail_reset_on_call == h->reset_calls) return -5;
    h->reset_state[gpio] = assert_reset;
    char buf[32];
    snprintf(buf, sizeof(buf), "RST%u=%u", (unsigned)gpio, assert_reset ? 1u : 0u);
    harness_record(h, buf);
    harness_update_sensor_power(h);
    return 0;
}

static int harness_set_mclk(void *ctx, uint8_t mclk_id, bool enable, uint32_t hz)
{
    SensorHarness *h = (SensorHarness *)ctx;
    h->mclk_calls++;
    if (h->fail_mclk_on_call == h->mclk_calls) return -110;
    h->mclk_state[mclk_id] = enable;
    h->mclk_hz[mclk_id] = enable ? hz : 0u;
    char buf[32];
    snprintf(buf, sizeof(buf), "MCLK%u=%u", (unsigned)mclk_id, enable ? 1u : 0u);
    harness_record(h, buf);
    harness_update_sensor_power(h);
    return 0;
}

static void harness_delay(void *ctx, unsigned us)
{
    SensorHarness *h = (SensorHarness *)ctx;
    h->delay_us_total += us;
}

/* ===================== WL2868C Tests ===================== */

static void test_wl2868c_voltage_math_and_clamps(void)
{
    uint8_t code = 0;
    uint32_t uv = 0;

    /* Exact TB322FC DTS voltage codes (verified in wl2868c-recovery-20261030.md §4.1). */
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo1, ELDEN_WL2868C_TB322FC_LDO1_UV, &code) == 0 && code == 79u);
    assert(elden_wl2868c_code_to_uv(EldenWl2868cLdo1, code, &uv) == 0 && uv == 1128000u);

    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo2, ELDEN_WL2868C_TB322FC_LDO2_UV, &code) == 0 && code == 99u);
    assert(elden_wl2868c_code_to_uv(EldenWl2868cLdo2, code, &uv) == 0 && uv == 1288000u);

    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo3, ELDEN_WL2868C_TB322FC_LDO3_UV, &code) == 0 && code == 164u);
    assert(elden_wl2868c_code_to_uv(EldenWl2868cLdo3, code, &uv) == 0 && uv == 2816000u);

    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo4, ELDEN_WL2868C_TB322FC_LDO4_UV, &code) == 0 && code == 165u);
    assert(elden_wl2868c_code_to_uv(EldenWl2868cLdo4, code, &uv) == 0 && uv == 2824000u);

    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo5, ELDEN_WL2868C_TB322FC_LDO5_UV, &code) == 0 && code == 163u);
    assert(elden_wl2868c_code_to_uv(EldenWl2868cLdo5, code, &uv) == 0 && uv == 2808000u);

    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo7, ELDEN_WL2868C_TB322FC_LDO7_UV, &code) == 0 && code == 37u);
    assert(elden_wl2868c_code_to_uv(EldenWl2868cLdo7, code, &uv) == 0 && uv == 1800000u);

    /* Boundary checks: DVDD safe min 0.496 V, max 1.504 V; AVDD min 1.504 V, max 3.544 V. */
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo1, 496000u, &code) == 0 && code == 0u);
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo1, 1504000u, &code) == 0 && code == 126u);
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo1, 495999u, &code) == -34);
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo1, 1504001u, &code) == -34);
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo2, 1800000u, &code) == -34);

    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo3, 1504000u, &code) == 0 && code == 0u);
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo3, 3544000u, &code) == 0 && code == 255u);
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo3, 1503999u, &code) == -34);
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo3, 3544001u, &code) == -34);

    /* Rounding down: 1135999 uV must quantize DOWN to 1128000 uV (never over-volt). */
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo1, 1135999u, &code) == 0 && code == 79u);

    /* Invalid args. */
    assert(elden_wl2868c_uv_to_code((enum EldenWl2868cLdo)7, 1800000u, &code) == -22);
    assert(elden_wl2868c_uv_to_code(EldenWl2868cLdo1, 1128000u, NULL) == -22);
}

static void test_wl2868c_init_sequencer_and_preset_safety(void)
{
    MockWl2868c m;
    mock_wl_init(&m);
    /* Simulate stale firmware sequencer slots and preset LDO bits while SYS_EN == 0! */
    m.regs[0x0a] = 0x12u;
    m.regs[0x0b] = 0x34u;
    m.regs[0x0c] = 0x56u;
    m.regs[0x0d] = 0x70u;
    m.regs[0x0e] = 0x7fu; /* All LDO bits preset, but SYS_EN (BIT 7) is 0! */

    EldenWl2868c dev;
    EldenWl2868cIo io = mock_wl_io(&m);
    assert(elden_wl2868c_init(&dev, &io, ELDEN_WL2868C_I2C_ADDR, false) == 0);
    assert(dev.chip_id == 0x82u);
    assert(m.reset_assert_count == 1u && m.reset_release_count == 1u && !m.reset_asserted);
    /* Sequencer regs 0x0a..0x0d MUST be cleared to 0. */
    assert(m.regs[0x0a] == 0u && m.regs[0x0b] == 0u && m.regs[0x0c] == 0u && m.regs[0x0d] == 0u);
    /* Preset bits with SYS_EN=0 MUST NOT be seeded into enabled_mask! */
    assert(dev.enabled_mask == 0u && dev.inherited_mask == 0u);

    /* Enabling ONLY LDO7 must write 0x80 | 0x40 = 0xc0 (NOT 0xff!). */
    assert(elden_wl2868c_configure_and_enable(&dev, EldenWl2868cLdo7, 1800000u) == 0);
    assert(m.regs[ELDEN_WL2868C_REG_LDO7_VOUT] == 37u);
    assert(m.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == (ELDEN_WL2868C_SYS_EN | (1u << 6)));

    bool on = false;
    assert(elden_wl2868c_is_enabled(&dev, EldenWl2868cLdo7, &on) == 0 && on);
    assert(elden_wl2868c_is_enabled(&dev, EldenWl2868cLdo1, &on) == 0 && !on);

    /* Now test ID-only mode: does NOT touch sequencer or enable regs. */
    mock_wl_init(&m);
    m.regs[0x0a] = 0x55u;
    assert(elden_wl2868c_init(&dev, &io, ELDEN_WL2868C_I2C_ADDR, true) == 0);
    assert(m.regs[0x0a] == 0x55u);
    assert(m.i2c_writes == 0u);

    /* Wrong chip ID rejected. */
    mock_wl_init(&m);
    m.regs[ELDEN_WL2868C_REG_DEVICE_ID] = 0x55u;
    assert(elden_wl2868c_init(&dev, &io, ELDEN_WL2868C_I2C_ADDR, false) == -19);

    /* Inherited SYS_EN=1 preserves already-enabled LDO bit. */
    mock_wl_init(&m);
    m.regs[ELDEN_WL2868C_REG_LDO_ENABLE] = ELDEN_WL2868C_SYS_EN | (1u << 4); /* LDO5 on */
    assert(elden_wl2868c_init(&dev, &io, ELDEN_WL2868C_I2C_ADDR, false) == 0);
    assert(dev.inherited_mask == (1u << 4) && dev.enabled_mask == (1u << 4));
    assert(elden_wl2868c_enable(&dev, EldenWl2868cLdo7) == 0);
    assert(m.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == (ELDEN_WL2868C_SYS_EN | (1u << 4) | (1u << 6)));
}

static void test_wl2868c_tb322fc_limits_refcount_and_faults(void)
{
    MockWl2868c m;
    mock_wl_init(&m);
    EldenWl2868c dev;
    EldenWl2868cIo io = mock_wl_io(&m);
    assert(elden_wl2868c_init(&dev, &io, ELDEN_WL2868C_I2C_ADDR, false) == 0);
    elden_wl2868c_apply_tb322fc_limits(&dev);

    /* Clamping helper respects TB322FC safe ceilings & disables LDO6. */
    assert(elden_wl2868c_clamp_uv(&dev, EldenWl2868cLdo1, 2000000u) == 1200000u);
    assert(elden_wl2868c_clamp_uv(&dev, EldenWl2868cLdo1, 500000u) == 1056000u);
    assert(elden_wl2868c_clamp_uv(&dev, EldenWl2868cLdo6, 1800000u) == 0u);

    /* Over-voltage or unwired LDO6 MUST fail with -34 and emit ZERO I2C writes! */
    unsigned writes_before = m.i2c_writes;
    assert(elden_wl2868c_set_voltage_uv(&dev, EldenWl2868cLdo1, 1300000u) == -34);
    assert(elden_wl2868c_set_voltage_uv(&dev, EldenWl2868cLdo4, 3300000u) == -34);
    assert(elden_wl2868c_set_voltage_uv(&dev, EldenWl2868cLdo6, 1800000u) == -34);
    assert(elden_wl2868c_enable(&dev, EldenWl2868cLdo6) == -34);
    assert(m.i2c_writes == writes_before);

    /* Shared LDO7 refcounting (Rear + Front both acquire 1.800 V). */
    assert(elden_wl2868c_configure_and_enable(&dev, EldenWl2868cLdo7, 1800000u) == 0);
    assert(dev.refcnt[EldenWl2868cLdo7] == 1u);
    /* Conflicting voltage while shared rail is live MUST be rejected! */
    assert(elden_wl2868c_configure_and_enable(&dev, EldenWl2868cLdo7, 1856000u) == -34);
    /* Matching voltage increments refcount without extra register writes. */
    assert(elden_wl2868c_configure_and_enable(&dev, EldenWl2868cLdo7, 1800000u) == 0);
    assert(dev.refcnt[EldenWl2868cLdo7] == 2u);

    /* First disable keeps LDO7 & SYS_EN ON. */
    assert(elden_wl2868c_disable(&dev, EldenWl2868cLdo7) == 0);
    assert(dev.refcnt[EldenWl2868cLdo7] == 1u);
    assert(m.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == (ELDEN_WL2868C_SYS_EN | (1u << 6)));

    /* Failed I2C write on disable MUST NOT corrupt tracked state! */
    m.fail_write_reg = ELDEN_WL2868C_REG_LDO_ENABLE;
    assert(elden_wl2868c_disable(&dev, EldenWl2868cLdo7) == -5);
    assert(dev.refcnt[EldenWl2868cLdo7] == 1u);
    assert((dev.enabled_mask & (1u << 6)) != 0u);
    m.fail_write_reg = -1;

    /* Second disable turns off LDO7 AND clears SYS_EN (reg 0x0e == 0x00). */
    assert(elden_wl2868c_disable(&dev, EldenWl2868cLdo7) == 0);
    assert(dev.refcnt[EldenWl2868cLdo7] == 0u);
    assert(m.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == 0x00u);

    /* Underflow disable rejected. */
    assert(elden_wl2868c_disable(&dev, EldenWl2868cLdo7) == -22);

    /* Readback mismatch detected cleanly. */
    m.corrupt_vsel_rb = true;
    assert(elden_wl2868c_set_voltage_uv(&dev, EldenWl2868cLdo1, 1128000u) == -5);
    m.corrupt_vsel_rb = false;

    /* Clean all-off shutdown turns off multiple rails & asserts reset. */
    assert(elden_wl2868c_configure_and_enable(&dev, EldenWl2868cLdo1, 1128000u) == 0);
    assert(elden_wl2868c_configure_and_enable(&dev, EldenWl2868cLdo4, 2824000u) == 0);
    uint32_t read_uv = 0;
    assert(elden_wl2868c_get_voltage_uv(&dev, EldenWl2868cLdo4, &read_uv) == 0 && read_uv == 2824000u);
    assert(elden_wl2868c_shutdown_all(&dev, true) == 0);
    assert(m.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == 0x00u);
    assert(m.reset_asserted && !dev.initialized);
}

/* ===================== CCI Tests ===================== */

static void test_cci_cmd_builder_and_timing(void)
{
    /* Verify exact command word encodings. */
    assert(elden_cci_cmd_set_param(0x56u) == (1u | (0x56u << 4)));
    assert(elden_cci_cmd_set_param(0x31u) == (1u | (0x31u << 4)));
    assert(elden_cci_cmd_wait(0x1234u) == (2u | (0x1234u << 4)));
    assert(elden_cci_cmd_report(true) == (8u | (1u << 8)));
    assert(elden_cci_cmd_report(false) == 8u);
    assert(elden_cci_cmd_read(2u) == (10u | (2u << 4)));

    /* Pack a 2-byte reg write {0x03, 0xf0}: hdr = 0x29, word0 = 0x00f00329. */
    const uint8_t reg2[2] = { 0x03u, 0xf0u };
    uint32_t words[4] = { 0 };
    size_t nw = 0;
    assert(elden_cci_cmd_write_pack(reg2, 2u, false, words, 4u, &nw) == 0);
    assert(nw == 1u && words[0] == 0x00f00329u);

    /* Pack a 4-byte write (16-bit reg + 16-bit val) with disable_stop=true. */
    const uint8_t reg4[4] = { 0x60u, 0x28u, 0x40u, 0x00u };
    assert(elden_cci_cmd_write_pack(reg4, 4u, true, words, 4u, &nw) == 0);
    assert(nw == 2u && words[0] == 0x4028604bu && words[1] == 0x00000000u);

    /* Overlong chunk (>10 bytes) rejected. */
    uint8_t big[11] = { 0 };
    assert(elden_cci_cmd_write_pack(big, 11u, false, words, 4u, &nw) == -22);

    /* Verify 37.5 MHz and 19.2 MHz 400 kHz timing register packing. */
    MockCci mc;
    mock_cci_init(&mc, 0x56u);
    EldenCamCci cci;
    EldenCciIo io = mock_cci_io(&mc);
    assert(elden_cci_init(&cci, &io, EldenCciClk37p5MHz) == 0);
    assert(mc.scl_ctl[0] == ((38u << 16) | 56u));
    assert(mc.sda_ctl0[0] == ((40u << 16) | 40u));
    assert(mc.sda_ctl1[0] == ((22u << 16) | 35u));
    assert(mc.sda_ctl2[0] == 62u);
    assert(mc.misc_ctl[0] == ((0u << 8) | (6u << 4) | 3u));
    assert(mc.irq_mask_0 == 0u); /* Poll mode keeps GIC masked */

    assert(elden_cci_init(&cci, &io, EldenCciClk19p2MHz) == 0);
    assert(mc.scl_ctl[0] == ((20u << 16) | 28u));
    assert(mc.sda_ctl2[0] == 32u);
}

static void test_cci_rw16_fifo_unpack_and_recovery(void)
{
    MockCci mc;
    mock_cci_init(&mc, 0x56u);
    /* Populate 8 consecutive bytes starting at reg 0x0100 to test 1/2/3/4/7/8-byte FIFO unpacking. */
    const uint8_t pattern[8] = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u };
    memcpy(&mc.slave_mem[0x0100], pattern, sizeof(pattern));

    EldenCamCci cci;
    EldenCciIo io = mock_cci_io(&mc);
    assert(elden_cci_init(&cci, &io, EldenCciClk37p5MHz) == 0);

    /* 16-bit reg write + readback (8-bit and 16-bit). */
    assert(elden_cci_write_reg16_val8(&cci, 0u, 0x56u, 0x0200u, 0xabu) == 0);
    uint8_t v8 = 0;
    assert(elden_cci_read_reg16_val8(&cci, 0u, 0x56u, 0x0200u, &v8) == 0 && v8 == 0xabu);

    assert(elden_cci_write_reg16_val16(&cci, 0u, 0x56u, 0x0000u, 0x38eeu) == 0);
    uint16_t v16 = 0;
    assert(elden_cci_read_reg16_val16(&cci, 0u, 0x56u, 0x0000u, &v16) == 0 && v16 == 0x38eeu);

    /* Multi-word FIFO unpacking across word boundaries (1, 2, 3, 4, 7, 8 bytes -> 3 + 4 + 4 slots!). */
    const size_t lengths[6] = { 1u, 2u, 3u, 4u, 7u, 8u };
    const uint8_t ptr[2] = { 0x01u, 0x00u };
    for (size_t t = 0; t < 6u; ++t) {
        uint8_t rx[8] = { 0 };
        assert(elden_cci_write(&cci, 0u, 0x56u, ptr, 2u) == 0);
        assert(elden_cci_read(&cci, 0u, 0x56u, rx, lengths[t]) == 0);
        assert(memcmp(rx, pattern, lengths[t]) == 0);
    }

    /* Multi-chunk write (>10 bytes: 12 bytes = 2-byte reg + 10 payload). */
    uint8_t burst[12] = { 0x03u, 0x00u, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
    assert(elden_cci_write(&cci, 0u, 0x56u, burst, sizeof(burst)) == 0);

    /* NACK error injection -> triggers halt + per-master reset + timing restore -> next read succeeds! */
    mc.inject_nack_once = true;
    unsigned rec_before = cci.recoveries;
    assert(elden_cci_read_reg16_val16(&cci, 0u, 0x56u, 0x0000u, &v16) == -5);
    assert(cci.recoveries == rec_before + 1u);
    assert(mc.halt_count >= 1u);
    assert(elden_cci_read_reg16_val16(&cci, 0u, 0x56u, 0x0000u, &v16) == 0 && v16 == 0x38eeu);

    /* Timeout injection -> bounded poll timeout + halt + master reset -> next read succeeds! */
    mc.inject_timeout_once = true;
    rec_before = cci.recoveries;
    assert(elden_cci_read_reg16_val16(&cci, 0u, 0x56u, 0x0000u, &v16) == -110);
    assert(cci.recoveries == rec_before + 1u);
    assert(elden_cci_read_reg16_val16(&cci, 0u, 0x56u, 0x0000u, &v16) == 0 && v16 == 0x38eeu);

    /* Bad READ_BUF_LEVEL mismatch -> detected & recovered. */
    mc.inject_bad_buf_level_once = true;
    assert(elden_cci_read_reg16_val16(&cci, 0u, 0x56u, 0x0000u, &v16) == -5);
    assert(elden_cci_read_reg16_val16(&cci, 0u, 0x56u, 0x0000u, &v16) == 0 && v16 == 0x38eeu);

    /* Master 1 also works cleanly. */
    assert(elden_cci_read_reg16_val16(&cci, 1u, 0x56u, 0x0000u, &v16) == 0 && v16 == 0x38eeu);

    /* Wrong address produces NACK and recovers cleanly. */
    assert(elden_cci_read_reg16_val16(&cci, 0u, 0x20u, 0x0000u, &v16) == -5);
    assert(elden_cci_read_reg16_val16(&cci, 0u, 0x56u, 0x0000u, &v16) == 0 && v16 == 0x38eeu);
}

/* ===================== S5KJNS + GC08A8 Dual Sensor Tests ===================== */

static void test_s5kjns_rear_probe_sequence_and_powerdown(void)
{
    MockWl2868c mwl;
    MockCci mcci0;
    mock_wl_init(&mwl);
    mock_cci_init(&mcci0, ELDEN_S5KJNS_I2C_ADDR);
    mcci0.slave_present = false; /* Only alive when rails + RST11=0 + MCLK3=19.2MHz */
    mcci0.slave_mem[0x0000] = 0x38u;
    mcci0.slave_mem[0x0001] = 0xeeu;

    EldenWl2868c pmic;
    EldenWl2868cIo wio = mock_wl_io(&mwl);
    assert(elden_wl2868c_init(&pmic, &wio, ELDEN_WL2868C_I2C_ADDR, false) == 0);
    elden_wl2868c_apply_tb322fc_limits(&pmic);

    EldenCamCci cci0;
    EldenCciIo cio = mock_cci_io(&mcci0);
    assert(elden_cci_init(&cci0, &cio, EldenCciClk37p5MHz) == 0);

    SensorHarness h;
    memset(&h, 0, sizeof(h));
    h.wl = &mwl;
    h.cci0 = &mcci0;

    EldenCamSensor rear;
    EldenCamSensorSpec spec = elden_cam_sensor_s5kjns_spec();
    EldenCamSensorOps ops = { &h, harness_set_reset, harness_set_mclk, harness_delay };
    assert(elden_cam_sensor_init(&rear, &spec, &pmic, &cci0, &ops) == 0);

    uint16_t id = 0;
    assert(elden_cam_sensor_probe_id(&rear, &id) == 0);
    assert(id == ELDEN_S5KJNS_CHIP_ID_EXPECTED);

    /* Verify exact S5KJNS sequencing: RST11=1 -> RST11=0 -> MCLK3=1 -> MCLK3=0 -> RST11=1! */
    assert(h.event_count == 5u);
    assert(strcmp(h.events[0], "RST11=1") == 0);
    assert(strcmp(h.events[1], "RST11=0") == 0);
    assert(strcmp(h.events[2], "MCLK3=1") == 0);
    assert(strcmp(h.events[3], "MCLK3=0") == 0);
    assert(strcmp(h.events[4], "RST11=1") == 0);

    /* Verify programmed voltages & clean all-off after probe! */
    assert(mwl.regs[ELDEN_WL2868C_REG_LDO7_VOUT] == 37u);  /* 1.800 V */
    assert(mwl.regs[ELDEN_WL2868C_REG_LDO1_VOUT] == 79u);  /* 1.128 V */
    assert(mwl.regs[ELDEN_WL2868C_REG_LDO4_VOUT] == 165u); /* 2.824 V */
    assert(mwl.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == 0x00u);
    assert(!rear.powered && rear.rails_enabled_count == 0u);
    assert(pmic.enabled_mask == 0u);
}

static void test_gc08a8_front_probe_sequence_and_powerdown(void)
{
    MockWl2868c mwl;
    MockCci mcci1;
    mock_wl_init(&mwl);
    mock_cci_init(&mcci1, ELDEN_GC08A8_I2C_ADDR);
    mcci1.slave_present = false;
    mcci1.slave_mem[0x03f0] = 0x08u;
    mcci1.slave_mem[0x03f1] = 0xa8u;

    EldenWl2868c pmic;
    EldenWl2868cIo wio = mock_wl_io(&mwl);
    assert(elden_wl2868c_init(&pmic, &wio, ELDEN_WL2868C_I2C_ADDR, false) == 0);
    elden_wl2868c_apply_tb322fc_limits(&pmic);

    EldenCamCci cci1;
    EldenCciIo cio = mock_cci_io(&mcci1);
    assert(elden_cci_init(&cci1, &cio, EldenCciClk37p5MHz) == 0);

    SensorHarness h;
    memset(&h, 0, sizeof(h));
    h.wl = &mwl;
    h.cci1 = &mcci1;

    EldenCamSensor front;
    EldenCamSensorSpec spec = elden_cam_sensor_gc08a8_spec();
    EldenCamSensorOps ops = { &h, harness_set_reset, harness_set_mclk, harness_delay };
    assert(elden_cam_sensor_init(&front, &spec, &pmic, &cci1, &ops) == 0);

    uint16_t id = 0;
    assert(elden_cam_sensor_probe_id(&front, &id) == 0);
    assert(id == ELDEN_GC08A8_CHIP_ID_EXPECTED);

    /* Verify exact GC08A8 sequencing (MCLK BEFORE reset release, reset BEFORE MCLK off!). */
    assert(h.event_count == 5u);
    assert(strcmp(h.events[0], "RST7=1") == 0);
    assert(strcmp(h.events[1], "MCLK4=1") == 0);
    assert(strcmp(h.events[2], "RST7=0") == 0);
    assert(strcmp(h.events[3], "RST7=1") == 0);
    assert(strcmp(h.events[4], "MCLK4=0") == 0);

    assert(mwl.regs[ELDEN_WL2868C_REG_LDO7_VOUT] == 37u);  /* 1.800 V */
    assert(mwl.regs[ELDEN_WL2868C_REG_LDO2_VOUT] == 99u);  /* 1.288 V */
    assert(mwl.regs[ELDEN_WL2868C_REG_LDO3_VOUT] == 164u); /* 2.816 V */
    assert(mwl.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == 0x00u);
    assert(!front.powered && pmic.enabled_mask == 0u);
}

static void test_dual_sensors_shared_ldo7_and_fault_rollbacks(void)
{
    MockWl2868c mwl;
    MockCci mcci0, mcci1;
    mock_wl_init(&mwl);
    mock_cci_init(&mcci0, ELDEN_S5KJNS_I2C_ADDR);
    mock_cci_init(&mcci1, ELDEN_GC08A8_I2C_ADDR);
    mcci0.slave_present = false;
    mcci1.slave_present = false;
    mcci0.slave_mem[0x0000] = 0x38u; mcci0.slave_mem[0x0001] = 0xeeu;
    mcci1.slave_mem[0x03f0] = 0x08u; mcci1.slave_mem[0x03f1] = 0xa8u;

    EldenWl2868c pmic;
    EldenWl2868cIo wio = mock_wl_io(&mwl);
    assert(elden_wl2868c_init(&pmic, &wio, ELDEN_WL2868C_I2C_ADDR, false) == 0);
    elden_wl2868c_apply_tb322fc_limits(&pmic);

    EldenCamCci cci0, cci1;
    EldenCciIo cio0 = mock_cci_io(&mcci0);
    EldenCciIo cio1 = mock_cci_io(&mcci1);
    assert(elden_cci_init(&cci0, &cio0, EldenCciClk37p5MHz) == 0);
    assert(elden_cci_init(&cci1, &cio1, EldenCciClk37p5MHz) == 0);

    SensorHarness h;
    memset(&h, 0, sizeof(h));
    h.wl = &mwl;
    h.cci0 = &mcci0;
    h.cci1 = &mcci1;

    EldenCamSensor rear, front;
    EldenCamSensorSpec rspec = elden_cam_sensor_s5kjns_spec();
    EldenCamSensorSpec fspec = elden_cam_sensor_gc08a8_spec();
    EldenCamSensorOps ops = { &h, harness_set_reset, harness_set_mclk, harness_delay };
    assert(elden_cam_sensor_init(&rear, &rspec, &pmic, &cci0, &ops) == 0);
    assert(elden_cam_sensor_init(&front, &fspec, &pmic, &cci1, &ops) == 0);

    /* Power on BOTH sensors concurrently: LDO7 refcount reaches 2. */
    assert(elden_cam_sensor_power_on(&rear) == 0);
    assert(elden_cam_sensor_power_on(&front) == 0);
    assert(pmic.refcnt[EldenWl2868cLdo7] == 2u);
    assert(pmic.refcnt[EldenWl2868cLdo1] == 1u && pmic.refcnt[EldenWl2868cLdo4] == 1u);
    assert(pmic.refcnt[EldenWl2868cLdo2] == 1u && pmic.refcnt[EldenWl2868cLdo3] == 1u);

    /* Power off rear -> front MUST still keep LDO7 ON and answer chip ID! */
    assert(elden_cam_sensor_power_off(&rear) == 0);
    assert(pmic.refcnt[EldenWl2868cLdo7] == 1u);
    assert(pmic.refcnt[EldenWl2868cLdo1] == 0u && pmic.refcnt[EldenWl2868cLdo4] == 0u);
    uint16_t fid = 0;
    assert(elden_cam_sensor_read_chip_id(&front, &fid) == 0 && fid == 0x08a8u);

    /* Power off front -> ALL rails & SYS_EN turn cleanly off. */
    assert(elden_cam_sensor_power_off(&front) == 0);
    assert(mwl.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == 0x00u);
    assert(pmic.enabled_mask == 0u);

    /* Fault injection 1: AVDD write fails on S5KJNS -> rolls back DVDD + DOVDD cleanly! */
    mwl.fail_write_reg = ELDEN_WL2868C_REG_LDO4_VOUT;
    assert(elden_cam_sensor_power_on(&rear) == -5);
    assert(!rear.powered && rear.rails_enabled_count == 0u);
    assert(pmic.enabled_mask == 0u && mwl.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == 0x00u);
    mwl.fail_write_reg = -1;

    /* Fault injection 2: MCLK enable fails on S5KJNS -> re-asserts RST11 + rolls back all 3 LDOs! */
    h.mclk_calls = 0;
    h.fail_mclk_on_call = 1;
    assert(elden_cam_sensor_power_on(&rear) == -110);
    assert(!rear.powered && !rear.mclk_enabled && !rear.reset_released);
    assert(h.reset_state[ELDEN_S5KJNS_RESET_GPIO]);
    assert(pmic.enabled_mask == 0u && mwl.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == 0x00u);
    h.fail_mclk_on_call = 0;

    /* Fault injection 3: Wrong chip ID on front GC08A8 -> returns -19 AND powers off cleanly! */
    mcci1.slave_mem[0x03f1] = 0x99u;
    fid = 0;
    assert(elden_cam_sensor_probe_id(&front, &fid) == -19);
    assert(fid == 0x0899u);
    assert(!front.powered && pmic.enabled_mask == 0u && mwl.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == 0x00u);

    /* Fault injection 4: CCI NACK during ID read -> returns -5 AND powers off cleanly! */
    mcci1.slave_mem[0x03f1] = 0xa8u;
    mcci1.inject_nack_once = true;
    assert(elden_cam_sensor_probe_id(&front, &fid) == -5);
    assert(!front.powered && pmic.enabled_mask == 0u && mwl.regs[ELDEN_WL2868C_REG_LDO_ENABLE] == 0x00u);
}

int main(void)
{
    printf("=== TB322FC Dual Camera Phase 1 Host ASan/UBSan Suite ===\n");
    RUN_TEST(test_wl2868c_voltage_math_and_clamps);
    RUN_TEST(test_wl2868c_init_sequencer_and_preset_safety);
    RUN_TEST(test_wl2868c_tb322fc_limits_refcount_and_faults);
    RUN_TEST(test_cci_cmd_builder_and_timing);
    RUN_TEST(test_cci_rw16_fifo_unpack_and_recovery);
    RUN_TEST(test_s5kjns_rear_probe_sequence_and_powerdown);
    RUN_TEST(test_gc08a8_front_probe_sequence_and_powerdown);
    RUN_TEST(test_dual_sensors_shared_ldo7_and_fault_rollbacks);
    printf("ALL %d CAMERA HOST TESTS PASSED (ASan + UBSan clean)\n", gTestsPassed);
    return 0;
}

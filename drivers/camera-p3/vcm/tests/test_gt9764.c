/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan unit tests for Giantec GT9764 Rear VCM Autofocus driver (TB322FC). */

#include "EldenGt9764.h"
#include "EldenCamCci.h"
#include "EldenWl2868c.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_passed = 0;

#define RUN_TEST(fn)                \
    do {                            \
        fn();                       \
        g_passed++;                 \
        printf("[PASS] %s\n", #fn); \
    } while (0)

/* ==================== Mock GT9764 I2C + Rail Environment ==================== */

#define MAX_OPS 128u

enum MockOpKind {
    OpVddioOn = 1,
    OpVddioOff,
    OpVddOn,
    OpVddOff,
    OpWrite8,
    OpWrite16,
    OpDelay,
};

typedef struct {
    enum MockOpKind kind;
    uint8_t  addr7;
    uint8_t  reg;
    uint16_t val;
    uint32_t delay_us;
} MockOp;

typedef struct {
    MockOp   ops[MAX_OPS];
    size_t   op_count;
    uint8_t  regs[16];
    bool     vddio;
    bool     vdd;
    int      fail_vdd_on;
    int      fail_write_at;
    uint32_t write_calls;
    uint64_t total_delay_us;
} MockVcmHw;

static void record_op(MockVcmHw *hw, MockOp op)
{
    if (hw->op_count < MAX_OPS) hw->ops[hw->op_count++] = op;
}

static int mock_write8(void *ctx, uint8_t addr7, uint8_t reg8, uint8_t val)
{
    MockVcmHw *hw = (MockVcmHw *)ctx;
    hw->write_calls++;
    if (hw->fail_write_at > 0 && (int)hw->write_calls == hw->fail_write_at) return -5;
    assert(hw->vddio && hw->vdd);
    if (reg8 < 16u) hw->regs[reg8] = val;
    MockOp op = { OpWrite8, addr7, reg8, val, 0u };
    record_op(hw, op);
    return 0;
}

static int mock_write16be(void *ctx, uint8_t addr7, uint8_t reg8, uint16_t val)
{
    MockVcmHw *hw = (MockVcmHw *)ctx;
    hw->write_calls++;
    if (hw->fail_write_at > 0 && (int)hw->write_calls == hw->fail_write_at) return -5;
    assert(hw->vddio && hw->vdd);
    if (reg8 + 1u < 16u) {
        hw->regs[reg8] = (uint8_t)((val >> 8) & 0xffu);
        hw->regs[reg8 + 1u] = (uint8_t)(val & 0xffu);
    }
    MockOp op = { OpWrite16, addr7, reg8, val, 0u };
    record_op(hw, op);
    return 0;
}

static int mock_read8(void *ctx, uint8_t addr7, uint8_t reg8, uint8_t *val_out)
{
    MockVcmHw *hw = (MockVcmHw *)ctx;
    (void)addr7;
    assert(hw->vddio && hw->vdd);
    *val_out = (reg8 < 16u) ? hw->regs[reg8] : 0u;
    return 0;
}

static int mock_set_vddio(void *ctx, bool en)
{
    MockVcmHw *hw = (MockVcmHw *)ctx;
    hw->vddio = en;
    MockOp op = { en ? OpVddioOn : OpVddioOff, 0u, 0u, 0u, 0u };
    record_op(hw, op);
    return 0;
}

static int mock_set_vdd(void *ctx, bool en)
{
    MockVcmHw *hw = (MockVcmHw *)ctx;
    if (en && hw->fail_vdd_on) return hw->fail_vdd_on;
    hw->vdd = en;
    MockOp op = { en ? OpVddOn : OpVddOff, 0u, 0u, 0u, 0u };
    record_op(hw, op);
    return 0;
}

static void mock_delay(void *ctx, unsigned us)
{
    MockVcmHw *hw = (MockVcmHw *)ctx;
    hw->total_delay_us += us;
    MockOp op = { OpDelay, 0u, 0u, 0u, us };
    record_op(hw, op);
}

static void init_mock_vcm(MockVcmHw *hw, EldenGt9764 *vcm)
{
    memset(hw, 0, sizeof(*hw));
    hw->regs[ELDEN_GT9764_REG_IC_INFO] = 0xf2u;
    hw->regs[ELDEN_GT9764_REG_IC_VERSION] = 0x01u;
    EldenGt9764Config cfg = elden_gt9764_tb322fc_config();
    EldenGt9764Io io = {
        hw, mock_write8, mock_write16be, mock_read8,
        mock_set_vddio, mock_set_vdd, mock_delay,
    };
    assert(elden_gt9764_init(vcm, &cfg, NULL, &io) == 0);
}

/* ==================== Tests ==================== */

static void test_tb322fc_config_and_encoding(void)
{
    EldenGt9764Config cfg = elden_gt9764_tb322fc_config();
    assert(cfg.i2c_addr == 0x0cu);
    assert(cfg.aac_mode == 0x40u);
    assert(cfg.aac_timing == 0x7cu);
    assert(cfg.settling_time_us == 7000u);
    assert(cfg.init_position == 512u);
    assert(cfg.vddio_ldo == EldenWl2868cLdo7);
    assert(cfg.vddio_uv == 1800000u);
    assert(cfg.vdd_ldo == EldenWl2868cLdo5);
    assert(cfg.vdd_uv == 2808000u);
    assert(cfg.off_cooldown_us == 100000u);

    assert(elden_gt9764_clamp_position(0u) == 0u);
    assert(elden_gt9764_clamp_position(512u) == 512u);
    assert(elden_gt9764_clamp_position(1023u) == 1023u);
    assert(elden_gt9764_clamp_position(4096u) == 1023u);

    uint8_t msb = 0xffu, lsb = 0xffu;
    elden_gt9764_encode_position(0x02a5u, &msb, &lsb);
    assert(msb == 0x02u && lsb == 0xa5u);
    elden_gt9764_encode_position(2000u, &msb, &lsb);
    assert(msb == 0x03u && lsb == 0xffu);
}

static void test_power_on_sequence_and_aac_regs(void)
{
    MockVcmHw hw;
    EldenGt9764 vcm;
    init_mock_vcm(&hw, &vcm);

    assert(elden_gt9764_power_on(&vcm) == 0);
    assert(vcm.powered);
    assert(hw.vddio && hw.vdd);
    assert(vcm.ic_info == 0xf2u);
    assert(vcm.ic_version == 0x01u);
    assert(elden_gt9764_get_position(&vcm) == 512u);

    /* Verify exact power-on rail order and init register writes. */
    assert(hw.op_count >= 14u);
    assert(hw.ops[0].kind == OpVddioOn);
    assert(hw.ops[1].kind == OpVddOn);
    assert(hw.ops[2].kind == OpDelay && hw.ops[2].delay_us == 10000u);
    assert(hw.ops[3].kind == OpWrite8 && hw.ops[3].addr7 == 0x0cu &&
           hw.ops[3].reg == ELDEN_GT9764_REG_CONTROL && hw.ops[3].val == 0x02u);
    assert(hw.ops[4].kind == OpDelay && hw.ops[4].delay_us == 100u);
    assert(hw.ops[5].kind == OpWrite8 && hw.ops[5].reg == ELDEN_GT9764_REG_POSITION_MSB && hw.ops[5].val == 0x02u);
    assert(hw.ops[7].kind == OpWrite8 && hw.ops[7].reg == ELDEN_GT9764_REG_POSITION_LSB && hw.ops[7].val == 0x00u);
    assert(hw.ops[9].kind == OpWrite8 && hw.ops[9].reg == ELDEN_GT9764_REG_AAC_MODE && hw.ops[9].val == 0x40u);
    assert(hw.ops[11].kind == OpWrite8 && hw.ops[11].reg == ELDEN_GT9764_REG_AAC_TIMING && hw.ops[11].val == 0x7cu);
    assert(hw.ops[13].kind == OpDelay && hw.ops[13].delay_us == 7000u);

    /* Idempotent second power_on does nothing. */
    size_t ops_before = hw.op_count;
    assert(elden_gt9764_power_on(&vcm) == 0);
    assert(hw.op_count == ops_before);
}

static void test_position_moves_clamping_and_soft_landing(void)
{
    MockVcmHw hw;
    EldenGt9764 vcm;
    init_mock_vcm(&hw, &vcm);

    /* Setting position while powered off caches target and applies upon power_on. */
    uint16_t applied = 0u;
    assert(elden_gt9764_set_position(&vcm, 700u, &applied) == 0);
    assert(applied == 700u);
    assert(hw.op_count == 0u);

    assert(elden_gt9764_power_on(&vcm) == 0);
    assert(elden_gt9764_get_position(&vcm) == 700u);
    assert(((uint16_t)hw.regs[ELDEN_GT9764_REG_POSITION_MSB] << 8 |
            hw.regs[ELDEN_GT9764_REG_POSITION_LSB]) == 700u);

    /* Out-of-range position clamps safely to 1023. */
    assert(elden_gt9764_set_position(&vcm, 9999u, &applied) == 0);
    assert(applied == 1023u);
    assert(elden_gt9764_get_position(&vcm) == 1023u);

    /* Smooth ramp from 1023 -> 256 in 256-code steps (3 steps: 767 -> 511 -> 256). */
    uint32_t moves_before = vcm.moves;
    assert(elden_gt9764_ramp_position(&vcm, 256u, 256u, &applied) == 0);
    assert(applied == 256u);
    assert(vcm.moves - moves_before == 3u);

    /* Power-off from 256 with default step 64 -> 4 soft-landing steps (192, 128, 64, 0),
     * then CONTROL=PD (0x01), then VDD off -> VDDIO off -> 100 ms AN971 cooldown! */
    hw.op_count = 0u;
    assert(elden_gt9764_power_off(&vcm) == 0);
    assert(!vcm.powered && !hw.vdd && !hw.vddio);
    assert(vcm.soft_steps == 4u);
    assert(vcm.position == 0u);

    /* Verify monotonically decreasing soft-landing sequence + PD + reverse rail order + 100ms delay. */
    assert(hw.ops[0].kind == OpWrite16 && hw.ops[0].val == 192u);
    assert(hw.ops[1].kind == OpDelay   && hw.ops[1].delay_us == 7000u);
    assert(hw.ops[2].kind == OpWrite16 && hw.ops[2].val == 128u);
    assert(hw.ops[4].kind == OpWrite16 && hw.ops[4].val == 64u);
    assert(hw.ops[6].kind == OpWrite16 && hw.ops[6].val == 0u);
    assert(hw.ops[8].kind == OpWrite8  && hw.ops[8].reg == ELDEN_GT9764_REG_CONTROL &&
           hw.ops[8].val == ELDEN_GT9764_CTRL_PD);
    assert(hw.ops[9].kind == OpDelay   && hw.ops[9].delay_us == ELDEN_GT9764_PD_DELAY_US);
    assert(hw.ops[10].kind == OpVddOff);
    assert(hw.ops[11].kind == OpVddioOff);
    assert(hw.ops[12].kind == OpDelay  && hw.ops[12].delay_us == 100000u);

    /* Idempotent second power-off is a clean no-op. */
    hw.op_count = 0u;
    assert(elden_gt9764_power_off(&vcm) == 0);
    assert(hw.op_count == 0u);
}

static void test_fault_rollback_and_invalid_args(void)
{
    MockVcmHw hw;
    EldenGt9764 vcm;
    init_mock_vcm(&hw, &vcm);

    /* Case 1: VDD rail fails -> VDDIO is rolled back cleanly. */
    hw.fail_vdd_on = -5;
    assert(elden_gt9764_power_on(&vcm) == -5);
    assert(!vcm.powered && !hw.vddio && !hw.vdd);

    /* Case 2: I2C NACK on 3rd init write -> both rails disabled + AN971 cooldown applied. */
    init_mock_vcm(&hw, &vcm);
    hw.fail_write_at = 3;
    assert(elden_gt9764_power_on(&vcm) == -5);
    assert(!vcm.powered && !hw.vddio && !hw.vdd);
    assert(hw.total_delay_us >= 100000u);

    /* Invalid config rejections. */
    EldenGt9764Config bad = elden_gt9764_tb322fc_config();
    bad.settling_time_us = 0u;
    EldenGt9764Io io = { &hw, mock_write8, mock_write16be, mock_read8, NULL, NULL, mock_delay };
    assert(elden_gt9764_init(&vcm, &bad, NULL, &io) == -22);
    bad = elden_gt9764_tb322fc_config();
    bad.init_position = 1024u;
    assert(elden_gt9764_init(&vcm, &bad, NULL, &io) == -22);
    assert(elden_gt9764_power_on(NULL) == -22);
    assert(elden_gt9764_set_position(NULL, 100u, NULL) == -22);
}

/* ==================== Integration with WL2868C PMIC + SM8750 CCI0 ==================== */

typedef struct {
    uint8_t pmic_regs[0x26];
    uint32_t cci_irq;
    uint32_t cci_words;
    uint32_t cci_writes;
    uint8_t last_tx[16];
    size_t  last_tx_len;
} MockPmicCci;

static int pmic_rd8(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    MockPmicCci *m = (MockPmicCci *)ctx;
    assert(addr == ELDEN_WL2868C_I2C_ADDR && reg <= ELDEN_WL2868C_MAX_REG);
    *val = m->pmic_regs[reg];
    return 0;
}

static int pmic_wr8(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    MockPmicCci *m = (MockPmicCci *)ctx;
    assert(addr == ELDEN_WL2868C_I2C_ADDR && reg <= ELDEN_WL2868C_MAX_REG);
    m->pmic_regs[reg] = val;
    return 0;
}

static uint32_t cci_rd32(void *ctx, uint32_t off)
{
    MockPmicCci *m = (MockPmicCci *)ctx;
    if (off == CCI_HW_VERSION) return 0x10080000u;
    if (off == CCI_IRQ_STATUS_0) return m->cci_irq;
    if (off == CCI_I2C_Mm_Qn_CUR_WORD_CNT(0u, 1u)) return m->cci_words;
    if (off == CCI_I2C_Mm_READ_BUF_LEVEL(0u)) return 1u;
    if (off == CCI_I2C_Mm_READ_DATA(0u)) return 0x0000f200u;
    return 0u;
}

static void cci_wr32(void *ctx, uint32_t off, uint32_t val)
{
    MockPmicCci *m = (MockPmicCci *)ctx;
    if (off == CCI_RESET_CMD) {
        m->cci_words = 0u;
        m->cci_irq |= CCI_IRQ_RST_DONE_ACK;
    } else if (off == CCI_HALT_REQ) {
        m->cci_irq |= CCI_IRQ_M0_Q0Q1_HALT_ACK;
    } else if (off == CCI_IRQ_CLEAR_0) {
        m->cci_irq &= ~val;
    } else if (off == CCI_I2C_Mm_Qn_LOAD_DATA(0u, 1u)) {
        m->cci_words++;
    } else if (off == CCI_QUEUE_START) {
        m->cci_words = 0u;
        m->cci_writes++;
        m->cci_irq |= CCI_IRQ_M0_Q1_REPORT | CCI_IRQ_M0_RD_DONE;
    }
}

static void noop_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }

static void test_wl2868c_and_cci0_integration(void)
{
    MockPmicCci m;
    memset(&m, 0, sizeof(m));
    m.pmic_regs[ELDEN_WL2868C_REG_DEVICE_ID] = ELDEN_WL2868C_DEVICE_ID_VALUE;

    EldenWl2868c pmic;
    EldenWl2868cIo pio = { &m, pmic_rd8, pmic_wr8, NULL, noop_delay };
    assert(elden_wl2868c_init(&pmic, &pio, ELDEN_WL2868C_I2C_ADDR, false) == 0);
    elden_wl2868c_apply_tb322fc_limits(&pmic);

    /* Simulate S5KJNS already holding a reference on shared LDO7 (1.800 V DOVDD). */
    assert(elden_wl2868c_configure_and_enable(&pmic, EldenWl2868cLdo7, ELDEN_WL2868C_TB322FC_LDO7_UV) == 0);
    assert(pmic.refcnt[EldenWl2868cLdo7] == 1u);

    EldenCamCci cci0;
    EldenCciIo cio = { &m, cci_rd32, cci_wr32, noop_delay };
    assert(elden_cci_init(&cci0, &cio, EldenCciClk37p5MHz) == 0);

    EldenGt9764 vcm;
    EldenGt9764Config cfg = elden_gt9764_tb322fc_config();
    assert(elden_gt9764_init_cci(&vcm, &cfg, &pmic, &cci0, NULL, NULL) == 0);

    assert(elden_gt9764_power_on(&vcm) == 0);
    assert(pmic.refcnt[EldenWl2868cLdo7] == 2u); /* Shared LDO7 refcounted! */
    assert(pmic.refcnt[EldenWl2868cLdo5] == 1u); /* LDO5 2.808 V active! */
    assert(m.pmic_regs[ELDEN_WL2868C_REG_LDO5_VOUT] == 0xa3u);
    assert(m.cci_writes >= 5u);

    uint16_t applied = 0u;
    assert(elden_gt9764_set_position(&vcm, 320u, &applied) == 0);
    assert(applied == 320u);

    assert(elden_gt9764_power_off(&vcm) == 0);
    assert(pmic.refcnt[EldenWl2868cLdo5] == 0u); /* LDO5 off */
    assert(pmic.refcnt[EldenWl2868cLdo7] == 1u); /* Shared LDO7 STILL ON for S5KJNS! */
    assert(vcm.soft_steps == 5u); /* 320 -> 256 -> 192 -> 128 -> 64 -> 0 */
}

static void test_deferred_off_cooldown_for_kernel_p3(void)
{
    MockVcmHw hw;
    EldenGt9764 vcm;
    init_mock_vcm(&hw, &vcm);

    assert(!vcm.defer_off_cooldown);
    elden_gt9764_set_deferred_cooldown(&vcm, true);
    assert(vcm.defer_off_cooldown);

    assert(elden_gt9764_power_on(&vcm) == 0);
    assert(vcm.powered && elden_gt9764_get_position(&vcm) == 512u);

    /* Power-off performs full 8-step soft landing + PD + reverse rail teardown,
     * but skips the blocking 100 ms AN971 sleep so kernel defers cooldown to next rear start. */
    hw.op_count = 0u;
    hw.total_delay_us = 0u;
    assert(elden_gt9764_power_off(&vcm) == 0);
    assert(!vcm.powered && !hw.vdd && !hw.vddio);
    assert(vcm.soft_steps == 8u);
    assert(vcm.position == 0u);
    for (size_t i = 0u; i < hw.op_count; ++i) {
        assert(!(hw.ops[i].kind == OpDelay && hw.ops[i].delay_us == 100000u));
    }
    assert(hw.ops[hw.op_count - 2u].kind == OpVddOff);
    assert(hw.ops[hw.op_count - 1u].kind == OpVddioOff);

    /* Toggling defer back to false restores the 100 ms blocking AN971 cooldown. */
    elden_gt9764_set_deferred_cooldown(&vcm, false);
    assert(elden_gt9764_power_on(&vcm) == 0);
    hw.op_count = 0u;
    assert(elden_gt9764_power_off(&vcm) == 0);
    assert(hw.ops[hw.op_count - 1u].kind == OpDelay && hw.ops[hw.op_count - 1u].delay_us == 100000u);
}

int main(void)
{
    RUN_TEST(test_tb322fc_config_and_encoding);
    RUN_TEST(test_power_on_sequence_and_aac_regs);
    RUN_TEST(test_position_moves_clamping_and_soft_landing);
    RUN_TEST(test_fault_rollback_and_invalid_args);
    RUN_TEST(test_wl2868c_and_cci0_integration);
    RUN_TEST(test_deferred_off_cooldown_for_kernel_p3);
    printf("\nAll %d GT9764 VCM host tests PASSED (ASan/UBSan clean).\n", g_passed);
    return 0;
}

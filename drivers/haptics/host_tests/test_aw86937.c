/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Comprehensive host unit tests for TB322FC Dual AW86937 + SM8750 I2C6 (Wrap1 SE6) driver.
 * Builds with: clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined */
#include "EldenAw86937.h"
#include "EldenHapticsHw.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* ==================== Mock AW86937 Dual-Channel Chip Model ==================== */

typedef struct {
    uint8_t regs[256];
    uint8_t sram[0x2000];
    uint16_t ram_ptr;
    bool present;
    bool nack_next;
    bool in_reset;
    unsigned reset_pulses;
    unsigned soft_resets;
    unsigned stop_2step_count;
    unsigned play_cont_count;
    unsigned play_ram_count;
    bool saw_illegal_playcfg4_stop_bit;
    bool saw_boost_over_7v;
    bool corrupt_sram_readback;
    uint8_t inject_fault_on_go;
    uint8_t last_playcfg3_before_go;
    unsigned active_ticks;
    bool playing;
    uint8_t play_mode;
} MockChip;

typedef struct {
    MockChip ch[2]; /* 0 = Left (0x5A), 1 = Right (0x5B) */
    uint64_t total_us;
} MockBus;

static void mock_chip_reset_regs(MockChip *c, uint16_t chip_id, uint8_t rev_id)
{
    memset(c->regs, 0, sizeof(c->regs));
    c->regs[AW86937_REG_CHIPIDH] = (uint8_t)(chip_id >> 8);
    c->regs[AW86937_REG_CHIPIDL] = (uint8_t)(chip_id & 0xffu);
    c->regs[AW86937_REG_REVID] = rev_id;
    c->regs[AW86937_REG_PLAYCFG1] = 0x51u; /* Intentionally dirty: bit6=1 + 9V(0x11) to prove init fixes it! */
    c->regs[AW86937_REG_GLBRD5] = AW86937_GLBRD5_STANDBY;
    c->ram_ptr = 0;
    c->playing = false;
    c->active_ticks = 0;
}

static MockChip *find_chip(MockBus *b, uint8_t addr)
{
    if (addr == ELDEN_AW86937_LEFT_ADDR) return &b->ch[0];
    if (addr == ELDEN_AW86937_RIGHT_ADDR) return &b->ch[1];
    return NULL;
}

static int mock_read8(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    MockBus *b = (MockBus *)ctx;
    MockChip *c = find_chip(b, addr);
    if (!c || !c->present || c->in_reset) return -5;
    if (c->nack_next) {
        c->nack_next = false;
        return -5;
    }
    if (reg == AW86937_REG_RAMDATA) {
        if (!(c->regs[AW86937_REG_SYSCTRL3] & AW86937_SYSCTRL3_EN_RAMINIT_MASK)) return -5;
        uint8_t v = (c->ram_ptr < sizeof(c->sram)) ? c->sram[c->ram_ptr] : 0xffu;
        if (c->corrupt_sram_readback && c->ram_ptr == AW86937_RAM_BASE_ADDR + 12u) v ^= 0x55u;
        c->ram_ptr = (uint16_t)(c->ram_ptr + 1u);
        *val = v;
        return 0;
    }
    *val = c->regs[reg];
    if (reg == AW86937_REG_SYSINT) {
        c->regs[AW86937_REG_SYSINT] = 0u; /* Read-to-clear */
    }
    return 0;
}

static int mock_write8(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    MockBus *b = (MockBus *)ctx;
    MockChip *c = find_chip(b, addr);
    if (!c || !c->present || c->in_reset) return -5;
    if (c->nack_next) {
        c->nack_next = false;
        return -5;
    }
    if (reg == AW86937_REG_RSTCFG && val == AW86937_RSTCFG_SOFTRST) {
        uint16_t id = (uint16_t)(((uint16_t)c->regs[AW86937_REG_CHIPIDH] << 8) | c->regs[AW86937_REG_CHIPIDL]);
        uint8_t rev = c->regs[AW86937_REG_REVID];
        ++c->soft_resets;
        mock_chip_reset_regs(c, id, rev);
        return 0;
    }
    if (reg == AW86937_REG_PLAYCFG1) {
        if ((val & AW86937_PLAYCFG1_BST_VOUT_MASK) > AW86937_PLAYCFG1_BST_MAX) {
            c->saw_boost_over_7v = true;
        }
    }
    if (reg == AW86937_REG_RAMADDRH) {
        c->regs[reg] = val;
        c->ram_ptr = (uint16_t)(((uint16_t)val << 8) | (c->ram_ptr & 0xffu));
        return 0;
    }
    if (reg == AW86937_REG_RAMADDRL) {
        c->regs[reg] = val;
        c->ram_ptr = (uint16_t)((c->ram_ptr & 0xff00u) | val);
        return 0;
    }
    if (reg == AW86937_REG_RAMDATA) {
        if (!(c->regs[AW86937_REG_SYSCTRL3] & AW86937_SYSCTRL3_EN_RAMINIT_MASK)) return -5;
        if (c->ram_ptr < sizeof(c->sram)) c->sram[c->ram_ptr] = val;
        c->ram_ptr = (uint16_t)(c->ram_ptr + 1u);
        return 0;
    }
    if (reg == AW86937_REG_PLAYCFG4) {
        if (val & 0x02u) {
            /* AW86927 STOP bit must NEVER be used on AW86937! */
            c->saw_illegal_playcfg4_stop_bit = true;
        }
        if (val & AW86937_PLAYCFG4_GO) {
            uint8_t mode = c->regs[AW86937_REG_PLAYCFG3] & AW86937_PLAYCFG3_PLAY_MODE_MASK;
            c->last_playcfg3_before_go = c->regs[AW86937_REG_PLAYCFG3];
            if (mode == AW86937_PLAYCFG3_MODE_STOP) {
                ++c->stop_2step_count;
                c->playing = false;
                c->regs[AW86937_REG_GLBRD5] = AW86937_GLBRD5_STANDBY;
            } else if (mode == AW86937_PLAYCFG3_MODE_CONT) {
                ++c->play_cont_count;
                c->playing = true;
                c->play_mode = mode;
                c->regs[AW86937_REG_GLBRD5] = 0x06u; /* Active CONT state observed on real TB322FC */
                if (c->inject_fault_on_go) {
                    c->regs[AW86937_REG_SYSINT] |= c->inject_fault_on_go;
                    c->inject_fault_on_go = 0;
                }
            } else if (mode == AW86937_PLAYCFG3_MODE_RAM) {
                ++c->play_ram_count;
                c->playing = true;
                c->play_mode = mode;
                c->active_ticks = 3u;
                c->regs[AW86937_REG_GLBRD5] = 0x07u; /* Active RAM playback */
                if (c->inject_fault_on_go) {
                    c->regs[AW86937_REG_SYSINT] |= c->inject_fault_on_go;
                    c->inject_fault_on_go = 0;
                }
            }
        }
        c->regs[reg] = val;
        return 0;
    }
    c->regs[reg] = val;
    return 0;
}

static int mock_read_burst(void *ctx, uint8_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        int rc = mock_read8(ctx, addr, reg, &buf[i]);
        if (rc != 0) return rc;
    }
    return 0;
}

static int mock_write_burst(void *ctx, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        int rc = mock_write8(ctx, addr, reg, buf[i]);
        if (rc != 0) return rc;
    }
    return 0;
}

static int mock_set_reset(void *ctx, uint8_t ch, bool assert_reset)
{
    MockBus *b = (MockBus *)ctx;
    if (ch > 1u) return -22;
    if (assert_reset) {
        b->ch[ch].in_reset = true;
        ++b->ch[ch].reset_pulses;
    } else {
        b->ch[ch].in_reset = false;
    }
    return 0;
}

static void mock_delay_us(void *ctx, unsigned us)
{
    MockBus *b = (MockBus *)ctx;
    b->total_us += us;
    for (unsigned i = 0; i < 2u; ++i) {
        MockChip *c = &b->ch[i];
        if (c->playing && c->play_mode == AW86937_PLAYCFG3_MODE_RAM && c->active_ticks > 0u) {
            --c->active_ticks;
            if (c->active_ticks == 0u) {
                c->playing = false;
                c->regs[AW86937_REG_GLBRD5] = AW86937_GLBRD5_STANDBY;
                c->regs[AW86937_REG_SYSINT] |= AW86937_SYSINT_DONEI;
            }
        }
    }
}

/* ==================== AW86937 Unit Tests ==================== */

static void test_probe_valid_invalid_nack(void)
{
    MockBus bus;
    memset(&bus, 0, sizeof(bus));
    bus.ch[0].present = true;
    mock_chip_reset_regs(&bus.ch[0], AW86937_CHIP_ID, 0x02u);
    bus.ch[1].present = true;
    mock_chip_reset_regs(&bus.ch[1], 0x9270u, 0x01u); /* Wrong chip ID (AW86927) */

    EldenAw86937Io io = { &bus, mock_read8, mock_write8, mock_read_burst, mock_write_burst, mock_set_reset, mock_delay_us };
    EldenAw86937 left, right;

    /* Valid AW86937 probe on Left 0x5A */
    CHECK(elden_aw86937_probe(&left, &io, ELDEN_AW86937_LEFT_ADDR, 0u) == 0);
    CHECK(left.probed);
    CHECK(left.chip_id == AW86937_CHIP_ID);
    CHECK(left.rev_id == 0x02u);
    CHECK(bus.ch[0].reset_pulses == 1u);
    CHECK(bus.ch[0].soft_resets == 1u);
    /* Verify 8.5 V stock boost cap & 2-bit bypass mask cleared (dirty reset value was 0x51 -> must be 0x0f!) */
    CHECK((bus.ch[0].regs[AW86937_REG_PLAYCFG1] & 0x7fu) == AW86937_PLAYCFG1_BST_MAX);
    CHECK(!bus.ch[0].saw_boost_over_7v);
    CHECK(!bus.ch[0].saw_illegal_playcfg4_stop_bit);
    CHECK(bus.ch[0].regs[AW86937_REG_TMCFG] == AW86937_TMCFG_LOCK);
    CHECK(bus.ch[0].regs[AW86937_REG_ANACFG10] == 0x1cu);
    CHECK(bus.ch[0].regs[AW86937_REG_ANACFG24] == 0x41u);
    CHECK(bus.ch[0].regs[AW86937_REG_CONTCFG2] == AW86937_CONTCFG2_F_PRE_170HZ);
    CHECK((bus.ch[0].regs[AW86937_REG_CONTCFG5] & AW86937_CONTCFG5_BRK_GAIN_MASK) == AW86937_CONTCFG5_BRK_GAIN_DEFAULT);
    CHECK(bus.ch[0].regs[AW86937_REG_CONTCFG10] == AW86937_CONTCFG10_BRK_TIME_DEFAULT);
    CHECK((bus.ch[0].regs[AW86937_REG_CONTCFG11] & AW86937_CONTCFG11_TRACK_MARGIN_MASK) == AW86937_CONTCFG11_TRACK_MARGIN_DEF);
    CHECK((bus.ch[0].regs[AW86937_REG_DETCFG2] & AW86937_DETCFG2_D2S_GAIN_MASK) == AW86937_DETCFG2_D2S_GAIN_DEFAULT);
    CHECK(bus.ch[0].stop_2step_count >= 1u);
    CHECK((left.last_glbrd5 & AW86937_GLBRD5_STATE_MASK) == AW86937_GLBRD5_STANDBY);

    /* Invalid CHIPID (0x9270) must fail with -19 */
    CHECK(elden_aw86937_probe(&right, &io, ELDEN_AW86937_RIGHT_ADDR, 1u) == -19);
    CHECK(!right.probed);
    CHECK(right.chip_id == 0x9270u);

    /* NACK / absent device must fail with -5 */
    bus.ch[1].present = false;
    CHECK(elden_aw86937_probe(&right, &io, ELDEN_AW86937_RIGHT_ADDR, 1u) == -5);
    CHECK(!right.probed);

    /* Transient single NACK recovered via bounded retry */
    bus.ch[1].present = true;
    mock_chip_reset_regs(&bus.ch[1], AW86937_CHIP_ID, 0x03u);
    bus.ch[1].nack_next = true;
    CHECK(elden_aw86937_probe(&right, &io, ELDEN_AW86937_RIGHT_ADDR, 1u) == 0);
    CHECK(right.probed && right.chip_id == AW86937_CHIP_ID && right.rev_id == 0x03u);
}

static void test_cont_pulse_and_2step_stop(void)
{
    MockBus bus;
    memset(&bus, 0, sizeof(bus));
    bus.ch[0].present = true;
    mock_chip_reset_regs(&bus.ch[0], AW86937_CHIP_ID, 0x01u);

    EldenAw86937Io io = { &bus, mock_read8, mock_write8, mock_read_burst, mock_write_burst, mock_set_reset, mock_delay_us };
    EldenAw86937 dev;
    CHECK(elden_aw86937_probe(&dev, &io, ELDEN_AW86937_LEFT_ADDR, 0u) == 0);

    unsigned stops_before = bus.ch[0].stop_2step_count;
    /* Request over-range drv_lvl (0xff -> clamped to 0x7f) and over-range duration (500 ms -> clamped to 80 ms) */
    uint64_t t0 = bus.total_us;
    CHECK(elden_aw86937_play_cont_pulse(&dev, 0xffu, 500u) == 0);
    CHECK(bus.total_us - t0 >= 80000ull && bus.total_us - t0 < 100000ull);
    CHECK(bus.ch[0].play_cont_count == 1u);
    CHECK(bus.ch[0].stop_2step_count >= stops_before + 2u); /* pre-stop + post-stop */
    CHECK(!bus.ch[0].saw_illegal_playcfg4_stop_bit);
    CHECK(!bus.ch[0].saw_boost_over_7v);
    CHECK(bus.ch[0].regs[AW86937_REG_CONTCFG6] == (uint8_t)(AW86937_CONT_TRACK_DEFAULT | 0x7fu));
    CHECK(bus.ch[0].regs[AW86937_REG_CONTCFG7] == (uint8_t)(0x7fu >> AW86937_CONT_DRV2_SHIFT));
    CHECK(bus.ch[0].regs[AW86937_REG_CONTCFG8] == AW86937_CONT_DRV1_TIME_DEFAULT);
    CHECK(bus.ch[0].regs[AW86937_REG_CONTCFG9] == AW86937_CONT_CFG9_DEFAULT);
    CHECK((bus.ch[0].regs[AW86937_REG_VBATCTRL] & AW86937_VBATCTRL_VBAT_MODE_MASK) == AW86937_VBATCTRL_VBAT_MODE_HW);
    CHECK((bus.ch[0].regs[AW86937_REG_PLAYCFG1] & 0x7fu) == AW86937_PLAYCFG1_BST_MAX);
    CHECK((bus.ch[0].regs[AW86937_REG_GLBRD5] & AW86937_GLBRD5_STATE_MASK) == AW86937_GLBRD5_STANDBY);
    CHECK(!bus.ch[0].playing);
}

static void test_ram_waveform_load_verify_and_play(void)
{
    MockBus bus;
    memset(&bus, 0, sizeof(bus));
    bus.ch[0].present = true;
    mock_chip_reset_regs(&bus.ch[0], AW86937_CHIP_ID, 0x01u);

    EldenAw86937Io io = { &bus, mock_read8, mock_write8, mock_read_burst, mock_write_burst, mock_set_reset, mock_delay_us };
    EldenAw86937 dev;
    CHECK(elden_aw86937_probe(&dev, &io, ELDEN_AW86937_LEFT_ADDR, 0u) == 0);

    /* Corrupt SRAM readback must fail with -84 (-EILSEQ) AND still clear EN_RAMINIT! */
    bus.ch[0].corrupt_sram_readback = true;
    CHECK(elden_aw86937_load_ram_waveform(&dev) == -84);
    CHECK(!dev.ram_loaded);
    CHECK((bus.ch[0].regs[AW86937_REG_SYSCTRL3] & AW86937_SYSCTRL3_EN_RAMINIT_MASK) == 0u);
    /* Playing RAM click before load succeeded must fail with -19 */
    CHECK(elden_aw86937_play_ram_click(&dev, 0x60u, 2u) == -19);

    /* Clean load & full 146-byte readback verify (5 B header + 141 B 170.2 Hz sine) */
    bus.ch[0].corrupt_sram_readback = false;
    CHECK(elden_aw86937_load_ram_waveform(&dev) == 0);
    CHECK(dev.ram_loaded);
    CHECK((bus.ch[0].regs[AW86937_REG_SYSCTRL3] & AW86937_SYSCTRL3_EN_RAMINIT_MASK) == 0u);
    /* Verify SRAM header at 0x0800..0x0804: version=1, start=0x0805, end=0x0891 */
    CHECK(bus.ch[0].sram[0x0800] == 0x01u);
    CHECK(bus.ch[0].sram[0x0801] == 0x08u && bus.ch[0].sram[0x0802] == 0x05u);
    CHECK(bus.ch[0].sram[0x0803] == 0x08u && bus.ch[0].sram[0x0804] == 0x91u);
    CHECK(bus.ch[0].sram[0x0891] == 0xfbu);

    /* Play RAM click (clamped loops=15 -> 7, gain=0xff -> 0x80) */
    CHECK(elden_aw86937_play_ram_click(&dev, 0xffu, 15u) == 0);
    CHECK(bus.ch[0].play_ram_count == 1u);
    CHECK(bus.ch[0].regs[AW86937_REG_PLAYCFG2] == AW86937_RAM_GAIN_MAX);
    CHECK((bus.ch[0].regs[AW86937_REG_WAVCFG1] & 0x7fu) == 1u);
    CHECK((bus.ch[0].regs[AW86937_REG_WAVCFG2] & 0x7fu) == 0u);
    CHECK(((bus.ch[0].regs[AW86937_REG_WAVCFG9] >> 4) & 0x0fu) == AW86937_RAM_LOOPS_MAX);
    CHECK(!bus.ch[0].saw_illegal_playcfg4_stop_bit);
    CHECK(!bus.ch[0].saw_boost_over_7v);
    CHECK(!bus.ch[0].playing);
}

static void test_sysint_fault_abort(void)
{
    const uint8_t faults[5] = {
        AW86937_SYSINT_UVLI, AW86937_SYSINT_OCDI, AW86937_SYSINT_OTI,
        AW86937_SYSINT_BST_OVPI, AW86937_SYSINT_BST_SCPI
    };
    for (unsigned i = 0; i < 5u; ++i) {
        MockBus bus;
        memset(&bus, 0, sizeof(bus));
        bus.ch[0].present = true;
        mock_chip_reset_regs(&bus.ch[0], AW86937_CHIP_ID, 0x01u);

        EldenAw86937Io io = { &bus, mock_read8, mock_write8, NULL, NULL, mock_set_reset, mock_delay_us };
        EldenAw86937 dev;
        CHECK(elden_aw86937_probe(&dev, &io, ELDEN_AW86937_LEFT_ADDR, 0u) == 0);

        bus.ch[0].inject_fault_on_go = faults[i];
        unsigned stops_before = bus.ch[0].stop_2step_count;
        CHECK(elden_aw86937_play_cont_pulse(&dev, 0x50u, 25u) == -5);
        CHECK(dev.faulted);
        CHECK((dev.fault_flags & faults[i]) == faults[i]);
        CHECK(!bus.ch[0].playing);
        CHECK(bus.ch[0].stop_2step_count >= stops_before + 2u); /* pre-stop + immediate fault-abort stop */
        /* Further playback must be refused while faulted */
        CHECK(elden_aw86937_play_cont_pulse(&dev, 0x50u, 25u) == -5);
    }
}

static void test_dual_lr_independent_channels(void)
{
    MockBus bus;
    memset(&bus, 0, sizeof(bus));
    bus.ch[0].present = true;
    bus.ch[1].present = true;
    mock_chip_reset_regs(&bus.ch[0], AW86937_CHIP_ID, 0x01u);
    mock_chip_reset_regs(&bus.ch[1], AW86937_CHIP_ID, 0x02u);

    EldenAw86937Io io = { &bus, mock_read8, mock_write8, mock_read_burst, mock_write_burst, mock_set_reset, mock_delay_us };
    EldenAw86937 left, right;
    CHECK(elden_aw86937_probe(&left,  &io, ELDEN_AW86937_LEFT_ADDR,  0u) == 0);
    CHECK(elden_aw86937_probe(&right, &io, ELDEN_AW86937_RIGHT_ADDR, 1u) == 0);

    /* Trigger Left only -> Right untouched */
    CHECK(elden_aw86937_play_cont_pulse(&left, 0x55u, 20u) == 0);
    CHECK(bus.ch[0].play_cont_count == 1u && bus.ch[1].play_cont_count == 0u);

    /* Trigger Right only -> Left untouched */
    CHECK(elden_aw86937_play_cont_pulse(&right, 0x66u, 20u) == 0);
    CHECK(bus.ch[0].play_cont_count == 1u && bus.ch[1].play_cont_count == 1u);
    CHECK(bus.ch[0].regs[AW86937_REG_CONTCFG6] == (uint8_t)(AW86937_CONT_TRACK_DEFAULT | 0x55u));
    CHECK(bus.ch[1].regs[AW86937_REG_CONTCFG6] == (uint8_t)(AW86937_CONT_TRACK_DEFAULT | 0x66u));

    /* Phase-aligned Dual L+R arm-then-GO start & stop */
    CHECK(elden_aw86937_cont_arm(&left,  0x7fu) == 0);
    CHECK(elden_aw86937_cont_arm(&right, 0x7fu) == 0);
    CHECK(!bus.ch[0].playing && !bus.ch[1].playing);
    CHECK(elden_aw86937_go(&left) == 0);
    CHECK(elden_aw86937_go(&right) == 0);
    CHECK(bus.ch[0].playing && bus.ch[1].playing);
    CHECK(elden_aw86937_stop(&left) == 0);
    CHECK(!bus.ch[0].playing && bus.ch[1].playing);
    CHECK(elden_aw86937_stop(&right) == 0);
    CHECK(!bus.ch[0].playing && !bus.ch[1].playing);
}

/* ==================== SM8750 I2C6 + GCC 0x52008 + TLMM Hardware Layer Test ==================== */

typedef struct {
    uint32_t gcc_vote;
    uint32_t gcc_vote_s7;
    uint32_t gcc_rcg_cmd;
    uint32_t gcc_rcg_cfg;
    uint32_t se_regs[0x1000 / 4];
    uint32_t tlmm_ctl[4]; /* SDA, SCL, RST_L, RST_R */
    uint32_t tlmm_io[4];
    bool gcc_locked;
    unsigned gcc_lock_ops;
    /* Simulated GENI I2C transfer state */
    uint8_t cur_addr;
    uint8_t cur_reg;
    uint8_t tx_buf[8];
    uint32_t tx_len;
    uint32_t rx_len;
    bool hold_stop;
    MockBus *i2c_bus;
} MockSoc;

static uint32_t soc_rd32(void *ctx, enum EldenHaptWin w, uint32_t off)
{
    MockSoc *s = (MockSoc *)ctx;
    if (w == EldenHaptWinGcc) {
        if (off == ELDEN_HAPT_GCC_VOTE) return s->gcc_vote;
        if (off == ELDEN_HAPT_GCC_VOTE_S7_REG) return s->gcc_vote_s7;
        if (off == ELDEN_HAPT_GCC_RCG_CMD) return s->gcc_rcg_cmd;
        if (off == ELDEN_HAPT_GCC_RCG_CFG) return s->gcc_rcg_cfg;
        if (off == ELDEN_HAPT_GCC_HALT_MAHB) return (s->gcc_vote & (1u << 20)) ? 0x0u : 0x80000000u;
        if (off == ELDEN_HAPT_GCC_HALT_SAHB) return (s->gcc_vote & (1u << 21)) ? 0x0u : 0x80000000u;
        if (off == ELDEN_HAPT_GCC_HALT_CORE) return (s->gcc_vote & (1u << 19)) ? 0x0u : 0x80000000u;
        if (off == ELDEN_HAPT_GCC_HALT_C2X)  return (s->gcc_vote & (1u << 18)) ? 0x0u : 0x80000000u;
        if (off == ELDEN_HAPT_GCC_HALT_S6)   return (s->gcc_vote & (1u << 28)) ? 0x0u : 0x80000000u;
        return 0u;
    }
    if (w == EldenHaptWinSe) {
        if (off >= sizeof(s->se_regs)) return 0u;
        return s->se_regs[off / 4u];
    }
    unsigned p = (unsigned)w - (unsigned)EldenHaptWinPinSda;
    if (p < 4u) return (off == 0u) ? s->tlmm_ctl[p] : s->tlmm_io[p];
    return UINT32_MAX;
}

static void soc_wr32(void *ctx, enum EldenHaptWin w, uint32_t off, uint32_t val)
{
    MockSoc *s = (MockSoc *)ctx;
    if (w == EldenHaptWinGcc) {
        if (off == ELDEN_HAPT_GCC_VOTE) {
            CHECK(s->gcc_locked); /* MUST hold sm8750_gcc_vote_owner when modifying 0x52008! */
            s->gcc_vote = val;
        } else if (off == ELDEN_HAPT_GCC_RCG_CMD) {
            s->gcc_rcg_cmd = val & ~1u; /* Instant UPDATE clear */
        } else if (off == ELDEN_HAPT_GCC_RCG_CFG) {
            s->gcc_rcg_cfg = val;
        }
        return;
    }
    if (w == EldenHaptWinSe) {
        if (off >= sizeof(s->se_regs)) return;
        if (off == GENI_M_IRQ_CLEAR) {
            s->se_regs[GENI_M_IRQ_STATUS / 4u] &= ~val;
            return;
        }
        s->se_regs[off / 4u] = val;
        if (off == GENI_TX_LEN) {
            s->tx_len = val;
        } else if (off == GENI_RX_LEN) {
            s->rx_len = val;
        } else if (off == GENI_M_CMD0) {
            uint32_t op = (val >> 27) & 0x1fu;
            s->cur_addr = (uint8_t)((val >> 9) & 0x7fu);
            s->hold_stop = ((val & GENI_STOP_STRETCH) != 0u);
            if (op == GENI_OP_WRITE) {
                s->se_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_TX_WATERMARK;
                s->se_regs[GENI_TX_FIFO / 4u] = 0u;
            } else if (op == GENI_OP_READ) {
                uint32_t rx = 0;
                int rc = 0;
                for (uint32_t i = 0; i < s->rx_len; ++i) {
                    uint8_t b = 0;
                    rc = mock_read8(s->i2c_bus, s->cur_addr, s->cur_reg, &b);
                    if (rc != 0) break;
                    rx |= ((uint32_t)b << (8u * i));
                }
                if (rc == 0) {
                    s->se_regs[GENI_RX_FIFO / 4u] = rx;
                    s->se_regs[GENI_RX_FIFO_STATUS / 4u] = 1u;
                    s->se_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE;
                } else {
                    s->se_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_GP_IRQ | GENI_M_CMD_DONE;
                }
            }
        } else if (off == GENI_TX_FIFO) {
            /* Track incoming FIFO words */
            uint32_t idx = s->se_regs[GENI_TX_FIFO / 4u]; /* reuse counter via local tracking */
            (void)idx;
        }
        return;
    }
    unsigned p = (unsigned)w - (unsigned)EldenHaptWinPinSda;
    if (p < 4u) {
        if (off == 0u) s->tlmm_ctl[p] = val;
        else if (off == 4u) s->tlmm_io[p] = val;
    }
}

/* Specialized SOC FIFO tracking for multi-word TX writes (up to 8 bytes = 2 words). */
typedef struct {
    MockSoc base;
    uint32_t fifo_words[2];
    uint32_t fifo_count;
} MockSocFull;

static uint32_t soc_full_rd32(void *ctx, enum EldenHaptWin w, uint32_t off)
{
    return soc_rd32(&((MockSocFull *)ctx)->base, w, off);
}

static void soc_full_wr32(void *ctx, enum EldenHaptWin w, uint32_t off, uint32_t val)
{
    MockSocFull *sf = (MockSocFull *)ctx;
    MockSoc *s = &sf->base;
    if (w == EldenHaptWinSe && off == GENI_M_CMD0) {
        sf->fifo_count = 0;
        soc_wr32(s, w, off, val);
        return;
    }
    if (w == EldenHaptWinSe && off == GENI_TX_FIFO) {
        CHECK(sf->fifo_count < 2u);
        sf->fifo_words[sf->fifo_count++] = val;
        uint32_t need_words = (s->tx_len + 3u) / 4u;
        if (sf->fifo_count == need_words) {
            uint8_t bytes[8] = {0};
            for (uint32_t i = 0; i < s->tx_len; ++i) {
                bytes[i] = (uint8_t)((sf->fifo_words[i / 4u] >> (8u * (i % 4u))) & 0xffu);
            }
            s->cur_reg = bytes[0];
            int rc = 0;
            if (!s->hold_stop && s->tx_len >= 2u) {
                for (uint32_t i = 1u; i < s->tx_len; ++i) {
                    rc = mock_write8(s->i2c_bus, s->cur_addr, bytes[0], bytes[i]);
                    if (rc != 0) break;
                }
            }
            if (rc == 0) {
                s->se_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE;
            } else {
                s->se_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_GP_IRQ | GENI_M_CMD_DONE;
            }
        }
        return;
    }
    soc_wr32(s, w, off, val);
}

static int soc_gcc_lock(void *ctx, bool acquire)
{
    MockSocFull *sf = (MockSocFull *)ctx;
    if (acquire) {
        CHECK(!sf->base.gcc_locked);
        sf->base.gcc_locked = true;
    } else {
        CHECK(sf->base.gcc_locked);
        sf->base.gcc_locked = false;
    }
    ++sf->base.gcc_lock_ops;
    return 0;
}

static void soc_delay_us(void *ctx, unsigned us)
{
    MockSocFull *sf = (MockSocFull *)ctx;
    mock_delay_us(sf->base.i2c_bus, us);
}

typedef struct {
    EldenHaptHw *hw;
    MockSocFull *soc;
} EndToEndCtx;

static int e2e_read8(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    return elden_hapt_hw_i2c_read8(((EndToEndCtx *)ctx)->hw, addr, reg, val);
}
static int e2e_write8(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    return elden_hapt_hw_i2c_write8(((EndToEndCtx *)ctx)->hw, addr, reg, val);
}
static int e2e_read_burst(void *ctx, uint8_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
    return elden_hapt_hw_i2c_read_burst(((EndToEndCtx *)ctx)->hw, addr, reg, buf, len);
}
static int e2e_write_burst(void *ctx, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t len)
{
    return elden_hapt_hw_i2c_write_burst(((EndToEndCtx *)ctx)->hw, addr, reg, buf, len);
}
static int e2e_set_reset(void *ctx, uint8_t ch, bool assert_reset)
{
    EndToEndCtx *e = (EndToEndCtx *)ctx;
    int rc = elden_hapt_hw_set_reset(e->hw, ch, assert_reset);
    if (rc == 0) (void)mock_set_reset(e->soc->base.i2c_bus, ch, assert_reset);
    return rc;
}
static void e2e_delay_us(void *ctx, unsigned us)
{
    soc_delay_us(((EndToEndCtx *)ctx)->soc, us);
}

static void test_i2c6_hw_and_gcc_vote_sharing(void)
{
    MockBus bus;
    memset(&bus, 0, sizeof(bus));
    bus.ch[0].present = true;
    bus.ch[1].present = true;
    mock_chip_reset_regs(&bus.ch[0], AW86937_CHIP_ID, 0x01u);
    mock_chip_reset_regs(&bus.ch[1], AW86937_CHIP_ID, 0x02u);

    MockSocFull soc;
    memset(&soc, 0, sizeof(soc));
    soc.base.i2c_bus = &bus;
    /* Simulate PCIe0 (0x7f) AND Touch SPI4 (BIT(26) + Wrap1 common BIT(18..21)) already active! */
    const uint32_t pre_votes = 0x7fu | (1u << 26) | ELDEN_HAPT_GCC_WRAP1_COMMON;
    soc.base.gcc_vote = pre_votes;
    soc.base.gcc_rcg_cfg = 0x0604u; /* Dirty non-XO RCG to verify switch to 19.2 MHz XO bypass */
    soc.base.se_regs[GENI_FW_REVISION / 4u] = (GENI_PROTO_I2C << 8) | 0x02u;

    EldenHaptHw hw;
    EldenHaptHwIo hw_io = { &soc, soc_full_rd32, soc_full_wr32, soc_delay_us, soc_gcc_lock };
    CHECK(elden_hapt_hw_i2c_init(&hw, &hw_io) == 0);
    CHECK(hw.se_ready && hw.clocks_on);
    /* Only BIT(28) was added; PCIe0 + Touch + Wrap1 common preserved untouched */
    CHECK(hw.added_votes == ELDEN_HAPT_GCC_SE6_VOTE);
    CHECK(soc.base.gcc_vote == (pre_votes | ELDEN_HAPT_GCC_SE6_VOTE));
    CHECK((soc.base.gcc_rcg_cfg & 0x371fu) == 0u);
    /* Verify GPIO 56/57 configured to func 1 (qup1_se6), pull-up, 2 mA */
    CHECK(((soc.base.tlmm_ctl[0] >> ELDEN_HAPT_TLMM_FUNC_SHIFT) & 15u) == 1u);
    CHECK(((soc.base.tlmm_ctl[1] >> ELDEN_HAPT_TLMM_FUNC_SHIFT) & 15u) == 1u);
    CHECK((soc.base.tlmm_ctl[0] & 3u) == ELDEN_HAPT_TLMM_PULL_UP);
    CHECK((soc.base.tlmm_ctl[1] & 3u) == ELDEN_HAPT_TLMM_PULL_UP);
    /* Verify poll mode kept GENI_SE_IRQ_EN == 0 */
    CHECK(soc.base.se_regs[GENI_SE_IRQ_EN / 4u] == 0u);

    /* Full end-to-end AW86937 probe + 107 B chunked SRAM upload/readback + RAM & CONT playback over GENI I2C6! */
    EndToEndCtx e2e = { &hw, &soc };
    EldenAw86937Io aw_io = { &e2e, e2e_read8, e2e_write8, e2e_read_burst, e2e_write_burst, e2e_set_reset, e2e_delay_us };
    EldenAw86937 left, right;
    CHECK(elden_aw86937_probe(&left,  &aw_io, ELDEN_AW86937_LEFT_ADDR,  0u) == 0);
    CHECK(elden_aw86937_probe(&right, &aw_io, ELDEN_AW86937_RIGHT_ADDR, 1u) == 0);
    CHECK(elden_aw86937_load_ram_waveform(&left)  == 0);
    CHECK(elden_aw86937_load_ram_waveform(&right) == 0);
    CHECK(elden_aw86937_play_ram_click(&left,  0x60u, 2u) == 0);
    CHECK(elden_aw86937_play_cont_pulse(&right, 0x60u, 25u) == 0);
    CHECK(hw.failures == 0u && hw.transfers > 60u);

    /* Release must clear ONLY BIT(28) and preserve PCIe0 (0x7f), Touch (BIT 26), and Wrap1 common (18..21)! */
    CHECK(elden_hapt_hw_i2c_release(&hw) == 0);
    CHECK(soc.base.gcc_vote == pre_votes);
    CHECK(!soc.base.gcc_locked);

    /* Case 2: Haptics starts BEFORE Touch (adds Wrap1 common + BIT 28), then Touch comes up (BIT 26),
     * then Haptics releases -> MUST NOT clear Wrap1 common bits! */
    soc.base.gcc_vote = 0x7fu; /* Only PCIe0 active initially */
    CHECK(elden_hapt_hw_i2c_init(&hw, &hw_io) == 0);
    CHECK(hw.added_votes == (ELDEN_HAPT_GCC_WRAP1_COMMON | ELDEN_HAPT_GCC_SE6_VOTE));
    /* Verify cold SE6 400 kHz GENI timing registers were programmed */
    CHECK(soc.base.se_regs[GENI_CLK_CFG / 4u] == ELDEN_HAPT_GENI_I2C_CLK_CFG);
    CHECK(soc.base.se_regs[GENI_SCL_COUNTERS / 4u] == ELDEN_HAPT_GENI_I2C_SCL_400K);
    /* Verify NACK / bus error recovery: absent address 0x5C returns -5 and bus stays usable! */
    uint8_t dummy = 0;
    CHECK(elden_hapt_hw_i2c_read8(&hw, 0x5cu, AW86937_REG_CHIPIDH, &dummy) == -5);
    CHECK(hw.se_ready && hw.failures == 1u);
    CHECK(elden_hapt_hw_i2c_read8(&hw, ELDEN_AW86937_LEFT_ADDR, AW86937_REG_CHIPIDH, &dummy) == 0);
    CHECK(dummy == 0x93u);
    /* Touch SPI4 comes up while Haptics is active */
    soc.base.gcc_vote |= (1u << 26);
    CHECK(elden_hapt_hw_i2c_release(&hw) == 0);
    CHECK(soc.base.gcc_vote == (0x7fu | (1u << 26) | ELDEN_HAPT_GCC_WRAP1_COMMON));
}

static void test_ram_byte_fallback_and_boost_guard(void)
{
    MockBus bus;
    memset(&bus, 0, sizeof(bus));
    bus.ch[0].present = true;
    mock_chip_reset_regs(&bus.ch[0], AW86937_CHIP_ID, 0x01u);

    /* NULL read_burst/write_burst exercises byte-by-byte SRAM fallback path */
    EldenAw86937Io io = { &bus, mock_read8, mock_write8, NULL, NULL, mock_set_reset, mock_delay_us };
    EldenAw86937 dev;
    CHECK(elden_aw86937_probe(&dev, &io, ELDEN_AW86937_LEFT_ADDR, 0u) == 0);
    CHECK(elden_aw86937_load_ram_waveform(&dev) == 0);
    CHECK(elden_aw86937_play_ram_click(&dev, 0x40u, 1u) == 0);
    CHECK(bus.ch[0].play_ram_count == 1u);

    /* Hard reset parks chip in reset and marks probed/ram_loaded false */
    elden_aw86937_hard_reset(&dev);
    CHECK(bus.ch[0].in_reset && !dev.probed && !dev.ram_loaded);
    CHECK(elden_aw86937_play_cont_pulse(&dev, 0x40u, 20u) == -19);
}

int main(void)
{
    test_probe_valid_invalid_nack();
    test_cont_pulse_and_2step_stop();
    test_ram_waveform_load_verify_and_play();
    test_sysint_fault_abort();
    test_dual_lr_independent_channels();
    test_i2c6_hw_and_gcc_vote_sharing();
    test_ram_byte_fallback_and_boost_guard();
    printf("PASS: all 7 AW86937 + SM8750 I2C6 host test suites passed!\n");
    return 0;
}

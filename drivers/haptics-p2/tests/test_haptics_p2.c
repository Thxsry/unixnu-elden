/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Comprehensive host ASan/UBSan test suite for TB322FC Dual AW86937 Phase 2 pattern engine,
 * command parser, stereo balance, thermal/duty-cycle limiter, and dual-motor sequence playback. */
#include "EldenAw86937.h"
#include "EldenHapticsPatterns.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* ==================== Mock Dual AW86937 Hardware Bus ==================== */

typedef struct {
    uint8_t  regs[256];
    uint8_t  sram[0x2000];
    uint16_t ram_ptr;
    bool     present;
    bool     in_reset;
    unsigned stop_2step_count;
    unsigned play_cont_count;
    unsigned play_ram_count;
    uint8_t  last_cont_gain;
    uint8_t  last_cont_drv2;
    uint8_t  last_cont_drv1_time;
    bool     last_cont_track_en;
    uint8_t  last_ram_gain;
    uint8_t  last_ram_loops;
    bool     saw_illegal_playcfg4_stop_bit;
    bool     saw_boost_over_max;
    uint8_t  inject_fault_on_go;
    unsigned active_ticks;
    bool     playing;
    uint8_t  play_mode;
} MockChip;

typedef struct {
    MockChip          ch[2]; /* 0 = Left 0x5A, 1 = Right 0x5B */
    uint64_t          total_us;
    uint64_t          slept_ms;
    unsigned          sleep_calls;
    unsigned          cancel_after_sleeps;
    volatile uint32_t cancel_flag;
    bool              saw_right_armed_on_left_go;
} MockBus;

static void mock_chip_reset(MockChip *c, uint16_t id, uint8_t rev)
{
    memset(c->regs, 0, sizeof(c->regs));
    c->regs[AW86937_REG_CHIPIDH] = (uint8_t)(id >> 8);
    c->regs[AW86937_REG_CHIPIDL] = (uint8_t)(id & 0xffu);
    c->regs[AW86937_REG_REVID] = rev;
    c->regs[AW86937_REG_PLAYCFG1] = 0x51u; /* Intentionally 9 V dirty reset value */
    c->regs[AW86937_REG_GLBRD5] = AW86937_GLBRD5_STANDBY;
    c->ram_ptr = 0u;
    c->playing = false;
    c->active_ticks = 0u;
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
    if (reg == AW86937_REG_RAMDATA) {
        if (!(c->regs[AW86937_REG_SYSCTRL3] & AW86937_SYSCTRL3_EN_RAMINIT_MASK)) return -5;
        *val = (c->ram_ptr < sizeof(c->sram)) ? c->sram[c->ram_ptr] : 0xffu;
        c->ram_ptr = (uint16_t)(c->ram_ptr + 1u);
        return 0;
    }
    *val = c->regs[reg];
    if (reg == AW86937_REG_SYSINT) c->regs[AW86937_REG_SYSINT] = 0u;
    return 0;
}

static int mock_write8(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    MockBus *b = (MockBus *)ctx;
    MockChip *c = find_chip(b, addr);
    if (!c || !c->present || c->in_reset) return -5;
    if (reg == AW86937_REG_RSTCFG && val == AW86937_RSTCFG_SOFTRST) {
        uint16_t id = (uint16_t)(((uint16_t)c->regs[AW86937_REG_CHIPIDH] << 8) | c->regs[AW86937_REG_CHIPIDL]);
        uint8_t rev = c->regs[AW86937_REG_REVID];
        mock_chip_reset(c, id, rev);
        return 0;
    }
    if (reg == AW86937_REG_PLAYCFG1 && (val & AW86937_PLAYCFG1_BST_VOUT_MASK) > AW86937_PLAYCFG1_BST_MAX) {
        c->saw_boost_over_max = true;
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
        if (val & 0x02u) c->saw_illegal_playcfg4_stop_bit = true;
        if (val & AW86937_PLAYCFG4_GO) {
            uint8_t mode = c->regs[AW86937_REG_PLAYCFG3] & AW86937_PLAYCFG3_PLAY_MODE_MASK;
            if (mode == AW86937_PLAYCFG3_MODE_STOP) {
                ++c->stop_2step_count;
                c->playing = false;
                c->regs[AW86937_REG_GLBRD5] = AW86937_GLBRD5_STANDBY;
            } else if (mode == AW86937_PLAYCFG3_MODE_CONT) {
                ++c->play_cont_count;
                c->playing = true;
                c->play_mode = mode;
                c->last_cont_track_en = ((c->regs[AW86937_REG_CONTCFG6] & AW86937_CONTCFG6_TRACK_EN_MASK) != 0u);
                c->last_cont_gain = (uint8_t)(c->regs[AW86937_REG_CONTCFG6] & AW86937_CONTCFG6_DRV1_LVL_MASK);
                c->last_cont_drv2 = c->regs[AW86937_REG_CONTCFG7];
                c->last_cont_drv1_time = c->regs[AW86937_REG_CONTCFG8];
                if (addr == ELDEN_AW86937_LEFT_ADDR &&
                    (b->ch[1].regs[AW86937_REG_PLAYCFG3] & AW86937_PLAYCFG3_PLAY_MODE_MASK) == AW86937_PLAYCFG3_MODE_CONT) {
                    b->saw_right_armed_on_left_go = true;
                }
                c->regs[AW86937_REG_GLBRD5] = 0x06u;
                if (c->inject_fault_on_go) {
                    c->regs[AW86937_REG_SYSINT] |= c->inject_fault_on_go;
                    c->inject_fault_on_go = 0u;
                }
            } else if (mode == AW86937_PLAYCFG3_MODE_RAM) {
                ++c->play_ram_count;
                c->playing = true;
                c->play_mode = mode;
                c->last_ram_gain = c->regs[AW86937_REG_PLAYCFG2];
                c->last_ram_loops = (uint8_t)((c->regs[AW86937_REG_WAVCFG9] >> 4) & 0x0fu);
                if (addr == ELDEN_AW86937_LEFT_ADDR &&
                    (b->ch[1].regs[AW86937_REG_PLAYCFG3] & AW86937_PLAYCFG3_PLAY_MODE_MASK) == AW86937_PLAYCFG3_MODE_RAM &&
                    (b->ch[1].regs[AW86937_REG_PLAYCFG3] & AW86937_PLAYCFG3_AUTO_BST_MASK) != 0u) {
                    b->saw_right_armed_on_left_go = true;
                }
                c->active_ticks = (unsigned)c->last_ram_loops + 1u;
                c->regs[AW86937_REG_GLBRD5] = 0x07u;
                if (c->inject_fault_on_go) {
                    c->regs[AW86937_REG_SYSINT] |= c->inject_fault_on_go;
                    c->inject_fault_on_go = 0u;
                }
            }
        }
    }
    c->regs[reg] = val;
    return 0;
}

static int mock_set_reset(void *ctx, uint8_t ch, bool assert_reset)
{
    MockBus *b = (MockBus *)ctx;
    if (ch > 1u) return -22;
    b->ch[ch].in_reset = assert_reset;
    return 0;
}

static void mock_delay_us(void *ctx, unsigned us)
{
    MockBus *b = (MockBus *)ctx;
    b->total_us += us;
}

static void mock_sleep_ms(void *ctx, unsigned ms)
{
    MockBus *b = (MockBus *)ctx;
    b->slept_ms += ms;
    ++b->sleep_calls;
    if (b->cancel_after_sleeps > 0u && b->sleep_calls >= b->cancel_after_sleeps) {
        __atomic_store_n(&b->cancel_flag, 1u, __ATOMIC_RELEASE);
    }
    for (unsigned i = 0u; i < 2u; ++i) {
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

static void init_mock_pair(MockBus *bus, EldenAw86937 *left, EldenAw86937 *right, bool load_ram)
{
    memset(bus, 0, sizeof(*bus));
    bus->ch[0].present = true;
    bus->ch[1].present = true;
    mock_chip_reset(&bus->ch[0], AW86937_CHIP_ID, 0x02u);
    mock_chip_reset(&bus->ch[1], AW86937_CHIP_ID, 0x02u);

    EldenAw86937Io io = { bus, mock_read8, mock_write8, NULL, NULL, mock_set_reset, mock_delay_us };
    CHECK(elden_aw86937_probe(left,  &io, ELDEN_AW86937_LEFT_ADDR,  0u) == 0);
    CHECK(elden_aw86937_probe(right, &io, ELDEN_AW86937_RIGHT_ADDR, 1u) == 0);
    if (load_ram) {
        CHECK(elden_aw86937_load_ram_waveform(left)  == 0);
        CHECK(elden_aw86937_load_ram_waveform(right) == 0);
    }
}

/* ==================== Unit Tests ==================== */

static void test_semantic_patterns_and_bounds(void)
{
    for (uint8_t p = 1u; p < ELDEN_HAPTIC_CUSTOM; ++p) {
        EldenHapticsRequest req;
        memset(&req, 0, sizeof(req));
        req.cmd_kind = ELDEN_HAPTIC_CMD_PLAY;
        req.pattern = p;

        EldenHapticsSequence seq;
        CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
        CHECK(seq.pattern == p);
        CHECK(seq.step_count >= 1u && seq.step_count <= ELDEN_HAPTICS_MAX_STEPS);
        CHECK(seq.total_active_ms >= ELDEN_HAPTICS_MIN_STEP_MS && seq.total_active_ms <= ELDEN_HAPTICS_MAX_ACTIVE_MS);
        CHECK(seq.total_wall_ms >= seq.total_active_ms && seq.total_wall_ms <= ELDEN_HAPTICS_MAX_TOTAL_MS);
        CHECK(seq.steps[seq.step_count - 1u].gap_after_ms == 0u);
        CHECK(strcmp(elden_haptics_pattern_name(p), "none") != 0);

        unsigned sum_active = 0u, sum_wall = 0u;
        for (uint8_t i = 0u; i < seq.step_count; ++i) {
            const EldenHapticsStep *s = &seq.steps[i];
            CHECK(s->gain_l > 0u || s->gain_r > 0u);
            CHECK(s->gain_l <= AW86937_CONT_DRV1_LVL_MAX);
            CHECK(s->gain_r <= AW86937_CONT_DRV1_LVL_MAX);
            CHECK(s->duration_ms >= ELDEN_HAPTICS_MIN_STEP_MS && s->duration_ms <= ELDEN_HAPTICS_MAX_STEP_MS);
            CHECK(s->ram_loops <= ELDEN_HAPTICS_MAX_RAM_LOOPS);
            CHECK(s->gap_after_ms <= ELDEN_HAPTICS_MAX_GAP_MS);
            sum_active += s->duration_ms;
            sum_wall += s->duration_ms + s->gap_after_ms;
        }
        CHECK(sum_active == seq.total_active_ms);
        CHECK(sum_wall == seq.total_wall_ms);
    }

    /* Verify multi-step notification cadences & stereo sweep structure. */
    EldenHapticsRequest req;
    EldenHapticsSequence seq;
    memset(&req, 0, sizeof(req));
    req.pattern = ELDEN_HAPTIC_NOTIFY_SUCCESS;
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0 && seq.step_count == 2u);
    CHECK(seq.steps[1].gain_l > seq.steps[0].gain_l); /* Rising success accent */

    req.pattern = ELDEN_HAPTIC_NOTIFY_WARNING;
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0 && seq.step_count == 2u);

    req.pattern = ELDEN_HAPTIC_NOTIFY_ERROR;
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0 && seq.step_count == 3u);

    req.pattern = ELDEN_HAPTIC_STEREO_SWEEP;
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0 && seq.step_count == 2u);
    CHECK(seq.steps[0].gain_l > 0u && seq.steps[0].gain_r == 0u);
    CHECK(seq.steps[1].gain_l == 0u && seq.steps[1].gain_r > 0u);

    /* Reject invalid patterns/args. */
    memset(&req, 0, sizeof(req));
    req.pattern = ELDEN_HAPTIC_NONE;
    CHECK(elden_haptics_build_sequence(&req, &seq) == -22);
    req.pattern = ELDEN_HAPTIC_PATTERN_COUNT;
    CHECK(elden_haptics_build_sequence(&req, &seq) == -22);
    req.pattern = ELDEN_HAPTIC_IMPACT_LIGHT;
    req.channel_mask = 4u;
    CHECK(elden_haptics_build_sequence(&req, &seq) == -22);
    CHECK(strcmp(elden_haptics_pattern_name(99u), "none") == 0);
}

static void test_system_sound_mapping(void)
{
    CHECK(elden_haptics_from_system_sound(1104u) == ELDEN_HAPTIC_SELECTION);
    CHECK(elden_haptics_from_system_sound(1157u) == ELDEN_HAPTIC_SELECTION);
    CHECK(elden_haptics_from_system_sound(1519u) == ELDEN_HAPTIC_IMPACT_LIGHT);
    CHECK(elden_haptics_from_system_sound(1520u) == ELDEN_HAPTIC_IMPACT_MEDIUM);
    CHECK(elden_haptics_from_system_sound(1521u) == ELDEN_HAPTIC_NOTIFY_ERROR);
    CHECK(elden_haptics_from_system_sound(1407u) == ELDEN_HAPTIC_NOTIFY_SUCCESS);
    CHECK(elden_haptics_from_system_sound(1522u) == ELDEN_HAPTIC_NOTIFY_SUCCESS);
    CHECK(elden_haptics_from_system_sound(4095u) == ELDEN_HAPTIC_IMPACT_HEAVY);
    CHECK(elden_haptics_from_system_sound(0u)    == ELDEN_HAPTIC_NONE);
    CHECK(elden_haptics_from_system_sound(9999u) == ELDEN_HAPTIC_NONE);
}

static void test_stereo_balance_intensity_and_custom(void)
{
    EldenHapticsRequest req;
    EldenHapticsSequence seq;

    /* Full Left pan (-100) must silence Right completely. */
    memset(&req, 0, sizeof(req));
    req.pattern = ELDEN_HAPTIC_IMPACT_MEDIUM;
    req.balance = -100;
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(seq.steps[0].gain_l == 0x70u && seq.steps[0].gain_r == 0u);

    /* Full Right pan (+100) must silence Left completely. */
    req.balance = 100;
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(seq.steps[0].gain_l == 0u && seq.steps[0].gain_r == 0x70u);

    /* Partial pan (-50) attenuates Right to ~50% while Left stays 100%. */
    req.balance = -50;
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(seq.steps[0].gain_l == 0x70u && seq.steps[0].gain_r == 0x38u);

    /* 50% intensity + +50 pan -> Right = 50% of 0x70 (0x38), Left = 25% of 0x70 (0x1c). */
    req.intensity = 50u;
    req.balance = 50;
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(seq.steps[0].gain_r == 0x38u && seq.steps[0].gain_l == 0x1cu);

    /* Explicit channel mask LEFT overrides balance to mute Right. */
    req.intensity = 100u;
    req.balance = 0;
    req.channel_mask = ELDEN_HAPTICS_CH_LEFT;
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(seq.steps[0].gain_l == 0x70u && seq.steps[0].gain_r == 0u);

    /* Contradictory mask + hard pan (LEFT only + full RIGHT pan) rejects cleanly with -22. */
    req.balance = 100;
    req.channel_mask = ELDEN_HAPTICS_CH_LEFT;
    CHECK(elden_haptics_build_sequence(&req, &seq) == -22);

    /* Custom pulse clamps over-range gain (0xff -> 0x7f) and duration (200 ms -> 45 ms). */
    memset(&req, 0, sizeof(req));
    req.pattern = ELDEN_HAPTIC_CUSTOM;
    req.custom_gain = 0xffu;
    req.custom_ms = 200u;
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(seq.step_count == 1u);
    CHECK(seq.steps[0].gain_l == AW86937_CONT_DRV1_LVL_MAX);
    CHECK(seq.steps[0].gain_r == AW86937_CONT_DRV1_LVL_MAX);
    CHECK(seq.steps[0].duration_ms == ELDEN_HAPTICS_MAX_STEP_MS);
    CHECK(seq.steps[0].ram_loops <= ELDEN_HAPTICS_MAX_RAM_LOOPS);
}

static void test_command_parser(void)
{
    EldenHapticsRequest r;

    /* Valid named, case-insensitive, whitespace-trimmed commands. */
    CHECK(elden_haptics_parse_cmd("selection\n", 10, &r) == 0 && r.pattern == ELDEN_HAPTIC_SELECTION);
    CHECK(elden_haptics_parse_cmd("  HEAVY:80:-50:3 \0", 18, &r) == 0);
    CHECK(r.cmd_kind == ELDEN_HAPTIC_CMD_PLAY && r.pattern == ELDEN_HAPTIC_IMPACT_HEAVY);
    CHECK(r.intensity == 80u && r.balance == -50 && r.channel_mask == 3u);

    /* Numeric pattern ID + optional params. */
    CHECK(elden_haptics_parse_cmd("7:90:25", 7, &r) == 0);
    CHECK(r.pattern == ELDEN_HAPTIC_NOTIFY_SUCCESS && r.intensity == 90u && r.balance == 25);

    /* Apple AudioServicesSystemSoundID syntax. */
    CHECK(elden_haptics_parse_cmd("sys:1520:75:-100", 16, &r) == 0);
    CHECK(r.pattern == ELDEN_HAPTIC_IMPACT_MEDIUM && r.intensity == 75u && r.balance == -100);
    CHECK(elden_haptics_parse_cmd("sys:1521", 8, &r) == 0 && r.pattern == ELDEN_HAPTIC_NOTIFY_ERROR);

    /* Custom bounded pulse (hex & dec). */
    CHECK(elden_haptics_parse_cmd("custom:0x60:20:50:3", 19, &r) == 0);
    CHECK(r.pattern == ELDEN_HAPTIC_CUSTOM && r.custom_gain == 0x60u && r.custom_ms == 20u &&
          r.balance == 50 && r.channel_mask == 3u);

    /* Control commands. */
    CHECK(elden_haptics_parse_cmd("stop", 4, &r) == 0 && r.cmd_kind == ELDEN_HAPTIC_CMD_STOP);
    CHECK(elden_haptics_parse_cmd("play:1", 6, &r) == 0 && r.cmd_kind == ELDEN_HAPTIC_CMD_SET_PLAY && r.play_mode == 1u);
    CHECK(elden_haptics_parse_cmd("play:2", 6, &r) == 0 && r.cmd_kind == ELDEN_HAPTIC_CMD_SET_PLAY && r.play_mode == 2u);

    /* Invalid / malformed / out-of-bounds commands MUST all return -22. */
    const char *bad[] = {
        "", "   ", "unknown", "0", "13", "99", "stop:1", "play:3", "play:-1", "play:",
        "sys:9999", "sys:0", "sys:-5", "heavy:101", "heavy:-1", "heavy:50:-101", "heavy:50:101",
        "heavy:50:0:4", "heavy:50:0:3:extra", "custom:0", "custom:128", "custom:0x80",
        "custom:50:4", "custom:50:46", "custom:50:20:101", "custom:50:20:0:4",
        "selection:abc", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        CHECK(elden_haptics_parse_cmd(bad[i], strlen(bad[i]), &r) == -22);
    }
}

static void test_thermal_duty_budget(void)
{
    EldenHapticsBudget b;
    memset(&b, 0, sizeof(b));

    /* First pulse accepted. */
    CHECK(elden_haptics_budget_charge(&b, 1000ull, 60u) == 0);
    CHECK(b.accepted == 1u && b.window_active_ms == 60u);

    /* Cooldown < 15 ms rejected with -11 (-EAGAIN). */
    CHECK(elden_haptics_budget_charge(&b, 1010ull, 20u) == -11);
    CHECK(b.throttled == 1u && b.window_active_ms == 60u);

    /* Charge up to 240 ms across valid cooldown gaps. */
    CHECK(elden_haptics_budget_charge(&b, 1100ull, 60u) == 0);
    CHECK(elden_haptics_budget_charge(&b, 1200ull, 60u) == 0);
    CHECK(elden_haptics_budget_charge(&b, 1300ull, 60u) == 0);
    CHECK(b.window_active_ms == 240u && b.accepted == 4u);

    /* Exceeding 250 ms within 1000 ms window rejected with -11. */
    CHECK(elden_haptics_budget_charge(&b, 1400ull, 20u) == -11);
    CHECK(b.throttled == 2u);
    /* Remaining 10 ms still fits cleanly. */
    CHECK(elden_haptics_budget_charge(&b, 1500ull, 10u) == 0);
    CHECK(b.window_active_ms == 250u);

    /* After 1000 ms window rolls over, budget resets cleanly. */
    CHECK(elden_haptics_budget_charge(&b, 2005ull, 60u) == 0);
    CHECK(b.window_active_ms == 60u && b.accepted == 6u);

    /* Invalid active_ms rejected. */
    CHECK(elden_haptics_budget_charge(&b, 3000ull, 0u) == -22);
    CHECK(elden_haptics_budget_charge(&b, 3000ull, 91u) == -22);
}

static void test_dual_sequence_playback_and_safety(void)
{
    MockBus bus;
    EldenAw86937 left, right;
    init_mock_pair(&bus, &left, &right, true);

    /* 1. Play 3-step Notification Error in AUTO/RAM mode on both motors (verify phase-aligned arm-then-GO). */
    EldenHapticsRequest req;
    EldenHapticsSequence seq;
    bus.saw_right_armed_on_left_go = false;
    CHECK(elden_haptics_parse_cmd("error", 5, &req) == 0);
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(elden_haptics_play_sequence(&left, &right, &seq, ELDEN_HAPTICS_PLAY_AUTO_CONT,
                                      mock_sleep_ms, &bus, NULL) == 0);
    CHECK(bus.saw_right_armed_on_left_go);
    CHECK(bus.ch[0].play_ram_count == 3u && bus.ch[1].play_ram_count == 3u);
    CHECK(bus.ch[0].play_cont_count == 0u && bus.ch[1].play_cont_count == 0u);
    CHECK(!bus.ch[0].playing && !bus.ch[1].playing);
    CHECK(!bus.ch[0].saw_boost_over_max && !bus.ch[1].saw_boost_over_max);
    CHECK(!bus.ch[0].saw_illegal_playcfg4_stop_bit && !bus.ch[1].saw_illegal_playcfg4_stop_bit);
    CHECK((bus.ch[0].regs[AW86937_REG_PLAYCFG1] & 0x7fu) == AW86937_PLAYCFG1_BST_MAX);
    CHECK((bus.ch[1].regs[AW86937_REG_PLAYCFG1] & 0x7fu) == AW86937_PLAYCFG1_BST_MAX);
    CHECK(bus.ch[0].stop_2step_count >= 6u && bus.ch[1].stop_2step_count >= 6u);

    /* 2. Force CONT mode with asymmetric stereo balance (-50 -> L=0x70, R=0x38), TRACK_EN, DRV2, DRV1_TIME. */
    bus.saw_right_armed_on_left_go = false;
    CHECK(elden_haptics_parse_cmd("medium:100:-50", 14, &req) == 0);
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(elden_haptics_play_sequence(&left, &right, &seq, ELDEN_HAPTICS_PLAY_FORCE_CONT,
                                      mock_sleep_ms, &bus, NULL) == 0);
    CHECK(bus.saw_right_armed_on_left_go);
    CHECK(bus.ch[0].play_cont_count == 1u && bus.ch[1].play_cont_count == 1u);
    CHECK(bus.ch[0].last_cont_gain == 0x70u && bus.ch[1].last_cont_gain == 0x38u);
    CHECK(bus.ch[0].last_cont_track_en && bus.ch[1].last_cont_track_en);
    CHECK(bus.ch[0].last_cont_drv2 == (0x70u >> AW86937_CONT_DRV2_SHIFT));
    CHECK(bus.ch[1].last_cont_drv2 == (0x38u >> AW86937_CONT_DRV2_SHIFT));
    CHECK(bus.ch[0].last_cont_drv1_time == AW86937_CONT_DRV1_TIME_DEFAULT);
    CHECK(bus.ch[1].last_cont_drv1_time == AW86937_CONT_DRV1_TIME_DEFAULT);
    CHECK(!bus.ch[0].playing && !bus.ch[1].playing);

    /* 3. Stereo sweep fires Left once then Right once (independently!). */
    unsigned l0 = bus.ch[0].play_ram_count, r0 = bus.ch[1].play_ram_count;
    CHECK(elden_haptics_parse_cmd("sweep", 5, &req) == 0);
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(elden_haptics_play_sequence(&left, &right, &seq, ELDEN_HAPTICS_PLAY_PREFER_RAM,
                                      mock_sleep_ms, &bus, NULL) == 0);
    CHECK(bus.ch[0].play_ram_count == l0 + 1u && bus.ch[1].play_ram_count == r0 + 1u);
    CHECK(!bus.ch[0].playing && !bus.ch[1].playing);

    /* 4. Single-motor fallback: Right NULL, playing "left" succeeds; playing "right" returns -19. */
    CHECK(elden_haptics_parse_cmd("left", 4, &req) == 0);
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(elden_haptics_play_sequence(&left, NULL, &seq, ELDEN_HAPTICS_PLAY_PREFER_RAM,
                                      mock_sleep_ms, &bus, NULL) == 0);
    CHECK(elden_haptics_parse_cmd("right", 5, &req) == 0);
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(elden_haptics_play_sequence(&left, NULL, &seq, ELDEN_HAPTICS_PLAY_PREFER_RAM,
                                      mock_sleep_ms, &bus, NULL) == -19);

    /* 5. Mid-sequence cancellation stops both motors cleanly and returns -4 (-EINTR). */
    bus.sleep_calls = 0u;
    bus.cancel_after_sleeps = 2u;
    bus.cancel_flag = 0u;
    CHECK(elden_haptics_parse_cmd("error", 5, &req) == 0);
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(elden_haptics_play_sequence(&left, &right, &seq, ELDEN_HAPTICS_PLAY_FORCE_CONT,
                                      mock_sleep_ms, &bus, &bus.cancel_flag) == -4);
    CHECK(!bus.ch[0].playing && !bus.ch[1].playing);
    CHECK((bus.ch[0].regs[AW86937_REG_GLBRD5] & AW86937_GLBRD5_STATE_MASK) == AW86937_GLBRD5_STANDBY);
    CHECK((bus.ch[1].regs[AW86937_REG_GLBRD5] & AW86937_GLBRD5_STATE_MASK) == AW86937_GLBRD5_STANDBY);

    /* 6. Mid-step SYSINT fault (OCDI on Right) aborts immediately and stops BOTH L and R! */
    bus.cancel_after_sleeps = 0u;
    bus.cancel_flag = 0u;
    bus.ch[1].inject_fault_on_go = AW86937_SYSINT_OCDI;
    unsigned l_before = bus.ch[0].play_cont_count;
    CHECK(elden_haptics_parse_cmd("error", 5, &req) == 0);
    CHECK(elden_haptics_build_sequence(&req, &seq) == 0);
    CHECK(elden_haptics_play_sequence(&left, &right, &seq, ELDEN_HAPTICS_PLAY_FORCE_CONT,
                                      mock_sleep_ms, &bus, NULL) == -5);
    CHECK(right.faulted && !left.faulted);
    CHECK(bus.ch[0].play_cont_count == l_before + 1u); /* Remaining 2 steps aborted! */
    CHECK(!bus.ch[0].playing && !bus.ch[1].playing);
    CHECK(!bus.ch[0].saw_boost_over_max && !bus.ch[1].saw_boost_over_max);
    CHECK(!bus.ch[0].saw_illegal_playcfg4_stop_bit && !bus.ch[1].saw_illegal_playcfg4_stop_bit);
}

int main(void)
{
    test_semantic_patterns_and_bounds();
    test_system_sound_mapping();
    test_stereo_balance_intensity_and_custom();
    test_command_parser();
    test_thermal_duty_budget();
    test_dual_sequence_playback_and_safety();
    printf("PASS: all 6 Dual AW86937 Phase 2 host ASan/UBSan test suites passed!\n");
    return 0;
}

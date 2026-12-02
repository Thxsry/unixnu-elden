/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for EldenButtonsCore (TB322FC SPMI observer + debounce + HID edges). */
#include "EldenButtonsCore.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct MockSpmi {
    uint32_t version;
    uint32_t apids;
    uint32_t apid_table[ELDEN_BTN_SPMI_APIDS];
    uint32_t owner_table[ELDEN_BTN_SPMI_APIDS];
    uint8_t pon_regs[256];
    uint8_t gpio_regs[256];
    uint16_t pon_apid;
    uint16_t gpio_apid;
    uint32_t obsrv_status_pon;
    uint32_t obsrv_status_gpio;
    uint32_t last_obsrv_data[ELDEN_BTN_SPMI_APIDS];
    uint32_t last_obsrv_status[ELDEN_BTN_SPMI_APIDS];
    int gate_held;
    int gate_fail;
    int gate_poisoned;
    int gate_acquires;
    int gate_releases;
    int illegal_writes;
    int timeout_next;
};

static uint32_t mock_rd32(void *ctx, enum EldenBtnSpmiSpace sp, uint32_t off)
{
    struct MockSpmi *m = (struct MockSpmi *)ctx;
    if (sp == EldenBtnSpaceCore) {
        if (off == 0) return m->version;
        if (off == 4) return m->apids;
        if (off >= 0x2000u && off < 0x2000u + 4u * ELDEN_BTN_SPMI_APIDS) {
            return m->apid_table[(off - 0x2000u) / 4u];
        }
        return 0;
    }
    if (sp == EldenBtnSpaceCnfg) {
        uint32_t idx = off / 4u;
        return idx < ELDEN_BTN_SPMI_APIDS ? m->owner_table[idx] : 0;
    }
    if (sp == EldenBtnSpaceObsrv) {
        uint32_t apid = off / ELDEN_BTN_SPMI_OBSRV_STRIDE;
        uint32_t reg = off % ELDEN_BTN_SPMI_OBSRV_STRIDE;
        if (apid >= ELDEN_BTN_SPMI_APIDS) return 0;
        if (reg == 0x08u) {
            if (m->timeout_next) return 0u; /* never sets bit 0 DONE */
            return m->last_obsrv_status[apid];
        }
        if (reg == 0x18u) return m->last_obsrv_data[apid];
    }
    return 0;
}

static void mock_wr32(void *ctx, enum EldenBtnSpmiSpace sp, uint32_t off, uint32_t val)
{
    struct MockSpmi *m = (struct MockSpmi *)ctx;
    if (sp != EldenBtnSpaceObsrv) {
        ++m->illegal_writes;
        return;
    }
    uint32_t apid = off / ELDEN_BTN_SPMI_OBSRV_STRIDE;
    uint32_t ch_off = off % ELDEN_BTN_SPMI_OBSRV_STRIDE;
    if (ch_off != 0 || apid >= ELDEN_BTN_SPMI_APIDS) {
        ++m->illegal_writes;
        return;
    }
    /* Must be EXT_READL (bit 27) and 1 byte (bits 2:0 == 0). */
    assert((val & (1u << 27)) != 0u);
    assert((val & 7u) == 0u);
    assert(m->gate_held == 1);
    uint8_t preg = (uint8_t)((val >> 4) & 0xffu);
    if (apid == m->pon_apid) {
        m->last_obsrv_status[apid] = m->obsrv_status_pon;
        m->last_obsrv_data[apid] = m->pon_regs[preg];
    } else if (apid == m->gpio_apid) {
        m->last_obsrv_status[apid] = m->obsrv_status_gpio;
        m->last_obsrv_data[apid] = m->gpio_regs[preg];
    } else {
        m->last_obsrv_status[apid] = 0x3u; /* done + error */
    }
}

static void mock_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }

static int mock_acq(void *ctx)
{
    struct MockSpmi *m = (struct MockSpmi *)ctx;
    if (m->gate_poisoned) return -5;
    if (m->gate_fail) return m->gate_fail;
    assert(m->gate_held == 0);
    m->gate_held = 1;
    ++m->gate_acquires;
    return 0;
}

static int mock_rel(void *ctx, bool uncertain)
{
    struct MockSpmi *m = (struct MockSpmi *)ctx;
    assert(m->gate_held == 1);
    m->gate_held = 0;
    if (uncertain) m->gate_poisoned = 1;
    ++m->gate_releases;
    return 0;
}

static void init_good_mock(struct MockSpmi *m)
{
    memset(m, 0, sizeof(*m));
    m->version = ELDEN_BTN_SPMI_VERSION;
    m->apids = ELDEN_BTN_SPMI_APIDS;
    m->pon_apid = 17;
    m->gpio_apid = 142;
    m->apid_table[m->pon_apid] = (ELDEN_BTN_PPID_PON << 8) | 1u;
    m->owner_table[m->pon_apid] = 0u;
    m->apid_table[m->gpio_apid] = (ELDEN_BTN_PPID_VOLUP << 8) | 1u;
    m->owner_table[m->gpio_apid] = 0u;
    m->obsrv_status_pon = 1u;
    m->obsrv_status_gpio = 1u;

    m->pon_regs[ELDEN_BTN_REG_SUBTYPE] = ELDEN_BTN_PON_SUBTYPE;
    m->pon_regs[ELDEN_BTN_REG_INT_RT_STS] = 0x00u; /* Power & VolDown released (active HIGH) */

    m->gpio_regs[ELDEN_BTN_REG_TYPE] = ELDEN_BTN_GPIO_TYPE;
    m->gpio_regs[ELDEN_BTN_REG_SUBTYPE] = 0x11u;
    m->gpio_regs[ELDEN_BTN_REG_MODE_CTL] = 0x00u; /* input */
    m->gpio_regs[ELDEN_BTN_REG_EN_CTL] = 0x80u;   /* enabled */
    m->gpio_regs[ELDEN_BTN_REG_INT_RT_STS] = 0x01u; /* VolUp released (active LOW) */
}

static void test_discovery_and_polarity(void)
{
    struct MockSpmi m;
    init_good_mock(&m);
    const EldenBtnSpmiIo io = { &m, mock_rd32, mock_wr32, mock_delay, mock_acq, mock_rel };
    EldenBtnSpmi s;
    assert(elden_btn_spmi_init(&s, &io) == 0);
    assert(s.pon_valid && s.pon_apid == 17);
    assert(s.volup_valid && s.volup_apid == 142);
    assert(m.illegal_writes == 0);
    assert(m.gate_acquires == m.gate_releases && m.gate_held == 0);

    uint8_t valid = 0, raw = 0;
    /* All released */
    elden_btn_spmi_poll(&s, &valid, &raw, NULL, NULL);
    assert(valid == EldenKeysAll && raw == 0);

    /* Power pressed (PON bit 7 = 1) */
    m.pon_regs[ELDEN_BTN_REG_INT_RT_STS] = 0x80u;
    elden_btn_spmi_poll(&s, &valid, &raw, NULL, NULL);
    assert(valid == EldenKeysAll && raw == EldenKeyPower);

    /* Volume Down pressed (PON bit 6 = 1 — TB322FC swap vs Pagani!) */
    m.pon_regs[ELDEN_BTN_REG_INT_RT_STS] = 0x40u;
    elden_btn_spmi_poll(&s, &valid, &raw, NULL, NULL);
    assert(valid == EldenKeysAll && raw == EldenKeyVolDown);

    /* Volume Up pressed (PM8550 GPIO6 bit 0 = 0 — ACTIVE LOW!) */
    m.pon_regs[ELDEN_BTN_REG_INT_RT_STS] = 0x00u;
    m.gpio_regs[ELDEN_BTN_REG_INT_RT_STS] = 0x00u;
    elden_btn_spmi_poll(&s, &valid, &raw, NULL, NULL);
    assert(valid == EldenKeysAll && raw == EldenKeyVolUp);

    /* Power + VolUp simultaneously (screenshot chord!) */
    m.pon_regs[ELDEN_BTN_REG_INT_RT_STS] = 0x80u;
    m.gpio_regs[ELDEN_BTN_REG_INT_RT_STS] = 0x00u;
    elden_btn_spmi_poll(&s, &valid, &raw, NULL, NULL);
    assert(valid == EldenKeysAll && raw == (EldenKeyPower | EldenKeyVolUp));
}

static void test_validation_rejects_bad_gpio_mode(void)
{
    struct MockSpmi m;
    init_good_mock(&m);
    m.gpio_regs[ELDEN_BTN_REG_MODE_CTL] = 0x01u; /* output, not input */
    const EldenBtnSpmiIo io = { &m, mock_rd32, mock_wr32, mock_delay, mock_acq, mock_rel };
    EldenBtnSpmi s;
    assert(elden_btn_spmi_init(&s, &io) == 0); /* PON still valid */
    assert(s.pon_valid && !s.volup_valid);

    m.pon_regs[ELDEN_BTN_REG_SUBTYPE] = 0x01u; /* wrong PON subtype */
    assert(elden_btn_spmi_init(&s, &io) == -19);
    assert(!s.pon_valid && !s.volup_valid);
}

static void test_debounce_relock_and_fault_release(void)
{
    EldenBtnFilter f;
    elden_btn_filter_init(&f);

    /* Short 8 ms glitch on Power must be ignored (stable requires 16 ms). */
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower, 100) == 0);
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower, 108) == 0);
    assert(elden_btn_filter_step(&f, EldenKeysAll, 0, 112) == 0);

    /* Sustained press on Power accepted at t=200+16=216 ms. */
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower, 200) == 0);
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower, 208) == 0);
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower, 216) == EldenKeyPower);

    /* Release accepted at t=300+16=316 ms; relock blocks re-press until 316+32=348 ms. */
    assert(elden_btn_filter_step(&f, EldenKeysAll, 0, 300) == EldenKeyPower);
    assert(elden_btn_filter_step(&f, EldenKeysAll, 0, 316) == 0);
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower, 320) == 0);
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower, 336) == 0); /* still inside relock (336 < 348) */
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower, 348) == EldenKeyPower); /* relock expired */

    /* VolUp requires 24 ms debounce. */
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower | EldenKeyVolUp, 400) == EldenKeyPower);
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower | EldenKeyVolUp, 416) == EldenKeyPower);
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower | EldenKeyVolUp, 424) == (EldenKeyPower | EldenKeyVolUp));

    /* Failed PON read releases Power immediately while keeping VolUp stable. */
    assert(elden_btn_filter_step(&f, EldenKeyVolUp, EldenKeyVolUp, 432) == EldenKeyVolUp);

    /* Edge diff check */
    EldenBtnEdge edges[3];
    unsigned n = elden_btn_diff_edges(0, EldenKeyPower | EldenKeyVolUp | EldenKeyVolDown, edges);
    assert(n == 3);
    assert(edges[0].usage == ELDEN_HID_USAGE_POWER    && edges[0].pressed);
    assert(edges[1].usage == ELDEN_HID_USAGE_VOL_UP   && edges[1].pressed);
    assert(edges[2].usage == ELDEN_HID_USAGE_VOL_DOWN && edges[2].pressed);

    n = elden_btn_diff_edges(EldenKeyVolDown, 0, edges);
    assert(n == 1 && edges[0].usage == ELDEN_HID_USAGE_VOL_DOWN && !edges[0].pressed);
}

static void test_timeout_poisons_gate(void)
{
    struct MockSpmi m;
    init_good_mock(&m);
    const EldenBtnSpmiIo io = { &m, mock_rd32, mock_wr32, mock_delay, mock_acq, mock_rel };
    EldenBtnSpmi s;
    assert(elden_btn_spmi_init(&s, &io) == 0);

    m.timeout_next = 1;
    uint8_t valid = 0xff, raw = 0xff;
    elden_btn_spmi_poll(&s, &valid, &raw, NULL, NULL);
    assert(s.poisoned);
    assert(m.gate_poisoned);
    assert(valid == 0 && raw == 0);
}

static void test_adaptive_poll_interval(void)
{
    /* Screen ON: always 8 ms regardless of idle state. */
    assert(elden_btn_poll_interval_ms(false, 0, 0, false) == ELDEN_BTN_POLL_MS);
    assert(elden_btn_poll_interval_ms(false, EldenKeyPower, 0, true) == ELDEN_BTN_POLL_MS);

    /* Screen OFF + fully idle: relax to 40 ms (5x fewer SPMI reads). */
    assert(elden_btn_poll_interval_ms(true, 0, 0, false) == ELDEN_BTN_SCREEN_OFF_POLL_MS);

    /* Screen OFF + any press, held key, or in-progress debounce: snap immediately back to 8 ms. */
    assert(elden_btn_poll_interval_ms(true, EldenKeyPower, 0, false) == ELDEN_BTN_POLL_MS);
    assert(elden_btn_poll_interval_ms(true, 0, EldenKeyPower, false) == ELDEN_BTN_POLL_MS);
    assert(elden_btn_poll_interval_ms(true, 0, 0, true) == ELDEN_BTN_POLL_MS);

    /* Verify filter_pending tracks debounce edges cleanly across press -> stable -> release -> idle. */
    EldenBtnFilter f;
    elden_btn_filter_init(&f);
    assert(!elden_btn_filter_pending(&f));
    assert(elden_btn_filter_step(&f, EldenKeysAll, 0, 100) == 0);
    assert(!elden_btn_filter_pending(&f));
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower, 140) == 0);
    assert(elden_btn_filter_pending(&f));
    assert(elden_btn_poll_interval_ms(true, EldenKeyPower, 0, elden_btn_filter_pending(&f)) == ELDEN_BTN_POLL_MS);
    assert(elden_btn_filter_step(&f, EldenKeysAll, EldenKeyPower, 156) == EldenKeyPower);
    assert(!elden_btn_filter_pending(&f));
    assert(elden_btn_poll_interval_ms(true, EldenKeyPower, EldenKeyPower, elden_btn_filter_pending(&f)) == ELDEN_BTN_POLL_MS);
    assert(elden_btn_filter_step(&f, EldenKeysAll, 0, 200) == EldenKeyPower);
    assert(elden_btn_filter_pending(&f));
    assert(elden_btn_filter_step(&f, EldenKeysAll, 0, 216) == 0);
    assert(!elden_btn_filter_pending(&f));
    assert(elden_btn_poll_interval_ms(true, 0, 0, elden_btn_filter_pending(&f)) == ELDEN_BTN_SCREEN_OFF_POLL_MS);
}

static void test_int778_shared_demux(void)
{
    /* Non-button SPMI EE0 interrupt (PMK8550 RTC alarm / USB VBUS): both button PIC statuses are 0. */
    assert(elden_btn_demux_int778(0u, 0u) == EldenBtnWakeNone);
    assert(elden_btn_demux_int778(0xff00u, 0xfeu) == EldenBtnWakeNone);

    /* Power (KPDPWR_N bit 7) on PON APID. */
    assert(elden_btn_demux_int778(ELDEN_BTN_PON_POWER_BIT, 0u) == (EldenBtnWakePon | EldenBtnWakePower));

    /* Volume Down (RESIN_N bit 6) on PON APID. */
    assert(elden_btn_demux_int778(ELDEN_BTN_PON_VOLDOWN_BIT, 0u) == (EldenBtnWakePon | EldenBtnWakeVolDown));

    /* Volume Up (PM8550 GPIO6 bit 0) on VolUp APID. */
    assert(elden_btn_demux_int778(0u, ELDEN_BTN_GPIO_VOLUP_BIT) == EldenBtnWakeVolUp);

    /* Screenshot chord (Power + VolUp simultaneously). */
    assert(elden_btn_demux_int778(ELDEN_BTN_PON_POWER_BIT, ELDEN_BTN_GPIO_VOLUP_BIT) ==
           (EldenBtnWakePon | EldenBtnWakePower | EldenBtnWakeVolUp));

    /* Unrelated PON bit 4 (e.g. CBLPWR_N) must NOT classify as Power or VolDown. */
    assert(elden_btn_demux_int778(0x10u, 0u) == EldenBtnWakePon);
}

static void test_s2idle_pon_vs_non_pon_demux(void)
{
    /* Timer wake or shared INTID 778 from PMK8550 RTC alarm / USB VBUS -> NEVER tap Power. */
    assert(elden_btn_s2idle_wake_action(0x00u, 0x00u, 0x10u, 0x00u, true, true) == EldenBtnS2IdleNoAction);
    assert(elden_btn_s2idle_wake_action(0x10u, 0x00u, 0x10u, 0x10u, true, true) == EldenBtnS2IdleNoAction);
    assert(elden_btn_s2idle_wake_action(0x40u, 0x00u, 0x50u, 0x40u, true, true) == EldenBtnS2IdleNoAction);
    assert(elden_btn_s2idle_wake_action(0x00u, 0x00u, 0x00u, 0x00u, false, false) == EldenBtnS2IdleNoAction);

    /* Quick KPDPWR_N tap already released before s2idle_arm(0) -> inject 30 ms tap immediately. */
    assert(elden_btn_s2idle_wake_action(0x80u, 0x00u, 0x10u, 0x80u, true, true) == EldenBtnS2IdleTapNow);
    assert(elden_btn_s2idle_wake_action(0x00u, 0x80u, 0x10u, 0x80u, true, true) == EldenBtnS2IdleTapNow);
    assert(elden_btn_s2idle_wake_action(0x00u, 0x00u, 0x10u, 0x80u, true, true) == EldenBtnS2IdleTapNow);
    assert(elden_btn_s2idle_wake_action(0x80u, 0x00u, 0x00u, 0x00u, false, false) == EldenBtnS2IdleTapNow);

    /* KPDPWR_N still held at resume (exact TB322FC rt=0x90 lat=0x80) -> defer to poll worker (0 double-toggle!). */
    assert(elden_btn_s2idle_wake_action(0x80u, 0x00u, 0x90u, 0x80u, true, true) == EldenBtnS2IdleDeferToPoll);
    assert(elden_btn_s2idle_wake_action(0x00u, 0x00u, 0x90u, 0x00u, true, true) == EldenBtnS2IdleDeferToPoll);
}

static void test_dark_irq_transitions(void)
{
    const uint64_t t0 = 10000ull;
    const uint64_t t_before = t0 + ELDEN_BTN_DARK_IRQ_GRACE_MS - 1ull;
    const uint64_t t_ready  = t0 + ELDEN_BTN_DARK_IRQ_GRACE_MS;

    /* Must NEVER arm dark-IRQ when screen ON, IRQ unavailable, key held/debouncing, or power wake pending. */
    assert(!elden_btn_should_enter_dark_irq(true,  false, 0, 0, false, false, t0, t_ready));
    assert(!elden_btn_should_enter_dark_irq(false, true,  0, 0, false, false, t0, t_ready));
    assert(!elden_btn_should_enter_dark_irq(true,  true,  EldenKeyPower, 0, false, false, t0, t_ready));
    assert(!elden_btn_should_enter_dark_irq(true,  true,  0, EldenKeyVolUp, false, false, t0, t_ready));
    assert(!elden_btn_should_enter_dark_irq(true,  true,  0, 0, true,  false, t0, t_ready));
    assert(!elden_btn_should_enter_dark_irq(true,  true,  0, 0, false, true,  t0, t_ready));

    /* Grace period and timestamp sanity checks. */
    assert(!elden_btn_should_enter_dark_irq(true, true, 0, 0, false, false, 0ull, t_ready));
    assert(!elden_btn_should_enter_dark_irq(true, true, 0, 0, false, false, t0, t0 - 1ull));
    assert(!elden_btn_should_enter_dark_irq(true, true, 0, 0, false, false, t0, t_before));
    assert( elden_btn_should_enter_dark_irq(true, true, 0, 0, false, false, t0, t_ready));

    /* Dark-awake Power latch/ISR check: ONLY bit 7 (KPDPWR_N) arms short-tap fallback. */
    assert( elden_btn_dark_irq_power_fired(ELDEN_BTN_PON_POWER_BIT, 0x00u, true));
    assert( elden_btn_dark_irq_power_fired(0x00u, ELDEN_BTN_PON_POWER_BIT, true));
    assert(!elden_btn_dark_irq_power_fired(0x00u, ELDEN_BTN_PON_POWER_BIT, false));
    assert(!elden_btn_dark_irq_power_fired(ELDEN_BTN_PON_VOLDOWN_BIT, ELDEN_BTN_PON_VOLDOWN_BIT, true));
    assert(!elden_btn_dark_irq_power_fired(0x10u, 0x10u, true));
    assert(!elden_btn_dark_irq_power_fired(0x00u, 0x00u, true));
}

int main(void)
{
    test_discovery_and_polarity();
    test_validation_rejects_bad_gpio_mode();
    test_debounce_relock_and_fault_release();
    test_timeout_poisons_gate();
    test_adaptive_poll_interval();
    test_int778_shared_demux();
    test_s2idle_pon_vs_non_pon_demux();
    test_dark_irq_transitions();
    printf("PASS: test_buttons (all 8 suites OK)\n");
    return 0;
}

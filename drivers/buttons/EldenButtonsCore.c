/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Physical buttons SPMI observer + debounce core for TB322FC (SM8750P). */
#include "EldenButtonsCore.h"
#include <string.h>

static uint32_t rd32(const EldenBtnSpmi *s, enum EldenBtnSpmiSpace sp, uint32_t off)
{
    return s->io.read32(s->io.ctx, sp, off);
}

static void wr32(const EldenBtnSpmi *s, enum EldenBtnSpmiSpace sp, uint32_t off, uint32_t v)
{
    s->io.write32(s->io.ctx, sp, off, v);
}

static int find_ppid(const EldenBtnSpmi *s, uint16_t ppid, uint16_t *apid_out, uint8_t *owner_out)
{
    unsigned matches = 0;
    uint16_t found_apid = 0;
    uint8_t found_owner = 0;
    for (unsigned i = 0; i < ELDEN_BTN_SPMI_APIDS; ++i) {
        uint32_t row = rd32(s, EldenBtnSpaceCore, 0x2000u + 4u * i);
        if (!row || ((row >> 8) & 0xfffu) != ppid) continue;
        uint8_t ee = (uint8_t)(rd32(s, EldenBtnSpaceCnfg, 4u * i) & 7u);
        ++matches;
        found_apid = (uint16_t)i;
        found_owner = ee;
    }
    if (matches != 1u) return -16; /* require unique APID match */
    *apid_out = found_apid;
    *owner_out = found_owner;
    return 0;
}

int elden_btn_spmi_read_byte(EldenBtnSpmi *s, uint16_t apid, uint16_t expected_ppid, uint8_t reg, uint8_t *out)
{
    if (!s || !out || s->poisoned || apid >= ELDEN_BTN_SPMI_APIDS) return -22;
    if (rd32(s, EldenBtnSpaceCore, 0u) != ELDEN_BTN_SPMI_VERSION) return -19;
    uint32_t row = rd32(s, EldenBtnSpaceCore, 0x2000u + 4u * apid);
    if (((row >> 8) & 0xfffu) != expected_ppid) return -19;

    const uint32_t ch = (uint32_t)apid * ELDEN_BTN_SPMI_OBSRV_STRIDE;
    if (ch + 0x1cu >= ELDEN_BTN_SPMI_OBSRV_BYTES) return -22;

    if (s->io.gate_acquire) {
        int grc = s->io.gate_acquire(s->io.ctx);
        if (grc) {
            if (grc == -5) s->poisoned = true;
            ++s->errors;
            return grc;
        }
    }

    /* Observer read command: opcode=1 (EXT_READL) in bit 27, reg offset in bits 11:4, byte_cnt-1=0 in bits 2:0. */
    wr32(s, EldenBtnSpaceObsrv, ch + 0x00u, (1u << 27) | ((uint32_t)reg << 4));
    ++s->reads;

    int rc = -110;
    bool uncertain = true;
    for (unsigned i = 0; i < 10000u; ++i) {
        uint32_t st = rd32(s, EldenBtnSpaceObsrv, ch + 0x08u);
        s->last_status = st;
        if (st & 1u) {
            uncertain = false;
            if (st & 0xeu) {
                rc = -5;
            } else {
                uint32_t lo = rd32(s, EldenBtnSpaceObsrv, ch + 0x18u);
                *out = (uint8_t)(lo & 0xffu);
                rc = 0;
            }
            break;
        }
        s->io.delay_us(s->io.ctx, 1u);
    }

    if (uncertain) s->poisoned = true;
    if (rc) ++s->errors;
    if (s->io.gate_release) (void)s->io.gate_release(s->io.ctx, uncertain);
    return rc;
}

int elden_btn_spmi_init(EldenBtnSpmi *s, const EldenBtnSpmiIo *io)
{
    if (!s || !io || !io->read32 || !io->write32 || !io->delay_us) return -22;
    memset(s, 0, sizeof(*s));
    s->io = *io;

    if (rd32(s, EldenBtnSpaceCore, 0u) != ELDEN_BTN_SPMI_VERSION) return -19;
    if ((rd32(s, EldenBtnSpaceCore, 4u) & 0x7ffu) != ELDEN_BTN_SPMI_APIDS) return -19;

    if (find_ppid(s, ELDEN_BTN_PPID_PON, &s->pon_apid, &s->pon_owner) == 0) {
        uint8_t sub = 0;
        if (elden_btn_spmi_read_byte(s, s->pon_apid, ELDEN_BTN_PPID_PON, ELDEN_BTN_REG_SUBTYPE, &sub) == 0) {
            s->pon_subtype = sub;
            s->pon_valid = (sub == ELDEN_BTN_PON_SUBTYPE);
        }
    }

    if (find_ppid(s, ELDEN_BTN_PPID_VOLUP, &s->volup_apid, &s->volup_owner) == 0) {
        uint8_t typ = 0, sub = 0, mode = 0, en = 0;
        if (elden_btn_spmi_read_byte(s, s->volup_apid, ELDEN_BTN_PPID_VOLUP, ELDEN_BTN_REG_TYPE, &typ) == 0 &&
            elden_btn_spmi_read_byte(s, s->volup_apid, ELDEN_BTN_PPID_VOLUP, ELDEN_BTN_REG_SUBTYPE, &sub) == 0 &&
            elden_btn_spmi_read_byte(s, s->volup_apid, ELDEN_BTN_PPID_VOLUP, ELDEN_BTN_REG_MODE_CTL, &mode) == 0 &&
            elden_btn_spmi_read_byte(s, s->volup_apid, ELDEN_BTN_PPID_VOLUP, ELDEN_BTN_REG_EN_CTL, &en) == 0) {
            s->gpio_type = typ;
            s->gpio_subtype = sub;
            s->gpio_mode = mode;
            s->gpio_en = en;
            s->volup_valid = (typ == ELDEN_BTN_GPIO_TYPE) &&
                             (sub >= ELDEN_BTN_GPIO_SUBTYPE_MIN && sub <= ELDEN_BTN_GPIO_SUBTYPE_MAX) &&
                             ((mode & 3u) == 0u) && ((en & 0x80u) != 0u);
        }
    }

    return (s->pon_valid || s->volup_valid) ? 0 : -19;
}

uint8_t elden_btn_decode_raw(uint8_t pon_rt, bool pon_ok, uint8_t gpio_rt, bool gpio_ok)
{
    uint8_t mask = 0;
    if (pon_ok) {
        if (pon_rt & ELDEN_BTN_PON_POWER_BIT)   mask |= EldenKeyPower;
        if (pon_rt & ELDEN_BTN_PON_VOLDOWN_BIT) mask |= EldenKeyVolDown;
    }
    if (gpio_ok) {
        /* PM8550 GPIO6 is ACTIVE LOW: 0 = pressed, 1 = released. */
        if (!(gpio_rt & ELDEN_BTN_GPIO_VOLUP_BIT)) mask |= EldenKeyVolUp;
    }
    return mask;
}

void elden_btn_spmi_poll(EldenBtnSpmi *s, uint8_t *valid_mask, uint8_t *raw_mask, uint8_t *pon_rt, uint8_t *gpio_rt)
{
    uint8_t valid = 0, pon = 0, gpio = 0;
    bool pon_ok = false, gpio_ok = false;

    if (s && !s->poisoned) {
        if (s->pon_valid &&
            elden_btn_spmi_read_byte(s, s->pon_apid, ELDEN_BTN_PPID_PON, ELDEN_BTN_REG_INT_RT_STS, &pon) == 0) {
            pon_ok = true;
            valid |= EldenKeysPon;
        }
        if (!s->poisoned && s->volup_valid &&
            elden_btn_spmi_read_byte(s, s->volup_apid, ELDEN_BTN_PPID_VOLUP, ELDEN_BTN_REG_INT_RT_STS, &gpio) == 0) {
            gpio_ok = true;
            valid |= EldenKeyVolUp;
        }
    }

    if (valid_mask) *valid_mask = valid;
    if (raw_mask)   *raw_mask = elden_btn_decode_raw(pon, pon_ok, gpio, gpio_ok);
    if (pon_rt)     *pon_rt = pon;
    if (gpio_rt)    *gpio_rt = gpio;
}

void elden_btn_filter_init(EldenBtnFilter *f)
{
    if (f) memset(f, 0, sizeof(*f));
}

static uint32_t key_stable_ms(unsigned idx)
{
    return (((1u << idx) & EldenKeysPon) != 0u) ? ELDEN_BTN_PON_STABLE_MS : ELDEN_BTN_GPIO_STABLE_MS;
}

uint8_t elden_btn_filter_step(EldenBtnFilter *f, uint8_t valid_mask, uint8_t raw_mask, uint64_t now_ms)
{
    if (!f) return 0;
    for (unsigned idx = 0; idx < 3u; ++idx) {
        const uint8_t key = (uint8_t)(1u << idx);
        const uint8_t raw = (uint8_t)(raw_mask & key);
        if (!(valid_mask & key)) {
            /* Failed read: release immediately and restart debounce so a button can never stick down. */
            f->stable &= (uint8_t)~key;
            f->seen   &= (uint8_t)~key;
            f->known  &= (uint8_t)~key;
            continue;
        }
        if (!(f->seen & key) || ((f->candidate & key) != raw) || now_ms < f->since[idx]) {
            f->seen |= key;
            f->candidate = (uint8_t)((f->candidate & ~key) | raw);
            f->since[idx] = now_ms;
            continue;
        }
        if (now_ms - f->since[idx] < key_stable_ms(idx)) continue;
        if ((f->stable & key) != raw) {
            if (raw) {
                if (now_ms < f->until[idx]) continue;
                f->stable |= key;
            } else {
                f->stable &= (uint8_t)~key;
                f->until[idx] = (key & EldenKeysPon) ? (now_ms + ELDEN_BTN_PON_RELOCK_MS) : 0ull;
            }
        }
        f->known |= key;
    }
    return f->stable;
}

bool elden_btn_filter_pending(const EldenBtnFilter *f)
{
    return f && ((f->seen & (uint8_t)(f->candidate ^ f->stable)) != 0u);
}

uint32_t elden_btn_poll_interval_ms(bool screen_off, uint8_t raw_mask, uint8_t stable_mask, bool filter_pending)
{
    if (!screen_off || raw_mask != 0u || stable_mask != 0u || filter_pending) {
        return ELDEN_BTN_POLL_MS;
    }
    return ELDEN_BTN_SCREEN_OFF_POLL_MS;
}

uint32_t elden_btn_demux_int778(uint32_t pon_pic_st, uint32_t volup_pic_st)
{
    uint32_t flags = EldenBtnWakeNone;
    const uint8_t pon = (uint8_t)(pon_pic_st & 0xffu);
    const uint8_t vol = (uint8_t)(volup_pic_st & 0xffu);
    if (pon != 0u) {
        flags |= EldenBtnWakePon;
        if (pon & ELDEN_BTN_PON_POWER_BIT)   flags |= EldenBtnWakePower;
        if (pon & ELDEN_BTN_PON_VOLDOWN_BIT) flags |= EldenBtnWakeVolDown;
    }
    if (vol & ELDEN_BTN_GPIO_VOLUP_BIT) {
        flags |= EldenBtnWakeVolUp;
    }
    return flags;
}

enum EldenBtnS2IdleAction elden_btn_s2idle_wake_action(uint32_t pon_isr_st, uint32_t pon_pic_st,
                                                       uint8_t pon_rt, uint8_t pon_lat,
                                                       bool pon_rt_ok, bool pon_lat_ok)
{
    const bool kpdpwr_isr = (((pon_isr_st | pon_pic_st) & ELDEN_BTN_PON_POWER_BIT) != 0u);
    const bool kpdpwr_lat = pon_lat_ok && ((pon_lat & ELDEN_BTN_PON_POWER_BIT) != 0u);
    const bool kpdpwr_rt  = pon_rt_ok  && ((pon_rt  & ELDEN_BTN_PON_POWER_BIT) != 0u);

    if (!kpdpwr_isr && !kpdpwr_lat && !kpdpwr_rt) {
        return EldenBtnS2IdleNoAction;
    }
    if (kpdpwr_rt) {
        return EldenBtnS2IdleDeferToPoll;
    }
    return EldenBtnS2IdleTapNow;
}

bool elden_btn_dark_irq_power_fired(uint32_t pon_isr_st, uint8_t pon_lat, bool pon_lat_ok)
{
    if ((pon_isr_st & ELDEN_BTN_PON_POWER_BIT) != 0u) return true;
    if (pon_lat_ok && ((pon_lat & ELDEN_BTN_PON_POWER_BIT) != 0u)) return true;
    return false;
}

bool elden_btn_should_enter_dark_irq(bool irq_ready, bool screen_off,
                                     uint8_t raw_mask, uint8_t stable_mask,
                                     bool filter_pending, bool power_wake_pending,
                                     uint64_t idle_since_ms, uint64_t now_ms)
{
    if (!irq_ready || !screen_off || raw_mask != 0u || stable_mask != 0u ||
        filter_pending || power_wake_pending) {
        return false;
    }
    if (idle_since_ms == 0ull || now_ms < idle_since_ms) {
        return false;
    }
    return (now_ms - idle_since_ms) >= ELDEN_BTN_DARK_IRQ_GRACE_MS;
}

unsigned elden_btn_diff_edges(uint8_t prev_stable, uint8_t next_stable, EldenBtnEdge out[3])
{
    static const uint32_t usages[3] = {
        ELDEN_HID_USAGE_POWER,
        ELDEN_HID_USAGE_VOL_UP,
        ELDEN_HID_USAGE_VOL_DOWN,
    };
    const uint8_t changed = (uint8_t)((prev_stable ^ next_stable) & EldenKeysAll);
    unsigned count = 0;
    for (unsigned idx = 0; idx < 3u; ++idx) {
        const uint8_t key = (uint8_t)(1u << idx);
        if (changed & key) {
            out[count].usage = usages[idx];
            out[count].pressed = (next_stable & key) != 0;
            ++count;
        }
    }
    return count;
}

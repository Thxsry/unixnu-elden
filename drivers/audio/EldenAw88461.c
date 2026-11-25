/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Awinic AW88461 stereo speaker amplifier driver core for TB322FC (SM8750P). */
#include "EldenAw88461.h"
#include "EldenAw88461Profile.h"
#include <string.h>

static int aw_rd(EldenAwAmp *a, uint8_t reg, uint16_t *v)
{
    int rc = a->io.read16(a->io.ctx, a->addr, reg, v);
    if (rc) a->last_error = rc;
    return rc;
}

static int aw_wr(EldenAwAmp *a, uint8_t reg, uint16_t v)
{
    int rc = a->io.write16(a->io.ctx, a->addr, reg, v);
    if (rc) a->last_error = rc;
    return rc;
}

static int aw_update(EldenAwAmp *a, uint8_t reg, uint16_t mask, uint16_t val)
{
    uint16_t cur = 0;
    int rc = aw_rd(a, reg, &cur);
    if (rc) return rc;
    uint16_t next = (uint16_t)((cur & ~mask) | (val & mask));
    return aw_wr(a, reg, next);
}

static uint16_t atten_for_volume(const EldenAwAmp *a, uint16_t volume)
{
    if (volume > AW88461_VOLUME_MASK) volume = AW88461_VOLUME_MASK;
    uint32_t atten = (uint32_t)a->profile_volume + (AW88461_VOLUME_MASK - volume);
    if (atten > AW88461_VOLUME_MASK) atten = AW88461_VOLUME_MASK;
    return (uint16_t)atten;
}

static int aw_fade(EldenAwAmp *a, int from, int to, unsigned delay_us)
{
    const int step = (from < to) ? 64 : -64;
    while (from != to) {
        int rc = aw_update(a, AW88461_REG_SYSCTRL2, AW88461_VOLUME_MASK, (uint16_t)from);
        if (rc) return rc;
        a->io.delay_us(a->io.ctx, delay_us);
        from += step;
        if ((step > 0 && from > to) || (step < 0 && from < to)) from = to;
    }
    return aw_update(a, AW88461_REG_SYSCTRL2, AW88461_VOLUME_MASK, (uint16_t)to);
}

void elden_aw88461_hard_reset(EldenAwAmp *a)
{
    if (!a) return;
    a->powered = false;
    a->loaded = false;
    if (a->io.set_reset) (void)a->io.set_reset(a->io.ctx, a->channel, true);
}

static int aw_fault(EldenAwAmp *a, int err)
{
    a->last_error = err;
    a->faulted = true;
    elden_aw88461_hard_reset(a);
    return err;
}

static uint16_t lookup_profile_val(unsigned idx, uint8_t channel, uint8_t *reg_out)
{
    const EldenAwRegInit *base = &kEldenAw88461MusicLeft[idx];
    uint8_t reg = base->reg;
    uint16_t val = (uint16_t)(((uint16_t)base->hi << 8) | base->lo);
    if (channel != 0u) {
        for (unsigned j = 0; j < ELDEN_AW88461_RIGHT_DIFF_COUNT; ++j) {
            if (kEldenAw88461MusicRightDiff[j].reg == reg) {
                val = (uint16_t)(((uint16_t)kEldenAw88461MusicRightDiff[j].hi << 8) |
                                 kEldenAw88461MusicRightDiff[j].lo);
                break;
            }
        }
    }
    *reg_out = reg;
    return val;
}

int elden_aw88461_probe_and_load(EldenAwAmp *a, const EldenAwIo *io, uint8_t addr, uint8_t channel)
{
    if (!a || !io || !io->read16 || !io->write16 || !io->set_reset || !io->delay_us) return -22;
    memset(a, 0, sizeof(*a));
    a->io = *io;
    a->addr = addr;
    a->channel = channel;

    /* Hardware reset pulse (ACTIVE LOW: assert=true -> 0, release=false -> 1). */
    int rc = io->set_reset(io->ctx, channel, true);
    if (rc) { a->last_error = rc; return rc; }
    io->delay_us(io->ctx, 1200u);
    rc = io->set_reset(io->ctx, channel, false);
    if (rc) { a->last_error = rc; return rc; }
    io->delay_us(io->ctx, 2500u);

    uint16_t id = 0;
    rc = aw_rd(a, AW88461_REG_ID, &id);
    if (rc) return rc;
    a->chip_id = id;
    if (id != AW88461_CHIP_ID) {
        a->last_error = -19;
        return -19;
    }

    /* Soft reset before profile load (matches aw88461.c:262). */
    rc = aw_wr(a, AW88461_REG_ID, AW88461_SOFT_RESET);
    if (rc) return rc;
    io->delay_us(io->ctx, 1200u);

    for (unsigned i = 0; i < ELDEN_AW88461_PROFILE_COUNT; ++i) {
        uint8_t reg = 0;
        uint16_t val = lookup_profile_val(i, channel, &reg);
        if (reg == AW88461_REG_SYSINTM) {
            val = 0xffffu;
        } else if (reg == AW88461_REG_SYSCTRL) {
            a->profile_txen = (uint16_t)(val & AW88461_TXEN);
            val = (uint16_t)((val | AW88461_PWDN | AW88461_AMPPD | AW88461_HMUTE | AW88461_ULS_HMUTE) & ~AW88461_TXEN);
        } else if (reg == AW88461_REG_SYSCTRL2) {
            a->profile_volume = (uint16_t)(val & AW88461_VOLUME_MASK);
            val |= AW88461_VOLUME_MASK; /* hold muted until unmute fade */
        }
        rc = aw_wr(a, reg, val);
        if (rc) return aw_fault(a, rc);
    }

    /* Program 48 kHz, S16_LE, 2 ch in I2SCTRL1[9:0] = (width=0<<6) | (frame=0<<4) | 8 = 0x0008.
     * Upper bits [15:10] preserve Left (0x2400) vs Right (0x2800) slot selection. */
    rc = aw_update(a, AW88461_REG_I2SCTRL1, 0x03ffu, 0x0008u);
    if (rc) return aw_fault(a, rc);

    /* Readback verification of control registers. */
    if ((rc = aw_rd(a, AW88461_REG_I2SCTRL1, &a->last_i2sctrl1)) != 0 ||
        (rc = aw_rd(a, AW88461_REG_SYSCTRL, &a->last_sysctrl)) != 0) {
        return aw_fault(a, rc);
    }
    if ((a->last_i2sctrl1 & 0x03ffu) != 0x0008u ||
        (a->last_sysctrl & (AW88461_PWDN | AW88461_AMPPD | AW88461_HMUTE | AW88461_ULS_HMUTE)) !=
            (AW88461_PWDN | AW88461_AMPPD | AW88461_HMUTE | AW88461_ULS_HMUTE)) {
        return aw_fault(a, -5);
    }

    a->volume = AW88461_VOLUME_MASK;
    a->loaded = true;
    return 0;
}

int elden_aw88461_start(EldenAwAmp *a, uint16_t volume)
{
    if (!a || !a->loaded || a->faulted) return -5;
    if (a->powered) return elden_aw88461_set_volume(a, volume);

    if (volume > AW88461_VOLUME_MASK) volume = AW88461_VOLUME_MASK;
    a->volume = volume;

    /* 1. Clear PWDN -> wait 2 ms -> poll SYSST for PLL lock (requires live MI2S BCLK from ADSP!). */
    int rc = aw_update(a, AW88461_REG_SYSCTRL, AW88461_PWDN, 0);
    if (rc) return aw_fault(a, rc);
    a->powered = true;
    a->io.delay_us(a->io.ctx, 2000u);

    uint16_t st = 0;
    bool locked = false;
    for (unsigned i = 0; i < 50u; ++i) {
        rc = aw_rd(a, AW88461_REG_SYSST, &st);
        if (rc) return aw_fault(a, rc);
        a->last_sysst = st;
        if ((st & AW88461_PLL_LOCK) == AW88461_PLL_LOCK) {
            locked = true;
            break;
        }
        a->io.delay_us(a->io.ctx, 2000u);
    }
    if (!locked) return aw_fault(a, -110);

    /* 2. Clear AMPPD -> wait 1 ms -> check NGCTRL3 -> poll boost/switching ready (up to 20 ms). */
    rc = aw_update(a, AW88461_REG_SYSCTRL, AW88461_AMPPD, 0);
    if (rc) return aw_fault(a, rc);
    a->io.delay_us(a->io.ctx, 1000u);

    uint16_t ng = 0;
    rc = aw_rd(a, AW88461_REG_NGCTRL3, &ng);
    if (rc) return aw_fault(a, rc);
    uint16_t ready = (uint16_t)(AW88461_PLL_LOCK | AW88461_BOOST_READY);
    if (!(ng & AW88461_NOISE_GATE)) ready |= AW88461_SWITCHING;

    bool amp_ready = false;
    for (unsigned i = 0; i < 10u; ++i) {
        rc = aw_rd(a, AW88461_REG_SYSST, &st);
        if (rc) return aw_fault(a, rc);
        a->last_sysst = st;
        if ((st & ready) == ready) {
            amp_ready = true;
            break;
        }
        a->io.delay_us(a->io.ctx, 2000u);
    }
    if (!amp_ready) return aw_fault(a, -110);
    if (st & AW88461_FAULTS) return aw_fault(a, -5);

    /* 3. Restore profile TXEN, clear HMUTE|ULS_HMUTE, smooth volume fade-in. */
    rc = aw_update(a, AW88461_REG_SYSCTRL, AW88461_TXEN, a->profile_txen);
    if (rc) return aw_fault(a, rc);
    rc = aw_update(a, AW88461_REG_SYSCTRL, AW88461_HMUTE | AW88461_ULS_HMUTE, 0);
    if (rc) return aw_fault(a, rc);
    rc = aw_fade(a, (int)AW88461_VOLUME_MASK, (int)atten_for_volume(a, volume), 100u);
    if (rc) return aw_fault(a, rc);
    return 0;
}

int elden_aw88461_stop(EldenAwAmp *a)
{
    if (!a || !a->powered) return 0;
    a->powered = false;

    int rc = aw_update(a, AW88461_REG_SYSCTRL, AW88461_ULS_HMUTE, AW88461_ULS_HMUTE);
    if (rc) return aw_fault(a, rc);
    rc = aw_fade(a, (int)atten_for_volume(a, a->volume), (int)AW88461_VOLUME_MASK, 500u);
    if (rc) return aw_fault(a, rc);
    rc = aw_update(a, AW88461_REG_SYSCTRL, AW88461_HMUTE, AW88461_HMUTE);
    if (rc) return aw_fault(a, rc);
    a->io.delay_us(a->io.ctx, 10000u);
    rc = aw_update(a, AW88461_REG_SYSCTRL, AW88461_TXEN, 0);
    if (rc) return aw_fault(a, rc);
    a->io.delay_us(a->io.ctx, 1000u);
    rc = aw_update(a, AW88461_REG_SYSCTRL, AW88461_AMPPD | AW88461_PWDN, AW88461_AMPPD | AW88461_PWDN);
    return rc ? aw_fault(a, rc) : 0;
}

int elden_aw88461_set_volume(EldenAwAmp *a, uint16_t volume)
{
    if (!a || !a->loaded || a->faulted) return -5;
    if (volume > AW88461_VOLUME_MASK) volume = AW88461_VOLUME_MASK;
    a->volume = volume;
    if (!a->powered) return 0;
    int rc = aw_update(a, AW88461_REG_SYSCTRL2, AW88461_VOLUME_MASK, atten_for_volume(a, volume));
    return rc ? aw_fault(a, rc) : 0;
}

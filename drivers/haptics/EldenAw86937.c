/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Awinic AW86937 Dual X-Axis Haptics core driver implementation (pure integer C11). */
#include "EldenAw86937.h"
#include <string.h>

/* Inline 146-byte SRAM waveform image (base 0x0800):
 *   - 5-byte header: version=0x01, start=0x0805 (BE16), end=0x0891 (BE16)
 *   - 141 signed 8-bit 24 kHz samples = ONE sine cycle at 170.2 Hz (round(120 * sin(2*pi*n/141))).
 * Tuned to the TB322FC LRA resonance (stock DT haptic_hv_l/r f0_pre = <0x6a4> = 170.0 Hz). The previous
 * image was the mainline aw86927 table (102 samples = 235 Hz, peak 84), i.e. 38% above resonance and
 * at 66% full scale, which is why RAM clicks felt weak. Kept const so it resides in __TEXT,__const. */
static const uint8_t kInlineRamImage[AW86937_INLINE_IMAGE_BYTES] = {
    /* 5-byte SRAM waveform header */
    0x01u, 0x08u, 0x05u, 0x08u, 0x91u,
    /* 141 signed 8-bit 24 kHz samples (one 170 Hz cycle, peak +/-120) */
    0x00u, 0x05u, 0x0bu, 0x10u, 0x15u, 0x1bu, 0x20u, 0x25u, 0x2au, 0x2fu, 0x34u, 0x38u,
    0x3du, 0x42u, 0x46u, 0x4au, 0x4eu, 0x52u, 0x56u, 0x5au, 0x5du, 0x61u, 0x64u, 0x67u,
    0x69u, 0x6cu, 0x6eu, 0x70u, 0x72u, 0x73u, 0x75u, 0x76u, 0x77u, 0x77u, 0x78u, 0x78u,
    0x78u, 0x78u, 0x77u, 0x76u, 0x75u, 0x74u, 0x73u, 0x71u, 0x6fu, 0x6du, 0x6au, 0x68u,
    0x65u, 0x62u, 0x5fu, 0x5cu, 0x58u, 0x54u, 0x50u, 0x4cu, 0x48u, 0x44u, 0x3fu, 0x3bu,
    0x36u, 0x31u, 0x2cu, 0x27u, 0x22u, 0x1du, 0x18u, 0x13u, 0x0du, 0x08u, 0x03u, 0xfdu,
    0xf8u, 0xf3u, 0xedu, 0xe8u, 0xe3u, 0xdeu, 0xd9u, 0xd4u, 0xcfu, 0xcau, 0xc5u, 0xc1u,
    0xbcu, 0xb8u, 0xb4u, 0xb0u, 0xacu, 0xa8u, 0xa4u, 0xa1u, 0x9eu, 0x9bu, 0x98u, 0x96u,
    0x93u, 0x91u, 0x8fu, 0x8du, 0x8cu, 0x8bu, 0x8au, 0x89u, 0x88u, 0x88u, 0x88u, 0x88u,
    0x89u, 0x89u, 0x8au, 0x8bu, 0x8du, 0x8eu, 0x90u, 0x92u, 0x94u, 0x97u, 0x99u, 0x9cu,
    0x9fu, 0xa3u, 0xa6u, 0xaau, 0xaeu, 0xb2u, 0xb6u, 0xbau, 0xbeu, 0xc3u, 0xc8u, 0xccu,
    0xd1u, 0xd6u, 0xdbu, 0xe0u, 0xe5u, 0xebu, 0xf0u, 0xf5u, 0xfbu
};

/* AW8693X vendor analog trim registers (applied while TMCFG 0x5e = 0x7d). */
static const struct {
    uint8_t reg;
    uint8_t val;
} kAw8693xAnalogInit[5] = {
    { AW86937_REG_ANACFG10, 0x1cu },
    { AW86937_REG_ANACFG11, 0x0eu },
    { AW86937_REG_ANACFG13, 0x03u },
    { AW86937_REG_ANACFG18, 0x80u },
    { AW86937_REG_ANACFG24, 0x41u },
};

static int rd8(const EldenAw86937 *dev, uint8_t reg, uint8_t *val)
{
    return dev->io.read8(dev->io.ctx, dev->addr, reg, val);
}

static int wr8(const EldenAw86937 *dev, uint8_t reg, uint8_t val)
{
    return dev->io.write8(dev->io.ctx, dev->addr, reg, val);
}

static int rmw8(const EldenAw86937 *dev, uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t cur = 0;
    int rc = rd8(dev, reg, &cur);
    if (rc != 0) return rc;
    uint8_t next = (uint8_t)((cur & (uint8_t)~mask) | (val & mask));
    return wr8(dev, reg, next);
}

static int read_fifo(const EldenAw86937 *dev, uint8_t reg, uint8_t *buf, size_t len)
{
    if (dev->io.read_burst) {
        return dev->io.read_burst(dev->io.ctx, dev->addr, reg, buf, len);
    }
    for (size_t i = 0; i < len; ++i) {
        int rc = rd8(dev, reg, &buf[i]);
        if (rc != 0) return rc;
    }
    return 0;
}

static int write_fifo(const EldenAw86937 *dev, uint8_t reg, const uint8_t *buf, size_t len)
{
    if (dev->io.write_burst) {
        return dev->io.write_burst(dev->io.ctx, dev->addr, reg, buf, len);
    }
    for (size_t i = 0; i < len; ++i) {
        int rc = wr8(dev, reg, buf[i]);
        if (rc != 0) return rc;
    }
    return 0;
}

static void udelay(const EldenAw86937 *dev, unsigned us)
{
    dev->io.delay_us(dev->io.ctx, us);
}

static int wait_standby(EldenAw86937 *dev, unsigned max_polls)
{
    for (unsigned i = 0; i < max_polls; ++i) {
        uint8_t glb = 0xffu;
        int rc = rd8(dev, AW86937_REG_GLBRD5, &glb);
        if (rc != 0) {
            dev->last_error = rc;
            return rc;
        }
        dev->last_glbrd5 = glb;
        if ((glb & AW86937_GLBRD5_STATE_MASK) == AW86937_GLBRD5_STANDBY) {
            return 0;
        }
        udelay(dev, 2500u);
    }
    dev->last_error = -110;
    return -110;
}

static int enforce_boost_cap(EldenAw86937 *dev)
{
    /* Hard safety cap: BST_MODE[6:5] = 0 (bypass when idle; AUTO_BST boosts on playback),
     * BST_VOUT_VREFSET[4:0] = 0x0f (8.5 V, exact TB322FC stock DT aw8693x_bst_vol_default). */
    const uint8_t mask = AW86937_PLAYCFG1_BST_MODE_MASK | AW86937_PLAYCFG1_BST_VOUT_MASK;
    const uint8_t want = AW86937_PLAYCFG1_BST_MODE_BYPASS | AW86937_PLAYCFG1_BST_MAX;
    int rc = rmw8(dev, AW86937_REG_PLAYCFG1, mask, want);
    if (rc != 0) return rc;
    uint8_t verify = 0xffu;
    rc = rd8(dev, AW86937_REG_PLAYCFG1, &verify);
    if (rc != 0) return rc;
    dev->last_playcfg1 = verify;
    if ((verify & AW86937_PLAYCFG1_BST_VOUT_MASK) > AW86937_PLAYCFG1_BST_MAX ||
        (verify & AW86937_PLAYCFG1_BST_MODE_MASK) != AW86937_PLAYCFG1_BST_MODE_BYPASS) {
        return -5;
    }
    return 0;
}

static int raw_stop_and_verify(EldenAw86937 *dev)
{
    /* Mandatory AW86937 2-step STOP handshake:
     *   Step 1: PLAYCFG3(0x08)[1:0] = 3 (PLAY_MODE_STOP)
     *   Step 2: PLAYCFG4(0x09)      = 1 (GO)
     *   Step 3: Poll GLBRD5(0x3f)[3:0] == 0 (STANDBY) */
    int rc = rmw8(dev, AW86937_REG_PLAYCFG3,
                  AW86937_PLAYCFG3_PLAY_MODE_MASK,
                  AW86937_PLAYCFG3_MODE_STOP);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }
    rc = wr8(dev, AW86937_REG_PLAYCFG4, AW86937_PLAYCFG4_GO);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }
    return wait_standby(dev, 40u);
}

int elden_aw86937_stop(EldenAw86937 *dev)
{
    if (!dev || !dev->io.read8 || !dev->io.write8 || !dev->io.delay_us) return -22;
    int rc = raw_stop_and_verify(dev);
    /* Disable AUTO_BST when parked in standby. */
    int bst_rc = rmw8(dev, AW86937_REG_PLAYCFG3, AW86937_PLAYCFG3_AUTO_BST_MASK, 0u);
    if (rc == 0 && bst_rc != 0) rc = bst_rc;
    if (rc != 0) dev->last_error = rc;
    return rc;
}

int elden_aw86937_check_status(EldenAw86937 *dev, uint8_t *glbrd5_out, uint8_t *sysint_out)
{
    if (!dev || !dev->io.read8) return -22;
    uint8_t glb = 0xffu, sint = 0xffu;
    int rc = rd8(dev, AW86937_REG_GLBRD5, &glb);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }
    rc = rd8(dev, AW86937_REG_SYSINT, &sint);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }
    dev->last_glbrd5 = glb;
    dev->last_sysint = sint;
    if (glbrd5_out) *glbrd5_out = glb;
    if (sysint_out) *sysint_out = sint;

    if (sint & AW86937_SYSINT_FAULTS) {
        dev->fault_flags |= (uint8_t)(sint & AW86937_SYSINT_FAULTS);
        dev->faulted = true;
        dev->last_error = -5;
        /* Immediately stop the actuator on any fault condition. */
        (void)elden_aw86937_stop(dev);
        return -5;
    }
    return 0;
}

static int aw86937_configure_defaults(EldenAw86937 *dev)
{
    int rc;

    /* 24 kHz RAM playback rate + direct gain bypass. */
    rc = rmw8(dev, AW86937_REG_SYSCTRL4,
              AW86937_SYSCTRL4_WAVDAT_MODE_MASK | AW86937_SYSCTRL4_GAIN_BYPASS_MASK,
              AW86937_SYSCTRL4_GAIN_BYPASS_MASK);
    if (rc != 0) return rc;

    /* Auto-brake & F0 tracking defaults (verified from TB322FC stock DT haptic_hv_l/r). */
    rc = rmw8(dev, AW86937_REG_CONTCFG1,
              AW86937_CONTCFG1_SIN_DCD_MASK | AW86937_CONTCFG1_BRK_BST_MD_MASK, 0u);
    if (rc != 0) return rc;
    rc = wr8(dev, AW86937_REG_CONTCFG2, AW86937_CONTCFG2_F_PRE_170HZ);
    if (rc != 0) return rc;
    rc = rmw8(dev, AW86937_REG_CONTCFG5,
              AW86937_CONTCFG5_BRK_GAIN_MASK, AW86937_CONTCFG5_BRK_GAIN_DEFAULT);
    if (rc != 0) return rc;
    rc = wr8(dev, AW86937_REG_CONTCFG10, AW86937_CONTCFG10_BRK_TIME_DEFAULT);
    if (rc != 0) return rc;
    rc = rmw8(dev, AW86937_REG_CONTCFG11,
              AW86937_CONTCFG11_TRACK_MARGIN_MASK, AW86937_CONTCFG11_TRACK_MARGIN_DEF);
    if (rc != 0) return rc;

    /* PWM & protect timers + 4.2 V hardware battery compensation + BEMF D2S gain. */
    rc = rmw8(dev, AW86937_REG_PWMCFG1, AW86937_PWMCFG1_PRC_EN_MASK, 0u);
    if (rc != 0) return rc;
    rc = wr8(dev, AW86937_REG_PWMCFG3, AW86937_PWMCFG3_DEFAULT);
    if (rc != 0) return rc;
    rc = wr8(dev, AW86937_REG_PWMCFG4, AW86937_PWMCFG4_DEFAULT);
    if (rc != 0) return rc;
    rc = rmw8(dev, AW86937_REG_DETCFG1,
              AW86937_DETCFG1_VBAT_REF_MASK, AW86937_DETCFG1_VBAT_REF_4V2);
    if (rc != 0) return rc;
    rc = rmw8(dev, AW86937_REG_DETCFG2,
              AW86937_DETCFG2_D2S_GAIN_MASK, AW86937_DETCFG2_D2S_GAIN_DEFAULT);
    if (rc != 0) return rc;
    rc = rmw8(dev, AW86937_REG_VBATCTRL,
              AW86937_VBATCTRL_VBAT_MODE_MASK, AW86937_VBATCTRL_VBAT_MODE_HW);
    if (rc != 0) return rc;

    /* Unlock AW8693X test/analog registers (0x5e = 0x7d), apply vendor trims, always re-lock. */
    rc = wr8(dev, AW86937_REG_TMCFG, AW86937_TMCFG_UNLOCK);
    if (rc != 0) return rc;
    rc = rmw8(dev, AW86937_REG_UVLOCFG, AW86937_UVLOCFG_MASK, 0u);
    for (unsigned i = 0; rc == 0 && i < 5u; ++i) {
        rc = wr8(dev, kAw8693xAnalogInit[i].reg, kAw8693xAnalogInit[i].val);
    }
    int lock_rc = wr8(dev, AW86937_REG_TMCFG, AW86937_TMCFG_LOCK);
    if (rc != 0) return rc;
    if (lock_rc != 0) return lock_rc;

    /* Enforce 8.5 V stock boost cap and leave AUTO_BST disabled until playback. */
    rc = enforce_boost_cap(dev);
    if (rc != 0) return rc;
    rc = rmw8(dev, AW86937_REG_PLAYCFG3, AW86937_PLAYCFG3_AUTO_BST_MASK, 0u);
    if (rc != 0) return rc;

    return 0;
}

int elden_aw86937_probe(EldenAw86937 *dev, const EldenAw86937Io *io, uint8_t addr, uint8_t channel)
{
    if (!dev || !io || !io->read8 || !io->write8 || !io->set_reset || !io->delay_us) return -22;
    memset(dev, 0, sizeof(*dev));
    dev->io = *io;
    dev->addr = addr;
    dev->channel = channel;

    /* 1. Hardware reset pulse (ACTIVE_LOW): assert >= 1 ms, release, wait >= 8 ms for I2C ready. */
    int rc = io->set_reset(io->ctx, channel, true);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }
    udelay(dev, 2000u);
    rc = io->set_reset(io->ctx, channel, false);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }
    udelay(dev, 10000u);

    /* 2. Bounded CHIPID probe (up to 3 attempts in case wake settles slowly). */
    uint16_t id = 0;
    rc = -19;
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        uint8_t idh = 0, idl = 0;
        int r1 = rd8(dev, AW86937_REG_CHIPIDH, &idh);
        int r2 = (r1 == 0) ? rd8(dev, AW86937_REG_CHIPIDL, &idl) : r1;
        if (r2 == 0) {
            id = (uint16_t)(((uint16_t)idh << 8) | (uint16_t)idl);
            if (id == AW86937_CHIP_ID) {
                rc = 0;
                break;
            }
            rc = -19;
        } else {
            rc = r2;
        }
        udelay(dev, 2000u);
    }
    dev->chip_id = id;
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }

    /* 3. Software reset + 3.5 ms settle, then re-verify CHIPID and read REVID. */
    rc = wr8(dev, AW86937_REG_RSTCFG, AW86937_RSTCFG_SOFTRST);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }
    udelay(dev, 3500u);

    uint8_t idh = 0, idl = 0, rev = 0;
    rc = rd8(dev, AW86937_REG_CHIPIDH, &idh);
    if (rc == 0) rc = rd8(dev, AW86937_REG_CHIPIDL, &idl);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }
    id = (uint16_t)(((uint16_t)idh << 8) | (uint16_t)idl);
    dev->chip_id = id;
    if (id != AW86937_CHIP_ID) {
        dev->last_error = -19;
        return -19;
    }
    if (rd8(dev, AW86937_REG_REVID, &rev) == 0) {
        dev->rev_id = rev;
    }

    /* 4. Apply safe AW86937 LRA configuration (8.5 V stock boost cap, F0 tracking, auto-brake, VBAT HW mode). */
    rc = aw86937_configure_defaults(dev);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }

    /* 5. Ensure parked in safe standby and inspect initial GLBRD5/SYSINT. */
    rc = elden_aw86937_stop(dev);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }
    rc = elden_aw86937_check_status(dev, NULL, NULL);
    if (rc != 0) {
        return rc;
    }

    dev->probed = true;
    dev->last_error = 0;
    return 0;
}

int elden_aw86937_go(EldenAw86937 *dev)
{
    int rc = wr8(dev, AW86937_REG_PLAYCFG4, AW86937_PLAYCFG4_GO);
    if (rc != 0) {
        dev->last_error = rc;
        (void)elden_aw86937_stop(dev);
    }
    return rc;
}

int elden_aw86937_cont_start(EldenAw86937 *dev, uint8_t drv_lvl)
{
    int rc = elden_aw86937_cont_arm(dev, drv_lvl);
    return (rc != 0) ? rc : elden_aw86937_go(dev);
}

int elden_aw86937_cont_arm(EldenAw86937 *dev, uint8_t drv_lvl)
{
    if (!dev || !dev->probed) return -19;
    if (dev->faulted) return -5;
    if (drv_lvl == 0u) return -22;
    if (drv_lvl > AW86937_CONT_DRV1_LVL_MAX) drv_lvl = AW86937_CONT_DRV1_LVL_MAX;

    /* Ensure clean standby and clear stale SYSINT before starting. */
    int rc = elden_aw86937_stop(dev);
    if (rc != 0) return rc;
    rc = elden_aw86937_check_status(dev, NULL, NULL);
    if (rc != 0) return rc;

    /* Re-assert 8.5 V stock boost cap + bypass-when-idle mode before arming CONT. */
    rc = enforce_boost_cap(dev);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }

    /* TB322FC AW8693X CONT playback sequence (haptic.ko aw8693x_cont_config + stock DT haptic_hv_l/r):
     *   PLAYCFG3[1:0]=2 (CONT), BIT(2)=1 (AUTO_BST)
     *   VBATCTRL BIT(6)=1
     *   CONTCFG6 = TRACK_EN(bit7, DT aw8693x_is_enabled_track_en) | drv1_lvl (DT cont_drv1_lvl 0x7f)
     *   CONTCFG7 = drv2_lvl  (sustain level; vendor derives it from cont_lra_vrms=1000 mV -> ~0x1d..0x1f)
     *   CONTCFG8 = 0x04 (DT cont_drv1_time), CONTCFG9 = 0xff (drv2_time)
     * The previous code wrote drv1_time (0x04) into CONTCFG7 = DRV2_LVL, so after the short DRV1 kick
     * the LRA was sustained at 4/127 (~3%) with F0 tracking off. GO is issued by elden_aw86937_go(). */
    rc = rmw8(dev, AW86937_REG_PLAYCFG3,
              AW86937_PLAYCFG3_PLAY_MODE_MASK | AW86937_PLAYCFG3_AUTO_BST_MASK,
              AW86937_PLAYCFG3_MODE_CONT | AW86937_PLAYCFG3_AUTO_BST_MASK);
    if (rc == 0) {
        rc = rmw8(dev, AW86937_REG_VBATCTRL,
                  AW86937_VBATCTRL_VBAT_MODE_MASK, AW86937_VBATCTRL_VBAT_MODE_HW);
    }
    if (rc == 0) {
        rc = wr8(dev, AW86937_REG_CONTCFG6,
                 (uint8_t)(AW86937_CONT_TRACK_DEFAULT | (drv_lvl & AW86937_CONTCFG6_DRV1_LVL_MASK)));
    }
    if (rc == 0) {
        uint8_t drv2 = (uint8_t)(drv_lvl >> AW86937_CONT_DRV2_SHIFT);
        if (drv2 == 0u) drv2 = 1u;
        rc = wr8(dev, AW86937_REG_CONTCFG7, drv2);
    }
    if (rc == 0) {
        rc = wr8(dev, AW86937_REG_CONTCFG8, AW86937_CONT_DRV1_TIME_DEFAULT);
    }
    if (rc == 0) {
        rc = wr8(dev, AW86937_REG_CONTCFG9, AW86937_CONT_CFG9_DEFAULT);
    }
    if (rc != 0) {
        dev->last_error = rc;
        (void)elden_aw86937_stop(dev);
        return rc;
    }
    return 0;
}

int elden_aw86937_play_cont_pulse(EldenAw86937 *dev, uint8_t drv_lvl, unsigned duration_ms)
{
    if (!dev || !dev->probed) return -19;
    if (duration_ms < AW86937_CONT_MIN_MS) duration_ms = AW86937_CONT_MIN_MS;
    if (duration_ms > AW86937_CONT_MAX_MS) duration_ms = AW86937_CONT_MAX_MS;

    int rc = elden_aw86937_cont_start(dev, drv_lvl);
    if (rc != 0) return rc;

    /* Poll faults in 5 ms slices across the pulse window; abort immediately on any fault. */
    unsigned remaining = duration_ms;
    while (remaining > 0u) {
        unsigned slice = (remaining > 5u) ? 5u : remaining;
        udelay(dev, slice * 1000u);
        remaining -= slice;
        rc = elden_aw86937_check_status(dev, NULL, NULL);
        if (rc != 0) {
            return rc; /* check_status already issued 2-step STOP on fault */
        }
    }

    rc = elden_aw86937_stop(dev);
    if (rc != 0) return rc;
    return elden_aw86937_check_status(dev, NULL, NULL);
}

int elden_aw86937_load_ram_waveform(EldenAw86937 *dev)
{
    if (!dev || !dev->probed) return -19;
    if (dev->faulted) return -5;

    int rc = elden_aw86937_stop(dev);
    if (rc != 0) return rc;

    /* Enable SRAM access (EN_RAMINIT = 1) and wait >= 1 ms per AW8693X requirement. */
    rc = rmw8(dev, AW86937_REG_SYSCTRL3,
              AW86937_SYSCTRL3_EN_RAMINIT_MASK, AW86937_SYSCTRL3_EN_RAMINIT_MASK);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }
    udelay(dev, 1500u);

    const uint8_t base_h = (uint8_t)(AW86937_RAM_BASE_ADDR >> 8);
    const uint8_t base_l = (uint8_t)(AW86937_RAM_BASE_ADDR & 0xffu);

    rc = wr8(dev, AW86937_REG_BASEADDRH, base_h);
    if (rc == 0) rc = wr8(dev, AW86937_REG_BASEADDRL, base_l);
    if (rc == 0) rc = wr8(dev, AW86937_REG_RAMADDRH, base_h);
    if (rc == 0) rc = wr8(dev, AW86937_REG_RAMADDRL, base_l);

    /* Write 146-byte inline header + waveform into SRAM via RAMDATA (0x42). */
    if (rc == 0) {
        rc = write_fifo(dev, AW86937_REG_RAMDATA, kInlineRamImage, sizeof(kInlineRamImage));
    }

    /* Full 146-byte readback verification from SRAM base 0x0800. */
    if (rc == 0) rc = wr8(dev, AW86937_REG_RAMADDRH, base_h);
    if (rc == 0) rc = wr8(dev, AW86937_REG_RAMADDRL, base_l);
    if (rc == 0) {
        uint8_t readback[16];
        size_t off = 0;
        while (off < sizeof(kInlineRamImage)) {
            size_t chunk = sizeof(kInlineRamImage) - off;
            if (chunk > sizeof(readback)) chunk = sizeof(readback);
            rc = read_fifo(dev, AW86937_REG_RAMDATA, readback, chunk);
            if (rc != 0) break;
            if (memcmp(readback, kInlineRamImage + off, chunk) != 0) {
                rc = -84; /* -EILSEQ: SRAM readback mismatch */
                break;
            }
            off += chunk;
        }
    }

    /* Always disable EN_RAMINIT regardless of write/verify outcome. */
    int dis_rc = rmw8(dev, AW86937_REG_SYSCTRL3, AW86937_SYSCTRL3_EN_RAMINIT_MASK, 0u);
    if (rc == 0 && dis_rc != 0) rc = dis_rc;
    if (rc != 0) {
        dev->ram_loaded = false;
        dev->last_error = rc;
        return rc;
    }

    dev->ram_loaded = true;
    dev->last_error = 0;
    return 0;
}

int elden_aw86937_ram_start(EldenAw86937 *dev, uint8_t gain, uint8_t loops)
{
    int rc = elden_aw86937_ram_arm(dev, gain, loops);
    return (rc != 0) ? rc : elden_aw86937_go(dev);
}

int elden_aw86937_ram_arm(EldenAw86937 *dev, uint8_t gain, uint8_t loops)
{
    if (!dev || !dev->probed || !dev->ram_loaded) return -19;
    if (dev->faulted) return -5;
    if (gain == 0u) return -22;
    if (gain > AW86937_RAM_GAIN_MAX) gain = AW86937_RAM_GAIN_MAX;
    if (loops > AW86937_RAM_LOOPS_MAX) loops = AW86937_RAM_LOOPS_MAX;

    int rc = elden_aw86937_stop(dev);
    if (rc != 0) return rc;
    rc = elden_aw86937_check_status(dev, NULL, NULL);
    if (rc != 0) return rc;

    /* Enforce 8.5 V stock boost cap + bypass-when-idle mode. */
    rc = enforce_boost_cap(dev);
    if (rc != 0) {
        dev->last_error = rc;
        return rc;
    }

    /* Select RAM mode + AUTO_BST (BIT 2 on AW8693X) + HW VBAT mode (BIT 6). */
    rc = rmw8(dev, AW86937_REG_PLAYCFG3,
              AW86937_PLAYCFG3_PLAY_MODE_MASK | AW86937_PLAYCFG3_AUTO_BST_MASK,
              AW86937_PLAYCFG3_MODE_RAM | AW86937_PLAYCFG3_AUTO_BST_MASK);
    if (rc == 0) {
        rc = rmw8(dev, AW86937_REG_VBATCTRL,
                  AW86937_VBATCTRL_VBAT_MODE_MASK, AW86937_VBATCTRL_VBAT_MODE_HW);
    }
    /* WAVSEQ1 = waveform #1, WAVSEQ2 = 0 (end), SEQ1LOOP = loops (bounded 0..7). */
    if (rc == 0) rc = rmw8(dev, AW86937_REG_WAVCFG1, AW86937_WAVCFG_SEQ_MASK, 1u);
    if (rc == 0) rc = rmw8(dev, AW86937_REG_WAVCFG2, AW86937_WAVCFG_SEQ_MASK, 0u);
    if (rc == 0) {
        rc = rmw8(dev, AW86937_REG_WAVCFG9, AW86937_WAVCFG9_SEQ1LOOP_MASK,
                  (uint8_t)(loops << AW86937_WAVCFG9_SEQ1LOOP_SHIFT));
    }
    if (rc == 0) rc = wr8(dev, AW86937_REG_PLAYCFG2, gain);

    if (rc != 0) {
        dev->last_error = rc;
        (void)elden_aw86937_stop(dev);
        return rc;
    }
    return 0;
}

int elden_aw86937_play_ram_click(EldenAw86937 *dev, uint8_t gain, uint8_t loops)
{
    if (!dev || !dev->probed || !dev->ram_loaded) return -19;
    if (loops > AW86937_RAM_LOOPS_MAX) loops = AW86937_RAM_LOOPS_MAX;

    int rc = elden_aw86937_ram_start(dev, gain, loops);
    if (rc != 0) return rc;

    /* 141 samples @ 24 kHz = 5.875 ms/cycle; allow up to (loops + 1) * 6 ms + 20 ms margin. */
    const unsigned max_polls = ((unsigned)(loops + 1u) * 6u + 20u) / 2u;
    for (unsigned i = 0; i < max_polls; ++i) {
        udelay(dev, 2000u);
        uint8_t glb = 0xffu, sint = 0u;
        rc = elden_aw86937_check_status(dev, &glb, &sint);
        if (rc != 0) return rc; /* Fault already triggered 2-step STOP */
        if ((sint & AW86937_SYSINT_DONEI) ||
            (glb & AW86937_GLBRD5_STATE_MASK) == AW86937_GLBRD5_STANDBY) {
            break;
        }
    }

    /* Always conclude with mandatory AW86937 2-step STOP + standby verify. */
    rc = elden_aw86937_stop(dev);
    if (rc != 0) return rc;
    return elden_aw86937_check_status(dev, NULL, NULL);
}

void elden_aw86937_hard_reset(EldenAw86937 *dev)
{
    if (!dev || !dev->io.set_reset) return;
    (void)dev->io.set_reset(dev->io.ctx, dev->channel, true);
    dev->probed = false;
    dev->ram_loaded = false;
}

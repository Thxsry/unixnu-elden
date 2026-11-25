/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Awinic AW88461 (PID 0x2308) stereo I2S amplifier core for Lenovo Legion Y700 Gen 4 (TB322FC).
 * Follows Linux sound/soc/codecs/aw88461.c register layout, power-up/PLL-lock/unmute-fade,
 * and click-free shutdown sequences verbatim. Pure freestanding C11, host-testable. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AW88461 register map (8-bit address, 16-bit big-endian data). */
#define AW88461_REG_ID          0x00u
#define AW88461_REG_SYSST       0x01u
#define AW88461_REG_SYSINTM     0x03u
#define AW88461_REG_SYSCTRL     0x04u
#define AW88461_REG_SYSCTRL2    0x05u
#define AW88461_REG_I2SCTRL1    0x06u
#define AW88461_REG_NGCTRL3     0x5eu

#define AW88461_CHIP_ID         0x2308u
#define AW88461_SOFT_RESET      0x55aau

/* SYSCTRL (0x04) bits. */
#define AW88461_PWDN            (1u << 0)
#define AW88461_AMPPD           (1u << 1)
#define AW88461_HMUTE           (1u << 8)
#define AW88461_TXEN            (1u << 13)
#define AW88461_ULS_HMUTE       (1u << 15)

/* SYSCTRL2 (0x05) attenuation mask (0 = 0 dB, 1023 = max mute). */
#define AW88461_VOLUME_MASK     0x03ffu

/* SYSST (0x01) status & fault bits. */
#define AW88461_PLL_LOCK        ((1u << 4) | (1u << 0))
#define AW88461_SWITCHING       (1u << 8)
#define AW88461_BOOST_READY     (1u << 9)
#define AW88461_FAULTS          ((1u << 14) | (1u << 11) | (1u << 5) | (1u << 3) | (1u << 1))

/* NGCTRL3 (0x5e). */
#define AW88461_NOISE_GATE      (1u << 0)

/* TB322FC I2C addresses (on i2c9 = QUPv3 Wrap2 SE1). */
#define ELDEN_AW88461_LEFT_ADDR  0x34u
#define ELDEN_AW88461_RIGHT_ADDR 0x37u

typedef struct {
    void *ctx;
    int (*read16)(void *ctx, uint8_t addr, uint8_t reg, uint16_t *val);
    int (*write16)(void *ctx, uint8_t addr, uint8_t reg, uint16_t val);
    /* assert_reset=true drives ACTIVE_LOW reset pin LOW (in reset); false releases HIGH. */
    int (*set_reset)(void *ctx, uint8_t channel, bool assert_reset);
    void (*delay_us)(void *ctx, unsigned us);
} EldenAwIo;

typedef struct {
    EldenAwIo io;
    uint8_t addr;
    uint8_t channel;          /* 0 = Left (0x34), 1 = Right (0x37) */
    uint16_t chip_id;
    uint16_t profile_txen;
    uint16_t profile_volume;
    uint16_t volume;          /* 0..1023 (1023 = loudest / profile_volume) */
    uint16_t last_sysst;
    uint16_t last_i2sctrl1;
    uint16_t last_sysctrl;
    bool loaded;
    bool powered;
    bool faulted;
    int last_error;
} EldenAwAmp;

/* Hardware-reset amp, verify Chip ID 0x2308, soft-reset, load 74-reg Music profile (held powered down & muted),
 * program 48 kHz / 16-bit / 2ch I2SCTRL1, and read back key control registers. */
int elden_aw88461_probe_and_load(EldenAwAmp *amp, const EldenAwIo *io, uint8_t addr, uint8_t channel);

/* Power up amp after SECONDARY_MI2S_RX BE graph has started: clear PWDN -> poll PLL lock -> clear AMPPD ->
 * poll boost/switching ready -> fault check -> restore TXEN & unmute -> smooth volume fade.
 * volume: 0..1023 (1023 = full profile volume; 768 ≈ -32 dB safe bring-up default). */
int elden_aw88461_start(EldenAwAmp *amp, uint16_t volume);

/* Click-free shutdown: ULS_HMUTE -> fade to 1023 -> HMUTE -> 10 ms -> clear TXEN -> 1 ms -> AMPPD|PWDN. */
int elden_aw88461_stop(EldenAwAmp *amp);

/* Live volume update (0..1023). */
int elden_aw88461_set_volume(EldenAwAmp *amp, uint16_t volume);

/* Immediate fault-safe hardware reset. */
void elden_aw88461_hard_reset(EldenAwAmp *amp);

#ifdef __cplusplus
}
#endif

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (SM8750P) speaker platform hardware layer:
 *   - I2C9 (QUPv3 Wrap2 SE1 @ 0x00884000, GPIO 4/5 qup2_se1) reusing linked _geni_i2c_* core
 *   - GCC 0x52010 vote BIT(5) + wrap2 common 0x0f serialized via sm8750_gcc_vote_owner
 *   - AW88461 reset GPIOs 120 (Left 0x34) & 128 (Right 0x37), ACTIVE LOW
 *   - Secondary MI2S SD1 pins: GPIO 121 (SCK), 123 (WS), 124 (SD1), func 1, 8 mA, bias-disable
 *   - APPS SMMU (0x15000000) bypass mapping of audio SIDs 0x1001/1041/1061/1081 onto free SMR slots >= 9
 *     pointing at inherited UFS bypass bank CB0 (zero bank register writes; preserves boot 0..7 & Wi-Fi 8). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "GeniI2c.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Physical MMIO windows (verified from sm8750-lenovo-elden.dts, gcc-sm8750.c, pinctrl-sm8750.c). */
#define ELDEN_AUD_GCC_PA         0x00100000ULL
#define ELDEN_AUD_GCC_BYTES      0x60000u
#define ELDEN_AUD_SE_PA          0x00884000ULL /* QUPv3 Wrap2 SE1 (i2c9) */
#define ELDEN_AUD_SE_BYTES       0x4000u
#define ELDEN_AUD_TLMM_PA        0x0f100000ULL
#define ELDEN_AUD_GPIO_STRIDE    0x1000u
#define ELDEN_AUD_SMMU_PA        0x15000000ULL
#define ELDEN_AUD_SMMU_BYTES     0x100000u

/* GCC Wrap2 SE1 (i2c9) registers. */
#define ELDEN_AUD_GCC_VOTE       0x52010u
#define ELDEN_AUD_GCC_COMMON     0x0fu
#define ELDEN_AUD_GCC_SE1_VOTE   (1u << 5)
#define ELDEN_AUD_GCC_SIBLINGS   (((0x7fu << 4) | (1u << 17) | (1u << 27) | (1u << 28)) & ~ELDEN_AUD_GCC_SE1_VOTE)
#define ELDEN_AUD_GCC_HALT_MAHB  0x23298u
#define ELDEN_AUD_GCC_HALT_SAHB  0x2329cu
#define ELDEN_AUD_GCC_HALT_CORE  0x232a0u
#define ELDEN_AUD_GCC_HALT_C2X   0x232b4u
#define ELDEN_AUD_GCC_HALT_S1    0x1e140u
#define ELDEN_AUD_GCC_RCG_CMD    0x1e150u
#define ELDEN_AUD_GCC_RCG_CFG    0x1e154u
#define ELDEN_AUD_GCC_OWNER_TAG  0x41554439u /* 'AUD9' */

/* GENI extra setup registers (for cold SE1 not touched by ABL). */
#define ELDEN_GENI_FORCE_DEFAULT   0x20u
#define ELDEN_GENI_OUTPUT_CTRL     0x24u
#define ELDEN_GENI_CGC_CTRL        0x28u
#define ELDEN_GENI_STATUS          0x40u
#define ELDEN_GENI_CLK_SEL         0x7cu
#define ELDEN_GENI_GSI_EVENT_EN    0xe18u
#define ELDEN_GENI_DMA_GENERAL_CFG 0xe30u
/* 400 kHz from 19.2 MHz XO (upstream i2c-qcom-geni.c: div=2, high=5, low=11, cycle=22). */
#define ELDEN_GENI_I2C_CLK_CFG     ((2u << 4) | 1u)
#define ELDEN_GENI_I2C_SCL_400K    ((5u << 20) | (11u << 10) | 22u)

/* TB322FC TLMM GPIO numbers. */
#define ELDEN_AUD_GPIO_SDA       4u
#define ELDEN_AUD_GPIO_SCL       5u
#define ELDEN_AUD_GPIO_RST_L     120u
#define ELDEN_AUD_GPIO_RST_R     128u
#define ELDEN_AUD_GPIO_MI2S_SCK  121u
#define ELDEN_AUD_GPIO_MI2S_WS   123u
#define ELDEN_AUD_GPIO_MI2S_SD1  124u

/* TLMM CFG/IO bit layout (pinctrl-sm8750.c). */
#define ELDEN_TLMM_PULL_NONE     0u
#define ELDEN_TLMM_PULL_DOWN     1u
#define ELDEN_TLMM_PULL_UP       3u
#define ELDEN_TLMM_FUNC_SHIFT    2u
#define ELDEN_TLMM_DRIVE_SHIFT   6u
#define ELDEN_TLMM_OE            (1u << 9)
#define ELDEN_TLMM_EGPIO_PRESENT (1u << 11)
#define ELDEN_TLMM_EGPIO_ENABLE  (1u << 12)
#define ELDEN_TLMM_I2C_PULL      (1u << 13)
#define ELDEN_TLMM_OWNED_MASK    0x3fffu
#define ELDEN_TLMM_IO_OUT        (1u << 1)

/* APPS SMMU bypass constants. */
#define ELDEN_AUD_SMMU_UFS_SID   0x0060u
#define ELDEN_AUD_SMMU_GROUPS    128u
#define ELDEN_AUD_SMMU_MIN_SLOT  9u      /* Never touch boot 0..7 or Wi-Fi slot 8! */
#define ELDEN_AUD_SID_COUNT      4u
#define ELDEN_AUD_PRIMARY_SID    0x1001u

enum EldenAudWin {
    EldenAudWinGcc = 0,
    EldenAudWinSe = 1,
    EldenAudWinSmmu = 2,
    EldenAudWinPinSda = 3,
    EldenAudWinPinScl = 4,
    EldenAudWinPinRstL = 5,
    EldenAudWinPinRstR = 6,
    EldenAudWinPinSck = 7,
    EldenAudWinPinWs = 8,
    EldenAudWinPinSd1 = 9,
    EldenAudWinCount = 10,
};

typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, enum EldenAudWin win, uint32_t off);
    void (*write32)(void *ctx, enum EldenAudWin win, uint32_t off, uint32_t val);
    void (*delay_us)(void *ctx, unsigned us);
    int (*gcc_lock)(void *ctx, bool acquire);
} EldenAudHwIo;

typedef struct {
    EldenAudHwIo io;
    GeniI2c geni;
    uint32_t added_votes;
    bool clocks_on;
    bool se_ready;
    uint32_t se_fw;
    uint32_t se_config;
    uint32_t transfers;
    uint32_t failures;
    uint32_t last_geni_err;
    uint32_t last_geni_status;
    uint32_t smmu_bank;
    uint32_t smmu_slots[ELDEN_AUD_SID_COUNT];
    bool smmu_reused[ELDEN_AUD_SID_COUNT];
    bool smmu_mapped;
} EldenAudHw;

/* Bring up I2C9 GCC clocks, TLMM pins (GPIO 4/5), and GENI SE1 I2C FIFO engine. */
int elden_aud_hw_i2c_init(EldenAudHw *hw, const EldenAudHwIo *io);

/* Release GCC clock votes cleanly (preserving wrap2 common bits if any sibling SE is active). */
int elden_aud_hw_i2c_release(EldenAudHw *hw);

/* Suspend / resume I2C9 GCC Wrap2 SE1 clocks when speaker playback is idle so Audio holds
 * 0 QUP2 votes during standby (unblocking BT Wrap2 common drop -> CXSD/AOSD). */
int elden_aud_hw_i2c_suspend(EldenAudHw *hw);
int elden_aud_hw_i2c_resume(EldenAudHw *hw);

/* Configure reset pin (channel 0=GPIO120, 1=GPIO128) as ACTIVE_LOW output and drive reset state. */
int elden_aud_hw_set_reset(EldenAudHw *hw, uint8_t channel, bool assert_reset);

/* Configure Secondary MI2S SD1 pins (GPIO 121/123/124) active (func 1, 8 mA, no pull) or sleep (func 0, input PD). */
int elden_aud_hw_set_mi2s_pins(EldenAudHw *hw, bool active);

/* 16-bit big-endian AW88461 register read/write over I2C9 using linked _geni_i2c_* core. */
int elden_aud_hw_i2c_read16(EldenAudHw *hw, uint8_t addr, uint8_t reg, uint16_t *val);
int elden_aud_hw_i2c_write16(EldenAudHw *hw, uint8_t addr, uint8_t reg, uint16_t val);

/* Plan and install APPS SMMU bypass routes for all 4 audio SIDs (0x1001, 0x1041, 0x1061, 0x1081)
 * onto free SMR slots >= 9 targeting UFS's bypass bank CB0 (zero bank writes). */
int elden_aud_hw_smmu_map_audio(EldenAudHw *hw, uint64_t dma_pa, uint64_t dma_bytes);

#ifdef __cplusplus
}
#endif

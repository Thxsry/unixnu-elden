/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (SM8750P) Dual X-Axis Haptics platform hardware layer:
 *   - I2C6 (QUPv3 Wrap1 SE6 @ 0x00a98000, size 0x4000, GPIO 56 SDA / GPIO 57 SCL func 1 qup1_se6)
 *     reusing already-linked _geni_i2c_* core in poll mode (GIC SPI 363 stays masked).
 *   - GCC 0x52008 vote BIT(28) (wrap1_s6) + Wrap1 common BIT(18..21) serialized via shared weak
 *     sm8750_gcc_vote_owner (owner tag 'HAPT' 0x48415054) so PCIe0 (0x7f) & Touch SPI4 (BIT 26)
 *     never race; common bits 18..21 are NEVER dropped while any Wrap1 sibling (S0..S5 or S7) is active.
 *   - AW86937 reset GPIOs: TLMM GPIO 127 (Left 0x5A) & TLMM GPIO 119 (Right 0x5B), ACTIVE_LOW. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "GeniI2c.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Physical MMIO windows (verified from sm8750.dtsi, sm8750-lenovo-elden.dts, gcc-sm8750.c, pinctrl-sm8750.c). */
#define ELDEN_HAPT_GCC_PA               0x00100000ULL
#define ELDEN_HAPT_GCC_BYTES            0x60000u
#define ELDEN_HAPT_SE_PA                0x00a98000ULL /* QUPv3 Wrap1 SE6 (i2c6) */
#define ELDEN_HAPT_SE_BYTES             0x4000u
#define ELDEN_HAPT_TLMM_PA              0x0f100000ULL
#define ELDEN_HAPT_GPIO_STRIDE          0x1000u

/* GCC Wrap1 SE6 (i2c6) registers (verified from kernel-h0cheung gcc-sm8750.c). */
#define ELDEN_HAPT_GCC_VOTE             0x52008u      /* Shared with PCIe0 (0x7f) + Touch SPI4 (BIT 26) */
#define ELDEN_HAPT_GCC_VOTE_S7_REG      0x52010u      /* Wrap1 S7 vote lives on 0x52010 BIT(16) */
#define ELDEN_HAPT_GCC_WRAP1_S7_BIT     (1u << 16)
#define ELDEN_HAPT_GCC_WRAP1_COMMON     ((1u << 18) | (1u << 19) | (1u << 20) | (1u << 21))
#define ELDEN_HAPT_GCC_SE6_VOTE         (1u << 28)
/* Wrap1 sibling SE vote bits on GCC+0x52008: S0..S5 = bits 22..27 (Touch SPI4 = BIT(26)). */
#define ELDEN_HAPT_GCC_WRAP1_SIBLINGS   (0x3fu << 22)
#define ELDEN_HAPT_GCC_HALT_MAHB        0x23140u      /* hwcg_bit = 1 */
#define ELDEN_HAPT_GCC_HALT_SAHB        0x23144u      /* hwcg_bit = 1 */
#define ELDEN_HAPT_GCC_HALT_CORE        0x23148u
#define ELDEN_HAPT_GCC_HALT_C2X         0x2315cu
#define ELDEN_HAPT_GCC_HALT_S6          0x18644u
#define ELDEN_HAPT_GCC_RCG_CMD          0x18654u      /* gcc_qupv3_wrap1_s6_clk_src */
#define ELDEN_HAPT_GCC_RCG_CFG          0x18658u
#define ELDEN_HAPT_GCC_OWNER_TAG        0x48415054u   /* 'HAPT' */

/* GENI extra setup registers (for cold SE6 not initialized by ABL). */
#define ELDEN_HAPT_GENI_FORCE_DEFAULT   0x20u
#define ELDEN_HAPT_GENI_OUTPUT_CTRL     0x24u
#define ELDEN_HAPT_GENI_CGC_CTRL        0x28u
#define ELDEN_HAPT_GENI_STATUS          0x40u
#define ELDEN_HAPT_GENI_CLK_SEL         0x7cu
#define ELDEN_HAPT_GENI_GSI_EVENT_EN    0xe18u
#define ELDEN_HAPT_GENI_DMA_GENERAL_CFG 0xe30u
/* 400 kHz from 19.2 MHz XO (upstream i2c-qcom-geni.c: div=2, high=5, low=11, cycle=22). */
#define ELDEN_HAPT_GENI_I2C_CLK_CFG     ((2u << 4) | 1u)
#define ELDEN_HAPT_GENI_I2C_SCL_400K    ((5u << 20) | (11u << 10) | 22u)

/* TB322FC TLMM GPIO numbers (verified from sm8750.dtsi, pinctrl-sm8750.c, sm8750-lenovo-elden.dts). */
#define ELDEN_HAPT_GPIO_SDA             56u           /* func 1 = qup1_se6 */
#define ELDEN_HAPT_GPIO_SCL             57u           /* func 1 = qup1_se6 */
#define ELDEN_HAPT_GPIO_RST_L           127u          /* Left 0x5A reset, ACTIVE_LOW */
#define ELDEN_HAPT_GPIO_RST_R           119u          /* Right 0x5B reset, ACTIVE_LOW */

/* TLMM CFG/IO bit layout (pinctrl-sm8750.c). */
#define ELDEN_HAPT_TLMM_PULL_NONE       0u
#define ELDEN_HAPT_TLMM_PULL_DOWN       1u
#define ELDEN_HAPT_TLMM_PULL_UP         3u
#define ELDEN_HAPT_TLMM_FUNC_SHIFT      2u
#define ELDEN_HAPT_TLMM_DRIVE_SHIFT     6u
#define ELDEN_HAPT_TLMM_OE              (1u << 9)
#define ELDEN_HAPT_TLMM_EGPIO_PRESENT   (1u << 11)
#define ELDEN_HAPT_TLMM_EGPIO_ENABLE    (1u << 12)
#define ELDEN_HAPT_TLMM_I2C_PULL        (1u << 13)
#define ELDEN_HAPT_TLMM_OWNED_MASK      0x3fffu
#define ELDEN_HAPT_TLMM_IO_OUT          (1u << 1)

enum EldenHaptWin {
    EldenHaptWinGcc = 0,
    EldenHaptWinSe = 1,
    EldenHaptWinPinSda = 2,
    EldenHaptWinPinScl = 3,
    EldenHaptWinPinRstL = 4,
    EldenHaptWinPinRstR = 5,
    EldenHaptWinCount = 6,
};

typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, enum EldenHaptWin win, uint32_t off);
    void (*write32)(void *ctx, enum EldenHaptWin win, uint32_t off, uint32_t val);
    void (*delay_us)(void *ctx, unsigned us);
    int (*gcc_lock)(void *ctx, bool acquire);
} EldenHaptHwIo;

typedef struct {
    EldenHaptHwIo io;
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
} EldenHaptHw;

/* Bring up I2C6 GCC Wrap1 SE6 clocks (serialized via gcc_lock), TLMM GPIO 56/57, and GENI SE6 engine. */
int elden_hapt_hw_i2c_init(EldenHaptHw *hw, const EldenHaptHwIo *io);

/* Release GCC clock votes cleanly (NEVER drops Wrap1 common bits while Touch/siblings are active). */
int elden_hapt_hw_i2c_release(EldenHaptHw *hw);

/* Configure reset pin (channel 0 = GPIO 127 Left, 1 = GPIO 119 Right) as ACTIVE_LOW output. */
int elden_hapt_hw_set_reset(EldenHaptHw *hw, uint8_t channel, bool assert_reset);

/* Safe I2C6 8-bit register & chunked FIFO burst read/write (strictly bounded polls + abort on error). */
int elden_hapt_hw_i2c_read8(EldenHaptHw *hw, uint8_t addr, uint8_t reg, uint8_t *val);
int elden_hapt_hw_i2c_write8(EldenHaptHw *hw, uint8_t addr, uint8_t reg, uint8_t val);
int elden_hapt_hw_i2c_read_burst(EldenHaptHw *hw, uint8_t addr, uint8_t reg, uint8_t *buf, size_t len);
int elden_hapt_hw_i2c_write_burst(EldenHaptHw *hw, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t len);

#ifdef __cplusplus
}
#endif

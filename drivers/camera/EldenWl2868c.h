/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure hardware-abstracted C11 driver for Willsemi WL2868C 7-LDO Camera PMIC.
 *
 * TB322FC (elden / SM8750P) verified hardware facts:
 *   - Bus: I2C10 (QUPv3 Wrap2 SE2 @ 0x00888000, shared w/ AW99706 @ 0x76, bias @ 0x3e)
 *   - 7-bit I2C address: 0x2f
 *   - Reset GPIO: TLMM GPIO 126 (ACTIVE_LOW)
 *   - Register map (verified from upstream wl2868c-v12-20261117 & sm8750-lenovo-elden.dts):
 *       0x00       DEVICE_ID      = 0x82
 *       0x03..0x09 LDO1..7 VOUT   (8 mV step)
 *       0x0a..0x0d LDO1..7 SEQ    (4-bit sequencer slots; cleared to 0 so 0x0e owns enable)
 *       0x0e       LDO_ENABLE     BIT(7) SYS_EN | BIT(0..6) LDO1..7
 *   - Voltage encoding (8 mV step, rounded down so ceiling is never exceeded):
 *       LDO1..2 (DVDD):      0.496 V .. 1.504 V safe ceiling (7-bit selector, base 496000 uV)
 *       LDO3..7 (AVDD/IOVDD): 1.504 V .. 3.544 V (8-bit selector, base 1504000 uV)
 *   - Safety invariants:
 *       1. Out-of-range voltages are rejected (-ERANGE = -34); I2C is never written on violation.
 *       2. 0x0e is always written as a full mask (SYS_EN | tracked_mask, or 0x00 when empty)
 *          so firmware-preset LDO bits with SYS_EN=0 can never inadvertently power unrequested rails.
 *       3. Per-LDO reference counts protect shared rails (LDO7 1.800 V DOVDD shared by rear
 *          S5KJNS, front GC08A8, and rear GT9764 VCM).
 *       4. Tracked software state commits only after the I2C write succeeds. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_WL2868C_I2C_ADDR          0x2fu
#define ELDEN_WL2868C_RESET_GPIO        126u

/* Register map. */
#define ELDEN_WL2868C_REG_DEVICE_ID     0x00u
#define ELDEN_WL2868C_DEVICE_ID_VALUE   0x82u
#define ELDEN_WL2868C_REG_LDO1_VOUT     0x03u
#define ELDEN_WL2868C_REG_LDO2_VOUT     0x04u
#define ELDEN_WL2868C_REG_LDO3_VOUT     0x05u
#define ELDEN_WL2868C_REG_LDO4_VOUT     0x06u
#define ELDEN_WL2868C_REG_LDO5_VOUT     0x07u
#define ELDEN_WL2868C_REG_LDO6_VOUT     0x08u
#define ELDEN_WL2868C_REG_LDO7_VOUT     0x09u
#define ELDEN_WL2868C_REG_LDO_SEQ0      0x0au
#define ELDEN_WL2868C_REG_LDO_SEQ1      0x0bu
#define ELDEN_WL2868C_REG_LDO_SEQ2      0x0cu
#define ELDEN_WL2868C_REG_LDO_SEQ3      0x0du
#define ELDEN_WL2868C_LDO_SEQ_COUNT     4u
#define ELDEN_WL2868C_REG_LDO_ENABLE    0x0eu
#define ELDEN_WL2868C_MAX_REG           0x25u

/* LDO_ENABLE (0x0e) bits. */
#define ELDEN_WL2868C_SYS_EN            (1u << 7)
#define ELDEN_WL2868C_LDO_MASK          0x7fu

/* Timing constants (microseconds, from upstream wl2868c-v12). */
#define ELDEN_WL2868C_RESET_RELEASE_US  1000u
#define ELDEN_WL2868C_STARTUP_US        1000u
#define ELDEN_WL2868C_ENABLE_RAMP_US    150u

/* Voltage geometry (microvolts). */
#define ELDEN_WL2868C_STEP_UV           8000u
#define ELDEN_WL2868C_DVDD_MIN_UV       496000u
#define ELDEN_WL2868C_DVDD_MAX_UV       1504000u  /* Safe DVDD cap (code 126 <= 7-bit max 127) */
#define ELDEN_WL2868C_AVDD_MIN_UV       1504000u
#define ELDEN_WL2868C_AVDD_MAX_UV       3544000u  /* 8-bit max code 255: 1504000 + 255*8000 */

/* TB322FC DTS nominal voltages (sm8750-lenovo-elden.dts). */
#define ELDEN_WL2868C_TB322FC_LDO1_UV   1128000u  /* Rear S5KJNS DVDD (code 79 = 0x4f) */
#define ELDEN_WL2868C_TB322FC_LDO2_UV   1288000u  /* Front GC08A8 DVDD (code 99 = 0x63) */
#define ELDEN_WL2868C_TB322FC_LDO3_UV   2816000u  /* Front GC08A8 AVDD (code 164 = 0xa4) */
#define ELDEN_WL2868C_TB322FC_LDO4_UV   2824000u  /* Rear S5KJNS AVDD (code 165 = 0xa5) */
#define ELDEN_WL2868C_TB322FC_LDO5_UV   2808000u  /* Rear GT9764 VCM VDD (code 163 = 0xa3) */
#define ELDEN_WL2868C_TB322FC_LDO7_UV   1800000u  /* Shared DOVDD/VDDIO (code 37 = 0x25) */

enum EldenWl2868cLdo {
    EldenWl2868cLdo1 = 0,
    EldenWl2868cLdo2 = 1,
    EldenWl2868cLdo3 = 2,
    EldenWl2868cLdo4 = 3,
    EldenWl2868cLdo5 = 4,
    EldenWl2868cLdo6 = 5,
    EldenWl2868cLdo7 = 6,
    EldenWl2868cLdoCount = 7,
};

typedef struct {
    void *ctx;
    int (*read8)(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val);
    int (*write8)(void *ctx, uint8_t addr, uint8_t reg, uint8_t val);
    /* Optional: assert_reset=true drives RST_N LOW; false releases RST_N HIGH. */
    int (*set_reset)(void *ctx, bool assert_reset);
    void (*delay_us)(void *ctx, unsigned us);
} EldenWl2868cIo;

typedef struct {
    uint32_t min_uv;
    uint32_t max_uv;
    bool allowed;
} EldenWl2868cRailLimit;

typedef struct {
    EldenWl2868cIo io;
    uint8_t addr;
    uint8_t chip_id;
    uint8_t enabled_mask;       /* Bits 0..6 for LDO1..7 currently enabled */
    uint8_t inherited_mask;     /* Firmware-enabled bits seeded if SYS_EN was set at probe */
    uint8_t refcnt[EldenWl2868cLdoCount];
    uint32_t set_uv[EldenWl2868cLdoCount];
    EldenWl2868cRailLimit limits[EldenWl2868cLdoCount];
    bool initialized;
    bool reset_released;
} EldenWl2868c;

/* Pure math helpers: convert between microvolts and VOUT register code with strict bounds. */
int elden_wl2868c_uv_to_code(enum EldenWl2868cLdo ldo, uint32_t uv, uint8_t *code_out);
int elden_wl2868c_code_to_uv(enum EldenWl2868cLdo ldo, uint8_t code, uint32_t *uv_out);

/* Returns hardware-safe clamped microvolts aligned down to an 8 mV step (or 0 if disallowed). */
uint32_t elden_wl2868c_clamp_uv(const EldenWl2868c *dev, enum EldenWl2868cLdo ldo, uint32_t uv);

/* Probe & initialize WL2868C: optional RST_N sequence, verify chip ID == 0x82,
 * clear sequencer registers 0x0a..0x0d to 0, seed enabled_mask only if SYS_EN is set.
 * If check_id_only is true, performs read-only ID verification (after reset release if provided)
 * without mutating sequencer or enable registers. */
int elden_wl2868c_init(EldenWl2868c *dev, const EldenWl2868cIo *io, uint8_t addr, bool check_id_only);

/* Narrow (never widen) the per-LDO safe voltage envelope for a board/sensor rail. */
int elden_wl2868c_set_rail_limit(EldenWl2868c *dev, enum EldenWl2868cLdo ldo,
                                 uint32_t min_uv, uint32_t max_uv, bool allowed);

/* Apply strict TB322FC (elden) per-LDO safety ceilings (disables unwired LDO6). */
void elden_wl2868c_apply_tb322fc_limits(EldenWl2868c *dev);

/* Set LDO voltage (uV), enforcing hardware & rail limits, verifying readback.
 * Returns -ERANGE (-34) if out of bounds or disallowed without touching I2C. */
int elden_wl2868c_set_voltage_uv(EldenWl2868c *dev, enum EldenWl2868cLdo ldo, uint32_t uv);

/* Read back current programmed LDO voltage in uV from hardware register. */
int elden_wl2868c_get_voltage_uv(const EldenWl2868c *dev, enum EldenWl2868cLdo ldo, uint32_t *uv_out);

/* Reference-counted LDO enable/disable with full-register 0x0e writes & readback check. */
int elden_wl2868c_enable(EldenWl2868c *dev, enum EldenWl2868cLdo ldo);
int elden_wl2868c_disable(EldenWl2868c *dev, enum EldenWl2868cLdo ldo);

/* Convenience atomic helper: program safe voltage then acquire reference-counted enable. */
int elden_wl2868c_configure_and_enable(EldenWl2868c *dev, enum EldenWl2868cLdo ldo, uint32_t uv);

/* Query live hardware enable state (requires both SYS_EN and LDOx bit set in reg 0x0e). */
int elden_wl2868c_is_enabled(const EldenWl2868c *dev, enum EldenWl2868cLdo ldo, bool *enabled_out);

/* Cleanly turn off all LDOs (reg 0x0e = 0x00), clear all refcounts, and optionally assert RST_N. */
int elden_wl2868c_shutdown_all(EldenWl2868c *dev, bool assert_reset);

#ifdef __cplusplus
}
#endif

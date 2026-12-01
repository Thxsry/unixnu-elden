/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11 Giantec GT9764 ("giantec,gt9764") Rear VCM Autofocus Actuator Driver
 * for Lenovo Legion Y700 Gen 4 (TB322FC / elden / SM8750P).
 *
 * Verified hardware inventory (sm8750-lenovo-elden.dts + drivers/media/i2c/gt9764.c):
 *   - Bus:        CCI0 (0x0ac7b000) Master 0 (cci0_i2c0, 400 kHz), 7-bit I2C addr 0x0c
 *   - Power:      VDDIO = WL2868C LDO7 (1.800 V, shared refcounted w/ S5KJNS & GC08A8)
 *                 VDD   = WL2868C LDO5 (2.808 V, dedicated rear actuator supply)
 *   - Registers:  0x00 IC_INFO       (read-only, 0xF2 typical on GT9764)
 *                 0x01 IC_VERSION    (read-only)
 *                 0x02 CONTROL       (BIT(0) = PD power-down, BIT(1) = RING/AAC enable)
 *                 0x03 VCM_MSB       (bits [1:0] = position[9:8])
 *                 0x04 VCM_LSB       (bits [7:0] = position[7:0])
 *                 0x05 STATUS        (BIT(0) = BUSY, BIT(1) = EN_BUSY)
 *                 0x06 AAC_MODE      (TB322FC DTS giantec,aac-mode   = 0x40)
 *                 0x07 AAC_TIMING    (TB322FC DTS giantec,aac-timing = 0x7c)
 *   - DAC range:  10-bit unsigned [0 .. 1023], initial neutral position = 512
 *   - Timing:     10 ms post-power-on settle, 100 us inter-init-write delay,
 *                 7000 us settling-time-us per move, 100 ms AN971 minimum power-off cooldown.
 *   - Safety:     Soft-landing ramp steps the lens smoothly down to 0 before asserting PD (0x01)
 *                 and disabling LDO5/LDO7 to avoid voice-coil mechanical slam/click.
 *
 * Zero FP/SIMD instructions, zero dynamic memory allocations, zero __DATA_rw globals. */
#pragma once

#include "EldenCamCci.h"
#include "EldenWl2868c.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* TB322FC verified DTS constants (sm8750-lenovo-elden.dts: rear_lens: lens@c). */
#define ELDEN_GT9764_CCI_INDEX              0u
#define ELDEN_GT9764_CCI_MASTER             0u
#define ELDEN_GT9764_I2C_ADDR               0x0cu
#define ELDEN_GT9764_TB322FC_AAC_MODE       0x40u
#define ELDEN_GT9764_TB322FC_AAC_TIMING     0x7cu
#define ELDEN_GT9764_TB322FC_SETTLE_US      7000u

/* GT9764 8-bit register map. */
#define ELDEN_GT9764_REG_IC_INFO            0x00u
#define ELDEN_GT9764_REG_IC_VERSION         0x01u
#define ELDEN_GT9764_REG_CONTROL            0x02u
#define ELDEN_GT9764_REG_POSITION_MSB       0x03u
#define ELDEN_GT9764_REG_POSITION_LSB       0x04u
#define ELDEN_GT9764_REG_STATUS             0x05u
#define ELDEN_GT9764_REG_AAC_MODE           0x06u
#define ELDEN_GT9764_REG_AAC_TIMING         0x07u

/* CONTROL (0x02) bits. */
#define ELDEN_GT9764_CTRL_PD                (1u << 0) /* Power-down mode */
#define ELDEN_GT9764_CTRL_RING_EN           (1u << 1) /* Enable AAC ringing control */

/* STATUS (0x05) bits. */
#define ELDEN_GT9764_STATUS_BUSY            (1u << 0)

/* Position DAC geometry & timing constants. */
#define ELDEN_GT9764_POS_MIN                0u
#define ELDEN_GT9764_POS_MAX                1023u
#define ELDEN_GT9764_POS_INIT               512u
#define ELDEN_GT9764_POWER_ON_DELAY_US      10000u   /* 10 ms after VDDIO + VDD enable */
#define ELDEN_GT9764_INIT_WRITE_DELAY_US    100u     /* 100 us between init register writes */
#define ELDEN_GT9764_PD_DELAY_US            1000u    /* 1 ms after PD bit before cutting VDD */
#define ELDEN_GT9764_AN971_OFF_COOLDOWN_US  100000u  /* AN971 >= 100 ms off before next power-up */
#define ELDEN_GT9764_DEFAULT_SOFT_STEP      64u      /* Max DAC codes per soft-landing ramp step */
#define ELDEN_GT9764_MAX_SOFT_STEPS         32u      /* Bounded upper limit on ramp iterations */

typedef struct {
    uint8_t  cci_master;
    uint8_t  i2c_addr;              /* 7-bit address (0x0c) */
    uint8_t  aac_mode;              /* Register 0x06 (TB322FC: 0x40) */
    uint8_t  aac_timing;            /* Register 0x07 (TB322FC: 0x7c) */
    uint32_t settling_time_us;      /* Module damping settle time (TB322FC: 7000 us) */
    uint16_t init_position;         /* Initial neutral lens code (default 512) */
    uint16_t soft_land_step;        /* Step size for power-off soft landing (default 64, 0=default) */
    uint32_t soft_land_step_us;     /* Delay per soft-landing step (0 => use settling_time_us) */
    uint32_t off_cooldown_us;       /* Post-power-off cooldown (default 100000 us per AN971) */
    enum EldenWl2868cLdo vddio_ldo; /* LDO7 (1.800 V) */
    uint32_t vddio_uv;
    enum EldenWl2868cLdo vdd_ldo;   /* LDO5 (2.808 V) */
    uint32_t vdd_uv;
} EldenGt9764Config;

typedef struct {
    void *ctx;
    /* Write 1 byte to 8-bit register reg8 at 7-bit addr7. */
    int (*write_reg8)(void *ctx, uint8_t addr7, uint8_t reg8, uint8_t val);
    /* Burst-write 16-bit big-endian value to consecutive regs [reg8, reg8+1]. */
    int (*write_reg16be)(void *ctx, uint8_t addr7, uint8_t reg8, uint16_t val);
    /* Optional: read 1 byte from 8-bit register reg8 (NULL if unused). */
    int (*read_reg8)(void *ctx, uint8_t addr7, uint8_t reg8, uint8_t *val_out);
    /* Optional: rail power callbacks if not using EldenWl2868c directly. */
    int (*set_vddio)(void *ctx, bool enable);
    int (*set_vdd)(void *ctx, bool enable);
    void (*delay_us)(void *ctx, unsigned us);
} EldenGt9764Io;

typedef struct {
    EldenGt9764Config cfg;
    EldenGt9764Io     io;
    EldenWl2868c     *pmic;          /* Optional WL2868C handle (preferred on TB322FC) */
    EldenCamCci      *cci;           /* Optional CCI handle when bound via elden_gt9764_init_cci */
    void            (*cci_delay_us)(void *ctx, unsigned us);
    void             *cci_delay_ctx;
    uint16_t          position;      /* Last programmed DAC position (0..1023) */
    uint16_t          target_pos;    /* Requested target position (restored across power cycles) */
    uint32_t          moves;         /* Total position writes issued */
    uint32_t          soft_steps;    /* Soft-landing steps performed on last power-off */
    uint8_t           ic_info;       /* Cached reg 0x00 if readback supported */
    uint8_t           ic_version;    /* Cached reg 0x01 if readback supported */
    bool              initialized;
    bool              powered;
    bool              vddio_on;
    bool              vdd_on;
    bool              defer_off_cooldown;
} EldenGt9764;

/* Return canonical verified TB322FC (elden) rear GT9764 configuration. */
EldenGt9764Config elden_gt9764_tb322fc_config(void);

/* Pure helper: clamp arbitrary position to [0..1023] and split into MSB/LSB wire bytes. */
uint16_t elden_gt9764_clamp_position(uint32_t position);
void elden_gt9764_encode_position(uint16_t position, uint8_t *msb_out, uint8_t *lsb_out);

/* Initialize GT9764 driver handle with explicit I2C/power callbacks (optional pmic overrides rail ops). */
int elden_gt9764_init(EldenGt9764 *vcm, const EldenGt9764Config *cfg,
                      EldenWl2868c *pmic, const EldenGt9764Io *io);

/* Convenience initializer binding GT9764 directly to Phase 1 EldenCamCci (CCI0) + EldenWl2868c. */
int elden_gt9764_init_cci(EldenGt9764 *vcm, const EldenGt9764Config *cfg,
                          EldenWl2868c *pmic, EldenCamCci *cci,
                          void (*delay_us)(void *ctx, unsigned us), void *delay_ctx);

/* Power on VDDIO (LDO7) -> VDD (LDO5), wait 10 ms, program CONTROL/POS(512)/AAC_MODE/AAC_TIMING,
 * wait settling_time_us, and move to target_pos if different from init_position.
 * Automatically rolls back power rails cleanly on any failure. */
int elden_gt9764_power_on(EldenGt9764 *vcm);

/* Program 10-bit lens DAC position [0..1023] (clamped safely if out of range) with settling wait.
 * If powered off, stores target_pos so it will be applied automatically on next power_on(). */
int elden_gt9764_set_position(EldenGt9764 *vcm, uint32_t position, uint16_t *applied_out);

/* Smooth multi-step move from current position to target using max_step DAC codes per hop. */
int elden_gt9764_ramp_position(EldenGt9764 *vcm, uint32_t target, uint16_t max_step,
                               uint16_t *applied_out);

/* Query cached current lens position (0..1023). */
uint16_t elden_gt9764_get_position(const EldenGt9764 *vcm);

/* Safe power-down: soft-landing ramp smoothly to 0 -> CONTROL=PD (0x01) -> VDD off -> VDDIO off
 * -> AN971 100 ms cooldown (unless deferred via elden_gt9764_set_deferred_cooldown).
 * Safe to call if already powered off (no-op returning 0). */
int elden_gt9764_power_off(EldenGt9764 *vcm);

/* When defer=true, power_off() skips the blocking AN971 off_cooldown_us sleep so the caller
 * can record last_off_ns and sleep only max(0, 100ms - elapsed) on the next rear power_on(). */
void elden_gt9764_set_deferred_cooldown(EldenGt9764 *vcm, bool defer);

#ifdef __cplusplus
}
#endif

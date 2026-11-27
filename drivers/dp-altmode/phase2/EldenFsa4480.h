/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ON Semiconductor FSA4480 USB Type-C Analog Audio & DP SBU/AUX Polarity Switch Driver
 * for Lenovo Legion Y700 Gen 4 (TB322FC / elden, SM8750P).
 *
 * Board hardware topology (sm8750-lenovo-elden.dts, I2C5 @ 0x00a94000, vcc = vreg_bob1):
 *   - 0x43 (connector@0 / Long-Edge C1): DP Alt-Mode SBU1/SBU2 <-> AUX+/AUX- polarity mux
 *                                        + USB2 D+/D- & analog audio switch
 *   - 0x42 (connector@1 / Short-Edge C2): USB2 D+/D- & analog audio/SBU switch (no DP)
 *
 * Register map verified against ON Semi FSA4480 datasheet & Linux drivers/usb/typec/mux/fsa4480.c.
 *
 * Pure freestanding C11 (-mgeneral-regs-only):
 *   - Zero heap allocations
 *   - Zero mutable static globals (__DATA_rw == 0 B)
 */
#ifndef ELDEN_FSA4480_H
#define ELDEN_FSA4480_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* TB322FC I2C5 7-bit addresses */
#define ELDEN_FSA4480_ADDR_LONG_EDGE        0x43u
#define ELDEN_FSA4480_ADDR_SHORT_EDGE       0x42u

/* FSA4480 register map (drivers/usb/typec/mux/fsa4480.c) */
#define ELDEN_FSA4480_REG_DEVICE_ID         0x00u
#define ELDEN_FSA4480_REG_SWITCH_ENABLE     0x04u
#define ELDEN_FSA4480_REG_SWITCH_SELECT     0x05u
#define ELDEN_FSA4480_REG_SWITCH_STATUS0    0x06u
#define ELDEN_FSA4480_REG_SWITCH_STATUS1    0x07u
#define ELDEN_FSA4480_REG_SLOW_L            0x08u
#define ELDEN_FSA4480_REG_SLOW_R            0x09u
#define ELDEN_FSA4480_REG_SLOW_MIC          0x0au
#define ELDEN_FSA4480_REG_SLOW_SENSE        0x0bu
#define ELDEN_FSA4480_REG_SLOW_GND          0x0cu
#define ELDEN_FSA4480_REG_DELAY_L_R         0x0du
#define ELDEN_FSA4480_REG_DELAY_L_MIC       0x0eu
#define ELDEN_FSA4480_REG_DELAY_L_SENSE     0x0fu
#define ELDEN_FSA4480_REG_DELAY_L_AGND      0x10u
#define ELDEN_FSA4480_REG_FUNCTION_ENABLE   0x12u
#define ELDEN_FSA4480_REG_JACK_STATUS       0x17u
#define ELDEN_FSA4480_REG_DETECTION_INT     0x18u
#define ELDEN_FSA4480_REG_RESET             0x1eu
#define ELDEN_FSA4480_REG_MAX               0x1fu

/* SWITCH_ENABLE (0x04) bits */
#define ELDEN_FSA4480_EN_DEVICE             (1u << 7) /* 0x80 */
#define ELDEN_FSA4480_EN_SBU                (3u << 5) /* 0x60: SBU1_H & SBU2_H */
#define ELDEN_FSA4480_EN_USB                (3u << 3) /* 0x18: DN_L & DP_R */
#define ELDEN_FSA4480_EN_SENSE              (1u << 2) /* 0x04 */
#define ELDEN_FSA4480_EN_MIC                (1u << 1) /* 0x02 */
#define ELDEN_FSA4480_EN_AGND               (1u << 0) /* 0x01 */
#define ELDEN_FSA4480_EN_AUDIO_SBU          (ELDEN_FSA4480_EN_SENSE | ELDEN_FSA4480_EN_MIC | ELDEN_FSA4480_EN_AGND)

/* SWITCH_SELECT (0x05) bits */
#define ELDEN_FSA4480_SEL_SBU_REVERSE       (3u << 5) /* 0x60: swap SBU1/SBU2 to AUX-/AUX+ */
#define ELDEN_FSA4480_SEL_USB               (3u << 3) /* 0x18: route DN/DP to USB (0x00 = audio L/R) */
#define ELDEN_FSA4480_SEL_SENSE_GSBU2       (1u << 2) /* 0x04 */
#define ELDEN_FSA4480_SEL_MIC_SBU2          (1u << 1) /* 0x02 */
#define ELDEN_FSA4480_SEL_AGND_SBU1         (1u << 0) /* 0x01 */

/* Canonical switch register payloads */
#define ELDEN_FSA4480_VAL_SEL_USB_SAFE      ELDEN_FSA4480_SEL_USB                                    /* 0x18 */
#define ELDEN_FSA4480_VAL_EN_USB_SAFE       (ELDEN_FSA4480_EN_DEVICE | ELDEN_FSA4480_EN_USB)         /* 0x98 */
#define ELDEN_FSA4480_VAL_SEL_DP_NORMAL     ELDEN_FSA4480_SEL_USB                                    /* 0x18 */
#define ELDEN_FSA4480_VAL_SEL_DP_FLIPPED    (ELDEN_FSA4480_SEL_USB | ELDEN_FSA4480_SEL_SBU_REVERSE)  /* 0x78 */
#define ELDEN_FSA4480_VAL_EN_DP_ACTIVE      (ELDEN_FSA4480_EN_DEVICE | ELDEN_FSA4480_EN_USB | ELDEN_FSA4480_EN_SBU) /* 0xf8 */
/* Audio accessory: DN_L/DP_R = L/R audio (SEL_USB cleared); Normal: MIC=SBU1, AGND/SENSE=SBU2 (0x04);
 * Flipped: MIC=SBU2, AGND/SENSE=SBU1 (0x03). */
#define ELDEN_FSA4480_VAL_SEL_AUDIO_NORMAL  ELDEN_FSA4480_SEL_SENSE_GSBU2                            /* 0x04 */
#define ELDEN_FSA4480_VAL_SEL_AUDIO_FLIPPED (ELDEN_FSA4480_SEL_MIC_SBU2 | ELDEN_FSA4480_SEL_AGND_SBU1) /* 0x03 */
#define ELDEN_FSA4480_VAL_EN_AUDIO_ACTIVE   (ELDEN_FSA4480_EN_DEVICE | ELDEN_FSA4480_EN_USB | ELDEN_FSA4480_EN_AUDIO_SBU) /* 0x9f */
#define ELDEN_FSA4480_VAL_EN_OPEN           ELDEN_FSA4480_EN_DEVICE                                  /* 0x80 */

/* Reset & settle timings (datasheet / Linux fsa4480.c) */
#define ELDEN_FSA4480_RESET_CMD             0x01u
#define ELDEN_FSA4480_RESET_SETTLE_US       2000u
#define ELDEN_FSA4480_SWITCH_SETTLE_US      1000u

/* Known vendor/revision DEVICE_IDs (FSA4480=0x09, HL5280=0x49, DIO4480=0xf1/0x08) */
#define ELDEN_FSA4480_DEVID_ONSEMI          0x09u

/* Status codes */
#define ELDEN_FSA4480_OK                    0
#define ELDEN_FSA4480_ERR_IO                (-5)
#define ELDEN_FSA4480_ERR_NODEV             (-19)
#define ELDEN_FSA4480_ERR_INVAL             (-22)
#define ELDEN_FSA4480_ERR_UNSUPP            (-45)

enum EldenFsa4480Mode {
    EldenFsa4480ModeUsbSafe = 0,     /* D+/D- -> USB, SBU open (default safe state) */
    EldenFsa4480ModeDpNormal,        /* DP AUX via SBU normal (CC1) + USB2 D+/D- */
    EldenFsa4480ModeDpFlipped,       /* DP AUX via SBU reversed (CC2) + USB2 D+/D- */
    EldenFsa4480ModeAudioNormal,     /* Analog headset L/R + MIC(SBU1)/AGND(SBU2) */
    EldenFsa4480ModeAudioFlipped,    /* Analog headset L/R + MIC(SBU2)/AGND(SBU1) */
    EldenFsa4480ModeOpen,            /* High-Z isolated switches (device enabled) */
};

typedef struct EldenFsa4480Ops {
    void *ctx;
    int  (*read8)(void *ctx, uint8_t addr7, uint8_t reg, uint8_t *out);
    int  (*write8)(void *ctx, uint8_t addr7, uint8_t reg, uint8_t val);
    void (*delay_us)(void *ctx, unsigned us);
} EldenFsa4480Ops;

typedef struct EldenFsa4480Status {
    uint8_t device_id;
    uint8_t switch_enable;
    uint8_t switch_select;
    uint8_t status0;
    uint8_t status1;
} EldenFsa4480Status;

typedef struct EldenFsa4480Dev {
    EldenFsa4480Ops       ops;
    uint8_t               i2c_addr;       /* 0x43 (long-edge) or 0x42 (short-edge) */
    bool                  supports_dp;    /* true for 0x43, false for 0x42 */
    bool                  swap_sbu_lanes; /* board DTS data-lanes=<1 0>; false on TB322FC */
    bool                  probed;
    uint8_t               device_id;
    enum EldenFsa4480Mode mode;
    uint8_t               cur_enable;
    uint8_t               cur_select;
    uint32_t              mode_changes;
} EldenFsa4480Dev;

/* Initialize device handle & probe DEVICE_ID (0x00). Leaves switches intact until set_mode/reset. */
int elden_fsa4480_init(EldenFsa4480Dev *dev,
                       const EldenFsa4480Ops *ops,
                       uint8_t i2c_addr,
                       bool supports_dp,
                       bool swap_sbu_lanes);

/* Read DEVICE_ID (0x00) and validate non-zero / non-0xff response. */
int elden_fsa4480_read_id(EldenFsa4480Dev *dev, uint8_t *out_id);

/* Issue soft reset (reg 0x1e = 0x01), wait 2 ms, and establish USB Safe mode (0x18 / 0x98). */
int elden_fsa4480_reset(EldenFsa4480Dev *dev);

/* Program switch routing mode with readback verification and 1 ms settle delay.
 * Refuses DP modes with ELDEN_FSA4480_ERR_UNSUPP on short-edge (supports_dp == false). */
int elden_fsa4480_set_mode(EldenFsa4480Dev *dev, enum EldenFsa4480Mode mode);

/* Convenience helper for DP Alt-Mode orientation (flipped=false -> CC1 normal, true -> CC2 flipped). */
int elden_fsa4480_set_dp_orientation(EldenFsa4480Dev *dev, bool flipped);

/* Snapshot DEVICE_ID, SWITCH_ENABLE, SWITCH_SELECT, STATUS0, STATUS1. */
int elden_fsa4480_read_status(const EldenFsa4480Dev *dev, EldenFsa4480Status *out);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_FSA4480_H */

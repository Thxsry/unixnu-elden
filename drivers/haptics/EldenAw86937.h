/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Awinic AW86937 (CHIPID 0x9370) X-Axis Linear Haptics Driver for Lenovo Legion Y700 Gen 4 (TB322FC).
 *
 * Verified against TB322FC stock DTS (dtbo.img haptic_hv_l/r), AW86937 datasheet, upstream AW8693X
 * v3 patches, and Lenovo stock haptic.ko CONT/STOP sequences:
 *   - 8.5 V boost safety cap: PLAYCFG1(0x06)[4:0] = 0x0f (stock DT aw8693x_bst_vol_default = 8500 mV;
 *     NEVER > 0x0f; 0x11 = 9.0 V!).
 *   - 2-bit boost mode field: PLAYCFG1(0x06)[6:5] = 0 (bypass when idle; AUTO_BST boosts on playback).
 *   - Auto-boost enable bit:  PLAYCFG3(0x08) BIT(2) (NOT bit 4 as on AW86927).
 *   - Hardware VBAT tap:      VBATCTRL(0x4c) BIT(6) = 1.
 *   - AW8693X analog unlock:  TMCFG(0x5e) = 0x7d / lock = 0x00 (NOT 0x5b).
 *   - Mandatory 2-step STOP:  PLAYCFG3(0x08)[1:0] = 3 (STOP) -> PLAYCFG4(0x09) = 1 (GO) -> poll GLBRD5 == 0.
 *
 * Pure integer freestanding C11 (-mgeneral-regs-only), fully hardware-abstracted & host-testable. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* TB322FC I2C6 7-bit addresses. */
#define ELDEN_AW86937_LEFT_ADDR             0x5au
#define ELDEN_AW86937_RIGHT_ADDR            0x5bu

/* AW86937 register map (8-bit address, 8-bit data). */
#define AW86937_REG_RSTCFG                  0x00u
#define AW86937_REG_SYSST                   0x01u
#define AW86937_REG_SYSINT                  0x02u
#define AW86937_REG_SYSINTM                 0x03u
#define AW86937_REG_PLAYCFG1                0x06u
#define AW86937_REG_PLAYCFG2                0x07u
#define AW86937_REG_PLAYCFG3                0x08u
#define AW86937_REG_PLAYCFG4                0x09u
#define AW86937_REG_WAVCFG1                 0x0au
#define AW86937_REG_WAVCFG2                 0x0bu
#define AW86937_REG_WAVCFG9                 0x12u
#define AW86937_REG_CONTCFG1                0x18u
#define AW86937_REG_CONTCFG2                0x19u  /* F_PRE: 24000 / code Hz (0x8d = 170.2 Hz) */
#define AW86937_REG_CONTCFG5                0x1cu
#define AW86937_REG_CONTCFG6                0x1du  /* TRACK_EN[7] | DRV1_LVL[6:0] */
#define AW86937_REG_CONTCFG7                0x1eu  /* DRV2_LVL[6:0] (sustain level) */
#define AW86937_REG_CONTCFG8                0x1fu  /* DRV1_TIME */
#define AW86937_REG_CONTCFG9                0x20u
#define AW86937_REG_CONTCFG10               0x21u
#define AW86937_REG_CONTCFG11               0x22u  /* TRACK_MARGIN[4:0] */
#define AW86937_REG_CONTCFG13               0x24u
#define AW86937_REG_BASEADDRH               0x2du
#define AW86937_REG_BASEADDRL               0x2eu
#define AW86937_REG_GLBRD5                  0x3fu
#define AW86937_REG_RAMADDRH                0x40u
#define AW86937_REG_RAMADDRL                0x41u
#define AW86937_REG_RAMDATA                 0x42u
#define AW86937_REG_SYSCTRL3                0x45u
#define AW86937_REG_SYSCTRL4                0x46u
#define AW86937_REG_PWMCFG1                 0x48u
#define AW86937_REG_PWMCFG3                 0x4au
#define AW86937_REG_PWMCFG4                 0x4bu
#define AW86937_REG_VBATCTRL                0x4cu
#define AW86937_REG_DETCFG1                 0x4du
#define AW86937_REG_DETCFG2                 0x4eu
#define AW86937_REG_UVLOCFG                 0x56u
#define AW86937_REG_CHIPIDH                 0x57u
#define AW86937_REG_CHIPIDL                 0x58u
#define AW86937_REG_REVID                   0x59u
#define AW86937_REG_TMCFG                   0x5eu

/* AW86937 analog trim registers (unlocked via TMCFG 0x5e = 0x7d). */
#define AW86937_REG_ANACFG10                0x6fu
#define AW86937_REG_ANACFG11                0x70u
#define AW86937_REG_ANACFG13                0x72u
#define AW86937_REG_ANACFG18                0x77u
#define AW86937_REG_ANACFG24                0x7du

/* Identification & reset values. */
#define AW86937_CHIP_ID                     0x9370u
#define AW86937_RSTCFG_SOFTRST              0xaau
#define AW86937_TMCFG_UNLOCK                0x7du
#define AW86937_TMCFG_LOCK                  0x00u

/* SYSINT (0x02) latched status & fault bits (read-to-clear). */
#define AW86937_SYSINT_BST_SCPI             (1u << 7)
#define AW86937_SYSINT_BST_OVPI             (1u << 6)
#define AW86937_SYSINT_UVLI                 (1u << 5)
#define AW86937_SYSINT_FF_AEI               (1u << 4)
#define AW86937_SYSINT_FF_AFI               (1u << 3)
#define AW86937_SYSINT_OCDI                 (1u << 2)
#define AW86937_SYSINT_OTI                  (1u << 1)
#define AW86937_SYSINT_DONEI                (1u << 0)
#define AW86937_SYSINT_FAULTS \
    (AW86937_SYSINT_BST_SCPI | AW86937_SYSINT_BST_OVPI | AW86937_SYSINT_UVLI | \
     AW86937_SYSINT_OCDI | AW86937_SYSINT_OTI)

/* PLAYCFG1 (0x06): AW8693X 2-bit BST_MODE[6:5] + 5-bit BST_VOUT_VREFSET[4:0].
 * Encoding: ((mV - 6000) / 2 * 0x8313) >> 22 + 5 (250 mV/step from 6.0 V = 0x05). */
#define AW86937_PLAYCFG1_BST_MODE_MASK      0x60u
#define AW86937_PLAYCFG1_BST_MODE_BYPASS    0x00u
#define AW86937_PLAYCFG1_BST_VOUT_MASK      0x1fu
#define AW86937_PLAYCFG1_BST_7000MV         0x09u  /* 7.0 V conservative floor */
#define AW86937_PLAYCFG1_BST_8500MV         0x0fu  /* 8.5 V stock TB322FC DT aw8693x_bst_vol_default (NEVER > 0x0f; 0x11 = 9 V!) */
#define AW86937_PLAYCFG1_BST_MAX            AW86937_PLAYCFG1_BST_8500MV

/* PLAYCFG2 (0x07): RAM playback gain (0x00..0x80 safe range; 0x80 = 1.0x nominal). */
#define AW86937_RAM_GAIN_MAX                0x80u
#define AW86937_RAM_GAIN_DEFAULT            0x80u  /* stock haptic_hv default gain */

/* PLAYCFG3 (0x08): AW8693X AUTO_BST = BIT(2), PLAY_MODE = [1:0]. */
#define AW86937_PLAYCFG3_AUTO_BST_MASK      (1u << 2)
#define AW86937_PLAYCFG3_PLAY_MODE_MASK     0x03u
#define AW86937_PLAYCFG3_MODE_RAM           0u
#define AW86937_PLAYCFG3_MODE_RTP           1u
#define AW86937_PLAYCFG3_MODE_CONT          2u
#define AW86937_PLAYCFG3_MODE_STOP          3u

/* PLAYCFG4 (0x09): AW8693X uses GO=1 with PLAYCFG3[1:0]=3 to STOP (no STOP bit!). */
#define AW86937_PLAYCFG4_GO                 (1u << 0)

/* WAVCFG1/2/9 (0x0a/0x0b/0x12). */
#define AW86937_WAVCFG_SEQ_MASK             0x7fu
#define AW86937_WAVCFG9_SEQ1LOOP_MASK       0xf0u
#define AW86937_WAVCFG9_SEQ1LOOP_SHIFT      4u
#define AW86937_RAM_LOOPS_MAX               7u     /* Never allow 0x0f infinite loop in Phase 1 */

/* CONTCFG defaults (TB322FC stock DT haptic_hv_l/r: cont_drv1_lvl = 0x7f, cont_drv1_time = 0x04,
 * cont_brk_gain = 0x08, cont_brk_time = 0x04, cont_track_margin = 0x0f, cont_lra_vrms = 1000 mV,
 * d2s_gain = 0x02, is_enabled_track_en, f0_pre = 170.0 Hz -> F_PRE = 0x8d). */
#define AW86937_CONTCFG1_SIN_DCD_MASK       (1u << 7)
#define AW86937_CONTCFG1_BRK_BST_MD_MASK    (1u << 6)
#define AW86937_CONTCFG2_F_PRE_170HZ        0x8du  /* 24000 / 141 = 170.2 Hz (stock f0_pre = 170.0 Hz) */
#define AW86937_CONTCFG5_BRK_GAIN_MASK      0x0fu
#define AW86937_CONTCFG5_BRK_GAIN_DEFAULT   0x08u
#define AW86937_CONTCFG6_TRACK_EN_MASK      (1u << 7)
#define AW86937_CONTCFG6_DRV1_LVL_MASK      0x7fu
#define AW86937_CONT_DRV1_LVL_MAX           0x7fu
#define AW86937_CONT_DRV1_LVL_DEFAULT       0x7fu  /* stock cont_drv1_lvl */
#define AW86937_CONT_DRV1_TIME_DEFAULT      0x04u  /* -> CONTCFG8 (NOT CONTCFG7) */
/* F0 tracking (drive at the live LRA resonance). Set to 0 to revert to open-loop F_PRE drive. */
#define AW86937_CONT_TRACK_DEFAULT          AW86937_CONTCFG6_TRACK_EN_MASK
/* DRV2 sustain = drv1_lvl >> 2 (min 1): 0x7f -> 0x1f, matching the vendor rated-Vrms level (~0x1d..0x1f). */
#define AW86937_CONT_DRV2_SHIFT             2u
#define AW86937_CONT_CFG9_DEFAULT           0xffu
#define AW86937_CONTCFG10_BRK_TIME_DEFAULT  0x04u  /* stock cont_brk_time (was 0x08) */
#define AW86937_CONTCFG11_TRACK_MARGIN_MASK 0x1fu
#define AW86937_CONTCFG11_TRACK_MARGIN_DEF  0x0fu  /* stock cont_track_margin */
#define AW86937_CONT_MIN_MS                 5u
#define AW86937_CONT_MAX_MS                 80u
#define AW86937_CONT_DEFAULT_MS             25u

/* GLBRD5 (0x3f): global FSM state. */
#define AW86937_GLBRD5_STATE_MASK           0x0fu
#define AW86937_GLBRD5_STANDBY              0x00u

/* SYSCTRL3 (0x45) & SYSCTRL4 (0x46). */
#define AW86937_SYSCTRL3_STANDBY_MASK       (1u << 5)
#define AW86937_SYSCTRL3_EN_RAMINIT_MASK    (1u << 2)
#define AW86937_SYSCTRL4_WAVDAT_MODE_MASK   0x60u  /* 00 = 24 kHz */
#define AW86937_SYSCTRL4_GAIN_BYPASS_MASK   (1u << 0)

/* PWMCFG / VBATCTRL / DETCFG. */
#define AW86937_PWMCFG1_PRC_EN_MASK         (1u << 7)
#define AW86937_PWMCFG3_DEFAULT             0xbfu
#define AW86937_PWMCFG4_DEFAULT             0x32u
#define AW86937_VBATCTRL_VBAT_MODE_MASK     (1u << 6)
#define AW86937_VBATCTRL_VBAT_MODE_HW       (1u << 6)
#define AW86937_DETCFG1_VBAT_REF_MASK       0x70u
#define AW86937_DETCFG1_VBAT_REF_4V2        0x30u
#define AW86937_DETCFG2_D2S_GAIN_MASK       0x07u
#define AW86937_DETCFG2_D2S_GAIN_DEFAULT    0x02u  /* stock aw8693x_d2s_gain for BEMF/F0 tracking */
#define AW86937_UVLOCFG_MASK                0x03u

/* SRAM geometry (AW86937 window: 0x0800..0x2000; inline click = 5 B header + 141 B = 146 B,
 * one 170 Hz sine cycle @ 24 kHz = 5.875 ms per RAM loop). */
#define AW86937_RAM_BASE_ADDR               0x0800u
#define AW86937_RAM_END_ADDR                0x2000u
#define AW86937_INLINE_HEADER_BYTES         5u
#define AW86937_INLINE_SAMPLE_BYTES         141u
#define AW86937_INLINE_IMAGE_BYTES          (AW86937_INLINE_HEADER_BYTES + AW86937_INLINE_SAMPLE_BYTES)

/* Hardware abstraction callbacks (allows 100% mockable host tests). */
typedef struct {
    void *ctx;
    int (*read8)(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val);
    int (*write8)(void *ctx, uint8_t addr, uint8_t reg, uint8_t val);
    /* Optional burst callbacks for RAMDATA FIFO; if NULL, driver falls back to byte-by-byte read8/write8. */
    int (*read_burst)(void *ctx, uint8_t addr, uint8_t reg, uint8_t *buf, size_t len);
    int (*write_burst)(void *ctx, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t len);
    /* assert_reset=true drives ACTIVE_LOW reset pin LOW (in reset); false releases HIGH. */
    int (*set_reset)(void *ctx, uint8_t channel, bool assert_reset);
    void (*delay_us)(void *ctx, unsigned us);
} EldenAw86937Io;

typedef struct {
    EldenAw86937Io io;
    uint8_t addr;
    uint8_t channel;          /* 0 = Left (0x5A / GPIO127), 1 = Right (0x5B / GPIO119) */
    uint16_t chip_id;
    uint8_t rev_id;
    uint8_t last_playcfg1;
    uint8_t last_glbrd5;
    uint8_t last_sysint;
    uint8_t fault_flags;
    bool probed;
    bool ram_loaded;
    bool faulted;
    int last_error;
} EldenAw86937;

/* Hardware reset, software reset, CHIPID (0x9370) + REVID verify, safe 8.5 V stock init, and standby park. */
int elden_aw86937_probe(EldenAw86937 *dev, const EldenAw86937Io *io, uint8_t addr, uint8_t channel);

/* Mandatory AW86937 2-step STOP (PLAYCFG3[1:0]=3, PLAYCFG4=1) + bounded GLBRD5==0 standby verify. */
int elden_aw86937_stop(EldenAw86937 *dev);

/* Read GLBRD5 & SYSINT; immediately runs 2-step STOP and latches dev->faulted if any fault bit is set. */
int elden_aw86937_check_status(EldenAw86937 *dev, uint8_t *glbrd5_out, uint8_t *sysint_out);

/* Mode A (CONT short pulse — zero SRAM needed):
 *   start(): arms CONT mode with 8.5 V boost cap and issues GO (non-blocking for dual L+R sync).
 *   play_cont_pulse(): blocking crisp pulse (clamped 5..80 ms, drv_lvl 1..0x7f) with mid-pulse fault
 *                      polling and mandatory 2-step STOP + standby verify. */
int elden_aw86937_cont_start(EldenAw86937 *dev, uint8_t drv_lvl);
/* cont_arm()/ram_arm(): full configuration WITHOUT GO; elden_aw86937_go() then issues PLAYCFG4 GO
 * (2-step STOP on failure). Arming L and R first and firing both GOs back-to-back keeps the dual
 * X-axis LRAs phase-aligned (~0.1 ms skew instead of ~3 ms = ~180 deg at 170 Hz). */
int elden_aw86937_cont_arm(EldenAw86937 *dev, uint8_t drv_lvl);
int elden_aw86937_go(EldenAw86937 *dev);
int elden_aw86937_play_cont_pulse(EldenAw86937 *dev, uint8_t drv_lvl, unsigned duration_ms);

/* Mode B (Inline 146 B RAM waveform, 170.2 Hz resonant sine):
 *   load_ram_waveform(): loads the 5 B header + 141 B 170 Hz sine cycle into SRAM 0x0800 and performs
 *                        full 146-byte readback verification, always clearing EN_RAMINIT on exit.
 *   ram_start():         arms RAM mode (wavseq1=1, wavseq2=0, loops<=7, gain<=0x80, 8.5 V cap) + GO.
 *   play_ram_click():    blocking RAM click with bounded completion/fault polling + mandatory 2-step STOP. */
int elden_aw86937_load_ram_waveform(EldenAw86937 *dev);
int elden_aw86937_ram_start(EldenAw86937 *dev, uint8_t gain, uint8_t loops);
int elden_aw86937_ram_arm(EldenAw86937 *dev, uint8_t gain, uint8_t loops);
int elden_aw86937_play_ram_click(EldenAw86937 *dev, uint8_t gain, uint8_t loops);

/* Immediate fault-safe hardware reset assertion (parks actuator in hardware reset). */
void elden_aw86937_hard_reset(EldenAw86937 *dev);

#ifdef __cplusplus
}
#endif

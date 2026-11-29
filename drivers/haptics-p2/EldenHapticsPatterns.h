/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual X-Axis Haptics (2x AW86937) Phase 2 semantic pattern engine & command parser.
 *
 * Pure freestanding integer C11 (-mgeneral-regs-only, zero FP/SIMD, zero static mutable globals):
 *   - Translates Apple UIFeedbackGenerator & AudioServices intents into bounded AW86937 sequences.
 *   - Supports stereo L/R balance (-100 = full Left .. 0 = center .. +100 = full Right) and
 *     percentage intensity scaling (0 = default 100%, 1..100).
 *   - Enforces all physical hardware safety invariants:
 *       * <= 8.5 V boost cap (stock TB322FC DT aw8693x_bst_vol_default; re-asserted inside arm)
 *       * Mandatory AW86937 2-step STOP + GLBRD5 standby check after every pulse & on abort
 *       * Bounded steps (<= 4), per-step active duration (<= 45 ms), total active time (<= 90 ms),
 *         total wall time (<= 350 ms), RAM loops (<= 4), CONT gain (<= 0x7f), RAM gain (<= 0x80)
 *       * Sliding-window duty-cycle & cooldown limiter (<= 250 ms active per 1000 ms window). */
#pragma once
#include "EldenAw86937.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Channel bitmask (matches EldenHapticsProbe.h). */
#define ELDEN_HAPTICS_CH_LEFT           (1u << 0)
#define ELDEN_HAPTICS_CH_RIGHT          (1u << 1)
#define ELDEN_HAPTICS_CH_BOTH           (ELDEN_HAPTICS_CH_LEFT | ELDEN_HAPTICS_CH_RIGHT)

/* Hard physical & thermal safety bounds. */
#define ELDEN_HAPTICS_MAX_STEPS         4u
#define ELDEN_HAPTICS_MIN_STEP_MS       5u
#define ELDEN_HAPTICS_MAX_STEP_MS       45u
#define ELDEN_HAPTICS_MAX_GAP_MS        150u
#define ELDEN_HAPTICS_MAX_ACTIVE_MS     90u
#define ELDEN_HAPTICS_MAX_TOTAL_MS      350u
#define ELDEN_HAPTICS_MAX_RAM_LOOPS     4u
#define ELDEN_HAPTICS_MAX_BOOST_MV      8500u

/* Sliding-window thermal / duty-cycle budget (25% max duty over 1000 ms, 15 ms min cooldown). */
#define ELDEN_HAPTICS_BUDGET_WINDOW_MS  1000u
#define ELDEN_HAPTICS_BUDGET_MAX_MS     250u
#define ELDEN_HAPTICS_COOLDOWN_MS       15u

/* Playback engine preference. */
#define ELDEN_HAPTICS_PLAY_AUTO_CONT    0u /* CONT unless step explicitly prefers RAM and loaded */
#define ELDEN_HAPTICS_PLAY_PREFER_RAM   1u /* RAM whenever loaded, else CONT fallback */
#define ELDEN_HAPTICS_PLAY_FORCE_CONT   2u /* Always CONT short pulse */

/* Semantic haptic pattern IDs (Apple UIFeedbackGenerator + stereo extensions). */
enum EldenHapticPattern {
    ELDEN_HAPTIC_NONE           = 0,  /* No-op / status query */
    ELDEN_HAPTIC_SELECTION      = 1,  /* UISelectionFeedbackGenerator */
    ELDEN_HAPTIC_IMPACT_LIGHT   = 2,  /* UIImpactFeedbackStyleLight */
    ELDEN_HAPTIC_IMPACT_MEDIUM  = 3,  /* UIImpactFeedbackStyleMedium */
    ELDEN_HAPTIC_IMPACT_HEAVY   = 4,  /* UIImpactFeedbackStyleHeavy */
    ELDEN_HAPTIC_IMPACT_RIGID   = 5,  /* UIImpactFeedbackStyleRigid */
    ELDEN_HAPTIC_IMPACT_SOFT    = 6,  /* UIImpactFeedbackStyleSoft */
    ELDEN_HAPTIC_NOTIFY_SUCCESS = 7,  /* UINotificationFeedbackTypeSuccess */
    ELDEN_HAPTIC_NOTIFY_WARNING = 8,  /* UINotificationFeedbackTypeWarning */
    ELDEN_HAPTIC_NOTIFY_ERROR   = 9,  /* UINotificationFeedbackTypeError */
    ELDEN_HAPTIC_TAP_LEFT       = 10, /* Directional left X-axis tap */
    ELDEN_HAPTIC_TAP_RIGHT      = 11, /* Directional right X-axis tap */
    ELDEN_HAPTIC_STEREO_SWEEP   = 12, /* L -> R tactile wave */
    ELDEN_HAPTIC_CUSTOM         = 13, /* Bounded single-pulse custom trigger */
    ELDEN_HAPTIC_PATTERN_COUNT  = 14
};

/* Action kind parsed from sysctl command strings. */
enum EldenHapticCmdKind {
    ELDEN_HAPTIC_CMD_PLAY       = 0,
    ELDEN_HAPTIC_CMD_STOP       = 1,
    ELDEN_HAPTIC_CMD_SET_PLAY   = 2
};

/* High-level request (intent + stereo balance + intensity + optional custom bounds). */
typedef struct {
    uint8_t  cmd_kind;        /* enum EldenHapticCmdKind */
    uint8_t  pattern;         /* enum EldenHapticPattern */
    uint8_t  intensity;       /* 0 = pattern default (100%), 1..100 = percentage scale */
    int8_t   balance;         /* -100 = full Left .. 0 = center .. +100 = full Right */
    uint8_t  channel_mask;    /* 0 = pattern default, else bit0=L | bit1=R */
    uint8_t  custom_gain;     /* For ELDEN_HAPTIC_CUSTOM: 1..0x7f (0 = default 0x70) */
    uint8_t  custom_ms;       /* For ELDEN_HAPTIC_CUSTOM: 5..45 ms (0 = default 20 ms) */
    uint8_t  play_mode;       /* For ELDEN_HAPTIC_CMD_SET_PLAY: 0..2 */
} EldenHapticsRequest;

/* Single synchronized dual-motor pulse step. */
typedef struct {
    uint8_t  gain_l;          /* 0 = Left off, 1..0x7f (CONT) / 1..0x80 (RAM) */
    uint8_t  gain_r;          /* 0 = Right off, 1..0x7f (CONT) / 1..0x80 (RAM) */
    uint8_t  duration_ms;     /* Clamped 5..45 ms */
    uint8_t  ram_loops;       /* Clamped 0..4 (played as loops+1 cycles @ 5.875 ms/cycle, 170.2 Hz) */
    uint8_t  gap_after_ms;    /* Inter-step silence, clamped 0..150 ms (0 on final step) */
    uint8_t  prefer_ram;      /* 1 if crisp RAM waveform is preferred when SRAM is loaded */
} EldenHapticsStep;

/* Fully validated, safety-clamped haptic playback sequence. */
typedef struct {
    uint8_t          pattern;
    uint8_t          step_count;      /* 1..ELDEN_HAPTICS_MAX_STEPS */
    uint16_t         total_active_ms; /* Sum of step durations (<= ELDEN_HAPTICS_MAX_ACTIVE_MS) */
    uint16_t         total_wall_ms;   /* Active + gaps (<= ELDEN_HAPTICS_MAX_TOTAL_MS) */
    EldenHapticsStep steps[ELDEN_HAPTICS_MAX_STEPS];
} EldenHapticsSequence;

/* Caller-owned thermal/duty-cycle budget tracker (zero static globals). */
typedef struct {
    uint64_t window_start_ms;
    uint64_t last_trigger_ms;
    uint32_t window_active_ms;
    uint32_t accepted;
    uint32_t throttled;
} EldenHapticsBudget;

/* Map an Apple AudioServicesSystemSoundID (e.g. 1519 Peek, 1520 Pop, 1521 TryAgain, 1104 Tock,
 * 4095 Vibrate) to a semantic pattern, or ELDEN_HAPTIC_NONE if unrecognized. */
uint8_t elden_haptics_from_system_sound(uint32_t sound_id);

/* Return canonical lowercase name for pattern ID, or "none" if out of range. */
const char *elden_haptics_pattern_name(uint8_t pattern);

/* Build and strictly safety-clamp a playable sequence from a semantic/custom request.
 * Returns 0 on success, -22 (-EINVAL) on invalid pattern/arguments. */
int elden_haptics_build_sequence(const EldenHapticsRequest *req, EldenHapticsSequence *out);

/* Parse a concise, bounded sysctl command string (len <= 63) into an EldenHapticsRequest:
 *   - Named intents: "selection", "light", "medium", "heavy", "rigid", "soft",
 *                    "success", "warning", "error", "left", "right", "sweep"
 *   - Optional suffix ":<intensity>[:<balance>[:<mask>]]" (e.g. "heavy:80:-50" or "medium:100:0:3")
 *   - Numeric pattern ID: "1".."12" (with optional ":<intensity>[:<balance>[:<mask>]]")
 *   - Apple SystemSoundID: "sys:<sound_id>[:<intensity>[:<balance>]]" (e.g. "sys:1520")
 *   - Custom bounded pulse: "custom:<gain>[:<ms>[:<balance>[:<mask>]]]"
 *   - Control commands: "stop", "play:<0|1|2>"
 * Returns 0 on success, -22 (-EINVAL) on malformed/unrecognized/out-of-range input. */
int elden_haptics_parse_cmd(const char *cmd, size_t len, EldenHapticsRequest *out);

/* Check and charge sliding-window thermal/duty-cycle budget (pure monotonic integer ms).
 * Returns 0 if allowed (and records active_ms), -11 (-EAGAIN) if throttled/cooling down,
 * or -22 (-EINVAL) on invalid arguments. */
int elden_haptics_budget_charge(EldenHapticsBudget *budget, uint64_t now_ms, uint16_t active_ms);

/* Execute a validated sequence synchronously across Left/Right AW86937 actuators.
 *   - Starts active L & R motors back-to-back per step (zero inter-motor skew).
 *   - Polls SYSINT/GLBRD5 in 5 ms slices; aborts immediately on fault or *cancel_flag != 0.
 *   - Unconditionally runs mandatory 2-step STOP + standby verify on every started motor.
 * Returns 0 on completion, -19 (-ENODEV) if no targeted motor is ready, -4 (-EINTR) if canceled,
 * or negative driver/fault error code (e.g. -5 on SYSINT fault). */
int elden_haptics_play_sequence(EldenAw86937 *left,
                                EldenAw86937 *right,
                                const EldenHapticsSequence *seq,
                                uint8_t play_mode,
                                void (*sleep_ms)(void *ctx, unsigned ms),
                                void *sleep_ctx,
                                const volatile uint32_t *cancel_flag);

#ifdef __cplusplus
}
#endif

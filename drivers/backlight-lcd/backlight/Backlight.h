/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef ELDEN_24B156_BACKLIGHT_H
#define ELDEN_24B156_BACKLIGHT_H

#include "Platform.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EldenBacklightRead,
    EldenBacklightDisable,
    EldenBacklightEnable,
    EldenBacklightRestore,
} EldenBacklightOperation;

typedef struct {
    uint16_t level; /* Programmed 12-bit brightness, including while disabled. */
    bool enabled;
} EldenBacklightReading;

enum EldenBacklightValid {
    EldenBlValidId     = 1u << 0,
    EldenBlValidMode   = 1u << 1,
    EldenBlValidHigh   = 1u << 2,
    EldenBlValidLow    = 1u << 3,
    EldenBlValidConfig = 1u << 4,
    EldenBlValidOpen   = 1u << 5,
    EldenBlValidShort  = 1u << 6,
    EldenBlValidFlags  = 1u << 7,
    EldenBlValidCfg7   = 1u << 8,
    EldenBlValidAll    = (1u << 9) - 1,
};

/* A byte is valid as soon as its own read completes, even if the overall
 * inspection or readback fails. Zero is a valid value when its bit is set. */
typedef struct {
    uint16_t valid;
    uint8_t id;            /* 0x11 */
    uint8_t mode;          /* 0x00 */
    uint8_t hi, lo;        /* 0x04, 0x05, raw brightness bytes */
    uint8_t config;        /* 0x0d, bit 7 is LED enable */
    uint8_t open, shorted; /* 0x12, 0x13 */
    uint8_t flags;         /* 0x10, protection status */
    uint8_t config7;       /* 0x07, low two bits select brightness mode */
} EldenBacklightRegisters;

typedef struct {
    /* Initial inspection, post-write power-byte verification, and optional follow-up. */
    EldenBacklightRegisters initial, readback, settled;
    int initial_result, settled_result;
    bool initial_attempted, settled_attempted;
} EldenBacklightDiagnostics;

enum {
    EldenBlIdentity = -1001,
    EldenBlConfiguration = -1002,
    EldenBlFault = -1003,
    EldenBlVerify = -1004,
    EldenBlNotCaptured = -1005,
};

/* Zero-initialize, then install platform.io. One instance and one serialized
 * worker own SE2/AW99706 for the inherited HWEN epoch. A quarantined instance
 * retains the hardware lease and lasts through board teardown. */
typedef struct {
    EldenBlPlatform platform;
    EldenBacklightReading inherited;
    bool captured;
    bool post_enable_ovl_pending;
    int release_error;
    EldenBacklightDiagnostics diagnostics;
} EldenBacklight;

/* Success means the chip was read back and the SE2 lease released. Optional
 * reading is written only on success. A new acquisition resets diagnostics.
 * Inspect diagnostics, platform and release_error after failure. Quarantine
 * preserves the evidence and the original error. Callbacks must be bounded. */
int elden_24b156_backlight_run(EldenBacklight *, EldenBacklightOperation,
                             EldenBacklightReading *reading);

/* Diagnostic-only inspection on the same serialized worker. When identity and
 * configuration pass with the observed v142 fault signature (open=0x3c,
 * short=0, flags=0x08), request one 100 ms wait while holding the SE2 lease.
 * Supply a bounded, non-reentrant wait callback. Return false from it to stop,
 * or true after waiting to allow one more full inspection (at most 18 reads
 * total). The GCC lock is released before waiting.
 * Each *_result is meaningful when its *_attempted flag is set. A later
 * clear sample leaves the initial fault return and inherited capture intact.
 * The return is the initial result or a lease error. No chip data writes. */
typedef bool (*EldenBacklightWait)(void *context, unsigned delay_ms);
int elden_24b156_backlight_diagnose(EldenBacklight *, EldenBacklightWait, void *context);

/* Uses the same bounded wait and follow-up as the diagnostic call. A clean
 * follow-up qualifies the requested operation within the existing lease. */
int elden_24b156_backlight_run_settled(EldenBacklight *, EldenBacklightOperation,
                                     EldenBacklightReading *reading, EldenBacklightWait, void *context);

/* Programs a 12-bit brightness level (0..4095) with LED enable gating (level > 0)
 * under one serialized SE2 lease and updates the captured level on success. */
int elden_24b156_backlight_set_level(EldenBacklight *, uint16_t level,
                                     EldenBacklightReading *reading, EldenBacklightWait, void *context);

#ifdef __cplusplus
}
#endif
#endif

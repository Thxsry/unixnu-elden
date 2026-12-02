/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (elden) Multi-Client MM0 / mmcx.lvl / mxc.lvl / SLEEP_TCS Power Arbiter.
 *
 * Coordinates shared multimedia RPMh resources across Display (MDSS), Iris (VPU),
 * and Camera (CAMSS) so APSS SS3 SLEEP_TCS never pulls MM0/mmcx out from under
 * an active background client when scrOff==1, and clients never drop shared rails
 * while another client still holds a vote.
 */
#ifndef ELDEN_MM0_ARBITER_H
#define ELDEN_MM0_ARBITER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Client bitmask identifiers. */
#define ELDEN_PWR_CLIENT_DISPLAY  (1u << 0)
#define ELDEN_PWR_CLIENT_IRIS     (1u << 1)
#define ELDEN_PWR_CLIENT_CAMERA   (1u << 2)
#define ELDEN_PWR_CLIENT_ALL      (ELDEN_PWR_CLIENT_DISPLAY | ELDEN_PWR_CLIENT_IRIS | ELDEN_PWR_CLIENT_CAMERA)
#define ELDEN_PWR_CLIENT_COUNT    3u

/* Standard SM8750 RPMh ARC virtual voltage levels (vlvl). */
#define ELDEN_MMCX_VLVL_OFF       0x000u
#define ELDEN_MMCX_VLVL_DARK      0x030u  /* Verified Display dark-standby floor (MIN_SVS) */
#define ELDEN_MMCX_VLVL_ACTIVE    0x100u  /* Verified Display/Iris/CAMSS SVS_L1 active level */
#define ELDEN_MXC_VLVL_OFF        0x000u
#define ELDEN_MXC_VLVL_ACTIVE     0x100u

/* Return codes (0 = OK, negative = error, positive = no backend registered yet). */
#define ELDEN_PWR_ARB_OK          0
#define ELDEN_PWR_ARB_NO_BACKEND  1
#define ELDEN_PWR_ARB_EINVAL     -22

/* Hardware backend operations registered by the RPMh owner (Iris/Display).
 * All hardware callbacks are leaf operations and MUST NOT re-enter the arbiter. */
typedef struct EldenPwrArbiterOps {
    void *ctx;
    /* Optional serialization lock (e.g. IOLockLock/IOLockUnlock). If NULL, an
     * internal atomic busy flag is used. */
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    /* Increment (hold=1) or decrement (hold=0) elden_psci_ss3_inhibit. */
    void (*ss3_inhibit_set)(void *ctx, int hold);
    /* Wait until elden_psci_in_ss3 == 0 (returns 0 on drained, negative on timeout). */
    int  (*wait_ss3_idle)(void *ctx);
    /* Disarm / arm APSS SS3 SLEEP_TCS (returns 0 on success). */
    int  (*disarm_sleep_tcs)(void *ctx);
    int  (*arm_sleep_tcs)(void *ctx);
    /* Write hardware RPMh active votes (returns 0 on success). */
    int  (*set_mm0)(void *ctx, int active);
    int  (*set_mmcx)(void *ctx, uint32_t vlvl);
    int  (*set_mxc)(void *ctx, uint32_t vlvl);
} EldenPwrArbiterOps;

/* Read-only diagnostic snapshot of arbiter state. */
typedef struct EldenPwrArbiterSnapshot {
    uint32_t mm0_mask;
    uint32_t mxc_mask;
    uint32_t ss3_mask;
    uint32_t mmcx_vlvl[ELDEN_PWR_CLIENT_COUNT];
    uint32_t mxc_vlvl[ELDEN_PWR_CLIENT_COUNT];
    uint32_t effective_mmcx;
    uint32_t effective_mxc;
    uint32_t disarm_count;
    uint32_t rearm_count;
    uint32_t defer_count;
    bool     has_backend;
    bool     mm0_hw_on;
    bool     sleep_tcs_want;
    bool     sleep_tcs_armed;
    bool     ss3_inhibit_held;
} EldenPwrArbiterSnapshot;

/* Instance state (exposed for zero-heap kernel singleton & isolated host tests). */
typedef struct EldenPwrArbiter {
    volatile uint32_t busy;
    bool              initialized;
    bool              has_backend;
    bool              display_voted;
    bool              mm0_hw_on;
    bool              mmcx_hw_valid;
    bool              mxc_hw_valid;
    bool              sleep_tcs_want;
    bool              sleep_tcs_armed;
    bool              ss3_inhibit_held;
    uint32_t          mm0_mask;
    uint32_t          ss3_mask;
    uint32_t          mmcx_vlvl[ELDEN_PWR_CLIENT_COUNT];
    uint32_t          mxc_vlvl[ELDEN_PWR_CLIENT_COUNT];
    uint32_t          mmcx_hw_vlvl;
    uint32_t          mxc_hw_vlvl;
    uint32_t          disarm_count;
    uint32_t          rearm_count;
    uint32_t          defer_count;
    EldenPwrArbiterOps ops;
} EldenPwrArbiter;

/* Instance API (primarily for unit tests and explicit-instance callers). */
void elden_pwr_arb_init(EldenPwrArbiter *arb, bool initial_display_on);
int  elden_pwr_arb_register_backend(EldenPwrArbiter *arb,
                                    const EldenPwrArbiterOps *ops,
                                    bool initial_display_on);
bool elden_pwr_arb_has_backend(const EldenPwrArbiter *arb);

/* Acquire MM0 / mmcx / mxc / SS3-inhibit bundle for a client (e.g. IRIS or CAMERA).
 * Guarantees: SS3 inhibited & drained -> SLEEP_TCS disarmed & HW cache invalidated
 * -> mxc -> mmcx -> MM0 raised in safe order. */
int  elden_pwr_arb_acquire(EldenPwrArbiter *arb,
                           uint32_t client_bit,
                           bool need_mm0,
                           uint32_t mmcx_vlvl,
                           uint32_t mxc_vlvl,
                           bool inhibit_ss3);

/* Release all votes held by client_bit (idempotent; double-release never underflows).
 * Drops hardware rails only when no other client holds them, re-arms deferred
 * SLEEP_TCS if sleep_tcs_want is set and all clients are idle, then releases SS3 inhibit. */
int  elden_pwr_arb_release(EldenPwrArbiter *arb, uint32_t client_bit);

/* Fine-grained per-resource votes (primarily for Display sleep/wake paths). */
int  elden_pwr_arb_set_mm0(EldenPwrArbiter *arb, uint32_t client_bit, bool active);
int  elden_pwr_arb_set_mmcx(EldenPwrArbiter *arb, uint32_t client_bit, uint32_t vlvl);
int  elden_pwr_arb_set_mxc(EldenPwrArbiter *arb, uint32_t client_bit, uint32_t vlvl);

/* Display SLEEP_TCS coordination.
 * set_sleep_tcs_want(true) arms immediately if all clients are idle, else defers
 * arming until the last active client releases. */
bool elden_pwr_arb_can_arm_sleep_tcs(const EldenPwrArbiter *arb);
int  elden_pwr_arb_set_sleep_tcs_want(EldenPwrArbiter *arb, bool want);
void elden_pwr_arb_note_sleep_tcs_armed(EldenPwrArbiter *arb, bool armed);
void elden_pwr_arb_snapshot(const EldenPwrArbiter *arb, EldenPwrArbiterSnapshot *out);

/* Global kernel singleton wrappers (weak-import safe across late archive modules). */
int  elden_pwr_arbiter_register_backend(const EldenPwrArbiterOps *ops, bool initial_display_on);
bool elden_pwr_arbiter_has_backend(void);
int  elden_pwr_arbiter_acquire(uint32_t client_bit,
                               bool need_mm0,
                               uint32_t mmcx_vlvl,
                               uint32_t mxc_vlvl,
                               bool inhibit_ss3);
int  elden_pwr_arbiter_release(uint32_t client_bit);
int  elden_pwr_arbiter_set_mm0(uint32_t client_bit, int active);
int  elden_pwr_arbiter_set_mmcx(uint32_t client_bit, uint32_t vlvl);
int  elden_pwr_arbiter_set_mxc(uint32_t client_bit, uint32_t vlvl);
int  elden_pwr_arbiter_can_arm_sleep_tcs(void);
int  elden_pwr_arbiter_set_sleep_tcs_want(int want);
void elden_pwr_arbiter_note_sleep_tcs_armed(int armed);
void elden_pwr_arbiter_snapshot(EldenPwrArbiterSnapshot *out);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_MM0_ARBITER_H */

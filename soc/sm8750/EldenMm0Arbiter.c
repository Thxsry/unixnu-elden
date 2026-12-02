/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (elden) Multi-Client MM0 / mmcx.lvl / mxc.lvl / SLEEP_TCS Power Arbiter. */

#include "EldenMm0Arbiter.h"
#include <stddef.h>

static EldenPwrArbiter g_elden_pwr_arb;

static int client_index(uint32_t client_bit)
{
    switch (client_bit) {
    case ELDEN_PWR_CLIENT_DISPLAY: return 0;
    case ELDEN_PWR_CLIENT_IRIS:    return 1;
    case ELDEN_PWR_CLIENT_CAMERA:  return 2;
    default:                       return -1;
    }
}

static uint32_t compute_max_vlvl(const uint32_t arr[ELDEN_PWR_CLIENT_COUNT])
{
    uint32_t mx = 0u;
    for (unsigned i = 0u; i < ELDEN_PWR_CLIENT_COUNT; ++i) {
        if (arr[i] > mx) mx = arr[i];
    }
    return mx;
}

static uint32_t compute_mxc_mask(const EldenPwrArbiter *arb)
{
    uint32_t m = 0u;
    if (arb->mxc_vlvl[0] != 0u) m |= ELDEN_PWR_CLIENT_DISPLAY;
    if (arb->mxc_vlvl[1] != 0u) m |= ELDEN_PWR_CLIENT_IRIS;
    if (arb->mxc_vlvl[2] != 0u) m |= ELDEN_PWR_CLIENT_CAMERA;
    return m;
}

static bool can_arm_locked(const EldenPwrArbiter *arb)
{
    return (arb->mm0_mask == 0u) &&
           (arb->ss3_mask == 0u) &&
           (compute_mxc_mask(arb) == 0u) &&
           (arb->mmcx_vlvl[1] == 0u) &&
           (arb->mmcx_vlvl[2] == 0u);
}

static void arb_lock(EldenPwrArbiter *arb)
{
    if (arb->has_backend && arb->ops.lock != NULL) {
        arb->ops.lock(arb->ops.ctx);
        return;
    }
    while (__atomic_exchange_n(&arb->busy, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
    }
}

static void arb_unlock(EldenPwrArbiter *arb)
{
    if (arb->has_backend && arb->ops.unlock != NULL) {
        arb->ops.unlock(arb->ops.ctx);
        return;
    }
    __atomic_store_n(&arb->busy, 0u, __ATOMIC_RELEASE);
}

static void ensure_initialized_locked(EldenPwrArbiter *arb)
{
    if (arb->initialized) return;
    arb->initialized = true;
    arb->mm0_mask = ELDEN_PWR_CLIENT_DISPLAY;
    arb->mm0_hw_on = true;
    arb->mmcx_vlvl[0] = ELDEN_MMCX_VLVL_ACTIVE;
    arb->mmcx_hw_vlvl = ELDEN_MMCX_VLVL_ACTIVE;
    arb->mmcx_hw_valid = true;
    arb->mxc_hw_vlvl = 0u;
    arb->mxc_hw_valid = true;
}

static void invalidate_hw_cache_locked(EldenPwrArbiter *arb)
{
    /* APSS SS3 SLEEP_TCS may have dropped MM0/mmcx/mxc directly in hardware without
     * updating software shadows. Force fresh hardware RPMh ACTIVE writes next. */
    arb->mm0_hw_on = false;
    arb->mmcx_hw_valid = false;
    arb->mxc_hw_valid = false;
}

static int ensure_ss3_inhibit_and_disarm_locked(EldenPwrArbiter *arb,
                                                uint32_t client_bit,
                                                bool need_ss3_inhibit)
{
    if (need_ss3_inhibit) {
        arb->ss3_mask |= client_bit;
    }
    if ((arb->ss3_mask != 0u) && !arb->ss3_inhibit_held) {
        if (arb->has_backend && arb->ops.ss3_inhibit_set != NULL) {
            arb->ops.ss3_inhibit_set(arb->ops.ctx, 1);
            arb->ss3_inhibit_held = true;
            if (arb->ops.wait_ss3_idle != NULL) {
                (void)arb->ops.wait_ss3_idle(arb->ops.ctx);
            }
        }
    }
    if (arb->sleep_tcs_armed) {
        if (arb->has_backend && arb->ops.disarm_sleep_tcs != NULL) {
            int rc = arb->ops.disarm_sleep_tcs(arb->ops.ctx);
            if (rc != 0) return rc;
        }
        arb->sleep_tcs_armed = false;
        arb->disarm_count++;
        invalidate_hw_cache_locked(arb);
    }
    return ELDEN_PWR_ARB_OK;
}

static void maybe_rearm_and_release_ss3_locked(EldenPwrArbiter *arb)
{
    if (can_arm_locked(arb) && arb->sleep_tcs_want && !arb->sleep_tcs_armed) {
        if (arb->has_backend && arb->ops.arm_sleep_tcs != NULL) {
            if (arb->ops.arm_sleep_tcs(arb->ops.ctx) == 0) {
                arb->sleep_tcs_armed = true;
                arb->rearm_count++;
                invalidate_hw_cache_locked(arb);
            }
        }
    }
    if (arb->ss3_mask == 0u && arb->ss3_inhibit_held) {
        if (arb->has_backend && arb->ops.ss3_inhibit_set != NULL) {
            arb->ops.ss3_inhibit_set(arb->ops.ctx, 0);
        }
        arb->ss3_inhibit_held = false;
    }
}

static int sync_hw_up_locked(EldenPwrArbiter *arb)
{
    if (!arb->has_backend) return ELDEN_PWR_ARB_NO_BACKEND;

    const uint32_t want_mxc = compute_max_vlvl(arb->mxc_vlvl);
    if (want_mxc != 0u && (!arb->mxc_hw_valid || arb->mxc_hw_vlvl < want_mxc)) {
        if (arb->ops.set_mxc != NULL) {
            int rc = arb->ops.set_mxc(arb->ops.ctx, want_mxc);
            if (rc != 0) return rc;
        }
        arb->mxc_hw_vlvl = want_mxc;
        arb->mxc_hw_valid = true;
    }

    const uint32_t want_mmcx = compute_max_vlvl(arb->mmcx_vlvl);
    if (!arb->mmcx_hw_valid || arb->mmcx_hw_vlvl < want_mmcx) {
        if (arb->ops.set_mmcx != NULL) {
            int rc = arb->ops.set_mmcx(arb->ops.ctx, want_mmcx);
            if (rc != 0) return rc;
        }
        arb->mmcx_hw_vlvl = want_mmcx;
        arb->mmcx_hw_valid = true;
    }

    if (arb->mm0_mask != 0u && !arb->mm0_hw_on) {
        if (arb->ops.set_mm0 != NULL) {
            int rc = arb->ops.set_mm0(arb->ops.ctx, 1);
            if (rc != 0) return rc;
        }
        arb->mm0_hw_on = true;
    }

    return ELDEN_PWR_ARB_OK;
}

static int sync_hw_down_locked(EldenPwrArbiter *arb)
{
    if (!arb->has_backend) return ELDEN_PWR_ARB_NO_BACKEND;

    int first_rc = ELDEN_PWR_ARB_OK;

    /* Teardown order: MM0 off (if last voter) -> mmcx down -> mxc down. */
    if (arb->mm0_mask == 0u && arb->mm0_hw_on) {
        if (arb->ops.set_mm0 != NULL) {
            int rc = arb->ops.set_mm0(arb->ops.ctx, 0);
            if (rc == 0) {
                arb->mm0_hw_on = false;
            } else if (first_rc == 0) {
                first_rc = rc;
            }
        } else {
            arb->mm0_hw_on = false;
        }
    }

    const uint32_t want_mmcx = compute_max_vlvl(arb->mmcx_vlvl);
    if (!arb->mmcx_hw_valid || arb->mmcx_hw_vlvl != want_mmcx) {
        if (arb->ops.set_mmcx != NULL) {
            int rc = arb->ops.set_mmcx(arb->ops.ctx, want_mmcx);
            if (rc == 0) {
                arb->mmcx_hw_vlvl = want_mmcx;
                arb->mmcx_hw_valid = true;
            } else if (first_rc == 0) {
                first_rc = rc;
            }
        } else {
            arb->mmcx_hw_vlvl = want_mmcx;
            arb->mmcx_hw_valid = true;
        }
    }

    const uint32_t want_mxc = compute_max_vlvl(arb->mxc_vlvl);
    if (!arb->mxc_hw_valid || arb->mxc_hw_vlvl != want_mxc) {
        if (arb->ops.set_mxc != NULL) {
            int rc = arb->ops.set_mxc(arb->ops.ctx, want_mxc);
            if (rc == 0) {
                arb->mxc_hw_vlvl = want_mxc;
                arb->mxc_hw_valid = true;
            } else if (first_rc == 0) {
                first_rc = rc;
            }
        } else {
            arb->mxc_hw_vlvl = want_mxc;
            arb->mxc_hw_valid = true;
        }
    }

    return first_rc;
}

void elden_pwr_arb_init(EldenPwrArbiter *arb, bool initial_display_on)
{
    if (arb == NULL) return;
    arb->busy = 0u;
    arb->initialized = true;
    arb->has_backend = false;
    arb->display_voted = false;
    arb->mm0_mask = initial_display_on ? ELDEN_PWR_CLIENT_DISPLAY : 0u;
    arb->ss3_mask = 0u;
    arb->mm0_hw_on = initial_display_on;
    arb->mmcx_vlvl[0] = initial_display_on ? ELDEN_MMCX_VLVL_ACTIVE : ELDEN_MMCX_VLVL_DARK;
    arb->mmcx_vlvl[1] = 0u;
    arb->mmcx_vlvl[2] = 0u;
    arb->mxc_vlvl[0] = 0u;
    arb->mxc_vlvl[1] = 0u;
    arb->mxc_vlvl[2] = 0u;
    arb->mmcx_hw_vlvl = arb->mmcx_vlvl[0];
    arb->mmcx_hw_valid = true;
    arb->mxc_hw_vlvl = 0u;
    arb->mxc_hw_valid = true;
    arb->sleep_tcs_want = !initial_display_on;
    arb->sleep_tcs_armed = false;
    arb->ss3_inhibit_held = false;
    arb->disarm_count = 0u;
    arb->rearm_count = 0u;
    arb->defer_count = 0u;
    arb->ops.ctx = NULL;
    arb->ops.lock = NULL;
    arb->ops.unlock = NULL;
    arb->ops.ss3_inhibit_set = NULL;
    arb->ops.wait_ss3_idle = NULL;
    arb->ops.disarm_sleep_tcs = NULL;
    arb->ops.arm_sleep_tcs = NULL;
    arb->ops.set_mm0 = NULL;
    arb->ops.set_mmcx = NULL;
    arb->ops.set_mxc = NULL;
}

int elden_pwr_arb_register_backend(EldenPwrArbiter *arb,
                                   const EldenPwrArbiterOps *ops,
                                   bool initial_display_on)
{
    if (arb == NULL || ops == NULL) return ELDEN_PWR_ARB_EINVAL;

    /* Acquire internal lock while swapping backend ops. */
    while (__atomic_exchange_n(&arb->busy, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
    }
    if (!arb->initialized) {
        arb->initialized = true;
        arb->mm0_mask = initial_display_on ? ELDEN_PWR_CLIENT_DISPLAY : 0u;
        arb->mm0_hw_on = initial_display_on;
        arb->mmcx_vlvl[0] = initial_display_on ? ELDEN_MMCX_VLVL_ACTIVE : ELDEN_MMCX_VLVL_DARK;
        arb->mmcx_hw_vlvl = arb->mmcx_vlvl[0];
        arb->mmcx_hw_valid = true;
        arb->mxc_hw_vlvl = 0u;
        arb->mxc_hw_valid = true;
        arb->sleep_tcs_want = !initial_display_on;
    } else if (!arb->display_voted) {
        if (initial_display_on) {
            arb->mm0_mask |= ELDEN_PWR_CLIENT_DISPLAY;
            arb->mmcx_vlvl[0] = ELDEN_MMCX_VLVL_ACTIVE;
            arb->sleep_tcs_want = false;
        } else {
            arb->mm0_mask &= ~ELDEN_PWR_CLIENT_DISPLAY;
            arb->mmcx_vlvl[0] = ELDEN_MMCX_VLVL_DARK;
            arb->sleep_tcs_want = true;
        }
        arb->mm0_hw_on = (arb->mm0_mask != 0u);
        arb->mmcx_hw_vlvl = compute_max_vlvl(arb->mmcx_vlvl);
        arb->mmcx_hw_valid = true;
    }
    arb->ops = *ops;
    arb->has_backend = true;
    /* If a client already requested SS3 inhibit before backend registration, honor it now. */
    if (arb->ss3_mask != 0u && !arb->ss3_inhibit_held && arb->ops.ss3_inhibit_set != NULL) {
        arb->ops.ss3_inhibit_set(arb->ops.ctx, 1);
        arb->ss3_inhibit_held = true;
    }
    __atomic_store_n(&arb->busy, 0u, __ATOMIC_RELEASE);
    return ELDEN_PWR_ARB_OK;
}

bool elden_pwr_arb_has_backend(const EldenPwrArbiter *arb)
{
    return (arb != NULL) && arb->has_backend;
}

int elden_pwr_arb_acquire(EldenPwrArbiter *arb,
                          uint32_t client_bit,
                          bool need_mm0,
                          uint32_t mmcx_vlvl,
                          uint32_t mxc_vlvl,
                          bool inhibit_ss3)
{
    const int idx = client_index(client_bit);
    if (arb == NULL || idx < 0) return ELDEN_PWR_ARB_EINVAL;

    arb_lock(arb);
    ensure_initialized_locked(arb);

    const uint32_t prev_mm0_mask = arb->mm0_mask;
    const uint32_t prev_ss3_mask = arb->ss3_mask;
    const uint32_t prev_mmcx = arb->mmcx_vlvl[idx];
    const uint32_t prev_mxc = arb->mxc_vlvl[idx];

    if (client_bit == ELDEN_PWR_CLIENT_DISPLAY) {
        arb->display_voted = true;
    }

    int rc = ensure_ss3_inhibit_and_disarm_locked(arb, client_bit, inhibit_ss3);
    if (rc != 0) {
        arb->ss3_mask = prev_ss3_mask;
        maybe_rearm_and_release_ss3_locked(arb);
        arb_unlock(arb);
        return rc;
    }

    if (need_mm0) {
        arb->mm0_mask |= client_bit;
    }
    if (mmcx_vlvl > arb->mmcx_vlvl[idx]) {
        arb->mmcx_vlvl[idx] = mmcx_vlvl;
    }
    if (mxc_vlvl > arb->mxc_vlvl[idx]) {
        arb->mxc_vlvl[idx] = mxc_vlvl;
    }

    rc = sync_hw_up_locked(arb);
    if (rc < 0) {
        /* Roll back this client's votes on hardware write failure. */
        arb->mm0_mask = prev_mm0_mask;
        arb->ss3_mask = prev_ss3_mask;
        arb->mmcx_vlvl[idx] = prev_mmcx;
        arb->mxc_vlvl[idx] = prev_mxc;
        (void)sync_hw_down_locked(arb);
        maybe_rearm_and_release_ss3_locked(arb);
    }

    arb_unlock(arb);
    return rc;
}

int elden_pwr_arb_release(EldenPwrArbiter *arb, uint32_t client_bit)
{
    const int idx = client_index(client_bit);
    if (arb == NULL || idx < 0) return ELDEN_PWR_ARB_EINVAL;

    arb_lock(arb);
    ensure_initialized_locked(arb);

    if (client_bit == ELDEN_PWR_CLIENT_DISPLAY) {
        arb->display_voted = true;
    }

    const uint32_t idle_mmcx = (client_bit == ELDEN_PWR_CLIENT_DISPLAY) ? ELDEN_MMCX_VLVL_DARK : 0u;
    const bool had_any = ((arb->mm0_mask & client_bit) != 0u) ||
                         ((arb->ss3_mask & client_bit) != 0u) ||
                         (arb->mmcx_vlvl[idx] != idle_mmcx) ||
                         (arb->mxc_vlvl[idx] != 0u);
    if (!had_any) {
        arb_unlock(arb);
        return arb->has_backend ? ELDEN_PWR_ARB_OK : ELDEN_PWR_ARB_NO_BACKEND;
    }

    arb->mm0_mask &= ~client_bit;
    arb->mmcx_vlvl[idx] = idle_mmcx;
    arb->mxc_vlvl[idx] = 0u;
    arb->ss3_mask &= ~client_bit;

    int rc = sync_hw_down_locked(arb);
    maybe_rearm_and_release_ss3_locked(arb);

    arb_unlock(arb);
    return rc;
}

int elden_pwr_arb_set_mm0(EldenPwrArbiter *arb, uint32_t client_bit, bool active)
{
    const int idx = client_index(client_bit);
    if (arb == NULL || idx < 0) return ELDEN_PWR_ARB_EINVAL;

    arb_lock(arb);
    ensure_initialized_locked(arb);
    if (client_bit == ELDEN_PWR_CLIENT_DISPLAY) {
        arb->display_voted = true;
    }

    int rc = ELDEN_PWR_ARB_OK;
    if (active) {
        rc = ensure_ss3_inhibit_and_disarm_locked(arb, client_bit, false);
        if (rc == 0) {
            arb->mm0_mask |= client_bit;
            rc = sync_hw_up_locked(arb);
        }
    } else {
        arb->mm0_mask &= ~client_bit;
        rc = sync_hw_down_locked(arb);
        maybe_rearm_and_release_ss3_locked(arb);
    }

    arb_unlock(arb);
    return rc;
}

int elden_pwr_arb_set_mmcx(EldenPwrArbiter *arb, uint32_t client_bit, uint32_t vlvl)
{
    const int idx = client_index(client_bit);
    if (arb == NULL || idx < 0) return ELDEN_PWR_ARB_EINVAL;

    arb_lock(arb);
    ensure_initialized_locked(arb);
    if (client_bit == ELDEN_PWR_CLIENT_DISPLAY) {
        arb->display_voted = true;
    }

    const uint32_t prev_max = compute_max_vlvl(arb->mmcx_vlvl);
    arb->mmcx_vlvl[idx] = vlvl;
    const uint32_t next_max = compute_max_vlvl(arb->mmcx_vlvl);

    int rc = ELDEN_PWR_ARB_OK;
    if (next_max > prev_max ||
        (next_max > ELDEN_MMCX_VLVL_DARK && (arb->sleep_tcs_armed || !arb->mmcx_hw_valid))) {
        rc = ensure_ss3_inhibit_and_disarm_locked(arb, client_bit, false);
        if (rc == 0) {
            rc = sync_hw_up_locked(arb);
        }
    } else {
        rc = sync_hw_down_locked(arb);
        maybe_rearm_and_release_ss3_locked(arb);
    }

    arb_unlock(arb);
    return rc;
}

int elden_pwr_arb_set_mxc(EldenPwrArbiter *arb, uint32_t client_bit, uint32_t vlvl)
{
    const int idx = client_index(client_bit);
    if (arb == NULL || idx < 0) return ELDEN_PWR_ARB_EINVAL;

    arb_lock(arb);
    ensure_initialized_locked(arb);

    const uint32_t prev_max = compute_max_vlvl(arb->mxc_vlvl);
    arb->mxc_vlvl[idx] = vlvl;
    const uint32_t next_max = compute_max_vlvl(arb->mxc_vlvl);

    int rc = ELDEN_PWR_ARB_OK;
    if (next_max > prev_max ||
        (next_max > 0u && (arb->sleep_tcs_armed || !arb->mxc_hw_valid))) {
        rc = ensure_ss3_inhibit_and_disarm_locked(arb, client_bit, false);
        if (rc == 0) {
            rc = sync_hw_up_locked(arb);
        }
    } else {
        rc = sync_hw_down_locked(arb);
        maybe_rearm_and_release_ss3_locked(arb);
    }

    arb_unlock(arb);
    return rc;
}

bool elden_pwr_arb_can_arm_sleep_tcs(const EldenPwrArbiter *arb)
{
    if (arb == NULL) return true;
    if (!arb->initialized) return false;
    return can_arm_locked(arb);
}

int elden_pwr_arb_set_sleep_tcs_want(EldenPwrArbiter *arb, bool want)
{
    if (arb == NULL) return ELDEN_PWR_ARB_EINVAL;

    arb_lock(arb);
    ensure_initialized_locked(arb);
    arb->sleep_tcs_want = want;

    int rc = arb->has_backend ? ELDEN_PWR_ARB_OK : ELDEN_PWR_ARB_NO_BACKEND;
    if (want) {
        if (can_arm_locked(arb)) {
            if (!arb->sleep_tcs_armed && arb->has_backend && arb->ops.arm_sleep_tcs != NULL) {
                rc = arb->ops.arm_sleep_tcs(arb->ops.ctx);
                if (rc == 0) {
                    arb->sleep_tcs_armed = true;
                    invalidate_hw_cache_locked(arb);
                }
            }
        } else {
            arb->defer_count++;
        }
    } else {
        if (arb->sleep_tcs_armed) {
            if (arb->has_backend && arb->ops.disarm_sleep_tcs != NULL) {
                rc = arb->ops.disarm_sleep_tcs(arb->ops.ctx);
            }
            if (rc == 0 || rc == ELDEN_PWR_ARB_NO_BACKEND) {
                arb->sleep_tcs_armed = false;
                arb->disarm_count++;
                invalidate_hw_cache_locked(arb);
            }
        }
    }

    arb_unlock(arb);
    return rc;
}

void elden_pwr_arb_note_sleep_tcs_armed(EldenPwrArbiter *arb, bool armed)
{
    if (arb == NULL) return;
    arb_lock(arb);
    ensure_initialized_locked(arb);
    arb->sleep_tcs_armed = armed;
    invalidate_hw_cache_locked(arb);
    arb_unlock(arb);
}

void elden_pwr_arb_snapshot(const EldenPwrArbiter *arb, EldenPwrArbiterSnapshot *out)
{
    if (arb == NULL || out == NULL) return;
    out->mm0_mask = arb->mm0_mask;
    out->mxc_mask = compute_mxc_mask(arb);
    out->ss3_mask = arb->ss3_mask;
    for (unsigned i = 0u; i < ELDEN_PWR_CLIENT_COUNT; ++i) {
        out->mmcx_vlvl[i] = arb->mmcx_vlvl[i];
        out->mxc_vlvl[i] = arb->mxc_vlvl[i];
    }
    out->effective_mmcx = compute_max_vlvl(arb->mmcx_vlvl);
    out->effective_mxc = compute_max_vlvl(arb->mxc_vlvl);
    out->disarm_count = arb->disarm_count;
    out->rearm_count = arb->rearm_count;
    out->defer_count = arb->defer_count;
    out->has_backend = arb->has_backend;
    out->mm0_hw_on = arb->mm0_hw_on;
    out->sleep_tcs_want = arb->sleep_tcs_want;
    out->sleep_tcs_armed = arb->sleep_tcs_armed;
    out->ss3_inhibit_held = arb->ss3_inhibit_held;
}

/* ==================== Global Kernel Singleton Wrappers ==================== */

int elden_pwr_arbiter_register_backend(const EldenPwrArbiterOps *ops, bool initial_display_on)
{
    return elden_pwr_arb_register_backend(&g_elden_pwr_arb, ops, initial_display_on);
}

bool elden_pwr_arbiter_has_backend(void)
{
    return elden_pwr_arb_has_backend(&g_elden_pwr_arb);
}

int elden_pwr_arbiter_acquire(uint32_t client_bit,
                              bool need_mm0,
                              uint32_t mmcx_vlvl,
                              uint32_t mxc_vlvl,
                              bool inhibit_ss3)
{
    return elden_pwr_arb_acquire(&g_elden_pwr_arb, client_bit, need_mm0,
                                 mmcx_vlvl, mxc_vlvl, inhibit_ss3);
}

int elden_pwr_arbiter_release(uint32_t client_bit)
{
    return elden_pwr_arb_release(&g_elden_pwr_arb, client_bit);
}

int elden_pwr_arbiter_set_mm0(uint32_t client_bit, int active)
{
    return elden_pwr_arb_set_mm0(&g_elden_pwr_arb, client_bit, active != 0);
}

int elden_pwr_arbiter_set_mmcx(uint32_t client_bit, uint32_t vlvl)
{
    return elden_pwr_arb_set_mmcx(&g_elden_pwr_arb, client_bit, vlvl);
}

int elden_pwr_arbiter_set_mxc(uint32_t client_bit, uint32_t vlvl)
{
    return elden_pwr_arb_set_mxc(&g_elden_pwr_arb, client_bit, vlvl);
}

int elden_pwr_arbiter_can_arm_sleep_tcs(void)
{
    return elden_pwr_arb_can_arm_sleep_tcs(&g_elden_pwr_arb) ? 1 : 0;
}

int elden_pwr_arbiter_set_sleep_tcs_want(int want)
{
    return elden_pwr_arb_set_sleep_tcs_want(&g_elden_pwr_arb, want != 0);
}

void elden_pwr_arbiter_note_sleep_tcs_armed(int armed)
{
    elden_pwr_arb_note_sleep_tcs_armed(&g_elden_pwr_arb, armed != 0);
}

void elden_pwr_arbiter_snapshot(EldenPwrArbiterSnapshot *out)
{
    elden_pwr_arb_snapshot(&g_elden_pwr_arb, out);
}

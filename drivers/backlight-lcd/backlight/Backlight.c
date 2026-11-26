/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Backlight.h"
#include "Aw99706.h"

static int run(EldenBacklight *backlight, EldenBacklightOperation operation,
               EldenBacklightReading *reading, EldenBacklightWait wait, void *context,
               bool diagnostic_only)
{
    if (!backlight || (unsigned)operation > EldenBacklightRestore)
        return EldenBlBadArgument;

    EldenBlPlatform *platform = &backlight->platform;
    if (platform->quarantined)
        return platform->error;
    if (operation == EldenBacklightRestore && !backlight->captured)
        return EldenBlNotCaptured;

    /* Each call borrows SE2 and reports the samples from that lease. */
    *platform = (EldenBlPlatform){.io = platform->io};
    backlight->release_error = 0;
    EldenBacklightDiagnostics *diagnostics = &backlight->diagnostics;
    *diagnostics = (EldenBacklightDiagnostics){0};
    int result = elden_bl_platform_acquire(platform);
    if (result)
        return result; /* Acquire rolls back refusals or leaves a quarantine. */

    const EldenBacklightRegisters *chip = &diagnostics->initial;
    diagnostics->initial_attempted = true;
    result = elden_aw99706_inspect(platform, &diagnostics->initial);
    diagnostics->initial_result = result;
    /* Keep this lease through the follow-up so the next transfer can
     * account for an RX completion belonging to the first inspection.
     * On cold handoff AW99706 can present transient flags 0x08 or 0x09 with open=0x3c
     * that clear to 0/0 after 100ms (observed on Root-304 & Root-305).
     * AW99706 fault registers (0x10 Flags, 0x12 Open) are Clear-on-Read (COR):
     * re-enabling LED output (0x0d: 0x78 -> 0xf8) after sleep can also latch a
     * transient non-short fault bit cleared by the initial inspection. For active
     * operations (!diagnostic_only), verify any non-short fault with one bounded
     * re-inspection under the same SE2 lease; persistent faults and shorts still fail. */
    const bool cold_transient = chip->open == 0x3c && (chip->flags == 0x08 || chip->flags == 0x09);
    const bool post_enable_ovl =
        !diagnostic_only && backlight->post_enable_ovl_pending && chip->open == 0u && chip->flags == 0x08u;
    if (wait && result == EldenBlFault && !chip->shorted &&
        (cold_transient || post_enable_ovl || !diagnostic_only)) {
        const unsigned settle_ms = cold_transient ? 100u : (post_enable_ovl ? 80u : 20u);
        if (wait(context, settle_ms)) {
            diagnostics->settled_attempted = true;
            diagnostics->settled_result = elden_aw99706_inspect(platform, &diagnostics->settled);
            if (post_enable_ovl && diagnostics->settled_result == EldenBlFault &&
                !diagnostics->settled.shorted && diagnostics->settled.open == 0u &&
                diagnostics->settled.flags == 0x08u && wait(context, 20u)) {
                diagnostics->settled_result = elden_aw99706_inspect(platform, &diagnostics->settled);
            }
            if (!diagnostic_only) {
                chip = &diagnostics->settled;
                result = diagnostics->settled_result;
            }
        }
        if (!diagnostic_only)
            backlight->post_enable_ovl_pending = false;
    } else if (!diagnostic_only && !result) {
        backlight->post_enable_ovl_pending = false;
    }
    if (!diagnostic_only && !result) {
        EldenBacklightReading observed = elden_aw99706_reading(chip);
        const bool was_enabled = observed.enabled;
        if (!backlight->captured) {
            backlight->inherited = observed;
            backlight->captured = true;
        }
        if (operation != EldenBacklightRead) {
            bool enable = operation == EldenBacklightEnable ||
                          (operation == EldenBacklightRestore && backlight->inherited.enabled);
            if (operation == EldenBacklightRestore && observed.level != backlight->inherited.level) {
                result = EldenBlVerify;
            } else if (operation == EldenBacklightEnable &&
                       observed.level != backlight->inherited.level &&
                       backlight->inherited.level > 0) {
                result = elden_aw99706_set_level(platform, chip, backlight->inherited.level,
                                                 &diagnostics->readback);
                if (!result && diagnostics->readback.valid)
                    chip = &diagnostics->readback;
            } else {
                result = elden_aw99706_set_enabled(platform, chip, enable, &diagnostics->readback);
                if (!result && diagnostics->readback.valid)
                    chip = &diagnostics->readback;
            }
            if (!result) {
                const bool now_enabled = elden_aw99706_reading(chip).enabled;
                if (!was_enabled && now_enabled)
                    backlight->post_enable_ovl_pending = true;
                else if (!now_enabled)
                    backlight->post_enable_ovl_pending = false;
            }
        }
    }

    backlight->release_error = elden_bl_platform_release(platform);
    if (backlight->release_error)
        return backlight->release_error;
    if (!result && reading)
        *reading = elden_aw99706_reading(chip);
    return result;
}

int elden_24b156_backlight_run(EldenBacklight *backlight, EldenBacklightOperation operation,
                             EldenBacklightReading *reading)
{
    return run(backlight, operation, reading, 0, 0, false);
}

int elden_24b156_backlight_run_settled(EldenBacklight *backlight, EldenBacklightOperation operation,
                                     EldenBacklightReading *reading, EldenBacklightWait wait, void *context)
{
    if (!wait)
        return EldenBlBadArgument;
    return run(backlight, operation, reading, wait, context, false);
}

int elden_24b156_backlight_diagnose(EldenBacklight *backlight, EldenBacklightWait wait,
                                  void *context)
{
    if (!wait)
        return EldenBlBadArgument;
    return run(backlight, EldenBacklightRead, 0, wait, context, true);
}

int elden_24b156_backlight_set_level(EldenBacklight *backlight, uint16_t level,
                                     EldenBacklightReading *reading, EldenBacklightWait wait, void *context)
{
    if (!backlight)
        return EldenBlBadArgument;
    if (level > 4095u)
        level = 4095u;

    EldenBlPlatform *platform = &backlight->platform;
    if (platform->quarantined)
        return platform->error;

    *platform = (EldenBlPlatform){.io = platform->io};
    backlight->release_error = 0;
    EldenBacklightDiagnostics *diagnostics = &backlight->diagnostics;
    *diagnostics = (EldenBacklightDiagnostics){0};
    int result = elden_bl_platform_acquire(platform);
    if (result)
        return result;

    const EldenBacklightRegisters *chip = &diagnostics->initial;
    diagnostics->initial_attempted = true;
    result = elden_aw99706_inspect(platform, &diagnostics->initial);
    diagnostics->initial_result = result;
    /* AW99706 fault registers (0x10 Flags, 0x12 Open) are Clear-on-Read (COR).
     * Re-enabling LED boost (0x0d: 0x78 -> 0xf8) after pm-wake can transiently
     * assert OVL (flags=0x08, open=0, short=0) during soft-start (especially at
     * higher wake brightness levels, where >20 ms soft-start re-latched OVL on
     * root-548 after v32 async touch resume removed the 230 ms delay).
     * Never retry an LED short (0x13 != 0); wait for soft-start to finish, clear
     * COR once, and confirm flags==0 on a final inspect before writing. */
    const bool cold_transient = chip->open == 0x3c && (chip->flags == 0x08 || chip->flags == 0x09);
    const bool post_enable_ovl =
        backlight->post_enable_ovl_pending && chip->open == 0u && chip->flags == 0x08u;
    if (wait && result == EldenBlFault && !chip->shorted) {
        const unsigned settle_ms = cold_transient ? 100u : (post_enable_ovl ? 80u : 20u);
        if (wait(context, settle_ms)) {
            diagnostics->settled_attempted = true;
            diagnostics->settled_result = elden_aw99706_inspect(platform, &diagnostics->settled);
            if (post_enable_ovl && diagnostics->settled_result == EldenBlFault &&
                !diagnostics->settled.shorted && diagnostics->settled.open == 0u &&
                diagnostics->settled.flags == 0x08u && wait(context, 20u)) {
                diagnostics->settled_result = elden_aw99706_inspect(platform, &diagnostics->settled);
            }
            chip = &diagnostics->settled;
            result = diagnostics->settled_result;
        }
        backlight->post_enable_ovl_pending = false;
    } else if (!result) {
        backlight->post_enable_ovl_pending = false;
    }
    if (!result) {
        const bool was_enabled = elden_aw99706_reading(chip).enabled;
        result = elden_aw99706_set_level(platform, chip, level, &diagnostics->readback);
        if (!result && diagnostics->readback.valid)
            chip = &diagnostics->readback;
        if (!result) {
            EldenBacklightReading updated = elden_aw99706_reading(chip);
            if (!was_enabled && updated.enabled)
                backlight->post_enable_ovl_pending = true;
            else if (!updated.enabled)
                backlight->post_enable_ovl_pending = false;
            if (!backlight->captured || updated.level > 0)
                backlight->inherited.level = updated.level;
            backlight->inherited.enabled = updated.enabled;
            backlight->captured = true;
        }
    }

    backlight->release_error = elden_bl_platform_release(platform);
    if (backlight->release_error)
        return backlight->release_error;
    if (!result && reading)
        *reading = elden_aw99706_reading(chip);
    return result;
}

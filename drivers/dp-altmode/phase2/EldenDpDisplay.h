/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) External DisplayPort IOMobileFramebufferLegacy Subclass (Phase 2B).
 *
 * Publishes an EXTERNAL (`isMainDisplay() == false`) SDR 8-bit BGRA IOMobileFramebufferLegacy
 * instance backed by SM8750 DPU 12.0 CTL1 + VIG2(/VIG3) + LM2(/LM3) + PP2(/PP3) + MERGE_3D_1 +
 * INTF_0 and INTF_0 VSYNC IRQ bit 25.
 *
 * Built as a late-registered object (EldenDpDisplay.late.o: __DATA,__mod_init_func removed via
 * llvm-objcopy and __GLOBAL__sub_I_EldenDpDisplay.cpp called explicitly between
 * OSMetaClass::preModLoad / postModLoad only when elden-dp >= 4).
 */
#ifndef ELDEN_DP_DISPLAY_H
#define ELDEN_DP_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EldenDpDisplayHandle EldenDpDisplayHandle;

typedef struct EldenDpDisplayCallbacks {
    void *ctx;
    /* Called on zero-copy swap submission with surface's 32-bit SMMU IOVA & byte stride. */
    int  (*flip_iova)(void *ctx, uint32_t iova, uint32_t stride);
    /* Called when a client registers/unregisters VSYNC notifications (enable INTF_0 bit 25). */
    int  (*set_vsync_irq)(void *ctx, bool enable);
    /* Map an IOSurface IOMemoryDescriptor into DPU SMMU CB1 external DP slot -> 32-bit IOVA. */
    uint32_t (*map_surface)(void *ctx, void *memory_descriptor, uint32_t width, uint32_t height, uint32_t stride);
} EldenDpDisplayCallbacks;

typedef struct EldenDpDisplayConfig {
    uint32_t width;
    uint32_t height;
    uint32_t refresh_hz;
    uint32_t dot_pitch_dpi;
    uint32_t fallback_iova;
    uint32_t fallback_stride;
    /* Optional EDID timing & monitor identity (0 -> CVT reduced-blanking defaults). */
    uint32_t h_total;
    uint32_t h_sync_width;
    uint32_t h_back_porch;
    uint32_t h_front_porch;
    uint32_t v_total;
    uint32_t v_sync_width;
    uint32_t v_back_porch;
    uint32_t v_front_porch;
    uint32_t pixel_clock_khz;
    uint32_t width_mm;
    uint32_t height_mm;
    uint16_t product_id;
    uint32_t serial_number;
    char     mfg_id[4];
    char     product_name[16];
} EldenDpDisplayConfig;

typedef struct EldenDpDisplayStats {
    uint32_t flips_submitted;
    uint32_t swaps_validated;
    uint32_t swaps_rejected;
    uint32_t swaps_completed;
    uint32_t vsyncs_delivered;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_hz;
    bool     published;
    bool     connected;
} EldenDpDisplayStats;

/* Late OSMetaClass registration + publish external EldenDpDisplay (isMainDisplay() == false). */
int  elden_dp_display_publish(const EldenDpDisplayConfig *cfg,
                              const EldenDpDisplayCallbacks *cbs,
                              EldenDpDisplayHandle **out_handle);

/* Update active mode (e.g. hotplug / mode renegotiation) and refresh IOMFBDisplayRefresh. */
int  elden_dp_display_update_mode(EldenDpDisplayHandle *handle,
                                  uint32_t width, uint32_t height, uint32_t refresh_hz);

/* Notify WindowServer / IOMFB of live DisplayPort hotplug connect (true) or disconnect (false). */
void elden_dp_display_hotplug(EldenDpDisplayHandle *handle, bool connected);

/* Deliver hardware INTF_0 VSYNC (TOP0 INTR bit 25) to IOMobileFramebufferLegacy::vsync_notify(). */
void elden_dp_display_on_vsync(EldenDpDisplayHandle *handle,
                               uint64_t timestamp, uint64_t continuous_time);

/* Read diagnostic counters. */
void elden_dp_display_get_stats(const EldenDpDisplayHandle *handle, EldenDpDisplayStats *out);

/* Clean disconnect & service teardown. */
void elden_dp_display_teardown(EldenDpDisplayHandle *handle);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_DP_DISPLAY_H */

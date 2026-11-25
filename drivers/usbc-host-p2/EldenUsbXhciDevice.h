/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C Host OTG Phase 2:
 * Native AppleUSBXHCI subclass (EldenUsbXhciDevice) + provider nub (EldenUsbXhciNub)
 * for iPadOS 27.2.1 (24B156, arm64e PAC).
 *
 * Key invariants:
 *   - Late-registered OSMetaClass (compiled with --remove-section=__DATA,__mod_init_func
 *     and --globalize-symbol=__GLOBAL__sub_I_EldenUsbXhciDevice.cpp)
 *   - Exact 24B156 AppleUSBXHCI base layout (sizeof == 0xf88, 323/323 PAC vtable verified)
 *   - 3 verified virtual overrides: slot 188 desired power (=3), slot 315 XHCI_READ64,
 *     slot 317 SM8750 hi-lo XHCI_WRITE64 quirk
 *   - Gadget-coexistence guard: elden-usb-host >= 2 required to publish; mode 0 = 100% inert
 *   - SMMU CB3 1:1 WB inner-shareable DMA for SID 0x40 + level-high GIC_SPI 133 (INTID 165)
 *   - Panic-safe teardown restoring DWC3 device role, SMMU CB3, and ELDEN-XNU console
 */
#ifndef ELDEN_USB_XHCI_DEVICE_H
#define ELDEN_USB_XHCI_DEVICE_H

#include "EldenUsbHostHw.h"
#include "EldenUsbTypecRole.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EldenUsbXhciHandle EldenUsbXhciHandle;

typedef struct {
    unsigned host_mode;               /* elden-usb-host value (>= 2 required to publish) */
    bool usb_early_active;            /* true if elden-usb-early=1 gadget console is active */
    enum EldenTypecConnector port;    /* EldenTypecConnLongEdge (0) or EldenTypecConnShortEdge (1) */
    bool apply_ptn3222_tuning;        /* apply PTN3222DUK Long-Edge C1 tuning on I2C5 0x4f */
    bool disable_ss_root_port;        /* keep USB3 SS port powered off until Phase 3 QMP PHY */
    uint32_t smmu_settle_us;          /* SMMU post-takeover fault settle window (default 20000) */
} EldenUsbXhciConfig;

typedef struct {
    bool published;
    bool smmu_active;
    bool console_released;
    uint32_t smmu_group;
    uint32_t smmu_bank;
    int smmu_in_place;
    uint32_t smmu_fault_fsr;
    uint32_t irq_count;
    uint32_t power_state;
    uint32_t enumerated_devices;
    uint32_t last_vid_pid;
    enum EldenTypecConnector active_port;
} EldenUsbXhciStats;

/* Bring up SMMU CB3 1:1 DMA, GPIO 29 mux, QSCRATCH/DWC3 host mode, SPI 165 IRQ nub,
 * late-registered AppleUSBXHCI subclass, and start the native iPadOS USB host stack.
 * Enforces gadget-coexistence policy (refuses unless host_mode >= 2 and console guard passes).
 * Returns ELDEN_USBH_OK (0) on success or negative ELDEN_USBH_ERR_* on failure (fully unwound). */
int elden_usb_xhci_device_publish(const EldenUsbXhciConfig *cfg,
                                  EldenUsbHostHw *hw,
                                  EldenUsbXhciHandle **out_handle);

/* Poll SMMU CB3 context fault register; returns non-zero CB_FSR fault mask on fault. */
uint32_t elden_usb_xhci_device_poll_fault(EldenUsbXhciHandle *handle, uint32_t *out_gfsr);

/* Snapshot live IRQ count, power state, SMMU route, and IORegistry IOUSBHostDevice enumeration. */
void elden_usb_xhci_device_get_stats(const EldenUsbXhciHandle *handle, EldenUsbXhciStats *out_stats);

/* Clean host-stack teardown: terminates usb-host0, masks SPI 165, halts xHCI, restores DWC3
 * device role + QSCRATCH + GPIO 29 mux, undoes SMMU CB3, reclaims console if released, frees handle. */
int elden_usb_xhci_device_teardown(EldenUsbXhciHandle *handle, bool restore_device_role);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_USB_XHCI_DEVICE_H */

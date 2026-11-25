/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C Host OTG Phase 2 Zero-Ctor Probe for iPadOS 27.2.1 (24B156).
 *
 * Configuration (/chosen u32 OR boot-arg):
 *   elden-usb-host:
 *     0 (default / absent) : 100% INERT (zero allocs, zero MMIO, zero kext loads, zero threads).
 *     1                    : Phase 1 strictly read-only DWC3 / QSCRATCH / xHCI / GPIO 29 / PTN3222
 *                            survey (NEVER publishes AppleUSBXHCI or disturbs gadget console).
 *     2                    : Phase 2 explicit override: releases ELDEN-XNU console if active, sets
 *                            up SMMU CB3 + SPI 165 + DWC3 host mode, late-registers and publishes
 *                            EldenUsbXhciDevice (AppleUSBXHCI subclass).
 *     >= 3                 : Phase 2 native host stack ONLY when elden-usb-early=0; refuses to
 *                            publish if elden-usb-early=1 (preserving ELDEN-XNU gadget console).
 *   elden-usb-host-port:
 *     0 (default)          : Long-Edge  (connector@0 / C1 / GPIO 29 = 0).
 *     1                    : Short-Edge (connector@1 / C2 / GPIO 29 = 1).
 *   elden-usb-host-hold:
 *     0 (default)          : Stay published until fault or disconnect.
 *     > 0                  : Bounded test window in seconds, then clean teardown & console reclaim.
 */
#ifndef ELDEN_USB_XHCI_PROBE_H
#define ELDEN_USB_XHCI_PROBE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Main boot-time probe hook (zero static ctors, __DATA_rw <= 64 B, 100% inert when mode == 0). */
void elden_usb_xhci_probe(void);

/* Feed an incoming ADSP PMIC GLINK UCSI (owner 32779) or AltMode (owner 32778) message
 * into the active Phase 2 Type-C role & orientation coordinator. Safe to call when inert. */
int elden_usb_xhci_ucsi_message(const uint8_t *data, size_t bytes, uint8_t queried_connector);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_USB_XHCI_PROBE_H */

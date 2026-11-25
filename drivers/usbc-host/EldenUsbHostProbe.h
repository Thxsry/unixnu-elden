/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C Host OTG (xHCI) Phase 1 IOKit probe for iPadOS 27.2.1 (24B156).
 *
 * Configuration (/chosen u32 OR boot-arg):
 *   elden-usb-host:
 *     0 (default / absent) : 100% inert (zero allocs, zero MMIO, zero threads).
 *     1                    : Strictly read-only DWC3 / QSCRATCH / xHCI / TLMM GPIO 29 / PTN3222DUK
 *                            survey (safe even when elden-usb-early=1 gadget console is active!).
 *     2                    : Explicit override active Phase 1 xHCI bring-up + root-hub PORTSC survey/reset
 *                            + clean host-to-safe-idle teardown (overrides elden-usb-early guard).
 *     >= 3                 : Active Phase 1 xHCI bring-up ONLY when elden-usb-early is disabled;
 *                            refuses to touch DWC3 if elden-usb-early is active.
 *   elden-usb-host-port:
 *     0 (default)          : Long-Edge  (connector@0 / C1 / GPIO 29 = 0, USB 3.2 Gen2x1 + HS + DP).
 *     1                    : Short-Edge (connector@1 / C2 / GPIO 29 = 1, USB 2.0 HS only).
 */
#ifndef ELDEN_USB_HOST_PROBE_H
#define ELDEN_USB_HOST_PROBE_H

#ifdef __cplusplus
extern "C" {
#endif

void elden_usb_host_probe(void);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_USB_HOST_PROBE_H */

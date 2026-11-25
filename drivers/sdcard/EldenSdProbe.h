/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC SM8750P microSD (sdhc_2 @ 0x08804000) kernel probe & IOBlockStorageDevice orchestrator.
 *
 * Mode gating (/chosen elden-sd OR boot-arg elden-sd):
 *   0 (default): 100% inert (zero allocations, zero threads, zero MMIO).
 *   1:           Safe read-only hardware probe (GPIO 55 CD, clocks, SDHCI caps/ver, card CID/CSD/capacity,
 *                LBA 0 MBR/GPT/FAT signature read via PIO; never writes, never modifies SMMU).
 *   2:           Full R/W IOBlockStorageDevice publication (ADMA2 64-bit over APPS SMMU SID 0x540 with
 *                clean PIO fallback + debounced GPIO 55 hot-plug monitor).
 *
 * Optional knobs (/chosen or boot-arg):
 *   elden-sd-cd-pol: 0 = active-low (default), 1 = active-high (TB322FC DTS), 2 = force-present
 *   elden-sd-pio:    1 = force PIO even in mode 2 (skips SMMU setup) */
#ifndef ELDEN_SD_PROBE_H
#define ELDEN_SD_PROBE_H

#ifdef __cplusplus
extern "C" {
#endif

void elden_sd_probe(void);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_SD_PROBE_H */

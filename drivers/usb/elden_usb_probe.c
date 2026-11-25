/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Elden (SM8750) USB read-only state probe for the native 24B156 kernel.
 *
 * Purpose: answer, from the next image's console log, what the firmware left behind that a
 * future AppleUSBXDCI/XHCI port depends on (see docs/USB-24B156-RESEARCH.md section 10.5):
 *   - which SMMU group, S2CR type and context bank stream 0x40 uses, and whether that bank
 *     is a translating stage-1 context that is already enabled,
 *   - which banks and groups are taken, so a free bank can be chosen later,
 *   - the DWC3 mode and link state (current mode, DSTS speed, DCTL, PHY config),
 *   - the USB30 GDSC/clock status,
 *   - the TLMM state of GPIO 29 (port mux: 0 = long edge, 1 = short edge) and GPIO 61
 *     (Type-C orientation).
 *
 * This file only ever reads. It performs no store to any device register, no SMMU write, no
 * TLB invalidate, no I2C or PMIC access. The only stores are to its own stack and to the
 * printf buffer. All reads are plain 32-bit loads from register blocks that existing code
 * already maps and reads (console: GCC, DWC3, QSCRATCH, SMMU IDR/SMR/S2CR; display:
 * context-bank SCTLR/TCR/TTBR0/MAIR0/FSR; UEFI repeater driver: TLMM GPIO 29). Not read by any
 * earlier code of ours: SMMU sGFSR/sGFSYNR0, the DWC3 registers other than DSTS/DCFG/DCTL,
 * and TLMM GPIO 61 (hence its own mask bit).
 *
 * Boot-arg (default absent: the probe does nothing, maps nothing, prints nothing):
 *   elden-usb-probe=<mask>   1 SMMU stream 0x40 + bank/group usage summary
 *                            2 DWC3 core/device registers and QSCRATCH
 *                            4 GCC USB30 GDSC and clocks
 *                            8 TLMM GPIO 29 (port mux)
 *                           16 additionally list every valid SMMU group (long, ~one line each)
 *                           32 TLMM GPIO 61 (orientation); never read by any earlier code of ours
 *                           15 is the usual value; 31 adds the full group map; 47 adds GPIO 61.
 *
 * Runs once, from STARTUP_SUB_EARLY_BOOT in kernel_bootstrap_thread, i.e. after the USB console
 * is already live. So the DWC3 values show the state under the running debug console (device
 * role, link speed if a host is connected), and the SMMU values show what the console accepted.
 * Output goes through printf into the console ring (256 KiB, delivered once the host captures).
 * Every line is kept below 200 characters (the USB console frames at 256 bytes).
 */
#include <stdint.h>
#include <stddef.h>
#include <kern/startup.h>
#include <kern/misc_protos.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#define PROBE_SMMU_PHYS     0x15000000ULL
#define PROBE_SMMU_BYTES    0x100000U
#define PROBE_SID           0x40U
#define PROBE_DWC_PHYS      0x0a600000ULL
#define PROBE_DWC_BYTES     0xe000U
#define PROBE_QS_PHYS       0x0a6f8000ULL   /* page of 0x0a6f8800 */
#define PROBE_QS_OFFSET     0x800U
#define PROBE_GCC_PHYS      0x139000ULL
#define PROBE_TLMM_PHYS     0x0f100000ULL
#define PROBE_TLMM_PAGE     0x1000U
#define PROBE_GPIO_MUX      29U
#define PROBE_GPIO_ORIENT   61U

static inline uint32_t
prb_rd(uintptr_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dsb ld" ::: "memory");
	return v;
}

static void
prb_smmu(uintptr_t s, int all_groups)
{
	uint32_t cr0 = prb_rd(s, 0x0), id0 = prb_rd(s, 0x20), id1 = prb_rd(s, 0x24), id2 = prb_rd(s, 0x28);
	uint32_t groups = (id0 & 255) > 128 ? 128 : (id0 & 255), banks = id1 & 255, stage2 = (id1 >> 16) & 255;
	uint32_t pages = 1u << (((id1 >> 28) & 7) + 1), pagesz64 = id1 >> 31;
	uint32_t i, b, matches = 0, valid = 0, free_slot = 0xffffffffu;
	uint64_t used[2] = { 0, 0 }, enabled[2] = { 0, 0 };

	printf("ELDEN-USBPROBE: smmu cr0=%08x id0=%08x id1=%08x id2=%08x gfsr=%08x gfsynr0=%08x\n",
	    cr0, id0, id1, id2, prb_rd(s, 0x48), prb_rd(s, 0x50));
	printf("ELDEN-USBPROBE: smmu groups=%u banks=%u stage2banks=%u pages=%u pagesz64k=%u\n",
	    groups, banks, stage2, pages, pagesz64);
	if (!groups || !banks || pagesz64 || banks > 128 || groups > 128 ||
	    (uint64_t)(pages + banks) * 4096u > PROBE_SMMU_BYTES) {
		printf("ELDEN-USBPROBE: smmu geometry not handled by this probe, stop\n");
		return;
	}
	for (i = 0; i < groups; i++) {
		uint32_t smr = prb_rd(s, 0x800 + 4 * i), s2cr = prb_rd(s, 0xc00 + 4 * i);
		uint32_t type = (s2cr >> 16) & 3, bank = s2cr & 255, mask = (smr >> 16) & 0x7fff;
		if (!(smr & 0x80000000u)) {
			if (free_slot == 0xffffffffu) {
				free_slot = i;
			}
			continue;
		}
		valid++;
		if (type == 0 && bank < 128) {
			used[bank / 64] |= 1ULL << (bank % 64);
		}
		if (all_groups) {
			printf("ELDEN-USBPROBE: group %u smr=%08x s2cr=%08x type=%u bank=%u\n", i, smr, s2cr, type, bank);
		}
		if (!(((smr ^ PROBE_SID) & 0xffff) & ~mask)) {
			matches++;
			printf("ELDEN-USBPROBE: SID0x40 match group=%u smr=%08x (id=%04x mask=%04x) s2cr=%08x type=%u(%s) cbndx=%u"
			    " privcfg=%u shcfg=%u memattr=%u\n", i, smr, smr & 0xffff, mask, s2cr, type,
			    type == 0 ? "translate" : type == 1 ? "bypass" : type == 2 ? "fault" : "reserved", bank,
			    (s2cr >> 24) & 3, (s2cr >> 8) & 3, (s2cr >> 12) & 15);
			if (type == 0 && bank < banks) {
				uintptr_t cb = s + (uintptr_t)(pages + bank) * 4096u;
				uint32_t cbar = prb_rd(s, 0x1000 + 4 * bank), cba2r = prb_rd(s, 0x1800 + 4 * bank);
				printf("ELDEN-USBPROBE: bank %u cbar=%08x(type=%u) cba2r=%08x sctlr=%08x(M=%u) tcr=%08x tcr2=%08x\n",
				    bank, cbar, (cbar >> 16) & 3, cba2r, prb_rd(cb, 0x0), prb_rd(cb, 0x0) & 1,
				    prb_rd(cb, 0x30), prb_rd(cb, 0x10));
				printf("ELDEN-USBPROBE: bank %u ttbr0=%08x%08x mair0=%08x fsr=%08x far=%08x%08x fsynr0=%08x\n",
				    bank, prb_rd(cb, 0x24), prb_rd(cb, 0x20), prb_rd(cb, 0x38), prb_rd(cb, 0x58),
				    prb_rd(cb, 0x64), prb_rd(cb, 0x60), prb_rd(cb, 0x68));
			}
		}
	}
	for (b = 0; b < banks; b++) {
		/* A bank with SCTLR.M set is translating whether or not a group points at it. */
		if (prb_rd(s, (pages + b) * 4096u) & 1u) {
			enabled[b / 64] |= 1ULL << (b % 64);
		}
	}
	printf("ELDEN-USBPROBE: smmu SID0x40 matches=%u valid_groups=%u first_free_group=%d\n",
	    matches, valid, free_slot == 0xffffffffu ? -1 : (int)free_slot);
	printf("ELDEN-USBPROBE: smmu banks used_by_translating_groups=%016llx_%016llx sctlr_M_set=%016llx_%016llx"
	    " (bit n = bank n; last bank %u is the shared bypass bank)\n",
	    used[1], used[0], enabled[1], enabled[0], banks ? banks - 1 : 0);
	for (b = 0; b < banks && b < 128; b++) {
		uint32_t cbar = prb_rd(s, 0x1000 + 4 * b);
		if ((((used[b / 64] | enabled[b / 64]) >> (b % 64)) & 1) && all_groups) {
			printf("ELDEN-USBPROBE: bank %u cbar=%08x sctlr=%08x\n", b, cbar, prb_rd(s, (pages + b) * 4096u));
		}
	}
}

static void
prb_dwc3(uintptr_t d, uintptr_t qs)
{
	uint32_t gsts = prb_rd(d, 0xc118), gctl = prb_rd(d, 0xc110), dsts = prb_rd(d, 0xc70c);
	static const char *const speed[8] = { "HS", "FS", "LS", "FS", "SS", "SSP", "?6", "?7" };
	printf("ELDEN-USBPROBE: dwc3 gsnpsid=%08x ghwparams0=%08x gctl=%08x(prtcapdir=%u) gsts=%08x(curmod=%u)\n",
	    prb_rd(d, 0xc120), prb_rd(d, 0xc140), gctl, (gctl >> 12) & 3, gsts, gsts & 3);
	printf("ELDEN-USBPROBE: dwc3 dcfg=%08x dctl=%08x devten=%08x dsts=%08x(speed=%s linkstate=%u devctrlhlt=%u coreidle=%u)\n",
	    prb_rd(d, 0xc700), prb_rd(d, 0xc704), prb_rd(d, 0xc708), dsts, speed[dsts & 7], (dsts >> 18) & 15,
	    (dsts >> 22) & 1, (dsts >> 23) & 1);
	printf("ELDEN-USBPROBE: dwc3 gusb2phycfg0=%08x gusb3pipectl0=%08x guctl1=%08x gevntcount0=%08x gevntsiz0=%08x\n",
	    prb_rd(d, 0xc200), prb_rd(d, 0xc2c0), prb_rd(d, 0xc11c), prb_rd(d, 0xc40c), prb_rd(d, 0xc408));
	printf("ELDEN-USBPROBE: qscratch +00=%08x +10=%08x +30=%08x\n", prb_rd(qs, 0x0), prb_rd(qs, 0x10), prb_rd(qs, 0x30));
}

static void
prb_gcc(uintptr_t g)
{
	printf("ELDEN-USBPROBE: gcc usb30 gdscr=%08x master_clk=%08x cfg_noc_clk=%08x aggre_clk=%08x (bit31 = clk off)\n",
	    prb_rd(g, 0x04), prb_rd(g, 0x18), prb_rd(g, 0x8c), prb_rd(g, 0x90));
}

static void
prb_tlmm(uintptr_t t, uint32_t mask)
{
	uint32_t gpios[2] = { PROBE_GPIO_MUX, PROBE_GPIO_ORIENT }, i;
	for (i = 0; i < 2; i++) {
		if (i == 0 && !(mask & 8)) {
			continue;
		}
		if (i == 1 && !(mask & 32)) {
			continue;
		}
		uintptr_t page = t + (uintptr_t)gpios[i] * PROBE_TLMM_PAGE;
		uint32_t cfg = prb_rd(page, 0x0), io = prb_rd(page, 0x4);
		printf("ELDEN-USBPROBE: tlmm gpio%u cfg=%08x(func=%u drive=%u pull=%u oe=%u) io=%08x(in=%u out=%u)\n",
		    gpios[i], cfg, (cfg >> 2) & 15, (cfg >> 6) & 7, cfg & 3, (cfg >> 9) & 1, io, io & 1, (io >> 1) & 1);
	}
	if (mask & 8) {
		uint32_t out = (prb_rd(t + (uintptr_t)PROBE_GPIO_MUX * PROBE_TLMM_PAGE, 0x4) >> 1) & 1;
		printf("ELDEN-USBPROBE: tlmm gpio29 mux out=%u => %s edge (0=long-edge/connector@0, 1=short-edge/connector@1)\n",
		    out, out ? "short" : "long");
	}
}

void elden_usb_probe_run(void);

void
elden_usb_probe_run(void)
{
	uint32_t mask = 0;
	uintptr_t va;

	if (!PE_parse_boot_argn("elden-usb-probe", &mask, sizeof(mask)) || !mask) {
		return;
	}
	printf("ELDEN-USBPROBE: begin mask=%#x (read-only)\n", mask);
	if (mask & 1) {
		va = (uintptr_t)ml_io_map(PROBE_SMMU_PHYS, PROBE_SMMU_BYTES);
		if (va) {
			prb_smmu(va, (mask & 16) != 0);
		} else {
			printf("ELDEN-USBPROBE: smmu map failed\n");
		}
	}
	if (mask & 2) {
		uintptr_t d = (uintptr_t)ml_io_map(PROBE_DWC_PHYS, PROBE_DWC_BYTES);
		uintptr_t q = (uintptr_t)ml_io_map(PROBE_QS_PHYS, 0x1000);
		if (d && q) {
			prb_dwc3(d, q + PROBE_QS_OFFSET);
		} else {
			printf("ELDEN-USBPROBE: dwc3 map failed\n");
		}
	}
	if (mask & 4) {
		va = (uintptr_t)ml_io_map(PROBE_GCC_PHYS, 0x1000);
		if (va) {
			prb_gcc(va);
		} else {
			printf("ELDEN-USBPROBE: gcc map failed\n");
		}
	}
	if (mask & (8 | 32)) {
		/* The map spans pages 0..61; only the pages of GPIO 29 and/or 61 are read, as selected. */
		uintptr_t t = (uintptr_t)ml_io_map(PROBE_TLMM_PHYS, (PROBE_GPIO_ORIENT + 1) * PROBE_TLMM_PAGE);
		if (t) {
			prb_tlmm(t, mask);
		} else {
			printf("ELDEN-USBPROBE: tlmm map failed\n");
		}
	}
	printf("ELDEN-USBPROBE: end\n");
}

STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, elden_usb_probe_run);

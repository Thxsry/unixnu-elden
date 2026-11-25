/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (SM8750P) APPS SMMU Stage-1 4K context bank + two-phase SMR driver for ADSP FastRPC compute-cb@4.
 * Pure C11, -mgeneral-regs-only, zero libc/XNU dependencies.
 *
 * Hardware layout (verified live on TB322FC APPS SMMU @ 0x15000000, size 0x100000):
 *   - IDR0 = 0x4c017e84 -> NUMSMRG = 132 (slots 0..131)
 *   - IDR1 = 0x60000053 -> 128 global pages (CB0_OFF = 0x80000, stride 0x1000), NUMCB = 83 (CB 0..82)
 *   - IDR2 = 0x00005111 -> IAS = OAS = UBS = 36-bit, PTFSV8_4KB = 1
 *   - Target CB: scan top-down 82..79 (fallback 78..9), ASID = 3 (unused; Wi-Fi=1, Iris=2)
 *   - Target SMRs: 4 exact SIDs {0x1004, 0x1044, 0x1064, 0x1084} on free slots 16..131
 *   - IOVA arena: 0x10000000 .. 0x10200000 (2 MiB, NC/MAIR0, Inner Shareable, RW, XN). */
#ifndef ELDEN_SENSORS_SMMU_H
#define ELDEN_SENSORS_SMMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_SNS_SMMU_PA            0x15000000ULL
#define ELDEN_SNS_SMMU_BYTES         0x00100000u
#define ELDEN_SNS_SMMU_MAX_SMRG      132u
#define ELDEN_SNS_SMMU_MIN_SMR_SLOT  16u  /* Never touch boot 0..6, Touch 7..8, Wi-Fi 9, Iris 10..11, Audio 12..15 */
#define ELDEN_SNS_SMMU_MIN_CB        9u   /* Never touch CB0..6, Wi-Fi CB7, Iris CB8 */
#define ELDEN_SNS_SMMU_PREF_CB_HI    82u
#define ELDEN_SNS_SMMU_PREF_CB_LO    79u
#define ELDEN_SNS_SMMU_PREF_ASID     3u

#define ELDEN_SNS_SMMU_SID_COUNT     4u
#define ELDEN_SNS_SMMU_IOVA_BASE     0x10000000u
#define ELDEN_SNS_SMMU_ARENA_BYTES   0x00200000u /* 2 MiB = 512 * 4 KiB */
#define ELDEN_SNS_SMMU_ARENA_PAGES   (ELDEN_SNS_SMMU_ARENA_BYTES / 4096u)
#define ELDEN_SNS_SMMU_PT_PAGES      3u          /* L1 + L2 + L3 for 2 MiB aligned 32-bit VA */

/* Register offsets from APPS SMMU base 0x15000000. */
#define ELDEN_SMMU_GR0_IDR0          0x0020u
#define ELDEN_SMMU_GR0_IDR1          0x0024u
#define ELDEN_SMMU_GR0_IDR2          0x0028u
#define ELDEN_SMMU_GR0_GFAR          0x0040u
#define ELDEN_SMMU_GR0_GFSR          0x0048u
#define ELDEN_SMMU_GR0_SMR(n)        (0x0800u + 4u * (n))
#define ELDEN_SMMU_GR0_S2CR(n)       (0x0c00u + 4u * (n))
#define ELDEN_SMMU_GR1_CBAR(b)       (0x1000u + 4u * (b))
#define ELDEN_SMMU_GR1_CBA2R(b)      (0x1800u + 4u * (b))

/* Context bank register offsets from CB[b] base (cb0_off + b * page_stride). */
#define ELDEN_SMMU_CB_SCTLR          0x000u
#define ELDEN_SMMU_CB_TCR2           0x010u
#define ELDEN_SMMU_CB_TTBR0          0x020u
#define ELDEN_SMMU_CB_TTBR1          0x028u
#define ELDEN_SMMU_CB_TCR            0x030u
#define ELDEN_SMMU_CB_MAIR0          0x038u
#define ELDEN_SMMU_CB_MAIR1          0x03cu
#define ELDEN_SMMU_CB_FSR            0x058u
#define ELDEN_SMMU_CB_FAR            0x060u
#define ELDEN_SMMU_CB_FSYNR0         0x068u
#define ELDEN_SMMU_CB_TLBIASID       0x610u
#define ELDEN_SMMU_CB_TLBIALL        0x618u
#define ELDEN_SMMU_CB_TLBSYNC        0x7f0u
#define ELDEN_SMMU_CB_TLBSTATUS      0x7f4u

#define ELDEN_SMMU_FSR_FAULT_MASK    0xc00001feu

typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t off);
    uint64_t (*read64)(void *ctx, uint32_t off);
    void (*write32)(void *ctx, uint32_t off, uint32_t val);
    void (*write64)(void *ctx, uint32_t off, uint64_t val);
    void (*barrier)(void *ctx);
    void (*flush_dcache)(void *ctx, const void *va, size_t bytes);
} EldenSensorsSmmuIo;

typedef struct {
    EldenSensorsSmmuIo io;
    uint32_t idr0;
    uint32_t idr1;
    uint32_t idr2;
    uint32_t num_smrg;
    uint32_t num_cb;
    uint32_t cb0_off;
    uint32_t page_stride;
    unsigned out_bits;

    uint32_t cb_index;
    uint32_t cb_off;
    uint32_t asid;
    uint32_t smr_slots[ELDEN_SNS_SMMU_SID_COUNT];
    uint16_t sids[ELDEN_SNS_SMMU_SID_COUNT];

    uint32_t iova_base;
    uint32_t arena_bytes;
    uint64_t pt_pa;
    uint32_t pt_pages_used;
    bool     configured;
} EldenSensorsSmmu;

typedef struct {
    uint32_t gfsr;
    uint64_t gfar;
    uint32_t cb_fsr;
    uint64_t cb_far;
    uint32_t cb_fsynr0;
} EldenSensorsSmmuFaults;

/* Build 3-level AArch64 4K Stage-1 page tables (32-bit VA, L1->L2->L3, NC MAIR0, Inner Shareable, RW, XN)
 * mapping [iova_base, iova_base + num_pages*4096) to page_pas[0..num_pages-1].
 * If page_pas == NULL, maps contiguously starting at contig_pa.
 * Returns 0 on success (writes pages used to *out_pt_pages), negative error otherwise. */
int elden_sensors_smmu_build_tables(uint64_t *pt_va, uint64_t pt_pa, uint32_t pt_cap_pages,
                                    unsigned out_bits, uint32_t iova_base,
                                    uint64_t contig_pa, const uint64_t *page_pas,
                                    uint32_t num_pages, uint32_t *out_pt_pages);

/* Full two-phase bring-up:
 *   1. Inspect APPS SMMU IDR0/1/2 geometry.
 *   2. Phase 1 SMR plan: assert ZERO overlap in 0..131 for {0x1004, 0x1044, 0x1064, 0x1084}, pick 4 free slots >= 16.
 *   3. Select clean CB top-down 82..79 (fallback 78..9) and unused ASID (prefer 3).
 *   4. Build & flush L1/L2/L3 4K tables mapping 2 MiB arena at ELDEN_SNS_SMMU_IOVA_BASE.
 *   5. Program CB registers, sync TLB, verify readback while disabled, enable SCTLR, verify no faults.
 *   6. Phase 2 SMR commit: write S2CR[s]=cb BEFORE SMR[s]=0x80000000|sid with barrier + readback.
 * Returns 0 on success, negative errno on failure (leaving hardware untouched on planning failure). */
int elden_sensors_smmu_setup(EldenSensorsSmmu *smmu, const EldenSensorsSmmuIo *io,
                             uint64_t *pt_va, uint64_t pt_pa, uint32_t pt_cap_pages,
                             uint32_t iova_base, uint64_t contig_pa,
                             const uint64_t *page_pas, uint32_t num_pages);

/* Read global + context-bank fault status registers for bring-up diagnostics. */
void elden_sensors_smmu_read_faults(const EldenSensorsSmmu *smmu, EldenSensorsSmmuFaults *out);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_SENSORS_SMMU_H */

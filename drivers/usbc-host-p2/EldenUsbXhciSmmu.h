/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) APPS SMMUv2 (0x15000000) SID 0x40 CB3 1:1 DMA Identity Helper.
 *
 * AppleUSBXHCI performs no cache maintenance on xHCI DMA rings/TRBs, so USB SID 0x40 requires
 * Stage-1 Normal Write-Back Inner-Shareable 1:1 identity mapping (CB3 on 24B156 TB322FC).
 *
 * Pure freestanding C11 (-mgeneral-regs-only):
 *   - Zero static mutable globals (__DATA_rw == 0 B)
 *   - Zero heap allocations
 *   - Strictly bounded TLB-sync and fault-settle polls
 *   - Safe undo restoring saved bank & S2CR registers in reverse order on failure/teardown/panic
 */
#ifndef ELDEN_USB_XHCI_SMMU_H
#define ELDEN_USB_XHCI_SMMU_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_XHCI_SMMU_MAX_GROUPS     128u
#define ELDEN_XHCI_SMMU_MAX_BANKS      128u
#define ELDEN_XHCI_SMMU_TABLE_ENTRIES  64u  /* T0SZ=28 -> 36-bit VA, level-1 1 GiB blocks (PA 2..64 GiB) */
#define ELDEN_XHCI_SMMU_WINDOW_BYTES   0x100000u

enum EldenXhciSmmuStatus {
    EldenXhciSmmuOk                = 0,
    EldenXhciSmmuBadGeometry       = -1,
    EldenXhciSmmuStreamNotFound    = -2,
    EldenXhciSmmuStreamAmbiguous   = -3,
    EldenXhciSmmuStreamTranslating = -4,
    EldenXhciSmmuNoBank            = -5,
    EldenXhciSmmuAddressWidth      = -6,
    EldenXhciSmmuReadback          = -7,
    EldenXhciSmmuFault             = -8,
    EldenXhciSmmuState             = -9,
};

typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void (*write32)(void *ctx, uint32_t offset, uint32_t value);
    void (*barrier)(void *ctx);
    void (*delay_us)(void *ctx, unsigned us);
    void (*clean_dcache)(void *ctx, const void *start, size_t bytes);
} EldenXhciSmmuOps;

typedef struct {
    uint32_t sid;              /* 0x40 on SM8750P USB30_PRIM */
    uint32_t settle_us;        /* e.g. 20000 us fault-watch settle window */
    int allow_cbar_write;      /* default 0 (refuse mutating firmware CBAR/CBA2R) */
} EldenXhciSmmuPolicy;

typedef struct {
    uint32_t cr0, id0, id1, id2;
    uint32_t groups, banks, stage2_banks, pages;
    uint32_t sid, matches, group, smr, s2cr, s2cr_type, s2cr_bank;
    int32_t chosen_bank;       /* CB3 (in_place=1) on live 24B156 TB322FC */
    int in_place;
    uint32_t ias, oas;
    int status;
} EldenXhciSmmuSurvey;

typedef struct {
    int active;
    uint32_t group, bank, pages;
    uint32_t saved_s2cr;
    uint32_t ttbr0_lo, ttbr0_hi, ttbr1_lo, ttbr1_hi;
    uint32_t tcr, tcr2, mair0, mair1, sctlr;
    uint32_t cbar, cba2r;
    int redirected, cbar_written, in_place;
    uint32_t fault_fsr, fault_gfsr;
    uint64_t table_pa;
    uint32_t rb_fail;
} EldenXhciSmmuTakeover;

/* Read-only SMMU geometry & SID 0x40 survey (zero writes). */
int elden_xhci_smmu_survey(const EldenXhciSmmuOps *ops, const EldenXhciSmmuPolicy *policy,
                           EldenXhciSmmuSurvey *out);

/* Build 64-entry L1 1 GiB WB inner-shareable identity page table (entries 2..63 mapped, 0..1 fault). */
void elden_xhci_smmu_build_identity(uint64_t *table_512);

/* Take over CB3 (or chosen free Stage-1 bank) with 1:1 identity DMA; auto-undoes on any error. */
int elden_xhci_smmu_takeover(const EldenXhciSmmuOps *ops, const EldenXhciSmmuPolicy *policy,
                             const EldenXhciSmmuSurvey *survey, uint64_t table_pa,
                             const void *table_va, EldenXhciSmmuTakeover *state);

/* Restore saved S2CR and context bank registers bit-for-bit (panic-safe, register-only). */
int elden_xhci_smmu_undo(const EldenXhciSmmuOps *ops, EldenXhciSmmuTakeover *state);

/* Read-only periodic fault poll: returns non-zero CB_FSR fault bits on context fault. */
uint32_t elden_xhci_smmu_fault_check(const EldenXhciSmmuOps *ops,
                                     const EldenXhciSmmuTakeover *state,
                                     uint32_t *out_gfsr);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_USB_XHCI_SMMU_H */

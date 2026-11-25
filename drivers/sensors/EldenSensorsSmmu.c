/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (SM8750P) APPS SMMU Stage-1 4K context bank + two-phase SMR driver for ADSP FastRPC compute-cb@4. */
#include "EldenSensorsSmmu.h"

static const uint16_t kComputeCb4Sids[ELDEN_SNS_SMMU_SID_COUNT] = {
    0x1004u, 0x1044u, 0x1064u, 0x1084u
};

/* AArch64 4K leaf descriptor attributes (identical to hardware-proven EldenWifiSmmu4K CB7/CB8):
 *   PXN|UXN = 3<<53 (non-execute), nG = 1<<11, AF = 1<<10, SH = 3<<8 (Inner Shareable),
 *   AP = 1<<6 (RW unpriv+priv), AttrIndx = 0<<2 (MAIR0[7:0]=0x44 Normal NC), TYPE = 3 (page). */
#define PTE_TABLE_DESC  3ULL
#define PTE_LEAF_NC_RW  ((3ULL << 53) | (1ULL << 11) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 3ULL)
#define PTE_ADDR_MASK   0x0000fffffffff000ULL

/* Context Bank register constants (identical to EldenWifiSmmu4KContext for 32-bit VA, 4K granule, non-coherent walk). */
#define CBAR_S1_BYPASS_S2   0x0001f300u
#define CBA2R_VA64          0x00000001u
#define TCR_32B_4K_NC_EPD1  ((2u << 30) | (1u << 23) | 0x2000u | (64u - 32u)) /* 0x80802020 */
#define MAIR0_NC_WB         0x0000ff44u
#define SCTLR_ENABLE        0x00001067u /* ASIDPNE | CFIE | CFRE | AFE | TRE | M */
#define SCTLR_REQUIRED_MASK 0x00000065u /* M | AFE | CFRE | CFIE */
#define SCTLR_RO_TOL_MASK   0x00001002u /* ASIDPNE and TRE may read 0 on some MMU-500 variants */
#define TCR2_TBI_MASK       0x00000060u /* TBI0/TBI1 may read 1 on Qualcomm MMU-500 */

static void mem_zero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = 0u;
}

static unsigned width_bits(unsigned code)
{
    switch (code) {
    case 0u: return 32u;
    case 1u: return 36u;
    case 2u: return 40u;
    case 3u: return 42u;
    case 4u: return 44u;
    case 5u: return 48u;
    default: return 0u;
    }
}

static int width_code(unsigned bits)
{
    switch (bits) {
    case 32u: return 0;
    case 36u: return 1;
    case 40u: return 2;
    case 42u: return 3;
    case 44u: return 4;
    case 48u: return 5;
    default:  return -1;
    }
}

static uint32_t rd32(const EldenSensorsSmmu *s, uint32_t off) { return s->io.read32(s->io.ctx, off); }
static uint64_t rd64(const EldenSensorsSmmu *s, uint32_t off) { return s->io.read64(s->io.ctx, off); }
static void wr32(const EldenSensorsSmmu *s, uint32_t off, uint32_t v) { s->io.write32(s->io.ctx, off, v); }
static void wr64(const EldenSensorsSmmu *s, uint32_t off, uint64_t v) { s->io.write64(s->io.ctx, off, v); }
static void dsb(const EldenSensorsSmmu *s) { s->io.barrier(s->io.ctx); }

static int sync_tlb_asid(const EldenSensorsSmmu *s, uint32_t cb_off, uint32_t asid)
{
    dsb(s);
    wr32(s, cb_off + ELDEN_SMMU_CB_TLBIASID, asid);
    wr32(s, cb_off + ELDEN_SMMU_CB_TLBSYNC, 0xffffffffu);
    dsb(s);
    for (unsigned i = 0u; i < 4096u; ++i) {
        uint32_t st = rd32(s, cb_off + ELDEN_SMMU_CB_TLBSTATUS);
        if (st == 0xffffffffu) return -5;
        if ((st & 1u) == 0u) {
            dsb(s);
            return 0;
        }
    }
    return -110;
}

int elden_sensors_smmu_build_tables(uint64_t *pt_va, uint64_t pt_pa, uint32_t pt_cap_pages,
                                    unsigned out_bits, uint32_t iova_base,
                                    uint64_t contig_pa, const uint64_t *page_pas,
                                    uint32_t num_pages, uint32_t *out_pt_pages)
{
    if (!pt_va || !num_pages || pt_cap_pages < 3u || (pt_pa & 4095ULL) || (iova_base & 4095u)) {
        return -22;
    }
    if (width_code(out_bits) < 0) return -22;
    uint64_t out_limit = 1ULL << out_bits;
    uint64_t pt_bytes  = (uint64_t)pt_cap_pages * 4096ULL;
    if (pt_pa >= out_limit || pt_bytes > out_limit - pt_pa) return -22;
    if ((uint64_t)iova_base + (uint64_t)num_pages * 4096ULL > 0x100000000ULL) return -22;

    /* Validate all physical page targets before writing anything. */
    for (uint32_t i = 0u; i < num_pages; ++i) {
        uint64_t pa = page_pas ? page_pas[i] : (contig_pa + (uint64_t)i * 4096ULL);
        if ((pa & 4095ULL) || pa >= out_limit || 4096ULL > out_limit - pa) return -22;
        if (pa >= pt_pa && pa < pt_pa + pt_bytes) return -22; /* must not alias page tables */
    }

    /* Count exact pages needed (L1 root + distinct L2s + distinct L3s). */
    uint32_t needed = 1u;
    uint32_t prev_l1 = 0xffffffffu;
    uint32_t prev_l2 = 0xffffffffu;
    for (uint32_t i = 0u; i < num_pages; ++i) {
        uint32_t va = iova_base + i * 4096u;
        uint32_t l1 = va >> 30;
        uint32_t l2 = va >> 21;
        if (l1 != prev_l1) { ++needed; prev_l1 = l1; }
        if (l2 != prev_l2) { ++needed; prev_l2 = l2; }
    }
    if (needed > pt_cap_pages) return -28;

    mem_zero(pt_va, (size_t)needed * 4096u);

    uint32_t next_page = 1u;
    for (uint32_t i = 0u; i < num_pages; ++i) {
        uint32_t va = iova_base + i * 4096u;
        uint64_t pa = page_pas ? page_pas[i] : (contig_pa + (uint64_t)i * 4096ULL);

        uint32_t l1_idx = (va >> 30) & 3u;
        if (!pt_va[l1_idx]) {
            pt_va[l1_idx] = (pt_pa + (uint64_t)next_page * 4096ULL) | PTE_TABLE_DESC;
            ++next_page;
        }
        uint32_t l2_page = (uint32_t)(((pt_va[l1_idx] & PTE_ADDR_MASK) - pt_pa) / 4096ULL);

        uint32_t l2_idx = (va >> 21) & 511u;
        uint64_t *l2_tbl = &pt_va[(size_t)l2_page * 512u];
        if (!l2_tbl[l2_idx]) {
            l2_tbl[l2_idx] = (pt_pa + (uint64_t)next_page * 4096ULL) | PTE_TABLE_DESC;
            ++next_page;
        }
        uint32_t l3_page = (uint32_t)(((l2_tbl[l2_idx] & PTE_ADDR_MASK) - pt_pa) / 4096ULL);

        uint32_t l3_idx = (va >> 12) & 511u;
        uint64_t *l3_tbl = &pt_va[(size_t)l3_page * 512u];
        l3_tbl[l3_idx] = pa | PTE_LEAF_NC_RW;
    }

    if (out_pt_pages) *out_pt_pages = next_page;
    return 0;
}

static bool cb_is_clean(const EldenSensorsSmmu *s, uint32_t cb)
{
    uint32_t cbar  = rd32(s, ELDEN_SMMU_GR1_CBAR(cb));
    uint32_t cba2r = rd32(s, ELDEN_SMMU_GR1_CBA2R(cb));
    uint32_t cb_off = s->cb0_off + cb * s->page_stride;
    uint32_t sctlr = rd32(s, cb_off + ELDEN_SMMU_CB_SCTLR);
    uint32_t fsr   = rd32(s, cb_off + ELDEN_SMMU_CB_FSR);
    if (cbar == 0xffffffffu || cba2r == 0xffffffffu || sctlr == 0xffffffffu || fsr == 0xffffffffu) {
        return false;
    }
    return cbar == 0u && cba2r == 0u && ((sctlr & 1u) == 0u) && ((fsr & ELDEN_SMMU_FSR_FAULT_MASK) == 0u);
}

static int pick_clean_cb(const EldenSensorsSmmu *s, uint32_t min_cb, uint32_t *out_cb)
{
    /* Preferred range top-down: 82..79 */
    uint32_t hi = (s->num_cb - 1u < ELDEN_SNS_SMMU_PREF_CB_HI) ? (s->num_cb - 1u) : ELDEN_SNS_SMMU_PREF_CB_HI;
    uint32_t lo = (ELDEN_SNS_SMMU_PREF_CB_LO > min_cb) ? ELDEN_SNS_SMMU_PREF_CB_LO : min_cb;
    for (uint32_t cb = hi; cb >= lo; --cb) {
        if (cb_is_clean(s, cb)) {
            *out_cb = cb;
            return 0;
        }
        if (cb == 0u) break;
    }
    /* Fallback top-down: 78..min_cb (9) */
    if (lo > min_cb) {
        for (uint32_t cb = lo - 1u; cb >= min_cb; --cb) {
            if (cb_is_clean(s, cb)) {
                *out_cb = cb;
                return 0;
            }
            if (cb == 0u) break;
        }
    }
    return -28;
}

static int pick_unused_asid(const EldenSensorsSmmu *s, uint32_t *out_asid)
{
    uint8_t used[256];
    mem_zero(used, sizeof(used));
    used[0] = 1u;

    for (uint32_t cb = 0u; cb < s->num_cb; ++cb) {
        uint32_t cb_off = s->cb0_off + cb * s->page_stride;
        uint32_t sctlr = rd32(s, cb_off + ELDEN_SMMU_CB_SCTLR);
        if (sctlr != 0xffffffffu && (sctlr & 1u)) {
            uint64_t ttbr0 = rd64(s, cb_off + ELDEN_SMMU_CB_TTBR0);
            uint32_t asid = (uint32_t)((ttbr0 >> 48) & 0xffffu);
            if (asid < 256u) used[asid] = 1u;
        }
    }
    if (!used[ELDEN_SNS_SMMU_PREF_ASID]) {
        *out_asid = ELDEN_SNS_SMMU_PREF_ASID;
        return 0;
    }
    for (uint32_t a = 1u; a < 256u; ++a) {
        if (!used[a]) {
            *out_asid = a;
            return 0;
        }
    }
    return -28;
}

int elden_sensors_smmu_setup(EldenSensorsSmmu *smmu, const EldenSensorsSmmuIo *io,
                             uint64_t *pt_va, uint64_t pt_pa, uint32_t pt_cap_pages,
                             uint32_t iova_base, uint64_t contig_pa,
                             const uint64_t *page_pas, uint32_t num_pages)
{
    if (!smmu || !io || !io->read32 || !io->read64 || !io->write32 || !io->write64 ||
        !io->barrier || !io->flush_dcache) {
        return -22;
    }
    mem_zero(smmu, sizeof(*smmu));
    smmu->io = *io;

    /* 1. Probe and validate APPS SMMU hardware geometry. */
    smmu->idr0 = rd32(smmu, ELDEN_SMMU_GR0_IDR0);
    smmu->idr1 = rd32(smmu, ELDEN_SMMU_GR0_IDR1);
    smmu->idr2 = rd32(smmu, ELDEN_SMMU_GR0_IDR2);
    if (smmu->idr0 == 0xffffffffu || smmu->idr1 == 0xffffffffu || smmu->idr2 == 0xffffffffu) return -5;
    if (!(smmu->idr0 & (1u << 30)) || !(smmu->idr2 & (1u << 12))) return -19; /* need S1TS + 4K V8 */

    uint32_t pages = 1u << (((smmu->idr1 >> 28) & 7u) + 1u);
    uint32_t stride = (smmu->idr1 >> 31) ? 65536u : 4096u;
    uint32_t num_smrg = smmu->idr0 & 0xffu;
    uint32_t num_cb   = smmu->idr1 & 0xffu;
    uint32_t num_s2   = (smmu->idr1 >> 16) & 0xffu;
    if (num_smrg == 0u || num_smrg > ELDEN_SNS_SMMU_MAX_SMRG || num_cb <= ELDEN_SNS_SMMU_MIN_CB ||
        num_cb > pages || num_s2 >= num_cb ||
        (uint64_t)(pages + num_cb) * (uint64_t)stride > ELDEN_SNS_SMMU_BYTES) {
        return -19;
    }

    unsigned ias = width_bits(smmu->idr2 & 0xfu);
    unsigned oas = width_bits((smmu->idr2 >> 4) & 0xfu);
    unsigned ubs = width_bits((smmu->idr2 >> 8) & 0xfu);
    if (!ias || !oas || ubs < 32u) return -19;
    unsigned out_bits = (ias < oas) ? ias : oas;
    int oas_code = width_code(out_bits);
    if (oas_code < 0) return -19;

    smmu->num_smrg    = num_smrg;
    smmu->num_cb      = num_cb;
    smmu->page_stride = stride;
    smmu->cb0_off     = pages * stride;
    smmu->out_bits    = out_bits;

    /* 2. Phase 1 SMR planning (ZERO writes!): assert ZERO overlap across 0..num_smrg-1,
     *    then select 4 free slots in 16..num_smrg-1. */
    uint32_t plan_slots[ELDEN_SNS_SMMU_SID_COUNT];
    for (unsigned k = 0u; k < ELDEN_SNS_SMMU_SID_COUNT; ++k) plan_slots[k] = 0xffffffffu;

    for (uint32_t slot = 0u; slot < num_smrg; ++slot) {
        uint32_t smr = rd32(smmu, ELDEN_SMMU_GR0_SMR(slot));
        if (smr == 0xffffffffu) return -5;
        if (!(smr & 0x80000000u)) continue;
        uint32_t mask = (smr >> 16) & 0x7fffu;
        uint32_t id   = smr & 0x7fffu;
        for (unsigned k = 0u; k < ELDEN_SNS_SMMU_SID_COUNT; ++k) {
            if (((id ^ kComputeCb4Sids[k]) & 0x7fffu & ~mask) == 0u) {
                return -16; /* Existing SMR overlaps compute-cb@4 SID! */
            }
        }
    }

    unsigned picked = 0u;
    for (uint32_t slot = ELDEN_SNS_SMMU_MIN_SMR_SLOT; slot < num_smrg && picked < ELDEN_SNS_SMMU_SID_COUNT; ++slot) {
        uint32_t smr = rd32(smmu, ELDEN_SMMU_GR0_SMR(slot));
        if (!(smr & 0x80000000u)) {
            plan_slots[picked++] = slot;
        }
    }
    if (picked < ELDEN_SNS_SMMU_SID_COUNT) return -28;

    /* 3. Pick clean context bank (top-down 82..79, fallback 78..9) and unused ASID (prefer 3). */
    uint32_t min_cb = (num_s2 > ELDEN_SNS_SMMU_MIN_CB) ? num_s2 : ELDEN_SNS_SMMU_MIN_CB;
    uint32_t cb = 0u;
    int rc = pick_clean_cb(smmu, min_cb, &cb);
    if (rc != 0) return rc;

    uint32_t asid = 0u;
    rc = pick_unused_asid(smmu, &asid);
    if (rc != 0) return rc;

    /* 4. Build & flush 3-level 4K Stage-1 page tables. */
    uint32_t pt_used = 0u;
    rc = elden_sensors_smmu_build_tables(pt_va, pt_pa, pt_cap_pages, out_bits,
                                         iova_base, contig_pa, page_pas, num_pages, &pt_used);
    if (rc != 0) return rc;
    io->flush_dcache(io->ctx, pt_va, (size_t)pt_used * 4096u);

    /* 5. Program disabled CB, verify readback while M=0, then enable SCTLR. */
    uint32_t cb_off = smmu->cb0_off + cb * smmu->page_stride;
    uint32_t want_tcr2 = (7u << 15) | (1u << 4) | (uint32_t)oas_code;
    uint32_t want_tcr  = TCR_32B_4K_NC_EPD1;
    uint64_t want_ttbr0 = ((uint64_t)asid << 48) | pt_pa;
    uint64_t want_ttbr1 = ((uint64_t)asid << 48);

    wr32(smmu, cb_off + ELDEN_SMMU_CB_SCTLR, 0u);
    dsb(smmu);
    wr32(smmu, ELDEN_SMMU_GR1_CBA2R(cb), CBA2R_VA64);
    wr32(smmu, ELDEN_SMMU_GR1_CBAR(cb), CBAR_S1_BYPASS_S2);
    wr32(smmu, cb_off + ELDEN_SMMU_CB_TCR2, want_tcr2);
    wr32(smmu, cb_off + ELDEN_SMMU_CB_TCR, want_tcr);
    wr64(smmu, cb_off + ELDEN_SMMU_CB_TTBR0, want_ttbr0);
    wr64(smmu, cb_off + ELDEN_SMMU_CB_TTBR1, want_ttbr1);
    wr32(smmu, cb_off + ELDEN_SMMU_CB_MAIR0, MAIR0_NC_WB);
    wr32(smmu, cb_off + ELDEN_SMMU_CB_MAIR1, 0u);
    wr32(smmu, cb_off + ELDEN_SMMU_CB_FSR, 0xffffffffu);

    rc = sync_tlb_asid(smmu, cb_off, asid);
    if (rc != 0) goto fail_disable;

    /* Verify configuration before turning M=1. */
    if (rd32(smmu, ELDEN_SMMU_GR1_CBA2R(cb)) != CBA2R_VA64 ||
        rd32(smmu, ELDEN_SMMU_GR1_CBAR(cb)) != CBAR_S1_BYPASS_S2 ||
        ((rd32(smmu, cb_off + ELDEN_SMMU_CB_TCR2) ^ want_tcr2) & ~TCR2_TBI_MASK) != 0u ||
        rd32(smmu, cb_off + ELDEN_SMMU_CB_TCR) != want_tcr ||
        rd64(smmu, cb_off + ELDEN_SMMU_CB_TTBR0) != want_ttbr0 ||
        rd64(smmu, cb_off + ELDEN_SMMU_CB_TTBR1) != want_ttbr1 ||
        rd32(smmu, cb_off + ELDEN_SMMU_CB_MAIR0) != MAIR0_NC_WB ||
        rd32(smmu, cb_off + ELDEN_SMMU_CB_MAIR1) != 0u ||
        rd32(smmu, cb_off + ELDEN_SMMU_CB_SCTLR) != 0u) {
        rc = -5;
        goto fail_disable;
    }

    dsb(smmu);
    wr32(smmu, cb_off + ELDEN_SMMU_CB_SCTLR, SCTLR_ENABLE);
    dsb(smmu);

    uint32_t obs_sctlr = rd32(smmu, cb_off + ELDEN_SMMU_CB_SCTLR);
    uint32_t obs_fsr   = rd32(smmu, cb_off + ELDEN_SMMU_CB_FSR);
    if ((obs_sctlr & SCTLR_REQUIRED_MASK) != SCTLR_REQUIRED_MASK ||
        ((obs_sctlr ^ SCTLR_ENABLE) & ~SCTLR_RO_TOL_MASK) != 0u ||
        (obs_fsr & ELDEN_SMMU_FSR_FAULT_MASK) != 0u) {
        rc = -5;
        goto fail_disable;
    }

    /* 6. Phase 2 SMR commit: write S2CR[slot] = cb BEFORE SMR[slot] = 0x80000000 | sid. */
    for (unsigned k = 0u; k < ELDEN_SNS_SMMU_SID_COUNT; ++k) {
        uint32_t slot = plan_slots[k];
        uint32_t smr_val = 0x80000000u | (uint32_t)kComputeCb4Sids[k];

        wr32(smmu, ELDEN_SMMU_GR0_S2CR(slot), cb);
        dsb(smmu);
        if (rd32(smmu, ELDEN_SMMU_GR0_S2CR(slot)) != cb) {
            rc = -5;
            goto fail_rollback_smrs;
        }
        wr32(smmu, ELDEN_SMMU_GR0_SMR(slot), smr_val);
        dsb(smmu);
        if (rd32(smmu, ELDEN_SMMU_GR0_SMR(slot)) != smr_val ||
            rd32(smmu, ELDEN_SMMU_GR0_S2CR(slot)) != cb) {
            rc = -5;
            goto fail_rollback_smrs;
        }
        smmu->smr_slots[k] = slot;
        smmu->sids[k]      = kComputeCb4Sids[k];
    }

    smmu->cb_index      = cb;
    smmu->cb_off        = cb_off;
    smmu->asid          = asid;
    smmu->iova_base     = iova_base;
    smmu->arena_bytes   = num_pages * 4096u;
    smmu->pt_pa         = pt_pa;
    smmu->pt_pages_used = pt_used;
    smmu->configured    = true;
    return 0;

fail_rollback_smrs:
    for (unsigned k = 0u; k < ELDEN_SNS_SMMU_SID_COUNT; ++k) {
        if (smmu->smr_slots[k] >= ELDEN_SNS_SMMU_MIN_SMR_SLOT) {
            wr32(smmu, ELDEN_SMMU_GR0_SMR(smmu->smr_slots[k]), 0u);
            dsb(smmu);
            wr32(smmu, ELDEN_SMMU_GR0_S2CR(smmu->smr_slots[k]), 0u);
            dsb(smmu);
        }
    }
fail_disable:
    wr32(smmu, cb_off + ELDEN_SMMU_CB_SCTLR, 0u);
    dsb(smmu);
    (void)sync_tlb_asid(smmu, cb_off, asid);
    return rc;
}

void elden_sensors_smmu_read_faults(const EldenSensorsSmmu *smmu, EldenSensorsSmmuFaults *out)
{
    if (!out) return;
    mem_zero(out, sizeof(*out));
    if (!smmu || !smmu->io.read32 || !smmu->io.read64) return;
    out->gfsr = rd32(smmu, ELDEN_SMMU_GR0_GFSR);
    out->gfar = rd64(smmu, ELDEN_SMMU_GR0_GFAR);
    if (smmu->configured) {
        out->cb_fsr    = rd32(smmu, smmu->cb_off + ELDEN_SMMU_CB_FSR);
        out->cb_far    = rd64(smmu, smmu->cb_off + ELDEN_SMMU_CB_FAR);
        out->cb_fsynr0 = rd32(smmu, smmu->cb_off + ELDEN_SMMU_CB_FSYNR0);
    }
}

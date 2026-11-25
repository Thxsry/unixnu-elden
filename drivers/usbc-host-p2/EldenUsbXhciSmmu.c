/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) APPS SMMUv2 (0x15000000) SID 0x40 CB3 1:1 DMA Identity Implementation.
 * Pure freestanding C11: zero globals, zero heap, bounded polls. */
#include "EldenUsbXhciSmmu.h"
#include <string.h>

enum {
    kSmmuCr0        = 0x0000u,
    kSmmuId0        = 0x0020u,
    kSmmuId1        = 0x0024u,
    kSmmuId2        = 0x0028u,
    kSmmuGfsr       = 0x0048u,
    kSmmuSmr        = 0x0800u,
    kSmmuS2cr       = 0x0c00u,
    kSmmuCbar       = 0x1000u,
    kSmmuCba2r      = 0x1800u,
    kCbSctlr        = 0x0000u,
    kCbTcr2         = 0x0010u,
    kCbTtbr0        = 0x0020u,
    kCbTtbr1        = 0x0028u,
    kCbTcr          = 0x0030u,
    kCbMair0        = 0x0038u,
    kCbMair1        = 0x003cu,
    kCbFsr          = 0x0058u,
    kCbTlbiAll      = 0x0618u,
    kCbTlbSync      = 0x07f0u,
    kCbTlbStatus    = 0x07f4u,
};

#define SMMU_FAULT_BITS   0xc00001feu
#define SMMU_SCTLR_ON     (1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12))
#define SMMU_TCR_IDENTITY (28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23))
#define SMMU_MAIR_WB      0xffu
#define SMMU_TCR2_OWNED   (7u | (7u << 15))

static uint32_t s_rd(const EldenXhciSmmuOps *o, uint32_t off) { return o->read32(o->ctx, off); }
static void s_wr(const EldenXhciSmmuOps *o, uint32_t off, uint32_t v) { o->write32(o->ctx, off, v); }
static uint32_t s_cb_base(uint32_t pages, uint32_t bank) { return (pages + bank) * 4096u; }

int elden_xhci_smmu_survey(const EldenXhciSmmuOps *ops, const EldenXhciSmmuPolicy *policy,
                           EldenXhciSmmuSurvey *out)
{
    uint64_t used[2] = { 0, 0 };
    uint64_t enabled[2] = { 0, 0 };
    uint8_t refs[ELDEN_XHCI_SMMU_MAX_BANKS];

    if (!ops || !ops->read32 || !policy || !out) {
        return EldenXhciSmmuState;
    }

    memset(out, 0, sizeof(*out));
    memset(refs, 0, sizeof(refs));
    out->sid = policy->sid;
    out->chosen_bank = -1;

    out->cr0 = s_rd(ops, kSmmuCr0);
    out->id0 = s_rd(ops, kSmmuId0);
    out->id1 = s_rd(ops, kSmmuId1);
    out->id2 = s_rd(ops, kSmmuId2);

    out->groups = out->id0 & 0xffu;
    if (out->groups > ELDEN_XHCI_SMMU_MAX_GROUPS) out->groups = ELDEN_XHCI_SMMU_MAX_GROUPS;
    out->banks        = out->id1 & 0xffu;
    out->stage2_banks = (out->id1 >> 16) & 0xffu;
    out->pages        = 1u << (((out->id1 >> 28) & 7u) + 1u);
    out->ias          = out->id2 & 0xfu;
    out->oas          = (out->id2 >> 4) & 0xfu;

    if ((out->cr0 & 9u) != 0u ||
        (out->id0 & 0x48000000u) != 0x48000000u ||
        (out->id2 & 0x1000u) == 0u ||
        (out->id1 & 0x80000000u) != 0u ||
        out->groups == 0u || out->banks < 3u || out->banks > ELDEN_XHCI_SMMU_MAX_BANKS ||
        out->stage2_banks > out->banks ||
        (uint64_t)(out->pages + out->banks) * 4096u > ELDEN_XHCI_SMMU_WINDOW_BYTES) {
        return out->status = EldenXhciSmmuBadGeometry;
    }

    if (out->ias < 1u || out->oas < 1u || out->ias > 5u || out->oas > 5u) {
        return out->status = EldenXhciSmmuAddressWidth;
    }

    uint32_t match_group = 0u;
    for (uint32_t g = 0u; g < out->groups; ++g) {
        const uint32_t smr  = s_rd(ops, kSmmuSmr + 4u * g);
        const uint32_t s2cr = s_rd(ops, kSmmuS2cr + 4u * g);
        if ((smr & 0x80000000u) == 0u) continue;

        const uint32_t type = (s2cr >> 16) & 3u;
        const uint32_t bank = s2cr & 0xffu;
        if (type == 0u && bank < ELDEN_XHCI_SMMU_MAX_BANKS) {
            used[bank / 64u] |= 1ULL << (bank % 64u);
            if (refs[bank] < 255u) ++refs[bank];
        }

        const uint32_t mask = (smr >> 16) & 0x7fffu;
        if ((((smr ^ policy->sid) & 0xffffu) & ~mask) == 0u) {
            ++out->matches;
            match_group = g;
            out->smr = smr;
            out->s2cr = s2cr;
            if (mask != 0u) out->matches += 1000u; /* refuse shared wildcard group */
        }
    }

    for (uint32_t b = 0u; b < out->banks; ++b) {
        if (s_rd(ops, s_cb_base(out->pages, b) + kCbSctlr) & 1u) {
            enabled[b / 64u] |= 1ULL << (b % 64u);
        }
    }

    if (out->matches == 0u) return out->status = EldenXhciSmmuStreamNotFound;
    if (out->matches != 1u) return out->status = EldenXhciSmmuStreamAmbiguous;

    out->group     = match_group;
    out->s2cr_type = (out->s2cr >> 16) & 3u;
    out->s2cr_bank = out->s2cr & 0xffu;

    if (out->s2cr_type == 0u) {
        /* Case (b): Stream already points to a dedicated disabled Stage-1 AArch64 bank
         * (live 24B156 TB322FC firmware state: group 3 -> CB3, SCTLR.M=0). */
        const uint32_t b = out->s2cr_bank;
        if (b >= out->stage2_banks && b < out->banks && refs[b] == 1u &&
            ((enabled[b / 64u] >> (b % 64u)) & 1ULL) == 0ULL &&
            ((s_rd(ops, kSmmuCbar + 4u * b) >> 16) & 3u) == 1u &&
            (s_rd(ops, kSmmuCba2r + 4u * b) & 1u) != 0u) {
            out->in_place = 1;
            out->chosen_bank = (int32_t)b;
            return out->status = EldenXhciSmmuOk;
        }
        return out->status = EldenXhciSmmuStreamTranslating;
    }

    /* Case (a): Bypass/fault stream; pick highest free disabled Stage-1 bank (excluding last bank). */
    for (uint32_t b = out->banks - 1u; b-- > out->stage2_banks;) {
        if (((used[b / 64u] | enabled[b / 64u]) >> (b % 64u)) & 1ULL) continue;
        const uint32_t cbar  = s_rd(ops, kSmmuCbar + 4u * b);
        const uint32_t cba2r = s_rd(ops, kSmmuCba2r + 4u * b);
        if (!policy->allow_cbar_write && (((cbar >> 16) & 3u) != 1u || (cba2r & 1u) == 0u)) {
            continue;
        }
        out->chosen_bank = (int32_t)b;
        break;
    }

    return out->status = (out->chosen_bank < 0) ? EldenXhciSmmuNoBank : EldenXhciSmmuOk;
}

void elden_xhci_smmu_build_identity(uint64_t *table_512)
{
    if (!table_512) return;
    memset(table_512, 0, ELDEN_XHCI_SMMU_TABLE_ENTRIES * sizeof(uint64_t));
    /* Entries 2..63 map 1 GiB blocks PA 2 GiB..64 GiB: AF=1, SH=3 (IS), AP[1]=1 (RW), AttrIdx=0 (WB), Block=1. */
    for (uint64_t i = 2u; i < ELDEN_XHCI_SMMU_TABLE_ENTRIES; ++i) {
        table_512[i] = (i << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
    }
}

static int smmu_tlb_flush(const EldenXhciSmmuOps *o, uint32_t cb)
{
    s_wr(o, cb + kCbTlbiAll, 0u);
    s_wr(o, cb + kCbTlbSync, 0u);
    if (o->barrier) o->barrier(o->ctx);
    for (unsigned i = 0u; i < 1000u; ++i) {
        if ((s_rd(o, cb + kCbTlbStatus) & 1u) == 0u) return 0;
        if (o->delay_us) o->delay_us(o->ctx, 10u);
    }
    return -1;
}

static void smmu_restore_bank(const EldenXhciSmmuOps *o, EldenXhciSmmuTakeover *t)
{
    const uint32_t cb = s_cb_base(t->pages, t->bank);
    s_wr(o, cb + kCbSctlr, t->sctlr);
    if (o->barrier) o->barrier(o->ctx);
    s_wr(o, cb + kCbTtbr0, t->ttbr0_lo);
    s_wr(o, cb + kCbTtbr0 + 4u, t->ttbr0_hi);
    s_wr(o, cb + kCbTtbr1, t->ttbr1_lo);
    s_wr(o, cb + kCbTtbr1 + 4u, t->ttbr1_hi);
    s_wr(o, cb + kCbTcr, t->tcr);
    s_wr(o, cb + kCbTcr2, t->tcr2);
    s_wr(o, cb + kCbMair0, t->mair0);
    s_wr(o, cb + kCbMair1, t->mair1);
    if (o->barrier) o->barrier(o->ctx);
    (void)smmu_tlb_flush(o, cb);
    const uint32_t fsr = s_rd(o, cb + kCbFsr);
    if (fsr & SMMU_FAULT_BITS) {
        s_wr(o, cb + kCbFsr, fsr);
    }
    if (t->cbar_written) {
        s_wr(o, kSmmuCba2r + 4u * t->bank, t->cba2r);
        s_wr(o, kSmmuCbar + 4u * t->bank, t->cbar);
        t->cbar_written = 0;
    }
    if (o->barrier) o->barrier(o->ctx);
}

int elden_xhci_smmu_undo(const EldenXhciSmmuOps *ops, EldenXhciSmmuTakeover *state)
{
    if (!ops || !ops->read32 || !ops->write32 || !state || !state->active) {
        return EldenXhciSmmuState;
    }
    const uint32_t cb = s_cb_base(state->pages, state->bank);
    if (state->redirected) {
        s_wr(ops, kSmmuS2cr + 4u * state->group, state->saved_s2cr);
        if (ops->barrier) ops->barrier(ops->ctx);
        state->redirected = 0;
    }
    smmu_restore_bank(ops, state);
    state->active = 0;
    if (s_rd(ops, kSmmuS2cr + 4u * state->group) != state->saved_s2cr ||
        (s_rd(ops, cb + kCbSctlr) & 1u) != (state->sctlr & 1u)) {
        return EldenXhciSmmuReadback;
    }
    return EldenXhciSmmuOk;
}

int elden_xhci_smmu_takeover(const EldenXhciSmmuOps *ops, const EldenXhciSmmuPolicy *policy,
                             const EldenXhciSmmuSurvey *survey, uint64_t table_pa,
                             const void *table_va, EldenXhciSmmuTakeover *state)
{
    if (!ops || !ops->read32 || !ops->write32 || !policy || !survey || !state) {
        return EldenXhciSmmuState;
    }
    memset(state, 0, sizeof(*state));
    if (survey->status != EldenXhciSmmuOk || survey->chosen_bank < 0) {
        return (survey->status != EldenXhciSmmuOk) ? survey->status : EldenXhciSmmuState;
    }
    if ((table_pa & 4095ULL) != 0ULL || table_pa >= (1ULL << 36) || !table_va) {
        return EldenXhciSmmuAddressWidth;
    }

    const uint32_t bank = (uint32_t)survey->chosen_bank;
    const uint32_t cb   = s_cb_base(survey->pages, bank);
    if (s_rd(ops, kSmmuSmr + 4u * survey->group) != survey->smr ||
        s_rd(ops, kSmmuS2cr + 4u * survey->group) != survey->s2cr ||
        (s_rd(ops, cb + kCbSctlr) & 1u) != 0u) {
        return EldenXhciSmmuState;
    }

    if (ops->clean_dcache) {
        ops->clean_dcache(ops->ctx, table_va, ELDEN_XHCI_SMMU_TABLE_ENTRIES * sizeof(uint64_t));
    }

    state->in_place   = survey->in_place;
    state->group      = survey->group;
    state->bank       = bank;
    state->pages      = survey->pages;
    state->saved_s2cr = survey->s2cr;
    state->table_pa   = table_pa;
    state->ttbr0_lo   = s_rd(ops, cb + kCbTtbr0);
    state->ttbr0_hi   = s_rd(ops, cb + kCbTtbr0 + 4u);
    state->ttbr1_lo   = s_rd(ops, cb + kCbTtbr1);
    state->ttbr1_hi   = s_rd(ops, cb + kCbTtbr1 + 4u);
    state->tcr        = s_rd(ops, cb + kCbTcr);
    state->tcr2       = s_rd(ops, cb + kCbTcr2);
    state->mair0      = s_rd(ops, cb + kCbMair0);
    state->mair1      = s_rd(ops, cb + kCbMair1);
    state->sctlr      = s_rd(ops, cb + kCbSctlr);
    state->cbar       = s_rd(ops, kSmmuCbar + 4u * bank);
    state->cba2r      = s_rd(ops, kSmmuCba2r + 4u * bank);
    const uint32_t gfsr0 = s_rd(ops, kSmmuGfsr);
    state->active = 1;

    if (policy->allow_cbar_write && !survey->in_place) {
        s_wr(ops, kSmmuCba2r + 4u * bank, 1u);
        s_wr(ops, kSmmuCbar + 4u * bank, (1u << 16) | (0xfu << 12) | (3u << 8));
        state->cbar_written = 1;
    }

    const uint32_t pasize = (survey->oas >= 2u) ? 2u : 1u;
    const uint32_t want_tcr2 = (state->tcr2 & ~SMMU_TCR2_OWNED) | pasize | (7u << 15);
    const uint32_t lo_pa = (uint32_t)table_pa;
    const uint32_t hi_pa = (uint32_t)(table_pa >> 32);

    s_wr(ops, cb + kCbTcr2, want_tcr2);
    s_wr(ops, cb + kCbTcr, SMMU_TCR_IDENTITY);
    s_wr(ops, cb + kCbTtbr0, lo_pa);
    s_wr(ops, cb + kCbTtbr0 + 4u, hi_pa);
    s_wr(ops, cb + kCbTtbr1, 0u);
    s_wr(ops, cb + kCbTtbr1 + 4u, 0u);
    s_wr(ops, cb + kCbMair0, SMMU_MAIR_WB);
    s_wr(ops, cb + kCbMair1, 0u);
    if (ops->barrier) ops->barrier(ops->ctx);

    if (s_rd(ops, cb + kCbTtbr0) != lo_pa)               state->rb_fail |= (1u << 0);
    if (s_rd(ops, cb + kCbTtbr0 + 4u) != hi_pa)          state->rb_fail |= (1u << 1);
    if (s_rd(ops, cb + kCbTcr) != SMMU_TCR_IDENTITY)     state->rb_fail |= (1u << 2);
    if (s_rd(ops, cb + kCbMair0) != SMMU_MAIR_WB)        state->rb_fail |= (1u << 3);
    if ((s_rd(ops, cb + kCbTcr2) & 7u) != pasize)        state->rb_fail |= (1u << 4);
    if (state->rb_fail == 0u && smmu_tlb_flush(ops, cb) != 0) state->rb_fail |= (1u << 6);

    if (state->rb_fail == 0u) {
        const uint32_t fsr = s_rd(ops, cb + kCbFsr);
        if (fsr & SMMU_FAULT_BITS) s_wr(ops, cb + kCbFsr, fsr);
        s_wr(ops, cb + kCbSctlr, SMMU_SCTLR_ON);
        if (ops->barrier) ops->barrier(ops->ctx);
        if ((s_rd(ops, cb + kCbSctlr) & 1u) == 0u) state->rb_fail |= (1u << 5);
    }

    if (state->rb_fail != 0u) {
        (void)elden_xhci_smmu_undo(ops, state);
        return EldenXhciSmmuReadback;
    }

    const uint32_t new_s2cr = (survey->s2cr & ~(0x30000u | 0xffu)) | bank;
    if (!survey->in_place) {
        s_wr(ops, kSmmuS2cr + 4u * survey->group, new_s2cr);
        if (ops->barrier) ops->barrier(ops->ctx);
        state->redirected = 1;
    }
    if (s_rd(ops, kSmmuS2cr + 4u * survey->group) != new_s2cr ||
        s_rd(ops, kSmmuSmr + 4u * survey->group) != survey->smr) {
        (void)elden_xhci_smmu_undo(ops, state);
        return EldenXhciSmmuReadback;
    }

    for (uint32_t waited = 0u; waited < policy->settle_us; waited += 1000u) {
        if (ops->delay_us) ops->delay_us(ops->ctx, 1000u);
        state->fault_fsr  = s_rd(ops, cb + kCbFsr) & SMMU_FAULT_BITS;
        state->fault_gfsr = s_rd(ops, kSmmuGfsr) & ~gfsr0;
        if (state->fault_fsr || state->fault_gfsr) {
            (void)elden_xhci_smmu_undo(ops, state);
            return EldenXhciSmmuFault;
        }
    }

    return EldenXhciSmmuOk;
}

uint32_t elden_xhci_smmu_fault_check(const EldenXhciSmmuOps *ops,
                                     const EldenXhciSmmuTakeover *state,
                                     uint32_t *out_gfsr)
{
    if (!ops || !ops->read32 || !state || !state->active) return 0u;
    const uint32_t fsr = s_rd(ops, s_cb_base(state->pages, state->bank) + kCbFsr) & SMMU_FAULT_BITS;
    if (out_gfsr) *out_gfsr = s_rd(ops, kSmmuGfsr);
    return fsr;
}

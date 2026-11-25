/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Dynamic APPS SMMU (0x15000000) domain selector for Elden 24B156.
 * Preserves live boot slots 0..7 (including UFS SID 0x60 CB0, DPU SID 0x800 CB2,
 * and Touch SE-DMA slot 7) and boot banks 0..6; selects free slot >= 8 (slot 8)
 * and free bank >= 7 + unused ASID for WCN7861 PCIe0 SID 0x1401. */
#include "Select.h"
#include "EldenTouchBoard.h"
#include <stddef.h>

static int rd(const EldenSmmuSelectIo *io, EldenSmmuSelection *s, uint32_t off, uint32_t *v)
{
    if ((off & 3u) || off >= 0x100000u) return -22;
    int rc = io->admit(io->context);
    if (rc) return rc;
    s->last_offset = off;
    *v = UINT32_MAX;
    s->reads++;
    rc = io->read32(io->context, off, v);
    s->last_value = *v;
    if (rc) return rc;
    if (*v == UINT32_MAX) return -5;
    return io->admit(io->context);
}

static int fail(EldenSmmuSelection *s, int error)
{
    s->error = error;
    s->ready = 0;
    return error;
}

int elden_smmu_select_boot_domain(const EldenSmmuSelectIo *io, EldenSmmuSelection *s)
{
    if (!io || !io->admit || !io->read32 || !s) return -22;
    *s = (EldenSmmuSelection){0};
    int rc;
    uint32_t value = 0;

    s->stage = 1;
    if ((rc = rd(io, s, 0x00u, &s->cr0)) ||
        (rc = rd(io, s, 0x20u, &s->id0)) ||
        (rc = rd(io, s, 0x24u, &s->id1)) ||
        (rc = rd(io, s, 0x28u, &s->id2)))
        return fail(s, rc);
    if ((s->cr0 & 1u) != 0u || s->id0 != ELDEN_TOUCH_DMA_ID0 ||
        s->id1 != ELDEN_TOUCH_DMA_ID1 || s->id2 != ELDEN_TOUCH_DMA_ID2)
        return fail(s, -95);
    if ((rc = rd(io, s, 0x48u, &value))) return fail(s, rc);
    if (value) return fail(s, -5);

    /* Stage 2: Scan all SMR slots. Never touch slots 0..7 (or any live slot such as Touch QUP slot 8);
     * confirm SID 0x1401 is not already mapped; select the first completely unused slot >= 8. */
    s->stage = 2;
    unsigned slot = ELDEN_TOUCH_DMA_SLOTS;
    for (unsigned i = 0; i < ELDEN_TOUCH_DMA_SLOTS; i++) {
        uint32_t smr = 0, s2cr = 0;
        if ((rc = rd(io, s, 0x800u + 4u * i, &smr)) ||
            (rc = rd(io, s, 0xc00u + 4u * i, &s2cr)))
            return fail(s, rc);
        if ((smr & 0x80000000u) && ((smr & 0x7fffu) == 0x1401u))
            return fail(s, -16);
        if (i >= 8u && slot == ELDEN_TOUCH_DMA_SLOTS &&
            smr == 0u && s2cr == ELDEN_TOUCH_DMA_UNUSED_S2CR) {
            slot = i;
        }
    }
    if (slot == ELDEN_TOUCH_DMA_SLOTS) return fail(s, -28);

    /* Stage 3: Read CBAR/CBA2R for all 83 context banks; leave banks 0..6 strictly untouched. */
    s->stage = 3;
    uint32_t cbar[ELDEN_TOUCH_DMA_BANKS];
    uint32_t cba2r[ELDEN_TOUCH_DMA_BANKS];
    for (unsigned i = 0; i < ELDEN_TOUCH_DMA_BANKS; i++) {
        if ((rc = rd(io, s, 0x1000u + 4u * i, &cbar[i])) ||
            (rc = rd(io, s, 0x1800u + 4u * i, &cba2r[i])))
            return fail(s, rc);
    }

    /* Stage 4: Collect all live ASIDs across active banks; pick first clean unused bank >= 7. */
    s->stage = 4;
    unsigned bank = ELDEN_TOUCH_DMA_BANKS;
    unsigned char used[256] = {0};
    for (unsigned i = 0; i < ELDEN_TOUCH_DMA_BANKS; i++) {
        uint32_t cb = ELDEN_TOUCH_DMA_CB0_OFFSET + 4096u * i;
        uint32_t sctlr = 0, fsr = 0;
        if ((rc = rd(io, s, cb, &sctlr)) || (rc = rd(io, s, cb + 0x58u, &fsr)))
            return fail(s, rc);
        if (i == 0u) {
            s->cb0_sctlr = sctlr;
            if (sctlr & 1u) return fail(s, -95); /* Preserve UFS bypass CB0 */
        }
        if (sctlr & 1u) {
            uint32_t high0 = 0, high1 = 0;
            if ((rc = rd(io, s, cb + 0x24u, &high0)) || (rc = rd(io, s, cb + 0x2cu, &high1)))
                return fail(s, rc);
            unsigned a = high0 >> 16, b = high1 >> 16;
            if (a < 256u) used[a] = 1;
            if (b < 256u) used[b] = 1;
        } else if (i >= 7u && bank == ELDEN_TOUCH_DMA_BANKS &&
                   cbar[i] == 0u && cba2r[i] == 0u && !(fsr & 0xc00001feu)) {
            bank = i;
            s->selected_sctlr = sctlr;
            s->selected_fsr = fsr;
        }
    }
    if (bank == ELDEN_TOUCH_DMA_BANKS) return fail(s, -28);

    s->stage = 5;
    for (unsigned asid = 1u; asid < 256u; asid++) {
        if (!used[asid]) { s->asid = asid; break; }
    }
    if (!s->asid) return fail(s, -28);
    if ((rc = io->admit(io->context))) return fail(s, rc);

    s->route = (EldenSmmuBootRoute){ slot, bank, 0x80001401u, bank, 0x1f300u, 1u };
    s->stage = 6;
    s->ready = 1;
    return 0;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C DisplayPort Alt-Mode Phase 1 XNU/IOKit Probe
 * for iPadOS 27.2.1 (24B156).
 *
 * Safety & footprint invariants:
 *   1. 100% INERT by default unless /chosen "elden-dp" >= 1 OR boot-arg "elden-dp >= 1".
 *      mode=1: strictly read-only MDSS DP0 / QMP Combo PHY / DISP_CC / TLMM GPIO 61 survey.
 *      mode=2: full Phase 1 QMP PHY + AUX DPCD + EDID 1.4/CTA-861 read & parse +
 *              DP 1.4 CR+EQ Link Training + integer MSA/TU calculation + clean teardown.
 *   2. Zero static C++ constructors (__mod_init_func == 0, zero __GLOBAL__sub_I_*).
 *   3. Zero FP/SIMD instructions (-mgeneral-regs-only).
 *   4. ALL runtime state heap-allocated via IOMallocZeroData (__DATA_rw <= 64 B).
 */
#include "EldenDpProbe.h"
#include "EldenDpLink.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

namespace {

struct DpProbeState {
    unsigned mode;
    unsigned pinOverride;
    unsigned orientOverride;

    IOMemoryMap *maps[EldenDpWinCount];
    uintptr_t    bases[EldenDpWinCount];
    uint32_t     sizes[EldenDpWinCount];
    IOMemoryMap *gccMap;
    uintptr_t    gccBase;

    bool allowMdssAhb;
    bool allowDpAux;
    bool allowDpLink;
    bool allowQmpPhy;

    EldenDpHw              hw;
    EldenDpPhySurvey       survey;
    EldenDpCaps            caps;
    uint8_t                edidRaw[ELDEN_DP_EDID_MAX_BLOCKS * ELDEN_DP_EDID_BLOCK_BYTES];
    uint8_t                edidBlocks;
    EldenDpEdidInfo        edid;
    EldenDpLinkTrainResult train;
    EldenDpMsaTuConfig     msa;
};

/* Total __DATA_rw in this TU: 12 bytes (4 B gStarted + 8 B gSummaryPtr). */
static volatile uint32_t gStarted;
static EldenDpProbeSummary *gSummaryPtr;

static unsigned readConfigU32(const char *key, unsigned fallback)
{
    unsigned v = fallback;
    DTEntry chosen = nullptr;
    if (key && SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
        const void *prop = nullptr;
        unsigned int size = 0;
        if (SecureDTGetProperty(chosen, key, &prop, &size) == kSuccess &&
            prop && size >= sizeof(uint32_t)) {
            uint32_t raw = 0;
            memcpy(&raw, prop, sizeof(raw));
            return (unsigned)raw;
        }
    }
    if (key && PE_parse_boot_argn(key, &v, sizeof(v))) {
        return v;
    }
    return fallback;
}

static void unmapWindows(DpProbeState *st)
{
    for (unsigned i = 0; i < EldenDpWinCount; ++i) {
        OSSafeReleaseNULL(st->maps[i]);
        st->bases[i] = 0;
        st->sizes[i] = 0;
    }
    OSSafeReleaseNULL(st->gccMap);
    st->gccBase = 0;
}

static bool mapWindows(DpProbeState *st)
{
    static const struct {
        uint64_t pa;
        uint32_t mapBytes;
        uint32_t pageOff;
        uint32_t winBytes;
    } kWinDesc[EldenDpWinCount] = {
        [EldenDpWinMdssTop]    = { ELDEN_MDSS_TOP_PA,    ELDEN_MDSS_TOP_BYTES,   0u,                     ELDEN_MDSS_TOP_BYTES   },
        [EldenDpWinDpAhb]      = { ELDEN_DP0_AHB_PA,     0x1000u,                0u,                     ELDEN_DP0_AHB_BYTES    },
        [EldenDpWinDpAux]      = { ELDEN_DP0_AUX_PAGE_PA,0x1000u,                ELDEN_DP0_AUX_PAGE_OFF, ELDEN_DP0_AUX_BYTES    },
        [EldenDpWinDpLink]     = { ELDEN_DP0_LINK_PA,    0x1000u,                0u,                     ELDEN_DP0_LINK_BYTES   },
        [EldenDpWinDpP0]       = { ELDEN_DP0_P0_PA,      0x1000u,                0u,                     ELDEN_DP0_P0_BYTES     },
        [EldenDpWinQmpPhy]     = { ELDEN_QMP_PHY_PA,     ELDEN_QMP_PHY_BYTES,    0u,                     ELDEN_QMP_PHY_BYTES    },
        [EldenDpWinDispcc]     = { ELDEN_DISPCC_PA,      ELDEN_DISPCC_BYTES,     0u,                     ELDEN_DISPCC_BYTES     },
        [EldenDpWinTlmmOrient] = { ELDEN_TLMM_ORIENT_PA, ELDEN_TLMM_GPIO_STRIDE, 0u,                     ELDEN_TLMM_GPIO_STRIDE },
    };

    for (unsigned i = 0; i < EldenDpWinCount; ++i) {
        IODeviceMemory *mem = IODeviceMemory::withRange(kWinDesc[i].pa, kWinDesc[i].mapBytes);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        const uintptr_t va = map ? map->getVirtualAddress() : 0;
        if (!va || (va & 3u) || map->getPhysicalAddress() != kWinDesc[i].pa ||
            map->getLength() < kWinDesc[i].mapBytes) {
            OSSafeReleaseNULL(map);
            unmapWindows(st);
            return false;
        }
        st->maps[i]  = map;
        st->bases[i] = va + kWinDesc[i].pageOff;
        st->sizes[i] = kWinDesc[i].winBytes;
    }

    IODeviceMemory *gccMem = IODeviceMemory::withRange(ELDEN_GCC_PA, ELDEN_GCC_BYTES);
    IOMemoryMap *gccMap = gccMem ? gccMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(gccMem);
    const uintptr_t gccVa = gccMap ? gccMap->getVirtualAddress() : 0;
    if (!gccVa || (gccVa & 3u) || gccMap->getPhysicalAddress() != ELDEN_GCC_PA ||
        gccMap->getLength() < ELDEN_GCC_BYTES) {
        OSSafeReleaseNULL(gccMap);
        unmapWindows(st);
        return false;
    }
    st->gccMap  = gccMap;
    st->gccBase = gccVa;
    return true;
}

static uint32_t gccRead32(const DpProbeState *st, uint32_t off)
{
    if (!st->gccBase || (off & 3u) || off + 4u > ELDEN_GCC_BYTES) return UINT32_MAX;
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->gccBase + off) : "memory");
    return v;
}

static uint32_t hwRead32(void *ctx, enum EldenDpWin w, uint32_t off)
{
    auto *st = static_cast<DpProbeState *>(ctx);
    const unsigned idx = (unsigned)w;
    if (idx >= EldenDpWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return UINT32_MAX;
    }
    /* Guard against SError / NOC hang when surveying unclocked DP / QMP domains in read-only mode. */
    if (st->mode == 1u) {
        if ((w == EldenDpWinMdssTop || w == EldenDpWinDpAhb) && !st->allowMdssAhb) return 0xdeadc101u;
        if (w == EldenDpWinDpAux && !st->allowDpAux) return 0xdeadc102u;
        if ((w == EldenDpWinDpLink || w == EldenDpWinDpP0) && !st->allowDpLink) return 0xdeadc103u;
        if (w == EldenDpWinQmpPhy && !st->allowQmpPhy) return 0xdeadc104u;
    }
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return v;
}

static void hwWrite32(void *ctx, enum EldenDpWin w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<DpProbeState *>(ctx);
    const unsigned idx = (unsigned)w;
    if (idx >= EldenDpWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return;
    }
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(st->bases[idx] + off) : "memory");
}

static void hwDelayUs(void *, unsigned us)
{
    if (us >= 2000u) IOSleep(us / 1000u);
    else IODelay(us);
}

static void hwBarrier(void *)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static enum EldenDpPinAssignment choosePinAssignment(unsigned overrideVal)
{
    switch (overrideVal) {
    case 2u: return EldenDpPinAssignD;
    case 3u: return EldenDpPinAssignE;
    default: return EldenDpPinAssignC;
    }
}

static enum EldenDpOrientation chooseOrientation(unsigned overrideVal, enum EldenDpOrientation detected)
{
    if (overrideVal == 1u) return EldenDpOrientNormal;
    if (overrideVal == 2u) return EldenDpOrientFlipped;
    return detected;
}

static void publishSummary(const EldenDpProbeSummary &src)
{
    auto *dst = static_cast<EldenDpProbeSummary *>(IOMallocZeroData(sizeof(EldenDpProbeSummary)));
    if (!dst) return;
    memcpy(dst, &src, sizeof(src));
    EldenDpProbeSummary *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gSummaryPtr, &expected, dst, false,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        IOFreeData(dst, sizeof(EldenDpProbeSummary));
    }
}

static void runProbeThread(void *arg, wait_result_t)
{
    auto *st = static_cast<DpProbeState *>(arg);
    EldenDpProbeSummary sum;
    memset(&sum, 0, sizeof(sum));
    sum.mode      = st->mode;
    sum.survey_rc = ELDEN_DP_ERR_IO;
    sum.phy_rc    = ELDEN_DP_ERR_NODEV;
    sum.aux_rc    = ELDEN_DP_ERR_NODEV;
    sum.edid_rc   = ELDEN_DP_ERR_NODEV;
    sum.train_rc  = ELDEN_DP_ERR_NODEV;

    static const EldenDpOps kOps = {
        .read32   = hwRead32,
        .write32  = hwWrite32,
        .delay_us = hwDelayUs,
        .barrier  = hwBarrier,
    };
    st->hw.ops = &kOps;
    st->hw.ctx = st;

    if (!mapWindows(st)) {
        printf("ELDEN-DP: MMIO map failed (mode=%u)\n", st->mode);
        publishSummary(sum);
        IOFreeData(st, sizeof(*st));
        thread_terminate(current_thread());
        return;
    }

    /* Step 1: Strictly read-only clock-gate check BEFORE touching MDSS DP0 or QMP PHY MMIO. */
    const uint32_t dispGdsc   = hwRead32(st, EldenDpWinDispcc, ELDEN_DISPCC_MDSS_GDSCR);
    const uint32_t dispAhb    = hwRead32(st, EldenDpWinDispcc, ELDEN_DISPCC_MDSS_AHB_CBCR);
    const uint32_t dispAux    = hwRead32(st, EldenDpWinDispcc, ELDEN_DISPCC_DPTX0_AUX_CBCR);
    const uint32_t dispLink   = hwRead32(st, EldenDpWinDispcc, ELDEN_DISPCC_DPTX0_LINK_CBCR);
    const uint32_t gccPhyGdsc = gccRead32(st, ELDEN_GCC_USB3_PHY_GDSCR);
    const uint32_t gccComAux  = gccRead32(st, ELDEN_GCC_USB3_PRIM_PHY_COM_AUX_CBCR);
    const uint32_t gccAux     = gccRead32(st, ELDEN_GCC_USB3_PRIM_PHY_AUX_CBCR);

    st->allowMdssAhb = (dispGdsc != UINT32_MAX) && ((dispGdsc & ELDEN_GDSCR_PWR_ON) != 0u) &&
                       (dispAhb != UINT32_MAX) && ((dispAhb & ELDEN_CBCR_CLK_OFF) == 0u);
    st->allowDpAux   = st->allowMdssAhb && (dispAux != UINT32_MAX) && ((dispAux & ELDEN_CBCR_CLK_OFF) == 0u);
    st->allowDpLink  = st->allowMdssAhb && (dispLink != UINT32_MAX) && ((dispLink & ELDEN_CBCR_CLK_OFF) == 0u);
    st->allowQmpPhy  = (gccPhyGdsc != UINT32_MAX) && ((gccPhyGdsc & ELDEN_GDSCR_PWR_ON) != 0u) &&
                       (gccComAux != UINT32_MAX) && ((gccComAux & ELDEN_CBCR_CLK_OFF) == 0u);

    printf("ELDEN-DP: clk-gates mdss_ahb=%u dp_aux=%u dp_link=%u qmp_phy=%u "
           "(gcc_phy_gdsc=%08x com_aux=%08x aux=%08x)\n",
           (unsigned)st->allowMdssAhb, (unsigned)st->allowDpAux,
           (unsigned)st->allowDpLink, (unsigned)st->allowQmpPhy,
           gccPhyGdsc, gccComAux, gccAux);

    /* Step 1b: Strictly read-only hardware survey (mode >= 1). */
    sum.survey_rc = elden_dp_phy_read_survey(&st->hw, &st->survey);
    sum.dp_hw_version = st->survey.dp_hw_version;
    sum.hpd_state = st->allowDpAux ? elden_dp_aux_read_hpd_state(&st->hw) : DP_HPD_STATE_DISCONNECTED;

    const enum EldenDpOrientation orient = chooseOrientation(st->orientOverride, st->survey.detected_orient);
    const enum EldenDpPinAssignment pin  = choosePinAssignment(st->pinOverride);
    sum.orientation_flipped = (orient == EldenDpOrientFlipped) ? 1u : 0u;
    sum.pin_assignment      = (uint8_t)pin;

    printf("ELDEN-DP: survey rc=%d mode=%u mdss=%08x intr=%08x dp_ver=%08x hpd=%u phy_rev=%08x com=%08x/%08x phy_st=%08x\n",
           sum.survey_rc, st->mode, st->survey.mdss_hw_version, st->survey.mdss_hw_intr_status,
           st->survey.dp_hw_version, sum.hpd_state, st->survey.phy_rev_id,
           st->survey.com_phy_mode, st->survey.com_typec_ctrl, st->survey.dp_phy_status);
    printf("ELDEN-DP: dispcc gdsc=%08x ahb=%08x aux=%08x link=%08x pix0=%08x gpio61=%08x/%08x orient=%s pin=%u\n",
           st->survey.dispcc_mdss_gdscr, st->survey.dispcc_ahb_cbcr,
           st->survey.dispcc_aux_cbcr, st->survey.dispcc_link_cbcr, st->survey.dispcc_pixel0_cbcr,
           st->survey.tlmm_orient_cfg, st->survey.tlmm_orient_io,
           (orient == EldenDpOrientFlipped) ? "flipped" : "normal", (unsigned)pin);

    /* Step 2: Active Phase 1 bring-up + DPCD + EDID + Link Training + Clean Teardown (mode >= 2). */
    if (st->mode >= 2u) {
        const bool preserveUsb3 = elden_dp_phy_pin_is_combo(pin);
        const uint8_t maxPinLanes = elden_dp_phy_pin_max_lanes(pin);

        sum.phy_rc = elden_dp_phy_com_init(&st->hw, orient, pin);
        if (sum.phy_rc == ELDEN_DP_OK) {
            sum.aux_rc = elden_dp_aux_init(&st->hw);
        }
        if (sum.aux_rc == ELDEN_DP_OK) {
            sum.aux_rc = elden_dp_read_caps(&st->hw, &st->caps);
        }
        if (sum.aux_rc == ELDEN_DP_OK) {
            sum.dpcd_rev = st->caps.dpcd_rev;
            printf("ELDEN-DP: DPCD rev=0x%02x max_rate=%u kHz max_lanes=%u enh=%u tps3=%u tps4=%u assr=%u\n",
                   (unsigned)st->caps.dpcd_rev, st->caps.max_link_rate_khz,
                   (unsigned)st->caps.max_lanes, (unsigned)st->caps.enhanced_framing,
                   (unsigned)st->caps.tps3_supported, (unsigned)st->caps.tps4_supported,
                   (unsigned)st->caps.assr_supported);

            sum.edid_rc = elden_dp_aux_read_edid(&st->hw, st->edidRaw, ELDEN_DP_EDID_MAX_BLOCKS, &st->edidBlocks);
            if (sum.edid_rc == ELDEN_DP_OK) {
                sum.edid_rc = elden_dp_edid_parse(st->edidRaw,
                                                  (size_t)st->edidBlocks * ELDEN_DP_EDID_BLOCK_BYTES,
                                                  &st->edid);
            }
            if (sum.edid_rc == ELDEN_DP_OK && st->edid.mode_count > 0u) {
                const EldenDpVideoMode &pm = st->edid.modes[st->edid.preferred_mode_idx];
                sum.edid_blocks     = st->edidBlocks;
                sum.edid_bpc        = st->edid.color_bit_depth ? st->edid.color_bit_depth : 8u;
                sum.edid_width      = pm.h_active;
                sum.edid_height     = pm.v_active;
                sum.edid_refresh_hz = pm.refresh_hz;
                printf("ELDEN-DP: EDID mfg=%s name='%s' blocks=%u bpc=%u color=0x%x hdr=%u(eotf=0x%x) pref=%ux%u@%uHz(%u kHz)\n",
                       st->edid.manufacturer, st->edid.monitor_name, (unsigned)st->edidBlocks,
                       (unsigned)sum.edid_bpc, st->edid.color_flags,
                       (unsigned)st->edid.hdr_present, (unsigned)st->edid.hdr_eotf_mask,
                       (unsigned)pm.h_active, (unsigned)pm.v_active, (unsigned)pm.refresh_hz,
                       pm.pixel_clock_khz);
            } else {
                printf("ELDEN-DP: EDID read/parse rc=%d blocks=%u\n", sum.edid_rc, (unsigned)st->edidBlocks);
            }

            uint8_t wantLanes = (st->caps.max_lanes < maxPinLanes) ? st->caps.max_lanes : maxPinLanes;
            sum.train_rc = elden_dp_link_train(&st->hw, &st->caps,
                                               st->caps.max_link_rate_khz, wantLanes,
                                               orient, &st->train);
            if (sum.train_rc == ELDEN_DP_OK) {
                sum.trained_rate_khz = st->train.link_rate_khz;
                sum.trained_lanes    = st->train.lane_count;
                printf("ELDEN-DP: Link Trained rate=%u kHz lanes=%u tps%u fallbacks=%u cr=%u eq=%u v0=%u p0=%u\n",
                       st->train.link_rate_khz, (unsigned)st->train.lane_count,
                       (unsigned)st->train.tps_eq_pattern, (unsigned)st->train.fallback_steps,
                       (unsigned)st->train.cr_attempts, (unsigned)st->train.eq_attempts,
                       (unsigned)st->train.v_swing[0], (unsigned)st->train.pre_emph[0]);

                if (sum.edid_rc == ELDEN_DP_OK && st->edid.mode_count > 0u) {
                    const EldenDpVideoMode &pm = st->edid.modes[st->edid.preferred_mode_idx];
                    int msaRc = elden_dp_calc_msa_tu(&pm, st->train.link_rate_khz,
                                                     st->train.lane_count, 8u,
                                                     st->train.enhanced_framing != 0u,
                                                     st->train.assr_enabled != 0u,
                                                     &st->msa);
                    if (msaRc == ELDEN_DP_OK) {
                        (void)elden_dp_program_msa_tu(&st->hw, &st->msa);
                        printf("ELDEN-DP: MSA programmed mvid=%u nvid=%u tu=%u vbl=%u delay=%u\n",
                               st->msa.mvid, st->msa.nvid, st->msa.tu_size,
                               st->msa.valid_boundary_link, st->msa.delay_start_link);
                    }
                }
            } else {
                printf("ELDEN-DP: Link Training failed rc=%d\n", sum.train_rc);
            }
        } else {
            printf("ELDEN-DP: PHY/AUX init or DPCD read failed phy_rc=%d aux_rc=%d xfers=%u defers=%u nacks=%u tout=%u\n",
                   sum.phy_rc, sum.aux_rc, st->hw.aux_xfers, st->hw.aux_defers,
                   st->hw.aux_nacks, st->hw.aux_timeouts);
        }

        /* Clean teardown back to safe idle so Phase 1 leaves hardware quiescent. */
        elden_dp_mainlink_disable(&st->hw);
        elden_dp_aux_disable(&st->hw);
        (void)elden_dp_phy_power_off(&st->hw, preserveUsb3);
        printf("ELDEN-DP: clean teardown complete (preserve_usb3=%u)\n", (unsigned)preserveUsb3);
    }

    publishSummary(sum);
    unmapWindows(st);
    IOFreeData(st, sizeof(*st));
    thread_terminate(current_thread());
}

} /* namespace */

extern "C" void elden_dp_probe(void)
{
    const unsigned mode = readConfigU32("elden-dp", 0u);
    if (mode == 0u) {
        return; /* 100% inert by default: zero MMIO, zero allocs, zero threads. */
    }

    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }

    auto *st = static_cast<DpProbeState *>(IOMallocZeroData(sizeof(DpProbeState)));
    if (!st) {
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return;
    }
    st->mode           = mode;
    st->pinOverride    = readConfigU32("elden-dp-pin", 0u);
    st->orientOverride = readConfigU32("elden-dp-orient", 0u);

    thread_t thr = nullptr;
    if (kernel_thread_start(runProbeThread, st, &thr) == KERN_SUCCESS && thr) {
        thread_deallocate(thr);
    } else {
        IOFreeData(st, sizeof(*st));
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
    }
}

extern "C" int elden_dp_probe_summary(EldenDpProbeSummary *out)
{
    if (!out) return ELDEN_DP_ERR_INVAL;
    EldenDpProbeSummary *p = __atomic_load_n(&gSummaryPtr, __ATOMIC_ACQUIRE);
    if (!p) return ELDEN_DP_ERR_NODEV;
    memcpy(out, p, sizeof(*out));
    return ELDEN_DP_OK;
}

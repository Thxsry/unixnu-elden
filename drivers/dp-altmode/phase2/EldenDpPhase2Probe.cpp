/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) DisplayPort Alt-Mode Phase 2A / 2B Zero-Ctor Coordinator Probe
 * for iPadOS 27.2.1 (24B156).
 *
 * Modes (boot-arg or /chosen "elden-dp"):
 *   0 (default): 100% inert (zero MMIO, zero threads, zero allocations)
 *   1: Strictly read-only hardware survey
 *   2: Phase 1 QMP PHY + AUX + DPCD + EDID + Link Train + teardown
 *   3: Phase 2A RPMh (ldog3/ldod2/mmcx) + DISP_CC DPTX0_* clocks + FSA4480 @ 0x43 + DP_P0 TPG self-test
 *   4: Phase 2B full external display: Phase 2A + DPU 12.0 CTL1/VIG2-3/LM2-3/PP2-3/MERGE_3D_1/INTF_0
 *      + VSYNC IRQ bit 25 + late-registered EldenDpDisplay (isMainDisplay() == false)
 *
 * Exports weak-compatible PMIC GLINK hooks consumed by EldenBattery24B156 demux patch:
 *   - `elden_dp_pan_notify(const uint8_t *msg, size_t bytes)`
 *   - `elden_usbc_pan_consumer_active(void)`
 *
 * Footprint & safety invariants:
 *   - Zero static C++ constructors (__DATA,__mod_init_func == 0, zero __GLOBAL__sub_I_)
 *   - __DATA_rw <= 64 B (all runtime state heap-allocated via IOMallocZeroData)
 *   - Zero FP/SIMD instructions (-mgeneral-regs-only)
 */
#include "EldenDpDisplay.h"
#include "EldenDpDpu.h"
#include "EldenDpPhase2A.h"
#include "EldenFsa4480.h"
#include "EldenI2c5Dma.h"
#include "EldenUsbcGlinkDemux.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
__attribute__((weak)) volatile uint32_t sm8750_rpmh_drv2_owner;
void flush_dcache64(addr64_t addr, unsigned count, int phys);
void invalidate_dcache64(addr64_t addr, unsigned count, int phys);
uint64_t mach_continuous_time(void);
}

namespace {

static constexpr uint64_t kRpmhRscDrv2Pa = 0x17a20000ULL; /* SM8750 APPS RSC DRV2 */
static constexpr uint32_t kRpmhRscBytes  = 0x00010000u;

struct DpPhase2State {
    unsigned mode;
    unsigned widebus;
    unsigned holdSeconds;

    IOLock *eventLock;
    bool    panDirty;
    EldenUsbcPanEvent lastPan;

    /* MMIO mappings */
    IOMemoryMap *dpMaps[EldenDpWinCount];
    uintptr_t    dpBases[EldenDpWinCount];
    uint32_t     dpSizes[EldenDpWinCount];

    IOMemoryMap *p2aMaps[EldenDpP2AWinCount];
    uintptr_t    p2aBases[EldenDpP2AWinCount];
    uint32_t     p2aSizes[EldenDpP2AWinCount];

    IOMemoryMap *i2cMaps[EldenI2c5WinCount];
    uintptr_t    i2cBases[EldenI2c5WinCount];
    uint32_t     i2cSizes[EldenI2c5WinCount];

    IOMemoryMap *dpuMaps[EldenDpDpuWinCount];
    uintptr_t    dpuBases[EldenDpDpuWinCount];
    uint32_t     dpuSizes[EldenDpDpuWinCount];

    IOBufferMemoryDescriptor *i2cDmaDesc;
    EldenI2c5DmaBuf           i2cDmaBuf;

    EldenDpHw           dpHw;
    EldenI2c5Bus        i2c5;
    EldenFsa4480Dev     fsaLong;
    EldenDpPhase2AState p2a;
    EldenDpDpuState     dpu;
    EldenDpDisplayHandle *display;
};

/* Total __DATA_rw in this TU: 12 bytes (4 B gStarted + 8 B gState). */
static volatile uint32_t gStarted;
static DpPhase2State *volatile gState;

static unsigned readConfigU32(const char *key, unsigned fallback)
{
    unsigned v = fallback;
    if (key && PE_parse_boot_argn(key, &v, sizeof(v))) {
        return v;
    }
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
    return fallback;
}

static bool mapRange(uint64_t pa, uint32_t mapBytes, uint32_t pageOff, uint32_t winBytes,
                     IOMemoryMap **outMap, uintptr_t *outBase, uint32_t *outSize)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, mapBytes);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    const uintptr_t va = map ? map->getVirtualAddress() : 0;
    if (!va || (va & 3u) || map->getPhysicalAddress() != pa || map->getLength() < mapBytes) {
        OSSafeReleaseNULL(map);
        return false;
    }
    *outMap  = map;
    *outBase = va + pageOff;
    *outSize = winBytes;
    return true;
}

static void unmapAll(DpPhase2State *st)
{
    for (unsigned i = 0; i < EldenDpWinCount; ++i)    OSSafeReleaseNULL(st->dpMaps[i]);
    for (unsigned i = 0; i < EldenDpP2AWinCount; ++i) OSSafeReleaseNULL(st->p2aMaps[i]);
    for (unsigned i = 0; i < EldenI2c5WinCount; ++i)  OSSafeReleaseNULL(st->i2cMaps[i]);
    for (unsigned i = 0; i < EldenDpDpuWinCount; ++i) OSSafeReleaseNULL(st->dpuMaps[i]);
    if (st->i2cDmaDesc) {
        st->i2cDmaDesc->complete();
        OSSafeReleaseNULL(st->i2cDmaDesc);
    }
}

static uint32_t mmioRd32(uintptr_t base, uint32_t size, uint32_t off)
{
    if (!base || (off & 3u) || off + 4u > size) return UINT32_MAX;
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}

static void mmioWr32(uintptr_t base, uint32_t size, uint32_t off, uint32_t val)
{
    if (!base || (off & 3u) || off + 4u > size) return;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(base + off) : "memory");
}

static void delayUs(void *, unsigned us)
{
    if (us >= 2000u) IOSleep(us / 1000u);
    else IODelay(us);
}

static void barrier(void *) { __asm__ volatile("dsb sy" ::: "memory"); }

static uint32_t dpRead32(void *ctx, enum EldenDpWin w, uint32_t off)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    return ((unsigned)w < EldenDpWinCount) ? mmioRd32(st->dpBases[w], st->dpSizes[w], off) : UINT32_MAX;
}

static void dpWrite32(void *ctx, enum EldenDpWin w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    if ((unsigned)w < EldenDpWinCount) mmioWr32(st->dpBases[w], st->dpSizes[w], off, val);
}

static uint32_t p2aRead32(void *ctx, enum EldenDpP2AWin w, uint32_t off)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    return ((unsigned)w < EldenDpP2AWinCount) ? mmioRd32(st->p2aBases[w], st->p2aSizes[w], off) : UINT32_MAX;
}

static void p2aWrite32(void *ctx, enum EldenDpP2AWin w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    if ((unsigned)w < EldenDpP2AWinCount) mmioWr32(st->p2aBases[w], st->p2aSizes[w], off, val);
}

static uint32_t i2cRead32(void *ctx, enum EldenI2c5Win w, uint32_t off)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    return ((unsigned)w < EldenI2c5WinCount) ? mmioRd32(st->i2cBases[w], st->i2cSizes[w], off) : UINT32_MAX;
}

static void i2cWrite32(void *ctx, enum EldenI2c5Win w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    if ((unsigned)w < EldenI2c5WinCount) mmioWr32(st->i2cBases[w], st->i2cSizes[w], off, val);
}

static uint32_t dpuRead32(void *ctx, enum EldenDpDpuWin w, uint32_t off)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    return ((unsigned)w < EldenDpDpuWinCount) ? mmioRd32(st->dpuBases[w], st->dpuSizes[w], off) : UINT32_MAX;
}

static void dpuWrite32(void *ctx, enum EldenDpDpuWin w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    if ((unsigned)w < EldenDpDpuWinCount) mmioWr32(st->dpuBases[w], st->dpuSizes[w], off, val);
}

static int gccLock(void *, bool acquire)
{
    if (!acquire) {
        uint32_t exp = ELDEN_I2C5_GCC_OWNER_TAG;
        return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &exp, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
    }
    for (unsigned i = 0; i < 500u; ++i) {
        uint32_t exp = 0u;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &exp, ELDEN_I2C5_GCC_OWNER_TAG,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
        IODelay(10);
    }
    return -16;
}

static int rpmhLock(void *, bool acquire)
{
    if (!acquire) {
        uint32_t exp = ELDEN_DP_RPMH_OWNER_TAG;
        return __atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &exp, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
    }
    for (unsigned i = 0; i < 500u; ++i) {
        uint32_t exp = 0u;
        if (__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &exp, ELDEN_DP_RPMH_OWNER_TAG,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
        IODelay(10);
    }
    return -16;
}

static void cacheClean(void *, uint64_t phys, uint32_t len)
{
    flush_dcache64((addr64_t)phys, len < 64u ? 64u : len, 1);
}

static void cacheInval(void *, uint64_t phys, uint32_t len)
{
    invalidate_dcache64((addr64_t)phys, len < 64u ? 64u : len, 1);
}

static int fsaI2cRead8(void *ctx, uint8_t addr7, uint8_t reg, uint8_t *out)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    return elden_i2c5_read8(&st->i2c5, addr7, reg, out);
}

static int fsaI2cWrite8(void *ctx, uint8_t addr7, uint8_t reg, uint8_t val)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    return elden_i2c5_write8(&st->i2c5, addr7, reg, val);
}

static int dpuFlipCb(void *ctx, uint32_t iova, uint32_t stride)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    return elden_dp_dpu_flip(&st->dpu, iova, stride, false);
}

static int dpuVsyncIrqCb(void *ctx, bool enable)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    return elden_dp_dpu_vsync_irq_enable(&st->dpu, enable);
}

static bool mapAllWindows(DpPhase2State *st)
{
    static const struct { uint64_t pa; uint32_t mapB; uint32_t off; uint32_t winB; } kDp[EldenDpWinCount] = {
        { ELDEN_MDSS_TOP_PA,     ELDEN_MDSS_TOP_BYTES,   0u,                     ELDEN_MDSS_TOP_BYTES   },
        { ELDEN_DP0_AHB_PA,      0x1000u,                0u,                     ELDEN_DP0_AHB_BYTES    },
        { ELDEN_DP0_AUX_PAGE_PA, 0x1000u,                ELDEN_DP0_AUX_PAGE_OFF, ELDEN_DP0_AUX_BYTES    },
        { ELDEN_DP0_LINK_PA,     0x1000u,                0u,                     ELDEN_DP0_LINK_BYTES   },
        { ELDEN_DP0_P0_PA,       0x1000u,                0u,                     ELDEN_DP0_P0_BYTES     },
        { ELDEN_QMP_PHY_PA,      ELDEN_QMP_PHY_BYTES,    0u,                     ELDEN_QMP_PHY_BYTES    },
        { ELDEN_DISPCC_PA,       ELDEN_DISPCC_BYTES,     0u,                     ELDEN_DISPCC_BYTES     },
        { ELDEN_TLMM_ORIENT_PA,  ELDEN_TLMM_GPIO_STRIDE, 0u,                     ELDEN_TLMM_GPIO_STRIDE },
    };
    for (unsigned i = 0; i < EldenDpWinCount; ++i) {
        if (!mapRange(kDp[i].pa, kDp[i].mapB, kDp[i].off, kDp[i].winB,
                      &st->dpMaps[i], &st->dpBases[i], &st->dpSizes[i])) return false;
    }

    static const struct { uint64_t pa; uint32_t bytes; } kP2A[EldenDpP2AWinCount] = {
        { ELDEN_GCC_PA,    ELDEN_GCC_BYTES    },
        { ELDEN_TCSRCC_PA, ELDEN_TCSRCC_BYTES },
        { kRpmhRscDrv2Pa,  kRpmhRscBytes      },
    };
    for (unsigned i = 0; i < EldenDpP2AWinCount; ++i) {
        if (!mapRange(kP2A[i].pa, kP2A[i].bytes, 0u, kP2A[i].bytes,
                      &st->p2aMaps[i], &st->p2aBases[i], &st->p2aSizes[i])) return false;
    }

    static const struct { uint64_t pa; uint32_t bytes; } kI2c[EldenI2c5WinCount] = {
        { ELDEN_I2C5_SE_PA,       ELDEN_I2C5_SE_BYTES    },
        { ELDEN_I2C5_GCC_PA,      ELDEN_I2C5_GCC_BYTES   },
        { ELDEN_I2C5_TLMM_SDA_PA, ELDEN_I2C5_TLMM_STRIDE },
        { ELDEN_I2C5_TLMM_SCL_PA, ELDEN_I2C5_TLMM_STRIDE },
    };
    for (unsigned i = 0; i < EldenI2c5WinCount; ++i) {
        if (!mapRange(kI2c[i].pa, kI2c[i].bytes, 0u, kI2c[i].bytes,
                      &st->i2cMaps[i], &st->i2cBases[i], &st->i2cSizes[i])) return false;
    }

    static const struct { uint64_t pa; uint32_t bytes; } kDpu[EldenDpDpuWinCount] = {
        { ELDEN_DPU_MDP_TOP_PA,  ELDEN_DPU_MDP_TOP_BYTES },
        { ELDEN_DPU_CTL1_PA,     ELDEN_DPU_CTL_BYTES     },
        { ELDEN_DPU_VIG2_PA,     ELDEN_DPU_VIG_BYTES     },
        { ELDEN_DPU_VIG3_PA,     ELDEN_DPU_VIG_BYTES     },
        { ELDEN_DPU_LM2_PA,      ELDEN_DPU_LM_BYTES      },
        { ELDEN_DPU_LM3_PA,      ELDEN_DPU_LM_BYTES      },
        { ELDEN_DPU_PP2_PA,      ELDEN_DPU_PP_BYTES      },
        { ELDEN_DPU_PP3_PA,      ELDEN_DPU_PP_BYTES      },
        { ELDEN_DPU_MERGE3D1_PA, ELDEN_DPU_MERGE3D_BYTES },
        { ELDEN_DPU_INTF0_PA,    ELDEN_DPU_INTF_BYTES    },
    };
    for (unsigned i = 0; i < EldenDpDpuWinCount; ++i) {
        if (!mapRange(kDpu[i].pa, kDpu[i].bytes, 0u, kDpu[i].bytes,
                      &st->dpuMaps[i], &st->dpuBases[i], &st->dpuSizes[i])) return false;
    }
    return true;
}

static void dpPhase2Worker(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "elden-dp-p2");
    auto *st = static_cast<DpPhase2State *>(arg);
    IOSleep(2500);

    if (!mapAllWindows(st)) {
        printf("ELDEN-DP-P2: MMIO map failed mode=%u\n", st->mode);
        gState = nullptr;
        unmapAll(st);
        if (st->eventLock) IOLockFree(st->eventLock);
        IOFreeData(st, sizeof(*st));
        thread_terminate(current_thread());
        return;
    }

    /* Allocate 32-bit SE-DMA bounce page for I2C5 FSA4480 @ 0x43. */
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, 4096u, 0x00000000fffff000ULL);
    if (desc && desc->prepare() == kIOReturnSuccess) {
        IOByteCount segLen = 0;
        const addr64_t pa = desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        auto *va = static_cast<uint8_t *>(desc->getBytesNoCopy());
        if (pa && va && segLen >= 512u && (pa + 512u) <= 0x100000000ULL) {
            st->i2cDmaDesc         = desc;
            st->i2cDmaBuf.tx_virt  = va;
            st->i2cDmaBuf.tx_phys  = (uint64_t)pa;
            st->i2cDmaBuf.rx_virt  = va + 256u;
            st->i2cDmaBuf.rx_phys  = (uint64_t)pa + 256ULL;
            st->i2cDmaBuf.capacity = 256u;
        } else {
            desc->complete();
            desc->release();
        }
    } else if (desc) {
        desc->release();
    }

    static const EldenDpOps kDpOps     = { dpRead32, dpWrite32, delayUs, barrier };
    const EldenI2c5Io       kI2cIo     = { st, i2cRead32, i2cWrite32, delayUs, barrier, gccLock, cacheClean, cacheInval };
    const EldenFsa4480Ops   kFsaOps    = { st, fsaI2cRead8, fsaI2cWrite8, delayUs };
    const EldenDpP2AOps     kP2AOps    = { st, p2aRead32, p2aWrite32, delayUs, barrier, rpmhLock };
    const EldenDpDpuOps     kDpuOps    = { st, dpuRead32, dpuWrite32, delayUs, barrier };

    st->dpHw.ops = &kDpOps;
    st->dpHw.ctx = st;
    (void)elden_i2c5_init_ctx(&st->i2c5, &kI2cIo, st->i2cDmaDesc ? &st->i2cDmaBuf : nullptr, true);
    (void)elden_dp_phase2a_init(&st->p2a, &kP2AOps, nullptr);
    (void)elden_dp_dpu_init(&st->dpu, &kDpuOps);

    /* Probe FSA4480 @ 0x43 over I2C5 SE-DMA. */
    int fsaRc = elden_i2c5_acquire(&st->i2c5);
    if (fsaRc == ELDEN_I2C5_OK) {
        fsaRc = elden_fsa4480_init(&st->fsaLong, &kFsaOps, ELDEN_FSA4480_ADDR_LONG_EDGE, true, false);
        (void)elden_i2c5_release(&st->i2c5);
    }

    EldenDpPhySurvey survey;
    const int survRc = elden_dp_phy_read_survey(&st->dpHw, &survey);
    printf("ELDEN-DP-P2: mode=%u surv_rc=%d dp_ver=%08x fsa4480_rc=%d id=%02x widebus=%u\n",
           st->mode, survRc, survey.dp_hw_version, fsaRc, (unsigned)st->fsaLong.device_id, st->widebus);

    if (st->mode >= 3u) {
        const enum EldenDpOrientation orient = survey.detected_orient;
        EldenDpPhase2AResult p2aRes;
        const bool teardownNow = (st->mode == 3u);
        if (fsaRc == ELDEN_FSA4480_OK) (void)elden_i2c5_acquire(&st->i2c5);
        const int rc = elden_dp_phase2a_self_test(
            &st->p2a, &st->dpHw,
            (fsaRc == ELDEN_FSA4480_OK) ? &st->fsaLong : nullptr,
            orient, EldenDpPinAssignC, st->widebus != 0u, teardownNow, &p2aRes);
        if (fsaRc == ELDEN_FSA4480_OK) (void)elden_i2c5_release(&st->i2c5);
        printf("ELDEN-DP-P2A: rc=%d aux=%d edid=%d train=%d(%u kHz x%u) clk=%d/%d tpg=%d ready=%u\n",
               rc, p2aRes.aux_rc, p2aRes.edid_rc, p2aRes.train_rc,
               p2aRes.train.link_rate_khz, (unsigned)p2aRes.train.lane_count,
               p2aRes.link_clk_rc, p2aRes.pixel_clk_rc, p2aRes.tpg_rc,
               (unsigned)p2aRes.mainlink_ready);

        if (st->mode >= 4u && rc == ELDEN_DP_OK && p2aRes.edid.mode_count > 0u) {
            /* Phase 2B: switch from TPG to DPU 12.0 CTL1/INTF_0 and publish external EldenDpDisplay. */
            const EldenDpVideoMode &pm = p2aRes.edid.modes[p2aRes.edid.preferred_mode_idx];
            elden_dp_tpg_disable(&st->p2a, &st->dpHw);
            const uint32_t stride = ((uint32_t)pm.h_active * 4u + 127u) & ~127u;
            const EldenDpDisplayConfig dcfg = {
                pm.h_active, pm.v_active, pm.refresh_hz ? pm.refresh_hz : 60u,
                110u, 0u, stride
            };
            const EldenDpDisplayCallbacks dcbs = { st, dpuFlipCb, dpuVsyncIrqCb, nullptr };
            const int pubRc = elden_dp_display_publish(&dcfg, &dcbs, &st->display);
            printf("ELDEN-DP-P2B: publish EldenDpDisplay (%ux%u@%uHz dual_lm=%u) rc=%d\n",
                   (unsigned)pm.h_active, (unsigned)pm.v_active, (unsigned)pm.refresh_hz,
                   (unsigned)(pm.h_active > ELDEN_DPU_MAX_SINGLE_LM_WIDTH), pubRc);

            for (uint32_t sec = 0u; pubRc == 0 && (st->holdSeconds == 0u || sec < st->holdSeconds); ++sec) {
                IOSleep(1000);
                bool vsync = false, underrun = false;
                if (elden_dp_dpu_vsync_irq_handle(&st->dpu, &vsync, &underrun) == ELDEN_DPU_OK && vsync) {
                    elden_dp_display_on_vsync(st->display, mach_absolute_time(), mach_continuous_time());
                }
            }
            if (st->display) {
                elden_dp_display_teardown(st->display);
                st->display = nullptr;
            }
            (void)elden_dp_dpu_teardown(&st->dpu);
            elden_dp_mainlink_disable(&st->dpHw);
            elden_dp_clocks_disable_all(&st->p2a, &st->dpHw);
            elden_dp_aux_disable(&st->dpHw);
            (void)elden_dp_phy_power_off(&st->dpHw, false);
        }
    }

    gState = nullptr;
    unmapAll(st);
    if (st->eventLock) IOLockFree(st->eventLock);
    IOFreeData(st, sizeof(*st));
    thread_terminate(current_thread());
}

} // namespace

extern "C" int elden_usbc_pan_consumer_active(void)
{
    return (gState != nullptr) ? 1 : 0;
}

extern "C" int elden_dp_pan_notify(const uint8_t *data, size_t bytes)
{
    DpPhase2State *st = gState;
    if (!st || !st->eventLock || !data || bytes < ELDEN_PMIC_PAN_NOTIFY_BYTES) {
        return 0;
    }
    EldenUsbcPanEvent ev;
    if (elden_usbc_pan_decode_notify(data, bytes, &ev) != 0) {
        return -22;
    }
    if (ev.port_idx != 0u) {
        return 0; /* Only Long-Edge C1 (port 0) supports DisplayPort Alt-Mode on TB322FC */
    }
    IOLockLock(st->eventLock);
    st->lastPan  = ev;
    st->panDirty = true;
    IOLockUnlock(st->eventLock);
    return 1;
}

extern "C" void elden_dp_phase2_probe(void)
{
    const unsigned mode = readConfigU32("elden-dp", 0u);
    if (mode == 0u) return; /* 100% inert by default */
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    auto *st = static_cast<DpPhase2State *>(IOMallocZeroData(sizeof(DpPhase2State)));
    if (!st) {
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return;
    }
    st->eventLock   = IOLockAlloc();
    st->mode        = mode;
    st->widebus     = readConfigU32("elden-dp-widebus", 1u);
    st->holdSeconds = readConfigU32("elden-dp-hold", 0u);
    if (!st->eventLock) {
        IOFreeData(st, sizeof(*st));
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return;
    }

    gState = st;
    thread_t thr = THREAD_NULL;
    if (kernel_thread_start(dpPhase2Worker, st, &thr) == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        gState = nullptr;
        IOLockFree(st->eventLock);
        IOFreeData(st, sizeof(*st));
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
    }
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) DisplayPort Alt-Mode Phase 2A / 2B Zero-Ctor Coordinator Probe
 * for iPadOS 27.2.1 (24B156).
 *
 * Modes (boot-arg or /chosen "elden-dp"):
 *   0 (default): 100% inert (zero MMIO, zero threads, zero allocations; zero USB-C regression)
 *   1: Strictly read-only hardware survey
 *   2: Phase 1 QMP PHY + AUX + DPCD + EDID + Link Train + teardown
 *   3: Phase 2A RPMh (cmd-db @ 0x81c60000, RSC DRV2 @ 0x16520000, shared mmcx arbiter)
 *      + DISP_CC DPTX0_* clocks + FSA4480 @ 0x43 (I2C5 arbitrated) + DP_P0 TPG self-test
 *   4: Phase 2B full live hotplug external display: USBC_PAN event-driven loop + Phase 2A
 *      + DPU 12.0 CTL1/VIG2-3/LM2-3/PP2-3/MERGE_3D_1/INTF_0 + external SMMU slots 4..7
 *      + hardware INTF_0 VSYNC IRQ bit 25 + late-registered EldenDpDisplay
 *
 * Exports:
 *   - `elden_dp_phase2_probe(void)`
 *   - `elden_dp_pan_notify(const uint8_t *msg, size_t bytes)`
 *   - `elden_usbc_pan_consumer_active(void)`
 *   - `elden_dp_vsync_isr(void)` (called from shared INTID 115 MDSS IRQ fanout)
 *   - `elden_dp_qmp_usb3_reserved(void)` (1 while 4-lane DP owns all QMP lanes; 0 otherwise)
 *   - weak `sm8750_i2c5_bus_owner` (shared atomic lease between PTN3222 @ 0x4f & FSA4480 @ 0x43)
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
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
__attribute__((weak)) volatile uint32_t sm8750_rpmh_drv2_owner;
/* Shared atomic I2C5 bus mutex between USB-C PTN3222 (0x4f) & DP FSA4480 (0x43). */
__attribute__((weak)) volatile uint32_t sm8750_i2c5_bus_owner = 0u;
/* Shared MMCX ARC max-vote arbiter (EldenIris24B156.cpp). */
int elden_mmcx_set_vote(uint32_t client_bit, uint32_t vlvl) __attribute__((weak_import));
/* Shared DPU SMMU Stage-1 mapper (LegacyDisplayProbe.cpp, slots 4..7 for external DP). */
uint32_t elden_dpu_state(void) __attribute__((weak_import));
uint32_t elden_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) __attribute__((weak_import));
void flush_dcache64(addr64_t addr, unsigned count, int phys);
void invalidate_dcache64(addr64_t addr, unsigned count, int phys);
uint64_t mach_continuous_time(void);
}

namespace {

static constexpr uint64_t kRpmhRscDrv2Pa   = ELDEN_DP_RPMH_RSC_DRV2_PA;   /* 0x16520000ULL */
static constexpr uint32_t kRpmhRscBytes    = ELDEN_DP_RPMH_RSC_DRV2_BYTES;/* 0x00010000u   */
static constexpr uint64_t kRpmhCmdDbPa     = ELDEN_DP_RPMH_CMD_DB_PA;     /* 0x81c60000ULL */
static constexpr uint32_t kRpmhCmdDbBytes  = ELDEN_DP_RPMH_CMD_DB_BYTES;  /* 0x00020000u   */
static constexpr uint32_t kRpmhActiveTcs   = 2u; /* ELDEN_POWER_ADSP_PROXY_TCS */
static constexpr uint32_t kI2c5DpOwnerTag  = 0x44504935u; /* 'DPI5' */

/* External DPU SMMU slot assignment (slots 0..3 belong to internal panel; 4..7 to external DP). */
static constexpr unsigned kDpSmmuFallbackSlot = 4u;
static constexpr unsigned kDpSmmuLiveFirst    = 5u;
static constexpr unsigned kDpSmmuLiveCount    = 3u;     /* rotating slots 5, 6, 7 */
static constexpr unsigned kDpSmmuMaxPages     = 16384u; /* 64 MiB per slot (fits 4K60 33.2 MiB BGRA) */

struct DpPhase2State {
    unsigned mode;
    unsigned widebus;
    unsigned holdSeconds;

    IOLock *eventLock;
    volatile uint32_t eventSeq;
    bool    panDirty;
    bool    panSeen;
    EldenUsbcPanEvent lastPan;

    /* Live session & VSYNC IRQ handoff state (seq-locked for lock-free ISR -> worker) */
    volatile uint32_t dpuActive;
    volatile uint32_t vsyncSeq;
    volatile uint64_t vsyncAbs;
    volatile uint64_t vsyncCont;
    uint32_t          vsyncLastDelivered;

    bool                      sessionActive;
    bool                      fsaReady;
    enum EldenDpOrientation   activeOrient;
    enum EldenDpPinAssignment activePin;
    uint32_t                  activeRefreshHz;
    uint32_t                  activeLinkRateKhz;
    uint8_t                   activeLanes;
    EldenDpCaps               activeCaps;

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

    /* External DPU SMMU mapping scratch + fallback BGRA buffer */
    IOBufferMemoryDescriptor *fallbackDesc;
    uint32_t                  fallbackIova;
    uint32_t                  fallbackStride;
    uint64_t                 *smmuPages;
    unsigned                  nextLiveSlot;

    EldenDpHw             dpHw;
    EldenI2c5Bus          i2c5;
    EldenFsa4480Dev       fsaLong;
    EldenDpPhase2AState   p2a;
    EldenDpDpuState       dpu;
    EldenDpDisplayHandle *display;
};

/* Total __DATA_rw in this TU: 20 bytes (4 gStarted + 8 gState + 4 gQmpUsb3Reserved + 4 sm8750_i2c5_bus_owner). */
static volatile uint32_t gStarted;
static DpPhase2State *volatile gState;
static volatile uint32_t gQmpUsb3Reserved;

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

static void releaseFallbackBuffer(DpPhase2State *st)
{
    if (st->fallbackDesc) {
        st->fallbackDesc->complete();
        OSSafeReleaseNULL(st->fallbackDesc);
    }
    st->fallbackIova   = 0u;
    st->fallbackStride = 0u;
}

static void unmapAll(DpPhase2State *st)
{
    releaseFallbackBuffer(st);
    if (st->smmuPages) {
        IOFreeData(st->smmuPages, (size_t)kDpSmmuMaxPages * sizeof(uint64_t));
        st->smmuPages = nullptr;
    }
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
    if (&sm8750_gcc_vote_owner == nullptr) return 0;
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
    if (&sm8750_rpmh_drv2_owner == nullptr) return 0;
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

static int mmcxVoteCb(void *, uint32_t vlvl)
{
    if (&elden_mmcx_set_vote == nullptr) return -11;
    return elden_mmcx_set_vote(ELDEN_DP_MMCX_CLIENT_BIT, vlvl);
}

/* Arbitrate shared I2C5 bus against USB-C PTN3222 (0x4f) on every single FSA4480 register access
 * so I2C5 is NEVER held across DP AUX, EDID reads, or link training. */
static int i2c5BusLock(bool acquire)
{
    if (!acquire) {
        uint32_t exp = kI2c5DpOwnerTag;
        return __atomic_compare_exchange_n(&sm8750_i2c5_bus_owner, &exp, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
    }
    for (unsigned i = 0; i < 200u; ++i) {
        uint32_t exp = 0u;
        if (__atomic_compare_exchange_n(&sm8750_i2c5_bus_owner, &exp, kI2c5DpOwnerTag,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
        IOSleep(1);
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
    if (i2c5BusLock(true) != 0) return ELDEN_I2C5_ERR_BUSY;
    int rc = elden_i2c5_acquire(&st->i2c5);
    if (rc == ELDEN_I2C5_OK) {
        rc = elden_i2c5_read8(&st->i2c5, addr7, reg, out);
        (void)elden_i2c5_release(&st->i2c5);
    }
    (void)i2c5BusLock(false);
    return rc;
}

static int fsaI2cWrite8(void *ctx, uint8_t addr7, uint8_t reg, uint8_t val)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    if (i2c5BusLock(true) != 0) return ELDEN_I2C5_ERR_BUSY;
    int rc = elden_i2c5_acquire(&st->i2c5);
    if (rc == ELDEN_I2C5_OK) {
        rc = elden_i2c5_write8(&st->i2c5, addr7, reg, val);
        (void)elden_i2c5_release(&st->i2c5);
    }
    (void)i2c5BusLock(false);
    return rc;
}

/* Map an IOMemoryDescriptor into DPU SMMU Stage-1 slot (slots 4..7 @ 0x20000000..0x2fffffff). */
static uint32_t mapDescriptorToDpuSlot(DpPhase2State *st, IOMemoryDescriptor *md,
                                       size_t totalBytes, unsigned slot)
{
    if (!st || !md || totalBytes == 0u || !st->smmuPages) return 0u;
    if (&elden_dpu_map == nullptr || &elden_dpu_state == nullptr) return 0u;
    if ((elden_dpu_state() & 0x80000000u) == 0u) return 0u;

    const size_t aligned = (totalBytes + 4095u) & ~(size_t)4095u;
    const unsigned needPages = (unsigned)(aligned / 4096u);
    if (needPages == 0u || needPages > kDpSmmuMaxPages) return 0u;

    size_t off = 0u;
    unsigned idx = 0u;
    while (idx < needPages && off < aligned) {
        IOByteCount segLen = 0;
        const addr64_t pa = md->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || segLen == 0u || (pa & 0xfffu) != 0u) return 0u;
        size_t rem = (size_t)segLen;
        uint64_t cur = (uint64_t)pa;
        while (rem >= 4096u && idx < needPages) {
            st->smmuPages[idx++] = cur;
            cur += 4096ULL;
            rem -= 4096u;
            off += 4096u;
        }
        if (rem > 0u && idx < needPages) {
            st->smmuPages[idx++] = cur;
            off += rem;
        }
    }
    if (idx != needPages) return 0u;
    return elden_dpu_map(slot, st->smmuPages, needPages);
}

static uint32_t mapSurfaceCb(void *ctx, void *mdVoid, uint32_t width, uint32_t height, uint32_t stride)
{
    auto *st = static_cast<DpPhase2State *>(ctx);
    auto *md = static_cast<IOMemoryDescriptor *>(mdVoid);
    if (!st || !md || width == 0u || height == 0u || stride < width * 4u) return 0u;
    const size_t totalBytes = (size_t)stride * (size_t)height;
    const unsigned slot = kDpSmmuLiveFirst + (st->nextLiveSlot % kDpSmmuLiveCount);
    const uint32_t iova = mapDescriptorToDpuSlot(st, md, totalBytes, slot);
    if (iova != 0u) {
        st->nextLiveSlot = (st->nextLiveSlot + 1u) % kDpSmmuLiveCount;
    }
    return iova;
}

static uint32_t allocateFallbackBuffer(DpPhase2State *st, uint32_t height, uint32_t stride)
{
    releaseFallbackBuffer(st);
    const size_t bytes = ((size_t)stride * (size_t)height + 4095u) & ~(size_t)4095u;
    if (bytes == 0u || bytes > (size_t)kDpSmmuMaxPages * 4096u) return 0u;

    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        (IOOptionBits)kIODirectionOutIn | (IOOptionBits)kIOMemoryMapperNone,
        bytes, 4096u);
    if (!desc) return 0u;
    if (desc->prepare() != kIOReturnSuccess) {
        desc->release();
        return 0u;
    }
    if (void *va = desc->getBytesNoCopy()) {
        memset(va, 0, bytes);
    }
    const uint32_t iova = mapDescriptorToDpuSlot(st, desc, bytes, kDpSmmuFallbackSlot);
    if (iova == 0u) {
        desc->complete();
        desc->release();
        return 0u;
    }
    st->fallbackDesc   = desc;
    st->fallbackIova   = iova;
    st->fallbackStride = stride;
    return iova;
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

static bool resolveRpmhFromCmdDb(DpPhase2State *st, EldenDpRpmhAddrs *out)
{
    IOMemoryMap *cmdMap = nullptr;
    uintptr_t cmdBase = 0;
    uint32_t cmdSize = 0;
    if (!mapRange(kRpmhCmdDbPa, kRpmhCmdDbBytes, 0u, kRpmhCmdDbBytes, &cmdMap, &cmdBase, &cmdSize)) {
        return false;
    }
    uint32_t drvId = mmioRd32(st->p2aBases[EldenDpP2AWinRscDrv2], st->p2aSizes[EldenDpP2AWinRscDrv2], 0x00u);
    if (drvId == 0u || drvId == UINT32_MAX) {
        drvId = (3u << 16); /* SM8750 RSC v3 fallback */
    }
    const int rc = elden_dp_rpmh_resolve_cmd_db(
        reinterpret_cast<const uint8_t *>(cmdBase), cmdSize, drvId, kRpmhActiveTcs, out);
    OSSafeReleaseNULL(cmdMap);
    return rc == ELDEN_DP_OK;
}

static enum EldenDpPinAssignment mapPanPinAssign(uint8_t panPin)
{
    switch (panPin) {
    case EldenPanDpPinD: return EldenDpPinAssignD;
    case EldenPanDpPinE: return EldenDpPinAssignE;
    case EldenPanDpPinF: return EldenDpPinAssignD;
    case EldenPanDpPinC:
    default:             return EldenDpPinAssignC;
    }
}

static enum EldenDpOrientation mapPanOrient(enum EldenPanOrientation o, enum EldenDpOrientation fallback)
{
    if (o == EldenPanOrientFlipped) return EldenDpOrientFlipped;
    if (o == EldenPanOrientNormal)  return EldenDpOrientNormal;
    return fallback;
}

static void teardownDpSession(DpPhase2State *st)
{
    if (!st) return;
    __atomic_store_n(&st->dpuActive, 0u, __ATOMIC_RELEASE);
    if (st->display) {
        elden_dp_display_hotplug(st->display, false);
        elden_dp_display_teardown(st->display);
        st->display = nullptr;
    }
    if (st->dpu.active) {
        (void)elden_dp_dpu_teardown(&st->dpu);
    }
    releaseFallbackBuffer(st);
    elden_dp_tpg_disable(&st->p2a, &st->dpHw);
    elden_dp_mainlink_disable(&st->dpHw);
    elden_dp_clocks_disable_all(&st->p2a, &st->dpHw);
    elden_dp_aux_disable(&st->dpHw);
    const bool preserveUsb3 = elden_dp_phy_pin_is_combo(st->activePin);
    (void)elden_dp_phy_power_off(&st->dpHw, preserveUsb3);
    if (st->fsaReady) {
        (void)elden_fsa4480_set_mode(&st->fsaLong, EldenFsa4480ModeUsbSafe);
    }
    if (st->p2a.has_rpmh && st->p2a.rails_on) {
        (void)elden_dp_rpmh_set_power(&st->p2a, false, 0u);
    }
    __atomic_store_n(&gQmpUsb3Reserved, 0u, __ATOMIC_RELEASE);
    st->sessionActive    = false;
    st->activeRefreshHz  = 60u;
    st->activeLanes      = 0u;
    st->activeLinkRateKhz = 0u;
}

static int bringupDpSession(DpPhase2State *st,
                            enum EldenDpOrientation orient,
                            enum EldenDpPinAssignment pin,
                            bool publishDisplay)
{
    if (st->sessionActive) {
        teardownDpSession(st);
    }
    st->activeOrient = orient;
    st->activePin    = pin;
    const bool reserveUsb3 = !elden_dp_phy_pin_is_combo(pin);
    __atomic_store_n(&gQmpUsb3Reserved, reserveUsb3 ? 1u : 0u, __ATOMIC_RELEASE);

    EldenDpPhase2AResult p2aRes;
    const bool teardownAfter = !publishDisplay;
    const int rc = elden_dp_phase2a_self_test(
        &st->p2a, &st->dpHw,
        st->fsaReady ? &st->fsaLong : nullptr,
        orient, pin, st->widebus != 0u, teardownAfter, &p2aRes);
    printf("ELDEN-DP-P2A: rc=%d rpmh=%d fsa=%d aux=%d edid=%d train=%d(%u kHz x%u) clk=%d/%d tpg=%d ready=%u pin=%u\n",
           rc, p2aRes.rpmh_rc, p2aRes.fsa_rc, p2aRes.aux_rc, p2aRes.edid_rc, p2aRes.train_rc,
           p2aRes.train.link_rate_khz, (unsigned)p2aRes.train.lane_count,
           p2aRes.link_clk_rc, p2aRes.pixel_clk_rc, p2aRes.tpg_rc,
           (unsigned)p2aRes.mainlink_ready, (unsigned)pin);
    if (rc != ELDEN_DP_OK || !publishDisplay || p2aRes.edid.mode_count == 0u) {
        if (!publishDisplay || rc != ELDEN_DP_OK) {
            __atomic_store_n(&gQmpUsb3Reserved, 0u, __ATOMIC_RELEASE);
        }
        return rc;
    }

    const EldenDpVideoMode &pm = p2aRes.edid.modes[p2aRes.edid.preferred_mode_idx];
    const uint32_t stride = ((uint32_t)pm.h_active * 4u + 127u) & ~127u;
    const uint32_t hz     = pm.refresh_hz ? (uint32_t)pm.refresh_hz : 60u;

    /* Allocate & map external SMMU fallback BGRA buffer (slot 4) and configure DPU 12.0 CTL1/INTF_0. */
    const uint32_t fbIova = allocateFallbackBuffer(st, pm.v_active, stride);
    elden_dp_tpg_disable(&st->p2a, &st->dpHw);
    const int dpuRc = (fbIova != 0u)
                          ? elden_dp_dpu_configure(&st->dpu, &pm, fbIova, stride, st->widebus != 0u)
                          : ELDEN_DPU_ERR_IO;
    if (dpuRc != ELDEN_DPU_OK) {
        printf("ELDEN-DP-P2B: DPU configure failed rc=%d fb_iova=%#x\n", dpuRc, fbIova);
        teardownDpSession(st);
        return dpuRc;
    }
    __atomic_store_n(&st->dpuActive, 1u, __ATOMIC_RELEASE);

    EldenDpDisplayConfig dcfg = {};
    dcfg.width           = pm.h_active;
    dcfg.height          = pm.v_active;
    dcfg.refresh_hz      = hz;
    dcfg.dot_pitch_dpi   = 110u;
    dcfg.fallback_iova   = fbIova;
    dcfg.fallback_stride = stride;
    dcfg.h_total         = pm.h_total;
    dcfg.h_sync_width    = pm.h_sync_width;
    dcfg.h_back_porch    = pm.h_back_porch;
    dcfg.h_front_porch   = pm.h_front_porch;
    dcfg.v_total         = pm.v_total;
    dcfg.v_sync_width    = pm.v_sync_width;
    dcfg.v_back_porch    = pm.v_back_porch;
    dcfg.v_front_porch   = pm.v_front_porch;
    dcfg.pixel_clock_khz = pm.pixel_clock_khz;
    dcfg.width_mm        = (uint32_t)p2aRes.edid.width_cm * 10u;
    dcfg.height_mm       = (uint32_t)p2aRes.edid.height_cm * 10u;
    dcfg.product_id      = p2aRes.edid.product_code;
    dcfg.serial_number   = p2aRes.edid.serial_number;
    memcpy(dcfg.mfg_id, p2aRes.edid.manufacturer, 4u);
    strlcpy(dcfg.product_name, p2aRes.edid.monitor_name, sizeof(dcfg.product_name));

    const EldenDpDisplayCallbacks dcbs = { st, dpuFlipCb, dpuVsyncIrqCb, mapSurfaceCb };
    const int pubRc = elden_dp_display_publish(&dcfg, &dcbs, &st->display);
    printf("ELDEN-DP-P2B: publish EldenDpDisplay (%ux%u@%uHz dual_lm=%u iova=%#x) rc=%d\n",
           (unsigned)pm.h_active, (unsigned)pm.v_active, (unsigned)hz,
           (unsigned)(pm.h_active > ELDEN_DPU_MAX_SINGLE_LM_WIDTH), fbIova, pubRc);
    if (pubRc != 0) {
        teardownDpSession(st);
        return pubRc;
    }

    st->sessionActive     = true;
    st->activeRefreshHz   = hz;
    st->activeLinkRateKhz = p2aRes.train.link_rate_khz;
    st->activeLanes       = p2aRes.train.lane_count;
    st->activeCaps        = p2aRes.caps;
    return 0;
}

static void handleHpdIrq(DpPhase2State *st)
{
    if (!st || !st->sessionActive || st->activeLanes == 0u) return;
    uint8_t status[3] = {};
    if (elden_dp_aux_dpcd_read(&st->dpHw, DPCD_LANE0_1_STATUS, status, sizeof(status)) != ELDEN_DP_OK) {
        return;
    }
    const bool alignOk = (status[2] & DPCD_INTERLANE_ALIGN_DONE) != 0u;
    const bool lane01Ok = (status[0] & 0x07u) == 0x07u && (st->activeLanes < 2u || (status[0] & 0x70u) == 0x70u);
    const bool lane23Ok = (st->activeLanes < 4u) || ((status[1] & 0x77u) == 0x77u);
    if (alignOk && lane01Ok && lane23Ok) return;

    EldenDpLinkTrainResult tr = {};
    const int trc = elden_dp_link_train(&st->dpHw, &st->activeCaps,
                                        st->activeLinkRateKhz ? st->activeLinkRateKhz : st->activeCaps.max_link_rate_khz,
                                        st->activeLanes, st->activeOrient, &tr);
    printf("ELDEN-DP-P2B: HPD_IRQ link retrain rc=%d (%u kHz x%u)\n",
           trc, tr.link_rate_khz, (unsigned)tr.lane_count);
    if (trc == ELDEN_DP_OK) {
        st->activeLinkRateKhz = tr.link_rate_khz;
        st->activeLanes       = tr.lane_count;
    }
}

static void deliverPendingVsync(DpPhase2State *st)
{
    if (!st || !st->display || !st->sessionActive) return;

    /* First consume any hardware INTF_0 bit-25 IRQ captured by elden_dp_vsync_isr(). */
    const uint32_t curSeq = __atomic_load_n(&st->vsyncSeq, __ATOMIC_ACQUIRE);
    if ((curSeq & 1u) == 0u && curSeq != st->vsyncLastDelivered) {
        uint64_t ts = 0, ct = 0;
        for (unsigned tries = 0; tries < 4u; ++tries) {
            const uint32_t s0 = __atomic_load_n(&st->vsyncSeq, __ATOMIC_ACQUIRE);
            if (s0 & 1u) continue;
            ts = __atomic_load_n(&st->vsyncAbs, __ATOMIC_RELAXED);
            ct = __atomic_load_n(&st->vsyncCont, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__atomic_load_n(&st->vsyncSeq, __ATOMIC_RELAXED) == s0) {
                st->vsyncLastDelivered = s0;
                elden_dp_display_on_vsync(st->display, ts, ct);
                return;
            }
        }
    }

    /* Fallback poll when shared INTID 115 fanout is not attached yet: check hardware bit 25 at 60 Hz. */
    bool vsync = false, underrun = false;
    if (elden_dp_dpu_vsync_irq_handle(&st->dpu, &vsync, &underrun) == ELDEN_DPU_OK && vsync) {
        elden_dp_display_on_vsync(st->display, mach_absolute_time(), mach_continuous_time());
    }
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

    if (st->mode >= 4u) {
        st->smmuPages = static_cast<uint64_t *>(IOMallocZeroData((size_t)kDpSmmuMaxPages * sizeof(uint64_t)));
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
    const EldenDpP2AOps     kP2AOps    = { st, p2aRead32, p2aWrite32, delayUs, barrier, rpmhLock, mmcxVoteCb };
    const EldenDpDpuOps     kDpuOps    = { st, dpuRead32, dpuWrite32, delayUs, barrier };

    st->dpHw.ops = &kDpOps;
    st->dpHw.ctx = st;
    (void)elden_i2c5_init_ctx(&st->i2c5, &kI2cIo, st->i2cDmaDesc ? &st->i2cDmaBuf : nullptr, true);

    EldenDpRpmhAddrs rpmhAddrs = {};
    const bool haveRpmh = resolveRpmhFromCmdDb(st, &rpmhAddrs);
    (void)elden_dp_phase2a_init(&st->p2a, &kP2AOps, haveRpmh ? &rpmhAddrs : nullptr);
    (void)elden_dp_dpu_init(&st->dpu, &kDpuOps);

    /* Probe FSA4480 @ 0x43 over arbitrated I2C5 SE-DMA. */
    const int fsaRc = elden_fsa4480_init(&st->fsaLong, &kFsaOps, ELDEN_FSA4480_ADDR_LONG_EDGE, true, false);
    st->fsaReady = (fsaRc == ELDEN_FSA4480_OK);

    EldenDpPhySurvey survey;
    const int survRc = elden_dp_phy_read_survey(&st->dpHw, &survey);
    printf("ELDEN-DP-P2: mode=%u surv_rc=%d dp_ver=%08x rpmh=%u(g3=%#x d2=%#x mmcx=%#x) fsa=%d(id=%02x) widebus=%u\n",
           st->mode, survRc, survey.dp_hw_version, (unsigned)haveRpmh,
           rpmhAddrs.ldog3_addr, rpmhAddrs.ldod2_addr, rpmhAddrs.mmcx_addr,
           fsaRc, (unsigned)st->fsaLong.device_id, st->widebus);

    if (st->mode == 3u) {
        /* One-shot Phase 2A TPG bringup + clean reverse teardown. */
        IOLockLock(st->eventLock);
        const bool havePan = st->panSeen;
        const EldenUsbcPanEvent pan = st->lastPan;
        IOLockUnlock(st->eventLock);
        const enum EldenDpOrientation orient = havePan ? mapPanOrient(pan.orientation, survey.detected_orient)
                                                       : survey.detected_orient;
        const enum EldenDpPinAssignment pin  = (havePan && pan.dp_connected) ? mapPanPinAssign(pan.dp_pin_assign)
                                                                             : EldenDpPinAssignC;
        (void)bringupDpSession(st, orient, pin, false);
    } else if (st->mode >= 4u) {
        /* Live event-driven USBC_PAN hotplug + 60 Hz hardware INTF_0 VSYNC loop. */
        uint64_t endDeadline = 0;
        if (st->holdSeconds > 0u) {
            clock_interval_to_deadline(st->holdSeconds * 1000u, kMillisecondScale, &endDeadline);
        }

        /* If already plugged at boot before first USBC_PAN event arrives, check HPD/PAN once. */
        IOLockLock(st->eventLock);
        const bool initPan = st->panDirty;
        IOLockUnlock(st->eventLock);
        if (!initPan && (elden_dp_aux_read_hpd_state(&st->dpHw) == DP_HPD_STATE_CONNECTED)) {
            (void)bringupDpSession(st, survey.detected_orient, EldenDpPinAssignC, true);
        }

        for (;;) {
            if (endDeadline != 0u && mach_absolute_time() >= endDeadline) break;

            bool hasEv = false;
            EldenUsbcPanEvent ev = {};
            IOLockLock(st->eventLock);
            if (st->panDirty) {
                ev = st->lastPan;
                st->panDirty = false;
                hasEv = true;
            }
            IOLockUnlock(st->eventLock);

            if (hasEv) {
                const enum EldenDpOrientation orient = mapPanOrient(ev.orientation, survey.detected_orient);
                const enum EldenDpPinAssignment pin  = mapPanPinAssign(ev.dp_pin_assign);
                if (ev.dp_connected && ev.dp_hpd_state) {
                    if (!st->sessionActive || orient != st->activeOrient || pin != st->activePin) {
                        (void)bringupDpSession(st, orient, pin, true);
                    } else if (ev.dp_hpd_irq) {
                        handleHpdIrq(st);
                    }
                } else if (st->sessionActive) {
                    printf("ELDEN-DP-P2B: USBC_PAN unplug -> tearing down DP session (combo=%u)\n",
                           (unsigned)elden_dp_phy_pin_is_combo(st->activePin));
                    teardownDpSession(st);
                }
            }

            if (st->sessionActive) {
                deliverPendingVsync(st);
            }

            const uint32_t waitMs = st->sessionActive
                                        ? (st->activeRefreshHz ? (1000u / st->activeRefreshHz) : 16u)
                                        : 250u;
            const uint32_t seenSeq = __atomic_load_n(&st->eventSeq, __ATOMIC_ACQUIRE);
            bool wakeNow = false;
            IOLockLock(st->eventLock);
            wakeNow = st->panDirty || (__atomic_load_n(&st->eventSeq, __ATOMIC_ACQUIRE) != seenSeq);
            if (!wakeNow) {
                assert_wait_timeout((event_t)&st->eventSeq, THREAD_UNINT, waitMs, kMillisecondScale);
            }
            IOLockUnlock(st->eventLock);
            if (!wakeNow) {
                thread_block(THREAD_CONTINUE_NULL);
            }
        }
        teardownDpSession(st);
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

extern "C" int elden_dp_qmp_usb3_reserved(void)
{
    return (__atomic_load_n(&gQmpUsb3Reserved, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

/* Called from shared GIC INTID 115 MDSS IRQ dispatcher in LegacyDisplayProbe.cpp.
 * Returns 1 when INTF_0 (bits 24/25) fired and NO internal panel bits remain pending
 * (preventing NativeLegacyDisplay::mdssVsyncIrq from counting a false spurious IRQ),
 * or 0 when DP is inactive / panel IRQ bits are also pending. */
extern "C" int elden_dp_vsync_isr(void)
{
    DpPhase2State *st = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
    if (!st || __atomic_load_n(&st->dpuActive, __ATOMIC_ACQUIRE) == 0u) {
        return 0;
    }
    const uint32_t status = mmioRd32(st->dpuBases[EldenDpDpuWinMdpTop],
                                     st->dpuSizes[EldenDpDpuWinMdpTop],
                                     ELDEN_DPU_TOP_INTR_STATUS);
    if (status == UINT32_MAX || (status & ELDEN_DPU_IRQ_INTF0_MASK) == 0u) {
        return 0;
    }
    bool vsync = false, underrun = false;
    (void)elden_dp_dpu_vsync_irq_handle(&st->dpu, &vsync, &underrun);
    if (vsync) {
        const uint64_t absNow  = mach_absolute_time();
        const uint64_t contNow = mach_continuous_time();
        const uint32_t seq     = __atomic_load_n(&st->vsyncSeq, __ATOMIC_RELAXED);
        __atomic_store_n(&st->vsyncSeq, seq + 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->vsyncAbs, absNow, __ATOMIC_RELAXED);
        __atomic_store_n(&st->vsyncCont, contNow, __ATOMIC_RELAXED);
        __atomic_store_n(&st->vsyncSeq, seq + 2u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&st->eventSeq, 1u, __ATOMIC_RELEASE);
        thread_wakeup((event_t)&st->eventSeq);
    }
    return ((status & ~ELDEN_DPU_IRQ_INTF0_MASK) == 0u) ? 1 : 0;
}

extern "C" int elden_dp_pan_notify(const uint8_t *data, size_t bytes)
{
    DpPhase2State *st = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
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
    st->panSeen  = true;
    st->panDirty = true;
    __atomic_add_fetch(&st->eventSeq, 1u, __ATOMIC_RELEASE);
    IOLockUnlock(st->eventLock);
    thread_wakeup((event_t)&st->eventSeq);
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
    st->eventLock       = IOLockAlloc();
    st->mode            = mode;
    st->widebus         = readConfigU32("elden-dp-widebus", 1u);
    st->holdSeconds     = readConfigU32("elden-dp-hold", 0u);
    st->activeRefreshHz = 60u;
    if (!st->eventLock) {
        IOFreeData(st, sizeof(*st));
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return;
    }

    __atomic_store_n(&gState, st, __ATOMIC_RELEASE);
    thread_t thr = THREAD_NULL;
    if (kernel_thread_start(dpPhase2Worker, st, &thr) == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        __atomic_store_n(&gState, nullptr, __ATOMIC_RELEASE);
        IOLockFree(st->eventLock);
        IOFreeData(st, sizeof(*st));
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
    }
}

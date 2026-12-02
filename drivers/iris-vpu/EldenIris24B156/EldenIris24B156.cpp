/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Elden TB322FC SM8750 Iris VPU v3.5 Phase 1 + Phase 2 Hardware Video Decode Driver (24B156).
 * Boot-arg `iris=<mode>` (default 0 = completely inert):
 *   iris=1: Phase 1 hardware bring-up (RPMh + SMMU CB8 + VIDEOCC + PAS(9) + Xtensa + HFI_CMD_INIT).
 *   iris=2: Phase 1 + persistent HFI Gen2 MSGQ dispatcher + real hardware H.264 ('avc1') &
 *           HEVC ('hvc1') decode engine backing AppleVideoToolboxParavirtualizationDriver!
 *
 * __DATA budget discipline: ONLY ONE 8-byte pointer in static __DATA (`gIrisCtx`); all runtime
 * structs, SMMU dynamic page table pools, session state, and buffers are heap-allocated. */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "EldenIrisDecode.h"
#include "EldenIrisEncHfi.h"
#include "EldenIrisEncode.h"
#include "EldenIrisHfi.h"
#include "EldenIrisPower.h"
#include "EldenIrisRegs.h"
#include "EldenIrisVfs.h"

extern "C" {
#include "QcomMdt.h"
#include "EldenMm0Arbiter.h"
#include "Sm8750Rpmh.h"
#include "Sm8750Scm.h"
#include "EldenWifiSmmu4K.h"
#include "EldenWifiSmmu4KAudit.h"
#include "EldenWifiSmmu4KContext.h"
#include "EldenWifiSmmu4KProgram.h"
#include "EldenWifiSmmu4KTableMemory.h"

extern volatile int native_owner_data_status;
extern const char *elden_gpu_system_root_get(void) __attribute__((weak_import));
extern IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *),
                                  void *ctx, uint32_t *flags, uint64_t *router) __attribute__((weak_import));
extern IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
extern uint64_t armcpu_spi_count(uint32_t intid) __attribute__((weak_import));
extern void flush_dcache64(addr64_t addr, unsigned length, boolean_t phys);
extern IOReturn native_legacy_surface_lock(OSObject *surf, uint32_t options);
extern IOReturn native_legacy_surface_unlock(OSObject *surf, uint32_t options);
extern uint32_t elden_psci_ss3_inhibit __attribute__((weak_import));
extern uint32_t elden_psci_in_ss3 __attribute__((weak_import));
extern int elden_cam_is_active(void) __attribute__((weak_import));
void elden_iris_probe(void);
void elden_bind_ncc0(unsigned core) __attribute__((weak, noinline));
}
extern "C" __attribute__((weak, noinline)) void elden_bind_ncc0(unsigned) {}

namespace {

constexpr uint32_t kMaxSessions = 4u;
constexpr uint32_t kNumInSlots  = 8u;
constexpr uint32_t kMaxPendingBs = 64u;
constexpr uint32_t kMaxOutSlots = 16u;
constexpr uint32_t kMaxDpbSlots = 20u;
constexpr uint32_t kVtpvAvcFourCC  = 0x61766331u; /* 'avc1' */
constexpr uint32_t kVtpvHevcFourCC = 0x68766331u; /* 'hvc1' */
constexpr uint32_t kVtpvVp9FourCC  = 0x76703039u; /* 'vp09' */
constexpr uint32_t kVtpvAv1FourCC  = 0x61763031u; /* 'av01' */

/* Single 8-byte global in __DATA (sentinel (IrisCtx *)1 while booting). */
static struct IrisCtx *gIrisCtx = nullptr;

/* Stock TB322FC /vendor/firmware/vpu35_4v.mbn SHA-256 (2,392,776 bytes). */
static const uint8_t kStockVpu35Sha256[32] = {
    0x9c, 0xd5, 0xdb, 0xed, 0xa6, 0xd6, 0x4f, 0x1a,
    0x81, 0x12, 0x8b, 0x1a, 0xb8, 0x59, 0x0b, 0xb2,
    0x4d, 0x67, 0x00, 0xb8, 0xec, 0xd1, 0xd4, 0xa5,
    0x2e, 0x39, 0x53, 0x96, 0x3d, 0x75, 0x1e, 0x1f,
};

struct MmioWin {
    IOMemoryMap *keep = nullptr;
    uintptr_t va = 0u;
    uint32_t bytes = 0u;

    void unmap() {
        if (keep) { keep->release(); keep = nullptr; }
        va = 0u;
        bytes = 0u;
    }

    bool map(uint64_t pa, uint32_t len, IOOptionBits cache = kIOMapInhibitCache) {
        if (keep) return false;
        IODeviceMemory *m = IODeviceMemory::withRange(pa, len);
        if (!m) return false;
        keep = m->map(kIOMapAnywhere | cache);
        m->release();
        if (!keep) return false;
        va = (uintptr_t)keep->getVirtualAddress();
        bytes = len;
        return va != 0u;
    }

    int rd32(uint32_t off, uint32_t *out) const {
        if (!va || !out || (off & 3u) || bytes < 4u || off > bytes - 4u) return -14;
        uint32_t v;
        __asm__ volatile("ldr %w0,[%1]" : "=r"(v) : "r"(va + off) : "memory");
        *out = v;
        return 0;
    }

    int rd64(uint32_t off, uint64_t *out) const {
        if (!va || !out || (off & 7u) || bytes < 8u || off > bytes - 8u) return -14;
        uint64_t v;
        __asm__ volatile("ldr %0,[%1]" : "=r"(v) : "r"(va + off) : "memory");
        *out = v;
        return 0;
    }

    int wr32(uint32_t off, uint32_t v) const {
        if (!va || (off & 3u) || bytes < 4u || off > bytes - 4u) return -14;
        __asm__ volatile("str %w0,[%1]\n\tdsb sy" :: "r"(v), "r"(va + off) : "memory");
        return 0;
    }

    int wr64(uint32_t off, uint64_t v) const {
        if (!va || (off & 7u) || bytes < 8u || off > bytes - 8u) return -14;
        __asm__ volatile("str %0,[%1]\n\tdsb sy" :: "r"(v), "r"(va + off) : "memory");
        return 0;
    }
};

static uint64_t nowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

static size_t dcacheLineSize()
{
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return (size_t)4u << ((ctr >> 16) & 0xfu);
}

static void dcacheCleanRange(const void *addr, size_t len)
{
    if (!addr || !len) return;
    const size_t line = dcacheLineSize();
    uintptr_t p = (uintptr_t)addr & ~(line - 1u);
    const uintptr_t end = (uintptr_t)addr + len;
    for (; p < end; p += line)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void dcacheInvalRange(void *addr, size_t len)
{
    if (!addr || !len) return;
    const size_t line = dcacheLineSize();
    uintptr_t p = (uintptr_t)addr & ~(line - 1u);
    const uintptr_t end = (uintptr_t)addr + len;
    for (; p < end; p += line)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void flushPhysicalDcache(uint64_t pa, uint64_t bytes)
{
    constexpr uint64_t maxChunk = 1ULL << 20;
    while (bytes) {
        const uint64_t chunk = bytes > maxChunk ? maxChunk : bytes;
        flush_dcache64(pa, static_cast<unsigned>(chunk), 1);
        pa += chunk;
        bytes -= chunk;
    }
}

static void flushMemDescDcache(IOMemoryDescriptor *desc, uint64_t bytes)
{
    if (!desc || !bytes) return;
    const uint64_t limit = desc->getLength();
    if (bytes > limit) bytes = limit;
    uint64_t off = 0u;
    while (off < bytes) {
        IOByteCount segLen = 0;
        const addr64_t pa = desc->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || !segLen) break;
        uint64_t take = (uint64_t)segLen;
        if (take > bytes - off) take = bytes - off;
        flushPhysicalDcache(pa, take);
        off += take;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

struct IrisDmaBuf {
    IOBufferMemoryDescriptor *desc = nullptr;
    IOBufferMemoryDescriptor **extraChunks = nullptr;
    uint32_t extraChunkCount = 0u;
    uint8_t *va = nullptr;
    uint64_t iova = 0u;
    uint32_t allocBytes = 0u;
    uint32_t reqBytes = 0u;
    uint32_t firstChunk = 0u;
    uint32_t numChunks = 0u;
    uint32_t numPages = 0u;
    bool queued = false;
    bool releaseDone = false;
};

struct IrisOutSlot {
    bool active = false;
    bool queued = false;
    bool readyToEmit = false;
    bool zeroCopy = false;
    EldenIrisOutputSurface surf = {};
    uint32_t cbSlot = 0u;
    uint32_t cbPages = 0u;
    uint64_t iova = 0u;
    uint32_t bufSize = 0u;
    IrisDmaBuf staging = {};
    uint32_t doneDataSize = 0u;
    uint64_t doneTimestamp = 0u;
    uint32_t doneFlags = 0u;
    uint64_t doneSeq = 0u;
};

struct IrisInSlot {
    IrisDmaBuf dma = {};
    bool inUse = false;
};

struct IrisCtx {
    uint32_t mode = 0u;
    volatile uint32_t ready = 0u;
    uint8_t encEnabled = 0u;
    MmioWin gcc, videocc, iris, smmu, rsc;
    Sm8750CmdDb cmdDb;
    Sm8750Scm scm;
    Sm8750ScmOps scmOps;

    IOBufferMemoryDescriptor *ucBuf = nullptr;
    IOMemoryMap *ucMap = nullptr;
    uint8_t *ucVa = nullptr;
    uint64_t ucPa = 0u;

    IOBufferMemoryDescriptor *ptBuf = nullptr;
    uint64_t *ptVa = nullptr;
    uint64_t ptPa = 0u;
    uint32_t ptTotalPages = 0u;
    IOBufferMemoryDescriptor *dynPtBuf = nullptr;
    uint64_t *dynPtVa = nullptr;
    uint64_t *dynL3Va = nullptr;
    uint32_t dynPtPages = 0u;
    uint32_t numOutSlots = 0u;

    uint32_t smmuBank = 0u;
    uint32_t smmuAsid = 0u;
    uint32_t smmuSlot0 = 0u;
    uint32_t smmuSlot1 = 0u;
    uint64_t smmuCbOff = 0u;

    IOLock *smmuLock = nullptr;
    IOLock *cmdLock = nullptr;
    IOLock *sessTblLock = nullptr;
    IOLock *pwrLock = nullptr;
    uint8_t intBitmap[ELDEN_IRIS_INT_CHUNKS / 8u];
    uint32_t outSlotMask = 0u;
    uint32_t nextSessionId = 1u;
    EldenIrisDecSession *sessions[kMaxSessions];

    /* Cached SM8750 RPMh cmd-db handles for zero-latency runtime suspend/resume. */
    uint32_t mxcAddr = 0u;
    uint32_t mxcActiveHlvl = 0u;
    uint32_t mxcCurHlvl = 0u;
    Sm8750RpmhArc mmcxArc = {};
    uint32_t mmcxAddr = 0u;
    uint32_t mmcxActiveHlvl = 0u;
    uint32_t mmcxIdleHlvl = 0u;
    uint32_t mmcxCurHlvl = 0u;
    uint32_t mmcxDispVlvl = 0x100u; /* client bit 0: Display (NOM while screen on) */
    uint32_t mmcxIrisVlvl = 0x100u; /* client bit 1: Iris VPU35 */
    uint32_t mmcxCamVlvl  = 0u;     /* client bit 2: Camera subsystem */
    uint32_t mm0Addr = 0u;
    uint32_t mm0ActiveCmd = 0u;
    uint32_t mm0ClientMask = 1u;    /* bit 0: Display, bit 1: Camera */
    uint8_t  mm0CurOn = 1u;
    uint32_t mm1Addr = 0u;
    uint32_t mm1ActiveCmd = 0u;
    uint8_t  mm1CurOn = 0u;
    uint8_t  pmEnabled = 1u;
    uint8_t  zcFlushMode = 1u;      /* 1=pre+post active-span flush, 2=pre-only, 3=skip */
    /* Default 0x1f: HFI PC + SPI206 mask + PAS_SET_REMOTE_STATE(0,0) + VPU power_off + MM1=0 +
     * arbitrated mmcx (bit 0x08 computes max(Display, Iris, Camera), so Display NOM=0x100
     * always protects active 120Hz MDSS) + mxc=0. */
    uint32_t pmMask = 0x1fu;
    volatile uint32_t powered = 0u;
    volatile uint32_t isrActive = 0u;
    volatile uint32_t screenOff = 0u;
    volatile uint8_t  ss3InhibitHeld = 0u;
    volatile uint32_t activeOpens = 0u;
    volatile uint32_t activeSessions = 0u;
    uint64_t lastBusyUs = 0u;
    uint64_t nextPmTryUs = 0u;
    uint32_t suspendCount = 0u;
    uint32_t resumeCount = 0u;
    uint32_t pcBusyStreak = 0u;

    /* Round 24B: APSS RSC DRV-2 SLEEP_TCS (TCS 3..4) & WAKE_TCS (TCS 5..6) controller. */
    uint32_t sleepTcsAutoMask = 0u;
    uint32_t sleepTcsCurMask = 0u;
    volatile uint32_t sleepTcsArmed = 0u;
    uint32_t sleepTcsArmCount = 0u;
    uint32_t sleepTcsDisarmCount = 0u;
    int32_t  sleepTcsLastRc = 0;
    uint64_t sleepTcsScreenOffAtUs = 0u;

    EldenIrisHfi hfi;
    EldenIrisHfiOps hfiOps;

    volatile uint32_t irqCount = 0u;
    volatile uint32_t intrStatus = 0u;
    volatile uint32_t wakeToken = 0u;
    uint32_t dbgLogCount = 0u;
    uint8_t cmdPktBuf[IRIS_HFI_CORE_PKT_MAX];
    uint8_t msgPktBuf[IRIS_HFI_CORE_PKT_MAX];
};

static int irisProgramSleepTcsLocked(IrisCtx *c, uint32_t mask);
static int irisDisarmSleepTcsLocked(IrisCtx *c);
static void irisSs3InhibitSet(IrisCtx *c, bool hold);

/* ---------- RPMh callbacks ---------- */
static uint32_t rpmhRd(void *ctx, uint32_t off)
{
    uint32_t v = UINT32_MAX;
    static_cast<MmioWin *>(ctx)->rd32(off, &v);
    return v;
}
static void rpmhWr(void *ctx, uint32_t off, uint32_t val)
{
    (void)static_cast<MmioWin *>(ctx)->wr32(off, val);
}
static void rpmhDelay(void *ctx, unsigned us)
{
    (void)ctx;
    if (us >= 1000u) IOSleep(us / 1000u);
    else IODelay(us);
}

/* ---------- Power sequencer MMIO callbacks ---------- */
static int pwrRd(void *ctx, EldenIrisBlock blk, uint32_t off, uint32_t *val)
{
    auto *c = static_cast<IrisCtx *>(ctx);
    const MmioWin &w = (blk == EldenIrisBlkGcc) ? c->gcc
                     : (blk == EldenIrisBlkVideocc) ? c->videocc : c->iris;
    return w.rd32(off, val);
}
static int pwrWr(void *ctx, EldenIrisBlock blk, uint32_t off, uint32_t val)
{
    auto *c = static_cast<IrisCtx *>(ctx);
    const MmioWin &w = (blk == EldenIrisBlkGcc) ? c->gcc
                     : (blk == EldenIrisBlkVideocc) ? c->videocc : c->iris;
    return w.wr32(off, val);
}
static void pwrDelay(void *ctx, uint32_t us) { (void)ctx; IODelay(us); }

/* ---------- SCM callbacks ---------- */
static uint64_t scmNowUs(void *ctx) { (void)ctx; return nowUs(); }
static void scmSleepUs(void *ctx, uint32_t us)
{
    (void)ctx;
    if (us >= 1000u) IOSleep((us + 999u) / 1000u);
    else IODelay(us);
}

/* ---------- HFI callbacks ---------- */
static void hfiCleanCb(void *ctx, const void *addr, size_t len) { (void)ctx; dcacheCleanRange(addr, len); }
static void hfiInvalCb(void *ctx, void *addr, size_t len) { (void)ctx; dcacheInvalRange(addr, len); }
static void hfiMbCb(void *ctx) { (void)ctx; __asm__ volatile("dsb sy" ::: "memory"); }
static void hfiDoorbellCb(void *ctx)
{
    auto *c = static_cast<IrisCtx *>(ctx);
    (void)c->iris.wr32(IRIS_CPU_IC_SOFTINT, 1u);
}

/* ---------- SMMU MMIO callbacks ---------- */
static int smmuRd32(void *cookie, size_t off, uint32_t *v) { return static_cast<MmioWin *>(cookie)->rd32((uint32_t)off, v); }
static int smmuRd64(void *cookie, size_t off, uint64_t *v) { return static_cast<MmioWin *>(cookie)->rd64((uint32_t)off, v); }
static int smmuWr32(void *cookie, size_t off, uint32_t v)  { return static_cast<MmioWin *>(cookie)->wr32((uint32_t)off, v); }
static int smmuWr64(void *cookie, size_t off, uint64_t v)  { return static_cast<MmioWin *>(cookie)->wr64((uint32_t)off, v); }
static int smmuBarrier(void *cookie) { (void)cookie; __asm__ volatile("dsb sy" ::: "memory"); return 0; }

/* ---------- Primary GIC SPI 174 (INTID 206) level-high ISR ---------- */
static void irisSpiIsr(void *arg)
{
    auto *c = static_cast<IrisCtx *>(arg);
    if (!c || !c->iris.va) return;
    __atomic_fetch_add(&c->isrActive, 1u, __ATOMIC_ACQ_REL);
    if (!__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE)) {
        if (armcpu_spi_mask) (void)armcpu_spi_mask(ELDEN_IRIS_GIC_INTID, true);
        __atomic_fetch_sub(&c->isrActive, 1u, __ATOMIC_RELEASE);
        return;
    }
    uint32_t st = 0u;
    (void)c->iris.rd32(IRIS_WRAPPER_INTR_STATUS, &st);
    __atomic_fetch_or(&c->intrStatus, st, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&c->irqCount, 1u, __ATOMIC_RELAXED);
    (void)c->iris.wr32(IRIS_CPU_CS_A2HSOFTINTCLR, 1u);
    if (st & IRIS_INTR_A2HWD) {
        uint32_t mask = 0u;
        if (c->iris.rd32(IRIS_WRAPPER_INTR_MASK, &mask) == 0)
            (void)c->iris.wr32(IRIS_WRAPPER_INTR_MASK, mask | IRIS_INTR_A2HWD);
    }
    __atomic_fetch_sub(&c->isrActive, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&c->wakeToken);
}

/* ---------- CB8 Dynamic SMMU Mapping Helpers ---------- */
static void irisSyncTlbLocked(IrisCtx *c)
{
    EldenWifiSmmu4KIo rio = { &c->smmu, (size_t)ELDEN_IRIS_APPS_SMMU_SIZE,
                              smmuRd32, smmuRd64, smmuWr32, smmuWr64, smmuBarrier };
    EldenWifiSmmu4KProgramResult pres = {};
    (void)EldenWifiSmmu4KSyncContextTlb(&rio, c->smmuCbOff, c->smmuAsid, 0u, 1000u, &pres);
}

// The RAW input descriptor is prepared by the caller until hardware completes.
static bool irisPrepareRawPages(IOMemoryDescriptor *desc, uint64_t bytes, uint64_t *ptes)
{
    if (!desc || !ptes || !bytes || bytes > desc->getLength() ||
        bytes > ELDEN_IRIS_OUT_SLOT_SIZE)
        return false;

    const uint32_t numPages = static_cast<uint32_t>((bytes + 4095ULL) >> 12);
    uint32_t mapped = 0u;
    while (mapped < numPages) {
        const uint64_t offset = static_cast<uint64_t>(mapped) << 12;
        IOByteCount length = 0u;
        const addr64_t pa = desc->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
        if (!pa || (pa & 4095ULL) || length < 4096u || (length < bytes - offset && (length & 4095ULL)))
            break;

        const uint64_t segPages = static_cast<uint64_t>(length) >> 12;
        const uint64_t take = length < bytes - offset ? length : bytes - offset;
        flushPhysicalDcache(pa, take);
        for (uint64_t page = 0u; page < segPages && mapped < numPages; ++page, ++mapped)
            ptes[mapped] = (pa + (page << 12)) | ELDEN_IRIS_LEAF_PTE_NC;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return mapped == numPages;
}

static bool irisMapPagesLocked(IrisCtx *c, uint64_t iova, IOMemoryDescriptor *desc,
                               uint32_t numPages, const uint64_t *preparedPtes = nullptr)
{
    if (!c || !c->dynL3Va || !desc || !numPages) return false;
    if (iova < ELDEN_IRIS_DYN_IOVA_BASE) return false;
    const uint64_t relPage = (iova - ELDEN_IRIS_DYN_IOVA_BASE) >> 12;
    const uint64_t maxRel = ((uint64_t)ELDEN_IRIS_INT_IOVA_SIZE +
                             (uint64_t)c->numOutSlots * ELDEN_IRIS_OUT_SLOT_SIZE) >> 12;
    if (relPage + numPages > maxRel) return false;

    uint64_t *pte = &c->dynL3Va[relPage];
    if (preparedPtes) {
        memcpy(pte, preparedPtes, static_cast<size_t>(numPages) * sizeof(*pte));
        dcacheCleanRange(pte, static_cast<size_t>(numPages) * sizeof(*pte));
        irisSyncTlbLocked(c);
        return true;
    }
    uint32_t mapped = 0u;
    uint64_t off = 0u;
    while (mapped < numPages) {
        IOByteCount segLen = 0;
        const addr64_t pa = desc->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || !segLen || (pa & 4095ULL)) {
            memset(pte, 0, (size_t)mapped * sizeof(uint64_t));
            dcacheCleanRange(pte, (size_t)mapped * sizeof(uint64_t));
            return false;
        }
        uint64_t segPages = (uint64_t)segLen >> 12;
        if (!segPages) {
            memset(pte, 0, (size_t)mapped * sizeof(uint64_t));
            dcacheCleanRange(pte, (size_t)mapped * sizeof(uint64_t));
            return false;
        }
        for (uint64_t p = 0; p < segPages && mapped < numPages; ++p, ++mapped)
            pte[mapped] = (pa + (p << 12)) | ELDEN_IRIS_LEAF_PTE_NC;
        off += segPages << 12;
    }
    dcacheCleanRange(pte, (size_t)numPages * sizeof(uint64_t));
    irisSyncTlbLocked(c);
    return true;
}

static void irisUnmapPagesLocked(IrisCtx *c, uint64_t iova, uint32_t numPages)
{
    if (!c || !c->dynL3Va || !numPages || iova < ELDEN_IRIS_DYN_IOVA_BASE) return;
    const uint64_t relPage = (iova - ELDEN_IRIS_DYN_IOVA_BASE) >> 12;
    const uint64_t maxRel = ((uint64_t)ELDEN_IRIS_INT_IOVA_SIZE +
                             (uint64_t)c->numOutSlots * ELDEN_IRIS_OUT_SLOT_SIZE) >> 12;
    if (relPage + numPages > maxRel) return;
    uint64_t *pte = &c->dynL3Va[relPage];
    memset(pte, 0, (size_t)numPages * sizeof(uint64_t));
    dcacheCleanRange(pte, (size_t)numPages * sizeof(uint64_t));
    irisSyncTlbLocked(c);
}

static bool bitmapTest(const uint8_t *bm, uint32_t idx)
{
    return (bm[idx >> 3] & (1u << (idx & 7u))) != 0u;
}
static void bitmapSet(uint8_t *bm, uint32_t idx)
{
    bm[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
}
static void bitmapClear(uint8_t *bm, uint32_t idx)
{
    bm[idx >> 3] &= (uint8_t)~(1u << (idx & 7u));
}

static constexpr uint32_t kIrisDmaChunkBytes = 2u * 1024u * 1024u; /* 2 MiB max per kernel VA chunk for VPU-private bufs */

static bool irisFillDescPtesLocked(IrisCtx *c, uint64_t iova, IOMemoryDescriptor *desc, uint32_t numPages)
{
    if (!c || !c->dynL3Va || !desc || !numPages || iova < ELDEN_IRIS_DYN_IOVA_BASE) return false;
    const uint64_t relPage = (iova - ELDEN_IRIS_DYN_IOVA_BASE) >> 12;
    const uint64_t maxRel = ((uint64_t)ELDEN_IRIS_INT_IOVA_SIZE +
                             (uint64_t)c->numOutSlots * ELDEN_IRIS_OUT_SLOT_SIZE) >> 12;
    if (relPage + numPages > maxRel) return false;

    uint64_t *pte = &c->dynL3Va[relPage];
    uint32_t mapped = 0u;
    uint64_t off = 0u;
    while (mapped < numPages) {
        IOByteCount segLen = 0;
        const addr64_t pa = desc->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || !segLen || (pa & 4095ULL)) {
            memset(pte, 0, (size_t)mapped * sizeof(uint64_t));
            dcacheCleanRange(pte, (size_t)mapped * sizeof(uint64_t));
            return false;
        }
        uint64_t segPages = (uint64_t)segLen >> 12;
        if (!segPages) {
            memset(pte, 0, (size_t)mapped * sizeof(uint64_t));
            dcacheCleanRange(pte, (size_t)mapped * sizeof(uint64_t));
            return false;
        }
        for (uint64_t p = 0; p < segPages && mapped < numPages; ++p, ++mapped)
            pte[mapped] = (pa + (p << 12)) | ELDEN_IRIS_LEAF_PTE_NC;
        off += segPages << 12;
    }
    return true;
}

static IOBufferMemoryDescriptor *irisAllocZeroChunk(uint32_t chunkBytes, uint8_t **outVa)
{
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), chunkBytes, 4096u);
    if (!desc) return nullptr;
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        return nullptr;
    }
    uint8_t *va = static_cast<uint8_t *>(desc->getBytesNoCopy());
    if (va)
        dcacheCleanRange(va, chunkBytes);
    else
        flushMemDescDcache(desc, chunkBytes);
    if (outVa) *outVa = va;
    return desc;
}

static int irisAllocIntBuf(IrisCtx *c, uint32_t bytes, IrisDmaBuf *out, bool needCpuVa = true)
{
    if (!c || !out || !bytes) return -22;
    memset(out, 0, sizeof(*out));
    const uint32_t allocBytes = (bytes + 4095u) & ~4095u;
    const uint32_t numPages = allocBytes >> 12;
    const uint32_t numChunks = (allocBytes + (uint32_t)ELDEN_IRIS_INT_GRANULE - 1u) /
                               (uint32_t)ELDEN_IRIS_INT_GRANULE;

    /* VPU-private internal scratch buffers (e.g. 1904x3040 enc bin=57.5 MiB, dpb=33.7 MiB) never need
     * a single contiguous kernel VA mapping: split into <=2 MiB descriptors mapped contiguously in
     * CB8 SMMU IOVA so kernel_map fragmentation after Camera/app bursts can never trigger ENOMEM (-12). */
    const bool useChunked = (!needCpuVa && allocBytes > kIrisDmaChunkBytes);
    const uint32_t totalDescs = useChunked
        ? ((allocBytes + kIrisDmaChunkBytes - 1u) / kIrisDmaChunkBytes)
        : 1u;

    uint8_t *va0 = nullptr;
    const uint32_t firstBytes = useChunked ? kIrisDmaChunkBytes : allocBytes;
    IOBufferMemoryDescriptor *desc0 = irisAllocZeroChunk(firstBytes, &va0);
    if (!desc0) {
        printf("ELDEN-IRIS: allocIntBuf fail bytes=%u needVa=%u chunk=0/%u\n",
               allocBytes, needCpuVa ? 1u : 0u, totalDescs);
        return -12;
    }

    IOBufferMemoryDescriptor **extra = nullptr;
    const uint32_t extraCount = totalDescs - 1u;
    if (extraCount > 0u) {
        extra = static_cast<IOBufferMemoryDescriptor **>(
            IOMallocData(extraCount * sizeof(IOBufferMemoryDescriptor *)));
        if (!extra) {
            desc0->complete(kIODirectionInOut);
            desc0->release();
            return -12;
        }
        memset(extra, 0, extraCount * sizeof(IOBufferMemoryDescriptor *));
        uint32_t rem = allocBytes - firstBytes;
        for (uint32_t idx = 0u; idx < extraCount; ++idx) {
            const uint32_t cb = (rem > kIrisDmaChunkBytes) ? kIrisDmaChunkBytes : rem;
            extra[idx] = irisAllocZeroChunk(cb, nullptr);
            if (!extra[idx]) {
                printf("ELDEN-IRIS: allocIntBuf fail bytes=%u needVa=0 chunk=%u/%u\n",
                       allocBytes, idx + 1u, totalDescs);
                for (uint32_t j = 0u; j < idx; ++j) {
                    extra[j]->complete(kIODirectionInOut);
                    extra[j]->release();
                }
                IOFreeData(extra, extraCount * sizeof(IOBufferMemoryDescriptor *));
                desc0->complete(kIODirectionInOut);
                desc0->release();
                return -12;
            }
            rem -= cb;
        }
    }

    auto freeAllDescs = [&]() {
        if (extra) {
            for (uint32_t j = 0u; j < extraCount; ++j) {
                if (extra[j]) {
                    extra[j]->complete(kIODirectionInOut);
                    extra[j]->release();
                }
            }
            IOFreeData(extra, extraCount * sizeof(IOBufferMemoryDescriptor *));
        }
        desc0->complete(kIODirectionInOut);
        desc0->release();
    };

    IOLockLock(c->smmuLock);
    uint32_t run = 0u, first = 0u;
    bool found = false;
    for (uint32_t i = 0; i < (uint32_t)ELDEN_IRIS_INT_CHUNKS; ++i) {
        if (!bitmapTest(c->intBitmap, i)) {
            if (run == 0u) first = i;
            if (++run == numChunks) { found = true; break; }
        } else {
            run = 0u;
        }
    }
    if (!found) {
        IOLockUnlock(c->smmuLock);
        freeAllDescs();
        return -28;
    }
    const uint64_t iova = ELDEN_IRIS_INT_IOVA_BASE + (uint64_t)first * ELDEN_IRIS_INT_GRANULE;
    bool mapOk = true;
    if (!useChunked) {
        mapOk = irisMapPagesLocked(c, iova, desc0, numPages);
    } else {
        uint32_t pageOff = 0u;
        uint32_t rem = allocBytes;
        for (uint32_t d = 0u; d < totalDescs; ++d) {
            IOBufferMemoryDescriptor *cur = (d == 0u) ? desc0 : extra[d - 1u];
            const uint32_t cb = (rem > kIrisDmaChunkBytes) ? kIrisDmaChunkBytes : rem;
            const uint32_t cp = cb >> 12;
            if (!irisFillDescPtesLocked(c, iova + ((uint64_t)pageOff << 12), cur, cp)) {
                if (pageOff > 0u)
                    irisUnmapPagesLocked(c, iova, pageOff);
                mapOk = false;
                break;
            }
            pageOff += cp;
            rem -= cb;
        }
        if (mapOk) {
            const uint64_t relPage = (iova - ELDEN_IRIS_DYN_IOVA_BASE) >> 12;
            dcacheCleanRange(&c->dynL3Va[relPage], (size_t)numPages * sizeof(uint64_t));
            irisSyncTlbLocked(c);
        }
    }
    if (!mapOk) {
        IOLockUnlock(c->smmuLock);
        freeAllDescs();
        return -5;
    }
    for (uint32_t i = 0; i < numChunks; ++i)
        bitmapSet(c->intBitmap, first + i);
    IOLockUnlock(c->smmuLock);

    out->desc = desc0;
    out->extraChunks = extra;
    out->extraChunkCount = extraCount;
    out->va = useChunked ? nullptr : va0;
    out->iova = iova;
    out->allocBytes = allocBytes;
    out->reqBytes = bytes;
    out->firstChunk = first;
    out->numChunks = numChunks;
    out->numPages = numPages;
    return 0;
}

static void irisFreeIntBuf(IrisCtx *c, IrisDmaBuf *b)
{
    if (!c || !b || !b->desc) return;
    IOLockLock(c->smmuLock);
    irisUnmapPagesLocked(c, b->iova, b->numPages);
    for (uint32_t i = 0; i < b->numChunks; ++i)
        bitmapClear(c->intBitmap, b->firstChunk + i);
    IOLockUnlock(c->smmuLock);
    if (b->extraChunks) {
        for (uint32_t i = 0u; i < b->extraChunkCount; ++i) {
            if (b->extraChunks[i]) {
                b->extraChunks[i]->complete(kIODirectionInOut);
                b->extraChunks[i]->release();
            }
        }
        IOFreeData(b->extraChunks, b->extraChunkCount * sizeof(IOBufferMemoryDescriptor *));
    }
    b->desc->complete(kIODirectionInOut);
    b->desc->release();
    memset(b, 0, sizeof(*b));
}

static int irisMapOutSlot(IrisCtx *c, IOMemoryDescriptor *desc, uint64_t bytes,
                          uint32_t *outSlot, uint64_t *outIova, uint32_t *outPages,
                          const uint64_t *preparedPtes = nullptr)
{
    if (!c || !desc || !bytes || bytes > ELDEN_IRIS_OUT_SLOT_SIZE) return -22;
    const uint32_t numPages = (uint32_t)((bytes + 4095ULL) >> 12);
    IOLockLock(c->smmuLock);
    uint32_t slot = c->numOutSlots;
    for (uint32_t i = 0; i < c->numOutSlots; ++i) {
        if (!(c->outSlotMask & (1u << i))) { slot = i; break; }
    }
    if (slot >= c->numOutSlots) {
        IOLockUnlock(c->smmuLock);
        return -28;
    }
    const uint64_t iova = ELDEN_IRIS_OUT_IOVA_BASE + (uint64_t)slot * ELDEN_IRIS_OUT_SLOT_SIZE;
    if (!irisMapPagesLocked(c, iova, desc, numPages, preparedPtes)) {
        IOLockUnlock(c->smmuLock);
        return -5;
    }
    c->outSlotMask |= (1u << slot);
    IOLockUnlock(c->smmuLock);
    *outSlot = slot;
    *outIova = iova;
    *outPages = numPages;
    return 0;
}

static void irisUnmapOutSlot(IrisCtx *c, uint32_t slot, uint32_t pages)
{
    if (!c || slot >= c->numOutSlots) return;
    const uint64_t iova = ELDEN_IRIS_OUT_IOVA_BASE + (uint64_t)slot * ELDEN_IRIS_OUT_SLOT_SIZE;
    IOLockLock(c->smmuLock);
    irisUnmapPagesLocked(c, iova, pages);
    c->outSlotMask &= ~(1u << slot);
    IOLockUnlock(c->smmuLock);
}

/* ---------- HFI Send Helpers (serialized via c->cmdLock) ---------- */
static int irisSendSessOpen(IrisCtx *c, uint32_t sid)
{
    IOLockLock(c->cmdLock);
    uint32_t n = elden_iris_hfi_build_sess_open(&c->hfi, sid, c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
    IOLockUnlock(c->cmdLock);
    return rc;
}

static int irisSendSessCmd(IrisCtx *c, uint32_t sid, uint32_t cmd, uint32_t flags,
                           uint32_t port, uint32_t pinfo, const void *pay, uint32_t plen)
{
    IOLockLock(c->cmdLock);
    uint32_t n = elden_iris_hfi_build_sess_cmd(&c->hfi, sid, cmd, flags, port, pinfo, pay, plen,
                                               c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
    IOLockUnlock(c->cmdLock);
    return rc;
}

static int irisSendPropU32(IrisCtx *c, uint32_t sid, uint32_t prop, uint32_t port,
                           uint32_t pinfo, uint32_t val)
{
    return irisSendSessCmd(c, sid, prop, 0u, port, pinfo, &val, sizeof(val));
}

static int irisSendPropU64(IrisCtx *c, uint32_t sid, uint32_t prop, uint32_t port,
                           uint32_t lo, uint32_t hi)
{
    uint32_t pay[2] = { lo, hi };
    return irisSendSessCmd(c, sid, prop, 0u, port, IRIS_HFI_PAYLOAD_64_PACKED, pay, sizeof(pay));
}

static int irisSendSubscribePsc(IrisCtx *c, uint32_t sid, uint32_t hfiCodec, uint32_t port)
{
    IOLockLock(c->cmdLock);
    uint32_t n = elden_iris_hfi_build_subscribe_psc(&c->hfi, sid, hfiCodec, port,
                                                    c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
    IOLockUnlock(c->cmdLock);
    return rc;
}

static int irisSendSubscribeProp(IrisCtx *c, uint32_t sid, uint32_t hfiCodec, uint32_t port)
{
    IOLockLock(c->cmdLock);
    uint32_t n = elden_iris_hfi_build_subscribe_prop(&c->hfi, sid, hfiCodec, port,
                                                     c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
    IOLockUnlock(c->cmdLock);
    return rc;
}

static int irisSendBuffer(IrisCtx *c, uint32_t sid, uint32_t port, uint32_t pktFlags,
                          const IrisHfiBuffer *hb)
{
    IOLockLock(c->cmdLock);
    uint32_t n = elden_iris_hfi_build_buffer(&c->hfi, sid, port, pktFlags, hb,
                                             c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
    IOLockUnlock(c->cmdLock);
    return rc;
}

/* ---------- Hardware Bring-Up & Runtime PM Steps (Phase 1 + Dynamic CB8 Extension) ---------- */
/* Shared DRV2 mmcx.lvl max-vote arbiter (caller MUST hold c->pwrLock). */
static int irisApplyMmcxLocked(IrisCtx *c)
{
    if (!c || !c->mmcxAddr || !c->mmcxArc.present)
        return -11;
    uint32_t effVlvl = c->mmcxDispVlvl;
    if (c->mmcxIrisVlvl > effVlvl) effVlvl = c->mmcxIrisVlvl;
    if (c->mmcxCamVlvl  > effVlvl) effVlvl = c->mmcxCamVlvl;
    uint32_t hlvl = 0u;
    if (effVlvl > 0u) {
        if (Sm8750RpmhArcLevel(&c->mmcxArc, effVlvl, &hlvl) != 0)
            Sm8750RpmhArcTop(&c->mmcxArc, &hlvl);
    }
    if (hlvl == c->mmcxCurHlvl)
        return 0;
    Sm8750RpmhIo rscIo = { &c->rsc, rpmhRd, rpmhWr, rpmhDelay };
    Sm8750RpmhResult res = {};
    const Sm8750RpmhCmd cmd[1] = { { c->mmcxAddr, hlvl } };
    int rc = Sm8750RpmhWriteActive(&rscIo, cmd, 1u, 0x1u, &res);
    if (rc) {
        printf("ELDEN-IRIS: RPMh mmcx(vlvl=0x%x hlvl=%u) fail rc=%d step=%u tcs=%u st=0x%x\n",
               effVlvl, hlvl, rc, res.step, res.tcs, res.status);
        return rc;
    }
    c->mmcxCurHlvl = hlvl;
    return 0;
}

static int irisVoteRpmhPowerMask(IrisCtx *c, bool on, uint32_t mask)
{
    Sm8750RpmhIo rscIo = { &c->rsc, rpmhRd, rpmhWr, rpmhDelay };
    Sm8750RpmhResult res = {};
    int rc = 0;

    if (on) {
        if (mask & 0x10u) {
            const Sm8750RpmhCmd cmd[1] = { { c->mxcAddr, c->mxcActiveHlvl } };
            rc = Sm8750RpmhWriteActive(&rscIo, cmd, 1u, 0x1u, &res);
            if (rc) {
                printf("ELDEN-IRIS: RPMh mxc ON fail rc=%d step=%u tcs=%u st=0x%x\n",
                       rc, res.step, res.tcs, res.status);
                return rc;
            }
            c->mxcCurHlvl = c->mxcActiveHlvl;
        }
        if (mask & 0x08u) {
            c->mmcxIrisVlvl = 0x100u;
            rc = irisApplyMmcxLocked(c);
            if (rc) return rc;
        }
        if (mask & 0x04u) {
            const Sm8750RpmhCmd bcmCmds[1] = { { c->mm1Addr, c->mm1ActiveCmd } };
            rc = Sm8750RpmhWriteActive(&rscIo, bcmCmds, 1u, 0x1u, &res);
            if (rc) {
                printf("ELDEN-IRIS: RPMh MM1 ON fail rc=%d step=%u tcs=%u st=0x%x\n",
                       rc, res.step, res.tcs, res.status);
                return rc;
            }
            c->mm1CurOn = 1u;
        }
        return 0;
    }

    /* Power-off order: commit MM1=0 (bit 0x04) first, then arbitrated mmcx (bit 0x08), then mxc (bit 0x10). */
    if (mask & 0x04u) {
        const Sm8750RpmhCmd bcmOff[1] = { { c->mm1Addr, Sm8750BcmCommand(1, 0, 0u, 0u) } };
        rc = Sm8750RpmhWriteActive(&rscIo, bcmOff, 1u, 0x1u, &res);
        if (rc) {
            printf("ELDEN-IRIS: RPMh MM1 OFF fail rc=%d step=%u tcs=%u st=0x%x\n",
                   rc, res.step, res.tcs, res.status);
            return rc;
        }
        c->mm1CurOn = 0u;
    }
    if (mask & 0x08u) {
        c->mmcxIrisVlvl = 0u;
        rc = irisApplyMmcxLocked(c);
        if (rc) return rc;
    }
    if ((mask & 0x10u) && (&elden_cam_is_active == nullptr || elden_cam_is_active() == 0)) {
        const Sm8750RpmhCmd cmd[1] = { { c->mxcAddr, 0u } };
        rc = Sm8750RpmhWriteActive(&rscIo, cmd, 1u, 0x1u, &res);
        if (rc) {
            printf("ELDEN-IRIS: RPMh mxc OFF fail rc=%d step=%u tcs=%u st=0x%x\n",
                   rc, res.step, res.tcs, res.status);
            return rc;
        }
        c->mxcCurHlvl = 0u;
    }
    return 0;
}

static int irisVoteRpmhPower(IrisCtx *c, bool on)
{
    return irisVoteRpmhPowerMask(c, on, on ? 0x1cu : (c->pmMask & 0x1cu));
}

static int irisVoteRpmh(IrisCtx *c)
{
    MmioWin dbWin;
    if (!dbWin.map(ELDEN_IRIS_CMD_DB_BASE, (uint32_t)ELDEN_IRIS_CMD_DB_SIZE)) return -12;
    Sm8750RpmhIo dbReader = { &dbWin, rpmhRd, nullptr, nullptr };
    int rc = Sm8750CmdDbCopy(&dbReader, &c->cmdDb);
    dbWin.unmap();
    if (rc) {
        printf("ELDEN-IRIS: cmd-db copy fail rc=%d\n", rc);
        return rc;
    }

    Sm8750RpmhArc mxc = {}, mmcx = {};
    unsigned mxcCnt = 0u, mmcxCnt = 0u;
    rc = Sm8750CmdDbArc(&c->cmdDb, "mxc.lvl", &mxc.addr, mxc.vlvl, &mxcCnt);
    if (rc) { printf("ELDEN-IRIS: cmd-db mxc.lvl fail rc=%d\n", rc); return rc; }
    mxc.count = (uint8_t)mxcCnt; mxc.present = 1u;

    rc = Sm8750CmdDbArc(&c->cmdDb, "mmcx.lvl", &mmcx.addr, mmcx.vlvl, &mmcxCnt);
    if (rc) { printf("ELDEN-IRIS: cmd-db mmcx.lvl fail rc=%d\n", rc); return rc; }
    mmcx.count = (uint8_t)mmcxCnt; mmcx.present = 1u;

    uint32_t mm1Addr = 0u, mm1Unit = 0u;
    uint16_t mm1Width = 0u;
    uint8_t mm1Vcd = 0u;
    rc = Sm8750CmdDbBcm(&c->cmdDb, "MM1", &mm1Addr, &mm1Unit, &mm1Width, &mm1Vcd);
    if (rc || !mm1Unit || !mm1Width) {
        printf("ELDEN-IRIS: cmd-db MM1 fail rc=%d unit=%u w=%u\n", rc, mm1Unit, mm1Width);
        return rc ? rc : -71;
    }

    uint32_t mm0Addr = 0u, mm0Unit = 0u;
    uint16_t mm0Width = 0u;
    uint8_t mm0Vcd = 0u;
    if (Sm8750CmdDbBcm(&c->cmdDb, "MM0", &mm0Addr, &mm0Unit, &mm0Width, &mm0Vcd) == 0 &&
        mm0Addr && mm0Unit && mm0Width) {
        uint64_t peak0 = (10000000ULL * mm0Width) / 32ULL;
        uint64_t vote0 = (peak0 * 1000ULL) / mm0Unit;
        if (vote0 < 1ULL) vote0 = 1ULL;
        if (vote0 > 0x3fffULL) vote0 = 0x3fffULL;
        c->mm0Addr = mm0Addr;
        c->mm0ActiveCmd = Sm8750BcmCommand(1, 1, (uint32_t)vote0, (uint32_t)vote0);
        c->mm0ClientMask = 1u;
        c->mm0CurOn = 1u;
    }

    uint32_t mxcHlvl = 0u, mmcxHlvl = 0u, mmcxIdleHlvl = 0u;
    if (Sm8750RpmhArcLevel(&mxc, 0x100u, &mxcHlvl) != 0)
        Sm8750RpmhArcTop(&mxc, &mxcHlvl);
    if (Sm8750RpmhArcLevel(&mmcx, 0x100u, &mmcxHlvl) != 0)
        Sm8750RpmhArcTop(&mmcx, &mmcxHlvl);
    if (Sm8750RpmhArcLevel(&mmcx, 0x40u, &mmcxIdleHlvl) != 0)
        mmcxIdleHlvl = mmcxHlvl;

    uint64_t peak = (15000000ULL * mm1Width) / 32ULL;
    uint64_t vote = (peak * 1000ULL) / mm1Unit;
    if (vote < 1ULL) vote = 1ULL;
    if (vote > 0x3fffULL) vote = 0x3fffULL;
    const uint32_t mm1Cmd = Sm8750BcmCommand(1, 1, (uint32_t)vote, (uint32_t)vote);

    c->mxcAddr = mxc.addr;
    c->mxcActiveHlvl = mxcHlvl;
    c->mmcxArc = mmcx;
    c->mmcxAddr = mmcx.addr;
    c->mmcxActiveHlvl = mmcxHlvl;
    c->mmcxIdleHlvl = mmcxIdleHlvl;
    c->mmcxCurHlvl = UINT32_MAX; /* force initial active vote commit */
    c->mmcxDispVlvl = 0x100u;
    c->mmcxIrisVlvl = 0x100u;
    c->mmcxCamVlvl  = 0u;
    c->mm1Addr = mm1Addr;
    c->mm1ActiveCmd = mm1Cmd;

    rc = irisVoteRpmhPower(c, true);
    if (rc) return rc;

    /* Ensure DRV-2 holds active mx.lvl/cx.lvl = NOM (0x100) for UFS 4.0 @ 403 MHz (sm8750.dtsi)
     * independent of Wi-Fi boot timing; APSS RSC SLEEP_TCS drops cx/mx to 0 during dark SS3. */
    {
        Sm8750RpmhArc mxArc = {}, cxArc = {};
        unsigned mxCnt = 0u, cxCnt = 0u;
        uint32_t mxNom = 5u, cxNom = 5u;
        if (Sm8750CmdDbArc(&c->cmdDb, "mx.lvl", &mxArc.addr, mxArc.vlvl, &mxCnt) == 0 && mxCnt >= 2u &&
            Sm8750CmdDbArc(&c->cmdDb, "cx.lvl", &cxArc.addr, cxArc.vlvl, &cxCnt) == 0 && cxCnt >= 2u) {
            mxArc.count = (uint8_t)mxCnt; mxArc.present = 1u;
            cxArc.count = (uint8_t)cxCnt; cxArc.present = 1u;
            if (Sm8750RpmhArcLevel(&mxArc, 0x100u, &mxNom) == 0 &&
                Sm8750RpmhArcLevel(&cxArc, 0x100u, &cxNom) == 0) {
                Sm8750RpmhIo rscIo = { &c->rsc, rpmhRd, rpmhWr, rpmhDelay };
                Sm8750RpmhResult res = {};
                const Sm8750RpmhCmd cmds[2] = { { mxArc.addr, mxNom }, { cxArc.addr, cxNom } };
                int crc = Sm8750RpmhWriteActive(&rscIo, cmds, 2u, 0x3u, &res);
                printf("ELDEN-IRIS: UFS-safe active floor mx=%u cx=%u rc=%d\n", mxNom, cxNom, crc);
            }
        }
    }

    printf("ELDEN-IRIS: RPMh OK mxc=0x%x(hlvl=%u) mmcx=0x%x(hlvl=%u/idle=%u) MM1=0x%x(cmd=0x%08x) MM0=0x%x(cmd=0x%08x)\n",
           mxc.addr, mxcHlvl, mmcx.addr, mmcxHlvl, mmcxIdleHlvl, mm1Addr, mm1Cmd, c->mm0Addr, c->mm0ActiveCmd);
    return 0;
}

/* Must be called with c->pwrLock held, 0 active sessions, and c->activeOpens == 0.
 * Mirrors Linux iris_hfi_pm_suspend(): prepare_pc -> PAS_SET_REMOTE_STATE(0, 0) ->
 * iris_vpu35_power_off_hw + controller + PLL0 standby -> drop MM1/mxc/mmcx votes. */
static int irisRuntimeSuspendLocked(IrisCtx *c, uint32_t mask)
{
    if (!__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE))
        return 0;

    EldenIrisPwrIo pio = { c, pwrRd, pwrWr, pwrDelay };
    EldenIrisPwrDiag pdiag = {};
    if (mask & 0x01u) {
        int needCmd = 0;
        uint32_t ctrlSt = 0u, tzCpu = 0u;
        EldenIrisPwrStatus ps = elden_iris_vpu_check_pc_ready(&pio, &needCmd, &ctrlSt, &tzCpu, &pdiag);
        if (ps == EldenIrisPwrBusy)
            return -16;
        if (ps != EldenIrisPwrOk) {
            printf("ELDEN-IRIS: PM suspend check_pc fail rc=%d step=%u reg=0x%x val=0x%08x\n",
                   (int)ps, pdiag.step, pdiag.reg, pdiag.last_val);
            return -5;
        }

        if (needCmd) {
            IOLockLock(c->cmdLock);
            uint32_t n = elden_iris_hfi_build_sys_pc_prep(&c->hfi, c->cmdPktBuf, sizeof(c->cmdPktBuf));
            int hrc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
            IOLockUnlock(c->cmdLock);
            if (hrc != 0) {
                printf("ELDEN-IRIS: PM suspend pc_prep cmd fail rc=%d\n", hrc);
                return -16;
            }
            ps = elden_iris_vpu_wait_pc_ready(&pio, &pdiag);
            if (ps != EldenIrisPwrOk) {
                printf("ELDEN-IRIS: PM suspend wait_pc busy/to rc=%d step=%u ctrl=0x%08x last=0x%08x\n",
                       (int)ps, pdiag.step, pdiag.ctrl_status, pdiag.last_val);
                return -16;
            }
        }

        /* Mask IRQs at both Iris wrapper and GIC (matching Linux disable_irq(core->irq)) before
         * TZ remote-state suspend / GDSC collapse / ARES reset so level-high SPI 206 cannot storm. */
        (void)elden_iris_vpu_mask_irqs(&pio, &pdiag);
        if (armcpu_spi_mask) (void)armcpu_spi_mask(ELDEN_IRIS_GIC_INTID, true);
        __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
        __asm__ volatile("dsb sy" ::: "memory");
        for (uint32_t i = 0; i < 1000u && __atomic_load_n(&c->isrActive, __ATOMIC_ACQUIRE) != 0u; ++i)
            IODelay(10);

        Sm8750SmcResult sr = {};
        Sm8750ScmStatus ss = Sm8750ScmPasSetRemoteState(&c->scm, 0u, 0u, &sr);
        if (ss != Sm8750ScmOk) {
            printf("ELDEN-IRIS: PM suspend set_remote_state(0) fail ss=%d x0=%lld x1=0x%llx\n",
                   (int)ss, (long long)sr.x0, (unsigned long long)sr.x1);
            __atomic_store_n(&c->powered, 1u, __ATOMIC_RELEASE);
            uint32_t imask = 0u;
            if (c->iris.rd32(IRIS_WRAPPER_INTR_MASK, &imask) == 0)
                (void)c->iris.wr32(IRIS_WRAPPER_INTR_MASK, imask & ~(IRIS_INTR_A2H | IRIS_INTR_A2HWD));
            if (armcpu_spi_mask) (void)armcpu_spi_mask(ELDEN_IRIS_GIC_INTID, false);
            return -5;
        }
    }

    if (mask & 0x02u) {
        EldenIrisPwrStatus ps = elden_iris_vpu_power_off(&pio, &pdiag);
        if (ps != EldenIrisPwrOk) {
            printf("ELDEN-IRIS: PM suspend power_off warn rc=%d step=%u reg=0x%x val=0x%08x\n",
                   (int)ps, pdiag.step, pdiag.reg, pdiag.last_val);
        }
    }

    if (mask & 0x1cu) {
        (void)irisVoteRpmhPowerMask(c, false, mask & 0x1cu);
    }
    if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) == 0u)
        irisSs3InhibitSet(c, false);
    c->suspendCount++;
    const uint64_t spiCnt = armcpu_spi_count ? armcpu_spi_count(ELDEN_IRIS_GIC_INTID) : (uint64_t)c->irqCount;
    printf("ELDEN-IRIS: PM suspend OK n=%u mask=0x%x spi206=%llu (mm1=%u mxc=%u mmcx=%u)\n",
           c->suspendCount, mask, (unsigned long long)spiCnt, c->mm1CurOn, c->mxcCurHlvl, c->mmcxCurHlvl);
    return 0;
}

/* Must be called with c->pwrLock held.
 * Mirrors Linux iris_hfi_pm_resume(): inhibit dark-SS3 -> restore RPMh -> videocc+PLL0 ->
 * MVS0C+MVS0 power_on -> PAS_SET_REMOTE_STATE(1, 0) -> vpu_boot_regs + MVS0 HW_CONTROL -> HFI_PROP_INTRA_PC=1. */
static int irisDisarmSleepTcsLocked(IrisCtx *c);
static int irisProgramSleepTcsLocked(IrisCtx *c, uint32_t mask);

static int irisRuntimeResumeLocked(IrisCtx *c)
{
    if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE))
        return 0;

    const uint64_t t0 = nowUs();
    /* Hold elden_psci_ss3_inhibit + disarm SLEEP_TCS BEFORE touching RPMh/VIDEOCC/VPU so
     * APSS SLEEP_TCS cannot cut MM1/mxc out from under a live VPU during screen-off decode/encode! */
    irisSs3InhibitSet(c, true);
    if (__atomic_load_n(&c->sleepTcsArmed, __ATOMIC_ACQUIRE) != 0u) {
        (void)irisDisarmSleepTcsLocked(c);
    }
    if (irisVoteRpmhPower(c, true) != 0) {
        irisSs3InhibitSet(c, false);
        return -5;
    }

    EldenIrisPwrIo pio = { c, pwrRd, pwrWr, pwrDelay };
    EldenIrisPwrDiag pdiag = {};
    EldenIrisPwrStatus ps = elden_iris_videocc_init(&pio, &pdiag);
    if (ps != EldenIrisPwrOk) {
        printf("ELDEN-IRIS: PM resume videocc_init fail rc=%d step=%u reg=0x%x val=0x%08x\n",
               (int)ps, pdiag.step, pdiag.reg, pdiag.last_val);
        (void)irisVoteRpmhPower(c, false);
        irisSs3InhibitSet(c, false);
        return -5;
    }
    ps = elden_iris_vpu_power_on(&pio, &pdiag);
    if (ps != EldenIrisPwrOk) {
        printf("ELDEN-IRIS: PM resume vpu_power_on fail rc=%d step=%u reg=0x%x val=0x%08x\n",
               (int)ps, pdiag.step, pdiag.reg, pdiag.last_val);
        (void)elden_iris_vpu_power_off(&pio, &pdiag);
        (void)irisVoteRpmhPower(c, false);
        irisSs3InhibitSet(c, false);
        return -5;
    }

    Sm8750SmcResult sr = {};
    Sm8750ScmStatus ss = Sm8750ScmPasSetRemoteState(&c->scm, 1u, 0u, &sr);
    if (ss != Sm8750ScmOk) {
        printf("ELDEN-IRIS: PM resume set_remote_state(1) fail ss=%d x0=%lld x1=0x%llx\n",
               (int)ss, (long long)sr.x0, (unsigned long long)sr.x1);
        (void)elden_iris_vpu_power_off(&pio, &pdiag);
        (void)irisVoteRpmhPower(c, false);
        irisSs3InhibitSet(c, false);
        return -5;
    }

    __atomic_store_n(&c->intrStatus, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&c->powered, 1u, __ATOMIC_RELEASE);
    __asm__ volatile("dsb sy" ::: "memory");
    if (armcpu_spi_mask) (void)armcpu_spi_mask(ELDEN_IRIS_GIC_INTID, false);

    ps = elden_iris_vpu_boot_regs(&pio,
                                  (uint32_t)ELDEN_IRIS_UC_IOVA,
                                  ELDEN_IRIS_UC_REGION_SIZE,
                                  (uint32_t)ELDEN_IRIS_UC_IOVA,
                                  (uint32_t)(ELDEN_IRIS_UC_IOVA + ELDEN_IRIS_SFR_OFFSET),
                                  &pdiag);
    if (ps != EldenIrisPwrOk) {
        char sfr[128];
        elden_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
        printf("ELDEN-IRIS: PM resume boot_regs fail rc=%d step=%u ctrl=0x%08x sfr='%s'\n",
               (int)ps, pdiag.step, pdiag.ctrl_status, sfr);
        if (armcpu_spi_mask) (void)armcpu_spi_mask(ELDEN_IRIS_GIC_INTID, true);
        __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
        (void)Sm8750ScmPasSetRemoteState(&c->scm, 0u, 0u, &sr);
        (void)elden_iris_vpu_power_off(&pio, &pdiag);
        (void)irisVoteRpmhPower(c, false);
        irisSs3InhibitSet(c, false);
        return -5;
    }

    IOLockLock(c->cmdLock);
    uint32_t len = elden_iris_hfi_build_intra_pc(&c->hfi, 1u, c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int hrc = len ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, len) : -22;
    IOLockUnlock(c->cmdLock);
    if (hrc != 0) {
        printf("ELDEN-IRIS: PM resume intra_pc cmd fail rc=%d\n", hrc);
        if (armcpu_spi_mask) (void)armcpu_spi_mask(ELDEN_IRIS_GIC_INTID, true);
        __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
        (void)Sm8750ScmPasSetRemoteState(&c->scm, 0u, 0u, &sr);
        (void)elden_iris_vpu_power_off(&pio, &pdiag);
        (void)irisVoteRpmhPower(c, false);
        irisSs3InhibitSet(c, false);
        return -5;
    }

    c->lastBusyUs = nowUs();
    c->pcBusyStreak = 0u;
    c->resumeCount++;
    const uint64_t spiCnt = armcpu_spi_count ? armcpu_spi_count(ELDEN_IRIS_GIC_INTID) : (uint64_t)c->irqCount;
    printf("ELDEN-IRIS: PM resume OK n=%u spi206=%llu dt=%llu us ctrl=0x%08x\n",
           c->resumeCount, (unsigned long long)spiCnt,
           (unsigned long long)(c->lastBusyUs - t0), pdiag.ctrl_status);
    thread_wakeup((event_t)&c->wakeToken);
    return 0;
}

static int irisEnsurePoweredForOpen(IrisCtx *c)
{
    IOLockLock(c->pwrLock);
    int rc = 0;
    if (!__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE))
        rc = irisRuntimeResumeLocked(c);
    if (rc == 0) {
        __atomic_fetch_add(&c->activeOpens, 1u, __ATOMIC_ACQ_REL);
        c->lastBusyUs = nowUs();
    }
    IOLockUnlock(c->pwrLock);
    return rc;
}

static void irisFinishOpenGuard(IrisCtx *c, bool wakeDispatcher)
{
    IOLockLock(c->pwrLock);
    if (__atomic_load_n(&c->activeOpens, __ATOMIC_ACQUIRE) > 0u)
        __atomic_fetch_sub(&c->activeOpens, 1u, __ATOMIC_ACQ_REL);
    c->lastBusyUs = nowUs();
    IOLockUnlock(c->pwrLock);
    if (wakeDispatcher)
        thread_wakeup((event_t)&c->wakeToken);
}

static void irisMarkSessionClosed(IrisCtx *c)
{
    IOLockLock(c->pwrLock);
    c->lastBusyUs = nowUs();
    c->nextPmTryUs = 0u;
    c->pcBusyStreak = 0u;
    IOLockUnlock(c->pwrLock);
    thread_wakeup((event_t)&c->wakeToken);
}

static int irisSetupSmmu(IrisCtx *c)
{
    uint32_t cr0 = 0, id0 = 0, id1 = 0, id2 = 0;
    if (c->smmu.rd32(0x00u, &cr0) || c->smmu.rd32(0x20u, &id0) ||
        c->smmu.rd32(0x24u, &id1) || c->smmu.rd32(0x28u, &id2))
        return -5;
    if ((cr0 & 1u) != 0u) {
        printf("ELDEN-IRIS: SMMU CLIENTPD set cr0=0x%08x\n", cr0);
        return -95;
    }
    const unsigned numSmr = id0 & 0xffu;
    const unsigned numCb = id1 & 0xffu;
    if (numSmr < 16u || numCb < 16u) return -95;

    unsigned slot0 = numSmr, slot1 = numSmr;
    for (unsigned i = 0; i < numSmr; ++i) {
        uint32_t smr = 0, s2cr = 0;
        if (c->smmu.rd32(0x800u + 4u * i, &smr) || c->smmu.rd32(0xc00u + 4u * i, &s2cr))
            return -5;
        if (smr & 0x80000000u) {
            const uint32_t sid = smr & 0x7fffu;
            if (sid == ELDEN_IRIS_SID_NON_PIXEL || sid == ELDEN_IRIS_SID_PIXEL) {
                printf("ELDEN-IRIS: SID 0x%x already mapped in slot %u\n", sid, i);
                return -16;
            }
        } else if (i >= 10u && smr == 0u && s2cr == 0x0300006eu) {
            if (slot0 == numSmr) slot0 = i;
            else if (slot1 == numSmr) slot1 = i;
        }
    }
    if (slot0 == numSmr || slot1 == numSmr) return -28;

    uint8_t usedAsid[256] = {};
    usedAsid[0] = 1u;
    usedAsid[1] = 1u;
    unsigned bank = numCb;
    const unsigned cbCeiling = (numCb > 12u) ? (numCb - 4u) : numCb;
    for (unsigned i = 0; i < numCb; ++i) {
        uint32_t cbar = 0, cba2r = 0, sctlr = 0, fsr = 0;
        const uint32_t cb = 0x80000u + 0x1000u * i;
        if (c->smmu.rd32(0x1000u + 4u * i, &cbar) || c->smmu.rd32(0x1800u + 4u * i, &cba2r) ||
            c->smmu.rd32(cb, &sctlr) || c->smmu.rd32(cb + 0x58u, &fsr))
            return -5;
        if (sctlr & 1u) {
            uint32_t h0 = 0, h1 = 0;
            (void)c->smmu.rd32(cb + 0x24u, &h0);
            (void)c->smmu.rd32(cb + 0x2cu, &h1);
            if ((h0 >> 16) < 256u) usedAsid[h0 >> 16] = 1u;
            if ((h1 >> 16) < 256u) usedAsid[h1 >> 16] = 1u;
        } else if (i >= 8u && i < cbCeiling && bank == numCb &&
                   cbar == 0u && cba2r == 0u && !(fsr & 0xc00001feu)) {
            bank = i;
        }
    }
    if (bank == numCb) return -28;

    unsigned asid = 0u;
    for (unsigned a = 2u; a < 256u; ++a) {
        if (!usedAsid[a]) { asid = a; break; }
    }
    if (!asid) return -28;

    const IOOptionBits contigOpts =
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    c->ucBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, contigOpts, ELDEN_IRIS_UC_REGION_SIZE, 0x0000ffffffe00000ULL);
    if (!c->ucBuf || c->ucBuf->prepare() != kIOReturnSuccess) {
        printf("ELDEN-IRIS: UC_REGION 4MiB alloc fail\n");
        return -12;
    }
    IOByteCount segLen = 0;
    c->ucPa = c->ucBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!c->ucPa || segLen < ELDEN_IRIS_UC_REGION_SIZE || (c->ucPa & 0x1fffffULL)) {
        printf("ELDEN-IRIS: UC_REGION non-contiguous pa=0x%llx seg=0x%llx\n",
               (unsigned long long)c->ucPa, (unsigned long long)segLen);
        return -12;
    }
    void *wbVa = c->ucBuf->getBytesNoCopy();
    if (wbVa) {
        memset(wbVa, 0, ELDEN_IRIS_UC_REGION_SIZE);
        dcacheCleanRange(wbVa, ELDEN_IRIS_UC_REGION_SIZE);
    }
    c->ucMap = c->ucBuf->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
    if (!c->ucMap) {
        printf("ELDEN-IRIS: UC_REGION WC map fail\n");
        return -12;
    }
    c->ucVa = reinterpret_cast<uint8_t *>(c->ucMap->getVirtualAddress());

    /* Allocate Phase 1 contiguous 4K LPAE root page tables (4 pages = 16 KiB, never OOMs).
     * For mode >= 2, allocate the dynamic L2/L3 tables as a non-contiguous 4K-page pool
     * (virtually contiguous in kernel VA via getBytesNoCopy) spanning:
     *   L1[1] 0x40000000..0x7fffffff: 1 GiB internal/bitstream/DPB (512 L3 pages)
     *   L1[2] 0x80000000..0xbfffffff: 32 x 32 MiB zero-copy output slots (512 L3 pages, fallback 16x32 MiB) */
    constexpr size_t kPhase1PtPages = 4u;
    c->ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, contigOpts, kPhase1PtPages * 4096u, 0x0000fffffffff000ULL);
    if (!c->ptBuf || c->ptBuf->prepare() != kIOReturnSuccess) {
        if (c->ptBuf) { c->ptBuf->release(); c->ptBuf = nullptr; }
        return -12;
    }
    segLen = 0;
    c->ptPa = c->ptBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    c->ptVa = static_cast<uint64_t *>(c->ptBuf->getBytesNoCopy());
    if (!c->ptPa || !c->ptVa || segLen < kPhase1PtPages * 4096u || (c->ptPa & 4095ULL)) return -12;
    memset(c->ptVa, 0, kPhase1PtPages * 4096u);
    c->ptTotalPages = (uint32_t)kPhase1PtPages;
    c->numOutSlots = 0u;

    static const unsigned kWidths[6] = { 32u, 36u, 40u, 42u, 44u, 48u };
    const unsigned oas = ((id2 >> 4) & 0xfu) < 6u ? kWidths[(id2 >> 4) & 0xfu] : 48u;
    const unsigned ias = (id2 & 0xfu) < 6u ? kWidths[id2 & 0xfu] : 48u;
    const unsigned outBits = (ias < oas) ? ias : oas;

    EldenWifiSmmu4KConfig ptCfg = { 32u, outBits, c->ptPa, ELDEN_IRIS_UC_REGION_SIZE / 4096u };
    EldenWifiSmmu4KRange range = {
        ELDEN_IRIS_UC_IOVA, c->ucPa, ELDEN_IRIS_UC_REGION_SIZE,
        EldenWifiSmmu4KRead | EldenWifiSmmu4KWrite, 0u, 3u,
    };
    EldenWifiSmmu4KResult buildRes = {};
    EldenWifiSmmu4KStatus st = EldenWifiSmmu4KBuild(&ptCfg, &range, 1u, c->ptVa, kPhase1PtPages, &buildRes);
    if (st != 0) {
        printf("ELDEN-IRIS: SMMU4K build fail st=%d\n", (int)st);
        return -100 - (int)st;
    }
    dcacheCleanRange(c->ptVa, kPhase1PtPages * 4096u);

    EldenWifiSmmu4KTableMemory tmem = {};
    tmem.count = 1u;
    tmem.pools[0] = (EldenWifiSmmu4KTableMapping){ c->ptVa, c->ptPa, kPhase1PtPages };
    EldenWifiSmmu4KTableIo tio = {};
    st = EldenWifiSmmu4KBindTableMemory(&tmem, &tio);
    if (st != 0) return -100 - (int)st;

    uint8_t visited[64] = {};
    EldenWifiSmmu4KAuditRegion areg = { &range, 1u, kPhase1PtPages, kPhase1PtPages * 512u, visited, sizeof(visited) };
    EldenWifiSmmu4KAuditConfig acfg = { tio, &areg, 0u };
    EldenWifiSmmu4KContextConfig ccfg = { &ptCfg, 0u, &buildRes, 0u, id0, id2, asid, 0u, 0u, 0u, 0u };
    EldenWifiSmmu4KAuditResult ares = {};
    st = EldenWifiSmmu4KAuditDeclaredContext(&ccfg, &acfg, &ares);
    if (st != 0) {
        printf("ELDEN-IRIS: SMMU4K audit fail st=%d\n", (int)st);
        return -100 - (int)st;
    }

    EldenWifiSmmu4KIo rio = { &c->smmu, (size_t)ELDEN_IRIS_APPS_SMMU_SIZE,
                              smmuRd32, smmuRd64, smmuWr32, smmuWr64, smmuBarrier };
    EldenWifiSmmu4KProgramResult pres = {};
    st = EldenWifiSmmu4KProgramDisabledContext(&rio, bank, &ccfg, 1000u, &pres);
    if (st != 0) {
        printf("ELDEN-IRIS: SMMU4K program CB%u fail st=%d\n", bank, (int)st);
        return -100 - (int)st;
    }
    c->smmuCbOff = pres.context_offset;

    /* Pre-wire L1[1] -> L2_1 (1 GiB int: 512 L3 pages) and L1[2] -> L2_2 (outSlots x 32 MiB out). */
    if (c->mode >= 2u) {
        constexpr uint32_t kIntL3Pages = static_cast<uint32_t>(ELDEN_IRIS_INT_IOVA_SIZE >> 21); /* 512 */
        constexpr uint32_t kOutL3PerSlot = static_cast<uint32_t>(ELDEN_IRIS_OUT_SLOT_SIZE >> 21); /* 16 */
        uint32_t outSlots = ELDEN_IRIS_OUT_SLOTS_MAX;
        uint32_t dynPages = 2u + kIntL3Pages + outSlots * kOutL3PerSlot;
        c->dynPtBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), dynPages * 4096u, 4096u);
        if (!c->dynPtBuf || c->dynPtBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (c->dynPtBuf) { c->dynPtBuf->release(); c->dynPtBuf = nullptr; }
            outSlots = ELDEN_IRIS_OUT_SLOTS_FALLBACK;
            dynPages = 2u + kIntL3Pages + outSlots * kOutL3PerSlot;
            c->dynPtBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), dynPages * 4096u, 4096u);
            if (!c->dynPtBuf || c->dynPtBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                if (c->dynPtBuf) { c->dynPtBuf->release(); c->dynPtBuf = nullptr; }
                return -12;
            }
        }
        c->dynPtVa = static_cast<uint64_t *>(c->dynPtBuf->getBytesNoCopy());
        if (!c->dynPtVa) return -12;
        memset(c->dynPtVa, 0, (size_t)dynPages * 4096u);
        c->dynPtPages = dynPages;
        c->numOutSlots = outSlots;
        c->dynL3Va = &c->dynPtVa[2u * 512u];

        const uint64_t paLimitMask = (outBits >= 48u) ? ~0ULL : ((1ULL << outBits) - 1ULL);
        auto dynPagePa = [&](uint32_t pgIdx, uint64_t *outPa) -> bool {
            IOByteCount sl = 0u;
            const addr64_t pa = c->dynPtBuf->getPhysicalSegment((uint64_t)pgIdx << 12, &sl, kIOMemoryMapperNone);
            if (!pa || sl < 4096u || (pa & 4095ULL) != 0ULL || (pa & ~paLimitMask) != 0ULL)
                return false;
            *outPa = static_cast<uint64_t>(pa);
            return true;
        };

        uint64_t l2IntPa = 0u, l2OutPa = 0u;
        if (!dynPagePa(0u, &l2IntPa) || !dynPagePa(1u, &l2OutPa))
            return -12;
        c->ptVa[1] = l2IntPa | 3ULL;
        c->ptVa[2] = l2OutPa | 3ULL;

        uint64_t *l2Int = &c->dynPtVa[0u];
        for (uint32_t i = 0u; i < kIntL3Pages; ++i) {
            uint64_t l3Pa = 0u;
            if (!dynPagePa(2u + i, &l3Pa)) return -12;
            l2Int[i] = l3Pa | 3ULL;
        }
        uint64_t *l2Out = &c->dynPtVa[512u];
        const uint32_t outL3Pages = outSlots * kOutL3PerSlot;
        for (uint32_t i = 0u; i < outL3Pages; ++i) {
            uint64_t l3Pa = 0u;
            if (!dynPagePa(2u + kIntL3Pages + i, &l3Pa)) return -12;
            l2Out[i] = l3Pa | 3ULL;
        }
        dcacheCleanRange(c->ptVa, 4096u);
        dcacheCleanRange(c->dynPtVa, (size_t)dynPages * 4096u);
        (void)EldenWifiSmmu4KSyncContextTlb(&rio, c->smmuCbOff, asid, 0u, 1000u, &pres);
    }

    if (c->smmu.wr32(0xc00u + 4u * slot0, bank) ||
        c->smmu.wr32(0x800u + 4u * slot0, 0x80000000u | ELDEN_IRIS_SID_NON_PIXEL) ||
        c->smmu.wr32(0xc00u + 4u * slot1, bank) ||
        c->smmu.wr32(0x800u + 4u * slot1, 0x80000000u | ELDEN_IRIS_SID_PIXEL))
        return -5;

    c->smmuBank = bank;
    c->smmuAsid = asid;
    c->smmuSlot0 = slot0;
    c->smmuSlot1 = slot1;
    printf("ELDEN-IRIS: SMMU OK CB%u ASID=%u slots=(%u:0x1940,%u:0x1947) uc_pa=0x%llx pt_pages=%u+%u int_mb=%llu out=%ux%lluMB\n",
           bank, asid, slot0, slot1, (unsigned long long)c->ucPa, c->ptTotalPages, c->dynPtPages,
           (unsigned long long)(ELDEN_IRIS_INT_IOVA_SIZE >> 20),
           c->numOutSlots, (unsigned long long)(ELDEN_IRIS_OUT_SLOT_SIZE >> 20));
    return 0;
}

struct BufReadCtx { const uint8_t *buf; size_t len; };
static int bufMdtRead(void *ctx, uint64_t off, void *to, size_t len)
{
    auto *r = static_cast<BufReadCtx *>(ctx);
    if (!r || off > r->len || len > r->len - off) return -1;
    memcpy(to, r->buf + off, len);
    return 0;
}

static int irisLoadFirmware(IrisCtx *c)
{
    constexpr size_t kMaxFwBytes = 4u * 1024u * 1024u;
    uint8_t *fwBuf = static_cast<uint8_t *>(IOMallocData(kMaxFwBytes));
    if (!fwBuf) return -12;

    char path[160] = {};
    size_t fwLen = 0u;
    int err = 2;
    if (elden_gpu_system_root_get) {
        const char *root = elden_gpu_system_root_get();
        if (root && root[0]) {
            snprintf(path, sizeof(path), "%s/vpu/vpu35_4v.mbn", root);
            err = elden_iris_vfs_read_file(path, fwBuf, kMaxFwBytes, &fwLen);
        }
    }
    if (err) {
        strlcpy(path, "/private/var/elden/vpu/vpu35_4v.mbn", sizeof(path));
        err = elden_iris_vfs_read_file(path, fwBuf, kMaxFwBytes, &fwLen);
    }
    if (err) {
        printf("ELDEN-IRIS: firmware open/read fail path=%s err=%d\n", path, err);
        IOFreeData(fwBuf, kMaxFwBytes);
        return -err;
    }

    if (fwLen < 64u || fwLen > kMaxFwBytes ||
        fwBuf[0] != 0x7fu || fwBuf[1] != 'E' || fwBuf[2] != 'L' || fwBuf[3] != 'F') {
        printf("ELDEN-IRIS: invalid vpu35_4v.mbn ELF header len=%zu\n", fwLen);
        IOFreeData(fwBuf, kMaxFwBytes);
        return -71;
    }

    uint8_t digest[32] = {};
    elden_iris_sha256(fwBuf, fwLen, digest);
    if (memcmp(digest, kStockVpu35Sha256, 32u) != 0) {
        printf("ELDEN-IRIS: non-reference vpu35_4v.mbn len=%zu sha256=%02x%02x%02x%02x%02x%02x%02x%02x (relying on TZ PAS authentication)\n",
               fwLen, digest[0], digest[1], digest[2], digest[3],
               digest[4], digest[5], digest[6], digest[7]);
    }

    QcomMdtImage *mdt = static_cast<QcomMdtImage *>(IOMallocData(sizeof(QcomMdtImage)));
    if (!mdt) { IOFreeData(fwBuf, kMaxFwBytes); return -12; }
    memset(mdt, 0, sizeof(*mdt));
    BufReadCtx rctx = { fwBuf, fwLen };
    int mrc = qcom_mdt_parse(mdt, fwLen, bufMdtRead, &rctx);
    if (mrc != QcomMdtOk) {
        printf("ELDEN-IRIS: qcom_mdt_parse fail rc=%d\n", mrc);
        IOFreeData(mdt, sizeof(QcomMdtImage));
        IOFreeData(fwBuf, kMaxFwBytes);
        return -71;
    }
    const uint64_t span = qcom_mdt_span(mdt);
    const uint64_t metaSz = qcom_mdt_metadata_size(mdt);
    if (!span || span > ELDEN_IRIS_FW_SIZE || !metaSz || metaSz > 65536u) {
        IOFreeData(mdt, sizeof(QcomMdtImage));
        IOFreeData(fwBuf, kMaxFwBytes);
        return -71;
    }

    int pasSup = 0;
    Sm8750SmcResult sr = {};
    Sm8750ScmStatus ss = Sm8750ScmPasIsSupported(&c->scm, ELDEN_IRIS_PAS_ID, &pasSup, &sr);
    if (ss != Sm8750ScmOk || !pasSup) {
        IOFreeData(mdt, sizeof(QcomMdtImage));
        IOFreeData(fwBuf, kMaxFwBytes);
        return -95;
    }

    const size_t metaAlloc = ((size_t)metaSz + 4095u) & ~4095u;
    const IOOptionBits metaOpts =
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    IOBufferMemoryDescriptor *metaBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, metaOpts, metaAlloc, 0x0000fffffffff000ULL);
    if (!metaBuf || metaBuf->prepare() != kIOReturnSuccess) {
        if (metaBuf) metaBuf->release();
        IOFreeData(mdt, sizeof(QcomMdtImage));
        IOFreeData(fwBuf, kMaxFwBytes);
        return -12;
    }
    IOByteCount segLen = 0;
    const uint64_t metaPa = metaBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    uint8_t *metaVa = static_cast<uint8_t *>(metaBuf->getBytesNoCopy());
    memset(metaVa, 0, metaAlloc);
    mrc = qcom_mdt_metadata(mdt, bufMdtRead, &rctx, metaVa, metaSz);
    dcacheCleanRange(metaVa, metaAlloc);
    if (mrc != QcomMdtOk || !metaPa || segLen < metaAlloc) {
        metaBuf->complete();
        metaBuf->release();
        IOFreeData(mdt, sizeof(QcomMdtImage));
        IOFreeData(fwBuf, kMaxFwBytes);
        return -71;
    }

    ss = Sm8750ScmPasInitImage(&c->scm, ELDEN_IRIS_PAS_ID, metaPa, &sr);
    metaBuf->complete();
    metaBuf->release();
    if (ss != Sm8750ScmOk) {
        IOFreeData(mdt, sizeof(QcomMdtImage));
        IOFreeData(fwBuf, kMaxFwBytes);
        return -5;
    }

    if (mdt->relocatable) {
        ss = Sm8750ScmPasMemSetup(&c->scm, ELDEN_IRIS_PAS_ID, ELDEN_IRIS_FW_PA, span, &sr);
        if (ss != Sm8750ScmOk) {
            IOFreeData(mdt, sizeof(QcomMdtImage));
            IOFreeData(fwBuf, kMaxFwBytes);
            return -5;
        }
    }

    MmioWin fwWin;
    if (!fwWin.map(ELDEN_IRIS_FW_PA, (uint32_t)ELDEN_IRIS_FW_SIZE, kIOMapWriteCombineCache)) {
        IOFreeData(mdt, sizeof(QcomMdtImage));
        IOFreeData(fwBuf, kMaxFwBytes);
        return -12;
    }
    int copyErr = 0;
    for (uint32_t i = 0; i < mdt->count; ++i) {
        if (!mdt->segment[i].load) continue;
        uint64_t off = 0u;
        if (qcom_mdt_place(mdt, i, ELDEN_IRIS_FW_PA, ELDEN_IRIS_FW_SIZE, &off) != QcomMdtOk) {
            copyErr = -71;
            break;
        }
        uint8_t *dst = reinterpret_cast<uint8_t *>(fwWin.va + off);
        if (mdt->segment[i].file_size)
            memcpy(dst, fwBuf + mdt->segment[i].file_offset, (size_t)mdt->segment[i].file_size);
        if (mdt->segment[i].memory_size > mdt->segment[i].file_size)
            memset(dst + mdt->segment[i].file_size, 0,
                   (size_t)(mdt->segment[i].memory_size - mdt->segment[i].file_size));
    }
    __asm__ volatile("dsb sy" ::: "memory");
    fwWin.unmap();
    IOFreeData(mdt, sizeof(QcomMdtImage));
    IOFreeData(fwBuf, kMaxFwBytes);
    if (copyErr) return copyErr;

    ss = Sm8750ScmPasAuthAndReset(&c->scm, ELDEN_IRIS_PAS_ID, &sr);
    if (ss != Sm8750ScmOk) return -5;

    const uint64_t mpArgs[4] = {
        ELDEN_IRIS_CP_START, ELDEN_IRIS_CP_SIZE,
        ELDEN_IRIS_CP_NONPIX_START, ELDEN_IRIS_CP_NONPIX_SIZE,
    };
    ss = Sm8750ScmCall(&c->scm, ELDEN_IRIS_SCM_MP_VIDEO_VAR,
                       SM8750_SCM_ARGS(4, Sm8750ScmVal, Sm8750ScmVal, Sm8750ScmVal, Sm8750ScmVal),
                       mpArgs, &sr);
    if (ss != Sm8750ScmOk || (uint32_t)sr.x1 != 0u) {
        const uint64_t sdArgs[4] = { ELDEN_IRIS_PAS_ID, 0, 0, 0 };
        (void)Sm8750ScmCall(&c->scm, ELDEN_IRIS_SCM_PAS_SHUTDOWN,
                            SM8750_SCM_ARGS(1, Sm8750ScmVal, 0, 0, 0), sdArgs, nullptr);
        return -5;
    }

    printf("ELDEN-IRIS: FW+TZ OK path=%s span=0x%llx meta=0x%llx PAS(9)+MP_VIDEO_VAR=0\n",
           path, (unsigned long long)span, (unsigned long long)metaSz);
    return 0;
}

static void drainDebugQueue(IrisCtx *c, bool quiet)
{
    char line[256];
    for (unsigned n = 0; n < 32u; ++n) {
        int got = elden_iris_hfi_queue_pop(&c->hfi, IRIS_HFI_Q_DBG, c->msgPktBuf, sizeof(c->msgPktBuf));
        if (got <= 0) break;
        uint32_t lvl = 0u;
        if (!quiet && elden_iris_hfi_format_dbg(c->msgPktBuf, (uint32_t)got, &lvl, line, sizeof(line)) > 0u) {
            if (c->dbgLogCount < 48u || (lvl & 0x18u)) {
                c->dbgLogCount++;
                printf("ELDEN-IRIS-FW[0x%x]: %s\n", lvl, line);
            }
        }
    }
}

/* ---------- Decode Session Struct & Worker ---------- */
static void irisSessionWorker(void *param, wait_result_t);

struct PendingBsNode {
    PendingBsNode *next = nullptr;
    uint64_t frameId = 0u;
    uint32_t annexLen = 0u;
    uint32_t allocBytes = 0u;
    uint8_t  data[1];
};

constexpr uint32_t kEncBsPoolCount = IRIS_HFI_ENC_BITSTREAM_COUNT;

struct IrisEncBsSlot {
    IrisDmaBuf dma = {};
    bool queued = false;
    bool done = false;
    uint32_t dataOffset = 0u;
    uint32_t dataSize = 0u;
    uint64_t timestamp = 0u;
    uint32_t flags = 0u;
    uint32_t pictureType = 0u;
};

static constexpr size_t kIrisRawPageCapacity = ELDEN_IRIS_OUT_SLOT_SIZE >> 12;

struct IrisEncState {
    EldenIrisEncConfig cfg = {};
    EldenIrisEncBufSizes sz = {};
    IrisDmaBuf bufArp = {};
    IrisDmaBuf bufDpb = {};
    IrisDmaBuf rawStaging = {};
    uint64_t *rawPtes = nullptr;
    IrisEncBsSlot bsPool[kEncBsPoolCount];
    uint64_t inRawIova = 0u;
    bool inRawBusy = false;
    bool hasValidConfig = false;
    uint8_t cachedConfig[512];
    uint32_t cachedConfigLen = 0u;
    uint32_t curStride = 0u;
    uint32_t curScanY = 0u;
    bool rawPortStarted = false;
    bool bsPortStarted = false;
    IOLock *opLock = nullptr;
};

static uint32_t readConfigU32(const char *key, uint32_t defVal)
{
    uint32_t val = defVal;
    if (PE_parse_boot_argn(key, &val, sizeof(val)))
        return val;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen) {
        OSObject *prop = chosen->copyProperty(key);
        if (prop) {
            if (OSData *d = OSDynamicCast(OSData, prop)) {
                if (d->getLength() >= sizeof(uint32_t)) {
                    const uint8_t *b = static_cast<const uint8_t *>(d->getBytesNoCopy());
                    if (b) memcpy(&val, b, sizeof(uint32_t));
                }
            } else if (OSNumber *n = OSDynamicCast(OSNumber, prop)) {
                val = n->unsigned32BitValue();
            }
            prop->release();
        }
        chosen->release();
    }
    return val;
}

} // namespace

struct EldenIrisDecSession {
    IrisCtx *ctx = nullptr;
    uint32_t sessionId = 0u;
    uint32_t hfiCodec = 0u;
    bool isEncode = false;
    IrisEncState *enc = nullptr;
    uint32_t initW = 0u;
    uint32_t initH = 0u;
    uint32_t dispW = 0u;
    uint32_t dispH = 0u;
    uint32_t codedW = 0u;
    uint32_t codedH = 0u;
    uint32_t nv12Stride = 0u;
    uint32_t outPixelStride = 0u;
    uint32_t nv12ScanY = 0u;
    uint32_t nv12Size = 0u;
    uint32_t fwMinCount = 4u;
    bool zeroCopyMode = false;
    bool is10Bit = false;

    uint8_t *extradata = nullptr;
    uint32_t extradataLen = 0u;
    uint32_t extradataCap = 0u;
    uint8_t nalLenSize = 4u;
    bool needExtradata = true;

    EldenIrisDecodeCallbacks cbs = {};
    void *cbCtx = nullptr;

    IOLock *lock = nullptr;
    volatile uint32_t waitEv = 0u;
    volatile uint32_t workerEv = 0u;

    EldenIrisSubcrParams subcr = {};

    /* State flags mutated under `lock` */
    bool openDone = false;
    bool openOk = false;
    bool startInDone = false;
    bool startOutDone = false;
    bool stopInDone = false;
    bool stopOutDone = false;
    bool closeDone = false;
    bool drainAck = false;
    bool drainLast = false;
    bool drainReqPending = false;
    static constexpr uint32_t kMaxDrainReplies = 8u;
    uint64_t drainReplyIds[kMaxDrainReplies] = {};
    uint32_t drainReplyCount = 0u;
    uint64_t drainGraceDeadline = 0u;
    uint64_t drainDeadline = 0u;
    bool pscPending = false;
    bool opscPending = false;
    bool pscLast = false;
    bool inputStarted = false;
    bool outputStarted = false;
    bool rawStartSent = false;
    bool draining = false;
    bool closing = false;
    bool failed = false;
    bool workerExited = false;
    uint32_t lastErr = 0u;

    uint64_t framesSubmitted = 0u;
    uint64_t framesEmitted = 0u;
    uint64_t nextDoneSeq = 0u;
    uint32_t msgLogCount = 0u;
    uint64_t lastEmittedFrameId = 0u;
    bool lastEmittedValid = false;
    uint32_t lastDecodeFlags = 0u;

    /* Buffers */
    IrisInSlot inSlots[kNumInSlots];
    PendingBsNode *pendingBsHead = nullptr;
    PendingBsNode *pendingBsTail = nullptr;
    uint32_t pendingBsCount = 0u;
    IrisDmaBuf bufPersist;
    IrisDmaBuf bufBin;
    IrisDmaBuf bufComv;
    IrisDmaBuf bufNonComv;
    IrisDmaBuf bufLine;
    IrisDmaBuf bufPartial;
    static constexpr uint32_t kMaxPendingFree = 16u;
    IrisDmaBuf pendingFree[kMaxPendingFree];
    IrisDmaBuf dpbBufs[kMaxDpbSlots];
    uint32_t numDpbBufs = 0u;
    IrisOutSlot outSlots[kMaxOutSlots];
    uint32_t numOutSlots = 0u;
};

namespace {

static void irisDumpHwState(IrisCtx *c, const char *tag)
{
    if (!c || !__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE)) return;
    uint32_t gfsr = 0, gfsynr0 = 0, gfsynr1 = 0;
    uint64_t gfar = 0;
    uint32_t cbFsr = 0, cbFsynr0 = 0;
    uint64_t cbFar = 0;
    uint32_t ctrlSt = 0, pwrSt = 0, idle0 = 0, intrSt = 0, mvs0 = 0, mvs0Cfg = 0, mvs0Clk = 0, mvs0Free = 0;
    (void)c->smmu.rd32(0x48u, &gfsr);
    (void)c->smmu.rd64(0x40u, &gfar);
    (void)c->smmu.rd32(0x50u, &gfsynr0);
    (void)c->smmu.rd32(0x54u, &gfsynr1);
    const uint32_t cb = (uint32_t)c->smmuCbOff;
    (void)c->smmu.rd32(cb + 0x58u, &cbFsr);
    (void)c->smmu.rd64(cb + 0x60u, &cbFar);
    (void)c->smmu.rd32(cb + 0x68u, &cbFsynr0);
    (void)c->iris.rd32(IRIS_CTRL_STATUS, &ctrlSt);
    (void)c->iris.rd32(IRIS_WRAPPER_CORE_PWR_STAT, &pwrSt);
    (void)c->iris.rd32(IRIS_VCODEC_SS_IDLE_0, &idle0);
    (void)c->iris.rd32(IRIS_WRAPPER_INTR_STATUS, &intrSt);
    (void)c->videocc.rd32(IRIS_VCC_MVS0_GDSCR, &mvs0);
    (void)c->videocc.rd32(IRIS_VCC_MVS0_CFG_GDSCR, &mvs0Cfg);
    (void)c->videocc.rd32(IRIS_VCC_MVS0_CLK, &mvs0Clk);
    (void)c->videocc.rd32(IRIS_VCC_MVS0_FREERUN_CLK, &mvs0Free);
    char sfr[128];
    elden_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
    printf("ELDEN-IRIS: HWSTATE[%s] gfsr=0x%x(s1=0x%x) cb_fsr=0x%x(far=0x%llx synr=0x%x) ctrl=0x%x pwr=0x%x idle0=0x%x intr=0x%x mvs0=0x%x/0x%x clk=0x%x/0x%x cmd=(%u/%u) msg=(%u/%u) dbg=(%u/%u) sfr='%s'\n",
           tag, gfsr, gfsynr1, cbFsr, (unsigned long long)cbFar, cbFsynr0,
           ctrlSt, pwrSt, idle0, intrSt, mvs0, mvs0Cfg, mvs0Clk, mvs0Free,
           c->hfi.q[0].qhdr->read_idx, c->hfi.q[0].qhdr->write_idx,
           c->hfi.q[1].qhdr->read_idx, c->hfi.q[1].qhdr->write_idx,
           c->hfi.q[2].qhdr->read_idx, c->hfi.q[2].qhdr->write_idx, sfr);
}

static bool waitFlag(EldenIrisDecSession *s, const bool *flag, uint32_t timeoutMs)
{
    const uint64_t deadline = nowUs() + (uint64_t)timeoutMs * 1000ULL;
    IOLockLock(s->lock);
    while (!*flag && !s->failed && !s->closing && nowUs() < deadline) {
        assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
        IOLockUnlock(s->lock);
        thread_block(THREAD_CONTINUE_NULL);
        IOLockLock(s->lock);
    }
    const bool ok = *flag && !s->failed;
    IOLockUnlock(s->lock);
    return ok;
}

static void dispatchSessionMsg(IrisCtx *c, const void *msgBuf, uint32_t msgBytes)
{
    if (msgBytes < sizeof(IrisHfiHeader)) return;
    IrisHfiHeader hdr;
    memcpy(&hdr, msgBuf, sizeof(hdr));
    if (hdr.session_id == 0u) {
        EldenIrisInitResp sysResp = {};
        elden_iris_hfi_parse_msg(msgBuf, msgBytes, &sysResp);
        if (sysResp.sys_error) {
            char sfr[160];
            elden_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
            printf("ELDEN-IRIS: runtime SYS_ERROR type=0x%08x flags=0x%x sfr='%s'\n",
                   sysResp.err_type, sysResp.err_flags, sfr);
        }
        return;
    }

    IOLockLock(c->sessTblLock);
    EldenIrisDecSession *s = nullptr;
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (c->sessions[i] && c->sessions[i]->sessionId == hdr.session_id) {
            s = c->sessions[i];
            break;
        }
    }
    if (!s) {
        IOLockUnlock(c->sessTblLock);
        return;
    }
    IOLockLock(s->lock);
    IOLockUnlock(c->sessTblLock);

    EldenIrisSessEvents ev;
    elden_iris_hfi_parse_sess_msg(msgBuf, msgBytes, &s->subcr, &ev);

    bool needNoOutDbg = false;
    if (ev.sess_error || ev.got_no_output || ev.got_data_corrupt) {
        s->msgLogCount++;
        if ((ev.sess_error || ev.got_no_output) && s->msgLogCount <= 4u)
            needNoOutDbg = true;
        if (s->msgLogCount <= 16u) {
            printf("ELDEN-IRIS: MSGQ#%u sid=%u err=%u(0x%x) noout=%u corr=%u bufs=%u(t0=%u,sz0=%u,f0=0x%x)\n",
                   s->msgLogCount, s->sessionId, ev.sess_error, ev.err_type,
                   ev.got_no_output, ev.got_data_corrupt, ev.num_bufs,
                   ev.num_bufs ? ev.bufs[0].type : 0u,
                   ev.num_bufs ? ev.bufs[0].data_size : 0u,
                   ev.num_bufs ? ev.bufs[0].flags : 0u);
        }
    }

    if (ev.sess_error) {
        s->failed = true;
        s->lastErr = ev.err_type;
        uint32_t cbFsr = 0u;
        (void)c->smmu.rd32((uint32_t)c->smmuCbOff + 0x58u, &cbFsr);
        char sfr[128];
        elden_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
        printf("ELDEN-IRIS: sid=%u SESS_ERROR type=0x%08x flags=0x%x cb_fsr=0x%08x sfr='%s'\n",
               s->sessionId, ev.err_type, ev.err_flags, cbFsr, sfr);
    }
    if (ev.got_open) { s->openDone = true; s->openOk = ev.open_ok != 0u; }
    if (ev.got_start_in) { s->startInDone = true; if (!ev.start_ok) s->failed = true; }
    if (ev.got_start_out) { s->startOutDone = true; if (!ev.start_ok) s->failed = true; }
    if (ev.got_stop_in) s->stopInDone = true;
    if (ev.got_stop_out) s->stopOutDone = true;
    if (ev.got_close) s->closeDone = true;
    if (ev.got_drain) s->drainAck = true;
    if (ev.got_drain_last) s->drainLast = true;
    if (ev.got_psc_last) s->pscLast = true;
    if (ev.got_psc) {
        if (s->outputStarted) {
            printf("ELDEN-IRIS: sid=%u post-start PSC res=0x%x fwMin=%u poc=%u\n",
                   s->sessionId, s->subcr.bitstream_resolution, s->subcr.fw_min_count, s->subcr.pic_order_cnt);
        }
        s->pscPending = true;
    }
    if (ev.got_opsc) {
        printf("ELDEN-IRIS: sid=%u OPSC(PORT_RAW) res=0x%x fwMin=%u poc=%u\n",
               s->sessionId, s->subcr.bitstream_resolution, s->subcr.fw_min_count, s->subcr.pic_order_cnt);
        s->opscPending = true;
    }

    if (s->isEncode && s->enc) {
        IrisEncState *es = s->enc;
        for (uint32_t i = 0; i < ev.num_bufs; ++i) {
            const IrisHfiBuffer &b = ev.bufs[i];
            if (b.type == IRIS_HFI_BUF_RAW) {
                if (es->inRawBusy && es->inRawIova == b.base_address)
                    es->inRawBusy = false;
            } else if (b.type == IRIS_HFI_BUF_BITSTREAM) {
                if (b.flags & IRIS_HFI_BUF_FW_LAST) s->drainLast = true;
                for (uint32_t k = 0; k < kEncBsPoolCount; ++k) {
                    if (es->bsPool[k].dma.desc && es->bsPool[k].queued &&
                        es->bsPool[k].dma.iova == b.base_address) {
                        es->bsPool[k].queued = false;
                        es->bsPool[k].done = true;
                        es->bsPool[k].dataOffset = b.data_offset;
                        es->bsPool[k].dataSize = b.data_size;
                        es->bsPool[k].timestamp = b.timestamp;
                        es->bsPool[k].flags = b.flags;
                        es->bsPool[k].pictureType = ev.picture_type;
                        break;
                    }
                }
            } else {
                IrisDmaBuf *cand = nullptr;
                if (b.type == IRIS_HFI_BUF_ARP && es->bufArp.iova == b.base_address) cand = &es->bufArp;
                else if (b.type == IRIS_HFI_BUF_BIN && s->bufBin.iova == b.base_address) cand = &s->bufBin;
                else if (b.type == IRIS_HFI_BUF_COMV && s->bufComv.iova == b.base_address) cand = &s->bufComv;
                else if (b.type == IRIS_HFI_BUF_NON_COMV && s->bufNonComv.iova == b.base_address) cand = &s->bufNonComv;
                else if (b.type == IRIS_HFI_BUF_LINE && s->bufLine.iova == b.base_address) cand = &s->bufLine;
                else if (b.type == IRIS_HFI_BUF_DPB && es->bufDpb.iova == b.base_address) cand = &es->bufDpb;
                if (cand) {
                    cand->queued = false;
                    cand->releaseDone = true;
                }
            }
        }
    } else {
        for (uint32_t i = 0; i < ev.num_bufs; ++i) {
            const IrisHfiBuffer &b = ev.bufs[i];
            if (b.type == IRIS_HFI_BUF_BITSTREAM) {
                for (uint32_t k = 0; k < kNumInSlots; ++k) {
                    if (s->inSlots[k].dma.iova == b.base_address) {
                        s->inSlots[k].inUse = false;
                        break;
                    }
                }
            } else if (b.type == IRIS_HFI_BUF_RAW) {
                if (b.flags & IRIS_HFI_BUF_FW_LAST) s->drainLast = true;
                if (b.flags & IRIS_HFI_BUF_FW_PSC_LAST) s->pscLast = true;
                for (uint32_t k = 0; k < s->numOutSlots; ++k) {
                    if (s->outSlots[k].active && s->outSlots[k].queued &&
                        s->outSlots[k].iova == b.base_address) {
                        s->outSlots[k].queued = false;
                        s->outSlots[k].doneDataSize = b.data_size;
                        s->outSlots[k].doneTimestamp = b.timestamp;
                        s->outSlots[k].doneFlags = b.flags;
                        s->outSlots[k].doneSeq = ++s->nextDoneSeq;
                        s->outSlots[k].readyToEmit = true;
                        break;
                    }
                }
            } else {
                IrisDmaBuf *cand = nullptr;
                if (b.type == IRIS_HFI_BUF_BIN && s->bufBin.iova == b.base_address) cand = &s->bufBin;
                else if (b.type == IRIS_HFI_BUF_COMV && s->bufComv.iova == b.base_address) cand = &s->bufComv;
                else if (b.type == IRIS_HFI_BUF_NON_COMV && s->bufNonComv.iova == b.base_address) cand = &s->bufNonComv;
                else if (b.type == IRIS_HFI_BUF_LINE && s->bufLine.iova == b.base_address) cand = &s->bufLine;
                else if (b.type == IRIS_HFI_BUF_PARTIAL && s->bufPartial.iova == b.base_address) cand = &s->bufPartial;
                else if (b.type == IRIS_HFI_BUF_PERSIST && s->bufPersist.iova == b.base_address) cand = &s->bufPersist;
                else if (b.type == IRIS_HFI_BUF_DPB) {
                    for (uint32_t k = 0; k < s->numDpbBufs; ++k) {
                        if (s->dpbBufs[k].iova == b.base_address) { cand = &s->dpbBufs[k]; break; }
                    }
                }
                if (!cand) {
                    for (uint32_t k = 0; k < EldenIrisDecSession::kMaxPendingFree; ++k) {
                        if (s->pendingFree[k].desc && s->pendingFree[k].iova == b.base_address) {
                            cand = &s->pendingFree[k];
                            break;
                        }
                    }
                }
                if (cand) {
                    cand->queued = false;
                    cand->releaseDone = true;
                }
            }
        }
    }

    thread_wakeup((event_t)&s->waitEv);
    thread_wakeup((event_t)&s->workerEv);
    IOLockUnlock(s->lock);
    if (needNoOutDbg)
        drainDebugQueue(c, false);
}

static int queueInternalBuf(EldenIrisDecSession *s, uint32_t hfiType, uint32_t port,
                            uint32_t index, IrisDmaBuf *b)
{
    if (!b->desc || b->queued) return 0;
    IrisHfiBuffer hb;
    memset(&hb, 0, sizeof(hb));
    hb.type = hfiType;
    hb.index = index;
    hb.base_address = b->iova;
    hb.buffer_size = b->reqBytes;
    hb.flags = IRIS_HFI_BUF_HOST_CB_NON_SECURE;
    int rc = irisSendBuffer(s->ctx, s->sessionId, port, IRIS_HFI_HOST_INTR_REQ, &hb);
    if (rc == 0) {
        b->queued = true;
        b->releaseDone = false;
    }
    return rc;
}

static void releaseInternalBufIfNeeded(EldenIrisDecSession *s, uint32_t hfiType, uint32_t port,
                                       uint32_t index, IrisDmaBuf *b)
{
    if (!b->desc) return;
    if (b->queued && !s->failed) {
        IrisHfiBuffer hb;
        memset(&hb, 0, sizeof(hb));
        hb.type = hfiType;
        hb.index = index;
        hb.base_address = b->iova;
        hb.buffer_size = b->reqBytes;
        hb.flags = IRIS_HFI_BUF_HOST_CB_NON_SECURE | IRIS_HFI_BUF_HOST_RELEASE;
        /* Match Linux iris_release_internal_buffers: send RELEASE non-blocking and defer DMA free
         * until firmware returns RELEASE_DONE (after RESUME on PSC) or session teardown! */
        (void)irisSendBuffer(s->ctx, s->sessionId, port,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ, &hb);
        IOLockLock(s->lock);
        bool stashed = false;
        for (uint32_t k = 0; k < EldenIrisDecSession::kMaxPendingFree; ++k) {
            if (!s->pendingFree[k].desc) {
                s->pendingFree[k] = *b;
                s->pendingFree[k].releaseDone = false;
                stashed = true;
                break;
            }
        }
        IOLockUnlock(s->lock);
        if (stashed) {
            memset(b, 0, sizeof(*b));
            return;
        }
    }
    irisFreeIntBuf(s->ctx, b);
}

static int ensureInputInternalBufs(EldenIrisDecSession *s, uint32_t w, uint32_t h, uint32_t fwMin,
                                   bool forceRequeue = false, bool stageAfter = false)
{
    /* Match Linux iris_vpu3x_4x_dec_comv_size & iris_hfi_gen2_set_comv_buffer_count:
     * COMV_BUFFER_COUNT MUST match fwMin (not an inflated constant mismatched with DPB count). */
    const uint32_t comvCount = fwMin;
    EldenIrisVpuBufSizes sz;
    elden_iris_vpu35_buf_sizes_ex(s->hfiCodec, w, h, comvCount, s->is10Bit ? 1 : 0, 0, &sz);

    const uint32_t mbCount = ((w + 15u) / 16u) * ((h + 15u) / 16u);
    const uint32_t stage = (w < 1280u && h < 720u && mbCount < 3680u) ? 1u : 2u;
    int rc = 0;

    if (!stageAfter) {
        /* Initial streamon_input: send STAGE/PIPE before queuing PERSIST/internal buffers. */
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_STAGE,
                             IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_U32, stage);
        if (!rc)
            rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_PIPE,
                                 IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_U32, 4u);
        if (rc) return rc;
    }

    if (!s->bufPersist.desc) {
        rc = irisAllocIntBuf(s->ctx, sz.persist, &s->bufPersist, false);
        if (rc) return rc;
        rc = queueInternalBuf(s, IRIS_HFI_BUF_PERSIST, IRIS_HFI_PORT_NONE, 0u, &s->bufPersist);
        if (rc) return rc;
    }

    struct IntBufSpec {
        IrisDmaBuf *buf;
        uint32_t hfiType;
        uint32_t wantBytes;
        bool isComv;
        bool needUpdate;
    } specs[5] = {
        { &s->bufBin,     IRIS_HFI_BUF_BIN,      sz.bin,      false, false },
        { &s->bufComv,    IRIS_HFI_BUF_COMV,     sz.comv,     true,  false },
        { &s->bufNonComv, IRIS_HFI_BUF_NON_COMV, sz.non_comv, false, false },
        { &s->bufLine,    IRIS_HFI_BUF_LINE,     sz.line,     false, false },
        { &s->bufPartial, IRIS_HFI_BUF_PARTIAL,  sz.partial,  false, false },
    };

    /* Phase 1: release stale (or on PSC/ABR reconfig, ALL — matching Linux iris_vdec_streamon_output /
     * QcomIris IrisSession.c:858-862) input internal buffers; deferred free reaps on RELEASE_DONE.
     * Buffers with wantBytes == 0 (e.g. VP9 COMV/NON_COMV, AV1 NON_COMV, non-AV1 PARTIAL) are skipped. */
    for (unsigned i = 0; i < 5u; ++i) {
        IrisDmaBuf *b = specs[i].buf;
        if (specs[i].wantBytes == 0u) {
            if (b->desc)
                releaseInternalBufIfNeeded(s, specs[i].hfiType, IRIS_HFI_PORT_BITSTREAM, 0u, b);
            specs[i].needUpdate = false;
            continue;
        }
        specs[i].needUpdate = forceRequeue || !b->desc || b->reqBytes != specs[i].wantBytes || !b->queued;
        if (specs[i].needUpdate && b->desc)
            releaseInternalBufIfNeeded(s, specs[i].hfiType, IRIS_HFI_PORT_BITSTREAM, 0u, b);
    }

    /* Phase 2: allocate and queue updated internal buffers (COMV_BUFFER_COUNT before COMV). */
    for (unsigned i = 0; !rc && i < 5u; ++i) {
        if (!specs[i].needUpdate || specs[i].wantBytes == 0u) continue;
        rc = irisAllocIntBuf(s->ctx, specs[i].wantBytes, specs[i].buf, false);
        if (rc) break;
        if (specs[i].isComv) {
            rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_COMV_BUFFER_COUNT,
                                 IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, comvCount);
            if (rc) break;
        }
        rc = queueInternalBuf(s, specs[i].hfiType, IRIS_HFI_PORT_BITSTREAM, 0u, specs[i].buf);
    }

    if (!rc && stageAfter) {
        /* First PSC / DRC (QcomIris IrisSession.c:861-862): STAGE & PIPE AFTER re-queuing internal bufs. */
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_STAGE,
                             IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_U32, stage);
        if (!rc)
            rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_PIPE,
                                 IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_U32, 4u);
    }
    return rc;
}

static bool surfaceMatchesZeroCopy(const EldenIrisOutputSurface &sf, uint32_t w, uint32_t h,
                                   bool is10Bit,
                                   uint32_t *outStride, uint32_t *outPixelStride,
                                   uint32_t *outScanY, uint32_t *outSize)
{
    if (!sf.surface || !sf.mem_desc) return false;
    return elden_iris_surface_matches_zc(
        sf.planes, sf.p0_offset, sf.p0_stride, sf.p1_offset, sf.p1_stride, sf.total_bytes,
        w, h, is10Bit ? 1 : 0, outStride, outPixelStride, outScanY, outSize) != 0;
}

static uint64_t irisActiveFlushSpan(const EldenIrisOutputSurface &sf, uint32_t activeSize)
{
    const uint64_t span = sf.p0_offset + (uint64_t)activeSize;
    return (activeSize > 0u && span <= sf.total_bytes) ? span : sf.total_bytes;
}

static int prepareAndQueueOutSlot(EldenIrisDecSession *s, uint32_t idx, const EldenIrisOutputSurface &sf)
{
    IrisOutSlot &os = s->outSlots[idx];
    os.surf = sf;
    os.active = true;
    os.queued = false;
    os.readyToEmit = false;
    os.zeroCopy = s->zeroCopyMode;

    if (os.zeroCopy) {
        auto *mem = static_cast<IOMemoryDescriptor *>(sf.mem_desc);
        (void)native_legacy_surface_lock(static_cast<OSObject *>(sf.surface), 0u);
        if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 0u);
            os.active = false;
            return -12;
        }
        if (s->ctx->zcFlushMode < 3u)
            flushMemDescDcache(mem, irisActiveFlushSpan(sf, s->nv12Size));
        int rc = irisMapOutSlot(s->ctx, mem, sf.total_bytes, &os.cbSlot, &os.iova, &os.cbPages);
        if (rc) {
            mem->complete(kIODirectionInOut);
            (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 0u);
            os.active = false;
            return rc;
        }
        os.iova += sf.p0_offset;
        os.bufSize = s->nv12Size;
    } else {
        if (!os.staging.desc || os.staging.reqBytes < s->nv12Size) {
            if (os.staging.desc) irisFreeIntBuf(s->ctx, &os.staging);
            int rc = irisAllocIntBuf(s->ctx, s->nv12Size, &os.staging);
            if (rc) { os.active = false; return rc; }
        }
        os.iova = os.staging.iova;
        os.bufSize = s->nv12Size;
    }

    IrisHfiBuffer hb;
    memset(&hb, 0, sizeof(hb));
    hb.type = IRIS_HFI_BUF_RAW;
    hb.index = idx;
    hb.base_address = os.iova;
    hb.buffer_size = os.bufSize;
    hb.flags = IRIS_HFI_BUF_HOST_CB_NON_SECURE;
    IOLockLock(s->lock);
    os.queued = true;
    IOLockUnlock(s->lock);
    int rc = irisSendBuffer(s->ctx, s->sessionId, IRIS_HFI_PORT_RAW, IRIS_HFI_HOST_INTR_REQ, &hb);
    if (rc) {
        IOLockLock(s->lock);
        os.queued = false;
        IOLockUnlock(s->lock);
        if (os.zeroCopy) {
            irisUnmapOutSlot(s->ctx, os.cbSlot, os.cbPages);
            static_cast<IOMemoryDescriptor *>(sf.mem_desc)->complete(kIODirectionInOut);
            (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 0u);
        }
        os.active = false;
    }
    return rc;
}

static void copyNv12StagingToSurface(const IrisOutSlot &os, uint32_t dispW, uint32_t dispH,
                                     uint32_t srcStride, uint32_t srcScanY, bool is10Bit)
{
    if (!os.staging.va || !os.surf.mem_desc || !os.surf.surface) return;
    dcacheInvalRange(os.staging.va, os.staging.allocBytes);
    auto *mem = static_cast<IOMemoryDescriptor *>(os.surf.mem_desc);
    (void)native_legacy_surface_lock(static_cast<OSObject *>(os.surf.surface), 0u);
    if (mem->prepare(kIODirectionInOut) == kIOReturnSuccess) {
        IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
        if (map) {
            auto *dst = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
            const uint32_t rowBytes = dispW * (is10Bit ? 2u : 1u);
            const uint32_t copyW = (rowBytes <= srcStride && rowBytes <= os.surf.p0_stride) ? rowBytes : (uint32_t)os.surf.p0_stride;
            for (uint32_t y = 0; y < dispH; ++y) {
                const uint64_t dOff = os.surf.p0_offset + (uint64_t)y * os.surf.p0_stride;
                if (dOff + copyW <= os.surf.total_bytes)
                    memcpy(dst + dOff, os.staging.va + (size_t)y * srcStride, copyW);
            }
            const uint32_t uvH = (dispH + 1u) >> 1;
            const uint8_t *srcUv = os.staging.va + (size_t)srcStride * srcScanY;
            for (uint32_t y = 0; y < uvH; ++y) {
                const uint64_t dOff = os.surf.p1_offset + (uint64_t)y * os.surf.p1_stride;
                if (dOff + copyW <= os.surf.total_bytes)
                    memcpy(dst + dOff, srcUv + (size_t)y * srcStride, copyW);
            }
            map->release();
        }
        flushMemDescDcache(mem, os.surf.total_bytes);
        mem->complete(kIODirectionInOut);
    }
    (void)native_legacy_surface_unlock(static_cast<OSObject *>(os.surf.surface), 0u);
}

static void releaseAllOutputSlotsAndDpbs(EldenIrisDecSession *s)
{
    IrisCtx *c = s->ctx;
    uint8_t uuids[kMaxOutSlots * 16u];
    void *surfs[kMaxOutSlots];
    uint32_t dcnt = 0u;
    for (uint32_t i = 0u; i < kMaxOutSlots; ++i) {
        IOLockLock(s->lock);
        IrisOutSlot &os = s->outSlots[i];
        const bool wasActive = os.active;
        const bool zc = os.zeroCopy;
        const uint32_t cbSlot = os.cbSlot;
        const uint32_t cbPages = os.cbPages;
        const EldenIrisOutputSurface sf = os.surf;
        os.active = false;
        os.queued = false;
        os.readyToEmit = false;
        os.surf = {};
        IOLockUnlock(s->lock);
        if (wasActive) {
            if (zc && c) {
                irisUnmapOutSlot(c, cbSlot, cbPages);
                if (sf.mem_desc)
                    static_cast<IOMemoryDescriptor *>(sf.mem_desc)->complete(kIODirectionInOut);
                if (sf.surface)
                    (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 0u);
            }
            if (sf.surface && dcnt < kMaxOutSlots) {
                memcpy(uuids + dcnt * 16u, sf.uuid, 16u);
                surfs[dcnt++] = sf.surface;
            }
        }
        if (os.staging.desc && c)
            irisFreeIntBuf(c, &os.staging);
    }
    if (dcnt > 0u && s->cbs.discard_outputs)
        s->cbs.discard_outputs(s->cbCtx, uuids, dcnt, surfs);

    if (c) {
        for (uint32_t i = 0u; i < s->numDpbBufs; ++i)
            irisFreeIntBuf(c, &s->dpbBufs[i]);
    }
    s->numDpbBufs = 0u;
    s->numOutSlots = 0u;
}

static int configureAndStartOutputPort(EldenIrisDecSession *s, const EldenIrisSubcrParams &sp,
                                       const EldenIrisPscPlan &plan, bool isAbrReconfig)
{
    const bool is10Bit = (plan.is_10bit != 0u);
    s->is10Bit = is10Bit;
    s->codedW = plan.coded_w;
    s->codedH = plan.coded_h;
    s->dispW  = plan.disp_w;
    s->dispH  = plan.disp_h;
    s->fwMinCount = plan.fw_min;

    EldenIrisVpuBufSizes sz;
    elden_iris_vpu35_buf_sizes_ex(s->hfiCodec, s->codedW, s->codedH, plan.fw_min, is10Bit ? 1 : 0, 0, &sz);

    /* Acquire guest IOSurfaces via 'Dbuf' to inspect exact plane layout before PORT_RAW config. */
    uint32_t wantOut = plan.fw_min + 2u;
    if (wantOut < 6u) wantOut = 6u;
    if (wantOut > kMaxOutSlots) wantOut = kMaxOutSlots;
    EldenIrisOutputSurface initialSurfs[kMaxOutSlots];
    uint32_t gotOut = 0u;
    for (uint32_t i = 0; i < wantOut; ++i) {
        memset(&initialSurfs[i], 0, sizeof(initialSurfs[i]));
        if (s->cbs.alloc_output(s->cbCtx, 0u, &initialSurfs[i]) != 0)
            break;
        gotOut++;
    }
    if (gotOut < 2u) {
        printf("ELDEN-IRIS: sid=%u %s alloc_output failed got=%u\n",
               s->sessionId, isAbrReconfig ? "ABR-PSC" : "PSC", gotOut);
        for (uint32_t i = 0; i < gotOut; ++i)
            s->cbs.discard_outputs(s->cbCtx, initialSurfs[i].uuid, 1u, &initialSurfs[i].surface);
        return -12;
    }

    uint32_t zStr = 0u, zPixStr = 0u, zScan = 0u, zSize = 0u;
    if (surfaceMatchesZeroCopy(initialSurfs[0], s->codedW, s->codedH, is10Bit, &zStr, &zPixStr, &zScan, &zSize)) {
        s->zeroCopyMode = true;
        s->nv12Stride = zStr;
        s->outPixelStride = zPixStr;
        s->nv12ScanY  = zScan;
        s->nv12Size   = zSize;
    } else {
        s->zeroCopyMode = false;
        s->nv12Stride = is10Bit ? sz.p010_stride : sz.nv12_stride;
        s->outPixelStride = is10Bit ? sz.p010_pixel_stride : sz.nv12_stride;
        s->nv12ScanY  = is10Bit ? sz.p010_scan_y : sz.nv12_scan_y;
        s->nv12Size   = is10Bit ? sz.p010_size : sz.nv12_size;
    }

    printf("ELDEN-IRIS: sid=%u %s %ux%u (disp %ux%u) bd=%u fwMin=%u(raw=%u) dpb=%u out=%u zc=%u str=%u(pix=%u) scY=%u prof=%u lvl=%u poc=%u cod=%u\n",
           s->sessionId, isAbrReconfig ? "ABR-PSC" : "PSC",
           s->codedW, s->codedH, s->dispW, s->dispH, is10Bit ? 10u : 8u,
           plan.fw_min, sp.fw_min_count, plan.dpb_count, gotOut,
           s->zeroCopyMode ? 1u : 0u, s->nv12Stride, s->outPixelStride, s->nv12ScanY,
           sp.profile, sp.level, sp.pic_order_cnt, sp.coded_frames);

    /* 1. PORT_RAW config params: OPB_ENABLE=1, NV12 or P010, LINEAR_STRIDE_SCANLINE.
     * (DECODE_ORDER_OUTPUT belongs on PORT_BITSTREAM before PORT_BITSTREAM START in dec_open!) */
    const uint32_t outFmt = is10Bit ? IRIS_HFI_COLOR_FMT_P010 : IRIS_HFI_COLOR_FMT_NV12;
    int rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_OPB_ENABLE,
                             IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, 1u);
    if (!rc)
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_COLOR_FORMAT,
                             IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32_ENUM, outFmt);
    if (!rc) {
        const uint32_t yPacked  = (s->outPixelStride << 16) | s->nv12ScanY;
        const uint32_t uvPacked = (s->outPixelStride << 16) | (s->nv12ScanY / 2u);
        rc = irisSendPropU64(s->ctx, s->sessionId, IRIS_HFI_PROP_LINEAR_STRIDE_SCAN,
                             IRIS_HFI_PORT_RAW, yPacked, uvPacked);
    }

    /* 2. Allocate QC08C (8-bit) or QC10C (10-bit) UBWC DPB buffers (queued AFTER PORT_RAW START).
     * Match Linux iris_vpu_dpb_count: AV1 always requires 11 DPB buffers on VPU35. */
    s->numDpbBufs = 0u;
    for (uint32_t i = 0; !rc && i < plan.dpb_count; ++i) {
        rc = irisAllocIntBuf(s->ctx, sz.dpb, &s->dpbBufs[i], false);
        if (!rc) s->numDpbBufs++;
    }

    /* 3. Match Linux iris_vdec_streamon_output / QcomIris IrisSession.c:856-875 exact order:
     * unconditionally release & re-queue BIN/COMV/NON_COMV/LINE/PARTIAL at stream's (codedW, codedH, fwMin),
     * send STAGE & PIPE after, then RESUME(PORT_BITSTREAM, SETTINGS_CHANGE) BEFORE START(PORT_RAW)! */
    if (!rc) rc = ensureInputInternalBufs(s, s->codedW, s->codedH, plan.fw_min, true, true);
    if (!rc) {
        const uint32_t resumePay = IRIS_HFI_CMD_SETTINGS_CHANGE;
        rc = irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_RESUME,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                             IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32,
                             &resumePay, sizeof(resumePay));
    }

    /* 4. Subscribe PSC on PORT_RAW + echo src_subcr_params + subscribe PROP + START PORT_RAW */
    if (!rc) rc = irisSendSubscribePsc(s->ctx, s->sessionId, s->hfiCodec, IRIS_HFI_PORT_RAW);
    if (!rc) rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_BITSTREAM_RES, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.bitstream_resolution);
    if (!rc) rc = irisSendPropU64(s->ctx, s->sessionId, IRIS_HFI_PROP_CROP_OFFSETS, IRIS_HFI_PORT_RAW, sp.crop_offsets[0], sp.crop_offsets[1]);
    if (!rc && s->hfiCodec == IRIS_HFI_CODEC_DEC_AVC)
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_CODED_FRAMES, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.coded_frames);
    if (!rc) rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_BIT_DEPTH, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.bit_depth ? sp.bit_depth : IRIS_HFI_BIT_DEPTH_8);
    if (!rc) rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_BUF_FW_MIN_OUT_CNT, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, plan.fw_min);
    if (!rc && s->hfiCodec == IRIS_HFI_CODEC_DEC_AVC)
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_PIC_ORDER_CNT_TYPE, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.pic_order_cnt);
    if (!rc) rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_PROFILE, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.profile);
    if (!rc) rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_LEVEL, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.level);
    if (!rc && (s->hfiCodec == IRIS_HFI_CODEC_DEC_HEVC || s->hfiCodec == IRIS_HFI_CODEC_DEC_AV1))
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_TIER, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.tier);
    if (!rc && s->hfiCodec == IRIS_HFI_CODEC_DEC_AV1) {
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_AV1_FILM_GRAIN, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.film_grain);
        if (!rc)
            rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_AV1_SUPER_BLOCK, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.super_block);
    }
    if (!rc && s->hfiCodec != IRIS_HFI_CODEC_DEC_VP9)
        rc = irisSendPropU32(s->ctx, s->sessionId, IRIS_HFI_PROP_SIGNAL_COLOR_INFO, IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32, sp.color_info);
    if (!rc) rc = irisSendSubscribeProp(s->ctx, s->sessionId, s->hfiCodec, IRIS_HFI_PORT_RAW);
    if (!rc) {
        IOLockLock(s->lock);
        if (s->closing) {
            IOLockUnlock(s->lock);
            rc = -125;
        } else {
            s->startOutDone = false;
            s->rawStartSent = true;
            IOLockUnlock(s->lock);
            rc = irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_START,
                                 IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                                 IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
        }
    }
    if (!rc && !waitFlag(s, &s->startOutDone, 1000u)) {
        printf("ELDEN-IRIS: sid=%u PORT_RAW START timeout/err\n", s->sessionId);
        rc = -60;
    }

    /* 5. Queue DPB buffers + RAW output buffers on PORT_RAW */
    for (uint32_t i = 0; !rc && i < s->numDpbBufs; ++i)
        rc = queueInternalBuf(s, IRIS_HFI_BUF_DPB, IRIS_HFI_PORT_RAW, i, &s->dpbBufs[i]);

    s->numOutSlots = gotOut;
    for (uint32_t i = 0; i < gotOut; ++i) {
        if (!rc) {
            rc = prepareAndQueueOutSlot(s, i, initialSurfs[i]);
        } else {
            s->cbs.discard_outputs(s->cbCtx, initialSurfs[i].uuid, 1u, &initialSurfs[i].surface);
        }
    }

    if (rc == 0) {
        IOLockLock(s->lock);
        s->outputStarted = true;
        if (s->drainReqPending && !s->draining)
            s->drainGraceDeadline = nowUs() + 80000ULL;
        thread_wakeup((event_t)&s->waitEv);
        IOLockUnlock(s->lock);
    }
    return rc;
}

static int handleFirstPsc(EldenIrisDecSession *s)
{
    IOLockLock(s->lock);
    const EldenIrisSubcrParams sp = s->subcr;
    s->pscPending = false;
    IOLockUnlock(s->lock);

    EldenIrisPscPlan plan = {};
    int act = elden_iris_psc_plan(s->hfiCodec, &sp, s->initW, s->initH,
                                  s->codedW, s->codedH, s->dispW, s->dispH,
                                  s->is10Bit ? 1 : 0, s->fwMinCount, s->numDpbBufs,
                                  0, kMaxDpbSlots, &plan);
    if (act < 0) {
        printf("ELDEN-IRIS: sid=%u PSC rejected act=%d res=0x%08x bd=0x%08x\n",
               s->sessionId, act, sp.bitstream_resolution, sp.bit_depth);
        return act;
    }
    return configureAndStartOutputPort(s, sp, plan, false);
}

static int handleLatePsc(EldenIrisDecSession *s)
{
    IOLockLock(s->lock);
    const EldenIrisSubcrParams sp = s->subcr;
    const uint32_t curCodedW = s->codedW;
    const uint32_t curCodedH = s->codedH;
    const uint32_t curDispW  = s->dispW;
    const uint32_t curDispH  = s->dispH;
    const int cur10Bit       = s->is10Bit ? 1 : 0;
    const uint32_t curFwMin  = s->fwMinCount;
    const uint32_t curDpb    = s->numDpbBufs;
    IOLockUnlock(s->lock);

    EldenIrisPscPlan plan = {};
    const int act = elden_iris_psc_plan(s->hfiCodec, &sp, s->initW, s->initH,
                                        curCodedW, curCodedH, curDispW, curDispH,
                                        cur10Bit, curFwMin, curDpb,
                                        1, kMaxDpbSlots, &plan);
    if (act < 0) {
        printf("ELDEN-IRIS: sid=%u late PSC rejected act=%d res=0x%08x bd=0x%08x\n",
               s->sessionId, act, sp.bitstream_resolution, sp.bit_depth);
        return act;
    }

    if (plan.action == ELDEN_IRIS_PSC_RESUME_ONLY) {
        const uint32_t resumePay = IRIS_HFI_CMD_SETTINGS_CHANGE;
        return irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_RESUME,
                               IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                               IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32,
                               &resumePay, sizeof(resumePay));
    }

    /* Full mid-stream ABR resolution / bit-depth / DPB-count switch (DRC):
     * 1. STOP PORT_RAW so firmware releases all old RAW output + DPB buffers.
     * 2. Unmap & discard old output slots + free old staging & DPB buffers.
     * 3. Emit updated 'Dpba' via reconfigure_output callback so guest pool allocates new dimensions.
     * 4. Reconfigure PORT_RAW, reallocate internal + DPB + output buffers, RESUME & START PORT_RAW. */
    printf("ELDEN-IRIS: sid=%u ABR switch %ux%u(%ubit) -> %ux%u(%ubit) fwMin=%u->%u dpb=%u->%u\n",
           s->sessionId, curDispW, curDispH, cur10Bit ? 10u : 8u,
           plan.disp_w, plan.disp_h, plan.is_10bit ? 10u : 8u,
           curFwMin, plan.fw_min, curDpb, plan.dpb_count);

    IOLockLock(s->lock);
    s->stopOutDone = false;
    s->startOutDone = false;
    s->pscLast = false;
    IOLockUnlock(s->lock);

    int rc = irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_STOP,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                             IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
    if (!rc && !waitFlag(s, &s->stopOutDone, 1000u)) {
        printf("ELDEN-IRIS: sid=%u ABR STOP(PORT_RAW) timeout\n", s->sessionId);
        return -60;
    }
    if (rc) return rc;

    IOLockLock(s->lock);
    s->outputStarted = false;
    s->rawStartSent = false;
    IOLockUnlock(s->lock);

    releaseAllOutputSlotsAndDpbs(s);

    if (plan.notify_dpba && s->cbs.reconfigure_output)
        s->cbs.reconfigure_output(s->cbCtx, plan.disp_w, plan.disp_h, plan.is_10bit != 0u);

    return configureAndStartOutputPort(s, sp, plan, true);
}

static int submitAnnexToInSlot(EldenIrisDecSession *s, uint32_t slotIdx, uint64_t frameId,
                               const uint8_t *annex, uint32_t annexLen)
{
    IrisInSlot &in = s->inSlots[slotIdx];
    if (annexLen > in.dma.allocBytes) {
        if (annexLen > (8u << 20)) return -27;
        irisFreeIntBuf(s->ctx, &in.dma);
        if (irisAllocIntBuf(s->ctx, (annexLen + 65535u) & ~65535u, &in.dma) != 0)
            return -12;
    }
    memcpy(in.dma.va, annex, annexLen);
    dcacheCleanRange(in.dma.va, annexLen);

    IrisHfiBuffer hb;
    memset(&hb, 0, sizeof(hb));
    hb.type = IRIS_HFI_BUF_BITSTREAM;
    hb.index = slotIdx;
    hb.base_address = in.dma.iova;
    hb.buffer_size = (in.dma.allocBytes + 255u) & ~255u;
    hb.data_size = annexLen;
    hb.timestamp = frameId;
    hb.flags = IRIS_HFI_BUF_HOST_CB_NON_SECURE;
    return irisSendBuffer(s->ctx, s->sessionId, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_HOST_INTR_REQ, &hb);
}

static void irisSessionWorker(void *param, wait_result_t)
{
    auto *s = static_cast<EldenIrisDecSession *>(param);
    for (;;) {
        IOLockLock(s->lock);
        /* 1. Reap any deferred-release internal DMA buffers once firmware confirmed RELEASE_DONE. */
        IrisDmaBuf toFree = {};
        for (uint32_t k = 0; k < EldenIrisDecSession::kMaxPendingFree; ++k) {
            if (s->pendingFree[k].desc && s->pendingFree[k].releaseDone) {
                toFree = s->pendingFree[k];
                memset(&s->pendingFree[k], 0, sizeof(s->pendingFree[k]));
                break;
            }
        }
        bool closing = s->closing;
        bool failed = s->failed;
        int readyIdx = -1;
        uint64_t bestSeq = UINT64_MAX;
        for (uint32_t i = 0; i < s->numOutSlots; ++i) {
            if (s->outSlots[i].active && s->outSlots[i].readyToEmit &&
                s->outSlots[i].doneSeq < bestSeq) {
                bestSeq = s->outSlots[i].doneSeq;
                readyIdx = (int)i;
            }
        }
        bool doPsc = s->pscPending && !s->outputStarted && !closing && !failed;
        /* Emit any already-ready old-resolution frames before tearing down PORT_RAW for ABR switch. */
        bool doLatePsc = s->pscPending && s->outputStarted && readyIdx < 0 && !closing && !failed;
        if (doLatePsc) s->pscPending = false;
        bool doOpsc = s->opscPending && !closing && !failed;
        if (doOpsc) s->opscPending = false;
        /* 2. Pop one pending overflow bitstream frame if an input DMA slot is free. */
        PendingBsNode *popBs = nullptr;
        int bsSlotIdx = -1;
        if (!doPsc && !closing && !failed && !s->draining && s->pendingBsHead) {
            for (uint32_t i = 0; i < kNumInSlots; ++i) {
                if (!s->inSlots[i].inUse) {
                    s->inSlots[i].inUse = true;
                    bsSlotIdx = (int)i;
                    popBs = s->pendingBsHead;
                    s->pendingBsHead = popBs->next;
                    if (!s->pendingBsHead) s->pendingBsTail = nullptr;
                    if (s->pendingBsCount > 0u) s->pendingBsCount--;
                    break;
                }
            }
        }
        const uint64_t now = nowUs();
        const bool allEmitted = readyIdx < 0 && !popBs && !s->pendingBsHead &&
                                !doPsc && !s->draining && !s->pscPending && !s->opscPending &&
                                s->framesSubmitted > 0u && s->framesEmitted >= s->framesSubmitted;
        bool startDrain = !doPsc && readyIdx < 0 && !popBs && !s->pendingBsHead && !allEmitted &&
                          s->drainReqPending && !s->draining &&
                          !closing && !failed &&
                          ((s->outputStarted && now >= s->drainGraceDeadline) || now >= s->drainDeadline);
        bool finishDrain = readyIdx < 0 && s->drainReqPending &&
                           (closing || failed || allEmitted ||
                            (s->draining && (s->drainLast || now >= s->drainDeadline ||
                                             (!s->pendingBsHead && s->framesEmitted >= s->framesSubmitted))));
        uint64_t finishDrainReplies[EldenIrisDecSession::kMaxDrainReplies] = {};
        uint32_t finishDrainReplyCount = 0u;
        bool finishDrainResume = false;
        if (finishDrain) {
            finishDrainReplyCount = s->drainReplyCount;
            if (finishDrainReplyCount > EldenIrisDecSession::kMaxDrainReplies)
                finishDrainReplyCount = EldenIrisDecSession::kMaxDrainReplies;
            for (uint32_t r = 0u; r < finishDrainReplyCount; ++r)
                finishDrainReplies[r] = s->drainReplyIds[r];
            s->drainReplyCount = 0u;
            finishDrainResume = s->draining && !failed && !closing;
            s->draining = false;
            s->drainReqPending = false;
        }
        if (startDrain) {
            s->draining = true;
            s->drainAck = false;
            s->drainLast = false;
            s->drainDeadline = now + 300000ULL;
        }
        if (closing && readyIdx < 0 && !finishDrain && !toFree.desc) {
            s->workerExited = true;
            thread_wakeup((event_t)&s->waitEv);
            IOLockUnlock(s->lock);
            return;
        }
        if (!toFree.desc && !doPsc && !doLatePsc && !doOpsc && readyIdx < 0 && !popBs && !startDrain && !finishDrain) {
            assert_wait_timeout((event_t)&s->workerEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
            IOLockUnlock(s->lock);
            thread_block(THREAD_CONTINUE_NULL);
            if (s->cbs.tick_timeouts) s->cbs.tick_timeouts(s->cbCtx);
            continue;
        }
        IOLockUnlock(s->lock);

        if (toFree.desc) {
            irisFreeIntBuf(s->ctx, &toFree);
            continue;
        }

        if (doOpsc) {
            const uint32_t resumePay = IRIS_HFI_CMD_SETTINGS_CHANGE;
            (void)irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_RESUME,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                                  IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_U32,
                                  &resumePay, sizeof(resumePay));
            continue;
        }

        if (doLatePsc) {
            if (handleLatePsc(s) != 0) {
                IOLockLock(s->lock);
                s->failed = true;
                thread_wakeup((event_t)&s->waitEv);
                IOLockUnlock(s->lock);
            }
            continue;
        }

        if (doPsc) {
            if (handleFirstPsc(s) != 0) {
                IOLockLock(s->lock);
                s->failed = true;
                thread_wakeup((event_t)&s->waitEv);
                IOLockUnlock(s->lock);
            }
            continue;
        }

        if (popBs && bsSlotIdx >= 0) {
            int qrc = submitAnnexToInSlot(s, (uint32_t)bsSlotIdx, popBs->frameId, popBs->data, popBs->annexLen);
            IOFreeData(popBs, popBs->allocBytes);
            if (qrc != 0) {
                IOLockLock(s->lock);
                s->inSlots[bsSlotIdx].inUse = false;
                IOLockUnlock(s->lock);
            }
            continue;
        }

        if (readyIdx >= 0) {
            const uint32_t idx = (uint32_t)readyIdx;
            IOLockLock(s->lock);
            IrisOutSlot &os = s->outSlots[idx];
            const bool zc = os.zeroCopy;
            const uint32_t cbSlot = os.cbSlot;
            const uint32_t cbPages = os.cbPages;
            const uint32_t dSize = os.doneDataSize;
            const uint64_t frameId = os.doneTimestamp;
            EldenIrisOutputSurface sf = os.surf;
            os.readyToEmit = false;
            os.active = false;
            os.surf = {};
            const bool isClosing = s->closing;
            const bool isDraining = s->draining || s->drainReqPending;
            const bool isFailed = s->failed;
            const uint32_t dflags = s->lastDecodeFlags;
            IOLockUnlock(s->lock);

            if (zc) {
                irisUnmapOutSlot(s->ctx, cbSlot, cbPages);
                auto *mem = static_cast<IOMemoryDescriptor *>(sf.mem_desc);
                if (dSize > 0u && !isClosing && s->ctx->zcFlushMode <= 1u)
                    flushMemDescDcache(mem, irisActiveFlushSpan(sf, s->nv12Size));
                mem->complete(kIODirectionInOut);
                (void)native_legacy_surface_unlock(static_cast<OSObject *>(sf.surface), 0u);
            } else if (dSize > 0u && !isClosing) {
                IrisOutSlot tmp;
                tmp.staging = os.staging;
                tmp.surf = sf;
                copyNv12StagingToSurface(tmp, s->dispW, s->dispH, s->nv12Stride, s->nv12ScanY, s->is10Bit);
            }

            if (dSize > 0u && !isClosing) {
                const uint32_t infoFlags = (dflags & 1u) ? 1u : 0u;
                s->cbs.emit_frame(s->cbCtx, frameId, sf.uuid, 0, infoFlags, sf.surface);
                IOLockLock(s->lock);
                s->framesEmitted++;
                s->lastEmittedFrameId = frameId;
                s->lastEmittedValid = true;
                if (s->drainReqPending && !s->draining)
                    s->drainGraceDeadline = nowUs() + 80000ULL;
                const uint64_t em = s->framesEmitted;
                thread_wakeup((event_t)&s->waitEv);
                IOLockUnlock(s->lock);
                if (em == 1u || em == 10u || em == 60u || (em % 120u) == 0u) {
                    printf("ELDEN-IRIS: sid=%u emitted frame #%llu (frameId=%llu bytes=%u %ux%u zc=%u)\n",
                           s->sessionId, (unsigned long long)em, (unsigned long long)frameId,
                           dSize, s->dispW, s->dispH, zc ? 1u : 0u);
                }
            } else {
                s->cbs.discard_outputs(s->cbCtx, sf.uuid, 1u, &sf.surface);
                if (!isClosing && frameId != 0u && s->cbs.drop_frame)
                    s->cbs.drop_frame(s->cbCtx, frameId);
            }

            /* Replenish slot with a fresh guest IOSurface while actively streaming. Re-read the state:
             * a close may have begun while emit_frame waited on the guest. */
            IOLockLock(s->lock);
            const bool replenish = !s->closing && !s->failed && !s->draining && !s->drainReqPending &&
                                   s->outputStarted;
            IOLockUnlock(s->lock);
            if (!isClosing && !isDraining && !isFailed && replenish) {
                EldenIrisOutputSurface nextSf = {};
                if (s->cbs.alloc_output(s->cbCtx, 0u, &nextSf) == 0) {
                    if (s->zeroCopyMode) {
                        uint32_t tStr = 0u, tPixStr = 0u, tScan = 0u, tSz = 0u;
                        if (!surfaceMatchesZeroCopy(nextSf, s->codedW, s->codedH, s->is10Bit, &tStr, &tPixStr, &tScan, &tSz) ||
                            tStr != s->nv12Stride || tScan != s->nv12ScanY) {
                            s->cbs.discard_outputs(s->cbCtx, nextSf.uuid, 1u, &nextSf.surface);
                            continue;
                        }
                    }
                    if (prepareAndQueueOutSlot(s, idx, nextSf) != 0)
                        s->cbs.discard_outputs(s->cbCtx, nextSf.uuid, 1u, &nextSf.surface);
                }
            }
            continue;
        }

        if (startDrain) {
            int drc = irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_DRAIN,
                                      IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                      IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            if (drc != 0) {
                IOLockLock(s->lock);
                s->drainLast = true;
                IOLockUnlock(s->lock);
            }
            continue;
        }

        if (finishDrain) {
            if (finishDrainResume) {
                const uint32_t resumePay = IRIS_HFI_CMD_DRAIN;
                (void)irisSendSessCmd(s->ctx, s->sessionId, IRIS_HFI_CMD_RESUME,
                                      IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                                      IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32,
                                      &resumePay, sizeof(resumePay));
            }
            /* Reply to all waiting 'dfin' callers BEFORE replenishing output slots so the guest
             * decoder queue is unblocked immediately and cannot deadlock against 'Dbuf'. */
            if (s->cbs.drain_done) {
                for (uint32_t r = 0u; r < finishDrainReplyCount; ++r)
                    s->cbs.drain_done(s->cbCtx, finishDrainReplies[r], 0);
            }
            /* Replenish any output slots that were left inactive during drain! */
            if (!closing && !failed && s->outputStarted) {
                for (uint32_t idx = 0; idx < s->numOutSlots; ++idx) {
                    IOLockLock(s->lock);
                    bool needFill = !s->outSlots[idx].active && !s->closing && !s->failed;
                    IOLockUnlock(s->lock);
                    if (!needFill) continue;
                    EldenIrisOutputSurface nextSf = {};
                    if (s->cbs.alloc_output(s->cbCtx, 0u, &nextSf) == 0) {
                        if (prepareAndQueueOutSlot(s, idx, nextSf) != 0)
                            s->cbs.discard_outputs(s->cbCtx, nextSf.uuid, 1u, &nextSf.surface);
                    } else {
                        break;
                    }
                }
            }
        }
    }
}

/* ---------- Main Bring-Up & Persistent MSGQ Dispatcher Thread ---------- */
static void irisThreadEntry(void *param, wait_result_t)
{
    thread_set_thread_name(current_thread(), "elden-iris");
    elden_bind_ncc0(4);
    const uint32_t mode = (uint32_t)(uintptr_t)param;
    for (unsigned w = 0; w < 600u && native_owner_data_status != 0; ++w)
        IOSleep(50);
    if (native_owner_data_status != 0) {
        printf("ELDEN-IRIS: abort waiting for Data volume (status=%d)\n", native_owner_data_status);
        return;
    }
    IOSleep(3000);

    IrisCtx *c = static_cast<IrisCtx *>(IOMallocData(sizeof(IrisCtx)));
    if (!c) {
        printf("ELDEN-IRIS: OOM allocating IrisCtx (%zu B)\n", sizeof(IrisCtx));
        return;
    }
    memset(c, 0, sizeof(*c));
    c->mode = mode;
    c->nextSessionId = 1u;
    c->smmuLock = IOLockAlloc();
    c->cmdLock = IOLockAlloc();
    c->sessTblLock = IOLockAlloc();
    c->pwrLock = IOLockAlloc();
    if (!c->smmuLock || !c->cmdLock || !c->sessTblLock || !c->pwrLock) {
        printf("ELDEN-IRIS: IOLockAlloc fail\n");
        return;
    }

    printf("ELDEN-IRIS: Phase %u bring-up starting (ctx=%zu B)\n", mode, sizeof(IrisCtx));

    if (!c->gcc.map(ELDEN_IRIS_GCC_VIDEO_BASE, (uint32_t)ELDEN_IRIS_GCC_VIDEO_SIZE) ||
        !c->videocc.map(ELDEN_IRIS_VIDEOCC_BASE, (uint32_t)ELDEN_IRIS_VIDEOCC_SIZE) ||
        !c->iris.map(ELDEN_IRIS_MMIO_BASE, (uint32_t)ELDEN_IRIS_MMIO_SIZE) ||
        !c->smmu.map(ELDEN_IRIS_APPS_SMMU_BASE, (uint32_t)ELDEN_IRIS_APPS_SMMU_SIZE) ||
        !c->rsc.map(ELDEN_IRIS_RSC_DRV2_BASE, (uint32_t)ELDEN_IRIS_RSC_DRV2_SIZE)) {
        printf("ELDEN-IRIS: MMIO map failed\n");
        return;
    }

    c->scmOps = {};
    c->scmOps.cookie = c;
    c->scmOps.smc = Sm8750ScmSmcInstruction;
    c->scmOps.now_us = scmNowUs;
    c->scmOps.sleep_us = scmSleepUs;
    Sm8750ScmInit(&c->scm, &c->scmOps);

    irisSs3InhibitSet(c, true);
    if (irisVoteRpmh(c) != 0) { irisSs3InhibitSet(c, false); return; }
    if (irisSetupSmmu(c) != 0) { irisSs3InhibitSet(c, false); return; }

    c->hfiOps = { c, hfiCleanCb, hfiInvalCb, hfiMbCb, hfiDoorbellCb };
    if (elden_iris_hfi_init(&c->hfi, c->ucVa, (uint32_t)ELDEN_IRIS_UC_IOVA,
                            (uint64_t)(uintptr_t)c, &c->hfiOps) != 0) {
        printf("ELDEN-IRIS: HFI table init failed\n");
        irisSs3InhibitSet(c, false);
        return;
    }

    EldenIrisPwrIo pio = { c, pwrRd, pwrWr, pwrDelay };
    EldenIrisPwrDiag pdiag = {};
    EldenIrisPwrStatus ps = elden_iris_videocc_init(&pio, &pdiag);
    if (ps != EldenIrisPwrOk) {
        printf("ELDEN-IRIS: videocc_init fail rc=%d step=%u reg=0x%x val=0x%08x\n",
               (int)ps, pdiag.step, pdiag.reg, pdiag.last_val);
        irisSs3InhibitSet(c, false);
        return;
    }
    ps = elden_iris_vpu_power_on(&pio, &pdiag);
    if (ps != EldenIrisPwrOk) {
        printf("ELDEN-IRIS: vpu_power_on fail rc=%d step=%u reg=0x%x val=0x%08x\n",
               (int)ps, pdiag.step, pdiag.reg, pdiag.last_val);
        irisSs3InhibitSet(c, false);
        return;
    }
    printf("ELDEN-IRIS: VIDEOCC+GDSC OK (PLL0=720MHz MVS0C+MVS0 ON)\n");

    __atomic_store_n(&c->powered, 1u, __ATOMIC_RELEASE);
    if (armcpu_spi_attach) {
        IOReturn ir = armcpu_spi_attach(ELDEN_IRIS_GIC_INTID, false, irisSpiIsr, c, nullptr, nullptr);
        printf("ELDEN-IRIS: SPI %u attach rc=0x%x\n", ELDEN_IRIS_GIC_INTID, (unsigned)ir);
        if (ir != kIOReturnSuccess) {
            __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
            irisSs3InhibitSet(c, false);
            return;
        }
    } else {
        printf("ELDEN-IRIS: armcpu_spi_attach missing\n");
        __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
        irisSs3InhibitSet(c, false);
        return;
    }

    if (irisLoadFirmware(c) != 0) {
        __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
        irisSs3InhibitSet(c, false);
        return;
    }

    ps = elden_iris_vpu_boot_regs(&pio,
                                  (uint32_t)ELDEN_IRIS_UC_IOVA,
                                  ELDEN_IRIS_UC_REGION_SIZE,
                                  (uint32_t)ELDEN_IRIS_UC_IOVA,
                                  (uint32_t)(ELDEN_IRIS_UC_IOVA + ELDEN_IRIS_SFR_OFFSET),
                                  &pdiag);
    if (ps != EldenIrisPwrOk) {
        char sfr[128];
        elden_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
        printf("ELDEN-IRIS: vpu_boot_regs fail rc=%d step=%u ctrl_status=0x%08x sfr='%s'\n",
               (int)ps, pdiag.step, pdiag.ctrl_status, sfr);
        drainDebugQueue(c, false);
        __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
        irisSs3InhibitSet(c, false);
        return;
    }
    printf("ELDEN-IRIS: Xtensa booted! CTRL_STATUS=0x%08x\n", pdiag.ctrl_status);

    uint32_t len = elden_iris_hfi_build_sys_init(&c->hfi, c->cmdPktBuf, sizeof(c->cmdPktBuf));
    int hrc = elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, len);
    if (hrc == 0) {
        len = elden_iris_hfi_build_image_version(&c->hfi, c->cmdPktBuf, sizeof(c->cmdPktBuf));
        hrc = elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, len);
    }
    if (hrc == 0) {
        /* CRITICAL: MVS0_GDSC is switched to HW_CONTROL in elden_iris_vpu_boot_regs(), so MVS0
         * collapses when idle. HFI_PROP_INTRA_FRAME_POWER_COLLAPSE MUST be 1 (HFI_TRUE, matching
         * Linux iris_hfi_gen2_packet_sys_interframe_powercollapse) so Xtensa wakes MVS0 via HW
         * trigger before accessing VCodec registers! Sending 0 hangs Xtensa on powered-off MVS0! */
        len = elden_iris_hfi_build_intra_pc(&c->hfi, 1u, c->cmdPktBuf, sizeof(c->cmdPktBuf));
        hrc = elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, len);
    }
    if (hrc != 0) {
        printf("ELDEN-IRIS: HFI cmd send fail rc=%d\n", hrc);
        __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
        irisSs3InhibitSet(c, false);
        return;
    }

    EldenIrisInitResp resp = {};
    const uint64_t deadline = nowUs() + 3000000ULL;
    while (nowUs() < deadline && !(resp.init_done && resp.has_version) && !resp.sys_error) {
        uint32_t st = __atomic_exchange_n(&c->intrStatus, 0u, __ATOMIC_ACQ_REL);
        if (st & IRIS_INTR_A2HWD) {
            resp.sys_error = 1u;
            resp.err_type = IRIS_HFI_SYS_ERROR_WD;
            break;
        }
        bool gotAny = false;
        for (unsigned n = 0; n < 16u; ++n) {
            int got = elden_iris_hfi_queue_pop(&c->hfi, IRIS_HFI_Q_MSG, c->msgPktBuf, sizeof(c->msgPktBuf));
            if (got <= 0) break;
            gotAny = true;
            elden_iris_hfi_parse_msg(c->msgPktBuf, (uint32_t)got, &resp);
        }
        drainDebugQueue(c, false);
        if ((resp.init_done && resp.has_version) || resp.sys_error) break;
        if (!gotAny) {
            assert_wait_timeout((event_t)&c->wakeToken, THREAD_UNINT, 50u, 1000u * NSEC_PER_USEC);
            thread_block(THREAD_CONTINUE_NULL);
        }
    }

    if (resp.sys_error || !(resp.init_done && resp.init_ok)) {
        char sfr[160];
        elden_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
        uint32_t cbFsr = 0u;
        (void)c->smmu.rd32((uint32_t)c->smmuCbOff + 0x58u, &cbFsr);
        printf("ELDEN-IRIS: PHASE1 FAIL err=%u type=0x%08x irqs=%u init=%u/%u cb_fsr=0x%08x sfr='%s'\n",
               resp.sys_error, resp.err_type, c->irqCount, resp.init_done, resp.init_ok, cbFsr, sfr);
        drainDebugQueue(c, false);
        __atomic_store_n(&c->powered, 0u, __ATOMIC_RELEASE);
        irisSs3InhibitSet(c, false);
        return;
    }

    printf("ELDEN-IRIS: PHASE1 PASS irqs=%u init_ok=1 has_ver=%u fw_version=\"%s\"\n",
           c->irqCount, resp.has_version, resp.version);

    if (c->mode < 2u)
        return;

    /* Publish live IrisCtx for Phase 2 VideoToolbox hardware decode (+ optional encode)! */
    c->encEnabled = (readConfigU32("elden-iris-enc", 1u) != 0u) ? 1u : 0u;
    c->pmEnabled = (readConfigU32("elden-iris-pm", 1u) != 0u) ? 1u : 0u;
    c->pmMask = readConfigU32("elden-iris-pm-mask", 0x1fu);
    c->zcFlushMode = static_cast<uint8_t>(readConfigU32("elden-iris-zc-flush", 1u));
    c->lastBusyUs = nowUs();
    __atomic_store_n(&c->ready, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIrisCtx, c, __ATOMIC_RELEASE);
    printf("ELDEN-IRIS: PHASE2 DISPATCHER ACTIVE (avc1/hvc1[8+10]/vp09/av01 hw decode ready, enc=%u, pm=%u mask=0x%x, out=%ux%lluMB, zcFlush=%u)\n",
           c->encEnabled, c->pmEnabled, c->pmMask, c->numOutSlots,
           (unsigned long long)(ELDEN_IRIS_OUT_SLOT_SIZE >> 20), (unsigned)c->zcFlushMode);

    /* Persistent MSGQ + SPI 206 event loop + 0-session runtime PM collapse.
     * Safe default 0x15f: core BCMs + ARCs + WAKE WAIT_FOR_CMPL (0x10) + idle ARCs (0x40) + DDR/LNOC (0x100);
     * explicitly omits 0x800 (WCN SMPS owned by wlan_pdc) & 0x200 (shared PCIe/DSI/UFS PHY LDOs) that caused
     * 180s WCN7861 WoW wakeup timeouts (-110). */
    c->sleepTcsAutoMask = readConfigU32("elden-sleeptcs", 0x15fu);
    {
        /* Register Iris RPMh DRV2 backend with the shared multi-client MM0/mmcx/mxc/SLEEP_TCS arbiter
         * (copied by value inside elden_pwr_arbiter_register_backend: 0 bytes added to Iris __DATA). */
        EldenPwrArbiterOps arbOps = {};
        arbOps.ctx = c;
        arbOps.lock = [](void *ctx) {
            auto *ic = static_cast<IrisCtx *>(ctx);
            if (ic && ic->pwrLock) IOLockLock(ic->pwrLock);
        };
        arbOps.unlock = [](void *ctx) {
            auto *ic = static_cast<IrisCtx *>(ctx);
            if (ic && ic->pwrLock) IOLockUnlock(ic->pwrLock);
        };
        arbOps.ss3_inhibit_set = [](void *, int hold) {
            if (&elden_psci_ss3_inhibit == nullptr) return;
            if (hold) __atomic_fetch_add(&elden_psci_ss3_inhibit, 1u, __ATOMIC_ACQ_REL);
            else      __atomic_fetch_sub(&elden_psci_ss3_inhibit, 1u, __ATOMIC_RELEASE);
        };
        arbOps.wait_ss3_idle = [](void *) -> int {
            if (&elden_psci_in_ss3 == nullptr) return 0;
            for (unsigned i = 0u; i < 200u && __atomic_load_n(&elden_psci_in_ss3, __ATOMIC_ACQUIRE) != 0u; ++i)
                IODelay(100u);
            return (__atomic_load_n(&elden_psci_in_ss3, __ATOMIC_ACQUIRE) == 0u) ? 0 : -110;
        };
        arbOps.disarm_sleep_tcs = [](void *ctx) -> int {
            auto *ic = static_cast<IrisCtx *>(ctx);
            return (ic && __atomic_load_n(&ic->sleepTcsArmed, __ATOMIC_ACQUIRE) != 0u)
                ? irisDisarmSleepTcsLocked(ic) : 0;
        };
        arbOps.arm_sleep_tcs = [](void *ctx) -> int {
            auto *ic = static_cast<IrisCtx *>(ctx);
            if (!ic || ic->sleepTcsAutoMask == 0u) return 0;
            return irisProgramSleepTcsLocked(ic, ic->sleepTcsAutoMask);
        };
        arbOps.set_mm0 = [](void *ctx, int active) -> int {
            auto *ic = static_cast<IrisCtx *>(ctx);
            if (!ic || !ic->mm0Addr) return -11;
            Sm8750RpmhIo rscIo = { &ic->rsc, rpmhRd, rpmhWr, rpmhDelay };
            Sm8750RpmhResult res = {};
            const Sm8750RpmhCmd cmd[1] = {
                { ic->mm0Addr, active ? ic->mm0ActiveCmd : Sm8750BcmCommand(1, 0, 0u, 0u) },
            };
            int rc = Sm8750RpmhWriteActive(&rscIo, cmd, 1u, 0x1u, &res);
            if (rc == 0) ic->mm0CurOn = active ? 1u : 0u;
            return rc;
        };
        arbOps.set_mmcx = [](void *ctx, uint32_t vlvl) -> int {
            auto *ic = static_cast<IrisCtx *>(ctx);
            if (!ic || !ic->mmcxAddr || !ic->mmcxArc.present) return -11;
            uint32_t hlvl = 0u;
            if (vlvl > 0u) {
                if (Sm8750RpmhArcLevel(&ic->mmcxArc, vlvl, &hlvl) != 0)
                    Sm8750RpmhArcTop(&ic->mmcxArc, &hlvl);
            }
            Sm8750RpmhIo rscIo = { &ic->rsc, rpmhRd, rpmhWr, rpmhDelay };
            Sm8750RpmhResult res = {};
            const Sm8750RpmhCmd cmd[1] = { { ic->mmcxAddr, hlvl } };
            int rc = Sm8750RpmhWriteActive(&rscIo, cmd, 1u, 0x1u, &res);
            if (rc == 0) ic->mmcxCurHlvl = hlvl;
            return rc;
        };
        arbOps.set_mxc = [](void *ctx, uint32_t vlvl) -> int {
            auto *ic = static_cast<IrisCtx *>(ctx);
            if (!ic || !ic->mxcAddr) return -11;
            const uint32_t hlvl = vlvl ? ic->mxcActiveHlvl : 0u;
            Sm8750RpmhIo rscIo = { &ic->rsc, rpmhRd, rpmhWr, rpmhDelay };
            Sm8750RpmhResult res = {};
            const Sm8750RpmhCmd cmd[1] = { { ic->mxcAddr, hlvl } };
            int rc = Sm8750RpmhWriteActive(&rscIo, cmd, 1u, 0x1u, &res);
            if (rc == 0) ic->mxcCurHlvl = hlvl;
            return rc;
        };
        (void)elden_pwr_arbiter_register_backend(&arbOps, __atomic_load_n(&c->screenOff, __ATOMIC_ACQUIRE) == 0u);
    }
    for (;;) {
        const bool isPowered = (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u);
        bool gotAny = false;
        if (isPowered) {
            uint32_t st = __atomic_exchange_n(&c->intrStatus, 0u, __ATOMIC_ACQ_REL);
            if (st & IRIS_INTR_A2HWD) {
                char sfr[160];
                elden_iris_hfi_read_sfr(&c->hfi, sfr, sizeof(sfr));
                printf("ELDEN-IRIS: WATCHDOG IRQ! disabling Phase 2 decode sfr='%s'\n", sfr);
                __atomic_store_n(&c->ready, 0u, __ATOMIC_RELEASE);
                IOLockLock(c->sessTblLock);
                for (uint32_t i = 0; i < kMaxSessions; ++i) {
                    if (c->sessions[i]) {
                        IOLockLock(c->sessions[i]->lock);
                        c->sessions[i]->failed = true;
                        thread_wakeup((event_t)&c->sessions[i]->waitEv);
                        thread_wakeup((event_t)&c->sessions[i]->workerEv);
                        IOLockUnlock(c->sessions[i]->lock);
                    }
                }
                IOLockUnlock(c->sessTblLock);
                return;
            }

            for (unsigned n = 0; n < 32u; ++n) {
                int got = elden_iris_hfi_queue_pop(&c->hfi, IRIS_HFI_Q_MSG, c->msgPktBuf, sizeof(c->msgPktBuf));
                if (got <= 0) break;
                gotAny = true;
                dispatchSessionMsg(c, c->msgPktBuf, (uint32_t)got);
            }
            drainDebugQueue(c, false);
        }

        if (!gotAny) {
            bool anySess = false;
            IOLockLock(c->sessTblLock);
            for (uint32_t i = 0; i < kMaxSessions; ++i) {
                if (c->sessions[i]) { anySess = true; break; }
            }
            IOLockUnlock(c->sessTblLock);

            uint32_t waitMs = anySess ? 50u : 10000u;
            if (!anySess && c->pmEnabled) {
                if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u) {
                    const uint64_t now = nowUs();
                    const bool scrOff = (__atomic_load_n(&c->screenOff, __ATOMIC_ACQUIRE) != 0u);
                    const uint64_t idleDelayUs = scrOff ? 0ULL : 5000000ULL;
                    const uint64_t idleTarget = c->lastBusyUs + idleDelayUs;
                    const uint64_t due = (idleTarget > c->nextPmTryUs) ? idleTarget : c->nextPmTryUs;
                    if (now >= due) {
                        IOLockLock(c->pwrLock);
                        bool stillIdle = (c->activeOpens == 0u) &&
                                         (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u) &&
                                         (__atomic_load_n(&c->intrStatus, __ATOMIC_ACQUIRE) == 0u);
                        if (stillIdle) {
                            IOLockLock(c->sessTblLock);
                            for (uint32_t i = 0; i < kMaxSessions; ++i) {
                                if (c->sessions[i]) { stillIdle = false; break; }
                            }
                            IOLockUnlock(c->sessTblLock);
                        }
                        if (stillIdle) {
                            int src = irisRuntimeSuspendLocked(c, c->pmMask);
                            if (src == 0) {
                                c->pcBusyStreak = 0u;
                            } else if (src == -16) {
                                c->pcBusyStreak++;
                                c->nextPmTryUs = nowUs() + ((c->pcBusyStreak >= 12u) ? 5000000ULL : 250000ULL);
                            } else {
                                c->nextPmTryUs = nowUs() + 30000000ULL;
                            }
                        }
                        IOLockUnlock(c->pwrLock);
                    }
                }
                if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) == 0u) {
                    waitMs = 60000u;
                    const bool scrOff = (__atomic_load_n(&c->screenOff, __ATOMIC_ACQUIRE) != 0u);
                    if (scrOff && c->sleepTcsAutoMask != 0u &&
                        __atomic_load_n(&c->sleepTcsArmed, __ATOMIC_ACQUIRE) == 0u) {
                        const uint64_t now = nowUs();
                        const uint64_t due = c->sleepTcsScreenOffAtUs + 2000000ULL;
                        if (now >= due) {
                            IOLockLock(c->pwrLock);
                            const bool clientsIdle =
                                (c->mm0ClientMask == 0u) &&
                                (c->mmcxCamVlvl == 0u) &&
                                (&elden_cam_is_active == nullptr || elden_cam_is_active() == 0) &&
                                elden_pwr_arbiter_can_arm_sleep_tcs();
                            if (__atomic_load_n(&c->screenOff, __ATOMIC_ACQUIRE) != 0u &&
                                c->sleepTcsAutoMask != 0u &&
                                __atomic_load_n(&c->sleepTcsArmed, __ATOMIC_ACQUIRE) == 0u &&
                                clientsIdle) {
                                (void)irisProgramSleepTcsLocked(c, c->sleepTcsAutoMask);
                            }
                            IOLockUnlock(c->pwrLock);
                            if (!clientsIdle) {
                                waitMs = 500u;
                            }
                        } else {
                            uint64_t remMs = (due - now + 999ULL) / 1000ULL;
                            waitMs = (remMs < 50ULL) ? 50u : (remMs > 2000ULL ? 2000u : (uint32_t)remMs);
                        }
                    }
                } else {
                    const uint64_t now = nowUs();
                    const bool scrOff = (__atomic_load_n(&c->screenOff, __ATOMIC_ACQUIRE) != 0u);
                    const uint64_t idleTarget = c->lastBusyUs + (scrOff ? 0ULL : 5000000ULL);
                    const uint64_t due = (idleTarget > c->nextPmTryUs) ? idleTarget : c->nextPmTryUs;
                    if (due <= now) waitMs = 50u;
                    else {
                        uint64_t remMs = (due - now + 999ULL) / 1000ULL;
                        waitMs = (remMs < 50ULL) ? 50u : (remMs > 5000ULL ? 5000u : (uint32_t)remMs);
                    }
                }
            }

            assert_wait_timeout((event_t)&c->wakeToken, THREAD_UNINT, waitMs, 1000u * NSEC_PER_USEC);
            if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u &&
                __atomic_load_n(&c->intrStatus, __ATOMIC_ACQUIRE) != 0u) {
                clear_wait(current_thread(), THREAD_AWAKENED);
            } else {
                thread_block(THREAD_CONTINUE_NULL);
            }
        }
    }
}

} // namespace

/* ---------- Public C Decode Bridge (EldenIrisDecode.h) ---------- */
extern "C" void elden_iris_probe(void)
{
    uint32_t mode = 0u;
    if (!PE_parse_boot_argn("iris", &mode, sizeof(mode)) || mode == 0u)
        return;
    IrisCtx *expected = nullptr;
    IrisCtx *sentinel = reinterpret_cast<IrisCtx *>(static_cast<uintptr_t>(1u));
    if (!__atomic_compare_exchange_n(&gIrisCtx, &expected, sentinel, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    thread_t thr = THREAD_NULL;
    kern_return_t kr = kernel_thread_start(irisThreadEntry, (void *)(uintptr_t)mode, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL)
        thread_deallocate(thr);
}

extern "C" bool elden_iris_decode_ready(void)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if (!c || reinterpret_cast<uintptr_t>(c) <= 1u) return false;
    return __atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) != 0u;
}

extern "C" int elden_iris_is_active(void)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if (!c || reinterpret_cast<uintptr_t>(c) <= 1u) return 0;
    if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u) return 1;
    if (__atomic_load_n(&c->activeSessions, __ATOMIC_ACQUIRE) != 0u) return 1;
    if (__atomic_load_n(&c->activeOpens, __ATOMIC_ACQUIRE) != 0u) return 1;
    return 0;
}

extern "C" int elden_mmcx_set_vote(uint32_t client_bit, uint32_t vlvl)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if (!c || reinterpret_cast<uintptr_t>(c) <= 1u || !c->pwrLock || !c->mmcxAddr)
        return -11;
    IOLockLock(c->pwrLock);
    if (vlvl > ELDEN_MMCX_VLVL_DARK && __atomic_load_n(&c->sleepTcsArmed, __ATOMIC_ACQUIRE) != 0u) {
        (void)irisDisarmSleepTcsLocked(c);
    }
    if (client_bit & 1u) c->mmcxDispVlvl = vlvl;
    if (client_bit & 2u) c->mmcxIrisVlvl = vlvl;
    if (client_bit & 4u) c->mmcxCamVlvl  = vlvl;
    int rc = irisApplyMmcxLocked(c);
    IOLockUnlock(c->pwrLock);
    return rc;
}

extern "C" int elden_mm0_set_vote(uint32_t client_bit, int active)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if (!c || reinterpret_cast<uintptr_t>(c) <= 1u || !c->pwrLock || !c->mm0Addr)
        return -11;
    IOLockLock(c->pwrLock);
    if (active && __atomic_load_n(&c->sleepTcsArmed, __ATOMIC_ACQUIRE) != 0u) {
        (void)irisDisarmSleepTcsLocked(c);
    }
    if (active) c->mm0ClientMask |= client_bit;
    else        c->mm0ClientMask &= ~client_bit;
    const uint8_t want = (c->mm0ClientMask != 0u) ? 1u : 0u;
    /* Never skip active commit during screen-off / post-SS3 because SLEEP_TCS drops MM0=0
     * and WAKE_TCS leaves MM0=0, which would make cached mm0CurOn==1 stale! */
    const bool forceActive = (active != 0) &&
                             (__atomic_load_n(&c->screenOff, __ATOMIC_ACQUIRE) != 0u ||
                              __atomic_load_n(&c->sleepTcsArmed, __ATOMIC_ACQUIRE) != 0u);
    if (c->mm0CurOn == want && !forceActive) {
        IOLockUnlock(c->pwrLock);
        return 0;
    }
    Sm8750RpmhIo rscIo = { &c->rsc, rpmhRd, rpmhWr, rpmhDelay };
    Sm8750RpmhResult res = {};
    const Sm8750RpmhCmd cmd[1] = {
        { c->mm0Addr, want ? c->mm0ActiveCmd : Sm8750BcmCommand(1, 0, 0u, 0u) },
    };
    int rc = Sm8750RpmhWriteActive(&rscIo, cmd, 1u, 0x1u, &res);
    if (rc == 0) c->mm0CurOn = want;
    IOLockUnlock(c->pwrLock);
    return rc;
}

extern "C" int elden_disp_mm0_set(int active)
{
    return elden_mm0_set_vote(0x01u, active);
}

namespace {

static uint32_t cmddbLe16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t cmddbLe32(const uint8_t *p)
{
    return cmddbLe16(p) | (cmddbLe16(p + 2) << 16);
}

static void irisSleepTcsInhibitEnter(void)
{
    if (&elden_psci_ss3_inhibit != nullptr)
        __atomic_fetch_add(&elden_psci_ss3_inhibit, 1u, __ATOMIC_ACQ_REL);
    if (&elden_psci_in_ss3 != nullptr) {
        for (unsigned i = 0; i < 200u && __atomic_load_n(&elden_psci_in_ss3, __ATOMIC_ACQUIRE) != 0u; ++i)
            IODelay(100u);
    }
}

static void irisSleepTcsInhibitExit(void)
{
    if (&elden_psci_ss3_inhibit != nullptr)
        __atomic_fetch_sub(&elden_psci_ss3_inhibit, 1u, __ATOMIC_RELEASE);
}

static void irisSs3InhibitSet(IrisCtx *c, bool hold)
{
    if (!c) return;
    const uint8_t want = hold ? 1u : 0u;
    const uint8_t prev = __atomic_exchange_n(&c->ss3InhibitHeld, want, __ATOMIC_ACQ_REL);
    if (prev == want) return;
    if (hold) irisSleepTcsInhibitEnter();
    else      irisSleepTcsInhibitExit();
}

static int rscWriteChecked(MmioWin &rsc, uint32_t off, uint32_t val)
{
    if (rsc.wr32(off, val) != 0) return -5;
    uint32_t seen = ~val;
    for (unsigned i = 0; i < 100u; ++i) {
        if (rsc.rd32(off, &seen) == 0 && seen == val) return 0;
        IODelay(1u);
    }
    return -5;
}

static int irisRscLayout(MmioWin &rsc, uint32_t *ow, uint32_t *oc, uint32_t *os, uint32_t *oe,
                         uint32_t *om, uint32_t *stride, uint32_t *ntcs, uint32_t *ncmd)
{
    uint32_t hw = 0u, cfg = 0u;
    if (rsc.rd32(0x00u, &hw) != 0 || rsc.rd32(0x0cu, &cfg) != 0) return -5;
    const uint32_t major = (hw >> 16) & 0xffu;
    const uint32_t nT = (cfg >> 12) & 0x3fu;
    const uint32_t nC = (cfg >> 27) & 0x1fu;
    if ((major != 2u && major != 3u) || nT < 7u || nC < 4u || nC > 16u) return -95;
    *ow = (major == 2u) ? 0x10u : 0x20u;
    *oc = (major == 2u) ? 0x14u : 0x24u;
    *os = (major == 2u) ? 0x18u : 0x28u;
    *oe = (major == 2u) ? 0x1cu : 0x2cu;
    *om = (major == 2u) ? 0x30u : 0x34u;
    *stride = (major == 2u) ? 20u : 24u;
    *ntcs = nT;
    *ncmd = nC;
    return 0;
}

static int irisDisarmSleepTcsLocked(IrisCtx *c)
{
    if (!c || !c->rsc.va) return -19;
    uint32_t ow = 0, oc = 0, os = 0, oe = 0, om = 0, st = 0, ntcs = 0, ncmd = 0;
    int rc = irisRscLayout(c->rsc, &ow, &oc, &os, &oe, &om, &st, &ntcs, &ncmd);
    if (rc) return rc;

    irisSleepTcsInhibitEnter();
    Sm8750RpmhIo rscIo = { &c->rsc, rpmhRd, rpmhWr, rpmhDelay };
    uint32_t waits = 0u;
    uint32_t tcsCmdSt[4] = {};
    uint32_t tcsStat[4] = {};
    rc = Sm8750RpmhDrv2Acquire(&rscIo, 0x534c5054u /* 'SLPT' */, &waits);
    if (rc == 0) {
        for (unsigned t = 3u; t < 7u; ++t) {
            const uint32_t b = Sm8750RpmhTcsBase + t * Sm8750RpmhTcsStride;
            (void)c->rsc.rd32(b + os, &tcsStat[t - 3u]);
            (void)c->rsc.rd32(b + om + 0x0cu, &tcsCmdSt[t - 3u]);
            int r1 = rscWriteChecked(c->rsc, b + oc, 0u);
            int r2 = rscWriteChecked(c->rsc, b + oe, 0u);
            int r3 = rscWriteChecked(c->rsc, b + ow, 0u);
            if (!rc) rc = r1 ? r1 : (r2 ? r2 : r3);
        }
        Sm8750RpmhDrv2Release();
    }
    irisSleepTcsInhibitExit();

    __atomic_store_n(&c->sleepTcsArmed, 0u, __ATOMIC_RELEASE);
    c->sleepTcsCurMask = 0u;
    c->sleepTcsDisarmCount++;
    /* APSS SS3 SLEEP_TCS may have dropped MM0/mmcx/mxc in HW: force fresh active writes next. */
    c->mm0CurOn = 0u;
    c->mmcxCurHlvl = 0xffffffffu;
    c->mxcCurHlvl = 0xffffffffu;
    c->sleepTcsLastRc = rc;
    printf("ELDEN-SLEEPTCS: disarmed rc=%d waits=%u count=%u tcsSt=%x/%x/%x/%x cmd0St=%08x/%08x/%08x/%08x\n",
           rc, waits, c->sleepTcsDisarmCount,
           tcsStat[0], tcsStat[1], tcsStat[2], tcsStat[3],
           tcsCmdSt[0], tcsCmdSt[1], tcsCmdSt[2], tcsCmdSt[3]);
    return rc;
}

static bool irisResolveArcHlvl(const Sm8750CmdDb *db, const char *name, uint32_t wantVlvl,
                               uint32_t *outAddr, uint32_t *outHlvl)
{
    Sm8750RpmhArc arc = {};
    unsigned cnt = 0u;
    int rc = Sm8750CmdDbArc(db, name, &arc.addr, arc.vlvl, &cnt);
    if (rc == Sm8750RpmhOk && cnt > 0u) {
        arc.count = (uint8_t)cnt;
        arc.present = 1u;
        *outAddr = arc.addr;
        if (wantVlvl == 0u) { *outHlvl = 0u; return true; }
        if (Sm8750RpmhArcLevel(&arc, wantVlvl, outHlvl) != 0)
            (void)Sm8750RpmhArcTop(&arc, outHlvl);
        return true;
    }
    Sm8750CmdDbEntry e = {};
    if (Sm8750CmdDbFind(db, name, Sm8750CmdDbSlaveArc, &e) == Sm8750RpmhOk && e.addr) {
        *outAddr = e.addr;
        *outHlvl = wantVlvl;
        return true;
    }
    return false;
}

static int irisProgramSleepTcsLocked(IrisCtx *c, uint32_t mask)
{
    if (!c || !c->rsc.va || c->cmdDb.bytes != Sm8750CmdDbBytes) return -19;
    if (mask == 0u) return irisDisarmSleepTcsLocked(c);
    if (__atomic_load_n(&c->powered, __ATOMIC_ACQUIRE) != 0u) return -16;

    uint32_t ow = 0, oc = 0, os = 0, oe = 0, om = 0, st = 0, ntcs = 0, ncmd = 0;
    int rc = irisRscLayout(c->rsc, &ow, &oc, &os, &oe, &om, &st, &ntcs, &ncmd);
    if (rc) return rc;

    Sm8750RpmhCmd sleepCmds[32] = {};
    Sm8750RpmhCmd wakeCmds[32] = {};
    unsigned sn = 0u, wn = 0u;
    auto pushSleep = [&](uint32_t addr, uint32_t data) {
        if (addr && sn < 32u) sleepCmds[sn++] = { addr, data };
    };
    auto pushWake = [&](uint32_t addr, uint32_t data) {
        if (addr && wn < 32u) wakeCmds[wn++] = { addr, data };
    };

    /* Resolve optional resources from cmd-db. */
    uint32_t xoAddr = 0u, xoHlvl = 3u;
    const bool hasXo = irisResolveArcHlvl(&c->cmdDb, "xo.lvl", 3u, &xoAddr, &xoHlvl);
    uint32_t mxAddr = 0u, mxNom = 5u, cxAddr = 0u, cxNom = 5u;
    const bool hasMx = irisResolveArcHlvl(&c->cmdDb, "mx.lvl", 0x100u, &mxAddr, &mxNom);
    const bool hasCx = irisResolveArcHlvl(&c->cmdDb, "cx.lvl", 0x100u, &cxAddr, &cxNom);
    uint32_t mmcxAddr = 0u, mmcxDark = 1u, mxcAddr = 0u, mxcZero = 0u;
    const bool hasMmcx = irisResolveArcHlvl(&c->cmdDb, "mmcx.lvl", 0x30u, &mmcxAddr, &mmcxDark);
    const bool hasMxc = irisResolveArcHlvl(&c->cmdDb, "mxc.lvl", 0u, &mxcAddr, &mxcZero);
    uint32_t ebiAddr = 0u, ebiWake = 0u, lcxAddr = 0u, lcxWake = 0u, lmxAddr = 0u, lmxWake = 0u;
    const bool hasEbi = irisResolveArcHlvl(&c->cmdDb, "ebi.lvl", 0x40u, &ebiAddr, &ebiWake);
    const bool hasLcx = irisResolveArcHlvl(&c->cmdDb, "lcx.lvl", 0x100u, &lcxAddr, &lcxWake);
    const bool hasLmx = irisResolveArcHlvl(&c->cmdDb, "lmx.lvl", 0x100u, &lmxAddr, &lmxWake);
    uint32_t ddrAddr = 0u, ddrWake = 0u, lnocAddr = 0u, lnocWake = 0u;
    const bool hasDdr = irisResolveArcHlvl(&c->cmdDb, "ddr.lvl", 0xa0u, &ddrAddr, &ddrWake);
    const bool hasLnoc = irisResolveArcHlvl(&c->cmdDb, "lnoc.lvl", 0x20u, &lnocAddr, &lnocWake);

    /* ---- WAKE order: XO -> MX -> CX -> MMCX -> LMX/LCX/EBI/DDR/LNOC -> VRM HPM -> active BCMs ---- */
    if ((mask & 0x04u) && hasXo) {
        /* Linux clk-rpmh.c DEFINE_CLK_RPMH_ARC(bi_tcxo, "xo.lvl", 0x3, 2): active = 3. */
        pushWake(xoAddr, 3u);
    }
    if (mask & 0x02u) {
        if (hasMx) pushWake(mxAddr, mxNom);
        if (hasCx) pushWake(cxAddr, cxNom);
    }
    if ((mask & 0x80u) && hasMmcx) {
        /* Only touch mmcx.lvl when bit 0x80 is explicitly requested (requires full MDSS GDSC collapse;
         * Display Level A keeps MDSS_GDSC + DSI0/1 PLLs alive at mmcx=0x38 MIN_SVS). */
        pushWake(mmcxAddr, c->mmcxCurHlvl ? c->mmcxCurHlvl : mmcxDark);
    }
    if (mask & 0x08u) {
        if (hasLmx) pushWake(lmxAddr, lmxWake);
        if (hasLcx) pushWake(lcxAddr, lcxWake);
        if (hasEbi) pushWake(ebiAddr, ebiWake);
    }
    if (mask & 0x100u) {
        if (hasDdr) pushWake(ddrAddr, ddrWake);
        if (hasLnoc) pushWake(lnocAddr, lnocWake);
    }
    if (mask & 0x200u) {
        static const char *const kPcieLdos[] = { "ldof1", "ldog3" };
        for (unsigned i = 0; i < 2u; ++i) {
            uint32_t v = 0u;
            if (Sm8750CmdDbVrm(&c->cmdDb, kPcieLdos[i], &v) == Sm8750RpmhOk && v)
                pushWake(v + 8u, 7u); /* HPM */
        }
    }
    if (mask & 0x400u) {
        static const char *const kWcnLdos[] = { "ldof2", "ldof3" };
        for (unsigned i = 0; i < 2u; ++i) {
            uint32_t v = 0u;
            if (Sm8750CmdDbVrm(&c->cmdDb, kWcnLdos[i], &v) == Sm8750RpmhOk && v)
                pushWake(v + 8u, 7u); /* HPM */
        }
    }
    if (mask & 0x800u) {
        static const char *const kWcnSmps[] = { "smpf5", "smpd4", "smpi7", "smpg3" };
        for (unsigned i = 0; i < 4u; ++i) {
            uint32_t v = 0u;
            if (Sm8750CmdDbVrm(&c->cmdDb, kWcnSmps[i], &v) == Sm8750RpmhOk && v)
                pushWake(v + 8u, 7u); /* HPM */
        }
    }
    if (mask & 0x01u) {
        static const struct { const char *name; uint32_t wakeData; } kWakeBcms[] = {
            { "SH0", 0x60004001u }, /* commit=1 valid=1 x=1 y=1 */
            { "MC0", 0x60004001u }, /* commit=1 valid=1 x=1 y=1 */
            { "CN0", Sm8750RpmhCn0On }, /* 0x60000001 */
            { "SN4", 0x60004001u }, /* commit=1 valid=1 x=1 y=1 */
            { "SH1", 0x60000001u }, /* commit=1 valid=1 x=0 y=1 */
        };
        for (unsigned i = 0; i < 5u; ++i) {
            Sm8750CmdDbEntry e = {};
            if (Sm8750CmdDbFind(&c->cmdDb, kWakeBcms[i].name, Sm8750CmdDbSlaveBcm, &e) == Sm8750RpmhOk)
                pushWake(e.addr, kWakeBcms[i].wakeData);
        }
    }

    /* ---- SLEEP order: BCMs -> VRM LPM/AUTO -> idle ARCs -> MXC -> DDR/LNOC/EBI/LCX/LMX -> CX -> MX -> XO ---- */
    if (mask & 0x01u) {
        static const char *const kSleepBcms[] = { "SN4", "SH1", "MM0", "MM1", "CN0", "ACV", "SH0", "MC0" };
        for (unsigned i = 0; i < 8u; ++i) {
            Sm8750CmdDbEntry e = {};
            if (Sm8750CmdDbFind(&c->cmdDb, kSleepBcms[i], Sm8750CmdDbSlaveBcm, &e) == Sm8750RpmhOk)
                pushSleep(e.addr, Sm8750BcmCommand(1, 0, 0u, 0u));
        }
    }
    if (mask & 0x100u) {
        static const char *const kExtraBcms[] = { "ALC", "CN1", "CE0" };
        for (unsigned i = 0; i < 3u; ++i) {
            Sm8750CmdDbEntry e = {};
            if (Sm8750CmdDbFind(&c->cmdDb, kExtraBcms[i], Sm8750CmdDbSlaveBcm, &e) == Sm8750RpmhOk)
                pushSleep(e.addr, Sm8750BcmCommand(1, 0, 0u, 0u));
        }
    }
    if (mask & 0x200u) {
        static const char *const kPcieLdos[] = { "ldof1", "ldog3" };
        for (unsigned i = 0; i < 2u; ++i) {
            uint32_t v = 0u;
            if (Sm8750CmdDbVrm(&c->cmdDb, kPcieLdos[i], &v) == Sm8750RpmhOk && v)
                pushSleep(v + 8u, 4u); /* LPM */
        }
    }
    if (mask & 0x400u) {
        static const char *const kWcnLdos[] = { "ldof2", "ldof3" };
        for (unsigned i = 0; i < 2u; ++i) {
            uint32_t v = 0u;
            if (Sm8750CmdDbVrm(&c->cmdDb, kWcnLdos[i], &v) == Sm8750RpmhOk && v)
                pushSleep(v + 8u, 4u); /* LPM */
        }
    }
    if (mask & 0x800u) {
        static const char *const kWcnSmps[] = { "smpf5", "smpd4", "smpi7", "smpg3" };
        for (unsigned i = 0; i < 4u; ++i) {
            uint32_t v = 0u;
            if (Sm8750CmdDbVrm(&c->cmdDb, kWcnSmps[i], &v) == Sm8750RpmhOk && v)
                pushSleep(v + 8u, 6u); /* AUTO */
        }
    }
    if (mask & 0x40u) {
        static const char *const kIdleArcs[] = { "gfx.lvl", "gmxc.lvl", "gbx.lvl", "nsp.lvl", "nsp2.lvl" };
        for (unsigned i = 0; i < 5u; ++i) {
            Sm8750CmdDbEntry e = {};
            if (Sm8750CmdDbFind(&c->cmdDb, kIdleArcs[i], Sm8750CmdDbSlaveArc, &e) == Sm8750RpmhOk)
                pushSleep(e.addr, 0u);
        }
    }
    if ((mask & 0x80u) && hasMmcx) {
        pushSleep(mmcxAddr, 0u);
    }
    if (mask & 0x02u) {
        if (hasMxc)  pushSleep(mxcAddr, 0u);
    }
    if (mask & 0x100u) {
        if (hasLnoc) pushSleep(lnocAddr, 0u);
        if (hasDdr)  pushSleep(ddrAddr, 0u);
    }
    if (mask & 0x08u) {
        if (hasEbi) pushSleep(ebiAddr, 0u);
        if (hasLcx) pushSleep(lcxAddr, 0u);
        if (hasLmx) pushSleep(lmxAddr, 0u);
    }
    if (mask & 0x02u) {
        if (hasCx) pushSleep(cxAddr, 0u);
        if (hasMx) pushSleep(mxAddr, 0u);
    }
    if ((mask & 0x04u) && hasXo) {
        pushSleep(xoAddr, 0u);
    }

    if (sn == 0u || wn == 0u || sn > 2u * ncmd || wn > 2u * ncmd) {
        printf("ELDEN-SLEEPTCS: invalid plan mask=0x%x sn=%u wn=%u ncmd=%u\n", mask, sn, wn, ncmd);
        return -22;
    }

    irisSleepTcsInhibitEnter();
    Sm8750RpmhIo rscIo = { &c->rsc, rpmhRd, rpmhWr, rpmhDelay };
    uint32_t waits = 0u;
    rc = Sm8750RpmhDrv2Acquire(&rscIo, 0x534c5054u /* 'SLPT' */, &waits);
    if (rc == 0) {
        /* Confirm ACTIVE TCS 0..2 are idle before touching SLEEP/WAKE TCS 3..6. */
        for (unsigned t = 0; t < 3u; ++t) {
            const uint32_t b = Sm8750RpmhTcsBase + t * Sm8750RpmhTcsStride;
            uint32_t ctrl = 0, en = 0, stat = 0;
            (void)c->rsc.rd32(b + oc, &ctrl);
            (void)c->rsc.rd32(b + oe, &en);
            (void)c->rsc.rd32(b + os, &stat);
            if (ctrl != 0u || en != 0u || stat != 1u) { rc = -16; break; }
        }
        /* Clear TCS 3..6 first (exact Linux tcs_invalidate). */
        for (unsigned t = 3u; !rc && t < 7u; ++t) {
            const uint32_t b = Sm8750RpmhTcsBase + t * Sm8750RpmhTcsStride;
            rc = rscWriteChecked(c->rsc, b + oc, 0u);
            if (!rc) rc = rscWriteChecked(c->rsc, b + oe, 0u);
            if (!rc) rc = rscWriteChecked(c->rsc, b + ow, 0u);
        }
        /* Program SLEEP_TCS (TCS 3, spill to TCS 4). */
        const uint32_t sleepMsgId = (mask & 0x20u) ? 0x00010108u : 0x00010008u;
        for (unsigned slot = 0; !rc && slot < 2u; ++slot) {
            const unsigned offIdx = slot * ncmd;
            if (offIdx >= sn) break;
            const unsigned cnt = (sn - offIdx > ncmd) ? ncmd : (sn - offIdx);
            const uint32_t b = Sm8750RpmhTcsBase + (3u + slot) * Sm8750RpmhTcsStride;
            for (unsigned i = 0; !rc && i < cnt; ++i) {
                const uint32_t a = b + om + i * st;
                rc = rscWriteChecked(c->rsc, a, sleepMsgId);
                if (!rc) rc = rscWriteChecked(c->rsc, a + 4u, sleepCmds[offIdx + i].addr);
                if (!rc) rc = rscWriteChecked(c->rsc, a + 8u, sleepCmds[offIdx + i].data);
            }
            if (!rc) rc = rscWriteChecked(c->rsc, b + ow, 0u);
            if (!rc) rc = rscWriteChecked(c->rsc, b + oc, 0u);
            if (!rc) rc = rscWriteChecked(c->rsc, b + oe, (1u << cnt) - 1u);
        }
        /* Program WAKE_TCS (TCS 5, spill to TCS 6). */
        for (unsigned slot = 0; !rc && slot < 2u; ++slot) {
            const unsigned offIdx = slot * ncmd;
            if (offIdx >= wn) break;
            const unsigned cnt = (wn - offIdx > ncmd) ? ncmd : (wn - offIdx);
            const uint32_t b = Sm8750RpmhTcsBase + (5u + slot) * Sm8750RpmhTcsStride;
            const uint32_t maskBits = (1u << cnt) - 1u;
            for (unsigned i = 0; !rc && i < cnt; ++i) {
                const uint32_t a = b + om + i * st;
                rc = rscWriteChecked(c->rsc, a, 0x00010108u); /* WRITE | RESP_REQ | 8 */
                if (!rc) rc = rscWriteChecked(c->rsc, a + 4u, wakeCmds[offIdx + i].addr);
                if (!rc) rc = rscWriteChecked(c->rsc, a + 8u, wakeCmds[offIdx + i].data);
            }
            if (!rc) rc = rscWriteChecked(c->rsc, b + ow, (mask & 0x10u) ? maskBits : 0u);
            if (!rc) rc = rscWriteChecked(c->rsc, b + oc, 0u);
            if (!rc) rc = rscWriteChecked(c->rsc, b + oe, maskBits);
        }
        if (rc != 0) {
            for (unsigned t = 3u; t < 7u; ++t) {
                const uint32_t b = Sm8750RpmhTcsBase + t * Sm8750RpmhTcsStride;
                (void)rscWriteChecked(c->rsc, b + oe, 0u);
            }
        }
        Sm8750RpmhDrv2Release();
    }
    irisSleepTcsInhibitExit();

    c->sleepTcsLastRc = rc;
    if (rc == 0) {
        __atomic_store_n(&c->sleepTcsArmed, 1u, __ATOMIC_RELEASE);
        c->sleepTcsCurMask = mask;
        c->sleepTcsArmCount++;
    } else {
        __atomic_store_n(&c->sleepTcsArmed, 0u, __ATOMIC_RELEASE);
        c->sleepTcsCurMask = 0u;
    }
    printf("ELDEN-SLEEPTCS: armed mask=0x%x rc=%d sleep=%u wake=%u waits=%u xo=0x%x mx=0x%x(%u) cx=0x%x(%u) mmcx=0x%x(%u)\n",
           mask, rc, sn, wn, waits, xoAddr, mxAddr, mxNom, cxAddr, cxNom, mmcxAddr,
           c->mmcxCurHlvl ? c->mmcxCurHlvl : mmcxDark);
    return rc;
}

static void irisDumpCmdDb(const Sm8750CmdDb *db, const char *filter)
{
    if (!db || db->bytes != Sm8750CmdDbBytes) {
        printf("ELDEN-CMDDB: unavailable\n");
        return;
    }
    const bool wantArc = (!filter || !filter[0] || !strcmp(filter, "all") || !strcmp(filter, "arc"));
    const bool wantBcm = (!filter || !filter[0] || !strcmp(filter, "all") || !strcmp(filter, "bcm"));
    const bool wantVrm = (!filter || !filter[0] || !strcmp(filter, "all") || !strcmp(filter, "vrm"));
    printf("ELDEN-CMDDB: ver=0x%08x magic=0x%08x\n", cmddbLe32(db->snapshot), cmddbLe32(db->snapshot + 4));
    for (unsigned s = 0; s < Sm8750CmdDbSlaves; ++s) {
        const uint8_t *h = db->snapshot + 8u + 16u * s;
        const uint32_t slv = cmddbLe16(h);
        if (!slv) break;
        const uint32_t tbl = Sm8750CmdDbDataOffset + cmddbLe16(h + 2);
        const uint32_t dat = Sm8750CmdDbDataOffset + cmddbLe16(h + 4);
        const uint32_t cnt = cmddbLe16(h + 6);
        printf("ELDEN-CMDDB: slave=%u entries=%u\n", slv, cnt);
        if (tbl > db->bytes || cnt > (db->bytes - tbl) / Sm8750CmdDbEntryBytes || dat > db->bytes) continue;
        if (slv == Sm8750CmdDbSlaveVrm && wantVrm) {
            char line[160];
            size_t pos = 0;
            unsigned inLine = 0;
            for (uint32_t n = 0; n < cnt; ++n) {
                const uint8_t *e = db->snapshot + tbl + Sm8750CmdDbEntryBytes * n;
                char nm[9] = {};
                memcpy(nm, e, 8);
                const uint32_t addr = cmddbLe32(e + 16);
                pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "%s%-8s=0x%05x",
                                        inLine ? " " : "", nm, addr);
                inLine++;
                if (inLine == 4u || n + 1u == cnt) {
                    printf("ELDEN-CMDDB: VRM %s\n", line);
                    pos = 0; inLine = 0;
                }
            }
            continue;
        }
        for (uint32_t n = 0; n < cnt; ++n) {
            const uint8_t *e = db->snapshot + tbl + Sm8750CmdDbEntryBytes * n;
            char nm[9] = {};
            memcpy(nm, e, 8);
            const uint32_t addr = cmddbLe32(e + 16);
            const uint32_t auxLen = cmddbLe16(e + 20);
            const uint32_t auxOff = dat + cmddbLe16(e + 22);
            if (slv == Sm8750CmdDbSlaveArc && wantArc) {
                char lvls[128] = {};
                size_t p = 0;
                const uint32_t n16 = (auxOff <= db->bytes && auxLen <= db->bytes - auxOff) ? (auxLen / 2u) : 0u;
                for (uint32_t k = 0; k < n16 && k < 16u; ++k) {
                    const uint32_t v = cmddbLe16(db->snapshot + auxOff + 2u * k);
                    if (k > 0u && v == 0u && cmddbLe16(db->snapshot + auxOff + 2u * (k - 1u)) != 0u) break;
                    p += (size_t)snprintf(lvls + p, sizeof(lvls) - p, "%s0x%x", k ? "," : "", v);
                }
                printf("ELDEN-CMDDB: ARC %-8s addr=0x%06x aux=%u [%s]\n", nm, addr, auxLen, lvls);
            } else if (slv == Sm8750CmdDbSlaveBcm && wantBcm) {
                uint32_t unit = 0u, w = 0u, vcd = 0u;
                if (auxLen >= 8u && auxOff <= db->bytes && auxLen <= db->bytes - auxOff) {
                    unit = cmddbLe32(db->snapshot + auxOff);
                    w = cmddbLe16(db->snapshot + auxOff + 4u);
                    vcd = db->snapshot[auxOff + 6u];
                }
                printf("ELDEN-CMDDB: BCM %-8s addr=0x%06x aux=%u unit=%u w=%u vcd=%u\n",
                       nm, addr, auxLen, unit, w, vcd);
            }
        }
    }
    printf("ELDEN-CMDDB: end\n");
}

} // namespace

static unsigned parseU32Simple(const char *s, unsigned fallback);

extern "C" void elden_iris_set_screen_off(int off)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if (!c || reinterpret_cast<uintptr_t>(c) <= 1u) return;
    __atomic_store_n(&c->screenOff, off ? 1u : 0u, __ATOMIC_RELEASE);
    if (off) {
        c->sleepTcsScreenOffAtUs = nowUs();
        thread_wakeup((event_t)&c->wakeToken);
    } else if (__atomic_load_n(&c->sleepTcsArmed, __ATOMIC_ACQUIRE) != 0u && c->pwrLock) {
        IOLockLock(c->pwrLock);
        if (__atomic_load_n(&c->sleepTcsArmed, __ATOMIC_ACQUIRE) != 0u)
            (void)irisDisarmSleepTcsLocked(c);
        IOLockUnlock(c->pwrLock);
    }
}

extern "C" void elden_sleeptcs_command(const char *args)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if (!c || reinterpret_cast<uintptr_t>(c) <= 1u || !c->pwrLock) {
        printf("ELDEN-SLEEPTCS: not ready\n");
        return;
    }
    const char *a = (args && args[0]) ? args : "status";
    while (*a == ' ') a++;
    if (!strncmp(a, "cmddb", 5) && (a[5] == 0 || a[5] == ' ')) {
        const char *f = a[5] ? a + 6 : "all";
        while (*f == ' ') f++;
        irisDumpCmdDb(&c->cmdDb, f);
        return;
    }
    if (!strncmp(a, "arm ", 4)) {
        const uint32_t m = parseU32Simple(a + 4, 0x07u);
        IOLockLock(c->pwrLock);
        (void)irisProgramSleepTcsLocked(c, m);
        IOLockUnlock(c->pwrLock);
        return;
    }
    if (!strcmp(a, "disarm")) {
        IOLockLock(c->pwrLock);
        (void)irisDisarmSleepTcsLocked(c);
        IOLockUnlock(c->pwrLock);
        return;
    }
    if (!strncmp(a, "auto ", 5)) {
        const uint32_t m = parseU32Simple(a + 5, 0u);
        IOLockLock(c->pwrLock);
        c->sleepTcsAutoMask = m;
        if (m == 0u && __atomic_load_n(&c->sleepTcsArmed, __ATOMIC_ACQUIRE) != 0u)
            (void)irisDisarmSleepTcsLocked(c);
        IOLockUnlock(c->pwrLock);
        printf("ELDEN-SLEEPTCS: auto=0x%x\n", m);
        return;
    }
    printf("ELDEN-SLEEPTCS: armed=%u cur=0x%x auto=0x%x arms=%u disarms=%u last_rc=%d scrOff=%u\n",
           __atomic_load_n(&c->sleepTcsArmed, __ATOMIC_ACQUIRE),
           c->sleepTcsCurMask, c->sleepTcsAutoMask,
           c->sleepTcsArmCount, c->sleepTcsDisarmCount, c->sleepTcsLastRc,
           __atomic_load_n(&c->screenOff, __ATOMIC_ACQUIRE));
}

static unsigned parseU32Simple(const char *s, unsigned fallback)
{
    if (!s || !s[0]) return fallback;
    while (*s == ' ') s++;
    unsigned base = 10u;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16u; s += 2; }
    unsigned v = 0u;
    bool any = false;
    while (*s) {
        unsigned d = 99u;
        if (*s >= '0' && *s <= '9') d = (unsigned)(*s - '0');
        else if (base == 16u && *s >= 'a' && *s <= 'f') d = 10u + (unsigned)(*s - 'a');
        else if (base == 16u && *s >= 'A' && *s <= 'F') d = 10u + (unsigned)(*s - 'A');
        else break;
        v = v * base + d;
        any = true;
        s++;
    }
    return any ? v : fallback;
}

extern "C" void elden_iris_pm_command(const char *args)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if (!c || reinterpret_cast<uintptr_t>(c) <= 1u) {
        printf("ELDEN-IRIS-PM: not ready\n");
        return;
    }
    const char *a = (args && args[0]) ? args : "status";
    while (*a == ' ') a++;
    if (!strcmp(a, "status")) {
        uint32_t mvs0 = 0, mvs0c = 0, pllOp = 0;
        (void)c->videocc.rd32(IRIS_VCC_MVS0_CFG_GDSCR, &mvs0);
        (void)c->videocc.rd32(IRIS_VCC_MVS0C_CFG_GDSCR, &mvs0c);
        (void)c->videocc.rd32(IRIS_VCC_PLL0_OPMODE, &pllOp);
        const uint64_t spiCnt = armcpu_spi_count ? armcpu_spi_count(ELDEN_IRIS_GIC_INTID) : (uint64_t)c->irqCount;
        printf("ELDEN-IRIS-PM: powered=%u ss3i=%u active=%d pm=%u mask=0x%x susp=%u res=%u spi206=%llu mvs0_cfg=0x%x mvs0c_cfg=0x%x pll0=0x%x mm0=%u(m=0x%x) mm1=%u mxc=%u mmcx=%u(d=0x%x/i=0x%x/c=0x%x)\n",
               __atomic_load_n(&c->powered, __ATOMIC_ACQUIRE),
               (unsigned)__atomic_load_n(&c->ss3InhibitHeld, __ATOMIC_ACQUIRE),
               elden_iris_is_active(),
               c->pmEnabled, c->pmMask,
               c->suspendCount, c->resumeCount, (unsigned long long)spiCnt,
               mvs0, mvs0c, pllOp, c->mm0CurOn, c->mm0ClientMask, c->mm1CurOn,
               c->mxcCurHlvl, c->mmcxCurHlvl,
               c->mmcxDispVlvl, c->mmcxIrisVlvl, c->mmcxCamVlvl);
        static const char *const bcms[] = { "MM1", "MM0", "SH0", "MC0", "CN0", "ACV", "SN4", "SH1" };
        for (unsigned i = 0; i < 8u; ++i) {
            uint32_t addr = 0, unit = 0; uint16_t w = 0; uint8_t vcd = 0;
            int rc = Sm8750CmdDbBcm(&c->cmdDb, bcms[i], &addr, &unit, &w, &vcd);
            printf("ELDEN-IRIS-PM: bcm %-3s rc=%d addr=0x%x unit=%u width=%u vcd=%u\n",
                   bcms[i], rc, addr, unit, w, vcd);
        }
        return;
    }
    if (!strncmp(a, "suspend", 7)) {
        const uint32_t mask = (a[7] == ' ') ? parseU32Simple(a + 8, c->pmMask) : c->pmMask;
        IOLockLock(c->pwrLock);
        int rc = irisRuntimeSuspendLocked(c, mask);
        IOLockUnlock(c->pwrLock);
        printf("ELDEN-IRIS-PM: cmd suspend mask=0x%x rc=%d\n", mask, rc);
        return;
    }
    if (!strcmp(a, "resume")) {
        IOLockLock(c->pwrLock);
        int rc = irisRuntimeResumeLocked(c);
        IOLockUnlock(c->pwrLock);
        printf("ELDEN-IRIS-PM: cmd resume rc=%d\n", rc);
        return;
    }
    if (!strncmp(a, "mm1 ", 4)) {
        const unsigned on = parseU32Simple(a + 4, 1u);
        IOLockLock(c->pwrLock);
        int rc = irisVoteRpmhPowerMask(c, on != 0u, 0x04u);
        IOLockUnlock(c->pwrLock);
        printf("ELDEN-IRIS-PM: cmd mm1=%u rc=%d\n", on ? 1u : 0u, rc);
        return;
    }
    if (!strncmp(a, "mmcx ", 5)) {
        const unsigned hlvl = parseU32Simple(a + 5, c->mmcxActiveHlvl);
        IOLockLock(c->pwrLock);
        Sm8750RpmhIo rscIo = { &c->rsc, rpmhRd, rpmhWr, rpmhDelay };
        Sm8750RpmhResult res = {};
        const Sm8750RpmhCmd cmd[1] = { { c->mmcxAddr, hlvl } };
        int rc = Sm8750RpmhWriteActive(&rscIo, cmd, 1u, 0x1u, &res);
        if (rc == 0) c->mmcxCurHlvl = hlvl;
        IOLockUnlock(c->pwrLock);
        printf("ELDEN-IRIS-PM: cmd mmcx=%u rc=%d\n", hlvl, rc);
        return;
    }
    if (!strncmp(a, "mxc ", 4)) {
        const unsigned hlvl = parseU32Simple(a + 4, c->mxcActiveHlvl);
        IOLockLock(c->pwrLock);
        Sm8750RpmhIo rscIo = { &c->rsc, rpmhRd, rpmhWr, rpmhDelay };
        Sm8750RpmhResult res = {};
        const Sm8750RpmhCmd cmd[1] = { { c->mxcAddr, hlvl } };
        int rc = Sm8750RpmhWriteActive(&rscIo, cmd, 1u, 0x1u, &res);
        if (rc == 0) c->mxcCurHlvl = hlvl;
        IOLockUnlock(c->pwrLock);
        printf("ELDEN-IRIS-PM: cmd mxc=%u rc=%d\n", hlvl, rc);
        return;
    }
    if (!strncmp(a, "auto ", 5)) {
        c->pmEnabled = (parseU32Simple(a + 5, 0u) != 0u) ? 1u : 0u;
        printf("ELDEN-IRIS-PM: auto=%u\n", c->pmEnabled);
        return;
    }
    printf("ELDEN-IRIS-PM: cmds: status | suspend [mask] | resume | mm1 <0|1> | mmcx <hlvl> | mxc <hlvl> | auto <0|1>\n");
}

static bool irisDimsValid(uint32_t w, uint32_t h)
{
    return elden_iris_dims_valid(w, h) != 0;
}

extern "C" int elden_iris_dec_open(uint32_t codec_fourcc, uint32_t width, uint32_t height,
                                   const uint8_t *extradata, uint32_t extradata_len, uint8_t nal_len_size,
                                   const EldenIrisDecodeCallbacks *cbs, void *cb_ctx,
                                   EldenIrisDecSession **out_sess)
{
    if (!out_sess || !cbs || !cbs->alloc_output || !cbs->emit_frame || !cbs->discard_outputs)
        return -22;
    *out_sess = nullptr;
    if (!elden_iris_decode_ready()) return -19;
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);

    uint32_t hfiCodec = 0u;
    if (codec_fourcc == kVtpvAvcFourCC) hfiCodec = IRIS_HFI_CODEC_DEC_AVC;
    else if (codec_fourcc == kVtpvHevcFourCC) hfiCodec = IRIS_HFI_CODEC_DEC_HEVC;
    else if (codec_fourcc == kVtpvVp9FourCC) hfiCodec = IRIS_HFI_CODEC_DEC_VP9;
    else if (codec_fourcc == kVtpvAv1FourCC) hfiCodec = IRIS_HFI_CODEC_DEC_AV1;
    else return -95;

    if (!irisDimsValid(width, height)) return -22;
    if (nal_len_size == 0u || nal_len_size > 4u) nal_len_size = 4u;

    auto *s = static_cast<EldenIrisDecSession *>(IOMallocData(sizeof(EldenIrisDecSession)));
    if (!s) return -12;
    memset(s, 0, sizeof(*s));
    s->ctx = c;
    s->hfiCodec = hfiCodec;
    s->initW = width;
    s->initH = height;
    s->dispW = width;
    s->dispH = height;
    s->fwMinCount = 4u;
    s->nalLenSize = nal_len_size;
    s->needExtradata = true;
    s->cbs = *cbs;
    s->cbCtx = cb_ctx;
    s->lock = IOLockAlloc();
    if (!s->lock) { IOFreeData(s, sizeof(*s)); return -12; }

    if (extradata && extradata_len > 0u && extradata_len <= 65536u) {
        s->extradata = static_cast<uint8_t *>(IOMallocData(extradata_len));
        if (s->extradata) {
            memcpy(s->extradata, extradata, extradata_len);
            s->extradataLen = extradata_len;
            s->extradataCap = extradata_len;
        }
    }

    /* Wake Iris VPU35 if runtime-suspended and hold activeOpens guard until registered. */
    if (irisEnsurePoweredForOpen(c) != 0) {
        if (s->extradata) IOFreeData(s->extradata, s->extradataCap);
        IOLockFree(s->lock);
        IOFreeData(s, sizeof(*s));
        return -5;
    }

    /* Register session in global table */
    IOLockLock(c->sessTblLock);
    int slot = -1;
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (!c->sessions[i]) { slot = (int)i; break; }
    }
    if (slot < 0) {
        IOLockUnlock(c->sessTblLock);
        irisFinishOpenGuard(c, false);
        if (s->extradata) IOFreeData(s->extradata, s->extradataCap);
        IOLockFree(s->lock);
        IOFreeData(s, sizeof(*s));
        return -28;
    }
    s->sessionId = c->nextSessionId++;
    if (!s->sessionId) s->sessionId = c->nextSessionId++;
    c->sessions[slot] = s;
    __atomic_fetch_add(&c->activeSessions, 1u, __ATOMIC_ACQ_REL);
    IOLockUnlock(c->sessTblLock);
    irisFinishOpenGuard(c, true);

    /* Allocate 8 input bitstream DMA slots (512 KiB each for <=1080p = 4 MiB total, 1 MiB for >1080p;
     * grows dynamically if an individual IDR exceeds slot size). */
    const uint32_t inSlotBytes = (width > 1920u || height > 1088u) ? (1u << 20) : (512u << 10);
    int rc = 0;
    for (uint32_t i = 0; !rc && i < kNumInSlots; ++i)
        rc = irisAllocIntBuf(c, inSlotBytes, &s->inSlots[i].dma);

    /* Open HFI session */
    if (!rc) rc = irisSendSessOpen(c, s->sessionId);
    if (!rc && (!waitFlag(s, &s->openDone, 1000u) || !s->openOk)) rc = -5;
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_CODEC, IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_U32_ENUM, hfiCodec);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_DEC_DEFAULT_HEADER, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 0u);

    /* Set initial PORT_BITSTREAM input properties.
     * Use Linux DEFAULT 320x240 (or 128x128 if stream is 320x240/320x256) so firmware ALWAYS sees
     * a mismatch against real SPS/VPS/SeqHdr dimensions and reliably fires HFI_CMD_SETTINGS_CHANGE (PSC)! */
    const uint32_t align = (hfiCodec == IRIS_HFI_CODEC_DEC_HEVC) ? 32u : 16u;
    const uint32_t aw = (width + align - 1u) & ~(align - 1u);
    const uint32_t ah = (height + align - 1u) & ~(align - 1u);
    const bool isProbeRes = (aw == 320u && (ah == 240u || ah == 256u));
    const uint32_t probeW = isProbeRes ? 128u : 320u;
    const uint32_t probeH = isProbeRes ? 128u : ((hfiCodec == IRIS_HFI_CODEC_DEC_HEVC) ? 256u : 240u);
    const uint32_t resPacked = (probeW << 16) | probeH;
    const uint32_t cropRB = 0u;
    uint32_t prof = 4u, lvl = 18u, tier = 1u, initFwMin = 4u;
    if (hfiCodec == IRIS_HFI_CODEC_DEC_HEVC) {
        prof = 0u; lvl = 11u; tier = 1u; initFwMin = 4u;
    } else if (hfiCodec == IRIS_HFI_CODEC_DEC_VP9) {
        prof = 0u; lvl = 11u; tier = 0u; initFwMin = 9u;
    } else if (hfiCodec == IRIS_HFI_CODEC_DEC_AV1) {
        prof = 0u; lvl = 17u; tier = 0u; initFwMin = 4u;
    }
    const uint32_t colorInfo = (5u << 26); /* unspecified */

    s->subcr.bitstream_resolution = resPacked;
    s->subcr.crop_offsets[0] = 0u;
    s->subcr.crop_offsets[1] = cropRB;
    s->subcr.bit_depth = IRIS_HFI_BIT_DEPTH_8;
    s->subcr.coded_frames = IRIS_HFI_CODED_PROGRESSIVE;
    s->subcr.fw_min_count = initFwMin;
    s->subcr.pic_order_cnt = 0u;
    s->subcr.profile = prof;
    s->subcr.level = lvl;
    s->subcr.tier = tier;
    s->subcr.color_info = colorInfo;
    s->subcr.film_grain = 0u;
    s->subcr.super_block = 0u;

    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_BITSTREAM_RES, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, resPacked);
    if (!rc) rc = irisSendPropU64(c, s->sessionId, IRIS_HFI_PROP_CROP_OFFSETS, IRIS_HFI_PORT_BITSTREAM, 0u, cropRB);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_BIT_DEPTH, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, IRIS_HFI_BIT_DEPTH_8);
    if (!rc && hfiCodec == IRIS_HFI_CODEC_DEC_AVC)
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_CODED_FRAMES, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, IRIS_HFI_CODED_PROGRESSIVE);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_BUF_FW_MIN_OUT_CNT, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, initFwMin);
    if (!rc && hfiCodec == IRIS_HFI_CODEC_DEC_AVC)
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_PIC_ORDER_CNT_TYPE, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 0u);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_PROFILE, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32_ENUM, prof);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_LEVEL, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32_ENUM, lvl);
    if (!rc && (hfiCodec == IRIS_HFI_CODEC_DEC_HEVC || hfiCodec == IRIS_HFI_CODEC_DEC_AV1))
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_TIER, IRIS_HFI_PORT_BITSTREAM,
                             (hfiCodec == IRIS_HFI_CODEC_DEC_AV1) ? IRIS_HFI_PAYLOAD_U32 : IRIS_HFI_PAYLOAD_U32_ENUM, tier);
    if (!rc && hfiCodec == IRIS_HFI_CODEC_DEC_AV1) {
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_AV1_DRAP_CONFIG, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 0u);
        if (!rc)
            rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_AV1_OP_POINT, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 0u);
    }
    if (!rc && hfiCodec != IRIS_HFI_CODEC_DEC_VP9)
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_SIGNAL_COLOR_INFO, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_32_PACKED, colorInfo);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_BUF_HOST_MAX_COUNT, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 64u);
    if (!rc) rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_DEC_START_RAP, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 1u);
    /* Enable DECODE_ORDER_OUTPUT on PORT_BITSTREAM before PORT_BITSTREAM START so synchronous
     * VideoToolbox decode emits frame #1 immediately without waiting for display reordering. */
    if (!rc)
        rc = irisSendPropU32(c, s->sessionId, IRIS_HFI_PROP_DECODE_ORDER_OUTPUT, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_U32, 1u);

    /* Allocate & queue PERSIST + initial probe-sized (320x240/320x256) input internal buffers +
     * STAGE/PIPE, matching Linux iris_vdec_streamon_input; handleFirstPsc unconditionally releases
     * and re-queues them at the stream's true (codedW, codedH, fwMin). */
    if (!rc) rc = ensureInputInternalBufs(s, probeW, probeH, initFwMin);

    /* Subscribe PSC + NO_OUTPUT on PORT_BITSTREAM and START input port */
    if (!rc) rc = irisSendSubscribePsc(c, s->sessionId, hfiCodec, IRIS_HFI_PORT_BITSTREAM);
    if (!rc) rc = irisSendSubscribeProp(c, s->sessionId, hfiCodec, IRIS_HFI_PORT_BITSTREAM);
    if (!rc) {
        rc = irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_START,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                             IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
    }
    if (!rc && !waitFlag(s, &s->startInDone, 1000u)) rc = -60;
    if (!rc) s->inputStarted = true;

    /* Launch dedicated per-session worker thread for PSC & frame emission */
    if (!rc) {
        thread_t wthr = THREAD_NULL;
        kern_return_t kr = kernel_thread_start(irisSessionWorker, s, &wthr);
        if (kr == KERN_SUCCESS && wthr != THREAD_NULL) {
            thread_deallocate(wthr);
        } else {
            s->workerExited = true;
            rc = -12;
        }
    } else {
        s->workerExited = true;
    }

    if (rc != 0) {
        printf("ELDEN-IRIS: dec_open fail sid=%u codec=%u %ux%u rc=%d\n",
               s->sessionId, hfiCodec, width, height, rc);
        irisDumpHwState(c, "dec_open_fail");
        elden_iris_dec_close(s);
        return rc;
    }

    const char *codecName = "AVC";
    if (hfiCodec == IRIS_HFI_CODEC_DEC_HEVC) codecName = "HEVC";
    else if (hfiCodec == IRIS_HFI_CODEC_DEC_VP9) codecName = "VP9";
    else if (hfiCodec == IRIS_HFI_CODEC_DEC_AV1) codecName = "AV1";
    printf("ELDEN-IRIS: dec_open OK sid=%u codec=%s %ux%u extra=%uB nalSz=%u\n",
           s->sessionId, codecName,
           width, height, s->extradataLen, s->nalLenSize);
    *out_sess = s;
    return 0;
}

extern "C" int elden_iris_dec_update_extradata(EldenIrisDecSession *s,
                                               const uint8_t *extradata, uint32_t extradata_len,
                                               uint8_t nal_len_size)
{
    if (!s || !extradata || !extradata_len || extradata_len > 65536u) return -22;
    uint8_t *nb = static_cast<uint8_t *>(IOMallocData(extradata_len));
    if (!nb) return -12;
    memcpy(nb, extradata, extradata_len);
    IOLockLock(s->lock);
    uint8_t *old = s->extradata;
    uint32_t oldCap = s->extradataCap;
    s->extradata = nb;
    s->extradataLen = extradata_len;
    s->extradataCap = extradata_len;
    if (nal_len_size >= 1u && nal_len_size <= 4u) s->nalLenSize = nal_len_size;
    s->needExtradata = true;
    IOLockUnlock(s->lock);
    if (old) IOFreeData(old, oldCap);
    return 0;
}

extern "C" int elden_iris_dec_decode(EldenIrisDecSession *s, uint64_t frame_id, uint32_t decode_flags,
                                     const uint8_t *avcc_data, uint32_t avcc_len, uint32_t *out_info_flags)
{
    if (out_info_flags) *out_info_flags = 0u;
    if (!s || !avcc_data || !avcc_len) return -22;
    if (!elden_iris_decode_ready()) return -19;

    /* NEVER block inside sel3! Try to grab a free DMA slot immediately (only if overflow FIFO
     * is empty so strict decode order is preserved). Otherwise enqueue into pendingBs FIFO and
     * let irisSessionWorker submit as slots free up! */
    int slotIdx = -1;
    IOLockLock(s->lock);
    s->lastDecodeFlags = decode_flags;
    const bool fail = s->failed || s->closing;
    const bool forceExtra = s->needExtradata;
    if (!fail && !s->pendingBsHead && !s->draining) {
        for (uint32_t i = 0; i < kNumInSlots; ++i) {
            if (!s->inSlots[i].inUse) {
                s->inSlots[i].inUse = true;
                slotIdx = (int)i;
                break;
            }
        }
    }
    const uint32_t curPending = s->pendingBsCount;
    const uint32_t extraLenSnap = s->extradataLen;
    if (!fail && forceExtra) s->needExtradata = false;
    IOLockUnlock(s->lock);
    if (fail) return -5;

    const uint32_t worstNeed = avcc_len + extraLenSnap + 4096u;
    if (worstNeed > (8u << 20)) {
        if (slotIdx >= 0) {
            IOLockLock(s->lock); s->inSlots[slotIdx].inUse = false; IOLockUnlock(s->lock);
        }
        return -27;
    }

    int isIdr = 0;
    uint32_t annexLen = 0u;
    if (slotIdx >= 0) {
        IrisInSlot &in = s->inSlots[slotIdx];
        if (worstNeed > in.dma.allocBytes) {
            irisFreeIntBuf(s->ctx, &in.dma);
            if (irisAllocIntBuf(s->ctx, (worstNeed + 65535u) & ~65535u, &in.dma) != 0) {
                IOLockLock(s->lock); in.inUse = false; IOLockUnlock(s->lock);
                return -12;
            }
        }
        annexLen = elden_iris_nalu_to_annexb(
            s->hfiCodec, s->nalLenSize, avcc_data, avcc_len,
            s->extradata, s->extradataLen, forceExtra ? 1 : 0, 1,
            in.dma.va, in.dma.allocBytes, &isIdr);
        if (!annexLen) {
            IOLockLock(s->lock); in.inUse = false; IOLockUnlock(s->lock);
            return -22;
        }
        dcacheCleanRange(in.dma.va, annexLen);

        IrisHfiBuffer hb;
        memset(&hb, 0, sizeof(hb));
        hb.type = IRIS_HFI_BUF_BITSTREAM;
        hb.index = (uint32_t)slotIdx;
        hb.base_address = in.dma.iova;
        hb.buffer_size = (in.dma.allocBytes + 255u) & ~255u;
        hb.data_size = annexLen;
        hb.timestamp = frame_id;
        hb.flags = IRIS_HFI_BUF_HOST_CB_NON_SECURE;
        int rc = irisSendBuffer(s->ctx, s->sessionId, IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_HOST_INTR_REQ, &hb);
        if (rc != 0) {
            IOLockLock(s->lock); in.inUse = false; IOLockUnlock(s->lock);
            return rc;
        }
    } else {
        if (curPending >= kMaxPendingBs) return -28;
        const uint32_t nodeBytes = (uint32_t)sizeof(PendingBsNode) + worstNeed;
        auto *node = static_cast<PendingBsNode *>(IOMallocData(nodeBytes));
        if (!node) return -12;
        node->next = nullptr;
        node->frameId = frame_id;
        node->allocBytes = nodeBytes;
        annexLen = elden_iris_nalu_to_annexb(
            s->hfiCodec, s->nalLenSize, avcc_data, avcc_len,
            s->extradata, s->extradataLen, forceExtra ? 1 : 0, 1,
            node->data, worstNeed, &isIdr);
        if (!annexLen) {
            IOFreeData(node, nodeBytes);
            return -22;
        }
        node->annexLen = annexLen;
        IOLockLock(s->lock);
        if (s->failed || s->closing) {
            IOLockUnlock(s->lock);
            IOFreeData(node, nodeBytes);
            return -5;
        }
        if (s->pendingBsTail) s->pendingBsTail->next = node;
        else s->pendingBsHead = node;
        s->pendingBsTail = node;
        s->pendingBsCount++;
        thread_wakeup((event_t)&s->workerEv);
        IOLockUnlock(s->lock);
    }

    IOLockLock(s->lock);
    s->framesSubmitted++;
    const uint64_t subCount = s->framesSubmitted;
    const bool failedNow = s->failed;
    IOLockUnlock(s->lock);

    if (subCount <= 4u) {
        printf("ELDEN-IRIS: sid=%u queued BITSTREAM #%llu frameId=%llu dflags=0x%x avcc=%u annex=%u idr=%d q=%u\n",
               s->sessionId, (unsigned long long)subCount, (unsigned long long)frame_id,
               decode_flags, avcc_len, annexLen, isIdr, (slotIdx < 0) ? 1u : 0u);
        if (s->hfiCodec == IRIS_HFI_CODEC_DEC_AVC && subCount == 1u && slotIdx >= 0) {
            const uint8_t *p = s->inSlots[slotIdx].dma.va;
            const uint32_t n = (annexLen < 48u) ? annexLen : 48u;
            char hex[148];
            uint32_t o = 0u;
            for (uint32_t k = 0; k < n && o + 3u < sizeof(hex); ++k)
                o += (uint32_t)snprintf(hex + o, sizeof(hex) - o, "%02x%s", p[k], (k + 1u < n) ? " " : "");
            printf("ELDEN-IRIS: sid=%u AVC#1 hdr(%uB): %s\n", s->sessionId, n, hex);
        }
    }

    if (out_info_flags) *out_info_flags = (decode_flags & 1u) ? 1u : 0u;
    return failedNow ? -5 : 0;
}

extern "C" int elden_iris_dec_drain(EldenIrisDecSession *s, uint64_t reply_id)
{
    if (!s || !elden_iris_decode_ready()) return 1;
    IOLockLock(s->lock);
    if (!s->inputStarted || s->failed || s->closing || s->framesSubmitted == 0u) {
        IOLockUnlock(s->lock);
        return 1; /* Nothing to drain: never send HFI_CMD_DRAIN to an empty session! */
    }
    bool anyOutputPending = (s->pendingBsCount > 0u) || s->draining || s->pscPending || s->opscPending;
    for (uint32_t i = 0u; !anyOutputPending && i < s->numOutSlots; ++i)
        if (s->outSlots[i].readyToEmit) anyOutputPending = true;
    if (!anyOutputPending && s->framesEmitted >= s->framesSubmitted) {
        IOLockUnlock(s->lock);
        return 1; /* All submitted frames already emitted: skip redundant HFI_CMD_DRAIN/RESUME! */
    }
    if (s->drainReplyCount >= EldenIrisDecSession::kMaxDrainReplies) {
        IOLockUnlock(s->lock);
        return 1;
    }
    s->drainReplyIds[s->drainReplyCount++] = reply_id;
    if (!s->drainReqPending) {
        const uint64_t now = nowUs();
        s->drainReqPending = true;
        s->drainGraceDeadline = now + 80000ULL;
        s->drainDeadline = now + 500000ULL;
    }
    thread_wakeup((event_t)&s->workerEv);
    IOLockUnlock(s->lock);
    return 0; /* Deferred: irisSessionWorker will call cbs.drain_done() after drain + 'Demt'. */
}

extern "C" void elden_iris_dec_close(EldenIrisDecSession *s)
{
    if (!s) return;
    IrisCtx *c = s->ctx;

    IOLockLock(s->lock);
    s->closing = true;
    thread_wakeup((event_t)&s->workerEv);
    thread_wakeup((event_t)&s->waitEv);
    IOLockUnlock(s->lock);

    /* The worker may sit in a guest round-trip ('Dbuf'/'Demt', 2 s deadline each) that the guest
     * cannot answer while it is blocked in this very close ('dinv'/'Dsta'). Abort those waits, then
     * wait for the worker to exit before touching any slot: tearing down beside a live worker let it
     * flush a zero-copy surface whose wiring the teardown had already completed (root-362 panic
     * "IOGMD: not wired for the IODMACommand" in irisSessionWorker -> flushMemDescDcache) and,
     * after IOFreeData(s), run on freed session memory. */
    if (s->cbs.abort_waits) s->cbs.abort_waits(s->cbCtx);

    IOLockLock(s->lock);
    const uint64_t wStart = nowUs();
    uint64_t wNextLog = wStart + 2000000ULL;
    while (!s->workerExited) {
        const uint64_t wNow = nowUs();
        if (wNow >= wStart + 30000000ULL) break;
        if (wNow >= wNextLog) {
            printf("ELDEN-IRIS: dec_close sid=%u waiting for worker %llu ms\n",
                   s->sessionId, (unsigned long long)((wNow - wStart) / 1000ULL));
            wNextLog = wNow + 2000000ULL;
        }
        assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
        IOLockUnlock(s->lock);
        thread_block(THREAD_CONTINUE_NULL);
        IOLockLock(s->lock);
    }
    if (!s->workerExited) {
        /* Never race a live worker: leak the session (its slots stay wired and mapped) instead. */
        IOLockUnlock(s->lock);
        printf("ELDEN-IRIS: dec_close sid=%u worker did not exit in 30 s; session leaked\n", s->sessionId);
        return;
    }
    const uint64_t wMs = (nowUs() - wStart) / 1000ULL;
    if (wMs >= 100u)
        printf("ELDEN-IRIS: dec_close sid=%u worker exit took %llu ms\n", s->sessionId, (unsigned long long)wMs);
    const bool hadOut = s->outputStarted || s->rawStartSent;
    const bool hadIn  = s->inputStarted;
    IOLockUnlock(s->lock);

    /* Always STOP + CLOSE the firmware session while VPU is alive (even if s->failed was set
     * during an interrupted PSC/decode!) BEFORE unmapping SMMU pages out from under VPU DMA. */
    if (c && elden_iris_decode_ready()) {
        uint64_t stopOutMs = 0u, stopInMs = 0u, closeMs = 0u;
        bool stopOutOk = !hadOut, stopInOk = !hadIn, closeOk = false;
        if (hadOut) {
            const uint64_t t0 = nowUs();
            (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_STOP,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                  IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            const uint64_t dl = t0 + 1000000ULL;
            IOLockLock(s->lock);
            while (!s->stopOutDone && elden_iris_decode_ready() && nowUs() < dl) {
                assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
                IOLockUnlock(s->lock); thread_block(THREAD_CONTINUE_NULL); IOLockLock(s->lock);
            }
            stopOutOk = s->stopOutDone;
            IOLockUnlock(s->lock);
            stopOutMs = (nowUs() - t0) / 1000ULL;
        }
        if (hadIn) {
            const uint64_t t0 = nowUs();
            (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_STOP,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                  IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            const uint64_t dl = t0 + 1000000ULL;
            IOLockLock(s->lock);
            while (!s->stopInDone && elden_iris_decode_ready() && nowUs() < dl) {
                assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
                IOLockUnlock(s->lock); thread_block(THREAD_CONTINUE_NULL); IOLockLock(s->lock);
            }
            stopInOk = s->stopInDone;
            IOLockUnlock(s->lock);
            stopInMs = (nowUs() - t0) / 1000ULL;
        }
        {
            const uint64_t t0 = nowUs();
            (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_CLOSE,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                  IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            const uint64_t dl = t0 + 1000000ULL;
            IOLockLock(s->lock);
            while (!s->closeDone && elden_iris_decode_ready() && nowUs() < dl) {
                assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
                IOLockUnlock(s->lock); thread_block(THREAD_CONTINUE_NULL); IOLockLock(s->lock);
            }
            closeOk = s->closeDone;
            IOLockUnlock(s->lock);
            closeMs = (nowUs() - t0) / 1000ULL;
        }
        if (!stopOutOk || !stopInOk || !closeOk || stopOutMs >= 100u || stopInMs >= 100u || closeMs >= 100u) {
            printf("ELDEN-IRIS: dec_close sid=%u slow/timeout stopOut=%d(%llums) stopIn=%d(%llums) close=%d(%llums)\n",
                   s->sessionId, stopOutOk ? 1 : 0, (unsigned long long)stopOutMs,
                   stopInOk ? 1 : 0, (unsigned long long)stopInMs,
                   closeOk ? 1 : 0, (unsigned long long)closeMs);
        }
    }

    if (c) {
        IOLockLock(c->sessTblLock);
        for (uint32_t i = 0; i < kMaxSessions; ++i) {
            if (c->sessions[i] == s) {
                c->sessions[i] = nullptr;
                if (__atomic_load_n(&c->activeSessions, __ATOMIC_ACQUIRE) > 0u)
                    __atomic_fetch_sub(&c->activeSessions, 1u, __ATOMIC_ACQ_REL);
            }
        }
        IOLockUnlock(c->sessTblLock);
        irisMarkSessionClosed(c);
    }

    /* Discard any still-held guest output IOSurfaces, unmap CB8 slots, and free staging + DPBs. */
    releaseAllOutputSlotsAndDpbs(s);

    while (s->pendingBsHead) {
        PendingBsNode *n = s->pendingBsHead;
        s->pendingBsHead = n->next;
        IOFreeData(n, n->allocBytes);
    }
    s->pendingBsTail = nullptr;
    s->pendingBsCount = 0u;

    if (c) {
        for (uint32_t i = 0; i < EldenIrisDecSession::kMaxPendingFree; ++i) irisFreeIntBuf(c, &s->pendingFree[i]);
        irisFreeIntBuf(c, &s->bufPartial);
        irisFreeIntBuf(c, &s->bufLine);
        irisFreeIntBuf(c, &s->bufNonComv);
        irisFreeIntBuf(c, &s->bufComv);
        irisFreeIntBuf(c, &s->bufBin);
        irisFreeIntBuf(c, &s->bufPersist);
        for (uint32_t i = 0; i < kNumInSlots; ++i) irisFreeIntBuf(c, &s->inSlots[i].dma);
    }

    printf("ELDEN-IRIS: dec_close sid=%u submitted=%llu emitted=%llu\n",
           s->sessionId, (unsigned long long)s->framesSubmitted, (unsigned long long)s->framesEmitted);

    if (s->extradata) IOFreeData(s->extradata, s->extradataCap);
    if (s->lock) IOLockFree(s->lock);
    IOFreeData(s, sizeof(*s));
}

/* ---------- Public C Encode Bridge (EldenIrisEncode.h) ---------- */
namespace {

static int encQueueBsSlot(EldenIrisDecSession *s, uint32_t idx)
{
    IrisEncState *es = s->enc;
    if (!es || idx >= kEncBsPoolCount) return -22;
    IrisEncBsSlot &slot = es->bsPool[idx];
    if (!slot.dma.desc || slot.queued) return 0;

    IrisHfiBuffer hb;
    memset(&hb, 0, sizeof(hb));
    hb.type = IRIS_HFI_BUF_BITSTREAM;
    hb.index = idx;
    hb.base_address = slot.dma.iova;
    hb.buffer_size = slot.dma.reqBytes;
    hb.flags = IRIS_HFI_BUF_HOST_CB_NON_SECURE;

    IOLockLock(s->lock);
    slot.queued = true;
    slot.done = false;
    IOLockUnlock(s->lock);

    int rc = irisSendBuffer(s->ctx, s->sessionId, IRIS_HFI_PORT_BITSTREAM,
                            IRIS_HFI_HOST_INTR_REQ, &hb);
    if (rc != 0) {
        IOLockLock(s->lock);
        slot.queued = false;
        IOLockUnlock(s->lock);
    }
    return rc;
}

static int encUpdateStrideScan(EldenIrisDecSession *s, uint32_t stride, uint32_t scanY)
{
    IrisEncState *es = s->enc;
    if (!es) return -22;
    if (stride == es->curStride && scanY == es->curScanY) return 0;
    const uint32_t yPacked  = (stride << 16) | scanY;
    const uint32_t uvPacked = (stride << 16) | (scanY / 2u);
    int rc = irisSendPropU64(s->ctx, s->sessionId, IRIS_HFI_PROP_LINEAR_STRIDE_SCAN,
                             IRIS_HFI_PORT_RAW, yPacked, uvPacked);
    if (rc == 0) {
        es->curStride = stride;
        es->curScanY  = scanY;
    }
    return rc;
}

// IOSurfaceLockOptions read-only bit. The RAW input is read by the encoder
// or copied to staging, so its IOSurface seed should not advance here.
static constexpr uint32_t kIrisRawInputSurfaceLockOptions = 1u;

static int encCopyNv12ToStaging(IrisEncState *es, const EldenIrisEncFrameIn *in)
{
    const uint32_t w = es->cfg.width;
    const uint32_t h = es->cfg.height;
    const uint32_t uvH = (h + 1u) >> 1;
    const uint32_t dstStride = es->sz.nv12_stride;
    const uint32_t dstScanY  = es->sz.nv12_scan_y;
    uint8_t *dstY  = es->rawStaging.va;
    uint8_t *dstUv = es->rawStaging.va + (size_t)dstStride * dstScanY;
    if (!dstY) return -12;

    if (in->memDesc) {
        auto *mem = static_cast<IOMemoryDescriptor *>(in->memDesc);
        if (in->surface)
            (void)native_legacy_surface_lock(static_cast<OSObject *>(in->surface), kIrisRawInputSurfaceLockOptions);
        if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (in->surface)
                (void)native_legacy_surface_unlock(static_cast<OSObject *>(in->surface), kIrisRawInputSurfaceLockOptions);
            return -12;
        }
        IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
        if (!map) {
            mem->complete(kIODirectionInOut);
            if (in->surface)
                (void)native_legacy_surface_unlock(static_cast<OSObject *>(in->surface), kIrisRawInputSurfaceLockOptions);
            return -12;
        }
        const uint8_t *src = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
        const uint64_t total = in->totalBytes ? in->totalBytes : mem->getLength();
        if (!src || in->p0Stride < w || in->p1Stride < w) {
            map->release();
            mem->complete(kIODirectionInOut);
            if (in->surface)
                (void)native_legacy_surface_unlock(static_cast<OSObject *>(in->surface), kIrisRawInputSurfaceLockOptions);
            return -22;
        }
        for (uint32_t y = 0u; y < h; ++y) {
            const uint64_t sOff = in->p0Offset + (uint64_t)y * in->p0Stride;
            if (sOff + w <= total)
                memcpy(dstY + (size_t)y * dstStride, src + sOff, w);
        }
        for (uint32_t y = 0u; y < uvH; ++y) {
            const uint64_t sOff = in->p1Offset + (uint64_t)y * in->p1Stride;
            if (sOff + w <= total)
                memcpy(dstUv + (size_t)y * dstStride, src + sOff, w);
        }
        map->release();
        mem->complete(kIODirectionInOut);
        if (in->surface)
            (void)native_legacy_surface_unlock(static_cast<OSObject *>(in->surface), kIrisRawInputSurfaceLockOptions);
    } else if (in->yBuf && in->uvBuf) {
        if (in->strideY < w || in->strideUV < w) return -22;
        for (uint32_t y = 0u; y < h; ++y)
            memcpy(dstY + (size_t)y * dstStride, in->yBuf + (size_t)y * in->strideY, w);
        for (uint32_t y = 0u; y < uvH; ++y)
            memcpy(dstUv + (size_t)y * dstStride, in->uvBuf + (size_t)y * in->strideUV, w);
    } else {
        return -22;
    }

    dcacheCleanRange(es->rawStaging.va, es->sz.nv12_size);
    return 0;
}

static bool waitEncStopClose(EldenIrisDecSession *s, const bool *flag, uint32_t timeoutMs)
{
    const uint64_t dl = nowUs() + (uint64_t)timeoutMs * 1000ULL;
    IOLockLock(s->lock);
    while (!*flag && !s->failed && nowUs() < dl) {
        assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
        IOLockUnlock(s->lock);
        thread_block(THREAD_CONTINUE_NULL);
        IOLockLock(s->lock);
    }
    const bool ok = *flag;
    IOLockUnlock(s->lock);
    return ok;
}

} // namespace

extern "C" bool elden_iris_encode_available(void)
{
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);
    if (!c || reinterpret_cast<uintptr_t>(c) <= 1u) return false;
    return __atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) != 0u && c->encEnabled != 0u;
}

extern "C" int elden_iris_encode_open(const EldenIrisEncConfig *cfg,
                                      EldenIrisEncSession **out_sess)
{
    if (!cfg || !out_sess) return -22;
    *out_sess = nullptr;
    if (!elden_iris_encode_available()) return -19;
    IrisCtx *c = __atomic_load_n(&gIrisCtx, __ATOMIC_ACQUIRE);

    uint32_t hfiCodec = 0u;
    if (cfg->codec == ELDEN_IRIS_ENC_CODEC_H264) hfiCodec = IRIS_HFI_CODEC_ENC_AVC;
    else if (cfg->codec == ELDEN_IRIS_ENC_CODEC_HEVC) hfiCodec = IRIS_HFI_CODEC_ENC_HEVC;
    else return -95;

    if (!irisDimsValid(cfg->width, cfg->height))
        return -22;

    EldenIrisEncBufSizes sz;
    const uint32_t stage = elden_iris_enc_select_stage(cfg->rcMode);
    if (elden_iris_vpu35_enc_buf_sizes(hfiCodec, cfg->width, cfg->height, stage, cfg->rcMode, &sz) != 0)
        return -22;

    auto *s = static_cast<EldenIrisDecSession *>(IOMallocData(sizeof(EldenIrisDecSession)));
    if (!s) return -12;
    memset(s, 0, sizeof(*s));
    auto *es = static_cast<IrisEncState *>(IOMallocData(sizeof(IrisEncState)));
    if (!es) { IOFreeData(s, sizeof(*s)); return -12; }
    memset(es, 0, sizeof(*es));

    s->ctx = c;
    s->hfiCodec = hfiCodec;
    s->isEncode = true;
    s->enc = es;
    s->initW = cfg->width;
    s->initH = cfg->height;
    s->dispW = cfg->width;
    s->dispH = cfg->height;
    s->codedW = sz.coded_w;
    s->codedH = sz.coded_h;
    s->workerExited = true; /* Encoder runs synchronously without a separate decode worker */
    s->lock = IOLockAlloc();
    es->opLock = IOLockAlloc();
    if (!s->lock || !es->opLock) {
        if (es->opLock) IOLockFree(es->opLock);
        if (s->lock) IOLockFree(s->lock);
        IOFreeData(es, sizeof(*es));
        IOFreeData(s, sizeof(*s));
        return -12;
    }

    es->cfg = *cfg;
    if (!es->cfg.fpsNum) es->cfg.fpsNum = 30u;
    if (!es->cfg.fpsDen) es->cfg.fpsDen = 1u;
    if (!es->cfg.bitrate) es->cfg.bitrate = 4000000u;
    if (!es->cfg.gopFrames) es->cfg.gopFrames = 60u;
    es->sz = sz;
    es->curStride = sz.nv12_stride;
    es->curScanY  = sz.nv12_scan_y;

    /* Wake Iris VPU35 if runtime-suspended and hold activeOpens guard until registered. */
    if (irisEnsurePoweredForOpen(c) != 0) {
        IOLockFree(es->opLock);
        IOLockFree(s->lock);
        IOFreeData(es, sizeof(*es));
        IOFreeData(s, sizeof(*s));
        return -5;
    }

    /* Register encoder session in global session table */
    IOLockLock(c->sessTblLock);
    int slot = -1;
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (!c->sessions[i]) { slot = (int)i; break; }
    }
    if (slot < 0) {
        IOLockUnlock(c->sessTblLock);
        irisFinishOpenGuard(c, false);
        IOLockFree(es->opLock);
        IOLockFree(s->lock);
        IOFreeData(es, sizeof(*es));
        IOFreeData(s, sizeof(*s));
        return -28;
    }
    s->sessionId = c->nextSessionId++;
    if (!s->sessionId) s->sessionId = c->nextSessionId++;
    c->sessions[slot] = s;
    __atomic_fetch_add(&c->activeSessions, 1u, __ATOMIC_ACQ_REL);
    IOLockUnlock(c->sessTblLock);
    irisFinishOpenGuard(c, true);

    /* Allocate internal & output DMA buffers in CB8 non-secure IOVA arena */
    int rc = irisAllocIntBuf(c, sz.arp, &es->bufArp, false);
    if (!rc) rc = irisAllocIntBuf(c, sz.bin, &s->bufBin, false);
    if (!rc) rc = irisAllocIntBuf(c, sz.comv, &s->bufComv, false);
    if (!rc) rc = irisAllocIntBuf(c, sz.non_comv, &s->bufNonComv, false);
    if (!rc) rc = irisAllocIntBuf(c, sz.line, &s->bufLine, false);
    if (!rc) rc = irisAllocIntBuf(c, sz.dpb, &es->bufDpb, false);
    for (uint32_t i = 0u; !rc && i < kEncBsPoolCount; ++i)
        rc = irisAllocIntBuf(c, sz.bitstream, &es->bsPool[i].dma, true);

    /* Open HFI session */
    if (!rc) rc = irisSendSessOpen(c, s->sessionId);
    if (!rc && (!waitFlag(s, &s->openDone, 1000u) || !s->openOk)) rc = -5;

    /* Match Linux iris_venc_streamon_input -> iris_venc_streamon_output:
     * 1. PORT_NONE (CODEC, STAGE, PIPE) + PORT_RAW geometry -> ARP + START(PORT_RAW)
     * 2. PORT_BITSTREAM geometry (BITSTREAM_RES, CROP, FRAME_RATE, ...) + single clean RC caps
     *    (TOTAL_BITRATE, TOTAL_PEAK_BITRATE, RATE_CONTROL, TIME_DELTA_RC=0, CAC=0, BOOST=0,
     *     MAINTAIN_MIN_QUALITY=0, VBV_DELAY=120 for CBR, MAX_GOP, MIN/MAX_QP)
     * 3. Internal buffers (BIN, COMV_COUNT, COMV, NON_COMV, LINE, DPB) + START(PORT_BITSTREAM) */
    if (!rc) {
        IOLockLock(c->cmdLock);
        uint32_t n = elden_iris_enc_hfi_build_port_none(&c->hfi, s->sessionId, &es->cfg,
                                                        c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
    }
    if (!rc) {
        IOLockLock(c->cmdLock);
        uint32_t n = elden_iris_enc_hfi_build_port_raw(&c->hfi, s->sessionId, &es->cfg,
                                                       es->curStride, es->curScanY,
                                                       c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
    }
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_ARP, IRIS_HFI_PORT_NONE, 0u, &es->bufArp);

    if (!rc) {
        rc = irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_START,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                             IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
    }
    if (!rc && !waitFlag(s, &s->startOutDone, 1000u)) rc = -60;
    if (!rc) es->rawPortStarted = true;

    if (!rc) {
        IOLockLock(c->cmdLock);
        uint32_t n = elden_iris_enc_hfi_build_port_bitstream(&c->hfi, s->sessionId, &es->cfg,
                                                             c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
    }
    if (!rc) {
        IOLockLock(c->cmdLock);
        uint32_t n = elden_iris_enc_hfi_build_rc_caps(&c->hfi, s->sessionId, &es->cfg,
                                                      c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
    }

    /* Queue output-side internal scratch buffers on PORT_BITSTREAM (COMV_BUFFER_COUNT before COMV!) */
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_BIN, IRIS_HFI_PORT_BITSTREAM, 0u, &s->bufBin);
    if (!rc) {
        IOLockLock(c->cmdLock);
        uint32_t n = elden_iris_enc_hfi_build_comv_count(&c->hfi, s->sessionId,
                                                         IRIS_HFI_ENC_COMV_COUNT,
                                                         c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
    }
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_COMV, IRIS_HFI_PORT_BITSTREAM, 0u, &s->bufComv);
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_NON_COMV, IRIS_HFI_PORT_BITSTREAM, 0u, &s->bufNonComv);
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_LINE, IRIS_HFI_PORT_BITSTREAM, 0u, &s->bufLine);
    if (!rc) rc = queueInternalBuf(s, IRIS_HFI_BUF_DPB, IRIS_HFI_PORT_BITSTREAM, 0u, &es->bufDpb);

    if (!rc) {
        rc = irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_START,
                             IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                             IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
    }
    if (!rc && !waitFlag(s, &s->startInDone, 1000u)) rc = -60;
    if (!rc) es->bsPortStarted = true;

    /* Pre-queue 4 bitstream output pool buffers */
    for (uint32_t i = 0u; !rc && i < kEncBsPoolCount; ++i)
        rc = encQueueBsSlot(s, i);

    if (rc != 0) {
        printf("ELDEN-IRIS: enc_open fail sid=%u codec=%u %ux%u rc=%d\n",
               s->sessionId, cfg->codec, cfg->width, cfg->height, rc);
        irisDumpHwState(c, "enc_open_fail");
        elden_iris_encode_close(reinterpret_cast<EldenIrisEncSession *>(s));
        return rc;
    }

    printf("ELDEN-IRIS: enc_open OK sid=%u codec=%s %ux%u br=%u gop=%u rc=%u stage=%u\n",
           s->sessionId, (cfg->codec == ELDEN_IRIS_ENC_CODEC_HEVC) ? "HEVC" : "AVC",
           cfg->width, cfg->height, es->cfg.bitrate, es->cfg.gopFrames,
           es->cfg.rcMode, stage);
    *out_sess = reinterpret_cast<EldenIrisEncSession *>(s);
    return 0;
}

extern "C" int elden_iris_encode_set_param(EldenIrisEncSession *sess,
                                           uint32_t param_id, uint64_t value)
{
    auto *s = reinterpret_cast<EldenIrisDecSession *>(sess);
    if (!s || !s->isEncode || !s->enc || !s->ctx) return -22;
    if (!elden_iris_encode_available()) return -19;
    IrisCtx *c = s->ctx;
    IrisEncState *es = s->enc;

    IOLockLock(es->opLock);
    IOLockLock(s->lock);
    const bool bad = s->failed || s->closing;
    IOLockUnlock(s->lock);
    if (bad) { IOLockUnlock(es->opLock); return -5; }

    int rc = 0;
    if (param_id == ELDEN_IRIS_ENC_PARAM_BITRATE) {
        const uint32_t newBr = (uint32_t)value;
        const bool isCbr = (es->cfg.rcMode == ELDEN_IRIS_ENC_RC_CBR_CFR ||
                            es->cfg.rcMode == ELDEN_IRIS_ENC_RC_CBR_VFR);
        const uint32_t newPeak = isCbr
            ? newBr
            : ((newBr > 146666666u) ? 220000000u : (newBr + (newBr / 2u)));
        const bool raising = (newBr > es->cfg.bitrate);
        IOLockLock(c->cmdLock);
        if (raising) {
            /* vpu35_4v.mbn requires peak >= target at every transition: raise PEAK before TARGET. */
            uint32_t np = elden_iris_enc_hfi_build_dyn_param(
                &c->hfi, s->sessionId, ELDEN_IRIS_ENC_PARAM_PEAK_BITRATE, newPeak,
                c->cmdPktBuf, sizeof(c->cmdPktBuf));
            if (np) (void)elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, np);
        }
        uint32_t n = elden_iris_enc_hfi_build_dyn_param(&c->hfi, s->sessionId, param_id, value,
                                                        c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        if (rc == 0 && !raising) {
            uint32_t np = elden_iris_enc_hfi_build_dyn_param(
                &c->hfi, s->sessionId, ELDEN_IRIS_ENC_PARAM_PEAK_BITRATE, newPeak,
                c->cmdPktBuf, sizeof(c->cmdPktBuf));
            if (np) (void)elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, np);
        }
        IOLockUnlock(c->cmdLock);
        if (rc == 0) {
            es->cfg.bitrate = newBr;
            es->cfg.peakBitrate = newPeak;
        }
    } else {
        IOLockLock(c->cmdLock);
        uint32_t n = elden_iris_enc_hfi_build_dyn_param(&c->hfi, s->sessionId, param_id, value,
                                                        c->cmdPktBuf, sizeof(c->cmdPktBuf));
        rc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
        if (rc == 0) {
            if (param_id == ELDEN_IRIS_ENC_PARAM_PEAK_BITRATE) es->cfg.peakBitrate = (uint32_t)value;
            else if (param_id == ELDEN_IRIS_ENC_PARAM_GOP_FRAMES) es->cfg.gopFrames = (uint32_t)value;
        }
    }
    printf("ELDEN-IRIS: enc_set_param sid=%u pid=%u val=%llu rc=%d\n",
           s->sessionId, param_id, (unsigned long long)value, rc);
    IOLockUnlock(es->opLock);
    return rc;
}

extern "C" int elden_iris_encode_frame(EldenIrisEncSession *sess,
                                       const EldenIrisEncFrameIn *in,
                                       EldenIrisEncFrameOut *out)
{
    auto *s = reinterpret_cast<EldenIrisDecSession *>(sess);
    if (!s || !s->isEncode || !s->enc || !s->ctx || !in || !out || !out->outBuf || !out->outCap)
        return -22;
    if (!elden_iris_encode_available()) return -19;

    out->outLen = 0u;
    out->configLen = 0u;
    out->isKeyframe = 0u;
    out->ptsNs = in->ptsNs;
    out->hfiFlags = 0u;
    out->pictureType = 0u;

    IrisCtx *c = s->ctx;
    IrisEncState *es = s->enc;
    IOLockLock(es->opLock);

    IOLockLock(s->lock);
    const bool bad = s->failed || s->closing || !es->rawPortStarted || !es->bsPortStarted;
    IOLockUnlock(s->lock);
    if (bad) { IOLockUnlock(es->opLock); return -5; }

    /* Optional keyframe request before queuing raw input */
    if (in->forceKeyframe) {
        IOLockLock(c->cmdLock);
        uint32_t n = elden_iris_enc_hfi_build_dyn_param(
            &c->hfi, s->sessionId, ELDEN_IRIS_ENC_PARAM_REQUEST_SYNC_FRAME,
            IRIS_HFI_SYNC_FRAME_WITH_SEQ_HDR, c->cmdPktBuf, sizeof(c->cmdPktBuf));
        int krc = n ? elden_iris_hfi_cmd_send(&c->hfi, c->cmdPktBuf, n) : -22;
        IOLockUnlock(c->cmdLock);
        if (krc != 0) { IOLockUnlock(es->opLock); return krc; }
    }

    /* Replenish any idle bitstream output pool slots */
    for (uint32_t i = 0u; i < kEncBsPoolCount; ++i) {
        if (!es->bsPool[i].queued && !es->bsPool[i].done)
            (void)encQueueBsSlot(s, i);
    }

    /* Map NV12 input surface zero-copy when aligned, otherwise copy into NV12 staging buffer */
    bool zeroCopy = false;
    uint32_t cbSlot = 0u, cbPages = 0u;
    uint64_t rawIova = 0u;
    uint32_t rawBufSize = 0u;
    IOMemoryDescriptor *zcMem = nullptr;
    OSObject *zcSurf = nullptr;
    int rc = 0;

    if (in->memDesc) {
        EldenIrisOutputSurface sf = {};
        sf.surface = in->surface ? in->surface : in->memDesc;
        sf.mem_desc = in->memDesc;
        sf.planes = in->planes;
        sf.p0_offset = in->p0Offset;
        sf.p0_stride = in->p0Stride;
        sf.p1_offset = in->p1Offset;
        sf.p1_stride = in->p1Stride;
        sf.total_bytes = in->totalBytes ? in->totalBytes
                                        : static_cast<IOMemoryDescriptor *>(in->memDesc)->getLength();
        uint32_t zStr = 0u, zScan = 0u, zSz = 0u;
        if (surfaceMatchesZeroCopy(sf, es->cfg.width, es->cfg.height, false, &zStr, nullptr, &zScan, &zSz) &&
            zStr == es->curStride && zScan == es->curScanY) {
            zcMem = static_cast<IOMemoryDescriptor *>(in->memDesc);
            zcSurf = static_cast<OSObject *>(in->surface);
            if (zcSurf) (void)native_legacy_surface_lock(zcSurf, kIrisRawInputSurfaceLockOptions);
            if (zcMem->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                if (!es->rawPtes)
                    es->rawPtes = IONewData(uint64_t, kIrisRawPageCapacity);
                bool ready = true;
                if (es->rawPtes)
                    ready = irisPrepareRawPages(zcMem, sf.total_bytes, es->rawPtes);
                else
                    flushMemDescDcache(zcMem, sf.total_bytes);
                if (ready && irisMapOutSlot(c, zcMem, sf.total_bytes, &cbSlot, &rawIova,
                                           &cbPages, es->rawPtes) == 0) {
                    rawIova += in->p0Offset;
                    rawBufSize = zSz;
                    zeroCopy = true;
                } else {
                    zcMem->complete(kIODirectionInOut);
                    if (zcSurf) (void)native_legacy_surface_unlock(zcSurf, kIrisRawInputSurfaceLockOptions);
                    zcMem = nullptr;
                    zcSurf = nullptr;
                }
            } else {
                if (zcSurf) (void)native_legacy_surface_unlock(zcSurf, kIrisRawInputSurfaceLockOptions);
                zcMem = nullptr;
                zcSurf = nullptr;
            }
        }
    }

    if (!zeroCopy && rc == 0) {
        if (!es->rawStaging.desc)
            rc = irisAllocIntBuf(c, es->sz.nv12_size, &es->rawStaging);
        if (!rc) rc = encCopyNv12ToStaging(es, in);
        if (!rc) rc = encUpdateStrideScan(s, es->sz.nv12_stride, es->sz.nv12_scan_y);
        if (!rc) {
            rawIova = es->rawStaging.iova;
            rawBufSize = es->sz.nv12_size;
        }
    }

    if (rc == 0) {
        IrisHfiBuffer hb;
        memset(&hb, 0, sizeof(hb));
        hb.type = IRIS_HFI_BUF_RAW;
        hb.index = 0u;
        hb.base_address = rawIova;
        hb.buffer_size = rawBufSize;
        hb.data_size = rawBufSize;
        hb.timestamp = in->ptsNs;
        hb.flags = IRIS_HFI_BUF_HOST_CB_NON_SECURE;

        IOLockLock(s->lock);
        es->inRawIova = rawIova;
        es->inRawBusy = true;
        IOLockUnlock(s->lock);

        rc = irisSendBuffer(c, s->sessionId, IRIS_HFI_PORT_RAW, IRIS_HFI_HOST_INTR_REQ, &hb);
        if (rc != 0) {
            IOLockLock(s->lock);
            es->inRawBusy = false;
            IOLockUnlock(s->lock);
        }
    }

    /* Wait for firmware to return input NV12 buffer AND produce encoded bitstream output */
    int bsIdx = -1;
    if (rc == 0) {
        const uint64_t deadline = nowUs() + 2000000ULL;
        IOLockLock(s->lock);
        for (;;) {
            if (bsIdx < 0) {
                for (uint32_t k = 0u; k < kEncBsPoolCount; ++k) {
                    if (es->bsPool[k].done) { bsIdx = (int)k; break; }
                }
            }
            if ((!es->inRawBusy && bsIdx >= 0) || s->failed || s->closing || nowUs() >= deadline)
                break;
            assert_wait_timeout((event_t)&s->waitEv, THREAD_UNINT, 20u, 1000u * NSEC_PER_USEC);
            IOLockUnlock(s->lock);
            thread_block(THREAD_CONTINUE_NULL);
            IOLockLock(s->lock);
        }
        const bool timedOut = (es->inRawBusy || bsIdx < 0) && !s->failed && !s->closing;
        const bool isFail = s->failed || s->closing;
        if (timedOut) {
            s->failed = true;
            es->inRawBusy = false;
        }
        IOLockUnlock(s->lock);

        if (timedOut) {
            printf("ELDEN-IRIS: enc_frame timeout sid=%u rawBusy=%u bsIdx=%d\n",
                   s->sessionId, es->inRawBusy ? 1u : 0u, bsIdx);
            rc = -60;
        } else if (isFail) {
            rc = -5;
        }
    }

    /* Always unmap/unlock zero-copy input surface after firmware releases it (or on error) */
    if (zeroCopy) {
        irisUnmapOutSlot(c, cbSlot, cbPages);
        if (zcMem) zcMem->complete(kIODirectionInOut);
        if (zcSurf) (void)native_legacy_surface_unlock(zcSurf, kIrisRawInputSurfaceLockOptions);
    }

    /* Convert returned Annex-B bitstream to AVCC/HVCC + avcC/hvcC config box */
    if (rc == 0 && bsIdx >= 0) {
        IrisEncBsSlot &slot = es->bsPool[bsIdx];
        const uint32_t dOff = slot.dataOffset;
        const uint32_t dSz  = slot.dataSize;
        out->ptsNs = slot.timestamp;
        out->hfiFlags = slot.flags;
        out->pictureType = slot.pictureType;

        if (!slot.dma.va || dSz == 0u || dOff > slot.dma.allocBytes || dSz > slot.dma.allocBytes - dOff) {
            rc = -5;
        } else {
            // HFI has returned ownership of the bitstream payload; only this range is read.
            dcacheInvalRange(slot.dma.va + dOff, dSz);
            const uint8_t *annex = slot.dma.va + dOff;
            EldenIrisEncNaluInfo ninfo;
            if (out->outAnnexB) {
                if (dSz > out->outCap) {
                    rc = -28;
                } else {
                    rc = elden_iris_enc_annexb_to_avcc(es->cfg.codec, annex, dSz, nullptr, 0u, &ninfo);
                    if (rc == 0) {
                        memcpy(out->outBuf, annex, dSz);
                        out->outLen = dSz;
                    }
                }
            } else {
                rc = elden_iris_enc_annexb_to_avcc(es->cfg.codec, annex, dSz,
                                                   out->outBuf, out->outCap, &ninfo);
                if (rc == 0)
                    out->outLen = ninfo.avcc_len;
            }

            if (rc == 0) {
                out->isKeyframe = ninfo.is_keyframe;
                if (es->cfg.codec == ELDEN_IRIS_ENC_CODEC_H264 && ninfo.has_sps && ninfo.has_pps) {
                    uint32_t clen = elden_iris_enc_build_avcc(
                        annex + ninfo.sps_off, ninfo.sps_len,
                        annex + ninfo.pps_off, ninfo.pps_len,
                        es->cachedConfig, (uint32_t)sizeof(es->cachedConfig));
                    if (clen > 0u) {
                        es->cachedConfigLen = clen;
                        es->hasValidConfig = true;
                    }
                } else if (es->cfg.codec == ELDEN_IRIS_ENC_CODEC_HEVC &&
                           ninfo.has_vps && ninfo.has_sps && ninfo.has_pps) {
                    uint32_t clen = elden_iris_enc_build_hvcc(
                        annex + ninfo.vps_off, ninfo.vps_len,
                        annex + ninfo.sps_off, ninfo.sps_len,
                        annex + ninfo.pps_off, ninfo.pps_len,
                        es->cachedConfig, (uint32_t)sizeof(es->cachedConfig));
                    if (clen > 0u) {
                        es->cachedConfigLen = clen;
                        es->hasValidConfig = true;
                    }
                }
                if (es->hasValidConfig && out->configBuf && out->configCap >= es->cachedConfigLen &&
                    (out->isKeyframe || s->framesEmitted == 0u ||
                     (ninfo.has_sps && ninfo.has_pps))) {
                    memcpy(out->configBuf, es->cachedConfig, es->cachedConfigLen);
                    out->configLen = es->cachedConfigLen;
                }
                s->framesSubmitted++;
                s->framesEmitted++;
                if (in->forceKeyframe || s->framesEmitted <= 5u) {
                    printf("ELDEN-IRIS: enc_frame sid=%u f=%llu forceKey=%u outIdr=%u outLen=%u picT=%u flags=0x%x\n",
                           s->sessionId, (unsigned long long)s->framesEmitted,
                           in->forceKeyframe ? 1u : 0u,
                           out->isKeyframe, out->outLen, out->pictureType, out->hfiFlags);
                }
            }
        }

        IOLockLock(s->lock);
        slot.done = false;
        IOLockUnlock(s->lock);
        if (!s->failed && !s->closing)
            (void)encQueueBsSlot(s, (uint32_t)bsIdx);
    }

    IOLockUnlock(es->opLock);
    return rc;
}

extern "C" int elden_iris_encode_drain(EldenIrisEncSession *sess)
{
    auto *s = reinterpret_cast<EldenIrisDecSession *>(sess);
    if (!s || !s->isEncode || !s->enc || !s->ctx) return -22;
    if (!elden_iris_encode_available()) return 0;

    /* Encode is strictly synchronous per frame (1-in 1-out under es->opLock, B-frames=0):
     * once any in-flight encode_frame() releases es->opLock, all submitted frames have
     * already completed and returned from VPU35. Sending HFI_CMD_DRAIN/RESUME mid-session
     * causes vpu35_4v.mbn to hold subsequent RAW inputs after RESUME, so drain is a no-op. */
    IrisEncState *es = s->enc;
    IOLockLock(es->opLock);
    IOLockLock(s->lock);
    const bool bad = s->failed || s->closing;
    IOLockUnlock(s->lock);
    IOLockUnlock(es->opLock);
    return bad ? -5 : 0;
}

extern "C" void elden_iris_encode_close(EldenIrisEncSession *sess)
{
    auto *s = reinterpret_cast<EldenIrisDecSession *>(sess);
    if (!s || !s->isEncode || !s->enc) return;
    IrisCtx *c = s->ctx;
    IrisEncState *es = s->enc;

    IOLockLock(s->lock);
    s->closing = true;
    thread_wakeup((event_t)&s->waitEv);
    IOLockUnlock(s->lock);

    /* Wait out any active synchronous encode_frame / drain call */
    if (es->opLock) {
        IOLockLock(es->opLock);
        IOLockUnlock(es->opLock);
    }

    if (c && elden_iris_decode_ready() && s->openOk) {
        if (es->rawPortStarted) {
            (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_STOP,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                  IRIS_HFI_PORT_RAW, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            (void)waitEncStopClose(s, &s->stopOutDone, 1000u);
        }
        if (es->bsPortStarted) {
            (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_STOP,
                                  IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                                  IRIS_HFI_PORT_BITSTREAM, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
            (void)waitEncStopClose(s, &s->stopInDone, 1000u);
        }
        (void)irisSendSessCmd(c, s->sessionId, IRIS_HFI_CMD_CLOSE,
                              IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
                              IRIS_HFI_PORT_NONE, IRIS_HFI_PAYLOAD_NONE, nullptr, 0u);
        (void)waitEncStopClose(s, &s->closeDone, 1000u);
    }

    if (c) {
        IOLockLock(c->sessTblLock);
        for (uint32_t i = 0; i < kMaxSessions; ++i) {
            if (c->sessions[i] == s) {
                c->sessions[i] = nullptr;
                if (__atomic_load_n(&c->activeSessions, __ATOMIC_ACQUIRE) > 0u)
                    __atomic_fetch_sub(&c->activeSessions, 1u, __ATOMIC_ACQ_REL);
            }
        }
        IOLockUnlock(c->sessTblLock);
        irisMarkSessionClosed(c);

        for (uint32_t i = 0u; i < kEncBsPoolCount; ++i)
            irisFreeIntBuf(c, &es->bsPool[i].dma);
        irisFreeIntBuf(c, &es->rawStaging);
        irisFreeIntBuf(c, &es->bufDpb);
        irisFreeIntBuf(c, &s->bufLine);
        irisFreeIntBuf(c, &s->bufNonComv);
        irisFreeIntBuf(c, &s->bufComv);
        irisFreeIntBuf(c, &s->bufBin);
        irisFreeIntBuf(c, &es->bufArp);
    }

    printf("ELDEN-IRIS: enc_close sid=%u encoded=%llu\n",
           s->sessionId, (unsigned long long)s->framesEmitted);

    if (es->rawPtes)
        IODeleteData(es->rawPtes, uint64_t, kIrisRawPageCapacity);
    if (es->opLock) IOLockFree(es->opLock);
    IOFreeData(es, sizeof(*es));
    s->enc = nullptr;
    if (s->lock) IOLockFree(s->lock);
    IOFreeData(s, sizeof(*s));
}

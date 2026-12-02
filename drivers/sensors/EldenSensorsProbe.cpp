/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (SM8750P) Wave 2 #1 Auto-Rotation & IMU Sensors orchestrator (ELDEN-SNS-P2) for iPadOS 27.2.1 (24B156).
 *
 * Bring-up safety invariants:
 *   1. 100% inert unless /chosen elden-sns >= 2 OR boot-arg elden-sns >= 2 OR boot-arg sns >= 2.
 *      (Preserves sns=1 Phase-1 read-only survey in EldenQrtrSurvey24B156.cpp!)
 *   2. ZERO static C++ constructors (verified at build time); heap-allocated runtime state only.
 *   3. Registers "fastrpcglink-apps-dsp" (512 B x 12, initiator=0) + "IPCRTR" (2048 B x 12, initiator=0)
 *      via 25 ms retry loop on AdspProbe24B156 (matching EldenAudioProbe.cpp).
 *   4. Loads sensors/pack.bin via BSD VFS (elden_gpu_system_root_get() + fallback /private/var/elden/sensors/pack.bin)
 *      — never embeds 1.86 MB pack.bin into kernel __DATA!
 *   5. Configures APPS SMMU 0x15000000 CB82 (fallback 81..9), ASID=3, 2 MiB WC IOVA arena @ 0x10000000,
 *      and 4 exact SMRs {0x1004, 0x1044, 0x1064, 0x1084} on free slots >= 16 (zero collision with Audio/Iris/Wi-Fi).
 *   6. Runs blocking FastRPC reverse-RPC listener (INIT_ATTACH PD=2 -> adsp_listener_next2/get_in_bufs2 ->
 *      remotectl + apps_std backed by EldenSscPackFs) on a dedicated worker thread.
 *   7. Discovers SSC accel & gyro SUIDs on SNS_CLIENT_SVC_ID=400, publishes EldenAccelService & EldenGyroService,
 *      streams 100 Hz (dynamically re-ratable via setProperties("ReportInterval")) using pure 64-bit integer math. */

#include "EldenSensorsProbe.h"
#include "EldenFastRpc.h"
#include "EldenSensorService.h"
#include "EldenSensorsSmmu.h"
#include "EldenSscPackFs.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSDictionary.h>
#include <mach/mach_time.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <string.h>

extern "C" {
#include "QcomQrtr.h"
#include "SensorsSsc.h"
#include "ShengAdsp.h"
void adreno830_dcvs_orient_change(void);
void elden_cpugov_note_orient(void) __attribute__((weak_import));

extern const char *elden_gpu_system_root_get(void);
extern void elden_bind_ncc0(unsigned core);
extern volatile int native_owner_data_status;
}

namespace {

static int gAlsOverrideLux = -1;
static uint64_t gAlsOverrideLastAbs = 0u;
static int32_t gAlsOverrideLastVal = -1;

constexpr uint32_t kLocalNode       = 1u;
constexpr uint32_t kLocatorPort     = 1u;
constexpr uint32_t kSscClientPort   = 2u;
constexpr uint32_t kSscClientSvc    = 400u; /* 0x190 SNS_CLIENT_SVC_ID */
constexpr uint32_t kWorkBufBytes    = 256u * 1024u;
constexpr size_t   kMaxPackBytes    = 8u * 1024u * 1024u;
constexpr unsigned kRspSlots        = 16u;
constexpr unsigned kSampleRingSlots = 32u;
constexpr unsigned kHallRingSlots   = 8u;
constexpr unsigned kMagRingSlots    = 16u;
constexpr unsigned kProxRingSlots   = 8u;

/* Qualcomm sns_hall.proto non-recurrent event msg_ids (handled alongside SSC_MSG_SENSOR_EVENT=1025). */
constexpr uint32_t kSscMsgHallEvent769 = 769u;
constexpr uint32_t kSscMsgHallEvent770 = 770u;

constexpr uint32_t kRateDirtyAccel       = (1u << 0);
constexpr uint32_t kRateDirtyGyro        = (1u << 1);
constexpr uint32_t kRateDirtyAls         = (1u << 2);
constexpr uint32_t kRateDirtyAlsFallback = (1u << 3);
constexpr uint32_t kRateDirtyMag         = (1u << 4);

static const char *const kAudioSvcs[] = { "avs/audio", nullptr };
static const char *const kGpsSvcs[]   = { "gps/gps_service", nullptr };
static const QcomPdDomain kDomains[] = {
    { "msm/adsp/audio_pd",   74,  kAudioSvcs },
    { "msm/adsp/root_pd",    74,  nullptr },
    { "msm/adsp/charger_pd", 74,  nullptr },
    { "msm/adsp/sensor_pd",  74,  nullptr },
    { "msm/cdsp/root_pd",    76,  nullptr },
    { "msm/modem/root_pd",   180, kGpsSvcs },
};

struct SampleItem {
    uint8_t  isGyro;
    uint8_t  reserved[3];
    uint32_t rawBits[3];
    uint64_t hostTs;
};

struct AlsSampleItem {
    uint32_t luxBits;
    uint32_t adcBits;
    uint32_t count;
    int32_t  status;
    uint64_t hostTs;
};

struct HallSampleItem {
    uint32_t msgId;
    uint32_t rawBits;   /* IEEE-754 float32 bits when msgId == SSC_MSG_SENSOR_EVENT (1025) */
    int32_t  protoType; /* SNS_HALL_EVENT_TYPE_* (0=FAR, 1=NEAR) when msgId == 769/770; -1 otherwise */
    int32_t  status;
    uint64_t hostTs;
};

struct MagSampleItem {
    uint32_t rawBits[3];
    int32_t  status;
    uint64_t hostTs;
};

struct ProxSampleItem {
    uint32_t msgId;
    int32_t  status;
    int64_t  proxType;  /* SSC_PROXIMITY_FAR (0) / SSC_PROXIMITY_NEAR (1) */
    uint64_t rawAdc;
    uint64_t hostTs;
};

struct SensorsState {
    unsigned mode;
    uint32_t axisMask;
    uint32_t magAxisMask;
    bool     gyroDeg;
    bool     verboseLog;
    bool     rotDiag;
    bool     alsEnabled;
    bool     magEnabled;
    unsigned hallMode; /* 0 = log-only, 1 = normal (0=open,1=closed), 2 = inverted (1=open,0=closed) */
    unsigned proxMode; /* 0 = safe log-only default (no HID service), 1 = normal (0=FAR,1=NEAR), 2 = inverted */

    /* VFS-loaded SSCPACK1 archive + writable persist RAM overlay. */
    uint8_t       *packBuf;
    size_t         packSize;
    EldenSscPackFs fs;

    /* APPS SMMU CB82 + 3-page PT + 2 MiB WC DMA arena @ 0x10000000. */
    IOMemoryMap              *smmuMap;
    uintptr_t                 smmuVa;
    EldenSensorsSmmu          smmu;
    IOBufferMemoryDescriptor *ptDesc;
    uint64_t                 *ptVa;
    uint64_t                  ptPa;
    IOBufferMemoryDescriptor *dmaDesc;
    IOMemoryMap              *dmaWcMap;
    uint8_t                  *dmaVa;
    uint8_t                  *workBuf;

    /* FastRPC GLINK ("fastrpcglink-apps-dsp"). */
    ShengAdspChannel *frpcCh;
    volatile int      frpcLinkUp;
    IOLock           *frpcRspLock;
    EldenFastRpcRsp   rspRing[kRspSlots];
    unsigned          rspHead, rspTail, rspCount;
    volatile uint32_t rspSeq;
    volatile uint32_t frpcRxTotal;
    volatile uint32_t frpcRxEarly;
    volatile uint32_t frpcErrLogged;
    volatile uint32_t frpcEnoentCount;
    volatile uint32_t frpcUnexpectedErrCount;
    EldenFastRpc      rpc;

    /* IPCRTR / QRTR + QMI Service Locator + SSC client (svc 400). */
    ShengAdspChannel *ipcrtrCh;
    volatile int      ipcrtrLinkUp;
    IOLock           *qrtrLock;
    QcomQrtr          qrtr;
    uint16_t          sscTxn;
    volatile uint32_t locReqs;
    volatile uint32_t locAns;
    volatile uint32_t sscErrLogged;
    volatile uint32_t suidEmptyCount;
    volatile uint32_t unknownEvLogged;
    volatile uint32_t initWakeSeq;

    /* Discovered SSC SUIDs. */
    bool    hasAccelSuid;
    bool    hasGyroSuid;
    bool    hasAlsSuid;
    bool    hasHallSuid;
    bool    hasMagSuid;
    bool    hasProxSuid;
    SscSuid accelSuid;
    SscSuid gyroSuid;
    SscSuid alsSuid;
    SscSuid hallSuid;
    SscSuid magSuid;
    SscSuid proxSuid;

    /* Queried stream_type attributes (-1 = unknown, 0 = streaming, 1 = on-change). */
    volatile int alsStreamType;
    volatile int hallStreamType;
    volatile int magStreamType;
    volatile int proxStreamType;
    bool         alsSubscribedOnChange;
    bool         alsFallbackTried;
    bool         accelPaused;
    bool         gyroPaused;
    bool         alsPaused;
    bool         magPaused;
    bool         screenOffPaused;
    bool         hallLastDispatched;
    bool         proxDispatchedOnce;
    bool         proxLastNear;

    /* Dynamic ReportInterval update requests from setProperties(). */
    volatile uint32_t accelIntervalUs;
    volatile uint32_t gyroIntervalUs;
    volatile uint32_t alsIntervalUs;
    volatile uint32_t magIntervalUs;
    volatile uint32_t rateDirtyMask; /* bit0=accel, bit1=gyro, bit2=als, bit3=als fallback, bit4=mag */

    /* Non-blocking sample handoff from ADSP GLINK thread -> HID dispatch thread.
     * Accel/Gyro keep their own dedicated 32-slot ring; ALS uses latest-slot; Hall uses an 8-slot FIFO;
     * Mag uses a dedicated 16-slot ring and Proximity uses a dedicated 8-slot FIFO so IMU is never impacted. */
    IOLock           *sampleLock;
    SampleItem        samples[kSampleRingSlots];
    unsigned          sHead, sTail, sCount;
    bool              alsPendingValid;
    AlsSampleItem     alsPending;
    HallSampleItem    hallRing[kHallRingSlots];
    unsigned          hHead, hTail, hCount;
    MagSampleItem     magRing[kMagRingSlots];
    unsigned          mHead, mTail, mCount;
    ProxSampleItem    proxRing[kProxRingSlots];
    unsigned          pHead, pTail, pCount;
    volatile uint32_t sampleWake;
    volatile uint32_t accelRxCount;
    volatile uint32_t gyroRxCount;
    volatile uint32_t alsRxCount;
    volatile uint32_t hallRxCount;
    volatile uint32_t magRxCount;
    volatile uint32_t proxRxCount;
    volatile uint32_t sampleDrops;
    volatile uint32_t magDrops;

    /* Published iPadOS IOHIDEventService instances. */
    IOService *hidResource;
    IOService *accelSvc;
    IOService *gyroSvc;
    IOService *alsSvc;
    IOService *hallSvc;
    IOService *magSvc;
    IOService *proxSvc;
};

static volatile uint32_t gStarted;
static volatile uint32_t gScreenOff;
static SensorsState *volatile gSensorsState;
static volatile uint32_t gAccelOvOn;
static volatile int32_t  gAccelOvX;
static volatile int32_t  gAccelOvY;
static volatile int32_t  gAccelOvZ;

static uint64_t snsNowUs(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ull;
}

static void waitOnSeqUntil(volatile uint32_t *seqVar, uint32_t seqBefore, uint64_t deadline)
{
    const uint64_t now = mach_absolute_time();
    if (now >= deadline) return;
    uint64_t leftNs = 0;
    absolutetime_to_nanoseconds(deadline - now, &leftNs);
    uint32_t waitMs = (uint32_t)(leftNs / 1000000ull);
    if (waitMs == 0u) waitMs = 1u;
    assert_wait_timeout((event_t)seqVar, THREAD_UNINT, waitMs, kMillisecondScale);
    if (__atomic_load_n(seqVar, __ATOMIC_ACQUIRE) == seqBefore) {
        thread_block(THREAD_CONTINUE_NULL);
    } else {
        clear_wait(current_thread(), THREAD_AWAKENED);
    }
}

static unsigned snsClassifyOrient(int32_t fx, int32_t fy)
{
    /* Hysteresis-friendly dominant gravity quadrant (> 0.55 G = 36044 in Q16.16). */
    const int32_t thr = 36044;
    int32_t ax = fx < 0 ? -fx : fx;
    int32_t ay = fy < 0 ? -fy : fy;
    if (ax < thr && ay < thr) return 0u; /* flat */
    if (ay >= ax) return fy < 0 ? 1u : 2u; /* 1=PortraitUp(y<0), 2=PortraitDown(y>0) */
    return fx < 0 ? 3u : 4u;               /* 3=LandscapeLeft(x<0), 4=LandscapeRight(x>0) */
}

/* ---------------- config & cache helpers ---------------- */

static unsigned readConfigU32(const char *chosenKey, const char *argA, const char *argB, unsigned fallback)
{
    unsigned v = fallback;
    DTEntry chosen = nullptr;
    if (chosenKey && SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
        const void *prop = nullptr;
        unsigned int size = 0;
        if (SecureDTGetProperty(chosen, chosenKey, &prop, &size) == kSuccess && prop && size >= sizeof(uint32_t)) {
            uint32_t raw = 0;
            memcpy(&raw, prop, sizeof(raw));
            return (unsigned)raw;
        }
    }
    if (argA && PE_parse_boot_argn(argA, &v, sizeof(v))) return v;
    if (argB && PE_parse_boot_argn(argB, &v, sizeof(v))) return v;
    return fallback;
}

static void cleanInvalDcache(const void *addr, size_t len)
{
    if (!addr || !len) return;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 15u);
    uintptr_t p = reinterpret_cast<uintptr_t>(addr) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(addr) + len;
    for (; p < end; p += line) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void *fsAlloc(void *, size_t bytes) { return bytes ? IOMallocData(bytes) : nullptr; }
static void  fsFree(void *, void *ptr, size_t bytes) { if (ptr && bytes) IOFreeData(ptr, bytes); }

/* ---------------- BSD VFS pack.bin loader ---------------- */

static int vfsReadWholeFile(const char *path, uint8_t **outBuf, size_t *outLen)
{
    *outBuf = nullptr;
    *outLen = 0u;
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int err = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
    if (err) return err;

    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_type);
    VATTR_WANTED(&va, va_data_size);
    err = vnode_getattr(vp, &va, ctx);
    size_t fsize = 0u;
    if (!err) {
        if (!VATTR_IS_SUPPORTED(&va, va_type) || va.va_type != VREG ||
            !VATTR_IS_SUPPORTED(&va, va_data_size) || va.va_data_size < ELDEN_SSCPACK_HEADER_BYTES ||
            va.va_data_size > kMaxPackBytes) {
            err = EFBIG;
        } else {
            fsize = (size_t)va.va_data_size;
        }
    }

    uint8_t *buf = nullptr;
    if (!err) {
        buf = static_cast<uint8_t *>(IOMallocData(fsize));
        if (!buf) err = ENOMEM;
    }

    size_t off = 0u;
    while (!err && off < fsize) {
        size_t chunk = fsize - off;
        if (chunk > (1u << 20)) chunk = (1u << 20);
        int resid = 0;
        err = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(buf + off), (int)chunk,
                      (off_t)off, UIO_SYSSPACE, IO_NOAUTH,
                      vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (!err && resid != 0) err = EIO;
        off += chunk;
    }

    (void)vnode_close(vp, FREAD, ctx);
    if (err) {
        if (buf) IOFreeData(buf, fsize);
        return err;
    }
    *outBuf = buf;
    *outLen = fsize;
    return 0;
}

static bool loadPackBinWithRetry(SensorsState *st, unsigned maxWaitMs)
{
    char path[192] = {};
    int lastErr = ENOENT;
    for (unsigned elapsed = 0u; elapsed <= maxWaitMs; elapsed += 250u) {
        const char *root = elden_gpu_system_root_get();
        if (root && root[0]) {
            snprintf(path, sizeof(path), "%s/sensors/pack.bin", root);
            lastErr = vfsReadWholeFile(path, &st->packBuf, &st->packSize);
            if (lastErr == 0) {
                printf("ELDEN-SNS-P2: loaded %s (%zu B)\n", path, st->packSize);
                return true;
            }
        }
        strlcpy(path, "/private/var/elden/sensors/pack.bin", sizeof(path));
        lastErr = vfsReadWholeFile(path, &st->packBuf, &st->packSize);
        if (lastErr == 0) {
            printf("ELDEN-SNS-P2: loaded %s (%zu B)\n", path, st->packSize);
            return true;
        }
        IOSleep(250);
    }
    printf("ELDEN-SNS-P2: pack.bin VFS load failed err=%d last=%s\n", lastErr, path);
    return false;
}

/* ---------------- APPS SMMU MMIO + 2 MiB WC IOVA arena ---------------- */

static uint32_t smmuRd32(void *ctx, uint32_t off)
{
    auto *st = static_cast<SensorsState *>(ctx);
    if (!st->smmuVa || (off & 3u) || off + 4u > ELDEN_SNS_SMMU_BYTES) return UINT32_MAX;
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->smmuVa + off) : "memory");
    return v;
}

static uint64_t smmuRd64(void *ctx, uint32_t off)
{
    auto *st = static_cast<SensorsState *>(ctx);
    if (!st->smmuVa || (off & 7u) || off + 8u > ELDEN_SNS_SMMU_BYTES) return UINT64_MAX;
    uint64_t v = 0;
    __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(st->smmuVa + off) : "memory");
    return v;
}

static void smmuWr32(void *ctx, uint32_t off, uint32_t val)
{
    auto *st = static_cast<SensorsState *>(ctx);
    if (!st->smmuVa || (off & 3u) || off + 4u > ELDEN_SNS_SMMU_BYTES) return;
    __asm__ volatile("str %w0, [%1]" :: "r"(val), "r"(st->smmuVa + off) : "memory");
}

static void smmuWr64(void *ctx, uint32_t off, uint64_t val)
{
    auto *st = static_cast<SensorsState *>(ctx);
    if (!st->smmuVa || (off & 7u) || off + 8u > ELDEN_SNS_SMMU_BYTES) return;
    __asm__ volatile("str %0, [%1]" :: "r"(val), "r"(st->smmuVa + off) : "memory");
}

static void armDsbSy(void *)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static void smmuFlushDcache(void *, const void *va, size_t bytes)
{
    cleanInvalDcache(va, bytes);
}

static bool setupSmmuAndArena(SensorsState *st)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(ELDEN_SNS_SMMU_PA, ELDEN_SNS_SMMU_BYTES);
    st->smmuMap = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    st->smmuVa = st->smmuMap ? st->smmuMap->getVirtualAddress() : 0;
    if (!st->smmuVa || st->smmuMap->getLength() < ELDEN_SNS_SMMU_BYTES) {
        printf("ELDEN-SNS-P2: APPS SMMU map failed\n");
        return false;
    }

    /* 1. Allocate 3 contiguous 4 KiB page-table pages below 36-bit PA. */
    const size_t ptBytes = (size_t)ELDEN_SNS_SMMU_PT_PAGES * 4096u;
    const IOOptionBits contigOpts =
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    st->ptDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, contigOpts, ptBytes, 0x0000fffffffff000ULL);
    if (!st->ptDesc || st->ptDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        printf("ELDEN-SNS-P2: PT alloc failed\n");
        return false;
    }
    IOByteCount ptSeg = 0;
    st->ptPa = st->ptDesc->getPhysicalSegment(0, &ptSeg, kIOMemoryMapperNone);
    st->ptVa = static_cast<uint64_t *>(st->ptDesc->getBytesNoCopy());
    if (!st->ptPa || !st->ptVa || ptSeg < ptBytes || (st->ptPa & 4095ULL)) {
        printf("ELDEN-SNS-P2: PT segment invalid pa=%#llx seg=%llu\n",
               (unsigned long long)st->ptPa, (unsigned long long)ptSeg);
        return false;
    }

    /* 2. Allocate 2 MiB DMA arena below 36-bit PA (try contiguous first, fallback scatter-gather). */
    bool contigArena = true;
    st->dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, contigOpts, ELDEN_SNS_SMMU_ARENA_BYTES, 0x0000fffffffff000ULL);
    if (!st->dmaDesc) {
        contigArena = false;
        st->dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, (IOOptionBits)kIODirectionInOut, ELDEN_SNS_SMMU_ARENA_BYTES, 0x0000fffffffff000ULL);
    }
    if (!st->dmaDesc || st->dmaDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        printf("ELDEN-SNS-P2: 2MiB DMA arena alloc failed\n");
        return false;
    }

    /* Zero via default WB mapping and clean+invalidate to PoC before creating WC mapping. */
    void *wbVa = st->dmaDesc->getBytesNoCopy();
    if (wbVa) {
        memset(wbVa, 0, ELDEN_SNS_SMMU_ARENA_BYTES);
        cleanInvalDcache(wbVa, ELDEN_SNS_SMMU_ARENA_BYTES);
    }
    st->dmaWcMap = st->dmaDesc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
    if (!st->dmaWcMap || !st->dmaWcMap->getVirtualAddress()) {
        printf("ELDEN-SNS-P2: 2MiB WC mapping failed\n");
        return false;
    }
    st->dmaVa = reinterpret_cast<uint8_t *>(st->dmaWcMap->getVirtualAddress());

    /* Collect physical page addresses for all 512 4K pages. */
    uint64_t *pagePas = static_cast<uint64_t *>(IOMallocData(sizeof(uint64_t) * ELDEN_SNS_SMMU_ARENA_PAGES));
    if (!pagePas) return false;
    uint32_t mappedPages = 0u;
    uint64_t byteOff = 0u;
    while (mappedPages < ELDEN_SNS_SMMU_ARENA_PAGES) {
        IOByteCount segLen = 0;
        addr64_t pa = st->dmaDesc->getPhysicalSegment(byteOff, &segLen, kIOMemoryMapperNone);
        if (!pa || !segLen || (pa & 4095ULL) || (segLen & 4095u)) {
            IOFreeData(pagePas, sizeof(uint64_t) * ELDEN_SNS_SMMU_ARENA_PAGES);
            printf("ELDEN-SNS-P2: DMA phys seg error off=%#llx pa=%#llx len=%llu\n",
                   (unsigned long long)byteOff, (unsigned long long)pa, (unsigned long long)segLen);
            return false;
        }
        uint64_t segPages = segLen / 4096u;
        for (uint64_t p = 0; p < segPages && mappedPages < ELDEN_SNS_SMMU_ARENA_PAGES; ++p) {
            pagePas[mappedPages++] = pa + p * 4096ULL;
        }
        byteOff += segLen;
    }

    const EldenSensorsSmmuIo sio = {
        st, smmuRd32, smmuRd64, smmuWr32, smmuWr64, armDsbSy, smmuFlushDcache
    };
    int rc = elden_sensors_smmu_setup(&st->smmu, &sio, st->ptVa, st->ptPa, ELDEN_SNS_SMMU_PT_PAGES,
                                      ELDEN_SNS_SMMU_IOVA_BASE, 0ULL, pagePas, ELDEN_SNS_SMMU_ARENA_PAGES);
    IOFreeData(pagePas, sizeof(uint64_t) * ELDEN_SNS_SMMU_ARENA_PAGES);

    EldenSensorsSmmuFaults flt = {};
    elden_sensors_smmu_read_faults(&st->smmu, &flt);
    printf("ELDEN-SNS-P2: smmu rc=%d cb=%u asid=%u slots=%u,%u,%u,%u contig=%u pt=%#llx gfsr=%#x fsr=%#x\n",
           rc, st->smmu.cb_index, st->smmu.asid,
           st->smmu.smr_slots[0], st->smmu.smr_slots[1], st->smmu.smr_slots[2], st->smmu.smr_slots[3],
           (unsigned)contigArena, (unsigned long long)st->ptPa, flt.gfsr, flt.cb_fsr);
    return rc == 0;
}

/* ---------------- FastRPC GLINK callbacks & transport ---------------- */

static void onFastRpcState(void *ctx, int up)
{
    auto *st = static_cast<SensorsState *>(ctx);
    __atomic_store_n(&st->frpcLinkUp, up, __ATOMIC_RELEASE);
    __atomic_fetch_add(&st->rspSeq, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->frpcLinkUp);
    thread_wakeup((event_t)&st->rspSeq);
}

static void onFastRpcRecv(void *ctx, const uint8_t *data, uint32_t len)
{
    auto *st = static_cast<SensorsState *>(ctx);
    EldenFastRpcRsp rsp = {};
    bool isFinal = false;
    __atomic_fetch_add(&st->frpcRxTotal, 1u, __ATOMIC_RELAXED);
    if (elden_fastrpc_parse_rsp(data, len, &rsp, &isFinal) != 0) return;
    if (!isFinal) {
        __atomic_fetch_add(&st->frpcRxEarly, 1u, __ATOMIC_RELAXED);
        return;
    }

    IOLockLock(st->frpcRspLock);
    if (st->rspCount == kRspSlots) {
        st->rspHead = (st->rspHead + 1u) % kRspSlots;
        --st->rspCount;
    }
    st->rspRing[st->rspTail] = rsp;
    st->rspTail = (st->rspTail + 1u) % kRspSlots;
    ++st->rspCount;
    IOLockUnlock(st->frpcRspLock);
    __atomic_fetch_add(&st->rspSeq, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->rspSeq);
}

static int frpcSendMsg(void *ctx, const uint8_t *msgBytes, uint32_t len)
{
    auto *st = static_cast<SensorsState *>(ctx);
    if (!st->frpcCh || !__atomic_load_n(&st->frpcLinkUp, __ATOMIC_ACQUIRE)) return -57;
    for (unsigned tries = 0u; tries < 50u; ++tries) {
        int rc = sheng_adsp_send(st->frpcCh, msgBytes, len);
        if (rc == 0) return 0;
        if (rc != -1) return rc;
        IOSleep(2);
    }
    return -16;
}

static int frpcWaitRsp(void *ctx, uint64_t wantCtx, uint32_t timeoutMs, int32_t *outRetval)
{
    auto *st = static_cast<SensorsState *>(ctx);
    uint64_t deadline = 0;
    if (timeoutMs > 0u) {
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    }
    uint64_t idleLogAt = 0;
    clock_interval_to_deadline(5000u, kMillisecondScale, &idleLogAt);
    bool idleLogged = false;

    for (;;) {
        uint32_t seqBefore = __atomic_load_n(&st->rspSeq, __ATOMIC_ACQUIRE);
        IOLockLock(st->frpcRspLock);
        for (unsigned scanned = 0u; scanned < st->rspCount; ++scanned) {
            unsigned idx = (st->rspHead + scanned) % kRspSlots;
            if (st->rspRing[idx].ctx == wantCtx) {
                int32_t rv = st->rspRing[idx].retval;
                for (unsigned k = scanned; k + 1u < st->rspCount; ++k) {
                    unsigned cur = (st->rspHead + k) % kRspSlots;
                    unsigned nxt = (st->rspHead + k + 1u) % kRspSlots;
                    st->rspRing[cur] = st->rspRing[nxt];
                }
                st->rspTail = (st->rspTail + kRspSlots - 1u) % kRspSlots;
                --st->rspCount;
                IOLockUnlock(st->frpcRspLock);
                if (outRetval) *outRetval = rv;
                return 0;
            }
        }
        IOLockUnlock(st->frpcRspLock);

        if (!__atomic_load_n(&st->frpcLinkUp, __ATOMIC_ACQUIRE) || st->rpc.stop_flag) return -57;
        uint64_t now = mach_absolute_time();
        if (timeoutMs > 0u && now >= deadline) return -110;
        if (timeoutMs == 0u && !idleLogged && now >= idleLogAt) {
            idleLogged = true;
            EldenSensorsSmmuFaults flt = {};
            elden_sensors_smmu_read_faults(&st->smmu, &flt);
            printf("ELDEN-SNS-FRPC: listener waiting (5s) calls=%u opens=%u std=%u errs=%u(enoent=%u,unexp=%u) rx=%u/%u gfsr=%#x fsr=%#x\n",
                   st->rpc.listener_calls, st->rpc.remotectl_opens, st->rpc.apps_std_calls,
                   st->rpc.apps_std_errors,
                   __atomic_load_n(&st->frpcEnoentCount, __ATOMIC_RELAXED),
                   __atomic_load_n(&st->frpcUnexpectedErrCount, __ATOMIC_RELAXED),
                   __atomic_load_n(&st->frpcRxTotal, __ATOMIC_RELAXED),
                   __atomic_load_n(&st->frpcRxEarly, __ATOMIC_RELAXED),
                   flt.gfsr, flt.cb_fsr);
        }
        uint32_t waitMs = 50u;
        if (timeoutMs > 0u) {
            uint64_t leftNs = 0;
            absolutetime_to_nanoseconds(deadline - now, &leftNs);
            waitMs = (uint32_t)(leftNs / 1000000ull);
            if (waitMs == 0u) waitMs = 1u;
            if (waitMs > 50u) waitMs = 50u;
        }
        assert_wait_timeout((event_t)&st->rspSeq, THREAD_UNINT, waitMs, kMillisecondScale);
        if (__atomic_load_n(&st->rspSeq, __ATOMIC_ACQUIRE) == seqBefore) {
            thread_block(THREAD_CONTINUE_NULL);
        } else {
            clear_wait(current_thread(), THREAD_AWAKENED);
        }
    }
}

static void frpcLogEvent(void *ctx, const EldenFastRpcLogEvent *ev)
{
    auto *st = static_cast<SensorsState *>(ctx);
    if (!ev) return;
    if (ev->kind == ELDEN_FRPC_LOG_METHOD_FIRST) {
        printf("ELDEN-SNS-FRPC: apps_std first m=%u in=%u(len0=%u) out=%u(len0=%u)\n",
               ev->method, ev->n_in, ev->in0_len, ev->n_out, ev->out0_len);
    } else if (ev->kind == ELDEN_FRPC_LOG_REMOTECTL) {
        printf("ELDEN-SNS-FRPC: remotectl open \"%s\" -> rc=%d (in=%u out=%u len0=%u/%u)\n",
               ev->text ? ev->text : "?", ev->result, ev->n_in, ev->n_out, ev->in0_len, ev->out0_len);
    } else if (ev->kind == ELDEN_FRPC_LOG_ERROR) {
        const bool expectedEnoent =
            (ev->result == ELDEN_AEE_EFAILED &&
             (ev->method == 19u || ev->method == 24u || ev->method == 31u));
        const bool expectedOptUnsup =
            (ev->result == ELDEN_AEE_EUNSUPPORTED && ev->method == 36u);
        if (expectedEnoent) {
            __atomic_fetch_add(&st->frpcEnoentCount, 1u, __ATOMIC_RELAXED);
        } else if (!expectedOptUnsup) {
            __atomic_fetch_add(&st->frpcUnexpectedErrCount, 1u, __ATOMIC_RELAXED);
        }
        if ((!expectedEnoent && !expectedOptUnsup) || st->verboseLog) {
            if (__atomic_fetch_add(&st->frpcErrLogged, 1u, __ATOMIC_RELAXED) < 24u) {
                printf("ELDEN-SNS-FRPC: err=%d h=%u m=%u in=%u(len0=%u) out=%u req=%u path=\"%s\"\n",
                       ev->result, ev->handle, ev->method, ev->n_in, ev->in0_len, ev->n_out, ev->out0_len,
                       ev->text ? ev->text : "");
            }
        }
    } else if (ev->kind == ELDEN_FRPC_LOG_FPRINT_STR && st->verboseLog) {
        printf("ELDEN-SNS-DSP: %s", ev->text ? ev->text : "");
    }
}

static void fastrpcListenerThread(void *arg, wait_result_t)
{
    auto *st = static_cast<SensorsState *>(arg);
    thread_set_thread_name(current_thread(), "elden-sns-frpc");
    elden_bind_ncc0(1);

    /* Wait up to 30 s for fastrpcglink-apps-dsp channel UP (event-driven wakeup). */
    {
        uint64_t linkDeadline = 0;
        clock_interval_to_deadline(30000u, kMillisecondScale, &linkDeadline);
        while (!__atomic_load_n(&st->frpcLinkUp, __ATOMIC_ACQUIRE)) {
            const uint64_t now = mach_absolute_time();
            if (now >= linkDeadline) break;
            uint64_t leftNs = 0;
            absolutetime_to_nanoseconds(linkDeadline - now, &leftNs);
            uint32_t waitMs = (uint32_t)(leftNs / 1000000ull);
            if (waitMs == 0u) waitMs = 1u;
            assert_wait_timeout((event_t)&st->frpcLinkUp, THREAD_UNINT, waitMs, kMillisecondScale);
            if (!__atomic_load_n(&st->frpcLinkUp, __ATOMIC_ACQUIRE)) {
                thread_block(THREAD_CONTINUE_NULL);
            } else {
                clear_wait(current_thread(), THREAD_AWAKENED);
            }
        }
    }
    if (!__atomic_load_n(&st->frpcLinkUp, __ATOMIC_ACQUIRE)) {
        printf("ELDEN-SNS-FRPC: fastrpcglink-apps-dsp UP timeout\n");
        thread_terminate(current_thread());
        return;
    }

    int32_t attachRv = -1;
    int rc = -1;
    unsigned attachTries = 0u;
    for (; attachTries < 30u; ++attachTries) {
        attachRv = -1;
        rc = elden_fastrpc_attach_sensors_pd(&st->rpc, 5000u, &attachRv);
        if (rc == 0 && attachRv == 0) break;
        if (attachTries == 0u || attachTries == 5u || attachTries == 29u) {
            printf("ELDEN-SNS-FRPC: INIT_ATTACH(PD=2) try=%u rc=%d rv=%#x\n",
                   attachTries, rc, (unsigned)attachRv);
        }
        IOSleep(500);
    }
    EldenSensorsSmmuFaults flt = {};
    elden_sensors_smmu_read_faults(&st->smmu, &flt);
    printf("ELDEN-SNS-FRPC: INIT_ATTACH(PD=2) tries=%u rc=%d rv=%d gfsr=%#x fsr=%#x far=%#llx\n",
           attachTries + 1u, rc, attachRv, flt.gfsr, flt.cb_fsr, (unsigned long long)flt.cb_far);
    if (rc != 0 || attachRv != 0) {
        thread_terminate(current_thread());
        return;
    }

    /* Register default reverse-RPC listener (exact hexagonrpcd rpcd.c:register_fastrpc_listener sequence). */
    uint32_t defHdl = 0u;
    int32_t regRv = -1;
    int regRc = elden_fastrpc_register_default_listener(&st->rpc, 5000u, &defHdl, &regRv);
    elden_sensors_smmu_read_faults(&st->smmu, &flt);
    printf("ELDEN-SNS-FRPC: default_listener rc=%d rv=%d hdl=%#x gfsr=%#x fsr=%#x\n",
           regRc, regRv, defHdl, flt.gfsr, flt.cb_fsr);

    /* Initialize adsp_listener2 BEFORE entering adsp_listener_next2 loop (hexagonrpcd listener.c:167). */
    int32_t init2Rv = -1;
    int init2Rc = elden_fastrpc_listener_init2(&st->rpc, 5000u, &init2Rv);
    st->rpc.listener_init2_tried = true;
    printf("ELDEN-SNS-FRPC: listener_init2 rc=%d rv=%d rx=%u early=%u\n",
           init2Rc, init2Rv,
           __atomic_load_n(&st->frpcRxTotal, __ATOMIC_RELAXED),
           __atomic_load_n(&st->frpcRxEarly, __ATOMIC_RELAXED));
    if (init2Rc != 0 || init2Rv != 0) {
        thread_terminate(current_thread());
        return;
    }

    /* Blocking reverse-RPC listener loop (timeout=0 waits indefinitely without duplicating next2!). */
    while (!st->rpc.stop_flag && __atomic_load_n(&st->frpcLinkUp, __ATOMIC_ACQUIRE)) {
        int stepRc = elden_fastrpc_listener_step(&st->rpc, 0u);
        if (stepRc != 0) {
            elden_sensors_smmu_read_faults(&st->smmu, &flt);
            printf("ELDEN-SNS-FRPC: listener step err=%d calls=%u std=%u errs=%u gfsr=%#x fsr=%#x\n",
                   stepRc, st->rpc.listener_calls, st->rpc.apps_std_calls, st->rpc.apps_std_errors,
                   flt.gfsr, flt.cb_fsr);
            if (!__atomic_load_n(&st->frpcLinkUp, __ATOMIC_ACQUIRE)) break;
            IOSleep(200);
        }
    }
    thread_terminate(current_thread());
}

/* ---------------- IPCRTR / QRTR / SSC (svc 400) ---------------- */

static int qrtrSendCb(void *ctx, const uint8_t *packet, uint32_t length)
{
    auto *st = static_cast<SensorsState *>(ctx);
    if (!st->ipcrtrCh) return -1;
    return sheng_adsp_send(st->ipcrtrCh, packet, length) ? -1 : 0;
}

static void locatorCb(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                      const uint8_t *data, uint32_t length)
{
    auto *st = static_cast<SensorsState *>(ctx);
    __atomic_fetch_add(&st->locReqs, 1u, __ATOMIC_RELAXED);
    uint8_t answer[480];
    uint32_t n = qcom_servloc_answer(kDomains, (unsigned)(sizeof(kDomains) / sizeof(kDomains[0])),
                                     data, length, answer, sizeof(answer));
    if (n && qcom_qrtr_send_data(q, port, node, from, answer, n) == 0) {
        __atomic_fetch_add(&st->locAns, 1u, __ATOMIC_RELAXED);
    }
}

static void enqueueSample(SensorsState *st, bool isGyro, const uint32_t rawBits[3], uint64_t ts)
{
    IOLockLock(st->sampleLock);
    if (st->sCount == kSampleRingSlots) {
        /* Drop oldest sample so HID consumer always gets freshest motion data. */
        st->sHead = (st->sHead + 1u) % kSampleRingSlots;
        --st->sCount;
        __atomic_fetch_add(&st->sampleDrops, 1u, __ATOMIC_RELAXED);
    }
    SampleItem &it = st->samples[st->sTail];
    it.isGyro     = isGyro ? 1u : 0u;
    it.rawBits[0] = rawBits[0];
    it.rawBits[1] = rawBits[1];
    it.rawBits[2] = rawBits[2];
    it.hostTs     = ts;
    st->sTail = (st->sTail + 1u) % kSampleRingSlots;
    ++st->sCount;
    IOLockUnlock(st->sampleLock);
    __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->sampleWake);
}

static void enqueueAlsSample(SensorsState *st, uint32_t luxBits, uint32_t adcBits,
                             uint32_t count, int64_t status, uint64_t ts)
{
    IOLockLock(st->sampleLock);
    st->alsPending.luxBits = luxBits;
    st->alsPending.adcBits = adcBits;
    st->alsPending.count   = count;
    st->alsPending.status  = (int32_t)status;
    st->alsPending.hostTs  = ts;
    st->alsPendingValid    = true;
    IOLockUnlock(st->sampleLock);
    __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->sampleWake);
}

static void enqueueHallSample(SensorsState *st, uint32_t msgId, uint32_t rawBits,
                              int32_t protoType, int64_t status, uint64_t ts)
{
    IOLockLock(st->sampleLock);
    if (st->hCount == kHallRingSlots) {
        st->hHead = (st->hHead + 1u) % kHallRingSlots;
        --st->hCount;
    }
    HallSampleItem &it = st->hallRing[st->hTail];
    it.msgId     = msgId;
    it.rawBits   = rawBits;
    it.protoType = protoType;
    it.status    = (int32_t)status;
    it.hostTs    = ts;
    st->hTail = (st->hTail + 1u) % kHallRingSlots;
    ++st->hCount;
    IOLockUnlock(st->sampleLock);
    __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->sampleWake);
}

static void enqueueMagSample(SensorsState *st, const uint32_t rawBits[3], int64_t status, uint64_t ts)
{
    IOLockLock(st->sampleLock);
    if (st->mCount == kMagRingSlots) {
        st->mHead = (st->mHead + 1u) % kMagRingSlots;
        --st->mCount;
        __atomic_fetch_add(&st->magDrops, 1u, __ATOMIC_RELAXED);
    }
    MagSampleItem &it = st->magRing[st->mTail];
    it.rawBits[0] = rawBits[0];
    it.rawBits[1] = rawBits[1];
    it.rawBits[2] = rawBits[2];
    it.status     = (int32_t)status;
    it.hostTs     = ts;
    st->mTail = (st->mTail + 1u) % kMagRingSlots;
    ++st->mCount;
    IOLockUnlock(st->sampleLock);
    __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->sampleWake);
}

static void enqueueProxSample(SensorsState *st, uint32_t msgId, int64_t proxType,
                              uint64_t rawAdc, int64_t status, uint64_t ts)
{
    IOLockLock(st->sampleLock);
    if (st->pCount == kProxRingSlots) {
        st->pHead = (st->pHead + 1u) % kProxRingSlots;
        --st->pCount;
    }
    ProxSampleItem &it = st->proxRing[st->pTail];
    it.msgId    = msgId;
    it.status   = (int32_t)status;
    it.proxType = proxType;
    it.rawAdc   = rawAdc;
    it.hostTs   = ts;
    st->pTail = (st->pTail + 1u) % kProxRingSlots;
    ++st->pCount;
    IOLockUnlock(st->sampleLock);
    __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->sampleWake);
}

/* Decode Qualcomm sns_hall_event { required sns_hall_event_type hall_event_type = 1; required status = 2; }. */
static int parseHallProtoEvent(const uint8_t *p, uint32_t n, int32_t *outType, int64_t *outStatus)
{
    SpbIn in;
    uint32_t field = 0u, wire = 0u;
    int r = 0;
    bool hasType = false;
    int64_t evType = 0;
    int64_t status = -1;
    spb_in(&in, p, n);
    while ((r = spb_next(&in, &field, &wire)) == 1) {
        uint64_t v = 0u;
        if (field == 1u && wire == SPB_VARINT) {
            if (spb_varint_value(&in, wire, &v)) return -1;
            evType = (int64_t)v;
            hasType = true;
        } else if (field == 2u && wire == SPB_VARINT) {
            if (spb_varint_value(&in, wire, &v)) return -1;
            status = (int64_t)v;
        } else if (spb_skip(&in, wire)) {
            return -1;
        }
    }
    if (r < 0 || !hasType) return -1;
    *outType   = (int32_t)evType;
    *outStatus = status;
    return 0;
}

static void sscClientCb(void *ctx, QcomQrtr *, uint32_t, uint32_t, uint32_t,
                        const uint8_t *data, uint32_t length)
{
    auto *st = static_cast<SensorsState *>(ctx);
    SscQmi m = {};
    if (ssc_qmi_parse(data, length, &m) != 0) return;
    if (m.type != SSC_QMI_INDICATION ||
        (m.message != SSC_QMI_REPORT && m.message != SSC_QMI_JUMBO_REPORT)) {
        return;
    }

    int hasCli = 0;
    uint64_t cliId = 0;
    const uint8_t *evMsg = nullptr;
    uint32_t evLen = 0;
    if (ssc_qmi_report(&m, &hasCli, &cliId, &evMsg, &evLen) != 0) return;

    SscEvents evs = {};
    if (ssc_events_open(&evs, evMsg, evLen) != 0) return;

    const uint64_t nowTs = mach_absolute_time();
    SscEvent ev = {};
    while (ssc_events_next(&evs, &ev) == 1) {
        if (ev.msg_id == SSC_MSG_SUID_EVENT) {
            SscSuidEvent se = {};
            if (ssc_parse_suid_event(ev.payload, ev.length, &se) == 0) {
                if (se.count > 0u) {
                    bool suidAdded = false;
                    if (strcmp(se.data_type, "accel") == 0 && !st->hasAccelSuid) {
                        st->accelSuid = se.suid[0];
                        __atomic_store_n(&st->hasAccelSuid, true, __ATOMIC_RELEASE);
                        suidAdded = true;
                        printf("ELDEN-SNS-P2: SUID accel=%016llx:%016llx (cnt=%u)\n",
                               (unsigned long long)se.suid[0].high, (unsigned long long)se.suid[0].low, se.count);
                    } else if (strcmp(se.data_type, "gyro") == 0 && !st->hasGyroSuid) {
                        st->gyroSuid = se.suid[0];
                        __atomic_store_n(&st->hasGyroSuid, true, __ATOMIC_RELEASE);
                        suidAdded = true;
                        printf("ELDEN-SNS-P2: SUID gyro=%016llx:%016llx (cnt=%u)\n",
                               (unsigned long long)se.suid[0].high, (unsigned long long)se.suid[0].low, se.count);
                    } else if (strcmp(se.data_type, "ambient_light") == 0 && !st->hasAlsSuid) {
                        st->alsSuid = se.suid[0];
                        __atomic_store_n(&st->hasAlsSuid, true, __ATOMIC_RELEASE);
                        suidAdded = true;
                        printf("ELDEN-SNS-P2: SUID ambient_light=%016llx:%016llx (cnt=%u)\n",
                               (unsigned long long)se.suid[0].high, (unsigned long long)se.suid[0].low, se.count);
                    } else if (strcmp(se.data_type, "hall") == 0 && !st->hasHallSuid) {
                        st->hallSuid = se.suid[0];
                        __atomic_store_n(&st->hasHallSuid, true, __ATOMIC_RELEASE);
                        suidAdded = true;
                        printf("ELDEN-SNS-P2: SUID hall=%016llx:%016llx (cnt=%u)\n",
                               (unsigned long long)se.suid[0].high, (unsigned long long)se.suid[0].low, se.count);
                    } else if (strcmp(se.data_type, "mag") == 0 && !st->hasMagSuid) {
                        st->magSuid = se.suid[0];
                        __atomic_store_n(&st->hasMagSuid, true, __ATOMIC_RELEASE);
                        suidAdded = true;
                        printf("ELDEN-SNS-P2: SUID mag=%016llx:%016llx (cnt=%u)\n",
                               (unsigned long long)se.suid[0].high, (unsigned long long)se.suid[0].low, se.count);
                    } else if (strcmp(se.data_type, "proximity") == 0 && !st->hasProxSuid) {
                        st->proxSuid = se.suid[0];
                        __atomic_store_n(&st->hasProxSuid, true, __ATOMIC_RELEASE);
                        suidAdded = true;
                        printf("ELDEN-SNS-P2: SUID proximity=%016llx:%016llx (cnt=%u)\n",
                               (unsigned long long)se.suid[0].high, (unsigned long long)se.suid[0].low, se.count);
                    }
                    if (suidAdded) {
                        __atomic_fetch_add(&st->initWakeSeq, 1u, __ATOMIC_RELEASE);
                        thread_wakeup((event_t)&st->initWakeSeq);
                    }
                } else {
                    const uint32_t emptyIdx = __atomic_fetch_add(&st->suidEmptyCount, 1u, __ATOMIC_RELAXED);
                    if (st->verboseLog && emptyIdx < 12u) {
                        printf("ELDEN-SNS-P2: SUID empty type=\"%s\" cnt=0\n", se.data_type);
                    }
                }
            }
        } else if (ev.msg_id == SSC_MSG_ATTR_EVENT && evs.has_suid) {
            bool isAls  = st->hasAlsSuid  && ssc_suid_equal(&evs.suid, &st->alsSuid);
            bool isHall = st->hasHallSuid && ssc_suid_equal(&evs.suid, &st->hallSuid);
            bool isMag  = st->hasMagSuid  && ssc_suid_equal(&evs.suid, &st->magSuid);
            bool isProx = st->hasProxSuid && ssc_suid_equal(&evs.suid, &st->proxSuid);
            if (isAls || isHall || isMag || isProx) {
                SscAttrs attrs;
                ssc_attrs_clear(&attrs);
                if (ssc_parse_attr_event(ev.payload, ev.length, &attrs) == 0) {
                    bool attrUpdated = false;
                    if (isAls && attrs.stream_type >= 0) {
                        __atomic_store_n(&st->alsStreamType, (int)attrs.stream_type, __ATOMIC_RELEASE);
                        attrUpdated = true;
                    }
                    if (isHall && attrs.stream_type >= 0) {
                        __atomic_store_n(&st->hallStreamType, (int)attrs.stream_type, __ATOMIC_RELEASE);
                        attrUpdated = true;
                    }
                    if (isMag && attrs.stream_type >= 0) {
                        __atomic_store_n(&st->magStreamType, (int)attrs.stream_type, __ATOMIC_RELEASE);
                        attrUpdated = true;
                    }
                    if (isProx && attrs.stream_type >= 0) {
                        __atomic_store_n(&st->proxStreamType, (int)attrs.stream_type, __ATOMIC_RELEASE);
                        attrUpdated = true;
                    }
                    if (attrUpdated) {
                        __atomic_fetch_add(&st->initWakeSeq, 1u, __ATOMIC_RELEASE);
                        thread_wakeup((event_t)&st->initWakeSeq);
                    }
                    const char *tag = isAls ? "als" : (isHall ? "hall" : (isMag ? "mag" : "prox"));
                    printf("ELDEN-SNS-P2: ATTR %s name=\"%s\" vendor=\"%s\" api=\"%s\" stream=%lld dri=%d rates=%u\n",
                           tag, attrs.name, attrs.vendor, attrs.api,
                           (long long)attrs.stream_type, attrs.dri, attrs.rate_count);
                }
            }
        } else if (ev.msg_id == SSC_MSG_SENSOR_EVENT && evs.has_suid) {
            SscSensorEvent sev = {};
            if (ssc_parse_sensor_event(ev.payload, ev.length, &sev) == 0) {
                if (st->hasAccelSuid && ssc_suid_equal(&evs.suid, &st->accelSuid)) {
                    if (sev.count >= 3u) {
                        __atomic_fetch_add(&st->accelRxCount, 1u, __ATOMIC_RELAXED);
                        enqueueSample(st, false, sev.data, nowTs);
                    }
                } else if (st->hasGyroSuid && ssc_suid_equal(&evs.suid, &st->gyroSuid)) {
                    if (sev.count >= 3u) {
                        __atomic_fetch_add(&st->gyroRxCount, 1u, __ATOMIC_RELAXED);
                        enqueueSample(st, true, sev.data, nowTs);
                    }
                } else if (st->hasAlsSuid && ssc_suid_equal(&evs.suid, &st->alsSuid)) {
                    if (sev.count >= 1u) {
                        __atomic_fetch_add(&st->alsRxCount, 1u, __ATOMIC_RELAXED);
                        uint32_t adcBits = (sev.count >= 2u) ? sev.data[1] : 0u;
                        enqueueAlsSample(st, sev.data[0], adcBits, sev.count, sev.status, nowTs);
                    }
                } else if (st->hasHallSuid && ssc_suid_equal(&evs.suid, &st->hallSuid)) {
                    if (sev.count >= 1u) {
                        __atomic_fetch_add(&st->hallRxCount, 1u, __ATOMIC_RELAXED);
                        enqueueHallSample(st, ev.msg_id, sev.data[0], -1, sev.status, nowTs);
                    }
                } else if (st->hasMagSuid && ssc_suid_equal(&evs.suid, &st->magSuid)) {
                    if (sev.count >= 3u) {
                        __atomic_fetch_add(&st->magRxCount, 1u, __ATOMIC_RELAXED);
                        enqueueMagSample(st, sev.data, sev.status, nowTs);
                    }
                }
            }
        } else if ((ev.msg_id == kSscMsgHallEvent770 || ev.msg_id == kSscMsgHallEvent769) &&
                   evs.has_suid && st->hasHallSuid && ssc_suid_equal(&evs.suid, &st->hallSuid)) {
            int32_t ptype = -1;
            int64_t pstat = -1;
            if (parseHallProtoEvent(ev.payload, ev.length, &ptype, &pstat) == 0) {
                __atomic_fetch_add(&st->hallRxCount, 1u, __ATOMIC_RELAXED);
                enqueueHallSample(st, ev.msg_id, 0u, ptype, pstat, nowTs);
            }
        } else if ((ev.msg_id == SSC_MSG_PROXIMITY_EVENT || ev.msg_id == SSC_MSG_PROXIMITY_RECURRENT) &&
                   evs.has_suid && st->hasProxSuid && ssc_suid_equal(&evs.suid, &st->proxSuid)) {
            SscProximityEvent pev = {};
            if (ssc_parse_proximity_event(ev.payload, ev.length, &pev) == 0) {
                __atomic_fetch_add(&st->proxRxCount, 1u, __ATOMIC_RELAXED);
                enqueueProxSample(st, ev.msg_id, pev.type, pev.raw_adc, pev.status, nowTs);
            }
        } else if (ev.msg_id == SSC_MSG_ERROR_EVENT) {
            int64_t errVal = -1;
            if (ssc_parse_error_event(ev.payload, ev.length, &errVal) == 0) {
                if (__atomic_fetch_add(&st->sscErrLogged, 1u, __ATOMIC_RELAXED) < 16u) {
                    printf("ELDEN-SNS-P2: SSC error_event err=%lld suid=%016llx:%016llx\n",
                           (long long)errVal,
                           (unsigned long long)evs.suid.high, (unsigned long long)evs.suid.low);
                }
                if (evs.has_suid && st->hasAlsSuid && ssc_suid_equal(&evs.suid, &st->alsSuid) &&
                    !st->alsFallbackTried && !st->alsPaused) {
                    __atomic_fetch_or(&st->rateDirtyMask, kRateDirtyAlsFallback, __ATOMIC_ACQ_REL);
                    __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
                    thread_wakeup((event_t)&st->sampleWake);
                }
            }
        } else if (evs.has_suid && ev.msg_id != SSC_MSG_PHYSICAL_CONFIG_EVENT && ev.msg_id != SSC_MSG_CAL_EVENT) {
            bool isAls  = st->hasAlsSuid  && ssc_suid_equal(&evs.suid, &st->alsSuid);
            bool isHall = st->hasHallSuid && ssc_suid_equal(&evs.suid, &st->hallSuid);
            bool isMag  = st->hasMagSuid  && ssc_suid_equal(&evs.suid, &st->magSuid);
            bool isProx = st->hasProxSuid && ssc_suid_equal(&evs.suid, &st->proxSuid);
            if ((isAls || isHall || isMag || isProx) && __atomic_fetch_add(&st->unknownEvLogged, 1u, __ATOMIC_RELAXED) < 10u) {
                uint32_t b0 = (ev.length >= 1u) ? ev.payload[0] : 0u;
                uint32_t b1 = (ev.length >= 2u) ? ev.payload[1] : 0u;
                uint32_t b2 = (ev.length >= 3u) ? ev.payload[2] : 0u;
                uint32_t b3 = (ev.length >= 4u) ? ev.payload[3] : 0u;
                const char *tag = isAls ? "als" : (isHall ? "hall" : (isMag ? "mag" : "prox"));
                printf("ELDEN-SNS-P2: %s unhandled mid=%u len=%u bytes=%02x%02x%02x%02x\n",
                       tag, ev.msg_id, ev.length, b0, b1, b2, b3);
            }
        }
    }
}

static void onIpcrtrState(void *ctx, int up)
{
    auto *st = static_cast<SensorsState *>(ctx);
    __atomic_store_n(&st->ipcrtrLinkUp, up, __ATOMIC_RELEASE);
    if (up) {
        IOLockLock(st->qrtrLock);
        st->qrtr.hello_sent     = 0;
        st->qrtr.hello_received = 0;
        st->qrtr.remote_count   = 0;
        st->qrtr.remote_node    = QCOM_QRTR_NODE_BROADCAST;
        qcom_qrtr_start(&st->qrtr);
        IOLockUnlock(st->qrtrLock);
    }
}

static void onIpcrtrRecv(void *ctx, const uint8_t *data, uint32_t length)
{
    auto *st = static_cast<SensorsState *>(ctx);
    IOLockLock(st->qrtrLock);
    const bool hadSsc = (qcom_qrtr_find_remote(&st->qrtr, kSscClientSvc) >= 0);
    (void)qcom_qrtr_receive(&st->qrtr, data, length);
    const bool hasSsc = (qcom_qrtr_find_remote(&st->qrtr, kSscClientSvc) >= 0);
    IOLockUnlock(st->qrtrLock);
    if (!hadSsc && hasSsc) {
        __atomic_fetch_add(&st->initWakeSeq, 1u, __ATOMIC_RELEASE);
        thread_wakeup((event_t)&st->initWakeSeq);
    }
}

static bool findSsc400(SensorsState *st, uint32_t *outNode, uint32_t *outPort)
{
    IOLockLock(st->qrtrLock);
    int idx = qcom_qrtr_find_remote(&st->qrtr, kSscClientSvc);
    bool ok = (idx >= 0);
    if (ok) {
        *outNode = st->qrtr.remote[idx].node;
        *outPort = st->qrtr.remote[idx].port;
    }
    IOLockUnlock(st->qrtrLock);
    return ok;
}

static int sendSscSuidsReq(SensorsState *st, uint32_t node, uint32_t port, const char *typeName)
{
    uint8_t payload[64], req[128], qmi[192];
    uint32_t plen = ssc_build_suid_req(payload, sizeof(payload), typeName, 1, 1);
    uint32_t rlen = plen ? ssc_build_request(req, sizeof(req), &ssc_suid_lookup, SSC_MSG_SUID_REQ,
                                             SSC_DELIVERY_WAKEUP, payload, plen, -1) : 0u;
    uint16_t txn = ++st->sscTxn;
    uint32_t qlen = rlen ? ssc_build_qmi_request(qmi, sizeof(qmi), txn, req, rlen, 0) : 0u;
    if (!qlen) return -22;
    IOLockLock(st->qrtrLock);
    int rc = qcom_qrtr_send_data(&st->qrtr, kSscClientPort, node, port, qmi, qlen);
    IOLockUnlock(st->qrtrLock);
    return rc;
}

static int sendSscEmptyReq(SensorsState *st, uint32_t node, uint32_t port,
                           const SscSuid *suid, uint32_t msgId, uint32_t delivery);

static int sendSscRateConfig(SensorsState *st, uint32_t node, uint32_t port,
                             const SscSuid *suid, uint32_t intervalUs)
{
    uint32_t clampedUs = elden_sns_clamp_interval_us(intervalUs);
    if (clampedUs == 0u) {
        return sendSscEmptyReq(st, node, port, suid, SSC_MSG_DISABLE_REQ, SSC_DELIVERY_NO_WAKEUP);
    }
    uint32_t hz = (1000000u + clampedUs / 2u) / clampedUs;
    if (hz < 10u) hz = 10u;
    if (hz > 200u) hz = 200u;
    uint32_t rateBits = elden_sns_hz_to_f32bits(hz);

    uint8_t payload[32], req[128], qmi[192];
    uint32_t plen = ssc_build_sensor_config(payload, sizeof(payload), rateBits);
    uint32_t rlen = plen ? ssc_build_request(req, sizeof(req), suid, SSC_MSG_SENSOR_CONFIG,
                                             SSC_DELIVERY_NO_WAKEUP, payload, plen, -1) : 0u;
    uint16_t txn = ++st->sscTxn;
    uint32_t qlen = rlen ? ssc_build_qmi_request(qmi, sizeof(qmi), txn, req, rlen, 0) : 0u;
    if (!qlen) return -22;

    IOLockLock(st->qrtrLock);
    int rc = qcom_qrtr_send_data(&st->qrtr, kSscClientPort, node, port, qmi, qlen);
    IOLockUnlock(st->qrtrLock);
    return rc;
}

static int sendSscEmptyReq(SensorsState *st, uint32_t node, uint32_t port,
                           const SscSuid *suid, uint32_t msgId, uint32_t delivery)
{
    uint8_t req[128], qmi[192];
    uint32_t rlen = ssc_build_request(req, sizeof(req), suid, msgId, delivery, nullptr, 0u, -1);
    uint16_t txn = ++st->sscTxn;
    uint32_t qlen = rlen ? ssc_build_qmi_request(qmi, sizeof(qmi), txn, req, rlen, 0) : 0u;
    if (!qlen) return -22;
    IOLockLock(st->qrtrLock);
    int rc = qcom_qrtr_send_data(&st->qrtr, kSscClientPort, node, port, qmi, qlen);
    IOLockUnlock(st->qrtrLock);
    return rc;
}

static int sendSscAlsRateConfig(SensorsState *st, uint32_t node, uint32_t port,
                                const SscSuid *suid, uint32_t intervalUs)
{
    uint32_t hz = elden_als_interval_to_hz(intervalUs);
    if (hz == 0u) {
        return sendSscEmptyReq(st, node, port, suid, SSC_MSG_DISABLE_REQ, SSC_DELIVERY_NO_WAKEUP);
    }
    uint32_t rateBits = elden_sns_hz_to_f32bits(hz);

    uint8_t payload[32], req[128], qmi[192];
    uint32_t plen = ssc_build_sensor_config(payload, sizeof(payload), rateBits);
    uint32_t rlen = plen ? ssc_build_request(req, sizeof(req), suid, SSC_MSG_SENSOR_CONFIG,
                                             SSC_DELIVERY_NO_WAKEUP, payload, plen, -1) : 0u;
    uint16_t txn = ++st->sscTxn;
    uint32_t qlen = rlen ? ssc_build_qmi_request(qmi, sizeof(qmi), txn, req, rlen, 0) : 0u;
    if (!qlen) return -22;

    IOLockLock(st->qrtrLock);
    int rc = qcom_qrtr_send_data(&st->qrtr, kSscClientPort, node, port, qmi, qlen);
    IOLockUnlock(st->qrtrLock);
    return rc;
}

static int sendSscMagRateConfig(SensorsState *st, uint32_t node, uint32_t port,
                                const SscSuid *suid, uint32_t intervalUs)
{
    uint32_t hz = elden_mag_interval_to_hz(intervalUs);
    if (hz == 0u) {
        return sendSscEmptyReq(st, node, port, suid, SSC_MSG_DISABLE_REQ, SSC_DELIVERY_NO_WAKEUP);
    }
    uint32_t rateBits = elden_sns_hz_to_f32bits(hz);

    uint8_t payload[32], req[128], qmi[192];
    uint32_t plen = ssc_build_sensor_config(payload, sizeof(payload), rateBits);
    uint32_t rlen = plen ? ssc_build_request(req, sizeof(req), suid, SSC_MSG_SENSOR_CONFIG,
                                             SSC_DELIVERY_NO_WAKEUP, payload, plen, -1) : 0u;
    uint16_t txn = ++st->sscTxn;
    uint32_t qlen = rlen ? ssc_build_qmi_request(qmi, sizeof(qmi), txn, req, rlen, 0) : 0u;
    if (!qlen) return -22;

    IOLockLock(st->qrtrLock);
    int rc = qcom_qrtr_send_data(&st->qrtr, kSscClientPort, node, port, qmi, qlen);
    IOLockUnlock(st->qrtrLock);
    return rc;
}

/* ---------------- Rate callbacks & HID publishing ---------------- */

static void onAccelRateChange(void *ctx, uint32_t intervalUs)
{
    auto *st = static_cast<SensorsState *>(ctx);
    __atomic_store_n(&st->accelIntervalUs, intervalUs, __ATOMIC_RELEASE);
    __atomic_fetch_or(&st->rateDirtyMask, kRateDirtyAccel, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->sampleWake);
}

static void onGyroRateChange(void *ctx, uint32_t intervalUs)
{
    auto *st = static_cast<SensorsState *>(ctx);
    __atomic_store_n(&st->gyroIntervalUs, intervalUs, __ATOMIC_RELEASE);
    __atomic_fetch_or(&st->rateDirtyMask, kRateDirtyGyro, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->sampleWake);
}

static void onAlsRateChange(void *ctx, uint32_t intervalUs)
{
    auto *st = static_cast<SensorsState *>(ctx);
    __atomic_store_n(&st->alsIntervalUs, intervalUs, __ATOMIC_RELEASE);
    __atomic_fetch_or(&st->rateDirtyMask, kRateDirtyAls, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->sampleWake);
}

static void onMagRateChange(void *ctx, uint32_t intervalUs)
{
    auto *st = static_cast<SensorsState *>(ctx);
    __atomic_store_n(&st->magIntervalUs, intervalUs, __ATOMIC_RELEASE);
    __atomic_fetch_or(&st->rateDirtyMask, kRateDirtyMag, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->sampleWake);
}

static IOService *waitForHidResource(unsigned timeoutMs)
{
    for (unsigned elapsed = 0u; elapsed < timeoutMs; elapsed += 100u) {
        OSDictionary *match = IOService::serviceMatching("IOHIDResource");
        IOService *svc = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (svc) return svc;
        IOSleep(100);
    }
    return nullptr;
}

static void publishHidServices(SensorsState *st)
{
    st->hidResource = waitForHidResource(30000u);
    if (!st->hidResource) {
        printf("ELDEN-SNS-P2: IOHIDResource timeout\n");
        return;
    }
    int rreg = elden_sensor_services_register();
    if (rreg != 0) {
        printf("ELDEN-SNS-P2: service metaclass register failed rc=%d\n", rreg);
        return;
    }

    if (st->hasAccelSuid) {
        IOService *svc = elden_accel_service_create(onAccelRateChange, st);
        bool att = svc && svc->attach(st->hidResource);
        bool ok  = att && svc->start(st->hidResource);
        if (ok) {
            st->accelSvc = svc;
        } else {
            if (att) svc->detach(st->hidResource);
            OSSafeReleaseNULL(svc);
        }
        printf("ELDEN-SNS-P2: accel HID attach=%u start=%u\n", (unsigned)att, (unsigned)ok);
    }

    if (st->hasGyroSuid) {
        IOService *svc = elden_gyro_service_create(onGyroRateChange, st);
        bool att = svc && svc->attach(st->hidResource);
        bool ok  = att && svc->start(st->hidResource);
        if (ok) {
            st->gyroSvc = svc;
        } else {
            if (att) svc->detach(st->hidResource);
            OSSafeReleaseNULL(svc);
        }
        printf("ELDEN-SNS-P2: gyro HID attach=%u start=%u\n", (unsigned)att, (unsigned)ok);
    }

    if (st->hasAlsSuid) {
        IOService *svc = elden_als_service_create(onAlsRateChange, st);
        bool att = svc && svc->attach(st->hidResource);
        bool ok  = att && svc->start(st->hidResource);
        if (ok) {
            st->alsSvc = svc;
        } else {
            if (att) svc->detach(st->hidResource);
            OSSafeReleaseNULL(svc);
        }
        printf("ELDEN-SNS-P2: als HID attach=%u start=%u\n", (unsigned)att, (unsigned)ok);
    }

    if (st->hasHallSuid) {
        IOService *svc = elden_hall_service_create();
        bool att = svc && svc->attach(st->hidResource);
        bool ok  = att && svc->start(st->hidResource);
        if (ok) {
            st->hallSvc = svc;
        } else {
            if (att) svc->detach(st->hidResource);
            OSSafeReleaseNULL(svc);
        }
        printf("ELDEN-SNS-P2: hall HID attach=%u start=%u mode=%u\n",
               (unsigned)att, (unsigned)ok, st->hallMode);
    }

    if (st->hasMagSuid && st->magEnabled) {
        IOService *svc = elden_mag_service_create(onMagRateChange, st);
        bool att = svc && svc->attach(st->hidResource);
        bool ok  = att && svc->start(st->hidResource);
        if (ok) {
            st->magSvc = svc;
        } else {
            if (att) svc->detach(st->hidResource);
            OSSafeReleaseNULL(svc);
        }
        printf("ELDEN-SNS-P2: mag HID attach=%u start=%u axis=%#x\n",
               (unsigned)att, (unsigned)ok, st->magAxisMask);
    }

    if (st->hasProxSuid) {
        if (st->proxMode >= 1u) {
            IOService *svc = elden_prox_service_create();
            bool att = svc && svc->attach(st->hidResource);
            bool ok  = att && svc->start(st->hidResource);
            if (ok) {
                st->proxSvc = svc;
            } else {
                if (att) svc->detach(st->hidResource);
                OSSafeReleaseNULL(svc);
            }
            printf("ELDEN-SNS-P2: prox HID attach=%u start=%u mode=%u\n",
                   (unsigned)att, (unsigned)ok, st->proxMode);
        } else {
            /* Safe default (sns-prox=0): do NOT publish EldenProximityService so backboardd never suppresses touch. */
            printf("ELDEN-SNS-P2: prox HID suppressed (safe log-only mode=0)\n");
        }
    }
}

/* ---------------- Main orchestrator + HID dispatch thread ---------------- */

static void sensorsMainThread(void *arg, wait_result_t)
{
    auto *st = static_cast<SensorsState *>(arg);
    thread_set_thread_name(current_thread(), "elden-sns-p2");
    elden_bind_ncc0(1);

    /* 1. Register both ADSP GLINK channels early (25 ms retry loop catches AdspProbe gClients before ADSP boots). */
    qcom_qrtr_init(&st->qrtr, kLocalNode, qrtrSendCb, st);
    qcom_qrtr_add_service(&st->qrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, kLocatorPort, locatorCb, st);
    qcom_qrtr_add_service(&st->qrtr, 0u, 0u, kSscClientPort, sscClientCb, st);

    static const ShengAdspClient kFrpcClient   = { onFastRpcState, onFastRpcRecv };
    static const ShengAdspClient kIpcrtrClient = { onIpcrtrState,  onIpcrtrRecv  };
    unsigned regMs = 0u;
    for (; regMs < 60000u; regMs += 25u) {
        if (!st->frpcCh)   st->frpcCh   = sheng_adsp_channel("fastrpcglink-apps-dsp", 512u, 12u, 0, &kFrpcClient, st);
        if (!st->ipcrtrCh) st->ipcrtrCh = sheng_adsp_channel("IPCRTR", 2048u, 12u, 0, &kIpcrtrClient, st);
        if (st->frpcCh && st->ipcrtrCh) break;
        IOSleep(25);
    }
    printf("ELDEN-SNS-P2: mode=%u glink reg=%ums frpc=%u ipcrtr=%u axis=%#x gdeg=%u mag=%u mag_axis=%#x prox=%u\n",
           st->mode, regMs, (unsigned)(st->frpcCh != nullptr), (unsigned)(st->ipcrtrCh != nullptr),
           st->axisMask, (unsigned)st->gyroDeg, (unsigned)st->magEnabled, st->magAxisMask, st->proxMode);
    if (!st->frpcCh || !st->ipcrtrCh) {
        thread_terminate(current_thread());
        return;
    }

    /* 2. Wait for 24B156 Data mount, then load sensors/pack.bin via VFS. */
    for (unsigned i = 0u; i < 120u && __atomic_load_n(&native_owner_data_status, __ATOMIC_ACQUIRE) != 0; ++i) {
        IOSleep(250);
    }
    if (!loadPackBinWithRetry(st, 30000u)) {
        thread_terminate(current_thread());
        return;
    }
    int fsrc = elden_sscpack_init(&st->fs, st->packBuf, st->packSize, fsAlloc, fsFree, nullptr);
    if (fsrc != 0) {
        printf("ELDEN-SNS-P2: SSCPACK1 parse failed rc=%d\n", fsrc);
        thread_terminate(current_thread());
        return;
    }

    /* 3. Configure APPS SMMU CB82 + 2 MiB WC IOVA arena @ 0x10000000. */
    if (!setupSmmuAndArena(st)) {
        thread_terminate(current_thread());
        return;
    }

    st->workBuf = static_cast<uint8_t *>(IOMallocZeroData(kWorkBufBytes));
    if (!st->workBuf) {
        printf("ELDEN-SNS-P2: workBuf alloc failed\n");
        thread_terminate(current_thread());
        return;
    }
    const EldenFastRpcTransport ft = { st, frpcSendMsg, frpcWaitRsp, armDsbSy, frpcLogEvent };
    if (elden_fastrpc_init(&st->rpc, &ft, &st->fs, st->dmaVa, ELDEN_SNS_SMMU_IOVA_BASE,
                           ELDEN_SNS_SMMU_ARENA_BYTES, st->workBuf, kWorkBufBytes) != 0) {
        printf("ELDEN-SNS-P2: FastRPC init failed\n");
        thread_terminate(current_thread());
        return;
    }

    /* 4. Start blocking FastRPC reverse-RPC listener thread. */
    thread_t lthr = THREAD_NULL;
    if (kernel_thread_start(fastrpcListenerThread, st, &lthr) == KERN_SUCCESS && lthr != THREAD_NULL) {
        thread_deallocate(lthr);
    } else {
        printf("ELDEN-SNS-P2: FastRPC thread start failed\n");
        thread_terminate(current_thread());
        return;
    }

    /* 5. Wait for SSC svc 400 over IPCRTR/QRTR (event-driven wakeup) and discover accel + gyro SUIDs. */
    uint32_t sscNode = 0u, sscPort = 0u;
    {
        uint64_t sscDeadline = 0;
        clock_interval_to_deadline(30000u, kMillisecondScale, &sscDeadline);
        for (;;) {
            const uint32_t seqBefore = __atomic_load_n(&st->initWakeSeq, __ATOMIC_ACQUIRE);
            if (findSsc400(st, &sscNode, &sscPort)) break;
            if (mach_absolute_time() >= sscDeadline) break;
            waitOnSeqUntil(&st->initWakeSeq, seqBefore, sscDeadline);
        }
    }
    if (!sscNode) {
        printf("ELDEN-SNS-P2: SSC svc 400 discovery timeout\n");
        thread_terminate(current_thread());
        return;
    }
    printf("ELDEN-SNS-P2: SSC svc 400 online at %u:%u\n", sscNode, sscPort);

    /* Discover accel + gyro + ambient_light + hall + mag + proximity SUIDs via event-driven wakeup. */
    {
        uint64_t totalDeadline = 0, nextReqAt = 0, imuGraceDeadline = 0;
        clock_interval_to_deadline(40000u, kMillisecondScale, &totalDeadline);
        for (;;) {
            const uint32_t seqBefore = __atomic_load_n(&st->initWakeSeq, __ATOMIC_ACQUIRE);
            const bool haveAccel = __atomic_load_n(&st->hasAccelSuid, __ATOMIC_ACQUIRE);
            const bool haveGyro  = __atomic_load_n(&st->hasGyroSuid,  __ATOMIC_ACQUIRE);
            const bool wantAls   = st->alsEnabled && !__atomic_load_n(&st->hasAlsSuid,  __ATOMIC_ACQUIRE);
            const bool wantHall  = !__atomic_load_n(&st->hasHallSuid, __ATOMIC_ACQUIRE);
            const bool wantMag   = st->magEnabled && !__atomic_load_n(&st->hasMagSuid,  __ATOMIC_ACQUIRE);
            const bool wantProx  = !__atomic_load_n(&st->hasProxSuid, __ATOMIC_ACQUIRE);
            if (haveAccel && haveGyro && !wantAls && !wantHall && !wantMag && !wantProx) break;

            const uint64_t now = mach_absolute_time();
            if (now >= totalDeadline) break;
            if (haveAccel && haveGyro) {
                if (imuGraceDeadline == 0u) {
                    /* Once accel & gyro are found, allow at most 1 extra second for secondary SUIDs. */
                    clock_interval_to_deadline(1000u, kMillisecondScale, &imuGraceDeadline);
                } else if (now >= imuGraceDeadline) {
                    break;
                }
            }
            if (nextReqAt == 0u || now >= nextReqAt) {
                if (!haveAccel) (void)sendSscSuidsReq(st, sscNode, sscPort, "accel");
                if (!haveGyro)  (void)sendSscSuidsReq(st, sscNode, sscPort, "gyro");
                if (wantAls)    (void)sendSscSuidsReq(st, sscNode, sscPort, "ambient_light");
                if (wantHall)   (void)sendSscSuidsReq(st, sscNode, sscPort, "hall");
                if (wantMag)    (void)sendSscSuidsReq(st, sscNode, sscPort, "mag");
                if (wantProx)   (void)sendSscSuidsReq(st, sscNode, sscPort, "proximity");
                clock_interval_to_deadline(4000u, kMillisecondScale, &nextReqAt);
            }
            uint64_t wakeAt = totalDeadline;
            if (nextReqAt < wakeAt) wakeAt = nextReqAt;
            if (imuGraceDeadline != 0u && imuGraceDeadline < wakeAt) wakeAt = imuGraceDeadline;
            waitOnSeqUntil(&st->initWakeSeq, seqBefore, wakeAt);
        }
    }
    uint32_t ovUsed = 0u;
    for (uint32_t i = 0u; i < ELDEN_SSCPACK_MAX_OVERLAY; ++i) {
        if (st->fs.overlay[i].used && !st->fs.overlay[i].deleted) ++ovUsed;
    }
    printf("ELDEN-SNS-P2: SUID discovery done accel=%u gyro=%u als=%u hall=%u mag=%u prox=%u frpc_calls=%u std=%u errs=%u(enoent=%u,unexp=%u) suid_empty=%u ov=%u/%u heap=%zu qrtr_rx=%u/%u tx=%u res=%u\n",
           (unsigned)st->hasAccelSuid, (unsigned)st->hasGyroSuid,
           (unsigned)st->hasAlsSuid, (unsigned)st->hasHallSuid,
           (unsigned)st->hasMagSuid, (unsigned)st->hasProxSuid,
           st->rpc.listener_calls, st->rpc.apps_std_calls, st->rpc.apps_std_errors,
           __atomic_load_n(&st->frpcEnoentCount, __ATOMIC_RELAXED),
           __atomic_load_n(&st->frpcUnexpectedErrCount, __ATOMIC_RELAXED),
           __atomic_load_n(&st->suidEmptyCount, __ATOMIC_RELAXED),
           ovUsed, (unsigned)ELDEN_SSCPACK_MAX_OVERLAY, st->fs.heap_used,
           st->qrtr.rx_packets, st->qrtr.rx_data, st->qrtr.tx_packets, st->qrtr.resumes_sent);
    if (!st->hasAccelSuid && !st->hasGyroSuid && !st->hasAlsSuid && !st->hasHallSuid &&
        !st->hasMagSuid && !st->hasProxSuid) {
        thread_terminate(current_thread());
        return;
    }

    /* Query attributes for ambient_light, hall, mag & proximity (event-driven; capped at 250 ms). */
    if (st->hasAlsSuid)                 (void)sendSscEmptyReq(st, sscNode, sscPort, &st->alsSuid,  SSC_MSG_ATTR_REQ, SSC_DELIVERY_WAKEUP);
    if (st->hasHallSuid)                (void)sendSscEmptyReq(st, sscNode, sscPort, &st->hallSuid, SSC_MSG_ATTR_REQ, SSC_DELIVERY_WAKEUP);
    if (st->hasMagSuid && st->magEnabled) (void)sendSscEmptyReq(st, sscNode, sscPort, &st->magSuid,  SSC_MSG_ATTR_REQ, SSC_DELIVERY_WAKEUP);
    if (st->hasProxSuid)                (void)sendSscEmptyReq(st, sscNode, sscPort, &st->proxSuid, SSC_MSG_ATTR_REQ, SSC_DELIVERY_WAKEUP);
    if (st->hasAlsSuid || st->hasHallSuid || (st->hasMagSuid && st->magEnabled) || st->hasProxSuid) {
        uint64_t attrDeadline = 0;
        clock_interval_to_deadline(250u, kMillisecondScale, &attrDeadline);
        for (;;) {
            const uint32_t seqBefore = __atomic_load_n(&st->initWakeSeq, __ATOMIC_ACQUIRE);
            bool alsDone  = !st->hasAlsSuid  || __atomic_load_n(&st->alsStreamType,  __ATOMIC_ACQUIRE) >= 0;
            bool hallDone = !st->hasHallSuid || __atomic_load_n(&st->hallStreamType, __ATOMIC_ACQUIRE) >= 0;
            bool magDone  = !(st->hasMagSuid && st->magEnabled) || __atomic_load_n(&st->magStreamType,  __ATOMIC_ACQUIRE) >= 0;
            bool proxDone = !st->hasProxSuid || __atomic_load_n(&st->proxStreamType, __ATOMIC_ACQUIRE) >= 0;
            if (alsDone && hallDone && magDone && proxDone) break;
            if (mach_absolute_time() >= attrDeadline) break;
            waitOnSeqUntil(&st->initWakeSeq, seqBefore, attrDeadline);
        }
    }

    /* 6. Publish IOHIDEventService instances and start streaming (accel/gyro first, then als/hall/mag/prox). */
    publishHidServices(st);

    /* Power-aware boot defaults (Round 25): start accel at 25 Hz (40 ms, instant rotation;
     * CoreMotion dynamically bumps when active), and keep gyro/mag paused until a HID client
     * sets a non-zero ReportInterval. Skip prox SSC subscription when proxMode == 0. */
    st->accelIntervalUs = 40000u;
    st->gyroIntervalUs  = 0u;
    st->alsIntervalUs   = ELDEN_ALS_DEFAULT_INTERVAL_US;
    st->magIntervalUs   = 0u;
    st->accelPaused     = false;
    st->gyroPaused      = true;
    st->magPaused       = true;
    __atomic_store_n(&gSensorsState, st, __ATOMIC_RELEASE);
    const bool startOff = (__atomic_load_n(&gScreenOff, __ATOMIC_ACQUIRE) != 0u);
    st->screenOffPaused = startOff;
    if (!startOff) {
        if (st->hasAccelSuid) {
            int arc = sendSscRateConfig(st, sscNode, sscPort, &st->accelSuid, st->accelIntervalUs);
            printf("ELDEN-SNS-P2: start accel 25Hz rc=%d (gyro/mag on-demand)\n", arc);
        }
    }
    if (st->hasAlsSuid) {
        int alsType = __atomic_load_n(&st->alsStreamType, __ATOMIC_ACQUIRE);
        int lrc = 0;
        if (alsType == SSC_STREAM_ON_CHANGE) {
            st->alsSubscribedOnChange = true;
            lrc = sendSscEmptyReq(st, sscNode, sscPort, &st->alsSuid, SSC_MSG_ON_CHANGE_CONFIG, SSC_DELIVERY_NO_WAKEUP);
            printf("ELDEN-SNS-P2: start als on-change(514) rc=%d\n", lrc);
        } else {
            st->alsSubscribedOnChange = false;
            lrc = sendSscAlsRateConfig(st, sscNode, sscPort, &st->alsSuid, st->alsIntervalUs);
            printf("ELDEN-SNS-P2: start als 4Hz(513) rc=%d (stream_type=%d)\n", lrc, alsType);
        }
    }
    if (st->hasHallSuid) {
        int hrc = sendSscEmptyReq(st, sscNode, sscPort, &st->hallSuid, SSC_MSG_ON_CHANGE_CONFIG, SSC_DELIVERY_WAKEUP);
        printf("ELDEN-SNS-P2: start hall on-change(514) rc=%d\n", hrc);
    }
    if (st->hasProxSuid && st->proxMode >= 1u) {
        int prc = sendSscEmptyReq(st, sscNode, sscPort, &st->proxSuid, SSC_MSG_ON_CHANGE_CONFIG, SSC_DELIVERY_NO_WAKEUP);
        printf("ELDEN-SNS-P2: start prox on-change(514) rc=%d mode=%u\n", prc, st->proxMode);
    } else if (st->hasProxSuid) {
        printf("ELDEN-SNS-P2: prox skipped (mode=0)\n");
    }
    if (startOff) {
        printf("ELDEN-SNS-P2: screen_off=1 deferred periodic streams (accel/gyro/mag)\n");
    }

    /* 7. Steady-state sample dispatch + dynamic setProperties("ReportInterval") re-rate loop. */
    uint32_t loggedAccel = 0u, loggedGyro = 0u, loggedAls = 0u, loggedHall = 0u, loggedMag = 0u, loggedProx = 0u;
    uint32_t loggedAccelRate = 0u, loggedGyroRate = 0u;
    bool alsHasDispatched = false;
    uint32_t alsLastLux = 0u, alsSuppressed = 0u;
    uint64_t alsLastDispAbs = 0u;
    uint64_t accelOvLastAbs = 0u;
    unsigned rotLastOrient = 99u;
    uint32_t rotLastOv = 0u;
    for (;;) {
        uint32_t wakeBefore = __atomic_load_n(&st->sampleWake, __ATOMIC_ACQUIRE);

        /* Screen-off power gating for continuous streaming sensors (accel/gyro/mag).
         * Hall (Smart Cover wakeup), ALS (on-change), and Proximity (on-change) stay untouched. */
        const bool wantOff = (__atomic_load_n(&gScreenOff, __ATOMIC_ACQUIRE) != 0u);
        if (wantOff != st->screenOffPaused) {
            const bool prevOff = st->screenOffPaused;
            st->screenOffPaused = wantOff;
            int arc = 0, grc = 0, mrc = 0;
            if (st->hasAccelSuid) {
                enum EldenSnsGateAction act = elden_sns_screen_gate_action(prevOff, wantOff, st->accelPaused);
                if (act == ELDEN_SNS_GATE_PAUSE) {
                    arc = sendSscEmptyReq(st, sscNode, sscPort, &st->accelSuid, SSC_MSG_DISABLE_REQ, SSC_DELIVERY_NO_WAKEUP);
                } else if (act == ELDEN_SNS_GATE_RESUME) {
                    arc = sendSscRateConfig(st, sscNode, sscPort, &st->accelSuid, __atomic_load_n(&st->accelIntervalUs, __ATOMIC_ACQUIRE));
                }
            }
            if (st->hasGyroSuid) {
                enum EldenSnsGateAction act = elden_sns_screen_gate_action(prevOff, wantOff, st->gyroPaused);
                if (act == ELDEN_SNS_GATE_PAUSE) {
                    grc = sendSscEmptyReq(st, sscNode, sscPort, &st->gyroSuid, SSC_MSG_DISABLE_REQ, SSC_DELIVERY_NO_WAKEUP);
                } else if (act == ELDEN_SNS_GATE_RESUME) {
                    grc = sendSscRateConfig(st, sscNode, sscPort, &st->gyroSuid, __atomic_load_n(&st->gyroIntervalUs, __ATOMIC_ACQUIRE));
                }
            }
            if (st->hasMagSuid && st->magEnabled) {
                enum EldenSnsGateAction act = elden_sns_screen_gate_action(prevOff, wantOff, st->magPaused);
                if (act == ELDEN_SNS_GATE_PAUSE) {
                    mrc = sendSscEmptyReq(st, sscNode, sscPort, &st->magSuid, SSC_MSG_DISABLE_REQ, SSC_DELIVERY_NO_WAKEUP);
                } else if (act == ELDEN_SNS_GATE_RESUME) {
                    mrc = sendSscMagRateConfig(st, sscNode, sscPort, &st->magSuid, __atomic_load_n(&st->magIntervalUs, __ATOMIC_ACQUIRE));
                }
            }
            printf("ELDEN-SNS-P2: screen_off=%u %s streams accel=%d gyro=%d mag=%d\n",
                   (unsigned)wantOff, wantOff ? "paused" : "resumed", arc, grc, mrc);
        }

        uint32_t dirty = __atomic_exchange_n(&st->rateDirtyMask, 0u, __ATOMIC_ACQ_REL);
        if ((dirty & kRateDirtyAccel) && st->hasAccelSuid) {
            uint32_t us = __atomic_load_n(&st->accelIntervalUs, __ATOMIC_ACQUIRE);
            st->accelPaused = (us == 0u);
            if (!st->screenOffPaused) {
                int rc = sendSscRateConfig(st, sscNode, sscPort, &st->accelSuid, us);
                if (++loggedAccelRate <= 12u || st->rotDiag) {
                    printf("ELDEN-SNS-P2: accel rate #%u us=%u rc=%d t=%llu\n", loggedAccelRate, us, rc, (unsigned long long)snsNowUs());
                }
            }
        }
        if ((dirty & kRateDirtyGyro) && st->hasGyroSuid) {
            uint32_t us = __atomic_load_n(&st->gyroIntervalUs, __ATOMIC_ACQUIRE);
            st->gyroPaused = (us == 0u);
            if (!st->screenOffPaused) {
                int rc = sendSscRateConfig(st, sscNode, sscPort, &st->gyroSuid, us);
                if (++loggedGyroRate <= 12u || st->rotDiag) {
                    printf("ELDEN-SNS-P2: gyro rate #%u us=%u rc=%d t=%llu\n", loggedGyroRate, us, rc, (unsigned long long)snsNowUs());
                }
            }
        }
        if ((dirty & kRateDirtyAls) && st->hasAlsSuid) {
            uint32_t us = __atomic_load_n(&st->alsIntervalUs, __ATOMIC_ACQUIRE);
            if (us == 0u) {
                st->alsPaused = true;
                int rc = sendSscEmptyReq(st, sscNode, sscPort, &st->alsSuid, SSC_MSG_DISABLE_REQ, SSC_DELIVERY_NO_WAKEUP);
                printf("ELDEN-SNS-P2: als pause(10) rc=%d\n", rc);
            } else {
                const bool wasPaused = st->alsPaused;
                st->alsPaused = false;
                int rc = 0;
                if (st->alsSubscribedOnChange) {
                    rc = sendSscEmptyReq(st, sscNode, sscPort, &st->alsSuid, SSC_MSG_ON_CHANGE_CONFIG, SSC_DELIVERY_NO_WAKEUP);
                } else {
                    rc = sendSscAlsRateConfig(st, sscNode, sscPort, &st->alsSuid, us);
                }
                if (wasPaused) {
                    alsHasDispatched = false;
                    printf("ELDEN-SNS-P2: als resume(%s) us=%u rc=%d\n",
                           st->alsSubscribedOnChange ? "on-change" : "rate", us, rc);
                }
            }
        }
        if ((dirty & kRateDirtyAlsFallback) && st->hasAlsSuid && !st->alsFallbackTried && !st->alsPaused) {
            st->alsFallbackTried = true;
            st->alsSubscribedOnChange = !st->alsSubscribedOnChange;
            int frc = 0;
            if (st->alsSubscribedOnChange) {
                frc = sendSscEmptyReq(st, sscNode, sscPort, &st->alsSuid, SSC_MSG_ON_CHANGE_CONFIG, SSC_DELIVERY_NO_WAKEUP);
                printf("ELDEN-SNS-P2: als fallback -> on-change(514) rc=%d\n", frc);
            } else {
                uint32_t us = __atomic_load_n(&st->alsIntervalUs, __ATOMIC_ACQUIRE);
                if (us == 0u) us = ELDEN_ALS_DEFAULT_INTERVAL_US;
                frc = sendSscAlsRateConfig(st, sscNode, sscPort, &st->alsSuid, us);
                printf("ELDEN-SNS-P2: als fallback -> 4Hz(513) rc=%d\n", frc);
            }
        }
        if ((dirty & kRateDirtyMag) && st->hasMagSuid && st->magEnabled) {
            uint32_t us = __atomic_load_n(&st->magIntervalUs, __ATOMIC_ACQUIRE);
            if (st->screenOffPaused) {
                st->magPaused = (us == 0u);
            } else {
                int mrc = sendSscMagRateConfig(st, sscNode, sscPort, &st->magSuid, us);
                if (us == 0u) {
                    st->magPaused = true;
                    printf("ELDEN-SNS-P2: mag pause(10) rc=%d\n", mrc);
                } else {
                    st->magPaused = false;
                    if (st->verboseLog) {
                        printf("ELDEN-SNS-P2: mag rate=%uus (%uHz) rc=%d\n",
                               us, elden_mag_interval_to_hz(us), mrc);
                    }
                }
            }
        }

        bool drained = false;
        /* Fast path: drain dedicated accel/gyro sample ring (100% preserved priority). */
        for (;;) {
            SampleItem item = {};
            IOLockLock(st->sampleLock);
            if (st->sCount == 0u) {
                IOLockUnlock(st->sampleLock);
                break;
            }
            item = st->samples[st->sHead];
            st->sHead = (st->sHead + 1u) % kSampleRingSlots;
            --st->sCount;
            IOLockUnlock(st->sampleLock);
            drained = true;

            int32_t fixed[3] = { 0, 0, 0 };
            if (!item.isGyro) {
                const uint32_t accelOv = __atomic_load_n(&gAccelOvOn, __ATOMIC_ACQUIRE);
                if (accelOv) {
                    /* Drop physical accel while synthetic hid accel/orient override is active. */
                    continue;
                }
                elden_sns_convert_accel(item.rawBits, st->axisMask, fixed);
                if (st->accelSvc) {
                    (void)elden_accel_service_dispatch(st->accelSvc, fixed[0], fixed[1], fixed[2], item.hostTs);
                }
                {
                    const unsigned ori = snsClassifyOrient(fixed[0], fixed[1]);
                    if (ori != rotLastOrient || accelOv != rotLastOv) {
                        if (ori != 0u && ori != rotLastOrient && (rotLastOrient != 99u || loggedAccel > 0u)) {
                            adreno830_dcvs_orient_change();
                            if (&elden_cpugov_note_orient) elden_cpugov_note_orient();
                        }
                        if (st->rotDiag) {
                            printf("ELDEN-ROT-SNS: t=%llu orient=%u->%u q16=(%d,%d,%d) ov=0 a_us=%u g_us=%u\n",
                                   (unsigned long long)snsNowUs(), rotLastOrient, ori,
                                   fixed[0], fixed[1], fixed[2],
                                   __atomic_load_n(&st->accelIntervalUs, __ATOMIC_RELAXED),
                                   __atomic_load_n(&st->gyroIntervalUs, __ATOMIC_RELAXED));
                        }
                        rotLastOrient = ori;
                        rotLastOv = accelOv;
                    }
                }
                if (loggedAccel < 5u || (st->verboseLog && (loggedAccel % 500u) == 0u)) {
                    printf("ELDEN-SNS-P2: accel#%u raw=(%08x,%08x,%08x) q16=(%d,%d,%d)\n",
                           loggedAccel, item.rawBits[0], item.rawBits[1], item.rawBits[2],
                           fixed[0], fixed[1], fixed[2]);
                }
                ++loggedAccel;
            } else {
                elden_sns_convert_gyro(item.rawBits, st->gyroDeg, st->axisMask, fixed);
                if (st->gyroSvc) {
                    (void)elden_gyro_service_dispatch(st->gyroSvc, fixed[0], fixed[1], fixed[2], item.hostTs);
                }
                if (loggedGyro < 5u || (st->verboseLog && (loggedGyro % 500u) == 0u)) {
                    printf("ELDEN-SNS-P2: gyro#%u raw=(%08x,%08x,%08x) q16=(%d,%d,%d)\n",
                           loggedGyro, item.rawBits[0], item.rawBits[1], item.rawBits[2],
                           fixed[0], fixed[1], fixed[2]);
                }
                ++loggedGyro;
            }
        }

        /* Synthetic hid accel/orient override emitter (25..100 Hz steady gravity stream for repeatable rotation tests). */
        const uint32_t accelOvNow = __atomic_load_n(&gAccelOvOn, __ATOMIC_ACQUIRE);
        if (accelOvNow && !st->screenOffPaused) {
            uint64_t nowAbs = mach_absolute_time();
            uint64_t dtNs = 0u;
            if (accelOvLastAbs && nowAbs > accelOvLastAbs) {
                absolutetime_to_nanoseconds(nowAbs - accelOvLastAbs, &dtNs);
            }
            uint32_t periodUs = __atomic_load_n(&st->accelIntervalUs, __ATOMIC_RELAXED);
            if (periodUs < 10000u || periodUs > 40000u) periodUs = 20000u;
            if (accelOvLastAbs == 0u || dtNs >= (uint64_t)periodUs * 1000ull || rotLastOv != accelOvNow) {
                accelOvLastAbs = nowAbs;
                int32_t ox = __atomic_load_n(&gAccelOvX, __ATOMIC_RELAXED);
                int32_t oy = __atomic_load_n(&gAccelOvY, __ATOMIC_RELAXED);
                int32_t oz = __atomic_load_n(&gAccelOvZ, __ATOMIC_RELAXED);
                int32_t fx = (int32_t)(((int64_t)ox * 65536LL) / 1000LL);
                int32_t fy = (int32_t)(((int64_t)oy * 65536LL) / 1000LL);
                int32_t fz = (int32_t)(((int64_t)oz * 65536LL) / 1000LL);
                if (st->accelSvc) {
                    (void)elden_accel_service_dispatch(st->accelSvc, fx, fy, fz, nowAbs);
                }
                const unsigned ori = snsClassifyOrient(fx, fy);
                if (ori != rotLastOrient || rotLastOv != accelOvNow) {
                    if (ori != 0u && ori != rotLastOrient) {
                        adreno830_dcvs_orient_change();
                        if (&elden_cpugov_note_orient) elden_cpugov_note_orient();
                    }
                    if (st->rotDiag) {
                        printf("ELDEN-ROT-SNS: t=%llu orient=%u->%u q16=(%d,%d,%d) ov=1 mg=(%d,%d,%d) a_us=%u g_us=%u\n",
                               (unsigned long long)snsNowUs(), rotLastOrient, ori,
                               fx, fy, fz, ox, oy, oz,
                               __atomic_load_n(&st->accelIntervalUs, __ATOMIC_RELAXED),
                               __atomic_load_n(&st->gyroIntervalUs, __ATOMIC_RELAXED));
                    }
                    rotLastOrient = ori;
                    rotLastOv = accelOvNow;
                }
            }
        } else {
            accelOvLastAbs = 0u;
        }

        /* Drain latest Ambient Light sample (or root-only kern.elden_als_override test lux). */
        AlsSampleItem alsItem = {};
        bool haveAls = false;
        IOLockLock(st->sampleLock);
        if (st->alsPendingValid) {
            alsItem = st->alsPending;
            st->alsPendingValid = false;
            haveAls = true;
        }
        IOLockUnlock(st->sampleLock);
        int32_t alsOv = __atomic_load_n(&gAlsOverrideLux, __ATOMIC_ACQUIRE);
        if (alsOv >= 0) {
            uint64_t nowAbs = mach_absolute_time();
            uint64_t dtNs = 0;
            absolutetime_to_nanoseconds(nowAbs - gAlsOverrideLastAbs, &dtNs);
            if (gAlsOverrideLastAbs == 0u || dtNs >= 250000000ull || alsOv != gAlsOverrideLastVal) {
                bool ovChanged = (alsOv != gAlsOverrideLastVal);
                gAlsOverrideLastAbs = nowAbs;
                gAlsOverrideLastVal = alsOv;
                uint32_t lux = (uint32_t)alsOv;
                if (lux > ELDEN_ALS_MAX_LUX) lux = ELDEN_ALS_MAX_LUX;
                if (st->alsSvc) {
                    (void)elden_als_service_dispatch(st->alsSvc, lux, lux, nowAbs);
                }
                if (loggedAls < 10u || ovChanged || (loggedAls % 16u) == 0u) {
                    printf("ELDEN-SNS-P2: als#%u override lux=%u\n", loggedAls, lux);
                }
                ++loggedAls;
            }
        } else if (haveAls) {
            gAlsOverrideLastAbs = 0u;
            gAlsOverrideLastVal = -1;
            drained = true;
            uint32_t lux = elden_sns_f32_to_u32_clamped(alsItem.luxBits, ELDEN_ALS_MAX_LUX);
            uint32_t adc = elden_sns_f32_to_u32_clamped(alsItem.adcBits, UINT32_MAX);
            /* Plan A (stock-aligned): forward every real lux change immediately (respecting
             * CoreBrightness's ReportInterval) and drop only pure ADC 1-LSB jitter packets
             * where the calibrated lux value is completely unchanged. */
            uint64_t dtNs = 0u;
            if (alsHasDispatched && alsItem.hostTs > alsLastDispAbs) {
                absolutetime_to_nanoseconds(alsItem.hostTs - alsLastDispAbs, &dtNs);
            }
            const uint64_t minNs = (uint64_t)__atomic_load_n(&st->alsIntervalUs, __ATOMIC_ACQUIRE) * 1000ull;
            const bool shouldDispatch = !alsHasDispatched ||
                                        (lux != alsLastLux && dtNs >= minNs);
            if (shouldDispatch) {
                alsHasDispatched = true;
                alsLastLux = lux;
                alsLastDispAbs = alsItem.hostTs;
                if (st->alsSvc) {
                    (void)elden_als_service_dispatch(st->alsSvc, lux, adc, alsItem.hostTs);
                }
                if (loggedAls < 10u || (st->verboseLog && (loggedAls % 100u) == 0u)) {
                    printf("ELDEN-SNS-P2: als#%u cnt=%u raw=(%08x,%08x) lux=%u adc=%u st=%d sup=%u\n",
                           loggedAls, alsItem.count, alsItem.luxBits, alsItem.adcBits,
                           lux, adc, alsItem.status, alsSuppressed);
                }
                ++loggedAls;
            } else {
                ++alsSuppressed;
            }
        }

        /* Drain Hall / Smart Cover FIFO (every edge preserved, never dropped by IMU). */
        for (;;) {
            HallSampleItem hItem = {};
            IOLockLock(st->sampleLock);
            if (st->hCount == 0u) {
                IOLockUnlock(st->sampleLock);
                break;
            }
            hItem = st->hallRing[st->hHead];
            st->hHead = (st->hHead + 1u) % kHallRingSlots;
            --st->hCount;
            IOLockUnlock(st->sampleLock);
            drained = true;

            bool closed = false;
            bool valid = false;
            if (hItem.msgId == SSC_MSG_SENSOR_EVENT) {
                valid = elden_sns_f32_to_hall_state(hItem.rawBits, &closed);
            } else if (hItem.protoType == 0 || hItem.protoType == 1) {
                closed = (hItem.protoType == 1);
                valid = true;
            }
            if (valid && st->hallMode == 2u) {
                closed = !closed;
            }

            bool dispatched = false;
            if (valid && st->hallMode != 0u && st->hallSvc && closed != st->hallLastDispatched) {
                st->hallLastDispatched = closed;
                (void)elden_hall_service_dispatch(st->hallSvc, closed, hItem.hostTs);
                dispatched = true;
            }
            if (loggedHall < 10u || st->verboseLog || dispatched || !valid) {
                printf("ELDEN-SNS-P2: hall#%u mid=%u raw=%08x ptype=%d st=%d valid=%u closed=%u disp=%u mode=%u\n",
                       loggedHall, hItem.msgId, hItem.rawBits, hItem.protoType, hItem.status,
                       (unsigned)valid, (unsigned)closed, (unsigned)dispatched, st->hallMode);
            }
            ++loggedHall;
        }

        /* Drain Magnetometer / Compass ring (dedicated 16-slot ring, never impacts IMU). */
        for (;;) {
            MagSampleItem mItem = {};
            IOLockLock(st->sampleLock);
            if (st->mCount == 0u) {
                IOLockUnlock(st->sampleLock);
                break;
            }
            mItem = st->magRing[st->mHead];
            st->mHead = (st->mHead + 1u) % kMagRingSlots;
            --st->mCount;
            IOLockUnlock(st->sampleLock);
            drained = true;

            int32_t mFixed[3] = { 0, 0, 0 };
            elden_sns_convert_mag(mItem.rawBits, st->magAxisMask, mFixed);
            if (st->magSvc) {
                (void)elden_mag_service_dispatch(st->magSvc, mFixed[0], mFixed[1], mFixed[2], mItem.hostTs);
            }
            if (loggedMag < 5u || (st->verboseLog && (loggedMag % 500u) == 0u)) {
                printf("ELDEN-SNS-P2: mag#%u raw=(%08x,%08x,%08x) q16=(%d,%d,%d) st=%d\n",
                       loggedMag, mItem.rawBits[0], mItem.rawBits[1], mItem.rawBits[2],
                       mFixed[0], mFixed[1], mFixed[2], mItem.status);
            }
            ++loggedMag;
        }

        /* Drain Proximity FIFO (dedicated 8-slot FIFO; safe log-only unless sns-prox >= 1). */
        for (;;) {
            ProxSampleItem pItem = {};
            IOLockLock(st->sampleLock);
            if (st->pCount == 0u) {
                IOLockUnlock(st->sampleLock);
                break;
            }
            pItem = st->proxRing[st->pHead];
            st->pHead = (st->pHead + 1u) % kProxRingSlots;
            --st->pCount;
            IOLockUnlock(st->sampleLock);
            drained = true;

            bool near = false;
            uint32_t mask = 0u, level = 0u;
            bool valid = elden_sns_decode_proximity(pItem.proxType, pItem.rawAdc, st->proxMode == 2u,
                                                    &near, &mask, &level);
            bool dispatched = false;
            if (valid && st->proxMode >= 1u && st->proxSvc &&
                (!st->proxDispatchedOnce || near != st->proxLastNear)) {
                st->proxDispatchedOnce = true;
                st->proxLastNear = near;
                (void)elden_prox_service_dispatch(st->proxSvc, mask, level, pItem.hostTs);
                dispatched = true;
            }
            if (loggedProx < 10u || st->verboseLog || dispatched || !valid) {
                printf("ELDEN-SNS-P2: prox#%u mid=%u type=%lld near=%u mask=%#x adc=%u st=%d valid=%u disp=%u mode=%u\n",
                       loggedProx, pItem.msgId, (long long)pItem.proxType, (unsigned)near, mask, level,
                       pItem.status, (unsigned)valid, (unsigned)dispatched, st->proxMode);
            }
            ++loggedProx;
        }

        if (!drained) {
            const bool accelOvActive = (__atomic_load_n(&gAccelOvOn, __ATOMIC_ACQUIRE) != 0u) && !st->screenOffPaused;
            const uint32_t waitMs = accelOvActive ? 15u :
                                    ((st->screenOffPaused &&
                                      __atomic_load_n(&gAlsOverrideLux, __ATOMIC_ACQUIRE) < 0)
                                         ? 2000u : 250u);
            assert_wait_timeout((event_t)&st->sampleWake, THREAD_UNINT, waitMs, kMillisecondScale);
            if (__atomic_load_n(&st->sampleWake, __ATOMIC_ACQUIRE) == wakeBefore &&
                (__atomic_load_n(&gScreenOff, __ATOMIC_ACQUIRE) != 0u) == st->screenOffPaused) {
                thread_block(THREAD_CONTINUE_NULL);
            } else {
                clear_wait(current_thread(), THREAD_AWAKENED);
            }
        }
    }
}

} // namespace

extern "C" void elden_als_set_override(int32_t lux)
{
    __atomic_store_n(&gAlsOverrideLux, lux, __ATOMIC_RELEASE);
}

extern "C" void elden_accel_set_override(int enable, int32_t x_mg, int32_t y_mg, int32_t z_mg)
{
    if (enable) {
        __atomic_store_n(&gAccelOvX, x_mg, __ATOMIC_RELAXED);
        __atomic_store_n(&gAccelOvY, y_mg, __ATOMIC_RELAXED);
        __atomic_store_n(&gAccelOvZ, z_mg, __ATOMIC_RELAXED);
        __atomic_store_n(&gAccelOvOn, 1u, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&gAccelOvOn, 0u, __ATOMIC_RELEASE);
    }
    if (SensorsState *st = __atomic_load_n(&gSensorsState, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
        thread_wakeup((event_t)&st->sampleWake);
    }
}

extern "C" void elden_sensors_set_screen_off(int off)
{
    __atomic_store_n(&gScreenOff, off ? 1u : 0u, __ATOMIC_RELEASE);
    if (SensorsState *st = __atomic_load_n(&gSensorsState, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&st->sampleWake, 1u, __ATOMIC_RELEASE);
        thread_wakeup((event_t)&st->sampleWake);
    }
}

extern "C" void elden_sensors_probe(void)
{
    unsigned mode = readConfigU32("elden-sns", "elden-sns", "sns", 0u);
    if (mode < 2u) return; /* 100% inert unless >= 2 (preserves sns=1 Phase-1 survey!) */
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    auto *st = static_cast<SensorsState *>(IOMallocZeroData(sizeof(SensorsState)));
    if (!st) {
        printf("ELDEN-SNS-P2: state alloc failed\n");
        return;
    }
    st->mode           = mode;
    st->axisMask       = readConfigU32("sns-axis", "sns-axis", nullptr, 0u);
    st->magAxisMask    = readConfigU32("sns-mag-axis", "sns-mag-axis", nullptr, 0u);
    st->gyroDeg        = readConfigU32("sns-gyro-deg", "sns-gyro-deg", nullptr, 1u) != 0u;
    st->verboseLog     = readConfigU32("sns-log", "sns-log", nullptr, 0u) != 0u;
    st->rotDiag        = readConfigU32("elden-rot-diag", "elden-rot-diag", "rot-diag", 0u) != 0u;
    st->alsEnabled     = readConfigU32("sns-als", "sns-als", nullptr, 1u) != 0u;
    st->magEnabled     = readConfigU32("sns-mag", "sns-mag", nullptr, 1u) != 0u;
    st->hallMode       = readConfigU32("sns-hall", "sns-hall", nullptr, 1u);
    st->proxMode       = readConfigU32("sns-prox", "sns-prox", nullptr, 0u);
    st->alsStreamType  = -1;
    st->hallStreamType = -1;
    st->magStreamType  = -1;
    st->proxStreamType = -1;

    st->frpcRspLock = IOLockAlloc();
    st->qrtrLock    = IOLockAlloc();
    st->sampleLock  = IOLockAlloc();
    if (!st->frpcRspLock || !st->qrtrLock || !st->sampleLock) {
        if (st->frpcRspLock) IOLockFree(st->frpcRspLock);
        if (st->qrtrLock)    IOLockFree(st->qrtrLock);
        if (st->sampleLock)  IOLockFree(st->sampleLock);
        IOFreeData(st, sizeof(*st));
        return;
    }

    thread_t thr = THREAD_NULL;
    kern_return_t kr = kernel_thread_start(sensorsMainThread, st, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        printf("ELDEN-SNS-P2: main thread start failed kr=%d\n", (int)kr);
        IOLockFree(st->frpcRspLock);
        IOLockFree(st->qrtrLock);
        IOLockFree(st->sampleLock);
        IOFreeData(st, sizeof(*st));
    }
}

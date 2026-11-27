/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Elden TB322FC (SM8750P) ADSP + SMEM + SMP2P + GLINK transport for 24B156.
 * Adapted directly from UniXNU_elden drivers/EldenPmicGlink/AdspProbe.cpp with:
 *   1. Direct printf("ELDEN-ADSP: ...") diagnostics;
 *   2. 24B156 boot readiness wait on native_owner_data_status == 0;
 *   3. Bounded retry loops on shared sm8750_aoss_qmp_owner / sm8750_rpmh_drv2_owner locks
 *      for clean serialization with Adreno830;
 *   4. Activated ONLY by elden_adsp_start(mode) (called under batt=3/4). */
#include "EldenPowerResources.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "ShengAdsp.h"
int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);
int elden_adsp_start(unsigned mode);
extern int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
volatile int32_t native_adsp_stats[16];
char native_adsp_text[96];
__attribute__((weak)) volatile uint32_t sm8750_rpmh_drv2_owner;
__attribute__((weak)) volatile uint32_t sm8750_aoss_qmp_owner;
extern volatile int native_owner_data_status;
void elden_bind_ncc0(unsigned core) __attribute__((weak, noinline));
}

extern "C" __attribute__((weak, noinline)) void elden_bind_ncc0(unsigned) {}

struct ShengAdspChannel {
    char name[QCOM_GLINK_NAME];
    uint32_t intent_size, intent_count;
    int initiator;
    ShengAdspClient client;
    void *context;
    uint8_t *storage;
    QcomGlinkChannel *glink;
    struct Message { uint32_t length, epoch; uint8_t data[SHENG_ADSP_MAX_MESSAGE]; } *queue;
    uint32_t head, count, epoch;
    bool connected;
};

namespace {

enum Stage {
    StMapped = 1, StSurveyed = 2, StFirmware = 3, StSmp2p = 4, StDoorbells = 5,
    StLoadState = 6, StRails = 7, StDtb = 8, StLoaded = 9,
    StStarted = 10, StReady = 11, StGlink = 12, StChannel = 13,
};

constexpr uint64_t kSmem = ELDEN_POWER_SMEM_BASE, kSmemSize = ELDEN_POWER_SMEM_SIZE,
    kMutex = ELDEN_POWER_SMEM_MUTEX_BASE, kIpcc = ELDEN_POWER_IPCC_BASE, kAoss = ELDEN_POWER_AOSS_BASE;
constexpr uint64_t kRscDrv = ELDEN_POWER_APPS_RSC_DRV2, kRscTcs = ELDEN_POWER_RSC_TCS_OFFSET,
    kCmdDb = ELDEN_POWER_CMD_DB_BASE, kCmdDbSize = ELDEN_POWER_CMD_DB_SIZE;
constexpr uint64_t kAdspBase = ELDEN_POWER_ADSP_BASE, kAdspSize = ELDEN_POWER_ADSP_SIZE,
    kDtbBase = ELDEN_POWER_ADSP_DTB_BASE, kDtbSize = ELDEN_POWER_ADSP_DTB_SIZE;
constexpr uint32_t kPasAdsp = ELDEN_POWER_ADSP_PAS, kPasDtb = ELDEN_POWER_ADSP_DTB_PAS,
    kRemotePid = ELDEN_POWER_ADSP_PID, kItemIn = ELDEN_POWER_SMP2P_IN,
    kItemOut = ELDEN_POWER_SMP2P_OUT, kItemCrash = ELDEN_POWER_ADSP_CRASH_ITEM;
constexpr uint32_t kItemGlinkDesc = ELDEN_POWER_GLINK_DESC, kItemGlinkTx = ELDEN_POWER_GLINK_TX,
    kItemGlinkRx = ELDEN_POWER_GLINK_RX, kGlinkFifo = 0x4000u;
constexpr uint32_t kSpiIpcc = ELDEN_POWER_IPCC_SPI, kSpiRsc = ELDEN_POWER_RSC_SPI;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2;
constexpr uint32_t kEvSmp2p = 1u, kEvGlink = 2u, kEvAop = 4u, kEvRsc = 8u, kEvSend = 16u;
constexpr uint32_t kAdspOwnerTag = 0x41445350u;
constexpr unsigned kClients = 6u, kQueue = 16u;

struct Window { IOMemoryMap *map; volatile uint8_t *va; };

bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
void unmap(Window &w) { if (w.map) w.map->release(); w = {}; }
uint32_t rd(const Window &w, uint64_t at) { return *reinterpret_cast<volatile uint32_t *>(w.va + at); }
void wr(const Window &w, uint64_t at, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(w.va + at) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
void fail(int step, int error)
{
    native_adsp_stats[1] = error;
    native_adsp_stats[0] = -step;
    printf("ELDEN-ADSP: fail step=%d err=%d scm=(%d,%d) text=%s\n",
           step, error, native_adsp_stats[13], native_adsp_stats[14], native_adsp_text);
}
void stage(int value) { native_adsp_stats[0] = value; }
void note(const char *prefix, const char *text)
{
    size_t at = 0;
    for (; prefix[at] && at < sizeof(native_adsp_text) - 1; ++at) native_adsp_text[at] = prefix[at];
    for (size_t i = 0; text[i] && at < sizeof(native_adsp_text) - 1; ++i) native_adsp_text[at++] = text[i];
    native_adsp_text[at] = 0;
}

bool acquireOwnerLock(volatile uint32_t *lockWord, uint32_t tag, unsigned maxMs)
{
    for (unsigned elapsed = 0; elapsed <= maxMs; elapsed += 10u) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(lockWord, &expected, tag, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return true;
        if (elapsed < maxMs) IOSleep(10);
    }
    return false;
}

Window gSmemW, gMutex, gIpcc, gAoss, gRsc;
QcomSmem gSmem;
QcomSmemPartition gPart;
QcomSmp2p gP2p;
int gStopEntry = -1;
int gSleepStateEntry = -1;
QcomQmp gQmp;
QcomGlink *gGlink;
bool gGlinkStarted;
QcomRscLayout gLayout;
uint32_t gRscIrqBits;
volatile uint32_t gPending, gRscDone, gStarted;

ShengAdspChannel *gClients;
uint32_t gClientCount;
IOLock *gClientLock;

void wake(uint32_t bits)
{
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gPending);
}

void ipccIrq(void *)
{
    uint32_t bits = 0;
    for (unsigned n = 0; n < 32; ++n) {
        const uint32_t id = rd(gIpcc, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        wr(gIpcc, QCOM_IPCC_RECV_CLEAR, id);
        if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P)) bits |= kEvSmp2p;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) bits |= kEvGlink;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)) bits |= kEvAop;
    }
    native_adsp_stats[2] = native_adsp_stats[2] + 1;
    if (bits) wake(bits);
}

void rscIrq(void *)
{
    const uint32_t status = rd(gRsc, kRscTcs + gLayout.irq_status) & gRscIrqBits;
    if (!status) return;
    wr(gRsc, kRscTcs + gLayout.irq_clear, status);
    __atomic_fetch_or(&gRscDone, status, __ATOMIC_RELEASE);
    native_adsp_stats[15] = native_adsp_stats[15] + (1 << 16);
    wake(kEvRsc);
}

uint32_t waitEvents(uint32_t ms)
{
    uint32_t bits = __atomic_exchange_n(&gPending, 0u, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    assert_wait_timeout((event_t)&gPending, THREAD_UNINT, ms, kMillisecondScale);
    bits = __atomic_exchange_n(&gPending, 0u, __ATOMIC_ACQ_REL);
    if (bits) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return bits;
    }
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(&gPending, 0u, __ATOMIC_ACQ_REL);
}

void ring(uint32_t client, uint32_t signal) { wr(gIpcc, QCOM_IPCC_SEND, qcom_ipcc_id(client, signal)); }
void kickAop(void *) { ring(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP); }
void kickGlink(void *) { ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP); }
void kickSmp2p() { ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P); }

bool lockSmem()
{
    for (unsigned i = 0; i < 1000; ++i) {
        wr(gMutex, 0, 1);
        if (rd(gMutex, 0) == 1) return true;
        IODelay(10);
    }
    return false;
}
void unlockSmem() { wr(gMutex, 0, 0); }

int allocItem(uint16_t itemId, uint32_t size)
{
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&gSmem, &gPart, itemId, size);
    unlockSmem();
    return rc == QcomSmemExists ? 0 : rc;
}

volatile uint8_t *item(uint16_t id, uint32_t *size)
{
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(&gSmem, &gPart, id, &at, &bytes)) return nullptr;
    if (size) *size = bytes;
    return gSmemW.va + at;
}

void readCrashReason()
{
    QcomSmemPartition global;
    uint32_t at = 0, size = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
        qcom_smem_find(&gSmem, &global, kItemCrash, &at, &size) || !size)
        return;
    char text[80];
    size_t n = 0;
    for (; n < sizeof(text) - 1 && n < size; ++n) {
        const char c = (char)gSmemW.va[at + n];
        if (!c) break;
        text[n] = (c >= 32 && c < 127) ? c : '.';
    }
    text[n] = 0;
    if (n) note("crash: ", text);
}

void survey()
{
    int32_t bits = 0;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart)) {
        bits |= 1 << 8;
        const uint16_t ids[5] = {kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx};
        for (unsigned i = 0; i < 5; ++i)
            if (item(ids[i], nullptr)) bits |= 1 << i;
    }
    QcomSmemPartition global;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global)) bits |= 1 << 9;
    native_adsp_stats[4] = bits;
    native_adsp_stats[3] = -1;
    if (volatile uint8_t *in = item(kItemIn, nullptr)) {
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(in);
        view.local_pid = 0;
        view.remote_pid = kRemotePid;
        const int index = qcom_smp2p_check_in(view.in, 0, kRemotePid) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
        if (index >= 0) native_adsp_stats[3] = (int32_t)qcom_smp2p_in_value(&view, index);
    }
    const uint32_t up = 0xffffu;
    native_adsp_stats[5] = (rd(gAoss, 0) == 0x4d41494cu ? 1 : 0) << 12 | (rd(gAoss, 0xc) == up) << 8 |
                           (rd(gAoss, 0x24) == up) << 9 | (rd(gAoss, 0x14) == up) << 10 | (rd(gAoss, 0x2c) == up) << 11;
    native_adsp_stats[6] = (int32_t)rd(gRsc, 0);
    readCrashReason();
    printf("ELDEN-ADSP: survey items=0x%x slave=%d aoss=0x%x rsc=0x%x\n",
           native_adsp_stats[4], native_adsp_stats[3], native_adsp_stats[5], native_adsp_stats[6]);
}

void service(uint32_t bits);

bool readCmdDb(uint8_t *copy)
{
    Window db = {};
    if (!mapWindow(db, kCmdDb, kCmdDbSize)) return false;
    for (uint64_t i = 0; i < kCmdDbSize; i += 4) {
        const uint32_t w = rd(db, i);
        memcpy(copy + i, &w, 4);
    }
    unmap(db);
    return true;
}

QcomRpmhResource gLcx, gLmx;
int gTcs = -1;
bool gTcsUncertain;

int vote(uint32_t lcx, uint32_t lmx)
{
    if (gTcsUncertain) return -60;
    if (!acquireOwnerLock(&sm8750_rpmh_drv2_owner, kAdspOwnerTag, 3000u)) return -16;
    if (gTcs < 0) {
        gTcs = ELDEN_POWER_ADSP_PROXY_TCS;
        gRscIrqBits = 1u << gTcs;
    }
    /* Enable TCS IRQ bit only during this DRV-2 transaction and restore it before releasing
     * sm8750_rpmh_drv2_owner so Sm8750RpmhWriteActive (Wi-Fi/GPU) sees TCS 1 clean & idle. */
    const uint32_t savedIrq = rd(gRsc, kRscTcs + 0);
    wr(gRsc, kRscTcs + 0, savedIrq | gRscIrqBits);
    const uint32_t addresses[2] = {gLcx.address, gLmx.address}, values[2] = {lcx, lmx};
    QcomRpmhWrite writes[16];
    const unsigned n = qcom_rpmh_active_request(&gLayout, (unsigned)gTcs, addresses, values, 2, writes, 16);
    if (!n) {
        wr(gRsc, kRscTcs + 0, savedIrq);
        __atomic_store_n(&sm8750_rpmh_drv2_owner, 0u, __ATOMIC_RELEASE);
        return -22;
    }
    __atomic_store_n(&gRscDone, 0u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < n; ++i) wr(gRsc, kRscTcs + writes[i].offset, writes[i].value);
    uint64_t deadline;
    clock_interval_to_deadline(100, kMillisecondScale, &deadline);
    while (!(__atomic_load_n(&gRscDone, __ATOMIC_ACQUIRE) & gRscIrqBits) && mach_absolute_time() < deadline)
        service(waitEvents(20));
    bool done = (__atomic_load_n(&gRscDone, __ATOMIC_ACQUIRE) & gRscIrqBits) != 0;
    if (!done && (rd(gRsc, kRscTcs + gLayout.irq_status) & gRscIrqBits)) done = true;
    if (!done) {
        gTcsUncertain = true;
        native_adsp_stats[15] |= 1u << 15;
        __atomic_store_n(&sm8750_rpmh_drv2_owner, 0u, __ATOMIC_RELEASE);
        return -60;
    }
    const unsigned m = qcom_rpmh_finish(&gLayout, (unsigned)gTcs, writes, 16);
    for (unsigned i = 0; i < m; ++i) wr(gRsc, kRscTcs + writes[i].offset, writes[i].value);
    wr(gRsc, kRscTcs + 0, savedIrq);
    native_adsp_stats[15] = (native_adsp_stats[15] & ~0xffff) | (int32_t)(lcx | (lmx << 8));
    __atomic_store_n(&sm8750_rpmh_drv2_owner, 0u, __ATOMIC_RELEASE);
    return 0;
}

struct ScmResult { int64_t x0; uint64_t x1; };
ScmResult scm(uint32_t command, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c)
{
    ScmResult result = {-1, 0};
    for (unsigned busy = 0; busy < 20; ++busy) {
        uint64_t function = qcom_scm_fn(QCOM_SCM_SVC_PIL, command), session = 0;
        unsigned resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = function, x1 __asm__("x1") = arginfo, x2 __asm__("x2") = a,
                              x3 __asm__("x3") = b, x4 __asm__("x4") = c, x5 __asm__("x5") = 0,
                              x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            result = {(int64_t)x0, x1};
            if ((int64_t)x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000) break;
            function = QCOM_SCM_INTERRUPTED;
            session = x6;
        }
        if (result.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    native_adsp_stats[13] = (int32_t)result.x0;
    native_adsp_stats[14] = (int32_t)result.x1;
    return result;
}
bool scmOk(const ScmResult &r) { return r.x0 == 0 && r.x1 == 0; }

void cleanToPoc(const void *start, size_t length)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
         a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

struct Image {
    void *file;
    uint64_t size;
    QcomMdtImage mdt;
    IOBufferMemoryDescriptor *meta;
};
Image gDtbImage, gAdspImage;

int fileRead(void *context, uint64_t offset, void *to, size_t length) { return sheng_fw_read(context, offset, to, length); }

void release(Image &image)
{
    if (image.file) sheng_fw_close(image.file);
    if (image.meta) image.meta->release();
    image.file = nullptr;
    image.meta = nullptr;
}

int openImage(Image &image, const char *path)
{
    int rc = sheng_fw_open(path, &image.file, &image.size);
    if (rc) { image.file = nullptr; return rc; }
    rc = qcom_mdt_parse(&image.mdt, image.size, fileRead, image.file);
    return rc ? 1000 - rc : 0;
}

int authenticateHeader(Image &image, uint32_t pas, uint64_t base)
{
    const uint64_t bytes = qcom_mdt_metadata_size(&image.mdt);
    image.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        (mach_vm_size_t)bytes, 0xfffffffffffff000ull);
    if (!image.meta || image.meta->prepare() != kIOReturnSuccess) return -12;
    auto *va = static_cast<uint8_t *>(image.meta->getBytesNoCopy());
    if (qcom_mdt_metadata(&image.mdt, fileRead, image.file, va, bytes)) return -5;
    cleanToPoc(va, (size_t)bytes);
    const uint64_t phys = image.meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!scmOk(scm(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), pas, phys, 0))) return -1;
    if (image.mdt.relocatable &&
        !scmOk(scm(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), pas, base, qcom_mdt_span(&image.mdt))))
        return -2;
    return 0;
}

int loadSegments(Image &image, uint64_t base, uint64_t size)
{
    Window region = {};
    if (!mapWindow(region, base, size, kIOMapWriteCombineCache)) return -12;
    constexpr size_t kChunk = 256u * 1024u;
    auto *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
    int rc = bounce ? 0 : -12;
    for (unsigned i = 0; !rc && i < image.mdt.count; ++i) {
        const QcomMdtSegment &s = image.mdt.segment[i];
        uint64_t at = 0;
        if (!s.load) continue;
        if (qcom_mdt_place(&image.mdt, i, base, size, &at)) { rc = -7; break; }
        uint8_t *to = const_cast<uint8_t *>(region.va) + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = (s.file_size - done) < kChunk ? (size_t)(s.file_size - done) : kChunk;
            if (sheng_fw_read(image.file, s.file_offset + done, bounce, n)) { rc = -5; break; }
            memcpy(to + done, bounce, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size) bzero(to + s.file_size, (size_t)(s.memory_size - s.file_size));
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFreeData(bounce, kChunk);
    unmap(region);
    return rc;
}

uint32_t gSlave;
bool gHandedOver;

void serviceSmp2p()
{
    if (!gP2p.in) {
        if (volatile uint8_t *in = item(kItemIn, nullptr)) gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
        else return;
    }
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed)) kickSmp2p();
    gSlave = value;
    native_adsp_stats[3] = (int32_t)value;
    if ((changed & value & kFatal)) readCrashReason();
    if ((value & kHandover) && !gHandedOver) {
        gHandedOver = true;
        int hrc = vote(0, 0);
        printf("ELDEN-ADSP: handover proxy rails released rc=%d\n", hrc);
    }
}

void applyClients();
void pumpSends();

void serviceGlink()
{
    if (!gGlinkStarted || !gGlink) return;
    if (!gGlink->rx.data) {
        uint32_t size = 0;
        if (volatile uint8_t *rx = item(kItemGlinkRx, &size)) qcom_glink_set_rx(gGlink, rx, size);
    }
    qcom_glink_poll(gGlink);
    pumpSends();
    uint32_t up = 0;
    for (unsigned i = 0; i < gClientCount; ++i)
        if (gClients[i].glink && gClients[i].glink->up) up |= 1u << i;
    native_adsp_stats[9] = (int32_t)gGlink->rx_messages;
    native_adsp_stats[10] = (int32_t)gGlink->tx_messages;
    native_adsp_stats[11] = (int32_t)(up | ((uint32_t)gGlink->version_agreed << 14) | ((uint32_t)gGlink->broken << 15));
    native_adsp_stats[12] = (int32_t)gGlink->unknown_opens;
    static uint32_t lastUnknownLogged = 0;
    if (gGlink->unknown_opens != lastUnknownLogged && lastUnknownLogged < 16u) {
        lastUnknownLogged = gGlink->unknown_opens;
        printf("ELDEN-ADSP: glink unknown_opens=%u last=%s names=[%s]\n",
               gGlink->unknown_opens, gGlink->last_unknown, gGlink->unknown_names);
    }
    if (gGlink->unknown_opens && strncmp(native_adsp_text, "crash: ", 7)) note("open: ", gGlink->unknown_names);
    if (gGlink->version_agreed && native_adsp_stats[0] >= StReady && native_adsp_stats[0] < StGlink) {
        stage(StGlink);
        printf("ELDEN-ADSP: glink version agreed\n");
    }
    if (up && native_adsp_stats[0] >= StGlink && native_adsp_stats[0] < StChannel) {
        stage(StChannel);
        printf("ELDEN-ADSP: channel up mask=0x%x\n", up);
    }
}

void service(uint32_t bits)
{
    const uint32_t qmpOwner = __atomic_load_n(&sm8750_aoss_qmp_owner, __ATOMIC_ACQUIRE);
    if ((bits & kEvAop) && (!qmpOwner || qmpOwner == kAdspOwnerTag)) qcom_qmp_step(&gQmp);
    if (bits & (kEvSmp2p | kEvGlink)) serviceSmp2p();
    if (bits & (kEvGlink | kEvSend)) { applyClients(); serviceGlink(); }
}

template <typename F> bool waitUntil(uint32_t ms, F done)
{
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!done()) {
        const uint64_t now = mach_absolute_time();
        if (now >= deadline) return done();
        uint64_t left = 0;
        absolutetime_to_nanoseconds(deadline - now, &left);
        service(waitEvents((uint32_t)(left / 1000000ull) + 1u));
    }
    return true;
}

void clientState(void *context, QcomGlinkChannel *, int up)
{
    auto *c = static_cast<ShengAdspChannel *>(context);
    IOLockLock(gClientLock);
    if (c->connected != (up != 0)) {
        c->connected = (up != 0);
        ++c->epoch;
        c->head = c->count = 0;
    }
    IOLockUnlock(gClientLock);
    if (c->client.state) c->client.state(c->context, up);
}

void clientReceive(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    auto *c = static_cast<ShengAdspChannel *>(context);
    if (c->client.receive) c->client.receive(c->context, data, length);
}

void applyClients()
{
    if (!gGlinkStarted || !gGlink || !gClients) return;
    const QcomGlinkClient glue = {clientState, clientReceive};
    IOLockLock(gClientLock);
    for (unsigned i = 0; i < gClientCount; ++i) {
        ShengAdspChannel &c = gClients[i];
        if (!c.glink) c.glink = qcom_glink_channel(gGlink, c.name, c.intent_size, c.intent_count, c.storage, &glue, &c, c.initiator);
    }
    IOLockUnlock(gClientLock);
}

void pumpSends()
{
    if (!gGlink || !gClients) return;
    for (unsigned i = 0; i < gClientCount; ++i) {
        ShengAdspChannel &c = gClients[i];
        if (!c.glink || !c.glink->up) continue;
        for (;;) {
            IOLockLock(gClientLock);
            if (!c.count || !c.connected) { IOLockUnlock(gClientLock); break; }
            auto *m = &c.queue[c.head];
            if (m->epoch != c.epoch) {
                c.head = (c.head + 1u) % kQueue;
                --c.count;
                IOLockUnlock(gClientLock);
                continue;
            }
            IOLockUnlock(gClientLock);
            const int rc = qcom_glink_send(gGlink, c.glink, m->data, m->length);
            if (rc != QcomGlinkOk) break;
            IOLockLock(gClientLock);
            c.head = (c.head + 1u) % kQueue;
            --c.count;
            IOLockUnlock(gClientLock);
        }
    }
}

bool attachIrqs()
{
    if (!armcpu_spi_attach) return false;
    int rc = 0;
    for (unsigned tries = 0;; ++tries) {
        rc = armcpu_spi_attach(32u + kSpiIpcc, false, ipccIrq, nullptr, nullptr, nullptr);
        if (rc != kIOReturnNotReady || tries == 120) break;
        IOSleep(250);
    }
    if (rc) { fail(StDoorbells, rc); return false; }
    if (armcpu_spi_attach(32u + kSpiRsc, false, rscIrq, nullptr, nullptr, nullptr))
        native_adsp_stats[15] |= 0x80 << 16;
    const uint32_t enable[3] = {
        qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P),
        qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP),
        qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)
    };
    for (uint32_t id : enable) wr(gIpcc, QCOM_IPCC_RECV_ENABLE, id);
    return true;
}

int openFirmware(Image &dtb, Image &adsp)
{
    static const uint32_t pauses[] = {1, 2, 4, 8, 16};
    int rc = 0;
    for (unsigned i = 0;; ++i) {
        rc = openImage(dtb, "modem:adsp_dtb");
        if (!rc) {
            rc = openImage(adsp, "modem:adsp");
            if (!rc) return 0;
            release(dtb);
        }
        if (rc != ENOENT && rc != ENXIO && rc != EIO) return rc;
        if (i == sizeof(pauses) / sizeof(pauses[0])) return rc;
        IOSleep(pauses[i] * 1000u);
    }
}

void shutdownDsp(bool dtb, bool adsp)
{
    if (adsp) scm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdsp, 0, 0);
    if (dtb) scm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtb, 0, 0);
}

bool startAdsp()
{
    Image &dtb = gDtbImage, &adsp = gAdspImage;
    int rc = openFirmware(dtb, adsp);
    if (rc) { note("fw: ", "modem:adsp"); fail(StFirmware, rc); return false; }
    native_adsp_stats[7] = (int32_t)(adsp.size >> 10);
    stage(StFirmware);
    printf("ELDEN-ADSP: fw opened dtb=%lluB adsp=%dKiB\n", (unsigned long long)dtb.size, native_adsp_stats[7]);

    if (qcom_mdt_span(&adsp.mdt) > kAdspSize || qcom_mdt_span(&dtb.mdt) > kDtbSize) {
        fail(StFirmware, -7); release(dtb); release(adsp); return false;
    }
    for (unsigned kind = 0; kind < 2; ++kind) {
        Image &img = kind ? adsp : dtb;
        for (unsigned idx = 0; idx < img.mdt.count; ++idx) {
            if (!img.mdt.segment[idx].load) continue;
            uint64_t pos = 0;
            if (qcom_mdt_place(&img.mdt, idx, kind ? kAdspBase : kDtbBase, kind ? kAdspSize : kDtbSize, &pos)) {
                fail(StFirmware, -7); release(dtb); release(adsp); return false;
            }
        }
    }
    if (native_adsp_stats[3] > 0) {
        fail(StFirmware, -114); release(dtb); release(adsp); return false;
    }

    if ((rc = allocItem(kItemOut, QCOM_SMP2P_ITEM_BYTES))) { fail(StSmp2p, rc); release(dtb); release(adsp); return false; }
    qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(item(kItemOut, nullptr)), 0, kRemotePid);
    gStopEntry = qcom_smp2p_add_entry(&gP2p, "master-kernel");
    gSleepStateEntry = qcom_smp2p_add_entry(&gP2p, "sleepstate");
    if (gSleepStateEntry >= 0) {
        (void)qcom_smp2p_update(&gP2p, gSleepStateEntry, (1u << 12), (1u << 12));
    }
    stage(StSmp2p);
    if (!attachIrqs()) { release(dtb); release(adsp); return false; }
    kickSmp2p();
    stage(StDoorbells);

    if (!acquireOwnerLock(&sm8750_aoss_qmp_owner, kAdspOwnerTag, 3000u)) {
        fail(StLoadState, -16); release(dtb); release(adsp); return false;
    }
    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAoss.va), 0x400u, kickAop, nullptr);
    for (int phase = 0; phase < 4 && qcom_qmp_step(&gQmp) > 0 && gQmp.state != QcomQmpOpen; ++phase)
        waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen || gQmp.state < 0; });
    native_adsp_stats[5] = (native_adsp_stats[5] & ~0xff) | (gQmp.state & 0xff);
    if (gQmp.state != QcomQmpOpen) {
        __atomic_store_n(&sm8750_aoss_qmp_owner, 0u, __ATOMIC_RELEASE);
        fail(StLoadState, gQmp.state); release(dtb); release(adsp); return false;
    }
    qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: adsp, val: on}");
    if (!waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen; })) {
        qcom_qmp_abandon(&gQmp);
        __atomic_store_n(&sm8750_aoss_qmp_owner, 0u, __ATOMIC_RELEASE);
        fail(StLoadState, -60); release(dtb); release(adsp); return false;
    }
    stage(StLoadState);
    __atomic_store_n(&sm8750_aoss_qmp_owner, 0u, __ATOMIC_RELEASE);

    struct CmdDbCopy {
        uint8_t *bytes = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
        ~CmdDbCopy() { if (bytes) IOFreeData(bytes, kCmdDbSize); }
    } copy;
    uint8_t *const db = copy.bytes;
    uint32_t lcx = 0, lmx = 0;
    if (!db || !readCmdDb(db) || qcom_cmd_db_find(db, kCmdDbSize, "lcx.lvl", &gLcx) ||
        qcom_cmd_db_find(db, kCmdDbSize, "lmx.lvl", &gLmx) ||
        qcom_rpmh_level_index(&gLcx, 0xffffffffu, &lcx) || qcom_rpmh_level_index(&gLmx, 0xffffffffu, &lmx)) {
        fail(StRails, -2); release(dtb); release(adsp); return false;
    }
    if ((rc = vote(lcx, lmx))) { fail(StRails, rc); release(dtb); release(adsp); return false; }
    stage(StRails);

    if ((rc = authenticateHeader(dtb, kPasDtb, kDtbBase)) || (rc = loadSegments(dtb, kDtbBase, kDtbSize)) ||
        (rc = scmOk(scm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasDtb, 0, 0)) ? 0 : -3)) {
        fail(StDtb, rc); (void)vote(0, 0); release(dtb); release(adsp); return false;
    }
    stage(StDtb);

    if ((rc = authenticateHeader(adsp, kPasAdsp, kAdspBase)) || (rc = loadSegments(adsp, kAdspBase, kAdspSize))) {
        fail(StLoaded, rc); shutdownDsp(true, false); (void)vote(0, 0); release(dtb); release(adsp); return false;
    }
    stage(StLoaded);

    const uint64_t began = mach_absolute_time();
    if (!scmOk(scm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasAdsp, 0, 0))) {
        fail(StStarted, -3); shutdownDsp(true, false); (void)vote(0, 0); release(dtb); release(adsp); return false;
    }
    stage(StStarted);

    const bool ready = waitUntil(5000, [] { return (gSlave & (kReady | kFatal)) != 0; });
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    native_adsp_stats[8] = (int32_t)(ns / 1000000ull);
    release(dtb);
    release(adsp);
    if (!ready || (gSlave & kFatal)) {
        readCrashReason();
        fail(StReady, ready ? -5 : -60);
        shutdownDsp(true, true);
        if (!gHandedOver) (void)vote(0, 0);
        return false;
    }
    stage(StReady);
    printf("ELDEN-ADSP: ready in %dms slave=0x%x votes=0x%x\n",
           native_adsp_stats[8], native_adsp_stats[3], native_adsp_stats[15]);
    return true;
}

bool startGlink()
{
    int rc = allocItem(kItemGlinkDesc, 32u);
    if (!rc) rc = allocItem(kItemGlinkTx, kGlinkFifo);
    uint32_t size = 0;
    volatile uint8_t *desc = item(kItemGlinkDesc, nullptr), *txf = item(kItemGlinkTx, &size);
    if (rc || !desc || !txf) { fail(StGlink, rc ? rc : -2); return false; }
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    const QcomGlinkFifo tx = {&d[1], &d[0], txf, size}, rx = {&d[3], &d[2], nullptr, 0};
    qcom_glink_init(gGlink, tx, rx, kickGlink, nullptr);
    gGlinkStarted = true;
    applyClients();
    serviceGlink();
    return true;
}

void adspThread(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "elden-adsp");
    elden_bind_ncc0(4);
    const unsigned mode = (unsigned)(uintptr_t)arg;

    /* Wait until 24B156 Data mount completes (UFS LUN 4 + GPU init settled). */
    for (unsigned i = 0; i < 120 && __atomic_load_n(&native_owner_data_status, __ATOMIC_ACQUIRE) != 0; ++i)
        IOSleep(250);
    IOSleep(2000);

    if (!mapWindow(gSmemW, kSmem, kSmemSize) || !mapWindow(gMutex, kMutex, 0x1000u) ||
        !mapWindow(gIpcc, kIpcc, 0x1000u) || !mapWindow(gAoss, kAoss, 0x1000u) ||
        !mapWindow(gRsc, kRscDrv, 0x10000u)) {
        fail(StMapped, -12);
        thread_terminate(current_thread());
        return;
    }
    gSmem = {gSmemW.va, (uint32_t)kSmemSize};
    gLayout = qcom_rsc_layout(rd(gRsc, 0));
    stage(StMapped);
    survey();
    stage(StSurveyed);
    if (mode < 2 || !startAdsp() || !startGlink()) {
        thread_terminate(current_thread());
        return;
    }
    for (;;) {
        bool pending = false;
        for (unsigned i = 0; i < gClientCount; ++i) pending |= (gClients[i].count != 0);
        service(waitEvents(pending ? 1000u : 3600u * 1000u) | (pending ? kEvSend : 0u));
    }
}

int adspSend(ShengAdspChannel *c, uint32_t epoch, bool checkEpoch, const void *data, uint32_t length)
{
    if (!c || !data || !length) return -2;
    if (length > SHENG_ADSP_MAX_MESSAGE) return -1;
    IOLockLock(gClientLock);
    if (!c->connected || (checkEpoch && c->epoch != epoch)) { IOLockUnlock(gClientLock); return -3; }
    if (c->count == kQueue) { IOLockUnlock(gClientLock); return -1; }
    auto &m = c->queue[(c->head + c->count) % kQueue];
    memcpy(m.data, data, length);
    m.length = length;
    m.epoch = c->epoch;
    c->count++;
    IOLockUnlock(gClientLock);
    wake(kEvSend);
    return 0;
}

} // namespace

extern "C" ShengAdspChannel *sheng_adsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count,
                                                int initiator, const ShengAdspClient *client, void *context)
{
    if (!gClientLock || !gClients || !name || !client || !intent_size || intent_size > 65536u || !intent_count ||
        intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS || strlen(name) >= QCOM_GLINK_NAME)
        return nullptr;
    auto *storage = static_cast<uint8_t *>(IOMallocData((vm_size_t)intent_size * intent_count));
    auto *queue = static_cast<ShengAdspChannel::Message *>(IOMallocData(sizeof(ShengAdspChannel::Message) * kQueue));
    IOLockLock(gClientLock);
    ShengAdspChannel *c = (gClientCount < kClients && storage && queue) ? &gClients[gClientCount] : nullptr;
    if (c) {
        bzero(c, sizeof(*c));
        strlcpy(c->name, name, sizeof(c->name));
        c->intent_size = intent_size;
        c->intent_count = intent_count;
        c->initiator = initiator;
        c->client = *client;
        c->context = context;
        c->storage = storage;
        c->queue = queue;
        __atomic_store_n(&gClientCount, gClientCount + 1u, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gClientLock);
    if (!c) {
        if (storage) IOFreeData(storage, (vm_size_t)intent_size * intent_count);
        if (queue) IOFreeData(queue, sizeof(ShengAdspChannel::Message) * kQueue);
        return nullptr;
    }
    wake(kEvSend);
    return c;
}

extern "C" int sheng_adsp_send(ShengAdspChannel *c, const void *data, uint32_t length)
{
    return adspSend(c, 0, false, data, length);
}

extern "C" int sheng_adsp_send_epoch(ShengAdspChannel *c, uint32_t epoch, const void *data, uint32_t length)
{
    return adspSend(c, epoch, true, data, length);
}

extern "C" void elden_adsp_glink_snapshot(uint32_t *unknown_opens, char *names, size_t names_cap)
{
    if (unknown_opens) *unknown_opens = gGlink ? gGlink->unknown_opens : 0u;
    if (names && names_cap) {
        if (gGlink) strlcpy(names, gGlink->unknown_names, names_cap);
        else names[0] = 0;
    }
}

extern "C" int elden_adsp_system_sleep(uint32_t suspend)
{
    if (gSleepStateEntry < 0 || !gP2p.out) return 0;
    const uint32_t want = suspend ? 0u : (1u << 12);
    (void)qcom_smp2p_update(&gP2p, gSleepStateEntry, (1u << 12), want);
    __asm__ volatile ("dsb sy" ::: "memory");
    kickSmp2p();
    if (suspend) IOSleep(10);
    printf("ELDEN-ADSP-PM: sleep=%u sleepstate=0x%x entry=%d\n", suspend, want, gSleepStateEntry);
    return 0;
}

extern "C" void elden_adsp_dump_sleep_stats(void)
{
    if (!gSmemW.va) {
        printf("ELDEN-SMEM-SLEEP: smem unmapped\n");
        return;
    }
    static const struct { const char *name; uint16_t h0; uint16_t h1; uint16_t item; } kSubsys[] = {
        { "apss",        QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, 631u },
        { "adsp",        QCOM_SMEM_HOST_APPS,   2u,                    606u },
        { "adsp_island", QCOM_SMEM_HOST_APPS,   2u,                    613u },
        { "cdsp",        QCOM_SMEM_HOST_APPS,   5u,                    607u },
        { "modem",       QCOM_SMEM_HOST_APPS,   1u,                    605u },
    };
    for (unsigned i = 0; i < sizeof(kSubsys) / sizeof(kSubsys[0]); ++i) {
        QcomSmemPartition part = {};
        uint32_t at = 0, size = 0;
        if (qcom_smem_partition(&gSmem, kSubsys[i].h0, kSubsys[i].h1, &part) != 0 ||
            qcom_smem_find(&gSmem, &part, kSubsys[i].item, &at, &size) != 0 || size < 32u) {
            printf("ELDEN-SMEM-SLEEP: %-11s absent\n", kSubsys[i].name);
            continue;
        }
        const uint32_t tag = qcom_smem_read32(&gSmem, at + 0u);
        const uint32_t cnt = qcom_smem_read32(&gSmem, at + 4u);
        const uint64_t tin = (uint64_t)qcom_smem_read32(&gSmem, at + 8u) |
                             ((uint64_t)qcom_smem_read32(&gSmem, at + 12u) << 32);
        const uint64_t tout = (uint64_t)qcom_smem_read32(&gSmem, at + 16u) |
                              ((uint64_t)qcom_smem_read32(&gSmem, at + 20u) << 32);
        const uint64_t acc = (uint64_t)qcom_smem_read32(&gSmem, at + 24u) |
                             ((uint64_t)qcom_smem_read32(&gSmem, at + 28u) << 32);
        printf("ELDEN-SMEM-SLEEP: %-11s tag=0x%08x cnt=%u acc_ms=%llu in=%llu out=%llu sz=%u\n",
               kSubsys[i].name, tag, cnt, (unsigned long long)(acc / 19200ULL),
               (unsigned long long)tin, (unsigned long long)tout, size);
    }
}

extern "C" int elden_adsp_start(unsigned mode)
{
    if (mode < 1 || mode > 2) return -1;
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0) return 0;
    gGlink = static_cast<QcomGlink *>(IOMallocZeroData(sizeof(QcomGlink)));
    gClients = static_cast<ShengAdspChannel *>(IOMallocZeroData(sizeof(ShengAdspChannel) * kClients));
    gClientLock = IOLockAlloc();
    thread_t t = nullptr;
    if (!gGlink || !gClients || !gClientLock || kernel_thread_start(adspThread, (void *)(uintptr_t)mode, &t) != KERN_SUCCESS) {
        fail(StMapped, -7);
        return -1;
    }
    thread_deallocate(t);
    return 0;
}

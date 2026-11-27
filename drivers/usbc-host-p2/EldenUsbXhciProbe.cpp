/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C Host OTG Phase 2 Zero-Ctor Probe for iPadOS 27.2.1 (24B156).
 *
 * Coordinates:
 *   - Phase 1 hardware layer (EldenUsbHostHw)
 *   - QUPv3 Wrap1 SE5 dual-mode FIFO + SE-DMA I2C5 driver (EldenI2c5Dma) fixing `ptn_rc=-19`
 *     when TZ/XBL qupv3fw locks SE5 with GENI_IF_DISABLE_RO bit 0 (FIFO_IF_DISABLE) == 1
 *   - Phase 2 Type-C PMIC GLINK UCSI (32779) & USBC_PAN (32780) role/orientation coordinator
 *   - Phase 2 late-registered AppleUSBXHCI subclass (EldenUsbXhciDevice)
 *
 * Footprint & safety invariants:
 *   - Zero static C++ constructors (__DATA,__mod_init_func == 0, zero __GLOBAL__sub_I_)
 *   - __DATA_rw <= 64 B (all runtime state heap-allocated via IOMallocZeroData)
 *   - Zero FP/SIMD instructions (-mgeneral-regs-only)
 *   - 100% inert when elden-usb-host == 0 (or absent)
 */
#include "EldenUsbXhciProbe.h"
#include "EldenI2c5Dma.h"
#include "EldenUsbHostHw.h"
#include "EldenUsbTypecRole.h"
#include "EldenUsbXhciDevice.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
void flush_dcache64(addr64_t addr, unsigned count, int phys);
void invalidate_dcache64(addr64_t addr, unsigned count, int phys);
}

namespace {

struct UsbXhciProbeState {
    unsigned mode;
    unsigned requestedPort;
    unsigned holdSeconds;
    unsigned waitSeconds;
    bool usbEarlyEnabled;

    IOMemoryMap *maps[EldenUsbHostWinCount];
    uintptr_t bases[EldenUsbHostWinCount];
    uint32_t sizes[EldenUsbHostWinCount];

    /* 32-bit physical SE-DMA bounce page for QUPv3 Wrap1 SE5 (SID 0xa3 identity CB0). */
    IOBufferMemoryDescriptor *i2c5DmaDesc;
    EldenI2c5DmaBuf i2c5DmaBuf;
    EldenI2c5Bus i2c5Bus;

    IOLock *roleLock;
    EldenUsbHostHw hw;
    EldenTypecCoordinator typec;
    EldenUsbXhciHandle *xhci;

    EldenDwc3Survey survey;
    EldenUsbMuxState mux;
    EldenPtn3222State ptn;
    EldenXhciCaps caps;
    bool typecDirty;
};

static volatile uint32_t gProbeStarted;
static UsbXhciProbeState *volatile gProbeState;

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

static void freeI2c5DmaBuf(UsbXhciProbeState *st)
{
    if (st->i2c5DmaDesc) {
        st->i2c5DmaDesc->complete();
        OSSafeReleaseNULL(st->i2c5DmaDesc);
    }
    memset(&st->i2c5DmaBuf, 0, sizeof(st->i2c5DmaBuf));
}

static void allocI2c5DmaBuf(UsbXhciProbeState *st)
{
    /* Allocate a single 4 KiB physically-contiguous < 4 GiB bounce page (split TX +0, RX +256)
     * so QUPv3 Wrap1 SE5 SE-DMA works directly through Wrap1 SID 0xa3 identity mapping. */
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        4096u,
        0x00000000fffff000ULL);
    if (!desc) return;
    if (desc->prepare() != kIOReturnSuccess) {
        desc->release();
        return;
    }
    IOByteCount segLen = 0;
    const addr64_t pa = desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    auto *va = static_cast<uint8_t *>(desc->getBytesNoCopy());
    if (!pa || !va || segLen < 512u || (pa + 512u) > 0x100000000ULL) {
        desc->complete();
        desc->release();
        return;
    }
    memset(va, 0, 512u);
    st->i2c5DmaDesc         = desc;
    st->i2c5DmaBuf.tx_virt  = va;
    st->i2c5DmaBuf.tx_phys  = (uint64_t)pa;
    st->i2c5DmaBuf.rx_virt  = va + 256u;
    st->i2c5DmaBuf.rx_phys  = (uint64_t)pa + 256ULL;
    st->i2c5DmaBuf.capacity = 256u;
}

static void unmapWindows(UsbXhciProbeState *st)
{
    for (unsigned i = 0; i < EldenUsbHostWinCount; ++i) {
        OSSafeReleaseNULL(st->maps[i]);
        st->bases[i] = 0;
        st->sizes[i] = 0;
    }
}

static bool mapWindows(UsbXhciProbeState *st)
{
    static const struct {
        uint64_t pa;
        uint32_t mapBytes;
        uint32_t pageOff;
        uint32_t winBytes;
    } kWinDesc[EldenUsbHostWinCount] = {
        [EldenUsbHostWinDwc3]     = { ELDEN_USBH_DWC3_PA,          ELDEN_USBH_DWC3_BYTES,    0u,                           ELDEN_USBH_DWC3_BYTES     },
        [EldenUsbHostWinQscratch] = { ELDEN_USBH_QSCRATCH_PAGE_PA, 0x1000u,                  ELDEN_USBH_QSCRATCH_PAGE_OFF, ELDEN_USBH_QSCRATCH_BYTES },
        [EldenUsbHostWinGcc]      = { ELDEN_USBH_GCC_PA,           ELDEN_USBH_GCC_BYTES,     0u,                           ELDEN_USBH_GCC_BYTES      },
        [EldenUsbHostWinTlmmMux]  = { ELDEN_USBH_TLMM_MUX_PA,      ELDEN_USBH_GPIO_STRIDE,   0u,                           ELDEN_USBH_GPIO_STRIDE    },
        [EldenUsbHostWinI2c5Se]   = { ELDEN_USBH_I2C5_SE_PA,       ELDEN_USBH_I2C5_SE_BYTES, 0u,                           ELDEN_USBH_I2C5_SE_BYTES  },
        [EldenUsbHostWinI2c5Sda]  = { ELDEN_USBH_TLMM_I2C5_SDA_PA, ELDEN_USBH_GPIO_STRIDE,   0u,                           ELDEN_USBH_GPIO_STRIDE    },
        [EldenUsbHostWinI2c5Scl]  = { ELDEN_USBH_TLMM_I2C5_SCL_PA, ELDEN_USBH_GPIO_STRIDE,   0u,                           ELDEN_USBH_GPIO_STRIDE    },
    };

    for (unsigned i = 0; i < EldenUsbHostWinCount; ++i) {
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
    return true;
}

static uint32_t hwRead32(void *ctx, enum EldenUsbHostWin w, uint32_t off)
{
    auto *st = static_cast<UsbXhciProbeState *>(ctx);
    const unsigned idx = (unsigned)w;
    if (idx >= EldenUsbHostWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return UINT32_MAX;
    }
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return v;
}

static void hwWrite32(void *ctx, enum EldenUsbHostWin w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<UsbXhciProbeState *>(ctx);
    const unsigned idx = (unsigned)w;
    if (idx >= EldenUsbHostWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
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

static int hwGccLock(void *, bool acquire)
{
    if (!acquire) {
        uint32_t expected = ELDEN_USBH_GCC_OWNER_TAG;
        return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED)
                   ? ELDEN_USBH_OK
                   : ELDEN_USBH_ERR_BUSY;
    }
    for (unsigned i = 0; i < 500u; ++i) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected,
                                        ELDEN_USBH_GCC_OWNER_TAG, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return ELDEN_USBH_OK;
        }
        IODelay(10);
    }
    return ELDEN_USBH_ERR_BUSY;
}

static enum EldenUsbHostWin i2c5WinToUsbWin(enum EldenI2c5Win w)
{
    switch (w) {
    case EldenI2c5WinSe:      return EldenUsbHostWinI2c5Se;
    case EldenI2c5WinGcc:     return EldenUsbHostWinGcc;
    case EldenI2c5WinTlmmSda: return EldenUsbHostWinI2c5Sda;
    case EldenI2c5WinTlmmScl: return EldenUsbHostWinI2c5Scl;
    default:                  return EldenUsbHostWinCount;
    }
}

static uint32_t i2c5Read32(void *ctx, enum EldenI2c5Win w, uint32_t off)
{
    return hwRead32(ctx, i2c5WinToUsbWin(w), off);
}

static void i2c5Write32(void *ctx, enum EldenI2c5Win w, uint32_t off, uint32_t val)
{
    hwWrite32(ctx, i2c5WinToUsbWin(w), off, val);
}

static void i2c5CacheClean(void *, uint64_t phys, uint32_t len)
{
    flush_dcache64((addr64_t)phys, len < 64u ? 64u : len, 1);
}

static void i2c5CacheInvalidate(void *, uint64_t phys, uint32_t len)
{
    invalidate_dcache64((addr64_t)phys, len < 64u ? 64u : len, 1);
}

static int surveyPtn3222ViaSeDma(UsbXhciProbeState *st)
{
    memset(&st->ptn, 0, sizeof(st->ptn));
    int rc = elden_i2c5_acquire(&st->i2c5Bus);
    if (rc != ELDEN_I2C5_OK) return rc;

    rc = elden_i2c5_read_reg(&st->i2c5Bus, ELDEN_USBH_PTN3222_I2C_ADDR,
                             ELDEN_PTN3222_REG_ID0, st->ptn.id_bytes, 3u);
    if (rc == ELDEN_I2C5_OK) {
        st->ptn.id24 = ((uint32_t)st->ptn.id_bytes[0] << 16) |
                       ((uint32_t)st->ptn.id_bytes[1] << 8) |
                       (uint32_t)st->ptn.id_bytes[2];
        st->ptn.id_valid = (st->ptn.id24 == ELDEN_PTN3222_EXPECTED_ID);
        if (!st->ptn.id_valid) {
            rc = ELDEN_USBH_ERR_NODEV;
        } else {
            (void)elden_i2c5_read8(&st->i2c5Bus, ELDEN_USBH_PTN3222_I2C_ADDR, ELDEN_PTN3222_REG_TUNE_06, &st->ptn.tune_06);
            (void)elden_i2c5_read8(&st->i2c5Bus, ELDEN_USBH_PTN3222_I2C_ADDR, ELDEN_PTN3222_REG_TUNE_07, &st->ptn.tune_07);
            (void)elden_i2c5_read8(&st->i2c5Bus, ELDEN_USBH_PTN3222_I2C_ADDR, ELDEN_PTN3222_REG_TUNE_08, &st->ptn.tune_08);
            (void)elden_i2c5_read8(&st->i2c5Bus, ELDEN_USBH_PTN3222_I2C_ADDR, ELDEN_PTN3222_REG_TUNE_0A, &st->ptn.tune_0a);
        }
    }
    (void)elden_i2c5_release(&st->i2c5Bus);
    return rc;
}

static void runSurvey(UsbXhciProbeState *st)
{
    const int dwcRc  = elden_usbh_dwc3_survey(&st->hw, &st->survey);
    const int muxRc  = elden_usbh_mux_read(&st->hw, &st->mux);
    const int xhciRc = (dwcRc == ELDEN_USBH_OK) ? elden_usbh_xhci_read_caps(&st->hw, &st->caps) : dwcRc;
    const int ptnRc  = surveyPtn3222ViaSeDma(st);

    printf("ELDEN-USBH-P2: survey mode=%u early=%u dwc_rc=%d snpsid=%08x gctl=%08x prtcap=%u | mux_rc=%d port=%s | ptn_rc=%d id=%06x(%u) i2c5_fw=%04x ifdis=%x dma=%u | xhci_rc=%d ver=%04x ports=%u\n",
           st->mode, (unsigned)st->usbEarlyEnabled, dwcRc, st->survey.snpsid, st->survey.gctl,
           st->survey.prtcapdir, muxRc,
           (st->mux.port == EldenUsbPortShortEdge) ? "short-edge" : "long-edge",
           ptnRc, st->ptn.id24, (unsigned)st->ptn.id_valid,
           st->i2c5Bus.se_fw & 0xffffu, st->i2c5Bus.if_disable & 0xfu,
           (unsigned)(st->i2c5Bus.if_disable & ELDEN_I2C5_IF_DISABLE_FIFO),
           xhciRc, (unsigned)st->caps.hciversion, (unsigned)st->caps.max_ports);
}

static bool waitForIobsd(unsigned waitSec)
{
    OSDictionary *match = IOService::resourceMatching("IOBSD");
    IOService *svc = match ? IOService::waitForMatchingService(match, (uint64_t)waitSec * NSEC_PER_SEC) : nullptr;
    OSSafeReleaseNULL(match);
    if (!svc) return false;
    svc->release();
    return true;
}

static void handlePendingTypecUpdate(UsbXhciProbeState *st)
{
    EldenTypecDecision target;
    EldenTypecTransitionPlan plan;

    IOLockLock(st->roleLock);
    const bool dirty = st->typecDirty;
    st->typecDirty = false;
    if (dirty) {
        target = elden_usb_typec_arbitrate(&st->typec);
        plan   = elden_usb_typec_plan_transition(&st->typec, target);
    }
    IOLockUnlock(st->roleLock);

    if (!dirty || !plan.changed) return;

    printf("ELDEN-USBH-P2: Type-C transition role %u->%u conn %u->%u gpio29=%u orient=%u\n",
           (unsigned)plan.old_role, (unsigned)plan.new_role,
           (unsigned)plan.old_connector, (unsigned)plan.new_connector,
           (unsigned)plan.target_gpio29, (unsigned)plan.new_orientation);

    /* Break-before-make: tear down active AppleUSBXHCI before switching GPIO 29 or role. */
    if (plan.need_teardown_old && st->xhci) {
        (void)elden_usb_xhci_device_teardown(st->xhci, true);
        st->xhci = nullptr;
    }

    IOLockLock(st->roleLock);
    const int applyRc = elden_usb_typec_apply_transition(&st->typec, &st->hw, &plan, false, true);
    IOLockUnlock(st->roleLock);
    if (applyRc != ELDEN_USBH_OK) {
        printf("ELDEN-USBH-P2: Type-C mux transition failed rc=%d\n", applyRc);
        return;
    }

    /* Apply Long-Edge C1 PTN3222 tuning via dual-mode SE-DMA I2C5 when needed. */
    if (plan.need_ptn3222_tune && st->ptn.id_valid) {
        static const struct { uint8_t reg; uint8_t val; } kTune[4] = {
            { ELDEN_PTN3222_REG_TUNE_06, 0x40u },
            { ELDEN_PTN3222_REG_TUNE_07, 0x22u },
            { ELDEN_PTN3222_REG_TUNE_08, 0x65u },
            { ELDEN_PTN3222_REG_TUNE_0A, 0x03u },
        };
        if (elden_i2c5_acquire(&st->i2c5Bus) == ELDEN_I2C5_OK) {
            for (unsigned i = 0; i < 4u; ++i) {
                (void)elden_i2c5_write8(&st->i2c5Bus, ELDEN_USBH_PTN3222_I2C_ADDR, kTune[i].reg, kTune[i].val);
            }
            (void)elden_i2c5_release(&st->i2c5Bus);
        }
    }

    if (plan.need_enter_new && plan.new_role == EldenTypecRoleHost && !st->xhci) {
        const EldenUsbXhciConfig cfg = {
            st->mode,
            st->usbEarlyEnabled,
            plan.new_connector,
            st->ptn.id_valid,
            true,
            20000u,
        };
        const int pubRc = elden_usb_xhci_device_publish(&cfg, &st->hw, &st->xhci);
        printf("ELDEN-USBH-P2: Type-C re-publish AppleUSBXHCI rc=%d\n", pubRc);
    }
}

static void xhciProbeWorker(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "elden-usbh-p2");
    auto *st = static_cast<UsbXhciProbeState *>(arg);

    /* Allow Touch SPI4 (Wrap1 SE4) and early boot I2C/SMMU init to settle. */
    IOSleep(2000);

    const enum EldenUsbHostP2Policy policy =
        elden_usbh_p2_policy_evaluate(st->mode, st->usbEarlyEnabled);

    if (policy == EldenUsbHostP2RefusedGadgetActive) {
        printf("ELDEN-USBH-P2: REFUSED mode=%u because elden-usb-early=1 (preserving ELDEN-XNU console; pass elden-usb-host=2 to override or =1 for survey)\n",
               st->mode);
        gProbeState = nullptr;
        if (st->roleLock) IOLockFree(st->roleLock);
        IOFreeData(st, sizeof(*st));
        thread_terminate(current_thread());
        return;
    }

    if (!mapWindows(st)) {
        printf("ELDEN-USBH-P2: MMIO map failed mode=%u\n", st->mode);
        gProbeState = nullptr;
        if (st->roleLock) IOLockFree(st->roleLock);
        IOFreeData(st, sizeof(*st));
        thread_terminate(current_thread());
        return;
    }

    allocI2c5DmaBuf(st);
    const EldenI2c5Io i2cIo = {
        st, i2c5Read32, i2c5Write32, hwDelayUs, hwBarrier, hwGccLock,
        i2c5CacheClean, i2c5CacheInvalidate
    };
    (void)elden_i2c5_init_ctx(&st->i2c5Bus, &i2cIo,
                              st->i2c5DmaDesc ? &st->i2c5DmaBuf : nullptr,
                              true /* 100 kHz safe default matching Linux TB322FC DTS */);

    const EldenUsbHostIo hwIo = { st, hwRead32, hwWrite32, hwDelayUs, hwBarrier, hwGccLock };
    (void)elden_usbh_init(&st->hw, &hwIo);
    elden_usb_typec_init(&st->typec);

    /* Step 1: Strictly read-only hardware survey (safe even with gadget console active). */
    runSurvey(st);

    if (policy == EldenUsbHostP2SurveyOnly) {
        gProbeState = nullptr;
        freeI2c5DmaBuf(st);
        unmapWindows(st);
        if (st->roleLock) IOLockFree(st->roleLock);
        IOFreeData(st, sizeof(*st));
        thread_terminate(current_thread());
        return;
    }

    /* Step 2: Wait for IOBSD so IOUSBHostFamily / HID / MassStorage / LIFS can publish cleanly. */
    if (!waitForIobsd(st->waitSeconds)) {
        printf("ELDEN-USBH-P2: IOBSD not ready after %us; aborting\n", st->waitSeconds);
        gProbeState = nullptr;
        freeI2c5DmaBuf(st);
        unmapWindows(st);
        if (st->roleLock) IOLockFree(st->roleLock);
        IOFreeData(st, sizeof(*st));
        thread_terminate(current_thread());
        return;
    }

    /* Step 3: Seed initial Type-C host connector (default Long-Edge C1, or Short-Edge C2). */
    const enum EldenTypecConnector initConn =
        (st->requestedPort != 0u) ? EldenTypecConnShortEdge : EldenTypecConnLongEdge;
    IOLockLock(st->roleLock);
    (void)elden_usb_typec_set_port_event(&st->typec, initConn, true, true, true,
                                         EldenTypecPartnerUfp, EldenTypecOrientNormal);
    const EldenTypecDecision initDec = elden_usb_typec_arbitrate(&st->typec);
    const EldenTypecTransitionPlan initPlan = elden_usb_typec_plan_transition(&st->typec, initDec);
    (void)elden_usb_typec_apply_transition(&st->typec, nullptr, &initPlan, false, false);
    IOLockUnlock(st->roleLock);

    /* Step 4: Publish native AppleUSBXHCI subclass (EldenUsbXhciDevice). */
    const EldenUsbXhciConfig cfg = {
        st->mode,
        st->usbEarlyEnabled,
        initConn,
        st->ptn.id_valid,
        true,   /* keep USB3 SS port powered off until QMP v8 PHY bring-up */
        20000u,
    };
    const int pubRc = elden_usb_xhci_device_publish(&cfg, &st->hw, &st->xhci);
    if (pubRc != ELDEN_USBH_OK) {
        printf("ELDEN-USBH-P2: publish failed rc=%d\n", pubRc);
        gProbeState = nullptr;
        freeI2c5DmaBuf(st);
        unmapWindows(st);
        if (st->roleLock) IOLockFree(st->roleLock);
        IOFreeData(st, sizeof(*st));
        thread_terminate(current_thread());
        return;
    }

    /* Step 5: Monitor SMMU CB3 faults, live Type-C role transitions, and optional hold timeout. */
    uint32_t lastDevs = UINT32_MAX;
    uint32_t lastVidPid = 0u;
    for (uint32_t sec = 0u;; ++sec) {
        IOSleep(1000);
        handlePendingTypecUpdate(st);

        if (st->xhci) {
            uint32_t gfsr = 0u;
            const uint32_t fsr = elden_usb_xhci_device_poll_fault(st->xhci, &gfsr);
            if (fsr != 0u) {
                printf("ELDEN-USBH-P2: SMMU CB3 fault fsr=%08x gfsr=%08x; tearing down safely\n", fsr, gfsr);
                break;
            }
            EldenUsbXhciStats stats;
            elden_usb_xhci_device_get_stats(st->xhci, &stats);
            if (stats.enumerated_devices != lastDevs || stats.last_vid_pid != lastVidPid) {
                lastDevs = stats.enumerated_devices;
                lastVidPid = stats.last_vid_pid;
                printf("ELDEN-USBH-P2: devices=%u last=%04x:%04x irqs=%u pwr=%u port=%u\n",
                       stats.enumerated_devices, stats.last_vid_pid >> 16, stats.last_vid_pid & 0xffffu,
                       stats.irq_count, stats.power_state, (unsigned)stats.active_port);
            }
        }

        if (st->holdSeconds > 0u && sec + 1u >= st->holdSeconds) {
            printf("ELDEN-USBH-P2: hold=%us elapsed; clean teardown\n", st->holdSeconds);
            break;
        }
    }

    gProbeState = nullptr;
    if (st->xhci) {
        (void)elden_usb_xhci_device_teardown(st->xhci, true);
        st->xhci = nullptr;
    }
    freeI2c5DmaBuf(st);
    unmapWindows(st);
    if (st->roleLock) IOLockFree(st->roleLock);
    IOFreeData(st, sizeof(*st));
    thread_terminate(current_thread());
}

} // namespace

extern "C" int elden_usb_xhci_ucsi_message(const uint8_t *data, size_t bytes, uint8_t queried_connector)
{
    UsbXhciProbeState *st = gProbeState;
    if (!st || !st->roleLock || !data || bytes < 12u) {
        return (int)EldenTypecParseIgnored;
    }
    IOLockLock(st->roleLock);
    const enum EldenTypecParseKind kind =
        elden_usb_typec_parse_glink_message(&st->typec, data, bytes, queried_connector);
    if (kind == EldenTypecParseUcsiStatus || kind == EldenTypecParseAltmodeEvt) {
        st->typecDirty = true;
    }
    IOLockUnlock(st->roleLock);
    return (int)kind;
}

extern "C" void elden_usb_xhci_probe(void)
{
    const unsigned mode = readConfigU32("elden-usb-host", 0u);
    if (mode == 0u) return; /* 100% inert by default */
    if (__atomic_exchange_n(&gProbeStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    auto *st = static_cast<UsbXhciProbeState *>(IOMallocZeroData(sizeof(UsbXhciProbeState)));
    if (!st) {
        printf("ELDEN-USBH-P2: probe state alloc failed\n");
        return;
    }
    st->roleLock        = IOLockAlloc();
    st->mode            = mode;
    st->requestedPort   = readConfigU32("elden-usb-host-port", 0u);
    st->holdSeconds     = readConfigU32("elden-usb-host-hold", 0u);
    st->waitSeconds     = readConfigU32("elden-usb-host-wait", 120u);
    st->usbEarlyEnabled = (readConfigU32("elden-usb-early", 0u) != 0u);
    if (!st->roleLock) {
        IOFreeData(st, sizeof(*st));
        return;
    }

    gProbeState = st;
    thread_t thr = THREAD_NULL;
    const kern_return_t kr = kernel_thread_start(xhciProbeWorker, st, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        printf("ELDEN-USBH-P2: worker thread start failed kr=%d\n", (int)kr);
        gProbeState = nullptr;
        IOLockFree(st->roleLock);
        IOFreeData(st, sizeof(*st));
    }
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C Host OTG Phase 2:
 * Native AppleUSBXHCI subclass (EldenUsbXhciDevice) + provider nub (EldenUsbXhciNub)
 * for iPadOS 27.2.1 (24B156, arm64e PAC).
 *
 * Build notes:
 *   - Compiled with -Oz -Wall -Wextra -Werror -mgeneral-regs-only -fno-sanitize=signed-integer-overflow
 *   - __DATA,__mod_init_func MUST be stripped and __GLOBAL__sub_I_EldenUsbXhciDevice.cpp globalized
 *     via llvm-objcopy so OSMetaClass constructors run ONLY after OSKextLoadKextWithIdentifier
 *     loads com.apple.driver.usb.AppleUSBXHCI, bracketed by preModLoad/postModLoad.
 *   - All 323 vtable slots and arm64e PAC diversities are verified against apple-usb-xhci-24B156.json.
 */
#include "AppleUSBXHCI_24B156.h"
#include "EldenUsbXhciDevice.h"
#include "EldenUsbXhciSmmu.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <mach/kmod.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *identifier);
extern "C" void elden_usb_xhci_static_init(void) __asm__("__GLOBAL__sub_I_EldenUsbXhciDevice.cpp");

extern "C" {
extern int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                             uint32_t *readback, uint64_t *router) __attribute__((weak_import));
extern int armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
extern int elden_usb_console_release(void) __attribute__((weak_import));
extern int elden_usb_console_reclaim(void) __attribute__((weak_import));
extern int (*elden_usb_panic_reclaim_cb)(void) __attribute__((weak_import));
}

class EldenUsbXhciNub;
class EldenUsbXhciDevice;

struct EldenUsbXhciHandle {
    EldenUsbHostHw *hw;
    EldenUsbXhciNub *nub;
    EldenUsbXhciDevice *controller;

    IOMemoryMap *smmuMap;
    volatile uint32_t *smmuVa;
    IOLock *smmuLock;
    IOBufferMemoryDescriptor *smmuTableBuf;
    EldenXhciSmmuSurvey smmuSurvey;
    EldenXhciSmmuTakeover smmuTakeover;

    volatile bool shuttingDown;
    volatile uint32_t irqCount;
    bool consoleReleased;
    bool published;
    enum EldenTypecConnector activePort;
};

namespace {

static EldenUsbXhciHandle *volatile gActiveHandle;
static volatile int gClassesRegistered;
static bool gSpiAttached;

static inline void dsbSy()
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t smmuRead32(void *ctx, uint32_t off)
{
    auto *h = static_cast<EldenUsbXhciHandle *>(ctx);
    if (!h || !h->smmuVa || (off & 3u) || off + 4u > ELDEN_XHCI_SMMU_WINDOW_BYTES) return UINT32_MAX;
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(h->smmuVa + (off >> 2)) : "memory");
    return v;
}

static void smmuWrite32(void *ctx, uint32_t off, uint32_t val)
{
    auto *h = static_cast<EldenUsbXhciHandle *>(ctx);
    if (!h || !h->smmuVa || (off & 3u) || off + 4u > ELDEN_XHCI_SMMU_WINDOW_BYTES) return;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(h->smmuVa + (off >> 2)) : "memory");
}

static void smmuBarrier(void *)
{
    dsbSy();
}

static void smmuDelayUs(void *, unsigned us)
{
    IODelay(us);
}

static void smmuCleanDcache(void *, const void *start, size_t bytes)
{
    const uintptr_t begin = reinterpret_cast<uintptr_t>(start) & ~uintptr_t(63u);
    const uintptr_t end   = reinterpret_cast<uintptr_t>(start) + bytes;
    for (uintptr_t at = begin; at < end; at += 64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    }
    dsbSy();
}

static EldenXhciSmmuOps makeSmmuOps(EldenUsbXhciHandle *h)
{
    EldenXhciSmmuOps ops;
    ops.ctx          = h;
    ops.read32       = smmuRead32;
    ops.write32      = smmuWrite32;
    ops.barrier      = smmuBarrier;
    ops.delay_us     = smmuDelayUs;
    ops.clean_dcache = smmuCleanDcache;
    return ops;
}

static int panicReclaimCallback()
{
    EldenUsbXhciHandle *h = gActiveHandle;
    if (armcpu_spi_mask) {
        (void)armcpu_spi_mask(ELDEN_USBH_IRQ_CORE_INTID, true);
    }
    if (!h) return 0;
    h->shuttingDown = true;

    /* Register-only panic path (no alloc, no lock): halt xHCI + restore DWC3 device role + undo SMMU CB3. */
    if (h->hw) {
        (void)elden_usbh_teardown(h->hw, true);
    }
    if (h->smmuTakeover.active && h->smmuVa) {
        const EldenXhciSmmuOps ops = makeSmmuOps(h);
        if (elden_xhci_smmu_undo(&ops, &h->smmuTakeover) != EldenXhciSmmuOk) {
            return -1;
        }
    }
    return 0;
}

static bool registerXhciClasses()
{
    const int cur = __atomic_load_n(&gClassesRegistered, __ATOMIC_ACQUIRE);
    if (cur != 0) return cur > 0;

    /* AppleUSBXHCI pulls IOUSBHostFamily, AppleUSBCommon, IOAccessoryManager, IOPortFamily. */
    const kern_return_t kr = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
    if (kr != KERN_SUCCESS) {
        printf("ELDEN-USBH-P2: OSKextLoadKextWithIdentifier(AppleUSBXHCI) failed kr=%#x\n", (unsigned)kr);
        __atomic_store_n(&gClassesRegistered, -1, __ATOMIC_RELEASE);
        return false;
    }

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!modHandle) {
        printf("ELDEN-USBH-P2: OSMetaClass::preModLoad failed\n");
        __atomic_store_n(&gClassesRegistered, -1, __ATOMIC_RELEASE);
        return false;
    }

    elden_usb_xhci_static_init();
    const OSReturn post = OSMetaClass::postModLoad(modHandle);
    const bool ok = (post == kOSReturnSuccess);
    printf("ELDEN-USBH-P2: late metaclass registration ok=%u post=%#x\n", (unsigned)ok, (unsigned)post);
    __atomic_store_n(&gClassesRegistered, ok ? 1 : -1, __ATOMIC_RELEASE);
    return ok;
}

static void powerOffSuperSpeedPort(EldenUsbHostHw *hw)
{
    if (!hw) return;
    EldenXhciCaps caps;
    if (elden_usbh_xhci_read_caps(hw, &caps) != ELDEN_USBH_OK) return;
    /* SM8750 DWC3 exposes 2 root ports: port 0 = USB2 HS (eUSB2 + PTN3222DUK),
     * port 1 = USB3 SS (QMP v8 combo PHY, Phase 3). Keep SS port powered off in Phase 2. */
    if (caps.max_ports >= 2u) {
        (void)elden_usbh_xhci_port_power(hw, 1u, false);
    }
}

} // namespace

/* ---------------- Provider Nub (usb-host0, MMIO 0x0a600000+0x8000, SPI 165) ---------------- */
class EldenUsbXhciNub : public IOService {
    OSDeclareDefaultStructors(EldenUsbXhciNub)

    IOInterruptAction _action = nullptr;
    OSObject *_target = nullptr;
    void *_refcon = nullptr;
    bool _enabled = false;

    static void spiPrimaryHandler(void *)
    {
        EldenUsbXhciHandle *h = gActiveHandle;
        if (!h) return;
        __atomic_fetch_add(&h->irqCount, 1u, __ATOMIC_RELAXED);
        EldenUsbXhciNub *self = h->nub;
        if (self && self->_action) {
            self->_action(self->_target, self->_refcon, self, 0);
        }
    }

    void syncSpiMask()
    {
        EldenUsbXhciHandle *h = gActiveHandle;
        if (armcpu_spi_mask && h && h->nub == this) {
            (void)armcpu_spi_mask(ELDEN_USBH_IRQ_CORE_INTID, !_enabled);
        }
    }

public:
    static void routeTo(EldenUsbXhciHandle *h)
    {
        if (armcpu_spi_mask) {
            (void)armcpu_spi_mask(ELDEN_USBH_IRQ_CORE_INTID, true);
        }
        gActiveHandle = h;
        __asm__ volatile("dmb ish" ::: "memory");
        if (h && h->nub) {
            h->nub->syncSpiMask();
        }
    }

    IOReturn getInterruptType(int source, int *interruptType) override
    {
        if (source != 0 || !interruptType) return kIOReturnNoInterrupt;
        *interruptType = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }

    IOReturn registerInterrupt(int source, OSObject *target,
                               IOInterruptAction handler, void *refCon) override
    {
        if (source != 0 || !handler) return kIOReturnNoInterrupt;
        if (_action) return kIOReturnNoResources;
        if (!armcpu_spi_attach || !armcpu_spi_mask) return kIOReturnUnsupported;

        _target  = target;
        _refcon  = refCon;
        _action  = handler;
        _enabled = false;
        __asm__ volatile("dmb ish" ::: "memory");

        if (!gSpiAttached) {
            if (armcpu_spi_attach(ELDEN_USBH_IRQ_CORE_INTID, false, spiPrimaryHandler,
                                  nullptr, nullptr, nullptr) != 0) {
                _action = nullptr;
                _target = nullptr;
                _refcon = nullptr;
                return kIOReturnNoResources;
            }
            gSpiAttached = true;
        }
        syncSpiMask();
        return kIOReturnSuccess;
    }

    IOReturn unregisterInterrupt(int source) override
    {
        if (source != 0) return kIOReturnNoInterrupt;
        _enabled = false;
        syncSpiMask();
        _action = nullptr;
        _target = nullptr;
        _refcon = nullptr;
        return kIOReturnSuccess;
    }

    IOReturn enableInterrupt(int source) override
    {
        if (source != 0) return kIOReturnNoInterrupt;
        _enabled = true;
        syncSpiMask();
        return kIOReturnSuccess;
    }

    IOReturn disableInterrupt(int source) override
    {
        if (source != 0) return kIOReturnNoInterrupt;
        _enabled = false;
        syncSpiMask();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(EldenUsbXhciNub, IOService)

/* ---------------- Native AppleUSBXHCI Subclass (323/323 PAC vtable verified) ---------------- */
class EldenUsbXhciDevice : public AppleUSBXHCI {
    OSDeclareDefaultStructors(EldenUsbXhciDevice)

public:
    /* Slot 188 (PAC div 0x4c77): desired power state (3 = ON while host role is active). */
    uint32_t XHCI_DESIRED_POWER() override
    {
        EldenUsbXhciHandle *h = gActiveHandle;
        return (h && h->shuttingDown) ? 0u : 3u;
    }

    /* Slot 315 (PAC div 0xe26f): safe/atomic two-word 32-bit MMIO read (lo then hi). */
    uint64_t XHCI_READ64(void *base, uint32_t offset) override
    {
        const volatile uint32_t *at =
            reinterpret_cast<const volatile uint32_t *>(static_cast<const uint8_t *>(base) + offset);
        uint32_t lo = 0u, hi = 0u;
        __asm__ volatile("ldr %w0, [%1]" : "=r"(lo) : "r"(at) : "memory");
        __asm__ volatile("dsb ld" ::: "memory");
        __asm__ volatile("ldr %w0, [%1]" : "=r"(hi) : "r"(at + 1) : "memory");
        return (uint64_t)lo | ((uint64_t)hi << 32);
    }

    /* Slot 317 (PAC div 0x6089): SM8750 DWC3 write-64-hi-lo-quirk (hi word BEFORE lo word). */
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override
    {
        volatile uint32_t *at =
            reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        const uint32_t hi = (uint32_t)(value >> 32);
        const uint32_t lo = (uint32_t)(value & 0xffffffffu);
        __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(hi), "r"(at + 1) : "memory");
        __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(lo), "r"(at) : "memory");
    }
};
OSDefineMetaClassAndStructors(EldenUsbXhciDevice, AppleUSBXHCI)
static_assert(sizeof(EldenUsbXhciDevice) == 0xf88, "EldenUsbXhciDevice base layout size mismatch");

/* ---------------- Public C Lifecycle API ---------------- */

extern "C" int elden_usb_xhci_device_teardown(EldenUsbXhciHandle *h, bool restore_device_role)
{
    if (!h) return ELDEN_USBH_ERR_INVAL;
    int firstErr = ELDEN_USBH_OK;

    h->shuttingDown = true;

    if (h->nub) {
        h->nub->terminate(kIOServiceSynchronous);
        OSSafeReleaseNULL(h->nub);
    }
    OSSafeReleaseNULL(h->controller);

    if (gActiveHandle == h) {
        EldenUsbXhciNub::routeTo(nullptr);
    }
    if (&elden_usb_panic_reclaim_cb && elden_usb_panic_reclaim_cb == panicReclaimCallback) {
        elden_usb_panic_reclaim_cb = nullptr;
    }

    if (h->hw) {
        const int rc = elden_usbh_teardown(h->hw, restore_device_role);
        if (rc != ELDEN_USBH_OK && firstErr == ELDEN_USBH_OK) firstErr = rc;
    }

    if (h->smmuTakeover.active && h->smmuVa) {
        const EldenXhciSmmuOps ops = makeSmmuOps(h);
        if (h->smmuLock) IOLockLock(h->smmuLock);
        const int rc = elden_xhci_smmu_undo(&ops, &h->smmuTakeover);
        if (h->smmuLock) IOLockUnlock(h->smmuLock);
        if (rc != EldenXhciSmmuOk && firstErr == ELDEN_USBH_OK) {
            firstErr = ELDEN_USBH_ERR_IO;
        }
    }

    OSSafeReleaseNULL(h->smmuTableBuf);
    OSSafeReleaseNULL(h->smmuMap);
    h->smmuVa = nullptr;
    if (h->smmuLock) {
        IOLockFree(h->smmuLock);
        h->smmuLock = nullptr;
    }

    if (h->consoleReleased && elden_usb_console_reclaim) {
        const int rec = elden_usb_console_reclaim();
        printf("ELDEN-USBH-P2: console reclaim rc=%d\n", rec);
        h->consoleReleased = false;
    }

    h->published = false;
    IOFreeData(h, sizeof(*h));
    return firstErr;
}

extern "C" int elden_usb_xhci_device_publish(const EldenUsbXhciConfig *cfg,
                                             EldenUsbHostHw *hw,
                                             EldenUsbXhciHandle **out_handle)
{
    if (!cfg || !hw || !out_handle) return ELDEN_USBH_ERR_INVAL;
    *out_handle = nullptr;

    /* Enforce gadget-coexistence guard: elden-usb-host >= 2 is mandatory to publish AppleUSBXHCI. */
    const enum EldenUsbHostP2Policy pol =
        elden_usbh_p2_policy_evaluate(cfg->host_mode, cfg->usb_early_active);
    if (pol != EldenUsbHostP2PublishXhci && pol != EldenUsbHostP2PublishXhciOverride) {
        return ELDEN_USBH_ERR_BLOCKED;
    }
    if (gActiveHandle != nullptr) {
        return ELDEN_USBH_ERR_BUSY;
    }

    auto *h = static_cast<EldenUsbXhciHandle *>(IOMallocZeroData(sizeof(EldenUsbXhciHandle)));
    if (!h) return ELDEN_USBH_ERR_IO;
    h->hw = hw;
    h->activePort = (cfg->port == EldenTypecConnShortEdge)
                        ? EldenTypecConnShortEdge
                        : EldenTypecConnLongEdge;

    /* 1. Release ELDEN-XNU gadget console cleanly if active under explicit mode=2 override. */
    if (cfg->usb_early_active && elden_usb_console_release) {
        const int rel = elden_usb_console_release();
        printf("ELDEN-USBH-P2: console release rc=%d\n", rel);
        if (rel < 0) {
            IOFreeData(h, sizeof(*h));
            return ELDEN_USBH_ERR_BUSY;
        }
        h->consoleReleased = (rel == 0);
    }

    /* 2. Take over APPS SMMU 0x15000000 SID 0x40 CB3 with Stage-1 WB inner-shareable 1:1 DMA. */
    h->smmuLock = IOLockAlloc();
    IODeviceMemory *smmuMem = IODeviceMemory::withRange(ELDEN_USBH_SMMU_PA, ELDEN_XHCI_SMMU_WINDOW_BYTES);
    h->smmuMap = smmuMem ? smmuMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(smmuMem);
    h->smmuVa = h->smmuMap ? reinterpret_cast<volatile uint32_t *>(h->smmuMap->getVirtualAddress()) : nullptr;
    if (!h->smmuLock || !h->smmuVa) {
        (void)elden_usb_xhci_device_teardown(h, true);
        return ELDEN_USBH_ERR_IO;
    }

    const EldenXhciSmmuOps smmuOps = makeSmmuOps(h);
    const EldenXhciSmmuPolicy smmuPol = {
        ELDEN_USBH_SMMU_SID,
        cfg->smmu_settle_us ? cfg->smmu_settle_us : 20000u,
        0,
    };

    IOLockLock(h->smmuLock);
    const int svRc = elden_xhci_smmu_survey(&smmuOps, &smmuPol, &h->smmuSurvey);
    IOLockUnlock(h->smmuLock);
    printf("ELDEN-USBH-P2: smmu survey rc=%d group=%u bank=%d in_place=%d\n",
           svRc, h->smmuSurvey.group, h->smmuSurvey.chosen_bank, h->smmuSurvey.in_place);
    if (svRc != EldenXhciSmmuOk) {
        (void)elden_usb_xhci_device_teardown(h, true);
        return ELDEN_USBH_ERR_IO;
    }

    h->smmuTableBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
            IOOptionBits(kIOMemoryMapperNone),
        4096u, 4096u);
    if (!h->smmuTableBuf) {
        (void)elden_usb_xhci_device_teardown(h, true);
        return ELDEN_USBH_ERR_IO;
    }

    auto *tableVa = static_cast<uint64_t *>(h->smmuTableBuf->getBytesNoCopy());
    const uint64_t tablePa = h->smmuTableBuf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!tableVa || !tablePa) {
        (void)elden_usb_xhci_device_teardown(h, true);
        return ELDEN_USBH_ERR_IO;
    }
    bzero(tableVa, 4096u);
    elden_xhci_smmu_build_identity(tableVa);

    IOLockLock(h->smmuLock);
    const int tkRc = elden_xhci_smmu_takeover(&smmuOps, &smmuPol, &h->smmuSurvey,
                                              tablePa, tableVa, &h->smmuTakeover);
    IOLockUnlock(h->smmuLock);
    printf("ELDEN-USBH-P2: smmu takeover rc=%d bank=%u table_pa=%llx rb_fail=%#x\n",
           tkRc, h->smmuTakeover.bank, (unsigned long long)tablePa, h->smmuTakeover.rb_fail);
    if (tkRc != EldenXhciSmmuOk) {
        (void)elden_usb_xhci_device_teardown(h, true);
        return ELDEN_USBH_ERR_IO;
    }

    /* Install panic-reclaim callback before mutating DWC3 to Host mode. */
    if (&elden_usb_panic_reclaim_cb) {
        elden_usb_panic_reclaim_cb = panicReclaimCallback;
    }

    /* 3. Select TLMM GPIO 29 port mux, optionally tune PTN3222DUK on Long-Edge C1,
     *    clear QSCRATCH device overrides, and switch DWC3 core to Host mode. */
    const enum EldenUsbPort hwPort = (h->activePort == EldenTypecConnShortEdge)
                                         ? EldenUsbPortShortEdge
                                         : EldenUsbPortLongEdge;
    int rc = elden_usbh_mux_select(hw, hwPort);
    if (rc == ELDEN_USBH_OK && cfg->apply_ptn3222_tuning && hwPort == EldenUsbPortLongEdge) {
        if (elden_usbh_i2c5_init(hw) == ELDEN_USBH_OK) {
            (void)elden_usbh_ptn3222_apply_long_edge_tuning(hw);
            (void)elden_usbh_i2c5_release(hw);
        }
    }
    if (rc == ELDEN_USBH_OK) {
        rc = elden_usbh_dwc3_set_host_mode(hw, false);
    }
    if (rc != ELDEN_USBH_OK) {
        printf("ELDEN-USBH-P2: host HW init failed rc=%d\n", rc);
        (void)elden_usb_xhci_device_teardown(h, true);
        return rc;
    }
    if (cfg->disable_ss_root_port) {
        powerOffSuperSpeedPort(hw);
    }

    /* 4. Load com.apple.driver.usb.AppleUSBXHCI and late-register our OSMetaClass pair. */
    if (!registerXhciClasses()) {
        (void)elden_usb_xhci_device_teardown(h, true);
        return ELDEN_USBH_ERR_NODEV;
    }

    /* 5. Publish provider nub usb-host0 (MMIO 0x0a600000 len 0x8000, SPI 165) & start AppleUSBXHCI. */
    EldenUsbXhciNub *nub = OSTypeAlloc(EldenUsbXhciNub);
    IODeviceMemory *xhciMem = IODeviceMemory::withRange(ELDEN_USBH_DWC3_PA, ELDEN_USBH_XHCI_BYTES);
    const OSObject *memObj = xhciMem;
    OSArray *memArray = memObj ? OSArray::withObjects(&memObj, 1) : nullptr;
    const uint32_t busZero = 0u;
    OSData *busNum = OSData::withBytes(&busZero, sizeof(busZero));

    bool started = false;
    if (nub && nub->init() && memArray && busNum) {
        nub->setDeviceMemory(memArray);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", busNum);
        nub->setProperty("u1-init-disable", kOSBooleanTrue);
        nub->setProperty("u2-init-disable", kOSBooleanTrue);

        if (nub->attach(IOService::getPlatform())) {
            nub->registerService();
            h->nub = nub;
            EldenUsbXhciNub::routeTo(h);

            EldenUsbXhciDevice *dev = OSTypeAlloc(EldenUsbXhciDevice);
            if (dev && dev->init() && dev->attach(nub)) {
                started = dev->start(nub);
                if (started) {
                    h->controller = dev;
                    dev->retain();
                } else {
                    dev->detach(nub);
                }
            }
            OSSafeReleaseNULL(dev);
        }
    }

    OSSafeReleaseNULL(busNum);
    OSSafeReleaseNULL(memArray);
    OSSafeReleaseNULL(xhciMem);

    if (!started) {
        printf("ELDEN-USBH-P2: EldenUsbXhciDevice::start failed\n");
        if (!h->nub && nub) nub->release();
        (void)elden_usb_xhci_device_teardown(h, true);
        return ELDEN_USBH_ERR_IO;
    }

    h->published = true;
    *out_handle = h;
    printf("ELDEN-USBH-P2: AppleUSBXHCI subclass published on usb-host0 (port=%s, spi=%u, smmu_cb=%u)\n",
           (h->activePort == EldenTypecConnShortEdge) ? "short-edge" : "long-edge",
           ELDEN_USBH_IRQ_CORE_INTID, h->smmuTakeover.bank);
    return ELDEN_USBH_OK;
}

extern "C" uint32_t elden_usb_xhci_device_poll_fault(EldenUsbXhciHandle *h, uint32_t *out_gfsr)
{
    if (!h || !h->smmuVa || !h->smmuTakeover.active) return 0u;
    const EldenXhciSmmuOps ops = makeSmmuOps(h);
    const uint32_t fsr = elden_xhci_smmu_fault_check(&ops, &h->smmuTakeover, out_gfsr);
    if (fsr) h->smmuTakeover.fault_fsr = fsr;
    return fsr;
}

extern "C" void elden_usb_xhci_device_get_stats(const EldenUsbXhciHandle *h, EldenUsbXhciStats *out_stats)
{
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!h) return;

    out_stats->published        = h->published;
    out_stats->smmu_active      = (h->smmuTakeover.active != 0);
    out_stats->console_released = h->consoleReleased;
    out_stats->smmu_group       = h->smmuTakeover.group;
    out_stats->smmu_bank        = h->smmuTakeover.bank;
    out_stats->smmu_in_place    = h->smmuTakeover.in_place;
    out_stats->smmu_fault_fsr   = h->smmuTakeover.fault_fsr;
    out_stats->irq_count        = __atomic_load_n(&h->irqCount, __ATOMIC_RELAXED);
    out_stats->power_state      = h->controller ? (uint32_t)h->controller->getPowerState() : 0u;
    out_stats->active_port      = h->activePort;

    OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
    OSIterator *iter    = match ? IOService::getMatchingServices(match) : nullptr;
    while (OSObject *obj = iter ? iter->getNextObject() : nullptr) {
        ++out_stats->enumerated_devices;
        IORegistryEntry *ent = OSDynamicCast(IORegistryEntry, obj);
        OSNumber *vid = ent ? OSDynamicCast(OSNumber, ent->getProperty("idVendor")) : nullptr;
        OSNumber *pid = ent ? OSDynamicCast(OSNumber, ent->getProperty("idProduct")) : nullptr;
        if (vid && pid) {
            out_stats->last_vid_pid = (vid->unsigned32BitValue() << 16) |
                                      (pid->unsigned32BitValue() & 0xffffu);
        }
    }
    OSSafeReleaseNULL(iter);
    OSSafeReleaseNULL(match);
}

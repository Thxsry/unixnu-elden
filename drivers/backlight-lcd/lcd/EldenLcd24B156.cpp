// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "EldenLcd24B156.h"
#include "EldenLcdPm.h"
#include "EldenBacklightResources.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>

// Coalesces with the SM8750 Bluetooth/PCIe vote arbiter when those writers are linked.
extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
__attribute__((weak)) volatile uint32_t sm8750_qup2_se2_owner;
// Strong export overriding A830Dcvs.cpp's weak pagani_screen_state:
// bit 0 = 1 while panel is sleeping (odd), bit 0 = 0 while awake (even),
// bumped monotonically on every Off/On transition for A830 ScreenSlumber.
volatile uint32_t pagani_screen_state = 0;
#if ELDEN_LCD_USER_POWER
IOReturn elden_stock_framebuffer_user_power(const void *client, uint32_t state);
#endif
bool elden_backlight_service_publish(uint16_t initialLevel);
void elden_backlight_service_sync_level(uint16_t level);
void elden_display_set_sleep(int sleeping);
void elden_touch_suspend(unsigned dsiMode);
void elden_touch_resume(unsigned dsiMode);
__attribute__((weak)) void elden_sensors_set_screen_off(int off) { (void)off; }
__attribute__((weak)) void elden_iris_set_screen_off(int off) { (void)off; }
}

namespace {
constexpr uint32_t GccOwner = 0x4c434432; // LCD2
constexpr uint32_t Se2Owner = 0x424b4c54; // BKLT (shared QUP2 SE2 / I2C10 lease mutex)
// SM8750 DSI 6G v2.9.0 (+0x04 shifted register offsets after DSI_6G_HW_VERSION at +0x00).
constexpr uint64_t kDsi0Phys = 0x0ae94000ULL;
constexpr uint64_t kDsi1Phys = 0x0ae96000ULL;
constexpr uint64_t kIntf1Phys = 0x0ae36000ULL;
constexpr uint64_t kDsiDmaScratchPa = 0xbb617000ULL;
constexpr uint32_t kDsiWindowBytes = 0x1000u;
constexpr uint32_t kDsiExpectedVersion = 0x20090000u;

constexpr uint32_t kDsiRegVersion = 0x00u;
constexpr uint32_t kDsiRegCtrl = 0x04u;
constexpr uint32_t kDsiRegStatus0 = 0x08u;
constexpr uint32_t kDsiRegCmdDmaCtrl = 0x3cu;
constexpr uint32_t kDsiRegDmaBase = 0x48u;
constexpr uint32_t kDsiRegDmaLen = 0x4cu;
constexpr uint32_t kDsiRegTrigDma = 0x90u;
constexpr uint32_t kDsiRegIntrCtrl = 0x110u;
constexpr uint32_t kIntf1RegLineCount = 0x0b0u;

constexpr uint32_t kDsiStatusCmdDmaBusy = 1u << 1;
constexpr uint32_t kDsiStatusVideoBusy = 1u << 3;
// FROM_FRAME_BUFFER (b28) | LOW_POWER (b26)
constexpr uint32_t kDsiCmdDmaCtrlLpFb = 0x14000000u;
// W1C status bits only: CMD_DMA_DONE (b0) | VIDEO_DONE (b16) | ERROR (b24).
// Mask bits (b1, b17, b25, ...) MUST ALWAYS remain 0 to prevent shared MDSS INTID 115 IRQ storms.
constexpr uint32_t kDsiIntrCmdDone = 1u << 0;
constexpr uint32_t kDsiIntrVideoDone = 1u << 16;
constexpr uint32_t kDsiIntrClearAll = 0x01010001u;

constexpr struct {
    uint64_t physical;
    unsigned bytes;
} windows[] = {
    [EldenBlGcc] = {ELDEN_BL_GCC_BASE, ELDEN_BL_GCC_BYTES},
    [EldenBlPins] = {ELDEN_BL_TLMM_BASE + ELDEN_BL_SDA * ELDEN_BL_GPIO_STRIDE, 2 * ELDEN_BL_GPIO_STRIDE},
    [EldenBlEnable] = {ELDEN_BL_TLMM_BASE + ELDEN_BL_HWEN * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE},
    [EldenBlSe] = {ELDEN_BL_SE_BASE, ELDEN_BL_SE_BYTES},
};
constexpr unsigned windowCount = sizeof(windows) / sizeof(windows[0]);
struct Region {
    IOMemoryMap *mapping;
    uintptr_t base;
};

static unsigned mode;
static unsigned dsiSleepMode;
static bool stopping;
static EldenLcdPm::Request pending;
// Once published this call lives for the boot. An observer can hold a snapshot
// of the pointer even while the display is being terminated.
static thread_call_t workerCall;
static IONotifier *termination;
static IOService *primaryDisplay;

// Worker-owned from activation onwards.
static Region regions[windowCount];
static EldenBacklight backlight;
static bool initialSampled, mapped, qualified, backlightPublished;
static bool panelSleeping;
static uint16_t savedLevel;
static uint16_t lastAppliedLevel = 0xffffu;
static volatile uint32_t pendingLevel;
static uint32_t levelWrites, deferredLevelWrites;

// Worker-owned Dual-DSI LP command DMA state.
static IOMemoryMap *dsi0Map, *dsi1Map, *intf1Map, *dsiDmaMap;
static volatile uint32_t *dsi0Regs, *dsi1Regs, *intf1Regs, *dsiDmaVirt;
static bool dsiReady;

static bool readChosenU32(const char *name, uint32_t *out)
{
    DTEntry chosen = nullptr;
    const void *prop = nullptr;
    unsigned int length = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess &&
        SecureDTGetProperty(chosen, name, &prop, &length) == kSuccess &&
        prop && length == sizeof(uint32_t)) {
        memcpy(out, prop, sizeof(*out));
        return true;
    }
    return false;
}

static bool isDmaScratchReserved()
{
    DTEntry chosen = nullptr;
    const void *bytes = nullptr;
    unsigned int length = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "darwinboot-memory-outside-kept", &bytes, &length) != kSuccess ||
        !bytes || !length || (length % 16u) != 0)
        return false;
    for (unsigned offset = 0; offset < length; offset += 16u) {
        uint64_t base = 0, size = 0;
        memcpy(&base, static_cast<const uint8_t *>(bytes) + offset, sizeof(base));
        memcpy(&size, static_cast<const uint8_t *>(bytes) + offset + 8u, sizeof(size));
        if (size && base <= UINT64_MAX - size &&
            base <= kDsiDmaScratchPa &&
            base + size >= kDsiDmaScratchPa + kDsiWindowBytes)
            return true;
    }
    return false;
}

static inline uint32_t dsiRead(volatile uint32_t *base, uint32_t offset)
{
    uint32_t value;
    __asm__ volatile("ldr %w0,[%1]" : "=r"(value) : "r"(reinterpret_cast<uintptr_t>(base) + offset) : "memory");
    return value;
}

static inline void dsiWrite(volatile uint32_t *base, uint32_t offset, uint32_t value)
{
    __asm__ volatile("str %w0,[%1]\n\tdsb sy" :: "r"(value), "r"(reinterpret_cast<uintptr_t>(base) + offset) : "memory");
}

static void unmapDsi()
{
    dsiReady = false;
    dsi0Regs = nullptr;
    dsi1Regs = nullptr;
    intf1Regs = nullptr;
    dsiDmaVirt = nullptr;
    OSSafeReleaseNULL(dsi0Map);
    OSSafeReleaseNULL(dsi1Map);
    OSSafeReleaseNULL(intf1Map);
    OSSafeReleaseNULL(dsiDmaMap);
}

static IOMemoryMap *mapPhysPage(uint64_t phys, uint32_t bytes, volatile uint32_t **outPtr)
{
    *outPtr = nullptr;
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, bytes);
    IOMemoryMap *mapping = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(memory);
    const uintptr_t va = mapping ? mapping->getVirtualAddress() : 0;
    if (!va || (va & 3u) || mapping->getPhysicalAddress() != phys || mapping->getLength() < bytes) {
        OSSafeReleaseNULL(mapping);
        return nullptr;
    }
    *outPtr = reinterpret_cast<volatile uint32_t *>(va);
    return mapping;
}

static void dsiInit(unsigned dsiMode)
{
    if (dsiReady || dsiMode == 0)
        return;
    if (!isDmaScratchReserved()) {
        IOLog("ELDEN-DSI-PM: init refused reason=scratch-unreserved pa=%#llx\n",
              static_cast<unsigned long long>(kDsiDmaScratchPa));
        return;
    }
    dsi0Map = mapPhysPage(kDsi0Phys, kDsiWindowBytes, &dsi0Regs);
    dsi1Map = mapPhysPage(kDsi1Phys, kDsiWindowBytes, &dsi1Regs);
    intf1Map = mapPhysPage(kIntf1Phys, kDsiWindowBytes, &intf1Regs);
    dsiDmaMap = mapPhysPage(kDsiDmaScratchPa, kDsiWindowBytes, &dsiDmaVirt);
    if (!dsi0Map || !dsi1Map || !dsiDmaMap) {
        IOLog("ELDEN-DSI-PM: init refused reason=map dsi0=%u dsi1=%u intf1=%u dma=%u\n",
              unsigned(dsi0Map != nullptr), unsigned(dsi1Map != nullptr),
              unsigned(intf1Map != nullptr), unsigned(dsiDmaMap != nullptr));
        unmapDsi();
        return;
    }
    const uint32_t ver0 = dsiRead(dsi0Regs, kDsiRegVersion);
    const uint32_t ver1 = dsiRead(dsi1Regs, kDsiRegVersion);
    const uint32_t ctrl0 = dsiRead(dsi0Regs, kDsiRegCtrl);
    const uint32_t ctrl1 = dsiRead(dsi1Regs, kDsiRegCtrl);
    const uint32_t dma0 = dsiRead(dsi0Regs, kDsiRegCmdDmaCtrl);
    const uint32_t dma1 = dsiRead(dsi1Regs, kDsiRegCmdDmaCtrl);
    const uint32_t st0 = dsiRead(dsi0Regs, kDsiRegStatus0);
    const uint32_t st1 = dsiRead(dsi1Regs, kDsiRegStatus0);
    const uint32_t intr0 = dsiRead(dsi0Regs, kDsiRegIntrCtrl);
    const uint32_t intr1 = dsiRead(dsi1Regs, kDsiRegIntrCtrl);
    if (ver0 != kDsiExpectedVersion || ver1 != kDsiExpectedVersion) {
        IOLog("ELDEN-DSI-PM: init refused reason=version ver=%#x/%#x\n", ver0, ver1);
        unmapDsi();
        return;
    }
    dsiReady = true;
    IOLog("ELDEN-DSI-PM: init ok=1 mode=%u ver=%#x/%#x ctrl=%#x/%#x dma_ctrl=%#x/%#x st=%#x/%#x intr=%#x/%#x dma_pa=%#x\n",
          dsiMode, ver0, ver1, ctrl0, ctrl1, dma0, dma1, st0, st1, intr0, intr1,
          static_cast<uint32_t>(kDsiDmaScratchPa));
}

struct StateRequestTrace {
    uint32_t skipRequested, requested, skipPowered, powered;
    bool gated;
    int status;
};
// Independent of the PM mailbox. Contention can drop a diagnostic sample.
static bool traceBusy, tracePending;
static StateRequestTrace trace;

static void unmap()
{
    for (auto &region : regions) {
        OSSafeReleaseNULL(region.mapping);
        region.base = 0;
    }
}

static bool mapWindows()
{
    for (unsigned i = 0; i < windowCount; ++i) {
        const auto &window = windows[i];
        IODeviceMemory *memory = IODeviceMemory::withRange(window.physical, window.bytes);
        IOMemoryMap *mapping = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(memory);
        regions[i].mapping = mapping;
        uintptr_t base = mapping ? mapping->getVirtualAddress() : 0;
        if (!base || (base & 3) || base > UINTPTR_MAX - window.bytes ||
            mapping->getPhysicalAddress() != window.physical || mapping->getLength() < window.bytes) {
            IOLog("ELDEN_LCD mode=%u map space=%u result=failed\n", __atomic_load_n(&mode, __ATOMIC_RELAXED), i);
            unmap();
            return false;
        }
        regions[i].base = base;
    }
    return true;
}

// Match the established board runtime's 32-bit accesses and write completion barrier.
static uintptr_t mmioAddress(EldenBlSpace space, uint32_t offset)
{
    if (static_cast<unsigned>(space) >= windowCount || (offset & 3) ||
        offset > windows[space].bytes - sizeof(uint32_t) || !regions[space].base)
        return 0;
    return regions[space].base + offset;
}

static uint32_t readMmio(void *, EldenBlSpace space, uint32_t offset)
{
    const uintptr_t address = mmioAddress(space, offset);
    if (!address)
        return UINT32_MAX;
    uint32_t value;
    __asm__ volatile("ldr %w0,[%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}

static void writeMmio(void *, EldenBlSpace space, uint32_t offset, uint32_t value)
{
    if (space != EldenBlGcc && space != EldenBlSe)
        return;
    const uintptr_t address = mmioAddress(space, offset);
    if (address)
        __asm__ volatile("str %w0,[%1]\n\tdsb sy" :: "r"(value), "r"(address) : "memory");
}

static uint64_t nowUs(void *)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

static void delayUs(void *, unsigned us)
{
    IODelay(us);
}

static int gccLock(void *, bool acquire)
{
    if (!acquire) {
        uint32_t owner = GccOwner;
        return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &owner, 0u, false,
                   __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : EldenBlBusy;
    }
    for (unsigned i = 0; i < 100; ++i) {
        uint32_t owner = 0;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &owner, GccOwner, false,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 0;
        IODelay(1);
    }
    return EldenBlBusy;
}

static int se2Lock(void *, bool acquire)
{
    if (!acquire) {
        uint32_t owner = Se2Owner;
        return __atomic_compare_exchange_n(&sm8750_qup2_se2_owner, &owner, 0u, false,
                   __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : EldenBlBusy;
    }
    for (unsigned i = 0; i < 50u; ++i) {
        uint32_t owner = 0;
        if (__atomic_compare_exchange_n(&sm8750_qup2_se2_owner, &owner, Se2Owner, false,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 0;
        IODelay(2);
    }
    for (unsigned i = 0; i < 250u && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE); ++i) {
        uint32_t owner = 0;
        if (__atomic_compare_exchange_n(&sm8750_qup2_se2_owner, &owner, Se2Owner, false,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 0;
        IOSleep(2);
    }
    return EldenBlBusy;
}

static void scheduleWorker()
{
    if (auto call = __atomic_load_n(&workerCall, __ATOMIC_ACQUIRE))
        thread_call_enter(call);
}

static void logStateRequest()
{
    if (__atomic_test_and_set(&traceBusy, __ATOMIC_ACQUIRE))
        return;
    const bool available = tracePending;
    const auto record = trace;
    tracePending = false;
    __atomic_clear(&traceBusy, __ATOMIC_RELEASE);
    if (available) {
        IOLog("ELDEN_LCD applyStateRequest slot=375 skipRequested=%u requested=%u "
              "skipPowered=%u powered=%u gated=%u result=%d\n",
              record.skipRequested, record.requested, record.skipPowered, record.powered,
              unsigned(record.gated), record.status);
    }
}

static IOReturn displayInterest(void *, void *, UInt32 message, IOService *, void *, vm_size_t)
{
    if (message == kIOMessageServiceIsTerminated) {
        __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
        __atomic_store_n(&primaryDisplay, nullptr, __ATOMIC_RELEASE);
        scheduleWorker();
    }
    return kIOReturnSuccess;
}

static void logBacklightRegisters(const char *phase, const EldenBacklightRegisters &regs, int result)
{
    IOLog("ELDEN_LCD sample=%s result=%d valid=%#x id=%#x mode=%#x hi=%#x lo=%#x config=%#x "
          "open=%#x short=%#x flags=%#x config7=%#x\n",
          phase, result, regs.valid, regs.id, regs.mode, regs.hi, regs.lo,
          regs.config, regs.open, regs.shorted, regs.flags, regs.config7);
}

static bool runBacklight(unsigned lcdMode, const char *source, EldenBacklightOperation op)
{
    const char *action = op == EldenBacklightRead ? "read" :
        (op == EldenBacklightDisable ? "off" : "on");
    EldenBacklightReading reading = {};
    auto wait = [](void *, unsigned delayMs) {
        IOSleep(delayMs);
        return !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE);
    };
    int result;
    if (lcdMode == 1 && op == EldenBacklightRead) {
        result = elden_24b156_backlight_diagnose(&backlight, wait, nullptr);
        const auto &initial = backlight.diagnostics.initial;
        reading.level = ((initial.hi & 15u) << 8) | initial.lo;
        reading.enabled = (initial.config & 0x80u) != 0;
    } else {
        result = elden_24b156_backlight_run_settled(&backlight, op, &reading, wait, nullptr);
    }
    const auto &diag = backlight.diagnostics;
    if (diag.initial_attempted)
        logBacklightRegisters("initial", diag.initial, diag.initial_result);
    if (diag.settled_attempted)
        logBacklightRegisters("settled", diag.settled, diag.settled_result);
    if (!result) {
        IOLog("ELDEN_LCD mode=%u source=%s op=%s result=0 level=%u enabled=%u\n",
              lcdMode, source, action, unsigned(reading.level), unsigned(reading.enabled));
        return true;
    }
    const auto &p = backlight.platform;
    IOLog("ELDEN_LCD mode=%u source=%s op=%s result=%d stage=%u error=%d release=%d quarantined=%u "
          "entry=%08x/%08x/%08x/%08x/%08x/%08x iface=%08x rev=%08x clock=%08x scl=%08x\n",
          lcdMode, source, action, result, p.stage, p.error, backlight.release_error, unsigned(p.quarantined),
          p.entry_status, p.entry_gsi, p.entry_dma, p.entry_tx, p.entry_rx, p.entry_secondary,
          p.entry_interface, p.entry_revision, p.entry_clock, p.entry_scl);
    IOLog("ELDEN_LCD bus busy=%#x point=%u primary_irq=%#x exit_irq=%#x transfers=%u\n",
          p.busy_reasons, unsigned(p.busy_point), p.entry_primary, p.exit_primary, p.transfers);
    return false;
}

static bool dsiSendDcs(uint8_t cmd)
{
    if (!dsiReady || !dsi0Regs || !dsi1Regs || !dsiDmaVirt)
        return false;

    const uint32_t pkt = EldenLcdPm::dcsShortWriteWord(cmd);
    *dsiDmaVirt = pkt;
    __asm__ volatile("dc cvac, %0\n\tdsb sy" :: "r"(const_cast<uint32_t *>(dsiDmaVirt)) : "memory");

    // Clear stale W1C status bits on DSI0 & DSI1; mask bits (b1, b17, b25, ...) stay 0.
    dsiWrite(dsi0Regs, kDsiRegIntrCtrl, kDsiIntrClearAll);
    dsiWrite(dsi1Regs, kDsiRegIntrCtrl, kDsiIntrClearAll);

    // Wait for VBlank/BLLP window when video mode engine is active.
    unsigned vblankHit = 0;
    uint32_t lineAtTrig = 0xffffu;
    if (dsiRead(dsi0Regs, kDsiRegStatus0) & kDsiStatusVideoBusy) {
        const uint64_t waitStart = nowUs(nullptr);
        while (true) {
            if (intf1Regs) {
                const uint32_t line = dsiRead(intf1Regs, kIntf1RegLineCount) & 0xffffu;
                lineAtTrig = line;
                if (line >= 3375u && line <= 3390u) {
                    vblankHit = 1u;
                    break;
                }
            }
            const uint64_t elapsed = nowUs(nullptr) - waitStart;
            if (elapsed >= 20000ull)
                break;
            if (!intf1Regs || elapsed >= 10000ull) {
                if (dsiRead(dsi0Regs, kDsiRegIntrCtrl) & kDsiIntrVideoDone) {
                    dsiWrite(dsi0Regs, kDsiRegIntrCtrl, kDsiIntrVideoDone);
                    IODelay(2000);
                    vblankHit = 2u;
                    if (intf1Regs)
                        lineAtTrig = dsiRead(intf1Regs, kIntf1RegLineCount) & 0xffffu;
                    break;
                }
                IODelay(50);
            } else if (lineAtTrig < 2400u) {
                IOSleep(1);
            } else {
                IODelay(10);
            }
        }
    } else if (intf1Regs) {
        lineAtTrig = dsiRead(intf1Regs, kIntf1RegLineCount) & 0xffffu;
    }

    // Re-clear W1C status bits with masks = 0 right before programming & triggering DMA.
    dsiWrite(dsi0Regs, kDsiRegIntrCtrl, kDsiIntrClearAll);
    dsiWrite(dsi1Regs, kDsiRegIntrCtrl, kDsiIntrClearAll);

    dsiWrite(dsi0Regs, kDsiRegCmdDmaCtrl, kDsiCmdDmaCtrlLpFb);
    dsiWrite(dsi1Regs, kDsiRegCmdDmaCtrl, kDsiCmdDmaCtrlLpFb);
    dsiWrite(dsi0Regs, kDsiRegDmaBase, static_cast<uint32_t>(kDsiDmaScratchPa));
    dsiWrite(dsi0Regs, kDsiRegDmaLen, 4u);
    dsiWrite(dsi1Regs, kDsiRegDmaBase, static_cast<uint32_t>(kDsiDmaScratchPa));
    dsiWrite(dsi1Regs, kDsiRegDmaLen, 4u);
    __asm__ volatile("dsb sy" ::: "memory");

    // Trigger DSI0 then immediately DSI1 back-to-back.
    __asm__ volatile("str %w0,[%1]\n\tstr %w0,[%2]\n\tdsb sy"
                     :: "r"(1u),
                        "r"(reinterpret_cast<uintptr_t>(dsi0Regs) + kDsiRegTrigDma),
                        "r"(reinterpret_cast<uintptr_t>(dsi1Regs) + kDsiRegTrigDma)
                     : "memory");

    const uint64_t pollStart = nowUs(nullptr);
    bool ok = false;
    uint32_t intr0 = 0, intr1 = 0, st0 = 0, st1 = 0;
    while (true) {
        intr0 = dsiRead(dsi0Regs, kDsiRegIntrCtrl);
        intr1 = dsiRead(dsi1Regs, kDsiRegIntrCtrl);
        st0 = dsiRead(dsi0Regs, kDsiRegStatus0);
        st1 = dsiRead(dsi1Regs, kDsiRegStatus0);
        if ((intr0 & kDsiIntrCmdDone) && (intr1 & kDsiIntrCmdDone) &&
            !(st0 & kDsiStatusCmdDmaBusy) && !(st1 & kDsiStatusCmdDmaBusy)) {
            ok = true;
            break;
        }
        if (nowUs(nullptr) - pollStart >= 200000ull)
            break;
        IODelay(50);
    }

    // Clear W1C CMD_DMA_DONE (and any VIDEO_DONE/ERROR) with mask bits = 0.
    dsiWrite(dsi0Regs, kDsiRegIntrCtrl, kDsiIntrClearAll);
    dsiWrite(dsi1Regs, kDsiRegIntrCtrl, kDsiIntrClearAll);

    const uint32_t elapsedUs = static_cast<uint32_t>(nowUs(nullptr) - pollStart);
    IOLog("ELDEN-DSI-PM: cmd=%#x ok=%u us=%u vblank=%u line=%u intr=%#x/%#x st=%#x/%#x\n",
          unsigned(cmd), unsigned(ok), elapsedUs, vblankHit, lineAtTrig, intr0, intr1, st0, st1);
    return ok;
}

static void handlePmRequest(unsigned lcdMode, unsigned dsiMode, EldenLcdPm::Request request)
{
    IOLog("ELDEN_LCD pm stage=4 status=0x0 ordinal=%u sleeping=%u\n",
          request == EldenLcdPm::Off ? 0u : 1u, unsigned(panelSleeping));
    if (lcdMode < 2) {
        if (mapped && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
            qualified = runBacklight(lcdMode, "pm", EldenBacklightRead);
        return;
    }

    if (request == EldenLcdPm::Off) {
        if (panelSleeping)
            return;
        panelSleeping = true;
        lastAppliedLevel = 0xffffu;
        // 0. Quiesce NT36536 TDDI touch BEFORE DSI 0x28/0x10 (Sleep In drops TDDI touch SRAM).
        elden_touch_suspend(dsiMode);
        // 1. Disable AW99706 LED output (0x0d = 0x78), keeping GPIO88 HWEN=1.
        if (mapped && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
            if (!qualified && !backlight.platform.quarantined) {
                qualified = runBacklight(lcdMode, "pm-qual", EldenBacklightRead);
                if (qualified)
                    savedLevel = EldenLcdPm::updateSavedLevel(savedLevel, backlight.inherited.level);
            }
            if (qualified && !runBacklight(lcdMode, "pm", EldenBacklightDisable) && backlight.platform.quarantined)
                qualified = false;
        }
        // 2. Step 1B/1C: Dual-DSI soft sleep + DPU MDP_INTR_EN pause (INTF1/2 stay running).
        if (dsiMode >= 1 && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
            if (dsiReady) {
                const bool ok28 = dsiSendDcs(0x28u);
                IOSleep(20);
                if (dsiMode >= 2 && ok28 && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
                    (void)dsiSendDcs(0x10u);
                    IOSleep(120);
                }
            }
            if (!__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
                elden_display_set_sleep(1);
        }
        // 3. Publish pagani_screen_state odd for A830 ScreenSlumber and gate periodic IMU/mag streams.
        const uint32_t prev = __atomic_load_n(&pagani_screen_state, __ATOMIC_RELAXED);
        const uint32_t next = EldenLcdPm::nextScreenState(prev, true);
        __atomic_store_n(&pagani_screen_state, next, __ATOMIC_RELEASE);
        elden_sensors_set_screen_off(1);
        elden_iris_set_screen_off(1);
        IOLog("ELDEN_LCD sleep=1 dsi=%u saved=%u screen_state=%u\n", dsiMode, unsigned(savedLevel), next);
        return;
    }

    // request == EldenLcdPm::On
    if (!panelSleeping) {
        if (mapped && !qualified && !backlight.platform.quarantined && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
            qualified = runBacklight(lcdMode, "pm", EldenBacklightRead);
            if (qualified)
                savedLevel = EldenLcdPm::updateSavedLevel(savedLevel, backlight.inherited.level);
            if (qualified && lcdMode >= 3 && !backlightPublished)
                backlightPublished = elden_backlight_service_publish(backlight.inherited.level);
        }
        return;
    }

    // 1. Bump pagani_screen_state to even first so A830 and IMU/mag streams wake in parallel with DSI wake.
    const uint32_t prev = __atomic_load_n(&pagani_screen_state, __ATOMIC_RELAXED);
    const uint32_t next = EldenLcdPm::nextScreenState(prev, false);
    __atomic_store_n(&pagani_screen_state, next, __ATOMIC_RELEASE);
    elden_sensors_set_screen_off(0);
    elden_iris_set_screen_off(0);

    // 2. Step 1C/1B: DPU MDP_INTR_EN resume + Dual-DSI wake.
    if (dsiMode >= 1 && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
        elden_display_set_sleep(0);
        if (dsiReady) {
            if (dsiMode >= 2) {
                (void)dsiSendDcs(0x11u);
                IOSleep(120);
            }
            if (!__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
                (void)dsiSendDcs(0x29u);
                IOSleep(40);
            }
        }
    }

    // Fold any non-zero brightness update queued while sleeping/waking into savedLevel.
    const uint32_t queuedLevel = __atomic_exchange_n(&pendingLevel, 0u, __ATOMIC_ACQ_REL);
    if (queuedLevel & (1u << 31)) {
        const uint16_t target = static_cast<uint16_t>(queuedLevel & 0xfffu);
        savedLevel = EldenLcdPm::updateSavedLevel(savedLevel, target);
    }

    // 3. Restore savedLevel + AW99706 LED enable (0x0d = 0xf8).
    if (mapped && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
        if (!qualified && !backlight.platform.quarantined) {
            qualified = runBacklight(lcdMode, "pm-qual", EldenBacklightRead);
            if (qualified)
                savedLevel = EldenLcdPm::updateSavedLevel(savedLevel, backlight.inherited.level);
        }
        if (qualified) {
            if (lcdMode >= 3 && savedLevel > 0) {
                auto wait = [](void *, unsigned delayMs) {
                    IOSleep(delayMs);
                    return !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE);
                };
                EldenBacklightReading reading = {};
                const int rc = elden_24b156_backlight_set_level(&backlight, savedLevel, &reading, wait, nullptr);
                const auto &diag = backlight.diagnostics;
                if (rc != 0 || diag.settled_attempted) {
                    if (diag.initial_attempted)
                        logBacklightRegisters("pm-wake-initial", diag.initial, diag.initial_result);
                    if (diag.settled_attempted)
                        logBacklightRegisters("pm-wake-settled", diag.settled, diag.settled_result);
                }
                if (rc != 0) {
                    const EldenBacklightRegisters &last =
                        diag.settled.valid ? diag.settled : diag.initial;
                    if ((last.valid & (EldenBlValidHigh | EldenBlValidLow | EldenBlValidConfig)) ==
                        (EldenBlValidHigh | EldenBlValidLow | EldenBlValidConfig)) {
                        reading.level = static_cast<uint16_t>((unsigned(last.hi & 0x0fu) << 8) | last.lo);
                        reading.enabled = (last.config & 0x80u) != 0;
                    }
                }
                IOLog("ELDEN_LCD mode=%u source=pm-wake op=on result=%d target=%u level=%u enabled=%u settled=%u\n",
                      lcdMode, rc, unsigned(savedLevel), unsigned(reading.level), unsigned(reading.enabled),
                      unsigned(diag.settled_attempted));
                if (rc == 0)
                    lastAppliedLevel = reading.level ? reading.level : savedLevel;
                if (rc == 0 && backlightPublished &&
                    !(__atomic_load_n(&pendingLevel, __ATOMIC_ACQUIRE) & (1u << 31)))
                    elden_backlight_service_sync_level(reading.level ? reading.level : savedLevel);
                if (rc != 0 && backlight.platform.quarantined)
                    qualified = false;
            } else if (!runBacklight(lcdMode, "pm", EldenBacklightEnable) && backlight.platform.quarantined) {
                qualified = false;
            }
        }
        if (qualified && lcdMode >= 3 && !backlightPublished)
            backlightPublished = elden_backlight_service_publish(savedLevel ? savedLevel : backlight.inherited.level);
    }

    // 4. Resume NT36536 TDDI touch (re-uploads embedded CSOT firmware after DSI 0x11/0x29).
    elden_touch_resume(dsiMode);

    panelSleeping = false;
    IOLog("ELDEN_LCD sleep=0 dsi=%u saved=%u screen_state=%u\n", dsiMode, unsigned(savedLevel), next);
}

static void runWorker(thread_call_param_t, thread_call_param_t)
{
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
        EldenLcdPm::drain(pending);
        if (termination) {
            termination->remove();
            termination = nullptr;
        }
        unmapDsi();
        if (!backlight.platform.quarantined)
            unmap();
        return;
    }

    logStateRequest();
    const unsigned lcdMode = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    const unsigned dsiMode = __atomic_load_n(&dsiSleepMode, __ATOMIC_RELAXED);
    if (!initialSampled) {
        initialSampled = true;
        // Let the firmware handoff and the inherited backlight settle before reading,
        // while still publishing AppleARMBacklight well before backboardd starts.
        IOSleep(2000);
        mapped = mapWindows();
        if (lcdMode >= 2 && dsiMode >= 1 && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
            dsiInit(dsiMode);
        if (mapped && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
            backlight.platform.io = {nullptr, readMmio, writeMmio, nowUs, delayUs, gccLock, se2Lock};
            qualified = runBacklight(lcdMode, "initial", EldenBacklightRead);
            if (qualified)
                savedLevel = EldenLcdPm::updateSavedLevel(savedLevel, backlight.inherited.level);
            if (qualified && lcdMode >= 3 && !backlightPublished)
                backlightPublished = elden_backlight_service_publish(backlight.inherited.level);
        }
        // One backend command per invocation. The ONCE call serializes the next pass.
        if (__atomic_load_n(&pending, __ATOMIC_ACQUIRE) != EldenLcdPm::None ||
            (__atomic_load_n(&pendingLevel, __ATOMIC_ACQUIRE) & (1u << 31)))
            scheduleWorker();
        return;
    }

    // Always process pending PM (Off/On) before pendingLevel to prevent CoreBrightness vs PM races.
    const auto request = EldenLcdPm::drain(pending);
    if (request != EldenLcdPm::None) {
        handlePmRequest(lcdMode, dsiMode, request);
        if (__atomic_load_n(&pending, __ATOMIC_ACQUIRE) != EldenLcdPm::None ||
            (__atomic_load_n(&pendingLevel, __ATOMIC_ACQUIRE) & (1u << 31)))
            scheduleWorker();
        return;
    }

    const uint32_t reqLevel = __atomic_exchange_n(&pendingLevel, 0u, __ATOMIC_ACQ_REL);
    if (reqLevel & (1u << 31)) {
        const uint16_t target = static_cast<uint16_t>(reqLevel & 0xfffu);
        savedLevel = EldenLcdPm::updateSavedLevel(savedLevel, target);
        if (panelSleeping) {
            const uint32_t d = ++deferredLevelWrites;
            if (d <= 8u || (d % 20u) == 0u) {
                IOLog("ELDEN_LCD set_level deferred #%u target=%u saved=%u\n",
                      d, unsigned(target), unsigned(savedLevel));
            }
        } else if (mapped && qualified && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
            if (target == lastAppliedLevel) {
                if ((__atomic_load_n(&pendingLevel, __ATOMIC_ACQUIRE) & (1u << 31)) ||
                    __atomic_load_n(&pending, __ATOMIC_ACQUIRE) != EldenLcdPm::None)
                    scheduleWorker();
                return;
            }
            auto wait = [](void *, unsigned delayMs) {
                IOSleep(delayMs);
                return !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE);
            };
            EldenBacklightReading reading = {};
            const int rc = elden_24b156_backlight_set_level(&backlight, target, &reading, wait, nullptr);
            if (rc == 0)
                lastAppliedLevel = target;
            const auto &diag = backlight.diagnostics;
            const uint32_t n = ++levelWrites;
            if (rc != 0 || diag.settled_attempted) {
                if (diag.initial_attempted)
                    logBacklightRegisters("set-initial", diag.initial, diag.initial_result);
                if (diag.settled_attempted)
                    logBacklightRegisters("set-settled", diag.settled, diag.settled_result);
            }
            if (rc != 0 || diag.settled_attempted || n <= 2u || (n % 200u) == 0u) {
                if (rc != 0) {
                    const EldenBacklightRegisters &last =
                        diag.settled.valid ? diag.settled : diag.initial;
                    if ((last.valid & (EldenBlValidHigh | EldenBlValidLow | EldenBlValidConfig)) ==
                        (EldenBlValidHigh | EldenBlValidLow | EldenBlValidConfig)) {
                        reading.level = static_cast<uint16_t>((unsigned(last.hi & 0x0fu) << 8) | last.lo);
                        reading.enabled = (last.config & 0x80u) != 0;
                    }
                }
                IOLog("ELDEN_LCD set_level #%u target=%u result=%d level=%u enabled=%u settled=%u\n",
                      n, unsigned(target), rc, unsigned(reading.level), unsigned(reading.enabled),
                      unsigned(diag.settled_attempted));
            }
            if (rc != 0 && backlight.platform.quarantined)
                qualified = false;
        }
        if ((__atomic_load_n(&pendingLevel, __ATOMIC_ACQUIRE) & (1u << 31)) ||
            __atomic_load_n(&pending, __ATOMIC_ACQUIRE) != EldenLcdPm::None)
            scheduleWorker();
        return;
    }
}
}

extern "C" void elden_lcd_24b156_request_level(uint32_t level)
{
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) < 3 || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
        return;
    if (level > 4095u)
        level = 4095u;
    __atomic_store_n(&pendingLevel, (1u << 31) | level, __ATOMIC_RELEASE);
    scheduleWorker();
}

void elden_lcd_24b156_prepare()
{
    unsigned selectedMode = 0;
    unsigned value = 0;
    uint32_t chosenVal = 0;
    if (PE_parse_boot_argn("elden-lcd", &value, sizeof(value))) {
        if (value <= 3u)
            selectedMode = value;
    } else if (readChosenU32("elden-lcd", &chosenVal)) {
        if (chosenVal <= 3u)
            selectedMode = chosenVal;
    } else if ((PE_parse_boot_argn("elden-direct-flip", &value, sizeof(value)) && value >= 1u) ||
               (readChosenU32("elden-direct-flip", &chosenVal) && chosenVal >= 1u)) {
        selectedMode = 3u;
    } else if (PE_parse_boot_argn("dpu-scanout", &value, sizeof(value)) && value >= 2u) {
        selectedMode = 3u;
    }
    __atomic_store_n(&mode, selectedMode, __ATOMIC_RELEASE);

    unsigned selectedDsi = EldenLcdPm::defaultDsiSleepMode(selectedMode);
    if (PE_parse_boot_argn("elden-dsi-sleep", &value, sizeof(value))) {
        if (value <= 2u)
            selectedDsi = value;
    } else if (readChosenU32("elden-dsi-sleep", &chosenVal)) {
        if (chosenVal <= 2u)
            selectedDsi = chosenVal;
    }
    __atomic_store_n(&dsiSleepMode, selectedDsi, __ATOMIC_RELEASE);
    IOLog("ELDEN_LCD prepare mode=%u dsi_sleep=%u\n", selectedMode, selectedDsi);
}

void elden_lcd_24b156_activate(IOService *display)
{
    const unsigned lcdMode = __atomic_load_n(&mode, __ATOMIC_ACQUIRE);
    if (!lcdMode)
        return;
    auto call = thread_call_allocate_with_options(runWorker, nullptr, THREAD_CALL_PRIORITY_KERNEL,
                                                 THREAD_CALL_OPTIONS_ONCE);
    if (call)
        termination = display->registerInterest(gIOGeneralInterest, displayInterest, nullptr);
    if (!termination) {
        IOLog("ELDEN_LCD mode=%u start=failed reason=%s\n", lcdMode, call ? "interest" : "worker");
        if (call)
            thread_call_free(call);
        elden_lcd_24b156_cancel_start();
        return;
    }
    __atomic_store_n(&workerCall, call, __ATOMIC_RELEASE);
    __atomic_store_n(&primaryDisplay, display, __ATOMIC_RELEASE);
    scheduleWorker();
}

void elden_lcd_24b156_cancel_start()
{
    __atomic_store_n(&mode, 0u, __ATOMIC_RELEASE);
}

void elden_lcd_24b156_pm_observed(unsigned stage, int status, unsigned long ordinal)
{
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) &&
        EldenLcdPm::observe(pending, stage, status, ordinal))
        scheduleWorker();
}

extern "C" bool elden_lcd_24b156_trace_enabled()
{
    return __atomic_load_n(&mode, __ATOMIC_ACQUIRE) != 0 &&
        !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE);
}

extern "C" void elden_lcd_24b156_display_power(uint32_t state, int status)
{
    if (!elden_lcd_24b156_trace_enabled())
        return;
    IOLog("ELDEN_LCD request slot=241 state=%u status=%#x\n", state, (unsigned)status);
    if (!status && state <= 1)
        elden_lcd_24b156_pm_observed(4, status, state);
}

// The stock selector's tail call supplies the user client and its power word.
// The original method reads its attached display from this verified ABI field.
#if ELDEN_LCD_USER_POWER
extern "C" IOReturn elden_lcd_24b156_user_power(const void *client, uint32_t state)
{
    const IOService *display = nullptr;
    auto primary = __atomic_load_n(&primaryDisplay, __ATOMIC_ACQUIRE);
    if (primary && client && state <= 1)
        memcpy(&display, static_cast<const uint8_t *>(client) + 216, sizeof(display));
    const IOReturn result = elden_stock_framebuffer_user_power(client, state);
    if (primary && display == primary && elden_lcd_24b156_trace_enabled()) {
        IOLog("ELDEN_LCD user power state=%u status=%#x\n", state, unsigned(result));
        // The generic GOP panel has no stock hardware power provider.
        if (result == kIOReturnSuccess || result == kIOReturnUnsupported)
            elden_lcd_24b156_pm_observed(4, kIOReturnSuccess, state);
    }
    return result;
}
#endif

extern "C" void elden_lcd_24b156_trace_state_request(uint32_t skipRequested, uint32_t requested,
                                                   uint32_t skipPowered, uint32_t powered,
                                                   bool gated, int status)
{
    if (!elden_lcd_24b156_trace_enabled() || (skipRequested && skipPowered) ||
        __atomic_test_and_set(&traceBusy, __ATOMIC_ACQUIRE))
        return;
    trace = {skipRequested, requested, skipPowered, powered, gated, status};
    tracePending = true;
    __atomic_clear(&traceBusy, __ATOMIC_RELEASE);
    scheduleWorker();
}

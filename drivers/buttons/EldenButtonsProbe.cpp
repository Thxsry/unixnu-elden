/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Physical Buttons probe + 8 ms NCC0 SPMI observer poll thread for 24B156.
 * Zero static C++ initializers (verified at build time); heap/lazy resources only. */

#include "EldenButtonsProbe.h"
#include "EldenButtonsCore.h"
#include "EldenButtonsService.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSDictionary.h>
#include <mach/mach_time.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>

extern "C" {
int elden_spmi_transaction_acquire(unsigned owner, void *context, void (*delay)(void *, unsigned));
int elden_spmi_transaction_release(unsigned owner, bool uncertain);
uint32_t elden_spmi_transaction_state(void);
void elden_bind_ncc0(unsigned core);
void adreno830_dcvs_touch(void);
uint32_t adreno830_screen_off(void) __attribute__((weak, noinline));
void elden_request_fastboot_reboot(const char *reason) __attribute__((weak, noinline));
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*fn)(void *), void *cookie,
                           uint32_t *flags, uint64_t *router) __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t intid, bool mask) __attribute__((weak_import));

volatile uint32_t pagani_input_key_events = 0;
volatile uint32_t pagani_input_power_held = 0;
}

extern "C" __attribute__((weak, noinline)) uint32_t adreno830_screen_off(void)
{
    return 0u;
}

extern "C" __attribute__((weak, noinline)) void elden_request_fastboot_reboot(const char *reason)
{
    printf("ELDEN-BTNS: fastboot hook unavailable (%s)\n", reason ? reason : "?");
}

namespace {

struct SpmiWindows {
    IOMemoryMap *maps[3];
    uintptr_t bases[3];
    uint32_t sizes[3];
};

static SpmiWindows gWin;
static EldenBtnSpmi gSpmi;
static EldenBtnFilter gFilter;
static IOService *gResource;
static IOService *gHidService;
static volatile uint32_t gStarted;
static volatile bool gStopping;
static unsigned gMode;

/* Round 24F: Physical Power Button S2Idle hardware wake via SPMI PMIC Arbiter v7 EE0 (GIC SPI 746 = INTID 778). */
static IOMemoryMap *gPonChnlMap;
static uintptr_t gPonChnlBase;
static bool gPonWakeAttached;
static volatile uint32_t gPonWakeIrqCount;
static volatile uint32_t gPonWakeLastSt;
static uint32_t gPonWakeArmedCount;
static bool gPonWakeLoggedInit;

static inline uint32_t ponChnlRd(uint32_t off)
{
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(gPonChnlBase + off) : "memory");
    return v;
}

static inline void ponChnlWr(uint32_t off, uint32_t v)
{
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(gPonChnlBase + off) : "memory");
}

static void spmiDelayUs(void *, unsigned us);

static int ponChanWrite8(uint8_t reg, uint8_t val)
{
    if (!gPonChnlBase || !gSpmi.pon_valid || gSpmi.pon_owner != 0u || gSpmi.poisoned) return -19;
    int grc = elden_spmi_transaction_acquire(ELDEN_SPMI_BUTTONS_OWNER, nullptr, spmiDelayUs);
    if (grc) return grc;
    ponChnlWr(0x10u, val);
    ponChnlWr(0x00u, (0u << 27) | ((uint32_t)reg << 4));
    int rc = -110;
    bool uncertain = true;
    for (unsigned n = 0; n < 4000u; ++n) {
        uint32_t st = ponChnlRd(0x08u);
        if (st & 1u) {
            uncertain = false;
            rc = (st & 0xeu) ? -5 : 0;
            break;
        }
        IODelay(1);
    }
    if (uncertain) gSpmi.poisoned = true;
    (void)elden_spmi_transaction_release(ELDEN_SPMI_BUTTONS_OWNER, uncertain);
    return rc;
}

static void spmiPonWakeIsr(void *)
{
    if (!gPonChnlBase) return;
    const uint32_t st = ponChnlRd(0x104u);
    /* One-shot disable PIC ACC_ENABLE for PON APID so level-high INTID 778 can never storm. */
    ponChnlWr(0x100u, 0u);
    ponChnlWr(0x108u, st ? st : 0xffu);
    __atomic_store_n(&gPonWakeLastSt, st, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gPonWakeIrqCount, 1u, __ATOMIC_RELAXED);
}

static unsigned readConfigU32(const char *chosenKey, const char *argA, const char *argB, unsigned fallback)
{
    unsigned v = fallback;
    DTEntry chosen = nullptr;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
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

static uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

static void unmapSpmi()
{
    for (unsigned i = 0; i < 3u; ++i) {
        OSSafeReleaseNULL(gWin.maps[i]);
        gWin.bases[i] = 0;
        gWin.sizes[i] = 0;
    }
}

static bool mapSpmi()
{
    static const struct { uint64_t pa; uint32_t bytes; } desc[3] = {
        { ELDEN_BTN_SPMI_CORE_PA,  ELDEN_BTN_SPMI_CORE_BYTES  },
        { ELDEN_BTN_SPMI_CNFG_PA,  ELDEN_BTN_SPMI_CNFG_BYTES  },
        { ELDEN_BTN_SPMI_OBSRV_PA, ELDEN_BTN_SPMI_OBSRV_BYTES },
    };
    for (unsigned i = 0; i < 3u; ++i) {
        IODeviceMemory *mem = IODeviceMemory::withRange(desc[i].pa, desc[i].bytes);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        uintptr_t va = map ? map->getVirtualAddress() : 0;
        if (!va || (va & 3u) || map->getPhysicalAddress() != desc[i].pa || map->getLength() < desc[i].bytes) {
            OSSafeReleaseNULL(map);
            unmapSpmi();
            return false;
        }
        gWin.maps[i] = map;
        gWin.bases[i] = va;
        gWin.sizes[i] = desc[i].bytes;
    }
    return true;
}

static uint32_t spmiRead32(void *, enum EldenBtnSpmiSpace sp, uint32_t off)
{
    unsigned idx = (unsigned)sp;
    if (idx >= 3u || (off & 3u) || off + 4u > gWin.sizes[idx] || !gWin.bases[idx]) return UINT32_MAX;
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(gWin.bases[idx] + off) : "memory");
    return v;
}

static void spmiWrite32(void *, enum EldenBtnSpmiSpace sp, uint32_t off, uint32_t v)
{
    /* Strictly restrict writes to the EE0 observer command register window only. */
    if (sp != EldenBtnSpaceObsrv) return;
    unsigned idx = (unsigned)sp;
    if ((off & 3u) || off + 4u > gWin.sizes[idx] || !gWin.bases[idx]) return;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(gWin.bases[idx] + off) : "memory");
}

static void spmiDelayUs(void *, unsigned us) { IODelay(us); }

static int spmiGateAcquire(void *)
{
    return elden_spmi_transaction_acquire(ELDEN_SPMI_BUTTONS_OWNER, nullptr, spmiDelayUs);
}

static int spmiGateRelease(void *, bool uncertain)
{
    return elden_spmi_transaction_release(ELDEN_SPMI_BUTTONS_OWNER, uncertain);
}

static IOService *waitForHidResource(unsigned timeoutMs)
{
    for (unsigned elapsed = 0; elapsed < timeoutMs && !gStopping; elapsed += 100u) {
        OSDictionary *match = IOService::serviceMatching("IOHIDResource");
        IOService *svc = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (svc) return svc;
        IOSleep(100);
    }
    return nullptr;
}

static void buttonsThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "elden-btns");
    elden_bind_ncc0(1);

    /* Wait briefly for SPMI arbiter consumers (battery/RTC) to settle before initial survey. */
    IOSleep(1500);
    if (!mapSpmi()) {
        printf("ELDEN-BTNS: spmi map failed\n");
        thread_terminate(current_thread());
    }

    const EldenBtnSpmiIo io = {
        nullptr, spmiRead32, spmiWrite32, spmiDelayUs, spmiGateAcquire, spmiGateRelease
    };
    int rc = elden_btn_spmi_init(&gSpmi, &io);
    printf("ELDEN-BTNS: mode=%u init=%d pon=(ok=%u apid=%u ee=%u sub=%#x) volup=(ok=%u apid=%u ee=%u t=%#x/%#x m=%#x en=%#x) gate=%u\n",
           gMode, rc,
           (unsigned)gSpmi.pon_valid, (unsigned)gSpmi.pon_apid, (unsigned)gSpmi.pon_owner, (unsigned)gSpmi.pon_subtype,
           (unsigned)gSpmi.volup_valid, (unsigned)gSpmi.volup_apid, (unsigned)gSpmi.volup_owner,
           (unsigned)gSpmi.gpio_type, (unsigned)gSpmi.gpio_subtype, (unsigned)gSpmi.gpio_mode, (unsigned)gSpmi.gpio_en,
           elden_spmi_transaction_state());
    if (rc != 0) {
        unmapSpmi();
        thread_terminate(current_thread());
    }

    if (gSpmi.pon_valid && gSpmi.pon_owner == 0u && armcpu_spi_attach) {
        const uint64_t chPa = 0x0c500000ULL + (uint64_t)gSpmi.pon_apid * 0x1000ULL;
        IODeviceMemory *mem = IODeviceMemory::withRange(chPa, 0x1000u);
        IOMemoryMap *mp = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (mp && mp->getVirtualAddress()) {
            gPonChnlMap = mp;
            gPonChnlBase = mp->getVirtualAddress();
            ponChnlWr(0x100u, 0u);
            ponChnlWr(0x108u, 0xffu);
            IOReturn irc = armcpu_spi_attach(778u, false, spmiPonWakeIsr, nullptr, nullptr, nullptr);
            gPonWakeAttached = (irc == kIOReturnSuccess);
            if (gPonWakeAttached && armcpu_spi_mask) (void)armcpu_spi_mask(778u, true);
            printf("ELDEN-BTNS: wake778 attach=%u pon_apid=%u ch=0x%llx\n",
                   gPonWakeAttached ? 1u : 0u, (unsigned)gSpmi.pon_apid, (unsigned long long)chPa);
        } else {
            OSSafeReleaseNULL(mp);
        }
    }

    if (gMode >= 2u) {
        gResource = waitForHidResource(30000u);
        if (gResource) {
            int rreg = elden_buttons_service_register();
            IOService *svc = (rreg == 0) ? elden_buttons_service_create() : nullptr;
            bool att = svc && svc->attach(gResource);
            bool st  = att && svc->start(gResource);
            printf("ELDEN-BTNS: hid reg=%d create=%u attach=%u start=%u\n",
                   rreg, (unsigned)(svc != nullptr), (unsigned)att, (unsigned)st);
            if (st) {
                __atomic_store_n(&gHidService, svc, __ATOMIC_RELEASE);
            } else {
                if (att) svc->detach(gResource);
                OSSafeReleaseNULL(svc);
            }
        } else {
            printf("ELDEN-BTNS: IOHIDResource timeout, survey-only fallback\n");
        }
    }

    elden_btn_filter_init(&gFilter);
    uint8_t prevStable = 0;
    uint8_t prevRaw = 0xffu;
    uint64_t allHeldStartMs = 0;
    bool emergencyTriggered = false;
    static constexpr uint64_t kEmergencyHoldMs = 5000ull;

    while (!gStopping && !gSpmi.poisoned) {
        uint8_t valid = 0, raw = 0, ponRt = 0, gpioRt = 0;
        elden_btn_spmi_poll(&gSpmi, &valid, &raw, &ponRt, &gpioRt);
        const uint64_t ms = nowMs();
        const uint8_t stable = elden_btn_filter_step(&gFilter, valid, raw, ms);

        if (gMode == 1u && raw != prevRaw) {
            prevRaw = raw;
            printf("ELDEN-BTNS: raw=%#x valid=%#x pon=%#x gpio=%#x\n",
                   (unsigned)raw, (unsigned)valid, (unsigned)ponRt, (unsigned)gpioRt);
        }

        if (!emergencyTriggered && stable != prevStable) {
            EldenBtnEdge edges[3];
            const unsigned n = elden_btn_diff_edges(prevStable, stable, edges);
            const uint64_t ts = mach_absolute_time();
            __atomic_store_n(&pagani_input_power_held, (stable & EldenKeyPower) ? 1u : 0u, __ATOMIC_RELEASE);
            for (unsigned i = 0; i < n; ++i) {
                __atomic_fetch_add(&pagani_input_key_events, 1u, __ATOMIC_RELAXED);
                if (edges[i].pressed) adreno830_dcvs_touch();
                int drc = 0;
                if (gHidService) {
                    drc = elden_buttons_service_dispatch(gHidService, ELDEN_HID_PAGE_CONSUMER,
                                                         edges[i].usage, edges[i].pressed ? 1u : 0u, ts);
                }
                printf("ELDEN-BTNS: key usage=%#x %s drc=%d\n",
                       edges[i].usage, edges[i].pressed ? "down" : "up", drc);
            }
            prevStable = stable;
        }

        if (!emergencyTriggered) {
            if (stable == EldenKeysAll) {
                if (allHeldStartMs == 0) {
                    allHeldStartMs = ms ? ms : 1ull;
                } else if (ms >= allHeldStartMs && (ms - allHeldStartMs) >= kEmergencyHoldMs) {
                    emergencyTriggered = true;
                    if (prevStable && gHidService) {
                        EldenBtnEdge relEdges[3];
                        const unsigned rn = elden_btn_diff_edges(prevStable, 0, relEdges);
                        const uint64_t rts = mach_absolute_time();
                        for (unsigned i = 0; i < rn; ++i) {
                            (void)elden_buttons_service_dispatch(gHidService, ELDEN_HID_PAGE_CONSUMER,
                                                                 relEdges[i].usage, 0u, rts);
                        }
                    }
                    __atomic_store_n(&pagani_input_power_held, 0u, __ATOMIC_RELEASE);
                    prevStable = 0;
                    printf("ELDEN-BTNS: 3-key 5s emergency hold -> requesting APFS-synced reboot to fastboot\n");
                    elden_request_fastboot_reboot("3-key 5s hold");
                }
            } else {
                allHeldStartMs = 0;
            }
        }

        const uint32_t pollMs = elden_btn_poll_interval_ms(
            adreno830_screen_off() != 0u, raw, stable, elden_btn_filter_pending(&gFilter));
        IOSleep(pollMs);
    }

    /* Safety: release any held keys if exiting or poisoned. */
    if (prevStable && gHidService) {
        EldenBtnEdge edges[3];
        const unsigned n = elden_btn_diff_edges(prevStable, 0, edges);
        const uint64_t ts = mach_absolute_time();
        for (unsigned i = 0; i < n; ++i) {
            (void)elden_buttons_service_dispatch(gHidService, ELDEN_HID_PAGE_CONSUMER, edges[i].usage, 0, ts);
        }
    }
    __atomic_store_n(&pagani_input_power_held, 0u, __ATOMIC_RELEASE);
    printf("ELDEN-BTNS: stopped poisoned=%u reads=%u errs=%u st=%#x\n",
           (unsigned)gSpmi.poisoned, gSpmi.reads, gSpmi.errors, gSpmi.last_status);
    thread_terminate(current_thread());
}

} // namespace

extern "C" int elden_buttons_inject_usage(uint32_t usage, uint32_t pressed)
{
    IOService *svc = __atomic_load_n(&gHidService, __ATOMIC_ACQUIRE);
    if (!svc) return -1;
    const uint64_t ts = mach_absolute_time();
    __atomic_fetch_add(&pagani_input_key_events, 1u, __ATOMIC_RELAXED);
    if (pressed) adreno830_dcvs_touch();
    int drc = elden_buttons_service_dispatch(svc, ELDEN_HID_PAGE_CONSUMER, usage, pressed ? 1u : 0u, ts);
    printf("ELDEN-BTNS: inject usage=%#x %s drc=%d\n", usage, pressed ? "down" : "up", drc);
    return drc;
}

extern "C" void elden_buttons_s2idle_arm(uint32_t enable)
{
    if (!gPonWakeAttached || !gPonChnlBase || !gSpmi.pon_valid || gSpmi.poisoned) return;
    if (enable) {
        uint8_t r10 = 0, r11 = 0, r12 = 0, r13 = 0, r15 = 0, r18 = 0;
        (void)elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, 0x10u, &r10);
        (void)elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, 0x11u, &r11);
        (void)elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, 0x12u, &r12);
        (void)elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, 0x13u, &r13);
        (void)elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, 0x15u, &r15);
        (void)elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, 0x18u, &r18);
        if (!gPonWakeLoggedInit) {
            gPonWakeLoggedInit = true;
            printf("ELDEN-BTNS-WAKE: init rt=%02x typ=%02x hi=%02x lo=%02x en=%02x lat=%02x\n",
                   r10, r11, r12, r13, r15, r18);
        }
        /* Arm rising-edge KPDPWR_N (bit 7 = 0x80) while preserving bits 0..6. */
        int wrc = 0;
        if (!wrc) wrc = ponChanWrite8(0x11u, (uint8_t)(r11 | 0x80u));
        if (!wrc) wrc = ponChanWrite8(0x12u, (uint8_t)(r12 | 0x80u));
        if (!wrc) wrc = ponChanWrite8(0x13u, (uint8_t)(r13 & ~0x80u));
        if (!wrc) wrc = ponChanWrite8(0x14u, 0x80u); /* clear stale latched */
        if (!wrc) wrc = ponChanWrite8(0x15u, 0x80u); /* enable KPDPWR_N IRQ */
        gPonWakeArmedCount = __atomic_load_n(&gPonWakeIrqCount, __ATOMIC_ACQUIRE);
        __atomic_store_n(&gPonWakeLastSt, 0u, __ATOMIC_RELEASE);
        if (wrc == 0) {
            ponChnlWr(0x108u, 0xffu);
            ponChnlWr(0x100u, 1u);
            if (armcpu_spi_mask) (void)armcpu_spi_mask(778u, false);
        }
        printf("ELDEN-BTNS-WAKE: arm=1 wrc=%d pic_en=%u pic_st=0x%x\n",
               wrc, ponChnlRd(0x100u) & 1u, ponChnlRd(0x104u));
    } else {
        const uint32_t picSt = ponChnlRd(0x104u);
        ponChnlWr(0x100u, 0u);
        ponChnlWr(0x108u, 0xffu);
        if (armcpu_spi_mask) (void)armcpu_spi_mask(778u, true);
        uint8_t rt = 0, lat = 0;
        (void)elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, 0x10u, &rt);
        (void)elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, 0x18u, &lat);
        (void)ponChanWrite8(0x16u, 0x80u); /* disable KPDPWR_N IRQ while awake */
        (void)ponChanWrite8(0x14u, 0x80u); /* clear latched */
        const uint32_t nowIrqs = __atomic_load_n(&gPonWakeIrqCount, __ATOMIC_ACQUIRE);
        const uint32_t delta = nowIrqs - gPonWakeArmedCount;
        const uint32_t isrSt = __atomic_load_n(&gPonWakeLastSt, __ATOMIC_ACQUIRE);
        printf("ELDEN-BTNS-WAKE: arm=0 irqs=%u(+%u) isr_st=0x%x pic_st=0x%x rt=0x%02x lat=0x%02x\n",
               nowIrqs, delta, isrSt, picSt, rt, lat);
        /* If physical Power Button woke S2Idle and user already released before resume, inject a crisp tap! */
        if ((delta > 0u || (lat & 0x80u)) && !(rt & 0x80u) && __atomic_load_n(&gHidService, __ATOMIC_ACQUIRE)) {
            (void)elden_buttons_inject_usage(ELDEN_HID_USAGE_POWER, 1u);
            IOSleep(30);
            (void)elden_buttons_inject_usage(ELDEN_HID_USAGE_POWER, 0u);
        }
    }
}

extern "C" void elden_buttons_probe(void)
{
    gMode = readConfigU32("elden-btns", "elden-btns", "btns", 0u);
    if (gMode == 0u) return;
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    thread_t thr = THREAD_NULL;
    kern_return_t kr = kernel_thread_start(buttonsThread, nullptr, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        printf("ELDEN-BTNS: thread start failed kr=%d\n", (int)kr);
    }
}

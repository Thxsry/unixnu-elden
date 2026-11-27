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

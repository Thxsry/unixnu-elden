/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Physical Buttons probe + 8 ms NCC0 SPMI observer poll / dark-awake INTID 778 IRQ thread for 24B156.
 * Zero static C++ initializers (verified at build time); heap/lazy resources only. */

#include "EldenButtonsProbe.h"
#include "EldenButtonsCore.h"
#include "EldenButtonsService.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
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
extern volatile uint32_t pagani_screen_state __attribute__((weak_import));
uint32_t adreno830_screen_off(void) __attribute__((weak, noinline));
void elden_request_fastboot_reboot(const char *reason) __attribute__((weak, noinline));
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*fn)(void *), void *cookie,
                           uint32_t *flags, uint64_t *router) __attribute__((weak_import));
IOReturn armcpu_spi_share(uint32_t intid, void (*fn)(void *), void *cookie) __attribute__((weak_import));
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

enum IrqOwner : uint32_t {
    IrqOwnerNone   = 0u,
    IrqOwnerDark   = 1u,
    IrqOwnerS2Idle = 2u,
};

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

/* Shared SPMI PMIC Arbiter v7.2 EE0 wake IRQ (GIC SPI 746 = INTID 778) for dark-awake & S2Idle. */
static IOLock *gIrqLock;
static IOMemoryMap *gPonChnlMap;
static volatile uintptr_t gPonChnlBase;
static IOMemoryMap *gVolUpChnlMap;
static volatile uintptr_t gVolUpChnlBase;
static volatile uint32_t gPonWakeAttached;
static bool gPonWakeShared;
static bool gVolUpIrqUsable;
static bool gVolUpDarkArmed;
static volatile uint32_t gIrqOwner;
static volatile uint32_t gWakeSeq;
static volatile uint32_t gPonWakeIrqCount;
static volatile uint32_t gPonWakeLastSt;
static volatile uint32_t gS2IdlePonSt;
static volatile uint32_t gS2IdlePendingPowerWake;
static volatile uint32_t gDarkPonSt;
static volatile uint32_t gDarkVolUpSt;
static volatile uint32_t gDarkWakeIrqCount;
static volatile uint32_t gSpmiSharedOtherCount;
static uint32_t gPonWakeArmedCount;
static bool gPonWakeLoggedInit;
static bool gDarkArmLogged;
static bool gDarkArmFailLogged;
static bool gVolUpFailLogged;

static inline bool isScreenOff()
{
    if (&pagani_screen_state != nullptr) {
        return (__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u;
    }
    return adreno830_screen_off() != 0u;
}

static inline uint32_t chnlRd(uintptr_t base, uint32_t off)
{
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}

static inline void chnlWr(uintptr_t base, uint32_t off, uint32_t v)
{
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(base + off) : "memory");
}

static void spmiDelayUs(void *, unsigned us);

static int spmiChanWrite8(uintptr_t chnlBase, bool valid, uint8_t owner, uint8_t reg, uint8_t val)
{
    if (!chnlBase || !valid || owner != 0u || gSpmi.poisoned) return -19;
    int grc = elden_spmi_transaction_acquire(ELDEN_SPMI_BUTTONS_OWNER, nullptr, spmiDelayUs);
    if (grc) return grc;
    chnlWr(chnlBase, 0x10u, val);
    chnlWr(chnlBase, 0x00u, (0u << 27) | ((uint32_t)reg << 4));
    int rc = -110;
    bool uncertain = true;
    for (unsigned n = 0; n < 4000u; ++n) {
        uint32_t st = chnlRd(chnlBase, 0x08u);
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

static int ponChanWrite8(uint8_t reg, uint8_t val)
{
    return spmiChanWrite8(__atomic_load_n(&gPonChnlBase, __ATOMIC_ACQUIRE),
                          gSpmi.pon_valid, gSpmi.pon_owner, reg, val);
}

static int volUpChanWrite8(uint8_t reg, uint8_t val)
{
    return spmiChanWrite8(__atomic_load_n(&gVolUpChnlBase, __ATOMIC_ACQUIRE),
                          gSpmi.volup_valid, gSpmi.volup_owner, reg, val);
}

static void spmiButtonsWakeIsr(void *)
{
    const uintptr_t ponBase = __atomic_load_n(&gPonChnlBase, __ATOMIC_ACQUIRE);
    const uintptr_t volBase = __atomic_load_n(&gVolUpChnlBase, __ATOMIC_ACQUIRE);
    const uint32_t ponSt = ponBase ? (chnlRd(ponBase, ELDEN_BTN_SPMI_PIC_IRQ_STATUS) & 0xffu) : 0u;
    const uint32_t volSt = volBase ? (chnlRd(volBase, ELDEN_BTN_SPMI_PIC_IRQ_STATUS) & 0xffu) : 0u;

    if (ponSt == 0u && volSt == 0u) {
        /* Shared INTID 778 fired by another EE0 peripheral (e.g. PMK8550 RTC alarm or USB VBUS):
         * leave button PIC channels untouched and never count as a PON/button wake! */
        __atomic_add_fetch(&gSpmiSharedOtherCount, 1u, __ATOMIC_RELAXED);
        return;
    }

    const uint32_t owner = __atomic_load_n(&gIrqOwner, __ATOMIC_ACQUIRE);

    if (ponSt != 0u) {
        /* One-shot disable PIC ACC_ENABLE for PON APID so level-high INTID 778 can never storm. */
        chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
        chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, ponSt);
        __atomic_store_n(&gPonWakeLastSt, ponSt, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gPonWakeIrqCount, 1u, __ATOMIC_RELAXED);
        if (owner == IrqOwnerS2Idle) {
            __atomic_fetch_or(&gS2IdlePonSt, ponSt, __ATOMIC_RELEASE);
        } else if (owner == IrqOwnerDark) {
            __atomic_fetch_or(&gDarkPonSt, ponSt, __ATOMIC_RELEASE);
        }
    }

    if (volSt != 0u) {
        /* One-shot disable PIC ACC_ENABLE for VolUp APID so level-high INTID 778 can never storm. */
        chnlWr(volBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
        chnlWr(volBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, volSt);
        if (owner == IrqOwnerDark) {
            __atomic_fetch_or(&gDarkVolUpSt, volSt, __ATOMIC_RELEASE);
        }
    }

    const uint32_t wakeFlags = elden_btn_demux_int778(ponSt, volSt);
    if (owner == IrqOwnerDark) {
        if ((wakeFlags & (EldenBtnWakePower | EldenBtnWakeVolDown | EldenBtnWakeVolUp)) != 0u) {
            __atomic_add_fetch(&gDarkWakeIrqCount, 1u, __ATOMIC_RELAXED);
        }
        __atomic_add_fetch(&gWakeSeq, 1u, __ATOMIC_RELEASE);
        thread_wakeup((event_t)&gWakeSeq);
    }
}

static int programPonEdgeIrqLocked(uint8_t enableMask, uint8_t disableMask)
{
    uint8_t r10 = 0, r11 = 0, r12 = 0, r13 = 0, r15 = 0, r18 = 0;
    int rrc = 0;
    if (!rrc) rrc = elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, ELDEN_BTN_REG_INT_RT_STS, &r10);
    if (!rrc) rrc = elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, ELDEN_BTN_REG_INT_SET_TYPE, &r11);
    if (!rrc) rrc = elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, ELDEN_BTN_REG_INT_POL_HIGH, &r12);
    if (!rrc) rrc = elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, ELDEN_BTN_REG_INT_POL_LOW, &r13);
    if (!rrc) rrc = elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, ELDEN_BTN_REG_INT_EN_SET, &r15);
    if (!rrc) rrc = elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON, ELDEN_BTN_REG_INT_LATCHED_STS, &r18);
    if (!gPonWakeLoggedInit && rrc == 0) {
        gPonWakeLoggedInit = true;
        printf("ELDEN-BTNS-WAKE: init rt=%02x typ=%02x hi=%02x lo=%02x en=%02x lat=%02x\n",
               r10, r11, r12, r13, r15, r18);
    }
    if (rrc != 0) return rrc;

    int wrc = 0;
    if (disableMask != 0u) {
        if (!wrc) wrc = ponChanWrite8(ELDEN_BTN_REG_INT_EN_CLR, disableMask);
        if (!wrc) wrc = ponChanWrite8(ELDEN_BTN_REG_INT_LATCHED_CLR, disableMask);
    }
    /* Arm rising-edge on enableMask while preserving all unrelated PON bits. */
    if (!wrc) wrc = ponChanWrite8(ELDEN_BTN_REG_INT_SET_TYPE, (uint8_t)(r11 | enableMask));
    if (!wrc) wrc = ponChanWrite8(ELDEN_BTN_REG_INT_POL_HIGH, (uint8_t)(r12 | enableMask));
    if (!wrc) wrc = ponChanWrite8(ELDEN_BTN_REG_INT_POL_LOW, (uint8_t)(r13 & (uint8_t)~enableMask));
    if (!wrc) wrc = ponChanWrite8(ELDEN_BTN_REG_INT_LATCHED_CLR, enableMask);
    if (!wrc) wrc = ponChanWrite8(ELDEN_BTN_REG_INT_EN_SET, enableMask);
    return wrc;
}

static bool armDarkIrq()
{
    if (!__atomic_load_n(&gPonWakeAttached, __ATOMIC_ACQUIRE) || !gIrqLock) return false;
    const uintptr_t ponBase = __atomic_load_n(&gPonChnlBase, __ATOMIC_ACQUIRE);
    const uintptr_t volBase = __atomic_load_n(&gVolUpChnlBase, __ATOMIC_ACQUIRE);
    if (!ponBase || !gSpmi.pon_valid || gSpmi.poisoned) return false;

    IOLockLock(gIrqLock);
    if (__atomic_load_n(&gIrqOwner, __ATOMIC_ACQUIRE) != IrqOwnerNone || gSpmi.poisoned) {
        IOLockUnlock(gIrqLock);
        return false;
    }

    chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
    if (volBase) chnlWr(volBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);

    const int wrc = programPonEdgeIrqLocked(ELDEN_BTN_PON_DARK_IRQ_MASK, 0u);
    if (wrc != 0) {
        chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
        chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
        IOLockUnlock(gIrqLock);
        if (!gDarkArmFailLogged) {
            gDarkArmFailLogged = true;
            printf("ELDEN-BTNS: dark_irq arm failed wrc=%d (fallback poll)\n", wrc);
        }
        return false;
    }

    bool volArmed = false;
    if (volBase && gVolUpIrqUsable && gSpmi.volup_valid && gSpmi.volup_owner == 0u && !gSpmi.poisoned) {
        uint8_t v11 = 0, v12 = 0, v13 = 0;
        int vrc = 0;
        if (!vrc) vrc = elden_btn_spmi_read_byte(&gSpmi, gSpmi.volup_apid, ELDEN_BTN_PPID_VOLUP, ELDEN_BTN_REG_INT_SET_TYPE, &v11);
        if (!vrc) vrc = elden_btn_spmi_read_byte(&gSpmi, gSpmi.volup_apid, ELDEN_BTN_PPID_VOLUP, ELDEN_BTN_REG_INT_POL_HIGH, &v12);
        if (!vrc) vrc = elden_btn_spmi_read_byte(&gSpmi, gSpmi.volup_apid, ELDEN_BTN_PPID_VOLUP, ELDEN_BTN_REG_INT_POL_LOW, &v13);
        /* PM8550 GPIO6 is ACTIVE LOW (1=released, 0=pressed): arm falling edge on bit 0. */
        if (!vrc) vrc = volUpChanWrite8(ELDEN_BTN_REG_INT_SET_TYPE, (uint8_t)(v11 | ELDEN_BTN_GPIO_VOLUP_BIT));
        if (!vrc) vrc = volUpChanWrite8(ELDEN_BTN_REG_INT_POL_HIGH, (uint8_t)(v12 & (uint8_t)~ELDEN_BTN_GPIO_VOLUP_BIT));
        if (!vrc) vrc = volUpChanWrite8(ELDEN_BTN_REG_INT_POL_LOW, (uint8_t)(v13 | ELDEN_BTN_GPIO_VOLUP_BIT));
        if (!vrc) vrc = volUpChanWrite8(ELDEN_BTN_REG_INT_LATCHED_CLR, ELDEN_BTN_GPIO_VOLUP_BIT);
        if (!vrc) vrc = volUpChanWrite8(ELDEN_BTN_REG_INT_EN_SET, ELDEN_BTN_GPIO_VOLUP_BIT);
        if (vrc == 0) {
            volArmed = true;
        } else {
            chnlWr(volBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
            chnlWr(volBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
            gVolUpIrqUsable = false;
            if (!gVolUpFailLogged) {
                gVolUpFailLogged = true;
                printf("ELDEN-BTNS: dark_irq volup arm failed vrc=%d (PON IRQ active)\n", vrc);
            }
        }
    }

    gVolUpDarkArmed = volArmed;
    __atomic_store_n(&gDarkPonSt, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDarkVolUpSt, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIrqOwner, IrqOwnerDark, __ATOMIC_RELEASE);

    chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
    chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 1u);
    if (volArmed) {
        chnlWr(volBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
        chnlWr(volBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 1u);
    }
    if (armcpu_spi_mask) (void)armcpu_spi_mask(ELDEN_BTN_SPMI_EE0_INTID, false);
    IOLockUnlock(gIrqLock);
    if (!gDarkArmLogged) {
        gDarkArmLogged = true;
        printf("ELDEN-BTNS: dark_irq active pon_mask=%#x vol_irq=%u fallback_ms=%u\n",
               ELDEN_BTN_PON_DARK_IRQ_MASK, volArmed ? 1u : 0u, ELDEN_BTN_DARK_IRQ_FALLBACK_MS);
    }
    return true;
}

static bool disarmDarkIrq(uint32_t *ponStOut, uint32_t *volStOut, uint8_t *ponLatOut, bool *ponLatOkOut)
{
    if (ponStOut) *ponStOut = 0u;
    if (volStOut) *volStOut = 0u;
    if (ponLatOut) *ponLatOut = 0u;
    if (ponLatOkOut) *ponLatOkOut = false;

    if (!gIrqLock) return false;
    const uintptr_t ponBase = __atomic_load_n(&gPonChnlBase, __ATOMIC_ACQUIRE);
    const uintptr_t volBase = __atomic_load_n(&gVolUpChnlBase, __ATOMIC_ACQUIRE);

    IOLockLock(gIrqLock);
    if (__atomic_load_n(&gIrqOwner, __ATOMIC_ACQUIRE) != IrqOwnerDark) {
        IOLockUnlock(gIrqLock);
        return false;
    }

    uint32_t ponPicSt = 0u, volPicSt = 0u;
    if (ponBase) {
        ponPicSt = chnlRd(ponBase, ELDEN_BTN_SPMI_PIC_IRQ_STATUS) & 0xffu;
        chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
        chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
    }
    if (volBase) {
        volPicSt = chnlRd(volBase, ELDEN_BTN_SPMI_PIC_IRQ_STATUS) & 0xffu;
        chnlWr(volBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
        chnlWr(volBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
    }
    if (!gPonWakeShared && armcpu_spi_mask) {
        (void)armcpu_spi_mask(ELDEN_BTN_SPMI_EE0_INTID, true);
    }

    uint8_t ponLat = 0u;
    bool ponLatOk = false;
    if (!gSpmi.poisoned && gSpmi.pon_valid) {
        ponLatOk = (elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON,
                                             ELDEN_BTN_REG_INT_LATCHED_STS, &ponLat) == 0);
        (void)ponChanWrite8(ELDEN_BTN_REG_INT_EN_CLR, ELDEN_BTN_PON_DARK_IRQ_MASK);
        (void)ponChanWrite8(ELDEN_BTN_REG_INT_LATCHED_CLR, ELDEN_BTN_PON_DARK_IRQ_MASK);
    }
    if (gVolUpDarkArmed) {
        if (!gSpmi.poisoned && gSpmi.volup_valid) {
            (void)volUpChanWrite8(ELDEN_BTN_REG_INT_EN_CLR, ELDEN_BTN_GPIO_VOLUP_BIT);
            (void)volUpChanWrite8(ELDEN_BTN_REG_INT_LATCHED_CLR, ELDEN_BTN_GPIO_VOLUP_BIT);
        }
        gVolUpDarkArmed = false;
    }

    const uint32_t ponIsr = __atomic_exchange_n(&gDarkPonSt, 0u, __ATOMIC_ACQ_REL) | ponPicSt;
    const uint32_t volIsr = __atomic_exchange_n(&gDarkVolUpSt, 0u, __ATOMIC_ACQ_REL) | volPicSt;
    __atomic_store_n(&gIrqOwner, IrqOwnerNone, __ATOMIC_RELEASE);
    IOLockUnlock(gIrqLock);

    if (ponIsr != 0u || volIsr != 0u) {
        printf("ELDEN-BTNS: dark_irq wake pon=%#x vol=%#x lat=%#x irqs=%u other=%u\n",
               ponIsr, volIsr, (unsigned)ponLat,
               __atomic_load_n(&gDarkWakeIrqCount, __ATOMIC_RELAXED),
               __atomic_load_n(&gSpmiSharedOtherCount, __ATOMIC_RELAXED));
    }

    if (ponStOut) *ponStOut = ponIsr;
    if (volStOut) *volStOut = volIsr;
    if (ponLatOut) *ponLatOut = ponLat;
    if (ponLatOkOut) *ponLatOkOut = ponLatOk;
    return true;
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

static void injectPowerTap30ms()
{
    if (!__atomic_load_n(&gHidService, __ATOMIC_ACQUIRE)) return;
    (void)elden_buttons_inject_usage(ELDEN_HID_USAGE_POWER, 1u);
    IOSleep(30);
    (void)elden_buttons_inject_usage(ELDEN_HID_USAGE_POWER, 0u);
}

static void waitUntilS2IdleEnds()
{
    const uint32_t wakeBefore = __atomic_load_n(&gWakeSeq, __ATOMIC_ACQUIRE);
    assert_wait_timeout((event_t)&gWakeSeq, THREAD_UNINT, ELDEN_BTN_DARK_IRQ_FALLBACK_MS, NSEC_PER_MSEC);
    if (__atomic_load_n(&gWakeSeq, __ATOMIC_ACQUIRE) != wakeBefore ||
        __atomic_load_n(&gIrqOwner, __ATOMIC_ACQUIRE) != IrqOwnerS2Idle ||
        gStopping || gSpmi.poisoned) {
        clear_wait(current_thread(), THREAD_AWAKENED);
    } else {
        thread_block(THREAD_CONTINUE_NULL);
    }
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

    if (gSpmi.pon_valid && gSpmi.pon_owner == 0u && (armcpu_spi_share || armcpu_spi_attach)) {
        gIrqLock = IOLockAlloc();
        const uint64_t ponPa = ELDEN_BTN_SPMI_CHNL_PA + (uint64_t)gSpmi.pon_apid * ELDEN_BTN_SPMI_CHNL_STRIDE;
        IODeviceMemory *mem = gIrqLock ? IODeviceMemory::withRange(ponPa, ELDEN_BTN_SPMI_CHNL_BYTES) : nullptr;
        IOMemoryMap *mp = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (mp && mp->getVirtualAddress()) {
            const uintptr_t ponVa = mp->getVirtualAddress();
            gPonChnlMap = mp;
            chnlWr(ponVa, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
            chnlWr(ponVa, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
            __atomic_store_n(&gPonChnlBase, ponVa, __ATOMIC_RELEASE);

            uint64_t volPa = 0ull;
            if (gSpmi.volup_valid && gSpmi.volup_owner == 0u) {
                volPa = ELDEN_BTN_SPMI_CHNL_PA + (uint64_t)gSpmi.volup_apid * ELDEN_BTN_SPMI_CHNL_STRIDE;
                IODeviceMemory *vmem = IODeviceMemory::withRange(volPa, ELDEN_BTN_SPMI_CHNL_BYTES);
                IOMemoryMap *vmp = vmem ? vmem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
                OSSafeReleaseNULL(vmem);
                if (vmp && vmp->getVirtualAddress()) {
                    const uintptr_t volVa = vmp->getVirtualAddress();
                    gVolUpChnlMap = vmp;
                    chnlWr(volVa, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
                    chnlWr(volVa, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
                    __atomic_store_n(&gVolUpChnlBase, volVa, __ATOMIC_RELEASE);
                    gVolUpIrqUsable = true;
                } else {
                    OSSafeReleaseNULL(vmp);
                    volPa = 0ull;
                }
            }

            IOReturn irc = kIOReturnUnsupported;
            if (armcpu_spi_share) {
                irc = armcpu_spi_share(ELDEN_BTN_SPMI_EE0_INTID, spmiButtonsWakeIsr, nullptr);
                gPonWakeShared = (irc == kIOReturnSuccess);
            } else if (armcpu_spi_attach) {
                irc = armcpu_spi_attach(ELDEN_BTN_SPMI_EE0_INTID, false, spmiButtonsWakeIsr, nullptr, nullptr, nullptr);
                gPonWakeShared = false;
            }
            const bool attached = (irc == kIOReturnSuccess);
            if (attached && !gPonWakeShared && armcpu_spi_mask) {
                (void)armcpu_spi_mask(ELDEN_BTN_SPMI_EE0_INTID, true);
            }
            __atomic_store_n(&gPonWakeAttached, attached ? 1u : 0u, __ATOMIC_RELEASE);
            printf("ELDEN-BTNS: wake778 attach=%u shared=%u pon_apid=%u ch=0x%llx volup_apid=%u vch=0x%llx\n",
                   attached ? 1u : 0u, gPonWakeShared ? 1u : 0u,
                   (unsigned)gSpmi.pon_apid, (unsigned long long)ponPa,
                   (unsigned)gSpmi.volup_apid, (unsigned long long)volPa);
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
    uint64_t darkIdleSinceMs = 0;
    uint64_t darkArmBackoffUntilMs = 0;
    bool emergencyTriggered = false;
    bool pendingPowerWake = false;
    static constexpr uint64_t kEmergencyHoldMs = 5000ull;

    while (!gStopping && !gSpmi.poisoned) {
        if (__atomic_load_n(&gIrqOwner, __ATOMIC_ACQUIRE) == IrqOwnerS2Idle) {
            waitUntilS2IdleEnds();
            darkIdleSinceMs = 0ull;
            continue;
        }
        if (__atomic_exchange_n(&gS2IdlePendingPowerWake, 0u, __ATOMIC_ACQ_REL) != 0u) {
            if (!emergencyTriggered && !(prevStable & EldenKeyPower)) {
                pendingPowerWake = true;
            }
        }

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

        /* Complete hardware-confirmed KPDPWR_N wakeup if user released before 16 ms SW debounce completed. */
        if (pendingPowerWake) {
            if (emergencyTriggered || (stable & EldenKeyPower) != 0u) {
                pendingPowerWake = false;
            } else if ((valid & EldenKeyPower) != 0u && (raw & EldenKeyPower) == 0u) {
                pendingPowerWake = false;
                injectPowerTap30ms();
            }
        }

        if (!emergencyTriggered) {
            if (stable == EldenKeysAll) {
                if (allHeldStartMs == 0) {
                    allHeldStartMs = ms ? ms : 1ull;
                } else if (ms >= allHeldStartMs && (ms - allHeldStartMs) >= kEmergencyHoldMs) {
                    emergencyTriggered = true;
                    pendingPowerWake = false;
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

        const bool screenOff = isScreenOff();
        const bool filterPending = elden_btn_filter_pending(&gFilter);
        const bool irqReady = (__atomic_load_n(&gPonWakeAttached, __ATOMIC_ACQUIRE) != 0u) &&
                              (__atomic_load_n(&gPonChnlBase, __ATOMIC_ACQUIRE) != 0u) &&
                              gSpmi.pon_valid && !gSpmi.poisoned &&
                              (ms >= darkArmBackoffUntilMs);

        if (!screenOff || raw != 0u || stable != 0u || filterPending || pendingPowerWake) {
            darkIdleSinceMs = 0ull;
            if (!screenOff) darkArmBackoffUntilMs = 0ull;
        } else if (darkIdleSinceMs == 0ull) {
            darkIdleSinceMs = ms ? ms : 1ull;
        }

        if (elden_btn_should_enter_dark_irq(irqReady, screenOff, raw, stable, filterPending,
                                            pendingPowerWake, darkIdleSinceMs, ms)) {
            if (armDarkIrq()) {
                while (!gStopping && !gSpmi.poisoned) {
                    const uint32_t wakeBefore = __atomic_load_n(&gWakeSeq, __ATOMIC_ACQUIRE);
                    const uint32_t owner = __atomic_load_n(&gIrqOwner, __ATOMIC_ACQUIRE);
                    if (owner == IrqOwnerS2Idle) {
                        waitUntilS2IdleEnds();
                        continue;
                    }
                    if (owner != IrqOwnerDark ||
                        __atomic_load_n(&gDarkPonSt, __ATOMIC_ACQUIRE) != 0u ||
                        __atomic_load_n(&gDarkVolUpSt, __ATOMIC_ACQUIRE) != 0u ||
                        !isScreenOff()) {
                        break;
                    }
                    /* Post-arm race guard (once on entry) + 0.2 Hz safety fallback read-only poll. */
                    uint8_t chkValid = 0, chkRaw = 0;
                    elden_btn_spmi_poll(&gSpmi, &chkValid, &chkRaw, nullptr, nullptr);
                    if (gSpmi.poisoned || chkRaw != 0u || !isScreenOff() ||
                        __atomic_load_n(&gIrqOwner, __ATOMIC_ACQUIRE) != IrqOwnerDark ||
                        __atomic_load_n(&gDarkPonSt, __ATOMIC_ACQUIRE) != 0u ||
                        __atomic_load_n(&gDarkVolUpSt, __ATOMIC_ACQUIRE) != 0u) {
                        break;
                    }
                    assert_wait_timeout((event_t)&gWakeSeq, THREAD_UNINT,
                                        ELDEN_BTN_DARK_IRQ_FALLBACK_MS, NSEC_PER_MSEC);
                    if (__atomic_load_n(&gWakeSeq, __ATOMIC_ACQUIRE) != wakeBefore ||
                        __atomic_load_n(&gIrqOwner, __ATOMIC_ACQUIRE) != IrqOwnerDark ||
                        __atomic_load_n(&gDarkPonSt, __ATOMIC_ACQUIRE) != 0u ||
                        __atomic_load_n(&gDarkVolUpSt, __ATOMIC_ACQUIRE) != 0u ||
                        !isScreenOff() || gStopping || gSpmi.poisoned) {
                        clear_wait(current_thread(), THREAD_AWAKENED);
                    } else {
                        thread_block(THREAD_CONTINUE_NULL);
                    }
                }
                uint32_t darkPonSt = 0u, darkVolSt = 0u;
                uint8_t darkPonLat = 0u;
                bool darkPonLatOk = false;
                if (disarmDarkIrq(&darkPonSt, &darkVolSt, &darkPonLat, &darkPonLatOk)) {
                    if (!emergencyTriggered && !(prevStable & EldenKeyPower) &&
                        elden_btn_dark_irq_power_fired(darkPonSt, darkPonLat, darkPonLatOk)) {
                        pendingPowerWake = true;
                    }
                }
                darkIdleSinceMs = 0ull;
                continue;
            }
            if (__atomic_load_n(&gIrqOwner, __ATOMIC_ACQUIRE) == IrqOwnerS2Idle) {
                darkIdleSinceMs = 0ull;
                continue;
            }
            darkArmBackoffUntilMs = ms + ELDEN_BTN_DARK_IRQ_FALLBACK_MS;
            darkIdleSinceMs = 0ull;
        }

        const bool darkGraceActive = irqReady && screenOff && (ms >= darkArmBackoffUntilMs);
        const uint32_t pollMs = darkGraceActive
            ? ELDEN_BTN_POLL_MS
            : elden_btn_poll_interval_ms(screenOff,
                                         (uint8_t)(raw | (pendingPowerWake ? EldenKeyPower : 0u)),
                                         stable, filterPending);
        IOSleep(pollMs);
    }

    (void)disarmDarkIrq(nullptr, nullptr, nullptr, nullptr);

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
    printf("ELDEN-BTNS: stopped poisoned=%u reads=%u errs=%u st=%#x dark_irqs=%u other778=%u\n",
           (unsigned)gSpmi.poisoned, gSpmi.reads, gSpmi.errors, gSpmi.last_status,
           __atomic_load_n(&gDarkWakeIrqCount, __ATOMIC_RELAXED),
           __atomic_load_n(&gSpmiSharedOtherCount, __ATOMIC_RELAXED));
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
    __atomic_add_fetch(&gWakeSeq, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gWakeSeq);
    return drc;
}

extern "C" void elden_buttons_set_screen_off(uint32_t screen_off)
{
    (void)screen_off;
    __atomic_add_fetch(&gWakeSeq, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gWakeSeq);
}

extern "C" void elden_buttons_s2idle_arm(uint32_t enable)
{
    if (!__atomic_load_n(&gPonWakeAttached, __ATOMIC_ACQUIRE) || !gIrqLock) return;
    const uintptr_t ponBase = __atomic_load_n(&gPonChnlBase, __ATOMIC_ACQUIRE);
    const uintptr_t volBase = __atomic_load_n(&gVolUpChnlBase, __ATOMIC_ACQUIRE);
    if (!ponBase || !gSpmi.pon_valid || gSpmi.poisoned) return;

    if (enable) {
        IOLockLock(gIrqLock);
        const uint32_t prevOwner = __atomic_load_n(&gIrqOwner, __ATOMIC_ACQUIRE);
        chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
        if (volBase) {
            chnlWr(volBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
            chnlWr(volBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
        }
        if (gVolUpDarkArmed) {
            (void)volUpChanWrite8(ELDEN_BTN_REG_INT_EN_CLR, ELDEN_BTN_GPIO_VOLUP_BIT);
            (void)volUpChanWrite8(ELDEN_BTN_REG_INT_LATCHED_CLR, ELDEN_BTN_GPIO_VOLUP_BIT);
            gVolUpDarkArmed = false;
        }
        const uint8_t disableMask = (prevOwner == IrqOwnerDark) ? ELDEN_BTN_PON_VOLDOWN_BIT : 0u;
        const int wrc = programPonEdgeIrqLocked(ELDEN_BTN_PON_S2IDLE_IRQ_MASK, disableMask);

        gPonWakeArmedCount = __atomic_load_n(&gPonWakeIrqCount, __ATOMIC_ACQUIRE);
        __atomic_store_n(&gPonWakeLastSt, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gS2IdlePonSt, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gDarkPonSt, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gDarkVolUpSt, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gS2IdlePendingPowerWake, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIrqOwner, IrqOwnerS2Idle, __ATOMIC_RELEASE);

        if (wrc == 0) {
            chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
            chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 1u);
            if (armcpu_spi_mask) (void)armcpu_spi_mask(ELDEN_BTN_SPMI_EE0_INTID, false);
        }
        const uint32_t picEn = chnlRd(ponBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE) & 1u;
        const uint32_t picSt = chnlRd(ponBase, ELDEN_BTN_SPMI_PIC_IRQ_STATUS);
        IOLockUnlock(gIrqLock);
        printf("ELDEN-BTNS-WAKE: arm=1 wrc=%d pic_en=%u pic_st=0x%x prev=%u\n",
               wrc, picEn, picSt, prevOwner);
    } else {
        IOLockLock(gIrqLock);
        const uint32_t picSt = chnlRd(ponBase, ELDEN_BTN_SPMI_PIC_IRQ_STATUS) & 0xffu;
        chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_ACC_ENABLE, 0u);
        chnlWr(ponBase, ELDEN_BTN_SPMI_PIC_IRQ_CLEAR, 0xffu);
        if (!gPonWakeShared && armcpu_spi_mask) {
            (void)armcpu_spi_mask(ELDEN_BTN_SPMI_EE0_INTID, true);
        }
        uint8_t rt = 0u, lat = 0u;
        const bool rtOk  = (elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON,
                                                     ELDEN_BTN_REG_INT_RT_STS, &rt) == 0);
        const bool latOk = (elden_btn_spmi_read_byte(&gSpmi, gSpmi.pon_apid, ELDEN_BTN_PPID_PON,
                                                     ELDEN_BTN_REG_INT_LATCHED_STS, &lat) == 0);
        (void)ponChanWrite8(ELDEN_BTN_REG_INT_EN_CLR, ELDEN_BTN_PON_S2IDLE_IRQ_MASK);
        (void)ponChanWrite8(ELDEN_BTN_REG_INT_LATCHED_CLR, ELDEN_BTN_PON_S2IDLE_IRQ_MASK);

        const uint32_t nowIrqs = __atomic_load_n(&gPonWakeIrqCount, __ATOMIC_ACQUIRE);
        const uint32_t delta = nowIrqs - gPonWakeArmedCount;
        const uint32_t isrSt = __atomic_exchange_n(&gS2IdlePonSt, 0u, __ATOMIC_ACQ_REL);
        const uint32_t otherIrqs = __atomic_load_n(&gSpmiSharedOtherCount, __ATOMIC_ACQUIRE);

        const enum EldenBtnS2IdleAction action = elden_btn_s2idle_wake_action(
            isrSt, picSt, rt, lat, rtOk, latOk);
        __atomic_store_n(&gS2IdlePendingPowerWake,
                         (action == EldenBtnS2IdleDeferToPoll) ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIrqOwner, IrqOwnerNone, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gWakeSeq, 1u, __ATOMIC_RELEASE);
        thread_wakeup((event_t)&gWakeSeq);
        IOLockUnlock(gIrqLock);

        printf("ELDEN-BTNS-WAKE: arm=0 irqs=%u(+%u) isr_st=0x%x pic_st=0x%x rt=0x%02x lat=0x%02x act=%u other=%u\n",
               nowIrqs, delta, isrSt, picSt, rt, lat, (unsigned)action, otherIrqs);

        /* Inject a crisp 30 ms tap ONLY when KPDPWR_N actually triggered and was already released before resume. */
        if (action == EldenBtnS2IdleTapNow) {
            injectPowerTap30ms();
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

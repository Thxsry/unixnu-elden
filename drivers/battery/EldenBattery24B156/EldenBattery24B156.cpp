/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Elden TB322FC Battery & Fuel-Gauge Driver for iPadOS 27.2.1 (24B156) — Phases A & B.
 * Boot-arg `batt=<mode>` (default 0 = completely inert):
 *   batt=1: Phase A read-only SPMI survey + one-shot VADC raw/scaled dump (no IOPMPowerSource).
 *   batt=2: Phase A live 5s VADC + SID7 observer -> EldenBattery : public IOPMPowerSource.
 *   batt=3: Phase B read-only ADSP + PMIC-GLINK dual-cell FG1/FG2 -> EldenBattery : IOPMPowerSource
 *           (strictly GET-only + notification subscribe; ZERO charger SET opcodes).
 *   batt=4: Phase B read-only ADSP/SMEM/SMP2P/AOSS/RSC survey only (no ADSP boot).
 * Safety: SID 7 charger peripherals (0x727/0x729/0x72a) are mapped OBSERVER-ONLY;
 *         PMIC-GLINK sends ONLY allowlisted GET opcodes (0x30/0x32/0x34/0x60) & notify (4). */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "EldenAdcResources.h"
#include "EldenSpmiAdc.h"
extern "C" {
#include "pmic/ShengAdsp.h"
#include "pmic/ChargePoll.h"
#include "pmic/ChargeNotify.h"
#include "pmic/BatterySnapshot.h"
int elden_adsp_start(unsigned mode);
void elden_sensors_phase1_start(void);
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" void elden_battery_static_init(void) __asm__("__GLOBAL__sub_I_EldenBattery24B156.cpp");
extern "C" {
extern volatile int native_owner_data_status;
__attribute__((weak)) volatile uint32_t sm8750_adc_owner;
volatile int32_t elden_battery_stats[10];
/* Round 24G: Live PMIC VBUS state for DWC3 USB hotplug/park: 0=unknown, 1=unplugged, 2=plugged. */
volatile uint32_t elden_usb_vbus_state = 0u;
uint32_t adreno830_screen_off(void) __attribute__((weak, noinline));
void elden_bind_ncc0(unsigned core) __attribute__((weak, noinline));
}

extern "C" __attribute__((weak, noinline)) uint32_t adreno830_screen_off(void) { return 0u; }
extern "C" __attribute__((weak, noinline)) void elden_bind_ncc0(unsigned) {}

class EldenBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(EldenBattery)
    bool published_ = false;

    void setNum(const char *key, int64_t value, unsigned bits = 32) {
        const OSSymbol *k = OSSymbol::withCString(key);
        OSNumber *v = OSNumber::withNumber((unsigned long long)value, bits);
        if (k && v) setPSProperty(k, v);
        OSSafeReleaseNULL(v);
        OSSafeReleaseNULL(k);
    }

    void setBool(const char *key, bool value) {
        const OSSymbol *k = OSSymbol::withCString(key);
        if (k) setPSProperty(k, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(k);
    }

    void removeKey(const char *key) {
        if (properties) properties->removeObject(key);
        removeProperty(key);
        settingsChangedSinceUpdate = true;
    }

    void setOptNum(const char *key, bool known, int64_t value) {
        if (known) setNum(key, value);
        else removeKey(key);
    }

public:
    void publishPhaseA(int percent, int vbat_mv, int temp_centi_c, bool external, bool charging, uint32_t update_sec) {
        setBatteryInstalled(true);
        setExternalConnected(external);
        setExternalChargeCapable(external);
        setIsCharging(charging);
        setAtWarnLevel(!external && percent <= 10);
        setAtCriticalLevel(!external && percent <= 2);
        setCurrentCapacity((unsigned)percent);
        setMaxCapacity(100);
        setVoltage((unsigned)vbat_mv);
        setAmperage(charging ? 500 : -400);
        setTimeRemaining(0xffff);
        /* 24B156 powerd checks AppleRawExternalConnected (flag & 0x2) for Show Charging UI,
         * and UpdateTime guarantees settingsChangedSinceUpdate=true on every 5s tick so
         * kIOPMMessageBatteryStatusHasChanged -> com.apple.system.powersources always posts. */
        setBool("AppleRawExternalConnected", external);
        setBool("FullyCharged", external && percent >= 100);
        setBool("BatteryDataValid", true);
        setNum("Temperature", temp_centi_c);
        setNum("InstantAmperage", charging ? 500 : -400);
        setNum("DesignCapacity", 7600);
        setNum("NominalChargeCapacity", 7600);
        setNum("AppleRawMaxCapacity", 7600);
        setNum("AppleRawCurrentCapacity", (7600 * percent) / 100);
        setNum("CycleCount", 1);
        setNum("UpdateTime", update_sec);
        updateStatus();
        if (!published_) {
            published_ = true;
            registerService();
            printf("ELDEN-BATT: registered IOPMPowerSource pct=%d vbat=%dmV temp=%d ext=%u chg=%u\n",
                   percent, vbat_mv, temp_centi_c, external, charging);
        }
    }

    void publishPhaseB(const EldenBatterySnapshot &s, const EldenChargeRawSnapshot &raw, uint64_t ageMs, uint32_t update_sec) {
        setBatteryInstalled(s.present);
        setExternalConnected(s.external);
        setExternalChargeCapable(s.external_charge_capable);
        setIsCharging(s.charging);
        setAtWarnLevel(s.warn);
        setAtCriticalLevel(s.critical);
        setCurrentCapacity((unsigned)s.percent);
        setMaxCapacity(100);
        setVoltage((unsigned)s.voltage_mv);
        setAmperage(s.current_ma);
        setTimeRemaining((s.optional & EldenBatteryTimeKnown) ? s.time_remaining_min : 0xffff);
        setBool("AppleRawExternalConnected", s.external);
        setBool("FullyCharged", s.fully_charged);
        setBool("BatteryDataValid", true);
        setNum("Temperature", s.temperature_centi_c);
        setNum("InstantAmperage", s.current_ma);
        setOptNum("CycleCount", (s.optional & EldenBatteryCyclesKnown) != 0, s.cycles);
        setOptNum("AppleRawCurrentCapacity", (s.optional & EldenBatteryCounterKnown) != 0, s.remaining_mah);
        setOptNum("AppleRawMaxCapacity", (s.optional & EldenBatteryFullKnown) != 0, s.full_mah);
        setOptNum("NominalChargeCapacity", (s.optional & EldenBatteryFullKnown) != 0, s.full_mah);
        setOptNum("DesignCapacity", (s.optional & EldenBatteryDesignKnown) != 0, s.design_mah);
        setNum("UpdateTime", update_sec);
        removeKey("ErrorCondition");
        setNum("EldenBatteryEpoch", s.epoch);
        setNum("EldenBatteryCycle", s.cycle);
        setNum("EldenBatterySampleAgeMs", (int64_t)ageMs, 64);
        OSData *data = OSData::withBytes(&raw, sizeof(raw));
        const OSSymbol *key = OSSymbol::withCString("EldenPmicRawSnapshot");
        if (data && key) setPSProperty(key, data);
        OSSafeReleaseNULL(data);
        OSSafeReleaseNULL(key);
        if (OSDictionary *bd = OSDictionary::withCapacity(6)) {
            if (OSNumber *n = OSNumber::withNumber((unsigned long long)s.percent, 32)) { bd->setObject("StateOfCharge", n); n->release(); }
            if ((s.optional & EldenBatteryCyclesKnown) != 0) {
                if (OSNumber *n = OSNumber::withNumber((unsigned long long)s.cycles, 32)) { bd->setObject("CycleCount", n); n->release(); }
            }
            if ((s.optional & EldenBatteryDesignKnown) != 0) {
                if (OSNumber *n = OSNumber::withNumber((unsigned long long)s.design_mah, 32)) { bd->setObject("DesignCapacity", n); n->release(); }
            }
            if ((s.optional & EldenBatteryFullKnown) != 0) {
                if (OSNumber *n = OSNumber::withNumber((unsigned long long)s.full_mah, 32)) { bd->setObject("WeightedRa", n); n->release(); }
            }
            if (OSNumber *n = OSNumber::withNumber((unsigned long long)s.voltage_mv, 32)) { bd->setObject("Voltage", n); n->release(); }
            if (const OSSymbol *bk = OSSymbol::withCString("BatteryData")) {
                setPSProperty(bk, bd);
                bk->release();
            }
            bd->release();
        }
        if (s.external) {
            const uint32_t usbMv = raw.value[EldenChargeUsbVoltage].raw / 1000u;
            const int32_t usbMa = (int32_t)(raw.value[EldenChargeUsbCurrent].signed_value / 1000);
            const uint32_t absMa = (uint32_t)(usbMa < 0 ? -usbMa : usbMa);
            const uint32_t watts = (usbMv && absMa) ? ((uint64_t)usbMv * absMa + 500000ULL) / 1000000ULL : 0u;
            if (OSDictionary *ad = OSDictionary::withCapacity(5)) {
                if (OSNumber *n = OSNumber::withNumber((unsigned long long)usbMv, 32)) { ad->setObject("Voltage", n); n->release(); }
                if (OSNumber *n = OSNumber::withNumber((unsigned long long)absMa, 32)) { ad->setObject("Current", n); n->release(); }
                if (OSNumber *n = OSNumber::withNumber((unsigned long long)(watts ? watts : 5u), 32)) { ad->setObject("Watts", n); n->release(); }
                ad->setObject("IsWireless", kOSBooleanFalse);
                if (const OSSymbol *ak = OSSymbol::withCString("AdapterDetails")) {
                    setPSProperty(ak, ad);
                    ak->release();
                }
                ad->release();
            }
        } else {
            removeKey("AdapterDetails");
        }
        updateStatus();
        if (!published_) {
            published_ = true;
            registerService();
            printf("ELDEN-BATT-FG: registered IOPMPowerSource soc=%d%% mv=%dmV ma=%dmA temp=%d ext=%u chg=%u cyc=%d rem=%d/%d/%dmAh\n",
                   s.percent, s.voltage_mv, s.current_ma, s.temperature_centi_c,
                   (unsigned)s.external, (unsigned)s.charging, s.cycles,
                   s.remaining_mah, s.full_mah, s.design_mah);
        }
    }

    void markUnavailable(uint32_t epoch, int reason) {
        if (!published_) return;
        setIsCharging(false);
        setExternalChargeCapable(false);
        setAtWarnLevel(false);
        setAtCriticalLevel(false);
        setTimeRemaining(0xffff);
        removeKey("Amperage");
        removeKey("InstantAmperage");
        setBool("BatteryDataValid", false);
        setNum("EldenBatteryFailure", reason);
        setNum("EldenBatteryFailedEpoch", epoch);
        const OSSymbol *text = OSSymbol::withCString("EldenBatteryTelemetryUnavailable");
        if (text) setErrorCondition(const_cast<OSSymbol *>(text));
        OSSafeReleaseNULL(text);
        updateStatus();
    }
};
OSDefineMetaClassAndStructors(EldenBattery, IOPMPowerSource)

namespace {

volatile uint32_t gStarted;
EldenBattery *gBattery;

struct MmioRegion {
    IOMemoryMap *mapping = nullptr;
    uintptr_t base = 0;
    unsigned bytes = 0;
    ~MmioRegion() { if (mapping) mapping->release(); }
    bool map(uint64_t pa, unsigned n) {
        IODeviceMemory *m = IODeviceMemory::withRange(pa, n);
        if (!m) return false;
        mapping = m->map(kIOMapAnywhere | kIOMapInhibitCache);
        m->release();
        base = mapping ? (uintptr_t)mapping->getVirtualAddress() : 0;
        bytes = n;
        return base != 0;
    }
    uint32_t read32(uint32_t r) const {
        if (!base || bytes < 4 || (r & 3) || r > bytes - 4) return 0xffffffffu;
        uint32_t v;
        __asm__ volatile("ldr %w0,[%1]" : "=r"(v) : "r"(base + r) : "memory");
        return v;
    }
    void write32(uint32_t r, uint32_t v) const {
        if (!base || bytes < 4 || (r & 3) || r > bytes - 4) return;
        __asm__ volatile("dsb sy\n\tstr %w0,[%1]\n\tdsb sy" :: "r"(v), "r"(base + r) : "memory");
    }
};

struct SpmiContext {
    MmioRegion regions[4];
    EldenBattSpmi spmi = {};
    unsigned observerOffset = 0;

    bool mapHeaders() {
        return regions[EldenAdcSpmiCore].map(ELDEN_ADC_SPMI_CORE, ELDEN_ADC_SPMI_CORE_BYTES) &&
               regions[EldenAdcSpmiOwner].map(ELDEN_ADC_SPMI_OWNER, ELDEN_ADC_SPMI_OWNER_BYTES);
    }
    bool mapChannel(bool allowWriter) {
        const uint64_t obs = ELDEN_ADC_SPMI_OBSERVER + 0x8000ull * ELDEN_ADC_SPMI_EE + 0x20ull * spmi.apid;
        observerOffset = (unsigned)(obs & 4095u);
        if (!regions[EldenAdcSpmiObserver].map(obs & ~4095ull, 4096u)) return false;
        if (!allowWriter) return true;
        /* Hard guard: NEVER map a writer page unless target is VADC SDAM0 (PPID 0x090). */
        if (spmi.target != EldenSpmiTargetAdcSdam) return false;
        return regions[EldenAdcSpmiWriter].map(ELDEN_ADC_SPMI_WRITER + 0x1000ull * spmi.apid, 4096u);
    }
};

uint32_t busRead32(void *p, enum EldenAdcSpmiSpace space, uint32_t r)
{
    const auto *c = static_cast<const SpmiContext *>(p);
    return c->regions[space].read32(r + (space == EldenAdcSpmiObserver ? c->observerOffset : 0u));
}

void busWrite32(void *p, enum EldenAdcSpmiSpace space, uint32_t r, uint32_t v)
{
    const auto *c = static_cast<const SpmiContext *>(p);
    c->regions[space].write32(r + (space == EldenAdcSpmiObserver ? c->observerOffset : 0u), v);
}

void busDelayUs(void *, unsigned us) { IODelay(us); }

void adcDelayUs(void *, unsigned us)
{
    if (us >= 1000u) IOSleep((us + 999u) / 1000u);
    else IODelay(us);
}

uint64_t nowUs(void *)
{
    uint64_t v;
    __asm__ volatile("mrs %0,cntpct_el0" : "=r"(v));
    return v / 96u * 5u + (v % 96u) * 5u / 96u;
}

uint32_t currentUpdateSec()
{
    clock_sec_t sec = 0;
    clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    if (sec > 0) return (uint32_t)sec;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return (uint32_t)(ns / 1000000000ULL);
}

/* Observer-only read of a single SID 7 register (writer page never mapped). */
bool observeSid7Byte(enum EldenBattSpmiTarget target, uint8_t reg, uint8_t *out, unsigned *outApid, unsigned *outOwner)
{
    SpmiContext c;
    c.spmi.target = target;
    c.spmi.io = { &c, busRead32, busWrite32, busDelayUs };
    bool ok = false;
    if (c.mapHeaders() && elden_batt_spmi_find(&c.spmi, false) == EldenAdcOk && c.mapChannel(false)) {
        if (outApid) *outApid = c.spmi.apid;
        if (outOwner) *outOwner = c.spmi.write_owner;
        ok = (elden_batt_spmi_read(&c.spmi, reg, out, 1) == EldenAdcOk);
    }
    return ok;
}

bool initBatteryService(bool pmicMode = false)
{
    if (gBattery) return true;
    auto *existing = IOService::copyMatchingService(IOService::serviceMatching("IOPMPowerSource"));
    if (existing) {
        existing->release();
        printf("ELDEN-BATT: existing IOPMPowerSource found, refusing duplicate\n");
        elden_battery_stats[0] = -3;
        return false;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { elden_battery_stats[0] = -4; return false; }
    elden_battery_static_init();
    if (OSMetaClass::postModLoad(handle)) { elden_battery_stats[0] = -5; return false; }
    gBattery = OSTypeAlloc(EldenBattery);
    if (!gBattery || !gBattery->init() || !gBattery->attach(IOService::getPlatform())) {
        if (gBattery) { gBattery->release(); gBattery = nullptr; }
        elden_battery_stats[0] = -6;
        return false;
    }
    elden_battery_stats[0] = 1;
    printf("ELDEN-BATT: EldenBattery IOPMPowerSource attached; waiting for first valid %s sample\n",
           pmicMode ? "FG" : "VADC");
    return true;
}

int scaleVoltageAbs(uint16_t raw)
{
    /* Linux qcom_vadc_scale_code_voltage_factor(): codes > VADC5_MAX_CODE (0x7fff)
     * represent negative/sub-0V values; full scale for ADC5_ABSOLUTE_CAL is 0x70e4 (28900). */
    if (raw > ELDEN_ADC_VOLT_MAX_CODE) return 0;
    int mv = 0;
    (void)elden_batt_volt_scale_mv(raw, ELDEN_ADC_VOLT_FULL_SCALE, &mv);
    return mv;
}

void runBatteryWorker(unsigned mode)
{
    /* Wait briefly for early boot RTC calibration and Data mount to settle before touching SPMI bus0. */
    for (unsigned i = 0; i < 40 && __atomic_load_n(&native_owner_data_status, __ATOMIC_ACQUIRE) != 0; i++)
        IOSleep(250);
    IOSleep(2000);

    uint64_t hz = 0;
    __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(hz));
    if (hz != 19200000ull) {
        printf("ELDEN-BATT: unexpected cntfrq=%llu, aborting\n", (unsigned long long)hz);
        return;
    }

    /* Step 1: Observer-only survey of SID 7 charger registers (writer pages NEVER mapped). */
    uint8_t r270b = 0xff, r2952 = 0xff, r2954 = 0xff, r2a52 = 0xff;
    unsigned a27 = 0, o27 = 0, a29 = 0, o29 = 0, a2a = 0, o2a = 0;
    bool ok27 = observeSid7Byte(EldenSpmiTargetDcPath, 0x0bu, &r270b, &a27, &o27);
    bool ok29a = observeSid7Byte(EldenSpmiTargetDcUsb, 0x52u, &r2952, &a29, &o29);
    bool ok29b = observeSid7Byte(EldenSpmiTargetDcUsb, 0x54u, &r2954, nullptr, nullptr);
    bool ok2a = observeSid7Byte(EldenSpmiTargetDcLimit, 0x52u, &r2a52, &a2a, &o2a);
    printf("ELDEN-BATT: sid7-obs 727(apid=%u ee=%u ok=%u 0b=%02x) 729(apid=%u ee=%u ok=%u/%u 52=%02x 54=%02x) 72a(apid=%u ee=%u ok=%u 52=%02x)\n",
           a27, o27, ok27, r270b, a29, o29, ok29a, ok29b, r2952, r2954, a2a, o2a, ok2a, r2a52);

    /* Step 2: Acquire exclusive software lease on PMK8550 VADC SDAM0 (PPID 0x090). */
    uint32_t empty = 0;
    if (!__atomic_compare_exchange_n(&sm8750_adc_owner, &empty, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        printf("ELDEN-BATT: VADC lease busy\n");
        return;
    }

    SpmiContext ctxObj;
    SpmiContext *ctx = &ctxObj;
    ctx->spmi.target = EldenSpmiTargetAdcSdam;
    ctx->spmi.io = { ctx, busRead32, busWrite32, busDelayUs };

    EldenBattAdc adc = {};
    adc.io = { &ctx->spmi, elden_batt_spmi_read, elden_batt_spmi_write, nowUs, adcDelayUs };

    int rc = ctx->mapHeaders() ? elden_batt_spmi_find(&ctx->spmi, true) : EldenAdcIoError;
    printf("ELDEN-BATT: vadc-sdam mode=%u find=%d apid=%u owner=%u matches=%u owned=%u\n",
           mode, rc, ctx->spmi.apid, ctx->spmi.write_owner, ctx->spmi.matches, ctx->spmi.owned_matches);
    if (rc != EldenAdcOk || !ctx->mapChannel(true)) {
        printf("ELDEN-BATT: vadc map failed rc=%d\n", rc);
        __atomic_store_n(&sm8750_adc_owner, 0u, __ATOMIC_RELEASE);
        return;
    }

    EldenBattAdcView view = {};
    rc = elden_batt_adc_inspect(&adc, &view);
    printf("ELDEN-BATT: vadc-view rc=%d hs=%02x req=%02x st=%02x eoc=%02x prev=%04x cfg=%02x,%02x,%02x,%02x,%02x,%02x,%02x\n",
           rc, view.handshake, view.request, view.status, view.eoc, view.previous_code,
           view.config[0], view.config[1], view.config[2], view.config[3], view.config[4], view.config[5], view.config[6]);
    if (rc != EldenAdcOk) {
        __atomic_store_n(&sm8750_adc_owner, 0u, __ATOMIC_RELEASE);
        return;
    }

    static const EldenBattAdcChannel kChVbat = {
        ELDEN_ADC_PMIH_SID, ELDEN_ADC_VBAT_AMUX, EldenAdcCalAbsolute,
        ELDEN_ADC_GEN4_DECIMATION, ELDEN_ADC_GEN4_SETTLE, ELDEN_ADC_GEN4_FULL_SCALE
    };
    static const EldenBattAdcChannel kChVph = {
        ELDEN_ADC_PMIH_SID, ELDEN_ADC_VPH_AMUX, EldenAdcCalAbsolute,
        ELDEN_ADC_GEN4_DECIMATION, ELDEN_ADC_GEN4_SETTLE, ELDEN_ADC_GEN4_FULL_SCALE
    };
    static const EldenBattAdcChannel kChPm8550Vph = {
        ELDEN_ADC_PM8550_SID, ELDEN_ADC_VPH_AMUX, EldenAdcCalAbsolute,
        ELDEN_ADC_GEN3_DECIMATION, ELDEN_ADC_GEN3_SETTLE, ELDEN_ADC_GEN3_FULL_SCALE
    };
    static const EldenBattAdcChannel kChBatt1Therm = {
        ELDEN_ADC_PMIH_SID, ELDEN_ADC_BATT1_THERM_AMUX, EldenAdcCalRatiometric,
        ELDEN_ADC_GEN4_DECIMATION, ELDEN_ADC_GEN4_SETTLE, ELDEN_ADC_GEN4_FULL_SCALE
    };
    static const EldenBattAdcChannel kChBatt2Therm = {
        ELDEN_ADC_PMIH_SID, ELDEN_ADC_BATT2_THERM_AMUX, EldenAdcCalRatiometric,
        ELDEN_ADC_GEN4_DECIMATION, ELDEN_ADC_GEN4_SETTLE, ELDEN_ADC_GEN4_FULL_SCALE
    };
    static const EldenBattAdcChannel kChUsb1Therm = {
        ELDEN_ADC_PMIH_SID, ELDEN_ADC_USB1_THERM_AMUX, EldenAdcCalRatiometric,
        ELDEN_ADC_GEN4_DECIMATION, ELDEN_ADC_GEN4_SETTLE, ELDEN_ADC_GEN4_FULL_SCALE
    };

    if (mode >= 2) (void)initBatteryService();

    unsigned cycle = 0;
    int filteredPct = -1;
    for (;;) {
        ++cycle;
        rc = elden_batt_adc_acquire(&adc);
        uint16_t rawVbat = 0, rawVph = 0, rawPmVph = 0, rawT1 = 0, rawT2 = 0, rawTusb = 0;
        int rcVbat = rc, rcVph = rc, rcPmVph = rc, rcT1 = rc, rcT2 = rc, rcTusb = rc;
        if (!rc) {
            rcVbat = elden_batt_adc_sample_raw(&adc, &kChVbat, &rawVbat);
            if (!rcVbat) rcVph = elden_batt_adc_sample_raw(&adc, &kChVph, &rawVph);
            if (!rcVph && cycle == 1) rcPmVph = elden_batt_adc_sample_raw(&adc, &kChPm8550Vph, &rawPmVph);
            if (!rcVph) rcT1 = elden_batt_adc_sample_raw(&adc, &kChBatt1Therm, &rawT1);
            if (!rcT1) rcT2 = elden_batt_adc_sample_raw(&adc, &kChBatt2Therm, &rawT2);
            if (!rcT2 && cycle == 1) rcTusb = elden_batt_adc_sample_raw(&adc, &kChUsb1Therm, &rawTusb);
        }
        int relRc = ctx->spmi.uncertain ? EldenAdcBusy : elden_batt_adc_release(&adc);

        int mvVbat = rcVbat == EldenAdcOk ? scaleVoltageAbs(rawVbat) : -1;
        int mvVph = rcVph == EldenAdcOk ? scaleVoltageAbs(rawVph) : -1;
        int mvPmVph = (cycle == 1 && rcPmVph == EldenAdcOk) ? scaleVoltageAbs(rawPmVph) : -1;
        int mcT1 = -99999, mcT2 = -99999, mcTusb = -99999;
        bool okT1 = (rcT1 == EldenAdcOk && elden_batt_therm_scale_mc(rawT1, rawT1 > 16384u ? ELDEN_ADC_GEN4_FULL_SCALE : ELDEN_ADC_GEN3_FULL_SCALE, &mcT1) == EldenAdcOk);
        bool okT2 = (rcT2 == EldenAdcOk && elden_batt_therm_scale_mc(rawT2, rawT2 > 16384u ? ELDEN_ADC_GEN4_FULL_SCALE : ELDEN_ADC_GEN3_FULL_SCALE, &mcT2) == EldenAdcOk);
        bool okTusb = (cycle == 1 && rcTusb == EldenAdcOk && elden_batt_therm_scale_mc(rawTusb, rawTusb > 16384u ? ELDEN_ADC_GEN4_FULL_SCALE : ELDEN_ADC_GEN3_FULL_SCALE, &mcTusb) == EldenAdcOk);

        /* On USB tethered boots VBUS is present; infer external power conservatively from SID 7 0x2954 (!suspended) & VPH >= VBAT. */
        uint8_t usbSusp = 0xff;
        bool okSusp = observeSid7Byte(EldenSpmiTargetDcUsb, 0x54u, &usbSusp, nullptr, nullptr);
        bool external = okSusp ? ((usbSusp & 1u) == 0u) : true;

        int tempCenti = 2500;
        if (okT1 && okT2) tempCenti = ((mcT1 > mcT2 ? mcT1 : mcT2) * 100) / 1024;
        else if (okT1) tempCenti = (mcT1 * 100) / 1024;
        else if (okT2) tempCenti = (mcT2 * 100) / 1024;

        bool validMv = (mvVbat >= 2800 && mvVbat <= 4600);
        int pct = validMv ? elden_batt_ocv_percent(mvVbat) : -1;
        if (pct >= 0) {
            if (filteredPct < 0) filteredPct = pct;
            else if (pct > filteredPct) filteredPct += (pct - filteredPct > 2) ? 1 : (pct - filteredPct);
            else if (pct < filteredPct) filteredPct -= (filteredPct - pct > 2) ? 1 : (filteredPct - pct);
        }

        if (cycle <= 3 || (cycle % 6) == 0 || rc != EldenAdcOk || relRc != EldenAdcOk) {
            printf("ELDEN-BATT: sample cyc=%u rc=%d/%d vbat=%04x(%dmV) vph=%04x(%dmV) pmvph=%04x(%dmV) t1=%04x(%d) t2=%04x(%d) tusb=%04x(%d) ext=%u(54=%02x) pct=%d\n",
                   cycle, rcVbat, relRc,
                   rawVbat, mvVbat, rawVph, mvVph, rawPmVph, mvPmVph,
                   rawT1, okT1 ? mcT1 : -999, rawT2, okT2 ? mcT2 : -999, rawTusb, okTusb ? mcTusb : -999,
                   external, usbSusp, filteredPct);
        }

        if (mode >= 2 && gBattery && validMv && filteredPct >= 0) {
            bool charging = external && filteredPct < 100;
            gBattery->publishPhaseA(filteredPct, mvVbat, tempCenti, external, charging, currentUpdateSec());
            elden_battery_stats[0] = 2;
            elden_battery_stats[1] = filteredPct;
            elden_battery_stats[2] = mvVbat;
            elden_battery_stats[3] = charging ? 500 : -400;
            elden_battery_stats[4] = tempCenti;
            elden_battery_stats[6] = (int32_t)cycle;
        }

        if (mode == 1 || adc.quarantined || ctx->spmi.uncertain || relRc != EldenAdcOk) {
            printf("ELDEN-BATT: stop mode=%u quarantine=%u uncertain=%u rel=%d\n",
                   mode, adc.quarantined, ctx->spmi.uncertain, relRc);
            break;
        }
        IOSleep(5000);
    }

    if (!ctx->spmi.uncertain && !adc.quarantined) {
        __atomic_store_n(&sm8750_adc_owner, 0u, __ATOMIC_RELEASE);
    } else {
        /* Keep mappings retained until reset if SPMI completion was uncertain. */
        for (auto &reg : ctx->regions) reg.mapping = nullptr;
    }
}

/* ---------------- Phase B: Read-only ADSP + PMIC-GLINK dual-cell FG1/FG2 ---------------- */

struct PmicMsg {
    uint32_t epoch;
    uint32_t size;
    uint8_t bytes[SHENG_ADSP_MAX_MESSAGE];
};

IOLock *gPmicLock = nullptr;
PmicMsg gPmicInbox[8];
unsigned gPmicHead = 0, gPmicUsed = 0;
volatile uint32_t gPmicUp = 0, gPmicEpoch = 0, gPmicOverflow = 0;
volatile uint32_t gPmicForceSample = 0, gPmicForcePrint = 0;
ShengAdspChannel *gPmicCh = nullptr;
char gBattDiagLine[256];

uint64_t absMs(uint64_t t)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(t, &ns);
    return ns / 1000000ull;
}

void pmicStateCb(void *, int up)
{
    const uint32_t v = (up != 0) ? 1u : 0u;
    IOLockLock(gPmicLock);
    if (__atomic_exchange_n(&gPmicUp, v, __ATOMIC_ACQ_REL) != v)
        __atomic_add_fetch(&gPmicEpoch, 1u, __ATOMIC_RELEASE);
    IOLockUnlock(gPmicLock);
    thread_wakeup((event_t)&gPmicEpoch);
}

void pmicRecvCb(void *, const uint8_t *data, uint32_t size)
{
    IOLockLock(gPmicLock);
    if (size > SHENG_ADSP_MAX_MESSAGE || gPmicUsed == 8u) {
        __atomic_store_n(&gPmicOverflow, 1u, __ATOMIC_RELEASE);
    } else {
        PmicMsg &m = gPmicInbox[(gPmicHead + gPmicUsed) % 8u];
        m.epoch = __atomic_load_n(&gPmicEpoch, __ATOMIC_ACQUIRE);
        m.size = size;
        memcpy(m.bytes, data, size);
        ++gPmicUsed;
    }
    IOLockUnlock(gPmicLock);
    thread_wakeup((event_t)&gPmicEpoch);
}

void runPmicBatteryWorker(unsigned mode)
{
    for (unsigned i = 0; i < 120 && __atomic_load_n(&native_owner_data_status, __ATOMIC_ACQUIRE) != 0; ++i)
        IOSleep(250);
    IOSleep(1000);

    if (elden_adsp_start(mode == 4u ? 1u : 2u) != 0) {
        printf("ELDEN-BATT-FG: elden_adsp_start failed\n");
        return;
    }
    if (mode == 4u) return;
    elden_sensors_phase1_start();

    gPmicLock = IOLockAlloc();
    if (!gPmicLock) return;
    (void)initBatteryService(true);

    static const ShengAdspClient kClient = { pmicStateCb, pmicRecvCb };
    for (unsigned i = 0; i < 120 && !gPmicCh; ++i) {
        gPmicCh = sheng_adsp_channel("PMIC_RTR_ADSP_APPS", 1024u, 4u, 0, &kClient, nullptr);
        if (!gPmicCh) IOSleep(100);
    }
    if (!gPmicCh) {
        printf("ELDEN-BATT-FG: failed to register PMIC_RTR_ADSP_APPS\n");
        return;
    }

    static const EldenBatteryContract kContract = { 1u, -1, 10000u };
    EldenBatteryGate gate = {};
    elden_battery_gate_reset(&gate);

    EldenChargePoll poll = {};
    elden_charge_poll_init(&poll, true);
    EldenChargeNotify notify = {};
    elden_charge_notify_init(&notify);

    uint32_t seenEpoch = 0;
    uint64_t queryDeadline = 0, notifyDeadline = 0, nextRefresh = 0, cycleStart = 0;
    bool notifyReported = false;
    bool lastScrOff = false;

    for (;;) {
        IOLockLock(gPmicLock);
        const uint32_t epoch = __atomic_load_n(&gPmicEpoch, __ATOMIC_ACQUIRE);
        const bool nowUp = __atomic_load_n(&gPmicUp, __ATOMIC_ACQUIRE) != 0;
        if (epoch != seenEpoch) {
            gPmicHead = gPmicUsed = 0;
            __atomic_store_n(&gPmicOverflow, 0u, __ATOMIC_RELEASE);
            elden_charge_poll_link(&poll, false);
            elden_charge_poll_link(&poll, nowUp);
            elden_charge_notify_link(&notify, false);
            elden_charge_notify_link(&notify, nowUp);
            elden_battery_gate_reset(&gate);
            seenEpoch = epoch;
            queryDeadline = notifyDeadline = nextRefresh = cycleStart = 0;
            notifyReported = false;
            if (!nowUp && gBattery) gBattery->markUnavailable(poll.epoch, EldenBatteryStale);
            printf("ELDEN-BATT-FG: pmic link up=%u epoch=%u\n", (unsigned)nowUp, epoch);
        }
        IOLockUnlock(gPmicLock);

        /* Drain incoming PMIC-GLINK replies / notifications. */
        for (;;) {
            PmicMsg msg;
            bool have = false;
            IOLockLock(gPmicLock);
            if (gPmicUsed) {
                msg = gPmicInbox[gPmicHead];
                gPmicHead = (gPmicHead + 1u) % 8u;
                --gPmicUsed;
                have = true;
            }
            IOLockUnlock(gPmicLock);
            if (!have) break;
            if (msg.epoch != seenEpoch) continue;

            if (notify.pending) {
                int nrc = elden_charge_notify_receive(&notify, msg.bytes, msg.size);
                if (nrc != 0) {
                    notifyDeadline = 0;
                    if (!notifyReported) {
                        notifyReported = true;
                        printf("ELDEN-BATT-FG: notify reg=%u quar=%u bytes=%u type=%u\n",
                               (unsigned)notify.registered, (unsigned)notify.quarantined,
                               notify.reply_bytes, notify.reply_type);
                    }
                    continue;
                }
            }

            int prc = elden_charge_poll_receive(&poll, msg.bytes, msg.size);
            if (prc == EldenChargePollAnswer) {
                queryDeadline = 0;
            } else if (prc == EldenChargePollNotified) {
                if (poll.active && !cycleStart) cycleStart = mach_absolute_time();
            } else if (prc == EldenChargePollCycle) {
                queryDeadline = 0;
                const uint64_t now = mach_absolute_time();
                const uint64_t ageMs = (cycleStart && now >= cycleStart) ? absMs(now - cycleStart) : 0ull;
                cycleStart = poll.active ? now : 0ull;

                EldenBatterySnapshot snap = {};
                int grc = elden_battery_gate_update(&gate, &poll.committed, &kContract, ageMs, &snap);
                if (grc == 0) {
                    if (gBattery) gBattery->publishPhaseB(snap, poll.committed, ageMs, currentUpdateSec());
                    elden_battery_stats[0] = 2;
                    elden_battery_stats[1] = snap.percent;
                    elden_battery_stats[2] = snap.voltage_mv;
                    elden_battery_stats[3] = snap.current_ma;
                    elden_battery_stats[4] = snap.temperature_centi_c;
                    elden_battery_stats[5] = (int32_t)snap.epoch;
                    elden_battery_stats[6] = (int32_t)snap.cycle;
                } else {
                    elden_battery_stats[7] = grc;
                }

                const EldenChargeRawSnapshot &r = poll.committed;
                const uint32_t usbOnline = r.value[EldenChargeUsbOnline].raw ? 1u : 0u;
                /* Only publish VBUS state once battery gate is settled (grc == 0) so early boot USB-PD
                 * re-negotiation transients during gate=-6 never prematurely park the boot USB console. */
                if (grc == 0) {
                    __atomic_store_n(&elden_usb_vbus_state, usbOnline ? 2u : 1u, __ATOMIC_RELEASE);
                }
                {
                    char diagTmp[256];
                    snprintf(diagTmp, sizeof(diagTmp),
                             "cyc=%u gate=%d age=%llums soc=%d%% mv=%d ma=%d temp=%d ext=%u chg=%u cycCnt=%d rem=%d/%d/%d "
                             "fg1=(%u%%,%umV,%dmA,%d) fg2=(%u%%,%umV,%dmA,%d) usb=(on=%u,%umV,%dmA,susp=%u,en=%u)",
                             poll.cycles, grc, (unsigned long long)ageMs,
                             grc == 0 ? snap.percent : (int)(r.value[EldenChargeCapacity].raw / 100u),
                             grc == 0 ? snap.voltage_mv : (int)(r.value[EldenChargeVoltage].raw / 1000u),
                             grc == 0 ? snap.current_ma : (int)(-r.value[EldenChargeCurrent].signed_value / 1000),
                             grc == 0 ? snap.temperature_centi_c : (int)r.value[EldenChargeTemperature].signed_value,
                             grc == 0 ? (unsigned)snap.external : usbOnline,
                             grc == 0 ? (unsigned)snap.charging : 0u,
                             grc == 0 ? snap.cycles : (int)r.value[EldenChargeCycles].raw,
                             grc == 0 ? snap.remaining_mah : -1,
                             grc == 0 ? snap.full_mah : -1,
                             grc == 0 ? snap.design_mah : -1,
                             r.value[EldenChargeFg1Soc].raw,
                             r.value[EldenChargeFg1Voltage].raw / 1000u,
                             (int)r.value[EldenChargeFg1Current].signed_value,
                             (int)r.value[EldenChargeFg1Temperature].signed_value,
                             r.value[EldenChargeFg2Soc].raw,
                             r.value[EldenChargeFg2Voltage].raw / 1000u,
                             (int)r.value[EldenChargeFg2Current].signed_value,
                             (int)r.value[EldenChargeFg2Temperature].signed_value,
                             usbOnline,
                             r.value[EldenChargeUsbVoltage].raw / 1000u,
                             (int)r.value[EldenChargeUsbCurrent].signed_value / 1000,
                             r.value[EldenChargeInputSuspended].raw,
                             r.value[EldenChargeEnabled].raw);
                    IOLockLock(gPmicLock);
                    strlcpy(gBattDiagLine, diagTmp, sizeof(gBattDiagLine));
                    IOLockUnlock(gPmicLock);
                }

                const bool forcedPrint = (__atomic_exchange_n(&gPmicForcePrint, 0u, __ATOMIC_ACQ_REL) != 0u);
                if (forcedPrint || poll.cycles <= 3u || (poll.cycles % 6u) == 0u || grc != 0) {
                    printf("ELDEN-BATT-FG: cyc=%u gate=%d age=%llums soc=%d%% mv=%d ma=%d temp=%d ext=%u chg=%u cycCnt=%d rem=%d/%d/%d "
                           "fg1=(%u%%,%umV,%dmA,%d) fg2=(%u%%,%umV,%dmA,%d) usb=(on=%u,%umV,%dmA,susp=%u,en=%u)\n",
                           poll.cycles, grc, (unsigned long long)ageMs,
                           grc == 0 ? snap.percent : (int)(r.value[EldenChargeCapacity].raw / 100u),
                           grc == 0 ? snap.voltage_mv : (int)(r.value[EldenChargeVoltage].raw / 1000u),
                           grc == 0 ? snap.current_ma : (int)(-r.value[EldenChargeCurrent].signed_value / 1000),
                           grc == 0 ? snap.temperature_centi_c : (int)r.value[EldenChargeTemperature].signed_value,
                           grc == 0 ? (unsigned)snap.external : r.value[EldenChargeUsbOnline].raw,
                           grc == 0 ? (unsigned)snap.charging : 0u,
                           grc == 0 ? snap.cycles : (int)r.value[EldenChargeCycles].raw,
                           grc == 0 ? snap.remaining_mah : -1,
                           grc == 0 ? snap.full_mah : -1,
                           grc == 0 ? snap.design_mah : -1,
                           r.value[EldenChargeFg1Soc].raw,
                           r.value[EldenChargeFg1Voltage].raw / 1000u,
                           (int)r.value[EldenChargeFg1Current].signed_value,
                           (int)r.value[EldenChargeFg1Temperature].signed_value,
                           r.value[EldenChargeFg2Soc].raw,
                           r.value[EldenChargeFg2Voltage].raw / 1000u,
                           (int)r.value[EldenChargeFg2Current].signed_value,
                           (int)r.value[EldenChargeFg2Temperature].signed_value,
                           r.value[EldenChargeUsbOnline].raw,
                           r.value[EldenChargeUsbVoltage].raw / 1000u,
                           (int)r.value[EldenChargeUsbCurrent].signed_value / 1000,
                           r.value[EldenChargeInputSuspended].raw,
                           r.value[EldenChargeEnabled].raw);
                }
                /* Fast 500ms while settling; 5s screen-on; 30s screen-off (async PMIC notify still wakes immediately). */
                const uint32_t refreshMs = elden_charge_refresh_interval_ms(
                    grc == EldenBatterySettling, adreno830_screen_off() != 0u);
                clock_interval_to_deadline(refreshMs, kMillisecondScale, &nextRefresh);
            } else if (prc == EldenChargePollStopped) {
                queryDeadline = 0;
                printf("ELDEN-BATT-FG: poll stopped/quarantined field=%d errs=%u to=%u\n",
                       poll.failed_field, poll.errors, poll.timeouts);
            }
        }

        const uint64_t now = mach_absolute_time();
        const bool scrOff = (adreno830_screen_off() != 0u);
        if (__atomic_exchange_n(&gPmicForceSample, 0u, __ATOMIC_ACQ_REL) != 0u) {
            __atomic_store_n(&gPmicForcePrint, 1u, __ATOMIC_RELEASE);
            nextRefresh = now;
        }
        if (!scrOff && lastScrOff && nextRefresh) {
            /* Screen just woke: refresh promptly instead of waiting out the 30s screen-off interval. */
            nextRefresh = now;
        }
        lastScrOff = scrOff;
        if (notify.pending && notifyDeadline && now >= notifyDeadline) {
            elden_charge_notify_timeout(&notify);
            notifyDeadline = 0;
            printf("ELDEN-BATT-FG: notify timeout\n");
        }
        if (poll.pending && queryDeadline && now >= queryDeadline) {
            elden_charge_poll_timeout(&poll);
            queryDeadline = 0;
            printf("ELDEN-BATT-FG: query timeout field=%d\n", poll.failed_field);
        }
        if (nowUp && !poll.active && !poll.quarantined && nextRefresh && now >= nextRefresh) {
            elden_charge_poll_refresh(&poll);
            cycleStart = now;
            nextRefresh = 0;
        }

        /* Issue at most one outbound read-only request at a time. */
        if (nowUp && !notify.pending && !notify.registered && !notify.quarantined) {
            uint8_t req[28];
            int len = elden_charge_notify_next(&notify, req);
            if (len == 28) {
                if (sheng_adsp_send_epoch(gPmicCh, seenEpoch, req, (uint32_t)len) == 0)
                    clock_interval_to_deadline(2000u, kMillisecondScale, &notifyDeadline);
                else
                    elden_charge_notify_unsent(&notify);
            }
        } else if (nowUp && poll.active && !poll.pending && !poll.quarantined) {
            uint8_t req[24];
            int len = elden_charge_poll_next(&poll, req);
            if (len == 24) {
                if (!cycleStart) cycleStart = now;
                if (sheng_adsp_send_epoch(gPmicCh, seenEpoch, req, (uint32_t)len) == 0)
                    clock_interval_to_deadline(2000u, kMillisecondScale, &queryDeadline);
                else
                    elden_charge_poll_unsent(&poll);
            }
        }

        /* Wait for next message, link event, timeout, or refresh. */
        uint32_t waitMs = 1000u;
        uint64_t target = 0;
        if (notifyDeadline && (!target || notifyDeadline < target)) target = notifyDeadline;
        if (queryDeadline && (!target || queryDeadline < target)) target = queryDeadline;
        if (nextRefresh && (!target || nextRefresh < target)) target = nextRefresh;
        if (target) {
            const uint64_t cur = mach_absolute_time();
            if (cur >= target) waitMs = 1u;
            else {
                uint64_t diffMs = absMs(target - cur) + 1ull;
                const uint64_t capMs = scrOff ? 15000ull : 5000ull;
                waitMs = diffMs > capMs ? (uint32_t)capMs : (uint32_t)diffMs;
            }
        }
        IOLockLock(gPmicLock);
        const bool wakeupNow = (gPmicUsed != 0) || (__atomic_load_n(&gPmicEpoch, __ATOMIC_ACQUIRE) != seenEpoch) ||
                               (__atomic_load_n(&gPmicForceSample, __ATOMIC_ACQUIRE) != 0u);
        if (!wakeupNow) assert_wait_timeout((event_t)&gPmicEpoch, THREAD_UNINT, waitMs, kMillisecondScale);
        IOLockUnlock(gPmicLock);
        if (!wakeupNow) thread_block(THREAD_CONTINUE_NULL);
    }
}

void workerEntry(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "elden-battery");
    elden_bind_ncc0(3);
    const unsigned mode = (unsigned)(uintptr_t)arg;
    if (mode >= 3u) runPmicBatteryWorker(mode);
    else runBatteryWorker(mode);
    thread_terminate(current_thread());
}

} // namespace

extern "C" int elden_battery_format_diag(char *out, size_t cap)
{
    if (!out || cap < 2u) return 0;
    if (!gPmicLock) {
        return (int)snprintf(out, cap, "unavailable");
    }
    IOLockLock(gPmicLock);
    const size_t n = strlcpy(out, gBattDiagLine[0] ? gBattDiagLine : "pending", cap);
    IOLockUnlock(gPmicLock);
    return (int)(n < cap ? n : cap - 1u);
}

extern "C" void elden_battery_command(const char *)
{
    if (!gPmicLock || !__atomic_load_n(&gPmicUp, __ATOMIC_ACQUIRE)) {
        printf("ELDEN-BATT-FG: not ready (up=%u)\n", __atomic_load_n(&gPmicUp, __ATOMIC_ACQUIRE));
        return;
    }
    __atomic_store_n(&gPmicForceSample, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gPmicEpoch);
}

extern "C" void elden_battery_probe(void)
{
    unsigned mode = 0;
    if (!PE_parse_boot_argn("batt", &mode, sizeof(mode)) || mode == 0 || mode > 4) return;
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0) return;
    thread_t t = nullptr;
    if (kernel_thread_start(workerEntry, (void *)(uintptr_t)mode, &t) == KERN_SUCCESS)
        thread_deallocate(t);
    else
        printf("ELDEN-BATT: failed to start worker thread\n");
}

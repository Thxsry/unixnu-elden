// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native AppleARMBacklight-conforming brightness service for Elden TB322FC (AW99706 via EldenLcd24B156).
// Uses arm64e PAC-safe getMetaClass() impersonation of AppleARMPlatform's AppleARMBacklight class
// (never copies a signed vtable) and backboardd's NativeSandboxGrantProcess property grant.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <stdint.h>

extern "C" void elden_lcd_24b156_request_level(uint32_t level);

namespace {
constexpr uint32_t kMinNits = 2u;
constexpr uint32_t kMidNits = 140u;
constexpr uint32_t kMaxNits = 600u;
constexpr uint32_t kMaxLevel = 4095u;
constexpr uint32_t kMinLitLevel = 16u;

static const OSMetaClass *gAppleClass = nullptr;
static volatile uint32_t gImpersonating = 0;
static volatile uint32_t gSetCalls = 0;
static volatile uint32_t gUnknownCalls = 0;
static volatile uint32_t gLastGoal = 0;
static volatile uint32_t gSetSeq = 0;
static volatile uint32_t gEpochUnknownBudget = 4;
static volatile uint32_t gEpochNitsBudget = 2;
static IOLock *gPublishLock = nullptr;

static uint32_t levelForNits(int32_t fixed)
{
    if (fixed <= 0)
        return 0u;
    const uint64_t scale = static_cast<uint64_t>(kMaxNits) << 16;
    const uint64_t scaled = (static_cast<uint64_t>(static_cast<uint32_t>(fixed)) * kMaxLevel + scale / 2u) / scale;
    if (scaled < kMinLitLevel)
        return kMinLitLevel;
    if (scaled > kMaxLevel)
        return kMaxLevel;
    return static_cast<uint32_t>(scaled);
}

static uint32_t levelForMilliNits(int32_t milliNits)
{
    if (milliNits <= 0)
        return 0u;
    const uint64_t scale = static_cast<uint64_t>(kMaxNits) * 1000ULL;
    const uint64_t scaled = (static_cast<uint64_t>(static_cast<uint32_t>(milliNits)) * kMaxLevel + scale / 2u) / scale;
    if (scaled < kMinLitLevel)
        return kMinLitLevel;
    if (scaled > kMaxLevel)
        return kMaxLevel;
    return static_cast<uint32_t>(scaled);
}
} // namespace

class EldenBacklightService : public IOService {
    OSDeclareDefaultStructors(EldenBacklightService)

    void publishLevel(uint32_t value)
    {
        if (value > kMaxLevel)
            value = kMaxLevel;
        OSDictionary *brightness = OSDictionary::withCapacity(3);
        OSDictionary *milliNits = OSDictionary::withCapacity(3);
        OSDictionary *parameters = OSDictionary::withCapacity(2);
        OSNumber *min = OSNumber::withNumber(0ULL, 32);
        OSNumber *max = OSNumber::withNumber(static_cast<uint64_t>(kMaxLevel), 32);
        OSNumber *current = OSNumber::withNumber(static_cast<uint64_t>(value), 32);
        OSNumber *minMilli = OSNumber::withNumber(static_cast<uint64_t>(kMinNits) * 1000ULL, 32);
        OSNumber *maxMilli = OSNumber::withNumber(static_cast<uint64_t>(kMaxNits) * 1000ULL, 32);
        OSNumber *currentMilli = OSNumber::withNumber(static_cast<uint64_t>(value) * kMaxNits * 1000ULL / kMaxLevel, 32);
        const uint64_t nitsFixed = (static_cast<uint64_t>(value) * (static_cast<uint64_t>(kMaxNits) << 16) + kMaxLevel / 2u) / kMaxLevel;
        setProperty("brightness-nits", nitsFixed, 32);
        if (brightness && milliNits && parameters && min && max && current && minMilli && maxMilli && currentMilli) {
            brightness->setObject("min", min);
            brightness->setObject("max", max);
            brightness->setObject("value", current);
            milliNits->setObject("min", minMilli);
            milliNits->setObject("max", maxMilli);
            milliNits->setObject("value", currentMilli);
            parameters->setObject("brightness", brightness);
            parameters->setObject("BrightnessMilliNits", milliNits);
            setProperty("IODisplayParameters", parameters);
        }
        OSSafeReleaseNULL(min);
        OSSafeReleaseNULL(max);
        OSSafeReleaseNULL(current);
        OSSafeReleaseNULL(minMilli);
        OSSafeReleaseNULL(maxMilli);
        OSSafeReleaseNULL(currentMilli);
        OSSafeReleaseNULL(brightness);
        OSSafeReleaseNULL(milliNits);
        OSSafeReleaseNULL(parameters);
    }

    void publishCalibration()
    {
        const int32_t table[5] = {
            static_cast<int32_t>(kMinNits << 16),
            static_cast<int32_t>(35u << 16),
            static_cast<int32_t>(kMidNits << 16),
            static_cast<int32_t>(320u << 16),
            static_cast<int32_t>(kMaxNits << 16),
        };
        if (OSData *marketing = OSData::withBytes(table, sizeof(table))) {
            setProperty("backlight-marketing-table", marketing);
            marketing->release();
        }
        // BCAppleBacklightBrtControl::initWithService: converts LmidProduct / LminProduct OSNumber
        // via `scvtf s0, w0, #0x10` (16.16 fixed-point nits) and rejects values < 1.0!
        const int32_t lmaxFixed = static_cast<int32_t>(kMaxNits << 16);
        if (OSData *lmax = OSData::withBytes(&lmaxFixed, sizeof(lmaxFixed))) {
            setProperty("LmaxProduct", lmax);
            lmax->release();
        }
        setProperty("LmidProduct", static_cast<uint64_t>(kMidNits) << 16, 32);
        setProperty("LminProduct", static_cast<uint64_t>(kMinNits) << 16, 32);
        const uint8_t forceBrt = 1u;
        if (OSData *force = OSData::withBytes(&forceBrt, sizeof(forceBrt))) {
            setProperty("force-brightness-control", force);
            force->release();
        }
        OSDictionary *cal = OSDictionary::withCapacity(6);
        if (!cal)
            return;
        const struct {
            const char *key;
            uint32_t nits;
        } fields[] = {
            {"lMinProduct", kMinNits},
            {"lMidProduct", kMidNits},
            {"lMaxProduct", kMaxNits},
            {"lMinPanel", kMinNits},
            {"lMidPanel", kMidNits},
            {"lMaxPanel", kMaxNits},
        };
        for (const auto &f : fields) {
            if (OSNumber *num = OSNumber::withNumber(static_cast<uint64_t>(f.nits) << 16, 32)) {
                cal->setObject(f.key, num);
                num->release();
            }
        }
        setProperty("backlight-calibration-parameters", cal);
        cal->release();
    }

public:
    bool publishInitial(uint16_t initialLevel)
    {
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        if (!gAppleClass) {
            IOLog("ELDEN_LCD backlight: AppleARMBacklight metaclass missing; skipping publish\n");
            return false;
        }
        // Only publish backlight-control=true once IOObjectConformsTo("AppleARMBacklight") holds
        // so CoreBrightness starts com.apple.libEDR.Notification before IOMFBServer queries it.
        __atomic_store_n(&gImpersonating, 1u, __ATOMIC_RELEASE);
        setName("backlight");
        setProperty("NativeSandboxGrantProcess", "backboardd");
        setProperty("backlight-control", true);
        publishCalibration();
        __atomic_store_n(&gLastGoal, initialLevel, __ATOMIC_RELEASE);
        publishLevel(initialLevel);
        registerService(kIOServiceSynchronous);
        const bool conforms = metaCast("AppleARMBacklight") != nullptr;
        const bool isSvc = OSDynamicCast(IOService, this) != nullptr;
        uint32_t propMatches = 0, selfFound = 0, clsMatches = 0;
        if (const OSSymbol *k = OSSymbol::withCString("backlight-control")) {
            if (OSDictionary *pm = IOService::propertyMatching(k, kOSBooleanTrue)) {
                if (OSIterator *it = IOService::getMatchingServices(pm)) {
                    while (OSObject *o = it->getNextObject()) {
                        ++propMatches;
                        if (o == this)
                            selfFound = 1;
                    }
                    it->release();
                }
                pm->release();
            }
            k->release();
        }
        if (OSDictionary *cm = IOService::serviceMatching("AppleARMBacklight")) {
            if (OSIterator *it = IOService::getMatchingServices(cm)) {
                while (it->getNextObject())
                    ++clsMatches;
                it->release();
            }
            cm->release();
        }
        IOLog("ELDEN_LCD backlight: published as AppleARMBacklight conforms=%u isSvc=%u force=1 propMatch=%u(self=%u) clsMatch=%u level=%u/%u nits=%u..%u\n",
              unsigned(conforms), unsigned(isSvc), propMatches, selfFound, clsMatches,
              unsigned(initialLevel), unsigned(kMaxLevel), unsigned(kMinNits), unsigned(kMaxNits));
        return true;
    }

    IOReturn setProperties(OSObject *properties) override
    {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict)
            return kIOReturnBadArgument;

        // Persist all incoming properties (DisplayBrightness, DisplayBrightnessSliderPosition,
        // DisplayBrightnessNitsNVRAM, brightness-nits-cap, CompensationTweak, etc.) into the IORegistry
        // so BCAppleBacklightBrtControl::copyProperty:error: (IORegistryEntryCreateCFProperty) reads back
        // the exact values written by CoreBrightness / Control Center instead of nil -> 0.0!
        if (OSCollectionIterator *it = OSCollectionIterator::withCollection(dict)) {
            while (const OSSymbol *sym = OSDynamicCast(OSSymbol, it->getNextObject())) {
                if (OSObject *val = dict->getObject(sym)) {
                    setProperty(sym, val);
                }
            }
            it->release();
        }

        uint32_t goal = 0;
        const char *kind = nullptr;
        int32_t raw = 0;
        if (OSNumber *mn = OSDynamicCast(OSNumber, dict->getObject("BrightnessMilliNits"))) {
            raw = static_cast<int32_t>(mn->unsigned32BitValue());
            goal = levelForMilliNits(raw);
            kind = "milliNits";
        } else if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
            raw = static_cast<int32_t>(nits->unsigned32BitValue());
            goal = levelForNits(raw);
            kind = "nits";
        } else if (OSNumber *brt = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
            raw = static_cast<int32_t>(brt->unsigned32BitValue());
            goal = raw < 0 ? 0u : (static_cast<uint32_t>(raw) > kMaxLevel ? kMaxLevel : static_cast<uint32_t>(raw));
            kind = "raw";
        // Never hide post-lock/post-wake non-nits updates (DisplayBrightness, DisplayBrightnessSliderPosition, etc.):
        // reset a fresh 32-entry telemetry window on wake/zero transitions while keeping steady-state logs quiet.
        } else {
            const uint32_t u = __atomic_fetch_add(&gUnknownCalls, 1u, __ATOMIC_RELAXED) + 1u;
            uint32_t budget = __atomic_load_n(&gEpochUnknownBudget, __ATOMIC_RELAXED);
            bool shouldLog = false;
            while (budget > 0u) {
                if (__atomic_compare_exchange_n(&gEpochUnknownBudget, &budget, budget - 1u, false,
                                                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                    shouldLog = true;
                    break;
                }
            }
            if (shouldLog) {
                const OSSymbol *k0 = nullptr;
                if (OSCollectionIterator *it = OSCollectionIterator::withCollection(dict)) {
                    k0 = OSDynamicCast(OSSymbol, it->getNextObject());
                    it->release();
                }
                OSObject *v0 = k0 ? dict->getObject(k0) : nullptr;
                const char *vtype = v0 ? v0->getMetaClass()->getClassName() : "null";
                if (OSNumber *num = OSDynamicCast(OSNumber, v0)) {
                    IOLog("ELDEN_LCD setProperties stored #%u count=%u key0=%s type=%s val=0x%llx\n",
                          u, dict->getCount(), k0 ? k0->getCStringNoCopy() : "(none)",
                          vtype, static_cast<unsigned long long>(num->unsigned64BitValue()));
                } else if (OSDictionary *sub = OSDynamicCast(OSDictionary, v0)) {
                    OSNumber *sbrt = OSDynamicCast(OSNumber, sub->getObject("Brightness"));
                    OSNumber *snits = OSDynamicCast(OSNumber, sub->getObject("Nits"));
                    IOLog("ELDEN_LCD setProperties stored #%u count=%u key0=%s type=%s sub=%u brt=0x%llx nits=0x%llx\n",
                          u, dict->getCount(), k0 ? k0->getCStringNoCopy() : "(none)",
                          vtype, sub->getCount(),
                          sbrt ? static_cast<unsigned long long>(sbrt->unsigned64BitValue()) : 0ULL,
                          snits ? static_cast<unsigned long long>(snits->unsigned64BitValue()) : 0ULL);
                } else {
                    IOLog("ELDEN_LCD setProperties stored #%u count=%u key0=%s type=%s\n",
                          u, dict->getCount(), k0 ? k0->getCStringNoCopy() : "(none)", vtype);
                }
            }
            return kIOReturnSuccess;
        }

        const uint32_t n = __atomic_fetch_add(&gSetCalls, 1u, __ATOMIC_RELAXED) + 1u;
        const uint32_t prevGoal = __atomic_exchange_n(&gLastGoal, goal, __ATOMIC_ACQ_REL);
        if (goal == prevGoal && goal != 0u) {
            return kIOReturnSuccess;
        }
        __atomic_fetch_add(&gSetSeq, 1u, __ATOMIC_RELEASE);
        if (goal == 0u) {
            __atomic_store_n(&gEpochUnknownBudget, 4u, __ATOMIC_RELAXED);
            __atomic_store_n(&gEpochNitsBudget, 2u, __ATOMIC_RELAXED);
        }
        uint32_t nitsBudget = __atomic_load_n(&gEpochNitsBudget, __ATOMIC_RELAXED);
        bool logNits = false;
        while (nitsBudget > 0u) {
            if (__atomic_compare_exchange_n(&gEpochNitsBudget, &nitsBudget, nitsBudget - 1u, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                logNits = true;
                break;
            }
        }
        if (logNits || goal == 0u || (prevGoal == 0u && goal != 0u) || (n % 200u) == 0u) {
            IOLog("ELDEN_LCD setProperties #%u kind=%s raw=%d -> level=%u (prev=%u)\n",
                  n, kind, raw, goal, prevGoal);
        }
        // Never block backboardd's brightness thread on I2C: hand off to EldenLcd24B156's worker.
        elden_lcd_24b156_request_level(goal);
        if (gPublishLock) IOLockLock(gPublishLock);
        publishLevel(goal);
        if (gPublishLock) IOLockUnlock(gPublishLock);
        return kIOReturnSuccess;
    }

    void syncHardwareLevel(uint32_t level, uint32_t expectedSeq)
    {
        if (gPublishLock) IOLockLock(gPublishLock);
        const bool current = (__atomic_load_n(&gSetSeq, __ATOMIC_ACQUIRE) == expectedSeq);
        if (current) {
            __atomic_store_n(&gLastGoal, level, __ATOMIC_RELEASE);
            publishLevel(level);
        }
        if (gPublishLock) IOLockUnlock(gPublishLock);
        __atomic_store_n(&gEpochUnknownBudget, 4u, __ATOMIC_RELAXED);
        __atomic_store_n(&gEpochNitsBudget, 16u, __ATOMIC_RELAXED);
        IOLog("ELDEN_LCD backlight: sync readback level=%u applied=%u\n", level, unsigned(current));
    }
};

// Manual metaclass wiring so getMetaClass() answers AppleARMBacklight on arm64e PAC without vtable copying.
EldenBacklightService::MetaClass EldenBacklightService::gMetaClass;
const OSMetaClass *const EldenBacklightService::metaClass = &EldenBacklightService::gMetaClass;
const OSMetaClass *const EldenBacklightService::superClass = &IOService::gMetaClass;
EldenBacklightService::EldenBacklightService(const OSMetaClass *meta) : IOService(meta) {}
EldenBacklightService::~EldenBacklightService() {}
const OSMetaClass *EldenBacklightService::getMetaClass() const
{
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(EldenBacklightService, IOService, )
OSDefineDefaultStructors(EldenBacklightService, IOService)

static EldenBacklightService *gPublishedService = nullptr;

extern "C" bool elden_backlight_service_publish(uint16_t initialLevel)
{
    if (__atomic_load_n(&gPublishedService, __ATOMIC_ACQUIRE))
        return true;
    IOPlatformExpert *platform = IOService::getPlatform();
    if (!platform)
        return false;
    EldenBacklightService *svc = OSTypeAlloc(EldenBacklightService);
    if (!svc)
        return false;
    if (!svc->init() || !svc->attach(platform) || !svc->start(platform)) {
        svc->detach(platform);
        svc->release();
        return false;
    }
    if (!gPublishLock)
        gPublishLock = IOLockAlloc();
    if (!svc->publishInitial(initialLevel)) {
        svc->detach(platform);
        svc->release();
        return false;
    }
    __atomic_store_n(&gPublishedService, svc, __ATOMIC_RELEASE);
    svc->release();
    return true;
}

extern "C" void elden_backlight_service_sync_level(uint16_t level)
{
    const uint32_t seq = __atomic_load_n(&gSetSeq, __ATOMIC_ACQUIRE);
    EldenBacklightService *svc = __atomic_load_n(&gPublishedService, __ATOMIC_ACQUIRE);
    if (!svc || level == 0u)
        return;
    svc->syncHardwareLevel(level, seq);
}

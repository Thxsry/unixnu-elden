/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Owned IOHIDEventService subclasses for TB322FC Accelerometer (0xFF00/0x0003), Gyroscope (0xFF00/0x0009),
 * Ambient Light (0xFF00/0x0004), Hall / Smart Cover (0xFF00/0x0029 + 0x000B), Magnetometer / Compass
 * (0xFF00/0x000A), and gated Proximity (0xFF00/0x0008) on iPadOS 27.2.1 (24B156).
 *
 * ABI: fixture hid-event-service-24B156.json (219 slots, instance size 0xc8), audited at build time.
 * Overrides setProperties(OSObject *) (slot 44) for ReportInterval updates (Accel/Gyro/ALS/Mag) and
 * copyEvent(...) (slot 201) on EldenAlsService (type 12), EldenHallService (type 3, 0xFF09/0x0001),
 * and EldenProximityService (type 14).
 * Zero floating-point instructions; dispatches IOHIDEvents on dedicated IOWorkLoops. */

#include <IOKit/hid/IOHIDEventService.h>
#include <IOKit/hid/IOHIDEvent.h>
#include "EldenSensorService.h"
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOLib.h>
#include <kern/locks.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_time.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void elden_sensor_service_static_init(void) __asm__("__GLOBAL__sub_I_EldenSensorService.cpp");

static_assert(sizeof(IOHIDEventService) == 0xc8, "original IOHIDEventService instance size (fixture hid-event-service-24B156.json)");

namespace {

static bool appendUsagePair(OSArray *pairs, uint32_t usagePage, uint32_t usage)
{
    OSDictionary *pair = OSDictionary::withCapacity(2);
    OSNumber *up = OSNumber::withNumber((unsigned long long)usagePage, 32);
    OSNumber *u  = OSNumber::withNumber((unsigned long long)usage, 32);
    if (!pair || !up || !u) {
        OSSafeReleaseNULL(u);
        OSSafeReleaseNULL(up);
        OSSafeReleaseNULL(pair);
        return false;
    }
    bool ok = pair->setObject(kIOHIDDeviceUsagePageKey, up) &&
              pair->setObject(kIOHIDDeviceUsageKey, u) &&
              pairs->setObject(pair);
    OSSafeReleaseNULL(u);
    OSSafeReleaseNULL(up);
    OSSafeReleaseNULL(pair);
    return ok;
}

static OSArray *makeUsagePairs(uint32_t usagePage, uint32_t usage)
{
    OSArray *pairs = OSArray::withCapacity(1);
    if (!pairs) return nullptr;
    if (!appendUsagePair(pairs, usagePage, usage)) {
        OSSafeReleaseNULL(pairs);
        return nullptr;
    }
    return pairs;
}

static OSArray *makeUsagePairs2(uint32_t page0, uint32_t usage0, uint32_t page1, uint32_t usage1)
{
    OSArray *pairs = OSArray::withCapacity(2);
    if (!pairs) return nullptr;
    if (!appendUsagePair(pairs, page0, usage0) || !appendUsagePair(pairs, page1, usage1)) {
        OSSafeReleaseNULL(pairs);
        return nullptr;
    }
    return pairs;
}

static bool extractReportInterval(OSObject *properties, uint32_t *outUs)
{
    if (!properties || !outUs) return false;
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict) return false;
    OSNumber *num = OSDynamicCast(OSNumber, dict->getObject("ReportInterval"));
    if (!num) return false;
    *outUs = elden_sns_clamp_interval_us(num->unsigned32BitValue());
    return true;
}

static bool extractAlsReportInterval(OSObject *properties, uint32_t *outUs)
{
    if (!properties || !outUs) return false;
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict) return false;
    OSNumber *num = OSDynamicCast(OSNumber, dict->getObject("ReportInterval"));
    if (!num) return false;
    *outUs = elden_als_clamp_interval_us(num->unsigned32BitValue());
    return true;
}

static bool extractMagReportInterval(OSObject *properties, uint32_t *outUs)
{
    if (!properties || !outUs) return false;
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict) return false;
    OSNumber *num = OSDynamicCast(OSNumber, dict->getObject("ReportInterval"));
    if (!num) return false;
    *outUs = elden_mag_clamp_interval_us(num->unsigned32BitValue());
    return true;
}

} // namespace

/* ==================== EldenAccelService (0xFF00 / 0x0003) ==================== */

class EldenAccelService : public IOHIDEventService {
    OSDeclareDefaultStructors(EldenAccelService)

    struct Job {
        int32_t  fx;
        int32_t  fy;
        int32_t  fz;
        uint64_t timestamp;
        IOReturn result;
    };

    IOWorkLoop       *inputLoop = nullptr;
    OSString         *transportStr = nullptr;
    OSString         *productStr = nullptr;
    OSArray          *usagePairs = nullptr;
    EldenSensorRateCb rateCb = nullptr;
    void             *rateCtx = nullptr;
    volatile uint32_t reportIntervalUs = 40000u; /* matches Round 25 boot 25 Hz SSC accel */
    uint32_t          seq = 0;
    volatile uint32_t okEvents = 0;
    volatile uint32_t failedEvents = 0;

    static IOReturn action(OSObject *owner, void *arg0, void *, void *, void *) {
        auto *self = OSDynamicCast(EldenAccelService, owner);
        auto *job = static_cast<Job *>(arg0);
        if (!self || !job) return kIOReturnBadArgument;
        uint64_t ts = job->timestamp ? job->timestamp : mach_absolute_time();
        IOHIDEvent *ev = IOHIDEvent::accelerometerEvent(ts, job->fx, job->fy, job->fz, 0, 0, ++self->seq, 0);
        if (!ev) {
            self->failedEvents = self->failedEvents + 1;
            job->result = kIOReturnNoMemory;
            return kIOReturnNoMemory;
        }
        self->dispatchEvent(ev, 0);
        ev->release();
        self->okEvents = self->okEvents + 1;
        job->result = kIOReturnSuccess;
        return kIOReturnSuccess;
    }

public:
    void setRateCallback(EldenSensorRateCb cb, void *ctx) {
        rateCb = cb;
        rateCtx = ctx;
    }

    int deliver(int32_t fx, int32_t fy, int32_t fz, uint64_t timestamp) {
        if (!inputLoop) {
            failedEvents = failedEvents + 1;
            return kIOReturnNotReady;
        }
        Job job = { fx, fy, fz, timestamp, kIOReturnError };
        IOReturn st = inputLoop->runAction(&EldenAccelService::action, this, &job);
        if (st != kIOReturnSuccess) {
            failedEvents = failedEvents + 1;
            return st;
        }
        return job.result;
    }

    void counters(uint32_t out[3]) const {
        out[0] = okEvents;
        out[1] = failedEvents;
        out[2] = reportIntervalUs;
    }

    IOWorkLoop *getWorkLoop() const override { return inputLoop; }

    IOReturn setProperties(OSObject *properties) override {
        uint32_t newUs = 0;
        if (extractReportInterval(properties, &newUs)) {
            uint32_t prev = __atomic_exchange_n(&reportIntervalUs, newUs, __ATOMIC_ACQ_REL);
            setProperty("ReportInterval", (unsigned long long)newUs, 32);
            if (rateCb && newUs != prev) rateCb(rateCtx, newUs);
        }
        return IOHIDEventService::setProperties(properties);
    }

protected:
    bool handleStart(IOService *provider) override {
        if (!IOHIDEventService::handleStart(provider)) return false;
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;

        transportStr = OSString::withCString("ADSP");
        productStr   = OSString::withCString("Elden Accelerometer");
        usagePairs   = makeUsagePairs(ELDEN_HID_PAGE_APPLE_VENDOR, ELDEN_HID_USAGE_APPLE_ACCEL);
        if (!transportStr || !productStr || !usagePairs) return false;

        if (!setProperty("Built-In", kOSBooleanTrue)) return false;
        if (!setProperty("HIDDefaultBehavior", kOSBooleanTrue)) return false;
        if (!setProperty("Transport", transportStr)) return false;
        if (!setProperty("Product", productStr)) return false;
        if (!setProperty("LocationID", (unsigned long long)ELDEN_SNS_LOCATION_ACCEL, 32)) return false;
        if (!setProperty("PrimaryUsagePage", (unsigned long long)ELDEN_HID_PAGE_APPLE_VENDOR, 32)) return false;
        if (!setProperty("PrimaryUsage", (unsigned long long)ELDEN_HID_USAGE_APPLE_ACCEL, 32)) return false;
        if (!setProperty(kIOHIDDeviceUsagePairsKey, usagePairs)) return false;
        if (!setProperty("ReportInterval", (unsigned long long)reportIntervalUs, 32)) return false;
        if (!setProperty("BatchInterval", 0ull, 32)) return false;
        if (!setProperty("SensorPropertySupported", 3ull, 32)) return false;
        if (!setProperty("SupportsAccelEvents", kOSBooleanTrue)) return false;
        return true;
    }

    void handleStop(IOService *provider) override {
        IOHIDEventService::handleStop(provider);
    }

    void free() override {
        OSSafeReleaseNULL(usagePairs);
        OSSafeReleaseNULL(productStr);
        OSSafeReleaseNULL(transportStr);
        OSSafeReleaseNULL(inputLoop);
        IOHIDEventService::free();
    }

    OSString *getTransport() override { return transportStr; }
    UInt32    getLocationID() override { return ELDEN_SNS_LOCATION_ACCEL; }
    OSString *getProduct() override { return productStr; }
    OSArray  *getReportElements() override { return nullptr; }
    OSArray  *getDeviceUsagePairs() override { return usagePairs; }
    UInt32    getReportInterval() override { return __atomic_load_n(&reportIntervalUs, __ATOMIC_ACQUIRE); }
    UInt32    getPrimaryUsagePage() override { return ELDEN_HID_PAGE_APPLE_VENDOR; }
    UInt32    getPrimaryUsage() override { return ELDEN_HID_USAGE_APPLE_ACCEL; }
};

OSDefineMetaClassAndStructors(EldenAccelService, IOHIDEventService)

/* ==================== EldenGyroService (0xFF00 / 0x0009) ==================== */

class EldenGyroService : public IOHIDEventService {
    OSDeclareDefaultStructors(EldenGyroService)

    struct Job {
        int32_t  gx;
        int32_t  gy;
        int32_t  gz;
        uint64_t timestamp;
        IOReturn result;
    };

    IOWorkLoop       *inputLoop = nullptr;
    OSString         *transportStr = nullptr;
    OSString         *productStr = nullptr;
    OSArray          *usagePairs = nullptr;
    EldenSensorRateCb rateCb = nullptr;
    void             *rateCtx = nullptr;
    volatile uint32_t reportIntervalUs = 0u; /* matches Round 25 paused-at-boot SSC gyro */
    uint32_t          seq = 0;
    volatile uint32_t okEvents = 0;
    volatile uint32_t failedEvents = 0;

    static IOReturn action(OSObject *owner, void *arg0, void *, void *, void *) {
        auto *self = OSDynamicCast(EldenGyroService, owner);
        auto *job = static_cast<Job *>(arg0);
        if (!self || !job) return kIOReturnBadArgument;
        uint64_t ts = job->timestamp ? job->timestamp : mach_absolute_time();
        IOHIDEvent *ev = IOHIDEvent::gyroEvent(ts, job->gx, job->gy, job->gz, 0, 0, ++self->seq, 0);
        if (!ev) {
            self->failedEvents = self->failedEvents + 1;
            job->result = kIOReturnNoMemory;
            return kIOReturnNoMemory;
        }
        self->dispatchEvent(ev, 0);
        ev->release();
        self->okEvents = self->okEvents + 1;
        job->result = kIOReturnSuccess;
        return kIOReturnSuccess;
    }

public:
    void setRateCallback(EldenSensorRateCb cb, void *ctx) {
        rateCb = cb;
        rateCtx = ctx;
    }

    int deliver(int32_t gx, int32_t gy, int32_t gz, uint64_t timestamp) {
        if (!inputLoop) {
            failedEvents = failedEvents + 1;
            return kIOReturnNotReady;
        }
        Job job = { gx, gy, gz, timestamp, kIOReturnError };
        IOReturn st = inputLoop->runAction(&EldenGyroService::action, this, &job);
        if (st != kIOReturnSuccess) {
            failedEvents = failedEvents + 1;
            return st;
        }
        return job.result;
    }

    void counters(uint32_t out[3]) const {
        out[0] = okEvents;
        out[1] = failedEvents;
        out[2] = reportIntervalUs;
    }

    IOWorkLoop *getWorkLoop() const override { return inputLoop; }

    IOReturn setProperties(OSObject *properties) override {
        uint32_t newUs = 0;
        if (extractReportInterval(properties, &newUs)) {
            uint32_t prev = __atomic_exchange_n(&reportIntervalUs, newUs, __ATOMIC_ACQ_REL);
            setProperty("ReportInterval", (unsigned long long)newUs, 32);
            if (rateCb && newUs != prev) rateCb(rateCtx, newUs);
        }
        return IOHIDEventService::setProperties(properties);
    }

protected:
    bool handleStart(IOService *provider) override {
        if (!IOHIDEventService::handleStart(provider)) return false;
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;

        transportStr = OSString::withCString("ADSP");
        productStr   = OSString::withCString("Elden Gyroscope");
        usagePairs   = makeUsagePairs(ELDEN_HID_PAGE_APPLE_VENDOR, ELDEN_HID_USAGE_APPLE_GYRO);
        if (!transportStr || !productStr || !usagePairs) return false;

        if (!setProperty("Built-In", kOSBooleanTrue)) return false;
        if (!setProperty("HIDDefaultBehavior", kOSBooleanTrue)) return false;
        if (!setProperty("Transport", transportStr)) return false;
        if (!setProperty("Product", productStr)) return false;
        if (!setProperty("LocationID", (unsigned long long)ELDEN_SNS_LOCATION_GYRO, 32)) return false;
        if (!setProperty("PrimaryUsagePage", (unsigned long long)ELDEN_HID_PAGE_APPLE_VENDOR, 32)) return false;
        if (!setProperty("PrimaryUsage", (unsigned long long)ELDEN_HID_USAGE_APPLE_GYRO, 32)) return false;
        if (!setProperty(kIOHIDDeviceUsagePairsKey, usagePairs)) return false;
        if (!setProperty("ReportInterval", (unsigned long long)reportIntervalUs, 32)) return false;
        if (!setProperty("BatchInterval", 0ull, 32)) return false;
        if (!setProperty("SensorPropertySupported", 3ull, 32)) return false;
        if (!setProperty("SupportsGyroEvents", kOSBooleanTrue)) return false;
        return true;
    }

    void handleStop(IOService *provider) override {
        IOHIDEventService::handleStop(provider);
    }

    void free() override {
        OSSafeReleaseNULL(usagePairs);
        OSSafeReleaseNULL(productStr);
        OSSafeReleaseNULL(transportStr);
        OSSafeReleaseNULL(inputLoop);
        IOHIDEventService::free();
    }

    OSString *getTransport() override { return transportStr; }
    UInt32    getLocationID() override { return ELDEN_SNS_LOCATION_GYRO; }
    OSString *getProduct() override { return productStr; }
    OSArray  *getReportElements() override { return nullptr; }
    OSArray  *getDeviceUsagePairs() override { return usagePairs; }
    UInt32    getReportInterval() override { return __atomic_load_n(&reportIntervalUs, __ATOMIC_ACQUIRE); }
    UInt32    getPrimaryUsagePage() override { return ELDEN_HID_PAGE_APPLE_VENDOR; }
    UInt32    getPrimaryUsage() override { return ELDEN_HID_USAGE_APPLE_GYRO; }
};

OSDefineMetaClassAndStructors(EldenGyroService, IOHIDEventService)

/* ==================== EldenAlsService (0xFF00 / 0x0004) ==================== */

class EldenAlsService : public IOHIDEventService {
    OSDeclareDefaultStructors(EldenAlsService)

    struct Job {
        uint32_t lux;
        uint32_t rawAdc;
        uint64_t timestamp;
        IOReturn result;
    };

    IOWorkLoop       *inputLoop = nullptr;
    IOLock           *stateLock = nullptr;
    OSString         *transportStr = nullptr;
    OSString         *productStr = nullptr;
    OSArray          *usagePairs = nullptr;
    EldenSensorRateCb rateCb = nullptr;
    void             *rateCtx = nullptr;
    volatile uint32_t reportIntervalUs = ELDEN_ALS_DEFAULT_INTERVAL_US;
    uint32_t          lastLux = 0;
    uint32_t          lastRawAdc = 0;
    uint64_t          lastTs = 0;
    bool              hasSample = false;
    volatile uint32_t okEvents = 0;
    volatile uint32_t failedEvents = 0;

    static IOReturn action(OSObject *owner, void *arg0, void *, void *, void *) {
        auto *self = OSDynamicCast(EldenAlsService, owner);
        auto *job = static_cast<Job *>(arg0);
        if (!self || !job) return kIOReturnBadArgument;
        uint64_t ts = job->timestamp ? job->timestamp : mach_absolute_time();

        if (self->stateLock) {
            IOLockLock(self->stateLock);
            self->lastLux    = job->lux;
            self->lastRawAdc = job->rawAdc;
            self->lastTs     = ts;
            self->hasSample  = true;
            IOLockUnlock(self->stateLock);
        }

        IOHIDEvent *ev = IOHIDEvent::ambientLightSensorEvent(ts, job->lux, job->lux, job->rawAdc, 0u, 0u, 0u);
        if (!ev) {
            self->failedEvents = self->failedEvents + 1;
            job->result = kIOReturnNoMemory;
            return kIOReturnNoMemory;
        }
        self->dispatchEvent(ev, 0);
        ev->release();
        self->okEvents = self->okEvents + 1;
        job->result = kIOReturnSuccess;
        return kIOReturnSuccess;
    }

public:
    void setRateCallback(EldenSensorRateCb cb, void *ctx) {
        rateCb = cb;
        rateCtx = ctx;
    }

    int deliver(uint32_t lux, uint32_t rawAdc, uint64_t timestamp) {
        if (!inputLoop) {
            failedEvents = failedEvents + 1;
            return kIOReturnNotReady;
        }
        Job job = { lux, rawAdc, timestamp, kIOReturnError };
        IOReturn st = inputLoop->runAction(&EldenAlsService::action, this, &job);
        if (st != kIOReturnSuccess) {
            failedEvents = failedEvents + 1;
            return st;
        }
        return job.result;
    }

    void counters(uint32_t out[4]) const {
        out[0] = okEvents;
        out[1] = failedEvents;
        out[2] = reportIntervalUs;
        out[3] = lastLux;
    }

    IOWorkLoop *getWorkLoop() const override { return inputLoop; }

    IOReturn setProperties(OSObject *properties) override {
        uint32_t newUs = 0;
        if (extractAlsReportInterval(properties, &newUs)) {
            uint32_t prev = __atomic_exchange_n(&reportIntervalUs, newUs, __ATOMIC_ACQ_REL);
            setProperty("ReportInterval", (unsigned long long)newUs, 32);
            if (rateCb && newUs != prev) rateCb(rateCtx, newUs);
        }
        return IOHIDEventService::setProperties(properties);
    }

    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) override {
        (void)matching;
        (void)options;
        if (type != ELDEN_HID_EVENT_TYPE_ALS || !stateLock) return nullptr;
        uint32_t lux = 0, raw = 0;
        uint64_t ts = 0;
        bool valid = false;
        IOLockLock(stateLock);
        lux   = lastLux;
        raw   = lastRawAdc;
        ts    = lastTs;
        valid = hasSample;
        IOLockUnlock(stateLock);
        if (!valid) return nullptr;
        return IOHIDEvent::ambientLightSensorEvent(ts ? ts : mach_absolute_time(), lux, lux, raw, 0u, 0u, 0u);
    }

protected:
    bool handleStart(IOService *provider) override {
        if (!IOHIDEventService::handleStart(provider)) return false;
        inputLoop = IOWorkLoop::workLoop();
        stateLock = IOLockAlloc();
        if (!inputLoop || !stateLock) return false;

        transportStr = OSString::withCString("ADSP");
        productStr   = OSString::withCString("Elden Ambient Light");
        usagePairs   = makeUsagePairs(ELDEN_HID_PAGE_APPLE_VENDOR, ELDEN_HID_USAGE_APPLE_ALS);
        if (!transportStr || !productStr || !usagePairs) return false;

        if (!setProperty("Built-In", kOSBooleanTrue)) return false;
        if (!setProperty("HIDDefaultBehavior", kOSBooleanTrue)) return false;
        if (!setProperty("Transport", transportStr)) return false;
        if (!setProperty("Product", productStr)) return false;
        if (!setProperty("LocationID", (unsigned long long)ELDEN_SNS_LOCATION_ALS, 32)) return false;
        if (!setProperty("PrimaryUsagePage", (unsigned long long)ELDEN_HID_PAGE_APPLE_VENDOR, 32)) return false;
        if (!setProperty("PrimaryUsage", (unsigned long long)ELDEN_HID_USAGE_APPLE_ALS, 32)) return false;
        if (!setProperty(kIOHIDDeviceUsagePairsKey, usagePairs)) return false;
        if (!setProperty("ReportInterval", (unsigned long long)reportIntervalUs, 32)) return false;
        if (!setProperty("BatchInterval", 0ull, 32)) return false;
        if (!setProperty("SensorPropertySupported", 3ull, 32)) return false;
        /* CoreBrightness CBALSNode::initALSProperties / AABC::registerService metadata (front internal ALS). */
        if (!setProperty("Orientation", 1ull, 32)) return false;
        if (!setProperty("Placement", 1ull, 32)) return false;
        if (!setProperty("ALSSensorType", 1ull, 32)) return false;
        if (!setProperty("ALSFastIntegrationTime", 100000ull, 32)) return false;
        if (!setProperty("ALSSuperFastIntegrationTime", 100000ull, 32)) return false;
        if (!setProperty("ALSSlowIntegrationTime", 250000ull, 32)) return false;
        return true;
    }

    void handleStop(IOService *provider) override {
        IOHIDEventService::handleStop(provider);
    }

    void free() override {
        OSSafeReleaseNULL(usagePairs);
        OSSafeReleaseNULL(productStr);
        OSSafeReleaseNULL(transportStr);
        OSSafeReleaseNULL(inputLoop);
        if (stateLock) {
            IOLockFree(stateLock);
            stateLock = nullptr;
        }
        IOHIDEventService::free();
    }

    OSString *getTransport() override { return transportStr; }
    UInt32    getLocationID() override { return ELDEN_SNS_LOCATION_ALS; }
    OSString *getProduct() override { return productStr; }
    OSArray  *getReportElements() override { return nullptr; }
    OSArray  *getDeviceUsagePairs() override { return usagePairs; }
    UInt32    getReportInterval() override { return __atomic_load_n(&reportIntervalUs, __ATOMIC_ACQUIRE); }
    UInt32    getPrimaryUsagePage() override { return ELDEN_HID_PAGE_APPLE_VENDOR; }
    UInt32    getPrimaryUsage() override { return ELDEN_HID_USAGE_APPLE_ALS; }
};

OSDefineMetaClassAndStructors(EldenAlsService, IOHIDEventService)

/* ==================== EldenHallService (0xFF00 / 0x0029 + 0x000B) ==================== */

class EldenHallService : public IOHIDEventService {
    OSDeclareDefaultStructors(EldenHallService)

    struct Job {
        bool     closed;
        uint64_t timestamp;
        IOReturn result;
    };

    IOWorkLoop       *inputLoop = nullptr;
    IOLock           *stateLock = nullptr;
    OSString         *transportStr = nullptr;
    OSString         *productStr = nullptr;
    OSArray          *usagePairs = nullptr;
    bool              currentClosed = false; /* guarded to OPEN (0) on boot until valid event */
    uint64_t          lastTs = 0;
    volatile uint32_t okEvents = 0;
    volatile uint32_t failedEvents = 0;

    static IOReturn action(OSObject *owner, void *arg0, void *, void *, void *) {
        auto *self = OSDynamicCast(EldenHallService, owner);
        auto *job = static_cast<Job *>(arg0);
        if (!self || !job) return kIOReturnBadArgument;
        uint64_t ts = job->timestamp ? job->timestamp : mach_absolute_time();

        if (self->stateLock) {
            IOLockLock(self->stateLock);
            self->currentClosed = job->closed;
            self->lastTs        = ts;
            IOLockUnlock(self->stateLock);
        }

        IOHIDEvent *ev = IOHIDEvent::keyboardEvent(
            ts, ELDEN_HID_PAGE_SMART_COVER, ELDEN_HID_USAGE_SMART_COVER_STATE,
            job->closed ? true : false, 0u);
        if (!ev) {
            self->failedEvents = self->failedEvents + 1;
            job->result = kIOReturnNoMemory;
            return kIOReturnNoMemory;
        }
        self->dispatchEvent(ev, 0);
        ev->release();
        self->okEvents = self->okEvents + 1;
        job->result = kIOReturnSuccess;
        return kIOReturnSuccess;
    }

public:
    int deliver(bool closed, uint64_t timestamp) {
        if (!inputLoop) {
            failedEvents = failedEvents + 1;
            return kIOReturnNotReady;
        }
        Job job = { closed, timestamp, kIOReturnError };
        IOReturn st = inputLoop->runAction(&EldenHallService::action, this, &job);
        if (st != kIOReturnSuccess) {
            failedEvents = failedEvents + 1;
            return st;
        }
        return job.result;
    }

    void counters(uint32_t out[3]) const {
        out[0] = okEvents;
        out[1] = failedEvents;
        out[2] = currentClosed ? 1u : 0u;
    }

    IOWorkLoop *getWorkLoop() const override { return inputLoop; }

    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) override {
        (void)options;
        if (type != ELDEN_HID_EVENT_TYPE_KEYBOARD || !stateLock) return nullptr;
        /* backboardd BKSmartCoverHIDEventProcessor::_probeCoverSensorsFromContext probes 6 usages
         * (0x01..0x04, 0x10, 0x20) on page 0xFF09. Only claim usage 0x0001 so supportedSensors == 0x01
         * (single-sensor branch) rather than 0x1D (4-sensor branch that permanently blocks lock/wake). */
        if (matching) {
            const uint32_t up = static_cast<uint32_t>(matching->getIntegerValue(0x30000u));
            const uint32_t u  = static_cast<uint32_t>(matching->getIntegerValue(0x30001u));
            if (up != ELDEN_HID_PAGE_SMART_COVER || u != ELDEN_HID_USAGE_SMART_COVER_STATE) {
                return nullptr;
            }
        }
        bool closed = false;
        uint64_t ts = 0;
        IOLockLock(stateLock);
        closed = currentClosed;
        ts     = lastTs;
        IOLockUnlock(stateLock);
        return IOHIDEvent::keyboardEvent(
            ts ? ts : mach_absolute_time(),
            ELDEN_HID_PAGE_SMART_COVER, ELDEN_HID_USAGE_SMART_COVER_STATE,
            closed ? true : false, 0u);
    }

protected:
    bool handleStart(IOService *provider) override {
        if (!IOHIDEventService::handleStart(provider)) return false;
        inputLoop = IOWorkLoop::workLoop();
        stateLock = IOLockAlloc();
        if (!inputLoop || !stateLock) return false;

        transportStr = OSString::withCString("ADSP");
        productStr   = OSString::withCString("Elden Smart Cover");
        usagePairs   = makeUsagePairs2(ELDEN_HID_PAGE_APPLE_VENDOR, ELDEN_HID_USAGE_APPLE_HALL,
                                       ELDEN_HID_PAGE_APPLE_VENDOR, ELDEN_HID_USAGE_APPLE_COVER_ALT);
        if (!transportStr || !productStr || !usagePairs) return false;

        if (!setProperty("Built-In", kOSBooleanTrue)) return false;
        if (!setProperty("HIDDefaultBehavior", kOSBooleanTrue)) return false;
        if (!setProperty("Transport", transportStr)) return false;
        if (!setProperty("Product", productStr)) return false;
        if (!setProperty("LocationID", (unsigned long long)ELDEN_SNS_LOCATION_HALL, 32)) return false;
        if (!setProperty("PrimaryUsagePage", (unsigned long long)ELDEN_HID_PAGE_APPLE_VENDOR, 32)) return false;
        if (!setProperty("PrimaryUsage", (unsigned long long)ELDEN_HID_USAGE_APPLE_HALL, 32)) return false;
        if (!setProperty(kIOHIDDeviceUsagePairsKey, usagePairs)) return false;
        return true;
    }

    void handleStop(IOService *provider) override {
        IOHIDEventService::handleStop(provider);
    }

    void free() override {
        OSSafeReleaseNULL(usagePairs);
        OSSafeReleaseNULL(productStr);
        OSSafeReleaseNULL(transportStr);
        OSSafeReleaseNULL(inputLoop);
        if (stateLock) {
            IOLockFree(stateLock);
            stateLock = nullptr;
        }
        IOHIDEventService::free();
    }

    OSString *getTransport() override { return transportStr; }
    UInt32    getLocationID() override { return ELDEN_SNS_LOCATION_HALL; }
    OSString *getProduct() override { return productStr; }
    OSArray  *getReportElements() override { return nullptr; }
    OSArray  *getDeviceUsagePairs() override { return usagePairs; }
    UInt32    getReportInterval() override { return 0u; }
    UInt32    getPrimaryUsagePage() override { return ELDEN_HID_PAGE_APPLE_VENDOR; }
    UInt32    getPrimaryUsage() override { return ELDEN_HID_USAGE_APPLE_HALL; }
};

OSDefineMetaClassAndStructors(EldenHallService, IOHIDEventService)

/* ==================== EldenMagService (0xFF00 / 0x000A) ==================== */

class EldenMagService : public IOHIDEventService {
    OSDeclareDefaultStructors(EldenMagService)

    struct Job {
        int32_t  mx;
        int32_t  my;
        int32_t  mz;
        uint64_t timestamp;
        IOReturn result;
    };

    IOWorkLoop       *inputLoop = nullptr;
    OSString         *transportStr = nullptr;
    OSString         *productStr = nullptr;
    OSArray          *usagePairs = nullptr;
    EldenSensorRateCb rateCb = nullptr;
    void             *rateCtx = nullptr;
    volatile uint32_t reportIntervalUs = 0u; /* matches Round 25 paused-at-boot SSC mag */
    uint32_t          seq = 0;
    volatile uint32_t okEvents = 0;
    volatile uint32_t failedEvents = 0;

    static IOReturn action(OSObject *owner, void *arg0, void *, void *, void *) {
        auto *self = OSDynamicCast(EldenMagService, owner);
        auto *job = static_cast<Job *>(arg0);
        if (!self || !job) return kIOReturnBadArgument;
        uint64_t ts = job->timestamp ? job->timestamp : mach_absolute_time();
        IOHIDEvent *ev = IOHIDEvent::compassEvent(ts, job->mx, job->my, job->mz, 0, 0, ++self->seq, 0);
        if (!ev) {
            self->failedEvents = self->failedEvents + 1;
            job->result = kIOReturnNoMemory;
            return kIOReturnNoMemory;
        }
        self->dispatchEvent(ev, 0);
        ev->release();
        self->okEvents = self->okEvents + 1;
        job->result = kIOReturnSuccess;
        return kIOReturnSuccess;
    }

public:
    void setRateCallback(EldenSensorRateCb cb, void *ctx) {
        rateCb = cb;
        rateCtx = ctx;
    }

    int deliver(int32_t mx, int32_t my, int32_t mz, uint64_t timestamp) {
        if (!inputLoop) {
            failedEvents = failedEvents + 1;
            return kIOReturnNotReady;
        }
        Job job = { mx, my, mz, timestamp, kIOReturnError };
        IOReturn st = inputLoop->runAction(&EldenMagService::action, this, &job);
        if (st != kIOReturnSuccess) {
            failedEvents = failedEvents + 1;
            return st;
        }
        return job.result;
    }

    void counters(uint32_t out[3]) const {
        out[0] = okEvents;
        out[1] = failedEvents;
        out[2] = reportIntervalUs;
    }

    IOWorkLoop *getWorkLoop() const override { return inputLoop; }

    IOReturn setProperties(OSObject *properties) override {
        uint32_t newUs = 0;
        if (extractMagReportInterval(properties, &newUs)) {
            uint32_t prev = __atomic_exchange_n(&reportIntervalUs, newUs, __ATOMIC_ACQ_REL);
            setProperty("ReportInterval", (unsigned long long)newUs, 32);
            if (rateCb && newUs != prev) rateCb(rateCtx, newUs);
        }
        return IOHIDEventService::setProperties(properties);
    }

protected:
    bool handleStart(IOService *provider) override {
        if (!IOHIDEventService::handleStart(provider)) return false;
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;

        transportStr = OSString::withCString("ADSP");
        productStr   = OSString::withCString("Elden Magnetometer");
        usagePairs   = makeUsagePairs(ELDEN_HID_PAGE_APPLE_VENDOR, ELDEN_HID_USAGE_APPLE_COMPASS);
        if (!transportStr || !productStr || !usagePairs) return false;

        if (!setProperty("Built-In", kOSBooleanTrue)) return false;
        if (!setProperty("HIDDefaultBehavior", kOSBooleanTrue)) return false;
        if (!setProperty("Transport", transportStr)) return false;
        if (!setProperty("Product", productStr)) return false;
        if (!setProperty("LocationID", (unsigned long long)ELDEN_SNS_LOCATION_MAG, 32)) return false;
        if (!setProperty("PrimaryUsagePage", (unsigned long long)ELDEN_HID_PAGE_APPLE_VENDOR, 32)) return false;
        if (!setProperty("PrimaryUsage", (unsigned long long)ELDEN_HID_USAGE_APPLE_COMPASS, 32)) return false;
        if (!setProperty(kIOHIDDeviceUsagePairsKey, usagePairs)) return false;
        if (!setProperty("ReportInterval", (unsigned long long)reportIntervalUs, 32)) return false;
        if (!setProperty("BatchInterval", 0ull, 32)) return false;
        if (!setProperty("SensorPropertySupported", 3ull, 32)) return false;
        if (!setProperty("SupportsCompassEvents", kOSBooleanTrue)) return false;
        return true;
    }

    void handleStop(IOService *provider) override {
        IOHIDEventService::handleStop(provider);
    }

    void free() override {
        OSSafeReleaseNULL(usagePairs);
        OSSafeReleaseNULL(productStr);
        OSSafeReleaseNULL(transportStr);
        OSSafeReleaseNULL(inputLoop);
        IOHIDEventService::free();
    }

    OSString *getTransport() override { return transportStr; }
    UInt32    getLocationID() override { return ELDEN_SNS_LOCATION_MAG; }
    OSString *getProduct() override { return productStr; }
    OSArray  *getReportElements() override { return nullptr; }
    OSArray  *getDeviceUsagePairs() override { return usagePairs; }
    UInt32    getReportInterval() override { return __atomic_load_n(&reportIntervalUs, __ATOMIC_ACQUIRE); }
    UInt32    getPrimaryUsagePage() override { return ELDEN_HID_PAGE_APPLE_VENDOR; }
    UInt32    getPrimaryUsage() override { return ELDEN_HID_USAGE_APPLE_COMPASS; }
};

OSDefineMetaClassAndStructors(EldenMagService, IOHIDEventService)

/* ==================== EldenProximityService (0xFF00 / 0x0008) ==================== */

class EldenProximityService : public IOHIDEventService {
    OSDeclareDefaultStructors(EldenProximityService)

    struct Job {
        uint32_t mask;
        uint32_t level;
        uint64_t timestamp;
        IOReturn result;
    };

    IOWorkLoop       *inputLoop = nullptr;
    IOLock           *stateLock = nullptr;
    OSString         *transportStr = nullptr;
    OSString         *productStr = nullptr;
    OSArray          *usagePairs = nullptr;
    uint32_t          currentMask = 0u; /* guarded to FAR (0) on boot until valid event */
    uint32_t          currentLevel = 0u;
    uint64_t          lastTs = 0u;
    volatile uint32_t okEvents = 0;
    volatile uint32_t failedEvents = 0;

    static IOReturn action(OSObject *owner, void *arg0, void *, void *, void *) {
        auto *self = OSDynamicCast(EldenProximityService, owner);
        auto *job = static_cast<Job *>(arg0);
        if (!self || !job) return kIOReturnBadArgument;
        uint64_t ts = job->timestamp ? job->timestamp : mach_absolute_time();

        if (self->stateLock) {
            IOLockLock(self->stateLock);
            self->currentMask  = job->mask;
            self->currentLevel = job->level;
            self->lastTs       = ts;
            IOLockUnlock(self->stateLock);
        }

        IOHIDEvent *ev = IOHIDEvent::proximityEvent(ts, job->mask, job->level, 0u);
        if (!ev) {
            self->failedEvents = self->failedEvents + 1;
            job->result = kIOReturnNoMemory;
            return kIOReturnNoMemory;
        }
        self->dispatchEvent(ev, 0);
        ev->release();
        self->okEvents = self->okEvents + 1;
        job->result = kIOReturnSuccess;
        return kIOReturnSuccess;
    }

public:
    int deliver(uint32_t mask, uint32_t level, uint64_t timestamp) {
        if (!inputLoop) {
            failedEvents = failedEvents + 1;
            return kIOReturnNotReady;
        }
        Job job = { mask, level, timestamp, kIOReturnError };
        IOReturn st = inputLoop->runAction(&EldenProximityService::action, this, &job);
        if (st != kIOReturnSuccess) {
            failedEvents = failedEvents + 1;
            return st;
        }
        return job.result;
    }

    void counters(uint32_t out[4]) const {
        out[0] = okEvents;
        out[1] = failedEvents;
        out[2] = currentMask;
        out[3] = currentLevel;
    }

    IOWorkLoop *getWorkLoop() const override { return inputLoop; }

    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) override {
        (void)matching;
        (void)options;
        if (type != ELDEN_HID_EVENT_TYPE_PROXIMITY || !stateLock) return nullptr;
        uint32_t mask = 0u, level = 0u;
        uint64_t ts = 0u;
        IOLockLock(stateLock);
        mask  = currentMask;
        level = currentLevel;
        ts    = lastTs;
        IOLockUnlock(stateLock);
        return IOHIDEvent::proximityEvent(ts ? ts : mach_absolute_time(), mask, level, 0u);
    }

protected:
    bool handleStart(IOService *provider) override {
        if (!IOHIDEventService::handleStart(provider)) return false;
        inputLoop = IOWorkLoop::workLoop();
        stateLock = IOLockAlloc();
        if (!inputLoop || !stateLock) return false;

        transportStr = OSString::withCString("ADSP");
        productStr   = OSString::withCString("Elden Proximity");
        usagePairs   = makeUsagePairs(ELDEN_HID_PAGE_APPLE_VENDOR, ELDEN_HID_USAGE_APPLE_PROX);
        if (!transportStr || !productStr || !usagePairs) return false;

        if (!setProperty("Built-In", kOSBooleanTrue)) return false;
        if (!setProperty("HIDDefaultBehavior", kOSBooleanTrue)) return false;
        if (!setProperty("Transport", transportStr)) return false;
        if (!setProperty("Product", productStr)) return false;
        if (!setProperty("LocationID", (unsigned long long)ELDEN_SNS_LOCATION_PROX, 32)) return false;
        if (!setProperty("PrimaryUsagePage", (unsigned long long)ELDEN_HID_PAGE_APPLE_VENDOR, 32)) return false;
        if (!setProperty("PrimaryUsage", (unsigned long long)ELDEN_HID_USAGE_APPLE_PROX, 32)) return false;
        if (!setProperty(kIOHIDDeviceUsagePairsKey, usagePairs)) return false;
        return true;
    }

    void handleStop(IOService *provider) override {
        IOHIDEventService::handleStop(provider);
    }

    void free() override {
        OSSafeReleaseNULL(usagePairs);
        OSSafeReleaseNULL(productStr);
        OSSafeReleaseNULL(transportStr);
        OSSafeReleaseNULL(inputLoop);
        if (stateLock) {
            IOLockFree(stateLock);
            stateLock = nullptr;
        }
        IOHIDEventService::free();
    }

    OSString *getTransport() override { return transportStr; }
    UInt32    getLocationID() override { return ELDEN_SNS_LOCATION_PROX; }
    OSString *getProduct() override { return productStr; }
    OSArray  *getReportElements() override { return nullptr; }
    OSArray  *getDeviceUsagePairs() override { return usagePairs; }
    UInt32    getReportInterval() override { return 0u; }
    UInt32    getPrimaryUsagePage() override { return ELDEN_HID_PAGE_APPLE_VENDOR; }
    UInt32    getPrimaryUsage() override { return ELDEN_HID_USAGE_APPLE_PROX; }
};

OSDefineMetaClassAndStructors(EldenProximityService, IOHIDEventService)

/* ==================== C Entry Points ==================== */

extern "C" int elden_sensor_services_register(void)
{
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return -1;
    elden_sensor_service_static_init();
    return (int)OSMetaClass::postModLoad(handle);
}

extern "C" IOService *elden_accel_service_create(EldenSensorRateCb rate_cb, void *rate_ctx)
{
    auto *svc = new EldenAccelService;
    if (!svc) return nullptr;
    if (!svc->metaCast("IOHIDEventService") || !svc->init()) {
        svc->release();
        return nullptr;
    }
    svc->setRateCallback(rate_cb, rate_ctx);
    return svc;
}

extern "C" IOService *elden_gyro_service_create(EldenSensorRateCb rate_cb, void *rate_ctx)
{
    auto *svc = new EldenGyroService;
    if (!svc) return nullptr;
    if (!svc->metaCast("IOHIDEventService") || !svc->init()) {
        svc->release();
        return nullptr;
    }
    svc->setRateCallback(rate_cb, rate_ctx);
    return svc;
}

extern "C" IOService *elden_als_service_create(EldenSensorRateCb rate_cb, void *rate_ctx)
{
    auto *svc = new EldenAlsService;
    if (!svc) return nullptr;
    if (!svc->metaCast("IOHIDEventService") || !svc->init()) {
        svc->release();
        return nullptr;
    }
    svc->setRateCallback(rate_cb, rate_ctx);
    return svc;
}

extern "C" IOService *elden_hall_service_create(void)
{
    auto *svc = new EldenHallService;
    if (!svc) return nullptr;
    if (!svc->metaCast("IOHIDEventService") || !svc->init()) {
        svc->release();
        return nullptr;
    }
    return svc;
}

extern "C" IOService *elden_mag_service_create(EldenSensorRateCb rate_cb, void *rate_ctx)
{
    auto *svc = new EldenMagService;
    if (!svc) return nullptr;
    if (!svc->metaCast("IOHIDEventService") || !svc->init()) {
        svc->release();
        return nullptr;
    }
    svc->setRateCallback(rate_cb, rate_ctx);
    return svc;
}

extern "C" IOService *elden_prox_service_create(void)
{
    auto *svc = new EldenProximityService;
    if (!svc) return nullptr;
    if (!svc->metaCast("IOHIDEventService") || !svc->init()) {
        svc->release();
        return nullptr;
    }
    return svc;
}

extern "C" int elden_accel_service_dispatch(IOService *service, int32_t fx, int32_t fy, int32_t fz, uint64_t timestamp)
{
    auto *self = OSDynamicCast(EldenAccelService, service);
    return self ? self->deliver(fx, fy, fz, timestamp) : (int)kIOReturnBadArgument;
}

extern "C" int elden_gyro_service_dispatch(IOService *service, int32_t gx, int32_t gy, int32_t gz, uint64_t timestamp)
{
    auto *self = OSDynamicCast(EldenGyroService, service);
    return self ? self->deliver(gx, gy, gz, timestamp) : (int)kIOReturnBadArgument;
}

extern "C" int elden_als_service_dispatch(IOService *service, uint32_t lux, uint32_t raw_adc, uint64_t timestamp)
{
    auto *self = OSDynamicCast(EldenAlsService, service);
    return self ? self->deliver(lux, raw_adc, timestamp) : (int)kIOReturnBadArgument;
}

extern "C" int elden_hall_service_dispatch(IOService *service, bool closed, uint64_t timestamp)
{
    auto *self = OSDynamicCast(EldenHallService, service);
    return self ? self->deliver(closed, timestamp) : (int)kIOReturnBadArgument;
}

extern "C" int elden_mag_service_dispatch(IOService *service, int32_t mx, int32_t my, int32_t mz, uint64_t timestamp)
{
    auto *self = OSDynamicCast(EldenMagService, service);
    return self ? self->deliver(mx, my, mz, timestamp) : (int)kIOReturnBadArgument;
}

extern "C" int elden_prox_service_dispatch(IOService *service, uint32_t mask, uint32_t level, uint64_t timestamp)
{
    auto *self = OSDynamicCast(EldenProximityService, service);
    return self ? self->deliver(mask, level, timestamp) : (int)kIOReturnBadArgument;
}

extern "C" void elden_sensor_service_counters(IOService *service, bool is_gyro, uint32_t out[3])
{
    out[0] = out[1] = out[2] = 0;
    if (!service) return;
    if (is_gyro) {
        auto *g = OSDynamicCast(EldenGyroService, service);
        if (g) g->counters(out);
    } else {
        auto *a = OSDynamicCast(EldenAccelService, service);
        if (a) a->counters(out);
    }
}

extern "C" void elden_als_service_counters(IOService *service, uint32_t out[4])
{
    out[0] = out[1] = out[2] = out[3] = 0;
    auto *self = OSDynamicCast(EldenAlsService, service);
    if (self) self->counters(out);
}

extern "C" void elden_hall_service_counters(IOService *service, uint32_t out[3])
{
    out[0] = out[1] = out[2] = 0;
    auto *self = OSDynamicCast(EldenHallService, service);
    if (self) self->counters(out);
}

extern "C" void elden_mag_service_counters(IOService *service, uint32_t out[3])
{
    out[0] = out[1] = out[2] = 0;
    auto *self = OSDynamicCast(EldenMagService, service);
    if (self) self->counters(out);
}

extern "C" void elden_prox_service_counters(IOService *service, uint32_t out[4])
{
    out[0] = out[1] = out[2] = out[3] = 0;
    auto *self = OSDynamicCast(EldenProximityService, service);
    if (self) self->counters(out);
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Owned IOHIDEventService subclass for TB322FC physical buttons (Power, Vol+, Vol-) on iPadOS 27.2.1 (24B156).
 * Publishes a dedicated Built-In Consumer Control service (0x0C, 0x01) separate from EldenTouchService (0x0D, 0x04)
 * so backboardd's BKButtonHIDEventProcessor routes button edges cleanly without touching touch classification.
 * ABI: fixture hid-event-service-24B156.json (219 slots, instance size 0xc8), audited at build time. */

#include <IOKit/hid/IOHIDEventService.h>
#include "EldenButtonsService.h"
#include "EldenButtonsCore.h"
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_time.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void elden_buttons_service_static_init(void) __asm__("__GLOBAL__sub_I_EldenButtonsService.cpp");

static_assert(sizeof(IOHIDEventService) == 0xc8, "original IOHIDEventService instance size (fixture hid-event-service-24B156.json)");

class EldenButtonsService : public IOHIDEventService {
    OSDeclareDefaultStructors(EldenButtonsService)

    struct Job {
        uint32_t usagePage;
        uint32_t usage;
        uint32_t value;
        uint64_t timestamp;
        IOReturn result;
    };

    IOWorkLoop *inputLoop = nullptr;
    OSString *transportStr = nullptr;
    OSString *productStr = nullptr;
    OSArray *usagePairs = nullptr;
    volatile uint32_t okEvents = 0;
    volatile uint32_t failedEvents = 0;

    static IOReturn action(OSObject *owner, void *arg0, void *, void *, void *) {
        auto *self = OSDynamicCast(EldenButtonsService, owner);
        auto *job = static_cast<Job *>(arg0);
        if (!self || !job) return kIOReturnBadArgument;
        uint64_t ts = job->timestamp ? job->timestamp : mach_absolute_time();
        /* Virtual slot 183 (div 0x189): IOHIDEventService::dispatchKeyboardEvent(AbsoluteTime, UInt32, UInt32, UInt32, IOOptionBits). */
        self->dispatchKeyboardEvent(ts, job->usagePage, job->usage, job->value, 0);
        self->okEvents = self->okEvents + 1;
        job->result = kIOReturnSuccess;
        return kIOReturnSuccess;
    }

public:
    int deliver(uint32_t usagePage, uint32_t usage, uint32_t value, uint64_t timestamp) {
        if (!inputLoop) {
            failedEvents = failedEvents + 1;
            return kIOReturnNotReady;
        }
        Job job = {usagePage, usage, value, timestamp, kIOReturnError};
        IOReturn st = inputLoop->runAction(&EldenButtonsService::action, this, &job);
        if (st != kIOReturnSuccess) {
            failedEvents = failedEvents + 1;
            return st;
        }
        return job.result;
    }

    void counters(uint32_t out[2]) const {
        out[0] = okEvents;
        out[1] = failedEvents;
    }

    IOWorkLoop *getWorkLoop() const override { return inputLoop; }

protected:
    bool handleStart(IOService *provider) override {
        if (!IOHIDEventService::handleStart(provider)) return false;
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;

        transportStr = OSString::withCString("SPMI");
        productStr = OSString::withCString("Elden Buttons");
        usagePairs = OSArray::withCapacity(1);
        OSDictionary *pair = OSDictionary::withCapacity(2);
        OSNumber *up = OSNumber::withNumber((unsigned long long)ELDEN_HID_PAGE_CONSUMER, 32);
        OSNumber *u  = OSNumber::withNumber((unsigned long long)ELDEN_HID_USAGE_CONSUMER, 32);
        if (!transportStr || !productStr || !usagePairs || !pair || !up || !u) {
            OSSafeReleaseNULL(u);
            OSSafeReleaseNULL(up);
            OSSafeReleaseNULL(pair);
            return false;
        }
        pair->setObject(kIOHIDDeviceUsagePageKey, up);
        pair->setObject(kIOHIDDeviceUsageKey, u);
        usagePairs->setObject(pair);
        OSSafeReleaseNULL(u);
        OSSafeReleaseNULL(up);
        OSSafeReleaseNULL(pair);

        if (!setProperty("Built-In", kOSBooleanTrue)) return false;
        if (!setProperty("HIDDefaultBehavior", kOSBooleanTrue)) return false;
        if (!setProperty("PrimaryUsagePage", (unsigned long long)ELDEN_HID_PAGE_CONSUMER, 32)) return false;
        if (!setProperty("PrimaryUsage", (unsigned long long)ELDEN_HID_USAGE_CONSUMER, 32)) return false;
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
        IOHIDEventService::free();
    }

    OSString *getTransport() override { return transportStr; }
    OSString *getProduct() override { return productStr; }
    OSArray *getReportElements() override { return nullptr; }
    OSArray *getDeviceUsagePairs() override { return usagePairs; }
    UInt32 getReportInterval() override { return ELDEN_BTN_POLL_MS * 1000u; }
    UInt32 getPrimaryUsagePage() override { return ELDEN_HID_PAGE_CONSUMER; }
    UInt32 getPrimaryUsage() override { return ELDEN_HID_USAGE_CONSUMER; }
};

OSDefineMetaClassAndStructors(EldenButtonsService, IOHIDEventService)

extern "C" int elden_buttons_service_register(void) {
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return -1;
    elden_buttons_service_static_init();
    return (int)OSMetaClass::postModLoad(handle);
}

extern "C" IOService *elden_buttons_service_create(void) {
    auto *svc = new EldenButtonsService;
    if (!svc) return nullptr;
    if (!svc->metaCast("IOHIDEventService") || !svc->init()) {
        svc->release();
        return nullptr;
    }
    return svc;
}

extern "C" int elden_buttons_service_dispatch(IOService *service, uint32_t usage_page, uint32_t usage, uint32_t value, uint64_t timestamp) {
    auto *self = OSDynamicCast(EldenButtonsService, service);
    return self ? self->deliver(usage_page, usage, value, timestamp) : (int)kIOReturnBadArgument;
}

extern "C" void elden_buttons_service_counters(IOService *service, uint32_t out[2]) {
    auto *self = OSDynamicCast(EldenButtonsService, service);
    if (self) self->counters(out);
    else { out[0] = 0; out[1] = 0; }
}

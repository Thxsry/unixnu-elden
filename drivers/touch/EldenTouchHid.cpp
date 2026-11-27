// SPDX-License-Identifier: BSD-2-Clause-Patent
// Owned HID device of the Elden touch screen. A Digitizer / Touch Screen application collection with ten fingers in the layout of
// the sheng iPadOS 27 NativeHidInput touch-only device (Tip Switch, Touch Valid, Contact Identifier, X, Y per finger, then Contact
// Count; coordinates normalised to 0..32767 on both axes), published Built-In + DisplayIntegrated + DigitizerCollectionDispatch.
// The report is handed to the original IOHIDDevice::handleReport on the device's own work loop. Nothing here replaces an original
// provider; the class is registered only when the probe asks (boot-arg elden-touch).
// ABI: fixture hid-device-24B156.json (207 slots, instance size 0xd0), checked by build-elden-touch-24b156.py against the compiled vtable.
#include <IOKit/hid/IOHIDDevice.h>   // the pinned public IOHIDFamily header (every virtual keeps its real name and discriminator)
#include "EldenTouchHid.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void elden_touch_hid_static_init(void) __asm__("__GLOBAL__sub_I_EldenTouchHid.cpp");

#define FINGER_DESC \
    0x09,0x22,0xa1,0x02, 0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02, 0x09,0x47,0x81,0x02, 0x75,0x06,0x95,0x01,0x81,0x03, \
    0x09,0x51,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02, \
    0x05,0x01,0x09,0x30,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x01,0x81,0x02, 0x09,0x31,0x81,0x02, 0x05,0x0d, 0xc0,
#define FINGER_DESC_PHYS \
    0x09,0x22,0xa1,0x02, 0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02, 0x09,0x47,0x81,0x02, 0x75,0x06,0x95,0x01,0x81,0x03, \
    0x09,0x51,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02, \
    0x05,0x01,0x55,0x0e,0x65,0x11,0x35,0x00,0x46,0x9c,0x04,0x09,0x30,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x01,0x81,0x02, \
    0x46,0x6c,0x07,0x09,0x31,0x81,0x02, 0x55,0x00,0x65,0x00,0x35,0x00,0x45,0x00, 0x05,0x0d, 0xc0,
static const unsigned char touchDescriptor[] = {
    0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,0x03,
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    0x09,0x54,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02,0xc0
};
static const unsigned char touchDescriptorPhys[] = {
    0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,0x03,
    FINGER_DESC_PHYS FINGER_DESC_PHYS FINGER_DESC_PHYS FINGER_DESC_PHYS FINGER_DESC_PHYS
    FINGER_DESC_PHYS FINGER_DESC_PHYS FINGER_DESC_PHYS FINGER_DESC_PHYS FINGER_DESC_PHYS
    0x09,0x54,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02,0xc0
};
// Consumer Control: Menu (Home), Power, Volume Increment, Volume Decrement.
static const unsigned char buttonDescriptor[] = {
    0x05,0x0c,0x09,0x01,0xa1,0x01,
    0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,
    0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x04,0x81,0x02,
    0x75,0x04,0x95,0x01,0x81,0x03,0xc0
};
// Consumer Control without Menu (Home) usage (bit 0 padded; Power, VolUp, VolDown remain bits 1..3).
static const unsigned char buttonDescriptorNoHome[] = {
    0x05,0x0c,0x09,0x01,0xa1,0x01,
    0x75,0x01,0x95,0x01,0x81,0x03,
    0x09,0x30,0x09,0xe9,0x09,0xea,
    0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x03,0x81,0x02,
    0x75,0x04,0x95,0x01,0x81,0x03,0xc0
};
static_assert(sizeof(IOHIDDevice) == 0xd0, "original IOHIDDevice instance size (fixture hid-device-24B156.json)");
enum {kReportId = 3, kFingerBytes = 6, kReportBytes = 1 + ELDEN_TOUCH_SLOTS * kFingerBytes + 1, kNormalMax = 32767};
static_assert(kReportBytes == 62, "ten fingers of six bytes, report id and contact count");

class EldenTouchHid : public IOHIDDevice {
    OSDeclareDefaultStructors(EldenTouchHid)
    IOWorkLoop *inputLoop = nullptr;
    IOBufferMemoryDescriptor *reportBuf = nullptr;
    bool buttonDevice = false;
    struct elden_touch_frame delivered = {};
    volatile uint32_t okReports = 0, failedReports = 0, begun = 0, lifts = 0, multi = 0;
    struct Job {const struct elden_touch_frame *frame; uint8_t buttons; IOReturn result;};
    static unsigned normalise(unsigned value, unsigned maximum) {
        if (value > maximum) value = maximum;
        return (unsigned)(((uint64_t)value * kNormalMax + maximum / 2) / maximum);
    }
    static IOReturn action(OSObject *owner, void *arg0, void *, void *, void *) {
        auto *self = OSDynamicCast(EldenTouchHid, owner);
        auto *job = static_cast<Job *>(arg0);
        if (!self || !job) return kIOReturnBadArgument;
        if (self->buttonDevice) {
            job->result = self->sendReport(&job->buttons, sizeof(job->buttons));
        } else if (job->frame) {
            job->result = self->send(*job->frame);
        }
        return kIOReturnSuccess;
    }

    IOReturn sendReport(const void *report, size_t length) {
        if (reportBuf && reportBuf->getCapacity() >= length) {
            void *dst = reportBuf->getBytesNoCopy();
            if (dst) {
                memcpy(dst, report, length);
                reportBuf->setLength(length);
                return handleReport(reportBuf, kIOHIDReportTypeInput, 0);
            }
        }
        IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(report, length, kIODirectionNone);
        IOReturn result = buffer ? handleReport(buffer, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        return result;
    }
    // Runs on the device's work loop. A slot that was delivered and is gone gets one tip-up entry at its last position.
    IOReturn send(const struct elden_touch_frame &frame) {
        unsigned affected = delivered.active_slots | frame.active_slots;
        if (!affected) return kIOReturnSuccess;
        unsigned char report[kReportBytes] = {kReportId};
        unsigned count = 0, down = 0;
        for (unsigned slot = 0; slot < ELDEN_TOUCH_SLOTS; ++slot) {
            const unsigned bit = 1u << slot;
            if (!(affected & bit)) continue;
            const bool isDown = (frame.active_slots & bit) != 0;
            const struct elden_touch_contact &c = isDown ? frame.contacts[slot] : delivered.contacts[slot];
            const unsigned x = normalise(c.x, ELDEN_TOUCH_MAX_X), y = normalise(c.y, ELDEN_TOUCH_MAX_Y);
            unsigned char *f = report + 1 + count++ * kFingerBytes;
            f[0] = isDown ? 3 : 2;            // Tip Switch (bit 0), Touch Valid (bit 1): a lifting finger stays valid
            f[1] = (unsigned char)(slot + 1);
            f[2] = (unsigned char)x; f[3] = (unsigned char)(x >> 8);
            f[4] = (unsigned char)y; f[5] = (unsigned char)(y >> 8);
            if (isDown) { ++down; if (!(delivered.active_slots & bit)) begun = begun + 1; } else lifts = lifts + 1;
        }
        report[kReportBytes - 1] = (unsigned char)count;
        IOReturn result = sendReport(report, sizeof(report));
        if (result == kIOReturnSuccess) { delivered = frame; okReports = okReports + 1; if (down >= 2) multi = multi + 1; }
        else failedReports = failedReports + 1;
        return result;
    }
public:
    void setButtonDevice(bool buttons) { buttonDevice = buttons; }
    int deliver(const struct elden_touch_frame *frame, uint8_t buttons = 0) {
        if (!inputLoop) return kIOReturnNotReady;
        if (buttonDevice == (frame != nullptr)) return kIOReturnBadArgument;
        Job job = {frame, buttons, kIOReturnError};
        IOReturn status = inputLoop->runAction(&EldenTouchHid::action, this, &job);
        return status != kIOReturnSuccess ? status : job.result;
    }
    void counters(uint32_t out[5]) const {out[0] = okReports; out[1] = failedReports; out[2] = begun; out[3] = lifts; out[4] = multi;}
    IOWorkLoop *getWorkLoop() const override { return inputLoop; }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newProductString() const override {
        return OSString::withCString(buttonDevice ? "Elden Test Buttons" : "Elden Touch Screen");
    }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        if (buttonDevice) {
            unsigned noHome = 0;
            PE_parse_boot_argn("btn-nohome", &noHome, sizeof(noHome));
            *out = noHome
                ? IOBufferMemoryDescriptor::withBytes(buttonDescriptorNoHome, sizeof(buttonDescriptorNoHome), kIODirectionNone)
                : IOBufferMemoryDescriptor::withBytes(buttonDescriptor, sizeof(buttonDescriptor), kIODirectionNone);
        } else {
            unsigned phys = 0;
            PE_parse_boot_argn("touch-phys", &phys, sizeof(phys));
            *out = phys
                ? IOBufferMemoryDescriptor::withBytes(touchDescriptorPhys, sizeof(touchDescriptorPhys), kIODirectionNone)
                : IOBufferMemoryDescriptor::withBytes(touchDescriptor, sizeof(touchDescriptor), kIODirectionNone);
        }
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;
        reportBuf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionNone, buttonDevice ? 1 : kReportBytes);
        // The generic event personality, and the properties backboardd's digitizer service filter and IOHIDEventDriver read.
        // DigitizerCollectionDispatch: the event driver sends each report's fingers as one collection with a child per finger.
        unsigned btnExt = 0, noHome = 0;
        PE_parse_boot_argn("btn-ext", &btnExt, sizeof(btnExt));
        PE_parse_boot_argn("btn-nohome", &noHome, sizeof(noHome));
        if (!setProperty("HIDDefaultBehavior", true)) return false;
        if ((!buttonDevice || (btnExt != 1 && !noHome)) && !setProperty("Built-In", true)) return false;
        if (!buttonDevice && (!setProperty("DisplayIntegrated", true) || !setProperty("DigitizerCollectionDispatch", true))) return false;
        return IOHIDDevice::start(provider);
    }
    void stop(IOService *provider) override { IOHIDDevice::stop(provider); }
    void free() override { OSSafeReleaseNULL(reportBuf); OSSafeReleaseNULL(inputLoop); IOHIDDevice::free(); }
};
OSDefineMetaClassAndStructors(EldenTouchHid, IOHIDDevice)

extern "C" int elden_touch_hid_register(void) {
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return -1;
    elden_touch_hid_static_init();
    return (int)OSMetaClass::postModLoad(handle);
}
extern "C" IOService *elden_touch_hid_create(bool buttons) {
    auto *device = new EldenTouchHid;
    if (!device) return nullptr;
    if (!device->metaCast("IOHIDDevice") || !device->init()) { device->release(); return nullptr; }
    device->setButtonDevice(buttons);
    return device;
}
extern "C" volatile uint32_t pagani_input_touch_events = 0;
extern "C" void adreno830_dcvs_touch(void);
extern "C" void elden_cpugov_wake_kick(void) __attribute__((weak_import));

static inline void elden_touch_kick_cpugov(void) {
    if (!elden_cpugov_wake_kick) return;
    static uint64_t lastKickTicks = 0;
    const uint64_t now = mach_absolute_time();
    const uint64_t prev = __atomic_load_n(&lastKickTicks, __ATOMIC_RELAXED);
    /* Wake cpugov immediately on finger-down / burst start, rate-limited to <=20 Hz (50 ms @ 19.2 MHz). */
    if (!prev || now < prev || (now - prev) >= 960000ULL) {
        __atomic_store_n(&lastKickTicks, now, __ATOMIC_RELAXED);
        elden_cpugov_wake_kick();
    }
}

extern "C" int elden_touch_hid_deliver(IOService *device, const struct elden_touch_frame *frame) {
    if (frame && frame->active_slots) {
        __atomic_fetch_add(&pagani_input_touch_events, 1u, __ATOMIC_RELAXED);
        adreno830_dcvs_touch();
        elden_touch_kick_cpugov();
    }
    auto *self = OSDynamicCast(EldenTouchHid, device);
    return self ? self->deliver(frame) : (int)kIOReturnBadArgument;
}
extern "C" int elden_touch_hid_buttons(IOService *device, uint8_t mask) {
    if (mask) {
        __atomic_fetch_add(&pagani_input_touch_events, 1u, __ATOMIC_RELAXED);
        adreno830_dcvs_touch();
        elden_touch_kick_cpugov();
    }
    auto *self = OSDynamicCast(EldenTouchHid, device);
    return self ? self->deliver(nullptr, mask) : (int)kIOReturnBadArgument;
}
extern "C" void elden_touch_hid_counters(IOService *device, uint32_t out[5]) {
    auto *self = OSDynamicCast(EldenTouchHid, device);
    if (self) self->counters(out); else for (unsigned i = 0; i < 5; ++i) out[i] = 0;
}

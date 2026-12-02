// SPDX-License-Identifier: BSD-2-Clause-Patent
// Owned IOHIDEventService subclass for the Elden (TB322FC) NT36536 touch digitizer on iPadOS 27.2.1 (24B156).
// Eliminates DriverKit AppleUserHIDDrivers.dext IPC double-hop and pairGuard (1,6) clobbering, preserves exact
// GPIO 162 hardware IRQ mach_absolute_time() timestamps, full 19040x30400 subpixel resolution in IOFixed 16.16,
// physical SurfaceDimensions (118.5 x 189.2 mm), calibrated contact MajorRadius/MinorRadius (mm), and Grape
// edge-gesture eventMask flags (FromEdgeTip 0x0800) required by UIKitCore's _UISEEdgeTypeFailGestureFeature.
// ABI: fixture hid-event-service-24B156.json (219 slots, instance size 0xc8), audited at build time by
// build-elden-touch-24b156.py (zero vtable copying; strictly arm64e PAC-safe).

#include <IOKit/hid/IOHIDEventService.h>
#include <IOKit/hid/IOHIDEvent.h>
#include "EldenTouchService.h"
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void elden_touch_service_static_init(void) __asm__("__GLOBAL__sub_I_EldenTouchService.cpp");
extern "C" volatile uint32_t pagani_input_touch_events;
extern "C" void adreno830_dcvs_touch(void);
/* Weak empty default so EldenTouchService compiles/links standalone; A830Dcvs provides the strong implementation. */
extern "C" __attribute__((weak)) void elden_a830_gesture_boost(uint32_t, uint32_t) {}

static_assert(sizeof(IOHIDEventService) == 0xc8, "original IOHIDEventService instance size (fixture hid-event-service-24B156.json)");

namespace {
// Physical active panel area of Lenovo Legion Y700 Gen 4 (8.8", 1904x3040 @ 408 PPI):
// 118.5 mm x 189.2 mm -> IOFixed 16.16: 0x00768000 x 0x00bd3333.
constexpr uint32_t kPanelWidthUm  = 118500u;
constexpr uint32_t kPanelHeightUm = 189200u;
constexpr uint32_t kSurfaceWidthFixed  = 0x00768000u; // 118.5 << 16
constexpr uint32_t kSurfaceHeightFixed = 0x00bd3333u; // 189.2 << 16

// Grape / MultitouchHID digitizer eventMask bits verified on 24B156 UIKitCore:
//   _UIEventHIDTouchEdgeTypeForHIDEvent (0x184d3df30):
//     0x0800 -> edgeType 1 (FromEdgeTip)
//     0x1000 -> edgeType 2 (FromCorner)
//     0x2000 -> edgeType 3 (SwipePending)
//     0x40000 -> edgeType 4 (SwipeLocked)
//   -[_UISEFirmwareEdgesFailGestureFeature _incorporateSample:] (0x184d88280):
//     bits 24..27 -> Bottom(0x01) / Top(0x02) / Right(0x04) / Left(0x08)
constexpr uint32_t kMaskRange        = 0x00000001u;
constexpr uint32_t kMaskTouch        = 0x00000002u;
constexpr uint32_t kMaskPosition     = 0x00000004u;
constexpr uint32_t kMaskFromEdgeTip  = 0x00000800u;
constexpr uint32_t kMaskFromCorner   = 0x00001000u;
constexpr uint32_t kMaskSwipePending = 0x00002000u;
constexpr uint32_t kMaskSwipeLocked  = 0x00040000u;
constexpr uint32_t kMaskSwipeUp      = 0x01000000u; // Bottom edge -> upward
constexpr uint32_t kMaskSwipeDown    = 0x02000000u; // Top edge -> downward
constexpr uint32_t kMaskSwipeLeft    = 0x04000000u; // Right edge -> leftward
constexpr uint32_t kMaskSwipeRight   = 0x08000000u; // Left edge -> rightward

enum : uint8_t {
    kEdgeBottom = 1u << 0,
    kEdgeTop    = 1u << 1,
    kEdgeRight  = 1u << 2,
    kEdgeLeft   = 1u << 3,
};

unsigned svcBootArg(const char *name, unsigned fallback) {
    unsigned val = fallback;
    if (!PE_parse_boot_argn(name, &val, sizeof(val))) val = fallback;
    return val;
}

IOFixed coordToFixed(uint32_t value, uint32_t maximum) {
    if (value > maximum) value = maximum;
    return static_cast<IOFixed>((((uint64_t)value << 16) + maximum / 2u) / maximum);
}

// Convert NT36536 8-bit contact width into physical radius in millimeters (IOFixed 16.16).
// 24B156 UIKitCore (-[_UIHIDPath updateWithHIDEvent:] @ 0x185a0a2c0) consumes MajorRadius directly in mm
// (IOHIDEvent::digitizerEvent defaults finger radius to 5<<16 = 5.0 mm).
IOFixed widthToRadiusMmFixed(uint8_t width) {
    if (!width) return 5 << 16;
    uint32_t r = (uint32_t)width << 14; // width=20 -> 5.0 mm (0x00050000)
    if (r < 0x00038000u) r = 0x00038000u; // 3.5 mm min
    if (r > 0x000a0000u) r = 0x000a0000u; // 10.0 mm max
    return static_cast<IOFixed>(r);
}
} // namespace

class EldenTouchService : public IOHIDEventService {
    OSDeclareDefaultStructors(EldenTouchService)

    struct SlotState {
        bool active;
        uint8_t startEdges;
        uint32_t startXUm;
        uint32_t startYUm;
        IOFixed lastX;
        IOFixed lastY;
        uint32_t edgeFlags;
    };

    IOWorkLoop *inputLoop = nullptr;
    IOLock *deliverLock = nullptr;
    OSString *transportStr = nullptr;
    OSString *productStr = nullptr;
    OSArray *usagePairs = nullptr;

    struct elden_touch_frame delivered = {};
    SlotState slotState[ELDEN_TOUCH_SLOTS] = {};
    uint32_t generationCount = 0;
    IOFixed centroidX = 0, centroidY = 0;
    bool prevAnyTouch = false, prevAnyRange = false, gestureMovedOrEdge = false;

    uint32_t edgeMarginUm = 4500u;   // 4.5 mm physical edge zone (works in all 4 orientations)
    uint32_t cornerMarginUm = 0u;    // 0 = classify corners as FromEdgeTip so landscape Control Center always passes
    uint32_t edgeLock = 0u;          // 0 = keep FromEdgeTip latched (orientation-independent); 1 = also promote to SwipeLocked
    uint32_t reportIntervalUs = 4167u; // 240 Hz NT36536 hardware scan rate (measured min_dt_us=2311 us; matches 120 Hz ProMotion digitizer)

    volatile uint32_t okEvents = 0, failedEvents = 0, begun = 0, lifts = 0, multi = 0;

    uint32_t computeEdgeFlags(unsigned slot, bool isDown, bool wasDown, uint32_t xUm, uint32_t yUm) {
        SlotState &st = slotState[slot];
        if (isDown && !wasDown) {
            uint8_t edges = 0;
            if (yUm + edgeMarginUm >= kPanelHeightUm) edges |= kEdgeBottom;
            if (yUm <= edgeMarginUm)                  edges |= kEdgeTop;
            if (xUm + edgeMarginUm >= kPanelWidthUm)  edges |= kEdgeRight;
            if (xUm <= edgeMarginUm)                  edges |= kEdgeLeft;
            st.active = true;
            st.startEdges = edges;
            st.startXUm = xUm;
            st.startYUm = yUm;
            st.edgeFlags = 0;
            if (edges) {
                bool isCorner = false;
                if (cornerMarginUm > 0) {
                    bool nearV = (yUm <= cornerMarginUm) || (yUm + cornerMarginUm >= kPanelHeightUm);
                    bool nearH = (xUm <= cornerMarginUm) || (xUm + cornerMarginUm >= kPanelWidthUm);
                    isCorner = nearV && nearH;
                }
                st.edgeFlags = isCorner ? kMaskFromCorner : kMaskFromEdgeTip;
            }
            return st.edgeFlags;
        }
        if (isDown && wasDown && edgeLock && st.startEdges) {
            int32_t dx = (int32_t)xUm - (int32_t)st.startXUm;
            int32_t dy = (int32_t)yUm - (int32_t)st.startYUm;
            int32_t bestInward = 0;
            uint32_t dirBit = 0;
            if ((st.startEdges & kEdgeBottom) && -dy > bestInward) { bestInward = -dy; dirBit = kMaskSwipeUp; }
            if ((st.startEdges & kEdgeTop)    &&  dy > bestInward) { bestInward =  dy; dirBit = kMaskSwipeDown; }
            if ((st.startEdges & kEdgeRight)  && -dx > bestInward) { bestInward = -dx; dirBit = kMaskSwipeLeft; }
            if ((st.startEdges & kEdgeLeft)   &&  dx > bestInward) { bestInward =  dx; dirBit = kMaskSwipeRight; }
            if (bestInward >= 6000)      st.edgeFlags = kMaskSwipeLocked | dirBit;
            else if (bestInward >= 2500) st.edgeFlags = kMaskSwipePending;
        }
        return st.edgeFlags;
    }

    IOReturn send(const struct elden_touch_frame &frame, uint64_t ts) {
        IOLockLock(deliverLock);
        const unsigned affected = delivered.active_slots | frame.active_slots;
        if (!affected) {
            IOLockUnlock(deliverLock);
            return kIOReturnSuccess;
        }
        if (!ts) ts = mach_absolute_time();

        if (delivered.active_slots != frame.active_slots) {
            ++generationCount;
        }

        IOHIDEvent *parent = IOHIDEvent::digitizerEvent(
            ts, 0, kIOHIDDigitizerTransducerTypeHand, false, 0, 0, 0, 0, 0, 0, 0, 0);
        if (!parent) {
            failedEvents = failedEvents + 1;
            IOLockUnlock(deliverLock);
            return kIOReturnNoMemory;
        }
        parent->setIntegerValue(kIOHIDEventFieldDigitizerCollection, 1);
        parent->setIntegerValue(kIOHIDEventFieldDigitizerIsDisplayIntegrated, 1);
        parent->setIntegerValue(kIOHIDEventFieldDigitizerGenerationCount, (SInt32)generationCount);

        int64_t sumTouchX = 0, sumTouchY = 0;
        uint32_t touchCount = 0;
        uint32_t childMaskUnion = 0;
        uint32_t childEdgeUnion = 0;
        bool anyTouch = false;
        bool anyRange = false;
        bool anyActiveEdge = false;
        bool movedBeyondTap = false;

        for (unsigned slot = 0; slot < ELDEN_TOUCH_SLOTS; ++slot) {
            const unsigned bit = 1u << slot;
            if (!(affected & bit)) continue;

            const bool isDown  = (frame.active_slots & bit) != 0;
            const bool wasDown = (delivered.active_slots & bit) != 0;
            const struct elden_touch_contact &c = isDown ? frame.contacts[slot] : delivered.contacts[slot];

            const IOFixed xFix = coordToFixed(c.x, ELDEN_TOUCH_MAX_X);
            const IOFixed yFix = coordToFixed(c.y, ELDEN_TOUCH_MAX_Y);
            const uint32_t xUm = (uint32_t)(((uint64_t)(c.x > ELDEN_TOUCH_MAX_X ? ELDEN_TOUCH_MAX_X : c.x) * kPanelWidthUm) / ELDEN_TOUCH_MAX_X);
            const uint32_t yUm = (uint32_t)(((uint64_t)(c.y > ELDEN_TOUCH_MAX_Y ? ELDEN_TOUCH_MAX_Y : c.y) * kPanelHeightUm) / ELDEN_TOUCH_MAX_Y);

            const uint32_t edgeFlags = computeEdgeFlags(slot, isDown, wasDown, xUm, yUm);

            uint32_t childMask = edgeFlags;
            if (isDown != wasDown) {
                childMask |= kMaskTouch | kMaskRange;
            }
            if (isDown && (!wasDown || xFix != slotState[slot].lastX || yFix != slotState[slot].lastY)) {
                childMask |= kMaskPosition;
            }

            IOHIDEvent *child = IOHIDEvent::digitizerEvent(
                ts, slot + 1u, kIOHIDDigitizerTransducerTypeFinger, isDown, 0, xFix, yFix, 0, 0, 0, 0, 0);
            if (!child) {
                parent->release();
                failedEvents = failedEvents + 1;
                IOLockUnlock(deliverLock);
                return kIOReturnNoMemory;
            }
            child->setIntegerValue(kIOHIDEventFieldDigitizerIndex, (SInt32)(slot + 1u));
            child->setIntegerValue(kIOHIDEventFieldDigitizerIdentity, 2); // finger transducer identity
            child->setIntegerValue(kIOHIDEventFieldDigitizerRange, isDown ? 1 : 0);
            child->setIntegerValue(kIOHIDEventFieldDigitizerTouch, isDown ? 1 : 0);
            child->setIntegerValue(kIOHIDEventFieldDigitizerIsDisplayIntegrated, 1);
            child->setIntegerValue(kIOHIDEventFieldDigitizerEventMask, (SInt32)childMask);

            const IOFixed radius = widthToRadiusMmFixed(c.width);
            child->setFixedValue(kIOHIDEventFieldDigitizerMajorRadius, radius);
            child->setFixedValue(kIOHIDEventFieldDigitizerMinorRadius, radius);

            parent->appendChild(child);
            child->release();

            if (isDown) {
                anyTouch = true;
                anyRange = true;
                sumTouchX += xFix;
                sumTouchY += yFix;
                ++touchCount;
                slotState[slot].lastX = xFix;
                slotState[slot].lastY = yFix;
                if (slotState[slot].startEdges != 0u) anyActiveEdge = true;
                if (wasDown) {
                    const uint32_t dx = xUm >= slotState[slot].startXUm ? (xUm - slotState[slot].startXUm) : (slotState[slot].startXUm - xUm);
                    const uint32_t dy = yUm >= slotState[slot].startYUm ? (yUm - slotState[slot].startYUm) : (slotState[slot].startYUm - yUm);
                    if (dx + dy >= 2000u) movedBeyondTap = true;
                }
                if (!wasDown) begun = begun + 1;
            } else {
                slotState[slot] = {};
                lifts = lifts + 1;
            }
            childMaskUnion |= childMask;
            childEdgeUnion |= edgeFlags;
        }

        const IOFixed prevCX = centroidX, prevCY = centroidY;
        if (touchCount > 0) {
            centroidX = static_cast<IOFixed>(sumTouchX / (int64_t)touchCount);
            centroidY = static_cast<IOFixed>(sumTouchY / (int64_t)touchCount);
        }

        uint32_t parentMask = childMaskUnion | childEdgeUnion;
        if (anyTouch != prevAnyTouch) parentMask |= kMaskTouch;
        if (anyRange != prevAnyRange) parentMask |= kMaskRange;
        if (anyRange && (centroidX != prevCX || centroidY != prevCY)) parentMask |= kMaskPosition;

        parent->setFixedValue(kIOHIDEventFieldDigitizerX, centroidX);
        parent->setFixedValue(kIOHIDEventFieldDigitizerY, centroidY);
        parent->setIntegerValue(kIOHIDEventFieldDigitizerRange, anyRange ? 1 : 0);
        parent->setIntegerValue(kIOHIDEventFieldDigitizerTouch, anyTouch ? 1 : 0);
        parent->setIntegerValue(kIOHIDEventFieldDigitizerEventMask, (SInt32)parentMask);
        parent->setIntegerValue(kIOHIDEventFieldDigitizerChildEventMask, (SInt32)childMaskUnion);

        const bool wasAnyTouch = prevAnyTouch;
        bool callGestureBoost = false;
        uint32_t gestureKind = 0u, gestureHoldMs = 0u;
        if (!wasAnyTouch && anyTouch) {
            gestureMovedOrEdge = (childEdgeUnion != 0u);
            callGestureBoost = true;
            gestureKind = (childEdgeUnion != 0u) ? 2u /* A830GestureEdge */ : 0u /* A830GestureTap */;
            gestureHoldMs = (childEdgeUnion != 0u) ? 500u : 260u;
        } else if (anyTouch) {
            if (anyActiveEdge || movedBeyondTap) {
                gestureMovedOrEdge = true;
                callGestureBoost = true;
                gestureKind = anyActiveEdge ? 2u /* A830GestureEdge */ : 1u /* A830GestureDrag */;
                gestureHoldMs = anyActiveEdge ? 450u : 350u;
            }
        } else if (wasAnyTouch && !anyTouch) {
            if (gestureMovedOrEdge) {
                callGestureBoost = true;
                gestureKind = 3u /* A830GestureFling */;
                gestureHoldMs = 450u;
            }
            gestureMovedOrEdge = false;
        }

        delivered = frame;
        __atomic_store_n(&prevAnyTouch, anyTouch, __ATOMIC_RELEASE);
        prevAnyRange = anyRange;
        okEvents = okEvents + 1;
        if (touchCount >= 2u) multi = multi + 1;
        // Release deliverLock before dispatchEvent(): IOHIDEventService::dispatchEvent() is thread-safe
        // (acquires its own _clientDictLock and UserClient::_commandGate directly on the calling NCC0
        // core-3 pollThread), avoiding nested inputLoop->runAction() double-gating and lock-order hazards.
        IOLockUnlock(deliverLock);

        if (callGestureBoost) {
            elden_a830_gesture_boost(gestureKind, gestureHoldMs);
        }
        dispatchEvent(parent, 0);
        parent->release();
        return kIOReturnSuccess;
    }

public:
    bool isIdle() const { return !__atomic_load_n(&prevAnyTouch, __ATOMIC_ACQUIRE); }

    int deliver(const struct elden_touch_frame *frame, uint64_t timestamp) {
        if (!deliverLock || !frame) return kIOReturnNotReady;
        return send(*frame, timestamp);
    }

    void counters(uint32_t out[5]) const {
        out[0] = okEvents;
        out[1] = failedEvents;
        out[2] = begun;
        out[3] = lifts;
        out[4] = multi;
    }

    IOWorkLoop *getWorkLoop() const override { return inputLoop; }

protected:
    bool handleStart(IOService *provider) override {
        if (!IOHIDEventService::handleStart(provider)) return false;
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;
        deliverLock = IOLockAlloc();
        if (!deliverLock) return false;

        transportStr = OSString::withCString("SPI");
        productStr = OSString::withCString("Elden Touch Screen");
        usagePairs = OSArray::withCapacity(1);
        OSDictionary *pair = OSDictionary::withCapacity(2);
        OSNumber *up = OSNumber::withNumber(0x0du, 32);
        OSNumber *u  = OSNumber::withNumber(0x04u, 32);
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

        edgeMarginUm     = svcBootArg("touch-edge-um", 4500u);
        cornerMarginUm   = svcBootArg("touch-corner-um", 0u);
        edgeLock         = svcBootArg("touch-edge-lock", 0u);
        reportIntervalUs = svcBootArg("touch-interval-us", 4167u);
        const bool publishSurface = svcBootArg("touch-surface", 1u) != 0;

        if (!setProperty("Built-In", kOSBooleanTrue)) return false;
        if (!setProperty("DisplayIntegrated", kOSBooleanTrue)) return false;
        if (!setProperty("HIDDefaultBehavior", kOSBooleanTrue)) return false;
        if (!setProperty("PrimaryUsagePage", (unsigned long long)0x0du, 32)) return false;
        if (!setProperty("PrimaryUsage", (unsigned long long)0x04u, 32)) return false;

        if (publishSurface) {
            OSDictionary *dims = OSDictionary::withCapacity(2);
            OSNumber *w = OSNumber::withNumber((unsigned long long)kSurfaceWidthFixed, 32);
            OSNumber *h = OSNumber::withNumber((unsigned long long)kSurfaceHeightFixed, 32);
            if (dims && w && h) {
                dims->setObject("Width", w);
                dims->setObject("Height", h);
                setProperty("SurfaceDimensions", dims);
            }
            OSSafeReleaseNULL(h);
            OSSafeReleaseNULL(w);
            OSSafeReleaseNULL(dims);
        }
        return true;
    }

    void handleStop(IOService *provider) override {
        IOHIDEventService::handleStop(provider);
    }

    void free() override {
        OSSafeReleaseNULL(usagePairs);
        OSSafeReleaseNULL(productStr);
        OSSafeReleaseNULL(transportStr);
        if (deliverLock) { IOLockFree(deliverLock); deliverLock = nullptr; }
        OSSafeReleaseNULL(inputLoop);
        IOHIDEventService::free();
    }

    OSString *getTransport() override { return transportStr; }
    OSString *getProduct() override { return productStr; }
    OSArray *getReportElements() override { return nullptr; }
    OSArray *getDeviceUsagePairs() override { return usagePairs; }
    UInt32 getReportInterval() override { return reportIntervalUs; }
    UInt32 getPrimaryUsagePage() override { return 0x0du; }
    UInt32 getPrimaryUsage() override { return 0x04u; }
};

OSDefineMetaClassAndStructors(EldenTouchService, IOHIDEventService)

extern "C" int elden_touch_service_register(void) {
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return -1;
    elden_touch_service_static_init();
    return (int)OSMetaClass::postModLoad(handle);
}

extern "C" IOService *elden_touch_service_create(void) {
    auto *svc = new EldenTouchService;
    if (!svc) return nullptr;
    if (!svc->metaCast("IOHIDEventService") || !svc->init()) {
        svc->release();
        return nullptr;
    }
    return svc;
}

extern "C" void elden_cpugov_wake_kick(void) __attribute__((weak_import));
extern "C" void elden_display_note_touch_wake(void) __attribute__((weak_import));

extern "C" int elden_touch_service_deliver(IOService *service, const struct elden_touch_frame *frame, uint64_t timestamp) {
    auto *self = OSDynamicCast(EldenTouchService, service);
    if (frame && frame->active_slots) {
        __atomic_fetch_add(&pagani_input_touch_events, 1u, __ATOMIC_RELAXED);
        adreno830_dcvs_touch();
        if (self && self->isIdle() && &elden_display_note_touch_wake) {
            elden_display_note_touch_wake();
        }
        if (&elden_cpugov_wake_kick) {
            static uint64_t lastKickTicks = 0;
            const uint64_t now = mach_absolute_time();
            const uint64_t prev = __atomic_load_n(&lastKickTicks, __ATOMIC_RELAXED);
            if (!prev || now < prev || (now - prev) >= 960000ULL) {
                __atomic_store_n(&lastKickTicks, now, __ATOMIC_RELAXED);
                elden_cpugov_wake_kick();
            }
        }
    }
    return self ? self->deliver(frame, timestamp) : (int)kIOReturnBadArgument;
}

extern "C" void elden_touch_service_counters(IOService *service, uint32_t out[5]) {
    auto *self = OSDynamicCast(EldenTouchService, service);
    if (self) self->counters(out);
    else for (unsigned i = 0; i < 5; ++i) out[i] = 0;
}

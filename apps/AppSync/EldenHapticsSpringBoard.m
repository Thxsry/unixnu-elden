// SPDX-License-Identifier: BSD-2-Clause-Patent
// Global SpringBoard UIKit / Keyboard / CoreHaptics tactile bridge for TB322FC Dual AW86937.
// Compiled into UniXNUAppSync.dylib (links Foundation ONLY — zero UIKit link dependency!).
// Activates ONLY inside com.apple.springboard, where UIKit is already loaded in-process.
// Dispatches non-blocking loopback UDP datagrams to unixnu-appinstd (127.0.0.1:18081),
// which applies user Settings (enabled, keyboardEnabled, strength, channel, playMode) and
// triggers kern.elden_haptics with zero main-thread blocking and zero Seatbelt hazards.
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdint.h>
#include <time.h>

#import "../../drivers/haptics-p2/ui/EldenHapticsClient.h"

typedef struct {
    double x;
    double y;
} EldenCGPoint;

enum {
    kEldenControlEventValueChanged = (1UL << 12),
};

static void (*gOrigImpactLoc)(id, SEL, double, EldenCGPoint) = NULL;
static void (*gOrigImpactPlain)(id, SEL) = NULL;
static void (*gOrigImpactInt)(id, SEL, double) = NULL;
static void (*gOrigSelChanged)(id, SEL) = NULL;
static void (*gOrigSelChangedLoc)(id, SEL, EldenCGPoint) = NULL;
static void (*gOrigNotifOccurred)(id, SEL, NSInteger) = NULL;
static void (*gOrigNotifOccurredLoc)(id, SEL, NSInteger, EldenCGPoint) = NULL;
static void (*gOrigKbdAction)(id, SEL, NSInteger) = NULL;
static void (*gOrigSwitchSend)(id, SEL, NSUInteger) = NULL;

static uint64_t gLastHapticNs = 0;

static bool eldenDebounceNs(uint64_t minGapNs)
{
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t prev = __atomic_load_n(&gLastHapticNs, __ATOMIC_RELAXED);
    if (now > prev && (now - prev) < minGapNs) {
        return false;
    }
    __atomic_store_n(&gLastHapticNs, now, __ATOMIC_RELAXED);
    return true;
}

static const char *eldenPatternForImpact(id gen, double intensity)
{
    NSString *style = nil;
    if ([gen respondsToSelector:@selector(_styleString)]) {
        style = ((NSString *(*)(id, SEL))objc_msgSend)(gen, @selector(_styleString));
    }
    if ([style isKindOfClass:[NSString class]]) {
        if ([style containsString:@"heavy"] || [style containsString:@"Heavy"]) return "play:heavy";
        if ([style containsString:@"rigid"] || [style containsString:@"Rigid"]) return "play:rigid";
        if ([style containsString:@"soft"]  || [style containsString:@"Soft"])  return "play:soft";
        if ([style containsString:@"light"] || [style containsString:@"Light"]) return "play:light";
        if ([style containsString:@"medium"]|| [style containsString:@"Medium"])return "play:medium";
    }
    if (intensity > 0.0 && intensity <= 0.45) return "play:light";
    if (intensity >= 0.85) return "play:heavy";
    return "play:medium";
}

static void eldenImpactOccurredLoc(id self, SEL _cmd, double intensity, EldenCGPoint loc)
{
    if (eldenDebounceNs(20000000ULL)) {
        eldenHapticsSendUdp(eldenPatternForImpact(self, intensity));
    }
    if (gOrigImpactLoc) gOrigImpactLoc(self, _cmd, intensity, loc);
}

static void eldenImpactOccurredPlain(id self, SEL _cmd)
{
    if (eldenDebounceNs(20000000ULL)) {
        eldenHapticsSendUdp(eldenPatternForImpact(self, 1.0));
    }
    if (gOrigImpactPlain) gOrigImpactPlain(self, _cmd);
}

static void eldenImpactOccurredInt(id self, SEL _cmd, double intensity)
{
    if (eldenDebounceNs(20000000ULL)) {
        eldenHapticsSendUdp(eldenPatternForImpact(self, intensity));
    }
    if (gOrigImpactInt) gOrigImpactInt(self, _cmd, intensity);
}

static void eldenSelectionChanged(id self, SEL _cmd)
{
    if (eldenDebounceNs(18000000ULL)) {
        eldenHapticsSendUdp("play:selection");
    }
    if (gOrigSelChanged) gOrigSelChanged(self, _cmd);
}

static void eldenSelectionChangedLoc(id self, SEL _cmd, EldenCGPoint loc)
{
    if (eldenDebounceNs(18000000ULL)) {
        eldenHapticsSendUdp("play:selection");
    }
    if (gOrigSelChangedLoc) gOrigSelChangedLoc(self, _cmd, loc);
}

static void eldenNotifOccurred(id self, SEL _cmd, NSInteger type)
{
    if (eldenDebounceNs(25000000ULL)) {
        if (type == 0) eldenHapticsSendUdp("play:success");
        else if (type == 1) eldenHapticsSendUdp("play:warning");
        else eldenHapticsSendUdp("play:error");
    }
    if (gOrigNotifOccurred) gOrigNotifOccurred(self, _cmd, type);
}

static void eldenNotifOccurredLoc(id self, SEL _cmd, NSInteger type, EldenCGPoint loc)
{
    if (eldenDebounceNs(25000000ULL)) {
        if (type == 0) eldenHapticsSendUdp("play:success");
        else if (type == 1) eldenHapticsSendUdp("play:warning");
        else eldenHapticsSendUdp("play:error");
    }
    if (gOrigNotifOccurredLoc) gOrigNotifOccurredLoc(self, _cmd, type, loc);
}

static void eldenKbdActionOccurred(id self, SEL _cmd, NSInteger action)
{
    if (eldenDebounceNs(18000000ULL)) {
        eldenHapticsSendUdp("play:kbd");
    }
    if (gOrigKbdAction) gOrigKbdAction(self, _cmd, action);
}

static void eldenSbSwitchSendActions(id self, SEL _cmd, NSUInteger events)
{
    if ((events & kEldenControlEventValueChanged) && eldenDebounceNs(20000000ULL)) {
        eldenHapticsSendUdp("play:light");
    }
    if (gOrigSwitchSend) gOrigSwitchSend(self, _cmd, events);
}

static void eldenClearLegacyNoAutoLockOnce(void)
{
    CFStringRef dom = CFSTR("com.apple.springboard");
    Boolean exists = false;
    (void)CFPreferencesGetAppBooleanValue(CFSTR("EldenAutoLockMigrated"), dom, &exists);
    if (exists) {
        return;
    }
    CFPreferencesSetAppValue(CFSTR("SBDisableAutoDim"), NULL, dom);
    CFPreferencesSetAppValue(CFSTR("SBDisableIdleSleep"), NULL, dom);
    CFPreferencesSetAppValue(CFSTR("SBDontDimOrLockOnAC"), NULL, dom);
    CFPreferencesSetAppValue(CFSTR("EldenAutoLockMigrated"), kCFBooleanTrue, dom);
    CFPreferencesAppSynchronize(dom);
}

__attribute__((constructor))
static void eldenInstallSpringBoardHaptics(void)
{
    @autoreleasepool {
        NSString *bid = [[NSBundle mainBundle] bundleIdentifier];
        if (![bid isEqualToString:@"com.apple.springboard"]) {
            return;
        }
        eldenClearLegacyNoAutoLockOnce();
        Class impCls = objc_lookUpClass("UIImpactFeedbackGenerator");
        if (impCls) {
            Method mLoc = class_getInstanceMethod(impCls, @selector(_impactOccurredWithIntensity:atLocation:));
            if (mLoc) {
                gOrigImpactLoc = (void (*)(id, SEL, double, EldenCGPoint))method_getImplementation(mLoc);
                method_setImplementation(mLoc, (IMP)eldenImpactOccurredLoc);
            } else {
                Method m1 = class_getInstanceMethod(impCls, @selector(impactOccurred));
                if (m1) {
                    gOrigImpactPlain = (void (*)(id, SEL))method_getImplementation(m1);
                    method_setImplementation(m1, (IMP)eldenImpactOccurredPlain);
                }
                Method m2 = class_getInstanceMethod(impCls, @selector(impactOccurredWithIntensity:));
                if (m2) {
                    gOrigImpactInt = (void (*)(id, SEL, double))method_getImplementation(m2);
                    method_setImplementation(m2, (IMP)eldenImpactOccurredInt);
                }
            }
        }
        Class selCls = objc_lookUpClass("UISelectionFeedbackGenerator");
        if (selCls) {
            Method mLoc = class_getInstanceMethod(selCls, @selector(_selectionChangedAtLocation:));
            if (mLoc) {
                gOrigSelChangedLoc = (void (*)(id, SEL, EldenCGPoint))method_getImplementation(mLoc);
                method_setImplementation(mLoc, (IMP)eldenSelectionChangedLoc);
            } else {
                Method m = class_getInstanceMethod(selCls, @selector(selectionChanged));
                if (m) {
                    gOrigSelChanged = (void (*)(id, SEL))method_getImplementation(m);
                    method_setImplementation(m, (IMP)eldenSelectionChanged);
                }
            }
        }
        Class notifCls = objc_lookUpClass("UINotificationFeedbackGenerator");
        if (notifCls) {
            Method mLoc = class_getInstanceMethod(notifCls, @selector(_privateNotificationOccurred:atLocation:));
            if (mLoc) {
                gOrigNotifOccurredLoc = (void (*)(id, SEL, NSInteger, EldenCGPoint))method_getImplementation(mLoc);
                method_setImplementation(mLoc, (IMP)eldenNotifOccurredLoc);
            } else {
                Method m = class_getInstanceMethod(notifCls, @selector(notificationOccurred:));
                if (m) {
                    gOrigNotifOccurred = (void (*)(id, SEL, NSInteger))method_getImplementation(m);
                    method_setImplementation(m, (IMP)eldenNotifOccurred);
                }
            }
        }
        Class kbdCls = objc_lookUpClass("_UIKeyboardFeedbackGenerator");
        if (kbdCls) {
            Method m = class_getInstanceMethod(kbdCls, @selector(actionOccurred:));
            if (m) {
                gOrigKbdAction = (void (*)(id, SEL, NSInteger))method_getImplementation(m);
                method_setImplementation(m, (IMP)eldenKbdActionOccurred);
            }
        }
        Class swCls = objc_lookUpClass("UISwitch");
        if (swCls) {
            Method m = class_getInstanceMethod(swCls, @selector(sendActionsForControlEvents:));
            if (m) {
                gOrigSwitchSend = (void (*)(id, SEL, NSUInteger))method_getImplementation(m);
                method_setImplementation(m, (IMP)eldenSbSwitchSendActions);
            }
        }
    }
}

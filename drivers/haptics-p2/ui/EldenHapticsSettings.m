// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native iPadOS Settings -> Sounds & Haptics UI extension for Lenovo Legion Y700 Gen 4 (TB322FC).
// Loaded via @loader_path/EldenHapticsSettings.dylib inside SoundsAndHaptics.bundle (Preferences only).
// Injects native PSListController specifiers into SHSSoundsPrefController for dual AW86937 LRA control
// and wires Settings switch/control tactile feedback over loopback UDP to unixnu-appinstd.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <string.h>

#import "EldenHapticsClient.h"

// Native iOS Preferences.framework PSCellType values
enum {
    kPSGroupCell    = 0,
    kPSLinkListCell = 2,
    kPSSwitchCell   = 6,
    kPSButtonCell   = 13,
};

static id (*gOrigSpecifiers)(id, SEL) = NULL;
static void (*gOrigViewWillAppear)(id, SEL, BOOL) = NULL;
static void (*gOrigSetPlayKbdSound)(id, SEL, id, id) = NULL;
static void (*gOrigSetPlayLockSound)(id, SEL, id, id) = NULL;
static void (*gOrigSwitchSendActions)(id, SEL, UIControlEvents) = NULL;

static EldenHapticsConfig gCfg;
static BOOL gCfgLoaded = NO;

static BOOL eldenIsZhLocale(void)
{
    NSArray<NSString *> *langs = [NSLocale preferredLanguages];
    NSString *first = langs.count ? langs[0] : @"";
    return [first hasPrefix:@"zh"];
}

static void eldenEnsureCfgLoaded(void)
{
    if (!gCfgLoaded) {
        gCfg = eldenHapticsLoadConfig();
        gCfgLoaded = YES;
    }
}

static void eldenSaveAndSyncCfg(void)
{
    // Sync immediately to root daemon (which atomically persists the plist as 0644 and updates live state).
    eldenHapticsPushConfig(gCfg);
}

// --- Target object for Settings PSSpecifier callbacks ---
@interface EldenHapticsPrefTarget : NSObject
+ (instancetype)sharedTarget;
- (id)getSystemHaptics:(id)specifier;
- (void)setSystemHaptics:(id)value specifier:(id)specifier;
- (id)getKeyboardHaptics:(id)specifier;
- (void)setKeyboardHaptics:(id)value specifier:(id)specifier;
- (id)getStrength:(id)specifier;
- (void)setStrength:(id)value specifier:(id)specifier;
- (id)getChannel:(id)specifier;
- (void)setChannel:(id)value specifier:(id)specifier;
- (id)getPlayMode:(id)specifier;
- (void)setPlayMode:(id)value specifier:(id)specifier;
- (void)testStereoHaptics:(id)specifier;
@end

@implementation EldenHapticsPrefTarget

+ (instancetype)sharedTarget
{
    static EldenHapticsPrefTarget *sTarget = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        sTarget = [[EldenHapticsPrefTarget alloc] init];
    });
    return sTarget;
}

- (id)getSystemHaptics:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    return @(gCfg.enabled);
}

- (void)setSystemHaptics:(id)value specifier:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    gCfg.enabled = [value boolValue];
    eldenSaveAndSyncCfg();
    if (gCfg.enabled) {
        eldenHapticsSendUdp("test:medium");
    } else {
        eldenHapticsSendUdp("stop");
    }
}

- (id)getKeyboardHaptics:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    return @(gCfg.keyboardEnabled);
}

- (void)setKeyboardHaptics:(id)value specifier:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    gCfg.keyboardEnabled = [value boolValue];
    eldenSaveAndSyncCfg();
    if (gCfg.keyboardEnabled) {
        eldenHapticsSendUdp("test:selection");
    }
}

- (id)getStrength:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    if (gCfg.strength <= 50) return @(40);
    if (gCfg.strength <= 85) return @(75);
    return @(100);
}

- (void)setStrength:(id)value specifier:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    int s = [value intValue];
    if (s < 20) s = 40;
    if (s > 100) s = 100;
    gCfg.strength = s;
    eldenSaveAndSyncCfg();
    eldenHapticsSendUdp("test:medium");
}

- (id)getChannel:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    return @(gCfg.channel);
}

- (void)setChannel:(id)value specifier:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    int c = [value intValue];
    if (c < 1 || c > 3) c = 3;
    gCfg.channel = c;
    eldenSaveAndSyncCfg();
    if (c == 1) eldenHapticsSendUdp("test:left");
    else if (c == 2) eldenHapticsSendUdp("test:right");
    else eldenHapticsSendUdp("test:medium");
}

- (id)getPlayMode:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    return @(gCfg.playMode);
}

- (void)setPlayMode:(id)value specifier:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    int m = [value intValue];
    if (m < 0 || m > 2) m = 1;
    gCfg.playMode = m;
    eldenSaveAndSyncCfg();
    eldenHapticsSendUdp("test:rigid");
}

- (void)testStereoHaptics:(id)specifier __unused
{
    eldenEnsureCfgLoaded();
    eldenHapticsSendUdp("test:sweep");
}

@end

// --- Helper to construct PSSpecifier dynamically without private headers ---
static id makeSpecifier(Class specCls, NSString *name, id target,
                        SEL setter, SEL getter, Class detail,
                        NSInteger cell, Class edit)
{
    typedef id (*MakeFn)(id, SEL, NSString *, id, SEL, SEL, Class, NSInteger, Class);
    MakeFn fn = (MakeFn)objc_msgSend;
    return fn(specCls,
              @selector(preferenceSpecifierNamed:target:set:get:detail:cell:edit:),
              name, target, setter, getter, detail, cell, edit);
}

static void specSetProp(id spec, id value, NSString *key)
{
    typedef void (*PropFn)(id, SEL, id, NSString *);
    ((PropFn)objc_msgSend)(spec, @selector(setProperty:forKey:), value, key);
}

static void specSetValuesTitles(id spec, NSArray *values, NSArray *titles)
{
    typedef void (*ValFn)(id, SEL, NSArray *, NSArray *);
    ((ValFn)objc_msgSend)(spec, @selector(setValues:titles:), values, titles);
}

static NSArray *buildHapticsSpecifiers(void)
{
    Class specCls = objc_getClass("PSSpecifier");
    Class listItemsCls = objc_getClass("PSListItemsController");
    if (!specCls) return @[];

    // Reload from disk each time Sounds page builds specifiers so external changes reflect cleanly.
    gCfg = eldenHapticsLoadConfig();
    gCfgLoaded = YES;

    BOOL zh = eldenIsZhLocale();
    id target = [EldenHapticsPrefTarget sharedTarget];
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:7];

    // Group header + footer
    typedef id (*GroupFn)(id, SEL, NSString *, NSString *);
    id group = ((GroupFn)objc_msgSend)(specCls, @selector(groupSpecifierWithID:name:),
                                       @"ELDEN_HAPTICS_GROUP",
                                       zh ? @"触感与振动" : @"Haptics & Vibration");
    if (!group) {
        group = makeSpecifier(specCls, zh ? @"触感与振动" : @"Haptics & Vibration",
                              nil, NULL, NULL, Nil, kPSGroupCell, Nil);
        specSetProp(group, @"ELDEN_HAPTICS_GROUP", @"id");
    }
    specSetProp(group,
                zh ? @"双 X 轴线性马达（AW86937）系统与键盘触感反馈控制，修改即时生效。"
                   : @"Dual X-axis linear motor (AW86937) haptics and vibration controls.",
                @"footerText");
    [out addObject:group];

    // 1. System Haptics switch
    id sysSw = makeSpecifier(specCls,
                             zh ? @"系统触感反馈" : @"System Haptics",
                             target,
                             @selector(setSystemHaptics:specifier:),
                             @selector(getSystemHaptics:),
                             Nil, kPSSwitchCell, Nil);
    specSetProp(sysSw, @"ELDEN_SYSTEM_HAPTICS", @"id");
    specSetProp(sysSw, @YES, @"enabled");
    [out addObject:sysSw];

    // 2. Keyboard Haptics switch
    id kbdSw = makeSpecifier(specCls,
                             zh ? @"键盘触感反馈" : @"Keyboard Haptics",
                             target,
                             @selector(setKeyboardHaptics:specifier:),
                             @selector(getKeyboardHaptics:),
                             Nil, kPSSwitchCell, Nil);
    specSetProp(kbdSw, @"ELDEN_KEYBOARD_HAPTICS", @"id");
    specSetProp(kbdSw, @YES, @"enabled");
    [out addObject:kbdSw];

    // 3. Haptic Strength list picker
    if (listItemsCls) {
        id strSpec = makeSpecifier(specCls,
                                   zh ? @"触感强度" : @"Haptic Strength",
                                   target,
                                   @selector(setStrength:specifier:),
                                   @selector(getStrength:),
                                   listItemsCls, kPSLinkListCell, Nil);
        specSetProp(strSpec, @"ELDEN_HAPTICS_STRENGTH", @"id");
        specSetValuesTitles(strSpec,
                            @[@40, @75, @100],
                            zh ? @[@"轻", @"中", @"强"] : @[@"Light", @"Medium", @"Strong"]);
        [out addObject:strSpec];

        // 4. Dual Actuator Channel picker
        id chSpec = makeSpecifier(specCls,
                                  zh ? @"线性马达声道" : @"Actuator Channel",
                                  target,
                                  @selector(setChannel:specifier:),
                                  @selector(getChannel:),
                                  listItemsCls, kPSLinkListCell, Nil);
        specSetProp(chSpec, @"ELDEN_HAPTICS_CHANNEL", @"id");
        specSetValuesTitles(chSpec,
                            @[@3, @1, @2],
                            zh ? @[@"双马达（立体声）", @"仅左马达", @"仅右马达"]
                               : @[@"Dual (Stereo)", @"Left Only", @"Right Only"]);
        [out addObject:chSpec];

        // 5. Waveform Engine picker
        id modeSpec = makeSpecifier(specCls,
                                    zh ? @"振动质感" : @"Waveform Feel",
                                    target,
                                    @selector(setPlayMode:specifier:),
                                    @selector(getPlayMode:),
                                    listItemsCls, kPSLinkListCell, Nil);
        specSetProp(modeSpec, @"ELDEN_HAPTICS_MODE", @"id");
        specSetValuesTitles(modeSpec,
                            @[@1, @2],
                            zh ? @[@"清脆脉冲（RAM）", @"柔和共振（CONT）"]
                               : @[@"Crisp Click (RAM)", @"Soft Pulse (CONT)"]);
        [out addObject:modeSpec];
    }

    // 6. Test Stereo Haptics button
    id testBtn = makeSpecifier(specCls,
                               zh ? @"测试双线性马达（左 → 右）" : @"Test Dual Haptics (L → R)",
                               target, NULL, NULL, Nil, kPSButtonCell, Nil);
    specSetProp(testBtn, @"ELDEN_HAPTICS_TEST", @"id");
    typedef void (*BtnFn)(id, SEL, SEL);
    ((BtnFn)objc_msgSend)(testBtn, @selector(setButtonAction:), @selector(testStereoHaptics:));
    [out addObject:testBtn];

    return out;
}

static id eldenSoundsSpecifiers(id self, SEL _cmd)
{
    id result = gOrigSpecifiers ? gOrigSpecifiers(self, _cmd) : nil;
    if (![result isKindOfClass:[NSArray class]]) {
        return result;
    }
    NSArray *arr = (NSArray *)result;
    // Check if already injected
    typedef id (*PropGetFn)(id, SEL, NSString *);
    for (id sp in arr) {
        if ([sp respondsToSelector:@selector(propertyForKey:)]) {
            id sid = ((PropGetFn)objc_msgSend)(sp, @selector(propertyForKey:), @"id");
            if ([sid isKindOfClass:[NSString class]] &&
                [(NSString *)sid isEqualToString:@"ELDEN_HAPTICS_GROUP"]) {
                return result;
            }
        }
    }

    NSArray *hapticSpecs = buildHapticsSpecifiers();
    if (!hapticSpecs.count) return result;

    // Insert right after the volume slider (or before SOUND_SWITCHES, else at index 0/end)
    // so Haptics & Vibration is immediately visible near the top of Settings -> Sounds!
    NSUInteger insertIdx = NSNotFound;
    for (NSUInteger i = 0; i < arr.count; ++i) {
        id sp = arr[i];
        if (![sp respondsToSelector:@selector(propertyForKey:)]) continue;
        id sid = ((PropGetFn)objc_msgSend)(sp, @selector(propertyForKey:), @"id");
        id label = ((PropGetFn)objc_msgSend)(sp, @selector(propertyForKey:), @"label");
        if (([sid isKindOfClass:[NSString class]] &&
             ([(NSString *)sid isEqualToString:@"SOUNDS_ALERT_GROUP"] ||
              [(NSString *)sid isEqualToString:@"SOUND_SWITCHES"])) ||
            ([label isKindOfClass:[NSString class]] &&
             [(NSString *)label isEqualToString:@"Text_Messages"])) {
            insertIdx = i;
            break;
        }
    }
    if (insertIdx == NSNotFound) {
        insertIdx = MIN((NSUInteger)2, arr.count);
    }

    if ([result isKindOfClass:[NSMutableArray class]]) {
        NSMutableArray *m = (NSMutableArray *)result;
        NSIndexSet *idxs = [NSIndexSet indexSetWithIndexesInRange:NSMakeRange(insertIdx, hapticSpecs.count)];
        [m insertObjects:hapticSpecs atIndexes:idxs];
        return m;
    }

    NSMutableArray *m = [arr mutableCopy];
    NSIndexSet *idxs = [NSIndexSet indexSetWithIndexesInRange:NSMakeRange(insertIdx, hapticSpecs.count)];
    [m insertObjects:hapticSpecs atIndexes:idxs];
    @try {
        [self setValue:m forKey:@"_specifiers"];
    } @catch (NSException *ex __unused) {
    }
    return m;
}

static void eldenSoundsViewWillAppear(id self, SEL _cmd, BOOL animated)
{
    if (gOrigViewWillAppear) {
        gOrigViewWillAppear(self, _cmd, animated);
    }
    if ([self isKindOfClass:[UIViewController class]]) {
        UIViewController *vc = (UIViewController *)self;
        vc.title = eldenIsZhLocale() ? @"声音与触感" : @"Sounds & Haptics";
    }
}

static void eldenSetPlayKbdSound(id self, SEL _cmd, id val, id spec)
{
    if (gOrigSetPlayKbdSound) gOrigSetPlayKbdSound(self, _cmd, val, spec);
    eldenHapticsSendUdp("play:selection");
}

static void eldenSetPlayLockSound(id self, SEL _cmd, id val, id spec)
{
    if (gOrigSetPlayLockSound) gOrigSetPlayLockSound(self, _cmd, val, spec);
    eldenHapticsSendUdp("play:selection");
}

static void eldenSwitchSendActions(id self, SEL _cmd, UIControlEvents events)
{
    if (events & UIControlEventValueChanged) {
        eldenHapticsSendUdp("play:light");
    }
    if (gOrigSwitchSendActions) {
        gOrigSwitchSendActions(self, _cmd, events);
    }
}

static bool installSoundsHooks(void)
{
    Class cls = objc_lookUpClass("SHSSoundsPrefController");
    if (!cls) return false;

    static dispatch_once_t installed;
    dispatch_once(&installed, ^{
        Method mSpec = class_getInstanceMethod(cls, @selector(specifiers));
        if (mSpec) {
            gOrigSpecifiers = (id (*)(id, SEL))method_getImplementation(mSpec);
            method_setImplementation(mSpec, (IMP)eldenSoundsSpecifiers);
        }
        Method mAppear = class_getInstanceMethod(cls, @selector(viewWillAppear:));
        if (mAppear) {
            gOrigViewWillAppear = (void (*)(id, SEL, BOOL))method_getImplementation(mAppear);
            method_setImplementation(mAppear, (IMP)eldenSoundsViewWillAppear);
        }
        Method mKbd = class_getInstanceMethod(cls, @selector(setPlayKeyboardSound:specifier:));
        if (mKbd) {
            gOrigSetPlayKbdSound = (void (*)(id, SEL, id, id))method_getImplementation(mKbd);
            method_setImplementation(mKbd, (IMP)eldenSetPlayKbdSound);
        }
        Method mLock = class_getInstanceMethod(cls, @selector(setPlayLockSound:specifier:));
        if (mLock) {
            gOrigSetPlayLockSound = (void (*)(id, SEL, id, id))method_getImplementation(mLock);
            method_setImplementation(mLock, (IMP)eldenSetPlayLockSound);
        }
        Class swCls = objc_lookUpClass("UISwitch");
        if (swCls) {
            Method mSw = class_getInstanceMethod(swCls, @selector(sendActionsForControlEvents:));
            if (mSw) {
                gOrigSwitchSendActions = (void (*)(id, SEL, UIControlEvents))method_getImplementation(mSw);
                method_setImplementation(mSw, (IMP)eldenSwitchSendActions);
            }
        }
    });
    return true;
}

__attribute__((constructor))
static void eldenLoadHapticsSettings(void)
{
    @autoreleasepool {
        if (strcmp(getprogname() ?: "", "Preferences") != 0) {
            return;
        }
        if (!installSoundsHooks()) {
            [[NSNotificationCenter defaultCenter] addObserverForName:NSBundleDidLoadNotification
                                                              object:nil
                                                               queue:nil
                                                          usingBlock:^(NSNotification *note __unused) {
                installSoundsHooks();
            }];
            dispatch_async(dispatch_get_main_queue(), ^{ installSoundsHooks(); });
        }
    }
}

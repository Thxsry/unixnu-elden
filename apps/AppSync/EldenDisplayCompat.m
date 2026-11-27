// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bypass SpringBoard's hardcoded 17-size iPad Classic Compatibility Mode table for native/universal
// iPad apps (UIDeviceFamily=2) on Elden's 1904x3040 / 1520x2432 (760x1216 pt) display so UIScreen.nativeBounds
// and bounds report true display metrics instead of falling back to 768x1024 (1536x2048).
// iPhone-only apps (!supportsType:2) continue using stock SpringBoard compatibility scaling untouched.
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>

static BOOL (*gOrigBypassesClassicMode)(id, SEL) = NULL;

static BOOL eldenBypassesClassicMode(id self, SEL _cmd)
{
    SEL supSel = @selector(_supportsApplicationType:);
    if ([self respondsToSelector:supSel]) {
        BOOL supportsIpad = ((BOOL (*)(id, SEL, NSUInteger))objc_msgSend)(self, supSel, 2);
        if (supportsIpad) {
            return YES;
        }
    }
    return gOrigBypassesClassicMode ? gOrigBypassesClassicMode(self, _cmd) : NO;
}

__attribute__((constructor))
static void eldenInstallDisplayCompat(void)
{
    @autoreleasepool {
        NSString *bid = [[NSBundle mainBundle] bundleIdentifier];
        if (![bid isEqualToString:@"com.apple.springboard"]) {
            return;
        }
        Class cls = objc_getClass("SBApplication");
        if (!cls) {
            return;
        }
        Method m = class_getInstanceMethod(cls, @selector(_bypassesClassicMode));
        if (!m) {
            return;
        }
        gOrigBypassesClassicMode = (BOOL (*)(id, SEL))method_getImplementation(m);
        method_setImplementation(m, (IMP)eldenBypassesClassicMode);
    }
}

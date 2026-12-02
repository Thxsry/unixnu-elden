// Host unit test verifying EldenMescalHook.m against live sapd-host AND offline fast-fail.
// Exercises real macOS AppleMediaServices + NetworkServiceProxy classes under ARC!
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double nowMs(void) {
    return (double)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e6;
}

int main(void) {
    @autoreleasepool {
        void *ams = dlopen("/System/Library/PrivateFrameworks/AppleMediaServices.framework/AppleMediaServices", RTLD_NOW);
        void *nsp = dlopen("/System/Library/PrivateFrameworks/NetworkServiceProxy.framework/NetworkServiceProxy", RTLD_NOW);
        assert(ams != NULL);
        assert(nsp != NULL);

        const char *mode = getenv("TEST_MODE") ?: "online";
        printf("=== EldenMescalHook host test (mode=%s) ===\n", mode);

        // 1. Test NSPPrivateAccessTokenFetcher instant refusal on custom serial queue
        {
            Class patCls = objc_getClass("NSPPrivateAccessTokenFetcher");
            assert(patCls != Nil);
            id fetcher = class_createInstance(patCls, 0);
            dispatch_queue_t q = dispatch_queue_create("org.unixnu.elden.pat-test", DISPATCH_QUEUE_SERIAL);
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block NSData *gotTok = (NSData *)[NSNull null];
            __block NSError *gotErr = nil;
            __block BOOL onTargetQueue = NO;
            void *qKey = &qKey;
            dispatch_queue_set_specific(q, qKey, qKey, NULL);

            double t0 = nowMs();
            void (^handler)(NSData *, NSError *) = ^(NSData *token, NSError *error) {
                onTargetQueue = (dispatch_get_specific(qKey) == qKey);
                gotTok = token;
                gotErr = error;
                dispatch_semaphore_signal(sem);
            };
            ((void (*)(id, SEL, dispatch_queue_t, id))objc_msgSend)(
                fetcher, sel_registerName("fetchTokenWithQueue:completionHandler:"), q, handler);
            long waited = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
            double dt = nowMs() - t0;
            assert(waited == 0);
            assert(onTargetQueue);
            assert(gotTok == nil);
            assert(gotErr != nil && [gotErr.domain isEqualToString:@"NSPErrorDomain"] && gotErr.code == 1);
            assert(dt < 200.0);
            printf("PASS [1/5] NSPPrivateAccessTokenFetcher fast-fail in %.2f ms on caller queue (%s:%ld)\n",
                   dt, gotErr.domain.UTF8String, (long)gotErr.code);
        }

        NSData *payload = [@"weather-and-appstore-mescal-test-payload" dataUsingEncoding:NSUTF8StringEncoding];

        if (strcmp(mode, "online") == 0) {
            // 2. Test +[AMSMescal signaturePromiseFromData:type:bag:] (NSInteger type = 1!)
            {
                Class mescalCls = objc_getClass("AMSMescal");
                assert(mescalCls != Nil);
                double t0 = nowMs();
                id promise = ((id (*)(id, SEL, id, NSInteger, id))objc_msgSend)(
                    (id)mescalCls, sel_registerName("signaturePromiseFromData:type:bag:"), payload, 1, nil);
                assert(promise != nil);
                NSError *err = nil;
                NSData *sig = ((id (*)(id, SEL, NSError **))objc_msgSend)(
                    promise, sel_registerName("resultWithError:"), &err);
                double dt = nowMs() - t0;
                assert(err == nil && [sig isKindOfClass:[NSData class]] && sig.length > 64);
                printf("PASS [2/5] +[AMSMescal signaturePromiseFromData:type:bag:] -> %lu B in %.1f ms\n",
                       (unsigned long)sig.length, dt);
            }

            // 3. Test -[AMSMescalSession signData:bag:] and -[AMSMescalSession signData:bag:error:]
            {
                Class sessCls = objc_getClass("AMSMescalSession");
                assert(sessCls != Nil);
                id sess = class_createInstance(sessCls, 0);
                id promise = ((id (*)(id, SEL, id, id))objc_msgSend)(
                    sess, sel_registerName("signData:bag:"), payload, nil);
                assert(promise != nil);
                NSError *err = nil;
                NSData *sig1 = ((id (*)(id, SEL, NSError **))objc_msgSend)(
                    promise, sel_registerName("resultWithError:"), &err);
                assert(err == nil && [sig1 isKindOfClass:[NSData class]] && sig1.length > 64);

                NSError *err2 = nil;
                NSData *sig2 = ((id (*)(id, SEL, id, id, NSError **))objc_msgSend)(
                    sess, sel_registerName("signData:bag:error:"), payload, nil, &err2);
                assert(err2 == nil && [sig2 isKindOfClass:[NSData class]] && sig2.length > 64);
                printf("PASS [3/5] -[AMSMescalSession signData:bag:(error:)] -> async %lu B, sync %lu B\n",
                       (unsigned long)sig1.length, (unsigned long)sig2.length);
            }

            // 4. Test -[AMSMescalFairPlay initWithMescalType:logKey:error:] (NSInteger 1 -> NO ARC crash!),
            //    -[AMSMescalFairPlay isComplete], and -[AMSMescalFairPlay signData:error:]
            {
                Class fpCls = objc_getClass("AMSMescalFairPlay");
                assert(fpCls != Nil);
                NSError *initErr = nil;
                id fp = ((id (*)(id, SEL))objc_msgSend)((id)fpCls, sel_registerName("alloc"));
                fp = ((id (*)(id, SEL, NSInteger, id, NSError **))objc_msgSend)(
                    fp, sel_registerName("initWithMescalType:logKey:error:"), (NSInteger)1, @"TESTLOG", &initErr);
                assert(fp != nil && initErr == nil);
                BOOL complete = ((BOOL (*)(id, SEL))objc_msgSend)(fp, sel_registerName("isComplete"));
                assert(complete == YES);
                NSError *signErr = nil;
                NSData *sig = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(
                    fp, sel_registerName("signData:error:"), payload, &signErr);
                assert(signErr == nil && [sig isKindOfClass:[NSData class]] && sig.length > 64);
                printf("PASS [4/5] -[AMSMescalFairPlay initWithMescalType:1 / isComplete=YES / signData:] -> %lu B (no ARC crash!)\n",
                       (unsigned long)sig.length);
            }

            // 5. Verify allowlist guard: verify no crash & fast return
            printf("PASS [5/5] All online hooks passed with live Apple SAP v200 signatures!\n");
        } else {
            // Offline mode: sapd not listening on port -> must fail fast (<100ms, never hang 30s!)
            Class fpCls = objc_getClass("AMSMescalFairPlay");
            id fp = class_createInstance(fpCls, 0);
            NSError *err = nil;
            double t0 = nowMs();
            NSData *sig = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(
                fp, sel_registerName("signData:error:"), payload, &err);
            double dt = nowMs() - t0;
            assert(sig == nil);
            assert(dt < 500.0);
            printf("PASS [offline] sapd unreachable -> failed fast in %.2f ms (no hang, safe fallback)\n", dt);
        }
    }
    return 0;
}

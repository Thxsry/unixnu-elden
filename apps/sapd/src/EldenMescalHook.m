// SPDX-License-Identifier: BSD-2-Clause-Patent
// On-device AMSMescal (SAP v200 via local sapd) + NSPPrivateAccessTokenFetcher fast-refusal hook
// for TB322FC iPadOS 27.2.1 (24B156).
//
// Links ONLY Foundation.framework (zero UIKit or private framework link dependencies).
// Activates STRICTLY inside allowlisted Apple media/store/weather/stocks processes; returns
// immediately with zero side effects in all other processes.
//
// Talks to local sapd (127.0.0.1:8099/sign) over raw POSIX loopback TCP with SO_NOSIGPIPE and
// bounded poll() timeouts (3s connect, 12s response) to avoid NSURLSession/ATS/AppSSO/CFNetwork
// re-entrancy or deadlock hazards inside AppStore / Weather / appstored / weatherd.

#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <os/log.h>
#include <TargetConditionals.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define ELDEN_SAPD_DEFAULT_PORT 8099
#define ELDEN_SAPD_CONNECT_TIMEOUT_MS 3000
#define ELDEN_SAPD_IO_TIMEOUT_MS 12000
#define ELDEN_SAPD_MAX_RESP_BYTES (64u * 1024u)

static os_log_t gMescalLog = NULL;
static atomic_bool gAmsHooked = false;
static atomic_bool gPatHooked = false;
static atomic_int gSignLogBudget = 8;
static atomic_int gErrLogBudget = 16;
static atomic_int gPatLogBudget = 4;

static void eldenConsoleLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void eldenConsoleLog(const char *fmt, ...)
{
#if TARGET_OS_IPHONE
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (fd >= 0) {
        (void)write(fd, buf, len);
        if (buf[len - 1] != '\n') (void)write(fd, "\n", 1);
        close(fd);
    }
#else
    (void)fmt;
#endif
}

static bool eldenProcessAllowed(const char *prog)
{
#if !TARGET_OS_IPHONE
    const char *force = getenv("ELDEN_MESCAL_FORCE_ENABLE");
    if (force != NULL && force[0] == '1') {
        return true;
    }
#endif
    if (prog == NULL || prog[0] == '\0') {
        return false;
    }
    static const char *const kAllowlist[] = {
        "Weather",
        "WeatherWidget",
        "weatherd",
        "com.apple.weatherkit.authservice",
        "AppStore",
        "appstored",
        "itunesstored",
        "Stocks",
        "StocksKitService",
        "amsaccountsd",
        "amsengagementd",
        "appstorecomponentsd",
        "storekitd",
        "storekitagent",
        "MobileStore",
    };
    for (size_t i = 0; i < sizeof(kAllowlist) / sizeof(kAllowlist[0]); ++i) {
        if (strcmp(prog, kAllowlist[i]) == 0) {
            return true;
        }
    }
    return false;
}

static uint16_t eldenSapdPort(void)
{
#if !TARGET_OS_IPHONE
    const char *env = getenv("ELDEN_SAPD_PORT");
    if (env != NULL && env[0] != '\0') {
        long p = strtol(env, NULL, 10);
        if (p > 0 && p <= 65535) {
            return (uint16_t)p;
        }
    }
#endif
    return ELDEN_SAPD_DEFAULT_PORT;
}

static uint64_t eldenNowMs(void)
{
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000ULL;
}

static bool eldenSendAll(int fd, const uint8_t *buf, size_t len, uint64_t deadlineMs)
{
    size_t sent = 0;
    while (sent < len) {
        uint64_t now = eldenNowMs();
        if (now >= deadlineMs) {
            return false;
        }
        int rem = (int)(deadlineMs - now);
        struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
        int prc = poll(&pfd, 1, rem);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (prc == 0) {
            return false;
        }
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        if (n == 0) {
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static NSData *eldenDecodeChunked(const uint8_t *src, size_t len)
{
    NSMutableData *out = [NSMutableData dataWithCapacity:len];
    size_t pos = 0;
    while (pos < len) {
        const uint8_t *crlf = (const uint8_t *)memmem(src + pos, len - pos, "\r\n", 2);
        if (crlf == NULL) {
            return nil;
        }
        size_t lineLen = (size_t)(crlf - (src + pos));
        if (lineLen == 0 || lineLen >= 32) {
            return nil;
        }
        char hexBuf[32];
        memcpy(hexBuf, src + pos, lineLen);
        hexBuf[lineLen] = '\0';
        char *semi = strchr(hexBuf, ';');
        if (semi) *semi = '\0';
        char *endp = NULL;
        unsigned long chunkLen = strtoul(hexBuf, &endp, 16);
        if (endp == hexBuf) {
            return nil;
        }
        pos = (size_t)(crlf - src) + 2;
        if (chunkLen == 0) {
            return out;
        }
        if (pos + chunkLen + 2 > len) {
            return nil;
        }
        [out appendBytes:(src + pos) length:chunkLen];
        pos += chunkLen + 2;
    }
    return out;
}

static NSData *eldenSapdSign(NSData *data)
{
    if (![data isKindOfClass:[NSData class]]) {
        return nil;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return nil;
    }

    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
        close(fd);
        return nil;
    }

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_len = sizeof(sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons(eldenSapdPort());
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    uint64_t t0 = eldenNowMs();
    int rc = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (rc < 0) {
        if (errno != EINPROGRESS) {
            int en = errno;
            close(fd);
            if (atomic_fetch_sub(&gErrLogBudget, 1) > 0) {
                os_log_error(gMescalLog, "sapd connect failed immediately errno=%d", en);
                eldenConsoleLog("ELDEN-MESCAL[%s]: sapd connect errno=%d", getprogname() ?: "?", en);
            }
            return nil;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
        int prc;
        do {
            uint64_t elapsed = eldenNowMs() - t0;
            if (elapsed >= ELDEN_SAPD_CONNECT_TIMEOUT_MS) {
                prc = 0;
                break;
            }
            prc = poll(&pfd, 1, (int)(ELDEN_SAPD_CONNECT_TIMEOUT_MS - elapsed));
        } while (prc < 0 && errno == EINTR);

        if (prc <= 0) {
            close(fd);
            if (atomic_fetch_sub(&gErrLogBudget, 1) > 0) {
                os_log_error(gMescalLog, "sapd connect timeout/error prc=%d", prc);
            }
            return nil;
        }
        int soerr = 0;
        socklen_t slen = sizeof(soerr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) != 0 || soerr != 0) {
            close(fd);
            if (atomic_fetch_sub(&gErrLogBudget, 1) > 0) {
                os_log_error(gMescalLog, "sapd connect SO_ERROR=%d", soerr);
            }
            return nil;
        }
    }

    uint64_t deadlineMs = eldenNowMs() + ELDEN_SAPD_IO_TIMEOUT_MS;
    char hdr[256];
    int hlen = snprintf(hdr, sizeof(hdr),
        "POST /sign HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Length: %lu\r\n"
        "Connection: close\r\n\r\n",
        (unsigned long)data.length);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr) ||
        !eldenSendAll(fd, (const uint8_t *)hdr, (size_t)hlen, deadlineMs) ||
        (data.length > 0 && !eldenSendAll(fd, (const uint8_t *)data.bytes, data.length, deadlineMs))) {
        close(fd);
        if (atomic_fetch_sub(&gErrLogBudget, 1) > 0) {
            os_log_error(gMescalLog, "sapd request write failed (%lu B)", (unsigned long)data.length);
        }
        return nil;
    }

    NSMutableData *raw = [NSMutableData dataWithCapacity:1024];
    uint8_t rbuf[2048];
    for (;;) {
        uint64_t now = eldenNowMs();
        if (now >= deadlineMs) {
            break;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int prc = poll(&pfd, 1, (int)(deadlineMs - now));
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc == 0) {
            break;
        }
        ssize_t n = recv(fd, rbuf, sizeof(rbuf), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        if (n == 0) {
            break;
        }
        if (raw.length + (size_t)n > ELDEN_SAPD_MAX_RESP_BYTES) {
            close(fd);
            return nil;
        }
        [raw appendBytes:rbuf length:(size_t)n];
    }
    close(fd);

    const uint8_t *bytes = (const uint8_t *)raw.bytes;
    size_t total = raw.length;
    const uint8_t *sep = (total >= 4) ? (const uint8_t *)memmem(bytes, total, "\r\n\r\n", 4) : NULL;
    if (sep == NULL) {
        if (atomic_fetch_sub(&gErrLogBudget, 1) > 0) {
            os_log_error(gMescalLog, "sapd incomplete HTTP response (%zu B)", total);
        }
        return nil;
    }

    size_t hdrBytes = (size_t)(sep - bytes);
    NSString *hdrStr = [[NSString alloc] initWithBytes:bytes length:hdrBytes encoding:NSISOLatin1StringEncoding];
    if (hdrStr.length == 0) {
        return nil;
    }
    NSRange firstSpace = [hdrStr rangeOfString:@" "];
    int statusCode = (firstSpace.location != NSNotFound)
        ? [[hdrStr substringFromIndex:firstSpace.location + 1] intValue]
        : 0;
    if (statusCode != 200) {
        if (atomic_fetch_sub(&gErrLogBudget, 1) > 0) {
            os_log_error(gMescalLog, "sapd HTTP status=%d for %lu B input",
                         statusCode, (unsigned long)data.length);
        }
        return nil;
    }

    const uint8_t *bodyPtr = sep + 4;
    size_t bodyLen = total - (size_t)(bodyPtr - bytes);
    NSString *lowerHdr = [hdrStr lowercaseString];
    NSData *sig = nil;
    if ([lowerHdr containsString:@"transfer-encoding: chunked"]) {
        sig = eldenDecodeChunked(bodyPtr, bodyLen);
    } else {
        sig = [NSData dataWithBytes:bodyPtr length:bodyLen];
    }

    if (sig.length == 0) {
        return nil;
    }
    if (atomic_fetch_sub(&gSignLogBudget, 1) > 0) {
        os_log(gMescalLog, "sapd signed %lu B -> %lu B",
               (unsigned long)data.length, (unsigned long)sig.length);
        eldenConsoleLog("ELDEN-MESCAL[%s]: signed %luB -> %luB",
                        getprogname() ?: "?", (unsigned long)data.length, (unsigned long)sig.length);
    }
    return sig;
}

static id eldenPromiseWithResult(id result)
{
    Class promiseCls = objc_getClass("AMSPromise");
    if (promiseCls == Nil || result == nil) {
        return nil;
    }
    SEL sel = sel_registerName("promiseWithResult:");
    if (![promiseCls respondsToSelector:sel]) {
        return nil;
    }
    return ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel, result);
}

/* --- 1. +[AMSMescal signaturePromiseFromData:type:bag:] (@40@0:8@16q24@32) --- */
static id (*gOrigMescalSigPromise)(id, SEL, id, NSInteger, id) = NULL;

static id eldenMescalSigPromise(id self, SEL _cmd, id data, NSInteger type, id bag)
{
    NSData *sig = eldenSapdSign(data);
    id promise = eldenPromiseWithResult(sig);
    if (promise != nil) {
        return promise;
    }
    return gOrigMescalSigPromise(self, _cmd, data, type, bag);
}

/* --- 2. -[AMSMescalSession signData:bag:] (@32@0:8@16@24) --- */
static id (*gOrigSessionSignAsync)(id, SEL, id, id) = NULL;

static id eldenSessionSignAsync(id self, SEL _cmd, id data, id bag)
{
    NSData *sig = eldenSapdSign(data);
    id promise = eldenPromiseWithResult(sig);
    if (promise != nil) {
        return promise;
    }
    return gOrigSessionSignAsync(self, _cmd, data, bag);
}

/* --- 3. -[AMSMescalSession signData:bag:error:] (@40@0:8@16@24^@32) --- */
static id (*gOrigSessionSignSync)(id, SEL, id, id, NSError *__autoreleasing *) = NULL;

static id eldenSessionSignSync(id self, SEL _cmd, id data, id bag, NSError *__autoreleasing *error)
{
    NSData *sig = eldenSapdSign(data);
    if (sig.length > 0) {
        if (error != NULL) {
            *error = nil;
        }
        return sig;
    }
    return gOrigSessionSignSync(self, _cmd, data, bag, error);
}

/* --- 4. -[AMSMescalFairPlay initWithMescalType:logKey:error:] (@40@0:8q16@24^@32) ---
 * NOTE: mescalType is NSInteger (encoding 'q'), NOT id! Also uses ns_consumed / ns_returns_retained
 * to match ObjC ARC init* ownership semantics cleanly.
 */
typedef id (*EldenFpInitFn)(__attribute__((ns_consumed)) id, SEL, NSInteger, id, NSError *__autoreleasing *)
    __attribute__((ns_returns_retained));
static EldenFpInitFn gOrigFpInit = NULL;

static __attribute__((ns_returns_retained)) id
eldenFpInit(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger mescalType, id logKey,
            NSError *__autoreleasing *error)
{
    NSError *innerErr = nil;
    id result = gOrigFpInit(self, _cmd, mescalType, logKey, &innerErr);
    if (result != nil) {
        if (error != NULL) {
            *error = innerErr;
        }
        return result;
    }
    Class fpCls = objc_getClass("AMSMescalFairPlay");
    if (fpCls != Nil) {
        id bare = class_createInstance(fpCls, 0);
        if (bare != nil) {
            if (error != NULL) {
                *error = nil;
            }
            return bare;
        }
    }
    if (error != NULL) {
        *error = innerErr;
    }
    return nil;
}

/* --- 5. -[AMSMescalFairPlay isComplete] (B16@0:8) --- */
static BOOL (*gOrigFpIsComplete)(id, SEL) = NULL;

static BOOL eldenFpIsComplete(id self, SEL _cmd)
{
    (void)self;
    (void)_cmd;
    return YES;
}

/* --- 6. -[AMSMescalFairPlay signData:error:] (@32@0:8@16^@24) --- */
static id (*gOrigFpSignData)(id, SEL, id, NSError *__autoreleasing *) = NULL;

static id eldenFpSignData(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
    NSData *sig = eldenSapdSign(data);
    if (sig.length > 0) {
        if (error != NULL) {
            *error = nil;
        }
        return sig;
    }
    return gOrigFpSignData(self, _cmd, data, error);
}

static void eldenInstallAmsHooks(void)
{
    Class mescalCls = objc_getClass("AMSMescal");
    Class sessionCls = objc_getClass("AMSMescalSession");
    Class fpCls = objc_getClass("AMSMescalFairPlay");
    if (mescalCls == Nil && sessionCls == Nil && fpCls == Nil) {
        return;
    }
    bool expected = false;
    if (!atomic_compare_exchange_strong(&gAmsHooked, &expected, true)) {
        return;
    }

    int count = 0;
    if (mescalCls != Nil) {
        Method m = class_getClassMethod(mescalCls, sel_registerName("signaturePromiseFromData:type:bag:"));
        if (m != NULL) {
            gOrigMescalSigPromise = (id (*)(id, SEL, id, NSInteger, id))method_getImplementation(m);
            method_setImplementation(m, (IMP)eldenMescalSigPromise);
            count++;
        }
    }
    if (sessionCls != Nil) {
        Method mAsync = class_getInstanceMethod(sessionCls, sel_registerName("signData:bag:"));
        if (mAsync != NULL) {
            gOrigSessionSignAsync = (id (*)(id, SEL, id, id))method_getImplementation(mAsync);
            method_setImplementation(mAsync, (IMP)eldenSessionSignAsync);
            count++;
        }
        Method mSync = class_getInstanceMethod(sessionCls, sel_registerName("signData:bag:error:"));
        if (mSync != NULL) {
            gOrigSessionSignSync = (id (*)(id, SEL, id, id, NSError *__autoreleasing *))method_getImplementation(mSync);
            method_setImplementation(mSync, (IMP)eldenSessionSignSync);
            count++;
        }
    }
    if (fpCls != Nil) {
        Method mInit = class_getInstanceMethod(fpCls, sel_registerName("initWithMescalType:logKey:error:"));
        if (mInit != NULL) {
            gOrigFpInit = (EldenFpInitFn)method_getImplementation(mInit);
            method_setImplementation(mInit, (IMP)eldenFpInit);
            count++;
        }
        Method mComp = class_getInstanceMethod(fpCls, sel_registerName("isComplete"));
        if (mComp != NULL) {
            gOrigFpIsComplete = (BOOL (*)(id, SEL))method_getImplementation(mComp);
            method_setImplementation(mComp, (IMP)eldenFpIsComplete);
            count++;
        }
        Method mSign = class_getInstanceMethod(fpCls, sel_registerName("signData:error:"));
        if (mSign != NULL) {
            gOrigFpSignData = (id (*)(id, SEL, id, NSError *__autoreleasing *))method_getImplementation(mSign);
            method_setImplementation(mSign, (IMP)eldenFpSignData);
            count++;
        }
    }
    os_log(gMescalLog, "installed %d AMSMescal hooks in %{public}s", count, getprogname() ?: "?");
    eldenConsoleLog("ELDEN-MESCAL[%s]: installed %d AMS hooks", getprogname() ?: "?", count);
}

/* --- 7. -[NSPPrivateAccessTokenFetcher fetchTokenWithQueue:completionHandler:] (v32@0:8@16@?24) ---
 * Immediately fail PAT fetch on caller's queue so AMS falls back to storefront/Mescal token
 * in ~0.2s instead of waiting 30s on networkserviceproxy attestation timeout.
 */
static void (*gOrigPatFetch)(id, SEL, dispatch_queue_t, id) = NULL;

static const char *eldenBlockSignature(id block)
{
    struct elden_block_literal {
        void *isa;
        int flags;
        int reserved;
        void *invoke;
        struct {
            unsigned long reserved;
            unsigned long size;
            void *rest[3];
        } *descriptor;
    };
    if (block == nil) {
        return NULL;
    }
    struct elden_block_literal *b = (__bridge struct elden_block_literal *)block;
    if ((b->flags & (1 << 30)) == 0 || b->descriptor == NULL) {
        return NULL;
    }
    return (const char *)b->descriptor->rest[(b->flags & (1 << 25)) != 0 ? 2 : 0];
}

static void eldenPatFetch(id self, SEL _cmd, dispatch_queue_t queue, id handler)
{
    const char *sig = eldenBlockSignature(handler);
    if (sig == NULL || strcmp(sig, "v24@?0@\"NSData\"8@\"NSError\"16") != 0) {
        if (gOrigPatFetch != NULL) {
            gOrigPatFetch(self, _cmd, queue, handler);
        }
        return;
    }
    if (atomic_fetch_sub(&gPatLogBudget, 1) > 0) {
        os_log(gMescalLog, "fast-failing Private Access Token fetch in %{public}s", getprogname() ?: "?");
        eldenConsoleLog("ELDEN-MESCAL[%s]: fast-failed PAT fetch", getprogname() ?: "?");
    }
    void (^completion)(NSData *, NSError *) = handler;
    NSError *err = [NSError errorWithDomain:@"NSPErrorDomain"
                                       code:1
                                   userInfo:@{
        NSLocalizedDescriptionKey: @"Private Access Tokens are not available on this device",
    }];
    dispatch_queue_t targetQ = queue != nil ? queue : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    dispatch_async(targetQ, ^{
        completion(nil, err);
    });
}

static void eldenInstallPatHook(void)
{
    Class cls = objc_getClass("NSPPrivateAccessTokenFetcher");
    if (cls == Nil) {
        return;
    }
    Method m = class_getInstanceMethod(cls, sel_registerName("fetchTokenWithQueue:completionHandler:"));
    if (m == NULL) {
        return;
    }
    bool expected = false;
    if (!atomic_compare_exchange_strong(&gPatHooked, &expected, true)) {
        return;
    }
    gOrigPatFetch = (void (*)(id, SEL, dispatch_queue_t, id))method_getImplementation(m);
    method_setImplementation(m, (IMP)eldenPatFetch);
    os_log(gMescalLog, "installed NSPPrivateAccessTokenFetcher fast-fail hook in %{public}s",
           getprogname() ?: "?");
}

/* dyld add-image callback: inspect ONLY Mach-O LC_ID_DYLIB under dyld loader lock;
 * never touch ObjC runtime or os_log until the exact target framework basename matches. */
static void eldenImageAdded(const struct mach_header *header, __unused intptr_t slide)
{
    if (header == NULL || header->magic != MH_MAGIC_64) {
        return;
    }
    if (atomic_load(&gAmsHooked) && atomic_load(&gPatHooked)) {
        return;
    }
    const struct load_command *cmd =
        (const struct load_command *)((const struct mach_header_64 *)(const void *)header + 1);
    const char *idName = NULL;
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        if (cmd->cmd == LC_ID_DYLIB) {
            const struct dylib_command *dc = (const struct dylib_command *)(const void *)cmd;
            idName = (const char *)cmd + dc->dylib.name.offset;
            break;
        }
        cmd = (const struct load_command *)(const void *)((const char *)cmd + cmd->cmdsize);
    }
    if (idName == NULL) {
        return;
    }
    const char *slash = strrchr(idName, '/');
    const char *base = (slash != NULL) ? (slash + 1) : idName;
    if (!atomic_load(&gAmsHooked) && strcmp(base, "AppleMediaServices") == 0) {
        eldenInstallAmsHooks();
        if (!atomic_load(&gAmsHooked)) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                eldenInstallAmsHooks();
                if (!atomic_load(&gPatHooked)) {
                    (void)dlopen("/System/Library/PrivateFrameworks/NetworkServiceProxy.framework/NetworkServiceProxy",
                                 RTLD_LAZY);
                    eldenInstallPatHook();
                }
            });
        }
    } else if (!atomic_load(&gPatHooked) && strcmp(base, "NetworkServiceProxy") == 0) {
        eldenInstallPatHook();
        if (!atomic_load(&gPatHooked)) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                eldenInstallPatHook();
            });
        }
    }
}

__attribute__((constructor))
static void eldenMescalHookInit(void)
{
    const char *prog = getprogname();
    if (!eldenProcessAllowed(prog)) {
        return;
    }
    @autoreleasepool {
        gMescalLog = os_log_create("org.unixnu.elden", "mescal");
        eldenInstallAmsHooks();
        eldenInstallPatHook();
        /* NetworkServiceProxy is soft-linked by AppleMediaServices and lives in dyld_shared_cache.
         * Load it lazily here (~0.25ms) inside our allowlisted AMS processes so NSPPrivateAccessTokenFetcher
         * is hooked synchronously BEFORE main() and cannot race the very first PAT fetch at launch. */
        if (atomic_load(&gAmsHooked) && !atomic_load(&gPatHooked)) {
            (void)dlopen("/System/Library/PrivateFrameworks/NetworkServiceProxy.framework/NetworkServiceProxy",
                         RTLD_LAZY);
            eldenInstallPatHook();
        }
        if (!atomic_load(&gAmsHooked) || !atomic_load(&gPatHooked)) {
            _dyld_register_func_for_add_image(eldenImageAdded);
        }
    }
}

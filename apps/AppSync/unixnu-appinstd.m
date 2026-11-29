// SPDX-License-Identifier: GPL-3.0-or-later
// HTTP/1.1 IPA installer & diagnostic daemon for UniXNU AppSync (24B156).
// Bearer token (persisted in /private/var/db/unixnu-appinstd.token, 0600 root-only) is required on BOTH loopback
// and LAN for all dangerous endpoints (/install, /uninstall, /input, /shot, /reboot-fastboot, /local/*, /pm, /klog, /cam/*).
// GET /health, loopback POST /relay (capped), and loopback UDP 127.0.0.1:18081 haptics remain accessible.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <arpa/inet.h>
#import <errno.h>
#import <fcntl.h>
#import <netinet/in.h>
#import <pthread.h>
#import <signal.h>
#import <stdarg.h>
#import <stdbool.h>
#import <stdint.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <sys/socket.h>
#import <sys/stat.h>
#import <sys/sysctl.h>
#import <sys/time.h>
#import <time.h>
#import <unistd.h>
#import <IOSurface/IOSurfaceRef.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#import <objc/message.h>

@interface NSObject (UniXNUAppInstDaemon)
- (id)initWithLegacyOptionsDictionary:(NSDictionary *)dict;
+ (void)installApplication:(NSURL *)url
             consumeSource:(BOOL)consumeSource
                   options:(id)options
       legacyProgressBlock:(void (^)(NSDictionary *status))progress
                completion:(void (^)(id result, NSError *error))completion;
@end

static const uint16_t kListenPort = 8080;
static const uint64_t kMaxIpaBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
static const size_t kMaxHeaderBytes = 16384;
static char gBootToken[13];
static pthread_mutex_t gInstallLock = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t gRebootInProgress = 0;

static void consoleLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void consoleLog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (fd >= 0) {
        (void)write(fd, buf, len);
        if (len == 0 || buf[len - 1] != '\n') (void)write(fd, "\n", 1);
        close(fd);
    }
    NSLog(@"%.*s", (int)len, buf);
}

static bool tokenEquals(const char *candidate) {
    if (!candidate) return false;
    size_t len = strlen(candidate);
    if (len != 12) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < 12; ++i) {
        diff |= (uint8_t)(candidate[i] ^ gBootToken[i]);
    }
    return diff == 0;
}

static bool writeAll(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t w = send(fd, p, len, 0);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        p += (size_t)w;
        len -= (size_t)w;
    }
    return true;
}

static void sendResponse(int fd, int status, const char *reason, const char *ctype, const char *body, size_t bodyLen) {
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        status, reason, ctype, bodyLen);
    if (n > 0) {
        writeAll(fd, hdr, (size_t)n);
        if (body && bodyLen > 0) writeAll(fd, body, bodyLen);
    }
}

static void sendJson(int fd, int status, const char *reason, NSDictionary *obj) {
    NSData *data = [NSJSONSerialization dataWithJSONObject:obj options:0 error:nil];
    if (!data) {
        const char *fallback = "{\"ok\":false,\"error\":\"json encode failed\"}\n";
        sendResponse(fd, 500, "Internal Server Error", "application/json", fallback, strlen(fallback));
        return;
    }
    sendResponse(fd, status, reason, "application/json; charset=utf-8", (const char *)data.bytes, data.length);
}

static NSString *queryParam(NSString *query, NSString *name) {
    if (!query.length) return nil;
    for (NSString *part in [query componentsSeparatedByString:@"&"]) {
        NSRange eq = [part rangeOfString:@"="];
        if (eq.location == NSNotFound) continue;
        NSString *k = [part substringToIndex:eq.location];
        if ([k isEqualToString:name]) {
            NSString *v = [part substringFromIndex:eq.location + 1];
            return [v stringByRemovingPercentEncoding] ?: v;
        }
    }
    return nil;
}

static const char *kIndexHtml =
    "<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>UniXNU IPA 安装器</title>"
    "<style>"
    "body{font-family:-apple-system,system-ui,sans-serif;max-width:520px;margin:32px auto;padding:0 18px;background:#f5f5f7;color:#1d1d1f}"
    ".card{background:#fff;border-radius:16px;padding:24px;box-shadow:0 2px 12px rgba(0,0,0,.08)}"
    "h1{font-size:22px;margin:0 0 8px}p{color:#6e6e73;font-size:14px;line-height:1.5}"
    "input[type=file]{display:block;width:100%;margin:16px 0;padding:12px;border:1px dashed #c7c7cc;border-radius:10px;box-sizing:border-box}"
    "button{width:100%;padding:14px;border:0;border-radius:12px;background:#007aff;color:#fff;font-size:16px;font-weight:600;cursor:pointer}"
    "button:disabled{background:#a2c9ff}"
    "#st{margin-top:16px;font-size:14px;white-space:pre-wrap;word-break:break-word}"
    "</style></head><body><div class='card'>"
    "<h1>UniXNU AppSync IPA 安装器</h1>"
    "<p>选择未签名或自签名的 arm64 <code>.ipa</code> 文件，上传并由系统 <code>installd</code> 自动完成签名修复与安装。</p>"
    "<input id='f' type='file' accept='.ipa,application/octet-stream'>"
    "<button id='b'>上传并安装 / Install IPA</button>"
    "<div id='st'></div></div><script>"
    "const b=document.getElementById('b'),f=document.getElementById('f'),st=document.getElementById('st');"
    "const q=new URLSearchParams(location.search),tok=q.get('token')||'';"
    "b.onclick=()=>{"
    "  if(!f.files.length){st.textContent='请先选择一个 .ipa 文件';return;}"
    "  const file=f.files[0]; b.disabled=true; st.textContent='正在上传 '+file.name+' ('+(file.size/1048576).toFixed(2)+' MB)...';"
    "  const xhr=new XMLHttpRequest();"
    "  xhr.open('POST','/install'+(tok?'?token='+encodeURIComponent(tok):''));"
    "  if(tok) xhr.setRequestHeader('X-Token',tok);"
    "  xhr.upload.onprogress=e=>{if(e.lengthComputable) st.textContent='上传中 '+Math.round(e.loaded*100/e.total)+'%...';};"
    "  xhr.onload=()=>{b.disabled=false; try{const r=JSON.parse(xhr.responseText);"
    "    st.textContent=r.ok?'安装成功！请返回主屏幕查看应用图标。':'安装失败：'+(r.error||xhr.responseText);"
    "  }catch(_){st.textContent='响应('+xhr.status+'): '+xhr.responseText;}};"
    "  xhr.onerror=()=>{b.disabled=false; st.textContent='网络错误，上传中断';};"
    "  xhr.send(file);"
    "};</script></body></html>\n";

static BOOL installIpaAtPath(NSString *ipaPath, NSString *bundleId, NSError **outError) {
    pthread_mutex_lock(&gInstallLock);
    BOOL ok = NO;
    @try {
        dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation", RTLD_NOW);
        dlopen("/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination", RTLD_NOW);
        Class optCls = objc_getClass("MIInstallOptions");
        Class coordCls = objc_getClass("IXAppInstallCoordinator");
        SEL initSel = @selector(initWithLegacyOptionsDictionary:);
        SEL instSel = @selector(installApplication:consumeSource:options:legacyProgressBlock:completion:);
        if (!optCls || !coordCls || ![optCls instancesRespondToSelector:initSel] ||
            ![coordCls respondsToSelector:instSel]) {
            if (outError) *outError = [NSError errorWithDomain:@"org.unixnu.appinstd" code:10
                userInfo:@{NSLocalizedDescriptionKey: @"InstallCoordination/MIInstallOptions SPI unavailable"}];
            return NO;
        }
        NSMutableDictionary *legacy = [NSMutableDictionary dictionaryWithDictionary:@{
            @"PackageType": @"Customer",
            @"ApplicationType": @"User",
        }];
        if (bundleId.length) legacy[@"CFBundleIdentifier"] = bundleId;
        id opts = [[optCls alloc] initWithLegacyOptionsDictionary:legacy];
        if (!opts) {
            if (outError) *outError = [NSError errorWithDomain:@"org.unixnu.appinstd" code:11
                userInfo:@{NSLocalizedDescriptionKey: @"MIInstallOptions initialization failed"}];
            return NO;
        }

        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block BOOL succeeded = NO;
        __block NSError *ixErr = nil;
        [coordCls installApplication:[NSURL fileURLWithPath:ipaPath]
                       consumeSource:NO
                             options:opts
                 legacyProgressBlock:^(NSDictionary *status) {
                     NSString *st = status[@"Status"];
                     NSNumber *pct = status[@"PercentComplete"];
                     if (st) consoleLog("APPINSTD: progress %s (%d%%)", st.UTF8String, pct ? pct.intValue : -1);
                 }
                          completion:^(id result, NSError *error) {
                              (void)result;
                              ixErr = error;
                              succeeded = (error == nil);
                              dispatch_semaphore_signal(sem);
                          }];
        long timedOut = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 300LL * NSEC_PER_SEC));
        if (timedOut != 0) {
            if (outError) *outError = [NSError errorWithDomain:@"org.unixnu.appinstd" code:13
                userInfo:@{NSLocalizedDescriptionKey: @"InstallCoordination timed out"}];
            ok = NO;
        } else {
            ok = succeeded;
            if (!ok && outError) {
                NSError *underlying = ixErr.userInfo[NSUnderlyingErrorKey];
                NSString *detail = ixErr ? [NSString stringWithFormat:@"%@ (%@:%ld%@)",
                    ixErr.localizedDescription ?: @"install failed",
                    ixErr.domain ?: @"?", (long)ixErr.code,
                    underlying ? [NSString stringWithFormat:@"; underlying: %@ (%@:%ld)",
                        underlying.localizedDescription ?: @"", underlying.domain ?: @"?", (long)underlying.code] : @""]
                    : @"InstallCoordination failed";
                *outError = [NSError errorWithDomain:@"org.unixnu.appinstd" code:14
                    userInfo:@{NSLocalizedDescriptionKey: detail}];
            }
        }
    } @catch (NSException *ex) {
        if (outError) *outError = [NSError errorWithDomain:@"org.unixnu.appinstd" code:12
            userInfo:@{NSLocalizedDescriptionKey: ex.reason ?: ex.name ?: @"install exception"}];
        ok = NO;
    } @finally {
        pthread_mutex_unlock(&gInstallLock);
    }
    return ok;
}


// ---- app list and uninstall (the Mac-side app manager) ----
// User apps are the bundles under /private/var/containers/Bundle/Application/<uuid>/<name>.app (installd's own layout), read
// directly: no LaunchServices enumeration entitlement is needed, and an app LaunchServices lost track of still shows.
static NSArray *listUserApps(void) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *root = @"/private/var/containers/Bundle/Application";
    NSMutableArray *apps = [NSMutableArray array];
    for (NSString *uuid in [fm contentsOfDirectoryAtPath:root error:nil] ?: @[]) {
        NSString *dir = [root stringByAppendingPathComponent:uuid];
        for (NSString *entry in [fm contentsOfDirectoryAtPath:dir error:nil] ?: @[]) {
            if (![entry.pathExtension isEqualToString:@"app"]) continue;
            NSString *app = [dir stringByAppendingPathComponent:entry];
            NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]];
            NSString *bid = info[@"CFBundleIdentifier"];
            if (![bid isKindOfClass:NSString.class]) continue;
            NSString *name = info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"] ?: entry.stringByDeletingPathExtension;
            NSDate *when = [fm attributesOfItemAtPath:dir error:nil].fileModificationDate;
            unsigned long long bytes = 0;
            NSDirectoryEnumerator *walk = [fm enumeratorAtPath:app];
            for (NSString *f in walk) { (void)f; bytes += walk.fileAttributes.fileSize; }
            [apps addObject:@{@"bundleId": bid, @"name": [name description],
                              @"version": [info[@"CFBundleShortVersionString"] ?: info[@"CFBundleVersion"] ?: @"" description],
                              @"bytes": @(bytes), @"installed": @((long long)when.timeIntervalSince1970), @"path": app}];
        }
    }
    [apps sortUsingDescriptors:@[[NSSortDescriptor sortDescriptorWithKey:@"name" ascending:YES selector:@selector(localizedCaseInsensitiveCompare:)]]];
    return apps;
}

// +[IXAppInstallCoordinator uninstallAppWithBundleID:requestUserConfirmation:waitForDeletion:error:] (24B156 InstallCoordination,
// class-dumped): the same deletion SpringBoard's "Remove App" asks installcoordinationd for, synchronous. Only user apps are
// accepted (the caller names one from listUserApps), so a system app cannot be removed through here.
static BOOL uninstallApp(NSString *bundleId, NSError **outError) {
    BOOL known = NO;
    for (NSDictionary *a in listUserApps()) if ([a[@"bundleId"] isEqualToString:bundleId]) known = YES;
    if (!known) {
        if (outError) *outError = [NSError errorWithDomain:@"org.unixnu.appinstd" code:20
            userInfo:@{NSLocalizedDescriptionKey: @"not an installed user app"}];
        return NO;
    }
    pthread_mutex_lock(&gInstallLock);
    BOOL ok = NO;
    @try {
        dlopen("/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination", RTLD_NOW);
        Class coord = objc_getClass("IXAppInstallCoordinator");
        SEL sel = NSSelectorFromString(@"uninstallAppWithBundleID:requestUserConfirmation:waitForDeletion:error:");
        if (!coord || ![coord respondsToSelector:sel]) {
            if (outError) *outError = [NSError errorWithDomain:@"org.unixnu.appinstd" code:21
                userInfo:@{NSLocalizedDescriptionKey: @"IXAppInstallCoordinator uninstall SPI unavailable"}];
        } else {
            NSError *err = nil;
            ok = ((BOOL (*)(id, SEL, id, BOOL, BOOL, NSError **))objc_msgSend)(coord, sel, bundleId, NO, YES, &err);
            if (!ok && outError) *outError = err ?: [NSError errorWithDomain:@"org.unixnu.appinstd" code:22
                userInfo:@{NSLocalizedDescriptionKey: @"uninstall failed"}];
        }
    } @catch (NSException *ex) {
        if (outError) *outError = [NSError errorWithDomain:@"org.unixnu.appinstd" code:23
            userInfo:@{NSLocalizedDescriptionKey: ex.reason ?: ex.name ?: @"uninstall exception"}];
    } @finally {
        pthread_mutex_unlock(&gInstallLock);
    }
    return ok;
}

// ---- screenshots and the test-result relay (GPU suite tooling; keeps the USB console free of image data) ----
extern void CARenderServerRenderDisplay(mach_port_t server, CFStringRef display, IOSurfaceRef surface, int32_t x, int32_t y);

static NSData *takeScreenshot(unsigned div, bool png, NSString **err) {
    size_t W = 1536, H = 2048;
    NSString *name = @"LCD";
    Class cad = NSClassFromString(@"CADisplay");
    id disp = cad ? ((id (*)(id, SEL))objc_msgSend)(cad, NSSelectorFromString(@"mainDisplay")) : nil;
    if (disp) {
        CGRect b = ((CGRect (*)(id, SEL))objc_msgSend)(disp, NSSelectorFromString(@"bounds"));
        if (b.size.width >= 16 && b.size.height >= 16) { W = (size_t)b.size.width; H = (size_t)b.size.height; }
        NSString *n = ((id (*)(id, SEL))objc_msgSend)(disp, NSSelectorFromString(@"name"));
        if (n.length) name = n;
    }
    size_t stride = (W * 4 + 63) & ~(size_t)63;
    NSDictionary *props = @{(id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4,
                            (id)kIOSurfaceBytesPerRow: @(stride), (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')};
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surf) { *err = @"IOSurfaceCreate failed"; return nil; }
    CARenderServerRenderDisplay(0, (__bridge CFStringRef)name, surf, 0, 0);
    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    void *base = IOSurfaceGetBaseAddress(surf);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef src = CGBitmapContextCreate(base, W, H, 8, IOSurfaceGetBytesPerRow(surf), cs,
                                             kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGImageRef full = src ? CGBitmapContextCreateImage(src) : NULL;
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    if (src) CGContextRelease(src);
    CFRelease(surf);
    if (!full) { CGColorSpaceRelease(cs); *err = @"CGImage creation failed"; return nil; }
    CGImageRef img = full;
    if (div > 1) {
        size_t w = W / div, h = H / div;
        CGContextRef small = CGBitmapContextCreate(NULL, w, h, 8, 0, cs, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGContextSetInterpolationQuality(small, kCGInterpolationMedium);
        CGContextDrawImage(small, CGRectMake(0, 0, w, h), full);
        img = CGBitmapContextCreateImage(small);
        CGContextRelease(small);
        CGImageRelease(full);
    }
    CGColorSpaceRelease(cs);
    NSMutableData *out = [NSMutableData data];
    CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out,
                                                                 png ? CFSTR("public.png") : CFSTR("public.jpeg"), 1, NULL);
    NSDictionary *opts = png ? @{} : @{(id)kCGImageDestinationLossyCompressionQuality: @0.85};
    CGImageDestinationAddImage(dst, img, (__bridge CFDictionaryRef)opts);
    bool ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
    CGImageRelease(img);
    if (!ok) { *err = @"image encode failed"; return nil; }
    return out;
}

static NSString *const kRelayPath = @"/private/var/tmp/unixnu-relay.jsonl";
static pthread_mutex_t gRelayLock = PTHREAD_MUTEX_INITIALIZER;
static const uint64_t kMaxRelayBody = 4ULL << 20;

static NSData *readBody(int fd, const uint8_t *pre, size_t preLen, uint64_t len) {
    NSMutableData *d = [NSMutableData dataWithCapacity:(NSUInteger)len];
    [d appendBytes:pre length:(NSUInteger)MIN((uint64_t)preLen, len)];
    uint8_t buf[16384];
    while (d.length < len) {
        ssize_t r = recv(fd, buf, (size_t)MIN((uint64_t)sizeof(buf), len - d.length), 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return nil;
        [d appendBytes:buf length:(NSUInteger)r];
    }
    return d;
}

static NSString *readSysctlString(const char *name) {
    char buf[512] = {0};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &sz, NULL, 0) != 0) return @"";
    buf[sizeof(buf) - 1] = '\0';
    return @(buf);
}

static long long readUptimeSeconds(void) {
    uint64_t ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (ns > 0) return (long long)(ns / 1000000000ULL);
    struct timeval bt = {0, 0};
    size_t sz = sizeof(bt);
    if (sysctlbyname("kern.boottime", &bt, &sz, NULL, 0) == 0) {
        time_t now = time(NULL);
        if (now > bt.tv_sec) return (long long)(now - bt.tv_sec);
    }
    return 0;
}

static NSDictionary *buildLocalStatus(void) {
    NSString *osVersion = readSysctlString("kern.osversion");
    NSString *osRelease = readSysctlString("kern.osrelease");
    NSString *hwModel = readSysctlString("hw.model");
    NSString *bootArgs = readSysctlString("kern.bootargs");

    int curAction = 0;
    size_t curSz = sizeof(curAction);
    BOOL sysctlReady = (sysctlbyname("kern.elden_reboot_action", &curAction, &curSz, NULL, 0) == 0);

    NSString *bootMode = @"normal";
    if ([bootArgs containsString:@"ephemeral-storage"]) {
        bootMode = @"ephemeral";
    } else if ([bootArgs containsString:@"data-persist=2"] || [bootArgs containsString:@"elden-persist-probe=2"]) {
        bootMode = @"persistent";
    } else if (bootArgs.length > 0) {
        bootMode = @"custom";
    }

    return @{
        @"ok": @YES,
        @"osversion": osVersion,
        @"osrelease": osRelease,
        @"hw_model": hwModel,
        @"uptime_s": @(readUptimeSeconds()),
        @"reboot_sysctl_ready": @(sysctlReady),
        @"boot_mode": bootMode,
        @"pending_action": @(sysctlReady ? curAction : 0),
    };
}

static void handleLocalReboot(int fd, NSString *actionName, int actionCode, NSString *suppliedConfirm) {
    if (!suppliedConfirm || [suppliedConfirm caseInsensitiveCompare:actionName] != NSOrderedSame) {
        consoleLog("APPINSTD: /local/%s rejected: missing or invalid X-Elden-Confirm", actionName.UTF8String);
        sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"missing_or_invalid_confirm_header"});
        return;
    }

    int cur = 0;
    size_t sz = sizeof(cur);
    if (sysctlbyname("kern.elden_reboot_action", &cur, &sz, NULL, 0) != 0) {
        int en = errno;
        consoleLog("APPINSTD: /local/%s unavailable: kern.elden_reboot_action errno=%d", actionName.UTF8String, en);
        sendJson(fd, 501, "Not Implemented", @{@"ok": @NO, @"error": @"kernel_not_supported"});
        return;
    }

    if (__atomic_exchange_n(&gRebootInProgress, 1u, __ATOMIC_ACQ_REL) != 0u) {
        sendJson(fd, 409, "Conflict", @{@"ok": @NO, @"error": @"reboot_already_in_progress"});
        return;
    }

    consoleLog("APPINSTD: /local/%s accepted (action=%d), scheduling APFS-synced reboot in 200ms",
               actionName.UTF8String, actionCode);
    sendJson(fd, 200, "OK", @{@"ok": @YES, @"action": actionName});
    (void)shutdown(fd, SHUT_WR);

    NSString *actionCopy = [actionName copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        usleep(200000);
        int val = actionCode;
        consoleLog("APPINSTD: writing kern.elden_reboot_action=%d (%s)", val, actionCopy.UTF8String);
        if (sysctlbyname("kern.elden_reboot_action", NULL, NULL, &val, sizeof(val)) != 0) {
            int en = errno;
            consoleLog("APPINSTD: kern.elden_reboot_action=%d failed errno=%d (%s)", val, en, strerror(en));
            __atomic_store_n(&gRebootInProgress, 0u, __ATOMIC_RELEASE);
        }
    });
}

typedef struct {
    int fd;
    bool isLoopback;
} ClientCtx;

static void *handleClient(void *arg) {
    ClientCtx *ctx = (ClientCtx *)arg;
    int fd = ctx->fd;
    bool isLoopback = ctx->isLoopback;
    free(ctx);

    @autoreleasepool {
        struct timeval tv = {.tv_sec = 60, .tv_usec = 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        char *hdrBuf = (char *)malloc(kMaxHeaderBytes + 1);
        if (!hdrBuf) { close(fd); return NULL; }
        size_t hdrUsed = 0;
        char *hdrEnd = NULL;
        while (hdrUsed < kMaxHeaderBytes) {
            ssize_t r = recv(fd, hdrBuf + hdrUsed, kMaxHeaderBytes - hdrUsed, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            hdrUsed += (size_t)r;
            hdrBuf[hdrUsed] = '\0';
            hdrEnd = strstr(hdrBuf, "\r\n\r\n");
            if (hdrEnd) break;
        }
        if (!hdrEnd) {
            sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"incomplete HTTP headers"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }

        size_t headerLen = (size_t)(hdrEnd - hdrBuf) + 4;
        size_t bodyPreLen = hdrUsed - headerLen;
        const uint8_t *bodyPre = (const uint8_t *)(hdrBuf + headerLen);
        *hdrEnd = '\0';

        NSString *rawHdr = [[NSString alloc] initWithBytes:hdrBuf length:(NSUInteger)(hdrEnd - hdrBuf) encoding:NSUTF8StringEncoding];
        NSArray<NSString *> *lines = [rawHdr componentsSeparatedByString:@"\r\n"];
        NSArray<NSString *> *reqParts = lines.count ? [lines[0] componentsSeparatedByString:@" "] : nil;
        if (reqParts.count < 2) {
            sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"malformed request line"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }

        NSString *method = reqParts[0];
        NSString *target = reqParts[1];
        NSString *path = target;
        NSString *query = @"";
        NSRange qpos = [target rangeOfString:@"?"];
        if (qpos.location != NSNotFound) {
            path = [target substringToIndex:qpos.location];
            query = [target substringFromIndex:qpos.location + 1];
        }

        NSMutableDictionary<NSString *, NSString *> *headers = [NSMutableDictionary dictionary];
        for (NSUInteger i = 1; i < lines.count; ++i) {
            NSRange colon = [lines[i] rangeOfString:@":"];
            if (colon.location == NSNotFound) continue;
            NSString *k = [[lines[i] substringToIndex:colon.location] lowercaseString];
            NSString *v = [[lines[i] substringFromIndex:colon.location + 1]
                stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            headers[k] = v;
        }

        // Unauthenticated liveness probe only (zero secrets, zero side effects).
        if ([method isEqualToString:@"GET"] && [path isEqualToString:@"/health"]) {
            sendJson(fd, 200, "OK", @{@"ok": @YES, @"service": @"unixnu-appinstd", @"loopback": @(isLoopback)});
            free(hdrBuf);
            close(fd);
            return NULL;
        }

        // Extract bearer token from X-Token, Authorization: Bearer <token>, or ?token=.
        NSString *suppliedToken = headers[@"x-token"];
        if (!suppliedToken.length) {
            NSString *authHdr = headers[@"authorization"];
            if (authHdr.length > 7 && [[authHdr substringToIndex:7] caseInsensitiveCompare:@"Bearer "] == NSOrderedSame) {
                suppliedToken = [[authHdr substringFromIndex:7]
                    stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            }
        }
        if (!suppliedToken.length) {
            suppliedToken = queryParam(query, @"token");
        }
        bool hasValidToken = tokenEquals(suppliedToken.UTF8String);

        // Strictly loopback-only /local/* endpoints: ALWAYS reject non-loopback callers with 403
        // even if they possess a valid LAN X-Token, AND require the bearer token even on loopback.
        if ([path isEqualToString:@"/local"] || [path hasPrefix:@"/local/"]) {
            if (!isLoopback) {
                consoleLog("APPINSTD: blocked non-loopback %s %s", method.UTF8String, path.UTF8String);
                sendJson(fd, 403, "Forbidden", @{@"ok": @NO, @"error": @"loopback_only"});
                free(hdrBuf);
                close(fd);
                return NULL;
            }
            if (!hasValidToken) {
                sendJson(fd, 401, "Unauthorized", @{@"ok": @NO, @"error": @"missing or invalid X-Token"});
                free(hdrBuf);
                close(fd);
                return NULL;
            }
            if ([path isEqualToString:@"/local/status"]) {
                if ([method isEqualToString:@"GET"]) {
                    sendJson(fd, 200, "OK", buildLocalStatus());
                } else {
                    sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
                }
            } else if ([path isEqualToString:@"/local/reboot-fastboot"]) {
                if ([method isEqualToString:@"POST"]) {
                    handleLocalReboot(fd, @"fastboot", 2, headers[@"x-elden-confirm"]);
                } else {
                    sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
                }
            } else if ([path isEqualToString:@"/local/reboot-normal"]) {
                if ([method isEqualToString:@"POST"]) {
                    handleLocalReboot(fd, @"normal", 1, headers[@"x-elden-confirm"]);
                } else {
                    sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
                }
            } else if ([path isEqualToString:@"/local/poweroff"]) {
                if ([method isEqualToString:@"POST"]) {
                    handleLocalReboot(fd, @"poweroff", 3, headers[@"x-elden-confirm"]);
                } else {
                    sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
                }
            } else {
                sendJson(fd, 404, "Not Found", @{@"ok": @NO, @"error": @"not_found"});
            }
            free(hdrBuf);
            close(fd);
            return NULL;
        }

        // Require bearer token on ALL remaining endpoints (loopback AND LAN), except on-device
        // loopback POST /relay telemetry writes from EldenGpuSuite (GET /relay still requires token).
        bool allowLoopbackRelayWrite = (isLoopback && [method isEqualToString:@"POST"] && [path isEqualToString:@"/relay"]);
        if (!hasValidToken && !allowLoopbackRelayWrite) {
            sendJson(fd, 401, "Unauthorized", @{@"ok": @NO, @"error": @"missing or invalid X-Token"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }

        if ([method isEqualToString:@"GET"] && [path isEqualToString:@"/"]) {
            sendResponse(fd, 200, "OK", "text/html; charset=utf-8", kIndexHtml, strlen(kIndexHtml));
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([method isEqualToString:@"GET"] && [path isEqualToString:@"/apps"]) {
            sendJson(fd, 200, "OK", @{@"ok": @YES, @"apps": listUserApps()});
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([method isEqualToString:@"POST"] && [path isEqualToString:@"/uninstall"]) {
            NSString *bid = queryParam(query, @"bundle");
            NSError *err = nil;
            consoleLog("APPINSTD: uninstall %s", bid.UTF8String ?: "(none)");
            BOOL ok = bid.length && uninstallApp(bid, &err);
            if (ok) consoleLog("APPINSTD: uninstalled %s", bid.UTF8String);
            else consoleLog("APPINSTD: uninstall %s failed: %s", bid.UTF8String ?: "(none)", err.localizedDescription.UTF8String ?: "no bundle");
            sendJson(fd, ok ? 200 : 500, ok ? "OK" : "Internal Server Error",
                     ok ? @{@"ok": @YES, @"bundleId": bid} : @{@"ok": @NO, @"error": err.localizedDescription ?: @"bundle= missing"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([method isEqualToString:@"GET"] && [path isEqualToString:@"/shot"]) {
            NSString *divS = queryParam(query, @"div"), *fmt = queryParam(query, @"fmt");
            unsigned div = divS.length ? (unsigned)MAX(1, MIN(8, divS.intValue)) : 1;
            NSString *err = nil;
            NSData *img = takeScreenshot(div, [fmt isEqualToString:@"png"], &err);
            if (img) sendResponse(fd, 200, "OK", [fmt isEqualToString:@"png"] ? "image/png" : "image/jpeg", img.bytes, img.length);
            else sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": err ?: @"screenshot failed"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([path isEqualToString:@"/relay"]) {
            if ([method isEqualToString:@"POST"]) {
                unsigned long long len = strtoull(headers[@"content-length"].UTF8String ?: "0", NULL, 10);
                NSData *body = (len > 0 && len <= kMaxRelayBody) ? readBody(fd, bodyPre, bodyPreLen, len) : nil;
                if (!body) {
                    sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"relay body missing or too large"});
                } else {
                    pthread_mutex_lock(&gRelayLock);
                    bool relayOk = false;
                    int out = open(kRelayPath.fileSystemRepresentation, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
                    if (out >= 0) {
                        struct stat rst;
                        if (fstat(out, &rst) == 0 && rst.st_size + (off_t)body.length <= (16LL << 20)) {
                            (void)write(out, body.bytes, body.length);
                            if (((const char *)body.bytes)[body.length - 1] != '\n') (void)write(out, "\n", 1);
                            relayOk = true;
                        }
                        close(out);
                    }
                    pthread_mutex_unlock(&gRelayLock);
                    sendJson(fd, relayOk ? 200 : 507, relayOk ? "OK" : "Insufficient Storage", @{@"ok": @(relayOk)});
                }
            } else if ([method isEqualToString:@"GET"]) {
                unsigned long long since = strtoull(queryParam(query, @"since").UTF8String ?: "0", NULL, 10);
                pthread_mutex_lock(&gRelayLock);
                NSData *all = [NSData dataWithContentsOfFile:kRelayPath] ?: [NSData data];
                pthread_mutex_unlock(&gRelayLock);
                NSData *tail = since < all.length ? [all subdataWithRange:NSMakeRange((NSUInteger)since, all.length - (NSUInteger)since)] : [NSData data];
                sendResponse(fd, 200, "OK", "application/x-ndjson", tail.bytes, tail.length);
            } else {
                sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO});
            }
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if (![method isEqualToString:@"POST"] || ![path isEqualToString:@"/install"]) {
            sendJson(fd, 404, "Not Found", @{@"ok": @NO, @"error": @"not found"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }

        NSString *clStr = headers[@"content-length"];
        if (!clStr.length) {
            sendJson(fd, 411, "Length Required", @{@"ok": @NO, @"error": @"Content-Length required"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        char *endPtr = NULL;
        unsigned long long contentLen = strtoull(clStr.UTF8String, &endPtr, 10);
        if (!endPtr || *endPtr != '\0' || contentLen < 4 || contentLen > kMaxIpaBytes) {
            sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"invalid Content-Length"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }

        NSString *expect = [headers[@"expect"] lowercaseString];
        if ([expect isEqualToString:@"100-continue"]) {
            const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
            writeAll(fd, cont, strlen(cont));
        }

        NSString *tmpDir = [NSString stringWithFormat:@"/private/var/tmp/appinstd-%@", NSUUID.UUID.UUIDString];
        NSString *ipaPath = [tmpDir stringByAppendingPathComponent:@"install.ipa"];
        NSError *fsErr = nil;
        if (![NSFileManager.defaultManager createDirectoryAtPath:tmpDir
                withIntermediateDirectories:YES
                attributes:@{NSFilePosixPermissions: @0755}
                error:&fsErr]) {
            sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": fsErr.localizedDescription ?: @"mkdir failed"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        (void)chmod(tmpDir.fileSystemRepresentation, 0755);

        int outFd = open(ipaPath.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (outFd < 0) {
            [NSFileManager.defaultManager removeItemAtPath:tmpDir error:nil];
            sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": @"cannot create staging file"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        (void)fchmod(outFd, 0644);

        uint8_t *ioBuf = (uint8_t *)malloc(65536);
        uint64_t received = 0;
        uint8_t magic[4] = {0};
        bool ioOk = (ioBuf != NULL);

        if (ioOk && bodyPreLen > 0) {
            size_t take = bodyPreLen > contentLen ? (size_t)contentLen : bodyPreLen;
            for (size_t i = 0; i < take && received + i < 4; ++i) magic[received + i] = bodyPre[i];
            size_t off = 0;
            while (off < take) {
                ssize_t w = write(outFd, bodyPre + off, take - off);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) { ioOk = false; break; }
                off += (size_t)w;
            }
            received += take;
        }
        free(hdrBuf);
        hdrBuf = NULL;

        while (ioOk && received < contentLen) {
            size_t want = (contentLen - received) < 65536 ? (size_t)(contentLen - received) : 65536;
            ssize_t r = recv(fd, ioBuf, want, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { ioOk = false; break; }
            for (ssize_t i = 0; i < r && received + (uint64_t)i < 4; ++i) magic[received + (uint64_t)i] = ioBuf[i];
            if (received < 4 && received + (uint64_t)r >= 4 && memcmp(magic, "PK\x03\x04", 4) != 0) {
                ioOk = false;
                break;
            }
            size_t off = 0;
            while (off < (size_t)r) {
                ssize_t w = write(outFd, ioBuf + off, (size_t)r - off);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) { ioOk = false; break; }
                off += (size_t)w;
            }
            received += (uint64_t)r;
        }
        free(ioBuf);
        if (ioOk) (void)fsync(outFd);
        close(outFd);

        if (!ioOk || received != contentLen || memcmp(magic, "PK\x03\x04", 4) != 0) {
            [NSFileManager.defaultManager removeItemAtPath:tmpDir error:nil];
            sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"upload truncated or not a valid ZIP/.ipa"});
            close(fd);
            return NULL;
        }

        NSString *bundleId = queryParam(query, @"bundle_id");
        consoleLog("APPINSTD: installing %llu bytes (%s)", contentLen, isLoopback ? "loopback" : "lan");
        NSError *instErr = nil;
        BOOL installed = installIpaAtPath(ipaPath, bundleId, &instErr);
        [NSFileManager.defaultManager removeItemAtPath:tmpDir error:nil];

        if (installed) {
            consoleLog("APPINSTD: install ok (%llu bytes)", contentLen);
            sendJson(fd, 200, "OK", @{@"ok": @YES, @"bytes": @(contentLen)});
        } else {
            NSString *msg = instErr.localizedDescription ?: @"MobileInstallation rejected package";
            consoleLog("APPINSTD: install failed: %s", msg.UTF8String);
            sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": msg});
        }
        close(fd);
    }
    return NULL;
}

int main(void) {
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        umask(0022);

        // The token is made once and kept on the data volume (/private/var/db), so the Mac-side app manager is told it once,
        // not every boot. Deleting the file makes a new one at the next start.
        static const char *kTokenStore = "/private/var/db/unixnu-appinstd.token";
        bool kept = false;
        int sfd = open(kTokenStore, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (sfd >= 0) {
            char buf[13] = {0};
            if (read(sfd, buf, 12) == 12) {
                kept = true;
                for (int i = 0; i < 12; ++i)
                    if (!((buf[i] >= '0' && buf[i] <= '9') || (buf[i] >= 'A' && buf[i] <= 'F'))) kept = false;
                if (kept) memcpy(gBootToken, buf, 13);
            }
            close(sfd);
        }
        if (!kept) {
            uint8_t raw[6];
            arc4random_buf(raw, sizeof(raw));
            for (size_t i = 0; i < sizeof(raw); ++i) {
                snprintf(gBootToken + i * 2, 3, "%02X", raw[i]);
            }
            gBootToken[12] = '\0';
            sfd = open(kTokenStore, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (sfd >= 0) {
                (void)write(sfd, gBootToken, 12);
                close(sfd);
            }
        }

        int tfd = open("/private/var/tmp/unixnu-appinstd.token", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (tfd >= 0) {
            (void)write(tfd, gBootToken, 12);
            (void)write(tfd, "\n", 1);
            close(tfd);
        }

        int srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0) {
            consoleLog("APPINSTD: socket failed errno=%d", errno);
            return 1;
        }
        int one = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(kListenPort);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 16) != 0) {
            consoleLog("APPINSTD: bind/listen :%u failed errno=%d", kListenPort, errno);
            close(srv);
            return 1;
        }

        consoleLog("APPINSTD: listening :%u (127.0.0.1 open; LAN token=%s)", kListenPort, gBootToken);

        for (;;) {
            struct sockaddr_in peer;
            socklen_t peerLen = sizeof(peer);
            int cfd = accept(srv, (struct sockaddr *)&peer, &peerLen);
            if (cfd < 0) {
                if (errno == EINTR) continue;
                usleep(50000);
                continue;
            }
            ClientCtx *ctx = (ClientCtx *)malloc(sizeof(ClientCtx));
            if (!ctx) { close(cfd); continue; }
            ctx->fd = cfd;
            ctx->isLoopback = (ntohl(peer.sin_addr.s_addr) == INADDR_LOOPBACK);
            pthread_t th;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&th, &attr, handleClient, ctx) != 0) {
                close(cfd);
                free(ctx);
            }
            pthread_attr_destroy(&attr);
        }
    }
    return 0;
}

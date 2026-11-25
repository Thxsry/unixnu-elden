#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build isolated appsync/out-24b156-v30 from out-24b156-v29d:
  - Keeps v29d UniXNUAppSync.dylib (+BacklightMode.m) and patched backboardd (cc=5).
  - Rebuilds libexec/elden-bluetool with /dev/console tracing.
  - Updates xpc/launchd.plist: removes com.apple.prngseedd.plist (stops 10s seputil DYLD unnest
    churn) and hardens com.apple.BlueTool.plist (EnablePressuredExit=False, ThrottleInterval=3),
    then re-signs launchd.plist.sig.
  - Rebuilds libexec/unixnu-appinstd from unmodified unixnu-appinstd.m +
    0001-appinstd-haptics-and-hwstatus.patch + v30 enhancements:
      1. Direct tear-free latched DPU scanout capture via root-only kern.elden_fb_shot
         (100% panel-identical including Status Bar, Control Center, Volume HUD; serialized via
         gShotLock; CARenderServerRenderDisplay fallback).
      2. Live AVSystemController audio route/volume/category telemetry in /hwstatus.
      3. Authenticated POST /input -> writes root-only kern.elden_input_cmd (Wi-Fi HID injection).
      4. Authenticated POST /reboot-fastboot (requires X-Token + X-Elden-Confirm: fastboot).
      5. Authenticated GET /hwstatus (same JSON as /local/hwstatus for LAN autonomous harness).
Strictly READ-ONLY against out-24b156*, unixnu-appinstd.m, and UniXNU-upstream/*.
"""
from __future__ import annotations

import hashlib
import json
import plistlib
import re
import runpy
import shutil
import subprocess
import tempfile
from pathlib import Path

PROJECT = Path('<WORKSPACE>')
APPSYNC = PROJECT / 'artifacts/24b156/appsync'
BT_P2 = PROJECT / 'artifacts/24b156/bluetooth-p2'
SRC_OUT = APPSYNC / 'out-24b156-v29d'
DST_OUT = APPSYNC / 'out-24b156-v30'
RC4_PATCH = PROJECT / 'artifacts/24b156/elden-boot-app-v2/patches/0001-appinstd-haptics-and-hwstatus.patch'


def sha256(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def run(cmd, capture=False, **kw):
    return subprocess.run([str(x) for x in cmd], check=True, capture_output=capture, text=capture, **kw)


def apply_v30_appinstd_enhancements(src: str) -> str:
    # 1. Direct latched DPU scanout screenshot via kern.elden_fb_shot (serialized via gShotLock)
    old_shot_fn = 'static NSData *takeScreenshot(unsigned div, bool png, NSString **err) {'
    dpu_shot_prefix = '''typedef struct {
    uint64_t user_buf;
    uint64_t buf_bytes;
    uint32_t div;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t orig_w;
    uint32_t orig_h;
    uint32_t active_fmt;
    uint32_t source_kind;
} EldenFbShotReq;
static pthread_mutex_t gShotLock = PTHREAD_MUTEX_INITIALIZER;

static NSData *encodeCGImage(CGImageRef img, bool png) {
    NSMutableData *out = [NSMutableData data];
    CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out,
                                                                 png ? CFSTR("public.png") : CFSTR("public.jpeg"), 1, NULL);
    if (!dst) return nil;
    NSDictionary *opts = png ? @{} : @{(id)kCGImageDestinationLossyCompressionQuality: @0.88};
    CGImageDestinationAddImage(dst, img, (__bridge CFDictionaryRef)opts);
    bool ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
    return ok ? out : nil;
}

static NSData *takeDpuScreenshotLocked(unsigned div, bool png, NSString **err) {
    unsigned clampedDiv = div < 1 ? 1 : (div > 8 ? 8 : div);
    size_t maxW = (2048u + clampedDiv - 1u) / clampedDiv;
    size_t maxH = (3200u + clampedDiv - 1u) / clampedDiv;
    size_t cap = maxW * maxH * 4u + 65536u;
    void *buf = malloc(cap);
    if (!buf) {
        if (err) *err = @"shot buffer malloc failed";
        return nil;
    }
    EldenFbShotReq req = {0};
    req.user_buf = (uint64_t)(uintptr_t)buf;
    req.buf_bytes = (uint64_t)cap;
    req.div = clampedDiv;
    size_t reqSz = sizeof(req);
    int rc = sysctlbyname("kern.elden_fb_shot", &req, &reqSz, &req, sizeof(req));
    if (rc != 0 || reqSz != sizeof(req) || req.width < 16 || req.height < 16 ||
        (uint64_t)req.stride * (uint64_t)req.height > cap) {
        int en = errno;
        free(buf);
        if (en != ENOENT) {
            consoleLog("APPINSTD: kern.elden_fb_shot failed rc=%d errno=%d", rc, en);
        }
        return nil;
    }
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(buf, req.width, req.height, 8, req.stride, cs,
                                             kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = ctx ? CGBitmapContextCreateImage(ctx) : NULL;
    if (ctx) CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    free(buf);
    if (!img) {
        if (err) *err = @"dpu CGImage creation failed";
        return nil;
    }
    NSData *out = encodeCGImage(img, png);
    CGImageRelease(img);
    if (!out) {
        if (err) *err = @"dpu image encode failed";
        return nil;
    }
    static unsigned gDpuShotLog = 0;
    if (++gDpuShotLog <= 12 || (gDpuShotLog & 31) == 0) {
        consoleLog("APPINSTD: shot dpu %ux%u (orig %ux%u fmt=%#x src=%u) div=%u png=%d bytes=%lu",
                   req.width, req.height, req.orig_w, req.orig_h, req.active_fmt, req.source_kind,
                   clampedDiv, png ? 1 : 0, (unsigned long)out.length);
    }
    return out;
}

static NSData *takeScreenshotFallbackLocked(unsigned div, bool png, NSString **err) {'''
    assert src.count(old_shot_fn) == 1, 'takeScreenshot fn anchor not found'
    src = src.replace(old_shot_fn, dpu_shot_prefix, 1)

    old_shot = '''        CGRect b = ((CGRect (*)(id, SEL))objc_msgSend)(disp, NSSelectorFromString(@"bounds"));
        if (b.size.width >= 16 && b.size.height >= 16) { W = (size_t)b.size.width; H = (size_t)b.size.height; }'''
    new_shot = '''        CGRect b = ((CGRect (*)(id, SEL))objc_msgSend)(disp, NSSelectorFromString(@"bounds"));
        if (b.size.width >= 16 && b.size.height >= 16) { W = (size_t)b.size.width; H = (size_t)b.size.height; }
        SEL modeSel = NSSelectorFromString(@"currentMode");
        if ([disp respondsToSelector:modeSel]) {
            id mode = ((id (*)(id, SEL))objc_msgSend)(disp, modeSel);
            SEL wSel = NSSelectorFromString(@"width"), hSel = NSSelectorFromString(@"height");
            if (mode && [mode respondsToSelector:wSel] && [mode respondsToSelector:hSel]) {
                size_t mw = ((size_t (*)(id, SEL))objc_msgSend)(mode, wSel);
                size_t mh = ((size_t (*)(id, SEL))objc_msgSend)(mode, hSel);
                if (mw > W && mh > H && mw <= 8192 && mh <= 8192) { W = mw; H = mh; }
            }
        }'''
    assert src.count(old_shot) == 1, 'takeScreenshot bounds anchor not found'
    src = src.replace(old_shot, new_shot, 1)

    old_shot_ret = '    if (!ok) { *err = @"image encode failed"; return nil; }\n    return out;\n}'
    new_shot_ret = '''    if (!ok) { *err = @"image encode failed"; return nil; }
    static unsigned gShotLog = 0;
    if (++gShotLog <= 8 || (gShotLog & 31) == 0)
        consoleLog("APPINSTD: shot ca %zux%zu div=%u png=%d bytes=%lu", W, H, div, png ? 1 : 0, (unsigned long)out.length);
    return out;
}

static NSData *takeScreenshot(unsigned div, bool png, NSString **err) {
    pthread_mutex_lock(&gShotLock);
    NSData *out = takeDpuScreenshotLocked(div, png, err);
    if (!out) {
        if (err) *err = nil;
        out = takeScreenshotFallbackLocked(div, png, err);
    }
    pthread_mutex_unlock(&gShotLock);
    return out;
}'''
    assert src.count(old_shot_ret) == 1, 'takeScreenshot return anchor not found'
    src = src.replace(old_shot_ret, new_shot_ret, 1)

    # 2. Live AVSystemController audio route/volume/category telemetry in buildLocalHwStatus()
    old_hw_fn = 'static NSDictionary *buildLocalHwStatus(void) {'
    audio_helper = '''static NSDictionary *buildLocalAudioStatus(void) {
    NSMutableDictionary *d = [NSMutableDictionary dictionaryWithDictionary:@{@"loaded": @NO}];
    @try {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            if (!dlopen("/System/Library/PrivateFrameworks/MediaExperience.framework/MediaExperience", RTLD_LAZY)) {
                (void)dlopen("/System/Library/PrivateFrameworks/Celestial.framework/Celestial", RTLD_LAZY);
            }
        });
        Class cls = objc_getClass("AVSystemController");
        SEL sharedSel = NSSelectorFromString(@"sharedAVSystemController");
        if (!cls || ![cls respondsToSelector:sharedSel]) return d;
        id avsc = ((id (*)(id, SEL))objc_msgSend)(cls, sharedSel);
        if (!avsc) return d;
        d[@"loaded"] = @YES;

        SEL hasVolSel = NSSelectorFromString(@"currentRouteHasVolumeControl");
        if ([avsc respondsToSelector:hasVolSel]) {
            BOOL hasVol = ((BOOL (*)(id, SEL))objc_msgSend)(avsc, hasVolSel);
            d[@"has_volume_control"] = @(hasVol);
        }
        SEL attrSel = NSSelectorFromString(@"attributeForKey:");
        if ([avsc respondsToSelector:attrSel]) {
            id route = ((id (*)(id, SEL, id))objc_msgSend)(avsc, attrSel, @"ActiveAudioRoute");
            if ([route isKindOfClass:[NSString class]]) d[@"active_route"] = route;
            id picked = ((id (*)(id, SEL, id))objc_msgSend)(avsc, attrSel, @"PickedRoute");
            if ([picked isKindOfClass:[NSDictionary class]]) {
                NSDictionary *pd = (NSDictionary *)picked;
                for (NSString *k in @[@"RouteName", @"RouteType", @"RouteDetailedDescription_Name", @"AVAudioRouteName"]) {
                    id v = pd[k];
                    if ([v isKindOfClass:[NSString class]] || [v isKindOfClass:[NSNumber class]]) {
                        d[[@"picked_" stringByAppendingString:k]] = v;
                    }
                }
            }
        }
        SEL actVolSel = NSSelectorFromString(@"getActiveCategoryVolume:andName:");
        if ([avsc respondsToSelector:actVolSel]) {
            float vol = -1.0f;
            __autoreleasing NSString *cat = nil;
            BOOL ok = ((BOOL (*)(id, SEL, float *, NSString * __autoreleasing *))objc_msgSend)(avsc, actVolSel, &vol, &cat);
            d[@"active_volume_ok"] = @(ok);
            if (ok) {
                d[@"active_volume"] = @(vol);
                if ([cat isKindOfClass:[NSString class]]) d[@"active_category"] = cat;
            }
        }
        SEL catVolSel = NSSelectorFromString(@"getVolume:forCategory:");
        if ([avsc respondsToSelector:catVolSel]) {
            float mvol = -1.0f, rvol = -1.0f;
            if (((BOOL (*)(id, SEL, float *, id))objc_msgSend)(avsc, catVolSel, &mvol, @"Audio/Video")) {
                d[@"media_volume"] = @(mvol);
            }
            if (((BOOL (*)(id, SEL, float *, id))objc_msgSend)(avsc, catVolSel, &rvol, @"Ringtone")) {
                d[@"ringtone_volume"] = @(rvol);
            }
        }
    } @catch (NSException *ex) {
        d[@"exception"] = ex.reason ?: ex.name ?: @"exception";
    }
    return d;
}

''' + old_hw_fn
    assert src.count(old_hw_fn) == 1, 'buildLocalHwStatus anchor not found'
    src = src.replace(old_hw_fn, audio_helper, 1)

    old_hw_ret = '''        @"bt_bootstrap": btDict,
        @"haptics": hapDict,
        @"battery": batDict,'''
    new_hw_ret = '''        @"bt_bootstrap": btDict,
        @"haptics": hapDict,
        @"battery": batDict,
        @"audio": buildLocalAudioStatus(),'''
    assert src.count(old_hw_ret) == 1, 'buildLocalHwStatus return anchor not found'
    src = src.replace(old_hw_ret, new_hw_ret, 1)

    # 3. Add handleInputCmd helper right before ClientCtx
    old_ctx = 'typedef struct {\n    int fd;\n    bool isLoopback;\n} ClientCtx;'
    input_helper = '''static void handleInputCmd(int fd,
                           const uint8_t *bodyPre,
                           size_t bodyPreLen,
                           NSDictionary<NSString *, NSString *> *headers,
                           NSString *query) {
    NSString *cmdStr = nil;
    NSString *clStr = headers[@"content-length"];
    if (clStr.length > 0) {
        char *endPtr = NULL;
        unsigned long long contentLen = strtoull(clStr.UTF8String, &endPtr, 10);
        if (!endPtr || *endPtr != '\\0' || contentLen > 256) {
            sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"invalid_input_body_length"});
            return;
        }
        if (contentLen > 0) {
            NSData *body = readBody(fd, bodyPre, bodyPreLen, contentLen);
            if (!body) {
                sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"incomplete_input_body"});
                return;
            }
            NSString *raw = [[NSString alloc] initWithData:body encoding:NSUTF8StringEncoding];
            NSString *trim = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            if ([trim hasPrefix:@"{"]) {
                id parsed = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
                if ([parsed isKindOfClass:[NSDictionary class]]) {
                    id c = ((NSDictionary *)parsed)[@"cmd"] ?: ((NSDictionary *)parsed)[@"command"];
                    if ([c isKindOfClass:[NSString class]]) cmdStr = (NSString *)c;
                }
            } else {
                cmdStr = trim;
            }
        }
    }
    if (!cmdStr.length) {
        cmdStr = queryParam(query, @"cmd");
    }
    if (!cmdStr.length) {
        sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"missing_input_cmd"});
        return;
    }
    const char *utf8 = cmdStr.UTF8String;
    size_t len = utf8 ? strlen(utf8) : 0;
    if (len == 0 || len >= 95) {
        sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"invalid_input_cmd_len"});
        return;
    }
    if (sysctlbyname("kern.elden_input_cmd", NULL, NULL, (void *)utf8, len) != 0) {
        int en = errno;
        int code = (en == ENOENT) ? 501 : (en == ENODEV) ? 503 : (en == EINVAL) ? 400 : 500;
        const char *rsn = (code == 501) ? "Not Implemented" : (code == 503) ? "Service Unavailable" : (code == 400) ? "Bad Request" : "Internal Server Error";
        sendJson(fd, code, rsn, @{@"ok": @NO, @"error": @"input_cmd_failed", @"errno": @(en), @"detail": @(strerror(en)), @"cmd": cmdStr});
        return;
    }
    sendJson(fd, 200, "OK", @{@"ok": @YES, @"cmd": cmdStr});
}

''' + old_ctx
    assert src.count(old_ctx) == 1, 'ClientCtx anchor not found'
    src = src.replace(old_ctx, input_helper, 1)

    # 4. Wire authenticated GET /hwstatus, POST /input, POST /reboot-fastboot right after GET /shot
    old_shot_route = '''        if ([method isEqualToString:@"GET"] && [path isEqualToString:@"/shot"]) {
            NSString *divS = queryParam(query, @"div"), *fmt = queryParam(query, @"fmt");
            unsigned div = divS.length ? (unsigned)MAX(1, MIN(8, divS.intValue)) : 1;
            NSString *err = nil;
            NSData *img = takeScreenshot(div, [fmt isEqualToString:@"png"], &err);
            if (img) sendResponse(fd, 200, "OK", [fmt isEqualToString:@"png"] ? "image/png" : "image/jpeg", img.bytes, img.length);
            else sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": err ?: @"screenshot failed"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }'''
    new_shot_route = old_shot_route + '''
        if ([method isEqualToString:@"GET"] && [path isEqualToString:@"/hwstatus"]) {
            sendJson(fd, 200, "OK", buildLocalHwStatus());
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([method isEqualToString:@"POST"] && [path isEqualToString:@"/input"]) {
            handleInputCmd(fd, bodyPre, bodyPreLen, headers, query);
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([method isEqualToString:@"POST"] && [path isEqualToString:@"/reboot-fastboot"]) {
            handleLocalReboot(fd, @"fastboot", 2, headers[@"x-elden-confirm"]);
            free(hdrBuf);
            close(fd);
            return NULL;
        }'''
    assert src.count(old_shot_route) == 1, '/shot route anchor not found'
    src = src.replace(old_shot_route, new_shot_route, 1)
    return src


def codesign_cdhash(path: Path) -> str:
    det = run(['codesign', '-d', '--verbose=4', path], capture=True).stderr
    assert re.search(r'^Page size=4096$', det, re.M), det
    return re.search(r'^CDHash=([a-f0-9]{40})$', det, re.M)[1]


def main() -> int:
    orig_src_sha = sha256(APPSYNC / 'unixnu-appinstd.m')
    if DST_OUT.exists():
        shutil.rmtree(DST_OUT)
    shutil.copytree(SRC_OUT, DST_OUT)

    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], capture=True).stdout.strip()
    boot_runtime = runpy.run_path(str(PROJECT / 'UniXNU-upstream/scripts/build-boot-runtime.py'))

    meta_path = DST_OUT / 'appsync-overlay.json'
    meta = json.loads(meta_path.read_text())

    # 1. Rebuild & sign unixnu-appinstd
    with tempfile.TemporaryDirectory(prefix='elden-appinstd-v30-') as tmp_str:
        tmp = Path(tmp_str)
        src_copy = tmp / 'unixnu-appinstd.m'
        shutil.copy2(APPSYNC / 'unixnu-appinstd.m', src_copy)
        run(['patch', '-p1', '--fuzz=0', '-i', str(RC4_PATCH)], cwd=tmp)
        src_copy.write_text(apply_v30_appinstd_enhancements(src_copy.read_text()))

        dst_bin = DST_OUT / 'libexec/unixnu-appinstd'
        run([
            'xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
            '-fobjc-arc', '-O2', '-Wall', '-Wextra', '-Werror',
            '-framework', 'Foundation', '-framework', 'IOSurface', '-framework', 'ImageIO',
            '-framework', 'CoreGraphics', '-framework', 'QuartzCore',
            src_copy, '-o', dst_bin,
        ])
        ent = tmp / 'appinstd-entitlements.plist'
        ent.write_bytes(plistlib.dumps({
            'application-identifier': 'org.unixnu.appinstd',
            'platform-application': True,
            'com.apple.private.InstallCoordination.allowed': True,
            'com.apple.private.MobileContainerManager.otherIdLookup': True,
            'com.apple.usermanagerd.persona.fetch': True,
            'com.apple.QuartzCore.global-capture': True,
            'com.apple.QuartzCore.secure-capture': True,
            'com.apple.security.exception.iokit-user-client-class': ['IOSurfaceRootUserClient'],
            'com.apple.private.mobileinstall.allowedSPI': [
                'Install', 'InstallForLaunchServices', 'Lookup',
                'UninstallForLaunchServices', 'Browse', 'InstallLocalProvisioned',
            ],
            'com.apple.security.exception.mach-lookup.global-name': [
                'com.apple.mobile.installd',
                'com.apple.installcoordinationd',
                'com.apple.CARenderServer',
            ],
        }))
        run([
            'codesign', '--force', '--sign', '-', '--pagesize', '4096',
            '--digest-algorithm', 'sha256', '--identifier', 'org.unixnu.appinstd',
            '--entitlements', ent, dst_bin,
        ])
        run(['codesign', '--verify', '--strict', dst_bin])
        cdhash = codesign_cdhash(dst_bin)

        bin_bytes = dst_bin.read_bytes()
        for tok in (b'/local/haptics', b'/local/hwstatus', b'/input', b'/hwstatus', b'/reboot-fastboot',
                    b'kern.elden_input_cmd', b'kern.elden_fb_shot', b'AVSystemController', b'currentRouteHasVolumeControl'):
            assert tok in bin_bytes, f'missing {tok!r} in unixnu-appinstd'
        digest = hashlib.sha256(bin_bytes).hexdigest()

        meta['files']['libexec/unixnu-appinstd'].update({
            'cdhash': cdhash,
            'sha256': digest,
            'bytes': len(bin_bytes),
        })
        meta['signatures']['unixnu-appinstd'] = cdhash
        updated_entry = False
        for item in meta['appsync_entries']:
            if item['name'] == 'appsync/libexec/unixnu-appinstd':
                item['sha256'] = digest
                item['bytes'] = len(bin_bytes)
                updated_entry = True
                break
        assert updated_entry

    # 2. Rebuild & sign elden-bluetool (with /dev/console logging)
    dst_bt = DST_OUT / 'libexec/elden-bluetool'
    run([
        'xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
        '-Oz', '-Wall', '-Wextra', '-Werror',
        '-I', BT_P2 / 'kernel', '-I', BT_P2 / 'userland',
        BT_P2 / 'userland/elden_bluetool_reply.c', BT_P2 / 'userland/elden-bluetool.c',
        '-o', dst_bt,
    ])
    run([
        'codesign', '--force', '--sign', '-', '--pagesize', '4096',
        '--digest-algorithm', 'sha256', '--identifier', 'com.apple.BlueTool',
        '--entitlements', BT_P2 / 'userland/entitlements.plist', dst_bt,
    ])
    run(['codesign', '--verify', '--strict', dst_bt])
    bt_cdhash = codesign_cdhash(dst_bt)
    bt_bytes = dst_bt.read_bytes()
    assert b'ELDEN-BLUETOOL:' in bt_bytes
    bt_sha = hashlib.sha256(bt_bytes).hexdigest()

    meta['files']['libexec/elden-bluetool'].update({
        'cdhash': bt_cdhash,
        'sha256': bt_sha,
        'bytes': len(bt_bytes),
    })
    meta['signatures']['elden-bluetool'] = bt_cdhash
    updated_bt = False
    for item in meta['appsync_entries']:
        if item['name'] == 'appsync/libexec/elden-bluetool':
            item['sha256'] = bt_sha
            item['bytes'] = len(bt_bytes)
            updated_bt = True
            break
    assert updated_bt

    # 3. Update merged xpc/launchd.plist: remove com.apple.prngseedd.plist + harden com.apple.BlueTool.plist
    lp_path = DST_OUT / 'xpc/launchd.plist'
    lp = plistlib.loads(lp_path.read_bytes())
    prng_key = '/System/Library/LaunchDaemons/com.apple.prngseedd.plist'
    assert prng_key in lp['LaunchDaemons'], f'{prng_key} missing from LaunchDaemons'
    del lp['LaunchDaemons'][prng_key]
    bt_key = '/System/Library/LaunchDaemons/com.apple.BlueTool.plist'
    assert bt_key in lp['LaunchDaemons'], f'{bt_key} missing from LaunchDaemons'
    lp['LaunchDaemons'][bt_key]['EnablePressuredExit'] = False
    lp['LaunchDaemons'][bt_key]['ThrottleInterval'] = 3
    lp_path.write_bytes(plistlib.dumps(lp, fmt=plistlib.FMT_BINARY))
    sig_report = boot_runtime['sign_launchd_cache'](lp_path)
    sig_path = DST_OUT / 'xpc/launchd.plist.sig'

    meta['wifi_xpc_override']['launchd_cache_cdhash'] = sig_report['cdhash']
    for item in meta['wifi_xpc_override']['entries']:
        if item['name'] == 'wifi-xpc/launchd.plist':
            item['sha256'] = sha256(lp_path)
            item['bytes'] = lp_path.stat().st_size
        elif item['name'] == 'wifi-xpc/launchd.plist.sig':
            item['sha256'] = sha256(sig_path)
            item['bytes'] = sig_path.stat().st_size

    meta_path.write_text(json.dumps(meta, indent=2) + '\n')

    assert sha256(APPSYNC / 'unixnu-appinstd.m') == orig_src_sha
    print(f'PASS: appsync/out-24b156-v30 built & signed:')
    print(f'  unixnu-appinstd CDHash={cdhash} ({len(bin_bytes)} B, DPU shot + AVSystemController)')
    print(f'  elden-bluetool  CDHash={bt_cdhash} ({len(bt_bytes)} B, +console trace)')
    print(f'  launchd.plist   CDHash={sig_report["cdhash"]} (-prngseedd, BlueTool hardened)')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build isolated appsync/out-24b156-v31 from out-24b156-v29d:
  - Includes all v30 enhancements (DPU latched /shot, AVSystemController /hwstatus,
    authenticated POST /input, POST /reboot-fastboot, hardened BlueTool, -prngseedd).
  - Adds authenticated GET /mem (and loopback GET /local/mem):
      * System-wide VM page stats (free/active/inactive/wired/compressed/available MiB)
      * Per-process phys_footprint, lifetime_max_phys_footprint, resident, wired MiB
        via proc_listallpids + proc_name + proc_pid_rusage(RUSAGE_INFO_V4) sorted by
        phys_footprint descending (optional ?name=<substr>&limit=<n>).
Strictly READ-ONLY against out-24b156-v29d, out-24b156-v30, build-appsync-v30.py,
unixnu-appinstd.m, and UniXNU-upstream/*.
"""
from __future__ import annotations

import hashlib
import importlib.util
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
DST_OUT = APPSYNC / 'out-24b156-v31'
RC4_PATCH = PROJECT / 'artifacts/24b156/elden-boot-app-v2/patches/0001-appinstd-haptics-and-hwstatus.patch'


def sha256(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def run(cmd, capture=False, **kw):
    return subprocess.run([str(x) for x in cmd], check=True, capture_output=capture, text=capture, **kw)


def load_v30_enhancer():
    spec = importlib.util.spec_from_file_location('build_appsync_v30', APPSYNC / 'build-appsync-v30.py')
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.apply_v30_appinstd_enhancements


def apply_v31_mem_enhancements(src: str) -> str:
    old_inc = '#import <sys/sysctl.h>'
    new_inc = '#import <sys/sysctl.h>\n#import <sys/resource.h>\n#import <mach/mach.h>'
    assert src.count(old_inc) == 1, 'sys/sysctl.h anchor not found'
    src = src.replace(old_inc, new_inc, 1)

    old_ctx = 'typedef struct {\n    int fd;\n    bool isLoopback;\n} ClientCtx;'
    mem_helper = '''typedef int (*proc_listallpids_fn)(void *buffer, int buffersize);
typedef int (*proc_name_fn)(int pid, void *buffer, uint32_t buffersize);
typedef int (*proc_pid_rusage_fn)(int pid, int flavor, rusage_info_t *buffer);

static NSDictionary *buildMemReport(NSString *query) {
    NSString *filter = queryParam(query, @"name");
    NSString *limitS = queryParam(query, @"limit");
    NSUInteger limit = limitS.length ? (NSUInteger)MAX(1, MIN(200, limitS.intValue)) : 40;

    uint64_t memsize = 0;
    size_t msz = sizeof(memsize);
    (void)sysctlbyname("hw.memsize", &memsize, &msz, NULL, 0);

    vm_size_t pageSize = 4096;
    (void)host_page_size(mach_host_self(), &pageSize);
    vm_statistics64_data_t vmstat = {0};
    mach_msg_type_number_t vmcnt = HOST_VM_INFO64_COUNT;
    kern_return_t vkr = host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vmstat, &vmcnt);

    NSMutableDictionary *vmDict = [NSMutableDictionary dictionary];
    vmDict[@"page_size"] = @(pageSize);
    vmDict[@"total_mb"] = @((double)memsize / (1024.0 * 1024.0));
    if (vkr == KERN_SUCCESS) {
        double psMb = (double)pageSize / (1024.0 * 1024.0);
        vmDict[@"free_mb"] = @((double)vmstat.free_count * psMb);
        vmDict[@"active_mb"] = @((double)vmstat.active_count * psMb);
        vmDict[@"inactive_mb"] = @((double)vmstat.inactive_count * psMb);
        vmDict[@"wire_mb"] = @((double)vmstat.wire_count * psMb);
        vmDict[@"compressor_mb"] = @((double)vmstat.compressor_page_count * psMb);
        vmDict[@"internal_mb"] = @((double)vmstat.internal_page_count * psMb);
        vmDict[@"external_mb"] = @((double)vmstat.external_page_count * psMb);
        vmDict[@"purgeable_mb"] = @((double)vmstat.purgeable_count * psMb);
        vmDict[@"speculative_mb"] = @((double)vmstat.speculative_count * psMb);
    }

    proc_listallpids_fn fnList = (proc_listallpids_fn)dlsym(RTLD_DEFAULT, "proc_listallpids");
    proc_name_fn fnName = (proc_name_fn)dlsym(RTLD_DEFAULT, "proc_name");
    proc_pid_rusage_fn fnRusage = (proc_pid_rusage_fn)dlsym(RTLD_DEFAULT, "proc_pid_rusage");
    NSMutableArray<NSDictionary *> *procs = [NSMutableArray array];
    int totalPids = 0;
    int rusageOk = 0;
    int firstErr = 0;

    if (fnList && fnName && fnRusage) {
        int est = fnList(NULL, 0);
        if (est > 0) {
            int cap = est + 64;
            pid_t *pids = (pid_t *)calloc((size_t)cap, sizeof(pid_t));
            if (pids) {
                int n = fnList(pids, (int)((size_t)cap * sizeof(pid_t)));
                if (n > cap) n = cap;
                totalPids = n;
                for (int i = 0; i < n; ++i) {
                    pid_t pid = pids[i];
                    if (pid <= 0) continue;
                    char nameBuf[128] = {0};
                    (void)fnName(pid, nameBuf, (uint32_t)sizeof(nameBuf) - 1u);
                    NSString *name = nameBuf[0] ? @(nameBuf) : [NSString stringWithFormat:@"pid-%d", pid];
                    if (filter.length && [name rangeOfString:filter options:NSCaseInsensitiveSearch].location == NSNotFound) {
                        continue;
                    }
                    struct rusage_info_v4 ri = {0};
                    if (fnRusage(pid, RUSAGE_INFO_V4, (rusage_info_t *)&ri) == 0) {
                        ++rusageOk;
                        [procs addObject:@{
                            @"pid": @(pid),
                            @"name": name,
                            @"phys_mb": @(round((double)ri.ri_phys_footprint / (1024.0 * 1024.0) * 100.0) / 100.0),
                            @"peak_mb": @(round((double)ri.ri_lifetime_max_phys_footprint / (1024.0 * 1024.0) * 100.0) / 100.0),
                            @"rss_mb": @(round((double)ri.ri_resident_size / (1024.0 * 1024.0) * 100.0) / 100.0),
                            @"wired_mb": @(round((double)ri.ri_wired_size / (1024.0 * 1024.0) * 100.0) / 100.0),
                            @"phys_bytes": @(ri.ri_phys_footprint),
                            @"peak_bytes": @(ri.ri_lifetime_max_phys_footprint),
                        }];
                    } else if (!firstErr) {
                        firstErr = errno;
                    }
                }
                free(pids);
            }
        }
    }

    [procs sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
        uint64_t pa = [a[@"phys_bytes"] unsignedLongLongValue];
        uint64_t pb = [b[@"phys_bytes"] unsignedLongLongValue];
        if (pa > pb) return NSOrderedAscending;
        if (pa < pb) return NSOrderedDescending;
        return NSOrderedSame;
    }];
    if (procs.count > limit) {
        [procs removeObjectsInRange:NSMakeRange(limit, procs.count - limit)];
    }

    return @{
        @"ok": @YES,
        @"vm": vmDict,
        @"total_pids": @(totalPids),
        @"rusage_ok": @(rusageOk),
        @"first_rusage_errno": @(firstErr),
        @"procs": procs,
    };
}

static id sanitizeForJson(id obj, int depth) {
    if (!obj || obj == (id)kCFNull || depth > 8) return [NSNull null];
    if ([obj isKindOfClass:[NSString class]]) return obj;
    if ([obj isKindOfClass:[NSNumber class]]) {
        double v = [(NSNumber *)obj doubleValue];
        if (isnan(v) || isinf(v)) return [obj description];
        return obj;
    }
    if ([obj isKindOfClass:[NSArray class]]) {
        NSMutableArray *arr = [NSMutableArray array];
        for (id it in (NSArray *)obj) [arr addObject:sanitizeForJson(it, depth + 1)];
        return arr;
    }
    if ([obj isKindOfClass:[NSDictionary class]]) {
        NSMutableDictionary *d = [NSMutableDictionary dictionary];
        [(NSDictionary *)obj enumerateKeysAndObjectsUsingBlock:^(id k, id v, BOOL *stop) {
            (void)stop;
            d[[k description]] = sanitizeForJson(v, depth + 1);
        }];
        return d;
    }
    if ([obj isKindOfClass:[NSData class]]) {
        NSData *dt = (NSData *)obj;
        NSMutableString *hex = [NSMutableString stringWithFormat:@"<data:%lu:", (unsigned long)dt.length];
        const uint8_t *b = (const uint8_t *)dt.bytes;
        NSUInteger n = MIN(dt.length, (NSUInteger)16);
        for (NSUInteger i = 0; i < n; ++i) [hex appendFormat:@"%02x", b[i]];
        [hex appendString:@">"];
        return hex;
    }
    return [obj description];
}

static NSDictionary *buildCbStatus(void) {
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    void *h = dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_NOW);
    out[@"dlopen_ok"] = @(h != NULL);
    if (h) {
        Class cls = NSClassFromString(@"BrightnessSystemClient");
        id cli = cls ? [[cls alloc] init] : nil;
        out[@"client_ok"] = @(cli != nil);
        if (cli) {
            SEL sel = NSSelectorFromString(@"copyPropertyForKey:");
            if ([cli respondsToSelector:sel]) {
                id (*fn)(id, SEL, NSString *) = (id (*)(id, SEL, NSString *))objc_msgSend;
                NSArray<NSString *> *keys = @[
                    @"StatusInfo", @"DisplayBrightness", @"DisplayBrightnessFactor",
                    @"DisplayBrightnessIgnored", @"DisplayMode", @"DisplayStateControlSupported",
                    @"DisplayAutoBrightnessActive", @"BLControlAlsSupported", @"EventTimestamps",
                    @"CBUIBrightnessNotificationTakenOver",
                ];
                NSMutableDictionary *props = [NSMutableDictionary dictionary];
                for (NSString *k in keys) {
                    id v = fn(cli, sel, k);
                    props[k] = v ? sanitizeForJson(v, 0) : [NSNull null];
                }
                out[@"cb"] = props;
            }
        }
    }
    void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    if (io) {
        typedef uint32_t (*matching_fn)(const char *);
        typedef uint32_t (*get_svc_fn)(uint32_t, CFDictionaryRef);
        typedef CFTypeRef (*create_prop_fn)(uint32_t, CFStringRef, CFAllocatorRef, uint32_t);
        typedef int (*release_fn)(uint32_t);
        typedef CFMutableDictionaryRef (*svc_match_fn)(const char *);
        svc_match_fn fnMatch = (svc_match_fn)dlsym(io, "IOServiceMatching");
        get_svc_fn fnGet = (get_svc_fn)dlsym(io, "IOServiceGetMatchingService");
        create_prop_fn fnProp = (create_prop_fn)dlsym(io, "IORegistryEntryCreateCFProperty");
        release_fn fnRel = (release_fn)dlsym(io, "IOObjectRelease");
        (void)(matching_fn)0;
        if (fnMatch && fnGet && fnProp && fnRel) {
            uint32_t svc = fnGet(0, fnMatch("AppleARMBacklight"));
            out[@"ioreg_svc"] = @(svc);
            if (svc) {
                NSMutableDictionary *ioProps = [NSMutableDictionary dictionary];
                for (NSString *k in @[@"brightness-nits", @"IODisplayParameters", @"DisplayBrightness",
                                      @"DisplayBrightnessSliderPosition", @"DisplayBrightnessNitsNVRAM",
                                      @"backlight-control", @"brightness-nits-cap"]) {
                    CFTypeRef cfv = fnProp(svc, (__bridge CFStringRef)k, kCFAllocatorDefault, 0);
                    if (cfv) {
                        id v = CFBridgingRelease(cfv);
                        ioProps[k] = sanitizeForJson(v, 0);
                    } else {
                        ioProps[k] = [NSNull null];
                    }
                }
                out[@"ioreg"] = ioProps;
                fnRel(svc);
            }
        }
    }
    return out;
}

''' + old_ctx
    assert src.count(old_ctx) == 1, 'ClientCtx anchor not found'
    src = src.replace(old_ctx, mem_helper, 1)

    old_hw_route = '''        if ([method isEqualToString:@"GET"] && [path isEqualToString:@"/hwstatus"]) {
            sendJson(fd, 200, "OK", buildLocalHwStatus());
            free(hdrBuf);
            close(fd);
            return NULL;
        }'''
    new_hw_route = old_hw_route + '''
        if ([method isEqualToString:@"GET"] && ([path isEqualToString:@"/mem"] || [path isEqualToString:@"/local/mem"])) {
            sendJson(fd, 200, "OK", buildMemReport(query));
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([method isEqualToString:@"GET"] && ([path isEqualToString:@"/cbstatus"] || [path isEqualToString:@"/local/cbstatus"])) {
            sendJson(fd, 200, "OK", buildCbStatus());
            free(hdrBuf);
            close(fd);
            return NULL;
        }'''
    assert src.count(old_hw_route) == 1, '/hwstatus route anchor not found'
    src = src.replace(old_hw_route, new_hw_route, 1)
    return src


def codesign_cdhash(path: Path) -> str:
    det = run(['codesign', '-d', '--verbose=4', path], capture=True).stderr
    assert re.search(r'^Page size=4096$', det, re.M), det
    return re.search(r'^CDHash=([a-f0-9]{40})$', det, re.M)[1]


def main() -> int:
    orig_src_sha = sha256(APPSYNC / 'unixnu-appinstd.m')
    apply_v30 = load_v30_enhancer()

    if DST_OUT.exists():
        shutil.rmtree(DST_OUT)
    shutil.copytree(SRC_OUT, DST_OUT)

    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], capture=True).stdout.strip()
    boot_runtime = runpy.run_path(str(PROJECT / 'UniXNU-upstream/scripts/build-boot-runtime.py'))

    meta_path = DST_OUT / 'appsync-overlay.json'
    meta = json.loads(meta_path.read_text())

    # 1. Rebuild & sign unixnu-appinstd with v30 + v31 /mem telemetry
    with tempfile.TemporaryDirectory(prefix='elden-appinstd-v31-') as tmp_str:
        tmp = Path(tmp_str)
        src_copy = tmp / 'unixnu-appinstd.m'
        shutil.copy2(APPSYNC / 'unixnu-appinstd.m', src_copy)
        run(['patch', '-p1', '--fuzz=0', '-i', str(RC4_PATCH)], cwd=tmp)
        text = apply_v30(src_copy.read_text())
        text = apply_v31_mem_enhancements(text)
        src_copy.write_text(text)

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
                'com.apple.backlightd',
            ],
        }))
        run([
            'codesign', '--force', '--sign', '-', '--pagesize', '4096',
            '--digest-algorithm', 'sha256', '--timestamp=none',
            '--identifier', 'org.unixnu.appinstd',
            '--entitlements', ent, dst_bin,
        ])
        run(['codesign', '--verify', '--strict', dst_bin])
        cdhash = codesign_cdhash(dst_bin)

        bin_bytes = dst_bin.read_bytes()
        for tok in (b'/local/haptics', b'/local/hwstatus', b'/input', b'/hwstatus', b'/reboot-fastboot',
                    b'/mem', b'proc_pid_rusage', b'kern.elden_input_cmd', b'kern.elden_fb_shot',
                    b'AVSystemController', b'currentRouteHasVolumeControl'):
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
        '--digest-algorithm', 'sha256', '--timestamp=none',
        '--identifier', 'com.apple.BlueTool',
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

    # 3. Update merged xpc/launchd.plist: remove com.apple.prngseedd.plist, restore
    #    com.apple.filesystems.fskitd.plist (now that com.apple.filesystems.lifs is prelinked in v31!),
    #    and harden com.apple.BlueTool.plist.
    lp_path = DST_OUT / 'xpc/launchd.plist'
    lp = plistlib.loads(lp_path.read_bytes())
    prng_key = '/System/Library/LaunchDaemons/com.apple.prngseedd.plist'
    assert prng_key in lp['LaunchDaemons'], f'{prng_key} missing from LaunchDaemons'
    del lp['LaunchDaemons'][prng_key]
    fskit_key = '/System/Library/LaunchDaemons/com.apple.filesystems.fskitd.plist'
    if fskit_key not in lp['LaunchDaemons']:
        rc4_lp = plistlib.loads((APPSYNC / 'out-24b156-rc4/xpc/launchd.plist').read_bytes())
        assert fskit_key in rc4_lp['LaunchDaemons'], f'{fskit_key} missing from rc4 launchd.plist'
        lp['LaunchDaemons'][fskit_key] = rc4_lp['LaunchDaemons'][fskit_key]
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
    print('PASS: appsync/out-24b156-v31 built & signed:')
    print(f'  unixnu-appinstd CDHash={cdhash} ({len(bin_bytes)} B, v30 + GET /mem)')
    print(f'  elden-bluetool  CDHash={bt_cdhash} ({len(bt_bytes)} B, +console trace)')
    print(f'  launchd.plist   CDHash={sig_report["cdhash"]} (-prngseedd, BlueTool hardened)')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

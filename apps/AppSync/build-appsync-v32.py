#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build isolated appsync/out-24b156-v32 from out-24b156-v31:
  - Keeps ALL certified v31 components intact (strictly read-only against out-24b156-v31
    and build-appsync-v31.py!).
  - Adds authenticated LAN (and loopback) PM / S2Idle telemetry endpoints to unixnu-appinstd:
      * GET  /pm     -> reads root-only kern.elden_pm_diag (pmstats/aosd/cxsd/s2idle/usb/batt)
      * GET  /klog   -> reads root-only kern.elden_klog (tail up to 16 KiB of kernel console ring)
      * POST /pm     -> writes allowlisted PM command to root-only kern.elden_pm_cmd
"""
from __future__ import annotations

import os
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

PROJECT = Path(os.environ.get('ELDEN_PROJECT_ROOT', str(Path(__file__).resolve().parents[2])))
APPSYNC = PROJECT / 'artifacts/24b156/appsync'
SRC_OUT = APPSYNC / 'out-24b156-v31'
DST_OUT = APPSYNC / 'out-24b156-v32'
RC4_PATCH = PROJECT / 'artifacts/24b156/elden-boot-app-v2/patches/0001-appinstd-haptics-and-hwstatus.patch'


def sha256(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def run(cmd, capture=False, **kw):
    return subprocess.run([str(x) for x in cmd], check=True, capture_output=capture, text=capture, **kw)


def load_enhancer(script: Path, attr: str):
    spec = importlib.util.spec_from_file_location(script.stem.replace('-', '_'), script)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return getattr(mod, attr)


def apply_v32_pm_enhancements(src: str) -> str:
    old_ctx = 'typedef struct {\n    int fd;\n    bool isLoopback;\n} ClientCtx;'
    pm_helpers = '''static void handlePmDiag(int fd) {
    char buf[2048] = {0};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("kern.elden_pm_diag", buf, &sz, NULL, 0) != 0) {
        int en = errno;
        sendJson(fd, en == ENOENT ? 501 : 500, en == ENOENT ? "Not Implemented" : "Internal Server Error",
                 @{@"ok": @NO, @"error": @"pm_diag_failed", @"errno": @(en), @"detail": @(strerror(en))});
        return;
    }
    if (sz >= sizeof(buf)) sz = sizeof(buf) - 1;
    buf[sz] = '\\0';
    size_t outLen = strlen(buf);
    sendResponse(fd, 200, "OK", "text/plain; charset=utf-8", buf, outLen);
}

static void handleKlog(int fd, NSString *query) {
    NSString *bytesS = queryParam(query, @"bytes");
    size_t want = bytesS.length ? (size_t)MAX(256, MIN(16384, bytesS.intValue)) : 16384u;
    char *buf = (char *)malloc(want);
    if (!buf) {
        sendJson(fd, 500, "Internal Server Error", @{@"ok": @NO, @"error": @"nomem"});
        return;
    }
    size_t sz = want;
    if (sysctlbyname("kern.elden_klog", buf, &sz, NULL, 0) != 0) {
        int en = errno;
        free(buf);
        sendJson(fd, en == ENOENT ? 501 : 500, en == ENOENT ? "Not Implemented" : "Internal Server Error",
                 @{@"ok": @NO, @"error": @"klog_failed", @"errno": @(en), @"detail": @(strerror(en))});
        return;
    }
    if (sz > want) sz = want;
    sendResponse(fd, 200, "OK", "text/plain; charset=utf-8", buf, sz);
    free(buf);
}

static void handlePmCmd(int fd,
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
            sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"invalid_pm_body_length"});
            return;
        }
        if (contentLen > 0) {
            NSData *body = readBody(fd, bodyPre, bodyPreLen, contentLen);
            if (!body) {
                sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"incomplete_pm_body"});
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
    if (!cmdStr.length) cmdStr = queryParam(query, @"cmd");
    if (!cmdStr.length) {
        sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"missing_pm_cmd"});
        return;
    }
    const char *utf8 = cmdStr.UTF8String;
    size_t len = utf8 ? strlen(utf8) : 0;
    if (len == 0 || len >= 95) {
        sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"invalid_pm_cmd_len"});
        return;
    }
    if (sysctlbyname("kern.elden_pm_cmd", NULL, NULL, (void *)utf8, len) != 0) {
        int en = errno;
        int code = (en == ENOENT) ? 501 : (en == EBUSY) ? 409 : (en == EINVAL) ? 400 : 500;
        const char *rsn = (code == 501) ? "Not Implemented" : (code == 409) ? "Conflict" : (code == 400) ? "Bad Request" : "Internal Server Error";
        sendJson(fd, code, rsn, @{@"ok": @NO, @"error": @"pm_cmd_failed", @"errno": @(en), @"detail": @(strerror(en)), @"cmd": cmdStr});
        return;
    }
    sendJson(fd, 200, "OK", @{@"ok": @YES, @"cmd": cmdStr});
}

''' + old_ctx
    assert src.count(old_ctx) == 1, 'ClientCtx anchor not found'
    src = src.replace(old_ctx, pm_helpers, 1)

    old_cb_route = '''        if ([method isEqualToString:@"GET"] && ([path isEqualToString:@"/cbstatus"] || [path isEqualToString:@"/local/cbstatus"])) {
            sendJson(fd, 200, "OK", buildCbStatus());
            free(hdrBuf);
            close(fd);
            return NULL;
        }'''
    new_cb_route = old_cb_route + '''
        if ([method isEqualToString:@"GET"] && ([path isEqualToString:@"/pm"] || [path isEqualToString:@"/local/pm"])) {
            handlePmDiag(fd);
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([method isEqualToString:@"GET"] && ([path isEqualToString:@"/klog"] || [path isEqualToString:@"/local/klog"])) {
            handleKlog(fd, query);
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([method isEqualToString:@"POST"] && ([path isEqualToString:@"/pm"] || [path isEqualToString:@"/local/pm"])) {
            handlePmCmd(fd, bodyPre, bodyPreLen, headers, query);
            free(hdrBuf);
            close(fd);
            return NULL;
        }'''
    assert src.count(old_cb_route) == 1, '/cbstatus route anchor not found'
    src = src.replace(old_cb_route, new_cb_route, 1)
    return src


def codesign_cdhash(path: Path) -> str:
    det = run(['codesign', '-d', '--verbose=4', path], capture=True).stderr
    assert re.search(r'^Page size=4096$', det, re.M), det
    return re.search(r'^CDHash=([a-f0-9]{40})$', det, re.M)[1]


def main() -> int:
    orig_src_sha = sha256(APPSYNC / 'unixnu-appinstd.m')
    apply_v30 = load_enhancer(APPSYNC / 'build-appsync-v30.py', 'apply_v30_appinstd_enhancements')
    apply_v31 = load_enhancer(APPSYNC / 'build-appsync-v31.py', 'apply_v31_mem_enhancements')

    if DST_OUT.exists():
        shutil.rmtree(DST_OUT)
    shutil.copytree(SRC_OUT, DST_OUT)

    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], capture=True).stdout.strip()
    meta_path = DST_OUT / 'appsync-overlay.json'
    meta = json.loads(meta_path.read_text())

    with tempfile.TemporaryDirectory(prefix='elden-appinstd-v32-') as tmp_str:
        tmp = Path(tmp_str)
        src_copy = tmp / 'unixnu-appinstd.m'
        shutil.copy2(APPSYNC / 'unixnu-appinstd.m', src_copy)
        run(['patch', '-p1', '--fuzz=0', '-i', str(RC4_PATCH)], cwd=tmp)
        text = apply_v30(src_copy.read_text())
        text = apply_v31(text)
        text = apply_v32_pm_enhancements(text)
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
        for tok in (b'/pm', b'/klog', b'kern.elden_pm_diag', b'kern.elden_klog', b'kern.elden_pm_cmd',
                    b'/mem', b'/cbstatus', b'/input', b'/hwstatus', b'/reboot-fastboot'):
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

    meta_path.write_text(json.dumps(meta, indent=2) + '\n')
    assert sha256(APPSYNC / 'unixnu-appinstd.m') == orig_src_sha
    print('PASS: appsync/out-24b156-v32 built & signed:')
    print(f'  unixnu-appinstd CDHash={cdhash} ({len(bin_bytes)} B, v31 + /pm + /klog)')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

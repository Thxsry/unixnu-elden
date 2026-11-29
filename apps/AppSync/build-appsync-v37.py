#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build isolated appsync/out-24b156-v37 (Round 37 Authenticated /fairplay & Camera P3 Diagnostics):
  - Strictly READ-ONLY against out-24b156-v34/, out-24b156-v35/, out-24b156-v35b/, out-24b156-v36/,
    and UniXNU-upstream/*.
  - Inherits ALL Round 35b stock cleanups & Round 36 Camera P3 hardening verbatim:
      * UniXNUAppSync.dylib WITHOUT EldenDisplayCompat.m (optional --no-backboardd-inject)
      * Stock com.apple.prngseedd.plist & com.apple.filesystems.fskitd.plist preserved untouched
      * ONLY 1 stock launchd modification (com.apple.BlueTool -> /usr/libexec/elden-bluetool)
      * ONLY 3 added daemons (org.unixnu.appinstd, org.unixnu.wifi.supplicant, com.apple.cmio.eldencamassistant)
      * Hardened unixnu-appinstd bearer token auth (no /token leak, token=REDACTED on persistent boots)
      * Unmodified, clean R36 /usr/libexec/EldenCamAssistant (verified stock-faithful against 24B156 DSC).
  - Round 37 additions in /usr/libexec/unixnu-appinstd:
      * Authenticated GET /fairplay (and loopback-authenticated GET /local/fairplay) behind the same
        constant-time bearer token gate as all sensitive endpoints (401 without token, 405 on non-GET):
          - Reads sysctlbyname("kern.unixnu_fairplay_diag", ...) and returns raw string + parsed fields
            (including unsupported_hist parsed into { "0x...": count } map)
          - Reads sysctlbyname("kern.hv_vmm_present", ...)
          - Enumerates live processes via sysctl({CTL_KERN, KERN_PROC, KERN_PROC_ALL}) + KERN_PROCARGS2
            basename resolution for fairplayd.A2, fairplayd, adid, akd, fairplaydeviceidentityd
            (returning PID, PPID, UID, p_stat, p_comm, and resolved basename).
      * Clean Camera P3 session hygiene in handleCamAvCapture:
          - Sets session.usesApplicationAudioSession = NO & automaticallyConfiguresApplicationAudioSession = NO
          - Surfaces NSUnderlyingErrorKey code/domain in runtimeError diagnostics (root cause of -11819 on
            bare LaunchDaemon org.unixnu.appinstd verified in 24B156 CMCapture as clientType=7 nonstandard
            daemon whitelist -> Backgrounded -> -16403; foreground UIKit .app bundles use clientType=1).
"""
from __future__ import annotations

import argparse
import os
import hashlib
import importlib.util
import json
import plistlib
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

PROJECT = Path(os.environ.get('ELDEN_PROJECT_ROOT', str(Path(__file__).resolve().parents[2])))
UPSTREAM_APPSYNC = PROJECT / 'UniXNU-upstream/scripts/appsync'
APPSYNC = PROJECT / 'artifacts/24b156/appsync'
CAM_P3 = PROJECT / 'artifacts/24b156/camera-p3'
SRC_OUT = APPSYNC / 'out-24b156-v34'
DEFAULT_DST_OUT = APPSYNC / 'out-24b156-v37'
DEFAULT_STOCK_LAUNCHD = Path(os.environ.get('ELDEN_OS_ROOT', '/tmp/elden-24b156-os')) / 'System/Library/xpc/launchd.plist'
STOCK_LAUNCHD_SHA256 = 'f6c0980a7a10fdb284244fe79dd5e22cf608ce262aebed3f0075baf5bc3fae57'
RC4_PATCH = PROJECT / 'artifacts/24b156/elden-boot-app-v2/patches/0001-appinstd-haptics-and-hwstatus.patch'
MACHO_MAGICS = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf')
PROTECTED_DIRS = (
    APPSYNC / 'out-24b156-v34',
    APPSYNC / 'out-24b156-v35',
    APPSYNC / 'out-24b156-v35b',
    APPSYNC / 'out-24b156-v36',
)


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


def codesign_details(path: Path, detached: Path | None = None, verify: bool = True) -> dict:
    vcmd = ['codesign', '--verify', '--strict']
    dcmd = ['codesign', '-d', '--verbose=4']
    if detached is not None:
        vcmd += ['--detached', str(detached)]
        dcmd += ['--detached', str(detached)]
    vcmd.append(str(path))
    dcmd.append(str(path))
    if verify:
        run(vcmd)
    det = run(dcmd, capture=True).stderr
    assert re.search(r'^Page size=4096$', det, re.M), det
    assert re.search(r'^Hash type=sha256', det, re.M), det
    return {
        'cdhash': re.search(r'^CDHash=([a-f0-9]{40})$', det, re.M)[1],
        'identifier': re.search(r'^Identifier=(.+)$', det, re.M)[1],
    }


def apply_v37_fairplay_and_cam_enhancements(src: str) -> str:
    # 1. Inject authenticated GET /fairplay handler (reads kern.unixnu_fairplay_diag, kern.hv_vmm_present,
    #    and enumerates FairPlay / identity daemons via KERN_PROC_ALL + KERN_PROCARGS2 basename lookup).
    fn_anchor = 'static void handlePmDiag(int fd) {'
    assert src.count(fn_anchor) == 1, 'handlePmDiag anchor not found'

    fairplay_code = r'''// --- Round 37 Authenticated FairPlay & SoftwareAES Telemetry Endpoint (GET /fairplay) ---
static NSString *fpProcStateName(int st) {
    switch (st) {
        case SIDL:   return @"idle";
        case SRUN:   return @"running";
        case SSLEEP: return @"sleeping";
        case SSTOP:  return @"stopped";
        case SZOMB:  return @"zombie";
        default:     return [NSString stringWithFormat:@"state_%d", st];
    }
}

static NSString *fpExecBasenameForPid(pid_t pid) {
    int mib[3] = { CTL_KERN, KERN_PROCARGS2, pid };
    size_t sz = 0;
    if (sysctl(mib, 3, NULL, &sz, NULL, 0) != 0 || sz <= sizeof(int) || sz > 65536u) {
        return nil;
    }
    char *buf = (char *)malloc(sz + 1u);
    if (!buf) return nil;
    NSString *result = nil;
    if (sysctl(mib, 3, buf, &sz, NULL, 0) == 0 && sz > sizeof(int)) {
        buf[sz] = '\0';
        const char *execPath = buf + sizeof(int);
        size_t maxLen = sz - sizeof(int);
        size_t len = strnlen(execPath, maxLen);
        if (len > 0) {
            const char *slash = strrchr(execPath, '/');
            const char *base = (slash && slash[1]) ? (slash + 1) : execPath;
            result = [NSString stringWithUTF8String:base];
        }
    }
    free(buf);
    return result;
}

static NSDictionary *fpEnumerateDaemons(void) {
    NSArray<NSString *> *targets = @[
        @"fairplayd.A2",
        @"fairplayd",
        @"adid",
        @"akd",
        @"fairplaydeviceidentityd",
    ];
    NSMutableDictionary<NSString *, NSMutableArray *> *byName = [NSMutableDictionary dictionaryWithCapacity:targets.count];
    for (NSString *t in targets) {
        byName[t] = [NSMutableArray array];
    }

    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t sz = 0;
    if (sysctl(mib, 3, NULL, &sz, NULL, 0) != 0 || sz < sizeof(struct kinfo_proc)) {
        return byName;
    }
    sz += sz / 4u + 8u * sizeof(struct kinfo_proc);
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(sz);
    if (!procs) return byName;

    if (sysctl(mib, 3, procs, &sz, NULL, 0) == 0) {
        size_t count = sz / sizeof(struct kinfo_proc);
        for (size_t i = 0; i < count; ++i) {
            const struct kinfo_proc *kp = &procs[i];
            pid_t pid = kp->kp_proc.p_pid;
            if (pid <= 0) continue;
            char commBuf[MAXCOMLEN + 1];
            memcpy(commBuf, kp->kp_proc.p_comm, MAXCOMLEN);
            commBuf[MAXCOMLEN] = '\0';
            NSString *comm = [NSString stringWithUTF8String:commBuf] ?: @"";

            NSString *matched = nil;
            NSString *execBase = nil;
            if (byName[comm] != nil) {
                matched = comm;
            } else if ([comm hasPrefix:@"fairplay"] || [comm isEqualToString:@"fairplaydeviceid"]) {
                // MAXCOMLEN == 16 truncates "fairplaydeviceidentityd" to "fairplaydeviceid" in p_comm;
                // resolve exact executable basename via KERN_PROCARGS2 to avoid false positives.
                execBase = fpExecBasenameForPid(pid);
                if (execBase.length && byName[execBase] != nil) {
                    matched = execBase;
                } else if ([comm isEqualToString:@"fairplaydeviceid"]) {
                    matched = @"fairplaydeviceidentityd";
                }
            }
            if (!matched) continue;
            if (!execBase) execBase = fpExecBasenameForPid(pid);
            int pstat = (int)(unsigned char)kp->kp_proc.p_stat;
            [byName[matched] addObject:@{
                @"pid": @(pid),
                @"ppid": @(kp->kp_eproc.e_ppid),
                @"uid": @(kp->kp_eproc.e_ucred.cr_uid),
                @"stat": @(pstat),
                @"state": fpProcStateName(pstat),
                @"comm": comm,
                @"exec": execBase ?: comm,
            }];
        }
    }
    free(procs);
    return byName;
}

static void fpParseDiagString(NSString *raw,
                              NSMutableDictionary *parsedOut,
                              NSMutableDictionary *histOut) {
    NSString *trimmed = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (!trimmed.length) return;
    NSArray<NSString *> *tokens = [trimmed componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
    for (NSString *tok in tokens) {
        if (!tok.length) continue;
        NSRange eq = [tok rangeOfString:@"="];
        if (eq.location == NSNotFound || eq.location == 0) continue;
        NSString *k = [tok substringToIndex:eq.location];
        NSString *v = [tok substringFromIndex:eq.location + 1];
        if ([k isEqualToString:@"unsupported_hist"]) {
            parsedOut[k] = v;
            if (v.length && ![v isEqualToString:@"none"]) {
                for (NSString *entry in [v componentsSeparatedByString:@","]) {
                    NSRange col = [entry rangeOfString:@":"];
                    if (col.location == NSNotFound || col.location == 0) continue;
                    NSString *sel = [entry substringToIndex:col.location];
                    NSString *cntStr = [entry substringFromIndex:col.location + 1];
                    unsigned long long cnt = strtoull(cntStr.UTF8String, NULL, 10);
                    histOut[sel] = @(cnt);
                }
            }
        } else if ([k isEqualToString:@"vmm_hide"] || [v hasPrefix:@"0x"] || [v hasPrefix:@"0X"]) {
            parsedOut[k] = v;
        } else {
            char *endp = NULL;
            unsigned long long num = strtoull(v.UTF8String, &endp, 10);
            if (endp && *endp == '\0') {
                parsedOut[k] = @(num);
            } else {
                parsedOut[k] = v;
            }
        }
    }
}

static void handleFairPlay(int fd) {
    char diagBuf[1024];
    memset(diagBuf, 0, sizeof(diagBuf));
    size_t diagSz = sizeof(diagBuf) - 1u;
    BOOL diagPresent = NO;
    int diagErrno = 0;
    if (sysctlbyname("kern.unixnu_fairplay_diag", diagBuf, &diagSz, NULL, 0) == 0) {
        if (diagSz >= sizeof(diagBuf)) diagSz = sizeof(diagBuf) - 1u;
        diagBuf[diagSz] = '\0';
        diagPresent = YES;
    } else {
        diagErrno = errno;
    }

    int vmmPresent = -1;
    size_t vmmSz = sizeof(vmmPresent);
    BOOL vmmPresentOk = (sysctlbyname("kern.hv_vmm_present", &vmmPresent, &vmmSz, NULL, 0) == 0);

    NSString *diagRaw = diagPresent
        ? ([[NSString stringWithUTF8String:diagBuf] stringByTrimmingCharactersInSet:[NSCharacterSet newlineCharacterSet]] ?: @"")
        : @"";
    NSMutableDictionary *parsed = [NSMutableDictionary dictionary];
    NSMutableDictionary *hist = [NSMutableDictionary dictionary];
    if (diagPresent) {
        fpParseDiagString(diagRaw, parsed, hist);
    }

    NSDictionary *daemons = fpEnumerateDaemons();
    sendJson(fd, 200, "OK", @{
        @"ok": @YES,
        @"hv_vmm_present": vmmPresentOk ? @(vmmPresent) : [NSNull null],
        @"diag_present": @(diagPresent),
        @"diag_errno": @(diagErrno),
        @"diag_raw": diagRaw,
        @"diag": parsed,
        @"unsupported_hist": hist,
        @"daemons": daemons,
    });
}

'''
    src = src.replace(fn_anchor, fairplay_code + fn_anchor, 1)

    # 2. Wire GET /fairplay (and loopback /local/fairplay) STRICTLY AFTER the constant-time bearer auth gate!
    route_anchor = '        if ([path isEqualToString:@"/cam/status"] || [path isEqualToString:@"/local/cam/status"]) {'
    assert src.count(route_anchor) == 1, 'cam/status route anchor not found'
    fairplay_route = '''        if ([path isEqualToString:@"/fairplay"] || [path isEqualToString:@"/local/fairplay"]) {
            if ([method isEqualToString:@"GET"]) {
                handleFairPlay(fd);
            } else {
                sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
            }
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        '''
    src = src.replace(route_anchor, fairplay_route + route_anchor, 1)

    # 3. Clean Camera P3 session hygiene in handleCamAvCapture:
    #    - Disable application audio session configuration (non-UI daemon has no AVAudioSession)
    #    - Surface NSUnderlyingErrorKey in runtimeError diagnostics for clearer triage.
    old_preset = '        session.sessionPreset = AVCaptureSessionPresetInputPriority;'
    new_preset = (
        '        session.usesApplicationAudioSession = NO;\n'
        '        session.automaticallyConfiguresApplicationAudioSession = NO;\n'
        '        session.sessionPreset = AVCaptureSessionPresetInputPriority;'
    )
    assert src.count(old_preset) == 1, 'sessionPreset anchor not found'
    src = src.replace(old_preset, new_preset, 1)

    old_err_obs = '''            NSError *re = note.userInfo[AVCaptureSessionErrorKey];
            runtimeErrorStr = re.localizedDescription ?: @"runtime_error";
            runtimeErrorCode = re.code;
            consoleLog("APPINSTD-CAM: session runtime error code=%ld: %s",
                       (long)re.code, runtimeErrorStr.UTF8String);'''
    new_err_obs = '''            NSError *re = note.userInfo[AVCaptureSessionErrorKey];
            NSError *ue = re.userInfo[NSUnderlyingErrorKey];
            runtimeErrorStr = ue
                ? [NSString stringWithFormat:@"%@ (underlying %@:%ld)",
                   re.localizedDescription ?: @"runtime_error", ue.domain ?: @"?", (long)ue.code]
                : (re.localizedDescription ?: @"runtime_error");
            runtimeErrorCode = re.code;
            consoleLog("APPINSTD-CAM: session runtime error code=%ld: %s",
                       (long)re.code, runtimeErrorStr.UTF8String);'''
    assert src.count(old_err_obs) == 1, 'runtimeError observer anchor not found'
    src = src.replace(old_err_obs, new_err_obs, 1)

    # 4. Security invariant checks on merged source:
    #    Ensure /fairplay route appears strictly AFTER the bearer token gate (!hasValidToken).
    auth_pos = src.find('if (!hasValidToken && !allowLoopbackRelayWrite)')
    fp_pos = src.find('[path isEqualToString:@"/fairplay"]')
    assert auth_pos != -1 and fp_pos > auth_pos, '/fairplay route MUST be after bearer token auth gate!'
    assert '"/token"' not in src and "'/token'" not in src, '/token leak detected!'
    return src


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', type=Path, default=DEFAULT_DST_OUT,
                    help='Output directory (default: out-24b156-v37)')
    ap.add_argument('--stock-launchd-plist', type=Path, default=DEFAULT_STOCK_LAUNCHD,
                    help='Stock 24B156 System/Library/xpc/launchd.plist path')
    ap.add_argument('--no-backboardd-inject', action='store_true',
                    help='Build UniXNUAppSync.dylib without BacklightMode.m and omit patched libexec/backboardd')
    args = ap.parse_args()

    dst_out = args.output.resolve()
    stock_launchd = args.stock_launchd_plist.resolve()
    for prot in PROTECTED_DIRS:
        assert dst_out != prot.resolve(), f'Refusing to overwrite protected directory {prot}!'
    assert stock_launchd.is_file(), f'Stock launchd.plist not found at {stock_launchd}'

    apply_v30 = load_enhancer(APPSYNC / 'build-appsync-v30.py', 'apply_v30_appinstd_enhancements')
    apply_v31 = load_enhancer(APPSYNC / 'build-appsync-v31.py', 'apply_v31_mem_enhancements')
    apply_v32 = load_enhancer(APPSYNC / 'build-appsync-v32.py', 'apply_v32_pm_enhancements')
    apply_v34 = load_enhancer(APPSYNC / 'build-appsync-v34.py', 'apply_v34_haptics_enhancements')
    apply_v35 = load_enhancer(APPSYNC / 'build-appsync-v35.py', 'apply_v35_camera_enhancements')
    apply_v35b = load_enhancer(APPSYNC / 'build-appsync-v35b.py', 'apply_v35b_security_hardening')
    apply_v36 = load_enhancer(APPSYNC / 'build-appsync-v36.py', 'apply_v36_avcapture_hardening')
    build_clean_launchd_plist = load_enhancer(APPSYNC / 'build-appsync-v36.py', 'build_clean_launchd_plist')
    verify_all_outputs = load_enhancer(APPSYNC / 'build-appsync-v36.py', 'verify_all_outputs')

    if dst_out.exists():
        shutil.rmtree(dst_out)
    shutil.copytree(SRC_OUT, dst_out)

    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], capture=True).stdout.strip()
    base_flags = [
        '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-fobjc-arc', '-O2',
        '-Wall', '-Wextra', '-Werror', '-framework', 'Foundation',
    ]
    meta_path = dst_out / 'appsync-overlay.json'
    meta = json.loads(meta_path.read_text())

    if 'libexec/backboardd' in meta['files']:
        meta['files']['libexec/backboardd'].setdefault('constraint_category', 5)

    with tempfile.TemporaryDirectory(prefix='elden-v37-') as tmp_str:
        tmp = Path(tmp_str)

        # 1. Rebuild UniXNUAppSync.dylib WITHOUT EldenDisplayCompat.m (and conditionally without BacklightMode.m)
        dylib_dst = dst_out / 'lib/UniXNUAppSync.dylib'
        dylib_sources = [
            UPSTREAM_APPSYNC / 'AppSync.m',
            UPSTREAM_APPSYNC / 'Signing.m',
        ]
        if not args.no_backboardd_inject:
            dylib_sources.append(UPSTREAM_APPSYNC / 'BacklightMode.m')
        dylib_sources.append(APPSYNC / 'EldenHapticsSpringBoard.m')

        run([
            'xcrun', 'clang', *base_flags, '-dynamiclib',
            *dylib_sources,
            '-install_name', '/usr/lib/UniXNUAppSync.dylib',
            '-Wl,-reexport_framework,Foundation',
            '-Wl,-compatibility_version,300',
            '-Wl,-current_version,5027.1.8',
            '-o', dylib_dst,
        ])
        run([
            'codesign', '--force', '--sign', '-', '--pagesize', '4096',
            '--digest-algorithm', 'sha256', '--timestamp=none',
            '--identifier', 'org.unixnu.appsync', dylib_dst,
        ])
        dd = codesign_details(dylib_dst)
        dylib_raw = dylib_dst.read_bytes()
        assert b'_bypassesClassicMode' not in dylib_raw, 'EldenDisplayCompat.m must NOT be in UniXNUAppSync.dylib!'
        assert b'play:selection' in dylib_raw, 'EldenHapticsSpringBoard.m missing from UniXNUAppSync.dylib!'
        if args.no_backboardd_inject:
            assert b'initBLControl:' not in dylib_raw, 'BacklightMode.m must be omitted with --no-backboardd-inject!'
            (dst_out / 'libexec/backboardd').unlink(missing_ok=True)
            meta['files'].pop('libexec/backboardd', None)
            meta['signatures'].pop('backboardd', None)
            meta['trust_categories'].pop('backboardd', None)
            meta['appsync_entries'] = [e for e in meta['appsync_entries'] if e['rel'] != 'libexec/backboardd']
        else:
            assert b'initBLControl:' in dylib_raw and b'physical brightness control selected' in dylib_raw, (
                'BacklightMode.m missing from UniXNUAppSync.dylib!'
            )
        dylib_otool = run(['otool', '-L', dylib_dst], capture=True).stdout
        assert 'UIKit.framework' not in dylib_otool, f'UniXNUAppSync.dylib must not link UIKit:\n{dylib_otool}'
        meta['files']['lib/UniXNUAppSync.dylib'].update({
            **dd, 'sha256': sha256(dylib_dst), 'bytes': len(dylib_raw), 'constraint_category': 0,
        })
        meta['signatures']['UniXNUAppSync.dylib'] = dd['cdhash']
        for e in meta['appsync_entries']:
            if e['rel'] == 'lib/UniXNUAppSync.dylib':
                e['sha256'] = sha256(dylib_dst)
                e['bytes'] = len(dylib_raw)

        # 2. Compile & 4K-sign /usr/libexec/EldenCamAssistant (stock-faithful CMIOExtension LaunchDaemon)
        cam_info = CAM_P3 / 'assistant/plists/EldenCamAssistant-Info.plist'
        cam_bin = dst_out / 'libexec/EldenCamAssistant'
        run([
            'xcrun', 'clang', *base_flags,
            '-I', CAM_P3,
            '-framework', 'CoreMediaIO', '-framework', 'CoreMedia',
            '-framework', 'CoreVideo', '-framework', 'IOSurface',
            '-Wl,-sectcreate,__TEXT,__info_plist,' + str(cam_info),
            CAM_P3 / 'EldenCamAssistant.m', '-o', cam_bin,
        ])
        cam_ent = tmp / 'cam-assistant-entitlements.plist'
        cam_ent.write_bytes(plistlib.dumps({
            'application-identifier': 'com.apple.cmio.eldencamassistant',
            'platform-application': True,
            'com.apple.private.cmio.extension.configuration': True,
            'com.apple.private.tcc.manager.check-by-audit-token': ['kTCCServiceCamera'],
            'com.apple.security.exception.iokit-user-client-class': [
                'IOSurfaceRootUserClient', 'RootDomainUserClient',
            ],
        }))
        run([
            'codesign', '--force', '--sign', '-', '--pagesize', '4096',
            '--digest-algorithm', 'sha256', '--timestamp=none',
            '--identifier', 'com.apple.cmio.eldencamassistant',
            '--entitlements', cam_ent, cam_bin,
        ])
        cd = codesign_details(cam_bin)
        cam_raw = cam_bin.read_bytes()
        for tok in (
            b'com.apple.cmio.eldencamassistant',
            b'TB322FC Rear Camera (S5KJNS)',
            b'TB322FC Front Camera (GC08A8)',
            b'kern.elden_cam_ctl',
            b'kern.elden_cam_frame',
            b'switching active sensor',
            b'iosurf=%d',
        ):
            assert tok in cam_raw, f'missing {tok!r} in EldenCamAssistant'
        cam_nm = run(['nm', '-u', cam_bin], capture=True).stdout
        for sym in (
            '_CMIOExtensionPropertyStreamPosition',
            '_CMIOExtensionPropertyStreamDeviceHasWideCamera',
            '_CMIOExtensionPropertyDeviceCanBeDefaultInputDevice',
            '_CMIOExtensionPropertyDeviceManufacturer',
            '_CMIOExtensionPropertyDeviceNameNonLocalized',
            '_CVBufferSetAttachments',
            '_CVPixelBufferGetIOSurface',
        ):
            assert sym in cam_nm, f'missing symbol {sym} in EldenCamAssistant'
        meta['files']['libexec/EldenCamAssistant'] = {
            **cd, 'sha256': sha256(cam_bin), 'bytes': len(cam_raw), 'constraint_category': 5,
        }
        meta['signatures']['EldenCamAssistant'] = cd['cdhash']
        meta['trust_categories']['EldenCamAssistant'] = 5
        meta['appsync_entries'] = [e for e in meta['appsync_entries'] if e['rel'] != 'libexec/EldenCamAssistant']
        meta['appsync_entries'].append({
            'name': 'appsync/libexec/EldenCamAssistant',
            'rel': 'libexec/EldenCamAssistant',
            'mode': '0o755',
            'bytes': len(cam_raw),
            'sha256': sha256(cam_bin),
        })

        # 3. Build clean minimal xpc/launchd.plist from stock 24B156 (preserves com.apple.prngseedd.plist)
        cam_daemon_src = CAM_P3 / 'assistant/plists/com.apple.cmio.eldencamassistant.plist'
        cam_daemon_dst = dst_out / 'daemons/com.apple.cmio.eldencamassistant.plist'
        shutil.copy2(cam_daemon_src, cam_daemon_dst)

        launchd_plist = dst_out / 'xpc/launchd.plist'
        launchd_sig = dst_out / 'xpc/launchd.plist.sig'
        ld, merge_report = build_clean_launchd_plist(
            stock_launchd, dst_out / 'daemons', launchd_plist, launchd_sig,
        )
        meta['wifi_xpc_override']['launchd_cache_cdhash'] = ld['cdhash']
        meta['wifi_xpc_override']['merge_report'] = merge_report
        for e in meta['wifi_xpc_override']['entries']:
            fp = dst_out / e['rel']
            e['sha256'] = sha256(fp)
            e['bytes'] = fp.stat().st_size

        # 4. Rebuild hardened unixnu-appinstd (RC4 + v30..v36 + R37 authenticated GET /fairplay)
        src_copy = tmp / 'unixnu-appinstd.m'
        shutil.copy2(APPSYNC / 'unixnu-appinstd.m', src_copy)
        run(['patch', '-p1', '--fuzz=0', '-i', str(RC4_PATCH)], cwd=tmp)
        text = apply_v30(src_copy.read_text())
        text = apply_v31(text)
        text = apply_v32(text)
        text = apply_v34(text)
        text = apply_v35(text)
        text = apply_v35b(text)
        text = apply_v36(text)
        text = apply_v37_fairplay_and_cam_enhancements(text)
        src_copy.write_text(text)

        appinstd_info = tmp / 'appinstd-Info.plist'
        appinstd_info.write_bytes(plistlib.dumps({
            'CFBundleIdentifier': 'org.unixnu.appinstd',
            'CFBundleName': 'unixnu-appinstd',
            'CFBundleExecutable': 'unixnu-appinstd',
            'CFBundleVersion': '1',
            'CFBundleShortVersionString': '1.0',
            'NSCameraUsageDescription': 'TB322FC Dual Camera verification service',
        }))
        appinstd_dst = dst_out / 'libexec/unixnu-appinstd'
        run([
            'xcrun', 'clang', *base_flags,
            '-I', CAM_P3,
            '-framework', 'IOSurface', '-framework', 'ImageIO',
            '-framework', 'CoreGraphics', '-framework', 'QuartzCore',
            '-framework', 'AVFoundation', '-framework', 'CoreMedia', '-framework', 'CoreVideo',
            '-Wl,-sectcreate,__TEXT,__info_plist,' + str(appinstd_info),
            src_copy, '-o', appinstd_dst,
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
            'com.apple.private.tcc.allow': ['kTCCServiceCamera'],
            'com.apple.security.device.camera': True,
            'com.apple.private.avfoundation.capture.allow': True,
            'com.apple.private.avfoundation.background-camera-access': True,
            'com.apple.private.avfoundation.capture.nonstandard-client.allow': True,
            'com.apple.private.avfoundation.capture.nonstandard-client.allowed-media-types': ['vide'],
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
                'com.apple.tccd',
                'com.apple.tccd.system',
                'com.apple.coremedia.capturesource',
                'com.apple.coremedia.capturesession',
                'com.apple.coremedia.cameraviewfinder',
                'com.apple.cmio.eldencamassistant',
            ],
        }))
        run([
            'codesign', '--force', '--sign', '-', '--pagesize', '4096',
            '--digest-algorithm', 'sha256', '--timestamp=none',
            '--identifier', 'org.unixnu.appinstd',
            '--entitlements', ent, appinstd_dst,
        ])
        ad = codesign_details(appinstd_dst)
        app_raw = appinstd_dst.read_bytes()
        for tok in (
            b'/health', b'/pm', b'/klog', b'/hwstatus', b'/haptics',
            b'/fairplay', b'/local/fairplay',
            b'kern.unixnu_fairplay_diag', b'kern.hv_vmm_present',
            b'fairplayd.A2', b'fairplaydeviceidentityd', b'unsupported_hist',
            b'/cam/status', b'/cam/ctl', b'/cam/snap', b'/cam/devices', b'/cam/avcapture',
            b'APPINSTD-HAPTICS:', b'token=REDACTED', b'NSCameraUsageDescription',
            b'tcc_not_authorized', b'avcapture_interrupted', b'APPINSTD-CAM:',
        ):
            assert tok in app_raw, f'missing {tok!r} in unixnu-appinstd'
        assert b"fetch('/token')" not in app_raw, 'fetch(/token) leaked into unixnu-appinstd!'
        assert b'\x00/token\x00' not in app_raw, '/token route leaked into unixnu-appinstd!'
        info_sec = run(['otool', '-s', '__TEXT', '__info_plist', appinstd_dst], capture=True).stdout
        assert '__TEXT,__info_plist' in info_sec, 'missing __TEXT,__info_plist section!'

        meta['files']['libexec/unixnu-appinstd'].update({
            **ad, 'sha256': sha256(appinstd_dst), 'bytes': len(app_raw), 'constraint_category': 5,
        })
        meta['signatures']['unixnu-appinstd'] = ad['cdhash']
        for e in meta['appsync_entries']:
            if e['rel'] == 'libexec/unixnu-appinstd':
                e['sha256'] = sha256(appinstd_dst)
                e['bytes'] = len(app_raw)

    verify_all_outputs(dst_out, meta, args.no_backboardd_inject)
    meta_path.write_text(json.dumps(meta, indent=2) + '\n')

    mode_str = 'no-backboardd-inject' if args.no_backboardd_inject else 'with-backboardd-inject'
    print(f"PASS: built {dst_out.name} ({mode_str}, {len(meta['appsync_entries'])} entries, {len(meta['signatures'])} signatures):")
    print("  signatures:", sorted(meta['signatures'].keys()))
    print("  launchd_cache_cdhash:", meta['wifi_xpc_override']['launchd_cache_cdhash'])
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

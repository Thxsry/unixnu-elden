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
import hashlib
import importlib.util
import json
import os
import plistlib
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

PROJECT = Path(os.environ.get('ELDEN_PROJECT', str(Path(__file__).resolve().parents[2])))
UPSTREAM_APPSYNC = PROJECT / 'UniXNU-upstream/scripts/appsync'
APPSYNC = PROJECT / 'artifacts/24b156/appsync'
CAM_P3 = PROJECT / 'artifacts/24b156/camera-p3'
SAPD_DIR = PROJECT / 'artifacts/24b156/sapd'
SRC_OUT = APPSYNC / 'out-24b156-v34'
DEFAULT_DST_OUT = APPSYNC / 'out-24b156-r39'
DEFAULT_STOCK_LAUNCHD = Path('/tmp/elden-24b156-os/System/Library/xpc/launchd.plist')
STOCK_LAUNCHD_SHA256 = 'f6c0980a7a10fdb284244fe79dd5e22cf608ce262aebed3f0075baf5bc3fae57'
RC4_PATCH = PROJECT / 'artifacts/24b156/elden-boot-app-v2/patches/0001-appinstd-haptics-and-hwstatus.patch'
MACHO_MAGICS = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf')
PROTECTED_DIRS = (
    APPSYNC / 'out-24b156-v34',
    APPSYNC / 'out-24b156-v35',
    APPSYNC / 'out-24b156-v35b',
    APPSYNC / 'out-24b156-v36',
    APPSYNC / 'out-24b156-v37',
    APPSYNC / 'out-24b156-v38',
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


def apply_r39_cam_and_runloop_enhancements(src: str) -> str:
    # 1. Add CoreFoundation, dirent, poll, spawn, wait headers for main CFRunLoop,
    #    one-shot MobileGestalt migration, & elden-cam-avcap helper spawn.
    inc_anchor = '#import <unistd.h>'
    assert src.count(inc_anchor) == 1, 'unistd.h anchor not found'
    src = src.replace(
        inc_anchor,
        inc_anchor
        + '\n#import <CoreFoundation/CoreFoundation.h>'
        + '\n#import <dirent.h>'
        + '\n#import <poll.h>'
        + '\n#import <spawn.h>'
        + '\n#import <sys/wait.h>',
        1,
    )

    # 2. Default /cam/snap rotation to upright landscape: (hdr->rotation_deg + 270) % 360
    #    (Rear 90 -> 0 deg 2040x1536, Front 270 -> 180 deg 1632x1224), while still honoring explicit ?rot=.
    old_rot = '    uint32_t rotDeg = rotParam.length ? (uint32_t)rotParam.intValue : hdr->rotation_deg;'
    new_rot = '    uint32_t rotDeg = rotParam.length ? (uint32_t)rotParam.intValue : ((hdr->rotation_deg + 270u) % 360u);'
    assert src.count(old_rot) == 1, 'handleCamSnap rotation anchor not found'
    src = src.replace(old_rot, new_rot, 1)

    # 3. Remove camFourCCString (now unused in unixnu-appinstd once /cam/avcapture delegates to helper).
    fourcc_start = 'static NSString *camFourCCString(OSType fmt) {'
    fourcc_end = 'static int camReadHvVmmPresent(void) {'
    fi0 = src.find(fourcc_start)
    fi1 = src.find(fourcc_end)
    assert fi0 != -1 and fi1 != -1 and fi1 > fi0, 'camFourCCString block anchors not found'
    src = src[:fi0] + src[fi1:]

    # 4. Replace in-process EldenAvFrameGrabber + handleCamAvCapture with standalone helper spawner
    #    calling /usr/libexec/elden-cam-avcap (signed as com.apple.avcapture -> CMCapture clientType=6 Foreground).
    av_start = '@interface EldenAvFrameGrabber : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>'
    av_end = '''        if (session && session.isRunning) {
            @try { [session stopRunning]; } @catch (NSException *e) { (void)e; }
        }
    }
}'''
    ai0 = src.find(av_start)
    ai1 = src.find(av_end)
    assert ai0 != -1 and ai1 != -1 and ai1 > ai0, 'EldenAvFrameGrabber/handleCamAvCapture anchors not found'
    ai1 += len(av_end)

    helper_avcap_code = r'''extern char **environ;
static pthread_mutex_t gAvCapLock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t gAvCapSeq = 0;

static NSString *camSanitizeHeaderValue(NSString *raw, NSUInteger maxLen) {
    if (!raw.length) return @"";
    NSMutableString *clean = [NSMutableString stringWithCapacity:MIN(raw.length, maxLen)];
    NSUInteger n = MIN(raw.length, maxLen);
    for (NSUInteger i = 0; i < n; ++i) {
        unichar c = [raw characterAtIndex:i];
        if (c == '\r' || c == '\n' || c < 0x20 || c == 0x7f) {
            [clean appendString:@" "];
        } else {
            [clean appendFormat:@"%C", c];
        }
    }
    return clean;
}

static void handleCamAvCapture(int fd, NSString *query) {
    NSString *sensor = queryParam(query, @"sensor");
    if (![sensor isEqualToString:@"front"]) sensor = @"rear";
    NSString *fmtArg = queryParam(query, @"fmt");
    if (![fmtArg isEqualToString:@"bgra"]) fmtArg = @"420f";
    NSString *tParam = queryParam(query, @"timeout");
    double timeoutSec = tParam.length ? tParam.doubleValue : 10.0;
    if (timeoutSec < 2.0) timeoutSec = 2.0;
    if (timeoutSec > 25.0) timeoutSec = 25.0;
    NSString *framesParam = queryParam(query, @"frames");
    int framesReq = framesParam.length ? framesParam.intValue : 0;
    if (framesReq < 0) framesReq = 0;
    if (framesReq > 60) framesReq = 60;
    BOOL photoMode = [queryParam(query, @"photo") isEqualToString:@"1"];

    static const char *kHelperPath = "/usr/libexec/elden-cam-avcap";
    uint64_t seq = __atomic_add_fetch(&gAvCapSeq, 1ULL, __ATOMIC_RELAXED);
    char outPathBuf[128];
    snprintf(outPathBuf, sizeof(outPathBuf), "/private/var/tmp/avcap-%d-%llu.jpg",
             (int)getpid(), (unsigned long long)seq);
    NSString *outPath = [NSString stringWithUTF8String:outPathBuf];

    char timeoutBuf[32];
    snprintf(timeoutBuf, sizeof(timeoutBuf), "%.2f", timeoutSec);
    char framesBuf[16];
    snprintf(framesBuf, sizeof(framesBuf), "%d", framesReq);

    pthread_mutex_lock(&gAvCapLock);
    unlink(outPathBuf);

    int pipefd[2] = { -1, -1 };
    if (pipe(pipefd) != 0) {
        int en = errno;
        pthread_mutex_unlock(&gAvCapLock);
        sendJson(fd, 504, "Gateway Timeout", @{
            @"ok": @NO,
            @"error": @"helper_pipe_failed",
            @"errno": @(en),
            @"detail": @(strerror(en)),
            @"kernel": camReadKernelStatus(),
        });
        return;
    }
    (void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    posix_spawnattr_t sa;
    posix_spawnattr_init(&sa);
    posix_spawnattr_setflags(&sa, POSIX_SPAWN_CLOEXEC_DEFAULT);

    char *argv[14];
    int argc = 0;
    argv[argc++] = (char *)kHelperPath;
    argv[argc++] = (char *)"--sensor";
    argv[argc++] = (char *)sensor.UTF8String;
    argv[argc++] = (char *)"--fmt";
    argv[argc++] = (char *)fmtArg.UTF8String;
    argv[argc++] = (char *)"--out";
    argv[argc++] = outPathBuf;
    argv[argc++] = (char *)"--timeout";
    argv[argc++] = timeoutBuf;
    if (framesReq > 0) {
        argv[argc++] = (char *)"--frames";
        argv[argc++] = framesBuf;
    }
    if (photoMode) {
        argv[argc++] = (char *)"--photo";
    }
    argv[argc] = NULL;

    pid_t childPid = -1;
    int spRc = posix_spawn(&childPid, kHelperPath, &fa, &sa, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&sa);
    close(pipefd[1]);
    pipefd[1] = -1;

    if (spRc != 0) {
        close(pipefd[0]);
        unlink(outPathBuf);
        pthread_mutex_unlock(&gAvCapLock);
        consoleLog("APPINSTD-CAM: posix_spawn %s failed rc=%d (%s)", kHelperPath, spRc, strerror(spRc));
        sendJson(fd, 504, "Gateway Timeout", @{
            @"ok": @NO,
            @"error": @"helper_spawn_failed",
            @"errno": @(spRc),
            @"detail": @(strerror(spRc)),
            @"helperPath": @(kHelperPath),
            @"kernel": camReadKernelStatus(),
        });
        return;
    }

    NSMutableData *outBuf = [NSMutableData dataWithCapacity:1024];
    uint64_t deadlineNs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) +
                          (uint64_t)((timeoutSec + 6.0) * 1000000000.0);
    BOOL timedOut = NO;
    char rbuf[2048];
    for (;;) {
        uint64_t nowNs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (nowNs >= deadlineNs) {
            timedOut = YES;
            break;
        }
        int remMs = (int)((deadlineNs - nowNs) / 1000000ULL);
        if (remMs < 10) remMs = 10;
        if (remMs > 500) remMs = 500;

        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN | POLLHUP | POLLERR, .revents = 0 };
        int prc = poll(&pfd, 1, remMs);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc == 0) continue;
        ssize_t n = read(pipefd[0], rbuf, sizeof(rbuf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        if (outBuf.length < 65536u) {
            NSUInteger take = (NSUInteger)n;
            if (outBuf.length + take > 65536u) take = 65536u - outBuf.length;
            [outBuf appendBytes:rbuf length:take];
        }
    }
    close(pipefd[0]);

    if (timedOut) {
        (void)kill(childPid, SIGKILL);
    }
    int status = 0;
    pid_t wr = -1;
    do {
        wr = waitpid(childPid, &status, 0);
    } while (wr < 0 && errno == EINTR);

    NSData *jpgData = nil;
    if (!timedOut && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        jpgData = [NSData dataWithContentsOfFile:outPath];
    }
    unlink(outPathBuf);
    pthread_mutex_unlock(&gAvCapLock);

    NSString *rawStdout = [[NSString alloc] initWithData:outBuf encoding:NSUTF8StringEncoding] ?: @"";
    NSString *trimmedOut = [rawStdout stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    NSDictionary *diag = nil;
    if (trimmedOut.length > 0) {
        NSData *td = [trimmedOut dataUsingEncoding:NSUTF8StringEncoding];
        id parsed = td ? [NSJSONSerialization JSONObjectWithData:td options:0 error:nil] : nil;
        if ([parsed isKindOfClass:[NSDictionary class]]) {
            diag = (NSDictionary *)parsed;
        }
    }

    int exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    int termSignal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;

    if (!timedOut && exitCode == 0 && jpgData.length > 0) {
        NSString *metaJson = trimmedOut;
        if (diag) {
            NSData *compact = [NSJSONSerialization dataWithJSONObject:diag options:0 error:nil];
            if (compact.length > 0) {
                metaJson = [[NSString alloc] initWithData:compact encoding:NSUTF8StringEncoding] ?: trimmedOut;
            }
        }
        NSString *safeMeta = camSanitizeHeaderValue(metaJson, 2048);
        NSString *devName = camSanitizeHeaderValue([diag[@"device"] isKindOfClass:[NSString class]] ? diag[@"device"] : @"", 128);
        NSString *pixFmt = camSanitizeHeaderValue([diag[@"pixelFormat"] isKindOfClass:[NSString class]] ? diag[@"pixelFormat"] : fmtArg, 32);
        unsigned w = [diag[@"width"] isKindOfClass:[NSNumber class]] ? [diag[@"width"] unsignedIntValue] : 0u;
        unsigned h = [diag[@"height"] isKindOfClass:[NSNumber class]] ? [diag[@"height"] unsignedIntValue] : 0u;
        int frames = [diag[@"frames"] isKindOfClass:[NSNumber class]] ? [diag[@"frames"] intValue] : 0;
        double elapsedMs = [diag[@"elapsedMs"] isKindOfClass:[NSNumber class]] ? [diag[@"elapsedMs"] doubleValue] : 0.0;

        consoleLog("APPINSTD-CAM: helper OK sensor=%s fmt=%s size=%ux%u frames=%d bytes=%lu elapsed=%.1fms",
                   sensor.UTF8String, pixFmt.UTF8String, w, h, frames,
                   (unsigned long)jpgData.length, elapsedMs);
        NSString *extra = [NSString stringWithFormat:
            @"X-Cam-Meta: %@\r\n"
             "X-AvCapture-Device: %@\r\n"
             "X-AvCapture-Size: %ux%u\r\n"
             "X-AvCapture-PixelFormat: %@\r\n"
             "X-AvCapture-Frames: %d\r\n"
             "X-AvCapture-ElapsedMs: %.1f\r\n",
            safeMeta, devName, w, h, pixFmt, frames, elapsedMs];
        camSendJpegWithHeaders(fd, jpgData, extra);
        return;
    }

    consoleLog("APPINSTD-CAM: helper FAIL sensor=%s fmt=%s exit=%d sig=%d timeout=%d out=%s",
               sensor.UTF8String, fmtArg.UTF8String, exitCode, termSignal, timedOut ? 1 : 0,
               trimmedOut.length ? trimmedOut.UTF8String : "(empty)");
    NSString *errKey = timedOut
        ? @"helper_timeout"
        : ([diag[@"error"] isKindOfClass:[NSString class]] ? diag[@"error"] : @"avcapture_helper_failed");
    sendJson(fd, 504, "Gateway Timeout", @{
        @"ok": @NO,
        @"error": errKey,
        @"sensor": sensor,
        @"requestedFormat": fmtArg,
        @"exitCode": @(exitCode),
        @"termSignal": @(termSignal),
        @"timedOut": @(timedOut),
        @"helper": diag ?: [NSNull null],
        @"rawStdout": trimmedOut,
        @"kernel": camReadKernelStatus(),
    });
}'''
    src = src[:ai0] + helper_avcap_code + src[ai1:]

    # 5. Add one-shot stale MobileGestalt cache migration (for /arm-io/isp + /product/camera unhide)
    #    and move accept() loop in main() onto a background pthread with CFRunLoopRun() on main thread.
    main_anchor = 'int main(void) {'
    assert src.count(main_anchor) == 1, 'main() anchor not found'
    accept_helper = r'''static int mgSignalProcessByBasename(const char *targetBase) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t sz = 0;
    if (sysctl(mib, 3, NULL, &sz, NULL, 0) != 0 || sz < sizeof(struct kinfo_proc)) {
        return 0;
    }
    sz += sz / 4u + 8u * sizeof(struct kinfo_proc);
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(sz);
    if (!procs) return 0;

    int signaled = 0;
    NSString *want = [NSString stringWithUTF8String:targetBase];
    if (sysctl(mib, 3, procs, &sz, NULL, 0) == 0 && want.length > 0) {
        size_t count = sz / sizeof(struct kinfo_proc);
        for (size_t i = 0; i < count; ++i) {
            pid_t pid = procs[i].kp_proc.p_pid;
            if (pid <= 1 || pid == getpid()) continue;
            char commBuf[MAXCOMLEN + 1];
            memcpy(commBuf, procs[i].kp_proc.p_comm, MAXCOMLEN);
            commBuf[MAXCOMLEN] = '\0';
            BOOL match = (strcmp(commBuf, targetBase) == 0);
            if (!match && strncmp(commBuf, targetBase, MAXCOMLEN) == 0) {
                NSString *base = fpExecBasenameForPid(pid);
                if (base && [base isEqualToString:want]) match = YES;
            }
            if (match) {
                if (kill(pid, SIGTERM) == 0) signaled++;
            }
        }
    }
    free(procs);
    return signaled;
}

static void migrateMobileGestaltCameraCacheOnce(void) {
    static const char *kMarkerDir = "/private/var/mobile/Library/Caches";
    static const char *kMarker = "/private/var/mobile/Library/Caches/.elden_mg_cam_v2";
    static const char *kCacheDir = "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches";
    static const char *kCachePlist = "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist";

    struct stat st;
    if (lstat(kMarker, &st) == 0) {
        return; // Already migrated on a previous boot.
    }

    int removed = 0;
    if (unlink(kCachePlist) == 0) {
        removed++;
    }
    DIR *dir = opendir(kCacheDir);
    if (dir) {
        struct dirent *de = NULL;
        while ((de = readdir(dir)) != NULL) {
            if (strncmp(de->d_name, "com.apple.MobileGestalt", 23) != 0) continue;
            char full[512];
            int n = snprintf(full, sizeof(full), "%s/%s", kCacheDir, de->d_name);
            if (n > 0 && (size_t)n < sizeof(full)) {
                if (unlink(full) == 0) removed++;
            }
        }
        closedir(dir);
    }

    if (lstat(kMarkerDir, &st) != 0 && errno == ENOENT) {
        (void)mkdir(kMarkerDir, 0755);
    }
    int mfd = open(kMarker, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    BOOL markerWritten = NO;
    if (mfd >= 0) {
        (void)write(mfd, "v1\n", 3);
        (void)fsync(mfd);
        close(mfd);
        markerWritten = YES;
    }

    int mghSig = 0;
    int sbSig = 0;
    if (removed > 0 && markerWritten) {
        // If MobileGestaltHelper or SpringBoard already raced ahead of appinstd on this first
        // migration boot, restart them once so Camera.app & Photo Booth.app unhide immediately.
        mghSig = mgSignalProcessByBasename("MobileGestaltHelper");
        if (mghSig > 0) usleep(100000);
        sbSig = mgSignalProcessByBasename("SpringBoard");
    }

    consoleLog("ELDEN-MG-MIGRATE: cleared stale MobileGestalt cache for /arm-io/isp (removed=%d marker=%d mgh_sig=%d sb_sig=%d)",
               removed, markerWritten ? 1 : 0, mghSig, sbSig);
}

static void appinstdKeepaliveTimerCb(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    (void)info;
}

static void *appinstdAcceptLoop(void *arg) {
    int srv = (int)(intptr_t)arg;
    @autoreleasepool {
        for (;;) {
            struct sockaddr_storage peer;
            socklen_t peerLen = sizeof(peer);
            int cfd = accept(srv, (struct sockaddr *)&peer, &peerLen);
            if (cfd < 0) {
                if (errno == EINTR) continue;
                usleep(50000);
                continue;
            }
            (void)fcntl(cfd, F_SETFD, FD_CLOEXEC);
            ClientCtx *ctx = (ClientCtx *)malloc(sizeof(ClientCtx));
            if (!ctx) { close(cfd); continue; }
            ctx->fd = cfd;
            ctx->isLoopback = isLoopbackSockaddr(&peer);
            pthread_t th;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
            if (pthread_create(&th, &attr, handleClient, ctx) != 0) {
                close(cfd);
                free(ctx);
            }
            pthread_attr_destroy(&attr);
        }
    }
    return NULL;
}

'''
    src = src.replace(main_anchor, accept_helper + main_anchor, 1)

    old_accept_block = '''        hapticsBridgeInit();

        for (;;) {
            struct sockaddr_storage peer;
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
            ctx->isLoopback = isLoopbackSockaddr(&peer);
            pthread_t th;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
            if (pthread_create(&th, &attr, handleClient, ctx) != 0) {
                close(cfd);
                free(ctx);
            }
            pthread_attr_destroy(&attr);
        }'''
    new_accept_block = '''        (void)fcntl(srv, F_SETFD, FD_CLOEXEC);
        hapticsBridgeInit();

        pthread_t acceptTh;
        pthread_attr_t acceptAttr;
        pthread_attr_init(&acceptAttr);
        pthread_attr_setdetachstate(&acceptAttr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&acceptTh, &acceptAttr, appinstdAcceptLoop, (void *)(intptr_t)srv) != 0) {
            pthread_attr_destroy(&acceptAttr);
            consoleLog("APPINSTD: accept thread spawn failed errno=%d", errno);
            close(srv);
            return 1;
        }
        pthread_attr_destroy(&acceptAttr);

        CFRunLoopTimerRef keepalive = CFRunLoopTimerCreate(
            kCFAllocatorDefault,
            CFAbsoluteTimeGetCurrent() + 31536000.0,
            31536000.0,
            0, 0,
            appinstdKeepaliveTimerCb,
            NULL);
        if (keepalive) {
            CFRunLoopAddTimer(CFRunLoopGetMain(), keepalive, kCFRunLoopCommonModes);
            CFRelease(keepalive);
        }
        for (;;) {
            @autoreleasepool {
                CFRunLoopRun();
            }
            usleep(50000);
        }'''
    assert src.count(old_accept_block) == 1, 'main() accept loop anchor not found'
    src = src.replace(old_accept_block, new_accept_block, 1)

    umask_anchor = '        umask(0022);'
    assert src.count(umask_anchor) == 1, 'umask(0022) anchor not found'
    src = src.replace(umask_anchor, umask_anchor + '\n        migrateMobileGestaltCameraCacheOnce();\n        eldenEnsureSapdRunning("boot");', 1)

    # 6. Sanity assertions on merged R39 source
    assert 'CFRunLoopRun();' in src
    assert 'migrateMobileGestaltCameraCacheOnce();' in src
    assert '/usr/libexec/elden-cam-avcap' in src
    assert '((hdr->rotation_deg + 270u) % 360u)' in src
    assert '"/token"' not in src and "'/token'" not in src
    return src


def apply_r39_sapd_enhancements(src: str) -> str:
    """Wire authenticated GET /sapd/status & POST /sapd/provision strictly after bearer token gate."""
    inc_path = SAPD_DIR / 'staging/appinstd-sapd-endpoints.inc.m'
    assert inc_path.is_file(), f'missing {inc_path}'
    inc_code = (
        '\n#pragma clang diagnostic push\n'
        '#pragma clang diagnostic ignored "-Wdeprecated-declarations"\n'
        + inc_path.read_text()
        + '\n#pragma clang diagnostic pop\n\n'
    )
    fn_anchor = 'static void handleFairPlay(int fd) {'
    assert src.count(fn_anchor) == 1, 'handleFairPlay anchor not found'
    src = src.replace(fn_anchor, inc_code + fn_anchor, 1)

    route_anchor = '        if ([path isEqualToString:@"/fairplay"] || [path isEqualToString:@"/local/fairplay"]) {'
    assert src.count(route_anchor) == 1, '/fairplay route anchor not found'
    sapd_routes = '''        if ([path isEqualToString:@"/sapd/status"] || [path isEqualToString:@"/local/sapd/status"]) {
            if ([method isEqualToString:@"GET"]) {
                handleSapdStatus(fd);
            } else {
                sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
            }
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        if ([path isEqualToString:@"/sapd/provision"] || [path isEqualToString:@"/local/sapd/provision"]) {
            if ([method isEqualToString:@"POST"]) {
                handleSapdProvision(fd, (const char *)bodyPre, bodyPreLen, headers, query);
            } else {
                sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
            }
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        '''
    src = src.replace(route_anchor, sapd_routes + route_anchor, 1)

    auth_pos = src.find('if (!hasValidToken && !allowLoopbackRelayWrite)')
    sapd_st_pos = src.find('[path isEqualToString:@"/sapd/status"]')
    sapd_pr_pos = src.find('[path isEqualToString:@"/sapd/provision"]')
    assert auth_pos != -1 and sapd_st_pos > auth_pos and sapd_pr_pos > auth_pos, (
        '/sapd/* routes MUST be strictly after bearer token auth gate!'
    )

    # Read-only authenticated GET /diag/crash (statvfs /private/var + newest backboardd .ips crash report)
    diag_code = r'''#import <sys/statvfs.h>

static void handleDiagCrash(int fd, NSString *query) {
    struct statvfs vfs;
    NSDictionary *fsInfo = @{};
    if (statvfs("/private/var", &vfs) == 0) {
        unsigned long long bsz = vfs.f_frsize ? (unsigned long long)vfs.f_frsize : (unsigned long long)vfs.f_bsize;
        fsInfo = @{
            @"total_mb": @((unsigned long long)vfs.f_blocks * bsz / (1024ULL * 1024ULL)),
            @"free_mb": @((unsigned long long)vfs.f_bfree * bsz / (1024ULL * 1024ULL)),
            @"avail_mb": @((unsigned long long)vfs.f_bavail * bsz / (1024ULL * 1024ULL)),
            @"files_free": @((unsigned long long)vfs.f_ffree),
        };
    }

    NSString *wantFile = queryParam(query, @"file");
    NSArray<NSString *> *dirs = @[
        @"/private/var/mobile/Library/Logs/CrashReporter",
        @"/private/var/logs/CrashReporter",
    ];
    NSMutableArray *entries = [NSMutableArray array];
    NSString *bestPath = nil;
    time_t bestMtime = 0;
    NSString *anyBestPath = nil;
    time_t anyBestMtime = 0;

    for (NSString *dirPath in dirs) {
        DIR *d = opendir(dirPath.UTF8String);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            NSString *fn = [NSString stringWithUTF8String:de->d_name];
            if (!fn.length) continue;
            NSString *full = [dirPath stringByAppendingPathComponent:fn];
            struct stat st;
            if (lstat(full.UTF8String, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            [entries addObject:@{
                @"dir": dirPath,
                @"name": fn,
                @"bytes": @(st.st_size),
                @"mtime": @(st.st_mtime),
            }];
            if (wantFile.length && [wantFile rangeOfString:@"/"].location == NSNotFound &&
                [wantFile rangeOfString:@".."].location == NSNotFound &&
                [fn isEqualToString:wantFile]) {
                bestPath = full;
                bestMtime = st.st_mtime;
            } else if (!wantFile.length) {
                if (([fn hasPrefix:@"backboardd"] || [fn containsString:@"backboardd"]) && st.st_mtime >= bestMtime) {
                    bestPath = full;
                    bestMtime = st.st_mtime;
                }
                if (st.st_mtime >= anyBestMtime) {
                    anyBestPath = full;
                    anyBestMtime = st.st_mtime;
                }
            }
        }
        closedir(d);
    }

    [entries sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
        return [b[@"mtime"] compare:a[@"mtime"]];
    }];
    if (entries.count > 40) {
        [entries removeObjectsInRange:NSMakeRange(40, entries.count - 40)];
    }

    NSString *pick = bestPath ?: anyBestPath;
    NSString *excerpt = @"";
    if (pick.length) {
        NSData *data = [NSData dataWithContentsOfFile:pick];
        if (data.length > 0) {
            NSUInteger take = MIN(data.length, (NSUInteger)32768);
            excerpt = [[NSString alloc] initWithBytes:data.bytes length:take encoding:NSUTF8StringEncoding]
                   ?: [[NSString alloc] initWithBytes:data.bytes length:take encoding:NSISOLatin1StringEncoding]
                   ?: @"";
        }
    }

    // Count /private/var/ngpu entries
    NSMutableArray *ngpuDirs = [NSMutableArray array];
    DIR *nd = opendir("/private/var/ngpu");
    if (nd) {
        struct dirent *de;
        while ((de = readdir(nd)) != NULL) {
            if (de->d_name[0] == '.') continue;
            [ngpuDirs addObject:[NSString stringWithUTF8String:de->d_name] ?: @""];
        }
        closedir(nd);
    }

    sendJson(fd, 200, "OK", @{
        @"ok": @YES,
        @"var_fs": fsInfo,
        @"ngpu_count": @(ngpuDirs.count),
        @"recent_crashes": entries,
        @"selected_file": pick ?: @"",
        @"excerpt": excerpt,
    });
}
'''
    src = src.replace(fn_anchor, diag_code + '\n' + fn_anchor, 1)
    diag_route = '''        if ([path isEqualToString:@"/diag/crash"] || [path isEqualToString:@"/local/diag/crash"]) {
            if ([method isEqualToString:@"GET"]) {
                handleDiagCrash(fd, query);
            } else {
                sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
            }
            free(hdrBuf);
            close(fd);
            return NULL;
        }
        '''
    src = src.replace(route_anchor, diag_route + route_anchor, 1)
    assert src.find('[path isEqualToString:@"/diag/crash"]') > auth_pos
    return src


def build_clean_launchd_plist_r39(
    stock_plist_path: Path,
    daemons_dir: Path,
    dst_plist: Path,
    dst_sig: Path,
) -> tuple[dict, dict]:
    """Construct minimal xpc/launchd.plist from stock 24B156 launchd.plist with R39 daemons (+org.unixnu.elden.sapd)."""
    stock_raw = stock_plist_path.read_bytes()
    stock_sha = hashlib.sha256(stock_raw).hexdigest()
    assert stock_sha == STOCK_LAUNCHD_SHA256, (
        f'Stock launchd.plist SHA-256 mismatch: got {stock_sha}, expected {STOCK_LAUNCHD_SHA256}'
    )
    stock = plistlib.loads(stock_raw)
    merged = plistlib.loads(stock_raw)
    jobs = merged['LaunchDaemons']

    prng_key = '/System/Library/LaunchDaemons/com.apple.prngseedd.plist'
    fskit_key = '/System/Library/LaunchDaemons/com.apple.filesystems.fskitd.plist'
    assert prng_key in jobs and fskit_key in jobs

    bt_key = '/System/Library/LaunchDaemons/com.apple.BlueTool.plist'
    assert bt_key in jobs
    bt_before = dict(jobs[bt_key])
    bt_changes = {
        'ProgramArguments': ['/usr/libexec/elden-bluetool'],
        'UserName': 'root',
        'EnablePressuredExit': False,
        'EnableTransactions': True,
        'ThrottleInterval': 3,
    }
    jobs[bt_key].update(bt_changes)

    daemon_files = [
        'org.unixnu.appinstd.plist',
        'org.unixnu.wifi.supplicant.plist',
        'com.apple.cmio.eldencamassistant.plist',
    ]
    added_jobs = []
    for fname in daemon_files:
        p = daemons_dir / fname
        assert p.is_file(), f'missing daemon plist {p}'
        key = '/System/Library/LaunchDaemons/' + fname
        assert key not in stock['LaunchDaemons'], f'unexpected collision with stock key {key}'
        jobs[key] = plistlib.loads(p.read_bytes())
        added_jobs.append(key)

    dst_plist.write_bytes(plistlib.dumps(merged, fmt=plistlib.FMT_XML, sort_keys=False))
    run(['plutil', '-convert', 'binary1', dst_plist])
    loaded = plistlib.loads(dst_plist.read_bytes())
    assert loaded == merged, 'launchd.plist binary1 round-trip mismatch!'

    for top_k in set(stock.keys()) | set(loaded.keys()):
        if top_k != 'LaunchDaemons':
            assert loaded[top_k] == stock[top_k], f'top-level key {top_k} drifted from stock!'
    sk = set(stock['LaunchDaemons'].keys())
    lk = set(loaded['LaunchDaemons'].keys())
    assert lk - sk == set(added_jobs), f'unexpected added LaunchDaemons: {lk - sk}'
    assert sk - lk == set(), f'unexpected removed stock LaunchDaemons: {sk - lk}'
    modified = sorted(k for k in sk if loaded['LaunchDaemons'][k] != stock['LaunchDaemons'][k])
    assert modified == [bt_key], f'unexpected modified stock LaunchDaemons: {modified}'

    run([
        'codesign', '--force', '--sign', '-', '--pagesize', '4096',
        '--digest-algorithm', 'sha256', '--timestamp=none',
        '--identifier', 'org.unixnu.wifi.launchd-cache',
        '--detached', dst_sig, dst_plist,
    ])
    sig_details = codesign_details(dst_plist, detached=dst_sig)
    merge_report = {
        'source_sha256': stock_sha,
        'output_sha256': sha256(dst_plist),
        'original_jobs': len(stock['LaunchDaemons']),
        'added_jobs': added_jobs,
        'removed_stock_entries': [],
        'original_entries_preserved': False,
        'modified_stock_entries': [
            {
                'key': bt_key,
                'label': 'com.apple.BlueTool',
                'program_before': bt_before.get('ProgramArguments'),
                'program_after': bt_changes['ProgramArguments'],
                'changes': bt_changes,
            },
        ],
        'job_environment': {},
        'job_overrides': {'com.apple.BlueTool': bt_changes},
        'serializer': 'Apple plutil binary1',
    }
    return sig_details, merge_report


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

        # 2. Compile & 4K-sign /usr/libexec/EldenCamAssistant (CMIOExtension LaunchDaemon + Adreno 830 Metal GPU ISP + NEON fallback + CDAF V2 + HiRes EXIF Still)
        cam_info = CAM_P3 / 'assistant/plists/EldenCamAssistant-Info.plist'
        cam_bin = dst_out / 'libexec/EldenCamAssistant'
        cam_isp_obj = tmp / 'EldenIsp.o'
        cam_metal_air = tmp / 'EldenRgb10MetalIsp.air'
        cam_metal_lib = tmp / 'EldenRgb10MetalIsp.metallib'
        cam_metal_hdr = tmp / 'EldenRgb10MetalLib.h'
        cam_metal_obj = tmp / 'EldenRgb10MetalIsp.o'
        run([
            'xcrun', '-sdk', 'iphoneos', 'metal',
            '-Wall', '-Werror', '-O2', '-std=ios-metal2.2', '-mios-version-min=16.0',
            '-c', CAM_P3 / 'assistant/EldenRgb10MetalIsp.metal', '-o', cam_metal_air,
        ])
        run([
            'xcrun', '-sdk', 'iphoneos', 'metallib', cam_metal_air, '-o', cam_metal_lib,
        ])
        mlib_bytes = cam_metal_lib.read_bytes()
        assert len(mlib_bytes) > 1024 and mlib_bytes[:4] == b'MTLB', 'invalid compiled metallib!'
        mlib_lines = [
            '/* Auto-generated embedded iOS MSL 2.2 metallib for EldenRgb10MetalIsp.metal. */',
            '#pragma once',
            '#include <stddef.h>',
            f'static const size_t kEldenRgb10MetalLibLen = {len(mlib_bytes)}u;',
            'static const unsigned char kEldenRgb10MetalLib[] = {',
        ]
        for off in range(0, len(mlib_bytes), 16):
            mlib_lines.append('    ' + ', '.join(f'0x{b:02x}' for b in mlib_bytes[off:off + 16]) + ',')
        mlib_lines.append('};')
        cam_metal_hdr.write_text('\n'.join(mlib_lines) + '\n')
        (CAM_P3 / 'assistant/EldenRgb10MetalLib.h').write_text(cam_metal_hdr.read_text())

        run([
            'xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
            '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
            '-I', CAM_P3 / 'assistant',
            '-c', CAM_P3 / 'assistant/EldenIsp.c', '-o', cam_isp_obj,
        ])
        run([
            'xcrun', 'clang++', '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
            '-std=c++17', '-fobjc-arc', '-O2', '-Wall', '-Wextra', '-Werror',
            '-DELDEN_HAS_EMBEDDED_METALLIB',
            '-I', tmp, '-I', CAM_P3 / 'assistant',
            '-c', CAM_P3 / 'assistant/EldenRgb10MetalIsp.mm', '-o', cam_metal_obj,
        ])
        run([
            'xcrun', 'clang', *base_flags,
            '-I', CAM_P3, '-I', CAM_P3 / 'assistant',
            '-framework', 'CoreMediaIO', '-framework', 'CoreMedia',
            '-framework', 'CoreVideo', '-framework', 'IOSurface',
            '-framework', 'CoreGraphics', '-framework', 'ImageIO',
            '-framework', 'Metal',
            '-lc++', '-lm',
            '-Wl,-sectcreate,__TEXT,__info_plist,' + str(cam_info),
            CAM_P3 / 'EldenCamAssistant.m', cam_isp_obj, cam_metal_obj, '-o', cam_bin,
        ])
        cam_ent = tmp / 'cam-assistant-entitlements.plist'
        cam_ent.write_bytes(plistlib.dumps({
            'application-identifier': 'com.apple.cmio.eldencamassistant',
            'platform-application': True,
            'com.apple.private.cmio.extension.configuration': True,
            'com.apple.private.tcc.manager.check-by-audit-token': ['kTCCServiceCamera'],
            'com.apple.security.exception.iokit-user-client-class': [
                'IOSurfaceRootUserClient', 'AGXDeviceUserClient', 'RootDomainUserClient',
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
            b'captureAsyncStillImage:options:completionHandler:',
            b'asyncStillCaptureEnabled',
            b'still #%lld captured',
            b'still #%lld request opts=',
            b'Metal GPU Compute ISP ready',
            b'elden_rgb10_isp_nv12',
            b'locked_hyperfocal',
            b'MTLB',
        ):
            assert tok in cam_raw, f'missing {tok!r} in EldenCamAssistant'
        cam_nm = run(['nm', '-u', cam_bin], capture=True).stdout
        for sym in (
            '_CMIOExtensionPropertyStreamPosition',
            '_CMIOExtensionPropertyStreamDeviceHasWideCamera',
            '_CMIOExtensionPropertyStreamFlashSupported',
            '_CMIOExtensionPropertyStreamZoom',
            '_CMIOExtensionPropertyStreamAsyncStillCaptureEnabled',
            '_CMIOExtensionPropertyStreamAsyncStillCaptureConfigurations',
            '_kCMIOExtensionAsyncStillImageOptionsKey_CompressedFormat',
            '_kCMIOExtensionAsyncStillImageOptionsKey_HighResolutionCapture',
            '_kCMIOExtensionAsyncStillImageOptionsKey_MaxPhotoDimensionsWidth',
            '_kCMIOExtensionAsyncStillImageOptionsKey_MaxPhotoDimensionsHeight',
            '_kCMIOExtensionAsyncStillImageConfigurationsKey_MaxPhotoQualityPrioritization',
            '_CMIOExtensionPropertyDeviceCanBeDefaultInputDevice',
            '_CMIOExtensionPropertyDeviceManufacturer',
            '_CMIOExtensionPropertyDeviceNameNonLocalized',
            '_CVBufferSetAttachments',
            '_CVPixelBufferGetIOSurface',
            '_CGImageDestinationCreateWithData',
            '_CMBlockBufferCreateWithMemoryBlock',
            '_CMSampleBufferCreate',
            '_MTLCreateSystemDefaultDevice',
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

        # 1b. Stage /usr/lib/EldenMescalHook.dylib (cc=0, 107 KiB) & register on-device sapd-ios CDHash (cc=0, 0 B in ramdisk)
        mescal_src = SAPD_DIR / 'out/EldenMescalHook.dylib'
        sapd_bin_src = SAPD_DIR / 'out/sapd-ios'
        assert mescal_src.is_file(), f'missing {mescal_src}'
        assert sapd_bin_src.is_file(), f'missing {sapd_bin_src}'
        mescal_dst = dst_out / 'lib/EldenMescalHook.dylib'
        shutil.copy2(mescal_src, mescal_dst)
        md = codesign_details(mescal_dst)
        mescal_raw = mescal_dst.read_bytes()
        assert b'127.0.0.1' in mescal_raw and b'NSPPrivateAccessTokenFetcher' in mescal_raw, (
            'EldenMescalHook.dylib missing expected loopback/PAT hooks!'
        )
        meta['files']['lib/EldenMescalHook.dylib'] = {
            **md, 'sha256': sha256(mescal_dst), 'bytes': len(mescal_raw), 'constraint_category': 0,
        }
        meta['signatures']['EldenMescalHook.dylib'] = md['cdhash']
        meta['trust_categories']['EldenMescalHook.dylib'] = 0
        meta['appsync_entries'] = [e for e in meta['appsync_entries'] if e['rel'] != 'lib/EldenMescalHook.dylib']
        meta['appsync_entries'].append({
            'name': 'appsync/lib/EldenMescalHook.dylib',
            'rel': 'lib/EldenMescalHook.dylib',
            'mode': '0o755',
            'bytes': len(mescal_raw),
            'sha256': sha256(mescal_dst),
        })

        sd = codesign_details(sapd_bin_src)
        assert sd['identifier'] == 'org.unixnu.elden.sapd', f'unexpected sapd-ios identifier: {sd}'
        meta['signatures']['elden-sapd'] = sd['cdhash']
        meta['trust_categories']['elden-sapd'] = 0

        # 3. Build clean minimal xpc/launchd.plist from stock 24B156 (preserves com.apple.prngseedd.plist, adds org.unixnu.elden.sapd)
        cam_daemon_src = CAM_P3 / 'assistant/plists/com.apple.cmio.eldencamassistant.plist'
        cam_daemon_dst = dst_out / 'daemons/com.apple.cmio.eldencamassistant.plist'
        shutil.copy2(cam_daemon_src, cam_daemon_dst)
        sapd_daemon_src = SAPD_DIR / 'staging/org.unixnu.elden.sapd.plist'
        sapd_daemon_dst = dst_out / 'daemons/org.unixnu.elden.sapd.plist'
        assert sapd_daemon_src.is_file(), f'missing {sapd_daemon_src}'
        shutil.copy2(sapd_daemon_src, sapd_daemon_dst)

        launchd_plist = dst_out / 'xpc/launchd.plist'
        launchd_sig = dst_out / 'xpc/launchd.plist.sig'
        ld, merge_report = build_clean_launchd_plist_r39(
            stock_launchd, dst_out / 'daemons', launchd_plist, launchd_sig,
        )
        meta['wifi_xpc_override']['launchd_cache_cdhash'] = ld['cdhash']
        meta['wifi_xpc_override']['merge_report'] = merge_report
        for e in meta['wifi_xpc_override']['entries']:
            fp = dst_out / e['rel']
            e['sha256'] = sha256(fp)
            e['bytes'] = fp.stat().st_size

        # 4. Rebuild hardened unixnu-appinstd (RC4 + v30..v36 + R37 /fairplay + R39 main CFRunLoop,
        #    landscape /cam/snap default, standalone elden-cam-avcap helper spawner, and /sapd/* endpoints)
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
        text = apply_r39_cam_and_runloop_enhancements(text)
        text = apply_r39_sapd_enhancements(text)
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
            '-framework', 'CoreFoundation',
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
            b'/sapd/status', b'/sapd/provision', b'APPINSTD-SAPD:',
            b'kern.unixnu_fairplay_diag', b'kern.hv_vmm_present',
            b'fairplayd.A2', b'fairplaydeviceidentityd', b'unsupported_hist',
            b'/cam/status', b'/cam/ctl', b'/cam/snap', b'/cam/devices', b'/cam/avcapture',
            b'/usr/libexec/elden-cam-avcap', b'X-Cam-Meta:', b'APPINSTD-HAPTICS:',
            b'token=REDACTED', b'NSCameraUsageDescription', b'APPINSTD-CAM:',
            b'ELDEN-MG-MIGRATE: cleared stale MobileGestalt cache for /arm-io/isp',
            b'/private/var/mobile/Library/Caches/.elden_mg_cam_v2',
            b'com.apple.MobileGestalt.plist',
        ):
            assert tok in app_raw, f'missing {tok!r} in unixnu-appinstd'
        assert b"fetch('/token')" not in app_raw, 'fetch(/token) leaked into unixnu-appinstd!'
        assert b'\x00/token\x00' not in app_raw, '/token route leaked into unixnu-appinstd!'
        info_sec = run(['otool', '-s', '__TEXT', '__info_plist', appinstd_dst], capture=True).stdout
        assert '__TEXT,__info_plist' in info_sec, 'missing __TEXT,__info_plist section!'
        app_nm = run(['nm', '-u', appinstd_dst], capture=True).stdout
        for sym in ('_CFRunLoopRun', '_posix_spawn'):
            assert sym in app_nm, f'missing symbol {sym} in unixnu-appinstd'

        meta['files']['libexec/unixnu-appinstd'].update({
            **ad, 'sha256': sha256(appinstd_dst), 'bytes': len(app_raw), 'constraint_category': 5,
        })
        meta['signatures']['unixnu-appinstd'] = ad['cdhash']
        for e in meta['appsync_entries']:
            if e['rel'] == 'libexec/unixnu-appinstd':
                e['sha256'] = sha256(appinstd_dst)
                e['bytes'] = len(app_raw)

        # 5. Compile & 4K-sign standalone headless /usr/libexec/elden-cam-avcap helper
        #    (identifier com.apple.avcapture -> 24B156 CMCapture data_1ee76b340 clientType=6 Foreground).
        avcap_src = APPSYNC / 'elden-cam-avcap.m'
        avcap_ent = APPSYNC / 'elden-cam-avcap-entitlements.plist'
        assert avcap_src.is_file(), f'missing {avcap_src}'
        assert avcap_ent.is_file(), f'missing {avcap_ent}'
        avcap_info = tmp / 'elden-cam-avcap-Info.plist'
        avcap_info.write_bytes(plistlib.dumps({
            'CFBundleIdentifier': 'com.apple.avcapture',
            'CFBundleName': 'elden-cam-avcap',
            'CFBundleExecutable': 'elden-cam-avcap',
            'CFBundleVersion': '1',
            'CFBundleShortVersionString': '1.0',
            'NSCameraUsageDescription': 'TB322FC Dual Camera AVFoundation capture helper',
        }))
        avcap_bin = dst_out / 'libexec/elden-cam-avcap'
        run([
            'xcrun', 'clang', *base_flags,
            '-framework', 'CoreFoundation',
            '-framework', 'AVFoundation', '-framework', 'CoreMedia',
            '-framework', 'CoreVideo', '-framework', 'CoreGraphics',
            '-framework', 'ImageIO', '-framework', 'IOSurface',
            '-Wl,-sectcreate,__TEXT,__info_plist,' + str(avcap_info),
            avcap_src, '-o', avcap_bin,
        ])
        run([
            'codesign', '--force', '--sign', '-', '--pagesize', '4096',
            '--digest-algorithm', 'sha256', '--timestamp=none',
            '--identifier', 'com.apple.avcapture',
            '--entitlements', avcap_ent, avcap_bin,
        ])
        avd = codesign_details(avcap_bin)
        assert avd['identifier'] == 'com.apple.avcapture', f'unexpected identifier: {avd}'
        avcap_raw = avcap_bin.read_bytes()
        for tok in (
            b'com.apple.avcapture',
            b'NSCameraUsageDescription',
            b'tcc_not_authorized',
            b'avcapture_interrupted',
            b'no_device_for_position',
            b'underlyingErrorCode',
            b'420f',
            b'bgra',
        ):
            assert tok in avcap_raw, f'missing {tok!r} in elden-cam-avcap'
        avcap_info_sec = run(['otool', '-s', '__TEXT', '__info_plist', avcap_bin], capture=True).stdout
        assert '__TEXT,__info_plist' in avcap_info_sec, 'missing __TEXT,__info_plist in elden-cam-avcap!'
        avcap_nm = run(['nm', '-u', avcap_bin], capture=True).stdout
        for sym in ('_CFRunLoopRunInMode', '_AVCaptureDeviceTypeBuiltInWideAngleCamera', '_AVCaptureDeviceTypeExternal'):
            assert sym in avcap_nm, f'missing symbol {sym} in elden-cam-avcap'

        meta['files']['libexec/elden-cam-avcap'] = {
            **avd, 'sha256': sha256(avcap_bin), 'bytes': len(avcap_raw), 'constraint_category': 0,
        }
        meta['signatures']['elden-cam-avcap'] = avd['cdhash']
        meta['trust_categories']['elden-cam-avcap'] = 0
        meta['appsync_entries'] = [e for e in meta['appsync_entries'] if e['rel'] != 'libexec/elden-cam-avcap']
        meta['appsync_entries'].append({
            'name': 'appsync/libexec/elden-cam-avcap',
            'rel': 'libexec/elden-cam-avcap',
            'mode': '0o755',
            'bytes': len(avcap_raw),
            'sha256': sha256(avcap_bin),
        })

    verify_all_outputs(dst_out, meta, args.no_backboardd_inject)
    meta_path.write_text(json.dumps(meta, indent=2) + '\n')

    mode_str = 'no-backboardd-inject' if args.no_backboardd_inject else 'with-backboardd-inject'
    print(f"PASS: built {dst_out.name} ({mode_str}, {len(meta['appsync_entries'])} entries, {len(meta['signatures'])} signatures):")
    print("  signatures:", sorted(meta['signatures'].keys()))
    print("  launchd_cache_cdhash:", meta['wifi_xpc_override']['launchd_cache_cdhash'])
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

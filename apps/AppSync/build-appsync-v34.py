#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build isolated appsync/out-24b156-v34 from out-24b156-v32d:
  - Preserves ALL certified v32d components intact (backboardd, elden-bluetool, launchd.plist,
    SpringBoard, installd, MobileInstallationHelperService, libunixnu-ldid.dylib, /hwstatus, /pm, /klog, etc.).
  - Updates UniXNUAppSync.dylib to include EldenHapticsSpringBoard.m (Foundation ONLY — zero UIKit link!).
  - Updates unixnu-appinstd with loopback UDP 127.0.0.1:18081 haptics dispatcher + persistent config + /haptics API.
  - Adds SoundsAndHaptics.bundle overlay (EldenHapticsSettings.dylib + LC_LOAD_DYLIB on pinned 24B156 bundle).
"""
from __future__ import annotations

import hashlib
import os
import importlib.util
import json
import plistlib
import re
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[2]
UPSTREAM_APPSYNC = Path(os.environ.get('ELDEN_UPSTREAM_APPSYNC') or (PROJECT / 'UniXNU-upstream/scripts/appsync'))
APPSYNC = Path(os.environ.get('ELDEN_APPSYNC_DIR') or Path(__file__).resolve().parent)
HAPTICS_UI = Path(os.environ.get('ELDEN_HAPTICS_UI_DIR') or (PROJECT / 'drivers/haptics-p2/ui'))
SRC_OUT = Path(os.environ.get('ELDEN_APPSYNC_SRC_OUT') or (APPSYNC / 'out-24b156-v32d'))
DST_OUT = Path(os.environ.get('ELDEN_APPSYNC_DST_OUT') or (APPSYNC / 'out-24b156-v34'))
OS_ROOT = Path(os.environ.get('ELDEN_OS_ROOT', '/private/tmp/elden-24b156-os'))
RC4_PATCH = Path(os.environ.get('ELDEN_RC4_PATCH') or (APPSYNC / '0001-appinstd-haptics-and-hwstatus.patch'))
SOUNDS_BUNDLE = 'System/Library/PreferenceBundles/SoundsAndHaptics.bundle'
SOUNDS_DONOR_SHA = '4953aabdd191d61034f77a4968104086aaef8a3a81b00bfa06042c0a40f9c33d'
HAPTICS_SETTINGS_DEP = b'@loader_path/EldenHapticsSettings.dylib\0'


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


def codesign_details(path: Path) -> dict:
    det = run(['codesign', '-d', '--verbose=4', path], capture=True).stderr
    assert re.search(r'^Page size=4096$', det, re.M), det
    return {
        'cdhash': re.search(r'^CDHash=([a-f0-9]{40})$', det, re.M)[1],
        'identifier': re.search(r'^Identifier=(.+)$', det, re.M)[1],
    }


def apply_v34_haptics_enhancements(src: str) -> str:
    inc_anchor = '#import <objc/message.h>'
    assert src.count(inc_anchor) == 1
    src = src.replace(
        inc_anchor,
        inc_anchor + f'\n#import "{HAPTICS_UI / "EldenHapticsClient.h"}"',
        1,
    )

    # Inject UDP haptics bridge right before handlePmDiag
    fn_anchor = 'static void handlePmDiag(int fd) {'
    assert src.count(fn_anchor) == 1
    haptics_code = r'''// --- TB322FC Dual AW86937 Haptics Loopback Dispatcher (127.0.0.1:18081) ---
static pthread_mutex_t gHapticsLock = PTHREAD_MUTEX_INITIALIZER;
static EldenHapticsConfig gHapticsCfg;
static uint64_t gHapticsDispatched = 0;
static uint64_t gHapticsErrors = 0;

static int hapticsWriteSysctl(const char *cmd) {
    if (!cmd || !cmd[0]) return EINVAL;
    size_t len = strlen(cmd);
    if (len > 63) return EINVAL;
    if (sysctlbyname("kern.elden_haptics", NULL, NULL, (void *)cmd, len) != 0) {
        return errno ? errno : EIO;
    }
    return 0;
}

static NSString *hapticsReadSysctlStatus(void) {
    char buf[256] = {0};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("kern.elden_haptics", buf, &sz, NULL, 0) != 0) {
        return @"unavailable";
    }
    buf[sizeof(buf) - 1] = '\0';
    return @(buf);
}

static void hapticsPersistConfigLocked(void) {
    NSDictionary *dict = @{
        @"enabled": @(gHapticsCfg.enabled),
        @"keyboardEnabled": @(gHapticsCfg.keyboardEnabled),
        @"strength": @(gHapticsCfg.strength),
        @"channel": @(gHapticsCfg.channel),
        @"playMode": @(gHapticsCfg.playMode),
    };
    NSString *path = @ELDEN_HAPTICS_PLIST;
    NSString *dir = [path stringByDeletingLastPathComponent];
    [NSFileManager.defaultManager createDirectoryAtPath:dir
                            withIntermediateDirectories:YES
                                             attributes:@{NSFilePosixPermissions: @0755}
                                                  error:nil];
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:dict
                                                              format:NSPropertyListBinaryFormat_v1_0
                                                             options:0
                                                               error:nil];
    if (data) {
        [data writeToFile:path atomically:YES];
        (void)chmod(ELDEN_HAPTICS_PLIST, 0644);
    }
}

static bool hapticsIsAllowedPattern(const char *pat) {
    static const char *const kAllowed[] = {
        "selection", "light", "medium", "heavy", "rigid", "soft",
        "success", "warning", "error", "left", "right", "sweep",
    };
    for (size_t i = 0; i < sizeof(kAllowed) / sizeof(kAllowed[0]); ++i) {
        if (strcmp(pat, kAllowed[i]) == 0) return true;
    }
    return false;
}

static int hapticsHandleCommand(const char *rawCmd) {
    if (!rawCmd || !rawCmd[0]) return EINVAL;
    char buf[65];
    size_t n = strnlen(rawCmd, 64);
    memcpy(buf, rawCmd, n);
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
    if (n == 0) return EINVAL;

    if (strcmp(buf, "stop") == 0) {
        return hapticsWriteSysctl("stop");
    }

    if (strncmp(buf, "cfg:", 4) == 0) {
        int en = 1, kbd = 1, str = 75, ch = 3, pm = 1;
        if (sscanf(buf + 4, "%d:%d:%d:%d:%d", &en, &kbd, &str, &ch, &pm) == 5) {
            if (str < 20) str = 20;
            if (str > 100) str = 100;
            if (ch < 1 || ch > 3) ch = 3;
            if (pm < 0 || pm > 2) pm = 1;
            pthread_mutex_lock(&gHapticsLock);
            bool modeChanged = (gHapticsCfg.playMode != pm);
            gHapticsCfg.enabled = (en != 0);
            gHapticsCfg.keyboardEnabled = (kbd != 0);
            gHapticsCfg.strength = str;
            gHapticsCfg.channel = ch;
            gHapticsCfg.playMode = pm;
            hapticsPersistConfigLocked();
            pthread_mutex_unlock(&gHapticsLock);
            if (modeChanged) {
                char mcmd[16];
                snprintf(mcmd, sizeof(mcmd), "play:%d", pm);
                (void)hapticsWriteSysctl(mcmd);
            }
            return 0;
        }
        return EINVAL;
    }

    bool isTest = (strncmp(buf, "test:", 5) == 0);
    bool isPlay = (strncmp(buf, "play:", 5) == 0);
    if (!isTest && !isPlay) return EINVAL;
    const char *pat = buf + 5;

    pthread_mutex_lock(&gHapticsLock);
    EldenHapticsConfig cfg = gHapticsCfg;
    pthread_mutex_unlock(&gHapticsLock);

    bool isKbd = (strcmp(pat, "kbd") == 0);
    if (isPlay) {
        if (isKbd) {
            if (!cfg.keyboardEnabled) return 0;
            pat = "selection";
        } else {
            if (!cfg.enabled) return 0;
        }
    } else if (isKbd) {
        pat = "selection";
    }

    char out[64];
    if (strncmp(pat, "sys:", 4) == 0) {
        unsigned sid = 0;
        if (sscanf(pat + 4, "%u", &sid) != 1 || sid == 0) return EINVAL;
        snprintf(out, sizeof(out), "sys:%u:%d:0", sid, cfg.strength);
    } else if (hapticsIsAllowedPattern(pat)) {
        if (strcmp(pat, "left") == 0 || strcmp(pat, "right") == 0 || strcmp(pat, "sweep") == 0) {
            snprintf(out, sizeof(out), "%s:%d", pat, cfg.strength);
        } else {
            snprintf(out, sizeof(out), "%s:%d:0:%d", pat, cfg.strength, cfg.channel);
        }
    } else {
        return EINVAL;
    }

    int rc = hapticsWriteSysctl(out);
    if (rc == 0) {
        __atomic_fetch_add(&gHapticsDispatched, 1ULL, __ATOMIC_RELAXED);
    } else if (rc != EAGAIN) {
        __atomic_fetch_add(&gHapticsErrors, 1ULL, __ATOMIC_RELAXED);
    }
    return rc;
}

static NSDictionary *hapticsBuildStatusDict(void) {
    pthread_mutex_lock(&gHapticsLock);
    EldenHapticsConfig cfg = gHapticsCfg;
    pthread_mutex_unlock(&gHapticsLock);
    return @{
        @"ok": @YES,
        @"config": @{
            @"enabled": @(cfg.enabled),
            @"keyboardEnabled": @(cfg.keyboardEnabled),
            @"strength": @(cfg.strength),
            @"channel": @(cfg.channel),
            @"playMode": @(cfg.playMode),
        },
        @"dispatched": @(__atomic_load_n(&gHapticsDispatched, __ATOMIC_RELAXED)),
        @"errors": @(__atomic_load_n(&gHapticsErrors, __ATOMIC_RELAXED)),
        @"kernel": hapticsReadSysctlStatus(),
    };
}

static void *hapticsUdpLoop(void *arg __unused) {
    @autoreleasepool {
        int ufd = socket(AF_INET, SOCK_DGRAM, 0);
        if (ufd < 0) {
            consoleLog("APPINSTD-HAPTICS: udp socket failed errno=%d", errno);
            return NULL;
        }
        int one = 1;
        setsockopt(ufd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in uaddr;
        memset(&uaddr, 0, sizeof(uaddr));
        uaddr.sin_family = AF_INET;
        uaddr.sin_port = htons(ELDEN_HAPTICS_UDP_PORT);
        uaddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(ufd, (struct sockaddr *)&uaddr, sizeof(uaddr)) != 0) {
            consoleLog("APPINSTD-HAPTICS: bind 127.0.0.1:%u failed errno=%d", ELDEN_HAPTICS_UDP_PORT, errno);
            close(ufd);
            return NULL;
        }
        consoleLog("APPINSTD-HAPTICS: UDP bridge ready on 127.0.0.1:%u (en=%d kbd=%d str=%d ch=%d mode=%d)",
                   ELDEN_HAPTICS_UDP_PORT, gHapticsCfg.enabled, gHapticsCfg.keyboardEnabled,
                   gHapticsCfg.strength, gHapticsCfg.channel, gHapticsCfg.playMode);
        char pkt[65];
        for (;;) {
            ssize_t r = recvfrom(ufd, pkt, sizeof(pkt) - 1, 0, NULL, NULL);
            if (r <= 0) {
                if (r < 0 && errno == EINTR) continue;
                usleep(10000);
                continue;
            }
            pkt[r] = '\0';
            @autoreleasepool {
                (void)hapticsHandleCommand(pkt);
            }
        }
    }
    return NULL;
}

static void hapticsBridgeInit(void) {
    pthread_mutex_lock(&gHapticsLock);
    gHapticsCfg = eldenHapticsLoadConfig();
    if (![NSFileManager.defaultManager fileExistsAtPath:@ELDEN_HAPTICS_PLIST]) {
        hapticsPersistConfigLocked();
    }
    int pm = gHapticsCfg.playMode;
    pthread_mutex_unlock(&gHapticsLock);

    char mcmd[16];
    snprintf(mcmd, sizeof(mcmd), "play:%d", pm);
    (void)hapticsWriteSysctl(mcmd);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_create(&th, &attr, hapticsUdpLoop, NULL);
    pthread_attr_destroy(&attr);
}

'''
    src = src.replace(fn_anchor, haptics_code + fn_anchor, 1)

    route_anchor = '        if ([method isEqualToString:@"POST"] && ([path isEqualToString:@"/pm"] || [path isEqualToString:@"/local/pm"])) {\n            handlePmCmd(fd, bodyPre, bodyPreLen, headers, query);\n            free(hdrBuf);\n            close(fd);\n            return NULL;\n        }'
    assert src.count(route_anchor) == 1
    route_add = '''
        if ([path isEqualToString:@"/haptics"] || [path isEqualToString:@"/local/haptics"]) {
            if ([method isEqualToString:@"GET"]) {
                sendJson(fd, 200, "OK", hapticsBuildStatusDict());
            } else if ([method isEqualToString:@"POST"]) {
                NSString *cmd = queryParam(query, @"cmd");
                int rc = cmd.length ? hapticsHandleCommand(cmd.UTF8String) : EINVAL;
                NSMutableDictionary *resp = [hapticsBuildStatusDict() mutableCopy];
                resp[@"ok"] = @(rc == 0);
                resp[@"rc"] = @(rc);
                sendJson(fd, rc == 0 ? 200 : 400, rc == 0 ? "OK" : "Bad Request", resp);
            } else {
                sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
            }
            free(hdrBuf);
            close(fd);
            return NULL;
        }'''
    src = src.replace(route_anchor, route_anchor + route_add, 1)

    listen_anchor = '        consoleLog("APPINSTD: listening :%u (127.0.0.1/::1 open; LAN token=%s)", kListenPort, gBootToken);'
    assert src.count(listen_anchor) == 1
    src = src.replace(listen_anchor, listen_anchor + '\n        hapticsBridgeInit();', 1)
    return src


def main() -> int:
    apply_v30 = load_enhancer(APPSYNC / 'build-appsync-v30.py', 'apply_v30_appinstd_enhancements')
    apply_v31 = load_enhancer(APPSYNC / 'build-appsync-v31.py', 'apply_v31_mem_enhancements')
    apply_v32 = load_enhancer(APPSYNC / 'build-appsync-v32.py', 'apply_v32_pm_enhancements')

    if DST_OUT.exists():
        shutil.rmtree(DST_OUT)
    shutil.copytree(SRC_OUT, DST_OUT)

    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], capture=True).stdout.strip()
    base_flags = [
        '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-fobjc-arc', '-O2',
        '-Wall', '-Wextra', '-Werror', '-framework', 'Foundation',
    ]
    meta_path = DST_OUT / 'appsync-overlay.json'
    meta = json.loads(meta_path.read_text())

    with tempfile.TemporaryDirectory(prefix='elden-v34-') as tmp_str:
        tmp = Path(tmp_str)

        # 1. Rebuild UniXNUAppSync.dylib (Foundation ONLY + BacklightMode + EldenDisplayCompat + EldenHapticsSpringBoard)
        dylib_dst = DST_OUT / 'lib/UniXNUAppSync.dylib'
        run([
            'xcrun', 'clang', *base_flags, '-dynamiclib',
            UPSTREAM_APPSYNC / 'AppSync.m', UPSTREAM_APPSYNC / 'Signing.m',
            UPSTREAM_APPSYNC / 'BacklightMode.m',
            APPSYNC / 'EldenDisplayCompat.m',
            APPSYNC / 'EldenHapticsSpringBoard.m',
            '-install_name', '/usr/lib/UniXNUAppSync.dylib',
            '-Wl,-reexport_framework,Foundation',
            '-Wl,-compatibility_version,300',
            '-Wl,-current_version,5027.1.8',
            '-o', dylib_dst,
        ])
        run(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--digest-algorithm', 'sha256',
             '--identifier', 'org.unixnu.appsync', dylib_dst])
        run(['codesign', '--verify', '--strict', dylib_dst])
        dylib_raw = dylib_dst.read_bytes()
        for tok in (b'initBLControl:', b'physical brightness control selected', b'_bypassesClassicMode', b'play:selection'):
            assert tok in dylib_raw, f'missing {tok!r} in UniXNUAppSync.dylib'
        dylib_otool = run(['otool', '-L', dylib_dst], capture=True).stdout
        assert 'UIKit.framework' not in dylib_otool, f'UniXNUAppSync.dylib must not link UIKit:\n{dylib_otool}'
        dd = codesign_details(dylib_dst)
        meta['files']['lib/UniXNUAppSync.dylib'].update({**dd, 'sha256': sha256(dylib_dst), 'bytes': len(dylib_raw)})
        meta['signatures']['UniXNUAppSync.dylib'] = dd['cdhash']
        for e in meta['appsync_entries']:
            if e['rel'] == 'lib/UniXNUAppSync.dylib':
                e['sha256'] = sha256(dylib_dst)
                e['bytes'] = len(dylib_raw)

        # 2. Rebuild unixnu-appinstd (RC4 + v30 + v31 + v32 + v34 haptics UDP & /haptics)
        src_copy = tmp / 'unixnu-appinstd.m'
        shutil.copy2(APPSYNC / 'unixnu-appinstd.m', src_copy)
        run(['patch', '-p1', '--fuzz=0', '-i', str(RC4_PATCH)], cwd=tmp)
        text = apply_v30(src_copy.read_text())
        text = apply_v31(text)
        text = apply_v32(text)
        text = apply_v34_haptics_enhancements(text)
        src_copy.write_text(text)

        appinstd_dst = DST_OUT / 'libexec/unixnu-appinstd'
        run([
            'xcrun', 'clang', *base_flags,
            '-framework', 'IOSurface', '-framework', 'ImageIO',
            '-framework', 'CoreGraphics', '-framework', 'QuartzCore',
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
            '--entitlements', ent, appinstd_dst,
        ])
        run(['codesign', '--verify', '--strict', appinstd_dst])
        app_raw = appinstd_dst.read_bytes()
        for tok in (b'/pm', b'/klog', b'/hwstatus', b'/haptics', b'APPINSTD-HAPTICS:', b'kern.elden_haptics'):
            assert tok in app_raw, f'missing {tok!r} in unixnu-appinstd'
        ad = codesign_details(appinstd_dst)
        meta['files']['libexec/unixnu-appinstd'].update({**ad, 'sha256': sha256(appinstd_dst), 'bytes': len(app_raw)})
        meta['signatures']['unixnu-appinstd'] = ad['cdhash']
        for e in meta['appsync_entries']:
            if e['rel'] == 'libexec/unixnu-appinstd':
                e['sha256'] = sha256(appinstd_dst)
                e['bytes'] = len(app_raw)

        # 3. Build SoundsAndHaptics.bundle overlay (EldenHapticsSettings.dylib + LC_LOAD_DYLIB)
        sh_stage = tmp / 'SoundsAndHaptics.bundle'
        shutil.copytree(OS_ROOT / SOUNDS_BUNDLE, sh_stage)
        sh_exec = sh_stage / 'SoundsAndHaptics'
        assert sha256(sh_exec) == SOUNDS_DONOR_SHA, f'SoundsAndHaptics donor SHA mismatch: {sha256(sh_exec)}'
        sh_dylib = sh_stage / 'EldenHapticsSettings.dylib'
        run([
            'xcrun', 'clang', *base_flags, '-framework', 'UIKit', '-fvisibility=hidden',
            '-dynamiclib', '-install_name', HAPTICS_SETTINGS_DEP[:-1].decode(),
            '-current_version', '1',
            HAPTICS_UI / 'EldenHapticsSettings.m', '-o', sh_dylib,
        ])
        sh_data = bytearray(sh_exec.read_bytes())
        magic, cpu, sub, kind, ncmds, cmd_bytes, _, _ = struct.unpack_from('<8I', sh_data)
        assert (magic, cpu, sub, kind) == (0xFEEDFACF, 0x100000C, 0x80000002, 8)
        cmds_end = 32 + cmd_bytes
        lc_size = (24 + len(HAPTICS_SETTINGS_DEP) + 7) & ~7
        assert not any(sh_data[cmds_end:cmds_end + lc_size]), 'SoundsAndHaptics lacks header padding'
        sh_data[cmds_end:cmds_end + lc_size] = (
            struct.pack('<6I', 0xC, lc_size, 24, 0, 0x10000, 0x10000) + HAPTICS_SETTINGS_DEP
        ).ljust(lc_size, b'\0')
        struct.pack_into('<2I', sh_data, 16, ncmds + 1, cmd_bytes + lc_size)
        sh_exec.write_bytes(sh_data)
        run(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--digest-algorithm', 'sha256',
             '--identifier', 'org.unixnu.elden.haptics-settings', sh_dylib])
        run(['codesign', '--verify', '--strict', sh_dylib])
        run(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--digest-algorithm', 'sha256', sh_stage])
        run(['codesign', '--verify', '--strict', sh_stage])

        sh_out = DST_OUT / 'sounds-haptics'
        (sh_out / '_CodeSignature').mkdir(parents=True, exist_ok=True)
        shutil.copy2(sh_exec, sh_out / 'SoundsAndHaptics')
        shutil.copy2(sh_dylib, sh_out / 'EldenHapticsSettings.dylib')
        shutil.copy2(sh_stage / '_CodeSignature/CodeResources', sh_out / '_CodeSignature/CodeResources')

        # Register 3 overlay entries + 2 trust signatures (cc=0)
        sh_files = [
            ('sounds-haptics/EldenHapticsSettings.dylib', '0o755'),
            ('sounds-haptics/SoundsAndHaptics', '0o755'),
            ('sounds-haptics/_CodeSignature/CodeResources', '0o644'),
        ]
        meta['appsync_entries'] = [e for e in meta['appsync_entries'] if not e['rel'].startswith('sounds-haptics/')]
        for rel, mode in sh_files:
            fp = DST_OUT / rel
            meta['appsync_entries'].append({
                'name': 'appsync/' + rel,
                'rel': rel,
                'mode': mode,
                'bytes': fp.stat().st_size,
                'sha256': sha256(fp),
            })
        d_dy = codesign_details(sh_out / 'EldenHapticsSettings.dylib')
        d_bn = codesign_details(sh_out / 'SoundsAndHaptics')
        meta['signatures']['EldenHapticsSettings.dylib'] = d_dy['cdhash']
        meta['signatures']['SoundsAndHaptics.bundle'] = d_bn['cdhash']
        meta['trust_categories']['EldenHapticsSettings.dylib'] = 0
        meta['trust_categories']['SoundsAndHaptics.bundle'] = 0
        meta['files']['sounds-haptics/EldenHapticsSettings.dylib'] = {
            **d_dy, 'sha256': sha256(sh_out / 'EldenHapticsSettings.dylib'),
            'bytes': (sh_out / 'EldenHapticsSettings.dylib').stat().st_size, 'constraint_category': 0,
        }
        meta['files']['sounds-haptics/SoundsAndHaptics'] = {
            **d_bn, 'sha256': sha256(sh_out / 'SoundsAndHaptics'),
            'bytes': (sh_out / 'SoundsAndHaptics').stat().st_size, 'constraint_category': 0,
        }

    meta_path.write_text(json.dumps(meta, indent=2) + '\n')
    print(f"PASS: built out-24b156-v34 ({len(meta['appsync_entries'])} entries, {len(meta['signatures'])} signatures):")
    print("  signatures:", sorted(meta['signatures'].keys()))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

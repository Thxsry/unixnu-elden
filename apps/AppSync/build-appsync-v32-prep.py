#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build isolated security-hardened appsync/out-24b156-v32-prep from out-24b156-v31:
  - Preserves all v31 features (DPU latched /shot, AVSystemController /hwstatus,
    authenticated POST /input, POST /reboot-fastboot, GET /mem, GET /cbstatus,
    fskitd restored for LIFS/microSD, -prngseedd, hardened BlueTool).
  - Security fixes in unixnu-appinstd:
      (a) NEVER prints full plaintext LAN token to /dev/console or NSLog (redacted
          in startup log); adds strictly loopback-only GET /local/token endpoint.
      (b) Defaults to loopback-only binding (127.0.0.1:8080 + [::1]:8080 via poll())
          on RELEASE kernels (or when compiled with -DELDEN_APPINSTD_LOOPBACK_DEFAULT=1),
          requiring explicit opt-in via root-owned /private/var/db/unixnu-appinstd.lan-enable
          or boot-arg appinstd-lan=1. Supports appinstd-lan=0 kill-switch on DEV too.
      (c) Properly 4K ad-hoc signed (--pagesize 4096 --digest-algorithm sha256 --timestamp=none).
  - Exports the full merged hardened source to out-24b156-v32-prep/unixnu-appinstd-v32.m
    (not added to appsync_entries so system.gpuaddon payload stays binary-clean).
Strictly READ-ONLY against out-24b156-v31, out-24b156-v30, out-24b156-rc4, and unixnu-appinstd.m.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import plistlib
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

PROJECT = Path('<WORKSPACE>')
APPSYNC = PROJECT / 'artifacts/24b156/appsync'
SRC_OUT = APPSYNC / 'out-24b156-v31'
DST_OUT = APPSYNC / 'out-24b156-v32-prep'
RC4_PATCH = PROJECT / 'artifacts/24b156/elden-boot-app-v2/patches/0001-appinstd-haptics-and-hwstatus.patch'


def sha256(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def run(cmd, capture=False, **kw):
    return subprocess.run([str(x) for x in cmd], check=True, capture_output=capture, text=capture, **kw)


def load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def apply_v32_security_hardening(src: str) -> str:
    # 1. Add <poll.h> header for dual loopback-only listening sockets (127.0.0.1 + ::1)
    old_inc = '#import <sys/socket.h>'
    new_inc = '#import <poll.h>\n#import <sys/socket.h>'
    assert src.count(old_inc) == 1, 'sys/socket.h anchor not found'
    src = src.replace(old_inc, new_inc, 1)

    # 2. Add global gLanEnabled flag + security helpers next to gBootToken
    old_tok_decl = 'static char gBootToken[13];'
    new_tok_decl = '''static char gBootToken[13];
static bool gLanEnabled = false;
static const char *kLanOptInPath = "/private/var/db/unixnu-appinstd.lan-enable";
static const char *kLanOptOutPath = "/private/var/db/unixnu-appinstd.lan-disable";'''
    assert src.count(old_tok_decl) == 1, 'gBootToken anchor not found'
    src = src.replace(old_tok_decl, new_tok_decl, 1)

    # 3. Update header comment so it truthfully reflects masked serial logging & loopback default
    src = src.replace(
        '// LAN connections require a random token (made once, kept in /private/var/db) printed to /dev/console each start.',
        '// RELEASE kernels bind loopback-only by default unless opted in; LAN token is never printed on /dev/console (read via loopback GET /local/token).',
    )

    # 4. Add strictly loopback-only GET /local/token endpoint inside /local/* router
    old_local_status = '''            if ([path isEqualToString:@"/local/status"]) {
                if ([method isEqualToString:@"GET"]) {
                    sendJson(fd, 200, "OK", buildLocalStatus());
                } else {
                    sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
                }'''
    new_local_status = old_local_status + '''
            } else if ([path isEqualToString:@"/local/token"]) {
                if ([method isEqualToString:@"GET"]) {
                    sendJson(fd, 200, "OK", @{
                        @"ok": @YES,
                        @"token": @(gBootToken),
                        @"lan_enabled": @(gLanEnabled),
                        @"bind_mode": gLanEnabled ? @"lan+loopback" : @"loopback-only",
                    });
                } else {
                    sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
                }'''
    assert src.count(old_local_status) == 1, '/local/status route anchor not found'
    src = src.replace(old_local_status, new_local_status, 1)

    # 5. Defense-in-depth: reject non-loopback requests whenever LAN mode is disabled
    old_auth = '''        NSString *suppliedToken = headers[@"x-token"] ?: queryParam(query, @"token");
        if (!isLoopback && !tokenEquals(suppliedToken.UTF8String)) {'''
    new_auth = '''        if (!isLoopback && !gLanEnabled) {
            sendJson(fd, 403, "Forbidden", @{@"ok": @NO, @"error": @"lan_disabled"});
            free(hdrBuf);
            close(fd);
            return NULL;
        }

        NSString *suppliedToken = headers[@"x-token"] ?: queryParam(query, @"token");
        if (!isLoopback && !tokenEquals(suppliedToken.UTF8String)) {'''
    assert src.count(old_auth) == 1, 'LAN auth check anchor not found'
    src = src.replace(old_auth, new_auth, 1)

    # 6. Replace bind/listen + plaintext serial token log in main() with RELEASE loopback-only default
    #    and masked/redacted console logging (zero plaintext token on serial console or NSLog).
    old_main_net = '''        int srv = -1;
        int one = 1;
        int zero = 0;
        int srv6 = socket(AF_INET6, SOCK_STREAM, 0);
        if (srv6 >= 0) {
            setsockopt(srv6, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            setsockopt(srv6, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
            struct sockaddr_in6 addr6;
            memset(&addr6, 0, sizeof(addr6));
            addr6.sin6_family = AF_INET6;
            addr6.sin6_port = htons(kListenPort);
            addr6.sin6_addr = in6addr_any;
            if (bind(srv6, (struct sockaddr *)&addr6, sizeof(addr6)) == 0 && listen(srv6, 16) == 0) {
                srv = srv6;
            } else {
                close(srv6);
            }
        }
        if (srv < 0) {
            srv = socket(AF_INET, SOCK_STREAM, 0);
            if (srv < 0) {
                consoleLog("APPINSTD: socket failed errno=%d", errno);
                return 1;
            }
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
        }

        consoleLog("APPINSTD: listening :%u (127.0.0.1/::1 open; LAN token=%s)", kListenPort, gBootToken);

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
            if (pthread_create(&th, &attr, handleClient, ctx) != 0) {
                close(cfd);
                free(ctx);
            }
            pthread_attr_destroy(&attr);
        }'''

    new_main_net = '''        // Policy: RELEASE kernels (and ELDEN_APPINSTD_LOOPBACK_DEFAULT builds) bind loopback-only
        // unless an explicit opt-in is present (root-owned regular file /private/var/db/unixnu-appinstd.lan-enable,
        // boot-arg appinstd-lan=1, or env APPINSTD_LAN=1). appinstd-lan=0 or lan-disable forces loopback-only.
        bool isReleaseKernel = false;
        {
            NSString *kver = readSysctlString("kern.version");
            if ([kver containsString:@"RELEASE_"] ||
                (![kver containsString:@"DEVELOPMENT_"] && ![kver containsString:@"DEBUG_"])) {
                isReleaseKernel = true;
            }
        }
        bool lanDefault = !isReleaseKernel;
#if defined(ELDEN_APPINSTD_LOOPBACK_DEFAULT) && ELDEN_APPINSTD_LOOPBACK_DEFAULT
        lanDefault = false;
#endif
        NSString *bootArgsStr = readSysctlString("kern.bootargs");
        NSString *paddedArgs = [NSString stringWithFormat:@" %@ ", bootArgsStr ?: @""];
        bool lanOptInFile = false;
        bool lanOptOutFile = false;
        {
            struct stat st;
            if (lstat(kLanOptInPath, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0) {
                lanOptInFile = true;
            }
            if (lstat(kLanOptOutPath, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0) {
                lanOptOutFile = true;
            }
        }
        const char *envLan = getenv("APPINSTD_LAN");
        bool lanMode = lanDefault;
        if (lanOptInFile || (envLan && strcmp(envLan, "1") == 0)) lanMode = true;
        if (lanOptOutFile || (envLan && strcmp(envLan, "0") == 0)) lanMode = false;
        if ([paddedArgs containsString:@" appinstd-lan=1 "]) lanMode = true;
        if ([paddedArgs containsString:@" appinstd-lan=0 "]) lanMode = false;
        gLanEnabled = lanMode;

        int listenFds[2] = {-1, -1};
        int listenCount = 0;
        int one = 1;
        int zero = 0;

        if (gLanEnabled) {
            int srv = -1;
            int srv6 = socket(AF_INET6, SOCK_STREAM, 0);
            if (srv6 >= 0) {
                setsockopt(srv6, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
                setsockopt(srv6, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
                struct sockaddr_in6 addr6;
                memset(&addr6, 0, sizeof(addr6));
                addr6.sin6_family = AF_INET6;
                addr6.sin6_port = htons(kListenPort);
                addr6.sin6_addr = in6addr_any;
                if (bind(srv6, (struct sockaddr *)&addr6, sizeof(addr6)) == 0 && listen(srv6, 16) == 0) {
                    srv = srv6;
                } else {
                    close(srv6);
                }
            }
            if (srv < 0) {
                srv = socket(AF_INET, SOCK_STREAM, 0);
                if (srv < 0) {
                    consoleLog("APPINSTD: socket failed errno=%d", errno);
                    return 1;
                }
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
            }
            listenFds[listenCount++] = srv;
        } else {
            // Loopback-only mode: explicitly bind 127.0.0.1:8080 and (best-effort) [::1]:8080.
            int srv4 = socket(AF_INET, SOCK_STREAM, 0);
            if (srv4 >= 0) {
                setsockopt(srv4, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
                struct sockaddr_in addr4;
                memset(&addr4, 0, sizeof(addr4));
                addr4.sin_family = AF_INET;
                addr4.sin_port = htons(kListenPort);
                addr4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                if (bind(srv4, (struct sockaddr *)&addr4, sizeof(addr4)) == 0 && listen(srv4, 16) == 0) {
                    listenFds[listenCount++] = srv4;
                } else {
                    close(srv4);
                }
            }
            int srv6 = socket(AF_INET6, SOCK_STREAM, 0);
            if (srv6 >= 0) {
                setsockopt(srv6, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
                setsockopt(srv6, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
                struct sockaddr_in6 addr6;
                memset(&addr6, 0, sizeof(addr6));
                addr6.sin6_family = AF_INET6;
                addr6.sin6_port = htons(kListenPort);
                addr6.sin6_addr = in6addr_loopback;
                if (bind(srv6, (struct sockaddr *)&addr6, sizeof(addr6)) == 0 && listen(srv6, 16) == 0) {
                    listenFds[listenCount++] = srv6;
                } else {
                    close(srv6);
                }
            }
            if (listenCount == 0) {
                consoleLog("APPINSTD: loopback bind/listen :%u failed errno=%d", kListenPort, errno);
                return 1;
            }
        }

        // Security: NEVER print plaintext LAN token to /dev/console or syslog.
        // Local callers can fetch it over loopback via GET /local/token (or root-only token file).
        consoleLog("APPINSTD: listening :%u (mode=%s; token=REDACTED; loopback GET /local/token)",
                   kListenPort, gLanEnabled ? "lan+loopback" : "loopback-only");

        for (;;) {
            struct pollfd pfds[2];
            for (int i = 0; i < listenCount; ++i) {
                pfds[i].fd = listenFds[i];
                pfds[i].events = POLLIN;
                pfds[i].revents = 0;
            }
            int pr = poll(pfds, (nfds_t)listenCount, -1);
            if (pr < 0) {
                if (errno == EINTR) continue;
                usleep(50000);
                continue;
            }
            for (int i = 0; i < listenCount; ++i) {
                if (!(pfds[i].revents & POLLIN)) continue;
                struct sockaddr_storage peer;
                socklen_t peerLen = sizeof(peer);
                int cfd = accept(listenFds[i], (struct sockaddr *)&peer, &peerLen);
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
                if (pthread_create(&th, &attr, handleClient, ctx) != 0) {
                    close(cfd);
                    free(ctx);
                }
                pthread_attr_destroy(&attr);
            }
        }'''
    assert src.count(old_main_net) == 1, 'main() socket/log block anchor not found'
    src = src.replace(old_main_net, new_main_net, 1)

    # Sanity check: ensure no consoleLog/NSLog call references gBootToken anywhere in merged source
    for ln, line in enumerate(src.splitlines(), 1):
        if ('consoleLog' in line or 'NSLog' in line) and 'gBootToken' in line:
            raise AssertionError(f'gBootToken still logged on line {ln}: {line}')
    return src


def codesign_verify_4k(path: Path) -> str:
    run(['codesign', '--verify', '--strict', path])
    det = run(['codesign', '-d', '--verbose=4', path], capture=True).stderr
    assert re.search(r'^Page size=4096$', det, re.M), det
    assert re.search(r'^Hash type=sha256', det, re.M), det
    assert not re.search(r'^(Signed Time|Timestamp)=', det, re.M) or re.search(r'^Timestamp=none$', det, re.M), det
    m = re.search(r'^CDHash=([a-f0-9]{40})$', det, re.M)
    assert m, det
    return m.group(1)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--force-loopback-default', action='store_true',
                    help='Compile with -DELDEN_APPINSTD_LOOPBACK_DEFAULT=1 (loopback-only default even on DEV)')
    args = ap.parse_args()

    orig_src_sha = sha256(APPSYNC / 'unixnu-appinstd.m')
    orig_v31_meta_sha = sha256(SRC_OUT / 'appsync-overlay.json')

    v30_mod = load_module('build_appsync_v30', APPSYNC / 'build-appsync-v30.py')
    v31_mod = load_module('build_appsync_v31', APPSYNC / 'build-appsync-v31.py')

    if DST_OUT.exists():
        shutil.rmtree(DST_OUT)
    shutil.copytree(SRC_OUT, DST_OUT)

    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], capture=True).stdout.strip()
    meta_path = DST_OUT / 'appsync-overlay.json'
    meta = json.loads(meta_path.read_text())

    with tempfile.TemporaryDirectory(prefix='elden-appinstd-v32-prep-') as tmp_str:
        tmp = Path(tmp_str)
        src_copy = tmp / 'unixnu-appinstd.m'
        shutil.copy2(APPSYNC / 'unixnu-appinstd.m', src_copy)
        run(['patch', '-p1', '--fuzz=0', '-i', str(RC4_PATCH)], cwd=tmp)
        text = v30_mod.apply_v30_appinstd_enhancements(src_copy.read_text())
        text = v31_mod.apply_v31_mem_enhancements(text)
        text = apply_v32_security_hardening(text)
        src_copy.write_text(text)

        # Save the full clean merged source alongside the candidate (not packed into gpuaddon)
        (DST_OUT / 'unixnu-appinstd-v32.m').write_text(text)

        dst_bin = DST_OUT / 'libexec/unixnu-appinstd'
        compile_cmd = [
            'xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
            '-fobjc-arc', '-O2', '-Wall', '-Wextra', '-Werror',
        ]
        if args.force_loopback_default:
            compile_cmd.append('-DELDEN_APPINSTD_LOOPBACK_DEFAULT=1')
        compile_cmd += [
            '-framework', 'Foundation', '-framework', 'IOSurface', '-framework', 'ImageIO',
            '-framework', 'CoreGraphics', '-framework', 'QuartzCore',
            src_copy, '-o', dst_bin,
        ]
        run(compile_cmd)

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
            '--digest-algorithm=sha256', '--timestamp=none',
            '--identifier', 'org.unixnu.appinstd',
            '--entitlements', ent, dst_bin,
        ])
        cdhash = codesign_verify_4k(dst_bin)

        bin_bytes = dst_bin.read_bytes()
        assert b'LAN token=%s' not in bin_bytes, 'Plaintext LAN token format string leaked into binary!'
        for tok in (
            b'token=REDACTED',
            b'/local/token',
            b'unixnu-appinstd.lan-enable',
            b'appinstd-lan=1',
            b'appinstd-lan=0',
            b'loopback-only',
            b'lan_disabled',
            b'RELEASE_',
            b'/local/haptics',
            b'/local/hwstatus',
            b'/mem',
            b'/cbstatus',
            b'/input',
        ):
            assert tok in bin_bytes, f'missing expected security/v31 token {tok!r} in unixnu-appinstd'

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

    # Verify every file referenced in appsync-overlay.json matches its recorded SHA-256
    for group in (meta['appsync_entries'], meta['wifi_xpc_override']['entries']):
        for item in group:
            p = DST_OUT / item['rel']
            assert p.is_file(), f'missing {p}'
            assert sha256(p) == item['sha256'], f'sha256 mismatch for {p}'

    assert sha256(APPSYNC / 'unixnu-appinstd.m') == orig_src_sha
    assert sha256(SRC_OUT / 'appsync-overlay.json') == orig_v31_meta_sha
    print('PASS: appsync/out-24b156-v32-prep built & 4K-signed (sha256, timestamp=none):')
    print(f'  unixnu-appinstd CDHash={cdhash} ({len(bin_bytes)} B, sha256={digest[:16]}...)')
    print('  verified: zero plaintext token on serial, loopback GET /local/token, RELEASE loopback-only default')
    print(f'  overlay entries verified: {len(meta["appsync_entries"])} appsync + {len(meta["wifi_xpc_override"]["entries"])} wifi_xpc')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

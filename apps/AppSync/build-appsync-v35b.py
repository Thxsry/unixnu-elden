#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build isolated appsync/out-24b156-v35b (Round 35b Userspace Stock-Cleanup & Camera P3):
  - Strictly READ-ONLY against out-24b156-v34/, out-24b156-v35/, and UniXNU-upstream/*.
  - Rebuilds UniXNUAppSync.dylib WITHOUT redundant EldenDisplayCompat.m (text_fixup 36,661937c
    already covers it 100%). Keeps AppSync.m + Signing.m + BacklightMode.m + EldenHapticsSpringBoard.m
    by default, or drops BacklightMode.m + libexec/backboardd in one command via --no-backboardd-inject.
  - Compiles & 4K-signs /usr/libexec/EldenCamAssistant from updated R35b EldenCamAssistant.m
    (exports CMIOExtensionPropertyStreamPosition Back=1/Front=2, StreamDeviceHasWideCamera,
    DeviceCanBeDefaultInputDevice, DeviceManufacturer, DeviceNameNonLocalized).
  - Builds xpc/launchd.plist cleanly from stock 24B156 launchd.plist:
      * Restores stock com.apple.prngseedd.plist (and preserves stock com.apple.filesystems.fskitd.plist)
      * Keeps ONLY 1 stock modification: com.apple.BlueTool.plist -> /usr/libexec/elden-bluetool
      * Adds ONLY 3 daemon jobs: org.unixnu.appinstd, org.unixnu.wifi.supplicant,
        com.apple.cmio.eldencamassistant
      * Records truthful audit metadata in appsync-overlay.json (original_entries_preserved=false,
        accurate modified_stock_entries and removed_stock_entries=[]).
  - Rebuilds hardened /usr/libexec/unixnu-appinstd (RC4 + v30 + v31 + v32 + v34 haptics + v35 camera/
    AVCapture + __TEXT,__info_plist with NSCameraUsageDescription + R35b security hardening:
      * Removes /token leak completely (including fetch('/token') in kIndexHtml)
      * Requires bearer token on BOTH loopback and LAN for all dangerous endpoints (/install,
        /uninstall, /input, /shot, /reboot-fastboot, /local/*, /pm, /klog, /cam/*, etc.)
      * Keeps unauthenticated GET /health, loopback POST /relay (capped), and loopback UDP
        127.0.0.1:18081 haptics dispatcher working cleanly
      * Redacts persistent bearer token from /dev/console & NSLog on subsequent boots while still
        emitting initial token once on first-ever fresh Data volume creation).
"""
from __future__ import annotations

import os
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

PROJECT = Path(os.environ.get('ELDEN_PROJECT_ROOT', str(Path(__file__).resolve().parents[2])))
UPSTREAM_APPSYNC = PROJECT / 'UniXNU-upstream/scripts/appsync'
APPSYNC = PROJECT / 'artifacts/24b156/appsync'
CAM_P3 = PROJECT / 'artifacts/24b156/camera-p3'
SRC_OUT = APPSYNC / 'out-24b156-v34'
DEFAULT_DST_OUT = APPSYNC / 'out-24b156-v35b'
DEFAULT_STOCK_LAUNCHD = Path(os.environ.get('ELDEN_OS_ROOT', '/tmp/elden-24b156-os')) / 'System/Library/xpc/launchd.plist'
STOCK_LAUNCHD_SHA256 = 'f6c0980a7a10fdb284244fe79dd5e22cf608ce262aebed3f0075baf5bc3fae57'
RC4_PATCH = PROJECT / 'artifacts/24b156/elden-boot-app-v2/patches/0001-appinstd-haptics-and-hwstatus.patch'
MACHO_MAGICS = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf')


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


def apply_v35b_security_hardening(src: str) -> str:
    # 1. Allow authenticated loopback /local/* routes added by v31/v32/v35 (/local/mem, /local/cbstatus,
    #    /local/pm, /local/klog, /local/cam/*) to fall through instead of hitting dead-code 404 inside the
    #    early /local/* block (both isLoopback and hasValidToken have ALREADY been enforced above!).
    old_local_block = '''            if ([path isEqualToString:@"/local/status"]) {'''
    new_local_block = '''            bool localHandled = true;
            if ([path isEqualToString:@"/local/status"]) {'''
    assert src.count(old_local_block) == 1, '/local/status anchor not found'
    src = src.replace(old_local_block, new_local_block, 1)

    old_local_tail = '''            } else {
                sendJson(fd, 404, "Not Found", @{@"ok": @NO, @"error": @"not_found"});
            }
            free(hdrBuf);
            close(fd);
            return NULL;
        }'''
    new_local_tail = '''            } else {
                localHandled = false;
            }
            if (localHandled) {
                free(hdrBuf);
                close(fd);
                return NULL;
            }
        }'''
    assert src.count(old_local_tail) == 1, '/local/* tail anchor not found'
    src = src.replace(old_local_tail, new_local_tail, 1)

    # 2. Do NOT print raw bearer token verbatim to /dev/console or NSLog on persistent boots (kept == true).
    #    On first-ever token generation (!kept, wiped Data volume), emit once so automated harnesses can bootstrap.
    old_listen_log = '        consoleLog("APPINSTD: listening :%u (127.0.0.1/::1 open; LAN token=%s)", kListenPort, gBootToken);'
    new_listen_log = '''        if (kept) {
            consoleLog("APPINSTD: listening :%u (token-auth required on loopback+LAN; token=REDACTED, persisted in %s)",
                       kListenPort, kTokenStore);
        } else {
            consoleLog("APPINSTD: listening :%u (token-auth required on loopback+LAN; initial LAN token=%s persisted in %s)",
                       kListenPort, gBootToken, kTokenStore);
        }'''
    assert src.count(old_listen_log) == 1, 'listen consoleLog anchor not found'
    src = src.replace(old_listen_log, new_listen_log, 1)

    # 3. Compile-time security assertions on merged source
    assert '"/token"' not in src and "'/token'" not in src, '/token leak still present in merged source!'
    assert 'if (!isLoopback && !tokenEquals' not in src, 'unauthenticated loopback bypass still present!'
    assert 'hapticsBridgeInit();' in src, 'hapticsBridgeInit() missing!'
    assert 'token=REDACTED' in src, 'token=REDACTED log missing!'
    return src


def build_clean_launchd_plist(
    stock_plist_path: Path,
    daemons_dir: Path,
    dst_plist: Path,
    dst_sig: Path,
) -> tuple[dict, dict]:
    """Construct minimal xpc/launchd.plist from stock 24B156 launchd.plist and return (sig_details, merge_report)."""
    stock_raw = stock_plist_path.read_bytes()
    stock_sha = hashlib.sha256(stock_raw).hexdigest()
    assert stock_sha == STOCK_LAUNCHD_SHA256, (
        f'Stock launchd.plist SHA-256 mismatch: got {stock_sha}, expected {STOCK_LAUNCHD_SHA256}'
    )
    stock = plistlib.loads(stock_raw)
    merged = plistlib.loads(stock_raw)
    jobs = merged['LaunchDaemons']

    # Verify stock com.apple.prngseedd.plist & com.apple.filesystems.fskitd.plist are preserved untouched.
    prng_key = '/System/Library/LaunchDaemons/com.apple.prngseedd.plist'
    fskit_key = '/System/Library/LaunchDaemons/com.apple.filesystems.fskitd.plist'
    assert prng_key in jobs, f'{prng_key} missing from stock launchd.plist'
    assert fskit_key in jobs, f'{fskit_key} missing from stock launchd.plist'

    # Apply ONLY the single required stock daemon override: com.apple.BlueTool -> /usr/libexec/elden-bluetool
    bt_key = '/System/Library/LaunchDaemons/com.apple.BlueTool.plist'
    assert bt_key in jobs, f'{bt_key} missing from stock launchd.plist'
    bt_before = dict(jobs[bt_key])
    bt_changes = {
        'ProgramArguments': ['/usr/libexec/elden-bluetool'],
        'UserName': 'root',
        'EnablePressuredExit': False,
        'EnableTransactions': True,
        'ThrottleInterval': 3,
    }
    jobs[bt_key].update(bt_changes)

    # Add ONLY our 3 owner/extension LaunchDaemons (deterministic order)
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

    # Serialize with Apple plutil binary1 (required by launchd's cached-plist loader) and verify exact diff
    dst_plist.write_bytes(plistlib.dumps(merged, fmt=plistlib.FMT_XML, sort_keys=False))
    run(['plutil', '-convert', 'binary1', dst_plist])
    loaded = plistlib.loads(dst_plist.read_bytes())
    assert loaded == merged, 'launchd.plist binary1 round-trip mismatch!'

    # Exact structural diff assertions vs stock
    for top_k in set(stock.keys()) | set(loaded.keys()):
        if top_k != 'LaunchDaemons':
            assert loaded[top_k] == stock[top_k], f'top-level key {top_k} drifted from stock!'
    sk = set(stock['LaunchDaemons'].keys())
    lk = set(loaded['LaunchDaemons'].keys())
    assert lk - sk == set(added_jobs), f'unexpected added LaunchDaemons: {lk - sk}'
    assert sk - lk == set(), f'unexpected removed stock LaunchDaemons: {sk - lk}'
    modified = sorted(k for k in sk if loaded['LaunchDaemons'][k] != stock['LaunchDaemons'][k])
    assert modified == [bt_key], f'unexpected modified stock LaunchDaemons: {modified}'
    assert loaded['LaunchDaemons'][prng_key] == stock['LaunchDaemons'][prng_key]
    assert loaded['LaunchDaemons'][fskit_key] == stock['LaunchDaemons'][fskit_key]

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
        'job_overrides': {
            'com.apple.BlueTool': bt_changes,
        },
        'serializer': 'Apple plutil binary1',
    }
    return sig_details, merge_report


def verify_all_outputs(dst_out: Path, meta: dict, no_backboardd_inject: bool) -> None:
    # 1. Verify every file in appsync_entries and wifi_xpc_override matches size & SHA-256
    for group_name, group in (
        ('appsync_entries', meta['appsync_entries']),
        ('wifi_xpc_override', meta['wifi_xpc_override']['entries']),
    ):
        for item in group:
            fp = dst_out / item['rel']
            assert fp.is_file(), f'[{group_name}] missing file: {fp}'
            assert fp.stat().st_size == item['bytes'], f'[{group_name}] size mismatch: {fp}'
            assert sha256(fp) == item['sha256'], f'[{group_name}] sha256 mismatch: {fp}'

    # 2. Verify EVERY Mach-O binary in meta['files'] has valid 4K SHA-256 signature & matching CDHash
    stock_sounds_bundle = Path(os.environ.get('ELDEN_OS_ROOT', '/tmp/elden-24b156-os')) / 'System/Library/PreferenceBundles/SoundsAndHaptics.bundle'
    for rel, finfo in meta['files'].items():
        fp = dst_out / rel
        assert fp.is_file(), f'missing signed file: {fp}'
        if rel == 'sounds-haptics/SoundsAndHaptics':
            # Overlay carries only the 3 modified files union-mounted over stock SoundsAndHaptics.bundle;
            # verify strict bundle signature on the reconstructed union bundle + 4K SHA-256 display check.
            det = codesign_details(fp, verify=False)
            if stock_sounds_bundle.is_dir():
                with tempfile.TemporaryDirectory(prefix='elden-sh-verify-') as sh_tmp:
                    stage = Path(sh_tmp) / 'SoundsAndHaptics.bundle'
                    shutil.copytree(stock_sounds_bundle, stage)
                    shutil.copy2(dst_out / 'sounds-haptics/SoundsAndHaptics', stage / 'SoundsAndHaptics')
                    shutil.copy2(dst_out / 'sounds-haptics/EldenHapticsSettings.dylib', stage / 'EldenHapticsSettings.dylib')
                    shutil.copy2(dst_out / 'sounds-haptics/_CodeSignature/CodeResources', stage / '_CodeSignature/CodeResources')
                    run(['codesign', '--verify', '--strict', stage])
        else:
            det = codesign_details(fp)
        assert det['cdhash'] == finfo['cdhash'], f'CDHash mismatch for {rel}: {det} vs {finfo}'
        assert det['identifier'] == finfo['identifier'], f'Identifier mismatch for {rel}'
        assert fp.stat().st_size == finfo['bytes'], f'bytes mismatch for {rel}'
        assert sha256(fp) == finfo['sha256'], f'sha256 mismatch for {rel}'

    # 3. Verify EVERY Mach-O in dst_out (excluding untouched system_executables) is covered & 4K signed
    sys_execs = set(meta.get('system_executables', {}).keys())
    for fp in sorted(dst_out.rglob('*')):
        if not fp.is_file():
            continue
        rel = fp.relative_to(dst_out).as_posix()
        with fp.open('rb') as fh:
            magic = fh.read(4)
        if magic in MACHO_MAGICS:
            if ('appsync/' + rel) in sys_execs:
                continue
            assert rel in meta['files'], f'untracked Mach-O binary in output: {rel}'

    # 4. Verify launchd.plist detached 4K SHA-256 signature
    lp = dst_out / 'xpc/launchd.plist'
    lsig = dst_out / 'xpc/launchd.plist.sig'
    ld = codesign_details(lp, detached=lsig)
    assert ld['cdhash'] == meta['wifi_xpc_override']['launchd_cache_cdhash']

    # 5. Verify backboardd conditional inclusion/exclusion
    bb_path = dst_out / 'libexec/backboardd'
    if no_backboardd_inject:
        assert not bb_path.exists(), 'libexec/backboardd must not exist with --no-backboardd-inject'
        assert 'libexec/backboardd' not in meta['files']
        assert 'backboardd' not in meta['signatures']
        assert 'backboardd' not in meta['trust_categories']
        assert all(e['rel'] != 'libexec/backboardd' for e in meta['appsync_entries'])
    else:
        assert bb_path.is_file()
        assert 'libexec/backboardd' in meta['files']
        assert 'backboardd' in meta['signatures']
        assert meta['trust_categories'].get('backboardd') == 5


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', type=Path, default=DEFAULT_DST_OUT,
                    help='Output directory (default: out-24b156-v35b)')
    ap.add_argument('--stock-launchd-plist', type=Path, default=DEFAULT_STOCK_LAUNCHD,
                    help='Stock 24B156 System/Library/xpc/launchd.plist path')
    ap.add_argument('--no-backboardd-inject', action='store_true',
                    help='Build UniXNUAppSync.dylib without BacklightMode.m and omit patched libexec/backboardd')
    args = ap.parse_args()

    dst_out = args.output.resolve()
    stock_launchd = args.stock_launchd_plist.resolve()
    assert dst_out != (APPSYNC / 'out-24b156-v34').resolve(), 'Refusing to overwrite out-24b156-v34!'
    assert dst_out != (APPSYNC / 'out-24b156-v35').resolve(), 'Refusing to overwrite out-24b156-v35!'
    assert stock_launchd.is_file(), f'Stock launchd.plist not found at {stock_launchd}'

    apply_v30 = load_enhancer(APPSYNC / 'build-appsync-v30.py', 'apply_v30_appinstd_enhancements')
    apply_v31 = load_enhancer(APPSYNC / 'build-appsync-v31.py', 'apply_v31_mem_enhancements')
    apply_v32 = load_enhancer(APPSYNC / 'build-appsync-v32.py', 'apply_v32_pm_enhancements')
    apply_v34 = load_enhancer(APPSYNC / 'build-appsync-v34.py', 'apply_v34_haptics_enhancements')
    apply_v35 = load_enhancer(APPSYNC / 'build-appsync-v35.py', 'apply_v35_camera_enhancements')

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

    # Normalize backboardd constraint_category metadata in files dict if present
    if 'libexec/backboardd' in meta['files']:
        meta['files']['libexec/backboardd'].setdefault('constraint_category', 5)

    with tempfile.TemporaryDirectory(prefix='elden-v35b-') as tmp_str:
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

        # 2. Compile & 4K-sign /usr/libexec/EldenCamAssistant (R35b CMIOExtension LaunchDaemon)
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
        ):
            assert tok in cam_raw, f'missing {tok!r} in EldenCamAssistant'
        cam_nm = run(['nm', '-u', cam_bin], capture=True).stdout
        for sym in (
            '_CMIOExtensionPropertyStreamPosition',
            '_CMIOExtensionPropertyStreamDeviceHasWideCamera',
            '_CMIOExtensionPropertyDeviceCanBeDefaultInputDevice',
            '_CMIOExtensionPropertyDeviceManufacturer',
            '_CMIOExtensionPropertyDeviceNameNonLocalized',
        ):
            assert sym in cam_nm, f'missing CoreMediaIO symbol {sym} in EldenCamAssistant'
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

        # 3. Build clean minimal xpc/launchd.plist from stock 24B156 (restores com.apple.prngseedd.plist)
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

        # 4. Rebuild hardened unixnu-appinstd (hardened base + RC4 + v30..v35 + R35b security hardening)
        src_copy = tmp / 'unixnu-appinstd.m'
        shutil.copy2(APPSYNC / 'unixnu-appinstd.m', src_copy)
        run(['patch', '-p1', '--fuzz=0', '-i', str(RC4_PATCH)], cwd=tmp)
        text = apply_v30(src_copy.read_text())
        text = apply_v31(text)
        text = apply_v32(text)
        text = apply_v34(text)
        text = apply_v35(text)
        text = apply_v35b_security_hardening(text)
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
            b'/cam/status', b'/cam/ctl', b'/cam/snap', b'/cam/devices', b'/cam/avcapture',
            b'APPINSTD-HAPTICS:', b'token=REDACTED', b'NSCameraUsageDescription',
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

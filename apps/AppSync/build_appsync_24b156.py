#!/usr/bin/env python3
"""Build the 24B156 UniXNU AppSync userspace overlay (all user applications + unixnu-appinstd)."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
UPSTREAM_APPSYNC = ROOT / 'UniXNU-upstream/scripts/appsync'
sys.path.insert(0, str(UPSTREAM_APPSYNC))
from macho import add_dylib  # noqa: E402
import signer  # noqa: E402

DYLIB = '/usr/lib/UniXNUAppSync.dylib'
HELPER = (
    'System/Library/PrivateFrameworks/MobileInstallation.framework/XPCServices/'
    'com.apple.MobileInstallationHelperService.xpc'
)
SPRINGBOARD = 'System/Library/CoreServices/SpringBoard.app'
SPRINGBOARD_COPY = 'coreservices/SpringBoard.app'
WIFI_SUPPLICANT_PLIST = ROOT / 'artifacts/24b156/wifi/phase3-userspace/daemons/org.unixnu.wifi.supplicant.plist'
APPINST_SRC = Path(__file__).resolve().parent / 'appinst_24b156.m'
APPINSTD_SRC = Path(__file__).resolve().parent / 'unixnu-appinstd.m'

# Verified iPadOS 27.2.1 (24B156) arm64e OS pins (no backboardd patch needed on Elden).
# Category 5 satisfies LaunchTypeSystemServicePolicy (0x000890BA bit 5) for binaries on
# non-sealed Data bindfs mounts without requiring sealed-rootfs AuthAPFS (which cc=1 enforces).
PINS = {
    'usr/libexec/installd': (
        'libexec/installd',
        '408906e8625f927a9165a13ec07398e4a21f7e1dd60d1ad385d17801bd0fdf06',
        5,
    ),
    HELPER + '/com.apple.MobileInstallationHelperService': (
        'helper/com.apple.MobileInstallationHelperService',
        'd0a25d6cdc5d99471e18895ba050bff23f9f9f94bba7a2843693de5df00a808c',
        5,
    ),
    SPRINGBOARD + '/SpringBoard': (
        'coreservices/SpringBoard.app/SpringBoard',
        'ff41677ffca18709052d945f27709c5928e22ff36269f0fdfbc981b11fd7119c',
        5,
    ),
}
MACHO = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf')


def run(*args, capture=False):
    return subprocess.run(
        [str(arg) for arg in args],
        check=True,
        capture_output=capture,
        text=capture,
    )


def sha(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def details(path: Path) -> dict:
    result = run('codesign', '-d', '--verbose=4', path, capture=True).stderr
    return {
        name: re.search(r'^' + key + r'=(.+)$', result, re.M)[1]
        for name, key in (('cdhash', 'CDHash'), ('identifier', 'Identifier'))
    }


def entitlements(path: Path) -> dict:
    value = run('codesign', '-d', '--entitlements', ':-', path, capture=True).stdout
    return plistlib.loads(value.encode()) if value.strip() else {}


def sign(path: Path, identifier=None, entitlement_file=None):
    options = ['--identifier', identifier] if identifier else ['--preserve-metadata=identifier,entitlements,flags']
    if entitlement_file:
        options += ['--entitlements', str(entitlement_file)]
    run(
        'codesign', '--force', '--sign', '-', '--pagesize', '4096',
        '--digest-algorithm', 'sha256', *options, path,
    )
    run('codesign', '--verify', '--strict', path)


def build(os_root: Path, output: Path):
    output.mkdir(parents=True, exist_ok=True)
    (output / 'appsync-overlay.json').unlink(missing_ok=True)

    # Preflight every pinned OS executable before compiling outputs.
    patched = {
        dest: add_dylib((os_root / source).read_bytes(), DYLIB, pin)
        for source, (dest, pin, _cc) in PINS.items()
    }

    boot_runtime = runpy.run_path(str(ROOT / 'UniXNU-upstream/scripts/build-boot-runtime.py'))

    with tempfile.TemporaryDirectory(prefix='build-appsync-', dir=output) as temporary:
        work = Path(temporary)
        for directory in ('lib', 'libexec', 'helper', SPRINGBOARD_COPY, 'daemons', 'xpc'):
            (work / directory).mkdir(parents=True)

        sdk = run('xcrun', '--sdk', 'iphoneos', '--show-sdk-path', capture=True).stdout.strip()
        flags = [
            '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-fobjc-arc', '-O2',
            '-Wall', '-Wextra', '-Werror', '-framework', 'Foundation',
        ]

        # 1. UniXNUAppSync.dylib (re-exporting 24B156 Foundation 300 / 5027.1.8;
        #    includes BacklightMode.m for backboardd physical BLControl + EldenDisplayCompat.m for SpringBoard)
        run(
            'xcrun', 'clang', *flags, '-dynamiclib',
            UPSTREAM_APPSYNC / 'AppSync.m', UPSTREAM_APPSYNC / 'Signing.m',
            UPSTREAM_APPSYNC / 'BacklightMode.m',
            Path(__file__).resolve().parent / 'EldenDisplayCompat.m',
            '-install_name', DYLIB,
            '-Wl,-reexport_framework,Foundation',
            '-Wl,-compatibility_version,300',
            '-Wl,-current_version,5027.1.8',
            '-o', work / 'lib/UniXNUAppSync.dylib',
        )
        sign(work / 'lib/UniXNUAppSync.dylib', 'org.unixnu.appsync')
        dylib_bytes = (work / 'lib/UniXNUAppSync.dylib').read_bytes()
        assert b'initBLControl:' in dylib_bytes and b'physical brightness control selected' in dylib_bytes
        assert b'_bypassesClassicMode' in dylib_bytes

        # 2. libunixnu-ldid.dylib (from cached Procursus ldid + OpenSSL + libplist)
        signing = signer.build(work / 'lib' / signer.LIBRARY)
        sign(work / 'lib' / signer.LIBRARY, 'org.unixnu.ldid')
        shutil.copytree(Path(signing['cache']) / 'licenses', work / 'libexec/appsync-licenses')

        # 3. unixnu-appinst CLI (InstallCoordination SPI for 24B156)
        run('xcrun', 'clang', *flags, APPINST_SRC, '-o', work / 'libexec/unixnu-appinst')
        appinst_ent = work / 'appinst-entitlements.plist'
        appinst_ent.write_bytes(plistlib.dumps({
            'application-identifier': 'org.unixnu.appinst',
            'platform-application': True,
            'com.apple.private.InstallCoordination.allowed': True,
            'com.apple.private.MobileContainerManager.otherIdLookup': True,
            'com.apple.usermanagerd.persona.fetch': True,
            'com.apple.private.mobileinstall.allowedSPI': [
                'Install', 'InstallForLaunchServices', 'Lookup',
                'UninstallForLaunchServices', 'Browse', 'InstallLocalProvisioned',
            ],
            'com.apple.security.exception.mach-lookup.global-name': [
                'com.apple.mobile.installd',
                'com.apple.installcoordinationd',
            ],
        }))
        sign(work / 'libexec/unixnu-appinst', 'org.unixnu.appinst', appinst_ent)

        # 4. unixnu-appinstd LaunchDaemon (local HTTP uploader on :8080, InstallCoordination SPI)
        run('xcrun', 'clang', *flags, '-framework', 'IOSurface', '-framework', 'ImageIO', '-framework', 'CoreGraphics',
            '-framework', 'QuartzCore', APPINSTD_SRC, '-o', work / 'libexec/unixnu-appinstd')
        appinstd_ent = work / 'appinstd-entitlements.plist'
        appinstd_ent.write_bytes(plistlib.dumps({
            'application-identifier': 'org.unixnu.appinstd',
            'platform-application': True,
            'com.apple.private.InstallCoordination.allowed': True,
            'com.apple.private.MobileContainerManager.otherIdLookup': True,
            'com.apple.usermanagerd.persona.fetch': True,
            # GET /shot renders the whole display (QuartzCore checks global-capture).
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
        sign(work / 'libexec/unixnu-appinstd', 'org.unixnu.appinstd', appinstd_ent)

        # 5. Stage complete helper XPC & SpringBoard.app bundles and apply in-place patched binaries
        for source, dest in ((HELPER, 'helper'), (SPRINGBOARD, SPRINGBOARD_COPY)):
            shutil.copytree(os_root / source, work / dest, dirs_exist_ok=True)
            (work / dest / 'UniXNUAppSync.runtime').write_text('24B156\n')

        originals = {}
        for source, (dest, pin, cc) in PINS.items():
            original, target = os_root / source, work / dest
            before = entitlements(original)
            identity = details(original)['identifier']
            target.write_bytes(patched[dest])
            target.chmod(0o755)
            sign(target)
            if entitlements(target) != before or details(target)['identifier'] != identity:
                raise ValueError('OS entitlements or identifier changed: ' + source)
            originals[source] = dict(sha256=pin, entitlements_preserved=True, constraint_category=cc)

        # Verify all nested untouched Mach-O executables (e.g. SpringBoardDiagnosticExtension) are unchanged.
        signed_relatives = {
            'lib/UniXNUAppSync.dylib': ('UniXNUAppSync.dylib', 0),
            'lib/' + signer.LIBRARY: (signer.LIBRARY, 0),
            'libexec/unixnu-appinst': ('unixnu-appinst', 0),
            'libexec/unixnu-appinstd': ('unixnu-appinstd', 5),
            'libexec/installd': ('installd', 5),
            'helper/com.apple.MobileInstallationHelperService': ('com.apple.MobileInstallationHelperService', 5),
            'coreservices/SpringBoard.app/SpringBoard': ('SpringBoard', 5),
        }
        system_executables = {}
        for original_dir, directory in ((HELPER, 'helper'), (SPRINGBOARD, SPRINGBOARD_COPY)):
            for path in sorted((work / directory).rglob('*')):
                rel = path.relative_to(work).as_posix()
                if not path.is_file() or rel in signed_relatives:
                    continue
                with path.open('rb') as stream:
                    magic = stream.read(4)
                if magic in MACHO:
                    original = os_root / original_dir / path.relative_to(work / directory)
                    if sha(path) != sha(original):
                        raise ValueError('nested system executable changed: ' + rel)
                    system_executables['appsync/' + rel] = sha(original)

        # 6. Merge launchd.plist with BOTH org.unixnu.wifi.supplicant AND org.unixnu.appinstd
        shutil.copy2(WIFI_SUPPLICANT_PLIST, work / 'daemons/org.unixnu.wifi.supplicant.plist')
        (work / 'daemons/org.unixnu.appinstd.plist').write_bytes(plistlib.dumps({
            'Label': 'org.unixnu.appinstd',
            'ProgramArguments': ['/usr/libexec/unixnu-appinstd'],
            'KeepAlive': {'PathState': {DYLIB: True}},
            'ProcessType': 'Interactive',
            'ThrottleInterval': 5,
            'Umask': 18,
            'UserName': 'root',
        }))
        merged_plist = work / 'xpc/launchd.plist'
        merge_report = boot_runtime['merge_launchd_cache'](
            os_root / 'System/Library/xpc/launchd.plist',
            work / 'daemons',
            merged_plist,
        )
        sig_report = boot_runtime['sign_launchd_cache'](merged_plist)
        merged_sig = work / 'xpc/launchd.plist.sig'

        # 7. Inventory every file to be packed into system.gpuaddon under appsync/
        appsync_entries = []
        for directory in ('lib', 'libexec', 'helper', 'coreservices'):
            for path in sorted((work / directory).rglob('*')):
                if path.is_symlink():
                    raise ValueError('unexpected symlink in appsync staging: ' + str(path))
                if not path.is_file():
                    continue
                rel = path.relative_to(work).as_posix()
                addon_name = 'appsync/' + rel
                if len(addon_name.encode()) + 1 > 160:
                    raise ValueError(f'addon path exceeds 160B kernel limit: {addon_name}')
                if len('/private/var/ngpu/elden24b156-XXXXXXXXXXXX/' + addon_name) >= 192:
                    raise ValueError(f'Data path exceeds 192B kernel limit: {addon_name}')
                mode = 0o755 if (path.stat().st_mode & 0o111) else 0o644
                appsync_entries.append({
                    'name': addon_name,
                    'rel': rel,
                    'mode': oct(mode),
                    'bytes': path.stat().st_size,
                    'sha256': sha(path),
                })

        signatures = {}
        trust_categories = {}
        files_meta = {}
        for rel, (sig_key, cc) in signed_relatives.items():
            p = work / rel
            d = details(p)
            signatures[sig_key] = d['cdhash']
            trust_categories[sig_key] = cc
            files_meta[rel] = {**d, 'sha256': sha(p), 'bytes': p.stat().st_size, 'constraint_category': cc}

        report = {
            'target': 'ios27',
            'build': '24B156',
            'scope': 'all-user-bundles',
            'dynamic_user_trust': True,
            'signature_repair': True,
            'originals': originals,
            'files': files_meta,
            'signatures': signatures,
            'trust_categories': trust_categories,
            'system_executables': system_executables,
            'signer': signing,
            'appsync_entries': appsync_entries,
            'wifi_xpc_override': {
                'launchd_cache_cdhash': sig_report['cdhash'],
                'merge_report': merge_report,
                'entries': [
                    {
                        'name': 'wifi-xpc/launchd.plist',
                        'rel': 'xpc/launchd.plist',
                        'mode': '0o644',
                        'bytes': merged_plist.stat().st_size,
                        'sha256': sha(merged_plist),
                    },
                    {
                        'name': 'wifi-xpc/launchd.plist.sig',
                        'rel': 'xpc/launchd.plist.sig',
                        'mode': '0o644',
                        'bytes': merged_sig.stat().st_size,
                        'sha256': sha(merged_sig),
                    },
                ],
            },
        }

        for directory in ('lib', 'libexec', 'helper', 'coreservices', 'daemons', 'xpc'):
            previous = output / directory
            if previous.exists():
                shutil.rmtree(previous)
            shutil.move(work / directory, previous)
        (output / 'appsync-overlay.json').write_text(json.dumps(report, indent=2) + '\n')

    print(
        f'Built AppSync 24B156 overlay: {len(appsync_entries)} files, '
        f'{len(signatures)} signed binaries + merged launchd.plist ({sig_report["cdhash"]}) -> {output}'
    )


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--os-root', type=Path, default=Path('/private/tmp/elden-os.yPRm'))
    parser.add_argument('--output', type=Path, default=Path(__file__).resolve().parent / 'out-24b156')
    args = parser.parse_args()
    build(args.os_root.resolve(), args.output.resolve())

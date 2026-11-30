#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Elden TB322FC SM8750 Iris VPU v3.5 Phase 1 driver builder for iPadOS 27.2.1 (24B156):
adds EldenIrisPower.o, EldenIrisHfi.o, EldenIrisVfs.o, and EldenIris24B156.o to
build/native-legacy-display/libNativeLegacyDisplay.late.a.

Runs after build-elden-wifi-24b156.py (reuses QcomMdt, Sm8750Rpmh, Sm8750Scm, and
EldenWifiSmmu4K*). Completely inert at runtime unless boot-arg `iris=1` is set.
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
from kernel_target import ARCH, IOS_VERSION

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24B156'
ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
ARCHIVE = OUT / 'libNativeLegacyDisplay.late.a'

if os.environ.get('XNU_NATIVE_LEGACY_DISPLAY', '0') != '1' and '--force' not in sys.argv:
    print('XNU_NATIVE_LEGACY_DISPLAY is not 1: Elden Iris members not built')
    raise SystemExit(0)
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24B156':
    raise SystemExit(f'This Iris builder supports arm64e iPadOS 27.2.1 (24B156); got {ARCH} {IOS_VERSION} {BUILD}')
if not ARCHIVE.is_file():
    raise SystemExit(f'{ARCHIVE} missing: build-legacy-display-24b156.py must run first')
MEDIA_DIAG = os.environ.get('ELDEN_BUILD_MEDIA_DIAG', '0')
if MEDIA_DIAG not in ('0', '1'):
    raise SystemExit('ELDEN_BUILD_MEDIA_DIAG must be 0 or 1')

DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or '')
if not (DEVICE / 'board.toml').is_file():
    raise SystemExit('UNIXNU_DEVICE does not name the board directory')

IRIS_OUT = OUT.parent / 'elden-iris'
IRIS_OUT.mkdir(parents=True, exist_ok=True)
IRIS_SRC = DEVICE / 'package/EldenIris24B156'
BATT_PMIC = DEVICE / 'package/EldenBattery24B156/pmic'
SMMU_UP = DEVICE / 'package/EldenWifi24B156/hw/smmu/upstream'
REPO_ROOT = Path(__file__).resolve().parents[2]
SM8750_PLAT_INC = Path(os.environ.get('ELDEN_SM8750_PLAT_INC') or (REPO_ROOT / 'drivers/adreno830/platform/sm8750'))


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], timeout=600, **kw)
    except subprocess.CalledProcessError as e:
        out = e.output.decode() if isinstance(e.output, bytes) else (e.output or '')
        raise SystemExit(f'command failed ({e.returncode}): {cmd[0]} ... {cmd[-1]}\n{out[-6000:]}')


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


r_cpp = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
r_c = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
r_bsd = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_exec.o.json').read_text().strip().rstrip(','))

INCLUDES = [
    '-I', ROOT / '.cache/xnu-work/osfmk',
    '-I', ROOT / '.cache/xnu-work/bsd',
    '-I', IRIS_SRC,
    '-I', BATT_PMIC,
    '-I', SMMU_UP,
    '-I', SM8750_PLAT_INC,
]


def recipe_command(rec, src, dst):
    cmd, args, i = [], rec['arguments'], 0
    while i < len(args):
        v = args[i]
        if v == rec['file']:
            cmd.append(str(src))
        elif v == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif v in ('-MF', '-MT', '-MQ', '-MJ'):
            i += 1
        elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not v.startswith('-W'):
            cmd.append(v)
        i += 1
    return cmd


def compile_c(rec, src, dst):
    cmd = recipe_command(rec, src, dst) + [
        '-Oz', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-sign-compare',
        '-mgeneral-regs-only', *INCLUDES]
    run(cmd, cwd=rec['directory'], stderr=subprocess.STDOUT)


def compile_cpp(src, dst):
    cmd = recipe_command(r_cpp, src, dst) + [
        '-Oz', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
        '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
        '-Wno-deprecated-declarations', '-Wno-sign-compare', '-mgeneral-regs-only',
        f'-DELDEN_BUILD_MEDIA_DIAG={MEDIA_DIAG}', *INCLUDES]
    run(cmd, cwd=r_cpp['directory'], stderr=subprocess.STDOUT)


UNITS = [
    ('c',   IRIS_SRC / 'EldenIrisPower.c',   'EldenIrisPower.o'),
    ('c',   IRIS_SRC / 'EldenIrisHfi.c',     'EldenIrisHfi.o'),
    ('c',   IRIS_SRC / 'EldenIrisEncHfi.c',  'EldenIrisEncHfi.o'),
    ('bsd', IRIS_SRC / 'EldenIrisVfs.c',     'EldenIrisVfs.o'),
    ('cpp', IRIS_SRC / 'EldenIris24B156.cpp','EldenIris24B156.o'),
]

MEMBERS = [obj for _, _, obj in UNITS]
existing = run(['xcrun', 'ar', 't', ARCHIVE], text=True).split()
drop = [m for m in MEMBERS if m in existing]
if drop:
    run(['xcrun', 'ar', 'd', ARCHIVE, *drop])

objs = []
for kind, src, obj in UNITS:
    dst = IRIS_OUT / obj
    if kind == 'c':
        compile_c(r_c, src, dst)
    elif kind == 'bsd':
        compile_c(r_bsd, src, dst)
    else:
        compile_cpp(src, dst)
    objs.append(dst)

run(['xcrun', 'ar', 'rcs', ARCHIVE, *objs])

report_path = OUT / 'build-report.json'
report = json.loads(report_path.read_text())
report['archive_sha256'] = sha(ARCHIVE)
report['elden_iris'] = {
    'phase': '1-vpu35-power-smmu-pas9-hfi-init',
    'members': MEMBERS,
    'media_diag_compiled': MEDIA_DIAG == '1',
    'archive_sha256': report['archive_sha256'],
}
report_path.write_text(json.dumps(report, indent=2) + '\n')
print(f'Elden Iris members added to {ARCHIVE.name}: {", ".join(MEMBERS)}; media diagnostics compiled={MEDIA_DIAG}')

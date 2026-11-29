#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Elden TB322FC Battery & Fuel-Gauge driver for iPadOS 27.2.1 (24B156):
adds Phase A (SPMI TransactionGate + PMK8550 VADC SDAM0 + EldenBattery : IOPMPowerSource)
members to build/native-legacy-display/libNativeLegacyDisplay.late.a.

Runs after build-elden-touch-24b156.py (board.toml kernel.archives order) and only when
XNU_NATIVE_LEGACY_DISPLAY=1. Inert at runtime unless boot-arg `batt=<1|2>` is set.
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
    print('XNU_NATIVE_LEGACY_DISPLAY is not 1: Elden battery members not built')
    raise SystemExit(0)
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24B156':
    raise SystemExit(f'This battery builder supports arm64e iPadOS 27.2.1 (24B156); got {ARCH} {IOS_VERSION} {BUILD}')
if not ARCHIVE.is_file():
    raise SystemExit(f'{ARCHIVE} missing: build-legacy-display-24b156.py must run first')

DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or '')
if not (DEVICE / 'board.toml').is_file():
    raise SystemExit('UNIXNU_DEVICE does not name the board directory')

BATT_OUT = OUT.parent / 'elden-battery'
BATT_OUT.mkdir(parents=True, exist_ok=True)
BATT_SRC = DEVICE / 'package/EldenBattery24B156'
PMIC_SRC = BATT_SRC / 'pmic'
SPMI_DIR = DEVICE / 'drivers/EldenSpmi'
SOC_INC = DEVICE / 'soc/sm8750/include'


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], timeout=600, **kw)
    except subprocess.CalledProcessError as e:
        out = e.output.decode() if isinstance(e.output, bytes) else (e.output or '')
        raise SystemExit(f'command failed ({e.returncode}): {cmd[0]} ... {cmd[-1]}\n{out[-6000:]}')


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
r_cpp = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
r_c = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
INCLUDES = ['-I', ROOT / '.cache/xnu-work/osfmk', '-I', BATT_SRC, '-I', PMIC_SRC, '-I', SPMI_DIR, '-I', SOC_INC]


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


def compile_cpp(src, dst):
    cmd = recipe_command(r_cpp, src, dst) + [
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
        '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
        '-Wno-deprecated-declarations', *INCLUDES]
    run(cmd, cwd=r_cpp['directory'], stderr=subprocess.STDOUT)


def compile_c(src, dst, extra=()):
    cmd = recipe_command(r_c, src, dst) + ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only', *extra, *INCLUDES]
    run(cmd, cwd=r_c['directory'], stderr=subprocess.STDOUT)


C_UNITS = [
    (SPMI_DIR / 'TransactionGate.c', 'EldenSpmiTransactionGate.o'),
    (BATT_SRC / 'EldenSpmiAdc.c', 'EldenSpmiAdc.o'),
    (PMIC_SRC / 'QcomGlink.c', 'EldenPmicQcomGlink.o'),
    (PMIC_SRC / 'QcomQrtr.c', 'EldenPmicQcomQrtr.o'),
    (PMIC_SRC / 'QcomMdt.c', 'EldenPmicQcomMdt.o'),
    (PMIC_SRC / 'QcomQmp.c', 'EldenPmicQcomQmp.o'),
    (PMIC_SRC / 'QcomRpmh.c', 'EldenPmicQcomRpmh.o'),
    (PMIC_SRC / 'QcomSmem.c', 'EldenPmicQcomSmem.o'),
    (PMIC_SRC / 'QcomSmp2p.c', 'EldenPmicQcomSmp2p.o'),
    (PMIC_SRC / 'FatVolume.c', 'EldenPmicFatVolume.o'),
    (PMIC_SRC / 'ChargeRead.c', 'EldenPmicChargeRead.o'),
    (PMIC_SRC / 'ChargePoll.c', 'EldenPmicChargePoll.o'),
    (PMIC_SRC / 'ChargeNotify.c', 'EldenPmicChargeNotify.o'),
    (PMIC_SRC / 'BatterySnapshot.c', 'EldenPmicBatterySnapshot.o'),
    (PMIC_SRC / 'SensorsPb.c', 'EldenPmicSensorsPb.o'),
    (PMIC_SRC / 'SensorsSsc.c', 'EldenPmicSensorsSsc.o'),
]
CPP_PLAIN = [
    (PMIC_SRC / 'AdspFirmware24B156.cpp', 'EldenPmicAdspFirmware.o'),
    (PMIC_SRC / 'AdspProbe24B156.cpp', 'EldenPmicAdspProbe.o'),
    (PMIC_SRC / 'EldenQrtrSurvey24B156.cpp', 'EldenPmicQrtrSurvey.o'),
]

MEMBERS = ['EldenBattery24B156.late.o'] + [o for _, o in C_UNITS] + [o for _, o in CPP_PLAIN]
existing = run(['xcrun', 'ar', 't', ARCHIVE], text=True).split()
drop = [m for m in MEMBERS if m in existing]
if drop:
    run(['xcrun', 'ar', 'd', ARCHIVE, *drop])

objs = []
for src, obj in C_UNITS:
    dst = BATT_OUT / obj
    compile_c(src, dst, extra=('-Wno-sign-compare',))
    objs.append(dst)

for src, obj in CPP_PLAIN:
    dst = BATT_OUT / obj
    compile_cpp(src, dst)
    objs.append(dst)

compile_cpp(BATT_SRC / 'EldenBattery24B156.cpp', BATT_OUT / 'EldenBattery24B156.o')
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_EldenBattery24B156.cpp',
     BATT_OUT / 'EldenBattery24B156.o', BATT_OUT / 'EldenBattery24B156.late.o'])
objs.insert(0, BATT_OUT / 'EldenBattery24B156.late.o')

run(['xcrun', 'ar', 'rcs', ARCHIVE, *objs])

report_path = OUT / 'build-report.json'
report = json.loads(report_path.read_text())
report['archive_sha256'] = sha(ARCHIVE)
report['elden_battery'] = {
    'phase': 'A-spmi-vadc + B-adsp-pmic-glink-readonly',
    'members': MEMBERS,
    'archive_sha256': report['archive_sha256'],
}
report_path.write_text(json.dumps(report, indent=2) + '\n')
print(f'Elden battery members added to {ARCHIVE.name}: {", ".join(MEMBERS)}')

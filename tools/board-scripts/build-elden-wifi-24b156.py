#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Elden TB322FC Native Wi-Fi (WCN7861 Peach HW2.0 17cb:110e) builder for iPadOS 27.2.1 (24B156):
adds Phase 1 (WCN shared power + PCIe0 root/PHY/endpoint/config/iMSI + APPS SMMU SID 0x1401
Stage-1 128 MiB DMA arena + LUN 4 modem_a Peach firmware accessor) members to
build/native-legacy-display/libNativeLegacyDisplay.late.a.

Runs after build-elden-battery-24b156.py (reuses FatVolume.h and TransactionGate.h).
Inert at runtime unless boot-arg `wifi=<1..3>` is set.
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
    print('XNU_NATIVE_LEGACY_DISPLAY is not 1: Elden Wi-Fi members not built')
    raise SystemExit(0)
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24B156':
    raise SystemExit(f'This Wi-Fi builder supports arm64e iPadOS 27.2.1 (24B156); got {ARCH} {IOS_VERSION} {BUILD}')
if not ARCHIVE.is_file():
    raise SystemExit(f'{ARCHIVE} missing: build-legacy-display-24b156.py must run first')

DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or '')
if not (DEVICE / 'board.toml').is_file():
    raise SystemExit('UNIXNU_DEVICE does not name the board directory')

WIFI_OUT = OUT.parent / 'elden-wifi'
WIFI_OUT.mkdir(parents=True, exist_ok=True)
WIFI_SRC = DEVICE / 'package/EldenWifi24B156'
HW_PCIE = WIFI_SRC / 'hw/pcie'
HW_SMMU = WIFI_SRC / 'hw/smmu'
HW_SMMU_UP = HW_SMMU / 'upstream'
HW_WCN = WIFI_SRC / 'hw/wcn'
HW_WIFI = WIFI_SRC / 'hw/wifi'
BATT_PMIC = DEVICE / 'package/EldenBattery24B156/pmic'
SPMI_DIR = DEVICE / 'drivers/EldenSpmi'
SOC_INC = DEVICE / 'soc/sm8750/include'
REPO_ROOT = Path(__file__).resolve().parents[2]
SM8750_PLAT_INC = Path(os.environ.get('ELDEN_SM8750_PLAT_INC') or (REPO_ROOT / 'drivers/adreno830/platform/sm8750'))
NW_ABI_INC = Path(os.environ.get('ELDEN_NW_ABI_INC') or (DEVICE / 'drivers/Ath12kWifi/include'))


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
INCLUDES = [
    '-I', ROOT / '.cache/xnu-work/osfmk',
    '-I', ROOT / '.cache/xnu-work/bsd',
    '-I', WIFI_SRC,
    '-I', HW_PCIE,
    '-I', HW_SMMU,
    '-I', HW_SMMU_UP,
    '-I', HW_WCN,
    '-I', HW_WIFI,
    '-I', BATT_PMIC,
    '-I', SPMI_DIR,
    '-I', SOC_INC,
    '-I', SM8750_PLAT_INC,
    '-I', NW_ABI_INC,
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


def compile_cpp(src, dst):
    cmd = recipe_command(r_cpp, src, dst) + [
        '-Oz', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
        '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
        '-Wno-deprecated-declarations', '-Wno-sign-compare', *INCLUDES]
    run(cmd, cwd=r_cpp['directory'], stderr=subprocess.STDOUT)


def compile_c(src, dst):
    cmd = recipe_command(r_c, src, dst) + [
        '-Oz', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-sign-compare',
        '-mgeneral-regs-only', *INCLUDES]
    run(cmd, cwd=r_c['directory'], stderr=subprocess.STDOUT)


C_UNITS = [
    (HW_WCN / 'WcnPower.c', 'EldenWifiWcnPower.o'),
    (HW_WCN / 'OlCprPlan.c', 'EldenWifiOlCprPlan.o'),
    (HW_PCIE / 'Phy.c', 'EldenWifiPciePhy.o'),
    (HW_PCIE / 'Power.c', 'EldenWifiPciePower.o'),
    (HW_PCIE / 'Root.c', 'EldenWifiPcieRoot.o'),
    (HW_PCIE / 'Endpoint.c', 'EldenWifiPcieEndpoint.o'),
    (HW_PCIE / 'Config.c', 'EldenWifiPcieConfig.o'),
    (HW_PCIE / 'Msi.c', 'EldenWifiPcieMsi.o'),
    (HW_PCIE / 'PlatformFence.c', 'EldenWifiPcieFence.o'),
    (HW_SMMU / 'BootRoute.c', 'EldenWifiSmmuBootRoute.o'),
    (HW_SMMU / 'Select24B156.c', 'EldenWifiSmmuSelect.o'),
    (HW_SMMU / 'Domain.c', 'EldenWifiSmmuDomain.o'),
    (HW_SMMU / 'DmaTables.c', 'EldenWifiSmmuDmaTables.o'),
    (HW_SMMU_UP / 'EldenWifiSmmu4K.c', 'EldenWifiSmmu4K.o'),
    (HW_SMMU_UP / 'EldenWifiSmmu4KAudit.c', 'EldenWifiSmmu4KAudit.o'),
    (HW_SMMU_UP / 'EldenWifiSmmu4KContext.c', 'EldenWifiSmmu4KContext.o'),
    (HW_SMMU_UP / 'EldenWifiSmmu4KProgram.c', 'EldenWifiSmmu4KProgram.o'),
    (HW_SMMU_UP / 'EldenWifiSmmu4KTableMemory.c', 'EldenWifiSmmu4KTableMemory.o'),
    (HW_WIFI / 'ModemFiles.c', 'EldenWifiModemFiles.o'),
    (HW_WIFI / 'DmaArena.c', 'EldenWifiDmaArena.o'),
    (HW_WIFI / 'QmiPower.c', 'EldenWifiQmiPower.o'),
]
CPP_UNITS = [
    (HW_SMMU / 'DmaMemory.cpp', 'EldenWifiSmmuDmaMemory.o'),
    (WIFI_SRC / 'EldenWifi24B156.cpp', 'EldenWifi24B156.o'),
]

llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'

MEMBERS = [o for _, o in C_UNITS] + [o for _, o in CPP_UNITS] + ['EldenWifiNet.late.o']
existing = run(['xcrun', 'ar', 't', ARCHIVE], text=True).split()
drop = [m for m in MEMBERS if m in existing]
if drop:
    run(['xcrun', 'ar', 'd', ARCHIVE, *drop])

objs = []
for src, obj in C_UNITS:
    dst = WIFI_OUT / obj
    compile_c(src, dst)
    objs.append(dst)

for src, obj in CPP_UNITS:
    dst = WIFI_OUT / obj
    compile_cpp(src, dst)
    objs.append(dst)

compile_cpp(WIFI_SRC / 'WifiNet.cpp', WIFI_OUT / 'WifiNet.o')
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_WifiNet.cpp',
     WIFI_OUT / 'WifiNet.o', WIFI_OUT / 'EldenWifiNet.late.o'])
objs.append(WIFI_OUT / 'EldenWifiNet.late.o')

run(['xcrun', 'ar', 'rcs', ARCHIVE, *objs])

report_path = OUT / 'build-report.json'
report = json.loads(report_path.read_text())
report['archive_sha256'] = sha(ARCHIVE)
report['elden_wifi'] = {
    'phase': '3-pcie0-smmu-imsi-wcn-peach-wifinet-en0',
    'members': MEMBERS,
    'archive_sha256': report['archive_sha256'],
}
report_path.write_text(json.dumps(report, indent=2) + '\n')
print(f'Elden Wi-Fi members added to {ARCHIVE.name}: {len(MEMBERS)} objects')

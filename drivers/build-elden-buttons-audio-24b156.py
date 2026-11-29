#!/usr/bin/env python3
"""Board-integrated builder for EldenButtons24B156 (Power/Vol+/Vol-) + EldenAudio24B156 (Dual AW88461 Phase 1A/1B/1C IOAudio2Device).

Extends build/native-legacy-display/libNativeLegacyDisplay.late.a right after build-elden-iris-24b156.py.
Both drivers are 100% inert at runtime unless enabled via /chosen u32 (or boot-arg) `elden-btns` / `elden-audio`.
"""
import hashlib
import json
import os
import struct
import subprocess
import sys
from pathlib import Path
from kernel_target import ARCH, IOS_VERSION, TRIPLE

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24B156'
ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
ARCHIVE = OUT / 'libNativeLegacyDisplay.late.a'

if os.environ.get('XNU_NATIVE_LEGACY_DISPLAY', '0') != '1' and '--force' not in sys.argv:
    print('XNU_NATIVE_LEGACY_DISPLAY is not 1: Elden buttons/audio members not built')
    raise SystemExit(0)
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24B156':
    raise SystemExit(f'Supports arm64e iPadOS 27.2.1 (24B156); got {ARCH} {IOS_VERSION} {BUILD}')
if not ARCHIVE.is_file():
    raise SystemExit(f'{ARCHIVE} missing: build-legacy-display-24b156.py must run first')

DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or '')
if not (DEVICE / 'board.toml').is_file():
    raise SystemExit('UNIXNU_DEVICE does not name the board directory')

ARTIFACTS_24B156 = DEVICE.resolve().parents[1]
if not (ARTIFACTS_24B156 / 'buttons').is_dir():
    ARTIFACTS_24B156 = Path(os.environ.get('ELDEN_DRIVERS_DIR', str(Path(__file__).resolve().parent)))
BTN_DIR = ARTIFACTS_24B156 / 'buttons'
AUD_DIR = ARTIFACTS_24B156 / 'audio'
SNS_DIR = ARTIFACTS_24B156 / 'sensors'
HAP_DIR = ARTIFACTS_24B156 / 'haptics'
HAP_P2_DIR = ARTIFACTS_24B156 / 'haptics-p2'
BT_DIR = ARTIFACTS_24B156 / 'bluetooth'
BT_P2_DIR = ARTIFACTS_24B156 / 'bluetooth-p2/kernel'
USBH_P1_DIR = ARTIFACTS_24B156 / 'usbc-host'
USBH_P2_DIR = ARTIFACTS_24B156 / 'usbc-host-p2'
CAM_P1_DIR = ARTIFACTS_24B156 / 'camera'
CAM_P2_DIR = ARTIFACTS_24B156 / 'camera-p2'
CAM_P3_DIR = ARTIFACTS_24B156 / 'camera-p3'
DP_DIR = ARTIFACTS_24B156 / 'dp-altmode'
BACKLIGHT_DIR = ARTIFACTS_24B156 / 'backlight'
PMIC_DIR = DEVICE / 'package/EldenBattery24B156/pmic'
WCN_INC = DEVICE / 'package/EldenWifi24B156/hw/wcn'
SOC_INC = DEVICE / 'soc/sm8750/include'
HID_INC = OUT.parent / 'elden-touch/include'
SVC_ABI_PATH = DEVICE / f'scripts/hid-event-service-{BUILD}.json'
IOA2_ABI_PATH = AUD_DIR / f'io-audio2-device-{BUILD}.json'
XHCI_ABI_PATH = USBH_P2_DIR / f'apple-usb-xhci-{BUILD}.json'
WORK = OUT.parent / 'elden-buttons-audio'
WORK.mkdir(parents=True, exist_ok=True)


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], timeout=600, stderr=subprocess.STDOUT, **kw)
    except subprocess.CalledProcessError as e:
        out = e.output.decode(errors='replace') if isinstance(e.output, bytes) else (e.output or '')
        raise SystemExit(f'command failed ({e.returncode}): {cmd[0]} ... {cmd[-1]}\n{out[-6000:]}')


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def recipe_cmd(rec, src, dst):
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
        elif v.startswith('-O'):
            cmd.append('-Oz')
        elif not v.startswith('-W'):
            cmd.append(v)
        i += 1
    return cmd


def macho(data):
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    assert magic == 0xfeedfacf and cpu == 0x100000c
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'va': va, 'size': length, 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def object_symbols(data):
    st = next(p for c, p, _ in macho(data)['commands'] if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    out = []
    for i in range(count):
        ix, kind, _, desc, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        out.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind, desc))
    return out


def object_vtable(data, found, name, count):
    va = next(v for n, v, _, _ in found if n == name)
    entries = {}
    for seg in macho(data)['segments']:
        for sec in seg['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0], struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)], entries.get(va + 16 + count * 8)


MEMBERS = [
    'EldenButtonsCore.o', 'EldenButtonsService.late.o', 'EldenButtonsProbe.o',
    'EldenAw88461.o', 'EldenAudioHw.o', 'EldenAudioReach.o', 'EldenWcd9395.o',
    'EldenAudioDevice.late.o', 'elden-ioa2-bindings.o', 'elden-ioa2-addresses.o',
    'EldenAudioProbe.o',
    'EldenSscPackFs.o', 'EldenSensorsSmmu.o', 'EldenFastRpc.o',
    'EldenSensorService.late.o', 'elden-sensors-hid-bindings.o', 'elden-sensors-hid-addresses.o',
    'EldenSensorsProbe.o',
    'EldenAw86937.o', 'EldenHapticsHw.o', 'EldenHapticsPatterns.o', 'EldenHapticsSysctl.o', 'EldenHapticsProbe.o',
    'EldenBtUfsFirmware.o', 'BtGeni.o', 'BtH4.o', 'BtTlv.o',
    'Wcn7861Peripheral.o', 'Wcn7861Startup.o', 'Wcn7861Hci.o',
    'UartPlatform.o', 'UartBackend.o', 'EldenBtPhase1Probe.o',
    'BtIbs.o', 'BtBridge.o', 'EldenBtHost24B156.o',
    'EldenUsbHostHw.o', 'EldenI2c5Dma.o', 'EldenUsbTypecRole.o', 'EldenUsbXhciSmmu.o',
    'EldenUsbXhciDevice.late.o', 'elden-xhci-bindings.o', 'elden-xhci-addresses.o',
    'EldenUsbXhciProbe.o',
    'EldenWl2868c.o', 'EldenCamCci.o', 'EldenCamSensor.o', 'EldenCamProbe.o',
    'EldenCamModes.o', 'EldenCamCsiphy.o', 'EldenCamIfeRdi.o', 'EldenCamP2Probe.o',
    'EldenDpPhy.o', 'EldenDpAux.o', 'EldenDpLink.o', 'EldenDpProbe.o',
]
existing = run(['xcrun', 'ar', 't', ARCHIVE], text=True).split()
drop = [m for m in MEMBERS if m in existing]
if drop:
    run(['xcrun', 'ar', 'd', ARCHIVE, *drop])

sdk_ios = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
sdk_kernel = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()) / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
rec_cpp = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
rec_c = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))

c_common = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only', '-std=c11', '-fno-sanitize=signed-integer-overflow']
cpp_common = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
              '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
              '-Wno-deprecated-declarations', '-fno-sanitize=signed-integer-overflow']

btn_inc = ['-I', str(BTN_DIR), '-I', str(HID_INC), '-idirafter', str(sdk_kernel)]
aud_inc = ['-I', str(AUD_DIR), '-I', str(BACKLIGHT_DIR), '-I', str(PMIC_DIR), '-idirafter', str(sdk_kernel)]
sns_inc = ['-I', str(SNS_DIR), '-I', str(PMIC_DIR), '-I', str(HID_INC), '-idirafter', str(sdk_kernel)]
hap_inc = ['-I', str(HAP_DIR), '-I', str(HAP_P2_DIR), '-I', str(BACKLIGHT_DIR),
           '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(ROOT / '.cache/xnu-work/bsd'),
           '-I', str(ROOT / '.cache/xnu-work/libkern'),
           '-idirafter', str(sdk_kernel)]
bt_inc = ['-I', str(BT_P2_DIR), '-I', str(BT_DIR), '-I', str(PMIC_DIR), '-I', str(WCN_INC), '-I', str(SOC_INC),
          '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(ROOT / '.cache/xnu-work/bsd'),
          '-I', str(ROOT / '.cache/xnu-work/libkern'),
          '-idirafter', str(sdk_kernel)]
usbh_inc = ['-I', str(USBH_P2_DIR), '-I', str(USBH_P1_DIR),
            '-I', str(ROOT / '.cache/xnu-work/osfmk'),
            '-I', str(ROOT / '.cache/xnu-work/libkern'),
            '-idirafter', str(sdk_kernel)]
cam_inc = ['-I', str(CAM_P3_DIR), '-I', str(CAM_P2_DIR), '-I', str(CAM_P1_DIR), '-I', str(BACKLIGHT_DIR),
           '-I', os.environ.get('ELDEN_SM8750_PLAT_INC', './soc/sm8750/include'),
           '-I', str(ROOT / '.cache/xnu-work/osfmk'),
           '-I', str(ROOT / '.cache/xnu-work/bsd'),
           '-I', str(ROOT / '.cache/xnu-work/libkern'),
           '-idirafter', str(sdk_kernel)]
dp_inc = ['-I', str(DP_DIR),
          '-I', str(ROOT / '.cache/xnu-work/osfmk'),
          '-I', str(ROOT / '.cache/xnu-work/libkern'),
          '-idirafter', str(sdk_kernel)]

run(recipe_cmd(rec_c, BTN_DIR / 'EldenButtonsCore.c', WORK / 'EldenButtonsCore.o') + c_common + btn_inc, cwd=rec_c['directory'])
run(recipe_cmd(rec_cpp, BTN_DIR / 'EldenButtonsService.cpp', WORK / 'EldenButtonsService.o') + cpp_common + btn_inc, cwd=rec_cpp['directory'])
run(recipe_cmd(rec_cpp, BTN_DIR / 'EldenButtonsProbe.cpp', WORK / 'EldenButtonsProbe.o') + cpp_common + btn_inc, cwd=rec_cpp['directory'])

for src in ('EldenAw88461.c', 'EldenAudioHw.c', 'EldenAudioReach.c', 'EldenWcd9395.c'):
    run(recipe_cmd(rec_c, AUD_DIR / src, WORK / (Path(src).stem + '.o')) + c_common + aud_inc, cwd=rec_c['directory'])
run(recipe_cmd(rec_cpp, AUD_DIR / 'EldenAudioDevice.cpp', WORK / 'EldenAudioDevice.o') + cpp_common + ['-mgeneral-regs-only'] + aud_inc, cwd=rec_cpp['directory'])
run(recipe_cmd(rec_cpp, AUD_DIR / 'EldenAudioProbe.cpp', WORK / 'EldenAudioProbe.o') + cpp_common + ['-mgeneral-regs-only'] + aud_inc, cwd=rec_cpp['directory'])

for src in ('EldenSscPackFs.c', 'EldenSensorsSmmu.c', 'EldenFastRpc.c'):
    run(recipe_cmd(rec_c, SNS_DIR / src, WORK / (Path(src).stem + '.o')) + c_common + sns_inc, cwd=rec_c['directory'])
run(recipe_cmd(rec_cpp, SNS_DIR / 'EldenSensorService.cpp', WORK / 'EldenSensorService.o') + cpp_common + ['-mgeneral-regs-only'] + sns_inc, cwd=rec_cpp['directory'])
run(recipe_cmd(rec_cpp, SNS_DIR / 'EldenSensorsProbe.cpp', WORK / 'EldenSensorsProbe.o') + cpp_common + ['-mgeneral-regs-only'] + sns_inc, cwd=rec_cpp['directory'])

for src in ('EldenAw86937.c', 'EldenHapticsHw.c'):
    run(recipe_cmd(rec_c, HAP_DIR / src, WORK / (Path(src).stem + '.o')) + c_common + hap_inc, cwd=rec_c['directory'])
run(recipe_cmd(rec_c, HAP_P2_DIR / 'EldenHapticsPatterns.c', WORK / 'EldenHapticsPatterns.o') + c_common + hap_inc, cwd=rec_c['directory'])
run(recipe_cmd(rec_cpp, HAP_P2_DIR / 'EldenHapticsSysctl.cpp', WORK / 'EldenHapticsSysctl.o') + cpp_common + ['-mgeneral-regs-only'] + hap_inc, cwd=rec_cpp['directory'])
run(recipe_cmd(rec_cpp, HAP_DIR / 'EldenHapticsProbe.cpp', WORK / 'EldenHapticsProbe.o') + cpp_common + ['-mgeneral-regs-only'] + hap_inc, cwd=rec_cpp['directory'])

for src in ('EldenBtUfsFirmware.c', 'BtGeni.c', 'BtH4.c', 'BtTlv.c',
            'Wcn7861Peripheral.c', 'Wcn7861Startup.c', 'Wcn7861Hci.c', 'UartPlatform.c'):
    run(recipe_cmd(rec_c, BT_DIR / src, WORK / (Path(src).stem + '.o')) + c_common + bt_inc, cwd=rec_c['directory'])
for src in ('UartBackend.cpp', 'EldenBtPhase1Probe.cpp'):
    run(recipe_cmd(rec_cpp, BT_DIR / src, WORK / (Path(src).stem + '.o')) + cpp_common + ['-mgeneral-regs-only'] + bt_inc, cwd=rec_cpp['directory'])
for src in ('BtIbs.c', 'BtBridge.c'):
    run(recipe_cmd(rec_c, BT_P2_DIR / src, WORK / (Path(src).stem + '.o')) + c_common + bt_inc, cwd=rec_c['directory'])
run(recipe_cmd(rec_cpp, BT_P2_DIR / 'EldenBtHost24B156.cpp', WORK / 'EldenBtHost24B156.o') + cpp_common + ['-mgeneral-regs-only'] + bt_inc, cwd=rec_cpp['directory'])

# USB-C Host OTG Phase 2 (EldenUsbHostHw + Type-C role + SMMU + AppleUSBXHCI subclass + zero-ctor probe)
run(recipe_cmd(rec_c, USBH_P1_DIR / 'EldenUsbHostHw.c', WORK / 'EldenUsbHostHw.o') + c_common + usbh_inc, cwd=rec_c['directory'])
for src in ('EldenI2c5Dma.c', 'EldenUsbTypecRole.c', 'EldenUsbXhciSmmu.c'):
    run(recipe_cmd(rec_c, USBH_P2_DIR / src, WORK / (Path(src).stem + '.o')) + c_common + usbh_inc, cwd=rec_c['directory'])
for src in ('EldenUsbXhciDevice.cpp', 'EldenUsbXhciProbe.cpp'):
    run(recipe_cmd(rec_cpp, USBH_P2_DIR / src, WORK / (Path(src).stem + '.o')) + cpp_common + ['-mgeneral-regs-only'] + usbh_inc, cwd=rec_cpp['directory'])

# Dual Camera Phase 1 (WL2868C + CCI + S5KJNS/GC08A8) + Phase 2 (Modes + CSIPHY + CSID/IFE RDI + RAW10->NV12)
for src in ('EldenWl2868c.c', 'EldenCamCci.c', 'EldenCamSensor.c'):
    run(recipe_cmd(rec_c, CAM_P1_DIR / src, WORK / (Path(src).stem + '.o')) + c_common + cam_inc, cwd=rec_c['directory'])
run(recipe_cmd(rec_cpp, CAM_P1_DIR / 'EldenCamProbe.cpp', WORK / 'EldenCamProbe.o') + cpp_common + ['-mgeneral-regs-only'] + cam_inc, cwd=rec_cpp['directory'])
for src in ('EldenCamModes.c', 'EldenCamCsiphy.c', 'EldenCamIfeRdi.c'):
    run(recipe_cmd(rec_c, CAM_P2_DIR / src, WORK / (Path(src).stem + '.o')) + c_common + cam_inc, cwd=rec_c['directory'])
run(recipe_cmd(rec_cpp, CAM_P2_DIR / 'EldenCamP2Probe.cpp', WORK / 'EldenCamP2Probe.o') + cpp_common + ['-mgeneral-regs-only'] + cam_inc, cwd=rec_cpp['directory'])

# USB-C DisplayPort Alt-Mode Phase 1 (QMP v8 Combo PHY + MDSS DP0 AUX/EDID + DP 1.4 CR/EQ Link Training)
for src in ('EldenDpPhy.c', 'EldenDpAux.c', 'EldenDpLink.c'):
    run(recipe_cmd(rec_c, DP_DIR / src, WORK / (Path(src).stem + '.o')) + c_common + dp_inc, cwd=rec_c['directory'])
run(recipe_cmd(rec_cpp, DP_DIR / 'EldenDpProbe.cpp', WORK / 'EldenDpProbe.o') + cpp_common + ['-mgeneral-regs-only'] + dp_inc, cwd=rec_cpp['directory'])

# PAC vtable audit for EldenButtonsService against hid-event-service-24B156.json (219 slots)
svc_abi = json.loads(SVC_ABI_PATH.read_text())
svc_slots = [(int(t, 16), int(d, 16)) for t, d in svc_abi['slots']]
svc_pure = set(svc_abi['pure_slots'])
svc_family = range(*(int(x, 16) for x in svc_abi['family_text']))
svc_raw = (WORK / 'EldenButtonsService.o').read_bytes()
svc_found = object_symbols(svc_raw)
vt_name = next(n for n, _, k, _ in svc_found if n == '__ZTV19EldenButtonsService' and k != 1)
compiled, extra = object_vtable(svc_raw, svc_found, vt_name, 219)
assert all(compiled) and extra is None
for i, (name, word) in enumerate(compiled):
    assert (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == svc_slots[i][1]), \
        f'EldenButtonsService slot {i} ({name}) PAC diversity mismatch'
    if '17IOHIDEventService' in name:
        assert i not in svc_pure
    elif '19EldenButtonsService' not in name:
        assert i < svc_abi['base_slots'] and svc_slots[i][0] not in svc_family

# PAC vtable audit + original IOAudio2Family binding emission for EldenAudioDevice (197 slots)
ioa2_abi = json.loads(IOA2_ABI_PATH.read_text())
ioa2_slide = int(ioa2_abi['collection_slide'], 16)
ioa2_slots = [(int(t, 16), int(d, 16)) for t, d in ioa2_abi['slots']]
ioa2_pure = set(ioa2_abi['pure_slots'])
ioa2_family = range(*(int(x, 16) for x in ioa2_abi['family_text']))
ioa2_total = int(ioa2_abi['total_slots'])
assert ioa2_total == 197 and len(ioa2_slots) == 197

aud_raw = (WORK / 'EldenAudioDevice.o').read_bytes()
aud_found = object_symbols(aud_raw)
aud_vt_name = next(n for n, _, k, _ in aud_found if n == '__ZTV16EldenAudioDevice' and k != 1)
aud_compiled, aud_extra = object_vtable(aud_raw, aud_found, aud_vt_name, ioa2_total)
assert all(aud_compiled) and aud_extra is None, 'EldenAudioDevice vtable length != 197'

ioa2_bindings = {n: int(v, 16) + ioa2_slide for n, v in ioa2_abi['bindings'].items()}
aud_owned, aud_original, aud_native = [], [], []
for i, (name, word) in enumerate(aud_compiled):
    got_div = (word >> 32) & 0xffff
    exp_div = ioa2_slots[i][1]
    assert (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (got_div == exp_div), \
        f'EldenAudioDevice slot {i} ({name}) PAC diversity mismatch: got {got_div:#x} expected {exp_div:#x}'
    if '16EldenAudioDevice' in name:
        aud_owned.append(i)
    elif '14IOAudio2Device' in name:
        assert i not in ioa2_pure, f'EldenAudioDevice slot {i} ({name}) pure virtual not implemented'
        va = ioa2_slots[i][0] + ioa2_slide
        assert ioa2_bindings.get(name, va) == va, f'Conflicting IOAudio2Device binding for {name}'
        ioa2_bindings[name] = va
        aud_original.append(i)
    else:
        assert i < ioa2_abi['base_slots'] and ioa2_slots[i][0] not in ioa2_family, \
            f'EldenAudioDevice slot {i} ({name}) missed IOAudio2Device override'
        aud_native.append(i)

for name, entry in ioa2_abi['introduced_imports'].items():
    slot = entry['slot']
    assert ioa2_slots[slot][1] == int(entry['diversity'], 16) and ioa2_slots[slot][0] in ioa2_family, \
        f'{name}: slot {slot} mismatch'
    ioa2_bindings[name] = ioa2_slots[slot][0] + ioa2_slide

aud_undef = {n for n, _, k, _ in aud_found if k == 1 and '14IOAudio2Device' in n}
missing_ioa2 = sorted(aud_undef - set(ioa2_bindings))
assert not missing_ioa2, f'Unbound IOAudio2Device symbols: {missing_ioa2}'

IOA2_DATA = {'__ZN14IOAudio2Device10gMetaClassE', '__ZTV14IOAudio2Device'}
ioa2_text, ioa2_addrs = '.text\n.p2align 2\n', ''
for name, va in sorted(ioa2_bindings.items()):
    if name in IOA2_DATA:
        ioa2_addrs += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        ioa2_addrs += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        ioa2_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(WORK / 'elden-ioa2-bindings.S').write_text(ioa2_text)
(WORK / 'elden-ioa2-addresses.S').write_text(ioa2_addrs)
for stem in ('elden-ioa2-bindings', 'elden-ioa2-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk_ios, '-c',
         WORK / (stem + '.S'), '-o', WORK / (stem + '.o')])

# PAC vtable audit for all 6 sensor classes (Accel, Gyro, ALS, Hall, Mag, Proximity; 219 slots each)
sns_svc_raw = (WORK / 'EldenSensorService.o').read_bytes()
sns_svc_found = object_symbols(sns_svc_raw)
for cls_tag, vt_sym, req_slots in (
    ('17EldenAccelService',     '__ZTV17EldenAccelService',     (44,)),
    ('16EldenGyroService',      '__ZTV16EldenGyroService',      (44,)),
    ('15EldenAlsService',       '__ZTV15EldenAlsService',       (44, 201)),
    ('16EldenHallService',      '__ZTV16EldenHallService',      (201,)),
    ('15EldenMagService',       '__ZTV15EldenMagService',       (44,)),
    ('21EldenProximityService', '__ZTV21EldenProximityService', (201,)),
):
    vt_s = next(n for n, _, k, _ in sns_svc_found if n == vt_sym and k != 1)
    comp_s, extra_s = object_vtable(sns_svc_raw, sns_svc_found, vt_s, 219)
    assert all(comp_s) and extra_s is None, f'{vt_sym} vtable length != 219'
    owned_s = set()
    for i, (name, word) in enumerate(comp_s):
        assert (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == svc_slots[i][1]), \
            f'{vt_sym} slot {i} ({name}) PAC diversity mismatch'
        if '17IOHIDEventService' in name:
            assert i not in svc_pure
        elif cls_tag in name:
            owned_s.add(i)
        else:
            assert i < svc_abi['base_slots'] and svc_slots[i][0] not in svc_family
    for rs in req_slots:
        assert rs in owned_s, f'{vt_sym}: required override slot {rs} missing'

# Emit 6 IOHIDEvent factory bindings for EldenSensorService (accel, gyro, ALS, keyboard/SmartCover, compass, proximity; verified 24B156 KC)
sns_slide = int(svc_abi['collection_slide'], 16)
SNS_HID_BINDINGS = {
    '__ZN10IOHIDEvent18accelerometerEventEyiiijjjj':     0xfffffe000a23a9a0,
    '__ZN10IOHIDEvent9gyroEventEyiiijjjj':               0xfffffe000a23aa00,
    '__ZN10IOHIDEvent12compassEventEyiiijjjj':           0xfffffe000a23aa60,
    '__ZN10IOHIDEvent23ambientLightSensorEventEyjjjjjj': 0xfffffe000a23aac0,
    '__ZN10IOHIDEvent14proximityEventEyjjj':             0xfffffe000a23acd4,
    '__ZN10IOHIDEvent13keyboardEventEyjjbj':             0xfffffe000a23a55c,
}
sns_b_text, sns_b_addrs = '.text\n.p2align 2\n', ''
for sym, unslid in sorted(SNS_HID_BINDINGS.items()):
    va = unslid + sns_slide
    sns_b_addrs += f'.globl {sym}.original\n.set {sym}.original, {va:#x}\n'
    sns_b_text += f'.globl {sym}\n{sym}:\n bti c\n b {sym}.original\n'
(WORK / 'elden-sensors-hid-bindings.S').write_text(sns_b_text)
(WORK / 'elden-sensors-hid-addresses.S').write_text(sns_b_addrs)
for stem in ('elden-sensors-hid-bindings', 'elden-sensors-hid-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk_ios, '-c',
         WORK / (stem + '.S'), '-o', WORK / (stem + '.o')])

run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_EldenButtonsService.cpp',
     WORK / 'EldenButtonsService.o', WORK / 'EldenButtonsService.late.o'])
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_EldenAudioDevice.cpp',
     WORK / 'EldenAudioDevice.o', WORK / 'EldenAudioDevice.late.o'])
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_EldenSensorService.cpp',
     WORK / 'EldenSensorService.o', WORK / 'EldenSensorService.late.o'])

# PAC vtable audit + original AppleUSBXHCI binding emission for EldenUsbXhciDevice (323 slots)
xhci_abi = json.loads(XHCI_ABI_PATH.read_text())
xhci_slide = int(xhci_abi['collection_slide'], 16)
xhci_slots = [(int(t, 16), int(d, 16)) for t, d in xhci_abi['slots']]
xhci_pure = set(xhci_abi['pure_slots'])
xhci_base = int(xhci_abi['base_slots'])
xhci_total = int(xhci_abi['total_slots'])
xhci_ranges = [(int(r['start'], 16), int(r['end'], 16)) for r in xhci_abi['family_text_ranges']]
assert xhci_total == 323 and len(xhci_slots) == 323
xhci_raw = (WORK / 'EldenUsbXhciDevice.o').read_bytes()
xhci_found = object_symbols(xhci_raw)
xhci_vt = next(n for n, _, k, _ in xhci_found if n == '__ZTV18EldenUsbXhciDevice' and k != 1)
xhci_comp, xhci_extra = object_vtable(xhci_raw, xhci_found, xhci_vt, xhci_total)
assert all(xhci_comp) and xhci_extra is None, 'EldenUsbXhciDevice vtable length != 323'
xhci_bindings = {n: int(v, 16) + xhci_slide for n, v in xhci_abi['bindings'].items()}
for i, (name, word) in enumerate(xhci_comp):
    got_div = (word >> 32) & 0xffff
    exp_div = xhci_slots[i][1]
    assert (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (got_div == exp_div), \
        f'EldenUsbXhciDevice slot {i} ({name}) PAC diversity mismatch: got {got_div:#x} expected {exp_div:#x}'
    if '18EldenUsbXhciDevice' in name:
        pass
    elif '12AppleUSBXHCI' in name:
        assert i not in xhci_pure, f'EldenUsbXhciDevice slot {i} ({name}) pure virtual unimplemented'
        va = xhci_slots[i][0] + xhci_slide
        assert xhci_bindings.get(name, va) == va
        xhci_bindings[name] = va
    else:
        assert i < xhci_base and not any(lo <= xhci_slots[i][0] < hi for lo, hi in xhci_ranges), \
            f'EldenUsbXhciDevice slot {i} ({name}) missed AppleUSBXHCI override'
for name, entry in xhci_abi['introduced_imports'].items():
    slot = entry['slot']
    assert xhci_slots[slot][1] == int(entry['diversity'], 16) and any(lo <= xhci_slots[slot][0] < hi for lo, hi in xhci_ranges)
    xhci_bindings[name] = xhci_slots[slot][0] + xhci_slide
xhci_undef = {n for n, _, k, _ in xhci_found if k == 1 and '12AppleUSBXHCI' in n}
missing_xhci = sorted(xhci_undef - set(xhci_bindings))
assert not missing_xhci, f'Unbound AppleUSBXHCI symbols: {missing_xhci}'
XHCI_DATA = {'__ZN12AppleUSBXHCI10gMetaClassE', '__ZTV12AppleUSBXHCI'}
xhci_text, xhci_addrs = '.text\n.p2align 2\n', ''
for name, va in sorted(xhci_bindings.items()):
    if name in XHCI_DATA:
        xhci_addrs += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        xhci_addrs += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        xhci_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(WORK / 'elden-xhci-bindings.S').write_text(xhci_text)
(WORK / 'elden-xhci-addresses.S').write_text(xhci_addrs)
for stem in ('elden-xhci-bindings', 'elden-xhci-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk_ios, '-c',
         WORK / (stem + '.S'), '-o', WORK / (stem + '.o')])
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_EldenUsbXhciDevice.cpp',
     WORK / 'EldenUsbXhciDevice.o', WORK / 'EldenUsbXhciDevice.late.o'])

for name in ('EldenButtonsProbe.o', 'EldenAudioProbe.o', 'EldenSensorsProbe.o', 'EldenHapticsSysctl.o', 'EldenHapticsProbe.o', 'UartBackend.o', 'EldenBtPhase1Probe.o', 'EldenBtHost24B156.o', 'EldenUsbXhciProbe.o', 'EldenCamProbe.o', 'EldenCamP2Probe.o', 'EldenDpProbe.o'):
    assert all('__GLOBAL__sub_I_' not in n for n, _, _, _ in object_symbols((WORK / name).read_bytes())), f'{name} has static init'

out_objs = [WORK / m for m in MEMBERS]
run(['xcrun', 'ar', 'rcs', ARCHIVE, *out_objs])

report_path = OUT / 'build-report.json'
report = json.loads(report_path.read_text())
report['archive_sha256'] = sha(ARCHIVE)
report['elden_buttons_audio'] = {
    'members': MEMBERS,
    'buttons_pac_vtable_slots': 219,
    'audio_pac_vtable_slots': ioa2_total,
    'audio_owned_slots': len(aud_owned),
    'audio_original_slots': len(aud_original),
    'audio_native_slots': len(aud_native),
    'audio_bindings': len(ioa2_bindings),
}
report_path.write_text(json.dumps(report, indent=2) + '\n')
print(f'Elden buttons + audio members added to {ARCHIVE.name} ({len(MEMBERS)} objects; '
      f'Buttons PAC 219/219, IOAudio2Device PAC {ioa2_total}/{ioa2_total} '
      f'[{len(aud_owned)}/{len(aud_original)}/{len(aud_native)} owned/orig/native, {len(ioa2_bindings)} bindings])')

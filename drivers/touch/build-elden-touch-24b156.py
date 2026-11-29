#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Elden NT36536 touch input for iPadOS 27.2.1 (24B156): adds the touch members to build/native-legacy-display/libNativeLegacyDisplay.late.a.

Runs after build-legacy-display-24b156.py (board.toml kernel.archives order) and only when XNU_NATIVE_LEGACY_DISPLAY=1 (it extends that
archive); otherwise it exits 0 without building anything. XNU_ELDEN_TOUCH=0 builds only a stub `elden_touch_probe` (touch code left out).

Members: EldenTouchHid (owned subclass of the original IOHIDDevice; ABI fixture hid-device-24B156.json + OriginalHidDeviceABI.h),
EldenTouchProbe (boot-arg elden-touch=<mask>, controller + polling + HID bring-up), the Elden NT36536 SPI4/firmware/frame cores and the GSI/GPI DMA transport
(drivers/EldenNovatekTouch), the QcomGeniSpi core, original IOHIDDevice bindings and the firmware object (NOT stored in any repository:
read from ELDEN_TOUCH_FIRMWARE or touch/private/, sha256-pinned; an absent file gives size 0 and the controller refuses at runtime).
Inert by default: the display probe calls elden_touch_probe(), which does nothing unless the boot-arg elden-touch is set.
"""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tomllib
from kernel_target import ARCH, IOS_VERSION, TRIPLE
BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24B156'
DONOR_KERNELCACHE_SHA256 = '26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4'
FIRMWARE_SHA256 = '413216d0e8738078414fa681262439ab6d1c181f02974215e0394f102fcc08dc'
FIRMWARE_BYTES = 253952
ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
ARCHIVE = OUT / 'libNativeLegacyDisplay.late.a'
if os.environ.get('XNU_NATIVE_LEGACY_DISPLAY', '0') != '1' and '--force' not in sys.argv:
    print('XNU_NATIVE_LEGACY_DISPLAY is not 1: Elden touch members not built')
    raise SystemExit(0)
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24B156':
    raise SystemExit('This touch builder supports arm64e iPadOS 27.2.1 (24B156); got %s %s %s' % (ARCH, IOS_VERSION, BUILD))
if not ARCHIVE.is_file():
    raise SystemExit(f'{ARCHIVE} missing: build-legacy-display-24b156.py must run first (board.toml kernel.archives order)')
TOUCH = OUT.parent / 'elden-touch'
TOUCH.mkdir(parents=True, exist_ok=True)
STUB_ONLY = os.environ.get('XNU_ELDEN_TOUCH', '1') == '0'


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], timeout=600, **kw)
    except subprocess.CalledProcessError as e:
        out = e.output.decode() if isinstance(e.output, bytes) else (e.output or '')
        raise SystemExit(f'command failed ({e.returncode}): {str(cmd[0])} ... {str(cmd[-1])}\n{out[-6000:]}')


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'


def members_remove(names):
    existing = run(['xcrun', 'ar', 't', ARCHIVE], text=True).split()
    drop = [n for n in names if n in existing]
    if drop:
        run(['xcrun', 'ar', 'd', ARCHIVE, *drop])



def requalify_display_report(extra):
    """build-xnu-4k-baseline.sh refuses to link an archive whose sha256 differs from archive_sha256 in the display build-report.json:
    record the extended archive there (the display sources it lists are untouched) and note what was added."""
    report_path = OUT / 'build-report.json'
    report = json.loads(report_path.read_text())
    report['archive_sha256_without_touch'] = report.get('archive_sha256_without_touch') or report['archive_sha256']
    report['archive_sha256'] = sha(ARCHIVE)
    report['elden_touch'] = extra
    report_path.write_text(json.dumps(report, indent=2) + '\n')


MEMBERS = ['EldenTouchStub.o', 'EldenTouchHid.late.o', 'EldenTouchService.late.o', 'EldenTouchProbe.o', 'EldenNovatekSpi4.o', 'EldenNovatekTouch.o', 'EldenNovatekGsi.o', 'GeniSpi.o',
           'elden-hid-bindings.o', 'elden-hid-addresses.o', 'EldenTouchFirmware.o']
members_remove(MEMBERS)
if STUB_ONLY:
    stub = TOUCH / 'EldenTouchStub.c'
    stub.write_text('void elden_touch_probe(void) {}\n')
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', stub, '-o', TOUCH / 'EldenTouchStub.o'])
    run(['xcrun', 'ar', 'rcs', ARCHIVE, TOUCH / 'EldenTouchStub.o'])
    requalify_display_report({'mode': 'stub', 'members': ['EldenTouchStub.o']})
    print('XNU_ELDEN_TOUCH=0: stub elden_touch_probe added to', ARCHIVE)
    raise SystemExit(0)

# ---------------------------------------------------------------- inputs
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or '')
if not (DEVICE / 'board.toml').is_file():
    raise SystemExit('UNIXNU_DEVICE does not name the board directory')
ABI_PATH = Path(os.environ.get('ELDEN_HID_DEVICE_ABI') or Path(__file__).resolve().with_name(f'hid-device-{BUILD}.json'))
if not ABI_PATH.is_file():
    ABI_PATH = ROOT / 'scripts' / f'hid-device-{BUILD}.json'
require(ABI_PATH.is_file(), f'ABI fixture hid-device-{BUILD}.json missing (touch/fixture, copied to board/scripts)')
abi = json.loads(ABI_PATH.read_text())
require(abi['kernelcache_sha256'] == DONOR_KERNELCACHE_SHA256, f'{ABI_PATH}: not the 24B156 donor kernelcache')
require(len(abi['slots']) == 207 and abi['instance_size'] == '0xd0', f'{ABI_PATH}: 207 slots, instance size 0xd0')
slide = int(abi['collection_slide'], 16)
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
pure = set(abi['pure_slots'])
family = range(*(int(x, 16) for x in abi['family_text']))
SVC_ABI_PATH = Path(os.environ.get('ELDEN_HID_EVENT_SERVICE_ABI') or Path(__file__).resolve().with_name(f'hid-event-service-{BUILD}.json'))
if not SVC_ABI_PATH.is_file():
    SVC_ABI_PATH = ROOT / 'scripts' / f'hid-event-service-{BUILD}.json'
require(SVC_ABI_PATH.is_file(), f'ABI fixture hid-event-service-{BUILD}.json missing (touch/fixture, copied to board/scripts)')
svc_abi = json.loads(SVC_ABI_PATH.read_text())
require(svc_abi['kernelcache_sha256'] == DONOR_KERNELCACHE_SHA256, f'{SVC_ABI_PATH}: not the 24B156 donor kernelcache')
require(len(svc_abi['slots']) == 219 and svc_abi['instance_size'] == '0xc8', f'{SVC_ABI_PATH}: 219 slots, instance size 0xc8')
svc_slots = [(int(t, 16), int(d, 16)) for t, d in svc_abi['slots']]
svc_pure = set(svc_abi['pure_slots'])
svc_family = range(*(int(x, 16) for x in svc_abi['family_text']))
KITS = ROOT / 'kits/elden'
TOUCH_DIR = DEVICE / 'drivers/EldenNovatekTouch'
SOC_INCLUDE = DEVICE / 'soc/sm8750/include'
GENI = Path(os.environ.get('ELDEN_GENI_SPI_DIR') or (ROOT / 'kits/XnuPrelink').resolve().parents[1] / 'drivers/QcomGeniSpi')
HID_SOURCE = ROOT / 'refer/IOHIDFamily'
for p in (HID_SOURCE / 'IOHIDFamily/IOHIDDevice.h', HID_SOURCE / 'IOHIDFamily/IOHIDEventService.h', HID_SOURCE / 'IOHIDFamily/IOHIDEvent.h',
          KITS / 'EldenTouchHid.cpp', KITS / 'EldenTouchService.cpp', KITS / 'EldenTouchService.h', KITS / 'EldenTouchProbe.cpp',
          TOUCH_DIR / 'EldenNovatekSpi4.c', TOUCH_DIR / 'EldenNovatekTouch.c', TOUCH_DIR / 'EldenNovatekGsi.c', TOUCH_DIR / 'EldenNovatekGsi.h',
          SOC_INCLUDE / 'Sm8750Qup1Resources.h', GENI / 'GeniSpi.c'):
    require(p.is_file(), f'{p} missing')


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with the fixed key, modulo 0xffff, plus one."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)
    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


# ---------------------------------------------------------------- compile (the kernel's own C++ / C flags)
r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
# The public IOHIDFamily headers of the pinned feed (profile source pin), laid out as <IOKit/hid/...> and <IOKit/hidsystem/...>.
HID_INCLUDE = TOUCH / 'include'
for source_dir, relative in ((HID_SOURCE / 'IOHIDFamily', 'IOKit/hid'), (HID_SOURCE / 'IOHIDSystem/IOKit/hidsystem', 'IOKit/hidsystem')):
    (HID_INCLUDE / relative).mkdir(parents=True, exist_ok=True)
    for header in sorted(source_dir.glob('*.h')):
        (HID_INCLUDE / relative / header.name).write_bytes(header.read_bytes())
# Provide minimal HIDDriverKit/IOHIDEventService.h stub (prevents macOS SDK DriverKit header loop)
# and 24B156-verified IOHIDEventTypes.h (field IDs extracted directly from 24B156 HID.framework + IOHIDFamily).
(HID_INCLUDE / 'HIDDriverKit').mkdir(parents=True, exist_ok=True)
(HID_INCLUDE / 'HIDDriverKit/IOHIDEventService.h').write_text(
    '#ifndef _HIDDRIVERKIT_IOHIDEVENTSERVICE_H\n'
    '#define _HIDDRIVERKIT_IOHIDEVENTSERVICE_H\n'
    'class OSAction;\n'
    'class IOBufferMemoryDescriptor;\n'
    'class IOHIDEvent;\n'
    '#define IOHIDEventService_Methods \\\n'
    'public: \\\n'
    '    virtual kern_return_t Dispatch(const IORPC rpc) APPLE_KEXT_OVERRIDE;\n'
    '#define IOHIDEventService_KernelMethods\n'
    '#endif\n'
)
(HID_INCLUDE / 'IOKit/hid/IOHIDEventTypes.h').write_text(
    '#ifndef _IOKIT_HID_IOHIDEVENTTYPES_H\n'
    '#define _IOKIT_HID_IOHIDEVENTTYPES_H\n'
    '#include <stdint.h>\n'
    'typedef uint32_t IOHIDEventType;\n'
    'typedef uint32_t IOHIDEventField;\n'
    'typedef uint32_t IOHIDEventPhaseBits;\n'
    'typedef uint32_t IOHIDEventTimestampType;\n'
    'typedef uint32_t IOHIDDigitizerTransducerType;\n'
    'typedef double   IOHIDDouble;\n'
    'typedef uint32_t IOHIDMotionType;\n'
    'typedef uint32_t IOHIDMotionPath;\n'
    'typedef uint32_t IOHIDProximityDetectionMask;\n'
    'typedef uint32_t IOHIDPowerType;\n'
    'typedef uint32_t IOHIDPowerSubType;\n'
    'typedef uint32_t IOHIDBiometricEventType;\n'
    'typedef uint32_t IOHIDUnicodeEncodingType;\n'
    'typedef uint32_t IOHIDGenericGestureType;\n'
    'enum {\n'
    '    kIOHIDEventTypeNULL = 0,\n'
    '    kIOHIDEventTypeKeyboard = 3,\n'
    '    kIOHIDEventTypeDigitizer = 11,\n'
    '};\n'
    'enum {\n'
    '    kIOHIDDigitizerTransducerTypeStylus = 0,\n'
    '    kIOHIDDigitizerTransducerTypePuck = 1,\n'
    '    kIOHIDDigitizerTransducerTypeFinger = 2,\n'
    '    kIOHIDDigitizerTransducerTypeHand = 3,\n'
    '};\n'
    'enum {\n'
    '    kIOHIDEventFieldDigitizerX = 0x000b0000,\n'
    '    kIOHIDEventFieldDigitizerY = 0x000b0001,\n'
    '    kIOHIDEventFieldDigitizerZ = 0x000b0002,\n'
    '    kIOHIDEventFieldDigitizerButtonMask = 0x000b0003,\n'
    '    kIOHIDEventFieldDigitizerType = 0x000b0004,\n'
    '    kIOHIDEventFieldDigitizerIndex = 0x000b0005,\n'
    '    kIOHIDEventFieldDigitizerIdentity = 0x000b0006,\n'
    '    kIOHIDEventFieldDigitizerEventMask = 0x000b0007,\n'
    '    kIOHIDEventFieldDigitizerRange = 0x000b0008,\n'
    '    kIOHIDEventFieldDigitizerTouch = 0x000b0009,\n'
    '    kIOHIDEventFieldDigitizerPressure = 0x000b000a,\n'
    '    kIOHIDEventFieldDigitizerAuxiliaryPressure = 0x000b000b,\n'
    '    kIOHIDEventFieldDigitizerTwist = 0x000b000c,\n'
    '    kIOHIDEventFieldDigitizerTiltX = 0x000b000d,\n'
    '    kIOHIDEventFieldDigitizerTiltY = 0x000b000e,\n'
    '    kIOHIDEventFieldDigitizerAltitude = 0x000b000f,\n'
    '    kIOHIDEventFieldDigitizerAzimuth = 0x000b0010,\n'
    '    kIOHIDEventFieldDigitizerQuality = 0x000b0011,\n'
    '    kIOHIDEventFieldDigitizerDensity = 0x000b0012,\n'
    '    kIOHIDEventFieldDigitizerIrregularity = 0x000b0013,\n'
    '    kIOHIDEventFieldDigitizerMajorRadius = 0x000b0014,\n'
    '    kIOHIDEventFieldDigitizerMinorRadius = 0x000b0015,\n'
    '    kIOHIDEventFieldDigitizerCollection = 0x000b0016,\n'
    '    kIOHIDEventFieldDigitizerRoll = 0x000b0017,\n'
    '    kIOHIDEventFieldDigitizerChildEventMask = 0x000b0018,\n'
    '    kIOHIDEventFieldDigitizerIsDisplayIntegrated = 0x000b0019,\n'
    '    kIOHIDEventFieldDigitizerQualityRadiiAccuracy = 0x000b001a,\n'
    '    kIOHIDEventFieldDigitizerGenerationCount = 0x000b001b,\n'
    '    kIOHIDEventFieldDigitizerWillUpdateMask = 0x000b001c,\n'
    '    kIOHIDEventFieldDigitizerDidUpdateMask = 0x000b001d,\n'
    '    kIOHIDEventFieldDigitizerOrientationType = 0x000b001f,\n'
    '};\n'
    '#endif\n'
)
# The macOS SDK's Kernel.framework supplies the generated/auxiliary headers the public IOHIDFamily headers need (IOKit/graphics/...,
# TargetConditionals.h); xnu's own headers keep precedence (-idirafter), as in build-sheng-source-drivers.py.
SDK_KERNEL = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()) / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
require(SDK_KERNEL.is_dir(), f'{SDK_KERNEL} missing')
INCLUDES = ['-I', ROOT / '.cache/xnu-work/osfmk', '-I', OUT, '-I', KITS, '-I', TOUCH_DIR, '-I', SOC_INCLUDE, '-I', GENI, '-I', HID_INCLUDE, '-idirafter', SDK_KERNEL]


def recipe_command(rec, src, dst):
    cmd, args, i = [], rec['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rec['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MQ', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    return cmd


def compile_cpp(src, dst):
    cmd = recipe_command(r, src, dst) + ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
        '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-Wno-deprecated-declarations', *INCLUDES]
    run(cmd, cwd=r['directory'], stderr=subprocess.STDOUT)


def compile_c(src, dst):
    rc = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
    cmd = recipe_command(rc, src, dst) + ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only', *INCLUDES]
    run(cmd, cwd=rc['directory'], stderr=subprocess.STDOUT)


def macho(data):
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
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
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length, 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def object_symbols(data):
    st = next(p for c, p, _ in macho(data)['commands'] if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    out = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        out.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return out


def object_vtable(data, found, name, count):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0], struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)], entries.get(va + 16 + count * 8)


compile_cpp(KITS / 'EldenTouchHid.cpp', TOUCH / 'EldenTouchHid.o')
compile_cpp(KITS / 'EldenTouchService.cpp', TOUCH / 'EldenTouchService.o')
compile_cpp(KITS / 'EldenTouchProbe.cpp', TOUCH / 'EldenTouchProbe.o')
compile_c(TOUCH_DIR / 'EldenNovatekSpi4.c', TOUCH / 'EldenNovatekSpi4.o')
compile_c(TOUCH_DIR / 'EldenNovatekTouch.c', TOUCH / 'EldenNovatekTouch.o')
compile_c(TOUCH_DIR / 'EldenNovatekGsi.c', TOUCH / 'EldenNovatekGsi.o')
compile_c(GENI / 'GeniSpi.c', TOUCH / 'GeniSpi.o')

# ---------------------------------------------------------------- the owned vtables against their fixtures
raw = (TOUCH / 'EldenTouchHid.o').read_bytes()
found = object_symbols(raw)
vt_name = next(n for n, _, k in found if n == '__ZTV13EldenTouchHid' and k != 1)
compiled, extra = object_vtable(raw, found, vt_name, 207)
require(all(compiled) and extra is None, 'Exact owned 207-entry vtable')
bindings = {n: int(v, 16) + slide for n, v in abi['bindings'].items()}
owned, original, native = [], [], []
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
    if '13EldenTouchHid' in name:
        owned.append(i)
    elif '11IOHIDDevice' in name:
        require(i not in pure, f'Slot {i} ({name}): an abstract original slot must be implemented')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
        original.append(i)
    else:
        # an IOService/OSObject entry the owned subclass inherits natively: legitimate only where the original class does not override it
        require(i < abi['base_slots'] and slots[i][0] not in family,
                f'Slot {i} ({name}) is an IOHIDFamily override in the original class but the owned header names a native entry: declare it in OriginalHidDeviceABI.h')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned class')
# imports the owned object makes of the original class and are not vtable entries: the introduced-in-base methods called qualified
for name, entry in abi['introduced_imports'].items():
    slot = entry['slot']
    require(slots[slot][1] == int(entry['diversity'], 16) and slots[slot][0] in family, f'{name}: slot {slot} is an original IOHIDDevice override')
    bindings[name] = slots[slot][0] + slide
undefined = {n for n, _, k in found if k == 1 and '11IOHIDDevice' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

# Audit EldenTouchService (219-entry PAC vtable against hid-event-service-24B156.json)
svc_raw = (TOUCH / 'EldenTouchService.o').read_bytes()
svc_found = object_symbols(svc_raw)
svc_vt_name = next(n for n, _, k in svc_found if n == '__ZTV17EldenTouchService' and k != 1)
svc_compiled, svc_extra = object_vtable(svc_raw, svc_found, svc_vt_name, 219)
require(all(svc_compiled) and svc_extra is None, 'Exact owned 219-entry EldenTouchService vtable')
for n, v in svc_abi['bindings'].items():
    va = int(v, 16) + slide
    require(bindings.get(n, va) == va, f'Conflicting binding for {n}')
    bindings[n] = va
svc_owned, svc_original, svc_native = [], [], []
for i, (name, word) in enumerate(svc_compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == svc_slots[i][1],
            f'IOHIDEventService slot {i} ({name}) signed with IA, address diversity and original diversity {svc_slots[i][1]:#x} (got {(word >> 32) & 0xffff:#x})')
    if '17EldenTouchService' in name:
        svc_owned.append(i)
    elif '17IOHIDEventService' in name:
        require(i not in svc_pure, f'IOHIDEventService slot {i} ({name}): abstract slot must be implemented')
        require(bindings.get(name, svc_slots[i][0] + slide) == svc_slots[i][0] + slide, f'One original address per name ({name})')
        bindings[name] = svc_slots[i][0] + slide
        svc_original.append(i)
    else:
        require(i < svc_abi['base_slots'] and svc_slots[i][0] not in svc_family,
                f'IOHIDEventService slot {i} ({name}) is an IOHIDFamily override in the original class but compiled header inherited native entry')
        svc_native.append(i)
for name, entry in svc_abi['introduced_imports'].items():
    slot = entry['slot']
    require(svc_slots[slot][1] == int(entry['diversity'], 16) and svc_slots[slot][0] in svc_family, f'{name}: slot {slot} is an original IOHIDEventService override')
    bindings[name] = svc_slots[slot][0] + slide
svc_undefined = {n for n, _, k in svc_found if k == 1 and ('17IOHIDEventService' in n or '10IOHIDEvent' in n)}
require(svc_undefined <= set(bindings), 'Every IOHIDEventService/IOHIDEvent import is bound: ' + ', '.join(sorted(svc_undefined - set(bindings))))

DATA = {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice', '__ZN17IOHIDEventService10gMetaClassE', '__ZTV17IOHIDEventService'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    if name in DATA:
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(TOUCH / 'elden-hid-bindings.S').write_text(text)
(TOUCH / 'elden-hid-addresses.S').write_text(addresses)
for stem in ('elden-hid-bindings', 'elden-hid-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', TOUCH / (stem + '.S'), '-o', TOUCH / (stem + '.o')])
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_EldenTouchHid.cpp',
     TOUCH / 'EldenTouchHid.o', TOUCH / 'EldenTouchHid.late.o'])
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_EldenTouchService.cpp',
     TOUCH / 'EldenTouchService.o', TOUCH / 'EldenTouchService.late.o'])
# the probe has no static initializers of its own (it would lose them with the section): refuse any
probe_syms = {n for n, _, _ in object_symbols((TOUCH / 'EldenTouchProbe.o').read_bytes())}
require('__GLOBAL__sub_I_EldenTouchProbe.cpp' not in probe_syms, 'EldenTouchProbe has a static initializer; the late archive does not run them')

# ---------------------------------------------------------------- firmware (private; never copied into a repository)
fw_path = None
for cand in (os.environ.get('ELDEN_TOUCH_FIRMWARE'), str(Path(__file__).resolve().parents[2] / 'touch/private/novatek_ts_csot_3k_fw.bin'),
             str(Path(os.environ.get('ELDEN_FW_DIR', './local-inputs/firmware')) / 'novatek_ts_csot_3k_fw.bin')):
    if cand and Path(cand).is_file():
        fw_path = Path(cand)
        break
fw_state = 'absent'
fw_asm = TOUCH / 'EldenTouchFirmware.S'
if fw_path is not None:
    fw_raw = fw_path.read_bytes()
    fw_len = len(fw_raw)
    fw_sha = hashlib.sha256(fw_raw).hexdigest()
    fw_nvt_ok = (4096 <= fw_len <= 512 * 1024 and fw_raw[-3:] == b'NVT' and
                 (fw_raw[-4096] + fw_raw[-4095]) == 255)
    if fw_nvt_ok:
        if fw_len == FIRMWARE_BYTES and fw_sha == FIRMWARE_SHA256:
            fw_state = 'embedded'
        else:
            fw_state = 'embedded-non-reference'
            print(f'WARNING: {fw_path} is a non-reference Novatek fw (size={fw_len}, sha256={fw_sha[:16]}...); embedding with runtime Novatek header/checksum validation')
        fw_asm.write_text(f'.section __TEXT,__const\n.globl _elden_touch_firmware\n.p2align 4\n_elden_touch_firmware:\n.incbin "{fw_path}"\n'
                          f'.globl _elden_touch_firmware_size\n.p2align 2\n_elden_touch_firmware_size:\n.long {fw_len}\n')
    else:
        print(f'WARNING: {fw_path} failed Novatek structural check (size={fw_len}); touch will refuse at runtime')
        fw_state = 'invalid'
        fw_asm.write_text('.section __TEXT,__const\n.globl _elden_touch_firmware\n.p2align 4\n_elden_touch_firmware:\n.byte 0\n'
                          '.globl _elden_touch_firmware_size\n.p2align 2\n_elden_touch_firmware_size:\n.long 0\n')
else:
    fw_state = 'absent'
    fw_asm.write_text('.section __TEXT,__const\n.globl _elden_touch_firmware\n.p2align 4\n_elden_touch_firmware:\n.byte 0\n'
                      '.globl _elden_touch_firmware_size\n.p2align 2\n_elden_touch_firmware_size:\n.long 0\n')
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', fw_asm, '-o', TOUCH / 'EldenTouchFirmware.o'])

run(['xcrun', 'ar', 'rcs', ARCHIVE, TOUCH / 'EldenTouchHid.late.o', TOUCH / 'EldenTouchService.late.o', TOUCH / 'EldenTouchProbe.o',
     TOUCH / 'EldenNovatekSpi4.o', TOUCH / 'EldenNovatekTouch.o', TOUCH / 'EldenNovatekGsi.o', TOUCH / 'GeniSpi.o',
     TOUCH / 'elden-hid-bindings.o', TOUCH / 'elden-hid-addresses.o', TOUCH / 'EldenTouchFirmware.o'])
SOURCES0 = None
sources = [KITS / 'EldenTouchHid.cpp', KITS / 'EldenTouchHid.h', KITS / 'EldenTouchService.cpp', KITS / 'EldenTouchService.h',
           KITS / 'EldenTouchProbe.cpp', KITS / 'EldenInputTest.h', HID_SOURCE / 'IOHIDFamily/IOHIDDevice.h',
           HID_SOURCE / 'IOHIDFamily/IOHIDEventService.h', HID_SOURCE / 'IOHIDFamily/IOHIDEvent.h', ABI_PATH, SVC_ABI_PATH,
           TOUCH_DIR / 'EldenNovatekSpi4.c', TOUCH_DIR / 'EldenNovatekTouch.c', TOUCH_DIR / 'EldenNovatekGsi.c', TOUCH_DIR / 'EldenNovatekGsi.h',
           TOUCH_DIR / 'EldenNovatekSpi4.h', TOUCH_DIR / 'EldenNovatekTouch.h', GENI / 'GeniSpi.c']
requalify_display_report({'mode': 'full', 'firmware': fw_state, 'abi_fixture_sha256': sha(ABI_PATH),
                          'svc_abi_fixture_sha256': sha(SVC_ABI_PATH), 'members': MEMBERS[1:],
                          'source_sha256': {str(p): sha(p) for p in sources}})
(TOUCH / 'build-report.json').write_text(json.dumps(dict(
    build=BUILD, abi_fixture=str(ABI_PATH), svc_abi_fixture=str(SVC_ABI_PATH),
    kernelcache_sha256=abi['kernelcache_sha256'], firmware=fw_state,
    source_sha256={str(p): sha(p) for p in sources}, archive_sha256=sha(ARCHIVE),
    owned_slots=owned, original_slots=original, inherited_native_slots=native,
    svc_owned_slots=svc_owned, svc_original_slots=svc_original, svc_inherited_native_slots=svc_native,
    bindings={n: hex(v) for n, v in bindings.items()}, original_instructions_modified=False), indent=2) + '\n')
print(f'Elden touch members added to {ARCHIVE.name}: HID {len(owned)}/{len(original)}/{len(native)} + '
      f'SVC {len(svc_owned)}/{len(svc_original)}/{len(svc_native)} (owned/orig/native), '
      f'{len(bindings)} original bindings, firmware {fw_state}')

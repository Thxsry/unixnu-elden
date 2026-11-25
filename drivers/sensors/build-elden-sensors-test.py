#!/usr/bin/env python3
"""Standalone offline compiler + 219/219 PAC vtable & symbol auditor for EldenSensors24B156 (Wave 2 #1).

Reads XNU compile recipes, PMIC headers, & IOHIDEventService ABI fixture strictly READ-ONLY from the live 24B156 stage;
writes ALL build outputs strictly under artifacts/24b156/sensors/build-test/.
"""
import os
import hashlib
import json
import struct
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / 'build-test'
OUT.mkdir(parents=True, exist_ok=True)

STAGE = Path(os.environ.get('ELDEN_STAGE_DIR', './build/stage'))
TREE = STAGE / 'out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree'
PMIC_DIR = STAGE / 'board/package/EldenBattery24B156/pmic'
SVC_ABI_PATH = STAGE / 'board/scripts/hid-event-service-24B156.json'
HID_INC = TREE / 'build/elden-touch/include'
CPP_RECIPE = TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
C_RECIPE = TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json'
PACK_BIN = Path(os.environ.get('ELDEN_SENSORS_PACK', str(Path(os.environ.get('ELDEN_FW_DIR', './local-inputs/firmware')) / 'pack.bin')))

KERNEL_SYM = Path(os.environ.get('ELDEN_KERNEL_SYM', './build/kernel/kernel.macho.sym'))
if not KERNEL_SYM.is_file():
    KERNEL_SYM = Path(os.environ.get('ELDEN_KERNEL_SYM_FALLBACK', './build/kernel/kernel.macho'))

llvm_bin = Path(subprocess.check_output(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
sdk_ios = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
TRIPLE = 'arm64e-apple-ios27.2.1'

# Verified 24B156 kernelcache IOHIDEvent bindings (unslid VA + collection_slide 0x1f000000000).
NEW_HID_BINDINGS = {
    '__ZN10IOHIDEvent18accelerometerEventEyiiijjjj':     0xfffffe000a23a9a0,
    '__ZN10IOHIDEvent9gyroEventEyiiijjjj':               0xfffffe000a23aa00,
    '__ZN10IOHIDEvent12compassEventEyiiijjjj':           0xfffffe000a23aa60,
    '__ZN10IOHIDEvent23ambientLightSensorEventEyjjjjjj': 0xfffffe000a23aac0,
    '__ZN10IOHIDEvent14proximityEventEyjjj':             0xfffffe000a23acd4,
    '__ZN10IOHIDEvent13keyboardEventEyjjbj':             0xfffffe000a23a55c,
}


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], stderr=subprocess.STDOUT, **kw)
    except subprocess.CalledProcessError as e:
        out = e.output.decode(errors='replace') if isinstance(e.output, bytes) else (e.output or '')
        raise SystemExit(f'FAILED ({e.returncode}): {cmd[0]} ... {cmd[-1]}\n{out[-6000:]}')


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
    assert magic == 0xfeedfacf and cpu == 0x100000c, 'not arm64 Mach-O'
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                secname = data[at:at + 16].rstrip(b'\0').decode()
                segname = data[at + 16:at + 32].rstrip(b'\0').decode()
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'seg': segname, 'name': secname, 'va': va, 'size': length, 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def object_symbols(data):
    st = next(p for c, p, _ in macho(data)['commands'] if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    out = []
    for i in range(count):
        ix, kind, _, desc, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        name = data[strings + ix:data.index(b'\0', strings + ix)].decode()
        out.append((name, va, kind, desc))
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


# 1. Host unit tests against real pack.bin
t1 = OUT / 'test_sscpack'
run(['xcrun', 'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
     '-I', HERE, HERE / 'EldenSscPackFs.c', HERE / 'test_sscpack.c', '-o', t1])
print(run([t1, PACK_BIN]).decode().strip())

t2 = OUT / 'test_smmu_fastrpc'
run(['xcrun', 'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
     '-I', HERE, HERE / 'EldenSscPackFs.c', HERE / 'EldenSensorsSmmu.c',
     HERE / 'EldenFastRpc.c', HERE / 'test_smmu_fastrpc.c', '-o', t2])
print(run([t2, PACK_BIN]).decode().strip())

t3 = OUT / 'test_mag_prox'
run(['xcrun', 'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
     '-I', HERE, '-I', PMIC_DIR, PMIC_DIR / 'SensorsPb.c', PMIC_DIR / 'SensorsSsc.c',
     HERE / 'test_mag_prox.c', '-o', t3])
print(run([t3]).decode().strip())

# 2. Cross-compile all 24B156 arm64e kernel objects (-Oz, -Wall -Wextra -Werror)
rec_cpp = json.loads(CPP_RECIPE.read_text().strip().rstrip(','))
rec_c = json.loads(C_RECIPE.read_text().strip().rstrip(','))
sdk_kernel = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()) / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
assert sdk_kernel.is_dir(), f'{sdk_kernel} missing'

includes = ['-I', str(HERE), '-I', str(PMIC_DIR), '-I', str(HID_INC), '-idirafter', str(sdk_kernel)]
c_flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only', '-std=c11',
           '-fno-sanitize=signed-integer-overflow', *includes]
cpp_flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
             '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
             '-Wno-deprecated-declarations', '-fno-sanitize=signed-integer-overflow', '-mgeneral-regs-only', *includes]

for c_src in ('EldenSscPackFs.c', 'EldenSensorsSmmu.c', 'EldenFastRpc.c'):
    run(recipe_cmd(rec_c, HERE / c_src, OUT / (Path(c_src).stem + '.o')) + c_flags, cwd=rec_c['directory'])

for cpp_src in ('EldenSensorService.cpp', 'EldenSensorsProbe.cpp'):
    run(recipe_cmd(rec_cpp, HERE / cpp_src, OUT / (Path(cpp_src).stem + '.o')) + cpp_flags, cwd=rec_cpp['directory'])

# 3. 219/219 PAC vtable audit on ALL SIX sensor classes (Accel, Gyro, ALS, Hall, Mag, Proximity)
svc_abi = json.loads(SVC_ABI_PATH.read_text())
assert len(svc_abi['slots']) == 219 and svc_abi['instance_size'] == '0xc8'
slide = int(svc_abi['collection_slide'], 16)
svc_slots = [(int(t, 16), int(d, 16)) for t, d in svc_abi['slots']]
svc_pure = set(svc_abi['pure_slots'])
svc_family = range(*(int(x, 16) for x in svc_abi['family_text']))

svc_raw = (OUT / 'EldenSensorService.o').read_bytes()
svc_found = object_symbols(svc_raw)

for cls_tag, vt_sym, req_slots in (
    ('17EldenAccelService',     '__ZTV17EldenAccelService',     (44,)),
    ('16EldenGyroService',      '__ZTV16EldenGyroService',      (44,)),
    ('15EldenAlsService',       '__ZTV15EldenAlsService',       (44, 201)),
    ('16EldenHallService',      '__ZTV16EldenHallService',      (201,)),
    ('15EldenMagService',       '__ZTV15EldenMagService',       (44,)),
    ('21EldenProximityService', '__ZTV21EldenProximityService', (201,)),
):
    vt_name = next(n for n, _, k, _ in svc_found if n == vt_sym and k != 1)
    compiled, extra = object_vtable(svc_raw, svc_found, vt_name, 219)
    assert all(compiled) and extra is None, f'Expected exact 219-entry {vt_sym} vtable'
    owned, original, native = [], [], []
    for i, (name, word) in enumerate(compiled):
        got_div = (word >> 32) & 0xffff
        exp_div = svc_slots[i][1]
        assert (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (got_div == exp_div), \
            f'{vt_sym} slot {i} ({name}) PAC mismatch: expected {exp_div:#x}, got {got_div:#x}'
        if cls_tag in name:
            owned.append(i)
        elif '17IOHIDEventService' in name:
            assert i not in svc_pure, f'{vt_sym} abstract slot {i} ({name}) not implemented'
            original.append(i)
        else:
            assert i < svc_abi['base_slots'] and svc_slots[i][0] not in svc_family, \
                f'{vt_sym} slot {i} ({name}) inherited native where IOHIDFamily overrides'
            native.append(i)
    for rs in req_slots:
        assert rs in owned, f'{vt_sym}: expected slot {rs} to be overridden!'
    print(f'PASS: PAC vtable audit {vt_sym} 219/219 exact (owned={len(owned)} [req {list(req_slots)} OK], orig={len(original)}, native={len(native)})')

# 4. Verify ZERO floating-point / SIMD instructions in C++ objects
for obj_name in ('EldenSensorService.o', 'EldenSensorsProbe.o'):
    dis = run([llvm_bin / 'llvm-objdump', '-d', OUT / obj_name]).decode(errors='replace')
    fp_hits = [ln.strip() for ln in dis.splitlines()
               if any(f'\t{op}' in ln for op in ('fadd', 'fsub', 'fmul', 'fdiv', 'fcvt', 'scvtf', 'ucvtf', 'fmov', 'fcmp', 'fcsel', 'ldr\ts', 'ldr\td', 'ldr\tq', 'str\ts', 'str\td', 'str\tq'))]
    assert not fp_hits, f'Forbidden FP/SIMD instructions in {obj_name}: {fp_hits[:5]}'
print('PASS: Zero floating-point/SIMD instructions across EldenSensorService.o & EldenSensorsProbe.o')

# 5. Strip __mod_init_func -> EldenSensorService.late.o and verify ZERO static init in EldenSensorsProbe.o
run([llvm_bin / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_EldenSensorService.cpp',
     OUT / 'EldenSensorService.o', OUT / 'EldenSensorService.late.o'])

probe_syms = object_symbols((OUT / 'EldenSensorsProbe.o').read_bytes())
assert all('__GLOBAL__sub_I_' not in n for n, _, _, _ in probe_syms), 'EldenSensorsProbe must have ZERO static initializers!'
print('PASS: Zero __GLOBAL__sub_I_ constructors in EldenSensorsProbe.o')

# 6. Emit & assemble the 2 new IOHIDEvent bindings (accelerometerEvent + gyroEvent)
b_text = '.text\n.p2align 2\n'
b_addrs = ''
for sym, unslid in sorted(NEW_HID_BINDINGS.items()):
    va = unslid + slide
    b_addrs += f'.globl {sym}.original\n.set {sym}.original, {va:#x}\n'
    b_text += f'.globl {sym}\n{sym}:\n bti c\n b {sym}.original\n'
(OUT / 'elden-sensors-hid-bindings.S').write_text(b_text)
(OUT / 'elden-sensors-hid-addresses.S').write_text(b_addrs)
for stem in ('elden-sensors-hid-bindings', 'elden-sensors-hid-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk_ios, '-c',
         OUT / (stem + '.S'), '-o', OUT / (stem + '.o')])

# 7. Archive & audit EVERY undefined symbol + zero weak_imports + section footprint
archive = OUT / 'libEldenSensors24B156.a'
archive.unlink(missing_ok=True)
objs = [
    OUT / 'EldenSscPackFs.o',
    OUT / 'EldenSensorsSmmu.o',
    OUT / 'EldenFastRpc.o',
    OUT / 'EldenSensorService.late.o',
    OUT / 'elden-sensors-hid-bindings.o',
    OUT / 'elden-sensors-hid-addresses.o',
    OUT / 'EldenSensorsProbe.o',
]
run(['xcrun', 'ar', 'rcs', archive, *objs])

defined_local, undef_local, weak_refs = set(), set(), set()
sec_totals = {}
for o in objs:
    data = o.read_bytes()
    for seg in macho(data)['segments']:
        for s in seg['sections']:
            key = f"{s['seg']},{s['name']}"
            sec_totals[key] = sec_totals.get(key, 0) + s['size']
    for n, _, k, d in object_symbols(data):
        if k == 1:
            undef_local.add(n)
            if d & 0x0040:
                weak_refs.add(n)
        elif k & 0x0e:
            defined_local.add(n)

assert not weak_refs, f'Forbidden weak_import symbols: {sorted(weak_refs)}'
ext_undef = undef_local - defined_local
kernel_syms = set()
for line in run(['xcrun', 'nm', '-g', KERNEL_SYM]).decode(errors='replace').splitlines():
    parts = line.split()
    if len(parts) >= 3 and parts[1] != 'U':
        kernel_syms.add(parts[2])
missing = sorted(ext_undef - kernel_syms)
assert not missing, f'Unresolved symbols vs live kernel ({KERNEL_SYM.name}): {missing}'

print(f'PASS: 0 unresolved symbols against {KERNEL_SYM.name} ({len(ext_undef)} external refs, incl {len(NEW_HID_BINDINGS)} IOHIDEvent bindings), 0 weak_imports')
print('Section footprint (bytes):')
for k in sorted(sec_totals):
    if sec_totals[k]:
        print(f'  {k:28s}: {sec_totals[k]:6d} B')
print(f'Archive: {archive} ({archive.stat().st_size} B, sha256={hashlib.sha256(archive.read_bytes()).hexdigest()[:16]}...)')

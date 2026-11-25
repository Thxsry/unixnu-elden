#!/usr/bin/env python3
"""Standalone offline compiler + PAC vtable & symbol auditor for EldenButtons24B156.

Reads XNU compile recipes & IOHIDEventService ABI fixture strictly READ-ONLY from the live 24B156 stage;
writes ALL build outputs strictly under artifacts/24b156/buttons/build/ (never touches the live stage or tablet).
"""
import hashlib
import json
import os
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / 'build'
OUT.mkdir(parents=True, exist_ok=True)

STAGE = Path(os.environ.get('ELDEN_STAGE_DIR', './build/stage'))
TREE = STAGE / 'out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree'
SVC_ABI_PATH = STAGE / 'board/scripts/hid-event-service-24B156.json'
HID_INC = TREE / 'build/elden-touch/include'
CPP_RECIPE = TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
C_RECIPE = TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json'
KERNEL_SYM = Path(os.environ.get('ELDEN_KERNEL_SYM', './build/kernel/kernel.macho.sym'))
if not KERNEL_SYM.is_file():
    KERNEL_SYM = Path(os.environ.get('ELDEN_KERNEL_SYM_FALLBACK', './build/kernel/kernel.macho'))

llvm_bin = Path(subprocess.check_output(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'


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


# 1. Host unit tests first
host_bin = OUT / 'test_buttons'
run(['xcrun', 'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
     '-I', HERE, HERE / 'EldenButtonsCore.c', HERE / 'test_buttons.c', '-o', host_bin])
print(run([host_bin]).decode().strip())

# 2. Cross-compile 24B156 arm64e kernel objects (-Oz)
rec_cpp = json.loads(CPP_RECIPE.read_text().strip().rstrip(','))
rec_c = json.loads(C_RECIPE.read_text().strip().rstrip(','))
sdk_kernel = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()) / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
assert sdk_kernel.is_dir(), f'{sdk_kernel} missing'
includes = ['-I', str(HERE), '-I', str(HID_INC), '-idirafter', str(sdk_kernel)]
cpp_flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
             '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
             '-Wno-deprecated-declarations', *includes]
c_flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only', '-std=c11', *includes]

run(recipe_cmd(rec_c, HERE / 'EldenButtonsCore.c', OUT / 'EldenButtonsCore.o') + c_flags, cwd=rec_c['directory'])
run(recipe_cmd(rec_cpp, HERE / 'EldenButtonsService.cpp', OUT / 'EldenButtonsService.o') + cpp_flags, cwd=rec_cpp['directory'])
run(recipe_cmd(rec_cpp, HERE / 'EldenButtonsProbe.cpp', OUT / 'EldenButtonsProbe.o') + cpp_flags, cwd=rec_cpp['directory'])

# 3. Audit EldenButtonsService 219-entry PAC vtable against hid-event-service-24B156.json
svc_abi = json.loads(SVC_ABI_PATH.read_text())
assert len(svc_abi['slots']) == 219 and svc_abi['instance_size'] == '0xc8'
svc_slots = [(int(t, 16), int(d, 16)) for t, d in svc_abi['slots']]
svc_pure = set(svc_abi['pure_slots'])
svc_family = range(*(int(x, 16) for x in svc_abi['family_text']))

svc_raw = (OUT / 'EldenButtonsService.o').read_bytes()
svc_found = object_symbols(svc_raw)
vt_name = next(n for n, _, k, _ in svc_found if n == '__ZTV19EldenButtonsService' and k != 1)
compiled, extra = object_vtable(svc_raw, svc_found, vt_name, 219)
assert all(compiled) and extra is None, 'Expected exact 219-entry EldenButtonsService vtable'

owned, original, native = [], [], []
for i, (name, word) in enumerate(compiled):
    assert (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == svc_slots[i][1]), \
        f'Slot {i} ({name}) PAC mismatch: expected div {svc_slots[i][1]:#x}, got {(word >> 32) & 0xffff:#x}'
    if '19EldenButtonsService' in name:
        owned.append(i)
    elif '17IOHIDEventService' in name:
        assert i not in svc_pure, f'Abstract slot {i} ({name}) not implemented'
        original.append(i)
    else:
        assert i < svc_abi['base_slots'] and svc_slots[i][0] not in svc_family, \
            f'Slot {i} ({name}) inherited native where IOHIDFamily overrides'
        native.append(i)
print(f'PASS: PAC vtable audit 219/219 slots exact (owned={len(owned)} orig={len(original)} native={len(native)})')

# 4. Strip __mod_init_func -> .late.o and forbid static init in Probe
run([llvm_bin / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_EldenButtonsService.cpp',
     OUT / 'EldenButtonsService.o', OUT / 'EldenButtonsService.late.o'])

probe_syms = object_symbols((OUT / 'EldenButtonsProbe.o').read_bytes())
assert all('__GLOBAL__sub_I_' not in n for n, _, _, _ in probe_syms), 'EldenButtonsProbe must have zero static initializers!'

# 5. Archive and audit EVERY undefined symbol + zero weak_import + section size budget
archive = OUT / 'libEldenButtons24B156.a'
archive.unlink(missing_ok=True)
objs = [OUT / 'EldenButtonsCore.o', OUT / 'EldenButtonsService.late.o', OUT / 'EldenButtonsProbe.o']
run(['xcrun', 'ar', 'rcs', archive, *objs])

defined_local = set()
undef_local = set()
weak_refs = set()
sec_totals = {}
for o in objs:
    data = o.read_bytes()
    for seg in macho(data)['segments']:
        for s in seg['sections']:
            key = f"{s['seg']},{s['name']}"
            sec_totals[key] = sec_totals.get(key, 0) + s['size']
    for n, _, k, d in object_symbols(data):
        if k == 1:  # N_UNDF | N_EXT
            undef_local.add(n)
            if d & 0x0040:  # N_WEAK_REF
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

print(f'PASS: 0 unresolved symbols against {KERNEL_SYM.name} ({len(ext_undef)} external refs), 0 weak_imports')
print('Section footprint (bytes):')
for k in sorted(sec_totals):
    if sec_totals[k]:
        print(f'  {k:28s}: {sec_totals[k]:6d} B')
print(f'Archive: {archive} ({archive.stat().st_size} B, sha256={hashlib.sha256(archive.read_bytes()).hexdigest()[:16]}...)')

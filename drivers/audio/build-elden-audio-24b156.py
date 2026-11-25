#!/usr/bin/env python3
"""Standalone offline compiler + symbol & size budget auditor for EldenAudio24B156 (Phase 1A/1B).

Reads XNU compile recipes & headers strictly READ-ONLY from the live 24B156 stage;
writes ALL build outputs strictly under artifacts/24b156/audio/build/ (never touches the live stage or tablet).
"""
import os
import hashlib
import json
import struct
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / 'build'
OUT.mkdir(parents=True, exist_ok=True)

STAGE = Path(os.environ.get('ELDEN_STAGE_DIR', './build/stage'))
TREE = STAGE / 'out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree'
BACKLIGHT_DIR = Path(os.environ.get('ELDEN_BACKLIGHT_DIR', str(Path(__file__).resolve().parents[1] / 'backlight-lcd/backlight')))
PMIC_DIR = STAGE / 'board/package/EldenBattery24B156/pmic'
CPP_RECIPE = TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
C_RECIPE = TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json'
KERNEL_SYM = Path(os.environ.get('ELDEN_KERNEL_SYM', './build/kernel/kernel.macho.sym'))
if not KERNEL_SYM.is_file():
    KERNEL_SYM = Path(os.environ.get('ELDEN_KERNEL_SYM_FALLBACK', './build/kernel/kernel.macho'))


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
                sections.append({'seg': segname, 'name': secname, 'va': va, 'size': length, 'fileoff': fileoff})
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


# 1. Host unit tests (links GeniI2c.c from backlight/ cleanly for host simulation)
host_bin = OUT / 'test_audio'
run(['xcrun', 'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
     '-I', HERE, '-I', BACKLIGHT_DIR,
     HERE / 'EldenAw88461.c', HERE / 'EldenAudioHw.c', HERE / 'EldenAudioReach.c',
     BACKLIGHT_DIR / 'GeniI2c.c', HERE / 'test_audio.c', '-lm', '-o', host_bin])
print(run([host_bin]).decode().strip())

# 2. Cross-compile 24B156 arm64e kernel objects (-Oz)
rec_cpp = json.loads(CPP_RECIPE.read_text().strip().rstrip(','))
rec_c = json.loads(C_RECIPE.read_text().strip().rstrip(','))
includes = ['-I', str(HERE), '-I', str(BACKLIGHT_DIR), '-I', str(PMIC_DIR)]
c_flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only', '-std=c11',
           '-fno-sanitize=signed-integer-overflow', *includes]
cpp_flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-c99-designator',
             '-Wno-reorder-init-list', '-Wno-deprecated-declarations', '-fno-sanitize=signed-integer-overflow', *includes]

c_units = ['EldenAw88461.c', 'EldenAudioHw.c', 'EldenAudioReach.c']
objs = []
for src in c_units:
    dst = OUT / (Path(src).stem + '.o')
    run(recipe_cmd(rec_c, HERE / src, dst) + c_flags, cwd=rec_c['directory'])
    objs.append(dst)

probe_obj = OUT / 'EldenAudioProbe.o'
run(recipe_cmd(rec_cpp, HERE / 'EldenAudioProbe.cpp', probe_obj) + cpp_flags, cwd=rec_cpp['directory'])
objs.append(probe_obj)

# 3. Verify zero static initializers in all objects
for o in objs:
    syms = object_symbols(o.read_bytes())
    assert all('__GLOBAL__sub_I_' not in n for n, _, _, _ in syms), f'{o.name} must not have static initializers'

# 4. Archive & verify zero unresolved symbols + zero weak_imports against live 24B156 kernel
archive = OUT / 'libEldenAudio24B156.a'
archive.unlink(missing_ok=True)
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

print(f'PASS: 0 unresolved symbols against {KERNEL_SYM.name} ({len(ext_undef)} external refs), 0 weak_imports')
print('Section footprint (bytes):')
for k in sorted(sec_totals):
    if sec_totals[k]:
        print(f'  {k:28s}: {sec_totals[k]:6d} B')
print(f'Archive: {archive} ({archive.stat().st_size} B, sha256={hashlib.sha256(archive.read_bytes()).hexdigest()[:16]}...)')

#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan/UBSan test runner + arm64e XNU 24B156 cross-compile & Mach-O footprint auditor
for TB322FC Dual Camera Phase 2 (drivers/camera-p2/).

Strictly READ-ONLY against all live build stages.
Writes temporary build outputs only under /tmp/elden-cam-p2-check/.
"""
import os
import json
import re
import shutil
import struct
import subprocess
from pathlib import Path

P2_DIR = Path(__file__).resolve().parent
P3_DIR = Path(os.environ.get('ELDEN_CAM_P3_DIR', str(P2_DIR.parent / 'camera-p3')))
P1_DIR = Path(os.environ.get('ELDEN_CAM_P1_DIR', str(P2_DIR.parent / 'camera')))
BL_DIR = Path(os.environ.get('ELDEN_BACKLIGHT_DIR', str(P2_DIR.parent / 'backlight-lcd/backlight')))
STAGE = Path(os.environ.get('ELDEN_STAGE_DIR', './build/stage'))
TREE = STAGE / 'out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree'

WORK = Path('/tmp/elden-cam-p2-check')
if WORK.exists():
    shutil.rmtree(WORK)
WORK.mkdir(parents=True)


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], stderr=subprocess.STDOUT, text=True, **kw)
    except subprocess.CalledProcessError as e:
        raise SystemExit(f'FAILED ({e.returncode}): {" ".join(str(x) for x in cmd)}\n{e.output}')


# ---------------- 1. Host ASan/UBSan Tests ----------------
HOST_BIN = WORK / 'test_camera_p2'
SAN_FLAGS = [
    '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
]
run([
    'xcrun', 'clang', *SAN_FLAGS,
    '-I', P2_DIR,
    '-I', P1_DIR,
    P1_DIR / 'EldenWl2868c.c',
    P1_DIR / 'EldenCamCci.c',
    P1_DIR / 'EldenCamSensor.c',
    P2_DIR / 'EldenCamModes.c',
    P2_DIR / 'EldenCamCsiphy.c',
    P2_DIR / 'EldenCamIfeRdi.c',
    P2_DIR / 'tests/test_camera_p2.c',
    '-o', HOST_BIN,
])
print(run([HOST_BIN]).strip())

# ---------------- 2. Cross-compile arm64e XNU 24B156 Kernel Objects ----------------
OBJ_DIR = WORK / 'arm64e-obj'
OBJ_DIR.mkdir()

rec_c = json.loads((TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
rec_cpp = json.loads((TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
sdk_kernel = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path']).strip()) / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
llvm_bin = Path(run(['brew', '--prefix', 'llvm']).strip()) / 'bin'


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


XNU_OSFMK = TREE / '.cache/xnu-work/osfmk'
XNU_BSD = TREE / '.cache/xnu-work/bsd'
XNU_LIBKERN = TREE / '.cache/xnu-work/libkern'

INCLUDES = [
    '-I', P3_DIR,
    '-I', P2_DIR,
    '-I', P1_DIR,
    '-I', BL_DIR,
    '-I', os.environ.get('ELDEN_SM8750_PLAT_INC', str(P2_DIR.parents[1] / 'soc/sm8750/include')),
    '-I', XNU_OSFMK,
    '-I', XNU_BSD,
    '-I', XNU_LIBKERN,
    '-idirafter', sdk_kernel,
]
C_FLAGS = [
    '-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only', '-std=c11',
    '-fno-sanitize=signed-integer-overflow', *INCLUDES,
]
CPP_FLAGS = [
    '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
    '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
    '-Wno-deprecated-declarations', '-fno-sanitize=signed-integer-overflow', '-mgeneral-regs-only',
    *INCLUDES,
]

P2_C_SRCS = ['EldenCamModes.c', 'EldenCamCsiphy.c', 'EldenCamIfeRdi.c']
P2_CPP_SRCS = ['EldenCamP2Probe.cpp']

objs = []
for src in P2_C_SRCS:
    dst = OBJ_DIR / (Path(src).stem + '.o')
    run(recipe_cmd(rec_c, P2_DIR / src, dst) + C_FLAGS, cwd=rec_c['directory'])
    objs.append(dst)
for src in P2_CPP_SRCS:
    dst = OBJ_DIR / (Path(src).stem + '.o')
    run(recipe_cmd(rec_cpp, P2_DIR / src, dst) + CPP_FLAGS, cwd=rec_cpp['directory'])
    objs.append(dst)

print(f'\n[OK] All {len(objs)} Phase 2 arm64e XNU 24B156 kernel objects compiled with 0 warnings (-Oz -Wall -Wextra -Werror -mgeneral-regs-only)')


# ---------------- 3. Audit Mach-O Sections, Static Constructors, and FP/SIMD ----------------
def parse_obj(path: Path):
    data = path.read_bytes()
    magic, cpu, _, _, ncmds = struct.unpack_from('<5I', data)
    assert magic == 0xfeedfacf and cpu == 0x100000c, f'Not arm64 Mach-O: {path}'
    off = 32
    secs = {}
    syms = []
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<2I', data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            for i in range(nsects):
                at = off + 72 + 80 * i
                sec = data[at:at + 16].rstrip(b'\0').decode()
                seg = data[at + 16:at + 32].rstrip(b'\0').decode()
                _, length = struct.unpack_from('<QQ', data, at + 32)
                secs[f'{seg},{sec}'] = secs.get(f'{seg},{sec}', 0) + length
        elif cmd == 2:  # LC_SYMTAB
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', data, off + 8)
            for i in range(nsyms):
                ix, kind, _, _, _ = struct.unpack_from('<IBBHQ', data, symoff + i * 16)
                name = data[stroff + ix:data.index(b'\0', stroff + ix)].decode()
                syms.append((name, kind))
        off += sz
    return secs, syms


def audit_fp_simd(obj: Path):
    dis = run([llvm_bin / 'llvm-objdump', '-d', str(obj)])
    bad = []
    for line in dis.splitlines():
        parts = line.split('\t')
        if len(parts) < 3:
            continue
        mnem = parts[2].strip().split()[0] if parts[2].strip() else ''
        ops = parts[3] if len(parts) > 3 else ''
        if mnem.startswith('f') or mnem in ('ins', 'umov', 'smov', 'dup', 'cnt', 'ld1', 'st1'):
            bad.append(line.strip())
        elif re.search(r'\b[vqds][0-9]+\b', ops):
            bad.append(line.strip())
    return bad


def bucket(secs):
    text_exec = secs.get('__TEXT,__text', 0) + secs.get('__TEXT_EXEC,__text', 0)
    text_ro = sum(v for k, v in secs.items() if k.startswith('__TEXT,') and k != '__TEXT,__text')
    const_keys = ('__DATA,__const', '__DATA,__auth_ptr')
    data_const = sum(v for k, v in secs.items() if k.startswith('__DATA_CONST,') or k in const_keys)
    data_rw = sum(v for k, v in secs.items() if k.startswith('__DATA,') and k not in const_keys)
    return text_exec, text_ro, data_const, data_rw


print('\n=== ARM64E 24B156 PHASE 2 KERNEL OBJECT AUDIT ===')
print(f'{"Object":24s} {"__text":>8s} {"__TEXT_ro":>10s} {"__DATA_C":>10s} {"__DATA_rw":>10s} {"ctors":>6s} {"FP/SIMD":>8s}')
tot = [0, 0, 0, 0]
for o in objs:
    secs, syms = parse_obj(o)
    t, ro, dc, rw = bucket(secs)
    ctors = secs.get('__DATA,__mod_init_func', 0) + sum(1 for n, _ in syms if '__GLOBAL__sub_I_' in n)
    fp = audit_fp_simd(o)
    assert ctors == 0, f'{o.name} has static constructors ({ctors})!'
    assert not fp, f'{o.name} has FP/SIMD instructions: {fp[:5]}'
    for idx, val in enumerate((t, ro, dc, rw)):
        tot[idx] += val
    print(f'{o.name:24s} {t:8d} {ro:10d} {dc:10d} {rw:10d} {ctors:6d} {len(fp):8d}')

print('-' * 78)
print(f'{"CAMERA PHASE 2 TOTAL":24s} {tot[0]:8d} {tot[1]:10d} {tot[2]:10d} {tot[3]:10d} {0:6d} {0:8d}')

assert tot[3] <= 256, f'__DATA_rw budget exceeded: {tot[3]} B > 256 B!'
print(f'[OK] Footprint audit passed: __DATA_rw = {tot[3]} B <= 256 B (includes 2 SYSCTL_PROC OIDs), 0 static ctors, 0 FP/SIMD.')

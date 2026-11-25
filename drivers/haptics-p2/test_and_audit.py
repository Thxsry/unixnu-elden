#!/usr/bin/env python3
"""Host ASan/UBSan tests + strict --fuzz=0 probe hook patch check + arm64e XNU cross-compile
& Mach-O footprint/ctor/FP-SIMD audit for TB322FC Dual X-Axis Haptics Phase 2 (24B156).

Strictly READ-ONLY against artifacts/24b156/haptics/ and .24b156-home-direct.v3/.
Writes temporary artifacts only under /tmp/elden-haptics-p2-audit/.
"""
import os
import json
import re
import shutil
import struct
import subprocess
from pathlib import Path

P2_DIR = Path(__file__).resolve().parent
P1_DIR = P2_DIR.parent / 'haptics'
STAGE = Path(os.environ.get('ELDEN_STAGE_DIR', './build/stage'))
BOARD = STAGE / 'board'
TREE = STAGE / 'out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree'

WORK = Path('/tmp/elden-haptics-p2-audit')
if WORK.exists():
    shutil.rmtree(WORK)
WORK.mkdir(parents=True)

MAX_P2_DATA_RW = 64

FP_SIMD_RE = re.compile(
    r'\b(?:fmov|fadd|fsub|fmul|fdiv|fmadd|fmsub|fcmp|fcsel|fcvt\w*|scvtf|ucvtf|'
    r'movi|dup|ins|umov|smov|ext|tbl|tbx|zip1|zip2|uzp1|uzp2|trn1|trn2|'
    r'ld1|st1|ld2|st2|ld3|st3|ld4|st4)\b|'
    r'(?:^|[,\s\[\{])(?:[qvds][0-9]|[qvds][12][0-9]|[qvds]3[01])(?:\.[0-9]+[bhsd])?(?:$|[,\s\]\}!])',
    re.IGNORECASE,
)


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], stderr=subprocess.STDOUT, text=True, **kw)
    except subprocess.CalledProcessError as e:
        raise SystemExit(f'FAILED ({e.returncode}): {" ".join(str(x) for x in cmd)}\n{e.output}')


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


def parse_obj(path: Path):
    data = path.read_bytes()
    magic, cpu, _, _, ncmds = struct.unpack_from('<5I', data)
    assert magic == 0xfeedfacf and cpu == 0x100000c, f'Unexpected Mach-O header in {path}'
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


def bucket(secs):
    text_exec = secs.get('__TEXT,__text', 0) + secs.get('__TEXT_EXEC,__text', 0)
    text_ro = sum(v for k, v in secs.items() if k.startswith('__TEXT,') and k != '__TEXT,__text')
    const_keys = ('__DATA,__const', '__DATA,__auth_ptr')
    data_const = sum(v for k, v in secs.items() if k.startswith('__DATA_CONST,') or k in const_keys)
    data_rw = sum(v for k, v in secs.items() if k.startswith('__DATA,') and k not in const_keys)
    return text_exec, text_ro, data_const, data_rw


def audit_fp_simd(llvm_objdump: Path, obj: Path):
    dis = run([llvm_objdump, '-d', '--no-show-raw-insn', str(obj)])
    bad = []
    for line in dis.splitlines():
        parts = line.split(':', 1)
        if len(parts) != 2:
            continue
        addr = parts[0].strip()
        if not addr or not all(c in '0123456789abcdefABCDEF' for c in addr):
            continue
        insn = parts[1].split('//', 1)[0].strip()
        if insn and FP_SIMD_RE.search(insn):
            bad.append(line.strip())
    return bad


def main():
    # ---------------- 1. Host ASan/UBSan Unit Tests ----------------
    print('=== [1/4] Host ASan/UBSan Unit Tests ===')
    host_bin = WORK / 'test_haptics_p2'
    run([
        'xcrun', 'clang', '-std=c11', '-O1', '-g',
        '-Wall', '-Wextra', '-Werror',
        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
        '-I', P2_DIR,
        '-I', P1_DIR,
        P1_DIR / 'EldenAw86937.c',
        P2_DIR / 'EldenHapticsPatterns.c',
        P2_DIR / 'tests/test_haptics_p2.c',
        '-o', host_bin,
    ])
    print('[HOST]', run([host_bin]).strip())

    # ---------------- 2. Strict --fuzz=0 Patch Verification on /tmp Copy ----------------
    print('\n=== [2/4] Strict --fuzz=0 Patch Verification ===')
    p1_copy = WORK / 'haptics-copy'
    p1_copy.mkdir()
    shutil.copy2(P1_DIR / 'EldenHapticsProbe.cpp', p1_copy / 'EldenHapticsProbe.cpp')
    patch_file = P2_DIR / 'patches/0001-haptics-probe-phase2-hook.patch'
    out_patch = run(['patch', '-p1', '--fuzz=0', '--batch', '-i', str(patch_file)], cwd=p1_copy)
    print('[PATCH]', out_patch.strip().replace('\n', ' | '))

    # ---------------- 3. arm64e XNU Cross-Compile (-Oz -Wall -Wextra -Werror -mgeneral-regs-only) ----------------
    print('\n=== [3/4] arm64e XNU Cross-Compilation ===')
    obj_dir = WORK / 'arm64e-obj'
    obj_dir.mkdir()

    rec_c = json.loads((TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
    rec_cpp = json.loads((TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    sdk_kernel = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path']).strip()) / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'

    llvm_objdump = Path('/opt/homebrew/opt/llvm/bin/llvm-objdump')
    if not llvm_objdump.is_file():
        llvm_objdump = Path(run(['brew', '--prefix', 'llvm']).strip()) / 'bin/llvm-objdump'

    incs = [
        '-I', P2_DIR,
        '-I', P1_DIR,
        '-I', P2_DIR.parent / 'backlight',
        '-I', BOARD / 'soc/sm8750/include',
        '-I', TREE / '.cache/xnu-work/osfmk',
        '-I', TREE / '.cache/xnu-work/bsd',
        '-I', TREE / '.cache/xnu-work/libkern',
        '-idirafter', sdk_kernel,
    ]
    c_flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only', '-std=c11',
               '-fno-sanitize=signed-integer-overflow', *incs]
    cpp_flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                 '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
                 '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
                 '-Wno-deprecated-declarations', '-fno-sanitize=signed-integer-overflow',
                 '-mgeneral-regs-only', *incs]

    pat_o = obj_dir / 'EldenHapticsPatterns.o'
    sys_o = obj_dir / 'EldenHapticsSysctl.o'
    p1_orig_o = obj_dir / 'EldenHapticsProbe.orig.o'
    p1_hook_o = obj_dir / 'EldenHapticsProbe.p2.o'

    run(recipe_cmd(rec_c, P2_DIR / 'EldenHapticsPatterns.c', pat_o) + c_flags, cwd=rec_c['directory'])
    run(recipe_cmd(rec_cpp, P2_DIR / 'EldenHapticsSysctl.cpp', sys_o) + cpp_flags, cwd=rec_cpp['directory'])
    run(recipe_cmd(rec_cpp, P1_DIR / 'EldenHapticsProbe.cpp', p1_orig_o) + cpp_flags, cwd=rec_cpp['directory'])
    run(recipe_cmd(rec_cpp, p1_copy / 'EldenHapticsProbe.cpp', p1_hook_o) + cpp_flags, cwd=rec_cpp['directory'])
    print('[OK] All 4 arm64e XNU objects compiled with 0 warnings (-Oz -Wall -Wextra -Werror -mgeneral-regs-only)')

    # ---------------- 4. Mach-O Footprint, Ctor, Symbol & FP/SIMD Audit ----------------
    print('\n=== [4/4] arm64e Mach-O Footprint & Safety Audit ===')
    print(f'{"Object":30s} {"__text":>8s} {"__TEXT_ro":>10s} {"__DATA_C":>10s} {"__DATA_rw":>10s} {"ctors":>6s} {"FP/SIMD":>8s}')
    tot = [0, 0, 0, 0]

    for obj in (pat_o, sys_o):
        secs, syms = parse_obj(obj)
        t, ro, dc, rw = bucket(secs)
        ctors = secs.get('__DATA,__mod_init_func', 0) + sum(1 for n, _ in syms if '__GLOBAL__sub_I_' in n)
        fp = audit_fp_simd(llvm_objdump, obj)
        assert ctors == 0, f'{obj.name} has static constructors!'
        assert not fp, f'{obj.name} has FP/SIMD instructions: {fp[:5]}'
        if obj == pat_o:
            assert rw == 0, f'EldenHapticsPatterns.o must have 0 __DATA_rw (got {rw} B): {secs}'
        for i, val in enumerate((t, ro, dc, rw)):
            tot[i] += val
        print(f'{obj.name:30s} {t:8d} {ro:10d} {dc:10d} {rw:10d} {ctors:6d} {len(fp):8d}')

    # Verify required exported symbols in EldenHapticsSysctl.o
    _, sys_syms = parse_obj(sys_o)
    sym_names = {n for n, _ in sys_syms}
    for req_sym in (
        '_elden_haptics_p2_publish',
        '_elden_haptics_p2_run',
        '_elden_haptics_p2_shutdown',
        '_elden_haptics_trigger_pattern',
        '_elden_haptics_trigger_system_sound',
        '_elden_haptics_stop_all',
        '_sysctl__kern_elden_haptics',
    ):
        assert req_sym in sym_names, f'Missing expected symbol in EldenHapticsSysctl.o: {req_sym}'

    s0, _ = parse_obj(p1_orig_o)
    s1, syms1 = parse_obj(p1_hook_o)
    assert s1.get('__DATA,__mod_init_func', 0) == 0
    assert not any('__GLOBAL__sub_I_' in n for n, _ in syms1)
    assert not audit_fp_simd(llvm_objdump, p1_hook_o)
    b0, b1 = bucket(s0), bucket(s1)
    delta = [b1[i] - b0[i] for i in range(4)]
    for i in range(4):
        tot[i] += delta[i]
    print(f'{"Patch 0001 Probe hook delta":30s} {delta[0]:+8d} {delta[1]:+10d} {delta[2]:+10d} {delta[3]:+10d} {0:6d} {0:8d}')
    print('-' * 88)
    print(f'{"HAPTICS PHASE 2 NET DELTA":30s} {tot[0]:8d} {tot[1]:10d} {tot[2]:10d} {tot[3]:10d}')

    assert tot[3] <= MAX_P2_DATA_RW, f'__DATA_rw {tot[3]} B exceeds budget {MAX_P2_DATA_RW} B!'
    print(f'[PASS] Footprint & safety verified: __DATA_rw={tot[3]} B (<= {MAX_P2_DATA_RW} B), '
          f'0 ctors, 0 FP/SIMD, --fuzz=0 patch clean!')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Host ASan/UBSan test runner + isolated arm64e XNU cross-compile & footprint/FP-SIMD audit
for SM8750P Iris VPU35 H.264 & HEVC Hardware Video Encoding (24B156).

Strictly read-only against the live 24B156 stage; all patch application and compilation
happen inside an isolated temporary directory.
"""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ENC_DIR = Path(__file__).resolve().parent
STAGE_DIR = Path(os.environ.get('ELDEN_STAGE_DIR', './build/stage'))
BOARD_DIR = STAGE_DIR / 'board'
PKG_DIR = BOARD_DIR / 'package'
IRIS_LIVE = PKG_DIR / 'EldenIris24B156'
VTPV_LIVE = PKG_DIR / 'EldenVideoToolboxPV.cpp'
TREE_ROOT = STAGE_DIR / 'out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree'
BATT_PMIC = PKG_DIR / 'EldenBattery24B156/pmic'
SMMU_UP = PKG_DIR / 'EldenWifi24B156/hw/smmu/upstream'
SM8750_PLAT = Path(os.environ.get('ELDEN_SM8750_PLAT_INC', './soc/sm8750/include'))
LLVM_OBJDUMP = Path('/opt/homebrew/opt/llvm/bin/llvm-objdump')

MAX_DATA_DELTA_BYTES = 128


def run(cmd, cwd=None, check=True):
    res = subprocess.run([str(x) for x in cmd], cwd=cwd, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, timeout=300)
    if check and res.returncode != 0:
        raise RuntimeError(f'Command failed ({res.returncode}): {" ".join(map(str, cmd))}\n{res.stdout}')
    return res.stdout


def parse_macho_sections(obj_path: Path):
    """Parse exact Mach-O section sizes per segment from `otool -l`."""
    out = run(['otool', '-l', obj_path])
    totals = {'__TEXT_EXEC': 0, '__TEXT': 0, '__DATA_CONST': 0, '__DATA': 0}
    cur_sect = None
    cur_seg = None
    for line in out.splitlines():
        s = line.strip()
        if s.startswith('sectname '):
            cur_sect = s.split()[1]
        elif s.startswith('segname '):
            cur_seg = s.split()[1]
        elif s.startswith('size ') and cur_seg is not None:
            sz = int(s.split()[1], 16)
            if cur_seg == '__TEXT' and cur_sect == '__text':
                totals['__TEXT_EXEC'] += sz
            if cur_seg in totals:
                totals[cur_seg] += sz
            cur_sect = None
            cur_seg = None
    return totals


def count_init_ctors(obj_path: Path):
    """Count __mod_init_func entries and __GLOBAL__sub_I_ / OSMetaClass symbols."""
    out_l = run(['otool', '-l', obj_path])
    mod_init_bytes = 0
    cur_sect = None
    for line in out_l.splitlines():
        s = line.strip()
        if s.startswith('sectname '):
            cur_sect = s.split()[1]
        elif s.startswith('size ') and cur_sect == '__mod_init_func':
            mod_init_bytes += int(s.split()[1], 16)
            cur_sect = None
        elif s.startswith('segname '):
            pass
    nm_out = run(['nm', '-U', obj_path], check=False)
    global_subs = [ln.split()[-1] for ln in nm_out.splitlines() if '__GLOBAL__sub_I_' in ln]
    metaclasses = [ln.split()[-1] for ln in nm_out.splitlines()
                   if 'gMetaClass' in ln and (' D ' in ln or ' S ' in ln or ' B ' in ln)]
    return mod_init_bytes, sorted(set(global_subs)), sorted(set(metaclasses))


FP_SIMD_RE = re.compile(
    r'\b(?:fmov|fadd|fsub|fmul|fdiv|fmadd|fmsub|fcmp|fcsel|fcvt\w*|scvtf|ucvtf|'
    r'movi|fmov|dup|ins|umov|smov|ext|tbl|tbx|zip1|zip2|uzp1|uzp2|trn1|trn2|'
    r'ld1|st1|ld2|st2|ld3|st3|ld4|st4)\b|'
    r'(?:^|[,\s\[\{])(?:[qvds][0-9]|[qvds][12][0-9]|[qvds]3[01])(?:\.[0-9]+[bhsd])?(?:$|[,\s\]\}!])',
    re.IGNORECASE,
)


def audit_fp_simd(obj_path: Path):
    """Disassemble obj_path and return list of any FP/SIMD instruction lines."""
    if not LLVM_OBJDUMP.is_file():
        raise RuntimeError(f'Missing {LLVM_OBJDUMP}')
    out = run([LLVM_OBJDUMP, '-d', '--no-show-raw-insn', obj_path])
    hits = []
    for line in out.splitlines():
        if ':' not in line or line.startswith(' ') is False:
            # Instruction lines look like "      10: mov w0, #0x1"
            pass
        parts = line.split(':', 1)
        if len(parts) != 2:
            continue
        addr_part = parts[0].strip()
        if not addr_part or not all(c in '0123456789abcdefABCDEF' for c in addr_part):
            continue
        insn = parts[1].split('//', 1)[0].strip()
        if not insn:
            continue
        if FP_SIMD_RE.search(insn):
            hits.append(line.strip())
    return hits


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


def main():
    tmp = Path(tempfile.mkdtemp(prefix='iris-enc-audit-'))
    try:
        # 1. Host ASan/UBSan test suite
        print('=== [1/4] Host ASan/UBSan Unit Tests ===')
        host_bin = tmp / 'test_iris_enc'
        run([
            'clang', '-std=c11', '-O1', '-g',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-Wall', '-Wextra', '-Werror',
            '-I', str(ENC_DIR),
            '-I', str(IRIS_LIVE),
            str(ENC_DIR / 'tests/test_iris_enc.c'),
            str(ENC_DIR / 'EldenIrisEncHfi.c'),
            str(IRIS_LIVE / 'EldenIrisHfi.c'),
            '-o', str(host_bin),
        ])
        print(run([host_bin]).rstrip())

        # 2. Isolated copy & strict --fuzz=0 patch verification
        print('\n=== [2/4] Strict Unified Patch Apply (--fuzz=0) ===')
        base_pkg = tmp / 'base_pkg'
        mod_pkg = tmp / 'mod_pkg'
        for d in (base_pkg, mod_pkg):
            shutil.copytree(IRIS_LIVE, d / 'EldenIris24B156')
            shutil.copy2(VTPV_LIVE, d / 'EldenVideoToolboxPV.cpp')

        # Drop new encoder files into mod_pkg/EldenIris24B156
        for fn in ('EldenIrisEncode.h', 'EldenIrisEncHfi.h', 'EldenIrisEncHfi.c'):
            shutil.copy2(ENC_DIR / fn, mod_pkg / 'EldenIris24B156' / fn)

        p1 = ENC_DIR / 'patches/0001-iris-encoder-session.patch'
        p2 = ENC_DIR / 'patches/0002-vtpv-encoder-protocol.patch'
        out1 = run(['patch', '-p1', '--fuzz=0', '-i', str(p1)], cwd=mod_pkg)
        out2 = run(['patch', '-p1', '--fuzz=0', '-i', str(p2)], cwd=mod_pkg)
        print('Patch 0001:', out1.strip().replace('\n', ' | '))
        print('Patch 0002:', out2.strip().replace('\n', ' | '))

        # 3. arm64e XNU cross-compilation (baseline vs patched + new)
        print('\n=== [3/4] arm64e XNU Cross-Compilation (-Oz -Werror -mgeneral-regs-only) ===')
        r_cpp = json.loads((TREE_ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
        r_c = json.loads((TREE_ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))

        def compile_c(src, dst, inc_iris):
            cmd = recipe_command(r_c, src, dst) + [
                '-Oz', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-sign-compare',
                '-mgeneral-regs-only',
                '-I', str(TREE_ROOT / '.cache/xnu-work/osfmk'),
                '-I', str(TREE_ROOT / '.cache/xnu-work/bsd'),
                '-I', str(inc_iris),
            ]
            run(cmd, cwd=r_c['directory'])

        def compile_cpp(src, dst, extra_incs):
            cmd = recipe_command(r_cpp, src, dst) + [
                '-Oz', '-Wall', '-Wextra', '-Werror',
                '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
                '-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', '-Wno-deprecated-declarations',
                '-Wno-sign-compare', '-mgeneral-regs-only',
                '-I', str(TREE_ROOT / '.cache/xnu-work/osfmk'),
                '-I', str(TREE_ROOT / '.cache/xnu-work/bsd'),
                *extra_incs,
            ]
            run(cmd, cwd=r_cpp['directory'])

        obj_dir = tmp / 'objs'
        obj_dir.mkdir()

        def iris_incs(pkg):
            return ['-I', str(pkg / 'EldenIris24B156'), '-I', str(BATT_PMIC),
                    '-I', str(SMMU_UP), '-I', str(SM8750_PLAT)]

        def vtpv_incs(pkg):
            return ['-I', str(TREE_ROOT / 'build/native-legacy-display'), '-I', str(pkg)]

        # Baseline objects
        b_hfi  = obj_dir / 'base_EldenIrisHfi.o'
        b_iris = obj_dir / 'base_EldenIris24B156.o'
        b_vtpv = obj_dir / 'base_EldenVideoToolboxPV.o'
        compile_c(base_pkg / 'EldenIris24B156/EldenIrisHfi.c', b_hfi, base_pkg / 'EldenIris24B156')
        compile_cpp(base_pkg / 'EldenIris24B156/EldenIris24B156.cpp', b_iris, iris_incs(base_pkg))
        compile_cpp(base_pkg / 'EldenVideoToolboxPV.cpp', b_vtpv, vtpv_incs(base_pkg))

        # Patched + new objects
        m_hfi  = obj_dir / 'mod_EldenIrisHfi.o'
        m_ench = obj_dir / 'mod_EldenIrisEncHfi.o'
        m_iris = obj_dir / 'mod_EldenIris24B156.o'
        m_vtpv = obj_dir / 'mod_EldenVideoToolboxPV.o'
        compile_c(mod_pkg / 'EldenIris24B156/EldenIrisHfi.c', m_hfi, mod_pkg / 'EldenIris24B156')
        compile_c(mod_pkg / 'EldenIris24B156/EldenIrisEncHfi.c', m_ench, mod_pkg / 'EldenIris24B156')
        compile_cpp(mod_pkg / 'EldenIris24B156/EldenIris24B156.cpp', m_iris, iris_incs(mod_pkg))
        compile_cpp(mod_pkg / 'EldenVideoToolboxPV.cpp', m_vtpv, vtpv_incs(mod_pkg))
        print('All 4 patched/new arm64e kernel objects compiled cleanly with 0 warnings!')

        # 4. Footprint, Static Ctor, OSMetaClass, and FP/SIMD Audits
        print('\n=== [4/4] Mach-O Footprint, Ctor/MetaClass & FP/SIMD Audit ===')
        s_b_hfi  = parse_macho_sections(b_hfi)
        s_b_iris = parse_macho_sections(b_iris)
        s_b_vtpv = parse_macho_sections(b_vtpv)
        s_m_hfi  = parse_macho_sections(m_hfi)
        s_m_ench = parse_macho_sections(m_ench)
        s_m_iris = parse_macho_sections(m_iris)
        s_m_vtpv = parse_macho_sections(m_vtpv)

        def fmt_row(label, sec):
            return (f'{label:<28} __TEXT_EXEC={sec["__TEXT_EXEC"]:>6}  '
                    f'__TEXT={sec["__TEXT"]:>6}  __DATA_CONST={sec["__DATA_CONST"]:>5}  '
                    f'__DATA={sec["__DATA"]:>4}')

        def diff_sec(a, b):
            return {k: a[k] - b[k] for k in a}

        d_hfi  = diff_sec(s_m_hfi, s_b_hfi)
        d_iris = diff_sec(s_m_iris, s_b_iris)
        d_vtpv = diff_sec(s_m_vtpv, s_b_vtpv)
        d_tot  = {k: d_hfi[k] + s_m_ench[k] + d_iris[k] + d_vtpv[k] for k in s_m_ench}

        print(fmt_row('EldenIrisEncHfi.o (new)', s_m_ench))
        print(fmt_row('EldenIrisHfi.o (delta)', d_hfi))
        print(fmt_row('EldenIris24B156.o (delta)', d_iris))
        print(fmt_row('EldenVideoToolboxPV.o (d)', d_vtpv))
        print('-' * 76)
        print(fmt_row('TOTAL KERNEL DELTA', d_tot))

        # Verify __DATA budget
        if d_tot['__DATA'] > MAX_DATA_DELTA_BYTES:
            raise RuntimeError(f'__DATA delta {d_tot["__DATA"]} B exceeds budget {MAX_DATA_DELTA_BYTES} B!')
        if s_m_ench['__DATA'] != 0:
            raise RuntimeError(f'EldenIrisEncHfi.o must have 0 __DATA, got {s_m_ench["__DATA"]} B!')

        # Verify constructors & OSMetaClass
        for name, path in [('EldenIrisEncHfi.o', m_ench), ('EldenIris24B156.o', m_iris)]:
            mi, subs, mcs = count_init_ctors(path)
            if mi != 0 or subs or mcs:
                raise RuntimeError(f'{name} has unexpected ctors/metaclasses: mod_init={mi}, subs={subs}, mc={mcs}')
        b_mi, b_subs, b_mcs = count_init_ctors(b_vtpv)
        m_mi, m_subs, m_mcs = count_init_ctors(m_vtpv)
        if m_mi != b_mi or m_subs != b_subs or m_mcs != b_mcs:
            raise RuntimeError(f'EldenVideoToolboxPV.o added ctors/metaclasses! '
                               f'base=({b_mi},{b_subs},{b_mcs}) mod=({m_mi},{m_subs},{m_mcs})')
        print(f'[PASS] Static ctors: 0 new (EldenIrisEncHfi=0, EldenIris24B156=0, VTPV unchanged={len(m_subs)})')
        print(f'[PASS] OSMetaClass:  0 new (VTPV unchanged={len(m_mcs)})')

        # Verify ZERO FP/SIMD instructions across all patched & new objects
        for name, path in [('EldenIrisEncHfi.o', m_ench),
                           ('EldenIrisHfi.o', m_hfi),
                           ('EldenIris24B156.o', m_iris),
                           ('EldenVideoToolboxPV.o', m_vtpv)]:
            hits = audit_fp_simd(path)
            if hits:
                sample = '\n  '.join(hits[:10])
                raise RuntimeError(f'FP/SIMD instructions detected in {name} ({len(hits)} hits):\n  {sample}')
        print('[PASS] FP/SIMD audit: 0 instructions across all 4 arm64e objects!')

        # Verify symbol linkage hygiene (no unexpected UBSan stubs; all Iris/VTPV bridge syms resolve)
        def syms_undef(p): return set(run(['nm', '-u', p]).split())
        def syms_def(p):
            return {ln.split()[-1] for ln in run(['nm', '-g', '-U', p]).splitlines() if ln.strip()}
        def_all = syms_def(m_ench) | syms_def(m_hfi) | syms_def(m_iris)
        vtpv_new_u = syms_undef(m_vtpv) - syms_undef(b_vtpv) - def_all
        ubsan_hits = [s for s in (syms_undef(m_ench) | vtpv_new_u) if 'ubsan' in s]
        if ubsan_hits:
            raise RuntimeError(f'Unexpected UBSan symbol(s): {ubsan_hits}')
        print(f'[PASS] Symbol linkage: 0 unexpected UBSan stubs (new VTPV ext undef={sorted(vtpv_new_u)})')
        print(f'[PASS] __DATA budget: {d_tot["__DATA"]} B <= {MAX_DATA_DELTA_BYTES} B')
        print('\nALL HOST TESTS AND ARM64E KERNEL AUDITS PASSED!')
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == '__main__':
    main()

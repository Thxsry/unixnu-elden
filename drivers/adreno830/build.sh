#!/bin/bash
# Self-contained build & verification script for a830-perf-v27 (isolated from v26).
# Compiles all 9 updated Adreno 830 kernel objects into obj/*.o with -mgeneral-regs-only (arm64e PAC).
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT="${ELDEN_PROJECT_ROOT:-$(cd "$(dirname "$0")/../.." && pwd)}"
STAGE="$PROJECT/artifacts/24b156/.24b156-home-direct.v3"
TREE="$STAGE/out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree"
REF_ARCHIVE="$PROJECT/elden-upstream-board/out/24b156-home-direct-v23c5a/libEldenAdreno830Metal-v23c5a.a"
XNU_UNPRE="$TREE/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf"

SRC="$DIR/src"
OBJ="$DIR/obj"
mkdir -p "$OBJ"

SOURCES=(
  A830Cp
  A830Dcvs
  A830Fence
  A830Gmu
  A830Irq
  A830PowerState
  A830Preempt
  A830Recovery
  A830SelfTest
  A830Smmu
  A830Zap
  Adreno830Start
  Adreno830Status
  EldenAdreno830MetalBoard
  NativeAdrenoGmuContext
  NativeAdrenoGmuMemory
  NativeAdrenoGpuContext
  NativeAdrenoMemory
  NativeAdrenoPublish
  NativeAdrenoRing
  NativeAdrenoSubmit
  NativeAdrenoSync
  NativeAdrenoUserClient
  NativeAdrenoVm
)

echo "=== Compiling ${#SOURCES[@]} v27 A830 kernel objects (-mgeneral-regs-only, arm64e PAC) ==="
for name in "${SOURCES[@]}"; do
  echo "  CC $name.cpp -> obj/$name.o"
  python3 "$DIR/compile.py" "$TREE" "$SRC/$name.cpp" "$OBJ/$name.o"
done

echo "=== Auditing compiled v27 objects (arch/PAC, FP/SIMD, static ctors, symbols, strings) ==="
python3 - "$OBJ" "$REF_ARCHIVE" "$XNU_UNPRE" <<'PY'
import pathlib, re, subprocess, sys, tempfile

obj_dir = pathlib.Path(sys.argv[1])
ref_archive = pathlib.Path(sys.argv[2])
xnu_unpre = pathlib.Path(sys.argv[3])
objs = sorted(obj_dir.glob('*.o'))
assert len(objs) >= 21, f'expected >=21 .o files, got {len(objs)}: {[o.name for o in objs]}'

fp_re = re.compile(r'\b([vqdsh][0-9]+|fmov|fadd|fsub|fmul|fdiv|fcmp|fcvt|movi|ld[1-4]|st[1-4])\b')
pac_re = re.compile(r'\b(pacibsp|paciasp|retab|retaa|pacda|pacdb|pacia|pacib|autda|autdb|autia|autib|blraa|blrab)\b')

total_fp = 0
for obj in objs:
    hdr = subprocess.check_output(['xcrun', 'otool', '-hv', str(obj)], text=True).strip().splitlines()[-1]
    assert 'ARM64' in hdr and 'E' in hdr and 'KER00' in hdr, f'{obj.name}: bad Mach-O header: {hdr}'

    dis = subprocess.check_output(['xcrun', 'objdump', '-d', str(obj)], text=True)
    fp_hits = []
    pac_hits = 0
    for line in dis.splitlines():
        if '\t' not in line:
            continue
        parts = line.split('\t')
        if len(parts) < 2:
            continue
        insn = '\t'.join(parts[1:]).split(';')[0]
        if pac_re.search(insn):
            pac_hits += 1
        if fp_re.search(insn):
            fp_hits.append(line.strip())

    ctors = subprocess.check_output(['xcrun', 'otool', '-l', str(obj)], text=True).count('__mod_init_func')
    # NativeAdrenoPublish.o and NativeAdrenoSync.o each have 1 required IOKit/static ctor.
    expected_ctors = 1 if obj.name in ('NativeAdrenoPublish.o', 'NativeAdrenoSync.o') else 0
    assert ctors == expected_ctors, f'{obj.name}: unexpected __mod_init_func count={ctors} (expected {expected_ctors})'
    assert not fp_hits, f'{obj.name}: found {len(fp_hits)} FP/SIMD instructions, first: {fp_hits[:3]}'
    total_fp += len(fp_hits)
    print(f'  OK {obj.name:28s} size={obj.stat().st_size:7d} arm64e/KER00 pac={pac_hits:4d} fp_simd={len(fp_hits)} mod_init={ctors}')

# 1) Compare A830Dcvs.o symbol table against v23c5a A830Dcvs.o + verify pagani_screen_state linkage
with tempfile.TemporaryDirectory() as td:
    td_path = pathlib.Path(td)
    subprocess.check_call(['xcrun', 'ar', 'x', str(ref_archive), 'A830Dcvs.o'], cwd=td)
    def get_syms(p):
        out = subprocess.check_output(['xcrun', 'nm', '-g', str(p)], text=True)
        res = set()
        for line in out.splitlines():
            toks = line.split()
            if not toks:
                continue
            kind = toks[1] if len(toks) == 3 else toks[0]
            res.add((kind, toks[-1]))
        return res
    ref_dcvs = get_syms(td_path / 'A830Dcvs.o')
    new_dcvs = get_syms(obj_dir / 'A830Dcvs.o')
    missing_dcvs = sorted(ref_dcvs - new_dcvs)
    extra_dcvs = sorted(new_dcvs - ref_dcvs)
    print(f'  A830Dcvs.o vs v23c5a: missing={missing_dcvs} extra={extra_dcvs}')
    assert not missing_dcvs, f'A830Dcvs.o missing symbols: {missing_dcvs}'
    assert set(extra_dcvs) <= {('T', '_adreno830_screen_off'), ('T', '_adreno830_dcvs_heavy_submit'), ('T', '__ZN8A830Dcvs15noteHeavySubmitEv'), ('T', '_adreno830_dcvs_touch_active'), ('T', '__ZN8A830Dcvs14touchActiveNowEv'), ('T', '_adreno830_dcvs_orient_change'), ('T', '_adreno830_dcvs_orient_active'), ('T', '__ZN8A830Dcvs16noteOrientChangeEv'), ('T', '__ZNK8A830Dcvs15orientActiveNowEv'), ('U', '_adreno830_power_state'), ('U', '_bzero'), ('U', '_memcpy'), ('U', '_elden_a830_pwr_report')}, f'A830Dcvs.o unexpected extra symbols: {extra_dcvs}'

    dcvs_nm_m = subprocess.check_output(['xcrun', 'nm', '-m', str(obj_dir / 'A830Dcvs.o')], text=True)
    screen_lines = [l for l in dcvs_nm_m.splitlines() if '_pagani_screen_state' in l]
    print('  pagani_screen_state in A830Dcvs.o:', screen_lines)
    assert any('weak external' in l and '_pagani_screen_state' in l for l in screen_lines), \
        f'expected weak external _pagani_screen_state in A830Dcvs.o, got {screen_lines}'

    # 2) Simulate replacing all 9 objects inside a temporary copy of libEldenAdreno830Metal-v23c5a.a
    #    and verify ZERO unresolved symbols against XNU + archive itself.
    tmp_lib = td_path / 'libEldenAdreno830Metal-v27-check.a'
    tmp_lib.write_bytes(ref_archive.read_bytes())
    subprocess.check_call(['xcrun', 'ar', 'rcs', str(tmp_lib)] + [str(o) for o in objs])

    nm_lib = subprocess.check_output(['xcrun', 'nm', '-g', str(tmp_lib)], text=True)
    lib_def, lib_undef = set(), set()
    for line in nm_lib.splitlines():
        toks = line.split()
        if len(toks) == 2 and toks[0] == 'U':
            lib_undef.add(toks[1])
        elif len(toks) == 3 and toks[1] != 'U':
            lib_def.add(toks[2])

    nm_xnu = subprocess.check_output(['xcrun', 'nm', str(xnu_unpre)], text=True)
    xnu_def = set()
    for line in nm_xnu.splitlines():
        toks = line.split()
        if len(toks) == 3 and toks[1] not in ('U', 'u'):
            xnu_def.add(toks[2])

    new_undef = set()
    for obj in objs:
        for line in subprocess.check_output(['xcrun', 'nm', '-u', str(obj)], text=True).splitlines():
            s = line.strip()
            if s:
                new_undef.add(s)

    unresolved_new = sorted(new_undef - lib_def - xnu_def)
    print(f'  Merged archive check: 9-obj undefs={len(new_undef)}, unresolved against archive+XNU={len(unresolved_new)}')
    if unresolved_new:
        print('  UNRESOLVED:', unresolved_new)
    assert not unresolved_new, f'unresolved external symbols: {unresolved_new}'

    # 3) Verify required v27 & preserved v26 strings in compiled objects
    blob = b''.join(o.read_bytes() for o in objs)
    for token in (b'ELDEN-A830-PWR:', b'elden-a830-pwr', b'xoclk1_ifpc_ms', b'ELDEN-A830-PRIO:', b'touch-khz=%u', b'ELDEN-A830-PREEMPT:'):
        assert token in blob, f'missing required string token in v27 objects: {token!r}'
    print('  Required string tokens (v27 + v26 + preempt): PASS')

    # 4) Verify zero per-app/per-process whitelists in modified sources
    for fname in ('A830Dcvs.cpp', 'A830Preempt.h', 'A830Preempt.cpp', 'NativeAdrenoSubmit.h', 'NativeAdrenoSubmit.cpp', 'A830PowerState.cpp', 'A830Irq.cpp'):
        txt = (obj_dir.parent / 'src' / fname).read_text()
        for forbidden in ('MercuryPoster', 'backboardd', 'SpringBoard', 'proc_name', 'proc_selfname'):
            assert forbidden not in txt, f'{fname} contains forbidden process-name reference: {forbidden}'
    print('  Zero-whitelist check: PASS')

print('=== ALL V27 OBJECTS PASSED AUDIT ===')
PY

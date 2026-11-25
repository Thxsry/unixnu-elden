#!/usr/bin/env python3
"""Host ASan/UBSan tests + 24B156 bluetoothd fixup audit + arm64e elden-bluetool build
+ arm64e XNU Phase 2 kernel cross-compile & footprint audit + 16 KiB UFS BSS reclaim check.

Strictly READ-ONLY against all live build stages (.24b156-home-direct.v3/, ufs/ShengUfs/,
bluetooth/, <OS_ROOT_MOUNT>/usr/sbin/bluetoothd). Writes temporary build/patch
artifacts only under /tmp/elden-bt-p2-check/ and built signed binary under userland/out/.
"""
import os
import json
import re
import shutil
import struct
import subprocess
from pathlib import Path

P2_DIR = Path(__file__).resolve().parent
P1_DIR = P2_DIR.parent / 'bluetooth'
STAGE = Path(os.environ.get('ELDEN_STAGE_DIR', './build/stage'))
BOARD = STAGE / 'board'
TREE = STAGE / 'out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree'
UNIXNU_BT = Path(os.environ.get('ELDEN_BT_REF_DIR', './third_party/EldenBluetooth'))
SHENG_UFS_PRIMARY = Path('<ELDEN_REPO>/drivers/ufs/ShengUfs')
SHENG_UFS_STAGE = STAGE / 'ShengUfs'

WORK = Path('/tmp/elden-bt-p2-check')
if WORK.exists():
    shutil.rmtree(WORK)
WORK.mkdir(parents=True)

MAX_P2_DATA_RW = 96
MAX_P2_TEXT_STRINGS = 800
MIN_UFS_BSS_RECLAIM = 16384


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], stderr=subprocess.STDOUT, text=True, **kw)
    except subprocess.CalledProcessError as e:
        raise SystemExit(f'FAILED ({e.returncode}): {" ".join(str(x) for x in cmd)}\n{e.output}')


def gen_wcn_fixtures(dst: Path):
    dst.mkdir(parents=True, exist_ok=True)
    peri_fw = bytearray(19884)
    peri_fw[0] = 1
    peri_fw[1:4] = (len(peri_fw) - 4).to_bytes(3, 'little')
    peri_fw[12] = 1
    peri_fw[14] = 3
    struct.pack_into('<HH', peri_fw, 16, 0x21, 0x200)
    (dst / 'brhperifw20.tlv').write_bytes(peri_fw)

    peri_nv = bytearray(741)
    peri_nv[0] = 2
    peri_nv[1:4] = (len(peri_nv) - 4).to_bytes(3, 'little')
    off = 4
    struct.pack_into('<HH', peri_nv, off, 17, 3); off += 15
    struct.pack_into('<HH', peri_nv, off, 27, 2); off += 14
    last_tag = len(peri_nv) - 13
    struct.pack_into('<HH', peri_nv, off, 98, last_tag - off - 12)
    struct.pack_into('<HH', peri_nv, last_tag, 99, 1)
    (dst / 'brhperinv20.bin').write_bytes(peri_nv)

    tmel = bytearray(56752)
    tmel[0:4] = b'\x7fELF'
    tmel[4:7] = bytes([1, 1, 1])
    struct.pack_into('<HHIIIIIHHHHHH', tmel, 16, 2, 243, 1, 0x1000, 52, 0, 0, 52, 32, 1, 40, 0, 0)
    struct.pack_into('<IIIIIIII', tmel, 52, 1, 0x100, 0x1000, 0x1000, 4096, 4096, 5, 4)
    (dst / 'tmel_peach_20.elf').write_bytes(tmel)

    bt_fw = bytearray(219296)
    bt_fw[0] = 1
    bt_fw[1:4] = (len(bt_fw) - 4).to_bytes(3, 'little')
    struct.pack_into('<II', bt_fw, 4, len(bt_fw) - 28, len(bt_fw) - 28)
    bt_fw[12:15] = bytes([1, 0, 3])
    struct.pack_into('<HHH', bt_fw, 16, 0x21, 0x200, 0x80ab)
    (dst / 'brhbtfw20.tlv').write_bytes(bt_fw)

    bt_nv = bytearray(13319)
    bt_nv[0] = 2
    bt_nv[1:4] = (len(bt_nv) - 4).to_bytes(3, 'little')
    struct.pack_into('<HH', bt_nv, 4, 1, 64)
    struct.pack_into('<HH', bt_nv, 80, 2, 6)
    bt_nv[92:98] = bytes([0x11, 0x22, 0x33, 0x44, 0x55, 0x66])
    struct.pack_into('<HH', bt_nv, 98, 3, 45)
    struct.pack_into('<HH', bt_nv, 155, 17, 3)
    bt_nv[167] = 0x15
    struct.pack_into('<HH', bt_nv, 170, 4, 143)
    struct.pack_into('<HH', bt_nv, 325, 27, 2)
    struct.pack_into('<HH', bt_nv, 339, 5, 12736)
    struct.pack_into('<HH', bt_nv, 13087, 6, 220)
    (dst / 'brhbtnv20.bin').write_bytes(bt_nv)

    return [dst / n for n in ('brhperifw20.tlv', 'brhperinv20.bin', 'tmel_peach_20.elf', 'brhbtfw20.tlv', 'brhbtnv20.bin')]


# ---------------- 1. Verify bluetoothd-fixups-24b156.json byte-for-byte ----------------
print(run(['python3', P2_DIR / 'verify_bluetoothd_fixups.py', '--check-only']).strip())

# ---------------- 2. Host ASan/UBSan tests ----------------
HOST_BIN = WORK / 'host-bin'
HOST_BIN.mkdir()
SAN = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
fx = gen_wcn_fixtures(WORK / 'fixtures')

t_s16 = HOST_BIN / 'test_wcn_stage16_fix'
shutil.copy2(UNIXNU_BT / 'TestWcn7861Startup.c', HOST_BIN / 'TestWcn7861Startup.c')
run(['xcrun', 'clang', *SAN, '-Wno-unused-function', '-I', P1_DIR, '-I', HOST_BIN,
     P1_DIR / 'BtH4.c', P1_DIR / 'BtTlv.c', P1_DIR / 'Wcn7861Peripheral.c',
     P1_DIR / 'Wcn7861Startup.c', P1_DIR / 'Wcn7861Hci.c',
     P2_DIR / 'tests/test_wcn_stage16_fix.c', '-o', t_s16])
print('[HOST]', run([t_s16, *fx]).strip())

t_ibs = HOST_BIN / 'test_bt_ibs'
run(['xcrun', 'clang', *SAN, '-I', P2_DIR / 'kernel', '-I', P1_DIR,
     P2_DIR / 'kernel/BtIbs.c', P2_DIR / 'tests/test_bt_ibs.c', '-o', t_ibs])
print('[HOST]', run([t_ibs]).strip())

t_br = HOST_BIN / 'test_bt_bridge'
run(['xcrun', 'clang', *SAN, '-I', P2_DIR / 'kernel', '-I', P1_DIR,
     P1_DIR / 'BtH4.c', P1_DIR / 'BtTlv.c', P2_DIR / 'kernel/BtIbs.c', P2_DIR / 'kernel/BtBridge.c',
     P2_DIR / 'tests/test_bt_bridge.c', '-o', t_br])
print('[HOST]', run([t_br]).strip())

t_bt = HOST_BIN / 'test_bluetool_reply'
run(['xcrun', 'clang', *SAN, '-I', P2_DIR / 'kernel', '-I', P2_DIR / 'userland',
     P2_DIR / 'userland/elden_bluetool_reply.c', P2_DIR / 'tests/test_bluetool_reply.c', '-o', t_bt])
print('[HOST]', run([t_bt]).strip())

# ---------------- 3. Build & ad-hoc sign thin arm64e elden-bluetool ----------------
ios_sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path']).strip()
OUT_USER = P2_DIR / 'userland/out'
OUT_USER.mkdir(parents=True, exist_ok=True)
bluetool_bin = OUT_USER / 'elden-bluetool'
run(['xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-isysroot', ios_sdk,
     '-Oz', '-Wall', '-Wextra', '-Werror',
     '-I', P2_DIR / 'kernel', '-I', P2_DIR / 'userland',
     P2_DIR / 'userland/elden_bluetool_reply.c', P2_DIR / 'userland/elden-bluetool.c',
     '-o', bluetool_bin])
run(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--digest-algorithm', 'sha256',
     '--identifier', 'com.apple.BlueTool',
     '--entitlements', P2_DIR / 'userland/entitlements.plist', bluetool_bin])
run(['codesign', '--verify', '--strict', bluetool_bin])
file_out = run(['file', bluetool_bin]).strip()
assert 'Mach-O 64-bit executable arm64e' in file_out, file_out
cs_info = run(['codesign', '-dv', '--verbose=4', bluetool_bin])
ent_out = run(['codesign', '-d', '--entitlements', ':-', bluetool_bin])
assert 'com.apple.bluetooth.control' in ent_out and 'platform-application' in ent_out
cdhash = re.search(r'^CDHash=(.+)$', cs_info, re.M).group(1)
print(f'[OK] elden-bluetool arm64e signed & verified ({bluetool_bin.stat().st_size} B, CDHash={cdhash})')

# ---------------- 4. Cross-compile arm64e XNU Phase 2 kernel objects & audit ----------------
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
FAT_DIR = BOARD / 'package/EldenBattery24B156/pmic'
SOC_INC = BOARD / 'soc/sm8750/include'

P2_INC = [
    '-I', P2_DIR / 'kernel',
    '-I', P1_DIR,
    '-I', FAT_DIR,
    '-I', SOC_INC,
    '-I', XNU_OSFMK,
    '-I', XNU_BSD,
    '-I', XNU_LIBKERN,
    '-idirafter', sdk_kernel,
]
C_FLAGS = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only', '-std=c11',
           '-fno-sanitize=signed-integer-overflow', *P2_INC]
CPP_FLAGS = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
             '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
             '-Wno-deprecated-declarations', '-fno-sanitize=signed-integer-overflow', '-mgeneral-regs-only',
             *P2_INC]

p2_objs = []
for src in ('BtIbs.c', 'BtBridge.c'):
    dst = OBJ_DIR / (Path(src).stem + '.o')
    run(recipe_cmd(rec_c, P2_DIR / 'kernel' / src, dst) + C_FLAGS, cwd=rec_c['directory'])
    p2_objs.append(dst)

host_o = OBJ_DIR / 'EldenBtHost24B156.o'
run(recipe_cmd(rec_cpp, P2_DIR / 'kernel/EldenBtHost24B156.cpp', host_o) + CPP_FLAGS, cwd=rec_cpp['directory'])
p2_objs.append(host_o)

# Verify patches/0002-phase1-probe-mode4-hook.patch applies with --fuzz=0 on isolated /tmp copy and compiles cleanly!
P1_COPY = WORK / 'p1-mode4'
P1_COPY.mkdir()
shutil.copy2(P1_DIR / 'EldenBtPhase1Probe.cpp', P1_COPY / 'EldenBtPhase1Probe.cpp')
run(['patch', '-p1', '--fuzz=0', '--batch', '-i', str(P2_DIR / 'patches/0002-phase1-probe-mode4-hook.patch')], cwd=P1_COPY)
p1_orig_o = OBJ_DIR / 'EldenBtPhase1Probe.orig.o'
p1_mode4_o = OBJ_DIR / 'EldenBtPhase1Probe.mode4.o'
run(recipe_cmd(rec_cpp, P1_DIR / 'EldenBtPhase1Probe.cpp', p1_orig_o) + CPP_FLAGS, cwd=rec_cpp['directory'])
run(recipe_cmd(rec_cpp, P1_COPY / 'EldenBtPhase1Probe.cpp', p1_mode4_o) + CPP_FLAGS, cwd=rec_cpp['directory'])
print('[OK] Patch 0002 (elden-bt=4 hook) applied --fuzz=0 and compiled with 0 warnings')


def parse_obj(path: Path):
    data = path.read_bytes()
    magic, cpu, _, _, ncmds = struct.unpack_from('<5I', data)
    assert magic == 0xfeedfacf and cpu == 0x100000c
    off = 32
    secs = {}
    syms = []
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<2I', data, off)
        if cmd == 0x19:
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            for i in range(nsects):
                at = off + 72 + 80 * i
                sec = data[at:at + 16].rstrip(b'\0').decode()
                seg = data[at + 16:at + 32].rstrip(b'\0').decode()
                _, length = struct.unpack_from('<QQ', data, at + 32)
                secs[f'{seg},{sec}'] = secs.get(f'{seg},{sec}', 0) + length
        elif cmd == 2:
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
        if mnem.startswith('f') and mnem not in ('fmov',):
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


print('\n=== ARM64E PHASE 2 KERNEL OBJECT AUDIT ===')
print(f'{"Object":28s} {"__text":>8s} {"__TEXT_ro":>10s} {"__DATA_C":>10s} {"__DATA_rw":>10s} {"ctors":>6s} {"FP/SIMD":>8s}')
tot = [0, 0, 0, 0]
for o in p2_objs:
    secs, syms = parse_obj(o)
    t, ro, dc, rw = bucket(secs)
    ctors = secs.get('__DATA,__mod_init_func', 0) + sum(1 for n, _ in syms if '__GLOBAL__sub_I_' in n)
    fp = audit_fp_simd(o)
    assert ctors == 0, f'{o.name} has static constructors!'
    assert not fp, f'{o.name} has FP/SIMD instructions: {fp[:5]}'
    for idx, val in enumerate((t, ro, dc, rw)):
        tot[idx] += val
    print(f'{o.name:28s} {t:8d} {ro:10d} {dc:10d} {rw:10d} {ctors:6d} {len(fp):8d}')

s_p1_0, _ = parse_obj(p1_orig_o)
s_p1_1, syms_p1_1 = parse_obj(p1_mode4_o)
assert s_p1_1.get('__DATA,__mod_init_func', 0) == 0
assert not any('__GLOBAL__sub_I_' in n for n, _ in syms_p1_1)
assert not audit_fp_simd(p1_mode4_o)
d_p1 = [bucket(s_p1_1)[i] - bucket(s_p1_0)[i] for i in range(4)]
for i in range(4):
    tot[i] += d_p1[i]
print(f'{"Patch 0002 Probe mode4 Δ":28s} {d_p1[0]:+8d} {d_p1[1]:+10d} {d_p1[2]:+10d} {d_p1[3]:+10d} {0:6d} {0:8d}')
print('-' * 86)
print(f'{"PHASE 2 NET KERNEL DELTA":28s} {tot[0]:8d} {tot[1]:10d} {tot[2]:10d} {tot[3]:10d}')

assert tot[3] <= MAX_P2_DATA_RW, f'Phase 2 __DATA_rw {tot[3]} B exceeds budget {MAX_P2_DATA_RW} B!'
assert tot[1] <= MAX_P2_TEXT_STRINGS, f'Phase 2 __TEXT_ro {tot[1]} B exceeds budget {MAX_P2_TEXT_STRINGS} B!'
print(f'[PASS] Footprint budgets met: __DATA_rw={tot[3]} B (<= {MAX_P2_DATA_RW} B), __TEXT_ro={tot[1]} B (<= {MAX_P2_TEXT_STRINGS} B), 0 ctors, 0 FP/SIMD')

# ---------------- 5. Verify 0001-reclaim-16k-ufs-gpt-bss.patch (--fuzz=0 + arm64e cross-compile) ----------------
UFS_WORK = WORK / 'ufs-patch-check'
shutil.copytree(SHENG_UFS_PRIMARY, UFS_WORK / 'ShengUfs')
run(['patch', '-p1', '--fuzz=0', '--batch', '-i', str(P2_DIR / 'patches/0001-reclaim-16k-ufs-gpt-bss.patch')], cwd=UFS_WORK)

# Also dry-run check against stage ShengUfs copy if present
if (SHENG_UFS_STAGE / 'NativeUfs.cpp').is_file():
    UFS_WORK2 = WORK / 'ufs-stage-check'
    (UFS_WORK2 / 'ShengUfs').mkdir(parents=True)
    shutil.copy2(SHENG_UFS_STAGE / 'NativeUfs.cpp', UFS_WORK2 / 'ShengUfs/NativeUfs.cpp')
    run(['patch', '-p1', '--fuzz=0', '--batch', '-i', str(P2_DIR / 'patches/0001-reclaim-16k-ufs-gpt-bss.patch')], cwd=UFS_WORK2)

UFS_HDR = TREE / 'build/sheng-source-storage/headers/include'
UNIXNU_STAGE = STAGE / 'unixnu'
UFS_INC = [
    '-I', UFS_HDR,
    '-I', UNIXNU_STAGE / 'kits/VerifiedRoot/include',
    '-I', UNIXNU_STAGE / 'drivers/VirtioMmioBlock',
    '-I', XNU_OSFMK,
    '-DNATIVE_UFS_SOURCE_API=1',
    '-DNATIVE_VERIFIED_BLOCK=1',
    '-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1',
    '-DNATIVE_VERIFIED_POLICY_HANDOFF=1',
    '-DNATIVE_BOOT_PROCESS_CAPTURE=1',
    '-Wno-implicit-int-conversion', '-Wno-sign-conversion',
    '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-Wno-c99-designator',
]
ufs_orig_o = OBJ_DIR / 'NativeUfs.orig.o'
ufs_new_o = OBJ_DIR / 'NativeUfs.reclaimed.o'
run(recipe_cmd(rec_cpp, SHENG_UFS_PRIMARY / 'NativeUfs.cpp', ufs_orig_o) + ['-I', SHENG_UFS_PRIMARY, *UFS_INC], cwd=rec_cpp['directory'])
run(recipe_cmd(rec_cpp, UFS_WORK / 'ShengUfs/NativeUfs.cpp', ufs_new_o) + ['-I', UFS_WORK / 'ShengUfs', *UFS_INC], cwd=rec_cpp['directory'])
s_u0, _ = parse_obj(ufs_orig_o)
s_u1, _ = parse_obj(ufs_new_o)
b_u0, b_u1 = bucket(s_u0), bucket(s_u1)
reclaimed_bss = b_u0[3] - b_u1[3]
assert reclaimed_bss >= MIN_UFS_BSS_RECLAIM, f'UFS BSS reclaim {reclaimed_bss} B < {MIN_UFS_BSS_RECLAIM} B'
print(f'\n=== UFS GPT BSS RECLAIM PATCH AUDIT (0001-reclaim-16k-ufs-gpt-bss.patch) ===')
print(f'  NativeUfs.o __DATA_rw: {b_u0[3]} B -> {b_u1[3]} B (reclaimed -{reclaimed_bss} B / -{reclaimed_bss // 1024} KiB)')
print(f'  NativeUfs.o __text   : {b_u0[0]} B -> {b_u1[0]} B ({b_u1[0] - b_u0[0]:+d} B)')
print(f'[PASS] ALL Phase 2 host ASan/UBSan tests, bluetoothd fixups, arm64e elden-bluetool, kernel audits, and UFS BSS reclaim passed!')

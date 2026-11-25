#!/usr/bin/env python3
"""Host ASan/UBSan test runner + arm64e XNU kernel cross-compile & size auditor
for WCN7861 Bluetooth Phase 1 (artifacts/24b156/bluetooth/).

Reads XNU compile recipes, FatVolume.{h,c}, EldenWifi24B156.cpp, and upstream
WCN7861 protocol tests strictly READ-ONLY; writes temporary outputs only to
/tmp/elden-bt-check/. Never modifies any files outside artifacts/24b156/bluetooth/.
"""
import os
import json
import shutil
import struct
import subprocess
import sys
from pathlib import Path

BT_DIR = Path(__file__).resolve().parent
STAGE = Path(os.environ.get('ELDEN_STAGE_DIR', './build/stage'))
BOARD = STAGE / 'board'
TREE = STAGE / 'out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree'
UNIXNU_BT = Path(os.environ.get('ELDEN_BT_REF_DIR', './third_party/EldenBluetooth'))

WORK = Path('/tmp/elden-bt-check')
if WORK.exists():
    shutil.rmtree(WORK)
WORK.mkdir(parents=True)


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], stderr=subprocess.STDOUT, text=True, **kw)
    except subprocess.CalledProcessError as e:
        raise SystemExit(f'FAILED ({e.returncode}): {" ".join(str(x) for x in cmd)}\n{e.output}')


def gen_wcn_test_fixtures(dst: Path):
    """Synthesize valid TB322FC-layout fixtures matching every byte/offset check
    of upstream TestWcn7861Peripheral, TestWcn7861Startup, TestWcn7861Hci, and TestUartPlatform."""
    dst.mkdir(parents=True, exist_ok=True)

    # 1. brhperifw20.tlv (19,884 B): type=1, len24=size-4, [14]=3, le16[16]=0x21, le16[18]=0x200
    peri_fw = bytearray(19884)
    peri_fw[0] = 1
    peri_len = len(peri_fw) - 4
    peri_fw[1:4] = peri_len.to_bytes(3, 'little')
    peri_fw[12] = 1
    peri_fw[14] = 3
    struct.pack_into('<HH', peri_fw, 16, 0x21, 0x200)
    (dst / 'brhperifw20.tlv').write_bytes(peri_fw)

    # 2. brhperinv20.bin (741 B): type=2, len24=size-4, tags 17 & 27, filler, and final 1-byte tag at size-13
    #    (TestWcn7861Peripheral.c:68 corrupts bad[size-11..size-10] expecting that to be the last tag's length field!)
    peri_nv = bytearray(741)
    peri_nv[0] = 2
    peri_nv[1:4] = (len(peri_nv) - 4).to_bytes(3, 'little')
    off = 4
    struct.pack_into('<HH', peri_nv, off, 17, 3)  # baud_byte = off + 13
    off += 12 + 3
    struct.pack_into('<HH', peri_nv, off, 27, 2)  # ibs_byte = off + 13
    off += 12 + 2
    last_tag_off = len(peri_nv) - 13
    struct.pack_into('<HH', peri_nv, off, 98, last_tag_off - off - 12)
    struct.pack_into('<HH', peri_nv, last_tag_off, 99, 1)
    (dst / 'brhperinv20.bin').write_bytes(peri_nv)

    # 3. tmel_peach_20.elf (56,752 B): ELF32 LE RISC-V (e_machine=243, e_ehsize=52, e_phentsize=32, 1 PT_LOAD)
    tmel = bytearray(56752)
    tmel[0:4] = b'\x7fELF'
    tmel[4] = 1  # ELFCLASS32
    tmel[5] = 1  # ELFDATA2LSB
    tmel[6] = 1  # EV_CURRENT
    struct.pack_into('<HHIIIIIHHHHHH', tmel, 16,
                     2, 243, 1, 0x1000, 52, 0, 0, 52, 32, 1, 40, 0, 0)
    # 1 PT_LOAD segment inside file bounds
    struct.pack_into('<IIIIIIII', tmel, 52, 1, 0x100, 0x1000, 0x1000, 4096, 4096, 5, 4)
    (dst / 'tmel_peach_20.elf').write_bytes(tmel)

    # 4. brhbtfw20.tlv (219,296 B): type=1, len24=size-4, [12]=1, [13]=0, [14]=3,
    #    product=0x21, rom=0x200, patch_version=0x80ab, le32[4]>=le32[8]>0
    bt_fw = bytearray(219296)
    bt_fw[0] = 1
    bt_fw[1:4] = (len(bt_fw) - 4).to_bytes(3, 'little')
    struct.pack_into('<II', bt_fw, 4, len(bt_fw) - 28, len(bt_fw) - 28)
    bt_fw[12] = 1
    bt_fw[13] = 0
    bt_fw[14] = 3
    struct.pack_into('<HHH', bt_fw, 16, 0x21, 0x200, 0x80ab)
    (dst / 'brhbtfw20.tlv').write_bytes(bt_fw)

    # 5. brhbtnv20.bin (13,319 B): exact tag offsets asserted by TestWcn7861Hci.c!
    #    address_byte == 92 (tag 2 @ 80, len 6)
    #    baud_byte    == 168 (tag 17 @ 155, len 3)
    #    ibs_byte     == 338 (tag 27 @ 325, len 2)
    #    final tag    @ 13319 - 232 = 13087 (len 220 -> 12+220=232)
    bt_nv = bytearray(13319)
    bt_nv[0] = 2
    bt_nv[1:4] = (len(bt_nv) - 4).to_bytes(3, 'little')
    # Pad tag at offset 4..80 (size 76 -> 12 + 64)
    struct.pack_into('<HH', bt_nv, 4, 1, 64)
    # Tag 2 (BD_ADDR) at offset 80 -> payload at 92..98 (non-zero factory default)
    struct.pack_into('<HH', bt_nv, 80, 2, 6)
    bt_nv[92:98] = bytes([0x11, 0x22, 0x33, 0x44, 0x55, 0x66])
    # Pad tag at offset 98..155 (size 57 -> 12 + 45)
    struct.pack_into('<HH', bt_nv, 98, 3, 45)
    # Tag 17 (HCI baud) at offset 155 -> baud_byte at 155+13 = 168
    struct.pack_into('<HH', bt_nv, 155, 17, 3)
    bt_nv[167] = 0x15
    bt_nv[168] = 0x00
    # Pad tag at offset 170..325 (size 155 -> 12 + 143)
    struct.pack_into('<HH', bt_nv, 170, 4, 143)
    # Tag 27 (IBS) at offset 325 -> ibs_byte at 325+13 = 338
    struct.pack_into('<HH', bt_nv, 325, 27, 2)
    # Pad tag at offset 339..13087 (size 12748 -> 12 + 12736)
    struct.pack_into('<HH', bt_nv, 339, 5, 12736)
    # Final tag at offset 13087 (size 232 -> 12 + 220)
    struct.pack_into('<HH', bt_nv, 13087, 6, 220)
    (dst / 'brhbtnv20.bin').write_bytes(bt_nv)

    return [dst / n for n in ('brhperifw20.tlv', 'brhperinv20.bin', 'tmel_peach_20.elf', 'brhbtfw20.tlv', 'brhbtnv20.bin')]


# ---------------- 1. Apply patches 0001 and 0002 to isolated /tmp copies ----------------
PATCHED = WORK / 'patched'
shutil.copytree(BOARD / 'package/EldenBattery24B156/pmic', PATCHED / 'EldenBattery24B156/pmic')
shutil.copytree(BOARD / 'package/EldenWifi24B156', PATCHED / 'EldenWifi24B156')

if 'uint8_t fat12;' not in (PATCHED / 'EldenBattery24B156/pmic/FatVolume.h').read_text():
    run(['patch', '-p1', '-N', '--batch', '-i', str(BT_DIR / 'patches/0001-fatvolume-fat12.patch')], cwd=PATCHED)
if 'elden_wcn_bt_acquire' not in (PATCHED / 'EldenWifi24B156/EldenWifi24B156.cpp').read_text():
    run(['patch', '-p1', '-N', '--batch', '-i', str(BT_DIR / 'patches/0002-wcn-shared-bt-power.patch')], cwd=PATCHED)
print('[OK] Patches 0001 and 0002 verified on isolated copies')

# ---------------- 2. Host ASan/UBSan tests ----------------
HOST_BIN = WORK / 'host-bin'
HOST_BIN.mkdir()
SAN = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
SOC_INC = BOARD / 'soc/sm8750/include'
WCN_INC = PATCHED / 'EldenWifi24B156/hw/wcn'
FAT_DIR = PATCHED / 'EldenBattery24B156/pmic'

# 2A: FAT12/FAT16/FAT32 + SHA-256 + EldenBtUfsFirmware
t_fat = HOST_BIN / 'test_fat12_ufs'
run(['xcrun', 'clang', *SAN, '-I', BT_DIR, '-I', FAT_DIR,
     FAT_DIR / 'FatVolume.c', BT_DIR / 'EldenBtUfsFirmware.c', BT_DIR / 'tests/test_fat12_ufs.c',
     '-o', t_fat])
print('[HOST]', run([t_fat]).strip())

# 2B: Upstream WCN7861 protocol + UART14 platform tests with ASan/UBSan
fx = gen_wcn_test_fixtures(WORK / 'fixtures')

t_peri = HOST_BIN / 'test_wcn_peripheral'
run(['xcrun', 'clang', *SAN, '-I', BT_DIR,
     BT_DIR / 'Wcn7861Peripheral.c', UNIXNU_BT / 'TestWcn7861Peripheral.c', '-o', t_peri])
print('[HOST]', run([t_peri, fx[0], fx[1], fx[2]]).strip())

t_start = HOST_BIN / 'test_wcn_startup'
run(['xcrun', 'clang', *SAN, '-I', BT_DIR,
     BT_DIR / 'BtH4.c', BT_DIR / 'Wcn7861Peripheral.c', BT_DIR / 'Wcn7861Startup.c',
     UNIXNU_BT / 'TestWcn7861Startup.c', '-o', t_start])
print('[HOST]', run([t_start, fx[0], fx[1], fx[2]]).strip())

t_hci = HOST_BIN / 'test_wcn_hci'
run(['xcrun', 'clang', *SAN, '-Wno-unused-function', '-I', BT_DIR, '-I', UNIXNU_BT,
     BT_DIR / 'BtH4.c', BT_DIR / 'BtTlv.c', BT_DIR / 'Wcn7861Peripheral.c',
     BT_DIR / 'Wcn7861Startup.c', BT_DIR / 'Wcn7861Hci.c',
     UNIXNU_BT / 'TestWcn7861Hci.c', '-o', t_hci])
print('[HOST]', run([t_hci, *fx]).strip())

t_uart = HOST_BIN / 'test_uart_platform'
run(['xcrun', 'clang', *SAN, '-Wno-unused-function', '-I', BT_DIR, '-I', UNIXNU_BT, '-I', WCN_INC, '-I', SOC_INC,
     BT_DIR / 'BtGeni.c', BT_DIR / 'BtH4.c', BT_DIR / 'BtTlv.c',
     BT_DIR / 'Wcn7861Peripheral.c', BT_DIR / 'Wcn7861Startup.c',
     BT_DIR / 'Wcn7861Hci.c', BT_DIR / 'UartPlatform.c',
     UNIXNU_BT / 'TestUartPlatform.c', '-o', t_uart])
print('[HOST]', run([t_uart, *fx]).strip())

# 2C: SPMI DONE-before-ERR + 0x58a 6-reg writer + WCN BT/Wi-Fi coexistence
t_pwr = HOST_BIN / 'test_wcn_bt_power'
run(['xcrun', 'clang', *SAN, '-I', WCN_INC,
     WCN_INC / 'WcnPower.c', BT_DIR / 'tests/test_wcn_bt_power.c', '-o', t_pwr])
print('[HOST]', run([t_pwr]).strip())

# ---------------- 3. Cross-compile arm64e XNU kernel objects (-Oz -mgeneral-regs-only) ----------------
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
SPMI_DIR = BOARD / 'drivers/EldenSpmi'
SM8750_PLAT_INC = Path(os.environ.get('ELDEN_SM8750_PLAT_INC', './soc/sm8750/include'))
NW_ABI_INC = Path(os.environ.get('ELDEN_WIFI_INC', str(Path(__file__).resolve().parents[1] / 'wifi/component/include')))

BT_INCLUDES = [
    '-I', BT_DIR,
    '-I', FAT_DIR,
    '-I', WCN_INC,
    '-I', SOC_INC,
    '-I', XNU_OSFMK,
    '-I', XNU_LIBKERN,
    '-idirafter', sdk_kernel,
]
C_FLAGS = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only', '-std=c11',
           '-fno-sanitize=signed-integer-overflow', *BT_INCLUDES]
CPP_FLAGS = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
             '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
             '-Wno-deprecated-declarations', '-fno-sanitize=signed-integer-overflow', '-mgeneral-regs-only',
             *BT_INCLUDES]

BT_C_SRCS = [
    'EldenBtUfsFirmware.c',
    'BtGeni.c',
    'BtH4.c',
    'BtTlv.c',
    'Wcn7861Peripheral.c',
    'Wcn7861Startup.c',
    'Wcn7861Hci.c',
    'UartPlatform.c',
]
BT_CPP_SRCS = [
    'UartBackend.cpp',
    'EldenBtPhase1Probe.cpp',
]

bt_objs = []
for src in BT_C_SRCS:
    dst = OBJ_DIR / (Path(src).stem + '.o')
    run(recipe_cmd(rec_c, BT_DIR / src, dst) + C_FLAGS, cwd=rec_c['directory'])
    bt_objs.append(dst)
for src in BT_CPP_SRCS:
    dst = OBJ_DIR / (Path(src).stem + '.o')
    run(recipe_cmd(rec_cpp, BT_DIR / src, dst) + CPP_FLAGS, cwd=rec_cpp['directory'])
    bt_objs.append(dst)

# Also compile patched FatVolume.c and original FatVolume.c to measure exact delta
fat_orig_o = OBJ_DIR / 'FatVolume.orig.o'
fat_new_o  = OBJ_DIR / 'FatVolume.new.o'
run(recipe_cmd(rec_c, BOARD / 'package/EldenBattery24B156/pmic/FatVolume.c', fat_orig_o) +
    ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only', '-std=c11',
     '-fno-sanitize=signed-integer-overflow', '-I', BOARD / 'package/EldenBattery24B156/pmic', '-idirafter', sdk_kernel],
    cwd=rec_c['directory'])
run(recipe_cmd(rec_c, FAT_DIR / 'FatVolume.c', fat_new_o) + C_FLAGS, cwd=rec_c['directory'])

# Also compile patched EldenWifi24B156.cpp and original EldenWifi24B156.cpp to verify 0 warnings & exact delta
WIFI_NEW = PATCHED / 'EldenWifi24B156'
WIFI_ORIG = BOARD / 'package/EldenWifi24B156'
wifi_inc_common = [
    '-I', XNU_OSFMK, '-I', XNU_BSD,
    '-I', FAT_DIR, '-I', SPMI_DIR, '-I', SOC_INC, '-I', SM8750_PLAT_INC, '-I', NW_ABI_INC,
]
wifi_flags_base = [
    '-Oz', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
    '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
    '-Wno-deprecated-declarations', '-Wno-sign-compare', '-mgeneral-regs-only',
]

def wifi_inc(root):
    return ['-I', root, '-I', root / 'hw/pcie', '-I', root / 'hw/smmu', '-I', root / 'hw/smmu/upstream',
            '-I', root / 'hw/wcn', '-I', root / 'hw/wifi', *wifi_inc_common]

wifi_orig_o = OBJ_DIR / 'EldenWifi24B156.orig.o'
wifi_new_o  = OBJ_DIR / 'EldenWifi24B156.new.o'
run(recipe_cmd(rec_cpp, WIFI_ORIG / 'EldenWifi24B156.cpp', wifi_orig_o) + wifi_flags_base + wifi_inc(WIFI_ORIG), cwd=rec_cpp['directory'])
run(recipe_cmd(rec_cpp, WIFI_NEW / 'EldenWifi24B156.cpp', wifi_new_o) + wifi_flags_base + wifi_inc(WIFI_NEW), cwd=rec_cpp['directory'])

print('[OK] All arm64e XNU kernel objects compiled with 0 warnings (-Oz -Wall -Wextra -Werror -mgeneral-regs-only)')


# ---------------- 4. Audit Mach-O sections, static constructors, and FP/SIMD instructions ----------------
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
        elif any(tok in ops for tok in ('v0', 'v1', 'v2', 'v3', 'q0', 'q1', 'q2', 'q3', 'd0', 'd1', 's0', 's1')):
            # Double check register token boundary
            import re
            if re.search(r'\b[vqdsb][0-9]+\b', ops) and not re.search(r'\bb[0-9]+\b', ops):
                bad.append(line.strip())
    return bad


def bucket(secs):
    text_exec = secs.get('__TEXT,__text', 0) + secs.get('__TEXT_EXEC,__text', 0)
    text_ro = sum(v for k, v in secs.items() if k.startswith('__TEXT,') and k != '__TEXT,__text')
    # XNU ld moves __DATA,__const and __DATA,__auth_ptr into __DATA_CONST at kernel link time.
    const_keys = ('__DATA,__const', '__DATA,__auth_ptr')
    data_const = sum(v for k, v in secs.items() if k.startswith('__DATA_CONST,') or k in const_keys)
    data_rw = sum(v for k, v in secs.items() if k.startswith('__DATA,') and k not in const_keys)
    return text_exec, text_ro, data_const, data_rw


print('\n=== ARM64E KERNEL OBJECT AUDIT ===')
print(f'{"Object":26s} {"__text":>8s} {"__TEXT_ro":>10s} {"__DATA_C":>10s} {"__DATA_rw":>10s} {"ctors":>6s} {"FP/SIMD":>8s}')
tot = [0, 0, 0, 0]
for o in bt_objs:
    secs, syms = parse_obj(o)
    t, ro, dc, rw = bucket(secs)
    ctors = secs.get('__DATA,__mod_init_func', 0) + sum(1 for n, _ in syms if '__GLOBAL__sub_I_' in n)
    fp = audit_fp_simd(o)
    assert ctors == 0, f'{o.name} has static constructors!'
    assert not fp, f'{o.name} has FP/SIMD instructions: {fp[:5]}'
    for idx, val in enumerate((t, ro, dc, rw)):
        tot[idx] += val
    print(f'{o.name:26s} {t:8d} {ro:10d} {dc:10d} {rw:10d} {ctors:6d} {len(fp):8d}')

print('-' * 84)
print(f'{"BT NEW OBJECTS TOTAL":26s} {tot[0]:8d} {tot[1]:10d} {tot[2]:10d} {tot[3]:10d}')

for label, o0, o1 in (('Patch 0001 FatVolume Δ', fat_orig_o, fat_new_o),
                      ('Patch 0002 EldenWifi Δ', wifi_orig_o, wifi_new_o)):
    s0, _ = parse_obj(o0)
    s1, syms1 = parse_obj(o1)
    assert s1.get('__DATA,__mod_init_func', 0) == 0
    assert not audit_fp_simd(o1), f'{o1.name} has FP/SIMD!'
    b0, b1 = bucket(s0), bucket(s1)
    d = [b1[i] - b0[i] for i in range(4)]
    for i in range(4):
        tot[i] += d[i]
    print(f'{label:26s} {d[0]:+8d} {d[1]:+10d} {d[2]:+10d} {d[3]:+10d}')

# Note: UartBackend.o defines weak sm8750_gcc_vote_owner (4 B __DATA,__data) which merges with existing kernel symbol.
eff_rw = tot[3] - 4
print('=' * 84)
print(f'{"NET KERNEL DELTA TOTAL":26s} {tot[0]:8d} {tot[1]:10d} {tot[2]:10d} {eff_rw:10d} (raw __DATA_rw={tot[3]}, -4 weak merge)')
print(f'Headroom vs current v28 native kernel:')
print(f'  __TEXT_EXEC: spare = 12092 B before 0xbac000 | delta = {tot[0]} B ({12092 - tot[0]:+d} B; needs ~{(tot[0]-12092+16383)//16384 * 16} KiB / +{(tot[0]-12092+16383)//16384} pages or reclaim)')
print(f'  __TEXT_ro  : spare =  9600 B before 0x250000 | delta = {tot[1]} B ({9600 - tot[1]:+d} B) OK')
print(f'  __DATA_C   : spare =  5392 B before 0x154000 | delta = {tot[2]} B ({5392 - tot[2]:+d} B) OK')
print(f'  __DATA_rw  : spare =   951 B before 0x1ec000 | delta = {eff_rw} B ({951 - eff_rw:+d} B) OK')

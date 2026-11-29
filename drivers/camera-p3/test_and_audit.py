#!/usr/bin/env python3
"""Offline Host ASan/UBSan + Live Metal GPU + arm64e XNU 24B156 & iPadOS 27.2 Userspace Auditor
for TB322FC Dual Camera Phase 3 (artifacts/24b156/camera-p3/).

Strictly READ-ONLY against camera/, camera-p2/, backlight/, .24b156-home-direct.v3/, and device.
Writes temporary build artifacts ONLY under /tmp/elden-cam-p3-check/.
"""
import json
import os
import re
import shutil
import struct
import subprocess
from pathlib import Path

P3_DIR = Path(__file__).resolve().parent
P2_DIR = Path('<ELDEN_REPO>/drivers/camera-p2')
P1_DIR = Path('<ELDEN_REPO>/drivers/camera')
BL_DIR = Path(os.environ.get('ELDEN_BACKLIGHT_DIR', str(Path(__file__).resolve().parents[1] / 'backlight-lcd/backlight')))
STAGE  = Path(os.environ.get('ELDEN_STAGE_DIR', './build/stage'))
TREE   = STAGE / 'out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree'

WORK = Path('/tmp/elden-cam-p3-check')
if WORK.exists():
    shutil.rmtree(WORK)
WORK.mkdir(parents=True)


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], stderr=subprocess.STDOUT, text=True, **kw)
    except subprocess.CalledProcessError as e:
        raise SystemExit(f'FAILED ({e.returncode}): {" ".join(str(x) for x in cmd)}\n{e.output}')


SAN_C_FLAGS = [
    '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
]

# ==================== 1. Host ASan/UBSan Tests: GT9764 VCM ====================
print('=== [1/7] GT9764 Rear VCM Host ASan/UBSan Tests ===')
vcm_bin = WORK / 'test_gt9764'
run([
    'xcrun', 'clang', *SAN_C_FLAGS,
    '-I', P3_DIR / 'vcm', '-I', P1_DIR,
    P1_DIR / 'EldenWl2868c.c',
    P1_DIR / 'EldenCamCci.c',
    P3_DIR / 'vcm/EldenGt9764.c',
    P3_DIR / 'vcm/tests/test_gt9764.c',
    '-o', vcm_bin,
])
print(run([vcm_bin]).strip())

# ==================== 2. Host ASan/UBSan Tests: 4-Slot DMA Ring & ABI ====================
print('\n=== [2/7] 4-Slot Shared DMA Ring & ABI Host ASan/UBSan Tests ===')
ring_bin = WORK / 'test_camera_ring'
run([
    'xcrun', 'clang', *SAN_C_FLAGS,
    '-I', P3_DIR / 'kernel',
    P3_DIR / 'kernel/EldenCamRing.c',
    P3_DIR / 'kernel/tests/test_camera_ring.c',
    '-o', ring_bin,
])
print(run([ring_bin]).strip())

# ==================== 3. S5KJNS Dark-Frame Patch Apply & Unit Check ====================
print('\n=== [3/7] S5KJNS Dark-Frame Patch Apply & Verification (in /tmp copy) ===')
patch_dir = WORK / 'patch-test'
patch_dir.mkdir()
shutil.copy2(P2_DIR / 'EldenCamModes.h', patch_dir / 'EldenCamModes.h')
shutil.copy2(P2_DIR / 'EldenCamModes.c', patch_dir / 'EldenCamModes.c')
run(['patch', '-p1', '-i', P3_DIR / 'patches/0001-s5kjns-exposure-gain-init-and-atomic-group-hold.patch'], cwd=patch_dir)

patch_test_c = patch_dir / 'test_patch.c'
patch_test_c.write_text(r'''
#include "EldenCamModes.h"
#include "EldenCamCci.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct { uint32_t irq; uint32_t words; uint32_t writes; } MockBus;
static uint32_t rd(void *c, uint32_t off) {
    MockBus *b = (MockBus *)c;
    if (off == CCI_HW_VERSION) return 0x10080000u;
    if (off == CCI_IRQ_STATUS_0) return b->irq;
    if (off == CCI_I2C_Mm_Qn_CUR_WORD_CNT(0u, 1u)) return b->words;
    return 0u;
}
static void wr(void *c, uint32_t off, uint32_t val) {
    MockBus *b = (MockBus *)c;
    if (off == CCI_RESET_CMD) { b->words = 0u; b->irq |= CCI_IRQ_RST_DONE_ACK; }
    else if (off == CCI_IRQ_CLEAR_0) b->irq &= ~val;
    else if (off == CCI_I2C_Mm_Qn_LOAD_DATA(0u, 1u)) b->words++;
    else if (off == CCI_QUEUE_START) { b->words = 0u; b->writes++; b->irq |= CCI_IRQ_M0_Q1_REPORT; }
}
static void dly(void *c, unsigned us) { (void)c; (void)us; }

int main(void) {
    const EldenCamModeDesc *m = elden_cam_mode_get(EldenCamModeS5kjns4080x3072);
    assert(m != NULL);
    assert(m->exposure_default == 0x0bc0u); /* 3008 lines = 31.43 ms */
    assert(m->gain_default == 256u);        /* 8.0x */

    bool saw_exp = false, saw_gain = false;
    for (size_t i = 0; i < m->mode_seq16_count; ++i) {
        if (m->mode_seq16[i].reg == 0x0202u && m->mode_seq16[i].val == 0x0bc0u) saw_exp = true;
        if (m->mode_seq16[i].reg == 0x0204u && m->mode_seq16[i].val == 0x0100u) saw_gain = true;
    }
    assert(saw_exp && saw_gain);

    MockBus bus = {0, 0, 0};
    EldenCamCci cci;
    EldenCciIo io = { &bus, rd, wr, dly };
    assert(elden_cci_init(&cci, &io, EldenCciClk37p5MHz) == 0);

    uint32_t av = 0, ae = 0, ag = 0;
    assert(elden_cam_mode_set_exposure_gain(&cci, m, 3184u, 9999u, 9999u, &av, &ae, &ag) == 0);
    assert(av == 3184u && ae == 3174u && ag == 2048u);
    /* Single atomic group hold = 1 page + 1 gh_on + 2 vts + 2 exp + 2 gain + 1 gh_off = 9 CCI writes. */
    assert(bus.writes == 9u);
    printf("[PASS] S5KJNS patch applied cleanly: init exp=%u (31.43ms), gain=%u (8.0x), atomic group-hold OK\n",
           m->exposure_default, m->gain_default);
    return 0;
}
''')
patch_bin = WORK / 'test_s5kjns_patch'
run([
    'xcrun', 'clang', *SAN_C_FLAGS,
    '-I', patch_dir, '-I', P1_DIR,
    P1_DIR / 'EldenCamCci.c',
    patch_dir / 'EldenCamModes.c',
    patch_test_c,
    '-o', patch_bin,
])
print(run([patch_bin]).strip())

# ==================== 4. Compile Metal Compute Shaders (macOS host + iPhoneOS) ====================
print('\n=== [4/7] Compile Metal Compute ISP Shaders (macOS + iPhoneOS) ===')
metal_src = P3_DIR / 'assistant/EldenIspKernels.metal'
mac_air = WORK / 'EldenIspKernels.mac.air'
mac_lib = WORK / 'EldenIspKernels.mac.metallib'
ios_air = WORK / 'EldenIspKernels.ios.air'
ios_lib = WORK / 'EldenIspKernels.ios.metallib'

run(['xcrun', '-sdk', 'macosx', 'metal', '-Wall', '-Werror', '-O2', '-c', metal_src, '-o', mac_air])
run(['xcrun', '-sdk', 'macosx', 'metallib', mac_air, '-o', mac_lib])
run(['xcrun', '-sdk', 'iphoneos', 'metal', '-Wall', '-Werror', '-O2', '-c', metal_src, '-o', ios_air])
run(['xcrun', '-sdk', 'iphoneos', 'metallib', ios_air, '-o', ios_lib])
print(f'[PASS] Metal ISP shaders compiled (0 warnings): mac={mac_lib.stat().st_size} B, ios={ios_lib.stat().st_size} B')

# ==================== 5. Host NEON + Live Metal GPU ISP Tests (ASan/UBSan + Release) ====================
print('\n=== [5/7] Host End-to-End NEON + Live Apple Silicon Metal GPU ISP Tests ===')
isp_asan_o   = WORK / 'EldenIsp.host_asan.o'
isp_opt_o    = WORK / 'EldenIsp.host_opt.o'
isp_asan_bin = WORK / 'test_isp_host_asan'
isp_opt_bin  = WORK / 'test_isp_host_opt'
ISP_LINK_COMMON = [
    '-fobjc-arc', '-Wall', '-Wextra', '-Werror',
    '-I', P3_DIR / 'assistant', '-I', P3_DIR / 'kernel',
    P3_DIR / 'assistant/EldenMetalIsp.mm',
    P3_DIR / 'assistant/tests/test_isp_host.mm',
    '-framework', 'Foundation', '-framework', 'Metal',
    '-framework', 'CoreVideo', '-framework', 'IOSurface', '-lm',
]
run(['xcrun', 'clang', *SAN_C_FLAGS, '-I', P3_DIR / 'assistant', '-c', P3_DIR / 'assistant/EldenIsp.c', '-o', isp_asan_o])
run(['xcrun', 'clang++', '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
     isp_asan_o, *ISP_LINK_COMMON, '-o', isp_asan_bin])
env_asan = dict(os.environ)
env_asan['ASAN_OPTIONS'] = 'detect_leaks=0'
print('-- ASan/UBSan run --')
print(run([isp_asan_bin, mac_lib, metal_src], env=env_asan).strip())

run(['xcrun', 'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
     '-I', P3_DIR / 'assistant', '-c', P3_DIR / 'assistant/EldenIsp.c', '-o', isp_opt_o])
run(['xcrun', 'clang++', '-std=c++17', '-O2', isp_opt_o, *ISP_LINK_COMMON, '-o', isp_opt_bin])
print('-- Optimized (-O2) benchmark run --')
print(run([isp_opt_bin, mac_lib, metal_src]).strip())

# ==================== 6. Cross-Compile arm64e XNU 24B156 Kernel Objects & Audit ====================
print('\n=== [6/7] arm64e XNU 24B156 Kernel Cross-Compile & Mach-O Footprint/PAC/FP-SIMD Audit ===')
OBJ_DIR = WORK / 'arm64e-kernel'
OBJ_DIR.mkdir()

rec_c   = json.loads((TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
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


INCLUDES = [
    '-I', P3_DIR / 'kernel',
    '-I', P3_DIR / 'vcm',
    '-I', P2_DIR,
    '-I', P1_DIR,
    '-I', BL_DIR,
    '-I', os.environ.get('ELDEN_SM8750_PLAT_INC', './soc/sm8750/include'),
    '-I', TREE / '.cache/xnu-work/osfmk',
    '-I', TREE / '.cache/xnu-work/libkern',
    '-idirafter', sdk_kernel,
]
C_FLAGS = ['-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only', '-std=c11',
           '-fno-sanitize=signed-integer-overflow', *INCLUDES]
CPP_FLAGS = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
             '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
             '-Wno-deprecated-declarations', '-fno-sanitize=signed-integer-overflow', '-mgeneral-regs-only',
             *INCLUDES]

c_objs = []
for src in (P3_DIR / 'vcm/EldenGt9764.c', P3_DIR / 'kernel/EldenCamRing.c'):
    dst = OBJ_DIR / (src.stem + '.o')
    run(recipe_cmd(rec_c, src, dst) + C_FLAGS, cwd=rec_c['directory'])
    c_objs.append(dst)

cpp_objs = []
for src, sym in (
    (P3_DIR / 'kernel/EldenCameraService.cpp', '__GLOBAL__sub_I_EldenCameraService.cpp'),
    (P3_DIR / 'kernel/EldenCameraUserClient.cpp', '__GLOBAL__sub_I_EldenCameraUserClient.cpp'),
):
    raw_o = OBJ_DIR / (src.stem + '.o')
    late_o = OBJ_DIR / (src.stem + '.late.o')
    run(recipe_cmd(rec_cpp, src, raw_o) + CPP_FLAGS, cwd=rec_cpp['directory'])
    run([llvm_bin / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         f'--globalize-symbol={sym}', raw_o, late_o])
    cpp_objs.append(late_o)


def parse_obj(path: Path):
    data = path.read_bytes()
    magic, cpu, _, _, ncmds = struct.unpack_from('<5I', data)
    assert magic == 0xfeedfacf and cpu == 0x100000c, f'Not arm64 Mach-O: {path}'
    off, secs, syms = 32, {}, []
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


print(f'{"Object":30s} {"__text":>8s} {"__TEXT_ro":>10s} {"__DATA_C":>10s} {"__DATA_rw":>10s} {"mod_init":>8s} {"FP/SIMD":>8s}')
tot = [0, 0, 0, 0]
for o in (*c_objs, *cpp_objs):
    secs, syms = parse_obj(o)
    t, ro, dc, rw = bucket(secs)
    mi = secs.get('__DATA,__mod_init_func', 0)
    fp = audit_fp_simd(o)
    assert mi == 0, f'{o.name} still has __mod_init_func ({mi} B)!'
    assert not fp, f'{o.name} has FP/SIMD instructions: {fp[:5]}'
    for idx, val in enumerate((t, ro, dc, rw)):
        tot[idx] += val
    print(f'{o.name:30s} {t:8d} {ro:10d} {dc:10d} {rw:10d} {mi:8d} {len(fp):8d}')

print('-' * 90)
print(f'{"PHASE 3 KERNEL TOTAL":30s} {tot[0]:8d} {tot[1]:10d} {tot[2]:10d} {tot[3]:10d} {0:8d} {0:8d}')

# Verify arm64e PAC authenticated vtable pointers on EldenCameraService & EldenCameraUserClient
def audit_pac_vtable(path: Path, vt_symbol: str):
    data = path.read_bytes()
    magic, cpu, _, _, ncmds = struct.unpack_from('<5I', data)
    assert magic == 0xfeedfacf and cpu == 0x100000c
    off = 32
    sections, syms = [], []
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<2I', data, off)
        if cmd == 0x19:
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            for i in range(nsects):
                at = off + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                reloff, nreloc = struct.unpack_from('<2I', data, at + 56)
                sections.append((va, length, fileoff, reloff, nreloc))
        elif cmd == 2:
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', data, off + 8)
            for i in range(nsyms):
                ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, symoff + i * 16)
                name = data[stroff + ix:data.index(b'\0', stroff + ix)].decode()
                syms.append((name, va, kind))
        off += sz
    vt_va = next(v for n, v, k in syms if n == vt_symbol and k != 1)
    entries = {}
    for va, length, fileoff, reloff, nreloc in sections:
        if va <= vt_va < va + length:
            for i in range(nreloc):
                r_addr, r_bits = struct.unpack_from('<2I', data, reloff + i * 8)
                r_type = (r_bits >> 28) & 0xf
                if r_type == 11:  # ARM64_RELOC_AUTHENTICATED_POINTER
                    entries[va + r_addr] = struct.unpack_from('<Q', data, fileoff + r_addr)[0]
    auth_slots = 0
    cur = vt_va + 16
    while cur in entries:
        word = entries[cur]
        assert (word >> 63) == 1 and ((word >> 48) & 1) == 1 and (((word >> 49) & 3) == 0), \
            f'{vt_symbol} slot {auth_slots} bad PAC word={word:#x}'
        auth_slots += 1
        cur += 8
    assert auth_slots >= 20, f'{vt_symbol}: too few PAC vtable slots ({auth_slots})'
    return auth_slots

svc_pac = audit_pac_vtable(OBJ_DIR / 'EldenCameraService.late.o', '__ZTV18EldenCameraService')
uc_pac  = audit_pac_vtable(OBJ_DIR / 'EldenCameraUserClient.late.o', '__ZTV21EldenCameraUserClient')
print(f'[PASS] All 4 arm64e 24B156 kernel objects compiled (0 warnings, 0 __mod_init_func, 0 FP/SIMD; PAC vtables: Service={svc_pac} slots, UserClient={uc_pac} slots).')

# ==================== 7. Cross-Compile arm64e iPadOS 27.2 EldenCamAssistant Binary ====================
print('\n=== [7/7] Cross-Compile arm64e iPadOS 27.2 /usr/libexec/EldenCamAssistant + Plist Lint ===')
for plist in (
    P3_DIR / 'assistant/plists/com.apple.cmio.eldencamassistant.plist',
    P3_DIR / 'assistant/plists/EldenCamAssistant-Info.plist',
    P3_DIR / 'assistant/plists/EldenCamAssistant.entitlements',
):
    print('  ' + run(['plutil', '-lint', plist]).strip())

ios_sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path']).strip()
isp_ios_o = WORK / 'EldenIsp.ios.o'
daemon_bin = WORK / 'EldenCamAssistant.arm64e'
run([
    'xcrun', '-sdk', 'iphoneos', 'clang',
    '-target', 'arm64e-apple-ios27.2',
    '-isysroot', ios_sdk,
    '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
    '-I', P3_DIR / 'assistant',
    '-c', P3_DIR / 'assistant/EldenIsp.c',
    '-o', isp_ios_o,
])
run([
    'xcrun', '-sdk', 'iphoneos', 'clang++',
    '-target', 'arm64e-apple-ios27.2',
    '-isysroot', ios_sdk,
    '-std=c++17', '-O2', '-fobjc-arc',
    '-Wall', '-Wextra', '-Werror',
    '-I', P3_DIR / 'assistant', '-I', P3_DIR / 'kernel',
    isp_ios_o,
    P3_DIR / 'assistant/EldenMetalIsp.mm',
    P3_DIR / 'assistant/EldenCameraClient.mm',
    P3_DIR / 'assistant/EldenCamAssistant.mm',
    '-Wl,-sectcreate,__TEXT,__info_plist,' + str(P3_DIR / 'assistant/plists/EldenCamAssistant-Info.plist'),
    '-framework', 'Foundation',
    '-framework', 'CoreMediaIO',
    '-framework', 'CoreMedia',
    '-framework', 'CoreVideo',
    '-framework', 'IOSurface',
    '-framework', 'Metal',
    '-framework', 'IOKit',
    '-o', daemon_bin,
])
file_desc = run(['file', daemon_bin]).strip()
libs = run(['otool', '-L', daemon_bin]).strip()
print(f'[PASS] {file_desc} ({daemon_bin.stat().st_size} B)')
print(libs)
print('\n=== ALL 7 PHASE 3 OFFLINE VERIFICATION GATES PASSED ===')

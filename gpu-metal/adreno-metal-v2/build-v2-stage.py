#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Isolated arm64e-apple-ios27.0 cross-build for AdrenoMetal Runtime v2 + metal2vulkan@87a869f + Open PRs (#73, #76, #77, m2v#1).

STRICT ISOLATION:
- Reads reference headers/scripts/Turnip from pubfast-userspace/ (READ-ONLY).
- Writes ALL build intermediates, Cargo target dir, and candidate NativeAdrenoMetal.bundle
  strictly under $ELDEN_V2_STAGE (default: directory containing this script).
"""
import argparse
import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

STAGE = Path(os.environ.get('ELDEN_V2_STAGE', str(Path(__file__).resolve().parent)))
PUB = Path(os.environ.get('ELDEN_PUB_DIR', str(STAGE.parent / 'pubfast-userspace')))
ADRENO = STAGE / 'AdrenoMetal'
M2V = STAGE / 'metal2vulkan'
BUILD = STAGE / 'build'


def run_cmd(cmd, **kwargs):
    print('+', ' '.join(str(c) for c in cmd), flush=True)
    return subprocess.run([str(c) for c in cmd], **kwargs)


def assemble_air(llvm_as: str, src: Path, dst: Path):
    dst.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=dst.parent, suffix='.air', delete=False) as tf:
        tmp = Path(tf.name)
    try:
        run_cmd([llvm_as, '-o', tmp, src], check=True)
        if not dst.is_file() or tmp.read_bytes() != dst.read_bytes():
            os.replace(tmp, dst)
    finally:
        tmp.unlink(missing_ok=True)


def build_bridge(check_only: bool = False) -> tuple[Path, dict]:
    llvm_as = next((p for p in ['/opt/homebrew/opt/llvm/bin/llvm-as', shutil.which('llvm-as') or ''] if p and Path(p).exists()), None)
    if not llvm_as:
        raise SystemExit('llvm-as not found')

    air_dir = BUILD / 'air'
    air_dir.mkdir(parents=True, exist_ok=True)
    fixture_air = air_dir / 'runtime_examples.air'
    fc_air = air_dir / 'function_constant.air'
    scanout_air = air_dir / 'scanout_convert.air'
    ycbcr_air = air_dir / 'ycbcr_convert.air'
    assemble_air(llvm_as, M2V / 'crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll', fixture_air)
    assemble_air(llvm_as, M2V / 'crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll', fc_air)
    assemble_air(llvm_as, ADRENO / 'shaders/scanout_convert.ll', scanout_air)
    assemble_air(llvm_as, ADRENO / 'shaders/ycbcr_convert.ll', ycbcr_air)

    crate_dir = BUILD / 'bridge-crate'
    crate_dir.mkdir(parents=True, exist_ok=True)
    manifest = crate_dir / 'Cargo.toml'
    manifest.write_text('\n'.join([
        '[package]',
        'name = "adreno-metal-bridge"',
        'version = "0.1.0"',
        'edition = "2024"',
        'rust-version = "1.98"',
        '[workspace]',
        '[lib]',
        'crate-type = ["staticlib"]',
        'path = ' + json.dumps(str(ADRENO / 'bridge/NativeMetalBridge.rs')),
        '[dependencies]',
        'metal2vulkan = { path = ' + json.dumps(str(M2V / 'crates/metal2vulkan')) + ', features = ["ash"] }',
        'metal2vulkan-runtime = { path = ' + json.dumps(str(M2V / 'crates/metal2vulkan-runtime')) + ' }',
        'libc = "0.2"',
        'sha2 = { version = "0.10", features = ["asm"] }',
        '[profile.release]',
        'panic = "unwind"',
        'debug = 1',
        'lto = "fat"',
        'codegen-units = 1',
        '',
    ]))

    m2v_head = subprocess.check_output(['git', '-C', str(M2V), 'rev-parse', 'HEAD'], text=True).strip()
    m2v_tree = subprocess.check_output(['git', '-C', str(M2V), 'rev-parse', 'HEAD^{tree}'], text=True).strip()
    adreno_head = subprocess.check_output(['git', '-C', str(ADRENO), 'rev-parse', 'HEAD'], text=True).strip()
    runtime_id = hashlib.sha256((m2v_head + '\n' + m2v_tree).encode()).hexdigest()[:32]

    cargo_bin = shutil.which('cargo') or str(Path.home() / '.cargo/bin/cargo')
    triple = 'arm64e-apple-ios'
    target_dir = BUILD / 'm2v-target'
    env = dict(
        os.environ,
        NMB_COMPONENT_ID=adreno_head,
        NMB_RUNTIME_ID=runtime_id,
        NMB_FIXTURE_AIR=str(fixture_air),
        NMB_FC_AIR=str(fc_air),
        NMB_SCANOUT_AIR=str(scanout_air),
        NMB_YCBCR_AIR=str(ycbcr_air),
        IPHONEOS_DEPLOYMENT_TARGET='27.0',
        MACOSX_DEPLOYMENT_TARGET='14.0',
        RUSTC_BOOTSTRAP='1',
    )

    subcmd = ['check'] if check_only else ['build', '--release']
    cmd = [cargo_bin, '+1.98.0', '-Z', 'build-std=std,panic_unwind', *subcmd,
           '--manifest-path', str(manifest), '--target', triple, '--target-dir', str(target_dir)]
    log_path = BUILD / ('bridge-check-ios27.log' if check_only else 'bridge-build-ios27.log')
    print(f'=== Running Cargo ({"check" if check_only else "release build"}) for {triple} -> {log_path} ===', flush=True)
    with log_path.open('w') as lf:
        res = run_cmd(cmd, env=env, stdout=lf, stderr=subprocess.STDOUT, timeout=3600)
    if res.returncode != 0:
        tail = log_path.read_text()[-6000:]
        print(tail, flush=True)
        raise SystemExit(f'Cargo failed (rc={res.returncode}); full log: {log_path}')

    identity = {
        'target': 'ios27',
        'translator': m2v_head,
        'translator_tree': m2v_tree,
        'component': adreno_head,
        'runtime': runtime_id,
    }
    if check_only:
        print(f'PASS: Cargo check succeeded for {triple}; runtime={runtime_id}', flush=True)
        return Path(), identity

    built = target_dir / triple / 'release/libadreno_metal_bridge.a'
    out = BUILD / 'adreno-metal-bridge/ios27/libadreno_metal_bridge.a'
    out.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(built, out)
    digest = hashlib.sha256(out.read_bytes()).hexdigest()
    out.with_suffix('.a.json').write_text(json.dumps({'identity': identity, 'sha256': digest}, indent=2) + '\n')
    print(f'PASS: Rust bridge built -> {out} ({out.stat().st_size:,} B, sha256={digest})', flush=True)
    return out, identity


def build_bundle(bridge_lib: Path, identity: dict):
    # Symlink v2-stage/GopFramebuffer -> pubfast-userspace/drivers/GopFramebuffer (read-only) so
    # #include "../GopFramebuffer/NativeGOPWire.h" resolves inside v2-stage/ without editing upstream headers.
    gop_link = STAGE / 'GopFramebuffer'
    gop_target = PUB / 'drivers/GopFramebuffer'
    if not gop_link.exists() and not gop_link.is_symlink():
        gop_link.symlink_to(gop_target)

    work = BUILD / 'work'
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)

    bundle = BUILD / 'NativeAdrenoMetal.bundle'
    if bundle.exists():
        shutil.rmtree(bundle)
    bundle.mkdir(parents=True)

    sdk = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    source_hash = hashlib.sha256()
    for path in sorted(ADRENO.rglob('*')):
        if path.is_file() and '.git' not in path.parts and path.relative_to(ADRENO).parts[0] != 'tools' and path.suffix in ('.h', '.mm', '.cpp', '.rs', '.patch'):
            source_hash.update(str(path.relative_to(ADRENO)).encode())
            source_hash.update(path.read_bytes())
    flip_wire_path = gop_target / 'NativeGOPFlipWire.h'
    flip_wire = flip_wire_path.read_bytes()
    flip_wire_sha = hashlib.sha256(flip_wire).hexdigest()
    expected_flip_wire_sha = '28d4ebcb96ccf2d2f52d4310bf11fa27b51b07c311ad65ed8b9b9247e0d50ba3'
    assert flip_wire_sha == expected_flip_wire_sha, f'unexpected NativeGOPFlipWire.h sha256: {flip_wire_sha}'
    metal_build_id = source_hash.hexdigest()

    base = [
        'xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk,
        '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-fstack-protector-strong',
        f'-DNATIVE_METAL_BUILD_ID="{metal_build_id}"',
    ]

    vulkan_inc = PUB / '.cache/mesa-work/include'
    turnip_src = PUB / 'build/v35b-bundle/NativeAdrenoMetal.bundle/libvulkan_freedreno.dylib'
    if not turnip_src.is_file():
        turnip_src = PUB / 'build/mesa-tu-ios27/src/freedreno/vulkan/libvulkan_freedreno.dylib'
    assert turnip_src.is_file(), f'missing Turnip dylib: {turnip_src}'

    # PAC symbol renames + RustPacBoundary.c (exact match to build-adreno-metal-plugin.py)
    pac_renames = {
        '_pthread_create': '_nmb_pac_pthread_create',
        '__tlv_atexit': '_nmb_pac_tlv_atexit',
        '_atexit': '_nmb_pac_atexit',
        '___cxa_atexit': '_nmb_pac_cxa_atexit',
        '__dyld_register_func_for_add_image': '_nmb_pac_dyld_register_func_for_add_image',
        '__Unwind_Backtrace': '_nmb_pac_Unwind_Backtrace',
        '_dlsym': '_nmb_pac_dlsym',
    }
    objcopy = next(p for p in ['/opt/homebrew/opt/llvm/bin/llvm-objcopy', shutil.which('llvm-objcopy') or ''] if p and Path(p).exists())
    pac_bridge = work / 'libadreno_metal_bridge_pac.a'
    run_cmd([objcopy, *[f'--redefine-sym={a}={b}' for a, b in pac_renames.items()], bridge_lib, pac_bridge], check=True)

    boundary = work / 'RustPacBoundary.o'
    run_cmd([*base, '-std=c11', '-I', vulkan_inc, '-c', ADRENO / 'bridge/RustPacBoundary.c', '-o', boundary], check=True)

    pm4 = work / 'AdrenoPM4.o'
    run_cmd([*base, '-std=c11', '-c', PUB / 'kits/AdrenoPM4/AdrenoPM4.c', '-o', pm4], check=True)

    exe = bundle / 'NativeAdrenoMetal'
    map_file = work / 'NativeAdrenoMetal.map'
    prime_list = PUB / 'build/prime-list.txt'
    prime_section = [f'-Wl,-sectcreate,__DATA,__primelist,{prime_list}'] if prime_list.is_file() else []

    print('=== Compiling & linking arm64e iOS 27 NativeAdrenoMetal (Runtime v2) ===', flush=True)
    run_cmd([
        'xcrun', 'clang++', *base[2:], '-std=c++17', '-fobjc-arc', '-Wno-deprecated-declarations', '-bundle',
        '-I', ADRENO,
        '-I', PUB / 'drivers/Adreno740',
        '-I', PUB / 'kits/AdrenoPM4',
        '-I', vulkan_inc,
        '-I', PUB / 'build/turnip-smoke',
        '-x', 'objective-c++',
        ADRENO / 'NativeAdrenoMetalPlugin.mm',
        ADRENO / 'NativeBridgeMetalFrontend.mm',
        '-x', 'none', pm4, pac_bridge, boundary,
        f'-Wl,-map,{map_file}', '-Wl,-dead_strip', *prime_section,
        '-lobjc', '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface',
        '-o', exe,
    ], check=True)

    # PAC rewrite + verify 0 x30 left!
    pac_out = subprocess.check_output(
        [sys.executable, str(PUB / 'scripts/rust-pac-rewrite.py'), str(exe), str(map_file), 'libadreno_metal_bridge_pac.a'],
        text=True,
    )
    print(pac_out.strip(), flush=True)
    assert '0 x30 left' in pac_out, f'PAC rewrite left x30 indirect branches: {pac_out}'

    run_cmd(['strip', '-x', exe], check=True)
    dsym = bundle / 'NativeAdrenoMetal.dSYM'
    if dsym.exists():
        dst_dsym = BUILD / 'NativeAdrenoMetal.dSYM'
        shutil.rmtree(dst_dsym, ignore_errors=True)
        shutil.move(dsym, dst_dsym)

    # Copy & 4K-sign Turnip (paired with v35b Turnip)
    turnip_lib = bundle / 'libvulkan_freedreno.dylib'
    shutil.copyfile(turnip_src, turnip_lib)
    run_cmd(['strip', '-x', turnip_lib], check=True)
    run_cmd([sys.executable, PUB / 'scripts/macho-self-bind-weak-imports.py', turnip_lib], check=True)
    run_cmd(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--identifier', 'org.blu-sharky.turnip', turnip_lib], check=True)
    turnip_detail = subprocess.run(['codesign', '--display', '--verbose=4', str(turnip_lib)], capture_output=True, text=True, check=True).stderr
    turnip_cdhash = re.search(r'^CDHash=([a-f0-9]{40})$', turnip_detail, re.M)[1]
    assert re.search(r'^Page size=4096$', turnip_detail, re.M)

    uuid_text = subprocess.check_output(['xcrun', 'dwarfdump', '--uuid', str(turnip_lib)], text=True)
    turnip_uuid = re.search(r'UUID:\s+([0-9a-fA-F-]{36})', uuid_text)[1].replace('-', '').lower()

    meta = {
        'metal_source_sha256': metal_build_id,
        'target': 'ios27',
        'runtime_generation': 2,
        'scanout_submit_order': True,
        'gop_flip_wire_sha256': flip_wire_sha,
        'gop_flip_wire_implemented': True,
        'component': identity['component'],
        'bridge_component': identity['component'],
        'translator': identity['translator'],
        'runtime': identity['runtime'],
        'turnip_uuid': turnip_uuid,
        'turnip_source': str(turnip_src),
        'cache_build': identity['runtime'] + '-' + turnip_uuid,
        'open_prs_applied': [
            'UniXNU/AdrenoMetal#73',
            'UniXNU/AdrenoMetal#76',
            'UniXNU/AdrenoMetal#77',
            'UniXNU/metal2vulkan#1',
        ],
        'elden_p0_adaptations': [
            'gop-flip-v2-3slot-ordered',
            'non-render-server-iosurface-sync',
            'elden-scanout-seed-bump',
            'elden-wallpaper-class-d',
            'elden-triple-buffer-and-client-no-fbc',
            'shared-shader-cache-ios-sandbox',
            'ipados27-compat-apple5-common3-no-24a446-patch',
        ],
    }
    (bundle / 'gpu-build.json').write_text(json.dumps(meta, indent=2) + '\n')
    (bundle / 'Info.plist').write_bytes(plistlib.dumps({
        'CFBundleIdentifier': 'org.blu-sharky.NativeAdrenoMetal',
        'CFBundleExecutable': 'NativeAdrenoMetal',
        'CFBundlePackageType': 'BNDL',
        'CFBundleVersion': '1',
        'CFBundleShortVersionString': '1',
        'NSPrincipalClass': 'NativeAdrenoMetalDevice',
        'MinimumOSVersion': '27.0',
    }, fmt=plistlib.FMT_XML))

    run_cmd(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--identifier', 'org.blu-sharky.NativeAdrenoMetal', bundle], check=True)
    run_cmd(['codesign', '--verify', '--strict', bundle], check=True)
    detail = subprocess.run(['codesign', '--display', '--verbose=4', str(bundle)], capture_output=True, text=True, check=True).stderr
    cdhash = re.search(r'^CDHash=([a-f0-9]{40})$', detail, re.M)[1]
    assert re.search(r'^Page size=4096$', detail, re.M), 'bundle signature must use 4 KiB pages'

    hdr = exe.read_bytes()[:12]
    magic, cputype, subtype = int.from_bytes(hdr[0:4], 'little'), int.from_bytes(hdr[4:8], 'little'), int.from_bytes(hdr[8:12], 'little')
    assert (magic, cputype, subtype & 0xffffff) == (0xfeedfacf, 0x100000c, 2), f'expected arm64e Mach-O, got {(hex(magic), hex(cputype), hex(subtype))}'

    exe_sha = hashlib.sha256(exe.read_bytes()).hexdigest()
    turnip_sha = hashlib.sha256(turnip_lib.read_bytes()).hexdigest()
    trust = {
        'cdhash': cdhash,
        'turnip_cdhash': turnip_cdhash,
        'bundle': 'NativeAdrenoMetal.bundle',
        'executable_bytes': exe.stat().st_size,
        'executable_sha256': exe_sha,
        'turnip_bytes': turnip_lib.stat().st_size,
        'turnip_sha256': turnip_sha,
        'pac_rewrite': pac_out.strip(),
        'gop_flip_wire_sha256': flip_wire_sha,
        'purpose': 'v2-stage arm64e iPadOS 27.2.1 Runtime v2 bundle (AdrenoMetal@85832c3 + PR#73/#76/#77 + metal2vulkan@87a869f + PR#1 + Elden 6 P0 adaptations)',
    }
    (BUILD / 'trust.json').write_text(json.dumps(trust, indent=2) + '\n')
    print(f'PASS: v2-stage bundle built & 4K-signed -> {bundle}')
    print(f'  NativeAdrenoMetal: {exe.stat().st_size:,} B, sha256={exe_sha}, CDHash={cdhash}')
    print(f'  libvulkan_freedreno.dylib: {turnip_lib.stat().st_size:,} B, sha256={turnip_sha}, CDHash={turnip_cdhash}')
    print(f'  gop_flip_wire_sha256={flip_wire_sha}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--check-only', action='store_true')
    ap.add_argument('--reuse-bridge', action='store_true')
    args = ap.parse_args()
    if args.check_only:
        build_bridge(check_only=True)
        return
    out_bridge = BUILD / 'adreno-metal-bridge/ios27/libadreno_metal_bridge.a'
    if args.reuse_bridge and out_bridge.is_file() and out_bridge.with_suffix('.a.json').is_file():
        identity = json.loads(out_bridge.with_suffix('.a.json').read_text())['identity']
        bridge_lib = out_bridge
    else:
        bridge_lib, identity = build_bridge(check_only=False)
    build_bundle(bridge_lib, identity)


if __name__ == '__main__':
    main()

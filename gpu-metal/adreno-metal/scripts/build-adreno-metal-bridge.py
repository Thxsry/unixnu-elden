#!/usr/bin/env python3
"""Build the native Metal bridge (drivers/AdrenoMetal/bridge/NativeMetalBridge.rs): the pinned metal2vulkan runtime behind a C ABI, as a static library.

--target ios (default) cross-builds for arm64-apple-ios17.0, --target ios27 for arm64e-apple-ios27.0 and --target macos27 for arm64e-apple-macos27.0 (nightly, std built from source), --target host for the macOS host simulation. The runtime's own example library
(runtime_examples.ll) and its function-constant fixture are assembled to AIR with llvm-as and embedded for the self-tests. Only generated build files hold local paths; nothing here
is committed. Output: build/adreno-metal-bridge/<target>/libadreno_metal_bridge.a"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PIN = json.loads((ROOT / 'scripts/data/gpu-metal-vulkan-inputs.json').read_text())['translator']['commit']
SOURCE = ROOT / '.cache/gpu-reference/metal2vulkan'
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--target', choices=['ios', 'ios27', 'macos27', 'host'], default='ios')
parser.add_argument('--source', type=Path, default=SOURCE, help='Use an exact pinned translator checkout and reuse its Cargo cache')
parser.add_argument('--manifest-only', action='store_true',
                    help='write build/adreno-metal-bridge/Cargo.toml (patched source, fixtures) and stop before cargo, for `cargo fetch`')
parser.add_argument('--reuse-current', action='store_true', help='reuse the existing archive when its target and complete bridge sources match')
parser.add_argument('--check-runtime-draws', action='store_true', help='enable the runtime draw-state comparison assertions')
args = parser.parse_args()
SOURCE = args.source.resolve()
if subprocess.check_output(['git', '-C', str(SOURCE), 'rev-parse', 'HEAD'], text=True).strip() != PIN:
    raise SystemExit('Translator revision differs from the qualified source pin')
PATCHES = [ROOT / 'drivers/AdrenoMetal/bridge/patches' / name for name in [
    '0063-main-optimizations-on-development-46e7cc96.patch',
    '0064-copies-leave-unreachable-pages-alone.patch',
    '0065-ios-copied-buffer-mach-reads.patch',
    '0066-scanout-completion-timing.patch',
    '0067-scanout-native-submission.patch',
    '0068-a830-dont-care-store.patch',
    '0069-scanout-submit-now.patch',
    '0070-ycbcr-srgb-twin-blend-load.patch',
    '0071-event-shared-direct-timeline.patch',
    '0072-event-watch-rotate-direct.patch',
    '0073-event-host-set-pending-gpu-signal.patch',
    '0074-memory-reclaim-idle-on-oom.patch',
    '0075-out-of-memory-names-its-allocation.patch',
    '0076-device-memory-refusal-retry-and-named-frames.patch',
    '0077-air-glir-decoder.patch',
    '0078-heap-set-pool-retry.patch',
    '0079-heap-set-pool-diagnostic.patch',
    '0080-note-memory-map-failures.patch',
    '0081-gl-window-flip.patch',
    '0082-gl-point-coord-y-flip.patch',
    '0083-gl-es1-state-programs.patch',
    '0084-map-failure-relieves-like-oom.patch',
    '0087-glir-phi-every-edge.patch',
    '0088-gl-clip-volume.patch',
    '0089-driver-cache-live-2048.patch',
    '0090-v25-warm-kept-and-creation-memo.patch',
    '0091-v27-sysmem-mlw-and-clear-opt.patch',
    '0092-v28-cooperative-multi-pred-imageblock.patch',
    '0093-v29c-direct-shared-event-wait-order.patch',
    '0094-v30-compile-priority-lane-and-warm-qos.patch',
    '0095-v31-gpu-memory-and-cache-budgets.patch',
    '0096-v32-glir-same-type-cast-noop.patch',
    '0097-v32-ios-reachable-now-and-rotated-surface.patch',
    '0098-v32-rotated-landscape-fast-path.patch',
    '0099-v32-rotated-pass-runs-and-cache-gc.patch',
    '0100-v32-pass-runs-across-non-render-and-unzeroed-rotated.patch',
    '0101-v32-rotated-runs-strip-fill-and-lazy-frame.patch',
    '0102-v32-rotated-in-place-frame-and-fast-rotate.patch',
    '0103-v32-rotated-standing-and-cache-prune.patch',
    '0104-v32-vec4-rotate-store-and-cache-lru.patch',
    '0105-v32-protect-content-dir-from-unused-sweep.patch',
    '0106-v32-rotated-barriers-and-aligned-vec4.patch',
    '0107-v33-fluidity-ubwc-waitany-pool-sweep.patch',
    '0108-v33-heap-ubwc-and-client-threads.patch',
    '0109-v33-fp16-vec4-rotate.patch',
    '0110-v33-r31-fluidity-waitany-heap.patch',
    '0111-v33-r32-m60-rotated-passrun.patch',
    '0112-v33-r32g-m60-rebound-and-standing-fix.patch',
    '0113-v33-r32j-ubwc-and-m60-guards.patch',
    '0114-v33-r32k-wallpaper-perf-and-memory.patch',
    '0115-v33-r32l-clock-clear-and-pool.patch',
    '0116-v33-r33-120hz-standing-and-fold.patch',
    '0117-v33-r33c-carry-unguarded.patch',
    '0118-held-host-memory-handle.patch',
    '0119-validated-surface-access.patch',
    '0120-direct-surface-capability.patch',
    '0121-grouped-surface-access.patch',
    '0122-match-rotated-texture-backing.patch',
    '0123-cap-turnip-darwin-lazy-pools.patch',
    '0124-check-overlapping-host-imports.patch',
    '0125-affine-image-write-grid-clamp.patch',
    '0126-r39-wave1-track-a.patch',
    '0127-r40-wave3-without-directory-system-layer.patch',
    '0128-r41-sync2-and-lowering.patch',
    '0129-r41-rotated-cause-probe.patch',
    '0130-r41-p2-rotated-read-alias-and-barrier.patch',
    '0131-r41-p3-standing-fold-and-render-area.patch',
    '0132-r41-p4-general-crop-fast-guard.patch']]


def git_tree(*steps):
    # The source tree a scratch index holds after HEAD and the given commands, without touching the source's own index.
    index = ROOT / 'build/adreno-metal-bridge-index'
    index.parent.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, GIT_INDEX_FILE=str(index))
    subprocess.run(['git', '-C', str(SOURCE), 'read-tree', 'HEAD'], env=env, check=True)
    for step in steps:
        subprocess.run(['git', '-C', str(SOURCE)] + step, env=env, check=True)
    tree = subprocess.check_output(['git', '-C', str(SOURCE), 'write-tree'], env=env, text=True).strip()
    index.unlink()
    return tree


# The tree after each prefix of the recorded patches; the source must be one of them.
states = [git_tree(*[['apply', '--cached', str(patch)] for patch in PATCHES[:count]]) for count in range(len(PATCHES) + 1)]
current = git_tree(['add', '-A'])
if current not in states:
    raise SystemExit('Translator source differs from the pinned revision plus its recorded patches')
for patch in PATCHES[states.index(current):]:
    subprocess.run(['git', '-C', str(SOURCE), 'apply', str(patch)], check=True)
if git_tree(['add', '-A']) != states[-1]:
    raise SystemExit('Translator patch result differs from its exact recorded source')
out = ROOT / 'build/adreno-metal-bridge'
out.mkdir(parents=True, exist_ok=True)
llvm_as = next((p for p in ['/opt/homebrew/opt/llvm/bin/llvm-as', shutil.which('llvm-as') or ''] if p and Path(p).exists()), None)
if not llvm_as:
    raise SystemExit('llvm-as (LLVM 21 or newer) is required to assemble the fixture')
def assemble_fixture(source, target):
    # Preserve an unchanged include_bytes input so a frontend relink keeps its Rust archive.
    with tempfile.NamedTemporaryFile(dir=target.parent, suffix='.air', delete=False) as stream:
        temporary = Path(stream.name)
    try:
        subprocess.run([llvm_as, '-o', temporary, source], check=True)
        if not target.is_file() or temporary.read_bytes() != target.read_bytes():
            os.replace(temporary, target)
    finally:
        temporary.unlink(missing_ok=True)

air = out / 'runtime_examples.air'
assemble_fixture(SOURCE / 'crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll', air)
fc_air = out / 'function_constant.air'
assemble_fixture(SOURCE / 'crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll', fc_air)
# The GPU scanout's half-float conversion kernel (GpuScanoutPresenter.h), hand-written AIR.
scanout_air = out / 'scanout_convert.air'
assemble_fixture(ROOT / 'drivers/AdrenoMetal/shaders/scanout_convert.ll', scanout_air)
manifest = out / 'Cargo.toml'
manifest.write_text('\n'.join([
    '[package]', 'name = "adreno-metal-bridge"', 'version = "0.1.0"', 'edition = "2024"', 'rust-version = "1.98"', '[workspace]',
    '[lib]', 'crate-type = ["staticlib"]', 'path = ' + json.dumps(str(ROOT / 'drivers/AdrenoMetal/bridge/NativeMetalBridge.rs')),
    '[dependencies]',
    'metal2vulkan = { path = ' + json.dumps(str(SOURCE / 'crates/metal2vulkan')) + ', features = ["ash"] }',
    'metal2vulkan-runtime = { path = ' + json.dumps(str(SOURCE / 'crates/metal2vulkan-runtime')) + ' }',
    'libc = "0.2"',
    # The runtime hashes every shader-cache key and entry; without asm, sha2 0.10 on aarch64 is the portable software rounds, not the
    # ARMv8 SHA-256 instructions every target CPU has (cpufeatures answers sha2 true on Apple platforms).
    'sha2 = { version = "0.10", features = ["asm"] }',
    # The render server's display thread spends most of a frame in the runtime, much of it in small functions across the
    # translator's crates: one optimisation unit with link-time optimisation lets them inline across crate boundaries.
    '[profile.release]', 'panic = "unwind"', 'debug = 1', 'lto = "fat"', 'codegen-units = 1', '',
    *(['[profile.release.package.metal2vulkan-runtime]', 'debug-assertions = true', ''] if args.check_runtime_draws else []),
]))
if args.manifest_only:
    print(manifest)
    raise SystemExit(0)
triple = {'ios': 'aarch64-apple-ios', 'ios27': 'arm64e-apple-ios', 'macos27': 'arm64e-apple-darwin', 'host': 'aarch64-apple-darwin'}[args.target]
ARM64E = args.target in ('ios27', 'macos27')
# arm64e has no prebuilt std: it is built from rust-src (RUSTC_BOOTSTRAP for -Z); the iPadOS 27 processes that load the plugin are arm64e.
cargo_path = shutil.which('cargo') or str(Path(os.environ.get('CARGO_HOME', Path.home() / '.cargo')) / 'bin/cargo')
if not Path(cargo_path).is_file():
    raise SystemExit('Cargo is required: install Rust 1.98.0 with rust-src through rustup')
cargo = [cargo_path, '+1.98.0'] + (['-Z', 'build-std=std,panic_unwind'] if ARM64E else [])
# The translator source the runtime is built from (its pin and recorded patches), which keys the shader cache: shader priming keeps what it
# finished while this stays the same (PrimeShaders.h).
runtime_input = PIN + '\n' + states[-1] + ('\nchecked-draws' if args.check_runtime_draws else '')
runtime_id = hashlib.sha256(runtime_input.encode()).hexdigest()[:32]
try:
    component_id = subprocess.check_output(['git', '-C', str(ROOT / 'drivers/AdrenoMetal'), 'rev-parse', 'HEAD'], text=True, stderr=subprocess.DEVNULL).strip()
except subprocess.CalledProcessError:
    component_id = 'elden-24b156-v23c3'
identity = dict(target=args.target, translator=PIN, source_tree=states[-1], component=component_id,
                runtime=runtime_id,
                manifest=hashlib.sha256(manifest.read_text().replace(str(SOURCE), '<translator>').replace(str(ROOT), '<tree>').encode()).hexdigest(),
                inputs={name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in {
                    'bridge': ROOT / 'drivers/AdrenoMetal/bridge/NativeMetalBridge.rs',
                    'objects': ROOT / 'drivers/AdrenoMetal/bridge/NativeMetalObjects.rs',
                    'purge': ROOT / 'drivers/AdrenoMetal/bridge/NativeMetalPurge.rs',
                    'runtime_examples': SOURCE / 'crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll',
                    'function_constant': SOURCE / 'crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll',
                    'scanout': ROOT / 'drivers/AdrenoMetal/shaders/scanout_convert.ll'}.items()})
final = out / args.target / 'libadreno_metal_bridge.a'
final.parent.mkdir(exist_ok=True)
prebuilt = os.environ.get('NMB_PREBUILT_BRIDGE')
if prebuilt:
    metadata = Path(prebuilt).resolve()
    record = json.loads(metadata.read_text())
    archive = metadata.parent / 'libadreno_metal_bridge.a'
    with archive.open('rb') as stream:
        digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    if record.get('identity') != identity or record.get('sha256') != digest:
        raise SystemExit('Prebuilt Metal bridge differs from the selected target or source identity')
    if archive != final.resolve():
        shutil.copyfile(archive, final)
    final.with_suffix('.a.json').write_text(json.dumps(record, indent=2) + '\n')
    (out / ('build-%s.log' % args.target)).write_text('Reused the prebuilt archive with matching source and target identity.\n'
                                                  + json.dumps(record, indent=2) + '\n')
    print('PASS: qualified prebuilt Metal bridge for %s; runtime %s' % (args.target, runtime_id))
    raise SystemExit(0)
if args.reuse_current and final.is_file() and final.with_suffix('.a.json').is_file():
    record = json.loads(final.with_suffix('.a.json').read_text())
    previous = record.get('identity', {})
    comparable = lambda value: {key: item for key, item in value.items() if key != 'component'}
    def bridge_tree(revision):
        result = subprocess.run(['git', '-C', str(ROOT / 'drivers/AdrenoMetal'), 'rev-parse', revision + ':bridge'],
                                capture_output=True, text=True)
        return result.stdout.strip() if result.returncode == 0 else None
    old_tree = bridge_tree(previous.get('component', ''))
    clean = subprocess.run(['git', '-C', str(ROOT / 'drivers/AdrenoMetal'), 'diff', '--quiet', 'HEAD', '--', 'bridge']).returncode == 0
    if old_tree and old_tree == bridge_tree(component_id) and clean and comparable(previous) == comparable(identity):
        with final.open('rb') as stream:
            digest = hashlib.file_digest(stream, 'sha256').hexdigest()
        if digest == record.get('sha256'):
            print('PASS: reused unchanged %s Rust bridge from component %s; frontend component %s' %
                  (args.target, previous['component'], component_id))
            raise SystemExit(0)
env = dict(os.environ, NMB_COMPONENT_ID=component_id, NMB_RUNTIME_ID=runtime_id, NMB_FIXTURE_AIR=str(air), NMB_FC_AIR=str(fc_air), NMB_SCANOUT_AIR=str(scanout_air), IPHONEOS_DEPLOYMENT_TARGET='27.0' if args.target == 'ios27' else '17.0', MACOSX_DEPLOYMENT_TARGET='27.0' if args.target == 'macos27' else '14.0')
if ARM64E:
    env['RUSTC_BOOTSTRAP'] = '1'
target_dir = ROOT / 'build/m2v-target'
log = out / ('build-%s.log' % args.target)
with log.open('w') as stream:
    result = subprocess.run(cargo + ['build', '--release', '--manifest-path', manifest, '--target', triple,
                             '--target-dir', target_dir], env=env, stdout=stream, stderr=subprocess.STDOUT, timeout=7200)
if result.returncode:
    raise SystemExit(log.read_text()[-6000:])
library = target_dir / triple / 'release/libadreno_metal_bridge.a'
shutil.copyfile(library, final)
with final.open('rb') as stream:
    digest = hashlib.file_digest(stream, 'sha256').hexdigest()
final.with_suffix('.a.json').write_text(json.dumps(dict(identity=identity, sha256=digest), indent=2) + '\n')
print('PASS: native Metal bridge static library for %s (%d bytes); translator %s' % (args.target, final.stat().st_size, PIN[:12]))

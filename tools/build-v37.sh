#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Round 37 (AdrenoMetal Runtime v2 + SoftwareAES ABI/Histogram + Authenticated /fairplay):
#   - Track 1 (FairPlay / SoftwareAES / Camera P3, out-24b156-v37):
#     * SoftwareAES feat/ipados27-sm8750 -> prod: upstream e060206 RAII scrubbing, single key-schedule
#       expansion, 3 stock IOAESAccelerator::performAES ABI fixes (bit-31 flag, key->bits==0 special
#       lookup, nullable iv), 0 FP/SIMD instructions, compact 16-bucket unsupported-selector ring/histogram
#       in kern.unixnu_fairplay_diag within __TEXT_EXEC <= 0xb90000.
#     * unixnu-appinstd (out-24b156-v37): authenticated GET /fairplay (reads kern.unixnu_fairplay_diag,
#       kern.hv_vmm_present, live FairPlay daemon PIDs) + clean AVFoundation audio-session hygiene.
#   - Track 2 (AdrenoMetal Runtime v2 arm64e-apple-ios27.0):
#     * v2-stage/build/NativeAdrenoMetal.bundle (-13.61 MiB vs v1, PAC 0 x30 left, 4K signed, exact
#       gop_flip_wire_sha256 match, 6 P0 Elden adaptations, Apple1..5/Common1..3, 24A446 QC patch removed)
#       paired with byte-identical v35b Turnip (16/16 A830 errata & fixes).
#   - Preserves all Round 35b/36 stock-fidelity cleanups & upstream upgrades (55-kext prelink +FairPlayIOKit,
#     /chosen/vmm-hide, Ath12kWifi WPA3-SAE/TKIP/PR#14, QcaBluetooth#6 BLE 5.x, 33/64 text_fixups,
#     stock HEIC wallpapers, native ADT model name, Camera P0 RPMh dark-sleep teardown).
set -euo pipefail
project="${ELDEN_PROJECT_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}"
clang_bin="${ELDEN_CLANG:-$(command -v clang)}"
board=$project/elden-upstream-board
stage=$project/artifacts/24b156/.24b156-home-direct.v3
ref_v23c5a=$board/out/24b156-home-direct-v23c5a
ref_v23c2c=$board/out/24b156-home-direct-v23c2c
candidate=$board/out/24b156-home-direct-v37
kwork=$stage/out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display
donor=$project/inputs-elden/ipados-27.2.1-24B156/decompressed/kernelcache.im4p.decompressed
fd=$project/artifacts/24b156/fw-elden-payload-ledger-appos/SILICIUM_UEFI-ledger-only.fd
USE_GPU_V2="${USE_GPU_V2:-0}"
if [ "$USE_GPU_V2" = "1" ]; then
  default_plugin=$project/artifacts/24b156/gpu/v2-stage/build/NativeAdrenoMetal.bundle
else
  default_plugin=$project/artifacts/24b156/gpu/pubfast-userspace/build/v35b-bundle/NativeAdrenoMetal.bundle
fi
plugin=${PLUGIN_OVERRIDE:-$default_plugin}
a830_obj=${A830_OBJ_OVERRIDE:-$project/artifacts/24b156/a830-perf-v27/obj}
a830_lib=$candidate/libEldenAdreno830Metal-v37.a
appsync_dir=${APPSYNC_OVERRIDE:-$project/artifacts/24b156/appsync/out-24b156-v37}
wifi_overlay=$project/artifacts/24b156/wifi/phase3-userspace/wifi-overlay.json
wifi_supplicant=$project/artifacts/24b156/wifi/phase3-userspace/wifi-bin/unixnu-wpa_supplicant
bt_fixups_json=$project/artifacts/24b156/bluetooth-p2/bluetoothd-fixups-24b156.json
NO_WALLPAPER_PNG="${NO_WALLPAPER_PNG:-1}"
NO_ABOUT_OVERLAY="${NO_ABOUT_OVERLAY:-1}"
about_dir=${ABOUT_OVERRIDE:-$project/artifacts/24b156/about/.owner-about-v29c/build}
VMM_HIDE_LIST="${VMM_HIDE_LIST:-SpringBoard,bluetoothd,com.apple.WebKit.GPU,adid,fairplayd.A2,fairplayd,fairplaydeviceidentityd,akd}"
mkdir -p "$candidate"

export UNIXNU_OUT=$stage/out
export UNIXNU_ELDEN_AES_DONOR=$donor
export PATH=$project/inputs-elden/ld-classic-only:$PATH
export PYTHONDONTWRITEBYTECODE=1

common=(--os ipados-27.2.1-24B156 -D "$stage/board"
  --local-module "ArmDTPlatform=$stage/image4-abi/ArmDTPlatform"
  --local-module "ArmCpu=$project/artifacts/24b156/armcpu-locked"
  --local-module "ShengUfs=$project/artifacts/24b156/ufs/ShengUfs"
  --local-module "SoftwareAES=$stage/aes-abi/SoftwareAES")

cp -n "$ref_v23c5a/vpu35_4v.mbn" "$candidate/" || true

if [ "${SKIP_KERNEL:-0}" = 0 ]; then
  cp -f "$project/artifacts/24b156/build-elden-buttons-audio-24b156.py" \
        "$stage/board/scripts/build-elden-buttons-audio-24b156.py"
  cp -f "$project/artifacts/24b156/a830-perf-v27/elden-24b156-cpugov-util-v30.patch" \
        "$stage/board/patches/xnu/elden-24b156-cpugov-util.patch"

  cp -f "$ref_v23c5a/libEldenAdreno830Metal-v23c5a.a" "$a830_lib"
  shopt -s nullglob
  perf_objs=("$a830_obj"/*.o)
  shopt -u nullglob
  if [ ${#perf_objs[@]} -gt 0 ]; then
    echo "=== 0. Updating $a830_lib with ${#perf_objs[@]} A830 objects ($a830_obj) ==="
    xcrun ar rcs "$a830_lib" "${perf_objs[@]}"
  else
    echo "ERROR: no .o files in $a830_obj"
    exit 1
  fi

  defcfg="$stage/board/configs/elden-ufs_ipados27_display_defconfig"
  python3 - "$defcfg" "$a830_lib" <<'PY'
import re, sys
from pathlib import Path
p, lib = Path(sys.argv[1]), sys.argv[2]
txt = p.read_text()
new_txt, n = re.subn(r'[^"\s]+/elden-upstream-board/out/24b156-home-direct-[^/]+/libEldenAdreno830Metal-[^.\s"]+\.a', lib, txt)
assert n == 2, f'expected 2 libEldenAdreno830Metal refs in defconfig, replaced {n}'
p.write_text(new_txt)
print('defconfig ->', lib)
PY

  python3 - "$appsync_dir" "$plugin" <<'PY'
import json, sys
from pathlib import Path
asdir, plugin = Path(sys.argv[1]), Path(sys.argv[2])
raw = (asdir / 'lib/UniXNUAppSync.dylib').read_bytes()
assert b'initBLControl:' in raw and b'physical brightness control selected' in raw, 'BacklightMode.m missing!'
assert b'_bypassesClassicMode' not in raw, 'Redundant EldenDisplayCompat.m must not be present!'
appd = (asdir / 'libexec/unixnu-appinstd').read_bytes()
assert b'/fairplay' in appd and b'kern.unixnu_fairplay_diag' in appd, 'GET /fairplay missing in unixnu-appinstd!'
meta = json.loads((plugin / 'gpu-build.json').read_text())
assert meta.get('scanout_submit_order') is True, meta
rgen = meta.get('runtime_generation', 1)
print(f"Verified v37 userspace inputs: UniXNUAppSync + unixnu-appinstd (/fairplay) + AdrenoMetal Runtime v{rgen} ({meta['component'][:9]})")
PY

  python3 - "$project" "$candidate" "$plugin" "$ref_v23c5a" "$appsync_dir" "$about_dir" "$wifi_supplicant" "$NO_WALLPAPER_PNG" "$NO_ABOUT_OVERLAY" <<'PY'
import hashlib, json, re, runpy, sys
from pathlib import Path
root, cand, plugin, ref, asdir, aboutdir, wsupp = map(Path, sys.argv[1:8])
no_wp_png = sys.argv[8] == '1'
no_about = sys.argv[9] == '1'
io = runpy.run_path(str(root / 'UniXNU-upstream/scripts/addon-add-dir.py'))

about_override = {}
if not no_about:
    about_mod = runpy.run_path(str(root / 'artifacts/24b156/about/build_elden_about.py'))
    about_entries, _ = about_mod['overlay_entries'](aboutdir)
    about_override = {name: (mode, content) for name, mode, content in about_entries}

src = ref / 'system.gpuaddon'
entries = io['read'](src)
relinked = {'NativeAdrenoMetal', '_CodeSignature/CodeResources', 'gpu-build.json', 'libvulkan_freedreno.dylib'}

asmeta = json.loads((asdir / 'appsync-overlay.json').read_text())
wifi_override = {it['name']: (int(it['mode'], 8), (asdir / it['rel']).read_bytes())
                 for it in asmeta['wifi_xpc_override']['entries']}
wifi_override['wifi-bin/unixnu-wpa_supplicant'] = (0o755, wsupp.read_bytes())
appsync_new = [(it['name'], int(it['mode'], 8), (asdir / it['rel']).read_bytes())
               for it in asmeta['appsync_entries']]

out, done, about_done, wsupp_done = [], set(), set(), False
inserted_appsync = False
for name, mode, content in entries:
    if no_wp_png and (name.startswith('wallpaper/') or name.startswith('wallpaper-floating/')):
        continue
    if no_about and name.startswith('about-settings/'):
        continue
    if name.startswith('appsync/'):
        if not inserted_appsync:
            out.extend(appsync_new)
            inserted_appsync = True
        continue
    if name == 'sensors/pack.bin':
        continue
    rel = name.removeprefix('addons/NativeAdrenoMetal.bundle/')
    if name.startswith('addons/NativeAdrenoMetal.bundle/') and rel in relinked:
        content = (plugin / rel).read_bytes()
        done.add(rel)
    elif name in about_override:
        mode, content = about_override[name]
        about_done.add(name)
    elif name in wifi_override:
        mode, content = wifi_override[name]
        if name == 'wifi-bin/unixnu-wpa_supplicant':
            wsupp_done = True
    out.append((name, mode, content))
assert done == relinked, done
assert wsupp_done, 'wifi-bin/unixnu-wpa_supplicant missing!'
if not no_about:
    assert about_done == set(about_override)
assert inserted_appsync
pack_bin = root / 'artifacts/24b156/android-stock-dump/pack.bin'
out.append(('sensors/pack.bin', 0o644, pack_bin.read_bytes()))
io['write'](cand / 'system.gpuaddon', out)
raw = (cand / 'system.gpuaddon').read_bytes()
sha, size, nfiles = hashlib.sha256(raw).hexdigest(), len(raw), len(out)

patch = root / 'artifacts/24b156/.24b156-home-direct.v3/board/patches/xnu/elden-24b156-appsync-runtime.patch'
txt = patch.read_text()
arr = lambda h: ', '.join(f'0x{h[i:i+2]}' for i in range(0, 64, 2))
txt = re.sub(r'^\+\tif \(native_gpu_addon_files != \d+ \|\| native_gpu_addon_failed \|\| native_gpu_addon_error \|\|$',
             f'+\tif (native_gpu_addon_files != {nfiles} || native_gpu_addon_failed || native_gpu_addon_error ||', txt, count=1, flags=re.M)
txt = re.sub(r'^\+\t    native_gpu_addon_written \+ native_gpu_addon_same != \d+\) \{$',
             f'+\t    native_gpu_addon_written + native_gpu_addon_same != {nfiles}) {{', txt, count=1, flags=re.M)
if arr(sha) in txt and f'size != {size}' in txt:
    patch.write_text(txt)
    print('appsync patch pinned to v37 addon:', sha, size, f'files={nfiles}')
else:
    m_root = re.search(r'^\+static const char elden_gpu_system_root\[\] = "/private/var/ngpu/elden24b156-([0-9a-f]{12})";$', txt, re.M)
    m_arr  = re.search(r'^\+static const uint8_t elden_gpu_system_sha256\[\] = \{ ([^}]+) \};$', txt, re.M)
    m_size = re.search(r'^\+\tif \(!native_ram_block_gpu_addon \|\| !native_ram_block_gpu_addon\(&addon, &size\) \|\| size != (\d+)\) \{$', txt, re.M)
    assert m_root and m_arr and m_size
    cur_p12, cur_arr, cur_size = m_root.group(1), m_arr.group(1), m_size.group(1)
    assert txt.count(f'elden24b156-{cur_p12}') == 12
    txt = txt.replace(f'elden24b156-{cur_p12}', f'elden24b156-{sha[:12]}')
    txt = txt.replace(cur_arr, arr(sha), 1)
    txt = txt.replace(f'|| size != {cur_size})', f'|| size != {size})', 1)
    patch.write_text(txt)
    print(f'addon updated & appsync patch re-pinned (v37): sha={sha[:12]} size={size} files={nfiles}')
PY
fi

ADDON_SHA=$(shasum -a 256 "$candidate/system.gpuaddon" | awk '{print $1}')

if [ "${SKIP_KERNEL:-0}" = 0 ]; then
  cd "$stage/unixnu"
  echo "=== 1. defconfig $(date +%T) ==="
  ./unixnu defconfig elden-ufs_ipados27_display_defconfig "${common[@]}" > "$candidate/build.log" 2>&1
  echo "=== 2. kernel build $(date +%T) ==="
  ./unixnu build kernel "${common[@]}" --skip-prelink > "$candidate/kernel-build.log" 2>&1 || { tail -100 "$candidate/kernel-build.log"; exit 1; }
  tail -5 "$candidate/kernel-build.log"

  unpre="$kwork/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf"
  otool -l "$unpre" | awk '/segname (__TEXT|__TEXT_EXEC|__DATA_CONST|__DATA)$/{seg=$2} seg && /vmsize/{print seg, $1, $2; seg=""}'

  python3 - "$kwork" "$stage" "$ADDON_SHA" <<'PY'
import hashlib, json, subprocess, sys
from pathlib import Path
kwork, stage, sha = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
native = kwork / 'tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf'
data = native.read_bytes()
assert bytes.fromhex(sha) in data, '32-byte elden_gpu_system_sha256 missing!'
for tok in (
    b'ELDEN-BTNS:', b'ELDEN-AUDIO:', b'ELDEN-AUDIO-DEV:',
    b'ELDEN-A830-PRIO:', b'ELDEN-A830-PWR:', b'ELDEN-A830-PREEMPT:', b'touch-khz=%u',
    b'ELDEN-SNS-P2:', b'EldenAlsService', b'EldenHallService', b'EldenMagService',
    b'ELDEN-HAPTICS:', b'elden_haptics',
    b'ELDEN-BT:', b'ELDEN-BT-P2: READY', b'com.apple.uart.sk.bluetooth', b'elden_bt_bootstrap',
    b'ELDEN-MIC:', b'ELDEN-DSI-PM:', b'elden-audio-dma',
    b'elden-iris-enc', b'UsingHardwareAcceleratedVideoDecoder', b'BrightnessMilliNits',
    b'ELDEN-SHADER-CACHE:', b'elden_reboot_action', b'elden_input_cmd', b'elden_fb_shot',
    b'EldenUsbXhciDevice',
    b'ELDEN-CAM:', b'ELDEN-CAM-P2:', b'ELDEN-CAM-P3:', b'elden_cam_ctl', b'elden_cam_frame', b'ELDEN-DP:',
    b'ELDEN_RTC_CAL: auto-synced', b'EldenRtcReadRawCounter', b'ELDEN_RTC: counter=%u',
    b'vmm-hide', b'com.apple.prngseedd', b'wallpaper PNG overlay skipped',
    b'unixnu_fairplay_diag', b'UniXNU software AES key 0x899', b'UniXNU software AES key 0x89c', b'UniXNU software AES key 0x8a4',
    b'unsupported_hist=', b'probe_unsupported=',
):
    assert tok in data, f'missing expected token {tok!r} in native kernel!'
for forbidden in (b'PLSyndicationLastUpdateDate', b'elden-tz-shanghai', b'elden-skip-trustcache'):
    assert forbidden not in data, f'unexpected removed token {forbidden!r} still in native kernel!'

out = subprocess.check_output(['otool', '-l', str(native)], text=True)
seg = None
for line in out.splitlines():
    s = line.strip()
    if s.startswith('segname '):
        seg = s.split()[1]
    elif seg == '__TEXT_EXEC' and s.startswith('vmsize '):
        sz = int(s.split()[1], 16)
        assert sz <= 0xb90000, f'__TEXT_EXEC exceeded 0xb90000: {s}'
        print(f'__TEXT_EXEC vmsize={sz:#x} <= 0xb90000 (PASS!)')
        seg = None
    elif seg == '__DATA' and s.startswith('vmsize '):
        sz = int(s.split()[1], 16)
        assert sz <= 0x1e8000, f'__DATA exceeded 0x1e8000: {s}'
        print(f'__DATA vmsize={sz:#x} <= 0x1e8000 (PASS!)')
        seg = None

digest = hashlib.sha256(data).hexdigest()
p = stage / 'unixnu/kits/XnuPrelink/fixtures/fileset-24B156-ufs-rootdev-symbols.json'
review = p.read_text()
old = json.loads(review)['inputs']['native_sha256']
assert review.count(old) == 1
p.write_text(review.replace(old, digest))
print(f'native kernel verified (v37) + rootdev updated: {digest}')
PY

  echo "=== 3. prelink (55-kext: +FairPlayIOKit) $(date +%T) ==="
  ./unixnu prelink "${common[@]}" --kernelcache "$donor" > "$candidate/prelink.log" 2>&1 || { tail -80 "$candidate/prelink.log"; exit 1; }
  tail -5 "$candidate/prelink.log"

  cd "$stage"
  python3 scripts/bind-lcd-power.py "$donor" "$kwork/kernel/kernel.macho" "$kwork/kernel/kernel.json" | tee "$candidate/prelink-bindings.txt"
  python3 scripts/check-root-bindings.py "$donor" "$kwork/kernel/kernel.macho" "$kwork/kernel/kernel.map.json" | tee -a "$candidate/prelink-bindings.txt"
  python3 - "$kwork/kernel/kernel.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert not r['missing'], r['missing']
closure = r.get('closure', [])
assert 'com.apple.driver.FairPlayIOKit' in closure, f'FairPlayIOKit missing from closure ({len(closure)} kexts)!'
stub_total = sum(sum(s.values()) for s in r['stubbed'].values())
print(f'prelink OK: closure={len(closure)} kexts (+FairPlayIOKit), missing=0, stubbed={stub_total}')
PY
fi

DFLIP_MODE="${DFLIP_MODE:-2}"
BT_MODE="${BT_MODE:-4}"
MIC_MODE="${MIC_MODE:-2}"
HAPTICS_MODE="${HAPTICS_MODE:-2}"
USB_HOST_MODE="${USB_HOST_MODE:-1}"
CAM_MODE="${CAM_MODE:-0}"
DP_MODE="${DP_MODE:-0}"
SEED_BUMP="${SEED_BUMP:-1}"
CHOSEN_ARGS=(
  --chosen-u32 "elden-metal-table=${METAL_TABLE:-0}"
  --chosen-u32 "elden-pass-trace=${PASS_TRACE:-0}"
  --chosen-u32 "elden-rot-diag=${ROT_DIAG:-0}"
  --chosen-u32 "elden-direct-flip=${DFLIP_MODE}"
  --chosen-u32 "elden-scanout-seed-bump=${SEED_BUMP}"
  --chosen-u32 "elden-triple-buffer=${TRIPLE_BUF:-1}"
  --chosen-u32 "elden-a830-dyn=${A830_DYN:-2}"
  --chosen-u32 "elden-data-wb=${DATA_WB:-1}"
  --chosen-u32 elden-btns=2
  --chosen-u32 elden-audio=3
  --chosen-u32 "elden-audio-vol-max=${AUDIO_VOL_MAX:-960}"
  --chosen-u32 elden-audio-ceil=6
  --chosen-u32 "elden-mic=${MIC_MODE}"
  --chosen-u32 elden-sns=2
  --chosen-u32 "elden-haptics=${HAPTICS_MODE}"
  --chosen-u32 elden-dsi-sleep=2
  --chosen-u32 elden-a830-pwr=11
  --chosen-u32 "elden-bt=${BT_MODE}"
  --chosen-u32 "elden-usb-host=${USB_HOST_MODE}"
  --chosen-u32 "elden-cam=${CAM_MODE}"
  --chosen-u32 "elden-dp=${DP_MODE}"
  --chosen-str "vmm-hide=${VMM_HIDE_LIST}"
)

BT_FIXUP_ARGS=()
while IFS= read -r line; do
  BT_FIXUP_ARGS+=(--text-fixup "$line")
done < <(python3 -c 'import json,sys; [print(f["dt_entry"]) for f in json.load(open(sys.argv[1]))["fixups"]]' "$bt_fixups_json")
echo "Loaded ${#BT_FIXUP_ARGS[@]} / 2 = $((${#BT_FIXUP_ARGS[@]}/2)) bluetoothd text-fixups"

UX_FIXUP_ARGS=(
  --text-fixup dyld_shared_cache_arm64e.36,661937c,d5ca5d94,deffff17
  --text-fixup dyld_shared_cache_arm64e.01,3f4d0e4,08060037,1f2003d5
  --text-fixup VirtualAudio,331338,fd01f597,a0188052
  --text-fixup dyld_shared_cache_arm64e.44,6613c40,80b55794,1f2003d5
  --text-fixup dyld_shared_cache_arm64e.44,6613ca4,67b55794,1f2003d5
  --text-fixup dyld_shared_cache_arm64e.11,2c72c,3f000094,c0038052
  --text-fixup dyld_shared_cache_arm64e.38,463fd54,082141f9,081541f9
)

EXTRA_PACK_ARGS=()
if [ "$NO_WALLPAPER_PNG" = "1" ]; then
  EXTRA_PACK_ARGS+=(--no-wallpaper-png)
fi
if [ "$NO_ABOUT_OVERLAY" = "1" ]; then
  EXTRA_PACK_ARGS+=(--product-str "product-description=iPad Pro 13-inch (M5)")
else
  EXTRA_PACK_ARGS+=(--about-overlay "$about_dir")
fi

echo "=== 4. pack $(date +%T) ==="
cd "$project"
cp "$ref_v23c2c/unixnu.toml" "$candidate/unixnu.toml.v23c2c"
rm -f "$candidate/payload.img" "$candidate/payload-audit.json" "$candidate/ram.img"
python3 -B artifacts/24b156/gpu/pack_elden_system_gpu.py "$candidate" "$kwork/kernel" \
  --wallpaper-class-d --wide-gpu --display-profile gpu-120 --reserve-dpu-buffer --reserve-audio-dma --gpu-opp 7 \
  --bt-adt \
  "${CHOSEN_ARGS[@]}" \
  "${EXTRA_PACK_ARGS[@]}" \
  --gallery-addon "$candidate/system.gpuaddon" \
  --bonded-plugin "$plugin" \
  --turnip-sha256 "$(shasum -a 256 "$plugin/libvulkan_freedreno.dylib" | cut -d' ' -f1)" \
  --wifi-overlay "$wifi_overlay" \
  --appsync-overlay "$appsync_dir/appsync-overlay.json" \
  --iris-fw "$candidate/vpu35_4v.mbn" \
  --sensors-pack "$project/artifacts/24b156/android-stock-dump/pack.bin" \
  --product-p3 \
  --chosen-hex housing-color=0200000000000000010000002e2c2e00 \
  --product-u32 udid-version=2 \
  --product-u32 device-color-policy=0 \
  --product-u32 device-perf-memory-class=8 \
  --product-u32 ui-background-quality=100 \
  --product-u32 ui-weather-quality=100 \
  --product-u32 medusa-overlay-app-capability=1 \
  --product-u32 ui-pip=1 \
  --product-u32 ui-overlay-app=1 \
  --product-u32 ui-floating-live-app=1 \
  --product-u32 ui-pinned-app=1 \
  --product-u32 assistant=1 \
  --product-u32 dictation=0 \
  --product-u32 offline-dictation=0 \
  --product-u32 display-mirroring=1 \
  --text-fixup dyld_shared_cache_arm64e.01,6a60dc8,3cfd0737,e9ffff17 \
  --text-fixup dyld_shared_cache_arm64e.01,4160cc4,80048052,c0008052 \
  --text-fixup dyld_shared_cache_arm64e.01,40df920,80048052,c0008052 \
  --text-fixup dyld_shared_cache_arm64e.01,40e7308,80048052,c0008052 \
  --text-fixup dyld_shared_cache_arm64e.01,4009ec0,401af594,00008052 \
  --text-fixup dyld_shared_cache_arm64e.01,3fb1900,41010054,1f2003d5 \
  "${BT_FIXUP_ARGS[@]}" \
  "${UX_FIXUP_ARGS[@]}"

ELDEN_CANVAS="${ELDEN_CANVAS:-0}"
python3 - "$candidate" "$ELDEN_CANVAS" "$NO_ABOUT_OVERLAY" <<'PY'
import re, sys
from pathlib import Path
cand, canvas, no_about = Path(sys.argv[1]), sys.argv[2], sys.argv[3] == '1'
toml = (cand / "unixnu.toml.v23c2c").read_text()
toml = re.sub(r'^timeout = 5$', 'timeout = 2', toml, count=1, flags=re.M)
m = re.search(r'^args = "(.*)"$', toml, re.M)
assert m
new_toks = []
for t in m.group(1).split():
    if t == 'elden-canvas=1':
        new_toks.append(f'elden-canvas={canvas}')
    elif t == 'elden-vmm-user=1':
        continue  # moved to ADT /chosen/vmm-hide (reclaims ~51 B of boot-args!)
    elif no_about and t == 'elden-about=1':
        continue
    elif t == 'autoreset=1800':
        new_toks.append('autoreset=86400')
    elif t in ('elden-scanout-10bit=2', 'fb-half=2'):
        continue
    else:
        new_toks.append(t)
if not any(t.startswith('elden-software-aes=') for t in new_toks):
    new_toks.append('elden-software-aes=1')
args = ' '.join(new_toks)
assert len(args) < 1024, f'boot args too long: {len(args)}'
toml = toml.replace(f'args = "{m.group(1)}"', f'args = "{args}"', 1)
(cand / "unixnu.toml").write_text(toml)
print(f'unixnu.toml args ({len(args)}/1023 B): {args}')
PY
mcopy -o -i "$candidate/payload.img" "$candidate/unixnu.toml" ::EFI/UniXNU/unixnu.toml

python3 - "$candidate" "$bt_fixups_json" "$NO_ABOUT_OVERLAY" <<'PY'
import hashlib, json, re, sys
from pathlib import Path
cand, bt_json, no_about = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3] == '1'
toml = (cand / "unixnu.toml").read_text()
m = re.search(r'^args = "(.*)"$', toml, re.M)
assert m and len(m.group(1)) < 1024
audit_path = cand / "payload-audit.json"
audit = json.loads(audit_path.read_text())
ref = json.loads((cand.parent / '24b156-home-direct-v23c2c/payload-audit.json').read_text())
bt_fixups = [f['dt_entry'] for f in json.loads(bt_json.read_text())['fixups']]
base_fixups = [
    'dyld_shared_cache_arm64e.01,6a60dc8,3cfd0737,e9ffff17',
    'dyld_shared_cache_arm64e.01,4160cc4,80048052,c0008052',
    'dyld_shared_cache_arm64e.01,40df920,80048052,c0008052',
    'dyld_shared_cache_arm64e.01,40e7308,80048052,c0008052',
    'dyld_shared_cache_arm64e.01,4009ec0,401af594,00008052',
    'dyld_shared_cache_arm64e.01,3fb1900,41010054,1f2003d5',
]
ux_fixups = [
    'dyld_shared_cache_arm64e.36,661937c,d5ca5d94,deffff17',
    'dyld_shared_cache_arm64e.01,3f4d0e4,08060037,1f2003d5',
    'VirtualAudio,331338,fd01f597,a0188052',
    'dyld_shared_cache_arm64e.44,6613c40,80b55794,1f2003d5',
    'dyld_shared_cache_arm64e.44,6613ca4,67b55794,1f2003d5',
    'dyld_shared_cache_arm64e.11,2c72c,3f000094,c0038052',
    'dyld_shared_cache_arm64e.38,463fd54,082141f9,081541f9',
]
assert audit['text_fixups'] == base_fixups + bt_fixups + ux_fixups
assert len(audit['text_fixups']) == 33 <= 64
changed = {k for k in set(audit['signatures']) | set(ref['signatures']) if audit['signatures'].get(k) != ref['signatures'].get(k)}
allowed = {
    'NativeAdrenoMetal', 'libvulkan_freedreno.dylib',
    'unixnu-wpa_supplicant',
    'unixnu-appinstd', 'libexec/unixnu-appinstd',
    'UniXNUAppSync.dylib', 'backboardd', 'libexec/backboardd',
    'elden-bluetool', 'launchd.plist',
    'EldenAbout.dylib', 'AboutSettings.bundle',
    'EldenHapticsSettings.dylib', 'SoundsAndHaptics.bundle',
    'EldenCamAssistant', 'libexec/EldenCamAssistant',
}
assert changed <= allowed, changed
if no_about:
    assert 'EldenAbout.dylib' not in audit['signatures'] and 'AboutSettings.bundle' not in audit['signatures']
audit["boot_args"] = m.group(1)
audit["payload_sha256"] = hashlib.sha256((cand / "payload.img").read_bytes()).hexdigest()
audit_path.write_text(json.dumps(audit, indent=2) + "\n")
print(f"R37 verified: 33/64 text_fixups, /chosen/vmm-hide set, Runtime v2, userspace delta:", sorted(changed))
PY

echo "=== 5. image + verify $(date +%T) ==="
cd "$board"
python3 -B scripts/build_phase2_image.py --kind boot --embed-payload --header-version 4 --fd "$fd" \
  --payload "$candidate/payload.img" --work "$candidate" \
  --clang "$clang_bin" --output "$candidate/ram.img" | grep -E '^(image|sha256)' || true

ksize=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["kernel_bytes"])' "$candidate/payload-audit.json")
ksha=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["kernel_sha256"])' "$candidate/payload-audit.json")
python3 -B scripts/verify_phase2_artifact.py --kind boot --embed-payload --image "$candidate/ram.img" --fd "$fd" \
  --shim "$candidate/shim-boot-embed.bin" --payload "$candidate/payload.img" --expect-kernel-bytes "$ksize" \
  --expect-kernel-sha256 "$ksha" --expect-timeout 2 --expect-default xnu --xnu-title "iPadOS 27.2.1 (24B156)" \
  --report "$candidate/verify.json" --expect-xnu-arg=data-persist=2 --expect-xnu-arg=elden-persist-probe=2 \
  --expect-xnu-arg=elden-a830-metal=232 --expect-xnu-arg=elden-a830-system=232 --expect-xnu-arg=fb-gpu=1 \
  --forbid-xnu-arg=ephemeral-storage --forbid-xnu-arg=data-reset --forbid-xnu-arg=dpu-scanout | tail -3

python3 -B - "$project" "$candidate" "$kwork/kernel" <<'PY'
import json, runpy, sys
from pathlib import Path
project_root, candidate, kernel_dir = map(Path, sys.argv[1:4])
scratch = project_root / 'artifacts/24b156/gpu/metal-abi'
audit = runpy.run_path(str(scratch / 'audit-packed-elden-24b156.py'))
abi = json.loads((scratch / 'ioaccelerator-base-abi-24B156.json').read_text())
result = audit['run'](kernel_dir / 'kernel.macho', abi, candidate / 'payload-audit.json', candidate / 'ram.img')
assert result and result['packed_payload_verified']
(candidate / 'metal-abi-audit.json').write_text(json.dumps(result, indent=2) + '\n')
ram_sz = (candidate / 'ram.img').stat().st_size
limit = 96 * 1024 * 1024
print(f'packed IOGPUFamily ABI verified (v37); ram.img={ram_sz:,} B ({ram_sz/1048576:.2f} MiB), headroom={limit-ram_sz:,} B')
PY
cp "$kwork/kernel/kernel.macho" "$candidate/kernel.macho.sym"
cp "$candidate/ram.img" "$candidate/ram-r37-prod.img"
shasum -a 256 "$candidate/ram-r37-prod.img"
echo "=== V37 ALL DONE $(date +%T) ==="

#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Parameterized stripped RELEASE_ARM64_BCM2837 offline-boot build pipeline for
# Lenovo Legion Y700 Gen 4 (TB322FC / elden / SM8750P) running iPadOS 27.2.1 (24B156).
#
# Configuration sources (environment variables take precedence over local.toml):
#   ELDEN_UNIXNU_DIR       Checkout of UniXNU build harness
#   ELDEN_BOARD_DIR        Staged Elden board directory containing board.toml & patches/
#   ELDEN_STAGE_DIR        Working output stage directory (default: ./out/release-stage)
#   ELDEN_IPSW_DIR         Directory containing decompressed/kernelcache.im4p.decompressed
#   ELDEN_FW_DIR           Directory containing verified TB322FC vendor firmware blobs
#   ELDEN_UEFI_FD          Built SILICIUM_UEFI-release-v2.fd (from uefi/ + mu_wide_platforms)
#   ELDEN_METAL_BUNDLE     Built NativeAdrenoMetal.bundle (production default: v35b-bundle)
#   ELDEN_METAL_BUNDLE_V2  Optional staged AdrenoMetal Runtime v2 bundle (used when USE_GPU_V2=1)
#   USE_GPU_V2             Set to 1 to opt into AdrenoMetal Runtime v2 portrait prototype (default: 0)
#   ELDEN_ABOUT_DIR        Optional legacy EldenAbout overlay directory (default off: native ADT /product/product-description)
#   ELDEN_WIFI_OVERLAY     Optional path to wifi-overlay.json
#   ELDEN_WIFI_ARCHIVE     Optional locally built stable Wi-Fi archive override
#   ELDEN_WIFI_ARCHIVE_SHA256  Required pin when overriding the Wi-Fi archive
#   ELDEN_APPSYNC_OVERLAY  Optional path to appsync-overlay.json (v37 authenticated /fairplay + Camera P3 hygiene)
#   ELDEN_SOFTWARE_AES_DIR Optional override for SoftwareAES (default: ./drivers/software-aes)
#   ELDEN_XNUPRELINK_DIR   Optional override for XnuPrelink (default: ./kits/XnuPrelink)
#   ELDEN_GPUADDON         Path to assembled system.gpuaddon (matching kernel SHA-256 pin)
#   ELDEN_PHASE2_SCRIPTS   Directory containing build_phase2_image.py & verify_phase2_artifact.py
#   ELDEN_DATA_UUID        Your TB322FC APFS Data volume UUID (never commit real UUIDs)
#   ELDEN_UNIQUE_CHIP_ID   Per-unit 64-bit hex /chosen/unique-chip-id (unique MAC/BD_ADDR/UDID/AES keys)
#   ELDEN_SKU_RAM_GB       Physical RAM SKU: 12 (memory-class=7) or 16 (memory-class=8, default)
#   ELDEN_BASE_PAYLOAD     Optional base FAT32 payload.img template for pack_elden_system_gpu.py
#   STRICT_FW_HASHES       Set to 1 to enforce bit-exact ZUXOS 1.5.10.259 firmware hashes (default: 0)
#   ELDEN_OUT_DIR          Output directory for payload.img and ram.img
#   ELDEN_CLANG            LLVM 20 clang binary for BootShim assembly
#
# Flags:
#   --dry-run / DRY_RUN=1  Verify inputs, firmware hashes, and staged config without compiling
#   --skip-kernel          Skip defconfig/kernel/prelink and only re-pack payload.img + ram.img
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRY_RUN="${DRY_RUN:-0}"
SKIP_KERNEL="${SKIP_KERNEL:-0}"

for arg in "$@"; do
  case "$arg" in
    --dry-run) DRY_RUN=1 ;;
    --skip-kernel) SKIP_KERNEL=1 ;;
    -h|--help)
      sed -n '2,30p' "$0"
      exit 0
      ;;
    *)
      echo "ERROR: unknown argument: $arg" >&2
      exit 2
      ;;
  esac
done

# Optional local.toml defaults (git-ignored)
if [ -f "${REPO_ROOT}/local.toml" ]; then
  eval "$(python3 - "${REPO_ROOT}/local.toml" <<'PY'
import shlex, sys, tomllib
doc = tomllib.loads(open(sys.argv[1], 'rb').read().decode('utf-8'))
paths = doc.get('paths', {})
dev = doc.get('device', {})
mapping = {
    'ELDEN_UNIXNU_DIR': paths.get('unixnu_dir'),
    'ELDEN_IPSW_DIR': paths.get('ipsw_dir'),
    'ELDEN_FW_DIR': paths.get('firmware_dir'),
    'ELDEN_OUT_DIR': paths.get('out_dir'),
    'ELDEN_BASE_PAYLOAD': paths.get('base_payload'),
    'ELDEN_CLANG': paths.get('llvm_clang'),
    'ELDEN_WIFI_ARCHIVE': paths.get('wifi_archive'),
    'ELDEN_WIFI_ARCHIVE_SHA256': paths.get('wifi_archive_sha256'),
    'ELDEN_DATA_UUID': dev.get('data_volume_uuid'),
    'ELDEN_UNIQUE_CHIP_ID': dev.get('unique_chip_id'),
    'ELDEN_SKU_RAM_GB': dev.get('sku_ram_gb'),
}
for k, v in mapping.items():
    if v is not None and str(v) != '':
        print(f': "${{{k}:={shlex.quote(str(v))}}}"')
PY
  )"
fi

UNIXNU_DIR="${ELDEN_UNIXNU_DIR:?Set ELDEN_UNIXNU_DIR (or paths.unixnu_dir in local.toml)}"
STAGE="${ELDEN_STAGE_DIR:-${REPO_ROOT}/out/release-stage}"
BOARD_DIR="${ELDEN_BOARD_DIR:-${STAGE}/board}"
IPSW_DIR="${ELDEN_IPSW_DIR:?Set ELDEN_IPSW_DIR (or paths.ipsw_dir in local.toml)}"
FW_DIR="${ELDEN_FW_DIR:?Set ELDEN_FW_DIR (or paths.firmware_dir in local.toml)}"
UEFI_FD="${ELDEN_UEFI_FD:?Set ELDEN_UEFI_FD to your built SILICIUM_UEFI-release-v2.fd}"
USE_GPU_V2="${USE_GPU_V2:-0}"
if [ "$USE_GPU_V2" = "1" ]; then
  PLUGIN="${ELDEN_METAL_BUNDLE_V2:?Set ELDEN_METAL_BUNDLE_V2 when USE_GPU_V2=1 (or leave USE_GPU_V2=0 for production v35b-bundle)}"
else
  PLUGIN="${ELDEN_METAL_BUNDLE:?Set ELDEN_METAL_BUNDLE to your built NativeAdrenoMetal.bundle}"
fi
CANDIDATE="${ELDEN_OUT_DIR:-${REPO_ROOT}/out/24b156-release}"
CLANG_BIN="${ELDEN_CLANG:-$(command -v clang)}"
DONOR="${IPSW_DIR}/decompressed/kernelcache.im4p.decompressed"
KWORK="${STAGE}/out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display"
BOOT_LIMIT=100663296

STRICT_FW_HASHES="${STRICT_FW_HASHES:-0}"
SKU_RAM_GB="${ELDEN_SKU_RAM_GB:-16}"
case "$SKU_RAM_GB" in
  12) MEM_CLASS=7 ;;
  16) MEM_CLASS=8 ;;
  *)
    echo "ERROR: unsupported ELDEN_SKU_RAM_GB=${SKU_RAM_GB} (expected 12 or 16)" >&2
    exit 2
    ;;
esac

mkdir -p "$CANDIDATE" "$STAGE"

echo "=== 0. Verify vendor firmware & generate build-time Adreno 830 firmware header ==="
FW_GEN_ARGS=(
  --fw-dir "$FW_DIR"
  --manifest "${REPO_ROOT}/manifests/firmware-hashes.json"
  --out "${REPO_ROOT}/drivers/adreno830/EldenAdreno830MetalFirmware.h"
  --check-vendor
)
if [ "$STRICT_FW_HASHES" = "1" ]; then
  FW_GEN_ARGS+=(--strict-hashes)
fi
python3 "${REPO_ROOT}/tools/gen-firmware-headers.py" "${FW_GEN_ARGS[@]}"

for req in "$DONOR" "$UEFI_FD" "${PLUGIN}/libvulkan_freedreno.dylib"; do
  if [ ! -f "$req" ]; then
    echo "ERROR: missing required local input: $req" >&2
    exit 1
  fi
done

DATA_UUID="${ELDEN_DATA_UUID:-00000000-0000-0000-0000-000000000000}"
if [ "$DRY_RUN" != "1" ] && [ "$DATA_UUID" = "00000000-0000-0000-0000-000000000000" ]; then
  echo "ERROR: set ELDEN_DATA_UUID (or device.data_volume_uuid in local.toml) to your TB322FC APFS Data UUID" >&2
  exit 1
fi

export UNIXNU_OUT="${STAGE}/out"
export UNIXNU_ELDEN_AES_DONOR="$DONOR"
# Compile the larger optional trace families only for explicitly requested
# diagnostic images. Runtime flags alone must not exhaust the normal kernel's
# fixed prelink text layout. The normal resource/sync/media paths are unchanged.
export ELDEN_BUILD_STAGE_TRACE="${STAGE_TRACE:-0}"
export ELDEN_BUILD_OWNED_WORDS_FAST="${OWNED_WORDS_FAST:-0}"
if [ "${IRIS_COVER_DIAG:-0}" = 1 ] || [ "${IRIS_START_DIAG:-0}" = 1 ]; then
  export ELDEN_BUILD_MEDIA_DIAG=1
else
  export ELDEN_BUILD_MEDIA_DIAG=0
fi
export XNU_KERNEL_CONFIG=RELEASE
export PYTHONDONTWRITEBYTECODE=1

COMMON_ARGS=(
  --os ipados-27.2.1-24B156
  -D "$BOARD_DIR"
  --local-module "ArmCpu=${REPO_ROOT}/drivers/armcpu"
  --local-module "ShengUfs=${REPO_ROOT}/drivers/ufs"
)
if [ -d "${REPO_ROOT}/drivers/battery/ArmDTPlatform" ]; then
  COMMON_ARGS+=(--local-module "ArmDTPlatform=${REPO_ROOT}/drivers/battery/ArmDTPlatform")
fi
SOFTWARE_AES_DIR="${ELDEN_SOFTWARE_AES_DIR:-${REPO_ROOT}/drivers/software-aes}"
if [ -d "$SOFTWARE_AES_DIR" ]; then
  COMMON_ARGS+=(--local-module "SoftwareAES=${SOFTWARE_AES_DIR}")
fi
XNUPRELINK_DIR="${ELDEN_XNUPRELINK_DIR:-${REPO_ROOT}/kits/XnuPrelink}"
if [ -d "$XNUPRELINK_DIR" ]; then
  COMMON_ARGS+=(--local-module "XnuPrelink=${XNUPRELINK_DIR}")
fi

# Explicit stable-build pin: prevents a mutable experimental archive from
# silently replacing the validated Wi-Fi driver during a GPU rebuild.
WIFI_PIN_REPORT=""
if [ -n "${ELDEN_WIFI_ARCHIVE:-}" ] || [ -n "${ELDEN_WIFI_ARCHIVE_SHA256:-}" ]; then
  WIFI_PIN_REPORT="$CANDIDATE/wifi-build-inputs.json"
  WIFI_PREFLIGHT="$CANDIDATE/wifi-preflight.json"
  WIFI_PIN_ARGS=(--repo "$REPO_ROOT" --board "$BOARD_DIR" --archive "${ELDEN_WIFI_ARCHIVE:?Set ELDEN_WIFI_ARCHIVE}"
    --sha256 "${ELDEN_WIFI_ARCHIVE_SHA256:?Set ELDEN_WIFI_ARCHIVE_SHA256}")
  if [ "$DRY_RUN" = "1" ] || [ "$SKIP_KERNEL" = "1" ]; then
    python3 "${REPO_ROOT}/tools/verify_wifi_stage.py" "${WIFI_PIN_ARGS[@]}" --report "$WIFI_PREFLIGHT"
    if [ "$DRY_RUN" != "1" ] && [ "$SKIP_KERNEL" = "1" ]; then
      python3 - "$WIFI_PREFLIGHT" "$WIFI_PIN_REPORT" "$KWORK/kernel/kernel.macho" <<'PY2'
import hashlib,json,sys
from pathlib import Path
pre,old,kernel=map(Path,sys.argv[1:])
if not old.is_file() or not kernel.is_file():raise SystemExit('Wi-Fi pin is not bound to a built kernel; rebuild without --skip-kernel')
a,b=json.loads(pre.read_text()),json.loads(old.read_text())
if any(b.get(k)!=a[k] for k in a) or b.get('kernel_sha256')!=hashlib.sha256(kernel.read_bytes()).hexdigest():
    raise SystemExit('Wi-Fi pin or kernel changed; rebuild without --skip-kernel')
PY2
    fi
  else
    python3 "${REPO_ROOT}/tools/verify_wifi_stage.py" "${WIFI_PIN_ARGS[@]}" --apply --report "$WIFI_PIN_REPORT"
  fi
fi

if [ "$DRY_RUN" = "1" ]; then
  echo "DRY_RUN=1: preflight complete."
  echo "  UNIXNU_DIR:  $UNIXNU_DIR"
  echo "  BOARD_DIR:   $BOARD_DIR"
  echo "  DONOR:       $DONOR"
  echo "  UEFI_FD:     $UEFI_FD"
  echo "  PLUGIN:      $PLUGIN"
  echo "  SKU_RAM_GB:  ${SKU_RAM_GB} GB (device-perf-memory-class=${MEM_CLASS})"
  echo "  CHIP_ID:     ${ELDEN_UNIQUE_CHIP_ID:-<base-payload default; set ELDEN_UNIQUE_CHIP_ID per unit>}"
  echo "  CANDIDATE:   $CANDIDATE (boot_a/boot_b active-slot limit: ${BOOT_LIMIT} B / 96 MiB)"
  exit 0
fi

if [ ! -f "${BOARD_DIR}/board.toml" ]; then
  echo "ERROR: missing ${BOARD_DIR}/board.toml; stage your board directory with xnu-patches/ + configs/ first (see docs/BUILD-GUIDE.md)" >&2
  exit 1
fi

if [ "$SKIP_KERNEL" = "0" ]; then
  if [ -f "${BOARD_DIR}/configs/elden-ufs_ipados27_display_defconfig" ]; then
    python3 - "${BOARD_DIR}/configs/elden-ufs_ipados27_display_defconfig" "$DATA_UUID" <<'PY'
import re, sys
from pathlib import Path
p, uuid = Path(sys.argv[1]), sys.argv[2]
txt = p.read_text(encoding='utf-8')
txt = re.sub(r'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="[^"]+"', f'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="{uuid}"', txt, count=1)
p.write_text(txt, encoding='utf-8')
PY
  fi

  echo "=== 1. UniXNU defconfig (RELEASE_ARM64_BCM2837) ==="
  (cd "$UNIXNU_DIR" && ./unixnu defconfig elden-ufs_ipados27_display_defconfig "${COMMON_ARGS[@]}") \
    > "${CANDIDATE}/defconfig.log" 2>&1

  echo "=== 2. Build stripped RELEASE_ARM64_BCM2837 kernel + drivers ==="
  (cd "$UNIXNU_DIR" && ./unixnu build kernel "${COMMON_ARGS[@]}" --skip-prelink) \
    > "${CANDIDATE}/kernel-build.log" 2>&1 || { tail -80 "${CANDIDATE}/kernel-build.log"; exit 1; }

  echo "=== 3. Prelink 55-kext MH_FILESET (USB-Host + lifs + com.apple.driver.FairPlayIOKit) ==="
  (cd "$UNIXNU_DIR" && ./unixnu prelink "${COMMON_ARGS[@]}" --kernelcache "$DONOR") \
    > "${CANDIDATE}/prelink.log" 2>&1 || { tail -60 "${CANDIDATE}/prelink.log"; exit 1; }

  python3 - "${KWORK}/kernel/kernel.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert not r['missing'], f'unresolved kernel symbols: {r["missing"]}'
stubbed = sum(sum(s.values()) for s in r['stubbed'].values())
assert stubbed <= 5, f'stubbed exceeded 5: {stubbed} {r["stubbed"]}'
assert 'com.apple.filesystems.lifs' in r['closure'], 'lifs missing from closure'
assert 'com.apple.driver.FairPlayIOKit' in r['closure'], 'FairPlayIOKit missing from closure'
print(f'prelink OK: missing=0, stubbed={stubbed}, closure={len(r["closure"])} kexts (+FairPlayIOKit)')
PY
  if [ -n "$WIFI_PIN_REPORT" ]; then
    python3 - "$WIFI_PIN_REPORT" "$KWORK/kernel/kernel.macho" <<'PY2'
import hashlib,json,sys
from pathlib import Path
report,kernel=map(Path,sys.argv[1:]);a=json.loads(report.read_text())
a['kernel_sha256']=hashlib.sha256(kernel.read_bytes()).hexdigest()
report.write_text(json.dumps(a,indent=2)+'\n')
PY2
  fi
fi

DFLIP_MODE="${DFLIP_MODE:-2}"
BT_MODE="${BT_MODE:-4}"
MIC_MODE="${MIC_MODE:-2}"
HAPTICS_MODE="${HAPTICS_MODE:-2}"
USB_HOST_MODE="${USB_HOST_MODE:-1}"
CAM_MODE="${CAM_MODE:-0}"
DP_MODE="${DP_MODE:-0}"
SD_MODE="${SD_MODE:-0}"
SEED_BUMP="${SEED_BUMP:-1}"
A830_PWR="${A830_PWR:-11}"
METAL_TABLE="${METAL_TABLE:-0}"
NO_WALLPAPER_PNG="${NO_WALLPAPER_PNG:-1}"
NO_ABOUT_OVERLAY="${NO_ABOUT_OVERLAY:-1}"
VMM_HIDE_LIST="${VMM_HIDE_LIST:-SpringBoard,bluetoothd,com.apple.WebKit.GPU,adid,fairplayd.A2,fairplayd,fairplaydeviceidentityd,akd}"

BT_FIXUP_ARGS=()
while IFS= read -r line; do
  BT_FIXUP_ARGS+=(--text-fixup "$line")
done < <(python3 -c 'import json,sys; [print(f["dt_entry"]) for f in json.load(open(sys.argv[1]))["fixups"]]' \
  "${REPO_ROOT}/drivers/bluetooth-p2/bluetoothd-fixups-24b156.json")

# Round 37+: 35/64 text-fixups (6 base + 20 bluetoothd + 7 UX + 2 Camera P1 DSC), native stock HEIC
# wallpapers (--no-wallpaper-png), native ADT product-description, 55-kext prelink (+FairPlayIOKit),
# SoftwareAES 0x899/0x89c/0x8a4 + native_aes_format_diag (elden-software-aes=1), ADT /chosen/vmm-hide,
# multi-SKU RAM memory-class (12 GB -> 7, 16 GB -> 8), per-unit /chosen/unique-chip-id,
# authenticated GET /fairplay (v37 AppSync), and USE_GPU_V2=0 production v35b-bundle default.
PACK_ARGS=(
  --wallpaper-class-d --wide-gpu --display-profile gpu-120 --reserve-dpu-buffer --reserve-audio-dma --gpu-opp 7
  --bt-adt --product-p3
  --chosen-u32 "elden-metal-table=${METAL_TABLE}"
  --chosen-u32 "elden-linear-gmem=${LINEAR_GMEM:-0}"
  --chosen-u32 "elden-alloc-diag=${ALLOC_DIAG:-0}"
  --chosen-u32 "elden-stage-trace=${STAGE_TRACE:-0}"
  --chosen-u32 "elden-pipeline-diag=${PIPELINE_DIAG:-0}"
  --chosen-u32 "elden-encode-bytes-fast=${ENCODE_BYTES_FAST:-0}"
  --chosen-u32 "elden-bo-cache-recheck=${BO_CACHE_RECHECK:-0}"
  --chosen-u32 "elden-direct-flip=${DFLIP_MODE}"
  --chosen-u32 "elden-scanout-seed-bump=${SEED_BUMP}"
  --chosen-u32 "elden-triple-buffer=${TRIPLE_BUF:-1}"
  --chosen-u32 "elden-a830-dyn=${A830_DYN:-2}"
  --chosen-u32 "elden-a830-pool-mib=${A830_POOL_MIB:-256}"
  --chosen-u32 "elden-data-wb=${DATA_WB:-1}"
  --chosen-u32 elden-btns=2
  --chosen-u32 elden-audio=3
  --chosen-u32 elden-audio-vol-max=960
  --chosen-u32 elden-audio-ceil=6
  --chosen-u32 "elden-mic=${MIC_MODE}"
  --chosen-u32 elden-sns=2
  --chosen-u32 "elden-haptics=${HAPTICS_MODE}"
  --chosen-u32 elden-dsi-sleep=2
  --chosen-u32 "elden-a830-pwr=${A830_PWR}"
  --chosen-u32 "elden-bt=${BT_MODE}"
  --chosen-u32 "elden-usb-host=${USB_HOST_MODE}"
  --chosen-u32 "elden-cam=${CAM_MODE}"
  --chosen-u32 "elden-dp=${DP_MODE}"
  --chosen-u32 "elden-sd=${SD_MODE}"
  --chosen-str "vmm-hide=${VMM_HIDE_LIST}"
  --chosen-hex housing-color=0200000000000000010000002e2c2e00
  --memory-class "${MEM_CLASS}"
  --product-u32 udid-version=2
  --product-u32 device-color-policy=0
  --product-u32 ui-background-quality=100
  --product-u32 ui-weather-quality=100
  --product-u32 medusa-overlay-app-capability=1
  --product-u32 ui-pip=1
  --product-u32 ui-overlay-app=1
  --product-u32 ui-floating-live-app=1
  --product-u32 ui-pinned-app=1
  --product-u32 assistant=1
  --product-u32 dictation=0
  --product-u32 offline-dictation=0
  --product-u32 display-mirroring=1
  --bonded-plugin "$PLUGIN"
  --turnip-sha256 "$(shasum -a 256 "${PLUGIN}/libvulkan_freedreno.dylib" | cut -d' ' -f1)"
  --iris-fw "${FW_DIR}/vpu35_4v.mbn"
  --sensors-pack "${FW_DIR}/pack.bin"
  --text-fixup dyld_shared_cache_arm64e.01,6a60dc8,3cfd0737,e9ffff17
  --text-fixup dyld_shared_cache_arm64e.01,4160cc4,80048052,c0008052
  --text-fixup dyld_shared_cache_arm64e.01,40df920,80048052,c0008052
  --text-fixup dyld_shared_cache_arm64e.01,40e7308,80048052,c0008052
  --text-fixup dyld_shared_cache_arm64e.01,4009ec0,401af594,00008052
  --text-fixup dyld_shared_cache_arm64e.01,3fb1900,41010054,1f2003d5
  "${BT_FIXUP_ARGS[@]}"
  --text-fixup dyld_shared_cache_arm64e.36,661937c,d5ca5d94,deffff17
  --text-fixup dyld_shared_cache_arm64e.01,3f4d0e4,08060037,1f2003d5
  --text-fixup VirtualAudio,331338,fd01f597,a0188052
  --text-fixup dyld_shared_cache_arm64e.44,6613c40,80b55794,1f2003d5
  --text-fixup dyld_shared_cache_arm64e.44,6613ca4,67b55794,1f2003d5
  --text-fixup dyld_shared_cache_arm64e.11,2c72c,3f000094,c0038052
  --text-fixup dyld_shared_cache_arm64e.38,463fd54,082141f9,081541f9
  # Camera P1 (24B156 DSC 4-byte verified text-fixups for AVFoundation/CMIO camera metadata & routing):
  --text-fixup dyld_shared_cache_arm64e.13,1e8fe4,00014739,00008052
  --text-fixup dyld_shared_cache_arm64e.13,57facc,73e21c91,73421d91
)

[ -n "${ELDEN_BASE_PAYLOAD:-}" ] && PACK_ARGS+=(--base-payload "$ELDEN_BASE_PAYLOAD")
if [ -n "${ELDEN_UNIQUE_CHIP_ID:-}" ]; then
  PACK_ARGS+=(--unique-chip-id "$ELDEN_UNIQUE_CHIP_ID")
else
  echo "WARN: ELDEN_UNIQUE_CHIP_ID is unset; set a per-unit 64-bit hex ID in local.toml to avoid shared MAC/BD_ADDR/UDID/AES keys." >&2
fi
[ "$NO_WALLPAPER_PNG" = "1" ] && PACK_ARGS+=(--no-wallpaper-png)
if [ "$NO_ABOUT_OVERLAY" = "1" ]; then
  PACK_ARGS+=(--product-str "product-description=iPad Pro 13-inch (M5)")
elif [ -n "${ELDEN_ABOUT_DIR:-}" ]; then
  PACK_ARGS+=(--about-overlay "$ELDEN_ABOUT_DIR")
fi
[ -n "${ELDEN_GPUADDON:-}" ] && PACK_ARGS+=(--gallery-addon "$ELDEN_GPUADDON")
[ -n "${ELDEN_WIFI_OVERLAY:-}" ] && PACK_ARGS+=(--wifi-overlay "$ELDEN_WIFI_OVERLAY")
[ -n "${ELDEN_APPSYNC_OVERLAY:-}" ] && PACK_ARGS+=(--appsync-overlay "$ELDEN_APPSYNC_OVERLAY")

echo "=== 4. Pack FAT payload.img + clean offline unixnu.toml (timeout=2) ==="
rm -f "${CANDIDATE}/payload.img" "${CANDIDATE}/payload-audit.json" "${CANDIDATE}/ram.img"
python3 -B "${REPO_ROOT}/tools/pack_elden_system_gpu.py" "$CANDIDATE" "${KWORK}/kernel" "${PACK_ARGS[@]}"
cp -f "${REPO_ROOT}/configs/unixnu.toml.release.example" "${CANDIDATE}/unixnu.toml"
# Optional experiments/diagnostics; keep normal builds unchanged. The UI
# power policy does not modify the frequency table or thermal trip caps.
python3 - "${CANDIDATE}/unixnu.toml" "${UI_POWER_POLICY:-0}" "${IRIS_COVER_DIAG:-0}" "${IRIS_START_DIAG:-0}" "${RECOUNT_POLICY:-0}" <<'PY'
import re, sys
from pathlib import Path
p = Path(sys.argv[1]); text = p.read_text()
m = re.search(r'^args = "(.*)"$', text, re.M)
assert m, 'missing XNU boot args'
values = sys.argv[2:]
assert all(v in ('0', '1') for i, v in enumerate(values) if i != 3), 'diagnostic/policy flags must be 0 or 1'
assert values[3] in ('0', '1'), 'RECOUNT_POLICY must be 0 or 1 (mode 2 deferred to a separate experiment)'
args = m.group(1) + ''.join(' ' + name + '=' + value for name, value in zip(
    ('elden-ui-power', 'elden-iris-coverdiag', 'elden-iris-startdiag', 'elden-recount-policy'), values) if value != '0')
assert len(args) < 1024, 'XNU boot args too long'
p.write_text(text[:m.start(1)] + args + text[m.end(1):])
PY
mcopy -o -i "${CANDIDATE}/payload.img" "${CANDIDATE}/unixnu.toml" ::EFI/UniXNU/unixnu.toml

echo "=== 5. Assemble Android boot v4 ram.img & enforce <= 96 MiB boot_a/boot_b (active slot) limit ==="
PHASE2_SCRIPTS="${ELDEN_PHASE2_SCRIPTS:?Set ELDEN_PHASE2_SCRIPTS to directory containing build_phase2_image.py}"
python3 -B "${PHASE2_SCRIPTS}/build_phase2_image.py" --kind boot --embed-payload --header-version 4 \
  --fd "$UEFI_FD" --payload "${CANDIDATE}/payload.img" --work "$CANDIDATE" \
  --clang "$CLANG_BIN" --output "${CANDIDATE}/ram.img"

RAM_BYTES="$(wc -c < "${CANDIDATE}/ram.img" | tr -d ' ')"
echo "ram.img: ${RAM_BYTES} bytes (boot_a/boot_b active-slot limit: ${BOOT_LIMIT} bytes, headroom: $((BOOT_LIMIT - RAM_BYTES)) bytes)"
if [ "$RAM_BYTES" -gt "$BOOT_LIMIT" ]; then
  echo "ERROR: ram.img (${RAM_BYTES} B) exceeds 96 MiB boot_a/boot_b (active slot) limit (${BOOT_LIMIT} B)!" >&2
  exit 1
fi
shasum -a 256 "${CANDIDATE}/ram.img"
echo "=== RELEASE build complete; test via: fastboot boot ${CANDIDATE}/ram.img ==="

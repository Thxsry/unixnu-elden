#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Reproducible stripped RELEASE_ARM64_BCM2837 offline-boot build template for
# Lenovo Legion Y700 Gen 4 (TB322FC / elden / SM8750P) running iPadOS 27.2.1 (24B156).
#
# Prerequisites (bring your own local inputs — ZERO proprietary files live in this repo):
#   ELDEN_UNIXNU_DIR    Checkout of UniXNU build harness
#   ELDEN_STAGE_DIR     Isolated working stage directory
#   ELDEN_IPSW_DIR      Directory containing decompressed 24B156 kernelcache.im4p.decompressed
#   ELDEN_FW_DIR        Directory containing verified TB322FC vendor firmware (manifests/firmware-hashes.json)
#   ELDEN_UEFI_FD       Built SILICIUM_UEFI-release.fd (compiled from uefi/ + mu_wide_platforms)
#   ELDEN_METAL_BUNDLE  Built NativeAdrenoMetal.bundle (compiled from gpu-metal/ + metal2vulkan + Turnip)
#   ELDEN_OUT_DIR       Output directory for payload.img and ram.img
#   ELDEN_CLANG         LLVM 20 clang binary for BootShim assembly
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
UNIXNU_DIR="${ELDEN_UNIXNU_DIR:?Set ELDEN_UNIXNU_DIR to your UniXNU checkout}"
STAGE="${ELDEN_STAGE_DIR:-${REPO_ROOT}/out/release-stage}"
IPSW_DIR="${ELDEN_IPSW_DIR:?Set ELDEN_IPSW_DIR to your local iPadOS 27.2.1 (24B156) inputs}"
FW_DIR="${ELDEN_FW_DIR:?Set ELDEN_FW_DIR to your verified TB322FC vendor firmware directory}"
UEFI_FD="${ELDEN_UEFI_FD:?Set ELDEN_UEFI_FD to your built SILICIUM_UEFI-release.fd}"
PLUGIN="${ELDEN_METAL_BUNDLE:?Set ELDEN_METAL_BUNDLE to your built NativeAdrenoMetal.bundle}"
CANDIDATE="${ELDEN_OUT_DIR:-${REPO_ROOT}/out/24b156-release}"
CLANG_BIN="${ELDEN_CLANG:-$(command -v clang)}"
DONOR="${IPSW_DIR}/decompressed/kernelcache.im4p.decompressed"

mkdir -p "$CANDIDATE" "$STAGE"

echo "=== 0. Verify vendor firmware & generate build-time Adreno 830 firmware header ==="
python3 "${REPO_ROOT}/tools/gen-firmware-headers.py" \
  --fw-dir "$FW_DIR" \
  --manifest "${REPO_ROOT}/manifests/firmware-hashes.json" \
  --out "${REPO_ROOT}/drivers/adreno830/EldenAdreno830MetalFirmware.h" \
  --check-vendor

if [ ! -f "$DONOR" ]; then
  echo "ERROR: missing decompressed donor kernelcache: $DONOR" >&2
  exit 1
fi
if [ ! -f "$UEFI_FD" ]; then
  echo "ERROR: missing UEFI firmware image: $UEFI_FD" >&2
  exit 1
fi

export UNIXNU_OUT="${STAGE}/out"
export UNIXNU_ELDEN_AES_DONOR="$DONOR"
export XNU_KERNEL_CONFIG=RELEASE
export PYTHONDONTWRITEBYTECODE=1

echo "=== 1. Configure & build stripped RELEASE_ARM64_BCM2837 XNU + drivers ==="
echo "  Board patches: ${REPO_ROOT}/xnu-patches/arm64e-console-series (+ release/0001..0002)"
echo "  Defconfig:     ${REPO_ROOT}/configs/elden-ufs_ipados27_display_defconfig"
echo "  NOTE: Set CONFIG_XNU_OWNER_DATA_VOLUME_UUID in your staged defconfig to your own UFS Data UUID."

if [ "${DRY_RUN:-0}" = "1" ]; then
  echo "DRY_RUN=1: preflight complete."
  exit 0
fi

# Clean offline RELEASE unixnu.toml (zero debug/-v/serial/pass-trace boot-args; includes Reboot to Fastboot)
cp -f "${REPO_ROOT}/configs/unixnu.toml.release.example" "${CANDIDATE}/unixnu.toml"

BOOT_LIMIT=100663296
echo "Target boot_a limit: ${BOOT_LIMIT} bytes (96 MiB)."
echo "Run UniXNU defconfig -> build kernel -> prelink (with com.apple.filesystems.lifs) -> pack -> build_phase2_image.py."
echo "See docs/BUILD-GUIDE.md for the complete end-to-end command sequence."

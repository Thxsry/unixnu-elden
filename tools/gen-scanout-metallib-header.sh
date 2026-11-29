#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile gpu-metal/adreno-metal/shaders/scanout_scale.metal -> .air -> .metallib
# -> ScanoutScaleMetallib.h exporting kScanoutScaleMetallib[] (matching GpuScanoutPresenter.h:22,271).
#
# Output header is git-ignored and generated locally at build time; never commit it.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
METAL_SRC="${1:-$REPO_ROOT/gpu-metal/adreno-metal/shaders/scanout_scale.metal}"
OUT_HDR="${2:-$REPO_ROOT/gpu-metal/adreno-metal/ScanoutScaleMetallib.h}"
IOS_MIN="${ELDEN_METAL_IOS_MIN:-26.0}"

if [[ ! -f "$METAL_SRC" ]]; then
  echo "ERROR: Metal shader source not found: $METAL_SRC" >&2
  exit 1
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/elden-scanout-metallib.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

AIR_OUT="$TMP_DIR/scanout_scale.air"
METALLIB_OUT="$TMP_DIR/scanout_scale.metallib"

xcrun -sdk iphoneos metal \
  -mios-version-min="$IOS_MIN" \
  -O2 \
  -c "$METAL_SRC" \
  -o "$AIR_OUT"

xcrun -sdk iphoneos metallib "$AIR_OUT" -o "$METALLIB_OUT"

mkdir -p "$(dirname "$OUT_HDR")"

python3 - "$METALLIB_OUT" "$OUT_HDR" "$IOS_MIN" <<'PY'
import sys
from pathlib import Path

metallib = Path(sys.argv[1]).read_bytes()
out_hdr = Path(sys.argv[2])
ios_min = sys.argv[3]

if len(metallib) < 16 or metallib[:4] != b'MTLB':
    raise SystemExit(f'Invalid metallib output ({len(metallib)} bytes, magic={metallib[:4]!r})')

lines = [
    f'// Auto-generated from shaders/scanout_scale.metal (ios{ios_min})',
    '// Generated locally at build time via tools/gen-scanout-metallib-header.sh; do NOT commit.',
    '#pragma once',
    '#include <stddef.h>',
    '#include <stdint.h>',
    f'static const uint8_t kScanoutScaleMetallib[{len(metallib)}] = {{',
]
for i in range(0, len(metallib), 16):
    chunk = ', '.join(f'0x{b:02x}' for b in metallib[i:i + 16])
    lines.append(f'    {chunk},')
lines.append('};')
out_hdr.write_text('\n'.join(lines) + '\n', encoding='utf-8')
print(f'Generated {out_hdr} ({len(metallib)} bytes, MTLB magic verified)')
PY

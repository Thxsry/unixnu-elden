#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Helper to stage and SHA-256 verify TB322FC vendor firmware from the user's own device.

This tool NEVER distributes proprietary firmware. It either:
  1. Verifies & stages firmware already dumped locally (`--dump-dir <dir>`), OR
  2. Pulls required read-only files from the user's own TB322FC tablet over `adb`
     (`--adb`, opt-in only) and verifies every SHA-256 digest against
     `manifests/firmware-hashes.json`.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_MANIFEST = REPO_ROOT / 'manifests/firmware-hashes.json'


def sha256_file(path: Path) -> tuple[int, str]:
    h = hashlib.sha256()
    total = 0
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
            total += len(chunk)
    return total, h.hexdigest()


def collect_expected(manifest: dict) -> list[tuple[str, str, int, str, str]]:
    items: list[tuple[str, str, int, str, str]] = []
    for name, meta in manifest['adreno830_gpu'].items():
        items.append(('adreno830_gpu', name, int(meta['bytes']), meta['sha256'], meta['device_path']))
    for key, meta in manifest['vendor_blobs'].items():
        fname = meta.get('filename_hint', key)
        items.append((meta['subsystem'], fname, int(meta['bytes']), meta['sha256'], meta['device_path']))
    return items


def find_in_dump(dump_dir: Path, filename: str) -> Path | None:
    direct = dump_dir / filename
    if direct.is_file():
        return direct
    for cand in dump_dir.rglob(filename):
        if cand.is_file():
            return cand
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--manifest', type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument('--dump-dir', type=Path, help='Local directory containing extracted TB322FC /vendor/firmware dump')
    ap.add_argument('--out-dir', type=Path, default=Path(os.environ.get('ELDEN_FW_DIR', './local-inputs/firmware')),
                    help='Staging output directory (ignored by git)')
    ap.add_argument('--adb', action='store_true', help='Pull /vendor/firmware files read-only via adb from connected TB322FC')
    ap.add_argument('--print-commands', action='store_true', help='Print manual adb extraction commands without running them')
    args = ap.parse_args()

    manifest = json.loads(args.manifest.read_text(encoding='utf-8'))
    expected = collect_expected(manifest)

    if args.print_commands or (not args.dump_dir and not args.adb):
        print('# Required TB322FC vendor firmware files (read-only extraction from your own device):')
        print(f'mkdir -p "{args.out_dir}"')
        for sub, fname, size, sha, dev_path in expected:
            if dev_path.startswith('/vendor/firmware/'):
                print(f'adb pull "{dev_path}" "{args.out_dir}/{fname}"  # {sub}, {size:,} B, sha256={sha[:16]}...')
            elif fname == 'PmicDxeLA.efi':
                print(f'# [{sub}] {fname} ({size:,} B, sha256={sha[:16]}...): {dev_path}')
                print('#   Dump stock uefi_a (read-only) from your own TB322FC and extract the PmicDxeLA PE32 image')
                print('#   from its Firmware Volume (FV) using UEFITool or uefi-firmware-parser, then copy to:')
                print(f'#   "{args.out_dir}/{fname}" (and during EDK2 build: Platforms/PakalaPkg/Device/lenovo-y700g4/PatchedBinaries/{fname})')
            else:
                print(f'# [{sub}] {fname} ({size:,} B, sha256={sha[:16]}...): {dev_path}')
        print('\n# Then verify all staged files:')
        print(f'python3 tools/extract-vendor-fw.py --dump-dir "{args.out_dir}" --out-dir "{args.out_dir}"')
        print(f'python3 tools/gen-firmware-headers.py --fw-dir "{args.out_dir}" --out drivers/adreno830/EldenAdreno830MetalFirmware.h')
        return 0

    args.out_dir.mkdir(parents=True, exist_ok=True)
    ok = 0
    missing = 0
    bad = 0

    for sub, fname, exp_size, exp_sha, dev_path in expected:
        dst = args.out_dir / fname
        if args.adb and dev_path.startswith('/vendor/firmware/'):
            subprocess.run(['adb', 'pull', dev_path, str(dst)], check=False)
        elif args.dump_dir:
            src = find_in_dump(args.dump_dir, fname)
            if src and src.resolve() != dst.resolve():
                shutil.copy2(src, dst)

        if not dst.is_file():
            print(f'MISSING [{sub:13s}] {fname:28s} (expected {exp_size:>9,} B from {dev_path})')
            missing += 1
            continue

        got_size, got_sha = sha256_file(dst)
        if got_size != exp_size or got_sha != exp_sha:
            print(
                f'MISMATCH [{sub:12s}] {fname:28s} '
                f'size={got_size} (exp {exp_size}) sha256={got_sha[:16]}... (exp {exp_sha[:16]}...)'
            )
            bad += 1
        else:
            print(f'OK      [{sub:13s}] {fname:28s} {got_size:>9,} B  sha256={got_sha[:16]}...')
            ok += 1

    print(f'\nSummary: {ok} verified, {missing} missing, {bad} mismatched (total {len(expected)}).')
    if bad > 0:
        return 2
    if missing > 0:
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

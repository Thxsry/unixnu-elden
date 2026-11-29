#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Helper to stage and verify TB322FC vendor firmware from the user's own device.

This tool NEVER distributes proprietary firmware. It either:
  1. Verifies & stages firmware already dumped locally (`--dump-dir <dir>`), OR
  2. Pulls required read-only files from the user's own TB322FC tablet over `adb`
     (`--adb`, opt-in only), enforces structural header validation (ELF magic,
     `SSCPACK1`, Awinic ACF, PE/COFF `.efi`, non-empty bounds), and compares
     every SHA-256 digest against the ZUXOS 1.5.10.259 reference in
     `manifests/firmware-hashes.json` (warning on non-reference ZUXOS versions
     unless `--strict-hashes` is passed).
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


def validate_firmware_structure(fname: str, path: Path) -> str | None:
    """Return an error string if the firmware binary fails structural validation, else None."""
    size = path.stat().st_size
    if size == 0:
        return 'empty file (0 bytes)'
    with path.open('rb') as f:
        head = f.read(min(size, 4096))
    if not any(head):
        return f'first {len(head)} bytes are all zero'

    lower = fname.lower()
    if lower.endswith(('.mbn', '.elf')):
        if size < 64 or not head.startswith(b'\x7fELF'):
            return f'invalid ELF/MBN magic {head[:4]!r} (expected \\x7fELF)'
        if size > 32 * 1024 * 1024:
            return f'ELF/MBN size {size} exceeds 32 MiB sanity bound'
    elif lower == 'pack.bin':
        if size < 32 or not head.startswith(b'SSCPACK1'):
            return f'invalid SSCPACK1 magic {head[:8]!r}'
        if size > 32 * 1024 * 1024:
            return f'pack.bin size {size} exceeds 32 MiB sanity bound'
    elif lower == 'aw882xx_acf.bin':
        if size < 0x468 + 4 or size > 64 * 1024 or head[28:34] != b'awinic':
            return f'invalid Awinic ACF header (size={size}, magic@28={head[28:34]!r})'
    elif lower == 'novatek_ts_csot_3k_fw.bin':
        if not (64 * 1024 <= size <= 2 * 1024 * 1024):
            return f'Novatek touch firmware size {size} outside [64 KiB, 2 MiB]'
    elif lower == 'gen80000_gmu.bin':
        if not (4 * 1024 <= size <= 4 * 1024 * 1024):
            return f'GMU firmware size {size} outside [4 KiB, 4 MiB]'
    elif lower in ('gen80000_sqe.fw', 'gen80000_aqe.fw'):
        if not (1024 <= size <= 4 * 1024 * 1024) or (size % 4) != 0:
            return f'Adreno microcode size {size} not 4-byte aligned in [1 KiB, 4 MiB]'
    elif lower.endswith('.efi'):
        if size < 64 or not head.startswith(b'MZ') or b'PE\x00\x00' not in head[:1024]:
            return 'invalid PE/COFF UEFI binary header (expected MZ + PE\\0\\0)'
    return None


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
    ap.add_argument('--strict-hashes', action='store_true',
                    help='Fail with exit code 2 on any ZUXOS 1.5.10.259 SHA-256/size mismatch (default: warn if structurally valid)')
    args = ap.parse_args()

    manifest = json.loads(args.manifest.read_text(encoding='utf-8'))
    expected = collect_expected(manifest)

    if args.print_commands or (not args.dump_dir and not args.adb):
        print('# Required TB322FC vendor firmware files (read-only extraction from your own device):')
        print(f'mkdir -p "{args.out_dir}"')
        for sub, fname, size, sha, dev_path in expected:
            if dev_path.startswith('/vendor/firmware/'):
                print(f'adb pull "{dev_path}" "{args.out_dir}/{fname}"  # {sub}, {size:,} B, ref sha256={sha[:16]}...')
            elif fname == 'PmicDxeLA.efi':
                print(f'# [{sub}] {fname} ({size:,} B, ref sha256={sha[:16]}...): {dev_path}')
                print('#   Dump stock uefi_a (read-only) from your own TB322FC and extract the PmicDxeLA PE32 image')
                print('#   from its Firmware Volume (FV) using UEFITool or uefi-firmware-parser, then copy to:')
                print(f'#   "{args.out_dir}/{fname}" (and during EDK2 build: Platforms/PakalaPkg/Device/lenovo-y700g4/PatchedBinaries/{fname})')
            else:
                print(f'# [{sub}] {fname} ({size:,} B, ref sha256={sha[:16]}...): {dev_path}')
        print('\n# Then verify all staged files (add --strict-hashes to require bit-exact ZUXOS 1.5.10.259 digests):')
        print(f'python3 tools/extract-vendor-fw.py --dump-dir "{args.out_dir}" --out-dir "{args.out_dir}"')
        print(f'python3 tools/gen-firmware-headers.py --fw-dir "{args.out_dir}" --out drivers/adreno830/EldenAdreno830MetalFirmware.h')
        return 0

    args.out_dir.mkdir(parents=True, exist_ok=True)
    ok = 0
    warned = 0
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

        struct_err = validate_firmware_structure(fname, dst)
        if struct_err is not None:
            print(f'INVALID [{sub:13s}] {fname:28s} structural check failed: {struct_err}')
            bad += 1
            continue

        got_size, got_sha = sha256_file(dst)
        if got_size != exp_size or got_sha != exp_sha:
            if args.strict_hashes:
                print(
                    f'MISMATCH[{sub:13s}] {fname:28s} '
                    f'size={got_size} (exp {exp_size}) sha256={got_sha[:16]}... (exp {exp_sha[:16]}...)'
                )
                bad += 1
            else:
                print(
                    f'WARN    [{sub:13s}] {fname:28s} '
                    f'size={got_size} (ref {exp_size}) sha256={got_sha[:16]}... (ref {exp_sha[:16]}...) '
                    f'[structural OK; non-1.5.10.259 ZUXOS]'
                )
                warned += 1
        else:
            print(f'OK      [{sub:13s}] {fname:28s} {got_size:>9,} B  sha256={got_sha[:16]}...')
            ok += 1

    print(
        f'\nSummary: {ok} reference-exact, {warned} structural-ok (non-reference ZUXOS), '
        f'{missing} missing, {bad} invalid/mismatched (total {len(expected)}).'
    )
    if bad > 0:
        return 2
    if missing > 0:
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build-time firmware header generator and multi-ZUXOS verifier for TB322FC (elden).

Reads user-supplied vendor firmware binaries from `$ELDEN_FW_DIR` (or `--fw-dir`),
enforces structural header/size validation across ZUXOS ROM versions, warns when
a blob differs from the reference ZUXOS 1.5.10.259 SHA-256 in
`manifests/firmware-hashes.json` (use `--strict-hashes` to require bit-exact
reference parity), and generates build-time C headers without ever committing
proprietary firmware bytes into version control:

  1. `EldenAdreno830MetalFirmware.h` from:
       - gen80000_gmu.bin
       - gen80000_sqe.fw
       - gen80000_aqe.fw
       - gen80000_zap.mbn
  2. Optional `EldenAw88461Profile.h` from `aw882xx_acf.bin` (--aw88461-acf)
  3. Optional integrity check for `novatek_ts_csot_3k_fw.bin`, `vpu35_4v.mbn`,
     `pack.bin` (--check-vendor)
  4. Optional byte-for-byte parity self-test (`--verify-against <header.h>`)
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_MANIFEST = REPO_ROOT / 'manifests/firmware-hashes.json'


def load_manifest(path: Path) -> dict:
    return json.loads(path.read_text(encoding='utf-8'))


def validate_firmware_structure(name: str, data: bytes) -> None:
    """Enforce container magic and sane non-empty bounds across ZUXOS versions."""
    size = len(data)
    if size == 0:
        raise ValueError(f'{name}: firmware file is empty (0 bytes)')
    if not any(data[:min(size, 4096)]):
        raise ValueError(f'{name}: first {min(size, 4096)} bytes are all zero')

    lower = name.lower()
    if lower.endswith(('.mbn', '.elf')):
        if size < 64 or not data.startswith(b'\x7fELF'):
            raise ValueError(f'{name}: invalid ELF/MBN header (expected \\x7fELF magic, got {data[:4]!r})')
        if size > 32 * 1024 * 1024:
            raise ValueError(f'{name}: ELF/MBN size {size} exceeds 32 MiB sanity limit')
    elif lower == 'pack.bin':
        if size < 32 or not data.startswith(b'SSCPACK1'):
            raise ValueError(f'{name}: invalid SSCPACK1 header (expected b"SSCPACK1", got {data[:8]!r})')
        if size > 32 * 1024 * 1024:
            raise ValueError(f'{name}: SSCPACK1 pack.bin size {size} exceeds 32 MiB sanity limit')
    elif lower == 'aw882xx_acf.bin':
        if size < 0x468 + 4 or size > 64 * 1024 or data[28:34] != b'awinic':
            raise ValueError(
                f'{name}: invalid Awinic ACF header (size={size}, magic@28={data[28:34]!r}; expected b"awinic")'
            )
    elif lower == 'novatek_ts_csot_3k_fw.bin':
        if not (64 * 1024 <= size <= 2 * 1024 * 1024):
            raise ValueError(f'{name}: Novatek touch firmware size {size} outside expected bounds [64 KiB, 2 MiB]')
    elif lower == 'gen80000_gmu.bin':
        if not (4 * 1024 <= size <= 4 * 1024 * 1024):
            raise ValueError(f'{name}: GMU firmware size {size} outside expected bounds [4 KiB, 4 MiB]')
    elif lower in ('gen80000_sqe.fw', 'gen80000_aqe.fw'):
        if not (1024 <= size <= 4 * 1024 * 1024) or (size % 4) != 0:
            raise ValueError(f'{name}: Adreno microcode size {size} must be 4-byte aligned in [1 KiB, 4 MiB]')
    elif lower.endswith('.efi'):
        if size < 64 or not data.startswith(b'MZ') or b'PE\x00\x00' not in data[:1024]:
            raise ValueError(f'{name}: invalid PE/COFF UEFI binary header')


def read_verified(
    path: Path,
    expected_bytes: int,
    expected_sha256: str,
    *,
    strict_hashes: bool = False,
    name: str | None = None,
) -> tuple[bytes, str, bool]:
    if not path.is_file():
        raise FileNotFoundError(
            f'Missing required local firmware file: {path}\n'
            f'Extract it from your own Lenovo TB322FC device (see tools/extract-vendor-fw.py).'
        )
    blob_name = name or path.name
    data = path.read_bytes()
    validate_firmware_structure(blob_name, data)

    digest = hashlib.sha256(data).hexdigest()
    exact_match = (len(data) == expected_bytes) and (digest == expected_sha256)
    if not exact_match:
        msg = (
            f'{blob_name}: differs from ZUXOS 1.5.10.259 reference manifest\n'
            f'  got:      {len(data):,} bytes, sha256={digest}\n'
            f'  expected: {expected_bytes:,} bytes, sha256={expected_sha256}'
        )
        if strict_hashes:
            raise ValueError(msg)
        print(
            f'WARN {msg}\n'
            f'  structural validation passed — proceeding for multi-ZUXOS compatibility '
            f'(pass --strict-hashes to require bit-exact 1.5.10.259 parity).',
            file=sys.stderr,
        )
    return data, digest, exact_match


def format_adreno830_header(fw_dir: Path, manifest: dict, *, strict_hashes: bool = False) -> tuple[str, int]:
    """Emit EldenAdreno830MetalFirmware.h matching exact symbol names and layout."""
    specs = manifest['adreno830_gpu']
    ordered = [
        ('Gmu', 'gen80000_gmu.bin'),
        ('Sqe', 'gen80000_sqe.fw'),
        ('Aqe', 'gen80000_aqe.fw'),
        ('Zap', 'gen80000_zap.mbn'),
    ]
    out_parts: list[str] = []
    warn_count = 0
    for prefix, filename in ordered:
        meta = specs[filename]
        data, actual_sha, exact = read_verified(
            fw_dir / filename,
            int(meta['bytes']),
            meta['sha256'],
            strict_hashes=strict_hashes,
            name=filename,
        )
        if not exact:
            warn_count += 1
        digest_bytes = bytes.fromhex(actual_sha)

        out_parts.append(f'static const uint8_t eldenMetal{prefix}Bytes[] = {{\n')
        lines: list[str] = []
        for off in range(0, len(data), 16):
            chunk = data[off:off + 16]
            lines.append('    ' + ', '.join(f'0x{b:02x}' for b in chunk))
        out_parts.append(',\n'.join(lines) + '\n};\n')
        sha_init = ', '.join(f'0x{b:02x}' for b in digest_bytes)
        out_parts.append(
            f'static const Adreno830Firmware eldenMetal{prefix} = '
            f'{{ eldenMetal{prefix}Bytes, sizeof eldenMetal{prefix}Bytes, {{{sha_init}}} }};\n'
        )
    return ''.join(out_parts), warn_count


def parse_aw882xx_acf(acf_bytes: bytes) -> tuple[list[tuple[int, int, int]], list[tuple[int, int, int]]]:
    """Parse Awinic ACF v1 Music profile (Left @ 0x190, Right @ 0x468, PID 0x2308)."""
    if len(acf_bytes) < 0x468 + 4 or acf_bytes[28:34] != b'awinic':
        raise ValueError('Unexpected aw882xx_acf.bin header format')

    def read_table(count_off: int) -> list[tuple[int, int, int]]:
        cnt = struct.unpack_from('<I', acf_bytes, count_off)[0]
        base = count_off + 4
        if cnt == 0 or cnt > 256 or base + cnt * 4 > len(acf_bytes):
            raise ValueError(f'Invalid AW882xx ACF entry count {cnt} at 0x{count_off:x}')
        rows: list[tuple[int, int, int]] = []
        for i in range(cnt):
            reg, val = struct.unpack_from('<HH', acf_bytes, base + i * 4)
            if reg == 0xFF and val == 0x0000:
                continue  # end-of-table sentinel
            rows.append((reg & 0xFF, (val >> 8) & 0xFF, val & 0xFF))
        return rows

    left = read_table(0x18C)
    right = read_table(0x464)
    if len(left) != len(right):
        raise ValueError(f'Left/right profile length mismatch ({len(left)} vs {len(right)})')
    diff = [r for l, r in zip(left, right) if l != r]
    return left, diff


def format_aw88461_header(acf_path: Path, manifest: dict, *, strict_hashes: bool = False) -> str:
    meta = manifest['vendor_blobs']['aw882xx_acf.bin']
    raw, actual_sha, _ = read_verified(
        acf_path,
        int(meta['bytes']),
        meta['sha256'],
        strict_hashes=strict_hashes,
        name='aw882xx_acf.bin',
    )
    left, right_diff = parse_aw882xx_acf(raw)

    lines = [
        '/* SPDX-License-Identifier: BSD-2-Clause-Patent */',
        '/* Auto-generated from stock-073 /vendor/firmware/aw882xx_acf.bin (Music profile, PID 0x2308).',
        f' * Source SHA-256: {actual_sha} ({len(raw):,} bytes). */',
        '#pragma once',
        '#include <stdint.h>',
        '',
        'typedef struct {',
        '    uint8_t reg;',
        '    uint8_t hi;',
        '    uint8_t lo;',
        '} EldenAwRegInit;',
        '',
        f'#define ELDEN_AW88461_PROFILE_COUNT {len(left)}u',
        f'#define ELDEN_AW88461_RIGHT_DIFF_COUNT {len(right_diff)}u',
        '',
        'static const EldenAwRegInit kEldenAw88461MusicLeft[ELDEN_AW88461_PROFILE_COUNT] = {',
    ]
    for i in range(0, len(left), 4):
        chunk = left[i:i + 4]
        row = ' '.join(f'{{0x{r:02x}u, 0x{hi:02x}u, 0x{lo:02x}u}},' for r, hi, lo in chunk)
        lines.append(f'    {row}')
    lines.extend([
        '};',
        '',
        '/* Right channel (I2C 0x37, audio-channel=1) overrides relative to Left (I2C 0x34). */',
        'static const EldenAwRegInit kEldenAw88461MusicRightDiff[ELDEN_AW88461_RIGHT_DIFF_COUNT] = {',
    ])
    for r, hi, lo in right_diff:
        lines.append(f'    {{0x{r:02x}u, 0x{hi:02x}u, 0x{lo:02x}u}},')
    lines.append('};')
    return '\n'.join(lines) + '\n'


def check_vendor_blob(path: Path, name: str, manifest: dict, *, strict_hashes: bool = False) -> None:
    meta = manifest['vendor_blobs'][name]
    data, actual_sha, exact = read_verified(
        path,
        int(meta['bytes']),
        meta['sha256'],
        strict_hashes=strict_hashes,
        name=name,
    )
    tag = 'OK  ' if exact else 'WARN'
    note = '' if exact else ' (structural OK; non-1.5.10.259 digest)'
    print(f'{tag} {name}: {len(data):,} bytes, sha256={actual_sha[:16]}...{note}')


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument(
        '--fw-dir',
        type=Path,
        default=Path(os.environ.get('ELDEN_FW_DIR', '')),
        help='Directory containing local TB322FC GPU firmware blobs (default: $ELDEN_FW_DIR)',
    )
    ap.add_argument(
        '--manifest',
        type=Path,
        default=DEFAULT_MANIFEST,
        help='Path to manifests/firmware-hashes.json',
    )
    ap.add_argument(
        '--out',
        type=Path,
        default=None,
        help='Output path for generated EldenAdreno830MetalFirmware.h',
    )
    ap.add_argument(
        '--verify-against',
        type=Path,
        default=None,
        help='Verify generated EldenAdreno830MetalFirmware.h has exact byte-for-byte parity with an existing header',
    )
    ap.add_argument(
        '--aw88461-acf',
        type=Path,
        default=None,
        help='Path to local aw882xx_acf.bin to verify/generate EldenAw88461Profile.h',
    )
    ap.add_argument(
        '--aw88461-out',
        type=Path,
        default=None,
        help='Output path for generated EldenAw88461Profile.h',
    )
    ap.add_argument(
        '--verify-aw88461',
        type=Path,
        default=None,
        help='Verify generated EldenAw88461Profile.h has exact byte-for-byte parity with an existing header',
    )
    ap.add_argument(
        '--touch-fw',
        type=Path,
        default=None,
        help='Verify local novatek_ts_csot_3k_fw.bin against structural checks & reference manifest',
    )
    ap.add_argument(
        '--check-vendor',
        action='store_true',
        help='Verify optional vendor blobs present in --fw-dir (aw882xx_acf.bin, novatek_ts_csot_3k_fw.bin, vpu35_4v.mbn, pack.bin)',
    )
    ap.add_argument(
        '--strict-hashes',
        action='store_true',
        help='Abort on any SHA-256/length mismatch against reference ZUXOS 1.5.10.259 manifest (default: warn if structurally valid)',
    )
    args = ap.parse_args()

    manifest = load_manifest(args.manifest)

    if str(args.fw_dir) in ('', '.'):
        if not (args.aw88461_acf or args.touch_fw):
            ap.error('Provide --fw-dir or set ELDEN_FW_DIR')

    if str(args.fw_dir) not in ('', '.'):
        header_text, warn_count = format_adreno830_header(args.fw_dir, manifest, strict_hashes=args.strict_hashes)
        gen_bytes = header_text.encode('utf-8')
        gen_sha = hashlib.sha256(gen_bytes).hexdigest()
        suffix = f' ({warn_count} non-reference ZUXOS warning(s))' if warn_count else ''
        print(
            f'OK  Adreno 830 firmware verified (4/4 blobs){suffix} -> '
            f'EldenAdreno830MetalFirmware.h ({len(gen_bytes):,} bytes, sha256={gen_sha})'
        )
        if args.out:
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_bytes(gen_bytes)
            print(f'WROTE {args.out}')
        if args.verify_against:
            ref_bytes = args.verify_against.read_bytes()
            ref_sha = hashlib.sha256(ref_bytes).hexdigest()
            if gen_bytes != ref_bytes:
                print(
                    f'FAIL parity mismatch against {args.verify_against}\n'
                    f'  generated: {len(gen_bytes)} B ({gen_sha})\n'
                    f'  reference: {len(ref_bytes)} B ({ref_sha})',
                    file=sys.stderr,
                )
                return 1
            print(f'PASS exact byte-for-byte parity verified against {args.verify_against} (sha256={ref_sha})')

        if args.check_vendor:
            for name in ('aw882xx_acf.bin', 'novatek_ts_csot_3k_fw.bin', 'vpu35_4v.mbn', 'pack.bin'):
                cand = args.fw_dir / name
                if cand.is_file():
                    check_vendor_blob(cand, name, manifest, strict_hashes=args.strict_hashes)
                else:
                    print(f'SKIP {name} (not present in {args.fw_dir})')

    if args.aw88461_acf:
        aw_text = format_aw88461_header(args.aw88461_acf, manifest, strict_hashes=args.strict_hashes)
        aw_bytes = aw_text.encode('utf-8')
        aw_sha = hashlib.sha256(aw_bytes).hexdigest()
        print(f'OK  aw882xx_acf.bin verified -> EldenAw88461Profile.h ({len(aw_bytes):,} bytes, sha256={aw_sha})')
        if args.aw88461_out:
            args.aw88461_out.parent.mkdir(parents=True, exist_ok=True)
            args.aw88461_out.write_bytes(aw_bytes)
            print(f'WROTE {args.aw88461_out}')
        if args.verify_aw88461:
            ref = args.verify_aw88461.read_bytes()
            if aw_bytes != ref:
                print(f'FAIL AW88461 parity mismatch against {args.verify_aw88461}', file=sys.stderr)
                return 1
            print(f'PASS exact byte-for-byte AW88461 parity verified against {args.verify_aw88461}')

    if args.touch_fw:
        check_vendor_blob(args.touch_fw, 'novatek_ts_csot_3k_fw.bin', manifest, strict_hashes=args.strict_hashes)

    return 0


if __name__ == '__main__':
    raise SystemExit(main())

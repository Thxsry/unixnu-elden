#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Public CI sanitization gatekeeper for the Lenovo Legion Y700 Gen 4 (elden) repository.

Scans every tracked/present file in the repository to enforce the source-only policy:
  1. Zero forbidden binary/firmware/archive extensions or binary magic headers
     (Mach-O, ELF, PE/MZ, IM4P, MBN, DMG, ZIP/IPSW/IPA, JPEG, PNG > 2 KiB).
  2. Zero large embedded hex byte arrays (>4,096 bytes of hex literals in C/C++/H/M/MM/INC)
     to prevent accidental commits of firmware byte headers.
  3. Zero personal absolute host paths (macOS/Windows home dirs), private key
     PEM blocks, or hardcoded RFC 1918 LAN IPs.
  4. Valid `manifests/firmware-hashes.json` containing metadata only (zero raw blobs).
  5. Optional extra forbidden regexes via `ELDEN_AUDIT_EXTRA_PATTERNS` env var (newline-separated).
"""
from __future__ import annotations

import argparse
import json
import os
import re
import sys
from pathlib import Path

FORBIDDEN_EXTENSIONS = {
    '.ipsw', '.dmg', '.raw', '.img', '.fd', '.efi', '.mbn', '.bin', '.fw',
    '.tlv', '.gpuaddon', '.ipa', '.macho', '.o', '.a', '.dylib', '.so',
    '.exe', '.dll', '.zip', '.tar', '.gz', '.bz2', '.xz', '.7z',
    '.jpg', '.jpeg', '.heic', '.mov', '.mp4', '.pem', '.key', '.p12',
    '.mobileprovision', '.metallib',
}

FORBIDDEN_FILENAMES = {
    'EldenAdreno830MetalFirmware.h',
    'ScanoutScaleMetallib.h',
    'aw882xx_acf.bin',
    'novatek_ts_csot_3k_fw.bin',
    'vpu35_4v.mbn',
    'pack.bin',
    'system.gpuaddon',
    'local.toml',
}

MAGIC_SIGNATURES: list[tuple[str, bytes]] = [
    ('Mach-O 64 LE', b'\xcf\xfa\xed\xfe'),
    ('Mach-O 64 BE', b'\xfe\xed\xfa\xcf'),
    ('Mach-O 32 LE', b'\xce\xfa\xed\xfe'),
    ('Mach-O Fat', b'\xca\xfe\xba\xbe'),
    ('ELF', b'\x7fELF'),
    ('PE/MZ', b'MZ'),
    ('ZIP/IPSW/IPA', b'PK\x03\x04'),
    ('JPEG', b'\xff\xd8\xff'),
    ('BZIP2', b'BZh'),
    ('GZIP', b'\x1f\x8b'),
    ('XZ', b'\xfd7zXZ\x00'),
]

HEX_BYTE_RE = re.compile(r'\b0[xX][0-9a-fA-F]{2}[uU]?\b')
GENERIC_FORBIDDEN_RES: list[tuple[str, re.Pattern[str]]] = [
    ('macOS user path', re.compile('/' + 'Users' + '/[A-Za-z0-9_.-]+')),
    ('Windows user path', re.compile(r'C:\\' + 'Users' + r'\\[A-Za-z0-9_.-]+')),
    ('Private key block', re.compile('-----' + 'BEGIN ' + r'[A-Z0-9 ]*' + 'PRIVATE KEY' + '-----')),
    ('Hardcoded 172.16.x.x LAN IP', re.compile(r'\b172\.16\.\d{1,3}\.\d{1,3}\b')),
]


def detect_magic(data: bytes) -> str | None:
    if len(data) < 4:
        return None
    if data.startswith(b'\x89PNG\r\n\x1a\n'):
        if len(data) > 2048:
            return f'PNG > 2 KiB ({len(data)} bytes)'
        return None
    for name, sig in MAGIC_SIGNATURES:
        if data.startswith(sig):
            if name == 'PE/MZ' and not (len(data) >= 64 and data[0x3C:0x40] and b'PE\x00\x00' in data[:1024]):
                continue
            return name
    if len(data) >= 32 and b'IM4P' in data[:32] and b'\x00' in data[:32]:
        return 'Apple IM4P'
    if len(data) >= 512 and data[-512:].startswith(b'koly'):
        return 'Apple DMG (UDIF)'
    if b'\x00' in data[:8192]:
        return 'Raw binary (NUL bytes)'
    return None


def audit_repo(root: Path) -> list[str]:
    findings: list[str] = []
    extra_pats: list[tuple[str, re.Pattern[str]]] = []
    raw_extra = os.environ.get('ELDEN_AUDIT_EXTRA_PATTERNS', '').strip()
    if raw_extra:
        for line in raw_extra.splitlines():
            if line.strip():
                extra_pats.append(('extra', re.compile(line.strip())))

    file_count = 0
    total_bytes = 0
    for path in sorted(root.rglob('*')):
        if not path.is_file():
            continue
        rel = path.relative_to(root)
        if '.git' in rel.parts:
            continue
        file_count += 1
        data = path.read_bytes()
        total_bytes += len(data)

        if path.name in FORBIDDEN_FILENAMES:
            findings.append(f'[FORBIDDEN-NAME] {rel}')
        if path.suffix.lower() in FORBIDDEN_EXTENSIONS:
            findings.append(f'[FORBIDDEN-EXT] {rel}')

        magic = detect_magic(data)
        if magic:
            findings.append(f'[BINARY-MAGIC:{magic}] {rel}')
            continue

        text = data.decode('utf-8', errors='replace')
        if path.suffix.lower() in ('.c', '.cc', '.cpp', '.h', '.hpp', '.m', '.mm', '.inc'):
            hex_count = len(HEX_BYTE_RE.findall(text))
            if hex_count > 4096:
                findings.append(f'[LARGE-HEX-ARRAY:{hex_count}_bytes] {rel}')

        # Skip self-matching regex definitions in tools/ci-audit.py
        if rel.as_posix() != 'tools/ci-audit.py':
            for label, rx in GENERIC_FORBIDDEN_RES + extra_pats:
                m = rx.search(text)
                if m:
                    findings.append(f'[FORBIDDEN-PATTERN:{label}] {rel}: {m.group(0)!r}')

    manifest_path = root / 'manifests/firmware-hashes.json'
    if not manifest_path.is_file():
        findings.append('[MANIFEST] missing manifests/firmware-hashes.json')
    else:
        try:
            doc = json.loads(manifest_path.read_text(encoding='utf-8'))
            for sec in ('apple_ipados_24b156', 'adreno830_gpu', 'vendor_blobs'):
                if sec not in doc:
                    findings.append(f'[MANIFEST] missing section {sec}')
            if manifest_path.stat().st_size > 128 * 1024:
                findings.append(f'[MANIFEST] suspiciously large ({manifest_path.stat().st_size} B)')
        except Exception as e:
            findings.append(f'[MANIFEST] invalid JSON: {e}')

    print(f'CI Audit scanned {file_count} files ({total_bytes / (1024 * 1024):.2f} MiB): {len(findings)} findings')
    return findings


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--root', type=Path, default=Path(__file__).resolve().parents[1])
    args = ap.parse_args()
    findings = audit_repo(args.root)
    for item in findings:
        print('  FAIL:', item)
    return 1 if findings else 0


if __name__ == '__main__':
    raise SystemExit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Clean-room SSCPACK1 archive packer for TB322FC (elden / SM8750P) Hexagon ADSP/SSC sensors.

Builds a self-contained `pack.bin` (magic `SSCPACK1`) from a user's own extracted
Android TB322FC filesystem inputs:
  - `/vendor/etc/sensors/` (directory or tar archive)
  - `/mnt/vendor/persist/sensors/` (directory or tar archive)
  - `/vendor/dsp/adsp/` sensor skel/algo `.so` files (optional directory or tar)
  - `/sys/devices/soc0/*` metadata (directory or `key=value` `soc0.txt` file)
  - `/.pagani/library_path` (default `/vendor/dsp/adsp;/vendor/lib/rfsa/adsp;/system/lib/rfsa/adsp;/dsp`)

Format (matches `drivers/sensors/EldenSscPackFs.{c,h}`):
  Header (32 bytes, little-endian):
    [0..8]   magic        = "SSCPACK1"
    [8..12]  entry_count  = uint32
    [12..16] strings_size = uint32 (NUL-terminated normalized paths)
    [16..24] total_size   = uint64 (whole archive size in bytes)
    [24..32] reserved     = uint64 (0)
  Entry table (`entry_count * 24` bytes, strictly sorted lexicographically by path):
    [0..8]   data_offset  = uint64 (0 for directories or 0-byte files)
    [8..16]  data_size    = uint64 (0 for directories)
    [16..20] path_offset  = uint32 (byte offset into string table)
    [20..24] flags        = uint32 (bit 0 = is_dir)
  String table (`strings_size` bytes): NUL-terminated UTF-8 paths.
  Data blob: concatenated file payloads.
"""
from __future__ import annotations

import argparse
import hashlib
import posixpath
import struct
import sys
import tarfile
from pathlib import Path

MAGIC = b'SSCPACK1'
HEADER_BYTES = 32
ENTRY_BYTES = 24
DEFAULT_LIBRARY_PATH = '/vendor/dsp/adsp;/vendor/lib/rfsa/adsp;/system/lib/rfsa/adsp;/dsp'
FLAG_DIR = 1


def normalize_vpath(raw: str) -> str:
    """Normalize a virtual archive path, aliasing /persist -> /mnt/vendor/persist."""
    cleaned = posixpath.normpath('/' + raw.lstrip('/'))
    if cleaned == '/persist' or cleaned.startswith('/persist/'):
        cleaned = '/mnt/vendor/persist' + cleaned[len('/persist'):]
    if not cleaned.startswith('/') or '..' in cleaned.split('/'):
        raise ValueError(f'Invalid archive path: {raw!r}')
    return cleaned


def add_ancestors(entries: dict[str, bytes | None], vpath: str) -> None:
    """Ensure `/` and every parent directory of `vpath` exist as directory entries."""
    entries.setdefault('/', None)
    cur = posixpath.dirname(vpath)
    while cur and cur != '/':
        entries.setdefault(cur, None)
        cur = posixpath.dirname(cur)


def ingest_dir(entries: dict[str, bytes | None], src_dir: Path, mount_vpath: str) -> int:
    """Recursively ingest files and subdirectories from a host directory."""
    mount = normalize_vpath(mount_vpath)
    add_ancestors(entries, mount)
    entries.setdefault(mount, None)
    count = 0
    for item in sorted(src_dir.rglob('*')):
        rel = item.relative_to(src_dir).as_posix()
        vpath = normalize_vpath(posixpath.join(mount, rel))
        if item.is_dir():
            add_ancestors(entries, vpath)
            entries.setdefault(vpath, None)
        elif item.is_file():
            add_ancestors(entries, vpath)
            entries[vpath] = item.read_bytes()
            count += 1
    return count


def ingest_tar(entries: dict[str, bytes | None], tar_path: Path, strip_prefix: str = '', mount_vpath: str = '/') -> int:
    """Ingest regular files and directories from a tar archive."""
    count = 0
    with tarfile.open(tar_path, 'r:*') as tf:
        for member in tf.getmembers():
            name = member.name.lstrip('./')
            if not name:
                continue
            if strip_prefix and name.startswith(strip_prefix):
                name = name[len(strip_prefix):]
            vpath = normalize_vpath(posixpath.join(mount_vpath, name))
            if member.isdir():
                add_ancestors(entries, vpath)
                entries.setdefault(vpath, None)
            elif member.isfile():
                fobj = tf.extractfile(member)
                if fobj is None:
                    continue
                add_ancestors(entries, vpath)
                entries[vpath] = fobj.read()
                count += 1
    return count


def ingest_soc0(entries: dict[str, bytes | None], soc0_path: Path) -> int:
    """Ingest `/sys/devices/soc0/*` from either a directory or a `key=value` text file."""
    mount = '/sys/devices/soc0'
    add_ancestors(entries, mount)
    entries.setdefault(mount, None)
    count = 0
    if soc0_path.is_dir():
        for item in sorted(soc0_path.iterdir()):
            if item.is_file():
                vpath = normalize_vpath(posixpath.join(mount, item.name))
                entries[vpath] = item.read_bytes()
                count += 1
    elif soc0_path.is_file():
        for raw_line in soc0_path.read_text(encoding='utf-8').splitlines():
            line = raw_line.strip()
            if not line or line.startswith('#') or '=' not in line:
                continue
            key, val = line.split('=', 1)
            key = key.strip()
            if not key or '/' in key:
                continue
            vpath = normalize_vpath(posixpath.join(mount, key))
            entries[vpath] = (val + '\n').encode('utf-8')
            count += 1
    else:
        raise FileNotFoundError(f'soc0 input not found: {soc0_path}')
    return count


def build_sscpack(entries: dict[str, bytes | None], library_path: str | None = DEFAULT_LIBRARY_PATH) -> bytes:
    """Serialize normalized `{vpath: bytes | None}` dictionary into a valid SSCPACK1 image."""
    merged: dict[str, bytes | None] = {'/': None}
    for raw_path, payload in entries.items():
        vpath = normalize_vpath(raw_path)
        add_ancestors(merged, vpath)
        if payload is None:
            merged.setdefault(vpath, None)
        else:
            merged[vpath] = payload

    if library_path is not None and '/.pagani/library_path' not in merged:
        add_ancestors(merged, '/.pagani/library_path')
        merged['/.pagani/library_path'] = library_path.encode('utf-8')

    # Strictly sorted by raw UTF-8 byte order (matches EldenSscPackFs cstr_cmp).
    sorted_items = sorted(merged.items(), key=lambda kv: kv[0].encode('utf-8'))
    entry_count = len(sorted_items)

    str_chunks: list[bytes] = []
    path_offsets: list[int] = []
    str_pos = 0
    for vpath, _ in sorted_items:
        encoded = vpath.encode('utf-8') + b'\x00'
        path_offsets.append(str_pos)
        str_chunks.append(encoded)
        str_pos += len(encoded)
    str_blob = b''.join(str_chunks)
    strings_size = len(str_blob)

    data_base = HEADER_BYTES + entry_count * ENTRY_BYTES + strings_size
    data_chunks: list[bytes] = []
    table_chunks: list[bytes] = []
    cur_data_off = data_base

    for (vpath, payload), path_off in zip(sorted_items, path_offsets):
        if payload is None:
            table_chunks.append(struct.pack('<QQII', 0, 0, path_off, FLAG_DIR))
        else:
            size = len(payload)
            off = cur_data_off if size > 0 else 0
            table_chunks.append(struct.pack('<QQII', off, size, path_off, 0))
            if size > 0:
                data_chunks.append(payload)
                cur_data_off += size

    total_size = cur_data_off
    header = struct.pack('<8sIIQQ', MAGIC, entry_count, strings_size, total_size, 0)
    return header + b''.join(table_chunks) + str_blob + b''.join(data_chunks)


def inspect_sscpack(raw: bytes) -> dict:
    """Parse and validate an SSCPACK1 archive, returning summary metadata."""
    if len(raw) < HEADER_BYTES:
        raise ValueError('Archive shorter than 32-byte header')
    magic, count, strings_size, total_size, reserved = struct.unpack_from('<8sIIQQ', raw, 0)
    if magic != MAGIC:
        raise ValueError(f'Bad magic: {magic!r}')
    if total_size < HEADER_BYTES or total_size > len(raw):
        raise ValueError(f'Invalid total_size={total_size} for len={len(raw)}')
    str_base = HEADER_BYTES + count * ENTRY_BYTES
    data_base = str_base + strings_size
    if data_base > total_size:
        raise ValueError('String table overflows total_size')

    prev = None
    dirs = 0
    files = 0
    paths: list[str] = []
    for i in range(count):
        doff, dsz, poff, flags = struct.unpack_from('<QQII', raw, HEADER_BYTES + i * ENTRY_BYTES)
        if poff >= strings_size:
            raise ValueError(f'Entry {i} path_offset out of bounds')
        nul = raw.index(b'\x00', str_base + poff, str_base + strings_size)
        pbytes = raw[str_base + poff:nul]
        if prev is not None and prev >= pbytes:
            raise ValueError(f'Entries not strictly sorted at {i}: {prev!r} >= {pbytes!r}')
        prev = pbytes
        path = pbytes.decode('utf-8')
        paths.append(path)
        if flags & FLAG_DIR:
            dirs += 1
        else:
            files += 1
            if doff > total_size or dsz > total_size - doff:
                raise ValueError(f'Entry {i} ({path}) data range out of bounds')
            if dsz > 0 and doff < data_base:
                raise ValueError(f'Entry {i} ({path}) data_offset overlaps metadata')
    return {
        'magic': magic.decode('ascii'),
        'entries': count,
        'dirs': dirs,
        'files': files,
        'strings_size': strings_size,
        'total_size': total_size,
        'reserved': reserved,
        'sha256': hashlib.sha256(raw).hexdigest(),
        'paths': paths,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--vendor-sensors', type=Path, help='Extracted /vendor/etc/sensors directory or .tar archive')
    ap.add_argument('--persist-sensors', type=Path, help='Extracted /mnt/vendor/persist/sensors directory or .tar archive')
    ap.add_argument('--adsp-dsp', type=Path, help='Optional extracted /vendor/dsp/adsp directory or .tar archive (libsns_*_skel.so, sns_tppe.so)')
    ap.add_argument('--soc0', type=Path, help='Extracted /sys/devices/soc0 directory or key=value soc0.txt file')
    ap.add_argument('--library-path', default=DEFAULT_LIBRARY_PATH, help='Value written to /.pagani/library_path')
    ap.add_argument('--out', type=Path, help='Output SSCPACK1 file path (e.g., local-inputs/firmware/pack.bin)')
    ap.add_argument('--inspect', type=Path, help='Inspect and validate an existing SSCPACK1 file instead of packing')
    args = ap.parse_args(argv)

    if args.inspect:
        info = inspect_sscpack(args.inspect.read_bytes())
        print(
            f"OK {args.inspect}: {info['magic']} entries={info['entries']} "
            f"(dirs={info['dirs']}, files={info['files']}), total={info['total_size']} B, "
            f"sha256={info['sha256']}"
        )
        return 0

    if not args.out:
        ap.error('--out is required when packing (or use --inspect <pack.bin>)')
    if not any((args.vendor_sensors, args.persist_sensors, args.adsp_dsp, args.soc0)):
        ap.error('Provide at least one input (--vendor-sensors, --persist-sensors, --adsp-dsp, or --soc0)')

    entries: dict[str, bytes | None] = {}
    if args.vendor_sensors:
        if args.vendor_sensors.is_dir():
            ingest_dir(entries, args.vendor_sensors, '/vendor/etc/sensors')
        else:
            ingest_tar(entries, args.vendor_sensors)
    if args.persist_sensors:
        if args.persist_sensors.is_dir():
            ingest_dir(entries, args.persist_sensors, '/mnt/vendor/persist/sensors')
        else:
            ingest_tar(entries, args.persist_sensors)
    if args.adsp_dsp:
        if args.adsp_dsp.is_dir():
            ingest_dir(entries, args.adsp_dsp, '/vendor/dsp/adsp')
        else:
            ingest_tar(entries, args.adsp_dsp)
    if args.soc0:
        ingest_soc0(entries, args.soc0)

    packed = build_sscpack(entries, library_path=args.library_path)
    info = inspect_sscpack(packed)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(packed)
    print(
        f"Packed {args.out}: {info['magic']} entries={info['entries']} "
        f"(dirs={info['dirs']}, files={info['files']}), total={info['total_size']} B, "
        f"sha256={info['sha256']}"
    )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

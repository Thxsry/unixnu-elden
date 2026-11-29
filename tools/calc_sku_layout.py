#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Multi-SKU UFS LUN 0 layout calculator & safety validator for TB322FC (elden).

Computes and validates the exact SHNGROOT + persistent APFS Data tail window
geometry matching `ShengUfs/EldenDataWindow.h`, `ShengUfs/NativeUfs.cpp`, and
`RamBlock/PersistOverlay.h` across all Lenovo Legion Y700 Gen 4 (TB322FC)
storage SKUs (256 GB, 512 GB, 1 TB) or any raw `sgdisk -p` / `parted` GPT dump.

Invariants enforced (bit-exact parity with EldenDataWindow.h & PersistOverlay.h):
  - Logical block size: 4096 bytes on LUN 0
  - partition_blocks = userdata_last - userdata_first + 1
  - image_blocks     = ceil(root_image_bytes / 4096), with root_image_bytes 4K-aligned >= 4096
  - guard_blocks     = 1024 (4 MiB mandatory guard band above SHNGROOT)
  - bitmap_blocks    = (data_pages + 32767) // 32768
  - data_blocks      = data_pages + bitmap_blocks + 1
  - reserve_blocks   = log_reserve_mib * 256  (0..16384 MiB)
  - data_first_lba   = userdata_last + 1 - reserve_blocks - data_blocks
  - data_end_lba     = data_first_lba + data_blocks  (exclusive)
  - data_first_lba  >= userdata_first + image_blocks + 1024
  - All LBAs fit strictly within 32-bit SCSI READ(10)/WRITE(10) range (< 2^32)
"""
from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import json
import math
from pathlib import Path
import re
import sys
from typing import Any

BLOCK_BYTES = 4096
MIB_BYTES = 1024 * 1024
GIB_BYTES = 1024 * 1024 * 1024
BLOCKS_PER_MIB = MIB_BYTES // BLOCK_BYTES      # 256
PAGES_PER_GIB = GIB_BYTES // BLOCK_BYTES       # 262144
BITS_PER_BITMAP_BLOCK = BLOCK_BYTES * 8        # 32768
GUARD_BLOCKS = 1024                            # kEldenDataRootGuardBlocks (4 MiB)
MAX_LOG_RESERVE_MIB = 16384                    # NativeUfs.cpp reserveBlocks() cap
DEFAULT_KERNEL_LOG_RESERVE_MIB = 1024          # NativeUfs.cpp kDefaultReserveMiB
MIN_LOG_ENABLED_RESERVE_MIB = 288              # 8192 log + 65536 export = 73728 blocks
MIN_DATA_GIB = 3                               # seed-data-grow.py / make-data-seed.py floor
MAX_DATA_GIB = 1024                            # packed_ramdisk.MAX_LOGICAL ceiling
MAX_SCSI10_LBA = 0xFFFFFFFF                    # 32-bit LBA upper bound

# Reference iPadOS 27.2.1 (24B156) SHNGROOT v2 image size (OS + SystemOS + .vroot tables).
DEFAULT_ROOT_IMAGE_BYTES = 16256073728


@dataclass(frozen=True)
class SkuPreset:
    name: str
    ram_gb: int
    storage_label: str
    lun0_last_lba: int
    userdata_first: int
    userdata_last: int
    default_root_image_bytes: int
    notes: str


# Reference presets matching ShengUfs/tests/EldenDataWindow.cpp.
# Real LUN 0 capacity varies slightly by UFS NAND vendor (SK Hynix / Samsung / Micron / Kioxia);
# always capture actual LBAs from your own tablet with `sgdisk -p` or `parted unit s print`.
SKU_PRESETS: dict[str, SkuPreset] = {
    "256gb": SkuPreset(
        name="256gb",
        ram_gb=12,
        storage_label="12 GB + 256 GB",
        lun0_last_lba=60900000,
        userdata_first=5972392,
        userdata_last=60899995,
        default_root_image_bytes=DEFAULT_ROOT_IMAGE_BYTES,
        notes="Reference 256 GB TB322FC UFS 4.0 LUN 0 geometry; verify exact LBAs on your unit.",
    ),
    "512gb": SkuPreset(
        name="512gb",
        ram_gb=16,
        storage_label="16 GB + 512 GB",
        lun0_last_lba=123400000,
        userdata_first=5972392,
        userdata_last=123399995,
        default_root_image_bytes=DEFAULT_ROOT_IMAGE_BYTES,
        notes="Reference 512 GB TB322FC UFS 4.0 LUN 0 geometry; verify exact LBAs on your unit.",
    ),
    "1tb": SkuPreset(
        name="1tb",
        ram_gb=16,
        storage_label="16 GB + 1 TB",
        lun0_last_lba=248838143,
        userdata_first=5972392,
        userdata_last=248838138,
        default_root_image_bytes=DEFAULT_ROOT_IMAGE_BYTES,
        notes="Measured 1 TB TB322FC UFS 4.0 LUN 0 geometry (248,838,144 x 4 KiB sectors).",
    ),
}


class LayoutError(ValueError):
    """Raised when GPT inputs or tail window parameters violate ShengUfs invariants."""


@dataclass(frozen=True)
class GptPartition:
    number: int
    first_lba: int
    last_lba: int
    name: str


@dataclass(frozen=True)
class ParsedGpt:
    source_format: str
    sector_size: int
    total_sectors: int
    lun0_last_lba: int
    first_usable_lba: int | None
    last_usable_lba: int | None
    partitions: tuple[GptPartition, ...]
    target_partition: GptPartition


@dataclass(frozen=True)
class LayoutResult:
    sku: str | None
    partition_name: str
    block_bytes: int
    lun0_last_lba: int | None
    userdata_first: int
    userdata_last: int
    userdata_end_lba: int
    partition_blocks: int
    partition_bytes: int
    root_image_bytes: int
    image_blocks: int
    root_end_lba: int
    guard_blocks: int
    guard_bytes: int
    min_data_first_lba: int
    log_reserve_mib: int
    reserve_blocks: int
    reserve_bytes: int
    tail_end_lba: int
    available_tail_blocks: int
    available_tail_bytes: int
    max_auto_data_gib: int
    data_sizing_mode: str
    data_gib: float
    data_pages: int
    data_logical_bytes: int
    bitmap_blocks: int
    bitmap_bytes: int
    header_blocks: int
    data_blocks: int
    data_window_bytes: int
    data_first_lba: int
    data_last_lba: int
    data_end_lba: int
    header_lba: int
    bitmap_first_lba: int
    bitmap_last_lba: int
    pages_first_lba: int
    pages_last_lba: int
    headroom_above_guard_blocks: int
    headroom_above_guard_bytes: int
    # Byte offsets (absolute on LUN 0 and relative to userdata partition start)
    lun0_userdata_byte_offset: int
    lun0_data_first_byte_offset: int
    lun0_data_end_byte_offset: int
    userdata_rel_data_first_lba: int
    userdata_rel_data_byte_offset: int
    # Recommendations
    recommended_boot_args: str
    first_boot_init_args: str
    audit_only_boot_args: str
    seed_grow_command: str | None
    safety_checklist: tuple[str, ...]
    warnings: tuple[str, ...]

    def to_dict(self) -> dict[str, Any]:
        return asdict(self)


def persist_bitmap_blocks(data_pages: int) -> int:
    """Exact mirror of persist::bitmapBlocks(pages) in RamBlock/PersistOverlay.h."""
    if data_pages <= 0:
        raise LayoutError("data_pages must be positive")
    return (data_pages + BITS_PER_BITMAP_BLOCK - 1) // BITS_PER_BITMAP_BLOCK


def persist_window_blocks(data_pages: int) -> int:
    """Exact mirror of persist::windowBlocks(pages) in RamBlock/PersistOverlay.h."""
    return 1 + persist_bitmap_blocks(data_pages) + data_pages


def max_whole_gib_for_blocks(avail_blocks: int, *, margin_gib: int = 0) -> int:
    """Return the largest whole GiB in [MIN_DATA_GIB, MAX_DATA_GIB] fitting avail_blocks."""
    if margin_gib < 0:
        raise LayoutError("margin_gib cannot be negative")
    if avail_blocks <= 0:
        raise LayoutError("no available tail blocks after root image, guard band, and log reserve")
    upper = min(MAX_DATA_GIB, avail_blocks // PAGES_PER_GIB)
    gib = upper
    while gib > 0 and persist_window_blocks(gib * PAGES_PER_GIB) > avail_blocks:
        gib -= 1
    gib -= margin_gib
    if gib < MIN_DATA_GIB:
        raise LayoutError(
            f"available tail space ({avail_blocks} blocks / {avail_blocks * BLOCK_BYTES / GIB_BYTES:.2f} GiB) "
            f"cannot hold minimum {MIN_DATA_GIB} GiB persistent APFS Data container"
            + (f" with {margin_gib} GiB margin" if margin_gib else "")
        )
    return gib


def _validate_partition_table(
    partitions: list[GptPartition],
    *,
    lun0_last_lba: int,
    first_usable_lba: int | None,
    last_usable_lba: int | None,
    partition_name: str,
) -> GptPartition:
    if lun0_last_lba < 6 or lun0_last_lba >= MAX_SCSI10_LBA:
        raise LayoutError(f"LUN 0 last LBA {lun0_last_lba} is outside valid 32-bit GPT range [6, {MAX_SCSI10_LBA - 1}]")
    if not partitions:
        raise LayoutError("GPT listing contains no partitions")

    ordered: list[GptPartition] = []
    matches: list[GptPartition] = []
    for part in partitions:
        if part.first_lba < 2 or part.last_lba < part.first_lba or part.last_lba >= lun0_last_lba:
            raise LayoutError(
                f"partition #{part.number} ({part.name!r}) LBA range [{part.first_lba}, {part.last_lba}] "
                f"exceeds LUN 0 bounds (lun0_last_lba={lun0_last_lba})"
            )
        if first_usable_lba is not None and part.first_lba < first_usable_lba:
            raise LayoutError(
                f"partition #{part.number} ({part.name!r}) starts at LBA {part.first_lba} "
                f"before first usable LBA {first_usable_lba}"
            )
        if last_usable_lba is not None and part.last_lba > last_usable_lba:
            raise LayoutError(
                f"partition #{part.number} ({part.name!r}) ends at LBA {part.last_lba} "
                f"past last usable LBA {last_usable_lba}"
            )
        for prev in ordered:
            if part.first_lba <= prev.last_lba and prev.first_lba <= part.last_lba:
                raise LayoutError(
                    f"GPT partition overlap between #{prev.number} ({prev.name!r} "
                    f"[{prev.first_lba}..{prev.last_lba}]) and #{part.number} ({part.name!r} "
                    f"[{part.first_lba}..{part.last_lba}])"
                )
        ordered.append(part)
        if part.name == partition_name:
            matches.append(part)

    if not matches:
        raise LayoutError(f"partition {partition_name!r} not found in GPT output")
    if len(matches) > 1:
        raise LayoutError(f"duplicate {partition_name!r} partitions found in GPT output ({len(matches)} entries)")
    return matches[0]


def parse_sgdisk_output(text: str, partition_name: str = "userdata") -> ParsedGpt:
    """Parse raw `sgdisk -p /dev/block/sda` output."""
    m_disk = re.search(r"Disk\s+\S+:\s+(\d+)\s+sectors", text)
    if not m_disk:
        raise LayoutError("sgdisk output missing 'Disk <dev>: <N> sectors' line")
    total_sectors = int(m_disk.group(1))
    lun0_last_lba = total_sectors - 1

    m_sec = re.search(
        r"(?:Logical\s+sector\s+size:\s*(\d+)\s*bytes|Sector\s+size\s*\(logical(?:/physical)?\):\s*(\d+)(?:/\d+)?\s*bytes)",
        text,
        re.IGNORECASE,
    )
    if not m_sec:
        raise LayoutError("sgdisk output missing logical sector size line")
    sector_size = int(m_sec.group(1) or m_sec.group(2))
    if sector_size != BLOCK_BYTES:
        raise LayoutError(f"unsupported logical sector size {sector_size} B (TB322FC UFS LUN 0 requires 4096 B)")

    first_usable: int | None = None
    last_usable: int | None = None
    m_usable = re.search(r"First\s+usable\s+sector\s+is\s+(\d+),\s+last\s+usable\s+sector\s+is\s+(\d+)", text)
    if m_usable:
        first_usable = int(m_usable.group(1))
        last_usable = int(m_usable.group(2))

    partitions: list[GptPartition] = []
    in_table = False
    row_re = re.compile(
        r"^\s*(\d+)\s+(\d+)\s+(\d+)\s+\S+(?:\s+[KMGTPE]?i?B)?\s+[0-9A-Fa-f]{4}\s*(.*?)\s*$"
    )
    for line in text.splitlines():
        if re.match(r"^\s*Number\s+Start\s+\(sector\)\s+End\s+\(sector\)", line):
            in_table = True
            continue
        if not in_table or not line.strip():
            continue
        m_row = row_re.match(line)
        if not m_row:
            continue
        num = int(m_row.group(1))
        first = int(m_row.group(2))
        last = int(m_row.group(3))
        name = m_row.group(4).strip()
        partitions.append(GptPartition(number=num, first_lba=first, last_lba=last, name=name))

    target = _validate_partition_table(
        partitions,
        lun0_last_lba=lun0_last_lba,
        first_usable_lba=first_usable,
        last_usable_lba=last_usable,
        partition_name=partition_name,
    )
    return ParsedGpt(
        source_format="sgdisk",
        sector_size=sector_size,
        total_sectors=total_sectors,
        lun0_last_lba=lun0_last_lba,
        first_usable_lba=first_usable,
        last_usable_lba=last_usable,
        partitions=tuple(partitions),
        target_partition=target,
    )


def parse_parted_output(text: str, partition_name: str = "userdata") -> ParsedGpt:
    """Parse raw `parted /dev/block/sda unit s print` or `parted -m ... unit s print` output."""
    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    if not lines:
        raise LayoutError("empty parted output")

    # Machine-readable mode (`parted -m <dev> unit s print`) starts with `BYT;` or `CHS;` or `CYL;`
    if lines[0] in ("BYT;", "CHS;", "CYL;"):
        if len(lines) < 2:
            raise LayoutError("truncated parted -m output")
        disk_fields = lines[1].rstrip(";").split(":")
        if len(disk_fields) < 6:
            raise LayoutError(f"malformed parted -m disk header: {lines[1]!r}")
        if not disk_fields[1].endswith("s"):
            raise LayoutError(
                f"parted output is not in sector units ({disk_fields[1]!r}); run `parted -m <dev> unit s print`"
            )
        total_sectors = int(disk_fields[1][:-1])
        sector_size = int(disk_fields[3])
        if sector_size != BLOCK_BYTES:
            raise LayoutError(f"unsupported logical sector size {sector_size} B (TB322FC UFS LUN 0 requires 4096 B)")
        if disk_fields[5].lower() != "gpt":
            raise LayoutError(f"partition table is {disk_fields[5]!r}, expected 'gpt'")
        partitions: list[GptPartition] = []
        for row in lines[2:]:
            fields = row.rstrip(";").split(":")
            if len(fields) < 6 or not fields[0].isdigit():
                continue
            if not (fields[1].endswith("s") and fields[2].endswith("s")):
                raise LayoutError(f"parted row {row!r} is not in sector units; run with `unit s print`")
            partitions.append(
                GptPartition(
                    number=int(fields[0]),
                    first_lba=int(fields[1][:-1]),
                    last_lba=int(fields[2][:-1]),
                    name=fields[5].strip(),
                )
            )
        lun0_last_lba = total_sectors - 1
        target = _validate_partition_table(
            partitions,
            lun0_last_lba=lun0_last_lba,
            first_usable_lba=None,
            last_usable_lba=None,
            partition_name=partition_name,
        )
        return ParsedGpt(
            source_format="parted-machine",
            sector_size=sector_size,
            total_sectors=total_sectors,
            lun0_last_lba=lun0_last_lba,
            first_usable_lba=None,
            last_usable_lba=None,
            partitions=tuple(partitions),
            target_partition=target,
        )

    # Human-readable `parted <dev> unit s print`
    m_disk = re.search(r"^Disk\s+\S+:\s+(\d+)([A-Za-z]+)$", text, re.MULTILINE)
    if not m_disk:
        raise LayoutError("parted output missing 'Disk <dev>: <N>s' line")
    if m_disk.group(2) != "s":
        raise LayoutError(
            f"parted output uses unit {m_disk.group(2)!r}; re-run with `parted <dev> unit s print`"
        )
    total_sectors = int(m_disk.group(1))
    lun0_last_lba = total_sectors - 1

    m_sec = re.search(r"Sector\s+size\s*\(logical/physical\):\s*(\d+)B/\d+B", text, re.IGNORECASE)
    if not m_sec:
        raise LayoutError("parted output missing 'Sector size (logical/physical): 4096B/4096B' line")
    sector_size = int(m_sec.group(1))
    if sector_size != BLOCK_BYTES:
        raise LayoutError(f"unsupported logical sector size {sector_size} B (TB322FC UFS LUN 0 requires 4096 B)")

    m_tbl = re.search(r"Partition\s+Table:\s*(\S+)", text, re.IGNORECASE)
    if not m_tbl or m_tbl.group(1).lower() != "gpt":
        got = m_tbl.group(1) if m_tbl else "missing"
        raise LayoutError(f"parted Partition Table is {got!r}, expected 'gpt'")

    partitions = []
    header_line: str | None = None
    name_col_start: int | None = None
    flags_col_start: int | None = None
    for raw_line in text.splitlines():
        if re.match(r"^\s*Number\s+Start\s+End\s+Size", raw_line):
            header_line = raw_line
            name_col_start = raw_line.find("Name")
            flags_col_start = raw_line.find("Flags")
            continue
        if header_line is None or not raw_line.strip():
            continue
        m_row = re.match(r"^\s*(\d+)\s+(\d+)s\s+(\d+)s\s+(\d+)s(.*)$", raw_line)
        if not m_row:
            if re.match(r"^\s*\d+\s+\S+\s+\S+", raw_line):
                raise LayoutError(
                    f"parted partition row is not in sector units ({raw_line.strip()!r}); run with `unit s print`"
                )
            continue
        num = int(m_row.group(1))
        first = int(m_row.group(2))
        last = int(m_row.group(3))
        name = ""
        if name_col_start is not None and name_col_start >= 0 and len(raw_line) > name_col_start:
            end_col = flags_col_start if (flags_col_start is not None and flags_col_start > name_col_start) else len(raw_line)
            # Column slices can shift slightly if a preceding number/fs field widened; handle both cleanly.
            candidate = raw_line[name_col_start:end_col].strip()
            if candidate and not re.match(r"^(?:ext[234]|f2fs|fat\d+|vfat|apfs|ntfs|linux-swap)\b", candidate):
                name = candidate.split()[0]
        if not name:
            # Fallback token parsing on the remainder after Size: [fs] <name> [flags]
            tail_tokens = m_row.group(5).strip().split()
            known_fs = {"ext2", "ext3", "ext4", "f2fs", "fat16", "fat32", "vfat", "apfs", "ntfs", "hfs+", "erofs"}
            if tail_tokens and tail_tokens[0].lower() in known_fs:
                tail_tokens = tail_tokens[1:]
            if tail_tokens:
                name = tail_tokens[0]
        partitions.append(GptPartition(number=num, first_lba=first, last_lba=last, name=name))

    target = _validate_partition_table(
        partitions,
        lun0_last_lba=lun0_last_lba,
        first_usable_lba=None,
        last_usable_lba=None,
        partition_name=partition_name,
    )
    return ParsedGpt(
        source_format="parted",
        sector_size=sector_size,
        total_sectors=total_sectors,
        lun0_last_lba=lun0_last_lba,
        first_usable_lba=None,
        last_usable_lba=None,
        partitions=tuple(partitions),
        target_partition=target,
    )


def parse_gpt_text(text: str, partition_name: str = "userdata") -> ParsedGpt:
    """Auto-detect and parse either `sgdisk -p` or `parted unit s print` output."""
    if re.search(r"Start\s+\(sector\)\s+End\s+\(sector\)", text) or "First usable sector is" in text:
        return parse_sgdisk_output(text, partition_name=partition_name)
    if re.search(r"^Partition\s+Table:", text, re.MULTILINE) or text.lstrip().startswith(("BYT;", "CHS;", "CYL;")):
        return parse_parted_output(text, partition_name=partition_name)
    raise LayoutError("unrecognized GPT dump format (expected `sgdisk -p` or `parted unit s print` output)")


def compute_layout(
    *,
    userdata_first: int,
    userdata_last: int,
    root_image_bytes: int,
    lun0_last_lba: int | None = None,
    log_reserve_mib: int = 0,
    data_gib: int | None = None,
    data_pages: int | None = None,
    margin_gib: int = 0,
    sku: str | None = None,
    partition_name: str = "userdata",
) -> LayoutResult:
    """Compute and strictly validate all ShengUfs/EldenDataWindow.h invariants."""
    warnings: list[str] = []

    if data_gib is not None and data_pages is not None:
        raise LayoutError("specify at most one of data_gib or data_pages")
    if not partition_name or len(partition_name) >= 36 or not partition_name.isascii():
        raise LayoutError("partition_name must be 1..35 ASCII characters")

    # 1. Partition & LUN 0 bounds (EldenDataWindow.h lines 82, 121, 126, 159)
    if userdata_first < 3:
        raise LayoutError(f"userdata_first ({userdata_first}) overlaps primary GPT header/entries")
    if userdata_first < 6:
        warnings.append(
            f"userdata_first={userdata_first} is below typical 128-entry GPT first usable LBA 6; "
            "confirm your GPT entry count matches."
        )
    if userdata_last < userdata_first or userdata_last >= MAX_SCSI10_LBA:
        raise LayoutError(
            f"invalid partition bounds: userdata_first={userdata_first}, userdata_last={userdata_last} "
            f"(must satisfy userdata_first <= userdata_last < {MAX_SCSI10_LBA})"
        )
    if lun0_last_lba is not None:
        if lun0_last_lba < 6 or lun0_last_lba >= MAX_SCSI10_LBA:
            raise LayoutError(
                f"invalid LUN 0 capacity: lun0_last_lba={lun0_last_lba} "
                f"(must satisfy 6 <= lun0_last_lba < {MAX_SCSI10_LBA})"
            )
        if userdata_last >= lun0_last_lba:
            raise LayoutError(
                f"userdata_last ({userdata_last}) must be strictly below lun0_last_lba ({lun0_last_lba})"
            )
        if lun0_last_lba - userdata_last < 2:
            raise LayoutError(
                f"insufficient space for backup GPT header + entries after userdata_last "
                f"(lun0_last_lba={lun0_last_lba}, userdata_last={userdata_last})"
            )
        if lun0_last_lba - userdata_last < 5:
            warnings.append(
                f"backup GPT gap is {lun0_last_lba - userdata_last} blocks (< 5); "
                "valid only when GPT entry_count <= 32 * (gap - 1)."
            )

    # 2. Root image size (EldenDataWindow.h line 83 & RootLayout.h line 187)
    if root_image_bytes < BLOCK_BYTES or (root_image_bytes % BLOCK_BYTES) != 0:
        raise LayoutError(
            f"root_image_bytes ({root_image_bytes}) must be >= {BLOCK_BYTES} and a multiple of {BLOCK_BYTES} bytes "
            "(matching SHNGROOT and eldenComputeDataWindow)"
        )
    image_blocks = math.ceil(root_image_bytes / BLOCK_BYTES)
    partition_blocks = userdata_last - userdata_first + 1
    if image_blocks > partition_blocks or partition_blocks - image_blocks < GUARD_BLOCKS:
        raise LayoutError(
            f"root image ({image_blocks} blocks) plus {GUARD_BLOCKS}-block (4 MiB) guard band "
            f"exceeds userdata partition ({partition_blocks} blocks)"
        )

    # 3. Log reserve (NativeUfs.cpp lines 1629-1639)
    if log_reserve_mib < 0 or log_reserve_mib > MAX_LOG_RESERVE_MIB:
        raise LayoutError(f"log_reserve_mib ({log_reserve_mib}) must be in 0..{MAX_LOG_RESERVE_MIB}")
    reserve_blocks = log_reserve_mib * BLOCKS_PER_MIB
    if reserve_blocks >= partition_blocks:
        raise LayoutError(
            f"reserve_blocks ({reserve_blocks}) must be smaller than partition_blocks ({partition_blocks})"
        )
    if 0 < log_reserve_mib < MIN_LOG_ENABLED_RESERVE_MIB:
        warnings.append(
            f"log-reserve={log_reserve_mib} MiB is smaller than {MIN_LOG_ENABLED_RESERVE_MIB} MiB "
            "(32 MiB log + 256 MiB export); kernel `log=1` will refuse to open."
        )

    userdata_end_lba = userdata_last + 1
    root_end_lba = userdata_first + image_blocks
    min_data_first_lba = root_end_lba + GUARD_BLOCKS
    tail_end_lba = userdata_end_lba - reserve_blocks

    if tail_end_lba <= min_data_first_lba:
        raise LayoutError(
            f"log reserve ({reserve_blocks} blocks) overlaps SHNGROOT + 4 MiB guard band "
            f"(min_data_first_lba={min_data_first_lba}, tail_end_lba={tail_end_lba})"
        )
    available_tail_blocks = tail_end_lba - min_data_first_lba

    # Compute maximum whole-GiB auto-max regardless of explicit sizing (when >= MIN_DATA_GIB fits)
    max_auto_gib = 0
    if available_tail_blocks >= persist_window_blocks(MIN_DATA_GIB * PAGES_PER_GIB):
        max_auto_gib = max_whole_gib_for_blocks(available_tail_blocks, margin_gib=0)

    # 4. Data tail sizing
    if data_pages is not None:
        if data_pages <= 0:
            raise LayoutError("data_pages must be positive")
        chosen_pages = data_pages
        chosen_gib = chosen_pages / PAGES_PER_GIB
        sizing_mode = "explicit-pages"
    elif data_gib is not None:
        if data_gib < MIN_DATA_GIB or data_gib > MAX_DATA_GIB:
            raise LayoutError(
                f"data_gib ({data_gib}) must be in {MIN_DATA_GIB}..{MAX_DATA_GIB} "
                "(matching seed-data-grow.py & packed_ramdisk.MAX_LOGICAL)"
            )
        chosen_pages = data_gib * PAGES_PER_GIB
        chosen_gib = float(data_gib)
        sizing_mode = "explicit-gib"
    else:
        auto_gib = max_whole_gib_for_blocks(available_tail_blocks, margin_gib=margin_gib)
        chosen_pages = auto_gib * PAGES_PER_GIB
        chosen_gib = float(auto_gib)
        sizing_mode = "auto-max" if margin_gib == 0 else f"auto-max-minus-{margin_gib}gib"

    bitmap_blocks = persist_bitmap_blocks(chosen_pages)
    data_blocks = persist_window_blocks(chosen_pages)

    # 5. Exact EldenDataWindow.h eldenComputeDataWindow() checks (lines 89-98)
    if data_blocks <= 0 or data_blocks > partition_blocks - reserve_blocks:
        raise LayoutError(
            f"requested Data window ({data_blocks} blocks) exceeds available partition minus reserve "
            f"({partition_blocks - reserve_blocks} blocks)"
        )
    if partition_blocks - data_blocks - reserve_blocks < image_blocks + GUARD_BLOCKS:
        raise LayoutError(
            f"Data window ({data_blocks} blocks) overlaps SHNGROOT ({image_blocks} blocks) "
            f"+ {GUARD_BLOCKS}-block (4 MiB) guard band (max fitting blocks: {available_tail_blocks})"
        )

    data_first_lba = tail_end_lba - data_blocks
    data_end_lba = data_first_lba + data_blocks
    data_last_lba = data_end_lba - 1

    if (
        data_first_lba < min_data_first_lba
        or data_first_lba > MAX_SCSI10_LBA
        or data_blocks > MAX_SCSI10_LBA - data_first_lba
        or data_end_lba > tail_end_lba
    ):
        raise LayoutError(
            f"computed window bounds [{data_first_lba}, {data_end_lba}) violate 32-bit SCSI LBA or guard invariants"
        )

    headroom_blocks = data_first_lba - min_data_first_lba
    header_lba = data_first_lba
    bitmap_first_lba = data_first_lba + 1
    bitmap_last_lba = data_first_lba + bitmap_blocks
    pages_first_lba = data_first_lba + 1 + bitmap_blocks
    pages_last_lba = data_end_lba - 1

    # Sanity check: internal layout covers data_blocks exactly
    assert pages_last_lba - pages_first_lba + 1 == chosen_pages
    assert (1 + bitmap_blocks + chosen_pages) == data_blocks

    # Boot-args recommendations
    base_storage_args = (
        f"native-source-storage=1 native-ufs-root=1 data-persist=2 data-fua=1 log-reserve={log_reserve_mib}"
    )
    first_boot_args = f"{base_storage_args} data-reset=1"
    audit_args = f"native-source-storage=1 native-ufs-root=1 data-persist=1 log-reserve={log_reserve_mib} elden-data-audit=1"

    whole_gib = int(chosen_gib) if chosen_pages % PAGES_PER_GIB == 0 else None
    seed_cmd = (
        f"python3 scripts/seed-data-grow.py --gib {whole_gib} base-data.dbr data-{whole_gib}g.dbr"
        if whole_gib is not None
        else None
    )

    if log_reserve_mib == 0:
        warnings.append(
            "log-reserve=0 gives all tail capacity to persistent Data and requires kernel `log=0` (default). "
            "Never change `log-reserve` after first boot or your existing Data store will appear at a different LBA."
        )

    checklist = (
        "Back up stock persist, modem_a/b, bluetooth_a/b, uefi_a/b, boot_a/b, vbmeta_a/b, and LUN 0 Primary+Backup GPT before flashing.",
        "Confirm active slot (`fastboot getvar current-slot`) and verify slot `_a` LUN 4 modem_a/bluetooth_a match ZUXOS 1.5.10.259.",
        f"Confirm LUN 0 primary & backup GPT headers/entry arrays match cleanly (`sgdisk -v /dev/block/sda`) with `{partition_name}` = [{userdata_first}, {userdata_last}].",
        f"Verify SHNGROOT image size is exactly {root_image_bytes:,} B ({image_blocks:,} x 4 KiB blocks) and SHA-256 self-checksum at bytes 4064..4095 is valid.",
        f"Verify >= 4 MiB guard margin above SHNGROOT: data_first_lba ({data_first_lba}) >= {min_data_first_lba} (extra headroom: {headroom_blocks:,} blocks / {headroom_blocks * BLOCK_BYTES / MIB_BYTES:.2f} MiB).",
        "Bind the APFS Data volume UUID from your preserved `.dbr` seed into CONFIG_XNU_OWNER_DATA_VOLUME_UUID before building the kernel.",
        "Test first via non-destructive `fastboot boot ram.img` with `data-persist=1 elden-data-audit=1` (read-only), then initialize once with `data-persist=2 data-reset=1`, then remove `data-reset=1` for all normal boots.",
    )

    return LayoutResult(
        sku=sku,
        partition_name=partition_name,
        block_bytes=BLOCK_BYTES,
        lun0_last_lba=lun0_last_lba,
        userdata_first=userdata_first,
        userdata_last=userdata_last,
        userdata_end_lba=userdata_end_lba,
        partition_blocks=partition_blocks,
        partition_bytes=partition_blocks * BLOCK_BYTES,
        root_image_bytes=root_image_bytes,
        image_blocks=image_blocks,
        root_end_lba=root_end_lba,
        guard_blocks=GUARD_BLOCKS,
        guard_bytes=GUARD_BLOCKS * BLOCK_BYTES,
        min_data_first_lba=min_data_first_lba,
        log_reserve_mib=log_reserve_mib,
        reserve_blocks=reserve_blocks,
        reserve_bytes=reserve_blocks * BLOCK_BYTES,
        tail_end_lba=tail_end_lba,
        available_tail_blocks=available_tail_blocks,
        available_tail_bytes=available_tail_blocks * BLOCK_BYTES,
        max_auto_data_gib=max_auto_gib,
        data_sizing_mode=sizing_mode,
        data_gib=chosen_gib,
        data_pages=chosen_pages,
        data_logical_bytes=chosen_pages * BLOCK_BYTES,
        bitmap_blocks=bitmap_blocks,
        bitmap_bytes=bitmap_blocks * BLOCK_BYTES,
        header_blocks=1,
        data_blocks=data_blocks,
        data_window_bytes=data_blocks * BLOCK_BYTES,
        data_first_lba=data_first_lba,
        data_last_lba=data_last_lba,
        data_end_lba=data_end_lba,
        header_lba=header_lba,
        bitmap_first_lba=bitmap_first_lba,
        bitmap_last_lba=bitmap_last_lba,
        pages_first_lba=pages_first_lba,
        pages_last_lba=pages_last_lba,
        headroom_above_guard_blocks=headroom_blocks,
        headroom_above_guard_bytes=headroom_blocks * BLOCK_BYTES,
        lun0_userdata_byte_offset=userdata_first * BLOCK_BYTES,
        lun0_data_first_byte_offset=data_first_lba * BLOCK_BYTES,
        lun0_data_end_byte_offset=data_end_lba * BLOCK_BYTES,
        userdata_rel_data_first_lba=data_first_lba - userdata_first,
        userdata_rel_data_byte_offset=(data_first_lba - userdata_first) * BLOCK_BYTES,
        recommended_boot_args=base_storage_args,
        first_boot_init_args=first_boot_args,
        audit_only_boot_args=audit_args,
        seed_grow_command=seed_cmd,
        safety_checklist=checklist,
        warnings=tuple(warnings),
    )


def _fmt_bytes(num_bytes: int) -> str:
    if num_bytes >= GIB_BYTES:
        return f"{num_bytes / GIB_BYTES:.2f} GiB"
    if num_bytes >= MIB_BYTES:
        return f"{num_bytes / MIB_BYTES:.2f} MiB"
    if num_bytes >= 1024:
        return f"{num_bytes / 1024:.2f} KiB"
    return f"{num_bytes} B"


def format_human_report(res: LayoutResult) -> str:
    sku_line = f"{res.sku} ({SKU_PRESETS[res.sku].storage_label})" if res.sku in SKU_PRESETS else "custom / measured GPT"
    lun_line = f"{res.lun0_last_lba:,} ({(res.lun0_last_lba + 1) * BLOCK_BYTES / GIB_BYTES:.2f} GiB)" if res.lun0_last_lba is not None else "not specified"
    gib_str = f"{int(res.data_gib)} GiB" if res.data_pages % PAGES_PER_GIB == 0 else f"{res.data_gib:.4f} GiB"

    rows = [
        ("SHNGROOT root image", res.userdata_first, res.root_end_lba - 1, res.image_blocks, _fmt_bytes(res.root_image_bytes)),
        ("Guard band (mandatory)", res.root_end_lba, res.min_data_first_lba - 1, res.guard_blocks, _fmt_bytes(res.guard_bytes)),
        (
            "Free gap above guard",
            res.min_data_first_lba,
            res.data_first_lba - 1,
            res.headroom_above_guard_blocks,
            _fmt_bytes(res.headroom_above_guard_bytes),
        ),
        ("Data: SHNGDATA header", res.header_lba, res.header_lba, 1, _fmt_bytes(BLOCK_BYTES)),
        ("Data: presence bitmap", res.bitmap_first_lba, res.bitmap_last_lba, res.bitmap_blocks, _fmt_bytes(res.bitmap_bytes)),
        ("Data: APFS pages", res.pages_first_lba, res.pages_last_lba, res.data_pages, _fmt_bytes(res.data_logical_bytes)),
        (
            "Log reserve (tail)",
            res.tail_end_lba,
            res.userdata_last,
            res.reserve_blocks,
            _fmt_bytes(res.reserve_bytes),
        ),
    ]

    lines = [
        "=== TB322FC (elden) UFS LUN 0 Multi-SKU Provisioning Layout ===",
        f"Profile / Source  : {sku_line}",
        f"LUN 0 Last LBA    : {lun_line}",
        f"Partition         : {res.partition_name}  LBA [{res.userdata_first:,} .. {res.userdata_last:,}] "
        f"(end_excl={res.userdata_end_lba:,}, {res.partition_blocks:,} blocks, {_fmt_bytes(res.partition_bytes)})",
        f"Data Sizing       : {gib_str} ({res.data_sizing_mode}; auto-max={res.max_auto_data_gib} GiB)",
        f"Verified Window   : data_first_lba={res.data_first_lba}  data_end_lba={res.data_end_lba}  "
        f"data_blocks={res.data_blocks} ({_fmt_bytes(res.data_window_bytes)})",
        "",
        f"{'Region':<25} {'First LBA':>12} {'Last LBA':>12} {'Blocks (4K)':>13} {'Size':>12}",
        "-" * 78,
    ]
    for label, first, last, blocks, size_str in rows:
        if blocks == 0:
            lines.append(f"{label:<25} {'-':>12} {'-':>12} {0:>13,} {'0 B':>12}")
        else:
            lines.append(f"{label:<25} {first:>12,} {last:>12,} {blocks:>13,} {size_str:>12}")

    lines.extend([
        "",
        "Byte Offsets (for dd / inspection):",
        f"  LUN 0 -> userdata start : {res.lun0_userdata_byte_offset:,} (0x{res.lun0_userdata_byte_offset:x})",
        f"  LUN 0 -> Data window    : {res.lun0_data_first_byte_offset:,} (0x{res.lun0_data_first_byte_offset:x}) "
        f".. {res.lun0_data_end_byte_offset:,} (0x{res.lun0_data_end_byte_offset:x})",
        f"  userdata-relative Data  : block {res.userdata_rel_data_first_lba:,} / "
        f"byte {res.userdata_rel_data_byte_offset:,} (0x{res.userdata_rel_data_byte_offset:x})",
        f"  Inspect SHNGDATA header : dd if=/dev/block/by-name/{res.partition_name} bs=4096 "
        f"skip={res.userdata_rel_data_first_lba} count=1 | hexdump -C | head -n 5",
        "",
        "Recommended Commands & Boot-Args:",
    ])
    if res.seed_grow_command:
        lines.append(f"  Grow Data seed          : {res.seed_grow_command}")
    lines.extend([
        f"  Read-only audit boot    : {res.audit_only_boot_args}",
        f"  First-boot init (ONCE!) : {res.first_boot_init_args}",
        f"  Normal persistent boot  : {res.recommended_boot_args}",
    ])

    if res.warnings:
        lines.append("")
        lines.append("Notes / Warnings:")
        for w in res.warnings:
            lines.append(f"  [!] {w}")

    lines.append("")
    lines.append("Safety Checklist:")
    for idx, item in enumerate(res.safety_checklist, 1):
        lines.append(f"  [{idx}] {item}")
    return "\n".join(lines)


def _read_text_input(path_str: str) -> str:
    if path_str == "-":
        return sys.stdin.read()
    return Path(path_str).read_text(encoding="utf-8")


def _resolve_root_image_bytes(args: argparse.Namespace) -> int | None:
    if args.root_image_bytes is not None:
        return args.root_image_bytes
    if args.root_image_json is not None:
        doc = json.loads(Path(args.root_image_json).read_text(encoding="utf-8"))
        for key in ("image_bytes", "bytes", "size"):
            if isinstance(doc.get(key), int):
                return int(doc[key])
        raise LayoutError(f"{args.root_image_json}: missing integer 'image_bytes' field")
    if args.root_image_file is not None:
        p = Path(args.root_image_file)
        if not p.is_file():
            raise LayoutError(f"root image file not found: {p}")
        return p.stat().st_size
    return None


def build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    src = ap.add_argument_group("Geometry input (choose preset, GPT dump, or explicit LBAs)")
    src.add_argument(
        "--sku",
        choices=sorted(SKU_PRESETS.keys()),
        type=str.lower,
        help="TB322FC reference storage preset (256gb, 512gb, or 1tb)",
    )
    src.add_argument("--from-sgdisk", metavar="FILE|-", help="Parse raw `sgdisk -p /dev/block/sda` text (or '-' for stdin)")
    src.add_argument("--from-parted", metavar="FILE|-", help="Parse raw `parted <dev> unit s print` text (or '-' for stdin)")
    src.add_argument("--from-gpt", metavar="FILE|-", help="Auto-detect and parse either sgdisk or parted GPT output")
    src.add_argument("--lun0-last-lba", type=lambda s: int(s, 0), help="LUN 0 last addressable 4K LBA (total_sectors - 1)")
    src.add_argument("--userdata-first", type=lambda s: int(s, 0), help="First 4K LBA of userdata partition on LUN 0")
    src.add_argument("--userdata-last", type=lambda s: int(s, 0), help="Last inclusive 4K LBA of userdata partition on LUN 0")
    src.add_argument("--partition-name", default="userdata", help="GPT root partition name (default: userdata)")

    sizing = ap.add_argument_group("SHNGROOT & persistent Data sizing")
    sizing.add_argument("--root-image-bytes", type=lambda s: int(s, 0), help="Exact SHNGROOT image size in bytes (4K-aligned)")
    sizing.add_argument("--root-image-json", metavar="FILE", help="Read image_bytes from userdata-root.json")
    sizing.add_argument("--root-image-file", metavar="FILE", help="Stat exact byte length from userdata-root.img")
    sizing.add_argument(
        "--log-reserve-mib",
        type=int,
        default=0,
        help="Tail reserve in MiB matching kernel `log-reserve=<MiB>` (default: 0; kernel default if arg omitted is 1024)",
    )
    sizing.add_argument(
        "--data-gib",
        default=None,
        help="Persistent APFS Data container size in whole GiB (3..1024), or 'auto' for maximum safe whole GiB (default: auto)",
    )
    sizing.add_argument(
        "--data-pages",
        type=lambda s: int(s, 0),
        default=None,
        help="Exact persistent Data size in 4K pages (advanced; mutually exclusive with --data-gib)",
    )
    sizing.add_argument(
        "--margin-gib",
        type=int,
        default=0,
        help="Extra whole-GiB headroom to leave free when auto-sizing (default: 0; seed-data-grow --auto uses 1)",
    )

    out = ap.add_argument_group("Output options")
    out.add_argument("--json", action="store_true", help="Emit machine-readable JSON instead of human-readable table")
    return ap


def run_cli(argv: list[str] | None = None) -> tuple[LayoutResult, str]:
    ap = build_arg_parser()
    args = ap.parse_args(argv)

    gpt_sources = [bool(args.from_sgdisk), bool(args.from_parted), bool(args.from_gpt)]
    if sum(gpt_sources) > 1:
        raise LayoutError("pass at most one of --from-sgdisk, --from-parted, or --from-gpt")

    lun0_last_lba: int | None = None
    userdata_first: int | None = None
    userdata_last: int | None = None
    sku_name: str | None = args.sku
    root_bytes = _resolve_root_image_bytes(args)

    if args.sku is not None:
        preset = SKU_PRESETS[args.sku]
        lun0_last_lba = preset.lun0_last_lba
        userdata_first = preset.userdata_first
        userdata_last = preset.userdata_last
        if root_bytes is None:
            root_bytes = preset.default_root_image_bytes

    if args.from_sgdisk is not None:
        parsed = parse_sgdisk_output(_read_text_input(args.from_sgdisk), partition_name=args.partition_name)
        lun0_last_lba = parsed.lun0_last_lba
        userdata_first = parsed.target_partition.first_lba
        userdata_last = parsed.target_partition.last_lba
    elif args.from_parted is not None:
        parsed = parse_parted_output(_read_text_input(args.from_parted), partition_name=args.partition_name)
        lun0_last_lba = parsed.lun0_last_lba
        userdata_first = parsed.target_partition.first_lba
        userdata_last = parsed.target_partition.last_lba
    elif args.from_gpt is not None:
        parsed = parse_gpt_text(_read_text_input(args.from_gpt), partition_name=args.partition_name)
        lun0_last_lba = parsed.lun0_last_lba
        userdata_first = parsed.target_partition.first_lba
        userdata_last = parsed.target_partition.last_lba

    # Explicit numeric flags override preset / parsed values when provided.
    if args.lun0_last_lba is not None:
        lun0_last_lba = args.lun0_last_lba
    if args.userdata_first is not None:
        userdata_first = args.userdata_first
    if args.userdata_last is not None:
        userdata_last = args.userdata_last
    if root_bytes is None:
        root_bytes = DEFAULT_ROOT_IMAGE_BYTES

    if userdata_first is None or userdata_last is None:
        raise LayoutError(
            "provide --sku (256gb|512gb|1tb), --from-sgdisk/--from-parted, or both --userdata-first and --userdata-last"
        )

    data_gib_val: int | None = None
    if args.data_gib is not None and str(args.data_gib).lower() != "auto":
        try:
            data_gib_val = int(args.data_gib, 0)
        except ValueError as exc:
            raise LayoutError(f"invalid --data-gib value {args.data_gib!r} (expected integer or 'auto')") from exc

    res = compute_layout(
        userdata_first=userdata_first,
        userdata_last=userdata_last,
        root_image_bytes=root_bytes,
        lun0_last_lba=lun0_last_lba,
        log_reserve_mib=args.log_reserve_mib,
        data_gib=data_gib_val,
        data_pages=args.data_pages,
        margin_gib=args.margin_gib,
        sku=sku_name,
        partition_name=args.partition_name,
    )
    rendered = json.dumps(res.to_dict(), indent=2) if args.json else format_human_report(res)
    return res, rendered


def main(argv: list[str] | None = None) -> int:
    try:
        _, rendered = run_cli(argv)
    except LayoutError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2
    print(rendered)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Comprehensive unit tests for calc_sku_layout.py.

Verifies exact bit-level parity with ShengUfs/EldenDataWindow.h,
ShengUfs/tests/EldenDataWindow.cpp, and RamBlock/PersistOverlay.h.
"""
from __future__ import annotations

import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import calc_sku_layout as layout


SAMPLE_SGDISK_1TB = """\
Disk /dev/block/sda: 248838144 sectors, 949.2 GiB
Sector size (logical/physical): 4096/4096 bytes
Disk identifier (GUID): 00000000-0000-0000-0000-000000000001
Partition table holds up to 32 entries
Main partition table begins at sector 2 and ends at sector 2
First usable sector is 6, last usable sector is 248838138
Partitions will be aligned on 1-sector boundaries
Total free space is 0 sectors (0 bytes)

Number  Start (sector)    End (sector)  Size       Code  Name
   1               6             773   3.0 MiB    FFFF  proinfo
   2             774             901   512.0 KiB  FFFF  lenovolock
   6           81800           89991   32.0 MiB   FFFF  persist
  10           90504         5857671   22.0 GiB   FFFF  super
  13         5857704         5874087   64.0 MiB   FFFF  metadata
  16         5972392       248838138   926.5 GiB  FFFF  userdata
"""

SAMPLE_PARTED_HUMAN_512GB = """\
Model: UFS LUN0 (scsi)
Disk /dev/block/sda: 123400001s
Sector size (logical/physical): 4096B/4096B
Partition Table: gpt
Disk Flags:

Number  Start     End         Size        File system  Name      Flags
 1      6s        773s        768s                     proinfo
 6      81800s    89991s      8192s       ext4         persist
10      90504s    5857671s    5767168s                 super
16      5972392s  123399995s  117427604s  f2fs         userdata
"""

SAMPLE_PARTED_MACHINE_256GB = """\
BYT;
/dev/block/sda:60900001s:scsi:4096:4096:gpt:UFS LUN0:;
1:6s:773s:768s::proinfo:;
6:81800s:89991s:8192s:ext4:persist:;
10:90504s:5857671s:5767168s::super:;
16:5972392s:60899995s:54927604s:f2fs:userdata:;
"""


class TestCalcSkuLayout(unittest.TestCase):
    def test_1tb_preset_bit_exact_parity(self) -> None:
        """MUST prove 1 TB preset yields EXACTLY data_first_lba == 10017666 and data_blocks == 238820473."""
        res = layout.compute_layout(
            userdata_first=5972392,
            userdata_last=248838138,
            lun0_last_lba=248838143,
            root_image_bytes=16256073728,
            data_gib=911,
            log_reserve_mib=0,
            sku="1tb",
        )
        self.assertEqual(res.partition_blocks, 242865747)
        self.assertEqual(res.image_blocks, 3968768)
        self.assertEqual(res.guard_blocks, 1024)
        self.assertEqual(res.data_pages, 911 * 262144)
        self.assertEqual(res.bitmap_blocks, 7288)
        self.assertEqual(res.data_blocks, 238820473)
        self.assertEqual(res.data_first_lba, 10017666)
        self.assertEqual(res.data_end_lba, 248838139)
        self.assertEqual(res.data_last_lba, 248838138)
        self.assertGreaterEqual(res.data_first_lba, res.userdata_first + res.image_blocks + 1024)
        self.assertEqual(res.lun0_data_first_byte_offset, 10017666 * 4096)
        self.assertEqual(res.userdata_rel_data_first_lba, 10017666 - 5972392)
        self.assertEqual(res.max_auto_data_gib, 911)

        # Auto-max on --sku 1tb with default root_image_bytes and log-reserve=0 must match 911 GiB identically.
        res_cli, rendered = layout.run_cli(["--sku", "1tb", "--json"])
        doc = json.loads(rendered)
        self.assertEqual(res_cli.data_gib, 911.0)
        self.assertEqual(doc["data_first_lba"], 10017666)
        self.assertEqual(doc["data_blocks"], 238820473)
        self.assertEqual(doc["data_end_lba"], 248838139)

    def test_256gb_sku_preset_explicit_and_automax(self) -> None:
        # Explicit 180 GiB matching ShengUfs/tests/EldenDataWindow.cpp test #2 (16 GiB root image)
        res_180 = layout.compute_layout(
            userdata_first=5972392,
            userdata_last=60899995,
            lun0_last_lba=60900000,
            root_image_bytes=16 * layout.GIB_BYTES,
            data_gib=180,
            log_reserve_mib=0,
            sku="256gb",
        )
        expected_pages = 180 * 262144
        expected_blocks = 1 + ((expected_pages + 32767) // 32768) + expected_pages
        self.assertEqual(res_180.data_blocks, expected_blocks)
        self.assertEqual(res_180.data_first_lba, 60899996 - expected_blocks)
        self.assertEqual(res_180.data_end_lba, 60899996)
        self.assertGreaterEqual(res_180.data_first_lba, 5972392 + 4194304 + 1024)
        # Prove old hardcoded 1 TB LBA 10017666 lies INSIDE the SHNGROOT region on 256 GB!
        self.assertLess(10017666, res_180.min_data_first_lba)
        self.assertGreater(res_180.data_first_lba, 10017666)

        # Auto-max on 256 GB preset (default 24B156 root image)
        res_auto, _ = layout.run_cli(["--sku", "256gb"])
        self.assertEqual(res_auto.data_sizing_mode, "auto-max")
        self.assertEqual(res_auto.data_gib, 194.0)
        self.assertEqual(res_auto.data_end_lba, 60899996)
        # Adding +1 GiB over auto-max MUST fail with overlap error
        with self.assertRaises(layout.LayoutError):
            layout.compute_layout(
                userdata_first=5972392,
                userdata_last=60899995,
                lun0_last_lba=60900000,
                root_image_bytes=layout.DEFAULT_ROOT_IMAGE_BYTES,
                data_gib=int(res_auto.data_gib) + 1,
                log_reserve_mib=0,
            )

    def test_512gb_sku_preset_explicit_and_automax(self) -> None:
        # Explicit 420 GiB matching ShengUfs/tests/EldenDataWindow.cpp test #3
        res_420 = layout.compute_layout(
            userdata_first=5972392,
            userdata_last=123399998,
            lun0_last_lba=123400000,
            root_image_bytes=16 * layout.GIB_BYTES,
            data_gib=420,
            log_reserve_mib=0,
            sku="512gb",
        )
        expected_pages = 420 * 262144
        expected_blocks = 1 + ((expected_pages + 32767) // 32768) + expected_pages
        self.assertEqual(res_420.data_blocks, expected_blocks)
        self.assertEqual(res_420.data_first_lba, 123399999 - expected_blocks)
        self.assertEqual(res_420.data_end_lba, 123399999)
        self.assertTrue(any("backup GPT gap" in w for w in res_420.warnings))

        # Auto-max on 512 GB preset
        res_auto, _ = layout.run_cli(["--sku", "512gb"])
        self.assertEqual(res_auto.data_gib, 432.0)
        self.assertEqual(res_auto.data_end_lba, 123399996)
        with self.assertRaises(layout.LayoutError):
            layout.compute_layout(
                userdata_first=5972392,
                userdata_last=123399995,
                lun0_last_lba=123400000,
                root_image_bytes=layout.DEFAULT_ROOT_IMAGE_BYTES,
                data_gib=int(res_auto.data_gib) + 1,
                log_reserve_mib=0,
            )

    def test_nonzero_log_reserve_1024(self) -> None:
        # Compare log-reserve=0 vs log-reserve=1024 on 256 GB with 180 GiB Data
        r0 = layout.compute_layout(
            userdata_first=5972392,
            userdata_last=60899995,
            lun0_last_lba=60900000,
            root_image_bytes=16 * layout.GIB_BYTES,
            data_gib=180,
            log_reserve_mib=0,
        )
        r1024 = layout.compute_layout(
            userdata_first=5972392,
            userdata_last=60899995,
            lun0_last_lba=60900000,
            root_image_bytes=16 * layout.GIB_BYTES,
            data_gib=180,
            log_reserve_mib=1024,
        )
        self.assertEqual(r1024.reserve_blocks, 262144)
        self.assertEqual(r1024.data_blocks, r0.data_blocks)
        self.assertEqual(r1024.data_end_lba, r0.data_end_lba - 262144)
        self.assertEqual(r1024.data_first_lba, r0.data_first_lba - 262144)
        self.assertIn("log-reserve=1024", r1024.recommended_boot_args)

        # On 1 TB with log-reserve=1024, auto-max drops from 911 GiB to 910 GiB
        r1tb_1024, _ = layout.run_cli(["--sku", "1tb", "--log-reserve-mib", "1024"])
        self.assertEqual(r1tb_1024.data_gib, 910.0)
        self.assertEqual(r1tb_1024.data_end_lba, 248838139 - 262144)
        # 911 GiB MUST fail when log-reserve=1024 pushes it into the guard band/root
        with self.assertRaises(layout.LayoutError):
            layout.run_cli(["--sku", "1tb", "--log-reserve-mib", "1024", "--data-gib", "911"])

    def test_automax_margin_gib(self) -> None:
        r0, _ = layout.run_cli(["--sku", "1tb", "--margin-gib", "0"])
        r1, _ = layout.run_cli(["--sku", "1tb", "--margin-gib", "1"])
        self.assertEqual(r0.data_gib, 911.0)
        self.assertEqual(r1.data_gib, 910.0)
        self.assertEqual(r1.data_sizing_mode, "auto-max-minus-1gib")

    def test_sgdisk_parser_and_cli(self) -> None:
        parsed = layout.parse_sgdisk_output(SAMPLE_SGDISK_1TB)
        self.assertEqual(parsed.source_format, "sgdisk")
        self.assertEqual(parsed.sector_size, 4096)
        self.assertEqual(parsed.lun0_last_lba, 248838143)
        self.assertEqual(parsed.first_usable_lba, 6)
        self.assertEqual(parsed.last_usable_lba, 248838138)
        self.assertEqual(parsed.target_partition.first_lba, 5972392)
        self.assertEqual(parsed.target_partition.last_lba, 248838138)

        with tempfile.TemporaryDirectory() as td:
            dump_path = Path(td) / "sgdisk.txt"
            dump_path.write_text(SAMPLE_SGDISK_1TB, encoding="utf-8")
            res, rendered = layout.run_cli(["--from-sgdisk", str(dump_path), "--json"])
            doc = json.loads(rendered)
            self.assertEqual(res.data_first_lba, 10017666)
            self.assertEqual(res.data_blocks, 238820473)
            self.assertEqual(doc["lun0_last_lba"], 248838143)

            # Also verify auto-detect --from-gpt
            res_auto, _ = layout.run_cli(["--from-gpt", str(dump_path)])
            self.assertEqual(res_auto.data_first_lba, 10017666)

    def test_parted_parsers_human_and_machine(self) -> None:
        p_human = layout.parse_parted_output(SAMPLE_PARTED_HUMAN_512GB)
        self.assertEqual(p_human.source_format, "parted")
        self.assertEqual(p_human.lun0_last_lba, 123400000)
        self.assertEqual(p_human.target_partition.first_lba, 5972392)
        self.assertEqual(p_human.target_partition.last_lba, 123399995)

        p_mach = layout.parse_parted_output(SAMPLE_PARTED_MACHINE_256GB)
        self.assertEqual(p_mach.source_format, "parted-machine")
        self.assertEqual(p_mach.lun0_last_lba, 60900000)
        self.assertEqual(p_mach.target_partition.first_lba, 5972392)
        self.assertEqual(p_mach.target_partition.last_lba, 60899995)

        with tempfile.TemporaryDirectory() as td:
            hp = Path(td) / "parted_human.txt"
            mp = Path(td) / "parted_mach.txt"
            hp.write_text(SAMPLE_PARTED_HUMAN_512GB, encoding="utf-8")
            mp.write_text(SAMPLE_PARTED_MACHINE_256GB, encoding="utf-8")
            r_h, _ = layout.run_cli(["--from-parted", str(hp)])
            r_m, _ = layout.run_cli(["--from-gpt", str(mp)])
            self.assertEqual(r_h.data_gib, 432.0)
            self.assertEqual(r_m.data_gib, 194.0)

    def test_parser_rejections(self) -> None:
        # 512-byte sectors rejected
        bad_512 = SAMPLE_SGDISK_1TB.replace("4096/4096 bytes", "512/512 bytes")
        with self.assertRaisesRegex(layout.LayoutError, "4096"):
            layout.parse_sgdisk_output(bad_512)

        # Missing userdata rejected
        no_ud = SAMPLE_SGDISK_1TB.replace("userdata", "otherdata")
        with self.assertRaisesRegex(layout.LayoutError, "not found"):
            layout.parse_sgdisk_output(no_ud)

        # Duplicate userdata rejected
        dup_ud = SAMPLE_SGDISK_1TB.replace("metadata", "userdata")
        with self.assertRaisesRegex(layout.LayoutError, "duplicate"):
            layout.parse_sgdisk_output(dup_ud)

        # Overlapping partitions rejected
        overlap = SAMPLE_SGDISK_1TB.replace("5874087", "5972392")
        with self.assertRaisesRegex(layout.LayoutError, "overlap"):
            layout.parse_sgdisk_output(overlap)

        # Non-sector parted units rejected
        bad_unit = SAMPLE_PARTED_HUMAN_512GB.replace("123400001s", "505GB")
        with self.assertRaisesRegex(layout.LayoutError, "unit s print"):
            layout.parse_parted_output(bad_unit)

        # Non-GPT parted table rejected
        bad_tbl = SAMPLE_PARTED_HUMAN_512GB.replace("Partition Table: gpt", "Partition Table: msdos")
        with self.assertRaisesRegex(layout.LayoutError, "gpt"):
            layout.parse_parted_output(bad_tbl)

    def test_guard_band_exact_boundary_and_rejections(self) -> None:
        """Exact mirror of EldenDataWindow.cpp section 7 boundary checks."""
        ud_first = 5972392
        ud_last = 60899995
        img_bytes = 16 * layout.GIB_BYTES
        img_blocks = img_bytes // 4096
        partition = ud_last - ud_first + 1
        max_window_blocks = partition - img_blocks - layout.GUARD_BLOCKS

        # Find exact page count whose persist_window_blocks(pages) == max_window_blocks (or closest <=).
        pages = max_window_blocks - 1 - layout.persist_bitmap_blocks(max_window_blocks)
        while layout.persist_window_blocks(pages) < max_window_blocks:
            pages += 1
        while layout.persist_window_blocks(pages) > max_window_blocks:
            pages -= 1

        # Exact boundary (or 0 blocks spare) succeeds
        res = layout.compute_layout(
            userdata_first=ud_first,
            userdata_last=ud_last,
            root_image_bytes=img_bytes,
            log_reserve_mib=0,
            data_pages=pages,
        )
        self.assertGreaterEqual(res.data_first_lba, ud_first + img_blocks + layout.GUARD_BLOCKS)

        # +1 page crosses into the 4 MiB guard band -> MUST reject
        with self.assertRaisesRegex(layout.LayoutError, "overlaps SHNGROOT"):
            layout.compute_layout(
                userdata_first=ud_first,
                userdata_last=ud_last,
                root_image_bytes=img_bytes,
                log_reserve_mib=0,
                data_pages=pages + 1,
            )

        # Non-zero reserve pushing window into guard band -> MUST reject
        with self.assertRaisesRegex(layout.LayoutError, "overlaps SHNGROOT"):
            layout.compute_layout(
                userdata_first=ud_first,
                userdata_last=ud_last,
                root_image_bytes=img_bytes,
                log_reserve_mib=1,
                data_pages=pages,
            )

    def test_invalid_bounds_and_parameters_rejected(self) -> None:
        # Unaligned root_image_bytes
        with self.assertRaisesRegex(layout.LayoutError, "multiple of 4096"):
            layout.compute_layout(
                userdata_first=5972392,
                userdata_last=60899995,
                root_image_bytes=16 * layout.GIB_BYTES + 1,
                data_gib=100,
            )
        # Zero root_image_bytes
        with self.assertRaises(layout.LayoutError):
            layout.compute_layout(
                userdata_first=5972392,
                userdata_last=60899995,
                root_image_bytes=0,
                data_gib=100,
            )
        # Inverted partition bounds
        with self.assertRaises(layout.LayoutError):
            layout.compute_layout(
                userdata_first=60899995,
                userdata_last=5972392,
                root_image_bytes=16 * layout.GIB_BYTES,
                data_gib=100,
            )
        # 32-bit SCSI LBA overflow (0xFFFFFFFF rejected, matching EldenDataWindow.h:82)
        with self.assertRaises(layout.LayoutError):
            layout.compute_layout(
                userdata_first=5972392,
                userdata_last=0xFFFFFFFF,
                root_image_bytes=16 * layout.GIB_BYTES,
                data_gib=100,
            )
        # lun0_last_lba <= userdata_last
        with self.assertRaises(layout.LayoutError):
            layout.compute_layout(
                userdata_first=5972392,
                userdata_last=60899995,
                lun0_last_lba=60899995,
                root_image_bytes=16 * layout.GIB_BYTES,
                data_gib=100,
            )
        # log_reserve_mib out of range
        with self.assertRaises(layout.LayoutError):
            layout.compute_layout(
                userdata_first=5972392,
                userdata_last=60899995,
                root_image_bytes=16 * layout.GIB_BYTES,
                log_reserve_mib=-1,
                data_gib=100,
            )
        with self.assertRaises(layout.LayoutError):
            layout.compute_layout(
                userdata_first=5972392,
                userdata_last=60899995,
                root_image_bytes=16 * layout.GIB_BYTES,
                log_reserve_mib=16385,
                data_gib=100,
            )
        # Root image larger than partition
        with self.assertRaises(layout.LayoutError):
            layout.compute_layout(
                userdata_first=5972392,
                userdata_last=5972392 + 4096,
                root_image_bytes=16 * layout.GIB_BYTES,
                data_gib=3,
            )
        # data_gib outside 3..1024
        with self.assertRaises(layout.LayoutError):
            layout.compute_layout(
                userdata_first=5972392,
                userdata_last=60899995,
                root_image_bytes=16 * layout.GIB_BYTES,
                data_gib=2,
            )

    def test_root_image_json_and_subprocess_cli(self) -> None:
        script = Path(__file__).resolve().parent / "calc_sku_layout.py"
        with tempfile.TemporaryDirectory() as td:
            meta = Path(td) / "userdata-root.json"
            meta.write_text(json.dumps({"image_bytes": 16256073728}), encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(script), "--sku", "1tb", "--root-image-json", str(meta), "--json"],
                capture_output=True,
                text=True,
                check=True,
            )
            doc = json.loads(proc.stdout)
            self.assertEqual(doc["data_first_lba"], 10017666)
            self.assertEqual(doc["data_blocks"], 238820473)

            # Human-readable invocation succeeds and displays key fields
            proc_hr = subprocess.run(
                [sys.executable, str(script), "--sku", "512gb"],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("TB322FC (elden) UFS LUN 0 Multi-SKU Provisioning Layout", proc_hr.stdout)
            self.assertIn("data-persist=2", proc_hr.stdout)
            self.assertIn("Safety Checklist:", proc_hr.stdout)

            # Invalid invocation returns non-zero exit code
            proc_bad = subprocess.run(
                [sys.executable, str(script), "--sku", "256gb", "--data-gib", "500"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc_bad.returncode, 2)
            self.assertIn("ERROR:", proc_bad.stderr)


if __name__ == "__main__":
    unittest.main()

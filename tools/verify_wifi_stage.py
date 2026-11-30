#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify a local stable Wi-Fi archive pin and its matching staged board source.

A source-only checkout cannot infer provenance of a mutable external .a file.
Require an explicit known-good SHA-256 when overriding the archive, and refuse
mixing that archive with a different staged driver adapter. Never alter the
archive or replace the adapter automatically.
"""
from __future__ import annotations
import argparse
import hashlib
import json
import re
from pathlib import Path


def check_wifi_stage(repo: Path, board: Path, archive: Path, expected: str, apply: bool=False):
    archive=archive.resolve(strict=True)
    if not archive.is_file() or not re.fullmatch(r'[0-9a-fA-F]{64}',expected):
        raise ValueError('Wi-Fi archive and explicit SHA-256 pin required')
    actual=hashlib.sha256(archive.read_bytes()).hexdigest()
    if actual!=expected.lower():raise ValueError('Wi-Fi archive SHA-256 differs from selected stable build')
    reference=repo/'drivers/wifi/EldenWifi24B156/EldenWifi24B156.cpp'
    source=board/'package/EldenWifi24B156/EldenWifi24B156.cpp'
    if reference.read_bytes()!=source.read_bytes():
        raise ValueError('staged Wi-Fi adapter differs from this source checkout; use matching source and archive')
    config=board/'configs/elden-ufs_ipados27_display_defconfig'
    old=config.read_text()
    # Match only the two archive path references, not library or linker names.
    patched,n=re.subn(r'[^\s\",]+/libEldenAth12kPeach-24b156\.a',lambda _m:str(archive),old)
    if n!=2:raise ValueError(f'expected exactly two Wi-Fi archive references, got {n}')
    if apply and patched!=old:config.write_text(patched)
    return {'archive_sha256':actual,'adapter_source_sha256':hashlib.sha256(source.read_bytes()).hexdigest(),'reference_count':n}


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--repo',type=Path,default=Path(__file__).resolve().parents[1]);p.add_argument('--board',type=Path,required=True);p.add_argument('--archive',type=Path,required=True);p.add_argument('--sha256',required=True);p.add_argument('--apply',action='store_true');p.add_argument('--report',type=Path);a=p.parse_args()
    try:r=check_wifi_stage(a.repo,a.board,a.archive,a.sha256,a.apply)
    except (OSError,ValueError) as e:p.error(str(e))
    if a.report:a.report.write_text(json.dumps(r,indent=2)+'\n')
    print('PASS: Wi-Fi archive and staged adapter provenance verified')
if __name__=='__main__':main()

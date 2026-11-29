#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify reviewed root/lock GOT bindings in the prelinked 24B156 kernelcache."""

import hashlib
import json
from pathlib import Path
import sys

for _cand in (Path(__file__).resolve().parents[1] / 'unixnu/kits/XnuPrelink', Path(__file__).resolve().parents[2] / 'kits/XnuPrelink'):
    if _cand.is_dir():
        sys.path.insert(0, str(_cand))
        break
from kc_image import Image

DONOR_SHA256 = '26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4'

GOT_CHECKS = (
    ('com.apple.filesystems.apfs', 0xfffffe00084ba2f0, '_lck_rw_gate_close', 1),
    ('com.apple.filesystems.apfs', 0xfffffe00084bace8, '_rootdev', 0),
    ('com.apple.security.sandbox', 0xfffffe00084a8288, '_rootdev', 0),
)

REVIEWED_FUNCS = (
    ('0xfffffe000ada0df0', '_lck_rw_gate_try_close'),
    ('0xfffffe000ada0f24', '_lck_rw_gate_close'),
)


def main(donor_path, candidate_path, map_path):
    donor = donor_path.read_bytes()
    if hashlib.sha256(donor).hexdigest() != DONOR_SHA256:
        raise ValueError('Unqualified donor kernelcache')
    candidate = candidate_path.read_bytes()
    kmap = json.loads(map_path.read_text())

    stock = Image(donor)
    cache = Image(candidate)
    kern = Image(candidate, cache.entries['com.apple.kernel'][1])
    fixups = cache.fixups()

    sym_addrs = {}
    for addr, names in kern.symbols().items():
        for name in names:
            sym_addrs.setdefault(name, []).append(addr)

    for owner, stock_site, sym, expect_auth in GOT_CHECKS:
        addrs = sym_addrs.get(sym, [])
        if len(addrs) != 1:
            raise ValueError(f'Expected unique native symbol {sym}, found {addrs}')
        expected_target = addrs[0]
        slide = cache.entries[owner][0] - stock.entries[owner][0]
        site = stock_site + slide
        if site not in fixups:
            raise ValueError(f'Missing chained fixup at {site:#x} ({owner} -> {sym})')
        target, auth, *_ = fixups[site]
        if target != expected_target or auth != expect_auth:
            raise ValueError(
                f'Bad root binding at {site:#x}: got target={target:#x} auth={auth}, '
                f'expected target={expected_target:#x} auth={expect_auth} ({sym})'
            )
        print(f'{site:#x} -> {target:#x} {sym}')

    funcs = kmap.get('functions', {})
    for stock_va, sym in REVIEWED_FUNCS:
        entry = funcs.get(stock_va)
        if not entry or entry.get('name') != sym or entry.get('how') != 'reviewed':
            raise ValueError(f'Missing reviewed function mapping {stock_va} -> {sym}: {entry}')
        print(f'{stock_va} -> {sym} (reviewed)')


if __name__ == '__main__':
    main(*(Path(arg) for arg in sys.argv[1:]))

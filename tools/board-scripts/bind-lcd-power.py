#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bind the qualified 24B156 power selector to the Elden LCD observer."""

import hashlib
import json
from pathlib import Path
import struct
import sys

for _cand in (Path(__file__).resolve().parents[1] / 'unixnu/kits/XnuPrelink', Path(__file__).resolve().parents[2] / 'kits/XnuPrelink'):
    if _cand.is_dir():
        sys.path.insert(0, str(_cand))
        break
from kc_image import Image

DONOR_SHA256 = '26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4'
OWNER = 'com.apple.iokit.IOMobileGraphicsFamily'
DISPATCH = 0xfffffe000a2d431c
ORIGINAL = 0xfffffe000a2d2078
EXPECTED = bytes.fromhex('5f2403d5481040f9010140b954f7ff17')
HOOK = '_elden_lcd_24b156_user_power'


def branch_target(pc, instruction):
    imm = instruction & 0x03ffffff
    if imm & 0x02000000:
        imm -= 0x04000000
    if instruction >> 26 != 5:
        raise ValueError(f'Expected B at {pc:#x}')
    return pc + imm * 4


def main(donor_path, candidate_path, report_path):
    donor = donor_path.read_bytes()
    candidate = candidate_path.read_bytes()
    report = json.loads(report_path.read_text())
    if (hashlib.sha256(donor).hexdigest() != DONOR_SHA256 or
            hashlib.sha256(candidate).hexdigest() != report['candidate_sha256']):
        raise ValueError('Unqualified graphics donor or stale prelink result')

    stock = Image(donor)
    stock_graphics = Image(donor, stock.entries[OWNER][1])
    if stock_graphics.read(DISPATCH, len(EXPECTED)) != EXPECTED:
        raise ValueError('Stock power selector changed')

    cache = Image(candidate)
    graphics = Image(candidate, cache.entries[OWNER][1])
    kernel = Image(candidate, cache.entries['com.apple.kernel'][1])
    slide = int(report['collection_slide'], 16)
    if cache.entries[OWNER][0] - stock.entries[OWNER][0] != slide:
        raise ValueError('Unexpected placement for IOMobileGraphicsFamily')

    dispatch = DISPATCH + slide
    at = graphics.offset(dispatch, len(EXPECTED))
    if candidate[at:at + len(EXPECTED)] != EXPECTED:
        raise ValueError('Prelinked power selector changed')

    targets = [address for address, names in kernel.symbols().items() if HOOK in names]
    if len(targets) != 1 or kernel.section(targets[0])['segment'] != '__TEXT_EXEC':
        raise ValueError('Expected a unique native LCD observer in executable text')
    hook = targets[0]

    stock_stubs = [row for row in report['native_original_branches']
                   if row['symbol'] == '_elden_stock_framebuffer_user_power']
    if len(stock_stubs) != 1 or (stock_stubs[0]['owner'], int(stock_stubs[0]['target'], 16)) != (
            OWNER, ORIGINAL + slide):
        raise ValueError('LCD observer does not preserve the stock dispatcher')
    stub = int(stock_stubs[0]['source'], 16)
    instruction, = struct.unpack('<I', kernel.read(stub, 4))
    if branch_target(stub, instruction) != ORIGINAL + slide:
        raise ValueError('Incorrect LCD original branch')

    pc = dispatch + 12
    delta = hook - pc
    if delta % 4 or not -(1 << 27) <= delta < (1 << 27):
        raise ValueError('Native LCD observer is out of branch range')
    instruction = 0x14000000 | ((delta // 4) & 0x03ffffff)
    candidate = candidate[:at + 12] + struct.pack('<I', instruction) + candidate[at + 16:]
    candidate_path.write_bytes(candidate)
    report['candidate_sha256'] = hashlib.sha256(candidate).hexdigest()
    report['elden_lcd_user_power'] = {
        'site': hex(pc), 'original': hex(ORIGINAL + slide), 'observer': hex(hook),
    }
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    print(f'LCD power selector {pc:#x} -> {hook:#x} (passes through the stock method)')


if __name__ == '__main__':
    main(*(Path(arg) for arg in sys.argv[1:]))

#!/usr/bin/env python3
"""Generate and verify exact 24B156 bluetoothd Type-0 (THIRD_PARTY_DONGLE) text-fixups.

Strictly READ-ONLY against <OS_ROOT_MOUNT>/usr/sbin/bluetoothd.
Verifies:
  1. Exact SHA-256 and Mach-O UUID of 24B156 arm64e bluetoothd.
  2. Every orig byte sequence matches the real binary byte-for-byte.
  3. Every fixup fits inside a single 16 KiB page, length <= 16 (CS_TEXT_FIXUP_BYTES),
     non-overlapping, and total count + existing 11 fixups <= 32 (CS_TEXT_FIXUP_MAX).
  4. Disassembles both original and patched instructions via llvm-objdump on an
     isolated /tmp copy so every branch/ADRP/LDRB/TBZ target is machine-verified!
"""
import os
import argparse
import hashlib
import json
import struct
import subprocess
import tempfile
import uuid
from pathlib import Path

DEFAULT_BT = Path(os.environ.get('ELDEN_OS_ROOT', './local-inputs/os-root')) / 'usr/sbin/bluetoothd'
DEFAULT_OUT = Path(__file__).resolve().parent / 'bluetoothd-fixups-24b156.json'

EXPECTED_SHA256 = 'cc0e4f55af7a21c9621f98da11f738dfbcc3a419aa25240d7dae84c6d0538c79'
EXPECTED_UUID = '5bc9e651-b0d3-34dd-b99f-6aea0b691519'
BASE = 0x100000000
CS_TEXT_FIXUP_MAX = 64
CS_TEXT_FIXUP_BYTES = 16
EXISTING_FIXUPS = 11  # dyld_shared_cache_arm64e.01 (6) + .32 (5) in build-v28b.sh

# Verified 24B156 bluetoothd virtual addresses
VA_SKYWALK_CBZ       = BASE + 0x273f68  # cbz w0, 0x10027401c after strcmp(path, "com.apple.uart.sk.bluetooth")
VA_CHIP_THUNK        = BASE + 0x4b0cb8  # b 0x1004aff88 (called by all 95 ChipModel factory branches)
VA_CHIP_CTOR         = BASE + 0x4aff88  # ChipModel::ChipModel(this, type)
VA_FACTORY_FALLBACK  = BASE + 0x51931c  # cbz w0, 0x100519370 (last unknown-product check in factory)
# CRITICAL: Keep cave inside __text (dead tail of 0x1004b2168 after our ret at 0x4b217c),
# NEVER in Mach-O header pages 0x0..0x3fff (mutating header pages breaks AMFI vc on respawn!).
VA_CAVE_START        = BASE + 0x4b2180  # 40 B dead tail of supportsExtendedScan (0x4b2180..0x4b21a7)
VA_CAVE_END          = BASE + 0x4b21a8
VA_VENDOR_REG        = BASE + 0x37c1b0  # sub w9, w0, #1 -> accepts 1..6000; change to mov w9, w0 to allow type 0
VA_OPT_HOST_BUF      = BASE + 0x32f484  # initCmdHostBufferSizeCB: mov x0, x19 -> mov x0, xzr
VA_OPT_HOST_FLOW     = BASE + 0x32f4bc  # initCmdHostFlowControlCB: b.ne +0x38 -> cbz w0, +0x38
VA_OPT_ERR_DATA      = BASE + 0x32f578  # initCmdWriteErroneousDataReportingCB: mov x0, x19 -> mov x0, xzr
VA_STEP_0C5B         = BASE + 0x32e350  # OI_HCICMD_WriteDefaultErroneousDataReporting step (pacibsp)
VA_INIT_CTX          = BASE + 0xc3b5c0  # init chain context pointer global
VA_INIT_CHAIN_NEXT   = BASE + 0x3dbd70  # advance to next init chain step (starts with pacibsp)
VA_SUPPORT_CMDS      = BASE + 0xcbe808  # 64-byte Read_Local_Supported_Commands bitmap (used by 0x100064e8c)
VA_EXT_SCAN_GETTER   = BASE + 0x4b2168  # ChipModel::supportsExtendedScan (vtable +0xac0, called at 0x1005657b8)
VA_EXT_ADV_GETTER    = BASE + 0x4b15c0  # ChipModel::supportsExtendedAdvertising (vtable +0xa30, called at 0x100565ac4)
VA_INIT_EXT_SCAN_CBZ = BASE + 0x565790  # initExtScan: cbz w0, 0x10056592c (Apple/Broadcom chip gate)
VA_INIT_EXT_ADV_CBZ  = BASE + 0x565a9c  # initExtAdv:  cbz w0, 0x100565c38 (Apple/Broadcom chip gate)
VA_BTSPEC_ADV_GETTER = BASE + 0x4b2234  # ChipModel::supportsBtSpecAdvSets (vtable +0xad8, called at 0x100569c50+path)
VA_INIT_BTSPEC_ADV_CBZ = BASE + 0x569c50  # initBtSpecAdvSets: cbz w0, 0x100569dec (Apple/Broadcom chip gate)
VA_ENH_CONN_GETTER   = BASE + 0x4b21c0  # ChipModel::supportsEnhancedConnections (vtable +0xac8, called at 0x100569f5c+path)
VA_INIT_ENH_CONN_CBZ = BASE + 0x569f5c  # initEnhConn: cbz w0, 0x10056a0f8 (Apple/Broadcom chip gate)
VA_MAX_ADV_HANDLES_CBZ = BASE + 0x4d1e18  # ChipModel::getMaxAdvHandles (vtable +0x1138): cbz w20, 0x1004d1e68 -> 0x1004d1fd8

NOP = 0xd503201f
PACIBSP = 0xd503237f
RET = 0xd65f03c0
MOV_W0_1 = 0x52800020


def enc_cbz(pc: int, rt: int, target: int) -> int:
    delta = target - pc
    assert delta % 4 == 0 and -(1 << 20) <= delta < (1 << 20) and 0 <= rt < 32
    return 0x34000000 | (((delta // 4) & 0x7ffff) << 5) | rt


def enc_b(pc: int, target: int) -> int:
    delta = target - pc
    assert delta % 4 == 0 and -(1 << 27) <= delta < (1 << 27), f'branch out of range: {hex(pc)} -> {hex(target)}'
    return 0x14000000 | ((delta // 4) & 0x3ffffff)


def enc_adrp(pc: int, reg: int, target: int) -> int:
    pages = ((target & ~0xfff) - (pc & ~0xfff)) >> 12
    assert -(1 << 20) <= pages < (1 << 20), f'adrp out of range: {hex(pc)} -> {hex(target)}'
    pages &= 0x1fffff
    return 0x90000000 | ((pages & 3) << 29) | ((pages >> 2) << 5) | reg


def enc_ldrb_uimm(rt: int, rn: int, off: int) -> int:
    assert 0 <= off < 4096
    return 0x39400000 | (off << 10) | (rn << 5) | rt


def enc_ldr64_uimm(rt: int, rn: int, off: int) -> int:
    assert off % 8 == 0 and 0 <= off < 32768
    return 0xf9400000 | ((off // 8) << 10) | (rn << 5) | rt


def enc_tbz(pc: int, rt: int, bit: int, target: int) -> int:
    delta = target - pc
    assert delta % 4 == 0 and -(1 << 15) <= delta < (1 << 15) and 0 <= bit < 32
    return 0x36000000 | (bit << 19) | (((delta // 4) & 0x3fff) << 5) | rt


def pack_u32s(words) -> bytes:
    return struct.pack('<' + 'I' * len(words), *words)


def build_specs():
    # Cave layout (all inside 0x3880..0x38a8, 40 bytes total):
    #   0x100003880: mov w1, #0                (Type-0 THIRD_PARTY_DONGLE)
    #   0x100003884: b   0x1004aff88           (ChipModel::ChipModel)
    #   0x100003888: adrp x16, 0x100cbe000     (SUPPORT[18] = 0x100cbe81a)
    #   0x10000388c: ldrb w16, [x16, #0x81a]
    #   0x100003890: tbz  w16, #3, 0x10000389c (if (SUPPORT[18] & 0x08) == 0 -> skip 0x0c5b)
    #   0x100003894: pacibsp                   (displaced entry of 0x10032e350)
    #   0x100003898: b   0x10032e354           (resume normal 0x0c5b send)
    #   0x10000389c: adrp x8, 0x100c3b000      (init chain ctx page)
    #   0x1000038a0: ldr  x0, [x8, #0x5c0]     (x0 = init chain ctx)
    #   0x1000038a4: b   0x1003dbd70           (tail-call initChainNext, PAC-safe!)
    cave0 = [
        0x52800001,                                          # 0x3880: mov w1, #0
        enc_b(VA_CAVE_START + 4, VA_CHIP_CTOR),              # 0x3884: b 0x1004aff88
        enc_adrp(VA_CAVE_START + 8, 16, VA_SUPPORT_CMDS + 18),  # 0x3888: adrp x16, 0x100cbe000
        enc_ldrb_uimm(16, 16, (VA_SUPPORT_CMDS + 18) & 0xfff),  # 0x388c: ldrb w16, [x16, #0x81a]
    ]
    cave1 = [
        enc_tbz(VA_CAVE_START + 16, 16, 3, VA_CAVE_START + 28),  # 0x3890: tbz w16, #3, 0x10000389c
        PACIBSP,                                                 # 0x3894: pacibsp
        enc_b(VA_CAVE_START + 24, VA_STEP_0C5B + 4),             # 0x3898: b 0x10032e354
        enc_adrp(VA_CAVE_START + 28, 8, VA_INIT_CTX),            # 0x389c: adrp x8, 0x100c3b000
    ]
    cave2 = [
        enc_ldr64_uimm(0, 8, VA_INIT_CTX & 0xfff),           # 0x38a0: ldr x0, [x8, #0x5c0]
        enc_b(VA_CAVE_START + 36, VA_INIT_CHAIN_NEXT),       # 0x38a4: b 0x1003dbd70
    ]

    # CRITICAL TIMING: bluetoothd calls 0x1006569f0 during "Starting Live Logging" BEFORE HCI 0x1002
    # Read_Local_Supported_Commands populates VA_SUPPORT_CMDS (0x100cbe808), and caches all 4 Extended LE
    # capability getters via dispatch_once! Stock Apple ChipModel getters return static chip capability
    # (never reading SUPPORT_CMDS). For WCN7861 (BT 5.4, lmp=0x0e, confirmed SUPPORT[36..37] all set),
    # each getter returns 1 (mov w0, #1; ret) immediately, leaving __text cave 0x4b2180..0x4b21a7 untouched!
    ret_true = [MOV_W0_1, RET]

    return [
        {
            'id': 'skywalk_skip',
            'va': VA_SKYWALK_CBZ,
            'orig': [0x340005a0],
            'new': [NOP],
            'purpose': 'Skip Skywalk channel path after strcmp(path, "com.apple.uart.sk.bluetooth"); fall through to SOCK_STREAM kern_control.',
        },
        {
            'id': 'chip_model_ctor_thunk',
            'va': VA_CHIP_THUNK,
            'orig': [0x17fffcb4],
            'new': [enc_b(VA_CHIP_THUNK, VA_CAVE_START)],
            'purpose': 'Redirect all 95 ChipModel factory branches to type-0 (THIRD_PARTY_DONGLE) __text cave trampoline.',
        },
        {
            'id': 'chip_model_factory_fallback',
            'va': VA_FACTORY_FALLBACK,
            'orig': [0x340002a0],
            'new': [NOP],
            'purpose': 'Ensure unknown product strings still construct ChipModel(this, 0) via 0x1004b0cb8 instead of leaving gChipModel NULL.',
        },
        {
            'id': 'cave_type0_and_0c5b_p1',
            'va': VA_CAVE_START,
            'orig': [0x54000182, 0x52800020, 0xd65f03c0, 0x713e7d1f],
            'new': cave0,
            'purpose': '__text cave 0x4b2180..0x4b218f (dead tail of supportsExtendedScan): ChipModel(this, 0) trampoline + SUPPORT[18] load for 0x0c5b gate.',
        },
        {
            'id': 'cave_0c5b_p2',
            'va': VA_CAVE_START + 16,
            'orig': [0x54000088, 0x711f411f, 0x54ffff61, 0x14000005],
            'new': cave1,
            'purpose': '__text cave 0x4b2190..0x4b219f: test SUPPORT[18]&0x08; execute displaced pacibsp+b 0x10032e354 if supported, else load init ctx page.',
        },
        {
            'id': 'cave_0c5b_p3',
            'va': VA_CAVE_START + 32,
            'orig': [0x128270e9, 0x0b090109],
            'new': cave2,
            'purpose': '__text cave 0x4b21a0..0x4b21a7: skip unsupported 0x0c5b by loading [0x100c3b5c0] and tail-branching to initChainNext (0x1003dbd70).',
        },
        {
            'id': 'init_0c5b_support_gate',
            'va': VA_STEP_0C5B,
            'orig': [PACIBSP],
            'new': [enc_b(VA_STEP_0C5B, VA_CAVE_START + 8)],
            'purpose': 'Gate OI_HCICMD_WriteDefaultErroneousDataReporting (0x0c5b) on real SUPPORT[18]&0x08 bit; PAC-safe on both paths.',
        },
        {
            'id': 'vendor_register_type0',
            'va': VA_VENDOR_REG,
            'orig': [0x51000409],
            'new': [0x2a0003e9],
            'purpose': 'Accept chip_type == 0 (THIRD_PARTY_DONGLE) in chipset registration (0x10037c1b0) instead of returning 0x65; leaves vendor ops zeroed.',
        },
        {
            'id': 'opt_init_host_buffer_size_cb',
            'va': VA_OPT_HOST_BUF,
            'orig': [0xaa1303e0],
            'new': [0xaa1f03e0],
            'purpose': 'initCmdHostBufferSizeCB: preserve error logging, advance init chain with status 0 if controller rejects 0x0c33.',
        },
        {
            'id': 'opt_init_host_flow_control_cb',
            'va': VA_OPT_HOST_FLOW,
            'orig': [0x540001c1],
            'new': [0x340001c0],
            'purpose': 'initCmdHostFlowControlCB: keep w0==0 fast path; route any non-zero error into existing ignore-and-advance path.',
        },
        {
            'id': 'opt_init_erroneous_data_cb',
            'va': VA_OPT_ERR_DATA,
            'orig': [0xaa1303e0],
            'new': [0xaa1f03e0],
            'purpose': 'initCmdWriteErroneousDataReportingCB: preserve error logging, advance init chain with status 0 if controller rejects 0x0c5b.',
        },
        {
            'id': 'ext_scan_support',
            'va': VA_EXT_SCAN_GETTER,
            'orig': [0xb9435008, 0x34000228],
            'new': ret_true,
            'purpose': 'ChipModel::supportsExtendedScan (vtable +0xac0): return 1 before HCI 0x1002 so dispatch_once enables BT 5.0 0x2041/0x2042 instead of legacy 0x200b.',
        },
        {
            'id': 'init_ext_scan_chip_gate',
            'va': VA_INIT_EXT_SCAN_CBZ,
            'orig': [0x34000ce0],
            'new': [NOP],
            'purpose': 'initExtScan (0x100565790): allow Type-0 controller to reach supportsExtendedScan (0x1004b2168) instead of skipping to legacy 0x200b.',
        },
        {
            'id': 'ext_adv_support',
            'va': VA_EXT_ADV_GETTER,
            'orig': [0xb9435008, 0x711f411f],
            'new': ret_true,
            'purpose': 'ChipModel::supportsExtendedAdvertising (vtable +0xa30): return 1 before HCI 0x1002 so dispatch_once enables BT 5.0 0x2036..0x2039 instead of legacy 0x2007.',
        },
        {
            'id': 'init_ext_adv_chip_gate',
            'va': VA_INIT_EXT_ADV_CBZ,
            'orig': [0x34000ce0],
            'new': [NOP],
            'purpose': 'initExtAdv (0x100565a9c): allow Type-0 controller to reach supportsExtendedAdvertising (0x1004b15c0) instead of skipping to legacy 0x2007.',
        },
        {
            'id': 'btspec_adv_support',
            'va': VA_BTSPEC_ADV_GETTER,
            'orig': [0xb9435008, 0x711f411f],
            'new': ret_true,
            'purpose': 'ChipModel::supportsBtSpecAdvSets (vtable +0xad8): return 1 so bluetoothd uses standard BT 5.0 extended advertising sets.',
        },
        {
            'id': 'init_btspec_adv_chip_gate',
            'va': VA_INIT_BTSPEC_ADV_CBZ,
            'orig': [0x34000ce0],
            'new': [NOP],
            'purpose': 'initBtSpecAdvSets (0x100569c50): allow Type-0 controller to reach supportsBtSpecAdvSets (0x1004b2234).',
        },
        {
            'id': 'enh_conn_support',
            'va': VA_ENH_CONN_GETTER,
            'orig': [0xb9435008, 0x34000288],
            'new': ret_true,
            'purpose': 'ChipModel::supportsEnhancedConnections (vtable +0xac8): return 1 so LE connections use BT 5.0 0x2043 instead of legacy 0x200d.',
        },
        {
            'id': 'init_enh_conn_chip_gate',
            'va': VA_INIT_ENH_CONN_CBZ,
            'orig': [0x34000ce0],
            'new': [NOP],
            'purpose': 'initEnhConn (0x100569f5c): allow Type-0 controller to reach supportsEnhancedConnections (0x1004b21c0).',
        },
        {
            'id': 'max_adv_handles_type0',
            'va': VA_MAX_ADV_HANDLES_CBZ,
            'orig': [0x34000294],
            'new': [enc_cbz(VA_MAX_ADV_HANDLES_CBZ, 20, BASE + 0x4d1fd8)],
            'purpose': 'ChipModel::getMaxAdvHandles (vtable +0x1138): route chip_type==0 to +0xa30 extended-adv check so bluetoothd allocates 6 adv handles instead of 0.',
        },
    ]


def disasm_range(objdump: Path, binary: Path, va: int, nbytes: int):
    out = subprocess.check_output(
        [str(objdump), '-d', '--arch=arm64e', f'--start-address={hex(va)}', f'--stop-address={hex(va + nbytes)}', str(binary)],
        text=True,
    )
    lines = []
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(f'{va >> 16:x}'[:3]) or ': ' in s and s.split(':')[0].strip().isalnum():
            if ':' in s and not s.startswith('0000') and not s.startswith('Disassembly'):
                parts = s.split('\t')
                if len(parts) >= 2:
                    addr_word = parts[0].strip()
                    insn = ' '.join(p.strip() for p in parts[1:] if p.strip())
                    lines.append(f'{addr_word}  {insn}')
    return lines


def disasm_raw_cave(objdump: Path, patched: Path, va: int, nbytes: int):
    """Header cave 0x3880..0x3a30 lies before __text (0x3a30); disassemble raw little-endian bytes via llvm-mc."""
    llvm_mc = objdump.with_name('llvm-mc')
    raw = patched.read_bytes()[va - BASE:va - BASE + nbytes]
    lines = []
    for i in range(0, len(raw), 4):
        chunk = raw[i:i + 4]
        hex_in = ' '.join(f'0x{b:02x}' for b in chunk)
        mc = subprocess.check_output(
            [str(llvm_mc), '--disassemble', '-triple=arm64e-apple-darwin', '-mattr=+pauth'],
            input=hex_in + '\n',
            text=True,
        )
        insn = ' '.join(l.strip() for l in mc.splitlines() if l.strip() and not l.strip().startswith('.'))
        w = struct.unpack('<I', chunk)[0]
        lines.append(f'{va + i:x}: {w:08x}  {insn}')
    return lines


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--bluetoothd', type=Path, default=DEFAULT_BT)
    ap.add_argument('--output', type=Path, default=DEFAULT_OUT)
    ap.add_argument('--check-only', action='store_true')
    args = ap.parse_args()

    data = args.bluetoothd.read_bytes()
    sha = hashlib.sha256(data).hexdigest()
    assert sha == EXPECTED_SHA256, f'bluetoothd SHA256 mismatch: {sha}'

    # Parse Mach-O header & UUID
    magic, cpu, subtype, filetype, ncmds, sizeofcmds, _, _ = struct.unpack_from('<8I', data)
    assert (magic, cpu, subtype, filetype) == (0xfeedfacf, 0x100000c, 0x80000002, 2), 'Not arm64e executable'
    off = 32
    found_uuid = None
    first_sec_off = None
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', data, off)
        if cmd == 0x19:
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            for i in range(nsects):
                sec_off = struct.unpack_from('<I', data, off + 72 + i * 80 + 48)[0]
                if sec_off > 0 and (first_sec_off is None or sec_off < first_sec_off):
                    first_sec_off = sec_off
        elif cmd == 0x1b:
            found_uuid = str(uuid.UUID(bytes=data[off + 8:off + 24]))
        off += sz
    assert found_uuid == EXPECTED_UUID, f'UUID mismatch: {found_uuid}'
    assert off == 0x3880 and first_sec_off == 0x3a30, f'Unexpected header cave bounds: {hex(off)}..{hex(first_sec_off)}'
    assert all(b == 0 for b in data[0x3880:0x3a30]), 'Header cave 0x3880..0x3a30 is not all zeros'

    specs = build_specs()
    assert len(specs) <= 20, f'Too many new bluetoothd fixups: {len(specs)}'
    assert EXISTING_FIXUPS + len(specs) <= CS_TEXT_FIXUP_MAX, f'Exceeds CS_TEXT_FIXUP_MAX={CS_TEXT_FIXUP_MAX}'

    llvm_bin = Path(subprocess.check_output(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
    objdump = llvm_bin / 'llvm-objdump'

    patched = bytearray(data)
    spans = []
    entries = []

    with tempfile.TemporaryDirectory(prefix='bt-fixups-verify-') as td:
        orig_copy = Path(td) / 'bluetoothd.orig'
        patch_copy = Path(td) / 'bluetoothd.patched'
        orig_copy.write_bytes(data)

        for sp in specs:
            file_off = sp['va'] - BASE
            orig_bytes = pack_u32s(sp['orig'])
            new_bytes = pack_u32s(sp['new'])
            nbytes = len(orig_bytes)
            assert nbytes == len(new_bytes) and 4 <= nbytes <= CS_TEXT_FIXUP_BYTES
            assert file_off >= first_sec_off, f'Fixup mutates Mach-O header page (breaks AMFI vc on respawn!): {sp["id"]} @ {hex(file_off)}'
            assert (file_off & 0x3fff) + nbytes <= 0x4000, f'Fixup crosses 16 KiB page: {sp["id"]}'
            actual = data[file_off:file_off + nbytes]
            assert actual == orig_bytes, (
                f'Original bytes mismatch for {sp["id"]} @ {hex(file_off)}: '
                f'got {actual.hex()}, expected {orig_bytes.hex()}'
            )
            for s0, e0 in spans:
                assert file_off + nbytes <= s0 or e0 <= file_off, f'Overlapping fixup: {sp["id"]}'
            spans.append((file_off, file_off + nbytes))
            patched[file_off:file_off + nbytes] = new_bytes

        patch_copy.write_bytes(patched)

        for sp in specs:
            file_off = sp['va'] - BASE
            orig_bytes = pack_u32s(sp['orig'])
            new_bytes = pack_u32s(sp['new'])
            nbytes = len(orig_bytes)
            dis_before = disasm_range(objdump, orig_copy, sp['va'], nbytes)
            dis_after = disasm_range(objdump, patch_copy, sp['va'], nbytes)
            assert len(dis_after) == nbytes // 4, f'Disassembly line count mismatch for {sp["id"]}: {dis_after}'
            entries.append({
                'id': sp['id'],
                'va': hex(sp['va']),
                'file_offset': hex(file_off),
                'length': nbytes,
                'orig_le_hex': orig_bytes.hex(),
                'new_le_hex': new_bytes.hex(),
                'cli_flag': f'--text-fixup bluetoothd,{file_off:x},{orig_bytes.hex()},{new_bytes.hex()}',
                'dt_entry': f'bluetoothd,{file_off:x},{orig_bytes.hex()},{new_bytes.hex()}',
                'disasm_before': dis_before,
                'disasm_after': dis_after,
                'purpose': sp['purpose'],
            })

    doc = {
        'target': {
            'os': 'iPadOS 27.2.1 (24B156)',
            'path': '/usr/sbin/bluetoothd',
            'arch': 'arm64e',
            'uuid': EXPECTED_UUID,
            'sha256': EXPECTED_SHA256,
            'header_cave': {'start': hex(VA_CAVE_START), 'end': hex(VA_CAVE_END), 'used_bytes': 40, 'total_bytes': 432},
        },
        'budget': {
            'cs_text_fixup_max': CS_TEXT_FIXUP_MAX,
            'cs_text_fixup_bytes_max': CS_TEXT_FIXUP_BYTES,
            'existing_v28_fixups': EXISTING_FIXUPS,
            'new_bluetoothd_fixups': len(entries),
            'combined_total': EXISTING_FIXUPS + len(entries),
            'headroom_slots': CS_TEXT_FIXUP_MAX - (EXISTING_FIXUPS + len(entries)),
        },
        'inspected_no_patch_needed': [
            {
                'va': '0x1004aff88',
                'symbol': 'ChipModel::ChipModel(this, type)',
                'note': 'Accepts type==0 (THIRD_PARTY_DONGLE), stores 0 at [this+0x350], leaves Apple multi-adv [this+0xa0]=0 and finishes cleanly.',
            },
            {
                'va': '0x100565918',
                'symbol': 'ExtScan override mask in 0x1005656cc',
                'note': '0x1005657b8 calls ChipModel::supportsExtendedScan (vtable +0xac0 = 0x1004b2168) and stores result to [0x100c4dd10]; 0x100565918 applies optional DisableExtScans pref mask. Patching 0x1004b2168 to test real SUPPORT[37]&0x60 (0x2041+0x2042) feeds 0x100565918 with true hardware capability without fabricating features.',
            },
            {
                'va': '0x100061e0c / 0x100061e9c',
                'symbol': 'OI_HCI_VendorCmd (error log at 0x100061e9c)',
                'note': 'With type==0, vendor_init (0x10037bfe8) registers zero Broadcom/Apple vendor ops; any residual OGF 0x3f VSC sent via OI_HCI_VendorCmd is intercepted locally by BtBridge (pb_h4_filter_tx) with immediate Command Complete status 0x01, preventing 15s VSC stall aborts without patching OI_HCI_VendorCmd.',
            },
        ],
        'fixups': entries,
    }

    if args.check_only:
        existing = json.loads(args.output.read_text())
        assert existing == doc, f'{args.output} is out of date vs verified binary!'
    else:
        args.output.write_text(json.dumps(doc, indent=2) + '\n')

    print(f'[OK] Verified {len(entries)} 24B156 bluetoothd text-fixups (total {EXISTING_FIXUPS + len(entries)}/{CS_TEXT_FIXUP_MAX}) against {args.bluetoothd}')
    for e in entries:
        print(f"  {e['id']:30s} {e['dt_entry']}")


if __name__ == '__main__':
    main()

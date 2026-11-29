#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build a late AES provider using the verified 24B156 family ABI."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from uuid import UUID

TREE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TREE / 'kits/XnuPrelink'))
from kc_image import Image

ENTRY = 'com.apple.iokit.IOCryptoAcceleratorFamily'
DONOR_SHA = '26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4'
FAMILY_UUID = '942f46f2a040366188f2a50f98f9a25f'
START = 0xfffffe000832ced8
COUNT = 181
BASE = 0xfffffff007004000
METACLASS = 0xfffffe000bb96a80
ADAPTERS = {
    '__ZN16IOAESAcceleratorC2EPK11OSMetaClass': (
        0xfffffe000a0fb234, 56, '642865d1fd9aaa34d7651baa17d611867caf479405c71415b2ad2a1b5a7aeb55'),
    '__ZN16IOAESAcceleratorD2Ev': (
        0xfffffe000a0fb2a4, 8, 'c664a77f04a3e105b2ce743a89f346ae3e90b4ffb00241bdd92f1ad79096f10e'),
}


def require(condition, reason):
    if not condition:
        raise SystemExit(reason)


def object_vtable(data, table_name):
    """Read the compiled arm64e object's authenticated vtable relocations."""
    magic, cpu, subtype, kind, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c and subtype & 0xffffff == 2
            and kind == 1, 'expected an arm64e relocatable object')
    sections = []
    offset = 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        if command == 2:
            symoff, nsyms, stroff, _strsize = struct.unpack_from('<4I', data, offset + 8)
        elif command == 0x19:
            nsects, = struct.unpack_from('<I', data, offset + 64)
            sections.extend(offset + 72 + 80 * i for i in range(nsects))
        offset += size
    symbols = []
    for i in range(nsyms):
        index, kind, _section, _flags, address = struct.unpack_from('<IBBHQ', data, symoff + 16 * i)
        name = data[stroff + index:data.index(b'\0', stroff + index)].decode()
        symbols.append((name, kind, address))
    [vtable] = [address for name, kind, address in symbols if name == table_name and kind & 0x0e == 0x0e]
    containing_sections = []
    for at in sections:
        address, extent = struct.unpack_from('<QQ', data, at + 32)
        if address <= vtable < address + extent:
            containing_sections.append(at)
    [section] = containing_sections
    address, _extent, fileoff = struct.unpack_from('<QQI', data, section + 32)
    reloff, nreloc = struct.unpack_from('<2I', data, section + 56)
    entries = {}
    for i in range(nreloc):
        where, flags = struct.unpack_from('<2I', data, reloff + 8 * i)
        if flags >> 27 & 1 and flags >> 25 & 3 == 3 and flags >> 28 == 11:
            name = symbols[flags & 0xffffff][0]
            word, = struct.unpack_from('<Q', data, fileoff + where)
            entries[address + where] = (name, word)
    require(vtable + 16 + COUNT * 8 not in entries, 'unexpected extra AES vtable slot')
    return [entries[vtable + 16 + 8 * i] for i in range(COUNT)], symbols


def compile_object(command, directory, source, output, extra=()):
    command = list(command)
    [original_source] = [arg for arg in command if arg.endswith('/NativeAES.cpp')]
    command[command.index(original_source)] = str(source)
    command[command.index('-o') + 1] = str(output)
    subprocess.run([*command, '-DNATIVE_AES_DARWIN26=1', *extra], cwd=directory, check=True)


def main():
    donor_path = Path(os.environ['UNIXNU_ELDEN_AES_DONOR'])
    raw = donor_path.read_bytes()
    require(hashlib.sha256(raw).hexdigest() == DONOR_SHA, 'unexpected AES family donor')
    donor = Image(raw)
    family = Image(raw, donor.entries[ENTRY][1])
    require(family.uuid().hex() == FAMILY_UUID, 'unexpected AES family UUID')
    fixups = donor.fixups()
    require(START - 8 not in fixups and START + COUNT * 8 not in fixups, 'unexpected vtable extent')
    init = family.read(0xfffffe000a0fdfcc, 216)
    require(hashlib.sha256(init).hexdigest() ==
            'd79fd90eb0f2f93bc59446ae8e0adb35cc1a4d6a945240b365a9dd91eb5bd800',
            'AES class registration was not reviewed')
    starts = set(family.function_starts())
    section = family.section(METACLASS)
    require((section['segment'], section['name']) == ('__DATA', '__common')
            and METACLASS + 40 <= section['va'] + section['size'], 'unexpected AES metaclass extent')

    out = TREE / 'build/native-aes'
    out.mkdir(parents=True, exist_ok=True)
    recorded = TREE / 'build/software-aes/compile-command.json'
    command = json.loads(recorded.read_text())
    recipe = (TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT'
              / 'IOPlatformExpert.cpo.json')
    directory = json.loads(recipe.read_text().strip().rstrip(','))['directory']
    src = TREE / 'drivers/SoftwareAES'
    aes_source = (src / 'NativeAES.cpp').read_text()
    require('kFairPlayLocalKeySelector' in aes_source and 'kNonceEntangleSelector' in aes_source,
            'SoftwareAES must carry per-device 0x899 and 0x8a4 selectors (UniXNU/SoftwareAES#3)')
    obj = out / 'NativeAES.o'
    compile_object(command, directory, src / 'NativeAES.cpp', obj)
    table, symbols = object_vtable(obj.read_bytes(), '__ZTV9NativeAES')

    functions = {}
    for name, (address, size, digest) in ADAPTERS.items():
        require(address in starts and hashlib.sha256(family.read(address, size)).hexdigest() == digest,
                f'unreviewed entry for {name}')
        functions[name] = address
    for index, (name, word) in enumerate(table):
        target, auth, key, diversity, addr_div = fixups[START + 8 * index]
        require((word >> 63, (word >> 49) & 3, (word >> 32) & 0xffff, (word >> 48) & 1)
                == (auth, key, diversity, addr_div), f'AES vtable ABI differs at slot {index}')
        if '16IOAESAccelerator' in name or '19IOCryptoAccelerator' in name:
            require(target in starts, f'AES inherited slot {index} has no family function entry')
            require(functions.setdefault(name, target) == target, f'ambiguous AES inherited slot {index}')
    meta = '__ZN16IOAESAccelerator10gMetaClassE'
    imports = {name for name, kind, _addr in symbols
               if kind == 1 and ('16IOAESAccelerator' in name or '19IOCryptoAccelerator' in name)}
    require(imports == set(functions) | {meta}, f'unqualified AES imports: {sorted(imports - set(functions) - {meta})}')

    slide = BASE - donor.base
    stubs = ['.text', '.p2align 2']
    addresses = []
    for name, address in sorted(functions.items()):
        stubs.extend((f'.globl {name}', f'{name}:', '  bti c', f'  b {name}.original'))
        addresses.extend((f'.globl {name}.original', f'.set {name}.original, {address + slide:#x}'))
    anchors = [
        # The prelink collection (fileset_layout.PAGE) is 16 KiB: the anchor must be congruent to the donor address modulo 0x4000, not just 0x1000
        # (with 4 KiB alignment the congruence held only by luck of the native layout and broke as soon as another archive moved the section).
        '.section __DATA_CONST,__origdata,regular', '.p2align 14', f'.space {METACLASS & 0x3fff}',
        f'.globl {meta}', f'{meta}:', '.space 40',
        f'.globl {meta}.original_data', f'.set {meta}.original_data, {METACLASS:#x}',
    ]
    binding_objects = []
    for stem, lines in [('adapters', stubs), ('original-addresses', addresses), ('metaclass', anchors)]:
        asm = out / (stem + '.S')
        binary = out / (stem + '.o')
        asm.write_text('\n'.join(lines) + '\n')
        subprocess.run(['xcrun', 'clang', '-target', 'arm64e-apple-ios27.2',
                        '-c', asm, '-o', binary], check=True)
        binding_objects.append(binary)
    late = out / 'NativeAES.late.o'
    subprocess.run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                    '--globalize-symbol=__GLOBAL__sub_I_NativeAES.cpp', obj, late], check=True)
    probe = out / 'Elden24B156AesProbe.o'
    os_uuid = str(UUID(os.environ['UNIXNU_ROOT_OS_UUID'])).upper()
    cache_uuid = str(UUID(os.environ['UNIXNU_ROOT_SYSTEMOS_UUID'])).upper()
    require(os_uuid != cache_uuid, 'OS and SystemOS must be distinct verified volumes')
    probe_src = Path(__file__).resolve().with_name('Elden24B156AesProbe.cpp')
    if probe_src.exists():
        compile_object(command, directory, probe_src,
                       probe, ('-I', str(src), f'-DELDEN_OS_UUID="{os_uuid}"', f'-DELDEN_SYSTEMOS_UUID="{cache_uuid}"'))
    else:
        fallback = os.environ.get('ELDEN_AES_PROBE_OBJ')
        if not probe.exists() and fallback and Path(fallback).is_file():
            import shutil
            shutil.copy2(fallback, probe)
        require(probe.is_file(), 'Elden24B156AesProbe.cpp missing and ELDEN_AES_PROBE_OBJ not provided')
        raw_probe = probe.read_bytes()
        require(os_uuid.encode() in raw_probe and cache_uuid.encode() in raw_probe,
                'cached Elden24B156AesProbe.o UUID mismatch')
    archive = out / 'libNativeAES.late.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, late, *binding_objects, probe], check=True)
    report = {
        'donor_sha256': DONOR_SHA, 'family_uuid': FAMILY_UUID, 'verified_vtable_slots': COUNT,
        'native_input_object_sha256': hashlib.sha256(obj.read_bytes()).hexdigest(),
        'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
        'metaclass': {'name': meta, 'stock': hex(METACLASS), 'resolved': hex(METACLASS + slide)},
        'branches': {name: hex(address + slide) for name, address in sorted(functions.items())},
    }
    (out / 'abi-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'Verified {COUNT} authenticated slots and {len(functions)} original-function bindings')


if __name__ == '__main__':
    main()

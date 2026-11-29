#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the late A830 accelerator and its three 24B156 fileset imports."""

import hashlib
import os
import json
import runpy
import shutil
import struct
import subprocess
import sys
from pathlib import Path


HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[2]
XNU_PRELINK = Path(os.environ.get('ELDEN_XNU_PRELINK') or (REPO_ROOT / 'kits/XnuPrelink'))
sys.path.insert(0, str(XNU_PRELINK))

from kc_image import Image
from native_prelink import exports, macho


def output(*args):
    return subprocess.check_output(args, text=True)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def checked_object(path):
    raw = path.read_bytes()
    magic, cpu, subtype, kind = struct.unpack_from('<4I', raw)
    assert (magic, cpu, subtype, kind) == (0xfeedfacf, 0x100000c, 0xc0000002, 1)
    image = macho(raw[:8] + bytes(4) + raw[12:])
    version, = [at for command, at, _ in image['commands'] if command == 0x32]
    assert struct.unpack_from('<II', raw, version + 8) == (2, 0x1b0200)
    return raw, image


def sections(image):
    return [s for segment in image[1]['segments'] for s in segment['sections']]


def text_section(image):
    section = next(s for s in sections(image) if s['name'] == '__text')
    return image[0][section['fileoff']:section['fileoff'] + section['size']]


def verify_native_vtable(staged, abi):
    raw, obj = staged
    symbols = {name: address for address, names in exports(raw, obj).items() for name in names}
    section, = [s for s in sections(staged) if s['name'] == '__const'
                and raw[s['command_offset'] + 16:s['command_offset'] + 32].rstrip(b'\0') == b'__DATA']
    reloc_at, reloc_count = struct.unpack_from('<II', raw, section['command_offset'] + 56)
    relocations = dict(struct.iter_unpack('<II', raw[reloc_at:reloc_at + reloc_count * 8]))
    symtab, = [at for command, at, _ in obj['commands'] if command == 2]
    symtab_at, _, strings_at, _ = struct.unpack_from('<4I', raw, symtab + 8)
    vptr = symbols['__ZTV14AGXAccelerator'] + 16 - section['va']
    end = vptr + abi['virtual_entries'] * 8
    assert end not in relocations
    root121_path = Path(os.environ.get('ELDEN_ROOT121_KERNEL') or abi['root121_path'])
    candidate = Image(root121_path.read_bytes())
    kernel = Image(candidate.data, candidate.entries['com.apple.kernel'][1])
    native_symbols = kernel.symbols()
    fixups = candidate.fixups()
    stock_vptr = int(abi['vptr'], 16) + int(abi['collection_slide'], 16)
    overrides = {}
    for index, slot in enumerate(range(vptr, end, 8)):
        reloc = relocations[slot]
        assert reloc >> 24 == 0xbe  # External 64-bit authenticated-pointer relocation.
        symbol = (reloc & 0xffffff) * 16 + symtab_at
        name_at = strings_at + struct.unpack_from('<I', raw, symbol)[0]
        name = raw[name_at:raw.index(b'\0', name_at)].decode()
        word, = struct.unpack_from('<Q', raw, section['fileoff'] + slot)
        pointer_auth = (word >> 63, (word >> 49) & 3, (word >> 32) & 0xffff, (word >> 48) & 1)
        target, *stock_auth = fixups[stock_vptr + index * 8]
        assert pointer_auth == tuple(stock_auth)
        if 'AGXAccelerator' in name:
            overrides[index] = name
        else:
            assert name in native_symbols[target], (index, name, native_symbols.get(target))
    assert list(overrides) == [0, 1, 7, 39, 40, 41, 84, 140]
    offset = symbols['_native_adreno_accelerator_instance_size']
    assert struct.unpack_from('<3I', text_section(staged), offset) == (0xd503245f, 0x52801100, 0xd65f03c0)
    return dict(instance_bytes=136, virtual_entries=abi['virtual_entries'],
                inherited_targets_matching_root121=abi['virtual_entries'] - len(overrides),
                pointer_authentication_attributes_match=True, overrides=overrides)


def main():
    abi_path = HERE / 'ioaccelerator-base-abi-24B156.json'
    abi = json.loads(abi_path.read_text())
    donor_path = Path(os.environ.get('ELDEN_DONOR_KERNELCACHE') or abi['donor_path'])
    root121_path = Path(os.environ.get('ELDEN_ROOT121_KERNEL') or abi['root121_path'])
    assert abi['build'] == '24B156' and digest(donor_path) == abi['kernelcache_sha256']
    assert digest(root121_path) == abi['root121_sha256']
    source_root = Path(os.environ.get('ELDEN_ADRENO830_ROOT') or HERE.parent)
    header_root = Path(os.environ.get('ELDEN_ADRENOMETAL_ROOT') or (REPO_ROOT / 'gpu-metal/adreno-metal'))
    tree = Path(os.environ.get('ELDEN_UNIXNU_TREE') or (root121_path.parent.parent / 'tree'))
    a830_build = runpy.run_path(str(source_root / 'scripts/build-adreno830.py'))
    record = a830_build['load_record'](tree, a830_build['CXX_RECORD'])

    source = HERE / 'source/Adreno830/NativeAdrenoAccelerator.cpp'
    source.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source_root / source.name, source)
    header_link = source.parent.parent / 'AdrenoMetal'
    if not header_link.exists():
        header_link.symlink_to(header_root, target_is_directory=True)
    assert header_link.resolve() == header_root.resolve()

    original = HERE / 'NativeAdrenoAccelerator.o'
    late = HERE / 'NativeAdrenoAccelerator.late.o'
    extra = a830_build['WARNINGS'] + ['-Wno-overloaded-virtual', '-I', str(source_root),
                                      '-I', str(tree / '.cache/xnu-work/osfmk')]
    command = a830_build['command'](record, source, original, extra)
    subprocess.run(command, cwd=record['directory'], check=True)
    initial = checked_object(original)
    bindings = abi['fileset_bindings']
    undefined = set(output('xcrun', 'nm', '-u', original).splitlines())
    assert {name for name in undefined if 'IOAcceleratorES' in name} == set(bindings)

    initializer = '__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp'
    objc = a830_build['tool']('llvm-objcopy')
    subprocess.run([objc, '--remove-section=__DATA,__mod_init_func',
                    '--globalize-symbol=' + initializer, original, late], check=True)
    staged = checked_object(late)
    assert text_section(initial) == text_section(staged)
    assert any(s['name'] == '__mod_init_func' for s in sections(initial))
    assert not any(s['name'] == '__mod_init_func' for s in sections(staged))
    exported = output('xcrun', 'nm', '-m', late)
    assert any(line.endswith(' external ' + initializer) for line in exported.splitlines())
    vtable = verify_native_vtable(staged, abi)

    addresses = []
    stubs = ['.text', '.p2align 2']
    for name, address in sorted(bindings.items()):
        label = name
        if not name.endswith('gMetaClassE'):
            label += '.original'
            stubs.extend((f'.globl {name}', f'{name}:', ' bti c', f' b {label}'))
        addresses.extend((f'.globl {label}', f'.set {label}, {address}'))
    objects = []
    sdk = output('xcrun', '--sdk', 'iphoneos', '--show-sdk-path').strip()
    for name, lines in [('original-bindings', stubs), ('original-addresses', addresses)]:
        asm, obj = (HERE / f'{name}.{ext}' for ext in ('S', 'o'))
        asm.write_text('\n'.join(lines) + '\n')
        subprocess.run(['xcrun', 'clang', '-target', abi['deployment'], '-isysroot', sdk,
                        '-mkernel', '-c', asm, '-o', obj], check=True)
        checked_object(obj)
        objects.append(obj)
    stub_text = text_section(checked_object(objects[0]))
    assert struct.unpack('<4I', stub_text) == (0xd503245f, 0x14000000, 0xd503245f, 0x14000000)
    expected_addresses = {name if name.endswith('gMetaClassE') else name + '.original': int(address, 16)
                          for name, address in bindings.items()}
    installed_addresses = {words[-1]: int(words[0], 16)
                           for line in output('xcrun', 'nm', '-m', objects[1]).splitlines()
                           if '(absolute)' in (words := line.split())}
    assert installed_addresses == expected_addresses

    archive = HERE / 'libAdreno830Accelerator.late.a'
    archive.unlink(missing_ok=True)
    archiver = a830_build['tool']('llvm-ar')
    subprocess.run([archiver, '--format=darwin', 'rcsD', archive, late, *objects], check=True)
    members = output('xcrun', 'ar', 't', archive).splitlines()
    assert [name for name in members if not name.startswith('__.SYMDEF')] == [p.name for p in (late, *objects)]
    report = dict(archive_sha256=digest(archive), original_abi_sha256=digest(abi_path),
                  source_sha256=digest(source), header_sha256=digest(header_root / 'OriginalAcceleratorABI.h'),
                  deployment=abi['deployment'], bindings=bindings, initializer=initializer,
                  native_vtable=vtable,
                  external_driver_callbacks=sorted(s for s in undefined if s.startswith('_native_adreno_')),
                  original_instructions_modified=False, linked_kernel_verified=False, runtime_qualified=False)
    (HERE / 'build-staged-24b156.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'Built {archive}')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify packed Elden accelerator adapters by decoding the candidate itself."""

import argparse
import gzip
import hashlib
import json
import os
import struct
import subprocess
import sys
from pathlib import Path
from uuid import UUID


HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[2]
XNU_PRELINK = Path(os.environ.get('ELDEN_XNU_PRELINK') or (REPO_ROOT / 'kits/XnuPrelink'))
sys.path.insert(0, str(XNU_PRELINK))

from fileset_emit import prelink_info
from kc_image import Image, scan, signed


INITIALIZER = '__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp'
META_C2 = '__ZN11OSMetaClassC2EPKcPKS_j'
PARENT_META = '__ZN15IOAcceleratorES10gMetaClassE'
BUNDLE = 'com.apple.iokit.IOGPUFamily'
PROFILE = 'out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/kernel'
OUTPUT = Path(os.environ.get('ELDEN_BOARD_OUT') or (REPO_ROOT / 'out/24b156-a830-metal'))


class AuditError(Exception):
    pass


def check(condition, message):
    if not condition:
        raise AuditError(message)


def word(image, address):
    return struct.unpack('<I', image.read(address, 4))[0]


def symbol(image, name):
    matches = [address for address, names in image.symbols().items() if name in names]
    check(len(matches) == 1, f'{name} has {len(matches)} distinct native addresses')
    return matches[0]


def file_sha(data):
    return hashlib.sha256(data).hexdigest()


def module(image, name):
    check(name in image.entries, f'{name} is absent from the emitted fileset')
    return Image(image.data, image.entries[name][1])


def decode_branch(kernel, address, expected, *, link):
    instruction = word(kernel, address)
    expected_opcode = 0x94000000 if link else 0x14000000
    check(instruction & 0xfc000000 == expected_opcode, f'Unexpected branch opcode at {address:#x}')
    target = address + 4 * signed(instruction & 0x3ffffff, 26)
    check(target == expected, f'Branch at {address:#x} reaches {target:#x}, expected {expected:#x}')


def verify_original_branches(image, kernel, gpu, report, abi):
    branches = report.get('native_original_branches', [])
    functions = {name: int(value, 16) for name, value in abi['fileset_bindings'].items()
                 if name != PARENT_META}
    relevant = [row for row in branches if 'IOAcceleratorES' in row['symbol']]
    check(len(relevant) == len(functions) and {r['symbol'] for r in relevant} == set(functions),
          'Expected exactly the 24B156 IOAcceleratorES C2 and D2 emitted branches')
    verified = []
    for row in relevant:
        name = row['symbol']
        target = functions[name]
        source = int(row['source'], 16)
        check(row['owner'] == BUNDLE and int(row['target'], 16) == target,
              f'Prelink report has the wrong owner or destination for {name}')
        check(gpu.section(target) is not None and gpu.section(target)['name'] == '__text',
              f'{name} target lies outside original IOGPUFamily code')
        check(symbol(kernel, name) == source - 4 and word(kernel, source - 4) == 0xd503245f,
              f'{name} does not begin with BTI c at the reported native adapter')
        check(kernel.absolute_symbols().get(name + '.original') == target,
              f'{name}.original has the wrong final absolute address')
        decode_branch(image, source, target, link=False)
        verified.append(row)
    return verified


def verify_metaclass(image, kernel, gpu, fixups, abi):
    target = int(abi['fileset_bindings'][PARENT_META], 16)
    init = symbol(kernel, INITIALIZER)
    check(kernel.absolute_symbols().get(PARENT_META) == target,
          'The emitted native absolute parent metaclass symbol disagrees with the donor ABI')
    stock_section = gpu.section(target)
    check(stock_section is not None and stock_section['segment'] == '__DATA' and
          stock_section['name'] in ('__common', '__bss'), 'Parent metaclass points outside IOGPUFamily storage')

    # Inspect the compiled call. x2 must be loaded from the GOT immediately
    # before the class size and the direct OSMetaClass constructor call.
    ctor = symbol(kernel, META_C2)
    starts = kernel.function_starts()
    check(init in starts, 'The native initializer has no final function-start record')
    end = next((address for address in starts if address > init), 0)
    check(16 <= end - init <= 4096, 'The native initializer has an invalid function extent')
    calls = [(pc, branch) for pc, branch, link in scan(kernel.read(init, end - init), init)[0]
             if link and branch == ctor]
    check(len(calls) == 1, 'Expected one initializer call to the actual native OSMetaClass constructor')
    call, _ = calls[0]
    decode_branch(kernel, call, ctor, link=True)
    check(word(kernel, call - 4) == 0x52801103, 'Initializer did not pass the 136-byte class size in w3')
    check(word(kernel, call - 12) & 0x9f00001f == 0x90000002 and
          word(kernel, call - 8) & 0xffc003ff == 0xf9400042,
          'Initializer did not load the parent via an ADRP/LDR pair into x2')
    refs = scan(kernel.read(call - 12, 8), call - 12)[1]
    check(len(refs) == 1 and refs[0][0] == call - 8 and refs[0][2] == 'ldst',
          'Initializer x2 load has no unique final GOT slot')
    _, slot, _ = refs[0]
    slot_section = kernel.section(slot)
    check(slot_section is not None and slot_section['name'] == '__got',
          f'Initializer x2 load points outside the native GOT at {slot:#x}')
    raw = struct.unpack('<Q', image.read(slot, 8))[0]
    if slot in fixups:
        check(fixups[slot] == (target, 0, None, None, None),
              f'The emitted GOT fixup at {slot:#x} cannot supply the exact unauthenticated parent pointer')
        encoding = 'chained-unauthenticated'
    else:
        check(raw == target, f'The emitted GOT value at {slot:#x} is {raw:#x}, expected {target:#x}')
        encoding = 'absolute'

    auto_init = []
    for section in kernel.sections:
        if section['name'] != '__mod_init_func':
            continue
        check(section['size'] % 8 == 0, 'Invalid kernel constructor table extent')
        for site in range(section['va'], section['va'] + section['size'], 8):
            candidate = fixups.get(site)
            if candidate is None:
                candidate = struct.unpack('<Q', image.read(site, 8))
            auto_init.append(candidate[0])
    check(auto_init, 'The native kernel constructor table is missing')
    check(init not in auto_init, 'The accelerator initializer is registered for early native startup')
    return dict(initializer=hex(init), native_constructor_call=hex(call), got_slot=hex(slot),
                raw_got_word=hex(raw), encoding=encoding, parent_metaclass=hex(target),
                native_automatic_constructors_checked=len(auto_init), instance_bytes=136)


def verify_boot_image(boot_path, candidate_raw, packed):
    image = boot_path.read_bytes()
    check(image.startswith(b'ANDROID!'), 'The boot image lacks an Android boot header')
    kernel_gzip_size, ramdisk_size = struct.unpack_from('<II', image, 8)
    check(ramdisk_size == 0, 'Expected the compressed embedded-payload boot layout')
    expanded = gzip.decompress(image[4096:4096 + kernel_gzip_size])
    shim = boot_path.with_name('shim-boot-embed.bin').read_bytes()
    check(expanded.startswith(shim), 'The boot image has different BootShim bytes')
    payload_path = boot_path.with_name('payload.img')
    payload = payload_path.read_bytes()
    check(expanded[len(shim) + 0x400000:] == payload, 'The FAT payload differs inside the boot image')
    payload_sha = file_sha(payload)
    if packed is not None:
        check(payload_sha == packed['payload_sha256'], 'Embedded payload digest disagrees with the packer')
    mounted_payload_kernel = subprocess.check_output(
        ['mcopy', '-i', payload_path, '::/EFI/UniXNU/Payloads/kernel.macho', '-'])
    check(mounted_payload_kernel == candidate_raw, 'The FAT payload contains different kernel bytes')
    return dict(path=str(boot_path), sha256=file_sha(image), fat_payload_sha256=payload_sha)


def run(kernel_path, abi, packed_audit, boot_image):
    report = json.loads(kernel_path.with_suffix('.json').read_text())
    if report.get('prelink_skipped'):
        return None
    raw = kernel_path.read_bytes()
    digest = file_sha(raw)
    if digest == abi['root121_sha256']:
        return None
    check(digest == report['candidate_sha256'] and len(raw) == report['candidate_bytes'],
          'The candidate header and prelink report are from different builds')
    check(report['inputs']['kernelcache_sha256'] == abi['kernelcache_sha256'],
          'Candidate was produced against a different Apple donor')
    check(report['candidate_written'] and report['mapping_complete'] and not report['missing'],
          'The prelink did not complete every required mapping')
    check(BUNDLE not in report['stubbed'], 'IOGPUFamily has unresolved stub calls')
    check(set(abi['kext']['dependency_closure']) <= set(report['closure']),
          'The packed kernel omitted IOGPUFamily dependencies')
    image = Image(raw)
    check(image.kind == 12, 'Candidate is not an arm64e fileset')
    check(struct.unpack_from('<I', raw, 8)[0] == 0xc0000002, 'Candidate is not arm64e KER00')
    slide = int(abi['collection_slide'], 16)
    check(image.base == int(abi['donor_collection_base'], 16) + slide and
          int(report['collection_slide'], 16) == slide, 'Unexpected collection slide')
    kernel = module(image, 'com.apple.kernel')
    gpu = module(image, BUNDLE)
    check(not any('AGX' in name for name in image.entries), 'Unexpected Apple AGX collection entry')
    check(str(UUID(bytes=gpu.uuid())) == abi['kext']['uuid'], 'Unexpected IOGPUFamily UUID')
    stock_code = next(s for s in gpu.segments if s['name'] == '__TEXT_EXEC')
    check(file_sha(gpu.read(stock_code['va'], stock_code['filesize'])) == abi['kext']['original_text_sha256'],
          'The original IOGPUFamily executable changed')
    metadata, = [e for e in prelink_info(image)[1]['_PrelinkInfoDictionary'] if e['CFBundleIdentifier'] == BUNDLE]
    check(metadata['CFBundleVersion'] == abi['kext']['bundle_version'], 'Unexpected IOGPUFamily bundle version')
    check(metadata['_PrelinkExecutableLoadAddr'] & ((1 << 64) - 1) == gpu.base,
          'IOGPUFamily metadata does not refer to its own fileset entry')
    kmod = metadata['_PrelinkKmodInfo'] & ((1 << 64) - 1)
    check(gpu.read(kmod + 16, 64).split(b'\0', 1)[0].decode() == BUNDLE,
          'The IOGPUFamily kmod_info has the wrong bundle name')

    fixups = image.fixups()
    gpu_inits, = [s for s in gpu.sections if s['name'] == '__mod_init_func']
    check(gpu_inits['size'] % 8 == 0, 'Invalid IOGPUFamily initializer array extent')
    expected_init = int(abi['static_initializer'], 16) + slide
    check(sum(fixups[site][0] == expected_init for site in
              range(gpu_inits['va'], gpu_inits['va'] + gpu_inits['size'], 8)) == 1,
          'IOGPUFamily no longer has its audited IOAcceleratorES initializer')
    branches = verify_original_branches(image, kernel, gpu, report, abi)
    meta = verify_metaclass(image, kernel, gpu, fixups, abi)

    packed = None
    if packed_audit is not None:
        packed = json.loads(packed_audit.read_text())
        check(packed['kernel_sha256'] == digest and packed['kernel_bytes'] == len(raw),
              'The packed payload names different kernel bytes')
    verified_boot = verify_boot_image(boot_image, raw, packed) if boot_image is not None else None
    return dict(build=abi['build'], candidate_path=str(kernel_path), candidate_sha256=digest,
                candidate_bytes=len(raw), donor_sha256=abi['kernelcache_sha256'],
                collection_slide=hex(slide), original_branches=branches, metaclass=meta,
                donor_kmod_info=hex(kmod), donor_class_initializer=hex(expected_init),
                packed_payload_verified=packed_audit is not None,
                boot_image=verified_boot,
                fallback_stubs_in_other_modules=report['stubbed'], runtime_qualified=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel-dir', type=Path)
    parser.add_argument('--payload-audit', type=Path, help='Verify the kernel digest recorded by the packer')
    parser.add_argument('--boot-image', type=Path, help='Compare against the actual embedded FAT and its kernel')
    args = parser.parse_args()
    kernel_dir = args.kernel_dir or Path((OUTPUT / 'build-directory.txt').read_text().strip()) / PROFILE
    kernel_path = (kernel_dir / 'kernel.macho').resolve()
    if not kernel_path.is_file() or not kernel_path.with_suffix('.json').is_file():
        print(f'Waiting for packed candidate in {kernel_dir}', file=sys.stderr)
        return 2
    abi = json.loads((HERE / 'ioaccelerator-base-abi-24B156.json').read_text())
    try:
        boot_image = args.boot_image.resolve() if args.boot_image is not None else None
        result = run(kernel_path, abi, args.payload_audit, boot_image)
    except (AuditError, KeyError, OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f'FAIL {error}', file=sys.stderr)
        return 1
    if result is None:
        print('Waiting for integrated fileset. The staging directory has a baseline or native-only kernel.',
              file=sys.stderr)
        return 2
    output = HERE / 'packed-elden-24b156-audit.json'
    output.write_text(json.dumps(result, indent=2) + '\n')
    print(f'PASS packed Elden Metal bindings for {result["candidate_sha256"]}. Report at {output}')
    return 0


if __name__ == '__main__':
    sys.exit(main())

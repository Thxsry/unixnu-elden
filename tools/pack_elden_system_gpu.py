#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pack the 24B156 system GPU candidate across all TB322FC RAM/storage SKUs."""

import argparse
import hashlib
from importlib.util import module_from_spec, spec_from_file_location
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[3]
GPU = ROOT / 'artifacts/24b156/gpu'
AUDIT_PATH = GPU / 'metal-userspace/ram-addon/verify_ram_addon.py'
MIN_DATA_SEED_BYTES = 3 * 1024**3  # 3 GiB floor; supports 256 GB (~194 GiB), 512 GB (~432 GiB), 1 TB (~911 GiB)


def _load_audit():
    spec = spec_from_file_location('ram_addon_verifier', AUDIT_PATH)
    mod = module_from_spec(spec)
    spec.loader.exec_module(mod)
    mod.PLUGIN = GPU / 'glass-userspace/build/adreno-metal-plugin27'
    return mod


def _parse_unique_chip_id(raw: str) -> int:
    text = raw.strip()
    val = int(text, 16)
    if val <= 0 or val > 0xFFFFFFFFFFFFFFFF:
        raise ValueError(f'--unique-chip-id must be a non-zero 64-bit hex integer (got {raw!r})')
    return val


def digest(file):
    with file.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def apply_cam_adt(adt, adt_child_fn):
    """Populate /arm-io/isp (non-Apple compatible) and /product/camera (real TB322FC HW caps only).

    Omits camera-flash, jasper, pearl, and aggregate-camera so stock Camera.app and Photo Booth.app
    unhide cleanly via MobileGestalt without probing non-existent LiDAR/TrueDepth/Flash hardware.
    """
    arm_io = adt_child_fn(adt, 'arm-io')
    if not any(c.name == 'isp' for c in arm_io.children):
        arm_io.children.append(type(arm_io)(
            name='isp',
            properties={
                'name': b'isp\x00',
                'device_type': b'isp\x00',
                'compatible': b'qcom,sm8750-camss\x00',
                'status': b'okay\x00',
                'camera-rear': struct.pack('<I', 1),
                'camera-front': struct.pack('<I', 1),
            },
            children=[],
        ))
    product = adt_child_fn(adt, 'product')
    if not any(c.name == 'camera' for c in product.children):
        product.children.append(type(product)(
            name='camera',
            properties={
                'name': b'camera\x00',
                'auto-focus': struct.pack('<I', 1),
                'video-cap': struct.pack('<I', 2),
                'rear-max-video-fps-1080p': struct.pack('<I', 30),
                'front-max-video-fps-1080p': struct.pack('<I', 30),
                'rear-max-video-fps-720p': struct.pack('<I', 30),
                'front-max-video-fps-720p': struct.pack('<I', 30),
                'camera-app-ui-version': struct.pack('<I', 1),
            },
            children=[],
        ))


def pack(candidate, kernel_dir, wallpaper_class_d=False, gallery_diagnostics=False, wide_gpu=False,
         gallery_addon=None, display_profile=None, gpu_opp=None, about_overlay=None, reserve_dpu_buffer=False,
         bonded_plugin=None, turnip_sha256=None, extra_args=(), text_fixups=(), wifi_overlay=None, product_p3=False,
         appsync_overlay=None, iris_fw=None, chosen_u32=(), product_u32=(), product_str=(), chosen_str=(), chosen_hex=(),
         reserve_audio_dma=False, sensors_pack=None, bt_adt=False, no_wallpaper_png=False,
         base_payload=None, unique_chip_id=None, memory_class=None, cam_adt=True):
    audit = _load_audit()
    if base_payload is not None:
        base = Path(base_payload)
    elif os.environ.get('ELDEN_BASE_PAYLOAD'):
        base = Path(os.environ['ELDEN_BASE_PAYLOAD'])
    else:
        base = ROOT / 'elden-upstream-board/out/24b156-a830-metal-dt/payload.img'
    file = candidate / 'payload.img'
    assert not file.exists()
    kernel = kernel_dir / 'kernel.macho'
    record = json.loads((kernel_dir / 'kernel.json').read_text())
    assert record['candidate_sha256'] == digest(kernel)
    assert not record['missing'] and sum(sum(s.values()) for s in record['stubbed'].values()) == 5

    baseline_addon = GPU / 'glass-wallpaper/system.gpuaddon'
    source = gallery_addon or baseline_addon
    blob = source.read_bytes()
    addon_io = runpy.run_path(str(ROOT / 'UniXNU-upstream/scripts/addon-add-dir.py'))
    entries = addon_io['read'](source)
    assert len(entries) == len({name for name, _, _ in entries})
    about_entries, about_signatures = [], {}
    if about_overlay:
        assert gallery_addon and wallpaper_class_d
        about_builder = runpy.run_path(str(GPU.parent / 'about/build_elden_about.py'))
        about_entries, about_signatures = about_builder['overlay_entries'](about_overlay)
    wifi_entries, wifi_signatures = [], {}
    if wifi_overlay:
        assert gallery_addon and wallpaper_class_d
        wmeta = json.loads(wifi_overlay.read_text())
        wdir = wifi_overlay.parent
        for item in wmeta['wifi_entries']:
            wname = item['name']
            wmode = int(item['mode'], 8)
            wdata = (wdir / wname).read_bytes()
            assert hashlib.sha256(wdata).hexdigest() == item['sha256'], wname
            wifi_entries.append((wname, wmode, wdata))
        wifi_signatures = {
            'unixnu-wpa_supplicant': wmeta['supplicant_cdhash'],
            'launchd.plist': wmeta['launchd_cache_cdhash'],
        }
    appsync_entries, appsync_signatures, appsync_categories = [], {}, {}
    if appsync_overlay:
        assert gallery_addon and wallpaper_class_d and wifi_overlay
        asmeta = json.loads(appsync_overlay.read_text())
        asdir = appsync_overlay.parent
        override_map = {}
        for item in asmeta['wifi_xpc_override']['entries']:
            odata = (asdir / item['rel']).read_bytes()
            assert hashlib.sha256(odata).hexdigest() == item['sha256'], item['name']
            override_map[item['name']] = (int(item['mode'], 8), odata)
        wifi_entries = [
            (wname, *override_map[wname]) if wname in override_map else (wname, wmode, wdata)
            for wname, wmode, wdata in wifi_entries
        ]
        wifi_signatures['launchd.plist'] = asmeta['wifi_xpc_override']['launchd_cache_cdhash']
        for item in asmeta['appsync_entries']:
            adata = (asdir / item['rel']).read_bytes()
            assert hashlib.sha256(adata).hexdigest() == item['sha256'], item['name']
            appsync_entries.append((item['name'], int(item['mode'], 8), adata))
        appsync_signatures = dict(asmeta['signatures'])
        appsync_categories = {k: int(v) for k, v in asmeta['trust_categories'].items()}
    iris_entries = []
    if iris_fw:
        iris_data = iris_fw.read_bytes()
        iris_entries.append(('vpu/vpu35_4v.mbn', 0o644, iris_data))
    sensors_entries = []
    if sensors_pack:
        sensors_data = sensors_pack.read_bytes()
        assert sensors_data[:8] == b'SSCPACK1', f'invalid sensors pack magic: {sensors_pack}'
        sensors_entries.append(('sensors/pack.bin', 0o644, sensors_data))
    base_asset_count = 6 if no_wallpaper_png else 27
    assert len(entries) == base_asset_count + len(about_entries) + len(wifi_entries) + len(appsync_entries) + len(iris_entries) + len(sensors_entries)
    base_plugin = addon_io['read'](ROOT / 'elden-upstream-board/out/24b156-a830-glass-trace/glass-plugin-only.gpuaddon')
    if bonded_plugin:
        assert reserve_dpu_buffer and gallery_addon and display_profile == 'gpu-120'
        assert bonded_plugin.name == 'NativeAdrenoMetal.bundle'
    if turnip_sha256:
        assert bonded_plugin and digest(bonded_plugin / 'libvulkan_freedreno.dylib') == turnip_sha256
    if gallery_addon:
        assert wallpaper_class_d
        audit.PLUGIN = bonded_plugin.parent if bonded_plugin else GPU / 'gallery-userspace/build/adreno-metal-plugin27'
        relinked = {'NativeAdrenoMetal', '_CodeSignature/CodeResources', 'gpu-build.json'}
        if turnip_sha256:
            relinked.add('libvulkan_freedreno.dylib')
        expected_plugin = []
        for name, mode, content in base_plugin:
            relative = name.removeprefix('addons/NativeAdrenoMetal.bundle/')
            if relative in relinked:
                content = (audit.PLUGIN / 'NativeAdrenoMetal.bundle' / relative).read_bytes()
            expected_plugin.append((name, mode, content))
    else:
        audit.PLUGIN = GPU / 'glass-userspace/build/adreno-metal-plugin27'
        expected_plugin = base_plugin
    assert entries[:6] == expected_plugin
    expected_assets = []
    if not no_wallpaper_png:
        for directory, prefix in (('ipados27-background', 'wallpaper'), ('ipados27-floating', 'wallpaper-floating')):
            expected_assets.extend((f'{prefix}/{asset.name}', 0o644, asset.read_bytes())
                                   for asset in sorted((baseline_addon.parent / directory).iterdir()))
    assert entries[6:] == expected_assets + about_entries + wifi_entries + appsync_entries + iris_entries + sensors_entries
    signatures = audit.verify_signatures({name: (mode, data) for name, mode, data in expected_plugin}, smoke=False)
    signatures.update(about_signatures)
    signatures.update(wifi_signatures)
    signatures.update(appsync_signatures)
    # Stock 24B156 Apple PeerTimeSyncPlugin (apple.timed.PeerTimeSyncPlugin) is ad-hoc signed
    # on sealed SystemOS but omitted from Apple's 7 IPSW trust caches; sibling plugins use cc=2.
    signatures['PeerTimeSyncPlugin'] = '601c4ac1d99bd2f528d74d589d6cbfbc8f007a02'
    trust_categories = {'PeerTimeSyncPlugin': 2}
    if wifi_overlay:
        # Category 5 satisfies LaunchTypeSystemServicePolicy (bit 5 in 0x000890BA) with vc==1
        # and parent==launchd; Category 2 matches stock Module 0 launchd.plist (entry 849).
        trust_categories['unixnu-wpa_supplicant'] = 5
        trust_categories['launchd.plist'] = 2
    trust_categories.update(appsync_categories)
    original_trust = audit.read_image_file(base, audit.TRUST_PATH)
    trust, _, original_modules = audit.append_trust(
        original_trust, signatures,
        expected_hash_count=2 + len(about_signatures) + len(wifi_signatures) + len(appsync_signatures) + 1,
        categories=trust_categories,
    )

    adt = audit.parse_adt(audit.read_image_file(base, audit.ADT_PATH))
    if wifi_overlay:
        arm_io = audit.adt_child(adt, 'arm-io')
        if not any(c.name == 'wlan' for c in arm_io.children):
            arm_io.children.append(type(arm_io)(
                name='wlan',
                properties={'name': b'wlan\x00', 'compatible': b'qcom,wcn7850\x00', 'status': b'okay\x00'},
                children=[],
            ))
    if bt_adt:
        arm_io = audit.adt_child(adt, 'arm-io')
        if not any(c.name == 'bluetooth' for c in arm_io.children):
            arm_io.children.append(type(arm_io)(
                name='bluetooth',
                properties={
                    'name': b'bluetooth\x00',
                    'compatible': b'qcom,wcn7861-bt\x00',
                    'status': b'okay\x00',
                    'transport-encoding': struct.pack('<I', 1),
                    'transport-speed': struct.pack('<I', 8000000),
                },
                children=[],
            ))
        product = audit.adt_child(adt, 'product')
        product.properties.setdefault('bluetooth-le', struct.pack('<I', 1))
    if cam_adt:
        apply_cam_adt(adt, audit.adt_child)
    if product_p3:
        product = audit.adt_child(adt, 'product')
        product.properties['artwork-scale-factor'] = struct.pack('<I', 2)
        product.properties['artwork-device-idiom'] = b'pad\x00'
        product.properties['artwork-display-gamut'] = b'P3\x00'
        # 0x8da (2266) = iPad mini 6/7: matches 8.8" icon/grid proportions and omits 4:3 iPad Pro Display Zoom presets
        product.properties['artwork-device-subtype'] = struct.pack('<I', 0x8da)
        product.properties['display-corner-radius'] = b'\x12\x00\x00\x00\x01\x00\x00\x00'
    chosen = audit.adt_child(adt, 'chosen')
    # Enforce stock XNU 1x DEVELOPMENT SCHED_HYGIENE_DEBUG timeout (12000 ticks = 625 us @ 19.2 MHz,
    # matching Apple Silicon's 500 us @ 24 MHz) — do NOT inflate interrupt-masked-scale to mask stalls.
    # Root causes fixed instead: (1) elden_usb_putc() no longer runs DWC3 MMIO + 2x SMC watchdog pets
    # with IRQs masked; (2) ArmCpu::signalCPU()/interrupt() removed per-IPI OSDynamicCast RTTI walks,
    # outer-shareable `dsb sy` after Device-nGnRnE GICD_ISPENDR writes, and cross-cluster shared-counter
    # false sharing under pset_lock; (3) THREAD_UPDATE_SIZE tightened 128 -> 32; (4) Iris runtime PM
    # preserves shared mmcx.lvl while Display/MDSS is active (mask=0x17).
    mt = next((c for c in chosen.children if c.name == 'machine-timeouts'), None)
    if mt is None:
        mt = type(chosen)(name='machine-timeouts', properties={'name': b'machine-timeouts\x00'}, children=[])
        chosen.children.append(mt)
    mt.properties['interrupt-masked-scale'] = struct.pack('<I', 1)
    mt.properties['interrupt-masked-b-scale'] = struct.pack('<I', 1)
    memory_map = audit.adt_child(chosen, 'memory-map')
    assert 'ephemeral-storage' not in chosen.properties and 'GpuAddon' not in memory_map.properties
    memory_map.properties['GpuAddon'] = bytes(16)
    if reserve_dpu_buffer:
        assert display_profile == 'gpu-120'
        properties = chosen.properties
        scanout_pa, scanout_size = 0xba000000, 0x1618000
        outside = properties['darwinboot-memory-outside']
        assert outside and not len(outside) % 16 and not any(outside)
        kept = properties['darwinboot-memory-outside-kept']
        addresses = [scanout_pa, scanout_pa + scanout_size] if bonded_plugin else [scanout_pa]
        assert kept
        for address in addresses:
            assert all(old + size <= address or address + scanout_size <= old
                       for old, size in struct.iter_unpack('<QQ', kept))
            kept += struct.pack('<QQ', address, scanout_size)
        properties['darwinboot-memory-outside-kept'] = kept
        loader_inputs = properties.setdefault('darwinboot-loader-inputs', bytes(64))
        assert loader_inputs == bytes(64)
    if reserve_audio_dma:
        audio_pa, audio_size = 0xbcc30000, 0x10000
        kept = chosen.properties['darwinboot-memory-outside-kept']
        assert kept and all(old + size <= audio_pa or audio_pa + audio_size <= old
                            for old, size in struct.iter_unpack('<QQ', kept))
        chosen.properties['darwinboot-memory-outside-kept'] = kept + struct.pack('<QQ', audio_pa, audio_size)
        assert 'elden-audio-dma' not in chosen.properties
        chosen.properties['elden-audio-dma'] = struct.pack('<I', audio_pa)
    if text_fixups:
        # Signed-text fixups (unixnu patches/xnu-12377/native-text-fixup.patch): applied after page validation, only when the
        # original bytes match. Entries <file>,<hex offset>,<original hex>,<replacement hex>, NUL-separated in /chosen/text-fixups.
        for fixup in text_fixups:
            name, offset, original, replacement = fixup.split(',')
            int(offset, 16); bytes.fromhex(original); bytes.fromhex(replacement)
            assert len(original) == len(replacement) <= 32 and len(name) < 64, fixup
        assert 'text-fixups' not in chosen.properties
        chosen.properties['text-fixups'] = b''.join(f.encode() + b'\0' for f in text_fixups)
    # board.toml [os_overrides.<os>.adt.chosen.u32] only reaches an ADT built by `unixnu payload`; this pack starts from the frozen
    # base payload's ADT, so a /chosen u32 an image flavour needs (USB M1: elden-usb, elden-usb-hold, ...) is added here. Never overwrites.
    for item in chosen_u32:
        name, value = item.split('=', 1)
        assert name and len(name) < 32 and name not in chosen.properties, item
        chosen.properties[name] = struct.pack('<I', int(value, 0))
    # The same for a NUL-terminated string (elden-ps-threads=bili-universal,videocodecd: the kernel's thread dump reads the
    # /chosen property when the boot-arg is absent, into a 128-byte buffer). Never overwrites.
    for item in chosen_str:
        name, value = item.split('=', 1)
        data = value.encode('ascii') + b'\0'
        assert name and len(name) < 32 and name not in chosen.properties, item
        assert 1 < len(data) <= 255 and b'\0' not in data[:-1], item
        chosen.properties[name] = data
    # Raw hex bytes for /chosen (e.g. 16-byte syscfg/CLHS housing-color). Never overwrites.
    for item in chosen_hex:
        name, value = item.split('=', 1)
        data = bytes.fromhex(value)
        assert name and len(name) < 32 and name not in chosen.properties, item
        assert 0 < len(data) <= 128, item
        chosen.properties[name] = data
    # The same for /product (Root-406: `udid-version = 2`, as Apple's J820 ADT has, makes MobileGestalt derive UniqueDeviceID from
    # /chosen chip-id + unique-chip-id instead of answering all 'f'). Never overwrites, so it cannot collide with --product-p3.
    for item in product_u32:
        name, value = item.split('=', 1)
        product = audit.adt_child(adt, 'product')
        assert name and len(name) < 32 and name not in product.properties, item
        product.properties[name] = struct.pack('<I', int(value, 0))
    for item in product_str:
        name, value = item.split('=', 1)
        product = audit.adt_child(adt, 'product')
        data = value.encode('ascii') + b'\0'
        assert name and len(name) < 32 and name not in product.properties, item
        assert 1 < len(data) <= 255 and b'\0' not in data[:-1], item
        product.properties[name] = data
    chip_id_val = None
    if unique_chip_id is not None:
        chip_id_val = _parse_unique_chip_id(unique_chip_id) if isinstance(unique_chip_id, str) else int(unique_chip_id)
        assert 0 < chip_id_val <= 0xFFFFFFFFFFFFFFFF, unique_chip_id
        # Overwrite /chosen/unique-chip-id so every unit derives its own Wi-Fi MAC, BT BD_ADDR, UDID & SoftwareAES keys.
        chosen.properties['unique-chip-id'] = struct.pack('<Q', chip_id_val)
    if memory_class is not None:
        assert memory_class in (7, 8), memory_class
        product = audit.adt_child(adt, 'product')
        assert 'device-perf-memory-class' not in product.properties, (
            'cannot combine --memory-class with --product-u32 device-perf-memory-class=...'
        )
        product.properties['device-perf-memory-class'] = struct.pack('<I', memory_class)
    encoded = audit.encode_adt(adt)
    original_menu = audit.read_image_file(base, audit.MENU_PATH).decode()
    document = tomllib.loads(original_menu)
    entry, = [item for item in document['entry'] if item.get('path') == 'Payloads/kernel.macho']
    old = entry['args']
    tokens = old.split()
    assert {'data-persist=2', 'elden-persist-probe=2', 'elden-a830-metal=232'} <= set(tokens)
    assert all(arg.split('=', 1)[0] not in {'data-reset', 'ephemeral-storage', 'gpu-addon', 'elden-a830-smoke'}
               for arg in tokens)
    entry['args'] = old + ' elden-a830-system=232'
    if wallpaper_class_d:
        entry['args'] += ' elden-wallpaper-class-d=1'
    if gallery_diagnostics or display_profile:
        assert wallpaper_class_d
        diagnostics = {'armcpu-diagnostics=1', '-no_slto_panic',
                       'interrupt-masked-debug-mode=0', '-enable_kprintf_spam'}
        tokens = entry['args'].split()
        assert diagnostics <= set(tokens) and tokens.count('autoreset=300') == 1
        tokens = ['autoreset=480' if token == 'autoreset=300' else token
                  for token in tokens if token not in diagnostics]
        if gallery_diagnostics:
            tokens += ['elden-wallpaper-gallery=1', 'elden-ps=65', 'elden-ps-threads=Poster,duet']
        if display_profile:
            tokens.append('elden-present-trace=1')
            if display_profile in ('gpu-60', 'gpu-120'):
                tokens.extend(('fb-gpu=1', 'early-retire=0'))
            if display_profile == 'trace-120':
                tokens.extend(('fb-gpu=0', 'early-retire=0'))
            if display_profile in ('trace-120', 'gpu-120'):
                assert tokens.count('vsync=60') == 1
                tokens[tokens.index('vsync=60')] = 'vsync=120'
        entry['args'] = ' '.join(tokens)
    if wide_gpu:
        entry['args'] = entry['args'].replace(' armcpu-diagnostics=1', '') + ' elden-a830-va=16'
    if gpu_opp is not None:
        assert display_profile and 1 <= gpu_opp <= (9 if bonded_plugin else 7)
        entry['args'] += f' elden-a830-opp={gpu_opp}'
    # The AES probe requires an explicit value of 1. Reclaim its disabled
    # token so the payload fits the existing 1024-byte argument field.
    tokens = entry['args'].split()
    if 'elden-software-aes=0' in tokens:
        assert tokens.count('elden-software-aes=0') == 1
        tokens.remove('elden-software-aes=0')
        if about_overlay:
            tokens.append('elden-about=1')
        entry['args'] = ' '.join(tokens)
    elif about_overlay:
        entry['args'] += ' elden-about=1'
    if bonded_plugin:
        entry['args'] += ' elden-flip=1'
        tree = kernel_dir.parent / 'tree'
        wire = 'drivers/GopFramebuffer/NativeGOPFlipWire.h'
        wire_hash = digest(tree / wire)
        plugin_report = json.loads((bonded_plugin / 'gpu-build.json').read_text())
        assert plugin_report['gop_flip_wire_sha256'] == wire_hash
        archive_report = tree / 'build/native-legacy-display/build-report.json'
        source_hashes = json.loads(archive_report.read_text())['source_sha256']
        assert source_hashes[wire] == wire_hash
    for token in extra_args:
        assert '=' in token and token.split('=', 1)[0] not in {t.split('=', 1)[0] for t in entry['args'].split()}, token
        entry['args'] += ' ' + token
    assert len(entry['args']) < 1024 and original_menu.count(f'args = "{old}"') == 1
    new_menu = original_menu.replace(f'args = "{old}"', f'args = "{entry["args"]}"')
    assert tomllib.loads(new_menu) == document

    add = {audit.KERNEL_PATH: kernel.read_bytes(), audit.ADT_PATH: encoded,
           audit.MENU_PATH: new_menu.encode(), audit.TRUST_PATH: trust, audit.ADDON_PATH: blob}
    original = audit.inventory(base)
    kind, label, serial, mailbox = audit.fat_metadata(base)
    assert kind == 'FAT32' and label == 'ELDENRAM' and mailbox is None
    with tempfile.TemporaryDirectory(prefix='system-gpu-fat-', dir=candidate) as tmp:
        stage = Path(tmp)
        subprocess.run(['mcopy', '-s', '-i', base, '::/EFI', stage], check=True)
        for name, value in add.items():
            (stage / name).write_bytes(value)
        image = stage / 'new.img'
        with image.open('wb') as disk:
            disk.truncate((184 << 20) if sensors_pack else ((180 << 20) if (appsync_overlay and iris_fw) else ((176 << 20) if appsync_overlay else (168 << 20))))
        subprocess.run(['mformat', '-i', image, '-F', '-v', label, '-N', hex(serial), '::'], check=True)
        subprocess.run(['mcopy', '-s', '-i', image, stage / 'EFI', '::'], check=True)
        assert audit.fat_metadata(image) == audit.fat_metadata(base)
        assert audit.inventory(image) == original | {audit.ADDON_PATH}
        for name in original:
            if not name.endswith('/') and name not in add:
                assert audit.fingerprint(image, name) == audit.fingerprint(base, name), name
        assert all(audit.read_image_file(image, name) == value for name, value in add.items())
        seed = audit.read_image_file(image, audit.DATA_PATH)
        data_seed_bytes, _ = audit.read_seed(seed)
        assert data_seed_bytes >= MIN_DATA_SEED_BYTES and (data_seed_bytes % 4096) == 0, (
            f'Data seed logical size {data_seed_bytes} must be >= {MIN_DATA_SEED_BYTES} (3 GiB) and 4096-byte aligned'
        )
        audit.verify_candidate_trust(audit.read_image_file(image, audit.TRUST_PATH), trust)
        shutil.move(image, file)
    manifest = dict(text_fixups=list(text_fixups), payload_sha256=digest(file), kernel_sha256=digest(kernel), kernel_bytes=kernel.stat().st_size,
                    addon_sha256=digest(source), data_seed_bytes=data_seed_bytes, data_seed_sha256=audit.sha256(seed),
                    boot_args=entry['args'], signatures=signatures, stock_trust_modules=original_modules)
    if chip_id_val is not None:
        manifest['unique_chip_id'] = f'0x{chip_id_val:016x}'
    if memory_class is not None:
        manifest['memory_class'] = memory_class
    if chosen_u32:
        manifest['chosen_u32'] = list(chosen_u32)
    if chosen_str:
        manifest['chosen_str'] = list(chosen_str)
    if chosen_hex:
        manifest['chosen_hex'] = list(chosen_hex)
    if product_u32:
        manifest['product_u32'] = list(product_u32)
    if product_str:
        manifest['product_str'] = list(product_str)
    if no_wallpaper_png:
        manifest['no_wallpaper_png'] = True
    if cam_adt:
        manifest['cam_adt'] = True
    if reserve_dpu_buffer:
        manifest['scanout_test_reservation'] = {'pa': hex(scanout_pa), 'bytes': scanout_size}
    if bonded_plugin:
        manifest['bonded_scanout'] = {'reserved_slots': [hex(address) for address in addresses],
                                      'slot_bytes': scanout_size, 'wire_sha256': wire_hash}
        if turnip_sha256:
            manifest['bonded_scanout']['turnip_sha256'] = turnip_sha256
    (candidate / 'payload-audit.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(f'Verified original Data, stock trust, {len(signatures)} owner binaries and addon in {file}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('kernel_dir', type=Path)
    parser.add_argument('--wallpaper-class-d', action='store_true')
    parser.add_argument('--gallery-diagnostics', action='store_true')
    parser.add_argument('--wide-gpu', action='store_true')
    parser.add_argument('--gallery-addon', type=Path)
    parser.add_argument('--display-profile', choices=('trace-60', 'trace-120', 'gpu-60', 'gpu-120'))
    parser.add_argument('--gpu-opp', type=int, choices=range(1, 10))
    parser.add_argument('--about-overlay', type=Path)
    parser.add_argument('--reserve-dpu-buffer', action='store_true')
    parser.add_argument('--bonded-plugin', type=Path)
    parser.add_argument('--turnip-sha256')
    parser.add_argument('--extra-arg', action='append', default=[], help='append one new key=value kernel argument')
    parser.add_argument('--text-fixup', action='append', default=[], help='file,hexoffset,original,replacement')
    parser.add_argument('--wifi-overlay', type=Path, help='wifi-overlay.json for Phase 3 supplicant + /arm-io/wlan ADT')
    parser.add_argument('--product-p3', action='store_true', help='populate J820 @2x P3 artwork/gamut properties in /product ADT')
    parser.add_argument('--appsync-overlay', type=Path, help='appsync-overlay.json for UniXNU AppSync + unixnu-appinstd')
    parser.add_argument('--chosen-u32', action='append', default=[], metavar='NAME=VALUE',
                        help='add one u32 property to the ADT /chosen (refuses an existing name)')
    parser.add_argument('--chosen-str', action='append', default=[], metavar='NAME=VALUE',
                        help='add one NUL-terminated ASCII string (<= 127 chars) to the ADT /chosen (refuses an existing name)')
    parser.add_argument('--chosen-hex', action='append', default=[], metavar='NAME=HEX',
                        help='add one raw hex byte blob (<= 128 bytes) to the ADT /chosen (refuses an existing name)')
    parser.add_argument('--product-u32', action='append', default=[], metavar='NAME=VALUE',
                        help='add one u32 property to the ADT /product, e.g. udid-version=2 (refuses an existing name)')
    parser.add_argument('--product-str', action='append', default=[], metavar='NAME=VALUE',
                        help='add one NUL-terminated ASCII string (<= 127 chars) to the ADT /product (refuses an existing name)')
    parser.add_argument('--no-wallpaper-png', action='store_true',
                        help='omit 21-file PNG wallpaper overlay from system.gpuaddon so stock Apple HEIC wallpapers render')
    parser.add_argument('--iris-fw', type=Path, help='signed stock vpu35_4v.mbn firmware staged into vpu/vpu35_4v.mbn')
    parser.add_argument('--sensors-pack', type=Path, help='stock SSCPACK1 pack.bin staged into sensors/pack.bin')
    parser.add_argument('--reserve-audio-dma', action='store_true', help='reserve 64 KiB <4GiB audio DMA carveout at 0xbcc30000')
    parser.add_argument('--bt-adt', action='store_true', help='populate /arm-io/bluetooth + /product/bluetooth-le in ADT for WCN7861 Phase 2')
    parser.add_argument('--cam-adt', action='store_true', default=True,
                        help='populate /arm-io/isp + /product/camera in ADT for Camera.app & Photo Booth.app (default: enabled)')
    parser.add_argument('--no-cam-adt', action='store_false', dest='cam_adt',
                        help='omit /arm-io/isp + /product/camera from ADT')
    parser.add_argument('--base-payload', type=Path, default=None,
                        help='base FAT32 payload.img template (default: $ELDEN_BASE_PAYLOAD or workspace reference path)')
    parser.add_argument('--unique-chip-id', type=str, default=None, metavar='HEX64',
                        help='per-unit 64-bit hex /chosen/unique-chip-id (unique Wi-Fi MAC, BT BD_ADDR, UDID, SoftwareAES keys)')
    parser.add_argument('--memory-class', type=int, choices=(7, 8), default=None,
                        help='set /product/device-perf-memory-class (7 for 12 GB TB322FC, 8 for 16 GB TB322FC)')
    options = parser.parse_args()
    pack(options.candidate, options.kernel_dir, options.wallpaper_class_d, options.gallery_diagnostics,
         options.wide_gpu, options.gallery_addon, options.display_profile, options.gpu_opp, options.about_overlay,
         options.reserve_dpu_buffer, options.bonded_plugin, options.turnip_sha256, tuple(options.extra_arg),
         tuple(options.text_fixup), options.wifi_overlay, options.product_p3, options.appsync_overlay, options.iris_fw,
         chosen_u32=tuple(options.chosen_u32), product_u32=tuple(options.product_u32),
         product_str=tuple(options.product_str), chosen_str=tuple(options.chosen_str), chosen_hex=tuple(options.chosen_hex),
         reserve_audio_dma=options.reserve_audio_dma, sensors_pack=options.sensors_pack, bt_adt=options.bt_adt,
         no_wallpaper_png=options.no_wallpaper_png, base_payload=options.base_payload,
         unique_chip_id=options.unique_chip_id, memory_class=options.memory_class, cam_adt=options.cam_adt)

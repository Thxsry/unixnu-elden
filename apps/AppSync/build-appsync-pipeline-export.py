#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build only an explicit, isolated fixed PIPE-v3 export derivative of v38.

Refuse unless the reconstructed stock v37/v38 daemon exactly matches the
existing executable bytes (except LC_UUID and the resulting signature) and
entitlements. Never modify the input overlay or the normal builder.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
DAEMON = 'libexec/unixnu-appinstd'
ENHANCERS = (
    ('30', 'apply_v30_appinstd_enhancements'), ('31', 'apply_v31_mem_enhancements'),
    ('32', 'apply_v32_pm_enhancements'), ('34', 'apply_v34_haptics_enhancements'),
    ('35', 'apply_v35_camera_enhancements'), ('35b', 'apply_v35b_security_hardening'),
    ('36', 'apply_v36_avcapture_hardening'), ('37', 'apply_v37_fairplay_and_cam_enhancements'),
)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def reconstruct(work, camera):
    source = work/'unixnu-appinstd.m'
    shutil.copyfile(HERE/'unixnu-appinstd.m', source)
    subprocess.run(['patch', '-p1', '--fuzz=0', '-i', str(HERE/'patches/0001-appinstd-haptics-and-hwstatus.patch')],
                   cwd=work, check=True)
    text = source.read_text()
    for version, fn in ENHANCERS:
        spec = importlib.util.spec_from_file_location('appsync_v'+version, HERE/f'build-appsync-v{version}.py')
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        module.CAM_P3 = camera
        text = getattr(module, fn)(text)
    source.write_text(text)
    return source


def inject(text):
    # Add only one function and exact route. The v37 central token gate and
    # all other routes remain byte-for-byte unchanged.
    fn_anchor = 'static void handlePmDiag(int fd) {'
    route_anchor = '        if ([method isEqualToString:@"GET"] && [path isEqualToString:@"/shot"]) {'
    auth = 'if (!hasValidToken && !allowLoopbackRelayWrite)'
    if text.count(fn_anchor) != 1 or text.count(route_anchor) != 1 or text.count(auth) != 1 or text.index(auth) > text.index(route_anchor):
        raise ValueError('reviewed authenticated route anchors changed')
    helper = r'''#if defined(ELDEN_PIPE_EXPORT) && ELDEN_PIPE_EXPORT
#include "PipelineTraceExport.h"
static void handlePipelineExport(int fd) {
    char boot[40] = {0}; size_t n = sizeof boot - 1; uint8_t uuid[16];
    EldenPipeSnapshot snapshot = {0};
    if (sysctlbyname("kern.bootsessionuuid", boot, &n, NULL, 0) ||
        !elden_pipe_uuid(boot, uuid) || !elden_pipe_read_current(uuid, &snapshot)) {
        sendJson(fd, 409, "Conflict", @{@"ok": @NO, @"error": @"no_unique_valid_current_pipe_trace"});
        return;
    }
    sendResponse(fd, 200, "OK", "application/octet-stream", (const char *)snapshot.bytes, snapshot.size);
    elden_pipe_dispose(&snapshot);
}
#endif

'''
    route = r'''#if defined(ELDEN_PIPE_EXPORT) && ELDEN_PIPE_EXPORT
        if ([path isEqualToString:@"/pipeline/trace"]) {
            // The central bearer-token gate above already authenticated this
            // exact route. It is not the loopback POST /relay exception.
            if (![method isEqualToString:@"GET"]) {
                sendJson(fd, 405, "Method Not Allowed", @{@"ok": @NO, @"error": @"method_not_allowed"});
            } else if (query.length || headers[@"transfer-encoding"] ||
                       (headers[@"content-length"] && ![headers[@"content-length"] isEqualToString:@"0"])) {
                sendJson(fd, 400, "Bad Request", @{@"ok": @NO, @"error": @"fixed_export_has_no_parameters"});
            } else {
                handlePipelineExport(fd);
            }
            free(hdrBuf);
            close(fd);
            return NULL;
        }
#endif
'''
    return text.replace(fn_anchor, helper+fn_anchor, 1).replace(route_anchor, route+route_anchor, 1)


def unsigned_identity(path):
    data = bytearray(path.read_bytes())
    if struct.unpack_from('<I', data)[0] != 0xfeedfacf:
        raise ValueError('expected single Mach-O 64-bit executable')
    ncmd = struct.unpack_from('<I', data, 16)[0]
    pos, uuid, signature = 32, None, None
    for _ in range(ncmd):
        cmd, size = struct.unpack_from('<II', data, pos)
        if size < 8 or pos+size > len(data):
            raise ValueError('invalid Mach-O load command')
        if cmd == 0x1b:
            if uuid is not None or size != 24: raise ValueError('invalid LC_UUID')
            uuid = pos+8
        elif cmd == 0x1d:
            if signature is not None or size != 16: raise ValueError('invalid LC_CODE_SIGNATURE')
            signature = struct.unpack_from('<II', data, pos+8)
        pos += size
    if uuid is None or signature is None or sum(signature) != len(data):
        raise ValueError('expected UUID and terminal signature')
    data[uuid:uuid+16] = b'\0'*16
    # The signature is not executable content; compare all preceding bytes,
    # including its load-command size/offset, and compare entitlements separately.
    return bytes(data[:signature[0]])


def entitlements(path):
    return plistlib.loads(subprocess.check_output(['codesign', '-d', '--entitlements', ':-', str(path)], stderr=subprocess.DEVNULL))


def sign_details(path):
    subprocess.run(['codesign', '--verify', '--strict', str(path)], check=True)
    d = subprocess.run(['codesign', '-d', '--verbose=4', str(path)], capture_output=True, text=True, check=True).stderr
    if not re.search(r'^Page size=4096$', d, re.M) or not re.search(r'^Hash type=sha256', d, re.M):
        raise ValueError('wrong signature page/hash kind')
    return {'cdhash': re.search(r'^CDHash=([a-f0-9]{40})$', d, re.M)[1],
            'identifier': re.search(r'^Identifier=(.+)$', d, re.M)[1]}


def compile_one(source, out, camera, info, ent, enabled):
    sdk = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    cmd = ['xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-fobjc-arc', '-O2',
           '-Wall', '-Wextra', '-Werror', '-framework', 'Foundation', '-I', str(camera),
           '-framework', 'IOSurface', '-framework', 'ImageIO', '-framework', 'CoreGraphics',
           '-framework', 'QuartzCore', '-framework', 'AVFoundation', '-framework', 'CoreMedia', '-framework', 'CoreVideo',
           '-Wl,-sectcreate,__TEXT,__info_plist,'+str(info)]
    if enabled: cmd += ['-DELDEN_PIPE_EXPORT=1', '-I', str(HERE)]
    subprocess.run(cmd+[str(source), '-o', str(out)], check=True)
    subprocess.run(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--digest-algorithm', 'sha256', '--timestamp=none',
                    '--identifier', 'org.unixnu.appinstd', '--entitlements', str(ent), str(out)], check=True)
    return sign_details(out)


def tree_identity(root):
    return {str(p.relative_to(root)): ('link', str(p.readlink())) if p.is_symlink() else ('file', sha(p))
            for p in root.rglob('*') if p.is_symlink() or p.is_file()}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--enable-pipeline-export', action='store_true', help='explicitly build the diagnostic-only derivative (default off)')
    p.add_argument('--base-overlay', type=Path, required=True)
    p.add_argument('--camera-headers', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    if not a.enable_pipeline_export: p.error('no output unless --enable-pipeline-export is explicitly selected')
    base, camera, dst = a.base_overlay.resolve(), a.camera_headers.resolve(), a.output.resolve()
    if dst.exists() or dst == base or base in dst.parents or dst in base.parents: p.error('output must be a new independent directory')
    meta = json.loads((base/'appsync-overlay.json').read_text())
    original = base/DAEMON
    original_sign = sign_details(original)
    original_sha = sha(original)
    if (meta.get('build') != '24B156' or original_sha != meta['files'][DAEMON]['sha256'] or
        original_sign['cdhash'] != meta['signatures']['unixnu-appinstd'] or original_sign['identifier'] != 'org.unixnu.appinstd'):
        p.error('base overlay daemon identity is not the manifest identity')
    if b'/pipeline/trace' in original.read_bytes(): p.error('base must be the normal daemon')
    previous = tree_identity(base)
    ent_data = entitlements(original)
    with tempfile.TemporaryDirectory(prefix='appsync-pipeline-export-') as temp:
        work = Path(temp)
        source = reconstruct(work, camera)
        original_source_sha = sha(source)
        info = work/'appinstd-Info.plist'
        info.write_bytes(plistlib.dumps({'CFBundleIdentifier':'org.unixnu.appinstd','CFBundleName':'unixnu-appinstd',
            'CFBundleExecutable':'unixnu-appinstd','CFBundleVersion':'1','CFBundleShortVersionString':'1.0',
            'NSCameraUsageDescription':'TB322FC Dual Camera verification service'}))
        ent = work/'entitlements.plist';ent.write_bytes(plistlib.dumps(ent_data))
        rebuilt = work/'baseline'
        compile_one(source, rebuilt, camera, info, ent, False)
        if unsigned_identity(original) != unsigned_identity(rebuilt) or entitlements(rebuilt) != ent_data:
            raise SystemExit('Refusing: reconstructed baseline differs beyond UUID/signature or entitlements')
        source.write_text(inject(source.read_text()))
        candidate = work/'candidate'
        sign = compile_one(source, candidate, camera, info, ent, True)
        if entitlements(candidate) != ent_data or b'/pipeline/trace' not in candidate.read_bytes():
            raise SystemExit('Refusing: endpoint/entitlement verification failed')
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(base, dst, symlinks=True)
        shutil.copyfile(candidate, dst/DAEMON)
        result = {'sha256':sha(dst/DAEMON), 'bytes':(dst/DAEMON).stat().st_size, **sign}
        meta['files'][DAEMON].update(result)
        meta['signatures']['unixnu-appinstd'] = sign['cdhash']
        entries = [e for e in meta['appsync_entries'] if e['rel'] == DAEMON]
        if len(entries) != 1: raise SystemExit('unexpected daemon entry count')
        entries[0].update(sha256=result['sha256'], bytes=result['bytes'])
        (dst/'appsync-overlay.json').write_text(json.dumps(meta, indent=2)+'\n')
        after = tree_identity(dst)
        changed = {k for k in set(previous)|set(after) if previous.get(k)!=after.get(k)}
        if changed != {DAEMON, 'appsync-overlay.json'} or tree_identity(base) != previous:
            raise SystemExit('Refusing: overlay copy changed more than the diagnostic daemon/manifest')
        sign_details(dst/DAEMON)
        provenance = {'baseline_daemon_sha256':original_sha, 'baseline_reproduced_sha256':sha(rebuilt),
                      'baseline_normalized_identity_sha256':hashlib.sha256(unsigned_identity(original)).hexdigest(),
                      'baseline_source_sha256':original_source_sha, 'diagnostic_source_sha256':sha(source),
                      'export_helper_sha256':sha(HERE/'PipelineTraceExport.h'), 'base_entitlements_match':True,
                      'changed_files':sorted(changed), 'diagnostic_daemon':result}
        dst.with_name(dst.name+'.provenance.json').write_text(json.dumps(provenance, indent=2)+'\n')
    print(f'PASS: isolated fixed PIPE export {dst}; normal base unchanged; CDHash={result["cdhash"]}')


if __name__ == '__main__': main()

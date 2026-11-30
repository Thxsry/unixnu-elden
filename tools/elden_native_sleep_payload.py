#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inspect or clone an Elden RAM payload with native sleep explicitly enabled.

PE_get_default("sleep-disabled") reads /defaults, not /chosen or a boot-arg.
The usual packer inherits a frozen baseline ADT. Do not modify that baseline:
--enable requires a new output FAT image, verifies exactly one existing LE
u32 property is changed, and checks every other member is byte-identical.
This tool never boots, flashes, or alters the running device.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile


ADT_PATH = 'EFI/UniXNU/Payloads/kernel.macho.adt'
PROPERTY = b'sleep-disabled'


def property_offset(blob):
    """Find only the unique root-level /defaults/sleep-disabled property.

    Keep the original ADT encoding intact rather than re-serializing the tree.
    Reject duplicate names, truncation and incorrect value width. No general
    write-any-property interface is provided.
    """
    matches = []
    defaults_count = 0

    def read_node(offset, depth):
        nonlocal defaults_count
        if depth > 64 or offset+8>len(blob):
            raise ValueError('invalid ADT node header/depth')
        props,children=struct.unpack_from('<II',blob,offset);offset+=8
        if props>(len(blob)-offset)//36 or children>(len(blob)-offset)//8:
            raise ValueError('ADT node counts exceed available bytes')
        fields={}
        for _ in range(props):
            if offset+36>len(blob):raise ValueError('truncated ADT property')
            raw=blob[offset:offset+32]
            if b'\0' not in raw:raise ValueError('unterminated ADT property name')
            key=raw.split(b'\0',1)[0]
            size=struct.unpack_from('<I',blob,offset+32)[0];offset+=36
            if key in fields:raise ValueError('duplicate ADT property')
            if offset+size>len(blob):raise ValueError('truncated ADT property value')
            fields[key]=(offset,size)
            offset=(offset+size+3)&~3
            if offset>len(blob):raise ValueError('truncated ADT padding')
        name_pos,name_size=fields.get(b'name',(0,0))
        name=blob[name_pos:name_pos+name_size].rstrip(b'\0')
        if depth==1 and name==b'defaults':
            defaults_count+=1
            if PROPERTY in fields:matches.append(fields[PROPERTY])
        for _ in range(children):offset=read_node(offset,depth+1)
        return offset

    if read_node(0,0)!=len(blob):raise ValueError('unexpected trailing ADT bytes')
    if defaults_count!=1 or len(matches)!=1:raise ValueError('expected exactly one /defaults/sleep-disabled property')
    pos,size=matches[0]
    if size!=4:raise ValueError('/defaults/sleep-disabled is not a u32')
    value=struct.unpack_from('<I',blob,pos)[0]
    if value not in (0,1):raise ValueError('/defaults/sleep-disabled is not a boolean u32')
    return pos,value


def set_native_sleep(blob):
    offset,value=property_offset(blob)
    if value!=1:raise ValueError('source already enables native sleep; expected the disabled baseline')
    result=blob[:offset]+b'\0\0\0\0'+blob[offset+4:]
    if property_offset(result)!=(offset,0):raise ValueError('native sleep ADT verification failed')
    return result


def digest(path):
    with path.open('rb') as fp:return hashlib.file_digest(fp,'sha256').hexdigest()


def read_member(path,name):
    return subprocess.check_output(['mtype','-i',str(path),'::/'+name])


def members(path):
    data=subprocess.check_output(['mdir','-a','-b','-/','-i',str(path),'::'],text=True).splitlines()
    if not all(s.startswith('::/') and not any(c in s for c in '*?[]\\') for s in data):
        raise ValueError('unexpected FAT inventory')
    paths=[s[3:] for s in data]
    if len({s.casefold() for s in paths})!=len(paths):raise ValueError('ambiguous FAT member names')
    return set(paths)


def member_fingerprint(path,name):
    with subprocess.Popen(['mtype','-i',str(path),'::/'+name],stdout=subprocess.PIPE) as p:
        sha=hashlib.sha256();size=0
        for chunk in iter(lambda:p.stdout.read(1024*1024),b''):
            sha.update(chunk);size+=len(chunk)
        if p.wait()!=0:raise ValueError(f'failed to read FAT member {name}')
    return size,sha.hexdigest()


def fat_identity(path):
    with path.open('rb') as fp:sector=fp.read(512)
    # This port's packed RAM payload starts with a FAT32 boot sector.
    if len(sector)!=512 or sector[510:512]!=b'\x55\xaa' or struct.unpack_from('<H',sector,11)[0]!=512 or sector[82:90]!=b'FAT32   ':
        raise ValueError('expected the original 512-byte-sector FAT32 RAM payload')
    if sector[71:82].rstrip(b' ')!=b'ELDENRAM':raise ValueError('unexpected FAT volume label')
    return sector[67:82],sector[0x1c0:0x1d8]


def clone_payload(source,out,manifest=None,manifest_out=None):
    if out.exists() or out.resolve()==source.resolve():raise ValueError('output must be a new payload, not the input')
    if bool(manifest)!=bool(manifest_out):raise ValueError('supply both --manifest and --manifest-out or neither')
    if manifest_out and (manifest_out.exists() or manifest_out.resolve()==manifest.resolve() or manifest_out.resolve()==out.resolve()):
        raise ValueError('manifest output must also be new')
    old_hash=digest(source);old_member=read_member(source,ADT_PATH);new_member=set_native_sleep(old_member)
    old_meta=fat_identity(source)
    before=members(source)
    if ADT_PATH not in before:raise ValueError('ADT is absent from the FAT inventory')
    report=None
    if manifest:
        report=json.loads(manifest.read_text())
        if report.get('payload_sha256')!=old_hash:raise ValueError('source payload digest differs from supplied audit')
    out.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='elden-native-sleep-',dir=out.parent) as temp:
        temp=Path(temp);image=temp/'payload.img';adt_file=temp/'kernel.macho.adt'
        shutil.copyfile(source,image);adt_file.write_bytes(new_member)
        subprocess.run(['mcopy','-o','-i',str(image),str(adt_file),'::/'+ADT_PATH],check=True)
        if read_member(image,ADT_PATH)!=new_member or members(image)!=before or fat_identity(image)!=old_meta:
            raise ValueError('patched FAT image failed inventory/identity/ADT verification')
        for name in sorted(before):
            if not name.endswith('/') and name!=ADT_PATH and member_fingerprint(source,name)!=member_fingerprint(image,name):
                raise ValueError(f'unexpected FAT member difference: {name}')
        if digest(source)!=old_hash:raise ValueError('original payload changed during read-only copy')
        evidence={'path':'/defaults/sleep-disabled','old':1,'new':0,'input_payload_sha256':old_hash,
                  'payload_sha256':digest(image),'verified_member_count':sum(not n.endswith('/') for n in before),
                  'old_adt_sha256':hashlib.sha256(old_member).hexdigest(),'new_adt_sha256':hashlib.sha256(new_member).hexdigest()}
        # Hard-link publication avoids overwriting a concurrently created
        # destination; both temporary and destination are on the same FS.
        os.link(image,out)
        if report is not None:
            report['payload_sha256']=evidence['payload_sha256'];report['native_sleep_adt']=evidence
            created=False
            try:
                manifest_out.parent.mkdir(parents=True,exist_ok=True)
                with manifest_out.open('x') as fp:
                    created=True;fp.write(json.dumps(report,indent=2)+'\n')
            except BaseException:
                # Roll back only the new files we created, never the source
                # archive or an independently created destination.
                if created:manifest_out.unlink()
                out.unlink()
                raise
    return evidence


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--payload',type=Path,required=True,help='source packed FAT32 payload.img (read-only)')
    p.add_argument('--enable',action='store_true',help='explicitly clone a new native-sleep-enabled RAM payload')
    p.add_argument('--out',type=Path,help='required new image for --enable')
    p.add_argument('--manifest',type=Path,help='optional original payload-audit.json')
    p.add_argument('--manifest-out',type=Path,help='new audit with the resulting payload SHA')
    a=p.parse_args()
    if a.enable!=bool(a.out):p.error('--enable and --out must appear together')
    if not a.enable and (a.manifest or a.manifest_out):p.error('audit output is for an enabled clone only')
    if a.enable:result=clone_payload(a.payload,a.out,a.manifest,a.manifest_out)
    else:
        raw=read_member(a.payload,ADT_PATH);pos,value=property_offset(raw)
        result={'path':'/defaults/sleep-disabled','value':value,'value_offset':pos,'mode':'READ_ONLY'}
    print(json.dumps(result,indent=2))


if __name__=='__main__':main()

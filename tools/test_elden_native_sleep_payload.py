# SPDX-License-Identifier: BSD-2-Clause-Patent
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

from elden_native_sleep_payload import ADT_PATH, clone_payload, digest, property_offset, read_member, set_native_sleep


def adt_node(name, props=(), children=()):
    fields=[(b'name',name+b'\0'),*props]
    values=[]
    for key,data in fields:
        values.append(struct.pack('<32sI',key,len(data))+data+b'\0'*((-len(data))%4))
    return struct.pack('<II',len(fields),len(children))+b''.join(values)+b''.join(children)


def fixture(value=1):
    # The similarly named /chosen field must remain untouched.
    return adt_node(b'device-tree',children=[adt_node(b'defaults',[(b'sleep-disabled',struct.pack('<I',value))]),
                                              adt_node(b'chosen',[(b'sleep-disabled',struct.pack('<I',1))])])


class NativeSleepPayloadTests(unittest.TestCase):
    def test_exact_default_value_change(self):
        old=fixture();pos,value=property_offset(old);new=set_native_sleep(old)
        self.assertEqual(value,1)
        self.assertEqual(property_offset(new),(pos,0))
        self.assertEqual(new[:pos],old[:pos]);self.assertEqual(new[pos+4:],old[pos+4:])
        with self.assertRaises(ValueError):set_native_sleep(new)

    def test_no_chosen_or_nested_fallback(self):
        nested=adt_node(b'device-tree',children=[adt_node(b'chosen',children=[adt_node(b'defaults',[(b'sleep-disabled',struct.pack('<I',1))])])])
        with self.assertRaises(ValueError):property_offset(nested)
        bad=adt_node(b'device-tree',children=[adt_node(b'defaults',[(b'sleep-disabled',b'\1')])])
        with self.assertRaises(ValueError):property_offset(bad)

    def test_duplicate_or_invalid_tree_rejected(self):
        duplicate=adt_node(b'device-tree',children=[adt_node(b'defaults',[(b'sleep-disabled',struct.pack('<I',1))]),adt_node(b'defaults')])
        with self.assertRaises(ValueError):property_offset(duplicate)
        with self.assertRaises(ValueError):property_offset(fixture(7))
        with self.assertRaises(ValueError):property_offset(fixture()[:-1])
        with self.assertRaises(ValueError):property_offset(fixture()+b'padding')

    @unittest.skipUnless(all(shutil.which(t) for t in ('mformat','mmd','mcopy','mtype','mdir')),'mtools unavailable')
    def test_synthetic_fat_clone(self):
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);src=p/'old.img';out=p/'new.img'
            with src.open('wb') as fp:fp.truncate(64*1024*1024)
            subprocess.run(['mformat','-F','-v','ELDENRAM','-i',str(src),'::'],check=True,capture_output=True)
            for directory in ('EFI','EFI/UniXNU','EFI/UniXNU/Payloads'):
                subprocess.run(['mmd','-i',str(src),'::/'+directory],check=True)
            adt=p/'kernel.macho.adt';adt.write_bytes(fixture())
            kernel=p/'kernel.macho';kernel.write_bytes(b'synthetic kernel member\n')
            for f,name in ((adt,ADT_PATH),(kernel,'EFI/UniXNU/Payloads/kernel.macho')):
                subprocess.run(['mcopy','-i',str(src),str(f),'::/'+name],check=True)
            old=digest(src);m=p/'source.json';m.write_text(json.dumps({'payload_sha256':old,'test':'preserve'}))
            report=clone_payload(src,out,m,p/'new.json')
            self.assertEqual(digest(src),old);self.assertEqual(digest(out),report['payload_sha256'])
            self.assertEqual(property_offset(read_member(out,ADT_PATH))[1],0)
            self.assertEqual(read_member(out,'EFI/UniXNU/Payloads/kernel.macho'),kernel.read_bytes())
            self.assertEqual(json.loads((p/'new.json').read_text())['native_sleep_adt']['old'],1)
            self.assertEqual(json.loads((p/'new.json').read_text())['test'],'preserve')
            self.assertEqual(json.loads(m.read_text())['payload_sha256'],old)
            with self.assertRaises(ValueError):clone_payload(src,out)


if __name__=='__main__':unittest.main()

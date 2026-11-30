# SPDX-License-Identifier: BSD-2-Clause-Patent
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import uuid

from elden_pipeline_submit import ROW, MAGIC, VERSION


ROOT = Path(__file__).resolve().parents[1]
APPSYNC = ROOT/'apps/AppSync'


class PipelineExportTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which('cc'), 'host C compiler unavailable')
    def test_fixed_snapshot_and_rejections(self):
        import struct
        boot = uuid.UUID('00112233-4455-6677-8899-aabbccddeeff')
        u0,u1 = struct.unpack('<QQ',boot.bytes)
        head = ROW.pack(0,0,100,200,u0,u1,MAGIC,42,0,VERSION,0,0,1,0)
        sample = ROW.pack(8,1,1000,1,1200,1300,7,10,20,30,1,(1<<16)|(3<<24),0,3)
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp).resolve();valid=root/'valid';valid.write_bytes(head+sample);valid.chmod(0o600)
            bad=root/'bad';bad.write_bytes(head+ROW.pack(7,1,1000,1,1200,1300,7,0,0,0,0,0,0,0));bad.chmod(0o600)
            stale=root/'stale';stale.write_bytes(head[:24]+bytes(16)+head[40:]+sample);stale.chmod(0o600)
            partial=root/'partial';partial.write_bytes(head+sample+b'x');partial.chmod(0o600)
            writable=root/'writable';writable.write_bytes(head+sample);writable.chmod(0o666)
            oversized=root/'oversized';oversized.write_bytes(head+sample);oversized.chmod(0o600)
            with oversized.open('r+b') as fd:fd.truncate((16<<20)+72)
            link=root/'symlink';link.symlink_to(valid)
            alias=root/'alias';alias.mkdir();real=alias/'real';real.write_bytes(head+sample);real.chmod(0o600)
            hard=root/'hard';os.link(real,hard)
            dirlink=root/'directorylink';dirlink.symlink_to(alias,target_is_directory=True)
            regular=alias/'ordinary';regular.write_bytes(head+sample);regular.chmod(0o600)
            src=root/'test.c';exe=root/'test'
            src.write_text(r'''
#include "PipelineTraceExport.h"
#include <assert.h>
int main(int argc,char **argv) {
    assert(argc>=2);
    uint8_t boot[16];assert(elden_pipe_uuid("00112233-4455-6677-8899-aabbccddeeff",boot));
    assert(!elden_pipe_uuid("invalid",boot));assert(!elden_pipe_owner(12345));
    assert(elden_pipe_owner(0) && elden_pipe_owner(501));
    EldenPipeSnapshot s={0};
    // Ordinary Linux runners have an unsupported UID: verify the denial
    // instead of skipping this test. A separate CI invocation exercises
    // the same fixture with an explicitly permitted owner.
    assert(elden_pipe_read_snapshot(argv[1],boot,&s)==(EXPECTED_OWNER!=0));
    if(EXPECTED_OWNER)
        assert(s.size==144 && elden_pipe_u32(s.bytes+72)==8);
    else
        assert(!s.bytes && !s.size);
    elden_pipe_dispose(&s);assert(!s.bytes && !s.size);
    for(int i=2;i<argc;++i)assert(!elden_pipe_read_snapshot(argv[i],boot,&s));
}
''')
            expected_owner = int(valid.stat().st_uid in (0, 501))
            subprocess.run(['cc','-std=gnu11','-Wall','-Wextra','-Werror',f'-DEXPECTED_OWNER={expected_owner}',
                            f'-I{APPSYNC}',str(src),'-o',str(exe)],check=True)
            subprocess.run([str(exe),str(valid),str(bad),str(stale),str(partial),str(writable),str(oversized),
                            str(link),str(real),str(hard),str(dirlink/'ordinary'),str(root)],check=True)

    @unittest.skipUnless(shutil.which('patch'), 'patch unavailable')
    def test_optional_route_uses_existing_token_gate(self):
        spec=importlib.util.spec_from_file_location('pipe_export_builder',APPSYNC/'build-appsync-pipeline-export.py')
        builder=importlib.util.module_from_spec(spec);spec.loader.exec_module(builder)
        with tempfile.TemporaryDirectory() as tmp:
            base=builder.reconstruct(Path(tmp),ROOT/'drivers/camera-p3').read_text()
        updated=builder.inject(base)
        gate='if (!hasValidToken && !allowLoopbackRelayWrite)'
        self.assertEqual(updated.count(gate),1)
        self.assertLess(updated.index(gate),updated.index('[path isEqualToString:@"/pipeline/trace"]'))
        self.assertIn('else if (query.length || headers[@"transfer-encoding"]',updated)
        self.assertIn('if (![method isEqualToString:@"GET"])',updated)
        self.assertIn('#if defined(ELDEN_PIPE_EXPORT) && ELDEN_PIPE_EXPORT',updated)
        self.assertEqual(updated.count('bool allowLoopbackRelayWrite ='),1)
        self.assertNotIn('/pipeline/trace',base)
        # A moving auth anchor must never silently create a route ahead of it.
        with self.assertRaises(ValueError):builder.inject(base.replace(gate,'invalid auth anchor'))


if __name__=='__main__': unittest.main()

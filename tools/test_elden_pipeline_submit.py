# SPDX-License-Identifier: BSD-2-Clause-Patent
import shutil
import struct
import subprocess
import tempfile
import unittest
import uuid
from pathlib import Path

from elden_pipeline_submit import ROW, MAGIC, VERSION, parse_trace, join_targets


ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / 'gpu-metal/mesa-patches/turnip-r42-pipeline-submit-diag.patch'


class PipelineSubmitTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which('c++') and shutil.which('git'), 'host C++ compiler/git unavailable')
    def test_actual_patch_ring_generation_and_wire(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            header = 'src/freedreno/vulkan/tu_darwin_pipeline_trace.h'
            subprocess.run(['git', 'apply', f'--include={header}', str(PATCH)], cwd=tmp,
                           check=True, capture_output=True)
            src, exe = tmp/'ring.cpp', tmp/'ring'
            src.write_text(r'''
#include "tu_darwin_pipeline_trace.h"
#include "PipelineSubmitTrace.h"
#include <atomic>
#include <cassert>
#include <thread>
#include <type_traits>

static tu_darwin_pipeline_rec record(uint32_t fence) {
    tu_darwin_pipeline_rec r{};r.fence=fence;r.begin_ns=uint64_t(fence)*1000;
    r.final_reply_ns=r.begin_ns+2000;r.return_ns=r.begin_ns+3000;
    r.chunks=1;r.buffers=3;return r;
}
static void check(const tu_darwin_pipeline_rec &r) {
    assert(r.begin_ns==uint64_t(r.fence)*1000);
    assert(r.final_reply_ns==r.begin_ns+2000 && r.return_ns==r.begin_ns+3000);
    assert(r.chunks==1 && r.buffers==3);
}
int main() {
    using namespace PipelineSubmitTrace;
    static_assert(sizeof(Submit)==sizeof(tu_darwin_pipeline_rec));
    static_assert(std::is_trivially_copyable_v<Submit>);
    static_assert(sizeof(Row)==72);
    tu_darwin_pipeline_ring<8> ring{};
    assert(!ring.publish(tu_darwin_pipeline_rec{})); // no-work or invalid is not a new fence
    auto invalid=record(9);invalid.chunks=0;assert(!ring.publish(invalid));
    invalid=record(9);invalid.return_ns=1;assert(!ring.publish(invalid));
    for(uint32_t i=1;i<=12;++i)assert(ring.publish(record(i)));
    tu_darwin_pipeline_rec recs[8];uint64_t next,lost,contention;
    const uint32_t n=ring.read(1,recs,3,&next,&lost,&contention);
    assert(n==3 && lost==4 && next==8 && contention==0);
    assert(recs[0].seq==5 && recs[2].seq==7);check(recs[0]);
    assert(!ring.read_one(4,&recs[0]));

    // Multi-writer contention is allowed only as an explicit drop; every
    // accepted snapshot must still have a coherent publication generation.
    std::atomic<unsigned> finished{0};
    auto writer=[&](uint32_t base){for(uint32_t i=0;i<50000;++i)ring.publish(record(base+i));++finished;};
    std::thread a(writer,1000),b(writer,100000);
    uint64_t cursor=1;
    while(finished.load()!=2) {
        const uint32_t k=ring.read(cursor,recs,8,&next,&lost,&contention);
        for(uint32_t i=0;i<k;++i){assert(recs[i].seq>=cursor);check(recs[i]);}
        cursor=next;
    }
    a.join();b.join();
    ring.read(cursor,recs,8,&next,&lost,&contention);
    assert(ring.published+ring.contention_dropped==100012);
    assert(ring.read_one(ring.published,&recs[0]));check(recs[0]);
    Submit wire{};memcpy(&wire,&recs[0],sizeof wire);
    Row row=submission(wire);
    assert(row.type==8 && row.t1==wire.seq && row.a==wire.fence);
    assert(row.t2==row.t0+2 && row.t3==row.t0+3 && row.tid==1 && row.tid2==3);
    auto h=header(100,200,3,"00112233-4455-6677-8899-AaBbCcDdEeFf");
    unsigned char expected[16]={0,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    assert(h.a==magic && h.d==version && h.cpu1==1);
    assert(!memcmp(&h.t2,expected,8) && !memcmp(&h.t3,expected+8,8));
    assert(header(100,200,3,"invalid").cpu1==0);
}
''')
            subprocess.run(['c++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror', '-pthread',
                            f'-I{tmp / Path(header).parent}', f'-I{ROOT / "gpu-metal/adreno-metal"}',
                            str(src), '-o', str(exe)], check=True, capture_output=True)
            subprocess.run([str(exe)], check=True, capture_output=True)

    def test_binary_loss_and_no_work_rejection(self):
        boot = uuid.UUID('00112233-4455-6677-8899-aabbccddeeff')
        u0, u1 = struct.unpack('<QQ', boot.bytes)
        header = ROW.pack(0,0,100,200,u0,u1,MAGIC,42,0,VERSION,0,0,1,0)
        def row(seq, fence, chunks=1):
            return ROW.pack(8,seq,1000,seq,1200,1300,fence,10,20,30,chunks,0,0,3)
        loss = ROW.pack(24,0,1400,4,1,2,1,0,0,0,0,0,0,0)
        trace = parse_trace(header + row(2,77) + row(3,88,0) + loss + b'x')
        self.assertEqual(trace['boot_uuid'], str(boot))
        self.assertEqual([x['fence'] for x in trace['records']], [77])
        self.assertEqual(trace['invalid_rows'], 1)
        self.assertEqual(trace['trailing_bytes'], 1)
        self.assertEqual(trace['sequence_gaps'], 2)
        self.assertEqual(trace['reported_contention_dropped'], 2)
        self.assertTrue(trace['file_capped'])
        with self.assertRaises(ValueError): parse_trace(b'old full trace')

    def test_exact_target_join_and_reply_can_follow_validation(self):
        def row(fence, begin=1000):
            return dict(seq=1,fence=fence,begin_us=begin,final_reply_us=1500,
                        return_us=1600,sync_wait_us=20,call_us=30,space_wait_us=0,flags=0,chunks=1)
        def stage(tgt, **kw):
            r=dict(tgt=tgt,vs=tgt,obs=tgt,flags=15,val=1400,fence=1550,latch=1600,swap1=1)
            r.update(kw);return r
        trace={'records':[row(7),row(8),row(8),row(9,1500),row(0x8000000a)]}
        x=join_targets(trace,[stage(7),stage(8),stage(9),stage(10),stage(0x8000000a),stage(7,vs=5)])
        self.assertEqual(x['matched'],1)
        self.assertEqual(x['ambiguous_token'],1)
        self.assertEqual(x['inconsistent_chronology'],1)
        self.assertEqual(x['no_final_submit_record'],1)
        self.assertEqual(x['unknown_or_non_rb0_target'],2)
        self.assertEqual(x['validation_minus_final_reply']['p95_us'],-100)


if __name__ == '__main__':
    unittest.main()

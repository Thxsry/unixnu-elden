# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest
from elden_gpu_profile import profile, attribute_hitches, swap_pipeline, linear_policy

class ProfileTests(unittest.TestCase):
    def test_rows_and_window(self):
        raw=(b'ELDEN-PANEL-FRAMES: ready startUs=1000000\n'
             b'ELDEN-METAL-ROW: 07 FGa t1200 g50 e40 p0 l0 c0 a32 i0 w0 f0 t5000 g60 e0 p0 l0 c0 a0 i0 w0 f0\n'
             b'ELDEN-METAL-ROW: 09 PTa m2 1904x3040 f44 c3 s1 fl26 n100 d10 180ms avg1800 max7000\n'
             b'ELDEN-A830-POOL: used=256 dyn-peak=1638\n')
        r=profile(raw)
        self.assertEqual(r['frame_gap_records_in_window'][0]['allocation'],32)
        self.assertEqual(len(r['frame_gap_records_in_window']),1)
        self.assertEqual(r['pass_shapes'][0]['mode'],2)
        self.assertEqual(r['memory_pool']['dyn-peak'],1638)
    def test_incomplete_is_unknown(self):
        self.assertEqual(attribute_hitches(b'no data'),{'unavailable':True})
    def test_linear_policy_latest_complete_or_absent(self):
        raw=(b'ELDEN-METAL-ROW: 18 LG keep 10 tg 1 ts 2 pad 0\n'
             b'ELDEN-METAL-ROW: 18 LG keep 400 tg 42 ts 51 pad 8\n')
        expected={'memoryless_kept_gmem':400,'tuner_gmem':42,'tuner_sysmem':51,'padding_excluded':8}
        self.assertEqual(linear_policy(raw),expected)
        self.assertEqual(profile(raw)['linear_gmem_policy'],expected)
        self.assertNotIn('linear_gmem_policy',profile(b'no optional telemetry'))
        self.assertEqual(linear_policy(raw+b'ELDEN-METAL-ROW: 18 LG keep 500 tg 43 ts'),{})
    def test_pipeline_stage_times_and_overlap(self):
        raw=b'ELDEN-SWAP: n=0 at=1000000 gpu=5000 flip=5010 latch=9000\nELDEN-SWAP: n=1 at=1008000 gpu=4000 flip=4010 latch=7000\nELDEN-SWAP: n=2 at=1020000 gpu=-1 flip=-1 latch=-1\n'
        r=swap_pipeline(raw,1000000,1030000)
        self.assertEqual(r['complete'],2)
        self.assertEqual(r['next_arrival_before_latch'],1)
        self.assertEqual(r['next_arrival_after_latch']['p50_us'],-1000)
        self.assertEqual(r['fence_to_flip']['p95_us'],10)
if __name__=='__main__':unittest.main()

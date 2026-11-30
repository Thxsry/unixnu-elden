# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest
from elden_system_pipeline import (Swap, interval_between, swaps_from_log, window_metrics,
                                   source_stages, source_interval_between, SOURCE_LATCH_PHASES,
                                   STAGE_FIELDS, STAGE2_FIELDS, rb0_sequence_delta, fence_identity_metrics)


class SystemPipelineTests(unittest.TestCase):
    def test_post_latch_hole_and_partition(self):
        a=Swap(1,1000,5000,5200,9000)
        b=Swap(2,25000,31000,31020,33000)
        x=interval_between(a,b)
        self.assertEqual(x['gap_us'],24000)
        self.assertEqual(x['post_prior_latch_us'],16000)
        self.assertEqual(sum(x[k] for k in ('prior_await_fence_observed_us','prior_fence_to_flip_us','prior_flip_to_latch_us','post_prior_latch_us')),x['gap_us'])
        self.assertEqual(x['next_observation_after_prior_latch_us'],6000)
    def test_observed_fence_can_include_previous_latch(self):
        a=Swap(1,1000,6000,6020,16000)
        # B validated well before A latched; observing its fence took 10ms,
        # but much of that overlaps the earlier swap's latch. This is not a
        # measurement of B's hardware GPU work.
        b=Swap(2,8000,18000,18010,24000)
        x=interval_between(a,b)
        self.assertTrue(x['next_before_prior_latch'])
        self.assertEqual(x['post_prior_latch_us'],0)
        self.assertEqual(x['next_validation_to_fence_observed_us'],10000)
        self.assertEqual(x['next_observation_overlap_prior_latch_us'],8000)
        self.assertEqual(x['next_observation_after_prior_latch_us'],2000)
    def test_conflicting_or_missing_sequence_no_pair(self):
        raw=(b'ELDEN-SWAP: n=1 at=1000 gpu=1000 flip=1010 latch=4000\n'
             b'ELDEN-SWAP: n=1 at=1000 gpu=1000 flip=1010 latch=4000\n'
             b'ELDEN-SWAP: n=2 at=8500 gpu=2000 flip=2010 latch=6000\n'
             b'ELDEN-SWAP: n=2 at=8600 gpu=2000 flip=2010 latch=6000\n'
             b'ELDEN-SWAP: n=3 at=16500 gpu=-1 flip=2010 latch=6000\n'
             b'ELDEN-SWAP: n=4 at=24000 gpu=2000 flip=2010 latch=6000\n')
        rows,excluded=swaps_from_log(raw)
        self.assertEqual(excluded,2)
        self.assertEqual([r.seq for r in rows],[1,4])
        m=window_metrics(rows,0,100000)
        self.assertEqual(m['pairs'],0)
        self.assertEqual(m['unpaired_adjacent'],1)
        self.assertIsNone(m['metrics']['gap_us']['p95_us'])
    def test_source_stage_exact_match_and_unknown_hook(self):
        def stage(**kw):
            values={k:0 for k in STAGE_FIELDS};values.update(kw)
            return ('ELDEN-STAGE: '+' '.join(f'{k}={values[k]}' for k in STAGE_FIELDS)+'\n').encode()
        swaps=[Swap(1,1000,6000,6020,9000),Swap(2,8500,15000,15020,17000)]
        a=stage(n=0,serial=1,swap1=2,val=1001,kick=1050,poll=1100,hook=5900,work=5950,
                fence=6000,flip=6020,latch=9000,rb=9010,re=9020,rr=9040,vi=8900,vw=8910,nb=8920,ne=8970,flags=44)
        b=stage(n=1,serial=2,swap1=3,val=8501,kick=9100,poll=9120,
                fence=15000,flip=15020,latch=17000,rb=17005,re=17010,rr=17030,flags=12)
        bad=stage(n=2,serial=3,swap1=3,val=8501,flip=15020,latch=17100,rb=17101,re=17102,rr=17103,flags=8)
        x=source_stages(a+b+bad+b'ELDEN-STAGE: end total=3 lost=1\n',swaps,1000,18000)
        self.assertEqual(x['observed_direct'],2)
        self.assertEqual(x['identity_or_order_mismatch'],1)
        self.assertEqual(x['reported_lost'],1)
        self.assertEqual(x['fence_hook_to_workloop']['n'],1)
        self.assertEqual(x['fence_hook_to_workloop']['p95_us'],50)
        self.assertEqual(x['family_complete_current_swap']['p95_us'],20)
        self.assertEqual(x['next_validation_minus_prior_retire_return']['p95_us'],-539)
        pair=x['direct_latch_partition']
        self.assertEqual(pair['pairs'],1)
        self.assertEqual(pair['phases']['post_retire_to_validation_us']['p95_us'],0)
        self.assertEqual(pair['phases']['ready_to_kick_us']['p95_us'],60)
        self.assertEqual(source_stages(b'old trace',swaps,1000,18000),{})
        # The compact R42 row keeps the exact fence/swap/retire timestamps;
        # its omitted VSync fields remain unknown, never zero-duration work.
        values=dict(n=0,serial=1,swap1=2,val=1001,kick=1050,poll=1100,hook=5900,work=5950,
                    fence=6000,flip=6020,latch=9000,rb=9010,re=9020,rr=9040,flags=12)
        compact=('ELDEN-STAGE2: '+' '.join(str(values.get(k,0)) for k in STAGE2_FIELDS)+'\n').encode()
        y=source_stages(compact,swaps,1000,18000)
        self.assertEqual(y['observed_direct'],1)
        self.assertEqual(y['family_complete_current_swap']['p95_us'],20)
        self.assertEqual(y['vsync_notify_duration']['n'],0)

    def test_latch_partition_distinguishes_producer_gap_and_fence_observation(self):
        a=dict(swap1=1,latch=1000,rr=1050)
        b=dict(swap1=2,val=16000,kick=16010,poll=16020,fence=18000,flip=18020,latch=25000,
               hook=17000,work=17500,flags=12)
        p=source_interval_between(a,b)
        self.assertEqual(sum(p[k] for k in SOURCE_LATCH_PHASES),p['latch_gap_us'])
        self.assertEqual(p['post_retire_to_validation_us'],14950)
        self.assertEqual(p['ready_to_kick_us'],10)
        self.assertEqual(p['poll_to_fence_observed_us'],1980)
        self.assertEqual(p['hook_to_workloop_us'],500)
        unknown=source_interval_between(a,{**b,'hook':0,'work':0})
        self.assertIsNone(unknown['hook_to_workloop_us'])
        self.assertIsNone(source_interval_between(a,{**b,'val':1000,'kick':1030}))

    def test_exact_rb0_target_identity_and_wrap(self):
        self.assertEqual(rb0_sequence_delta(1,0x7fffffff),2)
        self.assertEqual(rb0_sequence_delta(0x7fffffff,1),-2)
        self.assertIsNone(rb0_sequence_delta(0x80000005,5))
        self.assertIsNone(rb0_sequence_delta(0,5))
        r=dict(flags=15,tgt=15,vs=15,vr=14,obs=16,hr=15,hook=100)
        x=fence_identity_metrics([r,{**r,'vs':14,'vr':16,'hr':16}])
        self.assertEqual(x['target_matches_validated_submitted'],1)
        self.assertEqual(x['distinct_target_tokens'],1)
        self.assertEqual(x['target_pending_at_validation'],1)
        self.assertEqual(x['observed_retired_behind_target'],0)
        self.assertEqual(x['hook_retired_equals_target'],1)


if __name__=='__main__':unittest.main()

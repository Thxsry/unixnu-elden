# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest
import tempfile
import json
from pathlib import Path
from elden_fluidity import interval_metrics, motion_status, panel_metrics, swap_metrics, stats_snapshot, stats_delta, health_failures, compare_reports, scenario_metrics, BILIBILI
from daily_driver_audit import DailyDriverAudit


def swaps(gaps, start=1000000):
    ts = [start]
    for gap in gaps:
        ts.append(ts[-1]+gap)
    return b'\n'.join(f'ELDEN-SWAP: n={i} at={t} gpu=1000 flip=1010 latch=3000'.encode() for i,t in enumerate(ts))


def panel(period=8333, freeze=None, missing=None):
    start=1000000
    rows=[]
    for i in range(310 if period<10000 else 155):
        if missing is not None and i in missing:
            continue
        crc=i if not freeze or not freeze[0]<=i<freeze[1] else freeze[0]-1
        rows.append(f'ELDEN-PANEL-FRAMES: seq={i+1} atUs={start+i*period} line=0 crc={crc:08x}/{crc:08x}')
    return ('\n'.join([f'ELDEN-PANEL-FRAMES: ready startUs={start}',*rows,f'ELDEN-PANEL-FRAMES: end samples={len(rows)}'])+'\n').encode()


class MetricsTests(unittest.TestCase):
    def test_120hz(self):
        m=interval_metrics([8333]*80)
        self.assertEqual(motion_status(m),'PASS')
        self.assertEqual(m['missed_refreshes'],0)
    def test_60hz_is_not_120hz(self):
        m=interval_metrics([16667]*80)
        self.assertEqual(motion_status(m),'FAIL')
        self.assertEqual(m['missed_refreshes'],80)
    def test_long_tail_never_censored(self):
        m=interval_metrics([8333]*80+[200000])
        self.assertEqual(m['max_us'],200000)
        self.assertEqual(m['hitches_200ms'],1)
        self.assertEqual(m['missed_refreshes'],23)
        self.assertEqual(motion_status(m),'FAIL')
    def test_no_samples(self):
        self.assertEqual(motion_status(interval_metrics([])),'INCONCLUSIVE')
    def test_dedup_reports(self):
        raw=swaps([8333]*20)
        self.assertEqual(swap_metrics(raw+b'\n'+raw)['intervals'],20)
    def test_windows_no_cross_idle(self):
        raw=swaps([8333]*20+[1000000]+[8333]*20)
        m=swap_metrics(raw,[(1000000,1170000),(2160000,2340000)])
        self.assertEqual(m['hitches_50ms'],0)
    def test_missing_window_not_green(self):
        m=swap_metrics(swaps([8333]*40),[(1000000,1400000),(3000000,3400000)])
        self.assertEqual(motion_status(m),'INCONCLUSIVE')
    def test_real_panel_cadence(self):
        m=panel_metrics(panel())
        self.assertEqual(m['status'],'PASS')
        self.assertAlmostEqual(m['panel_hz'],120,delta=.05)
    def test_panel_freeze(self):
        m=panel_metrics(panel(freeze=(100,125)))
        self.assertGreater(m['max_us'],200000)
        self.assertEqual(m['status'],'FAIL')
    def test_panel_missing(self):
        m=panel_metrics(panel(missing=set(range(40,70))))
        self.assertEqual(m['status'],'INCONCLUSIVE')
    def test_panel_at_60hz(self):
        m=panel_metrics(panel(period=16666))
        self.assertAlmostEqual(m['panel_hz'],60,delta=.05)
        self.assertEqual(m['status'],'FAIL')
    def test_counter_delta(self):
        a=stats_snapshot(b'ELDEN-A830-PRIO: hi=50 lo=20 pace=10 bypass=2')
        b=stats_snapshot(b'ELDEN-A830-PRIO: hi=65 lo=29 pace=13 bypass=2')
        self.assertEqual(stats_delta(a,b)['A830-PRIO.pace'],3)
    def test_bilibili_gesture_windows(self):
        raw=panel()+b'ELDEN-PRESENT: hid-acceptedUs=1150000\nELDEN INPUT swipe samples=40 rate_hz=120 elapsed_us=333333 skipped=0 first_us=1150000 min_gap_us=8200 max_gap_us=8500\nELDEN INPUT swipe samples=38 rate_hz=120 elapsed_us=333333 skipped=2 first_us=1650000 min_gap_us=8200 max_gap_us=25000\n'
        r=scenario_metrics(raw,BILIBILI[2]);self.assertEqual(r['input_skipped'],2)
        self.assertEqual(r['input_max_gap_us'],25000)
        self.assertEqual(len(r['input_swipes']),2)
        self.assertGreater(r['input_swipes'][1]['visible_changes'],35)
    def test_memory_phase_delta(self):
        a=stats_snapshot(b'ELDEN-A830-MEM-PHASE: n=2 desc-us=40 prep-us=1200 scan-us=40 finish-us=5 max-prep=700')
        b=stats_snapshot(b'ELDEN-A830-MEM-PHASE: n=5 desc-us=60 prep-us=3200 scan-us=70 finish-us=10 max-prep=1500')
        self.assertEqual(stats_delta(a,b)['A830-MEM-PHASE.prep-us'],2000)
        self.assertNotIn('A830-MEM-PHASE.max-prep',b)
    def test_comparison_only_pairs_valid_motion(self):
        a=interval_metrics([8333]*30); a['status']='PASS'
        b=interval_metrics([16667]*30); b['status']='FAIL'
        idle=dict(a,status='INFO')
        with tempfile.TemporaryDirectory() as tmp:
            out=Path(tmp)
            compare_reports(out, {'page-1':a,'idle-1':idle,'unmatched-2':a}, {'page-1':b,'idle-1':idle})
            report=json.loads((out/'comparison.json').read_text())
            self.assertEqual(report['summary']['Non-rotation']['baseline']['smooth_pct'],100)
            self.assertEqual(report['summary']['Non-rotation']['candidate']['smooth_pct'],0)
            self.assertEqual(set(report['not_compared']), {'idle-1','unmatched-2'})
    def test_health_failure_delta(self):
        self.assertEqual(health_failures({'A830-PERF.faults':1,'A830-PRIO.pace':30,'DFLIP-2.replays':0}), {'A830-PERF.faults':1})
    def test_daily_audit_false_pass_regressions(self):
        class Recorder:
            def __init__(self):self.status=None
            def add(self,cat,name,status,summary,**kw):self.status=status
        base=['ELDEN-DFLIP: direct=8 copy-fail=0','ELDEN-DFLIP-2: replays=0 latch-overdue=0','ELDEN-DIRECT: map-failures=0 fence-waits=0 fence-over-8ms=0']
        for raw,want in ((swaps([16667]*20),'FAIL'),(swaps([8333,200000]*10),'FAIL'),(b'','WARN'),(swaps([8333]*30),'PASS')):
            r=Recorder()
            DailyDriverAudit._audit_present_stats(r,'test',base+raw.decode().splitlines())
            self.assertEqual(r.status,want)

if __name__=='__main__':
    unittest.main()

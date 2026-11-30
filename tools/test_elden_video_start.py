# SPDX-License-Identifier: BSD-2-Clause-Patent
import math
import unittest

from elden_video_start import (analyze, cadence, gap_band, infer_rate, native_sessions,
                               panel_capture, choose_session, synchronous_backpressure)


def panel(hz=120, fps=30, start=1_000_000, begin_s=0., bad_s=0., missing=None, tap=None, static=False):
    """Synthetic signatures from known source cadence; no hardware involved."""
    count=round(2.6*hz)
    lines=[f'ELDEN-PANEL-FRAMES: ready startUs={start}']
    if tap is not None:lines.append(f'ELDEN-PRESENT: hid-acceptedUs={tap}')
    skipped=0
    for i in range(count):
        if i==missing:skipped+=1;continue
        t=i/hz
        video_t=max(0.,t-begin_s)
        # User's exact symptom: early uneven/slow motion, not a full freeze.
        phase=min(video_t,bad_s)*.5+max(0.,video_t-bad_s)
        ident=0 if static else math.floor(phase*fps+1e-6)
        lines.append(f'ELDEN-PANEL-FRAMES: seq={100+i} atUs={start+round(t*1e6)} line=0 crc={ident:08x}/{ident:08x}')
    lines.append(f'ELDEN-PANEL-FRAMES: end samples={count-skipped} restored=0x0/0x0')
    return ('\n'.join(lines)+'\n').encode()


def native(sid=1,ready=1_280_000,request=1_240_000):
    return (f'ELDEN-VIDEO-START: phase=vt-start sid={sid} atUs={request-1000} requestUs={request-50000} beginUs={request-40000} openDoneUs={request-2000} proc=videocodecd codec=hvc1 w=1920 h=1080 rc=0\n'
            f'ELDEN-VIDEO-START: phase=vt-input sid={sid} atUs={request} doneUs={request+100} ordinal=1 frame=1 rc=0 flags=1 outstanding=1 held=0\n'
            f'ELDEN-VIDEO-START: phase=vt-dbuf sid={sid} atUs={request+6000} ordinal=1 frame=0 rttUs=5000 why=replied guestErr=0 ok=1\n'
            f'ELDEN-VIDEO-START: phase=iris-psc sid={sid} atUs={request+22000} beginUs={request+1000} dbufDoneUs={request+7000} internalDoneUs={request+14000} rawAckUs={request+18000} want=6 got=6 zc=1 rc=0\n'
            f'ELDEN-VIDEO-START: phase=vt-output sid={sid} atUs={ready+3000} ordinal=1 frame=1 requestUs={request} readyUs={ready} rttUs=3000 why=replied guestErr=0 err=0 sync=1 outstanding=0\n'
            f'ELDEN-VIDEO-START: phase=iris-output sid={sid} atUs={ready-100} rawSeq=1 frame=1 hfiUs={ready-1000} workerUs={ready-800} zc=1\n').encode()


class TestVideoStartup(unittest.TestCase):
    def test_video_not_120hz_ui(self):
        for hz, fps in ((120,24),(120,25),(120,30),(120,60),(60,24),(60,30)):
            with self.subTest(hz=hz,fps=fps):
                p=panel_capture(panel(hz,fps));m=cadence(p,p['start_us'],p['end_us'],fps)
                self.assertEqual(m['cadence_status'],'PASS')
                self.assertGreaterEqual(m['normal_fraction'],.99)
        self.assertEqual(gap_band(119.98,24)[:2],(5,5))
        self.assertEqual(gap_band(120,25)[:2],(4,5))
        self.assertEqual(gap_band(60,24)[:2],(2,3))

    def test_stutter_then_recover_not_frozen(self):
        p=panel_capture(panel(120,30,bad_s=1.0))
        first=cadence(p,p['start_us'],p['start_us']+500_000,30)
        last=cadence(p,p['start_us']+1_300_000,p['end_us'],30)
        self.assertGreater(first['pictures'],3)
        self.assertEqual(first['cadence_status'],'FAIL')
        self.assertGreater(first['two_period_gaps'],1)
        self.assertEqual(last['cadence_status'],'PASS')

    def test_static_and_missing_are_not_pass(self):
        p=panel_capture(panel(static=True));m=cadence(p,p['start_us'],p['end_us'],30)
        self.assertEqual(m['cadence_status'],'FAIL')
        self.assertTrue(m['boundary_stall'])
        p=panel_capture(panel(missing=12));self.assertEqual(p['missing_samples'],1)
        self.assertEqual(cadence(p,p['start_us'],p['end_us'],30)['cadence_status'],'INCONCLUSIVE')
        with self.assertRaises(ValueError):panel_capture(b'ELDEN-PANEL-FRAMES: ready startUs=1\n')

    def test_timestamped_native_stages(self):
        r=native_sessions(native())['timestamped']['1']
        self.assertEqual(r['vt_start_duration_us'],49_000)
        self.assertEqual(r['vt_open_duration_us'],38_000)
        self.assertEqual(r['psc_initial_dbuf_us'],6_000)
        self.assertEqual(r['psc_internal_buffers_us'],7_000)
        self.assertEqual(r['request_to_output_ready']['p95_us'],40_000)
        self.assertEqual(r['guest_demt_rtt']['p95_us'],3_000)
        self.assertEqual(r['sampled_iris_hfi_to_worker']['p95_us'],200)
        self.assertEqual(r['sampled_iris_surface_prep']['p95_us'],700)
        sessions=native_sessions(native(1)+native(2))
        self.assertIsNone(choose_session(sessions,1_150_000,4_000_000,None)[0])
        self.assertEqual(choose_session(sessions,1_150_000,4_000_000,2)[0]['vt_start']['sid'],2)

    def test_legacy_does_not_invent_latency(self):
        raw=b"ELDEN-VTPV: 'dsta' OK proc=videocodecd codec='hvc1' 1080x1920 extB=0 extra=91B\nELDEN-IRIS: sid=1 emitted frame #1 (frameId=1 bytes=3686400 1080x1920 zc=1)\nELDEN-VTPV: 'Demt' slow #1 proc=videocodecd frm=7 timeout rtt=2007ms err=-12909 emitted=6\n"
        x=native_sessions(raw)
        self.assertEqual(x['legacy_counts']['vt_decoder_start'],1)
        self.assertEqual(x['legacy_counts']['demt_slow'],1)
        self.assertFalse(x['timestamped'])

    def test_normal_start_and_early_stutter_same_steady(self):
        steady=panel(120,30,start=5_000_000)
        startup=panel(120,30,begin_s=.28,tap=1_150_000)
        normal=analyze(startup,steady,startup+native()+steady,fps=30,tap_est_us=None,verified=True)
        self.assertEqual(normal['status'],'PASS')
        self.assertEqual(normal['native_first_output_ready_after_tap_us'],130_000)
        self.assertLess(normal['stable_cadence_from_first_native_ready_us'],100_000)
        stutter=panel(120,30,begin_s=.28,bad_s=1.0,tap=1_150_000)
        bad=analyze(stutter,steady,stutter+native()+steady,fps=30,tap_est_us=None,verified=True)
        self.assertEqual(bad['status'],'FAIL')
        self.assertEqual(bad['established_playback']['cadence_status'],'PASS')
        self.assertGreater(bad['windows_from_possible_movie_picture'][0]['pictures'],3)
        self.assertGreater(bad['stable_cadence_from_first_native_ready_us'],500_000)

    def test_inferred_and_unverified_never_gate(self):
        startup=panel(120,30,begin_s=.28);steady=panel(120,30,start=5_000_000)
        r=analyze(startup,steady,native(),fps=None,tap_est_us=1_150_000,verified=True)
        self.assertEqual(r['status'],'OBSERVATION_ONLY')
        self.assertFalse(r['rate']['confirmed'])
        self.assertIn('estimate',r['tap_timestamp_source'])
        r=analyze(startup,steady,native(),fps=30,tap_est_us=1_150_000,verified=False)
        self.assertEqual(r['status'],'OBSERVATION_ONLY')
        r=analyze(startup,steady,b'',fps=30,tap_est_us=1_150_000,verified=True)
        self.assertEqual(r['status'],'INCONCLUSIVE')

    def test_late_first_output_latency_but_no_start_window(self):
        startup=panel(120,30,static=True,tap=1_150_000)
        steady=panel(120,30,start=5_000_000)
        r=analyze(startup,steady,native(1,4_000_000,3_500_000),fps=30,tap_est_us=None,verified=True)
        self.assertEqual(r['native_first_output_ready_after_tap_us'],2_850_000)
        self.assertEqual(r['status'],'INCONCLUSIVE')
        self.assertFalse(r['windows_from_possible_movie_picture'])

    def test_serial_two_period_consumer_backpressure_not_decode(self):
        events=[];req=1000000
        for i,wait in enumerate((1000,1000,63000,63000,63000,29700,29700,29700),1):
            ready=req+3000;reply=ready+wait
            events.append(dict(phase='vt-output',ordinal=i,frame=i,requestUs=req,
                               readyUs=ready,atUs=reply,rttUs=wait,why='replied',
                               guestErr=0,err=0,sync=1,outstanding=0))
            req=reply+600
        r=synchronous_backpressure(events,30)
        self.assertTrue(r['all_output_pairs_serial'])
        slow=[x for x in r['regimes'] if x['regime']=='two-source-period'][0]
        self.assertEqual((slow['first_ordinal'],slow['last_ordinal'],slow['frames']),(3,5,3))
        self.assertEqual(slow['median_request_to_ready_us'],3000)
        self.assertEqual(slow['median_demt_us'],63000)
        self.assertEqual(slow['median_reply_to_next_request_us'],600)
        # Do not call overlapped asynchronous work a serial consumer regime.
        events[3]['sync']=0
        self.assertFalse(synchronous_backpressure(events,30)['all_output_pairs_serial'])

if __name__=='__main__':unittest.main()

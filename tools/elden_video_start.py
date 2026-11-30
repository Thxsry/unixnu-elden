#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Measure native video startup pacing, not 120 Hz UI animation.

Use an already-visible, verified Bilibili recommendation card (or a local
native control video). The operator chooses the normalized tap coordinates,
actual clip frame rate and cache condition; no app modification, downloads,
cache purges, frame-rate requests or network probes are made here. The two
2.6 s hardware dual-MISR captures are startup and established playback. MISR
observes the entire display, not just the movie, so hide animated overlays and
confirm a moving movie before interpreting cadence. Off-device analysis works
with the saved captures and normal or opt-in Iris/VTPV startup timing logs.
"""
from __future__ import annotations

import argparse
import json
import math
import re
import statistics
import time
from pathlib import Path

from elden_fluidity import (Console, READY, END, ROW, HID, PANEL_LINES, percentile,
                            stats_snapshot, stats_delta, health_failures)

READY_OR_REFUSED = re.compile(rb'ELDEN-PANEL-FRAMES: (?:ready startUs=\d+|refused[^\r\n]*)')
TRACE = re.compile(rb'ELDEN-VIDEO-START: ([^\r\n]*)')
KNOWN_RATES = (24000/1001, 24, 25, 30_000/1001, 30, 48, 50, 60_000/1001, 60)


def panel_capture(raw: bytes) -> dict:
    """Reconstruct sample edges and picture changes only on contiguous samples."""
    ready = READY.search(raw)
    if not ready:
        raise ValueError('missing panel ready')
    end = END.search(raw, ready.end())
    if not end:
        raise ValueError('missing panel end')
    rows = [(int(s), int(t), int(line), (a.lower(), b.lower()))
            for s,t,line,a,b in ROW.findall(raw[ready.end():end.start()])]
    if len(rows) < 2 or len(rows) != int(end[1]):
        raise ValueError(f'incomplete panel capture: {len(rows)}/{int(end[1])} samples')
    seq_steps = [(b[0] - a[0]) & 0xffffffff for a,b in zip(rows,rows[1:])]
    if any(not 1 <= s <= 320 for s in seq_steps) or any(b[1] <= a[1] for a,b in zip(rows,rows[1:])):
        raise ValueError('non-monotonic panel sequence or timestamps')
    # Use actual measured sampling period (not force 120 Hz). Correct line
    # polling phase with the nearest physical refresh nominal only for edges.
    observed_period = (rows[-1][1] - rows[0][1]) / sum(seq_steps)
    if not 7000 <= observed_period <= 19000:
        raise ValueError(f'unexpected panel sample period {observed_period:.1f} us')
    period = 1e6 / (60 if observed_period > 12500 else 120)
    # Probe returns MISR of whole visible display; moving overlays count too.
    edges = [t-line*period/PANEL_LINES for _,t,line,_ in rows]
    if any(b <= a for a,b in zip(edges,edges[1:])):
        raise ValueError('non-monotonic corrected panel edges')
    changes = []
    contiguous_run = 0
    for i in range(1, len(rows)):
        if seq_steps[i-1] != 1:
            contiguous_run += 1
            continue
        if rows[i][3] != rows[i-1][3]:
            changes.append((edges[i], rows[i][0], contiguous_run))
    return {'ready_us':int(ready[1]),'start_us':edges[0],'end_us':edges[-1],
            'panel_hz':1e6/observed_period,'panel_period_us':period,
            'samples':len(rows),'missing_samples':sum(s-1 for s in seq_steps),
            'coverage':(len(rows)-1)/sum(seq_steps),'changes':changes,
            'edges':edges,'seq_steps':seq_steps}


def gap_band(panel_hz: float, fps: float) -> tuple[int,int,float]:
    if not math.isfinite(fps) or fps <= 0 or fps > panel_hz + .2:
        raise ValueError('source FPS must be positive and no higher than the measured refresh rate')
    ratio = panel_hz / fps
    near = round(ratio)
    # Frequency measurement noise must not turn an exact 5-tick 24/120
    # cadence into a fake legal 4/5 cadence. For noninteger ratios (25/120,
    # 24/60) allow the intrinsic floor/ceil distribution.
    if abs(ratio-near) < .04:
        return max(1,near),max(1,near),ratio
    return max(1,math.floor(ratio)),math.ceil(ratio),ratio


def cadence(capture: dict, lo: float, hi: float, fps: float | None) -> dict:
    lo=max(lo,capture['start_us']); hi=min(hi,capture['end_us'])
    span=max(0,hi-lo)
    active=[p for p in capture['changes'] if lo <= p[0] < hi]
    gaps=[(b[1]-a[1])&0xffffffff for a,b in zip(active,active[1:]) if a[2]==b[2]]
    gap_us=[g*capture['panel_period_us'] for g in gaps]
    sample_indices=[i for i,t in enumerate(capture['edges']) if lo<=t<hi]
    missing=sum(capture['seq_steps'][i]-1 for i in sample_indices[:-1])
    # A hold at the beginning or end of a measurement window is meaningful
    # during a verified moving video; do not censor it simply because no
    # subsequent picture arrived before capture completion.
    head=(active[0][0]-lo) if active else span
    tail=(hi-active[-1][0]) if active else span
    max_hold=max([head,tail,*gap_us],default=0)
    out={'start_us':round(lo),'end_us':round(hi),'duration_us':round(span),
         'pictures':len(active),'picture_hz':round(len(active)*1e6/span,2) if span else None,
         'intervals':len(gaps),'p50_us':percentile(gap_us,.5),'p95_us':percentile(gap_us,.95),
         'max_gap_us':max(gap_us,default=None),'max_hold_us':round(max_hold),
         'head_hold_us':round(head),'tail_hold_us':round(tail),'missing_samples':missing,
         'source_fps':fps}
    if not fps:
        out['cadence_status']='OBSERVATION_ONLY';return out
    minimum,maximum,ratio=gap_band(capture['panel_hz'],fps)
    expected=span*fps/1e6
    in_band=sum(minimum<=g<=maximum for g in gaps)
    severe_ticks=math.ceil(2*ratio-.04)
    # Boundary hold durations may be one quantization tick off. Only mark
    # boundary holds severe at two source periods plus half a refresh tick.
    severe_boundary_us=(2*ratio+.5)*capture['panel_period_us']
    late=sum(g>maximum for g in gaps); early=sum(g<minimum for g in gaps)
    severe=sum(g>=severe_ticks for g in gaps)
    boundary_stall=head>=severe_boundary_us or tail>=severe_boundary_us
    normal_fraction=in_band/len(gaps) if gaps else 0.
    count_ok=max(1,math.ceil(expected*.9)-1)<=len(active)<=math.ceil(expected*1.1)+1
    out.update({'expected_ticks':ratio,'normal_gap_tick_band':[minimum,maximum],
                'expected_pictures':round(expected,2),'normal_intervals':in_band,
                'normal_fraction':round(normal_fraction,4),'early_intervals':early,'late_intervals':late,
                'two_period_gaps':severe,'boundary_stall':boundary_stall})
    # 0.5 s bins are enough for >= 12 expected 24 fps pictures. Require
    # complete samples and enough expected observations for meaningful gate.
    if missing or span<450000 or expected<10:
        status='INCONCLUSIVE'
    elif len(gaps)<max(1,math.floor(expected*.8)-2) or not count_ok or normal_fraction<.9 or severe or boundary_stall:
        status='FAIL'
    else:
        status='PASS'
    out['cadence_status']=status
    return out


def infer_rate(capture: dict) -> dict:
    """Diagnostic estimate only: a broken 60 fps player could look like 30."""
    lo,hi=capture['start_us'],capture['end_us']
    observed=len(capture['changes'])*1e6/max(1,hi-lo)
    candidates=[]
    for fps in KNOWN_RATES:
        if fps>capture['panel_hz']+.2:
            continue
        metric=cadence(capture,lo,hi,fps)
        err=abs(observed-fps)/fps
        if err<=.12 and metric['normal_fraction']>=.8:
            candidates.append((metric['normal_fraction']-err,fps))
    if not candidates:
        return {'fps':None,'source':'not inferred','confirmed':False}
    best=max(candidates)
    return {'fps':round(best[1],3),'source':'visible steady cadence only (not encoded frame rate)','confirmed':False}


def trace_events(raw: bytes) -> list[dict]:
    out=[]
    for line in TRACE.findall(raw):
        values={k.decode():v.decode() for k,v in re.findall(rb'(\w+)=([^\s]+)',line)}
        if 'phase' not in values or 'atUs' not in values or 'sid' not in values:
            continue
        values={k:int(v) if re.fullmatch(r'-?\d+',v) else v for k,v in values.items()}
        if isinstance(values['sid'],int) and isinstance(values['atUs'],int):
            out.append(values)
    return out


def distribution(values: list[int]) -> dict:
    return {'samples':len(values),'p50_us':percentile(values,.5),'p95_us':percentile(values,.95),
            'max_us':max(values,default=None)}


def synchronous_backpressure(events: list[dict], fps: float | None) -> dict:
    """Decompose consecutive native synchronous decode cycles.

    Every cycle uses the SAME frame's input->ready, ready->Demt-return
    and that return->NEXT input. A long wait in this path can be host-side
    enqueue/wake, native guest processing, or a consumer's legitimate
    playback clock wait; the aggregate RTT cannot distinguish them.
    """
    required=('ordinal','frame','readyUs','requestUs','atUs','rttUs')
    out=sorted([e for e in events if e.get('phase')=='vt-output' and
                all(isinstance(e.get(k),int) for k in required)],key=lambda e:e['ordinal'])
    successful=lambda e:e.get('why')=='replied' and e.get('guestErr')==0 and e.get('err')==0
    serial=[]
    first_ready=out[0]['readyUs'] if out else None
    period=1e6/fps if fps else None
    for a,b in zip(out,out[1:]):
        if not (successful(a) and successful(b) and a.get('sync')==b.get('sync')==1 and
                a.get('outstanding')==b.get('outstanding')==0 and b['ordinal']==a['ordinal']+1 and
                a['requestUs']<=a['readyUs']<=a['atUs']<=b['requestUs']):
            continue
        cycle=b['requestUs']-a['requestUs']
        wait=a['atUs']-a['readyUs']
        # Quantized runs diagnose a serial consumer pacing regime. Use
        # tolerance in source periods (not the panel's 8 ms interval).
        regime='unclassified'
        if period:
            if abs(cycle-2*period)<=period*.20:regime='two-source-period'
            elif abs(cycle-period)<=period*.20:regime='one-source-period'
            elif cycle<period*.5:regime='burst'
            else:regime='irregular'
        serial.append({'ordinal':a['ordinal'],'frame':a['frame'],
                       'ready_relative_us':a['readyUs']-first_ready,
                       'reply_relative_us':a['atUs']-first_ready,
                       'request_to_ready_us':a['readyUs']-a['requestUs'],
                       'ready_to_reply_us':wait,'demt_us':a['rttUs'],
                       'reply_to_next_request_us':b['requestUs']-a['atUs'],
                       'request_cycle_us':cycle,'regime':regime})
    groups=[]
    for e in serial:
        if groups and groups[-1][-1]['regime']==e['regime'] and groups[-1][-1]['ordinal']+1==e['ordinal']:
            groups[-1].append(e)
        else:groups.append([e])
    summaries=[]
    for group in groups:
        med=lambda k:statistics.median(e[k] for e in group)
        summaries.append({'regime':group[0]['regime'],'first_ordinal':group[0]['ordinal'],
                          'last_ordinal':group[-1]['ordinal'],'frames':len(group),
                          'first_ready_relative_us':group[0]['ready_relative_us'],
                          'last_reply_relative_us':group[-1]['reply_relative_us'],
                          'median_cycle_us':med('request_cycle_us'),
                          'median_request_to_ready_us':med('request_to_ready_us'),
                          'median_demt_us':med('demt_us'),
                          'median_reply_to_next_request_us':med('reply_to_next_request_us')})
    return {'successful_output_frames':sum(successful(e) for e in out),
            'synchronous_no_outstanding_frames':sum(e.get('sync')==1 and e.get('outstanding')==0 for e in out),
            'serial_pairs':len(serial),'all_output_pairs_serial':len(out)>=2 and len(serial)==len(out)-1,
            'source_fps_for_regime_estimate':fps,
            'reply_to_next_request':distribution([e['reply_to_next_request_us'] for e in serial]),
            'regimes':summaries,'cycles':serial,
            'limit':'observed synchronous cycles, not a proof of guest thread scheduling or encoded FPS'}


def native_sessions(raw: bytes) -> dict:
    """Absolute kernel monotonic timestamps, collected only when startdiag=1."""
    events=trace_events(raw)
    sids=sorted({e['sid'] for e in events})
    reports={}
    for sid in sids:
        group=[e for e in events if e['sid']==sid]
        def rows(phase): return sorted([e for e in group if e['phase']==phase],key=lambda e:e['atUs'])
        starts=rows('vt-start'); out=rows('vt-output'); inp=rows('vt-input'); psc=rows('iris-psc')
        dbuf=rows('vt-dbuf'); iris=rows('iris-output')
        replied=[e for e in out if e.get('why')=='replied' and e.get('guestErr')==0 and e.get('err')==0]
        # The first callback is valid only if the guest received and accepted it.
        first=replied[0] if replied else None
        open_start=starts[0] if starts else None
        first_req=min((e.get('requestUs',0) for e in out if e.get('requestUs',0)>0),default=None)
        if inp:
            first_req=min(first_req or inp[0]['atUs'],inp[0]['atUs'])
        def diff(row,a,b):
            return row[a]-row[b] if row and a in row and b in row and row[a]>=row[b] else None
        p=psc[0] if psc else None
        reports[str(sid)]={'vt_start':open_start,'first_request_us':first_req,'first_accepted_output':first,
             'vt_start_duration_us':diff(open_start,'atUs','requestUs'),
             'vt_open_duration_us':diff(open_start,'openDoneUs','beginUs'),
             'psc':p,'psc_total_us':diff(p,'atUs','beginUs'),
             'psc_initial_dbuf_us':diff(p,'dbufDoneUs','beginUs'),
             'psc_internal_buffers_us':diff(p,'internalDoneUs','dbufDoneUs'),
             'psc_raw_ack_us':diff(p,'rawAckUs','internalDoneUs'),
             'psc_queue_raw_us':diff(p,'atUs','rawAckUs'),
             'sampled_input_events':len(inp),'output_events':len(out),'successful_handoffs':len(replied),
             'guest_handoff_errors':sum(e not in replied for e in out),
             'request_to_output_ready':distribution([v for e in out if (v:=diff(e,'readyUs','requestUs')) is not None]),
             'guest_demt_rtt':distribution([e['rttUs'] for e in out if isinstance(e.get('rttUs'),int) and e['rttUs']>0]),
             'guest_dbuf_initial_rtt':distribution([e['rttUs'] for e in dbuf if e.get('ordinal',0)<=16 and e.get('rttUs',0)>0]),
             'sampled_dbuf_slow_or_failed':sum(e.get('rttUs',0)>=16000 or e.get('ok')!=1 for e in dbuf),
             'sampled_iris_hfi_to_worker':distribution([v for e in iris if (v:=diff(e,'workerUs','hfiUs')) is not None]),
             'sampled_iris_surface_prep':distribution([v for e in iris if (v:=diff(e,'atUs','workerUs')) is not None]),
             'output_ready_intervals':distribution([b['readyUs']-a['readyUs'] for a,b in zip(out,out[1:])
                                                     if 'readyUs' in a and 'readyUs' in b and b['readyUs']>=a['readyUs']]),
             'events':group}
    # Do not compute latency from untimestamped legacy log ordering.
    return {'timestamped':reports,
            'legacy_counts':{name:len(re.findall(pattern,raw)) for name,pattern in (
                ('vt_decoder_start',rb"ELDEN-VTPV: 'dsta' OK"),('iris_decoder_open',rb'ELDEN-IRIS: dec_open OK'),
                ('iris_emitted_markers',rb'ELDEN-IRIS: sid=\d+ emitted frame'),
                ('demt_slow',rb"ELDEN-VTPV: 'Demt' slow"),('dbuf_fail',rb"ELDEN-VTPV: 'Dbuf' FAIL"),
                ('vt_timeout_drop',rb'ELDEN-VTPV: timeout drop'),('idle_session',rb'ELDEN-VTPV: session idle 3s'))},
            'iris_resume_us':[int(m) for m in re.findall(rb'ELDEN-IRIS: PM resume OK[^\r\n]*dt=(\d+) us',raw)]}


def telemetry(raw: bytes) -> dict:
    # Numeric samples, not payload/network addresses. CPU tick observations
    # are sparse; never interpolate a clock trace through an unobserved gap.
    gpu=[];cpu=[];wifi=[]
    for line in raw.splitlines():
        if b'ELDEN-A830-PERF:' in line:
            kv={k.decode():int(v) for k,v in re.findall(rb'(mhz|level|bus|sensor-c|ceiling-mhz|votes)=(-?\d+)',line)}
            if kv:gpu.append(kv)
        if b'ELDEN-CPUGOV: tick' in line:
            m=re.search(rb'cpu0=([\d.]+)C.*?cpu1=([\d.]+)C.*?gpu=([\d.]+)C.*?tier=(\d+)',line)
            f=re.search(rb'ncc0=\d+\((\d+)MHz.*?ncc1=\d+\((\d+)MHz',line)
            if m:
                cpu.append(dict(cpu0_c=float(m[1]),cpu1_c=float(m[2]),gpu_c=float(m[3]),tier=int(m[4]),
                                **({'ncc0_mhz':int(f[1]),'ncc1_mhz':int(f[2])} if f else {})))
        if b'ELDEN-WIFI-P3: tick ' in line:
            kv={k.decode():int(v) for k,v in re.findall(rb'(t|stage|st|scans|frames|err|msi)=(\d+)',line)}
            if kv:wifi.append(kv)
    return {'gpu_samples':gpu,'cpu_samples':cpu,'wifi_driver_samples':wifi,
            'large_gpu_prepare_events':len(re.findall(rb'ELDEN-A830-SLOW-(?:IOCTL|MEM):',raw)),
            'note':'sparse device observations; Wi-Fi driver activity is not per-stream CDN throughput'}


def choose_session(native: dict, anchor: int | None, end_us: float, sid: int | None) -> tuple[dict | None,str]:
    sessions=native['timestamped']
    if sid is not None:
        value=sessions.get(str(sid));return value,'specified session' if value else 'specified session missing'
    candidates=[]
    for key,v in sessions.items():
        if key=='0' or not v['first_accepted_output']:
            continue
        first=v['first_accepted_output']['readyUs']
        if (anchor is None or first>=anchor) and first<=end_us:
            candidates.append(v)
    if len(candidates)==1:return candidates[0],'single decoded session in startup interval (verify it is the visible movie)'
    return None, 'multiple possible decoder sessions; specify --sid' if candidates else 'no timestamped accepted output in startup capture'


def analyze(startup_raw: bytes, stable_raw: bytes, combined_raw: bytes, *, fps: float | None,
            tap_est_us: int | None, verified: bool, selected_sid: int | None=None) -> dict:
    startup=panel_capture(startup_raw); stable=panel_capture(stable_raw)
    input_mark=HID.search(startup_raw)
    tap=int(input_mark[1]) if input_mark else tap_est_us
    tap_source='kernel accepted timestamp' if input_mark else ('host estimate (not exact)' if tap is not None else 'unavailable')
    rate={'fps':fps,'source':'operator supplied source FPS','confirmed':True} if fps else infer_rate(stable)
    used_fps=rate['fps']
    native=native_sessions(combined_raw)
    for session_data in native['timestamped'].values():
        session_data['serial_backpressure']=synchronous_backpressure(session_data['events'],used_fps)
    # A decoder which only starts output during the later capture still
    # proves delayed startup; do not infer the unobserved playback cadence.
    session,why=choose_session(native,tap, stable['end_us'],selected_sid)
    first=session['first_accepted_output'] if session else None
    if first and tap is not None and first['readyUs']<tap:
        first=None;why+='; output predates tap, not a new decoder startup'
    # The renderer cannot present a newly decoded output before it is ready,
    # but a changed full-screen MISR after that time could still be UI.
    candidate_picture=next((c[0] for c in startup['changes'] if first and c[0]>=first['readyUs']),None)
    start_windows=[]
    if tap is not None:
        for i in range(4):
            lo=tap+i*500000; hi=lo+500000
            start_windows.append(cadence(startup,lo,hi,used_fps))
    ready_windows=[]
    stable_from_ready=None
    if first and candidate_picture is not None:
        for i in range(4):
            lo=candidate_picture+i*500000;hi=lo+500000
            ready_windows.append(cadence(startup,lo,hi,used_fps))
        # Consecutive half-second windows prevent a short burst of good
        # frames from being mistaken for a lasting recovery. No extrapolation.
        for a,b in zip(ready_windows,ready_windows[1:]):
            if a['cadence_status']==b['cadence_status']=='PASS':
                stable_from_ready=round(a['start_us']-first['readyUs']);break
    stable_metrics=cadence(stable,stable['start_us'],stable['end_us'],used_fps)
    first_any=next((c[0] for c in startup['changes'] if tap is None or c[0]>=tap),None)
    if not verified or not rate['confirmed']:
        verdict='OBSERVATION_ONLY'
    elif startup['missing_samples'] or stable['missing_samples'] or stable['end_us']-stable['start_us']<2_350_000:
        verdict='INCONCLUSIVE'
    elif not first or candidate_picture is None:
        # Need exact native evidence of when the movie could begin.
        verdict='INCONCLUSIVE'
    elif stable_metrics['cadence_status']!='PASS':
        verdict='FAIL'
    elif len(ready_windows)<2 or any(w['cadence_status']=='INCONCLUSIVE' and w['duration_us']>=450000 for w in ready_windows):
        verdict='INCONCLUSIVE'
    elif any(w['cadence_status']=='FAIL' for w in ready_windows if w['duration_us']>=450000):
        verdict='FAIL'
    elif len([w for w in ready_windows if w['duration_us']>=450000])<4:
        # The 2.6 s capture cannot claim the full first two seconds if video
        # arrived late. First-frame latency is a separate metric.
        verdict='INCONCLUSIVE'
    else:
        verdict='PASS'
    return {'schema':1,'verified_moving_video_without_overlays':verified,'rate':rate,'status':verdict,
            'tap_us':tap,'tap_timestamp_source':tap_source,
            'first_any_picture_change_us':round(first_any-tap) if first_any is not None and tap is not None else None,
            'native_first_output_ready_after_tap_us':first['readyUs']-tap if first and tap is not None else None,
            'native_first_successful_handoff_after_tap_us':first['atUs']-tap if first and tap is not None else None,
            'first_possible_visible_movie_picture_us':round(candidate_picture) if candidate_picture is not None else None,
            'stable_cadence_from_first_native_ready_us':stable_from_ready,
            'startup_panel':{k:startup[k] for k in ('panel_hz','samples','missing_samples','coverage','ready_us','start_us','end_us')},
            'stable_panel':{k:stable[k] for k in ('panel_hz','samples','missing_samples','coverage','ready_us','start_us','end_us')},
            'windows_from_tap_not_video_specific':start_windows,'windows_from_possible_movie_picture':ready_windows,
            'established_playback':stable_metrics,'native':native,'session_selection':why,
            'observations':telemetry(combined_raw),
            'measurement_limit':'whole-panel signatures may include animation, text, overlays, or identical source frames; verify moving movie, quality and selected session on device'}


def capture_panel(console: Console, tap: tuple[int,int] | None) -> tuple[bytes,int|None]:
    offset=len(console.raw);console.send('panel-frames')
    marker=console.wait(READY_OR_REFUSED,offset,5)
    if b'refused' in marker[0]:raise RuntimeError(marker[0].decode(errors='replace'))
    ready_us=int(READY.search(marker[0])[1]);received=time.monotonic()
    estimate=None
    if tap:
        console.pump(.15)
        # Tap normally has no kernel accepted-time marker; using measured host
        # delay is an explicitly approximate time origin (USB delivery unknown).
        estimate=ready_us+round((time.monotonic()-received)*1e6)
        console.input(f'hid tap {tap[0]} {tap[1]}')
    console.wait(END,offset,8);console.pump(.1)
    return bytes(console.raw[offset:]),estimate


def write_report(path: Path, report: dict):
    (path/'report.json').write_text(json.dumps(report,indent=2)+'\n')
    lines=['# Video startup diagnostic','',f"Status: **{report['status']}** — {report['measurement_limit']}",
           f"Source FPS: {report['rate']['fps']} ({report['rate']['source']})",
           f"Tap origin: {report['tap_timestamp_source']}",f"Decoder selection: {report['session_selection']}",'',
           '| Metric | ms (tap-relative values approximate if host estimate) |','|---|---:|']
    for k in ('first_any_picture_change_us','native_first_output_ready_after_tap_us',
              'native_first_successful_handoff_after_tap_us','stable_cadence_from_first_native_ready_us'):
        value=report[k];lines.append(f"| {k} | {'—' if value is None else f'{value/1000:.1f}'} |")
    lines+=['','| Window | Duration ms | Visible pictures Hz | Native-cadence % | Late gaps | Max hold ms | Status |',
            '|---|---:|---:|---:|---:|---:|---|']
    for name,w in ([('tap '+str(i+1),x) for i,x in enumerate(report['windows_from_tap_not_video_specific'])]+
                   [('movie candidate '+str(i+1),x) for i,x in enumerate(report['windows_from_possible_movie_picture'])]+
                   [('established',report['established_playback'])]):
        f=w.get('normal_fraction');lines.append(f"| {name} | {w['duration_us']/1000:.0f} | {w['picture_hz']} | {'—' if f is None else f'{f*100:.1f}'} | {w.get('late_intervals','—')} | {w['max_hold_us']/1000:.1f} | {w['cadence_status']} |")
    lines+=['','Kernel VTPV / Iris phases, GPU/CPU/Wi-Fi samples and raw counts are included in report.json. The movie cadence gate does not use the 120 Hz scrolling threshold.']
    for sid,v in report['native']['timestamped'].items():
        lines.extend(['',f'## Decoder {sid}', '| Native timing | ms |', '|---|---:|'])
        first=v['first_accepted_output']
        timings=[('dsta request to host reply preparation',v['vt_start_duration_us']),
                 ('Iris session open',v['vt_open_duration_us']),('first PSC total',v['psc_total_us']),
                 ('PSC initial guest IOSurface pool',v['psc_initial_dbuf_us']),
                 ('PSC internal buffers',v['psc_internal_buffers_us']),('PSC RAW start ack',v['psc_raw_ack_us']),
                 ('PSC output mapping/queue',v['psc_queue_raw_us']),
                 ('first emitted request → surface ready',first['readyUs']-first['requestUs'] if first else None),
                 ('first guest Demt RTT',first['rttUs'] if first else None),
                 ('startup request → output surface ready P95',v['request_to_output_ready']['p95_us']),
                 ('startup guest Demt RTT P95',v['guest_demt_rtt']['p95_us']),
                 ('sampled HFI receipt → worker P95',v['sampled_iris_hfi_to_worker']['p95_us']),
                 ('sampled surface prep P95',v['sampled_iris_surface_prep']['p95_us'])]
        for name,x in timings:lines.append(f"| {name} | {'—' if x is None else f'{x/1000:.2f}'} |")
        lines.append(f"\nObserved handoffs: {v['successful_handoffs']}/{v['output_events']} (guest callback, **not** guaranteed scanout).")
        serial=v.get('serial_backpressure',{})
        if serial.get('serial_pairs'):
            lines.extend(['',f"Serial synchronous input cycles: {serial['serial_pairs']}; median native reply → next request: {serial['reply_to_next_request']['p50_us']/1000:.3f} ms.",
                          '', '| Contiguous regime | Frame ordinals | Frame count | Cycle median ms | Request→ready median ms | Demt median ms | Reply→next input median ms |',
                          '|---|---|---:|---:|---:|---:|---:|'])
            for g in serial['regimes']:
                lines.append(f"| {g['regime']} | {g['first_ordinal']}–{g['last_ordinal']} | {g['frames']} | {g['median_cycle_us']/1000:.2f} | {g['median_request_to_ready_us']/1000:.2f} | {g['median_demt_us']/1000:.2f} | {g['median_reply_to_next_request_us']/1000:.2f} |")
    (path/'REPORT.md').write_text('\n'.join(lines)+'\n')


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--analyse',type=Path,help='analyse a prior directory without opening a device')
    p.add_argument('--out',type=Path,required=True)
    p.add_argument('--device',default='/dev/cu.usbmodemELDEN_XNU1')
    p.add_argument('--tap',type=int,nargs=2,metavar=('X','Y'),help='live: tap a visually verified card, normalized 0–32767')
    p.add_argument('--fps',type=float,help='known source video FPS (e.g. 24, 29.97, 30, 60); omit for unconfirmed estimate')
    p.add_argument('--sid',type=int,help='select decoder session ID if multiple playback/thumbnail sessions occurred')
    p.add_argument('--verified-video',action='store_true',help='operator verified moving video, appropriate quality and no animated overlay')
    p.add_argument('--cache-state',choices=('cold','warm','unknown'),default='unknown',help='record operator-controlled matched playback condition')
    p.add_argument('--content-label',default='',help='local non-sensitive label for matched video/quality; no URL required')
    p.add_argument('--settle',type=float,default=1.5,help='seconds between startup and established capture (no input during playback)')
    p.add_argument('--no-stats',action='store_true',help='omit present-stats before/after to reduce perturbation')
    a=p.parse_args()
    if a.fps is not None and (not math.isfinite(a.fps) or not 12<=a.fps<=120):p.error('--fps must be in 12..120 fps')
    if not math.isfinite(a.settle) or not 0<=a.settle<=20:p.error('--settle must be 0..20 seconds')
    if not a.analyse and (a.tap is None or any(not 0<=v<=32767 for v in a.tap)):
        p.error('live capture requires explicit normalized --tap X Y (0..32767)')
    a.out.mkdir(parents=True,exist_ok=False)
    if a.analyse:
        base=a.analyse;meta=json.loads((base/'capture.json').read_text()) if (base/'capture.json').exists() else {}
        startup=(base/'startup.log').read_bytes();stable=(base/'stable.log').read_bytes()
        combined=(base/'usb.log').read_bytes() if (base/'usb.log').exists() else startup+stable
        estimate=meta.get('tap_estimated_us');fps=a.fps if a.fps is not None else meta.get('fps')
        verified=a.verified_video or meta.get('verified_video',False)
        report=analyze(startup,stable,combined,fps=fps,tap_est_us=estimate,verified=verified,selected_sid=a.sid)
        report['conditions']=meta
        for name in ('stats-before.log','stats-after.log'):
            if (base/name).exists(): (a.out/name).write_bytes((base/name).read_bytes())
    else:
        console=Console(a.device,a.out/'usb.log')
        meta={'fps':a.fps,'verified_video':a.verified_video,'cache_state':a.cache_state,
              'content_label':a.content_label,'settle_s':a.settle,'tap':a.tap}
        try:
            console.pump(.2)
            if not a.no_stats:(a.out/'stats-before.log').write_bytes(console.stats())
            console.pump(.25)
            startup,estimate=capture_panel(console,tuple(a.tap));(a.out/'startup.log').write_bytes(startup)
            meta['tap_estimated_us']=estimate;(a.out/'capture.json').write_text(json.dumps(meta,indent=2)+'\n')
            console.pump(a.settle)
            stable,_=capture_panel(console,None);(a.out/'stable.log').write_bytes(stable)
            if not a.no_stats:(a.out/'stats-after.log').write_bytes(console.stats())
            combined=bytes(console.raw)
        finally:
            # No automatic back/swipe or playback state modification: verify
            # movie visually, then operator performs the next matched open.
            console.close()
        report=analyze(startup,stable,combined,fps=a.fps,tap_est_us=estimate,verified=a.verified_video,selected_sid=a.sid)
        report['conditions']=meta
    if (a.out/'stats-before.log').exists() and (a.out/'stats-after.log').exists():
        delta=stats_delta(stats_snapshot((a.out/'stats-before.log').read_bytes()),stats_snapshot((a.out/'stats-after.log').read_bytes()))
        report['counter_delta']=delta;report['health_failures']=health_failures(delta)
        if report['health_failures']:report['status']='FAIL'
    write_report(a.out,report);print(f"{report['status']}: {a.out/'REPORT.md'}")
    return 0 if report['status']=='PASS' else 1 if report['status']=='FAIL' else 2


if __name__=='__main__':
    raise SystemExit(main())

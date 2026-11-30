#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline attribution of Elden's panel captures and GPU/memory telemetry.

Telemetry rows are cumulative and sampled periodically, not per-frame timing.
Frame-gap records include device uptime and are only attributed to a scenario
when that timestamp lies in its captured window.
"""
from __future__ import annotations
import argparse
import json
import re
from pathlib import Path
from elden_fluidity import READY, HID, ROW as PANEL_ROW, END, parse_swaps, swap_metrics, all_scenarios, percentile
from collections import Counter

ROW = re.compile(rb'ELDEN-METAL-ROW:\s+\d+\s+([^\r\n]+)')
GAP = re.compile(r't(\d+) g(\d+) e(\d+) p(\d+) l(\d+) c(\d+) a(\d+) i(\d+) w(\d+) f(\d+)')
PASS = re.compile(r'PT[a-z] m(\d+) (\d+)x(\d+) f(\d+) c(\d+) s(\d+) fl(\d+) n(\d+) d(\d+) (\d+)ms avg(\d+) max(\d+)')
LINEAR_POLICY = re.compile(r'LG keep (\d+) tg (\d+) ts (\d+) pad (\d+)')


def latest_row(raw, prefix):
    rows=[r.decode(errors='replace') for r in ROW.findall(raw)]
    return next((r for r in reversed(rows) if r.startswith(prefix)),None)


def linear_policy(raw):
    """Latest complete optional mode-2 policy row, not per-scene counters.

    A legacy log or a partial transmission has no policy evidence. Do not
    fill missing counters with zero (which would imply the tuner never ran).
    """
    row=latest_row(raw,'LG ')
    m=LINEAR_POLICY.fullmatch(row) if row is not None else None
    return dict(zip(('memoryless_kept_gmem','tuner_gmem','tuner_sysmem','padding_excluded'),map(int,m.groups()))) if m else {}


def kv_last(raw, prefix):
    rows=[line for line in raw.decode(errors='replace').splitlines() if line.startswith(prefix)]
    return {k:int(v) for k,v in re.findall(r'([\w-]+)=(\d+)(?=\s|$)',rows[-1])} if rows else {}


def swap_pipeline(raw, lo, hi):
    """Separate validated frame arrival, fence, flip, latch, and next arrival.

    These are display lifecycle timestamps, not GPU engine execution samples.
    In particular, time from validation to fence may include GPU scheduling;
    a positive next-arrival-after-latch is not proof that the producer blocked
    on retirement (it might simply have been busy encoding the next frame).
    """
    rows=[r for r in parse_swaps(raw) if lo<=r[0]<hi]
    valid=[r for r in rows if 0<=r[1]<=r[2]<=r[3]]
    def summary(v):
        return {'count':len(v),'p50_us':percentile(v,.5),'p95_us':percentile(v,.95),'max_us':max(v,default=None)}
    pairs=list(zip(rows,rows[1:]))
    complete=[(a,b) for a,b in pairs if 0<=a[1]<=a[2]<=a[3]]
    after_latch=[b[0]-a[0]-a[3] for a,b in complete]
    return {'arrivals':len(rows),'complete':len(valid),
            'arrival_gap':summary([b[0]-a[0] for a,b in pairs]),
            'validation_to_fence':summary([r[1] for r in valid]),
            'fence_to_flip':summary([r[2]-r[1] for r in valid]),
            'flip_to_latch':summary([r[3]-r[2] for r in valid]),
            'next_arrival_after_fence':summary([b[0]-a[0]-a[1] for a,b in complete]),
            'next_arrival_after_latch':summary(after_latch),
            'next_arrival_before_latch':sum(v<0 for v in after_latch)}


def attribute_hitches(raw, active_ms=1300):
    ready=READY.search(raw); end=END.search(raw)
    if not ready or not end:return {'unavailable':True}
    panels=[(int(s),int(t),int(l),(a,b)) for s,t,l,a,b in PANEL_ROW.findall(raw[ready.end():end.start()])]
    if len(panels)<2:return {'unavailable':True}
    start=int(ready[1]); accepted=int(HID.search(raw)[1]) if HID.search(raw) else start+150000
    limit=min(start+2600000, accepted+active_ms*1000)
    period=1000000/120
    changes=[(i,t-line*period/3400) for i,(seq,t,line,crc) in enumerate(panels) if i and crc!=panels[i-1][3] and (seq-panels[i-1][0])&0xffffffff==1]
    changes=[(i,t) for i,t in changes if accepted<=t<=limit]
    swaps=parse_swaps(raw); counts=Counter(); lost=Counter(); examples=[]
    for (ia,a),(ib,b) in zip(changes,changes[1:]):
        gap=b-a
        if gap<=1.5*period:continue
        n=max(1,int(gap/period+.5)-1)
        # A swap latched at time T produces its new MISR picture at the
        # following VSync. The first missing picture after A needed a latch
        # at A. Exclude already-displayed swaps; missing trace is unknown.
        target=a
        if any((panels[i][0]-panels[i-1][0])&0xffffffff!=1 for i in range(ia+1,ib+1)) or not swaps or not (swaps[0][0]<=target and swaps[-1][0]>=target):
            cause='unknown'
        else:
            candidates=[r for r in swaps if target-30000<r[0]<b-period+1000 and (r[3]<0 or r[0]+r[3]>target-4000)]
            arrived=[r for r in candidates if r[0]<=target]
            done=[r for r in arrived if r[1]>=0 and r[0]+r[1]<=target]
            if not arrived:cause='producer'
            elif not done:cause='gpu'
            elif not any(r[3]>=0 and r[0]+r[3]<=target+1000 for r in done):cause='display'
            else:cause='same_picture'
        counts[cause]+=1;lost[cause]+=n
        examples.append({'target_us':round(target),'gap_us':round(gap),'lost':n,'cause':cause})
    return {'hitches':dict(counts),'missed_refreshes':dict(lost),'examples':examples}


def profile(raw, active_ms=1300, idle=False):
    rows=[r.decode(errors='replace') for r in ROW.findall(raw)]
    start=int(READY.search(raw)[1]) if READY.search(raw) else None
    accepted=int(HID.search(raw)[1]) if HID.search(raw) else start
    gaps={}
    for row in rows:
        if not row.startswith('FG'):continue
        for m in GAP.finditer(row):
            t,g,*cost=map(int,m.groups()); keys=['encode','pipeline','library','compile','allocation','import','wait','flush']
            gaps[t]={'t_ms':t,'gap_ms':g,**dict(zip(keys,cost))}
    in_window=[r for t,r in sorted(gaps.items()) if start is not None and start/1000<=t<=(start+2600000)/1000]
    passes={}
    for row in rows:
        m=PASS.match(row)
        if m:
            mode,w,h,fmt,c,swap,flags,n,draws,ms,avg,max_us=map(int,m.groups())
            passes[(mode,w,h,fmt,c,flags)]={'mode':mode,'width':w,'height':h,'format':fmt,'colors':c,'flags':flags,'count':n,'draws':draws,'gpu_ms':ms,'avg_us':avg,'max_us':max_us}
    report={'start_us':start,'swap':swap_metrics(raw,[(accepted,min(start+2600000,accepted+active_ms*1000))]) if start is not None else swap_metrics(raw),
            'swap_pipeline':swap_pipeline(raw,accepted,min(start+2600000,accepted+active_ms*1000)) if start is not None else {},
            'hitch_attribution':{'idle':True} if idle else attribute_hitches(raw,active_ms),'frame_gap_records_in_window':in_window,'frame_gap_history':list(gaps.values()),
            'pass_shapes':sorted(passes.values(),key=lambda r:r['gpu_ms'],reverse=True),
            'memory_pool':kv_last(raw,'ELDEN-A830-POOL:'),'memory_phases':kv_last(raw,'ELDEN-A830-MEM-PHASE:'),
            'frame_gap_summary':latest_row(raw,'FG '),'gpu_gate':latest_row(raw,'K kernel gate'),
            'scheduled_wait':latest_row(raw,'J scheduled wait'),'pipeline':latest_row(raw,'T pipeline'),
            'import_sweep':latest_row(raw,'IMT '),'memory_table':latest_row(raw,'MEM '),'held_imports':latest_row(raw,'PE ')}
    lp=linear_policy(raw)
    if lp:report['linear_gmem_policy']=lp
    return report


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('capture',type=Path);p.add_argument('--out',type=Path,required=True);a=p.parse_args()
    scenarios={s.name:s for s in all_scenarios()}
    reports={}
    for f in sorted(a.capture.glob('scenario-*.log')):
        sc=scenarios.get(re.sub(r'-\d+$','',f.stem.removeprefix('scenario-')))
        reports[f.stem]=profile(f.read_bytes(),sc.active_ms if sc else 1300,sc.idle if sc else False)
    if not reports:p.error('no scenario captures found')
    a.out.mkdir(parents=True,exist_ok=True)
    (a.out/'profile.json').write_text(json.dumps(reports,indent=2)+'\n')
    lines=['# GPU attribution','', 'Pass and allocation counters are cumulative snapshots; in-window frame-gap records are timestamp matched.', '', '| Scenario | GPU P95 ms | Pool used MiB | Dynamic peak MiB | Full-screen sysmem max µs | In-window gap records |', '|---|---:|---:|---:|---:|---:|']
    for n,r in reports.items():
        gpu=r['swap']['gpu_p95_us']; pool=r['memory_pool']; full=[x['max_us'] for x in r['pass_shapes'] if x['mode']==2 and x['width']*x['height']>=5000000]
        lines.append(f"| {n} | {gpu/1000:.2f} | {pool.get('used','—')} | {pool.get('dyn-peak','—')} | {max(full,default='—')} | {len(r['frame_gap_records_in_window'])} |" if gpu is not None else f"| {n} | — | {pool.get('used','—')} | {pool.get('dyn-peak','—')} | {max(full,default='—')} | {len(r['frame_gap_records_in_window'])} |")
    lines.extend(['','## Missed refresh opportunities by timing attribution (heuristic, not proof)','', '| Scenario | Producer | GPU | Display | Same picture | Unknown |','|---|---:|---:|---:|---:|---:|'])
    for name,r in reports.items():
        lost=r['hitch_attribution'].get('missed_refreshes',{})
        lines.append('| '+name+' | '+' | '.join(str(lost.get(k,0)) for k in ('producer','gpu','display','same_picture','unknown'))+' |')
    lines.extend(['','## Display lifecycle (median, ms)','', 'Validation-to-fence is a pipeline interval, not pure shader execution. A positive next-arrival-after-latch is evidence of timing, not proof of a retirement dependency.', '', '| Scenario | Arrival gap | Validation → fence | Fence → flip | Flip → latch | Next arrival − previous latch | Next arrives before latch |','|---|---:|---:|---:|---:|---:|---:|'])
    for name,r in reports.items():
        v=r['swap_pipeline']
        def med(k):
            x=v.get(k,{}).get('p50_us');return f'{x/1000:.3f}' if x is not None else '—'
        lines.append('| '+name+' | '+' | '.join(med(k) for k in ('arrival_gap','validation_to_fence','fence_to_flip','flip_to_latch','next_arrival_after_latch'))+' | '+str(v.get('next_arrival_before_latch','—'))+' |')
    if any('linear_gmem_policy' in r for r in reports.values()):
        lines.extend(['','## Optional adaptive linear policy (cumulative snapshots)','',
                      'Missing rows are not zero; the periodic table may include work from previous scenes.', '',
                      '| Scenario | Memoryless kept GMEM | Tuner GMEM | Tuner SYSMEM | Unsafe padding excluded |',
                      '|---|---:|---:|---:|---:|'])
        for name,r in reports.items():
            v=r.get('linear_gmem_policy',{})
            lines.append('| '+name+' | '+' | '.join(str(v.get(k,'—')) for k in ('memoryless_kept_gmem','tuner_gmem','tuner_sysmem','padding_excluded'))+' |')
    (a.out/'PROFILE.md').write_text('\n'.join(lines)+'\n')
    print(f'Profiled {len(reports)} captures')

if __name__=='__main__':main()

#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline timing evidence for heavy native system transitions.

Only consecutive, complete latched ELDEN-SWAP records are paired. The
driver's `gpu` timestamp is an observation of the captured fence, not a GPU
execution timestamp, and `latch` is logged *before* the stock family's
completeCurrentSwap() call. No metric here proves a CPU/GPU dependency or
measures the missing retirement callback. Keep the physical panel report
as the fluency gate; this report explains where tracked time elapsed.
"""
from __future__ import annotations

import argparse
import json
import re
from pathlib import Path
from dataclasses import dataclass
from elden_fluidity import SWAP, percentile

PERIOD = 1_000_000 / 120
HEAVY = ('notification-open', 'notification-close', 'spotlight-open',
         'spotlight-close', 'settings-close', 'rotate-')
STAGE_FIELDS=('n','serial','swap1','val','kick','poll','hook','work','fence','flip','latch',
              'rb','re','rr','vi','vw','nb','ne','vs','vr','tgt','obs','hr','flags')
STAGE_RECORD=re.compile(rb'ELDEN-STAGE: '+b' '.join(k.encode()+rb'=(\d+)' for k in STAGE_FIELDS)+rb'\r?\n')
STAGE2_FIELDS=tuple(k for k in STAGE_FIELDS if k not in ('vi','vw','nb','ne'))
STAGE2_RECORD=re.compile(rb'ELDEN-STAGE2: '+rb' '.join(rb'(\d+)' for _ in STAGE2_FIELDS)+rb'\r?\n')
STAGE_END=re.compile(rb'ELDEN-STAGE: end total=(\d+) lost=(\d+)')
STAGE_DIRECT=1<<3
STAGE_FENCE_KNOWN=1<<2
STAGE_VSYNC=1<<5


@dataclass(frozen=True)
class Swap:
    seq: int
    arrival: int
    fence: int
    flip: int
    latch: int


def swaps_from_log(raw: bytes):
    """Preserve sequence IDs, omit conflicting and invalid observations."""
    rows, conflicts = {}, set()
    invalid = set()
    for seq, arrival, gpu, flip, latch in SWAP.findall(raw):
        seq, a, g, f, l = map(int, (seq, arrival, gpu, flip, latch))
        if a <= 0 or not 0 <= g <= f <= l:
            invalid.add(seq)
            continue
        s = Swap(seq, a, a+g, a+f, a+l)
        if seq in rows and rows[seq] != s:
            conflicts.add(seq)
        rows[seq] = s
    excluded = invalid | conflicts
    return [s for n,s in sorted(rows.items()) if n not in excluded], len(excluded)


def interval_between(a: Swap, b: Swap):
    """Partition A's validation→B's validation interval by observed stages.

    The post-latch part means only that A's recorded latch was before B's
    validation. It can include unmeasured retire/notification work. Likewise,
    B's validation→fence-observation can overlap A's confirmed latch: the
    display work loop may not kick B until its previous transfer clears.
    """
    if b.seq != a.seq+1 or b.arrival <= a.arrival or b.latch < a.latch:
        return None
    end = b.arrival
    fence = min(a.fence, end)
    flip = min(a.flip, end)
    latch = min(a.latch, end)
    overlap = max(0, min(a.latch, b.fence)-b.arrival)
    return {'seq':b.seq, 'prior_arrival_us':a.arrival,
            'next_arrival_us':b.arrival,'gap_us':end-a.arrival,
            'prior_await_fence_observed_us':fence-a.arrival,
            'prior_fence_to_flip_us':flip-fence,
            'prior_flip_to_latch_us':latch-flip,
            'post_prior_latch_us':end-latch,
            'next_before_prior_latch':end<a.latch,
            'next_validation_to_fence_observed_us':b.fence-b.arrival,
            'next_observation_overlap_prior_latch_us':overlap,
            'next_observation_after_prior_latch_us':b.fence-b.arrival-overlap}


def stats(values):
    return {'n':len(values),'p50_us':percentile(values,.5),
            'p95_us':percentile(values,.95),'max_us':max(values,default=None)}


def source_stages(raw, swaps, lo, hi):
    """Optional R42 source-stage trace; only exact linked direct swaps count.

    The ring's publication ID is not the request ID; swap1 links to the
    existing latched-swap index. Require the exact recorded flip/latch and
    fence observation (if known), and preserve missing hook/timer as unknown.
    """
    stage,conflict={},set()
    for fmt,fields in ((STAGE_RECORD,STAGE_FIELDS),(STAGE2_RECORD,STAGE2_FIELDS)):
        for match in fmt.findall(raw):
            row={k:0 for k in STAGE_FIELDS};row.update(zip(fields,map(int,match)))
            n=row['n']
            if n in stage and stage[n]!=row:conflict.add(n)
            stage[n]=row
    ends=set(STAGE_END.findall(raw))
    if not stage and not ends:return {}
    matches={s.seq:s for s in swaps}
    valid=[];mismatch=0;unlinked=0
    for n,r in stage.items():
        if n in conflict or not lo<=r['val']<=hi:continue
        if not r['swap1'] or not r['flags']&STAGE_DIRECT:unlinked+=1;continue
        s=matches.get(r['swap1']-1)
        if not s:unlinked+=1;continue
        if (r['flip']!=s.flip or r['latch']!=s.latch or
            (r['flags']&STAGE_FENCE_KNOWN and r['fence']!=s.fence) or
            not r['val']<=r['flip']<=r['latch']<=r['rb']<=r['re']<=r['rr']):
            mismatch+=1;continue
        valid.append(r)
    valid.sort(key=lambda r:r['val'])
    def durations(begin,end,require=0):
        return stats([r[end]-r[begin] for r in valid if r[begin] and r[end]>=r[begin] and (not require or r['flags']&require)])
    # Signed next-arrival-minus-retire-return is legitimate when the native
    # producer validated another frame before the current family's call ended.
    post_return=[]
    for a,b in zip(valid,valid[1:]):
        if b['swap1']==a['swap1']+1:post_return.append(b['val']-a['rr'])
    return {'observed_direct':len(valid),'unlinked_or_copied':unlinked,'identity_or_order_mismatch':mismatch,
            'conflicting_publication_ids':len(conflict),
            'reported_lost':sum(int(x[1]) for x in ends),
            'validation_to_kick':durations('val','kick'),
            'kick_to_poll':durations('kick','poll'),
            'poll_to_fence_observed':durations('poll','fence',STAGE_FENCE_KNOWN),
            'poll_to_hook':durations('poll','hook'),
            'fence_hook_to_workloop':durations('hook','work'),
            'workloop_to_fence_observed':durations('work','fence',STAGE_FENCE_KNOWN),
            'latch_to_retire_begin':durations('latch','rb'),
            'retire_begin_to_family_call':durations('rb','re'),
            'family_complete_current_swap':durations('re','rr'),
            'vsync_irq_to_workloop':durations('vi','vw',STAGE_VSYNC),
            'vsync_notify_duration':durations('nb','ne',STAGE_VSYNC),
            'next_validation_minus_prior_retire_return':stats(post_return)}


def window_metrics(rows, lo, hi):
    selected=[r for r in rows if lo<=r.arrival<=hi]
    intervals=[x for a,b in zip(selected,selected[1:]) if (x:=interval_between(a,b))]
    long=[x for x in intervals if x['gap_us']>1.5*PERIOD]
    phases=('prior_await_fence_observed_us','prior_fence_to_flip_us',
            'prior_flip_to_latch_us','post_prior_latch_us')
    metrics={k:stats([x[k] for x in intervals]) for k in (
        'gap_us','post_prior_latch_us','next_validation_to_fence_observed_us',
        'next_observation_overlap_prior_latch_us',
        'next_observation_after_prior_latch_us')}
    return {'rows':len(selected),'pairs':len(intervals),
            'unpaired_adjacent':max(0,len(selected)-1-len(intervals)),
            'next_before_prior_latch':sum(x['next_before_prior_latch'] for x in intervals),
            'arrival_gaps_gt_1_5_period':len(long),
            'long_gap_phase_sums_us':{k:sum(x[k] for x in long) for k in phases},
            'post_latch_gt_period':sum(x['post_prior_latch_us']>PERIOD for x in intervals),
            'post_latch_ge_50ms':sum(x['post_prior_latch_us']>=50000 for x in intervals),
            'next_fence_observed_gt_period':sum(x['next_validation_to_fence_observed_us']>PERIOD for x in intervals),
            'next_fence_after_prior_latch_gt_period':sum(x['next_observation_after_prior_latch_us']>PERIOD for x in intervals),
            'fence_to_flip_ge_1ms':sum(r.flip-r.fence>=1000 for r in selected),
            'flip_to_latch_gt_1_5_period':sum(r.latch-r.flip>1.5*PERIOD for r in selected),
            'metrics':metrics,
            'longest_post_latch':sorted(long,key=lambda x:x['post_prior_latch_us'],reverse=True)[:3],
            'longest_observation_after_prior_latch':sorted(intervals,key=lambda x:x['next_observation_after_prior_latch_us'],reverse=True)[:3]}


def scenario(raw,panel):
    rows,excluded=swaps_from_log(raw)
    lo,hi=panel['active_start_us'],panel['active_end_us']
    first,last=panel.get('first_change_us'),panel.get('last_change_us')
    active=window_metrics(rows,lo,hi)
    motion=window_metrics(rows,lo+first,lo+last) if first is not None and last is not None and last>=first else {}
    first_validation=next((r.arrival-lo for r in rows if lo<=r.arrival<=hi),None)
    result={'first_visible_us':first,'first_validation_us':first_validation,
            'panel_p95_us':panel.get('p95_us'),'panel_worst_us':panel.get('max_us'),
            'panel_missed_refreshes':panel.get('missed_refreshes'),
            'panel_coverage':panel.get('panel_coverage'),'excluded_swap_ids':excluded,
            'active':active,'visible_motion_bracket':motion}
    source=source_stages(raw,rows,lo+first,lo+last) if first is not None and last is not None and last>=first else {}
    if source:result['source_stages']=source
    return result


def analyze(capture):
    data=json.loads((capture/'report.json').read_text())['scenarios']
    # A retire can finish after the preceding present-stats read emitted the
    # original swap. Match the optional stage by exact swap index across the
    # whole run rather than assuming both dumps landed in the same scene file.
    combined=(capture/'usb.log').read_bytes() if (capture/'usb.log').is_file() else b''
    global_stages=bool(STAGE_RECORD.search(combined) or STAGE2_RECORD.search(combined) or STAGE_END.search(combined))
    global_swaps=swaps_from_log(combined)[0] if global_stages else []
    result={}
    for name,panel in data.items():
        if not any(x in name for x in HEAVY) or 'active_start_us' not in panel:
            continue
        f=capture/f'scenario-{name}.log'
        if f.is_file():
            result[name]=scenario(f.read_bytes(),panel)
            first,last=panel.get('first_change_us'),panel.get('last_change_us')
            if global_stages and first is not None and last is not None and last>=first:
                lo=panel['active_start_us']
                st=source_stages(combined,global_swaps,lo+first,lo+last)
                if st:
                    st['loss_scope']='whole USB capture'
                    result[name]['source_stages']=st
    return result


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('captures',nargs='+',type=Path)
    p.add_argument('--out',type=Path,required=True)
    a=p.parse_args()
    out={c.name:analyze(c) for c in a.captures}
    if not any(out.values()):p.error('no complete heavy captures')
    a.out.mkdir(parents=True,exist_ok=True)
    (a.out/'system-pipeline.json').write_text(json.dumps(out,indent=2)+'\n')
    lines=['# Heavy native transition timing','',
           'All counts and medians below use complete consecutive validated-arrival pairs within the first-to-last changed-picture bracket. Fence time is observed by the display, latch is recorded before stock retirement. Do not treat these as GPU execution or retirement durations. Initial visible response is separately reported.','']
    for run,cases in out.items():
        lines.extend([f'## {run}','',
                      '| Scene | First visible ms | Panel worst ms | Pairs | Long arrival gaps | P95 post-latch ms | >=50ms post-latch | P95 fence observed after prior latch ms | >8.33ms after prior latch | Fence→flip >=1ms | Flip→latch >12.5ms |',
                      '|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|'])
        for name,r in cases.items():
            m=r['visible_motion_bracket'];met=m.get('metrics',{})
            def ms(v):return f'{v/1000:.2f}' if v is not None else '—'
            def p95(k):return ms(met.get(k,{}).get('p95_us'))
            lines.append(f"| {name} | {ms(r['first_visible_us'])} | {ms(r['panel_worst_us'])} | {m.get('pairs','—')} | {m.get('arrival_gaps_gt_1_5_period','—')} | {p95('post_prior_latch_us')} | {m.get('post_latch_ge_50ms','—')} | {p95('next_observation_after_prior_latch_us')} | {m.get('next_fence_after_prior_latch_gt_period','—')} | {m.get('fence_to_flip_ge_1ms','—')} | {m.get('flip_to_latch_gt_1_5_period','—')} |")
        lines.append('')
        if any('source_stages' in r for r in cases.values()):
            lines.extend(['### Optional R42 source stages (P95 ms)','',
                          'Only direct records linked to exact ELDEN-SWAP timestamps are used across the whole USB capture when available. Reported lost is scoped to that capture, not a scene; missing hook/work notifications remain unknown. Retirement duration is the actual stock family call, not the hardware latch.','',
                          '| Scene | Matched | Reported lost | Validation→kick | Poll→hook | Hook→workloop | Workloop→fence observed | Latch→retire begin | Family completion | VSync notify | Prior retire return→next validation |',
                          '|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|'])
            for name,r in cases.items():
                s=r.get('source_stages',{})
                def p95source(k):return ms(s.get(k,{}).get('p95_us'))
                keys=('validation_to_kick','poll_to_hook','fence_hook_to_workloop','workloop_to_fence_observed','latch_to_retire_begin','family_complete_current_swap','vsync_notify_duration','next_validation_minus_prior_retire_return')
                lines.append('| '+name+' | '+str(s.get('observed_direct','—'))+' | '+str(s.get('reported_lost','—'))+' | '+' | '.join(p95source(k) for k in keys)+' |')
            lines.append('')
    (a.out/'SYSTEM-PIPELINE.md').write_text('\n'.join(lines)+'\n')
    print(f'Analyzed {sum(map(len,out.values()))} heavy captures')


if __name__=='__main__':main()

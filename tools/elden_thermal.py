#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Low-overhead matched idle/light-UI thermal workload via USB.

Do not change OPPs, thresholds, idle-state configuration, or reset counters.
SCMI and PSCI snapshots are read-only at phase boundaries. There is no
per-frame present-stats, screenshot, or GPU diagnostic stream in this test.
Use a separate elden_fluidity run for motion correctness.
"""
from __future__ import annotations
import argparse
import json
import re
import time
from pathlib import Path
from elden_fluidity import Console, BILI_DOWN, BILI_UP

CPU = re.compile(rb'ELDEN-CPUGOV: (?:tick|query|started) mode=(\d+) '
                 rb'cpu0=(-?\d+\.\d+)C\(max=(-?\d+\.\d+)\) '
                 rb'cpu1=(-?\d+\.\d+)C\(max=(-?\d+\.\d+)\) '
                 rb'gpu=(-?\d+\.\d+)C\(max=(-?\d+\.\d+)\) '
                 rb'tier=(\d+)\(t1=(\d+),t2=(\d+),t3=(\d+)\) '
                 rb'ncc0=(\d+)\((\d+)MHz/pk(\d+)\) ncc1=(\d+)\((\d+)MHz/pk(\d+)\)'
                 rb'.*?\bsets=(\d+) busy=(\d+) err=(\d+)')
PSCI = re.compile(rb'ELDEN-PSCI-IDLE: cpu=(\d+) wfi=(\d+) c4=(\d+)\((\d+)ms\) '
                  rb'cl5=(\d+)\((\d+)ms\) ss3=(\d+)\((\d+)ms\) den=(\d+) '
                  rb'veto=(\d+)/(\d+) err=(\d+)')
HEAT = re.compile(rb'ELDEN-CPUGOV: heat policy=(\d+) episodes=(\d+) tier4=(\d+) high_ms=(\d+) urgent=(\d+) slack=(\d+) wakes=(\d+) busy_mask=0x([0-9a-fA-F]+)')
TRANS = re.compile(rb'ELDEN-THERMAL: t=(\d+)ms tier=(\d+)>(\d+) cluster=(\d+)/(\d+) cpu=(-?\d+)/(-?\d+) gpu=(-?\d+) sensor=(\d+)/(\d+)/(\d+) opp=(\d+)/(\d+) util=(\d+)/(\d+) active=(\d+)/(\d+) hints=(\d+)/(\d+)/(\d+)')


def cpu_samples(raw):
    keys=('mode','cpu0_c','cpu0_max_c','cpu1_c','cpu1_max_c','gpu_c','gpu_max_c',
          'tier','t1','t2','t3plus','ncc0_opp','ncc0_mhz','ncc0_peak_mhz','ncc1_opp',
          'ncc1_mhz','ncc1_peak_mhz','sets','busy','err')
    return [dict(zip(keys,[float(v) if 1<=i<=6 else int(v) for i,v in enumerate(m)])) for m in CPU.findall(raw)]


def idle_samples(raw):
    keys=('cpu','wfi','c4','c4_ms','cl5','cl5_ms','ss3','ss3_ms','denied','ufs_veto','drv2_veto','err')
    rows=[dict(zip(keys,map(int,m))) for m in PSCI.findall(raw)]
    return {str(r['cpu']):r for r in rows}


def heat_samples(raw):
    keys=('policy','episodes','tier4','high_ms','urgent','slack','wakes','busy_mask')
    return [dict(zip(keys,[int(v,16 if i==7 else 10) for i,v in enumerate(m)])) for m in HEAT.findall(raw)]


def transitions(raw):
    keys=('time_ms','from_tier','to_tier','tier0','tier1','cpu0_deci','cpu1_deci','gpu_deci',
          'sensor0','sensor1','sensorg','opp0','opp1','util0','util1','active0','active1','touch','flip','csw')
    return [dict(zip(keys,map(int,m))) for m in TRANS.findall(raw)]


def snapshot(console):
    offset=len(console.raw);console.send('scmi');console.wait(re.compile(rb'ELDEN-SCMI: end'),offset,8)
    console.pump(.05);raw=bytes(console.raw[offset:]);cpu=cpu_samples(raw);heat=heat_samples(raw)
    if not cpu:raise RuntimeError('missing CPU governor snapshot')
    offset=len(console.raw);console.send('psciidle');console.wait(re.compile(rb'ELDEN-PSCI-IDLE: end'),offset,8)
    console.pump(.05);idle=idle_samples(bytes(console.raw[offset:]))
    if len(idle)!=8:raise RuntimeError('incomplete PSCI idle snapshot')
    return {'time_s':time.monotonic(),'cpu':cpu[-1],'idle':idle,'heat':heat[-1] if heat else {}}


def phase_delta(a,b,raw):
    elapsed=b['time_s']-a['time_s'];ca,cb=a['cpu'],b['cpu']
    if elapsed<=0:raise ValueError('nonmonotonic thermal phase')
    fields=('t1','t2','t3plus','sets','busy','err')
    d={k:cb[k]-ca[k] for k in fields if cb[k]>=ca[k]}
    if len(d)!=len(fields):raise ValueError('counter reset during phase')
    samples=cpu_samples(raw)+[ca,cb]
    out={'duration_s':round(elapsed,3),'counter_delta':d,
         'sampled_peak_c':{k:max(s[k+'_c'] for s in samples) for k in ('cpu0','cpu1','gpu')},
         'lifetime_peak_c':{k:cb[k+'_max_c'] for k in ('cpu0','cpu1','gpu')},
         'new_lifetime_peak_c':{k:cb[k+'_max_c'] for k in ('cpu0','cpu1','gpu') if cb[k+'_max_c']>ca[k+'_max_c']},
         'peak_mhz':{k:cb[k+'_peak_mhz'] for k in ('ncc0','ncc1')},'idle':{}}
    for c in a['idle'].keys() & b['idle'].keys():
        ia,ib=a['idle'][c],b['idle'][c]
        out['idle'][c]={k:ib[k]-ia[k] for k in ('wfi','c4','c4_ms','cl5','cl5_ms','ss3','ss3_ms','denied','err') if ib[k]>=ia[k]}
    out['c4_core_ms']=sum(v.get('c4_ms',0) for v in out['idle'].values())
    out['cl5_core_ms']=sum(v.get('cl5_ms',0) for v in out['idle'].values())
    out['c4_cl5_core_fraction']=round((out['c4_core_ms']+out['cl5_core_ms'])/(elapsed*1000*8),4)
    ha,hb=a.get('heat',{}),b.get('heat',{})
    out['heat_delta']={k:hb[k]-ha[k] for k in ('episodes','tier4','high_ms','urgent','slack','wakes') if k in ha and k in hb and hb[k]>=ha[k]}
    out['thermal_transitions']=transitions(raw)
    return out


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--out',type=Path,required=True)
    p.add_argument('--device',default='/dev/cu.usbmodemELDEN_XNU1');p.add_argument('--idle-seconds',type=float,default=30)
    p.add_argument('--cycles',type=int,default=12);p.add_argument('--rest',type=float,default=1.2)
    p.add_argument('--bilibili',action='store_true');p.add_argument('--bilibili-tap',nargs=2,type=int,default=(22240,31520))
    a=p.parse_args()
    if not 5<=a.idle_seconds<=300 or not 1<=a.cycles<=60 or not .3<=a.rest<=10 or any(not 0<=v<=32767 for v in a.bilibili_tap):
        p.error('invalid bounded workload settings')
    a.out.mkdir(parents=True,exist_ok=False);c=Console(a.device,a.out/'usb.log')
    result={'schema':1,'cycles':a.cycles,'rest_s':a.rest,'phases':{}}
    def phase(name,action):
        before=snapshot(c);offset=len(c.raw);action();after=snapshot(c)
        ph=phase_delta(before,after,bytes(c.raw[offset:]));result['phases'][name]=ph
        result['snapshots_'+name]={'before':before,'after':after}
        print(name,ph['counter_delta'],ph['sampled_peak_c'],ph['c4_cl5_core_fraction'],flush=True)
    def pairs(down,up):
        for _ in range(a.cycles):
            c.input(down);c.pump(a.rest);c.input(up);c.pump(a.rest)
    try:
        c.pump(.2);c.input('hid orient 0');c.pump(.8);c.input('hid key home');c.pump(2)
        phase('idle_home',lambda:c.pump(a.idle_seconds))
        phase('light_home_swipes',lambda:pairs('hid swipe 27000 17000 6200 17000 120','hid swipe 6200 17000 27000 17000 120'))
        if a.bilibili:
            c.input(f'hid tap {a.bilibili_tap[0]} {a.bilibili_tap[1]}');c.pump(8)
            phase('bilibili_warm_swipes',lambda:pairs(BILI_DOWN,BILI_UP))
        c.input('hid key home');c.pump(2);phase('recovery_idle',lambda:c.pump(a.idle_seconds))
    finally:
        try:c.input('hid key home');c.input('hid orient off')
        finally:c.close();(a.out/'report.json').write_text(json.dumps(result,indent=2)+'\n')
    lines=['# Elden thermal workload', '', 'Read-only snapshot deltas; t3plus counts rising transitions to tiers 3 or 4, not dwell time. Sampled temperatures can miss short spikes; lifetime peaks are since boot.', '', '| Phase | Duration s | Tier 1 | Tier 2 | Tier 3+ | High-tier ms | Frequency votes | C4/CL5 core residency | Sampled CPU0/CPU1/GPU peak °C |', '|---|---:|---:|---:|---:|---:|---:|---:|---|']
    for n,v in result['phases'].items():
        d=v['counter_delta'];t=v['sampled_peak_c'];lines.append(f"| {n} | {v['duration_s']:.1f} | {d['t1']} | {d['t2']} | {d['t3plus']} | {v['heat_delta'].get('high_ms','—')} | {d['sets']} | {100*v['c4_cl5_core_fraction']:.1f}% | {t['cpu0']:.1f}/{t['cpu1']:.1f}/{t['gpu']:.1f} |")
    (a.out/'REPORT.md').write_text('\n'.join(lines)+'\n')


if __name__=='__main__':main()

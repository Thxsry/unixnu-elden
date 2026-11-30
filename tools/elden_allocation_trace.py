#!/usr/bin/env python3
"""Join bounded native BO backing samples to opt-in Metal resource requests.

This is an offline diagnostic. Both clocks are uptime microseconds; join only
an enclosing bridge call on the *same* Mach thread (low 32 bits). A kernel BO
may be larger than the resource the caller requested (Turnip's size classes).
No match is not proof of an internal allocation: a finite sample allowance,
missing marker or a runtime worker can also leave the source unattributed.
"""
from __future__ import annotations

import argparse
import json
import re
from pathlib import Path


KERNEL = re.compile(r'ELDEN-A830-MEM-ALLOC: pid=(\d+) tid=(\d+) at_us=(\d+) '
                    r'bytes=(\d+) spans=(\d+) desc_us=(\d+) prep_us=(\d+) '
                    r'scan_us=(\d+) finish_us=(\d+) wc=([01])')
LEGACY = re.compile(r'ELDEN-A830-SLOW-MEM: alloc bytes=(\d+) spans=(\d+) '
                    r'desc_ms=(\d+) prep_ms=(\d+) rest_ms=(\d+)')
CLIENT = re.compile(r'ELDEN-GPU-CLIENT:\s*([^:\r\n]+):\s*AL ([HPSBCNTIhtf]) '
                    r'([0-9a-f]+) ([0-9a-f]+) ([0-9a-f]+) ([0-9a-f]+) '
                    r'([0-9a-f]+) ([0-9a-f]+) ([01])')
SHAPE = re.compile(r'ELDEN-GPU-CLIENT:\s*([^:\r\n]+):\s*AX '
                   + r' '.join([r'([0-9a-f]+)']*9))
KINDS = {
    'H': 'automatic_heap', 'P': 'placement_heap', 'S': 'other_heap',
    'B': 'buffer', 'C': 'buffer_copy', 'N': 'buffer_no_copy', 'T': 'texture',
    'I': 'iosurface_texture', 'h': 'heap_buffer', 't': 'heap_texture',
    'f': 'heap_texture_fallback',
}


def parse(raw: str) -> dict:
    kernels: dict[tuple[int, int, int, int], dict] = {}
    clients: dict[tuple[str, int, int, int], dict] = {}
    latest: dict[tuple[str, int], dict] = {}
    legacy = []
    for line in raw.splitlines():
        for m in KERNEL.finditer(line):
            keys = ('pid','tid','at_us','bytes','spans','desc_us','prep_us','scan_us','finish_us','wc')
            row = dict(zip(keys,map(int,m.groups())))
            row['end_us'] = row['at_us'] + sum(row[k] for k in keys[5:9])
            kernels[(row['pid'],row['tid'],row['at_us'],row['bytes'])] = row
        for m in LEGACY.finditer(line):
            legacy.append(dict(zip(('bytes','spans','desc_ms','prep_ms','rest_ms'),map(int,m.groups()))))
        for m in CLIENT.finditer(line):
            proc,kind,*fields=m.groups()
            ident,tid,start,took,bytes_,options,ok=(int(x,16) for x in fields)
            row={'proc':proc.strip(),'kind':KINDS[kind],'id':ident,'tid':tid,'start_us':start,
                 'duration_us':took,'end_us':start+took,'bytes':bytes_,'options':options,'ok':bool(ok),
                 'byte_meaning':'reported_texture_size' if kind in 'Ttf' else
                                'iosurface_backing_size' if kind=='I' else 'requested_bytes'}
            key=(row['proc'],ident,tid,start)
            # Repeated serial snapshots may print the same marker. Preserve a
            # shape already paired with it rather than treating it as another call.
            row=clients.setdefault(key,row)
            latest[(row['proc'],ident)]=row
        for m in SHAPE.finditer(line):
            proc,ident,*fields=m.groups()
            row=latest.get((proc.strip(),int(ident,16)))
            if row and row['kind'] in ('texture','heap_texture','heap_texture_fallback'):
                row['shape']=dict(zip(('type','format','width','height','depth','array_length','levels','samples'),
                                     (int(x,16) for x in fields)))
    events=[]
    for k in kernels.values():
        matches=[r for r in clients.values() if r['tid']==k['tid']
                 and r['start_us']<=k['at_us'] and k['end_us']<=r['end_us']]
        evt={'bo':k,'attribution':'matched' if len(matches)==1 else 'ambiguous' if matches else 'unmatched',
             'candidates':matches}
        if len(matches)==1:
            evt['resource']=matches[0]
            if matches[0]['byte_meaning']=='requested_bytes':
                evt['bo_minus_requested_bytes']=k['bytes']-matches[0]['bytes']
        events.append(evt)
    events.sort(key=lambda e:e['bo']['at_us'])
    counts={name:sum(e['attribution']==name for e in events) for name in ('matched','ambiguous','unmatched')}
    return {'kernel_samples':len(kernels),'client_samples':len(clients),'legacy_slow':legacy,
            'summary':counts,'events':events,
            'warning':None if kernels else 'No precise MEM-ALLOC events; legacy slow events do not identify the resource type.'}


def main() -> None:
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('usb_log',type=Path)
    p.add_argument('--out',type=Path,help='optional JSON output path (stdout otherwise)')
    a=p.parse_args()
    result=parse(a.usb_log.read_text(errors='replace'))
    text=json.dumps(result,indent=2)+'\n'
    if a.out:
        a.out.write_text(text)
    else:
        print(text,end='')


if __name__=='__main__':
    main()

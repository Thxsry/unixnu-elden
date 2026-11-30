#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Measure Elden panel-content cadence, input latency and presentation timing.

Capture a device over its USB console, or analyse saved scenario captures offline.
No screenshots, network requests, or persistent device writes are performed during
measurement. The panel's dual MISR signatures measure new *visible* pictures;
swap times are separate producer/scanout telemetry, not a substitute for them.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import re
import select
import sys
import time
from dataclasses import dataclass, replace
from pathlib import Path

PERIOD_US = 1_000_000 / 120
PANEL_LINES = 3400
READY = re.compile(rb'ELDEN-PANEL-FRAMES: ready startUs=(\d+)')
END = re.compile(rb'ELDEN-PANEL-FRAMES: end samples=(\d+)')
ROW = re.compile(rb'ELDEN-PANEL-FRAMES: seq=(\d+) atUs=(\d+) line=(\d+) crc=([0-9a-fA-F]{8})/([0-9a-fA-F]{8})')
SWAP = re.compile(rb'ELDEN-SWAP: n=(\d+) at=(\d+) gpu=(-?\d+) flip=(-?\d+) latch=(-?\d+)')
HID = re.compile(rb'hid-acceptedUs=(\d+)')
SWIPE120 = re.compile(rb'ELDEN INPUT swipe samples=(\d+) rate_hz=120 elapsed_us=(\d+) skipped=(\d+) first_us=(\d+) min_gap_us=(\d+) max_gap_us=(\d+)')
INPUT_DONE = re.compile(rb'ELDEN INPUT done rc=(-?\d+)')
ORIENT_ACK = re.compile(rb'ELDEN INPUT (?:queued|rejected)')


def percentile(values, fraction):
    """Nearest-rank percentile; None means there is no evidence."""
    if not values:
        return None
    return sorted(values)[max(0, math.ceil(len(values) * fraction) - 1)]


def interval_metrics(gaps, hz=120):
    gaps = list(gaps)
    if any(not math.isfinite(g) or g <= 0 for g in gaps):
        raise ValueError('intervals must be finite and positive')
    period = 1_000_000 / hz
    missed = sum(max(0, int(g / period + .5) - 1) for g in gaps)
    n = len(gaps)
    return {'intervals': n, 'p50_us': percentile(gaps, .5),
            'p95_us': percentile(gaps, .95), 'p99_us': percentile(gaps, .99),
            'max_us': max(gaps, default=None),
            'effective_hz': round(n * 1_000_000 / sum(gaps), 2) if n else None,
            'within_10_5ms': sum(g <= 10500 for g in gaps),
            'within_1_5_periods': sum(g <= 1.5 * period for g in gaps),
            'missed_refreshes': missed,
            'missed_fraction': missed / (n + missed) if n else None,
            'hitches_50ms': sum(g >= 50000 for g in gaps),
            'hitches_100ms': sum(g >= 100000 for g in gaps),
            'hitches_200ms': sum(g >= 200000 for g in gaps)}


def parse_swaps(raw: bytes):
    """Each stats request reprints old rows; duplicate ids are not new frames."""
    rows = {int(m[0]): tuple(map(int, m[1:])) for m in SWAP.findall(raw)}
    return sorted(rows.values(), key=lambda row: row[0])


def swipe_windows(raw: bytes, duration_us=650000):
    starts = sorted(set(map(int, HID.findall(raw))))
    return [(start, min(start + duration_us, starts[i + 1]) if i + 1 < len(starts) else start + duration_us)
            for i, start in enumerate(starts)]


def swap_metrics(raw: bytes, windows=None):
    rows = parse_swaps(raw)
    windows = windows if windows is not None else swipe_windows(raw)
    groups = [[r for r in rows if lo <= r[0] < hi] for lo, hi in windows] if windows else [rows]
    gaps = [b[0] - a[0] for group in groups for a, b in zip(group, group[1:]) if b[0] > a[0]]
    selected = [r for group in groups for r in group]
    result = interval_metrics(gaps)
    for i, name in enumerate(('gpu', 'flip', 'latch'), 1):
        times = [r[i] for r in selected if r[i] >= 0]
        result[name + '_p95_us'] = percentile(times, .95)
        result[name + '_max_us'] = max(times, default=None)
    result['swap_samples'] = len(selected)
    result['missing_windows'] = sum(len(group) < 3 for group in groups) if windows else 0
    return result


def motion_status(metrics, minimum=12):
    if metrics['intervals'] < minimum or metrics.get('missing_windows', 0):
        return 'INCONCLUSIVE'
    if (metrics['within_10_5ms'] / metrics['intervals'] < .9 or
            metrics['hitches_50ms'] or metrics['effective_hz'] < 100):
        return 'FAIL'
    return 'PASS'


def panel_metrics(raw: bytes, *, active_start_us=None, active_end_us=None, idle=False):
    ready, end = READY.search(raw), END.search(raw)
    if not ready or not end or end.start() < ready.end():
        raise ValueError('missing complete panel capture')
    rows = [(int(s), int(t), int(l), (a, b)) for s, t, l, a, b in ROW.findall(raw[ready.end():end.start()])]
    expected = int(end[1]); start = int(ready[1])
    if len(rows) != expected or len(rows) < 2:
        raise ValueError(f'panel capture incomplete: {len(rows)}/{expected} rows')
    # Estimate the hardware period from real sample times and sequence numbers.
    seq_gaps = [(b[0] - a[0]) & 0xffffffff for a, b in zip(rows, rows[1:])]
    if any(n <= 0 or n > 320 for n in seq_gaps) or any(b[1] <= a[1] for a, b in zip(rows, rows[1:])):
        raise ValueError('non-monotonic panel timestamps/sequence')
    observed = (rows[-1][1] - rows[0][1]) / sum(seq_gaps)
    # Report actual hardware sampling cadence separately; use requested 120Hz
    # for the missed-refresh budget even when the panel fell back to 60Hz.
    period = 1e6 / (60 if observed > 12500 else 120)
    edges = [t - l * period / PANEL_LINES for _, t, l, _ in rows]
    missing = sum(n - 1 for n in seq_gaps)
    coverage = (len(rows) - 1) / sum(seq_gaps)
    accepted = int(HID.search(raw)[1]) if HID.search(raw) else None
    lo = active_start_us if active_start_us is not None else (accepted if accepted is not None else start)
    hi = active_end_us if active_end_us is not None else start + 2_600_000
    # Do not split a motion sequence at a long gap: a stall in its interior
    # must remain visible. Idle before the first/after the last change is
    # reported separately; an empty or too-short motion can never pass.
    changes = [edges[i] for i in range(1, len(rows)) if seq_gaps[i-1] == 1 and rows[i][3] != rows[i-1][3] and lo <= edges[i] <= hi]
    gaps = [b-a for a,b in zip(changes, changes[1:]) if b > a]
    metrics = interval_metrics(gaps)
    metrics.update({'panel_samples': len(rows), 'panel_missing_samples': missing,
                    'panel_coverage': coverage, 'panel_hz': round(1e6 / observed, 2),
                    'changed_frames': len(changes), 'active_start_us': lo, 'active_end_us': hi,
                    'first_change_us': round(changes[0]-lo) if changes else None,
                    'last_change_us': round(changes[-1]-lo) if changes else None,
                    'motion_span_us': round(changes[-1]-changes[0]) if len(changes)>1 else 0})
    # Count visible A-B-A sequences only when all three samples are consecutive.
    metrics['transient_frames'] = sum(rows[i-1][3] == rows[i+1][3] != rows[i][3] and seq_gaps[i-1] == seq_gaps[i] == 1
                                      for i in range(1, len(rows)-1) if lo <= edges[i] <= hi)
    if coverage < .95 or edges[-1] - edges[0] < 2_350_000:
        status = 'INCONCLUSIVE'
    elif idle:
        status = 'INFO'
    else:
        status = motion_status(metrics)
    metrics['status'] = status
    if accepted is not None:
        # Fixed 333ms input window preserves a freeze at the beginning/end of
        # a drag even if the content never starts moving in that window.
        drag_end = accepted + 333333
        during = [t for t in changes if accepted <= t < drag_end]
        metrics['drag_changes'] = len(during)
        metrics['drag_first_change_us'] = round(during[0]-accepted) if during else None
        metrics['drag'] = interval_metrics(b-a for a,b in zip(during,during[1:]) if b>a)
    return metrics


@dataclass(frozen=True)
class Scenario:
    name: str
    command: str
    idle: bool = False
    setup: tuple[str, ...] = ()
    active_ms: int = 1300
    extra_commands: tuple[str, ...] = ()


SCENARIOS = (
    Scenario('idle-home', '', True, ('hid key home',), 2300),
    Scenario('home-page-next', 'hid swipe 27000 17000 6200 17000 120', active_ms=950),
    Scenario('home-page-prev', 'hid swipe 6200 17000 27000 17000 120', active_ms=950),
    Scenario('home-page-stress', 'hid swipe 27000 17000 6200 17000 120', active_ms=2300,
             extra_commands=('hid swipe 6200 17000 27000 17000 120',
                             'hid swipe 27000 17000 6200 17000 120',
                             'hid swipe 6200 17000 27000 17000 120')),
    Scenario('spotlight-open', 'hid swipe 16000 9000 16000 20000 120'),
    Scenario('spotlight-close', 'hid key home'),
    Scenario('notification-open', 'hid swipe 9000 60 9000 22000 120'),
    Scenario('notification-close', 'hid swipe 16000 32700 16000 12000 120'),
    Scenario('control-center-open', 'hid swipe 31700 90 31400 14500 120'),
    Scenario('control-center-close', 'hid key home'),
    Scenario('rotate-landscape', 'hid orient 3', setup=('hid key home', 'hid orient 0')),
    Scenario('rotate-portrait', 'hid orient 0'),
    Scenario('rotate-opposite-landscape', 'hid orient 1'),
    Scenario('rotate-opposite-portrait', 'hid orient 2'),
    Scenario('rotate-return', 'hid orient 0'),
)
SETTINGS = (
    Scenario('settings-open', 'hid tap 5400 2800', setup=('hid key home', 'hid orient 0')),
    Scenario('settings-scroll-down', 'hid swipe 6000 26000 6000 9000 120'),
    Scenario('settings-scroll-up', 'hid swipe 6000 9000 6000 26000 120'),
    Scenario('settings-scroll-stress', 'hid swipe 6000 26000 6000 9000 120', active_ms=2300,
             extra_commands=('hid swipe 6000 9000 6000 26000 120',
                             'hid swipe 6000 26000 6000 9000 120',
                             'hid swipe 6000 9000 6000 26000 120')),
    Scenario('settings-rotate-landscape', 'hid orient 3'),
    Scenario('settings-rotate-portrait', 'hid orient 0'),
    Scenario('settings-close', 'hid key home'),
)

WALLPAPER = (
    Scenario('wallpaper-lock-idle', '', True,
             ('hid key home', 'hid orient 0', 'hid key power', 'hid key power'), 2300),
    Scenario('wallpaper-rotate-landscape', 'hid orient 3', active_ms=1800),
    Scenario('wallpaper-rotate-portrait', 'hid orient 0', active_ms=1800),
    Scenario('wallpaper-unlock', 'hid key home', active_ms=1800),
)

GALLERY = (
    Scenario('wallpaper-gallery-open', 'hid hold 16000 20000 750',
             setup=('hid key home', 'hid orient 0', 'hid key power', 'hid key power'), active_ms=2200),
    # Select only the already-active, centered card; Home alone may be ignored
    # by the native gallery. Never swipe to or add a different wallpaper.
    Scenario('wallpaper-gallery-close', 'hid tap 16300 17000', active_ms=1800),
)

# Bilibili iPad feed: gestures stay inside the grid, away from the nav bar,
# status bar and edge gestures. Both single gestures and continued scrolling
# are retained; returning through the same cards reduces network/cache bias.
BILI_DOWN = 'hid swipe 17000 27800 17000 7400 120'
BILI_UP = 'hid swipe 17000 7400 17000 27800 120'
BILIBILI = (
    Scenario('bilibili-scroll-down', BILI_DOWN, active_ms=1300),
    Scenario('bilibili-scroll-up', BILI_UP, active_ms=1300),
    Scenario('bilibili-scroll-stress', BILI_DOWN, active_ms=2300,
             extra_commands=(BILI_UP, BILI_DOWN, BILI_UP)),
    Scenario('bilibili-scroll-forward', BILI_DOWN, active_ms=2300,
             extra_commands=(BILI_DOWN, BILI_DOWN, BILI_DOWN)),
    Scenario('bilibili-scroll-back', BILI_UP, active_ms=2300,
             extra_commands=(BILI_UP, BILI_UP, BILI_UP)),
)


def all_scenarios():
    return SCENARIOS + SETTINGS + WALLPAPER + GALLERY + BILIBILI


class Console:
    """One reader/writer, raw port, bounded reads, exclusive advisory lock."""
    def __init__(self, dev, log):
        import fcntl
        import termios
        import tty
        import struct
        self.fd = os.open(dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self.log = log.open('ab', buffering=0)
        self.raw = bytearray()
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.termios = termios.tcgetattr(self.fd)
            tty.setraw(self.fd)
            fcntl.ioctl(self.fd, termios.TIOCMBIS, struct.pack('i', termios.TIOCM_DTR))
        except BaseException:
            self.log.close(); os.close(self.fd); raise

    def close(self):
        import termios
        try:
            termios.tcsetattr(self.fd, termios.TCSANOW, self.termios)
        except OSError:
            pass
        os.close(self.fd); self.log.close()

    def pump(self, seconds):
        end = time.monotonic() + seconds
        while (left := end-time.monotonic()) > 0:
            if select.select([self.fd], [], [], min(left, .1))[0]:
                try:
                    data = os.read(self.fd, 65536)
                except BlockingIOError:
                    continue
                if not data:
                    raise OSError('console disconnected')
                self.raw.extend(data); self.log.write(data)

    def send(self, command):
        payload = (command+'\n').encode('ascii')
        deadline = time.monotonic()+2
        while payload:
            if time.monotonic() >= deadline:
                raise TimeoutError(f'write timed out: {command}')
            if select.select([], [self.fd], [], .1)[1]:
                payload = payload[os.write(self.fd, payload):]

    def wait(self, pattern, offset, timeout):
        deadline = time.monotonic()+timeout
        while time.monotonic() < deadline:
            match = pattern.search(self.raw, offset)
            if match:
                return match
            self.pump(.05)
        raise TimeoutError(f'console marker not received: {pattern.pattern!r}')

    def input(self, cmd):
        offset = len(self.raw); self.send(cmd)
        if cmd.startswith('hid orient '):
            result = self.wait(ORIENT_ACK, offset, 4)
            if b'rejected' in result[0]:
                raise RuntimeError(f'{cmd}: rejected')
            self.pump(.15)
        else:
            result = self.wait(INPUT_DONE, offset, 4)
            if int(result[1]) != 0:
                raise RuntimeError(f'{cmd}: rc={result[1].decode()}')

    def stats(self):
        offset = len(self.raw); self.send('present-stats')
        self.wait(re.compile(rb'ELDEN-PRESENT: end'), offset, 20)
        self.pump(.1)
        return bytes(self.raw[offset:])


def scenario_metrics(raw, scenario):
    start = int(READY.search(raw)[1]) if READY.search(raw) else 0
    accepted = int(HID.search(raw)[1]) if HID.search(raw) else start + 150000
    # A fixed scenario-specific post-input window is used in every A/B run.
    # Full-capture metrics remain available for visible idle redraws and tails.
    result = panel_metrics(raw, active_start_us=accepted,
                           active_end_us=min(start + 2600000, accepted + scenario.active_ms*1000), idle=scenario.idle)
    result['full_capture'] = panel_metrics(raw, active_start_us=accepted, idle=scenario.idle)
    if result['changed_frames'] == 0 and not scenario.idle:
        result['status'] = 'INCONCLUSIVE'
    # The touch driver reports actual delivered 120 Hz points, including
    # scheduler-skipped points. Do not mistake an input-generation stall for
    # a renderer-only problem. Use each real drag window, not just the first.
    swipes=[]
    for n, elapsed, skipped, first, min_gap, max_gap in SWIPE120.findall(raw):
        n,elapsed,skipped,first,min_gap,max_gap=map(int,(n,elapsed,skipped,first,min_gap,max_gap))
        if not start <= first < start + 2600000:
            continue
        drag = panel_metrics(raw, active_start_us=first, active_end_us=min(first+333333,start+2600000))
        swipes.append({'samples':n,'elapsed_us':elapsed,'skipped':skipped,'first_us':first,
                       'min_gap_us':min_gap,'max_gap_us':max_gap,
                       'visible_changes':drag['changed_frames'],'visible_intervals':drag['intervals'],
                       'visible_smooth':drag['within_10_5ms'],'visible_max_us':drag['max_us']})
    if swipes:
        result['input_swipes']=swipes
        result['input_skipped']=sum(s['skipped'] for s in swipes)
        result['input_max_gap_us']=max(s['max_gap_us'] for s in swipes)
    return result


COUNTERS = {
    'ELDEN-A830-PRIO:': ('hi', 'lo', 'yield', 'cap', 'pace', 'bypass'),
    'ELDEN-A830-PERF:': ('submits', 'retired', 'waits', 'wait-timeouts', 'late-wakeups', 'faults', 'smmu', 'gmu', 'recoveries', 'vote-failures'),
    'ELDEN-DIRECT:': ('flips', 'fence-waits', 'fence-over-8ms', 'map-failures'),
    'ELDEN-DFLIP-2:': ('latch-overdue', 'replays', 'flush-busy', 'quarantined', 'slot-waits'),
    'ELDEN-A830-MEM-PHASE:': ('n','desc-us','prep-us','scan-us','finish-us'),
    'ELDEN-A830-POOL:': ('pooled','fallback','dyn','dyn-spans','imp-spans'),
}

def stats_snapshot(raw):
    out = {}
    for prefix, keys in COUNTERS.items():
        lines = [line for line in raw.decode(errors='replace').splitlines() if line.startswith(prefix)]
        if lines:
            kv = dict(re.findall(r'([\w-]+)=(\d+)(?=\s|$)', lines[-1]))
            out.update({f'{prefix[6:-1]}.{k}': int(kv[k]) for k in keys if k in kv})
    return out

def health_failures(delta):
    names = {'faults', 'smmu', 'gmu', 'recoveries', 'wait-timeouts', 'vote-failures',
             'map-failures', 'latch-overdue', 'replays', 'quarantined'}
    return {k:v for k,v in delta.items() if k.rsplit('.',1)[-1] in names and v>0}

def stats_delta(before, after):
    return {k: after[k]-before[k] for k in before.keys() & after.keys() if after[k] >= before[k]}

def run_capture(console, scenario, out, with_stats):
    for cmd in scenario.setup:
        console.input(cmd); console.pump(.8)
    offset = len(console.raw)
    console.send('panel-frames')
    ready = console.wait(re.compile(rb'ELDEN-PANEL-FRAMES: (?:ready startUs=\d+|refused[^\r\n]*)'), offset, 5)
    if b'refused' in ready[0]:
        raise RuntimeError(ready[0].decode(errors='replace'))
    start = int(READY.search(ready[0])[1])
    console.pump(.15)
    if scenario.command:
        console.input(scenario.command)
    for cmd in scenario.extra_commands:
        console.pump(.10); console.input(cmd)
    console.wait(END, offset, 8)
    console.pump(.1)
    raw = bytes(console.raw[offset:])
    out.write_bytes(raw)
    result = scenario_metrics(raw, scenario)
    if with_stats:
        stats = console.stats()
        raw += stats
        result['swap'] = swap_metrics(stats, [(result['active_start_us'], result['active_end_us'])])
        result['counters'] = stats_snapshot(stats)
    out.write_bytes(raw)
    return result


def write_report(out, results):
    (out/'report.json').write_text(json.dumps({'schema': 1, 'target_hz': 120, 'scenarios': results}, indent=2)+'\n')
    rows = ['# Elden fluidity run', '', '| Scenario | Status | Panel Hz | New pictures | ≤10.5 ms | P95 ms | P99 ms | Max ms | ≥50ms | Missing samples | First change ms | Drag ≤10.5 ms | Health failures |',
            '|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|']
    for name, r in results.items():
        if 'error' in r:
            rows.append(f'| {name} | ERROR | — | — | — | — | — | — | — | — | — | — | — |'); continue
        pct = f"{100*r['within_10_5ms']/r['intervals']:.1f}%" if r['intervals'] else '—'
        ms = lambda k: f'{r[k]/1000:.2f}' if r[k] is not None else '—'
        drag=r.get('drag', {})
        drag_pct=f"{100*drag['within_10_5ms']/drag['intervals']:.1f}%" if drag.get('intervals') else '—'
        health=', '.join(r.get('health_failures', {})) or ('none' if r.get('counter_delta') else '—')
        rows.append(f"| {name} | {r['status']} | {r['panel_hz']} | {r['changed_frames']} | {pct} | {ms('p95_us')} | {ms('p99_us')} | {ms('max_us')} | {r['hitches_50ms']} | {r['panel_missing_samples']} | {ms('first_change_us')} | {drag_pct} | {health} |")
    if any(r.get('input_swipes') for r in results.values()):
        rows.extend(['','## Delivered touch, GPU fence, and memory work', '',
                     '| Scenario | Swipes | All drag ≤10.5 ms | Skipped touch samples | Max touch gap ms | Validation→fence P95 ms | Dynamic BOs | Prepare delta ms |',
                     '|---|---:|---:|---:|---:|---:|---:|---:|'])
        for name,r in results.items():
            swipes=r.get('input_swipes',[])
            if not swipes:continue
            n=sum(s['visible_intervals'] for s in swipes); smooth=sum(s['visible_smooth'] for s in swipes)
            pct=f'{100*smooth/n:.1f}%' if n else '—'
            d=r.get('counter_delta',{}); gpu=r.get('swap',{}).get('gpu_p95_us'); prep=d.get('A830-MEM-PHASE.prep-us')
            rows.append(f"| {name} | {len(swipes)} | {pct} | {r['input_skipped']} | {r['input_max_gap_us']/1000:.2f} | "
                        + (f'{gpu/1000:.2f}' if gpu is not None else '—') + f" | {d.get('A830-MEM-PHASE.n','—')} | "
                        + (f'{prep/1000:.2f}' if prep is not None else '—')+' |')
    (out/'REPORT.md').write_text('\n'.join(rows)+'\n')


def aggregate_cases(cases):
    selected=[r for r in cases if r.get('intervals') and r.get('status') not in ('INFO','INCONCLUSIVE','ERROR')]
    n=sum(r['intervals'] for r in selected)
    smooth=sum(r['within_10_5ms'] for r in selected)
    return {'cases':len(selected),'intervals':n,'smooth_pct':round(100*smooth/n,2) if n else None,
            'hitches_50ms':sum(r['hitches_50ms'] for r in selected),
            'hitches_100ms':sum(r['hitches_100ms'] for r in selected),
            'missed_refreshes':sum(r['missed_refreshes'] for r in selected)}


def compare_reports(out, baseline, results):
    def normalized(d):
        return {k.removeprefix('scenario-'): v for k,v in d.items()}
    baseline, results = normalized(baseline), normalized(results)
    comparisons = {}
    lines = ['# A/B fluidity comparison', '', '| Scenario | Baseline ≤10.5ms | Candidate ≤10.5ms | Δ pp | Baseline P99 ms | Candidate P99 ms | Baseline ≥50ms | Candidate ≥50ms |', '|---|---:|---:|---:|---:|---:|---:|---:|']
    for name in sorted(baseline.keys() & results.keys()):
        a,b = baseline[name],results[name]
        if not a.get('intervals') or not b.get('intervals') or any(r.get('status') in ('INCONCLUSIVE','INFO','ERROR') for r in (a,b)):
            continue
        ap,bp = (100*r['within_10_5ms']/r['intervals'] for r in (a,b))
        comparisons[name] = {'smooth_delta_pp': round(bp-ap, 2), 'p99_delta_us': b['p99_us']-a['p99_us'], 'hitches_50ms_delta':b['hitches_50ms']-a['hitches_50ms']}
        lines.append(f"| {name} | {ap:.1f}% | {bp:.1f}% | {bp-ap:+.1f} | {a['p99_us']/1000:.2f} | {b['p99_us']/1000:.2f} | {a['hitches_50ms']} | {b['hitches_50ms']} |")
    summary={}
    lines.extend(['','## Weighted interval results','', '| Group | Paired cases | Baseline smooth | Candidate smooth | Baseline >=50ms | Candidate >=50ms |','|---|---:|---:|---:|---:|---:|'])
    for label,names in [('Non-rotation',[n for n in comparisons if 'rotate' not in n and not n.startswith('bilibili-')]),
                        ('Rotation',[n for n in comparisons if 'rotate' in n]),
                        ('Bilibili',[n for n in comparisons if n.startswith('bilibili-')])]:
        a=aggregate_cases([baseline[n] for n in names]); b=aggregate_cases([results[n] for n in names])
        summary[label]={'baseline':a,'candidate':b}
        lines.append(f"| {label} | {len(names)} | {a['smooth_pct']}% | {b['smooth_pct']}% | {a['hitches_50ms']} | {b['hitches_50ms']} |")
    excluded=sorted((baseline.keys() | results.keys()) - comparisons.keys())
    if excluded: lines.extend(['','Not compared (idle, incomplete, or unmatched): '+', '.join(excluded)])
    (out/'comparison.json').write_text(json.dumps({'pairs':comparisons,'summary':summary,'not_compared':excluded},indent=2)+'\n')
    (out/'COMPARISON.md').write_text('\n'.join(lines)+'\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--device', default='/dev/cu.usbmodemELDEN_XNU1')
    parser.add_argument('--repeat', type=int, default=1)
    parser.add_argument('--only', help='comma-separated scenario names')
    parser.add_argument('--gallery', action='store_true', help='read-only lock-screen gallery long-press test (requires hold-capable test kernel)')
    parser.add_argument('--wallpaper', action='store_true', help='include stock lock-screen/HEIC wallpaper rotation and wake tests')
    parser.add_argument('--settings', action='store_true', help='include Settings tests; verify Settings icon on first page')
    parser.add_argument('--settings-tap', nargs=2, type=int, default=(5400, 2800), metavar=('X','Y'), help='Settings icon coordinate in portrait 0..32767')
    parser.add_argument('--bilibili', action='store_true', help='include Bilibili recommendation feed scrolling (installed app, verify actual feed)')
    parser.add_argument('--bilibili-tap', nargs=2, type=int, default=(22240,31520), metavar=('X','Y'), help='Bilibili dock icon coordinate in portrait 0..32767')
    parser.add_argument('--bilibili-settle',type=float,default=8.0,help='seconds to allow feed thumbnails to load after launch (default 8)')
    parser.add_argument('--no-stats', action='store_true')
    parser.add_argument('--compare-baseline', type=Path, help='baseline report.json for A/B comparison')
    parser.add_argument('--analyse', type=Path, help='offline directory containing scenario .log captures')
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error('--repeat must be positive')
    args.out.mkdir(parents=True, exist_ok=False)
    results = {}
    if args.analyse:
        for log in sorted(args.analyse.glob('scenario-*.log')):
            try:
                raw = log.read_bytes()
                name = re.sub(r'-\d+$', '', log.stem.removeprefix('scenario-'))
                scenario = next((s for s in all_scenarios() if s.name == name), Scenario(name, ''))
                result = scenario_metrics(raw, scenario)
                result['swap'] = swap_metrics(raw, [(result['active_start_us'], result['active_end_us'])])
                result['counters'] = stats_snapshot(raw)
                results[log.stem.removeprefix('scenario-')] = result
            except ValueError as exc:
                results[log.stem.removeprefix('scenario-')] = {'status': 'ERROR', 'error': str(exc)}
        if not results:
            parser.error('no scenario logs found')
    else:
        if any(not 0 <= v <= 32767 for v in args.settings_tap):
            parser.error('--settings-tap coordinates must be 0..32767')
        if any(not 0 <= v <= 32767 for v in args.bilibili_tap):
            parser.error('--bilibili-tap coordinates must be 0..32767')
        if not math.isfinite(args.bilibili_settle) or not 0 <= args.bilibili_settle <= 60:
            parser.error('--bilibili-settle must be 0..60 seconds')
        settings = tuple(replace(s, command=f'hid tap {args.settings_tap[0]} {args.settings_tap[1]}') if s.name=='settings-open' else s for s in SETTINGS)
        chosen = SCENARIOS + (settings if args.settings else ()) + (WALLPAPER if args.wallpaper else ()) + (GALLERY if args.gallery else ()) + (BILIBILI if args.bilibili else ())
        if args.only:
            names = set(args.only.split(',')); chosen = tuple(s for s in chosen if s.name in names)
            if names != {s.name for s in chosen}:
                parser.error('unknown/disabled scenario')
        console = Console(args.device, args.out/'usb.log')
        try:
            console.pump(.5)
            console.input('hid orient 0'); console.input('hid key home'); console.pump(1)
            previous = {}
            if not args.no_stats:
                previous = stats_snapshot(console.stats())
            disconnected = False
            for i in range(args.repeat):
                bili_prepared = False
                for s in chosen:
                    name = f'{s.name}-{i+1}'
                    print(f'[{name}]', flush=True)
                    try:
                        if s.name.startswith('bilibili-') and not bili_prepared:
                            console.input('hid key home'); console.pump(.8)
                            console.input('hid orient 0'); console.pump(.8)
                            console.input(f'hid tap {args.bilibili_tap[0]} {args.bilibili_tap[1]}')
                            console.pump(args.bilibili_settle)
                            if not args.no_stats:
                                previous = stats_snapshot(console.stats())
                            bili_prepared = True
                        result = run_capture(console, s, args.out/f'scenario-{name}.log', not args.no_stats)
                    except (RuntimeError, TimeoutError, ValueError, OSError) as exc:
                        result = {'status': 'ERROR', 'error': str(exc)}
                        disconnected = isinstance(exc, OSError) and not isinstance(exc, TimeoutError)
                    if 'counters' in result:
                        result['counter_delta'] = stats_delta(previous, result['counters'])
                        result['health_failures'] = health_failures(result['counter_delta'])
                        if result['health_failures']:
                            result['status'] = 'FAIL'
                        previous = result['counters']
                    results[name] = result
                    print(json.dumps(result), flush=True)
                    write_report(args.out, results)
                    if disconnected:
                        break
                    console.pump(.6)
                if disconnected:
                    break
        except (RuntimeError, TimeoutError, OSError) as exc:
            results['transport']={'status':'ERROR','error':str(exc)}
        finally:
            try:
                console.input('hid orient off'); console.input('hid key home')
            except (RuntimeError, TimeoutError, OSError) as exc:
                results['cleanup']={'status':'ERROR','error':str(exc)}
                print(f'console cleanup: {exc}', file=sys.stderr)
            finally:
                console.close()
    write_report(args.out, results)
    if args.compare_baseline:
        baseline = json.loads(args.compare_baseline.read_text())['scenarios']
        compare_reports(args.out, baseline, results)
    return 0 if results and all(r['status'] in ('PASS', 'INFO') for r in results.values()) else 1


if __name__ == '__main__':
    raise SystemExit(main())

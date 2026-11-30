#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only IRQ latency evidence: live endpoint snapshots or offline panic analysis.

Panic caller chains use the exact built fileset's embedded kernel UUID and
__TEXT_EXEC symbol table. A mismatched image is never used to name functions.
Live irqstat snapshots do not contain a boot UUID; symbol names in those
snapshots are deliberately marked unverified unless the log contains a panic
from that same boot. The profiler does not change timeout or power settings.
"""
from __future__ import annotations

import argparse
import bisect
import json
import mmap
import re
import struct
import uuid
from dataclasses import dataclass
from pathlib import Path


PANIC = re.compile(rb'panic\(cpu (\d+) caller 0x[0-9a-f]+\): Interrupts held disabled timed out: (\d+) us >= (\d+) us \(start: (\d+), end: (\d+)\)')
PANIC_TASK = re.compile(rb'Panicked task 0x[0-9a-f]+: (\d+) pages, (\d+) threads: pid (\d+): ([^\r\n]+)')
PANIC_TID = re.compile(rb'Panicked thread:[^\r\n]*tid: (\d+)')
PANIC_STATS = re.compile(rb'ELDEN PANIC IRQSTAT putc_skip=(\d+) spikes=(\d+)')
CPU = re.compile(rb'\bcpu=(\d+) off_max=(\d+) us \((0x[0-9a-f]+)/(0x[0-9a-f]+)/(0x[0-9a-f]+)\)(?: h=([\d/]+) \|)? irq_max=(\d+) us \((0x[0-9a-f]+)(?:/(0x[0-9a-f]+))?\)(?: h=([\d/]+))?')
SPIKE = re.compile(rb'\bspike\[(\d+)\] cpu=(\d+) dur=(\d+) us flg=0x([0-9a-f]+) tid=(\d+)(?: t=(\d+) ms)? pc=(0x[0-9a-f]+)/(0x[0-9a-f]+)/(0x[0-9a-f]+)')
SNAPSHOT = re.compile(rb'ELDEN-IRQSTAT: timeout=(\d+) ticks \((\d+) us\) putc_irqoff_skip=(\d+) spikes_total=(\d+)')
UUID = re.compile(rb'(?m)^Kernel UUID: ([0-9A-Fa-f-]+)')
BASE = re.compile(rb'Kernel text exec base:\s*(0x[0-9a-f]+)')
LR = re.compile(rb'\blr: (0x[0-9a-f]+)\s+fp:')
PANEL = re.compile(rb'ELDEN-PANEL-FRAMES: ready startUs=(\d+)')
HID = re.compile(rb'ELDEN-PRESENT: hid-acceptedUs=(\d+)')
PRESENT = re.compile(rb'ELDEN-PRESENT: sample [^\r\n]*nowUs=(\d+)')
ROW = re.compile(rb'ELDEN-METAL-ROW: (\d+) ([^\r\n]+)')


@dataclass
class KernelSymbols:
    identity: str
    text_base: int
    text_ranges: dict[int, tuple[int, int]]
    symbols: list[tuple[int, str, int]]

    def name(self, runtime_pc: int, runtime_base: int | None = None) -> str | None:
        pc = runtime_pc - ((runtime_base if runtime_base is not None else self.text_base) - self.text_base)
        if not any(lo <= pc < hi for lo, hi in self.text_ranges.values()):
            return None
        idx = bisect.bisect_right(self.symbols, (pc, chr(0x10ffff), 255)) - 1
        if idx < 0:
            return None
        address, name, section = self.symbols[idx]
        lo, hi = self.text_ranges[section]
        return f'{name}+0x{pc-address:x}' if lo <= pc < hi else None


def load_kernel_symbols(path: Path) -> KernelSymbols:
    """Parse little-endian 64-bit Mach-O, including the com.apple.kernel entry.

    LLVM nm on the outer MH_FILESET can abort. The retained symbol-table file
    has an embedded kernel LC_SYMTAB whose offsets are absolute file offsets.
    Extract only section symbols within __TEXT_EXEC, without disassembling.
    """
    with path.open('rb') as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as data:
        def require(offset, size):
            if offset < 0 or size < 0 or offset > len(data) - size:
                raise ValueError('Mach-O record outside file')

        def commands(base):
            require(base, 32)
            magic, _, _, _, ncmds, size, _, _ = struct.unpack_from('<IiiIIIII', data, base)
            if magic != 0xfeedfacf:
                raise ValueError('expected little-endian 64-bit Mach-O')
            pos, end = base + 32, base + 32 + size
            require(pos, size)
            for _ in range(ncmds):
                if pos > end - 8:
                    raise ValueError('truncated load-command table')
                cmd, length = struct.unpack_from('<II', data, pos)
                if length < 8 or pos > end - length:
                    raise ValueError('invalid load-command size')
                yield cmd, pos, length
                pos += length

        base = 0
        for cmd, off, length in commands(0):
            if cmd == 0x80000035:  # LC_FILESET_ENTRY
                if length < 32:
                    raise ValueError('short fileset entry')
                _, fileoff, stroff, _ = struct.unpack_from('<QQII', data, off + 8)
                if stroff >= length:
                    raise ValueError('invalid fileset entry name')
                name = data[off + stroff:off + length].split(b'\0', 1)[0]
                if name == b'com.apple.kernel':
                    base = fileoff
                    break
        identity, text_base, symtab = None, None, None
        sections = {}
        index = 0
        for cmd, off, length in commands(base):
            if cmd == 0x1b and length >= 24:  # LC_UUID
                identity = str(uuid.UUID(bytes=data[off + 8:off + 24])).upper()
            elif cmd == 0x19 and length >= 72:  # LC_SEGMENT_64
                seg = data[off + 8:off + 24].split(b'\0', 1)[0]
                nsects = struct.unpack_from('<I', data, off + 64)[0]
                if nsects > (length - 72) // 80:
                    raise ValueError('invalid section count')
                if seg == b'__TEXT_EXEC':
                    text_base = struct.unpack_from('<Q', data, off + 24)[0]
                for i in range(nsects):
                    index += 1
                    if seg == b'__TEXT_EXEC':
                        addr, size = struct.unpack_from('<QQ', data, off + 72 + i * 80 + 32)
                        sections[index] = (addr, addr + size)
            elif cmd == 2 and length >= 24:  # LC_SYMTAB
                symtab = struct.unpack_from('<IIII', data, off + 8)
        if not identity or text_base is None or not sections or symtab is None:
            raise ValueError('missing kernel UUID, text or symbol table')
        symoff, count, stroff, strsize = symtab
        require(symoff, count * 16)
        require(stroff, strsize)
        syms = []
        for i in range(count):
            nameoff, typ, sect, _, addr = struct.unpack_from('<IBBHQ', data, symoff + i * 16)
            if typ & 0xe0 or typ & 0x0e != 0x0e or sect not in sections or nameoff >= strsize:
                continue
            lo, hi = sections[sect]
            if not lo <= addr < hi:
                continue
            end = data.find(b'\0', stroff + nameoff, stroff + strsize)
            if end >= 0:
                name = data[stroff + nameoff:end].decode(errors='replace')
                if name:
                    syms.append((addr, name, sect))
        if not syms:
            raise ValueError('no kernel executable section symbols')
        return KernelSymbols(identity, text_base, sections, sorted(syms))


def _cpu_rows(raw):
    rows = []
    for m in CPU.finditer(raw):
        def hist(i):
            return list(map(int, m[i].split(b'/'))) if m[i] else None
        rows.append({'cpu': int(m[1]), 'off_max_us': int(m[2]), 'off_pcs': [int(v, 16) for v in m.group(3, 4, 5)],
                     'off_hist': hist(6), 'irq_max_us': int(m[7]), 'irq_pcs': [int(v, 16) for v in m.group(8, 9) if v],
                     'irq_hist': hist(10)})
    return rows


def _spikes(raw):
    return [{'index': int(m[1]), 'cpu': int(m[2]), 'duration_us': int(m[3]), 'flags': int(m[4], 16),
             'tid': int(m[5]), 'at_ms': int(m[6]) if m[6] else None, 'pcs': [int(v, 16) for v in m.group(7, 8, 9)]}
            for m in SPIKE.finditer(raw)]


def snapshots(raw):
    out = []
    for m in SNAPSHOT.finditer(raw):
        end = raw.find(b'ELDEN-IRQSTAT: end', m.end())
        following = SNAPSHOT.search(raw, m.end())
        if following and (end < 0 or following.start() < end):
            end = -1  # do not mistake a later snapshot's terminator for ours
        block = raw[m.end():end if end >= 0 else (following.start() if following else len(raw))]
        rows = _cpu_rows(block)
        complete = end >= 0 and len(rows) == 8 and set(r['cpu'] for r in rows) == set(range(8))
        out.append({'complete': complete, 'timeout_ticks': int(m[1]), 'timeout_us': int(m[2]), 'putc_skip': int(m[3]),
                    'spikes_total': int(m[4]), 'cpus': rows, 'spikes': _spikes(block)})
    return out


def snapshot_delta(before, after):
    if (not before['complete'] or not after['complete'] or before['timeout_ticks'] != after['timeout_ticks'] or
            before['spikes_total'] > after['spikes_total']):
        return {'valid': False, 'reason': 'incomplete, changed timeout, or reset counters'}
    cpus = []
    arows = {r['cpu']: r for r in before['cpus']}
    for b in after['cpus']:
        a = arows[b['cpu']]
        row = {'cpu': b['cpu'], 'off_max_lifetime_us': b['off_max_us'], 'irq_max_lifetime_us': b['irq_max_us']}
        for prefix in ('off', 'irq'):
            x, y = a[prefix+'_hist'], b[prefix+'_hist']
            if x is None or y is None or len(x) != 6 or len(y) != 6 or any(old > new for old, new in zip(x, y)):
                return {'valid': False, 'reason': 'missing or reset histogram counter'}
            row[prefix+'_hist_delta'] = [new-old for old, new in zip(x, y)]
            row[prefix+'_ge400'] = sum(row[prefix+'_hist_delta'][3:])
        cpus.append(row)
    count = after['spikes_total'] - before['spikes_total']
    recent = [r for r in after['spikes'] if r['index'] >= before['spikes_total']]
    return {'valid': True, 'timeout_us': after['timeout_us'], 'spikes_ge300': count, 'cpus': cpus,
            'off_ge400': sum(r['off_ge400'] for r in cpus), 'irq_ge400': sum(r['irq_ge400'] for r in cpus),
            'spikes': recent, 'spikes_missing_from_ring': max(0, count-len(recent))}


def panics(raw):
    out = []
    for opened in re.finditer(rb'ELDEN PANIC BEGIN', raw):
        end = raw.find(b'ELDEN PANIC END', opened.end())
        block = raw[opened.end():end if end >= 0 else len(raw)]
        m, task, tid, stats = PANIC.search(block), PANIC_TASK.search(block), PANIC_TID.search(block), PANIC_STATS.search(block)
        identity, base = UUID.search(block), BASE.search(block)
        row = {'complete': end >= 0, 'kernel_uuid': identity[1].decode().upper() if identity else None,
               'runtime_text_base': int(base[1], 16) if base else None,
               'cpus': _cpu_rows(block), 'spikes': _spikes(block),
               'spikes_total': int(stats[2]) if stats else None, 'putc_skip': int(stats[1]) if stats else None,
               'backtrace': [int(x, 16) for x in LR.findall(block[tid.end():])] if tid else []}
        if m:
            cpu, duration, timeout, start, tick_end = map(int, m.groups())
            panic_us = tick_end / 19.2  # SM8750 architectural timer, 19.2 MHz
            prior = raw[:opened.start()]
            ready = [int(a) for a in PANEL.findall(prior) if int(a) <= panic_us]
            inputs = [int(a) for a in HID.findall(prior) if int(a) <= panic_us]
            row.update(cpu=cpu, duration_us=duration, timeout_us=timeout, tick_start=start, tick_end=tick_end,
                       at_us=round(panic_us), last_panel_ready_us=ready[-1] if ready else None,
                       last_hid_us=inputs[-1] if inputs else None)
        if task:
            row['task'] = task[4].decode(errors='replace')
            row['threads'] = int(task[2])
        if tid:
            row['tid'] = int(tid[1])
        out.append(row)
    return out


def table_marker_estimate(raw):
    """Observed consecutive table diffs only; missed generations undercount.

    A new/changed row is sent as one start + ceil(chars/2) markers, a cleared
    row as one start. This is not measured IPC latency or exact marker timing.
    """
    previous = None
    result = []
    for block in raw.split(b'ELDEN-PRESENT: end')[:-1]:
        stamp = PRESENT.search(block)
        if not stamp:
            continue
        rows = {int(m[1]): m[2][:91] for m in ROW.finditer(block) if int(m[1]) < 64}
        if previous is not None and not rows and not previous:
            continue
        changed = rows.keys() | previous.keys() if previous is not None else rows.keys()
        unknown = previous is None
        changed = [k for k in changed if unknown or rows.get(k) != previous.get(k)]
        result.append({'at_us': int(stamp[1]), 'rows': len(rows), 'changed_rows': len(changed),
                       'marker_calls_from_observed_diff': sum(1+(len(rows.get(k, b''))+1)//2 for k in changed),
                       'initial_snapshot': unknown})
        previous = rows
    return result


def _name_rows(raw_profile, kernel, base):
    for cpu in raw_profile['cpus']:
        cpu['off_symbols'] = [kernel.name(pc, base) for pc in cpu['off_pcs']]
        cpu['irq_symbols'] = [kernel.name(pc, base) for pc in cpu['irq_pcs']]
    for spike in raw_profile['spikes']:
        spike['symbols'] = [kernel.name(pc, base) for pc in spike['pcs']]


def symbolize(raw_profile, kernel):
    identity = raw_profile['kernel_uuid']
    if identity and identity != kernel.identity:
        raise ValueError(f'panic UUID {identity} differs from supplied kernel {kernel.identity}')
    base = raw_profile['runtime_text_base']
    raw_profile['symbols_verified'] = bool(identity and base is not None)
    _name_rows(raw_profile, kernel, base)
    raw_profile['backtrace_symbols'] = [kernel.name(pc, base) for pc in raw_profile['backtrace']]


def report(raw, kernel=None):
    p, s = panics(raw), snapshots(raw)
    if kernel:
        for event in p:
            symbolize(event, kernel)
        # A complete panic identifies the supplied image and the actual
        # executable slide. Otherwise live samples have no identity proof.
        bases = {event['runtime_text_base'] for event in p if event.get('symbols_verified')}
        for snap in s:
            snap['symbols_verified'] = len(bases) == 1
            if snap['symbols_verified']:
                _name_rows(snap, kernel, next(iter(bases)))
    return {'panics': p, 'snapshots': s, 'snapshot_deltas': [snapshot_delta(a,b) for a,b in zip(s,s[1:])],
            'observed_table_diffs': table_marker_estimate(raw)}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('logs', nargs='*', type=Path, help='raw logs from one boot, in capture order')
    p.add_argument('--kernel', type=Path, help='exact built kernel.macho.sym (panic UUID checked)')
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--query', action='store_true', help='read-only irqstat snapshot; use only with sole console ownership')
    p.add_argument('--device', default='/dev/cu.usbmodemELDEN_XNU1')
    a = p.parse_args()
    if a.query:
        if a.logs or a.kernel:
            p.error('--query cannot be combined with offline logs or --kernel')
        from elden_fluidity import Console
        a.out.mkdir(parents=True, exist_ok=False)
        c = Console(a.device, a.out/'irqstat.log')
        try:
            c.pump(.1); off = len(c.raw); c.send('irqstat'); c.wait(re.compile(rb'ELDEN-IRQSTAT: end'), off, 8); c.pump(.05)
        finally:
            c.close()
        raw = (a.out/'irqstat.log').read_bytes()
    else:
        if not a.logs:
            p.error('provide offline log(s) or --query')
        a.out.mkdir(parents=True, exist_ok=False)
        raw = b'\n'.join(path.read_bytes() for path in a.logs)
    result = report(raw, load_kernel_symbols(a.kernel) if a.kernel else None)
    (a.out/'report.json').write_text(json.dumps(result, indent=2)+'\n')
    if a.query and not any(s['complete'] for s in result['snapshots']):
        p.error('incomplete IRQ snapshot; raw capture retained')
    for event in result['panics']:
        print(f"Panic: {event.get('task','unknown')} {event.get('duration_us')} us / {event.get('timeout_us')} us; "
              f"IRQ handler max {max((r['irq_max_us'] for r in event['cpus']),default=None)} us")
        for name in event.get('backtrace_symbols', []):
            if name:
                print('  ', name)
    for d in result['snapshot_deltas']:
        print('IRQ snapshot delta:', {k:v for k,v in d.items() if k not in ('cpus','spikes')})


if __name__ == '__main__':
    main()

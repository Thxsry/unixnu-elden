#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read the lightweight frames.trace PIPE v3, and join exact R42 RB0 targets.

User-mode final reply is a real successful work-chunk fence, not hardware
execution or proof of a particular surface dependency. No-work submissions
are excluded at source. Match captures from the same boot; supply the boot
UUID recorded at collection when available to detect stale exported files.
"""
from __future__ import annotations

import argparse
import json
import struct
import uuid
from collections import defaultdict
from pathlib import Path

from elden_system_pipeline import (STAGE_FENCE_KNOWN, STAGE_TARGET_KNOWN,
    STAGE_VALIDATED_FENCE_KNOWN, linked_direct_records, rb0_sequence_delta,
    stats, swaps_from_log)

ROW = struct.Struct('<IIQQQQIIIIIIII')
VERSION, MAGIC, SUBMIT, LOSS = 3, 0x50495045, 8, 24


def parse_trace(raw: bytes):
    if len(raw) < ROW.size:
        raise ValueError('missing complete PIPE header')
    typ, _, uptime, wall, u0, u1, magic, pid, _, version, _, _, uuid_known, _ = ROW.unpack_from(raw)
    if (typ, magic, version) != (0, MAGIC, VERSION):
        raise ValueError('not a lightweight PIPE v3 frames.trace (do not mix full diagnostics)')
    boot = str(uuid.UUID(bytes=struct.pack('<QQ', u0, u1))) if uuid_known & 1 else None
    records, last_seq, last_cursor = [], 0, 1
    gaps, lost, contention, invalid = 0, 0, 0, 0
    capped = False
    for off in range(ROW.size, len(raw) - len(raw)%ROW.size, ROW.size):
        typ, idx, t0, t1, t2, t3, a, b, c, d, tid, cpu0, cpu1, tid2 = ROW.unpack_from(raw, off)
        if typ == LOSS:
            if t1 < max(last_cursor, last_seq + 1) or t2 < lost or t3 < contention or a & ~1:
                invalid += 1
                continue
            last_cursor, lost, contention = t1, t2, t3
            capped |= bool(a & 1)
        elif typ == SUBMIT:
            if (t1 <= last_seq or t1 < last_cursor or idx != t1 & 0xffffffff or
                not 0 < t0 <= t2 <= t3 or not a & 0x7fffffff or not 0 < tid <= tid2 or cpu1 & ~3):
                invalid += 1
                continue
            gaps += t1 - last_seq - 1
            last_seq = t1
            records.append({'seq': t1, 'fence': a, 'begin_us': t0,
                'final_reply_us': t2, 'return_us': t3, 'sync_wait_us': b,
                'call_us': c, 'space_wait_us': d, 'busy': cpu0 & 0xffff,
                'chunks': tid, 'buffers': tid2, 'flags': cpu1})
        else:
            invalid += 1
    gaps += max(0, last_cursor - last_seq - 1)
    return {'version': VERSION, 'boot_uuid': boot, 'pid': pid,
            'header_uptime_us': uptime, 'header_wall_us': wall,
            'records': records, 'invalid_rows': invalid,
            'trailing_bytes': len(raw)%ROW.size, 'sequence_gaps': gaps,
            'reported_overwritten': lost, 'reported_contention_dropped': contention,
            'file_capped': capped}


def join_targets(trace, stages):
    by_token = defaultdict(list)
    for row in trace['records']:
        by_token[row['fence']].append(row)
    matched, unknown, missing, ambiguous, contradiction = [], 0, 0, 0, 0
    for stage in stages:
        target = stage['tgt']
        flags = STAGE_TARGET_KNOWN | STAGE_VALIDATED_FENCE_KNOWN | STAGE_FENCE_KNOWN
        if ((stage['flags'] & flags) != flags or target != stage['vs'] or
                (progress := rb0_sequence_delta(stage['obs'], target)) is None or progress < 0):
            unknown += 1
            continue
        rows = by_token.get(target, [])
        if not rows:
            missing += 1
            continue
        if len(rows) != 1:
            ambiguous += 1
            continue
        row = rows[0]
        # Queue-submit entry necessarily precedes the successful work being
        # visible to validation. The user-mode reply can be *later* than a
        # kernel observer's validation or even retirement; preserve the sign.
        if row['begin_us'] > stage['val']:
            contradiction += 1
            continue
        matched.append({**row, 'swap1': stage['swap1'], 'validation_us': stage['val'],
                        'fence_observed_us': stage['fence'], 'latch_us': stage['latch']})
    def duration(a, b):
        return stats([r[b] - r[a] for r in matched])
    return {'direct_records': len(stages), 'matched': len(matched),
            'unknown_or_non_rb0_target': unknown, 'no_final_submit_record': missing,
            'ambiguous_token': ambiguous, 'inconsistent_chronology': contradiction,
            'submit_begin_to_validation': duration('begin_us', 'validation_us'),
            'submit_begin_to_final_reply': duration('begin_us', 'final_reply_us'),
            'final_reply_to_return': duration('final_reply_us', 'return_us'),
            'validation_minus_final_reply': duration('final_reply_us', 'validation_us'),
            'fence_observed_minus_final_reply': duration('final_reply_us', 'fence_observed_us'),
            'sync_wait': stats([r['sync_wait_us'] for r in matched]),
            'kernel_calls': stats([r['call_us'] for r in matched]),
            'ring_space_wait': stats([r['space_wait_us'] for r in matched]),
            'multi_chunk': sum(r['chunks'] > 1 for r in matched),
            'extra_signal_only_calls': sum(bool(r['flags'] & 2) for r in matched),
            'records': matched}


def capture_joins(trace, capture: Path):
    raw = (capture/'usb.log').read_bytes()
    swaps, _ = swaps_from_log(raw)
    panels = json.loads((capture/'report.json').read_text())['scenarios']
    result = {}
    for name, panel in panels.items():
        first, last = panel.get('first_change_us'), panel.get('last_change_us')
        start = panel.get('active_start_us')
        if first is None or last is None or start is None or last < first:
            continue
        stages, quality = linked_direct_records(raw, swaps, start+first, start+last)
        result[name] = {'stage_quality': quality, **join_targets(trace, stages)}
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('trace', type=Path)
    p.add_argument('--capture', type=Path, help='same-boot R42 USB capture directory')
    p.add_argument('--boot-uuid', help='boot UUID recorded during collection; reject a stale trace')
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    trace = parse_trace(a.trace.read_bytes())
    verified = False
    if a.boot_uuid:
        if str(uuid.UUID(a.boot_uuid)) != trace['boot_uuid']:
            p.error('trace boot UUID does not match collection')
        verified = True
    result = {'boot_identity_verified': verified, 'trace': trace}
    if a.capture:
        result['capture'] = str(a.capture)
        result['scenarios'] = capture_joins(trace, a.capture)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_text(json.dumps(result, indent=2)+'\n')
    print(f'PIPE v3: {len(trace["records"])} work submits, {trace["reported_overwritten"]} overwritten, '
          f'{trace["reported_contention_dropped"]} contention drops; boot ID verified={verified}')


if __name__ == '__main__':
    main()

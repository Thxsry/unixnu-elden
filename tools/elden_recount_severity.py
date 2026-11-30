#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline R42/R43 accounting-window audit; never changes a governor setting."""
from __future__ import annotations

import argparse
import json
import re
from pathlib import Path

RECOUNT_KEYS = ('n', 'epoch', 'bad', 'mismatch', 'idle', 'el', 'da', 'di')
SEVERITY_KEYS = ('n', 'unknown', 'g5', 'g10', 'up5', 'cross', 'cross5',
                 'raw25', 'heavy', 'ticks', 'countTick', 'maxTick')


def pattern(prefix: str, idx: str, fields: tuple[str, ...]) -> re.Pattern[str]:
    return re.compile(prefix + ' ' + idx + r'=(\d+)' +
                      ''.join(r' ' + field + r'=(\d+)' for field in fields) + r'(?=\s|$)')


RULES = (
    ('recount', pattern('ELDEN-RECOUNT:', 'p', RECOUNT_KEYS), RECOUNT_KEYS),
    ('severity', pattern('ELDEN-RECOUNT-SEVERITY:', 'c', SEVERITY_KEYS), SEVERITY_KEYS),
)


def percent(x: int, base: int) -> float | None:
    return 100.0 * x / base if base else None


def summarize(kind: str, d: dict[str, int]) -> dict[str, float | None]:
    if kind == 'recount':
        return {
            'mismatch_pct': percent(d['mismatch'], d['n']),
            'idle_sample_pct': percent(d['idle'], d['n']),
            'signed_residual_pct': percent(d['da'] + d['di'] - d['el'], d['el']),
            'aggregate_ratio_pct': percent(d['da'], d['da'] + d['di']),
            'aggregate_wall_pct': percent(d['el'] - d['di'], d['el']),
        }
    valid = d['n'] - d['unknown']
    return {
        'known_n': valid,
        'g5_pct': percent(d['g5'], valid), 'g10_pct': percent(d['g10'], valid),
        'up5_pct': percent(d['up5'], valid),
        'down5_pct': percent(d['g5'] - d['up5'], valid),
        'cross_pct': percent(d['cross'], valid), 'cross5_pct': percent(d['cross5'], valid),
        'raw25_pct': percent(d['raw25'], valid), 'heavy_pct': percent(d['heavy'], valid),
        'count_tick_pct': percent(d['countTick'], d['ticks']),
        'max_tick_pct': percent(d['maxTick'], d['ticks']),
    }


def collect(log: str) -> list[dict]:
    previous: dict[tuple[str, int], tuple[int, dict[str, int]]] = {}
    rows = []
    for line_number, line in enumerate(log.splitlines(keepends=True), 1):
        if not line.endswith(('\n', '\r')):
            continue  # appended USB captures may end mid-counter
        for kind, rx, keys in RULES:
            m = rx.search(line)
            if not m:
                continue
            selector = int(m[1]); values = dict(zip(keys, map(int, m.groups()[1:])))
            key = (kind, selector)
            generation, old = previous.get(key, (0, {}))
            if old and any(values[k] < old[k] for k in keys):
                generation += 1; old = {}
            d = {k: values[k] - old.get(k, 0) for k in keys}
            if old and not any(d.values()):
                continue
            previous[key] = (generation, values)
            # Interleaving a query and a tick can expose a partial aggregate
            # snapshot. Bound counts rather than silently emit invalid rates.
            if kind == 'recount':
                valid = d['n'] >= max(d['mismatch'], d['idle'])
            else:
                known = d['n'] - d['unknown']
                valid = known >= max(d['g5'], d['cross'], d['raw25'], d['heavy']) >= 0 \
                    and 0 <= d['up5'] <= d['g5'] and d['g10'] <= d['g5'] \
                    and d['cross5'] <= min(d['g5'], d['cross']) \
                    and d['ticks'] >= max(d['countTick'], d['maxTick'])
            rows.append({'kind': kind, 'selector': selector, 'line': line_number,
                         'generation': generation, 'window': 'delta' if old else 'lifetime',
                         'valid_snapshot': valid, 'counters': d,
                         'metrics': summarize(kind, d) if valid else {}})
    return rows


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path, nargs='+', help='retained USB log(s), read only')
    parser.add_argument('--json', action='store_true')
    args = parser.parse_args()
    result = {str(p): collect(p.read_bytes().decode(errors='replace')) for p in args.log}
    if args.json:
        print(json.dumps(result, indent=2))
        return
    for path, rows in result.items():
        print(f'\n{path}')
        for row in rows:
            label = 'policy' if row['kind'] == 'recount' else 'cluster'
            metrics = ' '.join(f'{k}={v:.3f}' for k, v in row['metrics'].items() if v is not None)
            print(f"line={row['line']} {label}={row['selector']} {row['window']} "
                  f"counter-generation={row['generation']} n={row['counters']['n']} "
                  + (metrics if row['valid_snapshot'] else 'INVALID/INCOMPLETE SNAPSHOT'))
    print('\nSigned aggregate residual can cancel large opposing per-window errors. '
          'R43 shadow rates are bracket-bounded candidates, not measured OPP decisions.')


if __name__ == '__main__':
    main()

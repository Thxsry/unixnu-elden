# SPDX-License-Identifier: BSD-2-Clause-Patent
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


try:
    from tools.elden_recount_severity import collect
except ModuleNotFoundError:
    from elden_recount_severity import collect


class RecountLogTests(unittest.TestCase):
    def test_counter_deltas_reset_duplicates_and_incomplete_tail(self):
        def row(n, epoch, bad, mismatch, idle, el, da, di):
            return (f'ELDEN-RECOUNT: p=1 n={n} epoch={epoch} bad={bad} mismatch={mismatch} '
                    f'idle={idle} el={el} da={da} di={di}\r\n')
        first = row(10, 8, 0, 8, 5, 1000, 300, 699)
        second = row(20, 8, 0, 17, 12, 2000, 400, 1598)
        reset = row(1, 8, 0, 1, 1, 100, 5, 94)
        tail = row(2, 8, 0, 2, 2, 200, 10, 188).rstrip()
        out = collect(first + first + second + reset + tail)
        self.assertEqual(len(out), 3)
        self.assertEqual(out[0]['window'], 'lifetime')
        self.assertEqual(out[1]['window'], 'delta')
        self.assertEqual(out[1]['counters']['n'], 10)
        self.assertEqual(out[1]['metrics']['mismatch_pct'], 90)
        self.assertAlmostEqual(out[1]['metrics']['signed_residual_pct'], -0.1)
        self.assertEqual(out[2]['generation'], 1)
        self.assertEqual(out[2]['window'], 'lifetime')

    def test_severity_cluster_denominators_and_invalid_snapshot(self):
        line = ('ELDEN-RECOUNT-SEVERITY: c=1 n=100 unknown=10 g5=45 g10=18 up5=10 '
                'cross=40 cross5=30 raw25=15 heavy=5 ticks=50 countTick=14 maxTick=3\n')
        c0 = line.replace('c=1', 'c=0')
        invalid = line.replace('n=100', 'n=105').replace('g5=45', 'g5=100')
        out = collect(line + c0 + line + invalid)
        self.assertEqual(len(out), 3)
        self.assertEqual(out[0]['selector'], 1)
        self.assertEqual(out[1]['selector'], 0)
        self.assertEqual(out[0]['metrics']['known_n'], 90)
        self.assertEqual(out[0]['metrics']['g5_pct'], 50)
        self.assertAlmostEqual(out[0]['metrics']['down5_pct'], 100 * 35/90)
        self.assertEqual(out[0]['metrics']['count_tick_pct'], 28)
        self.assertFalse(out[2]['valid_snapshot'])
        self.assertEqual(out[2]['metrics'], {})


class RecountSeverityTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which('cc'), 'native C compiler unavailable')
    def test_exact_shadow_header_and_threshold_bounds(self):
        root = Path(__file__).resolve().parents[1]
        patch = (root / 'xnu-patches/elden-24b156-r43-recount-severity.patch').read_text()
        body = patch.split('+++ b/osfmk/arm64/elden/elden_recount_severity.h\n', 1)[1]
        header = '\n'.join(line[1:] for line in body.splitlines() if line.startswith('+')) + '\n'
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / 'severity.h').write_text(header)
            (d / 'test.c').write_text(r'''#include "severity.h"
#include <assert.h>

int main(void)
{
    unsigned w;
    assert(elden_recount_shadow_pct(50, 1000, 500, 0, &w) && w == 50);
    /* Lag and catch-up are both measured, not assumed to be heating. */
    assert(elden_recount_shadow_pct(0, 1000, 400, 0, &w) && w == 60);
    assert(elden_recount_diff_pp(0, w) == 60);
    assert(elden_recount_shadow_pct(37, 1000, 1000, 0, &w) && w == 0);
    assert(elden_recount_diff_pp(37, w) == 37);
    /* The read bracket can make exact mode1 and wall percentages consistent. */
    assert(elden_recount_shadow_pct(25, 1000, 750, 10, &w) && w == 25);
    assert(elden_recount_shadow_pct(20, 1000, 750, 10, &w) && w == 24);
    assert(elden_recount_diff_pp(20, w) == 4);
    assert(elden_recount_shadow_pct(19, 1000, 750, 10, &w) && w == 24);
    assert(elden_recount_diff_pp(19, w) == 5);
    assert(elden_recount_shadow_pct(15, 1000, 750, 10, &w) && w == 24);
    assert(elden_recount_diff_pp(15, w) == 9);
    assert(elden_recount_shadow_pct(14, 1000, 750, 10, &w) && w == 24);
    assert(elden_recount_diff_pp(14, w) == 10);
    assert(elden_recount_shadow_pct(27, 1000, 750, 10, &w) && w == 25);
    assert(elden_recount_shadow_pct(100, 1000, 0, 10, &w) && w == 100);
    assert(elden_recount_shadow_pct(0, 1000, 1010, 10, &w) && w == 0);
    /* Failed estimates do not overwrite the input; caller falls back. */
    w = 23;
    assert(!elden_recount_shadow_pct(23, 1000, 1011, 10, &w) && w == 23);
    assert(!elden_recount_shadow_pct(23, 1000, 50, 1000, &w) && w == 23);
    assert(!elden_recount_shadow_pct(23, UINT64_MAX, 0, 0, &w) && w == 23);
    assert(!elden_recount_shadow_pct(101, 1000, 0, 0, &w) && w == 23);
    /* Exhaustively check small elapsed intervals against enumerated bounds. */
    for (uint64_t el = 2; el <= 20; ++el) {
        for (uint64_t slack = 0; slack < el; ++slack) {
            for (uint64_t idle = 0; idle <= el + slack; ++idle) {
                for (unsigned ratio = 0; ratio <= 100; ++ratio) {
                    unsigned lo = 100, hi = 0;
                    for (uint64_t e = el - slack; e <= el + slack; ++e) {
                        unsigned p = idle < e ? (unsigned)((e - idle)*100/e) : 0;
                        if (p < lo) { lo = p; }
                        if (p > hi) { hi = p; }
                    }
                    unsigned expect = ratio < lo ? lo : (ratio > hi ? hi : ratio);
                    assert(elden_recount_shadow_pct(ratio, el, idle, slack, &w));
                    assert(w == expect);
                }
            }
        }
    }
    /* The band comparisons exactly follow R42's max utilization tests. */
    const unsigned thresholds[2][9] = {{10,20,30,35,40,45,55,75,80},
        {15,35,40,45,101,101,101,101,101}};
    for (unsigned c=0; c<2; ++c) {
        for (unsigned p=0; p<=100; ++p) {
            unsigned expected=0;
            for (unsigned i=0; i<9; ++i) { expected += p>=thresholds[c][i]; }
            assert(elden_recount_band(c,p)==expected);
        }
    }
    assert(elden_recount_effective(0, false, 34) == 0);
    assert(elden_recount_effective(0, false, 35) == 35);
    assert(elden_recount_effective(0, true, 34) == 34);
    assert(elden_recount_effective(1, false, 34) == 34);
    struct elden_recount_shadow a={0}, b={0};
    elden_recount_shadow_add(&a, 0, 70);
    elden_recount_shadow_add(&a, 0, 20);
    elden_recount_shadow_add(&b, 0, 70);
    elden_recount_shadow_add(&b, 0, 25);
    assert(a.max == b.max && a.heavy == b.heavy && a.b != b.b);
    struct elden_recount_shadow c={0}, e={0};
    elden_recount_shadow_add(&c, 1, 69);
    elden_recount_shadow_add(&e, 1, 70);
    assert(c.b == e.b && c.heavy == 0 && e.heavy == 1);
    return 0;
}
''')
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
                            str(d / 'test.c'), '-o', str(d / 'test')], check=True)
            subprocess.run([str(d / 'test')], check=True)


if __name__ == '__main__':
    unittest.main()

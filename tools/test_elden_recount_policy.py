# SPDX-License-Identifier: BSD-2-Clause-Patent
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


class RecountPolicyTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which('cc'), 'native C compiler unavailable')
    def test_native_recount_epochs_and_recent_busy(self):
        # Compile the exact header added by the patch, not a parallel copy.
        patch = (Path(__file__).resolve().parents[1] /
                 'xnu-patches/elden-24b156-r42-recount-sampling.patch').read_text()
        end = patch.split('+++ b/osfmk/arm64/elden/elden_recount_policy.h\n', 1)[1]
        header = '\n'.join(line[1:] for line in end.splitlines() if line.startswith('+')) + '\n'
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d/'policy.h').write_text(header)
            (d/'test.c').write_text(r'''#include "policy.h"
#include <assert.h>

static enum elden_recount_kind obs(struct elden_recount_epoch *e,
    bool online, uint64_t t, uint64_t a, uint64_t i, struct elden_recount_delta *d)
{
    return elden_recount_observe(e, online, t, t, a, i, d);
}

/* Same ratio arithmetic as the shared governor loop, only for VALID windows. */
static unsigned pct(const struct elden_recount_delta *d)
{
    return (unsigned)((d->active * 100ULL) / (d->active + d->idle));
}

int main(void)
{
    struct elden_recount_epoch e = {0};
    struct elden_recount_delta d;
    enum elden_recount_kind k;
    uint64_t busy_until = 0;
    k = obs(&e, true, 1000, 200, 800, &d);
    assert(k == ELDEN_RECOUNT_BASELINE && e.generation == 1);
    assert(elden_recount_recent(10, &busy_until, k, 0) && busy_until == 90);
    /* Online IDLE continues the same epoch; the immediate post-idle burst
     * uses the actual one-tick window, not a stale long idle baseline. */
    for (uint64_t t = 1010; t <= 1100; t += 10) {
        k = obs(&e, true, t, 200, 800 + t - 1000, &d);
        assert(k == ELDEN_RECOUNT_VALID && e.generation == 1);
        assert(d.elapsed == 10 && d.idle == 10 && pct(&d) == 0 && !d.mismatch);
    }
    assert(elden_recount_recent(89, &busy_until, k, 0));
    assert(!elden_recount_recent(90, &busy_until, k, 0));
    k = obs(&e, true, 1110, 205, 905, &d);
    assert(k == ELDEN_RECOUNT_VALID && d.elapsed == 10 && d.active == 5 &&
        d.idle == 5 && pct(&d) == 50);
    assert(elden_recount_recent(100, &busy_until, k, pct(&d)));
    k = obs(&e, true, 1120, 205, 915, &d);
    assert(k == ELDEN_RECOUNT_VALID && pct(&d) == 0);
    assert(elden_recount_recent(110, &busy_until, k, 0));
    assert(!elden_recount_recent(180, &busy_until, k, 0));

    /* An observed offline/online transition starts a new epoch even if
     * cumulative counters remain monotonically increasing. */
    k = obs(&e, false, 0, 0, 0, &d);
    assert(k == ELDEN_RECOUNT_OFFLINE && !e.valid);
    assert(!elden_recount_recent(200, &busy_until, k, 0) && busy_until == 0);
    k = obs(&e, true, 10000, 999, 9001, &d);
    assert(k == ELDEN_RECOUNT_BASELINE && e.generation == 2);
    k = obs(&e, true, 10010, 1002, 9008, &d);
    assert(k == ELDEN_RECOUNT_VALID && e.generation == 2 && pct(&d) == 30 && d.elapsed == 10);
    k = obs(&e, true, 10020, 1, 2, &d); /* native counters reset */
    assert(k == ELDEN_RECOUNT_BASELINE && e.generation == 3);
    k = obs(&e, true, 10020, 2, 2, &d);
    assert(k == ELDEN_RECOUNT_INVALID && e.active == 1);
    k = obs(&e, true, 10030, 6, 7, &d);
    assert(k == ELDEN_RECOUNT_VALID && pct(&d) == 50 && e.generation == 3);
    k = obs(&e, true, 10025, 8, 8, &d); /* reset/reversed timestamp */
    assert(k == ELDEN_RECOUNT_BASELINE && e.generation == 4);

    /* Independently updated cores must not share baselines. */
    struct elden_recount_epoch cores[2] = {{0}, {0}};
    (void)obs(&cores[0], true, 100, 50, 50, &d);
    (void)obs(&cores[1], true, 100, 20, 80, &d);
    (void)obs(&cores[0], false, 0, 0, 0, &d);
    k = obs(&cores[1], true, 110, 25, 85, &d);
    assert(k == ELDEN_RECOUNT_VALID && cores[1].generation == 1 && pct(&d) == 50);
    k = obs(&cores[0], true, 110, 95, 600, &d);
    assert(k == ELDEN_RECOUNT_BASELINE && cores[0].generation == 2);

    /* Native active recount can lag then catch up. Mode 1 preserves the
     * original nonzero ratio while marking the real window mismatch. */
    struct elden_recount_epoch ratio = {0};
    (void)obs(&ratio, true, 100, 50, 50, &d);
    k = obs(&ratio, true, 200, 50, 90, &d);
    assert(k == ELDEN_RECOUNT_VALID && d.elapsed == 100 && d.active == 0 && d.idle == 40);
    assert(d.mismatch && pct(&d) == 0);
    k = obs(&ratio, true, 300, 110, 190, &d);
    assert(k == ELDEN_RECOUNT_VALID && d.mismatch && pct(&d) == 37);
    k = obs(&ratio, true, 400, 110, 190, &d);
    assert(k == ELDEN_RECOUNT_INVALID);

    /* Implausible idle, read overlap, arithmetic overflow and a failed
     * observation stay unknown. C4 takes a conservative single iteration,
     * but missing utilization never refreshes the 80ms busy deadline. */
    busy_until = 321;
    k = obs(&ratio, true, 500, 120, 391, &d);
    assert(k == ELDEN_RECOUNT_INVALID);
    assert(elden_recount_recent(300, &busy_until, k, 0) && busy_until == 321);
    assert(elden_recount_recent(322, &busy_until, k, 0) && busy_until == 321);
    k = obs(&ratio, true, 510, 120, 401, &d);
    assert(k == ELDEN_RECOUNT_VALID && !elden_recount_recent(323, &busy_until, k, pct(&d)));
    struct elden_recount_epoch bracket = {0};
    (void)elden_recount_observe(&bracket, true, 100, 105, 10, 10, &d);
    k = elden_recount_observe(&bracket, true, 200, 205, 10, 115, &d);
    assert(k == ELDEN_RECOUNT_VALID && d.elapsed == 100 && d.idle == 105);
    assert(!d.mismatch && pct(&d) == 0);
    k = elden_recount_observe(&bracket, true, 204, 206, 11, 115, &d);
    assert(k == ELDEN_RECOUNT_INVALID); /* read brackets overwhelm window */
    k = elden_recount_observe(&bracket, true, 215, 214, 11, 115, &d);
    assert(k == ELDEN_RECOUNT_INVALID && !bracket.valid);
    k = obs(&bracket, true, 220, 11, 115, &d);
    assert(k == ELDEN_RECOUNT_BASELINE && bracket.generation == 2);
    struct elden_recount_epoch overflow = {0};
    (void)obs(&overflow, true, 100, 0, 0, &d);
    k = obs(&overflow, true, 110, UINT64_MAX, 10, &d);
    assert(k == ELDEN_RECOUNT_INVALID);
    busy_until = 0;
    assert(elden_recount_recent(UINT64_MAX - 1, &busy_until, ELDEN_RECOUNT_BASELINE, 0));
    assert(busy_until == UINT64_MAX);
    return 0;
}
''')
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', str(d/'test.c'),
                            '-o', str(d/'test')], check=True)
            subprocess.run([str(d/'test')], check=True)


if __name__ == '__main__':
    unittest.main()

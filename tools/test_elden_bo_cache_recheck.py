#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the exact late-lookup policy shipped in the pinned Mesa patch."""
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
PATCH_DIR = ROOT / 'gpu-metal/mesa-patches'
PATCH = PATCH_DIR / 'turnip-r45-late-bo-cache-recheck.patch'
HEADER = 'src/freedreno/vulkan/tu_darwin_cache_recheck.h'


class BoCacheRecheckTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which('c++') and shutil.which('git'),
                         'host C++ compiler and git required')
    def test_policy_and_busy_trylock(self):
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            subprocess.run(['git', 'apply', f'--include={HEADER}', str(PATCH)],
                           cwd=work, check=True, capture_output=True)
            source = work / 'test.cpp'
            source.write_text(r'''
#include "tu_darwin_cache_recheck.h"
#include <cassert>
#include <cerrno>
#include <initializer_list>
#include <pthread.h>
#include <thread>

using Recheck = tu_darwin_cache_recheck;

int main()
{
    const uint64_t min = Recheck::min_bytes;
    const uint64_t budget = 3 * min;
    for (unsigned mask = 0; mask < 8; ++mask) {
        const bool enabled = mask & 1, cacheable = mask & 2;
        const uint64_t iova = (mask & 4) ? 4096 : 0;
        for (uint64_t bytes : {min - 1, min, budget, budget + 1}) {
            assert(Recheck::eligible(enabled, cacheable, bytes, budget, iova) ==
                   (mask == 3 && min <= bytes && bytes <= budget));
        }
    }
    assert(!Recheck::eligible(true, true, min, min - 1, 0));

    // Exhaust all combinations of first-miss, retire work, live state,
    // TTL epoch, pressure predicate. A relief retry burns the sole chance.
    constexpr uint64_t second = 100;
    constexpr uint32_t pressure = 17;
    for (unsigned mask = 0; mask < 32; ++mask) {
        for (bool flushed : {false, true}) {
            Recheck r;
            r.arm(mask & 1, mask & 2, mask & 4, mask & 8, mask & 16,
                  second, pressure);
            assert(r.take(flushed) == (mask == 31 && !flushed));
            assert(!r.take(false));
        }
    }
    Recheck r;
    assert(!r.take(false));
    r.arm(true, true, true, true, true, second, pressure);
    assert(r.take(false));
    for (unsigned count : {0u, 1u, 512u, 513u}) {
        for (bool live : {false, true}) {
            for (uint64_t s : {second, second + 1}) {
                for (uint32_t p : {pressure, pressure + 1}) {
                    for (uint32_t seen : {pressure, pressure + 1}) {
                        assert(r.lookup_ok(live, count, s, p, seen) ==
                               (live && count >= 1 && count <= 512 &&
                                s == second && p == pressure && seen == pressure));
                    }
                }
            }
        }
    }

    // The production caller uses pthread_mutex_trylock *once*. Model the
    // exact call with a lock owned by another thread, not a recursive self-lock.
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t ready_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t ready_cond = PTHREAD_COND_INITIALIZER;
    bool ready = false, done = false;
    std::thread worker([&] {
        assert(pthread_mutex_lock(&lock) == 0);
        assert(pthread_mutex_lock(&ready_lock) == 0);
        ready = true;
        assert(pthread_cond_signal(&ready_cond) == 0);
        while (!done)
            assert(pthread_cond_wait(&ready_cond, &ready_lock) == 0);
        assert(pthread_mutex_unlock(&ready_lock) == 0);
        assert(pthread_mutex_unlock(&lock) == 0);
    });
    assert(pthread_mutex_lock(&ready_lock) == 0);
    while (!ready)
        assert(pthread_cond_wait(&ready_cond, &ready_lock) == 0);
    // A blocking lock in this model would deadlock until the test times out.
    r.arm(true, true, true, true, true, second, pressure);
    assert(r.take(false));
    assert(pthread_mutex_trylock(&lock) == EBUSY);
    assert(!r.take(false));
    done = true;
    assert(pthread_cond_signal(&ready_cond) == 0);
    assert(pthread_mutex_unlock(&ready_lock) == 0);
    worker.join();
    assert(pthread_mutex_destroy(&lock) == 0);
    assert(pthread_mutex_destroy(&ready_lock) == 0);
    assert(pthread_cond_destroy(&ready_cond) == 0);
}
''')
            proc = subprocess.run(['c++', '-std=c++17', '-O2', '-Wall', '-Wextra',
                                   '-Werror', '-pthread',
                                   f'-I{work / Path(HEADER).parent}', str(source),
                                   '-o', str(work / 'test')],
                                  text=True, capture_output=True)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            subprocess.run([str(work / 'test')], check=True, timeout=10)

    def test_production_integration_contract(self):
        patches = json.loads((PATCH_DIR / 'adreno-compiler-inputs.json').read_text())['patches']
        self.assertEqual(patches.count('patches/mesa/' + PATCH.name), 1)
        self.assertLess(patches.index('patches/mesa/turnip-r42-pipeline-submit-diag.patch'),
                        patches.index('patches/mesa/' + PATCH.name))

        # Inspect the new side of the actual source diff, excluding removed
        # lines and the standalone header. Guard against changing ordinary
        # lookups/statistics or allowing a hit to reach fresh BoAlloc.
        diff = PATCH.read_text().split('diff --git a/src/freedreno/vulkan/tu_knl_darwin.cc')[1]
        code = '\n'.join(line[1:] for line in diff.splitlines()
                         if line.startswith((' ', '+')) and not line.startswith('+++'))
        self.assertIn('debug_get_bool_option("TU_DARWIN_BO_CACHE_RECHECK", false)', code)
        query = 'darwin_cache_get(retire, alloc_size, read_only, want_mapping, '
        self.assertEqual(code.count(query + 'true, &hit)'), 1)
        self.assertEqual(code.count(query + 'false, &hit)'), 1)
        self.assertIn('retire->count || retire->evict_count || retire->worker_inflight', code)
        block = code[code.index('if (recheck.take(flushed)'):code.index('NativeAdrenoAbiBoAlloc alloc')]
        self.assertIn('pthread_mutex_trylock(&retire->lock) == 0', block)
        self.assertNotIn('pthread_mutex_lock(', block)
        self.assertNotIn('darwin_cache_queue_trim_locked(', block)
        self.assertNotIn('wait(', block)
        self.assertEqual(block.count('++retire->cache_recheck_queries'), 1)
        self.assertEqual(block.count('++retire->cache_recheck_hits'), 1)
        self.assertLess(block.index('pthread_mutex_unlock(&retire->lock)'),
                        block.index('darwin_free_iova(dev, iova, alloc_size)'))
        self.assertLess(block.index('darwin_free_iova(dev, iova, alloc_size)'),
                        block.index('break;'))
        self.assertEqual(code.count('handle = hit.handle;'), 1)
        self.assertEqual(code.count('iova = hit.iova;'), 1)
        self.assertEqual(code.count('memset(cached_mapping, 0, size);'), 1)


if __name__ == '__main__':
    unittest.main()

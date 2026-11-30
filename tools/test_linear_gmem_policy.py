#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the actual pure-C++ policy header added by the Turnip patch."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / 'gpu-metal/mesa-patches/turnip-r40-linear-gmem-autotune.patch'
HEADER = 'src/freedreno/vulkan/tu_r40_linear_mode_policy.h'


class LinearGmemPolicyTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which('c++') and shutil.which('git'), 'host C++ compiler and git required')
    def test_full_policy_and_lazy_backing_truth_table(self):
        # Compile the header from the shipped patch, not a copy of its logic.
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            subprocess.run(['git', 'apply', f'--include={HEADER}', str(PATCH)],
                           cwd=work, check=True, capture_output=True)
            test = work / 'test.cpp'
            test.write_text(r'''
#include "tu_r40_linear_mode_policy.h"
#include <cassert>

using Policy = tu_linear_gmem_policy;
using Choice = tu_linear_render_choice;

int main()
{
    /* Match the allocation predicate for lazy memory (including stencil
     * load/store, supplied by the caller as part of the combined flags). */
    for (unsigned mask = 0; mask != 16; ++mask) {
        const bool backed = mask & 1, load = mask & 2;
        const bool store = mask & 4, lrz = mask & 8;
        assert(tu_linear_avoid_backing(backed, load, store, lrz) == (mask == 0));
    }
    /* All combinations: original 0/1 behaviour, no eligibility widening,
     * strict per-thread SYSMEM override, genuinely memoryless preservation,
     * then native autotuning for backing-compatible eligible passes only. */
    for (unsigned mask = 0; mask != 256; ++mask) {
        const bool compositor = mask & 1, linear = mask & 2, heavy = mask & 4;
        const bool lazy = mask & 8, unpadded = mask & 16;
        const bool avoid = mask & 32, forced = mask & 64, strict = mask & 128;
        const bool eligible = (mask & 31) == 15;
        auto choose = [&](Policy p) {
            return tu_linear_gmem_choose(p, compositor, linear, heavy, lazy,
                                         unpadded, avoid, forced, strict);
        };
        assert(choose(Policy::legacy) == Choice::legacy);
        assert(choose(Policy::selective) == (eligible ? Choice::gmem : Choice::legacy));
        const Choice got = choose(Policy::adaptive);
        if (!eligible || strict) assert(got == Choice::legacy);
        else if (avoid) assert(got == Choice::gmem);
        else if (forced) assert(got == Choice::legacy);
        else assert(got == Choice::autotune);
    }
}
''')
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            f'-I{work / Path(HEADER).parent}', str(test),
                            '-o', str(work / 'test')], check=True, capture_output=True)
            subprocess.run([str(work / 'test')], check=True, capture_output=True)


if __name__ == '__main__':
    unittest.main()

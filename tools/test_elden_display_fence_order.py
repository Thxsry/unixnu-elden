# SPDX-License-Identifier: BSD-2-Clause-Patent
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class DisplayFenceOrderTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which('c++'), 'host C++ compiler unavailable')
    def test_a830_rb0_wrap_matches_native_scheduler(self):
        root = Path(__file__).resolve().parents[1]
        adreno = root / 'drivers/adreno830'
        display = root / 'drivers/backlight-lcd'
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            fixture = tmp / 'IOKit/IOTypes.h'
            fixture.parent.mkdir()
            fixture.write_text('#include "XnuMemoryFixture.h"\n')
            src = tmp / 'fence.cpp'
            src.write_text(r'''
#include "EldenScanoutQueue.h"
#include "NativeAdrenoRing.h"
#include <cassert>

int main() {
    constexpr uint32_t max = NativeAdrenoFenceSeqMask;
#if NATIVE_LEGACY_A830_RB0_SEQ31
    // The zero sequence is reserved. After the pipeline wraps, 1 immediately
    // follows max. An outstanding fence of 1 must not be mistaken as done
    // while the ring still reports max (the former 32-bit rule did so).
    assert(NativeAdrenoNextSeq31(max)==1);
    assert(!eldenDisplayFenceAtOrAfter(max,1));
    assert(eldenDisplayFenceAtOrAfter(1,max));
    assert(eldenDisplayFenceAtOrAfter(max,max));
    assert(eldenDisplayFenceAtOrAfter(1,1));
    assert(!eldenDisplayFenceAtOrAfter(1,2));
    assert(eldenDisplayFenceAtOrAfter(2,1));
    // Cross-check the native header's actual comparison at both boundaries,
    // including the half-range convention and ordinary outstanding jobs.
    for(uint32_t base: {1u,2u,3u,max-2u,max-1u,max,1u<<30,(1u<<30)+1u}) {
        for(int delta=-256;delta<=256;++delta) {
            const uint32_t other=(base+uint32_t(delta))&max;
            if(!other)continue;
            assert(eldenDisplayFenceAtOrAfter(base,other)==NativeAdrenoSeqAtOrAfter(base,other));
            assert(eldenDisplayFenceAtOrAfter(other,base)==NativeAdrenoSeqAtOrAfter(other,base));
        }
    }
    assert(eldenDisplayFenceAtOrAfter(1u+(1u<<30),1u)==NativeAdrenoSeqAtOrAfter(1u+(1u<<30),1u));
#else
    // Non-24B156 producers keep their original full-width modular ordering.
    assert(eldenDisplayFenceAtOrAfter(max,1));
    assert(!eldenDisplayFenceAtOrAfter(1,max));
    assert(!eldenDisplayFenceAtOrAfter(UINT32_MAX,1));
    assert(eldenDisplayFenceAtOrAfter(1,UINT32_MAX));
#endif
}
''')
            for enabled in (0, 1):
                with self.subTest(rb0=enabled):
                    exe = tmp / f'fence-{enabled}'
                    subprocess.run(['c++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                                    f'-DNATIVE_LEGACY_A830_RB0_SEQ31={enabled}',
                                    f'-I{display}', f'-I{adreno}', f'-I{tmp}', f'-I{adreno / "tests"}',
                                    str(src), '-o', str(exe)], check=True, capture_output=True)
                    subprocess.run([str(exe)], check=True, capture_output=True)


if __name__ == '__main__':
    unittest.main()

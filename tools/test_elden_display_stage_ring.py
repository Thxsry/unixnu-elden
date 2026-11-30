# SPDX-License-Identifier: BSD-2-Clause-Patent
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class DisplayStageRingTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which('clang++'), 'host clang++ unavailable')
    def test_stage_source_compile_guards(self):
        # Host-only preprocessor smoke check; the actual arm64e ABI/object
        # checks require the kernel build headers. Remove only include
        # directives so we can exercise the production source's conditionals.
        sources = Path(__file__).resolve().parents[1] / 'drivers/backlight-lcd'
        cases = {
            'NativeLegacyDisplay.cpp': (
                ('EldenDisplayStageState', 'stageRecord(', 'stageCompleteRetire(',
                 'native_legacy_display_stage_count', 'elden-stage-trace'),
                ('IOMobileFramebufferLegacy::completeCurrentSwap();',
                 'elden-direct-flip', 'elden-copy-fence', 'elden-dflip-check')),
            'LegacyDisplayProbe.cpp': (
                ('reportDisplayStages(', 'native_legacy_display_stage_read', 'ELDEN-STAGE2:'),
                ('elden_native_present_report(', 'ELDEN-SWAP:')),
        }
        for name, (trace_markers, native_markers) in cases.items():
            source = '\n'.join(line for line in (sources / name).read_text().splitlines()
                               if not line.lstrip().startswith('#include '))
            for flag in (None, '0', '1'):
                with self.subTest(source=name, flag=flag):
                    command = ['clang++', '-E', '-P', '-x', 'c++', '-']
                    if flag is not None:
                        command.append(f'-DELDEN_BUILD_STAGE_TRACE={flag}')
                    expanded = subprocess.run(command, input=source, text=True, check=True,
                                              capture_output=True).stdout
                    for marker in trace_markers:
                        self.assertEqual(marker in expanded, flag == '1', marker)
                    for marker in native_markers:
                        self.assertIn(marker, expanded)

    @unittest.skipUnless(shutil.which('c++'), 'host C++ compiler unavailable')
    def test_bounded_atomic_snapshot(self):
        root=Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as tmp:
            src=Path(tmp)/'test.cpp';exe=Path(tmp)/'test'
            src.write_text(r'''
#include "EldenDisplayStageTrace.h"
#include <cassert>
#include <thread>

int main() {
    EldenDisplayStageRing<8> ring{};
    EldenDisplayStageRecord r{};
    assert(!ring.read(0,&r));
    for(uint64_t i=1;i<=12;++i){r.serial=i;r.validatedUs=i*100;r.retireReturnUs=i*100+42;ring.publish(r);}
    assert(ring.count()==12 && !ring.read(0,&r) && !ring.read(3,&r));
    assert(ring.read(4,&r) && r.serial==5);
    assert(ring.read(11,&r) && r.serial==12);
    // One writer, readers may race overwrite but must never accept mixed
    // publication generations or a partially overwritten record.
    std::thread writer([&] {
        EldenDisplayStageRecord x{};
        for(uint64_t i=13;i<=100000;++i){
            x.serial=i;x.validatedUs=i*100;x.retireReturnUs=i*100+42;ring.publish(x);
        }
    });
    while(ring.count()<100000) {
        uint64_t n=ring.count();
        for(uint64_t i=n>8?n-8:0;i<n;++i)if(ring.read(i,&r)){
            assert(r.serial==i+1);
            assert(r.validatedUs==r.serial*100);
            assert(r.retireReturnUs==r.validatedUs+42);
        }
    }
    writer.join();
    assert(ring.read(99999,&r) && r.serial==100000);
}
''')
            subprocess.run(['c++','-std=c++17','-O1','-Wall','-Wextra','-Werror','-pthread',
                            f'-I{root / "drivers/backlight-lcd"}',str(src),'-o',str(exe)],check=True,capture_output=True)
            subprocess.run([str(exe)],check=True,capture_output=True)


if __name__=='__main__':unittest.main()

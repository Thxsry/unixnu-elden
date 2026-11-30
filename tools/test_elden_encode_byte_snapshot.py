# SPDX-License-Identifier: BSD-2-Clause-Patent
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class EncodeByteSnapshotTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which('c++'), 'host C++ compiler unavailable')
    def test_moved_deferred_snapshot_and_exact_heap_counts(self):
        root = Path(__file__).resolve().parents[1] / 'gpu-metal/adreno-metal'
        source = root / 'tests/test_encode_byte_snapshot.cpp'
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'test-byte-snapshot'
            # Count actual allocations without optimization-dependent elision.
            subprocess.run(['c++', '-std=c++17', '-O0', '-Wall', '-Wextra', '-Werror',
                            f'-I{root}', str(source), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()

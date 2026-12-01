# SPDX-License-Identifier: BSD-2-Clause-Patent
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class TextureTransferTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which('c++'), 'host C++ compiler unavailable')
    def test_block_compressed_host_layout(self):
        root = Path(__file__).resolve().parents[1] / 'gpu-metal/adreno-metal'
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'texture-transfer'
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            f'-I{root}', str(root / 'tests/test_texture_transfer_layout.cpp'),
                            '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()

# SPDX-License-Identifier: MIT
from pathlib import Path
import subprocess


def stage_live_source(source, out):
    """Apply the board's leaf-link change to a build-local copy of the pinned kit."""
    out.mkdir(parents=True, exist_ok=True)
    target = out / source.name
    patch = Path(__file__).with_name('arm-smmu-link-leaf-once.patch')
    with patch.open('rb') as stream:
        subprocess.run(['patch', '-s', '-F', '0', '-o', str(target.resolve()), str(source.resolve())],
                       stdin=stream, check=True)
    return target.resolve()

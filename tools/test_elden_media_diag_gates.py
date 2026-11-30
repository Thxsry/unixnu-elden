# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Source-level guard checks; the arm64e object compile is a separate check."""
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
MEDIA = ROOT / 'drivers/iris-vpu'


def resolve_guard(source, include_diagnostics):
    """Resolve this specific local compile gate without a kernel SDK."""
    guard = None
    out = []
    for line in source.splitlines(keepends=True):
        if line.strip() == '#if ELDEN_BUILD_MEDIA_DIAG':
            if guard is not None:
                raise ValueError('unexpected nested media diagnostic gate')
            guard = include_diagnostics
        elif guard is not None and line.strip() == '#else':
            guard = not include_diagnostics
        elif guard is not None and line.strip() == '#endif':
            guard = None
        elif guard is not False:
            out.append(line)
    if guard is not None:
        raise ValueError('unterminated media diagnostic gate')
    return ''.join(out)


class TestMediaDiagnosticGates(unittest.TestCase):
    def test_normal_no_new_diagnostic_state_or_format_strings(self):
        for path in (MEDIA / 'EldenVideoToolboxPV.cpp',
                     MEDIA / 'EldenIris24B156/EldenIris24B156.cpp',
                     MEDIA / 'EldenIris24B156/EldenIrisDecode.h'):
            with self.subTest(path=path.name):
                normal = resolve_guard(path.read_text(), False)
                for token in ('ELDEN-VIDEO-START:', 'ELDEN-COVER:',
                              'elden-iris-startdiag', 'elden-iris-coverdiag',
                              'elden_iris_dec_diag_id', 'diagDoneUs', 'startupDiag',
                              'coverDiag', 'outGuestErr'):
                    self.assertNotIn(token, normal)

    def test_diagnostic_keeps_both_runtime_flags_and_phases(self):
        vt = resolve_guard((MEDIA / 'EldenVideoToolboxPV.cpp').read_text(), True)
        iris = resolve_guard((MEDIA / 'EldenIris24B156/EldenIris24B156.cpp').read_text(), True)
        header = (MEDIA / 'EldenIris24B156/EldenIrisDecode.h').read_text()
        self.assertIn('#define ELDEN_BUILD_MEDIA_DIAG 0', header)
        for token in ('elden-iris-coverdiag', 'elden-iris-startdiag',
                      'ELDEN-COVER:', 'phase=vt-start', 'phase=vt-output',
                      'phase=vt-dbuf', 'phase=vt-input'):
            self.assertIn(token, vt)
        for token in ('elden-iris-startdiag', 'phase=iris-open', 'phase=iris-psc',
                      'phase=iris-output'):
            self.assertIn(token, iris)

    def test_actual_builders_explicitly_default_off(self):
        for name in ('build-legacy-display-24b156.py', 'build-elden-iris-24b156.py'):
            with self.subTest(name=name):
                script = (ROOT / 'tools/board-scripts' / name).read_text()
                self.assertIn("os.environ.get('ELDEN_BUILD_MEDIA_DIAG', '0')", script)
                self.assertIn('-DELDEN_BUILD_MEDIA_DIAG=', script)
                self.assertIn("ELDEN_BUILD_MEDIA_DIAG must be 0 or 1", script)


if __name__ == '__main__':
    unittest.main()

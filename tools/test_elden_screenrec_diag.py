# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest

from elden_screenrec_diag import keyed_sessions


class ScreenRecordingDiagnosticTests(unittest.TestCase):
    def test_first_frame_emitted_is_not_cover_pass(self):
        log = """
ELDEN-IRIS: enc_open OK sid=1 codec=HEVC 1904x3040 br=15000000 gop=60 rc=0 stage=2
ELDEN-IRIS: enc_frame sid=1 f=1 forceKey=0 outIdr=1 outLen=53420 picT=0 flags=0x0
ELDEN-IRIS: enc_close sid=1 encoded=1179
ELDEN-IRIS: dec_open OK sid=2 codec=HEVC 1904x3040 extra=104B nalSz=4
ELDEN-IRIS: sid=2 queued BITSTREAM #1 frameId=1 dflags=0x9 avcc=53420 annex=53524 idr=1 q=0
ELDEN-IRIS: sid=2 emitted frame #1 (frameId=1 bytes=9338880 1904x3040 zc=1)
ELDEN-VTPV: session idle 3s proc=videocodecd codec='hvc1' in=1 emitted=1 outstanding=0 held=0 lastDemt=55ms demtSlow=0
ELDEN-IRIS: dec_close sid=2 submitted=1 emitted=1
"""
        result = keyed_sessions(log)
        self.assertEqual(result['encodes'][0]['encoded_on_close'], 1179)
        self.assertEqual(result['decodes'][0]['first_input']['avcc_bytes'], 53420)
        self.assertFalse(result['decodes'][0]['first_input']['deferred_input'])
        self.assertEqual(result['decodes'][0]['first_output']['bytes'], 9338880)
        self.assertEqual(result['vtpv_idle'][0]['demt_rtt_ms'], 55)
        self.assertEqual(result['evidence']['one_frame_sessions_on_close'], 1)
        self.assertFalse(result['evidence']['native_cover_verified'])
        self.assertNotIn('guest_error', result['vtpv_idle'][0])

    def test_opt_in_metadata_and_guest_error(self):
        log = """
ELDEN-COVER: enc first proc=mediaplaybackd frame=1 sync=1 fdsc=1 cfg=104 bytes=53420 pts=0/600 flags=0x1 duration=10/600 flags=0x1 reply=1 guestErr=0
ELDEN-COVER: Demt first proc=videocodecd frame=1 err=0 info=0x1 replied rttUs=3142 guestErr=-12909
ELDEN-COVER: Dfin done proc=videocodecd in=1 out=1 outstanding=0 err=0
"""
        result = keyed_sessions(log)
        self.assertTrue(result['cover_first_encode'][0]['fdsc'])
        self.assertEqual(result['cover_first_encode'][0]['pts']['scale'], 600)
        self.assertEqual(result['cover_first_demt'][0]['guest_error'], -12909)
        self.assertEqual(result['cover_dfin'][0]['outstanding'], 0)
        self.assertFalse(result['evidence']['native_cover_verified'])

    def test_truncated_and_unrelated_lines_are_not_evidence(self):
        result = keyed_sessions("unrelated output\nELDEN-IRIS: enc_frame sid=1 f=1 forceKey=0 outIdr=1\n"
                                "ELDEN-COVER: Demt first proc=videocodecd frame=1 err=0 info=broken replied rttUs=0 guestErr=0")
        self.assertEqual(result['evidence']['encoded_first_sync_sessions'], 0)
        self.assertEqual(result['cover_first_demt'], [])
        self.assertFalse(result['evidence']['native_cover_verified'])


if __name__ == '__main__':
    unittest.main()

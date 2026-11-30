# SPDX-License-Identifier: BSD-2-Clause-Patent
import hashlib
import tempfile
import unittest
from pathlib import Path
from verify_wifi_stage import check_wifi_stage

class WifiStageTests(unittest.TestCase):
    def test_pin_and_adapter(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); repo=root/'repo';board=root/'board'; archive=root/'libEldenAth12kPeach-24b156.a';archive.write_bytes(b'fixture')
            source=board/'package/EldenWifi24B156/EldenWifi24B156.cpp';reference=repo/'drivers/wifi/EldenWifi24B156/EldenWifi24B156.cpp'
            for f in (source,reference):f.parent.mkdir(parents=True);f.write_text('stable adapter')
            config=board/'configs/elden-ufs_ipados27_display_defconfig';config.parent.mkdir();config.write_text('x /tmp/old/libEldenAth12kPeach-24b156.a\ny /tmp/old/libEldenAth12kPeach-24b156.a\n')
            digest=hashlib.sha256(archive.read_bytes()).hexdigest()
            check_wifi_stage(repo,board,archive,digest,False); self.assertIn('/tmp/old',config.read_text())
            check_wifi_stage(repo,board,archive,digest,True); self.assertEqual(config.read_text().count(str(archive)),2)
            source.write_text('different adapter')
            with self.assertRaises(ValueError):check_wifi_stage(repo,board,archive,digest,True)
            source.write_text('stable adapter')
            with self.assertRaises(ValueError):check_wifi_stage(repo,board,archive,'0'*64,True)
if __name__=='__main__':unittest.main()

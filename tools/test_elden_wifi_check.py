# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest
from elden_wifi_check import wifi_log_metrics

class WifiLogTests(unittest.TestCase):
    def test_connected(self):
        raw=b'wlan0: authenticate with AP\nwlan0: associated\nELDEN-WIFI-P3: tick st=6\nwifi-net: dhcp in type 5\nwifi-net: en0 192.0.2.18 rx_err=0 tx_ref=0 nobuf=0 stalls=0 fail=0\n'
        s=wifi_log_metrics(raw)
        self.assertEqual(s['last_sta_state'],6)
        self.assertEqual(s['dhcp_acks'],1)
        self.assertEqual(s['associations'],1)
        self.assertEqual(s['net_counters']['rx_err'],0)
    def test_association_retry_not_success(self):
        s=wifi_log_metrics(b'wlan0: authenticate with AP\nwlan0: AP denied authentication\nELDEN-WIFI-P3: tick st=3\n')
        self.assertEqual(s['authentication_denials'],1)
        self.assertEqual(s['associations'],0)
        self.assertIsNone(s['address'])
    def test_stale_lease_not_success(self):
        raw=b'wifi-net: en0 192.0.2.18 rx_err=0\nELDEN-WIFI-P3: tick st=6\nELDEN-WIFI-P3: tick st=3\n'
        self.assertIsNone(wifi_log_metrics(raw)['address'])

if __name__=='__main__': unittest.main()

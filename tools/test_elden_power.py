# SPDX-License-Identifier: BSD-2-Clause-Patent
import unittest

from elden_power import battery_samples, battery_report, sample_power, telemetry, counter_deltas


def battery(cycle=1, gate=0, age=40, batt_ma=-500, ext=0, chg=0, usb_on=0, usb_ma=0, susp=0):
    return (f"ELDEN-BATT-FG: cyc={cycle} gate={gate} age={age}ms soc=99% mv=4000 ma={batt_ma} "
            f"temp=2700 ext={ext} chg={chg} cycCnt=12 rem=7600/7671/7600 "
            f"fg1=(99%,4000mV,-250mA,271) fg2=(99%,4000mV,-250mA,273) "
            f"usb=(on={usb_on},5000mV,{usb_ma}mA,susp={susp},en=1)\r\n").encode()


def row(**kw):
    return battery_samples(battery(**kw))[0]


class PowerTests(unittest.TestCase):
    def test_battery_sign_and_usb_not_whole_device(self):
        b = sample_power(row())
        self.assertEqual(b["state"], "battery_only")
        self.assertEqual(b["battery_net_w"], -2.0)
        self.assertEqual(b["battery_only_w"], 2.0)
        c = sample_power(row(batt_ma=300, ext=1, chg=1, usb_on=1, usb_ma=1200))
        self.assertEqual(c["state"], "usb_net_battery_charge")
        self.assertAlmostEqual(c["battery_net_w"], 1.2)
        self.assertEqual(c["usb_input_w"], 6)
        self.assertNotIn("battery_only_w", c)
        # Online USB does not rule out battery supplementation.
        d = sample_power(row(ext=1, usb_on=1, usb_ma=1000))
        self.assertEqual(d["state"], "usb_plus_battery_discharge")
        self.assertNotIn("battery_only_w", d)
        self.assertEqual(d["usb_input_w"], 5)

    def test_invalid_and_suspended_and_reverse_usb(self):
        for kwargs in ({"gate": -6}, {"age": 10001}, {"batt_ma": 200}, {"ext": 0, "usb_on": 1}):
            self.assertFalse(sample_power(row(**kwargs))["valid"])
        self.assertNotIn("usb_input_w", sample_power(row(ext=1, usb_on=1, usb_ma=-70)))
        self.assertNotIn("usb_input_w", sample_power(row(ext=1, usb_on=1, usb_ma=1000, susp=1)))

    def test_untimed_never_integrates_and_deduplicates(self):
        b = battery_report(battery_samples(battery(cycle=3) + battery(cycle=3) + battery(cycle=4)))
        self.assertEqual(b["rows"], 3)
        self.assertEqual(b["duplicates"], 1)
        self.assertEqual(b["valid_rows"], 2)
        self.assertIsNone(b["coverage"]["time_fraction"])
        self.assertNotIn("timed", b)

    def test_timed_constant_discharge(self):
        rows = [dict(row(cycle=i + 1), time_s=i * 5, scheduled_s=i * 5) for i in range(9)]
        b = battery_report(rows, (0, 45), 5, 9)
        t = b["timed"]["battery_only_w"]
        self.assertEqual(t["mean_w_on_covered_intervals"], 2)
        self.assertEqual(t["observed_energy_j_on_covered_intervals"], 80)
        self.assertEqual(t["covered_s"], 40)
        self.assertTrue(t["representative"])
        self.assertEqual(b["coverage"]["request_sample_fraction"], 1)
        self.assertIsNone(b["timed"]["usb_input_w"]["mean_w_on_covered_intervals"])

    def test_no_bridge_gap_gate_reset_or_charge_transition(self):
        rows = [
            dict(row(cycle=1), time_s=0, scheduled_s=0),
            dict(row(cycle=2), time_s=5, scheduled_s=5),
            # dropped sample slot at 10s must not become a 10s integral
            dict(row(cycle=4), time_s=15, scheduled_s=15),
            dict(row(cycle=5, gate=-6), time_s=20, scheduled_s=20),
            dict(row(cycle=6), time_s=25, scheduled_s=25),
            # power state transitions also break integration
            dict(row(cycle=7, ext=1, usb_on=1, usb_ma=800), time_s=30, scheduled_s=30),
            dict(row(cycle=1, ext=1, usb_on=1, usb_ma=800), time_s=35, scheduled_s=35),
        ]
        t = battery_report(rows, (0, 40), 5, 8)
        self.assertEqual(t["cycle_resets"], 1)
        self.assertEqual(t["timed"]["battery_only_w"]["covered_s"], 5)
        self.assertEqual(t["timed"]["usb_input_w"]["covered_s"], 0)
        self.assertFalse(t["timed"]["battery_only_w"]["representative"])

    def test_native_counters_no_reset(self):
        raw = (b'ELDEN-A830-PERF: mhz=160 level=1 bus=2 votes=3 vote-failures=0 submits=10 retired=9 waits=3 faults=0 smmu=0 gmu=0 recoveries=0 sensor-c=41\n'
               b'ELDEN-A830-PERF: mhz=1050 level=13 bus=7 votes=8 vote-failures=0 submits=100 retired=99 waits=6 faults=0 smmu=0 gmu=0 recoveries=0 sensor-c=55\n')
        t = telemetry(raw)
        self.assertEqual(t["gpu"]["counter_delta_if_no_reset"]["submits"], 90)
        self.assertEqual(t["gpu"]["sampled_mhz"]["max"], 1050)
        self.assertEqual(counter_deltas([{"submits": 40}, {"submits": 5}, {"submits": 60}], ("submits",)), {})

    def test_psci_snapshots_only_complete(self):
        def snap(mod):
            return b"".join((f"ELDEN-PSCI-IDLE: cpu={i} wfi=10 c4={2+mod}({100+mod}ms) "
                             f"cl5=0(0ms) ss3=0(0ms) den=0 veto=0/0 err=0\n").encode()
                            for i in range(8)) + b"ELDEN-PSCI-IDLE: end\n"
        t = telemetry(snap(0) + snap(10))
        self.assertEqual(t["psci"]["complete_snapshots"], 2)
        self.assertEqual(t["psci"]["counter_delta_if_no_reset"]["7"]["c4_ms"], 10)


if __name__ == "__main__":
    unittest.main()

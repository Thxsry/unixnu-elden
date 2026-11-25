"""Exercise the USB gate with modeled operations and selected actual captures."""

from pathlib import Path
import unittest

from check_capture import audit


CAM = Path(__file__).resolve().parent.parent / "cam"
RUN = """Darwin Kernel Version 25.5.0
ELDEN_LCD sample=initial result=-1003 valid=0x1ff id=0x7 mode=0x65 hi=0x6 lo=0x3d config=0xf8 open=0x3c short=0 flags=0x8 config7=0x5
ELDEN_LCD sample=settled result=0 valid=0x1ff id=0x7 mode=0x65 hi=0x6 lo=0x3d config=0xf8 open=0 short=0 flags=0 config7=0x5
ELDEN_LCD mode=2 source=initial op=read result=0 level=1597 enabled=1
com.apple.xpc.launchd|2026-11-21 00:15:45.105190 <Notice>: boot-args = elden-lcd=2
ELDEN_LCD user power state=0 status=0xe00002c7
ELDEN_LCD pm stage=4 status=0x0 ordinal=0
ELDEN_LCD sample=initial result=0 valid=0x1ff id=0x7 mode=0x65 hi=0x6 lo=0x3d config=0xf8 open=0 short=0 flags=0 config7=0x5
ELDEN_LCD mode=2 source=pm op=off result=0 level=1597 enabled=0
ELDEN_LCD user power state=1 status=0xe00002c7
ELDEN_LCD pm stage=4 status=0x0 ordinal=1
ELDEN_LCD sample=initial result=0 valid=0x1ff id=0x7 mode=0x65 hi=0x6 lo=0x3d config=0x78 open=0 short=0 flags=0 config7=0x5
ELDEN_LCD mode=2 source=pm op=on result=0 level=1597 enabled=1
ELDEN ACK reboot-sync
ELDEN_USB: orderly reboot requested
syncing disks... Killing all processes
apfs_log_op_with_proc:3290: disk2s1 unmounting volume Data, requested by: kernel_task (pid 0)
vfs_unmountall(system) end
MACH Reboot
"""


def capture(name):
    with (CAM / name / "usb.log").open(encoding="utf-8", errors="replace", newline="\n") as log:
        return audit(log)


class CaptureTest(unittest.TestCase):
    def test_complete_mode2_cycle_and_shutdown(self):
        report = audit(RUN.splitlines())
        self.assertTrue(report["verified_usb_evidence"])
        self.assertEqual(report["mode2_cycle"], {
            "enabled_read_line": 4, "off_line": 9, "on_line": 13, "level": 1597,
        })
        self.assertEqual(report["physical_panel_observation"], "required")

    def test_brightness_drift_already_on_and_mismatched_ordinal(self):
        for old, new in (
            ("op=off result=0 level=1597", "op=off result=0 level=1598"),
            ("config=0x78 open=0", "config=0xf8 open=0"),
            ("ordinal=0", "ordinal=1"),
        ):
            with self.subTest(old=old, new=new):
                report = audit(RUN.replace(old, new).splitlines())
                self.assertFalse(report["verified_usb_evidence"])
                self.assertIsNone(report["mode2_cycle"])

    def test_truncated_shutdown_and_panic(self):
        for lines in (
            RUN.replace("vfs_unmountall(system) end\n", "").splitlines(),
            (RUN + "ELDEN PANIC BEGIN\n").splitlines(),
        ):
            report = audit(lines)
            self.assertFalse(report["verified_usb_evidence"])
            self.assertFalse(report["orderly_reboot"])
            self.assertIsNotNone(report["mode2_cycle"])

    def test_multiple_boots_cannot_supply_checkpoints(self):
        lines = RUN.replace("ELDEN ACK reboot-sync", "Darwin Kernel Version 25.5.0\nELDEN ACK reboot-sync")
        report = audit(lines.splitlines())
        self.assertFalse(report["verified_usb_evidence"])
        self.assertIsNone(report["mode2_cycle"])

    def test_root95_mode2_se2_admission_refused(self):
        report = capture("root-95-lcd-off-on")
        self.assertFalse(report["verified_usb_evidence"])
        self.assertEqual(report["primary_rx_entry_refusal_lines"], [369, 373, 864])
        self.assertEqual([event["result"] for event in report["mode2_failures"]], [-16, -16, -16])

    def test_root93_good_shutdown_mode1_and_latched_exit(self):
        report = capture("root-93-rtc-appos-lcd")
        self.assertFalse(report["verified_usb_evidence"])
        self.assertTrue(report["orderly_reboot"])
        self.assertIsNone(report["mode2_cycle"])
        self.assertEqual(report["primary_rx_exit_lines"], [371])

    def test_root85_early_reboot_ack_and_data_unmount_precede_panic(self):
        report = capture("root-85-data-inspect")
        self.assertFalse(report["orderly_reboot"])
        self.assertEqual(report["panic_lines"], [418])


if __name__ == "__main__":
    unittest.main()

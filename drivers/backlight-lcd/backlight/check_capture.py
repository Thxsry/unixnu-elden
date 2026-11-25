#!/usr/bin/env python3
"""Check AW99706 transitions and orderly reboot in one Elden USB capture."""

import argparse
import json
from pathlib import Path
import re


# The worker logs an ordinal, inspection, and result in that order. Other
# kernel and userland messages can be interleaved in the same capture.
ORDINAL = re.compile(r"ELDEN_LCD pm stage=4 status=0x0 ordinal=([01])\b")
SAMPLE = re.compile(
    r"ELDEN_LCD sample=(?:initial|settled) result=0 valid=0x1ff id=0x7 "
    r"mode=\S+ hi=(0x[0-9a-fA-F]{1,2}|0) lo=(0x[0-9a-fA-F]{1,2}|0) "
    r"config=(0x[0-9a-fA-F]{1,2}|0) open=0 short=0 flags=0\b"
)
OPERATION = re.compile(
    r"ELDEN_LCD mode=([12]) source=(initial|pm) op=(read|off|on) result=(-?\d+)\b"
    r"(?: level=(\d+) enabled=([01])\b)?"
)
BUS = re.compile(
    r"ELDEN_LCD bus busy=(0x[0-9a-fA-F]+|0) point=(\d+) "
    r"primary_irq=(0x[0-9a-fA-F]+|0) exit_irq=(0x[0-9a-fA-F]+|0) transfers=(\d+)\b"
)
SHUTDOWN = {
    "launchd": re.compile(r"\bcom\.apple\.xpc\.launchd\|[^\r\n]*<Notice>: boot-args ="),
    "ack": re.compile(r"\bELDEN ACK reboot-sync\b"),
    "request": re.compile(r"\bELDEN_USB: orderly reboot requested\b"),
    "sync": re.compile(r"\bsyncing disks\.\.\."),
    "data_unmount": re.compile(r"\bdisk\d+s\d+ unmounting volume Data,"),
    "system_unmount_end": re.compile(r"\bvfs_unmountall\(system\) end\b"),
    "reboot": re.compile(r"\bMACH Reboot\b"),
}
PANIC = re.compile(r"\bELDEN PANIC BEGIN\b|\bpanic\(cpu\b")


def audit(lines):
    boot_lines = []
    panic_lines = []
    shutdown = {}
    mode2_failures = []
    primary_rx_entry_refusals = []
    primary_rx_exit = []
    ordinal = None
    sample = None
    ready = None
    off = None
    cycle = None

    for number, line in enumerate(lines, 1):
        if "Darwin Kernel Version " in line:
            boot_lines.append(number)
        if PANIC.search(line):
            panic_lines.append(number)
        for step, pattern in SHUTDOWN.items():
            if step not in shutdown and pattern.search(line):
                shutdown[step] = number

        if match := BUS.search(line):
            busy, point, primary, exit_irq, transfers = match.groups()
            if (int(busy, 16), int(point), int(primary, 16), int(transfers)) == (0x40, 3, 0x80, 0):
                primary_rx_entry_refusals.append(number)
            if int(exit_irq, 16) & 0x80:
                primary_rx_exit.append(number)
        if "ack" in shutdown:
            continue
        if match := ORDINAL.search(line):
            ordinal = int(match[1])
            sample = None
        if "ELDEN_LCD sample=" in line:
            sample = None
            if match := SAMPLE.search(line):
                hi, lo, config = (int(field, 16) for field in match.groups())
                if config & 0x7f == 0x78:
                    sample = (((hi & 0xf) << 8) | lo, config >> 7)
        match = OPERATION.search(line)
        if not match:
            continue
        mode, source, operation, result, level, enabled = match.groups()
        if mode == "2" and result != "0":
            mode2_failures.append({"line": number, "operation": operation, "result": int(result)})
        if mode == "2" and result == "0" and level is not None:
            level, enabled = int(level), int(enabled)
            if operation == "read" and sample == (level, 1) and enabled == 1 and level > 0:
                ready = {"line": number, "level": level}
                off = None
            elif operation == "off":
                off = None
                if (ready and source == "pm" and ordinal == 0 and enabled == 0
                        and level == ready["level"] and sample == (level, 1)):
                    off = number
            elif operation == "on":
                if (off and source == "pm" and ordinal == 1 and enabled == 1
                        and level == ready["level"] and sample == (level, 0)):
                    cycle = {
                        "enabled_read_line": ready["line"],
                        "off_line": off,
                        "on_line": number,
                        "level": level,
                    }
                off = None
        elif operation in ("off", "on"):
            off = None
        ordinal = None
        sample = None

    shutdown_lines = [shutdown.get(step) for step in SHUTDOWN]
    ordered_shutdown = (
        all(line is not None for line in shutdown_lines)
        and all(before < after for before, after in zip(shutdown_lines, shutdown_lines[1:]))
        and not panic_lines
    )
    single_boot = len(boot_lines) == 1
    ordered_cycle = bool(
        single_boot and cycle and boot_lines[0] < cycle["enabled_read_line"]
    )
    if not ordered_cycle:
        cycle = None
    orderly_reboot = bool(
        single_boot and ordered_shutdown and boot_lines[0] < shutdown["launchd"]
    )
    verified = bool(
        cycle and orderly_reboot and shutdown["launchd"] < cycle["off_line"] < shutdown["ack"]
    )
    return {
        "verified_usb_evidence": verified,
        "physical_panel_observation": "required",
        "boot_lines": boot_lines,
        "mode2_cycle": cycle,
        "orderly_reboot": orderly_reboot,
        "shutdown_lines": shutdown,
        "panic_lines": panic_lines,
        "mode2_failures": mode2_failures,
        "primary_rx_entry_refusal_lines": primary_rx_entry_refusals,
        "primary_rx_exit_lines": primary_rx_exit,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("usb_log", type=Path, help="raw USB log for a single RAM boot")
    args = parser.parse_args()
    try:
        with args.usb_log.open(encoding="utf-8", errors="replace", newline="\n") as capture:
            report = audit(capture)
    except OSError as error:
        parser.error(str(error))
    print(json.dumps(report, indent=2))
    return 0 if report["verified_usb_evidence"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

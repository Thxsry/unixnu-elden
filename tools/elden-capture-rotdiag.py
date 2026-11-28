#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-side USB serial capture & summary tool for ROT_DIAG=1 builds.

Usage:
    python3 tools/elden-capture-rotdiag.py [--dev /dev/cu.usbmodemELDEN_XNU1] [--out logs/rotdiag] [--duration 0]

- Opens serial cleanly with O_RDONLY | O_NOCTTY (no termios reset / DTR glitch).
- Streams live rotation markers to stdout while saving the full raw serial log.
- On Ctrl-C (or after --duration seconds), sends `present-stats` to flush the
  1,024-entry kernel ELDEN-ROT-RING / ELDEN-ROT-EV trace + A830 telemetry,
  collects the trailing 2.5 s of output, and writes a structured summary.
"""

from __future__ import annotations

import argparse
import os
import re
import select
import signal
import sys
import time
from collections import Counter
from datetime import datetime


DEFAULT_DEV = "/dev/cu.usbmodemELDEN_XNU1"
LIVE_RE = re.compile(
    r"ELDEN-ROT-(?:DIAG|SNS|SUB|RET|DISP|RING|EV)|"
    r"ELDEN-A830-PRIO: set|"
    r"ELDEN-GPU-CLIENT:.*(?:rcb#|rsf#|rwus#|rwuc#|rcmp#|rdim#|rpt|rsh0|sched-)"
)


def send_console_cmd(dev: str, cmd: str) -> bool:
    try:
        fd = os.open(dev, os.O_WRONLY | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            os.write(fd, (cmd.rstrip("\r\n") + "\r\n").encode("utf-8"))
            return True
        finally:
            os.close(fd)
    except OSError as exc:
        print(f"[capture_rotdiag] WARN: failed to send '{cmd}': {exc}", file=sys.stderr)
        return False


def summarize(log_path: str, summary_path: str) -> str:
    counts: Counter[str] = Counter()
    max_wait_us = 0
    max_q2r_us = 0
    max_wus_us = 0
    orient_events: list[str] = []
    rpt_lines: list[str] = []
    sub_samples: list[str] = []

    with open(log_path, "r", errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\r\n")
            if "ELDEN-ROT-SNS:" in line:
                counts["SNS"] += 1
                orient_events.append(line)
            elif "ELDEN-ROT-SUB:" in line:
                counts["SUB"] += 1
                m = re.search(r"wait=(\d+)", line)
                if m:
                    max_wait_us = max(max_wait_us, int(m.group(1)))
                if len(sub_samples) < 25:
                    sub_samples.append(line)
            elif "ELDEN-ROT-RET:" in line:
                counts["RET"] += 1
                m = re.search(r"q2r=(\d+)", line)
                if m:
                    max_q2r_us = max(max_q2r_us, int(m.group(1)))
            elif "ELDEN-ROT-DISP:" in line:
                counts["DISP"] += 1
            elif "ELDEN-ROT-EV:" in line:
                counts["EV"] += 1
            elif "ELDEN-A830-PRIO: set" in line:
                counts["PRIO"] += 1
            elif "ELDEN-GPU-CLIENT:" in line:
                for tag in ("rcb#", "rsf#", "rwus#", "rwuc#", "rcmp#", "rdim#", "rpt", "rsh0"):
                    if tag in line:
                        counts[f"GPU_{tag}"] += 1
                if "rwus#" in line:
                    m = re.search(r"rwus#\d+\s+w(\d+)", line)
                    if m:
                        max_wus_us = max(max_wus_us, int(m.group(1)))
                if " rpt" in line or " rsh0" in line:
                    rpt_lines.append(line)

    out = [
        f"# ROT_DIAG Capture Summary ({os.path.basename(log_path)})",
        f"- Counts: {dict(sorted(counts.items()))}",
        f"- Max kernel submit wait: {max_wait_us / 1000.0:.2f} ms ({max_wait_us} us)",
        f"- Max kernel q2r (enqueue->retire): {max_q2r_us / 1000.0:.2f} ms ({max_q2r_us} us)",
        f"- Max client waitUntilScheduled: {max_wus_us / 1000.0:.2f} ms ({max_wus_us} us)",
        "",
        f"## Orientation transitions ({len(orient_events)}):",
        *orient_events[-20:],
        "",
        f"## Latest client PassTrace / IR3 shader stats (last 15 of {len(rpt_lines)}):",
        *rpt_lines[-15:],
        "",
        f"## Sample slow/throttled kernel submits (first {len(sub_samples)}):",
        *sub_samples,
        "",
    ]
    text = "\n".join(out)
    with open(summary_path, "w", encoding="utf-8") as sf:
        sf.write(text)
    return text


def main() -> int:
    ap = argparse.ArgumentParser(description="Capture ROT_DIAG USB serial logs")
    ap.add_argument("--dev", default=DEFAULT_DEV, help="USB serial device path")
    ap.add_argument("--out", default="", help="Output directory (defaults to ./logs/rotdiag-<timestamp>)")
    ap.add_argument("--duration", type=float, default=0.0, help="Auto-stop seconds (0 = wait for Ctrl-C)")
    ap.add_argument("--quiet", action="store_true", help="Do not echo live markers to stdout")
    args = ap.parse_args()

    ts = datetime.now().strftime("%Y%m%d-%H%M%S")
    out_dir = args.out or os.path.join("logs", f"rotdiag-{ts}")
    os.makedirs(out_dir, exist_ok=True)
    log_path = os.path.join(out_dir, "usb_rotdiag.log")
    summary_path = os.path.join(out_dir, "summary.txt")

    stop = {"flag": False}

    def on_sig(_sig, _frame):
        stop["flag"] = True

    signal.signal(signal.SIGINT, on_sig)
    signal.signal(signal.SIGTERM, on_sig)

    print(f"[capture_rotdiag] Waiting for {args.dev} -> {log_path}", flush=True)
    fd = -1
    while fd < 0 and not stop["flag"]:
        try:
            fd = os.open(args.dev, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError:
            time.sleep(0.25)
    if fd < 0:
        return 1

    print(
        "[capture_rotdiag] Connected! Rotate the tablet freely; press Ctrl-C when finished to flush ELDEN-ROT-RING.",
        flush=True,
    )
    start_t = time.monotonic()
    buf = b""
    flushed = False
    drain_until = None

    with open(log_path, "ab") as lf:
        while True:
            now = time.monotonic()
            if args.duration > 0 and not stop["flag"] and (now - start_t) >= args.duration:
                stop["flag"] = True
            if stop["flag"] and not flushed:
                flushed = True
                print("\n[capture_rotdiag] Sending `present-stats` to flush 1024-entry ELDEN-ROT-RING...", flush=True)
                send_console_cmd(args.dev, "present-stats")
                drain_until = now + 2.5
            if drain_until is not None and now >= drain_until:
                break

            rlist, _, _ = select.select([fd], [], [], 0.1)
            if not rlist:
                continue
            try:
                chunk = os.read(fd, 16384)
            except OSError:
                time.sleep(0.05)
                continue
            if not chunk:
                time.sleep(0.05)
                continue

            lf.write(chunk)
            lf.flush()
            buf += chunk
            while b"\n" in buf:
                line_b, buf = buf.split(b"\n", 1)
                if not args.quiet:
                    line = line_b.decode("utf-8", errors="replace").rstrip("\r")
                    if LIVE_RE.search(line):
                        print(line, flush=True)

    os.close(fd)
    text = summarize(log_path, summary_path)
    print(f"\n[capture_rotdiag] Saved raw log: {log_path}")
    print(f"[capture_rotdiag] Saved summary: {summary_path}\n")
    print(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

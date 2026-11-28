#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Automated 4-orientation Lock Screen + Home Screen rotation test with burst /shot capture.

Sends `hid orient 0|1|2|3|off` via short O_WRONLY writes to the USB console device
(safe to run alongside an O_RDONLY serial logger like tools/elden-capture-rotdiag.py),
captures rapid burst PNGs across each orientation change, and flushes `present-stats`.
"""

from __future__ import annotations

import argparse
import json
import os
import time
import urllib.request
from pathlib import Path


DEFAULT_DEV = "/dev/cu.usbmodemELDEN_XNU1"


def send_cmd(dev: str, cmd: str) -> None:
    fd = os.open(dev, os.O_WRONLY | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        os.write(fd, (cmd.rstrip("\r\n") + "\r\n").encode("utf-8"))
    finally:
        os.close(fd)


def http_get(host: str, port: int, token: str, path: str, timeout: float = 5.0):
    headers = {"X-Token": token} if token else {}
    req = urllib.request.Request(f"http://{host}:{port}{path}", headers=headers)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.status, resp.read()


def wait_http(host: str, port: int, token: str, timeout: float = 90.0) -> str:
    deadline = time.monotonic() + timeout
    last_err = ""
    while time.monotonic() < deadline:
        try:
            st, body = http_get(host, port, token, "/hwstatus", timeout=3.0)
            if st == 200:
                return body.decode("utf-8", "replace")
        except Exception as exc:
            last_err = str(exc)
        time.sleep(1.5)
    raise RuntimeError(f"Timed out waiting for /hwstatus: {last_err}")


def take_shot(host: str, port: int, token: str, out_path: Path, div: int = 3) -> float:
    t0 = time.monotonic()
    st, data = http_get(host, port, token, f"/shot?div={div}&fmt=png", timeout=8.0)
    if st != 200 or not data.startswith(b"\x89PNG"):
        raise RuntimeError(f"bad /shot response: status={st} len={len(data)}")
    out_path.write_bytes(data)
    return (time.monotonic() - t0) * 1000.0


def run_transition(
    dev: str,
    host: str,
    port: int,
    token: str,
    out_dir: Path,
    events: list,
    label: str,
    orient: int,
    burst: int,
    settle: float,
    div: int,
) -> None:
    t_cmd = time.monotonic()
    send_cmd(dev, f"hid orient {orient}")
    rec = {"label": label, "orient": orient, "t_cmd_wall": time.time(), "frames": []}
    print(f"[rot] {label}: sent `hid orient {orient}`", flush=True)
    for i in range(burst):
        rel_ms = (time.monotonic() - t_cmd) * 1000.0
        fname = f"{label}_f{i:02d}.png"
        try:
            shot_ms = take_shot(host, port, token, out_dir / fname, div=div)
            rec["frames"].append({"file": fname, "t_rel_ms": round(rel_ms, 1), "shot_ms": round(shot_ms, 1)})
            print(f"  burst {fname} @ +{rel_ms:.0f}ms (fetch {shot_ms:.0f}ms)", flush=True)
        except Exception as exc:
            rec["frames"].append({"file": fname, "t_rel_ms": round(rel_ms, 1), "err": str(exc)})
            print(f"  burst {fname} ERR @ +{rel_ms:.0f}ms: {exc}", flush=True)
        elapsed_step = (time.monotonic() - t_cmd) * 1000.0 - rel_ms
        if elapsed_step < 160.0:
            time.sleep((160.0 - elapsed_step) / 1000.0)
    if settle > 0:
        time.sleep(settle)
    steady_name = f"{label}_steady.png"
    try:
        shot_ms = take_shot(host, port, token, out_dir / steady_name, div=div)
        rec["steady"] = {"file": steady_name, "shot_ms": round(shot_ms, 1)}
        print(f"  steady {steady_name} ({shot_ms:.0f}ms)", flush=True)
    except Exception as exc:
        rec["steady"] = {"file": steady_name, "err": str(exc)}
    events.append(rec)


def main() -> int:
    ap = argparse.ArgumentParser(description="Automated 4-orientation Lock/Home Screen rotation test")
    ap.add_argument("--dev", default=DEFAULT_DEV, help="USB serial device path")
    ap.add_argument("--host", required=True, help="Device IP or hostname (appinstd HTTP)")
    ap.add_argument("--port", type=int, default=8080, help="appinstd HTTP port (default 8080)")
    ap.add_argument("--token", default=os.environ.get("ELDEN_APPINSTD_TOKEN", ""), help="X-Token header")
    ap.add_argument("--out", required=True, help="Output directory for screenshots & timing.json")
    ap.add_argument("--div", type=int, default=3, help="Downscale divisor for /shot (default 3)")
    ap.add_argument("--skip-home", action="store_true")
    args = ap.parse_args()

    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    events: list = []

    print("[rot] Waiting for /hwstatus...", flush=True)
    hw = wait_http(args.host, args.port, args.token, 90.0)
    (out_dir / "hwstatus.txt").write_text(hw, encoding="utf-8")
    print(f"[rot] /hwstatus OK ({len(hw)} bytes)", flush=True)
    time.sleep(3.0)

    send_cmd(args.dev, "hid orient 0")
    time.sleep(2.5)
    take_shot(args.host, args.port, args.token, out_dir / "ls_0_initial.png", div=args.div)
    print("[rot] Captured ls_0_initial.png", flush=True)

    run_transition(args.dev, args.host, args.port, args.token, out_dir, events, "ls_0to3", 3, 9, 1.5, args.div)
    run_transition(args.dev, args.host, args.port, args.token, out_dir, events, "ls_3to0", 0, 9, 1.5, args.div)
    run_transition(args.dev, args.host, args.port, args.token, out_dir, events, "ls_0to1", 1, 5, 1.5, args.div)
    run_transition(args.dev, args.host, args.port, args.token, out_dir, events, "ls_1to2", 2, 5, 1.5, args.div)
    run_transition(args.dev, args.host, args.port, args.token, out_dir, events, "ls_2to0", 0, 5, 1.5, args.div)

    if not args.skip_home:
        print("[rot] Unlocking to Home Screen...", flush=True)
        send_cmd(args.dev, "hid key home")
        time.sleep(1.0)
        send_cmd(args.dev, "hid key home")
        time.sleep(2.5)
        take_shot(args.host, args.port, args.token, out_dir / "hs_0_initial.png", div=args.div)

        run_transition(args.dev, args.host, args.port, args.token, out_dir, events, "hs_0to3", 3, 8, 1.5, args.div)
        run_transition(args.dev, args.host, args.port, args.token, out_dir, events, "hs_3to0", 0, 8, 1.5, args.div)
        run_transition(args.dev, args.host, args.port, args.token, out_dir, events, "hs_0to1", 1, 4, 1.5, args.div)
        run_transition(args.dev, args.host, args.port, args.token, out_dir, events, "hs_1to2", 2, 4, 1.5, args.div)

    send_cmd(args.dev, "hid orient off")
    time.sleep(1.5)
    send_cmd(args.dev, "present-stats")
    time.sleep(3.0)

    (out_dir / "timing.json").write_text(json.dumps(events, indent=2), encoding="utf-8")
    print(f"[rot] Done! Saved {len(events)} transitions to {out_dir}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Comprehensive Daily-Driver Readiness & Stability Audit for Elden (TB322FC / iPadOS 27.2.1).

Exercises 14 end-to-end subsystem categories on live hardware and generates:
  - Structured JSON report (report.json)
  - Categorized Markdown report with P0/P1/P2 findings (REPORT.md)
  - Archived screenshots, camera photos, telemetry snapshots, and full USB serial log (usb.log)

Usage:
  python3 tools/daily_driver_audit.py --out-dir /path/to/logs/r38-daily-audit
  python3 tools/daily_driver_audit.py --host 192.0.2.10 --token <TOKEN> --no-serial
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import math
import os
import re
import select
import statistics
import subprocess
import sys
import tempfile
import termios
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any


@dataclass
class CheckResult:
    category: str
    name: str
    status: str  # PASS | WARN | FAIL | INFO
    summary: str
    severity: str = ""  # P0 | P1 | P2 | LIMITATION
    details: dict[str, Any] = field(default_factory=dict)


class SerialConsole:
    """Clean, thread-safe USB CDC serial capture & command sender with guaranteed teardown."""

    def __init__(self, port: str, log_path: Path):
        self.port = port
        self.log_path = log_path
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self._thread: threading.Thread | None = None
        self.attached = False

    def start(self) -> bool:
        if not self.port or not os.path.exists(self.port):
            return False
        self.log_path.parent.mkdir(parents=True, exist_ok=True)
        self._thread = threading.Thread(target=self._reader_loop, name="elden-usb-logger", daemon=True)
        self._thread.start()
        for _ in range(20):
            if self.attached:
                return True
            time.sleep(0.05)
        return self.attached

    def _reader_loop(self) -> None:
        with self.log_path.open("ab", buffering=0) as out:
            while not self._stop.is_set():
                if not os.path.exists(self.port):
                    self.attached = False
                    time.sleep(0.15)
                    continue
                fd = -1
                try:
                    fd = os.open(self.port, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
                    attrs = termios.tcgetattr(fd)
                    attrs[2] |= termios.CLOCAL | termios.CREAD
                    attrs[3] &= ~(termios.ICANON | termios.ECHO | termios.ECHOE | termios.ISIG)
                    termios.tcsetattr(fd, termios.TCSANOW, attrs)
                    self.attached = True
                    while not self._stop.is_set():
                        r, _, _ = select.select([fd], [], [], 0.25)
                        if r:
                            chunk = os.read(fd, 65536)
                            if not chunk:
                                break
                            out.write(chunk)
                        elif not os.path.exists(self.port):
                            break
                except OSError:
                    time.sleep(0.2)
                finally:
                    self.attached = False
                    if fd >= 0:
                        try:
                            os.close(fd)
                        except OSError:
                            pass

    def send(self, cmd: str) -> bool:
        if not self.port or not os.path.exists(self.port):
            return False
        with self._lock:
            fd = -1
            try:
                fd = os.open(self.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                attrs = termios.tcgetattr(fd)
                attrs[2] |= termios.CLOCAL | termios.CREAD
                attrs[3] &= ~(termios.ICANON | termios.ECHO | termios.ECHOE | termios.ISIG)
                termios.tcsetattr(fd, termios.TCSANOW, attrs)
                os.write(fd, f"\n{cmd}\n".encode("ascii"))
                return True
            except OSError:
                return False
            finally:
                if fd >= 0:
                    try:
                        os.close(fd)
                    except OSError:
                        pass

    def line_count(self) -> int:
        if not self.log_path.exists():
            return 0
        return len(self.log_path.read_text(errors="replace").splitlines())

    def read_lines_since(self, start_line: int) -> list[str]:
        if not self.log_path.exists():
            return []
        lines = self.log_path.read_text(errors="replace").splitlines()
        return lines[start_line:]

    def stop(self) -> None:
        self._stop.set()
        if self._thread:
            self._thread.join(timeout=2.0)


class DeviceClient:
    """Authenticated HTTP client for unixnu-appinstd."""

    def __init__(self, host: str, port: int, token: str):
        self.host = host
        self.base = f"http://{host}:{port}"
        self.token = token

    def request(
        self,
        path: str,
        *,
        method: str = "GET",
        auth: bool = True,
        token_override: str | None = None,
        body: bytes | None = None,
        timeout: float = 20.0,
    ) -> tuple[int, bytes, dict[str, str], float]:
        t0 = time.monotonic()
        req = urllib.request.Request(self.base + path, data=body, method=method)
        if auth:
            tok = token_override if token_override is not None else self.token
            req.add_header("Authorization", f"Bearer {tok}")
        if body is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                data = resp.read()
                return resp.status, data, dict(resp.headers), time.monotonic() - t0
        except urllib.error.HTTPError as e:
            return e.code, e.read(), dict(e.headers), time.monotonic() - t0
        except Exception as e:
            return 0, str(e).encode("utf-8"), {}, time.monotonic() - t0

    def get_json(self, path: str, *, auth: bool = True, timeout: float = 20.0) -> tuple[int, Any, float]:
        st, data, _, dt = self.request(path, auth=auth, timeout=timeout)
        try:
            return st, json.loads(data.decode("utf-8", errors="replace")), dt
        except Exception:
            return st, {"raw": data.decode("utf-8", errors="replace")[:400]}, dt

    def post_input(self, cmd: str, serial: SerialConsole | None = None) -> tuple[bool, str]:
        if serial and serial.attached:
            ok = serial.send(cmd)
            if ok:
                return True, "serial"
        q = urllib.parse.urlencode({"cmd": cmd})
        st, data, _, _ = self.request(f"/input?{q}", method="POST", body=b"", timeout=15.0)
        return (st == 200), f"http:{st}:{data.decode(errors='replace')[:80]}"


def analyze_jpeg(path: Path) -> dict[str, Any]:
    """Decode JPEG using macOS sips -> PPM (zero third-party deps) to measure luminance, variance, and dimensions."""
    info: dict[str, Any] = {"bytes": path.stat().st_size if path.exists() else 0, "valid_jpeg": False}
    if not path.exists() or info["bytes"] < 512:
        return info
    raw = path.read_bytes()
    if raw[:2] != b"\xff\xd8":
        return info
    info["valid_jpeg"] = True
    try:
        with tempfile.TemporaryDirectory(prefix="elden-img-") as td:
            # Downscale to 120px wide BMP/PPM via sips for fast stdlib luminance stats
            out_bmp = Path(td) / "small.bmp"
            r = subprocess.run(
                ["sips", "-g", "pixelWidth", "-g", "pixelHeight", str(path)],
                capture_output=True, text=True, timeout=10,
            )
            wm = re.search(r"pixelWidth:\s*(\d+)", r.stdout)
            hm = re.search(r"pixelHeight:\s*(\d+)", r.stdout)
            if wm and hm:
                info["width"] = int(wm.group(1))
                info["height"] = int(hm.group(1))
            subprocess.run(
                ["sips", "-Z", "120", "-s", "format", "bmp", str(path), "--out", str(out_bmp)],
                capture_output=True, check=True, timeout=10,
            )
            bmp = out_bmp.read_bytes()
            if len(bmp) > 54 and bmp[:2] == b"BM":
                pix_off = int.from_bytes(bmp[10:14], "little")
                bpp = int.from_bytes(bmp[28:30], "little")
                w = int.from_bytes(bmp[18:22], "little", signed=True)
                h = abs(int.from_bytes(bmp[22:26], "little", signed=True))
                step = max(1, bpp // 8)
                lums = []
                # Sample RGB bytes
                stride = ((w * step + 3) // 4) * 4
                for y in range(h):
                    row = bmp[pix_off + y * stride : pix_off + y * stride + w * step]
                    for x in range(0, len(row) - 2, step):
                        b, g, r_ch = row[x], row[x + 1], row[x + 2]
                        lums.append(0.114 * b + 0.587 * g + 0.299 * r_ch)
                if lums:
                    mean = sum(lums) / len(lums)
                    var = sum((v - mean) ** 2 for v in lums) / len(lums)
                    std = math.sqrt(var)
                    dark_frac = sum(1 for v in lums if v < 12.0) / len(lums)
                    bright_frac = sum(1 for v in lums if v > 243.0) / len(lums)
                    info.update({
                        "mean_luma": round(mean, 2),
                        "std_luma": round(std, 2),
                        "dark_frac": round(dark_frac, 4),
                        "bright_frac": round(bright_frac, 4),
                        "sample_pixels": len(lums),
                        "_lums": lums,
                    })
    except Exception as e:
        info["decode_err"] = str(e)
    return info


def image_mae(a: dict[str, Any], b: dict[str, Any]) -> float | None:
    la, lb = a.get("_lums"), b.get("_lums")
    if not la or not lb or len(la) != len(lb):
        return None
    return round(sum(abs(x - y) for x, y in zip(la, lb)) / len(la), 2)


def strip_private_img(d: dict[str, Any]) -> dict[str, Any]:
    return {k: v for k, v in d.items() if not k.startswith("_")}


def parse_kv_pairs(line: str) -> dict[str, str]:
    return dict(re.findall(r"([A-Za-z0-9_.-]+)=([^\s]+)", line))


class DailyDriverAudit:
    def __init__(self, client: DeviceClient, serial: SerialConsole | None, out_dir: Path, sleep_cycles: int):
        self.client = client
        self.serial = serial
        self.out_dir = out_dir
        self.sleep_cycles = sleep_cycles
        self.checks: list[CheckResult] = []
        self.pid_baseline: dict[str, list[int]] = {}
        self.mem_before: dict[str, Any] = {}
        self.mem_after: dict[str, Any] = {}
        self.t_start = time.time()

    def add(self, category: str, name: str, status: str, summary: str, severity: str = "", **details: Any) -> CheckResult:
        c = CheckResult(category=category, name=name, status=status, summary=summary, severity=severity, details=details)
        self.checks.append(c)
        tag = {"PASS": "[PASS]", "WARN": "[WARN]", "FAIL": "[FAIL]", "INFO": "[INFO]"}.get(status, f"[{status}]")
        sev = f" ({severity})" if severity else ""
        print(f"{tag}{sev} {category} / {name}: {summary}", flush=True)
        return c

    def _screen_is_on(self) -> bool:
        st_cb, cb, _ = self.client.get_json("/cbstatus", timeout=5.0)
        if st_cb == 200 and isinstance(cb, dict):
            nits = (cb.get("ioreg") or {}).get("brightness-nits")
            if isinstance(nits, (int, float)):
                return nits > 0
        return True

    def _ensure_awake(self) -> bool:
        """Ensure device is reachable AND display is actually awake (Wi-Fi answers 200 even in dark standby)."""
        st, _, _ = self.client.get_json("/health", auth=False, timeout=4.0)
        if st == 200 and self._screen_is_on():
            return True
        if self.serial and self.serial.attached:
            print("Device sleeping or screen dark; sending wake (hid key power)...", flush=True)
            self.serial.send("hid key power")
            for _ in range(15):
                time.sleep(1.0)
                st, _, _ = self.client.get_json("/health", auth=False, timeout=3.0)
                if st == 200 and self._screen_is_on():
                    time.sleep(1.5)
                    return True
        return st == 200

    def _snapshot_pids(self) -> dict[str, list[int]]:
        st, mem, _ = self.client.get_json("/mem?limit=200", timeout=15.0)
        if st != 200 or not isinstance(mem, dict):
            return {}
        watch = (
            "backboardd", "SpringBoard", "bluetoothd", "cameracaptured",
            "fairplayd.A2", "akd", "adid", "fairplaydeviceidentityd",
            "MercuryPosterExtension", "PosterBoard", "unixnu-appinstd", "audiomxd",
            "wifid", "locationd",
        )
        out: dict[str, list[int]] = {k: [] for k in watch}
        for p in mem.get("procs", []):
            name = p.get("name", "")
            if name in out:
                out[name].append(int(p.get("pid", 0)))
        # Any low-RSS daemon outside top-200: query specifically by name so there are zero cutoff false positives.
        for name in watch:
            if not out[name]:
                st_n, mn, _ = self.client.get_json(f"/mem?name={urllib.parse.quote(name)}&limit=10", timeout=10.0)
                if st_n == 200 and isinstance(mn, dict):
                    for p in mn.get("procs", []):
                        if p.get("name") == name:
                            out[name].append(int(p.get("pid", 0)))
        for k in out:
            out[k].sort()
        return out

    # ------------------------------------------------------------------
    # Category 1: Security & Auth Hardening
    # ------------------------------------------------------------------
    def test_security_auth(self) -> None:
        cat = "01-Security"
        st, data, dt = self.client.get_json("/health", auth=False)
        self.add(
            cat, "health_endpoint",
            "PASS" if st == 200 and data.get("ok") else "FAIL",
            f"GET /health -> HTTP {st} ({dt*1000:.0f} ms)",
            severity="" if st == 200 else "P0",
        )

        # Verify /token leak is eliminated
        st_tok, body_tok, _, _ = self.client.request("/token", auth=False)
        leaked = st_tok == 200 and len(body_tok) > 4
        self.add(
            cat, "no_token_leak",
            "FAIL" if leaked else "PASS",
            f"GET /token (unauth) -> HTTP {st_tok} (no leak)" if not leaked else f"TOKEN LEAK HTTP {st_tok}!",
            severity="P0" if leaked else "",
        )

        # All sensitive routes MUST reject missing auth and wrong bearer token with 401
        sensitive = [
            ("GET", "/fairplay"), ("GET", "/hwstatus"), ("GET", "/mem"), ("GET", "/apps"),
            ("GET", "/shot"), ("GET", "/klog"), ("GET", "/pm"), ("GET", "/haptics"),
            ("GET", "/cam/devices"), ("GET", "/cam/snap?sensor=rear"), ("GET", "/cbstatus"),
            ("POST", "/input?cmd=noop"), ("POST", "/pm?cmd=noop"),
        ]
        bad_unauth = []
        for method, path in sensitive:
            st_u, _, _, _ = self.client.request(path, method=method, auth=False, body=b"" if method == "POST" else None)
            if st_u != 401:
                bad_unauth.append(f"{method} {path}={st_u}")
        st_wrong, _, _, _ = self.client.request("/fairplay", auth=True, token_override="wrong_token_invalid_000")
        if st_wrong != 401:
            bad_unauth.append(f"wrong_bearer={st_wrong}")

        self.add(
            cat, "bearer_auth_enforcement",
            "PASS" if not bad_unauth else "FAIL",
            f"All {len(sensitive)} sensitive endpoints + wrong-token rejected with 401"
            if not bad_unauth else f"Auth bypass detected: {', '.join(bad_unauth)}",
            severity="P0" if bad_unauth else "",
            failed=bad_unauth,
        )

    # ------------------------------------------------------------------
    # Category 2 & 3: FairPlay, Crypto & Apple Services Readiness
    # ------------------------------------------------------------------
    def test_fairplay_crypto(self) -> None:
        cat = "02-FairPlay"
        # Right after cold boot, launchd may spawn fairplaydeviceidentityd and invoke
        # nonce_0x8a4 on demand slightly later (~90s post-boot). Poll up to 35s (7 x 5s)
        # so an early check never false-fails while still catching any real regression.
        st, fp, _ = self.client.get_json("/fairplay")
        if st != 200 or not isinstance(fp, dict) or not fp.get("ok"):
            (self.out_dir / "fairplay.json").write_text(json.dumps(fp, indent=2) + "\n")
            self.add(cat, "fairplay_api", "FAIL", f"GET /fairplay failed (HTTP {st})", severity="P0")
            return

        waited_s = 0
        for attempt in range(8):
            diag = fp.get("diag", {})
            daemons = fp.get("daemons", {})
            running = {k: [d["pid"] for d in v] for k, v in daemons.items() if k != "fairplayd"}
            missing_daemons = [k for k, pids in running.items() if not pids]
            aes_ok = (
                diag.get("aes_registered") == 1
                and diag.get("fairplay_0x899_uses", 0) >= 1
                and diag.get("fairplay_0x89c_uses", 0) >= 1
                and diag.get("nonce_0x8a4_uses", 0) >= 1
            )
            if (aes_ok and not missing_daemons) or attempt == 7:
                break
            time.sleep(5.0)
            waited_s += 5
            st_retry, fp_retry, _ = self.client.get_json("/fairplay")
            if st_retry == 200 and isinstance(fp_retry, dict) and fp_retry.get("ok"):
                fp = fp_retry

        (self.out_dir / "fairplay.json").write_text(json.dumps(fp, indent=2) + "\n")
        diag = fp.get("diag", {})
        daemons = fp.get("daemons", {})
        hist = fp.get("unsupported_hist", {})
        running = {k: [d["pid"] for d in v] for k, v in daemons.items() if k != "fairplayd"}
        missing_daemons = [k for k, pids in running.items() if not pids]

        aes_ok = (
            diag.get("aes_registered") == 1
            and diag.get("fairplay_0x899_uses", 0) >= 1
            and diag.get("fairplay_0x89c_uses", 0) >= 1
            and diag.get("nonce_0x8a4_uses", 0) >= 1
        )
        wait_note = f" (settled after +{waited_s}s)" if waited_s else ""
        self.add(
            cat, "software_aes_uid0_keys",
            "PASS" if aes_ok else "FAIL",
            f"aes_registered={diag.get('aes_registered')} completed={diag.get('completed')} "
            f"0x899={diag.get('fairplay_0x899_uses')} 0x89c={diag.get('fairplay_0x89c_uses')} "
            f"0x8a4={diag.get('nonce_0x8a4_uses')}{wait_note}",
            severity="" if aes_ok else "P1",
            diag=diag,
            waited_s=waited_s,
        )

        self.add(
            cat, "fairplay_daemons_alive",
            "PASS" if not missing_daemons else "FAIL",
            f"All 4 daemons running ({running}), vmm_hide_hits={diag.get('vmm_hide_hits')}{wait_note}"
            if not missing_daemons else f"Missing daemons: {missing_daemons}",
            severity="" if not missing_daemons else "P1",
            daemons=running,
        )

        unexpected_sel = {k: v for k, v in hist.items() if k.lower() != "0xbb8"}
        if unexpected_sel:
            self.add(
                cat, "fairplay_unsupported_selectors", "WARN",
                f"Unexpected unsupported AES selectors observed: {unexpected_sel} (plus 0xbb8={hist.get('0xbb8', 0)})",
                severity="P2", unsupported_hist=hist,
            )
        else:
            self.add(
                cat, "fairplay_hw_descrambler_limit", "WARN",
                f"Only stock-refused Apple Silicon HW descrambler 0xbb8 ({hist.get('0xbb8', 0)} hits) remains unsupported; "
                "DRM/Apple ID/App Store FairPlay signing cannot use hardware descrambler on non-Apple SoC.",
                severity="LIMITATION", unsupported_hist=hist,
            )

    # ------------------------------------------------------------------
    # Category 4: Display, CoreBrightness, 120 Hz ProMotion & Rotation
    # ------------------------------------------------------------------
    def test_display_120hz_rotation(self) -> None:
        cat = "03-Display-120Hz"
        # 4a. CoreBrightness LCD check
        st_cb, cb, _ = self.client.get_json("/cbstatus")
        (self.out_dir / "cbstatus.json").write_text(json.dumps(cb, indent=2) + "\n")
        if st_cb == 200 and isinstance(cb, dict):
            self.add(
                cat, "corebrightness_status", "PASS",
                f"CoreBrightness reachable: {json.dumps(cb)[:160]}",
                cbstatus=cb,
            )
        else:
            self.add(cat, "corebrightness_status", "WARN", f"GET /cbstatus -> HTTP {st_cb}", severity="P2")

        # 4b. Landscape Lock Screen visual capture
        st1, b1, _, dt1 = self.client.request("/shot")
        p_lock = self.out_dir / "01_lock_land.jpg"
        if st1 == 200:
            p_lock.write_bytes(b1)
        a_lock = analyze_jpeg(p_lock)
        lock_ok = (
            a_lock.get("valid_jpeg")
            and a_lock.get("width") == 1904
            and a_lock.get("height") == 3040
            and a_lock.get("std_luma", 0) > 15.0
            and a_lock.get("dark_frac", 1.0) < 0.85
        )
        self.add(
            cat, "landscape_lock_render",
            "PASS" if lock_ok else "FAIL",
            f"1904x3040 JPEG {a_lock['bytes']:,} B ({dt1*1000:.0f} ms), mean={a_lock.get('mean_luma')}, "
            f"std={a_lock.get('std_luma')}, dark={a_lock.get('dark_frac')}",
            severity="" if lock_ok else "P0",
            **strip_private_img(a_lock),
        )

        # 4c. Unlock Lock Screen -> Home Screen reliably regardless of current orientation
        # (`hid key home` x2 always unlocks to Home Screen on both Portrait and Landscape).
        p_home = self.out_dir / "02_home_land.jpg"
        unlocked = False
        a_home: dict[str, Any] = {}
        mae_unlock: float | None = None
        for unlock_seq in (
            ("hid key home", "hid key home"),
            ("hid swipe 32600 16000 10000 16000 120",),
            ("hid swipe 16000 32600 16000 10000 120",),
        ):
            for cmd in unlock_seq:
                self.client.post_input(cmd, self.serial)
                time.sleep(0.8)
            time.sleep(1.8)
            st2, b2, _, _ = self.client.request("/shot")
            if st2 == 200:
                p_home.write_bytes(b2)
                a_home = analyze_jpeg(p_home)
                mae_unlock = image_mae(a_lock, a_home)
                if mae_unlock is not None and mae_unlock > 6.0:
                    unlocked = True
                    break

        self.add(
            cat, "unlock_to_home_gesture",
            "PASS" if unlocked else "WARN",
            f"Unlocked cleanly (MAE={mae_unlock}, home={a_home.get('bytes', 0):,} B, std={a_home.get('std_luma')})"
            if unlocked else f"Screen unchanged after unlock swipes (MAE={mae_unlock}; passcode or already home?)",
            severity="" if unlocked else "P2",
            mae=mae_unlock,
            home=strip_private_img(a_home),
        )

        # 4d. Multi-swipe 120 Hz fluidity & present-stats
        ln_before = self.serial.line_count() if self.serial else 0
        for swipe_cmd in (
            "hid swipe 16000 26000 16000 6000 120",
            "hid swipe 16000 6000 16000 26000 120",
            "hid swipe 16000 26000 16000 6000 120",
        ):
            self.client.post_input(swipe_cmd, self.serial)
            time.sleep(0.75)
        time.sleep(0.8)
        if self.serial and self.serial.attached:
            self.serial.send("present-stats")
            time.sleep(1.5)
            new_lines = self.serial.read_lines_since(ln_before)
            self._audit_present_stats(cat, new_lines)
        else:
            self.add(cat, "present_stats_120hz", "INFO", "Skipped detailed present-stats (no USB serial attached)")

        # 4e. Dynamic Orientation Rotation: Portrait (0) -> Landscape (3) -> Restore real accelerometer (off)
        self.client.post_input("hid orient 0", self.serial)
        time.sleep(2.5)
        st_p, b_p, _, _ = self.client.request("/shot")
        p_port = self.out_dir / "03_portrait.jpg"
        if st_p == 200:
            p_port.write_bytes(b_p)
        a_port = analyze_jpeg(p_port)
        mae_rot = image_mae(a_home if a_home.get("_lums") else a_lock, a_port)

        self.client.post_input("hid orient 3", self.serial)
        time.sleep(2.5)
        st_r, b_r, _, _ = self.client.request("/shot")
        p_rest = self.out_dir / "04_land_restored.jpg"
        if st_r == 200:
            p_rest.write_bytes(b_r)
        a_rest = analyze_jpeg(p_rest)
        mae_back = image_mae(a_port, a_rest)
        # Restore real accelerometer orientation
        self.client.post_input("hid orient off", self.serial)
        time.sleep(1.0)

        rot_ok = (
            a_port.get("valid_jpeg") and a_rest.get("valid_jpeg")
            and a_port.get("std_luma", 0) > 15.0 and a_rest.get("std_luma", 0) > 15.0
            and ((mae_rot or 0) > 3.0 or (mae_back or 0) > 3.0)
        )
        self.add(
            cat, "dynamic_rotation_land_port_land",
            "PASS" if rot_ok else "WARN",
            f"Portrait(0)={a_port.get('bytes', 0):,} B (MAE={mae_rot}), Landscape(3)={a_rest.get('bytes', 0):,} B (MAE={mae_back})",
            severity="" if rot_ok else "P1",
            mae_to_portrait=mae_rot, mae_back=mae_back,
        )

        # 4f. ALS auto-brightness response (low lux -> high lux -> restore real ALS)
        self.client.post_input("hid als 5", self.serial)
        time.sleep(1.8)
        _, cb_low, _ = self.client.get_json("/cbstatus")
        self.client.post_input("hid als 1200", self.serial)
        time.sleep(1.8)
        _, cb_high, _ = self.client.get_json("/cbstatus")
        self.client.post_input("hid als -1", self.serial)
        time.sleep(0.5)
        nits_low = float(((cb_low or {}).get("ioreg") or {}).get("DisplayBrightness", {}).get("Nits", -1.0))
        nits_high = float(((cb_high or {}).get("ioreg") or {}).get("DisplayBrightness", {}).get("Nits", -1.0))
        als_ok = nits_low >= 0 and nits_high > nits_low + 0.5
        self.add(
            cat, "als_brightness_response", "PASS" if als_ok else "WARN",
            f"ALS override 5->1200 lux + restored (-1): brightness {nits_low:.2f} -> {nits_high:.2f} nits",
            severity="" if als_ok else "P2",
            nits_low=nits_low, nits_high=nits_high,
        )

    def _audit_present_stats(self, cat: str, lines: list[str]) -> None:
        perf = [l for l in lines if l.startswith("ELDEN-A830-PERF:")]
        direct = [l for l in lines if l.startswith("ELDEN-DIRECT:")]
        dflip = [l for l in lines if l.startswith("ELDEN-DFLIP:")]
        dflip2 = [l for l in lines if l.startswith("ELDEN-DFLIP-2:")]
        mfail = [l for l in lines if l.startswith("ELDEN-METAL-MFAIL:")]
        mclients = [l for l in lines if l.startswith("ELDEN-METAL-CLIENT:")]
        mtext = [l for l in lines if l.startswith("ELDEN-METAL-TEXT:")]
        swaps = [l for l in lines if l.startswith("ELDEN-SWAP:")]
        vsync = [l for l in lines if l.startswith("ELDEN-VSYNC-IRQ: tick")]

        if dflip and dflip2 and direct:
            kv_df = parse_kv_pairs(dflip[-1])
            kv_df2 = parse_kv_pairs(dflip2[-1])
            kv_dir = parse_kv_pairs(direct[-1])
            replays = int(kv_df2.get("replays", "0"))
            overdue = int(kv_df2.get("latch-overdue", "0"))
            copy_fail = int(kv_df.get("copy-fail", "0"))
            map_fail = int(kv_dir.get("map-failures", "0"))
            fence_waits = int(kv_dir.get("fence-waits", "0"))
            fence_over8 = int(kv_dir.get("fence-over-8ms", "0"))
            over8_pct = (100.0 * fence_over8 / fence_waits) if fence_waits else 0.0

            # Compute swap GPU/latch/dt stats
            gpu_us, flip_us, at_us = [], [], []
            for s in swaps:
                kv = parse_kv_pairs(s)
                if "gpu" in kv and "at" in kv:
                    gpu_us.append(int(kv["gpu"]))
                    flip_us.append(int(kv["flip"]))
                    at_us.append(int(kv["at"]))
            dts = [at_us[i] - at_us[i - 1] for i in range(1, len(at_us)) if 0 < at_us[i] - at_us[i - 1] < 50000]
            p50_gpu = int(statistics.median(gpu_us)) if gpu_us else 0
            p95_gpu = int(sorted(gpu_us)[int(len(gpu_us) * 0.95)]) if gpu_us else 0
            p50_dt = int(statistics.median(dts)) if dts else 0
            hz = round(1_000_000.0 / p50_dt, 1) if p50_dt > 0 else 0.0

            ok = replays == 0 and overdue == 0 and copy_fail == 0 and map_fail == 0
            status = "PASS" if (ok and over8_pct < 15.0) else ("WARN" if ok else "FAIL")
            self.add(
                cat, "120hz_direct_flip_pacing", status,
                f"direct={kv_df.get('direct')} replays={replays} overdue={overdue} "
                f"over8ms={fence_over8}/{fence_waits} ({over8_pct:.1f}%) "
                f"swap_gpu p50={p50_gpu}us p95={p95_gpu}us median_dt={p50_dt}us (~{hz} Hz)",
                severity="" if status == "PASS" else ("P0" if not ok else "P2"),
                dflip=kv_df, dflip2=kv_df2, direct=kv_dir,
                swap_count=len(swaps), p50_gpu_us=p50_gpu, p95_gpu_us=p95_gpu, median_dt_us=p50_dt, est_hz=hz,
            )

        # GPU health from present-stats
        if perf:
            kv_p = parse_kv_pairs(perf[-1])
            bad_gpu = any(int(kv_p.get(k, "0")) > 0 for k in ("faults", "smmu", "gmu", "recoveries", "wait-timeouts", "vote-failures"))
            hangs = sum(int(parse_kv_pairs(c).get("hangs", "0")) for c in mclients)
            mfail_cnt = int(parse_kv_pairs(mfail[-1]).get("count", "0")) if mfail else 0
            tmp_caches = [l for l in mtext if "/tmp" in l or "cache=1 " in l or "cache=9 " in l]
            self.add(
                "04-GPU-Metal", "gpu_zero_faults_and_cache",
                "FAIL" if (bad_gpu or hangs or mfail_cnt) else ("WARN" if tmp_caches else "PASS"),
                f"submits={kv_p.get('submits')} retired={kv_p.get('retired')} faults={kv_p.get('faults')} "
                f"smmu={kv_p.get('smmu')} gmu={kv_p.get('gmu')} hangs={hangs} mfail={mfail_cnt} "
                f"persistent_clients={len(mtext)} tmp_fallback={len(tmp_caches)}",
                severity="P0" if (bad_gpu or hangs or mfail_cnt) else ("P2" if tmp_caches else ""),
                perf=kv_p, metal_text=mtext,
            )

        if vsync:
            kv_v = parse_kv_pairs(vsync[-1])
            u = int(kv_v.get("underrun", "0"))
            sp = int(kv_v.get("spurious", "0"))
            dt = int(kv_v.get("dt_us", "0"))
            ok_v = u == 0 and sp == 0 and (dt == 0 or 8280 <= dt <= 8385)
            self.add(
                cat, "vsync_irq_stability",
                "PASS" if ok_v else "WARN",
                f"dt_us={dt} min={kv_v.get('min')} max={kv_v.get('max')} underrun={u} spurious={sp}",
                severity="" if ok_v else "P1",
                vsync=kv_v,
            )

    # ------------------------------------------------------------------
    # Category 6 & 7: Hardware Buttons & Dual-Speaker Audio
    # ------------------------------------------------------------------
    def test_buttons_audio(self) -> None:
        cat = "05-Buttons-Audio"
        st0, hw0, _ = self.client.get_json("/hwstatus")
        if st0 != 200 or not isinstance(hw0, dict):
            self.add(cat, "hwstatus_read", "FAIL", f"GET /hwstatus failed HTTP {st0}", severity="P0")
            return
        (self.out_dir / "hwstatus.json").write_text(json.dumps(hw0, indent=2) + "\n")

        aud0 = hw0.get("audio", {})
        vol0 = float(aud0.get("active_volume", -1.0))
        loaded = bool(aud0.get("loaded")) and bool(aud0.get("has_volume_control"))

        # Press volup twice, check increase, then voldown twice to restore!
        self.client.post_input("hid key volup", self.serial)
        time.sleep(0.4)
        self.client.post_input("hid key volup", self.serial)
        time.sleep(0.6)
        _, hw1, _ = self.client.get_json("/hwstatus")
        vol1 = float(hw1.get("audio", {}).get("active_volume", -1.0))

        self.client.post_input("hid key voldown", self.serial)
        time.sleep(0.4)
        self.client.post_input("hid key voldown", self.serial)
        time.sleep(0.6)
        _, hw2, _ = self.client.get_json("/hwstatus")
        vol2 = float(hw2.get("audio", {}).get("active_volume", -1.0))

        vol_stepped = (vol1 > vol0 + 0.01) or (vol0 > 0.95 and vol2 < vol1 - 0.01)
        vol_restored = abs(vol2 - vol0) < 0.08
        self.add(
            cat, "audio_and_volume_buttons",
            "PASS" if (loaded and vol_stepped and vol_restored) else ("WARN" if loaded else "FAIL"),
            f"loaded={loaded} vol: {vol0:.3f} -> (+2) {vol1:.3f} -> (-2) {vol2:.3f}, cat={aud0.get('active_category')}",
            severity="" if (loaded and vol_stepped) else "P1",
            vol0=vol0, vol1=vol1, vol2=vol2, audio=aud0,
        )

    # ------------------------------------------------------------------
    # Category 8: Dual AW86937 Haptics
    # ------------------------------------------------------------------
    def test_haptics(self) -> None:
        cat = "06-Haptics"
        st0, h0, _ = self.client.get_json("/haptics")
        if st0 != 200 or not h0.get("ok"):
            self.add(cat, "haptics_status", "FAIL", f"GET /haptics failed HTTP {st0}", severity="P1")
            return
        d0 = int(h0.get("dispatched", 0))
        e0 = int(h0.get("errors", 0))

        rcs = []
        for pat in ("test:selection", "test:left", "test:right"):
            st_p, body_p, _, _ = self.client.request(f"/haptics?cmd={urllib.parse.quote(pat)}", method="POST", body=b"")
            try:
                jp = json.loads(body_p.decode())
            except Exception:
                jp = {"ok": False}
            rcs.append((pat, st_p, jp.get("ok"), jp.get("rc")))
            time.sleep(0.25)

        _, h1, _ = self.client.get_json("/haptics")
        k1 = str(h1.get("kernel", ""))
        d1 = int(h1.get("dispatched", 0))
        e1 = int(h1.get("errors", 0))
        ok = (
            "L=1(0x9370,ram=1,flt=0)" in k1
            and "R=1(0x9370,ram=1,flt=0)" in k1
            and "err=0" in k1
            and d1 >= d0 + 3
            and e1 == e0
        )
        self.add(
            cat, "dual_aw86937_playback",
            "PASS" if ok else "FAIL",
            f"dispatched {d0}->{d1} errors={e1} kernel='{k1}'",
            severity="" if ok else "P1",
            results=rcs, kernel=k1,
        )

    # ------------------------------------------------------------------
    # Category 9: Dual Cameras & Rapid Cross-Sensor Stress
    # ------------------------------------------------------------------
    def test_cameras(self) -> None:
        cat = "07-Cameras"
        st_d, devs, _ = self.client.get_json("/cam/devices")
        (self.out_dir / "cam_devices.json").write_text(json.dumps(devs, indent=2) + "\n")
        dev_list = devs.get("devices", []) if isinstance(devs, dict) else []
        unique_ids = [d.get("uniqueID") for d in dev_list]
        positions = [d.get("position") for d in dev_list]
        base_ok = st_d == 200 and devs.get("ok") and devs.get("authStatus") == 3 and devs.get("count") == 2
        distinct_ok = len(set(unique_ids)) == 2 and (1 in positions) and (2 in positions)
        if base_ok and distinct_ok:
            self.add(
                cat, "avfoundation_device_enumeration", "PASS",
                f"authStatus={devs.get('authStatus')} ({devs.get('authStatusName')}), count=2, "
                f"positions={positions}, distinct uniqueIDs",
                devices=dev_list,
            )
        elif base_ok:
            self.add(
                cat, "avfoundation_device_enumeration", "WARN",
                f"count=2 enumerated, BUT front/rear metadata collided: positions={positions}, "
                f"names={[d.get('localizedName') for d in dev_list]}, uniqueIDs={unique_ids} "
                f"(apps requesting front camera cannot distinguish sensors!)",
                severity="P1",
                devices=dev_list,
            )
        else:
            self.add(
                cat, "avfoundation_device_enumeration", "FAIL",
                f"authStatus={devs.get('authStatus')} count={devs.get('count')}",
                severity="P1",
                devices=dev_list,
            )

        # Rapid cross-sensor stress: rear -> front -> rear
        snaps: list[tuple[str, float, dict[str, Any]]] = []
        for idx, sensor in enumerate(("rear", "front", "rear"), 1):
            st, data, _, dt = self.client.request(f"/cam/snap?sensor={sensor}", timeout=20.0)
            out_p = self.out_dir / f"cam_{idx}_{sensor}.jpg"
            if st == 200:
                out_p.write_bytes(data)
            info = analyze_jpeg(out_p)
            snaps.append((sensor, dt, info))
            time.sleep(0.3)

        # Distinguish a physically desk-covered/occluded lens (real sensor noise: std_luma > 0.2,
        # not dead/all-zero) from a broken sensor, while still requiring at least one sensor to
        # capture strong scene variance (std_luma > 5.0) and rear-vs-front MAE > 5.0.
        def _snap_live(s: tuple[str, float, dict[str, Any]]) -> bool:
            return bool(
                s[2].get("valid_jpeg")
                and s[2].get("bytes", 0) > 10000
                and s[2].get("std_luma", 0) > 0.2
                and s[1] < 3.0
            )

        def _snap_fmt(s: tuple[str, float, dict[str, Any]]) -> str:
            std = s[2].get("std_luma")
            occl = " (occluded/dark)" if isinstance(std, (int, float)) and 0.2 < std <= 5.0 else ""
            return f"{s[2]['bytes']:,}B/{s[1]:.2f}s(std={std}{occl})"

        mae_rf = image_mae(snaps[0][2], snaps[1][2])
        all_live = all(_snap_live(s) for s in snaps)
        any_strong_scene = any(s[2].get("std_luma", 0) > 5.0 for s in snaps)
        distinct_scenes = mae_rf is not None and mae_rf > 5.0
        occluded_sensors = [
            s[0] for s in snaps
            if isinstance(s[2].get("std_luma"), (int, float)) and 0.2 < s[2]["std_luma"] <= 5.0
        ]
        all_valid = all_live and any_strong_scene and distinct_scenes
        _, cam_st, _ = self.client.get_json("/cam/status")
        k_st = str(cam_st.get("kernel", ""))
        idle_clean = "state=idle" in k_st and "err=0" in k_st
        self.add(
            cat, "dual_camera_cross_sensor_stress",
            "PASS" if (all_valid and idle_clean) else "FAIL",
            f"rear1={_snap_fmt(snaps[0])} -> "
            f"front={_snap_fmt(snaps[1])} -> "
            f"rear2={_snap_fmt(snaps[2])}; rear-vs-front MAE={mae_rf}; kernel='{k_st}'",
            severity="" if (all_valid and idle_clean) else "P1",
            snaps=[(s, round(dt, 3), strip_private_img(inf)) for s, dt, inf in snaps],
            occluded_sensors=occluded_sensors,
            mae_rear_vs_front=mae_rf,
            kernel=k_st,
        )
        self.add(
            cat, "camera_app_e2e_note", "INFO",
            "Hardware RDI0 + CMIOExtension enumeration verified; bare-daemon /cam/avcapture is blocked by stock "
            "CMCapture clientType=7 background check — interactive foreground Camera.app preview requires manual UI test.",
            severity="LIMITATION",
        )

    # ------------------------------------------------------------------
    # Category 10: Wi-Fi 7 Latency, Jitter & Concurrent Burst Throughput
    # ------------------------------------------------------------------
    def test_wifi7(self) -> None:
        cat = "08-WiFi7"
        p = subprocess.run(["ping", "-c", "30", "-i", "0.1", self.client.host], capture_output=True, text=True, timeout=20)
        m_loss = re.search(r"(\d+(?:\.\d+)?)% packet loss", p.stdout)
        m_rtt = re.search(r"min/avg/max/stddev\s*=\s*([0-9.]+)/([0-9.]+)/([0-9.]+)/([0-9.]+)", p.stdout)
        loss = float(m_loss.group(1)) if m_loss else 100.0
        rtt_str = m_rtt.group(0) if m_rtt else "unavailable"
        avg_ms = float(m_rtt.group(2)) if m_rtt else 999.0
        self.add(
            cat, "ping_30pkt_stability",
            "PASS" if (loss == 0.0 and avg_ms < 25.0) else ("WARN" if loss < 5.0 else "FAIL"),
            f"30 pkts @ 100ms: loss={loss:.1f}%, {rtt_str}",
            severity="" if loss == 0.0 else "P1",
            loss_pct=loss, rtt=rtt_str,
        )

        # Concurrent HTTP burst: 5 full-res screenshots + 10 concurrent /health calls
        t0 = time.monotonic()
        total_bytes = 0
        errs = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
            futs = [ex.submit(self.client.request, "/shot", timeout=20.0) for _ in range(5)]
            futs += [ex.submit(self.client.request, "/health", auth=False, timeout=10.0) for _ in range(10)]
            for f in concurrent.futures.as_completed(futs):
                st, b, _, _ = f.result()
                if st == 200:
                    total_bytes += len(b)
                else:
                    errs += 1
        dt = time.monotonic() - t0
        mbps = (total_bytes * 8.0 / 1_000_000.0) / max(dt, 0.001)
        self.add(
            cat, "http_concurrent_burst",
            "PASS" if errs == 0 else "FAIL",
            f"15 concurrent requests (5x /shot + 10x /health): {total_bytes/1048576:.2f} MiB in {dt:.2f}s "
            f"({mbps:.1f} Mbps incl. JPEG encode), errors={errs}",
            severity="" if errs == 0 else "P1",
            total_bytes=total_bytes, elapsed_s=round(dt, 3), errors=errs,
        )

    # ------------------------------------------------------------------
    # Category 11, 12, 13: Bluetooth 5.x, Battery/Thermal, Installed Apps
    # ------------------------------------------------------------------
    def test_bt_battery_sensors_apps(self) -> None:
        hw_path = self.out_dir / "hwstatus.json"
        hw = json.loads(hw_path.read_text()) if hw_path.exists() else {}

        # Bluetooth 5.x
        bt = hw.get("bt_bootstrap", {})
        bt_ok = bt.get("state") == "Ready" and bt.get("error") == 0 and bool(bt.get("bdaddr"))
        self.add(
            "09-Bluetooth", "bt_controller_ready",
            "PASS" if bt_ok else "FAIL",
            f"state={bt.get('state')} patch={bt.get('patch')} mfg={bt.get('mfg')} err={bt.get('error')} "
            f"bdaddr={'present' if bt.get('bdaddr') else 'missing'}",
            severity="" if bt_ok else "P1",
            state=bt.get("state"), patch=bt.get("patch"), error=bt.get("error"),
        )

        # Battery & Fuel Gauge
        batt = hw.get("battery", {})
        mv = int(batt.get("Voltage", 0))
        cap = int(batt.get("CurrentCapacity", -1))
        temp_c = float(batt.get("Temperature", 0)) / 100.0
        batt_ok = bool(batt.get("BatteryInstalled")) and 3300 <= mv <= 4560 and 0 <= cap <= 100 and 5.0 <= temp_c <= 48.0
        self.add(
            "10-Battery-Thermal", "dual_fuel_gauge",
            "PASS" if batt_ok else "FAIL",
            f"soc={cap}% mv={mv}mV temp={temp_c:.1f}C ext={batt.get('ExternalConnected')} "
            f"chg={batt.get('IsCharging')} cycles={batt.get('CycleCount')} design={batt.get('DesignCapacity')}mAh",
            severity="" if batt_ok else "P1",
            battery=batt,
        )

        # Installed Apps inventory
        st_a, apps, _ = self.client.get_json("/apps")
        (self.out_dir / "apps.json").write_text(json.dumps(apps, indent=2) + "\n")
        app_list = apps.get("apps", []) if isinstance(apps, dict) else []
        self.add(
            "11-Apps-Ecosystem", "installed_apps_inventory",
            "PASS" if st_a == 200 else "WARN",
            f"GET /apps -> HTTP {st_a}, user/sideloaded apps listed={len(app_list)}",
            count=len(app_list),
        )

        # PM diagnostics over HTTP
        st_pm, pm_raw, _, _ = self.client.request("/pm")
        pm_txt = pm_raw.decode("utf-8", errors="replace")
        (self.out_dir / "pm.txt").write_text(pm_txt)
        self.add(
            "10-Battery-Thermal", "pm_diag_snapshot",
            "PASS" if st_pm == 200 and len(pm_txt) > 20 else "WARN",
            f"GET /pm -> HTTP {st_pm} ({len(pm_txt)} B): {pm_txt.splitlines()[0][:120] if pm_txt.splitlines() else 'empty'}",
        )

    # ------------------------------------------------------------------
    # Category 14: Multi-Cycle Post-Camera Dark Sleep / Wake & Recovery
    # ------------------------------------------------------------------
    def test_dark_sleep_wake_cycles(self) -> None:
        cat = "12-Sleep-Wake"
        if not (self.serial and self.serial.attached):
            self.add(cat, "dark_sleep_wake", "WARN", "Skipped dark sleep/wake (requires USB serial to wake cleanly)", severity="P2")
            return

        cycle_reports = []
        all_ok = True
        for c in range(1, self.sleep_cycles + 1):
            ln0 = self.serial.line_count()
            self.serial.send("hid key power")
            time.sleep(12.0)
            self.serial.send("hid key power")
            time.sleep(3.5)

            seg = self.serial.read_lines_since(ln0)
            seg_txt = "\n".join(seg)
            dsi_sleep = "ELDEN-DSI-PM: cmd=0x28 ok=1" in seg_txt and "ELDEN-DSI-PM: cmd=0x10 ok=1" in seg_txt
            dsi_wake = "ELDEN-DSI-PM: cmd=0x11 ok=1" in seg_txt and "ELDEN-DSI-PM: cmd=0x29 ok=1" in seg_txt
            gpu_slumber = "cxOn=0 cxLost=1" in seg_txt
            tcs_armed = "ELDEN-SLEEPTCS: armed" in seg_txt and "rc=0" in seg_txt
            wifi_pm_err = bool(re.search(r"ELDEN-WIFI-PM:.*rc=[^0]|-110|-16", seg_txt))

            # Verify post-wake Wi-Fi, UI screenshot, and Camera still work!
            p = subprocess.run(["ping", "-c", "5", "-i", "0.2", self.client.host], capture_output=True, text=True, timeout=10)
            ping_ok = "0.0% packet loss" in p.stdout
            st_s, bs, _, _ = self.client.request("/shot", timeout=15.0)
            shot_ok = st_s == 200 and len(bs) > 50000
            if shot_ok:
                (self.out_dir / f"05_post_wake_c{c}.jpg").write_bytes(bs)
            st_c, bc, _, dt_c = self.client.request("/cam/snap?sensor=rear", timeout=20.0)
            cam_ok = st_c == 200 and len(bc) > 10000

            c_ok = dsi_sleep and dsi_wake and gpu_slumber and tcs_armed and (not wifi_pm_err) and ping_ok and shot_ok and cam_ok
            all_ok = all_ok and c_ok
            cycle_reports.append({
                "cycle": c, "ok": c_ok, "dsi_sleep": dsi_sleep, "dsi_wake": dsi_wake,
                "gpu_slumber": gpu_slumber, "tcs_armed": tcs_armed, "wifi_pm_err": wifi_pm_err,
                "post_wake_ping_ok": ping_ok, "post_wake_shot_bytes": len(bs),
                "post_wake_cam_bytes": len(bc), "post_wake_cam_s": round(dt_c, 2),
            })

        self.add(
            cat, f"post_camera_sleep_wake_{self.sleep_cycles}x",
            "PASS" if all_ok else "FAIL",
            "; ".join(
                f"C{r['cycle']}:{'OK' if r['ok'] else 'FAIL'}(dsi={int(r['dsi_sleep'])}/{int(r['dsi_wake'])},slumber={int(r['gpu_slumber'])},"
                f"tcs={int(r['tcs_armed'])},wifiErr={int(r['wifi_pm_err'])},ping={int(r['post_wake_ping_ok'])},cam={r['post_wake_cam_s']}s)"
                for r in cycle_reports
            ),
            severity="" if all_ok else "P0",
            cycles=cycle_reports,
        )

    # ------------------------------------------------------------------
    # Memory Stability, Daemon PID Continuity & Full Log Audit
    # ------------------------------------------------------------------
    def test_memory_pids_and_logs(self) -> None:
        # Memory delta & daemon PID stability
        st_m, self.mem_after, _ = self.client.get_json("/mem")
        (self.out_dir / "mem_after.json").write_text(json.dumps(self.mem_after, indent=2) + "\n")
        pids_after = self._snapshot_pids()

        restarted = []
        for name, before_pids in self.pid_baseline.items():
            after_pids = pids_after.get(name, [])
            if before_pids and before_pids != after_pids:
                restarted.append(f"{name}:{before_pids}->{after_pids}")

        self.add(
            "13-Stability", "critical_daemon_pid_continuity",
            "PASS" if not restarted else "FAIL",
            f"All {len([k for k, v in self.pid_baseline.items() if v])} watched daemons kept identical PIDs across entire suite"
            if not restarted else f"Daemon restarts detected: {', '.join(restarted)}",
            severity="" if not restarted else "P0",
            restarted=restarted,
        )

        # Compare phys_mb for key daemons
        def proc_map(m: dict[str, Any]) -> dict[str, float]:
            return {p["name"]: float(p["phys_mb"]) for p in m.get("procs", [])}

        pb, pa = proc_map(self.mem_before), proc_map(self.mem_after)
        deltas = {
            k: round(pa.get(k, 0) - pb.get(k, 0), 1)
            for k in ("backboardd", "SpringBoard", "MercuryPosterExtension", "cameracaptured", "unixnu-appinstd")
            if k in pb and k in pa
        }
        big_growth = {k: v for k, v in deltas.items() if v > 150.0}
        vm = self.mem_after.get("vm", {})
        self.add(
            "13-Stability", "memory_footprint_and_leak_check",
            "WARN" if big_growth else "PASS",
            f"free={vm.get('free_mb', 0):.0f}/{vm.get('total_mb', 0):.0f} MB, wire={vm.get('wire_mb', 0):.0f} MB, "
            f"compressor={vm.get('compressor_mb', 0):.0f} MB, phys_deltas(MB)={deltas}",
            severity="P2" if big_growth else "",
            deltas_mb=deltas, vm=vm,
        )

        # HTTP klog + full USB serial log audit
        st_k, klog_b, _, _ = self.client.request("/klog?bytes=16384")
        klog_txt = klog_b.decode("utf-8", errors="replace") if st_k == 200 else ""
        (self.out_dir / "klog.txt").write_text(klog_txt)

        usb_txt = ""
        if self.serial and self.serial.log_path.exists():
            usb_txt = self.serial.log_path.read_text(errors="replace")
        combined = usb_txt + "\n" + klog_txt
        lines = combined.splitlines()

        panics = [l for l in lines if re.search(r"panic\(cpu|Debugger called|Fatal error", l)]
        crashes = [l for l in lines if re.search(r"SB-EXIT|SIGSEGV|SIGABRT|EXC_BAD_ACCESS|EXC_CRASH", l)]
        gpu_errs = [l for l in lines if re.search(r"GPU FAULT|GMU FAULT|SMMU FAULT|PAGE FAULT", l)]
        touch_errs = [l for l in lines if re.search(r"elden-touch:.*(errors=[1-9]|storms=[1-9])", l)]
        prng = [l for l in lines if "prngseedd" in l]
        exc_res = sorted(set(re.findall(r"process ([^\[]+)\[\d+\] crossed thread count high watermark", combined)))
        amfi_lc = len([l for l in lines if "AMFI: Launch Constraint Violation" in l])
        img4_cpro = len([l for l in lines if "AppleImage4: manifest constraint violated: property = CPRO" in l])
        fp_assert = len([l for l in lines if "FairPlayCryptoUtilities.cpp:" in l])
        contig_fail = len([l for l in lines if re.search(r"vm_page_find_contiguous\(.*\): found 0 pages", l)])
        input_rej = len([l for l in lines if "ELDEN INPUT rejected" in l])

        # CPU thermal & governor sanity
        cpugov = [l for l in lines if l.startswith("ELDEN-CPUGOV:")]
        max_cpu_c, max_gpu_c = 0.0, 0.0
        for cg in cpugov:
            m0 = re.search(r"cpu0=([0-9.]+)C", cg)
            mg = re.search(r"gpu=([0-9.]+)C", cg)
            if m0:
                max_cpu_c = max(max_cpu_c, float(m0.group(1)))
            if mg:
                max_gpu_c = max(max_gpu_c, float(mg.group(1)))

        hard_bad = len(panics) + len(crashes) + len(gpu_errs) + len(touch_errs)
        self.add(
            "14-Log-Audit", "kernel_and_usb_log_hard_errors",
            "PASS" if hard_bad == 0 else "FAIL",
            f"Scanned {len(lines)} lines (usb={len(usb_txt.splitlines())}, klog={len(klog_txt.splitlines())}): "
            f"panics={len(panics)} crashes={len(crashes)} gpu_faults={len(gpu_errs)} "
            f"touch_errs={len(touch_errs)} prngseedd={len(prng)}",
            severity="" if hard_bad == 0 else "P0",
            panics=panics[:5], crashes=crashes[:5], gpu_errs=gpu_errs[:5], touch_errs=touch_errs[:5],
        )

        self.add(
            "14-Log-Audit", "thermal_governor_ceiling",
            "PASS" if max_cpu_c < 65.0 and max_gpu_c < 60.0 else "WARN",
            f"Observed peak temps during test: cpu0={max_cpu_c:.1f}C, gpu={max_gpu_c:.1f}C ({len(cpugov)} samples)",
            severity="" if max_cpu_c < 65.0 else "P2",
        )

        # Residual non-fatal log warnings worth tracking
        warnings_summary = (
            f"EXC_RESOURCE(32-thr)={exc_res}, vm_page_find_contiguous_fail={contig_fail}, "
            f"AMFI_LC_non_enforcing={amfi_lc}, AppleImage4_CPRO_err13={img4_cpro}, "
            f"FairPlay_line233_0xbb8={fp_assert}, input_rejected={input_rej}"
        )
        has_res_warn = bool(exc_res or img4_cpro or fp_assert or contig_fail or input_rej)
        self.add(
            "14-Log-Audit", "non_fatal_residual_warnings",
            "WARN" if has_res_warn else "PASS",
            warnings_summary,
            severity="P2" if has_res_warn else "",
            exc_resource_procs=exc_res, contig_fail_count=contig_fail, amfi_lc_count=amfi_lc,
            img4_cpro_count=img4_cpro, fairplay_asserts=fp_assert, input_rejected=input_rej,
        )

    def run_all(self, leave_dark: bool) -> dict[str, Any]:
        self.out_dir.mkdir(parents=True, exist_ok=True)
        if self.serial:
            self.serial.start()

        if not self._ensure_awake():
            self.add("00-Connect", "device_reachable", "FAIL", f"Cannot reach {self.client.base}", severity="P0")
            return self._write_reports()

        # Clear any stale synthetic orientation override before capturing baseline.
        self.client.post_input("hid orient off", self.serial)
        time.sleep(0.5)

        # Baseline memory & PIDs
        st_m, self.mem_before, _ = self.client.get_json("/mem")
        if st_m == 200:
            (self.out_dir / "mem_before.json").write_text(json.dumps(self.mem_before, indent=2) + "\n")
        self.pid_baseline = self._snapshot_pids()

        # Run all categories (run FairPlay after Display/Haptics/Cameras so post-boot
        # on-demand fairplaydeviceidentityd/0x8a4 activity has already settled)
        self.test_security_auth()
        self.test_display_120hz_rotation()
        self.test_buttons_audio()
        self.test_haptics()
        self.test_cameras()
        self.test_fairplay_crypto()
        self.test_wifi7()
        self.test_bt_battery_sensors_apps()
        self.test_dark_sleep_wake_cycles()
        self.test_memory_pids_and_logs()

        # Return cleanly to dark standby if requested
        if leave_dark and self.serial and self.serial.attached:
            self.serial.send("hid key power")
            time.sleep(2.5)

        return self._write_reports()

    def _write_reports(self) -> dict[str, Any]:
        counts = {s: sum(1 for c in self.checks if c.status == s) for s in ("PASS", "WARN", "FAIL", "INFO")}
        p0_fails = [c for c in self.checks if c.status == "FAIL" and c.severity == "P0"]
        p1_issues = [c for c in self.checks if c.status in ("FAIL", "WARN") and c.severity == "P1"]
        p2_issues = [c for c in self.checks if c.status in ("FAIL", "WARN") and c.severity == "P2"]
        limits = [c for c in self.checks if c.severity == "LIMITATION"]

        verdict = "DAILY-DRIVER-READY (WITH KNOWN PLATFORM LIMITATIONS)"
        if p0_fails:
            verdict = "NOT-READY (P0 BLOCKERS FOUND)"
        elif p1_issues:
            verdict = "MOSTLY-READY (P1 ISSUES TO FIX)"

        report = {
            "timestamp": time.strftime("%Y-%m-%d %H:%M:%S %Z"),
            "duration_s": round(time.time() - self.t_start, 1),
            "verdict": verdict,
            "counts": counts,
            "checks": [asdict(c) for c in self.checks],
        }
        (self.out_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n")

        md = [
            f"# Elden iPadOS 27.2.1 Production Daily-Driver Audit Report",
            "",
            f"- **Timestamp**: `{report['timestamp']}`",
            f"- **Duration**: `{report['duration_s']} s`",
            f"- **Verdict**: **`{verdict}`**",
            f"- **Scorecard**: PASS=`{counts['PASS']}`, WARN=`{counts['WARN']}`, FAIL=`{counts['FAIL']}`, INFO=`{counts['INFO']}`",
            "",
            "## Full Check Matrix",
            "",
            "| Category | Check | Status | Severity | Summary |",
            "|---|---|---|---|---|",
        ]
        for c in self.checks:
            md.append(f"| `{c.category}` | `{c.name}` | **{c.status}** | {c.severity or '-'} | {c.summary.replace('|', '/')} |")

        def add_section(title: str, items: list[CheckResult]) -> None:
            md.extend(["", f"## {title}", ""])
            if not items:
                md.append("- None")
            else:
                for it in items:
                    md.append(f"- **[{it.status}] `{it.category}/{it.name}`**: {it.summary}")

        add_section("P0 Blockers", p0_fails)
        add_section("P1 Functional Issues", p1_issues)
        add_section("P2 Minor / Polish / Residual Warnings", p2_issues)
        add_section("Known Platform Limitations (Non-Apple Silicon / Stock Sandbox)", limits)
        (self.out_dir / "REPORT.md").write_text("\n".join(md) + "\n")
        return report


def load_config(args: argparse.Namespace) -> tuple[str, str]:
    host = args.host
    token = args.token
    if (not host or not token) and args.config:
        cfg_path = Path(args.config).expanduser()
        if cfg_path.exists():
            d = json.loads(cfg_path.read_text())
            host = host or str(d.get("host", "")).strip()
            token = token or str(d.get("token", "")).strip()
    if not host or not token:
        raise SystemExit("ERROR: provide --host and --token or a valid --config JSON with host/token")
    return host, token


def main() -> int:
    ap = argparse.ArgumentParser(description="Elden iPadOS 27.2.1 Production Daily-Driver Audit Suite")
    ap.add_argument("--config", default="~/.elden-apps.json", help="JSON config with host & token")
    ap.add_argument("--host", default="", help="Tablet LAN IP")
    ap.add_argument("--port", type=int, default=8080, help="unixnu-appinstd HTTP port")
    ap.add_argument("--token", default="", help="Bearer token")
    ap.add_argument("--serial", default="/dev/cu.usbmodemELDEN_XNU1", help="USB CDC serial device path")
    ap.add_argument("--no-serial", action="store_true", help="Run over Wi-Fi HTTP only (skip USB serial)")
    ap.add_argument("--sleep-cycles", type=int, default=2, help="Number of dark sleep/wake cycles to test")
    ap.add_argument("--keep-awake", action="store_true", help="Do not put tablet back into dark standby at end")
    ap.add_argument("--out-dir", required=True, help="Output directory for logs, screenshots, and reports")
    args = ap.parse_args()

    host, token = load_config(args)
    out_dir = Path(args.out_dir)
    serial = None if args.no_serial else SerialConsole(args.serial, out_dir / "usb.log")
    client = DeviceClient(host, args.port, token)
    audit = DailyDriverAudit(client, serial, out_dir, args.sleep_cycles)
    try:
        report = audit.run_all(leave_dark=not args.keep_awake)
    finally:
        if serial:
            serial.stop()
    print(f"\n=== VERDICT: {report['verdict']} | {report['counts']} ===")
    print(f"Reports written to: {out_dir / 'REPORT.md'} & {out_dir / 'report.json'}")
    return 1 if report["counts"]["FAIL"] > 0 else 0


if __name__ == "__main__":
    sys.exit(main())

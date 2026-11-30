#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Native foreground power-bench measurement, with honest source/coverage accounting.

Analyse existing USB logs without a device, or capture an explicitly prepared
Power Bench run via a known Start tap and read-only battery/CPU/PSCI/GPU queries.
Do not change the PMIC, CPU/GPU frequency, panel, sleep, or thermal policy.
"""
from __future__ import annotations

import argparse
from collections import Counter
import json
from pathlib import Path
import math
import re
import statistics
import time

from elden_thermal import cpu_samples, idle_samples, heat_samples, snapshot

# Driver BatterySnapshot.c establishes charge-positive aggregate ma (after
# current_multiplier). Raw per-FG currents do NOT share that contract.
BATTERY = re.compile(
    rb'(?:ELDEN-BATT-FG:\s*|batt:\s*)cyc=(\d+) gate=(-?\d+) age=(\d+)ms '
    rb'soc=(\d+)% mv=(\d+) ma=(-?\d+) temp=(-?\d+) ext=(\d+) chg=(\d+) '
    rb'cycCnt=-?\d+ rem=-?\d+/-?\d+/-?\d+ [^\r\n]*?'
    rb'usb=\(on=(\d+),(\d+)mV,(-?\d+)mA,susp=(\d+),en=(\d+)\)')
BAT_KEYS = ("cycle", "gate", "age_ms", "soc_pct", "battery_mv", "battery_ma",
            "temperature_centi_c", "external", "charging", "usb_on",
            "usb_mv", "usb_ma", "usb_suspended", "usb_charge_enabled")
GPU_LINE = re.compile(rb'ELDEN-A830-PERF:\s*([^\r\n]+)')
GPU_KEYS = ("mhz", "level", "bus", "votes", "vote-failures", "submits", "retired", "waits",
            "wait-timeouts", "late-wakeups", "fence-irqs", "faults", "smmu", "gmu",
            "recoveries", "sensor-c", "ceiling-mhz")
GPU_COUNTERS = ("votes", "vote-failures", "submits", "retired", "waits", "wait-timeouts",
                "late-wakeups", "fence-irqs", "faults", "smmu", "gmu", "recoveries")
MODE_NAMES = ("static", "ui-scroll", "cpu-1", "cpu-4", "metal-60", "video-1080p30")
POWER_FIELDS = ("battery_net_w", "battery_only_w", "usb_input_w")
MAX_AGE_MS = 10000


def battery_samples(raw: bytes) -> list[dict]:
    return [dict(zip(BAT_KEYS, map(int, values))) for values in BATTERY.findall(raw)]


def unique_battery(samples: list[dict]) -> tuple[list[dict], int, int]:
    """Drop repeated same-cycle cached snapshots, identify apparent reboot/reset."""
    rows, duplicate, resets = [], 0, 0
    last = None
    for row in samples:
        if row["cycle"] == last:
            duplicate += 1
            continue
        if last is not None and row["cycle"] < last:
            resets += 1
        rows.append(dict(row))
        last = row["cycle"]
    return rows, duplicate, resets


def sample_power(row: dict) -> dict:
    """Return independent terminal/connector quantities, NOT an SoC power model."""
    out: dict = {"state": "invalid", "valid": False}
    if row["gate"] != 0 or row["age_ms"] > MAX_AGE_MS or not 0 <= row["soc_pct"] <= 100:
        out["reason"] = "unsettled or stale fuel gauge"
        return out
    if not 500 <= row["battery_mv"] <= 20000 or abs(row["battery_ma"]) > 50000:
        out["reason"] = "battery voltage/current outside qualified range"
        return out
    if any(row[k] not in (0, 1) for k in ("external", "charging", "usb_on", "usb_suspended", "usb_charge_enabled")):
        out["reason"] = "invalid online/charging flag"
        return out
    # BatterySnapshot.c semantics: positive is net stored charge, negative
    # battery discharge. Never abs() this current or infer charge from SOC.
    battery_w = row["battery_mv"] * row["battery_ma"] / 1e6
    if row["external"] == 0 and (row["usb_on"] or row["charging"] or row["battery_ma"] > 0):
        out["reason"] = "inconsistent battery-only state"
        return out
    out.update(valid=True, battery_net_w=battery_w)
    if row["external"] == 0:
        out.update(state="battery_only", battery_only_w=-battery_w)
    elif not row["usb_on"]:
        out["state"] = "external_non_usb"
    else:
        if row["battery_ma"] > 0:
            out["state"] = "usb_net_battery_charge"
        elif row["battery_ma"] < 0:
            out["state"] = "usb_plus_battery_discharge"
        else:
            out["state"] = "usb_battery_neutral"
        # Only a positive/zero reported connector current can describe
        # inbound power. Negative or suspended data do not become abs current.
        if 1000 <= row["usb_mv"] <= 30000 and 0 <= row["usb_ma"] <= 10000 and not row["usb_suspended"]:
            out["usb_input_w"] = row["usb_mv"] * row["usb_ma"] / 1e6
        else:
            out["usb_invalid_reason"] = "suspended or unqualified connector current/voltage"
    return out


def describe(values) -> dict:
    v = list(values)
    if not v:
        return {"count": 0}
    return {"count": len(v), "min": round(min(v), 4), "median": round(statistics.median(v), 4),
            "mean_of_samples": round(statistics.fmean(v), 4), "max": round(max(v), 4)}


def battery_report(samples: list[dict], window: tuple[float, float] | None = None,
                   cadence: float | None = None, expected: int | None = None) -> dict:
    """Integrate only covered, adjacent fresh samples of the same power state.

    Legacy USB logs have no timestamp per row; they permit descriptive sample
    distributions only. No duration, cumulative-energy estimate or coverage
    is reconstructed from the fuel-gauge cycle count.
    """
    unique, duplicates, resets = unique_battery(samples)
    points = [dict(s, **sample_power(s)) for s in unique]
    if window is not None:
        lo, hi = window
        if not (math.isfinite(lo) and math.isfinite(hi) and lo < hi and cadence and cadence > 0):
            raise ValueError("timed summary requires a finite window and positive cadence")
        points = [s for s in points if isinstance(s.get("time_s"), (int, float)) and lo <= s["time_s"] <= hi]
    valid = [p for p in points if p["valid"]]
    states = Counter(p["state"] for p in points)
    result: dict = {
        "rows": len(samples), "unique_after_filter": len(points), "valid_rows": len(valid),
        "duplicates": duplicates, "cycle_resets": resets,
        "power_states": dict(states), "sample_distributions": {
            k: describe(p[k] for p in valid if k in p) for k in POWER_FIELDS},
        "by_state": {},
        "measurement_note": (
            "Battery-only W is discharge at the battery terminals. USB W is "
            "the measured connector input, not system/load power. Positive "
            "battery net W means charging; negative means discharge. Do not "
            "subtract USB and battery figures to invent precise device power."
        ),
    }
    result["temperatures_c"] = describe(p["temperature_centi_c"] / 100.0 for p in valid)
    for state in sorted(states):
        selected = [p for p in valid if p["state"] == state]
        result["by_state"][state] = {
            k: describe(p[k] for p in selected if k in p) for k in POWER_FIELDS
        }
    if window is None:
        result["coverage"] = {"kind": "untimed_log", "time_fraction": None, "reason": "no host timestamps; no integral"}
        return result
    duration = hi - lo
    result["coverage"] = {"kind": "timed_host_capture", "duration_s": round(duration, 3),
                          "expected_requests": expected, "valid_samples": len(valid),
                          "request_sample_fraction": min(1.0, round(len(valid) / expected, 4)) if expected else None}
    timed: dict = {}
    maximum_gap = 1.5 * cadence
    # Never bridge over a missing/unqualified sample, cycle reset, long gap,
    # power source/charge transition or non-monotonic timestamp.
    def covered_metric(field, state=None):
        energy = coverage = 0.0
        intervals = 0
        for a, b in zip(points, points[1:]):
            dt = b["time_s"] - a["time_s"]
            if (not a["valid"] or not b["valid"] or a["state"] != b["state"] or
                    (state is not None and a["state"] != state) or
                    b["cycle"] <= a["cycle"] or not 0 < dt <= maximum_gap or
                    field not in a or field not in b):
                continue
            if ("scheduled_s" in a and "scheduled_s" in b and
                    b["scheduled_s"] - a["scheduled_s"] > cadence * 1.05):
                continue
            coverage += dt
            energy += dt * (a[field] + b[field]) / 2.0
            intervals += 1
        frac = coverage / duration
        return {
            "intervals": intervals, "covered_s": round(coverage, 3),
            "time_fraction": round(frac, 4),
            "mean_w_on_covered_intervals": round(energy / coverage, 4) if coverage else None,
            "observed_energy_j_on_covered_intervals": round(energy, 4) if coverage else None,
            "representative": intervals >= 3 and frac >= 0.75 and resets == 0,
        }

    for field in POWER_FIELDS:
        timed[field] = covered_metric(field)
    result["timed"] = timed
    result["timed_by_state"] = {state: {f: covered_metric(f, state) for f in POWER_FIELDS}
                               for state in sorted(states) if state != "invalid"}
    return result


def gpu_samples(raw: bytes) -> list[dict]:
    rows = []
    for line in GPU_LINE.findall(raw):
        vals = {k.decode(): int(v) for k, v in re.findall(rb'([\w-]+)=(-?\d+)', line)}
        if all(k in vals for k in ("mhz", "submits", "retired", "faults")):
            rows.append({k: vals[k] for k in GPU_KEYS if k in vals})
    return rows


def counter_deltas(rows: list[dict], keys) -> dict:
    out = {}
    for k in keys:
        sequence = [r[k] for r in rows if k in r]
        if len(sequence) >= 2 and len(sequence) == len(rows) and all(b >= a for a, b in zip(sequence, sequence[1:])):
            out[k] = sequence[-1] - sequence[0]
    return out


def psci_snapshots(raw: bytes) -> list[dict]:
    rows = []
    for block in raw.split(b"ELDEN-PSCI-IDLE: end")[:-1]:
        sample = idle_samples(block)
        if len(sample) == 8:
            rows.append(sample)
    return rows


def telemetry(raw: bytes) -> dict:
    cpu = cpu_samples(raw)
    gpu = gpu_samples(raw)
    heat = heat_samples(raw)
    psci = psci_snapshots(raw)
    idle_delta = {}
    if len(psci) >= 2:
        for i in range(8):
            key = str(i)
            if all(key in s for s in psci):
                idle_delta[key] = counter_deltas([s[key] for s in psci],
                    ("wfi", "c4", "c4_ms", "cl5", "cl5_ms", "ss3", "ss3_ms", "denied", "err"))
    return {
        "cpu": {"samples": len(cpu), "sampled_cpu0_c": describe(r["cpu0_c"] for r in cpu),
                "sampled_cpu1_c": describe(r["cpu1_c"] for r in cpu),
                "sampled_gpu_c": describe(r["gpu_c"] for r in cpu),
                "ncc0_mhz": describe(r["ncc0_mhz"] for r in cpu),
                "ncc1_mhz": describe(r["ncc1_mhz"] for r in cpu),
                "last_lifetime_peak_c": {k: cpu[-1][k + "_max_c"] for k in ("cpu0", "cpu1", "gpu")} if cpu else {},
                "counter_delta_if_no_reset": counter_deltas(cpu, ("t1", "t2", "t3plus", "sets", "busy", "err")),
                "heat_counter_delta_if_no_reset": counter_deltas(heat, ("episodes", "tier4", "high_ms", "urgent", "slack", "wakes"))},
        "gpu": {"samples": len(gpu), "sampled_mhz": describe(r["mhz"] for r in gpu),
                "sampled_sensor_c": describe(r["sensor-c"] for r in gpu if "sensor-c" in r),
                "counter_delta_if_no_reset": counter_deltas(gpu, GPU_COUNTERS),
                "note": "present-stats boundary frequency samples are not in-run residency"},
        "psci": {"complete_snapshots": len(psci), "counter_delta_if_no_reset": idle_delta,
                 "note": "C4/CL5/SS3 per-core counters; no residency fraction without matched timestamps"},
    }


def boundary_telemetry(before: dict, after: dict) -> dict:
    elapsed = after["time_s"] - before["time_s"]
    delta = {}
    for core in before["idle"].keys() & after["idle"].keys():
        delta[core] = counter_deltas([before["idle"][core], after["idle"][core]],
                                     ("c4_ms", "cl5_ms", "ss3_ms", "c4", "cl5", "ss3", "denied", "err"))
    return {"duration_s": round(elapsed, 3),
            "cpu_counter_delta_if_no_reset": counter_deltas([before["cpu"], after["cpu"]],
                ("t1", "t2", "t3plus", "sets", "busy", "err")),
            "psci_by_core": delta,
            "psci_depth_core_ms": {k: sum(r.get(k, 0) for r in delta.values())
                                  for k in ("c4_ms", "cl5_ms", "ss3_ms")},
            "note": "Boundary captures include pre/post settle, unlike the inner power window"}

def read_batt(console, origin):
    """Force one read-only native FG snapshot, time the observed response."""
    offset = len(console.raw)
    began = time.monotonic()
    console.send("batt")
    m = console.wait(BATTERY, offset, 4.0)
    end = time.monotonic()
    return dict(zip(BAT_KEYS, map(int, m.groups())), time_s=end-origin,
                request_s=began-origin, response_latency_s=end-began)


def render_report(report: dict) -> str:
    b = report["battery"]
    lines = ["# Elden native power workload", "",
             "本报告只读原生燃油表、USB输入、CPU、GPU与PSCI计数；未修改频率、热保护或睡眠政策。",
             "", f"样本：有效 {b['valid_rows']} / 唯一 {b['unique_after_filter']}（重复 {b['duplicates']}，周期重置 {b['cycle_resets']}）",
             f"供电状态：{b['power_states']}", "", "| Quantity | n | Sample median W | Covered interval mean W | Coverage |",
             "|---|---:|---:|---:|---:|"]
    for field, label in (("battery_net_w", "Battery net (+ charge / − discharge)"),
                         ("battery_only_w", "Battery-only discharge terminals"),
                         ("usb_input_w", "USB connector input (not device load)")):
        d = b["sample_distributions"][field]
        t = b.get("timed", {}).get(field, {})
        lines.append(f"| {label} | {d['count']} | {d.get('median','—')} | "
                     f"{t.get('mean_w_on_covered_intervals','—')} | "
                     + (f"{t['time_fraction']*100:.1f}%" if t else "无逐行时间戳") + " |")
    lines += ["", "USB 输入包括充电和转换损耗，不能当作整机/SoC 功耗；不从 SOC 百分比推算瓦数。"
               "有时间戳时只积分有效相邻区间，不跨缺样、电源切换、充放电状态切换或周期重置，也不外推。"]
    if report.get("mode"):
        lines += ["", f"负载 {report['mode']}（配置 {report['app_duration_s']}s）；"
                   "必须在板上核对 Power Bench 的 DONE、实际开始/结束、工作量/错误后才可验收。"
                   "采样请求和读取边界有明确时间；实际 app 启动迟延或提前停止时应判定无效。"]
    if report.get("errors"):
        lines += ["", f"采集错误：{len(report['errors'])} 项（见 JSON）"]
    lines += ["", "## CPU / GPU / PSCI", "", "下列为观测样本及无重置计数差；不是连续频率分布。", "",
              "| Domain | Samples | Counter delta |", "|---|---:|---|"]
    for name in ("cpu", "gpu", "psci"):
        t = report["telemetry"][name]
        lines.append(f"| {name} | {t.get('samples',t.get('complete_snapshots',0))} | "
                     f"{t['counter_delta_if_no_reset']} |")
    return "\n".join(lines) + "\n"


def capture(a):
    from elden_fluidity import Console
    if a.duration not in (15, 30, 60) or not 5 <= a.sample_seconds <= 15 or not 0 <= a.warmup <= 15 or not 0 <= a.tail <= 10:
        raise ValueError("bounded workload/sampling parameters invalid")
    if a.warmup + a.tail + 2 * a.sample_seconds >= a.duration:
        raise ValueError("measurement window must fit at least three samples; use 30/60s")
    if any(not 0 <= x <= 32767 for x in a.start_tap):
        raise ValueError("normalized Start tap coordinate outside 0..32767")
    a.out.mkdir(parents=True, exist_ok=False)
    console = Console(a.device, a.out / "usb.log")
    origin = time.monotonic()
    report = {"schema": 1, "mode": a.mode, "app_duration_s": a.duration,
              "sampling_s": a.sample_seconds, "errors": [],
              "app_completion_verified": False, "start_tap": a.start_tap}
    samples: list[dict] = []
    expected = 0
    window = None
    try:
        console.pump(.25)
        report["before"] = snapshot(console)
        if a.gpu_boundaries:
            report["gpu_before"] = gpu_samples(console.stats())
        # Keep observer traffic outside the measurement window. The app must
        # already be foreground, mode selected, ready; verify the coordinates
        # from a screenshot previously, not inside this capture.
        console.pump(5)
        console.input(f"hid tap {a.start_tap[0]} {a.start_tap[1]}")
        start = time.monotonic() - origin
        window = (start + a.warmup, start + a.duration - a.tail)
        report["tap_ack_time_s"] = start
        report["window_s"] = window
        slots = []
        scheduled = window[0]
        while scheduled < window[1] - .5:
            slots.append(scheduled)
            scheduled += a.sample_seconds
        expected = len(slots)
        for scheduled in slots:
            console.pump(max(0, scheduled - (time.monotonic() - origin)))
            if time.monotonic() - origin >= window[1]:
                report["errors"].append({"scheduled_s": scheduled, "reason": "sampling deadline missed"}); break
            try:
                sample = read_batt(console, origin)
                sample["scheduled_s"] = scheduled
                samples.append(sample)
            except TimeoutError as e:
                report["errors"].append({"scheduled_s": scheduled, "reason": str(e)})
        # AVPlayer's native seek preparation is bounded by 10s by the app.
        # Wait until the app's own timer/drain, not an early Stop command.
        console.pump(max(0.0, start + a.duration + (12 if a.mode == "video-1080p30" else 2) -
                         (time.monotonic() - origin)))
        report["after"] = snapshot(console)
        report["boundary_telemetry"] = boundary_telemetry(report["before"], report["after"])
        if a.gpu_boundaries:
            report["gpu_after"] = gpu_samples(console.stats())
    except BaseException as e:
        report["errors"].append({"reason": str(e)})
        raise
    finally:
        try:
            raw = bytes(console.raw)
            report["battery"] = battery_report(samples, window, a.sample_seconds, expected) if window else battery_report(samples)
            report["telemetry"] = telemetry(raw)
            report["samples"] = samples
            (a.out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
            (a.out / "REPORT.md").write_text(render_report(report))
        finally:
            console.close()
    print(a.out / "REPORT.md")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="command", required=True)
    analyse = sub.add_parser("analyse", help="offline raw USB log; sample distributions only")
    analyse.add_argument("log", type=Path); analyse.add_argument("--out", type=Path, required=True)
    live = sub.add_parser("capture", help="timed read-only capture of a prepared app run")
    live.add_argument("--out", type=Path, required=True)
    live.add_argument("--device", default="/dev/cu.usbmodemELDEN_XNU1")
    live.add_argument("--mode", choices=MODE_NAMES, required=True)
    live.add_argument("--duration", type=int, default=60)
    live.add_argument("--start-tap", type=int, nargs=2, metavar=("X", "Y"), required=True)
    live.add_argument("--sample-seconds", type=float, default=5.0)
    live.add_argument("--warmup", type=float, default=5.0); live.add_argument("--tail", type=float, default=5.0)
    live.add_argument("--gpu-boundaries", action="store_true", help="present-stats before/after, never in timed window")
    a = p.parse_args()
    if a.command == "analyse":
        raw = a.log.read_bytes()
        a.out.mkdir(parents=True, exist_ok=False)
        report = {"schema": 1, "battery": battery_report(battery_samples(raw)), "telemetry": telemetry(raw)}
        (a.out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        (a.out / "REPORT.md").write_text(render_report(report))
        print(a.out / "REPORT.md")
    else:
        if a.mode == "video-1080p30" and a.warmup < 10:
            p.error("video capture needs --warmup 10 or more for bounded native seek preparation")
        capture(a)


if __name__ == "__main__":
    main()

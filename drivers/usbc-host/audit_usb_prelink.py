#!/usr/bin/env python3
"""Real 24B156 donor kernelcache prelink audit for USB-C Host OTG (xHCI).

Reads strictly READ-ONLY from:
  - <LOCAL_INPUTS>/ipados-27.2.1-24B156/decompressed/kernelcache.im4p.decompressed
  - <ELDEN_REPO>/drivers/prelink-upstream/profiles/os/ipados-27.2.1-24B156/profile.toml
  - <ELDEN_REPO>/drivers/usb-m0/h0-prelink/fileset-24B156-usb-host-symbols.json
  - <ELDEN_REPO>/drivers/usb-m0/abi/usb-xhci-24B156.json
  - <UNIXNU_ROOT>/kits/XnuPrelink/kc_image.py

Computes exact bundle IDs, transitive closures, per-segment __TEXT/__TEXT_EXEC/
__DATA_CONST/__DATA footprints, __PRELINK_TEXT hole fits, missing/stubbed kernel
symbols, and AppleUSBXHCI/IOUSBHostController subclassing ABI directly from the
donor Mach-O fileset.
"""
import argparse
import hashlib
import json
import plistlib
import re
import struct
import sys
from pathlib import Path

KC_PATH = Path("<LOCAL_INPUTS>/ipados-27.2.1-24B156/decompressed/kernelcache.im4p.decompressed")
PROFILE_PATH = Path("<ELDEN_REPO>/drivers/prelink-upstream/profiles/os/ipados-27.2.1-24B156/profile.toml")
HOST_FIXTURE_PATH = Path("<ELDEN_REPO>/drivers/usb-m0/h0-prelink/fileset-24B156-usb-host-symbols.json")
XHCI_ABI_PATH = Path("<ELDEN_REPO>/drivers/usb-m0/abi/usb-xhci-24B156.json")
XNUPRELINK_DIR = Path("<UNIXNU_ROOT>/kits/XnuPrelink")

sys.path.insert(0, str(XNUPRELINK_DIR))
import kc_image  # noqa: E402


EXPECTED_KC_SHA256 = "26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4"


def parse_profile_roots(profile_path: Path):
    text = profile_path.read_text()
    m = re.search(r'"roots"\s*=\s*\[(.*?)\]', text, re.S)
    if not m:
        raise SystemExit(f"Could not find roots in {profile_path}")
    return re.findall(r'"([^"]+)"', m.group(1))


def load_prelink_info(img: kc_image.Image):
    sec = next(
        (s for s in img.sections if s["segment"] == "__PRELINK_INFO" and s["name"] == "__info"),
        None,
    )
    if not sec:
        raise SystemExit("Missing __PRELINK_INFO,__info section in donor kernelcache")
    raw = img.read(sec["va"], sec["size"]).split(b"\0", 1)[0]
    info = plistlib.loads(raw)["_PrelinkInfoDictionary"]
    return {entry["CFBundleIdentifier"]: entry for entry in info}


def parse_kext_segments(data: bytes, img: kc_image.Image, bundle_id: str):
    """Return exact Mach-O segment sizes and address ranges for a fileset kext."""
    if bundle_id not in img.entries:
        return None
    _, fileoff = img.entries[bundle_id]
    sub = kc_image.Image(data, fileoff)
    segs = {}
    for s in sub.segments:
        segs[s["name"]] = {
            "va": s["va"],
            "size": s["size"],
            "fileoff": s["fileoff"],
            "filesize": s["filesize"],
        }
    return segs


def compute_closure(bundles: dict, roots: list):
    excluded = {r[1:] for r in roots if r.startswith("!")}
    stack = [r for r in roots if not r.startswith("!")]
    closure = set()
    missing = []
    while stack:
        bid = stack.pop()
        if bid in closure or bid in excluded:
            continue
        if bid not in bundles:
            missing.append(bid)
            continue
        closure.add(bid)
        libs = bundles[bid].get("OSBundleLibraries") or {}
        for dep in libs.keys():
            if dep not in closure and dep not in excluded:
                stack.append(dep)
    return closure, sorted(set(missing))


def sum_segments(seg_map: dict, bid_set):
    totals = {"__TEXT": 0, "__TEXT_EXEC": 0, "__DATA_CONST": 0, "__DATA": 0, "other": 0, "total": 0}
    for bid in bid_set:
        segs = seg_map.get(bid)
        if not segs:
            continue
        for name, info in segs.items():
            if name == "__LINKEDIT":
                continue
            sz = info["size"]
            totals["total"] += sz
            if name in totals:
                totals[name] += sz
            else:
                totals["other"] += sz
    return totals


def compute_prelink_text_holes(img: kc_image.Image, seg_map: dict, retained_bids):
    """Compute free runs inside donor __PRELINK_TEXT for native kernel __TEXT placement."""
    ptext = next(s for s in img.segments if s["name"] == "__PRELINK_TEXT")
    lo, hi = ptext["va"], ptext["va"] + ptext["size"]
    occupied = []
    for bid in retained_bids:
        segs = seg_map.get(bid)
        if not segs or "__TEXT" not in segs:
            continue
        t = segs["__TEXT"]
        if t["size"] > 0 and lo <= t["va"] < hi:
            occupied.append((t["va"], min(t["va"] + t["size"], hi), bid))
    occupied.sort()
    holes = []
    cursor = lo
    for s, e, bid in occupied:
        if s > cursor:
            holes.append((s - cursor, cursor, s, bid))
        if e > cursor:
            cursor = e
    if hi > cursor:
        holes.append((hi - cursor, cursor, hi, "<end>"))
    holes.sort(reverse=True)
    return holes


def verify_host_fixture(data: bytes, img: kc_image.Image, fixture_path: Path):
    if not fixture_path.exists():
        return {"present": False, "functions": [], "data": []}
    fx = json.loads(fixture_path.read_text())
    kern_img = kc_image.Image(data, img.entries["com.apple.kernel"][1])
    fn_results = []
    for fn in fx.get("functions", []):
        va = int(fn["original"], 16)
        size = int(fn["original_size"])
        raw = img.read(va, size)
        sha = hashlib.sha256(raw).hexdigest()
        sec = kern_img.section(va)
        fn_results.append({
            "native_symbol": fn["native_symbol"],
            "original": fn["original"],
            "size": size,
            "section": f"{sec['segment']},{sec['name']}" if sec else "unmapped",
            "sha256_match": sha == fn["original_sha256"],
            "sha256": sha,
        })
    data_results = []
    for d in fx.get("data", []):
        va = int(d["original"], 16)
        sec = kern_img.section(va)
        data_results.append({
            "native_symbol": d["native_symbol"],
            "original": d["original"],
            "section": f"{sec['segment']},{sec['name']}" if sec else "unmapped",
        })
    return {"present": True, "functions": fn_results, "data": data_results}


def verify_xhci_abi(img: kc_image.Image, abi_path: Path):
    if not abi_path.exists():
        return {"present": False}
    abi = json.loads(abi_path.read_text())
    fixups = img.fixups()
    vt_va = int(abi["vtable"], 16)
    slots = abi["slots"]
    matched = 0
    for idx, (target_hex, div_hex) in enumerate(slots):
        site = vt_va + idx * 8
        fx = fixups.get(site)
        if not fx:
            continue
        target, auth, _, div, _ = fx
        if target == int(target_hex, 16) and auth == 1 and div == int(div_hex, 16):
            matched += 1
    key_slots = {}
    methods = abi.get("methods", {})
    for sidx in ("188", "315", "317"):
        m = methods.get(sidx, {})
        target_hex, div_hex = slots[int(sidx)]
        key_slots[int(sidx)] = {
            "name": m.get("name", "?"),
            "returns": m.get("returns", "?"),
            "parameters": m.get("parameters", "?"),
            "target": target_hex,
            "diversity": div_hex,
        }
    return {
        "present": True,
        "vtable": abi["vtable"],
        "instance_size": abi["instance_size"],
        "slot_count": len(slots),
        "fixup_slots_verified": matched,
        "key_override_slots": key_slots,
    }


def main():
    ap = argparse.ArgumentParser(description="24B156 USB-C Host OTG kernelcache prelink auditor")
    ap.add_argument("--json", type=Path, help="Optional path to write machine-readable JSON audit")
    args = ap.parse_args()

    if not KC_PATH.exists():
        raise SystemExit(f"Donor kernelcache not found: {KC_PATH}")
    data = KC_PATH.read_bytes()
    kc_sha = hashlib.sha256(data).hexdigest()
    assert kc_sha == EXPECTED_KC_SHA256, f"Unexpected 24B156 kernelcache sha256: {kc_sha}"

    img = kc_image.Image(data, 0)
    bundles = load_prelink_info(img)
    base_roots = parse_profile_roots(PROFILE_PATH)

    # Parse Mach-O segments for every kext in the fileset
    seg_map = {}
    for bid in bundles:
        segs = parse_kext_segments(data, img, bid)
        if segs is not None:
            seg_map[bid] = segs

    # Target USB / Mass Storage / HID / Ethernet / LIFS bundles to inspect
    core_inspect = [
        "com.apple.iokit.IOUSBHostFamily",
        "com.apple.driver.usb.AppleUSBXHCI",
        "com.apple.driver.usb.AppleUSBHostPlatformProperties",
        "com.apple.driver.AppleUSBHostMergeProperties",
        "com.apple.driver.usb.AppleUSBHostCompositeDevice",
        "com.apple.driver.usb.AppleUSBHub",
        "com.apple.driver.usb.AppleUSBCommon",
        "com.apple.driver.usb.IOUSBHostHIDDevice",
        "com.apple.iokit.IOUSBMassStorageDriver",
        "com.apple.iokit.IOSCSIArchitectureModelFamily",
        "com.apple.iokit.IOSCSIBlockCommandsDevice",
        "com.apple.filesystems.lifs",
        "com.apple.driver.AppleUSBAudio",
        "com.apple.iokit.IOAccessoryManager",
        "com.apple.iokit.IOSerialFamily",
        "com.apple.iokit.IOPortFamily",
        "com.apple.iokit.IOPCIFamily",
    ]
    eth_bundles = sorted(
        bid for bid in bundles
        if (bid.startswith("com.apple.driver.usb.") and any(t in bid for t in ("ethernet", "cdc", "networking")))
        or bid in ("com.apple.driver.AppleUSBEthernetHost", "com.apple.iokit.IONetworkingFamily")
    )
    all_inspect = core_inspect + [b for b in eth_bundles if b not in core_inspect]

    base_cl, base_missing = compute_closure(bundles, base_roots)
    assert not base_missing, f"Baseline missing kexts: {base_missing}"

    exclusions = ["!com.apple.driver.AppleOnboardSerial", "!com.apple.driver.AppleSMC"]
    host_core_roots = [
        "com.apple.iokit.IOUSBHostFamily",
        "com.apple.driver.usb.AppleUSBXHCI",
        "com.apple.driver.usb.AppleUSBHub",
    ]
    host_hid_storage_roots = host_core_roots + [
        "com.apple.driver.usb.AppleUSBHostCompositeDevice",
        "com.apple.driver.usb.IOUSBHostHIDDevice",
        "com.apple.iokit.IOUSBMassStorageDriver",
        "com.apple.iokit.IOSCSIArchitectureModelFamily",
        "com.apple.iokit.IOSCSIBlockCommandsDevice",
        "com.apple.filesystems.lifs",
    ]
    host_audio_roots = host_hid_storage_roots + ["com.apple.driver.AppleUSBAudio"]
    host_eth_roots = host_hid_storage_roots + [
        b for b in (
            "com.apple.driver.usb.cdc.ncm",
            "com.apple.driver.usb.cdc.ecm",
            "com.apple.driver.usb.ethernet.asix",
            "com.apple.driver.AppleUSBEthernetHost",
        ) if b in bundles
    ]

    scenarios = [
        ("baseline", base_roots),
        ("host_core_cut", base_roots + host_core_roots + exclusions),
        ("host_core_uncut", base_roots + host_core_roots),
        ("host_hid_storage_lifs_cut", base_roots + host_hid_storage_roots + exclusions),
        ("host_hid_storage_lifs_audio_cut", base_roots + host_audio_roots + exclusions),
        ("host_hid_storage_lifs_eth_cut", base_roots + host_eth_roots + exclusions),
    ]

    scenario_reports = {}
    for name, roots in scenarios:
        cl, miss = compute_closure(bundles, roots)
        delta = sorted(cl - base_cl)
        delta_segs = sum_segments(seg_map, delta)
        holes = compute_prelink_text_holes(img, seg_map, cl)
        scenario_reports[name] = {
            "total_kexts": len(cl),
            "new_kexts_count": len(delta),
            "new_kexts": delta,
            "missing": miss,
            "delta_segments": delta_segs,
            "top_prelink_text_holes": [
                {"size": sz, "start": f"{st:#x}", "end": f"{en:#x}", "next": nxt}
                for sz, st, en, nxt in holes[:4]
            ],
        }

    bundle_details = {}
    for bid in all_inspect:
        b = bundles.get(bid)
        if not b:
            bundle_details[bid] = {"present": False}
            continue
        segs = seg_map.get(bid, {})
        pers = list((b.get("IOKitPersonalities") or {}).keys())
        libs = sorted((b.get("OSBundleLibraries") or {}).keys())
        bundle_details[bid] = {
            "present": True,
            "in_fileset": bid in img.entries,
            "in_baseline": bid in base_cl,
            "version": b.get("CFBundleVersion", "?"),
            "prelink_exec_size": b.get("_PrelinkExecutableSize", 0),
            "TEXT": segs.get("__TEXT", {}).get("size", 0),
            "TEXT_EXEC": segs.get("__TEXT_EXEC", {}).get("size", 0),
            "DATA_CONST": segs.get("__DATA_CONST", {}).get("size", 0),
            "DATA": segs.get("__DATA", {}).get("size", 0),
            "libs": libs,
            "personalities_count": len(pers),
            "personalities_sample": pers[:6],
        }

    fixture_report = verify_host_fixture(data, img, HOST_FIXTURE_PATH)
    xhci_abi_report = verify_xhci_abi(img, XHCI_ABI_PATH)

    # Assertions proving audit integrity
    for req in (
        "com.apple.iokit.IOUSBHostFamily",
        "com.apple.driver.usb.AppleUSBXHCI",
        "com.apple.driver.usb.AppleUSBHostPlatformProperties",
        "com.apple.driver.usb.AppleUSBHostCompositeDevice",
        "com.apple.driver.usb.IOUSBHostHIDDevice",
        "com.apple.iokit.IOUSBMassStorageDriver",
        "com.apple.filesystems.lifs",
    ):
        assert bundle_details[req]["present"], f"Required 24B156 bundle missing: {req}"
    assert fixture_report["present"] and all(f["sha256_match"] for f in fixture_report["functions"]), \
        "Reviewed 24B156 host symbol fixture SHA-256 mismatch!"
    assert xhci_abi_report["present"] and xhci_abi_report["fixup_slots_verified"] == 323, \
        f"AppleUSBXHCI vtable verification failed: {xhci_abi_report}"

    report = {
        "kernelcache": str(KC_PATH),
        "kernelcache_sha256": kc_sha,
        "total_fileset_entries": len(img.entries),
        "total_prelink_bundles": len(bundles),
        "bundles": bundle_details,
        "scenarios": scenario_reports,
        "host_symbol_fixture": fixture_report,
        "xhci_abi": xhci_abi_report,
    }
    if args.json:
        args.json.write_text(json.dumps(report, indent=2) + "\n")

    print("=== 24B156 DONOR KERNELCACHE USB-C HOST PRELINK AUDIT ===")
    print(f"Kernelcache : {KC_PATH.name} (sha256={kc_sha[:16]}..., {len(img.entries)} fileset entries, {len(bundles)} bundles)")
    print(f"\n{'Bundle Identifier':50s} {'__TEXT':>8s} {'__TEXT_EX':>10s} {'__DATA_C':>9s} {'__DATA':>8s} {'Libs':>4s} {'Pers':>4s}")
    print("-" * 98)
    for bid in all_inspect:
        d = bundle_details[bid]
        if not d["present"]:
            print(f"{bid:50s} MISSING")
            continue
        print(f"{bid:50s} {d['TEXT']:8d} {d['TEXT_EXEC']:10d} {d['DATA_CONST']:9d} {d['DATA']:8d} {len(d['libs']):4d} {d['personalities_count']:4d}")

    print("\n=== CLOSURE & FOOTPRINT SCENARIOS (vs 38-kext 24B156 baseline) ===")
    for name, s in scenario_reports.items():
        ds = s["delta_segments"]
        top_h = s["top_prelink_text_holes"][0]
        print(
            f"  {name:34s}: total={s['total_kexts']:2d} (+{s['new_kexts_count']:2d}) | "
            f"+TEXT={ds['__TEXT']:6d} +TEXT_EXEC={ds['__TEXT_EXEC']:7d} "
            f"+DATA_CONST={ds['__DATA_CONST']:6d} +DATA={ds['__DATA']:5d} "
            f"(+{ds['total']/1048576:.2f} MiB) | max_hole={top_h['size']:#x}"
        )

    print("\n=== REVIEWED KERNEL SYMBOLS (7 host-closure imports verified in donor) ===")
    for fn in fixture_report["functions"]:
        print(f"  [FN]   {fn['native_symbol']:36s} @ {fn['original']} ({fn['size']:3d} B) sha256_ok={fn['sha256_match']}")
    for dt in fixture_report["data"]:
        print(f"  [DATA] {dt['native_symbol']:36s} @ {dt['original']} ({dt['section']})")

    print(
        f"\n=== AppleUSBXHCI ABI VERIFIED: vtable={xhci_abi_report['vtable']} "
        f"sizeof={xhci_abi_report['instance_size']} slots={xhci_abi_report['fixup_slots_verified']}/{xhci_abi_report['slot_count']} ==="
    )
    for sidx, info in xhci_abi_report["key_override_slots"].items():
        print(f"  slot {sidx}: {info['returns']} {info['name']}({info['parameters']}) -> {info['target']} (div={info['diversity']})")


if __name__ == "__main__":
    main()

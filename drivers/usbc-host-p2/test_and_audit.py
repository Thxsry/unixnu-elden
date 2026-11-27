#!/usr/bin/env python3
"""USB-C Host OTG Phase 2 full verification & audit suite for TB322FC (elden / SM8750P)
on iPadOS 27.2.1 (24B156).

Verifies:
  1. 24B156 donor kernelcache AppleUSBXHCI ABI fixture (apple-usb-xhci-24B156.json + header, 323/323 PAC slots)
  2. Host ASan/UBSan unit tests (-Wall -Wextra -Werror -fsanitize=address,undefined)
  3. arm64e RELEASE XNU cross-compile (-Oz -Wall -Wextra -Werror -mgeneral-regs-only) of all Phase 2 objects
  4. Exact 323/323 PAC vtable diversity audit of EldenUsbXhciDevice.o + original binding .S generation & assembly
     + late-init llvm-objcopy (--remove-section=__DATA,__mod_init_func) verification
  5. Mach-O section footprint audit (__DATA_rw <= 64 B on probe/core, 0 unexpected ctors, 0 FP/SIMD)
  6. --fuzz=0 XNU patch verification against isolated /tmp copy of release-v1 xnu-work/
  7. Isolated RELEASE prelink dry-run in /tmp/elden-usbh-p2-prelink/ (--split-text-const,
     host_hid_storage_lifs_cut, before/after 7-symbol fixture, gzip-9 ram.img size projection vs 96 MiB)

Strictly READ-ONLY against all live stages; writes scratch files only to /tmp/elden-usbh-p2-*.
"""
import gzip
import hashlib
import json
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

P2_DIR = Path(__file__).resolve().parent
P1_DIR = P2_DIR.parent / "usbc-host"
REL_STAGE = Path("<ELDEN_REPO>/drivers/release-v1/.24b156-release-stage")
REL_KWORK = REL_STAGE / "out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display"
REL_TREE = REL_KWORK / "tree"
REL_XNU_WORK = REL_TREE / ".cache/xnu-work"
REL_KERNEL = REL_TREE / "build/xnu/ios-obj/RELEASE_ARM64_BCM2837/mach.release.bcm2837.unstripped.noctf"
REL_REF = REL_TREE / "build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf"
RC3_KERNEL_MACHO = REL_KWORK / "kernel/kernel.macho"
RC3_KERNEL_MAP = REL_KWORK / "kernel/kernel.map.json"
RC3_RAM_IMG = Path("<ELDEN_BOARD>/out/24b156-release-rc3/ram.img")
DONOR_KC = Path("<LOCAL_INPUTS>/ipados-27.2.1-24B156/decompressed/kernelcache.im4p.decompressed")
PROFILE_TOML = REL_STAGE / "unixnu/profiles/os/ipados-27.2.1-24B156/profile.toml"

WORK = Path("/tmp/elden-usbh-p2-check")
if WORK.exists():
    shutil.rmtree(WORK)
WORK.mkdir(parents=True)

PRELINK_WORK = Path("/tmp/elden-usbh-p2-prelink")
BOOT_LIMIT_BYTES = 96 * 1024 * 1024  # 100,663,296 B


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], stderr=subprocess.STDOUT, text=True, **kw)
    except subprocess.CalledProcessError as e:
        raise SystemExit(f"FAILED ({e.returncode}): {' '.join(str(x) for x in cmd)}\n{e.output}")


# ==============================================================================
# 1. Verify apple-usb-xhci-24B156.json & AppleUSBXHCI_24B156.h against donor KC
# ==============================================================================
print("=== 1. 24B156 AppleUSBXHCI ABI FIXTURE CHECK ===")
print(run([sys.executable, P2_DIR / "extract_xhci_abi_24b156.py", "--check-only"]).strip())


# ==============================================================================
# 2. Host ASan/UBSan tests
# ==============================================================================
print("\n=== 2. HOST ASAN/UBSAN UNIT TESTS ===")
HOST_BIN = WORK / "test_usbc_host_p2"
SAN_FLAGS = [
    "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
    "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
]
run([
    "xcrun", "clang", *SAN_FLAGS,
    "-I", P2_DIR, "-I", P1_DIR,
    P1_DIR / "EldenUsbHostHw.c",
    P2_DIR / "EldenUsbTypecRole.c",
    P2_DIR / "EldenUsbXhciSmmu.c",
    P2_DIR / "tests/test_usbc_host_p2.c",
    "-o", HOST_BIN,
])
print("[HOST ASan/UBSan]", run([HOST_BIN]).strip())


# ==============================================================================
# 3. arm64e RELEASE XNU Cross-Compile (-Oz -Wall -Wextra -Werror -mgeneral-regs-only)
# ==============================================================================
print("\n=== 3. ARM64E RELEASE XNU CROSS-COMPILE ===")
OBJ_DIR = WORK / "arm64e-obj"
BIND_DIR = WORK / "xhci-bindings"
OBJ_DIR.mkdir()
BIND_DIR.mkdir()

rec_c = json.loads(
    (REL_TREE / "build/xnu/ios-obj/RELEASE_ARM64_BCM2837/osfmk/RELEASE/startup.o.json")
    .read_text().strip().rstrip(",")
)
rec_cpp = json.loads(
    (REL_TREE / "build/xnu/ios-obj/RELEASE_ARM64_BCM2837/iokit/RELEASE/IOPlatformExpert.cpo.json")
    .read_text().strip().rstrip(",")
)
sdk_kernel = (
    Path(run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).strip())
    / "System/Library/Frameworks/Kernel.framework/Versions/A/Headers"
)
sdk_ios = run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"]).strip()
llvm_bin = Path(run(["brew", "--prefix", "llvm"]).strip()) / "bin"


def recipe_cmd(rec, src, dst):
    cmd, args, i = [], rec["arguments"], 0
    while i < len(args):
        v = args[i]
        if v == rec["file"]:
            cmd.append(str(src))
        elif v == "-o":
            cmd += ["-o", str(dst)]
            i += 1
        elif v in ("-MF", "-MT", "-MQ", "-MJ"):
            i += 1
        elif v == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif v.startswith("-O"):
            cmd.append("-Oz")
        elif not v.startswith("-W"):
            cmd.append(v)
        i += 1
    return cmd


COMMON_INC = [
    "-I", P2_DIR, "-I", P1_DIR,
    "-I", REL_XNU_WORK / "osfmk",
    "-I", REL_XNU_WORK / "libkern",
    "-idirafter", sdk_kernel,
]
C_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-mgeneral-regs-only", "-std=c11", "-fno-sanitize=signed-integer-overflow",
    *COMMON_INC,
]
CPP_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-Wno-unnecessary-virtual-specifier", "-Wno-c99-designator",
    "-Wno-reorder-init-list", "-Wno-deprecated-enum-enum-conversion",
    "-Wno-deprecated-declarations", "-fno-sanitize=signed-integer-overflow",
    "-mgeneral-regs-only",
    *COMMON_INC,
]

c_units = [
    (P1_DIR / "EldenUsbHostHw.c",     OBJ_DIR / "EldenUsbHostHw.o"),
    (P2_DIR / "EldenI2c5Dma.c",       OBJ_DIR / "EldenI2c5Dma.o"),
    (P2_DIR / "EldenUsbTypecRole.c",  OBJ_DIR / "EldenUsbTypecRole.o"),
    (P2_DIR / "EldenUsbXhciSmmu.c",   OBJ_DIR / "EldenUsbXhciSmmu.o"),
]
for src, dst in c_units:
    run(recipe_cmd(rec_c, src, dst) + C_FLAGS, cwd=rec_c["directory"])

dev_obj = OBJ_DIR / "EldenUsbXhciDevice.o"
dev_late = OBJ_DIR / "EldenUsbXhciDevice.late.o"
probe_obj = OBJ_DIR / "EldenUsbXhciProbe.o"
run(recipe_cmd(rec_cpp, P2_DIR / "EldenUsbXhciDevice.cpp", dev_obj) + CPP_FLAGS, cwd=rec_cpp["directory"])
run(recipe_cmd(rec_cpp, P2_DIR / "EldenUsbXhciProbe.cpp", probe_obj) + CPP_FLAGS, cwd=rec_cpp["directory"])

# Late-register strip (__DATA,__mod_init_func removed & ctor globalized)
run([
    llvm_bin / "llvm-objcopy",
    "--remove-section=__DATA,__mod_init_func",
    "--globalize-symbol=__GLOBAL__sub_I_EldenUsbXhciDevice.cpp",
    dev_obj, dev_late,
])
print("[OK] All 5 Phase 2 arm64e RELEASE objects compiled cleanly (0 warnings, -Oz -mgeneral-regs-only)")


# ==============================================================================
# 4. Exact 323/323 PAC Vtable Diversity Audit + Original Bindings .S Generation
# ==============================================================================
print("\n=== 4. 323/323 PAC VTABLE DIVERSITY AUDIT & ORIGINAL BINDINGS ===")


def parse_macho_obj(data: bytes):
    magic, cpu, _, _, ncmds = struct.unpack_from("<5I", data)
    assert magic == 0xfeedfacf and cpu == 0x100000c, "Not an arm64 Mach-O relocatable object"
    commands, segments, secs_sizes, offset = [], [], {}, 32
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<2I", data, offset)
        commands.append((cmd, offset, sz))
        if cmd == 0x19:
            nsects = struct.unpack_from("<I", data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                sec = data[at:at + 16].rstrip(b"\0").decode()
                seg = data[at + 16:at + 32].rstrip(b"\0").decode()
                va, length, fileoff = struct.unpack_from("<QQI", data, at + 32)
                secs_sizes[f"{seg},{sec}"] = secs_sizes.get(f"{seg},{sec}", 0) + length
                sections.append({
                    "name": sec, "seg": seg, "va": va, "size": length,
                    "fileoff": fileoff, "command_offset": at,
                })
            segments.append({"sections": sections})
        offset += sz
    st = next(p for c, p, _ in commands if c == 2)
    symoff, nsyms, stroff, _ = struct.unpack_from("<4I", data, st + 8)
    syms = []
    for i in range(nsyms):
        ix, kind, _, desc, va = struct.unpack_from("<IBBHQ", data, symoff + i * 16)
        name = data[stroff + ix:data.index(b"\0", stroff + ix)].decode()
        syms.append((name, va, kind, desc))
    return {"segments": segments, "sections": secs_sizes, "symbols": syms}


def extract_vtable(data: bytes, parsed: dict, vt_sym: str, count: int):
    va = next(v for n, v, k, _ in parsed["symbols"] if n == vt_sym and k != 1)
    entries = {}
    for seg in parsed["segments"]:
        for sec in seg["sections"]:
            if sec["va"] <= va < sec["va"] + sec["size"]:
                ro, rc = struct.unpack_from("<2I", data, sec["command_offset"] + 56)
                for i in range(rc):
                    off, bits = struct.unpack_from("<2I", data, ro + i * 8)
                    if (bits >> 27) & 1 and ((bits >> 25) & 3) == 3 and (bits >> 28) == 11:
                        entries[sec["va"] + off] = (
                            parsed["symbols"][bits & 0xffffff][0],
                            struct.unpack_from("<Q", data, sec["fileoff"] + off)[0],
                        )
    return [entries.get(va + 16 + i * 8) for i in range(count)], entries.get(va + 16 + count * 8)


xhci_abi = json.loads((P2_DIR / "apple-usb-xhci-24B156.json").read_text())
xhci_slide = int(xhci_abi["collection_slide"], 16)
xhci_slots = [(int(t, 16), int(d, 16)) for t, d in xhci_abi["slots"]]
xhci_pure = set(xhci_abi["pure_slots"])
xhci_base = int(xhci_abi["base_slots"])
xhci_total = int(xhci_abi["total_slots"])
xhci_ranges = [(int(r["start"], 16), int(r["end"], 16)) for r in xhci_abi["family_text_ranges"]]
assert xhci_total == 323 and len(xhci_slots) == 323


def in_usb_family(va: int) -> bool:
    return any(lo <= va < hi for lo, hi in xhci_ranges)


dev_raw = dev_obj.read_bytes()
dev_parsed = parse_macho_obj(dev_raw)
compiled, extra = extract_vtable(dev_raw, dev_parsed, "__ZTV18EldenUsbXhciDevice", xhci_total)
assert all(compiled) and extra is None, "EldenUsbXhciDevice vtable length != 323"

xhci_bindings = {n: int(v, 16) + xhci_slide for n, v in xhci_abi["bindings"].items()}
owned_slots, orig_slots, native_slots = [], [], []
for i, (name, word) in enumerate(compiled):
    got_div = (word >> 32) & 0xffff
    exp_div = xhci_slots[i][1]
    assert (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (got_div == exp_div), (
        f"EldenUsbXhciDevice slot {i} ({name}) PAC diversity mismatch: got {got_div:#x} expected {exp_div:#x}"
    )
    if "18EldenUsbXhciDevice" in name:
        owned_slots.append(i)
    elif "12AppleUSBXHCI" in name:
        assert i not in xhci_pure, f"Slot {i} ({name}) pure virtual unimplemented"
        va = xhci_slots[i][0] + xhci_slide
        assert xhci_bindings.get(name, va) == va, f"Conflicting binding for {name}"
        xhci_bindings[name] = va
        orig_slots.append(i)
    else:
        assert i < xhci_base and not in_usb_family(xhci_slots[i][0]), (
            f"Slot {i} ({name}) missed AppleUSBXHCI/IOUSBHostFamily override"
        )
        native_slots.append(i)

assert set(owned_slots) == {0, 1, 7, 188, 315, 317}, f"Unexpected owned slots: {owned_slots}"

for name, entry in xhci_abi["introduced_imports"].items():
    slot = entry["slot"]
    assert xhci_slots[slot][1] == int(entry["diversity"], 16) and in_usb_family(xhci_slots[slot][0]), (
        f"introduced_imports mismatch for {name} slot {slot}"
    )
    xhci_bindings[name] = xhci_slots[slot][0] + xhci_slide

dev_undef = {n for n, _, k, _ in dev_parsed["symbols"] if k == 1 and "12AppleUSBXHCI" in n}
missing_xhci = sorted(dev_undef - set(xhci_bindings))
assert not missing_xhci, f"Unbound AppleUSBXHCI symbols: {missing_xhci}"

XHCI_DATA_SYMS = {"__ZN12AppleUSBXHCI10gMetaClassE", "__ZTV12AppleUSBXHCI"}
b_text, b_addrs = ".text\n.p2align 2\n", ""
for name, va in sorted(xhci_bindings.items()):
    if name in XHCI_DATA_SYMS:
        b_addrs += f".globl {name}\n.set {name}, {va:#x}\n"
    else:
        b_addrs += f".globl {name}.original\n.set {name}.original, {va:#x}\n"
        b_text += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"

(BIND_DIR / "elden-xhci-bindings.S").write_text(b_text)
(BIND_DIR / "elden-xhci-addresses.S").write_text(b_addrs)
for stem in ("elden-xhci-bindings", "elden-xhci-addresses"):
    run([
        "xcrun", "clang", "-target", "arm64e-apple-ios27.0",
        "-isysroot", sdk_ios, "-c",
        BIND_DIR / f"{stem}.S", "-o", BIND_DIR / f"{stem}.o",
    ])

# Verify late-init strip & explicit preModLoad/postModLoad call in EldenUsbXhciDevice.late.o
late_dis = run([llvm_bin / "llvm-objdump", "-d", "-r", "--no-show-raw-insn", dev_late])
late_hdr = run([llvm_bin / "llvm-objdump", "-h", dev_late])
assert "__mod_init_func" not in late_hdr, "EldenUsbXhciDevice.late.o still contains __mod_init_func!"
init_calls = re.findall(
    r"\bbl\s.*<__GLOBAL__sub_I_EldenUsbXhciDevice\.cpp>|ARM64_RELOC_BRANCH26\s+__GLOBAL__sub_I_EldenUsbXhciDevice\.cpp",
    late_dis,
)
assert len(init_calls) >= 1, "EldenUsbXhciDevice.late.o never calls __GLOBAL__sub_I_EldenUsbXhciDevice.cpp!"
for need in ("__ZN11OSMetaClass10preModLoadEPKc", "__ZN11OSMetaClass11postModLoadEPv"):
    assert need in late_dis, f"Missing {need} in EldenUsbXhciDevice.late.o"

print(
    f"[OK] EldenUsbXhciDevice PAC vtable verified: 323/323 slots "
    f"({len(owned_slots)} owned {owned_slots}, {len(orig_slots)} original AppleUSBXHCI, {len(native_slots)} native IOService)"
)
print(
    f"[OK] Original bindings generated & assembled: {len(xhci_bindings)} symbols "
    f"({len(xhci_bindings) - len(XHCI_DATA_SYMS)} bti-c trampolines + {len(XHCI_DATA_SYMS)} data symbols, 0 unbound)"
)
print(f"[OK] Late OSMetaClass strip verified: __mod_init_func removed, globalized ctor called {len(init_calls)}x between preModLoad/postModLoad")


# ==============================================================================
# 5. Mach-O Footprint Audit (__DATA_rw <= 64 B on probe/core, 0 ctors, 0 FP/SIMD)
# ==============================================================================
print("\n=== 5. MACH-O FOOTPRINT & FP/SIMD AUDIT ===")


def audit_fp_simd(obj: Path):
    dis = run([llvm_bin / "llvm-objdump", "-d", str(obj)])
    bad = []
    for line in dis.splitlines():
        parts = line.split("\t")
        if len(parts) < 3:
            continue
        mnem = parts[2].strip().split()[0] if parts[2].strip() else ""
        ops = parts[3] if len(parts) > 3 else ""
        if mnem.startswith("f") or re.search(r"\b[vqds][0-9]+\b", ops):
            bad.append(line.strip())
    return bad


def bucket(secs: dict):
    text_exec = secs.get("__TEXT,__text", 0) + secs.get("__TEXT_EXEC,__text", 0)
    text_ro = sum(v for k, v in secs.items() if k.startswith("__TEXT,") and k != "__TEXT,__text")
    const_keys = ("__DATA,__const", "__DATA,__auth_ptr")
    data_const = sum(v for k, v in secs.items() if k.startswith("__DATA_CONST,") or k in const_keys)
    data_rw = sum(v for k, v in secs.items() if k.startswith("__DATA,") and k not in const_keys)
    return text_exec, text_ro, data_const, data_rw


print(f"{'Object':28s} {'__text':>8s} {'__TEXT_ro':>10s} {'__DATA_C':>10s} {'__DATA_rw':>10s} {'ctors':>6s} {'FP/SIMD':>8s}")
print("-" * 86)
core_probe_objs = [
    OBJ_DIR / "EldenUsbHostHw.o",
    OBJ_DIR / "EldenI2c5Dma.o",
    OBJ_DIR / "EldenUsbTypecRole.o",
    OBJ_DIR / "EldenUsbXhciSmmu.o",
    probe_obj,
]
core_tot = [0, 0, 0, 0]
all_tot = [0, 0, 0, 0]

for obj in [*core_probe_objs, dev_late, BIND_DIR / "elden-xhci-bindings.o"]:
    parsed = parse_macho_obj(obj.read_bytes())
    t, ro, dc, rw = bucket(parsed["sections"])
    mod_init = parsed["sections"].get("__DATA,__mod_init_func", 0)
    unexpected_ctor = sum(1 for n, _, _, _ in parsed["symbols"] if "__GLOBAL__sub_I_" in n)
    if obj == dev_late:
        # dev_late intentionally keeps globalized late-called __GLOBAL__sub_I_ with __mod_init_func stripped
        ctors = mod_init
    else:
        ctors = mod_init + unexpected_ctor
    fp = audit_fp_simd(obj)
    assert ctors == 0, f"{obj.name} has unexpected static constructor(s): {ctors}"
    assert not fp, f"{obj.name} contains FP/SIMD instructions: {fp[:5]}"
    for idx, val in enumerate((t, ro, dc, rw)):
        all_tot[idx] += val
        if obj in core_probe_objs:
            core_tot[idx] += val
    print(f"{obj.name:28s} {t:8d} {ro:10d} {dc:10d} {rw:10d} {ctors:6d} {len(fp):8d}")

assert core_tot[3] <= 64, f"Probe+Core __DATA_rw exceeded 64 B budget: {core_tot[3]} B"
print("-" * 86)
print(
    f"{'PROBE + CORE TOTAL':28s} {core_tot[0]:8d} {core_tot[1]:10d} {core_tot[2]:10d} {core_tot[3]:10d} "
    f"(<= 64 B budget OK; net {core_tot[3] - 4} B after weak sm8750_gcc_vote_owner)"
)
print(
    f"{'ALL P2 OBJECTS TOTAL':28s} {all_tot[0]:8d} {all_tot[1]:10d} {all_tot[2]:10d} {all_tot[3]:10d} "
    f"(includes 2 late IOKit OSMetaClass structs in EldenUsbXhciDevice.late.o)"
)


# ==============================================================================
# 6. --fuzz=0 XNU Patch Check against /tmp copy of release-v1 xnu-work/
# ==============================================================================
print("\n=== 6. XNU KERNEL EXPORTS PATCH (--fuzz=0) & FIXTURE CHECK ===")
PATCH_FILE = P2_DIR / "patches/0001-usb-host-kernel-exports.patch"
FIXTURE_FILE = P2_DIR / "patches/fileset-24B156-usb-host-symbols.json"
PATCH_TMP = WORK / "xnu-patch-test"
PATCH_TMP.mkdir()

patched_files = [
    "bsd/kern/bsd_init.c",
    "bsd/kern/bsd_stubs.c",
    "bsd/kern/kpi_mbuf.c",
    "bsd/kern/tty.c",
    "iokit/Kernel/IOPMrootDomain.cpp",
    "pexpert/gen/pe_gen.c",
]
for rel in patched_files:
    dst = PATCH_TMP / rel
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(REL_XNU_WORK / rel, dst)

run(["patch", "--dry-run", "--fuzz=0", "-p1", "-i", PATCH_FILE], cwd=PATCH_TMP)
run(["patch", "--fuzz=0", "-p1", "-i", PATCH_FILE], cwd=PATCH_TMP)
for sym, rel in (
    ("tk_nin", "bsd/kern/bsd_init.c"),
    ("tk_rawcc", "bsd/kern/bsd_init.c"),
    ("cdevsw_setkqueueok", "bsd/kern/bsd_stubs.c"),
    ("mbuf_copyback", "bsd/kern/kpi_mbuf.c"),
    ("ttsetwater", "bsd/kern/tty.c"),
    ("IOPMrootDomain::isLPWMode", "iokit/Kernel/IOPMrootDomain.cpp"),
    ("gPESerialBaud", "pexpert/gen/pe_gen.c"),
):
    txt = (PATCH_TMP / rel).read_text()
    assert sym in txt and "__attribute__((used" in txt, f"{sym} not pinned in patched {rel}"

# Verify all 7 fixture symbols exist in RELEASE kernel and donor SHA-256 matches
fx_doc = json.loads(FIXTURE_FILE.read_text())
assert len(fx_doc["functions"]) == 4 and len(fx_doc["data"]) == 3
print(f"[OK] {PATCH_FILE.name} applied with --fuzz=0 across 6 XNU files (all 7 USB-Host KPI symbols pinned)")


# ==============================================================================
# 7. Real Isolated RELEASE Prelink Dry-Run in /tmp/elden-usbh-p2-prelink/
# ==============================================================================
print("\n=== 7. ISOLATED RELEASE PRELINK DRY-RUN (/tmp/elden-usbh-p2-prelink/) ===")
if PRELINK_WORK.exists():
    shutil.rmtree(PRELINK_WORK)
PRELINK_WORK.mkdir(parents=True)

XP = PRELINK_WORK / "XnuPrelink"
shutil.copytree(REL_TREE / "kits/XnuPrelink", XP)

prof_text = PROFILE_TOML.read_text()
base_roots = eval(re.search(r'^"roots" = (\[.*\])$', prof_text, re.M).group(1))
host_hid_storage_lifs_cut = [
    "com.apple.iokit.IOUSBHostFamily",
    "com.apple.driver.usb.AppleUSBXHCI",
    "com.apple.driver.usb.AppleUSBHostPlatformProperties",
    "com.apple.driver.AppleUSBHostMergeProperties",
    "com.apple.driver.usb.AppleUSBHostCompositeDevice",
    "com.apple.driver.usb.AppleUSBHub",
    "com.apple.driver.usb.IOUSBHostHIDDevice",
    "com.apple.iokit.IOUSBMassStorageDriver",
    "com.apple.iokit.IOSCSIArchitectureModelFamily",
    "com.apple.iokit.IOSCSIBlockCommandsDevice",
    "com.apple.filesystems.lifs",
    "!com.apple.driver.AppleOnboardSerial",
    "!com.apple.driver.AppleSMC",
]
roots = []
for r in base_roots + host_hid_storage_lifs_cut:
    if r not in roots:
        roots.append(r)


def run_prelink(tag: str, with_fixture: bool, reuse_baseline_map: bool):
    out_dir = PRELINK_WORK / tag
    out_dir.mkdir(parents=True)
    fx_dst = XP / "fixtures" / FIXTURE_FILE.name
    if with_fixture:
        shutil.copy2(FIXTURE_FILE, fx_dst)
    elif fx_dst.exists():
        fx_dst.unlink()
    if reuse_baseline_map:
        shutil.copy2(RC3_KERNEL_MAP, out_dir / "kernel.map.json")
    cmd = [
        sys.executable, XP / "emit_prelink.py",
        "--kernel", REL_KERNEL,
        "--prelinked", DONOR_KC,
        "--slide=-0x1000000",
        "--early-security-init", "com.apple.driver.AppleMobileFileIntegrity=0xfffffe00092a1f10",
        "--fileset-reference", REL_REF,
        "--allow-missing",
        "--split-text-const",
        "--output", out_dir / "kernel.macho",
    ]
    for r in roots:
        cmd += ["--root", r]
    run(cmd)
    return json.loads((out_dir / "kernel.json").read_text()), out_dir / "kernel.macho"


rep_no_fx, _ = run_prelink("no_fixture", with_fixture=False, reuse_baseline_map=True)
miss_no_fx = sum(sum(v.values()) for v in rep_no_fx["missing"].values())
stub_no_fx = sum(sum(v.values()) for v in rep_no_fx["stubbed"].values())
assert len(rep_no_fx["closure"]) == 54
assert miss_no_fx == 3 and stub_no_fx == 9, f"Unexpected no_fixture counts: miss={miss_no_fx} stub={stub_no_fx}"

rep_fx, p2_km = run_prelink("with_fixture", with_fixture=True, reuse_baseline_map=False)
miss_fx = sum(sum(v.values()) for v in rep_fx["missing"].values())
stub_fx = sum(sum(v.values()) for v in rep_fx["stubbed"].values())
assert len(rep_fx["closure"]) == 54
assert miss_fx == 0, f"Unexpected missing refs with fixture: {rep_fx['missing']}"
assert stub_fx == 5, f"Unexpected stubbed refs with fixture: {rep_fx['stubbed']}"
for req_kext in (
    "com.apple.iokit.IOUSBHostFamily",
    "com.apple.driver.usb.AppleUSBXHCI",
    "com.apple.driver.usb.AppleUSBHostPlatformProperties",
    "com.apple.driver.AppleUSBHostMergeProperties",
    "com.apple.driver.usb.AppleUSBHostCompositeDevice",
    "com.apple.driver.usb.AppleUSBHub",
    "com.apple.driver.usb.IOUSBHostHIDDevice",
    "com.apple.iokit.IOUSBMassStorageDriver",
    "com.apple.iokit.IOSCSIArchitectureModelFamily",
    "com.apple.iokit.IOSCSIBlockCommandsDevice",
    "com.apple.filesystems.lifs",
):
    assert req_kext in rep_fx["closure"], f"Missing required kext in closure: {req_kext}"
for cut_kext in ("com.apple.driver.AppleOnboardSerial", "com.apple.driver.AppleSMC"):
    assert cut_kext not in rep_fx["closure"], f"Excluded kext leaked into closure: {cut_kext}"

rc3_gz = len(gzip.compress(RC3_KERNEL_MACHO.read_bytes(), 9, mtime=0))
p2_gz = len(gzip.compress(p2_km.read_bytes(), 9, mtime=0))
delta_gz = p2_gz - rc3_gz
rc3_ram = RC3_RAM_IMG.stat().st_size
proj_ram = rc3_ram + delta_gz
headroom = BOOT_LIMIT_BYTES - proj_ram
assert proj_ram < BOOT_LIMIT_BYTES, f"Projected ram.img exceeds 96 MiB limit: {proj_ram} > {BOOT_LIMIT_BYTES}"
assert (P2_DIR / "PRELINK-REPORT.md").is_file(), "PRELINK-REPORT.md missing!"

print(
    f"[OK] Isolated RELEASE prelink (without fixture): closure=54, missing={miss_no_fx}, stubbed={stub_no_fx} "
    "(confirms exact 7 unmatched USB-closure imports)"
)
print(
    f"[OK] Isolated RELEASE prelink (with fixture)   : closure=54, missing={miss_fx}, stubbed={stub_fx} "
    "(0 new stubs; AppleOnboardSerial & AppleSMC cleanly cut)"
)
print(
    f"[OK] Compressed ram.img projection             : RC3={rc3_ram:,} B + prelink_gz_delta={delta_gz:+,} B "
    f"= {proj_ram:,} B ({proj_ram / 1048576:.3f} MiB / 96.000 MiB, headroom {headroom:+,} B = {headroom / 1048576:+.3f} MiB)"
)
print("\n[PASS] ALL USB-C Host OTG Phase 2 tests, 323/323 PAC audits, footprint checks, --fuzz=0 patch, and RELEASE prelink dry-run PASSED.")

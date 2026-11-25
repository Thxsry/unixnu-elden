#!/usr/bin/env python3
"""Host ASan/UBSan test runner + arm64e XNU 24B156 cross-compile & Mach-O footprint auditor
+ 24B156 donor kernelcache external display kext check for artifacts/24b156/dp-altmode/.

Strictly READ-ONLY against all live build stages (.24b156-home-direct.v3/, etc.);
writes temporary build outputs only under /tmp/elden-dp-altmode-check/.
"""
import hashlib
import json
import plistlib
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

DP_DIR = Path(__file__).resolve().parent
STAGE = Path("<ELDEN_REPO>/drivers/.24b156-home-direct.v3")
TREE = STAGE / "out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree"
KC_PATH = Path("<LOCAL_INPUTS>/ipados-27.2.1-24B156/decompressed/kernelcache.im4p.decompressed")
PROFILE_PATH = Path("<ELDEN_REPO>/drivers/prelink-upstream/profiles/os/ipados-27.2.1-24B156/profile.toml")
XNUPRELINK_DIR = Path("<UNIXNU_ROOT>/kits/XnuPrelink")

WORK = Path("/tmp/elden-dp-altmode-check")
if WORK.exists():
    shutil.rmtree(WORK)
WORK.mkdir(parents=True)


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], stderr=subprocess.STDOUT, text=True, **kw)
    except subprocess.CalledProcessError as e:
        raise SystemExit(f"FAILED ({e.returncode}): {' '.join(str(x) for x in cmd)}\n{e.output}")


# ---------------- 1. Host ASan/UBSan Unit Tests ----------------
HOST_BIN = WORK / "test_dp_altmode"
SAN_FLAGS = [
    "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
    "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
]
C_SOURCES = [
    DP_DIR / "EldenDpPhy.c",
    DP_DIR / "EldenDpAux.c",
    DP_DIR / "EldenDpLink.c",
]
run([
    "xcrun", "clang", *SAN_FLAGS,
    "-I", DP_DIR,
    *C_SOURCES,
    DP_DIR / "tests/test_dp_altmode.c",
    "-o", HOST_BIN,
])
host_out = run([HOST_BIN]).strip()
print(f"[HOST ASan/UBSan] {host_out}")


# ---------------- 2. Cross-compile arm64e XNU 24B156 Kernel Objects ----------------
OBJ_DIR = WORK / "arm64e-obj"
OBJ_DIR.mkdir()

rec_c = json.loads(
    (TREE / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json")
    .read_text().strip().rstrip(",")
)
rec_cpp = json.loads(
    (TREE / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    .read_text().strip().rstrip(",")
)
sdk_kernel = (
    Path(run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).strip())
    / "System/Library/Frameworks/Kernel.framework/Versions/A/Headers"
)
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


XNU_OSFMK = TREE / ".cache/xnu-work/osfmk"
XNU_LIBKERN = TREE / ".cache/xnu-work/libkern"
COMMON_INC = ["-I", DP_DIR, "-I", XNU_OSFMK, "-I", XNU_LIBKERN, "-idirafter", sdk_kernel]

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

objs = []
for src in C_SOURCES:
    dst = OBJ_DIR / f"{src.stem}.o"
    run(recipe_cmd(rec_c, src, dst) + C_FLAGS, cwd=rec_c["directory"])
    objs.append(dst)

probe_obj = OBJ_DIR / "EldenDpProbe.o"
run(recipe_cmd(rec_cpp, DP_DIR / "EldenDpProbe.cpp", probe_obj) + CPP_FLAGS, cwd=rec_cpp["directory"])
objs.append(probe_obj)
print("[OK] arm64e XNU cross-compile passed with 0 warnings (-Oz -Wall -Wextra -Werror -mgeneral-regs-only)")


# ---------------- 3. Audit Mach-O Sections, Static Ctors, FP/SIMD & Runtime Symbols ----------------
def parse_obj(path: Path):
    data = path.read_bytes()
    magic, cpu, _, _, ncmds = struct.unpack_from("<5I", data)
    assert magic == 0xfeedfacf and cpu == 0x100000c, f"Unexpected Mach-O header in {path}"
    off = 32
    secs = {}
    syms = []
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<2I", data, off)
        if cmd == 0x19:
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            for i in range(nsects):
                at = off + 72 + 80 * i
                sec = data[at:at + 16].rstrip(b"\0").decode()
                seg = data[at + 16:at + 32].rstrip(b"\0").decode()
                _, length = struct.unpack_from("<QQ", data, at + 32)
                secs[f"{seg},{sec}"] = secs.get(f"{seg},{sec}", 0) + length
        elif cmd == 2:
            symoff, nsyms, stroff, _ = struct.unpack_from("<4I", data, off + 8)
            for i in range(nsyms):
                ix, kind, _, _, _ = struct.unpack_from("<IBBHQ", data, symoff + i * 16)
                name = data[stroff + ix:data.index(b"\0", stroff + ix)].decode()
                syms.append((name, kind))
        off += sz
    return secs, syms


def audit_fp_simd(obj: Path):
    dis = run([llvm_bin / "llvm-objdump", "-d", str(obj)])
    bad = []
    for line in dis.splitlines():
        parts = line.split("\t")
        if len(parts) < 3:
            continue
        mnem = parts[2].strip().split()[0] if parts[2].strip() else ""
        ops = parts[3] if len(parts) > 3 else ""
        if mnem.startswith("f"):
            bad.append(line.strip())
        elif re.search(r"\b[vqds][0-9]+\b", ops):
            bad.append(line.strip())
    return bad


def bucket(secs):
    text_exec = secs.get("__TEXT,__text", 0) + secs.get("__TEXT_EXEC,__text", 0)
    text_ro = sum(v for k, v in secs.items() if k.startswith("__TEXT,") and k != "__TEXT,__text")
    const_keys = ("__DATA,__const", "__DATA,__auth_ptr")
    data_const = sum(v for k, v in secs.items() if k.startswith("__DATA_CONST,") or k in const_keys)
    data_rw = sum(v for k, v in secs.items() if k.startswith("__DATA,") and k not in const_keys)
    return text_exec, text_ro, data_const, data_rw


FORBIDDEN_HELPERS = {"___udivti3", "___divti3", "___umodti3", "___modti3", "___fixdfsi", "___floatdidf"}

print("\n=== ARM64E KERNEL OBJECT AUDIT ===")
print(f"{'Object':22s} {'__text':>8s} {'__TEXT_ro':>10s} {'__DATA_C':>10s} {'__DATA_rw':>10s} {'ctors':>6s} {'FP/SIMD':>8s}")
tot = [0, 0, 0, 0]
for o in objs:
    secs, syms = parse_obj(o)
    t, ro, dc, rw = bucket(secs)
    ctors = secs.get("__DATA,__mod_init_func", 0) + sum(1 for n, _ in syms if "__GLOBAL__sub_I_" in n)
    fp = audit_fp_simd(o)
    bad_rt = [n for n, kind in syms if (kind & 0x0e) == 0 and n in FORBIDDEN_HELPERS]
    assert ctors == 0, f"{o.name} has static constructors!"
    assert not fp, f"{o.name} has FP/SIMD instructions: {fp[:5]}"
    assert not bad_rt, f"{o.name} references forbidden runtime helpers: {bad_rt}"
    for idx, val in enumerate((t, ro, dc, rw)):
        tot[idx] += val
    print(f"{o.name:22s} {t:8d} {ro:10d} {dc:10d} {rw:10d} {ctors:6d} {len(fp):8d}")

assert tot[3] <= 64, f"__DATA_rw budget exceeded: {tot[3]} B > 64 B"
print("-" * 80)
print(f"{'DP-ALTMODE TOTAL':22s} {tot[0]:8d} {tot[1]:10d} {tot[2]:10d} {tot[3]:10d} (limit <= 64 B OK)")


# ---------------- 4. Audit 24B156 Prelinked External Display Stack ----------------
sys.path.insert(0, str(XNUPRELINK_DIR))
import kc_image  # noqa: E402

kc_bytes = KC_PATH.read_bytes()
kc_sha = hashlib.sha256(kc_bytes).hexdigest()
assert kc_sha == "26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4", f"Unexpected donor KC sha256: {kc_sha}"

prof_txt = PROFILE_PATH.read_text()
roots = set(re.findall(r'"([^"]+)"', re.search(r'"roots"\s*=\s*\[(.*?)\]', prof_txt, re.S).group(1)))

img = kc_image.Image(kc_bytes)
sec = next(s for s in img.sections if s["segment"] == "__PRELINK_INFO" and s["name"] == "__info")
raw_plist = img.read(sec["va"], sec["size"]).split(b"\0", 1)[0]
prelink_info = {e["CFBundleIdentifier"]: e for e in plistlib.loads(raw_plist)["_PrelinkInfoDictionary"]}

REQUIRED_PRELINKED = [
    "com.apple.iokit.IOMobileGraphicsFamily",
    "com.apple.iokit.IOAVFamily",
    "com.apple.iokit.IOHDCPFamily",
    "com.apple.iokit.IOCECFamily",
]
print("\n=== 24B156 EXTERNAL DISPLAY KEXT PRELINK AUDIT ===")
for bid in REQUIRED_PRELINKED:
    assert bid in roots, f"{bid} missing from 24B156 profile.toml roots!"
    assert bid in prelink_info, f"{bid} missing from 24B156 donor kernelcache!"
    sz = prelink_info[bid].get("_PrelinkExecutableSize", 0)
    print(f"  [PRELINKED OK] {bid:44s} ({sz:>7,d} B)")

print("\n[PASS] All ASan/UBSan tests, arm64e kernel builds, Mach-O footprint checks, and 24B156 display audits passed.")

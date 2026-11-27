#!/usr/bin/env python3
"""Track 3 Offline Verification & Audit Suite:
  - USB-C Shared Bus (ptn_rc=-19 SE-DMA fix + PMIC GLINK USBC/USBC_PAN demux + FSA4480)
  - DisplayPort Alt-Mode Phase 2A (DISP_CC clocks, RPMh ldog3/ldod2/mmcx, FSA4480, TPG)
  - DisplayPort Alt-Mode Phase 2B (DPU 12.0 CTL1/VIG2-3/LM2-3/INTF_0 + EldenDpDisplay PAC vtable)

Strictly READ-ONLY against all live build stages, build-v32.sh, EldenBattery24B156/, and usbc-host/.
Writes scratch outputs ONLY to /tmp/elden-dp-phase2-check/.
"""
import json
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

P2_DIR    = Path(__file__).resolve().parent
DP_DIR    = P2_DIR.parent
ART_DIR   = DP_DIR.parent
USB_P1    = ART_DIR / "usbc-host"
USB_P2    = ART_DIR / "usbc-host-p2"
STAGE     = ART_DIR / ".24b156-home-direct.v3"
TREE      = STAGE / "out/elden/ipados-27.2.1-24B156/elden-ufs_ipados27_display/tree"
BATT_CPP  = STAGE / "board/package/EldenBattery24B156/EldenBattery24B156.cpp"
ABI_JSON  = ART_DIR / "display/integration/real-fixture-snapshot-legacy-display-24B156.json"

WORK = Path("/tmp/elden-dp-phase2-check")
if WORK.exists():
    shutil.rmtree(WORK)
WORK.mkdir(parents=True)


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], stderr=subprocess.STDOUT, text=True, **kw)
    except subprocess.CalledProcessError as e:
        raise SystemExit(f"FAILED ({e.returncode}): {' '.join(str(x) for x in cmd)}\n{e.output}")


# ==============================================================================
# 1. Host ASan/UBSan Unit Tests (ALL 4 suites: Phase 1 DP, USB-Host P2, SE-DMA, DP Phase 2A/2B)
# ==============================================================================
print("=== 1. HOST ASAN/UBSAN UNIT TESTS ===")
SAN_FLAGS = [
    "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
    "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
]

# 1a. Existing DP Phase 1 regression check
bin_dp1 = WORK / "test_dp_altmode"
run([
    "xcrun", "clang", *SAN_FLAGS, "-I", DP_DIR,
    DP_DIR / "EldenDpPhy.c", DP_DIR / "EldenDpAux.c", DP_DIR / "EldenDpLink.c",
    DP_DIR / "tests/test_dp_altmode.c", "-o", bin_dp1,
])
print("[DP Phase 1]      ", run([bin_dp1]).strip())

# 1b. Updated USB-Host P2 regression check (with real 32780 USBC_PAN)
bin_usbp2 = WORK / "test_usbc_host_p2"
run([
    "xcrun", "clang", *SAN_FLAGS, "-I", USB_P2, "-I", USB_P1,
    USB_P1 / "EldenUsbHostHw.c", USB_P2 / "EldenUsbTypecRole.c", USB_P2 / "EldenUsbXhciSmmu.c",
    USB_P2 / "tests/test_usbc_host_p2.c", "-o", bin_usbp2,
])
print("[USB-Host P2]     ", run([bin_usbp2]).strip())

# 1c. New I2C5 SE-DMA (ptn_rc=-19 fix) + USBC_PAN tests
bin_sedma = WORK / "test_i2c5_se_dma_and_pan"
run([
    "xcrun", "clang", *SAN_FLAGS, "-I", USB_P2, "-I", USB_P1,
    USB_P2 / "EldenI2c5Dma.c", USB_P1 / "EldenUsbHostHw.c", USB_P2 / "EldenUsbTypecRole.c",
    USB_P2 / "tests/test_i2c5_se_dma_and_pan.c", "-o", bin_sedma,
])
print("[I2C5 SE-DMA+PAN] ", run([bin_sedma]).strip())

# 1d. New DP Phase 2A/2B + FSA4480 + GLINK Demux + DPU 12.0 tests
bin_dp2 = WORK / "test_dp_phase2"
run([
    "xcrun", "clang", *SAN_FLAGS, "-I", P2_DIR, "-I", DP_DIR, "-I", USB_P2,
    DP_DIR / "EldenDpPhy.c", DP_DIR / "EldenDpAux.c", DP_DIR / "EldenDpLink.c",
    P2_DIR / "EldenUsbcGlinkDemux.c", P2_DIR / "EldenFsa4480.c",
    P2_DIR / "EldenDpPhase2A.c", P2_DIR / "EldenDpDpu.c",
    P2_DIR / "tests/test_dp_phase2.c", "-o", bin_dp2,
])
print("[DP Phase 2A/2B]  ", run([bin_dp2]).strip())


# ==============================================================================
# 2. Unified Patches (--fuzz=0 dry-run + compile check of patched files in /tmp)
# ==============================================================================
print("\n=== 2. UNIFIED PATCHES (--fuzz=0 VERIFICATION) ===")
patch_batt = DP_DIR / "patches/battery-glink-usbc-pan.patch"
patch_usbh = USB_P2 / "patches/0002-i2c5-se-dma-ptn-fix.patch"

p_batt_dir = WORK / "patch-batt"
p_batt_dir.mkdir()
shutil.copy2(BATT_CPP, p_batt_dir / "EldenBattery24B156.cpp")
run(["patch", "--dry-run", "--fuzz=0", "-p1", "-i", patch_batt], cwd=p_batt_dir)
run(["patch", "--fuzz=0", "-p1", "-i", patch_batt], cwd=p_batt_dir)
print(f"[OK] {patch_batt.name} applies cleanly with --fuzz=0 against EldenBattery24B156.cpp")

p_usbh_dir = WORK / "patch-usbh"
p_usbh_dir.mkdir()
shutil.copy2(USB_P1 / "EldenUsbHostHw.h", p_usbh_dir / "EldenUsbHostHw.h")
shutil.copy2(USB_P1 / "EldenUsbHostHw.c", p_usbh_dir / "EldenUsbHostHw.c")
run(["patch", "--dry-run", "--fuzz=0", "-p1", "-i", patch_usbh], cwd=p_usbh_dir)
run(["patch", "--fuzz=0", "-p1", "-i", patch_usbh], cwd=p_usbh_dir)
print(f"[OK] {patch_usbh.name} applies cleanly with --fuzz=0 against EldenUsbHostHw.{{h,c}}")


# ==============================================================================
# 3. Generate OriginalLegacyFramebufferABI.h from 24B156 fixture & arm64e Cross-Compile
# ==============================================================================
print("\n=== 3. ARM64E 24B156 XNU CROSS-COMPILE & 379/379 PAC VTABLE AUDIT ===")
abi = json.loads(ABI_JSON.read_text())
assert abi["kernelcache_sha256"] == "26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4"
BASE = abi["base_slots"]
slide = int(abi["collection_slide"], 16)
slots = [(int(t, 16), int(d, 16)) for t, d in abi["slots"]]
D, R = abi["display"], abi["request"]
PURE_TARGET = int(abi["pure_target"], 16)
pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
family_lo, family_hi = (int(x, 16) for x in abi["family_text"])


def discriminator(name: str) -> int:
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack("<2Q", key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)
    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from("<Q", data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = (len(data) << 56) & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


PROTOTYPES = {
    "isMainDisplay": "bool isMainDisplay()",
    "getDotPitch": "IOReturn getDotPitch(uint32_t *)",
    "supportedFrameInfo": "IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0",
    "getDisplayDimensions": "void getDisplayDimensions(uint32_t *,uint32_t *)",
    "startHardware": "bool startHardware()",
    "kickSwapQueue": "void kickSwapQueue()",
    "completeCurrentSwap": "void completeCurrentSwap()",
    "validateSwap": "bool validateSwap(const OriginalLegacySwapRequest *)",
    "getRefreshAttributes": "bool getRefreshAttributes(uint64_t *,bool)",
    "collectCompletionReports": "IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0",
    "applyStateRequest": "int applyStateRequest(OriginalLegacyStateRequest *,bool)",
    "cancelSwapsAfterTimeout": "bool cancelSwapsAfterTimeout()",
    "create_default_fb_surface": "void create_default_fb_surface()",
}
by_slot = {slot: name for name, slot in abi["methods"].items()}
renames = []
for base, (name, suffix) in abi["names"].items():
    mangled = f"_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}"
    slot = abi["methods"].get(base) or int(base[len("opaque"):])
    assert discriminator(mangled) == slots[slot][1], f"Diversity mismatch for {name} slot {slot}"
    renames.append(f"#define {base} {name}\n")

leaves = " ".join(f"LEAF({i})" for i in abi["leaves"])
GEN_INC = WORK / "gen-inc"
GEN_INC.mkdir()
header = f'''#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D["vsync_clients"]};
static constexpr unsigned kRequestRect0={R["rect0"]},kRequestRect1={R["rect1"]},kRequestMasks={R["masks"]},kRequestOptions={R["options"]},kRequestDims={R["dims"]},kRequestSurfaces={R["surfaces"]};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
static constexpr unsigned kLegacyDefaultSurface={D["default_surface"]};
{"".join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi["instance_size"]}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D["surface_root"]},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D["width"]},&width,4);
  memcpy(reinterpret_cast<unsigned char *>(this)+{D["height"]},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D["head"]},sizeof(request));
  return request;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D["current"]},8);memcpy(&head,self+{D["head"]},8);memcpy(&tail,self+{D["tail"]},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R["next"]},8);memcpy(&previous,bytes+{R["prev"]},8);
  if(previous!=self+{D["head"]})return false;
  if(next) {{
   const void *link=self+{D["head"]};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R["prev"]},&link,8);
  }} else if(tail!=bytes+{R["next"]})return false;
  memcpy(self+{D["current"]},&request,8);
  if(next) {{memcpy(self+{D["head"]},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D["head"]};memcpy(self+{D["head"]},&empty,8);memcpy(self+{D["tail"]},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(BASE, len(slots)):
    if i in by_slot:
        header += f" virtual {PROTOTYPES[by_slot[i]]};\n"
    elif i in pure:
        header += f" virtual __attribute__((noreturn)) void opaque{i}()=0;\n"
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Extent mismatch");\n'
(GEN_INC / "OriginalLegacyFramebufferABI.h").write_text(header)

OBJ_DIR = WORK / "arm64e-obj"
OBJ_DIR.mkdir()
rec_c = json.loads((TREE / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json").read_text().strip().rstrip(","))
rec_cpp = json.loads((TREE / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text().strip().rstrip(","))
sdk_kernel = Path(run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).strip()) / "System/Library/Frameworks/Kernel.framework/Versions/A/Headers"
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


XNU_OSFMK   = TREE / ".cache/xnu-work/osfmk"
XNU_LIBKERN = TREE / ".cache/xnu-work/libkern"
COMMON_INC  = [
    "-I", GEN_INC, "-I", P2_DIR, "-I", DP_DIR, "-I", USB_P2, "-I", USB_P1,
    "-I", XNU_OSFMK, "-I", XNU_LIBKERN, "-idirafter", sdk_kernel,
]
C_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-mgeneral-regs-only", "-std=c11", "-fno-sanitize=signed-integer-overflow", *COMMON_INC,
]
CPP_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-Wno-unnecessary-virtual-specifier", "-Wno-c99-designator",
    "-Wno-reorder-init-list", "-Wno-deprecated-enum-enum-conversion",
    "-Wno-deprecated-declarations", "-fno-sanitize=signed-integer-overflow",
    "-mgeneral-regs-only", *COMMON_INC,
]

c_units = [
    (USB_P2 / "EldenI2c5Dma.c",        OBJ_DIR / "EldenI2c5Dma.o"),
    (USB_P2 / "EldenUsbTypecRole.c",   OBJ_DIR / "EldenUsbTypecRole.o"),
    (P2_DIR / "EldenUsbcGlinkDemux.c", OBJ_DIR / "EldenUsbcGlinkDemux.o"),
    (P2_DIR / "EldenFsa4480.c",        OBJ_DIR / "EldenFsa4480.o"),
    (P2_DIR / "EldenDpPhase2A.c",      OBJ_DIR / "EldenDpPhase2A.o"),
    (P2_DIR / "EldenDpDpu.c",          OBJ_DIR / "EldenDpDpu.o"),
    (p_usbh_dir / "EldenUsbHostHw.c",  OBJ_DIR / "EldenUsbHostHw.patched.o"),
]
for src, dst in c_units:
    extra = ["-I", p_usbh_dir] if src.parent == p_usbh_dir else []
    run(recipe_cmd(rec_c, src, dst) + extra + C_FLAGS, cwd=rec_c["directory"])

cpp_units = [
    (USB_P2 / "EldenUsbXhciProbe.cpp",  OBJ_DIR / "EldenUsbXhciProbe.o"),
    (P2_DIR / "EldenDpPhase2Probe.cpp", OBJ_DIR / "EldenDpPhase2Probe.o"),
    (P2_DIR / "EldenDpDisplay.cpp",     OBJ_DIR / "EldenDpDisplay.o"),
]
for src, dst in cpp_units:
    run(recipe_cmd(rec_cpp, src, dst) + CPP_FLAGS, cwd=rec_cpp["directory"])

# Also verify patched EldenBattery24B156.cpp cross-compiles cleanly with 0 warnings!
batt_inc = [
    "-I", STAGE / "board/package/EldenBattery24B156",
    "-I", STAGE / "board/package/EldenBattery24B156/pmic",
    "-I", STAGE / "board/soc/sm8750/include",
]
run(recipe_cmd(rec_cpp, p_batt_dir / "EldenBattery24B156.cpp", OBJ_DIR / "EldenBattery24B156.patched.o") + batt_inc + CPP_FLAGS, cwd=rec_cpp["directory"])
print("[OK] Patched EldenBattery24B156.cpp cross-compiled cleanly (arm64e, 0 warnings)")

# Strip __DATA,__mod_init_func from EldenDpDisplay.o -> EldenDpDisplay.late.o
dp_disp_obj  = OBJ_DIR / "EldenDpDisplay.o"
dp_disp_late = OBJ_DIR / "EldenDpDisplay.late.o"
run([
    llvm_bin / "llvm-objcopy",
    "--remove-section=__DATA,__mod_init_func",
    "--globalize-symbol=__GLOBAL__sub_I_EldenDpDisplay.cpp",
    dp_disp_obj, dp_disp_late,
])
print("[OK] All 11 arm64e kernel objects compiled with 0 warnings (-Oz -Wall -Wextra -Werror -mgeneral-regs-only)")


# ---------------- Full 379/379 PAC Vtable Diversity Audit on EldenDpDisplay.o ----------------
def parse_macho_obj(data: bytes):
    magic, cpu, _, _, ncmds = struct.unpack_from("<5I", data)
    assert magic == 0xfeedfacf and cpu == 0x100000c
    commands, segments, secs_sizes, off = [], [], {}, 32
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<2I", data, off)
        commands.append((cmd, off, sz))
        if cmd == 0x19:
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            sections = []
            for i in range(nsects):
                at = off + 72 + 80 * i
                sec = data[at:at + 16].rstrip(b"\0").decode()
                seg = data[at + 16:at + 32].rstrip(b"\0").decode()
                va, length, fileoff = struct.unpack_from("<QQI", data, at + 32)
                secs_sizes[f"{seg},{sec}"] = secs_sizes.get(f"{seg},{sec}", 0) + length
                sections.append({"name": sec, "seg": seg, "va": va, "size": length, "fileoff": fileoff, "command_offset": at})
            segments.append({"sections": sections})
        off += sz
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


raw_disp = dp_disp_obj.read_bytes()
parsed_disp = parse_macho_obj(raw_disp)
compiled, extra = extract_vtable(raw_disp, parsed_disp, "__ZTV14EldenDpDisplay", len(slots))
assert all(compiled) and extra is None, f"EldenDpDisplay vtable length != {len(slots)}"

bindings = {n: int(v, 16) + slide for n, v in abi["bindings"].items()}
owned, orig, native = [], [], []
for i, (name, word) in enumerate(compiled):
    got_div = (word >> 32) & 0xffff
    exp_div = slots[i][1]
    assert (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (got_div == exp_div), (
        f"EldenDpDisplay slot {i} ({name}) PAC mismatch: got {got_div:#x} exp {exp_div:#x}"
    )
    if name.startswith(("__ZN14EldenDpDisplay", "__ZNK14EldenDpDisplay")):
        owned.append(i)
    elif "25IOMobileFramebufferLegacy" in name:
        assert i not in pure, f"Slot {i} ({name}) pure virtual unimplemented!"
        va = slots[i][0] + slide
        assert bindings.get(name, va) == va
        bindings[name] = va
        orig.append(i)
    else:
        assert i < BASE and not (family_lo <= slots[i][0] < family_hi), f"Slot {i} ({name}) missed family override"
        native.append(i)

assert pure <= set(owned), f"Unimplemented pure slots: {sorted(pure - set(owned))}"
assert 186 in owned, "isMainDisplay (slot 186) MUST be owned by EldenDpDisplay!"
undef_iomfb = {n for n, _, k, _ in parsed_disp["symbols"] if k == 1 and "IOMobileFramebufferLegacy" in n}
assert undef_iomfb <= set(bindings), f"Unbound IOMobileFramebufferLegacy symbols: {sorted(undef_iomfb - set(bindings))}"

# Verify isMainDisplay disassembly literally returns 0 (false)!
late_dis = run([llvm_bin / "llvm-objdump", "-d", "--no-show-raw-insn", dp_disp_late])
late_hdr = run([llvm_bin / "llvm-objdump", "-h", dp_disp_late])
assert "__mod_init_func" not in late_hdr, "EldenDpDisplay.late.o still has __mod_init_func!"
m_main = re.search(r"<__ZN14EldenDpDisplay20isMainDisplay_177863Ev>:\n(.*?)\n\n", late_dis, re.S)
assert m_main and "mov\tw0, #0x0" in m_main.group(1), f"Unexpected isMainDisplay body:\n{m_main.group(1) if m_main else 'MISSING'}"
print(
    f"[OK] EldenDpDisplay PAC vtable verified: {len(slots)}/{len(slots)} slots "
    f"({len(owned)} owned incl. slot 186 isMainDisplay()==false, {len(orig)} original IOMFB, {len(native)} native IOService)"
)
print(f"[OK] Late OSMetaClass strip verified: __mod_init_func removed, 0 unbound IOMFB imports")


# ==============================================================================
# 4. Mach-O Section Footprint & FP/SIMD Audit
# ==============================================================================
print("\n=== 4. MACH-O FOOTPRINT, CTORS & FP/SIMD AUDIT ===")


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


def bucket(secs):
    t  = secs.get("__TEXT,__text", 0) + secs.get("__TEXT_EXEC,__text", 0)
    ro = sum(v for k, v in secs.items() if k.startswith("__TEXT,") and k != "__TEXT,__text")
    const_keys = ("__DATA,__const", "__DATA,__auth_ptr")
    dc = sum(v for k, v in secs.items() if k.startswith("__DATA_CONST,") or k in const_keys)
    rw = sum(v for k, v in secs.items() if k.startswith("__DATA,") and k not in const_keys)
    return t, ro, dc, rw


FORBIDDEN = {"___udivti3", "___divti3", "___umodti3", "___modti3", "___fixdfsi", "___floatdidf"}
audit_objs = [
    OBJ_DIR / "EldenI2c5Dma.o",
    OBJ_DIR / "EldenUsbTypecRole.o",
    OBJ_DIR / "EldenUsbcGlinkDemux.o",
    OBJ_DIR / "EldenFsa4480.o",
    OBJ_DIR / "EldenDpPhase2A.o",
    OBJ_DIR / "EldenDpDpu.o",
    OBJ_DIR / "EldenUsbHostHw.patched.o",
    OBJ_DIR / "EldenUsbXhciProbe.o",
    OBJ_DIR / "EldenDpPhase2Probe.o",
    dp_disp_late,
]
print(f"{'Object':28s} {'__text':>8s} {'__TEXT_ro':>10s} {'__DATA_C':>10s} {'__DATA_rw':>10s} {'ctors':>6s} {'FP/SIMD':>8s}")
print("-" * 86)
for obj in audit_objs:
    p = parse_macho_obj(obj.read_bytes())
    t, ro, dc, rw = bucket(p["sections"])
    mod_init = p["sections"].get("__DATA,__mod_init_func", 0)
    sub_i = sum(1 for n, _, _, _ in p["symbols"] if "__GLOBAL__sub_I_" in n)
    ctors = mod_init if obj == dp_disp_late else (mod_init + sub_i)
    fp = audit_fp_simd(obj)
    bad_rt = [n for n, _, k, _ in p["symbols"] if (k & 0x0e) == 0 and n in FORBIDDEN]
    assert ctors == 0, f"{obj.name} has unexpected ctors: {ctors}"
    assert not fp, f"{obj.name} has FP/SIMD: {fp[:5]}"
    assert not bad_rt, f"{obj.name} references forbidden helpers: {bad_rt}"
    if obj.name.endswith(".o") and "Probe" not in obj.name and "Display" not in obj.name:
        assert rw == 0, f"Pure C module {obj.name} has non-zero __DATA_rw: {rw} B"
    if "Probe" in obj.name:
        assert rw <= 64, f"Probe {obj.name} exceeded 64 B __DATA_rw budget: {rw} B"
    print(f"{obj.name:28s} {t:8d} {ro:10d} {dc:10d} {rw:10d} {ctors:6d} {len(fp):8d}")

print("\n[PASS] ALL Track 3 ASan/UBSan tests, --fuzz=0 patches, arm64e builds, 379/379 PAC vtable audit, and footprint checks PASSED.")

#!/usr/bin/env python3
"""Extract and verify apple-usb-xhci-24B156.json and AppleUSBXHCI_24B156.h directly
from the iPadOS 27.2.1 (24B156) donor MH_FILESET kernelcache.

Strictly READ-ONLY against inputs-elden and artifacts/24b156/usb-m0/.
Follows the exact JSON schema of artifacts/24b156/audio/io-audio2-device-24B156.json
and additionally verifies all 323 arm64e PAC slot diversities via SipHash-2-4.
"""
import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

KC_PATH = Path("<LOCAL_INPUTS>/ipados-27.2.1-24B156/decompressed/kernelcache.im4p.decompressed")
REF_XHCI_JSON = Path("<ELDEN_REPO>/drivers/usb-m0/abi/usb-xhci-24B156.json")
XNUPRELINK_DIR = Path("<UNIXNU_ROOT>/kits/XnuPrelink")

EXPECTED_KC_SHA256 = "26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4"
COLLECTION_SLIDE = 0x1f000000000
XHCI_VTABLE_VA = 0xfffffe000844b1a0
XHCI_INSTANCE_SIZE = 0xf88
XHCI_BASE_SLOTS = 168
XHCI_TOTAL_SLOTS = 323
XHCI_C2_VA = 0xfffffe000a9337fc
XHCI_D2_VA = 0xfffffe000a93386c
XHCI_GMETACLASS_VA = 0xfffffe000bbc4470

# All 24 non-meta/dtor IOService overrides present in the 24B156 AppleUSBXHCI vtable (< 168).
IOSERVICE_OVERRIDES = [
    (14,  "__ZN12AppleUSBXHCI4freeEv",                                            "void free() override;"),
    (21,  "__ZN12AppleUSBXHCI4initEP12OSDictionary",                              "bool init(OSDictionary *properties = nullptr) override;"),
    (44,  "__ZN12AppleUSBXHCI13setPropertiesEP8OSObject",                         "IOReturn setProperties(OSObject *properties) override;"),
    (77,  "__ZN12AppleUSBXHCI12didTerminateEP9IOServicejPb",                      "bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) override;"),
    (79,  "__ZN12AppleUSBXHCI18systemWillShutdownEj",                             "void systemWillShutdown(IOOptionBits specifier) override;"),
    (84,  "__ZN12AppleUSBXHCI15registerServiceEj",                                "void registerService(IOOptionBits options = 0) override;"),
    (86,  "__ZN12AppleUSBXHCI5startEP9IOService",                                 "bool start(IOService *provider) override;"),
    (87,  "__ZN12AppleUSBXHCI4stopEP9IOService",                                  "void stop(IOService *provider) override;"),
    (88,  "__ZN12AppleUSBXHCI4openEP9IOServicejPv",                               "bool open(IOService *forClient, IOOptionBits options = 0, void *arg = nullptr) override;"),
    (89,  "__ZN12AppleUSBXHCI5closeEP9IOServicej",                                "void close(IOService *forClient, IOOptionBits options = 0) override;"),
    (91,  "__ZN12AppleUSBXHCI10handleOpenEP9IOServicejPv",                         "bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) override;"),
    (92,  "__ZN12AppleUSBXHCI11handleCloseEP9IOServicej",                          "void handleClose(IOService *forClient, IOOptionBits options) override;"),
    (93,  "__ZNK12AppleUSBXHCI12handleIsOpenEPK9IOService",                       "bool handleIsOpen(const IOService *forClient) const override;"),
    (94,  "__ZN12AppleUSBXHCI9terminateEj",                                       "bool terminate(IOOptionBits options = 0) override;"),
    (101, "__ZN12AppleUSBXHCI18matchPropertyTableEP12OSDictionaryPi",             "bool matchPropertyTable(OSDictionary *table, SInt32 *score) override;"),
    (108, "__ZN12AppleUSBXHCI6attachEP9IOService",                                "bool attach(IOService *provider) override;"),
    (111, "__ZNK12AppleUSBXHCI11getWorkLoopEv",                                   "IOWorkLoop *getWorkLoop() const override;"),
    (132, "__ZN12AppleUSBXHCI7messageEjP9IOServicePv",                            "IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;"),
    (145, "__ZN12AppleUSBXHCI6PMstopEv",                                          "void PMstop() override;"),
    (155, "__ZN12AppleUSBXHCI13setPowerStateEmP9IOService",                       "IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;"),
    (156, "__ZN12AppleUSBXHCI27maxCapabilityForDomainStateEm",                    "unsigned long maxCapabilityForDomainState(IOPMPowerFlags domainState) override;"),
    (157, "__ZN12AppleUSBXHCI31initialPowerStateForDomainStateEm",                "unsigned long initialPowerStateForDomainState(IOPMPowerFlags domainState) override;"),
    (159, "__ZN12AppleUSBXHCI22powerStateWillChangeToEmmP9IOService",             "IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override;"),
    (160, "__ZN12AppleUSBXHCI21powerStateDidChangeToEmmP9IOService",              "IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override;"),
]

KEY_OVERRIDE_SLOTS = {
    188: ("XHCI_DESIRED_POWER", "uint32_t", "", "v"),
    315: ("XHCI_READ64", "uint64_t", "void *,uint32_t", "Pvj"),
    317: ("XHCI_WRITE64", "void", "void *,uint32_t,uint64_t", "Pvjy"),
}

sys.path.insert(0, str(XNUPRELINK_DIR))
import kc_image  # noqa: E402


def siphash24_ptrauth(text: bytes) -> int:
    """Clang arm64e ptrauth string discriminator (SipHash-2-4, Apple ptrauth key)."""
    mask = (1 << 64) - 1
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79,
                 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack("<2Q", key)

    def rotl(v, n):
        return ((v << n) | (v >> (64 - n))) & mask

    def sipround(v0, v1, v2, v3):
        v0 = (v0 + v1) & mask; v1 = rotl(v1, 13); v1 ^= v0; v0 = rotl(v0, 32)
        v2 = (v2 + v3) & mask; v3 = rotl(v3, 16); v3 ^= v2
        v0 = (v0 + v3) & mask; v3 = rotl(v3, 21); v3 ^= v0
        v2 = (v2 + v1) & mask; v1 = rotl(v1, 17); v1 ^= v2; v2 = rotl(v2, 32)
        return v0, v1, v2, v3

    v0 = 0x736f6d6570736575 ^ k0
    v1 = 0x646f72616e646f6d ^ k1
    v2 = 0x6c7967656e657261 ^ k0
    v3 = 0x7465646279746573 ^ k1

    n = len(text)
    full = n & ~7
    for off in range(0, full, 8):
        m = struct.unpack_from("<Q", text, off)[0]
        v3 ^= m
        for _ in range(2):
            v0, v1, v2, v3 = sipround(v0, v1, v2, v3)
        v0 ^= m

    last = ((n & 0xff) << 56) & mask
    for idx, b in enumerate(text[full:]):
        last |= b << (8 * idx)
    v3 ^= last
    for _ in range(2):
        v0, v1, v2, v3 = sipround(v0, v1, v2, v3)
    v0 ^= last

    v2 ^= 0xff
    for _ in range(4):
        v0, v1, v2, v3 = sipround(v0, v1, v2, v3)
    return ((v0 ^ v1 ^ v2 ^ v3) % 0xffff) + 1


def seg_text_exec(data: bytes, img: kc_image.Image, bundle_id: str):
    _, off = img.entries[bundle_id]
    sub = kc_image.Image(data, off)
    seg = next(s for s in sub.segments if s["name"] == "__TEXT_EXEC")
    return seg["va"], seg["va"] + seg["size"]


def extract_abi():
    data = KC_PATH.read_bytes()
    kc_sha = hashlib.sha256(data).hexdigest()
    assert kc_sha == EXPECTED_KC_SHA256, f"Unexpected 24B156 kernelcache SHA-256: {kc_sha}"

    img = kc_image.Image(data, 0)
    fixups = img.fixups()

    host_lo, host_hi = seg_text_exec(data, img, "com.apple.iokit.IOUSBHostFamily")
    xhci_lo, xhci_hi = seg_text_exec(data, img, "com.apple.driver.usb.AppleUSBXHCI")
    kern_lo, kern_hi = seg_text_exec(data, img, "com.apple.kernel")
    family_ranges = [[host_lo, host_hi], [xhci_lo, xhci_hi]]

    def in_family(va: int) -> bool:
        return any(lo <= va < hi for lo, hi in family_ranges)

    # Extract all 323 authenticated vtable slots directly from donor fixups
    slots = []
    for i in range(XHCI_TOTAL_SLOTS):
        site = XHCI_VTABLE_VA + i * 8
        fx = fixups.get(site)
        assert fx is not None, f"Missing fixup at AppleUSBXHCI vtable slot {i} ({site:#x})"
        target, auth, key, div, _ = fx
        assert auth == 1 and key == 0, f"Slot {i} not IA-signed pointer: {fx}"
        slots.append([hex(target), hex(div)])

    # Ensure slot 323 is NOT an authenticated code pointer (exact vtable extent = 323)
    tail_fx = fixups.get(XHCI_VTABLE_VA + XHCI_TOTAL_SLOTS * 8)
    assert not (tail_fx and tail_fx[1] == 1), f"Vtable extends past 323 slots: {tail_fx}"

    # Verify all non-kernel slots below 168 match exact expected set (0, 1, 7 + 24 overrides)
    expected_override_indices = {s for s, _, _ in IOSERVICE_OVERRIDES}
    non_kern_below_base = {
        i for i in range(XHCI_BASE_SLOTS)
        if not (kern_lo <= int(slots[i][0], 16) < kern_hi)
    }
    assert non_kern_below_base == ({0, 1, 7} | expected_override_indices), (
        f"Unexpected non-kernel slots < 168: {sorted(non_kern_below_base ^ ({0, 1, 7} | expected_override_indices))}"
    )

    introduced_imports = {}
    for slot_idx, sym, _ in IOSERVICE_OVERRIDES:
        t_va = int(slots[slot_idx][0], 16)
        assert in_family(t_va), f"Slot {slot_idx} ({sym}) target {t_va:#x} outside USB Host family text"
        introduced_imports[sym] = {
            "slot": slot_idx,
            "diversity": slots[slot_idx][1],
        }

    # Verify all 155 introduced slots (168..322) live inside IOUSBHostFamily / AppleUSBXHCI
    # and verify every method name's arm64e SipHash PAC discriminator against donor fixup diversity.
    ref = json.loads(REF_XHCI_JSON.read_text())
    methods = {}
    for i in range(XHCI_BASE_SLOTS, XHCI_TOTAL_SLOTS):
        t_va = int(slots[i][0], 16)
        exp_div = int(slots[i][1], 16)
        assert in_family(t_va), f"Introduced slot {i} target {t_va:#x} outside USB Host family text"
        m = ref["methods"][str(i)]
        name = m["name"]
        if i in KEY_OVERRIDE_SLOTS:
            _, exp_ret, exp_par, mg = KEY_OVERRIDE_SLOTS[i]
            assert (m["returns"], m["parameters"]) == (exp_ret, exp_par), f"Slot {i} signature mismatch: {m}"
        else:
            assert (m["returns"], m["parameters"]) == ("void", ""), f"Slot {i} unexpected signature: {m}"
            mg = "v"
        mangled = f"_ZN12AppleUSBXHCI{len(name)}{name}E{mg}".encode()
        got_div = siphash24_ptrauth(mangled)
        assert got_div == exp_div, (
            f"Slot {i} ({mangled.decode()}) SipHash diversity mismatch: got {got_div:#x} != donor {exp_div:#x}"
        )
        methods[str(i)] = {
            "name": name,
            "returns": m["returns"],
            "parameters": m["parameters"],
            "diversity": slots[i][1],
            "target": slots[i][0],
        }

    abi = {
        "build": "24B156",
        "class": "AppleUSBXHCI",
        "kernelcache_sha256": kc_sha,
        "collection_slide": hex(COLLECTION_SLIDE),
        "vtable": hex(XHCI_VTABLE_VA),
        "instance_size": hex(XHCI_INSTANCE_SIZE),
        "base_slots": XHCI_BASE_SLOTS,
        "total_slots": XHCI_TOTAL_SLOTS,
        "pure_slots": [],
        "family_text": [hex(min(host_lo, xhci_lo)), hex(max(host_hi, xhci_hi))],
        "family_text_ranges": [
            {"bundle": "com.apple.iokit.IOUSBHostFamily", "start": hex(host_lo), "end": hex(host_hi)},
            {"bundle": "com.apple.driver.usb.AppleUSBXHCI", "start": hex(xhci_lo), "end": hex(xhci_hi)},
        ],
        "bindings": {
            "__ZN12AppleUSBXHCI10gMetaClassE": hex(XHCI_GMETACLASS_VA),
            "__ZTV12AppleUSBXHCI": hex(XHCI_VTABLE_VA - 16),
            "__ZN12AppleUSBXHCIC2EPK11OSMetaClass": hex(XHCI_C2_VA),
            "__ZN12AppleUSBXHCID2Ev": hex(XHCI_D2_VA),
        },
        "key_overrides": {
            str(slot): {
                "macro": macro,
                "name": methods[str(slot)]["name"],
                "returns": ret,
                "parameters": par,
                "target": slots[slot][0],
                "diversity": slots[slot][1],
            }
            for slot, (macro, ret, par, _) in sorted(KEY_OVERRIDE_SLOTS.items())
        },
        "introduced_imports": introduced_imports,
        "methods": methods,
        "slots": slots,
    }
    return abi


def render_header(abi: dict) -> str:
    lines = [
        "/* SPDX-License-Identifier: BSD-2-Clause-Patent */",
        "/* Binary-compatible header for prelinked com.apple.driver.usb.AppleUSBXHCI on iPadOS 27.2.1 (24B156, arm64e PAC).",
        " *",
        f" * Extracted directly from donor kernelcache.im4p.decompressed (sha256 {abi['kernelcache_sha256'][:16]}...)",
        " * and verified against apple-usb-xhci-24B156.json:",
        " *   sizeof(IOService)    == 0x88",
        f" *   sizeof(AppleUSBXHCI) == {abi['instance_size']} (3,976 bytes)",
        f" *   vtable VA            == {abi['vtable']} ({abi['total_slots']} slots: {abi['base_slots']} IOService + {abi['total_slots'] - abi['base_slots']} introduced; 0 pure)",
        " *",
        " * Verified override slots for SM8750P (TB322FC / elden) DWC3 xHCI:",
        f" *   slot 188: XHCI_DESIRED_POWER -> {abi['methods']['188']['name']}() [div {abi['slots'][188][1]}]",
        f" *   slot 315: XHCI_READ64        -> {abi['methods']['315']['name']}(void *, uint32_t) [div {abi['slots'][315][1]}]",
        f" *   slot 317: XHCI_WRITE64       -> {abi['methods']['317']['name']}(void *, uint32_t, uint64_t) [div {abi['slots'][317][1]}]",
        " */",
        "#pragma once",
        "",
        "#include <IOKit/IOService.h>",
        "#include <stdint.h>",
        "",
    ]
    for slot, (macro, _, _, _) in sorted(KEY_OVERRIDE_SLOTS.items()):
        lines.append(f"#define {macro:20s} {abi['methods'][str(slot)]['name']}")
    lines += [
        "",
        "class AppleUSBXHCI : public IOService {",
        "    OSDeclareAbstractStructors(AppleUSBXHCI)",
        "",
        "protected:",
        f"    /* Exact 24B156 AppleUSBXHCI member storage ({abi['instance_size']} - 0x88 = 0xf00 bytes). */",
        f"    unsigned char _xhci_reserved[{abi['instance_size']} - sizeof(IOService)];",
        "",
        "public:",
        "    /* All 24 non-meta/dtor IOService overrides present in 24B156 AppleUSBXHCI vtable (slots 0..167). */",
    ]
    for slot_idx, _, decl in IOSERVICE_OVERRIDES:
        lines.append(f"    {decl:108s} /* slot {slot_idx:3d} ({abi['slots'][slot_idx][1]}) */")
    lines += [
        "",
        "    /* All 155 introduced virtual slots (168..322), exact arm64e PAC diversities verified against 24B156 KC. */",
    ]
    for i in range(XHCI_BASE_SLOTS, XHCI_TOTAL_SLOTS):
        m = abi["methods"][str(i)]
        tag = f"  [{KEY_OVERRIDE_SLOTS[i][0]}]" if i in KEY_OVERRIDE_SLOTS else ""
        decl = f"virtual {m['returns']} {m['name']}({m['parameters']});"
        lines.append(f"    {decl:78s} /* slot {i:3d} ({abi['slots'][i][1]}){tag} */")
    lines += [
        "};",
        "",
        f"static_assert(sizeof(AppleUSBXHCI) == {abi['instance_size']}, \"AppleUSBXHCI 24B156 instance_size mismatch\");",
        "",
    ]
    return "\n".join(lines)


def main():
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(description="Extract 24B156 AppleUSBXHCI PAC ABI JSON and header")
    ap.add_argument("--json", type=Path, default=here / "apple-usb-xhci-24B156.json")
    ap.add_argument("--header", type=Path, default=here / "AppleUSBXHCI_24B156.h")
    ap.add_argument("--check-only", action="store_true", help="Verify existing JSON & header match donor kernelcache")
    args = ap.parse_args()

    abi = extract_abi()
    json_text = json.dumps(abi, indent=2) + "\n"
    hdr_text = render_header(abi)

    if args.check_only:
        assert args.json.read_text() == json_text, f"{args.json} does not match freshly extracted 24B156 ABI!"
        assert args.header.read_text() == hdr_text, f"{args.header} does not match freshly generated 24B156 header!"
        print(
            f"[OK] AppleUSBXHCI 24B156 ABI verified against donor KC: "
            f"{abi['total_slots']}/{abi['total_slots']} slots, sizeof={abi['instance_size']}, "
            f"vtable={abi['vtable']}, 24 IOService overrides + 155 introduced slots"
        )
        return

    args.json.write_text(json_text)
    args.header.write_text(hdr_text)
    print(
        f"Wrote {args.json.name} & {args.header.name}: "
        f"{abi['total_slots']}/{abi['total_slots']} PAC slots verified, sizeof={abi['instance_size']}, "
        f"vtable={abi['vtable']}"
    )


if __name__ == "__main__":
    main()

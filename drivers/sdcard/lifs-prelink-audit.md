# `com.apple.filesystems.lifs` Prelink Audit on iPadOS 27.2.1 (`24B156`)

## 1. Executive Summary

- **Dry-run target**: Live `24B156` native kernel (`mach.development.bcm2837.unstripped.noctf`, SHA-256 `44b9a73324d9348c92c2d308ce56e717fd6468299163c03d3589f1602a7c7341`) + donor `kernelcache.im4p.decompressed` (SHA-256 `26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4`) + cached `kernel.map.json` via `kits/XnuPrelink/emit_prelink.py --root com.apple.filesystems.lifs` into `/tmp/elden-sd-lifs-check/` (zero changes to live stage).
- **Bundle & dependencies**: `com.apple.filesystems.lifs` (version `1`), **174,320 bytes** (`0x2a8f0`) non-`__LINKEDIT` footprint, **KPI-only dependencies** (`com.apple.kpi.{bsd,iokit,libkern,mach,private,unsupported}`) — pulls **0 extra kexts** into the fileset closure.
- **Symbol resolution**: **0 missing symbols, 0 stubbed symbols, 0 `reviewed_unbound_data` hits!** All **507 unique kernel imports** (726 chained fixup sites; 0 direct external `B`/`BL` instructions) resolve cleanly against `kernel.map.json`.
- **Dry-run `emit_prelink.py` outcome**: **BLOCKED BY LAYOUT COLLISION** (`fileset_layout.py:114` — `ValueError: Native code would collide with collection data`).
  - **Root cause**: `com.apple.filesystems.lifs`'s `__TEXT_EXEC` (`0xfffffe000acd5d90..0xfffffe000acf7b48`, 138,680 B) sits immediately above `com.apple.kec.corecrypto` (`0xfffffe000ac66980..0xfffffe000acd5d90`), pushing native `__TEXT_EXEC` up by `+0x20000` (128 KiB / 8 pages). Our current `24B156` baseline kernel has **only `0x4000` (16 KiB) of code headroom** below collection `__DATA` (`0xfffffe000b88c000`) and **`0x0` bytes of `__DATA` headroom** below `com.apple.kec.Libm.__DATA` (`0xfffffe000ba74000`), causing a **`+0x1c000` (112 KiB)** collision with `data_root` and a **`+0x20000` (128 KiB)** combined `__TEXT_EXEC + __DATA` overflow against `Libm.__DATA`.
  - **Clean fix**: Reclaiming **`0x20000` (128 KiB)** from the native kernel's `__TEXT_EXEC` (for example, disabling `CONFIG_XNUPOST` which alone occupies `~0x527b4` / **329 KiB** of `__TEXT_EXEC` in our `DEVELOPMENT` build, or trimming `0x20000` via `-Oz`/unused test code) immediately restores `code_end <= 0xfffffe000b888000` so `com.apple.filesystems.lifs` prelinks out-of-the-box with **zero `fileset_layout.py` edits, 0 missing symbols, and 0 stubbed symbols**.

---

## 2. Exact `com.apple.filesystems.lifs` Kext Metadata & Segments

Inspected directly from `kernelcache.im4p.decompressed` (unslid collection base `0xfffffe0007004000`, `collection_slide = 0x1f000000000`):

| Field / Segment | Value / Unslid VA Range | Size |
|---|---|---:|
| `CFBundleIdentifier` | `com.apple.filesystems.lifs` | — |
| `CFBundleVersion` | `1` | — |
| `OSBundleLibraries` | `com.apple.kpi.{bsd,iokit,libkern,mach,private,unsupported}` | 0 extra kexts |
| Mach-O Header | `0xfffffe0007dee000` (fileoff `0xdea000`) | — |
| `__TEXT` | `0xfffffe0007dee000..0xfffffe0007df34c8` | `0x54c8` (21,704 B) |
| `__DATA_CONST` | `0xfffffe00084c7690..0xfffffe00084ca5c0` | `0x2f30` (12,080 B) |
| `__TEXT_EXEC` | `0xfffffe000acd5d90..0xfffffe000acf7b48` | `0x21db8` (138,680 B) |
| `__DATA` | `0xfffffe000bbe4ef8..0xfffffe000bbe5638` | `0x740` (1,856 B) |
| **Total non-`__LINKEDIT`** | — | **`0x2a8f0` (174,320 B)** |
| `__LINKEDIT` (shared) | `0xfffffe000bc34000..0xfffffe000bcaaa41` | `0x76a41` (485,953 B) |

---

## 3. Symbol Binding Audit (`kernel.map.json`)

Every chained fixup site and every direct `B`/`BL` instruction inside `com.apple.filesystems.lifs` was checked against the live `24B156` `kernel.map.json` and `reviewed_unbound_data`:

| Metric | Count | Status |
|---|---:|---|
| Total chained fixups in `lifs` | `1,088` | Audited |
| Internal `lifs` fixups | `362` | OK |
| Kernel-targeting chained fixups resolved | `726` (across `507` unique symbols) | **100% resolved** |
| Direct `B`/`BL` instructions in `lifs.__TEXT_EXEC` | `3,927` internal, `0` external | OK (GOT-only imports) |
| **Missing kernel function/data symbols** | **`0`** | **PASS** |
| **Stubbed kernel symbols** | **`0`** | **PASS** |
| **`reviewed_unbound_data` collisions** | **`0`** | **PASS** |

Sample resolved imports verified in `kernel.map.json`: `_IOMallocTypeImpl`, `_IOFreeTypeImpl`, `_IOLockAlloc`, `_IORWLockRead`, `_VNOP_FSYNC`, `_VNOP_IOCTL`, `__ZN12IOUserClient10gMetaClassE`, `__ZN12IOUserClient12initWithTaskEP4taskPvj`, `_OSObject_typed_operator_new`.

---

## 4. Dry-Run Prelink Output & Exact Segment Impact

Running `kits/XnuPrelink/emit_prelink.py` with all 31 current `profile.toml` roots plus `--root com.apple.filesystems.lifs` into `/tmp/elden-sd-lifs-check/kernel.macho` exited with code `1`:

```text
File ".../kits/XnuPrelink/fileset_layout.py", line 114, in __init__
  raise ValueError('Native code would collide with collection data')
ValueError: Native code would collide with collection data
```

### Segment-by-Segment Address Arithmetic (Unslid Collection VAs)

| Segment | Baseline (31 roots) | With `lifs` (32 roots) | Budget / Limit | Verdict |
|---|---|---|---|---|
| Native `__TEXT` (`0x250000`) | Hole `0xfffffe0007671fd0..0xfffffe00078c3fa0` (`0x251fd0`) | Same hole (`0x251fd0` >= `0x250000`) | `0x1fd0` headroom | **FITS** (no `--split-text-const` needed) |
| Native `__DATA_CONST` + `__LASTDATA_CONST` (`0x158000`) | `0xfffffe0007df8000..0xfffffe0007f50000` | Same (`lifs.__DATA_CONST` @ `0x084c7690`) | `0x35680` below `AppleARMPlatform` (`0x07f85680`) | **FITS** |
| Highest kept kext `__TEXT_EXEC` | `corecrypto` end `0xfffffe000acd5d90` → align `0xfffffe000acd8000` | `lifs` end `0xfffffe000acf7b48` → align `0xfffffe000acf8000` | **`+0x20000` (+128 KiB)** shift | **SHIFTS NATIVE CODE UP 8 PAGES** |
| Native `__TEXT_EXEC` (`0xbac000`) + `__KLD` (`0x4000`) | `0xfffffe000acd8000..0xfffffe000b888000` | `0xfffffe000acf8000..0xfffffe000b8a8000` | Must be `<= 0xfffffe000b88c000` (`roots['__DATA']['va']`) | **OVERFLOW `+0x1c000` (+112 KiB / 7 pages)** |
| Native `__DATA` (`0x1ec000`) | `0xfffffe000b888000..0xfffffe000ba74000` (1 page reclaimed from vacated `__PRELINK_INFO`) | Would need `0xfffffe000b8a8000..0xfffffe000ba94000` | Must be `<= 0xfffffe000ba74000` (`Libm.__DATA`) | **OVERFLOW `+0x20000` (+128 KiB / 8 pages)** |

### Key Takeaway on Current Headroom

Even **before** adding `com.apple.filesystems.lifs`, the baseline `24B156` native kernel is pinned tight against the fileset walls:
- `code_end` (`0xfffffe000b888000`) is just `0x4000` (16 KiB) below `roots['__DATA']['va']` (`0xfffffe000b88c000`).
- `code_end + native.__DATA` (`0xfffffe000b888000 + 0x1ec000 = 0xfffffe000ba74000`) has **exactly `0` bytes** of slack below `com.apple.kec.Libm.__DATA` (`0xfffffe000ba74000`).

---

## 5. Actionable Unblock Path for `com.apple.filesystems.lifs`

Because `0xfffffe000acf8000` (immediately above `lifs.__TEXT_EXEC`) to `0xfffffe000ba74000` (`Libm.__DATA`) provides **`0xd7c000` bytes** total for `native.__TEXT_EXEC + __KLD + __DATA` (currently `0xbac000 + 0x4000 + 0x1ec000 = 0xd9c000`):

1. **Recommended (Zero prelinker changes)**: Reclaim **`>= 0x20000` (128 KiB)** from native `__TEXT_EXEC` in the `24B156` kernel build:
   - Measured in `mach.development.bcm2837.unstripped.noctf`: **`CONFIG_XNUPOST`** test code accounts for **`~0x527b4` (~329 KiB)** of `__TEXT_EXEC` (2.5× the required `0x20000`!).
   - Disabling `CONFIG_XNUPOST` (or trimming `>= 128 KiB` of unused `DEVELOPMENT` self-test code) shrinks native `__TEXT_EXEC` from `0xbac000` to `<= 0xb5a000`, giving `code_end <= 0xfffffe000b858000` (`0x34000` below `data_root`) and `0x30000` (192 KiB) of fresh headroom below `Libm.__DATA` even **with** `com.apple.filesystems.lifs` prelinked!
2. **Impact of `EldenSd*` objects**: Because `EldenSdProbe.cpp` heap-allocates all runtime state via `IOMallocZeroData` (only `16 B` of static `__DATA,__bss`) and all `.o` files compile with `-Oz -mgeneral-regs-only`, the microSD driver itself adds **0 pages** to `__DATA` and only ~12–16 KiB to `__TEXT_EXEC`.
3. **Note on APFS microSD cards**: APFS-formatted microSD cards already auto-mount via `com.apple.filesystems.apfs` without `lifs`; `com.apple.filesystems.lifs` is specifically required for `fskitd`/`userfsd` FAT32 (`msdos`) and exFAT auto-mount in `Files.app`.

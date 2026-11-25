# iPadOS 27.2.1 (24B156) USB-C Host OTG Phase 2 — Isolated RELEASE Prelink Report

All measurements below were produced by running an **isolated dry-run prelink** inside `/tmp/elden-usbh-p2-prelink/` using `XnuPrelink/emit_prelink.py --split-text-const` against the **RELEASE** kernel (`mach.release.bcm2837.unstripped.noctf`) and the 24B156 donor fileset kernelcache (`kernelcache.im4p.decompressed`, SHA-256 `26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4`). Live stages were never modified.

---

## 1. Prelink Configuration (`host_hid_storage_lifs_cut`)

- **Native kernel**: `RELEASE_ARM64_BCM2837/mach.release.bcm2837.unstripped.noctf` (`__TEXT` = `0x1b0000`, `__TEXT_EXEC` = `0x98c000`, `__DATA_CONST` = `0xf8000`, `__DATA` = `0x14c000`)
- **Reference kernel**: `build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf`
- **Layout flag**: `--split-text-const` (ensures fit even on larger `DEVELOPMENT` kernels whose `__TEXT` exceeds the `0x2303f0` hole cut by `AppleUSBCommon`; on `RELEASE`, `__TEXT` is `0x1b0000` and fits directly at `0xfffffff007188000`)
- **USB Host roots added to RC3 baseline (39 kexts → 54 kexts, +15 new kexts)**:
  - `com.apple.iokit.IOUSBHostFamily`
  - `com.apple.driver.usb.AppleUSBXHCI`
  - `com.apple.driver.usb.AppleUSBHostPlatformProperties`
  - `com.apple.driver.AppleUSBHostMergeProperties`
  - `com.apple.driver.usb.AppleUSBHostCompositeDevice`
  - `com.apple.driver.usb.AppleUSBHub`
  - `com.apple.driver.usb.IOUSBHostHIDDevice`
  - `com.apple.iokit.IOUSBMassStorageDriver`
  - `com.apple.iokit.IOSCSIArchitectureModelFamily`
  - `com.apple.iokit.IOSCSIBlockCommandsDevice`
  - `com.apple.filesystems.lifs` *(already present in RC3 baseline)*
  - **Mandatory exclusions**: `!com.apple.driver.AppleOnboardSerial`, `!com.apple.driver.AppleSMC` *(cuts 10 absent Apple Silicon / SMC / RTBuddy / Skywalk kexts, saving ~1.54 MiB of retained segments)*
- **Transitive dependencies retained**: `com.apple.driver.usb.AppleUSBCommon`, `com.apple.iokit.IOAccessoryManager`, `com.apple.iokit.IOPortFamily`, `com.apple.iokit.IOSerialFamily`, `com.apple.iokit.IOPCIFamily`.

---

## 2. Missing & Stubbed Symbol Audit (Without vs. With 7-Symbol Resolution)

| Dry-Run Case | Closure Kexts | Unresolved Data (`missing`) | Stubbed Functions (`stubbed`) | New USB-Host Stubs / Missing |
|---|---:|---:|---:|---:|
| RC3 Baseline (`release-v1`) | 39 | **0** | **5** *(AppleImage4: 1, Image4: 4)* | 0 / 0 |
| `host_hid_storage_lifs_cut` **without** 7-symbol fixture | 54 | **3** *(`IOSerialFamily`: `_gPESerialBaud`, `_tk_nin`, `_tk_rawcc`)* | **9** *(5 baseline + 2 `IOSerialFamily` + 2 `IOAccessoryManager`)* | **4 stubbed + 3 missing = 7** |
| `host_hid_storage_lifs_cut` **with** `patches/fileset-24B156-usb-host-symbols.json` | 54 | **0** | **5** *(exact baseline AppleImage4/Image4 only)* | **0 / 0** |

### Exact Resolution of All 7 USB-Host Closure Kernel Symbols (Verified on `RELEASE` Kernel)

| Native XNU Symbol | Kind | Donor 24B156 VA | Native `RELEASE` VA | Importer | Export & Pinning Status |
|---|---|---|---|---|---|
| `_ttsetwater` | Function | `0xfffffe000b314a98` | `0xfffffff00776b33c` | `IOSerialFamily` | `Private.exports` + `__attribute__((used, noinline))` in `0001-usb-host-kernel-exports.patch` |
| `_cdevsw_setkqueueok` | Function | `0xfffffe000b42bfb4` | `0xfffffff007844ce0` | `IOSerialFamily` | `Private.exports` + `__attribute__((used, noinline))` in `0001-usb-host-kernel-exports.patch` |
| `_mbuf_copyback` | Function | `0xfffffe000b2f6198` | `0xfffffff007754900` | `IOAccessoryManager` | `BSDKernel.exports` + `__attribute__((used, noinline))` in `0001-usb-host-kernel-exports.patch` |
| `__ZN14IOPMrootDomain9isLPWModeEv` | Function | `0xfffffe000b5ae670` | `0xfffffff0079757d0` | `IOAccessoryManager` | `IOKit.exports` + `__attribute__((used, noinline))` in `0001-usb-host-kernel-exports.patch` |
| `_gPESerialBaud` | Data (i32) | `0xfffffe000b8f7e14` | `0xfffffff007c5acf4` | `IOSerialFamily` | `Unsupported.exports` + `__attribute__((used))` in `0001-usb-host-kernel-exports.patch` |
| `_tk_nin` | Data (i64) | `0xfffffe000b96cb20` | `0xfffffff007ccac70` | `IOSerialFamily` | `Private.exports` + `__attribute__((used))` in `0001-usb-host-kernel-exports.patch` |
| `_tk_rawcc` | Data (i64) | `0xfffffe000b96cb18` | `0xfffffff007ccac80` | `IOSerialFamily` | `Private.exports` + `__attribute__((used))` in `0001-usb-host-kernel-exports.patch` |

> [!NOTE]
> All 7 symbols are already listed in XNU's generic `config/{Private,BSDKernel,IOKit,Unsupported}.exports` (adding duplicates to `*.arm64.exports` causes `kextsymboltool: error: duplicate export`). `patches/0001-usb-host-kernel-exports.patch` pins all 7 definitions with `__attribute__((used))` / `noinline` so RELEASE/LTO cannot inline or dead-strip them, while `patches/fileset-24B156-usb-host-symbols.json` supplies the donor-VA-to-native pairing for the stripped 24B156 donor kernelcache. Zero additional symbols are missing in `IOUSBHostFamily`, `AppleUSBXHCI`, `AppleUSBHub`, `AppleUSBHostCompositeDevice`, `IOUSBHostHIDDevice`, `IOUSBMassStorageDriver`, `IOSCSI*`, or `lifs`.

---

## 3. Compressed `ram.img` Size Projection vs. 96 MiB `boot_a` Limit

Because `XnuPrelink/fileset_emit.py` preserves the fixed `MH_FILESET` container geometry (`93,110,272` B raw) and updates only chained fixups, rebased pointers, and `__PRELINK_INFO` metadata for the 15 newly retained USB/HID/SCSI/MassStorage kexts (`+3.46 MiB` of retained kext segments already present in the fileset backing store), the actual compressed `ram.img` growth is minimal:

| Artifact / Metric | Exact Bytes | MiB | Notes |
|---|---:|---:|---|
| RC3 baseline `kernel.macho` (raw) | 93,110,272 B | 88.797 MiB | 39-kext closure |
| Phase 2 `kernel.macho` (raw, 54 kexts) | 93,110,272 B | 88.797 MiB | Fixed fileset layout (`+296,401` changed bytes) |
| RC3 baseline `kernel.macho` (`gzip -9`) | 27,420,218 B | 26.150 MiB | Measured directly via Python `gzip.compress(..., 9, mtime=0)` |
| Phase 2 `kernel.macho` (`gzip -9`) | 27,435,249 B | 26.164 MiB | **+15,031 B (+0.014 MiB)** prelink delta |
| Phase 2 native C/C++ objects + XHCI bindings (`gzip -9` upper bound) | ~12,000 B | ~0.011 MiB | 26,824 B `__text`, 1,139 B `__TEXT_ro`, 4,440 B `__DATA_C`, 124 B `__DATA_rw` (180 XHCI bindings: 178 `bti c` trampolines + 2 data) |
| RC3 live `ram.img` (`24b156-release-rc3`) | 98,832,384 B | 94.254 MiB | `boot_a` current baseline |
| **Projected Phase 2 `ram.img`** | **~98,859,415 B** | **~94.280 MiB** | **+27 KiB** total projected delta |
| **`boot_a` 96 MiB hard limit** | **100,663,296 B** | **96.000 MiB** | **+1,803,881 B (+1.720 MiB) headroom remaining** |

**Verdict**: `host_hid_storage_lifs_cut` + native Phase 2 `AppleUSBXHCI` stack fits **cleanly under the 96 MiB `boot_a` limit with ~1.72 MiB of headroom** and **0 unresolved references / 0 new stubs**.

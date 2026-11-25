# iPadOS 27.2.1 (24B156) Donor Kernelcache USB-C Host OTG Prelink Audit

All measurements below were extracted directly from the donor `MH_FILESET` kernelcache
`<LOCAL_INPUTS>/ipados-27.2.1-24B156/decompressed/kernelcache.im4p.decompressed`
(SHA-256 `26766ede824116440f25d3f21392e6a2882a02927643b9abdd7bf92215de2da4`, 308 `LC_FILESET_ENTRY` Mach-O images, 327 `__PRELINK_INFO` bundles) using [audit_usb_prelink.py](file://<ELDEN_REPO>/drivers/usbc-host/audit_usb_prelink.py) and `UniXNU-upstream/kits/XnuPrelink/kc_image.py`.

---

## 1. Audited 24B156 USB Host / Peripheral Kext Inventory

Every kext required for USB-C Host OTG (xHCI core, Hub, Composite, HID, Mass Storage + SCSI + FSKit `lifs`, Audio, and USB Ethernet) is present in the 24B156 donor fileset. Note that `AppleUSBHostMergeProperties` lives under `com.apple.driver.AppleUSBHostMergeProperties` (without `.usb.`), and `AppleUSBHostPlatformProperties` is a plist-only bundle (`0 B` executable).

| Bundle Identifier | Version | `__TEXT` | `__TEXT_EXEC` | `__DATA_CONST` | `__DATA` | Libs | Personalities |
|---|---:|---:|---:|---:|---:|---:|---:|
| `com.apple.iokit.IOUSBHostFamily` | 1.2 | 86,040 | 616,704 | 62,224 | 2,944 | 13 | 2 |
| `com.apple.driver.usb.AppleUSBXHCI` | 1.2 | 44,948 | 300,300 | 28,392 | 1,216 | 10 | 0 |
| `com.apple.driver.usb.AppleUSBHostPlatformProperties` | 1.2 | 0 | 0 | 0 | 0 | 2 | 2 |
| `com.apple.driver.AppleUSBHostMergeProperties` | 1.2 | 1,713 | 2,776 | 1,736 | 257 | 4 | 29 |
| `com.apple.driver.usb.AppleUSBHostCompositeDevice` | 1.2 | 3,175 | 13,428 | 2,864 | 336 | 7 | 4 |
| `com.apple.driver.usb.AppleUSBHub` | 1.2 | 17,560 | 112,336 | 14,688 | 496 | 6 | 38 |
| `com.apple.driver.usb.AppleUSBCommon` | 1.2 | 2,951 | 24,996 | 4,320 | 480 | 5 | 0 |
| `com.apple.driver.usb.IOUSBHostHIDDevice` | 1.2 | 6,811 | 29,788 | 4,792 | 296 | 7 | 1 |
| `com.apple.iokit.IOUSBMassStorageDriver` | 283 | 12,728 | 129,004 | 13,352 | 777 | 9 | 10 |
| `com.apple.iokit.IOSCSIArchitectureModelFamily` | 565.40.2 | 7,997 | 101,592 | 20,632 | 1,624 | 5 | 2 |
| `com.apple.iokit.IOSCSIBlockCommandsDevice` | 565.40.2 | 6,130 | 56,364 | 8,184 | 844 | 7 | 2 |
| `com.apple.filesystems.lifs` | 1 | 21,704 | 138,680 | 12,080 | 1,856 | 6 | 1 |
| `com.apple.driver.AppleUSBAudio` | 910.2 | 16,432 | 471,540 | 46,536 | 1,816 | 11 | 10 |
| `com.apple.iokit.IOAccessoryManager` *(transitive dep)* | 1.0.0 | 146,510 | 952,336 | 188,424 | 8,162 | 10 | 23 |
| `com.apple.iokit.IOSerialFamily` *(transitive dep)* | 11 | 3,392 | 32,116 | 9,432 | 937 | 6 | 1 |
| `com.apple.iokit.IOPortFamily` *(transitive dep)* | 1.0 | 16,384 | 132 | 0 | 216 | 6 | 0 |
| `com.apple.iokit.IOPCIFamily` *(mass-storage dep)* | 2.9 | 56,746 | 273,228 | 19,168 | 1,280 | 5 | 3 |
| `com.apple.driver.usb.networking` | 5.0.0 | 3,223 | 16,568 | 1,680 | 336 | 7 | 0 |
| `com.apple.driver.usb.cdc` | 5.0.0 | 2,137 | 9,360 | 3,568 | 296 | 7 | 4 |
| `com.apple.driver.usb.cdc.acm` | 5.0.0 | 2,128 | 11,720 | 4,024 | 296 | 10 | 6 |
| `com.apple.driver.usb.cdc.ecm` | 5.0.0 | 2,508 | 17,064 | 6,904 | 628 | 9 | 3 |
| `com.apple.driver.usb.cdc.ncm` | 5.0.0 | 11,226 | 57,344 | 11,672 | 460 | 11 | 5 |
| `com.apple.driver.usb.ethernet.asix` | 5.0.0 | 5,840 | 66,708 | 10,336 | 720 | 8 | 18 |
| `com.apple.driver.AppleUSBEthernetHost` | 8.1.1 | 4,588 | 16,460 | 5,296 | 532 | 6 | 2 |
| `com.apple.iokit.IONetworkingFamily` | 3.4 | 6,276 | 117,828 | 26,464 | 1,288 | 6 | 2 |

---

## 2. Closure Dependencies & Segment Footprint Impact (vs. 38-Kext Baseline)

The active 24B156 baseline (`prelink-upstream/profiles/os/ipados-27.2.1-24B156/profile.toml`, 30 roots → 38 kexts) already includes `IOHIDFamily`, `IOStorageFamily`, `IOAudio2Family`, `AppleAudioClockLibs`, `AppleARMPlatform`, `AppleMobileFileIntegrity`, and `IOReportFamily`.

### Critical Dependency Graph Findings
1. **`IOUSBHostFamily` pulls `IOAccessoryManager` + `AppleSMC` + `AppleOnboardSerial`:**
   - Direct `OSBundleLibraries` of `IOUSBHostFamily`: `AppleARMPlatform`, `AppleMobileFileIntegrity`, `AppleSMC`, `AppleUSBCommon`, `AppleUSBHostPlatformProperties` (→ `AppleUSBHostMergeProperties`), `IOAccessoryManager` (→ `AppleOnboardSerial`, `IOSerialFamily`, `IOHIDFamily`), `IOPortFamily`.
   - **Mandatory cuts (`!com.apple.driver.AppleOnboardSerial`, `!com.apple.driver.AppleSMC`)**: Without these two exclusions, `host_core` pulls **10 additional Apple silicon / SMC / RTBuddy / Skywalk kexts** (`AppleA7IOP`, `AppleARMPMU`, `AppleEmbeddedTempSensor`, `AppleOnboardSerial`, `AppleSMC`, `IOSlaveProcessor`, `RTBuddy`, `mDNSOffloadUserClient-Embedded`, `IONetworkingFamily`, `IOSkywalkFamily`), inflating the closure from **+2.56 MiB** to **+4.10 MiB** (+1.54 MiB wasted on absent Apple hardware).
2. **FSKit / Removable USB Mass Storage (`Files.app`)**:
   - iPadOS 24B156 has no in-kernel `msdosfs`/`exfat` kexts; FAT32/exFAT run via `fskitd`/`userfsd` backed in-kernel by **`com.apple.filesystems.lifs`** (KPI-only deps, +174,320 B total). Including `lifs` enables automatic `Files.app` mounting for USB flash drives (as well as microSD).
3. **USB Audio (`AppleUSBAudio`) transitive quirk**:
   - `com.apple.driver.AppleUSBAudio` depends on `com.apple.iokit.IOUSBDeviceFamily` (in addition to `IOUSBHostFamily`, `AppleUSBHostCompositeDevice`, `IOAudio2Family`, `AppleAudioClockLibs`).
4. **USB Ethernet (`cdc.ncm` / `cdc.ecm` / `ethernet.asix` / `AppleUSBEthernetHost`)**:
   - Pulls `com.apple.iokit.IONetworkingFamily` + `usb.networking` + `usb.cdc` (+0.39 MiB over HID+Storage+LIFS) **without** pulling `IOSkywalkFamily` (as long as `!AppleSMC` stays excluded).

### Measured Footprint Table (Exact Mach-O Segment Deltas)

| Scenario | Total Kexts (Δ) | `+__TEXT` | `+__TEXT_EXEC` | `+__DATA_CONST` | `+__DATA` | Total Δ | Largest `__PRELINK_TEXT` Hole |
|---|---:|---:|---:|---:|---:|---:|---:|
| Baseline (`profile.toml`) | 38 (+0) | 0 | 0 | 0 | 0 | 0.00 MiB | `0x251fd0` (`0xfffffe0007671fd0..078c3fa0`) |
| `host_core_cut` (`IOUSBHostFamily` + `AppleUSBXHCI` + `AppleUSBHub` + `!AppleOnboardSerial` + `!AppleSMC`) | 47 (+9) | 319,498 | 2,041,696 | 309,216 | 14,708 | **+2.56 MiB** | `0x2303f0` (cut by `AppleUSBCommon` @ `0x078a23c0`) |
| `host_core_uncut` *(no `!` exclusions)* | 57 (+19) | 492,373 | 3,216,268 | 560,864 | 29,340 | **+4.10 MiB** | `0x211b39` (`0xfffffe0007187227..07398d60`) |
| `host_hid_storage_lifs_cut` (+ Composite, HID, MassStorage, SCSI, `lifs`) | 54 (+16) | 434,789 | 2,783,780 | 390,288 | 21,721 | **+3.46 MiB** | `0x2303f0` (same largest hole as `host_core_cut`) |
| `host_hid_storage_lifs_audio_cut` (+ `AppleUSBAudio`) | 56 (+18) | 475,761 | 3,434,484 | 454,424 | 24,313 | **+4.19 MiB** | `0x22bb60` (cut by `AppleUSBAudio` @ `0x0789db30`) |
| `host_hid_storage_lifs_eth_cut` (+ NCM/ECM/ASIX/EthernetHost) | 61 (+23) | 470,587 | 3,085,112 | 456,208 | 25,981 | **+3.85 MiB** | `0x22fb90` (cut by `usb.cdc` @ `0x078a1b60`) |

### `__PRELINK_TEXT` Hole Fit Requirement (`--split-text-const`)
Because `com.apple.driver.usb.AppleUSBCommon`'s `__TEXT` sits at `0xfffffe00078a23c0` (inside the baseline's `0x251fd0` primary hole), retaining any USB kext shrinks the largest contiguous `__PRELINK_TEXT` hole from `0x251fd0` to `0x2303f0`, which is smaller than native XNU `__TEXT` (~`0x24b6d0`). Passing **`--split-text-const`** to `emit_prelink.py` places `__TEXT,__const` (~`0xd09f8` B) in the donor kernel's vacated `__TEXT` hole (`0xfffffe000700c000..07118000`, `0x10c000` B) and places the remaining native `__TEXT` (~`0x17b6d0` B) comfortably in the `0x211b39` hole (`0xfffffe0007188000..07398d60`).

---

## 3. Missing / Stubbed Kernel Symbols (7 Host-Closure Imports)

All 7 unmatched donor `com.apple.kernel` imports triggered by the USB Host closure (`IOSerialFamily` and `IOAccessoryManager`, pulled transitively by `IOUSBHostFamily`) are verified bit-for-bit in `kernelcache.im4p.decompressed` via `usb-m0/h0-prelink/fileset-24B156-usb-host-symbols.json`:

| Native XNU Symbol | Kind | Donor VA | Size / Section | Importer | Verified in 24B156 Donor |
|---|---|---|---:|---|---|
| `_ttsetwater` | Function | `0xfffffe000b314a98` | 120 B (`__TEXT_EXEC`) | `IOSerialFamily` | SHA-256 `5260b67b...` **MATCH** |
| `_cdevsw_setkqueueok` | Function | `0xfffffe000b42bfb4` | 164 B (`__TEXT_EXEC`) | `IOSerialFamily` | SHA-256 `c60d9f14...` **MATCH** |
| `_mbuf_copyback` | Function | `0xfffffe000b2f6198` | 756 B (`__TEXT_EXEC`) | `IOAccessoryManager` | SHA-256 `53a4d44b...` **MATCH** |
| `IOPMrootDomain::isLPWMode()` | Function | `0xfffffe000b5ae670` | 76 B (`__TEXT_EXEC`) | `IOAccessoryManager` | SHA-256 `0c4494a1...` **MATCH** |
| `_gPESerialBaud` | Data (u32) | `0xfffffe000b8f7e14` | `com.apple.kernel` `__DATA,__data` | `IOSerialFamily` | Section verified |
| `_tk_nin` | Data (u64) | `0xfffffe000b96cb20` | `com.apple.kernel` `__DATA,__common` | `IOSerialFamily` | Section verified |
| `_tk_rawcc` | Data (u64) | `0xfffffe000b96cb18` | `com.apple.kernel` `__DATA,__common` | `IOSerialFamily` | Section verified |

With this reviewed fixture installed, `emit_prelink.py` resolves all 7 imports cleanly (0 regressions; only the baseline `AppleImage4`/`Image4` stubs remain). Note: **zero** additional symbols are missing in `IOUSBHostFamily`, `AppleUSBXHCI`, `AppleUSBHub`, `AppleUSBHostCompositeDevice`, `IOUSBHostHIDDevice`, `IOUSBMassStorageDriver`, `IOSCSI*`, or `lifs`.

---

## 4. Phase 1 Native Kernel Object Footprint (`EldenUsbHostHw` + `EldenUsbHostProbe`)

Cross-compiled with exact 24B156 arm64e XNU recipes (`startup.o.json` / `IOPlatformExpert.cpo.json` at `-Oz -Wall -Wextra -Werror -mgeneral-regs-only`):

| Object | `__text` | `__TEXT_ro` | `__DATA_CONST` | `__DATA_rw` | Static Ctors | FP/SIMD |
|---|---:|---:|---:|---:|---:|---:|
| `EldenUsbHostHw.o` | 10,360 B | 60 B | 0 B | **0 B** | 0 | 0 |
| `EldenUsbHostProbe.o` | 3,304 B | 1,422 B | 16 B | **8 B** *(4 B net after weak `sm8750_gcc_vote_owner` merge)* | 0 | 0 |
| **Total** | **13,664 B** | **1,482 B** | **16 B** | **8 B raw / 4 B net** *(budget `<= 64 B`)* | **0** | **0** |

---

## 5. Exact Phase 2 `AppleUSBXHCI` / `IOUSBHostController` Subclassing Path

Do **not** implement `IOUSBHostController` from scratch: `com.apple.driver.usb.AppleUSBXHCI` is Apple's full xHCI 1.1+ controller implementation (`AppleUSBXHCI : IOUSBHostController : IOService`) and gives `AppleUSBHub`, `AppleUSBHostCompositeDevice`, `IOUSBHostHIDDevice`, `IOUSBMassStorageDriver`, and `AppleUSBAudio` matching for free.

### Binary-Verified `AppleUSBXHCI` 24B156 ABI (`usb-xhci-24B156.json`)
Verified **323 / 323** vtable slots and arm64e PAC diversifiers directly against `kernelcache.im4p.decompressed` chained fixups:
- **Vtable VA**: `0xfffffe000844b1a0` (323 slots; `TV` at `0xfffffe000844b190`)
- **Instance size**: `0xf88` bytes (3,976 B)
- **Metaclass / ctor / dtor**: `gMetaClass = 0xfffffe000bbc4470`, `C2 = 0xfffffe000a9337fc`, `D2 = 0xfffffe000a93386c`
- **Only 3 virtual overrides required in `EldenDwc3Xhci : public AppleUSBXHCI`**:
  1. **Slot 188** (`uint32_t opaque188_29286()`, target `0xfffffe000a765ecc`, PAC div `0x4c77` — `XHCI_DESIRED_POWER`): return `3` (keep controller powered while host role is active).
  2. **Slot 315** (`uint64_t opaque315_6067(void *base, uint32_t offset)`, target `0xfffffe000a94af2c`, PAC div `0xe26f` — `XHCI_READ64`): two 32-bit reads (`lo | ((uint64_t)hi << 32)`).
  3. **Slot 317** (`void opaque317_150564(void *base, uint32_t offset, uint64_t value)`, target `0xfffffe000a94af48`, PAC div `0x6089` — `XHCI_WRITE64`): SM8750 DWC3 **write-64-hi-lo-quirk** (`at[1] = hi; dsb sy; at[0] = lo; dsb sy;`).

### Concrete Phase 2 Integration Sequence
1. **Hardware Pre-Condition (reusing Phase 1 `EldenUsbHostHw.c`)**:
   - Release `ELDEN-XNU` console (`elden_usb_console_release`), take over APPS SMMU `0x15000000` SID `0x40` Stage-1 WB inner-shareable identity CB3 (`EldenUsbSmmu.c`), select active port on **TLMM GPIO 29** (`0` = Long-Edge C1, `1` = Short-Edge C2; verify PTN3222DUK on I2C5 `0x4f`), clear QSCRATCH VBUS overrides (`elden_usbh_qscratch_configure_host`), and switch DWC3 to Host role (`elden_usbh_dwc3_set_host_mode`, `GCTL.PRTCAPDIR = 1` + `GUSB2PHYCFG`/`GUSB3PIPECTL` quirks).
   - Keep USB3 SuperSpeed root port powered off (`elden_usbh_xhci_port_power(hw, ss_port, false)`) until QMP v8 combo PHY (`0x088e8000`) bring-up in Phase 3.
2. **Kext Load & Metaclass Registration**:
   - Call `OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI")` (brings `IOUSBHostFamily`, `AppleUSBCommon`, `IOAccessoryManager`, `IOPortFamily`), then construct `EldenDwc3Nub` and `EldenDwc3Xhci` metaclasses between `OSMetaClass::preModLoad` and `OSMetaClass::postModLoad` (stripping `__mod_init_func` from the late archive member).
3. **Provider Nub & Interrupt Routing**:
   - Publish `EldenDwc3Nub` (`usb-host0`) with single `IODeviceMemory` range `0x0a600000` length `0x8000` (`DWC3_XHCI_REGS_END`), `bus-number = 0`, and level-high `GIC_SPI 133` (**INTID 165**) wired via `armcpu_spi_attach` / `armcpu_spi_mask`.
   - Attach and `start()` `EldenDwc3Xhci` on `usb-host0`.
4. **Dual-Port DRD & Safe Teardown**:
   - Wire ADSP PMIC Glink `"PMIC_RTR_ADSP_APPS"` UCSI (`owner 32779`) → `EldenUsbRole` arbiter (Long-Edge priority, Short-Edge fallback on GPIO 29).
   - On unwind or panic, terminate `usb-host0`, execute `elden_usbh_teardown(hw, /*restore_device_role=*/true)` (`USBCMD.RS=0` → wait `USBSTS.HCH=1`, restore `GCTL.PRTCAPDIR=2` + QSCRATCH + GPIO 29), undo SMMU CB3, and reclaim the CDC console.

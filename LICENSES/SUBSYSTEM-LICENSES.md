# Subsystem License & Provenance Matrix

This repository follows a **strict source-only distribution policy**. No proprietary Apple, Qualcomm, Lenovo, Awinic, or Novatek binaries or firmware files are included. Every open-source component preserves its original license and copyright notices.

## Per-Subsystem License Table

| Subsystem / Directory | SPDX License Identifier | Upstream Lineage & Notes |
| --- | --- | --- |
| Top-level repository, build scripts, manifests, docs, `tools/` | `BSD-2-Clause-Patent` | Original UniXNU-Elden project tooling and documentation (`LICENSES/BSD-2-Clause-Patent.txt`) |
| `drivers/adreno830/` | `MIT` | Native Adreno 830 kernel driver (evolved from UniXNU `Adreno740` MIT codebase; `drivers/adreno830/LICENSE`). Excludes `EldenAdreno830MetalFirmware.h` (generated at build time from user firmware). |
| `drivers/audio/` | `BSD-2-Clause-Patent` | Original Dual AW88461 + WCD9395 + AudioReach + `IOAudio2Device` driver. Excludes `aw882xx_acf.bin`. |
| `drivers/backlight-lcd/` | `BSD-2-Clause-Patent` | Original AW99706 backlight, Dual-DSI sleep/wake (`EldenLcd24B156`), and `LegacyDisplayProbe` scanout integration. |
| `drivers/battery/` | `BSD-2-Clause-Patent` (core) & `GPL-2.0-only` (`EldenSpmiAdc.c`) | PMIC GLINK battery telemetry, ADSP split-MDT reader, FAT volume reader, RTC SDAM; `EldenSpmiAdc.c` follows Linux QCOM SPMI ADC (`GPL-2.0-only`). |
| `drivers/bluetooth/` & `drivers/bluetooth-p2/` | `BSD-2-Clause-Patent` (GENI/H4/TLV/UFS loader, IBS/Bridge/Host24B156, `elden-bluetool`, fixup JSON) & `GPL-2.0-only` (`Wcn7861*.c`) | Read-only UFS LUN 4 SHA-256 firmware verifier + GENI UART + Phase 2 `com.apple.uart.sk.bluetooth` `bluetoothd` bridge & `elden-bluetool` XPC shim; `Wcn7861{Hci,Peripheral,Startup}.c` follow Linux `btqca` (`GPL-2.0-only`). |
| `drivers/buttons/` | `BSD-2-Clause-Patent` | Physical Power/Vol+/Vol- PMIC PON driver and `EldenButtonsService` (`IOHIDEventService`). |
| `drivers/camera/` | `BSD-2-Clause-Patent` | Phase 1 dual-camera bring-up: `WL2868C` 7-LDO PMIC + SM8750 `CCI0/1` I2C master + rear `S5KJNS` (50 MP) & front `GC08A8` (8 MP) sensor probe + host ASan/UBSan tests. |
| `drivers/haptics/` & `drivers/haptics-p2/` | `BSD-2-Clause-Patent` | Dual Awinic AW86937 X-Axis LRA driver, Phase 2 `kern.elden_haptics` sysctl + 12-pattern feedback library, and host ASan/UBSan tests. |
| `drivers/iris-vpu/` | `BSD-2-Clause-Patent` | Qualcomm Iris VPU35 H.264/HEVC hardware decode & encode (`EldenIris24B156`, `EldenIrisEncHfi`, `EldenVideoToolboxPV`) + host ASan/UBSan tests. Excludes `vpu35_4v.mbn`. |
| `drivers/sdcard/` | `BSD-2-Clause-Patent` | Qualcomm SDHC2 microSD controller & `EldenSdBlockDevice` (pairs with user's stock `com.apple.filesystems.lifs`). |
| `drivers/sensors/` | `BSD-2-Clause-Patent` | Hexagon ADSP/SSC FastRPC transport, SMMU mapping, SSC pack reader, and 6 `IOHIDEventService` classes. Excludes `pack.bin`. |
| `drivers/touch/` | `BSD-2-Clause-Patent` | Novatek NT36536 TDDI SPI4 + GSI/SE-DMA + sleep/wake PM driver. Excludes `novatek_ts_csot_3k_fw.bin`. |
| `drivers/usb/` & `drivers/usbc-host/` | `MIT` (`Dwc3*`, m1n1-derived) & `BSD-2-Clause-Patent` (`elden_usb_probe.c`, `usbc-host/`) | Polled DWC3 USB CDC console derived from Asahi Linux `m1n1` (`drivers/usb/LICENSE.m1n1`) plus Phase 1 USB-C Host OTG (`xHCI`, GPIO 29 mux, `PTN3222DUK`) & 24B156 `IOUSBHostFamily`/`AppleUSBXHCI` prelink audit. |
| `drivers/wifi/` | `BSD-2-Clause-Patent` (board/QMI/FAT) & `GPL-2.0-only` (PCIe/ath12k/pwrseq) & `MIT` (`EldenWifiSmmu4K*`) | WCN7861 PCIe + MHI + QRTR + 4K SMMU + `ath12k` component sources. Excludes `.o`/`.a`, `wpa_supplicant` tarballs, and binaries. |
| `gpu-metal/adreno-metal/` | `MIT` (AdrenoMetal plugin/frontend) & `GPL-2.0-or-later OR LGPL-3.0-or-later` (`bridge/patches/0065..0092`) | Local deltas on UniXNU `AdrenoMetal` (`MIT`) and unified patches against `metal2vulkan` (`GPL-2.0-or-later OR LGPL-3.0-or-later`). Excludes pre-compiled `ScanoutScaleMetallib.h`. |
| `gpu-metal/mesa-patches/` | `MIT` | Unified patches against upstream Mesa Turnip / Freedreno (`MIT`). |
| `uefi/drivers/` (`EldenPayloadDxe`, `EldenPayloadLoader`, `EldenRamDiskDxe`) | `BSD-2-Clause-Patent` | EDK2/UEFI payload & handoff drivers. |
| `uefi/drivers/EldenUfsStage2/` | `GPL-3.0-only` | Stage-2 UFS UEFI storage module (`GPL-3.0-only`). |
| `uefi/patches/` & `uefi/overlays/` | `BSD-2-Clause-Patent` & `BSD-2-Clause` (`UniXNURamDiskDxe.c`) | Text-only EDK2/UniXNU/PakalaPkg overlay patches (strictly excludes vendor `.efi` binaries). |
| `apps/EldenBoot/` | `BSD-2-Clause-Patent` | Native iPadOS UIKit one-tap fastboot & diagnostics utility. |
| `apps/AppSync/` | `GPL-3.0-or-later` | `appinst_24b156.m`, `unixnu-appinstd.m`, and overlay builder script (`GPL-3.0-or-later`). Contains zero Apple binaries or APSL copies. |
| `soc/sm8750/` & `dts/` | `BSD-2-Clause-Patent`, `BSD-3-Clause` (`*.dts`/`*.dtsi`), & `MIT` (`LICENSE.Adreno830`) | SM8750P resource headers, RPMh/CmdDB/GPU-power helpers, and TB322FC device trees. |
| `xnu-patches/` | `BSD-2-Clause-Patent` / `MIT` (m1n1) patch files — **`APSL-2.0` patch boundary** | Unified diffs only (100 active patches in `arm64e-console-series` + 2 stripped `release/` patches). Zero Apple XNU source files are redistributed. See [`LICENSES/APSL-2.0-BOUNDARY.md`](APSL-2.0-BOUNDARY.md). |

## Source-Only Distribution Policy

1. **No Proprietary Binaries:** Apple IPSWs, kernelcaches, `dyld_shared_cache`, Mach-O system binaries, Qualcomm/OEM `.mbn`/`.bin`/`.fw`/`.tlv`/`.efi` blobs, and compiled `.metallib`/firmware C byte arrays are strictly prohibited from this repository and blocked by `tools/ci-audit.py` and `.github/workflows/sanitization-audit.yml`.
2. **Build-Time Generation:** Headers derived from user-owned firmware (such as `EldenAdreno830MetalFirmware.h`) are generated locally at build time via `tools/gen-firmware-headers.py` after SHA-256 verification against `manifests/firmware-hashes.json`.
3. **Clean License Separation:** Copyleft modules (`GPL-2.0-only`, `GPL-3.0-only`, `GPL-3.0-or-later`, `LGPL-3.0-or-later`) live in clearly delineated directories with explicit SPDX tags and full license texts under `LICENSES/`.

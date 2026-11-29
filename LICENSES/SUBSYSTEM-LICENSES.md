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
| `drivers/camera/`, `drivers/camera-p2/` & `drivers/camera-p3/` | `BSD-2-Clause-Patent` | Phase 1 (`WL2868C` + `CCI0/1` + `S5KJNS`/`GC08A8` probe), Phase 2 (`S5KJNS`/`GC08A8` mode tables + `CSIPHY` v2.4.0 + `CSID-980`/`IFE` RDI DMA + full `TITAN_TOP`/`HF_AXI`/`SF_AXI` teardown), Phase 3 (`EldenCamAssistant.m` `CMIOExtension` LaunchDaemon with ITU-R 709/601 attachments, atomic `camHwQueue`, continuous 15–30 fps, Back=1/Front=2 `StreamPosition` + ring/ISP/VCM) + host ASan/UBSan tests. |
| `drivers/dp-altmode/` | `BSD-2-Clause-Patent` | Phase 1 USB-C DisplayPort Alt-Mode (`QMP` v8 Combo PHY + MDSS DP0 AUX/EDID/CTA-861 + DP 1.4 CR/EQ & MSA/TU + 24B156 external display architecture blueprint) + host ASan/UBSan tests. |
| `drivers/haptics/` & `drivers/haptics-p2/` | `BSD-2-Clause-Patent` | Dual Awinic AW86937 X-Axis LRA driver, Phase 2 `kern.elden_haptics` sysctl + 12-pattern feedback library, and host ASan/UBSan tests. |
| `drivers/iris-vpu/` | `BSD-2-Clause-Patent` | Qualcomm Iris VPU35 H.264/HEVC hardware decode & encode (`EldenIrisEncHfi`, `EldenVideoToolboxPV`) + host ASan/UBSan tests. Excludes `vpu35_4v.mbn`. |
| `drivers/sdcard/` | `BSD-2-Clause-Patent` | Qualcomm SDHC2 microSD controller & `EldenSdBlockDevice` (pairs with user's stock `com.apple.filesystems.lifs`). |
| `drivers/sensors/` | `BSD-2-Clause-Patent` | Hexagon ADSP/SSC FastRPC transport, SMMU mapping, SSC pack reader, and 6 `IOHIDEventService` classes. Excludes `pack.bin`. |
| `drivers/software-aes/` | `BSD-2-Clause-Patent` | UniXNU `SoftwareAES` (`IOAESAccelerator` subclass with per-device UID0-derived `0x899`/`0x89c`/`0x8a4` keys, `0xbb8`/`0x8a1` refusal, RAII scrubbing, 0 FP/SIMD, 16-bucket unsupported-selector histogram, `native_aes_format_diag`, `docs/IPADOS27-SM8750-PLAN.md`, and host ASan/UBSan tests). |
| `drivers/touch/` | `BSD-2-Clause-Patent` | Novatek NT36536 TDDI SPI4 + GSI/SE-DMA + async wake / sleep PM driver. Excludes `novatek_ts_csot_3k_fw.bin`. |
| `drivers/usb/`, `drivers/usbc-host/`, `drivers/usbc-host-p2/` | `MIT` (`Dwc3*`, m1n1-derived) & `BSD-2-Clause-Patent` (`elden_usb_probe.c`, `usbc-host/`, `usbc-host-p2/`) | Polled DWC3 USB CDC console (`drivers/usb/LICENSE.m1n1`), Phase 1 USB-C Host OTG (`xHCI`, GPIO 29 mux, `PTN3222DUK`), and Phase 2 native `EldenUsbXhciDevice : AppleUSBXHCI` (323/323 PAC vtable + SMMU CB3 + XNU exports patch + `RELEASE` prelink report). |
| `drivers/wifi/` | `BSD-2-Clause-Patent` (board/QMI/FAT) & `GPL-2.0-only` (PCIe/ath12k/pwrseq) & `MIT` (`EldenWifiSmmu4K*`) | WCN7861 PCIe + MHI + QRTR + 4K SMMU + `ath12k` component sources. Excludes `.o`/`.a`, `wpa_supplicant` tarballs, and binaries. |
| `kits/XnuPrelink/` | `BSD-2-Clause-Patent` | UniXNU `XnuPrelink` `MH_FILESET` re-linker & unit tests (includes PR #8 integer `addend` support for interior-symbol FairPlayIOKit constant slots). |
| `gpu-metal/adreno-metal/` | `MIT` (AdrenoMetal plugin/frontend) & `GPL-2.0-or-later OR LGPL-3.0-or-later` (`bridge/patches/0065..0117`) | Local deltas on UniXNU `AdrenoMetal` (`MIT`) and unified patches against `metal2vulkan` (`GPL-2.0-or-later OR LGPL-3.0-or-later`). Excludes pre-compiled `ScanoutScaleMetallib.h`. |
| `gpu-metal/adreno-metal-v2/` | `BSD-2-Clause-Patent` (`build-v2-stage.py`, docs), `MIT` (`AdrenoMetal`/Mesa patches) & `GPL-2.0-or-later OR LGPL-3.0-or-later` (`metal2vulkan` patch) | Staged `AdrenoMetal` Runtime v2 `arm64e-apple-ios27.0` build tooling, readiness report, and Round 37 patches (`KERN_DENIED 53` fix, V2 3-slot scanout, shader cache, `turnip-darwin-runtime-capabilities-v35b.patch`, scanout timing). Excludes `ScanoutScaleMetallib.h` and `build/`. |
| `gpu-metal/native-metal-a830/` | `MIT` | Phase 0 + Phase 1 Adreno 830 (`0x44050000`) / iPadOS 27.2.1 porting deltas against `UniXNU/NativeMetal` (`feat/a830-ipados27 @ 99a4e14`): `a8xx_*` Mesa headers, 4 Mesa `85fda3b36405` patches, `air-to-nir` A830 support, `pm4-a830` descriptors/emitters/tests, and `check_ios27_target.py`. Excludes `build/` and `.ir3.bin` binary fixtures. |
| `gpu-metal/mesa-patches/` | `MIT` | Unified patches against upstream Mesa Turnip / Freedreno (`MIT`). |
| `uefi/drivers/` (`EldenPayloadDxe`, `EldenPayloadLoader`, `EldenRamDiskDxe`) | `BSD-2-Clause-Patent` | EDK2/UEFI payload & handoff drivers. |
| `uefi/drivers/EldenUfsStage2/` | `GPL-3.0-only` | Stage-2 UFS UEFI storage module (`GPL-3.0-only`). |
| `uefi/patches/` & `uefi/overlays/` | `BSD-2-Clause-Patent` & `BSD-2-Clause` (`UniXNURamDiskDxe.c`) | Text-only EDK2/UniXNU/PakalaPkg overlay patches (strictly excludes vendor `.efi` binaries). |
| `apps/EldenBoot/`, `apps/EldenBootV2/`, `apps/EldenGpuSuiteV29/` | `BSD-2-Clause-Patent` | Native iPadOS UIKit one-tap fastboot, haptics lab, hardware status center, and v29–v32 Iris HW encode / hardware verification tests (source-only). |
| `apps/AppSync/` | `GPL-3.0-or-later` & `BSD-2-Clause-Patent` (`build-appsync-v35b.py`, `build-appsync-v36.py`, `build-appsync-v37.py`) | `appinst_24b156.m`, `unixnu-appinstd.m`, loopback `/local/haptics` & `/local/hwstatus` patch, and security/camera/FairPlay overlay builder scripts (`build-appsync-v37.py` adds authenticated `GET /fairplay` + Camera P3 audio-session hygiene). Contains zero Apple binaries or APSL copies. |
| `soc/sm8750/` & `dts/` | `BSD-2-Clause-Patent`, `BSD-3-Clause` (`*.dts`/`*.dtsi`), & `MIT` (`LICENSE.Adreno830`) | SM8750P resource headers, RPMh/CmdDB/GPU-power helpers, and TB322FC device trees. |
| `xnu-patches/` | `BSD-2-Clause-Patent` / `MIT` (m1n1) patch files — **`APSL-2.0` patch boundary** | Unified diffs only (114 active patches in `arm64e-console-series` + 2 stripped `release/` patches). Zero Apple XNU source files are redistributed. See [`LICENSES/APSL-2.0-BOUNDARY.md`](APSL-2.0-BOUNDARY.md). |

## Source-Only Distribution Policy

1. **No Proprietary Binaries:** Apple IPSWs, kernelcaches, `dyld_shared_cache`, Mach-O system binaries, Qualcomm/OEM `.mbn`/`.bin`/`.fw`/`.tlv`/`.efi` blobs, and compiled `.metallib`/firmware C byte arrays are strictly prohibited from this repository and blocked by `tools/ci-audit.py` and `.github/workflows/sanitization-audit.yml`.
2. **Build-Time Generation:** Headers derived from user-owned firmware (such as `EldenAdreno830MetalFirmware.h`) are generated locally at build time via `tools/gen-firmware-headers.py` after SHA-256 verification against `manifests/firmware-hashes.json`.
3. **Clean License Separation:** Copyleft modules (`GPL-2.0-only`, `GPL-3.0-only`, `GPL-3.0-or-later`, `LGPL-3.0-or-later`) live in clearly delineated directories with explicit SPDX tags and full license texts under `LICENSES/`.

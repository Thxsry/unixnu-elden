# UniXNU-Elden — iPadOS 27.2.1 (`24B156`) on Lenovo Legion Y700 Gen 4 (`TB322FC` / `SM8750P`)

<p align="center">
  <strong>Native ARM64e iPadOS 27.2.1 Bring-Up on Qualcomm Snapdragon 8 Elite (SM8750P)</strong>
</p>

<p align="center">
  <strong>English</strong> | <a href="README.zh-CN.md">简体中文</a>
</p>

<p align="center">
  <a href="#overview">Overview</a> ·
  <a href="#hardware-bring-up-status-matrix">Hardware Matrix</a> ·
  <a href="#metal-gpu-family--capability-status">Metal Families</a> ·
  <a href="#architecture--boot-chain">Architecture</a> ·
  <a href="#key-technical-highlights">Highlights</a> ·
  <a href="#quick-start-firmware-extraction--build">Build Guide</a> ·
  <a href="#acknowledgments">Acknowledgments</a> ·
  <a href="#licensing">Licensing</a>
</p>

---

## Overview

**UniXNU-Elden** is a **source-only** open-source board, kernel-driver, graphics-stack, and tooling repository for booting **iPadOS 27.2.1 (`24B156`, `arm64e` PAC, 4 KiB native XNU + prelinked `MH_FILESET`)** natively on the **Lenovo Legion Y700 Gen 4 (`TB322FC` / codename `elden`)**, powered by the **Qualcomm Snapdragon 8 Elite (`SM8750P` / Pakala)** SoC.

- **Target Hardware:** Lenovo Legion Y700 Gen 4 (`TB322FC`), SM8750P (2× Prime + 6× Performance Oryon cores), 16 GiB LPDDR5X, 8.8" CSOT `1904×3040` 120 Hz 10-bit LCD (Dual-DSI), Adreno 830 GPU (Gen8), UFS 4.0 + microSD (SDHC2), Qualcomm WCN7861 Wi-Fi 7 & Bluetooth, Dual Awinic AW88461 Smart PAs + WCD9395 Dual Analog Mics, Dual Awinic AW86937 X-Axis LRA Haptics, Qualcomm Iris VPU35, Hexagon ADSP/SSC sensor hub, and Novatek NT36536 TDDI touchscreen.
- **Current Milestone (`R42` — 120.0 FPS Safari / TestUFO Lock, True 120 Hz Slow-Drag, ABI 28 `BoImportSurface`, `Light120` 832 MHz Steady Clock & R41 Compositor/Turnip Tile-Cull Pipeline):** Production tablet release (`ram-r42-cand5-prod.img`, `87.24 MiB`, 55-kext `+FairPlayIOKit`, `40/64` text-fixups, `s2idle-auto=0`, `elden-dp=0`) live-verified with **0 panics, 0 GPU/SMMU/GMU faults, 0 recoveries, and 0 wait-timeouts across 41,546 submits**, combining **Rounds 41–42** — **(1) Safari / TestUFO 120.0 FPS & ABI 28 `BoImportSurface` (`drivers/adreno830/`, `gpu-metal/adreno-metal/`, `gpu-metal/mesa-patches/turnip-r42-bo-import-surface-and-s4-diag.patch`)**: added KMD ABI 28 `BoImportSurface` (`selector=10`, strict task-capability + RO/OOM quarantine + 128-slot surface fence pre-reservation + cross-ring RAW/WAR/WAW hazard tracking) and Metal/Turnip IOSurface import-cache + scoped hint fast path, eliminating per-frame IOSurface import churn (`dImp=0`, `dSurf=0`) and cutting Safari steady CPU (`WebKit.GPU` `262.1 ms/s` `-57%`, `backboardd` `139.8 ms/s` `-73%`, `kernel_task` `43.9 ms/s` `-74%`); live-verified **`120.0 FPS` (`5,194 / 5,194` = 100.0% `<= 10.5 ms`, `p50 = 8.33 ms`, `p95 = 8.41 ms`, `max = 8.65 ms`, bright-green `READY* | 120 fps | 120 Hz`)**, GPU `p50 = 1.50 ms / p95 = 1.53 ms / max = 1.80 ms`, while `A830Dcvs` `Light120` holds `832 MHz / bus=6` (0 exits, 0 excess votes); power: an earlier R42 build (cand3) read `9.71 W` → `8.40 W` avg for Safari 120 Hz steady state, but the final cand5 run was captured on the charger (`chg=1` throughout), so cand5 power is not yet re-measured; **(2) True 120 Hz Slow-Drag & R41 Compositor / Turnip / Metal2Vulkan Pipeline (`xnu-patches/elden-24b156-r41-compositor-prime.patch`, `gpu-metal/adreno-metal/bridge/patches/0128..0132`, `gpu-metal/mesa-patches/turnip-r41-*.patch`)**: XNU routes non-kernel user-space `FIXPRI/RT` threads (`backboardd` `CARenderServer` & propagated Metal workers) to Prime (`PSET_AMP_P`) while keeping `kernel_task` and screen-off idle strictly on E-cluster; `metal2vulkan` `0128..0132` (Sync2 + imageblock bounds hoisting, rotated read alias & barrier, standing fold & general crop fast-guard) + Turnip `turnip-r41-p4-tile-cull-load-store-pred.patch` (A830 non-FDM tile culling + load/store predication) deliver live-verified slow-drag frame pacing (in-swipe intervals `<= 10.5 ms`) of **Settings `481/483` (99.6%, `p95 = 8.62 ms`)** and **Bilibili `393/408` (96.3%, `p95 = 9.18 ms`, 13 intervals `> 16.7 ms`)**; the KMD Phase 3 adaptive `postHiBudget` pacing is compiled in but ships disabled (`elden-a830-adapt=0`); known gaps in the same run: Control Center blur `134/217` (61.8%), Maps 3D pan `14/110` (12.7%, GPU-bound at 1050 MHz), and thermal tier-2 throttling while charging; building on **Rounds 33–40** (120 Hz HEVC screen recording `104.2 FPS` + Iris 2 MiB chunked SMMU DMA, `0.54–0.56 W` cool idle / `-99.5%` IPI storm fix, guarded `s2idle`, Camera Metal GPU Compute ISP `0.896 ms/frame` + Tap-to-Focus ROI, built-in `Camera.app` + Weather + App Store `sapd`, 8.5 V resonant dual haptics, 55-kext `+FairPlayIOKit` + `SoftwareAES`, Multi-SKU Dual-GPT + `EldenSlotAb`, `EldenGpuSuiteV29` 137/137, `329/329` native GLIR, `< 96 MiB` stripped `RELEASE`).

## ⚠️ Legal Disclaimer & Strict Source-Only Policy

**ZERO proprietary binaries or firmware blobs are included in this repository.**

- **No Apple software** is redistributed here: no IPSW, no `kernelcache`, no `dyld_shared_cache`, no OS/SystemOS/AppOS filesystem images, no Apple frameworks or Mach-O executables, and no verbatim APSL XNU source files (`xnu-patches/` contains unified `.patch` diffs only).
- **No Qualcomm, Lenovo, Awinic, or Novatek firmware blobs** are redistributed here: no `gen80000_*`, `aw882xx_acf.bin`, `novatek_ts_csot_3k_fw.bin`, `vpu35_4v.mbn`, `pack.bin`, vendor UEFI PMIC DXE binaries, or pre-generated `EldenAdreno830MetalFirmware.h`.
- To build a bootable image, **you must supply your own official Apple iPadOS 27.2.1 (`24B156`) IPSW and vendor firmware extracted from your own Lenovo TB322FC tablet**. Every required input is verified by SHA-256 against [`manifests/firmware-hashes.json`](manifests/firmware-hashes.json) at build time.
- **On-device zero-extraction loaders:** WCN7861 Wi-Fi (`image/peach/*`), WCN7861 Bluetooth (`image/brh*`, `tmel_peach_20.elf`), and Hexagon ADSP firmware are read strictly **read-only** from the tablet's own active-slot UFS LUN 4 `modem_{a,b}` / `bluetooth_{a,b}` partitions (`EldenSlotAb`, with inactive-slot fallback) at boot.
- **Safety policy:** Always back up your stock `boot_a`, `vbmeta_a`, and GPT before experimenting, and test new builds via non-destructive `fastboot boot ram.img` (RAM boot) first.

---

## Hardware Bring-Up Status Matrix

| Subsystem | Hardware / IC | Status | Highlights & Verified Evidence |
| --- | --- | --- | --- |
| **Display & Backlight** | CSOT `1904×3040` 120 Hz LCD + AW99706 + Dual-DSI | ✅ Verified | Native **1:1 `1904×3040 @2x`** (`952×1520 pt`, QSEED4 bypassed, 32-bit `BGRA8` via `CA_FP16_MIN_HEADROOM`, 10-bit Display P3 fallback `fb-half=2`), zero-copy GPU DirectFlip scanout (`elden-direct-flip=2`), **Round 38e native iPadOS Screen Recording clone path** (`colorRemapMode=0`/`remapMode=0` + `CA_DISABLE_DISPLAY_SCALING` + `isYCbCrDestWrapper` un-rotation), **optional QSEED4 `2D_4X4 + dir_en` (`0x4011`, `dw=0xd9`, `LM0==LM1` bit-exact split-pipe MISR CRC proven)**, **hardware SM8750 DPU Auto-AVR (`120 ↔ 60 Hz`, `vsync_dt=16665 µs`, `ur=0`, zero DCS, animation-safe 1.5 s touch quiet & steady-video gate)**, DPU12 VBlank IRQ, live AW99706 brightness with `CoreBrightness` `SyncDBV=false` wake fix + 20 ms COR fault settle (`3/3` lock/wake cycles preserve exact brightness, 0 `-1003` errors, `75,279` host checks), Dual-DSI sleep/wake (`0x28`/`0x10` ↔ `0x11`/`0x29`, `elden-dsi-sleep=2`) + Round 23 Display Level A power collapse & shared `mmcx.lvl` arbiter |
| **GPU & Graphics** | Qualcomm Adreno 830 (Gen8) | ✅ Verified | Global `supportsFamily:` **`Apple1`–`Apple5` & `Common1`–`Common3`** (plus individually wired Apple6–9/Metal3 features) / Vulkan (Turnip) / OpenGL ES (GLIR) / MPSGraph; **`turnip-r35b-a830-errata-and-fixes.patch` (16/16 upstream Mesa Gen8/A830 silicon errata & fault fixes)** + `AdrenoMetal#76` IOSurface `useCount` dedup + A830 KMD null `vm_`/`submit_` panic guards + **Round 38d `28 ms` orientation wallpaper pacing (`2×` `MercuryPosterExtension` submits `+17..+18`/rotation, 0 replays/overdue)**; `EldenGpuSuiteV29`: **137 PASS / 0 FAIL / 0 TIMEOUT** (`glsl-corpus-bili` **`329/329` 100% native GLIR**, `0` GLVM fallback), **86.57%–86.81%** 14-scenario 120 Hz UI fluidity & Bilibili **`91.1% <=10.5 ms`** (708 Landscape frames w/ R38c scroll cpugov) / **`94.5%–96.7%`** 120 Hz, L0 2-ring HW preemption `100%`, IFPC (>92%) + full `GPU_CX` collapse (`elden-a830-pwr=11`); deep Metal 3/3.2/4 gap audit in [`docs/METAL-GAP-AUDIT-24B156.md`](docs/METAL-GAP-AUDIT-24B156.md) |
| **Touchscreen** | Novatek NT36536 TDDI (SPI4 + GSI/SE-DMA) | ✅ Verified | Native `IOHIDEventService` multi-touch, SHA-256 firmware verification, two-window `>640 Hz` IRQ storm guard + **async `thread_call` TDDI wake (`-230 ms` off display-on latency)** with race-free suspend drain verified live (`errors=0`, `storms=0`) |
| **Wi-Fi 7** | Qualcomm WCN7861 (`ath12k` / Peach PCIe) | ✅ Verified | SM8750P PCIe Gen3×2 + MHI + QRTR + 4K SMMU + `wpa_supplicant 2.12` + native CoreWiFi integration (`wifi=3`), **`Ath12kWifi` PR #9/#13 (`61c3fac` WPA3-SAE + TKIP + passphrase) + Open PR #14 (single-skb flush, `IFF_ALLMULTI`, 1536B hotspot IE)**, HW TX/RX CSUM offload, 6 GHz + 5 GHz DFS, low-latency SRNG (`5.79–6.90 ms` ping, `354–392 Mbps` LAN TX), read-only UFS LUN 4 `modem_a` firmware, WMI STA PS + PCIe0 ASPM L1/L1SS + mainline `ath12k` WoWLAN / MHI `M3` suspend-resume |
| **Audio Output & Input** | Dual Awinic AW88461 Smart PAs + WCD9395 Dual Analog Mics | ✅ Verified | Native CoreAudio `IOAudio2Device` (197/197 PAC vtable audited), AudioReach SPF + SoundWire2 v2.1, exact `+4800`-frame ZeroTimeStamp pacing, calibrated daytime curve (`-36..0 dB`, `elden-audio=3`), dual-mic AMIC1+AMIC4 capture (`24,000/24,000` live frames, `rerr=0`, `gain=12` / `+18 dB`, TX Macro 4 Hz HPF + SEC7/SWR_AMIC init, haptics-serialized boot probe `peakL=162..206 / meanL=24..36`, Round 22 idle TX/SoundWire suspend with on-demand resume, `audiomxd` natively maps both `id=1` out & `id=2` in, zero userspace patches) |
| **Sensors** | Hexagon ADSP/SSC FastRPC (6-axis IMU, ALS, Hall, Compass, Prox) | ✅ Verified | 6 native `IOHIDEventService` providers (Accel 100 Hz, Gyro 100 Hz, ALS, SmartCover Hall, `QMC6308` Compass 50 Hz, gated `mn78xxx` Prox; `elden-sns=2`), 219/219 PAC vtable audited, **0-crash `locationd` + CoreMotion** dynamic rate changes (100/200 Hz) |
| **Haptics** | Dual Awinic AW86937 X-Axis LRA (`0x5A` L / `0x5B` R) | ✅ Verified | Dual-channel GENI I2C6 haptic engine (**Round 38d: 8.5 V stock boost `PLAYCFG1=0x0f`, exact 170.2 Hz resonant 146 B RAM waveform, phase-aligned dual `arm`-then-`GO`, CONT `DRV2_LVL`/`TRACK_EN=1`/`D2S_GAIN=2`, 0 faults in RAM+CONT**, mandatory 2-step STOP) + native **Settings → Sounds & Haptics UI** (`EldenHapticsSettings.dylib` + `EldenHapticsSpringBoard.m` + loopback UDP `127.0.0.1:18081` dispatcher + `kern.elden_haptics` sysctl + 12 semantic patterns) |
| **Video Decode & Encode** | Qualcomm Iris VPU35 (`vpu35_4v.mbn`) | ✅ Verified | Zero-copy H.264 & HEVC hardware decode (`iris=2`, **`-1,000 ms` fast teardown**: `HEVC 91.9 ms`, `H.264 383.9 ms`, `0` slow closes) AND hardware encode (`EldenIrisEncHfi` + `EldenVideoToolboxPV` `'encs'..'einv'`, `VBR_CFR` + bitrate-scaled `QP_PACKED`) **live-verified**: **Round 38e native iPadOS Screen Recording 53 s portrait `1904×3040` HEVC 15 Mbps HW encode (`encoded=1179`, L5.2/6.0 up to `2304×4096`) + Photos zero-copy HW decode playback (`480+` frames) pixel-perfect in Landscape & Portrait**, 1080p H.264 **124.8 fps** (PSNR Y=59.4 dB), 1080p HEVC **141.2 fps** (PSNR Y=68.3 dB), 4K HEVC **33.0 fps**, bitrate/IDR control **2,446 → 9,626 kbps (`96.3%` accuracy, 5/5 forced IDRs, 0 FW errors)** |
| **Storage & microSD** | UFS 4.0 LUN 0 + SDHC2 microSD + `com.apple.filesystems.lifs` | ✅ UFS / 🟡 SD | Live-verified read-only OS/SystemOS/AppOS + persistent APFS Data (`data-persist=2`, `data-fua=1`, **generic `elden_data_store_qualified()`**, **6 bounce buffers + 64 MiB `.vroot` cache + 6-worker parallel `cs_native4k_prepare`** cutting cold boot ~30 s to **`82.97–83.95 s`**, plus SM8750 UFS 4.0 Auto-Hibern8 + Round 26 **9/9 clock gating `off=0x1ff` / `on=0x1ff`**); `EldenSdBlockDevice` (190/190 PAC, 6/6 host tests) + stock `lifs` prelinked (live SD card test pending) |
| **Buttons, Battery & Power** | PMIC PON / Vol± / GLINK Battery / RTC Auto-Reanchor / Standby PM | ✅ Verified | Physical Power/Vol+/Vol- (`elden-btns=2`, 5 s 3-key fastboot combo), PMIC GLINK dual-cell battery telemetry (`batt=3`, instant `batt` CLI, opposite-sign zero-crossing deadband `gate=0`), **permanent RTC auto-reanchor** (`_PESetUTCTimeOfDay` weak hook, zero `assetsd.plist` tampering), progressive thermal & **R38c 120 Hz scroll CPU governor** (`cpugov=3`: `act1_until` priority-inversion fix, 1500 ms fling hold, `ncc0=3532 MHz` / `ncc1=3801 MHz`, boot peak **`70.4–73.7 °C`**, `0 tier=2`, `0` SCMI errors), and Rounds 20–26D dual-track power optimization (`2.497 W` → **`0.248 W` / `47 mA @ 5.271 V`**, Oryon PSCI 1.1 `C4/CL5/SS3`, APSS RSC DRV-2 `SLEEP_TCS`/`WAKE_TCS`, ADSP SMP2P `sleepstate=0x1000`, stock iPadOS 27 `IOPMrootDomain` S2Idle + WoWLAN/MHI `M3`) |
| **Userland, FairPlay & Offline Boot** | AppSync (`v37`) + `SoftwareAES` (`0x899`/`0x89c`/`0x8a4`) + `FairPlayIOKit` + `EldenBootV2` + Stripped `RELEASE` | ✅ DEV / 🟡 REL | **Round 37 Production (`ram-r37-prod.img`, `87.75 MiB`, SHA-256 `b172e5ec...`)**: **55-kext prelink** (`+com.apple.driver.FairPlayIOKit`, `missing=0`, `stubbed=5`), `SoftwareAES` (`drivers/software-aes/`, `a842930`, RAII scrubbing, 0 FP/SIMD, 16-bucket histogram + `native_aes_format_diag`, 2/2 ASan/UBSan PASS) with UID0-derived `0x899`/`0x89c`/`0x8a4` and `0xbb8`/`0x8a1` refused; authenticated **`GET /fairplay`** live-verified **`0x899=1, 0x89c=2, 0x8a4=3, 0xbb8=2`** (0 panics / 0 GPU faults / 0 replays / 2 dark sleep cycles); `launchd-hw-policy` (`disabled=3`), ADT `/chosen/vmm-hide`, `XnuPrelink#8` (78/78 tests), `33/64` text-fixups, `--no-wallpaper-png` native HEIC wallpapers, native ADT model name, hardened token-auth `unixnu-appinstd` (`v37`), XNU `MNT_UNION` `/` fsid unification, 3-tab `EldenBootV2`, UEFI v2 (`timeout = 2`), `< 96 MiB` `RELEASE` |
| **Bluetooth** | Qualcomm WCN7861 (GENI UART14 8 Mbps + H4/TLV + `bluetoothd`) | ✅ Verified | Phase 1 `stage=16` Peach 2.0 + Phase 2 `com.apple.uart.sk.bluetooth` kernel bridge (**`QcaBluetooth#6` BLE 5.x `0x0086fa7f` LE Event Mask** in `BtBridge.c`) + IBS UART sleep + `elden-bluetool` XPC shim + 20 verified 24B156 `bluetoothd` text-fixups (`drivers/bluetooth-p2/`) **live-verified** (`ELDEN-BT-P2: READY`, `kern.elden_bt_bootstrap` PASS, Control Center toggle + Settings Bluetooth + live discovery/pairing) |
| **USB-C Host OTG (`xHCI`)** | SM8750P DWC3 + GPIO 29 Mux + `PTN3222DUK` + `AppleUSBXHCI` | 🟡 P1+P2 Audited | Phase 1 (`drivers/usbc-host/`, 9,822 ASan/UBSan assertions) + Phase 2 (`drivers/usbc-host-p2/`): native `EldenUsbXhciDevice : AppleUSBXHCI` (**323/323** PAC vtable slots audited), Type-C GLINK UCSI role/orientation arbiter, APPS SMMU CB3 1:1 DMA, `0001-usb-host-kernel-exports.patch` (`--fuzz=0`), isolated `RELEASE` prelink (`closure=55` with `FairPlayIOKit` + `lifs`, `missing=0, stubbed=5`), 449/449 ASan/UBSan assertions |
| **USB-C DisplayPort Alt-Mode** | SM8750P QMP v8 Combo PHY + MDSS DP0 + `FSA4480` | 🟡 Phase 1 Audited | Pure C11 QMP v8 Combo PHY + MDSS DP0 AUX/E-DDC EDID/CTA-861 parser + DP 1.4 CR/EQ link training + pure-integer MSA/TU (`drivers/dp-altmode/`, 7,131 ASan/UBSan assertions, `16 B __DATA_rw`, 0 ctors/FP) + zero-new-kext Phase 2 dual-`IOMobileFramebufferLegacy` / DPU `INTF_0` blueprint (`DP-24B156-ARCHITECTURE.md`) |
| **Cameras (Rear + Front)** | `WL2868C` + `CCI0/1` + `CSIPHY` v2.4.0 + `CSID-980`/`IFE` RDI + `S5KJNS`/`GC08A8` | ✅ Live RDI + P3 CMIO | **Live-verified Round 38b 3-slot 4 KiB strict-SMMU Camera DMA pool + P3 CMIO (`drivers/camera-p2/`, `drivers/camera-p3/`):** SM8750 `CSIPHY3/4` v2.4.0 + `CSID-980` + `VFE-gen4` RDI DMA (underrun AUP shadow-slot recycle) + **3-slot 4 KiB strict-SMMU-isolated DMA pool (`0x10000000` / `0x12000000` / `0x14000000`, 17 MiB unmapped guard holes, zero `vm_page_find_contiguous` allocations)** capturing real RAW10 frames from Rear `S5KJNS` (`position=1`) & Front `GC08A8` (`position=2`) with distinct AVFoundation uniqueIDs, verified across `rear -> front -> rear` + 2 dark sleep/wake cycles (`0.59s–0.75s`, `underruns=0`, `pool_allocs=3`, `elden_disp_mm0_set` `weak_import` + full `TITAN_TOP`/`HF_AXI`/`SF_AXI` teardown) |

See [`docs/HARDWARE-MATRIX.md`](docs/HARDWARE-MATRIX.md) for register addresses, boot-args, `/chosen` keys, and detailed subsystem notes.

---

## Metal GPU Family & Capability Status

`NativeAdrenoMetal` (`gpu-metal/adreno-metal/bridge/NativeMetalObjects.rs`, `TARGET_FAMILIES`) intentionally advertises only the families whose core table requirements are met globally, while wiring individual higher-family capabilities where Turnip + `metal2vulkan` support them:

| Metal Family / Feature Tier | `supportsFamily:` Status | Notes & Evidence |
| --- | --- | --- |
| **`Apple1`, `Apple2`, `Apple3`** | ✅ Globally Advertised | Full TBDR programmable blending (`[[color(n)]]`), indirect command buffers, heaps, `MTLEvent`/`MTLSharedEvent`, ASTC LDR, ETC2/EAC, YCbCr |
| **`Apple4`, `Apple5`** | ✅ Globally Advertised | Cooperative compute imageblocks (`-53%` Liquid Glass render passes), stitched functions (`MTLFunctionStitchingGraph`), pull-model interpolation, query texture LOD; `supportsTileShaders` stays `NO` by default (opt-in `metal-tile=1`) to avoid pass-split copies |
| **`Common1`, `Common2`, `Common3`** | ✅ Globally Advertised | Cross-family limits & tier flags verified (`137/137` `EldenGpuSuiteV29`, `web/webgpu-native` **PASS**) |
| **Selected `Apple6`–`Apple9` / `Metal3` Capabilities** | ✅ Individually Wired | `ArgumentBuffersTier2` (`maxArgumentBufferSamplerCount = 65535`), `supportsBCTextureCompression` (BC1–7), `supports32BitMSAA`, `supports32BitFloatFiltering`, `supportsDynamicLibraries`, `supportsFunctionPointers`, `MTLRasterizationRateMap`, `supportsSIMDGroup`, `maxFramebufferStorageBits = 512`, ASTC HDR |
| **Global `Apple6`–`Apple9`, `Metal3`, `Metal4`** | ❌ Not Globally Advertised | Gated on missing `MTLResidencySet`, `MTLIOCommandQueue`, `MTLCounterSampleBuffer`, HW RT `MTLAccelerationStructure` plumbing, general fragment Raster Order Groups (`VK_EXT_fragment_shader_interlock`), and `MTL4*` APIs (see [`docs/METAL-GAP-AUDIT-24B156.md`](docs/METAL-GAP-AUDIT-24B156.md)) |

---

## Architecture & Boot Chain

```text
Stock Qualcomm ABL (boot_a / fastboot boot)
  └─▶ BootShim + SILICIUM_UEFI-release-v2 (EDK2 / Project Mu / PakalaPkg)
        ├─▶ EldenPayloadDxe (mounts embedded FAT32 payload, no Android ramdisk dependency)
        ├─▶ UniXNU Boot Menu (2 s timeout; stuck-key resilient; native "Reboot to Fastboot" action)
        └─▶ DarwinBoot (validates Mach-O, ADT, TrustCache, exits BootServices)
              └─▶ 4 KiB ARM64e XNU Kernel + Prelinked 24B156 MH_FILESET (55 stock kexts: USB-Host + lifs + FairPlayIOKit)
                    ├─▶ ShengUfs (UFS 4.0 LUN 0, AH8 + 64 MiB .vroot) -> Verified OS / SystemOS / AppOS + APFS Data
                    ├─▶ Adreno 830 Kernel + Metal2Vulkan (Apple1..5 + GLIR) + Mesa Turnip (120 Hz P3 Direct Flip)
                    ├─▶ NT36536 TDDI Touch (SPI4 SE-DMA + Async Wake + DSI Sleep/Wake) & PMIC Buttons (3-key Fastboot)
                    ├─▶ WCN7861 Wi-Fi 7 (PCIe/MHI/ath12k L1SS + CoreWiFi) & BT (UART14 IBS) from LUN 4 read-only
                    ├─▶ AudioReach + Dual AW88461 Speakers + WCD9395 Dual Mics (CoreAudio IOAudio2Device)
                    ├─▶ Hexagon ADSP/SSC FastRPC (6 IOHIDEventService sensors) + Dual AW86937 Haptics
                    ├─▶ Qualcomm Iris VPU35 HW Decode/Encode + Dual Camera RDI + SDHC2 microSD / LIFS
                    └─▶ AppSync Dynamic TrustCache + Loopback-Default appinstd + EldenBootV2.app
```

---

## Key Technical Highlights

1. **Zero-Whitelist Adreno 830 Metal/Vulkan/GLES/MPSGraph Stack:** Per-process 4K Stage-1 SMMU TTBR0 isolation, hardware I/O coherency, fast-ramp DCVS, anti-resonance low-priority GPU pacing, `Apple1`–`Apple5` global Metal families with cooperative compute imageblock (`-53%` render passes on iPadOS 27 Liquid Glass), `329/329` (100%) native GLIR OpenGL ES translation, and Adreno IFPC + full `GPU_CX` slumber collapse.
2. **Dark-Screen Standby Power Engineering (`2.497 W` → `0.248 W`, -90.1%):** Coordinated across GPU (`GPU_CX` collapse), Wi-Fi (`WMI` STA PS + PCIe0 L1SS/MHI M2 + mainline `ath12k` WoWLAN / `mac80211` PM / MHI `M3`), UFS 4.0 (Auto-Hibern8), Audio/BT (idle mic suspend + UART IBS), Display Level A power collapse with shared `mmcx.lvl` arbiter, SM8750 Oryon PSCI 1.1 hierarchical idle (`C4/CL5/SS3`), APSS RSC DRV-2 `SLEEP_TCS`/`WAKE_TCS`, and stock iPadOS 27 `IOPMrootDomain` S2Idle (`47 mA @ 5.271 V`, `spikes_total=0 @ 625 µs`).
3. **Synchronized Dual-DSI & Async TDDI Touch Power Management:** `EldenLcd24B156` and `EldenTouchProbe` coordinate around `DSI 0x28/0x10` ↔ `0x11/0x29`: masking GPIO 162 IRQ and draining before Sleep In, then bringing display + AW99706 backlight up immediately while re-uploading SHA-256 verified NT36536 firmware asynchronously over SE-DMA (`-230 ms` wake latency, `errors=0`, `storms=0`).
4. **Native CoreAudio Full-Duplex (Speakers + Dual Mics):** Exact `+4800`-frame ZeroTimeStamp pacing satisfying `HALS_IORawClock::Update`, dual AW88461 Smart PAs over I2C9 + AudioReach RX, and WCD9395 AMIC1+AMIC4 over SoundWire2 v2.1 + AudioReach TX (`24,000/24,000` frames, `audiomxd` natively opens both output `id=1` and input `id=2` with zero userspace patches).
5. **Offline Fastboot Safety Net (3 Independent Paths):**
   - One-tap Home Screen UIKit app (`apps/EldenBootV2/`) talking over pure POSIX loopback `127.0.0.1:8080` (works in Airplane Mode / Wi-Fi OFF) to hardened `unixnu-appinstd` → root-only `kern.elden_reboot_action` sysctl → APFS-synced `reboot_kernel()` + PSCI `SYSTEM_RESET2` bootloader cookie.
   - Hardware 5-second continuous `Power + Vol+ + Vol-` hold fallback directly in `EldenButtonsProbe`.
   - Native `"Reboot to Fastboot"` entry inside the stuck-key-resilient 2-second UEFI boot menu (`uefi/patches/`).

---

## Repository Layout

| Path | Contents |
| --- | --- |
| [`xnu-patches/`](xnu-patches/) | Curated 124-patch `arm64e-console-series` + 2 stripped `release/` patches against XNU (unified diffs only; zero Apple source files) |
| [`drivers/`](drivers/) | Native kernel drivers: `adreno830`, `armcpu`, `audio`, `backlight-lcd`, `battery`, `bluetooth`, `bluetooth-p2`, `buttons`, `camera`, `camera-p2`, `camera-p3`, `dp-altmode`, `haptics`, `haptics-p2`, `iris-vpu`, `sdcard`, `sensors`, `software-aes`, `touch`, `ufs`, `usb`, `usbc-host`, `usbc-host-p2`, `wifi` |
| [`kits/`](kits/) | `XnuPrelink/` — `MH_FILESET` prelinker, PR #8 interior-symbol `addend` support, and 78 regression unit tests |
| [`gpu-metal/`](gpu-metal/) | `adreno-metal/` production v1 deltas + 66 `metal2vulkan` patches `0065..0132`, `adreno-metal-v2/` staged Runtime v2 (`KERN_DENIED 53` fix, V2 3-slot scanout, portrait prototype), `native-metal-a830/` Phase 1 (`99a4e14`, 7/7 green), `mesa-patches/` (57 Turnip Darwin patches incl. R35b 16/16 A830 errata, R41 tile-cull/load-store predication, and R42 ABI 28 `BoImportSurface`), and `patches/0001-metal-client-persistent-cache-and-threads.patch` |
| [`uefi/`](uefi/) | `EldenPayloadDxe`, `EldenPayloadLoader`, `EldenRamDiskDxe`, `EldenUfsStage2`, UEFI `"Reboot to Fastboot"` & stuck-key resilience patches & text-only overlays |
| [`apps/`](apps/) | `EldenBoot` / `EldenBootV2` (3-tab native UIKit fastboot + haptics lab + hardware status utility), `EldenGpuSuiteV29` (Iris VPU35 HW encode & v29–v32 hardware tests), and `AppSync` (`unixnu-appinst`, `unixnu-appinstd`, loopback/security builders) |
| [`soc/sm8750/`](soc/sm8750/) & [`dts/`](dts/) | SM8750P SoC headers, RPMh/CmdDB/SMMU/GPU-power helpers, and TB322FC device trees |
| [`configs/`](configs/) | Sanitized `elden-ufs_ipados27_display_defconfig` and offline `unixnu.toml.release.example` (`timeout = 2`) |
| [`manifests/`](manifests/) | `firmware-hashes.json` — exact byte sizes & SHA-256 digests of every required Apple IPSW & TB322FC vendor firmware input |
| [`tools/`](tools/) | `extract-vendor-fw.py`, `gen-firmware-headers.py`, `calc_sku_layout.py`, `daily_driver_audit.py`, `ci-audit.py`, `build-release.sh`, `pack_elden_system_gpu.py`, and host control/capture utilities |
| [`docs/`](docs/) | `PROVISIONING-GUIDE.md`, `BUILD-GUIDE.md`, `HARDWARE-MATRIX.md`, `ARCHITECTURE.md`, `METAL-GAP-AUDIT-24B156.md`, and `ICONSERVICESAGENT-AUDIT-24B156.md` |
| [`LICENSES/`](LICENSES/) | Full SPDX license texts, `APSL-2.0-BOUNDARY.md`, and `SUBSYSTEM-LICENSES.md` provenance matrix |

---

## Quick Start: Firmware Extraction & Build

1. **Copy and edit the local configuration template** (`local.toml` is gitignored):
   ```bash
   cp local.toml.example local.toml
   # Set paths to your local UniXNU checkout, official 24B156 IPSW, vendor firmware dir, and APFS Data UUID
   ```

2. **Extract and SHA-256 verify vendor firmware from your own TB322FC tablet:**
   ```bash
   # Print read-only adb extraction commands
   python3 tools/extract-vendor-fw.py --print-commands

   # Verify and stage from a local dump directory
   python3 tools/extract-vendor-fw.py --dump-dir /path/to/your/tb322fc-dump --out-dir ./local-inputs/firmware
   ```

3. **Generate build-time firmware headers locally** (SHA-256 verified against `manifests/firmware-hashes.json`):
   ```bash
   export ELDEN_FW_DIR="$PWD/local-inputs/firmware"
   python3 tools/gen-firmware-headers.py      --fw-dir "$ELDEN_FW_DIR"      --out drivers/adreno830/EldenAdreno830MetalFirmware.h      --check-vendor
   ```

4. **Run the repository sanitization audit before committing or publishing changes:**
   ```bash
   python3 tools/ci-audit.py
   ```

5. **Provision, build, and RAM-boot test:** Follow [`docs/PROVISIONING-GUIDE.md`](docs/PROVISIONING-GUIDE.md) (multi-SKU 12/16 GB RAM & 256 GB/512 GB/1 TB UFS layout via `tools/calc_sku_layout.py`, stock backup, and rollback) and [`docs/BUILD-GUIDE.md`](docs/BUILD-GUIDE.md), run `tools/build-release.sh --dry-run` (then full build), always test via `fastboot boot ram.img` first, and validate on live hardware with `tools/daily_driver_audit.py`.

---

## Acknowledgments

This project stands on the shoulders of many outstanding open-source projects, engineers, and reverse-engineering communities. Deep thanks to all of them:

- **[UniXNU](https://github.com/UniXNU) & DarwinBoot & [TAY0123/UNIXNU_elden](https://github.com/TAY0123/UNIXNU_elden)** — Foundational 4 KiB ARM64e XNU bootstrap, `XnuPrelink` `MH_FILESET` re-linker, `DarwinBoot` UEFI loader, `ShengUfs` source storage, `AdrenoMetal` / `NativeBridgeMetalFrontend` architecture, `PaganiBt`, and the initial Elden board bring-up.
- **[Project Silicium](https://github.com/Project-Silicium) / `mu_wide_platforms` / [Project Mu](https://microsoft.github.io/mu/) / [TianoCore EDK2](https://github.com/tianocore/edk2)** — Qualcomm Snapdragon / Pakala (`SM8750`) UEFI firmware base (`SILICIUM_UEFI`).
- **[Mesa3D](https://mesa3d.org/) / Freedreno & Turnip Contributors** — Open-source Vulkan driver for Qualcomm Adreno 8xx (`Gen8` / Adreno 830).
- **`metal2vulkan` & Shader Compiler Ecosystem** — Metal-to-Vulkan translation pipeline powering Metal, OpenGL ES (GLIR), and MPSGraph execution on Adreno.
- **[Asahi Linux (`m1n1`)](https://github.com/AsahiLinux/m1n1)** — Polled DWC3 USB CDC early console code (`MIT`, preserved in `xnu-patches/elden-24b156-usb-console.LICENSE.m1n1` and `drivers/usb/LICENSE.m1n1`).
- **[Linux Kernel](https://kernel.org/) & Qualcomm Open-Source Maintainers** — Hardware documentation and reference implementations across `ath12k` / `mac80211` / `mhi` / `qrtr` (WCN7861 Wi-Fi 7), `drivers/media/platform/qcom/iris` (VPU35 HFIv2), `drivers/bluetooth/btqca.c` (WCN7861 Bluetooth), `drivers/gpu/drm/msm` (Adreno 830 / GMU / DPU12 / DSI), `sound/soc/qcom` (AudioReach / WCD9395 / SoundWire), `Awinic` (`aw88461` / `aw86937` / `aw99706`), and `Novatek` (`NT36536`).
- **Armada TB322FC / Legion Y700 Gen 4 Community (`GEEKiDoS`, `h0cheung`, and contributors)** — TB322FC device-tree, board bring-up, and WCN7861 peripheral initialization references.
- **[`hexagonrpc`](https://github.com/Linux-for-Qualcomm-Mobile/hexagonrpc) & PostmarketOS / Qualcomm Linux Mobile Community** — Hexagon ADSP FastRPC / SSC sensor registry protocol documentation.
- **`wpa_supplicant` (Jouni Malinen / hostap)**, **`ldid` (Saurik / Procursus)**, **`libplist` (libimobiledevice)**, and **OpenSSL** — Userspace networking and ad-hoc code-signing foundations.
- **Apple Open Source (XNU / APSL-2.0)** — Open-source Darwin XNU kernel.

---

## Licensing

The top-level repository, build tooling, documentation, and original Elden board/driver code are licensed under **BSD-2-Clause-Patent** (see [`LICENSE`](LICENSE)). Individual subsystems retain their original upstream SPDX licenses (`MIT`, `GPL-2.0-only`, `GPL-3.0-only`, `GPL-3.0-or-later`, `LGPL-3.0-or-later`, and `APSL-2.0` patch boundary for unified diffs under `xnu-patches/`).

See [`LICENSES/SUBSYSTEM-LICENSES.md`](LICENSES/SUBSYSTEM-LICENSES.md) and [`LICENSES/APSL-2.0-BOUNDARY.md`](LICENSES/APSL-2.0-BOUNDARY.md) for the complete per-directory license and provenance matrix.

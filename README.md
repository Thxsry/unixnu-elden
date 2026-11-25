# UniXNU-Elden — iPadOS 27.2.1 (`24B156`) on Lenovo Legion Y700 Gen 4 (`TB322FC` / `SM8750P`)

<p align="center">
  <strong>Native ARM64e iPadOS 27.2.1 Bring-Up on Qualcomm Snapdragon 8 Elite (SM8750P)</strong><br>
  <strong>联想拯救者 Y700 四代（TB322FC / 骁龙 8 至尊版 SM8750P）原生运行 iPadOS 27.2.1 开源源码仓库</strong>
</p>

<p align="center">
  <a href="#english">English</a> ·
  <a href="#简体中文">简体中文</a> ·
  <a href="#hardware-bring-up-status-matrix">Hardware Matrix</a> ·
  <a href="#architecture--boot-chain">Architecture</a> ·
  <a href="#quick-start-firmware-extraction--build">Build Guide</a> ·
  <a href="#acknowledgments">Acknowledgments / 致谢</a> ·
  <a href="#licensing">Licensing</a>
</p>

---

<a id="english"></a>

## English

### Overview

**UniXNU-Elden** is a **source-only** open-source board, driver, graphics-stack, and tooling repository for booting **iPadOS 27.2.1 (`24B156`, `arm64e` PAC, 4 KiB native XNU + prelinked `MH_FILESET`)** natively on the **Lenovo Legion Y700 Gen 4 (`TB322FC` / codename `elden`)**, powered by the **Qualcomm Snapdragon 8 Elite (`SM8750P` / Pakala)** SoC:

- **Target Hardware:** Lenovo Legion Y700 Gen 4 (`TB322FC`), SM8750P (2× Prime + 6× Performance Oryon cores), 16 GiB LPDDR5X, 8.8" CSOT `1904×3040` 120 Hz 10-bit LCD (Dual-DSI), Adreno 830 GPU (Gen8), UFS 4.0 + microSD (SDHC2), Qualcomm WCN7861 Wi-Fi 7 & Bluetooth, Dual Awinic AW88461 Smart PAs + WCD9395 Dual Analog Mics, Dual Awinic AW86937 X-Axis LRA Haptics, Qualcomm Iris VPU35, Hexagon ADSP/SSC sensor hub, Novatek NT36536 TDDI touchscreen.
- **Current Milestone:** Daily-usable tablet bring-up on `24B156` with **125/125** GPU conformance pass rate (Metal / Vulkan / OpenGL ES / MPSGraph), **81.9%** 120 Hz gesture smoothness with Apple4 cooperative compute imageblock (`-53%` render passes) and Adreno IFPC power folding (`-302 mW`), **6/6** lock/sleep/wake Dual-DSI + TDDI touch recovery cycles, live CoreWiFi Wi-Fi 7, live CoreAudio stereo speaker output & dual analog mic input, 6 native `IOHIDEventService` sensor providers, dual X-axis haptics, Iris VPU35 H.264/HEVC hardware video decoding, AppSync user-app sideloading, one-tap offline `EldenBoot` fastboot reboot app, and a stripped `RELEASE_ARM64_BCM2837` offline image fitting under the 96 MiB `boot_a` partition limit.

### ⚠️ Legal Disclaimer & Strict Source-Only Policy

**ZERO proprietary binaries or firmware blobs are included in this repository.**

- **No Apple software** is redistributed here: no IPSW, no `kernelcache`, no `dyld_shared_cache`, no OS/SystemOS/AppOS filesystem images, no Apple frameworks or Mach-O executables, and no verbatim APSL XNU source files (`xnu-patches/` contains unified `.patch` diffs only).
- **No Qualcomm, Lenovo, Awinic, or Novatek firmware blobs** are redistributed here: no `gen80000_*`, `aw882xx_acf.bin`, `novatek_ts_csot_3k_fw.bin`, `vpu35_4v.mbn`, `pack.bin`, vendor UEFI PMIC DXE binaries, or pre-generated `EldenAdreno830MetalFirmware.h`.
- To build a bootable image, **you must supply your own official Apple iPadOS 27.2.1 (`24B156`) IPSW and vendor firmware extracted from your own Lenovo TB322FC tablet**. Every required input is verified by SHA-256 against [`manifests/firmware-hashes.json`](manifests/firmware-hashes.json) at build time.
- **On-device zero-extraction loaders:** WCN7861 Wi-Fi (`image/peach/*`), WCN7861 Bluetooth (`image/brh*`, `tmel_peach_20.elf`), and Hexagon ADSP firmware are read strictly **read-only** from the tablet's own UFS LUN 4 `modem_a` / `bluetooth_a` partitions at boot and verified against embedded SHA-256 digests.
- **Safety policy:** Always back up your stock `boot_a`, `vbmeta_a`, and GPT before experimenting, and test new builds via non-destructive `fastboot boot ram.img` (RAM boot) first.

---

### Hardware Bring-Up Status Matrix

| Subsystem | Hardware / IC | Status | Highlights & Verified Evidence |
| --- | --- | --- | --- |
| **Display & Backlight** | CSOT `1904×3040` 120 Hz LCD + AW99706 + Dual-DSI | ✅ Verified | Native 120 Hz 10-bit Display P3 (`fb-half=2`, `elden-scanout-10bit=2`), GPU direct-flip scanout (`elden-direct-flip=2`), DPU12 VBlank IRQ, live AW99706 brightness, Dual-DSI sleep/wake (`0x28`/`0x10` ↔ `0x11`/`0x29`, `elden-dsi-sleep=2`) |
| **GPU & Graphics** | Qualcomm Adreno 830 (Gen8) | ✅ Verified | Metal / Vulkan (Turnip) / OpenGL ES (GLIR) / MPSGraph; **125/125 PASS** (`EldenGpuSuite`), **81.9%** 120 Hz gesture smoothness (**252** hitches record low), Apple4 cooperative imageblock (`-53%` render passes, Liquid Glass blur/downsample), IFPC (`-302 mW`) + `ScreenSlumber` CxKeep (`elden-a830-pwr=3`), fast-ramp DCVS, per-process 4K Stage-1 SMMU |
| **Touchscreen** | Novatek NT36536 TDDI (SPI4 + GSI/SE-DMA) | ✅ Verified | Native `IOHIDEventService` multi-touch, SHA-256 firmware verification, synchronized TDDI suspend/resume with ~220 ms SE-DMA firmware re-upload verified across **6/6** consecutive sleep/wake cycles (`errors=0`, `storms=0`) |
| **Wi-Fi 7** | Qualcomm WCN7861 (`ath12k` / Peach PCIe) | ✅ Verified | SM8750P PCIe Gen3×2 + MHI + QRTR + 4K SMMU + `wpa_supplicant 2.12` + native CoreWiFi integration (`wifi=3`), auto-join & 3-bar status icon, read-only UFS LUN 4 `modem_a` firmware |
| **Audio Output & Input** | Dual Awinic AW88461 Smart PAs + WCD9395 Dual Analog Mics | ✅ Verified | Native CoreAudio `IOAudio2Device` (197/197 PAC vtable audited), AudioReach SPF + SoundWire2 v2.1, exact `+4800`-frame ZeroTimeStamp pacing, calibrated daytime curve (`-36..0 dB`, `elden-audio=3`), dual-mic AMIC1+AMIC4 capture (`audiomxd` natively maps both `id=1` out & `id=2` in, zero userspace patches) |
| **Sensors** | Hexagon ADSP/SSC FastRPC (6-axis IMU, ALS, Hall, Compass, Prox) | ✅ Verified | 6 native `IOHIDEventService` providers (Accel 100 Hz, Gyro 100 Hz, ALS, SmartCover Hall, `QMC6308` Compass 50 Hz, gated `mn78xxx` Prox; `elden-sns=2`), 219/219 PAC vtable audited |
| **Haptics** | Dual Awinic AW86937 X-Axis LRA (`0x5A` L / `0x5B` R) | ✅ Verified | Dual-channel GENI I2C6 haptic engine live-verified (`+23.6..29.1 dB` acoustic SNR, 7.0 V cap, mandatory 2-step STOP, 7/7 host ASan/UBSan tests) |
| **Video Decode** | Qualcomm Iris VPU35 (`vpu35_4v.mbn`) | ✅ Verified | Zero-copy H.264 & HEVC hardware decode via `EldenIris24B156` + `EldenVideoToolboxPV` (`iris=2`) |
| **Storage & microSD** | UFS 4.0 LUN 0 + SDHC2 microSD + `com.apple.filesystems.lifs` | ✅ UFS / 🟡 SD | Live-verified read-only OS/SystemOS/AppOS + persistent APFS Data (`data-persist=2`, `data-fua=1`); `EldenSdBlockDevice` (190/190 PAC, 6/6 host tests) + stock `lifs` kext prelinked (live SD card test pending) |
| **Buttons, Battery & Power** | PMIC PON / Vol± / GLINK Battery / RTC SDAM / CPU DVFS | ✅ Verified | Physical Power/Vol+/Vol- (`elden-btns=2`, 5 s 3-key fastboot combo), PMIC GLINK dual-cell battery telemetry (`batt=3`), PMIC RTC SDAM persistence, progressive per-cluster thermal governor (`cpugov=3`) |
| **Userland & Offline Boot** | AppSync + `EldenBoot` + Stripped `RELEASE` XNU | ✅ DEV / 🟡 REL | Dynamic per-CDHash user-app trust (`appsync`) live-verified; one-tap `EldenBoot` fastboot app (loopback-only POSIX socket, works in Airplane Mode) + UEFI `"Reboot to Fastboot"` menu + stripped `RELEASE_ARM64_BCM2837` offline `ram.img` (`94.22 MiB < 96 MiB` `boot_a`) built & binary-audited locally (live flash QA pending) |
| **Bluetooth** | Qualcomm WCN7861 (GENI UART14 8 Mbps + H4/TLV) | 🟡 Phase 1 | Read-only UFS LUN 4 5/5 SHA-256 firmware verification + shared WCN power coexistence + 8 Mbps peripheral/TME-L activation live-verified; HCI Phase 2 (`com.apple.uart.sk.bluetooth` + `bluetoothd` bridge) in progress |
| **Video Encode / USB Host / Cameras** | Iris VPU35 Enc / DWC3 Host + DP Alt-Mode / `GC08A8` + `S5KJNS` | 🔜 Planned | Iris VPU35 H.264/HEVC HW encode (`'encs'` VTPV), USB-C Host OTG/DP Alt-Mode, and CAMSS RDI cameras under active development |

See [`docs/HARDWARE-MATRIX.md`](docs/HARDWARE-MATRIX.md) for register addresses, boot-args, `/chosen` keys, and detailed subsystem notes.

---

### Architecture & Boot Chain

```text
Stock Qualcomm ABL (boot_a / fastboot boot)
  └─▶ BootShim + SILICIUM_UEFI (EDK2 / Project Mu / PakalaPkg)
        ├─▶ EldenPayloadDxe (mounts embedded FAT32 payload, no Android ramdisk dependency)
        ├─▶ UniXNU Boot Menu (5 s timeout; native "Reboot to Fastboot" action)
        └─▶ DarwinBoot (validates Mach-O, ADT, TrustCache, exits BootServices)
              └─▶ 4 KiB ARM64e XNU Kernel + Prelinked 24B156 MH_FILESET (39 stock kexts)
                    ├─▶ ShengUfs (UFS 4.0 LUN 0) -> Verified OS / SystemOS / AppOS + Persistent APFS Data
                    ├─▶ Adreno 830 Kernel + Metal2Vulkan (GLIR + Apple4) + Mesa Turnip (120 Hz P3 Direct Flip)
                    ├─▶ NT36536 TDDI Touch (SPI4 SE-DMA + DSI Sleep/Wake) & PMIC Buttons (3-key Fastboot)
                    ├─▶ WCN7861 Wi-Fi 7 (PCIe/MHI/ath12k + CoreWiFi) & BT (UART14) from LUN 4 read-only
                    ├─▶ AudioReach + Dual AW88461 Speakers + WCD9395 Dual Mics (CoreAudio IOAudio2Device)
                    ├─▶ Hexagon ADSP/SSC FastRPC (6 IOHIDEventService sensors) + Dual AW86937 Haptics
                    ├─▶ Qualcomm Iris VPU35 Hardware Video (EldenVideoToolboxPV) + SDHC2 microSD / LIFS
                    └─▶ AppSync Dynamic TrustCache + Loopback appinstd + EldenBoot.app
```

---

### Repository Layout

| Path | Contents |
| --- | --- |
| [`xnu-patches/`](xnu-patches/) | Curated 100-patch `arm64e-console-series` + 2 stripped `release/` patches against XNU (unified diffs only; zero Apple source files) |
| [`drivers/`](drivers/) | Native kernel drivers: `adreno830`, `audio`, `backlight-lcd`, `battery`, `bluetooth`, `buttons`, `haptics`, `iris-vpu`, `sdcard`, `sensors`, `touch`, `usb`, `wifi` |
| [`gpu-metal/`](gpu-metal/) | `adreno-metal/` local deltas + `metal2vulkan` patches `0065..0092` (GLIR + v28 Apple4 imageblock), and `mesa-patches/` (37 Turnip Darwin patches) |
| [`uefi/`](uefi/) | `EldenPayloadDxe`, `EldenPayloadLoader`, `EldenRamDiskDxe`, `EldenUfsStage2`, UEFI `"Reboot to Fastboot"` menu patches & text-only overlays |
| [`apps/`](apps/) | `EldenBoot` (native UIKit one-tap fastboot utility) and `AppSync` (`unixnu-appinst`, `unixnu-appinstd`, build script) |
| [`soc/sm8750/`](soc/sm8750/) & [`dts/`](dts/) | SM8750P SoC headers, RPMh/CmdDB/SMMU/GPU-power helpers, and TB322FC device trees |
| [`configs/`](configs/) | Sanitized `elden-ufs_ipados27_display_defconfig` and offline `unixnu.toml.release.example` |
| [`manifests/`](manifests/) | `firmware-hashes.json` — exact byte sizes & SHA-256 digests of every required Apple IPSW & TB322FC vendor firmware input |
| [`tools/`](tools/) | `extract-vendor-fw.py`, `gen-firmware-headers.py`, `ci-audit.py`, `build-release.sh`, and host control/capture utilities |
| [`docs/`](docs/) | `HARDWARE-MATRIX.md`, `BUILD-GUIDE.md`, and `ARCHITECTURE.md` |
| [`LICENSES/`](LICENSES/) | Full SPDX license texts, `APSL-2.0-BOUNDARY.md`, and `SUBSYSTEM-LICENSES.md` provenance matrix |

---

### Quick Start: Firmware Extraction & Build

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
   python3 tools/gen-firmware-headers.py \
     --fw-dir "$ELDEN_FW_DIR" \
     --out drivers/adreno830/EldenAdreno830MetalFirmware.h \
     --check-vendor
   ```

4. **Run the repository sanitization audit before committing or publishing changes:**
   ```bash
   python3 tools/ci-audit.py
   ```

5. **Build and RAM-boot test:** Follow [`docs/BUILD-GUIDE.md`](docs/BUILD-GUIDE.md) and [`tools/build-release.sh`](tools/build-release.sh), and always test via `fastboot boot ram.img` first.

---

<a id="简体中文"></a>

## 简体中文

### 项目简介

**UniXNU-Elden** 是 **联想拯救者 Y700 四代（`TB322FC` / 代号 `elden` / 骁龙 8 至尊版 `SM8750P`）** 原生运行 **iPadOS 27.2.1（`24B156`，`arm64e` PAC，4 KiB 原生 XNU + 预链接 `MH_FILESET`）** 的**纯源码**开源仓库。

- **当前已完成的核心能力**：
  - **120 Hz 10-bit Display P3 显示与电源管理**：GPU Direct-Flip 零拷贝直扫、DPU12 硬件 VBlank 中断、AW99706 背光无极调光、锁屏双 DSI 真正休眠/唤醒（`0x28`/`0x10` ↔ `0x11`/`0x29`）。
  - **Adreno 830 全栈硬件加速**：Metal / Vulkan（Turnip）/ OpenGL ES（GLIR）/ MPSGraph 全打通，**`EldenGpuSuite` 125/125 零失败通过**，120 Hz 桌面手势流畅度达 **81.9%**（卡顿帧降至历史最低 **252**），支持 Apple4 协同 Compute Imageblock（Liquid Glass 毛玻璃渲染 Pass 减少 **53%**）、硬件 IFPC 省电（实测省电 **-302 mW**）与快升频 DCVS。
  - **Novatek NT36536 TDDI 触控**：原生 `IOHIDEventService` 多点触控 + SPI4 SE-DMA，已修复锁屏双 DSI 休眠后的 TDDI 断电恢复问题（息屏屏蔽中断、亮屏 ~220 ms 自动重传固件，实机连续 **6/6** 次锁屏/亮屏 `0` 错误、`0` 中断风暴）。
  - **WCN7861 Wi-Fi 7 与音频/录音**：PCIe + MHI + `ath12k` + `wpa_supplicant 2.12` 原生接入 CoreWiFi；双 AW88461 立体声扬声器 + WCD9395 SoundWire2 双模拟麦克风原生接入 CoreAudio `IOAudio2Device`（`audiomxd` 零用户态补丁原生同时打开输出 `id=1` 与输入 `id=2`）。
  - **全套传感器、双 X 轴线性马达与硬解**：Hexagon ADSP/SSC FastRPC 驱动 6 路原生 `IOHIDEventService`（100 Hz 加速度计/陀螺仪、环境光 ALS、皮套霍尔、50 Hz 指南针、门控距离传感器）；双 AW86937 X 轴线性马达（实测声学信噪比 `+23.6~29.1 dB`）；Qualcomm Iris VPU35 H.264/HEVC 硬件视频解码；`EldenSdBlockDevice` microSD + `com.apple.filesystems.lifs` 预链接；WCN7861 蓝牙 Phase 1（UFS LUN 4 5/5 只读固件校验 + 8 Mbps UART14 激活）。
  - **AppSync、一键重启 Fastboot 与脱机 `RELEASE` 架构**：支持动态按 CDHash 信任侧载应用；提供纯本地回环 `EldenBoot` 桌面 App（飞行模式/断网可用）+ 5 秒三键硬件组合 + UEFI 菜单 `"Reboot to Fastboot"` 三重脱机回刷兜底；精简版 `RELEASE_ARM64_BCM2837` 镜像已控制在 `94.22 MiB`（低于 `96 MiB` `boot_a` 分区上限 `1.78 MiB`）。

### ⚠️ 合规声明与自备固件原则

**本仓库不包含任何专有二进制文件或闭源固件。**

- **不含任何 Apple 文件**：不包含 IPSW、`kernelcache`、`dyld_shared_cache`、OS/SystemOS/AppOS 镜像、Apple 系统框架/可执行文件或 APSL 完整 XNU 源码文件（`xnu-patches/` 仅存放统一差异 `.patch` 补丁）。
- **不含任何高通/厂商私有固件**：不包含 `gen80000_*`、`aw882xx_acf.bin`、`novatek_ts_csot_3k_fw.bin`、`vpu35_4v.mbn`、`pack.bin`、厂商 UEFI PMIC DXE 二进制或预生成的 `EldenAdreno830MetalFirmware.h`。
- 构建可启动镜像前，**开发者必须自备官方 iPadOS 27.2.1 (`24B156`) IPSW，并从自己拥有的 Lenovo TB322FC 平板提取原厂固件**；所有本地输入均通过 [`manifests/firmware-hashes.json`](manifests/firmware-hashes.json) 进行 SHA-256 完整性校验。
- **零提取设备端固件加载**：WCN7861 Wi-Fi、WCN7861 蓝牙和 ADSP 固件在开机时直接以**只读方式**从平板自身 UFS LUN 4 `modem_a` / `bluetooth_a` 分区读取并校验 SHA-256。
- **刷机安全提示**：任何实验前请先完整备份原厂 `boot_a`、`vbmeta_a` 与 GPT 分区表，新编译镜像务必先通过无损 `fastboot boot ram.img` 验证。

### 快速开始（中文步骤）

1. 复制并填写本地配置模板（`local.toml` 已被 `.gitignore` 忽略）：
   ```bash
   cp local.toml.example local.toml
   ```
2. 从自有 TB322FC 平板提取并校验原厂固件：
   ```bash
   python3 tools/extract-vendor-fw.py --print-commands
   python3 tools/extract-vendor-fw.py --dump-dir /path/to/your/tb322fc-dump --out-dir ./local-inputs/firmware
   ```
3. 在本地生成构建期固件头文件（自动对照 `manifests/firmware-hashes.json` 校验 SHA-256）：
   ```bash
   export ELDEN_FW_DIR="$PWD/local-inputs/firmware"
   python3 tools/gen-firmware-headers.py \
     --fw-dir "$ELDEN_FW_DIR" \
     --out drivers/adreno830/EldenAdreno830MetalFirmware.h \
     --check-vendor
   ```
4. 运行开源脱敏自检（提交任何改动前推荐执行）：
   ```bash
   python3 tools/ci-audit.py
   ```
5. 完整编译、预链接与打包流程请见 [`docs/BUILD-GUIDE.md`](docs/BUILD-GUIDE.md) 和 [`tools/build-release.sh`](tools/build-release.sh)。

---

<a id="acknowledgments"></a>

## Acknowledgments / 致谢

This project stands on the shoulders of many outstanding open-source projects, engineers, and reverse-engineering communities. Deep thanks to all of them:
本项目离不开众多优秀开源项目与社区开发者的长期贡献，在此致以诚挚感谢：

- **[UniXNU](https://github.com/UniXNU) & DarwinBoot & [TAY0123/UNIXNU_elden](https://github.com/TAY0123/UNIXNU_elden)** — Foundational 4 KiB ARM64e XNU bootstrap, `XnuPrelink` `MH_FILESET` re-linker, `DarwinBoot` UEFI loader, `ShengUfs` source storage, `AdrenoMetal` / `NativeBridgeMetalFrontend` architecture, `PaganiBt`, and the initial Elden board bring-up.
  提供核心 4K ARM64e XNU 引导框架、`XnuPrelink` 预链接器、`DarwinBoot`、`ShengUfs` 存储架构、`AdrenoMetal` 桥接框架、`PaganiBt` 及早期 Elden 板级基础。
- **[Project Silicium](https://github.com/Project-Silicium) / `mu_wide_platforms` / [Project Mu](https://microsoft.github.io/mu/) / [TianoCore EDK2](https://github.com/tianocore/edk2)** — Qualcomm Snapdragon / Pakala (`SM8750`) UEFI firmware base (`SILICIUM_UEFI`).
  提供骁龙平台 UEFI 固件框架与 Pakala/SM8750 底层 UEFI 支持。
- **[Mesa3D](https://mesa3d.org/) / Freedreno & Turnip Contributors** — Open-source Vulkan driver for Qualcomm Adreno 8xx (`Gen8` / Adreno 830).
  提供开源高通 Adreno 830（Gen8）Vulkan 驱动 Turnip。
- **`metal2vulkan` & Shader Compiler Ecosystem** — Metal-to-Vulkan translation pipeline powering Metal, OpenGL ES (GLIR), and MPSGraph execution on Adreno.
  提供 Metal 到 Vulkan 的核心转译与着色器编译管线。
- **[Asahi Linux (`m1n1`)](https://github.com/AsahiLinux/m1n1)** — Polled DWC3 USB CDC early console code (`MIT`, preserved in `xnu-patches/elden-24b156-usb-console.LICENSE.m1n1` and `drivers/usb/LICENSE.m1n1`).
  提供早期轮询式 DWC3 USB CDC 串口控制台实现。
- **[Linux Kernel](https://kernel.org/) & Qualcomm Open-Source Maintainers** — Hardware documentation and reference implementations across `ath12k` / `mac80211` / `mhi` / `qrtr` (WCN7861 Wi-Fi 7), `drivers/media/platform/qcom/iris` (VPU35 HFIv2), `drivers/bluetooth/btqca.c` (WCN7861 Bluetooth), `drivers/gpu/drm/msm` (Adreno 830 / GMU / DPU12 / DSI), `sound/soc/qcom` (AudioReach / WCD9395 / SoundWire), `Awinic` (`aw88461` / `aw86937` / `aw99706`), and `Novatek` (`NT36536`).
  提供高通 Wi-Fi 7、Iris VPU35、蓝牙、显示/GPU、AudioReach 音频与外设驱动的开源参考。
- **Armada TB322FC / Legion Y700 Gen 4 Community (`GEEKiDoS`, `h0cheung`, and contributors)** — TB322FC device-tree, board bring-up, and WCN7861 peripheral initialization references.
  提供拯救者 Y700 四代设备树与 WCN7861 外设初始化等宝贵参考。
- **[`hexagonrpc`](https://github.com/Linux-for-Qualcomm-Mobile/hexagonrpc) & PostmarketOS / Qualcomm Linux Mobile Community** — Hexagon ADSP FastRPC / SSC sensor registry protocol documentation.
  提供 Hexagon ADSP FastRPC 与 SSC 传感器协议参考。
- **`wpa_supplicant` (Jouni Malinen / hostap)**, **`ldid` (Saurik / Procursus)**, **`libplist` (libimobiledevice)**, and **OpenSSL** — Userspace networking and ad-hoc code-signing foundations.
  提供用户态 Wi-Fi 认证与本地代码签名工具链基础。
- **Apple Open Source (XNU / APSL-2.0)** — Open-source Darwin XNU kernel.

---

<a id="licensing"></a>

## Licensing / 许可证

The top-level repository, build tooling, documentation, and original Elden board/driver code are licensed under **BSD-2-Clause-Patent** (see [`LICENSE`](LICENSE)). Individual subsystems retain their original upstream SPDX licenses (`MIT`, `GPL-2.0-only`, `GPL-3.0-only`, `GPL-3.0-or-later`, `LGPL-3.0-or-later`, and `APSL-2.0` patch boundary for unified diffs under `xnu-patches/`).

See [`LICENSES/SUBSYSTEM-LICENSES.md`](LICENSES/SUBSYSTEM-LICENSES.md) and [`LICENSES/APSL-2.0-BOUNDARY.md`](LICENSES/APSL-2.0-BOUNDARY.md) for the complete per-directory license and provenance matrix.

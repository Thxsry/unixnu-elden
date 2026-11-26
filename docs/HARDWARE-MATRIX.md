# Hardware Bring-Up Matrix — Lenovo Legion Y700 Gen 4 (TB322FC / `elden`)

Target SoC: **Qualcomm Snapdragon 8 Elite (`SM8750P` / Pakala)**  
Target OS: **iPadOS 27.2.1 (`24B156`, `arm64e`, 4 KiB native XNU + prelinked `MH_FILESET`)**

## Verified Subsystems

### 1. Display, 10-bit P3 Color & Panel Power Management
- **Panel:** CSOT 8.8" 1904×3040 @ 120 Hz LCD, Dual-DSI video/command link, Awinic AW99706 I2C backlight controller.
- **Scanout Pipeline:** GPU direct-flip (`elden-direct-flip=2`, `fb-gpu=1`, `elden-flip=1`), 10-bit Display P3 output (`fb-half=2`, `elden-scanout-10bit=2`, `elden-canvas=1`).
- **Sleep / Wake & Brightness (`DEV v31` Verified):** Lock-screen panel sleep via AW99706 shutdown + Dual-DSI DCS `0x28` (Display Off) / `0x10` (Sleep In) ↔ `0x11` (Sleep Out) / `0x29` (Display On), controlled by `/chosen` `elden-dsi-sleep=2`. Includes `CoreBrightness` `SyncDBV=false` 1-instruction fixup (`dyld_shared_cache_arm64e.38`, `0x22ca3fd54`) restoring exact post-wake brightness & 60 Hz GCD fades, plus AW99706 Clear-on-Read (`COR`) 20 ms settle re-inspection for post-wake transient `flags=0x08` (`Root-510`/`Root-511`: 3/3 consecutive lock/wake cycles + CC drag DOWN/UP verified, 0 `-1003` errors, 75,279 host model checks).

### 2. Adreno 830 GPU (Metal / Vulkan / OpenGL ES / MPSGraph)
- **Kernel Driver (`drivers/adreno830/`):** Native SM8750P GMU/HFI boot, 4K Stage-1 SMMU per-process contexts (`elden-a830-va=16`), ZAP shader bring-up, priority submission queues, fast-ramp DCVS (touch-boost + OPP table up to OPP 13), IFPC + ScreenSlumber CxKeep (`elden-a830-pwr=3`).
- **Userspace Stack (`gpu-metal/`):** `AdrenoMetal` plugin → `metal2vulkan` translator (pinned `46e7cc96` + patches `0065..0096`, including GLIR OpenGL ES decoder, Apple4 cooperative compute imageblock, and `v31` GPU memory/cache budgets) → Mesa `Turnip` Vulkan Darwin KMD (`85fda3b3` + 37 patches).
- **Verified Benchmarks (`DEV v31`):**
  - GPU & Hardware Conformance Suite (`EldenGpuSuiteV29`, `Root-509`): **137 PASS / 0 FAIL / 0 TIMEOUT** (Metal Tier 1 & Tier 2 `Apple4`–`Apple9`/`Metal3`, `stress/large-buffers` `64/256/512/1024 MB`, `stress/post-spike-map` `4608 MiB`, `stress/alloc-until-fail-then-recover` `4544 MiB`, `display/cametallayer-pacing` `8.33 ms` median / `8.34 ms` p99, `display/webkit-raf-120` `120.0 fps`, WebGPU, Vulkan, GLES, MPSGraph, Iris VPU35 H.264 & HEVC HW Encode, Audio, BT, Haptics)
  - Memory Footprint (`Root-509` / `Root-511`): **0 memory watermarks** (`SpringBoard` `150.9–158.8 MB`, peak `205.9–212.7 MB`; `backboardd` `262.3 MB`; `free_mb` `7.8–8.1 GiB`)
  - 14-Scenario 120 Hz System Gesture Smoothness: **89.3%** warm (`Root-501`: `1336/1496`, **+7.4%** over `81.9%`, GPU hitches `-70.5%`, `PTa` `1255 → 575 µs` `-54.2%`, `wptr_retry` `30,823 → 12`) / **87.6%** full `v31` stack (`Root-509`: `1359/1551`)
  - Apple4–Apple9 Metal Tier 1/2 (`elden-ca-debug=16`): **-53% render passes**, shared `m2v-sys` shader cache (`SDb 6K`), `web/webgpu-native` **PASS**.

### 3. Novatek NT36536 TDDI Touchscreen
- **Transport:** QUPv3 SPI4 + GSI / SE-DMA (`elden-touch=11`, `elden-touch-dma=0xd1000000`, `elden-touch-sedma=1`).
- **Firmware:** SHA-256 verified `novatek_ts_csot_3k_fw.bin` (253,952 B, user-supplied at build time).
- **Power Management:** Synchronized TDDI suspend/resume (`_elden_touch_suspend` / `_elden_touch_resume`) verified across **6/6** consecutive sleep/wake cycles.

### 4. WCN7861 Wi-Fi 7
- **Transport:** SM8750P PCIe RC + MHI + QRTR + 4K SMMU + `ath12k` Peach runtime (`wifi=3`).
- **Firmware:** Loaded strictly read-only at boot from UFS LUN 4 `modem_a` (`image/peach/*`).
- **Userspace:** `wpa_supplicant 2.12` LaunchDaemon bridged into iPadOS CoreWiFi with 540-byte association KEV cluster mbuf support.

### 5. Dual AW88461 Stereo Speakers + WCD9395 Dual Analog Mics (CoreAudio)
- **Output:** Dual Awinic AW88461 Smart PAs (Left I2C `0x34`, Right I2C `0x37`, Music ACF profile PID `0x2308`) driven via AudioReach + `EldenAudioDevice` (`IOAudio2Device`, 197/197 PAC vtable slots audited). Calibrated daytime curve: -36..0 dB (`elden-audio=3`, `elden-audio-vol-max=960`, `elden-audio-ceil=6`).
- **Input:** Qualcomm WCD9395 SoundWire codec dual analog microphones, verified with live FFT spectral capture (`drivers/audio/verify-mic-fft.py`).

### 6. Hexagon ADSP/SSC Sensors (`drivers/sensors/`)
- **Transport:** Hexagon ADSP FastRPC over GLINK/SMMU + read-only `pack.bin` sensor registry (`sns=1`, `/chosen` `elden-sns=2`).
- **Published `IOHIDEventService` Providers (219/219 PAC vtable slots audited each):**
  1. `EldenAccelService` (3-axis accelerometer)
  2. `EldenGyroService` (3-axis gyroscope)
  3. `EldenAlsService` (ambient light sensor)
  4. `EldenHallService` (magnetic cover / SmartCover Hall sensor)
  5. `EldenMagService` (3-axis magnetometer / compass)
  6. `EldenProximityService` (proximity sensor)

### 7. Dual AW86937 X-Axis Haptics (`drivers/haptics/` & `drivers/haptics-p2/`)
- **Phase 1 (Live-Verified):** Dual Awinic AW86937 linear resonant actuators over GENI I2C6 (`0x5A` L / `0x5B` R, `+23.6..29.1 dB` SNR, 7.0 V boost cap, mandatory 2-step STOP).
- **Phase 2 (Host-Audited):** `kern.elden_haptics` sysctl + `"EldenHaptics"` platform `IOService` + 12 semantic haptic patterns & Apple `AudioServicesSystemSoundID` mapper (`drivers/haptics-p2/`, `8 B __DATA_rw`, 6/6 ASan/UBSan test suites, `0` ctors, `0` FP/SIMD).

### 8. Qualcomm Iris VPU35 Video Decode & Hardware Encode (`drivers/iris-vpu/`)
- **Decode (Live-Verified):** Zero-copy H.264 & HEVC hardware decode (`iris=2`) using user-supplied `vpu35_4v.mbn` (2,392,776 B) bridged via `EldenVideoToolboxPV.cpp`.
- **Encode (Host-Audited & Prelinked in `v29` / `RELEASE RC3`):** Native H.264 & HEVC hardware video encoding (`EldenIrisEncHfi.c` + `EldenVideoToolboxPV` `'encs'..'einv'` protocol with `VTRating=500`, zero userspace plugin, `0 B __DATA_rw`, 1,668 host ASan/UBSan assertions).

### 9. Storage: UFS 4.0 + microSD SDHC2 + LIFS
- **UFS 4.0:** `ShengUfs` SM8750P port (`native-source-storage=1`, `native-ufs-root=1`, `-20 KiB` GPT BSS reclaim) mounting verified read-only `OS` / `SystemOS` / `AppOS` + persistent read-write APFS `Data` (`data-persist=2`, `data-fua=1`).
- **microSD (`drivers/sdcard/`):** Qualcomm SDHC2 controller + `EldenSdBlockDevice` paired with prelinked stock `com.apple.filesystems.lifs` (0 stubbed symbols).

### 10. WCN7861 Bluetooth (`drivers/bluetooth/` & `drivers/bluetooth-p2/`)
- **Phase 1:** Read-only UFS LUN 4 FAT loader (`EldenBtUfsFirmware.c`) verifying SHA-256 of all 5 stock blobs (`bluetooth_a` + `modem_a`) + GENI UART14 8 Mbps + H4/TLV startup (Peach 2.0 `stage=16` `EDL_APP_VER_RES_EVT` `0x02` fixed & verified with >10M assertions).
- **Phase 2 (Host-Audited & Prelinked in `v29` / `RELEASE RC3`):** Full `com.apple.uart.sk.bluetooth` `SOCK_STREAM` kern_control bridge (`BtIbs`, `BtBridge`, `EldenBtHost24B156`, `kern.elden_bt_bootstrap` sysctl, `8 B __DATA_rw`), thin `arm64e` `elden-bluetool` XPC shim, `/arm-io/bluetooth` + `/product/bluetooth-le` ADT, and 13 byte-verified 24B156 `bluetoothd` text-fixups (`24/32` slots).

### 11. USB-C Host OTG (`xHCI`), DisplayPort Alt-Mode & Dual Cameras (Host-Audited)
- **USB-C Host OTG (`drivers/usbc-host/` & `drivers/usbc-host-p2/`):** Phase 1 freestanding C11 DWC3/QSCRATCH/xHCI/GPIO 29 mux/NXP `PTN3222DUK` bring-up (`9,822` ASan/UBSan assertions, `8 B __DATA_rw`) + Phase 2 native `EldenUsbXhciDevice : AppleUSBXHCI` (**323/323** PAC vtable slots verified against `24B156`), Type-C GLINK UCSI role/orientation arbiter, APPS SMMU CB3 1:1 DMA, `0001-usb-host-kernel-exports.patch` (`--fuzz=0`), isolated `RELEASE` prelink dry-run (`closure=54, missing=0, stubbed=5`, `+15 KiB` gzip delta), `449/449` ASan/UBSan assertions.
- **USB-C DisplayPort Alt-Mode (`drivers/dp-altmode/`):** Phase 1 pure C11 SM8750P QMP v8 Combo PHY + MDSS DP0 AUX/E-DDC EDID/CTA-861 parser + DP 1.4 CR/EQ link training + pure-integer MSA/TU (`7,131` ASan/UBSan assertions, `16 B __DATA_rw`, `0` ctors/FP) + zero-new-kext Phase 2 dual-`IOMobileFramebufferLegacy` / DPU `INTF_0` blueprint (`DP-24B156-ARCHITECTURE.md`).
- **Dual Cameras (`drivers/camera/` & `drivers/camera-p2/`):** Phase 1 `WL2868C` 7-LDO PMIC + SM8750 `CCI0/1` + rear `S5KJNS` (50 MP) & front `GC08A8` (8 MP) probe (`8/8` tests) + Phase 2 bit-exact 866-entry streaming mode tables, SM8750 `CSIPHY3/4` v2.4.0 (103/103 table), `CSID-980` + `VFE-gen4` RDI ping-pong DMA + pure-integer RAW10→NV12 (`4/4` ASan/UBSan suites, `16 B` net `__DATA_rw`), plus 24B156 zero-patch `CMIOExtension` LaunchDaemon blueprint (`CAMERA-24B156-IOS-BRIDGE.md`).

### 12. Physical Buttons, PMIC Battery/RTC & Thermal Governor
- **Buttons (`drivers/buttons/`):** Power, Volume Up, Volume Down via PMIC PON + `EldenButtonsService` (`elden-btns=2`, 5 s 3-key fastboot combo, 219/219 PAC slots).
- **Battery & RTC (`drivers/battery/`):** PMIC GLINK battery telemetry (`batt=3`), SPMI ADC, and PMIC SDAM RTC persistence (`elden-pmic-rtc=1`, `elden-rtc-sdam=1`).
- **CPU Governor:** Progressive per-cluster DVFS + TSENS thermal throttling + v28 boot-storm power-spike cap (`cpugov=3`).

### 13. AppSync, `EldenBootV2`, UEFI v2, Metal Client Cache Fix & Stripped `RELEASE RC4`
- **AppSync (`apps/AppSync/`):** Dynamic per-CDHash engineering trust-cache for user `.app` bundles + `unixnu-appinst` / `unixnu-appinstd` (InstallCoordination) + loopback-only `/local/haptics` & `/local/hwstatus` patch (`0001-appinstd-haptics-and-hwstatus.patch`, 36/36 unit tests).
- **`EldenBootV2` (`apps/EldenBootV2/`):** 3-tab native UIKit app (Boot & Power + Haptics Lab + Hardware Status Center) over pure POSIX loopback `127.0.0.1:8080`, paired with `EldenGpuSuiteV29` tests (`apps/EldenGpuSuiteV29/`).
- **Metal Client Cache & Thread Fix (`gpu-metal/patches/0001-metal-client-persistent-cache-and-threads.patch`):** Fixes `clientDevice()` missing recursive `mkdirP` that forced `iconservicesagent`, `SpringBoard`, `cameracaptured`, and apps into `_CS_DARWIN_USER_TEMP_DIR` (`0x6821`, wiped every boot by `dirs_cleaner`), and lowers `kPipeWorkers` to `2` for non-render-server clients (eliminating 32-thread high-watermark warnings). See [`docs/ICONSERVICESAGENT-AUDIT-24B156.md`](ICONSERVICESAGENT-AUDIT-24B156.md) and [`docs/METAL-GAP-AUDIT-24B156.md`](METAL-GAP-AUDIT-24B156.md).
- **UEFI Stuck-Key Resilience (`uefi/patches/uefi/0003-uefi-stuck-key-resilience.patch`):** Drains held keys on menu entry, detects continuously held volume keys (`>= 8` repeats) and snaps back to `xnu`, and auto-boots default `xnu` after 30 s idle (`9/9` behavioral scenarios).
- **Stripped `RELEASE RC4`:** True stripped `RELEASE_ARM64_BCM2837` kernel (`XNU_KERNEL_CONFIG=RELEASE`, `arm_vm_init.c` TrustCache fix, zero UBSan/debug boot-args, Haptics P2, WCN7861 BT P1/P2, Iris HW Encode, WCD9395 Dual-Mic, microSD + `com.apple.filesystems.lifs`, `v29b` Metal client cache fix, `SILICIUM_UEFI-release-v2.fd`) packing to **`94.27 MiB`** (`1.73 MiB` under `96 MiB` `boot_a` limit, `missing=0`, `packed IOGPUFamily ABI verified`).

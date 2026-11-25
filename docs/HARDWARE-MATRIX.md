# Hardware Bring-Up Matrix — Lenovo Legion Y700 Gen 4 (TB322FC / `elden`)

Target SoC: **Qualcomm Snapdragon 8 Elite (`SM8750P` / Pakala)**  
Target OS: **iPadOS 27.2.1 (`24B156`, `arm64e`, 4 KiB native XNU + prelinked `MH_FILESET`)**

## Verified Subsystems

### 1. Display, 10-bit P3 Color & Panel Power Management
- **Panel:** CSOT 8.8" 1904×3040 @ 120 Hz LCD, Dual-DSI video/command link, Awinic AW99706 I2C backlight controller.
- **Scanout Pipeline:** GPU direct-flip (`elden-direct-flip=2`, `fb-gpu=1`, `elden-flip=1`), 10-bit Display P3 output (`fb-half=2`, `elden-scanout-10bit=2`, `elden-canvas=1`).
- **Sleep / Wake:** Lock-screen panel sleep via AW99706 shutdown + Dual-DSI DCS `0x28` (Display Off) / `0x10` (Sleep In) ↔ `0x11` (Sleep Out) / `0x29` (Display On), controlled by `/chosen` `elden-dsi-sleep=2`.

### 2. Adreno 830 GPU (Metal / Vulkan / OpenGL ES / MPSGraph)
- **Kernel Driver (`drivers/adreno830/`):** Native SM8750P GMU/HFI boot, 4K Stage-1 SMMU per-process contexts (`elden-a830-va=16`), ZAP shader bring-up, priority submission queues, fast-ramp DCVS (touch-boost + OPP table up to OPP 13), IFPC + ScreenSlumber CxKeep (`elden-a830-pwr=3`).
- **Userspace Stack (`gpu-metal/`):** `AdrenoMetal` plugin → `metal2vulkan` translator (pinned `46e7cc96` + patches `0065..0092`, including GLIR OpenGL ES decoder and v28 Apple4 cooperative compute imageblock) → Mesa `Turnip` Vulkan Darwin KMD (`85fda3b3` + 37 patches).
- **Verified Benchmarks:**
  - GPU Conformance Suite: **125 / 125 PASS** (Metal, Vulkan, GLES, MPSGraph)
  - Home Screen Swipe Smoothness: **81.9%**
  - Apple4 Compute Backdrop (`elden-ca-debug=16`): **-53% render passes**, pixel-accurate Liquid Glass blur/downsample.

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

### 11. USB-C Host OTG (`xHCI`) & Dual Cameras (Phase 1 Host-Audited)
- **USB-C Host OTG (`drivers/usbc-host/`):** Freestanding C11 DWC3 (`0x0a600000`) / QSCRATCH / xHCI bring-up, TLMM GPIO 29 2:1 port mux (`0`=long-edge C1, `1`=short-edge C2), NXP `PTN3222DUK` repeater on I2C5 `@0x4f`, gadget-coexistence guard (`9,822` ASan/UBSan assertions, `8 B __DATA_rw`), plus complete 24B156 `IOUSBHostFamily` / `AppleUSBXHCI` (323/323 PAC vtable slots) prelink audit (`IOUSBMergeAudit.md`).
- **Dual Cameras (`drivers/camera/`):** Willsemi `WL2868C` 7-LDO PMIC (`I2C10 @0x2f`, safe bus sharing with AW99706 backlight), SM8750 `CCI0/1` (`0x0ac7b000`/`0x0ac7c000`) 16-bit I2C master, and rear Samsung `S5KJNS` (50 MP) + front GalaxyCore `GC08A8` (8 MP) power/MCLK/reset/chip-ID probe (`8/8` ASan/UBSan tests, `16 B` net `__DATA_rw`).

### 12. Physical Buttons, PMIC Battery/RTC & Thermal Governor
- **Buttons (`drivers/buttons/`):** Power, Volume Up, Volume Down via PMIC PON + `EldenButtonsService` (`elden-btns=2`, 5 s 3-key fastboot combo, 219/219 PAC slots).
- **Battery & RTC (`drivers/battery/`):** PMIC GLINK battery telemetry (`batt=3`), SPMI ADC, and PMIC SDAM RTC persistence (`elden-pmic-rtc=1`, `elden-rtc-sdam=1`).
- **CPU Governor:** Progressive per-cluster DVFS + TSENS thermal throttling + v28 boot-storm power-spike cap (`cpugov=3`).

### 13. AppSync, `EldenBoot`, UEFI v2 & Stripped `RELEASE RC3`
- **AppSync (`apps/AppSync/`):** Dynamic per-CDHash engineering trust-cache for user `.app` bundles + `unixnu-appinst` / `unixnu-appinstd` (InstallCoordination).
- **`EldenBoot` (`apps/EldenBoot/`):** Native UIKit one-tap "Reboot to Fastboot" utility backed by `kern.elden_reboot_action` sysctl (PSCI `SYSTEM_RESET2` bootloader cookie) + UEFI `"Reboot to Fastboot"` menu entry.
- **UEFI Stuck-Key Resilience (`uefi/patches/uefi/0003-uefi-stuck-key-resilience.patch`):** Drains held keys on menu entry, detects continuously held volume keys (`>= 8` repeats) and snaps back to `xnu`, and auto-boots default `xnu` after 30 s idle (`9/9` behavioral scenarios).
- **Stripped `RELEASE RC3`:** True stripped `RELEASE_ARM64_BCM2837` kernel (`XNU_KERNEL_CONFIG=RELEASE`, `arm_vm_init.c` TrustCache compatibility fix, zero UBSan/debug boot-args, `com.apple.filesystems.lifs` prelinked) packing to `94.25 MiB` (`< 96 MiB` `boot_a` limit).

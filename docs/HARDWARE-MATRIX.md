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

### 7. Dual AW86937 X-Axis Haptics (`drivers/haptics/`)
- Dual Awinic AW86937 linear resonant actuators over GENI I2C with host-verified register & waveform tests.

### 8. Qualcomm Iris VPU35 Video Decode (`drivers/iris-vpu/`)
- Hardware H.264 and HEVC decode (`iris=2`) using user-supplied `vpu35_4v.mbn` (2,392,776 B) bridged via `EldenVideoToolboxPV.cpp`.

### 9. Storage: UFS 4.0 + microSD SDHC2 + LIFS
- **UFS 4.0:** `ShengUfs` SM8750P port (`native-source-storage=1`, `native-ufs-root=1`) mounting verified read-only `OS` / `SystemOS` / `AppOS` + persistent read-write APFS `Data` (`data-persist=2`, `data-fua=1`).
- **microSD (`drivers/sdcard/`):** Qualcomm SDHC2 controller + `EldenSdBlockDevice` paired with prelinked stock `com.apple.filesystems.lifs` (0 stubbed symbols).

### 10. WCN7861 Bluetooth (Phase 1, `drivers/bluetooth/`)
- Read-only UFS LUN 4 FAT loader (`EldenBtUfsFirmware.c`) verifying SHA-256 of all 5 stock blobs (`bluetooth_a` + `modem_a`) + GENI UART + H4/TLV HCI startup.

### 11. Physical Buttons, PMIC Battery/RTC & Thermal Governor
- **Buttons (`drivers/buttons/`):** Power, Volume Up, Volume Down via PMIC PON + `EldenButtonsService` (`elden-btns=2`, 219/219 PAC slots).
- **Battery & RTC (`drivers/battery/`):** PMIC GLINK battery telemetry (`batt=3`), SPMI ADC, and PMIC SDAM RTC persistence (`elden-pmic-rtc=1`, `elden-rtc-sdam=1`).
- **CPU Governor:** Progressive per-cluster DVFS + TSENS thermal throttling + v28 boot-storm power-spike cap (`cpugov=3`).

### 12. AppSync, `EldenBoot` & Stripped RELEASE Build
- **AppSync (`apps/AppSync/`):** Dynamic per-CDHash engineering trust-cache for user `.app` bundles + `unixnu-appinst` / `unixnu-appinstd` (InstallCoordination).
- **`EldenBoot` (`apps/EldenBoot/`):** Native UIKit one-tap "Reboot to Fastboot" / system control app backed by `kern.elden_reboot_action` sysctl (PSCI `SYSTEM_RESET2` bootloader cookie) + UEFI `"Reboot to Fastboot"` menu entry.
- **RELEASE Image:** True stripped `RELEASE_ARM64_BCM2837` kernel (`XNU_KERNEL_CONFIG=RELEASE`, zero UBSan/debug/serial boot-args) fitting comfortably within the 96 MiB (`100,663,296` B) `boot_a` partition budget.

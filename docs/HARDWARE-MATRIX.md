# Hardware Bring-Up Matrix — Lenovo Legion Y700 Gen 4 (TB322FC / `elden`)

Target SoC: **Qualcomm Snapdragon 8 Elite (`SM8750P` / Pakala)**  
Target OS: **iPadOS 27.2.1 (`24B156`, `arm64e`, 4 KiB native XNU + prelinked `MH_FILESET`)**

## Verified Subsystems

### 1. Display, 10-bit P3 Color & Panel Power Management
- **Panel:** CSOT 8.8" 1904×3040 @ 120 Hz LCD, Dual-DSI video/command link, Awinic AW99706 I2C backlight controller.
- **Scanout Pipeline:** GPU direct-flip (`elden-direct-flip=2`, `fb-gpu=1`, `elden-flip=1`), 10-bit Display P3 output (`fb-half=2`, `elden-scanout-10bit=2`, `elden-canvas=1`).
- **Sleep / Wake & Brightness (`DEV v32` + Round 23 Verified):** Lock-screen panel sleep via AW99706 shutdown + Dual-DSI DCS `0x28` (Display Off) / `0x10` (Sleep In) ↔ `0x11` (Sleep Out) / `0x29` (Display On), controlled by `/chosen` `elden-dsi-sleep=2`, plus Round 23 Display Level A power collapse & shared `mmcx.lvl` arbiter with Iris VPU35. Includes `CoreBrightness` `SyncDBV=false` 1-instruction fixup (`dyld_shared_cache_arm64e.38`, `0x22ca3fd54`) restoring exact post-wake brightness & 60 Hz GCD fades, plus AW99706 Clear-on-Read (`COR`) 20 ms settle re-inspection (`3/3` consecutive lock/wake cycles + CC drag DOWN/UP verified, 0 `-1003` errors, 75,279 host model checks).

### 2. Adreno 830 GPU (Metal / Vulkan / OpenGL ES / MPSGraph)
- **Kernel Driver (`drivers/adreno830/`):** Native SM8750P GMU/HFI boot, 4K Stage-1 SMMU per-process contexts (`elden-a830-va=16`), ZAP shader bring-up, Level-0 2-ring HW preemption, priority submission queues, fast-ramp DCVS (touch-boost + OPP table up to OPP 13), 256 MiB contiguous WB BO pool, null `vm_`/`submit_` user-client panic guards (`Adreno740 2962e28`), IFPC + full `GPU_CX` collapse (`A830SlumberFull` + `A830Smmu` power gating, `elden-a830-pwr=11`).
- **Userspace Stack (`gpu-metal/`):** `AdrenoMetal` plugin (`v35b-bundle`, `AdrenoMetal#76` IOSurface `useCount` dedup + all-process `scanoutSeedBump`) → `metal2vulkan` translator (pinned `46e7cc96` + 51 local patches `0065..0117`, including GLIR OpenGL ES decoder, cooperative compute imageblock, rotated-surface & standing fixes) → Mesa `Turnip` Vulkan Darwin KMD (`85fda3b3` + 49 patches, including `turnip-r35b-a830-errata-and-fixes.patch` with 16/16 upstream Gen8/A830 silicon errata & fault fixes).
- **Truthful Metal Family Support (`NativeMetalObjects.rs`, `TARGET_FAMILIES`):**
  - **Globally advertised `supportsFamily:`:** **`Apple1`–`Apple5` and `Common1`–`Common3`** (`supportsTileShaders = NO` unless `metal-tile=1`).
  - **Individually wired Apple6–9 / Metal3 capabilities:** `ArgumentBuffersTier2` (`maxArgumentBufferSamplerCount = 65535`), `supportsBCTextureCompression` (BC1–7), `supports32BitMSAA`, `supports32BitFloatFiltering`, `supportsDynamicLibraries`, `supportsFunctionPointers`, `MTLRasterizationRateMap`, `supportsSIMDGroup`, `maxFramebufferStorageBits = 512`, `web/webgpu-native` **PASS**.
  - **Not yet globally advertised (`Apple6`–`Apple9`, `Metal3`, `Metal4`):** Gated on `MTLResidencySet`, `MTLIOCommandQueue`, `MTLCounterSampleBuffer`, HW RT `MTLAccelerationStructure` plumbing, fragment Raster Order Groups, and `MTL4*` APIs (see `docs/METAL-GAP-AUDIT-24B156.md`).
- **Verified Benchmarks (`DEV v32`):**
  - GPU & Hardware Conformance Suite (`EldenGpuSuiteV29`, `Root-516`): **137 PASS / 0 FAIL / 0 TIMEOUT** (`stress/large-buffers` `64/256/512/1024 MB`, `stress/post-spike-map` `4672 MiB`, `bili-video-blur-fbo` 4×4 patch blur `221 vs 19`, `glsl-corpus-bili` **`329/329` (100%) native GLIR, `0` GLVM fallback**, `display/cametallayer-pacing` `8.33 ms`, `display/webkit-raf-120` `120.0 fps`, WebGPU, Vulkan, GLES, MPSGraph, Iris VPU35 HW Encode, Audio, BT, Haptics)
  - Memory Footprint (`Root-516`): **0 memory watermarks** (`SpringBoard` `144–157 MB`; `free_mb` `7.5–8.7 GiB`)
  - 14-Scenario 120 Hz System Gesture Smoothness: **`v32-bundle` all-process `scanoutSeedBump`** cuts `notification-open` transients **`12 → 0`**, total transients **`13 → 1` (-92.3%)**, motion dropped frames **`612 → 488` (-20.3%)**, up to **89.3%** warm smoothness (`wptr_retry` `30,823 → 12`).

### 3. Novatek NT36536 TDDI Touchscreen
- **Transport:** QUPv3 SPI4 + GSI / SE-DMA (`elden-touch=11`, `elden-touch-dma=0xd1000000`, `elden-touch-sedma=1`).
- **Firmware:** SHA-256 verified `novatek_ts_csot_3k_fw.bin` (253,952 B, user-supplied at build time).
- **Power Management (`DEV v32`):** Async `thread_call` TDDI wake (`-230 ms` off display-on latency) with race-free suspend drain verified live (`Root-513`, `errors=0`, `storms=0`).

### 4. WCN7861 Wi-Fi 7
- **Transport:** SM8750P PCIe RC + MHI + QRTR + 4K SMMU + `ath12k` Peach runtime (`wifi=3`), HW TX/RX CSUM offload, 6 GHz + 5 GHz DFS, low-latency SRNG (`5.79–6.90 ms` ping, `354–392 Mbps` LAN TX).
- **Firmware:** Loaded strictly read-only at boot from UFS LUN 4 `modem_a` (`image/peach/*`).
- **Userspace & Power Management:** `wpa_supplicant 2.12` LaunchDaemon bridged into iPadOS CoreWiFi with `Ath12kWifi` PR #9/#13 (`61c3fac` WPA3-SAE + TKIP + passphrase) & Open PR #14 (single-skb flush, `IFF_ALLMULTI`, 1536B hotspot IE), plus WMI STA PS, PCIe0 ASPM L1/L1SS + MHI M2, and mainline `ath12k` WoWLAN (`wow.c`) / `mac80211:pm.c` / MHI `M3` suspend-resume (`ps_sync=1`, 5/5 M3 + 30/30 pings + 11/11 HTTP `/health` PASS).

### 5. Dual AW88461 Stereo Speakers + WCD9395 Dual Analog Mics (CoreAudio)
- **Output:** Dual Awinic AW88461 Smart PAs (Left I2C `0x34`, Right I2C `0x37`, Music ACF profile PID `0x2308`) driven via AudioReach + `EldenAudioDevice` (`IOAudio2Device`, 197/197 PAC vtable slots audited). Calibrated daytime curve: -36..0 dB (`elden-audio=3`, `elden-audio-vol-max=960`, `elden-audio-ceil=6`).
- **Input (`DEV v32` + Round 22):** Qualcomm WCD9395 SoundWire codec dual analog microphones (`24,000/24,000` live frames, `rerr=0`, `gain=12` / `+18 dB`, TX Macro 4 Hz HPF + SEC7/SWR_AMIC init, haptics-serialized boot probe `peakL=162..206 / meanL=24..36`), plus Round 22 idle TX/SoundWire/ADSP-PRM suspend with on-demand `startTxPath()` resume.

### 6. Hexagon ADSP/SSC Sensors (`drivers/sensors/`)
- **Transport:** Hexagon ADSP FastRPC over GLINK/SMMU + read-only `pack.bin` sensor registry (`sns=1`, `/chosen` `elden-sns=2`).
- **Published `IOHIDEventService` Providers (219/219 PAC vtable slots audited each):** `EldenAccelService`, `EldenGyroService`, `EldenAlsService`, `EldenHallService`, `EldenMagService`, `EldenProximityService` (**0-crash `locationd` + CoreMotion** dynamic 100/200 Hz rate changes).

### 7. Dual AW86937 X-Axis Haptics (`drivers/haptics/` & `drivers/haptics-p2/`)
- **Phase 1 (Live-Verified):** Dual Awinic AW86937 linear resonant actuators over GENI I2C6 (`0x5A` L / `0x5B` R, `+23.6..29.1 dB` SNR, 7.0 V boost cap, mandatory 2-step STOP).
- **Phase 2 (Host-Audited):** `kern.elden_haptics` sysctl + `"EldenHaptics"` platform `IOService` + 12 semantic haptic patterns & Apple `AudioServicesSystemSoundID` mapper (`drivers/haptics-p2/`, `8 B __DATA_rw`, 6/6 ASan/UBSan test suites, `0` ctors, `0` FP/SIMD).

### 8. Qualcomm Iris VPU35 Video Decode & Hardware Encode (`drivers/iris-vpu/`)
- **Decode (`DEV v32` Live-Verified):** Zero-copy H.264 & HEVC hardware decode (`iris=2`) using user-supplied `vpu35_4v.mbn` (2,392,776 B) with **`-1,000 ms` fast teardown** (`HEVC 91.9 ms`, `H.264 383.9 ms`, `0` slow closes).
- **Encode (`DEV v32` Live-Verified, `Root-515`):** Native H.264 & HEVC hardware video encoding (`EldenIrisEncHfi.c` + `EldenVideoToolboxPV` `'encs'..'einv'`, `VBR_CFR` + bitrate-scaled `QP_PACKED`): 1080p H.264 **124.8 fps** (`243.6 ms`, PSNR Y=59.4 dB), 1080p HEVC **141.2 fps** (`230.7 ms`, PSNR Y=68.3 dB), 4K HEVC **33.0 fps**, bitrate control **2,446 → 9,626 kbps (`96.3%` accuracy, 5/5 forced IDRs, 0 FW errors)**.

### 9. Storage: UFS 4.0 + microSD SDHC2 + LIFS
- **UFS 4.0 (`DEV v32` + Round 22):** `ShengUfs` SM8750P port (`native-source-storage=1`, `native-ufs-root=1`, 6 bounce buffers + 64 MiB `.vroot` cache + 6-worker parallel `cs_native4k_prepare` cutting cold boot ~30 s to **`82.97–83.95 s`**, plus Round 22 UFS 4.0 Auto-Hibern8 `AHIT 0x18 = 0x0C0A`) mounting verified read-only `OS` / `SystemOS` / `AppOS` + persistent read-write APFS `Data` (`data-persist=2`, `data-fua=1`).
- **microSD (`drivers/sdcard/`):** Qualcomm SDHC2 controller + `EldenSdBlockDevice` (190/190 PAC vtable verified, 6/6 ASan/UBSan host tests) paired with prelinked stock `com.apple.filesystems.lifs` (0 stubbed symbols).

### 10. WCN7861 Bluetooth (`drivers/bluetooth/` & `drivers/bluetooth-p2/`)
- **Phase 1 + Phase 2 (`DEV v35b` Live-Verified):** Read-only UFS LUN 4 FAT loader + GENI UART14 8 Mbps + `com.apple.uart.sk.bluetooth` `SOCK_STREAM` kern_control bridge (`BtIbs` UART sleep `0xFE/0xFD/0xFC`, `BtBridge` with `QcaBluetooth#6` BLE 5.x `0x0086fa7f` LE Event Mask, `EldenBtHost24B156`, `kern.elden_bt_bootstrap`), `elden-bluetool` XPC shim, `/arm-io/bluetooth` + `/product/bluetooth-le` ADT, and 20 verified 24B156 `bluetoothd` text-fixups (`33/64` total slots in R35b).

### 11. Dual Cameras (Live RDI Frames + P3 CMIOExtension), USB-C Host OTG (`xHCI`) & DisplayPort Alt-Mode
- **Dual Cameras (`drivers/camera/`, `drivers/camera-p2/` & `drivers/camera-p3/`):** `WL2868C` + `CCI0/1` + SM8750 `CSIPHY3/4` v2.4.0 + `CSID-980` + `VFE-gen4` RDI DMA + resident APPS SMMU CB78 capturing real RAW10 frames on silicon from BOTH rear `S5KJNS` (`4080×3072`) and front `GC08A8` (`3264×2448`) with `elden_disp_mm0_set` `weak_import` + full `TITAN_TOP`/`HF_AXI`/`SF_AXI` teardown. Round 36 hardens `EldenCamAssistant.m` (`CVBufferSetAttachments` ITU-R 709/601, atomic `camHwQueue` cross-sensor serialization, continuous 15–30 fps range, `StreamPosition` Back=1/Front=2) and `unixnu-appinstd` `/cam/avcapture` (`build-appsync-v36.py`: 2 MB stack, `@try/@catch`, crash-free TCC preflight with live TCC `auth=3`, `AVCaptureSessionPresetInputPriority`, NV12 fallback converter, full camera & private capture entitlements).
- **USB-C Host OTG (`drivers/usbc-host/` & `drivers/usbc-host-p2/`):** Native `EldenUsbXhciDevice : AppleUSBXHCI` (**323/323** PAC vtable slots audited), Type-C GLINK UCSI role arbiter, APPS SMMU CB3 1:1 DMA, 55-kext prelink (`+FairPlayIOKit` + `lifs`, `missing=0, stubbed=5`), 9,822 + 449 ASan/UBSan assertions.
- **USB-C DisplayPort Alt-Mode (`drivers/dp-altmode/`):** Pure C11 SM8750P QMP v8 Combo PHY + MDSS DP0 AUX/E-DDC EDID/CTA-861 + DP 1.4 CR/EQ link training + MSA/TU (`7,131` ASan/UBSan assertions, `16 B __DATA_rw`).

### 12. Physical Buttons, PMIC Battery/RTC, Thermal Governor & Standby Power Progression
- **Buttons & RTC (`drivers/buttons/`, `drivers/battery/`):** Power/Vol± (`elden-btns=2`, 5 s 3-key fastboot combo), PMIC GLINK dual-cell battery telemetry (`batt=3`), permanent RTC auto-reanchor (`_PESetUTCTimeOfDay` weak hook verified across `Root-514 → Root-515` cold reboot).
- **Boot Thermals & Standby Power (`cpugov=3` + Rounds 20–24C4b):**
  - Cold-boot peak temperature: **`70.4–73.7 °C`** (`-14 °C`, `0 tier=2`, `0` SCMI errors).
  - Settled dark-screen standby power (USB-C VBUS, Wi-Fi associated): Round 19 `2.497 W` → Round 20 `2.365 W` (A830 `GPU_CX` collapse) → Round 21 `1.915 W` (Wi-Fi WMI STA PS + PCIe0 ASPM L1) → Round 22 `1.077 W` (UFS Auto-Hibern8 + PCIe0 L1SS/MHI M2 + Mic/BT IBS) → Round 23 `0.525 W` (Display Level A collapse + shared `mmcx.lvl` arbiter + deferred Wi-Fi L1SS) → Round 24B3 `0.326–0.349 W` (`62–66 mA`, Oryon PSCI 1.1 `C4/CL5/SS3` + APSS RSC DRV-2 `SLEEP_TCS`/`WAKE_TCS` + UFS H8 `SS3` gate) → Round 24C4b **`0.248 W` (`47 mA @ 5.271 V`, -90.1%)** (stock iPadOS 27 `IOPMrootDomain` S2Idle + mainline `ath12k` WoWLAN / MHI `M3` + `ps_sync=1`, `spikes_total=0 @ 625 µs`).

### 13. FairPlayIOKit, `SoftwareAES`, AppSync (`v36`), `EldenBootV2`, UEFI v2 & Stripped `RELEASE` Parity
- **FairPlayIOKit & `SoftwareAES` (`drivers/software-aes/`, `kits/XnuPrelink/`, `DEV v36` Live-Verified):** 55-kext `MH_FILESET` prelink (`+com.apple.driver.FairPlayIOKit`, `missing=0`, `stubbed=5`, backed by `XnuPrelink#8` integer `addend` support in `kits/XnuPrelink/fileset_emit.py` + `test_fileset_emit.py`, 78/78 tests PASS); `SoftwareAES` (`NativeAES.cpp`) implements per-device UID-derived `0x899` (FairPlay local wrap) + `0x8a4` (nonce entangle) + unsupported-selector telemetry, live-booted via `elden-software-aes=1` (`ELDEN_AES: start=1 kat=1 interface=1`); `elden-24b156-launchd-hw-policy.patch` (`disabled=3`) actively scrubs `com.apple.fairplayd.A2` from persistent `disabled.plist` so stock `fairplayd.A2` runs natively; `elden-24b156-vmm-user-sysctl.patch` adds ADT `/chosen/vmm-hide=SpringBoard,bluetoothd,com.apple.WebKit.GPU,adid,fairplayd.A2,fairplayd,fairplaydeviceidentityd,akd` fallback (reclaiming ~51 B from boot-args) and read-only `kern.unixnu_fairplay_diag` telemetry sysctl.
- **AppSync (`apps/AppSync/`, `build-appsync-v36.py`):** Dynamic per-CDHash user-app trust + `unixnu-appinst` / hardened `unixnu-appinstd` (2 MB stack, `@try/@catch` crash-proof `/cam/avcapture`, live TCC `auth=3` preflight, token auth enforced on both loopback and LAN, redacted token logging after initial bootstrap, 4K SHA-256 ad-hoc signed), stock `com.apple.prngseedd.plist` preserved in `launchd.plist` (`disabled.plist`), redundant `EldenDisplayCompat.m` dropped, and `--no-wallpaper-png` native stock HEIC wallpapers.
- **XNU VFS Union-Root Unification (`elden-24b156-v32-union-root-fsid.patch`) + Persistent Metal Client Cache:** Eliminates `LSApplicationRecord` `-9499` errors and delivers 32/32 first-frame Settings icons across cold boots with 100% stock `iconservicesagent` (see `docs/ICONSERVICESAGENT-AUDIT-24B156.md`).
- **UEFI v2 & Stripped `RELEASE`:** `SILICIUM_UEFI-release-v2.fd` (`timeout = 2`, stuck-key resilience `0003-uefi-stuck-key-resilience.patch`, `"Reboot to Fastboot"`) + stripped `RELEASE_ARM64_BCM2837` offline image (`94.27 MiB` RC4 / `~94.77 MiB` projected RC5 full-v32 parity, well under the `96.00 MiB` `boot_a` limit).
- **Staged Next-Wave Branches:** Isolated **`AdrenoMetal` Runtime v2** `arm64e-apple-ios27.0` build (`AdrenoMetal` PR #73/#74/#76/#77 + `metal2vulkan` PR #1, 11.2 MiB plugin binary ready for Round 37 P0 scanout/shader-cache porting), plus dedicated downstream bring-up branches **`NativeMetal` (`feat/a830-ipados27`)** and **`SoftwareAES` (`feat/ipados27-sm8750`)**.

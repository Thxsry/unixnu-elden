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
- **Current Milestone (`DEV v32` + Native 1:1 120 Hz Fluidity, Round 33 — Standing/Barrier/CPU-Floor/Wi-Fi 7 & Third-Party App 120 Hz Live-Silicon Certified):** Daily-usable tablet bring-up on `24B156` running **native 1:1 `1904×3040 @2x` (`952×1520 pt`, QSEED4 bypassed, zero-copy DirectFlip, 32-bit `BGRA8`)** achieving **86.57%–86.81% 14-scenario 120 Hz UI fluidity at full native resolution** (R33b `1,534/1,767 = 86.81%`, R33c `1,489/1,720 = 86.57%` with `page-prev` **`100.0%` (`86/86`, `drop=0`)**, `app-scroll-up` **`100.0%` (`179/179`, `drop=0`)**, `page-prev-2` **`98.8%`**, `app-scroll-down` **`97.5%`**, `notification-close` **`93.4%`**, `control-center-open` **`88.6%`**, `wp_settings_open` **`100.0%` (`119.7 fps`)**, `wp_gallery_scroll_dn1` **`92.3%` (`111.5 fps`)**, and **third-party Bilibili Home Feed cold/warm 120 Hz scrolling at `94.5%–96.7%`**, up from `76.2%–84.6%`), powered by **Round 33 end-to-end latency & throughput upgrades**: (1) **`metal2vulkan` `0116` + `0117` + `NativeMetalObjects.rs` + Turnip `tu_cmd_buffer.cc` Fix #3C**: compositor-scoped `ContainmentPolicy::UnsafeOff` + `ExternalGuarded` rotated-scanout standing exemption across `reaches_unnamed`, `waitForEvent`/`waitForFence` (`clear_unguarded()`), and trailing signal batches + image-only folded encoder barriers + `TU_ACCESS_CCHE_READ` gating (eliminating redundant `CP_CCHE_INVALIDATE` & `RotateImageLoad` bursts on Control Center & Settings transitions with zero visual artifacts); (2) **XNU `cpugov` active-flip screen-on floors (`elden-24b156-r31-fluidity-power.patch`) & A830 touch/anim RB0 protection**: prevents Prime cores from dropping to `1,017 MHz` mid-scroll while preserving `768 MHz` static reading & dark standby; (3) **WCN7861 Wi-Fi 7 Datapath & Low-Latency Tuning**: HW TX/RX CSUM offload (`0001`/`0002`), 6 GHz + 5 GHz DFS, real `WCN7861` + `11ax`/`11be` PHY mode, `HAL_SRNG_INT_TIMER_THRESHOLD_RX=100µs`/`TX=250µs`, screen-on `ps=0/100ms` (preserving screen-off `ps=1/100ms` + `floor=2->1` standby), `60 s` screen-idle floor hysteresis -> **250 ms idle-wake ping cut `352.8 ms -> 6.23–6.90 ms` (`max 9.15 ms`, `0%` loss), 10 ms active ping `16.41 ms (140.6 ms max) -> 5.79 ms (7.96 ms max)`, LAN TX `354–392 Mbps`, `rx_err=0 tx_ref=0 nobuf=0 stalls=0`**; building on **Round 32L complete fix of all 10 live-silicon & log-audit bugs**: (1) **P0 Touch (`767K–2.11M` `-71` comm errors + `839 Hz` IRQ storm)**: `EldenTouchProbe.cpp` two-window `>640 Hz` IRQ rate-storm guard + protocol backoff/recovery -> **`errors=0 (last 0 rec=0), storms=0, svc ok=1661 fail=0`**; (2) **P0 GPU Dual-Ring (`233 ms` RB1 oscillation)**: single-hysteresis + HW Always-On GPU timestamps + `120 ms` `orient_active`/`touch_protect` pacing + `14.0/15.5 ms` `isSuperHeavyLocked()` calibration -> **`submits=17777, retired=17780, preempt 2419/2419 (100.0%), wait-timeouts=0, faults=0, recoveries=0`**; (3) **P1 Display (`94.836 ms` `slow_latch`)**: `NativeLegacyDisplay.cpp` `CTL_FLUSH` serialization + `150 ms` dwell + `<2800` scanline guard -> **`latch-max-us=8369` (`8.37 ms`) across `14,081` flips, `ELDEN-ROT-DISP=0`**; (4) **P1 Shader Cache (`866` misses + `46,657`-file boot crawl)**: unsurveyed fast-open -> **`V cache hit842 miss0 wr0` (`100.0%`)**; (5) **P2 `SpringBoard` cold-boot `BLS` watchdog restart + physical AW99706 backlight**: `build_appsync_24b156.py` compiles `BacklightMode.m` + `EldenDisplayCompat.m` with ABI assertion -> **`SB-EXIT=0`, `3,071` live `ELDEN_LCD setProperties`**; (6) **P1 `1,828 ms` wallpaper sync wait & `backboardd` `RM sys auto`**: Turnip `tu-bo-reaper` async BO cleanup (`turnip-r32l-async-bo-reap.patch`) + `tu_autotune` tiled GMEM + heavy-only `>=4 Mpx` CB split + `96/48 MiB` client BO cache (`turnip-r32l-gmem-and-bo-cache.patch`) + A830 **256 MiB contiguous WB-coherent BO pool** (`pooled=1217, peak=255`) -> **`RM gmem 136,038 (98.7% GMEM), lazy backed=0`**; (7) **Settings→Wallpaper reload/failure**: `EldenWallpaperGallery.h` serial descriptor→fetch + `EldenVideoToolboxPV.cpp` `'ests'` `-12782` + 4 decode threads -> 3/3 clean loads; (8) **Liquid Glass Clock Font Weight slider lag**: `0115-v33-r32l-clock-clear-and-pool.patch` (`memory.rs` `88 MiB / 2 blocks`, `recycle.rs` `most(0)` eliminating 13× pool fragmentation, `texture.rs`/`render.rs`/`submit.rs` `FirstMove` overwrite skipping across all 5 passes) + `MTLDispatchTypeConcurrent` / `memoryBarrierWithScope:` -> **`71.5–74.2 FPS`, `<=20 ms = 91.9%`, `max = 24.8 ms`** (matching Opacity slider `24.9 ms`); (9) **Lock Screen rotation clock scaling (~2–3 choppy frames → continuous)**: **`21` continuous Liquid Glass scaling frames (`38.0 FPS / max 76.8 ms`)** with zero `150 ms` throttling; building on R32K **smooth Wallpaper Settings, Gallery & Full-Screen Customize Editor** (`wp_settings_open` `100.0% <=12.5 ms`, `wp_gallery_scroll_dn1` `maxAll` `-87.3%`, `wp_carousel_next1` `-91.2%`, `RM other` `-99.9%`, `N no-copy remapped=0`, `0` memory `EXC_RESOURCE`) AND R32J **100% lockstep 4-orientation Lock/Home Screen wallpaper rotation** (`0x41476ffe` Seatbelt-safe `EldenMetalFlags`, cross-ring `RB1 → RB0` atomic handshake, `ROT_DIAG=1` microsecond tracing & `tools/elden-capture-rotdiag.py`), powered by **Adreno 830 Level-0 2-ring hardware preemption (`A830Preempt`, `2,419/2,419` switches `100.0%`, `drop0=0, drop1=0, to=0, faults=0, recoveries=0`)**, **`0111`–`0113` `m60` rotated-scanout mid-frame read redirection** (`end_touches` cut **99.85%** `8,156 → 12–19`, `11,817–12,493` redirected reads, rotated copy-back texels cut **2.33–2.65×** to exact `1.000×` screen/frame, max commit-to-complete **40× lower** `3,040 ms → 75 ms`), **background `PrimeShaders` quiescing (`2,651 ms → 0 ms` during UI gestures)**, **Turnip A830 `PixelFormatView` UBWC (`TU_MUTABLE_UBWC`) + 224/96 MiB `TUC` BO cache + `0109`–`0110` FP16/waitAny fixes + zero-whitelist physics-based A830 pacing & `1050 MHz / bus=7` cool touch/heavy DCVS**, **AppSync 4096-entry CDHash hash table** (preserving `CS_PLATFORM_BINARY` for all 52 staged Apple stock apps), **hardware SM8750 DPU Auto-AVR (`120 ↔ 60 Hz`, `vsync_dt=16665 µs`, `ur=0`, zero mid-animation drops)**, **zero-error boot hygiene** (`panic=0`, `apfs_trim_to_prev_fsize=0`, `AppleImage4: slot[d1ma]=0`, `WebKit W+X=0`, `EncoderOpen=0`, `ufs_timeout=0`), **5.6× faster APFS commits (`11.2 ms → 1.72–1.99 ms`)**, **screen-on active power & standby optimization** (SM8750 UFS 9/9 clock gating `off=0x1ff` + ADSP SMP2P `sleepstate=0x1000`, `0` `spikes_total` @ `625 µs` across 14M+ critical sections, PSCI 1.1 Silver `C4` + Prime `CL5` screen-on & `C4/CL5/SS3` dark, `cpugov=3` idling at `384–960 MHz / 30–34 °C`, **>92–97.6% GPU GX IFPC residency + verified Full `GPU_CX` collapse (`screenOff=1, cxOn=0, wakeUs=33.6–37.5 ms, recoveries=0`)**, Wi-Fi dynamic STA PS `0 ms` screen-on / `100 ms` screen-off + screen-off PCIe0 `floor=2->1`, on-demand `ReportInterval=0` sensors + Plan A lossless ALS dedup, and dark-screen standby cut `2.497 W` → **`0.248 W` (`47 mA @ 5.271 V`, -90.1%)** with stock `IOPMrootDomain` S2Idle + `ath12k` WoWLAN/MHI `M3`), **live Dual Camera Phase 2 RDI hardware DMA frames** (`S5KJNS` 13MP rear + `GC08A8` 8MP front: `err=0 var>0` across 3/3 boots), **~30 s faster cold boot (`82.97–83.95 s`)**, **permanent RTC auto-reanchor**, **async TDDI touch wake (`-230 ms`)**, **12× faster Iris VPU35 VideoToolbox teardown** (`124.8 / 141.2 fps` 1080p HW roundtrip, `96.3%` bitrate accuracy), `EldenGpuSuiteV29` `Root-516`: **137 PASS / 0 FAIL / 0 TIMEOUT** (`glsl-corpus-bili` **`329/329` 100% native GLIR**), **0 memory watermarks**, live Wi-Fi 7, Bluetooth Phase 2, CoreAudio speakers (`volMax=960` / `+6 dB` ceiling) + `24,000/24,000` dual-mic input, 6 sensors, dual haptics, 54-kext USB-C Host OTG (`AppleUSBXHCI`) + `lifs`, hardened `unixnu-appinstd`, and a stripped `RELEASE_ARM64_BCM2837` offline image (`< 96 MiB` `boot_a`).

## ⚠️ Legal Disclaimer & Strict Source-Only Policy

**ZERO proprietary binaries or firmware blobs are included in this repository.**

- **No Apple software** is redistributed here: no IPSW, no `kernelcache`, no `dyld_shared_cache`, no OS/SystemOS/AppOS filesystem images, no Apple frameworks or Mach-O executables, and no verbatim APSL XNU source files (`xnu-patches/` contains unified `.patch` diffs only).
- **No Qualcomm, Lenovo, Awinic, or Novatek firmware blobs** are redistributed here: no `gen80000_*`, `aw882xx_acf.bin`, `novatek_ts_csot_3k_fw.bin`, `vpu35_4v.mbn`, `pack.bin`, vendor UEFI PMIC DXE binaries, or pre-generated `EldenAdreno830MetalFirmware.h`.
- To build a bootable image, **you must supply your own official Apple iPadOS 27.2.1 (`24B156`) IPSW and vendor firmware extracted from your own Lenovo TB322FC tablet**. Every required input is verified by SHA-256 against [`manifests/firmware-hashes.json`](manifests/firmware-hashes.json) at build time.
- **On-device zero-extraction loaders:** WCN7861 Wi-Fi (`image/peach/*`), WCN7861 Bluetooth (`image/brh*`, `tmel_peach_20.elf`), and Hexagon ADSP firmware are read strictly **read-only** from the tablet's own UFS LUN 4 `modem_a` / `bluetooth_a` partitions at boot and verified against embedded SHA-256 digests.
- **Safety policy:** Always back up your stock `boot_a`, `vbmeta_a`, and GPT before experimenting, and test new builds via non-destructive `fastboot boot ram.img` (RAM boot) first.

---

## Hardware Bring-Up Status Matrix

| Subsystem | Hardware / IC | Status | Highlights & Verified Evidence |
| --- | --- | --- | --- |
| **Display & Backlight** | CSOT `1904×3040` 120 Hz LCD + AW99706 + Dual-DSI | ✅ Verified | Native **1:1 `1904×3040 @2x`** (`952×1520 pt`, QSEED4 bypassed, 32-bit `BGRA8` via `CA_FP16_MIN_HEADROOM`, 10-bit Display P3 fallback `fb-half=2`), zero-copy GPU DirectFlip scanout (`elden-direct-flip=2`), **optional QSEED4 `2D_4X4 + dir_en` (`0x4011`, `dw=0xd9`, `LM0==LM1` bit-exact split-pipe MISR CRC proven)**, **hardware SM8750 DPU Auto-AVR (`120 ↔ 60 Hz`, `vsync_dt=16665 µs`, `ur=0`, zero DCS, animation-safe 1.5 s touch quiet & steady-video gate)**, DPU12 VBlank IRQ, live AW99706 brightness with `CoreBrightness` `SyncDBV=false` wake fix + 20 ms COR fault settle (`3/3` lock/wake cycles preserve exact brightness, 0 `-1003` errors, `75,279` host checks), Dual-DSI sleep/wake (`0x28`/`0x10` ↔ `0x11`/`0x29`, `elden-dsi-sleep=2`) + Round 23 Display Level A power collapse & shared `mmcx.lvl` arbiter |
| **GPU & Graphics** | Qualcomm Adreno 830 (Gen8) | ✅ Verified | Global `supportsFamily:` **`Apple1`–`Apple5` & `Common1`–`Common3`** (plus individually wired Apple6–9/Metal3 features: BC1–7 compression, 32-bit MSAA, Dynamic Libraries, Visible Function Tables, `MTLRasterizationRateMap`, ArgumentBuffers Tier 2, `supportsSIMDGroup`, `web/webgpu-native` **PASS**) / Vulkan (Turnip) / OpenGL ES (GLIR) / MPSGraph; `EldenGpuSuiteV29` (`Root-516`): **137 PASS / 0 FAIL / 0 TIMEOUT** (`1024 MB` large-buffer, `4,672 MiB` post-spike, `bili-video-blur-fbo` 4×4 patch blur `221 vs 19`, `glsl-corpus-bili` **`329/329` linked / `329` native GLIR = `100%`, `0` GLVM fallback**), **0 memory watermarks** (`SpringBoard` `144–157 MB`), **Rounds 28–32I (`v32p-bundle` + L0 HW preemption + `0111`–`0112` `m60` rotated pass-run unlock)**: Turnip `TU_MUTABLE_UBWC` (`PixelFormatView`), 192/96 MiB `TUC` BO cache (`turnip-r32-tuc-cache-fixes.patch`), `0109`–`0112` rotated-read redirection (`end_touches` **-99.85%** `8,156 → 12–19`, `11,817–12,493` redirected reads, rotated copy-back texels **-2.33–2.65×** to exact `1.000×` screen/frame), `PrimeShaders` background quiescing (`2,651 ms → 0 ms`), **L0 2-ring HW preemption (`252/252`–`343/343 = 100%`, `drop0=0, to=0, faults=0`)** + zero-whitelist `>9 ms` EMA focal pacing + **`1050 MHz / bus=7` cool touch/heavy DCVS** -> **85.19%–85.49% 14-scenario** 120 Hz smoothness at native 1:1 `1904×3040` (`page-prev-2` **`97.7%`**, `notif-close` **`93.4%`**, `app-scroll-up` **`92.5%`**, `cc-open` **`88.9%`**, `notif-open` **`69.2%`**, `cc-close` **`65.4%`** `maxgap=16.7 ms`), IFPC (>92%) + full `GPU_CX` collapse (`elden-a830-pwr=11`, `screenOff=1, cxOn=0, wakeUs=36.9 ms, recoveries=0`), shared `m2v-sys` shader cache; deep Metal 3/3.2/4 gap audit in [`docs/METAL-GAP-AUDIT-24B156.md`](docs/METAL-GAP-AUDIT-24B156.md) |
| **Touchscreen** | Novatek NT36536 TDDI (SPI4 + GSI/SE-DMA) | ✅ Verified | Native `IOHIDEventService` multi-touch, SHA-256 firmware verification, **async `thread_call` TDDI wake (`-230 ms` off display-on latency)** with race-free suspend drain verified live (`Root-513`: display & backlight ready before background SE-DMA FW upload, `errors=0`, `storms=0`) |
| **Wi-Fi 7** | Qualcomm WCN7861 (`ath12k` / Peach PCIe) | ✅ Verified | SM8750P PCIe Gen3×2 + MHI + QRTR + 4K SMMU + `wpa_supplicant 2.12` + native CoreWiFi integration (`wifi=3`), auto-join & 3-bar status icon, read-only UFS LUN 4 `modem_a` firmware, Rounds 21–24C4b WMI STA PS + PCIe0 ASPM L1/L1SS + MHI M2 + mainline `ath12k` WoWLAN / `mac80211` PM / MHI `M3` suspend-resume (`ps_sync=1`, 5/5 M3 + 30/30 pings + 11/11 HTTP `/health` PASS, `INTID 172/240` PME/WAKE# guards) |
| **Audio Output & Input** | Dual Awinic AW88461 Smart PAs + WCD9395 Dual Analog Mics | ✅ Verified | Native CoreAudio `IOAudio2Device` (197/197 PAC vtable audited), AudioReach SPF + SoundWire2 v2.1, exact `+4800`-frame ZeroTimeStamp pacing, calibrated daytime curve (`-36..0 dB`, `elden-audio=3`), dual-mic AMIC1+AMIC4 capture (`24,000/24,000` live frames, `rerr=0`, `gain=12` / `+18 dB`, TX Macro 4 Hz HPF + SEC7/SWR_AMIC init, haptics-serialized boot probe `peakL=162..206 / meanL=24..36`, Round 22 idle TX/SoundWire suspend with on-demand resume, `audiomxd` natively maps both `id=1` out & `id=2` in, zero userspace patches) |
| **Sensors** | Hexagon ADSP/SSC FastRPC (6-axis IMU, ALS, Hall, Compass, Prox) | ✅ Verified | 6 native `IOHIDEventService` providers (Accel 100 Hz, Gyro 100 Hz, ALS, SmartCover Hall, `QMC6308` Compass 50 Hz, gated `mn78xxx` Prox; `elden-sns=2`), 219/219 PAC vtable audited, **0-crash `locationd` + CoreMotion** dynamic rate changes (100/200 Hz) |
| **Haptics** | Dual Awinic AW86937 X-Axis LRA (`0x5A` L / `0x5B` R) | ✅ P1 / 🟡 P2 | Dual-channel GENI I2C6 haptic engine live-verified (`+23.6..29.1 dB` SNR, 7.0 V cap, 2-step STOP); Phase 2 `kern.elden_haptics` sysctl + 12 semantic patterns & Apple `SystemSoundID` mapper (`drivers/haptics-p2/`) host ASan/UBSan + `arm64e` audited (`8 B __DATA_rw`) |
| **Video Decode & Encode** | Qualcomm Iris VPU35 (`vpu35_4v.mbn`) | ✅ Verified | Zero-copy H.264 & HEVC hardware decode (`iris=2`, **`-1,000 ms` fast teardown**: `HEVC 91.9 ms`, `H.264 383.9 ms`, `0` slow closes) AND hardware encode (`EldenIrisEncHfi` + `EldenVideoToolboxPV` `'encs'..'einv'`, `VBR_CFR` + bitrate-scaled `QP_PACKED`) **live-verified** (`Root-515`): 1080p H.264 **124.8 fps** roundtrip (`243.6 ms`, PSNR Y=59.4 dB), 1080p HEVC **141.2 fps** roundtrip (`230.7 ms`, PSNR Y=68.3 dB), 4K HEVC **33.0 fps**, bitrate/IDR control **2,446 → 9,626 kbps (`96.3%` target accuracy, 5/5 forced IDRs, 0 FW errors)** |
| **Storage & microSD** | UFS 4.0 LUN 0 + SDHC2 microSD + `com.apple.filesystems.lifs` | ✅ UFS / 🟡 SD | Live-verified read-only OS/SystemOS/AppOS + persistent APFS Data (`data-persist=2`, `data-fua=1`, **6 bounce buffers + 64 MiB `.vroot` cache + 6-worker parallel `cs_native4k_prepare`** cutting cold boot ~30 s to **`82.97–83.95 s`**, plus SM8750 UFS 4.0 Auto-Hibern8 + Round 26 **9/9 clock gating `off=0x1ff` / `on=0x1ff`**); `EldenSdBlockDevice` (190/190 PAC, 6/6 host tests) + stock `lifs` prelinked (live SD card test pending) |
| **Buttons, Battery & Power** | PMIC PON / Vol± / GLINK Battery / RTC Auto-Reanchor / Standby PM | ✅ Verified | Physical Power/Vol+/Vol- (`elden-btns=2`, 5 s 3-key fastboot combo), PMIC GLINK dual-cell battery telemetry (`batt=3`, instant `batt` CLI, opposite-sign zero-crossing deadband `gate=0`), **permanent RTC auto-reanchor** (`_PESetUTCTimeOfDay` weak hook verified across `Root-514 → Root-515` reboot), progressive thermal governor (`cpugov=3`: boot peak **`70.4–73.7 °C`**, `0 tier=2`, `0` SCMI errors), and Rounds 20–26D dual-track power optimization (`2.497 W` → **`0.248 W` / `47 mA @ 5.271 V`**, Oryon PSCI 1.1 `C4/CL5/SS3`, APSS RSC DRV-2 `SLEEP_TCS`/`WAKE_TCS`, ADSP SMP2P `sleepstate=0x1000`, stock iPadOS 27 `IOPMrootDomain` S2Idle + WoWLAN/MHI `M3`) |
| **Userland & Offline Boot** | AppSync + `EldenDisplayCompat` + `EldenBootV2` + XNU VFS Union-Root Unification + Stripped `RELEASE` + UEFI v2 | ✅ DEV / 🟡 REL | Dynamic per-CDHash user-app trust (`appsync`, `bindfs` narrowed to `SpringBoard.app` restoring all 56 stock `.lproj` dirs), **`EldenDisplayCompat.m` exact `UIScreen.nativeBounds`** (`1520×2432 @2x`, `120 Hz`), **zero-error boot hygiene** (`AppleImage4: slot[d1ma]=0`, `WebKit W+X=0`, `apfs_trim_to_prev_fsize=0`); security-hardened `unixnu-appinstd` (masked serial token, loopback `GET /local/token`, RELEASE loopback-only default); **XNU `MNT_UNION` `/` fsid/devid/vol-UUID unification (`elden-24b156-v32-union-root-fsid.patch`) + persistent Metal client shader cache**: **instant 32/32 first-frame Settings icons across cold boots (`Root-542..545`) with 100% stock unpatched `iconservicesagent`**; 3-tab `EldenBootV2` + UEFI v2 stuck-key resilience (`timeout = 2`, `"Reboot to Fastboot"`, `9/9` scenarios) + stripped `RELEASE` (`< 96 MiB` `boot_a`, `missing=0`) |
| **Bluetooth** | Qualcomm WCN7861 (GENI UART14 8 Mbps + H4/TLV + `bluetoothd`) | ✅ Verified | Phase 1 `stage=16` Peach 2.0 fixed + Phase 2 `com.apple.uart.sk.bluetooth` kernel bridge + Round 22 IBS UART sleep + `elden-bluetool` XPC shim + 20 verified 24B156 `bluetoothd` text-fixups (`drivers/bluetooth-p2/`) **live-verified** (`ELDEN-BT-P2: READY`, `kern.elden_bt_bootstrap` PASS, Control Center toggle + Settings Bluetooth + live macOS discovery/pairing) |
| **USB-C Host OTG (`xHCI`)** | SM8750P DWC3 + GPIO 29 Mux + `PTN3222DUK` + `AppleUSBXHCI` | 🟡 P1+P2 Audited | Phase 1 (`drivers/usbc-host/`, 9,822 ASan/UBSan assertions) + Phase 2 (`drivers/usbc-host-p2/`): native `EldenUsbXhciDevice : AppleUSBXHCI` (**323/323** PAC vtable slots audited), Type-C GLINK UCSI role/orientation arbiter, APPS SMMU CB3 1:1 DMA, `0001-usb-host-kernel-exports.patch` (`--fuzz=0`), isolated `RELEASE` prelink (`closure=54, missing=0, stubbed=5`, `+15 KiB` gzip delta), 449/449 ASan/UBSan assertions |
| **USB-C DisplayPort Alt-Mode** | SM8750P QMP v8 Combo PHY + MDSS DP0 + `FSA4480` | 🟡 Phase 1 Audited | Pure C11 QMP v8 Combo PHY + MDSS DP0 AUX/E-DDC EDID/CTA-861 parser + DP 1.4 CR/EQ link training + pure-integer MSA/TU (`drivers/dp-altmode/`, 7,131 ASan/UBSan assertions, `16 B __DATA_rw`, 0 ctors/FP) + zero-new-kext Phase 2 dual-`IOMobileFramebufferLegacy` / DPU `INTF_0` blueprint (`DP-24B156-ARCHITECTURE.md`) |
| **Cameras (Rear + Front)** | `WL2868C` + `CCI0/1` + `CSIPHY` v2.4.0 + `CSID-980`/`IFE` RDI + `S5KJNS`/`GC08A8` | ✅ Live RDI Frames | **Live-verified on silicon (`Root-513/514/515`, 3/3 boots):** SM8750 `CSIPHY3/4` v2.4.0 + `CSID-980` RDI IRQ map + `VFE-gen4` RDI DMA + resident APPS SMMU CB78 capturing real RAW10 frames from BOTH rear `S5KJNS` (`4080×3072`, `ok=1 frames=4 sof=4 eof=4 err=0 var=93..140`) and front `GC08A8` (`3264×2448`, `ok=1 frames=4 sof=4 eof=4 err=0 var=154807..166675`), `0` panics/SErrors; plus zero-patch `CMIOExtension` blueprint (`CAMERA-24B156-IOS-BRIDGE.md`) |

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
              └─▶ 4 KiB ARM64e XNU Kernel + Prelinked 24B156 MH_FILESET (54 stock kexts: USB-Host + lifs)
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
| [`xnu-patches/`](xnu-patches/) | Curated 120-patch `arm64e-console-series` + 2 stripped `release/` patches against XNU (unified diffs only; zero Apple source files) |
| [`drivers/`](drivers/) | Native kernel drivers: `adreno830`, `armcpu`, `audio`, `backlight-lcd`, `battery`, `bluetooth`, `bluetooth-p2`, `buttons`, `camera`, `camera-p2`, `dp-altmode`, `haptics`, `haptics-p2`, `iris-vpu`, `sdcard`, `sensors`, `touch`, `ufs`, `usb`, `usbc-host`, `usbc-host-p2`, `wifi` |
| [`gpu-metal/`](gpu-metal/) | `adreno-metal/` local deltas + 46 `metal2vulkan` patches `0065..0112`, `mesa-patches/` (42 Turnip Darwin patches), and `patches/0001-metal-client-persistent-cache-and-threads.patch` |
| [`uefi/`](uefi/) | `EldenPayloadDxe`, `EldenPayloadLoader`, `EldenRamDiskDxe`, `EldenUfsStage2`, UEFI `"Reboot to Fastboot"` & stuck-key resilience patches & text-only overlays |
| [`apps/`](apps/) | `EldenBoot` / `EldenBootV2` (3-tab native UIKit fastboot + haptics lab + hardware status utility), `EldenGpuSuiteV29` (Iris VPU35 HW encode & v29–v32 hardware tests), and `AppSync` (`unixnu-appinst`, `unixnu-appinstd`, loopback/security builders) |
| [`soc/sm8750/`](soc/sm8750/) & [`dts/`](dts/) | SM8750P SoC headers, RPMh/CmdDB/SMMU/GPU-power helpers, and TB322FC device trees |
| [`configs/`](configs/) | Sanitized `elden-ufs_ipados27_display_defconfig` and offline `unixnu.toml.release.example` (`timeout = 2`) |
| [`manifests/`](manifests/) | `firmware-hashes.json` — exact byte sizes & SHA-256 digests of every required Apple IPSW & TB322FC vendor firmware input |
| [`tools/`](tools/) | `extract-vendor-fw.py`, `gen-firmware-headers.py`, `ci-audit.py`, `build-release.sh`, `pack_elden_system_gpu.py`, and host control/capture utilities |
| [`docs/`](docs/) | `HARDWARE-MATRIX.md`, `BUILD-GUIDE.md`, `ARCHITECTURE.md`, `METAL-GAP-AUDIT-24B156.md`, and `ICONSERVICESAGENT-AUDIT-24B156.md` |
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

5. **Build and RAM-boot test:** Follow [`docs/BUILD-GUIDE.md`](docs/BUILD-GUIDE.md) and run `tools/build-release.sh --dry-run` (then full build), and always test via `fastboot boot ram.img` first.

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

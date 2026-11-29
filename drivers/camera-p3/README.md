# TB322FC Dual Camera Phase 3 (`camera-p3`)

Offline-verified Phase 3 camera stack for Lenovo Legion Y700 Gen 4 (`TB322FC` / `elden` / SM8750P) on iPadOS 27.2.1 (`24B156`), extending Phase 1 (`camera/`) and Phase 2 (`camera-p2/`) to full userspace `AVFoundation` / `CoreMediaIO` dual-camera streaming with Metal+NEON ISP and GT9764 rear VCM autofocus — with **zero Apple binary patching**.

## Architecture

```
Rear S5KJNS (4080x3072 GRBG, 90° CW) + GT9764 VCM (cci0_i2c0 @ 0x0c)
Front GC08A8 (3264x2448 RGGB, 270° CW)
        │  Phase 1/2: WL2868C (safe I2C10 lease 'CAM3') + RPMh + CAM_CC
        │             + APPS SMMU SID 0x1c00 + CCI0/1 + CSIPHY3/4 + CSID-980/VFE-gen4 RDI0
        ▼
[Kernel] EldenCameraService (IOService) + EldenCameraUserClient (IOUserClient)
        │  4-slot physically contiguous (256 B aligned) shared DMA ring
        │  Mapped strictly kIOMapReadOnly to userspace + OSAsyncReference64 Mach notify
        │  100% inert unless boot-arg / DT "elden-cam" >= 10
        ▼
[Userspace] /usr/libexec/EldenCamAssistant (LaunchDaemon, zero Apple patching)
        │  CMIOExtensionProvider -> 2 CMIOExtensionDevice (Rear + Front)
        │  Single-pass Metal Compute ISP (EldenIspKernels.metallib) w/ NEON CPU fallback:
        │    RAW10 unpack -> BLC (64) -> Malvar-He-Cutler 5x5 debayer ->
        │    Grey-World AWB -> sRGB OETF LUT -> 90°/270° CW rotation ->
        │    zero-copy IOSurface NV12 (420f) -> CMSampleBuffer
        │  Closed-loop damped exposure-first AE -> EldenCameraUserClient
        ▼
/usr/libexec/cameracaptured -> AVFoundation / FaceTime / Safari WebRTC / Camera apps
```

## Directory Layout

| Path | Purpose |
|---|---|
| `patches/S5KJNS-DARK-FRAME-AUDIT.md` | Full register & physics root-cause audit for Phase 2 S5KJNS dark frame (`y=0`, `min=59 max=75`), corroborated by empirical TB322FC silicon captures. |
| `patches/0001-s5kjns-exposure-gain-init-and-atomic-group-hold.patch` | Unified diff against `camera-p2/EldenCamModes.{h,c}`: raises S5KJNS init `0x0202` (`256` -> `3008` lines, `2.67 ms` -> `31.43 ms`) & `0x0204` (`32` -> `256`, `1.0x` -> `8.0x`, now explicitly written before `0x6226=0x0000`), adds atomic single-group-hold `elden_cam_mode_set_exposure_gain()` and diagnostic `elden_cam_mode_read_exposure_gain()`. |
| `vcm/EldenGt9764.{h,c}` | Pure freestanding C11 `giantec,gt9764` rear VCM AF driver (`cci0_i2c0 @ 0x0c`, WL2868C `LDO7 1.800 V` VDDIO + `LDO5 2.808 V` VDD, `AAC_MODE=0x40`, `AAC_TIMING=0x7c`, `7000 us` settle, `100 ms` AN971 cooldown, smooth soft-landing ramp to 0 before `PD=0x01` and reverse rail disable). |
| `vcm/tests/test_gt9764.c` | 5 host ASan/UBSan tests (encoding, power-on sequence, clamping/ramp/soft-landing, fault rollback, WL2868C+CCI0 integration). |
| `kernel/EldenCameraAbi.h` | Shared C11/C++17 fixed-layout ABI (`_Static_assert`-checked struct sizes, 12 `EldenCamUcSelector` values, 4-slot ring header & slot metadata, `ELDEN_CAM_MEM_RING_HEADER=0`, `ELDEN_CAM_MEM_SLOT_0..3=1..4`). |
| `kernel/EldenCamRing.{h,c}` | Pure freestanding C11 4-slot shared DMA ring state machine (`FREE -> QUEUED_HW -> READY_USER -> IN_USE_USER -> FREE`, slow-consumer oldest-`READY_USER` reclaim that never touches `IN_USE_USER`, strict bounds & double-requeue rejection). |
| `kernel/EldenCameraService.{h,cpp}` | XNU `IOService` subclass (`elden_camera_p3_init()`, `elden_camera_service_publish()`): owns Phase 1/2 hardware lifecycle, 4-slot DMA ring, capture worker thread, indoor S5KJNS init (`3008`/`256`), GT9764 AF, and clean per-client teardown. |
| `kernel/EldenCameraUserClient.{h,cpp}` | XNU `IOUserClient` subclass: entitlement/admin gate in `initWithTask()`, `static const IOExternalMethodDispatch sMethods[12]`, strictly `kIOMapReadOnly` shared mappings, balanced `OSAsyncReference64` Mach wake-port lifecycle (`kIOUserNotifyOptionCanDrop`), full teardown on `clientClose()`/`clientDied()`. |
| `kernel/tests/test_camera_ring.c` | 4 host ASan/UBSan tests (ABI/geometry validation, 1000-frame wraparound, slow-consumer reclaim/drop flags, malicious requeue/double-requeue/cancel/reset). |
| `assistant/EldenIsp.{h,c}` | ARM64 NEON + scalar reference ISP (`RAW10` unpack -> BLC -> Malvar-He-Cutler 5×5 debayer -> Grey-World AWB -> 1024-entry sRGB LUT -> 0/90/180/270° CW rotation -> BT.709/BT.601 full-range NV12 + damped exposure-first AE). |
| `assistant/EldenIspKernels.metal` | Single-pass Metal compute ISP (`20×20` padded threadgroup shared tile for `16×16` active pixels, `8×8` threads/group -> zero-copy `IOSurface` `r8Unorm` Y + `rg8Unorm` UV + threadgroup-reduced AWB/AE stats). |
| `assistant/EldenMetalIsp.{h,mm}` | Objective-C++ Metal + `IOSurface` `CVPixelBufferPool` ISP wrapper with automatic NEON CPU fallback. |
| `assistant/EldenCmioCompat.h` | Cross-platform macOS & `iPhoneOS27.2.sdk` compatibility declarations for `CMIOExtension*` (`CoreMediaIO.tbd`) and `IOKitLib` (`IOKit.tbd`). |
| `assistant/EldenCameraClient.{h,mm}` | Userspace IOKit client wrapping `EldenCameraService` / `EldenCameraUserClient` (RO ring map + `IONotificationPortCreate` async wakeup). |
| `assistant/EldenCamAssistant.mm` | `CMIOExtensionProvider` + `CMIOExtensionDevice` + `CMIOExtensionStream` LaunchDaemon for Rear (`1080×1920`, `3072×4080` @ 30 fps) & Front (`1224×1632`, `2448×3264` @ 30 fps), `SIGTERM` clean shutdown. |
| `assistant/plists/` | `com.apple.cmio.eldencamassistant.plist`, `EldenCamAssistant-Info.plist`, `EldenCamAssistant.entitlements` (modeled 1:1 on stock 24B156 `UVCAssistant`). |
| `assistant/tests/test_isp_host.mm` | 6 end-to-end host tests (NEON vs scalar parity, live Apple Silicon Metal GPU vs NEON parity on color bars & Macbeth, AWB convergence, dark/bright AE convergence, 0/90/180/270° rotation geometry, 1080p throughput benchmark). |
| `test_and_audit.py` | Self-contained 7-gate offline verifier (writes temp outputs only under `/tmp/elden-cam-p3-check/`). |

## Verified Offline Audit Results

Running `python3 <ELDEN_REPO>/drivers/camera-p3/test_and_audit.py` passes **7/7 gates** (exit 0):

1. **GT9764 VCM Host ASan/UBSan (`5/5 PASS`)**: 10-bit BE encoding, WL2868C+CCI0 power-on, clamping/ramp/soft-landing, fault rollback, integration.
2. **4-Slot DMA Ring & ABI Host ASan/UBSan (`4/4 PASS`)**: ABI layout asserts, 1000-frame wraparound, slow-consumer reclaim (never evicts `IN_USE_USER`), malicious requeue/double-requeue/cancel/reset rejection.
3. **S5KJNS Patch Apply & Unit Test (`PASS`)**: applies cleanly via `patch -p1` to a `/tmp` copy of `camera-p2/EldenCamModes.{h,c}`; verifies `exp=3008 (31.43 ms)`, `gain=256 (8.0x)`, `0x0204=0x0100` in init table, and atomic group-hold clamping.
4. **Metal Compute Shaders (`-Wall -Werror -O2`, `PASS`)**: compiled for macOS (`12,061 B`) and iOS (`12,045 B`), 0 warnings.
5. **Host End-to-End NEON + Live Apple Silicon Metal GPU ISP (`6/6 PASS` in ASan/UBSan and `-O2`)**:
   - NEON vs Scalar: **0 LSB max error** across all 4 Bayer phases & rotations.
   - Live Metal GPU vs NEON (`IOSurface` NV12):
     - Rear `S5KJNS` (`GRBG`, 90° CW): `MAE_Y=0.013` (max 1), `MAE_UV=0.391` (max 2), **`PSNR(Y=67.0, UV=52.2) dB`**, `meanY(cpu=150, gpu=150)`.
     - Front `GC08A8` (`RGGB`, 270° CW): `MAE_Y=0.170` (max 1), `MAE_UV=0.565` (max 1), **`PSNR(Y=55.8, UV=50.6) dB`**, `meanY(cpu=124, gpu=124)`.
   - Grey-World AWB: ColorBars `R=1.71x (exp 1.72x)`, `B=1.93x (exp 1.92x)`, neutral chroma error `22.50 -> 0.00`; Macbeth neutral patch #20 `19.50 -> 8.50`.
   - Closed-loop AE: Dark S5KJNS (`256/32`) `Y 5 -> 111` in 8 frames (`exp=3174, gain=283 [8.8x]`); Bright S5KJNS (`3008/256`) `Y 254 -> 124` in 8 frames (`exp=466, gain=32 [1.0x]`).
   - 1080p RAW10 -> 1080×1920 NV12 (`90° CW`, `-O2`): **Metal `1.33 ms/frame` (`750 fps`)**, **NEON `9.17 ms/frame` (`109 fps`)**.
6. **arm64e XNU 24B156 Kernel Cross-Compile & Mach-O Footprint/PAC/FP-SIMD Audit (`PASS`)**:
   - `-Oz -Wall -Wextra -Werror -mgeneral-regs-only`, 0 warnings, `0 __mod_init_func`, `0 FP/SIMD`:
     - `EldenGt9764.o`: `2,940 B __text`, `0 B __TEXT_ro`, `0 B __DATA_C`, `0 B __DATA_rw`
     - `EldenCamRing.o`: `2,148 B __text`, `0 B __TEXT_ro`, `0 B __DATA_C`, `0 B __DATA_rw`
     - `EldenCameraService.late.o`: `21,708 B __text`, `688 B __TEXT_ro`, `1,632 B __DATA_C`, `60 B __DATA_rw` (**168/168 PAC vtable slots**)
     - `EldenCameraUserClient.late.o`: `4,280 B __text`, `233 B __TEXT_ro`, `2,032 B __DATA_C`, `40 B __DATA_rw` (**186/186 PAC vtable slots**)
     - **Phase 3 Kernel Total:** `31,076 B __text`, `921 B __TEXT_ro`, `3,664 B __DATA_C`, `100 B __DATA_rw` (`96 B` net after weak `sm8750_gcc_vote_owner` merge).
7. **arm64e iPadOS 27.2 Userspace Binary & Plists (`PASS`)**:
   - All 3 plists `plutil -lint: OK`.
   - Linked `Mach-O 64-bit executable arm64e` (`147,696 B`) against `iPhoneOS27.2.sdk` (`CoreMediaIO`, `CoreMedia`, `CoreVideo`, `IOSurface`, `Metal`, `IOKit`, `Foundation`) with embedded `__TEXT,__info_plist`, 0 warnings.

## Main-Thread Integration Checklist

1. **Apply S5KJNS exposure/gain fix to `camera-p2/`:**
   - Apply `camera-p3/patches/0001-s5kjns-exposure-gain-init-and-atomic-group-hold.patch` inside `artifacts/24b156/camera-p2/` (`patch -p1`).
   - Update any hard-coded `0x0100`/`32` expectations in `camera-p2/tests/test_camera_p2.c` and re-run `camera-p2/test_and_audit.py`.
   - Optionally re-run a quick Phase 2 `elden-cam=4` rear capture to verify bright indoor RAW10 luma immediately (`min/max` well above pedestal `64`).
2. **Wire Phase 3 kernel objects into the 24B156 kernel builder:**
   - Compile `vcm/EldenGt9764.c`, `kernel/EldenCamRing.c`, `kernel/EldenCameraService.cpp`, and `kernel/EldenCameraUserClient.cpp` alongside Phase 1/2 camera objects (applying `llvm-objcopy --remove-section=__DATA,__mod_init_func --globalize-symbol=__GLOBAL__sub_I_EldenCameraService.cpp` and `--globalize-symbol=__GLOBAL__sub_I_EldenCameraUserClient.cpp`, matching the existing `EldenButtonsService`/`EldenAudioDevice` pattern).
   - Call `elden_camera_p3_init()` from the late boot hook (it is 100% inert unless `elden-cam >= 10`, leaving default/standby/Phase 1/Phase 2 unaffected).
3. **Install userspace LaunchDaemon & Metal library into iPadOS rootfs (zero Apple binary patching):**
   - Cross-compile `/usr/libexec/EldenCamAssistant` (`arm64e-apple-ios27.2`, embedding `assistant/plists/EldenCamAssistant-Info.plist` into `__TEXT,__info_plist`) and sign with `assistant/plists/EldenCamAssistant.entitlements` (plus platform-binary / ad-hoc signing per rootfs conventions).
   - Compile `assistant/EldenIspKernels.metal` with `xcrun -sdk iphoneos metal` + `metallib` -> install to `/usr/libexec/EldenIspKernels.metallib`.
   - Install `assistant/plists/com.apple.cmio.eldencamassistant.plist` to `/System/Library/LaunchDaemons/com.apple.cmio.eldencamassistant.plist` (`root:wheel`, `0644`).
4. **Live device bring-up verification (`elden-cam=10`):**
   - Boot with `elden-cam=10`; confirm `EldenCameraService` publishes in IORegistry (`ioreg -c EldenCameraService`).
   - Verify `cameracaptured` discovers `com.apple.cmio.eldencamassistant` via the `com.apple.cmio.registerassistantservice.system-extensions.matching` XPC event stream and launches `/usr/libexec/EldenCamAssistant`.
   - Stream Rear (`S5KJNS`) & Front (`GC08A8`) via `AVCaptureDeviceDiscoverySession` / Safari WebRTC / FaceTime; confirm AE/AWB convergence and GT9764 focus actuation (`4cc_eldf_glob_0000`).
   - Test `ELDEN_CAM_TRANSPORT=usb` vs default `bltn` if checking stock `Camera.app` vs third-party `AVCaptureDeviceTypeExternal` discovery.

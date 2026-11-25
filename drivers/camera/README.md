# TB322FC (`elden` / SM8750P) Dual Camera Subsystem — Phase 1 Driver

Pure hardware-abstracted C11 + XNU/IOKit Phase 1 bring-up & chip-ID verification driver for the Lenovo Legion Y700 Gen 4 (`TB322FC`) dual camera subsystem on iPadOS `24B156`.

## Verified Hardware Inventory (`sm8750-lenovo-elden.dts` & `sm8750.dtsi`)

| Component | Chip / Compatible | Bus / Base / Addr | GPIOs & Pin Mux | Clocks / GDSC | Power Rails (WL2868C @ `0x2f`) | Chip ID |
|---|---|---|---|---|---|---|
| **Camera PMIC** | **Willsemi WL2868C** (`willsemi,wl2868c`) | **I2C10** (`0x00888000`, QUP2 SE2, shared w/ AW99706 `@0x76` & bias `@0x3e`) @ **`0x2f`** | Reset: **GPIO 126** (`ACTIVE_LOW`, func 0) | GCC `0x52010` (`0x0f \| BIT(6)`), RCG `0x1e28c` | 7 LDOs (8 mV step); `0x0a..0x0d` sequencer regs cleared to `0`, `0x0e` = `BIT(7) SYS_EN \| BIT(0..6)` | reg `0x00` = **`0x82`** |
| **Rear Camera** | **Samsung S5KJNS** (`samsung,s5kjns`, 50 MP Tetrapixel, 4080×3072 RAW10 `SGRBG10` @ 30 fps) | **`cci0`** (`0x0ac7b000`, SPI **426**) Master 0 (`cci0_i2c0`, 400 kHz) @ **`0x56`** (7-bit) | SDA **GPIO 113** / SCL **GPIO 114** (func 1); MCLK3 **GPIO 92** (`cam_mclk`, func 1); Reset **GPIO 11** (`ACTIVE_LOW`, func 0) | `CAM_CC_TITAN_TOP_GDSC` (`0x1134c`), `CAM_CC_CCI_0_CLK` (37.5 MHz), `CAM_BIST_MCLK_CC_MCLK3_CLK` (`0x4054`/`0x406c`, **19.2 MHz**) | `DOVDD`: **LDO7** `1.800 V` (`0x25`)<br>`DVDD`: **LDO1** `1.128 V` (`0x4f`)<br>`AVDD`: **LDO4** `2.824 V` (`0xa5`) | reg `0x0000` (16-bit BE) = **`0x38ee`** |
| **Front Camera** | **GalaxyCore GC08A8** (`galaxycore,gc08a8`, 8 MP, 3264×2448 RAW10 `SRGGB10` @ 30 fps) | **`cci1`** (`0x0ac7c000`, SPI **427**) Master 0 (`cci1_i2c0`, 400 kHz) @ **`0x31`** (7-bit) | SDA **GPIO 117** / SCL **GPIO 118** (func 1); MCLK4 **GPIO 93** (`cam_aon_mclk4`, func 1); Reset **GPIO 7** (`ACTIVE_LOW`, func 0) | `CAM_CC_TITAN_TOP_GDSC` (`0x1134c`), `CAM_CC_CCI_1_CLK` (37.5 MHz), `CAM_BIST_MCLK_CC_MCLK4_CLK` (`0x4070`/`0x4088`, **19.2 MHz**) | `DOVDD`: **LDO7** `1.800 V` (`0x25`)<br>`DVDD`: **LDO2** `1.288 V` (`0x63`)<br>`AVDD`: **LDO3** `2.816 V` (`0xa4`) | reg `0x03f0` (16-bit BE) = **`0x08a8`** |
| **Rear VCM** *(Phase 2)* | **Giantec GT9764** (`giantec,gt9764`) | `cci0_i2c0` @ **`0x0c`** | — | — | `VDD`: **LDO5** `2.808 V` (`0xa3`); `VDDIO`: **LDO7** `1.800 V` (`0x25`) | — |

*(Note: SM8750 CCI physical bases are `0x0ac7b000` / `0x0ac7c000`, unlike legacy SM8450/SM8550 `0x0ac15000` / `0x0ac16000`. WL2868C LDO6 is unwired on TB322FC and blocked by `elden_wl2868c_apply_tb322fc_limits()`.)*

## WL2868C Voltage Encoding & TB322FC Safety Clamps

| Rail | Register | Hardware Range (8 mV step) | TB322FC Safe Envelope | DTS Nominal | Exact Code | Consumer |
|---|---:|---|---|---|---|---|
| **LDO1** | `0x03` | `0.496 V .. 1.504 V` (7-bit cap) | `1.056 V .. 1.200 V` | `1.128 V` | `79` (`0x4f`) | Rear S5KJNS `DVDD` |
| **LDO2** | `0x04` | `0.496 V .. 1.504 V` (7-bit cap) | `1.200 V .. 1.360 V` | `1.288 V` | `99` (`0x63`) | Front GC08A8 `DVDD` |
| **LDO3** | `0x05` | `1.504 V .. 3.544 V` (8-bit) | `2.704 V .. 2.904 V` | `2.816 V` | `164` (`0xa4`) | Front GC08A8 `AVDD` |
| **LDO4** | `0x06` | `1.504 V .. 3.544 V` (8-bit) | `2.704 V .. 2.904 V` | `2.824 V` | `165` (`0xa5`) | Rear S5KJNS `AVDD` |
| **LDO5** | `0x07` | `1.504 V .. 3.544 V` (8-bit) | `2.704 V .. 2.904 V` | `2.808 V` | `163` (`0xa3`) | Rear GT9764 VCM `VDD` |
| **LDO6** | `0x08` | `1.504 V .. 3.544 V` (8-bit) | **Disabled** (unwired) | — | — | Unused |
| **LDO7** | `0x09` | `1.504 V .. 3.544 V` (8-bit) | `1.704 V .. 1.896 V` | `1.800 V` | `37` (`0x25`) | Shared `DOVDD` / `VDDIO` (refcounted) |

## Files

- `EldenWl2868c.h` / `EldenWl2868c.c` — WL2868C PMIC driver (ID `0x82`, sequencer clear, whole-register `0x0e` control, strict safe voltage clamps rounded down to 8 mV, per-LDO refcounting, clean all-off shutdown).
- `EldenCamCci.h` / `EldenCamCci.c` — SM8750 CCI hardware I2C master driver (reset, 400 kHz timing at 37.5 MHz & 19.2 MHz, queue command builder `SET_PARAM`/`WAIT`/`WRITE`/`READ`/`REPORT`, 16-bit reg R/W, exact `READ_BUF_LEVEL` / first-word 3-byte FIFO unpack, halt+reset recovery).
- `EldenCamSensor.h` / `EldenCamSensor.c` — S5KJNS rear & GC08A8 front power-up sequencing, chip-ID readback/verification, reverse-order power-down, and atomic mid-sequence rollback.
- `EldenCamProbe.h` / `EldenCamProbe.cpp` — XNU/IOKit Phase 1 probe:
  - **100% inert by default** unless `/chosen` or boot-arg `elden-cam >= 1` (`1` = WL2868C ID check only; `2` = full power-up + CCI0/1 + S5KJNS + GC08A8 chip-ID probe + clean power-down).
  - **Safe I2C10 sharing** with AW99706 display backlight: never resets/re-inits `I2C10`, checks GENI hardware idleness before every lease, saves/restores all 11 GENI registers, serializes GCC `0x52010` via shared weak `sm8750_gcc_vote_owner` (`'CAM0'`) + `IOLock`, and never clears Wrap2 common bits while any sibling is voted.
  - Heap-allocated runtime state via `IOMallocZeroData` (`__DATA_rw <= 64 B`), 0 static constructors, 0 FP/SIMD instructions (`-mgeneral-regs-only`).
- `tests/test_camera.c` & `test_and_audit.py` — Host ASan/UBSan test suite and 24B156 arm64e cross-compile / Mach-O footprint auditor.

## 24B156 Phase 2 Roadmap (`CoreMediaIO` / `AVFoundation`)

Rather than emulating Apple's closed-source `AppleH16CamIn` / RTKit ISP mailbox (`H16ISP.mediacapture`, 14,131 symbols), Phase 2 builds cleanly on `24B156`'s native `CMIOExtension` pipeline (already proven in `cameracaptured` / `CMCapture.framework` where `_FigCaptureClientIsAllowedToAccessExternalCameras` unconditionally returns `1`):

1. **Kernel Raw Capture (`EldenCamera24B156`)**: Extend Phase 1 (`WL2868C` + `CCI0/1` + `S5KJNS`/`GC08A8`) with SM8750 `CSIPHY3/4` (103-entry `2_4_0` table), `CSID-980` (IRQ + RUP/AUP trigger), and `VFE-gen4 RDI0` DMA (SMMU SID `0x1c00`, zero closed-source CamX firmware) into shared `IOMemoryDescriptor` ring buffers exposed over `IOUserClient`.
2. **Userspace Metal ISP + LaunchDaemon `CMIOExtensionProvider`**: A LaunchDaemon subscribing to `com.apple.cmio.registerassistantservice.system-extensions.matching` (same model as stock `/usr/libexec/UVCAssistant`) consumes raw 10-bit packed Bayer frames (`pRAA`/`pgAA`), runs Metal compute debayer + black-level 64 + AWB/AE/gamma + 90°/270° rotation into zero-copy NV12 (`420f`) `IOSurface`-backed `CMSampleBuffer`s, and publishes Rear & Front `CMIOExtensionDevice`s directly to FaceTime, Safari/WebRTC, and `AVFoundation` apps.

## Verification

```bash
python3 <ELDEN_REPO>/drivers/camera/test_and_audit.py
```

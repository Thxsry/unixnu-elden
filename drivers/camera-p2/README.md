# TB322FC (`elden` / SM8750P) Dual Camera Subsystem — Phase 2

Freestanding C11 + XNU/IOKit Phase 2 camera capture stack (verified sensor streaming tables, SM8750 MIPI CSIPHY v2.4.0, CAMSS CSID-980 + VFE-gen4 IFE RDI ping-pong DMA, and zero-FP/SIMD integer MIPI RAW10 → NV12 pipeline) plus iPadOS `24B156` `CoreMediaIO` / `CMIOExtension` integration audit.

## Files

- `EldenCamModes.h` / `EldenCamModes.c` — Verified streaming register tables and CCI control helpers for Rear Samsung `S5KJNS` (`4080×3072` silicon-verified + `1920×1080` derived preview, `SGRBG10` @ 30 fps, 672 MHz) and Front GalaxyCore `GC08A8` (`3264×2448` silicon-verified + `1632×1224` derived preview, `SRGGB10` @ 30 fps, 336 MHz).
- `EldenCamCsiphy.h` / `EldenCamCsiphy.c` — SM8750 MIPI D-PHY `CSIPHY` v2.4.0 driver (`CSIPHY3` `0x0adaf000` rear, `CSIPHY4` `0x0adb1000` front, 103-entry 2-phase table + 3-phase fallback, pure-integer settle-count calculation, common status `0x1138`, IRQ clear, clean power-down).
- `EldenCamIfeRdi.h` / `EldenCamIfeRdi.c` — SM8750 `CSID-980` + `VFE-gen4` IFE RDI DMA engine (Full `WM 23` & Lite `WM 0`, `CSI2_DT_RAW10 = 0x2b`, 16 B stride / 256 B DMA alignment, timestamp-ordered SOF/EOF/BUF_DONE handling, underrun AUP shadow-slot recycling, overflow/epoch recovery, and 3-slot 4 KiB strict-SMMU-isolated DMA pool with zero `vm_page_find_contiguous` allocations) + pure integer MIPI RAW10 pack/unpack, Bayer variance statistics, and 2×2 bilinear Bayer → BT.601/BT.709 `NV12` converter (`elden_cam_raw10_to_nv12`).
- `EldenCamP2Probe.h` / `EldenCamP2Probe.cpp` — Inert-by-default XNU/IOKit Phase 2 probe (`elden-cam >= 3`: 3-slot 4 KiB strict-SMMU-isolated RDI0 pool at `0x10000000`/`0x12000000`/`0x14000000` with 17 MiB unmapped guard holes, bounded RDI capture + Bayer variance & NV12 crop check + strict reverse teardown; 0 static ctors, 0 FP/SIMD, `__DATA_rw <= 256 B`).
- `CAMERA-24B156-IOS-BRIDGE.md` — Binary, plist, entitlement, TBD, and donor kernelcache audit of iPadOS `24B156` camera integration (`cameracaptured`, `CoreMediaIO` `CMIOExtension`, `UVCAssistant` blueprint, `AppleH16CamIn`).
- `tests/test_camera_p2.c` & `test_and_audit.py` — Host ASan/UBSan test suite and `arm64e` XNU 24B156 cross-compile / Mach-O footprint auditor.

## Verification

```bash
python3 drivers/camera-p2/test_and_audit.py
```

Latest verified `arm64e` XNU `24B156` (`-Oz -Wall -Wextra -Werror -mgeneral-regs-only`) footprint:

| Object | `__text` | `__TEXT_ro` | `__DATA_C` | `__DATA_rw` | ctors | FP/SIMD |
|---|---:|---:|---:|---:|---:|---:|
| `EldenCamModes.o` | 1,712 B | 3,256 B | 864 B | 0 B | 0 | 0 |
| `EldenCamCsiphy.o` | 2,184 B | 666 B | 0 B | 0 B | 0 | 0 |
| `EldenCamIfeRdi.o` | 9,060 B | 16 B | 0 B | 0 B | 0 | 0 |
| `EldenCamP2Probe.o` | 9,076 B | 700 B | 0 B | 20 B | 0 | 0 |
| **Phase 2 Total** | **22,032 B** | **4,638 B** | **864 B** | **20 B** *(16 B net)* | **0** | **0** |

Host tests: **5/5 passed** (ASan + UBSan clean).

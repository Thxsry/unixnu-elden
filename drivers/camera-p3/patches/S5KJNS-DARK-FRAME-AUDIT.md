# Rear Samsung `S5KJNS` Dark-Frame Audit (`y=0`, `min=59`, `max=75`)

## 1. Observed Phase 2 Symptom

During TB322FC (`elden` / SM8750P) Phase 2 RDI0 bring-up (`EldenCamP2Probe.cpp`, 4-frame capture without a running AE loop):
- **Front `GC08A8` (`3264×2448`, `SRGGB10`):** immediately produced valid illuminated indoor frames (`y > 0`, healthy Bayer dynamic range).
- **Rear `S5KJNS` (`4080×3072`, `SGRBG10`):** streamed 4 clean frames with zero CSI/CSID/VFE/SMMU errors, but raw 10-bit pixel statistics clustered tightly around the 10-bit black pedestal: **`min = 59`, `max = 75`, `nv12_center_y = 0`**.

---

## 2. Root-Cause Analysis (Register-Level & Physics Verification)

### 2.1 Pedestal Confirmation (`64 DN` @ 10-bit)
Measurements on TB322FC silicon (`refs-tb322fc/.../reports/camera-ae-helper-20261017.md §14`, `exposure=2, gain=32`) prove that the S5KJNS 10-bit optical black pedestal is **exact `64 DN`** (`4096` in 16-bit left-aligned representation; mode = `64`, median = `64`).
- The observed range **`[59..75]`** is centered at `~64..67 DN` (`64 ± 5..11 DN` dark/read noise + minimal photon signal).
- In `elden_cam_raw10_to_nv12()`, subtracting `black_level_10b = 64` leaves `0..11 DN`, which after `>> 2` (10-bit → 8-bit) and BT.601 luma weighting collapses to **`Y = 0..2`** (`nv12_center_y = 0`).

### 2.2 Severe Cold-Start Under-Exposure in `camera-p2/EldenCamModes.h` & `EldenCamModes.c`

Comparing the exact initialized exposure/gain registers of Front `GC08A8` vs Rear `S5KJNS`:

| Parameter | Front `GC08A8` (`3264×2448`) | Rear `S5KJNS` (`4080×3072`) — **Current** | Rear `S5KJNS` — **Patched** |
|---|---:|---:|---:|
| `HTS` (`0x0342`) | `3652` | `5840` (`0x16d0`) | `5840` (`0x16d0`) |
| `VTS` (`0x0340`) | `2548` (`0x09f4`) | `3184` (`0x0c70`) | `3184` (`0x0c70`) |
| `PCLK` | `281.600 MHz` | `558.933 MHz` | `558.933 MHz` |
| Line time (`HTS / PCLK`) | `12.969 µs` | `10.448 µs` | `10.448 µs` |
| Frame period (`VTS × t_line`) | `33.04 ms` (30.3 fps) | `33.27 ms` (30.1 fps) | `33.27 ms` (30.1 fps) |
| Init `0x0202` (`COARSE_INTEGRATION_TIME`) | `0x0904` = **`2308` lines** (`29.93 ms`, **90.6% VTS**) | `0x0100` = **`256` lines** (**`2.67 ms`**, **8.0% VTS**) | `0x0bc0` = **`3008` lines** (**`31.43 ms`**, **94.5% VTS**) |
| Init `0x0204` (`ANALOG_GAIN_CODE_GLOBAL`) | `0x0400` = `1024` (`1.0×`, step `1/1024`) | Omitted in mode table; `32` (`1.0×`, step `1/32`) | `0x0100` = **`256` (`8.0×`)** in mode table + default |
| Effective Cold-Start Exposure Product (`t_int × gain`) | `29.93 ms × 1.0 = 29.93 ms` | **`2.67 ms × 1.0 = 2.67 ms`** (**11.2× darker** + smaller `0.64 µm` photodiode!) | **`31.43 ms × 8.0 = 251.4 ms`** (**94× brighter** than current!) |

### 2.3 Empirical Silicon Corroboration (`refs-tb322fc`)
Three independent hardware captures on TB322FC (`TB322FC-unit`) confirm this exact behavior:
1. `camera-vk127-20261017.md §6`: With `test_pattern=0` and default `exposure=372, gain=32 (1×)` (already `1.45×` longer than our `256` lines!), S5KJNS produced **black frames (`mean = 0.0`, `max = 28`)**. Raising to `exposure=3100, gain=1500` immediately produced crisp indoor imagery (`mean = 61/69/51`, `max = 230`) at 30 fps.
2. `libcamera-ae-totalfix-20261018/README.md`: In a brightly lit indoor room, converged AE for TB322FC `S5KJNS` settled at **`exposure = 3174` (max for 30 fps), `gain = 28×` (raw code `896`)**, producing `mean = 115.2` (RGB `101/108/112`).
3. `camera-vk127-20261017.md §6`: With `test_pattern=2` (Color Bars, reg `0x0601 = 2`), S5KJNS immediately outputs `mean = 123.6, max = 248`, independently validating the entire MIPI/CSIPHY/CSID/VFE/RDI digital datapath even when the tablet lies face-down on a bench.

### 2.4 Secondary Register-Programming Findings in `EldenCamModes.c`
1. **Mode table `kS5kjns4080x3072Regs` writes `{ 0x0202, 0x0100 }` inside the `0x6226 = 1 .. 0x6226 = 0` shadow-commit block, and never writes `0x0204` (`ANALOG_GAIN_CODE_GLOBAL`)**:
   - On Samsung S5K Tetrapixel sensors (S5KJN1/S5KJNS), `0x6226 = 0x0001` suspends internal MCU shadow latching during bulk mode table loading, and `0x6226 = 0x0000` commits the initial frame-0 operating point.
   - Writing `{ 0x0202, 0x0bc0 }` (`3008` lines) and `{ 0x0204, 0x0100 }` (`256` = `8.0×`) **inside** `kS5kjns4080x3072Regs` (before `{ 0x6226, 0x0000 }`) guarantees Frame 0 immediately starts at `31.43 ms @ 8.0×` even before the first post-stream VSYNC latches `0x0104` grouped-parameter updates (S5K sensors have an N+1/N+2 frame pipeline latency on `0x0104` runtime updates).
2. **Non-atomic exposure + gain updates (`write_grouped_u16` called twice)**:
   - `elden_cam_mode_apply()` and runtime AE callers previously issued two separate `0x0104` group-hold cycles (`set_exposure` then `set_analog_gain`). During live 30 fps streaming, a VSYNC arriving between the two CCI transactions causes exposure and gain to take effect on **different frames** (N+1 vs N+2), producing 1-frame brightness flashes during AE ramps.
   - The patch adds **`elden_cam_mode_set_exposure_gain()`** which updates `0x0202..0x0203` (`COARSE_INTEGRATION_TIME`), `0x0204..0x0205` (`ANALOG_GAIN_CODE_GLOBAL`), and optionally `0x0340..0x0341` (`VTS`) within a **single** `0x0104 = 1 ... 0x0104 = 0` atomic group-hold window (always releasing `0x0104 = 0` on error).
3. **Diagnostic readback helper**:
   - Adds `elden_cam_mode_read_exposure_gain()` to read back live `0x0202` and `0x0204` over CCI for unambiguous verification in bring-up logs.

---

## 3. Concrete Patch Summary

See [0001-s5kjns-exposure-gain-init-and-atomic-group-hold.patch](0001-s5kjns-exposure-gain-init-and-atomic-group-hold.patch):
- Raises `ELDEN_S5KJNS_EXPOSURE_DEFAULT` from `0x0100u` (`256` lines = `2.67 ms`) → **`0x0bc0u` (`3008` lines = `31.43 ms`)** (safely `< VTS - 10 = 3174`, preserving full 30.06 fps!).
- Raises `ELDEN_S5KJNS_GAIN_DEFAULT` from `32u` (`1.0×`) → **`256u` (`8.0×`)** (safely within linear `[32..2048]` = `[1.0×..64.0×]`, giving `94×` higher cold-start signal for indoor bench probes while leaving `8×` headroom up to `64×` for low light and instant downward step to `1×` in daylight via Phase 3 AE).
- Updates `kS5kjns4080x3072Regs` (`0x0202 = 0x0bc0`, adds `0x0204 = 0x0100` before `0x6226 = 0x0000`) so Frame 0 immediately captures with the new operating point.
- Adds atomic `elden_cam_mode_set_exposure_gain()` and diagnostic `elden_cam_mode_read_exposure_gain()` (used directly by Phase 3 `EldenCameraService` AE feedback).
- Keeps `GC08A8` untouched (`2308` lines = `29.93 ms`, `1024` = `1.0×` already silicon-verified bright).

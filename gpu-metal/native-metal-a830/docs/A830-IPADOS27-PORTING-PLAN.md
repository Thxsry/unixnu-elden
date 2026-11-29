# NativeMetal Porting Plan: Adreno 740 / macOS → Adreno 830 (`0x44050000`) / iPadOS 27.2.1 (`24B156`, `arm64e`)

**Branch:** `feat/a830-ipados27` (branched from `origin/feat/a740-bringup` @ `ed1ac63`)  
**Target Hardware:** Elden / Qualcomm SM8750, **Adreno 830** (`chip_id = 0x44050000`, KGSL alias `0x44050001`, Gen8 `a8xx_gen1`, 12 MiB GMEM, 6 CCUs, 3 slices, UBWC 5.0, `1904×3040` panel)  
**Target OS:** **iPadOS 27.2.1 (`24B156`)** on UniXNU (`arm64e-apple-ios27.0` with PAC + 4 KiB ad-hoc codesigning)  
**Core Invariant:** Zero `metal2vulkan`, zero Vulkan/Turnip runtime, zero `libLLVM` in any runtime crate or bundle.

---

## 1. Upstream `UniXNU/NativeMetal` Audit Snapshot (`ed1ac63`)

### 1.1 Branches & Repository State
- **`feat/a740-bringup` (default, HEAD `ed1ac63`, pushed 2026-11-27):** Active mainline targeting Xiaomi Pad 6S Pro (`sheng`, SM8550, Adreno 740 `0x43050a01`, `3048×2032 @ 120 Hz`, macOS 27.3).
- **`main` (`77b135c184`):** Legacy early snapshot (far behind `feat/a740-bringup`).
- **`gpu-debug-harness` (`e4f9257cdf`):** Early harness branch.

### 1.2 Architecture & LOC Breakdown (`~70.7k` LOC)
| Component | Path | LOC | Role & Maturity on A740 macOS |
|---|---|---:|---|
| Frozen Schemas | `schema/` | ~1.5k | 4 JSON schemas, 34 zero-padding structs, C11 + Rust verified |
| AIR → NIR → IR3 Compiler | `cpp/air-to-nir/` | 13,560 | `air-to-nir-v9` + Mesa `85fda3b36405` IR3 + stitching graph + atomic v3 disk cache; 8-bit/align-1 SSBO lowering; 32-bit VS/flat-FS IO safety |
| PM4 Emitter | `cpp/pm4-a740/` | 11,952 | Sysmem 3D, GMEM binning/resolve/fusion, UBWC 4.0, MSAA 4×, MRT8, indirect draws, prim restart, bindless descriptors, pinned Mesa XML headers |
| Execution Planner | `rust/metal-plan/` | 12,531 | Platform-agnostic `O(1)` `HazardTracker`, aliasing domains, GMEM/UBWC gate, fence/residency/lease lifecycle |
| XNU KMD Backend | `rust/backend-xnu-adreno/` | 3,281 | `NativeAdrenoABI` v2 (`AGXAccelerator` `0x4147` tunnel + `0xC0DE` mailbox reject), coalescing IOVA allocator, bounded 24-BO/8 MiB IB pool, `NativeGOPWire` v1 |
| Coarse FFI Staticlib | `rust/native-metal-v2-ffi/` | 8,779 | `catch_unwind`-guarded C ABI, 4 GiB resident budget, 1 MiB IB segments, import-ro coherent IOSurface roots |
| ObjC++ Metal Bundle | `objc/NativeAdrenoMetalV2/` | 19,942 | macOS 27.3 `MTL*SPI`, `IOGPUMetalDevice` discovery shell + dynamic `_MTLDevice`, 32B-aligned IOSurface 64B shadow BOs, `RustPacBoundary.c` |
| Host Harness & Linux Runner | `rust/harness-host/`, `rust/backend-linux-msm/`, `rust/runner-tablet/` | ~5k | Live `drm/msm` silicon regression (`smoke-3d`, `smoke-frame2` cases 1..14) + offline `cffdump` verification |

### 1.3 Open Upstream PRs (#1–#9) — Relevance to Elden A830 / iPadOS 27
All 9 open PRs target `feat/a740-bringup` and address real WindowServer / CoreAnimation / WebKit / RenderBox / IconRendering bugs:

| PR | Title | Elden A830 / iPadOS 27 Verdict |
|---|---|---|
| **#1** | `fix(pm4,plan): disable 8-bpp single-plane UBWC on Adreno 740` | **Must evaluate per-chip** (`has_8bpp_ubwc` is `false` on A740; verify on A830 `a8xx_gen1` before enabling 8-bpp UBWC) |
| **#2** | `fix(objc): advertise framebuffer read and programmable blending` | **Must adopt (P0)** — CoreAnimation / RenderBox / Liquid Glass rely on `isFramebufferReadSupported` & `supportsProgrammableBlending` |
| **#3** | `fix(objc): accept unaligned pointers and lengths in newBufferWithBytesNoCopy` | **Must adopt (P0)** — `iconservicesagent` / IconRendering passes non-page-aligned buffers |
| **#4** | `fix(objc): fill unaligned constant-buffer staging at commit, not at encode` | **Must adopt (P0)** — UI batchers mutate shared buffers after encode before `-commit` |
| **#5** | `fix(objc): honour per-binding sampler LOD clamps and bias` | **Must adopt (P1)** — correctness for dynamic sampler LOD overrides |
| **#6** | `feat(objc): support sub-rect copies between tiled/UBWC textures` | **Must adopt (P0)** — glyph/image atlas updates and canvas blits fail entire CB without it |
| **#7** | `fix(objc): accept render pipelines with colour attachments and no fragment function` | **Must adopt (P0)** — RenderBox stencil-then-cover paths require fragmentless color pipelines |
| **#8** | `fix(objc): signal encoded events when a command buffer fails` | **Must adopt (P0)** — prevents WebKit / backboardd `MTLSharedEvent` deadlocks after CB errors |
| **#9** | `feat(objc): implement Metal 3 dynamic vertex attribute stride` | **Must adopt (P1)** — Metal 3 correctness (`MTLBufferLayoutStrideDynamic`) |

---

## 2. KMD & Scanout ABI Audit (`NativeMetal` vs Elden A830 KMD)

### 2.1 `NativeAdrenoABI.h` v2 Compatibility: **100% Bit-Exact Superset!**
Comparing `rust/backend-xnu-adreno/src/abi.rs` directly against Elden's `a830-perf-v27/src/NativeAdrenoABI.h`:

- **Methods 1–18 (`Query`..`Note`):** **100% identical** method IDs, struct layouts, compile-time `static_assert` sizes, and flag bits (`HOST_IMPORT=1`, `OWNED_COHERENT=2`, `MEMORY_PRESSURE=4`, `CLIENT_IOVA=1`, `CACHED_COHERENT=2`).
- **Elden KMD Superset Methods 19–25 (Kernel-backed Cross-Process Timeline Sync):**
  - `19: NativeAdrenoMethodSyncCreate` (`16 B` req -> `8 B` handle)
  - `20: NativeAdrenoMethodSyncDestroy` (`8 B`)
  - `21: NativeAdrenoMethodSyncExport` (exports `IKOT_IOKIT_IDENT` Mach port name `8 B` — enables real cross-process `MTLSharedEvent`!)
  - `22: NativeAdrenoMethodSyncImport`
  - `23: NativeAdrenoMethodSyncWait` (`272 B` req -> `136 B` reply, supports `WAIT_ANY` & `WAIT_AVAILABLE`)
  - `24: NativeAdrenoMethodSyncSignal`
  - `25: NativeAdrenoMethodSubmitSync` (`3368 B` — atomic GPU submit + timeline signal!)
- **Live `NativeAdrenoAbiDeviceInfo` Comparison:**

| Field | Adreno 740 (`sheng`, macOS) | Adreno 830 (`elden`, iPadOS 27.2.1) |
|---|---|---|
| `chip_id` | `0x43050a01` | **`0x44050000`** (KGSL alias `0x44050001`) |
| `gmem_bytes` | `3,145,728` (3 MiB, `0x0030_0000`) | **`12,582,912` (12 MiB, `0x00C0_0000`)** |
| `gmem_base` | `0x0000_0000_0100_0000` (16 MiB) | **`0x0000_0000_0400_0000` (64 MiB aligned!)** |
| `uche_trap_base` | `0x0001_ffff_ffff_f000` | `0x0001_ffff_ffff_f000` (identical) |
| `va_start` / `va_size` | `0x1_0000_0000` / `0xffff_0000_0000` | Board-reported (`A830_GPU_VA_CLIENT_BASE = 0x2000_0000`, 2G/4G/16G aperture; always read dynamically from `dev_info`) |
| `ubwc_version` | `4` (UBWC 4.0) | **`5` (UBWC 5.0)** |
| `highest_bank_bit` | `16` | `16` |
| `ubwc_swizzle` | `6` (L2 + L3) | `6` (L2 + L3) |
| `macrotile_mode` | `1` (8-channel) | `1` (8-channel) |
| `num_ccu` / `num_slices` | `4` / `1` | **`6` / `3`** |
| `tile_align_w` / `h` | `96` / `32` | `96` / `32` |
| `tile_max_w` / `h` | `2016` / `2032` | **`16416` / `16384`** |
| Owned BO coherency | `OWNED_COHERENT` + `CACHED_COHERENT` | `OWNED_COHERENT` + `CACHED_COHERENT` (verified via `elden-a830-metal=232` S8 V9b/V9c!) |

### 2.2 Scanout ABI Delta (`NativeGOPWire.h` v1 → `NativeGOPFlipWire.h` v2)
- `NativeMetal` currently only binds `NativeGOPWire.h` v1 (methods `0..3`, hardcoded `3048×2032` `sheng`).
- Elden `24B156` (`1904×3040` portrait panel, `elden-direct-flip=2`, `elden-flip=1`) uses `NativeGOPFlipWire.h` v2:
  - Methods `4..8`: `NGP_METHOD_FLIP_MODE (4)`, `WAIT_FLIP (5)`, `COMPLETE_FLIP (6)`, `WAIT_ORDERED_FLIP (7)`, `QUEUED_FLIP (8)`
  - 3-slot ordered flip (`NGP_FLIP_MAX_SLOTS = 3`, `NGP_FLIP_MEMORY_BASE = 0x5344`) + optional `NGPFlipTimedComplete` (80 B) / `NGPFlipGpuTimingComplete` (120 B).

---

## 3. Deep 3-Layer Technical Gap Analysis

### Layer 1: AIR → NIR → IR3 Compiler (`cpp/air-to-nir/` + Mesa Pin)
**Headline Finding: ZERO Mesa version bump required!**
- `NativeMetal`'s `manifests/mesa_pin.json` pins **`85fda3b36405bcaea8bffc64aa4f2651dc90770d`** — the **exact same Mesa commit** already proven on Elden A830 silicon (`pubfast-userspace/.cache/mesa-work`).
- Mesa `85fda3b36405`'s `libfreedreno_ir3.a` already includes `CHIP.A8XX`, `a8xx_base`, `a8xx_gen1`, `Adreno (TM) 830` (`0xffff44050000` / `0x44050001`), `has_salu_int_narrowing_quirk = True`, and `ir3_legalize.c` `OPC_SHPE` `(sy)` sync for `gen >= 8`.

**Exact Layer 1 Deltas to Implement (Phase 1):**
1. **Chip ID & Gen8 Acceptance (`cpp/air-to-nir/src/air_to_nir_cabi.cpp:70,79`):**
   - Accept `NM_AIR_CHIP_ADRENO_830 (0x44050000)` and `NM_AIR_CHIP_ADRENO_830_KGSL (0x44050001)` alongside `0x43050a01`; allow `fd_dev_gen(&ctx->dev_id) == 7 || 8`.
   - Confirm `fd_dev_info_raw()` matches `0x44050000` cleanly via Mesa's `0xffff44050000` wildcard entry (add unit test!).
2. **Apply Elden's 3 Proven Mesa `ir3`/common Patches to Static Compiler Libs:**
   - `QCTDD10982019_double_pvtmem_size = True` on `a8xx_gen1` (A830 HW computes per-wave pvtmem addresses as wave128 -> MUST double per-wave pvtmem size in `ir3_pipeline.cpp` / `pm4-a830`!).
   - `ir3_array_to_ssa.c` chained removed-PHI lookup fix (`turnip-r35b-a830-errata-and-fixes.patch`).
   - `ir3_nir_opt_preamble.c` `load_global` / `load_global_ir3` preamble promotion (`turnip-r32k-a830-ir3-and-fp16.patch`).
3. **Critical A830 Shader Properties (`a7xx_gen3` + `a8xx_base` + `a8xx_gen1`):**
   - **`load_shader_consts_via_preamble = True`** & **`load_inline_uniforms_via_preamble_ldgk = True`**: Unlike A740 (`false`), A830 embeds shader immediates inside `v->bin` at `constant_data_offset` (`constant_data_size`) and loads them in the preamble instead of `CP_LOAD_STATE6`. `ir3_pipeline.cpp:625` already gates `imm_words` dynamically on `!load_shader_consts_via_preamble` and exports `constant_data_offset`/`constant_data_size`; verify shader BO upload includes trailing constant data!
   - **`supports_double_threadsize = False`, `has_dual_wave_dispatch = True`, `reg_size_vec4 = 96`**: A830 never uses `THREAD128` (`DOUBLE_THREADSIZE`); verify `sh_opts` and `SP_*_CNTL_0.THREADSIZE` emission!
   - **FP16 FTZ parity:** Ensure NIR/IR3 float controls do not insert unnecessary FP32+`cov` barriers on half-precision texture/ALU paths.
4. **Disk Cache Isolation (`cpp/air-to-nir/src/air_cache.cpp`):**
   - Key disk cache entries on `(chip_id, compiler_revision)` so A830 IR3 blobs can never collide with A740 blobs.

---

### Layer 2: PM4 Backend (`cpp/pm4-a740/` → `cpp/pm4-a830/` or Templated `pm4-adreno`)
**Headline Finding: 124 of 174 C++ pack-struct register macros in `pm4-a740` ALREADY have A8XX definitions in pinned `a6xx-pack.xml.h`!**
- On Adreno Gen8, Qualcomm remapped register base offsets across **GRAS**, **PC**, **VPC**, **RB**, **SP**, **TPL1**, and **UCHE**. Because `pm4-a740` already uses Mesa's C++ pack builders (`REG(A7XX, ...)`), extracting shared emitters into `template <chip CHIP>` (instantiated for `A7XX` and `A8XX`) automatically handles ~120 moved offsets without hand-written hex addresses.

**Exact Gen7 (`A740`) → Gen8 (`A830`) Hardware / Register / Packet Deltas:**
1. **Header Generation (`manifests/mesa_pin.json` + `tools/verify_mesa_pin.py`):**
   - `xml/adreno/a8xx_descriptors.xml`, `a8xx_enums.xml`, `a8xx_perfcntrs.xml` are **already vendored** in `cpp/pm4-a740/third_party/mesa-registers/xml/adreno/`!
   - Add `a8xx_descriptors.xml.h` and `a8xx_enums.xml.h` to `GEN_SPECS` and generate bit-exact headers.
2. **A8XX Bindless Descriptors (`descriptors_a830.cpp`, completely reworked layout vs A6XX/A7XX):**
   - **Texture / Storage (`A8XX_TEX_MEMOBJ_0..9`):**
     - Pixel base VA moved from `dw4..5` (`shr=5`) to **`dw0..1` (`shr=6`, 64B aligned)**; `TYPE` & `DEPTH` in `dw1`.
     - `WIDTH`/`HEIGHT`/`SAMPLES` in `dw2`; `FMT`/`SWAP`/`SWIZ_{X,Y,Z,W}` in `dw3`; `TILE_MODE`/`FLAG`/`TILE_ALL`/`SRGB`/`FLAG_LO` in `dw4`; `FLAG_HI`/`FLAG_BUFFER_PITCH`/`MUTABLEEN` in `dw5`.
     - **`TEX_LINE_OFFSET` in `dw6` is in BITS (`pitch_bytes * 8`)**, NOT bytes! `MIN_LINE_OFFSET` (`pitchalign - 6`) & `MIPLVLS` in `dw6`.
     - `ARRAY_SLICE_OFFSET` (`shr=12`) in `dw7`; `FLAG_ARRAY_PITCH`/`FLAG_BUFFER_LOGW`/`LOGH` in `dw8`; `MIN_LOD_CLAMP` in `dw9`.
   - **Buffer / SSBO (`A8XX_TEX_MEMOBJ` `DESC_BUFFER`):**
     - `dw2 = A8XX_TEX_MEMOBJ_2_NUM_ELEMENTS(elements)` (matches Elden `turnip-r35b` fix, NOT `WIDTH`/`HEIGHT` split!).
   - **Multi-plane YCbCr (`420v` / `420f` / `P010`):**
     - `BASE_Y` in `dw0..1`, `BASE_U` in `dw4..5`, `BASE_V` in `dw8..9`, `UV_PITCH` in `dw9`, `TILE_ALL` cleared (matches Elden `0002-turnip-a8xx-multiplanar-ubwc-base0.patch` + `turnip-r35b`!).
   - **Sampler (`A8XX_TEX_SAMP_0..3`):** New `A8XX_TEX_SAMP_*` bitfields (`MIPMAPING_DIS`, `MIPFILTER_LINEAR_NEAR`, `FASTBORDERCOLOREN`).
3. **CP Packets, `BR`/`BV` Dual-Thread & Static 3D Init:**
   - **`CP_SET_MARKER`:** Use `A8XX_CP_SET_MARKER_0_MODE` + `A8XX_CP_SET_MARKER_0_USES_GMEM` (bit layout changed vs `A6XX_CP_SET_MARKER_0`).
   - **Scratch & Always-On Counter:** `CP_SCRATCH_GLOBAL_REG` (`0x082a`) / `CP_SCRATCH_PIPE_REG` (`0x0830`) replace `CP_SCRATCH_REG`; `CP_ALWAYS_ON_COUNTER` moved `0x0980 → 0x08e7`.
   - **Bindless Invalidation:** Drop `SP_UPDATE_CNTL` on A8XX; emit `A6XX_SP_CS_BINDLESS_INVALIDATE(1)` + `A6XX_SP_GFX_BINDLESS_INVALIDATE(1)` (`turnip-r35b`).
   - **Static 3D Init (`a8xx_base_raw_magic_regs`):** Drop `SP_NC_MODE_CNTL_2`, `VPC_LB_MODE_CNTL`, `PC_CONTEXT_SWITCH_GFX_PREEMPTION_MODE`, `UCHE_UNKNOWN_0E10`; emit `GRAS_BIN_FOVEAT_XY_FDM_OFFSET[0..5] = 0`, `RB_UNKNOWN_8818..881E = 0`, `RB_LRZ_CNTL2 = 0`, `RB_RESOLVE_CNTL_5 = 1`, `SP_UNKNOWN_AB01/HLSQ_MODE_CNTL/AB23 = 0`, `TPL1_PS_ROTATION_CNTL = 4`, `TPL1_PS_SWIZZLE_CNTL = 0`, `PC_UNKNOWN_980B = 0x00800280`, `PC_MODE_CNTL = 0x00003f00`.
   - **WFI & CPU-GPU Ordering Errata:** Emit `CP_WAIT_FOR_IDLE` before `CP_REG_RMW` / `CP_REG_TO_SCRATCH` (`turnip-r35b`) and `dsb sy` on command buffer end + submit (`turnip-darwin-gen8-submit-barriers.patch`).
   - **Indirect Draw Splitting (`CP_DRAW_INDIRECT_MULTI`):** Split draws exceeding `((1 << 20) - 1) * 4` fetch bytes (`turnip-r35b`).
4. **GMEM / CCU / VPC / Slice Geometry (12 MiB GMEM, 6 CCUs, 3 Slices):**
   - Emit mandatory A8XX GMEM/bin registers:
     - `VPC_POS_BUF_GMEM_{BASE,SIZE}`, `PC_POS_BUF_GMEM_SIZE`, `VPC_BV_POS_BUF_GMEM_{BASE,SIZE}`, `PC_BV_POS_BUF_GMEM_SIZE`
     - `TPL1_BIN_SIZE`, `TPL1_A2D_BIN_SIZE`, `SP_BIN_SIZE`
     - `RB_MRT_GMEM_DIMENSION[0..7]`, `RB_DEPTH_GMEM_DIMENSION`, `RB_STENCIL_GMEM_DIMENSION`, `RB_RESOLVE_GMEM_{DIMENSION,PARTITION,BUFFER_CNTL}`
   - **`RB_CCU_CACHE_CNTL` A8XX format:** Uses single `depth_offset`/`color_offset` fields with `a8xx_gen1` sizes:
     - Sysmem: color `FULL` (`128 KiB × 6 = 768 KiB`), depth `FULL` (`256 KiB × 6 = 1.5 MiB`), `vpc_attr = 128 KiB`, `vpc_pos = 64 KiB`, `vpc_bv_pos = 32 KiB`.
     - GMEM: color `EIGHTH` (`16 KiB × 6 = 96 KiB`), depth `FULL` (`256 KiB × 6 = 1.5 MiB`), `vpc_attr = 48 KiB`, `vpc_pos = 24 KiB`, `vpc_bv_pos = 32 KiB` -> ~10.3 MiB usable GMEM for tile attachments!
   - **Removed Render Control Regs:** `tu6_emit_render_cntl<A8XX>` is a no-op (no `RB_RENDER_CNTL` / `GRAS_SU_RENDER_CNTL` / `SP_RENDER_CNTL`).
   - **GMEM Texture Read VA:** With `TILE6_2` on Gen8, pass raw `gmem_offset` (do NOT add `gmem_base`).
   - **LRZ 3-Slice Layout:** Emit `GRAS_LRZ_BUFFER_SLICE_PITCH` (`lrz_pitch` aligned to 32, `num_slices = 3`, padded per-slice FC RAM bounds check per `turnip-r35b`).
5. **3D Pipeline / Raster / Blend / Depth / Shader Regs:**
   - Emit **`SP_MRT_BLEND_CNTL[0..7]`** mirroring `RB_MRT_BLEND_CONTROL` (`color_blend_en`, `alpha_blend_en`, `component_write_mask`) on EVERY draw/clear/blit!
   - Emit **`RB_PS_CNTL`** (`pixlodenable`, `lodpixmask`), **`GRAS_RAST_CNTL`**, **`GRAS_SU_STEREO_CNTL`**, **`PC_VS_INPUT_CNTL`** (VS sysval regids), per-viewport **`RB_VIEWPORT_ZCLAMP_{MIN,MAX}[0..15]`**.
   - Set **`RB_DEPTH_CNTL.O_DEPTH_01_CLAMP_EN = 1`** on A8XX.
   - Explicitly emit zeroed **`SP_{HS,DS,GS}_BASE()`** for disabled stages (`turnip-r35b`).
   - **UBWC 5.0:** Update planner/emitter UBWC gates for `ubwc_version = 5`, `highest_bank_bit = 16`, `ubwc_swizzle = 6`, `macrotile_mode = 1`; respect `r8g8_faulty_fast_clear_quirk` and `ubwc_coherency_quirk`.

---

### Layer 3: ObjC++ Metal Frontend & iPadOS 27.2.1 (`24B156`, `arm64e`) Runtime
**Headline Finding: `NativeAdrenoMetalV2.mm` has ZERO `AppKit` / `Cocoa` / `OpenGL` imports** — only `Foundation`, `Metal`, `IOSurface`, `IOKit`, `CommonCrypto`.

**Exact macOS → iPadOS 27.2.1 Porting Deltas (Phase 2):**
1. **Rust `target_os = "ios"` Gating:**
   - `rust/backend-xnu-adreno/src/transport.rs` + `rust/native-metal-v2-ffi/src/lib.rs`: enable `iokit` transport and C++ PM4 FFI for `any(target_os = "macos", target_os = "ios")` (already scaffolded in Phase 0!).
2. **iPhoneOS 27.2 SDK Compile Compatibility (`objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm`):**
   - Guard `MTLBarrierScopeRenderTargets` (`NativeAdrenoMetalV2.mm:14429`) with `#if TARGET_OS_OSX` / `#else (MTLBarrierScope)(1u << 2)`.
   - Guard `MTLStorageModeManaged` / macOS-only `MTLGPUFamilyMac*` enum values where unavailable under `iPhoneOS27.2.sdk`.
3. **iPadOS Flat Bundle Layout & Principal Class Discovery:**
   - Fix `nm_check_publish_marker()` (`NativeAdrenoMetalV2.mm:636`): locate `/NativeAdrenoMetal.bundle/` substring rather than walking 3 parents up (`Contents/MacOS/` is macOS-only; iOS bundle binary is `NativeAdrenoMetal.bundle/NativeAdrenoMetal`).
   - Match Elden's iOS 27 `MTLIOAccelDevice` / `AGXAccelerator` principal class registration path (`#if TARGET_OS_OSX` for `IOGPUMetalDevice` shell vs `#else` iOS `AGXAccelerator` registration + `NativeAdrenoMetal.publish` marker).
4. **Apple GPU Family, Liquid Glass & Pixel Formats:**
   - Advertise **`MTLGPUFamilyApple1..5`** + **`MTLGPUFamilyCommon1..3`** + `MTLGPUFamilyMetal3` (and keep `Mac1/Mac2` under `#if TARGET_OS_OSX`).
   - Adopt upstream PR #2 (`isFramebufferReadSupported = YES`, `supportsProgrammableBlending = YES`) once A830 FB-fetch barrier is verified.
   - Add **`MTLPixelFormatBGR10_XR` (554)**, **`MTLPixelFormatBGR10_XR_sRGB` (555)**, **`MTLPixelFormatBGRA10_XR` (552)**, **`MTLPixelFormatBGRA10_XR_sRGB` (553)** for iPadOS 27 `backboardd` / `QuartzCore` Liquid Glass!
   - Lower `iosurfaceTextureAlignmentBytes` & `iosurfaceReadOnlyTextureAlignmentBytes` from `32` → **`16`** (backed by the existing transparent 64B-pitched GPU shadow BO path!).
5. **Elden 2-Ring A830 & iPadOS System Runtime Requirements (from Elden v1/v2 learnings):**
   - **2-Ring Preemption Sync (`waitUntilScheduled`):** Track `_writtenSurfaces` per command buffer; for non-`backboardd` clients writing to an `IOSurface`, `waitUntilScheduled` MUST wait until GPU completion (`waitUntilCompleted`) so RB0 (`backboardd`) cannot preempt RB1 and read unwritten pixels.
   - **Direct Scanout V2 (`NativeGOPFlipWire.h`):** Implement `NGP_METHOD_FLIP_MODE (4)`..`QUEUED_FLIP (8)` 3-slot ordered flip + `scanoutSeedBump` (`elden-scanout-seed-bump=1`).
   - **Cross-Process `MTLSharedEvent`:** Back `NMV2SharedEvent` export/import with Elden KMD methods 19–25 (`NativeAdrenoMethodSyncCreate..SubmitSync`, `IKOT_IOKIT_IDENT` Mach ports) instead of single-process BO-only events!
   - **iPadOS Sandbox-Safe Persistent `SharedShaderCache`:** Replace `NSTemporaryDirectory()` default in `nm_v2_air_cache_dir()` with Elden's canonicalized persistent cache slot probing + read-only system cache fallback, and zero redundant background cache threads (prevents `MercuryPosterExtension` 32-thread `EXC_RESOURCE` crash).
   - **iPadOS Compositor Boot-Arg Parity:** `CA_DISABLE_FRAMEBUFFER_COMPRESSION=1`, `elden-triple-buffer=1` (`/chosen`), `EldenWallpaperGallery` (`elden-wallpaper-class-d=1`).
6. **`arm64e` PAC & 4 KiB Ad-Hoc Signing Pipeline:**
   - Build `libnative_metal_v2_ffi.a` via Rust `1.98.0` (`-Z build-std=std,panic_unwind`, `RUSTC_BOOTSTRAP=1`, `--target arm64e-apple-ios`, `IPHONEOS_DEPLOYMENT_TARGET=27.0`).
   - Build `libpm4_a830.a`, `libair_to_nir.a`, and pinned Mesa static compiler libs (`libfreedreno_ir3.a`, `libnir.a`, `libcompiler.a`, `libmesa_util.a`, `libfreedreno_common.a`) for `arm64e-apple-ios27.0`.
   - Apply `llvm-objcopy` PAC symbol renames + `RustPacBoundary.c` + `rust-pac-rewrite.py` asserting **`0 x30 left`** + `codesign --force --sign - --pagesize 4096`.

---

## 4. Phased Engineering Roadmap & Effort Estimates

| Phase | Scope & Concrete Deliverables | Verification Gate | Est. Effort |
|---|---|---|---:|
| **Phase 0** *(this commit)* | Repo fork on `feat/a830-ipados27`, complete upstream + KMD ABI audit, `docs/A830-IPADOS27-PORTING-PLAN.md`, non-breaking A830 `0x44050000` constants & `AdrenoChipProfile` stub, `macos`/`ios` cfg fixes, `tools/check_ios27_target.py` | 100% host schema/Mesa-pin/C++ ASan+UBSan/Rust tests PASS + `arm64e-apple-ios` `cargo check` PASS on all core crates | **Done (0.5 d)** |
| **Phase 1** | **A830 Gen8 Compiler & PM4 Bring-Up:** Generate `a8xx_{descriptors,enums}.xml.h`; enable A830 (`0x44050000`) in `air-to-nir` + apply Elden IR3 patches (`QCTDD10982019`, phi-chain, preamble); templatize `pm4-a740` → `pm4-a830` (A8XX descriptors, `CP_SET_MARKER`, `a8xx_base_raw_magic_regs`, 12 MiB GMEM/3-slice/6-CCU/VPC, `SP_MRT_BLEND_CNTL`, `RB_PS_CNTL`, `SP_*_BINDLESS_INVALIDATE`, indirect draw split, WFI+`dsb sy`, UBWC5); dynamic `chip_id` dispatch in `metal-plan` & `backend-xnu-adreno` | Host C++ ASan/UBSan `pm4_a830_test` + Mesa `cffdump -c 44050000` + `ir3-disasm -c 44050000` clean decode for Compute, Blit, Sysmem 3D, GMEM 3D, MSAA 4×, UBWC5, YCbCr, and AIR corpus | **5–8 d** |
| **Phase 2** | **iPadOS 27.2.1 `arm64e` Bundle & Runtime:** Port `NativeAdrenoMetalV2.mm` to `iPhoneOS27.2.sdk` (flat bundle, `AGXAccelerator` principal class, `Apple1..5`, `BGR10_XR`, 16B IOSurface shadow, `MTLBarrierScope` guard, PRs #2–#9); add KMD methods 19–25 (`MTLSharedEvent` Mach port), `NativeGOPFlipWire.h` V2 3-slot flip, 2-ring `waitUntilScheduled` sync, sandbox-safe `SharedShaderCache`; build `arm64e-apple-ios27.0` bundle with PAC rewrite (`0 x30 left`) & 4K codesign | Clean `arm64e-apple-ios27.0` bundle link (`0 x30 left`, 4K CDHash verified, zero Vulkan/Turnip/LLVM symbols via `nm`/`otool -L`) + host FFI & ObjC unit checks | **4–6 d** |
| **Phase 3** | **Live Elden Silicon Bring-Up (`24B156`):** Boot isolated test bundle on Elden A830 silicon (`EldenGpuSuite` compute/blit/3D/GMEM/UBWC5/XR/YCbCr/2-ring sync), then `backboardd` / `QuartzCore` Liquid Glass / `SpringBoard` / `PosterBoard` / `WebKit` bring-up & frame-pacing benchmarks vs Turnip `v35b` + AdrenoMetal v2 | `EldenGpuSuite` 100% green, zero SMMU/GPU faults, stable 120 Hz `backboardd` desktop & apps | **5–10 d** |

**Total Estimated Effort to Live Silicon `backboardd` Parity:** ~2.5–4 engineering weeks (with **zero** Mesa upgrade risk because `85fda3b36405` is already shared!).

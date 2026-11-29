# AdrenoMetal Runtime v2 Staging & Readiness Report (Elden / SM8750 / Adreno 830 / iPadOS 27.2.1 `24B156`)

**Staging Root (strictly isolated):** `$ELDEN_V2_STAGE/ (`gpu-metal/adreno-metal-v2/`)`
Zero files outside `v2-stage/` were modified.

---

## 1. Upstream SHAs & Open PR Patch Status

| Repo | Base Branch / SHA | Applied Patches | Final Staged SHA | Status |
|---|---|---|---|---|
| `UniXNU/AdrenoMetal` | `main` @ `85832c3afdbc289f95b1939cd47ef8c33d87d0d5` (includes PR #74 16B IOSurface alignment) | PR #73 (3 commits, head `82ad843`), PR #76 (1 commit, head `1c922c3`), PR #77 (1 commit, head `35f60e8`), + 1-line iOS 27.2 SDK `MTLBarrierScopeRenderTargets` guard | `8849b0b` (after 4 PRs), `c37d96b` (+ iOS27 SDK fix) | **0 conflicts** (`git am --3way` clean on all 5 PR commits) |
| `UniXNU/metal2vulkan` | `development` @ `87a869f7fc4b73265d4812c40d8cccb6a83c7b17` (exact pin from `UniXNU` PR #321) | PR #1 (2 commits, head `8007f00`: pipeline cache publish/merge + `ArgumentBufferLayout::argument`) | `f783f5b9956d872bcbf0e863c03439885c19e0a5` | **0 conflicts** (`git am --3way` clean on both commits) |
| `UniXNU/UniXNU` PR #321 | Closed/merged @ `d568e27d4ccc412a8d23c72be341faeec467b3ae` | Extracted `turnip-darwin-runtime-capabilities.patch` + rebased `turnip-darwin-runtime-capabilities-v35b.patch` | Reference only (dry-run verified against read-only `mesa-work/`) | Rebased patch `dry-run rc=0` |

### Only Build Adaptation Required (`adreno-ios27-barrier-scope.patch`)
- **File:** `v2-stage/AdrenoMetal/NativeBridgeMetalFrontend.mm:2666`
- **Error:** `'MTLBarrierScopeRenderTargets' is unavailable: not available on iOS` under `iPhoneOS27.2.sdk` (upstream v2 had only been built on `macos27`).
- **Fix:** Guarded with `#if TARGET_OS_OSX` / `#else (1u<<2)` (saved at `v2-stage/patches/adreno-ios27-barrier-scope.patch`, committed at `c37d96b`).
- **Interface Check (`check-metal-runtime-interface.py`):** `exports=160 req=50 missing=[]` (PASS).

---

## 2. Full `arm64e-apple-ios27.0` Cross-Build Result (`PASS`)

Built cleanly via `gpu-metal/adreno-metal-v2/build-v2-stage.py` using Rust `1.98.0` (`-Z build-std=std,panic_unwind`, `RUSTC_BOOTSTRAP=1`, `lto = "fat"`, `codegen-units = 1`), `iPhoneOS27.2.sdk`, `llvm-as` (4 AIR fixtures including `ycbcr_convert.ll`), `llvm-objcopy` PAC symbol renames, `RustPacBoundary.c`, `rust-pac-rewrite.py`, `strip -x`, and 4 KiB ad-hoc `codesign`:

| Artifact | Path | Size | SHA-256 | CDHash / Verification |
|---|---|---|---|---|
| Rust Static Bridge | `v2-stage/build/adreno-metal-bridge/ios27/libadreno_metal_bridge.a` | `127,550,088 B` | `1a86299e9c086ca9b34ae892f9ed5e6d93badd2299f2b4c0a4c2d950649bc969` | Runtime ID `f6a978b6079a471f5659543c53b8b9ee` |
| Candidate Plugin Binary | `v2-stage/build/NativeAdrenoMetal.bundle/NativeAdrenoMetal` | **`11,771,552 B`** (~11.2 MiB vs 26.1 MiB in v1 — **14.3 MiB smaller!**) | `141eeee1620d6f4856ce7150544b3edc4aeb0256d2ee15ab979306e2695f35ef` | `MH_MAGIC_64 ARM64E BUNDLE`, PAC rewrite `4683 blr, 1252 br, 0 x30 left`, 4K CDHash `22984cc9910070ef1519615ceae169acb1bf6ad9`, `codesign --verify --deep --strict` PASS |
| Paired `v35b` Turnip | `v2-stage/build/NativeAdrenoMetal.bundle/libvulkan_freedreno.dylib` | `17,543,456 B` | `57e446d5f254b565d94714b017018af8ba91b29bd4bb74c5378b301333925c2a` | 4K CDHash `e4262842d1b98af2354162af24f47b36ed8460ba` (byte-identical to `v35b-bundle`) |
| Trust & Metadata | `v2-stage/build/trust.json`, `NativeAdrenoMetal.bundle/gpu-build.json` | — | `gop_flip_wire_sha256` = `28d4ebcb96ccf2d2f52d4310bf11fa27b51b07c311ad65ed8b9b9247e0d50ba3` | Note: `gop_flip_wire_implemented: false` (see Gap #1 below) |

---

## 3. Turnip `v35b` & A830 Kernel Compatibility Verification (`PASS`)

Checked every single requirement of `metal2vulkan-runtime/src/floor.rs` and `times.rs` against our `v35b` Mesa (`pubfast-userspace/.cache/mesa-work`) and Elden A830 kernel (`a830-perf-v27/src`):

1. **All 67/67 `floor::REQUIRED` Vulkan 1.1/1.2/1.3 features & 17/17 limits:** PASS on A830 (`max_descriptor_set_size = 16,777,216` vs floor max `327,680`; `maxSamplerAllocationCount = 65,536` vs `4,000`; `timestampValidBits = 48` vs `36`; `VK_EXT_robustness2`, `VK_EXT_line_rasterization`, `VK_EXT_attachment_feedback_loop_layout`, `VK_EXT_external_memory_host` all enabled).
2. **`VK_EXT_calibrated_timestamps` + Time Domains:** `freedreno_devices.py` already sets `has_persistent_counter = True` on A830 (`a7xx_base`), `vk_common_GetPhysicalDeviceCalibrateableTimeDomainsKHR` exposes BOTH `CLOCK_MONOTONIC` (used by `times.rs` on `target_os = "ios"`) and `CLOCK_MONOTONIC_RAW`, and our A830 kernel implements `NativeAdrenoMethodGetTimestamp`.
3. **Hard Requirement — `SHARED_MEMORY` (`HOST_VISIBLE | HOST_COHERENT | HOST_CACHED`):**
   - `floor.rs::choose` **hard-refuses** device open unless Turnip exposes a `HOST_VISIBLE | HOST_COHERENT | HOST_CACHED` memory type (`tu_device.cc:1777`, gated on `device->has_cached_coherent_memory`).
   - **Verified on Elden:** `build-v35b.sh` passes `elden-a830-metal=232` (`232 & 128 == 128`), which in `EldenAdreno830MetalBoard.cpp:225-227` enables `board.knobs.cohtest = 1` + `native_adreno_owned_coherent = 1` -> S8 V9b/V9c proves `A830CoherenceFull` -> sets **both** `NativeAdrenoDeviceCachedCoherent` AND `NativeAdrenoParamsOwnedCoherent`!
   - **Patch check (`turnip-darwin-runtime-capabilities.patch`):** Upstream patch failed 1/2 hunks on `v35b` `tu_knl_darwin.cc` solely due to 2 extra context lines (`has_device_local_only_memory`, `max_bo_bytes`). Clean rebased patch generated and dry-run verified (`dry-run rc=0`) at `v2-stage/patches/turnip-darwin-runtime-capabilities-v35b.patch` — aligns `has_cached_coherent_memory` onto `dw.params.flags & NativeAdrenoParamsOwnedCoherent` and adds the monotonic GMU timestamp probe.
   - **Runtime note:** Because `elden-a830-metal=232` ALREADY sets both flags and A830 already has `has_persistent_counter = True`, `v35b`'s existing `libvulkan_freedreno.dylib` ALREADY satisfies `floor.rs` as-is (applying `turnip-darwin-runtime-capabilities-v35b.patch` in Round 37 is still strongly recommended to enforce ABI parity and runtime clock probing).
4. **Kernel Timeline (`vk_darwin_ktimeline_type`) vs `turnip-darwin-timeline-wait-many.patch`:**
   - **SATISFIED NATIVELY — `turnip-darwin-timeline-wait-many.patch` is NOT needed!**
   - Upstream PR #321 added `turnip-darwin-timeline-wait-many.patch` only because upstream Turnip used Mesa's software `vk_sync_timeline`. Our `v35b` Turnip already uses real kernel timelines (`vk_darwin_ktimeline_type`, ABI 19..25) with native `vk_darwin_ktimeline_wait_many` calling `NativeAdrenoMethodSyncWait` with `NativeAdrenoSyncWaitAny` (`VK_SYNC_WAIT_ANY`) and `NativeAdrenoSyncWaitAvailable` (`VK_SYNC_WAIT_PENDING`) — zero busy-spin for both GPU-signaled and host-signaled wake semaphores!

---

## 4. Elden v1 -> v2 Gap Analysis Checklist (Prioritized for Round 37)

### A. Natively Replaced / Improved in Runtime v2 (Drop v1 Hacks!)
- Zero-copy in-place linear textures over host memory imports + `VK_EXT_attachment_feedback_loop_layout` (`metal2vulkan@73e93d839`)
- Read-only host memory imports (`ea4eab707`), stable Darwin VM alias for writable imports
- Dynamic rendering, 64 KiB buffer sub-allocation arena (`NativeMetalBufferArena.rs`), 250 ms idle reclamation + 16 MiB reserve cap
- 16B IOSurface alignment (PR #74) + `[16, 64]` iOS linear texture alignment clamp (PR #77)
- Render-server `IOSurface` `useCount` scoped to in-flight `NBCommandBuffer` with dedup (PR #76 — fixes Camera preview stall)
- ImageIO HDR `MTLArgumentEncoder` (PR #73 + m2v PR #1)
- iPadOS Shader Cache worker + pipeline cache publish/merge + `dup2` BackBoard sandbox kill fix (PR #73 + m2v PR #1)
- `CA_DISABLE_FRAMEBUFFER_COMPRESSION=1` in render server (`NativeAdrenoMetalPlugin.mm:553`)

### B. P0 Must-Port Before Round 37 Live Boot (Directly Affects Boot/Display/UI/2-Ring)
1. **`NativeGOPFlipWire.h` V2 3-Slot Ordered Flip (`GpuScanoutClient.h`, `GpuScanoutPresenter.h`, `GpuScanoutTiming.h`, `ScanoutScaleMetallib.h`, `NativeMetalBridgePhase.h`)**:
   - Upstream v2 only implements V1 scanout (`0x5343`, `NGP_METHOD_WAIT_SWAP`). `build-v35b.sh` passes `--bonded-plugin` + `elden-direct-flip=2`, and `pack_elden_system_gpu.py` sets `elden-flip=1` and checks `gop_flip_wire_sha256`.
   - Porting note: `NBScanoutUsesHostImport` maps cleanly to `nmb_buffer_imported_by_pointer` (add 4-line FFI getter reading `Buffer::imported_pointer.is_some()`), and `NBScanoutTrackSubmission`/`WaitForCompletion` can either call `waitUntilScheduled` (which already waits for final `vkQueueSubmit` thanks to `f702b45cd`!) + `waitUntilCompleted`, or start with V1/Legacy flip while porting V2.
2. **`waitUntilScheduled` -> `waitUntilCompleted` for non-backboardd IOSurface writers (`NativeBridgeMetalFrontend.mm`)**:
   - **STILL NEEDED on 2-ring HW-preempted A830!** Commit `f702b45cd` only waits until `vkQueueSubmit` returns on RB1 — RB0 (`backboardd`) can still preempt RB1 and read unwritten pixels from `presentsWithTransaction=YES` clients. Porting is ~12 lines (`_writtenSurfaces` tracking + wait in `waitUntilScheduled`).
3. **`scanoutSeedBump` (`elden-scanout-seed-bump=1` -> `NATIVE_METAL_SCANOUT_SEED_BUMP`)**:
   - Enabled by default in `build-v35b.sh` (`SEED_BUMP=1`). Absent in v2. Porting is ~20 lines (`_writtenSurfaces` + `IOSurfaceLock/Unlock(kIOSurfaceLockAvoidSync)` in `-finish`).
4. **`EldenWallpaperGallery.h` (`elden-wallpaper-class-d=1`)**:
   - `PosterBoard` 350 ms local gallery fallback + `WKWallpaperBundle` `1032w-1376h@2x~ipad` class match. Self-contained header; drop-in 5-line hook in `clientDevice()`.
5. **`elden-triple-buffer=1` (`/chosen` `chosenU32()`) + `CA_DISABLE_FRAMEBUFFER_COMPRESSION=1` in `clientDevice()`**:
   - Upstream v2 only activates `CA_FORCE_TRIPLE_BUFFERED_LATENCY` under `#if TARGET_OS_OSX` for `WindowServer` via boot-arg `ca-triple-buffer=1`, and omits `CA_DISABLE_FRAMEBUFFER_COMPRESSION=1` + `CFPreferences` in `clientDevice()`.
6. **`SharedShaderCache.h` iPadOS Sandbox & Thread-Budget Fixes (HIGH IMPACT!)**:
   - Upstream v2 still calls `sandbox_check(..., root + "/.write-probe")` (always fails rc=1 on non-existent child + uncanonicalized `/var/...`) and leaves Mesa's 4 redundant `disk$0..3` cache threads enabled (`MercuryPosterExtension` 32-thread `EXC_RESOURCE` crash!). Porting Elden's 15-line `SharedShaderCache.h` fix + `clientDevice()` persistent cache slot probing avoids volatile `/tmp` fallback and PosterBoard thread crashes!

### C. P1 Optional / Parity Features to Evaluate Post-Boot
- **`supportsFamily:` & MSAA default**: Upstream v2 advertises `[Apple1..3, Common1..2]` (`NativeMetalCapabilities.rs:208`) and defaults `NATIVE_METAL_SINGLE_SAMPLE=1`; Elden v1 advertises `Apple1..5, Common1..3` and real MSAA (`singleSample=false`).
- **`NativeRenderServer.h`**: Upstream uses `strcmp(getprogname(), "backboardd")`; Elden uses capability-based `CARenderServerIsRunning()` + selector `0x7102` (optional drop-in).
- **`elden-metal-table` / `elden-tu-debug`**: Production `build-v35b.sh` already sets `elden-metal-table=0`; v2 uses `MEM2`/`RT2` under `diag=1`.
- **Cross-process `MTLSharedEvent` Mach ports (`tu_darwin_sync_export_port`/`import_port`)**, **`NBCompilePool.h`**, **GL-on-Metal (`yInvert`/`glClip`/GLIR)**, and **v32/v33 rotated-surface fast path (0097..0117)**: Not in upstream v2; re-evaluate on real hardware after measuring v2's zero-copy in-place linear texture & dynamic rendering performance!

---

## 5. Round 37 Live-Silicon Verification on TB322FC (`elden`) (`ram-r37-v2-portrait-proto.img`)

- **Boot #1 finding (`KERN_DENIED = 53` — FIXED in `v2-stage-main @ 74eab0a`)**:
  - Upstream `NativeMetalHostMapping.rs::copy_readable()` called `mach_vm_read_overwrite(mach_task_self_, ...)` on every `[device newBufferWithBytes:length:options:]`. On iPadOS 27 (`24B156`), `Sandbox.kext` Seatbelt denies `mach_vm_read_overwrite` with `KERN_DENIED (53)` even on `mach_task_self()` (observed live as `cameracaptured problem1 e: VM status 53, copied 0/32`).
  - Fixed cleanly (`#[cfg(target_os = "ios")]` direct `copy_nonoverlapping` + macOS `status == 53` fallback) and wired `native_bridge_metal_problem_hook` in the render-server (`publish`) path.
- **Boot #2 result — Portrait (`rotation == 0`) LIVE VERIFIED**:
  - Switched orientation to portrait (`hid orient 1`): `backboardd` + `SpringBoard` (227 submits) + `MercuryPosterExtension` (492 submits) + `iconservicesagent` (65 submits) + `cameracaptured` (2 submits) immediately rendered the **stock Apple iPadOS 27 HEIC depth-layered Lock Screen** (`logs/r37-v2-fairplay/03_orient1_v2.jpg`, `698 KB`) with **0 GPU faults, 0 SMMU/GMU faults, 0 `VM status 53`, 0 `SB-EXIT`, 0 `MercuryPosterExtension` thread crashes**, and `-13.61 MiB` smaller `NativeAdrenoMetal` binary (`11.28 MiB` vs `24.88 MiB`).
  - Post-camera dark sleep/wake passed (`ELDEN-DSI-PM cmd=0x28/0x10/0x11/0x29 ok=1`, `ELDEN-A830-PWR screenOff=1 cxOn=0 entries=1 wakes=1`, `ELDEN-WIFI-PM rc=0`).
- **Remaining P0 Blocker Before Production Promotion — Rotated Surfaces (`MTLTextureDescriptor.rotation != 0`)**:
  - `backboardd` `problem_hook` reported `native-metal: texture over buffer refused: texture rotation needs the consumer's coordinate transform` (`bridge/NativeMetalTexture.rs:73-75`).
  - Because Elden's CSOT panel is physically portrait (`1904×3040`) and iPadOS boots/operates in Landscape (`rotation != 0`), upstream `metal2vulkan-runtime` v2 (`87a869f`) refuses Landscape swapchain textures (`rotation != 0` support — equivalent to v1's `texture/rotation.rs` + patches `0097..0111` — is not yet implemented in upstream v2; only the conformance probe `rotated_surface_planes.m` exists so far).
  - **Production policy**: Keep `ram-r37-v2-portrait-proto.img` & `v2-stage` ready; ship `ram-r37-prod.img` with `v35b-bundle` (full Landscape + Portrait 120 Hz) until `rotation != 0` lands in `metal2vulkan-runtime` v2.

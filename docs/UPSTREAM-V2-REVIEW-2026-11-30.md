# Upstream GPU runtime review — 2026-11-30

This is a read-only review of upstream source and reported validation, not a
firmware update, an Elden benchmark, or a change to the GPU policy. Its purpose
is to find independently portable improvements for the current V1 runtime,
without losing the measured Elden/Adreno 830 performance and correctness work.

## Actual upstream state and qualification

GitHub comparison endpoints returned the following revisions on November 30:

| Repository | Elden reference | Upstream main | Ahead / behind |
| --- | --- | --- | --- |
| [AdrenoMetal](https://github.com/UniXNU/AdrenoMetal/compare/c9ebd2fb17253996f0a8d835c9ab7c2f740778e1...a4f768f65f08cd7c1b1e33588a1d600774641049) | `c9ebd2fb` | `a4f768f65f` (Nov 29) | 69 / 0 |
| [UniXNU](https://github.com/UniXNU/UniXNU/compare/563595ab...47657585ad2b357de7d544e7bd94057d0cef6c13) | `563595ab` | `47657585ad` (Nov 29) | 66 / 0 |

AdrenoMetal V2 uses the substantially changed `UniXNU/metal2vulkan`
development fork pinned to `87a869f7fc4b73265d4812c40d8cccb6a83c7b17`, based on
upstream `0c9db4976504d3eba5898506098e7ec00b7418dc`. The Elden V1 runtime
starts from `46e7cc96` with the local carried bridge patch series. V2 source
patches target a different encoder, command-buffer, device, memory, and
descriptor implementation. For example, applying the V2 pass-fusion and memory
patches in check-only mode to the actual patched V1 reference tree failed on
the changed file/ABI structure. Those failures are not tests of V2 itself.

V2 has an important validated path, but the upstream project's own records
also establish that it is not yet complete:

- [AdrenoMetal PR 78](https://github.com/UniXNU/AdrenoMetal/pull/78) reports
  hardware testing through m52 on Xiaomi Pad 6S Pro (`sheng`, Adreno 740,
  macOS 27.3 `26C5035r`, 3048×2032 @ 120 Hz), including Chrome TestUFO,
  Safari scrolling, Flutter, Krita and wallpaper. It reports 224 runtime
  unit tests and the latest `e14b5d0`/`8ae847d` frontend fixes passing host
  tests/compilation, with a subsequent full image rebuild still pending.
- [UniXNU PR 332](https://github.com/UniXNU/UniXNU/pull/332) reports about
  118 fps scanout without overlays, 120 Hz TestUFO, 37 Safari scroll runs,
  neither panic nor SMMU fault, on that same 8 GiB SM8550-AB board. This
  is not a qualification claim for Elden's SM8750P, Adreno 830 and iPadOS.
- The open draft [AdrenoMetal PR 73](https://github.com/UniXNU/AdrenoMetal/pull/73)
  restores iPadOS Shader Cache and HDR argument encoding; its final HDR and
  cache behavior still awaits device validation. The open draft
  [PR 80](https://github.com/UniXNU/AdrenoMetal/pull/80) documents real queue
  FIFO exhaustion, sampling/attachment usage mismatches, separate depth and
  stencil rendering stalls/black backgrounds in Genshin. Its integrated Uke
  (SM7675/Adreno 732/iPadOS) image was reported usable by the user, while
  independent upstream Apple-target and device qualification remain pending.
  [PR 83](https://github.com/UniXNU/AdrenoMetal/pull/83) is explicitly an
  experimental separate depth/stencil rendering path with outstanding
  GPU/GMEM/LRZ/BO and synchronization qualification. These are upstream
  problems, not an extrapolation from Elden being untested on V2.

## GPU pass and memory changes: what V1 already has

The following references to V1 runtime modules refer to the local patched
`metal2vulkan-runtime/src` tree used by the bridge build, not equally named
modules in V2. The local files were inspected without modifying them.

| Upstream change | Existing Elden V1 behavior | Decision |
| --- | --- | --- |
| [V2 pass fusion `1e18f81180`](https://github.com/UniXNU/AdrenoMetal/commit/1e18f81180035feebb40a21ff6673907e06e1178), [default enable `eb4150fb07`](https://github.com/UniXNU/AdrenoMetal/commit/eb4150fb07) | `encoder_fold.rs` documents continuation of compatible attachment views, shapes, layers and render areas into the same Vulkan pass instance when the prior stores and later loads are compatible. It rejects alias, visibility, resolve, feedback and storage-write cases that require ordering. `tests/render_fold.rs::render_encoders_over_one_target_continue_one_render_pass_instance` asserts one pass and `STEPS-1` continuations as well as correct pixels. Local bridge patch `0091-v27-sysmem-mlw-and-clear-opt.patch` also tests safe MRT unused-color continuation, `0116` extends folding, and `0111`/`0112` handle rotated pass runs. | Already exists in a different architecture. Profile which guarded conditions actually force our expensive splits; do not import a second generic fusion mechanism. |
| [In-pass feedback `758725bc81`](https://github.com/UniXNU/AdrenoMetal/commit/758725bc81af8d2f3f03b45ad8def43a4c9e6030), [cross-pixel safety `f4811ff268`](https://github.com/UniXNU/AdrenoMetal/commit/f4811ff268f38a7ee363dba44513d15bc9057a7c) | `render/snapshot.rs` already implements the feedback-loop layout with own-pixel proof and by-region synchronization, including an in-place read where the draw does not write that color; broader reads and unsupported shapes use the safe split/snapshot route. `render_target.rs` forms `BY_REGION` dependencies. `device/mod.rs` notes the restriction on linear-image feedback usage. | Do not force V2's dynamic-rendering/local-read path or treat framebuffer-local order as valid for a cross-pixel filter. Measure the actual fallback reasons first. |
| [Wired memory reclaim `59ec7970ee`](https://github.com/UniXNU/AdrenoMetal/commit/59ec7970ee36c74e02d3dc928e05c3ee953212dc) | V1 `device/mod.rs::release_kept_memory` ages parked images/buffers and releases idle blocks; `memory.rs::reclaim_idle` returns parked resources, empty blocks, unused prepare-ahead blocks, and completed frees. Local bridge patches `0074`, `0078`, `0079` implement retry/diagnosis, and `NativeBridgeMetalFrontend.mm` already gives memory back under pressure and on idle trim. | No blanket import or more aggressive eviction. Retain the existing pressure/backing-churn track; the V2 idle reserve and staging architecture is not the same allocator. |
| [Compact descriptors and 4 MiB slabs `e14b5d02e8`](https://github.com/UniXNU/AdrenoMetal/commit/e14b5d02e8155cc1e16d2bdd83f1619ba18fcbba) | V1 `memory.rs` already starts pooled blocks at 4 MiB and grows as needed (maximum default 64 MiB); samplers are limited by device capabilities. V2 changes a fixed 16 MiB allocation/staging granule to 4 MiB, texture identities 65,536 to 16,384, level elements 65,536 to 4,096, sampler identities and variants 4,000 to 2,000 each. | The 8 GiB board's fixed descriptor reductions are not a direct V1 fix. Reducing valid capacity or increasing frequent BO allocations could regress the 16 GiB tablet's application behavior and Prepare churn. |
| [Exact-height linear image support and M4.7 Turnip fast paths `a20f50e091`](https://github.com/UniXNU/UniXNU/commit/a20f50e091cee3cfc04b0028a0d3479453331bd1) | Locally `turnip-unpadded-linear-host-size.patch` already handles explicit/linear host image height and `turnip-render-mode-for-attachment-memory.patch`, R39/R40 patches handle eligibility/GMEM budget. Full upstream patches fail `git apply --check` on current Mesa due changed layout and command-buffer code. | Do not wholesale import. Inspect independent arithmetic fast path described below. |

## Independent, small follow-up candidates

**1. Driver pass-setup fast path (M4.7).** The upstream patch's
`tu_pass.cc::tu_render_pass_gmem_config` handles exactly one GMEM attachment
other than `VK_FORMAT_D32_SFLOAT_S8_UINT` without the generic VLA and nested
allocation machinery. The current local function still takes the generic
path. This change is independent of V2's runtime and does not force either
SYSMEM or GMEM. It is a candidate to reduce CPU pass setup, *not* proof of
improved hardware GPU pass time or backing preparation. Before using it,
compare the generic and specialized results for the actual A830 render
configurations (format, samples, tile alignment, usable GMEM, both layouts),
checking tile alignment, minimum CPP, GMEM pixels and offset. Preserve the
generic path for multi-attachment, split depth/stencil and unfit cases.
The upstream hunk handles insufficient blocks with zero pixels while the
local generic loop's final assignment differs, so the claimed equivalence
must not be extended blindly to that case. Pixel/retirement tests followed
by an actual CPU pass-setup/scene A/B are required to quantify its value.

Do **not** copy M4.7's automatic one-draw LOAD+STORE SYSMEM choice: the local
autotuner already avoids many tiny passes, local lazy/transient attachments
have significant separate backing costs, and the measured R40 Bilibili
improvement depends on eligible GMEM. The V2 DONT_CARE dynamic-rendering
late-store hook is also not interchangeable with V1's render-pass lowering,
which already knows store actions where recording can be deferred.

**2. Frontend array-only allocation avoidance.** [V2 frontend optimization
`1ec39241a3`](https://github.com/UniXNU/AdrenoMetal/commit/1ec39241a3648ed18024d6434dc8797c32e93d82)
already has a V1 equivalent for raster ivars but not the fixed-capacity array
path. The local `setViewports:count:` and `setScissorRects:count:` validate
counts in 1–16 and build heap vectors of 6 doubles or 4 unsigned integers per
element, respectively, for the encoded call. A fixed-capacity value snapshot
can avoid that temporary allocation while preserving exactly the existing
count, depth conversion, Y inversion, trace, error behavior, and lifetime
through encode-queue execution. Do not route through the single-element
setter without accounting for its viewport-transform/trace semantics. This
is a CPU micro-optimization; measure call frequency and cost before claiming
an effect on long-frame or energy gates.

These are follow-up engineering candidates, not deployed fixes. Current
fluidity measurements still distinguish real GPU work, producer/submit
gaps, and physical backing preparation (see `FLUIDITY-MEMORY-CHURN-R43.md`
and `FLUIDITY-SYSTEM-PIPELINE-AUDIT.md`). Upstream advances do not remove
that need for scene-specific diagnosis and integrated device qualification.

# GPU memory Prepare and backing churn — R42/R43 evidence audit

This is a follow-up to [resource attribution](FLUIDITY-MEMORY-TRACE.md) and [physical memory capacity](FLUIDITY-MEMORY-CAPACITY.md). It examines the existing on-device logs offline. **No kernel, cache, allocator, rendering or memory-pressure policy is changed by this audit.**

## What the normal and diagnostic runs establish

The relevant captures in the external artifact `logs/` directory are `r43-wrap-normal-live`, `r42-stage-trace-compact-live` and `r42-recount-compact-full-ab`, especially `report.json`, `usb.log` and their `scenario-wallpaper-*.log` files. R43 is the normal candidate, not a heavyweight diagnostic run.

`NativeAdrenoMemory.cpp` counts successful owned dynamic system-memory backing allocations (`dyn`) and their enumerated physical spans (`dyn-spans`). Every accepted span is at least 4 KiB; adjacent spans are merged, so **Δspans × 4 KiB is a lower bound on newly backed bytes**, not the exact requested allocation size. Separately, `dyn-used` is the live owned gauge (truncated to MiB), logged in `ELDEN-A830-POOL`. It is incremented only after successful preparation and decremented on release. We locate the start/end raw USB snapshots by their matching cumulative `dyn` and `dyn-spans` values in `report.json`. The implied release lower bound is approximately `Δspans / 256 − (live_after − live_before)` MiB; the gauge is rounded and the separate counters are asynchronously sampled, not an atomic memory transaction. The numbers below therefore describe the scale of churn, not an exact accounting ledger.

| Capture / scenario | New owned BOs | Total Prepare (ms) | Min. new backing (MiB) | Live before → after (MiB) | Implied release, approx. min. (MiB) | Largest changed-frame interval (ms) |
|---|---:|---:|---:|---:|---:|---:|
| R43 normal / gallery open 1 | 125 | 165.894 | 1181.06 | 509 → 834 | 856.06 | 441.65 |
| R43 normal / gallery close 1 | 15 | 0.245 | 0.23 | 834 → 738 | 96.23 | 33.33 |
| R43 normal / gallery open 2 | 29 | 132.309 | 956.00 | 805 → 735 | 1026.00 | 358.33 |
| R43 normal / gallery close 2 | 10 | 36.872 | 180.00 | 735 → 843 | 72.00 | 1099.96 |
| R42 stage trace / gallery open 1 | 67 | 154.712 | 1143.97 | 569 → 825 | 887.97 | 374.99 |
| R42 stage trace / gallery close 1 | 22 | 0.283 | 0.34 | 825 → 769 | 56.34 | 33.33 |
| R42 compact full / gallery open 1 | 78 | 148.252 | 1012.58 | 712 → 768 | 956.58 | 333.32 |
| R42 compact full / gallery open 2 | 38 | 215.135 | 1304.00 | 812 → 968 | 1148.00 | 424.99 |
| R42 compact full / wallpaper rotate landscape 1 | 16 | 99.244 | 624.00 | 640 → 720 | 544.00 | 125.00 |
| R42 compact full / wallpaper rotate portrait 1 | 22 | 189.170 | 1016.00 | 720 → 712 | 1024.00 | 149.99 |

The table is all-client dynamic accounting over **counter snapshot windows**, which include some scenario setup and teardown and may include concurrent processes. The active gesture interval and reported changed-frame intervals are narrower. Total Prepare adds calls from multiple threads; it is not their serialized wall time or a decomposition of the single longest frame. `imp-spans` is deliberately excluded: it measures imported backing, which can include repeated imports of the same pages. For example, R43 gallery open 1 also added at least 393.93 MiB of imported span coverage, but this is not evidence of that much additional new owned physical memory.

The high churn is reproducible on the normal image and at both gallery visits, not just an upward live-memory trend: on the second R43 visit, at least 956 MiB is newly backed while the live dynamic gauge actually falls by 70 MiB. The small/faster allocations during the first close, and the slower second close, show that scenario direction and state matter. The data support investigating allocation lifetime and cache behavior. They do **not** designate these byte counts as one client's resources or as reusable cache entries.

Prepare is one independent source of pressure and stalls, not the only system-fluidity problem. Ordinary system rotation (different from the wallpaper rotation cases above) in the same runs provides a negative control:

| Capture / ordinary rotation | New owned BOs | Total Prepare (ms) | Intervals within 1.5 target periods | Longest changed-frame interval (ms) |
|---|---:|---:|---:|---:|
| R43 normal / landscape 1 | 0 | 0 | 20/36 | 208.33 |
| R43 normal / portrait 1 | 0 | 0 | 19/33 | 66.66 |
| R42 stage trace / landscape 1 | 1 | 3.244 | 19/34 | 158.33 |
| R42 stage trace / portrait 1 | 0 | 0 | 18/32 | 158.32 |

These failures with effectively no Prepare cost must remain on the presentation/pipeline track. Conversely, improving presentation alone will not remove the synchronous backing work measured above.

## Resource identity and cache evidence: what is still missing

The R41 gallery allocation capture (`r41-diagnostic-gallery/allocations.json`) has five sampled kernel allocations, three exact frontend matches, no ambiguous matches, and two unmatched allocations. In `backboardd` the three matched calls were texture creation (`format=115`, one level, one sample, storage/options `0x20`), with reported texture size and actual BO size as follows:

| Texture extent | Reported texture (MiB) | Native BO (MiB) | Prepare (ms) |
|---|---:|---:|---:|
| 2944 × 3072 | 69.28125 | 80 | 17.348 |
| 3328 × 3392 | 86.48828 | 96 | 20.041 |
| 3712 × 3712 | 105.57813 | 112 | 23.375 |

This confirms real large texture-backed allocations; their three BOs account for about 26.65 MiB over reported texture bytes. That difference is consistent with the existing allocation size classes, though the frontend's `allocatedSize` is not the Vulkan allocation request. It does not identify the older 192 MiB R39 event. R41 also has adjacent same-shape texture calls with different storage options (`0x20` and `0x30`) and very different creation times. The short `0x30` calls do not establish new owned backing. Equal extents/formats, repeated rounded BO sizes (including the R42 wallpaper rotation samples), and the same process/thread are all insufficient to establish identical resource identity or safe reuse.

There is actual evidence of idle cleanup, not yet of causative eviction. `r43-wrap-normal-live/usb.log:9280` and `r42-stage-trace-compact-live/usb.log:11641` contain:

```text
ELDEN-GPU-CLIENT: PosterBoard: idle-cache-trim blocks=5 imports=52M
```

In R43 this occurs after the first gallery close and before later Bilibili activity and the second gallery open. The existing `armIdleCacheTrim()` in `NativeBridgeMetalFrontend.mm` runs on a utility queue, excludes the render server, waits for at least three quiet seconds and checks for pending commands and large cache/held-import totals. It releases held imports and asks `nmb_device_release_kept_memory()` to release parked objects and spare/empty blocks. In the log, `blocks` is a count, not bytes or resource IDs; `imports` is the pre-trim held-reference size, not an actual physical release total. No correlation ties those five blocks to the later ~956+ MiB of new backing. The R43 connection rows for PosterBoard, backboardd and MercuryPosterExtension retain the same opens/closes/slot across gallery visits; their reported `peak` is not the live BO gauge. A process/device restart is not established as the cause either.

The R41 render-server `TUC` snapshots show the native Turnip cache is active:

| Snapshot | Lookups | Hits | Puts | Evictions | Flushes | Pressure warnings/critical |
|---|---:|---:|---:|---:|---:|---:|
| before | 3395 | 2509 | 2893 | 113 | 0 | 0/0 |
| preview | 4984 | 3871 | 4180 | 226 | 0 | 0/0 |
| cancel | 5012 | 3876 | 4575 | 245 | 0 | 0/0 |
| return | 5684 | 4516 | 4903 | 271 | 0 | 0/0 |
| idle | 5710 | 4542 | 4933 | 272 | 0 | 0/0 |

These cumulative table rows demonstrate both reuse and eviction in the sampled render server. They have no allocation-size class, handle, fence or eviction reason, and do not cover PosterBoard's independent cache. Zero pressure warnings/flushes in these rows do not establish that every process had no pressure; the runtime also has byte-budget and age-driven cleanup. The current size-class, mapping, read-only, memory-placement and retirement rules are in the `turnip-darwin-device-local-and-bo-cache`, `turnip-r32-tuc-cache-fixes`, `turnip-r32l-async-bo-reap`, `turnip-r32l-gmem-and-bo-cache` and `turnip-darwin-sweep-retired-on-cache-miss` patches. Existing code can immediately evict a large returned entry when that cache's byte budget is exhausted. This is a plausible mechanism, **not a demonstrated root cause** of the R42/R43 allocations.

## Next controlled experiment: sample the existing native cache lifecycle

Preserve the current native lifetime path as the owner of each BO; measure it before tuning it. Make a separate opt-in diagnostic capture (not a normal throughput candidate) after the current presentation-path diagnostic experiment. Do not introduce a new BO allocator or pre-wire/retain memory under another owner. The following is the minimal evidence needed for a cache decision:

| Event | Minimal fields in addition to monotonic uptime, PID/process, device instance, event sequence, thread and BO identity where present |
|---|---|
| Allocation request / lookup | Requested Vulkan bytes, rounded class, actual eligibility and compatibility-key flags (memory placement, mapping, read-only, internal/imported/other relevant flags), hit/miss/ineligible, result; hit's existing BO ID. Record absence of a compatible entry only when directly observed; do not infer a reason. |
| First backing allocation | BO ID and kernel-local handle, actual bytes, allocation result, begin/end uptime, and map stage if present; correlate the existing `MEM-ALLOC` Prepare sample by thread and enclosing allocation interval. |
| Retire / reap | BO ID, bytes, captured fence identifier and actual observed completion/result. Keep pending fence states distinct from fence-complete cached entries. |
| Cache put | BO ID, compatibility key, bytes, current cache bytes/budget, accepted or rejected result. |
| Eviction / release | BO ID, bytes, actual selected reason (budget, TTL, explicit pressure/relief, drain/shutdown, ineligible retirement, or other observed path), age and queue time; separately record completion/result of actual kernel release. |
| Client relief / idle trim | Trigger (`memory pressure` versus `quiet timer`), bytes held before/after if available cheaply, and released empty blocks/parked objects; do not treat held-import bytes as new owned allocation. |

Use a device-local existing non-pointer handle with an allocation generation (or synthetic monotonic lifetime ID) to distinguish recycled handle numbers. Do not log addresses, user content, or full resource tables. The already implemented `AL`/`AX` frontend diagnostics can additionally identify the Metal operation/shape/storage options when exact time/thread containment holds, but a BO identity identifies backing, not an MTL object identity. Multiple MTL suballocations may share one BO.

Limit the new lifecycle observer to backboardd, PosterBoard and MercuryPosterExtension for the gallery tests (SpringBoard only as a separately selected control). Initially filter lifecycle records to requested/actual eligible classes ≥64 MiB, with a separate aggregate count/bytes for smaller operations; check ≥32 MiB in another capture if needed. A bounded per-process/device sampled ring (e.g. 256–512 fixed records, targeted arm generation per test phase, explicit drop/overwrite counts) should preserve complete sequences for the traced objects without exhausting its budget during boot. Instrument existing branch outcomes, without additional fence waits, allocations, page walks, pressure calls or I/O in cache locks; dump after the targeted phase on a utility/diagnostic path. Log a dropped event explicitly and mark affected lifetimes incomplete. Build/host-test the sampling policy and offline lifetime joiner before running it; gate off by default. If tracing changes timing enough to distort the normal behavior, refine its capture budget rather than comparing its frame rate with the normal image.

### On-device repeat design and decision criteria

1. Use the known normal image as the reference. Start a fresh separate RAM diagnostic build with unchanged cache budgets, TTLs, compatibility, render/panel mode, QoS/thermal policy, wallpaper and memory map. Establish initial free/wired/compressed counts, owned dynamic live/peak and cache totals. Warm the same gallery selection without applying/replacing it. Avoid interleaving Bilibili, settings, background-app navigation, or device rotation in this specific attribution experiment.
2. Mark each open/close and collect fully bracketed allocation/cache/pressure snapshots. Repeat the same gallery open → unchanged preview → cancel/close → reopen with short and long idle dwell: about 1 s below the frontend's quiet trim threshold, about 5 s above it, and >15 s for the non-compositor BO age path; if needed use >120 s for the render-server age path in a separate run. Dwell is measured from actual last activity/completion, not merely touch injection. The quiet timer schedules asynchronously and may re-arm; record whether and when the actual trim happened. Repeat each interval at least twice, alternate order on equivalent warmed states or use fresh boots when necessary. Duplicate the controlled wallpaper landscape/portrait sequence separately to attribute its measured churn.
3. For each complete matching-sized request, distinguish a true cold allocation, a still-live/unretired or incompatible BO (not reusable), a completed-fence cache hit (no new backing), and a miss after an observed compatible retirement/eviction. A causal eviction candidate requires a concrete prior BO `H` whose fence completed, a cache put, an eviction/release with observed reason, then a request of a proven compatible class and a new BO `H2` with Prepare. The same class alone does not prove the same Metal resource or that `H` would have been available when needed; account for intervening allocations/hits and retained references. If the actual trim is absent, the observer has missing events, or the sequence cannot distinguish these cases, the attribution is inconclusive.
4. Only after a repeatable sequence and the actual request mix are known should a reuse/retention policy be considered. Any subsequent policy trial must preserve existing byte caps initially, native compatibility and ownership/zeroing contracts, all completion fences, native relief/purge behavior and exact image/texture quality. Compare against unchanged normal runs using gallery plus routine Home/Bilibili/rotation fluidity, thermal events, GPU faults, memory pressure/live/wired peak and recovery. A one-time cold or still-in-use allocation needs a different approach than a prematurely evicted safe cache entry.

**Current disposition:** backed-memory churn is measured and native synchronous Prepare is real. No existing R42/R43 trace proves which cacheable BO was lost, what evicted it, whether a compatible owner still held it or whether the repeated request was a genuinely different resource. Do not change cache retention, enlarge the pinned pool, reclaim unproven physical memory, or skip Prepare/Complete/fences on these logs alone. The experiment above resolves that missing lifecycle attribution independently of the system presentation work.

## Implemented R45 candidate: exact owned-page word batching

The new `NativeAdrenoOwnedWords.h` removes repeated atomic operations on the same ownership-bitmap word during owned BO creation/release and import alias classification. The measured 4 KiB backing churn gives a concrete reason to optimize these hot visits even independently of Prepare. One masked relaxed atomic read or read-modify-write now covers precisely the pages visited in one consecutive run of that word (including separate physical spans). It never sets a gap bit or uses a non-atomic load/store pair. The original high-bank and low-4-GiB fallback index and clipping remain intact. Contiguous physical spans can be visited a word at a time. A map may still revisit a word later if its spans are out of physical order; there is no scratch allocation or sorting in this path.

The native lifetime is unchanged: owned pages are recorded after the descriptor's successful native `prepare()` and before the BO is adopted/published; they are removed only on the existing release path after device-quiescence checks. An import is itself prepared before its `exclusivePages()` check and cannot legally acquire an alias to an unpublished allocation. `exclusivePages()` still inspects the ownership bits and uses the existing non-exclusive mapping checks if any intersect. There is no new reliance on a partially updated ownership word; distinct owners sharing a word still use atomic RMW, and the reader observes only the requested mask. No Prepare/Complete, fence, zeroing, coherency, memory cap, cache expiry, or alias rule is relaxed.

Real production-helper host tests compare masks against the original scalar oracle over boundary/gap/duplicate/non-page-sized spans and 128 randomized distributions, including concurrent updates to disjoint bits in the same word. A contiguous 128 MiB span needs 512 word visits rather than 32,768 page visits (64x fewer); ordered one-page spans separated by one physical page need 512 rather than 16,384 visits (32x fewer). A local ARM64 `-Oz` synthetic 128 MiB set/clear micro-test (80 cycles per trial, seven paired repetitions alternating order) measured 9.63→0.21 ms contiguous, 9.59→7.34 ms ordered scattered, and 7.72→7.06 ms randomly ordered scattered. These are mechanism checks on the host, not device-frame or phase-time predictions. The actual physical ordering in the previous tablet capture was not recorded.

The real `NativeAdrenoMemory.cpp` host test now covers 12 additional pageable allocation/failure and exact ownership/Prepare/Complete controls, with the XNU host fixture's pageable API and physical segment length semantics updated. The native on-demand SMMU table-page provider test replaces its obsolete contiguous-arena fixture while retaining 34 input-width/TTBR profiles and capacity, descriptor, publication, and ownership refusals. `test_memory`, `test_owned_words`, and `test_smmu_memory` all passed with ASan/UBSan using the production source and real SMMU kit. The pinned arm64e `IOPlatformExpert.cpo.json` record also compiled the isolated candidate at `-Oz`; its 10,588-byte text is 172 bytes above the same-recipe recompiled baseline (10,416 B); the existing R43 archive object is 10,404 B. That small difference means the recompiled baseline is not a byte-identical replacement for the existing image. Preserve the existing baseline and distinguish a same-recipe A/B from a comparison with it. Actual panel/Prepare/scan/finish improvement and the fixed kernel layout gate require the separate device A/B; **this implementation does not eliminate the measured native Prepare churn itself**.


### Real R44 A/B and disposition

The compact word-batching candidate completed the fixed native prelink/layout/ABI gates and booted the same physical tablet at the original 1904×3040, 120 Hz configuration. The old R43 ordinary image and candidate used the same previous plugin and fixed selective GMEM mode; the candidate's recompiled kernel memory object used the pinned `-Oz` recipe. The old archived memory object's text is 12 bytes smaller than the same-source recompile; therefore this is an ordinary-image A/B, not a byte-identical control, and the live app content/allocation count also varied. Both runs completed 24 real panel captures (two repetitions), without GPU health failures.

| Physical observation | R43 fresh control | R44 word-batching |
|---|---:|---:|
| Overall visible intervals ≤10.5ms | 84.17% | 82.65% |
| Strict PASS / FAILED | 6 / 18 | 4 / 20 |
| ≥50ms gaps | 30 | 33 |
| Gallery-open allocation physical spans (two opens) | 581,996 | 554,296 |
| Gallery-open summed native Prepare | 324.880ms | 307.577ms |
| Gallery-open summed post-scan Finish | 9.569ms | 7.100ms |
| Gallery-open Finish normalized by reported spans | 0.01644us | 0.01281us |

The observed post-scan Finish reduction is real in this matched workload (~22% per reported span), consistent with the reduced ownership bitmap operations, but Finish also includes other work. The overall frame result did not improve and Prepare itself is still by far the larger latency; do not promote the candidate to the normal default. An independent compile-time opt-in `ELDEN_BUILD_OWNED_WORDS_FAST=1` / `OWNED_WORDS_FAST=1` (when building the driver from source) preserves the implemented and tested optimization for subsequent A/B. Recompiling the gated sources in both modes produced exact `__text` matches to their corresponding same-recipe scalar/optimized objects, so the default output preserves the previous scalar loop and the opt-in preserves the tested code. The original R43 RAM image was not replaced. Raw local runs: `r44-fixes-baseline-live`, `r44-owned-words-live`.

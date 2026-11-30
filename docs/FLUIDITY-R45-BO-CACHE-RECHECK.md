# R45: opportunistic late backing-cache reuse

## Concrete change

The R43 capture found repeated large native BO allocations rather than just
expensive command recording. The owned-word optimization reduces the work of
some backing operations, but does not eliminate a native allocation. This is
a separate hypothesis: one allocation can miss the cache immediately before
the asynchronous reaper returns a compatible, already fence-complete BO.

The pinned Turnip source calls `darwin_cache_get` once under `retire->lock` in
`darwin_bo_init`. A miss wakes an existing reaper, reserves an IOVA, then calls
`NativeAdrenoMethodBoAlloc`. The reaper may finish an existing retirement
batch between that lookup and the kernel allocation. The 53rd Mesa patch,
`turnip-r45-late-bo-cache-recheck.patch`, adds one optional lookup at this
precise boundary. It does not move a fence or retire a BO itself.

- Default off; `/chosen/elden-bo-cache-recheck=1` selects the experiment via
  `TU_DARWIN_BO_CACHE_RECHECK=1` before loading Turnip.
- Only cacheable classes at least 64 MiB and within the *existing* cache
  budget, with no client-selected IOVA. An actual first miss must observe
  queued retirement/eviction or an already detached worker batch.
- Once **after** successful ordinary VA reservation and **before** native
  BoAlloc, using `pthread_mutex_trylock` exactly once. A busy lock falls
  through immediately. No wait for the worker, additional sweep, or OOM
  relief retry. Skip if the process is draining, stopping or failed, pressure
  generation/TTL epoch has changed, or the existing cache is empty or above
  the hard scan bound of 512 entries.
- The same existing `darwin_cache_get` implementation takes exclusive
  ownership of the compatible cached BO: exact read-only compatibility,
  size class or up to 25% larger, mapping preference and warmest tie-break.
  No new budget, TTL, mapping lease, fence, cache admission or eviction rule.
- A late hit returns **only** the fresh, still unmapped VA reservation using
  its original size before adopting the cached handle/size/IOVA/token. Early
  and late hits then share the original mapping-drop/zeroing/adoption code.
  The VA free uses the existing allocator lock/merge routine, including its
  conservative failure semantics for metadata OOM (lost free range, not
  incorrectly reusable overlapping VA). The new path is not entirely
  lock-free: reclaiming that local reservation can contend on the existing VA
  lock; the optional reaper lookup itself never blocks or waits for retirement.
  All existing unsuccessful lookup and native allocation/relief paths remain.

## Observable acceptance

Existing TUC lookup counters still represent one application cache lookup
per request. The late lookup passes `count_lookup=false`, so only a real
reuse increases the existing hit counter; it never creates a second lookup
or a new periodic log. The independent `tu_darwin_bo_cache_recheck_stats`
export returns two cumulative native-source counters, queries (actual second
scans, not merely arm attempts) and hits. The frontend includes
`TUR query … hit …` in its existing requested telemetry output. No new
sampling cycle is added. A nonzero hit delta is the necessary evidence that
this experiment actually avoided BoAlloc. Query=0 or hit=0 does **not** prove
an improvement or explain the observed Prepare tail.

Run a matched default-off/on comparison with the same signed plugin/Turnip,
same renderer settings and workload, including repeated gallery open and
normal critical UI/scrolling scenarios. Compare `TUR` deltas, native fresh
backing allocation counts/bytes, Prepare tail, app-visible frame intervals,
faults, and retained/cache bytes. Require real avoided allocations and no
stability or flow regression before retaining/enable-by-default decisions.
The change does not lower resolution, frequencies, or synchronization
requirements. Actual improvement remains a device measurement, not a host
test result.

## Build and host verification

- Reconstructed the original touched files at the pinned Mesa commit
  `85fda3b36405bcaea8bffc64aa4f2651dc90770d`, then sequentially ran
  `git apply --check` and `git apply` for the complete 53-patch manifest:
  53/53 passed. The final backend source SHA256 is
  `222518ca5bbaada0a604cb1ebde58a5987c8efe42d6b6be926c1b8e42addc51e`.
- Compiled that actual backend with the saved target iOS27 arm64e compiler
  command; relinked using the R42 link inputs, preserving the R41 adaptive
  command-buffer object and R42 pipeline diagnostics. Candidate native object
  SHA256: `8c1da8423d4b7aa09ac52fa40149f34a680e73df83f1319c98d3fd28db1ca3f1`.
  Unsigned linked dylib SHA256:
  `88fc27c9ee9193f459b88a217c7b04b8a72c574ccaf84c350ffdda5bf7caf185`.
  The bundle was rebuilt with the current plugin/frontend and existing
  qualified bridge. Both cache stats exports and the pipeline diagnostics
  export are present; strict bundle signature verification passed.
- `python3 -B -m unittest discover -s tools -p test_elden_bo_cache_recheck.py -v`
  passes both tests on macOS Clang and Ubuntu 24.04 GCC: the exact policy
  header compiled from the actual patch
  exercises eligibility, all arm and lookup guard permutations, one-shot
  OOM suppression, and a second thread holding the mutex; a separate source
  integration check verifies only one counted lookup, no blocking/trim in
  the late lookup, fresh VA release order, and unchanged shared hit adoption.
  This is policy/integration coverage, not a substitute for native runtime
  fence, pressure, mapping and throughput measurement.

## Device result on November 30

Two RAM boots used the same kernel and signed GPU payload. The chosen
cache-recheck flag selected the control and candidate. Each ran the same
eight UI scenarios twice. The requested Metal telemetry reported three
second scans and zero late hits on the candidate. All 19 candidate samples
reported zero hits. The control reported zero queries and zero hits.

| Measurement | Off | On |
| --- | ---: | ---: |
| Scenarios meeting the frame gate | 2/16 | 3/16 |
| Changed-frame intervals at or below 10.5 ms | 1585/1975 | 1710/2030 |
| Gaps of at least 50 ms | 21 | 19 |
| GPU health counter failures | 0 | 0 |
| Gallery open, new dynamic BOs across both captures | 94 | 67 |
| Gallery open, summed native Prepare time | 325.905 ms | 306.442 ms |
| Gallery open, longest changed-frame interval per repetition | 450.0 / 333.3 ms | 358.3 / 341.7 ms |

The sampled process recorded no allocation avoided by the extra lookup.
The allocation counts and Prepare totals cover all clients, while the scene
and frame counts vary between boots. The frame differences therefore cannot
be attributed to a late cache hit. Keep the flag off in normal builds.
The per-scene evidence is in the local artifact directories
`r45-cache-recheck-off-live` and `r45-cache-recheck-on-live`
(`report.json` and `usb.log`).

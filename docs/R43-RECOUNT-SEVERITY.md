# R43 optional native recount severity diagnostic

This is **an observation-only experiment**, not a new governor or thermal policy. It applies independently after the frozen compact R42 patch. Mode 0 and the normal Mode 1 retain their policy behavior; mode 3 runs Mode 1 with extra shadow accounting only. Mode 2 is still reserved and not implemented. No CPU or GPU OPP, trip threshold, thermal cap, native scheduling hint, urgent UI boost, idle margin, IRQ watchdog or governor cadence is changed.

## R42 evidence: high mismatch rate is not the severity

R42 samples the active sum and native idle time in the same bounded call. Its `mismatch` count means `abs(da + di - elapsed) > previous_read_span + current_read_span`: the bound is the timestamp uncertainty of the two native calls, **not** a 5% or 10% utilization error threshold. Very small differences can count. Active lifetime recount is published at native accounting boundaries, while `recount_processor_usage()` extrapolates an open idle interval to the present. A short active delta may be delayed into the next sample. Signed under-count and catch-up over-count can cancel in aggregate, so neither a high mismatch percentage nor a small aggregate error proves how often a utilization comparison was wrong.

Direct observations from `../../logs/r42-recount-compact-boot/boot_usb.log` and `../../logs/r42-recount-compact-full-ab/usb.log`:

| Window | Valid samples | Mismatch | `(da+di-elapsed)/elapsed` | Aggregate `da/(da+di)` | Aggregate `1-di/elapsed` |
|---|---:|---:|---:|---:|---:|
| Initial boot snapshot | 3,872 | 88.17% | -0.127% | 53.131% | 53.190% |
| Next boot interval | 9,040 | 92.41% | -0.010% | 96.378% | 96.378% |
| Next boot interval | 7,552 | 96.61% | -0.234% | 65.465% | 65.546% |
| Next boot interval | 4,160 | 91.39% | -0.294% | 11.895% | 12.154% |
| Full suite snapshot at `n=211833` (lifetime) | 211,833 | 85.21% | -0.223% | 14.811% | 15.001% |

Full suite adjacent snapshot deltas seen through `n=211833` had mismatch rates 68.58–93.20% and signed aggregate residuals -0.136% to -0.280%. Only seven invalid windows were recorded among those lifetime samples (approximately 0.0033%); the baseline count remains 8. These very small signed residuals justify collecting a distribution, not directly replacing the existing ratio. The logs contain no per-window error magnitudes or cluster-specific decision crossings. Several real Prime thermal events still occur in the R42 suite despite the online-idle epoch fix; that observation neither validates nor refutes an idle-complement policy.

The completed R42 normal A/B compared 30 matched motion scenarios: Mode 0 → 1 panel intervals ≤10.5 ms fell from **88.63% to 86.54%**; Bilibili fell from **91.77% to 85.55%**. The number of ≥50 ms gaps fell from 30 to 23. Across the complete 66-item Mode 1 suite there were 16 PASS, 46 FAIL and 4 INFO. This mixed result does not support a default switch to Mode 1 or demonstrate that accounting changes solve whole-system fluidity. The mainline remains Mode 0, with the existing OPP ladder and thermal/watchdog protection unchanged. The R43 mode is an optional diagnostic only, intended to test which accounting errors really alter inputs before investing in another policy.

The native `recount.c` `recount_processor_run()` updates `rpr_idle_time_mach` before publishing the run-state timestamp. The native `recount_processor_usage()` reads idle lifetime first and the state timestamp second, with no atomic pair or writer-sequencing contract. A simultaneous idle→run transition could briefly pair new lifetime/old idle stamp (double-count) or old lifetime/new run stamp (missed interval). R42 rejects negative/reset and implausible idle deltas and bounds read timing; a rare coherent-looking race can still pass those checks. Low invalid counts do not establish that every retained native idle value is correct. No new lock, synchronous IPI, native accountant write, or scheduler fast-path instrumentation is added by R43.

## Diagnostic implementation and interpretation

Optional patch: `xnu-patches/elden-24b156-r43-recount-severity.patch`. Apply after `elden-24b156-r42-recount-sampling.patch` only on an independent diagnostic build. It is not enabled in the default series. Select `elden-recount-policy=3` for the observation run, or `1` for its same-kernel control. The boot configuration was already 1017/1023 bytes in the R42 build, so this deliberately uses a different value of the existing argument rather than adding a long argument name. Value 2 remains reserved for a separately justified policy trial.

For each **valid** R42 window, derive both endpoints of the possible elapsed interval from the two read brackets `elapsed ± slack`. Calculate `floor(100 * (elapsed - idle) / elapsed)` at those endpoints, clipped to 0 when idle exceeds the lower bound. Choose the point in that percentage interval nearest the actual Mode 1 ratio. This measures the smallest possible integer disagreement under the timestamp bound, assuming the native idle value is internally credible; it is not a claim that the wall estimate is perfect. Reject overly wide/overflowing/implausible windows and fall back to the actual ratio for shadow reduction. Do not consider baseline/reset/offline/invalid samples as demand observations. No computed shadow percentage is fed into the real governor.

At the existing governor log points only, `ELDEN-RECOUNT-SEVERITY` emits one row per physical clock domain (`c=0` NCC0, `c=1` Prime):

| Field | Meaning |
|---|---|
| `n` / `unknown` | R42-valid windows considered / windows for which a bounded wall estimate could not be formed. |
| `g5`, `g10`, `up5` | Known windows whose minimum difference is at least 5 or 10 percentage points, and of `g5` those where the shadow value is greater than the real ratio (`g5-up5` is the opposite direction). |
| `cross`, `cross5` | Potential per-core comparison threshold crossing, with `cross5` additionally requiring ≥5 pp disagreement. Applies CPU0's existing housekeeping suppression and the exact maximum comparator thresholds used by each cluster. |
| `raw25`, `heavy` | Crossing the raw 25% recent-busy input, or effective 60% (NCC0) / 70% (Prime) count threshold. Raw 25% crossing is not necessarily a changed actual 80 ms busy mask. |
| `ticks` | Completed governor sample-loop iterations. |
| `countTick`, `maxTick` | Iterations where the shadow aggregate cluster busy or heavy count differs from the actual input, or where the aggregate cluster maximum lies in a different actual comparison-threshold band (not simply a changed max value). |

The shadow reduction mirrors the actual per-core filtering still used by the real Mode 1 loop. `countTick` / `maxTick` confirm that a **current** governor input can differ, rather than falsely assigning importance to a non-max core crossing an irrelevant threshold. They do not simulate timer histories, UI hints, thermal caps, recommendation masks or firmware overrides; a difference is not proof of a changed requested or actual OPP.

Counters are cumulative across the current governor run. The existing periodic USB output is infrequent; no per-window log is emitted. Read retained logs offline:

```bash
python3 tools/elden_recount_severity.py path/to/usb.log --json
```

The parser computes adjacent-counter snapshot deltas, separates counter resets, deduplicates identical captures, ignores unterminated tail rows from an active USB writer, and marks internally inconsistent snapshots instead of emitting invalid rates. The initial retained row is a lifetime snapshot and may include boot activity; do not confuse it with the measured test interval. For `g5/g10/cross/...`, use `(n-unknown)` as denominator; for `countTick/maxTick`, use `ticks`. R42 aggregate rates remain signed/cancellable.

## Verified build budget and host tests

Three checks use the actual patch source (not a second reimplementation):

- Applying the R43 patch to an isolated R42 console source produces the exact C source/header used in compilation.
- `python3 -m unittest tools.test_elden_recount_policy tools.test_elden_recount_severity` passes four tests, including original epoch/retention tests, exhaustive small-window percentage bound checks, 5/10 pp boundaries, invalid/overflow windows, CPU0 suppression, cluster max/threshold reductions, and log parser reset/duplicate/denominator cases.
- Compile the console only with the actual XNU `DEVELOPMENT_ARM64_BCM2837` compile command in a private output directory. R42 `__text=51,892`, R43 `__text=53,188` (**+1,296 bytes**). This is an object-level measurement, not a claim that the final image already passed layout verification.

The real R42 compact/source-normal embedded kernel `__TEXT_EXEC` ends its last used section at `0xb8f444` relative to segment start; the existing `0xb90000` gate leaves 3,004 bytes before alignment. The isolated R43 diagnostic should consume about 1,296 of those bytes, leaving approximately 1,708 bytes, subject to final link alignment/gate. The independent R42 stage-trace build has only 732 bytes remaining (section end `0xb8fd24`), so do **not** combine those optional diagnostics unless compacted and the original gate passes. No gate is modified or bypassed.

## Device experiment before any accounting policy trial

First perform a same-image Mode 1 vs Mode 3 control to quantify observer overhead. In matched repeated runs, capture idle Home, light Home motion, Bilibili feed swipes, Bilibili clip opening or recording only in their separate workload, and recovery, with the existing R42 thermal/UI settings, same temperature range and actual panel metrics. Bracket each workload by native counter snapshots. Compare the rates above per cluster and phase together with actual `ELDEN-THERMAL` sensor/OPP/util events, high-tier dwell, IRQ/SCMI activity and missed panel frames. A high mismatch count without substantial robust percentage disagreement/crossings is insufficient to justify changing the ratio. If ≥5/10 pp disagreement and actual aggregate input differences are substantial and reproducible, then a separate optional Mode 2 experiment can be considered with explicit native idle-read validation. It would still need repeated A/B, no change to existing OPP/thermal/watchdog protection, full urgent UI paths, and no default switch based solely on these shadow counters.

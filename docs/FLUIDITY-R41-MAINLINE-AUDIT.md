# R41 mainline motion gate — actual device

R41 integrates the optional native Turnip safe-shape adaptive mode, the R40 experimental screen-on idle policy, bounded large-BO provenance and low-burst diagnostic table transport. The normal RAM image uses `LINEAR_GMEM=2`, `UI_POWER_POLICY=1`, table/pass/allocation diagnostics off, the original 1904×3040 panel, 256 MiB pool, and the same validated Wi-Fi input. The later media diagnostics/source-only tools are independent, not part of this image. Neither optional mode is the release default.

## Matched normal motion suite

All 66 captures (33 scenes ×2) completed: 18 PASS, 44 FAIL, 4 INFO. The hardware reported zero missing panel samples and zero measured GPU/SMMU/display health-counter failures. There was one A-B-A detection each in Control Center opening and Settings stress; this alone is not proof of a pixel error and needs visual regression testing.

| Matched group | R39 SYSMEM | R40 selected GMEM | R41 adaptive + idle experiment |
|---|---:|---:|---:|
| Core non-rotation (28) ≤10.5 ms | 89.39% | 88.21% | 87.90% |
| Core non-rotation ≥50 ms gaps | 19 | 20 | 18 |
| Original core rotation (8) ≤10.5 ms | 84.51% | 84.36% | 84.81% |
| All core rotation (14) ≥50 ms gaps | 14 | 15 | 23 |
| Wallpaper motion (10) ≤10.5 ms | 75.60% | 74.84% | 74.31% |
| Wallpaper ≥50 ms gaps | 24 | 17 | 23 |
| Bilibili mixed-suite (10) ≤10.5 ms | — | 87.77% | 87.88% |
| Bilibili mixed-suite ≥50 ms gaps | — | 0 | 5 |

Home sustained stress remained 99.6–100%; Settings sustained scroll 98.1–99.2%; Bilibili stress 85.8–91.3%. Different initial cache state/content/temperature confound small differences. The image is **not an overall 120 Hz improvement or release candidate**, particularly for rotation tails. Keep the tested R40 mode-1 image available; isolate the adaptive mode and idle policy rather than silently promote both. A normal image with the same R41 binary and mode-1 flag is also retained for A/B. See `FLUIDITY-R40-COMPOSITOR-ADAPTIVE.md`, `FLUIDITY-MEMORY-TRACE.md`, `FLUIDITY-THERMAL-AUDIT.md`, and `IRQ-LATENCY-AUDIT.md` for the related diagnosis. The diagnostic mode is a separate RAM image.

The separate R41 adaptive diagnostic image completed 34 captures (11 PASS, 23 FAIL, no panic or measured GPU/SMMU/display-health failure). It recorded 19,644 eligible safe memoryless GMEM selections and **zero native-autotuner GMEM or SYSMEM decisions**. Thus mode 2 did not exercise its distinctive native tuner behavior in this workload; it cannot explain a new performance benefit and is not promoted. Before/after read-only `irqstat` snapshots found maximum observed IRQ-disabled time 51 → 83 us, hard IRQ handler time 27 → 43 us, zero >=300 us spikes/zero panics, with the 625 us watchdog unchanged. The mode and idle policy differ from the earlier crashing SYSMEM diagnostics, so this is a stable run, not proof that the underlying native scheduler panic is solved.

R42 retains the tested mode-1 GMEM path and isolates the native recount epoch fix and heavy-scene display-stage trace. Integrating every diagnostic at once exceeded the actual prelink `__TEXT_EXEC` limit by a few KiB (16 KiB aligned segment); no limit was bypassed. Compact recount and standalone compact display/media diagnostic images separately passed the original full build gates. The complete guarded repository-source normal build also passed the original kernel size, 55-kext prelink and IOGPUFamily ABI gates: it contains the recount and SKU rows, but **does not contain** `ELDEN-STAGE2`, `ELDEN-VIDEO-START` or `ELDEN-COVER` diagnostic marker strings. These larger diagnostic families now compile only for the explicitly selected diagnostic builder flags, so the normal source build is not permanently enlarged by dormant tracing. The user-facing motion test is still the release gate.

The bounded allocation trace precisely matched three same-thread backboardd FP16 texture requests to actual backing BOs: 2944×3072 (69.28 MiB requested → 80 MiB BO, Prepare 17.35 ms), 3328×3392 (86.49→96 MiB, 20.04 ms), and 3712×3712 (105.58→112 MiB, 23.38 ms). Two 64 MiB samples remained unattributed. The native HEIC gallery and gold preview/cancel were visually verified; dynamic live BO usage 554→1242→864 MiB before/preview/after return+idle, peak 1564 MiB. The old 192 MiB event was not reproduced in this capture. These data constrain a future allocator-reuse experiment; don't claim it was matched to a heap or solve it by lowering texture resolution. `FLUIDITY-MEMORY-CAPACITY.md` separately reconciles the exact 14.1187 GiB XNU-managed capacity with physical 16 GiB.

R41 standby for 60 s exercised native PSCI SS3 (39,722 summed core-ms), panel sleep/wake and postwake Home stress, and Wi-Fi ping/health passed with no GPU health-counter errors. Firmware AOSS/CXSD/DDR collapse was not proven. The independent native-system-sleep run refused to start because actual `/defaults/sleep-disabled=1`; no force or existing configuration change was applied. See `DEEP-SLEEP-R40-AUDIT.md` for a separately cloned native-allowed payload experiment.

## Actual Bilibili video-start observation (not 120 Hz scrolling)

A real recommendation-feed card opened a native H.264 1920x1080 `videocodecd` session. A first open and immediate reopen of the same video were captured with `tools/elden_video_start.py`; the actual moving player and return to the same card were visually confirmed. The script uses whole-panel MISR signatures and approximate tap origin, so page transition/overlay activity can contaminate the measurements and encoded video FPS was not independently verified. Both reports remain **OBSERVATION_ONLY**.

| Relative window | First open visible picture Hz | Warm reopen visible picture Hz |
|---|---:|---:|
| 0–0.5 s | 0 | 20 |
| 0.5–1.0 s | 44 | 88 |
| 1.0–1.5 s | 6 | 16 |
| 1.5–2.0 s | 28 | 18 |
| Established playback capture | 31.74 | 31.74 |

The warm reopen reproduces the reported irregular early playback followed by regular motion, so a simple cold-network explanation is insufficient. Existing logs show native `dsta`, first `dfrm`, initial `Dbuf` requests, then `Demt`; no logged >=250 ms `Demt` timeout in these particular normal captures. That does not rule out shorter surface/decoder/handoff jitter. The opt-in exact phase timing in `BILIBILI-VIDEO-START-TEST.md` is compiled at source/isolated-object level but needs a new integrated media-diagnostic image and repeat. Preserve native playback timing and source frame cadence; do not force 120 fps video.

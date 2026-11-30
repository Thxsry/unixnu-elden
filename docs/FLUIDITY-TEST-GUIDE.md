# Elden fluidity regression suite (120 Hz)

`tools/elden_fluidity.py` measures the actual panel's two hardware MISR signatures, rather than interpreting VSync IRQ cadence or GPU conformance test passes as animation smoothness. It uses the existing USB console `panel-frames`, `present-stats`, and HID test commands. It does not install apps, capture private screenshots, change persistent configuration, or flash partitions.

## Run on a live tablet

With the tablet awake, unlocked and on the Home Screen, close any other USB console reader. Start with the same orientation, application state, brightness, battery/charging condition, and thermal state for each build. The default suite exercises idle Home, page swipes in both directions, consecutive swipes, Spotlight, Notification Center, Control Center and four sensor orientations. The Settings suite requires the Settings icon in the first row/first column of the first Home Screen page (or pass the verified normalized `--settings-tap X Y` coordinates; otherwise skip it). A non-moving scene is reported as **INCONCLUSIVE**, not PASS.

```bash
python3 -B tools/elden_fluidity.py --out /path/to/baseline --repeat 3 --settings
# After RAM-booting the candidate and allowing the same warm-up:
python3 -B tools/elden_fluidity.py --out /path/to/candidate --repeat 3 --settings \
  --compare-baseline /path/to/baseline/report.json
```

Specify `--only home-page-next,home-page-prev,notification-open,notification-close` to run a selected subset, `--device` to select the serial port, or `--no-stats` to capture just panel signatures. An output directory must not already exist. Tests return nonzero for failed, incomplete or insufficient active motion samples; idle is informational. `--analyse` reprocesses saved scenario logs without touching hardware:

```bash
python3 -B tools/elden_fluidity.py --analyse /path/to/candidate --out /path/to/reanalysis
```

## Evidence and interpretation

- `usb.log`: complete serial byte stream from the run; one `scenario-*.log` per capture records the 2.6-second hardware panel measurement and presentation report. Keep raw logs outside the source repository.
- `report.json`, `REPORT.md`: fixed, identical per-scenario post-input time windows for A/B evaluation, with full capture results also retained in JSON. The actual hardware refresh cadence is estimated from elapsed timestamp / frame counter change. A new visible picture is detected by a change in either panel CRC across consecutive samples. Identical frames do not count as motion.
- All positive intervals between changed pictures within the window contribute to nearest-rank P50/P95/P99, maximum gap, effective rate and estimated lost 120 Hz refresh opportunities. No 50 ms or 200 ms censoring. Idle without change at the edges is not counted as a drop between changed pictures; initial response and the fixed 333 ms swipe window are reported independently. Static or unexpectedly short sequences cannot pass a motion test. A scenario ending before the configured window can contain idle redraws, so examine both gesture and full-window metrics.
- `panel_missing_samples` and `panel_coverage` report sample loss separately (never assume unsampled pictures are identical). Below 95% continuity or insufficient capture duration is inconclusive. Hardware refresh is reported separately from content cadence.
- For swipes the kernel `hid-acceptedUs` anchors the gesture window; the first-change measurement is therefore an input-to-visible-change proxy, not a touch-controller electrical-to-photon measurement. Other gestures use the approximate command time relative to capture start.
- Swap telemetry is deduplicated by sequence, has its own GPU/flip/latch percentiles, and is deliberately not a substitute for panel capture. Counter deltas expose heavy pacing, waits, overruns, replays, and GPU recovery/faults. Counter decreases indicate a reset or unavailable comparison.
- The current target gate for active 120 Hz content is >=90% intervals <=10.5 ms, >=100 effective Hz, no >=50 ms gap, with at least 12 intervals. This is a strict experiment gate, not a promise that all iPadOS animations are designed for 120 FPS. Record appropriate workload expectations for rotation and video separately.
- `COMPARISON.md` / `comparison.json`: per-matching-scenario A/B smooth interval percentage-point changes, P99 deltas, and severe hitch counts. Evaluate multiple repetitions and inspect regressions instead of selecting a single favorable result.

## Host tests and code policy

```bash
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tools -p 'test_elden_fluidity.py' -v
c++ -std=c++17 -Wall -Wextra -Werror -Idrivers/adreno830 \
  drivers/adreno830/tests/test_pacing.cpp -o /tmp/elden-pacing-test
/tmp/elden-pacing-test
```

The pacing policy test checks visible-heavy interval and admission bounds, rotation behavior and animation expiry. It does not emulate the silicon; real panel and GPU counters are still required. The Level-0 RB1/RB0 ordering and mandatory resource/fence waits remain in place. Do not disable ordering or thermal protections just to improve a benchmark.

## GPU memory, pass attribution and Wi-Fi

For the diagnosis build, enable `elden-metal-table=2` and `elden-pass-trace=1` in `/chosen`. These add measurement overhead and are not the production smoothness configuration. The table now prioritizes memory pool, cache, renderer, pass timing and frame-gap rows together. Analyse the result with:

```bash
python3 -B tools/elden_gpu_profile.py /path/to/capture --out /path/to/profile
python3 -B tools/elden_wifi_check.py --boot-log /path/to/boot_usb.log --out /path/to/wifi.json
```

The GPU profiler reports cumulative allocation/BO pool and pass counters, plus timestamp-matched frame-gap records and estimated GPU/producer/display attribution for panel hitches. The latter is a timing heuristic, not proof of a specific source line. The distinction matters: a full-screen pass that takes 7 ms on GPU combined with two more passes cannot meet an 8.33 ms frame budget regardless of panel refresh; a producer gap with no GPU work on the timeline needs a different fix. The kernel `ELDEN-A830-MEM-PHASE` row separates pageable BO descriptor creation, wiring, physical-segment enumeration and finishing costs. The `IMT` row measures background IOSurface-cache maintenance.

`--wallpaper` adds native lock-screen wake/rotation/unlock captures without changing the selected wallpaper. Run a separate visual check of the stationary portrait and landscape result; MISR transitions detect visible picture changes but do not prove image fidelity across all HEIC assets or gallery selections.

Use the already-authorized native AppSync screenshot path (`tools/elden-apps.py --shot`) for visual-quality/thumbnail/wallpaper-detail inspection. The actual tablet screenshot is 1904×3040; USB `elden-usb-shot.py --div 4` produces a 476×760 quick locator and `--div 2` a 952×1520 fallback. Those are capture downsampling only, **not** a change to the renderer or panel resolution. Do not judge fine typography, seams, HEIC depth or poster covers from the downsampled locator alone. Keep screenshots outside timed motion/power captures and don't commit the owner's screen images.

`--bilibili` adds the installed Bilibili iPad recommendation-feed workload. It opens the dock icon after returning Home and waits eight seconds for content, then measures downward and upward gestures, alternating continuous scroll, four forward swipes through new cards, and four reverse swipes. The icon position can be overridden with `--bilibili-tap X Y` and the initial load wait with `--bilibili-settle SECONDS`. **Verify the actual recommendation feed on the device** (no app launch is inferred merely from an input acknowledgement); compare visual screenshots before and after the gestures outside the measured capture. Live content and network cache vary between runs, so repeat both the warmed back-and-forth and forward-list workloads. Do not substitute Safari, a synthetic list, autoplay video, or a static screenshot for this test.

```bash
python3 -B tools/elden_fluidity.py --out /path/to/bili-run --bilibili \
  --only bilibili-scroll-down,bilibili-scroll-up,bilibili-scroll-stress,bilibili-scroll-forward,bilibili-scroll-back \
  --repeat 3
python3 -B tools/elden_gpu_profile.py /path/to/bili-run --out /path/to/bili-profile
```

Each 120 Hz synthetic swipe reports the actual delivered/skipped touch points and maximum inter-point gap. The JSON records all drag windows, not just the first swipe, along with per-scene cumulative BO allocation/Prepare deltas. The GPU profile separates swap validation-to-fence, fence-to-flip, flip-to-latch and the next arrival relative to the previous latch; this avoids equating a late display deadline with slow shader execution. The new encoder queue telemetry `EQ` records actual semaphore wakeups and drains when `elden-metal-table=2` is enabled.

The Wi-Fi check requires evidence of association and DHCP plus 30 successful LAN pings and ten successful device health requests for a live PASS. The host address is obtained from the originating tablet's serial log or explicitly specified; it does not scan for devices. Run once idle and once during a repeated UI gesture workload, then after sleep/wake. A working DHCP lease alone is not a Wi-Fi stability verdict.

For a staged build that overrides the Wi-Fi archive, pin both `ELDEN_WIFI_ARCHIVE` and `ELDEN_WIFI_ARCHIVE_SHA256` (or the optional local TOML entries). `verify_wifi_stage.py` rejects an archive hash mismatch or a staged board adapter that differs from the checkout instead of silently mixing experimental and production Wi-Fi inputs.

The selective linear-GMEM experiment is **opt-in** (`LINEAR_GMEM=1` when packing, `/chosen/elden-linear-gmem=1`). It preserves the existing SYSMEM path by default. The experiment only selects GMEM for compositor passes with padded linear colour attachments and transient work; it must be compared with the default path for both frame time and visible image correctness before production promotion. No thermal or resource-ordering protection is disabled.

`LINEAR_GMEM=2` independently enables the optional safe-shape native-autotuner experiment. Unbacked memoryless attachment work remains GMEM; compatible eligible backed passes can use native Turnip mode decisions. See `FLUIDITY-R40-COMPOSITOR-ADAPTIVE.md` and the `LG` diagnostics. The release default remains `0`; neither a faster pass nor an unused tuner counter proves an end-to-end improvement.

`ALLOC_DIAG=1` enables limited large-resource attribution without full GPU pass tracing; see `FLUIDITY-MEMORY-TRACE.md`. `tools/elden_irq_profile.py` separately records native interrupt-disabled and IRQ-handler timing and parses panic stacks against the exact kernel UUID. The paced diagnostic table keeps the same content while reducing consecutive IOKit marker RPC burst size; it is not by itself a fix for native scheduler latency.

Screen-on thermal and C-state behavior uses `tools/elden_thermal.py` with read-only phase boundaries and no per-frame telemetry stream. The `UI_POWER_POLICY=1` experiment preserves the original OPP ceilings and temperature trip rules, allowing existing C4 idle only on otherwise idle cores with an adequate timer margin. See `FLUIDITY-THERMAL-AUDIT.md` for actual comparison and limitations. The independent deep sleep script (`elden_deepsleep.py`) and native media diagnostics are separate gates in `FLUIDITY-ROADMAP.md`; completing those does not replace the main 120 Hz motion suite.

For a 16 GiB development unit, `A830_POOL_MIB=512` is a separate hybrid-pool experiment (the default remains 256 MiB; the kernel's best-effort reservation may fall back to a smaller size). Compare actual `mib=`, `fallback=`, dynamic `prep-us/max-prep`, GPU memory pressure and boot stability before changing the default. A larger pool reduces page-wiring churn only if the workload reuses it; it is not a general fix for compositor shader cost.

The native wallpaper gallery adapter now returns a real error on missing-descriptor / local-provider timeout instead of a successful empty `nil` layout, and refreshes its provider/descriptor snapshot. A bounded test-only `hid hold x y ms` command (250–1500 ms) can open the lock-screen wallpaper gallery without replacing the wallpaper. The macOS host mock exercises stock success, local fallback success and both timeout paths; use a RAM-boot candidate to inspect actual gallery content and previews.

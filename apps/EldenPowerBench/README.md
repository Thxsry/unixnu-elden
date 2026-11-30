# Native Power Bench

An independent, foreground-only iPad test app for reproducible **daily-use** power and thermal comparisons. The actual Bilibili app, system UI, HEIC, recording and sleep/wake regressions remain separate and must not be replaced by this synthetic workload. This app uses stock UIKit, Metal and AVFoundation, does not change CPU/GPU OPPs, thermal policy, device brightness, resolution, clocks, driver completion, or resource lifecycle, and has no network or user-media permissions.

## Build and run

On a Mac with an iPhoneOS SDK, Metal toolchain and ffmpeg/ffprobe:

    python3 -B apps/EldenPowerBench/build.py --out /path/to/EldenPowerBench.ipa

The builder compiles Objective-C (arm64), compiles the original Metal shaders to a metallib, generates a local H.264 1920×1080 30 fps, 65 s test-pattern clip (no input media or audio), verifies its tracks with ffprobe, and verifies the app signature. It does not install anything or alter external staging. The IPA includes the clip SHA-256 and exact workload parameters in workload.json. Use the **same IPA / clip hash** for both A and B: different encoder/toolchain versions (or encoder threading decisions) can produce different compressed bytes from the same source pattern.

Install via the tablet owner's existing authorized development app-install path, then open **Power Bench**. It has a mode selector, 15/30/60-second duration selector, explicit Start/Stop, static status text during measurement, and a DONE result. The app holds the display awake only while an explicitly requested run is active using the public app idleTimerDisabled property, and restores the old setting. It stops when it loses foreground or native thermal state becomes Critical. CPU workers and scroll/Metal submission also observe their own elapsed-time deadline. GPU work is drained through actual native completion callbacks; a missing callback produces a drain-timeout status, not a fake completion.

| Mode | Native workload | Result to check |
|---|---|---|
| Static | Fixed UIKit text/list cells; no repeating app timer | DONE, selected duration |
| UI scroll | Reusable UIKit list with original Chinese and Latin text, native display link chooses cadence, deterministic 900 pt/s motion bouncing at list ends | nonzero actual scroll callback count (not panel FPS) |
| CPU 1 | One ordinary user-initiated worker, deterministic 32×32 floating-point matrix blocks | positive matrix block count and checksum |
| CPU 4 | Same work on four native queue workers (not a CPU affinity/frequency change) | positive blocks and checksum; compare throughput as well as power |
| Metal | Native MTKView, requested 60 fps drawing, actual full drawable, original 256×256 texture and ordinary three-sample fragment shader | submitted/completed command-buffer counts and errors 0; compare achieved work/s, not just requested rate |
| Video | Native local AVPlayer/AVPlayerLayer H.264 1080p30, no network or clip loop during timed run | actual media time near elapsed runtime, no stalls/errors; 30 fps is intentional, not a 120 fps motion gate |

## Matched screen-on measurement

For each image/workload, record starting CPU/GPU/battery temperature, battery SOC, connector supply state, device orientation, actual brightness and room conditions. Keep these comparable. Start each run from a cool settled device; avoid chaining hot CPU/GPU runs without recovery. Use identical app version/hash, selected duration, measurement window, display content, and charging/USB-PD conditions. Use 60 s for useful sampling coverage, repeat at least three times, and compare both power readings and actual work performed. 15 s is primarily a functional smoke test.

1. Open the app, select mode and 60 s, wait for pre-run content to settle. For Metal make sure the mode is available; for Video ensure the local player has loaded. Verify the Start button location on the actual tablet and normalize coordinates to the existing HID tap 0..32767 space.
2. Run the following using the single exclusive USB reader. The command sends Start once, excludes the warm-up/tail, samples the driver via read-only batt requests every 5 s, and queries SCMI/PSCI at boundaries. Optional native GPU present-stats is read **only outside** the power window (it can add substantial observer/USB work).

    python3 -B tools/elden_power.py capture --out /path/to/static-run \
      --mode static --duration 60 --start-tap X Y --gpu-boundaries

Change mode to ui-scroll, cpu-1, cpu-4, metal-60 or video-1080p30. For Video add --warmup 10 (or longer, within the bounded option) because native seek preparation is not the timed player run. The capture window is anchored to Start input acknowledgement, not a guessed application timestamp. Inspect the app's DONE status after completion (no screenshot requests during the measurement window), record its actual start/end, mode, duration, reason, and result counts. A delayed start outside the warm-up, early stop, unsupported API, native thermal abort, GPU drain timeout, playback failures, or incomplete capture is not a valid successful run. Capture JSON intentionally marks app completion as unverified until that visual/log check.

3. Check REPORT.md and report.json, preserving the raw USB log and samples. Legacy logs without host timing can also be described offline:

    python3 -B tools/elden_power.py analyse /path/to/usb.log --out /path/to/power-report

## Power evidence and limitations

* The qualified driver's aggregate ma is **positive charging / negative discharge** (see BatterySnapshot.c), not the raw per-FG sign. Reject unsettled gauge (gate!=0), stale, invalid or contradictory samples. Deduplicate same gauge cycle; never integrate across reboot/reset.
* USB mV×mA is **connector input W**, not SoC or whole-device load W. USB may simultaneously supply the device and charge the battery, or the battery may supplement USB input. The tool separately lists USB battery-neutral, USB charging, USB supplemental battery-discharge, battery-only and other external states. It never uses absolute value to obscure USB current direction.
* Only truly unplugged battery-only valid readings (ext=0, usb_on=0, no net charging) yield a battery-terminal discharge W measurement. Do not estimate power from SOC or remaining-percent while charging. The app/current USB console connection itself requires attention to external input; for unplugged experiments use an already authorized separate non-power telemetry path or independent energy instrumentation and ensure it does not wake the workload. A calibrated external inline meter measures connector input under the same supply, not internal component power.
* Time-integrated results use only consecutive, valid, same-state timestamped samples, with gaps and reset detection. No extrapolation over unobserved intervals. Coverage is explicit; a metric is only marked representative when at least three valid intervals cover at least 75% of the requested window with no gauge-cycle reset. Legacy untimed logs get sample distributions, **not** duration, energy or inferred coverage.
* Native CPU/GPU frequencies and temperatures are sampled, not continuous residency histories. CPU thermal trips, GPU submits/retire/faults and per-core PSCI counters are preserved as monotonic deltas without resetting. Boundary deltas include setup/settle time; do not claim exact in-window cycle/idle fractions from them. Deep-sleep measurement is a separate no-interference sleep/wake procedure.

The tool is offline-host-tested and the IPA is compiler/metadata/signature-verified. Runtime app playback, rendering, completion and real-device power captures still require the owner's actual tablet.

# Native video playback startup pacing — R41 diagnostic

## What is open

The reported defect is **moving playback that stutters for approximately the first 1–2 seconds of video open, then becomes smooth**, not a frozen app. Feed scrolling and decoder completion are not enough to establish movie playback cadence. A 24 fps movie legitimately repeats each picture for five refreshes on a 120 Hz panel; 30 fps for four, 60 fps for two. On a 60 Hz panel, 24 fps naturally alternates two and three refreshes. Do not apply the feed's ≤10.5 ms criterion to movie pictures.

Historical hardware logs provide useful leads, not a reproduction of this exact R40 symptom:

- The Root-407 `usb.log` and its `bili/01-open.jpg`, `02-play.jpg`, `03-play-later.jpg` show actual Bilibili startup through `videocodecd`. The 1080×1920 HEVC session received an IDR, required 11 initial guest IOSurfaces at first PSC (`fwMin=9`), and emitted frame 1. A later `Dbuf` failure was logged; the available log is untimestamped at those boundaries.
- Root-409 logged `Demt` frame 7 timeout at 2007 ms followed by a `Dbuf` timeout at 2004 ms. This is a specific **guest delivery/replenishment** bottleneck in an old run, not proof of the current video startup defect. Root-423 had a 371 ms replied `Demt` at frame 7 and subsequently emitted >600 frames. These examples motivate measuring native handoff RTT rather than assuming GPU execution caused the stutter.
- R38e's old Bilibili feed/UX trace includes *preceding* Photos playback sessions, and hardware decoder enumeration by Bilibili, not a timestamped test of video opening. Do not attribute those Photos decoder frames to Bilibili.
- Current source `EldenIris24B156.cpp:handleFirstPsc` first requests `fwMin+2` guest surfaces (minimum six, maximum 16), configures output format/layout, allocates/replaces decoder internal buffers, waits for RAW START acknowledgment then queues output buffers. Each decoded output goes through surface preparation and native `VTDecoderSessionEmitDecodedFrame` (`Demt` reply). Existing normal telemetry reports only selected frame IDs and `Demt` stalls of ≥250 ms, which misses subtle 16–60 ms startup pacing defects. The current runtime PM code has real `dt` values; a previous observed encoder resume of approximately 2.7 ms is not evidence of the latency of every playback open. Existing record and steady decode conformance do not validate startup cadence.

## Opt-in driver diagnostics (no behavior change)

The diagnostic requires two opt-ins: compile the separate diagnostic image with **`ELDEN_BUILD_MEDIA_DIAG=1`** (the release builder selects it for `IRIS_START_DIAG=1`), then enable **`elden-iris-startdiag=1`** on that image at boot. Normal images omit all added diagnostic code/state and ignore the boot flag; setting the boot flag alone does not enable tracing. The runtime flag is independent of `elden-iris-coverdiag=1`; do not enable verbose guest protocol dumps. Build `drivers/iris-vpu/EldenVideoToolboxPV.cpp`, `drivers/iris-vpu/EldenIris24B156/EldenIris24B156.cpp` and the shared `EldenIrisDecode.h` together with the same compile flag (the diagnostic numerical HFI session ID accessor links both files). No VT timestamps/flags, output ordering, queue limits, formats, frequencies, power thresholds, ownership or normal frame callback behavior are changed. The diagnostic does not print payloads, UUIDs, IOSurface addresses, personal media content or URLs.

Each `ELDEN-VIDEO-START` record uses monotonic device microseconds on the same clock as `ELDEN-PANEL-FRAMES`. `sid` is a real numerical HFI session, not a pointer. The trace is bounded to initial startup and the first 120 input/output/guest-surface operations per decoder open. Normal-build measurements without this flag are the primary cadence comparison; repeat with the flag for attribution because serial logging can perturb timing.

| Trace | Meaning |
|---|---|
| `vt-start` | Dsta request, actual start opening Iris (after any prior session teardown/eviction), open completion, host reply preparation |
| `vt-input` | Initial eight and every 16th compressed frame request/queue-return, plus initial failures; ordinal/flags/held reply count |
| `iris-psc` | First PSC, serial guest `Dbuf` phase, internal buffers, RAW start ack, raw output queue completion |
| `vt-dbuf` | First 16 guest surface requests plus slow/failed (≥16 ms) replenishments within first 120; positive RTT is actual guest round-trip, not DPB time |
| `iris-output` | Initial/sample output firmware message received, worker scheduled, surface ready for callback; timestamp captured with no printf while the lock is held. Bounded to first eight and every eighth hardware output plus slow surface/worker paths (≥16 ms) in first 120 RAW completions |
| `vt-output` | Each first 120 emitted frames: original request time from its outstanding-entry record, surface ready, guest reply time, RTT, reply reason/status, remaining outstanding. Successful `Demt` means accepted native VT callback, not a guaranteed visible refresh |

This distinguishes delayed compressed input (network/app preparation), cold hardware open, initial surface pool/DPB startup, hardware-to-worker delays and native guest enqueue/dequeue latency. Sparse GPU/CPU/Wi-Fi samples and before/after allocator/presentation counters provide context only; correlate actual device timestamps rather than extrapolating periodic clock logs. A slow `Demt` after the frame is ready points at the native consumer pipeline, not VPU execution. Do not eliminate native callback barriers or force a fabricated first frame.

## Real-device test instructions

Only one host process may open the USB device at a time. The script takes explicit tap coordinates (0…32767), an identified source rate if known, and a local non-sensitive label. It **does not install apps, clear caches, alter playback configuration, download media or click arbitrary cards**. Manually verify one Bilibili video card (test a known moving clip, not still slideshow), keep the app in the desired orientation, disable animated danmaku/overlays as appropriate using native app controls beforehand, and keep surrounding UI static. The script leaves the player visible for verification. If the player has unavoidable animated UI, use observation-only and corroborate with a local moving control video; whole-screen MISR cannot distinguish video pixels from comments/overlays.

Run the same quality/source clip on the normal candidate, at least three first opens after idle and three reopens with realistic warm content. Record cache state as `cold`/`warm`/`unknown` from what the operator actually controls; this is not proof of network/CDN buffering state. Do not flush data or caches, and do not compare unrelated videos/qualities. Include both landscape and portrait when applicable, and choose a known native local video control to separate network/app startup from hardware. In an unfamiliar card, capture before/after screenshots **outside** the timing windows to verify the actual clip and source/native FPS. Use the app's actual source rate (e.g. confirmed 30 or 60 fps), not the display refresh or a quality label if the stream's actual FPS is unknown.

```sh
# Already on the chosen recommendation card. Set X/Y to the verified card.
python3 -B tools/elden_video_start.py --tap X Y --fps 30 \
  --content-label test-clip-a-1080p --cache-state cold --out /tmp/elden-video-start-a
# Reopen same video manually for matched warm condition; repeat prior command
# with another output directory and --cache-state warm.
# Normal candidate does not need startdiag=1; this records visible observations.
```

The script begins the physical-panel capture, waits 150 ms, taps the card, stores 2.6 s startup MISR samples, waits 1.5 s (configurable `--settle`, can be zero), then captures 2.6 s established playback. It does not send Home/back or stop playback during a measured window. `present-stats` are sampled immediately before/after, never on critical startup; optionally use `--no-stats` for the lowest disturbance. The two separate captures have an **unobserved gap**, so no exact timing is inferred across it. If the movie appears late and less than two seconds after first native ready fit in the first capture, the startup cadence cannot be certified by this capture; preserve the latency evidence and report incomplete, do not pass by treating idle/loading as motion. The first changed whole-screen picture after tap includes navigation. A tap may not produce a kernel accepted timestamp (present tracing emits it on swipes); when unavailable the capture records its explicitly approximate host-estimated time origin. Exact request→ready→guest RTT remains device-clock based.

Repeat on the separately compiled opt-in diagnostic image (`ELDEN_BUILD_MEDIA_DIAG=1`, `elden-iris-startdiag=1` at boot). Choose `--sid` on offline analysis if more than one decoder session was active (auto-preview, thumbnail, prefetch or adaptive stream). An unambiguous selected native decoder's first successful output gives the earliest possible fresh video update; the first changed MISR after that is a candidate, not proof it contains the movie. Inspect clip/overlays and decoder evidence before marking it a verified test:

```sh
python3 -B tools/elden_video_start.py --analyse /tmp/elden-video-start-a \
  --out /tmp/elden-video-start-a-reviewed --fps 30 --verified-video --sid 1
```

Use the *actual* session ID; it may differ in each run. Omit `--sid` if there was a single valid session in the measured interval. `--verified-video` is an operator assertion only after confirming the moving movie and no animated overlay, same source and quality. Omit it to keep a run as `OBSERVATION_ONLY`. Omitting `--fps` estimates a possible established visible rate (not the encoded FPS); an inference never passes the gate since a broken 60 fps stream could appear steady at 30.

## Metrics and closure gate

`REPORT.md`, `report.json`, `capture.json`, the two panel logs and `usb.log` are written to the chosen directory. The report separately records:

- Tap → first visible activity (not video-specific), native start/request → first output ready → guest handoff (not presentation), first possible movie change, and four fixed 0.5 s windows relative to tap. If exact native trace is available, also score four windows starting at the possible movie picture and report first pair of consecutive passing windows as observed time-to-recover; no extrapolation into capture gaps.
- Expected **source FPS** cadence against physical-panel integer refresh ticks, p50/p95/max visible interval, late/early intervals, two-source-period gaps, prefix/tail holds and expected/observed picture count. 24/30/60 and 25/50 rates use their own legitimate repeats; nonintegral panel/source combinations use floor/ceil tick bands. An entirely static/no-change interval or missing panel samples cannot pass. Identical encoded content can legitimately yield repeated MISR signatures, hence use a genuinely moving clip and no overlays for the gate.
- Per-session native VTPV/Iris durations and first-120-frame distributions, actual accepted handoffs, guest timeouts, GPU clocks/thermal samples, allocation deltas if stats were taken, and sparse Wi-Fi counters. No per-stream buffered-byte throughput is claimed from generic driver traffic.
- `PASS` only for known source FPS, operator-verified moving video, complete panel samples, unambiguous or selected native output, measured full first two seconds and established playback with ≥90% cadence-normal intervals, no two-period interior gap/long boundary hold, and expected picture count. If the first 1–2 seconds fail but established playback passes, reproduce the reported startup-only stutter rather than marking app frozen. `INCONCLUSIVE` / `OBSERVATION_ONLY` are not release passes. The ordinary 120 Hz feed/UI test remains a separate required regression.

## R42 hardware reproduction and boundary attribution

Two actual opens of the same 1920×1080 HEVC Bilibili clip on the R42 media diagnostic image reproduce a startup-only cadence defect. The first run is archived as `r42-bili-video-start-diag-a`, the reopen as `r42-bili-video-start-diag-a-warm`. The latter may resume the movie and restarted the native audio engine; it is not proof that every cache, player, audio or network state was warm. The 29.97 fps source-rate assumption was inferred from established motion, not verified from the sample timing. Both captures therefore remain **OBSERVATION_ONLY**.

| Measured boundary | First open (sid 2) | Reopen (sid 3) |
|---|---:|---:|
| Dsta native decoder open | 8.03 ms | 7.36 ms |
| First PSC total (including guest allocation and internal setup) | 40.38 ms | 33.43 ms |
| First compressed request → first surface ready | 43.33 ms | 43.37 ms |
| First native Demt reply RTT | 0.61 ms | 0.56 ms |
| Request → ready p95, first 120 frames | 3.53 ms | 5.20 ms |
| Demt RTT p95, first 120 frames | 63.53 ms | 63.57 ms |
| Successful native handoffs | 120/120 | 120/120 |
| Native synchronous handoffs with no remaining outstanding requests | 120/120 | 120/120 |
| Initial slow regime (consecutive frame ordinals) | 12–26 | 14–31 |
| Slow regime relative to first surface ready¹ | +127–1125 ms | +232–1428 ms |
| Slow-regime request-cycle median | 66.68 ms | 66.98 ms |
| Slow-regime request → surface ready median | 3.06 ms | 3.09 ms |
| Slow-regime Demt RTT median | 63.42 ms | 63.52 ms |
| Slow-regime Demt reply → next compressed request median | 0.43 ms | 0.36 ms |
| Subsequent normal request-cycle median² | ~33.36 ms | ~33.31 ms |
| Established changed-panel rate | 29.81 Hz | 29.81 Hz |

¹ Start is the first ready surface in the contiguous slow regime; end is the last reply in that regime. ² The cold run returned to approximately 33.3 ms at frame 27, with an isolated outlier at frame 86; the reopen returned to approximately 33.3 ms at frame 32.

The first eight outputs are filled at approximately 4–5 ms intervals after the initial frame, followed by a transition and a remarkably regular two-source-period cycle (approximately 15 accepted handoffs per second from a nominal 30 fps stream) for 15 / 18 successive frames. Both runs recover to the normal one-source-period cycle, without a failed handoff. The post-reply submission gap during the slow regime is less than one millisecond on median. All 119 adjacent request/output pairs in each trace are serial, not overlapping. There is no evidence of input starvation or Iris work taking 66 ms in the reproduced slow section. A separate long post-reply submission outlier occurs outside the warm slow regime.

The possible-movie CRC windows (whole panel, not isolated video) in the first open show 96 / 4 / 38 / 30 Hz and in the reopen 76 / 16 / 18 / 28.09 Hz (last window partial). These are contaminated by player navigation and UI updates; they cannot be equated to movie FPS, particularly the first burst of changes. During the corresponding slow regime the longest changed-picture holds are about 283 ms and 142 ms. Established motion is approximately 29.81 Hz in both runs. The distinct, directly measured ~15 Hz native handoff regime independently explains a serious risk of half-rate movie delivery even when the display and UI keep refreshing. It does not prove which movie frames were presented.

The first run's sampled GPU allocator Prepare count did not increase; the reopen had one Prepare (4.84 ms cumulative increase). Both show no sampled GPU health failure, and sampled GPU completion times in the slow regime were far shorter than 33 ms. These observations rule out repeated long Prepare or 66 ms Iris execution as the measured cadence-limiting stage in these two opens. They do not certify the compositor, clocks, temperature or general UI/scrolling performance.

### Why the native handoff boundary matters

In `EldenVideoToolboxPV.cpp`, the synchronous input request is completed by `answerSyncFrame` **after** `cbEmitFrame` receives the actual native `Demt` reply. The original requests in these captures all specify synchronous decode. The next request follows almost immediately after each reply. Raising Iris/GPU frequency, pool sizes or the asynchronous in-flight limit cannot shorten this measured 63 ms portion. Forcing asynchronous decode, acknowledging a frame early, fabricating presentation timestamps or dropping the first frames would break the original VideoToolbox/AVFoundation contract rather than repair it.

The current measured `Demt` RTT spans host lock/queue/enqueue, guest VT callback and native consumer work, arrival of the guest reply, and host waiter rescheduling. The two-period quantization and return to one period are strong evidence of serialized native handoff/consumer timing or scheduling during startup, **not yet evidence of a specific guest thread, audio device bug or queue limit**. Decompose this boundary before changing it.

Audio activity is a useful correlation: the first open starts its native audio engine during initial decoder setup and the reopen starts a new audio engine after the initial output burst. `FIRST LIVE PCM` appears between replies 16–17 and 18–19 respectively, both at the reported audio frame counter 18,240 (380 ms at 48 kHz). This is the first PCM above the detector threshold, not the first scheduled audio sample or AV clock epoch. The slow video regime begins earlier and continues roughly 0.6–0.9 s afterwards. The log ordering is approximate and does not establish audio causality. Review the native audio clock/timestamp sequence as well as guest consumer scheduling, not silence elimination.

### Next attribution experiment (not a behavior change)

1. With the existing compile-time and runtime media diagnostic opt-ins only, extend the bounded first-120-frame trace to identify host H2G enqueue time, timestamp of the actual guest reply arriving before waiter-lock acquisition, and timestamp of the waiter resuming with the answer. Preserve the existing `Demt` request/reply and `dfrm` completion order; do not print under the locks or log payloads. Split the 63 ms into host enqueue, guest round trip, and host wake/reacquire. If reply arrival itself is late, the guest consumer/scheduler is the next boundary to investigate; if arrival is timely but the waiter resumes late, investigate host scheduling and lock contention first.
2. Use a lawful, locally generated moving clip with known 30 fps timing and native AVPlayer/AVFoundation, matched 1920×1080 HEVC video sample contents with and without an audio track. Compare cold starts, reopens, and a genuinely already-running native audio engine; compare 24 and 60 fps controls by their own expected cadence. Observe native time control status, playback rate, item time and PTS/duration with the player's actual timestamps, without substituting a new clock or video output. A local control avoids CDN behavior; repeat the actual Bilibili clip to verify the symptom instead of declaring a local-only pass.
3. If audio timing remains implicated, instrument native audio timestamp epochs and sample/host-time pairs around engine start and hardware RX start. The current driver resets the device timeline at engine start and again on async hardware-ready; its timestamp update writes the seed and time pair as separate fields. Test actual observed coherent epochs against DSP completion/sample position before deciding whether this causes a discontinuity. Do not change clock seeds, rate or timestamp publication merely because their logs correlate with the slow video window.
4. After finding the measured bottleneck, compare the corrected normal image against the same first-open/reopen workload with a verified source FPS and complete visible startup windows. Repeat the feed/UI, Photos, recording, thermal and sleep regressions separately; do not trade them for an apparent movie-only improvement.

The host analyzer now also reports contiguous serial request-cycle regimes (priming burst, one source period, two source periods, other) together with request→ready, native RTT and post-reply gap medians. This is calculated from existing numeric driver events, does not change any runtime behavior, and labels missing or non-serial observations separately. No user data/media or proprietary stream captures belong in the source repository.

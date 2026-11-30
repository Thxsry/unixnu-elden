# R40 native IRQ-off / scheduler latency audit

This is an independent investigation of two real, distinct kernel panics in the SYSMEM diagnostic builds. It does not replace the fluidity, thermal, GPU memory, wallpaper, Wi-Fi or recording workstreams. The source of the longest IRQ-off critical sections is now identified; the particular contended lock owner or driver/CPU interaction still requires measurement.

## Evidence from the two captures

The retained fileset `kernel.macho.sym` for **each boot** contains its own embedded `com.apple.kernel` UUID and executable symbol table. `tools/elden_irq_profile.py` checks the panic UUID against that exact image (rather than using the current staging kernel, which might have since changed), then maps `__TEXT_EXEC` return addresses and spike records to functions.

| Diagnostic boot | Panic process / native path | IRQ-off interval | Watchdog | Highest hardware IRQ-handler interval | Recorded spikes >=300 us since boot |
|---|---|---:|---:|---:|---:|
| R40 SYSMEM, original encoder | backboardd: `psynch_cvsignal` → `ksyn_cvsignal` → `waitq_wakeup64_thread` | 727 us | 625 us | 200 us | 10 |
| R40 SYSMEM, native semaphore encoder | bili-universal: `workq_reqthreads` → workqueue delayed creator → `thread_call_enter_delayed_internal` | 880 us | 625 us | 235 us | 17 |

These are **interrupts held disabled by a thread**, not an excessively long hardware interrupt handler. The native waitqueue path calls `splsched()`, locks the waitqueue, acquires the target thread lock, updates its wait state and may call `thread_go()` before restoring interrupts. The native delayed-thread-call path calls `splsched()` before taking a thread-call-group ticket lock, modifies the delayed queue and timer, then restores interrupts. The observed inclusive duration does not yet separate lock acquisition from lock-held work. Do not infer a specific lock owner, bypass a lock, or increase the watchdog threshold from the caller name alone.

The final eight saved spike records in the first panic all include a waitqueue path; three are `waitq_resume_identified_thread` from `ipc_mqueue_send_locked` (318/330/333 us). The second panic's last eight include five waitqueue paths, including two `ipc_mqueue_send_locked` wakeups (480/492 us). The 880 us event is in native Bilibili workqueue thread creation, not the render-server encoder. This confirms a subsystem-wide wakeup/IRQ latency issue, rather than just a GPU completion or custom encoder condition-variable issue. The highest hardware IRQ-handler samples are distinctly shorter. The first panic was approximately 1039 ms after the last HID acceptance; the second was about 463 ms after the last HID acceptance. Timing estimates do not assign the panics to a specific third-party frame or diagnostic IPC.

## Reduce diagnostic observer load without changing rendering

The render-server diagnostic table uses an existing IOKit progress-marker protocol: `0xC000 | row` starts/clears a row, and each `0x8000 | (a << 7) | b` sends two characters. `Gpu::mark()` performs a synchronous `IOServiceOpen` RPC for each marker. With 64 rows and up to 91 characters per row, a full rewrite can send 3008 calls without a break. Consecutive **observed** table diffs from the two captured logs imply approximately 800–1500 such marker calls in a changed snapshot (first observed snapshots 1874/1881); these estimates can miss intermediate updates and do not establish exact marker timing or lock contention. Native IPC wakeup spikes make the transport a reasonable perturbation to reduce while investigating the real scheduler tail.

`TelemetryMarkerPacer.h` and the diagnostic-only `streamTelemetry` change keep the full table, original marker encoding, clear semantics and row priority order. Each complete row is sent contiguously, with a cooldown proportional to the actual marker count after completion. The maximum consecutive burst is one 47-marker row, with a budget of 1000 markers per second (approximately 3 seconds for the largest full snapshot; actual call time adds to this). A delayed sender does not catch up with back-to-back row bursts. The intended six-second update interval is maintained when possible; if a pass overruns, a fresh idle interval follows. Normal rendering, resource ownership, GPU fences, scheduler data structures, frequency OPPs and thermal/watchdog limits are untouched. All rows eventually carry the same sampled content; the in-place kernel table already has no atomic whole-pass publication, and pacing extends the interval during which different rows may be from different samples. Treat it as cumulative telemetry, not an exact atomic snapshot; use per-frame/event timestamps for causality.

The portable C++ test checks the unchanged row protocol for empty, odd/even-length and maximal rows, 64-row pacing and late-pass no-catchup. It passes with ASan and UBSan. Python tests cover exact embedded-kernel symbol/UUID matching, malformed input, panic/duration extraction, histogram deltas, resets and incomplete reports, and observed table-diff estimates. Both actual R40 panic files have been independently symbolized using the matching fileset; neither was an inferred symbolization from a later build.

## Reproducible A/B (single console owner only)

Use identical diagnostic GPU settings (`elden-metal-table=2`, `elden-pass-trace=1`, SYSMEM policy), a comparable boot/cache warm-up and temperature, and the same five Bilibili scroll actions plus Home stress. Change only the marker pacing implementation. Keep the watchdog at 625 us. Do not reset IRQ counters while collecting evidence.

```sh
python3 -B tools/elden_irq_profile.py --query --out capture/irq-before
python3 -B tools/elden_fluidity.py --out capture/suite --bilibili \
  --only home-page-stress,bilibili-scroll-down,bilibili-scroll-up,bilibili-scroll-stress,bilibili-scroll-forward,bilibili-scroll-back \
  --repeat 3
python3 -B tools/elden_irq_profile.py --query --out capture/irq-after
python3 -B tools/elden_irq_profile.py capture/irq-before/irqstat.log capture/suite/usb.log \
  capture/irq-after/irqstat.log --kernel /path/to/exact/kernel.macho.sym --out capture/irq-profile
```

If the device panics, preserve `suite/usb.log` instead of pretending that an absent after-snapshot is a pass. Analyze the before and panic logs using their exact kernel image. The report gives before/after histogram and total spike deltas only for complete snapshots with unchanged timeout and monotonic counters. The 16-entry spike ring may have overwritten earlier spikes; the report explicitly counts missing ring entries. Do not label a run safe simply because no panic occurred in one repetition. Confirm no regression in real panel timing, heat, GPU/SMMU/display health, and native behavior in the normal image as well.

If the wakeup and thread-call paths still cross the deadline, the next kernel diagnostic should separately time waitqueue lock acquisition, target-thread lock acquisition, `thread_go`, thread-call-group lock acquisition, delayed queue enqueue and timer arm. Use a bounded per-CPU record for slow events only, without printing or allocating inside the IRQ-masked region. Keep the existing hygiene watchdog, and avoid changing native scheduler invariants before this split establishes the actual cost.

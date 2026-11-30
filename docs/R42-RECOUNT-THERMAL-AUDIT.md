# R42 native CPU accounting and SM8750P thermal audit

Scope: explain short Prime hotspots and CPU scheduling evidence without lowering an OPP, changing a thermal trip/cap, weakening the IRQ watchdog, or changing the existing R40 UI idle policy. This work remains separate from the GPU memory, compositor, Bilibili, wallpaper, network, recording, and IRQ investigations.

## Live R40 and R41 evidence

The same-kernel R40 38 s Bilibili thermal A/B (`elden-ui-power=0/1`) increased C4/CL5 residency from 0.22% to 47.0%. Both runs had two high-tier entries, 44 vs 49 ms of reported high-tier residency, and unchanged requested CPU peaks. Light Home swipes had no high-tier entries in either run; C4/CL5 rose from 0.45% to 75.63%. The deeper-idle policy therefore improves idle residency, not yet the high-temperature hotspot count. The 38 s Bilibili high-tier residency is only about 0.12–0.13% of the workload, unlike a sustained overtemperature condition. Tier 1/2/3 counters count rising transitions rather than dwell; the first observed high-tier sample and next low-tier sample bound the measured state, not the exact analog thermal pulse length.

All four Bilibili high-tier entries were in TSENS1 (Prime). Stock sensor mapping below shows that sensor 2 is CPU6 and sensor 4 is CPU7. The four entries hit sensor 2 three times and sensor 4 once, with requested Prime OPPs 15/13/15/15, `touch=1, flip=1, csw=0`. Cluster `util1` was 19/100/100/27% on entry and 0% on the next sample, 20–29 ms later. Three entry→exit pairs switch the hottest sensor, so a maximum across sensors is not a same-sensor cooling curve. One policy-1 pair remains on sensor 4 (86.5→64.8°C in a 20 ms sampling interval); a changing maximum alone cannot explain every event.

R41's independent complete-system normal capture had nine high-tier entries in the recorded suite, all TSENS1: CPU7/sensor 4 seven times, CPU6/sensor 2 twice. Requested Prime OPP 15 appears seven times and OPP 13 twice. Eight entries report `util1=100`, the other 89%; two also report two active Prime CPUs. One CPU7 event reached 92.3°C (Tier 4), followed 21 ms later by 63.3°C on the same sensor with Prime `util1=52`, then left high tier after a total 42 ms. The nine measured high-tier episodes account for approximately 208 ms in this capture. These are credible candidate die hotspots, not battery/skin temperatures and not proof of sensor faults. The current log does not retain each sensor's raw valid bit, individual temperature trajectory, or per-core runnable/placement history, so neither a bad TSENS reading nor a particular thread can be asserted as the cause.

## Actual native accounting defect

The SM8750P governor's existing per-core loop samples only `pr->state >= PROCESSOR_DISPATCHING`. XNU `osfmk/kern/processor.h` declares `PROCESSOR_IDLE=4`, `DISPATCHING=5`, `RUNNING=6`; starting or offlining processors are lower. The filter skips **online idle** processors. Native `recount_processor_usage()` in `osfmk/kern/recount.c` expressly extrapolates the current idle interval from `rpr_state_last_abs_time`. Skipping a valid idle observation leaves `prev_act[]` and `prev_idle[]` stale until the core is dispatched again. The first resumed sample can divide a short busy burst by a much older, long idle window. In the R40 recent-busy policy, an idle processor was also skipped before its previous 80 ms busy deadline was added to the mask: it could immediately lose the advertised recent-busy protection even while the deadline remained live.

Native `recount_processor_usage()` obtains active lifetime usage via `recount_sum(&pr->rpr_active, ...)`. Active usage is absorbed at native accounting boundaries such as thread switches and kernel/user transitions; the current idle state is explicitly extrapolated at read time, whereas the current active interval is not necessarily flushed to the same timestamp. Thus `da/(da+di)` can also use a different time window even after fixing the online filter. A short 10–20 ms sample can have a very small/zero `da`, then a catch-up delta larger than the next measured elapsed interval. Native idle/run transitions can race a lockless cross-CPU read, so an implausible idle delta is unknown rather than reliable zero/full load. These are reasons to collect elapsed and accounting coverage; they do **not** prove that every measured 100% sample is wrong.

### Implemented independent R42 experiment

`xnu-patches/elden-24b156-r42-recount-sampling.patch` applies after R40 UI power. The new boot argument permits same-kernel A/B:

| `elden-recount-policy` | Method |
|---|---|
| `0` (default) | Existing R40 per-core filter and arithmetic, no new recount telemetry. |
| `1` | Sample online idle, dispatched and running cores. Per-core valid epoch/reset handling, independent baselines, correct 80 ms busy retention. Keep the legacy ratio for measured windows and record accounting consistency. |

Mode 2 (using native idle complement only when `da+di` differs from the read-bracketed elapsed window) is deferred, not silently enabled. Neither built mode changes governor tick timing, OPP ladder, thermal thresholds/caps, UI touch/flip boost, real CSW runnable starvation hint, or watchdog. Baseline/reset/offline and invalid samples do not fabricate a busy percentage or continuous busy-streak tick. Existing load timers and genuinely urgent UI paths remain in place. For uncertain online samples the C4 busy mask remains conservative for that iteration without extending the measured busy deadline. Observed offline/online transitions and counter/timestamp regression start a new independent per-core epoch; regression/reset counters cannot be subtracted across epochs. A complete offline/online transition between two polls may be unobservable if counters remain monotonic; this is not a scheduler hotplug callback. An online idle core keeps its baseline and the remainder of the original 80 ms protection, unless that time actually expires.

`ELDEN-RECOUNT: p=1 n=... epoch=... bad=... mismatch=... idle=... el=... da=... di=...` records cumulative valid/baseline/invalid/mismatch/idle-sample counts and cumulative measured elapsed/active/idle Mach ticks. `epoch` counts baseline events across all cores, not a single shared epoch; `mismatch` counts valid windows where measured elapsed differs from `da+di` beyond the combined timestamp-read brackets. No IPI or new lock is used to force remote CPU accounting. The aggregate row is emitted at existing governor log points only. The compact build omits the earlier per-core/tier-transition diagnostic prints, so the aggregate is a phase-level indication of accounting error rather than evidence for a particular high-temperature event. Capture per-core details in a later dedicated diagnostic experiment only if needed.

Host test `tools/test_elden_recount_policy.py` compiles the exact header from the patch and checks independent epochs, idle→wake, 80 ms retention, offline/reconnect, regression/reset, zero elapsed, invalid windows, active lag and catch-up, read-bracket overlap, overflow, and conservative C4 mask handling without manufactured demand. The compact patch applies byte-for-byte to a private R40 console source and all three console object variants were compiled with the actual XNU `DEVELOPMENT_ARM64_BCM2837` compile command, isolated from the active build stage.

The initial 0/1/2 patch linked but missed the executable segment's fixed layout gate (`0xb90000`) by approximately 900 bytes at the end of `__hib_text`; the rounded segment size was `0xb94000`. The compact 0/1 implementation shares the native recount and ratio calculation, removes detailed print paths, moves its measurement helper and aggregate output into small out-of-line functions, and applies a Clang `minsize` hint to the millisecond governor worker (not its native scheduler/IRQ callbacks). The optimization changes machine code generation even in mode 0, not the R40 policy behavior. Measured console object section sizes with matching compiler flags:

| Variant | `__text` bytes | `__cstring` bytes |
|---|---:|---:|
| R40 baseline | 52,144 | 8,652 |
| Initial R42 0/1/2 | 53,812 | 9,003 |
| Compact R42 0/1 | 51,892 | 8,769 |

The new object saves 1,920 text bytes relative to the initial patch and 252 relative to R40; actual final linked segment layout must still pass the original gate. It is not bypassed or enlarged. Real RAM build/A/B remains required.

Run mode 1 first against mode 0 with the same existing `elden-ui-power` setting. Reuse the low-observer-overhead thermal workload and dedicated motion suite; compare C4/CL5, high-tier dwell/events, SCMI set count, actual requested/readback distinctions, IRQ spike deltas and panel metrics. In mode 1 the mismatch counter quantifies whether a separate mode-2 experiment is justified. On a matched boot capture, compare phase-local counter deltas, not just lifetime counters. During an idle → light swipe → Bilibili → recovery sequence each phase needs valid samples, credible baseline counts and `elapsed/da/di` accounting coverage before concluding that any thermal change came from corrected accounting.

## Native QoS/Prime placement: evidence before changing policy

The current governor's global `need_prime` selects both CPU6/7 with `0xff` as long as touch, any flip/GPU submit, or measured activity keeps its condition true. Touch hold is 1500 ms; the 1.2 s rest between gestures in the thermal workload keeps it active across much of the test. This is recommendation of available cores through the genuine `sched_perfcontrol_update_recommended_cores()` path, **not a request to assign a specific QoS to Prime**. Native XNU uses IRQ-masked locks, per-pset recommendation bookkeeping and IPIs when newly recommended idle cores become schedulable; blindly flipping recommendation masks on every hot sample would add precisely the scheduler pressure being investigated.

Boot logs say `Scheduler: Default of clutch`; the exact R40 built kernel has the Clutch scheduler but no `sched_edge_choose_processor` or `sched_edge_tg_preferred_pset_change` symbols. The native `sched_clutch_dispatch` chooses through generic `choose_processor`; `sched_perfcontrol_thread_group_preferred_psets_set/clusters_set` are no-op stubs in the non-EDGE build (`osfmk/kern/thread_group.c`). Do not call those APIs and assume they moved a background thread to the other cluster. Native `thread_get_perfcontrol_class()` classifies by real-time mode / base priority, including `USER_INITIATED` as distinct from UI/ABOVEUI; a process name alone does not identify a thread's QoS or actual core occupancy.

The R40 `urgent/slack/wakes=0` counters prove there were no work-interval notifications matching the governor's UI filter during these phases. They do not strictly prove that all old `wi_notifies` came from context switches: the old callback increments the shared counter before the `is_ui` filter. The CSW callback also increments it for cold-Prime or actual native scheduling-delay hints. Split counters into non-UI WI, UI WI, CSW cold, CSW starved, and their overlap before drawing a conclusion about that counter.

If R42 normal events persist, the nearest attribution step is a bounded optional Prime-only CSW history using native `perfcontrol_thread_data`'s thread ID, thread-group ID, perfcontrol class, `scheduling_latency_at_same_basepri`, and timestamp. Capture on/off transitions and per-class duration into a small fixed per-CPU record, with no task-name lookup, allocation, printing, extra remote accounting/IPC or global lock inside the IRQ-disabled callback. Snapshot a short preceding interval at a rare high-tier event outside the callback; resolve TID/workload identity offline. This distinguishes critical CoreAnimation/app UI work from avoidable renderer preparation, diagnostic, background workers or client activity. The existing `top [ms]` read-only kernel diagnostic can supply process-level CPU deltas in a separate diagnostic run, but task/thread scanning perturbs a clean timing run and does not prove a particular task ran on CPU6/7. If measured non-critical helper work is on the Prime cores, reduce its unnecessary work or use normal native QoS and scheduling policy where available. Keep full peak OPPs available to legitimate UI work. Do not prematurely park one Prime core or migrate tasks by force: several real R41 heat events also use both Prime cores and a mask change has scheduler cost.

## Exact stock thermal references and SKU verification

Local primary input: the retained Android live device tree `android-fdt.dtb` (885898 bytes, SHA-256 `b52133f0b849ab21659e2962d72d272f02e294ac0677329da739205b18aedbb4`) in the TB322FC reference archive `reports/artifacts/gunyah-capid-20261024`. Its extraction/provenance is recorded in the corresponding `gunyah-capid-forensics-20261024` report. The root DT identifies a generic SUN/SUNP QRD, not a Lenovo commercial SKU string; kernel and thermal nodes are from the archived live Android device. The results below were read directly with `fdtget`, not copied from mainline Linux port thermal configurations.

### Sensor mapping and stock silicon trip layers

| Stock live FDT group | Mapping | Kernel-visible thresholds / behavior |
|---|---|---|
| TSENS0 `0xc228000` | Sensors 1–12 are two die sensors per CPU0–5. 13–14 CPUSS, 0 AOSS. | CPU per-core `thermal-hal-config` 105°C, hysteresis 5°C; 118°C/8°C tied to native `cpuN-pause`, 120°C/10°C to `cpuN-hotplug`, 125°C hot reset-monitor. |
| TSENS1 `0xc229000` | Sensors 1–2 = CPU6 (`cpu-1-0-0/1`), 3–4 = CPU7 (`cpu-1-1-0/1`); 5–6 CPUSS, 0 AOSS. | Same CPU trip structure. Parent `qcom,cpufreq-cdev` has separate domain per cluster. The 105°C HAL trip has **no direct registered cooling-map** in the live tree; userspace HAL/firmware behavior is a separate layer. |
| TSENS2 `0xc22a000` | Sensors 1–8 = `gpuss-0…7` die; sensor 0 AOSS and higher sensors have other functions. | `tj_cfg` 105°C/5°C directly mapped to KGSL cooling device, passive poll 4 ms, 125°C hot reset-monitor. |
| PMIC ADC/NTCs | XO, AP, battery packs, connectors, display and other thermal zones. | XO example 78°C/8°C and 80°C/10°C passive with different domain maps, 90°C hot; PMIC trip examples 95/115/145°C. These are not TSENS die readings. |

CPU/GPU nodes also contain `thermal-engine-config` 135°C/5°C entries; no cooling map selects those on inspected CPU6/CPU7 zones, and they are above the reset threshold. Do not interpret them as safe sustained temperatures. The stock `sys_temp_support` node (`lenovo,sys-temp`) supplies `front_temp`, `back_temp`, `user_temp`, `user_front_temp`, `user_back_temp` and an explicit list of 15 board NTCs, including AP, battery packs, connectors and display; these are separate from die TSENS. In the archived FDT, individual AP/battery/quiet NTC `active-config0/1` are 125°C placeholder trips with no cooling maps. They are **not actual battery or skin limits**. The local stock dump does not contain verified Lenovo vendor thermal engine configuration/NTC aggregation curves, actual runtime HAL policy or CPUCP LMH thresholds. The Linux-port `thermald` and graded 70/82/90/105°C policies in reference repositories are explicitly custom configurations, not stock Lenovo policy.

Current XNU turbo tier rules are local, deliberately earlier than the stock kernel-visible die emergency layers:

| Tier | NCC0 (six cores) rise / fall below | OPP cap (actual enumerated MHz) | NCC1 (Prime) rise / fall below | OPP cap (actual enumerated MHz) |
|---|---|---:|---|---:|
| 0 | cool | existing full OPP 15 = 3532.8 | cool | existing full OPP 15 = 4320 (request) |
| 1 | 72 / 68°C | 11 = 2745.6 | 70 / 66°C | 10 = 3283.2 |
| 2 | 78 / 74°C | 9 = 2227.2 | 76 / 72°C | 6 = 2438.4 |
| 3 | 84 / 80°C | 5 = 1363.2 | 82 / 78°C | 4 = 1958.4 |
| 4 | 90 / 86°C | 3 = 960 | 88 / 84°C | 1 = 1209.6 |

XNU takes each domain's TSENS maximum including CPUSS (Prime also includes AOSS) and cross-compares the GPU maximum. Some old source comments round frequencies / cite earlier threshold values; the actual comparisons above, from the patched native code, control behavior. This provides a larger conservative margin to stock silicon emergency trips but does **not** establish an equivalent OEM surface/battery safety policy or certify a less restrictive value. To assess reasonableness beyond that comparison, collect actual die sensor vectors and validity, skin/AP/NTC temperatures when native readers exist, charging and battery data, and stock Android control behavior under comparable short bursts and long sustained workloads. Preserve existing thresholds and safety protection while improving measurement. High-tier episode counts alone are not evidence for raising thresholds.

### SM8750P, CPU and GPU domains

The local stock sysfs dump reports `soc_id=639`, `machine=SUNP`, revision 2.0; current XNU's live SMEM GPU initialization reports the same `soc=639`, feature 2. The TB322FC reference identifies the board as SM8750P. Qualcomm's [Snapdragon 8 Elite product page](https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8-elite-mobile-platform) distinguishes 4.32 and 4.47 GHz versions; this general family information does not independently establish this Lenovo SKU or a thermal threshold. Do not infer the chip's frequency or thermal behavior solely from suffix/spelling. Stock FDT CPU0–5 MPIDRs 0/0x100…0x500 have `clocks = <scmi_perf 0>`, while CPU6/7 MPIDRs 0x10000/0x10100 have `clocks = <scmi_perf 1>` (SCMI performance protocol 0x13). The actual boot's SCMI enumerated tables have 16 contiguous index values per domain:

| Index | NCC0 MHz | NCC1 MHz |
|---:|---:|---:|
| 0 | 384 | 1017.6 |
| 1 | 556.8 | 1209.6 |
| 2 | 748.8 | 1401.6 |
| 3 | 960 | 1689.6 |
| 4 | 1152 | 1958.4 |
| 5 | 1363.2 | 2246.4 |
| 6 | 1555.2 | 2438.4 |
| 7 | 1785.6 | 2649.6 |
| 8 | 1996.8 | 2841.6 |
| 9 | 2227.2 | 3072 |
| 10 | 2400 | 3283.2 |
| 11 | 2745.6 | 3513.6 |
| 12 | 2918.4 | 3801.6 |
| 13 | 3072 | 4089.6 |
| 14 | 3321.6 | 4204.8 |
| 15 | 3532.8 | 4320 |

The firmware advertises NCC0 sustained 3532.8 MHz and NCC1 sustained 4089.6 MHz. Both R40 policy captures explicitly show `turbo-verify want=15/15 get=15/13`: instantaneous SCMI `LEVEL_GET` after the successful request reads back 3532.8/4089.6, not 4320. `elden_cpugov_set_one` records requested index on successful SCMI SET, and `peak_mhz` is the maximum such successful request; it is **not a measured actual physical clock** or proof of 4320 MHz sustained operation. The thermal event `opp=` fields likewise represent stored requested indices. Explicit `level-get` snapshots and future independent clock/PMU tests are needed to establish actual residency without extra per-tick SCMI requests. The present governor's hardcoded indexes used in thermal caps and UI ladder correspond to the enumerated local table; there is no current index-out-of-range or reversed table evidence. On a different SKU, merely clamping indexes to `count` would not ensure the identical frequencies, so a future portable policy should use enumerated frequency values rather than assume ordering. No OPP policy change is made here.

For GPU, the live XNU boot reports `chip=44050000 soc=639 opp=13`, and normal R41 reports level 13 at 1050 MHz. Earlier same-device Linux reports recorded packed chip ID `0xe844050000` (GPU bin E8, silicon chip 44050000); current boot does not emit a positive BIN value in the captured USB log, so this is historical same-device fuse evidence. The static Android GPU FDT node says `qcom,chipid=44050001`, `Adreno830v2`, which does not override a real chip-ID read. Direct FDT `qcom,gpu-pwrlevel-bins` positive frequency counts/maxima:

| Android bin | Stock positive rates | Stock max | Current repository table max |
|---|---:|---:|---:|
| BE | 11 | 900 MHz | 900 MHz |
| DD | 13 | 1050 MHz | 1050 MHz |
| E8 | 14 | 1100 MHz | 1100 MHz |
| F2 | 14 | 1150 MHz | 1100 MHz |

The repository's E8 table matches the archived stock E8 list exactly (160, 222, 342, 389, 443, 525, 607, 660, 734, 832, 900, 967, 1050, 1100 MHz). F2 is a distinct conservative difference from the archived Android table, not evidence for increasing this local unit's frequency. Two fallback Android tables have unspecified speed-bin values and maxima 1100/1200 MHz; do not treat them as actual hardware eligibility. Current live GPU level 13/1050 on the historically E8 unit is consistent with the present policy. No GPU OPP or thermal change is made.

The R42 compact control image adds a one-time, read-only driver identification row immediately after native speed-bin table selection. It was RAM-booted on the same physical tablet and printed `ELDEN-A830-SKU: soc=639 fuse=0xe8 valid=1 table=14 top-khz=1100000 cap=13 cap-khz=1050000`. This directly verifies the current fuse/table and **configured** GPU cap (not an inferred SKU suffix, not measured instantaneous physical frequency). The 50 MHz gap is a conscious conservative policy ceiling to audit separately; the current work did not raise it or change voltage, ACD or thermal votes.


## R42 real-device matched and full motion results

The compact R42 experimental RAM boot used `elden-recount-policy=1`, the same selective GMEM mode and UI idle policy as the same-binary `elden-recount-policy=0` control. Both used the same real tablet and installed apps. The two repetitions contain 30 comparable non-rotation motion captures (20 system + 10 Bilibili). Four control rotation captures had no picture changes and were excluded, not counted as passes. The candidate additionally completed the 66-capture full suite, with actual orientation verified. Raw local artifacts: `r42-recount-control-ab`, `r42-recount-compact-full-ab`.

| Group | Control <=10.5 ms | Candidate <=10.5 ms | Control >=50 ms | Candidate >=50 ms | Missed refreshes control → candidate |
|---|---:|---:|---:|---:|---:|
| Matched 30 motion captures | 88.63% | 86.54% | 30 | 23 | 1031 → 1008 |
| Bilibili 10 captures | 91.77% | 85.55% | 9 | 6 | 330 → 387 |

The full candidate run recorded 16 PASS, 46 FAIL and 4 INFO, with 84.79% intervals <=10.5 ms across 62 motion captures, 70 gaps >=50 ms and 2359 missed refreshes. No missing panel samples or health-counter failures were reported. The 18 valid rotation-related motion captures had 75.82% <=10.5 ms, 27 >=50 ms gaps and 704 missed refreshes. Different content and state between runs limit the causal interpretation. This is **not** an overall fluency improvement and does not qualify mode 1 for promotion. The corrected epoch accounting remains explicitly opt-in; the release default retains mode 0. No thermal thresholds or CPU/GPU frequencies changed.

The combined source-normal build (with the independent display stage and media diagnostics compiled out) completed real prelink/ABI validation and retained the fixed `__TEXT_EXEC` envelope of 0xb90000. All 88 host Python tests passed; the source audit reported zero findings and 12 pre-existing placeholder warnings. Diagnostic builds are separate because stacking tracing code can exceed the fixed text limit. No production or persistent image was changed.

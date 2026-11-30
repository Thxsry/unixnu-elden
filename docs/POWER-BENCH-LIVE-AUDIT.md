# Native daily-power bench — first device execution

Both the native Power Bench v1.1 and the read-only Cover Probe were installed through the existing authenticated owner app installation service. The Power Bench was opened on the physical 1904×3040 display; native-resolution screenshots confirmed each mode's `DONE` state. No display resolution, thermal rule or OPP was changed. This first smoke run used the R41 **diagnostic** RAM image, not a calibrated normal-build power A/B; subsequent measurements must use the same native app, controlled brightness/charge/temperature and normal firmware logging.

All six 30-second native workload modes actually completed:

| Workload | Visually verified app work | USB connector sample median W | Battery/USB state during samples |
|---|---|---:|---|
| Static native text/list | DONE 31.329 s | 2.91 | USB + battery-neutral (4) |
| UIKit automatic scrolling | DONE 31.499 s, 3598 display-link scroll callbacks (not panel FPS) | 4.76 | USB + battery-neutral (4) |
| CPU single worker | DONE 31.419 s, 1,617,472 matrix blocks | 5.10 | USB + battery-neutral (4) |
| CPU four workers | DONE 31.100 s, 6,065,824 matrix blocks | 7.77 | USB + battery-neutral (1), battery also discharging (3) |
| Native Metal 60 workload | DONE 30.213 s, submitted=1801, completed=1801, errors=0 | 4.43 | USB plus battery discharge (4) |
| Local AVPlayer H.264 1080p30 | DONE 31.431 s, native media time 31.390 s, stalls/errors=0 | 3.65 | USB + battery-neutral (3) |

Connector input and battery net state are different measurements. These values **are not total tablet or SoC power**; CPU4/Metal additionally drew from the battery during some/all samples. The captured in-window coverage was only 50–75.2% depending on scenario; video was 66.3%. The controller's timing and native work units show the app functions on hardware, but the study is not a release power-efficiency benchmark. Native local playback's zero stalls is not proof that opening a Bilibili stream has correct early presentation cadence.

The CPU4 load accrued 9 Tier 3+ rising transitions (and 135 Tier 2 transitions) in its boundary capture; the other five workloads accrued zero Tier 3+ during their respective measured boundaries. This reinforces the separate need to audit native thermal/hotspot accounting, not blanket lower frequencies or raise unverified thresholds. `R42-RECOUNT-THERMAL-AUDIT.md` records the stock sensor/OPP evidence and remaining uncertainties.

Use `apps/EldenPowerBench/README.md` and `tools/elden_power.py` for repeatable 60-second, multiple-repetition normal-build A/B. Never count charging current as system discharge, or use the battery percentage alone as a power meter. A formal comparison requires the actual work counters, sample coverage, ELDEN thermal/PSCI counters and a characterized power source.


## R43 ordinary-build screen-on workload sample (60 s)

On the integrated wrap-only ordinary RAM build (no CPU-idle/recount/stage/media diagnostics enabled), the identical Power Bench v1.1 was run with the existing brightness, orientation and connector. No concurrent screenshots, network queries or present-stats were requested during the timed window; both captures used GPU boundary stats and real DONE screenshots at 1904×3040.

| Workload | Actual app result | Valid battery/USB samples | USB median / covered mean W | Coverage | Tier 3+ delta | GPU submissions/retire |
|---|---|---:|---:|---:|---:|---:|
| Static | DONE 62.864 s | 10, all USB battery-neutral | 2.9734 / 3.0502 | 90.0% | 0 | 58/58 |
| UIKit scroll | DONE 62.998 s, 7198 actual scroll callbacks | 10, all USB battery-neutral | 4.1921 / 4.2668 | 90.0% | 0 | 7201/7201 |

Neither run observed GPU health failures. The valid covered means are connector input only, not calibrated whole-device watts. Both runs were battery-neutral (reported net current zero); the steady USB input difference is ~1.22 W for this particular static/scroll workload and supply state. This is a single pair, not a controlled multi-repetition A/B or proof that a particular scheduler policy saves energy. Native scrolling callbacks are not panel FPS. Future formal power comparisons still need matched brightness, room temperature, supply state, repetitions and app work delivered. Raw captures: `r43-power-normal-live`.

# R40 native sleep and deep-idle acceptance

**Open workstream.** Visible display sleep, CPU idle, native iPadOS system sleep, and actual SoC rail collapse are different states. Keep the native IOPMrootDomain transition and resource ownership; do not change thermal policy, watchdog, force sleep, clear sleep preventers, or program unverified power-domain registers to improve an apparent standby number.

## Evidence that survives the current audit

| Evidence | Verified observation | Not established |
|---|---|---|
| Round 24a2 idle test | Per-core C4/CL5/SS3 counters increased with no PSCI errors (e.g. CPU6 SS3 51,332 ms at end). | Firmware `pmstats` AOSS/CXSD/DDR all remained zero. |
| Round 24c4b native timer sleep | `sleepKernel()` entered and returned #2; phase 5, timer INTID 27, asleep 65,006 ms, PSCI `0x200c354` success 5 times/64,997 ms, no CPU_OFF failure, denial, error, or wake storm. Wi-Fi suspend/resume returned rc=0; continuous/absolute sleep offset increased by 65,006 ms. | Firmware `pmstats` AOSS/CXSD/DDR remained zero before and after. The historical 0.248 W USB-VBUS measurement is not a R40 battery or full-rail collapse measurement. |
| Round 24f manual test | Physical Power wake: native enter/return #3, phase 5, INTID 778 / reason 1, asleep 13,767 ms, PSCI success 13,758 ms, no CPU_OFF/PSCI errors. | UFS software recorded `saved=0x1ff off=0x1`, restored `on=0x1ff`. Resume worked, but not every individual branch was observed off. |
| Round 24g native timer sleep | Native enter/return #1, timer wake after 35,006 ms, PSCI success 34,997 ms. UFS restored all saved branches. | `saved=0x1ff off=0x1` and firmware AOSS/CXSD/DDR remain zero; an accepted PSCI call is not physical whole-SoC collapse proof. |
| R32l-v4 / R33c | Hardware PSCI idle counters show C4, CL5 and some opportunistic SS3. E.g. R33c CPU4 SS3 168 calls/556 ms. | Not a bounded native suspend/resume experiment. |
| R40 GMEM/encoder thermal baseline | All four **screen-on** stages show no SS3 (expected by current policy); idle C4/CL5 81.33%, light Home swipes 11.02%, Bilibili warm swipes 0.35%, recovery idle 86.9%. | That script was an active UI thermal test, not a dark standby or native sleep test. No R40 native sleep evidence in that run. |
| R41 diagnostic native-sleep preflight | `disabled=1`, root native enters/exits=0, hook/board=1, PSCI `0x200c354`, physical wake flags=1. Read-only decode of the actual packed payload ADT confirmed `/defaults/sleep-disabled` LE u32=1. | Native sleep was intentionally not requested. The `snap.boot=1,lastErr=2` values are cached policy-check fields, not evidence that native boot completion failed. |

Historical raw logs (local artifacts; do not publish device or network identities): `r24a2-psci-idle-verify/usb.log` lines 2126–2142; `r24c4b-wowlan-wake-verify/usb.log` 1827–1829, 1835, 1861–1893, 1919–1937; `r24f-manual-test-a/usb.log` 45, 71–109, 173–174; `r24g-usb-pme-verify/usb.log` 1549–1590, 1651–1652, 1689–1691. These live below the historical build workspace's `logs` directory. The later `r33c-prod-cert/usb.log` 19669–19678 and `r40-gmem-thermal-baseline/report.json` live under the current port artifact `logs` directory. These are distinct boots, not deltas from one run. Older test scripts explicitly reset PSCI counters; do not directly subtract those snapshots from one another.

## Current native/board split and real risks

- `xnu-patches/elden-24b156-platform-sleep.patch` keeps IOPMrootDomain `sleepSystem()` and `sleepKernel()`; `drivers/armcpu/ArmCpu.cpp` is a board-dependent adapter because the non-Apple ARM sleep implementation otherwise has no resume path. Secondary cores use PSCI CPU_OFF/CPU_ON. The boot core keeps only configured wake sources, waits in the established PSCI state, and returns through the original wake initializer. The watchdog is still periodically serviced. It can fall back to plain WFI on a denied PSCI call, so require actual successful PSCI time as well as native sleep entry/return. A `s2idle` CLI request returning success alone is not evidence that native sleep entered. **Never use `s2idle force` for qualification.** The optional test timer does not replace the native Power key wake.
- `xnu-patches/elden-24b156-psci-idle.patch` (and later idle-policy patches) accounts C4/CL5/SS3 calls per core. Opportunistic SS3 requires all cores idle, screen off, suitable deadline and UFS/DRV2 conditions. These counters measure invocation/residency of the platform call, not physical DDR/CX/AOSS rail state; they differ from the `s2idle` boot-core counter. Do not add their per-core times to the native sleep interval.
- Latest native sleep hooks in IOPMrootDomain request Wi-Fi, UFS and ADSP suspend before calling the platform; resume reverses that order. The current hooks print a nonzero return but continue into the native platform sleep. Test actual return codes and postwake functionality first; if a device is not quiesced, the correct next change is integrate it into normal IOPM power acknowledgements/preventers, not bypass the sleep checks or forcibly power its resources off.
- UFS `elden_ufs_system_sleep` waits for zero outstanding I/O and ≥15-ms Hibern8 idle spacing, then gates leaf-to-root branch votes. The final timeout exit only checks active-I/O/doorbell, not that the idle spacing condition itself was reached. `offMask` can also be partial; HWCG/voted branches and M-PHY symbolic branch checks are not a positive physical rail gate. Respect native storage quiescence, Auto-Hibern8, outstanding I/O and the no-retention PHY; never force-collapse those protected UFS GDSCs. First correlate repeated `pmstats deep/rsc/viol` reads and device driver counters before any proposed change. Resume correctness (all saved votes restored) and full gate observation must remain separate.
- Wi-Fi uses original worker-thread asynchronous MHI/STA sleep/resume requests behind the native PM transition. A `sys_suspend`/`sys_resume` pair and post-wake network reachability are separate proofs; no manual Wi-Fi standby toggles are needed for native qualification. GPU/display can already darken/collapse independently of system sleep. Record DSI off/on packets, A830 CX state and GPU fault counters plus actual panel rendering after wake.

## R41 blocker: actual device-tree sleep-disabled, not a failed boot

The R41 read-only native-timer preflight returned `INCOMPLETE` without changing the device. `configs/board.toml` has two inherited `sleep-disabled = 1` assignments (`[adt.defaults.u32]` and the iPadOS profile override). The original setting was introduced for the first boot-CPU milestone. The normal payload pack begins with a **frozen base ADT**, so merely editing that TOML does not change an existing packed payload. The actual R41 diagnostic `payload.img` member `EFI/UniXNU/Payloads/kernel.macho.adt` contains exactly one root `/defaults/sleep-disabled` four-byte property with value 1 (verified without modifying the image).

The native XNU `PE_get_default()` implementation looks in `/defaults`, not `/chosen`, and root-domain `dispatchPowerEvent(kPowerEventSystemBootCompleted)` sets `systemBooting=false` **before** loading `gSleepDisabledFlag` from that property. The flag is checked at the beginning of `checkSystemSleepAllowed`; while set, native policy correctly declines all system sleep. The diagnostic `snap=(... boot=1 ...)` and `lastErr=2` are both updated only when the native sleep check runs (and `gEldenPmSnapBooting` starts at 1). Therefore they can preserve the old pre-boot-completion check indefinitely; with no manual CLI override, loading the actual disabled flag itself establishes that the native boot-complete event ran. Do not forge a completion event, clear assertions, or use the existing runtime `s2idle enable`/`force` escape hatch for native qualification.

Use the independent offline opt-in helper to **clone** a fresh test payload from the exact existing pack, preserving all other FAT members and the audited input. Default release images/board profiles are unchanged. Its read-only inspection and an actual offline clone of R41 succeeded: the original hash and `/defaults/sleep-disabled=1` remained unchanged, the clone read back 0, and all 8 FAT file members were verified (each non-ADT file compared by length and SHA-256). The temporary validation clone was discarded, not booted or flashed.

```bash
# Inspect actual packed image (no writes)
python3 -B tools/elden_native_sleep_payload.py --payload <source>/payload.img

# Explicit opt-in: new destination image and a separate updated audit.
# The source manifest payload SHA must match the exact source image.
python3 -B tools/elden_native_sleep_payload.py \
  --payload <source>/payload.img --enable --out <test-candidate>/payload.img \
  --manifest <source>/payload-audit.json --manifest-out <test-candidate>/payload-audit.json
```

Point the existing RAM-image packing/verification step at this **new** payload. Boot only the RAM test image, then run the read-only sleep snapshot. Its actual `disabled=0` permits a native request, but native preventers still decide whether the system may sleep. No frequency, threshold, resource, system-sleep preventer, or watchdog policy is changed. The optional `xnu-patches/elden-24b156-r42-native-sleep-diag.patch` (not applied automatically or added to the default series) adds a monotonic observation of the actual native BootCompleted event and the raw/effective DT flag at that event: `nativeBootComplete=1 dtSleepDisabled=0 bootEffectiveDisabled=0`. It never invokes or overrides any sleep check; `snap.boot` remains explicitly a last-check cache. It dry-runs against the R41 XNU source; full kernel build and on-device validation remain pending. The ADT-only experiment does not need additional kernel text if segment headroom is tight.

## Reproducible test, same boot, no counter resets

The new `tools/elden_deepsleep.py` defaults to a read-only snapshot. The active modes below require an awake tablet on its test Home/Lock screen, no competing USB serial reader, and an explicitly chosen bounded test. Native modes require the already-configured PSCI SS3 state and physical Power backup wake; they refuse disabled/forced/incomplete native sleep, and don't alter existing wake flags or sleep policy. They use `s2idle sleep N` (non-force), restore the previous test timer on the original boot, and tolerate USB CDC disappearing/reappearing. A timer rollback pending after a transport failure is made explicit; inspect the tablet rather than blindly retrying commands.

```bash
# Read-only snapshot, no screen or policy changes
python3 -B tools/elden_deepsleep.py --out <logs>/sleep-inventory

# Screen-off standby with only boundary snapshots, no native sleep request
python3 -B tools/elden_deepsleep.py --mode standby --seconds 60 \
  --out <logs>/standby-60 --boot-log <same-boot-usb.log> --capture

# Native system sleep with bounded timer and physical Power backup
python3 -B tools/elden_deepsleep.py --mode native-timer --seconds 30 \
  --out <logs>/native-30 --boot-log <same-boot-usb.log> --capture --postwake-ui

# Test native Power wake separately. Press the actual physical Power button
# once after the tablet entered native sleep and at least two seconds elapsed.
python3 -B tools/elden_deepsleep.py --mode native-physical --seconds 45 \
  --out <logs>/native-physical --boot-log <same-boot-usb.log> --capture
```

`--boot-log` reads the same test boot's originating device address and only does LAN ping + `/health` after wake, never scanning. Alternatively pass the explicit private address of the attached device via `--wifi-host`. `--capture` produces a real USB panel screenshot; inspect the lockscreen/HEIC content (successful PNG transfer alone isn't a pixel-quality pass). `--postwake-ui` runs the same panel-content Home page-stress workload and strict 120 Hz gate as `elden_fluidity.py`, so require the test device be unlocked/able to return to Home. Use standalone `--wallpaper --only ...` tests afterward as necessary. Do not poll screenshots, HTTP, or GPU statistics during the sleep dwell.

The report deliberately separates native entry/return, latest sleep duration vs cumulative PSCI delta, wake reason, continuous-time offset, per-core idle residency, firmware collapse deltas, UFS/ADSP/Wi-Fi suspend/resume telemetry, GPU health, and postwake checks. `CYCLE_PASS_COLLAPSE_UNPROVEN` is **not** full deep-sleep qualification; it means the tested cycle completed but no complete physical rail-counter evidence. `--require-firmware-collapse` asks for positive observed deltas in all three firmware domains, not a lowered threshold. This remains evidence of firmware accounting, and external power measurement should also be made on comparable battery/USB and workload conditions. `--seconds` is bounded 5–120 seconds; validate short cycles before longer unattended standby. If firmware `pmstats` counters remain zero, compare read-only `pmstats deep`, `pmstats rsc` and `pmstats viol` snapshots around the same test to determine which votes or diagnostics actually block full collapse; don't blindly program alternate TCS masks. To verify true unplugged standby, coordinate physical USB disconnect/reconnect with the physical wake test and independent battery measurement after the safe timer behavior is proven, without adding changes to the driver's native resource policy.

Offline parse is supported for saved before/after/cycle logs. It requires the same boot and no counter resets.

```bash
python3 -B tools/elden_deepsleep.py --mode native-timer --seconds 30 \
  --out <logs>/offline-analysis \
  --offline <before.snapshot.log> <after.snapshot.log> <cycle-events.log>
python3 -B -m unittest discover -s tools -p 'test_elden_deepsleep.py' -v
python3 -B drivers/armcpu/tools/check-sleep-host.py
```

No R40 USB sleep/wake operation was run as part of the source-only audit; the actual candidate must still run these tests. Preserve the original production image and use a controlled RAM-boot candidate until confirmed.


## R42 native 30-second timer cycle — real tablet

A separate RAM payload was cloned with exactly `/defaults/sleep-disabled=0`; other FAT payload members were hash-identical to the R42 compact image. No runtime force/enable override was used. The physical tablet accepted `demand_sleep rc=0x0`, entered `IOCPUSleepKernel`, passed through the native hook and awoke on its bounded 30-second in-hook timer. Raw local evidence: `r42-native-sleep-boot`, `r42-native-sleep-live`.

- Sleep entry/exit counters each advanced once, same-boot monotonic continuity was verified and no new boot or panic marker was seen. `asleep=30006ms`; two accepted PSCI calls totalled 29998ms with zero denied/error; continuous-minus-absolute sleep offset advanced 30007ms. No CPU-off failure. The temporary timer was restored to its original zero value.
- Real panel sleep and wake, GPU collapse/resume markers, Wi-Fi suspend/resume and UFS full gate (`saved/off=511`) followed by `saved/on=511` all observed. GPU health delta zero. Real postwake Wi-Fi ping loss 0%, HTTP health 10/10, Home stress 98.45% <=10.5ms and zero >=50ms gaps, with no health failures. Authenticated original-resolution 1904×3040 screenshot verified intact wallpaper, Home and Wi-Fi indication.
- Per-core summed idle deltas C4/CL5/SS3 58470/8065/4389 core-ms reflect the boundary snapshots, not the 30-second hook residency. The separate exact hook accounting establishes native sleep and timed wake. Firmware AOSS/CXSD/DDR collapse counters did not advance or establish rail-level collapse; do not claim complete SoC collapse, energy-saving watts, or physical-key wake from this run.

Result: **CYCLE_PASS_COLLAPSE_UNPROVEN**. Native 30-second timer suspend/resume on this test payload is demonstrated, but repeated physical wake, firmware rail/DDR residency and characterized long standby energy remain open. Keep the ordinary release sleep-disabled policy until its remaining native regression gates close.

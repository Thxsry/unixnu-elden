# R40 screen-on thermal and idle-state investigation

The user's concern was high-Tier thermal trips during relatively light interactive use. This is not solved by lowering the maximum frequency or weakening the trip thresholds. It also must not replace the system-motion mainline (`FLUIDITY-ROADMAP.md`).

## Reproduction and attribution

In the normal R40 GMEM mixed-motion run the cumulative `t3` counter reached 15 and CPU1 peak reached 91.9 C. `t3` was a count of **upward transitions to tier 3 or tier 4**, including 3→4; it did not measure the duration or number of independent overheating episodes. The highest raw sensor reading must not be dismissed as a statistics-only problem.

An independent, low-observer-overhead workload was implemented in `tools/elden_thermal.py`. It reads SCMI and PSCI statistics at phase boundaries without changing OPPs, reset counters, generating panel-frame dumps or streaming GPU diagnostics while swiping. The original R40 candidate reproduced 2 high-tier transitions during 38 s of real warm Bilibili feed swipes, with 91 tier-1 and 17 tier-2 upward transitions and just 0.4% summed C4/CL5 core residency. The light Home swipes had no high-tier transition. Distinguish continuous content load, the instrumented full suite, and light Home work.

The experimental XNU patch adds exact high-tier episode counts, time in tier >=3, separate tier-4 entries, sensor indices and event-time workload/OPP context, while retaining the original combined counter. Matched policy-off and policy-on RAM images use identical kernel, GPU plugin, 256 MiB pool, selective GMEM, 120 Hz mode, Wi-Fi and native assets; only `elden-ui-power=0/1` differs.

## Policy without reducing the OPP ceiling

The original governor extends a global interactive hold; the idle code disallows C4 on **all** CPUs for the entire hold, even core(s) with no recent work and a long next timer interval. The new opt-in policy preserves the original shallow idle behavior on recently busy interactive CPUs but allows the existing hardware C4 state on an otherwise idle CPU whose hardware timer is at least 4 ms away. This saves idle power; it does not change the selected OPP or cap for real work. The original C4/CL5/SS3 checks and thermal safeguards remain.

The extra custom work-interval hint can also be gated by native recorded deadline slack, and redundant governor wakes coalesced. The context-switch hint no longer treats the Prime frequency intentionally limited by tier >=2 as a cold-core under-vote; genuine runnable starvation remains a separate cue. In these actual runs the separate native **work-interval** callback counters were zero (the original combined `wi_notifies` also counted context switches), so it would be wrong to attribute the measured C4 improvement to filtering work-interval callbacks.

| Matched phase | Policy 0 C4/CL5 | Policy 1 C4/CL5 | Tier 3+ rising trips | Tier 1 trips |
|---|---:|---:|---:|---:|
| Idle Home, 30 s | 89.2% | 90.6% | 0 → 0 | 0 → 0 |
| Light Home swipes, 38 s | 0.45% | 75.63% | 0 → 0 | 0 → 0 |
| Warm Bilibili swipes, 38 s | 0.22% | 47.00% | 2 → 2 | 77 → 59 |

Both images reached NCC0 3532 MHz and Prime 4320 MHz. The Bilibili high-tier dwell was 44 ms versus 49 ms; **the Tier 3 hotspot problem is not fixed**, despite major reduction of wasted idle residency. Frequency-vote count in that phase rose from 429 to 541, so do not claim all power overhead has fallen. One high-tier event in the policy-off run logged CPU1 83.0 C, OPPs 13/13, Prime utilization 100%; 24 ms later the selected hottest CPU1 sensor was different and reported 64.5 C. Policy-on still recorded 86.5 C Prime spikes at maximum OPP. These are short sampled hotspot transitions, not sustained package temperature. Do not filter or relax them without native sensor evidence. Next work: attribute actual busy work and native scheduling/thermal behavior, preserve OPP ceilings, measure physical power with a fixed native workload, and verify the user's mainline frame cadence.

The policy-on normal image completed 26 real motion captures after thermal testing. Compared with the previous mixed-use R40 GMEM run on the matched 16 system cases, smooth intervals were 87.40% → 87.23% and >=50 ms gaps 15 → 17; the 10 matched Bilibili captures changed 87.77% → 91.02% with 0 → 4 severe gaps. Home stress remained 97.6–99.2%, Settings stress 98.9–99.2%, both passes in each. This is a mixed result with different prior cache/thermal state, not a universal performance or thermal qualification. Keep the policy optional and assess the full mainline suite on subsequent candidates.

## Reproduce

```bash
python3 -B tools/elden_thermal.py --out /path/to/thermal --idle-seconds 30 \
  --cycles 12 --rest 1.2 --bilibili
```

`UI_POWER_POLICY=1` opts into the experimental build; normal release defaults remain unchanged until the motion, thermal and stability gates pass. The actual power figure requires a characterized electrical source and battery charge/discharge state, not a conclusion from lower temperature or improved C-state residency alone. The screen-on policy is not proof of system-wide deep sleep.

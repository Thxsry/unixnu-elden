/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual AW88461 Stereo Speakers + WCD9395 Dual Analog Microphones kernel driver entry (24B156).
 * Config via /chosen u32 OR boot-args (default 0 = completely inert):
 *   elden-audio      : 0=off, 1=Phase 1A (I2C9+AW88461), 2=Phase 1B (+ADSP tone), 3=Phase 1C (CoreAudio speakers)
 *   elden-audio-tone : 1=1.2s stereo 440 Hz @ -30 dBFS (default), 2=L 440 Hz / R 660 Hz / Stereo 440 Hz walk
 *   elden-audio-vol  : AW88461 hardware volume 0..1023 (default 900; 1023=0 dB relative to profile_volume)
 *   elden-audio-ceil : digital limiter ceiling dBFS (default 12 = -12 dBFS, clamped 3..40)
 *   elden-mic        : 0=off (inert), 1=Phase 1 WCD9395+SWR2+ADSP TX 0.5s probe, 2=Phase 2 live CoreAudio input
 *   elden-mic-gain   : WCD9395 ADC1/ADC2 analog PGA gain 1..20 (default 12 = +18 dB, TB322FC Android/Linux)
 *   elden-mic-ch     : 1=mono AMIC1, 2=stereo AMIC1(L)+AMIC4(R) (default 2) */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Safe to call once from LegacyDisplayProbe / platform startup; inert unless elden-audio >= 1. */
void elden_audio_probe(void);

/* True while boot-time ELDEN-MIC probe is still pending/running (used by haptics self-test to avoid chassis vibration). */
bool elden_audio_mic_probe_pending(void);

#ifdef __cplusplus
}
#endif

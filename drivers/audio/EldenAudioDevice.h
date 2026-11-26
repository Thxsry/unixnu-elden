/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Phase 1C IOAudio2Device subclass for TB322FC Dual AW88461 Stereo Speakers on iPadOS 27.2.1 (24B156). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_AUD_RING_FRAMES    4800u  /* 100 ms @ 48 kHz = 10 * 480-frame ADSP periods */
#define ELDEN_AUD_RING_BYTES     (ELDEN_AUD_RING_FRAMES * 4u) /* 19,200 B stereo S16_LE */
#define ELDEN_AUD_STREAM_ID      1u     /* Output stream ('spkr') */
#define ELDEN_AUD_IN_STREAM_ID   2u     /* Input stream ('mic ' 0x6d696320, gated by enable_input) */
#define ELDEN_AUD_CTRL_VOL_ID      1u
#define ELDEN_AUD_CTRL_MUTE_ID     2u
#define ELDEN_AUD_CTRL_MIC_SRC_ID  3u
#define ELDEN_AUD_VOL_STEPS        192u   /* 0..192 -> -36.0..0.0 dB in 0.1875 dB steps */

typedef struct {
    void *ctx;
    int  (*on_start_io)(void *ctx);
    void (*on_stop_io)(void *ctx);
    void (*on_volume)(void *ctx, uint32_t raw_step, uint32_t max_steps, bool muted);
    bool enable_speaker; /* true = publish native 'bltn' "Speaker" IOAudio2Device */
    bool enable_input;   /* true = publish native 'bltn' "DigitalMic" IOAudio2Device */
    int  (*on_in_start_io)(void *ctx);
    void (*on_in_stop_io)(void *ctx);
} EldenAudioDeviceHooks;

typedef struct {
    int registered;
    int created;
    int attached;
    int started;
    int mic_started;
} EldenAudioDeviceState;

/* Lazily registers EldenAudioDevice OSMetaClass, creates/attaches/starts Speaker and/or DigitalMic under IOResources. */
int elden_audio_device_publish(const EldenAudioDeviceHooks *hooks, EldenAudioDeviceState *out_state);

/* Access the shared stereo S16_LE output/input rings (19,200 B each) and 40-byte IOAudio2EngineStatus. */
int16_t *elden_audio_device_ring_pcm(uint32_t *out_ring_frames);
int16_t *elden_audio_device_in_ring_pcm(uint32_t *out_ring_frames);
void elden_audio_device_update_status(uint64_t sample_time, uint64_t host_time, bool bump_seed);
void elden_audio_device_update_in_status(uint64_t sample_time, uint64_t host_time, bool bump_seed);
void elden_audio_device_get_vol(uint32_t *raw_step, bool *muted);
uint64_t elden_audio_device_client_pos(void);
uint64_t elden_audio_device_client_in_pos(void);
/* Returns currently selected mic source FourCC ('imic'=top/ch0, 'smic'=back/ch1, 0=stereo/both). */
uint32_t elden_audio_device_mic_source(void);

#ifdef __cplusplus
}
#endif

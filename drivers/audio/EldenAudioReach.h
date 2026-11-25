/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC) AudioReach GPR packet encoder/decoder + integer stereo/L-R tone + -12 dBFS limiter.
 *
 * Critical SM8750 quirks (verified from tb322fc-linux-kernel commits 26f3c962b2ae & c63bad7b8e64):
 *   1. APM commands (dst_port = 1) MUST use src_port = 3 (ELDEN_GPR_PORT_APM).
 *   2. PRM commands (dst_port = 2) MUST use src_port = 7 (ELDEN_GPR_PORT_PRM).
 *   3. WR_SHMEM endpoint (dst_port = 0x6001) uses dynamic client port 0x2001 (ELDEN_GPR_PORT_DATA).
 *   4. SECONDARY_MI2S_RX uses LPAIF (0), SECONDARY (1), SD1 (2), WS_INTERNAL (1), 48 kHz, S16_LE, 2 ch.
 *   5. Device BE graph (0x4005) MUST complete GRAPH_START BEFORE AW88461 power-up & BEFORE FE start! */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* GPR header constants. */
#define ELDEN_GPR_HEADER_BYTES      24u
#define ELDEN_GPR_VERSION           0u
#define ELDEN_GPR_DOMAIN_ADSP       2u
#define ELDEN_GPR_DOMAIN_APPS       3u
#define ELDEN_GPR_MAX_PACKET        512u

/* Verified TB322FC SM8750 GPR ports. */
#define ELDEN_GPR_DST_APM           1u
#define ELDEN_GPR_DST_PRM           2u
#define ELDEN_GPR_PORT_APM          3u      /* SM8750 downstream APM static client port */
#define ELDEN_GPR_PORT_PRM          7u      /* SM8750 downstream PRM static client port */
#define ELDEN_GPR_PORT_DATA         0x2001u /* Dynamic port for WR_SHMEM playback endpoint */
#define ELDEN_GPR_PORT_CAP_DATA     0x2002u /* Dynamic port for RD_SHMEM capture endpoint */

/* GPR / AudioReach opcodes. */
#define ELDEN_AR_OP_GRAPH_OPEN      0x01001000u
#define ELDEN_AR_OP_GRAPH_PREPARE   0x01001001u
#define ELDEN_AR_OP_GRAPH_START     0x01001002u
#define ELDEN_AR_OP_GRAPH_STOP      0x01001003u
#define ELDEN_AR_OP_GRAPH_CLOSE     0x01001004u
#define ELDEN_AR_OP_SET_CFG         0x01001006u
#define ELDEN_AR_OP_MEM_MAP         0x0100100Cu
#define ELDEN_AR_OP_MEM_UNMAP       0x0100100Du
#define ELDEN_AR_OP_PRM_REQUEST     0x0100100Fu
#define ELDEN_AR_OP_PRM_RELEASE     0x01001010u
#define ELDEN_AR_OP_GET_SPF_STATE   0x01001021u
#define ELDEN_AR_OP_MEM_MAP_DONE    0x02001001u
#define ELDEN_AR_OP_PRM_REQ_DONE    0x02001002u
#define ELDEN_AR_OP_PRM_REL_DONE    0x02001003u
#define ELDEN_AR_OP_BASIC_RESULT    0x02001005u
#define ELDEN_AR_OP_SPF_STATE       0x02001007u
#define ELDEN_AR_OP_WRITE           0x0400100Au
#define ELDEN_AR_OP_READ            0x0400100Bu /* DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2 */
#define ELDEN_AR_OP_WRITE_DONE      0x05001004u
#define ELDEN_AR_OP_READ_DONE       0x05001005u /* DATA_CMD_RSP_RD_SH_MEM_EP_DATA_BUFFER_DONE_V2 */

/* Module IDs & TB322FC topology instance IDs (Lenovo-Y700-Gen4.m4). */
#define ELDEN_AR_MOD_WR_SHMEM          0x07001000u
#define ELDEN_AR_MOD_RD_SHMEM          0x07001001u
#define ELDEN_AR_MOD_PCM_CNV           0x07001003u
#define ELDEN_AR_MOD_PCM_ENC           0x07001004u
#define ELDEN_AR_MOD_PCM_DEC           0x07001005u
#define ELDEN_AR_MOD_I2S_SINK          0x0700100Au
#define ELDEN_AR_MOD_CODEC_DMA_SOURCE  0x07001024u

#define ELDEN_AR_SG_PLAY            0x4001u
#define ELDEN_AR_SG_CAPTURE         0x4003u
#define ELDEN_AR_SG_SPEAKER         0x4005u
#define ELDEN_AR_SG_MIC             0x4008u
#define ELDEN_AR_IID_PLAY_SHMEM     0x6001u
#define ELDEN_AR_IID_PLAY_DEC       0x6002u
#define ELDEN_AR_IID_PLAY_CNV       0x6003u
#define ELDEN_AR_IID_CAP_CNV        0x6022u
#define ELDEN_AR_IID_CAP_ENC        0x6023u
#define ELDEN_AR_IID_CAP_SHMEM      0x6024u
#define ELDEN_AR_IID_SPEAKER_I2S    0x6051u
#define ELDEN_AR_IID_MIC_DMA        0x6080u

/* Secondary MI2S SD1 + TX CODEC_DMA + PRM clock/vote constants. */
#define ELDEN_AR_I2S_SECONDARY      1u
#define ELDEN_AR_I2S_SD1            2u
#define ELDEN_AR_I2S_WS_INTERNAL    1u
#define ELDEN_AR_LPAIF_RXTX         1u
#define ELDEN_AR_CODEC_TX3          4u
#define ELDEN_AR_CLK_SEC_MI2S_IBIT  0x102u
#define ELDEN_AR_CLK_TX_CORE_MCLK   0x30Cu
#define ELDEN_AR_CLK_COUPLE_NO      1u
#define ELDEN_AR_TX_MCLK_HZ         19200000u
#define ELDEN_AR_TX_MCLK_ALT_HZ     9600000u
#define ELDEN_AR_HW_MACRO_VOTE      1u
#define ELDEN_AR_HW_DCODEC_VOTE     2u

#define ELDEN_AUD_RATE              48000u
#define ELDEN_AUD_BITS              16u
#define ELDEN_AUD_CHANNELS          2u
#define ELDEN_AUD_IBIT_HZ           (ELDEN_AUD_RATE * ELDEN_AUD_BITS * ELDEN_AUD_CHANNELS) /* 1,536,000 Hz */
#define ELDEN_AUD_PERIOD_FRAMES     480u  /* 10 ms */
#define ELDEN_AUD_PERIOD_BYTES      (ELDEN_AUD_PERIOD_FRAMES * ELDEN_AUD_CHANNELS * 2u)    /* 1920 B */
#define ELDEN_AUD_DMA_BYTES         0x10000u /* 64 KiB physically contiguous < 4 GiB */
#define ELDEN_AUD_CAP_DMA_OFFSET    0x8000u  /* Second 32 KiB half for TX capture periods */

/* Packet builders (return packet byte length, or 0 on error). */
uint32_t elden_ar_get_spf_state(uint8_t *out, uint32_t cap, uint32_t token);
uint32_t elden_ar_prm_clk(uint8_t *out, uint32_t cap, uint32_t token, uint32_t clock_id, uint32_t hz, uint32_t attr);
uint32_t elden_ar_prm_hw_vote(uint8_t *out, uint32_t cap, uint32_t token, uint32_t hw_block, bool enable);
uint32_t elden_ar_prm_sec_mi2s_clk(uint8_t *out, uint32_t cap, uint32_t token, uint32_t hz);
uint32_t elden_ar_mem_map(uint8_t *out, uint32_t cap, uint32_t token, uint64_t dsp_addr, uint32_t bytes);
uint32_t elden_ar_mem_unmap(uint8_t *out, uint32_t cap, uint32_t token, uint32_t handle);
uint32_t elden_ar_open_speaker_be(uint8_t *out, uint32_t cap, uint32_t token);
uint32_t elden_ar_config_speaker_be(uint8_t *out, uint32_t cap, uint32_t token);
uint32_t elden_ar_open_playback_fe(uint8_t *out, uint32_t cap, uint32_t token);
uint32_t elden_ar_config_playback_fe(uint8_t *out, uint32_t cap, uint32_t token);
uint32_t elden_ar_config_playback_shmem(uint8_t *out, uint32_t cap, uint32_t token);
uint32_t elden_ar_open_mic_be(uint8_t *out, uint32_t cap, uint32_t token);
uint32_t elden_ar_config_mic_be(uint8_t *out, uint32_t cap, uint32_t token, uint16_t channels, uint32_t channel_mask);
uint32_t elden_ar_open_capture_fe(uint8_t *out, uint32_t cap, uint32_t token);
uint32_t elden_ar_config_capture_fe(uint8_t *out, uint32_t cap, uint32_t token, uint16_t channels);
uint32_t elden_ar_graph_cmd(uint8_t *out, uint32_t cap, uint32_t token, uint32_t opcode, uint32_t sg);
uint32_t elden_ar_write_buf(uint8_t *out, uint32_t cap, uint32_t token, uint64_t dsp_addr, uint32_t handle, uint32_t bytes);
uint32_t elden_ar_read_buf(uint8_t *out, uint32_t cap, uint32_t token, uint64_t dsp_addr, uint32_t handle, uint32_t bytes);

/* Convert a < 4 GiB physical address to ADSP AudioReach address for primary SID 0x1001. */
static inline uint64_t elden_ar_dsp_addr(uint64_t pa, uint16_t primary_sid)
{
    return (pa & 0xffffffffull) | ((uint64_t)(primary_sid & 0xfu) << 32);
}

enum EldenArReplyKind {
    EldenArBad = -1,
    EldenArUnknown = 0,
    EldenArBasicResult = 1,
    EldenArMapped = 2,
    EldenArWriteDone = 3,
    EldenArSpfState = 4,
    EldenArPrmDone = 5,
    EldenArReadDone = 6,
};

typedef struct {
    uint32_t opcode, token, src_port, dst_port;
    uint32_t result_opcode, status, handle;
    uint64_t address;
    uint32_t data_bytes, offset;
} EldenArReply;

int elden_ar_parse_reply(const uint8_t *in, uint32_t len, EldenArReply *out);

/* ---------------- Integer Microphone PCM Capture Diagnostics (Zero FP/SIMD) ---------------- */

typedef struct {
    uint32_t frames;
    uint32_t nonzero_l, nonzero_r;
    uint32_t peak_l, peak_r;
    uint32_t zcr_l, zcr_r;
    uint64_t sum_abs_l, sum_abs_r;
    int16_t  prev_l, prev_r;
    bool     have_prev;
} EldenMicStats;

void elden_mic_stats_init(EldenMicStats *s);
void elden_mic_stats_feed(EldenMicStats *s, const int16_t *pcm, uint32_t frames, uint16_t channels);
uint32_t elden_mic_stats_mean_abs(uint64_t sum_abs, uint32_t frames);
uint32_t elden_mic_stats_est_hz(uint32_t zcr, uint32_t frames, uint32_t sample_rate);

/* ---------------- Integer Tone Generator & -12 dBFS Look-Ahead Peak Limiter ---------------- */

enum EldenToneChannelMask {
    EldenToneLeft   = 1u << 0,
    EldenToneRight  = 1u << 1,
    EldenToneStereo = EldenToneLeft | EldenToneRight,
};

typedef struct {
    uint32_t phase, step;
    int32_t gain;
    uint32_t frames, frame, fade;
    uint8_t ch_mask;
} EldenTone;

int32_t elden_tone_gain_db(uint32_t atten_db);
void elden_tone_init(EldenTone *t, uint32_t hz, uint32_t ms, uint32_t atten_db, uint8_t ch_mask);
void elden_tone_fill(EldenTone *t, int16_t *dst_stereo, uint32_t frames);
static inline bool elden_tone_done(const EldenTone *t) { return t->frame >= t->frames; }

#define ELDEN_LIM_BLOCK        48u     /* 1 ms look-ahead at 48 kHz */
#define ELDEN_LIM_UNITY        65536u  /* Q16 */
#define ELDEN_LIM_DEFAULT_DB   12u     /* -12 dBFS safe speaker coil protection */

typedef struct {
    uint32_t ceiling_db;
    int32_t ceiling, knee;
    uint32_t gain, held_need;
    int16_t held[ELDEN_LIM_BLOCK * ELDEN_AUD_CHANNELS];
    uint32_t blocks, limited, min_gain, peak_in, peak_out, clamps;
} EldenLimiter;

void elden_limiter_init(EldenLimiter *l, uint32_t ceiling_db);
void elden_limiter_reset(EldenLimiter *l);
void elden_limiter_run(EldenLimiter *l, const int16_t *in, int16_t *out, uint32_t frames);

#ifdef __cplusplus
}
#endif

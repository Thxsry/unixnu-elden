/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P AudioReach GPR codec + integer stereo/L-R tone + -12 dBFS look-ahead peak limiter. */
#include "EldenAudioReach.h"
#include <string.h>

/* AudioReach APM parameter IDs (Linux sound/soc/qcom/qdsp6/audioreach.h). */
#define PARAM_HEADER            16u
#define CMD_HEADER              16u
#define PARAM_CONTAINER_CONFIG  0x08001000u
#define PARAM_SG_CONFIG         0x08001001u
#define PARAM_MODULE_LIST       0x08001002u
#define PARAM_MODULE_PROP       0x08001003u
#define PARAM_MODULE_CONN       0x08001004u
#define PARAM_SG_LIST           0x08001005u
#define PARAM_PCM_OUTPUT        0x08001008u
#define PARAM_MEDIA_FORMAT      0x0800100Cu
#define PROP_SG_PERF            0x0800100Eu
#define PROP_SG_DIRECTION       0x0800100Fu
#define PROP_SG_SCENARIO        0x08001010u
#define PROP_CONT_CAPS          0x08001011u
#define PROP_CONT_POS           0x08001012u
#define PROP_CONT_STACK         0x08001013u
#define PROP_CONT_DOMAIN        0x08001014u
#define PROP_PORT_INFO          0x08001015u
#define PARAM_HW_EP_MF          0x08001017u
#define PARAM_FRAME_SIZE_FACTOR 0x08001018u
#define PARAM_I2S_INTF          0x08001019u
#define PARAM_PRM_HW_CLOCK      0x0800102Cu
#define PARAM_PRM_HW_CORE       0x08001032u
#define PARAM_CODEC_DMA_INTF    0x08001063u
#define PARAM_HW_EP_POWER_MODE  0x08001176u
#define CONTAINER_GC            0x0B001001u
#define MEDIA_PCM               0x09001000u
#define SCENARIO_PLAYBACK       1u
#define SCENARIO_RECORD         2u
#define POS_STREAM              1u
#define POS_GLOBAL_DEV          4u

typedef struct { uint8_t *p; uint32_t n, cap; bool bad; } W;

static void put8(W *w, uint32_t v)  { if (w->n + 1u > w->cap) { w->bad = true; return; } w->p[w->n++] = (uint8_t)v; }
static void put16(W *w, uint32_t v) { put8(w, v); put8(w, v >> 8); }
static void put32(W *w, uint32_t v) { put16(w, v); put16(w, v >> 16); }
static void pad_to(W *w, uint32_t end) { while (!w->bad && w->n < end) put8(w, 0); }
static uint32_t align8(uint32_t v)  { return (v + 7u) & ~7u; }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void set32(W *w, uint32_t at, uint32_t v) {
    if (at + 4u <= w->n) {
        w->p[at] = (uint8_t)v; w->p[at+1] = (uint8_t)(v >> 8);
        w->p[at+2] = (uint8_t)(v >> 16); w->p[at+3] = (uint8_t)(v >> 24);
    }
}

static void gpr_begin(W *w, uint8_t *out, uint32_t cap, uint32_t src_port, uint32_t dst_port, uint32_t token, uint32_t opcode)
{
    w->p = out;
    w->n = 0;
    w->cap = (cap < ELDEN_GPR_MAX_PACKET) ? cap : ELDEN_GPR_MAX_PACKET;
    w->bad = (out == NULL);
    put32(w, 0);
    put32(w, ELDEN_GPR_DOMAIN_ADSP | (ELDEN_GPR_DOMAIN_APPS << 8));
    put32(w, src_port);
    put32(w, dst_port);
    put32(w, token);
    put32(w, opcode);
}

static uint32_t gpr_finish(W *w)
{
    if (w->bad) return 0;
    set32(w, 0, (ELDEN_GPR_VERSION & 0xfu) | ((ELDEN_GPR_HEADER_BYTES / 4u) << 4) | (w->n << 8));
    return w->n;
}

static uint32_t cmd_begin(W *w) { uint32_t at = w->n; put32(w, 0); put32(w, 0); put32(w, 0); put32(w, 0); return at; }
static void cmd_end(W *w, uint32_t at) { set32(w, at + 12u, w->n - at - CMD_HEADER); }
static uint32_t param_begin(W *w, uint32_t iid, uint32_t id) { uint32_t at = w->n; put32(w, iid); put32(w, id); put32(w, 0); put32(w, 0); return at; }
static void param_end(W *w, uint32_t at) { pad_to(w, at + align8(w->n - at)); set32(w, at + 8u, w->n - at - PARAM_HEADER); }

typedef struct { uint32_t mid, iid, in_p, out_p; } ModDesc;
typedef struct { uint32_t from, to; } LinkDesc;

static uint32_t graph_open(uint8_t *out, uint32_t cap, uint32_t token, uint32_t sg, uint32_t dir,
                           uint32_t scenario, uint32_t pos,
                           const ModDesc *m, unsigned nmod, const LinkDesc *l, unsigned nlink)
{
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_APM, ELDEN_GPR_DST_APM, token, ELDEN_AR_OP_GRAPH_OPEN);
    uint32_t cmd = cmd_begin(&w);
    uint32_t at = param_begin(&w, ELDEN_GPR_DST_APM, PARAM_SG_CONFIG);
    put32(&w, 1); put32(&w, sg); put32(&w, 3);
    put32(&w, PROP_SG_PERF);      put32(&w, 4); put32(&w, 2);   /* low latency */
    put32(&w, PROP_SG_DIRECTION); put32(&w, 4); put32(&w, dir);
    put32(&w, PROP_SG_SCENARIO);  put32(&w, 4); put32(&w, scenario);
    param_end(&w, at);

    at = param_begin(&w, ELDEN_GPR_DST_APM, PARAM_CONTAINER_CONFIG);
    put32(&w, 1); put32(&w, sg); put32(&w, 4);
    put32(&w, PROP_CONT_CAPS);   put32(&w, 8); put32(&w, 1); put32(&w, CONTAINER_GC);
    put32(&w, PROP_CONT_POS);    put32(&w, 4); put32(&w, pos);
    put32(&w, PROP_CONT_STACK);  put32(&w, 4); put32(&w, 8192);
    put32(&w, PROP_CONT_DOMAIN); put32(&w, 4); put32(&w, ELDEN_GPR_DOMAIN_ADSP);
    param_end(&w, at);

    at = param_begin(&w, ELDEN_GPR_DST_APM, PARAM_MODULE_LIST);
    put32(&w, 1); put32(&w, sg); put32(&w, sg); put32(&w, nmod);
    for (unsigned i = 0; i < nmod; ++i) { put32(&w, m[i].mid); put32(&w, m[i].iid); }
    param_end(&w, at);

    at = param_begin(&w, ELDEN_GPR_DST_APM, PARAM_MODULE_PROP);
    put32(&w, nmod);
    for (unsigned i = 0; i < nmod; ++i) {
        put32(&w, m[i].iid); put32(&w, 1); put32(&w, PROP_PORT_INFO); put32(&w, 8);
        put32(&w, m[i].in_p); put32(&w, m[i].out_p);
    }
    param_end(&w, at);

    at = param_begin(&w, ELDEN_GPR_DST_APM, PARAM_MODULE_CONN);
    put32(&w, nlink);
    for (unsigned i = 0; i < nlink; ++i) {
        put32(&w, l[i].from); put32(&w, 1u); put32(&w, l[i].to); put32(&w, 2u);
    }
    param_end(&w, at);
    cmd_end(&w, cmd);
    return gpr_finish(&w);
}

uint32_t elden_ar_get_spf_state(uint8_t *out, uint32_t cap, uint32_t token)
{
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_APM, ELDEN_GPR_DST_APM, token, ELDEN_AR_OP_GET_SPF_STATE);
    return gpr_finish(&w);
}

uint32_t elden_ar_prm_clk(uint8_t *out, uint32_t cap, uint32_t token, uint32_t clock_id, uint32_t hz, uint32_t attr)
{
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_PRM, ELDEN_GPR_DST_PRM, token,
              hz ? ELDEN_AR_OP_PRM_REQUEST : ELDEN_AR_OP_PRM_RELEASE);
    uint32_t cmd = cmd_begin(&w);
    uint32_t at = param_begin(&w, ELDEN_GPR_DST_PRM, PARAM_PRM_HW_CLOCK);
    put32(&w, 1u);
    put32(&w, clock_id);
    if (hz) {
        put32(&w, hz);
        put32(&w, attr);
        put32(&w, 0u); /* default root */
    }
    set32(&w, at + 8u, w.n - at - PARAM_HEADER); /* PRM clock payload is exact (not 8-byte padded) */
    cmd_end(&w, cmd);
    return gpr_finish(&w);
}

uint32_t elden_ar_prm_hw_vote(uint8_t *out, uint32_t cap, uint32_t token, uint32_t hw_block, bool enable)
{
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_PRM, ELDEN_GPR_DST_PRM, token,
              enable ? ELDEN_AR_OP_PRM_REQUEST : ELDEN_AR_OP_PRM_RELEASE);
    uint32_t cmd = cmd_begin(&w);
    uint32_t at = param_begin(&w, ELDEN_GPR_DST_PRM, PARAM_PRM_HW_CORE);
    put32(&w, hw_block);
    set32(&w, at + 8u, w.n - at - PARAM_HEADER); /* PRM core vote payload is exact (4 B) */
    cmd_end(&w, cmd);
    return gpr_finish(&w);
}

uint32_t elden_ar_prm_sec_mi2s_clk(uint8_t *out, uint32_t cap, uint32_t token, uint32_t hz)
{
    return elden_ar_prm_clk(out, cap, token, ELDEN_AR_CLK_SEC_MI2S_IBIT, hz, ELDEN_AR_CLK_COUPLE_NO);
}

uint32_t elden_ar_mem_map(uint8_t *out, uint32_t cap, uint32_t token, uint64_t dsp_addr, uint32_t bytes)
{
    if (!bytes || bytes > 0xfffff000u) return 0;
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_APM, ELDEN_GPR_DST_APM, token, ELDEN_AR_OP_MEM_MAP);
    put16(&w, 3u); put16(&w, 1u); put32(&w, 0u);
    put32(&w, (uint32_t)dsp_addr);
    put32(&w, (uint32_t)(dsp_addr >> 32));
    put32(&w, (bytes + 4095u) & ~4095u);
    pad_to(&w, w.n + CMD_HEADER);
    return gpr_finish(&w);
}

uint32_t elden_ar_mem_unmap(uint8_t *out, uint32_t cap, uint32_t token, uint32_t handle)
{
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_APM, ELDEN_GPR_DST_APM, token, ELDEN_AR_OP_MEM_UNMAP);
    put32(&w, handle);
    pad_to(&w, w.n + CMD_HEADER);
    return gpr_finish(&w);
}

uint32_t elden_ar_open_speaker_be(uint8_t *out, uint32_t cap, uint32_t token)
{
    static const ModDesc m[1] = { { ELDEN_AR_MOD_I2S_SINK, ELDEN_AR_IID_SPEAKER_I2S, 1u, 0u } };
    return graph_open(out, cap, token, ELDEN_AR_SG_SPEAKER, 1u /* DIR_TX */, SCENARIO_PLAYBACK, POS_STREAM, m, 1u, NULL, 0u);
}

uint32_t elden_ar_config_speaker_be(uint8_t *out, uint32_t cap, uint32_t token)
{
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_APM, ELDEN_GPR_DST_APM, token, ELDEN_AR_OP_SET_CFG);
    uint32_t cmd = cmd_begin(&w);
    uint32_t at = param_begin(&w, ELDEN_AR_IID_SPEAKER_I2S, PARAM_I2S_INTF);
    put32(&w, 0u); /* LPAIF */
    put32(&w, ELDEN_AR_I2S_SECONDARY);
    put16(&w, ELDEN_AR_I2S_SD1);
    put16(&w, ELDEN_AR_I2S_WS_INTERNAL);
    param_end(&w, at);

    at = param_begin(&w, ELDEN_AR_IID_SPEAKER_I2S, PARAM_HW_EP_MF);
    put32(&w, ELDEN_AUD_RATE);
    put16(&w, ELDEN_AUD_BITS);
    put16(&w, ELDEN_AUD_CHANNELS);
    put32(&w, 1u); /* FIXED_POINT */
    param_end(&w, at);

    at = param_begin(&w, ELDEN_AR_IID_SPEAKER_I2S, PARAM_FRAME_SIZE_FACTOR);
    put32(&w, 1u);
    param_end(&w, at);
    cmd_end(&w, cmd);
    return gpr_finish(&w);
}

uint32_t elden_ar_open_playback_fe(uint8_t *out, uint32_t cap, uint32_t token)
{
    static const ModDesc m[3] = {
        { ELDEN_AR_MOD_WR_SHMEM, ELDEN_AR_IID_PLAY_SHMEM, 0u, 1u },
        { ELDEN_AR_MOD_PCM_DEC,  ELDEN_AR_IID_PLAY_DEC,   1u, 1u },
        { ELDEN_AR_MOD_PCM_CNV,  ELDEN_AR_IID_PLAY_CNV,   1u, 1u },
    };
    static const LinkDesc l[3] = {
        { ELDEN_AR_IID_PLAY_SHMEM, ELDEN_AR_IID_PLAY_DEC    },
        { ELDEN_AR_IID_PLAY_DEC,   ELDEN_AR_IID_PLAY_CNV    },
        { ELDEN_AR_IID_PLAY_CNV,   ELDEN_AR_IID_SPEAKER_I2S },
    };
    return graph_open(out, cap, token, ELDEN_AR_SG_PLAY, 2u /* DIR_RX */, SCENARIO_PLAYBACK, POS_STREAM, m, 3u, l, 3u);
}

static void pcm_out_cfg_ch(W *w, uint32_t iid, uint32_t interleaving, uint16_t channels)
{
    uint32_t at = param_begin(w, iid, PARAM_PCM_OUTPUT);
    put32(w, 1u); /* FIXED_POINT */
    put32(w, MEDIA_PCM);
    put32(w, (16u + (uint32_t)channels + 3u) & ~3u);
    put16(w, ELDEN_AUD_BITS);
    put16(w, 1u); /* LSB_ALIGNED */
    put16(w, ELDEN_AUD_BITS);
    put16(w, ELDEN_AUD_BITS - 1u); /* Q15 */
    put16(w, 1u); /* LITTLE_ENDIAN */
    put16(w, interleaving);
    put16(w, 0u);
    put16(w, channels);
    for (uint16_t c = 0; c < channels; ++c) put8(w, (uint32_t)(c + 1u)); /* FL=1, FR=2 */
    param_end(w, at);
}

uint32_t elden_ar_config_playback_fe(uint8_t *out, uint32_t cap, uint32_t token)
{
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_APM, ELDEN_GPR_DST_APM, token, ELDEN_AR_OP_SET_CFG);
    uint32_t cmd = cmd_begin(&w);
    pcm_out_cfg_ch(&w, ELDEN_AR_IID_PLAY_DEC, 1u /* INTERLEAVED */, ELDEN_AUD_CHANNELS);
    pcm_out_cfg_ch(&w, ELDEN_AR_IID_PLAY_CNV, 3u /* DEINTERLEAVED_UNPACKED */, ELDEN_AUD_CHANNELS);
    cmd_end(&w, cmd);
    return gpr_finish(&w);
}

uint32_t elden_ar_config_playback_shmem(uint8_t *out, uint32_t cap, uint32_t token)
{
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_DATA, ELDEN_AR_IID_PLAY_SHMEM, token, ELDEN_AR_OP_SET_CFG);
    uint32_t cmd = cmd_begin(&w);
    uint32_t at = param_begin(&w, ELDEN_AR_IID_PLAY_SHMEM, PARAM_MEDIA_FORMAT);
    const uint32_t body = align8(12u + 16u + ELDEN_AUD_CHANNELS);
    put32(&w, 1u); /* FIXED_POINT */
    put32(&w, MEDIA_PCM);
    put32(&w, body + PARAM_HEADER - 12u);
    put32(&w, ELDEN_AUD_RATE);
    put16(&w, ELDEN_AUD_BITS);
    put16(&w, 1u); /* LSB_ALIGNED */
    put16(&w, ELDEN_AUD_BITS);
    put16(&w, ELDEN_AUD_BITS - 1u);
    put16(&w, 1u); /* LITTLE_ENDIAN */
    put16(&w, ELDEN_AUD_CHANNELS);
    put8(&w, 1u); put8(&w, 2u);
    param_end(&w, at);
    cmd_end(&w, cmd);
    return gpr_finish(&w);
}

uint32_t elden_ar_open_mic_be(uint8_t *out, uint32_t cap, uint32_t token)
{
    static const ModDesc m[1] = { { ELDEN_AR_MOD_CODEC_DMA_SOURCE, ELDEN_AR_IID_MIC_DMA, 0u, 1u } };
    return graph_open(out, cap, token, ELDEN_AR_SG_MIC, 1u /* DIR_TX */, SCENARIO_RECORD, POS_GLOBAL_DEV, m, 1u, NULL, 0u);
}

uint32_t elden_ar_config_mic_be(uint8_t *out, uint32_t cap, uint32_t token, uint16_t channels, uint32_t channel_mask)
{
    if ((channels != 1u && channels != 2u) || !channel_mask) return 0;
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_APM, ELDEN_GPR_DST_APM, token, ELDEN_AR_OP_SET_CFG);
    uint32_t cmd = cmd_begin(&w);

    uint32_t at = param_begin(&w, ELDEN_AR_IID_MIC_DMA, PARAM_HW_EP_MF);
    put32(&w, ELDEN_AUD_RATE);
    put16(&w, ELDEN_AUD_BITS);
    put16(&w, channels);
    put32(&w, 1u); /* FIXED_POINT */
    param_end(&w, at);

    at = param_begin(&w, ELDEN_AR_IID_MIC_DMA, PARAM_FRAME_SIZE_FACTOR);
    put32(&w, 1u);
    param_end(&w, at);

    at = param_begin(&w, ELDEN_AR_IID_MIC_DMA, PARAM_CODEC_DMA_INTF);
    put32(&w, ELDEN_AR_LPAIF_RXTX);
    put32(&w, ELDEN_AR_CODEC_TX3);
    put32(&w, channel_mask);
    param_end(&w, at);

    at = param_begin(&w, ELDEN_AR_IID_MIC_DMA, PARAM_HW_EP_POWER_MODE);
    put32(&w, 0u);
    param_end(&w, at);

    cmd_end(&w, cmd);
    return gpr_finish(&w);
}

uint32_t elden_ar_open_capture_fe(uint8_t *out, uint32_t cap, uint32_t token)
{
    static const ModDesc m[3] = {
        { ELDEN_AR_MOD_PCM_CNV,  ELDEN_AR_IID_CAP_CNV,   1u, 1u },
        { ELDEN_AR_MOD_PCM_ENC,  ELDEN_AR_IID_CAP_ENC,   1u, 1u },
        { ELDEN_AR_MOD_RD_SHMEM, ELDEN_AR_IID_CAP_SHMEM, 1u, 0u },
    };
    static const LinkDesc l[3] = {
        { ELDEN_AR_IID_MIC_DMA,  ELDEN_AR_IID_CAP_CNV   },
        { ELDEN_AR_IID_CAP_CNV,  ELDEN_AR_IID_CAP_ENC   },
        { ELDEN_AR_IID_CAP_ENC,  ELDEN_AR_IID_CAP_SHMEM },
    };
    return graph_open(out, cap, token, ELDEN_AR_SG_CAPTURE, 1u /* DIR_TX */, SCENARIO_RECORD, POS_GLOBAL_DEV, m, 3u, l, 3u);
}

uint32_t elden_ar_config_capture_fe(uint8_t *out, uint32_t cap, uint32_t token, uint16_t channels)
{
    if (channels != 1u && channels != 2u) return 0;
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_APM, ELDEN_GPR_DST_APM, token, ELDEN_AR_OP_SET_CFG);
    uint32_t cmd = cmd_begin(&w);
    pcm_out_cfg_ch(&w, ELDEN_AR_IID_CAP_CNV, 1u /* INTERLEAVED */, channels);
    pcm_out_cfg_ch(&w, ELDEN_AR_IID_CAP_ENC, 1u /* INTERLEAVED */, channels);
    cmd_end(&w, cmd);
    return gpr_finish(&w);
}

uint32_t elden_ar_graph_cmd(uint8_t *out, uint32_t cap, uint32_t token, uint32_t opcode, uint32_t sg)
{
    if (opcode != ELDEN_AR_OP_GRAPH_PREPARE && opcode != ELDEN_AR_OP_GRAPH_START &&
        opcode != ELDEN_AR_OP_GRAPH_STOP && opcode != ELDEN_AR_OP_GRAPH_CLOSE) {
        return 0;
    }
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_APM, ELDEN_GPR_DST_APM, token, opcode);
    uint32_t cmd = cmd_begin(&w);
    uint32_t at = param_begin(&w, ELDEN_GPR_DST_APM, PARAM_SG_LIST);
    put32(&w, 1u); put32(&w, sg);
    param_end(&w, at);
    cmd_end(&w, cmd);
    return gpr_finish(&w);
}

uint32_t elden_ar_write_buf(uint8_t *out, uint32_t cap, uint32_t token, uint64_t dsp_addr, uint32_t handle, uint32_t bytes)
{
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_DATA, ELDEN_AR_IID_PLAY_SHMEM, token, ELDEN_AR_OP_WRITE);
    put32(&w, (uint32_t)dsp_addr);
    put32(&w, (uint32_t)(dsp_addr >> 32));
    put32(&w, handle);
    put32(&w, bytes);
    for (unsigned i = 0; i < 7u; ++i) put32(&w, 0u); /* ts=0, flags=0, metadata=0 */
    return gpr_finish(&w);
}

uint32_t elden_ar_read_buf(uint8_t *out, uint32_t cap, uint32_t token, uint64_t dsp_addr, uint32_t handle, uint32_t bytes)
{
    W w;
    gpr_begin(&w, out, cap, ELDEN_GPR_PORT_CAP_DATA, ELDEN_AR_IID_CAP_SHMEM, token, ELDEN_AR_OP_READ);
    put32(&w, (uint32_t)dsp_addr);
    put32(&w, (uint32_t)(dsp_addr >> 32));
    put32(&w, handle);
    put32(&w, bytes);
    for (unsigned i = 0; i < 4u; ++i) put32(&w, 0u); /* metadata=0 */
    return gpr_finish(&w);
}

int elden_ar_parse_reply(const uint8_t *in, uint32_t len, EldenArReply *out)
{
    if (!in || !out || len < ELDEN_GPR_HEADER_BYTES) return EldenArBad;
    memset(out, 0, sizeof(*out));
    const uint32_t w0 = le32(in);
    const uint32_t ver = w0 & 0xfu;
    const uint32_t hbytes = ((w0 >> 4) & 0xfu) * 4u;
    const uint32_t size = w0 >> 8;
    if (ver != ELDEN_GPR_VERSION || hbytes < ELDEN_GPR_HEADER_BYTES || size < hbytes || size > len) {
        return EldenArBad;
    }
    out->src_port = le32(in + 8u);
    out->dst_port = le32(in + 12u);
    out->token    = le32(in + 16u);
    out->opcode   = le32(in + 20u);
    const uint8_t *d = in + hbytes;
    const uint32_t plen = size - hbytes;

    switch (out->opcode) {
    case ELDEN_AR_OP_BASIC_RESULT:
        if (plen < 8u) return EldenArBad;
        out->result_opcode = le32(d);
        out->status = le32(d + 4u);
        return EldenArBasicResult;
    case ELDEN_AR_OP_PRM_REQ_DONE:
    case ELDEN_AR_OP_PRM_REL_DONE:
        if (plen < 4u) return EldenArBad;
        out->status = le32(d + (plen >= 8u ? 4u : 0u));
        return EldenArPrmDone;
    case ELDEN_AR_OP_SPF_STATE:
        if (plen < 4u) return EldenArBad;
        out->status = le32(d);
        return EldenArSpfState;
    case ELDEN_AR_OP_MEM_MAP_DONE:
        if (plen < 4u) return EldenArBad;
        out->handle = le32(d);
        return EldenArMapped;
    case ELDEN_AR_OP_WRITE_DONE:
        if (plen < 16u) return EldenArBad;
        out->address = le32(d) | ((uint64_t)le32(d + 4u) << 32);
        out->handle = le32(d + 8u);
        out->status = le32(d + 12u);
        return EldenArWriteDone;
    case ELDEN_AR_OP_READ_DONE:
        if (plen < 20u) return EldenArBad;
        out->status = le32(d);
        out->address = le32(d + 4u) | ((uint64_t)le32(d + 8u) << 32);
        out->handle = le32(d + 12u);
        out->data_bytes = le32(d + 16u);
        out->offset = (plen >= 24u) ? le32(d + 20u) : 0u;
        return EldenArReadDone;
    default:
        return EldenArUnknown;
    }
}

/* ---------------- Integer Microphone PCM Capture Statistics ---------------- */

void elden_mic_stats_init(EldenMicStats *s)
{
    if (s) memset(s, 0, sizeof(*s));
}

void elden_mic_stats_feed(EldenMicStats *s, const int16_t *pcm, uint32_t frames, uint16_t channels)
{
    if (!s || !pcm || !frames || (channels != 1u && channels != 2u)) return;
    for (uint32_t i = 0; i < frames; ++i) {
        const int16_t sl = pcm[i * channels];
        const int16_t sr = (channels == 2u) ? pcm[i * channels + 1u] : sl;
        const uint32_t al = (uint32_t)(sl < 0 ? -(int32_t)sl : (int32_t)sl);
        const uint32_t ar = (uint32_t)(sr < 0 ? -(int32_t)sr : (int32_t)sr);
        if (al > s->peak_l) s->peak_l = al;
        if (ar > s->peak_r) s->peak_r = ar;
        if (al) ++s->nonzero_l;
        if (ar) ++s->nonzero_r;
        s->sum_abs_l += al;
        s->sum_abs_r += ar;
        if (s->have_prev) {
            if (s->prev_l <= 0 && sl > 0) ++s->zcr_l;
            if (s->prev_r <= 0 && sr > 0) ++s->zcr_r;
        }
        s->prev_l = sl;
        s->prev_r = sr;
        s->have_prev = true;
    }
    s->frames += frames;
}

uint32_t elden_mic_stats_mean_abs(uint64_t sum_abs, uint32_t frames)
{
    return frames ? (uint32_t)(sum_abs / (uint64_t)frames) : 0u;
}

uint32_t elden_mic_stats_est_hz(uint32_t zcr, uint32_t frames, uint32_t sample_rate)
{
    return frames ? (uint32_t)(((uint64_t)zcr * (uint64_t)sample_rate) / (uint64_t)frames) : 0u;
}

/* ---------------- Integer Sine Tone & -12 dBFS Peak Limiter ---------------- */

/* Quarter-wave 65-entry Q15 sine table (130 B instead of 514 B!) with symmetry + linear interpolation. */
static const int16_t kQuarterSine[65] = {
    0, 804, 1608, 2410, 3212, 4011, 4808, 5602, 6393, 7179, 7962, 8739, 9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530, 18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790, 27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971, 32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767
};

static const int16_t kGainDb[20] = {
    32767, 29204, 26028, 23197, 20675, 18426, 16422, 14636, 13045, 11626,
    10362, 9235, 8231, 7336, 6538, 5827, 5193, 4628, 4125, 3677
};

static int32_t sine_pt(uint32_t idx256)
{
    idx256 &= 255u;
    if (idx256 <= 64u)  return  kQuarterSine[idx256];
    if (idx256 <= 128u) return  kQuarterSine[128u - idx256];
    if (idx256 <= 192u) return -kQuarterSine[idx256 - 128u];
    return -kQuarterSine[256u - idx256];
}

static int32_t sine_q15(uint32_t phase)
{
    uint32_t idx = phase >> 24;
    uint32_t frac = (phase >> 8) & 0xffffu;
    int32_t a = sine_pt(idx), b = sine_pt(idx + 1u);
    return a + (int32_t)(((int64_t)(b - a) * (int64_t)frac) >> 16);
}

int32_t elden_tone_gain_db(uint32_t atten_db)
{
    if (atten_db > 90u) atten_db = 90u;
    int32_t g = kGainDb[atten_db % 20u];
    for (uint32_t i = 0; i < atten_db / 20u; ++i) g = (g + 5) / 10;
    return g;
}

void elden_tone_init(EldenTone *t, uint32_t hz, uint32_t ms, uint32_t atten_db, uint8_t ch_mask)
{
    if (!t) return;
    if (hz < 20u) hz = 20u;
    if (hz > 20000u) hz = 20000u;
    if (ms < 1u) ms = 1u;
    if (ms > 10000u) ms = 10000u;
    t->phase = 0;
    t->step = (uint32_t)((((uint64_t)hz << 32) + ELDEN_AUD_RATE / 2u) / ELDEN_AUD_RATE);
    t->gain = elden_tone_gain_db(atten_db);
    t->frames = (uint32_t)((uint64_t)ELDEN_AUD_RATE * ms / 1000u);
    t->frame = 0;
    t->fade = ELDEN_AUD_RATE / 100u; /* 10 ms click-free linear fade */
    if (t->fade > t->frames / 2u) t->fade = t->frames / 2u;
    t->ch_mask = ch_mask;
}

void elden_tone_fill(EldenTone *t, int16_t *dst_stereo, uint32_t frames)
{
    for (uint32_t i = 0; i < frames; ++i) {
        int32_t v = 0;
        if (t && t->frame < t->frames) {
            int64_t s = (int64_t)sine_q15(t->phase) * t->gain;
            uint32_t rem = t->frames - 1u - t->frame;
            uint32_t edge = (t->frame < rem) ? t->frame : rem;
            if (t->fade && edge < t->fade) s = s * (int64_t)edge / (int64_t)t->fade;
            v = (int32_t)(s / 32768);
            t->phase += t->step;
            ++t->frame;
        }
        dst_stereo[2u * i + 0u] = (t && (t->ch_mask & EldenToneLeft))  ? (int16_t)v : 0;
        dst_stereo[2u * i + 1u] = (t && (t->ch_mask & EldenToneRight)) ? (int16_t)v : 0;
    }
}

/* -12 dBFS look-ahead peak limiter (1 ms = 48 frames look-ahead, ~24 dB/s release). */
#define LIM_FULL        32768u
#define LIM_SAMPLES     (ELDEN_LIM_BLOCK * ELDEN_AUD_CHANNELS)
#define LIM_RELEASE_Q16 181u

void elden_limiter_reset(EldenLimiter *l)
{
    if (!l) return;
    memset(l->held, 0, sizeof(l->held));
    l->gain = l->held_need = l->min_gain = ELDEN_LIM_UNITY;
    l->blocks = l->limited = l->peak_in = l->peak_out = l->clamps = 0;
}

void elden_limiter_init(EldenLimiter *l, uint32_t ceiling_db)
{
    if (!l) return;
    if (!ceiling_db) ceiling_db = ELDEN_LIM_DEFAULT_DB;
    if (ceiling_db < 3u)  ceiling_db = 3u;
    if (ceiling_db > 40u) ceiling_db = 40u;
    l->ceiling_db = ceiling_db;
    l->ceiling = elden_tone_gain_db(ceiling_db);
    l->knee    = elden_tone_gain_db(ceiling_db + 3u);
    elden_limiter_reset(l);
}

static uint32_t lim_need(const EldenLimiter *l, uint32_t peak)
{
    const uint64_t knee = (uint32_t)l->knee, ceil = (uint32_t)l->ceiling, span = LIM_FULL - knee;
    if (peak <= knee) return ELDEN_LIM_UNITY;
    if (peak > LIM_FULL) peak = LIM_FULL;
    const uint64_t level = knee * span + (uint64_t)(peak - knee) * (ceil - knee);
    return (uint32_t)((level << 16) / ((uint64_t)peak * span));
}

static int16_t lim_scale(EldenLimiter *l, int16_t v, uint32_t g)
{
    int64_t m = (v < 0) ? -(int64_t)v : (int64_t)v;
    int64_t y = (g >= ELDEN_LIM_UNITY) ? m : ((m * (int64_t)g) >> 16);
    if (y > l->ceiling) { ++l->clamps; y = l->ceiling; }
    if ((uint32_t)y > l->peak_out) l->peak_out = (uint32_t)y;
    return (int16_t)((v < 0) ? -y : y);
}

void elden_limiter_run(EldenLimiter *l, const int16_t *in, int16_t *out, uint32_t frames)
{
    uint32_t at = 0;
    for (; at + ELDEN_LIM_BLOCK <= frames; at += ELDEN_LIM_BLOCK) {
        const int16_t *src = in + (uint64_t)at * ELDEN_AUD_CHANNELS;
        uint32_t peak = 0;
        for (uint32_t i = 0; i < LIM_SAMPLES; ++i) {
            int32_t v = src[i];
            uint32_t m = (uint32_t)(v < 0 ? -v : v);
            if (m > peak) peak = m;
        }
        if (peak > l->peak_in) l->peak_in = peak;
        const uint32_t need = lim_need(l, peak);
        const uint32_t g0 = l->gain;
        uint32_t g1 = g0 + (uint32_t)(((uint64_t)g0 * LIM_RELEASE_Q16 + 65535u) >> 16);
        if (g1 > ELDEN_LIM_UNITY) g1 = ELDEN_LIM_UNITY;
        if (g1 > l->held_need)    g1 = l->held_need;
        if (g1 > need)            g1 = need;

        ++l->blocks;
        if (g0 < ELDEN_LIM_UNITY || g1 < ELDEN_LIM_UNITY) ++l->limited;
        if (g1 < l->min_gain) l->min_gain = g1;

        int16_t *dst = out + (uint64_t)at * ELDEN_AUD_CHANNELS;
        for (uint32_t f = 0; f < ELDEN_LIM_BLOCK; ++f) {
            int64_t step = ((int64_t)g1 - (int64_t)g0) * (int64_t)(f + 1u) / (int64_t)ELDEN_LIM_BLOCK;
            uint32_t g = (uint32_t)((int64_t)g0 + step);
            for (uint32_t c = 0; c < ELDEN_AUD_CHANNELS; ++c) {
                uint32_t idx = f * ELDEN_AUD_CHANNELS + c;
                dst[idx] = lim_scale(l, l->held[idx], g);
            }
        }
        memcpy(l->held, src, sizeof(l->held));
        l->held_need = need;
        l->gain = g1;
    }
    for (uint64_t i = (uint64_t)at * ELDEN_AUD_CHANNELS; i < (uint64_t)frames * ELDEN_AUD_CHANNELS; ++i) out[i] = 0;
}

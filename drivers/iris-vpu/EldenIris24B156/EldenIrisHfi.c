/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C HFI Gen2 queue table, non-coherent ring I/O, and SM8750 system init builders. */
#include "EldenIrisHfi.h"
#include <string.h>

static void hfi_clean(const EldenIrisHfi *h, const void *p, size_t n)
{
    if (h->ops && h->ops->dcache_clean) h->ops->dcache_clean(h->ops->ctx, p, n);
}

static void hfi_inval(const EldenIrisHfi *h, void *p, size_t n)
{
    if (h->ops && h->ops->dcache_inval) h->ops->dcache_inval(h->ops->ctx, p, n);
}

static void hfi_mb(const EldenIrisHfi *h)
{
    if (h->ops && h->ops->mem_barrier) h->ops->mem_barrier(h->ops->ctx);
}

int elden_iris_hfi_init(EldenIrisHfi *hfi, uint8_t *uc_va, uint32_t uc_iova,
                        uint64_t cookie, const EldenIrisHfiOps *ops)
{
    if (!hfi || !uc_va || uc_iova < (uint32_t)ELDEN_IRIS_IOVA_MIN) return -22;
    memset(hfi, 0, sizeof(*hfi));
    hfi->ops = ops;
    hfi->uc_va = uc_va;
    hfi->uc_iova = uc_iova;
    hfi->qtbl = (IrisHfiQueueTableHeader *)uc_va;
    hfi->sfr_va = uc_va + ELDEN_IRIS_SFR_OFFSET;

    /* Zero QTBL header and SFR page (rings start empty with read_idx == write_idx == 0). */
    memset(hfi->qtbl, 0, sizeof(IrisHfiQueueTableHeader));
    memset(hfi->sfr_va, 0, ELDEN_IRIS_SFR_BYTES);

    hfi->qtbl->version = 0u;
    hfi->qtbl->size = (uint32_t)sizeof(IrisHfiQueueTableHeader); /* 456 */
    hfi->qtbl->qhdr0_offset = (uint32_t)offsetof(IrisHfiQueueTableHeader, q_hdr[0]); /* 288 */
    hfi->qtbl->qhdr_size = (uint32_t)sizeof(IrisHfiQueueHeader); /* 56 */
    hfi->qtbl->num_q = IRIS_HFI_NUM_QUEUES;
    hfi->qtbl->num_active_q = IRIS_HFI_NUM_QUEUES;
    hfi->qtbl->device_addr = cookie;
    memcpy(hfi->qtbl->name, "iris-hfi-queues", 16u);

    for (uint32_t i = 0; i < IRIS_HFI_NUM_QUEUES; ++i) {
        const uint32_t off = (uint32_t)sizeof(IrisHfiQueueTableHeader) + i * IRIS_HFI_QUEUE_BYTES;
        IrisHfiQueueHeader *qh = &hfi->qtbl->q_hdr[i];
        qh->status = 1u;
        qh->start_addr = uc_iova + off;
        qh->queue_type = (uint16_t)i;
        qh->header_type = IRIS_HFI_QHDR_TYPE_DFLT;
        qh->q_size = IRIS_HFI_QUEUE_DWORDS;
        qh->pkt_size = 0u;
        qh->pkt_drop_cnt = 0u;
        qh->rx_wm = 1u;
        qh->tx_wm = 1u;
        qh->rx_req = (i == IRIS_HFI_Q_DBG) ? 0u : 1u;
        qh->tx_req = 0u;
        qh->rx_irq_status = 0u;
        qh->tx_irq_status = 0u;
        qh->read_idx = 0u;
        qh->write_idx = 0u;

        hfi->q[i].qhdr = qh;
        hfi->q[i].ring = uc_va + off;
        hfi->q[i].iova = uc_iova + off;
    }

    /* SFR header: first uint32_t holds buffer size (0x1000). */
    const uint32_t sfr_sz = ELDEN_IRIS_SFR_BYTES;
    memcpy(hfi->sfr_va, &sfr_sz, sizeof(sfr_sz));

    hfi_clean(hfi, hfi->qtbl, sizeof(IrisHfiQueueTableHeader));
    hfi_clean(hfi, hfi->sfr_va, ELDEN_IRIS_SFR_BYTES);
    hfi_mb(hfi);
    return 0;
}

static void hfi_hdr_begin(IrisHfiHeader *hdr, uint32_t session_id, uint32_t header_id)
{
    memset(hdr, 0, sizeof(*hdr));
    hdr->size = (uint32_t)sizeof(IrisHfiHeader);
    hdr->session_id = session_id;
    hdr->header_id = header_id;
    hdr->num_packets = 0u;
}

static int hfi_pkt_append(IrisHfiHeader *hdr, uint32_t cap,
                          uint32_t type, uint32_t flags, uint32_t payload_info,
                          uint32_t port, uint32_t packet_id,
                          const void *payload, uint32_t payload_bytes)
{
    const uint32_t pkt_bytes = (uint32_t)sizeof(IrisHfiPacket) + payload_bytes;
    if ((pkt_bytes & 3u) != 0u || hdr->size + pkt_bytes > cap) return -28;
    uint8_t *dst = (uint8_t *)hdr + hdr->size;
    IrisHfiPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.size = pkt_bytes;
    pkt.type = type;
    pkt.flags = flags;
    pkt.payload_info = payload_info;
    pkt.port = port;
    pkt.packet_id = packet_id;
    memcpy(dst, &pkt, sizeof(pkt));
    if (payload_bytes && payload)
        memcpy(dst + sizeof(pkt), payload, payload_bytes);
    hdr->num_packets++;
    hdr->size += pkt_bytes;
    return 0;
}

uint32_t elden_iris_hfi_build_sys_init(EldenIrisHfi *hfi, void *buf, uint32_t cap)
{
    if (!hfi || !buf || cap < 320u) return 0u;
    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    hfi_hdr_begin(hdr, 0u, hfi->header_id++);

    /* SM8750 UBWC 5.0 parameters from Linux drivers/soc/qcom/ubwc_config.c (sm8750_data)
     * plus FATAL|ERROR (0x3) firmware debug queue logging so DBGQ captures any reject reason. */
    const struct { uint32_t type, flags, val; } pkts[9] = {
        { IRIS_HFI_CMD_INIT,
          IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_NON_DISC,
          IRIS_VIDEO_ARCH_LX },
        { IRIS_HFI_PROP_UBWC_CHANNELS, 0u, 8u  }, /* macrotile_mode = true */
        { IRIS_HFI_PROP_UBWC_MAL,      0u, 32u }, /* UBWC_5_0 -> 32B */
        { IRIS_HFI_PROP_UBWC_HBB,      0u, 16u }, /* highest_bank_bit = 16 */
        { IRIS_HFI_PROP_UBWC_SWZL_L1,  0u, 0u  }, /* swizzle = 6 (LVL2 | LVL3) */
        { IRIS_HFI_PROP_UBWC_SWZL_L2,  0u, 1u  },
        { IRIS_HFI_PROP_UBWC_SWZL_L3,  0u, 1u  },
        { IRIS_HFI_PROP_UBWC_SPREAD,   0u, 1u  }, /* bank_spread = true */
        { IRIS_HFI_PROP_DEBUG_LOG_LEVEL, 0u, 0x18u }, /* ERROR (0x08) | FATAL (0x10) */
    };
    for (unsigned i = 0; i < 9u; ++i) {
        uint32_t v = pkts[i].val;
        if (hfi_pkt_append(hdr, cap, pkts[i].type, pkts[i].flags,
                           IRIS_HFI_PAYLOAD_U32, IRIS_HFI_PORT_NONE,
                           hfi->packet_id++, &v, sizeof(v)) != 0)
            return 0u;
    }
    return hdr->size;
}

uint32_t elden_iris_hfi_build_image_version(EldenIrisHfi *hfi, void *buf, uint32_t cap)
{
    if (!hfi || !buf || cap < 64u) return 0u;
    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    hfi_hdr_begin(hdr, 0u, hfi->header_id++);
    if (hfi_pkt_append(hdr, cap, IRIS_HFI_PROP_IMAGE_VERSION,
                       IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ | IRIS_HFI_HOST_GET_PROP,
                       IRIS_HFI_PAYLOAD_NONE, IRIS_HFI_PORT_NONE,
                       hfi->packet_id++, NULL, 0u) != 0)
        return 0u;
    return hdr->size;
}

uint32_t elden_iris_hfi_build_intra_pc(EldenIrisHfi *hfi, uint32_t enable, void *buf, uint32_t cap)
{
    if (!hfi || !buf || cap < 68u) return 0u;
    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    hfi_hdr_begin(hdr, 0u, hfi->header_id++);
    if (hfi_pkt_append(hdr, cap, IRIS_HFI_PROP_INTRA_PC, 0u,
                       IRIS_HFI_PAYLOAD_U32, IRIS_HFI_PORT_NONE,
                       hfi->packet_id++, &enable, sizeof(enable)) != 0)
        return 0u;
    return hdr->size;
}

uint32_t elden_iris_hfi_build_sys_pc_prep(EldenIrisHfi *hfi, void *buf, uint32_t cap)
{
    if (!hfi || !buf || cap < 64u) return 0u;
    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    hfi_hdr_begin(hdr, 0u, hfi->header_id++);
    if (hfi_pkt_append(hdr, cap, IRIS_HFI_CMD_POWER_COLLAPSE, 0u,
                       IRIS_HFI_PAYLOAD_NONE, IRIS_HFI_PORT_NONE,
                       hfi->packet_id++, NULL, 0u) != 0)
        return 0u;
    return hdr->size;
}

uint32_t elden_iris_hfi_build_sess_open(EldenIrisHfi *hfi, uint32_t session_id, void *buf, uint32_t cap)
{
    if (!hfi || !buf || !session_id || cap < 68u) return 0u;
    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    /* CRITICAL: HFI_CMD_OPEN uses hdr.session_id == 0 and PAYLOAD_U32 carrying session_id! */
    hfi_hdr_begin(hdr, 0u, hfi->header_id++);
    if (hfi_pkt_append(hdr, cap, IRIS_HFI_CMD_OPEN,
                       IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ,
                       IRIS_HFI_PAYLOAD_U32, IRIS_HFI_PORT_NONE,
                       hfi->packet_id++, &session_id, sizeof(session_id)) != 0)
        return 0u;
    return hdr->size;
}

uint32_t elden_iris_hfi_build_sess_cmd(EldenIrisHfi *hfi, uint32_t session_id,
                                       uint32_t cmd, uint32_t flags, uint32_t port,
                                       uint32_t payload_info, const void *payload, uint32_t payload_bytes,
                                       void *buf, uint32_t cap)
{
    if (!hfi || !buf || !session_id || cap < sizeof(IrisHfiHeader) + sizeof(IrisHfiPacket) + payload_bytes)
        return 0u;
    IrisHfiHeader *hdr = (IrisHfiHeader *)buf;
    hfi_hdr_begin(hdr, session_id, hfi->header_id++);
    if (hfi_pkt_append(hdr, cap, cmd, flags, payload_info, port,
                       hfi->packet_id++, payload, payload_bytes) != 0)
        return 0u;
    return hdr->size;
}

uint32_t elden_iris_hfi_build_subscribe_psc(EldenIrisHfi *hfi, uint32_t session_id,
                                            uint32_t hfi_codec, uint32_t port,
                                            void *buf, uint32_t cap)
{
    uint32_t payload[14];
    uint32_t n = 0u;
    payload[n++] = IRIS_HFI_MODE_PSC;
    payload[n++] = IRIS_HFI_PROP_BITSTREAM_RES;
    payload[n++] = IRIS_HFI_PROP_CROP_OFFSETS;
    payload[n++] = IRIS_HFI_PROP_BIT_DEPTH;
    if (hfi_codec == IRIS_HFI_CODEC_DEC_AVC)
        payload[n++] = IRIS_HFI_PROP_CODED_FRAMES;
    payload[n++] = IRIS_HFI_PROP_BUF_FW_MIN_OUT_CNT;
    if (hfi_codec == IRIS_HFI_CODEC_DEC_AVC)
        payload[n++] = IRIS_HFI_PROP_PIC_ORDER_CNT_TYPE;
    payload[n++] = IRIS_HFI_PROP_PROFILE;
    payload[n++] = IRIS_HFI_PROP_LEVEL;
    if (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC || hfi_codec == IRIS_HFI_CODEC_DEC_AV1)
        payload[n++] = IRIS_HFI_PROP_TIER;
    if (hfi_codec == IRIS_HFI_CODEC_DEC_AV1) {
        payload[n++] = IRIS_HFI_PROP_AV1_FILM_GRAIN;
        payload[n++] = IRIS_HFI_PROP_AV1_SUPER_BLOCK;
    }
    if (hfi_codec != IRIS_HFI_CODEC_DEC_VP9)
        payload[n++] = IRIS_HFI_PROP_SIGNAL_COLOR_INFO;
    return elden_iris_hfi_build_sess_cmd(
        hfi, session_id, IRIS_HFI_CMD_SUBSCRIBE_MODE,
        IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ, port,
        IRIS_HFI_PAYLOAD_U32_ARRAY, payload, n * (uint32_t)sizeof(uint32_t),
        buf, cap);
}

uint32_t elden_iris_hfi_build_subscribe_prop(EldenIrisHfi *hfi, uint32_t session_id,
                                             uint32_t hfi_codec, uint32_t port,
                                             void *buf, uint32_t cap)
{
    uint32_t payload[6];
    uint32_t n = 0u;
    payload[n++] = IRIS_HFI_MODE_PROPERTY;
    if (port == IRIS_HFI_PORT_BITSTREAM) {
        payload[n++] = IRIS_HFI_PROP_NO_OUTPUT;
    } else {
        payload[n++] = IRIS_HFI_PROP_PICTURE_TYPE;
        if (hfi_codec == IRIS_HFI_CODEC_DEC_AVC) {
            payload[n++] = IRIS_HFI_PROP_CABAC_SESSION;
        } else if (hfi_codec == IRIS_HFI_CODEC_DEC_AV1) {
            payload[n++] = IRIS_HFI_PROP_WORST_COMP_RATIO;
            payload[n++] = IRIS_HFI_PROP_WORST_COMPLEXITY;
        }
    }
    return elden_iris_hfi_build_sess_cmd(
        hfi, session_id, IRIS_HFI_CMD_SUBSCRIBE_MODE,
        IRIS_HFI_HOST_INTR_REQ | IRIS_HFI_HOST_RESP_REQ, port,
        IRIS_HFI_PAYLOAD_U32_ARRAY, payload, n * (uint32_t)sizeof(uint32_t),
        buf, cap);
}

uint32_t elden_iris_hfi_build_buffer(EldenIrisHfi *hfi, uint32_t session_id,
                                     uint32_t port, uint32_t pkt_flags,
                                     const IrisHfiBuffer *hb, void *buf, uint32_t cap)
{
    if (!hb) return 0u;
    return elden_iris_hfi_build_sess_cmd(
        hfi, session_id, IRIS_HFI_CMD_BUFFER, pkt_flags, port,
        IRIS_HFI_PAYLOAD_STRUCTURE, hb, (uint32_t)sizeof(*hb), buf, cap);
}

int elden_iris_hfi_cmd_send(EldenIrisHfi *hfi, const void *pkt, uint32_t pkt_bytes)
{
    if (!hfi || !pkt || pkt_bytes == 0u || (pkt_bytes & 3u) != 0u || pkt_bytes > IRIS_HFI_CORE_PKT_MAX)
        return -22;
    EldenIrisHfiQueue *qi = &hfi->q[IRIS_HFI_Q_CMD];
    IrisHfiQueueHeader *qh = qi->qhdr;

    hfi_inval(hfi, qh, sizeof(*qh));
    const uint32_t write_b = qh->write_idx * 4u;
    const uint32_t read_b = qh->read_idx * 4u;
    if (write_b >= IRIS_HFI_QUEUE_BYTES || read_b >= IRIS_HFI_QUEUE_BYTES)
        return -71;

    const uint32_t empty = (write_b < read_b)
        ? (read_b - write_b)
        : (IRIS_HFI_QUEUE_BYTES - (write_b - read_b));
    if (empty <= pkt_bytes)
        return -28;

    qh->tx_req = 0u;
    uint32_t new_write_b = write_b + pkt_bytes;
    if (new_write_b < IRIS_HFI_QUEUE_BYTES) {
        memcpy(qi->ring + write_b, pkt, pkt_bytes);
        hfi_clean(hfi, qi->ring + write_b, pkt_bytes);
    } else {
        const uint32_t tail = IRIS_HFI_QUEUE_BYTES - write_b;
        const uint32_t head = pkt_bytes - tail;
        memcpy(qi->ring + write_b, pkt, tail);
        hfi_clean(hfi, qi->ring + write_b, tail);
        if (head) {
            memcpy(qi->ring, (const uint8_t *)pkt + tail, head);
            hfi_clean(hfi, qi->ring, head);
        }
        new_write_b = head;
    }

    hfi_mb(hfi);
    qh->write_idx = new_write_b / 4u;
    hfi_clean(hfi, qh, sizeof(*qh));
    hfi_mb(hfi);

    if (hfi->ops && hfi->ops->ring_doorbell)
        hfi->ops->ring_doorbell(hfi->ops->ctx);
    return 0;
}

int elden_iris_hfi_queue_pop(EldenIrisHfi *hfi, uint32_t qid, void *out_buf, uint32_t cap)
{
    if (!hfi || !out_buf || cap < 4u || (qid != IRIS_HFI_Q_MSG && qid != IRIS_HFI_Q_DBG))
        return -22;
    EldenIrisHfiQueue *qi = &hfi->q[qid];
    IrisHfiQueueHeader *qh = qi->qhdr;
    const uint32_t rx_req = (qid == IRIS_HFI_Q_MSG) ? 1u : 0u;

    hfi_inval(hfi, qh, sizeof(*qh));
    const uint32_t write_b = qh->write_idx * 4u;
    const uint32_t read_b = qh->read_idx * 4u;
    if (write_b >= IRIS_HFI_QUEUE_BYTES || read_b >= IRIS_HFI_QUEUE_BYTES)
        return -71;

    if (read_b == write_b) {
        qh->rx_req = rx_req;
        hfi_clean(hfi, qh, sizeof(*qh));
        hfi_mb(hfi);
        return 0;
    }

    hfi_inval(hfi, qi->ring + read_b, 4u);
    uint32_t pkt_bytes = 0u;
    memcpy(&pkt_bytes, qi->ring + read_b, 4u);
    if (pkt_bytes == 0u || (pkt_bytes & 3u) != 0u)
        return -71;

    uint32_t new_read_b = read_b + pkt_bytes;
    int ret = (int)pkt_bytes;
    if (pkt_bytes <= IRIS_HFI_CORE_PKT_MAX && pkt_bytes <= cap) {
        if (new_read_b < IRIS_HFI_QUEUE_BYTES) {
            hfi_inval(hfi, qi->ring + read_b, pkt_bytes);
            memcpy(out_buf, qi->ring + read_b, pkt_bytes);
        } else {
            const uint32_t tail = IRIS_HFI_QUEUE_BYTES - read_b;
            const uint32_t head = pkt_bytes - tail;
            hfi_inval(hfi, qi->ring + read_b, tail);
            memcpy(out_buf, qi->ring + read_b, tail);
            if (head) {
                hfi_inval(hfi, qi->ring, head);
                memcpy((uint8_t *)out_buf + tail, qi->ring, head);
            }
            new_read_b = head;
        }
    } else {
        /* Skip oversized/corrupt packet by catching up to write_idx, matching Linux iris_hfi_queue.c. */
        new_read_b = write_b;
        ret = -74;
    }

    qh->rx_req = rx_req;
    qh->read_idx = new_read_b / 4u;
    hfi_clean(hfi, qh, sizeof(*qh));
    hfi_mb(hfi);
    return ret;
}

void elden_iris_hfi_parse_msg(const void *msg_buf, uint32_t msg_bytes, EldenIrisInitResp *resp)
{
    if (!msg_buf || !resp || msg_bytes < sizeof(IrisHfiHeader)) return;
    IrisHfiHeader hdr;
    memcpy(&hdr, msg_buf, sizeof(hdr));
    const uint32_t limit = (hdr.size <= msg_bytes) ? hdr.size : msg_bytes;
    uint32_t off = (uint32_t)sizeof(IrisHfiHeader);

    for (uint32_t i = 0; i < hdr.num_packets && off + sizeof(IrisHfiPacket) <= limit; ++i) {
        IrisHfiPacket pkt;
        memcpy(&pkt, (const uint8_t *)msg_buf + off, sizeof(pkt));
        if (pkt.size < sizeof(IrisHfiPacket) || off + pkt.size > limit) break;
        const uint8_t *payload = (const uint8_t *)msg_buf + off + sizeof(IrisHfiPacket);
        const uint32_t pay_len = pkt.size - (uint32_t)sizeof(IrisHfiPacket);

        if ((pkt.flags & IRIS_HFI_FW_SYS_ERROR) ||
            (pkt.type >= IRIS_HFI_SYS_ERROR_BASE && pkt.type <= IRIS_HFI_SYS_ERROR_END)) {
            resp->sys_error = 1u;
            resp->err_type = pkt.type;
            resp->err_flags = pkt.flags;
        } else if (pkt.type == IRIS_HFI_CMD_INIT && hdr.session_id == 0u) {
            resp->init_done = 1u;
            resp->init_ok = (pkt.flags & IRIS_HFI_FW_SUCCESS) ? 1u : 0u;
        } else if (pkt.type == IRIS_HFI_PROP_IMAGE_VERSION && hdr.session_id == 0u && pay_len > 0u) {
            const uint32_t n = pay_len < 128u ? pay_len : 128u;
            uint32_t dst = 0u;
            for (uint32_t k = 0; k < n; ++k) {
                uint8_t c = payload[k];
                if (c == 0u) c = ' ';
                if (c >= 0x20u && c <= 0x7eu) resp->version[dst++] = (char)c;
            }
            while (dst > 0u && resp->version[dst - 1u] == ' ') --dst;
            resp->version[dst] = '\0';
            resp->has_version = 1u;
        }
        off += pkt.size;
    }
}

void elden_iris_hfi_parse_sess_msg(const void *msg_buf, uint32_t msg_bytes,
                                   EldenIrisSubcrParams *subcr, EldenIrisSessEvents *ev)
{
    if (!msg_buf || !ev || msg_bytes < sizeof(IrisHfiHeader)) return;
    memset(ev, 0, sizeof(*ev));
    IrisHfiHeader hdr;
    memcpy(&hdr, msg_buf, sizeof(hdr));
    ev->session_id = hdr.session_id;
    const uint32_t limit = (hdr.size <= msg_bytes) ? hdr.size : msg_bytes;

    /* 4-pass dispatch matching Linux iris_hfi_gen2_handle_session_response:
     * pass 0: session errors; pass 1: info; pass 2: properties; pass 3: commands. */
    for (unsigned pass = 0u; pass < 4u; ++pass) {
        uint32_t off = (uint32_t)sizeof(IrisHfiHeader);
        for (uint32_t i = 0; i < hdr.num_packets && off + sizeof(IrisHfiPacket) <= limit; ++i) {
            IrisHfiPacket pkt;
            memcpy(&pkt, (const uint8_t *)msg_buf + off, sizeof(pkt));
            if (pkt.size < sizeof(IrisHfiPacket) || off + pkt.size > limit) break;
            const uint8_t *payload = (const uint8_t *)msg_buf + off + sizeof(IrisHfiPacket);
            const uint32_t pay_len = pkt.size - (uint32_t)sizeof(IrisHfiPacket);
            uint32_t u0 = 0u, u1 = 0u;
            if (pay_len >= 4u) memcpy(&u0, payload, 4u);
            if (pay_len >= 8u) memcpy(&u1, payload + 4u, 4u);

            if (pass == 0u) {
                if ((pkt.flags & IRIS_HFI_FW_SESS_ERROR) ||
                    (pkt.type > IRIS_HFI_SESS_ERR_BEGIN && pkt.type < IRIS_HFI_SESS_ERR_END)) {
                    ev->sess_error = 1u;
                    ev->err_type = pkt.type;
                    ev->err_flags = pkt.flags;
                }
            } else if (pass == 1u) {
                if (pkt.type > IRIS_HFI_INFO_BEGIN && pkt.type < IRIS_HFI_INFO_END) {
                    if (pkt.type == IRIS_HFI_INFO_DRAIN_LAST) ev->got_drain_last = 1u;
                    else if (pkt.type == IRIS_HFI_INFO_PSC_LAST) ev->got_psc_last = 1u;
                    else if (pkt.type == IRIS_HFI_INFO_DATA_CORRUPT) ev->got_data_corrupt = 1u;
                }
            } else if (pass == 2u) {
                if (pkt.type > IRIS_HFI_PROP_BEGIN && pkt.type < IRIS_HFI_PROP_END &&
                    !(pkt.flags & IRIS_HFI_FW_INFO)) {
                    if (pkt.type == IRIS_HFI_PROP_NO_OUTPUT) {
                        ev->got_no_output = 1u;
                    } else if (pkt.type == IRIS_HFI_PROP_PICTURE_TYPE && pay_len >= 4u) {
                        ev->picture_type = u0;
                    } else if (subcr && pay_len >= 4u) {
                        switch (pkt.type) {
                        case IRIS_HFI_PROP_BITSTREAM_RES:
                            subcr->bitstream_resolution = u0;
                            break;
                        case IRIS_HFI_PROP_CROP_OFFSETS:
                            if (pay_len >= 8u) {
                                subcr->crop_offsets[0] = u0;
                                subcr->crop_offsets[1] = u1;
                            }
                            break;
                        case IRIS_HFI_PROP_BIT_DEPTH:
                            subcr->bit_depth = u0;
                            break;
                        case IRIS_HFI_PROP_CODED_FRAMES:
                            subcr->coded_frames = u0;
                            break;
                        case IRIS_HFI_PROP_BUF_FW_MIN_OUT_CNT:
                            subcr->fw_min_count = u0;
                            break;
                        case IRIS_HFI_PROP_PIC_ORDER_CNT_TYPE:
                            subcr->pic_order_cnt = u0;
                            break;
                        case IRIS_HFI_PROP_SIGNAL_COLOR_INFO:
                            subcr->color_info = u0;
                            break;
                        case IRIS_HFI_PROP_PROFILE:
                            subcr->profile = u0;
                            break;
                        case IRIS_HFI_PROP_LEVEL:
                            subcr->level = u0;
                            break;
                        case IRIS_HFI_PROP_TIER:
                            subcr->tier = u0;
                            break;
                        case IRIS_HFI_PROP_AV1_FILM_GRAIN:
                            subcr->film_grain = u0;
                            break;
                        case IRIS_HFI_PROP_AV1_SUPER_BLOCK:
                            subcr->super_block = u0;
                            break;
                        default:
                            break;
                        }
                    }
                }
            } else if (pass == 3u) {
                if (pkt.type > IRIS_HFI_CMD_BEGIN && pkt.type < IRIS_HFI_CMD_END) {
                    switch (pkt.type) {
                    case IRIS_HFI_CMD_OPEN:
                        ev->got_open = 1u;
                        ev->open_ok = (pkt.flags & IRIS_HFI_FW_SUCCESS) ? 1u : 0u;
                        break;
                    case IRIS_HFI_CMD_START:
                        if (pkt.port == IRIS_HFI_PORT_BITSTREAM) ev->got_start_in = 1u;
                        else if (pkt.port == IRIS_HFI_PORT_RAW) ev->got_start_out = 1u;
                        ev->start_ok = (pkt.flags & IRIS_HFI_FW_SUCCESS) ? 1u : 0u;
                        break;
                    case IRIS_HFI_CMD_STOP:
                        if (pkt.port == IRIS_HFI_PORT_BITSTREAM) ev->got_stop_in = 1u;
                        else if (pkt.port == IRIS_HFI_PORT_RAW) ev->got_stop_out = 1u;
                        break;
                    case IRIS_HFI_CMD_CLOSE:
                        ev->got_close = 1u;
                        break;
                    case IRIS_HFI_CMD_DRAIN:
                        ev->got_drain = 1u;
                        break;
                    case IRIS_HFI_CMD_SETTINGS_CHANGE:
                        if (pkt.port == IRIS_HFI_PORT_BITSTREAM) ev->got_psc = 1u;
                        else if (pkt.port == IRIS_HFI_PORT_RAW) ev->got_opsc = 1u;
                        break;
                    case IRIS_HFI_CMD_BUFFER:
                        if (pkt.payload_info != IRIS_HFI_PAYLOAD_NONE &&
                            pay_len >= sizeof(IrisHfiBuffer) &&
                            ev->num_bufs < ELDEN_IRIS_MSG_MAX_BUFS) {
                            memcpy(&ev->bufs[ev->num_bufs], payload, sizeof(IrisHfiBuffer));
                            ev->buf_ports[ev->num_bufs] = pkt.port;
                            ev->num_bufs++;
                        }
                        break;
                    default:
                        break;
                    }
                }
            }
            off += pkt.size;
        }
    }
}

static uint32_t iris_align_up(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
static uint32_t iris_div_up(uint32_t v, uint32_t d)   { return (v + d - 1u) / d; }
static uint32_t iris_min_u32(uint32_t a, uint32_t b)  { return a < b ? a : b; }
static uint32_t iris_max_u32(uint32_t a, uint32_t b)  { return a > b ? a : b; }

static uint32_t iris_num_lcu(uint32_t w, uint32_t h, uint32_t lcu)
{
    return iris_div_up(w, lcu) * iris_div_up(h, lcu);
}

static uint32_t iris_comv_av1d(uint32_t w, uint32_t h, uint32_t comv_count)
{
    const uint32_t a = iris_num_lcu(w, h, 64u) * 512u;
    const uint32_t b = iris_num_lcu(w, h, 128u) * 2816u;
    return 2u * iris_align_up(iris_max_u32(a, b), 256u) * comv_count;
}

static uint32_t iris_persist_vp9d(void)
{
    const uint32_t vp9_comv = ((8192u + 63u) >> 6) * ((4320u + 63u) >> 6) * 8u * 8u * 2u * 8u;
    return iris_align_up(36u * 3840u, 256u) +
           iris_align_up(vp9_comv, 256u) +
           iris_align_up(34u, 256u) +
           iris_align_up(3u * 128u, 256u) +
           iris_align_up(32u * iris_align_up(32u * 4u * 4u, 32u), 256u) +
           iris_align_up(32u * 6144u, 256u) +
           4096u;
}

static uint32_t iris_persist_av1d(uint32_t max_w, uint32_t max_h, uint32_t ref_count)
{
    const uint32_t comv = iris_comv_av1d(max_w, max_h, ref_count);
    const uint32_t sz =
        768u * 2u + 512u +
        16u * (65536u + 3328u) +
        16u * (1280u + 2u * 22784u) +
        comv + 4096u + 512u * 16u;
    return iris_align_up(sz, 256u);
}

static uint32_t iris_ibc_av1d(uint32_t w, uint32_t h)
{
    /* NV12 UBWC IBC */
    const uint32_t hw = (w + 1u) >> 1;
    const uint32_t hh = (h + 1u) >> 1;
    const uint32_t nv12_y = iris_align_up(iris_align_up(w, 128u) * iris_align_up(h, 32u), 4096u);
    const uint32_t nv12_uv = iris_align_up(iris_align_up(w, 128u) * iris_align_up(hh, 32u), 4096u);
    const uint32_t nv12_ym = iris_align_up(
        iris_align_up(iris_div_up(w, 32u), 64u) * iris_align_up(iris_div_up(h, 8u), 16u), 4096u);
    const uint32_t nv12_uvm = iris_align_up(
        iris_align_up(iris_div_up(hw, 16u), 64u) * iris_align_up(iris_div_up(hh, 8u), 16u), 4096u);
    const uint32_t ibc8 = nv12_y + nv12_uv + nv12_ym + nv12_uvm;

    /* TP10 UBWC IBC */
    const uint32_t tp10_str = iris_align_up((iris_align_up(w, 192u) * 4u) / 3u, 256u);
    const uint32_t tp10_y = iris_align_up(tp10_str * iris_align_up(h, 16u), 4096u);
    const uint32_t tp10_uv = iris_align_up(tp10_str * iris_align_up(hh, 16u), 4096u);
    const uint32_t tp10_ym = iris_align_up(
        iris_align_up(iris_div_up(w, 48u), 64u) * iris_align_up(iris_div_up(h, 4u), 16u), 4096u);
    const uint32_t tp10_uvm = iris_align_up(
        iris_align_up(iris_div_up(hw, 24u), 64u) * iris_align_up(iris_div_up(hh, 4u), 16u), 4096u);
    const uint32_t ibc10 = tp10_y + tp10_uv + tp10_ym + tp10_uvm;

    return iris_align_up(iris_max_u32(ibc8, ibc10), 256u);
}

static uint32_t iris_line_vp9d(uint32_t w, uint32_t h, uint32_t vpss_lb)
{
    const uint32_t fe_left = iris_max_u32(((h + 15u) >> 4) * 64u,
                             iris_max_u32(((h + 31u) >> 5) * 64u, ((h + 63u) >> 6) * 64u));
    const uint32_t se_left = iris_max_u32(((h + 15u) >> 4) * 16u,
                             iris_max_u32(((h + 31u) >> 5) * 16u, ((h + 63u) >> 6) * 16u));
    const uint32_t aw64 = iris_align_up(iris_align_up(w, 8u), 64u);
    const uint32_t vsp_top = ((aw64 >> 6) * 64u * 8u) + 256u;
    const uint32_t fe_top_ctrl = (iris_align_up(w, 64u) + 8u) * 20u;
    const uint32_t recon_meta = iris_align_up((iris_align_up(h, 8u) / 2u) * 64u, 32u);
    const uint32_t se_top_ctrl = ((w + 15u) >> 4) * 64u;
    const uint32_t pe_top_data = (aw64 >> 6) * 176u;
    const uint32_t fe_top_data = (aw64 + 8u) * 20u;
    const uint32_t qp = iris_div_up(w, 64u) * iris_div_up(h, 64u) * 128u;

    const uint32_t lb =
        iris_align_up(fe_left, 256u) * 4u +
        iris_align_up(se_left, 256u) * 4u +
        iris_align_up(vsp_top, 256u) +
        iris_align_up(fe_top_ctrl, 256u) +
        2u * iris_align_up(recon_meta, 256u) +
        iris_align_up(se_top_ctrl, 256u) +
        iris_align_up(pe_top_data, 256u) +
        iris_align_up(fe_top_data, 256u) +
        iris_align_up(qp, 256u);
    return lb + vpss_lb + 4096u;
}

static uint32_t iris_line_av1d(uint32_t w, uint32_t h, uint32_t vpss_lb)
{
    const uint32_t aw128 = iris_align_up(w, 128u);
    const uint32_t ah128 = iris_align_up(h, 128u);
    const uint32_t lcu64_h = ah128 / 64u;

    const uint32_t fe_top_data = aw128 * 20u + (aw128 / 2u) * 12u * 2u;
    const uint32_t fe_top_ctrl = 10u * iris_div_up(w, 64u) * 16u;
    const uint32_t fe_left_data =
        32u * (ah128 + lcu64_h * 16u) +
        16u * (ah128 / 2u + lcu64_h * 8u) * 2u +
        24u * (ah128 + lcu64_h * 16u) +
        24u * (ah128 / 2u + lcu64_h * 12u) * 2u +
        24u * (ah128 + lcu64_h * 16u) +
        16u * (ah128 + lcu64_h * 16u) +
        16u * (ah128 / 2u + lcu64_h * 12u) * 2u;
    const uint32_t fe_left_ctrl = 16u * (ah128 / 16u + lcu64_h) + 3u * 16u * lcu64_h;
    const uint32_t se_top_ctrl = iris_div_up(w, 8u) * 16u;
    const uint32_t se_left_ctrl = iris_max_u32(iris_div_up(h, 16u) * 16u,
                                  iris_max_u32(iris_div_up(h, 32u) * 16u, iris_div_up(h, 64u) * 16u));
    const uint32_t pe_top_data = iris_max_u32(iris_div_up(w, 16u) * 96u,
                                 iris_max_u32(iris_div_up(w, 32u) * 192u, iris_div_up(w, 64u) * 384u));
    const uint32_t vsp_top = iris_max_u32(iris_div_up(w, 64u) * 1280u, iris_div_up(w, 128u) * 2304u);
    const uint32_t recon_meta = (iris_align_up(h, 8u) / 2u) * 64u;
    const uint32_t qp = iris_div_up(w, 64u) * iris_div_up(h, 64u) * 128u;

    const uint32_t opbwr8 = (iris_div_up(iris_align_up(w, 128u), 32u) + 63u) * 256u;
    const uint32_t opbwr10 = (iris_div_up(iris_align_up(w, 256u), 48u) + 63u) * 256u;
    const uint32_t opbwr = iris_max_u32(opbwr8, opbwr10);

    uint32_t sz =
        iris_align_up(fe_top_data, 256u) +
        iris_align_up(fe_top_ctrl, 256u) +
        iris_align_up(fe_left_data, 256u) * 4u +
        iris_align_up(fe_left_ctrl, 256u) * 4u +
        iris_align_up(se_left_ctrl, 256u) * 4u +
        iris_align_up(se_top_ctrl, 256u) +
        iris_align_up(pe_top_data, 256u) +
        iris_align_up(vsp_top, 256u) +
        iris_align_up(recon_meta, 256u) * 2u +
        iris_align_up(qp, 256u);
    sz = iris_align_up(sz + opbwr, 256u);
    return iris_align_up((sz + vpss_lb) * 2u, 256u);
}

void elden_iris_vpu35_buf_sizes_ex(uint32_t hfi_codec, uint32_t width, uint32_t height,
                                   uint32_t fw_min_count, int is_10bit, int drap_enabled,
                                   EldenIrisVpuBufSizes *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (width < 64u) width = 64u;
    if (height < 64u) height = 64u;
    if (fw_min_count < 1u) fw_min_count = 1u;

    /* BIN (num_vpp_pipes = 4) */
    const uint32_t aw16 = iris_align_up(width, 16u);
    const uint32_t ah16 = iris_align_up(height, 16u);
    const uint32_t yuv = ((uint64_t)aw16 * ah16 <= 1280ULL * 736ULL)
        ? ((1280u * 736u * 3u) >> 1)
        : ((aw16 * ah16 * 3u) >> 1);
    if (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC || hfi_codec == IRIS_HFI_CODEC_DEC_AV1) {
        out->bin = iris_align_up((yuv * 2u) / 4u, 256u) * 4u
                 + iris_align_up((yuv * 2u) / 4u, 256u) * 4u;
    } else if (hfi_codec == IRIS_HFI_CODEC_DEC_VP9) {
        const uint32_t vp9_yuv = (aw16 * ah16 * 3u) / 2u;
        const uint32_t thresh = (1280u * 736u * 3u) >> 1;
        const uint32_t myuv = iris_max_u32(vp9_yuv, thresh);
        const uint32_t hdr = iris_align_up(((myuv * 1u / 2u) * 2u) / 4u, 256u);
        const uint32_t res = iris_align_up(((myuv * 3u / 2u) * 2u) / 4u, 256u);
        out->bin = (hdr + res) * 4u;
    } else {
        out->bin = iris_align_up((yuv * 1u) / 4u, 256u) * 4u
                 + iris_align_up((yuv * 3u) / 4u, 256u) * 4u;
    }

    /* COMV */
    if (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC) {
        const uint32_t mbw = (width + 15u) >> 4;
        const uint32_t mbh = (height + 15u) >> 4;
        out->comv = iris_align_up((mbw * mbh) << 8, 512u) * fw_min_count + 512u;
    } else if (hfi_codec == IRIS_HFI_CODEC_DEC_VP9) {
        out->comv = 0u; /* VP9 stores COMV inside PERSIST on VPU35 */
    } else if (hfi_codec == IRIS_HFI_CODEC_DEC_AV1) {
        out->comv = drap_enabled ? 0u : iris_comv_av1d(width, height, fw_min_count);
    } else {
        const uint32_t mbw = iris_div_up(width, 16u);
        const uint32_t mbh = iris_div_up(height, 16u);
        const uint32_t cz = iris_align_up(iris_align_up(iris_align_up(mbw << 2, 16u) * ((mbh + 1u) >> 1), 64u) << 1, 512u);
        const uint32_t cm = iris_align_up(iris_align_up(iris_align_up(mbw << 7, 16u) * ((mbh + 1u) >> 1), 64u) << 1, 512u);
        out->comv = (cm + cz + 512u) * fw_min_count + 512u;
    }

    /* NON_COMV */
    if (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC) {
        const uint32_t w64 = iris_align_up(width, 64u) / 16u;
        const uint32_t h64 = iris_align_up(height, 64u) / 16u;
        const uint32_t s = iris_align_up(w64 * h64 * 32u, 256u);
        const uint32_t ms = iris_min_u32(s, 3601u);
        const uint32_t bse = 2u * ms * 64u;
        const uint32_t vpp = iris_min_u32(2u * iris_align_up(ms, 4u) * 256u, 1u << 20);
        out->non_comv = iris_align_up(
            iris_align_up(bse, 256u) +
            iris_align_up(vpp, 256u) +
            iris_align_up(32u * 20u * 22u * 4u, 256u) +
            iris_align_up(4u * w64 * h64, 256u) +
            32u * 2048u + 4096u, 256u);
    } else if (hfi_codec == IRIS_HFI_CODEC_DEC_VP9 || hfi_codec == IRIS_HFI_CODEC_DEC_AV1) {
        out->non_comv = 0u;
    } else {
        const uint32_t ah32 = iris_align_up(height, 32u);
        const uint32_t m = iris_min_u32(iris_div_up(ah32, 16u) * 48u, 1800u);
        const uint32_t bse = m * 128u;
        const uint32_t vpp = iris_min_u32(m * 512u, 1u << 20);
        out->non_comv = iris_align_up(
            iris_align_up(bse, 256u) + iris_align_up(vpp, 256u) + 32u * 2048u, 256u);
    }

    /* LINE (with OPB split-mode vpss_lb enabled for linear NV12/P010) */
    const uint32_t topY = iris_max_u32(
        iris_align_up((iris_align_up(width, 32u) / 32u) * 256u, 256u) + 31u * 256u,
        32u * iris_align_up(height, 8u));
    const uint32_t llb = iris_align_up((iris_align_up(height, 8u) / 2u) * 64u, 32u);
    const uint32_t vpss_lb = 2u * topY + 2u * llb;
    if (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC) {
        const uint32_t seL = iris_max_u32(
            ((height + 15u) / 8u) * 16u,
            iris_max_u32(((height + 31u) / 8u) * 16u, ((height + 63u) / 8u) * 16u));
        const uint32_t w64 = iris_align_up(width, 64u);
        const uint32_t h64 = iris_align_up(height, 64u);
        out->line = iris_align_up(
            iris_align_up(640u * (w64 + 8u) * 2u, 256u) +
            iris_align_up(64u * (w64 / 16u), 256u) +
            iris_align_up(64u * (h64 / 16u), 256u) * 4u +
            iris_align_up(seL, 256u) * 4u +
            iris_align_up(128u * ((width + 15u) >> 4), 256u) +
            iris_align_up(384u * (aw16 / 16u), 256u) +
            iris_align_up(((width + 63u) >> 6) * 128u, 256u) +
            iris_align_up(((height + 63u) >> 6) * 128u, 256u) * 4u +
            iris_align_up(ah16 * 32u, 256u) * 4u +
            iris_align_up(iris_div_up(width, 64u) * iris_div_up(height, 64u) * 128u, 256u) +
            vpss_lb, 256u);
    } else if (hfi_codec == IRIS_HFI_CODEC_DEC_VP9) {
        out->line = iris_line_vp9d(width, height, vpss_lb);
    } else if (hfi_codec == IRIS_HFI_CODEC_DEC_AV1) {
        out->line = iris_line_av1d(width, height, vpss_lb);
    } else {
        const uint32_t mbw = iris_div_up(width, 16u);
        const uint32_t mbh = iris_div_up(height, 16u);
        const uint32_t base =
            iris_align_up(640u * aw16 * 3u, 256u) +
            iris_align_up(64u * mbw, 256u) +
            iris_align_up(64u * mbh, 256u) * 4u +
            iris_align_up(16u * mbw, 256u) +
            iris_align_up(16u * mbh, 256u) * 4u +
            iris_align_up(384u * mbw, 256u) +
            iris_align_up(mbw << 7, 256u) +
            iris_align_up(ah16 * 32u, 256u) * 2u +
            iris_align_up(iris_div_up(width, 64u) * iris_div_up(height, 64u) * 128u, 256u);
        out->line = iris_align_up(iris_align_up(base, 256u) + vpss_lb, 256u);
    }

    /* PERSIST */
    if (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC)
        out->persist = 397568u;
    else if (hfi_codec == IRIS_HFI_CODEC_DEC_VP9)
        out->persist = iris_persist_vp9d();
    else if (hfi_codec == IRIS_HFI_CODEC_DEC_AV1)
        out->persist = drap_enabled ? iris_persist_av1d(4096u, 2304u, 16u)
                                    : iris_persist_av1d(0u, 0u, 0u);
    else
        out->persist = 498176u;

    /* PARTIAL (AV1 IBC buffer) */
    out->partial = (hfi_codec == IRIS_HFI_CODEC_DEC_AV1) ? iris_ibc_av1d(width, height) : 0u;

    /* DPB: 8-bit QC08C UBWC and 10-bit QC10C (TP10_UBWC) per buffer */
    const uint32_t hw = (width + 1u) >> 1;
    const uint32_t hh = (height + 1u) >> 1;
    const uint32_t ym  = iris_align_up(iris_align_up(iris_div_up(width, 32u), 64u) *
                                       iris_align_up(iris_div_up(height, 8u), 16u), 4096u);
    const uint32_t yp  = iris_align_up(iris_align_up(width, 128u) * iris_align_up(height, 32u), 4096u);
    const uint32_t uvm = iris_align_up(iris_align_up(iris_div_up(hw, 16u), 64u) *
                                       iris_align_up(iris_div_up(hh, 8u), 16u), 4096u);
    const uint32_t uvp = iris_align_up(iris_align_up(width, 128u) * iris_align_up(hh, 32u), 4096u);
    const uint32_t dpb8 = ym + yp + uvm + uvp;

    const uint32_t w192 = ((width + 191u) / 192u) * 192u;
    const uint32_t hw192 = (w192 + 1u) >> 1;
    const uint32_t ym10 = iris_align_up(iris_align_up(iris_div_up(w192, 48u), 64u) *
                                        iris_align_up(iris_div_up(height, 4u), 16u), 4096u);
    const uint32_t ystr10 = iris_align_up((w192 * 4u) / 3u, 256u);
    const uint32_t yp10 = iris_align_up(ystr10 * iris_align_up(height, 16u), 4096u);
    const uint32_t uvm10 = iris_align_up(iris_align_up(iris_div_up(hw192, 24u), 64u) *
                                         iris_align_up(iris_div_up(hh, 4u), 16u), 4096u);
    const uint32_t uvp10 = iris_align_up(ystr10 * iris_align_up(hh, 16u), 4096u);
    out->dpb_10bit = iris_align_up(ym10 + yp10 + uvm10 + uvp10, 4096u);
    out->dpb = is_10bit ? out->dpb_10bit : dpb8;

    /* Linear NV12 (8-bit) output layout */
    out->nv12_stride  = iris_align_up(width, 128u);
    out->nv12_scan_y  = iris_align_up(height, 32u);
    out->nv12_scan_uv = out->nv12_scan_y / 2u;
    out->nv12_size    = iris_align_up(out->nv12_stride * (out->nv12_scan_y + out->nv12_scan_uv), 4096u);

    /* Linear P010 (10-bit, Apple 'x420'/'xf20') output layout */
    out->p010_pixel_stride = iris_align_up(width, 128u);
    out->p010_stride       = iris_align_up(width * 2u, 256u);
    out->p010_scan_y       = iris_align_up(height, 32u);
    out->p010_scan_uv      = out->p010_scan_y / 2u;
    out->p010_size         = iris_align_up(out->p010_stride * (out->p010_scan_y + out->p010_scan_uv), 4096u);
}

void elden_iris_vpu35_buf_sizes(uint32_t hfi_codec, uint32_t width, uint32_t height,
                                uint32_t fw_min_count, EldenIrisVpuBufSizes *out)
{
    elden_iris_vpu35_buf_sizes_ex(hfi_codec, width, height, fw_min_count, 0, 0, out);
}

int elden_iris_dims_valid(uint32_t width, uint32_t height)
{
    return (width >= 64u && height >= 64u && width <= 4096u && height <= 4096u &&
            (uint64_t)width * (uint64_t)height <= 4096ULL * 2304ULL) ? 1 : 0;
}

int elden_iris_surface_matches_zc(uint32_t planes, uint64_t p0_offset, uint64_t p0_stride,
                                  uint64_t p1_offset, uint64_t p1_stride, uint64_t total_bytes,
                                  uint32_t width, uint32_t height, int is_10bit,
                                  uint32_t *out_stride, uint32_t *out_pixel_stride,
                                  uint32_t *out_scan_y, uint32_t *out_size)
{
    if (planes != 2u || (p0_offset & 4095u) != 0u || p0_stride == 0u) return 0;
    const uint32_t min_stride = is_10bit ? ((width * 2u + 255u) & ~255u) : ((width + 127u) & ~127u);
    const uint32_t align_mask = is_10bit ? 255u : 127u;
    const uint32_t min_scan_y = (height + 31u) & ~31u;
    if (p0_stride < min_stride || (p0_stride & align_mask) != 0u) return 0;
    if (p1_stride != p0_stride) return 0;
    if (p1_offset <= p0_offset) return 0;
    const uint64_t uv_rel = p1_offset - p0_offset;
    if ((uv_rel % p0_stride) != 0u) return 0;
    const uint64_t scan_y = uv_rel / p0_stride;
    if (scan_y < min_scan_y || (scan_y & 31u) != 0u || scan_y > 8192u) return 0;
    const uint64_t scan_uv = scan_y / 2u;
    const uint64_t need = p1_offset + p1_stride * scan_uv;
    if (need > total_bytes || total_bytes > ELDEN_IRIS_OUT_SLOT_SIZE) return 0;
    if (out_stride) *out_stride = (uint32_t)p0_stride;
    if (out_pixel_stride) *out_pixel_stride = is_10bit ? (uint32_t)(p0_stride / 2u) : (uint32_t)p0_stride;
    if (out_scan_y) *out_scan_y = (uint32_t)scan_y;
    if (out_size) *out_size = (uint32_t)((need - p0_offset + 4095ULL) & ~4095ULL);
    return 1;
}

int elden_iris_psc_plan(uint32_t hfi_codec, const EldenIrisSubcrParams *sp,
                        uint32_t init_w, uint32_t init_h,
                        uint32_t cur_coded_w, uint32_t cur_coded_h,
                        uint32_t cur_disp_w, uint32_t cur_disp_h,
                        int cur_is_10bit, uint32_t cur_fw_min, uint32_t cur_dpb_count,
                        int output_started, uint32_t max_dpb_slots,
                        EldenIrisPscPlan *plan)
{
    if (!sp || !plan) return (int)ELDEN_IRIS_PSC_REJECT_DIMS;
    memset(plan, 0, sizeof(*plan));

    const uint32_t raw_w  = (sp->bitstream_resolution >> 16) & 0xffffu;
    const uint32_t raw_h  = sp->bitstream_resolution & 0xffffu;
    const uint32_t crop_l = (sp->crop_offsets[0] >> 16) & 0xffffu;
    const uint32_t crop_t = sp->crop_offsets[0] & 0xffffu;
    const uint32_t crop_r = (sp->crop_offsets[1] >> 16) & 0xffffu;
    const uint32_t crop_b = sp->crop_offsets[1] & 0xffffu;

    const uint32_t coded_w = raw_w ? raw_w : init_w;
    const uint32_t coded_h = raw_h ? raw_h : init_h;
    uint32_t disp_w = (coded_w > crop_l + crop_r) ? (coded_w - crop_l - crop_r) : coded_w;
    uint32_t disp_h = (coded_h > crop_t + crop_b) ? (coded_h - crop_t - crop_b) : coded_h;
    if (!disp_w || !disp_h) { disp_w = init_w; disp_h = init_h; }

    if (!elden_iris_dims_valid(coded_w, coded_h)) {
        plan->action = ELDEN_IRIS_PSC_REJECT_DIMS;
        return (int)plan->action;
    }
    if (sp->bit_depth != 0u &&
        sp->bit_depth != IRIS_HFI_BIT_DEPTH_8 &&
        sp->bit_depth != IRIS_HFI_BIT_DEPTH_10) {
        plan->action = ELDEN_IRIS_PSC_REJECT_BITDEPTH;
        return (int)plan->action;
    }

    uint32_t fw_min = sp->fw_min_count ? sp->fw_min_count : 4u;
    if (max_dpb_slots > 0u && fw_min > max_dpb_slots) fw_min = max_dpb_slots;
    uint32_t dpb_count = (hfi_codec == IRIS_HFI_CODEC_DEC_AV1) ? 11u : fw_min;
    if (max_dpb_slots > 0u && dpb_count > max_dpb_slots) dpb_count = max_dpb_slots;

    const uint8_t is_10bit = (sp->bit_depth == IRIS_HFI_BIT_DEPTH_10) ? 1u : 0u;
    plan->coded_w   = coded_w;
    plan->coded_h   = coded_h;
    plan->disp_w    = disp_w;
    plan->disp_h    = disp_h;
    plan->fw_min    = fw_min;
    plan->dpb_count = dpb_count;
    plan->is_10bit  = is_10bit;

    if (!output_started) {
        plan->action = ELDEN_IRIS_PSC_FIRST_START;
        plan->notify_dpba = 0u;
        return (int)plan->action;
    }

    const int geom_changed =
        (coded_w != cur_coded_w) || (coded_h != cur_coded_h) ||
        (disp_w != cur_disp_w) || (disp_h != cur_disp_h) ||
        ((int)is_10bit != (cur_is_10bit ? 1 : 0));
    const int dpb_grew = (fw_min > cur_fw_min) || (dpb_count > cur_dpb_count);

    if (geom_changed || dpb_grew) {
        plan->action = ELDEN_IRIS_PSC_RECONFIG;
        plan->notify_dpba = ((disp_w != cur_disp_w) || (disp_h != cur_disp_h) ||
                             ((int)is_10bit != (cur_is_10bit ? 1 : 0))) ? 1u : 0u;
    } else {
        plan->action = ELDEN_IRIS_PSC_RESUME_ONLY;
        plan->notify_dpba = 0u;
    }
    return (int)plan->action;
}

static uint32_t read_be16(const uint8_t *p)
{
    return ((uint32_t)p[0] << 8) | (uint32_t)p[1];
}

static uint32_t read_be_n(const uint8_t *p, uint8_t n)
{
    uint32_t v = 0u;
    for (uint8_t i = 0; i < n; ++i) v = (v << 8) | (uint32_t)p[i];
    return v;
}

static int append_startcode_nal(uint8_t *dst, uint32_t cap, uint32_t *pos,
                                const uint8_t *nal, uint32_t nal_len)
{
    if (!nal_len) return 0;
    if (*pos + 4u + nal_len > cap) return -1;
    dst[*pos + 0u] = 0x00u;
    dst[*pos + 1u] = 0x00u;
    dst[*pos + 2u] = 0x00u;
    dst[*pos + 3u] = 0x01u;
    memcpy(dst + *pos + 4u, nal, nal_len);
    *pos += 4u + nal_len;
    return 0;
}

uint32_t elden_iris_parse_avcc(const uint8_t *avcc, uint32_t len,
                               uint8_t *out_annexb, uint32_t cap, uint8_t *out_nal_len_size)
{
    if (!avcc || !out_annexb || len < 7u) return 0u;
    const uint8_t nal_sz = (uint8_t)((avcc[4] & 3u) + 1u);
    if (out_nal_len_size) *out_nal_len_size = nal_sz;
    uint32_t off = 6u;
    uint32_t pos = 0u;
    const uint32_t num_sps = avcc[5] & 0x1fu;
    for (uint32_t i = 0; i < num_sps; ++i) {
        if (off + 2u > len) return 0u;
        const uint32_t slen = read_be16(avcc + off);
        off += 2u;
        if (off + slen > len) return 0u;
        if (append_startcode_nal(out_annexb, cap, &pos, avcc + off, slen) != 0) return 0u;
        off += slen;
    }
    if (off + 1u > len) return pos;
    const uint32_t num_pps = avcc[off++];
    for (uint32_t i = 0; i < num_pps; ++i) {
        if (off + 2u > len) return 0u;
        const uint32_t plen = read_be16(avcc + off);
        off += 2u;
        if (off + plen > len) return 0u;
        if (append_startcode_nal(out_annexb, cap, &pos, avcc + off, plen) != 0) return 0u;
        off += plen;
    }
    return pos;
}

uint32_t elden_iris_parse_hvcc(const uint8_t *hvcc, uint32_t len,
                               uint8_t *out_annexb, uint32_t cap, uint8_t *out_nal_len_size)
{
    if (!hvcc || !out_annexb || len < 23u) return 0u;
    const uint8_t nal_sz = (uint8_t)((hvcc[21] & 3u) + 1u);
    if (out_nal_len_size) *out_nal_len_size = nal_sz;
    const uint32_t num_arrays = hvcc[22];
    uint32_t off = 23u;
    uint32_t pos = 0u;
    for (uint32_t a = 0; a < num_arrays; ++a) {
        if (off + 3u > len) return 0u;
        const uint32_t num_nalus = read_be16(hvcc + off + 1u);
        off += 3u;
        for (uint32_t i = 0; i < num_nalus; ++i) {
            if (off + 2u > len) return 0u;
            const uint32_t nlen = read_be16(hvcc + off);
            off += 2u;
            if (off + nlen > len) return 0u;
            if (append_startcode_nal(out_annexb, cap, &pos, hvcc + off, nlen) != 0) return 0u;
            off += nlen;
        }
    }
    return pos;
}

uint8_t elden_iris_hvcc_bit_depth(const uint8_t *hvcc, uint32_t len)
{
    if (!hvcc || len < 23u) return 8u;
    const uint8_t profile_idc = hvcc[1] & 0x1fu;
    const uint8_t luma_bits = (uint8_t)((hvcc[17] & 0x07u) + 8u);
    const uint8_t chroma_bits = (uint8_t)((hvcc[18] & 0x07u) + 8u);
    if (luma_bits > 10u || chroma_bits > 10u) return (luma_bits > chroma_bits) ? luma_bits : chroma_bits;
    if (luma_bits >= 10u || chroma_bits >= 10u || profile_idc == 2u) return 10u;
    return 8u;
}

int elden_iris_hvcc_is_supported(const uint8_t *hvcc, uint32_t len, uint8_t *out_bit_depth)
{
    if (out_bit_depth) *out_bit_depth = 8u;
    if (!hvcc || len < 23u) return 1; /* defer to hardware SPS check if header minimal */
    const uint8_t chroma_fmt = hvcc[16] & 0x03u; /* 1=4:2:0; 2=4:2:2, 3=4:4:4 unsupported */
    const uint8_t bd = elden_iris_hvcc_bit_depth(hvcc, len);
    if (out_bit_depth) *out_bit_depth = bd;
    if (chroma_fmt >= 2u || bd > 10u) return 0;
    return 1;
}

int elden_iris_parse_vpcc(const uint8_t *vpcc, uint32_t len,
                          uint8_t *out_profile, uint8_t *out_bit_depth)
{
    if (!vpcc || len < 8u) return 0;
    /* ISO BMFF 'vpcC' is a FullBox (4-byte version/flags header + 8+ bytes config).
     * Also accept raw 8-byte VPCodecConfigurationRecord if version header was stripped. */
    uint32_t off = 0u;
    if (len >= 12u && vpcc[0] == 1u && vpcc[1] == 0u && vpcc[2] == 0u && vpcc[3] == 0u) {
        off = 4u;
    } else if (len >= 12u && vpcc[0] == 0u && vpcc[1] == 0u && vpcc[2] == 0u && vpcc[3] == 0u &&
               ((vpcc[6] >> 4) == 8u || (vpcc[6] >> 4) == 10u || (vpcc[6] >> 4) == 12u)) {
        off = 4u;
    }
    if (off + 8u > len) return 0;
    const uint8_t profile = vpcc[off];
    const uint8_t bit_depth = (uint8_t)(vpcc[off + 2u] >> 4);
    if (profile > 3u || (bit_depth != 8u && bit_depth != 10u && bit_depth != 12u)) return 0;
    if (out_profile) *out_profile = profile;
    if (out_bit_depth) *out_bit_depth = bit_depth;
    return 1;
}

int elden_iris_parse_av1c(const uint8_t *av1c, uint32_t len,
                          uint8_t *out_profile, uint8_t *out_bit_depth,
                          uint8_t *out_config_obus, uint32_t cap, uint32_t *out_obu_len)
{
    if (out_obu_len) *out_obu_len = 0u;
    if (!av1c || len < 4u) return 0;
    /* AV1CodecConfigurationRecord: marker(1)=1, version(7)=1 -> byte0 == 0x81 */
    if (av1c[0] != 0x81u) return 0;
    const uint8_t profile = (uint8_t)(av1c[1] >> 5);
    const uint8_t high_bd = (uint8_t)((av1c[2] >> 6) & 1u);
    const uint8_t twelve_bit = (uint8_t)((av1c[2] >> 5) & 1u);
    const uint8_t bit_depth = high_bd ? (twelve_bit ? 12u : 10u) : 8u;
    if (profile > 2u) return 0;
    if (out_profile) *out_profile = profile;
    if (out_bit_depth) *out_bit_depth = bit_depth;
    const uint32_t obu_len = len - 4u;
    if (obu_len > 0u && out_config_obus) {
        if (obu_len > cap) return 0;
        memcpy(out_config_obus, av1c + 4u, obu_len);
    }
    if (out_obu_len) *out_obu_len = obu_len;
    return 1;
}

uint32_t elden_iris_nalu_to_annexb(uint32_t hfi_codec, uint8_t nal_len_size,
                                   const uint8_t *src, uint32_t src_len,
                                   const uint8_t *extradata, uint32_t extradata_len,
                                   int force_extradata, int prepend_on_idr,
                                   uint8_t *dst, uint32_t dst_cap, int *out_is_idr)
{
    if (out_is_idr) *out_is_idr = 0;
    if (!src || !dst || src_len == 0u) return 0u;

    /* VP9 and AV1 are raw frame/OBU bitstreams (no Annex-B start codes or NAL length prefixes). */
    if (hfi_codec == IRIS_HFI_CODEC_DEC_VP9) {
        if (src_len > dst_cap) return 0u;
        /* VP9 uncompressed header: frame_marker (bits 7:6) == 2; for profile 0/1/2 bit 2 is frame_type (0 = keyframe). */
        if (((src[0] >> 6) & 3u) == 2u) {
            const uint8_t prof_lo = (uint8_t)((src[0] >> 5) & 1u);
            const uint8_t prof_hi = (uint8_t)((src[0] >> 4) & 1u);
            const uint8_t show_existing = (uint8_t)((src[0] >> 3) & 1u);
            const uint8_t frame_type = (prof_lo == 1u && prof_hi == 1u)
                ? (uint8_t)((src[0] >> 1) & 1u)
                : (uint8_t)((src[0] >> 2) & 1u);
            if (!show_existing && frame_type == 0u && out_is_idr) *out_is_idr = 1;
        }
        memcpy(dst, src, src_len);
        return src_len;
    }

    if (hfi_codec == IRIS_HFI_CODEC_DEC_AV1) {
        /* Inspect leading OBU header: forbidden(1)=0, obu_type(4)=bits[6:3]. Type 1 = OBU_SEQUENCE_HEADER. */
        const uint8_t first_obu_type = (uint8_t)((src[0] >> 3) & 0x0fu);
        const int has_seq_hdr = ((src[0] & 0x80u) == 0u && first_obu_type == 1u) ? 1 : 0;
        if (has_seq_hdr && out_is_idr) *out_is_idr = 1;
        uint32_t pos = 0u;
        if (extradata && extradata_len && force_extradata && !has_seq_hdr) {
            if (extradata_len > dst_cap) return 0u;
            memcpy(dst, extradata, extradata_len);
            pos += extradata_len;
        }
        if (pos + src_len > dst_cap) return 0u;
        memcpy(dst + pos, src, src_len);
        return pos + src_len;
    }

    if (nal_len_size == 0u || nal_len_size > 4u) return 0u;

    /* Pass 1: inspect NAL types to detect IDR/IRAP and parameter sets. */
    int has_idr = 0;
    int has_vps = 0, has_sps = 0, has_pps = 0;
    uint32_t scan = 0u;
    while (scan + nal_len_size <= src_len) {
        const uint32_t nlen = read_be_n(src + scan, nal_len_size);
        scan += nal_len_size;
        if (nlen == 0u || nlen > src_len - scan) break;
        const uint8_t b0 = src[scan];
        if (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC) {
            const uint8_t ntype = (uint8_t)((b0 >> 1) & 0x3fu);
            if (ntype >= 16u && ntype <= 21u) has_idr = 1;
            if (ntype == 32u) has_vps = 1;
            if (ntype == 33u) has_sps = 1;
            if (ntype == 34u) has_pps = 1;
        } else {
            const uint8_t ntype = (uint8_t)(b0 & 0x1fu);
            if (ntype == 5u) has_idr = 1;
            if (ntype == 7u) has_sps = 1;
            if (ntype == 8u) has_pps = 1;
        }
        scan += nlen;
    }
    if (out_is_idr) *out_is_idr = has_idr;

    const int has_all_ps = (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC)
        ? (has_vps && has_sps && has_pps) : (has_sps && has_pps);

    uint32_t pos = 0u;
    if (extradata && extradata_len && (force_extradata || (!has_all_ps && prepend_on_idr && has_idr))) {
        if (extradata_len > dst_cap) return 0u;
        memcpy(dst, extradata, extradata_len);
        pos += extradata_len;
    }

    /* Pass 2: emit start-code-prefixed NALUs. */
    uint32_t off = 0u;
    while (off + nal_len_size <= src_len) {
        const uint32_t nlen = read_be_n(src + off, nal_len_size);
        off += nal_len_size;
        if (nlen == 0u || nlen > src_len - off) break;
        if (append_startcode_nal(dst, dst_cap, &pos, src + off, nlen) != 0) return 0u;
        off += nlen;
    }
    return pos;
}

size_t elden_iris_hfi_format_dbg(const void *dbg_buf, uint32_t dbg_bytes,
                                 uint32_t *out_level, char *out_str, size_t out_cap)
{
    if (out_level) *out_level = 0u;
    if (!out_str || out_cap == 0u) return 0u;
    out_str[0] = '\0';
    if (!dbg_buf || dbg_bytes <= sizeof(IrisHfiDebugHeader) + 1u) return 0u;
    IrisHfiDebugHeader dh;
    memcpy(&dh, dbg_buf, sizeof(dh));
    if (out_level) *out_level = dh.debug_level;
    /* Linux iris_hfi_gen2_response.c:1005: ASCII message starts at packet + sizeof(hfi_debug_header) + 1. */
    const uint8_t *src = (const uint8_t *)dbg_buf + sizeof(IrisHfiDebugHeader) + 1u;
    const uint32_t avail = dbg_bytes - (uint32_t)sizeof(IrisHfiDebugHeader) - 1u;
    size_t dst = 0u;
    for (uint32_t i = 0; i < avail && dst + 1u < out_cap; ++i) {
        uint8_t c = src[i];
        if (c == 0u) break;
        if (c == '\r' || c == '\n') c = ' ';
        if (c >= 0x20u && c <= 0x7eu) out_str[dst++] = (char)c;
    }
    out_str[dst] = '\0';
    return dst;
}

size_t elden_iris_hfi_read_sfr(EldenIrisHfi *hfi, char *out_str, size_t out_cap)
{
    if (!out_str || out_cap == 0u) return 0u;
    out_str[0] = '\0';
    if (!hfi || !hfi->sfr_va) return 0u;
    hfi_inval(hfi, hfi->sfr_va, ELDEN_IRIS_SFR_BYTES);
    const uint8_t *src = hfi->sfr_va + 4u;
    size_t dst = 0u;
    for (size_t i = 0; i < ELDEN_IRIS_SFR_BYTES - 4u && dst + 1u < out_cap; ++i) {
        uint8_t c = src[i];
        if (c == 0u) break;
        if (c == '\r' || c == '\n') c = ' ';
        if (c >= 0x20u && c <= 0x7eu) out_str[dst++] = (char)c;
    }
    out_str[dst] = '\0';
    return dst;
}

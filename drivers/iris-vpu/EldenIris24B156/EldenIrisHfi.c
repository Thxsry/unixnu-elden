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
    uint32_t payload[12];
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
    if (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC)
        payload[n++] = IRIS_HFI_PROP_TIER;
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
    uint32_t payload[4];
    uint32_t n = 0u;
    payload[n++] = IRIS_HFI_MODE_PROPERTY;
    if (port == IRIS_HFI_PORT_BITSTREAM) {
        payload[n++] = IRIS_HFI_PROP_NO_OUTPUT;
    } else {
        payload[n++] = IRIS_HFI_PROP_PICTURE_TYPE;
        if (hfi_codec == IRIS_HFI_CODEC_DEC_AVC)
            payload[n++] = IRIS_HFI_PROP_CABAC_SESSION;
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

void elden_iris_vpu35_buf_sizes(uint32_t hfi_codec, uint32_t width, uint32_t height,
                                uint32_t fw_min_count, EldenIrisVpuBufSizes *out)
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
    if (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC) {
        out->bin = iris_align_up((yuv * 2u) / 4u, 256u) * 4u
                 + iris_align_up((yuv * 2u) / 4u, 256u) * 4u;
    } else {
        out->bin = iris_align_up((yuv * 1u) / 4u, 256u) * 4u
                 + iris_align_up((yuv * 3u) / 4u, 256u) * 4u;
    }

    /* COMV */
    if (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC) {
        const uint32_t mbw = (width + 15u) >> 4;
        const uint32_t mbh = (height + 15u) >> 4;
        out->comv = iris_align_up((mbw * mbh) << 8, 512u) * fw_min_count + 512u;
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
    } else {
        const uint32_t ah32 = iris_align_up(height, 32u);
        const uint32_t m = iris_min_u32(iris_div_up(ah32, 16u) * 48u, 1800u);
        const uint32_t bse = m * 128u;
        const uint32_t vpp = iris_min_u32(m * 512u, 1u << 20);
        out->non_comv = iris_align_up(
            iris_align_up(bse, 256u) + iris_align_up(vpp, 256u) + 32u * 2048u, 256u);
    }

    /* LINE (with OPB split-mode vpss_lb enabled for linear NV12) */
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
    out->persist = (hfi_codec == IRIS_HFI_CODEC_DEC_HEVC) ? 397568u : 498176u;

    /* DPB (QC08C UBWC per buffer) */
    const uint32_t hw = (width + 1u) >> 1;
    const uint32_t hh = (height + 1u) >> 1;
    const uint32_t ym  = iris_align_up(iris_align_up(iris_div_up(width, 32u), 64u) *
                                       iris_align_up(iris_div_up(height, 8u), 16u), 4096u);
    const uint32_t yp  = iris_align_up(iris_align_up(width, 128u) * iris_align_up(height, 32u), 4096u);
    const uint32_t uvm = iris_align_up(iris_align_up(iris_div_up(hw, 16u), 64u) *
                                       iris_align_up(iris_div_up(hh, 8u), 16u), 4096u);
    const uint32_t uvp = iris_align_up(iris_align_up(width, 128u) * iris_align_up(hh, 32u), 4096u);
    out->dpb = ym + yp + uvm + uvp;

    /* Linear NV12 output layout */
    out->nv12_stride  = iris_align_up(width, 128u);
    out->nv12_scan_y  = iris_align_up(height, 32u);
    out->nv12_scan_uv = out->nv12_scan_y / 2u;
    out->nv12_size    = iris_align_up(out->nv12_stride * (out->nv12_scan_y + out->nv12_scan_uv), 4096u);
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

uint32_t elden_iris_nalu_to_annexb(uint32_t hfi_codec, uint8_t nal_len_size,
                                   const uint8_t *src, uint32_t src_len,
                                   const uint8_t *extradata, uint32_t extradata_len,
                                   int force_extradata, int prepend_on_idr,
                                   uint8_t *dst, uint32_t dst_cap, int *out_is_idr)
{
    if (out_is_idr) *out_is_idr = 0;
    if (!src || !dst || src_len == 0u || nal_len_size == 0u || nal_len_size > 4u) return 0u;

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

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) PMIC GLINK "PMIC_RTR_ADSP_APPS" Demux & USBC_PAN Wire Codec.
 * Pure freestanding C11 (-mgeneral-regs-only); zero heap allocs; zero mutable globals.
 */
#include "EldenUsbcGlinkDemux.h"
#include <string.h>

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

enum EldenGlinkRoute elden_usbc_glink_classify(const uint8_t *msg, size_t len)
{
    if (!msg || len < 12u) return EldenGlinkRouteInvalid;

    const uint32_t owner  = rd_le32(msg + 0u);
    const uint32_t type   = rd_le32(msg + 4u);
    const uint32_t opcode = rd_le32(msg + 8u);

    if (owner == ELDEN_PMIC_OWNER_BATTMGR) {
        return EldenGlinkRouteBattmgr;
    }
    if (owner == ELDEN_PMIC_OWNER_USBC) {
        return EldenGlinkRouteUcsi;
    }
    if (owner == ELDEN_PMIC_OWNER_USBC_PAN) {
        const uint8_t op_lo = (uint8_t)(opcode & 0xffu);
        if (op_lo == ELDEN_PMIC_PAN_OP_WRITE_REQ && type == ELDEN_PMIC_TYPE_REQ_RESP) {
            return EldenGlinkRoutePanAck;
        }
        if (op_lo == ELDEN_PMIC_PAN_OP_NOTIFY_IND &&
            type == ELDEN_PMIC_TYPE_NOTIFY &&
            len >= ELDEN_PMIC_PAN_NOTIFY_BYTES) {
            return EldenGlinkRoutePanNotify;
        }
        return EldenGlinkRouteIgnored;
    }
    return EldenGlinkRouteIgnored;
}

int elden_usbc_pan_decode_notify(const uint8_t *msg, size_t len, EldenUsbcPanEvent *out)
{
    if (!msg || !out || len < ELDEN_PMIC_PAN_NOTIFY_BYTES) {
        return -22;
    }

    const uint32_t owner  = rd_le32(msg + 0u);
    const uint32_t type   = rd_le32(msg + 4u);
    const uint32_t opcode = rd_le32(msg + 8u);
    if (owner != ELDEN_PMIC_OWNER_USBC_PAN ||
        type != ELDEN_PMIC_TYPE_NOTIFY ||
        (opcode & 0xffu) != ELDEN_PMIC_PAN_OP_NOTIFY_IND) {
        return -22;
    }

    const uint8_t port_idx   = msg[12];
    const uint8_t raw_orient = msg[13];
    const uint8_t raw_mux    = msg[14];
    if (port_idx >= ELDEN_PMIC_PAN_MAX_PORTS) {
        return -22;
    }

    memset(out, 0, sizeof(*out));
    out->port_idx        = port_idx;
    out->raw_orientation = raw_orient;
    out->raw_mux_ctrl    = raw_mux;
    out->vid             = rd_le16(msg + 16u);

    /* Linux pmic_glink_altmode.c:556 extracts svid from hdr->opcode >> 16; fall back to
     * payload bytes [18..19] if firmware populates payload svid with zero upper opcode. */
    const uint16_t hdr_svid = (uint16_t)((opcode >> 16) & 0xffffu);
    const uint16_t pay_svid = rd_le16(msg + 18u);
    out->svid = (hdr_svid != 0u) ? hdr_svid : pay_svid;

    /* SM8750 orientation mapping (pmic_glink_altmode.c:429):
     *   0 = TYPEC_ORIENTATION_NORMAL (CC1)
     *   1 = TYPEC_ORIENTATION_REVERSE (CC2 / flipped)
     *  >=2 = TYPEC_ORIENTATION_NONE (disconnected) */
    if (raw_orient == ELDEN_PAN_WIRE_ORIENT_NORMAL) {
        out->orientation = EldenPanOrientNormal;
    } else if (raw_orient == ELDEN_PAN_WIRE_ORIENT_REVERSE) {
        out->orientation = EldenPanOrientFlipped;
    } else {
        out->orientation = EldenPanOrientNone;
    }

    out->mux_ctrl = (raw_mux <= (uint8_t)EldenPanMuxTunneling)
                        ? (enum EldenPanMuxCtrl)raw_mux
                        : EldenPanMuxNoConn;

    /* Disconnect overrides orientation/connections cleanly. */
    if (out->mux_ctrl == EldenPanMuxNoConn) {
        out->orientation   = EldenPanOrientNone;
        out->usb_connected = false;
        out->dp_connected  = false;
        out->is_dp         = (out->svid == ELDEN_TYPEC_SVID_DP);
        return 0;
    }

    out->usb_connected = (out->mux_ctrl == EldenPanMuxUsb3Only ||
                          out->mux_ctrl == EldenPanMuxUsb3Dp ||
                          out->mux_ctrl == EldenPanMuxTunneling);
    out->is_dp         = (out->svid == ELDEN_TYPEC_SVID_DP ||
                          out->mux_ctrl == EldenPanMuxDp4Lane ||
                          out->mux_ctrl == EldenPanMuxUsb3Dp);

    if (out->is_dp) {
        /* pmic_glink_altmode.c:356-360: extended_data[0] at offset +20:
         *   bits [5:0] = pin assignment (0=HPD_OUT, 1=A, 2=B, 3=C, 4=D, 5=E, 6=F)
         *   bit 6      = hpd_state
         *   bit 7      = hpd_irq */
        const uint8_t dp_byte = msg[20];
        out->dp_pin_assign = (uint8_t)(dp_byte & 0x3fu);
        out->dp_hpd_state  = ((dp_byte >> 6) & 1u) != 0u;
        out->dp_hpd_irq    = ((dp_byte >> 7) & 1u) != 0u;

        if (out->mux_ctrl == EldenPanMuxDp4Lane ||
            out->dp_pin_assign == EldenPanDpPinC ||
            out->dp_pin_assign == EldenPanDpPinE) {
            out->dp_lanes = 4u;
        } else if (out->mux_ctrl == EldenPanMuxUsb3Dp ||
                   out->dp_pin_assign == EldenPanDpPinD ||
                   out->dp_pin_assign == EldenPanDpPinF) {
            out->dp_lanes = 2u;
        } else {
            out->dp_lanes = 0u;
        }
        out->dp_connected = (out->dp_lanes > 0u);
    }

    return 0;
}

static size_t encode_pan_write_req(uint32_t cmd, uint32_t arg, uint8_t out[ELDEN_PMIC_PAN_WRITE_REQ_BYTES])
{
    if (!out) return 0u;
    wr_le32(out + 0u,  ELDEN_PMIC_OWNER_USBC_PAN);
    wr_le32(out + 4u,  ELDEN_PMIC_TYPE_REQ_RESP);
    wr_le32(out + 8u,  ELDEN_PMIC_PAN_OP_WRITE_REQ);
    wr_le32(out + 12u, cmd);
    wr_le32(out + 16u, arg);
    wr_le32(out + 20u, 0u);
    return ELDEN_PMIC_PAN_WRITE_REQ_BYTES;
}

size_t elden_usbc_pan_encode_enable(uint8_t out[ELDEN_PMIC_PAN_WRITE_REQ_BYTES])
{
    return encode_pan_write_req(ELDEN_PMIC_PAN_CMD_EN, 0u, out);
}

size_t elden_usbc_pan_encode_ack(uint8_t port_idx, uint8_t out[ELDEN_PMIC_PAN_WRITE_REQ_BYTES])
{
    if (port_idx >= ELDEN_PMIC_PAN_MAX_PORTS) return 0u;
    return encode_pan_write_req(ELDEN_PMIC_PAN_CMD_ACK, (uint32_t)port_idx, out);
}

void elden_usbc_pan_tx_init(EldenUsbcPanTxState *st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

void elden_usbc_pan_tx_link(EldenUsbcPanTxState *st, bool up, bool consumer_active)
{
    if (!st) return;
    st->link_up        = up;
    st->pan_enabled    = false;
    st->need_enable    = (up && consumer_active);
    st->tx_pending     = false;
    st->ack_port_mask  = 0u;
    st->inflight_cmd   = 0u;
    st->inflight_port  = 0u;
}

void elden_usbc_pan_tx_timeout(EldenUsbcPanTxState *st)
{
    if (!st || !st->tx_pending) return;
    st->tx_pending = false;
    st->inflight_cmd = 0u;
    ++st->timeouts;
}

size_t elden_usbc_pan_tx_next(EldenUsbcPanTxState *st, uint8_t out[ELDEN_PMIC_PAN_WRITE_REQ_BYTES])
{
    if (!st || !out || !st->link_up || st->tx_pending) {
        return 0u;
    }

    /* Priority 1: Mandatory ALTMODE_PAN_ACK for any port that sent USBC_NOTIFY_IND. */
    for (uint8_t p = 0u; p < ELDEN_PMIC_PAN_MAX_PORTS; ++p) {
        if (st->ack_port_mask & (uint8_t)(1u << p)) {
            st->ack_port_mask &= (uint8_t)~(1u << p);
            st->tx_pending    = true;
            st->inflight_cmd  = ELDEN_PMIC_PAN_CMD_ACK;
            st->inflight_port = p;
            ++st->acks_sent;
            return elden_usbc_pan_encode_ack(p, out);
        }
    }

    /* Priority 2: Link-up ALTMODE_PAN_EN registration. */
    if (st->need_enable) {
        st->need_enable   = false;
        st->tx_pending    = true;
        st->inflight_cmd  = ELDEN_PMIC_PAN_CMD_EN;
        st->inflight_port = 0u;
        ++st->enables_sent;
        return elden_usbc_pan_encode_enable(out);
    }

    return 0u;
}

void elden_usbc_pan_tx_unsent(EldenUsbcPanTxState *st)
{
    if (!st || !st->tx_pending) return;
    if (st->inflight_cmd == ELDEN_PMIC_PAN_CMD_ACK && st->inflight_port < ELDEN_PMIC_PAN_MAX_PORTS) {
        st->ack_port_mask |= (uint8_t)(1u << st->inflight_port);
        if (st->acks_sent > 0u) --st->acks_sent;
    } else if (st->inflight_cmd == ELDEN_PMIC_PAN_CMD_EN) {
        st->need_enable = true;
        if (st->enables_sent > 0u) --st->enables_sent;
    }
    st->tx_pending   = false;
    st->inflight_cmd = 0u;
}

enum EldenGlinkRoute elden_usbc_glink_dispatch(EldenUsbcPanTxState *tx_state,
                                               const EldenUsbcGlinkDispatchOps *ops,
                                               const uint8_t *msg, size_t len,
                                               EldenUsbcPanEvent *out_ev)
{
    const enum EldenGlinkRoute route = elden_usbc_glink_classify(msg, len);
    if (route == EldenGlinkRouteInvalid || route == EldenGlinkRouteIgnored) {
        return route;
    }

    if (route == EldenGlinkRouteBattmgr) {
        if (ops && ops->on_battmgr) (void)ops->on_battmgr(ops->ctx, msg, len);
        return route;
    }

    if (route == EldenGlinkRouteUcsi) {
        if (ops && ops->on_ucsi) (void)ops->on_ucsi(ops->ctx, msg, len);
        return route;
    }

    if (route == EldenGlinkRoutePanAck) {
        if (tx_state && tx_state->tx_pending) {
            if (tx_state->inflight_cmd == ELDEN_PMIC_PAN_CMD_EN) {
                tx_state->pan_enabled = true;
            }
            tx_state->tx_pending   = false;
            tx_state->inflight_cmd = 0u;
            ++tx_state->acks_received;
        }
        return route;
    }

    /* route == EldenGlinkRoutePanNotify: decode & dispatch to BOTH USB-Host and DP! */
    EldenUsbcPanEvent ev;
    if (elden_usbc_pan_decode_notify(msg, len, &ev) != 0) {
        return EldenGlinkRouteInvalid;
    }
    if (out_ev) *out_ev = ev;

    if (tx_state) {
        tx_state->ack_port_mask |= (uint8_t)(1u << ev.port_idx);
        ++tx_state->notifies_dispatched;
    }

    if (ops && ops->on_pan_usb_host) {
        (void)ops->on_pan_usb_host(ops->ctx, &ev, msg, len);
    }
    if (ops && ops->on_pan_dp) {
        (void)ops->on_pan_dp(ops->ctx, &ev, msg, len);
    }
    return route;
}

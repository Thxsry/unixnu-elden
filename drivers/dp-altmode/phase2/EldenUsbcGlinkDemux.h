/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) PMIC GLINK "PMIC_RTR_ADSP_APPS" Demux & USBC_PAN Wire Codec.
 *
 * Verified directly against Linux SM8750 sources:
 *   - include/linux/soc/qcom/pmic_glink.h:
 *       PMIC_GLINK_OWNER_BATTMGR  = 32778 (0x800a) -> EldenBattery24B156 fuel-gauge / charger
 *       PMIC_GLINK_OWNER_USBC     = 32779 (0x800b) -> UCSI (0x11 READ, 0x12 WRITE, 0x13 NOTIFY)
 *       PMIC_GLINK_OWNER_USBC_PAN = 32780 (0x800c) -> Alt-Mode / Port-Attach Notification (SM8750)
 *   - drivers/soc/qcom/pmic_glink_altmode.c:
 *       USBC_CMD_WRITE_REQ = 0x15 (24 B struct usbc_write_req)
 *       USBC_NOTIFY_IND    = 0x16 (32 B struct usbc_notify; opcode = (svid << 16) | 0x16)
 *       ALTMODE_PAN_EN     = 0x10 (enable PAN notifications on link-up)
 *       ALTMODE_PAN_ACK    = 0x11 (mandatory ACK with arg = port_idx after USBC_NOTIFY_IND)
 *
 * Pure freestanding C11 (-mgeneral-regs-only):
 *   - Zero heap allocations, zero mutable globals (__DATA_rw == 0 B)
 */
#ifndef ELDEN_USBC_GLINK_DEMUX_H
#define ELDEN_USBC_GLINK_DEMUX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- Verified SM8750 PMIC GLINK Owners, Types & Opcodes ---------------- */
#define ELDEN_PMIC_OWNER_BATTMGR        32778u /* 0x800a */
#define ELDEN_PMIC_OWNER_USBC           32779u /* 0x800b */
#define ELDEN_PMIC_OWNER_USBC_PAN       32780u /* 0x800c */

#define ELDEN_PMIC_TYPE_REQ_RESP        1u
#define ELDEN_PMIC_TYPE_NOTIFY          2u

/* UCSI (owner 32779) opcodes */
#define ELDEN_PMIC_USBC_OP_READ         0x11u
#define ELDEN_PMIC_USBC_OP_WRITE        0x12u
#define ELDEN_PMIC_USBC_OP_NOTIFY       0x13u

/* USBC_PAN (owner 32780) opcodes & commands (pmic_glink_altmode.c) */
#define ELDEN_PMIC_PAN_OP_WRITE_REQ     0x15u
#define ELDEN_PMIC_PAN_OP_NOTIFY_IND    0x16u
#define ELDEN_PMIC_PAN_CMD_EN           0x10u /* ALTMODE_PAN_EN */
#define ELDEN_PMIC_PAN_CMD_ACK          0x11u /* ALTMODE_PAN_ACK */

#define ELDEN_PMIC_PAN_WRITE_REQ_BYTES  24u   /* sizeof(struct usbc_write_req) */
#define ELDEN_PMIC_PAN_NOTIFY_BYTES     32u   /* sizeof(struct usbc_notify) */
#define ELDEN_PMIC_PAN_MAX_PORTS        2u    /* TB322FC: 0=Long-Edge C1, 1=Short-Edge C2 */

/* Standard USB-C Alt-Mode SVIDs */
#define ELDEN_TYPEC_SVID_DP             0xff01u

/* SM8750 USBC_PAN wire orientation values (pmic_glink_altmode.c:429) */
#define ELDEN_PAN_WIRE_ORIENT_NORMAL    0u    /* CC1 */
#define ELDEN_PAN_WIRE_ORIENT_REVERSE   1u    /* CC2 (flipped) */

/* SM8750 USBC_PAN mux_ctrl values (pmic_glink_altmode.c:55-61) */
enum EldenPanMuxCtrl {
    EldenPanMuxNoConn    = 0,
    EldenPanMuxUsb3Only  = 1,
    EldenPanMuxDp4Lane   = 2,
    EldenPanMuxUsb3Dp    = 3,
    EldenPanMuxTunneling = 4,
};

/* Normalized orientation for downstream USB-Host & DP consumers */
enum EldenPanOrientation {
    EldenPanOrientNone    = 0,
    EldenPanOrientNormal  = 1, /* CC1 */
    EldenPanOrientFlipped = 2, /* CC2 */
};

/* DP pin assignment values encoded in extended_data[0] bits [5:0] (pmic_glink_altmode.c:356) */
enum EldenPanDpPinAssign {
    EldenPanDpPinHpdOut = 0,
    EldenPanDpPinA      = 1,
    EldenPanDpPinB      = 2,
    EldenPanDpPinC      = 3, /* 4-lane DP */
    EldenPanDpPinD      = 4, /* 2-lane DP + USB3 SS */
    EldenPanDpPinE      = 5, /* 4-lane DP (legacy) */
    EldenPanDpPinF      = 6, /* 2-lane DP + USB3 SS (legacy) */
};

enum EldenGlinkRoute {
    EldenGlinkRouteInvalid   = -1,
    EldenGlinkRouteIgnored   = 0,
    EldenGlinkRouteBattmgr   = 1, /* owner 32778 -> EldenBattery24B156 */
    EldenGlinkRouteUcsi      = 2, /* owner 32779 -> USB-Host UCSI */
    EldenGlinkRoutePanAck    = 3, /* owner 32780 op 0x15 -> PAN write ACK */
    EldenGlinkRoutePanNotify = 4, /* owner 32780 op 0x16 -> USBC_PAN notify -> BOTH USB-Host & DP */
};

typedef struct EldenUsbcPanEvent {
    uint8_t                  port_idx;       /* 0 = Long-Edge C1, 1 = Short-Edge C2 */
    enum EldenPanOrientation orientation;    /* None / Normal (CC1) / Flipped (CC2) */
    enum EldenPanMuxCtrl     mux_ctrl;       /* NoConn / Usb3Only / Dp4Lane / Usb3Dp / Tunneling */
    uint8_t                  raw_orientation;
    uint8_t                  raw_mux_ctrl;
    uint16_t                 vid;
    uint16_t                 svid;           /* 0xff01 for DisplayPort */
    bool                     is_dp;          /* svid == 0xff01 || mux_ctrl == Dp4Lane || Usb3Dp */
    bool                     usb_connected;  /* mux_ctrl == Usb3Only || Usb3Dp || Tunneling */
    bool                     dp_connected;   /* is_dp && mux_ctrl != NoConn && pin != 0 */
    uint8_t                  dp_pin_assign;  /* EldenPanDpPinAssign (0..6) */
    uint8_t                  dp_lanes;       /* 0, 2, or 4 */
    bool                     dp_hpd_state;   /* extended_data[0] bit 6 */
    bool                     dp_hpd_irq;     /* extended_data[0] bit 7 */
} EldenUsbcPanEvent;

typedef struct EldenUsbcGlinkDispatchOps {
    void *ctx;
    int  (*on_battmgr)(void *ctx, const uint8_t *msg, size_t len);
    int  (*on_ucsi)(void *ctx, const uint8_t *msg, size_t len);
    int  (*on_pan_usb_host)(void *ctx, const EldenUsbcPanEvent *ev, const uint8_t *raw, size_t len);
    int  (*on_pan_dp)(void *ctx, const EldenUsbcPanEvent *ev, const uint8_t *raw, size_t len);
} EldenUsbcGlinkDispatchOps;

/* Stateful PAN TX serializer (100% caller-owned, zero globals). */
typedef struct EldenUsbcPanTxState {
    bool     link_up;
    bool     pan_enabled;
    bool     need_enable;
    bool     tx_pending;
    uint8_t  ack_port_mask;    /* bit i = pending ALTMODE_PAN_ACK for port i */
    uint8_t  inflight_cmd;     /* ELDEN_PMIC_PAN_CMD_EN or ELDEN_PMIC_PAN_CMD_ACK */
    uint8_t  inflight_port;
    uint32_t enables_sent;
    uint32_t acks_sent;
    uint32_t acks_received;
    uint32_t notifies_dispatched;
    uint32_t timeouts;
} EldenUsbcPanTxState;

/* Classify incoming PMIC GLINK message owner/opcode without mutating state. */
enum EldenGlinkRoute elden_usbc_glink_classify(const uint8_t *msg, size_t len);

/* Decode a 32-byte SM8750 USBC_PAN USBC_NOTIFY_IND (owner=32780, op&0xff==0x16) frame.
 * Returns 0 on success, negative POSIX error on malformed frame. */
int elden_usbc_pan_decode_notify(const uint8_t *msg, size_t len, EldenUsbcPanEvent *out);

/* Encode 24-byte ALTMODE_PAN_EN (cmd=0x10, arg=0) or ALTMODE_PAN_ACK (cmd=0x11, arg=port_idx).
 * Returns ELDEN_PMIC_PAN_WRITE_REQ_BYTES (24) on success, or 0 on invalid arguments. */
size_t elden_usbc_pan_encode_enable(uint8_t out[ELDEN_PMIC_PAN_WRITE_REQ_BYTES]);
size_t elden_usbc_pan_encode_ack(uint8_t port_idx, uint8_t out[ELDEN_PMIC_PAN_WRITE_REQ_BYTES]);

/* Stateful PAN TX helper used by EldenBattery24B156 demux & host tests. */
void   elden_usbc_pan_tx_init(EldenUsbcPanTxState *st);
void   elden_usbc_pan_tx_link(EldenUsbcPanTxState *st, bool up, bool consumer_active);
void   elden_usbc_pan_tx_timeout(EldenUsbcPanTxState *st);
size_t elden_usbc_pan_tx_next(EldenUsbcPanTxState *st, uint8_t out[ELDEN_PMIC_PAN_WRITE_REQ_BYTES]);
void   elden_usbc_pan_tx_unsent(EldenUsbcPanTxState *st);

/* Full demux dispatch: routes BATTMGR (32778), USBC (32779), and USBC_PAN (32780) frames.
 * On USBC_NOTIFY_IND (0x16), dispatches to BOTH `on_pan_usb_host` AND `on_pan_dp`, and queues
 * mandatory `ALTMODE_PAN_ACK` in `tx_state` (if non-NULL). */
enum EldenGlinkRoute elden_usbc_glink_dispatch(EldenUsbcPanTxState *tx_state,
                                               const EldenUsbcGlinkDispatchOps *ops,
                                               const uint8_t *msg, size_t len,
                                               EldenUsbcPanEvent *out_ev);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_USBC_GLINK_DEMUX_H */

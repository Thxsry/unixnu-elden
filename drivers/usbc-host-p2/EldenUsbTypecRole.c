/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C Host OTG Phase 2:
 * Pure freestanding C11 PMIC GLINK Type-C / UCSI role & orientation parser,
 * dual-port arbiter, break-before-make GPIO 29 mux + PTN3222DUK coordinator,
 * gadget-coexistence guard, and SM8750 xHCI hi-lo 64-bit MMIO helpers.
 *
 * Zero static mutable globals, zero heap allocations, zero FP/SIMD (-mgeneral-regs-only).
 */
#include "EldenUsbTypecRole.h"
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

static bool ucsi_version_valid(uint16_t ver)
{
    return ver == 0x0100u || ver == 0x0110u || ver == 0x0120u ||
           ver == 0x0200u || ver == 0x0210u || ver == 0x0300u;
}

void elden_usb_typec_init(EldenTypecCoordinator *coord)
{
    if (!coord) return;
    memset(coord, 0, sizeof(*coord));
    coord->active.connector = EldenTypecConnNone;
    coord->active.role = EldenTypecRoleNone;
    coord->active.orientation = EldenTypecOrientUnknown;
    coord->active.gpio29_level = 0u;
    coord->active.needs_ptn3222_tuning = false;
}

enum EldenUsbHostP2Policy elden_usbh_p2_policy_evaluate(unsigned host_mode, bool usb_early_active)
{
    if (host_mode == 0u) return EldenUsbHostP2Inert;
    if (host_mode == 1u) return EldenUsbHostP2SurveyOnly;
    if (host_mode == 2u) return EldenUsbHostP2PublishXhciOverride;
    return usb_early_active ? EldenUsbHostP2RefusedGadgetActive : EldenUsbHostP2PublishXhci;
}

enum EldenTypecRole elden_usb_typec_port_role(const EldenTypecPortState *port)
{
    if (!port || !port->status_valid || !port->connected || !port->usb_data) {
        return EldenTypecRoleNone;
    }
    switch (port->partner) {
    case EldenTypecPartnerDfp:
        return EldenTypecRoleDevice;
    case EldenTypecPartnerUfp:
    case EldenTypecPartnerCableUfp:
        return EldenTypecRoleHost;
    default:
        return EldenTypecRoleNone;
    }
}

uint8_t elden_usb_typec_gpio29_for_connector(enum EldenTypecConnector conn)
{
    /* Verified TB322FC TLMM GPIO 29 mapping: 0 = Long-Edge C1, 1 = Short-Edge C2. */
    return (conn == EldenTypecConnShortEdge) ? 1u : 0u;
}

int elden_usb_typec_parse_ucsi_status(uint16_t ucsi_version, const uint8_t *msg_in, size_t msg_len,
                                      EldenTypecPortState *out_port)
{
    if (!msg_in || !out_port || msg_len < 9u) {
        return ELDEN_USBH_ERR_INVAL;
    }

    const enum EldenTypecOrientation prev_orient = out_port->orientation;
    memset(out_port, 0, sizeof(*out_port));

    const uint32_t flags = rd_le32(msg_in);
    const uint32_t rdo   = rd_le32(msg_in + 4u);

    out_port->raw_flags    = flags;
    out_port->raw_rdo      = rdo;
    out_port->bc_status    = (uint8_t)(msg_in[8] & 3u);
    out_port->power_mode   = (uint8_t)((flags >> 16) & 7u);
    out_port->connected    = ((flags >> 19) & 1u) != 0u;
    out_port->power_source = ((flags >> 20) & 1u) != 0u;
    out_port->usb_data     = ((flags >> 21) & 1u) != 0u;

    const uint8_t partner_raw = (uint8_t)((flags >> 29) & 7u);
    out_port->partner = (partner_raw <= (uint8_t)EldenTypecPartnerAudio)
                            ? (enum EldenTypecPartner)partner_raw
                            : EldenTypecPartnerNone;

    if (!out_port->connected) {
        out_port->orientation = EldenTypecOrientUnknown;
    } else if (ucsi_version >= 0x0200u && msg_len >= 11u) {
        /* UCSI 2.0+ GET_CONNECTOR_STATUS byte 10: bit 6 = Orientation (0=CC1 normal, 1=CC2 flipped),
         * bit 7 = Sink Path Status. */
        out_port->orientation = ((msg_in[10] >> 6) & 1u)
                                    ? EldenTypecOrientFlipped
                                    : EldenTypecOrientNormal;
        out_port->sink_path_known   = true;
        out_port->sink_path_enabled = ((msg_in[10] >> 7) & 1u) != 0u;
    } else {
        /* UCSI v1.x does not report CC orientation in GET_CONNECTOR_STATUS; preserve
         * any orientation already reported by PMIC GLINK AltMode notification while connected. */
        out_port->orientation = prev_orient;
    }

    out_port->status_valid = true;
    return ELDEN_USBH_OK;
}

enum EldenTypecParseKind elden_usb_typec_parse_glink_message(EldenTypecCoordinator *coord,
                                                             const uint8_t *msg, size_t bytes,
                                                             uint8_t queried_connector)
{
    if (!coord || !msg || bytes < 12u) {
        return EldenTypecParseError;
    }

    const uint32_t owner  = rd_le32(msg + 0u);
    const uint32_t type   = rd_le32(msg + 4u);
    const uint32_t opcode = rd_le32(msg + 8u);

    /* ---- 1. Qualcomm PMIC GLINK UCSI (owner 32779) ---- */
    if (owner == ELDEN_GLINK_OWNER_UCSI) {
        if (opcode == ELDEN_GLINK_UCSI_OP_NOTIFY) {
            if (type != ELDEN_GLINK_TYPE_NOTIFY || bytes != ELDEN_UCSI_NOTIFY_PKT_BYTES) {
                ++coord->ignored_messages;
                return EldenTypecParseIgnored;
            }
            if (rd_le32(msg + 16u) != 0u || rd_le32(msg + 20u) != 0u) {
                ++coord->ignored_messages;
                return EldenTypecParseIgnored;
            }
            const uint32_t cci = rd_le32(msg + 12u);
            const uint8_t conn1 = (uint8_t)((cci >> ELDEN_UCSI_CCI_CONNECTOR_SHIFT) & ELDEN_UCSI_CCI_CONNECTOR_MASK);
            if (!(cci & ELDEN_UCSI_CCI_BUSY) && conn1 >= 1u && conn1 <= ELDEN_TYPEC_MAX_PORTS) {
                coord->pending_notify_connector = conn1;
            }
            ++coord->ucsi_messages_parsed;
            return EldenTypecParseUcsiNotify;
        }

        if (opcode == ELDEN_GLINK_UCSI_OP_READ) {
            if (type != ELDEN_GLINK_TYPE_REQ_RESP ||
                (bytes != ELDEN_UCSI_V1_PKT_BYTES && bytes != ELDEN_UCSI_V2_PKT_BYTES)) {
                ++coord->ignored_messages;
                return EldenTypecParseIgnored;
            }
            const uint32_t buf_bytes = (uint32_t)(bytes - 16u);
            const uint32_t ret_code  = rd_le32(msg + 12u + buf_bytes);
            const uint8_t *buf       = msg + 12u;
            const uint16_t version   = rd_le16(buf);
            const uint32_t cci       = rd_le32(buf + 4u);

            if (ret_code != 0u || !ucsi_version_valid(version) ||
                buf_bytes != (version < 0x0200u ? ELDEN_UCSI_V1_BUF_BYTES : ELDEN_UCSI_V2_BUF_BYTES)) {
                return EldenTypecParseError;
            }
            coord->ucsi_version = version;

            if (cci & ELDEN_UCSI_CCI_BUSY) {
                ++coord->ucsi_messages_parsed;
                return EldenTypecParseIgnored;
            }
            if (cci & (ELDEN_UCSI_CCI_ERROR | ELDEN_UCSI_CCI_UNSUPPORTED)) {
                return EldenTypecParseError;
            }
            if (!(cci & ELDEN_UCSI_CCI_CMD_COMPLETE)) {
                ++coord->ignored_messages;
                return EldenTypecParseIgnored;
            }
            if (queried_connector >= ELDEN_TYPEC_MAX_PORTS) {
                return EldenTypecParseError;
            }

            const uint32_t data_len = (cci >> ELDEN_UCSI_CCI_LENGTH_SHIFT) & ELDEN_UCSI_CCI_LENGTH_MASK;
            const uint32_t max_in   = (version < 0x0200u) ? 16u : 256u;
            if (data_len < 9u || data_len > max_in || 16u + data_len > buf_bytes) {
                return EldenTypecParseError;
            }

            const int rc = elden_usb_typec_parse_ucsi_status(
                version, buf + 16u, data_len, &coord->ports[queried_connector]);
            if (rc != ELDEN_USBH_OK) {
                return EldenTypecParseError;
            }
            if (coord->pending_notify_connector == (uint8_t)(queried_connector + 1u)) {
                coord->pending_notify_connector = 0u;
            }
            ++coord->ucsi_messages_parsed;
            return EldenTypecParseUcsiStatus;
        }

        ++coord->ignored_messages;
        return EldenTypecParseIgnored;
    }

    /* ---- 2. Qualcomm PMIC GLINK USBC_PAN Notify (owner 32780, USBC_NOTIFY_IND = 0x16) ----
     * Verified wire layout (drivers/soc/qcom/pmic_glink_altmode.c struct usbc_notify, 32 B):
     *   [0..11]  pmic_glink_hdr { owner=32780, type=2 (NOTIFY), opcode=(svid<<16)|0x16 }
     *   [12]     u8 port_idx (0 = Long-Edge C1, 1 = Short-Edge C2)
     *   [13]     u8 orientation (0 = NORMAL/CC1, 1 = REVERSE/CC2, >=2 = NONE)
     *   [14]     u8 mux_ctrl (0=NO_CONN, 1=USB3_ONLY, 2=DP4LN, 3=USB3_DP, 4=TUNNELING)
     *   [15]     u8 res
     *   [16..17] le16 vid
     *   [18..19] le16 svid
     *   [20..27] extended_data (for DP svid 0xff01: byte 20 bits[5:0]=pin, bit6=hpd, bit7=irq)
     *   [28..31] u32 reserved
     */
    if (owner == ELDEN_GLINK_OWNER_USBC_PAN &&
        type == ELDEN_GLINK_TYPE_NOTIFY &&
        (opcode & 0xffu) == ELDEN_GLINK_PAN_OP_NOTIFY_IND) {
        if (bytes < ELDEN_GLINK_ALTMODE_PKT_BYTES) {
            return EldenTypecParseError;
        }
        const uint8_t port_idx   = msg[12];
        const uint8_t raw_orient = msg[13];
        const uint8_t mux_ctrl   = msg[14];
        if (port_idx >= ELDEN_TYPEC_MAX_PORTS) {
            return EldenTypecParseError;
        }

        EldenTypecPortState *p = &coord->ports[port_idx];
        if (mux_ctrl == 0u || raw_orient >= 2u) {
            /* NO_CONN or disconnected orientation */
            p->orientation = EldenTypecOrientUnknown;
            if (mux_ctrl == 0u) {
                p->connected    = false;
                p->usb_data     = false;
                p->partner      = EldenTypecPartnerNone;
                p->status_valid = true;
            }
        } else {
            p->orientation = (raw_orient == 0u) ? EldenTypecOrientNormal : EldenTypecOrientFlipped;
            /* mux_ctrl 1 (USB3_ONLY), 3 (USB3_DP), 4 (TUNNELING) carry USB data;
             * mux_ctrl 2 (DP4LN) keeps USB2 HS available only if UCSI reports a USB partner. */
            if (mux_ctrl == 1u || mux_ctrl == 3u || mux_ctrl == 4u) {
                p->connected = true;
                p->usb_data  = true;
                if (p->partner == EldenTypecPartnerNone) {
                    /* Preserve existing UCSI DFP/UFP role if already known; default to UFP
                     * only when no UCSI status has been received yet. */
                    p->partner      = EldenTypecPartnerUfp;
                    p->power_source = true;
                }
                p->status_valid = true;
            }
        }
        ++coord->altmode_events_parsed;
        return EldenTypecParseAltmodeEvt;
    }

    ++coord->ignored_messages;
    return EldenTypecParseIgnored;
}

int elden_usb_typec_set_port_event(EldenTypecCoordinator *coord, enum EldenTypecConnector conn,
                                   bool connected, bool usb_data, bool power_source,
                                   enum EldenTypecPartner partner, enum EldenTypecOrientation orient)
{
    if (!coord || (conn != EldenTypecConnLongEdge && conn != EldenTypecConnShortEdge)) {
        return ELDEN_USBH_ERR_INVAL;
    }
    EldenTypecPortState *p = &coord->ports[(unsigned)conn];
    memset(p, 0, sizeof(*p));
    p->status_valid = true;
    p->connected    = connected;
    p->usb_data     = connected && usb_data;
    p->power_source = connected && power_source;
    p->partner      = connected ? partner : EldenTypecPartnerNone;
    p->orientation  = connected ? orient : EldenTypecOrientUnknown;
    return ELDEN_USBH_OK;
}

EldenTypecDecision elden_usb_typec_arbitrate(const EldenTypecCoordinator *coord)
{
    EldenTypecDecision out;
    out.connector            = EldenTypecConnNone;
    out.role                 = EldenTypecRoleNone;
    out.orientation          = EldenTypecOrientUnknown;
    out.gpio29_level         = 0u;
    out.needs_ptn3222_tuning = false;

    if (!coord) return out;

    /* Long-Edge (connector@0 / C1) has strict priority over Short-Edge (connector@1 / C2)
     * because both Type-C ports share the single SM8750 DWC3 core via TLMM GPIO 29. */
    const enum EldenTypecRole r0 = elden_usb_typec_port_role(&coord->ports[EldenTypecConnLongEdge]);
    if (r0 != EldenTypecRoleNone) {
        out.connector            = EldenTypecConnLongEdge;
        out.role                 = r0;
        out.orientation          = coord->ports[EldenTypecConnLongEdge].orientation;
        out.gpio29_level         = 0u;
        out.needs_ptn3222_tuning = true;
        return out;
    }

    const enum EldenTypecRole r1 = elden_usb_typec_port_role(&coord->ports[EldenTypecConnShortEdge]);
    if (r1 != EldenTypecRoleNone) {
        out.connector            = EldenTypecConnShortEdge;
        out.role                 = r1;
        out.orientation          = coord->ports[EldenTypecConnShortEdge].orientation;
        out.gpio29_level         = 1u;
        out.needs_ptn3222_tuning = false;
        return out;
    }

    return out;
}

EldenTypecTransitionPlan elden_usb_typec_plan_transition(const EldenTypecCoordinator *coord,
                                                         EldenTypecDecision target)
{
    EldenTypecTransitionPlan plan;
    memset(&plan, 0, sizeof(plan));
    if (!coord) return plan;

    const EldenTypecDecision cur = coord->active;
    plan.old_role        = cur.role;
    plan.new_role        = target.role;
    plan.old_connector   = cur.connector;
    plan.new_connector   = target.connector;
    plan.new_orientation = target.orientation;
    plan.target_gpio29   = target.gpio29_level;

    const bool role_diff   = (cur.role != target.role);
    const bool conn_diff   = (cur.connector != target.connector);
    const bool orient_diff = (cur.orientation != target.orientation);

    if (!role_diff && !conn_diff && !orient_diff) {
        plan.changed = false;
        return plan;
    }

    plan.changed = true;

    /* Break-before-make invariant: NEVER flip TLMM GPIO 29 or change DWC3 PRTCAPDIR while
     * an active controller role is still running. Tear down first whenever disconnecting,
     * changing role, or switching connectors. */
    if (cur.role != EldenTypecRoleNone && (role_diff || conn_diff)) {
        plan.need_teardown_old = true;
    }

    if (target.role != EldenTypecRoleNone) {
        if (!coord->mux_configured || conn_diff || cur.gpio29_level != target.gpio29_level) {
            plan.need_mux_switch = true;
        }
        if (target.needs_ptn3222_tuning && (plan.need_mux_switch || role_diff || conn_diff)) {
            plan.need_ptn3222_tune = true;
        }
        if (role_diff || conn_diff) {
            plan.need_enter_new = true;
        }
    }

    if (orient_diff && target.orientation != EldenTypecOrientUnknown) {
        plan.need_orientation_sync = true;
    }

    return plan;
}

int elden_usb_typec_apply_transition(EldenTypecCoordinator *coord, EldenUsbHostHw *hw,
                                     const EldenTypecTransitionPlan *plan,
                                     bool apply_ptn_tuning, bool restore_device_on_teardown)
{
    if (!coord || !plan) return ELDEN_USBH_ERR_INVAL;
    if (!plan->changed) return ELDEN_USBH_OK;

    /* Step 1: Break before make — tear down active host controller BEFORE touching GPIO 29. */
    if (plan->need_teardown_old && hw && (hw->host_mode_active || hw->xhci_running)) {
        int rc = elden_usbh_teardown(hw, restore_device_on_teardown);
        if (rc != ELDEN_USBH_OK) {
            return rc;
        }
    }

    /* Step 2: Drive TLMM GPIO 29 2:1 HS port mux (0 = Long-Edge C1, 1 = Short-Edge C2). */
    if (plan->need_mux_switch && hw) {
        const enum EldenUsbPort port =
            (plan->new_connector == EldenTypecConnShortEdge)
                ? EldenUsbPortShortEdge
                : EldenUsbPortLongEdge;
        int rc = elden_usbh_mux_select(hw, port);
        if (rc != ELDEN_USBH_OK) {
            return rc;
        }
        coord->mux_configured = true;
        ++coord->mux_switches;
    } else if (plan->need_mux_switch) {
        coord->mux_configured = true;
        ++coord->mux_switches;
    }

    /* Step 3: Apply NXP PTN3222DUK eUSB2 repeater tuning on Long-Edge C1 when requested. */
    if (plan->need_ptn3222_tune && apply_ptn_tuning && hw) {
        int rc = elden_usbh_i2c5_init(hw);
        if (rc == ELDEN_USBH_OK) {
            rc = elden_usbh_ptn3222_apply_long_edge_tuning(hw);
            (void)elden_usbh_i2c5_release(hw);
        }
        if (rc != ELDEN_USBH_OK) {
            return rc;
        }
        ++coord->ptn_tunes;
    }

    /* Step 4: Commit updated active state. */
    coord->active.connector            = plan->new_connector;
    coord->active.role                 = plan->new_role;
    coord->active.orientation          = plan->new_orientation;
    coord->active.gpio29_level         = plan->target_gpio29;
    coord->active.needs_ptn3222_tuning = (plan->new_connector == EldenTypecConnLongEdge &&
                                          plan->new_role != EldenTypecRoleNone);
    ++coord->role_transitions;
    return ELDEN_USBH_OK;
}

uint64_t elden_xhci_mmio_read64(const EldenXhciMmioOps *ops, uint32_t offset)
{
    if (!ops || !ops->read32) return UINT64_MAX;
    const uint64_t lo = (uint64_t)ops->read32(ops->ctx, offset);
    if (ops->barrier) ops->barrier(ops->ctx);
    const uint64_t hi = (uint64_t)ops->read32(ops->ctx, offset + 4u);
    return lo | (hi << 32);
}

void elden_xhci_mmio_write64_hilo(const EldenXhciMmioOps *ops, uint32_t offset, uint64_t value)
{
    if (!ops || !ops->write32) return;
    /* SM8750 DWC3 write-64-hi-lo-quirk: ALWAYS write high 32-bit word BEFORE low 32-bit word,
     * with full device memory barriers after each 32-bit store. */
    ops->write32(ops->ctx, offset + 4u, (uint32_t)(value >> 32));
    if (ops->barrier) ops->barrier(ops->ctx);
    ops->write32(ops->ctx, offset, (uint32_t)(value & 0xffffffffu));
    if (ops->barrier) ops->barrier(ops->ctx);
}

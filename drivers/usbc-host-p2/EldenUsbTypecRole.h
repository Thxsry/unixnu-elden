/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C Host OTG Phase 2:
 *   - PMIC GLINK Type-C / UCSI role & CC orientation wire parser
 *   - Dual-port (Long-Edge C1 / Short-Edge C2) role arbiter & safe break-before-make
 *     GPIO 29 mux + PTN3222DUK tuning coordinator
 *   - Gadget-coexistence policy guard (elden-usb-host >= 2 required to publish AppleUSBXHCI)
 *   - Testable SM8750 xHCI 64-bit MMIO read + hi-lo 32-bit write order quirk helpers
 *
 * Pure freestanding C11 (-mgeneral-regs-only):
 *   - Zero static mutable globals (__DATA_rw == 0 B)
 *   - Zero heap allocations
 *   - Zero FP/SIMD instructions
 */
#ifndef ELDEN_USB_TYPEC_ROLE_H
#define ELDEN_USB_TYPEC_ROLE_H

#include "EldenUsbHostHw.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- PMIC GLINK Type-C / UCSI Wire Constants ---------------- */
#define ELDEN_TYPEC_MAX_PORTS              2u

/* Verified SM8750 ADSP PMIC GLINK "PMIC_RTR_ADSP_APPS" owners & opcodes (include/linux/soc/qcom/pmic_glink.h) */
#define ELDEN_GLINK_OWNER_BATTMGR          32778u  /* 0x800a: Qualcomm PMIC GLINK Battery Manager */
#define ELDEN_GLINK_OWNER_UCSI             32779u  /* 0x800b: Qualcomm PMIC GLINK UCSI */
#define ELDEN_GLINK_OWNER_USBC_PAN         32780u  /* 0x800c: Qualcomm PMIC GLINK USBC Port-Attach Notify */
#define ELDEN_GLINK_OWNER_ALTMODE          ELDEN_GLINK_OWNER_USBC_PAN
#define ELDEN_GLINK_TYPE_REQ_RESP          1u
#define ELDEN_GLINK_TYPE_NOTIFY            2u

/* UCSI PMIC GLINK opcodes */
#define ELDEN_GLINK_UCSI_OP_READ           0x11u
#define ELDEN_GLINK_UCSI_OP_WRITE          0x12u
#define ELDEN_GLINK_UCSI_OP_NOTIFY         0x13u

/* UCSI buffer sizes (v1.x = 48 B -> 64 B packet; v2.x = 528 B -> 544 B packet) */
#define ELDEN_UCSI_V1_BUF_BYTES            48u
#define ELDEN_UCSI_V2_BUF_BYTES            528u
#define ELDEN_UCSI_V1_PKT_BYTES            64u
#define ELDEN_UCSI_V2_PKT_BYTES            544u
#define ELDEN_UCSI_NOTIFY_PKT_BYTES        24u

/* UCSI CCI bitmasks */
#define ELDEN_UCSI_CCI_CONNECTOR_SHIFT     1u
#define ELDEN_UCSI_CCI_CONNECTOR_MASK      0x7fu
#define ELDEN_UCSI_CCI_LENGTH_SHIFT        8u
#define ELDEN_UCSI_CCI_LENGTH_MASK         0xffu
#define ELDEN_UCSI_CCI_UNSUPPORTED         (1u << 25)
#define ELDEN_UCSI_CCI_RESET_COMPLETE      (1u << 27)
#define ELDEN_UCSI_CCI_BUSY                (1u << 28)
#define ELDEN_UCSI_CCI_ACK_COMPLETE        (1u << 29)
#define ELDEN_UCSI_CCI_ERROR               (1u << 30)
#define ELDEN_UCSI_CCI_CMD_COMPLETE        (1u << 31)

/* USBC_PAN (owner 32780) opcodes & commands (drivers/soc/qcom/pmic_glink_altmode.c) */
#define ELDEN_GLINK_PAN_OP_WRITE_REQ       0x15u
#define ELDEN_GLINK_PAN_OP_NOTIFY_IND      0x16u
#define ELDEN_GLINK_PAN_CMD_EN             0x10u
#define ELDEN_GLINK_PAN_CMD_ACK            0x11u
#define ELDEN_GLINK_ALTMODE_OP_NOTIFY      ELDEN_GLINK_PAN_OP_NOTIFY_IND
#define ELDEN_GLINK_ALTMODE_OP_PAN_ACK     ELDEN_GLINK_PAN_CMD_ACK
#define ELDEN_GLINK_ALTMODE_PKT_BYTES      32u

/* ---------------- Enums ---------------- */

/* Physical Type-C connectors on TB322FC (elden):
 *   0 = connector@0 / C1 / Long-Edge  (landscape side, USB 3.2 Gen2x1 + HS + DP, GPIO 29 = 0)
 *   1 = connector@1 / C2 / Short-Edge (portrait bottom, USB 2.0 HS only, GPIO 29 = 1) */
enum EldenTypecConnector {
    EldenTypecConnLongEdge  = 0,
    EldenTypecConnShortEdge = 1,
    EldenTypecConnNone      = 0xff,
};

enum EldenTypecRole {
    EldenTypecRoleNone   = 0,
    EldenTypecRoleDevice = 1, /* Partner is DFP (host PC attached -> tablet is device) */
    EldenTypecRoleHost   = 2, /* Partner is UFP / Cable+UFP (peripheral attached -> tablet is host) */
};

enum EldenTypecPartner {
    EldenTypecPartnerNone       = 0,
    EldenTypecPartnerDfp        = 1,
    EldenTypecPartnerUfp        = 2,
    EldenTypecPartnerCableNoUfp = 3,
    EldenTypecPartnerCableUfp   = 4,
    EldenTypecPartnerDebug      = 5,
    EldenTypecPartnerAudio      = 6,
};

enum EldenTypecOrientation {
    EldenTypecOrientUnknown = 0,
    EldenTypecOrientNormal  = 1, /* CC1 active */
    EldenTypecOrientFlipped = 2, /* CC2 active */
};

enum EldenTypecParseKind {
    EldenTypecParseIgnored     = 0,
    EldenTypecParseUcsiNotify  = 1, /* Async connector-change notify (op 0x13) */
    EldenTypecParseUcsiStatus  = 2, /* Parsed GET_CONNECTOR_STATUS reply (op 0x11) */
    EldenTypecParseAltmodeEvt  = 3, /* Parsed PMIC GLINK AltMode orientation/plug notify */
    EldenTypecParseError       = -1,
};

/* Phase 2 gadget-coexistence guard decision (pure function, host-testable).
 *   mode == 0 -> Inert (100% no-op, zero allocs/MMIO/threads)
 *   mode == 1 -> SurveyOnly (Phase 1 read-only survey; NEVER publishes AppleUSBXHCI)
 *   mode == 2 -> PublishXhciOverride (explicit override: releases ELDEN-XNU console if active, publishes AppleUSBXHCI)
 *   mode >= 3 -> PublishXhci if !usb_early_active, else RefusedGadgetActive */
enum EldenUsbHostP2Policy {
    EldenUsbHostP2Inert               = 0,
    EldenUsbHostP2SurveyOnly          = 1,
    EldenUsbHostP2RefusedGadgetActive = 2,
    EldenUsbHostP2PublishXhciOverride = 3,
    EldenUsbHostP2PublishXhci         = 4,
};

/* ---------------- State Structures ---------------- */

typedef struct {
    bool status_valid;
    bool connected;
    bool power_source;
    bool usb_data;
    bool sink_path_known;
    bool sink_path_enabled;
    uint8_t power_mode;
    uint8_t bc_status;
    enum EldenTypecPartner partner;
    enum EldenTypecOrientation orientation;
    uint32_t raw_flags;
    uint32_t raw_rdo;
} EldenTypecPortState;

typedef struct {
    enum EldenTypecConnector connector; /* LongEdge (0), ShortEdge (1), or None (0xff) */
    enum EldenTypecRole role;
    enum EldenTypecOrientation orientation;
    uint8_t gpio29_level;               /* 0 = Long-Edge C1, 1 = Short-Edge C2 */
    bool needs_ptn3222_tuning;          /* true when Long-Edge C1 is active */
} EldenTypecDecision;

/* Break-before-make transition plan produced by elden_usb_typec_plan_transition(). */
typedef struct {
    bool changed;
    bool need_teardown_old;     /* MUST halt active xHCI / leave old role BEFORE touching GPIO 29 */
    bool need_mux_switch;       /* Drive TLMM GPIO 29 to target_gpio29 */
    bool need_ptn3222_tune;     /* Apply Long-Edge C1 PTN3222DUK tuning via I2C5 0x4f */
    bool need_orientation_sync; /* Record / apply CC orientation update */
    bool need_enter_new;        /* Bring up new role (Host or Device) after mux settles */
    enum EldenTypecRole old_role;
    enum EldenTypecRole new_role;
    enum EldenTypecConnector old_connector;
    enum EldenTypecConnector new_connector;
    enum EldenTypecOrientation new_orientation;
    uint8_t target_gpio29;
} EldenTypecTransitionPlan;

typedef struct {
    EldenTypecPortState ports[ELDEN_TYPEC_MAX_PORTS];
    EldenTypecDecision active;
    bool mux_configured;
    uint16_t ucsi_version;
    uint8_t pending_notify_connector; /* 0 = none, 1 = C1, 2 = C2 */
    uint32_t ucsi_messages_parsed;
    uint32_t altmode_events_parsed;
    uint32_t role_transitions;
    uint32_t mux_switches;
    uint32_t ptn_tunes;
    uint32_t ignored_messages;
} EldenTypecCoordinator;

/* Testable 32-bit MMIO hooks for xHCI 64-bit read/hi-lo-write helpers. */
typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void (*write32)(void *ctx, uint32_t offset, uint32_t val);
    void (*barrier)(void *ctx);
} EldenXhciMmioOps;

/* ---------------- Public API ---------------- */

/* Initialize coordinator state (pure in-memory, zero MMIO). */
void elden_usb_typec_init(EldenTypecCoordinator *coord);

/* Phase 2 gadget-coexistence guard evaluator (pure function). */
enum EldenUsbHostP2Policy elden_usbh_p2_policy_evaluate(unsigned host_mode, bool usb_early_active);

/* Derive USB role for a single Type-C port state (pure function). */
enum EldenTypecRole elden_usb_typec_port_role(const EldenTypecPortState *port);

/* Map connector index (0 = Long-Edge C1, 1 = Short-Edge C2) to TLMM GPIO 29 level (0 or 1). */
uint8_t elden_usb_typec_gpio29_for_connector(enum EldenTypecConnector conn);

/* Decode a raw UCSI GET_CONNECTOR_STATUS payload (data bytes from UCSI MESSAGE_IN) into port state.
 * ucsi_version >= 0x200 and length >= 11 decodes UCSI v2.0 CC orientation & sink-path bits. */
int elden_usb_typec_parse_ucsi_status(uint16_t ucsi_version, const uint8_t *msg_in, size_t msg_len,
                                      EldenTypecPortState *out_port);

/* Parse an incoming PMIC GLINK wire message (UCSI owner 32779 or AltMode owner 32778).
 * For UCSI READ replies (op 0x11), `queried_connector` identifies which connector (0=C1, 1=C2)
 * was queried by the outstanding GET_CONNECTOR_STATUS command.
 * Updates `coord->ports[]` (or `pending_notify_connector` on async UCSI notify). */
enum EldenTypecParseKind elden_usb_typec_parse_glink_message(EldenTypecCoordinator *coord,
                                                             const uint8_t *msg, size_t bytes,
                                                             uint8_t queried_connector);

/* Direct structured port event update (for host tests, manual override, or external UCSI client). */
int elden_usb_typec_set_port_event(EldenTypecCoordinator *coord, enum EldenTypecConnector conn,
                                   bool connected, bool usb_data, bool power_source,
                                   enum EldenTypecPartner partner, enum EldenTypecOrientation orient);

/* Arbitrate active role & connector across C1 (Long-Edge, priority) and C2 (Short-Edge, fallback). */
EldenTypecDecision elden_usb_typec_arbitrate(const EldenTypecCoordinator *coord);

/* Compute safe break-before-make transition plan from current `coord->active` to `target`. */
EldenTypecTransitionPlan elden_usb_typec_plan_transition(const EldenTypecCoordinator *coord,
                                                         EldenTypecDecision target);

/* Execute the hardware side of a transition plan using Phase 1 EldenUsbHostHw:
 *   1. If need_teardown_old && hw->host_mode_active -> elden_usbh_teardown(hw, restore_device_role)
 *   2. If need_mux_switch -> elden_usbh_mux_select(hw, target_port)
 *   3. If need_ptn3222_tune -> acquire I2C5, elden_usbh_ptn3222_apply_long_edge_tuning(hw), release I2C5
 *   4. Commit `coord->active = target` and increment transition counters.
 * Returns ELDEN_USBH_OK or negative ELDEN_USBH_ERR_* on failure (never flips mux while host active). */
int elden_usb_typec_apply_transition(EldenTypecCoordinator *coord, EldenUsbHostHw *hw,
                                     const EldenTypecTransitionPlan *plan,
                                     bool apply_ptn_tuning, bool restore_device_on_teardown);

/* SM8750 DWC3 xHCI 64-bit MMIO helpers (shared logic with AppleUSBXHCI slots 315 & 317):
 *   - Read:  two 32-bit reads (lo @ off, then hi @ off + 4) with barrier between
 *   - Write: hi-lo quirk (hi @ off + 4, barrier, lo @ off, barrier) */
uint64_t elden_xhci_mmio_read64(const EldenXhciMmioOps *ops, uint32_t offset);
void elden_xhci_mmio_write64_hilo(const EldenXhciMmioOps *ops, uint32_t offset, uint64_t value);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_USB_TYPEC_ROLE_H */

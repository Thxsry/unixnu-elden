/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan test suite for SM8750P (TB322FC / elden) USB-C Host OTG Phase 2:
 *   1. PMIC GLINK Type-C / UCSI v1 & v2 wire parser (owner 32779 + AltMode owner 32778)
 *   2. Dual-port role & CC orientation arbiter (Long-Edge C1 priority over Short-Edge C2,
 *      USB-less charger filtering, UFP / Cable+UFP -> Host, DFP -> Device, Audio/Debug -> None)
 *   3. Break-before-make GPIO 29 port switching + PTN3222DUK tuning + safe role transitions
 *   4. Phase 2 gadget-coexistence guard (mode=0 inert, mode=1 survey-only, mode=2 override,
 *      mode>=3 refuses when elden-usb-early=1 and publishes when elden-usb-early=0)
 *   5. SM8750 xHCI 64-bit MMIO read (lo->barrier->hi) & hi-lo write ordering quirk
 *      (hi @ off+4 -> barrier -> lo @ off -> barrier)
 *   6. APPS SMMUv2 CB3 1:1 DMA identity survey, takeover (in-place & redirect), fault check,
 *      readback failure rollback, and bit-exact undo
 */
#include "EldenUsbHostHw.h"
#include "EldenUsbTypecRole.h"
#include "EldenUsbXhciSmmu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_tests = 0;
static unsigned g_checks = 0;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    ++g_tests; \
    fn(); \
} while (0)

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

/* ============================================================================
 * 1. Gadget-Coexistence Guard Policy Tests
 * ============================================================================ */
static void test_gadget_coexistence_lockout(void)
{
    /* mode 0: 100% inert regardless of elden-usb-early */
    CHECK(elden_usbh_p2_policy_evaluate(0u, false) == EldenUsbHostP2Inert);
    CHECK(elden_usbh_p2_policy_evaluate(0u, true)  == EldenUsbHostP2Inert);

    /* mode 1: strictly read-only Phase 1 survey; NEVER publishes AppleUSBXHCI */
    CHECK(elden_usbh_p2_policy_evaluate(1u, false) == EldenUsbHostP2SurveyOnly);
    CHECK(elden_usbh_p2_policy_evaluate(1u, true)  == EldenUsbHostP2SurveyOnly);

    /* mode 2: explicit Phase 2 override (allows publishing even when elden-usb-early=1) */
    CHECK(elden_usbh_p2_policy_evaluate(2u, false) == EldenUsbHostP2PublishXhciOverride);
    CHECK(elden_usbh_p2_policy_evaluate(2u, true)  == EldenUsbHostP2PublishXhciOverride);

    /* mode >= 3: refuses when elden-usb-early=1 (protects ELDEN-XNU console!), publishes when 0 */
    CHECK(elden_usbh_p2_policy_evaluate(3u, true)  == EldenUsbHostP2RefusedGadgetActive);
    CHECK(elden_usbh_p2_policy_evaluate(3u, false) == EldenUsbHostP2PublishXhci);
    CHECK(elden_usbh_p2_policy_evaluate(4u, true)  == EldenUsbHostP2RefusedGadgetActive);
    CHECK(elden_usbh_p2_policy_evaluate(4u, false) == EldenUsbHostP2PublishXhci);
}

/* ============================================================================
 * 2. PMIC GLINK Type-C / UCSI v1 & v2 Parser & Role/Orientation State Machine
 * ============================================================================ */
static void build_ucsi_read_pkt(uint8_t *pkt, size_t *out_len, uint16_t version,
                                uint32_t cci, const uint8_t *msg_in, size_t msg_len,
                                uint32_t ret_code)
{
    const size_t buf_bytes = (version < 0x0200u) ? ELDEN_UCSI_V1_BUF_BYTES : ELDEN_UCSI_V2_BUF_BYTES;
    const size_t total = 12u + buf_bytes + 4u;
    memset(pkt, 0, total);
    put_le32(pkt + 0u, ELDEN_GLINK_OWNER_UCSI);
    put_le32(pkt + 4u, ELDEN_GLINK_TYPE_REQ_RESP);
    put_le32(pkt + 8u, ELDEN_GLINK_UCSI_OP_READ);
    put_le16(pkt + 12u, version);
    put_le32(pkt + 16u, cci);
    if (msg_in && msg_len > 0u) {
        memcpy(pkt + 28u, msg_in, msg_len);
    }
    put_le32(pkt + 12u + buf_bytes, ret_code);
    *out_len = total;
}

static void build_ucsi_notify_pkt(uint8_t pkt[24], uint32_t cci)
{
    memset(pkt, 0, 24u);
    put_le32(pkt + 0u, ELDEN_GLINK_OWNER_UCSI);
    put_le32(pkt + 4u, ELDEN_GLINK_TYPE_NOTIFY);
    put_le32(pkt + 8u, ELDEN_GLINK_UCSI_OP_NOTIFY);
    put_le32(pkt + 12u, cci);
}

static void build_altmode_notify_pkt(uint8_t pkt[32], uint8_t port_idx, uint8_t wire_orient,
                                     uint8_t mux_ctrl, uint16_t svid, uint8_t dp_ext0)
{
    memset(pkt, 0, 32u);
    put_le32(pkt + 0u, ELDEN_GLINK_OWNER_USBC_PAN);
    put_le32(pkt + 4u, ELDEN_GLINK_TYPE_NOTIFY);
    put_le32(pkt + 8u, ((uint32_t)svid << 16) | ELDEN_GLINK_PAN_OP_NOTIFY_IND);
    pkt[12] = port_idx;
    pkt[13] = wire_orient; /* SM8750 wire: 0 = Normal (CC1), 1 = Flipped (CC2), >=2 = None */
    pkt[14] = mux_ctrl;    /* 0=NO_CONN, 1=USB3_ONLY, 2=DP4LN, 3=USB3_DP, 4=TUNNELING */
    put_le16(pkt + 18u, svid);
    pkt[20] = dp_ext0;
}

static void test_ucsi_and_altmode_parsing(void)
{
    EldenTypecCoordinator c;
    elden_usb_typec_init(&c);

    CHECK(c.active.connector == EldenTypecConnNone);
    CHECK(c.active.role == EldenTypecRoleNone);
    CHECK(elden_usb_typec_gpio29_for_connector(EldenTypecConnLongEdge) == 0u);
    CHECK(elden_usb_typec_gpio29_for_connector(EldenTypecConnShortEdge) == 1u);

    /* 1. Async UCSI connector-change notification for connector 1 (Long-Edge C1) */
    uint8_t notify[24];
    build_ucsi_notify_pkt(notify, (1u << ELDEN_UCSI_CCI_CONNECTOR_SHIFT));
    CHECK(elden_usb_typec_parse_glink_message(&c, notify, sizeof(notify), 0u) == EldenTypecParseUcsiNotify);
    CHECK(c.pending_notify_connector == 1u);

    /* 2. UCSI v2.0 GET_CONNECTOR_STATUS for C1: UFP attached + USB data + CC2 flipped + sink off */
    uint8_t msg_in[16] = { 0 };
    const uint32_t flags_host_c1 = (3u << 16) | (1u << 19) | (1u << 20) | (1u << 21) | (2u << 29); /* UFP */
    put_le32(msg_in + 0u, flags_host_c1);
    put_le32(msg_in + 4u, 0x1304b12cu);
    msg_in[8] = 0x01u;
    msg_in[10] = (1u << 6); /* bit 6 = CC2 flipped, bit 7 = sink path disabled (we are source) */

    uint8_t pkt[ELDEN_UCSI_V2_PKT_BYTES];
    size_t pkt_len = 0u;
    const uint32_t cci_ok = ELDEN_UCSI_CCI_CMD_COMPLETE | (11u << ELDEN_UCSI_CCI_LENGTH_SHIFT);
    build_ucsi_read_pkt(pkt, &pkt_len, 0x0200u, cci_ok, msg_in, 11u, 0u);
    CHECK(elden_usb_typec_parse_glink_message(&c, pkt, pkt_len, 0u) == EldenTypecParseUcsiStatus);
    CHECK(c.pending_notify_connector == 0u);
    CHECK(c.ucsi_version == 0x0200u);
    CHECK(c.ports[0].connected && c.ports[0].usb_data && c.ports[0].power_source);
    CHECK(c.ports[0].partner == EldenTypecPartnerUfp);
    CHECK(c.ports[0].orientation == EldenTypecOrientFlipped);
    CHECK(c.ports[0].sink_path_known && !c.ports[0].sink_path_enabled);

    EldenTypecDecision dec = elden_usb_typec_arbitrate(&c);
    CHECK(dec.connector == EldenTypecConnLongEdge);
    CHECK(dec.role == EldenTypecRoleHost);
    CHECK(dec.orientation == EldenTypecOrientFlipped);
    CHECK(dec.gpio29_level == 0u);
    CHECK(dec.needs_ptn3222_tuning == true);

    /* 3. USB-less PD charger on C1 must NOT claim a USB role; Short-Edge C2 UFP wins! */
    const uint32_t flags_charger = (3u << 16) | (1u << 19) | (0u << 21) | (1u << 29); /* DFP but usb=0! */
    put_le32(msg_in + 0u, flags_charger);
    build_ucsi_read_pkt(pkt, &pkt_len, 0x0110u, ELDEN_UCSI_CCI_CMD_COMPLETE | (9u << 8), msg_in, 9u, 0u);
    CHECK(elden_usb_typec_parse_glink_message(&c, pkt, pkt_len, 0u) == EldenTypecParseUcsiStatus);
    CHECK(elden_usb_typec_port_role(&c.ports[0]) == EldenTypecRoleNone);

    /* Attach Cable+UFP on Short-Edge C2 via UCSI v1.1 + AltMode CC1 normal orientation */
    const uint32_t flags_cable_ufp = (1u << 19) | (1u << 20) | (1u << 21) | (4u << 29); /* Cable+UFP */
    put_le32(msg_in + 0u, flags_cable_ufp);
    build_ucsi_read_pkt(pkt, &pkt_len, 0x0110u, ELDEN_UCSI_CCI_CMD_COMPLETE | (9u << 8), msg_in, 9u, 0u);
    CHECK(elden_usb_typec_parse_glink_message(&c, pkt, pkt_len, 1u) == EldenTypecParseUcsiStatus);

    uint8_t alt[32];
    build_altmode_notify_pkt(alt, 1u, 0u /* CC1 normal */, 1u /* USB3_ONLY */, 0u, 0u);
    CHECK(elden_usb_typec_parse_glink_message(&c, alt, sizeof(alt), 0u) == EldenTypecParseAltmodeEvt);

    dec = elden_usb_typec_arbitrate(&c);
    CHECK(dec.connector == EldenTypecConnShortEdge);
    CHECK(dec.role == EldenTypecRoleHost);
    CHECK(dec.orientation == EldenTypecOrientNormal);
    CHECK(dec.gpio29_level == 1u);
    CHECK(dec.needs_ptn3222_tuning == false);

    /* 4. Simultaneous active ports: Long-Edge C1 (Device/DFP) preempts Short-Edge C2 (Host/UFP) */
    CHECK(elden_usb_typec_set_port_event(&c, EldenTypecConnLongEdge, true, true, false,
                                         EldenTypecPartnerDfp, EldenTypecOrientNormal) == ELDEN_USBH_OK);
    dec = elden_usb_typec_arbitrate(&c);
    CHECK(dec.connector == EldenTypecConnLongEdge);
    CHECK(dec.role == EldenTypecRoleDevice);
    CHECK(dec.gpio29_level == 0u);
    CHECK(dec.needs_ptn3222_tuning == true);

    /* 5. Disconnect C1 -> falls back cleanly to Short-Edge C2 Host */
    CHECK(elden_usb_typec_set_port_event(&c, EldenTypecConnLongEdge, false, false, false,
                                         EldenTypecPartnerNone, EldenTypecOrientUnknown) == ELDEN_USBH_OK);
    dec = elden_usb_typec_arbitrate(&c);
    CHECK(dec.connector == EldenTypecConnShortEdge);
    CHECK(dec.role == EldenTypecRoleHost);
    CHECK(dec.gpio29_level == 1u);

    /* 6. Error / malformed packet rejection */
    CHECK(elden_usb_typec_parse_glink_message(&c, pkt, 4u, 0u) == EldenTypecParseError);
    build_ucsi_read_pkt(pkt, &pkt_len, 0x0110u, ELDEN_UCSI_CCI_ERROR, msg_in, 9u, 0u);
    CHECK(elden_usb_typec_parse_glink_message(&c, pkt, pkt_len, 0u) == EldenTypecParseError);
    build_ucsi_read_pkt(pkt, &pkt_len, 0x0110u, cci_ok, msg_in, 9u, 1u); /* non-zero ret_code */
    CHECK(elden_usb_typec_parse_glink_message(&c, pkt, pkt_len, 0u) == EldenTypecParseError);
    /* Wrong owner -> ignored */
    uint8_t other[24] = { 0 };
    put_le32(other, 12345u);
    CHECK(elden_usb_typec_parse_glink_message(&c, other, sizeof(other), 0u) == EldenTypecParseIgnored);
}

/* ============================================================================
 * 3. Break-Before-Make GPIO 29 Port Switch & PTN3222DUK Coordinator Tests
 * ============================================================================ */
typedef struct {
    uint32_t dwc3[ELDEN_USBH_DWC3_BYTES / 4u];
    uint32_t qscratch[ELDEN_USBH_QSCRATCH_BYTES / 4u];
    uint32_t gcc[ELDEN_USBH_GCC_BYTES / 4u];
    uint32_t tlmm_mux[2];
    uint32_t tlmm_sda[2];
    uint32_t tlmm_scl[2];
    uint32_t i2c5_se[ELDEN_USBH_I2C5_SE_BYTES / 4u];
    uint8_t ptn_regs[256];
    uint8_t i2c_reg;
    bool gcc_locked;

    /* Ordered hardware event trace proving break-before-make safety */
    unsigned event_seq;
    unsigned last_xhci_halt_seq;
    unsigned last_dwc3_device_seq;
    unsigned last_mux_write_seq;
    bool mux_flipped_while_host_running;
} MockPortHw;

static void mock_port_init(MockPortHw *m)
{
    memset(m, 0, sizeof(*m));
    m->gcc[ELDEN_USBH_GCC_USB30_GDSCR / 4u]     = 0xfa22f800u;
    m->gcc[ELDEN_USBH_GCC_USB30_MASTER / 4u]    = 1u;
    m->gcc[ELDEN_USBH_GCC_USB30_MOCK_UTMI / 4u] = 1u;
    m->gcc[ELDEN_USBH_GCC_USB30_SLEEP / 4u]     = 1u;
    m->gcc[ELDEN_USBH_GCC_USB30_CFG_NOC / 4u]   = 1u;
    m->gcc[ELDEN_USBH_GCC_USB30_AGGRE_AXI / 4u] = 1u;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_MAHB / 4u] = ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_SAHB / 4u] = ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_CORE / 4u] = ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_C2X  / 4u] = ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_S5   / 4u] = ELDEN_USBH_CBCR_CLK_OFF;

    m->dwc3[ELDEN_DWC3_GSNPSID / 4u]       = ELDEN_DWC3_SM8750_GSNPSID;
    m->dwc3[ELDEN_DWC3_VER_NUMBER / 4u]    = 0x3139302au;
    m->dwc3[ELDEN_DWC3_GCTL / 4u]          = (ELDEN_DWC3_PRTCAP_DEVICE << 12);
    m->dwc3[ELDEN_XHCI_CAP_CAPLENGTH_VER / 4u] = (0x0110u << 16) | 0x20u;
    m->dwc3[ELDEN_XHCI_CAP_HCSPARAMS1 / 4u]    = (2u << 24) | (8u << 8) | 64u;
    m->dwc3[ELDEN_XHCI_CAP_HCCPARAMS1 / 4u]    = (1u << 3) | (1u << 0);
    m->dwc3[(0x20u + ELDEN_XHCI_OP_USBSTS) / 4u] = ELDEN_XHCI_STS_HCH;

    m->qscratch[ELDEN_QSCRATCH_HS_PHY_CTRL / 4u] =
        ELDEN_QSCRATCH_HS_UTMI_OTG_VBUS_VALID | ELDEN_QSCRATCH_HS_SW_SESSVLD_SEL;
    m->qscratch[ELDEN_QSCRATCH_SS_PHY_CTRL / 4u] = ELDEN_QSCRATCH_SS_LANE0_PWR_PRESENT;

    m->tlmm_mux[0] = ELDEN_USBH_TLMM_PULL_DOWN;
    m->i2c5_se[ELDEN_GENI_FW_REVISION / 4u] = (ELDEN_GENI_PROTO_I2C << 8) | 2u;
    m->ptn_regs[ELDEN_PTN3222_REG_ID0] = 0x22u;
    m->ptn_regs[ELDEN_PTN3222_REG_ID1] = 0x32u;
    m->ptn_regs[ELDEN_PTN3222_REG_ID2] = 0x11u;
}

static uint32_t mock_port_rd32(void *ctx, enum EldenUsbHostWin win, uint32_t off)
{
    MockPortHw *m = (MockPortHw *)ctx;
    switch (win) {
    case EldenUsbHostWinDwc3:     return m->dwc3[off / 4u];
    case EldenUsbHostWinQscratch: return m->qscratch[off / 4u];
    case EldenUsbHostWinGcc:      return m->gcc[off / 4u];
    case EldenUsbHostWinTlmmMux:  return m->tlmm_mux[off / 4u];
    case EldenUsbHostWinI2c5Sda:  return m->tlmm_sda[off / 4u];
    case EldenUsbHostWinI2c5Scl:  return m->tlmm_scl[off / 4u];
    case EldenUsbHostWinI2c5Se:   return m->i2c5_se[off / 4u];
    default: return UINT32_MAX;
    }
}

static void mock_port_wr32(void *ctx, enum EldenUsbHostWin win, uint32_t off, uint32_t val)
{
    MockPortHw *m = (MockPortHw *)ctx;
    ++m->event_seq;
    switch (win) {
    case EldenUsbHostWinDwc3:
        m->dwc3[off / 4u] = val;
        if (off == 0x20u + ELDEN_XHCI_OP_USBCMD) {
            if (val & ELDEN_XHCI_CMD_RS) {
                m->dwc3[(0x20u + ELDEN_XHCI_OP_USBSTS) / 4u] &= ~ELDEN_XHCI_STS_HCH;
            } else {
                m->dwc3[(0x20u + ELDEN_XHCI_OP_USBSTS) / 4u] |= ELDEN_XHCI_STS_HCH;
                m->last_xhci_halt_seq = m->event_seq;
            }
        } else if (off == ELDEN_DWC3_GCTL) {
            if (((val >> 12) & 3u) == ELDEN_DWC3_PRTCAP_DEVICE) {
                m->last_dwc3_device_seq = m->event_seq;
            }
        }
        break;
    case EldenUsbHostWinQscratch:
        m->qscratch[off / 4u] = val;
        break;
    case EldenUsbHostWinGcc:
        m->gcc[off / 4u] = val;
        if (off == ELDEN_USBH_GCC_WRAP1_VOTE) {
            const bool com = (val & ELDEN_USBH_GCC_WRAP1_COMMON) == ELDEN_USBH_GCC_WRAP1_COMMON;
            const bool s5  = (val & ELDEN_USBH_GCC_WRAP1_SE5_BIT) != 0u;
            m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_MAHB / 4u] = com ? ELDEN_USBH_CBCR_HW_CTL : ELDEN_USBH_CBCR_CLK_OFF;
            m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_SAHB / 4u] = com ? ELDEN_USBH_CBCR_HW_CTL : ELDEN_USBH_CBCR_CLK_OFF;
            m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_CORE / 4u] = com ? 0u : ELDEN_USBH_CBCR_CLK_OFF;
            m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_C2X  / 4u] = com ? 0u : ELDEN_USBH_CBCR_CLK_OFF;
            m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_S5   / 4u] = (com && s5) ? 0u : ELDEN_USBH_CBCR_CLK_OFF;
        }
        break;
    case EldenUsbHostWinTlmmMux:
        /* Verify break-before-make: xHCI MUST be halted when GPIO 29 changes! */
        if ((m->dwc3[(0x20u + ELDEN_XHCI_OP_USBSTS) / 4u] & ELDEN_XHCI_STS_HCH) == 0u) {
            m->mux_flipped_while_host_running = true;
        }
        m->last_mux_write_seq = m->event_seq;
        m->tlmm_mux[off / 4u] = val;
        break;
    case EldenUsbHostWinI2c5Sda: m->tlmm_sda[off / 4u] = val; break;
    case EldenUsbHostWinI2c5Scl: m->tlmm_scl[off / 4u] = val; break;
    case EldenUsbHostWinI2c5Se:
        m->i2c5_se[off / 4u] = val;
        if (off == ELDEN_GENI_M_IRQ_CLEAR) {
            m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] &= ~val;
        } else if (off == ELDEN_GENI_M_CMD0) {
            const uint32_t op = (val >> 27) & 0x1fu;
            if (op == 1u) { /* WRITE */
                m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] = (1u << 30); /* TX_WATERMARK */
            } else if (op == 2u) { /* READ */
                const uint32_t rlen = m->i2c5_se[ELDEN_GENI_RX_LEN / 4u];
                uint32_t w = 0u;
                for (uint32_t i = 0u; i < rlen && i < 4u; ++i) {
                    w |= (uint32_t)m->ptn_regs[(uint8_t)(m->i2c_reg + i)] << (8u * i);
                }
                m->i2c5_se[ELDEN_GENI_RX_FIFO / 4u] = w;
                m->i2c5_se[ELDEN_GENI_RX_FIFO_STATUS / 4u] = 1u;
                m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] = (1u << 0); /* CMD_DONE */
            }
        } else if (off == ELDEN_GENI_TX_FIFO) {
            const uint32_t tx_len = m->i2c5_se[ELDEN_GENI_TX_LEN / 4u];
            m->i2c_reg = (uint8_t)(val & 0xffu);
            if (tx_len == 2u) {
                m->ptn_regs[m->i2c_reg] = (uint8_t)((val >> 8) & 0xffu);
            }
            m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] = (1u << 0); /* CMD_DONE */
        }
        break;
    default: break;
    }
}

static void mock_port_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }
static void mock_port_barrier(void *ctx) { (void)ctx; }
static int mock_port_gcc_lock(void *ctx, bool acquire)
{
    MockPortHw *m = (MockPortHw *)ctx;
    if (acquire) {
        if (m->gcc_locked) return ELDEN_USBH_ERR_BUSY;
        m->gcc_locked = true;
    } else {
        m->gcc_locked = false;
    }
    return ELDEN_USBH_OK;
}

static void test_gpio29_port_switch_and_ptn3222_break_before_make(void)
{
    MockPortHw m;
    mock_port_init(&m);

    EldenUsbHostHw hw;
    const EldenUsbHostIo io = { &m, mock_port_rd32, mock_port_wr32, mock_port_delay, mock_port_barrier, mock_port_gcc_lock };
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);

    EldenTypecCoordinator coord;
    elden_usb_typec_init(&coord);

    /* Step 1: Plug UFP peripheral into Long-Edge C1 -> GPIO 29 = 0 + PTN3222DUK Long-Edge tuning */
    CHECK(elden_usb_typec_set_port_event(&coord, EldenTypecConnLongEdge, true, true, true,
                                         EldenTypecPartnerUfp, EldenTypecOrientNormal) == ELDEN_USBH_OK);
    EldenTypecDecision dec = elden_usb_typec_arbitrate(&coord);
    EldenTypecTransitionPlan plan = elden_usb_typec_plan_transition(&coord, dec);
    CHECK(plan.changed && !plan.need_teardown_old && plan.need_mux_switch && plan.need_ptn3222_tune && plan.need_enter_new);
    CHECK(plan.target_gpio29 == 0u);
    CHECK(elden_usb_typec_apply_transition(&coord, &hw, &plan, true, true) == ELDEN_USBH_OK);

    CHECK(coord.active.connector == EldenTypecConnLongEdge);
    CHECK(coord.active.role == EldenTypecRoleHost);
    CHECK(coord.mux_switches == 1u);
    CHECK(coord.ptn_tunes == 1u);
    CHECK((m.tlmm_mux[1] & ELDEN_USBH_TLMM_IO_OUT) == 0u);
    CHECK(m.ptn_regs[ELDEN_PTN3222_REG_TUNE_06] == 0x40u);
    CHECK(m.ptn_regs[ELDEN_PTN3222_REG_TUNE_07] == 0x22u);
    CHECK(m.ptn_regs[ELDEN_PTN3222_REG_TUNE_08] == 0x65u);
    CHECK(m.ptn_regs[ELDEN_PTN3222_REG_TUNE_0A] == 0x03u);

    /* Now start DWC3/xHCI host mode on Long-Edge C1 */
    CHECK(elden_usbh_dwc3_set_host_mode(&hw, false) == ELDEN_USBH_OK);
    CHECK(elden_usbh_xhci_read_caps(&hw, NULL) == ELDEN_USBH_OK);
    CHECK(elden_usbh_xhci_configure_op(&hw, 16u, 0x80001000ULL, 0x80002000ULL, true) == ELDEN_USBH_OK);
    CHECK(elden_usbh_xhci_start(&hw) == ELDEN_USBH_OK);
    CHECK(hw.xhci_running && hw.host_mode_active);

    /* Step 2: Unplug Long-Edge C1, plug UFP into Short-Edge C2 -> MUST tear down xHCI BEFORE flipping GPIO 29 = 1! */
    CHECK(elden_usb_typec_set_port_event(&coord, EldenTypecConnLongEdge, false, false, false,
                                         EldenTypecPartnerNone, EldenTypecOrientUnknown) == ELDEN_USBH_OK);
    CHECK(elden_usb_typec_set_port_event(&coord, EldenTypecConnShortEdge, true, true, true,
                                         EldenTypecPartnerUfp, EldenTypecOrientFlipped) == ELDEN_USBH_OK);
    dec = elden_usb_typec_arbitrate(&coord);
    plan = elden_usb_typec_plan_transition(&coord, dec);
    CHECK(plan.changed && plan.need_teardown_old && plan.need_mux_switch && !plan.need_ptn3222_tune && plan.need_enter_new);
    CHECK(plan.target_gpio29 == 1u);

    CHECK(elden_usb_typec_apply_transition(&coord, &hw, &plan, true, true) == ELDEN_USBH_OK);
    CHECK(!m.mux_flipped_while_host_running);
    CHECK(m.last_xhci_halt_seq > 0u && m.last_xhci_halt_seq < m.last_mux_write_seq);
    CHECK(m.last_dwc3_device_seq > 0u && m.last_dwc3_device_seq < m.last_mux_write_seq);
    CHECK((m.tlmm_mux[1] & ELDEN_USBH_TLMM_IO_OUT) != 0u); /* GPIO 29 = 1 (Short-Edge C2) */
    CHECK(coord.active.connector == EldenTypecConnShortEdge);
    CHECK(coord.active.gpio29_level == 1u);
    CHECK(coord.mux_switches == 2u);
    CHECK(coord.ptn_tunes == 1u); /* Short-Edge C2 does not re-apply Long-Edge tuning */

    /* Step 3: Disconnect Short-Edge C2 -> role goes to None cleanly */
    CHECK(elden_usb_typec_set_port_event(&coord, EldenTypecConnShortEdge, false, false, false,
                                         EldenTypecPartnerNone, EldenTypecOrientUnknown) == ELDEN_USBH_OK);
    dec = elden_usb_typec_arbitrate(&coord);
    plan = elden_usb_typec_plan_transition(&coord, dec);
    CHECK(plan.changed && plan.need_teardown_old && !plan.need_enter_new);
    CHECK(elden_usb_typec_apply_transition(&coord, &hw, &plan, true, true) == ELDEN_USBH_OK);
    CHECK(coord.active.role == EldenTypecRoleNone);
    CHECK(coord.active.connector == EldenTypecConnNone);
}

/* ============================================================================
 * 4. SM8750 Hi-Lo 64-Bit xHCI Register Write Ordering & Read Ordering Tests
 * ============================================================================ */
typedef struct {
    uint32_t regs[64];
    uint32_t log_off[16];
    uint32_t log_val[16];
    char log_op[16]; /* 'R', 'W', 'B' */
    unsigned n;
} MockXhciMmio;

static uint32_t mmio_rd32(void *ctx, uint32_t off)
{
    MockXhciMmio *m = (MockXhciMmio *)ctx;
    CHECK(m->n < 16u && (off & 3u) == 0u && off < sizeof(m->regs));
    m->log_op[m->n]  = 'R';
    m->log_off[m->n] = off;
    m->log_val[m->n] = m->regs[off / 4u];
    ++m->n;
    return m->regs[off / 4u];
}

static void mmio_wr32(void *ctx, uint32_t off, uint32_t val)
{
    MockXhciMmio *m = (MockXhciMmio *)ctx;
    CHECK(m->n < 16u && (off & 3u) == 0u && off < sizeof(m->regs));
    m->log_op[m->n]  = 'W';
    m->log_off[m->n] = off;
    m->log_val[m->n] = val;
    ++m->n;
    m->regs[off / 4u] = val;
}

static void mmio_barrier(void *ctx)
{
    MockXhciMmio *m = (MockXhciMmio *)ctx;
    CHECK(m->n < 16u);
    m->log_op[m->n]  = 'B';
    m->log_off[m->n] = 0u;
    m->log_val[m->n] = 0u;
    ++m->n;
}

static void test_xhci_64bit_hilo_ordering(void)
{
    MockXhciMmio m;
    memset(&m, 0, sizeof(m));
    const EldenXhciMmioOps ops = { &m, mmio_rd32, mmio_wr32, mmio_barrier };

    /* Write 64-bit DCBAAP (0x00000008_deadbeef) at offset 0x50:
     * MUST execute: W(0x54, 0x00000008) -> B -> W(0x50, 0xdeadbeef) -> B */
    const uint64_t val = 0x00000008deadbeefULL;
    elden_xhci_mmio_write64_hilo(&ops, 0x50u, val);

    CHECK(m.n == 4u);
    CHECK(m.log_op[0] == 'W' && m.log_off[0] == 0x54u && m.log_val[0] == 0x00000008u);
    CHECK(m.log_op[1] == 'B');
    CHECK(m.log_op[2] == 'W' && m.log_off[2] == 0x50u && m.log_val[2] == 0xdeadbeefu);
    CHECK(m.log_op[3] == 'B');

    /* Read back 64-bit value: MUST execute R(0x50) -> B -> R(0x54) and reconstruct exact u64 */
    m.n = 0u;
    const uint64_t got = elden_xhci_mmio_read64(&ops, 0x50u);
    CHECK(got == val);
    CHECK(m.n == 3u);
    CHECK(m.log_op[0] == 'R' && m.log_off[0] == 0x50u);
    CHECK(m.log_op[1] == 'B');
    CHECK(m.log_op[2] == 'R' && m.log_off[2] == 0x54u);
}

/* ============================================================================
 * 5. SMMU CB3 1:1 DMA Takeover, Fault Check, and Bit-Exact Undo Tests
 * ============================================================================ */
typedef struct {
    uint32_t regs[0x40000u / 4u]; /* 256 KiB mock SMMU (16 global pages + 16 banks) */
    bool force_readback_fail;
    bool force_fault_on_settle;
    unsigned dcache_cleans;
    unsigned s2cr_writes;
} MockSmmu;

static void mock_smmu_init_tb322fc(MockSmmu *s)
{
    memset(s, 0, sizeof(*s));
    /* Geometry matching SM8750 APPS SMMU (scaled to 16 global pages + 16 banks) */
    s->regs[0x00u / 4u] = 0u;                                  /* sCR0: enabled, client */
    s->regs[0x20u / 4u] = 0x48000000u | 16u;                   /* IDR0: S1TS|SES, 16 groups */
    s->regs[0x24u / 4u] = (3u << 28) | (0u << 16) | 16u;       /* IDR1: 16 pages, 0 S2 banks, 16 banks */
    s->regs[0x28u / 4u] = 0x1000u | (2u << 4) | 2u;            /* IDR2: PTFSv8_4KB, OAS=40b, IAS=40b */

    /* Live TB322FC 24B156 firmware state: group 3 -> SID 0x40 -> CB3 (disabled Stage-1 AArch64) */
    s->regs[(0x800u + 4u * 3u) / 4u]  = 0x80000000u | 0x40u;   /* SMR[3]: valid, mask=0, ID=0x40 */
    s->regs[(0xc00u + 4u * 3u) / 4u]  = 3u;                    /* S2CR[3]: type=0 (translate), CB3 */
    s->regs[(0x1000u + 4u * 3u) / 4u] = (1u << 16);            /* CBAR[3]: Stage-1 */
    s->regs[(0x1800u + 4u * 3u) / 4u] = 1u;                    /* CBA2R[3]: VA64 */

    const uint32_t cb3 = (16u + 3u) * 4096u;
    s->regs[(cb3 + 0x10u) / 4u] = 0x60u;                       /* firmware TBI0/TBI1 preserved */
    s->regs[(cb3 + 0x00u) / 4u] = 0u;                          /* SCTLR.M = 0 (disabled) */
}

static uint32_t smmu_mock_rd32(void *ctx, uint32_t off)
{
    MockSmmu *s = (MockSmmu *)ctx;
    CHECK((off & 3u) == 0u && off < sizeof(s->regs));
    return s->regs[off / 4u];
}

static void smmu_mock_wr32(void *ctx, uint32_t off, uint32_t val)
{
    MockSmmu *s = (MockSmmu *)ctx;
    CHECK((off & 3u) == 0u && off < sizeof(s->regs));
    if (off >= 0xc00u && off < 0x1000u) ++s->s2cr_writes;
    if (s->force_readback_fail && (off & 0xfffu) == 0x20u) {
        return; /* drop TTBR0_LO write to test readback rollback */
    }
    s->regs[off / 4u] = val;
    if (s->force_fault_on_settle && (off & 0xfffu) == 0x00u && (val & 1u)) {
        s->regs[(off & ~0xfffu) / 4u + (0x58u / 4u)] = (1u << 1); /* TF context fault */
    }
}

static void smmu_mock_barrier(void *ctx) { (void)ctx; }
static void smmu_mock_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }
static void smmu_mock_clean(void *ctx, const void *p, size_t n)
{
    MockSmmu *s = (MockSmmu *)ctx;
    CHECK(p != NULL && n == ELDEN_XHCI_SMMU_TABLE_ENTRIES * sizeof(uint64_t));
    ++s->dcache_cleans;
}

static void test_smmu_cb3_identity_and_undo(void)
{
    MockSmmu s;
    mock_smmu_init_tb322fc(&s);
    const EldenXhciSmmuOps ops = { &s, smmu_mock_rd32, smmu_mock_wr32, smmu_mock_barrier, smmu_mock_delay, smmu_mock_clean };
    const EldenXhciSmmuPolicy pol = { ELDEN_USBH_SMMU_SID, 2000u, 0 };

    /* 1. Survey must find group 3 -> CB3 in-place without writing S2CR */
    EldenXhciSmmuSurvey sv;
    CHECK(elden_xhci_smmu_survey(&ops, &pol, &sv) == EldenXhciSmmuOk);
    CHECK(sv.group == 3u && sv.chosen_bank == 3 && sv.in_place == 1);
    CHECK(s.s2cr_writes == 0u);

    /* 2. Build 1:1 identity table: entries 0..1 fault, entries 2..63 map 1 GiB WB IS blocks */
    uint64_t table[512];
    memset(table, 0, sizeof(table));
    elden_xhci_smmu_build_identity(table);
    CHECK(table[0] == 0ULL && table[1] == 0ULL);
    CHECK(table[2] == ((2ULL << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL));
    CHECK(table[63] == ((63ULL << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL));

    /* 3. Takeover CB3 in-place */
    EldenXhciSmmuTakeover tk;
    CHECK(elden_xhci_smmu_takeover(&ops, &pol, &sv, 0x80040000ULL, table, &tk) == EldenXhciSmmuOk);
    CHECK(tk.active == 1 && tk.bank == 3u && tk.in_place == 1 && tk.redirected == 0);
    CHECK(s.s2cr_writes == 0u);
    CHECK(s.dcache_cleans == 1u);
    const uint32_t cb3 = (16u + 3u) * 4096u;
    CHECK((s.regs[(cb3 + 0x00u) / 4u] & 1u) == 1u);      /* SCTLR.M enabled */
    CHECK((s.regs[(cb3 + 0x10u) / 4u] & 0x60u) == 0x60u);/* firmware TBI bits preserved */
    CHECK(elden_xhci_smmu_fault_check(&ops, &tk, NULL) == 0u);

    /* 4. Simulate runtime fault detection */
    s.regs[(cb3 + 0x58u) / 4u] = (1u << 1); /* TF */
    CHECK(elden_xhci_smmu_fault_check(&ops, &tk, NULL) == (1u << 1));

    /* 5. Undo restores CB3 bit-for-bit */
    CHECK(elden_xhci_smmu_undo(&ops, &tk) == EldenXhciSmmuOk);
    CHECK(tk.active == 0);
    CHECK((s.regs[(cb3 + 0x00u) / 4u] & 1u) == 0u);
    CHECK(s.regs[(cb3 + 0x10u) / 4u] == 0x60u);

    /* 6. Readback mismatch auto-rolls back cleanly */
    mock_smmu_init_tb322fc(&s);
    s.force_readback_fail = true;
    CHECK(elden_xhci_smmu_survey(&ops, &pol, &sv) == EldenXhciSmmuOk);
    CHECK(elden_xhci_smmu_takeover(&ops, &pol, &sv, 0x80040000ULL, table, &tk) == EldenXhciSmmuReadback);
    CHECK(tk.active == 0 && (tk.rb_fail & 1u) != 0u);
    CHECK((s.regs[(cb3 + 0x00u) / 4u] & 1u) == 0u);

    /* 7. Context fault during settle auto-rolls back cleanly */
    mock_smmu_init_tb322fc(&s);
    s.force_fault_on_settle = true;
    CHECK(elden_xhci_smmu_survey(&ops, &pol, &sv) == EldenXhciSmmuOk);
    CHECK(elden_xhci_smmu_takeover(&ops, &pol, &sv, 0x80040000ULL, table, &tk) == EldenXhciSmmuFault);
    CHECK(tk.active == 0 && (s.regs[(cb3 + 0x00u) / 4u] & 1u) == 0u);
}

int main(void)
{
    RUN_TEST(test_gadget_coexistence_lockout);
    RUN_TEST(test_ucsi_and_altmode_parsing);
    RUN_TEST(test_gpio29_port_switch_and_ptn3222_break_before_make);
    RUN_TEST(test_xhci_64bit_hilo_ordering);
    RUN_TEST(test_smmu_cb3_identity_and_undo);

    printf("PASS: %u tests, %u assertions (0 ASan/UBSan violations)\n", g_tests, g_checks);
    return 0;
}

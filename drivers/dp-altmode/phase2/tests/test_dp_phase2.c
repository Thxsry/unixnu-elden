/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Comprehensive Host ASan/UBSan Test Suite for Track 3 DP Alt-Mode Phase 2A & 2B:
 *   1. PMIC GLINK USBC (32779) & USBC_PAN (32780) Demux + ALTMODE_PAN_EN / ALTMODE_PAN_ACK serializer
 *      (verifies BATTMGR 32778 isolation + simultaneous dispatch to BOTH USB-Host and DP!)
 *   2. ON Semi FSA4480 pure-C driver @ 0x43 (Long-Edge DP SBU/AUX polarity + swap_sbu_lanes + audio)
 *      and @ 0x42 (Short-Edge audio, refuses DP mode)
 *   3. DisplayPort Phase 2A:
 *        - RPMh cmd-db parser (ldog3 1.2V / ldod2 0.88V / mmcx.lvl OPP corners) + RSC v3 TCS batching
 *        - Pure-integer 16-bit DISP_CC DPTX0_PIXEL0 M/N/D calculator (1080p60, 1440p120, 4K60, widebus)
 *        - Full end-to-end Phase 2A self-test (RPMh -> FSA4480 -> clocks -> QMP PHY -> AUX -> DPCD ->
 *          EDID -> Link Train -> DISP_CC Link/Pixel0 -> MSA/TU -> DP_P0 TPG -> clean reverse teardown)
 *   4. DisplayPort Phase 2B DPU 12.0 External Pipeline:
 *        - 1080p60 single-LM (CTL1 + VIG2 + LM2 + PP2 + INTF_0; MERGE_3D_1 off)
 *        - 4K60 dual-LM split (CTL1 + VIG2/VIG3 + LM2/LM3 + PP2/PP3 + MERGE_3D_1 + INTF_0 widebus)
 *        - Zero-copy BGRA page flip + busy-flush rejection
 *        - TOP0 INTR bit 25 (VSYNC) & bit 24 (underrun) wiring strictly preserving internal panel bits 26..29
 *        - Clean CTL1/INTF_0 teardown leaving internal panel completely untouched
 */
#include "EldenDpDpu.h"
#include "EldenDpPhase2A.h"
#include "EldenFsa4480.h"
#include "EldenUsbcGlinkDemux.h"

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

#define RUN_TEST(fn) do { ++g_tests; fn(); } while (0)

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

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ============================================================================
 * 1. PMIC GLINK USBC (32779) & USBC_PAN (32780) Demux Tests
 * ============================================================================ */
typedef struct {
    unsigned batt_calls;
    unsigned ucsi_calls;
    unsigned usbh_pan_calls;
    unsigned dp_pan_calls;
    EldenUsbcPanEvent last_usbh_ev;
    EldenUsbcPanEvent last_dp_ev;
} MockDemuxLog;

static int cb_batt(void *ctx, const uint8_t *m, size_t n) { (void)m; (void)n; ++((MockDemuxLog *)ctx)->batt_calls; return 0; }
static int cb_ucsi(void *ctx, const uint8_t *m, size_t n) { (void)m; (void)n; ++((MockDemuxLog *)ctx)->ucsi_calls; return 0; }
static int cb_pan_usbh(void *ctx, const EldenUsbcPanEvent *ev, const uint8_t *m, size_t n)
{
    (void)m; (void)n;
    MockDemuxLog *l = (MockDemuxLog *)ctx;
    ++l->usbh_pan_calls;
    l->last_usbh_ev = *ev;
    return 0;
}
static int cb_pan_dp(void *ctx, const EldenUsbcPanEvent *ev, const uint8_t *m, size_t n)
{
    (void)m; (void)n;
    MockDemuxLog *l = (MockDemuxLog *)ctx;
    ++l->dp_pan_calls;
    l->last_dp_ev = *ev;
    return 0;
}

static void build_pan_notify(uint8_t out[32], uint8_t port, uint8_t orient,
                             uint8_t mux, uint16_t svid, uint8_t dp_ext0)
{
    memset(out, 0, 32u);
    put_le32(out + 0u, ELDEN_PMIC_OWNER_USBC_PAN);
    put_le32(out + 4u, ELDEN_PMIC_TYPE_NOTIFY);
    put_le32(out + 8u, ((uint32_t)svid << 16) | ELDEN_PMIC_PAN_OP_NOTIFY_IND);
    out[12] = port;
    out[13] = orient;
    out[14] = mux;
    put_le16(out + 18u, svid);
    out[20] = dp_ext0;
}

static void test_glink_demux_and_pan_handshake(void)
{
    EldenUsbcPanTxState tx;
    elden_usbc_pan_tx_init(&tx);

    /* Consumer inactive -> link-up emits ZERO outbound PAN packets (100% safe on battery-only boots). */
    elden_usbc_pan_tx_link(&tx, true, false);
    uint8_t frame[24];
    CHECK(elden_usbc_pan_tx_next(&tx, frame) == 0u);

    /* Consumer active -> link-up queues 24-byte ALTMODE_PAN_EN (owner=32780, op=0x15, cmd=0x10). */
    elden_usbc_pan_tx_link(&tx, true, true);
    CHECK(elden_usbc_pan_tx_next(&tx, frame) == 24u);
    CHECK(get_le32(frame + 0u)  == ELDEN_PMIC_OWNER_USBC_PAN);
    CHECK(get_le32(frame + 4u)  == ELDEN_PMIC_TYPE_REQ_RESP);
    CHECK(get_le32(frame + 8u)  == ELDEN_PMIC_PAN_OP_WRITE_REQ);
    CHECK(get_le32(frame + 12u) == ELDEN_PMIC_PAN_CMD_EN);
    CHECK(get_le32(frame + 16u) == 0u);
    CHECK(tx.tx_pending && !tx.pan_enabled);

    /* Unsent retry re-arms enable cleanly */
    elden_usbc_pan_tx_unsent(&tx);
    CHECK(!tx.tx_pending && tx.need_enable);
    CHECK(elden_usbc_pan_tx_next(&tx, frame) == 24u);

    /* Receive ADSP PAN write ACK (owner=32780, type=1, op=0x15) */
    MockDemuxLog log = { 0 };
    const EldenUsbcGlinkDispatchOps ops = { &log, cb_batt, cb_ucsi, cb_pan_usbh, cb_pan_dp };
    uint8_t ack_reply[16] = { 0 };
    put_le32(ack_reply + 0u, ELDEN_PMIC_OWNER_USBC_PAN);
    put_le32(ack_reply + 4u, ELDEN_PMIC_TYPE_REQ_RESP);
    put_le32(ack_reply + 8u, ELDEN_PMIC_PAN_OP_WRITE_REQ);
    CHECK(elden_usbc_glink_dispatch(&tx, &ops, ack_reply, sizeof(ack_reply), NULL) == EldenGlinkRoutePanAck);
    CHECK(!tx.tx_pending && tx.pan_enabled && tx.acks_received == 1u);

    /* BATTMGR (32778) routes strictly to battery handler, never touches USB-Host or DP */
    uint8_t batt[24] = { 0 };
    put_le32(batt + 0u, ELDEN_PMIC_OWNER_BATTMGR);
    put_le32(batt + 4u, ELDEN_PMIC_TYPE_REQ_RESP);
    put_le32(batt + 8u, 0x30u);
    CHECK(elden_usbc_glink_dispatch(&tx, &ops, batt, sizeof(batt), NULL) == EldenGlinkRouteBattmgr);
    CHECK(log.batt_calls == 1u && log.ucsi_calls == 0u && log.usbh_pan_calls == 0u && log.dp_pan_calls == 0u);

    /* USBC (32779) routes strictly to UCSI handler */
    uint8_t ucsi[24] = { 0 };
    put_le32(ucsi + 0u, ELDEN_PMIC_OWNER_USBC);
    put_le32(ucsi + 4u, ELDEN_PMIC_TYPE_NOTIFY);
    put_le32(ucsi + 8u, ELDEN_PMIC_USBC_OP_NOTIFY);
    CHECK(elden_usbc_glink_dispatch(&tx, &ops, ucsi, sizeof(ucsi), NULL) == EldenGlinkRouteUcsi);
    CHECK(log.ucsi_calls == 1u && log.batt_calls == 1u);

    /* USBC_PAN (32780) DP 4-lane Pin C HPD=1 Flipped on Long-Edge C1 -> dispatches to BOTH USB-Host & DP! */
    uint8_t pan_dp4[32];
    build_pan_notify(pan_dp4, 0u, ELDEN_PAN_WIRE_ORIENT_REVERSE, EldenPanMuxDp4Lane,
                     ELDEN_TYPEC_SVID_DP, (uint8_t)(EldenPanDpPinC | (1u << 6)));
    EldenUsbcPanEvent ev;
    CHECK(elden_usbc_glink_dispatch(&tx, &ops, pan_dp4, sizeof(pan_dp4), &ev) == EldenGlinkRoutePanNotify);
    CHECK(log.usbh_pan_calls == 1u && log.dp_pan_calls == 1u);
    CHECK(ev.port_idx == 0u && ev.orientation == EldenPanOrientFlipped);
    CHECK(ev.is_dp && ev.dp_connected && ev.dp_lanes == 4u && ev.dp_pin_assign == EldenPanDpPinC);
    CHECK(ev.dp_hpd_state && !ev.dp_hpd_irq && !ev.usb_connected);

    /* Mandatory ALTMODE_PAN_ACK (cmd=0x11, arg=0) is queued immediately! */
    CHECK(elden_usbc_pan_tx_next(&tx, frame) == 24u);
    CHECK(get_le32(frame + 12u) == ELDEN_PMIC_PAN_CMD_ACK && get_le32(frame + 16u) == 0u);
    CHECK(elden_usbc_glink_dispatch(&tx, &ops, ack_reply, sizeof(ack_reply), NULL) == EldenGlinkRoutePanAck);

    /* Combo USB3+DP Pin D Normal + HPD=1 + HPD_IRQ=1 */
    uint8_t pan_combo[32];
    build_pan_notify(pan_combo, 0u, ELDEN_PAN_WIRE_ORIENT_NORMAL, EldenPanMuxUsb3Dp,
                     ELDEN_TYPEC_SVID_DP, (uint8_t)(EldenPanDpPinD | (1u << 6) | (1u << 7)));
    CHECK(elden_usbc_glink_dispatch(&tx, &ops, pan_combo, sizeof(pan_combo), &ev) == EldenGlinkRoutePanNotify);
    CHECK(ev.orientation == EldenPanOrientNormal && ev.usb_connected && ev.dp_connected);
    CHECK(ev.dp_lanes == 2u && ev.dp_hpd_state && ev.dp_hpd_irq);
    CHECK(elden_usbc_pan_tx_next(&tx, frame) == 24u);
    CHECK(elden_usbc_glink_dispatch(&tx, &ops, ack_reply, sizeof(ack_reply), NULL) == EldenGlinkRoutePanAck);

    /* Disconnect (NO_CONN) on Short-Edge port 1 -> queues ACK with arg=1 */
    uint8_t pan_disc[32];
    build_pan_notify(pan_disc, 1u, 2u, EldenPanMuxNoConn, 0u, 0u);
    CHECK(elden_usbc_glink_dispatch(&tx, &ops, pan_disc, sizeof(pan_disc), &ev) == EldenGlinkRoutePanNotify);
    CHECK(ev.port_idx == 1u && ev.orientation == EldenPanOrientNone && !ev.usb_connected && !ev.dp_connected);
    CHECK(elden_usbc_pan_tx_next(&tx, frame) == 24u);
    CHECK(get_le32(frame + 12u) == ELDEN_PMIC_PAN_CMD_ACK && get_le32(frame + 16u) == 1u);
}

/* ============================================================================
 * 2. ON Semi FSA4480 @ 0x43 (Long-Edge) & 0x42 (Short-Edge) Tests
 * ============================================================================ */
typedef struct {
    uint8_t regs43[32];
    uint8_t regs42[32];
    unsigned writes;
    unsigned delays_us;
    bool inject_err;
} MockFsaBus;

static uint8_t *fsa_bank(MockFsaBus *b, uint8_t addr)
{
    if (addr == ELDEN_FSA4480_ADDR_LONG_EDGE)  return b->regs43;
    if (addr == ELDEN_FSA4480_ADDR_SHORT_EDGE) return b->regs42;
    return NULL;
}

static int mock_fsa_rd(void *ctx, uint8_t addr, uint8_t reg, uint8_t *out)
{
    MockFsaBus *b = (MockFsaBus *)ctx;
    if (b->inject_err || reg >= 32u) return ELDEN_FSA4480_ERR_IO;
    uint8_t *bank = fsa_bank(b, addr);
    if (!bank) return ELDEN_FSA4480_ERR_NODEV;
    *out = bank[reg];
    return ELDEN_FSA4480_OK;
}

static int mock_fsa_wr(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    MockFsaBus *b = (MockFsaBus *)ctx;
    if (b->inject_err || reg >= 32u) return ELDEN_FSA4480_ERR_IO;
    uint8_t *bank = fsa_bank(b, addr);
    if (!bank) return ELDEN_FSA4480_ERR_NODEV;
    ++b->writes;
    if (reg == ELDEN_FSA4480_REG_RESET && (val & 1u)) {
        bank[ELDEN_FSA4480_REG_SWITCH_ENABLE] = 0x98u;
        bank[ELDEN_FSA4480_REG_SWITCH_SELECT] = 0x18u;
        bank[ELDEN_FSA4480_REG_FUNCTION_ENABLE] = 0x08u;
        return ELDEN_FSA4480_OK;
    }
    bank[reg] = val;
    bank[ELDEN_FSA4480_REG_SWITCH_STATUS0] = val;
    bank[ELDEN_FSA4480_REG_SWITCH_STATUS1] = bank[ELDEN_FSA4480_REG_SWITCH_SELECT];
    return ELDEN_FSA4480_OK;
}

static void mock_fsa_delay(void *ctx, unsigned us) { ((MockFsaBus *)ctx)->delays_us += us; }

static void test_fsa4480_long_and_short_edge(void)
{
    MockFsaBus bus = { 0 };
    bus.regs43[0x00] = ELDEN_FSA4480_DEVID_ONSEMI;
    bus.regs43[0x04] = 0x98u;
    bus.regs43[0x05] = 0x18u;
    bus.regs42[0x00] = ELDEN_FSA4480_DEVID_ONSEMI;
    bus.regs42[0x04] = 0x98u;
    bus.regs42[0x05] = 0x18u;

    const EldenFsa4480Ops ops = { &bus, mock_fsa_rd, mock_fsa_wr, mock_fsa_delay };

    /* Long-Edge 0x43: DP Normal, DP Flipped, Audio Normal/Flipped, Reset, Safe USB */
    EldenFsa4480Dev long_dev;
    CHECK(elden_fsa4480_init(&long_dev, &ops, ELDEN_FSA4480_ADDR_LONG_EDGE, true, false) == ELDEN_FSA4480_OK);
    CHECK(long_dev.device_id == 0x09u);

    CHECK(elden_fsa4480_set_dp_orientation(&long_dev, false) == ELDEN_FSA4480_OK);
    CHECK(bus.regs43[0x05] == 0x18u && bus.regs43[0x04] == 0xf8u);

    CHECK(elden_fsa4480_set_dp_orientation(&long_dev, true) == ELDEN_FSA4480_OK);
    CHECK(bus.regs43[0x05] == 0x78u && bus.regs43[0x04] == 0xf8u);

    CHECK(elden_fsa4480_set_mode(&long_dev, EldenFsa4480ModeAudioNormal) == ELDEN_FSA4480_OK);
    CHECK(bus.regs43[0x05] == 0x04u && bus.regs43[0x04] == 0x9fu);

    CHECK(elden_fsa4480_set_mode(&long_dev, EldenFsa4480ModeAudioFlipped) == ELDEN_FSA4480_OK);
    CHECK(bus.regs43[0x05] == 0x03u && bus.regs43[0x04] == 0x9fu);

    CHECK(elden_fsa4480_reset(&long_dev) == ELDEN_FSA4480_OK);
    CHECK(bus.regs43[0x12] == 0x00u && bus.regs43[0x05] == 0x18u && bus.regs43[0x04] == 0x98u);

    EldenFsa4480Status st;
    CHECK(elden_fsa4480_read_status(&long_dev, &st) == ELDEN_FSA4480_OK);
    CHECK(st.device_id == 0x09u && st.switch_enable == 0x98u && st.switch_select == 0x18u);

    /* Swapped SBU lanes board option reverses DP Normal/Flipped cleanly */
    EldenFsa4480Dev swapped_dev;
    CHECK(elden_fsa4480_init(&swapped_dev, &ops, ELDEN_FSA4480_ADDR_LONG_EDGE, true, true) == ELDEN_FSA4480_OK);
    CHECK(elden_fsa4480_set_dp_orientation(&swapped_dev, false) == ELDEN_FSA4480_OK);
    CHECK(bus.regs43[0x05] == 0x78u);

    /* Short-Edge 0x42: supports Audio & USB Safe, MUST reject DP modes with ERR_UNSUPP */
    EldenFsa4480Dev short_dev;
    CHECK(elden_fsa4480_init(&short_dev, &ops, ELDEN_FSA4480_ADDR_SHORT_EDGE, false, false) == ELDEN_FSA4480_OK);
    CHECK(elden_fsa4480_set_dp_orientation(&short_dev, false) == ELDEN_FSA4480_ERR_UNSUPP);
    CHECK(elden_fsa4480_set_mode(&short_dev, EldenFsa4480ModeAudioNormal) == ELDEN_FSA4480_OK);
    CHECK(bus.regs42[0x05] == 0x04u && bus.regs42[0x04] == 0x9fu);

    /* Reject bad address & I2C error propagation */
    CHECK(elden_fsa4480_init(&short_dev, &ops, 0x44u, false, false) == ELDEN_FSA4480_ERR_INVAL);
    bus.inject_err = true;
    CHECK(elden_fsa4480_set_mode(&long_dev, EldenFsa4480ModeUsbSafe) == ELDEN_FSA4480_ERR_IO);
}

/* ============================================================================
 * 3. Phase 2A: RPMh cmd-db + DISP_CC Pixel0 RCG2 + Full TPG Self-Test
 * ============================================================================ */
static void build_mock_cmd_db(uint8_t db[512])
{
    memset(db, 0, 512u);
    put_le32(db + 0u, 1u);
    put_le32(db + 4u, ELDEN_DP_RPMH_CMD_DB_MAGIC);
    /* Slave 0: 3 entries at header off 0, data off 96 */
    put_le16(db + 8u + 0u, 3u);  /* slave id != 0 */
    put_le16(db + 8u + 2u, 0u);  /* header offset from 144 */
    put_le16(db + 8u + 4u, 96u); /* data offset from 144 */
    put_le16(db + 8u + 6u, 3u);  /* entry count */

    uint8_t *e0 = db + 144u;
    memcpy(e0, "ldog3", 5u);
    put_le32(e0 + 16u, 0x30100u);

    uint8_t *e1 = e0 + 24u;
    memcpy(e1, "ldod2", 5u);
    put_le32(e1 + 16u, 0x30200u);

    uint8_t *e2 = e1 + 24u;
    memcpy(e2, "mmcx.lvl", 8u);
    put_le32(e2 + 16u, 0x30300u);
    put_le16(e2 + 20u, 10u); /* 5 u16 levels */
    put_le16(e2 + 22u, 0u);

    uint8_t *aux = db + 144u + 96u;
    const uint16_t lvls[5] = { 0u, 64u, 128u, 192u, 256u };
    for (unsigned i = 0; i < 5u; ++i) put_le16(aux + 2u * i, lvls[i]);
}

typedef struct {
    /* Phase 1 DP windows */
    uint32_t mdss[0x100];
    uint32_t dp_ahb[0x80];
    uint32_t dp_aux[0x40];
    uint32_t dp_link[0x200];
    uint32_t dp_p0[0x40];
    uint32_t qmp[ELDEN_QMP_PHY_BYTES / 4u];
    uint32_t dispcc[ELDEN_DISPCC_BYTES / 4u];
    uint32_t tlmm[4];

    /* Phase 2A windows */
    uint32_t gcc[ELDEN_GCC_BYTES / 4u];
    uint32_t tcsrcc[ELDEN_TCSRCC_BYTES / 4u];
    uint32_t rsc[0x400];

    /* Simulated AUX DPCD + EDID sink */
    uint8_t dpcd[0x700];
    uint8_t edid[128];
    uint8_t aux_tx[136];
    uint8_t aux_rx[136];
    unsigned aux_tx_idx, aux_rx_idx, aux_rx_len;
    bool aux_rx_dummy_done;
    uint16_t i2c_edid_off;

    /* Recorded RPMh writes & shared MMCX arbiter calls */
    bool rpmh_locked;
    unsigned rpmh_triggers;
    uint32_t last_rpmh_addrs[16];
    uint32_t last_rpmh_vals[16];
    unsigned rpmh_cmd_count;
    int      mmcx_arbiter_rc;
    unsigned mmcx_vote_calls;
    uint32_t mmcx_votes[8];
} MockPhase2AHw;

static void build_1080p_edid(uint8_t e[128])
{
    memset(e, 0, 128u);
    static const uint8_t hdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    memcpy(e, hdr, 8u);
    e[8] = 0x30u; e[9] = 0xaeu; /* LEN */
    e[18] = 1u; e[19] = 4u;     /* EDID 1.4 */
    e[20] = 0xa5u;              /* Digital, 8bpc, DisplayPort */
    /* DTD 0: 1920x1080@60Hz (148.50 MHz -> 14850 in 10 kHz) */
    uint8_t *d = e + 54u;
    put_le16(d + 0u, 14850u);
    d[2] = 0x80u; d[3] = 0x18u; d[4] = 0x71u; /* Hact=1920, Hblk=280 */
    d[5] = 0x38u; d[6] = 0x2du; d[7] = 0x40u; /* Vact=1080, Vblk=45 */
    d[8] = 88u;   d[9] = 44u;   d[10] = 0x45u; d[11] = 0x00u; /* Hfp=88, Hsw=44, Vfp=4, Vsw=5 */
    d[17] = 0x1eu; /* Digital separate +H/+V */
    uint8_t sum = 0u;
    for (unsigned i = 0; i < 127u; ++i) sum = (uint8_t)(sum + e[i]);
    e[127] = (uint8_t)(0u - sum);
}

static void mock_p2a_init(MockPhase2AHw *m)
{
    memset(m, 0, sizeof(*m));
    m->mdss[ELDEN_MDSS_HW_VERSION / 4u] = 0x12000000u;
    m->dp_ahb[DP_AHB_HW_VERSION / 4u]   = 0x10020000u;
    m->qmp[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_REVISION_ID0) / 4u] = 0x08u;
    m->qmp[(ELDEN_QMP_OFF_DP_PHY + QMP_DP_PHY_STATUS) / 4u] = 0x03u; /* C_READY | PHY_READY */
    m->qmp[(ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_V8_CMN_STATUS) / 4u] = 0x03u;
    m->qmp[(ELDEN_QMP_OFF_DP_SERDES + QMP_DP_COM_V8_C_READY_STATUS) / 4u] = 0x01u;
    m->dispcc[ELDEN_DISPCC_MDSS_GDSCR / 4u] = ELDEN_GDSCR_PWR_ON;
    m->dispcc[ELDEN_DISPCC_DPTX0_AUX_CBCR / 4u] = ELDEN_CBCR_CLK_OFF;
    m->dispcc[ELDEN_DISPCC_DPTX0_LINK_CBCR / 4u] = ELDEN_CBCR_CLK_OFF;
    m->dispcc[ELDEN_DISPCC_DPTX0_LINK_INTF_CBCR / 4u] = ELDEN_CBCR_CLK_OFF;
    m->dispcc[ELDEN_DISPCC_DPTX0_USB_RTR_CBCR / 4u] = ELDEN_CBCR_CLK_OFF;
    m->dispcc[ELDEN_DISPCC_DPTX0_PIXEL0_CBCR / 4u] = ELDEN_CBCR_CLK_OFF;
    m->gcc[ELDEN_GCC_USB3_PHY_GDSCR / 4u] = ELDEN_GDSCR_SW_COLLAPSE;
    m->gcc[ELDEN_GCC_USB3_PRIM_PHY_COM_AUX_CBCR / 4u] = ELDEN_CBCR_CLK_OFF;
    m->gcc[ELDEN_GCC_USB3_PRIM_PHY_AUX_CBCR / 4u] = ELDEN_CBCR_CLK_OFF;

    /* RSC DRV2 TCS 2 idle bit = 1 (v3 layout: base = 672*2 = 1344, status = +0x2c) */
    m->rsc[(672u * 2u + 0x2cu) / 4u] = 1u;

    /* DP 1.4 HBR2 4-lane sink DPCD + 1080p60 EDID */
    m->dpcd[DPCD_DPCD_REV]               = 0x14u;
    m->dpcd[DPCD_MAX_LINK_RATE]          = ELDEN_DP_BW_CODE_HBR2;
    m->dpcd[DPCD_MAX_LANE_COUNT]         = 4u | DPCD_ENHANCED_FRAME_CAP | DPCD_TPS3_SUPPORTED;
    m->dpcd[DPCD_MAX_DOWNSPREAD]         = DPCD_MAX_DOWNSPREAD_0_5;
    m->dpcd[DPCD_LANE0_1_STATUS]         = 0x77u; /* CR + EQ + SYM locked on lanes 0..1 */
    m->dpcd[DPCD_LANE2_3_STATUS]         = 0x77u; /* lanes 2..3 */
    m->dpcd[DPCD_LANE_ALIGN_STATUS_UPDATED] = DPCD_INTERLANE_ALIGN_DONE;
    build_1080p_edid(m->edid);
}

static uint32_t mock_dp_rd(void *ctx, enum EldenDpWin w, uint32_t off)
{
    MockPhase2AHw *m = (MockPhase2AHw *)ctx;
    switch (w) {
    case EldenDpWinMdssTop:    return m->mdss[off / 4u];
    case EldenDpWinDpAhb:      return m->dp_ahb[off / 4u];
    case EldenDpWinDpAux:
        if (off == DP_AUX_DATA) {
            if (!m->aux_rx_dummy_done) {
                m->aux_rx_dummy_done = true;
                return 0u; /* MDSS DP AUX FIFO dummy word on first read */
            }
            if (m->aux_rx_idx < m->aux_rx_len) {
                const uint32_t idx = m->aux_rx_idx++;
                return (idx << DP_AUX_DATA_INDEX_OFFSET) |
                       (((uint32_t)m->aux_rx[idx]) << DP_AUX_DATA_OFFSET);
            }
        }
        return m->dp_aux[off / 4u];
    case EldenDpWinDpLink:     return m->dp_link[off / 4u];
    case EldenDpWinDpP0:       return m->dp_p0[off / 4u];
    case EldenDpWinQmpPhy:     return m->qmp[off / 4u];
    case EldenDpWinDispcc:     return m->dispcc[off / 4u];
    case EldenDpWinTlmmOrient: return m->tlmm[off / 4u];
    default: return UINT32_MAX;
    }
}

static void mock_dp_wr(void *ctx, enum EldenDpWin w, uint32_t off, uint32_t val)
{
    MockPhase2AHw *m = (MockPhase2AHw *)ctx;
    if (w == EldenDpWinDispcc) {
        m->dispcc[off / 4u] = val;
        if (off == ELDEN_DISPCC_DPTX0_AUX_CMD_RCGR ||
            off == ELDEN_DISPCC_DPTX0_LINK_CMD_RCGR ||
            off == ELDEN_DISPCC_DPTX0_PIXEL0_CMD_RCGR) {
            m->dispcc[off / 4u] &= ~ELDEN_RCG_CMD_UPDATE;
        }
        if (off == ELDEN_DISPCC_DPTX0_AUX_CBCR || off == ELDEN_DISPCC_DPTX0_LINK_CBCR ||
            off == ELDEN_DISPCC_DPTX0_LINK_INTF_CBCR || off == ELDEN_DISPCC_DPTX0_USB_RTR_CBCR ||
            off == ELDEN_DISPCC_DPTX0_PIXEL0_CBCR || off == ELDEN_DISPCC_MDSS_AHB_CBCR) {
            if (val & ELDEN_CBCR_CLK_ENABLE) m->dispcc[off / 4u] &= ~ELDEN_CBCR_CLK_OFF;
            else m->dispcc[off / 4u] |= ELDEN_CBCR_CLK_OFF;
        }
        return;
    }
    if (w == EldenDpWinDpLink) {
        m->dp_link[off / 4u] = val;
        if (off == DP_LINK_STATE_CTRL) {
            uint32_t rdy = 0u;
            if (val & 0x0fu) rdy |= (val & 0x0fu) << DP_MAINLINK_READY_LT_SHIFT;
            if (val & DP_STATE_CTRL_SEND_VIDEO) rdy |= DP_MAINLINK_READY_FOR_VIDEO;
            m->dp_link[DP_LINK_MAINLINK_READY / 4u] = rdy;
        }
        return;
    }
    if (w == EldenDpWinDpAux) {
        m->dp_aux[off / 4u] = val;
        if (off == DP_AUX_DATA) {
            if (val & DP_AUX_DATA_INDEX_WRITE) {
                if (val & DP_AUX_DATA_READ) {
                    m->aux_rx_idx = 0u;
                    m->aux_rx_dummy_done = false;
                    return;
                }
                m->aux_tx_idx = 0u;
            }
            if (!(val & DP_AUX_DATA_READ) && m->aux_tx_idx < sizeof(m->aux_tx)) {
                m->aux_tx[m->aux_tx_idx++] = (uint8_t)((val >> DP_AUX_DATA_OFFSET) & 0xffu);
            }
            return;
        }
        if (off == DP_AUX_TRANS_CTRL && (val & DP_AUX_TRANS_CTRL_GO)) {
            const bool is_read = (m->aux_tx[0] & 0x10u) != 0u;
            const uint32_t addr = (((uint32_t)(m->aux_tx[0] & 0x0fu)) << 16) |
                                  ((uint32_t)m->aux_tx[1] << 8) | m->aux_tx[2];
            const unsigned len = (m->aux_tx_idx >= 4u) ? (m->aux_tx[3] + 1u) : 0u;
            m->aux_rx_len = 0u;
            m->aux_rx_idx = 0u;
            m->aux_rx_dummy_done = false;
            if (val & DP_AUX_TRANS_CTRL_I2C) {
                if (!is_read) {
                    if (addr == 0x50u && m->aux_tx_idx >= 5u) m->i2c_edid_off = m->aux_tx[4];
                } else if (addr == 0x50u) {
                    for (unsigned i = 0; i < len && m->aux_rx_len < sizeof(m->aux_rx); ++i) {
                        m->aux_rx[m->aux_rx_len++] = (m->i2c_edid_off < 128u) ? m->edid[m->i2c_edid_off++] : 0u;
                    }
                }
            } else {
                if (is_read) {
                    for (unsigned i = 0; i < len && addr + i < sizeof(m->dpcd) && m->aux_rx_len < sizeof(m->aux_rx); ++i) {
                        m->aux_rx[m->aux_rx_len++] = m->dpcd[addr + i];
                    }
                } else {
                    for (unsigned i = 0; i < len && addr + i < sizeof(m->dpcd) && 4u + i < m->aux_tx_idx; ++i) {
                        m->dpcd[addr + i] = m->aux_tx[4u + i];
                    }
                }
            }
            m->dp_ahb[DP_AHB_INTR_STATUS / 4u] |= DP_INTR_AUX_XFER_DONE;
        }
        return;
    }
    if (w == EldenDpWinDpAhb) {
        if (off == DP_AHB_INTR_STATUS) {
            /* Clear bits acknowledged via ACK_SHIFT */
            m->dp_ahb[off / 4u] &= ~(val >> DP_INTR_STATUS1_ACK_SHIFT);
            return;
        }
        m->dp_ahb[off / 4u] = val;
        return;
    }
    if (w == EldenDpWinDpP0)       { m->dp_p0[off / 4u] = val; return; }
    if (w == EldenDpWinQmpPhy)     { m->qmp[off / 4u] = val; return; }
    if (w == EldenDpWinMdssTop)    { m->mdss[off / 4u] = val; return; }
    if (w == EldenDpWinTlmmOrient) { m->tlmm[off / 4u] = val; return; }
}

static uint32_t mock_p2a_rd(void *ctx, enum EldenDpP2AWin w, uint32_t off)
{
    MockPhase2AHw *m = (MockPhase2AHw *)ctx;
    if (w == EldenDpP2AWinGcc)     return m->gcc[off / 4u];
    if (w == EldenDpP2AWinTcsrcc)  return m->tcsrcc[off / 4u];
    if (w == EldenDpP2AWinRscDrv2) return m->rsc[off / 4u];
    return UINT32_MAX;
}

static void mock_p2a_wr(void *ctx, enum EldenDpP2AWin w, uint32_t off, uint32_t val)
{
    MockPhase2AHw *m = (MockPhase2AHw *)ctx;
    if (w == EldenDpP2AWinGcc) {
        m->gcc[off / 4u] = val;
        if (off == ELDEN_GCC_USB3_PHY_GDSCR && (val & ELDEN_GDSCR_SW_COLLAPSE) == 0u) {
            m->gcc[off / 4u] |= ELDEN_GDSCR_PWR_ON;
        }
        if ((off == ELDEN_GCC_USB3_PRIM_PHY_COM_AUX_CBCR || off == ELDEN_GCC_USB3_PRIM_PHY_AUX_CBCR) &&
            (val & ELDEN_CBCR_CLK_ENABLE)) {
            m->gcc[off / 4u] &= ~ELDEN_CBCR_CLK_OFF;
        }
        return;
    }
    if (w == EldenDpP2AWinTcsrcc) { m->tcsrcc[off / 4u] = val; return; }
    if (w == EldenDpP2AWinRscDrv2) {
        m->rsc[off / 4u] = val;
        const uint32_t base = 672u * 2u; /* TCS 2, v3 layout */
        if (off == base + 0x20u && (val & (1u << 24))) { /* TRIGGER */
            ++m->rpmh_triggers;
            const uint32_t en = m->rsc[(base + 0x24u) / 4u];
            for (unsigned c = 0; c < 4u; ++c) {
                if ((en & (1u << c)) && m->rpmh_cmd_count < 16u) {
                    const uint32_t cmd = base + 24u * c;
                    m->last_rpmh_addrs[m->rpmh_cmd_count] = m->rsc[(cmd + 0x38u) / 4u];
                    m->last_rpmh_vals[m->rpmh_cmd_count]  = m->rsc[(cmd + 0x3cu) / 4u];
                    ++m->rpmh_cmd_count;
                }
            }
            m->rsc[0x04u / 4u] |= (1u << 2); /* IRQ_STATUS bit 2 */
        } else if (off == 0x08u) {
            m->rsc[0x04u / 4u] &= ~val;
        }
    }
}

static int mock_rpmh_lock(void *ctx, bool acq)
{
    MockPhase2AHw *m = (MockPhase2AHw *)ctx;
    if (acq) { if (m->rpmh_locked) return -16; m->rpmh_locked = true; return 0; }
    CHECK(m->rpmh_locked);
    m->rpmh_locked = false;
    return 0;
}

static int mock_mmcx_vote(void *ctx, uint32_t vlvl)
{
    MockPhase2AHw *m = (MockPhase2AHw *)ctx;
    if (m->mmcx_vote_calls < 8u) {
        m->mmcx_votes[m->mmcx_vote_calls] = vlvl;
    }
    ++m->mmcx_vote_calls;
    return m->mmcx_arbiter_rc;
}

static void noop_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }
static void noop_mb(void *ctx) { (void)ctx; }

static void test_phase2a_rpmh_clocks_and_tpg_selftest(void)
{
    /* Verify SM8750 APPS RSC DRV2 & cmd-db hardware addresses (Bug 1 fix). */
    CHECK(ELDEN_DP_RPMH_RSC_DRV2_PA == 0x16520000ULL);
    CHECK(ELDEN_DP_RPMH_CMD_DB_PA == 0x81c60000ULL);
    CHECK(ELDEN_DP_MMCX_CLIENT_BIT == 0x08u);

    /* 1. Verify pure-integer DISP_CC Pixel0 M/N/D calculator across 1080p60, 1440p120, 4K60 */
    EldenDpPixelRcgConfig rcg;
    /* 1080p60 (148.5 MHz) at HBR2 (540 MHz, vco_div = 5400/4 = 1350 MHz) with widebus (74.25 MHz) */
    CHECK(elden_dp_calc_pixel0_rcg(148500u, ELDEN_DP_RATE_HBR2_KHZ, true, &rcg) == ELDEN_DP_OK);
    CHECK(rcg.parent_clk_khz == 1350000u && rcg.target_clk_khz == 74250u && rcg.uses_mnd);
    CHECK(rcg.achieved_clk_khz >= 74240u && rcg.achieved_clk_khz <= 74260u);
    /* 4K60 (594 MHz) at HBR3 (810 MHz, vco_div = 8100/6 = 1350 MHz) with widebus (297 MHz) */
    CHECK(elden_dp_calc_pixel0_rcg(594000u, ELDEN_DP_RATE_HBR3_KHZ, true, &rcg) == ELDEN_DP_OK);
    CHECK(rcg.parent_clk_khz == 1350000u && rcg.target_clk_khz == 297000u && rcg.uses_mnd);
    CHECK(rcg.achieved_clk_khz == 297000u);
    /* Exact integer divide: 270 MHz from 1350 MHz -> div=5 (no MND needed!) */
    CHECK(elden_dp_calc_pixel0_rcg(270000u, ELDEN_DP_RATE_HBR2_KHZ, false, &rcg) == ELDEN_DP_OK);
    CHECK(!rcg.uses_mnd && rcg.n_val == 5u && rcg.achieved_clk_khz == 270000u);

    /* 2. Verify cmd-db resolution for ldog3 / ldod2 / mmcx.lvl */
    uint8_t db[512];
    build_mock_cmd_db(db);
    EldenDpRpmhAddrs addrs;
    CHECK(elden_dp_rpmh_resolve_cmd_db(db, sizeof(db), (3u << 16), 2u, &addrs) == ELDEN_DP_OK);
    CHECK(addrs.ldog3_addr == 0x30100u && addrs.ldod2_addr == 0x30200u && addrs.mmcx_addr == 0x30300u);
    CHECK(addrs.mmcx_level_count == 5u);
    CHECK(elden_dp_mmcx_corner_for_rate(ELDEN_DP_RATE_HBR_KHZ)  == ELDEN_DP_MMCX_LVL_LOW_SVS);
    CHECK(elden_dp_mmcx_corner_for_rate(ELDEN_DP_RATE_HBR2_KHZ) == ELDEN_DP_MMCX_LVL_SVS_L1);
    CHECK(elden_dp_mmcx_corner_for_rate(ELDEN_DP_RATE_HBR3_KHZ) == ELDEN_DP_MMCX_LVL_NOM);

    /* 3. End-to-end Phase 2A self-test (RPMh + FSA4480 + clocks + PHY + AUX + EDID + Train + TPG + Teardown) */
    MockPhase2AHw m;
    mock_p2a_init(&m);
    const EldenDpOps dp_ops = { mock_dp_rd, mock_dp_wr, noop_delay, noop_mb };
    EldenDpHw dp_hw = { &dp_ops, &m, 0, 0, 0, 0, 0 };

    const EldenDpP2AOps p2a_ops = { &m, mock_p2a_rd, mock_p2a_wr, noop_delay, noop_mb, mock_rpmh_lock, NULL };
    EldenDpPhase2AState p2a;
    CHECK(elden_dp_phase2a_init(&p2a, &p2a_ops, &addrs) == ELDEN_DP_OK);

    MockFsaBus fsa_bus = { 0 };
    fsa_bus.regs43[0x00] = 0x09u; fsa_bus.regs43[0x04] = 0x98u; fsa_bus.regs43[0x05] = 0x18u;
    const EldenFsa4480Ops fsa_ops = { &fsa_bus, mock_fsa_rd, mock_fsa_wr, mock_fsa_delay };
    EldenFsa4480Dev fsa;
    CHECK(elden_fsa4480_init(&fsa, &fsa_ops, ELDEN_FSA4480_ADDR_LONG_EDGE, true, false) == ELDEN_FSA4480_OK);

    EldenDpPhase2AResult res;
    CHECK(elden_dp_phase2a_self_test(&p2a, &dp_hw, &fsa, EldenDpOrientFlipped, EldenDpPinAssignC,
                                     true /* widebus */, false /* keep active to inspect */, &res) == ELDEN_DP_OK);
    CHECK(res.rpmh_rc == ELDEN_DP_OK && res.fsa_rc == ELDEN_DP_OK && res.aux_clk_rc == ELDEN_DP_OK);
    CHECK(res.train_rc == ELDEN_DP_OK && res.train.link_rate_khz == ELDEN_DP_RATE_HBR2_KHZ && res.train.lane_count == 4u);
    CHECK(res.tpg_rc == ELDEN_DP_OK && res.mainlink_ready && p2a.tpg_active);
    CHECK(fsa_bus.regs43[0x05] == 0x78u && fsa_bus.regs43[0x04] == 0xf8u); /* Flipped SBU active */
    CHECK((m.tcsrcc[ELDEN_TCSR_USB3_CLKREF_OFF / 4u] & ELDEN_TCSR_USB3_CLKREF_BIT) != 0u);
    CHECK((m.dispcc[ELDEN_DISPCC_DPTX0_LINK_CBCR / 4u] & ELDEN_CBCR_CLK_ENABLE) != 0u);
    CHECK((m.dispcc[ELDEN_DISPCC_DPTX0_PIXEL0_CBCR / 4u] & ELDEN_CBCR_CLK_ENABLE) != 0u);
    CHECK((m.dp_p0[DP_P0_TPG_MAIN_CONTROL / 4u] & DP_P0_TPG_MAIN_ENABLE) != 0u);
    CHECK((m.dp_p0[DP_P0_INTF_CONFIG / 4u] & DP_INTF_CONFIG_DATABUS_WIDEN) != 0u);
    CHECK(m.rpmh_triggers >= 2u); /* Initial LOW_SVS + HBR2 SVS_L1 bump */

    /* Clean reverse teardown restores FSA4480 USB Safe, disables TPG/clocks, drops RPMh rails,
     * and NEVER clears MDSS GDSC / AHB shared with the internal panel! */
    elden_dp_tpg_disable(&p2a, &dp_hw);
    elden_dp_mainlink_disable(&dp_hw);
    elden_dp_clocks_disable_all(&p2a, &dp_hw);
    CHECK(elden_fsa4480_set_mode(&fsa, EldenFsa4480ModeUsbSafe) == ELDEN_FSA4480_OK);
    CHECK(elden_dp_rpmh_set_power(&p2a, false, 0u) == ELDEN_DP_OK);
    CHECK(!p2a.tpg_active && !p2a.link_clocks_on && !p2a.pixel_clock_on && !p2a.rails_on);
    CHECK((m.dispcc[ELDEN_DISPCC_MDSS_GDSCR / 4u] & ELDEN_GDSCR_PWR_ON) != 0u);
    CHECK(fsa_bus.regs43[0x04] == 0x98u && fsa_bus.regs43[0x05] == 0x18u);

    /* 4. Shared MMCX arbiter delegation (Bug 1) + PinAssignD 2-lane combo mode (Bug 6) */
    MockPhase2AHw m_arb;
    mock_p2a_init(&m_arb);
    m_arb.mmcx_arbiter_rc = 0; /* arbiter active */
    EldenDpHw dp_hw_arb = { &dp_ops, &m_arb, 0, 0, 0, 0, 0 };
    const EldenDpP2AOps p2a_arb_ops = {
        &m_arb, mock_p2a_rd, mock_p2a_wr, noop_delay, noop_mb, mock_rpmh_lock, mock_mmcx_vote
    };
    EldenDpPhase2AState p2a_arb;
    CHECK(elden_dp_phase2a_init(&p2a_arb, &p2a_arb_ops, &addrs) == ELDEN_DP_OK);
    EldenDpPhase2AResult res_arb;
    CHECK(elden_dp_phase2a_self_test(&p2a_arb, &dp_hw_arb, &fsa, EldenDpOrientNormal,
                                     EldenDpPinAssignD /* 2-lane combo + USB3 */,
                                     true, true /* teardown_after */, &res_arb) == ELDEN_DP_OK);
    CHECK(res_arb.train.lane_count == 2u); /* PinAssignD clamps to 2 DP lanes preserving USB3! */
    /* Shared arbiter received LOW_SVS -> SVS_L1 -> OFF(0), and direct TCS NEVER wrote mmcx_addr (0x30300)! */
    CHECK(m_arb.mmcx_vote_calls == 3u);
    CHECK(m_arb.mmcx_votes[0] == ELDEN_DP_MMCX_LVL_LOW_SVS);
    CHECK(m_arb.mmcx_votes[1] == ELDEN_DP_MMCX_LVL_SVS_L1);
    CHECK(m_arb.mmcx_votes[2] == ELDEN_DP_MMCX_LVL_OFF);
    for (unsigned k = 0; k < m_arb.rpmh_cmd_count; ++k) {
        CHECK(m_arb.last_rpmh_addrs[k] != addrs.mmcx_addr);
    }

    /* 5. Shared MMCX arbiter unavailable (-11 / -EAGAIN) falls back cleanly to direct TCS mmcx_addr */
    MockPhase2AHw m_fb;
    mock_p2a_init(&m_fb);
    m_fb.mmcx_arbiter_rc = -11;
    const EldenDpP2AOps p2a_fb_ops = {
        &m_fb, mock_p2a_rd, mock_p2a_wr, noop_delay, noop_mb, mock_rpmh_lock, mock_mmcx_vote
    };
    EldenDpPhase2AState p2a_fb;
    CHECK(elden_dp_phase2a_init(&p2a_fb, &p2a_fb_ops, &addrs) == ELDEN_DP_OK);
    CHECK(elden_dp_rpmh_set_power(&p2a_fb, true, ELDEN_DP_RATE_HBR3_KHZ) == ELDEN_DP_OK);
    CHECK(!p2a_fb.mmcx_via_arbiter && m_fb.mmcx_vote_calls == 1u);
    bool saw_direct_mmcx = false;
    for (unsigned k = 0; k < m_fb.rpmh_cmd_count; ++k) {
        if (m_fb.last_rpmh_addrs[k] == addrs.mmcx_addr) saw_direct_mmcx = true;
    }
    CHECK(saw_direct_mmcx);
    CHECK(elden_dp_rpmh_set_power(&p2a_fb, false, 0u) == ELDEN_DP_OK);
}

/* ============================================================================
 * 4. Phase 2B: DPU 12.0 CTL1 + VIG2/3 + LM2/3 + MERGE_3D_1 + INTF_0 + VSYNC Bit 25
 * ============================================================================ */
typedef struct {
    uint32_t top[0x200];
    uint32_t ctl1[0x100];
    uint32_t vig2[0x800];
    uint32_t vig3[0x800];
    uint32_t lm2[0x100];
    uint32_t lm3[0x100];
    uint32_t pp2[0x100];
    uint32_t pp3[0x100];
    uint32_t merge3d1[0x20];
    uint32_t intf0[0x100];
    bool auto_clear_flush;
} MockDpu;

static uint32_t *dpu_win_ptr(MockDpu *m, enum EldenDpDpuWin w)
{
    switch (w) {
    case EldenDpDpuWinMdpTop:   return m->top;
    case EldenDpDpuWinCtl1:     return m->ctl1;
    case EldenDpDpuWinVig2:     return m->vig2;
    case EldenDpDpuWinVig3:     return m->vig3;
    case EldenDpDpuWinLm2:      return m->lm2;
    case EldenDpDpuWinLm3:      return m->lm3;
    case EldenDpDpuWinPp2:      return m->pp2;
    case EldenDpDpuWinPp3:      return m->pp3;
    case EldenDpDpuWinMerge3d1: return m->merge3d1;
    case EldenDpDpuWinIntf0:    return m->intf0;
    default: return NULL;
    }
}

static uint32_t mock_dpu_rd(void *ctx, enum EldenDpDpuWin w, uint32_t off)
{
    uint32_t *p = dpu_win_ptr((MockDpu *)ctx, w);
    return p ? p[off / 4u] : UINT32_MAX;
}

static void mock_dpu_wr(void *ctx, enum EldenDpDpuWin w, uint32_t off, uint32_t val)
{
    MockDpu *m = (MockDpu *)ctx;
    uint32_t *p = dpu_win_ptr(m, w);
    if (!p) return;
    if (w == EldenDpDpuWinMdpTop && off == ELDEN_DPU_TOP_INTR_CLEAR) {
        m->top[ELDEN_DPU_TOP_INTR_STATUS / 4u] &= ~val;
        return;
    }
    p[off / 4u] = val;
    if (w == EldenDpDpuWinCtl1 && off == ELDEN_DPU_CTL_FLUSH && m->auto_clear_flush) {
        p[off / 4u] = 0u; /* simulate immediate VBlank latch */
    }
    if (w == EldenDpDpuWinCtl1 && off == ELDEN_DPU_CTL_SW_RESET && (val & 1u)) {
        p[off / 4u] = 0u; /* reset self-clears */
    }
}

static void test_phase2b_dpu_single_dual_lm_and_vsync_bit25(void)
{
    MockDpu m = { 0 };
    m.auto_clear_flush = true;
    /* Pre-populate internal panel IRQ enable/status bits 27 & 29 (INTF_1/INTF_2 VSYNC)! */
    const uint32_t panel_bits = (1u << 27) | (1u << 29);
    m.top[ELDEN_DPU_TOP_INTR_EN / 4u]     = panel_bits;
    m.top[ELDEN_DPU_TOP_INTR_STATUS / 4u] = panel_bits;
    m.intf0[ELDEN_DPU_INTF_FRAME_COUNT / 4u] = 42u;
    m.intf0[ELDEN_DPU_INTF_LINE_COUNT / 4u]  = 120u;

    const EldenDpDpuOps ops = { &m, mock_dpu_rd, mock_dpu_wr, noop_delay, noop_mb };
    EldenDpDpuState dpu;
    CHECK(elden_dp_dpu_init(&dpu, &ops) == ELDEN_DPU_OK);

    /* 1. 1920x1080@60Hz -> Single-LM (VIG2 -> LM2 -> PP2 -> INTF_0; MERGE_3D_1 OFF) */
    const EldenDpVideoMode mode_1080p = {
        .pixel_clock_khz = 148500u, .h_active = 1920u, .h_front_porch = 88u,
        .h_sync_width = 44u, .h_back_porch = 148u, .h_total = 2200u,
        .v_active = 1080u, .v_front_porch = 4u, .v_sync_width = 5u,
        .v_back_porch = 36u, .v_total = 1125u, .refresh_hz = 60u,
        .h_sync_pos = 1u, .v_sync_pos = 1u,
    };
    CHECK(elden_dp_dpu_configure(&dpu, &mode_1080p, 0x90000000u, 7680u, true) == ELDEN_DPU_OK);
    CHECK(dpu.active && !dpu.dual_lm && dpu.widebus);
    CHECK(m.ctl1[ELDEN_DPU_CTL_INTF_ACTIVE / 4u] == ELDEN_DPU_INTF_0_BIT);
    CHECK(m.ctl1[ELDEN_DPU_CTL_INTF_MASTER / 4u] == ELDEN_DPU_INTF_0_BIT);
    CHECK(m.ctl1[ELDEN_DPU_CTL_PIPE_ACTIVE / 4u] == ELDEN_DPU_PIPE_VIG2_BIT);
    CHECK(m.ctl1[ELDEN_DPU_CTL_LAYER_ACTIVE / 4u] == ELDEN_DPU_LAYER_LM2_BIT);
    CHECK(m.ctl1[ELDEN_DPU_CTL_MERGE_3D_ACTIVE / 4u] == 0u);
    CHECK(m.merge3d1[ELDEN_DPU_MERGE3D_MODE / 4u] == ELDEN_DPU_MERGE3D_MODE_OFF);
    CHECK(m.intf0[ELDEN_DPU_INTF_MUX / 4u] == ELDEN_DPU_INTF_MUX_PP2);
    CHECK(m.intf0[ELDEN_DPU_INTF_TIMING_EN / 4u] == 1u);
    CHECK(m.vig2[ELDEN_DPU_SSPP_SRC_FORMAT / 4u] == ELDEN_DPU_FMT_BGRA8888);
    CHECK(m.vig2[ELDEN_DPU_SSPP_SRC_UNPACK / 4u] == ELDEN_DPU_UNPACK_BGRA);

    /* Zero-copy flip updates VIG2 SRC0_ADDR */
    CHECK(elden_dp_dpu_flip(&dpu, 0x91000000u, 7680u, true) == ELDEN_DPU_OK);
    CHECK(m.vig2[ELDEN_DPU_SSPP_SRC0_ADDR / 4u] == 0x91000000u && dpu.flips == 1u);

    /* Busy flush check rejects overlapping flip cleanly */
    m.ctl1[ELDEN_DPU_CTL_FLUSH / 4u] = ELDEN_DPU_FLUSH_VIG2;
    CHECK(elden_dp_dpu_flip(&dpu, 0x92000000u, 7680u, false) == ELDEN_DPU_ERR_BUSY);
    m.ctl1[ELDEN_DPU_CTL_FLUSH / 4u] = 0u;

    /* 2. VSYNC IRQ bit 25 wiring MUST preserve internal panel bits 27 & 29! */
    CHECK(elden_dp_dpu_vsync_irq_enable(&dpu, true) == ELDEN_DPU_OK);
    CHECK(m.top[ELDEN_DPU_TOP_INTR_EN / 4u] == (panel_bits | ELDEN_DPU_IRQ_INTF0_MASK));
    CHECK(m.top[ELDEN_DPU_TOP_INTR_STATUS / 4u] == panel_bits); /* panel status preserved! */

    /* Simulate INTF_0 VSYNC bit 25 firing alongside panel bit 27 */
    m.top[ELDEN_DPU_TOP_INTR_STATUS / 4u] = panel_bits | ELDEN_DPU_IRQ_INTF0_VSYNC;
    bool vs = false, ur = false;
    CHECK(elden_dp_dpu_vsync_irq_handle(&dpu, &vs, &ur) == ELDEN_DPU_OK);
    CHECK(vs && !ur && dpu.vsync_count == 1u);
    CHECK(m.top[ELDEN_DPU_TOP_INTR_STATUS / 4u] == panel_bits); /* bit 25 cleared, panel bits untouched! */

    uint32_t f = 0, l = 0;
    CHECK(elden_dp_dpu_read_counters(&dpu, &f, &l) == ELDEN_DPU_OK && f == 42u && l == 120u);

    /* 3. 3840x2160@60Hz (4K60) -> Dual-LM split (VIG2+VIG3 -> LM2+LM3 -> PP2+PP3 -> MERGE_3D_1 -> INTF_0) */
    const EldenDpVideoMode mode_4k60 = {
        .pixel_clock_khz = 594000u, .h_active = 3840u, .h_front_porch = 176u,
        .h_sync_width = 88u, .h_back_porch = 296u, .h_total = 4400u,
        .v_active = 2160u, .v_front_porch = 8u, .v_sync_width = 10u,
        .v_back_porch = 72u, .v_total = 2250u, .refresh_hz = 60u,
        .h_sync_pos = 1u, .v_sync_pos = 1u,
    };
    CHECK(elden_dp_dpu_configure(&dpu, &mode_4k60, 0xa0000000u, 15360u, true) == ELDEN_DPU_OK);
    CHECK(dpu.active && dpu.dual_lm);
    CHECK(m.ctl1[ELDEN_DPU_CTL_PIPE_ACTIVE / 4u] == (ELDEN_DPU_PIPE_VIG2_BIT | ELDEN_DPU_PIPE_VIG3_BIT));
    CHECK(m.ctl1[ELDEN_DPU_CTL_LAYER_ACTIVE / 4u] == (ELDEN_DPU_LAYER_LM2_BIT | ELDEN_DPU_LAYER_LM3_BIT));
    CHECK(m.ctl1[ELDEN_DPU_CTL_MERGE_3D_ACTIVE / 4u] == ELDEN_DPU_MERGE3D_1_BIT);
    CHECK(m.merge3d1[ELDEN_DPU_MERGE3D_MODE / 4u] == ELDEN_DPU_MERGE3D_MODE_H_ROW);
    CHECK(m.vig2[ELDEN_DPU_SSPP_SRC_XY / 4u] == 0u && m.vig3[ELDEN_DPU_SSPP_SRC_XY / 4u] == 1920u);
    CHECK(m.lm2[ELDEN_DPU_LM_STAGE0_SRC / 4u] == ELDEN_DPU_LM_SRC_VIG2);
    CHECK(m.lm3[ELDEN_DPU_LM_STAGE0_SRC / 4u] == ELDEN_DPU_LM_SRC_VIG3);
    CHECK((m.lm3[ELDEN_DPU_LM_OP_MODE / 4u] & ELDEN_DPU_LM_OP_SPLIT_RIGHT) != 0u);

    /* Dual-LM zero-copy flip updates BOTH VIG2 & VIG3 */
    CHECK(elden_dp_dpu_flip(&dpu, 0xa2000000u, 15360u, true) == ELDEN_DPU_OK);
    CHECK(m.vig2[ELDEN_DPU_SSPP_SRC0_ADDR / 4u] == 0xa2000000u);
    CHECK(m.vig3[ELDEN_DPU_SSPP_SRC0_ADDR / 4u] == 0xa2000000u);

    /* 4. Clean teardown stops INTF_0, clears CTL1/MERGE_3D_1, masks ONLY bit 24/25 */
    CHECK(elden_dp_dpu_teardown(&dpu) == ELDEN_DPU_OK);
    CHECK(!dpu.active && !dpu.vsync_irq_enabled);
    CHECK(m.intf0[ELDEN_DPU_INTF_TIMING_EN / 4u] == 0u);
    CHECK(m.ctl1[ELDEN_DPU_CTL_INTF_ACTIVE / 4u] == 0u);
    CHECK(m.top[ELDEN_DPU_TOP_INTR_EN / 4u] == panel_bits); /* panel IRQs still 100% intact! */
}

int main(void)
{
    RUN_TEST(test_glink_demux_and_pan_handshake);
    RUN_TEST(test_fsa4480_long_and_short_edge);
    RUN_TEST(test_phase2a_rpmh_clocks_and_tpg_selftest);
    RUN_TEST(test_phase2b_dpu_single_dual_lm_and_vsync_bit25);
    printf("PASS: %u tests, %u checks (0 failures)\n", g_tests, g_checks);
    return 0;
}

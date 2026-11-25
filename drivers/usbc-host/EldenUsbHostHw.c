/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C Host OTG (DWC3 + xHCI + GPIO 29 Mux + PTN3222DUK) Phase 1 HW implementation.
 *
 * Pure freestanding C11: zero heap allocations, zero static mutable globals, bounded polls everywhere. */
#include "EldenUsbHostHw.h"
#include <string.h>

/* GENI I2C M_IRQ / CMD constants (verified against backlight/GeniI2c.h). */
#define GENI_M_CMD_DONE       (1u << 0)
#define GENI_M_CMD_OVERRUN    (1u << 1)
#define GENI_M_ILLEGAL_CMD    (1u << 2)
#define GENI_M_CMD_FAILURE    (1u << 3)
#define GENI_M_CMD_CANCEL     (1u << 4)
#define GENI_M_CMD_ABORT      (1u << 5)
#define GENI_M_RX_IRQ         (1u << 7)
#define GENI_M_GP_IRQ         (0x3fu << 9)
#define GENI_M_RX_WATERMARK   (1u << 26)
#define GENI_M_RX_LAST        (1u << 27)
#define GENI_M_TX_WATERMARK   (1u << 30)
#define GENI_M_ERRORS         (GENI_M_CMD_OVERRUN | GENI_M_ILLEGAL_CMD | GENI_M_CMD_FAILURE | GENI_M_GP_IRQ)
#define GENI_M_IRQ_WANTED     (GENI_M_CMD_DONE | GENI_M_ERRORS | GENI_M_CMD_CANCEL | GENI_M_CMD_ABORT | GENI_M_TX_WATERMARK)
#define GENI_M_IRQ_OWNED      (GENI_M_IRQ_WANTED | GENI_M_RX_IRQ | GENI_M_RX_WATERMARK | GENI_M_RX_LAST)
#define GENI_CMD_CTRL_ABORT   (1u << 1)
#define GENI_CMD_CTRL_CANCEL  (1u << 2)
#define GENI_OP_WRITE         1u
#define GENI_OP_READ          2u
#define GENI_STOP_STRETCH     (1u << 2)

/* ---------------- Low-level MMIO wrappers ---------------- */
static uint32_t rd32(const EldenUsbHostHw *hw, enum EldenUsbHostWin win, uint32_t off)
{
    return hw->io.read32(hw->io.ctx, win, off);
}

static void wr32(const EldenUsbHostHw *hw, enum EldenUsbHostWin win, uint32_t off, uint32_t val)
{
    hw->io.write32(hw->io.ctx, win, off, val);
}

static void udelay(const EldenUsbHostHw *hw, unsigned us)
{
    hw->io.delay_us(hw->io.ctx, us);
}

static void mb(const EldenUsbHostHw *hw)
{
    if (hw->io.barrier) hw->io.barrier(hw->io.ctx);
}

/* SM8750 DWC3 write-64-hi-lo-quirk: write high 32-bit word BEFORE low 32-bit word. */
static void xhci_wr64_hilo(const EldenUsbHostHw *hw, uint32_t off, uint64_t val)
{
    wr32(hw, EldenUsbHostWinDwc3, off + 4u, (uint32_t)(val >> 32));
    mb(hw);
    wr32(hw, EldenUsbHostWinDwc3, off, (uint32_t)(val & 0xffffffffu));
    mb(hw);
}

static uint64_t xhci_rd64(const EldenUsbHostHw *hw, uint32_t off)
{
    const uint64_t lo = (uint64_t)rd32(hw, EldenUsbHostWinDwc3, off);
    const uint64_t hi = (uint64_t)rd32(hw, EldenUsbHostWinDwc3, off + 4u);
    return lo | (hi << 32);
}

static bool cbcr_running(uint32_t v, bool hw_ctl_ok)
{
    if (v == UINT32_MAX) return false;
    return !(v & ELDEN_USBH_CBCR_CLK_OFF) || (hw_ctl_ok && (v & ELDEN_USBH_CBCR_HW_CTL));
}

/* ---------------- Initialization & Policy ---------------- */
int elden_usbh_init(EldenUsbHostHw *hw, const EldenUsbHostIo *io)
{
    if (!hw || !io || !io->read32 || !io->write32 || !io->delay_us) {
        return ELDEN_USBH_ERR_INVAL;
    }
    memset(hw, 0, sizeof(*hw));
    hw->io = *io;
    return ELDEN_USBH_OK;
}

enum EldenUsbHostAction elden_usbh_policy_evaluate(unsigned host_mode, bool usb_early_active)
{
    if (host_mode == 0u) return EldenUsbHostActionInert;
    if (host_mode == 1u) return EldenUsbHostActionSurveyOnly;
    if (host_mode == 2u) return EldenUsbHostActionActiveBringup;
    /* Any other active mode (>= 3) refuses to disturb an active ELDEN-XNU gadget console. */
    return usb_early_active ? EldenUsbHostActionRefusedGadgetActive : EldenUsbHostActionActiveBringup;
}

bool elden_usbh_dwc3_id_valid(uint32_t snpsid)
{
    if (snpsid == 0u || snpsid == UINT32_MAX) return false;
    const uint32_t ip = snpsid >> 16;
    return ip == ELDEN_DWC3_IP_DWC3 || ip == ELDEN_DWC3_IP_DWC31;
}

/* ---------------- DWC3 + QSCRATCH Survey & Host Mode ---------------- */
int elden_usbh_dwc3_survey(const EldenUsbHostHw *hw, EldenDwc3Survey *out)
{
    if (!hw || !out || !hw->io.read32) return ELDEN_USBH_ERR_INVAL;
    memset(out, 0, sizeof(*out));

    out->gdscr          = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_USB30_GDSCR);
    out->master_cbcr    = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_USB30_MASTER);
    out->mock_utmi_cbcr = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_USB30_MOCK_UTMI);
    out->sleep_cbcr     = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_USB30_SLEEP);
    out->cfg_noc_cbcr   = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_USB30_CFG_NOC);
    out->aggre_axi_cbcr = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_USB30_AGGRE_AXI);

    out->power_on = (out->gdscr != UINT32_MAX) &&
                    ((out->gdscr & ELDEN_USBH_GDSCR_PWR_ON) != 0u) &&
                    ((out->gdscr & ELDEN_USBH_GDSCR_SW_COLLAPSE) == 0u);
    out->core_clocks_on = cbcr_running(out->master_cbcr, false) &&
                          cbcr_running(out->cfg_noc_cbcr, false) &&
                          cbcr_running(out->aggre_axi_cbcr, false);

    if (!out->power_on || !out->core_clocks_on) {
        return ELDEN_USBH_ERR_NODEV;
    }

    out->snpsid        = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GSNPSID);
    out->id_valid      = elden_usbh_dwc3_id_valid(out->snpsid);
    if (!out->id_valid) return ELDEN_USBH_ERR_NODEV;

    out->ver_number    = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_VER_NUMBER);
    out->ver_type      = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_VER_TYPE);
    out->gctl          = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GCTL);
    out->gsts          = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GSTS);
    out->ghwparams0    = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GHWPARAMS0);
    out->ghwparams1    = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GHWPARAMS1);
    out->gusb2phycfg0  = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GUSB2PHYCFG0);
    out->gusb3pipectl0 = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GUSB3PIPECTL0);
    out->dctl          = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_DCTL);
    out->dsts          = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_DSTS);
    out->prtcapdir     = (out->gctl & ELDEN_DWC3_GCTL_PRTCAP_MASK) >> ELDEN_DWC3_GCTL_PRTCAP_SHIFT;

    out->qs_general_cfg   = rd32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_GENERAL_CFG);
    out->qs_hs_phy_ctrl   = rd32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_HS_PHY_CTRL);
    out->qs_ss_phy_ctrl   = rd32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_SS_PHY_CTRL);
    out->qs_pwr_evnt_stat = rd32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_PWR_EVNT_STAT);
    return ELDEN_USBH_OK;
}

int elden_usbh_qscratch_configure_host(EldenUsbHostHw *hw)
{
    if (!hw || !hw->io.read32 || !hw->io.write32) return ELDEN_USBH_ERR_INVAL;

    const uint32_t gen = rd32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_GENERAL_CFG);
    const uint32_t hs  = rd32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_HS_PHY_CTRL);
    const uint32_t ss  = rd32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_SS_PHY_CTRL);
    if (gen == UINT32_MAX || hs == UINT32_MAX || ss == UINT32_MAX) {
        return ELDEN_USBH_ERR_IO;
    }

    if (!hw->qscratch_modified) {
        hw->saved_qs_general_cfg = gen;
        hw->saved_qs_hs_phy_ctrl = hs;
        hw->saved_qs_ss_phy_ctrl = ss;
        hw->qscratch_modified = true;
    }

    /* Host mode clears device-mode VBUS/session overrides (dwc3-qcom host role). */
    const uint32_t hs_mask = ELDEN_QSCRATCH_HS_UTMI_OTG_VBUS_VALID | ELDEN_QSCRATCH_HS_SW_SESSVLD_SEL;
    const uint32_t hs_next = hs & ~hs_mask;
    const uint32_t ss_next = ss & ~ELDEN_QSCRATCH_SS_LANE0_PWR_PRESENT;
    const uint32_t gen_next = gen & ~ELDEN_QSCRATCH_GEN_PIPE_UTMI_CLK_DIS;

    wr32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_HS_PHY_CTRL, hs_next);
    wr32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_SS_PHY_CTRL, ss_next);
    wr32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_GENERAL_CFG, gen_next);
    mb(hw);

    if ((rd32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_HS_PHY_CTRL) & hs_mask) != 0u ||
        (rd32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_SS_PHY_CTRL) & ELDEN_QSCRATCH_SS_LANE0_PWR_PRESENT) != 0u) {
        return ELDEN_USBH_ERR_IO;
    }
    return ELDEN_USBH_OK;
}

static int dwc3_apply_role(EldenUsbHostHw *hw, uint32_t prtcap, bool force_soft_reset)
{
    const uint32_t snpsid = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GSNPSID);
    if (!elden_usbh_dwc3_id_valid(snpsid)) return ELDEN_USBH_ERR_NODEV;

    const uint32_t ip = snpsid >> 16;
    const uint32_t ver = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_VER_NUMBER);
    const bool need_reset = force_soft_reset ||
                            (ip == ELDEN_DWC3_IP_DWC3) ||
                            (ip == ELDEN_DWC3_IP_DWC31 && ver < ELDEN_DWC31_VER_190A);

    uint32_t gctl = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GCTL);
    if (gctl == UINT32_MAX) return ELDEN_USBH_ERR_IO;

    if (need_reset) {
        wr32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GCTL, gctl | ELDEN_DWC3_GCTL_CORESOFTRESET);
        mb(hw);
        udelay(hw, 1000u);
        gctl = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GCTL);
        wr32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GCTL, gctl & ~ELDEN_DWC3_GCTL_CORESOFTRESET);
        mb(hw);
        udelay(hw, 100u);
        gctl = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GCTL);
        if (gctl == UINT32_MAX || (gctl & ELDEN_DWC3_GCTL_CORESOFTRESET) != 0u) {
            return ELDEN_USBH_ERR_TIMEOUT;
        }
    }

    const uint32_t next_gctl = (gctl & ~ELDEN_DWC3_GCTL_PRTCAP_MASK) |
                               ((prtcap & 3u) << ELDEN_DWC3_GCTL_PRTCAP_SHIFT);
    wr32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GCTL, next_gctl);
    mb(hw);

    /* Apply verified sm8750.dtsi PHY quirks: dis_u2_susphy, dis_enblslpm, dis_u3_susphy. */
    const uint32_t u2 = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GUSB2PHYCFG0);
    const uint32_t u3 = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GUSB3PIPECTL0);
    wr32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GUSB2PHYCFG0,
         u2 & ~(ELDEN_DWC3_GUSB2PHYCFG_SUSPHY | ELDEN_DWC3_GUSB2PHYCFG_ENBLSLPM));
    wr32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GUSB3PIPECTL0,
         u3 & ~ELDEN_DWC3_GUSB3PIPECTL_SUSPHY);
    mb(hw);

    const uint32_t rb = rd32(hw, EldenUsbHostWinDwc3, ELDEN_DWC3_GCTL);
    if (((rb & ELDEN_DWC3_GCTL_PRTCAP_MASK) >> ELDEN_DWC3_GCTL_PRTCAP_SHIFT) != (prtcap & 3u)) {
        return ELDEN_USBH_ERR_IO;
    }
    return ELDEN_USBH_OK;
}

int elden_usbh_dwc3_set_host_mode(EldenUsbHostHw *hw, bool force_soft_reset)
{
    if (!hw || !hw->io.read32 || !hw->io.write32 || !hw->io.delay_us) return ELDEN_USBH_ERR_INVAL;

    EldenDwc3Survey sv;
    int rc = elden_usbh_dwc3_survey(hw, &sv);
    if (rc != ELDEN_USBH_OK) return rc;

    if (!hw->host_mode_active) {
        hw->saved_gctl = sv.gctl;
        hw->saved_gusb2phycfg0 = sv.gusb2phycfg0;
        hw->saved_gusb3pipectl0 = sv.gusb3pipectl0;
        hw->saved_prtcapdir = sv.prtcapdir;
    }

    rc = elden_usbh_qscratch_configure_host(hw);
    if (rc != ELDEN_USBH_OK) return rc;

    rc = dwc3_apply_role(hw, ELDEN_DWC3_PRTCAP_HOST, force_soft_reset);
    if (rc != ELDEN_USBH_OK) return rc;

    hw->host_mode_active = true;
    return ELDEN_USBH_OK;
}

/* ---------------- TLMM GPIO 29 2:1 HS Port Mux ---------------- */
static int tlmm_configure_pin(const EldenUsbHostHw *hw, enum EldenUsbHostWin win,
                              uint8_t func, uint8_t drive_ma, uint8_t pull,
                              bool output, bool out_high, bool i2c_pull)
{
    const uint32_t before = rd32(hw, win, ELDEN_USBH_TLMM_CFG);
    if (before == UINT32_MAX) return ELDEN_USBH_ERR_IO;

    const uint32_t drive = (drive_ma >= 2u && drive_ma <= 16u) ? ((uint32_t)drive_ma / 2u - 1u) : 0u;
    uint32_t ctl = (before & ~ELDEN_USBH_TLMM_OWNED_MASK) |
                   ((uint32_t)pull & 3u) |
                   (((uint32_t)func & 0xfu) << ELDEN_USBH_TLMM_FUNC_SHIFT) |
                   (drive << ELDEN_USBH_TLMM_DRIVE_SHIFT);
    if (output) ctl |= ELDEN_USBH_TLMM_OE;
    if (before & ELDEN_USBH_TLMM_EGPIO_PRESENT) {
        ctl |= ELDEN_USBH_TLMM_EGPIO_PRESENT | ELDEN_USBH_TLMM_EGPIO_ENABLE;
    }
    if (i2c_pull) ctl |= ELDEN_USBH_TLMM_I2C_PULL;

    /* Set output level BEFORE asserting OE to prevent mux glitch. */
    if (output) {
        wr32(hw, win, ELDEN_USBH_TLMM_IN_OUT, out_high ? ELDEN_USBH_TLMM_IO_OUT : 0u);
        mb(hw);
    }
    wr32(hw, win, ELDEN_USBH_TLMM_CFG, ctl);
    mb(hw);

    const uint32_t after = rd32(hw, win, ELDEN_USBH_TLMM_CFG);
    const uint32_t check = ELDEN_USBH_TLMM_OWNED_MASK &
                           ~(ELDEN_USBH_TLMM_EGPIO_PRESENT | ELDEN_USBH_TLMM_I2C_PULL);
    return ((after & check) == (ctl & check)) ? ELDEN_USBH_OK : ELDEN_USBH_ERR_IO;
}

int elden_usbh_mux_read(const EldenUsbHostHw *hw, EldenUsbMuxState *out)
{
    if (!hw || !out || !hw->io.read32) return ELDEN_USBH_ERR_INVAL;
    memset(out, 0, sizeof(*out));

    const uint32_t cfg = rd32(hw, EldenUsbHostWinTlmmMux, ELDEN_USBH_TLMM_CFG);
    const uint32_t io  = rd32(hw, EldenUsbHostWinTlmmMux, ELDEN_USBH_TLMM_IN_OUT);
    if (cfg == UINT32_MAX || io == UINT32_MAX) return ELDEN_USBH_ERR_IO;

    out->cfg_reg = cfg;
    out->in_out_reg = io;
    out->oe_driven = (cfg & ELDEN_USBH_TLMM_OE) != 0u;
    out->level = out->oe_driven ? ((io & ELDEN_USBH_TLMM_IO_OUT) ? 1u : 0u)
                                : ((io & ELDEN_USBH_TLMM_IO_IN)  ? 1u : 0u);
    out->port = (out->level != 0u) ? EldenUsbPortShortEdge : EldenUsbPortLongEdge;
    return ELDEN_USBH_OK;
}

int elden_usbh_mux_select(EldenUsbHostHw *hw, enum EldenUsbPort port)
{
    if (!hw || (port != EldenUsbPortLongEdge && port != EldenUsbPortShortEdge)) {
        return ELDEN_USBH_ERR_INVAL;
    }
    if (!hw->mux_modified) {
        const uint32_t cfg = rd32(hw, EldenUsbHostWinTlmmMux, ELDEN_USBH_TLMM_CFG);
        const uint32_t io  = rd32(hw, EldenUsbHostWinTlmmMux, ELDEN_USBH_TLMM_IN_OUT);
        if (cfg == UINT32_MAX || io == UINT32_MAX) return ELDEN_USBH_ERR_IO;
        hw->saved_mux_cfg = cfg;
        hw->saved_mux_io  = io;
    }

    const bool high = (port == EldenUsbPortShortEdge);
    int rc = tlmm_configure_pin(hw, EldenUsbHostWinTlmmMux,
                                0u, 2u, ELDEN_USBH_TLMM_PULL_DOWN,
                                true, high, false);
    if (rc != ELDEN_USBH_OK) return rc;

    hw->mux_modified = true;
    const uint32_t io_rb = rd32(hw, EldenUsbHostWinTlmmMux, ELDEN_USBH_TLMM_IN_OUT);
    const bool got_high = (io_rb & ELDEN_USBH_TLMM_IO_OUT) != 0u;
    return (got_high == high) ? ELDEN_USBH_OK : ELDEN_USBH_ERR_IO;
}

/* ---------------- GENI I2C5 (qupv3_se5_i2c @ 0x00a94000) & PTN3222DUK ---------------- */
static void geni_abort_if_busy(const EldenUsbHostHw *hw)
{
    if (rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_STATUS) & 1u) {
        wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
        for (unsigned n = 0; n < 100u && (rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_STATUS) & 1u); ++n) {
            udelay(hw, 10u);
        }
        wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_CLEAR, 0xffffffffu);
    }
}

int elden_usbh_i2c5_init(EldenUsbHostHw *hw)
{
    if (!hw || !hw->io.read32 || !hw->io.write32 || !hw->io.delay_us || !hw->io.gcc_lock) {
        return ELDEN_USBH_ERR_INVAL;
    }
    if (hw->i2c5_ready) return ELDEN_USBH_OK;

    /* 1. Ensure gcc_qupv3_wrap1_s5_clk_src (0x18518) is at 19.2 MHz BI_TCXO bypass if misconfigured. */
    const uint32_t rcg_cmd = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_S5_RCG_CMD);
    const uint32_t rcg_cfg = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_S5_RCG_CFG);
    if (rcg_cmd == UINT32_MAX || rcg_cfg == UINT32_MAX) return ELDEN_USBH_ERR_IO;
    if ((rcg_cfg & 0x371fu) > 1u) {
        wr32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_S5_RCG_CMD, rcg_cmd | 2u);
        wr32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_S5_RCG_CFG, rcg_cfg & ~0x371fu);
        wr32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_S5_RCG_CMD,
             rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_S5_RCG_CMD) | 1u);
        unsigned n = 0;
        while ((rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_S5_RCG_CMD) & 1u) && n++ < 200u) {
            udelay(hw, 10u);
        }
        wr32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_S5_RCG_CMD,
             rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_S5_RCG_CMD) & ~2u);
        if (n >= 200u) return ELDEN_USBH_ERR_TIMEOUT;
    }

    /* 2. Vote GCC 0x52008: Wrap1 common (BIT 18..21) + SE5 (BIT 27) under sm8750_gcc_vote_owner. */
    if (hw->io.gcc_lock(hw->io.ctx, true) != 0) return ELDEN_USBH_ERR_BUSY;
    const uint32_t live = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_VOTE);
    if (live == UINT32_MAX) {
        (void)hw->io.gcc_lock(hw->io.ctx, false);
        return ELDEN_USBH_ERR_IO;
    }
    const uint32_t want = ELDEN_USBH_GCC_WRAP1_COMMON | ELDEN_USBH_GCC_WRAP1_SE5_BIT;
    hw->i2c5_added_votes = want & ~live;
    const uint32_t next = live | want;
    if (next != live) {
        wr32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_VOTE, next);
        mb(hw);
    }
    const bool vote_ok = (rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_VOTE) == next);
    const int uerr = hw->io.gcc_lock(hw->io.ctx, false);
    if (!vote_ok || uerr != 0) {
        hw->i2c5_added_votes = 0;
        return ELDEN_USBH_ERR_IO;
    }
    hw->i2c5_clocks_on = true;

    /* 3. Poll Wrap1 AHB/Core/SE5 branches until running (bounded 20 ms each). */
    static const struct { uint32_t reg; bool hw_ctl; } kBranches[5] = {
        { ELDEN_USBH_GCC_WRAP1_HALT_MAHB, true  },
        { ELDEN_USBH_GCC_WRAP1_HALT_SAHB, true  },
        { ELDEN_USBH_GCC_WRAP1_HALT_CORE, false },
        { ELDEN_USBH_GCC_WRAP1_HALT_C2X,  false },
        { ELDEN_USBH_GCC_WRAP1_HALT_S5,   false },
    };
    for (unsigned i = 0; i < 5u; ++i) {
        bool up = false;
        for (unsigned n = 0; n < 2000u; ++n) {
            if (cbcr_running(rd32(hw, EldenUsbHostWinGcc, kBranches[i].reg), kBranches[i].hw_ctl)) {
                up = true;
                break;
            }
            udelay(hw, 10u);
        }
        if (!up) {
            (void)elden_usbh_i2c5_release(hw);
            return ELDEN_USBH_ERR_TIMEOUT;
        }
    }

    /* 4. Configure I2C5 pins: GPIO 52 (SDA), GPIO 53 (SCL), func 1 (qup1_se5), 2 mA, pull-up. */
    if (tlmm_configure_pin(hw, EldenUsbHostWinI2c5Sda, 1u, 2u, ELDEN_USBH_TLMM_PULL_UP, false, false, true) != ELDEN_USBH_OK ||
        tlmm_configure_pin(hw, EldenUsbHostWinI2c5Scl, 1u, 2u, ELDEN_USBH_TLMM_PULL_UP, false, false, true) != ELDEN_USBH_OK) {
        (void)elden_usbh_i2c5_release(hw);
        return ELDEN_USBH_ERR_IO;
    }

    /* 5. Verify GENI I2C firmware on SE5 and configure FIFO poll mode (GIC SPI 358 stays masked). */
    hw->i2c5_se_fw = rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_FW_REVISION);
    if (((hw->i2c5_se_fw >> 8) & 0xffu) != ELDEN_GENI_PROTO_I2C ||
        (rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_IF_DISABLE) & 1u) != 0u) {
        (void)elden_usbh_i2c5_release(hw);
        return ELDEN_USBH_ERR_NODEV;
    }

    geni_abort_if_busy(hw);
    if ((rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_CLK_CFG) & 1u) == 0u ||
        rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_SCL_COUNTERS) == 0u) {
        wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_CGC_CTRL,
             rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_CGC_CTRL) | 0x7fu);
        wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_DMA_GENERAL_CFG,
             rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_DMA_GENERAL_CFG) | 0xfu);
        wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_OUTPUT_CTRL, 0x7fu);
        wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_FORCE_DEFAULT, 1u);
        wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_GSI_EVENT_EN, 0u);
        wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_CLK_SEL, 0u);
        wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_CLK_CFG, ELDEN_GENI_I2C_CLK_400K);
        wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_SCL_COUNTERS, ELDEN_GENI_I2C_SCL_400K);
    }

    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_DMA_MODE, 0u);
    /* 8-bit words, 4 per FIFO word, LSB first (matches GeniI2c.c). */
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_TX_PACK0, 0x7f8feu);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_TX_PACK1, 0xffefeu);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_RX_PACK0, 0x7f8feu);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_RX_PACK1, 0xffefeu);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_BYTE_GRAN, 0u);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_TX_WATERMARK, 0u);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_SE_IRQ_EN, 0u); /* poll mode: keep SPI masked */
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_EN, GENI_M_IRQ_WANTED);
    mb(hw);

    hw->i2c5_ready = true;
    return ELDEN_USBH_OK;
}

int elden_usbh_i2c5_release(EldenUsbHostHw *hw)
{
    if (!hw || !hw->i2c5_clocks_on) return ELDEN_USBH_OK;
    hw->i2c5_ready = false;
    hw->i2c5_clocks_on = false;
    if (!hw->i2c5_added_votes) return ELDEN_USBH_OK;

    if (hw->io.gcc_lock(hw->io.ctx, true) != 0) return ELDEN_USBH_ERR_BUSY;
    const uint32_t live = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_VOTE);
    const uint32_t s7   = rd32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_S7_VOTE);
    uint32_t drop = hw->i2c5_added_votes;
    if (live != UINT32_MAX) {
        /* NEVER drop Wrap1 common clocks while Touch SPI4 (BIT 26), Haptics I2C6 (BIT 28), or any sibling is voted! */
        const bool sibling_active = ((live & ELDEN_USBH_GCC_WRAP1_SIBLINGS) != 0u) ||
                                    (s7 != UINT32_MAX && (s7 & ELDEN_USBH_GCC_WRAP1_S7_BIT) != 0u);
        if (sibling_active) drop &= ~ELDEN_USBH_GCC_WRAP1_COMMON;
        const uint32_t next = live & ~drop;
        if (next != live) {
            wr32(hw, EldenUsbHostWinGcc, ELDEN_USBH_GCC_WRAP1_VOTE, next);
            mb(hw);
        }
    }
    hw->i2c5_added_votes = 0;
    return hw->io.gcc_lock(hw->io.ctx, false) == 0 ? ELDEN_USBH_OK : ELDEN_USBH_ERR_IO;
}

static int geni_poll_cancel_abort(EldenUsbHostHw *hw)
{
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_TX_WATERMARK, 0u);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_CMD_CTRL, GENI_CMD_CTRL_CANCEL);
    for (unsigned n = 0; n < 200u; ++n) {
        uint32_t st = rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_STATUS);
        if (st != UINT32_MAX && st) {
            wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_CLEAR, st);
            if (st & GENI_M_CMD_CANCEL) return ELDEN_USBH_ERR_TIMEOUT;
        }
        udelay(hw, 10u);
    }
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
    for (unsigned n = 0; n < 200u; ++n) {
        uint32_t st = rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_STATUS);
        if (st != UINT32_MAX && st) {
            wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_CLEAR, st);
            if (st & GENI_M_CMD_ABORT) break;
        }
        udelay(hw, 10u);
    }
    return ELDEN_USBH_ERR_TIMEOUT;
}

static int geni_i2c5_tx_phase(EldenUsbHostHw *hw, uint8_t addr, const uint8_t *bytes,
                              uint32_t len, bool hold_stop)
{
    uint32_t word = 0;
    for (uint32_t i = 0; i < len; ++i) {
        word |= ((uint32_t)bytes[i]) << (8u * i);
    }
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_TX_LEN, len);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_CMD0,
         (GENI_OP_WRITE << 27) | ((uint32_t)(addr & 0x7fu) << 9) |
         (hold_stop ? GENI_STOP_STRETCH : 0u));
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_TX_WATERMARK, 1u);
    mb(hw);

    bool pushed = false;
    for (unsigned n = 0; n < 1000u; ++n) {
        const uint32_t st = rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_STATUS);
        if (st == UINT32_MAX || (st & ~GENI_M_IRQ_OWNED) != 0u) {
            hw->i2c5_last_irq_status = st;
            hw->i2c5_ready = false;
            return ELDEN_USBH_ERR_IO;
        }
        if (st) wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_CLEAR, st);
        if (st & GENI_M_ERRORS) {
            hw->i2c5_last_irq_status = st;
            wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_TX_WATERMARK, 0u);
            geni_abort_if_busy(hw);
            return ELDEN_USBH_ERR_IO;
        }
        if (!pushed && (st & GENI_M_TX_WATERMARK)) {
            wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_TX_FIFO, word);
            wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_TX_WATERMARK, 0u);
            pushed = true;
        }
        if (st & GENI_M_CMD_DONE) {
            wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_TX_WATERMARK, 0u);
            return pushed ? ELDEN_USBH_OK : ELDEN_USBH_ERR_IO;
        }
        udelay(hw, 10u);
    }
    hw->i2c5_last_irq_status = rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_STATUS);
    return geni_poll_cancel_abort(hw);
}

int elden_usbh_i2c5_read_bytes(EldenUsbHostHw *hw, uint8_t addr, uint8_t reg, uint8_t *buf, uint32_t len)
{
    if (!hw || !buf || len == 0u || len > 4u) return ELDEN_USBH_ERR_INVAL;
    if (!hw->i2c5_ready) return ELDEN_USBH_ERR_NODEV;

    ++hw->i2c5_transfers;
    int rc = geni_i2c5_tx_phase(hw, addr, &reg, 1u, true);
    if (rc != ELDEN_USBH_OK) {
        ++hw->i2c5_failures;
        return rc;
    }

    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_RX_LEN, len);
    wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_CMD0,
         (GENI_OP_READ << 27) | ((uint32_t)(addr & 0x7fu) << 9));
    mb(hw);

    for (unsigned n = 0; n < 1000u; ++n) {
        const uint32_t st = rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_STATUS);
        if (st == UINT32_MAX || (st & ~GENI_M_IRQ_OWNED) != 0u) {
            hw->i2c5_last_irq_status = st;
            hw->i2c5_ready = false;
            ++hw->i2c5_failures;
            return ELDEN_USBH_ERR_IO;
        }
        if (st) wr32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_CLEAR, st);
        if (st & GENI_M_ERRORS) {
            hw->i2c5_last_irq_status = st;
            ++hw->i2c5_failures;
            geni_abort_if_busy(hw);
            return ELDEN_USBH_ERR_IO;
        }
        if (st & GENI_M_CMD_DONE) {
            if ((rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_RX_FIFO_STATUS) & 0x1ffffffu) == 0u) {
                ++hw->i2c5_failures;
                return ELDEN_USBH_ERR_IO;
            }
            const uint32_t rx = rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_RX_FIFO);
            for (uint32_t i = 0; i < len; ++i) {
                buf[i] = (uint8_t)((rx >> (8u * i)) & 0xffu);
            }
            return ELDEN_USBH_OK;
        }
        udelay(hw, 10u);
    }

    hw->i2c5_last_irq_status = rd32(hw, EldenUsbHostWinI2c5Se, ELDEN_GENI_M_IRQ_STATUS);
    ++hw->i2c5_failures;
    return geni_poll_cancel_abort(hw);
}

int elden_usbh_i2c5_write8(EldenUsbHostHw *hw, uint8_t addr, uint8_t reg, uint8_t val)
{
    if (!hw) return ELDEN_USBH_ERR_INVAL;
    if (!hw->i2c5_ready) return ELDEN_USBH_ERR_NODEV;

    ++hw->i2c5_transfers;
    const uint8_t bytes[2] = { reg, val };
    int rc = geni_i2c5_tx_phase(hw, addr, bytes, 2u, false);
    if (rc != ELDEN_USBH_OK) ++hw->i2c5_failures;
    return rc;
}

int elden_usbh_ptn3222_read_state(EldenUsbHostHw *hw, EldenPtn3222State *out)
{
    if (!hw || !out) return ELDEN_USBH_ERR_INVAL;
    memset(out, 0, sizeof(*out));

    int rc = elden_usbh_i2c5_read_bytes(hw, ELDEN_USBH_PTN3222_I2C_ADDR,
                                        ELDEN_PTN3222_REG_ID0, out->id_bytes, 3u);
    if (rc != ELDEN_USBH_OK) return rc;

    out->id24 = ((uint32_t)out->id_bytes[0] << 16) |
                ((uint32_t)out->id_bytes[1] << 8) |
                (uint32_t)out->id_bytes[2];
    out->id_valid = (out->id24 == ELDEN_PTN3222_EXPECTED_ID);
    if (!out->id_valid) return ELDEN_USBH_ERR_NODEV;

    rc = elden_usbh_i2c5_read_bytes(hw, ELDEN_USBH_PTN3222_I2C_ADDR, ELDEN_PTN3222_REG_TUNE_06, &out->tune_06, 1u);
    if (rc != ELDEN_USBH_OK) return rc;
    rc = elden_usbh_i2c5_read_bytes(hw, ELDEN_USBH_PTN3222_I2C_ADDR, ELDEN_PTN3222_REG_TUNE_07, &out->tune_07, 1u);
    if (rc != ELDEN_USBH_OK) return rc;
    rc = elden_usbh_i2c5_read_bytes(hw, ELDEN_USBH_PTN3222_I2C_ADDR, ELDEN_PTN3222_REG_TUNE_08, &out->tune_08, 1u);
    if (rc != ELDEN_USBH_OK) return rc;
    rc = elden_usbh_i2c5_read_bytes(hw, ELDEN_USBH_PTN3222_I2C_ADDR, ELDEN_PTN3222_REG_TUNE_0A, &out->tune_0a, 1u);
    return rc;
}

int elden_usbh_ptn3222_apply_long_edge_tuning(EldenUsbHostHw *hw)
{
    if (!hw) return ELDEN_USBH_ERR_INVAL;
    /* Lenovo TB322FC C1 long-edge tuning from sm8750-lenovo-elden.dts & board.toml. */
    static const struct { uint8_t reg; uint8_t val; } kTuning[4] = {
        { ELDEN_PTN3222_REG_TUNE_06, 0x40u },
        { ELDEN_PTN3222_REG_TUNE_07, 0x22u },
        { ELDEN_PTN3222_REG_TUNE_08, 0x65u },
        { ELDEN_PTN3222_REG_TUNE_0A, 0x03u },
    };
    for (unsigned i = 0; i < 4u; ++i) {
        int rc = elden_usbh_i2c5_write8(hw, ELDEN_USBH_PTN3222_I2C_ADDR, kTuning[i].reg, kTuning[i].val);
        if (rc != ELDEN_USBH_OK) return rc;
        uint8_t rb = 0;
        rc = elden_usbh_i2c5_read_bytes(hw, ELDEN_USBH_PTN3222_I2C_ADDR, kTuning[i].reg, &rb, 1u);
        if (rc != ELDEN_USBH_OK) return rc;
        if (rb != kTuning[i].val) return ELDEN_USBH_ERR_IO;
    }
    return ELDEN_USBH_OK;
}

/* ---------------- xHCI MMIO Operational Bring-Up ---------------- */
int elden_usbh_xhci_read_caps(EldenUsbHostHw *hw, EldenXhciCaps *out)
{
    if (!hw || !hw->io.read32) return ELDEN_USBH_ERR_INVAL;

    EldenXhciCaps c;
    memset(&c, 0, sizeof(c));

    const uint32_t cap0 = rd32(hw, EldenUsbHostWinDwc3, ELDEN_XHCI_CAP_CAPLENGTH_VER);
    if (cap0 == 0u || cap0 == UINT32_MAX) return ELDEN_USBH_ERR_NODEV;

    c.caplength  = (uint8_t)(cap0 & 0xffu);
    c.hciversion = (uint16_t)(cap0 >> 16);
    c.hcsparams1 = rd32(hw, EldenUsbHostWinDwc3, ELDEN_XHCI_CAP_HCSPARAMS1);
    c.hcsparams2 = rd32(hw, EldenUsbHostWinDwc3, ELDEN_XHCI_CAP_HCSPARAMS2);
    c.hcsparams3 = rd32(hw, EldenUsbHostWinDwc3, ELDEN_XHCI_CAP_HCSPARAMS3);
    c.hccparams1 = rd32(hw, EldenUsbHostWinDwc3, ELDEN_XHCI_CAP_HCCPARAMS1);
    c.dboff      = rd32(hw, EldenUsbHostWinDwc3, ELDEN_XHCI_CAP_DBOFF) & ~0x3u;
    c.rtsoff     = rd32(hw, EldenUsbHostWinDwc3, ELDEN_XHCI_CAP_RTSOFF) & ~0x1fu;

    c.max_slots = (uint8_t)(c.hcsparams1 & 0xffu);
    c.max_intrs = (uint16_t)((c.hcsparams1 >> 8) & 0x7ffu);
    c.max_ports = (uint8_t)((c.hcsparams1 >> 24) & 0xffu);

    c.ist       = (uint8_t)(c.hcsparams2 & 0xfu);
    c.erst_max  = (uint8_t)((c.hcsparams2 >> 4) & 0xfu);
    const uint16_t sp_hi = (uint16_t)((c.hcsparams2 >> 21) & 0x1fu);
    const uint16_t sp_lo = (uint16_t)((c.hcsparams2 >> 27) & 0x1fu);
    c.max_scratchpad_bufs = (uint16_t)((sp_hi << 5) | sp_lo);

    c.ac64 = (c.hccparams1 & (1u << 0)) != 0u;
    c.csz  = (c.hccparams1 & (1u << 2)) != 0u;
    c.ppc  = (c.hccparams1 & (1u << 3)) != 0u;
    c.xecp = (uint16_t)((c.hccparams1 >> 16) & 0xffffu);

    c.valid = (c.caplength >= 0x20u && c.caplength <= 0xfcu && (c.caplength & 3u) == 0u) &&
              (c.hciversion >= 0x0096u && c.hciversion <= 0x0120u) &&
              (c.max_ports >= 1u && c.max_ports <= 16u) &&
              (c.max_slots >= 1u);

    hw->caps = c;
    if (out) *out = c;
    return c.valid ? ELDEN_USBH_OK : ELDEN_USBH_ERR_NODEV;
}

int elden_usbh_xhci_halt(EldenUsbHostHw *hw)
{
    if (!hw || !hw->caps.valid) return ELDEN_USBH_ERR_INVAL;
    const uint32_t op = hw->caps.caplength;

    uint32_t cmd = rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBCMD);
    if (cmd == UINT32_MAX) return ELDEN_USBH_ERR_IO;
    cmd &= ~(ELDEN_XHCI_CMD_RS | ELDEN_XHCI_CMD_INTE);
    wr32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBCMD, cmd);
    mb(hw);

    /* xHCI spec requires HCH asserted within 16 ms; poll bounded 20 ms. */
    for (unsigned n = 0; n < 200u; ++n) {
        const uint32_t sts = rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBSTS);
        if (sts == UINT32_MAX) return ELDEN_USBH_ERR_IO;
        if (sts & ELDEN_XHCI_STS_HCH) {
            hw->xhci_running = false;
            return ELDEN_USBH_OK;
        }
        udelay(hw, 100u);
    }
    return ELDEN_USBH_ERR_TIMEOUT;
}

int elden_usbh_xhci_reset(EldenUsbHostHw *hw)
{
    if (!hw || !hw->caps.valid) return ELDEN_USBH_ERR_INVAL;
    const uint32_t op = hw->caps.caplength;

    /* 1. Wait for USBSTS.CNR == 0 before touching USBCMD (bounded 200 ms). */
    bool ready = false;
    for (unsigned n = 0; n < 2000u; ++n) {
        const uint32_t sts = rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBSTS);
        if (sts == UINT32_MAX) return ELDEN_USBH_ERR_IO;
        if ((sts & ELDEN_XHCI_STS_CNR) == 0u) {
            ready = true;
            break;
        }
        udelay(hw, 100u);
    }
    if (!ready) return ELDEN_USBH_ERR_TIMEOUT;

    /* 2. Ensure controller is halted before HCRST. */
    int rc = elden_usbh_xhci_halt(hw);
    if (rc != ELDEN_USBH_OK) return rc;

    /* 3. Assert USBCMD.HCRST and wait for HCRST == 0 AND USBSTS.CNR == 0 (bounded 500 ms). */
    const uint32_t cmd = rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBCMD);
    wr32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBCMD, cmd | ELDEN_XHCI_CMD_HCRST);
    mb(hw);

    for (unsigned n = 0; n < 5000u; ++n) {
        const uint32_t cur_cmd = rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBCMD);
        const uint32_t cur_sts = rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBSTS);
        if (cur_cmd == UINT32_MAX || cur_sts == UINT32_MAX) return ELDEN_USBH_ERR_IO;
        if ((cur_cmd & ELDEN_XHCI_CMD_HCRST) == 0u && (cur_sts & ELDEN_XHCI_STS_CNR) == 0u) {
            hw->xhci_running = false;
            return ELDEN_USBH_OK;
        }
        udelay(hw, 100u);
    }
    return ELDEN_USBH_ERR_TIMEOUT;
}

int elden_usbh_xhci_configure_op(EldenUsbHostHw *hw, uint8_t max_slots_en,
                                 uint64_t dcbaap_pa, uint64_t crcr_pa, bool crcr_rcs)
{
    if (!hw || !hw->caps.valid) return ELDEN_USBH_ERR_INVAL;
    if (max_slots_en == 0u || max_slots_en > hw->caps.max_slots) return ELDEN_USBH_ERR_INVAL;
    if (dcbaap_pa == 0ULL || (dcbaap_pa & 0x3fULL) != 0ULL) return ELDEN_USBH_ERR_INVAL;
    if (crcr_pa == 0ULL || (crcr_pa & 0x3fULL) != 0ULL) return ELDEN_USBH_ERR_INVAL;
    if (!hw->caps.ac64 && ((dcbaap_pa >> 32) != 0ULL || (crcr_pa >> 32) != 0ULL)) {
        return ELDEN_USBH_ERR_INVAL;
    }

    const uint32_t op = hw->caps.caplength;
    /* Controller must be halted (HCH=1, CNR=0) when programming DCBAAP/CRCR/CONFIG. */
    const uint32_t sts = rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBSTS);
    if (sts == UINT32_MAX || (sts & ELDEN_XHCI_STS_CNR) != 0u || (sts & ELDEN_XHCI_STS_HCH) == 0u) {
        return ELDEN_USBH_ERR_BUSY;
    }

    /* Program CONFIG.MaxSlotsEn (preserve upper bits). */
    const uint32_t cfg = rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_CONFIG);
    const uint32_t next_cfg = (cfg & ~0xffu) | (uint32_t)max_slots_en;
    wr32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_CONFIG, next_cfg);
    mb(hw);
    if ((rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_CONFIG) & 0xffu) != max_slots_en) {
        return ELDEN_USBH_ERR_IO;
    }

    /* Disable device notifications for Phase 1 bring-up. */
    wr32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_DNCTRL, 0u);

    /* Program 64-bit DCBAAP with SM8750 hi-lo ordering & verify readback. */
    xhci_wr64_hilo(hw, op + ELDEN_XHCI_OP_DCBAAP, dcbaap_pa);
    if (xhci_rd64(hw, op + ELDEN_XHCI_OP_DCBAAP) != dcbaap_pa) {
        return ELDEN_USBH_ERR_IO;
    }

    /* Program 64-bit CRCR with hi-lo ordering (note: CRCR pointer bits read back 0 per xHCI spec). */
    const uint64_t crcr_val = crcr_pa | (crcr_rcs ? (uint64_t)ELDEN_XHCI_CRCR_RCS : 0ULL);
    xhci_wr64_hilo(hw, op + ELDEN_XHCI_OP_CRCR, crcr_val);

    hw->max_slots_en = max_slots_en;
    hw->dcbaap_pa = dcbaap_pa;
    hw->crcr_pa = crcr_pa;
    return ELDEN_USBH_OK;
}

int elden_usbh_xhci_start(EldenUsbHostHw *hw)
{
    if (!hw || !hw->caps.valid || hw->dcbaap_pa == 0ULL || hw->crcr_pa == 0ULL) {
        return ELDEN_USBH_ERR_INVAL;
    }
    const uint32_t op = hw->caps.caplength;
    const uint32_t cmd = rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBCMD);
    if (cmd == UINT32_MAX) return ELDEN_USBH_ERR_IO;

    wr32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBCMD, cmd | ELDEN_XHCI_CMD_RS);
    mb(hw);

    for (unsigned n = 0; n < 200u; ++n) {
        const uint32_t sts = rd32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_USBSTS);
        if (sts == UINT32_MAX || (sts & (ELDEN_XHCI_STS_HSE | ELDEN_XHCI_STS_HCE)) != 0u) {
            return ELDEN_USBH_ERR_IO;
        }
        if ((sts & ELDEN_XHCI_STS_HCH) == 0u) {
            hw->xhci_running = true;
            return ELDEN_USBH_OK;
        }
        udelay(hw, 100u);
    }
    return ELDEN_USBH_ERR_TIMEOUT;
}

/* ---------------- Root-Hub PORTSC & Port-Reset State Machine ---------------- */
static uint32_t portsc_offset(const EldenUsbHostHw *hw, uint8_t port_index)
{
    return (uint32_t)hw->caps.caplength + ELDEN_XHCI_OP_PORTSC_BASE +
           (uint32_t)port_index * ELDEN_XHCI_OP_PORT_STRIDE;
}

void elden_usbh_xhci_decode_portsc(uint8_t port_index, uint32_t raw, EldenXhciPortStatus *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->port_index = port_index;
    out->raw   = raw;
    out->ccs   = (raw & ELDEN_XHCI_PORTSC_CCS) != 0u;
    out->ped   = (raw & ELDEN_XHCI_PORTSC_PED) != 0u;
    out->oca   = (raw & ELDEN_XHCI_PORTSC_OCA) != 0u;
    out->pr    = (raw & ELDEN_XHCI_PORTSC_PR)  != 0u;
    out->pp    = (raw & ELDEN_XHCI_PORTSC_PP)  != 0u;
    out->pls   = (uint8_t)((raw & ELDEN_XHCI_PORTSC_PLS_MASK) >> ELDEN_XHCI_PORTSC_PLS_SHIFT);
    out->speed = (uint8_t)((raw & ELDEN_XHCI_PORTSC_SPEED_MASK) >> ELDEN_XHCI_PORTSC_SPEED_SHIFT);
    out->csc   = (raw & ELDEN_XHCI_PORTSC_CSC) != 0u;
    out->pec   = (raw & ELDEN_XHCI_PORTSC_PEC) != 0u;
    out->wrc   = (raw & ELDEN_XHCI_PORTSC_WRC) != 0u;
    out->occ   = (raw & ELDEN_XHCI_PORTSC_OCC) != 0u;
    out->prc   = (raw & ELDEN_XHCI_PORTSC_PRC) != 0u;
    out->plc   = (raw & ELDEN_XHCI_PORTSC_PLC) != 0u;
    out->cec   = (raw & ELDEN_XHCI_PORTSC_CEC) != 0u;
    out->cas   = (raw & ELDEN_XHCI_PORTSC_CAS) != 0u;
}

int elden_usbh_xhci_read_portsc(const EldenUsbHostHw *hw, uint8_t port_index, EldenXhciPortStatus *out)
{
    if (!hw || !out || !hw->caps.valid || port_index >= hw->caps.max_ports) {
        return ELDEN_USBH_ERR_INVAL;
    }
    const uint32_t raw = rd32(hw, EldenUsbHostWinDwc3, portsc_offset(hw, port_index));
    if (raw == UINT32_MAX) return ELDEN_USBH_ERR_IO;
    elden_usbh_xhci_decode_portsc(port_index, raw, out);
    return ELDEN_USBH_OK;
}

int elden_usbh_xhci_port_power(const EldenUsbHostHw *hw, uint8_t port_index, bool on)
{
    if (!hw || !hw->caps.valid || port_index >= hw->caps.max_ports) {
        return ELDEN_USBH_ERR_INVAL;
    }
    const uint32_t off = portsc_offset(hw, port_index);
    const uint32_t raw = rd32(hw, EldenUsbHostWinDwc3, off);
    if (raw == UINT32_MAX) return ELDEN_USBH_ERR_IO;

    /* Preserve control bits ONLY; never set PED=1 or clobber RW1C change bits. */
    uint32_t next = raw & ELDEN_XHCI_PORTSC_PRESERVE_MASK;
    if (on) next |= ELDEN_XHCI_PORTSC_PP;
    else    next &= ~ELDEN_XHCI_PORTSC_PP;

    wr32(hw, EldenUsbHostWinDwc3, off, next);
    mb(hw);
    return ELDEN_USBH_OK;
}

int elden_usbh_xhci_port_reset(const EldenUsbHostHw *hw, uint8_t port_index,
                               EldenXhciPortResetResult *out)
{
    if (!hw || !out || !hw->caps.valid || port_index >= hw->caps.max_ports) {
        return ELDEN_USBH_ERR_INVAL;
    }
    memset(out, 0, sizeof(*out));
    out->port_index = port_index;
    out->state = EldenXhciResetIdle;

    const uint32_t off = portsc_offset(hw, port_index);
    uint32_t raw = rd32(hw, EldenUsbHostWinDwc3, off);
    if (raw == UINT32_MAX) {
        out->state = EldenXhciResetError;
        return ELDEN_USBH_ERR_IO;
    }
    out->initial_portsc = raw;

    /* State 1: Ensure Port Power (PP) is on if PPC is supported. */
    if ((raw & ELDEN_XHCI_PORTSC_PP) == 0u) {
        out->state = EldenXhciResetPowerWait;
        int rc = elden_usbh_xhci_port_power(hw, port_index, true);
        if (rc != ELDEN_USBH_OK) {
            out->state = EldenXhciResetError;
            return rc;
        }
        bool pp_ok = false;
        for (unsigned n = 0; n < 200u; ++n) {
            ++out->polls_used;
            raw = rd32(hw, EldenUsbHostWinDwc3, off);
            if (raw == UINT32_MAX) {
                out->state = EldenXhciResetError;
                return ELDEN_USBH_ERR_IO;
            }
            if (raw & ELDEN_XHCI_PORTSC_PP) {
                pp_ok = true;
                break;
            }
            udelay(hw, 100u);
        }
        if (!pp_ok) {
            out->final_portsc = raw;
            out->state = EldenXhciResetTimeout;
            return ELDEN_USBH_ERR_TIMEOUT;
        }
    }

    if ((raw & ELDEN_XHCI_PORTSC_CCS) == 0u) {
        out->final_portsc = raw;
        out->state = EldenXhciResetDisconnected;
        return ELDEN_USBH_ERR_NODEV;
    }

    /* State 2: Clear stale PRC/CSC/PEC change bits, then assert PR=1 (preserving PP, PED=0). */
    const uint32_t base_ctl = (raw & ELDEN_XHCI_PORTSC_PRESERVE_MASK) | ELDEN_XHCI_PORTSC_PP;
    wr32(hw, EldenUsbHostWinDwc3, off,
         base_ctl | ELDEN_XHCI_PORTSC_PRC | ELDEN_XHCI_PORTSC_CSC | ELDEN_XHCI_PORTSC_PEC);
    mb(hw);
    wr32(hw, EldenUsbHostWinDwc3, off, base_ctl | ELDEN_XHCI_PORTSC_PR);
    mb(hw);
    out->state = EldenXhciResetAsserted;

    /* State 3: Bounded poll for PR == 0 && PRC == 1 (up to 250 ms; USB2 reset is ~50 ms). */
    bool reset_done = false;
    for (unsigned n = 0; n < 2500u; ++n) {
        ++out->polls_used;
        raw = rd32(hw, EldenUsbHostWinDwc3, off);
        if (raw == UINT32_MAX) {
            out->state = EldenXhciResetError;
            return ELDEN_USBH_ERR_IO;
        }
        if ((raw & ELDEN_XHCI_PORTSC_CCS) == 0u) {
            out->final_portsc = raw;
            out->state = EldenXhciResetDisconnected;
            return ELDEN_USBH_ERR_NODEV;
        }
        if ((raw & ELDEN_XHCI_PORTSC_PR) == 0u && (raw & ELDEN_XHCI_PORTSC_PRC) != 0u) {
            reset_done = true;
            break;
        }
        udelay(hw, 100u);
    }
    if (!reset_done) {
        out->final_portsc = raw;
        out->state = EldenXhciResetTimeout;
        return ELDEN_USBH_ERR_TIMEOUT;
    }

    /* State 4: Acknowledge PRC (RW1C) and verify PED == 1 & valid negotiated speed. */
    out->state = EldenXhciResetWaitEnable;
    wr32(hw, EldenUsbHostWinDwc3, off, base_ctl | ELDEN_XHCI_PORTSC_PRC);
    mb(hw);

    raw = rd32(hw, EldenUsbHostWinDwc3, off);
    out->final_portsc = raw;
    if (raw == UINT32_MAX) {
        out->state = EldenXhciResetError;
        return ELDEN_USBH_ERR_IO;
    }
    if ((raw & ELDEN_XHCI_PORTSC_CCS) == 0u) {
        out->state = EldenXhciResetDisconnected;
        return ELDEN_USBH_ERR_NODEV;
    }

    EldenXhciPortStatus ps;
    elden_usbh_xhci_decode_portsc(port_index, raw, &ps);
    out->negotiated_speed = ps.speed;
    out->final_pls = ps.pls;
    if (!ps.ped || ps.speed == EldenXhciSpeedUnknown) {
        out->state = EldenXhciResetError;
        return ELDEN_USBH_ERR_IO;
    }

    out->state = EldenXhciResetEnabled;
    return ELDEN_USBH_OK;
}

/* ---------------- Clean Host-to-Safe-Idle Teardown ---------------- */
int elden_usbh_teardown(EldenUsbHostHw *hw, bool restore_device_role)
{
    if (!hw) return ELDEN_USBH_ERR_INVAL;
    int first_err = ELDEN_USBH_OK;

    /* 1. Halt xHCI and clear DMA pointers if xHCI capabilities were active. */
    if (hw->caps.valid && (hw->xhci_running || hw->dcbaap_pa != 0ULL || hw->host_mode_active)) {
        int rc = elden_usbh_xhci_halt(hw);
        if (rc != ELDEN_USBH_OK && first_err == ELDEN_USBH_OK) first_err = rc;

        const uint32_t op = hw->caps.caplength;
        wr32(hw, EldenUsbHostWinDwc3, op + ELDEN_XHCI_OP_CONFIG, 0u);
        xhci_wr64_hilo(hw, op + ELDEN_XHCI_OP_DCBAAP, 0ULL);
        hw->max_slots_en = 0u;
        hw->dcbaap_pa = 0ULL;
        hw->crcr_pa = 0ULL;
    }

    /* 2. Restore DWC3 role (device role = 2 so console/gadget/ABL can reuse) & PHY regs. */
    if (hw->host_mode_active) {
        if (restore_device_role) {
            const uint32_t target_role = (hw->saved_prtcapdir == ELDEN_DWC3_PRTCAP_HOST ||
                                          hw->saved_prtcapdir == ELDEN_DWC3_PRTCAP_DEVICE ||
                                          hw->saved_prtcapdir == ELDEN_DWC3_PRTCAP_OTG)
                                             ? hw->saved_prtcapdir
                                             : ELDEN_DWC3_PRTCAP_DEVICE;
            int rc = dwc3_apply_role(hw, target_role, false);
            if (rc != ELDEN_USBH_OK && first_err == ELDEN_USBH_OK) first_err = rc;
        }
        hw->host_mode_active = false;
    }

    /* 3. Restore QSCRATCH registers if modified. */
    if (hw->qscratch_modified) {
        wr32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_HS_PHY_CTRL, hw->saved_qs_hs_phy_ctrl);
        wr32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_SS_PHY_CTRL, hw->saved_qs_ss_phy_ctrl);
        wr32(hw, EldenUsbHostWinQscratch, ELDEN_QSCRATCH_GENERAL_CFG, hw->saved_qs_general_cfg);
        mb(hw);
        hw->qscratch_modified = false;
    }

    /* 4. Restore TLMM GPIO 29 mux pin to saved state if modified. */
    if (hw->mux_modified) {
        wr32(hw, EldenUsbHostWinTlmmMux, ELDEN_USBH_TLMM_IN_OUT, hw->saved_mux_io);
        mb(hw);
        wr32(hw, EldenUsbHostWinTlmmMux, ELDEN_USBH_TLMM_CFG, hw->saved_mux_cfg);
        mb(hw);
        hw->mux_modified = false;
    }

    /* 5. Release I2C5 GCC Wrap1 SE5 vote cleanly (preserving Wrap1 siblings). */
    if (hw->i2c5_clocks_on) {
        int rc = elden_usbh_i2c5_release(hw);
        if (rc != ELDEN_USBH_OK && first_err == ELDEN_USBH_OK) first_err = rc;
    }

    return first_err;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan test suite for SM8750P (TB322FC / elden) USB-C Host OTG Phase 1 hardware layer. */
#include "EldenUsbHostHw.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_checks = 0;
static unsigned g_tests = 0;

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

/* ---------------- Mock SM8750P USB-C Host MMIO Hardware ---------------- */
typedef struct {
    /* DWC3/xHCI registers (0x0000..0xe000 -> 0x3800 words) */
    uint32_t dwc3[ELDEN_USBH_DWC3_BYTES / 4u];
    uint32_t qscratch[ELDEN_USBH_QSCRATCH_BYTES / 4u];
    uint32_t gcc[ELDEN_USBH_GCC_BYTES / 4u];
    uint32_t tlmm_mux[2];
    uint32_t tlmm_sda[2];
    uint32_t tlmm_scl[2];
    uint32_t i2c5_se[ELDEN_USBH_I2C5_SE_BYTES / 4u];

    /* PTN3222DUK mock I2C5 target @ 0x4f */
    uint8_t ptn_regs[256];
    uint8_t i2c_cur_addr;
    uint8_t i2c_cur_reg;
    uint32_t i2c_tx_len;
    uint32_t i2c_rx_len;
    bool i2c_force_nack;
    bool i2c_force_timeout;
    bool i2c_force_uncertain_irq;
    bool i2c_cancel_acks;
    uint32_t i2c_cancel_count;
    uint32_t i2c_abort_count;

    /* Fault injection / behavioral hooks */
    bool gcc_locked;
    bool gcc_lock_busy;
    bool gcc_branch_stuck;
    uint32_t gcc_lock_acquires;
    uint32_t gcc_lock_releases;
    uint32_t dwc3_soft_resets;
    bool dwc3_gctl_stuck_reset;
    bool dwc3_gctl_ro_prtcap;
    bool xhci_cnr_stuck;
    unsigned xhci_hcrst_countdown;
    unsigned xhci_halt_countdown;
    unsigned xhci_start_countdown;
    bool xhci_hse_on_start;

    /* Track exact 64-bit write ordering for SM8750 hi-lo quirk verification */
    uint32_t dwc3_wr_log_off[64];
    uint32_t dwc3_wr_log_val[64];
    unsigned dwc3_wr_log_n;

    /* Track TLMM GPIO 29 OUT-before-OE ordering */
    uint32_t mux_wr_off[16];
    uint32_t mux_wr_val[16];
    unsigned mux_wr_n;

    /* Port reset state simulation */
    unsigned port_reset_countdown[4];
    uint8_t port_reset_target_speed[4];
    bool port_disconnect_on_reset[4];
    bool port_reset_stuck[4];
    bool port_no_ped_after_reset[4];
    bool port_ped_clobbered;
    bool port_rw1c_clobbered;

    /* Counters */
    uint64_t total_delay_us;
    uint32_t barriers;
} MockHw;

static void mock_init_defaults(MockHw *m)
{
    memset(m, 0, sizeof(*m));

    /* GCC USB30_PRIM powered & clocks running (Root-405 live state) */
    m->gcc[ELDEN_USBH_GCC_USB30_GDSCR / 4u]     = 0xfa22f800u; /* PWR_ON=1, SW_COLLAPSE=0 */
    m->gcc[ELDEN_USBH_GCC_USB30_MASTER / 4u]    = 0x00000001u; /* CLK_OFF=0 */
    m->gcc[ELDEN_USBH_GCC_USB30_MOCK_UTMI / 4u] = 0x00000001u;
    m->gcc[ELDEN_USBH_GCC_USB30_SLEEP / 4u]     = 0x00000001u;
    m->gcc[ELDEN_USBH_GCC_USB30_CFG_NOC / 4u]   = 0x00000001u;
    m->gcc[ELDEN_USBH_GCC_USB30_AGGRE_AXI / 4u] = 0x00000001u;

    /* GCC QUPv3 Wrap1 branches start halted until voted */
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_MAHB / 4u] = ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_SAHB / 4u] = ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_CORE / 4u] = ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_C2X  / 4u] = ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_S5   / 4u] = ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_S5_RCG_CMD / 4u] = 0u;
    m->gcc[ELDEN_USBH_GCC_WRAP1_S5_RCG_CFG / 4u] = 0u;

    /* DWC_usb31 SM8750 defaults (Root-405: GSNPSID=0x33313130, PRTCAPDIR=2 device) */
    m->dwc3[ELDEN_DWC3_GSNPSID / 4u]       = ELDEN_DWC3_SM8750_GSNPSID;
    m->dwc3[ELDEN_DWC3_VER_NUMBER / 4u]    = 0x3138302au; /* 1.80a (< 1.90a -> triggers CORESOFTRESET) */
    m->dwc3[ELDEN_DWC3_VER_TYPE / 4u]      = 0x67612a2au;
    m->dwc3[ELDEN_DWC3_GCTL / 4u]          = (0x26u << 19) | (ELDEN_DWC3_PRTCAP_DEVICE << 12);
    m->dwc3[ELDEN_DWC3_GSTS / 4u]          = 0u;
    m->dwc3[ELDEN_DWC3_GHWPARAMS0 / 4u]    = 0x40204048u;
    m->dwc3[ELDEN_DWC3_GHWPARAMS1 / 4u]    = 0x02400000u;
    m->dwc3[ELDEN_DWC3_GUSB2PHYCFG0 / 4u]  = (1u << 6) | (1u << 8) | 0x40102400u;
    m->dwc3[ELDEN_DWC3_GUSB3PIPECTL0 / 4u] = (1u << 17) | 0x010c0003u;
    m->dwc3[ELDEN_DWC3_DSTS / 4u]          = (1u << 22);

    /* QSCRATCH device-mode inherited state (VBUS override on) */
    m->qscratch[ELDEN_QSCRATCH_GENERAL_CFG / 4u] = 0x00000004u;
    m->qscratch[ELDEN_QSCRATCH_HS_PHY_CTRL / 4u] =
        ELDEN_QSCRATCH_HS_UTMI_OTG_VBUS_VALID | ELDEN_QSCRATCH_HS_SW_SESSVLD_SEL | 0x00000010u;
    m->qscratch[ELDEN_QSCRATCH_SS_PHY_CTRL / 4u] = ELDEN_QSCRATCH_SS_LANE0_PWR_PRESENT | 0x00000080u;

    /* xHCI capabilities: CAPLENGTH=0x20, HCIVERSION=0x0110, 64 slots, 8 intrs, 2 ports (HS+SS), AC64=1 */
    m->dwc3[ELDEN_XHCI_CAP_CAPLENGTH_VER / 4u] = (0x0110u << 16) | 0x20u;
    m->dwc3[ELDEN_XHCI_CAP_HCSPARAMS1 / 4u]    = (2u << 24) | (8u << 8) | 64u;
    m->dwc3[ELDEN_XHCI_CAP_HCSPARAMS2 / 4u]    = (1u << 27) | (2u << 4) | 1u; /* 1 scratchpad */
    m->dwc3[ELDEN_XHCI_CAP_HCSPARAMS3 / 4u]    = (0x00a0u << 16) | 0x0au;
    m->dwc3[ELDEN_XHCI_CAP_HCCPARAMS1 / 4u]    = (0x0200u << 16) | (1u << 3) | (1u << 0); /* PPC=1, AC64=1 */
    m->dwc3[ELDEN_XHCI_CAP_DBOFF / 4u]         = 0x0480u;
    m->dwc3[ELDEN_XHCI_CAP_RTSOFF / 4u]        = 0x0440u;

    /* xHCI operational defaults (op = 0x20): halted, ready (CNR=0) */
    m->dwc3[(0x20u + ELDEN_XHCI_OP_USBCMD) / 4u] = 0u;
    m->dwc3[(0x20u + ELDEN_XHCI_OP_USBSTS) / 4u] = ELDEN_XHCI_STS_HCH;
    m->dwc3[(0x20u + ELDEN_XHCI_OP_PAGESIZE) / 4u] = 1u;
    /* Port 0 (USB2 HS): PP=1, CCS=0, PLS=5 (RxDetect); Port 1 (USB3 SS): PP=1, CCS=0, PLS=5 */
    m->dwc3[(0x20u + ELDEN_XHCI_OP_PORTSC_BASE) / 4u] = ELDEN_XHCI_PORTSC_PP | (5u << 5);
    m->dwc3[(0x20u + ELDEN_XHCI_OP_PORTSC_BASE + 0x10u) / 4u] = ELDEN_XHCI_PORTSC_PP | (5u << 5);

    /* TLMM GPIO 29 (Root-405 live state: input, pull-down, level 0 = Long-Edge) */
    m->tlmm_mux[0] = ELDEN_USBH_TLMM_PULL_DOWN;
    m->tlmm_mux[1] = 0u;

    /* GENI I2C5 SE5 firmware = I2C (proto 3) */
    m->i2c5_se[ELDEN_GENI_FW_REVISION / 4u] = (ELDEN_GENI_PROTO_I2C << 8) | 0x02u;
    m->i2c5_se[ELDEN_GENI_IF_DISABLE / 4u]  = 0u;

    /* NXP PTN3222DUK @ 0x4f default registers */
    m->ptn_regs[ELDEN_PTN3222_REG_ID0] = 0x22u;
    m->ptn_regs[ELDEN_PTN3222_REG_ID1] = 0x32u;
    m->ptn_regs[ELDEN_PTN3222_REG_ID2] = 0x11u;
    m->ptn_regs[ELDEN_PTN3222_REG_TUNE_06] = 0x10u;
    m->ptn_regs[ELDEN_PTN3222_REG_TUNE_07] = 0x11u;
    m->ptn_regs[ELDEN_PTN3222_REG_TUNE_08] = 0x12u;
    m->ptn_regs[ELDEN_PTN3222_REG_TUNE_0A] = 0x01u;
    m->i2c_cancel_acks = true;
}

static void mock_update_gcc_branches(MockHw *m)
{
    if (m->gcc_branch_stuck) return;
    const uint32_t v = m->gcc[ELDEN_USBH_GCC_WRAP1_VOTE / 4u];
    const bool com = (v & ELDEN_USBH_GCC_WRAP1_COMMON) == ELDEN_USBH_GCC_WRAP1_COMMON;
    const bool s5  = (v & ELDEN_USBH_GCC_WRAP1_SE5_BIT) != 0u;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_MAHB / 4u] = com ? ELDEN_USBH_CBCR_HW_CTL : ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_SAHB / 4u] = com ? ELDEN_USBH_CBCR_HW_CTL : ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_CORE / 4u] = com ? 0u : ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_C2X  / 4u] = com ? 0u : ELDEN_USBH_CBCR_CLK_OFF;
    m->gcc[ELDEN_USBH_GCC_WRAP1_HALT_S5   / 4u] = (com && s5) ? 0u : ELDEN_USBH_CBCR_CLK_OFF;
}

static uint32_t mock_read32(void *ctx, enum EldenUsbHostWin win, uint32_t off)
{
    MockHw *m = (MockHw *)ctx;
    CHECK((off & 3u) == 0u);
    switch (win) {
    case EldenUsbHostWinDwc3: {
        CHECK(off + 4u <= ELDEN_USBH_DWC3_BYTES);
        const uint32_t op = m->dwc3[0] & 0xffu;
        if (off == op + ELDEN_XHCI_OP_USBCMD) {
            if (m->xhci_hcrst_countdown > 0u) {
                --m->xhci_hcrst_countdown;
                if (m->xhci_hcrst_countdown == 0u) {
                    m->dwc3[off / 4u] &= ~ELDEN_XHCI_CMD_HCRST;
                    if (!m->xhci_cnr_stuck) {
                        m->dwc3[(op + ELDEN_XHCI_OP_USBSTS) / 4u] &= ~ELDEN_XHCI_STS_CNR;
                    }
                    m->dwc3[(op + ELDEN_XHCI_OP_USBSTS) / 4u] |= ELDEN_XHCI_STS_HCH;
                }
            }
        } else if (off == op + ELDEN_XHCI_OP_USBSTS) {
            if (m->xhci_halt_countdown > 0u) {
                --m->xhci_halt_countdown;
                if (m->xhci_halt_countdown == 0u) {
                    m->dwc3[off / 4u] |= ELDEN_XHCI_STS_HCH;
                }
            }
            if (m->xhci_start_countdown > 0u) {
                --m->xhci_start_countdown;
                if (m->xhci_start_countdown == 0u) {
                    if (m->xhci_hse_on_start) {
                        m->dwc3[off / 4u] |= ELDEN_XHCI_STS_HSE;
                    } else {
                        m->dwc3[off / 4u] &= ~ELDEN_XHCI_STS_HCH;
                    }
                }
            }
        } else if (off >= op + ELDEN_XHCI_OP_PORTSC_BASE &&
                   off < op + ELDEN_XHCI_OP_PORTSC_BASE + 4u * ELDEN_XHCI_OP_PORT_STRIDE &&
                   ((off - (op + ELDEN_XHCI_OP_PORTSC_BASE)) % ELDEN_XHCI_OP_PORT_STRIDE) == 0u) {
            const unsigned p = (off - (op + ELDEN_XHCI_OP_PORTSC_BASE)) / ELDEN_XHCI_OP_PORT_STRIDE;
            if (m->port_reset_countdown[p] > 0u && !m->port_reset_stuck[p]) {
                --m->port_reset_countdown[p];
                if (m->port_reset_countdown[p] == 0u) {
                    if (m->port_disconnect_on_reset[p]) {
                        m->dwc3[off / 4u] &= ~(ELDEN_XHCI_PORTSC_CCS | ELDEN_XHCI_PORTSC_PR | ELDEN_XHCI_PORTSC_PED);
                        m->dwc3[off / 4u] |= ELDEN_XHCI_PORTSC_CSC | ELDEN_XHCI_PORTSC_PRC;
                    } else {
                        uint32_t v = m->dwc3[off / 4u];
                        v &= ~(ELDEN_XHCI_PORTSC_PR | ELDEN_XHCI_PORTSC_PLS_MASK | ELDEN_XHCI_PORTSC_SPEED_MASK);
                        v |= ELDEN_XHCI_PORTSC_PRC;
                        if (!m->port_no_ped_after_reset[p]) {
                            v |= ELDEN_XHCI_PORTSC_PED |
                                 ((uint32_t)m->port_reset_target_speed[p] << ELDEN_XHCI_PORTSC_SPEED_SHIFT);
                        }
                        m->dwc3[off / 4u] = v;
                    }
                }
            }
        }
        return m->dwc3[off / 4u];
    }
    case EldenUsbHostWinQscratch:
        CHECK(off + 4u <= ELDEN_USBH_QSCRATCH_BYTES);
        return m->qscratch[off / 4u];
    case EldenUsbHostWinGcc:
        CHECK(off + 4u <= ELDEN_USBH_GCC_BYTES);
        return m->gcc[off / 4u];
    case EldenUsbHostWinTlmmMux:
        CHECK(off <= 4u);
        return m->tlmm_mux[off / 4u];
    case EldenUsbHostWinI2c5Sda:
        CHECK(off <= 4u);
        return m->tlmm_sda[off / 4u];
    case EldenUsbHostWinI2c5Scl:
        CHECK(off <= 4u);
        return m->tlmm_scl[off / 4u];
    case EldenUsbHostWinI2c5Se:
        CHECK(off + 4u <= ELDEN_USBH_I2C5_SE_BYTES);
        return m->i2c5_se[off / 4u];
    default:
        CHECK(0);
        return UINT32_MAX;
    }
}

static void mock_write32(void *ctx, enum EldenUsbHostWin win, uint32_t off, uint32_t val)
{
    MockHw *m = (MockHw *)ctx;
    CHECK((off & 3u) == 0u);
    switch (win) {
    case EldenUsbHostWinDwc3: {
        CHECK(off + 4u <= ELDEN_USBH_DWC3_BYTES);
        if (m->dwc3_wr_log_n < 64u) {
            m->dwc3_wr_log_off[m->dwc3_wr_log_n] = off;
            m->dwc3_wr_log_val[m->dwc3_wr_log_n] = val;
            ++m->dwc3_wr_log_n;
        }
        if (off == ELDEN_DWC3_GCTL) {
            if ((val & ELDEN_DWC3_GCTL_CORESOFTRESET) && !(m->dwc3[off / 4u] & ELDEN_DWC3_GCTL_CORESOFTRESET)) {
                ++m->dwc3_soft_resets;
            }
            if (m->dwc3_gctl_stuck_reset) {
                m->dwc3[off / 4u] = val | ELDEN_DWC3_GCTL_CORESOFTRESET;
                return;
            }
            if (m->dwc3_gctl_ro_prtcap) {
                m->dwc3[off / 4u] = (val & ~ELDEN_DWC3_GCTL_PRTCAP_MASK) |
                                    (m->dwc3[off / 4u] & ELDEN_DWC3_GCTL_PRTCAP_MASK);
                return;
            }
            m->dwc3[off / 4u] = val;
            return;
        }
        const uint32_t op = m->dwc3[0] & 0xffu;
        if (off == op + ELDEN_XHCI_OP_USBCMD) {
            uint32_t prev = m->dwc3[off / 4u];
            m->dwc3[off / 4u] = val;
            if (val & ELDEN_XHCI_CMD_HCRST) {
                m->dwc3[(op + ELDEN_XHCI_OP_USBSTS) / 4u] |= ELDEN_XHCI_STS_CNR;
                m->xhci_hcrst_countdown = 3u;
            } else if (!(val & ELDEN_XHCI_CMD_RS) && (prev & ELDEN_XHCI_CMD_RS)) {
                m->xhci_halt_countdown = 2u;
            } else if ((val & ELDEN_XHCI_CMD_RS) && !(prev & ELDEN_XHCI_CMD_RS)) {
                m->xhci_start_countdown = 2u;
            }
            return;
        }
        if (off == op + ELDEN_XHCI_OP_CRCR || off == op + ELDEN_XHCI_OP_CRCR + 4u) {
            /* Per xHCI spec, CRCR pointer bits always read back 0 (only CRR bit 3 is readable). */
            m->dwc3[off / 4u] = 0u;
            return;
        }
        if (off >= op + ELDEN_XHCI_OP_PORTSC_BASE &&
            off < op + ELDEN_XHCI_OP_PORTSC_BASE + 4u * ELDEN_XHCI_OP_PORT_STRIDE &&
            ((off - (op + ELDEN_XHCI_OP_PORTSC_BASE)) % ELDEN_XHCI_OP_PORT_STRIDE) == 0u) {
            const unsigned p = (off - (op + ELDEN_XHCI_OP_PORTSC_BASE)) / ELDEN_XHCI_OP_PORT_STRIDE;
            uint32_t cur = m->dwc3[off / 4u];
            /* Guard: driver must NEVER write PED=1 (which disables the port in xHCI!). */
            if (val & ELDEN_XHCI_PORTSC_PED) {
                m->port_ped_clobbered = true;
            }
            /* Guard: if asserting PR=1 or toggling PP, must not accidentally clear unrelated OCC/WRC bits */
            if ((val & ELDEN_XHCI_PORTSC_PR) && (val & ELDEN_XHCI_PORTSC_RW1C_MASK)) {
                m->port_rw1c_clobbered = true;
            }
            /* Apply RW1C clears */
            cur &= ~(val & ELDEN_XHCI_PORTSC_RW1C_MASK);
            /* Update PP */
            if (val & ELDEN_XHCI_PORTSC_PP) cur |= ELDEN_XHCI_PORTSC_PP;
            else                            cur &= ~ELDEN_XHCI_PORTSC_PP;
            /* Assert PR */
            if (val & ELDEN_XHCI_PORTSC_PR) {
                cur |= ELDEN_XHCI_PORTSC_PR;
                m->port_reset_countdown[p] = 4u;
            }
            m->dwc3[off / 4u] = cur;
            return;
        }
        m->dwc3[off / 4u] = val;
        return;
    }
    case EldenUsbHostWinQscratch:
        CHECK(off + 4u <= ELDEN_USBH_QSCRATCH_BYTES);
        m->qscratch[off / 4u] = val;
        return;
    case EldenUsbHostWinGcc:
        CHECK(off + 4u <= ELDEN_USBH_GCC_BYTES);
        if (off == ELDEN_USBH_GCC_WRAP1_VOTE) {
            CHECK(m->gcc_locked); /* MUST hold sm8750_gcc_vote_owner when modifying 0x52008! */
        }
        m->gcc[off / 4u] = val;
        if (off == ELDEN_USBH_GCC_WRAP1_S5_RCG_CMD && (val & 1u)) {
            m->gcc[off / 4u] &= ~1u; /* UPDATE completes immediately */
        }
        if (off == ELDEN_USBH_GCC_WRAP1_VOTE) {
            mock_update_gcc_branches(m);
        }
        return;
    case EldenUsbHostWinTlmmMux:
        CHECK(off <= 4u);
        if (m->mux_wr_n < 16u) {
            m->mux_wr_off[m->mux_wr_n] = off;
            m->mux_wr_val[m->mux_wr_n] = val;
            ++m->mux_wr_n;
        }
        m->tlmm_mux[off / 4u] = val;
        return;
    case EldenUsbHostWinI2c5Sda:
        CHECK(off <= 4u);
        m->tlmm_sda[off / 4u] = val;
        return;
    case EldenUsbHostWinI2c5Scl:
        CHECK(off <= 4u);
        m->tlmm_scl[off / 4u] = val;
        return;
    case EldenUsbHostWinI2c5Se:
        CHECK(off + 4u <= ELDEN_USBH_I2C5_SE_BYTES);
        if (off == ELDEN_GENI_SE_IRQ_EN) {
            CHECK(val == 0u); /* Poll mode MUST keep physical SPI 358 masked! */
        }
        if (off == ELDEN_GENI_M_IRQ_CLEAR) {
            m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] &= ~val;
            return;
        }
        if (off == ELDEN_GENI_M_CMD_CTRL) {
            if (val & (1u << 2)) {
                ++m->i2c_cancel_count;
                if (m->i2c_cancel_acks) {
                    m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] |= (1u << 4);
                    m->i2c5_se[ELDEN_GENI_STATUS / 4u] &= ~1u;
                }
            }
            if (val & (1u << 1)) {
                ++m->i2c_abort_count;
                m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] |= (1u << 5);
                m->i2c5_se[ELDEN_GENI_STATUS / 4u] &= ~1u;
            }
            return;
        }
        m->i2c5_se[off / 4u] = val;
        if (off == ELDEN_GENI_TX_LEN) m->i2c_tx_len = val;
        if (off == ELDEN_GENI_RX_LEN) m->i2c_rx_len = val;
        if (off == ELDEN_GENI_M_CMD0) {
            const uint32_t op = (val >> 27) & 0x1fu;
            m->i2c_cur_addr = (uint8_t)((val >> 9) & 0x7fu);
            if (m->i2c_force_uncertain_irq) {
                m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] = (1u << 22); /* foreign unowned IRQ bit */
                return;
            }
            if (m->i2c_force_timeout) {
                m->i2c5_se[ELDEN_GENI_STATUS / 4u] |= 1u;
                m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] = 0u;
                return;
            }
            if (m->i2c_force_nack || m->i2c_cur_addr != ELDEN_USBH_PTN3222_I2C_ADDR) {
                m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] = (1u << 10) | (1u << 0); /* GP NACK + CMD_DONE */
                return;
            }
            if (op == 1u) {
                /* WRITE: ask for TX FIFO word via TX_WATERMARK */
                m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] = (1u << 30);
            } else if (op == 2u) {
                /* READ: populate RX FIFO with up to 4 bytes starting at i2c_cur_reg */
                uint32_t rxw = 0u;
                for (uint32_t i = 0; i < m->i2c_rx_len && i < 4u; ++i) {
                    rxw |= ((uint32_t)m->ptn_regs[(uint8_t)(m->i2c_cur_reg + i)]) << (8u * i);
                }
                m->i2c5_se[ELDEN_GENI_RX_FIFO / 4u] = rxw;
                m->i2c5_se[ELDEN_GENI_RX_FIFO_STATUS / 4u] = 1u;
                m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] = (1u << 0) | (1u << 7); /* CMD_DONE + M_RX_IRQ */
            }
        } else if (off == ELDEN_GENI_TX_FIFO) {
            m->i2c_cur_reg = (uint8_t)(val & 0xffu);
            if (m->i2c_tx_len == 2u && m->i2c_cur_addr == ELDEN_USBH_PTN3222_I2C_ADDR) {
                m->ptn_regs[m->i2c_cur_reg] = (uint8_t)((val >> 8) & 0xffu);
            }
            m->i2c5_se[ELDEN_GENI_M_IRQ_STATUS / 4u] |= (1u << 0); /* CMD_DONE */
        }
        return;
    default:
        CHECK(0);
    }
}

static void mock_delay_us(void *ctx, unsigned us)
{
    ((MockHw *)ctx)->total_delay_us += us;
}

static void mock_barrier(void *ctx)
{
    ++((MockHw *)ctx)->barriers;
}

static int mock_gcc_lock(void *ctx, bool acquire)
{
    MockHw *m = (MockHw *)ctx;
    if (acquire) {
        if (m->gcc_lock_busy) return ELDEN_USBH_ERR_BUSY;
        CHECK(!m->gcc_locked);
        m->gcc_locked = true;
        ++m->gcc_lock_acquires;
        return ELDEN_USBH_OK;
    }
    CHECK(m->gcc_locked);
    m->gcc_locked = false;
    ++m->gcc_lock_releases;
    return ELDEN_USBH_OK;
}

static EldenUsbHostIo make_io(MockHw *m)
{
    EldenUsbHostIo io = { m, mock_read32, mock_write32, mock_delay_us, mock_barrier, mock_gcc_lock };
    return io;
}

/* ---------------- Unit Tests ---------------- */

static void test_safety_guard_policy(void)
{
    /* Mode 0 is always 100% inert */
    CHECK(elden_usbh_policy_evaluate(0u, false) == EldenUsbHostActionInert);
    CHECK(elden_usbh_policy_evaluate(0u, true)  == EldenUsbHostActionInert);

    /* Mode 1 is read-only survey even when elden-usb-early=1 (ELDEN-XNU console active!) */
    CHECK(elden_usbh_policy_evaluate(1u, false) == EldenUsbHostActionSurveyOnly);
    CHECK(elden_usbh_policy_evaluate(1u, true)  == EldenUsbHostActionSurveyOnly);

    /* Mode 2 is explicit override allowing active host bring-up */
    CHECK(elden_usbh_policy_evaluate(2u, false) == EldenUsbHostActionActiveBringup);
    CHECK(elden_usbh_policy_evaluate(2u, true)  == EldenUsbHostActionActiveBringup);

    /* Mode 3 refuses to disturb DWC3 if elden-usb-early=1, allowed when disabled */
    CHECK(elden_usbh_policy_evaluate(3u, true)  == EldenUsbHostActionRefusedGadgetActive);
    CHECK(elden_usbh_policy_evaluate(3u, false) == EldenUsbHostActionActiveBringup);
}

static void test_dwc3_id_and_survey(void)
{
    MockHw m;
    mock_init_defaults(&m);
    EldenUsbHostHw hw;
    EldenUsbHostIo io = make_io(&m);
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);
    CHECK(elden_usbh_init(NULL, &io) == ELDEN_USBH_ERR_INVAL);

    /* Valid SM8750 DWC31 ID + DWC3 ID; reject junk/0/0xffffffff */
    CHECK(elden_usbh_dwc3_id_valid(0x33313130u));
    CHECK(elden_usbh_dwc3_id_valid(0x5533330au));
    CHECK(!elden_usbh_dwc3_id_valid(0x00000000u));
    CHECK(!elden_usbh_dwc3_id_valid(0xffffffffu));
    CHECK(!elden_usbh_dwc3_id_valid(0xdeadbeefu));

    /* Strictly read-only survey must produce 0 writes to DWC3/QSCRATCH/GCC */
    EldenDwc3Survey sv;
    CHECK(elden_usbh_dwc3_survey(&hw, &sv) == ELDEN_USBH_OK);
    CHECK(sv.power_on && sv.core_clocks_on && sv.id_valid);
    CHECK(sv.snpsid == ELDEN_DWC3_SM8750_GSNPSID);
    CHECK(sv.prtcapdir == ELDEN_DWC3_PRTCAP_DEVICE);
    CHECK((sv.qs_hs_phy_ctrl & ELDEN_QSCRATCH_HS_UTMI_OTG_VBUS_VALID) != 0u);
    CHECK(m.dwc3_wr_log_n == 0u);

    /* Collapsed GDSC or stopped master clock fails survey with NODEV */
    m.gcc[ELDEN_USBH_GCC_USB30_GDSCR / 4u] = 0x00000001u;
    CHECK(elden_usbh_dwc3_survey(&hw, &sv) == ELDEN_USBH_ERR_NODEV);
    CHECK(!sv.power_on);

    mock_init_defaults(&m);
    m.dwc3[ELDEN_DWC3_GSNPSID / 4u] = 0x12345678u;
    CHECK(elden_usbh_dwc3_survey(&hw, &sv) == ELDEN_USBH_ERR_NODEV);
    CHECK(!sv.id_valid);
}

static void test_qscratch_and_dwc3_host_mode(void)
{
    MockHw m;
    mock_init_defaults(&m);
    EldenUsbHostHw hw;
    EldenUsbHostIo io = make_io(&m);
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);

    /* Switch to Host mode on DWC31 < 1.90a -> must perform CORESOFTRESET + clear PHY quirks + clear QSCRATCH VBUS */
    CHECK(elden_usbh_dwc3_set_host_mode(&hw, false) == ELDEN_USBH_OK);
    CHECK(hw.host_mode_active);
    CHECK(m.dwc3_soft_resets == 1u);
    CHECK(((m.dwc3[ELDEN_DWC3_GCTL / 4u] >> 12) & 3u) == ELDEN_DWC3_PRTCAP_HOST);
    CHECK((m.dwc3[ELDEN_DWC3_GUSB2PHYCFG0 / 4u] & (ELDEN_DWC3_GUSB2PHYCFG_SUSPHY | ELDEN_DWC3_GUSB2PHYCFG_ENBLSLPM)) == 0u);
    CHECK((m.dwc3[ELDEN_DWC3_GUSB3PIPECTL0 / 4u] & ELDEN_DWC3_GUSB3PIPECTL_SUSPHY) == 0u);
    CHECK((m.qscratch[ELDEN_QSCRATCH_HS_PHY_CTRL / 4u] &
           (ELDEN_QSCRATCH_HS_UTMI_OTG_VBUS_VALID | ELDEN_QSCRATCH_HS_SW_SESSVLD_SEL)) == 0u);
    CHECK((m.qscratch[ELDEN_QSCRATCH_SS_PHY_CTRL / 4u] & ELDEN_QSCRATCH_SS_LANE0_PWR_PRESENT) == 0u);

    /* DWC31 >= 1.90a skips CORESOFTRESET unless force_soft_reset=true */
    mock_init_defaults(&m);
    m.dwc3[ELDEN_DWC3_VER_NUMBER / 4u] = 0x3139302au; /* 1.90a */
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);
    CHECK(elden_usbh_dwc3_set_host_mode(&hw, false) == ELDEN_USBH_OK);
    CHECK(m.dwc3_soft_resets == 0u);
    CHECK(elden_usbh_dwc3_set_host_mode(&hw, true) == ELDEN_USBH_OK);
    CHECK(m.dwc3_soft_resets == 1u);

    /* Stuck CORESOFTRESET returns TIMEOUT; read-only PRTCAPDIR returns IO */
    mock_init_defaults(&m);
    m.dwc3_gctl_stuck_reset = true;
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);
    CHECK(elden_usbh_dwc3_set_host_mode(&hw, true) == ELDEN_USBH_ERR_TIMEOUT);

    mock_init_defaults(&m);
    m.dwc3_gctl_ro_prtcap = true;
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);
    CHECK(elden_usbh_dwc3_set_host_mode(&hw, false) == ELDEN_USBH_ERR_IO);
}

static void test_gpio29_port_mux(void)
{
    MockHw m;
    mock_init_defaults(&m);
    EldenUsbHostHw hw;
    EldenUsbHostIo io = make_io(&m);
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);

    /* Boot state: input pull-down level 0 = Long-Edge */
    EldenUsbMuxState st;
    CHECK(elden_usbh_mux_read(&hw, &st) == ELDEN_USBH_OK);
    CHECK(!st.oe_driven && st.level == 0u && st.port == EldenUsbPortLongEdge);

    /* Select Short-Edge (1): MUST write IN_OUT (+4) BEFORE CFG (+0) with OE=1 to prevent glitch */
    CHECK(elden_usbh_mux_select(&hw, EldenUsbPortShortEdge) == ELDEN_USBH_OK);
    CHECK(m.mux_wr_n == 2u);
    CHECK(m.mux_wr_off[0] == ELDEN_USBH_TLMM_IN_OUT && m.mux_wr_val[0] == ELDEN_USBH_TLMM_IO_OUT);
    CHECK(m.mux_wr_off[1] == ELDEN_USBH_TLMM_CFG && (m.mux_wr_val[1] & ELDEN_USBH_TLMM_OE) != 0u);
    CHECK(elden_usbh_mux_read(&hw, &st) == ELDEN_USBH_OK);
    CHECK(st.oe_driven && st.level == 1u && st.port == EldenUsbPortShortEdge);

    /* Select Long-Edge (0) */
    CHECK(elden_usbh_mux_select(&hw, EldenUsbPortLongEdge) == ELDEN_USBH_OK);
    CHECK(elden_usbh_mux_read(&hw, &st) == ELDEN_USBH_OK);
    CHECK(st.oe_driven && st.level == 0u && st.port == EldenUsbPortLongEdge);

    /* Invalid port enum rejected */
    CHECK(elden_usbh_mux_select(&hw, (enum EldenUsbPort)7) == ELDEN_USBH_ERR_INVAL);
}

static void test_i2c5_ptn3222_and_gcc_sibling_safety(void)
{
    MockHw m;
    mock_init_defaults(&m);
    /* Simulate Touch SPI4 (Wrap1 SE4 = BIT 26) already active on GCC+0x52008! */
    m.gcc[ELDEN_USBH_GCC_WRAP1_VOTE / 4u] = ELDEN_USBH_GCC_WRAP1_COMMON | (1u << 26);

    EldenUsbHostHw hw;
    EldenUsbHostIo io = make_io(&m);
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);

    CHECK(elden_usbh_i2c5_init(&hw) == ELDEN_USBH_OK);
    CHECK(hw.i2c5_ready && hw.i2c5_clocks_on);
    CHECK(hw.i2c5_added_votes == ELDEN_USBH_GCC_WRAP1_SE5_BIT); /* common already voted */
    CHECK(!m.gcc_locked && m.gcc_lock_acquires == 1u && m.gcc_lock_releases == 1u);
    CHECK(((m.tlmm_sda[0] >> 2) & 0xfu) == 1u); /* GPIO 52 func 1 = qup1_se5 */
    CHECK(((m.tlmm_scl[0] >> 2) & 0xfu) == 1u); /* GPIO 53 func 1 = qup1_se5 */

    /* Read PTN3222DUK ID (0x22 0x32 0x11) and tuning regs */
    EldenPtn3222State ptn;
    CHECK(elden_usbh_ptn3222_read_state(&hw, &ptn) == ELDEN_USBH_OK);
    CHECK(ptn.id_valid && ptn.id24 == ELDEN_PTN3222_EXPECTED_ID);
    CHECK(ptn.tune_06 == 0x10u && ptn.tune_07 == 0x11u && ptn.tune_08 == 0x12u && ptn.tune_0a == 0x01u);

    /* Apply Lenovo TB322FC C1 long-edge tuning overrides and verify readback */
    CHECK(elden_usbh_ptn3222_apply_long_edge_tuning(&hw) == ELDEN_USBH_OK);
    CHECK(elden_usbh_ptn3222_read_state(&hw, &ptn) == ELDEN_USBH_OK);
    CHECK(ptn.tune_06 == 0x40u && ptn.tune_07 == 0x22u && ptn.tune_08 == 0x65u && ptn.tune_0a == 0x03u);

    /* Release I2C5: SE5 bit dropped, Touch SE4 (BIT 26) + Wrap1 common MUST remain untouched! */
    CHECK(elden_usbh_i2c5_release(&hw) == ELDEN_USBH_OK);
    CHECK((m.gcc[ELDEN_USBH_GCC_WRAP1_VOTE / 4u] & ELDEN_USBH_GCC_WRAP1_SE5_BIT) == 0u);
    CHECK((m.gcc[ELDEN_USBH_GCC_WRAP1_VOTE / 4u] & (ELDEN_USBH_GCC_WRAP1_COMMON | (1u << 26))) ==
          (ELDEN_USBH_GCC_WRAP1_COMMON | (1u << 26)));

    /* Now test cold Wrap1 (no siblings) -> init votes common+SE5, and if Haptics SE6 (BIT 28)
     * arrives mid-flight, release STILL preserves common bits! */
    mock_init_defaults(&m);
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);
    CHECK(elden_usbh_i2c5_init(&hw) == ELDEN_USBH_OK);
    CHECK(hw.i2c5_added_votes == (ELDEN_USBH_GCC_WRAP1_COMMON | ELDEN_USBH_GCC_WRAP1_SE5_BIT));
    m.gcc[ELDEN_USBH_GCC_WRAP1_VOTE / 4u] |= (1u << 28); /* Haptics I2C6 arrives */
    CHECK(elden_usbh_i2c5_release(&hw) == ELDEN_USBH_OK);
    CHECK((m.gcc[ELDEN_USBH_GCC_WRAP1_VOTE / 4u] & ELDEN_USBH_GCC_WRAP1_COMMON) == ELDEN_USBH_GCC_WRAP1_COMMON);
    CHECK((m.gcc[ELDEN_USBH_GCC_WRAP1_VOTE / 4u] & ELDEN_USBH_GCC_WRAP1_SE5_BIT) == 0u);

    /* Cold Wrap1 with zero siblings -> release cleanly drops both SE5 and common bits */
    mock_init_defaults(&m);
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);
    CHECK(elden_usbh_i2c5_init(&hw) == ELDEN_USBH_OK);
    CHECK(elden_usbh_i2c5_release(&hw) == ELDEN_USBH_OK);
    CHECK(m.gcc[ELDEN_USBH_GCC_WRAP1_VOTE / 4u] == 0u);

    /* NACK, Timeout (Cancel + Abort), Bad ID, and Uncertain IRQ handling */
    mock_init_defaults(&m);
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);
    CHECK(elden_usbh_i2c5_init(&hw) == ELDEN_USBH_OK);
    m.i2c_force_nack = true;
    CHECK(elden_usbh_ptn3222_read_state(&hw, &ptn) == ELDEN_USBH_ERR_IO);
    m.i2c_force_nack = false;

    m.i2c_force_timeout = true;
    m.i2c_cancel_acks = false; /* force escalation from CANCEL to ABORT */
    CHECK(elden_usbh_ptn3222_read_state(&hw, &ptn) == ELDEN_USBH_ERR_TIMEOUT);
    CHECK(m.i2c_cancel_count == 1u && m.i2c_abort_count == 1u);
    m.i2c_force_timeout = false;

    m.ptn_regs[ELDEN_PTN3222_REG_ID0] = 0x99u;
    CHECK(elden_usbh_ptn3222_read_state(&hw, &ptn) == ELDEN_USBH_ERR_NODEV);
    CHECK(!ptn.id_valid);

    m.i2c_force_uncertain_irq = true;
    CHECK(elden_usbh_i2c5_write8(&hw, ELDEN_USBH_PTN3222_I2C_ADDR, 0x06u, 0x40u) == ELDEN_USBH_ERR_IO);
    CHECK(!hw.i2c5_ready); /* quarantined on foreign IRQ bit */
    CHECK(elden_usbh_i2c5_release(&hw) == ELDEN_USBH_OK);
}

static void test_xhci_bringup_hilo_and_ports(void)
{
    MockHw m;
    mock_init_defaults(&m);
    EldenUsbHostHw hw;
    EldenUsbHostIo io = make_io(&m);
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);

    CHECK(elden_usbh_dwc3_set_host_mode(&hw, false) == ELDEN_USBH_OK);

    EldenXhciCaps caps;
    CHECK(elden_usbh_xhci_read_caps(&hw, &caps) == ELDEN_USBH_OK);
    CHECK(caps.valid && caps.caplength == 0x20u && caps.hciversion == 0x0110u);
    CHECK(caps.max_slots == 64u && caps.max_intrs == 8u && caps.max_ports == 2u);
    CHECK(caps.ac64 && caps.ppc && caps.max_scratchpad_bufs == 1u);

    /* HCRST + CNR wait */
    CHECK(elden_usbh_xhci_reset(&hw) == ELDEN_USBH_OK);
    CHECK((m.dwc3[(0x20u + ELDEN_XHCI_OP_USBCMD) / 4u] & ELDEN_XHCI_CMD_HCRST) == 0u);
    CHECK((m.dwc3[(0x20u + ELDEN_XHCI_OP_USBSTS) / 4u] & ELDEN_XHCI_STS_CNR) == 0u);

    /* Alignment & parameter guards */
    CHECK(elden_usbh_xhci_configure_op(&hw, 0u, 0x100000000ULL, 0x100001000ULL, true) == ELDEN_USBH_ERR_INVAL);
    CHECK(elden_usbh_xhci_configure_op(&hw, 65u, 0x100000000ULL, 0x100001000ULL, true) == ELDEN_USBH_ERR_INVAL);
    CHECK(elden_usbh_xhci_configure_op(&hw, 32u, 0x100000020ULL, 0x100001000ULL, true) == ELDEN_USBH_ERR_INVAL);
    CHECK(elden_usbh_xhci_configure_op(&hw, 32u, 0x100000000ULL, 0x100001004ULL, true) == ELDEN_USBH_ERR_INVAL);

    /* Configure DCBAAP & CRCR with 64-bit addresses and verify SM8750 HI-BEFORE-LO write order! */
    m.dwc3_wr_log_n = 0u;
    const uint64_t dcbaap = 0x0000000881234000ULL;
    const uint64_t crcr   = 0x0000000881238000ULL;
    CHECK(elden_usbh_xhci_configure_op(&hw, 32u, dcbaap, crcr, true) == ELDEN_USBH_OK);

    int dcbaap_hi_idx = -1, dcbaap_lo_idx = -1, crcr_hi_idx = -1, crcr_lo_idx = -1;
    for (unsigned i = 0; i < m.dwc3_wr_log_n; ++i) {
        if (m.dwc3_wr_log_off[i] == 0x20u + ELDEN_XHCI_OP_DCBAAP + 4u) dcbaap_hi_idx = (int)i;
        if (m.dwc3_wr_log_off[i] == 0x20u + ELDEN_XHCI_OP_DCBAAP)      dcbaap_lo_idx = (int)i;
        if (m.dwc3_wr_log_off[i] == 0x20u + ELDEN_XHCI_OP_CRCR + 4u)   crcr_hi_idx   = (int)i;
        if (m.dwc3_wr_log_off[i] == 0x20u + ELDEN_XHCI_OP_CRCR)        crcr_lo_idx   = (int)i;
    }
    CHECK(dcbaap_hi_idx >= 0 && dcbaap_lo_idx == dcbaap_hi_idx + 1);
    CHECK(m.dwc3_wr_log_val[dcbaap_hi_idx] == 0x00000008u && m.dwc3_wr_log_val[dcbaap_lo_idx] == 0x81234000u);
    CHECK(crcr_hi_idx >= 0 && crcr_lo_idx == crcr_hi_idx + 1);
    CHECK(m.dwc3_wr_log_val[crcr_hi_idx] == 0x00000008u && m.dwc3_wr_log_val[crcr_lo_idx] == 0x81238001u);

    /* Start xHCI -> RS=1, HCH=0 */
    CHECK(elden_usbh_xhci_start(&hw) == ELDEN_USBH_OK);
    CHECK(hw.xhci_running);
    CHECK((m.dwc3[(0x20u + ELDEN_XHCI_OP_USBSTS) / 4u] & ELDEN_XHCI_STS_HCH) == 0u);

    /* Port 0: attach HS device (CCS=1, PP=0 initially to exercise PowerWait -> Reset -> Enabled) */
    const uint32_t p0_off = 0x20u + ELDEN_XHCI_OP_PORTSC_BASE;
    m.dwc3[p0_off / 4u] = ELDEN_XHCI_PORTSC_CCS | ELDEN_XHCI_PORTSC_CSC | (7u << 5); /* PP=0, PLS=Polling */
    m.port_reset_target_speed[0] = EldenXhciSpeedHigh;

    EldenXhciPortResetResult pr;
    CHECK(elden_usbh_xhci_port_reset(&hw, 0u, &pr) == ELDEN_USBH_OK);
    CHECK(pr.state == EldenXhciResetEnabled);
    CHECK(pr.negotiated_speed == EldenXhciSpeedHigh);
    CHECK(pr.final_pls == 0u); /* U0 */
    CHECK(!m.port_ped_clobbered);
    CHECK(!m.port_rw1c_clobbered);

    EldenXhciPortStatus ps;
    CHECK(elden_usbh_xhci_read_portsc(&hw, 0u, &ps) == ELDEN_USBH_OK);
    CHECK(ps.ccs && ps.ped && ps.pp && !ps.pr && !ps.prc && ps.speed == EldenXhciSpeedHigh);

    /* Port 1 (SS port): power off cleanly without touching PED */
    CHECK(elden_usbh_xhci_port_power(&hw, 1u, false) == ELDEN_USBH_OK);
    CHECK(elden_usbh_xhci_read_portsc(&hw, 1u, &ps) == ELDEN_USBH_OK);
    CHECK(!ps.pp && !m.port_ped_clobbered);

    /* Port reset failure modes: disconnected, disconnect mid-reset, timeout */
    m.dwc3[p0_off / 4u] = ELDEN_XHCI_PORTSC_PP; /* CCS=0 */
    CHECK(elden_usbh_xhci_port_reset(&hw, 0u, &pr) == ELDEN_USBH_ERR_NODEV);
    CHECK(pr.state == EldenXhciResetDisconnected);

    m.dwc3[p0_off / 4u] = ELDEN_XHCI_PORTSC_PP | ELDEN_XHCI_PORTSC_CCS;
    m.port_disconnect_on_reset[0] = true;
    CHECK(elden_usbh_xhci_port_reset(&hw, 0u, &pr) == ELDEN_USBH_ERR_NODEV);
    CHECK(pr.state == EldenXhciResetDisconnected);
    m.port_disconnect_on_reset[0] = false;

    m.dwc3[p0_off / 4u] = ELDEN_XHCI_PORTSC_PP | ELDEN_XHCI_PORTSC_CCS;
    m.port_reset_stuck[0] = true;
    CHECK(elden_usbh_xhci_port_reset(&hw, 0u, &pr) == ELDEN_USBH_ERR_TIMEOUT);
    CHECK(pr.state == EldenXhciResetTimeout);
    m.port_reset_stuck[0] = false;

    /* Clean host-to-safe-idle teardown: halts xHCI, restores device role (PRTCAPDIR=2) & QSCRATCH */
    CHECK(elden_usbh_teardown(&hw, true) == ELDEN_USBH_OK);
    CHECK(!hw.xhci_running && !hw.host_mode_active && !hw.qscratch_modified);
    CHECK((m.dwc3[(0x20u + ELDEN_XHCI_OP_USBSTS) / 4u] & ELDEN_XHCI_STS_HCH) != 0u);
    CHECK((m.dwc3[(0x20u + ELDEN_XHCI_OP_CONFIG) / 4u] & 0xffu) == 0u);
    CHECK(((m.dwc3[ELDEN_DWC3_GCTL / 4u] >> 12) & 3u) == ELDEN_DWC3_PRTCAP_DEVICE);
    CHECK((m.qscratch[ELDEN_QSCRATCH_HS_PHY_CTRL / 4u] & ELDEN_QSCRATCH_HS_UTMI_OTG_VBUS_VALID) != 0u);
}

static void test_full_end_to_end_cycle_and_teardown(void)
{
    MockHw m;
    mock_init_defaults(&m);
    EldenUsbHostHw hw;
    EldenUsbHostIo io = make_io(&m);
    CHECK(elden_usbh_init(&hw, &io) == ELDEN_USBH_OK);

    /* Select short-edge port, init I2C5, verify PTN3222, bring up xHCI, reset FS keyboard, then full teardown */
    CHECK(elden_usbh_mux_select(&hw, EldenUsbPortShortEdge) == ELDEN_USBH_OK);
    CHECK(elden_usbh_i2c5_init(&hw) == ELDEN_USBH_OK);
    EldenPtn3222State ptn;
    CHECK(elden_usbh_ptn3222_read_state(&hw, &ptn) == ELDEN_USBH_OK);
    CHECK(ptn.id_valid);

    CHECK(elden_usbh_dwc3_set_host_mode(&hw, false) == ELDEN_USBH_OK);
    CHECK(elden_usbh_xhci_read_caps(&hw, NULL) == ELDEN_USBH_OK);
    CHECK(elden_usbh_xhci_reset(&hw) == ELDEN_USBH_OK);
    CHECK(elden_usbh_xhci_configure_op(&hw, 16u, 0x90000000ULL, 0x90001000ULL, true) == ELDEN_USBH_OK);
    CHECK(elden_usbh_xhci_start(&hw) == ELDEN_USBH_OK);

    const uint32_t p0_off = 0x20u + ELDEN_XHCI_OP_PORTSC_BASE;
    m.dwc3[p0_off / 4u] = ELDEN_XHCI_PORTSC_PP | ELDEN_XHCI_PORTSC_CCS;
    m.port_reset_target_speed[0] = EldenXhciSpeedLow;
    EldenXhciPortResetResult pr;
    CHECK(elden_usbh_xhci_port_reset(&hw, 0u, &pr) == ELDEN_USBH_OK);
    CHECK(pr.state == EldenXhciResetEnabled && pr.negotiated_speed == EldenXhciSpeedLow);

    /* Teardown must restore GPIO 29, release I2C5 GCC vote, restore QSCRATCH, halt xHCI, restore device role */
    CHECK(elden_usbh_teardown(&hw, true) == ELDEN_USBH_OK);
    CHECK(!hw.i2c5_clocks_on && !hw.mux_modified && !hw.host_mode_active && !hw.xhci_running);
    CHECK(m.gcc[ELDEN_USBH_GCC_WRAP1_VOTE / 4u] == 0u);
    CHECK(m.tlmm_mux[0] == ELDEN_USBH_TLMM_PULL_DOWN && m.tlmm_mux[1] == 0u);
    CHECK(((m.dwc3[ELDEN_DWC3_GCTL / 4u] >> 12) & 3u) == ELDEN_DWC3_PRTCAP_DEVICE);
}

int main(void)
{
    RUN_TEST(test_safety_guard_policy);
    RUN_TEST(test_dwc3_id_and_survey);
    RUN_TEST(test_qscratch_and_dwc3_host_mode);
    RUN_TEST(test_gpio29_port_mux);
    RUN_TEST(test_i2c5_ptn3222_and_gcc_sibling_safety);
    RUN_TEST(test_xhci_bringup_hilo_and_ports);
    RUN_TEST(test_full_end_to_end_cycle_and_teardown);
    printf("ALL OK: %u test suites, %u assertions passed\n", g_tests, g_checks);
    return 0;
}

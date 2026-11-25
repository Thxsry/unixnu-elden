// SPDX-License-Identifier: BSD-2-Clause-Patent
// GPI/GSI DMA transport for the Elden NT36536 touch controller (GENI SE4, QUP1). SE4's FIFO interface is disabled by firmware
// (GENI_IF_DISABLE_RO bit0), so bytes only move through the GSI engine. Register map, ring/TRE layout and the init order follow
// mainline drivers/dma/qcom/gpi.c and were proven on the same SoC and SE by the hummer reference port (HummerGsi.c, no code
// copied verbatim; see touch/PLAN.md section 8 for deviations). Everything is polled: no GPI interrupt is wired.
#ifndef ELDEN_NOVATEK_GSI_H
#define ELDEN_NOVATEK_GSI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Distinct negative codes (also listed in touch/PLAN.md). Transfer errors are returned from egsi_xfer, init errors from egsi_init.
enum {
    EGSI_OK = 0,
    EGSI_ERR_PARAM = -22,        // bad arguments / ring geometry
    EGSI_ERR_NOMEM = -12,        // transfer larger than the bounce buffer (never split: a split would drop CS between pieces)
    EGSI_ERR_TIMEOUT = -110,     // a command or a transfer did not complete
    EGSI_ERR_IO = -5,            // engine reported an error / error log set
    EGSI_ERR_NOT_READY = -107,   // egsi_xfer before a successful egsi_init
    EGSI_ERR_NO_GPII = -2000,    // every candidate GPII failed or is owned by someone else
    EGSI_ERR_ALLOC = -2001,      // channel or event ALLOCATE refused
    EGSI_ERR_START = -2002,      // channel START refused
    EGSI_ERR_DEAD = -2003,       // GSI EE disabled or no firmware (STATUS bit0 = 0 / SW_VERSION = 0)
    EGSI_ERR_EVENT = -2004,      // transfer-complete event carried an error code
    EGSI_ERR_SHUTDOWN = -2005,   // channels could not be released: rings must stay allocated (leaked) by the owner
};

#define EGSI_TRE_BYTES 16u
#define EGSI_CH_ELEMS 64u        // dmas cell 4 of spi@a90000 (0x40) and mainline CHAN_TRES
#define EGSI_EV_ELEMS 128u       // qcom,ev-factor = <1> in the Android DT: CHAN_TRES << 1
#define EGSI_EV_BYTES (EGSI_EV_ELEMS * EGSI_TRE_BYTES)
#define EGSI_TX_BYTES (EGSI_CH_ELEMS * EGSI_TRE_BYTES)
#define EGSI_RX_BYTES (EGSI_CH_ELEMS * EGSI_TRE_BYTES)
#define EGSI_RING_BYTES (EGSI_EV_BYTES + EGSI_TX_BYTES + EGSI_RX_BYTES)

#define EGSI_EE_OFFSET 0x10000u  // qcom,gpi-ee-offset in the Android DT
#define EGSI_SEID 4u             // spi@a90000: dmas cell 2
#define EGSI_STREAM_GPI 0xb6u    // gpi_dma1 iommus
#define EGSI_STREAM_QUP 0xa3u    // qupv3_1 iommus

// TRE words. Pure functions so the host test can check them.
enum {
    EGSI_TRE_DMA = 0x10, EGSI_TRE_GO = 0x20, EGSI_TRE_CONFIG0 = 0x22,
    EGSI_TRE_CHAIN = 1u << 0, EGSI_TRE_IEOT = 1u << 9, EGSI_TRE_LINK = 1u << 11,
    EGSI_SPI_DUPLEX = 3,
};

struct egsi_spi_cfg {
    unsigned word_len;   // bits_per_word - 4
    unsigned cpol, cpha;
    unsigned clk_div;    // GENI_SER_M_CLK_CFG divider the SE was programmed with
    unsigned clk_src;    // SE_GENI_CLK_SEL
    unsigned cs;
};

static inline void egsi_tre_config0(uint32_t t[4], const struct egsi_spi_cfg *c)
{
    t[0] = (c->word_len & 0x1fu) | ((uint32_t)c->cpha << 12) | ((uint32_t)c->cpol << 13) | (1u << 24) | (1u << 25);
    t[1] = 0;
    t[2] = (c->clk_div & 0xfffu) | ((c->clk_src & 0xfu) << 16);
    t[3] = ((uint32_t)EGSI_TRE_CONFIG0 << 16) | EGSI_TRE_CHAIN;
}
static inline void egsi_tre_go_duplex(uint32_t t[4], const struct egsi_spi_cfg *c)
{
    t[0] = ((c->cs & 0x7u) << 8) | EGSI_SPI_DUPLEX;
    t[1] = 0;
    t[2] = 0;
    t[3] = ((uint32_t)EGSI_TRE_GO << 16) | EGSI_TRE_CHAIN | EGSI_TRE_LINK;
}
static inline void egsi_tre_dma(uint32_t t[4], uint64_t phys, uint32_t len, int tx)
{
    t[0] = (uint32_t)phys;
    t[1] = (uint32_t)(phys >> 32);
    t[2] = len & 0xffffffu;
    t[3] = ((uint32_t)EGSI_TRE_DMA << 16) | (tx ? EGSI_TRE_IEOT : 0u);
}

// op 0 = clean (CPU wrote, engine reads), 1 = clean+invalidate, 2 = invalidate (engine wrote, CPU reads).
typedef void (*egsi_sync_fn)(void *ctx, void *virt, size_t len, int op);
typedef void (*egsi_delay_fn)(void *ctx, unsigned us);

struct egsi_mem {
    void *virt;
    uint64_t phys;
    size_t len;
};

// Diagnostics, all raw register values; printed by the probe on one or two lines.
enum {
    EGSI_D_GPII, EGSI_D_EE_STATUS, EGSI_D_SW_VERSION, EGSI_D_TRACE, EGSI_D_ERRL_ALLOC, EGSI_D_ERRL_START, EGSI_D_CH0, EGSI_D_CH1,
    EGSI_D_EV, EGSI_D_PRE, EGSI_D_SCRATCH, EGSI_D_SMMU, EGSI_D_EV_RP, EGSI_D_EVN, EGSI_D_XFER_RC, EGSI_D_EV3, EGSI_D_EV2,
    EGSI_D_POLL, EGSI_D_SE, EGSI_D_SMMU_GPI, EGSI_D_SMMU_QUP,
    // Snapshot after a timed-out transfer: ring pointers, GPII interrupt/error state, SE state, SMMU global and bank-0 faults.
    EGSI_D_P_CH0RP, EGSI_D_P_CH1RP, EGSI_D_P_TYPE, EGSI_D_P_SRCCH, EGSI_D_P_SRCEV, EGSI_D_P_IEOB, EGSI_D_P_GLOB, EGSI_D_P_ERRL,
    EGSI_D_P_SESTAT, EGSI_D_P_MIRQ, EGSI_D_P_DMATX, EGSI_D_P_DMARX, EGSI_D_P_MCMD, EGSI_D_P_CLK,
    EGSI_D_P_GFSR, EGSI_D_P_GFSYNR0, EGSI_D_P_GFSYNR1, EGSI_D_P_CBFSR, EGSI_D_P_CBFAR, EGSI_D_P_CBSYNR,
    EGSI_D_MAX
};

struct egsi {
    uintptr_t regs;           // mapped GPI window (0xa00000, 0x60000 bytes)
    uintptr_t se;             // mapped SE4 window
    uintptr_t smmu;           // mapped apps_smmu (0 = skip stream setup)
    unsigned gpii;            // instance in use (1..4)
    unsigned seid;
    int ready;
    int ev_alloc, ch_alloc[2];   // what we own, for shutdown
    unsigned tx_wp, rx_wp, ev_rp, ev_wp;
    struct egsi_mem ev, tx, rx;  // rings (EV 2048... see EGSI_*_BYTES)
    egsi_sync_fn sync;
    egsi_delay_fn delay;
    void *ctx;
    uint32_t diag[EGSI_D_MAX];
};

// rings: three physically contiguous regions aligned to their length. gpii_pref 0 = try 1..4 (skipping owned ones), 1..4 = that one only.
int egsi_init(struct egsi *g, uintptr_t regs, uintptr_t se, uintptr_t smmu, const struct egsi_mem *ev,
    const struct egsi_mem *tx, const struct egsi_mem *rx, unsigned seid, unsigned gpii_pref,
    egsi_sync_fn sync, egsi_delay_fn delay, void *ctx);
// One full-duplex transfer of len bytes through physically contiguous bounce buffers (len <= buffer, never split).
int egsi_xfer(struct egsi *g, const struct egsi_spi_cfg *cfg, void *tx_virt, uint64_t tx_phys,
    void *rx_virt, uint64_t rx_phys, size_t len);
// STOP/RESET/DE_ALLOC only what egsi_init allocated. Returns 0 when nothing stays allocated.
int egsi_shutdown(struct egsi *g);

#ifdef __cplusplus
}
#endif
// Stream-match only (no GPI): give SID 0xb6/0xa3 the UFS identity S2CR; used by the SE-DMA transport (SID 0xa3). Result in diag[EGSI_D_SMMU*].
int egsi_smmu_route(struct egsi *g, uintptr_t smmu);
#endif

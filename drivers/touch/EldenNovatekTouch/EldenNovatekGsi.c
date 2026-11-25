// SPDX-License-Identifier: BSD-2-Clause-Patent
// GPI/GSI DMA transport, see EldenNovatekGsi.h. Order of operations is mainline gpi.c, as proven on hummer (same SoC, same SE4):
// ALLOCATE first, ring context second (ALLOCATE initializes the context), SCRATCH_0 = pair<<16 | SE protocol(SPI=1)<<4 | seid.
// No DE_ALLOC/RESET before ALLOCATE (a free channel must not be deallocated), no writes to probe the EE offset, polling only.
#include "EldenNovatekGsi.h"

// All GPII offsets are relative to ee_base = regs - ee_offset (qcom,gpi-ee-offset 0x10000), so PA = 0xa00000 + off - 0x10000.
#define EGSI_SMMU_MAP_BYTES 0xd0000u   // the probe maps apps_smmu 0x15000000 + 0xd0000
#define CH_CNTXT(n, k) (0x20000u + 0x4000u * (n) + 0x80u * (k))
#define CH_QOS(n, k) (0x2005Cu + 0x4000u * (n) + 0x80u * (k))
#define CH_SCRATCH(n, k) (0x20060u + 0x4000u * (n) + 0x80u * (k))
#define CH_DB(n, k) (0x22000u + 0x4000u * (n) + 0x8u * (k))
#define CH_CMD(n) (0x23008u + 0x4000u * (n))
#define EE_STATUS(n) (0x23000u + 0x4000u * (n))
#define EE_SW_VERSION(n) (0x23044u + 0x4000u * (n))
#define EV_CNTXT(n) (0x21000u + 0x4000u * (n))
#define EV_DB(n) (0x22100u + 0x4000u * (n))
#define EV_CMD(n) (0x23010u + 0x4000u * (n))
#define TYPE_IRQ_MSK(n) (0x23088u + 0x4000u * (n))
#define SRC_CH_IRQ_CLR(n) (0x230A0u + 0x4000u * (n))
#define SRC_EV_CH_IRQ_CLR(n) (0x230A4u + 0x4000u * (n))
#define SRC_IEOB_IRQ_CLR(n) (0x230C0u + 0x4000u * (n))
#define GLOB_IRQ_EN(n) (0x23108u + 0x4000u * (n))
#define GPII_IRQ_EN(n) (0x23120u + 0x4000u * (n))
#define INTSET(n) (0x23180u + 0x4000u * (n))
#define MSI_BASE_LSB(n) (0x23188u + 0x4000u * (n))
#define MSI_BASE_MSB(n) (0x2318Cu + 0x4000u * (n))
#define GPII_SCRATCH_0(n) (0x23400u + 0x4000u * (n))
#define GPII_SCRATCH_1(n) (0x23404u + 0x4000u * (n))
#define SRC_CH_IRQ_MSK(n) (0x23098u + 0x4000u * (n))
#define SRC_EV_CH_IRQ_MSK(n) (0x2309Cu + 0x4000u * (n))
#define SRC_IEOB_IRQ_MSK(n) (0x230B8u + 0x4000u * (n))
#define ERRL(n) (0x23200u + 0x4000u * (n))

#define C_CONFIG 0x00u
#define C_R_LENGTH 0x04u
#define C_BASE_LSB 0x08u
#define C_BASE_MSB 0x0Cu
#define C_RP_LSB 0x10u
#define C_RP_MSB 0x14u
#define C_INT_MOD 0x20u
#define C_MSI_LSB 0x28u
#define C_MSI_MSB 0x2Cu
#define C_RP_UPD_LSB 0x30u
#define C_RP_UPD_MSB 0x34u

#define ST_FREE 0u
#define ST_ALLOCATED 1u
#define ST_STARTED 2u
#define ST_STOPPED 3u
#define ST_ERROR 0xFu
#define CHSTATE(v) (((v) >> 20) & 0xfu)
#define CHSTATE_MASK 0x00f00000u

#define CMD_ALLOCATE 0u
#define CMD_START 1u
#define CMD_STOP 2u
#define CMD_RESET 9u
#define CMD_DE_ALLOC 10u

#define EV_XFER_COMPLETE 0x22u
#define TCE_UNEXP_ERR 16u
#define SE_PROTO_SPI 1u

// Serial engine registers used by geni_se_select_gpi_mode().
#define SE_FORCE_DEFAULT 0x020u
#define SE_OUTPUT_CTRL 0x024u
#define SE_CGC_CTRL 0x028u
#define SE_DMA_MODE_EN 0x258u
#define SE_M_IRQ_EN 0x614u
#define SE_M_IRQ_CLEAR 0x618u
#define SE_S_IRQ_EN 0x644u
#define SE_S_IRQ_CLEAR 0x648u
#define SE_DMA_TX_IRQ_CLR 0xC44u
#define SE_DMA_RX_IRQ_CLR 0xD44u
#define SE_DMA_GENERAL_CFG 0xE30u
#define SE_GSI_EVENT_EN 0xE18u
#define SE_IRQ_EN 0xE1Cu
#define SE_M_IRQ_FIFO_BITS ((1u << 0) | (1u << 30) | (1u << 26) | (1u << 27))

#define POLL_TRIES 1000u         // x 100 us per command
#define XFER_TRIES 400000u       // x 1 us per transfer

static void dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static volatile uint32_t *at(struct egsi *g, uint32_t off) { return (volatile uint32_t *)(g->regs + (off - EGSI_EE_OFFSET)); }
static uint32_t rd(struct egsi *g, uint32_t off) { return *at(g, off); }
static void wr(struct egsi *g, uint32_t off, uint32_t v) { *at(g, off) = v; dsb(); }
static uint32_t se_rd(struct egsi *g, uint32_t off) { return *(volatile uint32_t *)(g->se + off); }
static void se_wr(struct egsi *g, uint32_t off, uint32_t v) { *(volatile uint32_t *)(g->se + off) = v; dsb(); }
static void sync(struct egsi *g, const void *v, size_t len, int op) { if (g->sync && v && len) g->sync(g->ctx, (void *)v, len, op); }
static void wait_us(struct egsi *g, unsigned us) { if (g->delay) g->delay(g->ctx, us); }

static int wait_state(struct egsi *g, uint32_t cntxt, uint32_t want)
{
    for (unsigned i = 0; i < POLL_TRIES; ++i) {
        uint32_t st = CHSTATE(rd(g, cntxt + C_CONFIG));
        if (st == want) return 0;
        if (st == ST_ERROR) return EGSI_ERR_IO;
        wait_us(g, 100);
    }
    return EGSI_ERR_TIMEOUT;
}

static void chan_cmd(struct egsi *g, unsigned ch, unsigned op) { wr(g, CH_CMD(g->gpii), ((uint32_t)op << 24) | (ch & 0xffu)); }

static void program_chan(struct egsi *g, unsigned ch, const struct egsi_mem *ring, uint32_t len)
{
    const unsigned n = g->gpii;
    const uint32_t base = CH_CNTXT(n, ch);
    // mainline writes EL_SIZE | PROTO(GPI=2) and never DIR; CHSTATE written by the engine is kept (read-modify-write).
    wr(g, base + C_CONFIG, (rd(g, base + C_CONFIG) & CHSTATE_MASK) | ((uint32_t)EGSI_TRE_BYTES << 24) | 0x2u);
    wr(g, base + C_R_LENGTH, len);
    wr(g, base + C_BASE_LSB, (uint32_t)ring->phys);
    wr(g, base + C_BASE_MSB, (uint32_t)(ring->phys >> 32));
    wr(g, CH_DB(n, ch) + (C_RP_MSB - C_RP_LSB), (uint32_t)(ring->phys >> 32));
    wr(g, CH_SCRATCH(n, ch), ((uint32_t)(ch ? 0u : 1u) << 16) | (SE_PROTO_SPI << 4) | (g->seid & 0x7u));
    wr(g, CH_SCRATCH(n, ch) + 0x4u, 0);
    wr(g, CH_SCRATCH(n, ch) + 0x8u, 0);
    wr(g, CH_SCRATCH(n, ch) + 0xCu, 0);
    wr(g, CH_QOS(n, ch), 1);
}

static void program_ev(struct egsi *g)
{
    const unsigned n = g->gpii;
    const uint32_t base = EV_CNTXT(n);
    wr(g, base + C_CONFIG, ((uint32_t)EGSI_TRE_BYTES << 24) | (1u << 16) | 0x2u);
    wr(g, base + C_R_LENGTH, EGSI_EV_BYTES);
    wr(g, base + C_BASE_LSB, (uint32_t)g->ev.phys);
    wr(g, base + C_BASE_MSB, (uint32_t)(g->ev.phys >> 32));
    wr(g, EV_DB(n) + (C_RP_MSB - C_RP_LSB), (uint32_t)(g->ev.phys >> 32));
    wr(g, base + C_INT_MOD, 0);
    wr(g, base + C_MSI_LSB, 0);
    wr(g, base + C_MSI_MSB, 0);
    wr(g, base + C_RP_UPD_LSB, 0);
    wr(g, base + C_RP_UPD_MSB, 0);
}

// geni_se_init() + geni_se_select_gpi_mode(), the order the proven reference uses.
static void se_gpi_mode(struct egsi *g)
{
    se_wr(g, SE_GSI_EVENT_EN, 0);
    se_wr(g, SE_M_IRQ_CLEAR, 0xffffffffu);
    se_wr(g, SE_S_IRQ_CLEAR, 0xffffffffu);
    se_wr(g, SE_DMA_TX_IRQ_CLR, 0xffffffffu);
    se_wr(g, SE_DMA_RX_IRQ_CLR, 0xffffffffu);
    se_wr(g, SE_CGC_CTRL, se_rd(g, SE_CGC_CTRL) | 0x7fu);
    se_wr(g, SE_DMA_GENERAL_CFG, se_rd(g, SE_DMA_GENERAL_CFG) | 0xfu);
    se_wr(g, SE_OUTPUT_CTRL, 0x7fu);
    se_wr(g, SE_FORCE_DEFAULT, 1u);
    se_wr(g, SE_IRQ_EN, 0);
    se_wr(g, SE_M_IRQ_EN, se_rd(g, SE_M_IRQ_EN) & ~SE_M_IRQ_FIFO_BITS);
    se_wr(g, SE_S_IRQ_EN, se_rd(g, SE_S_IRQ_EN) & ~1u);
    se_wr(g, SE_DMA_MODE_EN, se_rd(g, SE_DMA_MODE_EN) | 1u);
    se_wr(g, SE_GSI_EVENT_EN, se_rd(g, SE_GSI_EVENT_EN) | 0xfu);
    g->diag[EGSI_D_SE] = (se_rd(g, SE_DMA_MODE_EN) & 1u) | ((se_rd(g, SE_GSI_EVENT_EN) & 0xfu) << 4) | ((se_rd(g, SE_OUTPUT_CTRL) & 0xffu) << 8);
}

// Stream-match for the GPI (0xb6) and QUP (0xa3) streams: copy the S2CR of the exact stream-0x60 (UFS) match into a free SMR slot.
// GR0 only (SMR 0x800 / S2CR 0xc00); context banks are never written. A missing/faulting UFS entry writes nothing.
static int smmu_share(struct egsi *g)
{
    if (!g->smmu) return -1;
    volatile uint32_t *m = (volatile uint32_t *)g->smmu;
    // NUMSMRG may exceed 128 on Qualcomm parts; the extra groups are non-architectural (qcom_smmu_cfg_probe, ShengUfs SmmuTakeover.h).
    unsigned nsmr = m[0x20 / 4] & 0xffu;
    static const uint16_t sids[2] = {EGSI_STREAM_GPI, EGSI_STREAM_QUP};
    if (!nsmr) return -2;
    if (nsmr > 128u) nsmr = 128u;
    uint32_t s2cr = 0;
    int found = 0;
    for (unsigned i = 0; i < nsmr && !found; ++i) {
        uint32_t smr = m[(0x800 + 4 * i) / 4];
        if ((smr & 0x80000000u) && ((0x60u ^ smr) & ~(smr >> 16) & 0x7fffu) == 0) {
            s2cr = m[(0xc00 + 4 * i) / 4];
            found = 1;
        }
    }
    // TYPE 0 (translate through a bank we do not touch) or 1 (bypass); anything else would fault our traffic.
    if (!found || ((s2cr >> 16) & 3u) > 1u) return -3;
    for (unsigned j = 0; j < 2; ++j) {
        unsigned i, freeslot = 0xffffu;
        for (i = 0; i < nsmr; ++i) {
            uint32_t smr = m[(0x800 + 4 * i) / 4];
            if (!(smr & 0x80000000u)) { if (freeslot == 0xffffu) freeslot = i; continue; }
            if (((sids[j] ^ smr) & ~(smr >> 16) & 0x7fffu) == 0) break;
        }
        if (i < nsmr) {   // already matched by the firmware: record which slot and what it maps to (bit 31 = pre-existing)
            g->diag[j ? EGSI_D_SMMU_QUP : EGSI_D_SMMU_GPI] = 0x80000000u | (i << 20) | (m[(0xc00 + 4 * i) / 4] & 0xfffffu);
            continue;
        }
        if (freeslot == 0xffffu) return -4;
        g->diag[j ? EGSI_D_SMMU_QUP : EGSI_D_SMMU_GPI] = (freeslot << 20) | (s2cr & 0xfffffu);
        m[(0xc00 + 4 * freeslot) / 4] = s2cr;
        dsb();
        m[(0x800 + 4 * freeslot) / 4] = 0x80000000u | sids[j];
        dsb();
        if (m[(0x800 + 4 * freeslot) / 4] != (0x80000000u | sids[j])) return -5;
    }
    g->diag[EGSI_D_SMMU] = (s2cr & 0xffffu) | ((uint32_t)nsmr << 24);
    return 0;
}

static int ee_state_stop(struct egsi *g, unsigned ch)
{
    const unsigned n = g->gpii;
    uint32_t st = CHSTATE(rd(g, CH_CNTXT(n, ch)));
    int rc = 0;
    if (st == ST_STARTED) {
        wr(g, SRC_CH_IRQ_CLR(n), 1u << ch);
        chan_cmd(g, ch, CMD_STOP);
        rc = wait_state(g, CH_CNTXT(n, ch), ST_STOPPED);
        if (rc) return rc;
        st = ST_STOPPED;
    }
    if (st == ST_STOPPED) {
        chan_cmd(g, ch, CMD_RESET);
        rc = wait_state(g, CH_CNTXT(n, ch), ST_ALLOCATED);
        if (rc) return rc;
        st = ST_ALLOCATED;
    }
    if (st == ST_ALLOCATED) {
        chan_cmd(g, ch, CMD_DE_ALLOC);
        rc = wait_state(g, CH_CNTXT(n, ch), ST_FREE);
    }
    return rc;
}

int egsi_shutdown(struct egsi *g)
{
    if (!g || !g->regs || !g->gpii) return 0;
    const unsigned n = g->gpii;
    int bad = 0;
    g->ready = 0;
    for (unsigned ch = 0; ch < 2; ++ch) {
        if (!g->ch_alloc[ch]) continue;
        if (ee_state_stop(g, ch) || CHSTATE(rd(g, CH_CNTXT(n, ch))) != ST_FREE) bad = 1;
        else g->ch_alloc[ch] = 0;
    }
    if (g->ev_alloc) {
        if (CHSTATE(rd(g, EV_CNTXT(n))) == ST_ALLOCATED) {
            wr(g, EV_CMD(n), (CMD_RESET << 24));
            wait_state(g, EV_CNTXT(n), ST_ALLOCATED);
            wr(g, EV_CMD(n), (CMD_DE_ALLOC << 24));
            wait_state(g, EV_CNTXT(n), ST_FREE);
        }
        if (CHSTATE(rd(g, EV_CNTXT(n))) != ST_FREE) bad = 1;
        else g->ev_alloc = 0;
    }
    return bad ? EGSI_ERR_SHUTDOWN : 0;
}

static void ee_setup(struct egsi *g)
{
    const unsigned n = g->gpii;
    wr(g, TYPE_IRQ_MSK(n), 0x4fu);
    wr(g, SRC_IEOB_IRQ_MSK(n), 0x1u);
    wr(g, SRC_CH_IRQ_MSK(n), 0x3u);
    wr(g, SRC_EV_CH_IRQ_MSK(n), 0x1u);
    wr(g, GLOB_IRQ_EN(n), 1u);
    wr(g, GPII_IRQ_EN(n), 0xfu);
    wr(g, MSI_BASE_LSB(n), 0);
    wr(g, MSI_BASE_MSB(n), 0);
    wr(g, GPII_SCRATCH_0(n), 0);
    wr(g, GPII_SCRATCH_1(n), 0);
    wr(g, INTSET(n), 1);
    wr(g, ERRL(n), 0);
}

static int try_gpii(struct egsi *g)
{
    const unsigned n = g->gpii;
    uint32_t trace = 0;
    ee_setup(g);
    wr(g, SRC_CH_IRQ_CLR(n), 0x3u);
    wr(g, SRC_IEOB_IRQ_CLR(n), 0x1u);
    wr(g, SRC_EV_CH_IRQ_CLR(n), 1u);
    g->ev_alloc = 1;
    wr(g, EV_CMD(n), (CMD_ALLOCATE << 24));
    int rc = wait_state(g, EV_CNTXT(n), ST_ALLOCATED);
    if (rc) trace |= 1u << 8;     // bit 8: event ALLOCATE did not report (non-fatal in the reference; channels decide)
    program_ev(g);
    g->ev_rp = 0;
    g->ev_wp = EGSI_EV_ELEMS - 1u;
    wr(g, EV_DB(n), (uint32_t)(g->ev.phys + (uint64_t)g->ev_wp * EGSI_TRE_BYTES));
    for (unsigned ch = 0; ch < 2; ++ch) {
        wr(g, SRC_CH_IRQ_CLR(n), 1u << ch);
        g->ch_alloc[ch] = 1;
        chan_cmd(g, ch, CMD_ALLOCATE);
        rc = wait_state(g, CH_CNTXT(n, ch), ST_ALLOCATED);
        if (rc) { trace |= (rc == EGSI_ERR_TIMEOUT ? 1u : 2u) << (2 * ch); g->diag[EGSI_D_TRACE] = trace; return EGSI_ERR_ALLOC; }
        program_chan(g, ch, ch ? &g->rx : &g->tx, ch ? EGSI_RX_BYTES : EGSI_TX_BYTES);
    }
    g->diag[EGSI_D_ERRL_ALLOC] = rd(g, ERRL(n));
    g->diag[EGSI_D_SCRATCH] = rd(g, CH_SCRATCH(n, 0));
    for (unsigned ch = 0; ch < 2; ++ch) {
        wr(g, SRC_CH_IRQ_CLR(n), 1u << ch);
        chan_cmd(g, ch, CMD_START);
        rc = wait_state(g, CH_CNTXT(n, ch), ST_STARTED);
        if (rc) trace |= (rc == EGSI_ERR_TIMEOUT ? 1u : 2u) << (4 + 2 * ch);
    }
    g->diag[EGSI_D_TRACE] = trace;
    g->diag[EGSI_D_ERRL_START] = rd(g, ERRL(n));
    if (trace & 0xf0u) return EGSI_ERR_START;
    g->diag[EGSI_D_CH0] = rd(g, CH_CNTXT(n, 0));
    g->diag[EGSI_D_CH1] = rd(g, CH_CNTXT(n, 1));
    g->diag[EGSI_D_EV] = rd(g, EV_CNTXT(n));
    g->tx_wp = g->rx_wp = 0;
    return 0;
}

int egsi_init(struct egsi *g, uintptr_t regs, uintptr_t se, uintptr_t smmu, const struct egsi_mem *ev,
    const struct egsi_mem *tx, const struct egsi_mem *rx, unsigned seid, unsigned gpii_pref,
    egsi_sync_fn syncfn, egsi_delay_fn delay, void *ctx)
{
    if (!g) return EGSI_ERR_PARAM;
    for (unsigned i = 0; i < EGSI_D_MAX; ++i) g->diag[i] = 0;
    g->ready = g->ev_alloc = g->ch_alloc[0] = g->ch_alloc[1] = 0;
    g->regs = regs; g->se = se; g->smmu = smmu; g->seid = seid; g->sync = syncfn; g->delay = delay; g->ctx = ctx;
    g->gpii = 0;
    if (!regs || !se || !ev || !tx || !rx || !delay || gpii_pref > 4 || seid > 7) return EGSI_ERR_PARAM;
    g->ev = *ev; g->tx = *tx; g->rx = *rx;
    if (!ev->virt || !tx->virt || !rx->virt || !ev->phys || !tx->phys || !rx->phys ||
        ev->len < EGSI_EV_BYTES || tx->len < EGSI_TX_BYTES || rx->len < EGSI_RX_BYTES ||
        (ev->phys & (EGSI_EV_BYTES - 1u)) || (tx->phys & (EGSI_TX_BYTES - 1u)) || (rx->phys & (EGSI_RX_BYTES - 1u)))
        return EGSI_ERR_PARAM;
    // Read-only identity first: a disabled EE or a missing GSI firmware makes every command pointless.
    g->diag[EGSI_D_EE_STATUS] = rd(g, EE_STATUS(1));
    g->diag[EGSI_D_SW_VERSION] = rd(g, EE_SW_VERSION(1));
    if (!(g->diag[EGSI_D_EE_STATUS] & 1u) || !g->diag[EGSI_D_SW_VERSION]) return EGSI_ERR_DEAD;
    int smmu_rc = smmu_share(g);
    if (g->smmu && smmu_rc) g->diag[EGSI_D_SMMU] = 0xdead0000u | (uint32_t)(smmu_rc & 0xffff);
    se_gpi_mode(g);
    int rc = EGSI_ERR_NO_GPII;
    unsigned first = gpii_pref ? gpii_pref : 1u, last = gpii_pref ? gpii_pref : 4u;
    for (unsigned n = first; n <= last; ++n) {
        g->gpii = n;
        g->diag[EGSI_D_GPII] = n;
        g->diag[EGSI_D_PRE] = rd(g, CH_CNTXT(n, 0));
        // An instance whose channel 0 is not free belongs to someone else (bootloader/hypervisor): never touch it.
        if (CHSTATE(g->diag[EGSI_D_PRE]) != ST_FREE) { rc = EGSI_ERR_NO_GPII; continue; }
        rc = try_gpii(g);
        if (!rc) { g->ready = 1; return 0; }
        if (egsi_shutdown(g)) return EGSI_ERR_SHUTDOWN;   // something stays allocated: stop here, caller must keep the rings
    }
    g->gpii = g->ev_alloc || g->ch_alloc[0] || g->ch_alloc[1] ? g->gpii : 0;
    return rc;
}

static void put_tre(const struct egsi_mem *ring, unsigned idx, const uint32_t t[4])
{
    volatile uint32_t *p = (volatile uint32_t *)ring->virt + (size_t)idx * 4u;
    p[0] = t[0]; p[1] = t[1]; p[2] = t[2]; p[3] = t[3];
}

// 1 = our transfer is complete, 0 = keep going; *failed set on an engine error code.
static int take_event(struct egsi *g, unsigned idx, int *failed)
{
    volatile uint32_t *e = (volatile uint32_t *)g->ev.virt + (size_t)idx * 4u;
    const uint32_t d2 = e[2], d3 = e[3];
    if (((d3 >> 16) & 0xffu) != EV_XFER_COMPLETE) return 0;
    g->diag[EGSI_D_EV2] = d2;
    g->diag[EGSI_D_EV3] = d3;
    ++g->diag[EGSI_D_EVN];
    if (((d2 >> 24) & 0xffu) == TCE_UNEXP_ERR) { *failed = EGSI_ERR_EVENT; return 1; }
    return ((d3 >> 24) & 0xffu) == 0;   // channel 0 (TX ring, carries the GO TRE) ends the transaction
}

int egsi_xfer(struct egsi *g, const struct egsi_spi_cfg *cfg, void *tx_virt, uint64_t tx_phys,
    void *rx_virt, uint64_t rx_phys, size_t len)
{
    if (!g || !cfg) return EGSI_ERR_PARAM;
    g->diag[EGSI_D_EVN] = 0;
    g->diag[EGSI_D_POLL] = 0;
    if (!g->ready) return g->diag[EGSI_D_XFER_RC] = (uint32_t)EGSI_ERR_NOT_READY, EGSI_ERR_NOT_READY;
    if (!len || len > 0xffffffu || !tx_phys || !rx_phys) return EGSI_ERR_PARAM;
    const unsigned n = g->gpii;
    const unsigned t0 = g->tx_wp, t1 = (t0 + 1u) % EGSI_CH_ELEMS, t2 = (t0 + 2u) % EGSI_CH_ELEMS, r0 = g->rx_wp;
    uint32_t t[4];
    egsi_tre_config0(t, cfg); put_tre(&g->tx, t0, t);
    egsi_tre_go_duplex(t, cfg); put_tre(&g->tx, t1, t);
    egsi_tre_dma(t, tx_phys, (uint32_t)len, 1); put_tre(&g->tx, t2, t);
    egsi_tre_dma(t, rx_phys, (uint32_t)len, 0); put_tre(&g->rx, r0, t);
    g->tx_wp = (t0 + 3u) % EGSI_CH_ELEMS;
    g->rx_wp = (r0 + 1u) % EGSI_CH_ELEMS;
    sync(g, tx_virt, len, 0);
    sync(g, rx_virt, len, 1);
    sync(g, g->tx.virt, g->tx.len, 0);
    sync(g, g->rx.virt, g->rx.len, 0);
    // RX doorbell first, then TX: the GO TRE releases the paired RX ring.
    wr(g, CH_DB(n, 1), (uint32_t)(g->rx.phys + (uint64_t)g->rx_wp * EGSI_TRE_BYTES));
    wr(g, CH_DB(n, 0), (uint32_t)(g->tx.phys + (uint64_t)g->tx_wp * EGSI_TRE_BYTES));
    int done = 0, failed = 0;
    const uint32_t evb = (uint32_t)g->ev.phys;
    for (unsigned i = 0; i < XFER_TRIES && !done; ++i) {
        const uint32_t hw = rd(g, EV_CNTXT(n) + C_RP_LSB);
        g->diag[EGSI_D_EV_RP] = hw;
        unsigned hw_idx = g->ev_rp;
        if (hw >= evb && hw < evb + EGSI_EV_BYTES) hw_idx = (hw - evb) / EGSI_TRE_BYTES;
        int progressed = 0;
        while (g->ev_rp != hw_idx) {
            sync(g, (uint8_t *)g->ev.virt + (size_t)g->ev_rp * EGSI_TRE_BYTES, EGSI_TRE_BYTES, 2);
            done = take_event(g, g->ev_rp, &failed);
            g->ev_rp = (g->ev_rp + 1u) % EGSI_EV_ELEMS;
            g->ev_wp = (g->ev_wp + 1u) % EGSI_EV_ELEMS;
            progressed = 1;
            if (done) break;
        }
        if (progressed) wr(g, EV_DB(n), (uint32_t)(g->ev.phys + (uint64_t)g->ev_wp * EGSI_TRE_BYTES));
        g->diag[EGSI_D_POLL] = i;
        if (!done) wait_us(g, 1);
    }
    if (!done) {
        g->diag[EGSI_D_P_CH0RP] = rd(g, CH_CNTXT(n, 0) + C_RP_LSB);
        g->diag[EGSI_D_P_CH1RP] = rd(g, CH_CNTXT(n, 1) + C_RP_LSB);
        g->diag[EGSI_D_P_TYPE] = rd(g, 0x23080u + 0x4000u * n);
        g->diag[EGSI_D_P_SRCCH] = rd(g, 0x23090u + 0x4000u * n);
        g->diag[EGSI_D_P_SRCEV] = rd(g, 0x23094u + 0x4000u * n);
        g->diag[EGSI_D_P_IEOB] = rd(g, 0x230B0u + 0x4000u * n);
        g->diag[EGSI_D_P_GLOB] = rd(g, 0x23100u + 0x4000u * n);
        g->diag[EGSI_D_P_ERRL] = rd(g, ERRL(n));
        g->diag[EGSI_D_P_SESTAT] = se_rd(g, 0x040u);    // SE_GENI_STATUS
        g->diag[EGSI_D_P_MIRQ] = se_rd(g, 0x610u);      // SE_GENI_M_IRQ_STATUS
        g->diag[EGSI_D_P_DMATX] = se_rd(g, 0xC40u);     // SE_DMA_TX_IRQ_STAT
        g->diag[EGSI_D_P_DMARX] = se_rd(g, 0xD40u);     // SE_DMA_RX_IRQ_STAT
        g->diag[EGSI_D_P_MCMD] = se_rd(g, 0x600u);      // SE_GENI_M_CMD0
        g->diag[EGSI_D_P_CLK] = se_rd(g, 0x048u);       // GENI_SER_M_CLK_CFG
        if (g->smmu) {   // read-only: GR0 sGFSR/sGFSYNR0/1, context bank 0 FSR/FAR/FSYNR0 (bank page = NUMPAGE pages above GR0)
            volatile uint32_t *m = (volatile uint32_t *)g->smmu;
            g->diag[EGSI_D_P_GFSR] = m[0x48 / 4];
            g->diag[EGSI_D_P_GFSYNR0] = m[0x50 / 4];
            g->diag[EGSI_D_P_GFSYNR1] = m[0x54 / 4];
            const uint32_t idr1 = m[0x24 / 4];
            const uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
            if (!(idr1 >> 31) && pages <= 128u && (pages + 1u) * 4096u <= EGSI_SMMU_MAP_BYTES) {
                volatile uint32_t *cb = m + (pages * 4096u) / 4;
                g->diag[EGSI_D_P_CBFSR] = cb[0x58 / 4];
                g->diag[EGSI_D_P_CBFAR] = cb[0x60 / 4];
                g->diag[EGSI_D_P_CBSYNR] = cb[0x68 / 4];
            }
        }
        g->diag[EGSI_D_CH0] = rd(g, CH_CNTXT(n, 0));
        g->diag[EGSI_D_CH1] = rd(g, CH_CNTXT(n, 1));
        g->diag[EGSI_D_ERRL_START] = rd(g, ERRL(n));
        g->ready = 0;     // ring state unknown after a lost transfer: refuse further transfers until re-init
        g->diag[EGSI_D_XFER_RC] = (uint32_t)EGSI_ERR_TIMEOUT;
        return EGSI_ERR_TIMEOUT;
    }
    sync(g, rx_virt, len, 2);
    if (failed) { g->ready = 0; g->diag[EGSI_D_XFER_RC] = (uint32_t)failed; return failed; }
    g->diag[EGSI_D_XFER_RC] = 0;
    return 0;
}

int egsi_smmu_route(struct egsi *g, uintptr_t smmu)
{
    if (!g || !smmu) return EGSI_ERR_PARAM;
    for (unsigned i = 0; i < EGSI_D_MAX; ++i) g->diag[i] = 0;
    g->smmu = smmu;
    int rc = smmu_share(g);
    if (rc) g->diag[EGSI_D_SMMU] = 0xdead0000u | (uint32_t)(rc & 0xffff);
    return rc;
}

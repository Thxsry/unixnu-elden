// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "EldenNovatekSpi4.h"
#include "Sm8750Qup1Resources.h"
#include "EldenNovatekTouch.h"

#include <string.h>

enum {
    AcquiredAhb = 1u << 0,
    AcquiredRoot = 1u << 1,
    AcquiredEngine = 1u << 2,
    AcquiredPins = 1u << 3,
    AcquiredEvents = 1u << 4,
    AcquiredGsi = ELDEN_TOUCH_SPI4_GSI_OWNED,
    ClockOff = 1u << 31,
    AhbHardwareGating = 1u << 1,
    RootUpdate = 1u << 0,
    RootForceEnable = 1u << 1,
    RootSourceAndMode = 0x3700,
    RootDivider = 0x1f,
    RootTcxoDivideOne = 1,
    TcxoHz = 19200000,
    TouchSpiHz = 9600000,
    PinMuxPullDrive = 0x1ff,
    PinOutputEnable = 1u << 9,
    PinIrqConfig = 0x8,
    PinIrqStatus = 0xc,
    PinIrqEnable = 1u << 0,
    PinIrqPolarity = 1u << 1,
    PinIrqDetection = 3u << 2,
    PinIrqFalling = 2u << 2,
    PinIrqRawStatusEnable = 1u << 4,
    PinIrqWakeEnable = 1u << 7,
    PinIrqTargetMask = 7u << 8,   // SM8750 TLMM TARGET_PROC is bits 8..10 (Linux 12b8a672d2aa)
    PinIrqTargetApss = 3u << 8,   // APSS/KPSS summary IRQ (GIC SPI 208 = INTID 240)
    PinIrqExternalEnable = PinIrqEnable | PinIrqWakeEnable,
    PinIrqEventMask = PinIrqPolarity | PinIrqDetection | PinIrqRawStatusEnable,
    PinIrqEventConfig = PinIrqPolarity | PinIrqFalling | PinIrqRawStatusEnable,
    PinIrqPending = 1u << 0,
    TouchIrqGpio = 162,
    GeniSecondaryActive = 1u << 12,
};

// Elden's touch-spi-data-state, touch-spi-cs-state and touch-irq-state.
static const struct {
    unsigned gpio;
    uint32_t mask;
    uint32_t active;
} pins[] = {
    {48, PinMuxPullDrive, 0x85},
    {49, PinMuxPullDrive, 0x85},
    {50, PinMuxPullDrive, 0x85},
    {51, PinMuxPullDrive, 0x87},
    {TouchIrqGpio, PinMuxPullDrive | PinOutputEnable, 0xc3},
};

_Static_assert(sizeof(pins) / sizeof(pins[0]) ==
    sizeof(((struct elden_touch_spi4 *)0)->pin_config) / sizeof(uint32_t),
    "snapshot has one slot per Elden pin");

static uint32_t
read32(const struct geni_io *io, uint32_t reg)
{
    return io->rd(io->ctx, reg);
}

static void
update32(const struct geni_io *io, uint32_t reg, uint32_t mask, uint32_t value)
{
    uint32_t previous = read32(io, reg);
    uint32_t next = (previous & ~mask) | (value & mask);
    if (next != previous) {
        io->wr(io->ctx, reg, next);
    }
}

static int
wait32(const struct geni_io *io, uint32_t reg, uint32_t mask, uint32_t expected)
{
    for (unsigned i = 0; i < 500; ++i) {
        if ((read32(io, reg) & mask) == expected) {
            return 0;
        }
        io->delay_us(io->ctx, 2);
    }
    return GENI_ERR_TIMEOUT;
}

static int
wait_ahb(const struct geni_io *gcc, uint32_t reg)
{
    // Linux clk-branch skips the halt check for hardware-gated AHB clocks.
    return (read32(gcc, reg) & AhbHardwareGating) ? 0 : wait32(gcc, reg, ClockOff, 0);
}

static int
program_root(const struct geni_io *gcc, uint32_t config)
{
    const uint32_t root = SM8750_GCC_QUP1_SE4_ROOT;
    int error = wait32(gcc, root, RootUpdate, 0);
    if (error) {
        return error;
    }
    update32(gcc, root, RootForceEnable, RootForceEnable);
    error = wait32(gcc, root, ClockOff, 0);
    if (!error) {
        update32(gcc, SM8750_GCC_QUP1_SE4_CONFIG, RootSourceAndMode | RootDivider, config);
        error = wait32(gcc, SM8750_GCC_QUP1_SE4_CONFIG, RootSourceAndMode | RootDivider,
            config & (RootSourceAndMode | RootDivider));
    }
    if (!error) {
        update32(gcc, root, RootUpdate, RootUpdate);
        error = wait32(gcc, root, RootUpdate, 0);
    }
    update32(gcc, root, RootForceEnable, 0);
    int released = wait32(gcc, root, RootForceEnable, 0);
    return error ? error : released;
}

static uint32_t
pin_reg(unsigned index)
{
    return pins[index].gpio * SM8750_TLMM_GPIO_STRIDE;
}

static int
set_pins(struct elden_touch_spi4 *bus, int restore)
{
    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
        uint32_t value = restore ? bus->pin_config[i] : pins[i].active;
        update32(&bus->tlmm, pin_reg(i), pins[i].mask, value);
        if ((read32(&bus->tlmm, pin_reg(i)) & pins[i].mask) != (value & pins[i].mask)) {
            return GENI_ERR_IO;
        }
    }
    return 0;
}

static uint32_t
touch_irq_reg(uint32_t offset)
{
    return TouchIrqGpio * SM8750_TLMM_GPIO_STRIDE + offset;
}

static int
restore_events(struct elden_touch_spi4 *bus)
{
    const struct geni_io *tlmm = &bus->tlmm;
    uint32_t config = touch_irq_reg(PinIrqConfig);
    if (bus->irq_routed) {
        update32(tlmm, config, PinIrqEnable, 0);
        bus->irq_routed = 0;
    }
    if (read32(tlmm, config) & PinIrqExternalEnable) {
        return ELDEN_TOUCH_SPI4_BUSY;
    }
    update32(tlmm, config, PinIrqEventMask, bus->irq_config);
    if ((read32(tlmm, config) & PinIrqEventMask) != bus->irq_config) {
        return GENI_ERR_IO;
    }
    tlmm->wr(tlmm->ctx, touch_irq_reg(PinIrqStatus), 0);
    bus->acquired &= ~AcquiredEvents;
    return 0;
}

int
elden_touch_spi4_arm_irq(struct elden_touch_spi4 *bus)
{
    if (!bus || !(bus->acquired & AcquiredEvents)) {
        return GENI_ERR_PARAM;
    }
    const struct geni_io *tlmm = &bus->tlmm;
    uint32_t config = touch_irq_reg(PinIrqConfig);
    const uint32_t mask = PinIrqEventMask | PinIrqEnable | PinIrqWakeEnable | PinIrqTargetMask;
    const uint32_t want = PinIrqEventConfig | PinIrqEnable | PinIrqTargetApss;
    tlmm->wr(tlmm->ctx, touch_irq_reg(PinIrqStatus), 0);
    update32(tlmm, config, mask, want);
    if ((read32(tlmm, config) & mask) != want) {
        update32(tlmm, config, PinIrqEnable, 0);
        return GENI_ERR_IO;
    }
    bus->irq_routed = 1;
    return 0;
}

void
elden_touch_spi4_disarm_irq(struct elden_touch_spi4 *bus)
{
    if (!bus || !bus->irq_routed) {
        return;
    }
    const struct geni_io *tlmm = &bus->tlmm;
    update32(tlmm, touch_irq_reg(PinIrqConfig), PinIrqEnable, 0);
    tlmm->wr(tlmm->ctx, touch_irq_reg(PinIrqStatus), 0);
    bus->irq_routed = 0;
}

int
elden_touch_spi4_arm_events(struct elden_touch_spi4 *bus)
{
    if (!bus || !(bus->acquired & AcquiredPins)) {
        return GENI_ERR_PARAM;
    }
    const struct geni_io *tlmm = &bus->tlmm;
    uint32_t config = touch_irq_reg(PinIrqConfig);
    uint32_t current = read32(tlmm, config);
    if ((bus->acquired & AcquiredEvents) || (current & PinIrqExternalEnable)) {
        return ELDEN_TOUCH_SPI4_BUSY;
    }
    bus->irq_config = current & PinIrqEventMask;
    bus->acquired |= AcquiredEvents;
    // RAW_STATUS_EN latches the edge with the GIC and PDC routes disabled.
    update32(tlmm, config, PinIrqEventMask, PinIrqEventConfig);
    if ((read32(tlmm, config) & PinIrqEventMask) != PinIrqEventConfig) {
        int cleanup = restore_events(bus);
        return cleanup ? cleanup : GENI_ERR_IO;
    }
    // Configuring the raw latch can set INTR_STATUS without a real edge.
    tlmm->wr(tlmm->ctx, touch_irq_reg(PinIrqStatus), 0);
    return 0;
}

int
elden_touch_spi4_take_event(struct elden_touch_spi4 *bus)
{
    if (!bus || !(bus->acquired & AcquiredEvents)) {
        return GENI_ERR_PARAM;
    }
    const struct geni_io *tlmm = &bus->tlmm;
    uint32_t config = read32(tlmm, touch_irq_reg(PinIrqConfig));
    const uint32_t expected = bus->irq_routed ? (PinIrqEventConfig | PinIrqEnable) : PinIrqEventConfig;
    if ((config & (PinIrqEventMask | PinIrqExternalEnable)) != expected) {
        return ELDEN_TOUCH_SPI4_BUSY;
    }
    uint32_t status = touch_irq_reg(PinIrqStatus);
    if (!(read32(tlmm, status) & PinIrqPending)) {
        return 0;
    }
    tlmm->wr(tlmm->ctx, status, 0);
    return 1;
}


// ---- GSI transport ------------------------------------------------------------------------------------------------------------
static void
gsi_delay(void *context, unsigned us)
{
    struct elden_touch_spi4 *bus = context;
    bus->spi.se.delay_us(bus->spi.se.ctx, us);
}

static int
gsi_transfer(void *context, const uint8_t *tx, uint8_t *rx, size_t len)
{
    struct elden_touch_spi4 *bus = context;
    const struct elden_touch_gsi_provider *p = bus->gsi_provider;
    size_t room = p->tx_data.len < p->rx_data.len ? p->tx_data.len : p->rx_data.len;
    int rc;
    if (!tx || !len) {
        rc = GENI_ERR_PARAM;
    } else if (len > room) {
        rc = EGSI_ERR_NOMEM;       // never split: CS would toggle between the pieces
    } else {
        memcpy(p->tx_data.virt, tx, len);
        rc = egsi_xfer(&bus->gsi, &bus->gsi_cfg, p->tx_data.virt, p->tx_data.phys, p->rx_data.virt, p->rx_data.phys, len);
        if (!rc && rx) {
            memcpy(rx, p->rx_data.virt, len);
        }
    }
    if (bus->gsi_transfers++ == 0) {
        bus->gsi_first_rc = rc;
    }
    bus->gsi_last_rc = rc;
    if (rc) {
        ++bus->gsi_failures;
    }
    return rc;
}

// SE-DMA cache hooks: the provider's sync (op 0 clean, 1 clean+invalidate, 2 invalidate).
static void sedma_clean(void *ctx, void *virt, size_t len)
{
    const struct elden_touch_gsi_provider *p = ((struct elden_touch_spi4 *)ctx)->gsi_provider;
    if (p && p->sync) p->sync(p->sync_ctx, virt, len, 0);
}
static void sedma_clean_inval(void *ctx, void *virt, size_t len)
{
    const struct elden_touch_gsi_provider *p = ((struct elden_touch_spi4 *)ctx)->gsi_provider;
    if (p && p->sync) p->sync(p->sync_ctx, virt, len, 1);
}
static void sedma_inval(void *ctx, void *virt, size_t len)
{
    const struct elden_touch_gsi_provider *p = ((struct elden_touch_spi4 *)ctx)->gsi_provider;
    if (p && p->sync) p->sync(p->sync_ctx, virt, len, 2);
}

static int
gsi_start(struct elden_touch_spi4 *bus)
{
    const struct elden_touch_gsi_provider *p = bus->gsi_provider;
    // TouchComm-style transfers are mode 0, 8 bits; the divider and source are what the SE was programmed with.
    bus->gsi_cfg = (struct egsi_spi_cfg){
        .word_len = 8 - GENI_WORD_LEN_MIN, .cpol = 0, .cpha = 0,
        .clk_div = (read32(&bus->spi.se, GENI_SER_M_CLK_CFG) >> GENI_CLK_DIV_SHIFT) & GENI_CLK_DIV_MAX,
        .clk_src = read32(&bus->spi.se, SE_GENI_CLK_SEL) & 7u, .cs = 0};
    bus->gsi_first_rc = 0x7fffffff;
    bus->acquired |= AcquiredGsi;
    int rc = egsi_init(&bus->gsi, p->gpi_regs, p->se_regs, p->smmu_regs, &p->ev, &p->tx_ring, &p->rx_ring, EGSI_SEID, p->gpii,
        p->sync, gsi_delay, bus);
    bus->gsi_init_rc = rc;
    if (rc) {
        return rc;
    }
    struct elden_touch_transport transport = {bus, gsi_transfer};
    elden_touch_bind_transport(&bus->spi, &transport);
    bus->gsi_mode = 1;
    return 0;
}

static int
gsi_stop(struct elden_touch_spi4 *bus)
{
    if (!(bus->acquired & AcquiredGsi)) {
        return 0;
    }
    elden_touch_bind_transport(&bus->spi, 0);
    bus->gsi_mode = 0;
    int rc = egsi_shutdown(&bus->gsi);
    if (rc) {
        return rc;     // channels may still be live: ownership (and the provider's memory) stays
    }
    bus->acquired &= ~AcquiredGsi;
    return 0;
}

int
elden_touch_spi4_stop(struct elden_touch_spi4 *bus)
{
    if (!bus) {
        return GENI_ERR_PARAM;
    }
    const struct geni_io *gcc = &bus->gcc;
    int gsi_error = gsi_stop(bus);
    if (gsi_error) {
        return gsi_error;
    }
    if (bus->acquired & AcquiredEngine) {
        uint32_t votes = read32(gcc, SM8750_GCC_QUP1_VOTES);
        uint32_t branch = read32(gcc, SM8750_GCC_QUP1_SE4_BRANCH);
        if ((votes & SM8750_GCC_QUP1_SE4_VOTE) && !(branch & ClockOff) &&
            (read32(&bus->spi.se, SE_GENI_STATUS) & (GENI_STATUS_M_ACTIVE | GeniSecondaryActive))) {
            return ELDEN_TOUCH_SPI4_BUSY;
        }
        update32(gcc, SM8750_GCC_QUP1_VOTES, SM8750_GCC_QUP1_SE4_VOTE, 0);
        int error = wait32(gcc, SM8750_GCC_QUP1_VOTES, SM8750_GCC_QUP1_SE4_VOTE, 0);
        if (!error) {
            error = wait32(gcc, SM8750_GCC_QUP1_SE4_BRANCH, ClockOff, ClockOff);
        }
        if (error) {
            return error;
        }
        bus->acquired &= ~AcquiredEngine;
    }
    if (bus->acquired & AcquiredEvents) {
        int error = restore_events(bus);
        if (error) {
            return error;
        }
    }
    if (bus->acquired & AcquiredPins) {
        int error = set_pins(bus, 1);
        if (error) {
            return error;
        }
        bus->acquired &= ~AcquiredPins;
    }
    if (bus->acquired & AcquiredRoot) {
        int error = program_root(gcc, bus->root_config);
        if (error) {
            return error;
        }
        bus->acquired &= ~AcquiredRoot;
    }
    if (bus->acquired & AcquiredAhb) {
        update32(gcc, SM8750_GCC_QUP1_VOTES, bus->added_ahb_votes, 0);
        int error = wait32(gcc, SM8750_GCC_QUP1_VOTES, bus->added_ahb_votes, 0);
        if (error) {
            return error;
        }
        bus->acquired &= ~AcquiredAhb;
    }
    return 0;
}

int
elden_touch_spi4_start(struct elden_touch_spi4 *bus)
{
    if (!bus || !bus->gcc.rd || !bus->gcc.wr || !bus->gcc.delay_us ||
        !bus->tlmm.rd || !bus->tlmm.wr || !bus->spi.se.rd || !bus->spi.se.wr ||
        !bus->spi.se.delay_us || !bus->spi.wrapper.rd) {
        return GENI_ERR_PARAM;
    }
    const struct geni_io *gcc = &bus->gcc;
    uint32_t votes = read32(gcc, SM8750_GCC_QUP1_VOTES);
    if (bus->acquired || (votes & SM8750_GCC_QUP1_SE4_VOTE) ||
        !(read32(gcc, SM8750_GCC_QUP1_SE4_BRANCH) & ClockOff) ||
        (read32(gcc, SM8750_GCC_QUP1_SE4_ROOT) & (RootForceEnable | RootUpdate)) ||
        (read32(&bus->tlmm, touch_irq_reg(PinIrqConfig)) & PinIrqExternalEnable)) {
        return ELDEN_TOUCH_SPI4_BUSY;
    }
    bus->gsi_mode = 0;
    bus->gsi_init_rc = 0;
    bus->gsi_transfers = bus->gsi_failures = 0;
    bus->gsi_first_rc = 0x7fffffff;
    bus->gsi_last_rc = 0;
    bus->root_config = read32(gcc, SM8750_GCC_QUP1_SE4_CONFIG);
    if (bus->root_config & RootSourceAndMode) {
        // Restore only a qualified parked root. A PLL parent may be off.
        return GENI_ERR_NOTSUP;
    }

    // Wrap1 core + core_2x (gcc-sm8750.c, vote bits 19/18, halt 0x23148/0x2315c, BRANCH_HALT_VOTED): the GPI's data engine and the SE
    // command path run on them; with only the AHB votes GSI commands complete but a doorbell is never acted on (root-75). Hummer votes them too.
    const uint32_t wrap_votes = SM8750_GCC_QUP1_AHB_VOTES | (1u << 18) | (1u << 19);
    bus->added_ahb_votes = wrap_votes & ~votes;
    bus->acquired = AcquiredAhb;
    update32(gcc, SM8750_GCC_QUP1_VOTES, wrap_votes, wrap_votes);
    int error = wait32(gcc, SM8750_GCC_QUP1_VOTES, wrap_votes, wrap_votes);
    if (!error) {
        error = wait_ahb(gcc, SM8750_GCC_QUP1_M_AHB);
    }
    if (!error) {
        error = wait_ahb(gcc, SM8750_GCC_QUP1_S_AHB);
    }
    if (!error) {
        error = wait32(gcc, 0x23148u, ClockOff, 0);      // core
    }
    if (!error) {
        error = wait32(gcc, 0x2315cu, ClockOff, 0);      // core_2x
    }
    if (!error) {
        bus->acquired |= AcquiredRoot;
        error = program_root(gcc, RootTcxoDivideOne);
    }
    if (!error) {
        bus->acquired |= AcquiredEngine;
        update32(gcc, SM8750_GCC_QUP1_VOTES, SM8750_GCC_QUP1_SE4_VOTE, SM8750_GCC_QUP1_SE4_VOTE);
        error = wait32(gcc, SM8750_GCC_QUP1_VOTES, SM8750_GCC_QUP1_SE4_VOTE, SM8750_GCC_QUP1_SE4_VOTE);
    }
    if (!error) {
        error = wait32(gcc, SM8750_GCC_QUP1_SE4_BRANCH, ClockOff, 0);
    }
    if (!error && (read32(&bus->spi.se, SE_GENI_STATUS) & (GENI_STATUS_M_ACTIVE | GeniSecondaryActive))) {
        error = ELDEN_TOUCH_SPI4_BUSY;
    }
    if (!error) {
        // Initialize the controller in SPI mode 0 before connecting the pads.
        bus->spi.poll_only = 1;
        const struct elden_touch_gsi_provider *p = bus->gsi_provider;
        if (p && p->gpi_regs && p->se_regs && p->tx_data.virt && p->rx_data.virt && geni_spi_read_info(&bus->spi) == 0 &&
            bus->spi.info.fifo_disabled) {
            // FIFO interface locked by firmware: geni_spi_init's DMA-mode branch selects the DMA/GSI mode of the engine and needs
            // buffer descriptors; the GSI transport replaces every geni_spi_transfer (see gsi_start), none is ever issued here.
            size_t room = p->tx_data.len < p->rx_data.len ? p->tx_data.len : p->rx_data.len;
            bus->spi.use_dma = 1;
            bus->spi.dma.tx_virt = p->tx_data.virt;
            bus->spi.dma.rx_virt = p->rx_data.virt;
            bus->spi.dma.tx_phys = p->tx_data.phys;
            bus->spi.dma.rx_phys = p->rx_data.phys;
            bus->spi.dma.size = room;
            if (p->se_dma) {
                // SE DMA (jerry-2009/UNIXNU_elden EldenNvt36536, hardware-proven on this tablet): the SE's own DMA master on SID 0xa3,
                // top-level SE IRQ enables kept (poll_only 2), every geni_spi_transfer goes through transfer_dma. No GPI involvement.
                bus->spi.poll_only = 2;
                bus->spi.dma.ctx = bus;
                bus->spi.dma.clean = sedma_clean;
                bus->spi.dma.clean_inval = sedma_clean_inval;
                bus->spi.dma.inval = sedma_inval;
                bus->gsi_init_rc = p->smmu_regs ? egsi_smmu_route(&bus->gsi, p->smmu_regs) : 0;
                bus->gsi_mode = 2;
            } else {
                bus->gsi_mode = -1;      // requested; becomes 1 when egsi_init succeeded
            }
        }
        error = geni_spi_init(&bus->spi);
    }
    if (!error) {
        error = geni_spi_set_clock(&bus->spi, TouchSpiHz, TcxoHz, 0);
    }
    if (!error) {
        unsigned divider = TcxoHz / (TouchSpiHz * bus->spi.oversampling);
        uint32_t expected = (divider << GENI_CLK_DIV_SHIFT) | GENI_SER_CLK_EN;
        if ((read32(&bus->spi.se, SE_GENI_CLK_SEL) & 7u) != 0 ||
            read32(&bus->spi.se, GENI_SER_M_CLK_CFG) != expected ||
            (bus->spi.poll_only == 1 && read32(&bus->spi.se, SE_IRQ_EN) != 0)) {
            error = GENI_ERR_IO;
        }
    }
    if (!error) {
        for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
            bus->pin_config[i] = read32(&bus->tlmm, pin_reg(i));
        }
        bus->acquired |= AcquiredPins;
        error = set_pins(bus, 0);
    }
    if (!error && bus->gsi_mode == -1) {
        bus->gsi_mode = 0;
        error = gsi_start(bus);
    }
    if (!error) {
        return 0;
    }
    int cleanup = elden_touch_spi4_stop(bus);
    return cleanup ? cleanup : error;
}

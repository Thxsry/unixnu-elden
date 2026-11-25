// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef ELDEN_NOVATEK_SPI4_H
#define ELDEN_NOVATEK_SPI4_H

#ifdef __cplusplus
extern "C" {
#endif

#include "GeniSpi.h"
#include "EldenNovatekGsi.h"

enum { ELDEN_TOUCH_SPI4_BUSY = -16 };
// bus->acquired bit: the GSI channels are (or may still be) allocated; the provider keeps their memory until it clears.
enum { ELDEN_TOUCH_SPI4_GSI_OWNED = 1u << 5 };

// Optional GSI/GPI DMA resources, supplied by the provider before start. Needed only when SE4's FIFO interface is disabled by
// firmware (GENI_IF_DISABLE_RO bit0); without it that case still returns GENI_ERR_NOTSUP. All memory is physically contiguous and
// stays owned by the provider until elden_touch_spi4_stop() returned 0 (a failed GSI shutdown means the engine may still DMA).
struct elden_touch_gsi_provider {
    uintptr_t gpi_regs;                  // mapped GPI window, 0xa00000 + 0x60000
    uintptr_t se_regs;                   // mapped SE4 window (same mapping as bus->spi.se)
    uintptr_t smmu_regs;                 // mapped apps_smmu GR0, 0 = skip stream setup
    struct egsi_mem ev, tx_ring, rx_ring;   // EGSI_EV_BYTES / EGSI_TX_BYTES / EGSI_RX_BYTES, aligned to their size
    struct egsi_mem tx_data, rx_data;    // bounce buffers; one transfer never exceeds min(len) of the two
    egsi_sync_fn sync;                   // cache maintenance, see EldenNovatekGsi.h
    void *sync_ctx;
    unsigned gpii;                       // 0 = first free of 1..4
    int se_dma;                          // 1: use the SE's own DMA master (SID 0xa3) through geni_spi_transfer instead of GPI/GSI
};

struct elden_touch_spi4 {
    struct geni_io gcc;
    struct geni_io tlmm;
    struct geni_spi spi;
    uint32_t added_ahb_votes;
    uint32_t root_config;
    uint32_t pin_config[5];
    uint32_t irq_config;
    unsigned acquired;
    int irq_routed;                      // 1 when GPIO 162 is routed to APSS TLMM summary IRQ (GIC INTID 240)
    // GSI transport (used when gsi_mode): the provider sets gsi_provider before start, everything else is output.
    const struct elden_touch_gsi_provider *gsi_provider;
    int gsi_mode;                        // 1 once the GSI path is the bus transport
    int gsi_init_rc;                     // egsi_init result (0 = ok)
    int gsi_first_rc;                    // result of the first transfer through GSI (0x7fffffff = none yet)
    int gsi_last_rc;
    uint32_t gsi_transfers, gsi_failures;
    struct egsi gsi;
    struct egsi_spi_cfg gsi_cfg;
};

// The provider maps GCC, TLMM, QUP1 and SE4 and supplies ordered MMIO.
// Zero-initialize ownership state. The provider must serialize start, stop
// and shared GCC clock votes, and keep wrapper votes owned for the lifetime
// of their clients. If using SE DMA, the provider supplies qualified buffers.
int elden_touch_spi4_start(struct elden_touch_spi4 *bus);

// Arm the falling-edge status latch after the controller is ready. The
// caller must own GPIO 162 and serialize this with report reads and stop.
int elden_touch_spi4_arm_events(struct elden_touch_spi4 *bus);

// Route GPIO 162 falling-edge interrupts to APSS (TLMM summary GIC INTID 240).
int elden_touch_spi4_arm_irq(struct elden_touch_spi4 *bus);
void elden_touch_spi4_disarm_irq(struct elden_touch_spi4 *bus);

// Return 1 for an acknowledged event, 0 for idle, or a negative error.
// Acknowledge before reading SPI so an edge during the transfer stays latched.
int elden_touch_spi4_take_event(struct elden_touch_spi4 *bus);

// Quiesce SPI transfers before stopping. A failed cleanup leaves ownership
// recorded so the provider can retry without releasing live resources.
int elden_touch_spi4_stop(struct elden_touch_spi4 *bus);

#ifdef __cplusplus
}
#endif
#endif

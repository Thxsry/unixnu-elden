/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include "BtGeni.h"
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
enum EldenWcnUartSpace {EldenWcnUartGcc,EldenWcnUartPins,EldenWcnUartSe};
enum EldenWcnUartAdmission {EldenWcnUartAcquire=1,EldenWcnUartLive,EldenWcnUartRadioStopped};
typedef enum EldenWcnUartSpace EldenWcnUartSpace;
typedef enum EldenWcnUartAdmission EldenWcnUartAdmission;
enum {EldenWcnUartArgument=-22,EldenWcnUartBusy=-16,EldenWcnUartAgain=-11,
      EldenWcnUartClock=-19,EldenWcnUartProtocol=-71,EldenWcnUartTimeout=-110};
typedef struct {
    void *context;
    uint32_t (*read)(void *,enum EldenWcnUartSpace,uint32_t);
    void (*write)(void *,enum EldenWcnUartSpace,uint32_t,uint32_t);
    uint64_t (*now_us)(void *);
    void (*delay_us)(void *,unsigned);
    /* Verified radio power/reset lease and current GPLL0 parent rate, not
     * boot arguments or nominal guessed frequencies. No power writes here. */
    int (*admit)(void *,enum EldenWcnUartAdmission);
    uint32_t (*parent_hz)(void *,unsigned source);
    /* Serialize read/modify/write of the shared GCC vote with other users. */
    int (*gcc_lock)(void *,bool acquire);
} EldenWcnUartIo;
typedef struct {
    EldenWcnUartIo io;PbGeni engine;
    uint32_t vote,rcg[5],pin[4],configuration[40];
    uint32_t baud,level;
    unsigned stage,tx_bytes,rx_bytes,discarded_rx;
    uint8_t first_discarded_rx; /* valid only when discarded_rx is nonzero */
    uint8_t rx_stash[PB_BYTES_PER_WORD];
    uint8_t rx_stash_pos,rx_stash_len;
    int error;
    bool clock_changed,rate_changed,pins_changed,engine_changed;
    bool acquired,quarantined,rfr_ready,suspended;
} EldenWcnUart;
/* Single executor owns UART14/pins24..27. Full physical radio/reset/parent
 * qualification precedes writes; FIFO-disabled/GPI/active/nonempty refuse.
 * Lossless 4x8 FIFO packing handles partial-word RX tails via RX_FIFO_LAST
 * and stashes unread tail bytes for sub-word caller capacities.
 * No SMMU, SE firmware, PMIC/RPMh, RF clock or shared PLL programming. */
int elden_wcn_uart_acquire(EldenWcnUart *);
int elden_wcn_uart_baud(EldenWcnUart *,uint32_t baud);
int elden_wcn_uart_flow(EldenWcnUart *,bool ready);
int elden_wcn_uart_write(EldenWcnUart *,const uint8_t *,size_t,unsigned timeout_ms);
int elden_wcn_uart_read(EldenWcnUart *,uint8_t *,size_t,size_t *bytes);
/* Secondary (RX) GENI IRQ routing (SE_IRQ_EN bit 3 -> GIC SPI 461 / INTID 493).
 * Keep SE6 clock running during dark-awake: TB322FC android-fdt.dtb has no
 * separate GPIO host-wake pin (only SPI 461 + GPIO27=UART14_RX with wakeup-byte 0xfd),
 * so gating SE6 clock while APSS is awake drops WCN7861 IBS_WAKE_IND (0xfd).
 * rx_irq_enable(true) returns 0 if armed, 1 if RX FIFO/IRQ is already pending, <0 on error. */
int elden_wcn_uart_rx_pending(EldenWcnUart *);
int elden_wcn_uart_rx_irq_enable(EldenWcnUart *,bool enable);
/* True S2Idle suspend/resume: parks RFR, stops RX, gates SE6 RCG + GCC vote
 * (preserving Wrap2 common clocks if any sibling SE is voted), and restores clocks
 * strictly before touching SE MMIO or restarting RX/RFR on resume. */
int elden_wcn_uart_suspend(EldenWcnUart *);
int elden_wcn_uart_resume(EldenWcnUart *);
/* Requires the same physical owner to verify radio-stopped. Outstanding RX
 * can then be discarded explicitly; unknown SE state retains every resource. */
int elden_wcn_uart_release(EldenWcnUart *);
#ifdef __cplusplus
}
#endif

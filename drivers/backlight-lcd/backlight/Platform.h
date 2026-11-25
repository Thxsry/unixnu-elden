/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include "GeniI2c.h"
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
enum EldenBlSpace { EldenBlGcc, EldenBlPins, EldenBlEnable, EldenBlSe };
typedef struct {
    void *context;
    uint32_t (*read)(void *, enum EldenBlSpace, uint32_t);
    void (*write)(void *, enum EldenBlSpace, uint32_t, uint32_t);
    uint64_t (*now_us)(void *);
    void (*delay_us)(void *, unsigned);
    int (*gcc_lock)(void *, bool acquire);
} EldenBlPlatformIo;
enum { EldenBlBadArgument=-22, EldenBlBusy=-16, EldenBlNotReady=-19,
       EldenBlTransport=-5, EldenBlTimedOut=-110 };

/* Predicates that blocked admission or safe use. Entry and pre-transfer
 * checks allow a lone primary TX watermark and secondary RX_LAST latch.
 * During polling, PrimaryIrq means a bit outside the known command events. */
enum EldenBlBusyReason {
    EldenBlBusyPrimaryActive   = 1u << 0,
    EldenBlBusySecondaryActive = 1u << 1,
    EldenBlBusyGsi             = 1u << 2,
    EldenBlBusyDma             = 1u << 3,
    EldenBlBusyTxFifo          = 1u << 4,
    EldenBlBusyRxFifo          = 1u << 5,
    EldenBlBusyPrimaryIrq      = 1u << 6,
    EldenBlBusySecondaryIrq    = 1u << 7,
    EldenBlBusyUnreadable      = 1u << 8,
    EldenBlBusySoftware        = 1u << 9,
    EldenBlBusyRootUpdate      = 1u << 10,
    EldenBlBusyVoteLock        = 1u << 11,
};
enum EldenBlBusyPoint {
    EldenBlBusyNone,
    EldenBlBusyAtRoot,
    EldenBlBusyAtVote,
    EldenBlBusyAtEntry,
    EldenBlBusyBeforeTransfer,
    EldenBlBusyDuringPoll,
    EldenBlBusyAfterTransfer,
    EldenBlBusyAtRelease,
};

typedef struct {
    EldenBlPlatformIo io;
    GeniI2c bus;
    uint32_t vote, rcg, rcg_cfg, pins[3], hwen, engine[12], config;
    uint32_t added_votes, last_status; /* GENI transfer error IRQ after a transfer. */
    /* The entry snapshot supplies the SE2 admission predicate.
     * *_status is SE_GENI_STATUS, *_primary is SE_GENI_M_IRQ_STATUS. */
    uint32_t entry_status,entry_gsi,entry_dma,entry_tx,entry_rx,entry_secondary;
    uint32_t entry_interface,entry_revision,entry_clock,entry_scl;
    uint32_t entry_primary;
    /* During release before restoring forwarding, or at a quarantined refusal. */
    uint32_t exit_status,exit_primary;
    uint32_t busy_reasons;
    enum EldenBlBusyPoint busy_point;
    unsigned stage, transfers;
    int error;
    bool entry_valid, exit_valid; /* Snapshot taken. All ones indicates an unreadable word. */
    bool root_changed, votes_changed, engine_changed;
    bool acquired, failed, quarantined;
} EldenBlPlatform;
/* Single executor owns SE2 and HWEN's inherited high epoch. No pin, rail,
 * reset, parent/rate, firmware, DMA or SMMU programming. Busy/GPI/nonempty
 * engines are refused. Timed-out ownership is never inferred from a software
 * completion: release also requires hardware idle/empty status. */
int elden_bl_platform_acquire(EldenBlPlatform *);
int elden_bl_platform_release(EldenBlPlatform *);
int elden_bl_platform_read(void *, uint8_t reg, uint8_t *value);
int elden_bl_platform_write(void *, uint8_t reg, uint8_t value);
#ifdef __cplusplus
}
#endif

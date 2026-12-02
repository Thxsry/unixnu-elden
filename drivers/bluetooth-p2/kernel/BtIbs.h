/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QCA In-Band Sleep (IBS) state machine for WCN7861 UART14 (24B156 Phase 2).
 * Wire bytes (frame boundaries only):
 *   0xFE = sleep indication
 *   0xFD = wake indication
 *   0xFC = wake acknowledgment
 * Host-TX and peer-TX directions are independent; pure state machine with zero MMIO/static state. */
#ifndef ELDEN_BT_IBS_H
#define ELDEN_BT_IBS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    PbIbsAsleep = 0,
    PbIbsWaking = 1,
    PbIbsAwake  = 2,
};

/* Action bitmask returned by pb_ibs_want_tx / pb_ibs_rx / pb_ibs_tick */
enum {
    PbIbsSendWake  = 1u << 0,
    PbIbsSendAck   = 1u << 1,
    PbIbsSendSleep = 1u << 2,
    PbIbsTxReady   = 1u << 3,
    PbIbsFailed    = 1u << 4,
};

enum {
    PbIbsRetryMs   = 10,
    PbIbsIdleMs    = 250,
    PbIbsTriesHal  = 176,
    PbIbsTriesBoot = 10,
};

typedef struct {
    uint8_t  tx;
    uint8_t  peer_awake;
    uint8_t  sleep_enabled;
    uint8_t  reserved;
    uint16_t tries;
    uint16_t max_tries;
    uint64_t retry_at;
    uint64_t idle_at;
    uint32_t wakes_sent;
    uint32_t acks_sent;
    uint32_t sleeps_sent;
    uint32_t acks_seen;
    uint32_t wakes_seen;
    uint32_t sleeps_seen;
    uint32_t stray_acks;
    uint32_t failures;
} PbIbs;

void     pb_ibs_init(PbIbs *s, unsigned max_tries, int sleep_enabled);
unsigned pb_ibs_want_tx(PbIbs *s, uint64_t now_ms);
void     pb_ibs_tx_done(PbIbs *s, uint64_t now_ms);
unsigned pb_ibs_rx(PbIbs *s, uint8_t byte, uint64_t now_ms);
unsigned pb_ibs_tick(PbIbs *s, uint64_t now_ms);
unsigned pb_ibs_force_sleep(PbIbs *s);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_BT_IBS_H */

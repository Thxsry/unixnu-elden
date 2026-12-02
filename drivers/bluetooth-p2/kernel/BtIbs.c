/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QCA In-Band Sleep (IBS) pure state machine for WCN7861 (24B156 Phase 2). */
#include "BtIbs.h"
#include "BtTlv.h"
#include "BtUtil.h"

void pb_ibs_init(PbIbs *s, unsigned max_tries, int sleep_enabled)
{
    if (!s) return;
    pb_zero(s, sizeof(*s));
    s->tx = PbIbsAsleep;
    s->max_tries = (uint16_t)(max_tries ? max_tries : 1u);
    s->sleep_enabled = sleep_enabled ? 1u : 0u;
}

unsigned pb_ibs_want_tx(PbIbs *s, uint64_t now_ms)
{
    if (!s) return 0u;
    if (s->tx == PbIbsAwake) {
        s->idle_at = 0;
        return PbIbsTxReady;
    }
    if (s->tx == PbIbsWaking) return 0u;
    s->tx = PbIbsWaking;
    s->tries = 1;
    s->retry_at = now_ms + PbIbsRetryMs;
    s->wakes_sent++;
    return PbIbsSendWake;
}

void pb_ibs_tx_done(PbIbs *s, uint64_t now_ms)
{
    if (!s) return;
    if (s->tx == PbIbsAwake) s->idle_at = now_ms + PbIbsIdleMs;
}

unsigned pb_ibs_rx(PbIbs *s, uint8_t byte, uint64_t now_ms)
{
    if (!s) return 0u;
    switch (byte) {
    case PbIbsWakeAck:
        s->acks_seen++;
        if (s->tx != PbIbsWaking) {
            s->stray_acks++;
            return 0u;
        }
        s->tx = PbIbsAwake;
        s->tries = 0;
        s->idle_at = now_ms + PbIbsIdleMs;
        return PbIbsTxReady;
    case PbIbsWake:
        s->wakes_seen++;
        s->peer_awake = 1u;
        s->acks_sent++;
        return PbIbsSendAck;
    case PbIbsSleep:
        s->sleeps_seen++;
        s->peer_awake = 0u;
        return 0u;
    default:
        return 0u;
    }
}

unsigned pb_ibs_tick(PbIbs *s, uint64_t now_ms)
{
    if (!s) return 0u;
    if (s->tx == PbIbsWaking && now_ms >= s->retry_at) {
        if (s->tries >= s->max_tries) {
            s->tx = PbIbsAsleep;
            s->tries = 0;
            s->failures++;
            return PbIbsFailed;
        }
        s->tries++;
        s->retry_at = now_ms + PbIbsRetryMs;
        s->wakes_sent++;
        return PbIbsSendWake;
    }
    if (s->tx == PbIbsAwake && s->sleep_enabled && s->idle_at && now_ms >= s->idle_at) {
        s->tx = PbIbsAsleep;
        s->idle_at = 0;
        s->sleeps_sent++;
        return PbIbsSendSleep;
    }
    return 0u;
}

unsigned pb_ibs_force_sleep(PbIbs *s)
{
    if (!s || !s->sleep_enabled) return 0u;
    if (s->tx == PbIbsAsleep) {
        s->idle_at = 0;
        s->retry_at = 0;
        s->tries = 0;
        return 0u;
    }
    s->tx = PbIbsAsleep;
    s->tries = 0;
    s->retry_at = 0;
    s->idle_at = 0;
    s->sleeps_sent++;
    return PbIbsSendSleep;
}

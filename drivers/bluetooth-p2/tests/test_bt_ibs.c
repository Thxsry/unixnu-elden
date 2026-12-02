/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan tests for BtIbs (QCA In-Band Sleep 0xFE/0xFD/0xFC state machine). */
#include "BtIbs.h"
#include "BtTlv.h"
#include <stdio.h>
#include <stdlib.h>

static unsigned checks;
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

int main(void)
{
    /* 1. Normal wake -> ack -> tx -> idle sleep (sleep_enabled=1) */
    {
        PbIbs s;
        pb_ibs_init(&s, 3, 1);
        CHECK(s.tx == PbIbsAsleep && s.max_tries == 3 && s.sleep_enabled == 1);

        CHECK(pb_ibs_want_tx(&s, 100) == PbIbsSendWake);
        CHECK(s.tx == PbIbsWaking && s.tries == 1 && s.wakes_sent == 1);

        /* Re-entrant want_tx while waking does not send duplicate wake immediately */
        CHECK(pb_ibs_want_tx(&s, 105) == 0);
        CHECK(s.wakes_sent == 1);

        /* Tick before retry_at does nothing */
        CHECK(pb_ibs_tick(&s, 109) == 0);

        /* Tick at retry_at (110) retries wake */
        CHECK(pb_ibs_tick(&s, 110) == PbIbsSendWake);
        CHECK(s.tries == 2 && s.wakes_sent == 2);

        /* Wake-ack 0xFC completes wakeup */
        CHECK(pb_ibs_rx(&s, PbIbsWakeAck, 112) == PbIbsTxReady);
        CHECK(s.tx == PbIbsAwake && s.acks_seen == 1 && s.stray_acks == 0);

        /* Re-entrant want_tx while awake returns TxReady and pauses idle timer */
        CHECK(pb_ibs_want_tx(&s, 200) == PbIbsTxReady);
        CHECK(s.idle_at == 0);
        CHECK(pb_ibs_tick(&s, 1000) == 0); /* No sleep while TX in progress */

        /* tx_done arms idle timer for +250 ms */
        pb_ibs_tx_done(&s, 1000);
        CHECK(pb_ibs_tick(&s, 1249) == 0);
        CHECK(pb_ibs_tick(&s, 1250) == PbIbsSendSleep);
        CHECK(s.tx == PbIbsAsleep && s.sleeps_sent == 1);
    }

    /* 2. Sleep disabled (host stays awake, peer wake/sleep still independent) */
    {
        PbIbs s;
        pb_ibs_init(&s, PbIbsTriesHal, 0);
        CHECK(pb_ibs_want_tx(&s, 10) == PbIbsSendWake);
        CHECK(pb_ibs_rx(&s, PbIbsWakeAck, 12) == PbIbsTxReady);
        pb_ibs_tx_done(&s, 12);
        CHECK(pb_ibs_tick(&s, 50000) == 0); /* sleep_enabled=0 -> stays awake */
        CHECK(s.tx == PbIbsAwake && s.sleeps_sent == 0);

        /* Stray 0xFC while already awake is counted and ignored */
        CHECK(pb_ibs_rx(&s, PbIbsWakeAck, 50001) == 0);
        CHECK(s.stray_acks == 1);

        /* Peer sends 0xFD -> we must reply 0xFC; peer sends 0xFE -> peer_awake=0, host still awake */
        CHECK(pb_ibs_rx(&s, PbIbsWake, 50002) == PbIbsSendAck);
        CHECK(s.peer_awake == 1 && s.wakes_seen == 1 && s.acks_sent == 1);
        CHECK(pb_ibs_rx(&s, PbIbsSleep, 50003) == 0);
        CHECK(s.peer_awake == 0 && s.sleeps_seen == 1 && s.tx == PbIbsAwake);

        /* Unknown byte ignored */
        CHECK(pb_ibs_rx(&s, 0x04, 50004) == 0);
    }

    /* 3. Timeout exhaustion -> PbIbsFailed -> clean recovery on next want_tx */
    {
        PbIbs s;
        pb_ibs_init(&s, 3, 1);
        CHECK(pb_ibs_want_tx(&s, 0) == PbIbsSendWake);
        CHECK(pb_ibs_tick(&s, 10) == PbIbsSendWake);
        CHECK(pb_ibs_tick(&s, 20) == PbIbsSendWake);
        CHECK(s.tries == 3 && s.wakes_sent == 3);
        CHECK(pb_ibs_tick(&s, 30) == PbIbsFailed);
        CHECK(s.tx == PbIbsAsleep && s.failures == 1);

        /* Subsequent recovery succeeds */
        CHECK(pb_ibs_want_tx(&s, 100) == PbIbsSendWake);
        CHECK(pb_ibs_rx(&s, PbIbsWakeAck, 101) == PbIbsTxReady);
        CHECK(s.tx == PbIbsAwake);
    }

    /* 4. Null-safety and max_tries=0 clamp */
    {
        pb_ibs_init(NULL, 0, 0);
        CHECK(pb_ibs_want_tx(NULL, 0) == 0);
        pb_ibs_tx_done(NULL, 0);
        CHECK(pb_ibs_rx(NULL, PbIbsWake, 0) == 0);
        CHECK(pb_ibs_tick(NULL, 0) == 0);

        PbIbs s;
        pb_ibs_init(&s, 0, 0);
        CHECK(s.max_tries == 1);
        CHECK(pb_ibs_want_tx(&s, 0) == PbIbsSendWake);
        CHECK(pb_ibs_tick(&s, 10) == PbIbsFailed);
    }

    /* 5. S2Idle force-sleep: awake->0xFE, waking->0xFE, asleep->0, disabled->0, post-resume wake */
    {
        PbIbs s;
        pb_ibs_init(&s, 4, 1);
        CHECK(pb_ibs_force_sleep(NULL) == 0);
        CHECK(pb_ibs_force_sleep(&s) == 0 && s.sleeps_sent == 0); /* already asleep -> no duplicate 0xFE */

        /* Wake -> Awake -> force_sleep sends 0xFE once */
        CHECK(pb_ibs_want_tx(&s, 10) == PbIbsSendWake);
        CHECK(pb_ibs_rx(&s, PbIbsWakeAck, 12) == PbIbsTxReady);
        CHECK(s.tx == PbIbsAwake);
        CHECK(pb_ibs_force_sleep(&s) == PbIbsSendSleep);
        CHECK(s.tx == PbIbsAsleep && s.idle_at == 0 && s.sleeps_sent == 1);
        CHECK(pb_ibs_force_sleep(&s) == 0 && s.sleeps_sent == 1); /* idempotent */

        /* Waking -> force_sleep cancels retries and sends 0xFE */
        CHECK(pb_ibs_want_tx(&s, 50) == PbIbsSendWake);
        CHECK(s.tx == PbIbsWaking && s.tries == 1);
        CHECK(pb_ibs_force_sleep(&s) == PbIbsSendSleep);
        CHECK(s.tx == PbIbsAsleep && s.tries == 0 && s.retry_at == 0 && s.sleeps_sent == 2);

        /* Post-resume natural wake works cleanly */
        CHECK(pb_ibs_want_tx(&s, 200) == PbIbsSendWake);
        CHECK(pb_ibs_rx(&s, PbIbsWakeAck, 205) == PbIbsTxReady);
        CHECK(s.tx == PbIbsAwake);

        /* Disabled IBS -> force_sleep is a no-op */
        PbIbs dis;
        pb_ibs_init(&dis, 4, 0);
        CHECK(pb_ibs_want_tx(&dis, 0) == PbIbsSendWake);
        CHECK(pb_ibs_rx(&dis, PbIbsWakeAck, 1) == PbIbsTxReady);
        CHECK(pb_ibs_force_sleep(&dis) == 0 && dis.tx == PbIbsAwake && dis.sleeps_sent == 0);
    }

    printf("PASS BtIbs state machine tests (%u assertions)\n", checks);
    return 0;
}

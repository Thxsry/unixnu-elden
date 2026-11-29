/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan tests for 24B156 Phase 2 BtBridge:
 *  - H4 framing (CMD/ACL/SCO/EVT), fragmented streams, wraparound rings
 *  - Local OGF 0x3f VSC Command Complete status 0x01 reply + optional pass_qca_vsc
 *  - Non-fatal 24B156 init tracker (30s+ without 0x0c5b does NOT trip PbGuardInit)
 *  - Standard post-reset readiness (0x1002 / 0x1009 / 0x0c5b)
 *  - IBS 0xFD->0xFC ack on wire, crash dump guard, disconnect Reset + reconnect
 *  - pb_bridge_down() clean teardown, backpressure pause, malformed/fuzz framing */
#include "BtBridge.h"
#include "BtTlv.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

typedef struct {
    PbBridge   b;
    PbBridgeIo io;
    uint64_t   now;
    uint8_t    rx[4096];
    unsigned   rx_len, rx_pos;
    uint8_t    tx_last[2048];
    unsigned   tx_last_len;
    unsigned   tx_count;
    unsigned   ibs_acks;
    uint8_t    sock[4096];
    unsigned   sock_len;
    unsigned   logs;
    uint16_t   last_op;
    bool       locked;
    bool       backpressure;
    bool       write_err;
    bool       rx_overflow;
} Harness;

static void h_lock(void *p, int take) { Harness *h = (Harness *)p; CHECK(take ? !h->locked : h->locked); h->locked = take != 0; }
static uint64_t h_now(void *p) { return ((Harness *)p)->now; }
static int h_write(void *p, const uint8_t *d, uint32_t n, unsigned to)
{
    Harness *h = (Harness *)p;
    CHECK(!h->locked && to == PbBridgeWriteMs && n >= 1 && n <= sizeof(h->tx_last));
    if (h->write_err) return -5;
    h->tx_count++;
    if (n == 1 && d[0] == PbIbsWakeAck) { h->ibs_acks++; return 0; }
    memcpy(h->tx_last, d, n);
    h->tx_last_len = n;
    if (d[0] == PbH4Cmd && n >= 4) h->last_op = (uint16_t)(d[1] | ((uint16_t)d[2] << 8));
    return 0;
}
static uint32_t h_read(void *p, uint8_t *out, uint32_t max)
{
    Harness *h = (Harness *)p;
    CHECK(!h->locked);
    if (h->rx_overflow) return max + 1u;
    unsigned n = h->rx_len - h->rx_pos;
    if (n > max) n = max;
    memcpy(out, h->rx + h->rx_pos, n);
    h->rx_pos += n;
    return n;
}
static int h_put(void *p, uint32_t unit, const uint8_t *d, uint32_t n)
{
    Harness *h = (Harness *)p;
    CHECK(h->locked && unit == 1u);
    if (h->backpressure) return 1;
    CHECK(h->sock_len + n <= sizeof(h->sock));
    memcpy(h->sock + h->sock_len, d, n);
    h->sock_len += n;
    return 0;
}
static void h_kick(void *p) { CHECK(((Harness *)p)->locked); }
static void h_wait(void *p, unsigned ms) { Harness *h = (Harness *)p; CHECK(h->locked); h->now += ms; }
static void h_log(void *p, const char *line) { Harness *h = (Harness *)p; CHECK(!h->locked && line && line[0]); h->logs++; }

static void init_up(Harness *h)
{
    memset(h, 0, sizeof(*h));
    h->io = (PbBridgeIo){ h, h_lock, h_now, h_write, h_read, h_put, h_kick, h_wait, h_kick, h_log };
    const uint8_t addr[6] = { 1, 2, 3, 4, 5, 0xc2 };
    pb_bridge_init(&h->b, &h->io, addr);
    pb_bridge_up(&h->b, NULL, NULL, 0);
    CHECK(pb_bridge_connect(&h->b, 1u, 100) == PbBridgeOk);
}

static void push_rx(Harness *h, const uint8_t *d, unsigned n)
{
    CHECK(h->rx_len + n <= sizeof(h->rx));
    memcpy(h->rx + h->rx_len, d, n);
    h->rx_len += n;
}

static void push_cc(Harness *h, uint16_t op, uint8_t status)
{
    const uint8_t cc[7] = { PbH4Evt, PbEvtCommandComplete, 4, 1, (uint8_t)op, (uint8_t)(op >> 8), status };
    push_rx(h, cc, sizeof(cc));
}

static void send_cmd(Harness *h, uint16_t op)
{
    const uint8_t cmd[4] = { PbH4Cmd, (uint8_t)op, (uint8_t)(op >> 8), 0 };
    pb_bridge_write(&h->b, 1u, cmd, sizeof(cmd));
}

int main(void)
{
    /* 1. Local OGF 0x3f VSC rejection: immediate 04 0e 04 01 <ocf> <ogf> 01 on client thread */
    {
        Harness h; init_up(&h);
        send_cmd(&h, 0xfc14);
        send_cmd(&h, 0xfd02);
        CHECK(h.tx_count == 0);
        CHECK(h.b.vsc_answered == 2 && h.b.vsc_kinds == 2);
        CHECK(h.sock_len == 14);
        const uint8_t exp0[7] = { 0x04, 0x0e, 0x04, 0x01, 0x14, 0xfc, 0x01 };
        const uint8_t exp1[7] = { 0x04, 0x0e, 0x04, 0x01, 0x02, 0xfd, 0x01 };
        CHECK(memcmp(h.sock, exp0, 7) == 0);
        CHECK(memcmp(h.sock + 7, exp1, 7) == 0);

        /* Optional pass_qca_vsc allows explicit QCA 0xfc00 EDL while still rejecting Apple 0xfc14 */
        h.b.pass_qca_vsc = 1;
        h.sock_len = 0;
        const uint8_t edl[5] = { 0x01, 0x00, 0xfc, 0x01, 0x19 };
        pb_bridge_write(&h.b, 1u, edl, sizeof(edl));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_count == 1 && h.last_op == 0xfc00);
        push_cc(&h, 0xfc00, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);
        send_cmd(&h, 0xfc14);
        CHECK(h.tx_count == 1 && h.b.vsc_answered == 3);
    }

    /* 2. 24B156 non-fatal init tracker: skipping 0x0c5b past 30s does NOT trip PbGuardInit! */
    {
        Harness h; init_up(&h);
        h.now = 35000;
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.b.link == PbLinkUp && h.b.guard == PbGuardNone && h.b.init_slow_noted == 1);

        /* Post-reset Read_Local_Supported_Commands (0x1002) marks ready cleanly */
        send_cmd(&h, PbOpReset);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == PbOpReset);
        push_cc(&h, PbOpReset, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.saw_reset == 1 && h.b.ready == 0);

        send_cmd(&h, 0x1002);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x1002);
        push_cc(&h, 0x1002, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.ready == 1 && h.b.pending == 0);
    }

    /* 3. H4 framing for ACL + SCO + EVT + RX filtering (drops 0x34, 0xff, ACL 0x2edc) + IBS 0xFD->0xFC */
    {
        Harness h; init_up(&h);
        /* Fragmented ACL write (1 byte at a time) + SCO write */
        const uint8_t acl[9] = { PbH4Acl, 0x01, 0x00, 0x04, 0x00, 0xde, 0xad, 0xbe, 0xef };
        const uint8_t sco[6] = { PbH4Sco, 0x02, 0x00, 0x02, 0xaa, 0x55 };
        for (unsigned i = 0; i < sizeof(acl); ++i) pb_bridge_write(&h.b, 1u, &acl[i], 1u);
        pb_bridge_write(&h.b, 1u, sco, sizeof(sco));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == sizeof(acl) && memcmp(h.tx_last, acl, sizeof(acl)) == 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == sizeof(sco) && memcmp(h.tx_last, sco, sizeof(sco)) == 0);

        /* Controller sends IBS wake 0xFD + 0x34 peri (drop) + 0xFF non-crash vendor (drop) + ACL 0x2edc debug (drop) + valid ACL (pass) */
        const uint8_t ibs_wake[1] = { PbIbsWake };
        const uint8_t peri[6] = { PbH4Peri, 0x00, 0xff, 0x02, 0xf0, 0x00 };
        const uint8_t vend[5] = { PbH4Evt, PbEvtVendor, 0x02, 0x01, 0x02 };
        const uint8_t dbg_acl[7] = { PbH4Acl, 0xdc, 0x2e, 0x02, 0x00, 0x11, 0x22 };
        const uint8_t ok_acl[7] = { PbH4Acl, 0x01, 0x00, 0x02, 0x00, 0xca, 0xfe };
        push_rx(&h, ibs_wake, 1);
        push_rx(&h, peri, sizeof(peri));
        push_rx(&h, vend, sizeof(vend));
        push_rx(&h, dbg_acl, sizeof(dbg_acl));
        push_rx(&h, ok_acl, sizeof(ok_acl));
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.ibs_acks == 1 && h.b.frames_dropped == 3 && h.b.frames_up == 1);
        CHECK(h.sock_len == sizeof(ok_acl) && memcmp(h.sock, ok_acl, sizeof(ok_acl)) == 0);
    }

    /* 4. Disconnect sends kernel HCI_Reset, blocks busy reconnect until answered, then reconnects */
    {
        Harness h; init_up(&h);
        pb_bridge_mark_ready(&h.b);
        pb_bridge_disconnect(&h.b, 1u);
        CHECK(pb_bridge_connect(&h.b, 1u, 101) == PbBridgeBusy);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == PbOpReset);
        push_cc(&h, PbOpReset, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.own_reset == 0 && h.sock_len == 0);
        CHECK(pb_bridge_connect(&h.b, 1u, 101) == PbBridgeOk);
    }

    /* 5. TX/RX ring wraparound + backpressure rx_paused + pb_bridge_down() clean stop */
    {
        Harness h; init_up(&h);
        /* Exercise ring wraparound across > 2x PbBridgeRingBytes */
        const uint8_t acl[105] = { PbH4Acl, 0x01, 0x00, 100, 0 };
        for (unsigned i = 0; i < 400; ++i) {
            pb_bridge_write(&h.b, 1u, acl, sizeof(acl));
            CHECK(pb_bridge_step(&h.b) >= 0);
        }
        CHECK(h.b.packets_out == 400 && h.b.tx_dropped == 0);

        /* Backpressure pauses UART reads before ring overflow */
        h.backpressure = true;
        const uint8_t credit[6] = { PbH4Evt, PbEvtCommandComplete, 3, 1, 0, 0 };
        for (unsigned i = 0; i < PbBridgeRingBytes / 6 && !h.b.rx_paused; ++i) {
            h.rx_len = h.rx_pos = 0;
            push_rx(&h, credit, sizeof(credit));
            CHECK(pb_bridge_step(&h.b) >= 0);
        }
        CHECK(h.b.rx_paused > 0 && h.b.up_full == 0);

        /* Clean host shutdown via pb_bridge_down() */
        pb_bridge_down(&h.b);
        CHECK(pb_bridge_step(&h.b) == PbBridgeStop && h.b.guard == PbGuardDown && h.b.kill_pid == 0);
        CHECK(pb_bridge_connect(&h.b, 2u, 102) == PbBridgeRefused);
    }

    /* 6. Command timeout + truncated CC + crash dump + malformed fuzz bytes */
    {
        Harness h; init_up(&h);
        send_cmd(&h, 0x1001);
        CHECK(pb_bridge_step(&h.b) >= 0);
        h.now += PbBridgeCommandMs;
        CHECK(pb_bridge_step(&h.b) == PbBridgeStop && h.b.guard == PbGuardCommand && h.b.kill_pid == 100);
    }
    {
        Harness h; init_up(&h);
        /* Crash dump peripheral event 0x34 kind=4 trips PbGuardCrash */
        const uint8_t crash[8] = { PbH4Peri, 0x00, 0xff, 0x04, 0xf0, 0x04, 0x00, 0x00 };
        push_rx(&h, crash, sizeof(crash));
        CHECK(pb_bridge_step(&h.b) == PbBridgeStop && h.b.guard == PbGuardCrash);
    }
    {
        /* Fuzz malformed/oversize bytes on both TX and RX: zero ASan/UBSan issues, recovery works */
        Harness h; init_up(&h);
        const uint8_t junk_tx[] = { 0x00, 0x99, 0xfe, 0x02, 0x01, 0x00, 0xff, 0x0f }; /* oversize ACL 0x0fff > 2048 */
        pb_bridge_write(&h.b, 1u, junk_tx, sizeof(junk_tx));
        uint8_t skip_pad[0x0fff];
        memset(skip_pad, 0x41, sizeof(skip_pad));
        pb_bridge_write(&h.b, 1u, skip_pad, sizeof(skip_pad));
        CHECK(h.b.from_client.junk == 3 && h.b.from_client.oversize == 1);
        /* Valid command right after oversize skip still frames cleanly */
        send_cmd(&h, 0x1001);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x1001);

        const uint8_t junk_rx[] = { 0x00, 0x77, 0x05, 0x01, 0x00, 0x01, 0x00, 0xaa }; /* junk + ISO (bad) */
        push_rx(&h, junk_rx, sizeof(junk_rx));
        push_cc(&h, 0x1001, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.frames_bad == 1 && h.b.pending == 0);
    }

    /* 7. Screen-off idle poll relaxation (keeps busy=1ms, screen-on=16ms, no-client=100ms, stop=-1) */
    {
        CHECK(pb_bridge_effective_sleep_ms(PbBridgeBusyPollMs, 0) == PbBridgeBusyPollMs);
        CHECK(pb_bridge_effective_sleep_ms(PbBridgeBusyPollMs, 1) == PbBridgeBusyPollMs);
        CHECK(pb_bridge_effective_sleep_ms(PbBridgeIdlePollMs, 0) == PbBridgeIdlePollMs);
        CHECK(pb_bridge_effective_sleep_ms(PbBridgeIdlePollMs, 1) == PbBridgeScreenOffPollMs);
        CHECK(pb_bridge_effective_sleep_ms(PbBridgeNoClientPollMs, 1) == PbBridgeNoClientPollMs);
        CHECK(pb_bridge_effective_sleep_ms(PbBridgeStop, 1) == PbBridgeStop);
        CHECK(pb_bridge_effective_sleep_ms(0, 1) == 0);
    }

    /* 8. BLE 5.x HCI_LE_Set_Event_Mask (0x2001) expansion (UniXNU/QcaBluetooth#6, 0x0086fa7f) */
    {
        Harness h; init_up(&h);
        const unsigned logs_before = h.logs;
        /* Type-0 crippled mask 0x000000000000001f -> expanded to 0x000000000086fa7f, logged once */
        const uint8_t crippled[12] = {
            PbH4Cmd, 0x01, 0x20, 0x08,
            0x1f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        const uint8_t exp_ble5[12] = {
            PbH4Cmd, 0x01, 0x20, 0x08,
            0x7f, 0xfa, 0x86, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        pb_bridge_write(&h.b, 1u, crippled, sizeof(crippled));
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.tx_last_len == sizeof(exp_ble5) && memcmp(h.tx_last, exp_ble5, sizeof(exp_ble5)) == 0);
        CHECK(h.b.le_mask_noted == 1u && h.logs == logs_before + 1u);
        push_cc(&h, 0x2001, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);

        /* Second call with partial upper bits preserves them and does NOT log again */
        const uint8_t partial[12] = {
            PbH4Cmd, 0x01, 0x20, 0x08,
            0x1f, 0x10, 0x00, 0x00, 0xaa, 0x00, 0x00, 0x55
        };
        const uint8_t exp_partial[12] = {
            PbH4Cmd, 0x01, 0x20, 0x08,
            0x7f, 0xfa, 0x86, 0x00, 0xaa, 0x00, 0x00, 0x55
        };
        pb_bridge_write(&h.b, 1u, partial, sizeof(partial));
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.tx_last_len == sizeof(exp_partial) && memcmp(h.tx_last, exp_partial, sizeof(exp_partial)) == 0);
        CHECK(h.logs == logs_before + 1u);
        push_cc(&h, 0x2001, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);

        /* Fresh connection with already-complete superset mask -> passed untouched, no note */
        pb_bridge_disconnect(&h.b, 1u);
        CHECK(pb_bridge_step(&h.b) >= 0);
        push_cc(&h, PbOpReset, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(pb_bridge_connect(&h.b, 1u, 102) == PbBridgeOk);
        const unsigned logs_after_reconn = h.logs;
        const uint8_t full[12] = {
            PbH4Cmd, 0x01, 0x20, 0x08,
            0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00
        };
        pb_bridge_write(&h.b, 1u, full, sizeof(full));
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.tx_last_len == sizeof(full) && memcmp(h.tx_last, full, sizeof(full)) == 0);
        CHECK(h.b.le_mask_noted == 0u && h.logs == logs_after_reconn);
    }

    printf("PASS BtBridge 24B156 Phase 2 tests (%u assertions)\n", checks);
    return 0;
}

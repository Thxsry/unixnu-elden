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
    char       last_log[128];
    char       all_logs[2048];
    unsigned   all_logs_len;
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
static void h_log(void *p, const char *line)
{
    Harness *h = (Harness *)p;
    CHECK(!h->locked && line && line[0]);
    h->logs++;
    size_t len = strlen(line);
    if (len >= sizeof(h->last_log)) len = sizeof(h->last_log) - 1;
    memcpy(h->last_log, line, len);
    h->last_log[len] = '\0';
    if (h->all_logs_len + len + 2 <= sizeof(h->all_logs)) {
        memcpy(h->all_logs + h->all_logs_len, line, len);
        h->all_logs_len += (unsigned)len;
        h->all_logs[h->all_logs_len++] = '\n';
        h->all_logs[h->all_logs_len] = '\0';
    }
}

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

    /* 9. Full Apple Continuity AirDrop BLE sequence:
     *    0x2041/0x2042 + 0x2007 + 0x2005 + 0x2006(ADV_NONCONN_IND,own=1) + 0x2008 + 0x2009 + 0x200a(1/0) + RPA sync */
    {
        Harness h; init_up(&h);
        /* Extended scan 0x2041 + 0x2042 pass through untouched */
        const uint8_t ext_scan_p[12] = { PbH4Cmd, 0x41, 0x20, 0x08, 0x01, 0x00, 0x01, 0x01, 0x12, 0x00, 0x12, 0x00 };
        const uint8_t ext_scan_e[10] = { PbH4Cmd, 0x42, 0x20, 0x06, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00 };
        pb_bridge_write(&h.b, 1u, ext_scan_p, sizeof(ext_scan_p));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == sizeof(ext_scan_p) && memcmp(h.tx_last, ext_scan_p, sizeof(ext_scan_p)) == 0);
        push_cc(&h, 0x2041, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);
        pb_bridge_write(&h.b, 1u, ext_scan_e, sizeof(ext_scan_e));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == sizeof(ext_scan_e) && memcmp(h.tx_last, ext_scan_e, sizeof(ext_scan_e)) == 0);
        push_cc(&h, 0x2042, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);

        /* 0x2007 LE_Read_Adv_Tx_Power answered locally (0 UART TX) */
        h.sock_len = 0;
        const unsigned tx_before_2007 = h.tx_count;
        send_cmd(&h, 0x2007);
        CHECK(h.tx_count == tx_before_2007);
        const uint8_t exp_2007[8] = { PbH4Evt, PbEvtCommandComplete, 5, 1, 0x07, 0x20, 0x00, 0x00 };
        CHECK(h.sock_len == sizeof(exp_2007) && memcmp(h.sock, exp_2007, sizeof(exp_2007)) == 0);

        /* 0x2005 LE_Set_Random_Address cached and passed through untouched */
        const uint8_t rpa1[6] = { 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0x56 };
        uint8_t cmd_2005[10] = { PbH4Cmd, 0x05, 0x20, 0x06, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0x56 };
        h.sock_len = 0;
        pb_bridge_write(&h.b, 1u, cmd_2005, sizeof(cmd_2005));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == sizeof(cmd_2005) && memcmp(h.tx_last, cmd_2005, sizeof(cmd_2005)) == 0);
        CHECK(h.b.le_rand_addr_valid == 1u && h.b.le_adv_rand_dirty == 1u && memcmp(h.b.le_rand_addr, rpa1, 6) == 0);
        push_cc(&h, 0x2005, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);
        CHECK(h.sock_len == 7 && h.sock[4] == 0x05 && h.sock[5] == 0x20 && h.sock[6] == 0x00);

        /* 0x2006 ADV_NONCONN_IND (type=3, min=0x10->clamped 0x20, max=0x15->clamped 0x20, own=1, ch_map=0->7) */
        const uint8_t cmd_2006[19] = {
            PbH4Cmd, 0x06, 0x20, 15,
            0x10, 0x00,                         /* Interval_Min = 0x0010 (<0x20) */
            0x15, 0x00,                         /* Interval_Max = 0x0015 (<0x20) */
            0x03,                               /* ADV_NONCONN_IND */
            0x01,                               /* Own_Address_Type = Random */
            0x00,                               /* Peer_Address_Type */
            0x11, 0x22, 0x33, 0x44, 0x55, 0x66, /* Peer_Address */
            0x00,                               /* Channel_Map = 0 -> default 0x07 */
            0x00                                /* Filter_Policy */
        };
        const uint8_t exp_2036[29] = {
            PbH4Cmd, 0x36, 0x20, 25,
            0x00,                               /* Handle 0 */
            0x10, 0x00,                         /* Props = 0x0010 (Legacy non-conn non-scan) */
            0x20, 0x00, 0x00,                   /* Interval_Min clamped to 0x20 */
            0x20, 0x00, 0x00,                   /* Interval_Max clamped to min */
            0x07,                               /* Channel_Map = 0x07 */
            0x01,                               /* Own_Address_Type = Random */
            0x00,                               /* Peer_Address_Type */
            0x11, 0x22, 0x33, 0x44, 0x55, 0x66, /* Peer_Address */
            0x00,                               /* Filter_Policy */
            0x7f,                               /* Tx_Power = no preference */
            0x01,                               /* Primary_PHY = 1M */
            0x00,                               /* Secondary_Max_Skip = 0 */
            0x01,                               /* Secondary_PHY = 1M */
            0x00,                               /* SID = 0 */
            0x00                                /* Scan_Req_Notify = 0 */
        };
        h.sock_len = 0;
        pb_bridge_write(&h.b, 1u, cmd_2006, sizeof(cmd_2006));
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.tx_last_len == sizeof(exp_2036) && memcmp(h.tx_last, exp_2036, sizeof(exp_2036)) == 0);
        CHECK(h.b.le_adv_emulated == 1u && h.b.le_adv_scannable == 0u && h.b.le_adv_directed == 0u && h.b.le_adv_own_addr_type == 1u);

        /* WCN7861 returns 8-byte 0x2036 CC (with Selected_Tx_Power = -4 dBm) -> truncated to 7-byte 0x2006 CC */
        const uint8_t cc_2036[8] = { PbH4Evt, PbEvtCommandComplete, 5, 1, 0x36, 0x20, 0x00, 0xfc };
        push_rx(&h, cc_2036, sizeof(cc_2036));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0 && h.b.le_adv_handle_ready == 1u);
        const uint8_t exp_cc_2006[7] = { PbH4Evt, PbEvtCommandComplete, 4, 1, 0x06, 0x20, 0x00 };
        CHECK(h.sock_len == sizeof(exp_cc_2006) && memcmp(h.sock, exp_cc_2006, sizeof(exp_cc_2006)) == 0);
        CHECK(strstr(h.all_logs, "BTB:e a=0x2006 b=0x2036") != NULL);

        /* 0x2008 LE_Set_Advertising_Data (21-byte Continuity AirDrop payload) -> 29-byte 0x2037 */
        uint8_t cmd_2008[36] = { PbH4Cmd, 0x08, 0x20, 32, 21 };
        for (unsigned i = 0; i < 21; ++i) cmd_2008[5 + i] = (uint8_t)(0x40 + i);
        h.sock_len = 0;
        pb_bridge_write(&h.b, 1u, cmd_2008, sizeof(cmd_2008));
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.tx_last_len == 29 && h.tx_last[0] == PbH4Cmd && h.tx_last[1] == 0x37 && h.tx_last[2] == 0x20 &&
              h.tx_last[3] == 25 && h.tx_last[4] == 0x00 && h.tx_last[5] == 0x03 && h.tx_last[6] == 0x01 &&
              h.tx_last[7] == 21 && memcmp(h.tx_last + 8, cmd_2008 + 5, 21) == 0);
        push_cc(&h, 0x2037, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);
        const uint8_t exp_cc_2008[7] = { PbH4Evt, PbEvtCommandComplete, 4, 1, 0x08, 0x20, 0x00 };
        CHECK(h.sock_len == sizeof(exp_cc_2008) && memcmp(h.sock, exp_cc_2008, sizeof(exp_cc_2008)) == 0);

        /* 0x2009 LE_Set_Scan_Response_Data on non-scannable ADV_NONCONN_IND -> local OK, ZERO UART TX! */
        uint8_t cmd_2009[36] = { PbH4Cmd, 0x09, 0x20, 32, 5, 0x04, 0x09, 'i', 'O', 'S' };
        h.sock_len = 0;
        const unsigned tx_before_2009 = h.tx_count;
        pb_bridge_write(&h.b, 1u, cmd_2009, sizeof(cmd_2009));
        CHECK(h.tx_count == tx_before_2009);
        const uint8_t exp_cc_2009[7] = { PbH4Evt, PbEvtCommandComplete, 4, 1, 0x09, 0x20, 0x00 };
        CHECK(h.sock_len == sizeof(exp_cc_2009) && memcmp(h.sock, exp_cc_2009, sizeof(exp_cc_2009)) == 0);

        /* 0x200a(1) -> injects internal 0x2035(handle=0, rpa1) THEN translated 0x2039(enable=1) */
        const uint8_t cmd_200a_en[5] = { PbH4Cmd, 0x0a, 0x20, 0x01, 0x01 };
        const uint8_t exp_2035[11] = { PbH4Cmd, 0x35, 0x20, 0x07, 0x00, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0x56 };
        const uint8_t exp_2039_en[10] = { PbH4Cmd, 0x39, 0x20, 0x06, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00 };
        h.sock_len = 0;
        const unsigned logs_before_en = h.logs;
        pb_bridge_write(&h.b, 1u, cmd_200a_en, sizeof(cmd_200a_en));
        /* Step 1: internal 0x2035 goes out */
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.tx_last_len == sizeof(exp_2035) && memcmp(h.tx_last, exp_2035, sizeof(exp_2035)) == 0);
        CHECK(h.b.own_internal_op == 0x2035 && h.b.pending == 1);
        push_cc(&h, 0x2035, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0 && h.b.own_internal_op == 0);
        CHECK(h.sock_len == 0 && h.logs == logs_before_en); /* swallowed cleanly, no BTB:x */
        /* Step 2: translated 0x2039(1) goes out */
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.tx_last_len == sizeof(exp_2039_en) && memcmp(h.tx_last, exp_2039_en, sizeof(exp_2039_en)) == 0);
        CHECK(h.b.xlat_wire_op == 0x2039 && h.b.xlat_orig_op == 0x200a && h.b.xlat_adv_enable_pend == 1u);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0 && h.b.le_adv_enabled == 1u);
        const uint8_t exp_cc_200a[7] = { PbH4Evt, PbEvtCommandComplete, 4, 1, 0x0a, 0x20, 0x00 };
        CHECK(h.sock_len == sizeof(exp_cc_200a) && memcmp(h.sock, exp_cc_200a, sizeof(exp_cc_200a)) == 0);
        CHECK(strstr(h.all_logs, "BTB:e a=0x200a b=0x2039") != NULL);
        CHECK(h.b.refused_logged == 0u);

        /* 0x200a(0) -> 6-byte 0x2039(0) */
        const uint8_t cmd_200a_dis[5] = { PbH4Cmd, 0x0a, 0x20, 0x01, 0x00 };
        const uint8_t exp_2039_dis[6] = { PbH4Cmd, 0x39, 0x20, 0x02, 0x00, 0x00 };
        h.sock_len = 0;
        pb_bridge_write(&h.b, 1u, cmd_200a_dis, sizeof(cmd_200a_dis));
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.tx_last_len == sizeof(exp_2039_dis) && memcmp(h.tx_last, exp_2039_dis, sizeof(exp_2039_dis)) == 0);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0 && h.b.le_adv_enabled == 0u);
        CHECK(h.sock_len == sizeof(exp_cc_200a) && memcmp(h.sock, exp_cc_200a, sizeof(exp_cc_200a)) == 0);

        /* Re-enable without new 0x2005/0x2006 -> no redundant 0x2035 and no duplicate BTB:e log */
        const unsigned logs_before_re = h.logs;
        pb_bridge_write(&h.b, 1u, cmd_200a_en, sizeof(cmd_200a_en));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == sizeof(exp_2039_en) && memcmp(h.tx_last, exp_2039_en, sizeof(exp_2039_en)) == 0);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 1u && h.logs == logs_before_re);

        /* RPA rotation: disable -> new 0x2005(rpa2) -> enable injects 0x2035(rpa2) */
        pb_bridge_write(&h.b, 1u, cmd_200a_dis, sizeof(cmd_200a_dis));
        CHECK(pb_bridge_step(&h.b) >= 0);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);
        const uint8_t cmd_2005_rot[10] = { PbH4Cmd, 0x05, 0x20, 0x06, 0x10, 0x20, 0x30, 0x40, 0x50, 0x6e };
        pb_bridge_write(&h.b, 1u, cmd_2005_rot, sizeof(cmd_2005_rot));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2005);
        push_cc(&h, 0x2005, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);
        pb_bridge_write(&h.b, 1u, cmd_200a_en, sizeof(cmd_200a_en));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == 11 && h.last_op == 0x2035 &&
              memcmp(h.tx_last + 5, cmd_2005_rot + 4, 6) == 0);
        push_cc(&h, 0x2035, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 1u);
    }

    /* 10. Scannable ADV_IND/ADV_SCAN_IND, Directed HDC/LDC, pre-0x2006 local OK, auto pre-disable on active 0x2006 */
    {
        Harness h; init_up(&h);
        /* Before any 0x2006: 0x2008 & 0x2009 answer locally */
        uint8_t cmd_2008[36] = { PbH4Cmd, 0x08, 0x20, 32, 3, 1, 2, 3 };
        uint8_t cmd_2009[36] = { PbH4Cmd, 0x09, 0x20, 32, 4, 0x03, 0x09, 'O', 'K' };
        pb_bridge_write(&h.b, 1u, cmd_2008, sizeof(cmd_2008));
        pb_bridge_write(&h.b, 1u, cmd_2009, sizeof(cmd_2009));
        CHECK(h.tx_count == 0 && h.sock_len == 14);
        CHECK(h.sock[4] == 0x08 && h.sock[6] == 0x00 && h.sock[11] == 0x09 && h.sock[13] == 0x00);

        /* Cache a random addr, then configure ADV_IND (type=0) with Own_Address_Type=0 (Public) */
        const uint8_t cmd_2005[10] = { PbH4Cmd, 0x05, 0x20, 0x06, 1, 2, 3, 4, 5, 0x46 };
        pb_bridge_write(&h.b, 1u, cmd_2005, sizeof(cmd_2005));
        CHECK(pb_bridge_step(&h.b) >= 0);
        push_cc(&h, 0x2005, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);

        const uint8_t adv_ind[19] = {
            PbH4Cmd, 0x06, 0x20, 15,
            0x30, 0x00, 0x60, 0x00,
            0x00, /* ADV_IND */
            0x00, /* Public */
            0x00, 0, 0, 0, 0, 0, 0,
            0x05, /* ch 37 + 39 */
            0x02
        };
        pb_bridge_write(&h.b, 1u, adv_ind, sizeof(adv_ind));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == 29 && h.last_op == 0x2036);
        CHECK(h.tx_last[5] == 0x13 && h.tx_last[6] == 0x00 && h.tx_last[7] == 0x30 && h.tx_last[10] == 0x60 &&
              h.tx_last[13] == 0x05 && h.tx_last[14] == 0x00 && h.tx_last[22] == 0x02);
        const uint8_t cc_2036[8] = { PbH4Evt, PbEvtCommandComplete, 5, 1, 0x36, 0x20, 0x00, 0x04 };
        push_rx(&h, cc_2036, sizeof(cc_2036));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_scannable == 1u && h.b.le_adv_directed == 0u);

        /* Scannable 0x2009 -> translates to 0x2038 (12 bytes: 8 + 4) */
        h.sock_len = 0;
        pb_bridge_write(&h.b, 1u, cmd_2009, sizeof(cmd_2009));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == 12 && h.last_op == 0x2038 &&
              h.tx_last[3] == 8 && h.tx_last[4] == 0 && h.tx_last[5] == 3 && h.tx_last[6] == 1 &&
              h.tx_last[7] == 4 && memcmp(h.tx_last + 8, cmd_2009 + 5, 4) == 0);
        push_cc(&h, 0x2038, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.sock_len == 7 && h.sock[4] == 0x09 && h.sock[5] == 0x20 && h.sock[6] == 0x00);

        /* 0x2008 len=0 and oversize len=0xff (clamped to 31) */
        uint8_t adv_empty[36] = { PbH4Cmd, 0x08, 0x20, 32, 0 };
        pb_bridge_write(&h.b, 1u, adv_empty, sizeof(adv_empty));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == 8 && h.last_op == 0x2037 && h.tx_last[3] == 4 && h.tx_last[7] == 0);
        push_cc(&h, 0x2037, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);

        uint8_t adv_over[36] = { PbH4Cmd, 0x08, 0x20, 32, 0xff };
        memset(adv_over + 5, 0xab, 31);
        pb_bridge_write(&h.b, 1u, adv_over, sizeof(adv_over));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == 39 && h.last_op == 0x2037 && h.tx_last[3] == 35 && h.tx_last[7] == 31);
        push_cc(&h, 0x2037, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);

        /* Enable with Public address -> NO 0x2035 injected, straight to 0x2039(1) */
        const uint8_t en[5] = { PbH4Cmd, 0x0a, 0x20, 1, 1 };
        pb_bridge_write(&h.b, 1u, en, sizeof(en));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039 && h.tx_last_len == 10);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 1u);

        /* Re-setting 0x2006 while enabled -> auto-injects internal pre-disable 0x2039(0), then ADV_DIRECT_IND HDC (0x01) */
        const uint8_t adv_hdc[19] = {
            PbH4Cmd, 0x06, 0x20, 15,
            0x00, 0x00, 0x00, 0x00, /* directed HDC: min=0 NOT clamped */
            0x01,                   /* ADV_DIRECT_IND HDC -> 0x001D */
            0x03,                   /* Own_Address_Type = RPA with Random fallback */
            0x01, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
            0x07, 0x00
        };
        h.sock_len = 0;
        pb_bridge_write(&h.b, 1u, adv_hdc, sizeof(adv_hdc));
        /* First out: internal pre-disable 0x2039(0) */
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039 && h.tx_last_len == 6 && h.tx_last[4] == 0x00 && h.b.own_internal_op == 0x2039);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.sock_len == 0 && h.b.pending == 0); /* pre-disable CC swallowed */
        /* Second out: 0x2036 with props=0x001D, interval=0, Peer_Address preserved */
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2036 && h.tx_last_len == 29);
        CHECK(h.tx_last[5] == 0x1d && h.tx_last[6] == 0x00 && h.tx_last[7] == 0x00 && h.tx_last[10] == 0x00 &&
              h.tx_last[15] == 0x01 && h.tx_last[16] == 0xaa && h.tx_last[21] == 0xff);
        push_rx(&h, cc_2036, sizeof(cc_2036));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.sock_len == 7 && h.sock[4] == 0x06 && h.sock[5] == 0x20);
        CHECK(h.b.le_adv_directed == 1u && h.b.le_adv_scannable == 0u);

        /* 0x2008 on directed adv -> answered locally, NOT sent to UART */
        h.sock_len = 0;
        const unsigned tx_before_dir = h.tx_count;
        pb_bridge_write(&h.b, 1u, cmd_2008, sizeof(cmd_2008));
        CHECK(h.tx_count == tx_before_dir && h.sock_len == 7 && h.sock[4] == 0x08 && h.sock[6] == 0x00);

        /* Enable with Own_Address_Type == 3 -> DOES inject 0x2035 before 0x2039(1) */
        pb_bridge_write(&h.b, 1u, en, sizeof(en));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2035 && h.b.own_internal_op == 0x2035);
        push_cc(&h, 0x2035, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039 && h.tx_last_len == 10);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 1u);

        /* Check ADV_SCAN_IND (0x02->0x0012), ADV_DIRECT_IND LDC (0x04->0x0015), unknown (0x99->0x0010) */
        const struct { uint8_t type; uint16_t props; uint8_t scan; uint8_t dir; } cases[3] = {
            { 0x02, 0x0012, 1, 0 },
            { 0x04, 0x0015, 0, 1 },
            { 0x99, 0x0010, 0, 0 },
        };
        for (unsigned c = 0; c < 3; ++c) {
            uint8_t p[19] = { PbH4Cmd, 0x06, 0x20, 15, 0x40, 0x00, 0x30, 0x00, cases[c].type, 0, 0, 0,0,0,0,0,0, 7, 0 };
            pb_bridge_write(&h.b, 1u, p, sizeof(p));
            if (c == 0) {
                /* First iteration auto pre-disables from active adv above */
                CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039 && h.tx_last_len == 6);
                push_cc(&h, 0x2039, 0);
                CHECK(pb_bridge_step(&h.b) >= 0);
            }
            CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2036);
            CHECK(h.tx_last[5] == (uint8_t)cases[c].props && h.tx_last[6] == (uint8_t)(cases[c].props >> 8));
            /* max (0x30) < min (0x40) clamped to 0x40 */
            CHECK(h.tx_last[7] == 0x40 && h.tx_last[10] == 0x40);
            CHECK(h.b.le_adv_scannable == cases[c].scan && h.b.le_adv_directed == cases[c].dir);
            push_rx(&h, cc_2036, sizeof(cc_2036));
            CHECK(pb_bridge_step(&h.b) >= 0);
        }
    }

    /* 11. Pipelined burst + Set_Terminated drop/pass + error CC/CS + HCI_Reset state clear */
    {
        Harness h; init_up(&h);
        /* Pipeline 0x2006 + 0x2008 + 0x200a(1) + 0x200a(0) in ONE burst before stepping */
        const uint8_t p_2006[19] = { PbH4Cmd, 0x06, 0x20, 15, 0x30, 0x00, 0x30, 0x00, 0x03, 0x00, 0, 0,0,0,0,0,0, 7, 0 };
        uint8_t p_2008[36] = { PbH4Cmd, 0x08, 0x20, 32, 2, 0xaa, 0xbb };
        const uint8_t p_en[5]  = { PbH4Cmd, 0x0a, 0x20, 1, 1 };
        const uint8_t p_dis[5] = { PbH4Cmd, 0x0a, 0x20, 1, 0 };
        pb_bridge_write(&h.b, 1u, p_2006, sizeof(p_2006));
        pb_bridge_write(&h.b, 1u, p_2008, sizeof(p_2008)); /* must translate to 0x2037 even before 0x2036 CC! */
        pb_bridge_write(&h.b, 1u, p_en, sizeof(p_en));
        pb_bridge_write(&h.b, 1u, p_dis, sizeof(p_dis));

        const uint8_t cc_2036[8] = { PbH4Evt, PbEvtCommandComplete, 5, 1, 0x36, 0x20, 0x00, 0x00 };
        /* Drain 0x2036 */
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2036);
        push_rx(&h, cc_2036, sizeof(cc_2036));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_handle_ready == 1u);
        /* Drain 0x2037 */
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2037 && h.tx_last_len == 10);
        push_cc(&h, 0x2037, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);
        /* Drain 0x2039(1) -> le_adv_enabled = 1 */
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039 && h.tx_last_len == 10 && h.b.xlat_adv_enable_pend == 1u);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 1u);
        /* Drain 0x2039(0) -> le_adv_enabled = 0 */
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039 && h.tx_last_len == 6 && h.b.xlat_adv_enable_pend == 0u);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 0u);

        /* Pipelined 0x200a(1) followed immediately by 0x2006 -> auto pre-disable injected between them! */
        pb_bridge_write(&h.b, 1u, p_en, sizeof(p_en));
        pb_bridge_write(&h.b, 1u, p_2006, sizeof(p_2006));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039 && h.tx_last_len == 10);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 1u);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039 && h.tx_last_len == 6 && h.b.own_internal_op == 0x2039);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 0u);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2036);
        push_rx(&h, cc_2036, sizeof(cc_2036));
        CHECK(pb_bridge_step(&h.b) >= 0);

        /* Enable, then test HCI_LE_Advertising_Set_Terminated (handle=0 dropped & clears le_adv_enabled; handle=1 passed) */
        pb_bridge_write(&h.b, 1u, p_en, sizeof(p_en));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039);
        push_cc(&h, 0x2039, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 1u);

        h.sock_len = 0;
        const unsigned dropped_before = h.b.frames_dropped;
        const uint8_t term_h0[9] = { PbH4Evt, PbEvtLeMeta, 6, 0x12, 0x00, 0x00, 0x40, 0x00, 0x00 };
        const uint8_t term_h1[9] = { PbH4Evt, PbEvtLeMeta, 6, 0x12, 0x00, 0x01, 0x41, 0x00, 0x00 };
        push_rx(&h, term_h0, sizeof(term_h0));
        push_rx(&h, term_h1, sizeof(term_h1));
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.b.le_adv_enabled == 0u && h.b.frames_dropped == dropped_before + 1u);
        CHECK(h.sock_len == sizeof(term_h1) && memcmp(h.sock, term_h1, sizeof(term_h1)) == 0);

        /* Error handling: internal 0x2035 error logs BTB:x and is swallowed; translated 0x2036 error truncates to 7B; CS rewrites */
        const uint8_t p_2005[10] = { PbH4Cmd, 0x05, 0x20, 6, 9, 8, 7, 6, 5, 0x54 };
        pb_bridge_write(&h.b, 1u, p_2005, sizeof(p_2005));
        CHECK(pb_bridge_step(&h.b) >= 0);
        push_cc(&h, 0x2005, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);

        uint8_t p_2006_err[19] = { PbH4Cmd, 0x06, 0x20, 15, 0x30, 0, 0x30, 0, 0x03, 0x01, 0, 0,0,0,0,0,0, 7, 0 };
        h.sock_len = 0;
        pb_bridge_write(&h.b, 1u, p_2006_err, sizeof(p_2006_err));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2036);
        const uint8_t cc_2036_err[8] = { PbH4Evt, PbEvtCommandComplete, 5, 1, 0x36, 0x20, 0x0c, 0x7f };
        push_rx(&h, cc_2036_err, sizeof(cc_2036_err));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.sock_len == 7 && h.sock[2] == 4 && h.sock[4] == 0x06 && h.sock[5] == 0x20 && h.sock[6] == 0x0c);

        /* Trigger internal 0x2035 with status=0x12 (swallowed + BTB:x logged) and 0x2039 Command Status (rewritten to 0x200a) */
        h.sock_len = 0;
        pb_bridge_write(&h.b, 1u, p_en, sizeof(p_en));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2035);
        push_cc(&h, 0x2035, 0x12);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.sock_len == 0 && h.b.pending == 0);
        CHECK(strstr(h.all_logs, "BTB:x op=0x2035 v=0x12") != NULL);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039);
        const uint8_t cs_2039_err[7] = { PbH4Evt, PbEvtCommandStatus, 4, 0x0c, 1, 0x39, 0x20 };
        push_rx(&h, cs_2039_err, sizeof(cs_2039_err));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 0u);
        const uint8_t exp_cs_200a[7] = { PbH4Evt, PbEvtCommandStatus, 4, 0x0c, 1, 0x0a, 0x20 };
        CHECK(h.sock_len == sizeof(exp_cs_200a) && memcmp(h.sock, exp_cs_200a, sizeof(exp_cs_200a)) == 0);

        /* HCI_Reset (0x0c03) completion clears ALL per-connection LE adv state */
        CHECK(h.b.le_rand_addr_valid == 1u && h.b.le_adv_emulated == 1u);
        send_cmd(&h, PbOpReset);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == PbOpReset);
        push_cc(&h, PbOpReset, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);
        CHECK(h.b.le_rand_addr_valid == 0u && h.b.le_adv_rand_dirty == 0u && h.b.le_adv_emulated == 0u &&
              h.b.le_adv_handle_ready == 0u && h.b.le_adv_enabled == 0u && h.b.le_adv_tx_enabled == 0u &&
              h.b.le_adv_scannable == 0u && h.b.le_adv_directed == 0u && h.b.le_adv_own_addr_type == 0u);
    }

    /* 12. Native BT 5.x 0x2035..0x2039 passthrough 100% untouched (zero rewrite/truncation/swallow) */
    {
        Harness h; init_up(&h);
        const uint8_t nat_2036[29] = {
            PbH4Cmd, 0x36, 0x20, 25, 0x00, 0x13, 0x00, 0x20, 0, 0, 0x40, 0, 0, 7, 1, 0, 0,0,0,0,0,0, 0, 0x7f, 1, 0, 1, 0, 0
        };
        const uint8_t nat_2035[11] = { PbH4Cmd, 0x35, 0x20, 7, 0x00, 1, 2, 3, 4, 5, 0x56 };
        const uint8_t nat_2037[10] = { PbH4Cmd, 0x37, 0x20, 6, 0x00, 3, 1, 2, 0xde, 0xad };
        const uint8_t nat_2038[10] = { PbH4Cmd, 0x38, 0x20, 6, 0x00, 3, 1, 2, 0xbe, 0xef };
        const uint8_t nat_2039[10] = { PbH4Cmd, 0x39, 0x20, 6, 0x01, 1, 0x00, 0, 0, 0 };

        /* Native 0x2036: 8-byte CC preserved untouched (still 8B, still 0x2036, Selected_Tx_Power=0xf8) */
        h.sock_len = 0;
        pb_bridge_write(&h.b, 1u, nat_2036, sizeof(nat_2036));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == sizeof(nat_2036) && memcmp(h.tx_last, nat_2036, sizeof(nat_2036)) == 0);
        CHECK(h.b.xlat_wire_op == 0 && h.b.own_internal_op == 0 && h.b.le_adv_emulated == 0);
        const uint8_t cc_nat_36[8] = { PbH4Evt, PbEvtCommandComplete, 5, 1, 0x36, 0x20, 0x00, 0xf8 };
        push_rx(&h, cc_nat_36, sizeof(cc_nat_36));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.sock_len == sizeof(cc_nat_36) && memcmp(h.sock, cc_nat_36, sizeof(cc_nat_36)) == 0);

        /* Native 0x2035, 0x2037, 0x2038, 0x2039: CCs forwarded untouched (NOT swallowed, NOT rewritten) */
        const struct { const uint8_t *cmd; unsigned len; uint16_t op; } nats[4] = {
            { nat_2035, sizeof(nat_2035), 0x2035 },
            { nat_2037, sizeof(nat_2037), 0x2037 },
            { nat_2038, sizeof(nat_2038), 0x2038 },
            { nat_2039, sizeof(nat_2039), 0x2039 },
        };
        for (unsigned i = 0; i < 4; ++i) {
            h.sock_len = 0;
            pb_bridge_write(&h.b, 1u, nats[i].cmd, nats[i].len);
            CHECK(pb_bridge_step(&h.b) >= 0 && h.tx_last_len == nats[i].len && memcmp(h.tx_last, nats[i].cmd, nats[i].len) == 0);
            CHECK(h.b.xlat_wire_op == 0 && h.b.own_internal_op == 0);
            push_cc(&h, nats[i].op, 0);
            CHECK(pb_bridge_step(&h.b) >= 0 && h.sock_len == 7 &&
                  h.sock[4] == (uint8_t)nats[i].op && h.sock[5] == (uint8_t)(nats[i].op >> 8) && h.sock[6] == 0x00);
        }

        /* Native Set_Terminated (handle=0) passed through untouched when not emulating */
        h.sock_len = 0;
        const uint8_t term_h0[9] = { PbH4Evt, PbEvtLeMeta, 6, 0x12, 0x00, 0x00, 0x40, 0x00, 0x00 };
        push_rx(&h, term_h0, sizeof(term_h0));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.sock_len == sizeof(term_h0) && memcmp(h.sock, term_h0, sizeof(term_h0)) == 0);

        /* Transition from legacy 0x2006 to native 0x2036(handle=0) clears emulation so native Set_Terminated passes */
        const uint8_t leg_2006[19] = { PbH4Cmd, 0x06, 0x20, 15, 0x20, 0, 0x20, 0, 3, 0, 0, 0,0,0,0,0,0, 7, 0 };
        pb_bridge_write(&h.b, 1u, leg_2006, sizeof(leg_2006));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_emulated == 1u);
        push_rx(&h, cc_nat_36, sizeof(cc_nat_36));
        CHECK(pb_bridge_step(&h.b) >= 0);

        pb_bridge_write(&h.b, 1u, nat_2036, sizeof(nat_2036));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_emulated == 0u);
        push_rx(&h, cc_nat_36, sizeof(cc_nat_36));
        CHECK(pb_bridge_step(&h.b) >= 0);
        h.sock_len = 0;
        push_rx(&h, term_h0, sizeof(term_h0));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.sock_len == sizeof(term_h0) && memcmp(h.sock, term_h0, sizeof(term_h0)) == 0);
    }

    /* 13. Disconnect mid-xlat + ring wraparound split-header flags + atomic room check on full to_uart */
    {
        /* 13a. Disconnect while translated 0x2036 is in-flight, then reconnect with clean state */
        Harness h; init_up(&h);
        const uint8_t p_2005[10] = { PbH4Cmd, 0x05, 0x20, 6, 1, 2, 3, 4, 5, 0x56 };
        const uint8_t p_2006[19] = { PbH4Cmd, 0x06, 0x20, 15, 0x20, 0, 0x20, 0, 3, 1, 0, 0,0,0,0,0,0, 7, 0 };
        const uint8_t p_en[5]    = { PbH4Cmd, 0x0a, 0x20, 1, 1 };
        pb_bridge_write(&h.b, 1u, p_2005, sizeof(p_2005));
        CHECK(pb_bridge_step(&h.b) >= 0);
        push_cc(&h, 0x2005, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);

        pb_bridge_write(&h.b, 1u, p_2006, sizeof(p_2006));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 1 && h.b.xlat_wire_op == 0x2036);
        pb_bridge_disconnect(&h.b, 1u);
        CHECK(h.b.le_adv_emulated == 0u && h.b.le_rand_addr_valid == 0u && h.b.le_adv_noted == 0u);
        CHECK(pb_bridge_connect(&h.b, 1u, 200) == PbBridgeBusy);
        /* In-flight 0x2036 CC arrives -> dropped (!client), pending->0; then own_reset runs */
        const uint8_t cc_36[8] = { PbH4Evt, PbEvtCommandComplete, 5, 1, 0x36, 0x20, 0x00, 0x00 };
        h.sock_len = 0;
        push_rx(&h, cc_36, sizeof(cc_36));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0 && h.sock_len == 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == PbOpReset);
        push_cc(&h, PbOpReset, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.own_reset == 0);
        CHECK(pb_bridge_connect(&h.b, 1u, 200) == PbBridgeOk);
        CHECK(h.b.le_adv_emulated == 0u && h.b.le_rand_addr_valid == 0u && h.b.le_adv_noted == 0u);

        /* 13b. Ring wraparound with split 2-byte header carrying kRingFlagXlat (0x2036) & kRingFlagInternal (0x2035) */
        pb_bridge_write(&h.b, 1u, p_2005, sizeof(p_2005));
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2005);
        push_cc(&h, 0x2005, 0);
        CHECK(pb_bridge_step(&h.b) >= 0);

        /* Advance ring head to PbBridgeRingBytes - 1 (16383) so 0x2036's 2-byte flagged header splits [16383]/[0] */
        for (unsigned pass = 0; pass < 2; ++pass) {
            uint32_t cur = h.b.to_uart.head & (PbBridgeRingBytes - 1u);
            uint32_t dist = (PbBridgeRingBytes - 1u - cur) & (PbBridgeRingBytes - 1u);
            if (dist < 7u) dist += PbBridgeRingBytes;
            while (dist > 0) {
                uint32_t chunk = dist > 107u ? 107u : dist;
                if (dist - chunk > 0 && dist - chunk < 7u) chunk = dist - 7u;
                uint32_t pay = chunk - 7u; /* 2B ring hdr + 5B ACL hdr */
                uint8_t acl_p[105] = { PbH4Acl, 0x01, 0x00, (uint8_t)pay, (uint8_t)(pay >> 8) };
                pb_bridge_write(&h.b, 1u, acl_p, 5u + pay);
                CHECK(pb_bridge_step(&h.b) >= 0);
                dist -= chunk;
            }
            CHECK((h.b.to_uart.head & (PbBridgeRingBytes - 1u)) == PbBridgeRingBytes - 1u);
            if (pass == 0) {
                pb_bridge_write(&h.b, 1u, p_2006, sizeof(p_2006));
                CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2036 && h.tx_last_len == 29 && h.b.xlat_wire_op == 0x2036);
                push_rx(&h, cc_36, sizeof(cc_36));
                CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_handle_ready == 1u);
            } else {
                pb_bridge_write(&h.b, 1u, p_en, sizeof(p_en));
                CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2035 && h.tx_last_len == 11 && h.b.own_internal_op == 0x2035);
                push_cc(&h, 0x2035, 0);
                CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);
                CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x2039 && h.tx_last_len == 10 && h.b.xlat_wire_op == 0x2039);
                push_cc(&h, 0x2039, 0);
                CHECK(pb_bridge_step(&h.b) >= 0 && h.b.le_adv_enabled == 1u);
            }
        }

        /* 13c. Atomic room check: fill to_uart leaving < 39B free -> 0x2006 & 0x200a(1) drop cleanly without partial enqueue */
        const uint8_t acl_big[1005] = { PbH4Acl, 0x01, 0x00, 0xe8, 0x03 }; /* 1007B in ring */
        for (unsigned i = 0; i < 16; ++i) pb_bridge_write(&h.b, 1u, acl_big, sizeof(acl_big)); /* 16112B used, 272B free */
        const uint8_t acl_fill[255] = { PbH4Acl, 0x01, 0x00, 250, 0 }; /* 257B in ring -> 15B free (< 25B and < 39B!) */
        pb_bridge_write(&h.b, 1u, acl_fill, sizeof(acl_fill));
        const uint32_t used_before = h.b.to_uart.tail - h.b.to_uart.head;
        const uint32_t drop_before = h.b.tx_dropped;
        pb_bridge_write(&h.b, 1u, p_2006, sizeof(p_2006));
        CHECK(h.b.tx_dropped == drop_before + 1u);
        CHECK((h.b.to_uart.tail - h.b.to_uart.head) == used_before);
        CHECK(h.b.le_adv_enabled == 1u); /* untouched! */

        h.b.le_adv_rand_dirty = 1u;
        pb_bridge_write(&h.b, 1u, p_en, sizeof(p_en));
        CHECK(h.b.tx_dropped == drop_before + 2u);
        CHECK((h.b.to_uart.tail - h.b.to_uart.head) == used_before);
        CHECK(h.b.le_adv_rand_dirty == 1u); /* untouched! */
    }

    /* 14. Dark-awake event wait policy (pb_bridge_dark_sleep_ms) + S2Idle IBS quiesce (pb_bridge_quiesce_ibs) */
    {
        /* 14a. Dark-awake event wait truth table */
        CHECK(pb_bridge_dark_sleep_ms(PbBridgeIdlePollMs, 1, 1, 1) == PbBridgeDarkEventPollMs);
        CHECK(pb_bridge_dark_sleep_ms(PbBridgeNoClientPollMs, 1, 1, 1) == PbBridgeDarkEventPollMs);
        CHECK(pb_bridge_dark_sleep_ms(PbBridgeIdlePollMs, 1, 0, 1) == PbBridgeScreenOffPollMs);
        CHECK(pb_bridge_dark_sleep_ms(PbBridgeIdlePollMs, 1, 1, 0) == PbBridgeScreenOffPollMs);
        CHECK(pb_bridge_dark_sleep_ms(PbBridgeIdlePollMs, 0, 1, 1) == PbBridgeScreenOffPollMs);
        CHECK(pb_bridge_dark_sleep_ms(PbBridgeIdlePollMs, 0, 0, 1) == PbBridgeIdlePollMs);
        CHECK(pb_bridge_dark_sleep_ms(PbBridgeNoClientPollMs, 1, 0, 1) == PbBridgeNoClientPollMs);
        CHECK(pb_bridge_dark_sleep_ms(PbBridgeNoClientPollMs, 0, 1, 1) == PbBridgeNoClientPollMs);
        CHECK(pb_bridge_dark_sleep_ms(PbBridgeBusyPollMs, 1, 1, 1) == PbBridgeBusyPollMs);
        CHECK(pb_bridge_dark_sleep_ms(0, 1, 1, 1) == 0);
        CHECK(pb_bridge_dark_sleep_ms(PbBridgeStop, 1, 1, 1) == PbBridgeStop);

        /* 14b. pb_bridge_quiesce_ibs with IBS disabled -> no-op */
        Harness h; init_up(&h);
        CHECK(pb_bridge_quiesce_ibs(NULL) == PbBridgeStop);
        CHECK(pb_bridge_quiesce_ibs(&h.b) == 0 && h.tx_count == 0);

        /* 14c. pb_bridge_quiesce_ibs with IBS enabled & awake -> sends 0xFE once, then idempotent */
        pb_bridge_set_ibs_sleep(&h.b, 1);
        CHECK(h.b.ibs.tx == PbIbsAwake);
        CHECK(pb_bridge_quiesce_ibs(&h.b) == 1);
        CHECK(h.tx_count == 1 && h.tx_last_len == 1 && h.tx_last[0] == PbIbsSleep);
        CHECK(h.b.ibs.tx == PbIbsAsleep && h.b.ibs.sleeps_sent == 1);
        CHECK(pb_bridge_quiesce_ibs(&h.b) == 0 && h.tx_count == 1);

        /* 14d. Post-resume natural TX wake (0xFD -> 0xFC -> HCI cmd) and RX wake (0xFD -> 0xFC) */
        send_cmd(&h, 0x1001);
        CHECK(pb_bridge_step(&h.b) >= 0);
        CHECK(h.tx_count == 2 && h.tx_last_len == 1 && h.tx_last[0] == PbIbsWake && h.b.ibs.tx == PbIbsWaking);
        const uint8_t ack = PbIbsWakeAck;
        push_rx(&h, &ack, 1);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.ibs.tx == PbIbsAwake);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == 0x1001 && h.b.pending == 1);
        push_cc(&h, 0x1001, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.b.pending == 0);

        /* Quiesce again and verify peer-initiated 0xFD -> 0xFC still works */
        CHECK(pb_bridge_quiesce_ibs(&h.b) == 1 && h.b.ibs.tx == PbIbsAsleep);
        const uint8_t peer_wake = PbIbsWake;
        push_rx(&h, &peer_wake, 1);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.ibs_acks == 1 && h.b.ibs.peer_awake == 1);

        /* 14e. Write error during quiesce trips PbGuardWrite and returns PbBridgeStop */
        h.b.ibs.tx = PbIbsAwake;
        h.write_err = true;
        CHECK(pb_bridge_quiesce_ibs(&h.b) == PbBridgeStop);
        CHECK(h.b.guard == PbGuardWrite && h.b.link == PbLinkDead);
        CHECK(pb_bridge_quiesce_ibs(&h.b) == PbBridgeStop);
    }

    /* 15. ACL/SCO handle tracking (0x03/0x2C/0x05, excludes 0x2edc) + screen-off A2DP cadence + ACL TX burst */
    {
        /* 15a. Screen-off sleep policy clamps to PbBridgeAclPollMs (4ms) whenever acl_active > 0 */
        CHECK(pb_bridge_sleep_ms(PbBridgeIdlePollMs, 1, 1, 1, 1) == PbBridgeAclPollMs);
        CHECK(pb_bridge_sleep_ms(PbBridgeIdlePollMs, 1, 0, 1, 1) == PbBridgeAclPollMs);
        CHECK(pb_bridge_sleep_ms(PbBridgeIdlePollMs, 0, 0, 1, 1) == PbBridgeAclPollMs);
        CHECK(pb_bridge_sleep_ms(PbBridgeBusyPollMs, 1, 1, 1, 1) == PbBridgeBusyPollMs);
        CHECK(pb_bridge_sleep_ms(0, 1, 1, 1, 1) == 0);
        CHECK(pb_bridge_sleep_ms(PbBridgeStop, 1, 1, 1, 1) == PbBridgeStop);
        /* When acl_active == 0, reverts to exact dark-awake policy */
        CHECK(pb_bridge_sleep_ms(PbBridgeIdlePollMs, 1, 1, 1, 0) == PbBridgeDarkEventPollMs);
        CHECK(pb_bridge_sleep_ms(PbBridgeIdlePollMs, 1, 0, 1, 0) == PbBridgeScreenOffPollMs);
        CHECK(pb_bridge_sleep_ms(PbBridgeIdlePollMs, 0, 0, 1, 0) == PbBridgeIdlePollMs);

        /* 15b. Snoop Connection Complete (0x03), Sync Conn Complete (0x2C), Disconnection Complete (0x05) */
        Harness h; init_up(&h);
        CHECK(pb_bridge_acl_active(&h.b) == 0u);
        CHECK(pb_bridge_acl_active(NULL) == 0u);

        /* Failed Connection Complete (status != 0) is ignored */
        const uint8_t conn_fail[14] = { PbH4Evt, 0x03, 11, 0x04, 0x0b, 0x00, 1,2,3,4,5,6, 0x01, 0x00 };
        push_rx(&h, conn_fail, sizeof(conn_fail));
        CHECK(pb_bridge_step(&h.b) >= 0 && pb_bridge_acl_active(&h.b) == 0u);

        /* Debug handle 0x2edc (masked 0x0edc) and out-of-range 0x0f00 are ignored */
        const uint8_t conn_dbg[14] = { PbH4Evt, 0x03, 11, 0x00, 0xdc, 0x2e, 1,2,3,4,5,6, 0x01, 0x00 };
        const uint8_t conn_oob[14] = { PbH4Evt, 0x03, 11, 0x00, 0x00, 0x0f, 1,2,3,4,5,6, 0x01, 0x00 };
        push_rx(&h, conn_dbg, sizeof(conn_dbg));
        push_rx(&h, conn_oob, sizeof(conn_oob));
        CHECK(pb_bridge_step(&h.b) >= 0 && pb_bridge_acl_active(&h.b) == 0u);

        /* Valid ACL handle 0x000b (e.g. A2DP earbuds) + duplicate idempotent + valid SCO handle 0x000c */
        const uint8_t conn_acl[14] = { PbH4Evt, 0x03, 11, 0x00, 0x0b, 0x00, 1,2,3,4,5,6, 0x01, 0x00 };
        const uint8_t conn_sco[20] = { PbH4Evt, 0x2c, 17, 0x00, 0x0c, 0x00, 1,2,3,4,5,6, 0x02, 0,0,0,0,0,0,0 };
        push_rx(&h, conn_acl, sizeof(conn_acl));
        push_rx(&h, conn_acl, sizeof(conn_acl)); /* duplicate */
        push_rx(&h, conn_sco, sizeof(conn_sco));
        CHECK(pb_bridge_step(&h.b) >= 0 && pb_bridge_acl_active(&h.b) == 2u);

        /* 15c. Burst TX drain during active ACL: 6 queued A2DP ACL frames drain 4 in step 1 + 2 in step 2 */
        const uint8_t a2dp[15] = { PbH4Acl, 0x0b, 0x20, 10, 0, 1,2,3,4,5,6,7,8,9,10 };
        const unsigned tx_before = h.tx_count;
        for (unsigned i = 0; i < 6u; ++i) pb_bridge_write(&h.b, 1u, a2dp, sizeof(a2dp));
        CHECK(pb_bridge_step(&h.b) == 0); /* 4 drained, 2 remain -> sleep 0ms */
        CHECK(h.tx_count == tx_before + PbBridgeTxBurstMax);
        CHECK(pb_bridge_step(&h.b) == PbBridgeBusyPollMs); /* remaining 2 drained */
        CHECK(h.tx_count == tx_before + 6u);

        /* Failed Disconnection Complete (status != 0) keeps handles intact */
        const uint8_t disc_fail[7] = { PbH4Evt, 0x05, 4, 0x02, 0x0b, 0x00, 0x13 };
        push_rx(&h, disc_fail, sizeof(disc_fail));
        CHECK(pb_bridge_step(&h.b) >= 0 && pb_bridge_acl_active(&h.b) == 2u);

        /* Disconnection Complete removes 0x000b -> count 1, then 0x000c -> count 0 */
        const uint8_t disc_acl[7] = { PbH4Evt, 0x05, 4, 0x00, 0x0b, 0x00, 0x13 };
        const uint8_t disc_sco[7] = { PbH4Evt, 0x05, 4, 0x00, 0x0c, 0x00, 0x13 };
        push_rx(&h, disc_acl, sizeof(disc_acl));
        CHECK(pb_bridge_step(&h.b) >= 0 && pb_bridge_acl_active(&h.b) == 1u);
        push_rx(&h, disc_sco, sizeof(disc_sco));
        CHECK(pb_bridge_step(&h.b) >= 0 && pb_bridge_acl_active(&h.b) == 0u);

        /* HCI_Reset clears active ACL handles */
        push_rx(&h, conn_acl, sizeof(conn_acl));
        CHECK(pb_bridge_step(&h.b) >= 0 && pb_bridge_acl_active(&h.b) == 1u);
        send_cmd(&h, PbOpReset);
        CHECK(pb_bridge_step(&h.b) >= 0 && h.last_op == PbOpReset);
        push_cc(&h, PbOpReset, 0);
        CHECK(pb_bridge_step(&h.b) >= 0 && pb_bridge_acl_active(&h.b) == 0u);

        /* Disconnect clears active ACL handles */
        push_rx(&h, conn_acl, sizeof(conn_acl));
        CHECK(pb_bridge_step(&h.b) >= 0 && pb_bridge_acl_active(&h.b) == 1u);
        pb_bridge_disconnect(&h.b, 1u);
        CHECK(pb_bridge_acl_active(&h.b) == 0u);
    }

    printf("PASS BtBridge 24B156 Phase 2 tests (%u assertions)\n", checks);
    return 0;
}

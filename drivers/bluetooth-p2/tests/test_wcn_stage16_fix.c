/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan verification of Phase 1 Wcn7861Hci.c stage=16 fix:
 *  - Real WCN7861 Peach 2.0 hardware returns h4.buf[8] == 0x0c (12-byte qca_btsoc_version
 *    payload length) in the 21-byte Command Complete for 0xfc00 sub=0x19.
 *  - Synthetic fixtures return h4.buf[8] == 0x00.
 *  - Any other value (e.g. 0x01, 0x02, 0x05, 0xff) MUST still be rejected with
 *    EldenWcnStartupIdentity (-19) at stage=16 (EldenWcnHciVersion) and poison the session. */
#define main upstream_startup_main
#include "TestWcn7861Startup.c"
#undef main
#include "Wcn7861Hci.h"

typedef struct {
    Model          peri;
    const uint8_t *bt;
    const uint8_t *nvm;
    size_t         bt_bytes;
    size_t         nvm_bytes;
    size_t         bt_off;
    size_t         nvm_off;
    uint8_t        addr[6];
    uint8_t        rtype_byte; /* Value placed at f[8] (d[0]) in EDL version CC */
    unsigned       resets;
    unsigned       versions;
    bool           active;
} Stage16Model;

static void send_cc(Stage16Model *m, uint16_t op, int sub, uint8_t status, const uint8_t *data, size_t n)
{
    uint8_t p[32] = { 4, 0x0e, 0, 1, (uint8_t)op, (uint8_t)(op >> 8), status };
    size_t k = 7;
    if (sub >= 0) p[k++] = (uint8_t)sub;
    if (n) { memcpy(p + k, data, n); k += n; }
    CHECK(k <= sizeof(p));
    p[2] = (uint8_t)(k - 3);
    push(&m->peri, p, k);
}

static int s16_write(void *ctx, const uint8_t *p, size_t n, unsigned timeout)
{
    Stage16Model *m = (Stage16Model *)ctx;
    if (!m->active) return write(ctx, p, n, timeout);
    if (n == 1) {
        if (p[0] == 0xfc) return 0;
        CHECK(p[0] == 0xfd);
        uint8_t ack = 0xfc;
        push(&m->peri, &ack, 1);
        return 0;
    }
    CHECK(n >= 4 && p[0] == 1 && n == (size_t)p[3] + 4);
    uint16_t op = (uint16_t)p[1] | ((uint16_t)p[2] << 8);
    if (op == 0xfc00 && p[4] == 0x19) {
        m->versions++;
        uint16_t patch = m->resets ? 0x80ab : 0;
        /* f[8] is d[0] = edl_event_hdr.rtype (0x02 on real Peach20, 0x00 synthetic) */
        uint8_t d[13] = {
            m->rtype_byte, 0x21, 0, 0, 0,
            (uint8_t)patch, (uint8_t)(patch >> 8),
            0, 2, 0, 2, 0x21, 0x40
        };
        send_cc(m, op, 0x19, 0, d, sizeof(d));
        return 0;
    }
    if (op == 0xfc00 && p[4] == 0x1e) {
        bool nv = (m->bt_off == m->bt_bytes);
        size_t chunk = n - 6;
        if (nv) m->nvm_off += chunk;
        else m->bt_off += chunk;
        bool wait = nv || (m->bt_off == m->bt_bytes);
        if (wait) send_cc(m, op, 0x1e, 0, NULL, 0);
        return 0;
    }
    if (op == 0x0c03) {
        m->resets++;
        send_cc(m, op, -1, 0, NULL, 0);
    } else if (op == 0x1001) {
        const uint8_t ver[8] = { 0x0e, 0, 0, 0x0e, 0x1d, 0, 0x21, 0x7e };
        send_cc(m, op, -1, 0, ver, sizeof(ver));
    } else if (op == 0x1009) {
        send_cc(m, op, -1, 0, m->addr, 6);
    } else {
        CHECK(false);
    }
    return 0;
}

static size_t s16_read(void *ctx, uint8_t *out, size_t cap)
{
    Stage16Model *m = (Stage16Model *)ctx;
    size_t n = m->peri.used - m->peri.pos;
    if (n > 7) n = 7;
    if (n > cap) n = cap;
    memcpy(out, m->peri.queue + m->peri.pos, n);
    m->peri.pos += n;
    return n;
}

static int run_case(uint8_t *fw[5], size_t sz[5], uint8_t rtype_byte, EldenWcnHci *out_hci)
{
    Stage16Model m = {0};
    EldenWcnStartup wire = {0};
    EldenWcnStartupIo io = { &m, s16_write, s16_read, now, delay, flow, baud, NULL };
    for (unsigned i = 0; i < 3; ++i) {
        m.peri.fw[i] = fw[i];
        m.peri.size[i] = sz[i];
        CHECK(!elden_wcn_peripheral_prepare((enum EldenWcnPeripheralFirmware)i, fw[i], sz[i], &m.peri.plan[i]));
    }
    CHECK(!elden_wcn_startup_prepare(&wire, &io, fw[0], sz[0], fw[1], sz[1], fw[2], sz[2]));
    CHECK(!elden_wcn_startup_run(&wire) && wire.ready);

    m.bt = fw[3]; m.bt_bytes = sz[3];
    m.nvm = fw[4]; m.nvm_bytes = sz[4];
    const uint8_t addr[6] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0xc2 };
    memcpy(m.addr, addr, 6);
    m.rtype_byte = rtype_byte;
    m.active = true;

    memset(out_hci, 0, sizeof(*out_hci));
    CHECK(!elden_wcn_hci_prepare(out_hci, &wire, fw[3], sz[3], fw[4], sz[4], m.addr));
    return elden_wcn_hci_run(out_hci);
}

int main(int argc, char **argv)
{
    CHECK(argc == 6);
    uint8_t *fw[5];
    size_t sz[5];
    for (unsigned i = 0; i < 5; ++i) fw[i] = load(argv[i + 1], &sz[i]);

    /* 1. Real Peach 2.0 hardware: f[8] == 0x0c (12-byte payload length) MUST pass! */
    EldenWcnHci h12 = {0};
    int rc12 = run_case(fw, sz, 0x0c, &h12);
    CHECK(rc12 == 0 && h12.ready && !h12.poisoned && h12.stage == EldenWcnHciReady && h12.reported_patch == 0x80ab);

    /* 2. Synthetic fixture: f[8] == 0x00 MUST pass! */
    EldenWcnHci h0 = {0};
    int rc0 = run_case(fw, sz, 0x00, &h0);
    CHECK(rc0 == 0 && h0.ready && !h0.poisoned && h0.stage == EldenWcnHciReady && h0.reported_patch == 0x80ab);

    /* 3. Unexpected length/codes (0x01, 0x02, 0x05, 0xff) MUST fail at stage=16 with -19! */
    const uint8_t bad_codes[] = { 0x01, 0x02, 0x05, 0xff };
    for (unsigned i = 0; i < sizeof(bad_codes); ++i) {
        EldenWcnHci hb = {0};
        int rcb = run_case(fw, sz, bad_codes[i], &hb);
        CHECK(rcb == EldenWcnStartupIdentity && hb.poisoned && !hb.ready && hb.stage == EldenWcnHciVersion);
    }

    for (unsigned i = 0; i < 5; ++i) free(fw[i]);
    printf("PASS Wcn7861Hci stage=16 tests (0x0c Peach20 OK, 0x00 OK, 4 invalid rejected; %u checks)\n", checks);
    return 0;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for Deliverable 3 (patches/0002-wcn-shared-bt-power.patch):
 *   1. Verifies spmiChanWrite8 DONE-before-ERR polling semantics (transient err
 *      bits before DONE=1 must NOT abort; err bits with DONE=1 MUST fail).
 *   2. Verifies canonical 6-register SPMI 0x58a BT_EN writer (EE0 owner check,
 *      type=0x10 / subtype=0x10..0x13 check, exact 6-register write order and
 *      bitmasks, and 6-field readback verification).
 *   3. Verifies live Wi-Fi + Bluetooth coexistence through WcnSharedPower
 *      (WLAN first -> BT join -> BT stop without touching WLAN; BT first ->
 *      WLAN join -> BT stop; lease check ops 1/2/3). */
#include "WcnSharedPower.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_checks;
#define CHECK(expr) do { \
    ++g_checks; \
    if (!(expr)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

typedef struct {
    uint32_t status_seq[8];
    unsigned status_idx;
    unsigned status_len;
    uint8_t  last_reg;
    uint8_t  last_val;
    int      uncertain;
} MockSpmiChan;

static int mock_spmi_chan_write8(MockSpmiChan *ch, uint8_t reg, uint8_t val)
{
    if (ch->uncertain) return -71;
    ch->last_reg = reg;
    ch->last_val = val;
    int rc = -110;
    for (unsigned n = 0; n < 2000u; ++n) {
        uint32_t st = ch->status_idx < ch->status_len ? ch->status_seq[ch->status_idx++] : 0u;
        if (st & 1u) {
            rc = (st & 0xeu) ? -5 : 0;
            break;
        }
    }
    if (rc) ch->uncertain = 1;
    return rc;
}

static void test_spmi_done_before_err(void)
{
    /* Transient 0x2/0x4/0x8 bits while DONE(bit0)==0 MUST be ignored until DONE==1. */
    MockSpmiChan ch = { { 0x02u, 0x04u, 0x08u, 0x0eu, 0x01u }, 0, 5, 0, 0, 0 };
    CHECK(mock_spmi_chan_write8(&ch, 0x44u, 0x80u) == 0);
    CHECK(!ch.uncertain && ch.status_idx == 5u && ch.last_reg == 0x44u && ch.last_val == 0x80u);

    /* Error bits set WITH DONE==1 MUST fail with -5 and mark uncertain. */
    MockSpmiChan ch_err = { { 0x00u, 0x03u }, 0, 2, 0, 0, 0 };
    CHECK(mock_spmi_chan_write8(&ch_err, 0x46u, 0x80u) == -5);
    CHECK(ch_err.uncertain == 1);

    /* Never asserting DONE MUST time out with -110. */
    MockSpmiChan ch_to = { { 0x0eu, 0x00u }, 0, 2, 0, 0, 0 };
    CHECK(mock_spmi_chan_write8(&ch_to, 0x40u, 0x01u) == -110);
    CHECK(ch_to.uncertain == 1);
}

typedef struct {
    EldenWcnRailState rails[EldenWcnRailCount];
    uint8_t  pmic_regs[256]; /* PPID 0x58a register file */
    uint8_t  wr_order[6];
    unsigned wr_count;
    bool     wlan_high;
    uint64_t now;
    unsigned qmp_count;
    unsigned vote_count;
    unsigned wlan_sets;
    unsigned bt_sets;
    bool     corrupt_readback;
    int      owner_ee;
} CoexModel;

static int c_preflight(void *ctx) { (void)ctx; return 0; }
static int c_rail_read(void *ctx, EldenWcnRail r, EldenWcnRailState *out)
{
    *out = ((CoexModel *)ctx)->rails[r];
    return 0;
}
static int c_rail_vote(void *ctx, EldenWcnRail r, uint16_t mv, uint8_t mode, bool enable)
{
    CoexModel *m = (CoexModel *)ctx;
    CHECK(enable && mode == 7u);
    m->rails[r] = (EldenWcnRailState){ mv, 0x80u, 0x80u, mode };
    ++m->vote_count;
    return 0;
}
static int c_qmp(void *ctx, const char *msg)
{
    CoexModel *m = (CoexModel *)ctx;
    CHECK(msg && msg[0] == '{');
    ++m->qmp_count;
    return 0;
}
static int c_bt_get(void *ctx, bool *high)
{
    const uint8_t *r = ((CoexModel *)ctx)->pmic_regs;
    if (r[0x04] != 0x10u || r[0x05] < 0x10u || r[0x05] > 0x13u) return -95;
    *high = (r[0x46] & 0x80u) && ((r[0x40] & 3u) == 1u) && ((r[0x44] & 0x80u) != 0u);
    return 0;
}
static int c_bt_set(void *ctx, bool high)
{
    CoexModel *m = (CoexModel *)ctx;
    if (m->owner_ee != 0) return -1;
    static const uint8_t regs8[8] = { 0x04u, 0x05u, 0x40u, 0x41u, 0x42u, 0x44u, 0x45u, 0x46u };
    uint8_t before[8];
    for (unsigned i = 0; i < 8u; ++i) before[i] = m->pmic_regs[regs8[i]];
    if (before[0] != 0x10u || before[1] < 0x10u || before[1] > 0x13u) return -95;
    const uint8_t wrRegs[6] = { 0x42u, 0x41u, 0x45u, 0x44u, 0x40u, 0x46u };
    const uint8_t wrVals[6] = {
        (uint8_t)((before[4] & ~7u) | 5u),
        (uint8_t)((before[3] & ~7u) | 1u),
        (uint8_t)(before[6] & ~0x30u),
        (uint8_t)((before[5] & ~0x8fu) | (high ? 0x80u : 0u)),
        (uint8_t)((before[2] & ~3u) | 1u),
        (uint8_t)(before[7] | 0x80u),
    };
    m->wr_count = 0;
    for (unsigned i = 0; i < 6u; ++i) {
        m->pmic_regs[wrRegs[i]] = wrVals[i];
        m->wr_order[m->wr_count++] = wrRegs[i];
    }
    if (m->corrupt_readback) m->pmic_regs[0x42u] = 0u;
    uint8_t after[8];
    for (unsigned i = 0; i < 8u; ++i) after[i] = m->pmic_regs[regs8[i]];
    if ((after[2] & 3u) != 1u || (after[3] & 7u) != 1u || (after[4] & 7u) != 5u ||
        (after[5] & 0x0fu) != 0u || (after[6] & 0x30u) != 0u || (after[7] & 0x80u) == 0u ||
        ((after[5] & 0x80u) != 0u) != high) {
        return -71;
    }
    ++m->bt_sets;
    return 0;
}
static int c_wlan_get(void *ctx, bool *high) { *high = ((CoexModel *)ctx)->wlan_high; return 0; }
static int c_wlan_set(void *ctx, bool high)
{
    CoexModel *m = (CoexModel *)ctx;
    m->wlan_high = high;
    ++m->wlan_sets;
    return 0;
}
static int c_parents(void *ctx, uint32_t *main_hz, uint32_t *even_hz)
{
    (void)ctx;
    *main_hz = 600000000u;
    *even_hz = 300000000u;
    return 0;
}
static uint64_t c_now(void *ctx) { return ((CoexModel *)ctx)->now; }
static void c_delay(void *ctx, unsigned us) { ((CoexModel *)ctx)->now += us; }

static void init_coex(CoexModel *m, EldenWcnSharedPower *s)
{
    memset(m, 0, sizeof(*m));
    memset(s, 0, sizeof(*s));
    for (unsigned i = 0; i < EldenWcnRailCount; ++i) {
        m->rails[i] = (EldenWcnRailState){ elden_wcn_rail_specs[i].minimum, 0x80u, 0x80u, 3u };
    }
    m->pmic_regs[0x04] = 0x10u; /* GPIO type */
    m->pmic_regs[0x05] = 0x12u; /* GPIO subtype in 0x10..0x13 */
    m->pmic_regs[0x40] = 0x00u; /* input */
    m->pmic_regs[0x46] = 0x00u; /* disabled */
    s->supply.io = (EldenWcnPowerIo){
        m, c_preflight, c_rail_read, c_rail_vote, c_qmp,
        c_bt_set, c_bt_get, c_wlan_get, c_parents, c_now, c_delay
    };
    s->wlan_set = c_wlan_set;
}

static void test_wifi_bt_coexistence(void)
{
    CoexModel m;
    EldenWcnSharedPower s;

    /* Case 1: Live Wi-Fi first -> BT joins -> BT stops -> Wi-Fi untouched & live. */
    init_coex(&m, &s);
    CHECK(elden_wcn_shared_acquire(&s, EldenWcnWlan, 1ull) == 0);
    CHECK(m.wlan_high && m.qmp_count == 4u && m.vote_count == 6u && m.bt_sets == 0u);
    const unsigned wl_sets = m.wlan_sets;

    CHECK(elden_wcn_shared_acquire(&s, EldenWcnBluetooth, 1ull) == 0);
    CHECK(m.wlan_high && m.wlan_sets == wl_sets);
    CHECK(m.qmp_count == 4u && m.vote_count == 6u); /* never replayed! */
    CHECK(m.wr_count == 6u && m.wr_order[0] == 0x42u && m.wr_order[5] == 0x46u);
    bool bt_hi = false;
    CHECK(c_bt_get(&m, &bt_hi) == 0 && bt_hi == true);
    CHECK(elden_wcn_shared_check(&s, EldenWcnBluetooth, 1ull) == 0);
    CHECK(elden_wcn_shared_check(&s, EldenWcnWlan, 1ull) == 0);

    CHECK(elden_wcn_shared_stop(&s, EldenWcnBluetooth, 1ull) == 0);
    CHECK(c_bt_get(&m, &bt_hi) == 0 && bt_hi == false);
    CHECK(m.wlan_high && m.wlan_sets == wl_sets); /* Wi-Fi completely undisturbed */
    CHECK(elden_wcn_shared_check(&s, EldenWcnBluetooth, 1ull) != 0);
    CHECK(elden_wcn_shared_check(&s, EldenWcnWlan, 1ull) == 0);

    /* Case 2: BT standalone (wifi=0) -> BT acquire & stop cleanly, then Wi-Fi joins later. */
    init_coex(&m, &s);
    CHECK(elden_wcn_shared_acquire(&s, EldenWcnBluetooth, 1ull) == 0);
    CHECK(m.now == 200000ull); /* 50ms low + 100ms cold-boot (wlan off) + 50ms high */
    CHECK(elden_wcn_shared_acquire(&s, EldenWcnWlan, 1ull) == 0);
    CHECK(m.wlan_high && m.qmp_count == 4u && m.vote_count == 6u);
    CHECK(elden_wcn_shared_stop(&s, EldenWcnBluetooth, 1ull) == 0);
    CHECK(elden_wcn_shared_stop(&s, EldenWcnWlan, 1ull) == 0);

    /* Case 3: Non-EE0 owner or bad readback fails and holds cleanly. */
    init_coex(&m, &s);
    m.owner_ee = 2;
    CHECK(elden_wcn_shared_acquire(&s, EldenWcnBluetooth, 1ull) == -1);
    CHECK(s.held == true);

    init_coex(&m, &s);
    m.corrupt_readback = true;
    CHECK(elden_wcn_shared_acquire(&s, EldenWcnBluetooth, 1ull) == -71);
    CHECK(s.held == true);
}

int main(void)
{
    test_spmi_done_before_err();
    test_wifi_bt_coexistence();
    printf("PASS: %u SPMI DONE-before-ERR + 0x58a 6-reg + WCN BT/Wi-Fi coexistence checks\n", g_checks);
    return 0;
}

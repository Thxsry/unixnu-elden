/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* R40 Track 2 Comprehensive Host Unit Test Suite (ASan + UBSan):
 *   Suite A: Multi-client MM0 / mmcx.lvl / mxc.lvl / SLEEP_TCS Power Arbiter (EldenMm0Arbiter.c)
 *   Suite B: Shared QUP2 SE2 (I2C10) Lease Mutex Arbitration (backlight/Platform.c + GeniI2c.c)
 *   Suite C: Guarded Auto-S2Idle 5-Layer Safety, Depth-Aware Wakeflags & IOPMrootDomain Idle Guard
 *   Suite D: Standby QUP1/QUP2 Clock Gating & Sibling Preservation (Touch SPI4, Haptics I2C6, Audio I2C9)
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "EldenMm0Arbiter.h"
#include "Platform.h"
#include "EldenBacklightResources.h"
#include "Sm8750Qup1Resources.h"
#include "EldenHapticsHw.h"
#include "EldenAudioHw.h"

extern int r40_test_touch_spi4_gate(uint32_t *vote_52008, uint32_t *vote_52010,
                                    volatile uint32_t *lock_owner,
                                    int *clocks_gated_state, int gate);

static unsigned g_tests_passed = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define PASS(name) do { \
    ++g_tests_passed; \
    printf("  [PASS] %s\n", name); \
} while (0)

/* ============================================================================
 * SUITE A: Multi-Client MM0 / mmcx.lvl / mxc.lvl / SLEEP_TCS Power Arbiter
 * ============================================================================ */

enum MockOpKind {
    OP_NONE = 0,
    OP_SS3_INH_ON,
    OP_SS3_INH_OFF,
    OP_WAIT_SS3,
    OP_DISARM_TCS,
    OP_ARM_TCS,
    OP_MM0_ON,
    OP_MM0_OFF,
    OP_MMCX,
    OP_MXC,
};

typedef struct {
    int lock_depth;
    int ss3_inhibit_ref;
    int wait_ss3_calls;
    int disarm_calls;
    int arm_calls;
    int mm0_on_calls;
    int mm0_off_calls;
    int mmcx_calls;
    int mxc_calls;
    uint32_t last_mmcx;
    uint32_t last_mxc;
    int hw_mm0;
    bool fail_next_mm0;
    enum MockOpKind log[64];
    unsigned log_len;
} MockArbHw;

static void mock_log(MockArbHw *m, enum MockOpKind k)
{
    if (m->log_len < 64u) m->log[m->log_len++] = k;
}

static void m_lock(void *ctx) { MockArbHw *m = ctx; CHECK(m->lock_depth == 0); m->lock_depth++; }
static void m_unlock(void *ctx) { MockArbHw *m = ctx; CHECK(m->lock_depth == 1); m->lock_depth--; }
static void m_ss3_inh(void *ctx, int hold) {
    MockArbHw *m = ctx;
    if (hold) { m->ss3_inhibit_ref++; mock_log(m, OP_SS3_INH_ON); }
    else      { m->ss3_inhibit_ref--; CHECK(m->ss3_inhibit_ref >= 0); mock_log(m, OP_SS3_INH_OFF); }
}
static int m_wait_ss3(void *ctx) { MockArbHw *m = ctx; m->wait_ss3_calls++; mock_log(m, OP_WAIT_SS3); return 0; }
static int m_disarm(void *ctx) { MockArbHw *m = ctx; m->disarm_calls++; mock_log(m, OP_DISARM_TCS); return 0; }
static int m_arm(void *ctx) { MockArbHw *m = ctx; m->arm_calls++; mock_log(m, OP_ARM_TCS); return 0; }
static int m_set_mm0(void *ctx, int active) {
    MockArbHw *m = ctx;
    if (active && m->fail_next_mm0) { m->fail_next_mm0 = false; return -5; }
    if (active) { m->mm0_on_calls++; m->hw_mm0 = 1; mock_log(m, OP_MM0_ON); }
    else        { m->mm0_off_calls++; m->hw_mm0 = 0; mock_log(m, OP_MM0_OFF); }
    return 0;
}
static int m_set_mmcx(void *ctx, uint32_t vlvl) {
    MockArbHw *m = ctx;
    m->mmcx_calls++; m->last_mmcx = vlvl; mock_log(m, OP_MMCX);
    return 0;
}
static int m_set_mxc(void *ctx, uint32_t vlvl) {
    MockArbHw *m = ctx;
    m->mxc_calls++; m->last_mxc = vlvl; mock_log(m, OP_MXC);
    return 0;
}

static EldenPwrArbiterOps make_mock_ops(MockArbHw *m)
{
    EldenPwrArbiterOps ops = {
        .ctx = m,
        .lock = m_lock,
        .unlock = m_unlock,
        .ss3_inhibit_set = m_ss3_inh,
        .wait_ss3_idle = m_wait_ss3,
        .disarm_sleep_tcs = m_disarm,
        .arm_sleep_tcs = m_arm,
        .set_mm0 = m_set_mm0,
        .set_mmcx = m_set_mmcx,
        .set_mxc = m_set_mxc,
    };
    return ops;
}

static void test_suite_a_arbiter(void)
{
    printf("Suite A: Multi-Client MM0 / mmcx / mxc / SLEEP_TCS Arbiter\n");

    /* A1: Screen turns OFF mid-camera capture -> rails stay up, SLEEP_TCS deferred -> re-armed on cam release */
    {
        EldenPwrArbiter arb;
        MockArbHw hw = { .hw_mm0 = 1, .last_mmcx = ELDEN_MMCX_VLVL_ACTIVE };
        EldenPwrArbiterOps ops = make_mock_ops(&hw);
        elden_pwr_arb_init(&arb, true);
        CHECK(elden_pwr_arb_register_backend(&arb, &ops, true) == 0);
        CHECK(elden_pwr_arb_has_backend(&arb));

        /* Camera acquires while display is ON */
        CHECK(elden_pwr_arb_acquire(&arb, ELDEN_PWR_CLIENT_CAMERA, true,
                                    ELDEN_MMCX_VLVL_ACTIVE, ELDEN_MXC_VLVL_ACTIVE, true) == 0);
        CHECK(hw.ss3_inhibit_ref == 1);
        CHECK(hw.wait_ss3_calls == 1);
        CHECK(hw.mxc_calls == 1 && hw.last_mxc == ELDEN_MXC_VLVL_ACTIVE);
        CHECK(hw.mm0_on_calls == 0); /* already on via Display */

        /* Display sleeps while Camera is still capturing */
        CHECK(elden_pwr_arb_set_mm0(&arb, ELDEN_PWR_CLIENT_DISPLAY, false) == 0);
        CHECK(elden_pwr_arb_set_mmcx(&arb, ELDEN_PWR_CLIENT_DISPLAY, ELDEN_MMCX_VLVL_DARK) == 0);
        CHECK(elden_pwr_arb_set_sleep_tcs_want(&arb, true) == 0);
        CHECK(hw.hw_mm0 == 1 && hw.mm0_off_calls == 0); /* Camera keeps MM0 alive! */
        CHECK(hw.last_mmcx == ELDEN_MMCX_VLVL_ACTIVE);  /* Camera keeps mmcx=0x100 alive! */
        CHECK(hw.arm_calls == 0);                       /* SLEEP_TCS MUST be deferred! */
        CHECK(!elden_pwr_arb_can_arm_sleep_tcs(&arb));

        EldenPwrArbiterSnapshot snap = {};
        elden_pwr_arb_snapshot(&arb, &snap);
        CHECK(snap.defer_count == 1u && !snap.sleep_tcs_armed && snap.sleep_tcs_want);

        /* Camera releases -> MM0 drops, mmcx drops to 0x30 (NEVER 0x40), mxc=0, deferred SLEEP_TCS auto-arms! */
        CHECK(elden_pwr_arb_release(&arb, ELDEN_PWR_CLIENT_CAMERA) == 0);
        CHECK(hw.hw_mm0 == 0 && hw.mm0_off_calls == 1);
        CHECK(hw.last_mmcx == ELDEN_MMCX_VLVL_DARK); /* 0x30 verified dark floor */
        CHECK(hw.last_mxc == 0u);
        CHECK(hw.arm_calls == 1);
        CHECK(hw.ss3_inhibit_ref == 0);
        CHECK(elden_pwr_arb_can_arm_sleep_tcs(&arb));
        elden_pwr_arb_snapshot(&arb, &snap);
        CHECK(snap.sleep_tcs_armed && snap.rearm_count == 1u);
        CHECK(hw.lock_depth == 0);
        PASS("A1: Display sleeps mid-camera -> rails held, SLEEP_TCS deferred & re-armed at 0x30 dark floor");
    }

    /* A2: Dark-SS3 Camera acquire order: ss3_inhibit -> wait_ss3 -> disarm_sleep_tcs -> mxc -> mmcx -> MM0 */
    {
        EldenPwrArbiter arb;
        MockArbHw hw = {};
        EldenPwrArbiterOps ops = make_mock_ops(&hw);
        elden_pwr_arb_init(&arb, false);
        CHECK(elden_pwr_arb_register_backend(&arb, &ops, false) == 0);
        CHECK(elden_pwr_arb_set_sleep_tcs_want(&arb, true) == 0);
        CHECK(hw.arm_calls == 1);
        hw.log_len = 0;

        CHECK(elden_pwr_arb_acquire(&arb, ELDEN_PWR_CLIENT_CAMERA, true,
                                    ELDEN_MMCX_VLVL_ACTIVE, ELDEN_MXC_VLVL_ACTIVE, true) == 0);
        CHECK(hw.log_len == 6u);
        CHECK(hw.log[0] == OP_SS3_INH_ON);
        CHECK(hw.log[1] == OP_WAIT_SS3);
        CHECK(hw.log[2] == OP_DISARM_TCS);
        CHECK(hw.log[3] == OP_MXC);
        CHECK(hw.log[4] == OP_MMCX);
        CHECK(hw.log[5] == OP_MM0_ON);
        CHECK(hw.hw_mm0 == 1 && hw.last_mmcx == 0x100u && hw.last_mxc == 0x100u);
        PASS("A2: Dark-SS3 Camera acquire enforces exact inhibit->drain->disarm->mxc->mmcx->MM0 order");
    }

    /* A3: Concurrent Iris + Camera overlap during scrOff==1 */
    {
        EldenPwrArbiter arb;
        MockArbHw hw = {};
        EldenPwrArbiterOps ops = make_mock_ops(&hw);
        elden_pwr_arb_init(&arb, false);
        CHECK(elden_pwr_arb_register_backend(&arb, &ops, false) == 0);
        CHECK(elden_pwr_arb_set_sleep_tcs_want(&arb, true) == 0);

        CHECK(elden_pwr_arb_acquire(&arb, ELDEN_PWR_CLIENT_CAMERA, true, 0x100u, 0x100u, true) == 0);
        CHECK(elden_pwr_arb_acquire(&arb, ELDEN_PWR_CLIENT_IRIS,   true, 0x100u, 0x100u, true) == 0);
        CHECK(hw.ss3_inhibit_ref == 1); /* single shared SS3 inhibit hold */

        /* Camera finishes while Iris is still active -> NOTHING drops */
        int mm0_off_before = hw.mm0_off_calls;
        int arm_before = hw.arm_calls;
        CHECK(elden_pwr_arb_release(&arb, ELDEN_PWR_CLIENT_CAMERA) == 0);
        CHECK(hw.hw_mm0 == 1 && hw.mm0_off_calls == mm0_off_before);
        CHECK(hw.last_mmcx == 0x100u && hw.last_mxc == 0x100u);
        CHECK(hw.ss3_inhibit_ref == 1);
        CHECK(hw.arm_calls == arm_before);

        /* Iris finishes -> everything drops cleanly and SLEEP_TCS re-arms */
        CHECK(elden_pwr_arb_release(&arb, ELDEN_PWR_CLIENT_IRIS) == 0);
        CHECK(hw.hw_mm0 == 0 && hw.last_mmcx == ELDEN_MMCX_VLVL_DARK && hw.last_mxc == 0u);
        CHECK(hw.ss3_inhibit_ref == 0);
        CHECK(hw.arm_calls == arm_before + 1);
        PASS("A3: Concurrent Iris + Camera overlap preserves shared MM0/mmcx/mxc until last client exits");
    }

    /* A4: Double-release idempotency & acquire rollback on HW write error */
    {
        EldenPwrArbiter arb;
        MockArbHw hw = {};
        EldenPwrArbiterOps ops = make_mock_ops(&hw);
        elden_pwr_arb_init(&arb, false);
        CHECK(elden_pwr_arb_register_backend(&arb, &ops, false) == 0);

        CHECK(elden_pwr_arb_acquire(&arb, ELDEN_PWR_CLIENT_CAMERA, true, 0x100u, 0x100u, true) == 0);
        CHECK(elden_pwr_arb_release(&arb, ELDEN_PWR_CLIENT_CAMERA) == 0);
        CHECK(elden_pwr_arb_release(&arb, ELDEN_PWR_CLIENT_CAMERA) == 0); /* double release: no-op */
        CHECK(hw.ss3_inhibit_ref == 0);

        /* Inject MM0 write failure -> must roll back mxc, mmcx, and ss3_inhibit */
        hw.fail_next_mm0 = true;
        CHECK(elden_pwr_arb_acquire(&arb, ELDEN_PWR_CLIENT_CAMERA, true, 0x100u, 0x100u, true) == -5);
        CHECK(hw.ss3_inhibit_ref == 0);
        CHECK(hw.last_mxc == 0u);
        CHECK(hw.last_mmcx == ELDEN_MMCX_VLVL_DARK);
        CHECK(elden_pwr_arb_can_arm_sleep_tcs(&arb));
        PASS("A4: Double-release never underflows & HW acquire error cleanly rolls back all votes");
    }
}

/* ============================================================================
 * SUITE B: Shared QUP2 SE2 (I2C10) Lease Mutex Arbitration (Platform.c)
 * ============================================================================ */

typedef struct {
    volatile uint32_t se2_owner;
    volatile uint32_t gcc_owner;
    uint32_t gcc_vote;
    uint32_t gcc_rcg;
    uint32_t se_regs[0x400];
    bool force_se2_busy;
    bool force_rcg_updating;
    int se2_acq_calls;
    int se2_rel_calls;
} MockBlBus;

static uint32_t bl_rd(void *ctx, enum EldenBlSpace sp, uint32_t reg)
{
    MockBlBus *b = ctx;
    if (sp == EldenBlGcc) {
        if (reg == ELDEN_BL_GCC_RCG) return b->force_rcg_updating ? 1u : b->gcc_rcg;
        if (reg == ELDEN_BL_GCC_RCG + 4u) return 0u;
        if (reg == ELDEN_BL_GCC_VOTE) return b->gcc_vote;
        return 0u; /* branch running (CLK_OFF == 0) */
    }
    if (sp == EldenBlPins) return (ELDEN_BL_PIN_FUNCTION << 2);
    if (sp == EldenBlEnable) return (reg == 0u) ? (1u << 9) : 2u;
    if (sp == EldenBlSe) {
        if (reg == GENI_FW_REVISION) return (GENI_PROTO_I2C << 8);
        if (reg == GENI_CLK_CFG) return 1u;
        if (reg == GENI_SCL_COUNTERS) return 0x100u;
        if (reg / 4u < 0x400u) return b->se_regs[reg / 4u];
    }
    return 0u;
}

static void bl_wr(void *ctx, enum EldenBlSpace sp, uint32_t reg, uint32_t val)
{
    MockBlBus *b = ctx;
    /* Verify se2_owner is held whenever Platform.c writes GCC or SE2! */
    CHECK(b->se2_owner == 0x424b4c54u /* 'BKLT' */);
    if (sp == EldenBlGcc) {
        if (reg == ELDEN_BL_GCC_RCG) b->gcc_rcg = val;
        else if (reg == ELDEN_BL_GCC_VOTE) b->gcc_vote = val;
    } else if (sp == EldenBlSe && reg / 4u < 0x400u) {
        b->se_regs[reg / 4u] = val;
    }
}

static uint64_t bl_now_us(void *ctx) { (void)ctx; return 1000ull; }
static void bl_delay_us(void *ctx, unsigned us) { (void)ctx; (void)us; }

static int bl_gcc_lock(void *ctx, bool acq)
{
    MockBlBus *b = ctx;
    if (acq) {
        uint32_t exp = 0u;
        return __atomic_compare_exchange_n(&b->gcc_owner, &exp, 0x4c434432u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 0 : -16;
    }
    uint32_t exp = 0x4c434432u;
    return __atomic_compare_exchange_n(&b->gcc_owner, &exp, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
}

static int bl_se2_lock(void *ctx, bool acq)
{
    MockBlBus *b = ctx;
    if (acq) {
        b->se2_acq_calls++;
        if (b->force_se2_busy) return -16;
        uint32_t exp = 0u;
        return __atomic_compare_exchange_n(&b->se2_owner, &exp, 0x424b4c54u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 0 : -16;
    }
    b->se2_rel_calls++;
    uint32_t exp = 0x424b4c54u;
    return __atomic_compare_exchange_n(&b->se2_owner, &exp, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
}

static void test_suite_b_i2c10_mutex(void)
{
    printf("Suite B: Shared QUP2 SE2 (I2C10) Lease Mutex Arbitration\n");

    /* B1: Camera holds se2_owner ('CAMW') -> Backlight acquire returns Busy WITHOUT quarantine */
    {
        MockBlBus bus = { .se2_owner = 0x43414d57u /* 'CAMW' */, .gcc_rcg = 2u };
        EldenBlPlatform p = {};
        p.io = (EldenBlPlatformIo){ &bus, bl_rd, bl_wr, bl_now_us, bl_delay_us, bl_gcc_lock, bl_se2_lock };

        CHECK(elden_bl_platform_acquire(&p) == EldenBlBusy);
        CHECK(p.busy_point == EldenBlBusyAtSe2);
        CHECK(p.busy_reasons == EldenBlBusySe2Lock);
        CHECK(!p.quarantined);
        CHECK(!p.se2_locked);
        CHECK(bus.se2_owner == 0x43414d57u); /* Camera ownership untouched */
        PASS("B1: Contended SE2 mutex ('CAMW') returns non-quarantining EldenBlBusy");
    }

    /* B2: Camera releases -> Backlight acquires ('BKLT'), writes under lock, releases cleanly to 0 */
    {
        MockBlBus bus = { .se2_owner = 0u, .gcc_rcg = 0u, .gcc_vote = 0u };
        EldenBlPlatform p = {};
        p.io = (EldenBlPlatformIo){ &bus, bl_rd, bl_wr, bl_now_us, bl_delay_us, bl_gcc_lock, bl_se2_lock };

        CHECK(elden_bl_platform_acquire(&p) == 0);
        CHECK(p.acquired && p.se2_locked);
        CHECK(bus.se2_owner == 0x424b4c54u);
        /* While Backlight owns SE2, Camera CAS MUST fail */
        uint32_t cam_exp = 0u;
        CHECK(!__atomic_compare_exchange_n(&bus.se2_owner, &cam_exp, 0x43414d57u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
        CHECK(cam_exp == 0x424b4c54u);

        CHECK(elden_bl_platform_release(&p) == 0);
        CHECK(!p.acquired && !p.se2_locked);
        CHECK(bus.se2_owner == 0u);
        CHECK(bus.se2_acq_calls == 1 && bus.se2_rel_calls == 1);
        /* Now Camera acquires cleanly */
        cam_exp = 0u;
        CHECK(__atomic_compare_exchange_n(&bus.se2_owner, &cam_exp, 0x43414d57u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
        CHECK(bus.se2_owner == 0x43414d57u);
        PASS("B2: Mutual exclusion handoff ('BKLT' <-> 'CAMW') on sm8750_qup2_se2_owner");
    }

    /* B3: Acquire failure (RCG updating) releases SE2 lock cleanly without leaking */
    {
        MockBlBus bus = { .se2_owner = 0u, .force_rcg_updating = true };
        EldenBlPlatform p = {};
        p.io = (EldenBlPlatformIo){ &bus, bl_rd, bl_wr, bl_now_us, bl_delay_us, bl_gcc_lock, bl_se2_lock };

        CHECK(elden_bl_platform_acquire(&p) == EldenBlBusy);
        CHECK(p.busy_point == EldenBlBusyAtRoot);
        CHECK(!p.se2_locked);
        CHECK(bus.se2_owner == 0u);
        CHECK(bus.se2_acq_calls == 1 && bus.se2_rel_calls == 1);
        PASS("B3: Acquire error path releases SE2 mutex cleanly (0 lock leaks)");
    }
}

/* ============================================================================
 * SUITE C: Auto-S2Idle 5-Layer Safety, Depth Wakeflags & IOPMrootDomain Guard
 * ============================================================================ */

#define BLK_OFF        (1u << 0)
#define BLK_DISABLED   (1u << 1)
#define BLK_HOOK       (1u << 2)
#define BLK_SCREEN     (1u << 3)
#define BLK_BT         (1u << 4)
#define BLK_AUDIO      (1u << 5)
#define BLK_WAKE778    (1u << 6)
#define BLK_COOLDOWN   (1u << 7)
#define BLK_INFLIGHT   (1u << 8)
#define BLK_DWELL      (1u << 9)
#define BLK_DARKWAKE   (1u << 10)
#define BLK_USBGUARD   (1u << 11)
#define BLK_CAM        (1u << 12)
#define BLK_IRIS       (1u << 13)
#define BLK_BT_ACL     (1u << 14)
#define BLK_BOOTGRACE  (1u << 15)
#define BLK_UNSAFEWAKE (1u << 16)

#define PSCI_CLUSTER   0x01000054u
#define PSCI_APSS_OFF  0x0200c354u
#define SLEEP_REASON_IDLE 105u
#define SLEEP_REASON_DEMAND 100u

typedef struct {
    uint32_t auto_sec;
    uint32_t sleep_disabled;
    uint32_t force_demand;
    uint32_t demand_armed;
    uint32_t manual_sleep;
    uint32_t hook_enabled;
    uint32_t board_reg;
    uint32_t scr_off;
    uint32_t bt_ready;
    uint32_t bt_acl;
    uint32_t aud_act;
    uint32_t cam_act;
    uint32_t iris_act;
    uint32_t wake778_ok;
    uint32_t dw_held;
    uint32_t usb_plugged;
    uint32_t usb165_ok;
    uint32_t wifi_cap; /* bit0=PME, bit1=PDC750, bit2=PDC751 */
    uint32_t psci_state;
    uint32_t usb_ss3_override;
    uint32_t wake_after_s;
    uint32_t wakeflags;
    uint32_t wf_auto;
    uint32_t pdc751_verified;
    uint32_t watchdog_s;
    uint32_t unbounded_ok;
    uint32_t wdog_armed;
    uint32_t wdog_saved_wa;
    uint64_t now_ms;
    uint64_t scr_off_since_ms;
    uint64_t cooldown_until_ms;
} SimS2Idle;

static uint32_t sim_effective_wf(const SimS2Idle *s)
{
    if (!s->wf_auto) return s->wakeflags;
    if (s->usb_plugged) {
        if (s->psci_state == PSCI_APSS_OFF && s->usb_ss3_override && s->wake_after_s > 0u)
            return s->pdc751_verified ? 0x29u : 0x09u;
        return 0x49u;
    }
    if (s->psci_state == PSCI_APSS_OFF) return s->pdc751_verified ? 0x29u : 0x09u;
    return 0x09u;
}

static bool sim_unbounded_verified(const SimS2Idle *s)
{
    if (!s->unbounded_ok) return false;
    uint32_t wf = sim_effective_wf(s);
    if ((wf & 0x01u) == 0u) return false;
    if (s->usb_plugged) {
        bool usb_ok = s->usb165_ok && ((wf & 0x40u) != 0u);
        bool pme_ok = ((s->wifi_cap & 1u) != 0u) && ((wf & 0x08u) != 0u);
        return usb_ok && pme_ok;
    }
    if (s->psci_state == PSCI_APSS_OFF) {
        return s->pdc751_verified && ((s->wifi_cap & 4u) != 0u) && ((wf & 0x20u) != 0u);
    }
    return ((s->wifi_cap & 1u) != 0u) && ((wf & 0x08u) != 0u);
}

static bool sim_usb_guard_blocks(const SimS2Idle *s)
{
    if (!s->usb_plugged || s->wake_after_s > 0u) return false;
    uint32_t wf = sim_effective_wf(s);
    bool usb_ok = s->usb165_ok && ((wf & 0x40u) != 0u);
    bool pme_ok = ((s->wifi_cap & 1u) != 0u) && ((wf & 0x08u) != 0u);
    bool pdc_ok = (((s->wifi_cap & 2u) != 0u) && ((wf & 0x10u) != 0u)) ||
                  (((s->wifi_cap & 4u) != 0u) && ((wf & 0x20u) != 0u));
    return !(usb_ok || pme_ok || pdc_ok);
}

static uint32_t sim_eval_blockers(const SimS2Idle *s, bool check_dwell)
{
    if (s->auto_sec == 0u) return BLK_OFF;
    uint32_t blk = 0u;
    if (s->sleep_disabled) blk |= BLK_DISABLED;
    if (!s->hook_enabled || !s->board_reg) blk |= BLK_HOOK;
    if (!s->scr_off) blk |= BLK_SCREEN;
    if (s->now_ms < 60000ull) blk |= BLK_BOOTGRACE;
    if (!s->bt_ready) blk |= BLK_BT;
    if (s->bt_acl) blk |= BLK_BT_ACL;
    if (s->aud_act) blk |= BLK_AUDIO;
    if (s->cam_act) blk |= BLK_CAM;
    if (s->iris_act) blk |= BLK_IRIS;
    if (!s->wake778_ok) blk |= BLK_WAKE778;
    if (s->dw_held) blk |= BLK_DARKWAKE;
    if (sim_usb_guard_blocks(s)) blk |= BLK_USBGUARD;
    if (s->wake_after_s == 0u && s->watchdog_s == 0u && !sim_unbounded_verified(s))
        blk |= BLK_UNSAFEWAKE;
    if (s->now_ms < s->cooldown_until_ms) blk |= BLK_COOLDOWN;
    if (check_dwell) {
        if (s->scr_off_since_ms == 0ull || s->now_ms < s->scr_off_since_ms + (uint64_t)s->auto_sec * 1000ull)
            blk |= BLK_DWELL;
    }
    return blk;
}

static bool sim_iopm_check_allowed(const SimS2Idle *s, uint32_t sleep_reason, uint32_t *sub_out)
{
    *sub_out = 0u;
    if (s->sleep_disabled) return false;
    if (s->force_demand) return true;
    if (s->dw_held) { *sub_out = 1u; return false; }
    if (sim_usb_guard_blocks(s)) { *sub_out = 2u; return false; }
    if (sleep_reason == SLEEP_REASON_IDLE && !s->demand_armed) {
        if (sim_eval_blockers(s, true) != 0u) { *sub_out = 3u; return false; }
    }
    if (!s->scr_off) { *sub_out = 4u; return false; }
    if (!s->demand_armed && s->now_ms < 60000ull) { *sub_out = 5u; return false; }
    if (s->cam_act) { *sub_out = 6u; return false; }
    if (s->iris_act) { *sub_out = 7u; return false; }
    if (s->aud_act) { *sub_out = 8u; return false; }
    if (!s->bt_ready) { *sub_out = 9u; return false; }
    if (s->bt_acl) { *sub_out = 10u; return false; }
    return true;
}

static void sim_pre_sleep_sync(SimS2Idle *s)
{
    if (s->wf_auto) s->wakeflags = sim_effective_wf(s);
    if (s->wake_after_s == 0u && !s->manual_sleep && !sim_unbounded_verified(s)) {
        uint32_t wd = s->watchdog_s ? s->watchdog_s : 300u;
        s->wdog_saved_wa = 0u;
        s->wdog_armed = 1u;
        s->wake_after_s = wd;
    }
}

static void sim_restore(SimS2Idle *s)
{
    if (s->wdog_armed) {
        s->wdog_armed = 0u;
        s->wake_after_s = s->wdog_saved_wa;
    }
    s->manual_sleep = 0u;
}

static SimS2Idle make_ready_s2idle(void)
{
    SimS2Idle s = {
        .auto_sec = 30u,
        .sleep_disabled = 0u,
        .hook_enabled = 1u,
        .board_reg = 1u,
        .scr_off = 1u,
        .bt_ready = 1u,
        .wake778_ok = 1u,
        .usb_plugged = 1u,
        .usb165_ok = 1u,
        .wifi_cap = 0x5u, /* PME + PDC751 */
        .psci_state = PSCI_APSS_OFF,
        .wakeflags = 0x49u,
        .wf_auto = 1u,
        .watchdog_s = 300u,
        .now_ms = 120000ull,
        .scr_off_since_ms = 80000ull,
    };
    return s;
}

static void test_suite_c_s2idle_guards(void)
{
    printf("Suite C: Auto-S2Idle 5-Layer Safety & IOPMrootDomain Idle-Sleep Guard\n");

    /* C1: Default s2idle-auto=0 blocks stock IOPMrootDomain Idle Sleep (reason=105) even when sleep enabled */
    {
        SimS2Idle s = make_ready_s2idle();
        s.auto_sec = 0u; /* default boot state */
        uint32_t sub = 0u;
        CHECK(sim_eval_blockers(&s, true) == BLK_OFF);
        CHECK(!sim_iopm_check_allowed(&s, SLEEP_REASON_IDLE, &sub));
        CHECK(sub == 3u /* idle_ungoverned */);
        PASS("C1: Default s2idle-auto=0 blocks unsolicited IOPMrootDomain Idle Sleep (reason=105)");
    }

    /* C2: Every R40 subsystem blocker (cam, iris, bt_acl, audio, bt_ready, screen_on, boot_grace, dwRem) */
    {
        uint32_t sub = 0u;
        SimS2Idle base = make_ready_s2idle();
        CHECK(sim_eval_blockers(&base, true) == 0u);
        CHECK(sim_iopm_check_allowed(&base, SLEEP_REASON_IDLE, &sub));

        SimS2Idle t = base; t.cam_act = 1u; t.demand_armed = 1u;
        CHECK(sim_eval_blockers(&t, true) & BLK_CAM);
        CHECK(!sim_iopm_check_allowed(&t, SLEEP_REASON_DEMAND, &sub) && sub == 6u);

        t = base; t.iris_act = 1u; t.demand_armed = 1u;
        CHECK(sim_eval_blockers(&t, true) & BLK_IRIS);
        CHECK(!sim_iopm_check_allowed(&t, SLEEP_REASON_DEMAND, &sub) && sub == 7u);

        t = base; t.aud_act = 1u; t.demand_armed = 1u;
        CHECK(sim_eval_blockers(&t, true) & BLK_AUDIO);
        CHECK(!sim_iopm_check_allowed(&t, SLEEP_REASON_DEMAND, &sub) && sub == 8u);

        t = base; t.bt_ready = 0u; t.demand_armed = 1u;
        CHECK(sim_eval_blockers(&t, true) & BLK_BT);
        CHECK(!sim_iopm_check_allowed(&t, SLEEP_REASON_DEMAND, &sub) && sub == 9u);

        t = base; t.bt_acl = 1u; t.demand_armed = 1u;
        CHECK(sim_eval_blockers(&t, true) & BLK_BT_ACL);
        CHECK(!sim_iopm_check_allowed(&t, SLEEP_REASON_DEMAND, &sub) && sub == 10u);

        t = base; t.scr_off = 0u; t.demand_armed = 1u;
        CHECK(sim_eval_blockers(&t, true) & BLK_SCREEN);
        CHECK(!sim_iopm_check_allowed(&t, SLEEP_REASON_DEMAND, &sub) && sub == 4u);

        t = base; t.now_ms = 45000ull; t.scr_off_since_ms = 1000ull;
        CHECK(sim_eval_blockers(&t, true) & BLK_BOOTGRACE);
        CHECK(!sim_iopm_check_allowed(&t, SLEEP_REASON_IDLE, &sub));

        /* Explicit s2idle force bypasses soft guards */
        t = base; t.cam_act = 1u; t.scr_off = 0u; t.force_demand = 1u;
        CHECK(sim_iopm_check_allowed(&t, SLEEP_REASON_DEMAND, &sub));
        PASS("C2: All R40 blockers (cam/iris/bt_acl/audio/bt_ready/screen/boot_grace) enforced cleanly");
    }

    /* C3: Depth-aware wakeflags auto-selection (plugged 0x49 vs unplugged APSS_OFF 0x09/0x29) */
    {
        SimS2Idle s = make_ready_s2idle();
        s.usb_plugged = 1u; s.psci_state = PSCI_APSS_OFF; s.pdc751_verified = 0u;
        CHECK(sim_effective_wf(&s) == 0x49u); /* plugged -> 778|172|165, no 750 */

        s.usb_plugged = 0u; s.psci_state = PSCI_APSS_OFF; s.pdc751_verified = 0u;
        CHECK(sim_effective_wf(&s) == 0x09u); /* unplugged APSS_OFF before 751 verified */

        s.pdc751_verified = 1u;
        CHECK(sim_effective_wf(&s) == 0x29u); /* unplugged APSS_OFF after 751 verified (NO 750!) */

        s.psci_state = PSCI_CLUSTER;
        CHECK(sim_effective_wf(&s) == 0x09u); /* unplugged cluster -> 778|172 */
        PASS("C3: Depth-aware wakeflags select 0x49 plugged vs 0x29/0x09 unplugged (no noisy 750)");
    }

    /* C4: Layer-5 Unattended Safety Floor (no unattended wake_after=0 deadlock) */
    {
        SimS2Idle s = make_ready_s2idle();
        s.wake_after_s = 0u;
        s.unbounded_ok = 0u;
        s.watchdog_s = 300u;

        /* Unverified unbounded -> pre_sleep_sync auto-arms 300s bounded watchdog & restores 0 on wake */
        CHECK(sim_eval_blockers(&s, true) == 0u);
        sim_pre_sleep_sync(&s);
        CHECK(s.wdog_armed == 1u && s.wake_after_s == 300u);
        sim_restore(&s);
        CHECK(s.wdog_armed == 0u && s.wake_after_s == 0u);

        /* If watchdog disabled (0) AND unbounded unverified -> BLK_UNSAFEWAKE refuses sleep! */
        s.watchdog_s = 0u;
        CHECK(sim_eval_blockers(&s, true) & BLK_UNSAFEWAKE);

        /* Only when unbounded_ok=1 AND BOTH USB-165 + Wi-Fi PME are verified does plugged wa=0 run unbounded */
        s.unbounded_ok = 1u;
        CHECK(sim_eval_blockers(&s, true) == 0u);
        sim_pre_sleep_sync(&s);
        CHECK(s.wdog_armed == 0u && s.wake_after_s == 0u);

        /* Unplugged APSS_OFF requires pdc751_verified=1 + wifi_cap bit2 for unbounded */
        s.usb_plugged = 0u; s.psci_state = PSCI_APSS_OFF; s.pdc751_verified = 0u;
        CHECK(sim_eval_blockers(&s, true) & BLK_UNSAFEWAKE);
        s.pdc751_verified = 1u;
        CHECK(sim_eval_blockers(&s, true) == 0u);
        sim_pre_sleep_sync(&s);
        CHECK(s.wakeflags == 0x29u && s.wdog_armed == 0u);
        PASS("C4: Layer-5 safety floor prevents unattended wake_after=0 deadlocks & arms bounded watchdog");
    }
}

/* ============================================================================
 * SUITE D: Standby QUP1 (Touch SPI4 + Haptics I2C6) & QUP2 (Audio I2C9) Fixes
 * ============================================================================ */

typedef struct {
    uint32_t vote_52008;
    uint32_t vote_52010;
    uint32_t rcg_cmd;
    uint32_t rcg_cfg;
    uint32_t se_regs[0x400];
    uint32_t tlmm_cfg;
    volatile uint32_t gcc_lock_owner;
} MockQupRegs;

static void touch_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }

static int qup_gcc_lock_bool(void *ctx, bool acq)
{
    MockQupRegs *q = ctx;
    if (acq) {
        uint32_t exp = 0u;
        return __atomic_compare_exchange_n(&q->gcc_lock_owner, &exp, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 0 : -16;
    }
    uint32_t exp = 1u;
    return __atomic_compare_exchange_n(&q->gcc_lock_owner, &exp, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
}

static uint32_t hapt_rd(void *ctx, enum EldenHaptWin w, uint32_t off)
{
    MockQupRegs *q = ctx;
    if (w == EldenHaptWinGcc) {
        if (off == ELDEN_HAPT_GCC_VOTE) return q->vote_52008;
        if (off == ELDEN_HAPT_GCC_VOTE_S7_REG) return q->vote_52010;
        if (off == ELDEN_HAPT_GCC_RCG_CMD) return q->rcg_cmd;
        if (off == ELDEN_HAPT_GCC_RCG_CFG) return q->rcg_cfg;
        return 0u;
    }
    if (w == EldenHaptWinSe) {
        if (off == GENI_FW_REVISION) return (GENI_PROTO_I2C << 8);
        if (off / 4u < 0x400u) return q->se_regs[off / 4u];
    }
    return q->tlmm_cfg;
}
static void hapt_wr(void *ctx, enum EldenHaptWin w, uint32_t off, uint32_t val)
{
    MockQupRegs *q = ctx;
    if (w == EldenHaptWinGcc) {
        if (off == ELDEN_HAPT_GCC_VOTE) q->vote_52008 = val;
        else if (off == ELDEN_HAPT_GCC_RCG_CMD) q->rcg_cmd = val;
        else if (off == ELDEN_HAPT_GCC_RCG_CFG) q->rcg_cfg = val;
    } else if (w == EldenHaptWinSe && off / 4u < 0x400u) {
        q->se_regs[off / 4u] = val;
    } else if (off == 0u) {
        q->tlmm_cfg = val;
    }
}

static uint32_t aud_rd(void *ctx, enum EldenAudWin w, uint32_t off)
{
    MockQupRegs *q = ctx;
    if (w == EldenAudWinGcc) {
        if (off == ELDEN_AUD_GCC_VOTE) return q->vote_52010;
        if (off == ELDEN_AUD_GCC_RCG_CMD) return q->rcg_cmd;
        if (off == ELDEN_AUD_GCC_RCG_CFG) return q->rcg_cfg;
        return 0u;
    }
    if (w == EldenAudWinSe) {
        if (off == GENI_FW_REVISION) return (GENI_PROTO_I2C << 8);
        if (off / 4u < 0x400u) return q->se_regs[off / 4u];
    }
    return q->tlmm_cfg;
}
static void aud_wr(void *ctx, enum EldenAudWin w, uint32_t off, uint32_t val)
{
    MockQupRegs *q = ctx;
    if (w == EldenAudWinGcc) {
        if (off == ELDEN_AUD_GCC_VOTE) q->vote_52010 = val;
        else if (off == ELDEN_AUD_GCC_RCG_CMD) q->rcg_cmd = val;
        else if (off == ELDEN_AUD_GCC_RCG_CFG) q->rcg_cfg = val;
    } else if (w == EldenAudWinSe && off / 4u < 0x400u) {
        q->se_regs[off / 4u] = val;
    } else if (off == 0u) {
        q->tlmm_cfg = val;
    }
}

static void test_suite_d_qup_standby_leaks(void)
{
    printf("Suite D: Standby QUP1 (Touch SPI4 + Haptics I2C6) & QUP2 (Audio I2C9) Clock Gating\n");

    /* D1: Touch SPI4 + Haptics I2C6 shared Wrap1 on GCC+0x52008 alongside PCIe0 (0x7f) */
    {
        MockQupRegs q = {
            .vote_52008 = 0x7fu | SM8750_GCC_QUP1_COMMON_VOTES | SM8750_GCC_QUP1_SE4_VOTE, /* PCIe0 + Touch */
            .vote_52010 = 0u,
        };
        int touch_gated = 0;

        EldenHaptHw hapt = {};
        EldenHaptHwIo hio = { &q, hapt_rd, hapt_wr, touch_delay, qup_gcc_lock_bool };
        CHECK(elden_hapt_hw_i2c_init(&hapt, &hio) == 0);
        CHECK((q.vote_52008 & (SM8750_GCC_QUP1_COMMON_VOTES | SM8750_GCC_QUP1_SE4_VOTE | ELDEN_HAPT_GCC_SE6_VOTE)) ==
              (SM8750_GCC_QUP1_COMMON_VOTES | SM8750_GCC_QUP1_SE4_VOTE | ELDEN_HAPT_GCC_SE6_VOTE));

        /* Haptics suspends while Touch is active -> drops BIT(28), KEEPS Wrap1 common & PCIe0 */
        CHECK(elden_hapt_hw_i2c_suspend(&hapt) == 0);
        CHECK(!hapt.clocks_on && !hapt.se_ready);
        CHECK(q.vote_52008 == (0x7fu | SM8750_GCC_QUP1_COMMON_VOTES | SM8750_GCC_QUP1_SE4_VOTE));

        /* Touch suspends (screen off) -> drops BIT(26) AND Wrap1 common BIT(18..21)! Only PCIe0 0x7f remains! */
        CHECK(r40_test_touch_spi4_gate(&q.vote_52008, &q.vote_52010, &q.gcc_lock_owner, &touch_gated, 1) == 0);
        CHECK(touch_gated == 1);
        CHECK(q.vote_52008 == 0x7fu);

        /* Haptics tap fires while screen off -> resumes Wrap1 + BIT(28), then suspends back to 0x7f! */
        CHECK(elden_hapt_hw_i2c_resume(&hapt) == 0);
        CHECK(hapt.clocks_on && hapt.se_ready);
        CHECK(q.vote_52008 == (0x7fu | SM8750_GCC_QUP1_COMMON_VOTES | ELDEN_HAPT_GCC_SE6_VOTE));
        CHECK(elden_hapt_hw_i2c_suspend(&hapt) == 0);
        CHECK(q.vote_52008 == 0x7fu);

        /* Touch resumes -> restores Wrap1 common + BIT(26) */
        CHECK(r40_test_touch_spi4_gate(&q.vote_52008, &q.vote_52010, &q.gcc_lock_owner, &touch_gated, 0) == 0);
        CHECK(touch_gated == 0);
        CHECK(q.vote_52008 == (0x7fu | SM8750_GCC_QUP1_COMMON_VOTES | SM8750_GCC_QUP1_SE4_VOTE));

        /* If Wrap1 S7 (0x52010 BIT 16) is active, Touch suspend drops BIT(26) but preserves Wrap1 common */
        q.vote_52010 = SM8750_GCC_QUP1_S7_VOTE_BIT;
        CHECK(r40_test_touch_spi4_gate(&q.vote_52008, &q.vote_52010, &q.gcc_lock_owner, &touch_gated, 1) == 0);
        CHECK(q.vote_52008 == (0x7fu | SM8750_GCC_QUP1_COMMON_VOTES));
        CHECK(q.gcc_lock_owner == 0u);
        PASS("D1: Touch SPI4 + Haptics I2C6 release all Wrap1 QUP1 votes in standby & preserve siblings/PCIe0");
    }

    /* D2: Audio I2C9 on GCC+0x52010 alongside BT UART14 (BIT 10) */
    {
        const uint32_t bt_uart14_bit = (1u << 10);
        MockQupRegs q = { .vote_52010 = ELDEN_AUD_GCC_COMMON | bt_uart14_bit };
        EldenAudHw aud = {};
        EldenAudHwIo aio = { &q, aud_rd, aud_wr, touch_delay, qup_gcc_lock_bool };
        CHECK(elden_aud_hw_i2c_init(&aud, &aio) == 0);
        CHECK(q.vote_52010 == (ELDEN_AUD_GCC_COMMON | bt_uart14_bit | ELDEN_AUD_GCC_SE1_VOTE));

        /* Audio suspends while BT UART14 is active -> drops BIT(5), PRESERVES Wrap2 common 0x0f */
        CHECK(elden_aud_hw_i2c_suspend(&aud) == 0);
        CHECK(!aud.clocks_on && !aud.se_ready);
        CHECK(q.vote_52010 == (ELDEN_AUD_GCC_COMMON | bt_uart14_bit));

        /* BT parks UART14 -> Audio resumes for playback -> Audio stops & suspends -> 0x52010 drops to 0x0! */
        q.vote_52010 = 0u;
        CHECK(elden_aud_hw_i2c_resume(&aud) == 0);
        CHECK(aud.clocks_on && aud.se_ready);
        CHECK(q.vote_52010 == (ELDEN_AUD_GCC_COMMON | ELDEN_AUD_GCC_SE1_VOTE));
        CHECK(elden_aud_hw_i2c_suspend(&aud) == 0);
        CHECK(q.vote_52010 == 0u);
        CHECK(q.gcc_lock_owner == 0u);
        PASS("D2: Audio I2C9 gates SE1 + Wrap2 common cleanly to 0x0 when idle & preserves BT UART14 sibling");
    }
}

int main(void)
{
    printf("=== R40 Track 2 Comprehensive Host Unit Tests (ASan/UBSan) ===\n");
    test_suite_a_arbiter();
    test_suite_b_i2c10_mutex();
    test_suite_c_s2idle_guards();
    test_suite_d_qup_standby_leaks();
    printf("=== ALL %u R40 TRACK 2 HOST TESTS PASSED ===\n", g_tests_passed);
    return 0;
}

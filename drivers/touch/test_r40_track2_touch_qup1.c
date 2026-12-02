/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Isolated TU for Touch SPI4 QUP1 Wrap1 clock gating tests (avoids GeniSpi.h vs GeniI2c.h macro overlap). */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#include "EldenNovatekSpi4.h"
#include "Sm8750Qup1Resources.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

typedef struct {
    uint32_t *vote_52008;
    uint32_t *vote_52010;
    volatile uint32_t *gcc_lock_owner;
} TouchMockCtx;

static uint32_t t_gcc_rd(void *ctx, uint32_t off)
{
    TouchMockCtx *c = ctx;
    if (off == SM8750_GCC_QUP1_VOTES) return *c->vote_52008;
    if (off == SM8750_GCC_QUP1_S7_VOTES) return *c->vote_52010;
    return 0u; /* all branches unhalted */
}
static void t_gcc_wr(void *ctx, uint32_t off, uint32_t val)
{
    TouchMockCtx *c = ctx;
    if (off == SM8750_GCC_QUP1_VOTES) *c->vote_52008 = val;
    else if (off == SM8750_GCC_QUP1_S7_VOTES) *c->vote_52010 = val;
}
static uint32_t t_se_rd(void *ctx, uint32_t off) { (void)ctx; (void)off; return 0u; }
static void t_se_wr(void *ctx, uint32_t off, uint32_t val) { (void)ctx; (void)off; (void)val; }
static void t_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }

static int t_gcc_lock(void *ctx, int acq)
{
    TouchMockCtx *c = ctx;
    if (acq) {
        uint32_t exp = 0u;
        return __atomic_compare_exchange_n(c->gcc_lock_owner, &exp, 0x544f5534u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 0 : -16;
    }
    uint32_t exp = 0x544f5534u;
    return __atomic_compare_exchange_n(c->gcc_lock_owner, &exp, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
}

int r40_test_touch_spi4_gate(uint32_t *vote_52008, uint32_t *vote_52010, volatile uint32_t *lock_owner,
                             int *clocks_gated_state, int gate)
{
    TouchMockCtx ctx = { vote_52008, vote_52010, lock_owner };
    struct elden_touch_spi4 bus = {};
    bus.gcc = (struct geni_io){ .ctx = &ctx, .rd = t_gcc_rd, .wr = t_gcc_wr, .delay_us = t_delay };
    bus.spi.se = (struct geni_io){ .ctx = &ctx, .rd = t_se_rd, .wr = t_se_wr, .delay_us = t_delay };
    bus.acquired = (1u << 2); /* AcquiredEngine */
    bus.clocks_gated = *clocks_gated_state;
    int rc = elden_touch_spi4_gate_clocks(&bus, gate, t_gcc_lock, &ctx);
    *clocks_gated_state = bus.clocks_gated;
    return rc;
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for the pure parts of the GSI transport: TRE encoding (values cross-checked against the hummer reference encoding) and
// the safe-failure paths of egsi_init (dead EE, bad geometry, owned GPII) against fake register memory.
#include "EldenNovatekGsi.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

static void delay(void *ctx, unsigned us) { (void)ctx; (void)us; }

int
main(void)
{
    struct egsi_spi_cfg cfg = {.word_len = 4, .cpol = 0, .cpha = 0, .clk_div = 2, .clk_src = 0, .cs = 0};
    uint32_t t[4];
    egsi_tre_config0(t, &cfg);
    assert(t[0] == (4u | (1u << 24) | (1u << 25)) && t[1] == 0 && t[2] == 2 && t[3] == 0x00220001u);
    cfg.cpol = 1; cfg.cpha = 1; cfg.clk_src = 3; cfg.clk_div = 0xfff;
    egsi_tre_config0(t, &cfg);
    assert(t[0] == (4u | (1u << 12) | (1u << 13) | (1u << 24) | (1u << 25)) && t[2] == (0xfffu | (3u << 16)));
    cfg.cs = 1;
    egsi_tre_go_duplex(t, &cfg);
    assert(t[0] == ((1u << 8) | 3u) && t[2] == 0 && t[3] == (0x00200000u | 1u | (1u << 11)));
    egsi_tre_dma(t, 0x1234abcd9000ull, 15361, 1);
    assert(t[0] == 0xabcd9000u && t[1] == 0x1234u && t[2] == 15361 && t[3] == (0x00100000u | (1u << 9)));
    egsi_tre_dma(t, 0x80000000ull, 0x1ffffffu, 0);
    assert(t[2] == 0xffffffu && t[3] == 0x00100000u);

    // Fake windows. GPII offsets are relative to regs - EGSI_EE_OFFSET, so the first byte of the window is offset 0x10000.
    uint32_t *regs = calloc(0x60000 / 4, 4), *se = calloc(0x4000 / 4, 4);
    uint8_t *ring = aligned_alloc(4096, 8192);
    assert(regs && se && ring);
    struct egsi_mem ev = {ring, 0x80000000ull, EGSI_EV_BYTES}, tx = {ring + 2048, 0x80000800ull, EGSI_TX_BYTES},
        rx = {ring + 4096, 0x80001000ull, EGSI_RX_BYTES};
    struct egsi g;
    uintptr_t r = (uintptr_t)regs, s = (uintptr_t)se;
    assert(egsi_init(&g, r, s, 0, &ev, &tx, &rx, 4, 0, 0, delay, 0) == EGSI_ERR_DEAD);          // EE status 0, no firmware
    assert(g.regs == r && g.gpii == 0 && !g.ready && egsi_shutdown(&g) == 0);                       // nothing allocated, nothing touched
    assert(se[0x258 / 4] == 0 && se[0x24 / 4] == 0);                                                // SE untouched when the engine is dead
    regs[(0x23000 + 0x4000 - 0x10000) / 4] = 1;                                                       // EE enabled
    regs[(0x23044 + 0x4000 - 0x10000) / 4] = 0x20070000;                                              // GSI firmware present
    for (unsigned n = 1; n <= 4; ++n)
        regs[(0x20000 + 0x4000 * n - 0x10000) / 4] = 1u << 20;                                        // every GPII ch0 already allocated
    assert(egsi_init(&g, r, s, 0, &ev, &tx, &rx, 4, 0, 0, delay, 0) == EGSI_ERR_NO_GPII);
    assert(!g.ev_alloc && !g.ch_alloc[0] && regs[(0x23008 + 0x4000 - 0x10000) / 4] == 0);           // no command was written
    struct egsi_mem bad = rx; bad.phys += 16;
    assert(egsi_init(&g, r, s, 0, &ev, &tx, &bad, 4, 0, 0, delay, 0) == EGSI_ERR_PARAM);            // ring not aligned to its length
    assert(egsi_init(&g, r, s, 0, &ev, &tx, &rx, 4, 5, 0, delay, 0) == EGSI_ERR_PARAM);             // GPII 5 does not exist
    assert(egsi_xfer(&g, &cfg, ring, 1, ring, 2, 4) == EGSI_ERR_NOT_READY);
    free(regs); free(se); free(ring);
    return 0;
}

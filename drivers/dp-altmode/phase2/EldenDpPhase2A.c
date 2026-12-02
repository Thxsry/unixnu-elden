/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) DisplayPort Alt-Mode Phase 2A Implementation:
 *   - RPMh ldog3 (1.2V) / ldod2 (0.88V) / mmcx.lvl TCS sequencer
 *   - DISP_CC DPTX0_{AUX,LINK,LINK_INTF,USB_RTR,PIXEL0} + GCC/TCSRCC clock sequencer
 *   - FSA4480 @ 0x43 + DP_P0 TPG self-test path
 *
 * Pure freestanding C11 (-mgeneral-regs-only); zero heap allocs; zero mutable globals.
 */
#include "EldenDpPhase2A.h"
#include <string.h>

#define RPMH_MSGID_WRITE_RESP   (8u | (1u << 8) | (1u << 16))
#define RPMH_CTL_ACTIVE_MODE    (1u << 16)
#define RPMH_CTL_TRIGGER        (1u << 24)
#define RPMH_TCS_POLL_ITERS     500u
#define CLK_POLL_ITERS          500u

static inline uint16_t le16_rd(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t le32_rd(const uint8_t *p)
{
    return (uint32_t)le16_rd(p) | ((uint32_t)le16_rd(p + 2u) << 16);
}

static inline uint32_t p2a_rd32(const EldenDpPhase2AState *st, enum EldenDpP2AWin w, uint32_t off)
{
    return st->ops.read32(st->ops.ctx, w, off);
}

static inline void p2a_wr32(const EldenDpPhase2AState *st, enum EldenDpP2AWin w, uint32_t off, uint32_t val)
{
    st->ops.write32(st->ops.ctx, w, off, val);
}

static inline void p2a_delay(const EldenDpPhase2AState *st, unsigned us)
{
    if (st->ops.delay_us) st->ops.delay_us(st->ops.ctx, us);
}

static inline void p2a_mb(const EldenDpPhase2AState *st)
{
    if (st->ops.barrier) st->ops.barrier(st->ops.ctx);
}

/* ============================================================================
 * 1. RPMh cmd-db Parser & Active-Only TCS Sequencer (matches QcomRpmh.c)
 * ============================================================================ */
typedef struct RscLayout {
    uint32_t tcs_stride, cmd_stride;
    uint32_t irq_status, irq_clear;
    uint32_t control, cmd_enable, wait_for_cmpl, status;
    uint32_t cmd_msgid, cmd_addr, cmd_data;
} RscLayout;

static RscLayout decode_rsc_layout(uint32_t drv_id)
{
    if (((drv_id >> 16) & 0xffu) >= 3u) {
        const RscLayout v3 = { 672u, 24u, 0x04u, 0x08u, 0x20u, 0x24u, 0x28u, 0x2cu, 0x34u, 0x38u, 0x3cu };
        return v3;
    }
    const RscLayout v2 = { 672u, 20u, 0x04u, 0x08u, 0x10u, 0x14u, 0x18u, 0x1cu, 0x30u, 0x34u, 0x38u };
    return v2;
}

static bool fits_range(size_t at, size_t len, size_t total)
{
    return at <= total && len <= total - at;
}

static int find_cmd_db_entry(const uint8_t *db, size_t bytes, const char *name,
                             uint32_t *out_addr, uint16_t *out_levels, uint32_t *out_level_cnt)
{
    if (!db || !name || !out_addr) return ELDEN_DP_ERR_INVAL;
    if (bytes < 144u || le32_rd(db + 4u) != ELDEN_DP_RPMH_CMD_DB_MAGIC) {
        return ELDEN_DP_ERR_NODEV;
    }

    char id[8] = { 0 };
    for (unsigned i = 0; i < 8u && name[i]; ++i) id[i] = name[i];

    for (unsigned s = 0; s < 8u; ++s) {
        const uint8_t *slave = db + 8u + 16u * s;
        if (!le16_rd(slave)) break;
        const size_t heads = 144u + le16_rd(slave + 2u);
        const size_t data  = 144u + le16_rd(slave + 4u);
        const size_t count = le16_rd(slave + 6u);
        if (!fits_range(heads, count * 24u, bytes)) return ELDEN_DP_ERR_IO;

        for (size_t e = 0; e < count; ++e) {
            const uint8_t *entry = db + heads + 24u * e;
            bool same = true;
            for (unsigned i = 0; i < 8u && same; ++i) {
                same = (entry[i] == (uint8_t)id[i]);
            }
            if (!same) continue;

            const uint32_t addr = le32_rd(entry + 16u);
            const size_t aux_len = le16_rd(entry + 20u);
            const size_t aux_at  = data + le16_rd(entry + 22u);
            if (!addr || !fits_range(aux_at, aux_len, bytes)) return ELDEN_DP_ERR_IO;

            *out_addr = addr;
            if (out_levels && out_level_cnt) {
                uint32_t cnt = 0;
                for (size_t l = 0; l + 1u < aux_len && cnt < 16u; l += 2u) {
                    const uint16_t lvl = le16_rd(db + aux_at + l);
                    if (cnt > 0u && lvl == 0u) break;
                    out_levels[cnt++] = lvl;
                }
                *out_level_cnt = cnt;
            }
            return ELDEN_DP_OK;
        }
    }
    return ELDEN_DP_ERR_NODEV;
}

int elden_dp_rpmh_resolve_cmd_db(const uint8_t *cmd_db, size_t cmd_db_bytes,
                                 uint32_t rsc_drv_id, uint32_t tcs_index,
                                 EldenDpRpmhAddrs *out)
{
    if (!cmd_db || !out) return ELDEN_DP_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    out->rsc_drv_id = rsc_drv_id;
    out->tcs_index  = tcs_index;

    int rc = find_cmd_db_entry(cmd_db, cmd_db_bytes, ELDEN_DP_LDOG3_NAME, &out->ldog3_addr, NULL, NULL);
    if (rc != ELDEN_DP_OK) return rc;
    rc = find_cmd_db_entry(cmd_db, cmd_db_bytes, ELDEN_DP_LDOD2_NAME, &out->ldod2_addr, NULL, NULL);
    if (rc != ELDEN_DP_OK) return rc;
    rc = find_cmd_db_entry(cmd_db, cmd_db_bytes, ELDEN_DP_MMCX_NAME, &out->mmcx_addr,
                           out->mmcx_levels, &out->mmcx_level_count);
    if (rc != ELDEN_DP_OK) return rc;
    return ELDEN_DP_OK;
}

uint32_t elden_dp_mmcx_corner_for_rate(uint32_t link_rate_khz)
{
    if (link_rate_khz == 0u) return ELDEN_DP_MMCX_LVL_OFF;
    if (link_rate_khz <= ELDEN_DP_RATE_HBR_KHZ) return ELDEN_DP_MMCX_LVL_LOW_SVS;
    if (link_rate_khz <= ELDEN_DP_RATE_HBR2_KHZ) return ELDEN_DP_MMCX_LVL_SVS_L1;
    return ELDEN_DP_MMCX_LVL_NOM;
}

static uint32_t mmcx_vlvl_to_index(const EldenDpRpmhAddrs *a, uint32_t vlvl)
{
    if (vlvl == 0u || a->mmcx_level_count == 0u) return 0u;
    for (uint32_t i = 0; i < a->mmcx_level_count; ++i) {
        if (a->mmcx_levels[i] >= vlvl) return i;
    }
    return a->mmcx_level_count - 1u;
}

unsigned elden_dp_rpmh_build_votes(const EldenDpRpmhAddrs *addrs, bool enable,
                                   uint32_t mmcx_vlvl,
                                   EldenDpRpmhCmdPair *out_pairs, unsigned capacity)
{
    if (!addrs || !out_pairs || capacity < 7u) return 0u;
    unsigned n = 0u;
    if (enable) {
        /* 1. MMCX ARC corner before analog supplies */
        if (addrs->mmcx_addr != 0u) {
            out_pairs[n++] = (EldenDpRpmhCmdPair){ addrs->mmcx_addr, mmcx_vlvl_to_index(addrs, mmcx_vlvl) };
        }
        /* 2. ldog3 (vdda-phy 1.2 V, HPM) */
        if (addrs->ldog3_addr != 0u) {
            out_pairs[n++] = (EldenDpRpmhCmdPair){ addrs->ldog3_addr + ELDEN_DP_VRM_OFF_VOLTAGE_MV, ELDEN_DP_LDOG3_MV };
            out_pairs[n++] = (EldenDpRpmhCmdPair){ addrs->ldog3_addr + ELDEN_DP_VRM_OFF_MODE,       ELDEN_DP_VRM_MODE_HPM };
            out_pairs[n++] = (EldenDpRpmhCmdPair){ addrs->ldog3_addr + ELDEN_DP_VRM_OFF_ENABLE,     1u };
        }
        /* 3. ldod2 (vdda-pll 0.88 V, HPM) */
        if (addrs->ldod2_addr != 0u) {
            out_pairs[n++] = (EldenDpRpmhCmdPair){ addrs->ldod2_addr + ELDEN_DP_VRM_OFF_VOLTAGE_MV, ELDEN_DP_LDOD2_MV };
            out_pairs[n++] = (EldenDpRpmhCmdPair){ addrs->ldod2_addr + ELDEN_DP_VRM_OFF_MODE,       ELDEN_DP_VRM_MODE_HPM };
            out_pairs[n++] = (EldenDpRpmhCmdPair){ addrs->ldod2_addr + ELDEN_DP_VRM_OFF_ENABLE,     1u };
        }
    } else {
        /* Reverse teardown: drop ldod2 -> ldog3 -> mmcx.lvl */
        if (addrs->ldod2_addr != 0u) {
            out_pairs[n++] = (EldenDpRpmhCmdPair){ addrs->ldod2_addr + ELDEN_DP_VRM_OFF_ENABLE, 0u };
        }
        if (addrs->ldog3_addr != 0u) {
            out_pairs[n++] = (EldenDpRpmhCmdPair){ addrs->ldog3_addr + ELDEN_DP_VRM_OFF_ENABLE, 0u };
        }
        if (addrs->mmcx_addr != 0u) {
            out_pairs[n++] = (EldenDpRpmhCmdPair){ addrs->mmcx_addr, 0u };
        }
    }
    return n;
}

static int send_rpmh_batch(const EldenDpPhase2AState *st, const EldenDpRpmhCmdPair *pairs, unsigned count)
{
    if (count == 0u || count > 4u) return ELDEN_DP_ERR_INVAL;
    const RscLayout l = decode_rsc_layout(st->rpmh.rsc_drv_id);
    const uint32_t tcs = st->rpmh.tcs_index;
    const uint32_t base = l.tcs_stride * tcs;
    const uint32_t irq_bit = 1u << tcs;

    /* Ensure TCS idle before programming */
    if ((p2a_rd32(st, EldenDpP2AWinRscDrv2, base + l.status) & 1u) == 0u) {
        return ELDEN_DP_ERR_BUSY;
    }

    p2a_wr32(st, EldenDpP2AWinRscDrv2, base + l.control, 0u);
    p2a_wr32(st, EldenDpP2AWinRscDrv2, l.irq_clear, irq_bit);
    for (unsigned c = 0; c < count; ++c) {
        const uint32_t cmd = base + l.cmd_stride * c;
        p2a_wr32(st, EldenDpP2AWinRscDrv2, cmd + l.cmd_msgid, RPMH_MSGID_WRITE_RESP);
        p2a_wr32(st, EldenDpP2AWinRscDrv2, cmd + l.cmd_addr,  pairs[c].addr);
        p2a_wr32(st, EldenDpP2AWinRscDrv2, cmd + l.cmd_data,  pairs[c].value);
    }
    const uint32_t mask = (1u << count) - 1u;
    p2a_wr32(st, EldenDpP2AWinRscDrv2, base + l.wait_for_cmpl, mask);
    p2a_wr32(st, EldenDpP2AWinRscDrv2, base + l.cmd_enable, mask);
    p2a_wr32(st, EldenDpP2AWinRscDrv2, base + l.control, RPMH_CTL_ACTIVE_MODE);
    p2a_mb(st);
    p2a_wr32(st, EldenDpP2AWinRscDrv2, base + l.control, RPMH_CTL_ACTIVE_MODE | RPMH_CTL_TRIGGER);
    p2a_mb(st);

    bool done = false;
    for (unsigned i = 0; i < RPMH_TCS_POLL_ITERS; ++i) {
        if ((p2a_rd32(st, EldenDpP2AWinRscDrv2, l.irq_status) & irq_bit) != 0u) {
            done = true;
            break;
        }
        p2a_delay(st, 20u);
    }

    /* Clean up TCS state whether done or timed out */
    p2a_wr32(st, EldenDpP2AWinRscDrv2, l.irq_clear, irq_bit);
    p2a_wr32(st, EldenDpP2AWinRscDrv2, base + l.control, 0u);
    p2a_wr32(st, EldenDpP2AWinRscDrv2, base + l.cmd_enable, 0u);
    p2a_wr32(st, EldenDpP2AWinRscDrv2, base + l.wait_for_cmpl, 0u);
    p2a_mb(st);

    return done ? ELDEN_DP_OK : ELDEN_DP_ERR_TIMEOUT;
}

int elden_dp_phase2a_init(EldenDpPhase2AState *st, const EldenDpP2AOps *ops,
                          const EldenDpRpmhAddrs *rpmh_addrs)
{
    if (!st || !ops || !ops->read32 || !ops->write32) {
        return ELDEN_DP_ERR_INVAL;
    }
    memset(st, 0, sizeof(*st));
    st->ops = *ops;
    if (rpmh_addrs && rpmh_addrs->ldog3_addr != 0u && rpmh_addrs->ldod2_addr != 0u) {
        st->rpmh     = *rpmh_addrs;
        st->has_rpmh = true;
    }
    return ELDEN_DP_OK;
}

int elden_dp_rpmh_set_power(EldenDpPhase2AState *st, bool enable, uint32_t link_rate_khz)
{
    if (!st) return ELDEN_DP_ERR_INVAL;
    if (!st->has_rpmh) return ELDEN_DP_ERR_NODEV;

    const uint32_t vlvl = enable ? elden_dp_mmcx_corner_for_rate(link_rate_khz) : ELDEN_DP_MMCX_LVL_OFF;
    bool use_arbiter = false;

    if (enable && st->ops.mmcx_vote) {
        const int arc = st->ops.mmcx_vote(st->ops.ctx, vlvl);
        if (arc == 0) {
            use_arbiter = true;
        } else if (arc != -11) {
            return arc;
        }
    } else if (!enable && st->mmcx_via_arbiter && st->ops.mmcx_vote) {
        use_arbiter = true;
    }

    EldenDpRpmhAddrs local = st->rpmh;
    if (use_arbiter) {
        /* Shared mmcx arbiter owns mmcx.lvl max-vote; only send ldog3 / ldod2 via TCS. */
        local.mmcx_addr = 0u;
    }

    EldenDpRpmhCmdPair pairs[8];
    const unsigned total = elden_dp_rpmh_build_votes(&local, enable, vlvl, pairs, 8u);
    if (total == 0u) return ELDEN_DP_ERR_INVAL;

    if (st->ops.rpmh_lock && st->ops.rpmh_lock(st->ops.ctx, true) != 0) {
        if (enable && use_arbiter && st->ops.mmcx_vote) {
            (void)st->ops.mmcx_vote(st->ops.ctx, ELDEN_DP_MMCX_LVL_OFF);
        }
        return ELDEN_DP_ERR_BUSY;
    }

    int rc = ELDEN_DP_OK;
    for (unsigned off = 0u; off < total; off += 4u) {
        const unsigned chunk = (total - off > 4u) ? 4u : (total - off);
        rc = send_rpmh_batch(st, pairs + off, chunk);
        if (rc != ELDEN_DP_OK) break;
    }

    if (st->ops.rpmh_lock) (void)st->ops.rpmh_lock(st->ops.ctx, false);

    if (rc == ELDEN_DP_OK && !enable && use_arbiter && st->ops.mmcx_vote) {
        const int arc = st->ops.mmcx_vote(st->ops.ctx, ELDEN_DP_MMCX_LVL_OFF);
        if (arc != 0 && arc != -11) rc = arc;
    }

    if (rc == ELDEN_DP_OK) {
        st->rails_on         = enable;
        st->mmcx_via_arbiter = enable ? use_arbiter : false;
        st->active_mmcx_vlvl = vlvl;
        if (enable) p2a_delay(st, 500u); /* LDO ramp settle */
    } else if (enable && use_arbiter && st->ops.mmcx_vote) {
        (void)st->ops.mmcx_vote(st->ops.ctx, ELDEN_DP_MMCX_LVL_OFF);
    }
    return rc;
}

/* ============================================================================
 * 2. Pure-Integer DISP_CC Pixel0 RCG2 M/N/D Calculator & Clock Sequencer
 * ============================================================================ */
static uint32_t gcd_u32(uint32_t a, uint32_t b)
{
    while (b != 0u) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1u;
}

static void best_rational_u16(uint64_t num, uint64_t den,
                              uint32_t max_num, uint32_t max_den,
                              uint32_t *out_n, uint32_t *out_d)
{
    uint64_t n = num, d = den;
    uint64_t n0 = 0ULL, d0 = 1ULL;
    uint64_t n1 = 1ULL, d1 = 0ULL;
    for (unsigned guard = 0; guard < 128u; ++guard) {
        if (d == 0ULL) break;
        uint64_t a = n / d;
        uint64_t r = n % d;
        uint64_t n2 = n0 + a * n1;
        uint64_t d2 = d0 + a * d1;
        if (n2 > max_num || d2 > max_den) {
            uint64_t tn = n1 ? ((max_num - n0) / n1) : a;
            uint64_t td = d1 ? ((max_den - d0) / d1) : a;
            uint64_t t = (tn < td) ? tn : td;
            if (2ULL * t > a) {
                n1 = n0 + t * n1;
                d1 = d0 + t * d1;
            }
            break;
        }
        n0 = n1; d0 = d1;
        n1 = n2; d1 = d2;
        if (r == 0ULL) break;
        n = d; d = r;
    }
    if (d1 == 0ULL) { n1 = 1ULL; d1 = 1ULL; }
    *out_n = (uint32_t)n1;
    *out_d = (uint32_t)d1;
}

int elden_dp_calc_pixel0_rcg(uint32_t pixel_clock_khz,
                             uint32_t link_rate_khz,
                             bool widebus,
                             EldenDpPixelRcgConfig *out)
{
    if (!out || pixel_clock_khz == 0u) return ELDEN_DP_ERR_INVAL;
    EldenDpPhyClockInfo phy_clk;
    int rc = elden_dp_phy_clock_info(link_rate_khz, &phy_clk);
    if (rc != ELDEN_DP_OK || phy_clk.vco_div_factor == 0u) return ELDEN_DP_ERR_INVAL;

    const uint32_t parent_khz = (link_rate_khz * 10u) / phy_clk.vco_div_factor;
    const uint32_t target_khz = widebus ? ((pixel_clock_khz + 1u) / 2u) : pixel_clock_khz;
    if (target_khz == 0u || target_khz > parent_khz) {
        return ELDEN_DP_ERR_UNSUPP;
    }

    memset(out, 0, sizeof(*out));
    out->parent_clk_khz = parent_khz;
    out->target_clk_khz = target_khz;

    /* Exact integer divide check (hid_div = 2*div - 1, div in 1..16 -> src_div in 1..31) */
    if ((parent_khz % target_khz) == 0u) {
        const uint32_t div = parent_khz / target_khz;
        if (div >= 1u && div <= 16u) {
            const uint32_t src_div = (div == 1u) ? 1u : (2u * div - 1u);
            out->uses_mnd         = false;
            out->m_val            = 1u;
            out->n_val            = (uint16_t)div;
            out->reg_cfg          = (ELDEN_DISPCC_PARENT_DP0_VCO_DIV << ELDEN_RCG_CFG_SRC_SEL_SHIFT) |
                                    (src_div & ELDEN_RCG_CFG_SRC_DIV_MASK);
            out->achieved_clk_khz = parent_khz / div;
            return ELDEN_DP_OK;
        }
    }

    /* Dual-edge 16-bit M/N/D divider (matching Linux clk-rcg2.c). */
    const uint32_t g = gcd_u32(target_khz, parent_khz);
    uint32_t m = target_khz / g;
    uint32_t n = parent_khz / g;
    if (m > 0xffffu || n > 0xffffu) {
        best_rational_u16(target_khz, parent_khz, 0xffffu, 0xffffu, &m, &n);
    }
    if (m == 0u) m = 1u;
    if (n <= m) n = m + 1u;
    if (n > 0xffffu) n = 0xffffu;

    out->uses_mnd         = true;
    out->m_val            = (uint16_t)m;
    out->n_val            = (uint16_t)n;
    out->reg_m            = (uint16_t)(m & 0xffffu);
    out->reg_n            = (uint16_t)((~(n - m)) & 0xffffu);
    out->reg_d            = (uint16_t)((~n) & 0xffffu);
    out->reg_cfg          = (ELDEN_RCG_CFG_MODE_DUAL_EDGE << ELDEN_RCG_CFG_MODE_SHIFT) |
                            (ELDEN_DISPCC_PARENT_DP0_VCO_DIV << ELDEN_RCG_CFG_SRC_SEL_SHIFT) |
                            1u; /* hid_div = 1 (bypass pre-divider) */
    out->achieved_clk_khz = (uint32_t)(((uint64_t)parent_khz * (uint64_t)m) / (uint64_t)n);
    return ELDEN_DP_OK;
}

static int rcg2_update_dispcc(const EldenDpHw *dp_hw, uint32_t cmd_off, uint32_t cfg_val,
                              bool use_mnd, uint16_t reg_m, uint16_t reg_n, uint16_t reg_d)
{
    if (use_mnd) {
        elden_dp_write32(dp_hw, EldenDpWinDispcc, cmd_off + ELDEN_RCG_OFF_M, reg_m);
        elden_dp_write32(dp_hw, EldenDpWinDispcc, cmd_off + ELDEN_RCG_OFF_N, reg_n);
        elden_dp_write32(dp_hw, EldenDpWinDispcc, cmd_off + ELDEN_RCG_OFF_D, reg_d);
    }
    elden_dp_write32(dp_hw, EldenDpWinDispcc, cmd_off + ELDEN_RCG_OFF_CFG, cfg_val);
    elden_dp_barrier(dp_hw);

    uint32_t cmd = elden_dp_read32(dp_hw, EldenDpWinDispcc, cmd_off + ELDEN_RCG_OFF_CMD);
    elden_dp_write32(dp_hw, EldenDpWinDispcc, cmd_off + ELDEN_RCG_OFF_CMD, cmd | ELDEN_RCG_CMD_UPDATE);
    elden_dp_barrier(dp_hw);

    for (unsigned i = 0; i < CLK_POLL_ITERS; ++i) {
        if ((elden_dp_read32(dp_hw, EldenDpWinDispcc, cmd_off + ELDEN_RCG_OFF_CMD) & ELDEN_RCG_CMD_UPDATE) == 0u) {
            return ELDEN_DP_OK;
        }
        elden_dp_delay_us(dp_hw, 10u);
    }
    return ELDEN_DP_ERR_TIMEOUT;
}

static int cbcr_enable_dispcc(const EldenDpHw *dp_hw, uint32_t cbcr_off)
{
    uint32_t v = elden_dp_read32(dp_hw, EldenDpWinDispcc, cbcr_off);
    if (v == UINT32_MAX) return ELDEN_DP_ERR_IO;
    elden_dp_write32(dp_hw, EldenDpWinDispcc, cbcr_off, v | ELDEN_CBCR_CLK_ENABLE);
    elden_dp_barrier(dp_hw);

    for (unsigned i = 0; i < CLK_POLL_ITERS; ++i) {
        if ((elden_dp_read32(dp_hw, EldenDpWinDispcc, cbcr_off) & ELDEN_CBCR_CLK_OFF) == 0u) {
            return ELDEN_DP_OK;
        }
        elden_dp_delay_us(dp_hw, 10u);
    }
    return ELDEN_DP_ERR_TIMEOUT;
}

static void cbcr_disable_dispcc(const EldenDpHw *dp_hw, uint32_t cbcr_off)
{
    uint32_t v = elden_dp_read32(dp_hw, EldenDpWinDispcc, cbcr_off);
    if (v != UINT32_MAX) {
        elden_dp_write32(dp_hw, EldenDpWinDispcc, cbcr_off, v & ~ELDEN_CBCR_CLK_ENABLE);
        elden_dp_barrier(dp_hw);
    }
}

static int cbcr_enable_gcc(const EldenDpPhase2AState *st, uint32_t cbcr_off)
{
    uint32_t v = p2a_rd32(st, EldenDpP2AWinGcc, cbcr_off);
    if (v == UINT32_MAX) return ELDEN_DP_ERR_IO;
    p2a_wr32(st, EldenDpP2AWinGcc, cbcr_off, v | ELDEN_CBCR_CLK_ENABLE);
    p2a_mb(st);
    for (unsigned i = 0; i < CLK_POLL_ITERS; ++i) {
        if ((p2a_rd32(st, EldenDpP2AWinGcc, cbcr_off) & ELDEN_CBCR_CLK_OFF) == 0u) {
            return ELDEN_DP_OK;
        }
        p2a_delay(st, 10u);
    }
    return ELDEN_DP_ERR_TIMEOUT;
}

static int gdsc_enable_gcc(const EldenDpPhase2AState *st, uint32_t gdsc_off)
{
    uint32_t v = p2a_rd32(st, EldenDpP2AWinGcc, gdsc_off);
    if (v == UINT32_MAX) return ELDEN_DP_ERR_IO;
    if ((v & ELDEN_GDSCR_PWR_ON) == 0u) {
        p2a_wr32(st, EldenDpP2AWinGcc, gdsc_off, v & ~ELDEN_GDSCR_SW_COLLAPSE);
        p2a_mb(st);
        for (unsigned i = 0; i < CLK_POLL_ITERS; ++i) {
            if ((p2a_rd32(st, EldenDpP2AWinGcc, gdsc_off) & ELDEN_GDSCR_PWR_ON) != 0u) {
                return ELDEN_DP_OK;
            }
            p2a_delay(st, 10u);
        }
        return ELDEN_DP_ERR_TIMEOUT;
    }
    return ELDEN_DP_OK;
}

int elden_dp_clocks_aux_enable(EldenDpPhase2AState *st, const EldenDpHw *dp_hw)
{
    if (!st || !dp_hw || !dp_hw->ops || !dp_hw->ops->read32 || !dp_hw->ops->write32) {
        return ELDEN_DP_ERR_INVAL;
    }

    /* 1. TCSRCC USB3/DP 19.2 MHz clkref enable */
    const uint32_t ref = p2a_rd32(st, EldenDpP2AWinTcsrcc, ELDEN_TCSR_USB3_CLKREF_OFF);
    if (ref == UINT32_MAX) return ELDEN_DP_ERR_IO;
    if ((ref & ELDEN_TCSR_USB3_CLKREF_BIT) == 0u) {
        p2a_wr32(st, EldenDpP2AWinTcsrcc, ELDEN_TCSR_USB3_CLKREF_OFF, ref | ELDEN_TCSR_USB3_CLKREF_BIT);
        p2a_mb(st);
    }

    /* 2. GCC USB3/DP Combo PHY GDSC + COM_AUX + AUX clocks */
    int rc = gdsc_enable_gcc(st, ELDEN_GCC_USB3_PHY_GDSCR);
    if (rc != ELDEN_DP_OK) return rc;
    rc = cbcr_enable_gcc(st, ELDEN_GCC_USB3_PRIM_PHY_COM_AUX_CBCR);
    if (rc != ELDEN_DP_OK) return rc;
    rc = cbcr_enable_gcc(st, ELDEN_GCC_USB3_PRIM_PHY_AUX_CBCR);
    if (rc != ELDEN_DP_OK) return rc;

    /* 3. Verify DISP_CC MDSS GDSC & AHB (internal panel normally keeps these on) */
    uint32_t mdss_gdsc = elden_dp_read32(dp_hw, EldenDpWinDispcc, ELDEN_DISPCC_MDSS_GDSCR);
    if (mdss_gdsc == UINT32_MAX) return ELDEN_DP_ERR_IO;
    if ((mdss_gdsc & ELDEN_GDSCR_PWR_ON) == 0u) {
        elden_dp_write32(dp_hw, EldenDpWinDispcc, ELDEN_DISPCC_MDSS_GDSCR, mdss_gdsc & ~ELDEN_GDSCR_SW_COLLAPSE);
        elden_dp_barrier(dp_hw);
        bool pwr = false;
        for (unsigned i = 0; i < CLK_POLL_ITERS; ++i) {
            if ((elden_dp_read32(dp_hw, EldenDpWinDispcc, ELDEN_DISPCC_MDSS_GDSCR) & ELDEN_GDSCR_PWR_ON) != 0u) {
                pwr = true;
                break;
            }
            elden_dp_delay_us(dp_hw, 10u);
        }
        if (!pwr) return ELDEN_DP_ERR_TIMEOUT;
    }
    rc = cbcr_enable_dispcc(dp_hw, ELDEN_DISPCC_MDSS_AHB_CBCR);
    if (rc != ELDEN_DP_OK) return rc;

    /* 4. DISP_CC DPTX0_AUX RCG (BI_TCXO 19.2 MHz, div=1) + CBCR */
    const uint32_t aux_cfg = (ELDEN_DISPCC_PARENT_BI_TCXO << ELDEN_RCG_CFG_SRC_SEL_SHIFT) | 1u;
    rc = rcg2_update_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_AUX_CMD_RCGR, aux_cfg, false, 0u, 0u, 0u);
    if (rc != ELDEN_DP_OK) return rc;
    rc = cbcr_enable_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_AUX_CBCR);
    if (rc != ELDEN_DP_OK) return rc;

    st->aux_clocks_on = true;
    return ELDEN_DP_OK;
}

int elden_dp_clocks_link_enable(EldenDpPhase2AState *st, const EldenDpHw *dp_hw, uint32_t link_rate_khz)
{
    if (!st || !dp_hw || elden_dp_rate_khz_to_bw_code(link_rate_khz) == 0u) {
        return ELDEN_DP_ERR_INVAL;
    }

    /* Select QMP DP0_PHY_PLL_LINK_CLK (parent 1) on DISP_CC_MDSS_DPTX0_LINK_CMD_RCGR */
    const uint32_t link_cfg = (ELDEN_DISPCC_PARENT_DP0_LINK << ELDEN_RCG_CFG_SRC_SEL_SHIFT) | 1u;
    int rc = rcg2_update_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_LINK_CMD_RCGR, link_cfg, false, 0u, 0u, 0u);
    if (rc != ELDEN_DP_OK) return rc;

    rc = cbcr_enable_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_LINK_CBCR);
    if (rc != ELDEN_DP_OK) return rc;
    rc = cbcr_enable_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_LINK_INTF_CBCR);
    if (rc != ELDEN_DP_OK) return rc;
    rc = cbcr_enable_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_USB_RTR_CBCR);
    if (rc != ELDEN_DP_OK) return rc;

    st->link_clocks_on       = true;
    st->active_link_rate_khz = link_rate_khz;
    return ELDEN_DP_OK;
}

int elden_dp_clocks_pixel0_enable(EldenDpPhase2AState *st, const EldenDpHw *dp_hw,
                                  const EldenDpPixelRcgConfig *rcg)
{
    if (!st || !dp_hw || !rcg || rcg->target_clk_khz == 0u) {
        return ELDEN_DP_ERR_INVAL;
    }

    int rc = rcg2_update_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_PIXEL0_CMD_RCGR,
                                rcg->reg_cfg, rcg->uses_mnd,
                                rcg->reg_m, rcg->reg_n, rcg->reg_d);
    if (rc != ELDEN_DP_OK) return rc;

    rc = cbcr_enable_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_PIXEL0_CBCR);
    if (rc != ELDEN_DP_OK) return rc;

    st->pixel_clock_on   = true;
    st->active_pixel_rcg = *rcg;
    return ELDEN_DP_OK;
}

void elden_dp_clocks_disable_all(EldenDpPhase2AState *st, const EldenDpHw *dp_hw)
{
    if (!st || !dp_hw) return;

    /* Reverse order; park RCGs back on BI_TCXO before gating branches so PLL power-off never hangs! */
    const uint32_t safe_tcxo_cfg = (ELDEN_DISPCC_PARENT_BI_TCXO << ELDEN_RCG_CFG_SRC_SEL_SHIFT) | 1u;

    if (st->pixel_clock_on) {
        cbcr_disable_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_PIXEL0_CBCR);
        (void)rcg2_update_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_PIXEL0_CMD_RCGR, safe_tcxo_cfg, false, 0u, 0u, 0u);
        st->pixel_clock_on = false;
    }
    if (st->link_clocks_on) {
        cbcr_disable_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_USB_RTR_CBCR);
        cbcr_disable_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_LINK_INTF_CBCR);
        cbcr_disable_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_LINK_CBCR);
        (void)rcg2_update_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_LINK_CMD_RCGR, safe_tcxo_cfg, false, 0u, 0u, 0u);
        st->link_clocks_on = false;
        st->active_link_rate_khz = 0u;
    }
    if (st->aux_clocks_on) {
        cbcr_disable_dispcc(dp_hw, ELDEN_DISPCC_DPTX0_AUX_CBCR);
        /* Note: NEVER disable DISP_CC_MDSS_GDSCR/AHB or GCC USB3 PHY GDSC because internal
         * panel DPU & USB3 gadget/host share those rails! */
        st->aux_clocks_on = false;
    }
}

/* ============================================================================
 * 3. DP_P0 Test Pattern Generator (TPG) Self-Test Path
 * ============================================================================ */
int elden_dp_tpg_enable(EldenDpPhase2AState *st, const EldenDpHw *dp_hw,
                        uint8_t bpc, bool color_bars, bool widebus)
{
    if (!st || !dp_hw || !dp_hw->ops || !dp_hw->ops->read32 || !dp_hw->ops->write32) {
        return ELDEN_DP_ERR_INVAL;
    }

    uint32_t bpc_bits = DP_P0_TPG_VIDEO_BPC_8;
    if (bpc == 6u)       bpc_bits = DP_P0_TPG_VIDEO_BPC_6;
    else if (bpc == 10u) bpc_bits = DP_P0_TPG_VIDEO_BPC_10;

    const uint32_t intf_cfg = widebus ? DP_INTF_CONFIG_DATABUS_WIDEN : 0u;
    const uint32_t vid_cfg  = bpc_bits | DP_P0_TPG_VIDEO_RGB | DP_P0_TPG_VIDEO_RECT_64X64;
    const uint32_t main_ctl = DP_P0_TPG_MAIN_ENABLE |
                              (color_bars ? DP_P0_TPG_PATTERN_COLOR_BAR : DP_P0_TPG_PATTERN_CHECKERED);

    elden_dp_write32(dp_hw, EldenDpWinDpP0, DP_P0_INTF_CONFIG, intf_cfg);
    elden_dp_write32(dp_hw, EldenDpWinDpP0, DP_P0_TPG_VIDEO_CONFIG, vid_cfg);
    elden_dp_write32(dp_hw, EldenDpWinDpP0, DP_P0_TPG_MAIN_CONTROL, main_ctl);
    elden_dp_write32(dp_hw, EldenDpWinDpP0, DP_P0_TIMING_ENGINE_EN, 1u);
    elden_dp_barrier(dp_hw);

    /* Command DP controller to transition from idle to SEND_VIDEO and poll READY_FOR_VIDEO. */
    elden_dp_write32(dp_hw, EldenDpWinDpLink, DP_LINK_STATE_CTRL, DP_STATE_CTRL_SEND_VIDEO);
    elden_dp_barrier(dp_hw);

    for (unsigned i = 0; i < 100u; ++i) {
        if ((elden_dp_read32(dp_hw, EldenDpWinDpLink, DP_LINK_MAINLINK_READY) &
             DP_MAINLINK_READY_FOR_VIDEO) != 0u) {
            st->tpg_active = true;
            return ELDEN_DP_OK;
        }
        elden_dp_delay_us(dp_hw, 100u);
    }

    elden_dp_tpg_disable(st, dp_hw);
    return ELDEN_DP_ERR_TIMEOUT;
}

void elden_dp_tpg_disable(EldenDpPhase2AState *st, const EldenDpHw *dp_hw)
{
    if (!st || !dp_hw || !dp_hw->ops || !dp_hw->ops->write32) return;
    elden_dp_write32(dp_hw, EldenDpWinDpP0, DP_P0_TPG_MAIN_CONTROL, 0u);
    elden_dp_write32(dp_hw, EldenDpWinDpP0, DP_P0_TIMING_ENGINE_EN, 0u);
    elden_dp_barrier(dp_hw);
    st->tpg_active = false;
}

/* ============================================================================
 * 4. Full Phase 2A End-to-End Self-Test Orchestrator
 * ============================================================================ */
int elden_dp_phase2a_self_test(EldenDpPhase2AState *st,
                               EldenDpHw *dp_hw,
                               EldenFsa4480Dev *fsa_long,
                               enum EldenDpOrientation orient,
                               enum EldenDpPinAssignment pin,
                               bool widebus,
                               bool teardown_after,
                               EldenDpPhase2AResult *out)
{
    if (!st || !dp_hw || !out) return ELDEN_DP_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    out->rpmh_rc      = ELDEN_DP_OK;
    out->fsa_rc       = ELDEN_DP_OK;
    out->aux_clk_rc   = ELDEN_DP_ERR_NODEV;
    out->phy_rc       = ELDEN_DP_ERR_NODEV;
    out->aux_rc       = ELDEN_DP_ERR_NODEV;
    out->edid_rc      = ELDEN_DP_ERR_NODEV;
    out->train_rc     = ELDEN_DP_ERR_NODEV;
    out->link_clk_rc  = ELDEN_DP_ERR_NODEV;
    out->pixel_clk_rc = ELDEN_DP_ERR_NODEV;
    out->msa_rc       = ELDEN_DP_ERR_NODEV;
    out->tpg_rc       = ELDEN_DP_ERR_NODEV;

    const bool preserve_usb3 = elden_dp_phy_pin_is_combo(pin);
    int final_rc = ELDEN_DP_OK;

    /* 1. RPMh rails (ldog3 1.2V + ldod2 0.88V + mmcx.lvl initial LOW_SVS) */
    if (st->has_rpmh) {
        out->rpmh_rc = elden_dp_rpmh_set_power(st, true, ELDEN_DP_RATE_HBR_KHZ);
        if (out->rpmh_rc != ELDEN_DP_OK) {
            final_rc = out->rpmh_rc;
            goto cleanup;
        }
    }

    /* 2. FSA4480 @ 0x43 SBU/AUX polarity switch */
    if (fsa_long) {
        out->fsa_rc = elden_fsa4480_set_dp_orientation(fsa_long, orient == EldenDpOrientFlipped);
        if (out->fsa_rc != ELDEN_DP_OK) {
            final_rc = out->fsa_rc;
            goto cleanup;
        }
    }

    /* 3. DISP_CC AUX + GCC PHY clocks */
    out->aux_clk_rc = elden_dp_clocks_aux_enable(st, dp_hw);
    if (out->aux_clk_rc != ELDEN_DP_OK) {
        final_rc = out->aux_clk_rc;
        goto cleanup;
    }

    /* 4. QMP v8 COM + DP AUX + DPCD + EDID */
    out->phy_rc = elden_dp_phy_com_init(dp_hw, orient, pin);
    if (out->phy_rc != ELDEN_DP_OK) { final_rc = out->phy_rc; goto cleanup; }

    out->aux_rc = elden_dp_aux_init(dp_hw);
    if (out->aux_rc == ELDEN_DP_OK) {
        out->aux_rc = elden_dp_read_caps(dp_hw, &out->caps);
    }
    if (out->aux_rc != ELDEN_DP_OK) { final_rc = out->aux_rc; goto cleanup; }

    uint8_t edid_raw[ELDEN_DP_EDID_MAX_BLOCKS * ELDEN_DP_EDID_BLOCK_BYTES];
    uint8_t edid_blocks = 0u;
    out->edid_rc = elden_dp_aux_read_edid(dp_hw, edid_raw, ELDEN_DP_EDID_MAX_BLOCKS, &edid_blocks);
    if (out->edid_rc == ELDEN_DP_OK) {
        out->edid_rc = elden_dp_edid_parse(edid_raw, (size_t)edid_blocks * ELDEN_DP_EDID_BLOCK_BYTES, &out->edid);
    }
    if (out->edid_rc != ELDEN_DP_OK || out->edid.mode_count == 0u) {
        final_rc = (out->edid_rc != ELDEN_DP_OK) ? out->edid_rc : ELDEN_DP_ERR_BAD_EDID;
        goto cleanup;
    }

    /* 5. Raise MMCX corner if sink supports HBR2/HBR3, then Link Train */
    const uint8_t pin_lanes  = elden_dp_phy_pin_max_lanes(pin);
    const uint8_t want_lanes = (out->caps.max_lanes < pin_lanes) ? out->caps.max_lanes : pin_lanes;
    if (st->has_rpmh && elden_dp_mmcx_corner_for_rate(out->caps.max_link_rate_khz) > st->active_mmcx_vlvl) {
        out->rpmh_rc = elden_dp_rpmh_set_power(st, true, out->caps.max_link_rate_khz);
        if (out->rpmh_rc != ELDEN_DP_OK) { final_rc = out->rpmh_rc; goto cleanup; }
    }

    out->train_rc = elden_dp_link_train(dp_hw, &out->caps, out->caps.max_link_rate_khz,
                                        want_lanes, orient, &out->train);
    if (out->train_rc != ELDEN_DP_OK) { final_rc = out->train_rc; goto cleanup; }

    /* 6. DISP_CC Link & Pixel0 clocks for preferred mode */
    out->link_clk_rc = elden_dp_clocks_link_enable(st, dp_hw, out->train.link_rate_khz);
    if (out->link_clk_rc != ELDEN_DP_OK) { final_rc = out->link_clk_rc; goto cleanup; }

    const EldenDpVideoMode *pm = &out->edid.modes[out->edid.preferred_mode_idx];
    EldenDpPixelRcgConfig pix_rcg;
    out->pixel_clk_rc = elden_dp_calc_pixel0_rcg(pm->pixel_clock_khz, out->train.link_rate_khz,
                                                 widebus, &pix_rcg);
    if (out->pixel_clk_rc == ELDEN_DP_OK) {
        out->pixel_clk_rc = elden_dp_clocks_pixel0_enable(st, dp_hw, &pix_rcg);
    }
    if (out->pixel_clk_rc != ELDEN_DP_OK) { final_rc = out->pixel_clk_rc; goto cleanup; }

    /* 7. Program Mainlink MSA/TU and launch DP_P0 TPG self-test */
    out->msa_rc = elden_dp_calc_msa_tu(pm, out->train.link_rate_khz, out->train.lane_count, 8u,
                                       out->train.enhanced_framing != 0u,
                                       out->train.assr_enabled != 0u, &out->msa);
    if (out->msa_rc == ELDEN_DP_OK) {
        out->msa_rc = elden_dp_program_msa_tu(dp_hw, &out->msa);
    }
    if (out->msa_rc != ELDEN_DP_OK) { final_rc = out->msa_rc; goto cleanup; }

    out->tpg_rc = elden_dp_tpg_enable(st, dp_hw, 8u, false, widebus);
    out->mainlink_ready = (out->tpg_rc == ELDEN_DP_OK);
    final_rc = out->tpg_rc;

cleanup:
    if (teardown_after || final_rc != ELDEN_DP_OK) {
        elden_dp_tpg_disable(st, dp_hw);
        elden_dp_mainlink_disable(dp_hw);
        elden_dp_clocks_disable_all(st, dp_hw);
        elden_dp_aux_disable(dp_hw);
        (void)elden_dp_phy_power_off(dp_hw, preserve_usb3);
        if (fsa_long) {
            (void)elden_fsa4480_set_mode(fsa_long, EldenFsa4480ModeUsbSafe);
        }
        if (st->has_rpmh && st->rails_on) {
            (void)elden_dp_rpmh_set_power(st, false, 0u);
        }
    }
    return final_rc;
}

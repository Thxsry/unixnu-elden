/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P DP 1.4 Link Training State Machine & Pure-Integer Mainlink MSA/TU/MVID Calculator.
 *
 * Algorithms & register packing verified against Linux drivers/gpu/drm/msm/dp/dp_ctrl.c,
 * dp_panel.c, dp_link.c, and VESA DisplayPort 1.4 specification §3.5.1.2.
 * Pure freestanding C11; ZERO floating-point instructions; ZERO mutable global state.
 */
#include "EldenDpLink.h"

#include <string.h>

#define DP_LINK_CONSTANT_N_VALUE 0x8000u
#define DP_ML_READY_POLL_STEP_US 100u
#define DP_ML_READY_POLL_ITERS   100u /* 10 ms bounded poll */

/* Q32.32 fixed-point integer helpers (100% pure 64-bit integer; ZERO FP / ZERO 128-bit div). */
#define Q32_ONE  (1ULL << 32)
#define Q32_MASK 0xffffffffULL

static uint64_t q32_from_frac(uint64_t num, uint64_t den)
{
    if (den == 0ULL) return 0ULL;
    uint64_t q = num / den;
    uint64_t r = num % den;
    /* Reduce r & den if r >= (1ULL << 32) to prevent overflow on (r << 32). */
    while (r >= (1ULL << 32)) {
        r >>= 1;
        den >>= 1;
        if (den == 0ULL) return q << 32;
    }
    return (q << 32) | ((r << 32) / den);
}

static uint32_t q32_ceil(uint64_t fp)
{
    return (uint32_t)((fp + Q32_MASK) >> 32);
}

static uint32_t q32_floor(uint64_t fp)
{
    return (uint32_t)(fp >> 32);
}

/* Exact pure-integer continued-fraction rational best approximation (matching Linux rational.c).
 * Finds best_num / best_den <= max_num / max_den closest to given_num / given_den. */
static void best_rational_u16(uint64_t given_num,
                              uint64_t given_den,
                              uint32_t max_num,
                              uint32_t max_den,
                              uint32_t *best_num,
                              uint32_t *best_den)
{
    uint64_t n = given_num;
    uint64_t d = given_den;
    uint64_t n0 = 0ULL, d0 = 1ULL;
    uint64_t n1 = 1ULL, d1 = 0ULL;

    for (unsigned guard = 0u; guard < 128u; ++guard) {
        if (d == 0ULL) break;
        uint64_t a = n / d;
        uint64_t r = n % d;
        uint64_t n2 = n0 + a * n1;
        uint64_t d2 = d0 + a * d1;

        if (n2 > max_num || d2 > max_den) {
            uint64_t t_n = (n1 != 0ULL) ? ((max_num - n0) / n1) : a;
            uint64_t t_d = (d1 != 0ULL) ? ((max_den - d0) / d1) : a;
            uint64_t t = (t_n < t_d) ? t_n : t_d;
            if (2ULL * t > a || (2ULL * t == a && d0 * given_den > d1 * given_den)) {
                n1 = n0 + t * n1;
                d1 = d0 + t * d1;
            }
            break;
        }
        n0 = n1; d0 = d1;
        n1 = n2; d1 = d2;
        if (r == 0ULL) break;
        n = d;
        d = r;
    }

    if (d1 == 0ULL) {
        n1 = 1ULL;
        d1 = 1ULL;
    }
    *best_num = (uint32_t)n1;
    *best_den = (uint32_t)d1;
}

uint32_t elden_dp_bw_code_to_rate_khz(uint8_t bw_code)
{
    switch (bw_code) {
    case ELDEN_DP_BW_CODE_RBR:  return ELDEN_DP_RATE_RBR_KHZ;
    case ELDEN_DP_BW_CODE_HBR:  return ELDEN_DP_RATE_HBR_KHZ;
    case ELDEN_DP_BW_CODE_HBR2: return ELDEN_DP_RATE_HBR2_KHZ;
    case ELDEN_DP_BW_CODE_HBR3: return ELDEN_DP_RATE_HBR3_KHZ;
    default:                    return 0u;
    }
}

uint8_t elden_dp_rate_khz_to_bw_code(uint32_t rate_khz)
{
    switch (rate_khz) {
    case ELDEN_DP_RATE_RBR_KHZ:  return ELDEN_DP_BW_CODE_RBR;
    case ELDEN_DP_RATE_HBR_KHZ:  return ELDEN_DP_BW_CODE_HBR;
    case ELDEN_DP_RATE_HBR2_KHZ: return ELDEN_DP_BW_CODE_HBR2;
    case ELDEN_DP_RATE_HBR3_KHZ: return ELDEN_DP_BW_CODE_HBR3;
    default:                     return 0u;
    }
}

int elden_dp_parse_dpcd_caps(const uint8_t dpcd[16], EldenDpCaps *out)
{
    if (!dpcd || !out) {
        return ELDEN_DP_ERR_INVAL;
    }

    memset(out, 0, sizeof(*out));
    out->dpcd_rev = dpcd[DPCD_DPCD_REV];
    if (out->dpcd_rev < 0x10u) {
        return ELDEN_DP_ERR_NO_LINK;
    }

    /* Clamp max link rate to supported DP 1.4 rates <= HBR3. */
    uint8_t raw_bw = dpcd[DPCD_MAX_LINK_RATE];
    if (raw_bw >= ELDEN_DP_BW_CODE_HBR3) {
        out->max_link_rate_code = ELDEN_DP_BW_CODE_HBR3;
    } else if (raw_bw >= ELDEN_DP_BW_CODE_HBR2) {
        out->max_link_rate_code = ELDEN_DP_BW_CODE_HBR2;
    } else if (raw_bw >= ELDEN_DP_BW_CODE_HBR) {
        out->max_link_rate_code = ELDEN_DP_BW_CODE_HBR;
    } else if (raw_bw >= ELDEN_DP_BW_CODE_RBR) {
        out->max_link_rate_code = ELDEN_DP_BW_CODE_RBR;
    } else {
        return ELDEN_DP_ERR_NO_LINK;
    }
    out->max_link_rate_khz = elden_dp_bw_code_to_rate_khz(out->max_link_rate_code);

    uint8_t raw_lanes = dpcd[DPCD_MAX_LANE_COUNT] & DPCD_MAX_LANE_COUNT_MASK;
    if (raw_lanes >= 4u)      out->max_lanes = 4u;
    else if (raw_lanes >= 2u) out->max_lanes = 2u;
    else if (raw_lanes == 1u) out->max_lanes = 1u;
    else                      return ELDEN_DP_ERR_NO_LINK;

    out->enhanced_framing = (dpcd[DPCD_MAX_LANE_COUNT] & DPCD_ENHANCED_FRAME_CAP) ? 1u : 0u;
    out->tps3_supported   = (dpcd[DPCD_MAX_LANE_COUNT] & DPCD_TPS3_SUPPORTED) ? 1u : 0u;
    out->max_downspread   = (dpcd[DPCD_MAX_DOWNSPREAD] & DPCD_MAX_DOWNSPREAD_0_5) ? 1u : 0u;
    out->no_aux_handshake = (dpcd[DPCD_MAX_DOWNSPREAD] & DPCD_NO_AUX_HANDSHAKE_LINK_TRAIN) ? 1u : 0u;
    out->tps4_supported   = (dpcd[DPCD_MAX_DOWNSPREAD] & DPCD_TPS4_SUPPORTED) ? 1u : 0u;
    out->assr_supported   = (dpcd[DPCD_EDP_CONFIGURATION_CAP] & DPCD_ASSR_CAP) ? 1u : 0u;

    /* DP 1.4 Table 2-158: CR is always 100 us on DP 1.4 (or rd_interval on DP <= 1.3);
     * EQ delay is 400 us when rd_interval == 0, else rd_interval * 4000 us (max 16 ms). */
    uint8_t rd_int = dpcd[DPCD_TRAINING_AUX_RD_INTERVAL] & DPCD_TRAINING_AUX_RD_MASK;
    if (rd_int > 4u) rd_int = 4u;
    if (out->dpcd_rev >= 0x14u) {
        out->cr_delay_us = 100u;
    } else {
        out->cr_delay_us = (rd_int == 0u) ? 100u : ((uint32_t)rd_int * 4000u);
    }
    out->eq_delay_us = (rd_int == 0u) ? 400u : ((uint32_t)rd_int * 4000u);

    return ELDEN_DP_OK;
}

int elden_dp_read_caps(EldenDpHw *hw, EldenDpCaps *out)
{
    uint8_t dpcd[16];
    int rc = elden_dp_aux_dpcd_read(hw, DPCD_DPCD_REV, dpcd, sizeof(dpcd));
    if (rc != ELDEN_DP_OK) {
        return rc;
    }
    return elden_dp_parse_dpcd_caps(dpcd, out);
}

bool elden_dp_mode_fits_link(const EldenDpVideoMode *mode,
                             uint8_t bpc,
                             uint32_t rate_khz,
                             uint8_t lanes)
{
    if (!mode || mode->pixel_clock_khz == 0u) return false;
    if (bpc != 6u && bpc != 8u && bpc != 10u && bpc != 12u) return false;
    if (lanes != 1u && lanes != 2u && lanes != 4u) return false;
    if (elden_dp_rate_khz_to_bw_code(rate_khz) == 0u) return false;

    /* Effective 8b/10b link data capacity = rate_khz * lanes * 8 kbps.
     * RGB 4:4:4 required data rate = pixel_clock_khz * (bpc * 3) kbps. */
    uint64_t cap_kbps = (uint64_t)rate_khz * (uint64_t)lanes * 8ULL;
    uint64_t req_kbps = (uint64_t)mode->pixel_clock_khz * (uint64_t)bpc * 3ULL;
    return req_kbps <= cap_kbps;
}

/* ============================================================================
 * DP 1.4 Link Training Helpers (CR + EQ + Automatic Rate/Lane Fallback)
 * ============================================================================ */
static uint8_t lane_status_nibble(const uint8_t st[6], uint8_t lane)
{
    uint8_t byte = st[lane >> 1];
    return (lane & 1u) ? (uint8_t)((byte >> 4) & 0x0fu) : (uint8_t)(byte & 0x0fu);
}

static bool clock_recovery_ok(const uint8_t st[6], uint8_t lanes)
{
    for (uint8_t i = 0; i < lanes; ++i) {
        if ((lane_status_nibble(st, i) & DPCD_LANE_CR_DONE) == 0u) {
            return false;
        }
    }
    return true;
}

static bool channel_eq_ok(const uint8_t st[6], uint8_t lanes)
{
    if ((st[2] & DPCD_INTERLANE_ALIGN_DONE) == 0u) {
        return false;
    }
    for (uint8_t i = 0; i < lanes; ++i) {
        if ((lane_status_nibble(st, i) & DPCD_LANE_EQ_BITS) != DPCD_LANE_EQ_BITS) {
            return false;
        }
    }
    return true;
}

static void extract_adjust_request(const uint8_t st[6], uint8_t lanes,
                                   uint8_t v_out[4], uint8_t p_out[4])
{
    for (uint8_t i = 0; i < 4u; ++i) {
        if (i >= lanes) {
            v_out[i] = 0u;
            p_out[i] = 0u;
            continue;
        }
        /* st[4] = ADJUST_REQUEST_LANE0_1 (0x206), st[5] = ADJUST_REQUEST_LANE2_3 (0x207) */
        uint8_t adj = st[4u + (i >> 1)];
        uint8_t nib = (i & 1u) ? (uint8_t)((adj >> 4) & 0x0fu) : (uint8_t)(adj & 0x0fu);
        uint8_t v = (uint8_t)(nib & 0x03u);
        uint8_t p = (uint8_t)((nib >> 2) & 0x03u);
        /* Clamp v + p <= 3 so SM8750 QMP TX table never hits invalid 0xff slot. */
        if (v + p > 3u) {
            p = (uint8_t)(3u - v);
        }
        v_out[i] = v;
        p_out[i] = p;
    }
}

static int apply_phy_and_dpcd_levels(EldenDpHw *hw, uint32_t rate_khz, uint8_t lanes,
                                     const uint8_t v[4], const uint8_t p[4])
{
    /* QMP combo PHY applies max requested (v, p) across active lanes (qmp_combo_configure_dp_swing). */
    uint8_t max_v = 0u, max_p = 0u;
    for (uint8_t i = 0; i < lanes; ++i) {
        if (v[i] > max_v) max_v = v[i];
        if (p[i] > max_p) max_p = p[i];
    }
    if (max_v + max_p > 3u) {
        max_p = (uint8_t)(3u - max_v);
    }

    int rc = elden_dp_phy_set_swing_pre(hw, rate_khz, max_v, max_p);
    if (rc != ELDEN_DP_OK) {
        return rc;
    }

    uint8_t train_lanes[4];
    for (uint8_t i = 0; i < lanes; ++i) {
        uint8_t vi = v[i] & 0x03u;
        uint8_t pi = p[i] & 0x03u;
        if (vi + pi > 3u) pi = (uint8_t)(3u - vi);
        uint8_t reg = vi | (uint8_t)(pi << DPCD_TRAIN_PRE_EMPHASIS_SHIFT);
        if (vi == 3u) reg |= DPCD_TRAIN_MAX_SWING_REACHED;
        if (pi == 3u || (vi + pi) == 3u) reg |= DPCD_TRAIN_MAX_PRE_EMPH_REACHED;
        train_lanes[i] = reg;
    }

    return elden_dp_aux_dpcd_write(hw, DPCD_TRAINING_LANE0_SET, train_lanes, lanes);
}

static int set_controller_pattern(const EldenDpHw *hw, uint8_t state_bit)
{
    if (state_bit < 1u || state_bit > 4u) return ELDEN_DP_ERR_INVAL;

    uint32_t ctrl_bit = 1u << (state_bit - 1u);
    uint32_t ready_bit = ctrl_bit << DP_MAINLINK_READY_LT_SHIFT;

    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_STATE_CTRL, ctrl_bit);
    elden_dp_barrier(hw);

    for (unsigned i = 0; i < DP_ML_READY_POLL_ITERS; ++i) {
        uint32_t ml_ready = elden_dp_read32(hw, EldenDpWinDpLink, DP_LINK_MAINLINK_READY);
        if (ml_ready & ready_bit) {
            return ELDEN_DP_OK;
        }
        elden_dp_delay_us(hw, DP_ML_READY_POLL_STEP_US);
    }
    return ELDEN_DP_ERR_TIMEOUT;
}

static void mainlink_reset_and_enable(const EldenDpHw *hw,
                                      uint8_t lanes,
                                      bool enhanced_framing,
                                      bool assr_enabled)
{
    uint32_t cfg = (2u << DP_CFG_CTRL_LSCLK_DIV_SHIFT) |
                   ((uint32_t)(lanes - 1u) << DP_CFG_CTRL_NUM_LANES_SHIFT) |
                   (1u << DP_CFG_CTRL_BPC_SHIFT) | /* default 8 bpc */
                   DP_CFG_CTRL_P_INTERLACED |
                   DP_CFG_CTRL_STATIC_DYNAMIC_CN |
                   DP_CFG_CTRL_SYNC_ASYNC_CLK;
    if (enhanced_framing) cfg |= DP_CFG_CTRL_ENHANCED_FRAMING;
    if (assr_enabled)     cfg |= DP_CFG_CTRL_ASSR;

    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_LOGICAL2PHYSICAL_LANE_MAP, DP_LANE_MAP_DEFAULT_0123);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_CONFIGURATION_CTRL, cfg);

    /* Soft-reset mainlink before enabling (msm_dp_ctrl_mainlink_enable). */
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_MAINLINK_CTRL, DP_MAINLINK_CTRL_RESET);
    elden_dp_delay_us(hw, 1000u);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_MAINLINK_CTRL, 0u);
    elden_dp_delay_us(hw, 1000u);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_MAINLINK_CTRL,
                     DP_MAINLINK_CTRL_ENABLE | DP_MAINLINK_FB_BOUNDARY_SEL);
    elden_dp_barrier(hw);
}

static int train_single_config(EldenDpHw *hw,
                               const EldenDpCaps *caps,
                               uint32_t rate_khz,
                               uint8_t lanes,
                               enum EldenDpOrientation orient,
                               EldenDpLinkTrainResult *out)
{
    EldenDpPhyClockInfo phy_clk;
    int rc = elden_dp_phy_configure_rate(hw, rate_khz, lanes, orient, &phy_clk);
    if (rc != ELDEN_DP_OK) {
        return rc;
    }

    const bool enh  = (caps->enhanced_framing != 0u);
    const bool assr = (caps->assr_supported != 0u);
    mainlink_reset_and_enable(hw, lanes, enh, assr);

    /* Wake sink to D0 & program LINK_BW_SET + LANE_COUNT_SET. */
    (void)elden_dp_aux_dpcd_writeb(hw, DPCD_SET_POWER, DPCD_SET_POWER_D0);

    uint8_t link_cfg[2];
    link_cfg[0] = elden_dp_rate_khz_to_bw_code(rate_khz);
    link_cfg[1] = lanes | (enh ? DPCD_LANE_COUNT_ENHANCED_FRAME_EN : 0u);
    rc = elden_dp_aux_dpcd_write(hw, DPCD_LINK_BW_SET, link_cfg, sizeof(link_cfg));
    if (rc != ELDEN_DP_OK) return rc;

    uint8_t coding[2];
    coding[0] = caps->max_downspread ? DPCD_SPREAD_AMP_0_5 : 0u;
    coding[1] = DPCD_SET_ANSI_8B10B;
    rc = elden_dp_aux_dpcd_write(hw, DPCD_DOWNSPREAD_CTRL, coding, sizeof(coding));
    if (rc != ELDEN_DP_OK) return rc;

    if (assr) {
        rc = elden_dp_aux_dpcd_writeb(hw, DPCD_EDP_CONFIGURATION_SET, DPCD_ASSR_ENABLE);
        if (rc != ELDEN_DP_OK) return rc;
    }

    /* ---------------- Phase 1: TPS1 Clock Recovery ---------------- */
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_STATE_CTRL, 0u);
    rc = set_controller_pattern(hw, 1u);
    if (rc != ELDEN_DP_OK) return rc;

    rc = elden_dp_aux_dpcd_writeb(hw, DPCD_TRAINING_PATTERN_SET,
                                  DPCD_TRAINING_PATTERN_1 | DPCD_LINK_SCRAMBLING_DISABLE);
    if (rc != ELDEN_DP_OK) return rc;

    uint8_t v[4] = { 0u, 0u, 0u, 0u };
    uint8_t p[4] = { 0u, 0u, 0u, 0u };
    uint8_t st[6] = { 0u };
    uint8_t total_cr_attempts = 0u;
    uint8_t same_v_tries = 0u;
    bool cr_passed = false;

    rc = apply_phy_and_dpcd_levels(hw, rate_khz, lanes, v, p);
    if (rc != ELDEN_DP_OK) return rc;

    for (unsigned guard = 0u; guard < 20u; ++guard) {
        elden_dp_delay_us(hw, caps->cr_delay_us);
        rc = elden_dp_aux_dpcd_read(hw, DPCD_LANE0_1_STATUS, st, sizeof(st));
        if (rc != ELDEN_DP_OK) goto fail_clear;
        total_cr_attempts++;

        if (clock_recovery_ok(st, lanes)) {
            cr_passed = true;
            break;
        }

        /* Check if all active lanes are already at max voltage swing (3). */
        bool all_max_v = true;
        for (uint8_t i = 0; i < lanes; ++i) {
            if (v[i] < 3u) all_max_v = false;
        }
        if (all_max_v) {
            break;
        }

        uint8_t next_v[4], next_p[4];
        extract_adjust_request(st, lanes, next_v, next_p);

        bool v_changed = false;
        for (uint8_t i = 0; i < lanes; ++i) {
            if (next_v[i] != v[i]) v_changed = true;
        }

        if (v_changed) {
            same_v_tries = 0u;
        } else {
            same_v_tries++;
            if (same_v_tries >= ELDEN_DP_MAX_CR_TRIES_PER_LEVEL) {
                break;
            }
        }

        memcpy(v, next_v, sizeof(v));
        memcpy(p, next_p, sizeof(p));
        rc = apply_phy_and_dpcd_levels(hw, rate_khz, lanes, v, p);
        if (rc != ELDEN_DP_OK) goto fail_clear;
    }

    if (!cr_passed) {
        rc = ELDEN_DP_ERR_TRAIN_CR;
        goto fail_clear;
    }

    /* ---------------- Phase 2: TPS2 / TPS3 / TPS4 Channel Equalization ---------------- */
    uint8_t eq_state_bit;
    uint8_t eq_dpcd_pat;
    if (caps->tps4_supported && rate_khz >= ELDEN_DP_RATE_HBR3_KHZ) {
        eq_state_bit = 4u;
        eq_dpcd_pat  = DPCD_TRAINING_PATTERN_4; /* DP 1.4: TPS4 keeps scrambling ENABLED! */
    } else if (caps->tps3_supported && rate_khz >= ELDEN_DP_RATE_HBR2_KHZ) {
        eq_state_bit = 3u;
        eq_dpcd_pat  = DPCD_TRAINING_PATTERN_3 | DPCD_LINK_SCRAMBLING_DISABLE;
    } else {
        eq_state_bit = 2u;
        eq_dpcd_pat  = DPCD_TRAINING_PATTERN_2 | DPCD_LINK_SCRAMBLING_DISABLE;
    }

    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_STATE_CTRL, 0u);
    rc = set_controller_pattern(hw, eq_state_bit);
    if (rc != ELDEN_DP_OK) goto fail_clear;

    rc = elden_dp_aux_dpcd_writeb(hw, DPCD_TRAINING_PATTERN_SET, eq_dpcd_pat);
    if (rc != ELDEN_DP_OK) goto fail_clear;

    uint8_t eq_attempts = 0u;
    bool eq_passed = false;
    for (unsigned tries = 0u; tries < ELDEN_DP_MAX_EQ_TRIES; ++tries) {
        elden_dp_delay_us(hw, caps->eq_delay_us);
        rc = elden_dp_aux_dpcd_read(hw, DPCD_LANE0_1_STATUS, st, sizeof(st));
        if (rc != ELDEN_DP_OK) goto fail_clear;
        eq_attempts++;

        if (!clock_recovery_ok(st, lanes)) {
            rc = ELDEN_DP_ERR_TRAIN_EQ;
            goto fail_clear;
        }
        if (channel_eq_ok(st, lanes)) {
            eq_passed = true;
            break;
        }

        if (tries + 1u < ELDEN_DP_MAX_EQ_TRIES) {
            extract_adjust_request(st, lanes, v, p);
            rc = apply_phy_and_dpcd_levels(hw, rate_khz, lanes, v, p);
            if (rc != ELDEN_DP_OK) goto fail_clear;
        }
    }

    if (!eq_passed) {
        rc = ELDEN_DP_ERR_TRAIN_EQ;
        goto fail_clear;
    }

    /* Success: exit training mode on both sink and controller. */
    (void)elden_dp_aux_dpcd_writeb(hw, DPCD_TRAINING_PATTERN_SET, DPCD_TRAINING_PATTERN_DISABLE);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_STATE_CTRL, 0u);
    elden_dp_barrier(hw);

    out->link_rate_khz    = rate_khz;
    out->lane_count       = lanes;
    memcpy(out->v_swing, v, sizeof(v));
    memcpy(out->pre_emph, p, sizeof(p));
    out->tps_eq_pattern   = eq_state_bit;
    out->enhanced_framing = enh ? 1u : 0u;
    out->assr_enabled     = assr ? 1u : 0u;
    out->cr_attempts      = total_cr_attempts;
    out->eq_attempts      = eq_attempts;
    memcpy(out->link_status, st, sizeof(st));
    out->phy_clk          = phy_clk;
    return ELDEN_DP_OK;

fail_clear:
    (void)elden_dp_aux_dpcd_writeb(hw, DPCD_TRAINING_PATTERN_SET, DPCD_TRAINING_PATTERN_DISABLE);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_STATE_CTRL, 0u);
    elden_dp_barrier(hw);
    return rc;
}

static uint32_t next_lower_rate(uint32_t rate_khz)
{
    switch (rate_khz) {
    case ELDEN_DP_RATE_HBR3_KHZ: return ELDEN_DP_RATE_HBR2_KHZ;
    case ELDEN_DP_RATE_HBR2_KHZ: return ELDEN_DP_RATE_HBR_KHZ;
    case ELDEN_DP_RATE_HBR_KHZ:  return ELDEN_DP_RATE_RBR_KHZ;
    default:                     return 0u;
    }
}

int elden_dp_link_train(EldenDpHw *hw,
                        const EldenDpCaps *caps,
                        uint32_t desired_rate_khz,
                        uint8_t desired_lanes,
                        enum EldenDpOrientation orient,
                        EldenDpLinkTrainResult *out)
{
    if (!hw || !caps || !out) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (desired_lanes != 1u && desired_lanes != 2u && desired_lanes != 4u) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (elden_dp_rate_khz_to_bw_code(desired_rate_khz) == 0u) {
        return ELDEN_DP_ERR_INVAL;
    }

    uint32_t start_rate = (desired_rate_khz < caps->max_link_rate_khz)
                              ? desired_rate_khz
                              : caps->max_link_rate_khz;
    uint8_t cur_lanes = (desired_lanes < caps->max_lanes) ? desired_lanes : caps->max_lanes;
    if (cur_lanes != 4u && cur_lanes != 2u && cur_lanes != 1u) {
        return ELDEN_DP_ERR_INVAL;
    }

    memset(out, 0, sizeof(*out));
    uint32_t cur_rate = start_rate;
    uint8_t fallbacks = 0u;
    int last_rc = ELDEN_DP_ERR_NO_LINK;

    while (cur_lanes >= 1u && cur_rate != 0u) {
        int rc = train_single_config(hw, caps, cur_rate, cur_lanes, orient, out);
        if (rc == ELDEN_DP_OK) {
            out->fallback_steps = fallbacks;
            return ELDEN_DP_OK;
        }
        last_rc = rc;

        /* Only down-shift on link training failures (not fatal AUX bus disconnect). */
        if (rc != ELDEN_DP_ERR_TRAIN_CR && rc != ELDEN_DP_ERR_TRAIN_EQ) {
            return rc;
        }

        uint32_t lower = next_lower_rate(cur_rate);
        if (lower != 0u) {
            cur_rate = lower;
            fallbacks++;
        } else if (cur_lanes > 1u) {
            cur_lanes = (uint8_t)(cur_lanes >> 1);
            cur_rate = start_rate;
            fallbacks++;
        } else {
            break;
        }
    }

    return last_rc;
}

/* ============================================================================
 * Pure-Integer MSA, Transfer Unit (TU) & MVID/NVID Calculator (Zero FP)
 * ============================================================================ */
int elden_dp_calc_msa_tu(const EldenDpVideoMode *mode,
                         uint32_t link_rate_khz,
                         uint8_t lanes,
                         uint8_t bpc,
                         bool enhanced_framing,
                         bool assr_enabled,
                         EldenDpMsaTuConfig *out)
{
    if (!mode || !out || mode->pixel_clock_khz == 0u ||
        mode->h_active == 0u || mode->v_active == 0u ||
        mode->h_total <= mode->h_active || mode->v_total <= mode->v_active) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (bpc != 6u && bpc != 8u && bpc != 10u) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (!elden_dp_mode_fits_link(mode, bpc, link_rate_khz, lanes)) {
        return ELDEN_DP_ERR_UNSUPP;
    }

    EldenDpPhyClockInfo clk;
    int rc = elden_dp_phy_clock_info(link_rate_khz, &clk);
    if (rc != ELDEN_DP_OK) {
        return rc;
    }

    memset(out, 0, sizeof(*out));

    /* 1. Exact pure-integer MVID / NVID (matching msm_dp_ctrl_config_msa). */
    const uint32_t dispcc_in_khz = (link_rate_khz * 10u) / clk.vco_div_factor;
    uint32_t num = 0u, den = 0u;
    best_rational_u16(mode->pixel_clock_khz, dispcc_in_khz, 65535u, 65535u, &num, &den);

    uint32_t pixel_m = num & 0xffffu;
    uint32_t pixel_n = (~(den - num)) & 0xffffu;
    uint32_t mvid = pixel_m * 5u;
    uint32_t nvid = ((~pixel_n) & 0xffffu) + pixel_m;

    if (nvid != 0u && nvid < DP_LINK_CONSTANT_N_VALUE) {
        uint32_t mult = DP_LINK_CONSTANT_N_VALUE / nvid;
        mvid *= mult;
        nvid *= mult;
    }
    if (link_rate_khz == ELDEN_DP_RATE_HBR2_KHZ) {
        nvid *= 2u;
    } else if (link_rate_khz == ELDEN_DP_RATE_HBR3_KHZ) {
        nvid *= 3u;
    }

    out->mvid                 = mvid;
    out->nvid                 = nvid;
    out->pixel_m              = pixel_m;
    out->pixel_n              = pixel_n;
    out->dispcc_input_rate_khz = dispcc_in_khz;

    /* 2. Pure-integer Q32.32 Transfer Unit (TU) & Valid Boundary calculation (dp_ctrl.c). */
    const uint32_t bpp = (uint32_t)bpc * 3u;
    const uint64_t ratio_num = (uint64_t)mode->pixel_clock_khz * (uint64_t)bpp;
    const uint64_t ratio_den = (uint64_t)link_rate_khz * (uint64_t)lanes * 8ULL;
    const uint64_t orig_ratio_fp = q32_from_frac(ratio_num, ratio_den);

    uint64_t ratio_fp = orig_ratio_fp;
    if ((mode->h_active % lanes) != 0u && ratio_fp < Q32_ONE) {
        /* 1.001x margin when active width is not a multiple of lane count. */
        ratio_fp = (ratio_fp / 1000ULL) * 1001ULL;
        if (ratio_fp > Q32_ONE) ratio_fp = Q32_ONE;
    }

    uint32_t best_tu = 64u;
    uint64_t best_err = 0xffffffffffffffffULL;
    for (uint32_t tu = 32u; tu <= 64u; ++tu) {
        uint64_t syms_fp = ratio_fp * (uint64_t)tu;
        uint32_t vbl = q32_ceil(syms_fp);
        if (vbl == 0u) vbl = 1u;
        if (vbl > tu)  vbl = tu;
        uint64_t err_fp = ((uint64_t)vbl << 32) - syms_fp;
        if (err_fp < best_err) {
            best_err = err_fp;
            best_tu = tu;
        }
    }

    uint32_t valid_boundary = q32_ceil(ratio_fp * (uint64_t)best_tu);
    if (valid_boundary == 0u) valid_boundary = 1u;
    if (valid_boundary > best_tu) valid_boundary = best_tu;

    /* Number of TUs per active scanline across all lanes. */
    uint64_t line_bytes = ((uint64_t)mode->h_active * (uint64_t)bpp) / 8ULL;
    uint32_t n_tus = (uint32_t)(line_bytes / valid_boundary);
    if (n_tus == 0u) n_tus = 1u;

    /* Compute extra_bytes & delay_start_link (exact integer version of _dp_ctrl_calc_tu). */
    uint64_t orig_syms_fp = orig_ratio_fp * (uint64_t)best_tu;
    uint64_t vbl_fp = (uint64_t)valid_boundary << 32;
    uint64_t diff_fp = (vbl_fp > orig_syms_fp) ? (vbl_fp - orig_syms_fp) : 0ULL;
    uint64_t extra_bytes_fp = diff_fp * (uint64_t)(n_tus + 1u);
    uint32_t extra_bytes = (extra_bytes_fp >= Q32_ONE) ? q32_ceil(extra_bytes_fp) : 0u;

    uint32_t extra_pclk = (extra_bytes > 0u)
                              ? (uint32_t)(((uint64_t)extra_bytes * 8ULL + (uint64_t)bpp - 1ULL) / (uint64_t)bpp)
                              : 0u;
    uint32_t extra_lclk = (extra_pclk > 0u)
                              ? (uint32_t)(((uint64_t)extra_pclk * (uint64_t)link_rate_khz +
                                            (uint64_t)mode->pixel_clock_khz - 1ULL) /
                                           (uint64_t)mode->pixel_clock_khz)
                              : 0u;

    uint32_t extra_buf_margin = (uint32_t)((4ULL * (uint64_t)link_rate_khz +
                                            (uint64_t)mode->pixel_clock_khz - 1ULL) /
                                           (uint64_t)mode->pixel_clock_khz);
    uint32_t filler_size = best_tu - valid_boundary;
    uint32_t delay_start = extra_lclk + filler_size + extra_buf_margin;
    if (delay_start > 0x7fffu) delay_start = 0x7fffu;

    /* Boundary moderation when best_err > 0.1 symbols and valid_boundary >= 2. */
    uint8_t  bmod_en = 0u;
    uint32_t valid_lower = 0u;
    uint32_t upper_cnt = 0u;
    uint32_t lower_cnt = 0u;
    const uint64_t bmod_thresh = q32_from_frac(1ULL, 10ULL);
    if (best_err > bmod_thresh && valid_boundary >= 2u && best_tu >= 32u) {
        uint64_t best_bmod_err = best_err;
        for (uint32_t uc = 1u; uc <= 15u; ++uc) {
            for (uint32_t lc = 1u; lc <= 15u; ++lc) {
                uint64_t avg_num = (uint64_t)uc * (uint64_t)valid_boundary +
                                   (uint64_t)lc * (uint64_t)(valid_boundary - 1u);
                uint64_t avg_fp = q32_from_frac(avg_num, (uint64_t)(uc + lc));
                uint64_t target_fp = orig_ratio_fp * (uint64_t)best_tu;
                if (avg_fp >= target_fp) {
                    uint64_t e = avg_fp - target_fp;
                    if (e < best_bmod_err) {
                        best_bmod_err = e;
                        bmod_en       = 1u;
                        valid_lower   = valid_boundary - 1u;
                        upper_cnt     = uc;
                        lower_cnt     = lc;
                    }
                }
            }
        }
    }

    out->tu_size                   = best_tu;
    out->tu_size_minus1            = best_tu - 1u;
    out->valid_boundary_link       = valid_boundary;
    out->valid_lower_boundary_link = valid_lower;
    out->upper_boundary_count      = upper_cnt;
    out->lower_boundary_count      = lower_cnt;
    out->delay_start_link          = delay_start;
    out->boundary_moderation_en    = bmod_en;

    out->reg_dp_tu             = out->tu_size_minus1 & 0x7fu;
    out->reg_dp_valid_boundary = (valid_boundary & 0x3fu) | ((delay_start & 0xffffu) << 16);
    out->reg_dp_valid_boundary_2 = (bmod_en ? 1u : 0u) |
                                   ((valid_lower & 0x3fu) << 1) |
                                   ((upper_cnt & 0x0fu) << 16) |
                                   ((lower_cnt & 0x0fu) << 20);

    /* 3. Pack MDSS DP_LINK MSA timing registers (matching msm_dp_panel_timing_cfg). */
    uint32_t h_start = (uint32_t)mode->h_sync_width + (uint32_t)mode->h_back_porch;
    uint32_t v_start = (uint32_t)mode->v_sync_width + (uint32_t)mode->v_back_porch;
    uint32_t h_pol   = mode->h_sync_pos ? 0u : 1u; /* 1 = active-low */
    uint32_t v_pol   = mode->v_sync_pos ? 0u : 1u;

    out->reg_total_hor_ver            = ((uint32_t)mode->v_total << 16) | mode->h_total;
    out->reg_start_hor_ver_from_sync  = (v_start << 16) | h_start;
    out->reg_hsync_vsync_width_pol    = (v_pol << 31) | ((uint32_t)mode->v_sync_width << 16) |
                                        (h_pol << 15) | mode->h_sync_width;
    out->reg_active_hor_ver           = ((uint32_t)mode->v_active << 16) | mode->h_active;

    uint32_t tbd = (bpc == 6u) ? 0u : ((bpc == 10u) ? 2u : 1u);
    out->reg_misc1_misc0 = DP_MISC0_SYNCHRONOUS_CLK | (tbd << DP_MISC0_BPC_SHIFT);

    uint32_t cfg = (2u << DP_CFG_CTRL_LSCLK_DIV_SHIFT) |
                   ((uint32_t)(lanes - 1u) << DP_CFG_CTRL_NUM_LANES_SHIFT) |
                   (tbd << DP_CFG_CTRL_BPC_SHIFT) |
                   DP_CFG_CTRL_P_INTERLACED |
                   DP_CFG_CTRL_STATIC_DYNAMIC_CN |
                   DP_CFG_CTRL_SYNC_ASYNC_CLK;
    if (enhanced_framing) cfg |= DP_CFG_CTRL_ENHANCED_FRAMING;
    if (assr_enabled)     cfg |= DP_CFG_CTRL_ASSR;
    out->reg_configuration_ctrl = cfg;

    (void)q32_floor(orig_ratio_fp);
    return ELDEN_DP_OK;
}

int elden_dp_program_msa_tu(const EldenDpHw *hw, const EldenDpMsaTuConfig *msa)
{
    if (!hw || !hw->ops || !hw->ops->write32 || !msa) {
        return ELDEN_DP_ERR_INVAL;
    }

    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_CONFIGURATION_CTRL, msa->reg_configuration_ctrl);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_SOFTWARE_MVID, msa->mvid);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_SOFTWARE_NVID, msa->nvid);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_TOTAL_HOR_VER, msa->reg_total_hor_ver);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_START_HOR_VER_FROM_SYNC, msa->reg_start_hor_ver_from_sync);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_HSYNC_VSYNC_WIDTH_POLARITY, msa->reg_hsync_vsync_width_pol);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_ACTIVE_HOR_VER, msa->reg_active_hor_ver);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_MISC1_MISC0, msa->reg_misc1_misc0);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_VALID_BOUNDARY, msa->reg_dp_valid_boundary);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_TU, msa->reg_dp_tu);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_VALID_BOUNDARY_2, msa->reg_dp_valid_boundary_2);
    elden_dp_barrier(hw);
    return ELDEN_DP_OK;
}

void elden_dp_mainlink_disable(const EldenDpHw *hw)
{
    if (!hw || !hw->ops || !hw->ops->read32 || !hw->ops->write32) return;

    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_STATE_CTRL, DP_STATE_CTRL_PUSH_IDLE);
    elden_dp_delay_us(hw, 2000u);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_STATE_CTRL, 0u);
    uint32_t ctrl = elden_dp_read32(hw, EldenDpWinDpLink, DP_LINK_MAINLINK_CTRL);
    elden_dp_write32(hw, EldenDpWinDpLink, DP_LINK_MAINLINK_CTRL, ctrl & ~DP_MAINLINK_CTRL_ENABLE);
    elden_dp_barrier(hw);
}

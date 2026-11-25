/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P MDSS DP AUX Channel Engine + I2C-over-AUX E-DDC Reader +
 * Pure-Integer EDID 1.4 / CTA-861 Parser.
 *
 * Register sequencing verified against Linux drivers/gpu/drm/msm/dp/dp_aux.c & dp_reg.h.
 * Pure freestanding C11; zero floating-point; zero mutable global state.
 */
#include "EldenDpAux.h"

#include <string.h>

#define DP_AUX_POLL_STEP_US     50u
#define DP_AUX_POLL_MAX_ITERS   500u   /* 25 ms bounded poll per AUX transaction */
#define DP_AUX_DEFER_BACKOFF_US 400u   /* DP 1.4 §2.11.2 AUX_DEFER retry spacing */

/* Standard DP AUX reply code in DP_AUX_STATUS bits [5:4]: 0=ACK, 1=NACK, 2=DEFER. */
#define DP_AUX_STATUS_REPLY_MASK  0x30u
#define DP_AUX_STATUS_REPLY_DEFER 0x20u

static void dp_aux_clear_phy_intrs(const EldenDpHw *hw)
{
    (void)elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_PHY_INT_STATUS);
    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_PHY_INT_CLEAR, 0x1fu);
    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_PHY_INT_CLEAR, 0x9fu);
    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_PHY_INT_CLEAR, 0x00u);
}

static void dp_aux_ack_ahb_intrs(const EldenDpHw *hw, uint32_t status_bits)
{
    uint32_t cur = elden_dp_read32(hw, EldenDpWinDpAhb, DP_AHB_INTR_STATUS);
    uint32_t masks = cur & (DP_INTR_STATUS1_ALL << DP_INTR_STATUS1_MASK_SHIFT);
    uint32_t ack = (status_bits & DP_INTR_STATUS1_ALL) << DP_INTR_STATUS1_ACK_SHIFT;
    elden_dp_write32(hw, EldenDpWinDpAhb, DP_AHB_INTR_STATUS, ack | masks);
}

void elden_dp_aux_reset(EldenDpHw *hw)
{
    if (!hw || !hw->ops || !hw->ops->read32 || !hw->ops->write32) return;

    uint32_t ctrl = elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_CTRL);
    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_CTRL, ctrl | DP_AUX_CTRL_RESET);
    elden_dp_delay_us(hw, 1000u);
    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_CTRL, ctrl & ~DP_AUX_CTRL_RESET);
    elden_dp_barrier(hw);
}

int elden_dp_aux_init(EldenDpHw *hw)
{
    if (!hw || !hw->ops || !hw->ops->read32 || !hw->ops->write32) {
        return ELDEN_DP_ERR_INVAL;
    }

    elden_dp_aux_reset(hw);
    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_TIMEOUT_COUNT, 0xffffu);
    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_LIMITS, 0xffffu);

    uint32_t ctrl = elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_CTRL);
    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_CTRL, ctrl | DP_AUX_CTRL_ENABLE);

    dp_aux_clear_phy_intrs(hw);
    dp_aux_ack_ahb_intrs(hw, DP_INTR_STATUS1_AUX_ALL);
    elden_dp_barrier(hw);
    return ELDEN_DP_OK;
}

void elden_dp_aux_disable(EldenDpHw *hw)
{
    if (!hw || !hw->ops || !hw->ops->read32 || !hw->ops->write32) return;

    uint32_t ctrl = elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_CTRL);
    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_CTRL, ctrl & ~DP_AUX_CTRL_ENABLE);
    elden_dp_barrier(hw);
}

uint32_t elden_dp_aux_read_hpd_state(const EldenDpHw *hw)
{
    if (!hw || !hw->ops || !hw->ops->read32) {
        return DP_HPD_STATE_DISCONNECTED;
    }
    uint32_t raw = elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_HPD_INT_STATUS);
    return (raw >> DP_HPD_STATE_STATUS_SHIFT) & DP_HPD_STATE_STATUS_MASK;
}

static int dp_aux_xfer_once(EldenDpHw *hw,
                            bool native,
                            bool is_read,
                            uint32_t addr,
                            uint8_t *buf,
                            uint32_t len,
                            bool no_send_addr,
                            bool no_send_stop)
{
    if (!hw || !hw->ops || !hw->ops->read32 || !hw->ops->write32) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (len == 0u || !buf) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (native && len > ELDEN_DP_AUX_MAX_CHUNK) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (!native && len > 124u) {
        return ELDEN_DP_ERR_INVAL;
    }

    uint8_t hdr[4];
    hdr[0] = (uint8_t)(((addr >> 16) & 0x0fu) | (is_read ? 0x10u : 0x00u));
    hdr[1] = (uint8_t)((addr >> 8) & 0xffu);
    hdr[2] = (uint8_t)(addr & 0xffu);
    hdr[3] = (uint8_t)((len - 1u) & 0xffu);

    const uint32_t tx_bytes = is_read ? 0u : len;
    for (uint32_t i = 0; i < tx_bytes + 4u; ++i) {
        uint32_t byte_val = (i < 4u) ? hdr[i] : buf[i - 4u];
        uint32_t reg = ((byte_val << DP_AUX_DATA_OFFSET) & DP_AUX_DATA_MASK) | DP_AUX_DATA_WRITE;
        if (i == 0u) {
            reg |= DP_AUX_DATA_INDEX_WRITE;
        }
        elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_DATA, reg);
    }

    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_TRANS_CTRL, 0u);
    dp_aux_clear_phy_intrs(hw);
    dp_aux_ack_ahb_intrs(hw, DP_INTR_STATUS1_AUX_ALL);

    uint32_t trans = DP_AUX_TRANS_CTRL_GO;
    if (!native) {
        trans |= DP_AUX_TRANS_CTRL_I2C;
        if (no_send_addr) trans |= DP_AUX_TRANS_CTRL_NO_SEND_ADDR;
        if (no_send_stop) trans |= DP_AUX_TRANS_CTRL_NO_SEND_STOP;
    }
    elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_TRANS_CTRL, trans);
    elden_dp_barrier(hw);
    hw->aux_xfers++;

    uint32_t isr = 0u;
    for (unsigned it = 0; it < DP_AUX_POLL_MAX_ITERS; ++it) {
        uint32_t raw = elden_dp_read32(hw, EldenDpWinDpAhb, DP_AHB_INTR_STATUS);
        isr = raw & DP_INTR_STATUS1_AUX_ALL;
        if (isr != 0u) {
            dp_aux_ack_ahb_intrs(hw, isr);
            break;
        }
        elden_dp_delay_us(hw, DP_AUX_POLL_STEP_US);
    }

    if (isr == 0u) {
        hw->aux_timeouts++;
        elden_dp_aux_reset(hw);
        return ELDEN_DP_ERR_TIMEOUT;
    }

    if (isr & DP_INTR_AUX_ERROR) {
        hw->aux_phy_errors++;
        dp_aux_clear_phy_intrs(hw);
        return ELDEN_DP_ERR_AUX;
    }
    if (isr & DP_INTR_TIMEOUT) {
        hw->aux_timeouts++;
        elden_dp_aux_reset(hw);
        return ELDEN_DP_ERR_TIMEOUT;
    }
    if (isr & DP_INTR_WRONG_ADDR) {
        hw->aux_nacks++;
        return ELDEN_DP_ERR_NACK;
    }
    if (isr & DP_INTR_NACK_DEFER) {
        uint32_t aux_st = elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_STATUS);
        if ((aux_st & DP_AUX_STATUS_REPLY_MASK) == DP_AUX_STATUS_REPLY_DEFER) {
            hw->aux_defers++;
            return ELDEN_DP_ERR_DEFER;
        }
        hw->aux_nacks++;
        return ELDEN_DP_ERR_NACK;
    }
    if (!native && (isr & DP_INTR_I2C_NACK)) {
        hw->aux_nacks++;
        return ELDEN_DP_ERR_NACK;
    }
    if (!native && (isr & DP_INTR_I2C_DEFER)) {
        if (isr & DP_INTR_AUX_XFER_DONE) {
            hw->aux_nacks++;
            return ELDEN_DP_ERR_NACK;
        }
        hw->aux_defers++;
        return ELDEN_DP_ERR_DEFER;
    }
    if (!(isr & DP_INTR_AUX_XFER_DONE)) {
        return ELDEN_DP_ERR_AUX;
    }

    if (is_read) {
        uint32_t tc = elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_TRANS_CTRL);
        elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_TRANS_CTRL, tc & ~DP_AUX_TRANS_CTRL_GO);
        elden_dp_write32(hw, EldenDpWinDpAux, DP_AUX_DATA, DP_AUX_DATA_INDEX_WRITE | DP_AUX_DATA_READ);

        /* MDSS DP AUX FIFO returns a dummy word on the first read (msm_dp_aux_cmd_fifo_rx). */
        (void)elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_DATA);
        for (uint32_t i = 0; i < len; ++i) {
            uint32_t word = elden_dp_read32(hw, EldenDpWinDpAux, DP_AUX_DATA);
            buf[i] = (uint8_t)((word >> DP_AUX_DATA_OFFSET) & 0xffu);
            uint32_t actual_i = (word >> DP_AUX_DATA_INDEX_OFFSET) & 0xffu;
            if (actual_i != i) {
                return ELDEN_DP_ERR_IO;
            }
        }
    }

    return ELDEN_DP_OK;
}

static int dp_aux_xfer_retry(EldenDpHw *hw,
                             bool native,
                             bool is_read,
                             uint32_t addr,
                             uint8_t *buf,
                             uint32_t len,
                             bool no_send_addr,
                             bool no_send_stop)
{
    int rc = ELDEN_DP_ERR_DEFER;
    for (unsigned attempt = 0; attempt <= ELDEN_DP_AUX_MAX_DEFER_RETRIES; ++attempt) {
        rc = dp_aux_xfer_once(hw, native, is_read, addr, buf, len, no_send_addr, no_send_stop);
        if (rc != ELDEN_DP_ERR_DEFER) {
            return rc;
        }
        elden_dp_delay_us(hw, DP_AUX_DEFER_BACKOFF_US);
    }
    return ELDEN_DP_ERR_DEFER;
}

int elden_dp_aux_dpcd_read(EldenDpHw *hw, uint32_t dpcd_addr, uint8_t *buf, size_t len)
{
    if (!hw || !buf || len == 0u || dpcd_addr > 0xfffffu) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (len > (size_t)(0x100000u - dpcd_addr)) {
        return ELDEN_DP_ERR_INVAL;
    }

    size_t done = 0u;
    while (done < len) {
        uint32_t chunk = (uint32_t)((len - done > ELDEN_DP_AUX_MAX_CHUNK) ? ELDEN_DP_AUX_MAX_CHUNK : (len - done));
        int rc = dp_aux_xfer_retry(hw, true, true, dpcd_addr + (uint32_t)done,
                                   buf + done, chunk, false, false);
        if (rc != ELDEN_DP_OK) {
            return rc;
        }
        done += chunk;
    }
    return ELDEN_DP_OK;
}

int elden_dp_aux_dpcd_write(EldenDpHw *hw, uint32_t dpcd_addr, const uint8_t *buf, size_t len)
{
    if (!hw || !buf || len == 0u || dpcd_addr > 0xfffffu) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (len > (size_t)(0x100000u - dpcd_addr)) {
        return ELDEN_DP_ERR_INVAL;
    }

    uint8_t tmp[ELDEN_DP_AUX_MAX_CHUNK];
    size_t done = 0u;
    while (done < len) {
        uint32_t chunk = (uint32_t)((len - done > ELDEN_DP_AUX_MAX_CHUNK) ? ELDEN_DP_AUX_MAX_CHUNK : (len - done));
        memcpy(tmp, buf + done, chunk);
        int rc = dp_aux_xfer_retry(hw, true, false, dpcd_addr + (uint32_t)done,
                                   tmp, chunk, false, false);
        if (rc != ELDEN_DP_OK) {
            return rc;
        }
        done += chunk;
    }
    return ELDEN_DP_OK;
}

int elden_dp_aux_dpcd_readb(EldenDpHw *hw, uint32_t dpcd_addr, uint8_t *val)
{
    if (!val) return ELDEN_DP_ERR_INVAL;
    return elden_dp_aux_dpcd_read(hw, dpcd_addr, val, 1u);
}

int elden_dp_aux_dpcd_writeb(EldenDpHw *hw, uint32_t dpcd_addr, uint8_t val)
{
    return elden_dp_aux_dpcd_write(hw, dpcd_addr, &val, 1u);
}

/* ============================================================================
 * I2C-over-AUX E-DDC EDID Reader (0x30 segment pointer + 0x50 EDID offset)
 * ============================================================================ */
int elden_dp_aux_read_edid_block(EldenDpHw *hw, uint8_t block_idx, uint8_t out128[ELDEN_DP_EDID_BLOCK_BYTES])
{
    if (!hw || !out128 || block_idx >= 128u) {
        return ELDEN_DP_ERR_INVAL;
    }

    const uint8_t segment = (uint8_t)(block_idx >> 1);
    const uint8_t base_off = (uint8_t)((block_idx & 1u) ? 128u : 0u);

    for (uint32_t pos = 0u; pos < ELDEN_DP_EDID_BLOCK_BYTES; pos += ELDEN_DP_AUX_MAX_CHUNK) {
        /* Set E-DDC segment pointer for blocks >= 2 before each chunk (matching dp_aux.c helper). */
        if (segment != 0u) {
            uint8_t seg = segment;
            int rc = dp_aux_xfer_retry(hw, false, false, ELDEN_DP_EDDC_SEG_I2C_ADDR,
                                       &seg, 1u, true, true);
            if (rc != ELDEN_DP_OK) {
                return rc;
            }
        }

        uint8_t off = (uint8_t)(base_off + pos);
        int rc = dp_aux_xfer_retry(hw, false, false, ELDEN_DP_EDID_I2C_ADDR,
                                   &off, 1u, true, true);
        if (rc != ELDEN_DP_OK) {
            return rc;
        }

        bool last_chunk = (pos + ELDEN_DP_AUX_MAX_CHUNK >= ELDEN_DP_EDID_BLOCK_BYTES);
        rc = dp_aux_xfer_retry(hw, false, true, ELDEN_DP_EDID_I2C_ADDR,
                               out128 + pos, ELDEN_DP_AUX_MAX_CHUNK,
                               true, !last_chunk);
        if (rc != ELDEN_DP_OK) {
            return rc;
        }
    }

    return ELDEN_DP_OK;
}

bool elden_dp_edid_checksum_ok(const uint8_t block[ELDEN_DP_EDID_BLOCK_BYTES])
{
    if (!block) return false;
    uint32_t sum = 0u;
    for (uint32_t i = 0; i < ELDEN_DP_EDID_BLOCK_BYTES; ++i) {
        sum += block[i];
    }
    return (sum & 0xffu) == 0u;
}

int elden_dp_aux_read_edid(EldenDpHw *hw,
                           uint8_t *out_buf,
                           uint8_t max_blocks,
                           uint8_t *out_blocks_read)
{
    if (!hw || !out_buf || max_blocks == 0u || !out_blocks_read) {
        return ELDEN_DP_ERR_INVAL;
    }
    if (max_blocks > ELDEN_DP_EDID_MAX_BLOCKS) {
        max_blocks = ELDEN_DP_EDID_MAX_BLOCKS;
    }

    *out_blocks_read = 0u;
    int rc = elden_dp_aux_read_edid_block(hw, 0u, out_buf);
    if (rc != ELDEN_DP_OK) {
        return rc;
    }

    static const uint8_t kEdidHdr[8] = { 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u };
    if (memcmp(out_buf, kEdidHdr, sizeof(kEdidHdr)) != 0 || !elden_dp_edid_checksum_ok(out_buf)) {
        return ELDEN_DP_ERR_BAD_EDID;
    }

    uint8_t total = (uint8_t)(1u + out_buf[126]);
    if (total > max_blocks) {
        total = max_blocks;
    }
    *out_blocks_read = 1u;

    for (uint8_t blk = 1u; blk < total; ++blk) {
        uint8_t *dst = out_buf + (size_t)blk * ELDEN_DP_EDID_BLOCK_BYTES;
        rc = elden_dp_aux_read_edid_block(hw, blk, dst);
        if (rc != ELDEN_DP_OK) {
            return rc;
        }
        if (!elden_dp_edid_checksum_ok(dst)) {
            return ELDEN_DP_ERR_BAD_EDID;
        }
        *out_blocks_read = (uint8_t)(blk + 1u);
    }

    return ELDEN_DP_OK;
}

/* ============================================================================
 * Pure-Integer EDID 1.4 + CTA-861 Parser (Zero Floating-Point)
 * ============================================================================ */
static bool parse_dtd(const uint8_t d[18], EldenDpVideoMode *m)
{
    uint32_t pclk_10khz = (uint32_t)d[0] | ((uint32_t)d[1] << 8);
    if (pclk_10khz == 0u) {
        return false; /* Monitor descriptor, not a Detailed Timing Descriptor */
    }

    uint16_t h_active = (uint16_t)((uint32_t)d[2] | (((uint32_t)(d[4] >> 4) & 0x0fu) << 8));
    uint16_t h_blank  = (uint16_t)((uint32_t)d[3] | (((uint32_t)d[4] & 0x0fu) << 8));
    uint16_t v_active = (uint16_t)((uint32_t)d[5] | (((uint32_t)(d[7] >> 4) & 0x0fu) << 8));
    uint16_t v_blank  = (uint16_t)((uint32_t)d[6] | (((uint32_t)d[7] & 0x0fu) << 8));

    uint16_t h_fp     = (uint16_t)((uint32_t)d[8]  | (((uint32_t)(d[11] >> 6) & 0x03u) << 8));
    uint16_t h_sync   = (uint16_t)((uint32_t)d[9]  | (((uint32_t)(d[11] >> 4) & 0x03u) << 8));
    uint16_t v_fp     = (uint16_t)(((uint32_t)(d[10] >> 4) & 0x0fu) | (((uint32_t)(d[11] >> 2) & 0x03u) << 4));
    uint16_t v_sync   = (uint16_t)(((uint32_t)d[10] & 0x0fu)        | (((uint32_t)d[11] & 0x03u) << 4));

    if (h_active == 0u || v_active == 0u || h_blank == 0u || v_blank == 0u) {
        return false;
    }
    if ((uint32_t)h_fp + (uint32_t)h_sync > (uint32_t)h_blank ||
        (uint32_t)v_fp + (uint32_t)v_sync > (uint32_t)v_blank) {
        return false;
    }

    uint16_t h_total = (uint16_t)(h_active + h_blank);
    uint16_t v_total = (uint16_t)(v_active + v_blank);
    uint64_t total_px = (uint64_t)h_total * (uint64_t)v_total;
    if (total_px == 0ULL) {
        return false;
    }

    uint32_t pclk_khz = pclk_10khz * 10u;
    uint64_t refresh_mhz = ((uint64_t)pclk_khz * 1000000ULL + (total_px / 2ULL)) / total_px;

    memset(m, 0, sizeof(*m));
    m->pixel_clock_khz = pclk_khz;
    m->h_active        = h_active;
    m->h_blank         = h_blank;
    m->h_front_porch   = h_fp;
    m->h_sync_width    = h_sync;
    m->h_back_porch    = (uint16_t)(h_blank - h_fp - h_sync);
    m->h_total         = h_total;
    m->v_active        = v_active;
    m->v_blank         = v_blank;
    m->v_front_porch   = v_fp;
    m->v_sync_width    = v_sync;
    m->v_back_porch    = (uint16_t)(v_blank - v_fp - v_sync);
    m->v_total         = v_total;
    m->refresh_mhz     = (uint32_t)refresh_mhz;
    m->refresh_hz      = (uint16_t)((refresh_mhz + 500ULL) / 1000ULL);
    m->interlaced      = (d[17] & 0x80u) ? 1u : 0u;
    /* Digital separate sync (bits [4:3] == 3): bit 1 = H polarity, bit 2 = V polarity */
    if ((d[17] & 0x18u) == 0x18u) {
        m->h_sync_pos = (d[17] & 0x02u) ? 1u : 0u;
        m->v_sync_pos = (d[17] & 0x04u) ? 1u : 0u;
    } else {
        m->h_sync_pos = 1u;
        m->v_sync_pos = 1u;
    }
    return true;
}

static uint16_t u16_abs_diff(uint16_t a, uint16_t b)
{
    return (a >= b) ? (uint16_t)(a - b) : (uint16_t)(b - a);
}

static void parse_cta_extension(const uint8_t ext[ELDEN_DP_EDID_BLOCK_BYTES], EldenDpEdidInfo *info)
{
    if (ext[0] != 0x02u) {
        return; /* Not a CTA-861 extension block */
    }
    info->cta_present = 1u;
    if (ext[1] > info->cta_revision) {
        info->cta_revision = ext[1];
    }

    uint8_t dtd_start = ext[2];
    if (ext[1] >= 2u) {
        if (ext[3] & 0x40u) info->basic_audio = 1u;
        if (ext[3] & 0x20u) info->ycbcr444    = 1u;
        if (ext[3] & 0x10u) info->ycbcr422    = 1u;
    }

    /* Parse CTA Data Block Collection [4 .. dtd_start) */
    if (ext[1] >= 3u && dtd_start > 4u && dtd_start <= 127u) {
        uint8_t pos = 4u;
        while (pos < dtd_start) {
            uint8_t hdr = ext[pos];
            uint8_t tag = (uint8_t)((hdr >> 5) & 0x07u);
            uint8_t len = (uint8_t)(hdr & 0x1fu);
            if ((uint32_t)pos + 1u + (uint32_t)len > (uint32_t)dtd_start) {
                break; /* Malformed data block length */
            }
            const uint8_t *payload = ext + pos + 1u;

            if (tag == 2u) {
                /* Video Data Block: Short Video Descriptors (VICs) */
                for (uint8_t i = 0; i < len && info->vic_count < ELDEN_DP_EDID_MAX_VICS; ++i) {
                    uint8_t svd = payload[i];
                    uint8_t vic = (svd <= 127u) ? (svd & 0x7fu) : ((svd >= 193u) ? svd : (svd & 0x7fu));
                    if (vic != 0u) {
                        info->vics[info->vic_count++] = vic;
                    }
                }
            } else if (tag == 7u && len >= 1u) {
                /* Extended Tag Data Block */
                uint8_t ext_tag = payload[0];
                if (ext_tag == 0x05u && len >= 3u) {
                    /* Colorimetry Data Block (CTA-861-G/H) */
                    uint8_t b0 = payload[1];
                    uint8_t b1 = payload[2];
                    if (b0 & 0x40u) info->color_flags |= ELDEN_EDID_COLOR_BT2020_YCC;
                    if (b0 & 0x80u) info->color_flags |= ELDEN_EDID_COLOR_BT2020_RGB;
                    if (b1 & 0x80u) info->color_flags |= (ELDEN_EDID_COLOR_DCI_P3_CTA | ELDEN_EDID_COLOR_DISPLAY_P3);
                } else if (ext_tag == 0x06u && len >= 3u) {
                    /* HDR Static Metadata Data Block (CTA-861-G) */
                    info->hdr_present      = 1u;
                    info->hdr_eotf_mask    = (uint8_t)(payload[1] & 0x0fu);
                    info->hdr_sm_type_mask = payload[2];
                    if (len >= 4u) info->hdr_max_luminance = payload[3];
                    if (len >= 5u) info->hdr_max_frame_avg = payload[4];
                    if (len >= 6u) info->hdr_min_luminance = payload[5];
                }
            }

            pos = (uint8_t)(pos + 1u + len);
        }
    }

    /* Parse Detailed Timing Descriptors inside CTA-861 extension [dtd_start .. 127) */
    if (dtd_start >= 4u && dtd_start + 18u <= 127u) {
        for (uint8_t off = dtd_start; off + 18u <= 127u && info->mode_count < ELDEN_DP_EDID_MAX_MODES; off = (uint8_t)(off + 18u)) {
            EldenDpVideoMode mode;
            if (parse_dtd(ext + off, &mode)) {
                info->modes[info->mode_count++] = mode;
            }
        }
    }
}

int elden_dp_edid_parse(const uint8_t *raw, size_t len, EldenDpEdidInfo *out)
{
    if (!raw || !out || len < ELDEN_DP_EDID_BLOCK_BYTES || (len % ELDEN_DP_EDID_BLOCK_BYTES) != 0u) {
        return ELDEN_DP_ERR_INVAL;
    }

    static const uint8_t kEdidHdr[8] = { 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u };
    if (memcmp(raw, kEdidHdr, sizeof(kEdidHdr)) != 0 || !elden_dp_edid_checksum_ok(raw)) {
        return ELDEN_DP_ERR_BAD_EDID;
    }

    memset(out, 0, sizeof(*out));

    /* PNP 3-letter manufacturer ID (big-endian 16-bit packed 5-bit letters A=1..Z=26) */
    uint16_t mfg = ((uint16_t)raw[8] << 8) | raw[9];
    out->manufacturer[0] = (char)('@' + ((mfg >> 10) & 0x1fu));
    out->manufacturer[1] = (char)('@' + ((mfg >> 5)  & 0x1fu));
    out->manufacturer[2] = (char)('@' + (mfg & 0x1fu));
    out->manufacturer[3] = '\0';

    out->product_code  = (uint16_t)((uint32_t)raw[10] | ((uint32_t)raw[11] << 8));
    out->serial_number = (uint32_t)raw[12] | ((uint32_t)raw[13] << 8) |
                         ((uint32_t)raw[14] << 16) | ((uint32_t)raw[15] << 24);
    out->mfg_week      = raw[16];
    out->mfg_year      = (uint16_t)(1990u + raw[17]);
    out->edid_version  = raw[18];
    out->edid_revision = raw[19];

    out->digital_input = (raw[20] & 0x80u) ? 1u : 0u;
    if (out->digital_input && (out->edid_version > 1u || (out->edid_version == 1u && out->edid_revision >= 4u))) {
        static const uint8_t kBpcMap[8] = { 0u, 6u, 8u, 10u, 12u, 14u, 16u, 0u };
        out->color_bit_depth = kBpcMap[(raw[20] >> 4) & 0x07u];
    } else if (out->digital_input) {
        out->color_bit_depth = 8u;
    }

    out->width_cm         = raw[21];
    out->height_cm        = raw[22];
    out->extension_blocks = raw[126];

    /* 10-bit CIE 1931 chromaticity coordinates (edid[25..34]) */
    out->red_x   = (uint16_t)(((uint32_t)raw[27] << 2) | ((raw[25] >> 6) & 0x03u));
    out->red_y   = (uint16_t)(((uint32_t)raw[28] << 2) | ((raw[25] >> 4) & 0x03u));
    out->green_x = (uint16_t)(((uint32_t)raw[29] << 2) | ((raw[25] >> 2) & 0x03u));
    out->green_y = (uint16_t)(((uint32_t)raw[30] << 2) | (raw[25] & 0x03u));
    out->blue_x  = (uint16_t)(((uint32_t)raw[31] << 2) | ((raw[26] >> 6) & 0x03u));
    out->blue_y  = (uint16_t)(((uint32_t)raw[32] << 2) | ((raw[26] >> 4) & 0x03u));
    out->white_x = (uint16_t)(((uint32_t)raw[33] << 2) | ((raw[26] >> 2) & 0x03u));
    out->white_y = (uint16_t)(((uint32_t)raw[34] << 2) | (raw[26] & 0x03u));

    /* Display P3 / DCI-P3 CIE chromaticity match (tolerance ±20 / 1024 ~= ±0.0195):
     * Red (0.680,0.320)->(696,328), Green (0.265,0.690)->(271,707), Blue (0.150,0.060)->(154,61). */
    if (u16_abs_diff(out->red_x, 696u) <= 20u && u16_abs_diff(out->red_y, 328u) <= 20u &&
        u16_abs_diff(out->green_x, 271u) <= 20u && u16_abs_diff(out->green_y, 707u) <= 20u &&
        u16_abs_diff(out->blue_x, 154u) <= 20u && u16_abs_diff(out->blue_y, 61u) <= 20u) {
        out->color_flags |= (ELDEN_EDID_COLOR_DCI_P3_CIE | ELDEN_EDID_COLOR_DISPLAY_P3);
    }

    /* Four 18-byte descriptors in base block [54..125] */
    for (uint32_t idx = 0u; idx < 4u; ++idx) {
        const uint8_t *d = raw + 54u + idx * 18u;
        if (d[0] != 0u || d[1] != 0u) {
            if (out->mode_count < ELDEN_DP_EDID_MAX_MODES) {
                EldenDpVideoMode mode;
                if (parse_dtd(d, &mode)) {
                    out->modes[out->mode_count++] = mode;
                }
            }
        } else if (d[2] == 0u && d[3] == 0xfcu) {
            /* Monitor Name descriptor (ASCII terminated by 0x0a, space-padded) */
            size_t nlen = 0u;
            for (size_t c = 0u; c < 13u; ++c) {
                uint8_t ch = d[5u + c];
                if (ch == 0x0au || ch == 0x00u) break;
                out->monitor_name[nlen++] = (char)((ch >= 0x20u && ch < 0x7fu) ? ch : ' ');
            }
            while (nlen > 0u && out->monitor_name[nlen - 1u] == ' ') {
                --nlen;
            }
            out->monitor_name[nlen] = '\0';
        } else if (d[2] == 0u && d[3] == 0xfdu) {
            /* Display Range Limits descriptor */
            out->min_v_hz     = d[5];
            out->max_v_hz     = d[6];
            out->max_pclk_mhz = (uint16_t)((uint32_t)d[9] * 10u);
        }
    }

    out->blocks_parsed = 1u;
    size_t avail_blocks = len / ELDEN_DP_EDID_BLOCK_BYTES;
    size_t want_blocks  = (size_t)1u + (size_t)out->extension_blocks;
    if (want_blocks > avail_blocks) {
        want_blocks = avail_blocks;
    }

    for (size_t blk = 1u; blk < want_blocks; ++blk) {
        const uint8_t *ext = raw + blk * ELDEN_DP_EDID_BLOCK_BYTES;
        if (!elden_dp_edid_checksum_ok(ext)) {
            return ELDEN_DP_ERR_BAD_EDID;
        }
        parse_cta_extension(ext, out);
        out->blocks_parsed = (uint8_t)(blk + 1u);
    }

    out->preferred_mode_idx = 0u;
    return ELDEN_DP_OK;
}

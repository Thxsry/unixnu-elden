/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11 SDHCI v4 + Qualcomm SDHC v5 (SM8750P sdhc_2) controller & SD 2.0/3.0 protocol driver. */
#include "EldenSdhciCore.h"

#define CMD_POLL_LOOPS      200000u  /* ~200 ms @ 1 us */
#define DATA_POLL_LOOPS     500000u  /* ~500 ms @ 1 us */
#define RESET_POLL_LOOPS    10000u   /* ~100 ms @ 10 us */
#define PWRCTL_POLL_LOOPS   5000u    /* ~50 ms @ 10 us */
#define ACMD41_MAX_RETRIES  200u     /* up to 2 s @ 10 ms */
#define CARD_READY_RETRIES  500u     /* up to 500 ms @ 1 ms */
#define MAX_XFER_BLOCKS     128u     /* 64 KiB max chunk per command */

static void mem_zero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) p[i] = 0u;
}

static inline uint8_t  rd8 (const EldenSdhci *sd, uint32_t r) { return sd->io.read8(sd->io.ctx, r); }
static inline uint16_t rd16(const EldenSdhci *sd, uint32_t r) { return sd->io.read16(sd->io.ctx, r); }
static inline uint32_t rd32(const EldenSdhci *sd, uint32_t r) { return sd->io.read32(sd->io.ctx, r); }
static inline void     wr8 (const EldenSdhci *sd, uint32_t r, uint8_t  v) { sd->io.write8(sd->io.ctx, r, v); }
static inline void     wr16(const EldenSdhci *sd, uint32_t r, uint16_t v) { sd->io.write16(sd->io.ctx, r, v); }
static inline void     wr32(const EldenSdhci *sd, uint32_t r, uint32_t v) { sd->io.write32(sd->io.ctx, r, v); }
static inline void     udelay(const EldenSdhci *sd, uint32_t us) { sd->io.delay_us(sd->io.ctx, us); }

static uint32_t read_le32_unaligned(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_le32_unaligned(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

/* ---------------- Qualcomm PWRCTL handshake (mandatory on SM8750 SDCC v5) ---------------- */
/* Writes to SDHCI_POWER_CONTROL, SDHCI_SOFTWARE_RESET(ALL while powered), or SDHCI_HOST_CONTROL2
 * raise bits in QCOM_SDHC_PWRCTL_STATUS. Software must clear them in PWRCTL_CLEAR (polling until
 * STATUS == 0), apply the requested rail/pad change, and write BUS_SUCCESS / IO_SUCCESS to
 * PWRCTL_CTL, otherwise the SDHCI hardware stalls subsequent power writes. */
static int qcom_handle_pwrctl(EldenSdhci *sd, uint32_t expected_mask, bool mandatory)
{
    uint32_t status = 0u;
    for (uint32_t i = 0u; i < PWRCTL_POLL_LOOPS; ++i) {
        status = rd32(sd, QCOM_SDHC_PWRCTL_STATUS) & QCOM_PWRCTL_INT_MASK;
        if (status != 0u) break;
        if (!mandatory && i >= 10u) return ELDEN_SD_OK;
        udelay(sd, 10u);
    }
    if (status == 0u) {
        return mandatory ? ELDEN_SD_ETIMEDOUT : ELDEN_SD_OK;
    }

    /* Clear latched status bits and wait for hardware to release PWRCTL_STATUS. */
    bool cleared = false;
    for (uint32_t retry = 0u; retry < 100u; ++retry) {
        wr32(sd, QCOM_SDHC_PWRCTL_CLEAR, status);
        udelay(sd, 10u);
        if ((rd32(sd, QCOM_SDHC_PWRCTL_STATUS) & status) == 0u) {
            cleared = true;
            break;
        }
    }
    if (!cleared) return ELDEN_SD_ETIMEDOUT;

    uint32_t ack = 0u;
    int rail_rc = ELDEN_SD_OK;
    if (status & QCOM_PWRCTL_BUS_ON) {
        if (sd->io.set_power && !sd->rails_on) {
            rail_rc = sd->io.set_power(sd->io.ctx, true, 2960u, 2960u);
            if (rail_rc == ELDEN_SD_OK) sd->rails_on = true;
        }
        if (rail_rc == ELDEN_SD_OK && sd->io.set_pins) {
            rail_rc = sd->io.set_pins(sd->io.ctx, true);
        }
        ack |= (rail_rc == ELDEN_SD_OK) ? QCOM_PWRCTL_BUS_SUCCESS : QCOM_PWRCTL_BUS_FAIL;
    } else if (status & QCOM_PWRCTL_BUS_OFF) {
        if (sd->io.set_pins) (void)sd->io.set_pins(sd->io.ctx, false);
        if (sd->io.set_power && sd->rails_on) {
            rail_rc = sd->io.set_power(sd->io.ctx, false, 0u, 0u);
            sd->rails_on = false;
        }
        ack |= (rail_rc == ELDEN_SD_OK) ? QCOM_PWRCTL_BUS_SUCCESS : QCOM_PWRCTL_BUS_FAIL;
    }

    if (status & (QCOM_PWRCTL_IO_HIGH | QCOM_PWRCTL_IO_LOW)) {
        uint32_t vspec = rd32(sd, QCOM_SDHC_VENDOR_SPEC);
        vspec |= QCOM_VSPEC_IO_PAD_SWITCH_EN;
        if (status & QCOM_PWRCTL_IO_LOW) vspec |= QCOM_VSPEC_IO_PAD_SWITCH;
        else vspec &= ~QCOM_VSPEC_IO_PAD_SWITCH;
        wr32(sd, QCOM_SDHC_VENDOR_SPEC, vspec);
        ack |= QCOM_PWRCTL_IO_SUCCESS;
    }

    if (ack == 0u && expected_mask != 0u) {
        ack = QCOM_PWRCTL_BUS_SUCCESS;
    }
    wr32(sd, QCOM_SDHC_PWRCTL_CTL, ack);
    sd->stats.pwrctl_acks++;
    return rail_rc;
}

static int sdhci_sw_reset(EldenSdhci *sd, uint8_t mask)
{
    bool was_powered = ((rd8(sd, SDHCI_POWER_CONTROL) & SDHCI_POWER_ON) != 0u);
    wr8(sd, SDHCI_SOFTWARE_RESET, mask);
    if ((mask & SDHCI_RESET_ALL) && was_powered) {
        (void)qcom_handle_pwrctl(sd, QCOM_PWRCTL_BUS_OFF, false);
    }
    for (uint32_t i = 0u; i < RESET_POLL_LOOPS; ++i) {
        if ((rd8(sd, SDHCI_SOFTWARE_RESET) & mask) == 0u) return ELDEN_SD_OK;
        udelay(sd, 10u);
    }
    sd->stats.timeouts++;
    return ELDEN_SD_ETIMEDOUT;
}

/* MSM SDHC drives card clock directly from GCC RCG2 (internal SDHCI divider stays 0). */
static int sdhci_set_bus_clock(EldenSdhci *sd, uint32_t hz)
{
    wr16(sd, SDHCI_CLOCK_CONTROL, 0u);
    if (hz == 0u) {
        sd->card.clock_hz = 0u;
        return ELDEN_SD_OK;
    }
    if (sd->cfg.max_freq_hz && hz > sd->cfg.max_freq_hz) {
        hz = sd->cfg.max_freq_hz;
    }

    /* Select default free-running MCLK in VENDOR_SPEC before changing GCC rate (sdhci-msm.c). */
    uint32_t vspec = rd32(sd, QCOM_SDHC_VENDOR_SPEC);
    vspec &= ~(QCOM_VSPEC_MCLK_SEL_MASK | QCOM_VSPEC_SELECT_IN_EN | QCOM_VSPEC_SELECT_IN_MASK);
    vspec |= QCOM_VSPEC_MCLK_SEL_DFLT;
    wr32(sd, QCOM_SDHC_VENDOR_SPEC, vspec);

    if (sd->io.set_clock_hz) {
        int rc = sd->io.set_clock_hz(sd->io.ctx, hz);
        if (rc != ELDEN_SD_OK) return rc;
    }

    wr16(sd, SDHCI_CLOCK_CONTROL, SDHCI_CLOCK_INT_EN);
    bool stable = false;
    for (uint32_t i = 0u; i < 2000u; ++i) {
        if (rd16(sd, SDHCI_CLOCK_CONTROL) & SDHCI_CLOCK_INT_STABLE) {
            stable = true;
            break;
        }
        udelay(sd, 10u);
    }
    if (!stable) {
        sd->stats.timeouts++;
        return ELDEN_SD_ETIMEDOUT;
    }

    wr16(sd, SDHCI_CLOCK_CONTROL, (uint16_t)(SDHCI_CLOCK_INT_EN | SDHCI_CLOCK_CARD_EN));
    sd->card.clock_hz = hz;
    udelay(sd, 50u);
    return ELDEN_SD_OK;
}

static int sdhci_set_bus_power(EldenSdhci *sd, bool on)
{
    if (on) {
        uint8_t pwr = (sd->caps0 & SDHCI_CAP0_VDD_300) ? (uint8_t)(SDHCI_POWER_300 | SDHCI_POWER_ON)
                                                       : (uint8_t)(SDHCI_POWER_330 | SDHCI_POWER_ON);
        wr8(sd, SDHCI_POWER_CONTROL, pwr);
        int rc = qcom_handle_pwrctl(sd, QCOM_PWRCTL_BUS_ON, false);
        if (rc != ELDEN_SD_OK) return rc;
        /* Ensure rails & pads are active even if controller did not raise PWRCTL_STATUS. */
        if (sd->io.set_power && !sd->rails_on) {
            rc = sd->io.set_power(sd->io.ctx, true, 2960u, 2960u);
            if (rc != ELDEN_SD_OK) return rc;
            sd->rails_on = true;
        }
        if (sd->io.set_pins) {
            rc = sd->io.set_pins(sd->io.ctx, true);
            if (rc != ELDEN_SD_OK) return rc;
        }
        /* Clear IO_PAD_PWR_SWITCH for 3.0 V signaling. */
        uint32_t vspec = rd32(sd, QCOM_SDHC_VENDOR_SPEC);
        vspec |= QCOM_VSPEC_IO_PAD_SWITCH_EN;
        vspec &= ~QCOM_VSPEC_IO_PAD_SWITCH;
        wr32(sd, QCOM_SDHC_VENDOR_SPEC, vspec);
        udelay(sd, 1000u);
        return ELDEN_SD_OK;
    } else {
        wr8(sd, SDHCI_POWER_CONTROL, 0u);
        (void)qcom_handle_pwrctl(sd, QCOM_PWRCTL_BUS_OFF, false);
        if (sd->io.set_pins) (void)sd->io.set_pins(sd->io.ctx, false);
        if (sd->io.set_power && sd->rails_on) {
            (void)sd->io.set_power(sd->io.ctx, false, 0u, 0u);
            sd->rails_on = false;
        }
        return ELDEN_SD_OK;
    }
}

static int sdhci_wait_inhibit_clear(EldenSdhci *sd, uint32_t mask)
{
    for (uint32_t i = 0u; i < CMD_POLL_LOOPS; ++i) {
        if ((rd32(sd, SDHCI_PRESENT_STATE) & mask) == 0u) return ELDEN_SD_OK;
        udelay(sd, 1u);
    }
    sd->stats.timeouts++;
    return ELDEN_SD_ETIMEDOUT;
}

static void sdhci_recover_lines(EldenSdhci *sd, bool reset_cmd, bool reset_dat)
{
    uint8_t mask = 0u;
    if (reset_cmd) mask |= SDHCI_RESET_CMD;
    if (reset_dat) mask |= SDHCI_RESET_DATA;
    if (mask) {
        (void)sdhci_sw_reset(sd, mask);
        sd->stats.recoveries++;
    }
    wr32(sd, SDHCI_INT_STATUS, 0xFFFFFFFFu);
}

static int classify_int_error(EldenSdhci *sd, uint32_t st, bool is_data)
{
    sd->stats.last_int_status = st;
    if (st & (SDHCI_INT_TIMEOUT | SDHCI_INT_DATA_TIMEOUT)) {
        sd->stats.timeouts++;
        if (is_data) sd->stats.data_errors++;
        else sd->stats.cmd_errors++;
        sd->stats.last_error = ELDEN_SD_ETIMEDOUT;
        return ELDEN_SD_ETIMEDOUT;
    }
    if (st & (SDHCI_INT_CRC | SDHCI_INT_END_BIT | SDHCI_INT_INDEX |
              SDHCI_INT_DATA_CRC | SDHCI_INT_DATA_END_BIT)) {
        sd->stats.crc_errors++;
        if (is_data) sd->stats.data_errors++;
        else sd->stats.cmd_errors++;
        sd->stats.last_error = ELDEN_SD_EILSEQ;
        return ELDEN_SD_EILSEQ;
    }
    if (st & SDHCI_INT_ADMA_ERROR) {
        sd->stats.last_adma_err = rd8(sd, SDHCI_ADMA_ERROR);
    }
    if (is_data) sd->stats.data_errors++;
    else sd->stats.cmd_errors++;
    sd->stats.last_error = ELDEN_SD_EIO;
    return ELDEN_SD_EIO;
}

typedef struct SdhciCmdReq {
    uint8_t   index;
    uint32_t  arg;
    uint8_t   flags;       /* SDHCI_CMD_* flags */
    uint16_t  xfer_mode;   /* SDHCI_TRNS_* (when SDHCI_CMD_DATA set) */
    uint16_t  blk_size;
    uint16_t  blk_count;
    bool      is_write;
    bool      use_dma;
    void     *buf;
    uint32_t  resp[4];
} SdhciCmdReq;

static int sdhci_pio_transfer(EldenSdhci *sd, SdhciCmdReq *req)
{
    uint8_t *ptr = (uint8_t *)req->buf;
    const uint32_t blk_bytes = req->blk_size;
    const uint32_t words_per_blk = blk_bytes / 4u;
    const uint32_t ready_int = req->is_write ? SDHCI_INT_SPACE_AVAIL : SDHCI_INT_DATA_AVAIL;
    const uint32_t ready_state = req->is_write ? SDHCI_STATE_BUF_WR_EN : SDHCI_STATE_BUF_RD_EN;

    for (uint32_t b = 0u; b < req->blk_count; ++b) {
        bool ready = false;
        for (uint32_t i = 0u; i < DATA_POLL_LOOPS; ++i) {
            uint32_t st = rd32(sd, SDHCI_INT_STATUS);
            if (st & (SDHCI_INT_ERROR | SDHCI_INT_DATA_ERR_MASK)) {
                wr32(sd, SDHCI_INT_STATUS, st);
                return classify_int_error(sd, st, true);
            }
            if ((st & ready_int) || (rd32(sd, SDHCI_PRESENT_STATE) & ready_state)) {
                if (st & ready_int) wr32(sd, SDHCI_INT_STATUS, ready_int);
                ready = true;
                break;
            }
            udelay(sd, 1u);
        }
        if (!ready) {
            sd->stats.timeouts++;
            sd->stats.data_errors++;
            sd->stats.last_error = ELDEN_SD_ETIMEDOUT;
            return ELDEN_SD_ETIMEDOUT;
        }

        for (uint32_t w = 0u; w < words_per_blk; ++w) {
            if (req->is_write) {
                wr32(sd, SDHCI_BUFFER_DATA, read_le32_unaligned(ptr));
            } else {
                write_le32_unaligned(ptr, rd32(sd, SDHCI_BUFFER_DATA));
            }
            ptr += 4u;
        }
    }

    for (uint32_t i = 0u; i < DATA_POLL_LOOPS; ++i) {
        uint32_t st = rd32(sd, SDHCI_INT_STATUS);
        if (st & (SDHCI_INT_ERROR | SDHCI_INT_DATA_ERR_MASK)) {
            wr32(sd, SDHCI_INT_STATUS, st);
            return classify_int_error(sd, st, true);
        }
        if (st & SDHCI_INT_DATA_END) {
            wr32(sd, SDHCI_INT_STATUS, SDHCI_INT_DATA_END);
            return ELDEN_SD_OK;
        }
        udelay(sd, 1u);
    }

    sd->stats.timeouts++;
    sd->stats.data_errors++;
    sd->stats.last_error = ELDEN_SD_ETIMEDOUT;
    return ELDEN_SD_ETIMEDOUT;
}

static int sdhci_adma2_wait(EldenSdhci *sd)
{
    for (uint32_t i = 0u; i < DATA_POLL_LOOPS; ++i) {
        uint32_t st = rd32(sd, SDHCI_INT_STATUS);
        if (st & (SDHCI_INT_ERROR | SDHCI_INT_DATA_ERR_MASK)) {
            wr32(sd, SDHCI_INT_STATUS, st);
            return classify_int_error(sd, st, true);
        }
        if (st & SDHCI_INT_DMA_END) {
            wr32(sd, SDHCI_INT_STATUS, SDHCI_INT_DMA_END);
        }
        if (st & SDHCI_INT_DATA_END) {
            wr32(sd, SDHCI_INT_STATUS, SDHCI_INT_DATA_END);
            return ELDEN_SD_OK;
        }
        udelay(sd, 1u);
    }
    sd->stats.timeouts++;
    sd->stats.data_errors++;
    sd->stats.last_error = ELDEN_SD_ETIMEDOUT;
    return ELDEN_SD_ETIMEDOUT;
}

static int sdhci_exec_cmd(EldenSdhci *sd, SdhciCmdReq *req)
{
    const bool has_data = ((req->flags & SDHCI_CMD_DATA) != 0u);
    const bool has_busy = ((req->flags & 0x03u) == SDHCI_CMD_RESP_SHORT_BUSY);
    uint32_t inh_mask = SDHCI_STATE_CMD_INHIBIT;
    if ((has_data || has_busy) && req->index != SD_CMD_STOP_TRANSMISSION) {
        inh_mask |= SDHCI_STATE_DAT_INHIBIT;
    }

    int rc = sdhci_wait_inhibit_clear(sd, inh_mask);
    if (rc != ELDEN_SD_OK) {
        sdhci_recover_lines(sd, true, has_data);
        return rc;
    }

    wr32(sd, SDHCI_INT_STATUS, 0xFFFFFFFFu);

    bool dma_prepared = false;
    uint32_t total_bytes = 0u;
    if (has_data) {
        if (!req->buf || !req->blk_size || !req->blk_count || (req->blk_size & 3u)) {
            return ELDEN_SD_EINVAL;
        }
        total_bytes = (uint32_t)req->blk_size * (uint32_t)req->blk_count;

        uint8_t hctl = rd8(sd, SDHCI_HOST_CONTROL);
        hctl &= (uint8_t)~SDHCI_CTRL_DMA_MASK;

        if (req->use_dma && sd->io.dma_prepare && sd->io.dma_sync_descs && sd->io.dma_finish) {
            uint64_t data_iova = 0u, desc_iova = 0u;
            EldenSdhciAdma64Desc *descs = NULL;
            uint32_t desc_cap = 0u;
            rc = sd->io.dma_prepare(sd->io.ctx, req->is_write, req->buf, total_bytes,
                                    &data_iova, &descs, &desc_iova, &desc_cap);
            if (rc != ELDEN_SD_OK) return rc;
            if (!descs || desc_cap == 0u) {
                sd->io.dma_finish(sd->io.ctx, req->is_write, req->buf, 0u);
                return ELDEN_SD_EINVAL;
            }
            dma_prepared = true;

            /* Build SDHCI v4 128-bit ADMA2 descriptor chain (chunks <= 32 KiB). */
            uint32_t left = total_bytes;
            uint64_t addr = data_iova;
            uint32_t idx = 0u;
            while (left > 0u) {
                if (idx >= desc_cap) {
                    sd->io.dma_finish(sd->io.ctx, req->is_write, req->buf, 0u);
                    return ELDEN_SD_ENOMEM;
                }
                uint32_t chunk = (left > SDHCI_ADMA2_MAX_DESC_BYTES) ? SDHCI_ADMA2_MAX_DESC_BYTES : left;
                left -= chunk;
                uint16_t attr = (uint16_t)(SDHCI_ADMA2_ATTR_VALID | SDHCI_ADMA2_ACT_TRAN |
                                           (left == 0u ? SDHCI_ADMA2_ATTR_END : 0u));
                descs[idx].attr = attr;
                descs[idx].length = (uint16_t)chunk;
                descs[idx].addr_lo = (uint32_t)(addr & 0xFFFFFFFFULL);
                descs[idx].addr_hi = (uint32_t)(addr >> 32);
                descs[idx].reserved = 0u;
                addr += chunk;
                idx++;
            }
            sd->io.dma_sync_descs(sd->io.ctx, descs, idx * (uint32_t)sizeof(EldenSdhciAdma64Desc));

            /* Enable SDHCI v4 + 64-bit ADMA2 addressing. */
            uint16_t hctl2 = rd16(sd, SDHCI_HOST_CONTROL2);
            hctl2 |= (uint16_t)(SDHCI_CTRL2_HOST_VER4_EN | SDHCI_CTRL2_ADDR_64BIT);
            wr16(sd, SDHCI_HOST_CONTROL2, hctl2);

            hctl |= SDHCI_CTRL_ADMA32; /* In SDHCI v4 mode, 0b10 selects ADMA2 (64-bit via ADDR_64BIT) */
            wr8(sd, SDHCI_HOST_CONTROL, hctl);
            wr32(sd, SDHCI_ADMA_ADDRESS_LO, (uint32_t)(desc_iova & 0xFFFFFFFFULL));
            wr32(sd, SDHCI_ADMA_ADDRESS_HI, (uint32_t)(desc_iova >> 32));
            req->xfer_mode |= SDHCI_TRNS_DMA;
        } else {
            wr8(sd, SDHCI_HOST_CONTROL, hctl);
            req->xfer_mode &= (uint16_t)~SDHCI_TRNS_DMA;
        }

        wr8(sd, SDHCI_TIMEOUT_CONTROL, 0x0Eu);
        wr16(sd, SDHCI_BLOCK_SIZE, (uint16_t)(req->blk_size & 0x0FFFu));
        wr16(sd, SDHCI_BLOCK_COUNT, req->blk_count);
        wr16(sd, SDHCI_TRANSFER_MODE, req->xfer_mode);
    } else {
        wr16(sd, SDHCI_TRANSFER_MODE, 0u);
    }

    sd->stats.cmds_sent++;
    sd->stats.last_cmd = req->index;
    wr32(sd, SDHCI_ARGUMENT, req->arg);
    wr16(sd, SDHCI_COMMAND, SDHCI_MAKE_CMD(req->index, req->flags));

    /* Wait for CMD_COMPLETE or error. */
    bool cmd_done = false;
    for (uint32_t i = 0u; i < CMD_POLL_LOOPS; ++i) {
        uint32_t st = rd32(sd, SDHCI_INT_STATUS);
        if (st & (SDHCI_INT_ERROR | SDHCI_INT_CMD_ERR_MASK)) {
            wr32(sd, SDHCI_INT_STATUS, st);
            rc = classify_int_error(sd, st, false);
            if (dma_prepared) sd->io.dma_finish(sd->io.ctx, req->is_write, req->buf, 0u);
            sdhci_recover_lines(sd, true, has_data);
            return rc;
        }
        if (st & SDHCI_INT_RESPONSE) {
            wr32(sd, SDHCI_INT_STATUS, SDHCI_INT_RESPONSE);
            cmd_done = true;
            break;
        }
        udelay(sd, 1u);
    }
    if (!cmd_done) {
        sd->stats.timeouts++;
        sd->stats.cmd_errors++;
        sd->stats.last_error = ELDEN_SD_ETIMEDOUT;
        if (dma_prepared) sd->io.dma_finish(sd->io.ctx, req->is_write, req->buf, 0u);
        sdhci_recover_lines(sd, true, has_data);
        return ELDEN_SD_ETIMEDOUT;
    }

    req->resp[0] = rd32(sd, SDHCI_RESPONSE_0);
    if ((req->flags & 0x03u) == SDHCI_CMD_RESP_LONG) {
        req->resp[1] = rd32(sd, SDHCI_RESPONSE_1);
        req->resp[2] = rd32(sd, SDHCI_RESPONSE_2);
        req->resp[3] = rd32(sd, SDHCI_RESPONSE_3);
    }

    /* For R1b (CMD7/CMD12), wait for transfer-complete or DAT0 high. */
    if (has_busy && !has_data) {
        bool busy_done = false;
        for (uint32_t i = 0u; i < DATA_POLL_LOOPS; ++i) {
            uint32_t st = rd32(sd, SDHCI_INT_STATUS);
            if (st & (SDHCI_INT_ERROR | SDHCI_INT_DATA_ERR_MASK)) {
                wr32(sd, SDHCI_INT_STATUS, st);
                rc = classify_int_error(sd, st, true);
                sdhci_recover_lines(sd, true, true);
                return rc;
            }
            if ((st & SDHCI_INT_DATA_END) ||
                ((rd32(sd, SDHCI_PRESENT_STATE) & (SDHCI_STATE_DAT_INHIBIT | SDHCI_STATE_DAT0_LEVEL)) == SDHCI_STATE_DAT0_LEVEL)) {
                if (st & SDHCI_INT_DATA_END) wr32(sd, SDHCI_INT_STATUS, SDHCI_INT_DATA_END);
                busy_done = true;
                break;
            }
            udelay(sd, 1u);
        }
        if (!busy_done) {
            sd->stats.timeouts++;
            sd->stats.data_errors++;
            sdhci_recover_lines(sd, true, true);
            return ELDEN_SD_ETIMEDOUT;
        }
    }

    if (has_data) {
        rc = dma_prepared ? sdhci_adma2_wait(sd) : sdhci_pio_transfer(sd, req);
        if (dma_prepared) {
            sd->io.dma_finish(sd->io.ctx, req->is_write, req->buf, (rc == ELDEN_SD_OK) ? total_bytes : 0u);
        }
        if (rc != ELDEN_SD_OK) {
            sdhci_recover_lines(sd, true, true);
            return rc;
        }
    }

    return ELDEN_SD_OK;
}

static int sdhci_send_simple(EldenSdhci *sd, uint8_t idx, uint32_t arg, uint8_t flags, uint32_t resp_out[4])
{
    SdhciCmdReq req;
    mem_zero(&req, sizeof(req));
    req.index = idx;
    req.arg = arg;
    req.flags = flags;
    int rc = sdhci_exec_cmd(sd, &req);
    if (rc == ELDEN_SD_OK && resp_out) {
        for (unsigned i = 0u; i < 4u; ++i) resp_out[i] = req.resp[i];
    }
    return rc;
}

static int sdhci_send_acmd(EldenSdhci *sd, uint8_t acmd, uint32_t arg, uint8_t flags, uint32_t resp_out[4])
{
    uint32_t r55[4] = {0u, 0u, 0u, 0u};
    int rc = sdhci_send_simple(sd, SD_CMD_APP_CMD, ((uint32_t)sd->card.rca) << 16,
                               (uint8_t)(SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX), r55);
    if (rc != ELDEN_SD_OK) return rc;
    return sdhci_send_simple(sd, acmd, arg, flags, resp_out);
}

static int sdhci_wait_card_tran(EldenSdhci *sd)
{
    for (uint32_t i = 0u; i < CARD_READY_RETRIES; ++i) {
        uint32_t r1 = 0u;
        int rc = elden_sdhci_card_status(sd, &r1);
        if (rc != ELDEN_SD_OK) return rc;
        if ((r1 & SD_R1_READY_FOR_DATA) && SD_R1_CURRENT_STATE(r1) == SD_R1_STATE_TRAN) {
            return ELDEN_SD_OK;
        }
        udelay(sd, 1000u);
    }
    sd->stats.timeouts++;
    return ELDEN_SD_ETIMEDOUT;
}

/* ---------------- Public helpers ---------------- */

void elden_sdhci_unpack_r2(const uint32_t resp[4], uint32_t out[4])
{
    if (!resp || !out) return;
    /* SDHCI strips CRC7+end bit (8 LSBs) from 136-bit R2 responses, shifting all bits right by 8. */
    out[0] = (resp[3] << 8) | (resp[2] >> 24);
    out[1] = (resp[2] << 8) | (resp[1] >> 24);
    out[2] = (resp[1] << 8) | (resp[0] >> 24);
    out[3] = (resp[0] << 8);
}

int elden_sdhci_parse_csd(const uint32_t csd[4], uint8_t *out_ver, uint64_t *out_sectors)
{
    if (!csd || !out_sectors) return ELDEN_SD_EINVAL;
    uint8_t ver = (uint8_t)((csd[0] >> 30) & 0x03u);
    if (out_ver) *out_ver = ver;

    if (ver == 1u) {
        /* CSD v2.0 (SDHC/SDXC): C_SIZE = bits [69:48] (22 bits), capacity = (C_SIZE + 1) * 512 KiB. */
        uint32_t c_size = ((csd[1] & 0x3Fu) << 16) | ((csd[2] >> 16) & 0xFFFFu);
        uint64_t sectors = ((uint64_t)c_size + 1ULL) * 1024ULL;
        if (sectors == 0ULL) return ELDEN_SD_EINVAL;
        *out_sectors = sectors;
        return ELDEN_SD_OK;
    } else if (ver == 0u) {
        /* CSD v1.0 (SDSC): READ_BL_LEN=[83:80], C_SIZE=[73:62], C_SIZE_MULT=[49:47]. */
        uint32_t read_bl_len = (csd[1] >> 16) & 0x0Fu;
        uint32_t c_size = ((csd[1] & 0x3FFu) << 2) | ((csd[2] >> 30) & 0x03u);
        uint32_t c_size_mult = (csd[2] >> 15) & 0x07u;
        if (read_bl_len < 9u || read_bl_len > 11u) return ELDEN_SD_EINVAL;
        uint64_t mult = 1ULL << (c_size_mult + 2u);
        uint64_t blocknr = ((uint64_t)c_size + 1ULL) * mult;
        uint64_t total_bytes = blocknr << read_bl_len;
        *out_sectors = total_bytes / SD_SECTOR_BYTES;
        return (*out_sectors > 0ULL) ? ELDEN_SD_OK : ELDEN_SD_EINVAL;
    }
    return ELDEN_SD_EINVAL;
}

static void parse_cid(const uint32_t cid[4], EldenSdCardInfo *info)
{
    info->mid = (uint8_t)((cid[0] >> 24) & 0xFFu);
    info->pnm[0] = (char)(cid[0] & 0xFFu);
    info->pnm[1] = (char)((cid[1] >> 24) & 0xFFu);
    info->pnm[2] = (char)((cid[1] >> 16) & 0xFFu);
    info->pnm[3] = (char)((cid[1] >> 8) & 0xFFu);
    info->pnm[4] = (char)(cid[1] & 0xFFu);
    info->pnm[5] = '\0';
    for (unsigned i = 0u; i < 5u; ++i) {
        if ((uint8_t)info->pnm[i] < 0x20u || (uint8_t)info->pnm[i] > 0x7Eu) {
            info->pnm[i] = '?';
        }
    }
    info->psn = ((cid[2] & 0x00FFFFFFu) << 8) | ((cid[3] >> 24) & 0xFFu);
}

int elden_sdhci_init(EldenSdhci *sd, const EldenSdhciIo *io, const EldenSdhciConfig *cfg)
{
    if (!sd || !io || !io->read8 || !io->read16 || !io->read32 ||
        !io->write8 || !io->write16 || !io->write32 || !io->delay_us) {
        return ELDEN_SD_EINVAL;
    }
    mem_zero(sd, sizeof(*sd));
    sd->io = *io;
    if (cfg) {
        sd->cfg = *cfg;
    } else {
        sd->cfg.mci_removed = true;
        sd->cfg.max_freq_hz = ELDEN_SD_FREQ_HS_CAP_HZ;
        sd->cfg.use_dma = false;
        sd->cfg.read_only = true;
        sd->cfg.cd_polarity = EldenSdCdActiveLow;
    }
    if (sd->cfg.max_freq_hz == 0u || sd->cfg.max_freq_hz > ELDEN_SD_FREQ_HS_CAP_HZ) {
        sd->cfg.max_freq_hz = ELDEN_SD_FREQ_HS_CAP_HZ;
    }
    return ELDEN_SD_OK;
}

int elden_sdhci_check_cd(EldenSdhci *sd, bool *present, uint32_t *raw_level)
{
    if (!sd || !present) return ELDEN_SD_EINVAL;
    if (sd->cfg.cd_polarity == EldenSdCdForceOn) {
        if (raw_level) *raw_level = 0u;
        *present = true;
        return ELDEN_SD_OK;
    }
    if (!sd->io.read_cd_raw) {
        /* Fallback to SDHCI PRESENT_STATE.CARD_INSERTED if no GPIO callback provided. */
        uint32_t raw = (rd32(sd, SDHCI_PRESENT_STATE) & SDHCI_STATE_CARD_PRESENT) ? 1u : 0u;
        sd->last_cd_raw = raw;
        if (raw_level) *raw_level = raw;
        *present = (raw != 0u);
        return ELDEN_SD_OK;
    }
    uint32_t raw = 1u;
    int rc = sd->io.read_cd_raw(sd->io.ctx, &raw);
    if (rc != ELDEN_SD_OK) return rc;
    raw = (raw != 0u) ? 1u : 0u;
    sd->last_cd_raw = raw;
    if (raw_level) *raw_level = raw;
    *present = (sd->cfg.cd_polarity == EldenSdCdActiveLow) ? (raw == 0u) : (raw != 0u);
    return ELDEN_SD_OK;
}

int elden_sdhci_power_down(EldenSdhci *sd)
{
    if (!sd) return ELDEN_SD_EINVAL;
    if (sd->initialized) {
        wr32(sd, SDHCI_SIGNAL_ENABLE, 0u);
        wr32(sd, SDHCI_INT_ENABLE, 0u);
        (void)sdhci_set_bus_clock(sd, 0u);
        (void)sdhci_set_bus_power(sd, false);
        sd->initialized = false;
    } else {
        if (sd->io.set_pins) (void)sd->io.set_pins(sd->io.ctx, false);
        if (sd->io.set_power && sd->rails_on) {
            (void)sd->io.set_power(sd->io.ctx, false, 0u, 0u);
            sd->rails_on = false;
        }
    }
    mem_zero(&sd->card, sizeof(sd->card));
    return ELDEN_SD_OK;
}

int elden_sdhci_card_status(EldenSdhci *sd, uint32_t *out_r1)
{
    if (!sd || !sd->initialized || !sd->card.present) return ELDEN_SD_ENODEV;
    uint32_t resp[4] = {0u, 0u, 0u, 0u};
    int rc = sdhci_send_simple(sd, SD_CMD_SEND_STATUS, ((uint32_t)sd->card.rca) << 16,
                               (uint8_t)(SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX), resp);
    if (rc != ELDEN_SD_OK) return rc;
    if (out_r1) *out_r1 = resp[0];
    return ELDEN_SD_OK;
}

int elden_sdhci_probe_card(EldenSdhci *sd)
{
    if (!sd) return ELDEN_SD_EINVAL;
    mem_zero(&sd->card, sizeof(sd->card));

    /* 1. Card-detect check BEFORE powering VMMC/VQMMC rails. */
    bool cd_present = false;
    uint32_t cd_raw = 0u;
    int rc = elden_sdhci_check_cd(sd, &cd_present, &cd_raw);
    if (rc != ELDEN_SD_OK) return rc;
    if (!cd_present) {
        /* Gracefully power down ldob8/ldob9 and sleep QDSD pads when slot is empty. */
        (void)elden_sdhci_power_down(sd);
        return ELDEN_SD_ENODEV;
    }

    /* 2. Mandatory GCC_SDCC2_BCR reset to clear any stale UEFI SdccDxe state. */
    if (sd->io.gcc_reset) {
        rc = sd->io.gcc_reset(sd->io.ctx);
        if (rc != ELDEN_SD_OK) goto fail_power_down;
    }

    /* 3. Power up VMMC (ldob9 2960 mV) + VQMMC (ldob8 2960 mV) & configure active QDSD pads. */
    if (sd->io.set_power) {
        rc = sd->io.set_power(sd->io.ctx, true, 2960u, 2960u);
        if (rc != ELDEN_SD_OK) goto fail_power_down;
        sd->rails_on = true;
    }
    if (sd->io.set_pins) {
        rc = sd->io.set_pins(sd->io.ctx, true);
        if (rc != ELDEN_SD_OK) goto fail_power_down;
    }

    /* 4. Bring up GCC SDCC2 AHB + APPS clocks at 400 kHz for SD identification. */
    if (sd->io.set_clock_hz) {
        rc = sd->io.set_clock_hz(sd->io.ctx, ELDEN_SD_FREQ_INIT_HZ);
        if (rc != ELDEN_SD_OK) goto fail_power_down;
    }

    /* 5. Probe SDHCI version & Qualcomm vendor state, reset VENDOR_SPEC to POR (0xa9c). */
    sd->host_version = rd16(sd, SDHCI_HOST_VERSION);
    sd->caps0 = rd32(sd, SDHCI_CAPABILITIES_0);
    sd->caps1 = rd32(sd, SDHCI_CAPABILITIES_1);
    sd->mci_version = rd32(sd, QCOM_SDHC_MCI_VERSION);

    if (sd->caps0 == 0xFFFFFFFFu || sd->host_version == 0xFFFFu) {
        rc = ELDEN_SD_EIO;
        goto fail_power_down;
    }

    wr32(sd, QCOM_SDHC_VENDOR_SPEC, QCOM_VENDOR_SPEC_POR);
    if (!sd->cfg.mci_removed) {
        uint32_t hc = rd32(sd, QCOM_SDHC_V4_HC_MODE);
        hc |= QCOM_SDHC_V4_HC_MODE_EN | QCOM_SDHC_V4_FF_CLK_RST_DIS;
        wr32(sd, QCOM_SDHC_V4_HC_MODE, hc);
    }

    /* Configure Qualcomm DLL/DDR defaults (DLL bypassed <= 37.5 MHz, safe POR/DT values). */
    wr32(sd, QCOM_SDHC_DDR_CONFIG, QCOM_SM8750_DDR_CONFIG);
    wr32(sd, QCOM_SDHC_PWRCTL_MASK, QCOM_PWRCTL_INT_MASK);

    rc = sdhci_sw_reset(sd, SDHCI_RESET_ALL);
    if (rc != ELDEN_SD_OK) goto fail_power_down;

    /* Re-apply VENDOR_SPEC after RESET_ALL and set 1-bit / DS host control. */
    wr32(sd, QCOM_SDHC_VENDOR_SPEC, QCOM_VENDOR_SPEC_POR | QCOM_VSPEC_IO_PAD_SWITCH_EN);
    wr8(sd, SDHCI_HOST_CONTROL, 0u);
    wr16(sd, SDHCI_HOST_CONTROL2, 0u);
    wr8(sd, SDHCI_TIMEOUT_CONTROL, 0x0Eu);
    wr32(sd, SDHCI_INT_ENABLE, SDHCI_INT_DEFAULT_MASK);
    wr32(sd, SDHCI_SIGNAL_ENABLE, 0u); /* Polled operation; IRQs optional */
    wr32(sd, SDHCI_INT_STATUS, 0xFFFFFFFFu);

    rc = sdhci_set_bus_power(sd, true);
    if (rc != ELDEN_SD_OK) goto fail_power_down;

    rc = sdhci_set_bus_clock(sd, ELDEN_SD_FREQ_INIT_HZ);
    if (rc != ELDEN_SD_OK) goto fail_power_down;

    /* >= 74 SDCLK cycles at 400 kHz (~200 us; give 1 ms margin). */
    udelay(sd, 1000u);
    sd->initialized = true;

    /* 6. SD 2.0/3.0 Card Enumeration: CMD0 -> CMD8 -> ACMD41 -> CMD2 -> CMD3 -> CMD9 -> CMD7. */
    rc = sdhci_send_simple(sd, SD_CMD_GO_IDLE_STATE, 0u, SDHCI_CMD_RESP_NONE, NULL);
    if (rc != ELDEN_SD_OK) goto fail_power_down;
    udelay(sd, 1000u);

    /* CMD8: 2.7-3.6 V supply (VHS=0x1), check pattern 0xAA. */
    uint32_t r8[4] = {0u, 0u, 0u, 0u};
    bool is_sd2 = false;
    rc = sdhci_send_simple(sd, SD_CMD_SEND_IF_COND, 0x000001AAu,
                           (uint8_t)(SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX), r8);
    if (rc == ELDEN_SD_OK) {
        if ((r8[0] & 0xFFFu) != 0x1AAu) {
            rc = ELDEN_SD_EIO;
            goto fail_power_down;
        }
        is_sd2 = true;
    } else if (rc != ELDEN_SD_ETIMEDOUT) {
        goto fail_power_down;
    }

    /* ACMD41: poll until OCR[31] (card power-up done) sets. */
    uint32_t acmd41_arg = SD_OCR_VDD_32_33 | SD_OCR_VDD_33_34 | (is_sd2 ? SD_OCR_HCS : 0u);
    uint32_t r41[4] = {0u, 0u, 0u, 0u};
    bool ocr_ready = false;
    for (uint32_t tries = 0u; tries < ACMD41_MAX_RETRIES; ++tries) {
        rc = sdhci_send_acmd(sd, SD_ACMD_SD_SEND_OP_COND, acmd41_arg, SDHCI_CMD_RESP_SHORT, r41);
        if (rc != ELDEN_SD_OK) goto fail_power_down;
        if (r41[0] & SD_OCR_BUSY_N) {
            ocr_ready = true;
            break;
        }
        udelay(sd, 10000u);
    }
    if (!ocr_ready) {
        rc = ELDEN_SD_ETIMEDOUT;
        goto fail_power_down;
    }
    sd->card.ocr = r41[0];
    sd->card.high_capacity = ((r41[0] & SD_OCR_HCS) != 0u);

    /* CMD2: ALL_SEND_CID (R2, 136-bit). */
    uint32_t raw_cid[4] = {0u, 0u, 0u, 0u};
    rc = sdhci_send_simple(sd, SD_CMD_ALL_SEND_CID, 0u,
                           (uint8_t)(SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC), raw_cid);
    if (rc != ELDEN_SD_OK) goto fail_power_down;
    elden_sdhci_unpack_r2(raw_cid, sd->card.cid);
    parse_cid(sd->card.cid, &sd->card);

    /* CMD3: SEND_RELATIVE_ADDR (R6). */
    uint32_t r3[4] = {0u, 0u, 0u, 0u};
    rc = sdhci_send_simple(sd, SD_CMD_SEND_RELATIVE_ADDR, 0u,
                           (uint8_t)(SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX), r3);
    if (rc != ELDEN_SD_OK) goto fail_power_down;
    sd->card.rca = (uint16_t)(r3[0] >> 16);
    if (sd->card.rca == 0u) {
        rc = ELDEN_SD_EIO;
        goto fail_power_down;
    }

    /* CMD9: SEND_CSD (R2, 136-bit) -> parse capacity. */
    uint32_t raw_csd[4] = {0u, 0u, 0u, 0u};
    rc = sdhci_send_simple(sd, SD_CMD_SEND_CSD, ((uint32_t)sd->card.rca) << 16,
                           (uint8_t)(SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC), raw_csd);
    if (rc != ELDEN_SD_OK) goto fail_power_down;
    elden_sdhci_unpack_r2(raw_csd, sd->card.csd);
    rc = elden_sdhci_parse_csd(sd->card.csd, &sd->card.csd_structure, &sd->card.sector_count);
    if (rc != ELDEN_SD_OK) goto fail_power_down;
    sd->card.capacity_bytes = sd->card.sector_count * (uint64_t)SD_SECTOR_BYTES;

    /* CMD7: SELECT_CARD (R1b) -> enter TRAN state. */
    rc = sdhci_send_simple(sd, SD_CMD_SELECT_CARD, ((uint32_t)sd->card.rca) << 16,
                           (uint8_t)(SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX), NULL);
    if (rc != ELDEN_SD_OK) goto fail_power_down;

    /* For SDSC cards explicitly set 512-byte block length (CMD16). */
    if (!sd->card.high_capacity) {
        rc = sdhci_send_simple(sd, SD_CMD_SET_BLOCKLEN, SD_SECTOR_BYTES,
                               (uint8_t)(SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX), NULL);
        if (rc != ELDEN_SD_OK) goto fail_power_down;
    }

    /* Switch to Default Speed (25 MHz) for SCR / 4-bit / HS negotiation. */
    sd->card.bus_width = 1u;
    rc = sdhci_set_bus_clock(sd, ELDEN_SD_FREQ_DS_HZ);
    if (rc != ELDEN_SD_OK) goto fail_power_down;

    /* 7. ACMD51: Read 8-byte SCR (always via PIO — tiny 8-byte control transfer). */
    uint32_t r55[4] = {0u, 0u, 0u, 0u};
    rc = sdhci_send_simple(sd, SD_CMD_APP_CMD, ((uint32_t)sd->card.rca) << 16,
                           (uint8_t)(SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX), r55);
    if (rc == ELDEN_SD_OK) {
        SdhciCmdReq scr_req;
        mem_zero(&scr_req, sizeof(scr_req));
        scr_req.index = SD_ACMD_SEND_SCR;
        scr_req.arg = 0u;
        scr_req.flags = (uint8_t)(SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX | SDHCI_CMD_DATA);
        scr_req.xfer_mode = SDHCI_TRNS_READ;
        scr_req.blk_size = 8u;
        scr_req.blk_count = 1u;
        scr_req.use_dma = false;
        scr_req.buf = sd->card.scr;
        if (sdhci_exec_cmd(sd, &scr_req) == ELDEN_SD_OK) {
            sd->card.sd_spec = (uint8_t)(sd->card.scr[0] & 0x0Fu);
            bool supports_4bit = ((sd->card.scr[1] & 0x04u) != 0u);
            if (supports_4bit) {
                /* 8. ACMD6: Switch card & host to 4-bit bus width (arg=2). */
                if (sdhci_send_acmd(sd, SD_ACMD_SET_BUS_WIDTH, 2u,
                                    (uint8_t)(SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX),
                                    NULL) == ELDEN_SD_OK) {
                    uint8_t hctl = rd8(sd, SDHCI_HOST_CONTROL);
                    hctl |= SDHCI_CTRL_4BITBUS;
                    wr8(sd, SDHCI_HOST_CONTROL, hctl);
                    sd->card.bus_width = 4u;
                }
            }
        }
    }

    /* 9. CMD6: Switch to High Speed (Access Mode Group 1 = 1) if SD spec >= 1.10 and max_freq > 25 MHz.
     *    Capped strictly at 37.5 MHz for TB322FC external level shifter! */
    if (sd->card.sd_spec >= 1u && sd->cfg.max_freq_hz > ELDEN_SD_FREQ_DS_HZ &&
        (sd->caps0 & SDHCI_CAP0_HISPD)) {
        uint8_t sw_status[64];
        mem_zero(sw_status, sizeof(sw_status));
        /* Mode 1 (Switch), Group 1 = 1 (SDR25 / High Speed), other groups = 0xF (no influence). */
        SdhciCmdReq sw_req;
        mem_zero(&sw_req, sizeof(sw_req));
        sw_req.index = SD_CMD_SWITCH_FUNC;
        sw_req.arg = 0x80FFFFF1u;
        sw_req.flags = (uint8_t)(SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX | SDHCI_CMD_DATA);
        sw_req.xfer_mode = SDHCI_TRNS_READ;
        sw_req.blk_size = 64u;
        sw_req.blk_count = 1u;
        sw_req.use_dma = false;
        sw_req.buf = sw_status;
        if (sdhci_exec_cmd(sd, &sw_req) == ELDEN_SD_OK) {
            /* Byte 16 [3:0] (bits [379:376] of 512-bit status) == 1 confirms HS switch succeeded. */
            if ((sw_status[16] & 0x0Fu) == 1u) {
                uint8_t hctl = rd8(sd, SDHCI_HOST_CONTROL);
                hctl |= SDHCI_CTRL_HISPD;
                wr8(sd, SDHCI_HOST_CONTROL, hctl);
                udelay(sd, 1000u);
                uint32_t target_hz = (sd->cfg.max_freq_hz < ELDEN_SD_FREQ_HS_CAP_HZ)
                                     ? sd->cfg.max_freq_hz : ELDEN_SD_FREQ_HS_CAP_HZ;
                if (sdhci_set_bus_clock(sd, target_hz) == ELDEN_SD_OK) {
                    sd->card.high_speed = true;
                }
            }
        }
    }

    sd->card.present = true;
    return ELDEN_SD_OK;

fail_power_down:
    sd->stats.last_error = rc;
    (void)elden_sdhci_power_down(sd);
    return rc;
}

static int sdhci_rw_chunk(EldenSdhci *sd, uint64_t lba, uint32_t count, void *buf, bool is_write)
{
    const bool multi = (count > 1u);
    uint32_t addr_arg = 0u;
    if (sd->card.high_capacity) {
        if (lba > 0xFFFFFFFFULL) return ELDEN_SD_EINVAL;
        addr_arg = (uint32_t)lba;
    } else {
        uint64_t byte_off = lba * (uint64_t)SD_SECTOR_BYTES;
        if (byte_off > 0xFFFFFFFFULL) return ELDEN_SD_EINVAL;
        addr_arg = (uint32_t)byte_off;
    }

    SdhciCmdReq req;
    mem_zero(&req, sizeof(req));
    req.index = is_write ? (multi ? SD_CMD_WRITE_MULTIPLE_BLOCK : SD_CMD_WRITE_SINGLE_BLOCK)
                         : (multi ? SD_CMD_READ_MULTIPLE_BLOCK  : SD_CMD_READ_SINGLE_BLOCK);
    req.arg = addr_arg;
    req.flags = (uint8_t)(SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX | SDHCI_CMD_DATA);
    req.xfer_mode = (uint16_t)((is_write ? 0u : SDHCI_TRNS_READ) |
                               (multi ? (SDHCI_TRNS_MULTI | SDHCI_TRNS_BLK_CNT_EN) : 0u));
    req.blk_size = SD_SECTOR_BYTES;
    req.blk_count = (uint16_t)count;
    req.is_write = is_write;
    req.use_dma = sd->cfg.use_dma && ((sd->caps0 & SDHCI_CAP0_ADMA2) != 0u);
    req.buf = buf;

    int rc = sdhci_exec_cmd(sd, &req);

    /* Always send explicit CMD12 STOP_TRANSMISSION on multi-block transfers (or after data error). */
    if (multi) {
        int stop_rc = sdhci_send_simple(sd, SD_CMD_STOP_TRANSMISSION, 0u,
                                        (uint8_t)(SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX),
                                        NULL);
        if (rc == ELDEN_SD_OK && stop_rc != ELDEN_SD_OK) rc = stop_rc;
    }

    if (rc == ELDEN_SD_OK && is_write) {
        rc = sdhci_wait_card_tran(sd);
    }
    return rc;
}

int elden_sdhci_read_blocks(EldenSdhci *sd, uint64_t lba, uint32_t count, void *buf)
{
    if (!sd || !buf || count == 0u) return ELDEN_SD_EINVAL;
    if (!sd->initialized || !sd->card.present) return ELDEN_SD_ENODEV;
    if (lba >= sd->card.sector_count || (uint64_t)count > sd->card.sector_count - lba) {
        return ELDEN_SD_EINVAL;
    }

    uint8_t *dst = (uint8_t *)buf;
    uint32_t done = 0u;
    while (done < count) {
        uint32_t chunk = count - done;
        if (chunk > MAX_XFER_BLOCKS) chunk = MAX_XFER_BLOCKS;

        int rc = ELDEN_SD_EIO;
        for (unsigned attempt = 0u; attempt < 2u; ++attempt) {
            rc = sdhci_rw_chunk(sd, lba + done, chunk, dst, false);
            if (rc == ELDEN_SD_OK) break;
            if (rc != ELDEN_SD_EILSEQ && rc != ELDEN_SD_ETIMEDOUT) break;
            (void)sdhci_wait_card_tran(sd);
        }
        if (rc != ELDEN_SD_OK) return rc;

        dst += (size_t)chunk * SD_SECTOR_BYTES;
        done += chunk;
        sd->stats.blocks_read += chunk;
    }
    return ELDEN_SD_OK;
}

int elden_sdhci_write_blocks(EldenSdhci *sd, uint64_t lba, uint32_t count, const void *buf)
{
    if (!sd || !buf || count == 0u) return ELDEN_SD_EINVAL;
    if (sd->cfg.read_only) return ELDEN_SD_EROFS;
    if (!sd->initialized || !sd->card.present) return ELDEN_SD_ENODEV;
    if (lba >= sd->card.sector_count || (uint64_t)count > sd->card.sector_count - lba) {
        return ELDEN_SD_EINVAL;
    }

    const uint8_t *src = (const uint8_t *)buf;
    uint32_t done = 0u;
    while (done < count) {
        uint32_t chunk = count - done;
        if (chunk > MAX_XFER_BLOCKS) chunk = MAX_XFER_BLOCKS;

        int rc = ELDEN_SD_EIO;
        for (unsigned attempt = 0u; attempt < 2u; ++attempt) {
            rc = sdhci_rw_chunk(sd, lba + done, chunk, (void *)src, true);
            if (rc == ELDEN_SD_OK) break;
            if (rc != ELDEN_SD_EILSEQ && rc != ELDEN_SD_ETIMEDOUT) break;
            (void)sdhci_wait_card_tran(sd);
        }
        if (rc != ELDEN_SD_OK) return rc;

        src += (size_t)chunk * SD_SECTOR_BYTES;
        done += chunk;
        sd->stats.blocks_written += chunk;
    }
    return ELDEN_SD_OK;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm SM8750 Camera Control Interface (CCI) I2C Master driver implementation (pure C11). */
#include "EldenCamCci.h"
#include <string.h>

#define CCI_ERR_IO      (-5)
#define CCI_ERR_INVAL   (-22)
#define CCI_ERR_TIMEDOUT (-110)

#define CCI_POLL_LIMIT  2000u  /* 2000 * 10 us = 20 ms bounded poll */
#define CCI_POLL_STEP_US 10u

/* Queue 1 is used for immediate single-transfer read/write (matching Linux i2c-qcom-cci.c). */
#define CCI_QUEUE_SYNC  1u

static inline uint32_t rd32(const EldenCamCci *cci, uint32_t off)
{
    return cci->io.read32(cci->io.ctx, off);
}

static inline void wr32(const EldenCamCci *cci, uint32_t off, uint32_t val)
{
    cci->io.write32(cci->io.ctx, off, val);
}

static inline void udelay(const EldenCamCci *cci, unsigned us)
{
    if (cci->io.delay_us && us > 0u) {
        cci->io.delay_us(cci->io.ctx, us);
    }
}

static void clear_irqs(const EldenCamCci *cci, uint32_t mask)
{
    wr32(cci, CCI_IRQ_CLEAR_0, mask);
    wr32(cci, CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
}

static uint32_t master_error_mask(uint8_t master)
{
    return (master == 0u) ? CCI_IRQ_M0_ERROR : CCI_IRQ_M1_ERROR;
}

static uint32_t master_rd_done_bit(uint8_t master)
{
    return (master == 0u) ? CCI_IRQ_M0_RD_DONE : CCI_IRQ_M1_RD_DONE;
}

static uint32_t master_report_bit(uint8_t master, uint8_t queue)
{
    if (master == 0u) {
        return (queue == 0u) ? CCI_IRQ_M0_Q0_REPORT : CCI_IRQ_M0_Q1_REPORT;
    }
    return (queue == 0u) ? CCI_IRQ_M1_Q0_REPORT : CCI_IRQ_M1_Q1_REPORT;
}

static uint32_t master_halt_ack_bit(uint8_t master)
{
    return (master == 0u) ? CCI_IRQ_M0_Q0Q1_HALT_ACK : CCI_IRQ_M1_Q0Q1_HALT_ACK;
}

uint32_t elden_cci_cmd_set_param(uint8_t addr7)
{
    return CCI_CMD_SET_PARAM | (((uint32_t)(addr7 & 0x7fu)) << 4);
}

uint32_t elden_cci_cmd_wait(uint16_t cycles)
{
    return CCI_CMD_WAIT | (((uint32_t)cycles) << 4);
}

uint32_t elden_cci_cmd_report(bool irq_en)
{
    return CCI_CMD_REPORT | (irq_en ? CCI_CMD_REPORT_IRQ_EN : 0u);
}

uint32_t elden_cci_cmd_read(uint16_t len)
{
    return CCI_CMD_READ | (((uint32_t)(len & 0x0fffu)) << 4);
}

int elden_cci_cmd_write_pack(const uint8_t *buf, size_t len, bool disable_stop,
                             uint32_t *words_out, size_t max_words, size_t *word_count_out)
{
    if (!buf || !words_out || !word_count_out || len == 0u || len > ELDEN_CCI_MAX_WRITE_CHUNK) {
        return CCI_ERR_INVAL;
    }
    const size_t total_bytes = 1u + len;
    const size_t words = (total_bytes + 3u) / 4u;
    if (words > max_words) return CCI_ERR_INVAL;

    for (size_t w = 0; w < words; ++w) {
        words_out[w] = 0u;
    }

    const uint8_t opcode = disable_stop ? (uint8_t)CCI_CMD_WRITE_DISABLE_P : (uint8_t)CCI_CMD_WRITE;
    const uint8_t hdr = (uint8_t)(opcode | ((uint8_t)len << 4));
    words_out[0] = (uint32_t)hdr;

    for (size_t i = 0; i < len; ++i) {
        const size_t byte_pos = 1u + i;
        words_out[byte_pos / 4u] |= ((uint32_t)buf[i]) << (8u * (byte_pos % 4u));
    }

    *word_count_out = words;
    return 0;
}

EldenCciTiming elden_cci_default_timing(enum EldenCciClkProfile profile)
{
    /* Verified from Linux drivers/i2c/busses/i2c-qcom-cci.c (msm8996_cci_data, I2C_MODE_FAST 400 kHz). */
    if (profile == EldenCciClk19p2MHz) {
        const EldenCciTiming t = {
            .thigh = 20u,
            .tlow = 28u,
            .tsu_sto = 21u,
            .tsu_sta = 21u,
            .thd_dat = 13u,
            .thd_sta = 18u,
            .tbuf = 32u,
            .scl_stretch_en = 0u,
            .trdhld = 6u,
            .tsp = 3u,
        };
        return t;
    }
    const EldenCciTiming t = {
        .thigh = 38u,
        .tlow = 56u,
        .tsu_sto = 40u,
        .tsu_sta = 40u,
        .thd_dat = 22u,
        .thd_sta = 35u,
        .tbuf = 62u,
        .scl_stretch_en = 0u,
        .trdhld = 6u,
        .tsp = 3u,
    };
    return t;
}

static int poll_irq_bits(EldenCamCci *cci, uint32_t wait_bits, uint32_t err_bits, uint32_t *status_out)
{
    for (unsigned n = 0; n < CCI_POLL_LIMIT; ++n) {
        const uint32_t st = rd32(cci, CCI_IRQ_STATUS_0);
        if (st == UINT32_MAX) {
            cci->last_irq_status = st;
            return CCI_ERR_IO;
        }
        if (st & err_bits) {
            cci->last_irq_status = st;
            clear_irqs(cci, st & (wait_bits | err_bits));
            if (status_out) *status_out = st;
            return CCI_ERR_IO;
        }
        if (st & wait_bits) {
            cci->last_irq_status = st;
            clear_irqs(cci, st & wait_bits);
            if (status_out) *status_out = st;
            return 0;
        }
        udelay(cci, CCI_POLL_STEP_US);
    }
    cci->last_irq_status = rd32(cci, CCI_IRQ_STATUS_0);
    return CCI_ERR_TIMEDOUT;
}

static int apply_timing(const EldenCamCci *cci, uint8_t master, const EldenCciTiming *t)
{
    if (master >= ELDEN_CCI_NUM_MASTERS || !t) return CCI_ERR_INVAL;
    wr32(cci, CCI_I2C_Mm_SCL_CTL(master),   ((uint32_t)t->thigh << 16)   | (uint32_t)t->tlow);
    wr32(cci, CCI_I2C_Mm_SDA_CTL_0(master), ((uint32_t)t->tsu_sto << 16) | (uint32_t)t->tsu_sta);
    wr32(cci, CCI_I2C_Mm_SDA_CTL_1(master), ((uint32_t)t->thd_dat << 16) | (uint32_t)t->thd_sta);
    wr32(cci, CCI_I2C_Mm_SDA_CTL_2(master), (uint32_t)t->tbuf);
    wr32(cci, CCI_I2C_Mm_MISC_CTL(master),
         (((uint32_t)(t->scl_stretch_en & 1u)) << 8) |
         (((uint32_t)(t->trdhld & 0xfu)) << 4) |
         ((uint32_t)(t->tsp & 0xfu)));
    return 0;
}

int elden_cci_configure_master(EldenCamCci *cci, uint8_t master, const EldenCciTiming *timing)
{
    if (!cci || !cci->initialized || master >= ELDEN_CCI_NUM_MASTERS || !timing) return CCI_ERR_INVAL;
    cci->timing[master] = *timing;
    return apply_timing(cci, master, timing);
}

int elden_cci_init(EldenCamCci *cci, const EldenCciIo *io, enum EldenCciClkProfile profile)
{
    if (!cci || !io || !io->read32 || !io->write32) return CCI_ERR_INVAL;
    memset(cci, 0, sizeof(*cci));
    cci->io = *io;
    cci->clk_profile = profile;

    const uint32_t ver = rd32(cci, CCI_HW_VERSION);
    if (ver == UINT32_MAX || ver == 0u) return CCI_ERR_IO;
    cci->hw_version = ver;

    /* Keep GIC line masked (poll mode) while clearing stale IRQ status before reset. */
    wr32(cci, CCI_IRQ_MASK_0, 0u);
    clear_irqs(cci, 0xffffffffu);

    /* Full CCI hardware reset and bounded wait for RST_DONE_ACK (BIT 24). */
    wr32(cci, CCI_RESET_CMD, CCI_RESET_CMD_MASK);
    int rc = poll_irq_bits(cci, CCI_IRQ_RST_DONE_ACK, 0u, NULL);
    if (rc != 0) return rc;

    const EldenCciTiming def = elden_cci_default_timing(profile);
    for (uint8_t m = 0; m < ELDEN_CCI_NUM_MASTERS; ++m) {
        cci->timing[m] = def;
        (void)apply_timing(cci, m, &def);
    }

    cci->initialized = true;
    return 0;
}

int elden_cci_recover_master(EldenCamCci *cci, uint8_t master)
{
    if (!cci || master >= ELDEN_CCI_NUM_MASTERS) return CCI_ERR_INVAL;
    cci->recoveries++;

    /* 1. Halt both queues on this master (best-effort wait for HALT_ACK). */
    wr32(cci, CCI_HALT_REQ, (master == 0u) ? CCI_HALT_REQ_I2C_M0_Q0Q1 : CCI_HALT_REQ_I2C_M1_Q0Q1);
    (void)poll_irq_bits(cci, master_halt_ack_bit(master), 0u, NULL);

    /* 2. Reset this master and wait for RST_DONE_ACK. */
    clear_irqs(cci, master_error_mask(master) | master_rd_done_bit(master) |
                    master_report_bit(master, 0u) | master_report_bit(master, 1u) |
                    CCI_IRQ_RST_DONE_ACK | master_halt_ack_bit(master));
    wr32(cci, CCI_RESET_CMD, (master == 0u) ? CCI_RESET_CMD_M0_MASK : CCI_RESET_CMD_M1_MASK);
    int rc = poll_irq_bits(cci, CCI_IRQ_RST_DONE_ACK, 0u, NULL);
    if (rc != 0) return rc;

    /* 3. Re-apply master timing parameters after reset. */
    return apply_timing(cci, master, &cci->timing[master]);
}

static int validate_queue_empty(EldenCamCci *cci, uint8_t master, uint8_t queue)
{
    const uint32_t cur = rd32(cci, CCI_I2C_Mm_Qn_CUR_WORD_CNT(master, queue));
    if (cur == UINT32_MAX) return CCI_ERR_IO;
    if (cur != 0u) {
        /* Stale words in queue: recover master cleanly before pushing new commands. */
        int rc = elden_cci_recover_master(cci, master);
        if (rc != 0) return rc;
        if (rd32(cci, CCI_I2C_Mm_Qn_CUR_WORD_CNT(master, queue)) != 0u) return CCI_ERR_IO;
    }
    return 0;
}

static int run_queue(EldenCamCci *cci, uint8_t master, uint8_t queue, uint32_t done_bit)
{
    const uint32_t words = rd32(cci, CCI_I2C_Mm_Qn_CUR_WORD_CNT(master, queue));
    if (words == 0u || words == UINT32_MAX) return CCI_ERR_IO;

    const uint32_t err_mask = master_error_mask(master);
    clear_irqs(cci, done_bit | err_mask);

    wr32(cci, CCI_I2C_Mm_Qn_EXEC_WORD_CNT(master, queue), words);
    wr32(cci, CCI_QUEUE_START, 1u << ((uint32_t)master * 2u + (uint32_t)queue));

    int rc = poll_irq_bits(cci, done_bit, err_mask, NULL);
    if (rc != 0) {
        cci->errors++;
        (void)elden_cci_recover_master(cci, master);
        return rc;
    }
    return 0;
}

static int write_chunk(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                       const uint8_t *data, size_t len, bool disable_stop)
{
    uint32_t words[4];
    size_t nwords = 0;
    int rc = elden_cci_cmd_write_pack(data, len, disable_stop, words, 4u, &nwords);
    if (rc != 0) return rc;

    rc = validate_queue_empty(cci, master, CCI_QUEUE_SYNC);
    if (rc != 0) return rc;

    const uint32_t load_reg = CCI_I2C_Mm_Qn_LOAD_DATA(master, CCI_QUEUE_SYNC);
    wr32(cci, load_reg, elden_cci_cmd_set_param(addr7));
    for (size_t i = 0; i < nwords; ++i) {
        wr32(cci, load_reg, words[i]);
    }
    wr32(cci, load_reg, elden_cci_cmd_report(true));

    return run_queue(cci, master, CCI_QUEUE_SYNC, master_report_bit(master, CCI_QUEUE_SYNC));
}

int elden_cci_write(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                    const uint8_t *data, size_t len)
{
    if (!cci || !cci->initialized || master >= ELDEN_CCI_NUM_MASTERS ||
        addr7 == 0u || addr7 > 0x7fu || !data || len == 0u) {
        return CCI_ERR_INVAL;
    }

    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > ELDEN_CCI_MAX_WRITE_CHUNK) chunk = ELDEN_CCI_MAX_WRITE_CHUNK;
        const bool more = (off + chunk) < len;
        int rc = write_chunk(cci, master, addr7, data + off, chunk, more);
        if (rc != 0) return rc;
        off += chunk;
    }
    cci->transfers++;
    return 0;
}

int elden_cci_read(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                   uint8_t *data, size_t len)
{
    if (!cci || !cci->initialized || master >= ELDEN_CCI_NUM_MASTERS ||
        addr7 == 0u || addr7 > 0x7fu || !data || len == 0u || len > ELDEN_CCI_MAX_READ_LEN) {
        return CCI_ERR_INVAL;
    }

    int rc = validate_queue_empty(cci, master, CCI_QUEUE_SYNC);
    if (rc != 0) return rc;

    const uint32_t load_reg = CCI_I2C_Mm_Qn_LOAD_DATA(master, CCI_QUEUE_SYNC);
    wr32(cci, load_reg, elden_cci_cmd_set_param(addr7));
    wr32(cci, load_reg, elden_cci_cmd_read((uint16_t)len));

    rc = run_queue(cci, master, CCI_QUEUE_SYNC, master_rd_done_bit(master));
    if (rc != 0) return rc;

    const uint32_t words_read = rd32(cci, CCI_I2C_Mm_READ_BUF_LEVEL(master));
    const uint32_t words_exp = (uint32_t)(len / 4u + 1u);
    if (words_read == UINT32_MAX || words_read != words_exp) {
        cci->errors++;
        (void)elden_cci_recover_master(cci, master);
        return CCI_ERR_IO;
    }

    /* Exact mainline i2c-qcom-cci.c FIFO unpacking:
     * Word 0 holds the I2C read-address byte ((addr7<<1)|1) in bits [7:0] and the first
     * 3 payload bytes in bits [15:8], [23:16], [31:24]; subsequent words hold 4 payload
     * bytes in bits [31:0]. */
    size_t index = 0;
    bool first = true;
    for (uint32_t w = 0; w < words_read; ++w) {
        uint32_t val = rd32(cci, CCI_I2C_Mm_READ_DATA(master));
        for (unsigned i = 0; i < 4u && index < len; ++i) {
            if (first) {
                first = false;
                continue;
            }
            data[index++] = (uint8_t)((val >> (i * 8u)) & 0xffu);
        }
    }

    cci->transfers++;
    return 0;
}

int elden_cci_write_reg16_val8(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                               uint16_t reg, uint8_t val)
{
    const uint8_t buf[3] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu), val };
    return elden_cci_write(cci, master, addr7, buf, sizeof(buf));
}

int elden_cci_write_reg16_val16(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                                uint16_t reg, uint16_t val)
{
    const uint8_t buf[4] = {
        (uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu),
        (uint8_t)(val >> 8), (uint8_t)(val & 0xffu),
    };
    return elden_cci_write(cci, master, addr7, buf, sizeof(buf));
}

int elden_cci_read_reg16_val8(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                              uint16_t reg, uint8_t *val_out)
{
    if (!val_out) return CCI_ERR_INVAL;
    const uint8_t reg_buf[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu) };
    int rc = elden_cci_write(cci, master, addr7, reg_buf, sizeof(reg_buf));
    if (rc != 0) return rc;
    return elden_cci_read(cci, master, addr7, val_out, 1u);
}

int elden_cci_read_reg16_val16(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                               uint16_t reg, uint16_t *val_out)
{
    if (!val_out) return CCI_ERR_INVAL;
    const uint8_t reg_buf[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xffu) };
    int rc = elden_cci_write(cci, master, addr7, reg_buf, sizeof(reg_buf));
    if (rc != 0) return rc;
    uint8_t rx[2] = { 0, 0 };
    rc = elden_cci_read(cci, master, addr7, rx, sizeof(rx));
    if (rc != 0) return rc;
    *val_out = (uint16_t)(((uint16_t)rx[0] << 8) | (uint16_t)rx[1]);
    return 0;
}

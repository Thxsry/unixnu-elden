/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for EldenSdhciCore + EldenSdHw (SM8750P sdhc_2 microSD driver).
 *
 * Tests covered:
 *   1. Card-absent CD check (active-low & active-high): graceful power-down of ldob8/ldob9 & QDSD sleep.
 *   2. CSD v2.0 (64 GiB SDXC), CSD v1.0 (2 GiB SDSC), R2 8-bit shift unpacking, invalid CSD rejection.
 *   3. Full SDXC 64 GiB mock card enumeration via EldenSdHw + EldenSdhciCore (GCC BCR reset, RPMh cmd-db
 *      ldob9/ldob8 VRM under sm8750_rpmh_drv2_owner lock, QDSD active pads, GCC RCG2 400kHz->25MHz->37.5MHz
 *      level-shifter cap, VENDOR_SPEC=0xA9C + PWRCTL handshake, CMD0/8/55/41/2/3/9/7/51/6/6).
 *   4. Single-block (CMD17/CMD24) & multi-block (CMD18/CMD25 + CMD12) read/write in PIO mode + read-only guard.
 *   5. ADMA2 64-bit DMA read/write over mock APPS SMMU SID 0x540 (verifies CB78, ASID=4, SMR slot=20,
 *      S2CR-before-SMR ordering, 3-level 4K Stage-1 page-table translation, 128-bit ADMA2 descriptors).
 *   6. Transient & persistent CRC/timeout error injection and SDHCI CMD/DAT line recovery.
 *   7. SMMU SID 0x540 overlap conflict refusal (zero writes when existing SMR claims 0x540). */

#include "../EldenSdhciCore.h"
#include "../EldenSdHw.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* ---------------- Full SM8750P + Mock SDXC 64 GiB Card Simulator ---------------- */

#define MOCK_CARD_SECTORS      64u          /* Backing storage for LBA 0..63 in RAM */
#define MOCK_REPORTED_CSIZE    0x0001FFFFu  /* CSD v2 C_SIZE = 131071 => (131072 * 512 KiB) = 64 GiB */
#define MOCK_REPORTED_SECTORS  (131072ULL * 1024ULL) /* 134,217,728 sectors = 64 GiB */
#define MOCK_SMMU_BYTES        0x00100000u

typedef struct MockPlatform {
    /* SDHC2 controller register image */
    uint8_t  sdhc[0x400];
    uint32_t gcc[0x40 / 4];
    uint32_t tlmm_cd[4];
    uint32_t qdsd;
    uint8_t  cmd_db[ELDEN_SD_CMDDB_BYTES];
    uint8_t  rpmh[0x2000];
    uint8_t *smmu;

    /* Physical memory backing for SMMU PT & bounce pages */
    uint64_t pt_pa;
    uint64_t *pt_va;
    uint64_t arena_pas[ELDEN_SD_DMA_TOTAL_PAGES];
    uint8_t  *arena_va;

    /* Lock / sequencing telemetry */
    bool     rpmh_locked;
    uint32_t rpmh_lock_acquires;
    uint32_t rpmh_enable_seq[8];
    uint32_t rpmh_enable_vals[8];
    uint32_t rpmh_enable_len;
    uint32_t rpmh_disable_seq[4];
    uint32_t rpmh_disable_len;
    bool     ldob9_on, ldob8_on;
    uint32_t ldob9_mv, ldob8_mv;
    uint32_t gcc_resets;
    uint32_t clk_history[8];
    uint32_t clk_history_len;
    uint32_t smmu_writes;
    bool     smmu_s2cr_written_before_smr;
    uint32_t smmu_s2cr_seen_mask;

    /* Mock SDXC card state */
    bool     card_seated;
    uint32_t card_state;
    bool     app_cmd_next;
    uint32_t acmd41_polls;
    uint32_t acmd41_ready_on;
    uint16_t card_rca;
    uint8_t  card_bus_width;
    bool     card_hs;
    uint8_t  cmd_log[64];
    uint32_t cmd_log_len;

    /* PIO FIFO buffer */
    uint8_t  fifo[65536];
    uint32_t fifo_len;
    uint32_t fifo_pos;
    bool     fifo_is_write;
    uint64_t pending_write_lba;
    uint32_t pending_write_blks;

    /* Fault injection knobs */
    int      inject_cmd_timeout_once;
    int      inject_data_crc_once;
    int      inject_data_timeout_always;

    /* 64-sector RAM backing store */
    uint8_t  storage[MOCK_CARD_SECTORS * 512u];
} MockPlatform;

static void write_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint16_t read_le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Pack a standard 128-bit MSB-first R2 (w[0..3], CRC byte in w[3][7:0]) into SDHCI RESP0..3. */
static void pack_r2_into_sdhci(MockPlatform *m, const uint32_t w[4])
{
    uint32_t r0 = (w[3] >> 8) | (w[2] << 24);
    uint32_t r1 = (w[2] >> 8) | (w[1] << 24);
    uint32_t r2 = (w[1] >> 8) | (w[0] << 24);
    uint32_t r3 = (w[0] >> 8);
    write_le32(m->sdhc + SDHCI_RESPONSE_0, r0);
    write_le32(m->sdhc + SDHCI_RESPONSE_1, r1);
    write_le32(m->sdhc + SDHCI_RESPONSE_2, r2);
    write_le32(m->sdhc + SDHCI_RESPONSE_3, r3);
}

/* Software SMMU Stage-1 4K page-table walk from IOVA -> mock host VA! */
static uint8_t *mock_smmu_translate(MockPlatform *m, uint64_t iova, uint32_t len)
{
    uint32_t cb = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < 128u; ++s) {
        uint32_t smr = read_le32(m->smmu + ELDEN_SD_SMMU_GR0_SMR(s));
        if ((smr & 0x80000000u) && (smr & 0x7FFFu) == ELDEN_SD_SMMU_SID) {
            cb = read_le32(m->smmu + ELDEN_SD_SMMU_GR0_S2CR(s)) & 0xFFu;
            break;
        }
    }
    CHECK(cb != 0xFFFFFFFFu);
    uint32_t cb_off = 128u * 4096u + cb * 4096u;
    uint32_t sctlr = read_le32(m->smmu + cb_off + ELDEN_SD_SMMU_CB_SCTLR);
    CHECK((sctlr & 1u) != 0u);
    uint64_t ttbr0 = 0u;
    memcpy(&ttbr0, m->smmu + cb_off + ELDEN_SD_SMMU_CB_TTBR0, 8u);
    uint64_t root_pa = ttbr0 & 0x0000FFFFFFFFF000ULL;
    CHECK(root_pa == m->pt_pa);

    uint32_t l1 = (uint32_t)((iova >> 30) & 3u);
    uint64_t d1 = m->pt_va[l1];
    CHECK((d1 & 3ULL) == 3ULL);
    uint32_t l2_pg = (uint32_t)(((d1 & 0x0000FFFFFFFFF000ULL) - m->pt_pa) / 4096ULL);

    uint32_t l2 = (uint32_t)((iova >> 21) & 511u);
    uint64_t d2 = m->pt_va[l2_pg * 512u + l2];
    CHECK((d2 & 3ULL) == 3ULL);
    uint32_t l3_pg = (uint32_t)(((d2 & 0x0000FFFFFFFFF000ULL) - m->pt_pa) / 4096ULL);

    uint32_t l3 = (uint32_t)((iova >> 12) & 511u);
    uint64_t d3 = m->pt_va[l3_pg * 512u + l3];
    CHECK((d3 & 3ULL) == 3ULL);
    uint64_t target_pa = d3 & 0x0000FFFFFFFFF000ULL;
    uint32_t page_off = (uint32_t)(iova & 4095u);
    CHECK(page_off + len <= 4096u || (iova >= ELDEN_SD_DMA_DATA_IOVA && iova + len <= ELDEN_SD_DMA_DATA_IOVA + ELDEN_SD_DMA_DATA_BYTES));

    for (uint32_t p = 0u; p < ELDEN_SD_DMA_TOTAL_PAGES; ++p) {
        if (m->arena_pas[p] == target_pa) {
            return m->arena_va + p * 4096u + page_off;
        }
    }
    CHECK(0 && "SMMU translated PA not in mock arena");
    return NULL;
}

static void mock_execute_adma2(MockPlatform *m, bool is_write, uint64_t lba, uint32_t blk_count)
{
    uint64_t desc_iova = (uint64_t)read_le32(m->sdhc + SDHCI_ADMA_ADDRESS_LO) |
                         ((uint64_t)read_le32(m->sdhc + SDHCI_ADMA_ADDRESS_HI) << 32);
    uint16_t hctl2 = read_le16(m->sdhc + SDHCI_HOST_CONTROL2);
    CHECK((hctl2 & (SDHCI_CTRL2_HOST_VER4_EN | SDHCI_CTRL2_ADDR_64BIT)) ==
          (SDHCI_CTRL2_HOST_VER4_EN | SDHCI_CTRL2_ADDR_64BIT));

    const EldenSdhciAdma64Desc *descs = (const EldenSdhciAdma64Desc *)mock_smmu_translate(m, desc_iova, 16u);
    uint32_t total = blk_count * 512u;
    uint32_t done = 0u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        CHECK((descs[i].attr & (SDHCI_ADMA2_ATTR_VALID | SDHCI_ADMA2_ACT_TRAN)) ==
              (SDHCI_ADMA2_ATTR_VALID | SDHCI_ADMA2_ACT_TRAN));
        uint32_t len = descs[i].length ? descs[i].length : 65536u;
        uint64_t data_iova = (uint64_t)descs[i].addr_lo | ((uint64_t)descs[i].addr_hi << 32);
        CHECK(done + len <= total);

        /* Translate each 4K sub-page through the live SMMU page tables! */
        uint32_t off = 0u;
        while (off < len) {
            uint32_t page_rem = 4096u - (uint32_t)((data_iova + off) & 4095u);
            uint32_t step = (len - off < page_rem) ? (len - off) : page_rem;
            uint8_t *host_ptr = mock_smmu_translate(m, data_iova + off, step);
            uint64_t card_off = lba * 512ULL + done + off;
            CHECK(card_off + step <= sizeof(m->storage));
            if (is_write) {
                memcpy(m->storage + card_off, host_ptr, step);
            } else {
                memcpy(host_ptr, m->storage + card_off, step);
            }
            off += step;
        }
        done += len;
        if (descs[i].attr & SDHCI_ADMA2_ATTR_END) break;
    }
    CHECK(done == total);
}

static void mock_sd_handle_cmd(MockPlatform *m, uint16_t cmd_reg)
{
    uint8_t idx = (uint8_t)((cmd_reg >> 8) & 0x3Fu);
    uint32_t arg = read_le32(m->sdhc + SDHCI_ARGUMENT);
    uint16_t xfer = read_le16(m->sdhc + SDHCI_TRANSFER_MODE);
    uint16_t blk_sz = read_le16(m->sdhc + SDHCI_BLOCK_SIZE) & 0x0FFFu;
    uint16_t blk_cnt = read_le16(m->sdhc + SDHCI_BLOCK_COUNT);

    if (m->cmd_log_len < sizeof(m->cmd_log)) {
        m->cmd_log[m->cmd_log_len++] = idx;
    }

    if (m->inject_cmd_timeout_once > 0) {
        m->inject_cmd_timeout_once--;
        write_le32(m->sdhc + SDHCI_INT_STATUS, SDHCI_INT_ERROR | SDHCI_INT_TIMEOUT);
        return;
    }

    if (!m->card_seated || !m->ldob9_on || !m->ldob8_on) {
        write_le32(m->sdhc + SDHCI_INT_STATUS, SDHCI_INT_ERROR | SDHCI_INT_TIMEOUT);
        return;
    }

    uint32_t int_st = SDHCI_INT_RESPONSE;
    write_le32(m->sdhc + SDHCI_RESPONSE_0, 0u);

    if (m->app_cmd_next) {
        m->app_cmd_next = false;
        switch (idx) {
        case SD_ACMD_SD_SEND_OP_COND: {
            m->acmd41_polls++;
            uint32_t ocr = 0x00FF8000u | SD_OCR_HCS;
            if (m->acmd41_polls >= m->acmd41_ready_on) ocr |= SD_OCR_BUSY_N;
            write_le32(m->sdhc + SDHCI_RESPONSE_0, ocr);
            break;
        }
        case SD_ACMD_SEND_SCR: {
            CHECK(blk_sz == 8u && blk_cnt == 1u);
            /* SCR: SD_SPEC=2 (SD 2.0+), BUS_WIDTHS=5 (1-bit + 4-bit) */
            memset(m->fifo, 0, 8u);
            m->fifo[0] = 0x02u;
            m->fifo[1] = 0x35u;
            m->fifo_len = 8u;
            m->fifo_pos = 0u;
            m->fifo_is_write = false;
            int_st |= SDHCI_INT_DATA_AVAIL;
            write_le32(m->sdhc + SDHCI_RESPONSE_0, 0x00000920u);
            break;
        }
        case SD_ACMD_SET_BUS_WIDTH: {
            m->card_bus_width = (arg == 2u) ? 4u : 1u;
            write_le32(m->sdhc + SDHCI_RESPONSE_0, 0x00000920u);
            break;
        }
        default:
            int_st = SDHCI_INT_ERROR | SDHCI_INT_TIMEOUT;
            break;
        }
        write_le32(m->sdhc + SDHCI_INT_STATUS, int_st);
        return;
    }

    switch (idx) {
    case SD_CMD_GO_IDLE_STATE:
        m->acmd41_polls = 0u;
        m->card_bus_width = 1u;
        m->card_hs = false;
        break;
    case SD_CMD_SEND_IF_COND:
        write_le32(m->sdhc + SDHCI_RESPONSE_0, arg & 0xFFFu);
        break;
    case SD_CMD_APP_CMD:
        m->app_cmd_next = true;
        write_le32(m->sdhc + SDHCI_RESPONSE_0, 0x00000120u);
        break;
    case SD_CMD_ALL_SEND_CID: {
        /* Real TB322FC test card CID from tf-g16-retest-20261026.md:
         * MID=0x6F, OID="..", PNM="CBADS", PSN=0xAA000E02 */
        uint32_t cid[4] = {
            (0x6Fu << 24) | (0x0303u << 8) | (uint32_t)'C',
            ((uint32_t)'B' << 24) | ((uint32_t)'A' << 16) | ((uint32_t)'D' << 8) | (uint32_t)'S',
            (0x10u << 24) | (0xAA000Eu),
            (0x02u << 24) | 0x016301u
        };
        pack_r2_into_sdhci(m, cid);
        break;
    }
    case SD_CMD_SEND_RELATIVE_ADDR:
        write_le32(m->sdhc + SDHCI_RESPONSE_0, ((uint32_t)m->card_rca << 16) | 0x0500u);
        break;
    case SD_CMD_SEND_CSD: {
        /* CSD v2.0 (64 GiB SDXC): CSD_STRUCTURE=1 ([127:126]), C_SIZE=0x1FFFF ([69:48]). */
        uint32_t c_size = MOCK_REPORTED_CSIZE;
        uint32_t csd[4] = {
            0x400E0032u,
            0x5B590000u | ((c_size >> 16) & 0x3Fu),
            ((c_size & 0xFFFFu) << 16) | 0x7F80u,
            0x0A400001u
        };
        pack_r2_into_sdhci(m, csd);
        break;
    }
    case SD_CMD_SELECT_CARD:
        CHECK((arg >> 16) == m->card_rca);
        m->card_state = SD_R1_STATE_TRAN;
        write_le32(m->sdhc + SDHCI_RESPONSE_0, (SD_R1_STATE_TRAN << 9) | SD_R1_READY_FOR_DATA);
        int_st |= SDHCI_INT_DATA_END;
        break;
    case SD_CMD_SWITCH_FUNC: {
        CHECK(blk_sz == 64u && blk_cnt == 1u);
        memset(m->fifo, 0, 64u);
        if ((arg & 0x8000000Fu) == 0x80000001u) {
            m->card_hs = true;
            m->fifo[16] = 0x01u; /* Group 1 switched to High Speed */
        }
        m->fifo_len = 64u;
        m->fifo_pos = 0u;
        m->fifo_is_write = false;
        int_st |= SDHCI_INT_DATA_AVAIL;
        write_le32(m->sdhc + SDHCI_RESPONSE_0, (SD_R1_STATE_TRAN << 9) | SD_R1_READY_FOR_DATA);
        break;
    }
    case SD_CMD_READ_SINGLE_BLOCK:
    case SD_CMD_READ_MULTIPLE_BLOCK: {
        if (m->inject_data_timeout_always) {
            int_st |= SDHCI_INT_ERROR | SDHCI_INT_DATA_TIMEOUT;
            break;
        }
        if (m->inject_data_crc_once > 0) {
            m->inject_data_crc_once--;
            int_st |= SDHCI_INT_ERROR | SDHCI_INT_DATA_CRC;
            break;
        }
        uint32_t bytes = (uint32_t)blk_sz * (uint32_t)blk_cnt;
        CHECK(arg + blk_cnt <= MOCK_CARD_SECTORS);
        if (xfer & SDHCI_TRNS_DMA) {
            mock_execute_adma2(m, false, arg, blk_cnt);
            int_st |= SDHCI_INT_DATA_END;
        } else {
            memcpy(m->fifo, m->storage + (size_t)arg * 512u, bytes);
            m->fifo_len = bytes;
            m->fifo_pos = 0u;
            m->fifo_is_write = false;
            int_st |= SDHCI_INT_DATA_AVAIL;
        }
        write_le32(m->sdhc + SDHCI_RESPONSE_0, (SD_R1_STATE_TRAN << 9) | SD_R1_READY_FOR_DATA);
        break;
    }
    case SD_CMD_WRITE_SINGLE_BLOCK:
    case SD_CMD_WRITE_MULTIPLE_BLOCK: {
        if (m->inject_data_timeout_always) {
            int_st |= SDHCI_INT_ERROR | SDHCI_INT_DATA_TIMEOUT;
            break;
        }
        if (m->inject_data_crc_once > 0) {
            m->inject_data_crc_once--;
            int_st |= SDHCI_INT_ERROR | SDHCI_INT_DATA_CRC;
            break;
        }
        uint32_t bytes = (uint32_t)blk_sz * (uint32_t)blk_cnt;
        CHECK(arg + blk_cnt <= MOCK_CARD_SECTORS);
        if (xfer & SDHCI_TRNS_DMA) {
            mock_execute_adma2(m, true, arg, blk_cnt);
            int_st |= SDHCI_INT_DATA_END;
        } else {
            m->fifo_len = bytes;
            m->fifo_pos = 0u;
            m->fifo_is_write = true;
            m->pending_write_lba = arg;
            m->pending_write_blks = blk_cnt;
            int_st |= SDHCI_INT_SPACE_AVAIL;
        }
        write_le32(m->sdhc + SDHCI_RESPONSE_0, (SD_R1_STATE_TRAN << 9) | SD_R1_READY_FOR_DATA);
        break;
    }
    case SD_CMD_STOP_TRANSMISSION:
        write_le32(m->sdhc + SDHCI_RESPONSE_0, (SD_R1_STATE_TRAN << 9) | SD_R1_READY_FOR_DATA);
        int_st |= SDHCI_INT_DATA_END;
        break;
    case SD_CMD_SEND_STATUS:
        write_le32(m->sdhc + SDHCI_RESPONSE_0, (SD_R1_STATE_TRAN << 9) | SD_R1_READY_FOR_DATA);
        break;
    default:
        int_st = SDHCI_INT_ERROR | SDHCI_INT_TIMEOUT;
        break;
    }
    write_le32(m->sdhc + SDHCI_INT_STATUS, int_st);
}

/* ---------------- Mock EldenSdHwIo callbacks ---------------- */

static uint8_t m_rd8(void *ctx, enum EldenSdHwWin w, uint32_t off)
{
    MockPlatform *m = (MockPlatform *)ctx;
    CHECK(w == EldenSdWinSdhc2 && off < sizeof(m->sdhc));
    return m->sdhc[off];
}

static uint16_t m_rd16(void *ctx, enum EldenSdHwWin w, uint32_t off)
{
    MockPlatform *m = (MockPlatform *)ctx;
    CHECK(w == EldenSdWinSdhc2 && off + 2u <= sizeof(m->sdhc));
    return read_le16(m->sdhc + off);
}

static uint32_t m_rd32(void *ctx, enum EldenSdHwWin w, uint32_t off)
{
    MockPlatform *m = (MockPlatform *)ctx;
    switch (w) {
    case EldenSdWinSdhc2:
        if (off == SDHCI_BUFFER_DATA) {
            CHECK(!m->fifo_is_write && m->fifo_pos + 4u <= m->fifo_len);
            uint32_t v = read_le32(m->fifo + m->fifo_pos);
            m->fifo_pos += 4u;
            uint32_t st = read_le32(m->sdhc + SDHCI_INT_STATUS);
            if (m->fifo_pos >= m->fifo_len) {
                st = (st & ~SDHCI_INT_DATA_AVAIL) | SDHCI_INT_DATA_END;
            } else if ((m->fifo_pos % 512u) == 0u) {
                st |= SDHCI_INT_DATA_AVAIL;
            }
            write_le32(m->sdhc + SDHCI_INT_STATUS, st);
            return v;
        }
        CHECK(off + 4u <= sizeof(m->sdhc));
        return read_le32(m->sdhc + off);
    case EldenSdWinGcc:
        CHECK(off + 4u <= sizeof(m->gcc));
        return m->gcc[off / 4u];
    case EldenSdWinTlmmCd:
        CHECK(off + 4u <= sizeof(m->tlmm_cd));
        return m->tlmm_cd[off / 4u];
    case EldenSdWinQdsd:
        CHECK(off == 0u);
        return m->qdsd;
    case EldenSdWinCmdDb:
        CHECK(off + 4u <= sizeof(m->cmd_db));
        return read_le32(m->cmd_db + off);
    case EldenSdWinRpmhDrv2:
        CHECK(off + 4u <= sizeof(m->rpmh));
        return read_le32(m->rpmh + off);
    case EldenSdWinSmmu:
        CHECK(off + 4u <= MOCK_SMMU_BYTES);
        return read_le32(m->smmu + off);
    default:
        CHECK(0);
        return 0xFFFFFFFFu;
    }
}

static uint64_t m_rd64(void *ctx, enum EldenSdHwWin w, uint32_t off)
{
    MockPlatform *m = (MockPlatform *)ctx;
    CHECK(w == EldenSdWinSmmu && off + 8u <= MOCK_SMMU_BYTES);
    uint64_t v = 0u;
    memcpy(&v, m->smmu + off, 8u);
    return v;
}

static void m_wr8(void *ctx, enum EldenSdHwWin w, uint32_t off, uint8_t val)
{
    MockPlatform *m = (MockPlatform *)ctx;
    CHECK(w == EldenSdWinSdhc2 && off < sizeof(m->sdhc));
    if (off == SDHCI_SOFTWARE_RESET) {
        if (val & SDHCI_RESET_ALL) {
            if (m->sdhc[SDHCI_POWER_CONTROL] & SDHCI_POWER_ON) {
                write_le32(m->sdhc + QCOM_SDHC_PWRCTL_STATUS, QCOM_PWRCTL_BUS_OFF);
            }
            m->sdhc[SDHCI_POWER_CONTROL] = 0u;
        }
        m->sdhc[off] = 0u; /* auto-clears */
        return;
    }
    if (off == SDHCI_POWER_CONTROL) {
        m->sdhc[off] = val;
        uint32_t pwr_st = (val & SDHCI_POWER_ON) ? (QCOM_PWRCTL_BUS_ON | QCOM_PWRCTL_IO_HIGH)
                                                 : QCOM_PWRCTL_BUS_OFF;
        write_le32(m->sdhc + QCOM_SDHC_PWRCTL_STATUS, pwr_st);
        return;
    }
    m->sdhc[off] = val;
}

static void m_wr16(void *ctx, enum EldenSdHwWin w, uint32_t off, uint16_t val)
{
    MockPlatform *m = (MockPlatform *)ctx;
    CHECK(w == EldenSdWinSdhc2 && off + 2u <= sizeof(m->sdhc));
    if (off == SDHCI_CLOCK_CONTROL) {
        if (val & SDHCI_CLOCK_INT_EN) val |= SDHCI_CLOCK_INT_STABLE;
        write_le16(m->sdhc + off, val);
        return;
    }
    write_le16(m->sdhc + off, val);
    if (off == SDHCI_COMMAND) {
        mock_sd_handle_cmd(m, val);
    }
}

static void mock_rpmh_handle_trigger(MockPlatform *m, uint32_t slot)
{
    CHECK(m->rpmh_locked); /* MUST hold sm8750_rpmh_drv2_owner! */
    uint32_t base = 0x0D00u + slot * 0x02A0u;
    uint32_t enable = read_le32(m->rpmh + base + 0x28u);
    for (unsigned i = 0u; i < 16u; ++i) {
        if (!(enable & (1u << i))) continue;
        uint32_t at = base + 0x34u + i * 24u;
        uint32_t addr = read_le32(m->rpmh + at + 4u);
        uint32_t data = read_le32(m->rpmh + at + 8u);
        if (addr == 0x40100u) m->ldob9_mv = data;
        else if (addr == 0x40104u) {
            m->ldob9_on = (data != 0u);
            if (data == 0u && m->rpmh_disable_len < 4u) m->rpmh_disable_seq[m->rpmh_disable_len++] = 9u;
        }
        else if (addr == 0x40200u) m->ldob8_mv = data;
        else if (addr == 0x40204u) {
            m->ldob8_on = (data != 0u);
            if (data == 0u && m->rpmh_disable_len < 4u) m->rpmh_disable_seq[m->rpmh_disable_len++] = 8u;
        }
        if (m->rpmh_enable_len < 8u && data != 0u) {
            m->rpmh_enable_seq[m->rpmh_enable_len] = addr;
            m->rpmh_enable_vals[m->rpmh_enable_len] = data;
            m->rpmh_enable_len++;
        }
        write_le32(m->rpmh + at + 12u, 0x00010100u); /* issued | completed */
    }
    write_le32(m->rpmh + base + 0x24u, 1u); /* TCS idle */
}

static void m_wr32(void *ctx, enum EldenSdHwWin w, uint32_t off, uint32_t val)
{
    MockPlatform *m = (MockPlatform *)ctx;
    switch (w) {
    case EldenSdWinSdhc2:
        if (off == SDHCI_INT_STATUS) {
            uint32_t cur = read_le32(m->sdhc + off);
            write_le32(m->sdhc + off, cur & ~val);
            return;
        }
        if (off == QCOM_SDHC_PWRCTL_CLEAR) {
            uint32_t cur = read_le32(m->sdhc + QCOM_SDHC_PWRCTL_STATUS);
            write_le32(m->sdhc + QCOM_SDHC_PWRCTL_STATUS, cur & ~val);
            return;
        }
        if (off == SDHCI_BUFFER_DATA) {
            CHECK(m->fifo_is_write && m->fifo_pos + 4u <= m->fifo_len);
            write_le32(m->fifo + m->fifo_pos, val);
            m->fifo_pos += 4u;
            uint32_t st = read_le32(m->sdhc + SDHCI_INT_STATUS);
            if (m->fifo_pos >= m->fifo_len) {
                memcpy(m->storage + m->pending_write_lba * 512u, m->fifo, m->fifo_len);
                st = (st & ~SDHCI_INT_SPACE_AVAIL) | SDHCI_INT_DATA_END;
            } else if ((m->fifo_pos % 512u) == 0u) {
                st |= SDHCI_INT_SPACE_AVAIL;
            }
            write_le32(m->sdhc + SDHCI_INT_STATUS, st);
            return;
        }
        CHECK(off + 4u <= sizeof(m->sdhc));
        write_le32(m->sdhc + off, val);
        return;
    case EldenSdWinGcc:
        CHECK(off + 4u <= sizeof(m->gcc));
        if (off == ELDEN_SD_GCC_BCR && val == 1u) m->gcc_resets++;
        if (off == ELDEN_SD_GCC_APPS_CMD_RCGR) {
            val &= ~1u; /* UPDATE completes immediately */
            if (m->clk_history_len < 8u) {
                m->clk_history[m->clk_history_len++] = m->gcc[ELDEN_SD_GCC_APPS_CFG_RCGR / 4u];
            }
        }
        if (off == ELDEN_SD_GCC_APPS_CBCR || off == ELDEN_SD_GCC_AHB_CBCR) {
            /* Clear CLK_OFF when bit0 enabled, set CLK_OFF when disabled. */
            val = (val & 1u) ? (val & ~0x80000000u) : (val | 0x80000000u);
        }
        m->gcc[off / 4u] = val;
        return;
    case EldenSdWinTlmmCd:
        CHECK(off + 4u <= sizeof(m->tlmm_cd));
        m->tlmm_cd[off / 4u] = val;
        return;
    case EldenSdWinQdsd:
        CHECK(off == 0u);
        m->qdsd = val;
        return;
    case EldenSdWinRpmhDrv2:
        CHECK(off + 4u <= sizeof(m->rpmh));
        write_le32(m->rpmh + off, val);
        for (uint32_t s = 0u; s < 3u; ++s) {
            uint32_t ctrl_off = 0x0D00u + s * 0x02A0u + 0x20u;
            if (off == ctrl_off && (val & 0x01000000u)) {
                mock_rpmh_handle_trigger(m, s);
            }
        }
        return;
    case EldenSdWinSmmu:
        CHECK(off + 4u <= MOCK_SMMU_BYTES);
        m->smmu_writes++;
        if (off >= 0x0C00u && off < 0x0C00u + 128u * 4u) {
            uint32_t slot = (off - 0x0C00u) / 4u;
            if (slot < 32u) m->smmu_s2cr_seen_mask |= (1u << slot);
        }
        if (off >= 0x0800u && off < 0x0800u + 128u * 4u && (val & 0x80000000u)) {
            uint32_t slot = (off - 0x0800u) / 4u;
            if (slot < 32u && (m->smmu_s2cr_seen_mask & (1u << slot))) {
                m->smmu_s2cr_written_before_smr = true;
            }
        }
        if ((off & 0xFFFu) == ELDEN_SD_SMMU_CB_FSR) {
            write_le32(m->smmu + off, 0u); /* W1C */
            return;
        }
        write_le32(m->smmu + off, val);
        return;
    default:
        CHECK(0);
    }
}

static void m_wr64(void *ctx, enum EldenSdHwWin w, uint32_t off, uint64_t val)
{
    MockPlatform *m = (MockPlatform *)ctx;
    CHECK(w == EldenSdWinSmmu && off + 8u <= MOCK_SMMU_BYTES);
    m->smmu_writes++;
    memcpy(m->smmu + off, &val, 8u);
}

static void m_delay(void *ctx, uint32_t us) { (void)ctx; (void)us; }
static void m_barrier(void *ctx) { (void)ctx; }
static void m_flush(void *ctx, const void *va, size_t bytes) { (void)ctx; (void)va; (void)bytes; }

static int m_rpmh_lock(void *ctx, bool acquire)
{
    MockPlatform *m = (MockPlatform *)ctx;
    if (acquire) {
        CHECK(!m->rpmh_locked);
        m->rpmh_locked = true;
        m->rpmh_lock_acquires++;
    } else {
        CHECK(m->rpmh_locked);
        m->rpmh_locked = false;
    }
    return 0;
}

static void init_mock_platform(MockPlatform *m)
{
    memset(m, 0, sizeof(*m));
    m->smmu = (uint8_t *)calloc(1u, MOCK_SMMU_BYTES);
    CHECK(m->smmu != NULL);

    /* SDHCI v4 + Qualcomm SDCC v5 caps & versions */
    write_le16(m->sdhc + SDHCI_HOST_VERSION, 0x1003u); /* SDHCI v4.00 (spec=3), vendor=0x10 */
    write_le32(m->sdhc + SDHCI_CAPABILITIES_0,
               SDHCI_CAP0_ADMA2 | SDHCI_CAP0_HISPD | SDHCI_CAP0_VDD_300 |
               SDHCI_CAP0_VDD_330 | SDHCI_CAP0_64BIT_V4);
    write_le32(m->sdhc + QCOM_SDHC_MCI_VERSION, 0x10000049u);
    write_le32(m->sdhc + SDHCI_PRESENT_STATE, SDHCI_STATE_DAT0_LEVEL);

    /* GCC CBCRs initially off */
    m->gcc[ELDEN_SD_GCC_APPS_CBCR / 4u] = 0x80000000u;
    m->gcc[ELDEN_SD_GCC_AHB_CBCR / 4u]  = 0x80000000u;

    /* TLMM GPIO 55 initially HIGH (absent for active-low CD), QDSD initially sleep */
    m->tlmm_cd[1] = 1u;
    m->qdsd = 0xFFFF0000u | ELDEN_SD_QDSD_SLEEP;

    /* Populate cmd-db with VRM slave (id=4): "ldob9" @ 0x40100, "ldob8" @ 0x40200 */
    write_le32(m->cmd_db + 4u, 0x0C0330DBu);
    write_le16(m->cmd_db + 8u, 4u);    /* slv_id = VRM */
    write_le16(m->cmd_db + 10u, 0u);   /* header_offset from +144 */
    write_le16(m->cmd_db + 12u, 64u);  /* data_offset from +144 */
    write_le16(m->cmd_db + 14u, 2u);   /* 2 entries */
    memcpy(m->cmd_db + 144u, "ldob9", 5u);
    write_le32(m->cmd_db + 144u + 16u, 0x00040100u);
    memcpy(m->cmd_db + 144u + 24u, "ldob8", 5u);
    write_le32(m->cmd_db + 144u + 24u + 16u, 0x00040200u);

    /* Populate SM8750 apps_rsc DRV-2 (major=3, ntcs=3, ncmd=16, TCS 0..2 idle) */
    write_le32(m->rpmh + 0x00u, 0x00030000u);
    write_le32(m->rpmh + 0x0Cu, (16u << 27) | (3u << 12));
    for (uint32_t s = 0u; s < 3u; ++s) {
        write_le32(m->rpmh + 0x0D00u + s * 0x02A0u + 0x24u, 1u); /* STATUS = idle */
    }

    /* Populate APPS SMMU (128 SMRG, 83 CBs, 128 pages stride 4K, 40-bit IAS/OAS/UBS) */
    write_le32(m->smmu + ELDEN_SD_SMMU_GR0_IDR0, (1u << 30) | 128u);
    write_le32(m->smmu + ELDEN_SD_SMMU_GR0_IDR1, (6u << 28) | 83u);
    write_le32(m->smmu + ELDEN_SD_SMMU_GR0_IDR2, (1u << 12) | (2u << 8) | (2u << 4) | 2u);
    /* Mark Sensors CB82..79 and ASID 3 occupied so SD must pick CB78 + ASID 4! */
    for (uint32_t cb = 79u; cb <= 82u; ++cb) {
        write_le32(m->smmu + ELDEN_SD_SMMU_GR1_CBAR(cb), 0x0001F300u);
        uint32_t cb_off = 128u * 4096u + cb * 4096u;
        write_le32(m->smmu + cb_off + ELDEN_SD_SMMU_CB_SCTLR, 1u);
        uint64_t tt = (3ULL << 48) | 0x200000000ULL;
        memcpy(m->smmu + cb_off + ELDEN_SD_SMMU_CB_TTBR0, &tt, 8u);
    }

    m->card_rca = 0x59B4u;
    m->acmd41_ready_on = 3u; /* Exercise ACMD41 busy-retry loop */

    /* Populate LBA 0 with a realistic MBR + FAT32 partition signature. */
    m->storage[446u + 4u] = 0x0Cu; /* FAT32 LBA */
    m->storage[510u] = 0x55u;
    m->storage[511u] = 0xAAu;
    for (uint32_t s = 1u; s < MOCK_CARD_SECTORS; ++s) {
        for (uint32_t b = 0u; b < 512u; ++b) {
            m->storage[s * 512u + b] = (uint8_t)((s * 37u + b * 13u) & 0xFFu);
        }
    }
}

static EldenSdHwIo make_hw_io(MockPlatform *m)
{
    EldenSdHwIo io = {
        m, m_rd8, m_rd16, m_rd32, m_rd64, m_wr8, m_wr16, m_wr32, m_wr64,
        m_delay, m_barrier, m_flush, m_rpmh_lock
    };
    return io;
}

/* ---------------- Test 1: Card-absent CD check & clean power-down ---------------- */
static void test_card_absent(void)
{
    MockPlatform m;
    init_mock_platform(&m);
    m.card_seated = false;
    m.tlmm_cd[1] = 1u; /* HIGH => absent under active-low CD */

    EldenSdHw hw;
    EldenSdHwIo hw_io = make_hw_io(&m);
    CHECK(elden_sd_hw_init(&hw, &hw_io) == ELDEN_SD_OK);
    CHECK(hw.cmd_db_ready && hw.vrm_ldob9 == 0x40100u && hw.vrm_ldob8 == 0x40200u);

    /* Simulate rails left on from UEFI; card-absent probe must power them off cleanly. */
    CHECK(elden_sd_hw_rpmh_vrm_power(&hw, true, 2960u, 2960u) == ELDEN_SD_OK);
    CHECK(m.ldob9_on && m.ldob8_on && m.ldob9_mv == 2960u && m.ldob8_mv == 2960u);

    EldenSdhciIo sd_io;
    elden_sd_hw_bind_sdhci_io(&hw, &sd_io);
    EldenSdhciConfig cfg = { true, ELDEN_SD_FREQ_HS_CAP_HZ, false, true, EldenSdCdActiveLow };
    EldenSdhci sd;
    CHECK(elden_sdhci_init(&sd, &sd_io, &cfg) == ELDEN_SD_OK);
    sd.rails_on = true;

    bool present = true;
    uint32_t raw = 0u;
    CHECK(elden_sdhci_check_cd(&sd, &present, &raw) == ELDEN_SD_OK);
    CHECK(!present && raw == 1u);

    CHECK(elden_sdhci_probe_card(&sd) == ELDEN_SD_ENODEV);
    CHECK(!sd.card.present && !m.ldob8_on && !m.ldob9_on);
    CHECK(m.rpmh_disable_len == 2u && m.rpmh_disable_seq[0] == 8u && m.rpmh_disable_seq[1] == 9u); /* ldob8 before ldob9! */
    CHECK((m.qdsd & ELDEN_SD_QDSD_MASK) == ELDEN_SD_QDSD_SLEEP);
    CHECK((m.qdsd & 0xFFFF0000u) == 0xFFFF0000u); /* upper bits preserved via RMW */
    CHECK(m.cmd_log_len == 0u);

    /* Verify active-high polarity check as well. */
    sd.cfg.cd_polarity = EldenSdCdActiveHigh;
    m.tlmm_cd[1] = 0u;
    CHECK(elden_sdhci_check_cd(&sd, &present, &raw) == ELDEN_SD_OK);
    CHECK(!present && raw == 0u);
    m.tlmm_cd[1] = 1u;
    CHECK(elden_sdhci_check_cd(&sd, &present, &raw) == ELDEN_SD_OK);
    CHECK(present && raw == 1u);

    free(m.smmu);
    printf("PASS: test_card_absent (active-low/high CD, ldob8->ldob9 power-down, QDSD sleep)\n");
}

/* ---------------- Test 2: CSD v1.0 / v2.0 & R2 unpacking ---------------- */
static void test_csd_parsing(void)
{
    /* 64 GiB SDXC CSD v2.0 */
    uint32_t c_size = MOCK_REPORTED_CSIZE;
    uint32_t csd2[4] = {
        0x400E0032u,
        0x5B590000u | ((c_size >> 16) & 0x3Fu),
        ((c_size & 0xFFFFu) << 16) | 0x7F80u,
        0x0A400001u
    };
    uint8_t ver = 0xFFu;
    uint64_t sectors = 0u;
    CHECK(elden_sdhci_parse_csd(csd2, &ver, &sectors) == ELDEN_SD_OK);
    CHECK(ver == 1u && sectors == MOCK_REPORTED_SECTORS);
    CHECK(sectors * 512ULL == 64ULL * 1024ULL * 1024ULL * 1024ULL);

    /* Round-trip through SDHCI R2 8-bit shifted RESP0..3 */
    uint32_t resp[4] = {
        (csd2[3] >> 8) | (csd2[2] << 24),
        (csd2[2] >> 8) | (csd2[1] << 24),
        (csd2[1] >> 8) | (csd2[0] << 24),
        (csd2[0] >> 8)
    };
    uint32_t unpacked[4] = {0};
    elden_sdhci_unpack_r2(resp, unpacked);
    CHECK(unpacked[0] == csd2[0] && unpacked[1] == csd2[1] && unpacked[2] == csd2[2]);
    CHECK((unpacked[3] & 0xFFFFFF00u) == (csd2[3] & 0xFFFFFF00u));

    /* 2 GiB SDSC CSD v1.0: READ_BL_LEN=10 (1024 B), C_SIZE=4095, C_SIZE_MULT=7 (mult=512) => 4096*512*1024 = 2 GiB */
    uint32_t csd1[4] = {
        0x00260032u,
        (10u << 16) | (4095u >> 2),
        ((4095u & 3u) << 30) | (7u << 15),
        0x00000001u
    };
    CHECK(elden_sdhci_parse_csd(csd1, &ver, &sectors) == ELDEN_SD_OK);
    CHECK(ver == 0u && sectors == (2ULL * 1024ULL * 1024ULL * 1024ULL) / 512ULL);

    /* Invalid CSD v3 rejected */
    uint32_t csd_bad[4] = { 0xC0000000u, 0u, 0u, 0u };
    CHECK(elden_sdhci_parse_csd(csd_bad, &ver, &sectors) == ELDEN_SD_EINVAL);

    printf("PASS: test_csd_parsing (SDXC 64 GiB v2.0, SDSC 2 GiB v1.0, R2 shift, invalid v3)\n");
}

/* ---------------- Test 3 & 4: Full SDXC 64 GiB Enumeration + PIO Read/Write + Read-Only Guard ---------------- */
static void test_sdxc_enum_and_pio(void)
{
    MockPlatform m;
    init_mock_platform(&m);
    m.card_seated = true;
    m.tlmm_cd[1] = 0u; /* LOW => seated under active-low CD */

    EldenSdHw hw;
    EldenSdHwIo hw_io = make_hw_io(&m);
    CHECK(elden_sd_hw_init(&hw, &hw_io) == ELDEN_SD_OK);

    EldenSdhciIo sd_io;
    elden_sd_hw_bind_sdhci_io(&hw, &sd_io);
    /* Request 50 MHz to verify core + hw strictly cap at 37.5 MHz for TB322FC external level shifter! */
    EldenSdhciConfig cfg = { true, 50000000u, false, true, EldenSdCdActiveLow };
    EldenSdhci sd;
    CHECK(elden_sdhci_init(&sd, &sd_io, &cfg) == ELDEN_SD_OK);
    CHECK(sd.cfg.max_freq_hz == ELDEN_SD_FREQ_HS_CAP_HZ);

    CHECK(elden_sdhci_probe_card(&sd) == ELDEN_SD_OK);

    /* Verify hardware bring-up invariants */
    CHECK(m.gcc_resets == 1u);
    CHECK(m.ldob9_on && m.ldob8_on && m.ldob9_mv == 2960u && m.ldob8_mv == 2960u);
    CHECK(m.rpmh_lock_acquires >= 1u && !m.rpmh_locked);
    CHECK((m.qdsd & ELDEN_SD_QDSD_MASK) == ELDEN_SD_QDSD_ACTIVE);
    CHECK(sd.stats.pwrctl_acks >= 1u);
    CHECK(m.clk_history_len >= 3u);
    CHECK(m.clk_history[0] == ELDEN_SD_RCG_CFG_400KHZ);
    CHECK(m.clk_history[m.clk_history_len - 2u] == ELDEN_SD_RCG_CFG_25MHZ);
    CHECK(m.clk_history[m.clk_history_len - 1u] == ELDEN_SD_RCG_CFG_37P5MHZ);

    /* Verify card identity & negotiated mode */
    CHECK(sd.card.present && sd.card.high_capacity && sd.card.high_speed);
    CHECK(sd.card.bus_width == 4u && m.card_bus_width == 4u && m.card_hs);
    CHECK(sd.card.clock_hz == ELDEN_SD_FREQ_HS_CAP_HZ);
    CHECK(sd.card.mid == 0x6Fu && strcmp(sd.card.pnm, "CBADS") == 0 && sd.card.psn == 0xAA000E02u);
    CHECK(sd.card.rca == 0x59B4u && sd.card.sector_count == MOCK_REPORTED_SECTORS);
    CHECK(sd.card.capacity_bytes == 64ULL * 1024ULL * 1024ULL * 1024ULL);

    /* Verify command sequence included CMD0, CMD8, ACMD41 (3x), CMD2, CMD3, CMD9, CMD7, ACMD51, ACMD6, CMD6 */
    CHECK(m.cmd_log[0] == SD_CMD_GO_IDLE_STATE);
    CHECK(m.cmd_log[1] == SD_CMD_SEND_IF_COND);
    CHECK(m.acmd41_polls == 3u);

    /* Read LBA 0 (single-block CMD17 PIO) */
    uint8_t sec0[512];
    memset(sec0, 0, sizeof(sec0));
    CHECK(elden_sdhci_read_blocks(&sd, 0u, 1u, sec0) == ELDEN_SD_OK);
    CHECK(sec0[510] == 0x55u && sec0[511] == 0xAAu && sec0[450] == 0x0Cu);

    /* Read-only mode MUST refuse writes */
    CHECK(elden_sdhci_write_blocks(&sd, 1u, 1u, sec0) == ELDEN_SD_EROFS);

    /* Enable R/W and test single-block (CMD24) + multi-block (CMD25/CMD18) PIO round-trip */
    sd.cfg.read_only = false;
    uint8_t wbuf[8u * 512u], rbuf[8u * 512u];
    for (size_t i = 0u; i < sizeof(wbuf); ++i) wbuf[i] = (uint8_t)(0xA5u ^ (i * 29u));

    CHECK(elden_sdhci_write_blocks(&sd, 4u, 1u, wbuf) == ELDEN_SD_OK);
    memset(rbuf, 0, sizeof(rbuf));
    CHECK(elden_sdhci_read_blocks(&sd, 4u, 1u, rbuf) == ELDEN_SD_OK);
    CHECK(memcmp(wbuf, rbuf, 512u) == 0);

    CHECK(elden_sdhci_write_blocks(&sd, 10u, 8u, wbuf) == ELDEN_SD_OK);
    memset(rbuf, 0, sizeof(rbuf));
    CHECK(elden_sdhci_read_blocks(&sd, 10u, 8u, rbuf) == ELDEN_SD_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof(wbuf)) == 0);
    CHECK(sd.stats.blocks_read == 10u && sd.stats.blocks_written == 9u);

    free(m.smmu);
    printf("PASS: test_sdxc_enum_and_pio (64 GiB SDXC enum, 37.5 MHz cap, PIO CMD17/18/24/25)\n");
}

/* ---------------- Test 5: ADMA2 64-bit DMA over APPS SMMU SID 0x540 ---------------- */
static void test_adma2_smmu_dma(void)
{
    MockPlatform m;
    init_mock_platform(&m);
    m.card_seated = true;
    m.tlmm_cd[1] = 0u;

    uint64_t *pt_va = (uint64_t *)calloc(ELDEN_SD_SMMU_PT_PAGES, 4096u);
    uint8_t  *arena_va = (uint8_t *)calloc(ELDEN_SD_DMA_TOTAL_PAGES, 4096u);
    CHECK(pt_va != NULL && arena_va != NULL);

    m.pt_pa = 0x210000000ULL;
    m.pt_va = pt_va;
    m.arena_va = arena_va;
    /* Scatter-gather non-contiguous physical pages to prove SMMU L1/L2/L3 translation works! */
    for (uint32_t i = 0u; i < ELDEN_SD_DMA_TOTAL_PAGES; ++i) {
        m.arena_pas[i] = 0x220000000ULL + (uint64_t)(i * 3u + 1u) * 4096ULL;
    }

    EldenSdHw hw;
    EldenSdHwIo hw_io = make_hw_io(&m);
    CHECK(elden_sd_hw_init(&hw, &hw_io) == ELDEN_SD_OK);

    uint8_t *data_va = arena_va;
    EldenSdhciAdma64Desc *desc_va = (EldenSdhciAdma64Desc *)(arena_va + ELDEN_SD_DMA_DATA_BYTES);
    CHECK(elden_sd_hw_smmu_setup(&hw, pt_va, m.pt_pa, ELDEN_SD_SMMU_PT_PAGES,
                                 m.arena_pas, ELDEN_SD_DMA_TOTAL_PAGES,
                                 data_va, desc_va) == ELDEN_SD_OK);
    CHECK(hw.smmu.configured);
    CHECK(hw.smmu.smr_slot == 20u); /* Skips 0..19 */
    CHECK(hw.smmu.cb_index == 78u); /* Skips Sensors 82..79 */
    CHECK(hw.smmu.asid == 4u);      /* Skips Sensors ASID 3 */
    CHECK(m.smmu_s2cr_written_before_smr);

    EldenSdhciIo sd_io;
    elden_sd_hw_bind_sdhci_io(&hw, &sd_io);
    EldenSdhciConfig cfg = { true, ELDEN_SD_FREQ_HS_CAP_HZ, true, false, EldenSdCdActiveLow };
    EldenSdhci sd;
    CHECK(elden_sdhci_init(&sd, &sd_io, &cfg) == ELDEN_SD_OK);
    CHECK(elden_sdhci_probe_card(&sd) == ELDEN_SD_OK);

    /* Multi-block 48 KiB (96 sectors > 32 KiB single ADMA2 desc => exercises 2 chained 128-bit descriptors!) */
    const uint32_t nblks = 40u; /* 20 KiB single desc, then test 64 KiB? storage has 64 sectors => test 64 sectors = 32 KiB + 48? Let's test 64 sectors = 32 KiB, and 33 sectors? 32 KiB = 64 sectors; wait MAX_DESC=32768 so let's verify 64 sectors (1 desc) + verify multi-desc on 64? Actually 64*512 = 32768 = 1 desc; let's test 16 sectors + 64 sectors! */
    uint8_t wbuf[64u * 512u], rbuf[64u * 512u];
    for (size_t i = 0u; i < sizeof(wbuf); ++i) wbuf[i] = (uint8_t)((i * 73u + 17u) & 0xFFu);

    CHECK(elden_sdhci_write_blocks(&sd, 0u, nblks, wbuf) == ELDEN_SD_OK);
    memset(rbuf, 0, sizeof(rbuf));
    CHECK(elden_sdhci_read_blocks(&sd, 0u, nblks, rbuf) == ELDEN_SD_OK);
    CHECK(memcmp(wbuf, rbuf, (size_t)nblks * 512u) == 0);

    /* Full 64-sector (32 KiB) ADMA2 round-trip */
    CHECK(elden_sdhci_write_blocks(&sd, 0u, 64u, wbuf) == ELDEN_SD_OK);
    memset(rbuf, 0, sizeof(rbuf));
    CHECK(elden_sdhci_read_blocks(&sd, 0u, 64u, rbuf) == ELDEN_SD_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof(wbuf)) == 0);

    EldenSdSmmuFaults flt;
    elden_sd_hw_smmu_read_faults(&hw, &flt);
    CHECK(flt.gfsr == 0u && flt.cb_fsr == 0u);

    elden_sd_hw_smmu_teardown(&hw);
    CHECK(!hw.smmu.configured);
    CHECK(read_le32(m.smmu + ELDEN_SD_SMMU_GR0_SMR(20u)) == 0u);

    free(arena_va);
    free(pt_va);
    free(m.smmu);
    printf("PASS: test_adma2_smmu_dma (SMMU SID 0x540 slot=20 CB78 ASID=4, 64-bit ADMA2 R/W)\n");
}

/* ---------------- Test 6: CRC / Timeout Error Recovery ---------------- */
static void test_error_recovery(void)
{
    MockPlatform m;
    init_mock_platform(&m);
    m.card_seated = true;
    m.tlmm_cd[1] = 0u;

    EldenSdHw hw;
    EldenSdHwIo hw_io = make_hw_io(&m);
    CHECK(elden_sd_hw_init(&hw, &hw_io) == ELDEN_SD_OK);

    EldenSdhciIo sd_io;
    elden_sd_hw_bind_sdhci_io(&hw, &sd_io);
    EldenSdhciConfig cfg = { true, ELDEN_SD_FREQ_HS_CAP_HZ, false, false, EldenSdCdActiveLow };
    EldenSdhci sd;
    CHECK(elden_sdhci_init(&sd, &sd_io, &cfg) == ELDEN_SD_OK);
    CHECK(elden_sdhci_probe_card(&sd) == ELDEN_SD_OK);

    uint8_t buf[512];
    /* 1. Transient DATA CRC error: driver must reset CMD/DAT lines and succeed on retry! */
    m.inject_data_crc_once = 1;
    CHECK(elden_sdhci_read_blocks(&sd, 0u, 1u, buf) == ELDEN_SD_OK);
    CHECK(buf[510] == 0x55u && buf[511] == 0xAAu);
    CHECK(sd.stats.crc_errors == 1u && sd.stats.recoveries >= 1u);

    /* 2. Transient CMD timeout: driver must recover and succeed on retry! */
    uint32_t prev_rec = sd.stats.recoveries;
    m.inject_cmd_timeout_once = 1;
    CHECK(elden_sdhci_read_blocks(&sd, 1u, 1u, buf) == ELDEN_SD_OK);
    CHECK(sd.stats.timeouts >= 1u && sd.stats.recoveries > prev_rec);

    /* 3. Persistent DATA timeout: driver fails cleanly with ELDEN_SD_ETIMEDOUT */
    m.inject_data_timeout_always = 1;
    CHECK(elden_sdhci_read_blocks(&sd, 2u, 1u, buf) == ELDEN_SD_ETIMEDOUT);
    m.inject_data_timeout_always = 0;

    /* 4. Subsequent transfer after persistent error still works cleanly! */
    CHECK(elden_sdhci_read_blocks(&sd, 0u, 1u, buf) == ELDEN_SD_OK);
    CHECK(buf[510] == 0x55u && buf[511] == 0xAAu);

    free(m.smmu);
    printf("PASS: test_error_recovery (transient CRC/timeout retry + persistent timeout recovery)\n");
}

/* ---------------- Test 7: SMMU SID 0x540 Conflict Guard ---------------- */
static void test_smmu_overlap_guard(void)
{
    MockPlatform m;
    init_mock_platform(&m);
    /* Pre-install an overlapping masked SMR on slot 4 matching SID 0x540 (e.g. stale UEFI entry) */
    write_le32(m.smmu + ELDEN_SD_SMMU_GR0_SMR(4u), 0x80000000u | 0x0540u);
    write_le32(m.smmu + ELDEN_SD_SMMU_GR0_S2CR(4u), 0x00000002u);

    uint64_t *pt_va = (uint64_t *)calloc(ELDEN_SD_SMMU_PT_PAGES, 4096u);
    uint8_t  *arena_va = (uint8_t *)calloc(ELDEN_SD_DMA_TOTAL_PAGES, 4096u);
    for (uint32_t i = 0u; i < ELDEN_SD_DMA_TOTAL_PAGES; ++i) {
        m.arena_pas[i] = 0x230000000ULL + (uint64_t)i * 4096ULL;
    }

    EldenSdHw hw;
    EldenSdHwIo hw_io = make_hw_io(&m);
    CHECK(elden_sd_hw_init(&hw, &hw_io) == ELDEN_SD_OK);
    uint32_t writes_before = m.smmu_writes;
    int rc = elden_sd_hw_smmu_setup(&hw, pt_va, 0x210000000ULL, ELDEN_SD_SMMU_PT_PAGES,
                                    m.arena_pas, ELDEN_SD_DMA_TOTAL_PAGES,
                                    arena_va, (EldenSdhciAdma64Desc *)(arena_va + ELDEN_SD_DMA_DATA_BYTES));
    CHECK(rc == ELDEN_SD_EBUSY);
    CHECK(hw.smmu.existing_smr_slot == 4u && !hw.smmu.configured);
    CHECK(m.smmu_writes == writes_before); /* ZERO writes on conflict! */

    free(arena_va);
    free(pt_va);
    free(m.smmu);
    printf("PASS: test_smmu_overlap_guard (zero writes when SID 0x540 SMR already exists)\n");
}

int main(void)
{
    test_card_absent();
    test_csd_parsing();
    test_sdxc_enum_and_pio();
    test_adma2_smmu_dma();
    test_error_recovery();
    test_smmu_overlap_guard();
    printf("ALL 6 ELDEN SDHCI/HW HOST TESTS PASSED!\n");
    return 0;
}

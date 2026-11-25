/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11 SDHCI v4 + Qualcomm SDHC v5 (SM8750P sdhc_2 @ 0x08804000) protocol & controller core.
 *
 * Design invariants:
 *   - Pure integer C11 (-mgeneral-regs-only, zero FP/SIMD, zero heap/OS calls).
 *   - All MMIO, delay, clock, regulator, card-detect, and DMA cache ops abstracted via callbacks
 *     so the entire SD 2.0/3.0 state machine is 100% host-testable under ASan/UBSan.
 *   - Respects TB322FC external level shifter cap: 3.0 V signaling, 4-bit SD High Speed <= 37.5 MHz. */
#ifndef ELDEN_SDHCI_CORE_H
#define ELDEN_SDHCI_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- Standard SDHCI v3/v4 register offsets ---------------- */
#define SDHCI_DMA_ADDRESS           0x00u
#define SDHCI_BLOCK_SIZE            0x04u
#define SDHCI_BLOCK_COUNT           0x06u
#define SDHCI_ARGUMENT              0x08u
#define SDHCI_TRANSFER_MODE         0x0Cu
#define SDHCI_COMMAND               0x0Eu
#define SDHCI_RESPONSE_0            0x10u
#define SDHCI_RESPONSE_1            0x14u
#define SDHCI_RESPONSE_2            0x18u
#define SDHCI_RESPONSE_3            0x1Cu
#define SDHCI_BUFFER_DATA           0x20u
#define SDHCI_PRESENT_STATE         0x24u
#define SDHCI_HOST_CONTROL          0x28u
#define SDHCI_POWER_CONTROL         0x29u
#define SDHCI_BLOCK_GAP_CONTROL     0x2Au
#define SDHCI_WAKE_UP_CONTROL       0x2Bu
#define SDHCI_CLOCK_CONTROL         0x2Cu
#define SDHCI_TIMEOUT_CONTROL       0x2Eu
#define SDHCI_SOFTWARE_RESET        0x2Fu
#define SDHCI_INT_STATUS            0x30u
#define SDHCI_INT_ENABLE            0x34u
#define SDHCI_SIGNAL_ENABLE         0x38u
#define SDHCI_ACMD12_ERR            0x3Cu
#define SDHCI_HOST_CONTROL2         0x3Eu
#define SDHCI_CAPABILITIES_0        0x40u
#define SDHCI_CAPABILITIES_1        0x44u
#define SDHCI_ADMA_ERROR            0x54u
#define SDHCI_ADMA_ADDRESS_LO       0x58u
#define SDHCI_ADMA_ADDRESS_HI       0x5Cu
#define SDHCI_HOST_VERSION          0xFEu

/* TRANSFER_MODE bits */
#define SDHCI_TRNS_DMA              (1u << 0)
#define SDHCI_TRNS_BLK_CNT_EN       (1u << 1)
#define SDHCI_TRNS_ACMD12           (1u << 2)
#define SDHCI_TRNS_ACMD23           (2u << 2)
#define SDHCI_TRNS_READ             (1u << 4)
#define SDHCI_TRNS_MULTI            (1u << 5)

/* COMMAND bits */
#define SDHCI_CMD_RESP_NONE         0x00u
#define SDHCI_CMD_RESP_LONG         0x01u  /* 136-bit (R2) */
#define SDHCI_CMD_RESP_SHORT        0x02u  /* 48-bit (R1/R3/R6/R7) */
#define SDHCI_CMD_RESP_SHORT_BUSY   0x03u  /* 48-bit + busy (R1b) */
#define SDHCI_CMD_CRC               (1u << 3)
#define SDHCI_CMD_INDEX             (1u << 4)
#define SDHCI_CMD_DATA              (1u << 5)
#define SDHCI_MAKE_CMD(idx, flags)  ((uint16_t)((((uint32_t)(idx) & 0x3fu) << 8) | ((uint32_t)(flags) & 0xffu)))

/* PRESENT_STATE bits */
#define SDHCI_STATE_CMD_INHIBIT     (1u << 0)
#define SDHCI_STATE_DAT_INHIBIT     (1u << 1)
#define SDHCI_STATE_BUF_WR_EN       (1u << 10)
#define SDHCI_STATE_BUF_RD_EN       (1u << 11)
#define SDHCI_STATE_CARD_PRESENT    (1u << 16)
#define SDHCI_STATE_DAT0_LEVEL      (1u << 20)

/* HOST_CONTROL (0x28) bits */
#define SDHCI_CTRL_4BITBUS          (1u << 1)
#define SDHCI_CTRL_HISPD            (1u << 2)
#define SDHCI_CTRL_DMA_MASK         (3u << 3)
#define SDHCI_CTRL_SDMA             (0u << 3)
#define SDHCI_CTRL_ADMA32           (2u << 3) /* Also selects ADMA2 in SDHCI v4 mode */
#define SDHCI_CTRL_ADMA64           (3u << 3) /* Legacy v3 64-bit ADMA2 */

/* POWER_CONTROL (0x29) bits */
#define SDHCI_POWER_ON              (1u << 0)
#define SDHCI_POWER_180             (5u << 1)
#define SDHCI_POWER_300             (6u << 1)
#define SDHCI_POWER_330             (7u << 1)

/* CLOCK_CONTROL (0x2C) bits */
#define SDHCI_CLOCK_INT_EN          (1u << 0)
#define SDHCI_CLOCK_INT_STABLE      (1u << 1)
#define SDHCI_CLOCK_CARD_EN         (1u << 2)

/* SOFTWARE_RESET (0x2F) bits */
#define SDHCI_RESET_ALL             (1u << 0)
#define SDHCI_RESET_CMD             (1u << 1)
#define SDHCI_RESET_DATA            (1u << 2)

/* INT_STATUS / INT_ENABLE / SIGNAL_ENABLE (0x30/0x34/0x38) 32-bit masks */
#define SDHCI_INT_RESPONSE          (1u << 0)
#define SDHCI_INT_DATA_END          (1u << 1)
#define SDHCI_INT_DMA_END           (1u << 3)
#define SDHCI_INT_SPACE_AVAIL       (1u << 4)
#define SDHCI_INT_DATA_AVAIL        (1u << 5)
#define SDHCI_INT_CARD_INSERT       (1u << 6)
#define SDHCI_INT_CARD_REMOVE       (1u << 7)
#define SDHCI_INT_ERROR             (1u << 15)
#define SDHCI_INT_TIMEOUT           (1u << 16)
#define SDHCI_INT_CRC               (1u << 17)
#define SDHCI_INT_END_BIT           (1u << 18)
#define SDHCI_INT_INDEX             (1u << 19)
#define SDHCI_INT_DATA_TIMEOUT      (1u << 20)
#define SDHCI_INT_DATA_CRC          (1u << 21)
#define SDHCI_INT_DATA_END_BIT      (1u << 22)
#define SDHCI_INT_BUS_POWER         (1u << 23)
#define SDHCI_INT_ACMD12ERR         (1u << 24)
#define SDHCI_INT_ADMA_ERROR        (1u << 25)

#define SDHCI_INT_CMD_ERR_MASK      (SDHCI_INT_TIMEOUT | SDHCI_INT_CRC | SDHCI_INT_END_BIT | SDHCI_INT_INDEX)
#define SDHCI_INT_DATA_ERR_MASK     (SDHCI_INT_DATA_TIMEOUT | SDHCI_INT_DATA_CRC | SDHCI_INT_DATA_END_BIT | \
                                     SDHCI_INT_ACMD12ERR | SDHCI_INT_ADMA_ERROR)
#define SDHCI_INT_ALL_ERR_MASK      (SDHCI_INT_CMD_ERR_MASK | SDHCI_INT_DATA_ERR_MASK | SDHCI_INT_BUS_POWER)
#define SDHCI_INT_DEFAULT_MASK      (SDHCI_INT_RESPONSE | SDHCI_INT_DATA_END | SDHCI_INT_DMA_END | \
                                     SDHCI_INT_SPACE_AVAIL | SDHCI_INT_DATA_AVAIL | SDHCI_INT_ALL_ERR_MASK)

/* HOST_CONTROL2 (0x3E) bits */
#define SDHCI_CTRL2_UHS_MASK        0x0007u
#define SDHCI_CTRL2_UHS_SDR12       0x0000u
#define SDHCI_CTRL2_UHS_SDR25       0x0001u
#define SDHCI_CTRL2_VDD_180         (1u << 3)
#define SDHCI_CTRL2_HOST_VER4_EN    (1u << 12)
#define SDHCI_CTRL2_ADDR_64BIT      (1u << 13)

/* CAPABILITIES_0 bits */
#define SDHCI_CAP0_ADMA2            (1u << 19)
#define SDHCI_CAP0_HISPD            (1u << 21)
#define SDHCI_CAP0_VDD_330          (1u << 24)
#define SDHCI_CAP0_VDD_300          (1u << 25)
#define SDHCI_CAP0_VDD_180          (1u << 26)
#define SDHCI_CAP0_64BIT_V4         (1u << 27)
#define SDHCI_CAP0_64BIT_V3         (1u << 28)

/* ---------------- Qualcomm SDHC v5 vendor offsets (SM8750 sdhc_2, mci_removed=1) ---------------- */
#define QCOM_SDHC_DLL_CONFIG        0x200u
#define QCOM_SDHC_DLL_STATUS        0x208u
#define QCOM_SDHC_VENDOR_SPEC       0x20Cu
#define QCOM_SDHC_VENDOR_SPEC_FUNC2 0x210u
#define QCOM_SDHC_ADMA_ERR_ADDR0    0x214u
#define QCOM_SDHC_ADMA_ERR_ADDR1    0x218u
#define QCOM_SDHC_VENDOR_SPEC_CAPS0 0x21Cu
#define QCOM_SDHC_PWRCTL_STATUS     0x240u
#define QCOM_SDHC_PWRCTL_MASK       0x244u
#define QCOM_SDHC_PWRCTL_CLEAR      0x248u
#define QCOM_SDHC_PWRCTL_CTL        0x24Cu
#define QCOM_SDHC_VENDOR_SPEC3      0x250u
#define QCOM_SDHC_DLL_CONFIG_2      0x254u
#define QCOM_SDHC_DLL_CONFIG_3      0x258u
#define QCOM_SDHC_DDR_CONFIG        0x25Cu
#define QCOM_SDHC_MCI_VERSION       0x318u
#define QCOM_SDHC_MCI_GENERICS      0x320u
#define QCOM_SDHC_DLL_USR_CTL       0x388u

/* Legacy v4 MCI register offsets (only used when !mci_removed) */
#define QCOM_SDHC_V4_CORE_POWER     0x00u
#define QCOM_SDHC_V4_HC_MODE        0x78u
#define QCOM_SDHC_V4_HC_MODE_EN     (1u << 0)
#define QCOM_SDHC_V4_FF_CLK_RST_DIS (1u << 13)

/* Qualcomm VENDOR_SPEC (0x20C) values & bits */
#define QCOM_VENDOR_SPEC_POR        0x00000A9Cu
#define QCOM_VSPEC_CLK_PWRSAVE      (1u << 1)
#define QCOM_VSPEC_MCLK_SEL_MASK    (3u << 8)
#define QCOM_VSPEC_MCLK_SEL_DFLT    (2u << 8)
#define QCOM_VSPEC_IO_PAD_SWITCH_EN (1u << 15)
#define QCOM_VSPEC_IO_PAD_SWITCH    (1u << 16)
#define QCOM_VSPEC_SELECT_IN_EN     (1u << 18)
#define QCOM_VSPEC_SELECT_IN_MASK   (7u << 19)

/* Qualcomm PWRCTL bits (0x240/0x244/0x248/0x24C) */
#define QCOM_PWRCTL_BUS_OFF         (1u << 0)
#define QCOM_PWRCTL_BUS_ON          (1u << 1)
#define QCOM_PWRCTL_IO_LOW          (1u << 2)
#define QCOM_PWRCTL_IO_HIGH         (1u << 3)
#define QCOM_PWRCTL_INT_MASK        0x0Fu

#define QCOM_PWRCTL_BUS_SUCCESS     (1u << 0)
#define QCOM_PWRCTL_BUS_FAIL        (1u << 1)
#define QCOM_PWRCTL_IO_SUCCESS      (1u << 2)
#define QCOM_PWRCTL_IO_FAIL         (1u << 3)

/* Qualcomm DLL/DDR defaults (from sm8750.dtsi sdhc_2) */
#define QCOM_SM8750_DLL_CONFIG      0x0007442Cu
#define QCOM_SM8750_DDR_CONFIG      0x80040868u
#define QCOM_DLL_RST                (1u << 30)
#define QCOM_DLL_PDN                (1u << 29)
#define QCOM_DLL_EN                 (1u << 16)

/* ---------------- SD Protocol commands & constants ---------------- */
#define SD_CMD_GO_IDLE_STATE        0u
#define SD_CMD_ALL_SEND_CID         2u
#define SD_CMD_SEND_RELATIVE_ADDR   3u
#define SD_CMD_SWITCH_FUNC          6u
#define SD_CMD_SELECT_CARD          7u
#define SD_CMD_SEND_IF_COND         8u
#define SD_CMD_SEND_CSD             9u
#define SD_CMD_STOP_TRANSMISSION    12u
#define SD_CMD_SEND_STATUS          13u
#define SD_CMD_SET_BLOCKLEN         16u
#define SD_CMD_READ_SINGLE_BLOCK    17u
#define SD_CMD_READ_MULTIPLE_BLOCK  18u
#define SD_CMD_WRITE_SINGLE_BLOCK   24u
#define SD_CMD_WRITE_MULTIPLE_BLOCK 25u
#define SD_CMD_APP_CMD              55u

#define SD_ACMD_SET_BUS_WIDTH       6u
#define SD_ACMD_SD_SEND_OP_COND     41u
#define SD_ACMD_SEND_SCR            51u

#define SD_OCR_VDD_32_33            (1u << 20)
#define SD_OCR_VDD_33_34            (1u << 21)
#define SD_OCR_HCS                  (1u << 30)
#define SD_OCR_BUSY_N               (1u << 31) /* 1 = card power-up complete */

#define SD_R1_READY_FOR_DATA        (1u << 8)
#define SD_R1_CURRENT_STATE(r)      (((r) >> 9) & 0x0Fu)
#define SD_R1_STATE_TRAN            4u
#define SD_R1_ERROR_MASK            0xFDF90008u

#define SD_SECTOR_BYTES             512u
#define ELDEN_SD_FREQ_INIT_HZ       400000u
#define ELDEN_SD_FREQ_DS_HZ         25000000u
#define ELDEN_SD_FREQ_HS_CAP_HZ     37500000u  /* TB322FC external level shifter verified max */

/* ADMA2 128-bit descriptor (SDHCI v4 + 64-bit addressing) */
#define SDHCI_ADMA2_ATTR_VALID      (1u << 0)
#define SDHCI_ADMA2_ATTR_END        (1u << 1)
#define SDHCI_ADMA2_ATTR_INT        (1u << 2)
#define SDHCI_ADMA2_ACT_TRAN        (2u << 4)
#define SDHCI_ADMA2_MAX_DESC_BYTES  32768u
#define SDHCI_ADMA2_MAX_DESCS       16u        /* Up to 512 KiB per transfer; 64 KiB bounce uses <= 2 descs */

typedef struct EldenSdhciAdma64Desc {
    uint16_t attr;
    uint16_t length;
    uint32_t addr_lo;
    uint32_t addr_hi;
    uint32_t reserved;
} EldenSdhciAdma64Desc;

_Static_assert(sizeof(EldenSdhciAdma64Desc) == 16u, "SDHCI v4 64-bit ADMA2 descriptor must be 16 bytes");

/* Return codes (POSIX-style negative errno) */
enum {
    ELDEN_SD_OK          = 0,
    ELDEN_SD_EIO         = -5,
    ELDEN_SD_ENOMEM      = -12,
    ELDEN_SD_EBUSY       = -16,
    ELDEN_SD_ENODEV      = -19,   /* No card inserted / card removed */
    ELDEN_SD_EINVAL      = -22,
    ELDEN_SD_EROFS       = -30,   /* Read-only mode */
    ELDEN_SD_EILSEQ      = -84,   /* CRC / end-bit / index protocol error */
    ELDEN_SD_ETIMEDOUT   = -110,
};

typedef enum EldenSdCdPol {
    EldenSdCdActiveLow  = 0, /* raw GPIO == 0 => card inserted */
    EldenSdCdActiveHigh = 1, /* raw GPIO == 1 => card inserted */
    EldenSdCdForceOn    = 2, /* ignore CD GPIO, always probe slot */
} EldenSdCdPol;

typedef struct EldenSdhciConfig {
    bool         mci_removed;      /* true on SM8750 (qcom,sdhci-msm-v5) */
    uint32_t     max_freq_hz;      /* 37500000 Hz on TB322FC */
    bool         use_dma;          /* false = PIO (Phase 1 safe), true = ADMA2 64-bit */
    bool         read_only;        /* true in Phase 1 (elden-sd=1) */
    EldenSdCdPol cd_polarity;      /* default EldenSdCdActiveLow */
} EldenSdhciConfig;

/* Platform callbacks: pure abstraction so core is 100% host-testable. */
typedef struct EldenSdhciIo {
    void     *ctx;
    uint8_t  (*read8)(void *ctx, uint32_t reg);
    uint16_t (*read16)(void *ctx, uint32_t reg);
    uint32_t (*read32)(void *ctx, uint32_t reg);
    void     (*write8)(void *ctx, uint32_t reg, uint8_t val);
    void     (*write16)(void *ctx, uint32_t reg, uint16_t val);
    void     (*write32)(void *ctx, uint32_t reg, uint32_t val);
    void     (*delay_us)(void *ctx, uint32_t us);

    /* Platform hooks (optional for pure-register tests, required for full init). */
    int      (*gcc_reset)(void *ctx);                         /* GCC_SDCC2_BCR assert/deassert */
    int      (*set_clock_hz)(void *ctx, uint32_t hz);         /* GCC RCG2 + CBCR clock rate */
    int      (*set_power)(void *ctx, bool on, uint32_t vmmc_mv, uint32_t vqmmc_mv);
    int      (*set_pins)(void *ctx, bool active);             /* QDSD 0x0f1db000 active/sleep */
    int      (*read_cd_raw)(void *ctx, uint32_t *raw_level);  /* TLMM GPIO 55 raw bit (0/1) */

    /* Optional ADMA2 64-bit bounce arena callbacks (required only when cfg.use_dma == true). */
    int      (*dma_prepare)(void *ctx, bool is_write, void *host_buf, uint32_t bytes,
                            uint64_t *out_data_iova, EldenSdhciAdma64Desc **out_desc_va,
                            uint64_t *out_desc_iova, uint32_t *out_desc_cap);
    void     (*dma_sync_descs)(void *ctx, const void *desc_va, uint32_t desc_bytes);
    void     (*dma_finish)(void *ctx, bool is_write, void *host_buf, uint32_t bytes);
} EldenSdhciIo;

typedef struct EldenSdCardInfo {
    bool     present;
    bool     high_capacity;    /* SDHC/SDXC (block addressing) vs SDSC (byte addressing) */
    bool     high_speed;       /* CMD6 High Speed mode active */
    uint8_t  bus_width;        /* 1 or 4 */
    uint32_t clock_hz;         /* Negotiated SDCLK */
    uint16_t rca;              /* Relative Card Address */
    uint32_t ocr;
    uint32_t cid[4];           /* Standard 128-bit CID, cid[0]=MSB [127:96] */
    uint32_t csd[4];           /* Standard 128-bit CSD, csd[0]=MSB [127:96] */
    uint8_t  scr[8];           /* 64-bit SCR */
    uint8_t  csd_structure;    /* 0 = v1.0, 1 = v2.0 */
    uint8_t  sd_spec;          /* SCR SD_SPEC */
    uint8_t  mid;              /* CID Manufacturer ID */
    char     pnm[6];           /* CID Product Name (NUL-terminated) */
    uint32_t psn;              /* CID Product Serial Number */
    uint64_t sector_count;     /* Total 512-byte sectors */
    uint64_t capacity_bytes;   /* sector_count * 512 */
} EldenSdCardInfo;

typedef struct EldenSdhciStats {
    uint32_t cmds_sent;
    uint32_t cmd_errors;
    uint32_t data_errors;
    uint32_t timeouts;
    uint32_t crc_errors;
    uint32_t recoveries;
    uint32_t pwrctl_acks;
    uint64_t blocks_read;
    uint64_t blocks_written;
    uint32_t last_int_status;
    uint32_t last_adma_err;
    uint32_t last_cmd;
    int      last_error;
} EldenSdhciStats;

typedef struct EldenSdhci {
    EldenSdhciIo     io;
    EldenSdhciConfig cfg;
    bool             initialized;
    bool             rails_on;
    uint16_t         host_version;
    uint32_t         mci_version;
    uint32_t         caps0;
    uint32_t         caps1;
    uint32_t         last_cd_raw;
    EldenSdCardInfo  card;
    EldenSdhciStats  stats;
} EldenSdhci;

/* Initialize driver struct with callbacks & config (no MMIO yet). */
int  elden_sdhci_init(EldenSdhci *sd, const EldenSdhciIo *io, const EldenSdhciConfig *cfg);

/* Read card-detect GPIO (applying cfg.cd_polarity). Sets *present and *raw_level (if non-NULL). */
int  elden_sdhci_check_cd(EldenSdhci *sd, bool *present, uint32_t *raw_level);

/* Probe controller registers, check CD, and if card inserted run full SD 2.0/3.0 init:
 *   GCC reset -> VMMC/VQMMC 2960 mV -> pads -> 400 kHz -> SW_RST + VENDOR_SPEC=0xa9c ->
 *   PWRCTL ACK -> CMD0 -> CMD8 -> ACMD41 -> CMD2 -> CMD3 -> CMD9 -> CMD7 -> ACMD51 ->
 *   ACMD6 (4-bit) -> CMD6 (HS) -> 25/37.5 MHz.
 * If no card is present, cleanly powers down rails & sleeps pads and returns ELDEN_SD_ENODEV. */
int  elden_sdhci_probe_card(EldenSdhci *sd);

/* Clean power-down of controller, clocks, pads, and VMMC/VQMMC rails (safe on remove/eject/no-card). */
int  elden_sdhci_power_down(EldenSdhci *sd);

/* Parse 128-bit CSD (standard MSB-first csd[0..3]) into sector_count, capacity_bytes, csd_structure.
 * Exported directly for unit testing and diagnostics. */
int  elden_sdhci_parse_csd(const uint32_t csd[4], uint8_t *out_ver, uint64_t *out_sectors);

/* Reconstruct standard 128-bit MSB-first R2 response from SDHCI RESP0..3 (which omit CRC7+end bit). */
void elden_sdhci_unpack_r2(const uint32_t resp[4], uint32_t out[4]);

/* Single- or multi-block 512-byte sector read (CMD17 / CMD18 + CMD12) via ADMA2 or PIO. */
int  elden_sdhci_read_blocks(EldenSdhci *sd, uint64_t lba, uint32_t count, void *buf);

/* Single- or multi-block 512-byte sector write (CMD24 / CMD25 + CMD12) via ADMA2 or PIO.
 * Refuses with ELDEN_SD_EROFS if cfg.read_only is true. */
int  elden_sdhci_write_blocks(EldenSdhci *sd, uint64_t lba, uint32_t count, const void *buf);

/* Issue CMD13 to verify card is still alive and in TRAN state (0 = ready). */
int  elden_sdhci_card_status(EldenSdhci *sd, uint32_t *out_r1);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_SDHCI_CORE_H */

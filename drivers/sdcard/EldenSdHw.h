/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (Lenovo Legion Y700 Gen 4 / TB322FC / elden) platform hardware layer for microSD (sdhc_2).
 *
 * Verified hardware map (sm8750.dtsi, sm8750-lenovo-elden.dts, stock-elden.dts, gcc-sm8750.c, pinctrl-sm8750.c):
 *   - Controller:  sdhc_2 @ 0x08804000 (len 0x1000, qcom,sdhci-msm-v5, mci_removed=1)
 *   - IRQs:        hc_irq = GIC_SPI 207 (INTID 239), pwr_irq = GIC_SPI 223 (INTID 255)
 *   - GCC SDCC2:   0x00114000 (GCC 0x00100000 + 0x14000):
 *                    BCR +0x00 (0x14000), APPS CBCR +0x04 (0x14004), AHB CBCR +0x14 (0x14014),
 *                    APPS RCG2 +0x1C..+0x2C (0x1401C..0x1402C)
 *                  Dedicated CBCRs (never touches shared GCC+0x52000/0x52008/0x52020!).
 *   - TLMM CD:     GPIO 55 @ 0x0F137000 (TLMM 0x0F100000 + 55 * 0x1000), func 0, 2 mA, pull-up
 *   - QDSD Pads:   0x0F1DB000 (TLMM 0x0F100000 + 0xDB000): sdc2_clk/cmd/data single register
 *   - Regulators:  RPMh VRM via cmd-db @ 0x81C60000 + apps_rsc DRV-2 @ 0x16520000 (serialized by
 *                  shared weak sm8750_rpmh_drv2_owner, tag 'SDCC' 0x53444343):
 *                    vmmc  = "ldob9" (vreg_l9b_2p9, 2960 mV, HPM=7)
 *                    vqmmc = "ldob8" (vreg_l8b_1p8, 2960 mV for DS/HS 3.0V, HPM=7)
 *   - APPS SMMU:   0x15000000 (len 0x100000), SID 0x540 (mask 0), Stage-1 4K bounce arena @ IOVA 0x18000000. */
#ifndef ELDEN_SD_HW_H
#define ELDEN_SD_HW_H

#include "EldenSdhciCore.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- Physical addresses & sizes ---------------- */
#define ELDEN_SD_SDHC2_PA             0x08804000ULL
#define ELDEN_SD_SDHC2_BYTES          0x00001000u

#define ELDEN_SD_GCC_BASE_PA          0x00100000ULL
#define ELDEN_SD_GCC_SDCC2_OFF        0x00014000u
#define ELDEN_SD_GCC_PA               (ELDEN_SD_GCC_BASE_PA + ELDEN_SD_GCC_SDCC2_OFF) /* 0x00114000 */
#define ELDEN_SD_GCC_BYTES            0x00001000u

#define ELDEN_SD_TLMM_PA              0x0F100000ULL
#define ELDEN_SD_GPIO_STRIDE          0x00001000u
#define ELDEN_SD_CD_GPIO              55u
#define ELDEN_SD_TLMM_CD_PA           (ELDEN_SD_TLMM_PA + (uint64_t)ELDEN_SD_CD_GPIO * ELDEN_SD_GPIO_STRIDE) /* 0x0F137000 */
#define ELDEN_SD_TLMM_CD_BYTES        0x00001000u

#define ELDEN_SD_QDSD_OFF             0x000DB000u
#define ELDEN_SD_QDSD_PA              (ELDEN_SD_TLMM_PA + ELDEN_SD_QDSD_OFF) /* 0x0F1DB000 */
#define ELDEN_SD_QDSD_BYTES           0x00001000u

#define ELDEN_SD_CMDDB_PA             0x81C60000ULL
#define ELDEN_SD_CMDDB_BYTES          0x00020000u

#define ELDEN_SD_RPMH_DRV2_PA         0x16520000ULL
#define ELDEN_SD_RPMH_DRV2_BYTES      0x00010000u
#define ELDEN_SD_RPMH_OWNER_TAG       0x53444343u /* 'SDCC' */

#define ELDEN_SD_SMMU_PA              0x15000000ULL
#define ELDEN_SD_SMMU_BYTES           0x00100000u
#define ELDEN_SD_SMMU_SID             0x0540u

/* GIC INTIDs (GIC_SPI n => INTID = n + 32) */
#define ELDEN_SD_IRQ_HC_SPI           207u
#define ELDEN_SD_IRQ_HC_INTID         239u
#define ELDEN_SD_IRQ_PWR_SPI          223u
#define ELDEN_SD_IRQ_PWR_INTID        255u

/* ---------------- GCC SDCC2 register offsets (relative to ELDEN_SD_GCC_PA = 0x00114000) ---------------- */
#define ELDEN_SD_GCC_BCR              0x0000u /* GCC+0x14000 */
#define ELDEN_SD_GCC_APPS_CBCR        0x0004u /* GCC+0x14004 */
#define ELDEN_SD_GCC_AHB_CBCR         0x0014u /* GCC+0x14014 */
#define ELDEN_SD_GCC_APPS_CMD_RCGR    0x001Cu /* GCC+0x1401C */
#define ELDEN_SD_GCC_APPS_CFG_RCGR    0x0020u /* GCC+0x14020 */
#define ELDEN_SD_GCC_APPS_M           0x0024u /* GCC+0x14024 */
#define ELDEN_SD_GCC_APPS_N           0x0028u /* GCC+0x14028 */
#define ELDEN_SD_GCC_APPS_D           0x002Cu /* GCC+0x1402C */

/* RCG2 encodings verified against gcc-sm8750.c ftbl_gcc_sdcc2_apps_clk_src + gcc_parent_map_8 */
#define ELDEN_SD_RCG_CFG_400KHZ       0x00002017u /* BI_TCXO (0), /12 (hid=23), dual-edge M/N (mode=2) */
#define ELDEN_SD_RCG_M_400KHZ         0x00000001u /* M = 1 */
#define ELDEN_SD_RCG_N_400KHZ         0x000000FCu /* ~(4 - 1) & 0xFF */
#define ELDEN_SD_RCG_D_400KHZ         0x000000FBu /* ~4 & 0xFF */
#define ELDEN_SD_RCG_CFG_25MHZ        0x00000617u /* GPLL0_OUT_EVEN (6, 300 MHz), /12 (hid=23), bypass */
#define ELDEN_SD_RCG_CFG_37P5MHZ      0x0000060Fu /* GPLL0_OUT_EVEN (6, 300 MHz), /8 (hid=15), bypass */

/* ---------------- TLMM GPIO 55 & QDSD pad (0x0F1DB000) ---------------- */
#define ELDEN_SD_TLMM_GPIO_CFG        0x0000u
#define ELDEN_SD_TLMM_GPIO_IN_OUT     0x0004u

/* Bit layout of 0x0F1DB000 (pinctrl-sm8750.c SDC_QDSD_PINGROUP):
 *   clk:  pull=[15:14], drv=[8:6]
 *   cmd:  pull=[12:11], drv=[5:3]
 *   data: pull=[10:9],  drv=[2:0] */
#define ELDEN_SD_QDSD_MASK            0xDFFFu
#define ELDEN_SD_QDSD_ACTIVE          0x1FE4u /* clk=16mA/nopull, cmd=10mA/pullup, data=10mA/pullup */
#define ELDEN_SD_QDSD_SLEEP           0x1E00u /* clk=2mA/nopull,  cmd=2mA/pullup,  data=2mA/pullup */

/* ---------------- APPS SMMU SID 0x540 geometry & bounce arena ---------------- */
#define ELDEN_SD_SMMU_MAX_SMRG        132u
#define ELDEN_SD_SMMU_MIN_SMR_SLOT    20u  /* Preserve boot 0..6, Touch 7..8, Wi-Fi 9, Iris 10..11, Audio 12..15, Sensors 16..19 */
#define ELDEN_SD_SMMU_MIN_CB          9u   /* Preserve CB0..6, Wi-Fi CB7, Iris CB8 */
#define ELDEN_SD_SMMU_PREF_CB_HI      78u  /* Avoid Sensors CB82..79 */
#define ELDEN_SD_SMMU_PREF_CB_LO      75u
#define ELDEN_SD_SMMU_PREF_ASID       4u   /* Avoid Sensors ASID 3 */

#define ELDEN_SD_SMMU_IOVA_BASE       0x18000000u
#define ELDEN_SD_DMA_DATA_PAGES       16u  /* 64 KiB bounce buffer */
#define ELDEN_SD_DMA_DESC_PAGES       1u   /* 4 KiB ADMA2 128-bit descriptor page (256 descs) */
#define ELDEN_SD_DMA_TOTAL_PAGES      (ELDEN_SD_DMA_DATA_PAGES + ELDEN_SD_DMA_DESC_PAGES) /* 17 pages = 68 KiB */
#define ELDEN_SD_DMA_DATA_BYTES       (ELDEN_SD_DMA_DATA_PAGES * 4096u)
#define ELDEN_SD_DMA_DATA_IOVA        ELDEN_SD_SMMU_IOVA_BASE
#define ELDEN_SD_DMA_DESC_IOVA        (ELDEN_SD_SMMU_IOVA_BASE + ELDEN_SD_DMA_DATA_BYTES)
#define ELDEN_SD_SMMU_PT_PAGES        3u   /* L1 + L2 + L3 covering 68 KiB inside one 2 MiB L2 block */

/* SMMU register offsets */
#define ELDEN_SD_SMMU_GR0_IDR0        0x0020u
#define ELDEN_SD_SMMU_GR0_IDR1        0x0024u
#define ELDEN_SD_SMMU_GR0_IDR2        0x0028u
#define ELDEN_SD_SMMU_GR0_GFAR        0x0040u
#define ELDEN_SD_SMMU_GR0_GFSR        0x0048u
#define ELDEN_SD_SMMU_GR0_SMR(n)      (0x0800u + 4u * (n))
#define ELDEN_SD_SMMU_GR0_S2CR(n)     (0x0C00u + 4u * (n))
#define ELDEN_SD_SMMU_GR1_CBAR(n)     (0x1000u + 4u * (n))
#define ELDEN_SD_SMMU_GR1_CBA2R(n)    (0x1800u + 4u * (n))

#define ELDEN_SD_SMMU_CB_SCTLR        0x0000u
#define ELDEN_SD_SMMU_CB_TTBR0        0x0020u
#define ELDEN_SD_SMMU_CB_TTBR1        0x0028u
#define ELDEN_SD_SMMU_CB_TCR          0x0030u
#define ELDEN_SD_SMMU_CB_TCR2         0x0010u
#define ELDEN_SD_SMMU_CB_MAIR0        0x0038u
#define ELDEN_SD_SMMU_CB_MAIR1        0x003Cu
#define ELDEN_SD_SMMU_CB_FSR          0x0058u
#define ELDEN_SD_SMMU_CB_FAR          0x0060u
#define ELDEN_SD_SMMU_CB_FSYNR0       0x0068u
#define ELDEN_SD_SMMU_CB_TLBIASID     0x0610u
#define ELDEN_SD_SMMU_CB_TLBSYNC      0x07F0u
#define ELDEN_SD_SMMU_CB_TLBSTATUS    0x07F4u
#define ELDEN_SD_SMMU_FSR_FAULT_MASK  0x000001FEu

/* MMIO windows owned by EldenSdHw */
enum EldenSdHwWin {
    EldenSdWinSdhc2 = 0,
    EldenSdWinGcc,
    EldenSdWinTlmmCd,
    EldenSdWinQdsd,
    EldenSdWinCmdDb,
    EldenSdWinRpmhDrv2,
    EldenSdWinSmmu,
    EldenSdWinCount,
};

typedef struct EldenSdHwIo {
    void     *ctx;
    uint8_t  (*read8) (void *ctx, enum EldenSdHwWin w, uint32_t off);
    uint16_t (*read16)(void *ctx, enum EldenSdHwWin w, uint32_t off);
    uint32_t (*read32)(void *ctx, enum EldenSdHwWin w, uint32_t off);
    uint64_t (*read64)(void *ctx, enum EldenSdHwWin w, uint32_t off);
    void     (*write8) (void *ctx, enum EldenSdHwWin w, uint32_t off, uint8_t  val);
    void     (*write16)(void *ctx, enum EldenSdHwWin w, uint32_t off, uint16_t val);
    void     (*write32)(void *ctx, enum EldenSdHwWin w, uint32_t off, uint32_t val);
    void     (*write64)(void *ctx, enum EldenSdHwWin w, uint32_t off, uint64_t val);
    void     (*delay_us)(void *ctx, uint32_t us);
    void     (*barrier)(void *ctx);
    void     (*flush_dcache)(void *ctx, const void *va, size_t bytes);
    /* Shared sm8750_rpmh_drv2_owner lock callback (acquire=true/false, returns 0 or -16). */
    int      (*rpmh_lock)(void *ctx, bool acquire);
} EldenSdHwIo;

typedef struct EldenSdSmmuState {
    bool     configured;
    uint32_t idr0;
    uint32_t idr1;
    uint32_t idr2;
    uint32_t num_smrg;
    uint32_t num_cb;
    uint32_t page_stride;
    uint32_t cb0_off;
    unsigned out_bits;
    uint32_t smr_slot;
    uint32_t cb_index;
    uint32_t cb_off;
    uint32_t asid;
    uint64_t pt_pa;
    uint32_t pt_pages_used;
    uint32_t existing_smr_slot; /* 0xffffffff if none found on SID 0x540 */
    uint32_t existing_smr_val;
    uint32_t existing_s2cr_val;
} EldenSdSmmuState;

typedef struct EldenSdSmmuFaults {
    uint32_t gfsr;
    uint64_t gfar;
    uint32_t cb_fsr;
    uint64_t cb_far;
    uint32_t cb_fsynr0;
} EldenSdSmmuFaults;

typedef struct EldenSdHw {
    EldenSdHwIo       io;
    bool              cmd_db_ready;
    uint32_t          vrm_ldob9;       /* VMMC  (vreg_l9b_2p9) VRM address */
    uint32_t          vrm_ldob8;       /* VQMMC (vreg_l8b_1p8) VRM address */
    uint32_t          rpmh_txns;
    uint32_t          rpmh_last_tcs;
    int               rpmh_last_rc;
    uint32_t          cur_clk_hz;
    bool              clocks_enabled;
    bool              pins_active;
    bool              rails_enabled;
    uint32_t          vmmc_mv;
    uint32_t          vqmmc_mv;

    /* Dedicated ADMA2 bounce arena + SMMU SID 0x540 state (optional; unused in PIO mode). */
    EldenSdSmmuState  smmu;
    uint8_t          *dma_data_va;     /* 64 KiB data bounce VA */
    EldenSdhciAdma64Desc *dma_desc_va; /* 4 KiB ADMA2 descriptor VA */
    uint32_t          dma_data_bytes;
} EldenSdHw;

/* Initialize hardware state and look up cmd-db VRM addresses for "ldob9" and "ldob8".
 * Safe to call even if cmd-db is not mapped (sets cmd_db_ready=false, rails calls return ENODEV). */
int  elden_sd_hw_init(EldenSdHw *hw, const EldenSdHwIo *io);

/* Populate an EldenSdhciIo table bound to `hw` so EldenSdhciCore drives SM8750P hardware cleanly. */
void elden_sd_hw_bind_sdhci_io(EldenSdHw *hw, EldenSdhciIo *out_io);

/* Streaming cmd-db VRM lookup (zero 128 KiB snapshot buffer needed!). */
int  elden_sd_hw_cmd_db_find_vrm(const EldenSdHw *hw, const char *name, uint32_t *out_addr);

/* RPMh DRV-2 ACTIVE TCS write (respects sm8750_rpmh_drv2_owner via io.rpmh_lock). */
int  elden_sd_hw_rpmh_vrm_power(EldenSdHw *hw, bool on, uint32_t vmmc_mv, uint32_t vqmmc_mv);

/* GCC SDCC2 reset, clock rate programming (400 kHz / 25 MHz / 37.5 MHz cap), and clock disable. */
int  elden_sd_hw_gcc_reset(EldenSdHw *hw);
int  elden_sd_hw_set_clock_hz(EldenSdHw *hw, uint32_t hz);
int  elden_sd_hw_clocks_off(EldenSdHw *hw);

/* TLMM GPIO 55 card-detect & QDSD 0x0F1DB000 active/sleep drive configuration. */
int  elden_sd_hw_init_cd_pin(EldenSdHw *hw);
int  elden_sd_hw_read_cd_raw(EldenSdHw *hw, uint32_t *out_raw);
int  elden_sd_hw_set_pins(EldenSdHw *hw, bool active);

/* APPS SMMU SID 0x540 Stage-1 4K bounce-buffer mapping (17 pages: 16 data + 1 ADMA2 desc). */
int  elden_sd_hw_smmu_survey(EldenSdHw *hw);
int  elden_sd_hw_smmu_setup(EldenSdHw *hw, uint64_t *pt_va, uint64_t pt_pa, uint32_t pt_cap_pages,
                            const uint64_t *arena_page_pas, uint32_t arena_pages,
                            uint8_t *data_va, EldenSdhciAdma64Desc *desc_va);
void elden_sd_hw_smmu_teardown(EldenSdHw *hw);
void elden_sd_hw_smmu_read_faults(const EldenSdHw *hw, EldenSdSmmuFaults *out);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_SD_HW_H */

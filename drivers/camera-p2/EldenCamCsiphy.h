/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11 driver for Qualcomm SM8750 MIPI CSI-2 PHY (CSIPHY v2.4.0, 3nm).
 *
 * Verified from sm8750.dtsi (lines 3140-3165, 3250-3271), sm8750-lenovo-elden.dts (lines 1574-1593),
 * Linux camss-csiphy-3ph-1-0.c + SM8750 v2.4.0 lane table (103 entries) + vendor csiphy_v2_4_0:
 *   - CSIPHY0..5 physical windows (0x2000 bytes each):
 *       CSIPHY0: 0x0ada9000 (GIC SPI 477)
 *       CSIPHY1: 0x0adab000 (GIC SPI 478)
 *       CSIPHY2: 0x0adad000 (GIC SPI 479)
 *       CSIPHY3: 0x0adaf000 (GIC SPI 448) -> TB322FC Rear Samsung S5KJNS (4-lane @ 672 MHz)
 *       CSIPHY4: 0x0adb1000 (GIC SPI 122) -> TB322FC Front GalaxyCore GC08A8 (4-lane @ 336 MHz)
 *       CSIPHY5: 0x0adb3000 (GIC SPI 89)
 *   - Common block offset: +0x1000; Common status offset: +0x138 (absolute +0x1138).
 *   - TB322FC lane mapping: sensor endpoint data-lanes <1 2 3 4> -> CSIPHY <0 1 2 3> (CTRL5 = 0xd5).
 *   - Settle count formula (pure 64-bit integer, matching Linux camss-csiphy-3ph-1-0.c):
 *       ui_ps          = (10^12 / link_freq_hz) / 2
 *       t_hs_settle_ps = 85000 + 6 * ui_ps
 *       timer_per_ps   = 10^12 / timer_clk_hz
 *       settle_cnt     = clamp(t_hs_settle_ps / timer_per_ps - 6, 1, 0xff)
 *     At 400 MHz timer clock: S5KJNS 672 MHz -> 29 (0x1d); GC08A8 336 MHz -> 31 (0x1f). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SM8750 CSIPHY physical windows & GIC SPIs (sm8750.dtsi). */
#define ELDEN_CSIPHY0_PA                    0x0ada9000ULL
#define ELDEN_CSIPHY1_PA                    0x0adab000ULL
#define ELDEN_CSIPHY2_PA                    0x0adad000ULL
#define ELDEN_CSIPHY3_PA                    0x0adaf000ULL /* TB322FC Rear S5KJNS */
#define ELDEN_CSIPHY4_PA                    0x0adb1000ULL /* TB322FC Front GC08A8 */
#define ELDEN_CSIPHY5_PA                    0x0adb3000ULL
#define ELDEN_CSIPHY_MMIO_BYTES             0x2000u
#define ELDEN_CSIPHY_COUNT                  6u

#define ELDEN_CSIPHY3_GIC_SPI               448u
#define ELDEN_CSIPHY4_GIC_SPI               122u
#define ELDEN_CSIPHY_DEFAULT_TIMER_CLK_HZ   400000000u /* CAM_CC_CSInPHYTIMER_CLK = 400 MHz */

/* SM8750 CSIPHY v2.4.0 common register block offsets. */
#define CSIPHY_SM8750_CMN_OFFSET            0x1000u
#define CSIPHY_SM8750_MIPI_STATUS_OFFSET    0x1058u /* Vendor csiphy_v2_4_0 MIPI status */
#define CSIPHY_SM8750_CMN_STATUS_OFFSET     0x138u
#define CSIPHY_CMN_CTRL(n)                  (CSIPHY_SM8750_CMN_OFFSET + 0x4u * (uint32_t)(n))
#define CSIPHY_CMN_STATUS(n)                (CSIPHY_SM8750_CMN_OFFSET + CSIPHY_SM8750_CMN_STATUS_OFFSET + 0x4u * (uint32_t)(n))

#define CSIPHY_CMN_CTRL0_SW_RESET           (1u << 0)
#define CSIPHY_CMN_CTRL5_CLK_ENABLE         (1u << 7)
#define CSIPHY_CMN_CTRL6_COMMON_PWRDN_B     (1u << 0)
#define CSIPHY_CMN_CTRL6_SHOW_REV_ID        (1u << 1)
#define CSIPHY_CMN_CTRL10_IRQ_CLEAR_CMD     (1u << 0)

/* Per-lane register helpers for 3-phase / gen1 fallback mode (n = pos*2, clk = 7). */
#define CSIPHY_3PH_LNn_CFG1(n)              (0x000u + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_CFG2(n)              (0x004u + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_CFG3(n)              (0x008u + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_CFG4(n)              (0x00cu + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_CFG5(n)              (0x010u + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_TEST_IMP(n)          (0x01cu + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_MISC1(n)             (0x028u + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_CFG6(n)              (0x02cu + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_CFG7(n)              (0x030u + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_CFG8(n)              (0x034u + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_CFG9(n)              (0x038u + 0x100u * (uint32_t)(n))
#define CSIPHY_3PH_LNn_LANE_CTRL15(n)       (0x03cu + 0x100u * (uint32_t)(n))

#define ELDEN_CSIPHY_MAX_DATA_LANES         4u
#define ELDEN_CSIPHY_IRQ_STATUS_REGS        11u
#define ELDEN_CSIPHY_V240_TABLE_LEN         103u

enum EldenCsiphyPhaseMode {
    EldenCsiphyMode2PhGen2 = 0, /* SM8750 2-phase 4-lane D-PHY v2.4.0 table (TB322FC default) */
    EldenCsiphyMode3PhGen1 = 1, /* Generic 3-phase D-PHY per-lane register programming */
};

typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t off);
    void (*write32)(void *ctx, uint32_t off, uint32_t val);
    void (*delay_us)(void *ctx, unsigned us);
} EldenCsiphyIo;

typedef struct {
    uint8_t num_data_lanes;                             /* 1..4 */
    uint8_t phy_lanes[ELDEN_CSIPHY_MAX_DATA_LANES];     /* 0-based physical lane positions <0 1 2 3> */
    uint8_t ctrl5_lane_mask;                            /* CTRL5 value: BIT(7) | sum(BIT(pos*2)) */
    uint16_t csid_lane_assign;                          /* Nibble-packed CSID DL0..3 input select */
} EldenCsiphyLaneMap;

typedef struct {
    uint8_t csiphy_id;                  /* 0..5 (3=rear S5KJNS, 4=front GC08A8) */
    enum EldenCsiphyPhaseMode phase;
    uint8_t num_data_lanes;             /* 1..4 */
    uint8_t sensor_lanes[ELDEN_CSIPHY_MAX_DATA_LANES]; /* 1-based DTS endpoint <1 2 3 4> */
    uint64_t link_freq_hz;              /* 672000000 (S5KJNS) or 336000000 (GC08A8) */
    uint32_t timer_clk_hz;              /* 400000000 nominal */
    bool enable_skew_cal;               /* false = match mainline/vendor default */
} EldenCsiphyConfig;

typedef struct {
    EldenCsiphyIo io;
    uint8_t csiphy_id;
    uint32_t hw_version;
    uint8_t settle_cnt;
    EldenCsiphyLaneMap lane_map;
    uint32_t last_irq_status[ELDEN_CSIPHY_IRQ_STATUS_REGS];
    uint32_t irq_clear_count;
    bool initialized;
    bool enabled;
} EldenCamCsiphy;

/* Return DTS physical MMIO base address for CSIPHY index 0..5 (0 if invalid). */
uint64_t elden_csiphy_phys_base(uint8_t csiphy_id);

/* Map 1-based sensor DTS data-lanes (<1 2 3 4>) -> 0-based CSIPHY lanes (<0 1 2 3>),
 * CTRL5 mask (0xd5 for 4 lanes), and CSID nibble lane_assign (0x3210 for 4 lanes). */
int elden_csiphy_map_lanes(const uint8_t *sensor_lanes, uint8_t num_lanes,
                           EldenCsiphyLaneMap *out);

/* Pure 64-bit integer HS-settle count calculation (exact Linux camss-csiphy-3ph-1-0.c formula).
 * Returns 0 on invalid inputs (zero freq), else clamped [1..0xff]. */
uint8_t elden_csiphy_calc_settle_cnt(uint64_t link_freq_hz, uint32_t timer_clk_hz);

/* Convenience MHz wrapper around elden_csiphy_calc_settle_cnt(). */
uint8_t elden_csiphy_calc_settle_cnt_mhz(uint32_t link_freq_mhz, uint32_t timer_clk_mhz);

/* Bind MMIO callbacks, soft-reset PHY, read 32-bit HW version via COMMON_STATUS12..15. */
int elden_csiphy_init(EldenCamCsiphy *phy, uint8_t csiphy_id, const EldenCsiphyIo *io);

/* Assert SW reset via COMMON_CTRL0 (1 -> 5 ms -> 0). */
int elden_csiphy_reset(EldenCamCsiphy *phy);

/* Read 32-bit HW version via COMMON_CTRL6 SHOW_REV_ID + COMMON_STATUS12..15 (0x1168..0x1174). */
int elden_csiphy_read_hw_version(EldenCamCsiphy *phy, uint32_t *version_out);

/* Configure lanes, compute settle count, write 2-phase v2.4.0 (or 3-phase gen1) init table,
 * and mask PHY interrupts (COMMON_CTRL11..21 = 0). */
int elden_csiphy_enable(EldenCamCsiphy *phy, const EldenCsiphyConfig *cfg);

/* Read COMMON_STATUS0..10 (0x1138..0x1160), mirror to COMMON_CTRL22..32, strobe CTRL10,
 * and clear CTRL22..32. Returns OR-ed status bits in *any_irq_out if non-NULL. */
int elden_csiphy_clear_irqs(EldenCamCsiphy *phy, uint32_t *any_irq_out);

typedef struct {
    uint32_t common_status[ELDEN_CSIPHY_IRQ_STATUS_REGS]; /* COMMON_STATUS0..10 (0x1138..0x1160) */
    uint32_t status_or;                                   /* Bitwise OR of common_status[0..10] */
    uint32_t mipi_status;                                 /* Vendor MIPI status (0x1058) */
} EldenCsiphyDiag;

/* Read-only diagnostic snapshot of CSIPHY COMMON_STATUS0..10 and MIPI status (0x1058). */
int elden_csiphy_read_diag(const EldenCamCsiphy *phy, EldenCsiphyDiag *out);

/* Clean power-down: clear pending IRQs, mask CTRL11..21, power down CTRL5 = 0 and CTRL6 = 0. */
int elden_csiphy_disable(EldenCamCsiphy *phy);

#ifdef __cplusplus
}
#endif

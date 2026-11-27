/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) WCD9395 Dual Analog Microphone (AMIC1 + AMIC4) hardware layer:
 *   - RPMh VRM rail enable ("ldob15" 1.8V + "bobb1"/"bob1" 3.296V) via cmd-db @ 0x81c60000 &
 *     APPS RSC DRV2 @ 0x16520000 (serialized with sm8750_rpmh_drv2_owner)
 *   - AP TLMM GPIO 101 ACTIVE_LOW hardware reset (16 mA, bias-disable)
 *   - LPASS LPI TLMM @ 0x07760000 single-register slew (LPI_FLAG_SLEW_RATE_SAME_REG):
 *     GPIO 0 = 0x0804 (swr_tx_clk), GPIO 1/2/14 = 0x0806 (swr_tx_data)
 *   - LPASS VA Macro @ 0x07660000 (fsgen + SWR clk gate/reset + mic clk div1)
 *   - LPASS TX Macro @ 0x06ae0000 (MCLK + FS_CNT + SWR clk + DEC0/DEC1 SWR_MIC0/1)
 *   - SoundWire2 Master @ 0x07630000 (v2.1.0, polled FIFO, Master Port 2 lane 2, si=1, off=0)
 *   - WCD9395 TX slave (sdw20217010e00, reg <0 3>): io_init + MICBIAS1/4 2.0V + AMIC1->ADC1 + AMIC4->ADC2
 *
 * Pure hardware-abstracted C11: zero allocations, zero globals, zero FP/SIMD, bounded polls everywhere. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Physical MMIO windows (verified against sm8750.dtsi + sm8750-lenovo-elden.dts). */
#define ELDEN_WCD_CMDDB_PA       0x81c60000ULL
#define ELDEN_WCD_CMDDB_BYTES    0x20000u
#define ELDEN_WCD_RSC_PA         0x16520000ULL  /* APPS RSC DRV2 */
#define ELDEN_WCD_RSC_BYTES      0x10000u
#define ELDEN_WCD_RST_GPIO       101u           /* AP TLMM 0x0f100000 + 101*0x1000 = 0x0f165000 */
#define ELDEN_WCD_LPI_PA         0x07760000ULL
#define ELDEN_WCD_LPI_BYTES      0x20000u
#define ELDEN_WCD_VA_PA          0x07660000ULL
#define ELDEN_WCD_VA_BYTES       0x2000u
#define ELDEN_WCD_TX_PA          0x06ae0000ULL
#define ELDEN_WCD_TX_BYTES       0x1000u
#define ELDEN_WCD_SWR2_PA        0x07630000ULL
#define ELDEN_WCD_SWR2_BYTES     0x10000u

#define ELDEN_WCD_RPMH_OWNER_TAG 0x454d4943u    /* 'EMIC' */

/* LPI TLMM single-register pin values (pinctrl-sm8650-lpass-lpi.c: slew_offset=11, func=1, 2mA). */
#define ELDEN_LPI_SWR_TX_CLK_CFG  0x0804u       /* GPIO 0: func 1, 2mA, bias-disable, slew 1 */
#define ELDEN_LPI_SWR_TX_DATA_CFG 0x0806u       /* GPIO 1,2,14: func 1, 2mA, bus-hold(2), slew 1 */

/* SoundWire2 v2.0/v2.1 master register offsets (drivers/soundwire/qcom.c). */
#define ELDEN_SWRM_HW_VERSION     0x0000u
#define ELDEN_SWRM_COMP_CFG       0x0004u
#define ELDEN_SWRM_SW_RESET       0x0008u
#define ELDEN_SWRM_LINK_MGR_EE    0x0018u
#define ELDEN_SWRM_COMP_PARAMS    0x0100u
#define ELDEN_SWRM_CMD_FIFO_CMD   0x0308u
#define ELDEN_SWRM_CMD_FIFO_CFG   0x0314u
#define ELDEN_SWRM_ENUM_CFG       0x0500u
#define ELDEN_SWRM_ENUM_DEV_ID1(d) (0x0530u + 8u * (d))
#define ELDEN_SWRM_ENUM_DEV_ID2(d) (0x0534u + 8u * (d))
#define ELDEN_SWRM_FRAME_CTRL(b)  (0x101cu + 0x40u * (b))
#define ELDEN_SWRM_MCP_CFG        0x1048u
#define ELDEN_SWRM_MCP_STATUS     0x104cu
#define ELDEN_SWRM_MCP_SLV_STATUS 0x1090u
#define ELDEN_SWRM_DP_CTRL(p, b)  (0x1124u + 0x100u * ((p) - 1u) + 0x40u * (b))
#define ELDEN_SWRM_DP_CTRL2(p, b) (0x1128u + 0x100u * ((p) - 1u) + 0x40u * (b))
#define ELDEN_SWRM_DP_BCTRL1(p)   (0x112cu + 0x100u * ((p) - 1u))
#define ELDEN_SWRM_DP_HCTRL(p, b) (0x1134u + 0x100u * ((p) - 1u) + 0x40u * (b))
#define ELDEN_SWRM_IRQ_STATUS     0x5000u
#define ELDEN_SWRM_IRQ_CPU_EN     0x5004u
#define ELDEN_SWRM_IRQ_CLEAR      0x5008u
#define ELDEN_SWRM_IRQ_SPECIAL_CMD_DONE (1u << 10)
#define ELDEN_SWRM_WR_CMD         0x5020u
#define ELDEN_SWRM_RD_CMD         0x5024u
#define ELDEN_SWRM_RD_FIFO        0x5040u
#define ELDEN_SWRM_FIFO_STATUS    0x5050u
#define ELDEN_SWRM_CLK_CTRL       0x5060u
#define ELDEN_SWRM_LINK_STATUS    0x5064u

#define ELDEN_WCD_SWR_BROADCAST_DEV      0x0fu
#define ELDEN_WCD_SWR_BROADCAST_ID       0x0fu

/* Key WCD9395 registers (sound/soc/codecs/wcd939x.h). */
#define ELDEN_WCD_REG_SCP_DEVID0         0x0050u
#define ELDEN_WCD_REG_SCP_DEVID1         0x0051u
#define ELDEN_WCD_REG_SCP_FRAMECTRL_B0   0x0060u
#define ELDEN_WCD_REG_SCP_FRAMECTRL_B1   0x0070u
#define ELDEN_WCD_REG_SCP_CLK_DIV2_B0    0x00e0u
#define ELDEN_WCD_REG_SCP_CLK_DIV2_B1    0x00f0u
#define ELDEN_WCD_REG_ANA_BIAS           0x3001u
#define ELDEN_WCD_REG_ANA_TX_CH1         0x300eu
#define ELDEN_WCD_REG_ANA_TX_CH2         0x300fu
#define ELDEN_WCD_REG_ANA_MICB1          0x3022u
#define ELDEN_WCD_REG_ANA_MICB4          0x3026u
#define ELDEN_WCD_REG_MICB1_TEST_CTL_1   0x306bu
#define ELDEN_WCD_REG_MICB1_TEST_CTL_2   0x306cu
#define ELDEN_WCD_REG_MICB2_TEST_CTL_1   0x306eu
#define ELDEN_WCD_REG_MICB2_TEST_CTL_2   0x306fu
#define ELDEN_WCD_REG_MICB3_TEST_CTL_1   0x3071u
#define ELDEN_WCD_REG_MICB3_TEST_CTL_2   0x3072u
#define ELDEN_WCD_REG_MICB4_TEST_CTL_1   0x3074u
#define ELDEN_WCD_REG_MICB4_TEST_CTL_2   0x3075u
#define ELDEN_WCD_REG_TX_3_4_TEST_EN2    0x308fu
#define ELDEN_WCD_REG_HPH_OCP_CTL        0x30ceu
#define ELDEN_WCD_REG_HPH_SURGE_EN       0x30e2u
#define ELDEN_WCD_REG_TX_NEW_CH12_MUX    0x3127u
#define ELDEN_WCD_REG_HPH_RDAC_HD2_L     0x3140u
#define ELDEN_WCD_REG_HPH_RDAC_HD2_R     0x3141u
#define ELDEN_WCD_REG_FE_ICTRL_STG2MAIN  0x31dfu
#define ELDEN_WCD_REG_FE_ICTRL_STG2CASC  0x31e1u
#define ELDEN_WCD_REG_CHIP_ID0           0x3401u
#define ELDEN_WCD_REG_CHIP_ID1           0x3402u
#define ELDEN_WCD_REG_SWR_TX_CLK_RATE    0x3405u
#define ELDEN_WCD_REG_CDC_ANA_CLK_CTL    0x3408u
#define ELDEN_WCD_REG_CDC_DIG_CLK_CTL    0x3409u
#define ELDEN_WCD_REG_TX_ANA_MODE_0_1    0x3410u
#define ELDEN_WCD_REG_CDC_ANA_TX_CLK_CTL 0x3417u
#define ELDEN_WCD_REG_CDC_REQ_CTL        0x3457u
#define ELDEN_WCD_REG_CDC_AMIC_CTL       0x345au
#define ELDEN_WCD_REG_CDC_DMIC_CTL       0x345bu
#define ELDEN_WCD_REG_EFUSE_REG_0        0x34b0u
#define ELDEN_WCD_REG_E_CFG0             0x3581u

/* WCD9395 defaults for TB322FC built-in mics. */
#define ELDEN_WCD_MICBIAS_2P0V_CTL       0x14u  /* (2000 - 1000) / 50 = 20 */
#define ELDEN_WCD_ADC_MODE_LP            0x05u  /* Matches HiFi.conf TX0/1 MODE = ADC_LP */
#define ELDEN_WCD_SWR_RATE_4P8M          0x11u  /* 4.8 MHz both banks for ADC_MODE_LP */
#define ELDEN_WCD_DEFAULT_ADC_GAIN       12u    /* 1..20 (+18 dB, matches TB322FC Android mixer_paths & Linux HiFi.conf) */

enum EldenWcdWin {
    EldenWcdWinCmdDb = 0,
    EldenWcdWinRsc = 1,
    EldenWcdWinResetPin = 2,
    EldenWcdWinLpi = 3,
    EldenWcdWinVa = 4,
    EldenWcdWinTx = 5,
    EldenWcdWinSwr2 = 6,
    EldenWcdWinCount = 7,
};

typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, enum EldenWcdWin win, uint32_t off);
    void (*write32)(void *ctx, enum EldenWcdWin win, uint32_t off, uint32_t val);
    void (*delay_us)(void *ctx, unsigned us);
    int (*rpmh_lock)(void *ctx, bool acquire);
} EldenWcdIo;

typedef struct {
    EldenWcdIo io;
    uint32_t vrm_ldob15;
    uint32_t vrm_bob1;
    uint32_t vrm_ldoi2;
    uint32_t rpmh_tcs;
    uint32_t swr_ver;
    uint32_t swr_link_status;
    uint32_t swr_slaves;
    uint32_t swr_dev_id1;
    uint32_t swr_dev_id2;
    uint8_t  swr_dev_num;
    uint8_t  swr_cmd_id;
    uint8_t  swr_bank;
    uint8_t  efuse0;
    uint8_t  chip_id0;
    uint8_t  chip_id1;
    uint16_t scp_dev_id;
    uint8_t  ch_mask;       /* 0x01 = AMIC1 mono, 0x03 = AMIC1(L)+AMIC4(R) stereo */
    uint8_t  adc_gain;
    uint32_t swr_reads;
    uint32_t swr_writes;
    uint32_t swr_timeouts;
    bool     rails_enabled;
    bool     swr_ready;
    bool     codec_ready;
    bool     tx_muted;
} EldenWcd9395;

/* Pack a SoundWire v2.0/v2.1 command word: reg[15:0] | id[19:16] | dev[23:20] | data[31:24]. */
static inline uint32_t elden_swr_pack(uint8_t data, uint8_t dev, uint8_t id, uint16_t reg)
{
    return (uint32_t)reg | ((uint32_t)(id & 0xfu) << 16) |
           ((uint32_t)(dev & 0xfu) << 20) | ((uint32_t)data << 24);
}

/* Initialize handle without touching hardware. */
int elden_wcd_init(EldenWcd9395 *w, const EldenWcdIo *io);

/* Step 1 (pre-PRM): Lookup "ldob15" & "bobb1"/"bob1" in cmd-db and vote active HPM rails on APPS RSC DRV2. */
int elden_wcd_enable_rails(EldenWcd9395 *w);

/* Step 2 (pre-PRM): Pulse AP TLMM GPIO 101 ACTIVE_LOW (LOW 20 ms -> HIGH 20 ms). */
int elden_wcd_reset_codec(EldenWcd9395 *w);

/* Step 3 (ONLY AFTER ADSP PRM MACRO + DCODEC + TX_CORE_MCLK votes!):
 * Configure LPI TLMM pins 0/1/2/14, VA Macro, TX Macro, SoundWire2 Master v2.1.0, enumerate WCD9395, read IDs. */
int elden_wcd_swr_bringup(EldenWcd9395 *w);

/* Step 4: Run wcd939x_io_init(), enable MICBIAS1/4 (2.0V), AMIC1->ADC1 (+ AMIC4->ADC2 if channels==2),
 * program Slave DP1 + Master Port 2 (ch_mask = 0x1 or 0x3), and configure TX Macro DEC0 (+ DEC1) muted. */
int elden_wcd_codec_configure(EldenWcd9395 *w, uint8_t channels, uint8_t adc_gain);

/* Step 5: Unmute (muted=false) or mute (muted=true) TX Macro DEC0 (+ DEC1 when stereo). */
int elden_wcd_set_mute(EldenWcd9395 *w, bool muted);

/* Step 6: Switch TX Macro HPF cutoff (0 = 4 Hz normal capture, 2 = 150 Hz DC-settle on start). */
int elden_wcd_set_hpf(EldenWcd9395 *w, uint8_t hpf_sel);

/* Idle power-down: power down WCD9395 MICBIAS/ADCs/ANA_BIAS, stop SoundWire2 & VA/TX Macro clocks, hold reset LOW. */
int elden_wcd_suspend(EldenWcd9395 *w);

/* Drop APPS RSC DRV2 active votes on ldob15/bobb1/ldoi2 after elden_wcd_suspend() + ADSP PRM release. */
int elden_wcd_disable_rails(EldenWcd9395 *w);

/* Polled SoundWire2 slave register access helpers (exposed for unit tests / diagnostics). */
int elden_wcd_swr_write(EldenWcd9395 *w, uint8_t dev, uint16_t reg, uint8_t val);
int elden_wcd_swr_read(EldenWcd9395 *w, uint8_t dev, uint16_t reg, uint8_t *val);
int elden_wcd_swr_update(EldenWcd9395 *w, uint8_t dev, uint16_t reg, uint8_t mask, uint8_t val);

#ifdef __cplusplus
}
#endif

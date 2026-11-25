/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure hardware-abstracted C11 driver for Qualcomm SM8750 Camera Control Interface (CCI) I2C Master.
 *
 * Verified from sm8750.dtsi (lines 3072-3130), sm8750-lenovo-elden.dts (lines 1595-1677),
 * and Linux drivers/i2c/busses/i2c-qcom-cci.c ("qcom,sm8750-cci", "qcom,msm8996-cci"):
 *   - CCI0 physical base: 0x0ac7b000 (size 0x1000, GIC SPI 426, CAM_CC_CCI_0_CLK @ 37.5 MHz)
 *       Master 0 (cci0_i2c0): GPIO 113 SDA / GPIO 114 SCL (func 1), 400 kHz
 *         -> Rear Samsung S5KJNS @ 0x56, Rear Giantec GT9764 VCM @ 0x0c
 *   - CCI1 physical base: 0x0ac7c000 (size 0x1000, GIC SPI 427, CAM_CC_CCI_1_CLK @ 37.5 MHz)
 *       Master 0 (cci1_i2c0): GPIO 117 SDA / GPIO 118 SCL (func 1), 400 kHz
 *         -> Front GalaxyCore GC08A8 @ 0x31
 *   (Note: legacy SM8450/SM8550 used 0x0ac15000/0x0ac16000; SM8750 uses 0x0ac7b000/0x0ac7c000.)
 *
 * Register & FIFO mechanics (exact match to i2c-qcom-cci.c):
 *   - Timing registers per master m in {0, 1}:
 *       SCL_CTL(m)   = 0x100 + 0x100*m : (thigh << 16) | tlow
 *       SDA_CTL_0(m) = 0x104 + 0x100*m : (tsu_sto << 16) | tsu_sta
 *       SDA_CTL_1(m) = 0x108 + 0x100*m : (thd_dat << 16) | thd_sta
 *       SDA_CTL_2(m) = 0x10c + 0x100*m : tbuf
 *       MISC_CTL(m)  = 0x110 + 0x100*m : (scl_stretch_en << 8) | (trdhld << 4) | tsp
 *   - Read FIFO quirk: READ_BUF_LEVEL returns floor(len / 4) + 1 words; the first 32-bit word
 *     yields 3 bytes in bits [23:0] (LSB is first byte read) and each subsequent word yields 4 bytes. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SM8750 CCI physical windows (verified from sm8750.dtsi). */
#define ELDEN_CCI0_PA                   0x0ac7b000ULL
#define ELDEN_CCI1_PA                   0x0ac7c000ULL
#define ELDEN_CCI_MMIO_BYTES            0x1000u
#define ELDEN_CCI0_GIC_SPI              426u
#define ELDEN_CCI1_GIC_SPI              427u

#define ELDEN_CCI_NUM_MASTERS           2u
#define ELDEN_CCI_NUM_QUEUES            2u
#define ELDEN_CCI_MAX_WRITE_CHUNK       10u
#define ELDEN_CCI_MAX_READ_LEN          12u

/* Global registers. */
#define CCI_HW_VERSION                  0x000u
#define CCI_RESET_CMD                   0x004u
#define CCI_QUEUE_START                 0x008u
#define CCI_HALT_REQ                    0x034u

/* Reset masks. */
#define CCI_RESET_CMD_MASK              0x0f73f3f7u
#define CCI_RESET_CMD_M0_MASK           0x000003f1u
#define CCI_RESET_CMD_M1_MASK           0x0003f001u

/* Halt request bits. */
#define CCI_HALT_REQ_I2C_M0_Q0Q1        (1u << 0)
#define CCI_HALT_REQ_I2C_M1_Q0Q1        (1u << 1)

/* Master-specific registers (m in 0..1). */
#define CCI_I2C_Mm_SCL_CTL(m)           (0x100u + 0x100u * (uint32_t)(m))
#define CCI_I2C_Mm_SDA_CTL_0(m)         (0x104u + 0x100u * (uint32_t)(m))
#define CCI_I2C_Mm_SDA_CTL_1(m)         (0x108u + 0x100u * (uint32_t)(m))
#define CCI_I2C_Mm_SDA_CTL_2(m)         (0x10cu + 0x100u * (uint32_t)(m))
#define CCI_I2C_Mm_MISC_CTL(m)          (0x110u + 0x100u * (uint32_t)(m))
#define CCI_I2C_Mm_READ_DATA(m)         (0x118u + 0x100u * (uint32_t)(m))
#define CCI_I2C_Mm_READ_BUF_LEVEL(m)    (0x11cu + 0x100u * (uint32_t)(m))

/* Queue-specific registers (m in 0..1, q in 0..1). */
#define CCI_I2C_Mm_Qn_EXEC_WORD_CNT(m, q)   (0x300u + 0x200u * (uint32_t)(m) + 0x100u * (uint32_t)(q))
#define CCI_I2C_Mm_Qn_CUR_WORD_CNT(m, q)    (0x304u + 0x200u * (uint32_t)(m) + 0x100u * (uint32_t)(q))
#define CCI_I2C_Mm_Qn_CUR_CMD(m, q)         (0x308u + 0x200u * (uint32_t)(m) + 0x100u * (uint32_t)(q))
#define CCI_I2C_Mm_Qn_REPORT_STATUS(m, q)   (0x30cu + 0x200u * (uint32_t)(m) + 0x100u * (uint32_t)(q))
#define CCI_I2C_Mm_Qn_LOAD_DATA(m, q)       (0x310u + 0x200u * (uint32_t)(m) + 0x100u * (uint32_t)(q))

/* IRQ registers. */
#define CCI_IRQ_GLOBAL_CLEAR_CMD        0xc00u
#define CCI_IRQ_MASK_0                  0xc04u
#define CCI_IRQ_CLEAR_0                 0xc08u
#define CCI_IRQ_STATUS_0                0xc0cu

/* IRQ_STATUS_0 / IRQ_MASK_0 bits. */
#define CCI_IRQ_M0_RD_DONE              (1u << 0)
#define CCI_IRQ_M0_Q0_REPORT            (1u << 4)
#define CCI_IRQ_M0_Q1_REPORT            (1u << 8)
#define CCI_IRQ_M1_RD_DONE              (1u << 12)
#define CCI_IRQ_M1_Q0_REPORT            (1u << 16)
#define CCI_IRQ_M1_Q1_REPORT            (1u << 20)
#define CCI_IRQ_RST_DONE_ACK            (1u << 24)
#define CCI_IRQ_M0_Q0Q1_HALT_ACK        (1u << 25)
#define CCI_IRQ_M1_Q0Q1_HALT_ACK        (1u << 26)
#define CCI_IRQ_M0_ERROR                0x18000ee6u
#define CCI_IRQ_M1_ERROR                0x60ee6000u

/* Hardware command queue opcodes (bits [3:0]). */
#define CCI_CMD_SET_PARAM               1u
#define CCI_CMD_WAIT                    2u
#define CCI_CMD_WAIT_SYNC               3u
#define CCI_CMD_WAIT_GPIO_EVENT         4u
#define CCI_CMD_TRIG_I2C_EVENT          5u
#define CCI_CMD_LOCK                    6u
#define CCI_CMD_UNLOCK                  7u
#define CCI_CMD_REPORT                  8u
#define CCI_CMD_WRITE                   9u
#define CCI_CMD_READ                    10u
#define CCI_CMD_WRITE_DISABLE_P         11u
#define CCI_CMD_READ_DISABLE_P          12u

#define CCI_CMD_REPORT_IRQ_EN           (1u << 8)

enum EldenCciClkProfile {
    EldenCciClk37p5MHz = 0, /* SM8750 nominal CAM_CC_CCI_n_CLK = 37.5 MHz, 400 kHz I2C */
    EldenCciClk19p2MHz = 1, /* BI_TCXO fallback 19.2 MHz, 400 kHz I2C */
};

typedef struct {
    uint16_t thigh;
    uint16_t tlow;
    uint16_t tsu_sto;
    uint16_t tsu_sta;
    uint16_t thd_dat;
    uint16_t thd_sta;
    uint16_t tbuf;
    uint8_t  scl_stretch_en;
    uint8_t  trdhld;
    uint8_t  tsp;
} EldenCciTiming;

typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t off);
    void (*write32)(void *ctx, uint32_t off, uint32_t val);
    void (*delay_us)(void *ctx, unsigned us);
} EldenCciIo;

typedef struct {
    EldenCciIo io;
    enum EldenCciClkProfile clk_profile;
    EldenCciTiming timing[ELDEN_CCI_NUM_MASTERS];
    uint32_t hw_version;
    uint32_t transfers;
    uint32_t errors;
    uint32_t recoveries;
    uint32_t last_irq_status;
    bool initialized;
} EldenCamCci;

/* Pure command-word builders for CCI master queues. */
uint32_t elden_cci_cmd_set_param(uint8_t addr7);
uint32_t elden_cci_cmd_wait(uint16_t cycles);
uint32_t elden_cci_cmd_report(bool irq_en);
uint32_t elden_cci_cmd_read(uint16_t len);
int elden_cci_cmd_write_pack(const uint8_t *buf, size_t len, bool disable_stop,
                             uint32_t *words_out, size_t max_words, size_t *word_count_out);

/* Return verified 400 kHz Fast-Mode timing table for the chosen CCI core clock profile. */
EldenCciTiming elden_cci_default_timing(enum EldenCciClkProfile profile);

/* Reset entire CCI block, read HW version, clear IRQs, and program 400 kHz master timings. */
int elden_cci_init(EldenCamCci *cci, const EldenCciIo *io, enum EldenCciClkProfile profile);

/* Program timing registers for one master (m in 0..1). */
int elden_cci_configure_master(EldenCamCci *cci, uint8_t master, const EldenCciTiming *timing);

/* Halt queues + reset a single master (m in 0..1) and re-apply timing registers after NACK/timeout. */
int elden_cci_recover_master(EldenCamCci *cci, uint8_t master);

/* Raw I2C byte-stream transfers over CCI master m (0..1), 7-bit address addr7. */
int elden_cci_write(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                    const uint8_t *data, size_t len);
int elden_cci_read(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                   uint8_t *data, size_t len);

/* 16-bit big-endian register address helpers (used by Samsung S5KJNS & GalaxyCore GC08A8). */
int elden_cci_write_reg16_val8(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                               uint16_t reg, uint8_t val);
int elden_cci_write_reg16_val16(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                                uint16_t reg, uint16_t val);
int elden_cci_read_reg16_val8(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                              uint16_t reg, uint8_t *val_out);
int elden_cci_read_reg16_val16(EldenCamCci *cci, uint8_t master, uint8_t addr7,
                               uint16_t reg, uint16_t *val_out);

#ifdef __cplusplus
}
#endif

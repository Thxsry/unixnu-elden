/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Hardware-verified SM8750P (TB322FC / elden) USB-C DisplayPort Alt-Mode register definitions.
 *
 * All physical addresses, register offsets, bitmasks, and tuning values are verified directly
 * against:
 *   - sm8750.dtsi & sm8750-lenovo-elden.dts (kernel-h0cheung)
 *   - stock-elden.dts (fragment@50 sde_dp@af54000 / sde_dp_pll@88eb000)
 *   - Linux drivers/phy/qualcomm/phy-qcom-qmp-combo.c (sm8750_usb3dpphy_cfg, qmp_combo_offsets_v8,
 *     qmp_v8_usb3phy_regs_layout, qmp_v6_dp_* tables, qmp_dp_v6_* & qmp_dp_v5_* swing tables)
 *   - Linux drivers/gpu/drm/msm/dp/dp_reg.h, dp_aux.c, dp_ctrl.c, dp_panel.c
 *   - Linux drivers/clk/qcom/dispcc-sm8750.c, gcc-sm8750.c, tcsrcc-sm8750.c
 *   - Linux drivers/usb/typec/mux/fsa4480.c
 */
#ifndef ELDEN_DP_REGS_H
#define ELDEN_DP_REGS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Status Codes & Common Constants
 * ============================================================================ */
#define ELDEN_DP_OK                  0
#define ELDEN_DP_ERR_INVAL          (-22)
#define ELDEN_DP_ERR_IO             (-5)
#define ELDEN_DP_ERR_BUSY           (-16)
#define ELDEN_DP_ERR_NODEV          (-19)
#define ELDEN_DP_ERR_UNSUPP         (-45)
#define ELDEN_DP_ERR_TIMEOUT        (-60)
#define ELDEN_DP_ERR_NACK           (-70)
#define ELDEN_DP_ERR_DEFER          (-71)
#define ELDEN_DP_ERR_AUX            (-72)
#define ELDEN_DP_ERR_BAD_EDID       (-73)
#define ELDEN_DP_ERR_TRAIN_CR       (-74)
#define ELDEN_DP_ERR_TRAIN_EQ       (-75)
#define ELDEN_DP_ERR_NO_LINK        (-76)
#define ELDEN_DP_ERR_HPD            (-77)

/* Standard DP 1.4 link symbol rates (kHz, i.e. 1/10 of Gbps bit rate). */
#define ELDEN_DP_RATE_RBR_KHZ       162000u  /* 1.62 Gbps/lane (DPCD 0x06) */
#define ELDEN_DP_RATE_HBR_KHZ       270000u  /* 2.70 Gbps/lane (DPCD 0x0a) */
#define ELDEN_DP_RATE_HBR2_KHZ      540000u  /* 5.40 Gbps/lane (DPCD 0x14) */
#define ELDEN_DP_RATE_HBR3_KHZ      810000u  /* 8.10 Gbps/lane (DPCD 0x1e) */

#define ELDEN_DP_BW_CODE_RBR        0x06u
#define ELDEN_DP_BW_CODE_HBR        0x0au
#define ELDEN_DP_BW_CODE_HBR2       0x14u
#define ELDEN_DP_BW_CODE_HBR3       0x1eu

/* ============================================================================
 * 2. SM8750P Physical MMIO Base Addresses, Sizes, IRQs & SMMU (sm8750.dtsi)
 * ============================================================================ */

/* MDSS top (sm8750.dtsi: mdss@ae00000, interrupts = <GIC_SPI 83 IRQ_TYPE_LEVEL_HIGH>) */
#define ELDEN_MDSS_TOP_PA           0x0ae00000ULL
#define ELDEN_MDSS_TOP_BYTES        0x00001000u
#define ELDEN_MDSS_IRQ_SPI          83u
#define ELDEN_MDSS_IRQ_INTID        (32u + ELDEN_MDSS_IRQ_SPI) /* GICv3 INTID 115 */
#define ELDEN_MDSS_DP0_SUBIRQ_BIT   12u                        /* interrupts-extended = <&mdss 12> */
#define ELDEN_MDSS_SMMU_SID         0x0800u                    /* iommus = <&apps_smmu 0x800 0x2> */
#define ELDEN_MDSS_SMMU_MASK        0x0002u

/* MDSS Top register offsets */
#define ELDEN_MDSS_HW_VERSION       0x0000u
#define ELDEN_MDSS_HW_INTR_STATUS   0x0010u /* bit 0=MDP, 4=DSI0, 5=DSI1, 12=DP0 */

/* MDSS DP0 controller (sm8750.dtsi: displayport-controller@af54000, qcom,sm8750-dp)
 * Note: sub-windows fall inside 4 KiB pages 0x0af54000..0x0af57fff. */
#define ELDEN_DP0_AHB_PA            0x0af54000ULL
#define ELDEN_DP0_AHB_BYTES         0x00000104u
#define ELDEN_DP0_AUX_PA            0x0af54200ULL
#define ELDEN_DP0_AUX_PAGE_PA       0x0af54000ULL
#define ELDEN_DP0_AUX_PAGE_OFF      0x00000200u
#define ELDEN_DP0_AUX_BYTES         0x000000c0u
#define ELDEN_DP0_LINK_PA           0x0af55000ULL
#define ELDEN_DP0_LINK_BYTES        0x00000770u
#define ELDEN_DP0_P0_PA             0x0af56000ULL
#define ELDEN_DP0_P0_BYTES          0x0000009cu
#define ELDEN_DP0_P1_PA             0x0af57000ULL
#define ELDEN_DP0_P1_BYTES          0x0000009cu

/* QMP v8 USB3+DP Combo PHY (sm8750.dtsi: usb_dp_qmpphy: phy@88e8000, len 0x4000) */
#define ELDEN_QMP_PHY_PA            0x088e8000ULL
#define ELDEN_QMP_PHY_BYTES         0x00004000u

/* qmp_combo_offsets_v8 (phy-qcom-qmp-combo.c) */
#define ELDEN_QMP_OFF_COM           0x0000u
#define ELDEN_QMP_OFF_USB3_SERDES   0x1000u
#define ELDEN_QMP_OFF_USB3_TXA      0x1400u
#define ELDEN_QMP_OFF_USB3_RXA      0x1600u
#define ELDEN_QMP_OFF_USB3_TXB      0x1800u
#define ELDEN_QMP_OFF_USB3_RXB      0x1a00u
#define ELDEN_QMP_OFF_USB3_PCS_MISC 0x1c00u
#define ELDEN_QMP_OFF_USB3_PCS      0x1e00u
#define ELDEN_QMP_OFF_USB3_PCS_AON  0x2000u
#define ELDEN_QMP_OFF_USB3_PCS_USB  0x2100u
#define ELDEN_QMP_OFF_DP_SERDES     0x3000u /* 0x088eb000 = stock-elden.dts sde_dp_pll@88eb000 */
#define ELDEN_QMP_OFF_DP_TXA        0x3400u
#define ELDEN_QMP_OFF_DP_TXB        0x3800u
#define ELDEN_QMP_OFF_DP_PHY        0x3c00u

/* DISP_CC (sm8750.dtsi: dispcc: clock-controller@af00000, len 0x20000) */
#define ELDEN_DISPCC_PA             0x0af00000ULL
#define ELDEN_DISPCC_BYTES          0x00020000u

/* GCC (sm8750.dtsi: gcc@100000) & TCSRCC (tcsrcc-sm8750.c) */
#define ELDEN_GCC_PA                0x00100000ULL
#define ELDEN_GCC_BYTES             0x00090000u
#define ELDEN_TCSRCC_PA             0x0f204000ULL /* TCSR_USB3_CLKREF_EN at +0x3008 */
#define ELDEN_TCSRCC_BYTES          0x00004000u
#define ELDEN_TCSR_USB3_CLKREF_OFF  0x3008u

/* Board Type-C orientation GPIO & SBU switch (sm8750-lenovo-elden.dts) */
#define ELDEN_TLMM_PA               0x0f100000ULL
#define ELDEN_TLMM_GPIO_STRIDE      0x00001000u
#define ELDEN_TLMM_ORIENT_GPIO      61u /* pmic-glink orientation-gpios = <&tlmm 61 GPIO_ACTIVE_HIGH> */
#define ELDEN_TLMM_ORIENT_PA        (ELDEN_TLMM_PA + (uint64_t)ELDEN_TLMM_ORIENT_GPIO * ELDEN_TLMM_GPIO_STRIDE)
#define ELDEN_TLMM_GPIO_CFG_OFF     0x0000u
#define ELDEN_TLMM_GPIO_IN_OUT_OFF  0x0004u

/* FSA4480 SBU/AUX switch on I2C5 (qupv3_se5_i2c@0x00a94000): 0x43 = long edge, 0x42 = short edge */
#define ELDEN_FSA4480_LONG_I2C_ADDR     0x43u
#define ELDEN_FSA4480_SHORT_I2C_ADDR    0x42u
#define ELDEN_FSA4480_REG_DEVICE_ID     0x00u
#define ELDEN_FSA4480_REG_SWITCH_EN     0x04u
#define ELDEN_FSA4480_REG_SWITCH_SEL    0x05u
#define ELDEN_FSA4480_REG_SWITCH_STAT1  0x07u
#define ELDEN_FSA4480_EN_DEVICE         (1u << 7)
#define ELDEN_FSA4480_EN_SBU            (3u << 5)
#define ELDEN_FSA4480_EN_USB            (3u << 3)
#define ELDEN_FSA4480_SEL_SBU_REVERSE   (3u << 5)
#define ELDEN_FSA4480_SEL_USB           (3u << 3)

/* ============================================================================
 * 3. DISP_CC & GCC Clock/Reset Offsets (dispcc-sm8750.c, gcc-sm8750.c)
 * ============================================================================ */

/* DISP_CC (base 0x0af00000) */
#define ELDEN_DISPCC_MDSS_CORE_BCR          0x8000u
#define ELDEN_DISPCC_MDSS_MDP_CBCR          0x8010u
#define ELDEN_DISPCC_DPTX0_LINK_CBCR        0x804cu
#define ELDEN_DISPCC_DPTX0_USB_RTR_CBCR     0x8050u
#define ELDEN_DISPCC_DPTX0_LINK_INTF_CBCR   0x8054u
#define ELDEN_DISPCC_DPTX0_CRYPTO_CBCR      0x8058u
#define ELDEN_DISPCC_DPTX0_PIXEL0_CBCR      0x805cu
#define ELDEN_DISPCC_DPTX0_PIXEL1_CBCR      0x8060u
#define ELDEN_DISPCC_DPTX0_AUX_CBCR         0x8064u
#define ELDEN_DISPCC_MDSS_AHB_CBCR          0x80b0u
#define ELDEN_DISPCC_DPTX0_LINK_CMD_RCGR    0x81e8u /* parent_map_8: 0=TCXO, 1=DP0_LINK */
#define ELDEN_DISPCC_DPTX0_LINK_DIV         0x8200u
#define ELDEN_DISPCC_DPTX0_PIXEL0_CMD_RCGR  0x8204u /* mnd_width=16; parent_map_5: 2=DP0_VCO_DIV */
#define ELDEN_DISPCC_DPTX0_PIXEL1_CMD_RCGR  0x821cu
#define ELDEN_DISPCC_DPTX0_AUX_CMD_RCGR     0x8234u /* parent_map_0: 0=BI_TCXO 19.2 MHz */
#define ELDEN_DISPCC_MDSS_AHB_CMD_RCGR      0x8360u
#define ELDEN_DISPCC_MDSS_GDSCR             0x9000u

#define ELDEN_CBCR_CLK_ENABLE               (1u << 0)
#define ELDEN_CBCR_CLK_OFF                  (1u << 31)
#define ELDEN_GDSCR_PWR_ON                  (1u << 31)
#define ELDEN_GDSCR_SW_COLLAPSE             (1u << 0)

/* GCC (base 0x00100000) USB3/DP Combo PHY & Display clocks/resets */
#define ELDEN_GCC_DISP_HF_AXI_CBCR          0x27008u
#define ELDEN_GCC_USB3_PRIM_PHY_AUX_CBCR    0x39064u
#define ELDEN_GCC_USB3_PRIM_PHY_COM_AUX_CBCR 0x39068u
#define ELDEN_GCC_USB3_PRIM_PHY_PIPE_CBCR   0x3906cu
#define ELDEN_GCC_USB3_PHY_PRIM_BCR         0x50000u
#define ELDEN_GCC_USB3_DP_PHY_PRIM_BCR      0x50008u
#define ELDEN_GCC_USB3_PHY_GDSCR            0x50018u

/* ============================================================================
 * 4. MDSS DP0 Controller Registers (drivers/gpu/drm/msm/dp/dp_reg.h)
 * ============================================================================ */

/* --- Window: DP_AHB (0x0af54000, len 0x104) --- */
#define DP_AHB_HW_VERSION                   0x0000u
#define DP_AHB_SW_RESET                     0x0010u
#define  DP_SW_RESET_ASSERT                 (1u << 0)
#define DP_AHB_PHY_CTRL                     0x0014u
#define  DP_PHY_CTRL_SW_RESET_PLL           (1u << 0)
#define  DP_PHY_CTRL_SW_RESET               (1u << 2)
#define DP_AHB_CLK_CTRL                     0x0018u
#define DP_AHB_CLK_ACTIVE                   0x001cu
#define DP_AHB_INTR_STATUS                  0x0020u
#define  DP_INTR_HPD                        (1u << 0)
#define  DP_INTR_AUX_XFER_DONE              (1u << 3)
#define  DP_INTR_WRONG_ADDR                 (1u << 6)
#define  DP_INTR_TIMEOUT                    (1u << 9)
#define  DP_INTR_NACK_DEFER                 (1u << 12)
#define  DP_INTR_WRONG_DATA_CNT             (1u << 15)
#define  DP_INTR_I2C_NACK                   (1u << 18)
#define  DP_INTR_I2C_DEFER                  (1u << 21)
#define  DP_INTR_PLL_UNLOCKED               (1u << 24)
#define  DP_INTR_AUX_ERROR                  (1u << 27)
#define  DP_INTR_STATUS1_ACK_SHIFT          1u
#define  DP_INTR_STATUS1_MASK_SHIFT         2u
#define  DP_INTR_STATUS1_AUX_ALL            (DP_INTR_AUX_XFER_DONE | DP_INTR_WRONG_ADDR | \
                                             DP_INTR_TIMEOUT | DP_INTR_NACK_DEFER |       \
                                             DP_INTR_WRONG_DATA_CNT | DP_INTR_I2C_NACK |  \
                                             DP_INTR_I2C_DEFER | DP_INTR_AUX_ERROR)
#define  DP_INTR_STATUS1_ALL                (DP_INTR_STATUS1_AUX_ALL | DP_INTR_PLL_UNLOCKED)
#define DP_AHB_INTR_STATUS2                 0x0024u
#define  DP_INTR_READY_FOR_VIDEO            (1u << 0)
#define  DP_INTR_IDLE_PATTERN_SENT          (1u << 3)
#define  DP_INTR_FRAME_END                  (1u << 6)
#define  DP_INTR_CRC_UPDATED                (1u << 9)
#define DP_AHB_INTR_STATUS3                 0x0028u
#define DP_AHB_INTR_STATUS4                 0x002cu
#define DP_AHB_INTR_MASK4                   0x0030u

/* --- Window: DP_AUX (0x0af54200, len 0xc0) --- */
#define DP_AUX_HPD_CTRL                     0x0000u
#define  DP_HPD_CTRL_HPD_EN                 (1u << 0)
#define DP_AUX_HPD_INT_STATUS               0x0004u
#define  DP_HPD_STATE_STATUS_SHIFT          29u
#define  DP_HPD_STATE_STATUS_MASK           0x00000007u
#define  DP_HPD_STATE_DISCONNECTED          0u
#define  DP_HPD_STATE_PENDING               1u
#define  DP_HPD_STATE_CONNECTED             2u
#define  DP_HPD_STATE_CONNECTED_RAW         0x40000000u
#define DP_AUX_HPD_INT_ACK                  0x0008u
#define DP_AUX_HPD_INT_MASK                 0x000cu
#define  DP_HPD_INT_PLUG                    (1u << 0)
#define  DP_HPD_INT_IRQ                     (1u << 1)
#define  DP_HPD_INT_REPLUG                  (1u << 2)
#define  DP_HPD_INT_UNPLUG                  (1u << 3)
#define  DP_HPD_INT_ALL                     0x0fu
#define DP_AUX_HPD_REFTIMER                 0x0018u
#define  DP_HPD_REFTIMER_ENABLE             (1u << 16)
#define DP_AUX_HPD_EVENT_TIME_0             0x001cu
#define DP_AUX_HPD_EVENT_TIME_1             0x0020u
#define DP_AUX_CTRL                         0x0030u
#define  DP_AUX_CTRL_ENABLE                 (1u << 0)
#define  DP_AUX_CTRL_RESET                  (1u << 1)
#define DP_AUX_DATA                         0x0034u
#define  DP_AUX_DATA_READ                   (1u << 0)
#define  DP_AUX_DATA_WRITE                  0x00000000u
#define  DP_AUX_DATA_OFFSET                 8u
#define  DP_AUX_DATA_INDEX_OFFSET           16u
#define  DP_AUX_DATA_MASK                   0x0000ff00u
#define  DP_AUX_DATA_INDEX_WRITE            (1u << 31)
#define DP_AUX_TRANS_CTRL                   0x0038u
#define  DP_AUX_TRANS_CTRL_I2C              (1u << 8)
#define  DP_AUX_TRANS_CTRL_GO               (1u << 9)
#define  DP_AUX_TRANS_CTRL_NO_SEND_ADDR     (1u << 10)
#define  DP_AUX_TRANS_CTRL_NO_SEND_STOP     (1u << 11)
#define DP_AUX_TIMEOUT_COUNT                0x003cu
#define DP_AUX_LIMITS                       0x0040u
#define DP_AUX_STATUS                       0x0044u
#define DP_AUX_PHY_INT_CLEAR                0x004cu
#define DP_AUX_PHY_BIST_CFG                 0x0050u
#define DP_AUX_INTERRUPT_TRANS_NUM          0x00a0u
#define DP_AUX_PHY_INT_STATUS               0x00bcu

/* --- Window: DP_LINK (0x0af55000, len 0x770) --- */
#define DP_LINK_MAINLINK_CTRL               0x0000u
#define  DP_MAINLINK_CTRL_ENABLE            (1u << 0)
#define  DP_MAINLINK_CTRL_RESET             (1u << 1)
#define  DP_MAINLINK_CTRL_SW_BYPASS_SCRAM   (1u << 4)
#define  DP_MAINLINK_FB_BOUNDARY_SEL        (1u << 25)
#define DP_LINK_STATE_CTRL                  0x0004u
#define  DP_STATE_CTRL_LINK_TPS1            (1u << 0)
#define  DP_STATE_CTRL_LINK_TPS2            (1u << 1)
#define  DP_STATE_CTRL_LINK_TPS3            (1u << 2)
#define  DP_STATE_CTRL_LINK_TPS4            (1u << 3)
#define  DP_STATE_CTRL_SEND_VIDEO           (1u << 7)
#define  DP_STATE_CTRL_PUSH_IDLE            (1u << 8)
#define DP_LINK_CONFIGURATION_CTRL          0x0008u
#define  DP_CFG_CTRL_SYNC_ASYNC_CLK         (1u << 0)
#define  DP_CFG_CTRL_STATIC_DYNAMIC_CN      (1u << 1)
#define  DP_CFG_CTRL_P_INTERLACED           (1u << 2) /* 1 = progressive video */
#define  DP_CFG_CTRL_NUM_LANES_SHIFT        4u
#define  DP_CFG_CTRL_ENHANCED_FRAMING       (1u << 6)
#define  DP_CFG_CTRL_SEND_VSC               (1u << 7)
#define  DP_CFG_CTRL_BPC_SHIFT              8u        /* 0=6bpc, 1=8bpc, 2=10bpc */
#define  DP_CFG_CTRL_ASSR                   (1u << 10)
#define  DP_CFG_CTRL_RGB_YUV                (1u << 11)
#define  DP_CFG_CTRL_LSCLK_DIV_SHIFT        13u       /* 2 = 1/4 LCLK */
#define DP_LINK_SOFTWARE_MVID               0x0010u
#define DP_LINK_SOFTWARE_NVID               0x0018u
#define DP_LINK_TOTAL_HOR_VER               0x001cu
#define DP_LINK_START_HOR_VER_FROM_SYNC     0x0020u
#define DP_LINK_HSYNC_VSYNC_WIDTH_POLARITY  0x0024u
#define DP_LINK_ACTIVE_HOR_VER              0x0028u
#define DP_LINK_MISC1_MISC0                 0x002cu
#define  DP_MISC0_SYNCHRONOUS_CLK           (1u << 0)
#define  DP_MISC0_COLORIMETRY_SHIFT         1u
#define  DP_MISC0_BPC_SHIFT                 5u        /* 0=6bpc, 1=8bpc, 2=10bpc, 3=12bpc */
#define  DP_MISC1_VSC_SDP                   (1u << 14)
#define DP_LINK_VALID_BOUNDARY              0x0030u
#define DP_LINK_VALID_BOUNDARY_2            0x0034u
#define DP_LINK_LOGICAL2PHYSICAL_LANE_MAP   0x0038u
#define  DP_LANE_MAP_DEFAULT_0123           0x000000e4u /* L0=0, L1=1, L2=2, L3=3 */
#define DP_LINK_MAINLINK_READY              0x0040u
#define  DP_MAINLINK_READY_FOR_VIDEO        (1u << 0)
#define  DP_MAINLINK_READY_LT_SHIFT         3u        /* TPSn ready = BIT(n-1) << 3 */
#define DP_LINK_MAINLINK_LEVELS             0x0044u
#define DP_LINK_TU                          0x004cu
#define DP_LINK_HBR2_COMPL_SCRAM_RESET      0x0054u
#define DP_LINK_COMPRESSION_MODE_CTRL       0x0180u

/* --- Window: DP_P0 (0x0af56000, len 0x9c) --- */
#define DP_P0_BIST_ENABLE                   0x0000u
#define DP_P0_TIMING_ENGINE_EN              0x0010u
#define DP_P0_INTF_CONFIG                   0x0014u
#define  DP_INTF_CONFIG_DATABUS_WIDEN       (1u << 4)
#define DP_P0_TPG_MAIN_CONTROL              0x0060u
#define DP_P0_TPG_VIDEO_CONFIG              0x0064u
#define DP_P0_DSC_DTO                       0x007cu
#define DP_P0_ASYNC_FIFO_CONFIG             0x0088u

/* ============================================================================
 * 5. QMP v8 USB3+DP Combo PHY Registers (phy-qcom-qmp-*.h, sm8750_usb3dpphy_cfg)
 * ============================================================================ */

/* DP COM block (offset +0x0000, phy-qcom-qmp-dp-com-v3.h) */
#define QMP_DP_COM_PHY_MODE_CTRL            0x0000u
#define  QMP_DP_COM_MODE_USB3               (1u << 0)
#define  QMP_DP_COM_MODE_DP                 (1u << 1)
#define QMP_DP_COM_SW_RESET                 0x0004u
#define  QMP_DP_COM_SW_RESET_BIT            (1u << 0)
#define QMP_DP_COM_POWER_DOWN_CTRL          0x0008u
#define  QMP_DP_COM_SW_PWRDN                (1u << 0)
#define QMP_DP_COM_SWI_CTRL                 0x000cu
#define QMP_DP_COM_TYPEC_CTRL               0x0010u
#define  QMP_DP_COM_SW_PORTSELECT_VAL       (1u << 0) /* 0=normal, 1=flipped/reverse */
#define  QMP_DP_COM_SW_PORTSELECT_MUX       (1u << 1)
#define  QMP_DP_COM_INVERT_CC_POLARITY      (1u << 2)
#define QMP_DP_COM_TYPEC_PWRDN_CTRL         0x0014u
#define QMP_DP_COM_RESET_OVRD_CTRL          0x001cu
#define  QMP_DP_COM_SW_DPPHY_RESET          (1u << 0)
#define  QMP_DP_COM_SW_DPPHY_RESET_MUX      (1u << 1)
#define  QMP_DP_COM_SW_USB3PHY_RESET        (1u << 2)
#define  QMP_DP_COM_SW_USB3PHY_RESET_MUX    (1u << 3)

/* USB3 PCS block (offset +0x1e00, phy-qcom-qmp-pcs-v8.h) */
#define QMP_V8_PCS_SW_RESET                 0x0000u
#define QMP_V8_PCS_STATUS1                  0x0014u
#define QMP_V8_PCS_POWER_DOWN_CONTROL       0x0040u
#define QMP_V8_PCS_START_CONTROL            0x0044u

/* DP SERDES block (offset +0x3000, QSERDES_V6_COM_* & qmp_v8_usb3phy_regs_layout) */
#define QMP_DP_COM_HSCLK_SEL_1              0x003cu
#define QMP_DP_COM_BIN_VCOCAL_CMP_CODE1_M0  0x0058u
#define QMP_DP_COM_BIN_VCOCAL_CMP_CODE2_M0  0x005cu
#define QMP_DP_COM_CP_CTRL_M0               0x0070u
#define QMP_DP_COM_PLL_RCTRL_M0             0x0074u
#define QMP_DP_COM_PLL_CCTRL_M0             0x0078u
#define QMP_DP_COM_PLL_CORE_CLK_DIV_M0      0x007cu
#define QMP_DP_COM_LOCK_CMP1_M0             0x0080u
#define QMP_DP_COM_LOCK_CMP2_M0             0x0084u
#define QMP_DP_COM_DEC_START_M0             0x0088u
#define QMP_DP_COM_DIV_FRAC_START1_M0       0x0090u
#define QMP_DP_COM_DIV_FRAC_START2_M0       0x0094u
#define QMP_DP_COM_DIV_FRAC_START3_M0       0x0098u
#define QMP_DP_COM_INTEGLOOP_GAIN0_M0       0x00a0u
#define QMP_DP_COM_INTEGLOOP_GAIN1_M0       0x00a4u
#define QMP_DP_COM_BG_TIMER                 0x00bcu
#define QMP_DP_COM_BIAS_EN_CLKBUFLR_EN      0x00dcu
#define QMP_DP_COM_CLK_ENABLE1              0x00e0u
#define QMP_DP_COM_SYS_CLK_CTRL             0x00e4u
#define QMP_DP_COM_SYSCLK_BUF_ENABLE        0x00e8u
#define QMP_DP_COM_PLL_IVCO                 0x00f4u
#define QMP_DP_COM_SYSCLK_EN_SEL            0x0110u
#define QMP_DP_COM_RESETSM_CNTRL            0x0118u
#define QMP_DP_COM_LOCK_CMP_EN              0x0120u
#define QMP_DP_COM_VCO_TUNE_CTRL            0x013cu
#define QMP_DP_COM_VCO_TUNE_MAP             0x0140u
#define QMP_DP_COM_CLK_SELECT               0x0164u
#define QMP_DP_COM_CORE_CLK_EN              0x0170u
#define QMP_DP_COM_CMN_CONFIG_1             0x0174u
#define QMP_DP_COM_SVS_MODE_CLK_SEL         0x017cu
/* qmp_v8_usb3phy_regs_layout status registers for sm8750_usb3dpphy_cfg */
#define QMP_DP_COM_V8_CMN_STATUS            0x02c8u /* bit 0=C_READY, bit 1=PLL_LOCK */
#define QMP_DP_COM_V8_C_READY_STATUS        0x02f0u /* bit 0=C_READY */

/* DP TXA (+0x3400) & DP TXB (+0x3800) (QSERDES_V6_TX_* / QSERDES_V8_TX_*) */
#define QMP_DP_TX_CLKBUF_ENABLE             0x0008u
#define QMP_DP_TX_EMP_POST1_LVL             0x000cu
#define  QMP_DP_TX_EMP_MUX_EN               (1u << 5) /* 0x20 */
#define QMP_DP_TX_DRV_LVL                   0x0014u
#define  QMP_DP_TX_DRV_MUX_EN               (1u << 5) /* 0x20 */
#define QMP_DP_TX_RESET_TSYNC_EN            0x001cu
#define QMP_DP_TX_PRE_STALL_LDO_BOOST_EN    0x0020u
#define QMP_DP_TX_BAND                      0x0024u
#define QMP_DP_TX_INTERFACE_SELECT          0x002cu
#define QMP_DP_TX_RES_CODE_LANE_OFFSET_TX   0x003cu
#define QMP_DP_TX_RES_CODE_LANE_OFFSET_RX   0x0040u
#define QMP_DP_TX_TRANSCEIVER_BIAS_EN       0x0054u
#define QMP_DP_TX_HIGHZ_DRVR_EN             0x0058u
#define QMP_DP_TX_POL_INV                   0x005cu
#define QMP_DP_TX_PARRATE_REC_DET_IDLE_EN   0x0060u
#define QMP_DP_TX_TRAN_DRVR_EMP_EN          0x00c0u
#define QMP_DP_TX_INTERFACE_MODE            0x00c4u
#define QMP_DP_TX_VMODE_CTRL1               0x00c8u

/* DP PHY block (+0x3c00, phy-qcom-qmp-dp-phy.h / v4 / v6) */
#define QMP_DP_PHY_REVISION_ID0             0x0000u
#define QMP_DP_PHY_REVISION_ID1             0x0004u
#define QMP_DP_PHY_REVISION_ID2             0x0008u
#define QMP_DP_PHY_REVISION_ID3             0x000cu
#define QMP_DP_PHY_CFG                      0x0010u
#define QMP_DP_PHY_CFG_1                    0x0014u
#define QMP_DP_PHY_PD_CTL                   0x0018u
#define  QMP_DP_PHY_PD_PWRDN                0x001u
#define  QMP_DP_PHY_PD_PSR_PWRDN            0x002u
#define  QMP_DP_PHY_PD_AUX_PWRDN            0x004u
#define  QMP_DP_PHY_PD_LANE_0_1_PWRDN       0x008u
#define  QMP_DP_PHY_PD_LANE_2_3_PWRDN       0x010u
#define  QMP_DP_PHY_PD_PLL_PWRDN            0x020u
#define  QMP_DP_PHY_PD_CLAMP_EN             0x040u
#define QMP_DP_PHY_MODE                     0x001cu
#define  QMP_DP_PHY_MODE_NORMAL             0x5cu
#define  QMP_DP_PHY_MODE_FLIPPED            0x4cu
#define QMP_DP_PHY_AUX_CFG0                 0x0020u
#define QMP_DP_PHY_AUX_CFG1                 0x0024u
#define QMP_DP_PHY_AUX_CFG2                 0x0028u
#define QMP_DP_PHY_AUX_CFG3                 0x002cu
#define QMP_DP_PHY_AUX_CFG4                 0x0030u
#define QMP_DP_PHY_AUX_CFG5                 0x0034u
#define QMP_DP_PHY_AUX_CFG6                 0x0038u
#define QMP_DP_PHY_AUX_CFG7                 0x003cu
#define QMP_DP_PHY_AUX_CFG8                 0x0040u
#define QMP_DP_PHY_AUX_CFG9                 0x0044u
#define QMP_DP_PHY_AUX_INT_MASK             0x0054u /* QSERDES_V4_DP_PHY_AUX_INTERRUPT_MASK */
#define  QMP_DP_PHY_AUX_ERR_MASK_ALL        0x1fu
#define QMP_DP_PHY_AUX_INT_CLEAR            0x0058u
#define QMP_DP_PHY_VCO_DIV                  0x0070u /* QSERDES_V6_DP_PHY_VCO_DIV */
#define QMP_DP_PHY_TX0_TX1_LANE_CTL         0x0078u /* QSERDES_V4_DP_PHY_TX0_TX1_LANE_CTL */
#define QMP_DP_PHY_TX2_TX3_LANE_CTL         0x009cu /* QSERDES_V4_DP_PHY_TX2_TX3_LANE_CTL */
#define QMP_DP_PHY_AUX_INT_STATUS           0x00e0u /* QSERDES_V6_DP_PHY_AUX_INTERRUPT_STATUS */
#define QMP_DP_PHY_STATUS                   0x00e4u /* QSERDES_V6_DP_PHY_STATUS: b0=C_READY, b1=PHY_READY */

/* ============================================================================
 * 6. VESA DisplayPort 1.4 DPCD Register Offsets
 * ============================================================================ */
#define DPCD_DPCD_REV                       0x00000u
#define DPCD_MAX_LINK_RATE                  0x00001u
#define DPCD_MAX_LANE_COUNT                 0x00002u
#define  DPCD_MAX_LANE_COUNT_MASK           0x1fu
#define  DPCD_TPS3_SUPPORTED                (1u << 6)
#define  DPCD_ENHANCED_FRAME_CAP            (1u << 7)
#define DPCD_MAX_DOWNSPREAD                 0x00003u
#define  DPCD_MAX_DOWNSPREAD_0_5            (1u << 0)
#define  DPCD_NO_AUX_HANDSHAKE_LINK_TRAIN   (1u << 6)
#define  DPCD_TPS4_SUPPORTED                (1u << 7)
#define DPCD_NORP                           0x00004u
#define DPCD_DOWNSTREAMPORT_PRESENT         0x00005u
#define DPCD_MAIN_LINK_CHANNEL_CODING       0x00006u
#define DPCD_EDP_CONFIGURATION_CAP          0x0000du
#define  DPCD_ASSR_CAP                      (1u << 0)
#define DPCD_TRAINING_AUX_RD_INTERVAL       0x0000eu
#define  DPCD_TRAINING_AUX_RD_MASK          0x7fu

#define DPCD_LINK_BW_SET                    0x00100u
#define DPCD_LANE_COUNT_SET                 0x00101u
#define  DPCD_LANE_COUNT_ENHANCED_FRAME_EN  (1u << 7)
#define DPCD_TRAINING_PATTERN_SET           0x00102u
#define  DPCD_TRAINING_PATTERN_DISABLE      0x00u
#define  DPCD_TRAINING_PATTERN_1            0x01u
#define  DPCD_TRAINING_PATTERN_2            0x02u
#define  DPCD_TRAINING_PATTERN_3            0x03u
#define  DPCD_TRAINING_PATTERN_4            0x07u
#define  DPCD_LINK_SCRAMBLING_DISABLE       (1u << 5)
#define DPCD_TRAINING_LANE0_SET             0x00103u
#define DPCD_TRAINING_LANE1_SET             0x00104u
#define DPCD_TRAINING_LANE2_SET             0x00105u
#define DPCD_TRAINING_LANE3_SET             0x00106u
#define  DPCD_TRAIN_VOLTAGE_SWING_MASK      0x03u
#define  DPCD_TRAIN_MAX_SWING_REACHED       (1u << 2)
#define  DPCD_TRAIN_PRE_EMPHASIS_SHIFT      3u
#define  DPCD_TRAIN_PRE_EMPHASIS_MASK       (0x03u << 3)
#define  DPCD_TRAIN_MAX_PRE_EMPH_REACHED    (1u << 5)
#define DPCD_DOWNSPREAD_CTRL                0x00107u
#define  DPCD_SPREAD_AMP_0_5                (1u << 4)
#define DPCD_MAIN_LINK_CHANNEL_CODING_SET   0x00108u
#define  DPCD_SET_ANSI_8B10B                0x01u
#define DPCD_EDP_CONFIGURATION_SET          0x0010au
#define  DPCD_ASSR_ENABLE                   (1u << 0)

#define DPCD_SINK_COUNT                     0x00200u
#define DPCD_DEVICE_SERVICE_IRQ_VECTOR      0x00201u
#define DPCD_LANE0_1_STATUS                 0x00202u
#define DPCD_LANE2_3_STATUS                 0x00203u
#define  DPCD_LANE_CR_DONE                  (1u << 0)
#define  DPCD_LANE_CHANNEL_EQ_DONE          (1u << 1)
#define  DPCD_LANE_SYMBOL_LOCKED            (1u << 2)
#define  DPCD_LANE_EQ_BITS                  (DPCD_LANE_CR_DONE | DPCD_LANE_CHANNEL_EQ_DONE | DPCD_LANE_SYMBOL_LOCKED)
#define DPCD_LANE_ALIGN_STATUS_UPDATED      0x00204u
#define  DPCD_INTERLANE_ALIGN_DONE          (1u << 0)
#define DPCD_SINK_STATUS                    0x00205u
#define DPCD_ADJUST_REQUEST_LANE0_1         0x00206u
#define DPCD_ADJUST_REQUEST_LANE2_3         0x00207u

#define DPCD_SET_POWER                      0x00600u
#define  DPCD_SET_POWER_D0                  0x01u
#define  DPCD_SET_POWER_D3                  0x02u

/* ============================================================================
 * 7. Unified Freestanding MMIO Abstraction
 * ============================================================================ */
enum EldenDpWin {
    EldenDpWinMdssTop = 0,
    EldenDpWinDpAhb,
    EldenDpWinDpAux,
    EldenDpWinDpLink,
    EldenDpWinDpP0,
    EldenDpWinQmpPhy,
    EldenDpWinDispcc,
    EldenDpWinTlmmOrient,
    EldenDpWinCount
};

typedef struct EldenDpOps {
    uint32_t (*read32)(void *ctx, enum EldenDpWin win, uint32_t off);
    void     (*write32)(void *ctx, enum EldenDpWin win, uint32_t off, uint32_t val);
    void     (*delay_us)(void *ctx, unsigned us);
    void     (*barrier)(void *ctx);
} EldenDpOps;

typedef struct EldenDpHw {
    const EldenDpOps *ops;
    void             *ctx;
    uint32_t          aux_xfers;
    uint32_t          aux_defers;
    uint32_t          aux_nacks;
    uint32_t          aux_timeouts;
    uint32_t          aux_phy_errors;
} EldenDpHw;

static inline uint32_t elden_dp_read32(const EldenDpHw *hw, enum EldenDpWin win, uint32_t off)
{
    return hw->ops->read32(hw->ctx, win, off);
}

static inline void elden_dp_write32(const EldenDpHw *hw, enum EldenDpWin win, uint32_t off, uint32_t val)
{
    hw->ops->write32(hw->ctx, win, off, val);
}

static inline void elden_dp_delay_us(const EldenDpHw *hw, unsigned us)
{
    if (hw->ops->delay_us) hw->ops->delay_us(hw->ctx, us);
}

static inline void elden_dp_barrier(const EldenDpHw *hw)
{
    if (hw->ops->barrier) hw->ops->barrier(hw->ctx);
}

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_DP_REGS_H */

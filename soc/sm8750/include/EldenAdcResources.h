/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
/* Lenovo TB322FC (SM8750P) SPMI v7.2 and PMK8550 ADC5 Gen3 SDAM bindings
 * verified against stock-elden.dts and UniXNU_elden hardware probes. */
#define ELDEN_ADC_SPMI_CORE 0x0c400000ULL
#define ELDEN_ADC_SPMI_CORE_BYTES 0x3000u
#define ELDEN_ADC_SPMI_OWNER 0x0c42d000ULL
#define ELDEN_ADC_SPMI_OWNER_BYTES 0x4000u
#define ELDEN_ADC_SPMI_OBSERVER 0x0c440000ULL
#define ELDEN_ADC_SPMI_WRITER 0x0c500000ULL
#define ELDEN_ADC_SPMI_VERSION 0x70020000u
#define ELDEN_ADC_SPMI_APIDS 896u
#define ELDEN_ADC_SPMI_EE 0u

/* PMK8550 VADC SDAM0 (EE0-owned, APID 593 on TB322FC). */
#define ELDEN_ADC_SDAM_SID 0u
#define ELDEN_ADC_SDAM_BASE 0x9000u

/* PMIH010x (SID 7, ADC5 Gen4) & PM8550 (SID 1, ADC5 Gen3) channels. */
#define ELDEN_ADC_PMIH_SID 7u
#define ELDEN_ADC_PM8550_SID 1u
#define ELDEN_ADC_VBAT_AMUX 0x8fu        /* pmih010x_vbat_sns_qbg, pre-scaling 1/3 */
#define ELDEN_ADC_VPH_AMUX 0x8eu         /* pmih010x_vph_pwr / pm8550_vph_pwr, 1/3 */
#define ELDEN_ADC_BATT1_THERM_AMUX 0x44u /* pmih0104_batt_pack_therm, ratiometric */
#define ELDEN_ADC_BATT2_THERM_AMUX 0x4cu /* pmih0104_batt2_pack_therm, ratiometric */
#define ELDEN_ADC_USB1_THERM_AMUX 0x47u  /* pmih0104_usb1_conn_therm, ratiometric */

#define ELDEN_ADC_GEN4_DECIMATION 1u
#define ELDEN_ADC_GEN3_DECIMATION 2u
#define ELDEN_ADC_GEN4_SETTLE 0u
#define ELDEN_ADC_GEN3_SETTLE 2u
#define ELDEN_ADC_GEN4_FULL_SCALE 65535u
#define ELDEN_ADC_GEN3_FULL_SCALE 16384u
/* Mainline Linux qcom-spmi-adc5-gen3.c / qcom-vadc-common.h hardware-calibrated
 * absolute voltage full-scale code (ADC5_FULL_SCALE_CODE = 0x70e4 = 28900,
 * VADC5_MAX_CODE = 0x7fff, Vref = 1875 mV, 1:3 prescaler => 5625 mV full scale).
 * Hardware-verified on TB322FC Root-269 (PMIH010x VBAT=0x5402->4186mV,
 * PMIH010x VPH=0x5439->4197mV, PM8550 VPH=0x5462->4205mV). */
#define ELDEN_ADC_VOLT_FULL_SCALE 0x70e4u
#define ELDEN_ADC_VOLT_MAX_CODE 0x7fffu
#define ELDEN_ADC_VREF_MV 1875u

/* Read-only SID 7 charger observer targets (NEVER map writer pages). */
#define ELDEN_DC_PMIC_SID 7u
#define ELDEN_DC_PATH_BASE 0x2700u
#define ELDEN_DC_USB_BASE 0x2900u
#define ELDEN_DC_LIMIT_BASE 0x2a00u

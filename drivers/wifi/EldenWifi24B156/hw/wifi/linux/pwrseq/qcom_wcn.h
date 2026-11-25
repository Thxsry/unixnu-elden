/* SPDX-License-Identifier: GPL-2.0-only */
/* Standalone ABI-checked header matching prepared-peach/tree/include/linux/pwrseq/qcom_wcn.h
 * for compiling QmiPower.c directly against XNU headers without Linux header collisions. */
#pragma once
#include <stddef.h>
#include <stdint.h>

struct device;

#define PWRSEQ_QCOM_WCN_PMU_PIN_NAME_LEN 32
#define PWRSEQ_QCOM_WCN_PMU_MAX_PARAMS   16

struct pwrseq_qcom_wcn_pmu_param {
    uint8_t pin_name[PWRSEQ_QCOM_WCN_PMU_PIN_NAME_LEN];
    uint32_t wake_volt_valid;
    uint32_t wake_volt;
    uint32_t sleep_volt_valid;
    uint32_t sleep_volt;
};

int pwrseq_qcom_wcn_set_ol_cpr(struct device *consumer,
                               const struct pwrseq_qcom_wcn_pmu_param *params,
                               size_t num_params);

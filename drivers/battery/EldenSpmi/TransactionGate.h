/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { EldenSpmiAdcOwner = 1, EldenSpmiBtOwner = 2, EldenSpmiRtcOwner = 3, EldenSpmiButtonsOwner = 4 };
typedef void (*EldenSpmiDelay)(void *, unsigned);
/* Shared bus0/EE0 SPMI transaction gate. Never sleep or log while holding it.
 * An uncertain completion poisons the gate until reset. */
int elden_spmi_transaction_acquire(unsigned owner, void *context, EldenSpmiDelay delay);
int elden_spmi_transaction_release(unsigned owner, bool uncertain);
uint32_t elden_spmi_transaction_state(void);
#ifdef __cplusplus
}
#endif

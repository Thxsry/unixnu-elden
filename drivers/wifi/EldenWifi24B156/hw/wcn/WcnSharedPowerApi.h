/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared WCN7861 Bluetooth power lease API exported by EldenWifi24B156.cpp
 * (backed by gPlat->wcnShared + prepareSleepClockAndWcnPins). */
#ifndef ELDEN_WCN_SHARED_POWER_API_H
#define ELDEN_WCN_SHARED_POWER_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Acquires the shared WCN7861 power rails + 32.768 kHz sleep clock + AOSS PDC
 * + PMIC GPIO 0x58a BT_EN high for Bluetooth, safely coexisting with live Wi-Fi.
 * Returns 0 and writes a strictly increasing epoch to *out_epoch on success. */
int elden_wcn_bt_acquire(uint64_t *out_epoch);

/* Drives PMIC GPIO 0x58a BT_EN low, waits 100 ms, verifies low readback, and
 * releases the Bluetooth lease without disturbing live Wi-Fi or shared rails. */
int elden_wcn_bt_stop(uint64_t epoch);

/* Epoch-bound lease check consumed by UartBackend.cpp / UartPlatform.c:
 *   operation == 1 (Acquire) / 2 (Live): 0 iff BT lease is live for epoch.
 *   operation == 3 (RadioStopped):       0 iff BT epoch was cleanly stopped. */
int elden_wcn_power_lease_check(uint64_t epoch, unsigned operation);

/* Returns live verified GPLL0 parent rate (source 1 = main 600 MHz, source 6 =
 * even 300 MHz) when BT epoch is live or cleanly stopped; 0 otherwise. */
uint32_t elden_wcn_power_parent_hz(uint64_t epoch, unsigned source);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_WCN_SHARED_POWER_API_H */

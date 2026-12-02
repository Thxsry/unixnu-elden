/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 24B156 Phase 2 Bluetooth Host Bridge API (kern_control + IOService + kern.elden_bt_bootstrap).
 *
 * Lifecycle (elden-bt=4):
 *   1. elden_bt_p2_begin()   -> heap-allocates host state, publishes kern.elden_bt_bootstrap=Starting.
 *   2. Phase 1 runs WCN shared power + UART14 + 5-blob download + HCI bring-up.
 *   3. On success: elden_bt_p2_publish(...) hands live UART14 + H4 state to PbBridge, registers
 *      com.apple.uart.sk.bluetooth kern_control, publishes platform "bluetooth" service + DT props,
 *      sets kern.elden_bt_bootstrap=Ready, then elden_bt_p2_run() pumps packets until shutdown/guard.
 *   4. On failure: elden_bt_p2_fail(err) retracts service/DT and sets kern.elden_bt_bootstrap=Failed. */
#ifndef ELDEN_BT_HOST_24B156_H
#define ELDEN_BT_HOST_24B156_H

#include <stddef.h>
#include <stdint.h>
#include "EldenBtBootstrapAbi.h"
#include "Wcn7861Startup.h"

#ifdef __cplusplus
extern "C" {
#endif

int      elden_bt_p2_begin(void);
int      elden_bt_p2_publish(const EldenWcnStartupIo *uart, uint64_t epoch,
                             uint16_t manufacturer, uint16_t patch_version,
                             const uint8_t wire_address[6],
                             const PbH4Rx *rx, const uint8_t *rest, size_t rest_bytes);
void     elden_bt_p2_run(void);
void     elden_bt_p2_stop(void);
void     elden_bt_p2_fail(int error);
unsigned elden_bt_p2_state(void);

/* Phase 2 S2Idle hooks for IOPMrootDomain:
 *  - elden_bt_is_ready(): 1 if BT is disabled/not started, Ready, or Failed;
 *    0 while mid-initialization / mid-firmware-download (prevents mid-FW suspend crash).
 *  - elden_bt_acl_active(): number of active BR/EDR ACL/SCO handles (0x0000..0x0EFF,
 *    excluding debug handle 0x2edc); non-zero inhibits S2Idle so lock-screen A2DP never drops.
 *  - elden_bt_system_sleep(entering): parks IBS (0xFE) + worker + UART14 SE6 clock on
 *    entering=1 (returns -EBUSY mid-FW-download or while ACL/SCO is active); ungates SE6
 *    clock strictly before re-enabling RX/TX and resuming worker on entering=0. */
int      elden_bt_is_ready(void);
int      elden_bt_acl_active(void);
int      elden_bt_system_sleep(int entering);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_BT_HOST_24B156_H */

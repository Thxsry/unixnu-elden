/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (SM8750P) WCN7861 Bluetooth Phase 1 bring-up probe (ELDEN-BT).
 * 100% inert unless /chosen elden-bt >= 1 OR boot-arg elden-bt >= 1:
 *   elden-bt=0: inert (default).
 *   elden-bt=1: read-only UFS LUN 4 verification of all 5 stock blobs ONLY.
 *   elden-bt=2: full Phase 1 bring-up (WCN shared power + UART14 @ 8 Mbps +
 *               peripheral/TME-L/BT patch/NVM download + HCI_Reset +
 *               Read_Local_Version + Read_BD_ADDR), then clean teardown.
 *   elden-bt=3: same as 2, but parks controller ready instead of tearing down. */
#ifndef ELDEN_BT_PHASE1_PROBE_H
#define ELDEN_BT_PHASE1_PROBE_H

#ifdef __cplusplus
extern "C" {
#endif

void elden_bt_probe(void);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_BT_PHASE1_PROBE_H */

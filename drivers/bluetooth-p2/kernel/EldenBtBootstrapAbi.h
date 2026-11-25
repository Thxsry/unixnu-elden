/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared kernel/userland ABI for sysctl kern.elden_bt_bootstrap (iPadOS 27.2.1 / 24B156). */
#ifndef ELDEN_BT_BOOTSTRAP_ABI_H
#define ELDEN_BT_BOOTSTRAP_ABI_H

#include <stdint.h>

#define ELDEN_BT_BOOT_ABI_VERSION 1u
#define ELDEN_BT_QCA_MANUFACTURER 0x001du

enum EldenBtBootState {
    EldenBtBootOff      = 0,
    EldenBtBootStarting = 1,
    EldenBtBootReady    = 2,
    EldenBtBootFailed   = 3,
};

typedef struct {
    uint32_t version;       /* ELDEN_BT_BOOT_ABI_VERSION (1) */
    uint32_t state;         /* EldenBtBootState: 0=Off, 1=Starting, 2=Ready, 3=Failed */
    uint16_t manufacturer;  /* 0x001d (Qualcomm) when Ready */
    uint16_t patch_version; /* Verified WCN7861 EDL patch version (e.g. 0x80ab) */
    int32_t  error;         /* 0 unless Failed (negative errno / guard code) */
    uint64_t epoch;         /* Shared WCN radio power epoch */
    uint8_t  bdaddr[6];     /* MSB-first (display / DT order) from verified Read_BD_ADDR */
    uint16_t reserved;      /* 0 */
} EldenBtBootStatus;

#ifdef __cplusplus
static_assert(sizeof(EldenBtBootStatus) == 32, "EldenBtBootStatus ABI must be 32 bytes");
#else
_Static_assert(sizeof(EldenBtBootStatus) == 32, "EldenBtBootStatus ABI must be 32 bytes");
#endif

#endif /* ELDEN_BT_BOOTSTRAP_ABI_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Owned IOBlockStorageDevice subclass interface for TB322FC microSD (sdhc_2) on iPadOS 27.2.1 (24B156).
 *
 * Publishes "Protocol Characteristics" = { "Physical Interconnect" = "PCI-Express",
 * "Physical Interconnect Location" = "External" }, "Device Characteristics" = { "Medium Type" = "Solid State" },
 * "Removable" = true, "Ejectable" = true so diskarbitrationd / userfsd / Files.app auto-mount FAT32/exFAT.
 *
 * Metaclass registration is deferred (__GLOBAL__sub_I_EldenSdBlockDevice.cpp removed from __mod_init_func
 * into EldenSdBlockDevice.late.o) and invoked only when /chosen elden-sd >= 2 after IOStorageFamily loads. */
#ifndef ELDEN_SD_BLOCK_DEVICE_H
#define ELDEN_SD_BLOCK_DEVICE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
class IOService;
extern "C" {
#else
struct IOService;
typedef struct IOService IOService;
#endif

typedef struct EldenSdBlockOps {
    void *ctx;
    int  (*read_blocks)(void *ctx, uint64_t lba, uint32_t count, void *buf);
    int  (*write_blocks)(void *ctx, uint64_t lba, uint32_t count, const void *buf);
    int  (*sync_cache)(void *ctx);
    int  (*eject_media)(void *ctx);
} EldenSdBlockOps;

/* Verify IOBlockStorageDevice (UniXNUBlockStorageDevice) is loaded & register EldenSdBlockDevice metaclass. */
int        elden_sd_block_device_register(void);

/* Allocate & initialize an EldenSdBlockDevice bound to `ops` (caller attaches & starts on provider). */
IOService *elden_sd_block_device_create(const EldenSdBlockOps *ops, bool read_only);

/* Update media state (online/offline, sector count, read-only flag, CID product name) and fire
 * kIOMessageMediaStateHasChanged to IOBlockStorageDriver for dynamic IOMedia creation/teardown. */
void       elden_sd_block_device_set_media(IOService *svc, bool online, uint64_t sectors,
                                           bool read_only, const char *product);

/* Query read/write/error I/O counters for diagnostics. */
void       elden_sd_block_device_counters(IOService *svc, uint64_t out[3]);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_SD_BLOCK_DEVICE_H */

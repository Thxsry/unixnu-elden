/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read-only UFS LUN 4 firmware loader & SHA-256 verifier for WCN7861 Bluetooth
 * on Lenovo Legion Y700 Gen 4 (elden / TB322FC / SM8750P).
 *
 * Mounts `bluetooth_a` (fallback `bluetooth_b`, FAT12/FAT16/FAT32, 512B or 4096B
 * sectors) and `modem_a` (fallback `modem_b`) strictly read-only via injected
 * UFS callbacks, verifies exact byte length and SHA-256 of all 5 stock WCN7861
 * Bluetooth blobs before returning any buffer, and performs zero UFS writes. */
#ifndef ELDEN_BT_UFS_FIRMWARE_H
#define ELDEN_BT_UFS_FIRMWARE_H

#include "FatVolume.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_BT_UFS_BLOCK_BYTES 4096u
#define ELDEN_BT_UFS_RUN_BLOCKS  256u
#define ELDEN_BT_UFS_LUN         4u
#define ELDEN_BT_FW_MAX_BYTES    (1024u * 1024u)

enum {
    EldenBtFwOk           =  0,
    EldenBtFwArgument     = -22, /* EINVAL */
    EldenBtFwNotReady     = -6,  /* ENXIO  */
    EldenBtFwIdentity     = -19, /* ENODEV */
    EldenBtFwGeometry     = -79, /* EFTYPE */
    EldenBtFwReadError    = -5,  /* EIO    */
    EldenBtFwAbsent       = -2,  /* ENOENT */
    EldenBtFwSizeMismatch = -27, /* EFBIG  */
    EldenBtFwHashMismatch = -84, /* EILSEQ / integrity failure */
    EldenBtFwNoMem        = -12, /* ENOMEM */
    EldenBtFwPoisoned     = -71, /* EPROTO */
};

typedef enum {
    EldenBtPartBluetooth = 0,
    EldenBtPartModem     = 1,
    EldenBtPartCount     = 2
} EldenBtPartId;

typedef enum {
    EldenBtBlobPeriFw = 0, /* bluetooth_a: image/brhperifw20.tlv  (19,884 B) */
    EldenBtBlobPeriNv = 1, /* bluetooth_a: image/brhperinv20.bin  (741 B)    */
    EldenBtBlobTmel   = 2, /* modem_a:     image/tmel_peach_20.elf (56,752 B)*/
    EldenBtBlobBtFw   = 3, /* bluetooth_a: image/brhbtfw20.tlv    (219,296 B)*/
    EldenBtBlobBtNv   = 4, /* bluetooth_a: image/brhbtnv20.bin    (13,319 B) */
    EldenBtBlobCount  = 5
} EldenBtBlobId;

typedef struct {
    void *context;
    /* Mirrors native_ufs_part_find: returns non-zero on success, 0 if not found. */
    int (*find)(void *ctx, const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
    /* Mirrors native_ufs_part_read: reads `blocks` 4 KiB blocks; returns non-zero on success, 0 on failure. */
    int (*read)(void *ctx, uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
    /* Heap allocator for returned verified firmware blobs. */
    void *(*alloc)(void *ctx, size_t bytes);
    void (*free)(void *ctx, void *ptr, size_t bytes);
} EldenBtUfsIo;

typedef struct {
    EldenBtPartId part;
    const char   *fat_path;
    const char   *name;
    size_t        expected_size;
    uint8_t       sha256[32];
} EldenBtBlobSpec;

typedef struct {
    char     part_name[16];
    uint32_t lun;
    uint64_t first_lba;
    uint64_t blocks;
    uint32_t sector_bytes;
    uint32_t cluster_bytes;
    uint32_t clusters;
    uint8_t  fat_bits; /* 12, 16, or 32 */
} EldenBtPartInfo;

typedef struct {
    struct EldenBtUfsLoader *owner;
    FatVolume fat;
    uint32_t  lun;
    uint64_t  first_lba;
    uint64_t  blocks;
    uint64_t  cached_lba;
    uint32_t  reads;
    uint8_t   block[ELDEN_BT_UFS_BLOCK_BYTES];
    char      part_name[16];
    uint8_t   mounted;
    uint8_t   poisoned;
    int       last_error;
} EldenBtUfsPartition;

typedef struct EldenBtUfsLoader {
    EldenBtUfsIo        io;
    EldenBtUfsPartition parts[EldenBtPartCount];
    char                active_slot; /* 0 = auto (native_ufs_active_slot_suffix in kernel, 'a' on host); 'a' or 'b' */
    uint8_t             strict_hash; /* 0 = OTA-compatible warn-only on non-reference size/SHA-256; 1 = strict refuse */
} EldenBtUfsLoader;

typedef struct {
    EldenBtPartInfo parts[EldenBtPartCount];
    uint8_t         part_ok[EldenBtPartCount];
    int             blob_rc[EldenBtBlobCount];
    size_t          blob_size[EldenBtBlobCount];
    unsigned        verified_count;
} EldenBtVerifyReport;

/* Pure SHA-256 helper: reuses XNU <libkern/crypto/sha2.h> in kernel builds,
 * compact pure-C FIPS 180-4 implementation in host builds. */
void elden_bt_sha256(const uint8_t *data, size_t len, uint8_t out_digest[32]);

/* Returns immutable specification for blob `id` (NULL if out of range). */
const EldenBtBlobSpec *elden_bt_blob_spec(EldenBtBlobId id);

/* Resolves whitelisted blob name ("brhperifw20.tlv", "image/brhperifw20.tlv",
 * "qca/brhperifw20.tlv", "qca/lenovo/tb322fc/brhbtnv20.bin", etc.) to blob id.
 * Returns 0 on match, EldenBtFwAbsent otherwise. */
int elden_bt_blob_resolve(const char *name, EldenBtBlobId *out_id);

/* Initializes a caller-allocated (heap!) loader instance. */
void elden_bt_ufs_init(EldenBtUfsLoader *loader, const EldenBtUfsIo *io);

/* Configures A/B slot preference ('a' or 'b'; 0 = auto). */
void elden_bt_ufs_set_active_slot(EldenBtUfsLoader *loader, char slot);

/* Configures stock-073 SHA-256/size strictness (0 = warn & proceed for OTA FW; 1 = hard refuse). */
void elden_bt_ufs_set_strict_hash(EldenBtUfsLoader *loader, uint8_t strict);

/* Mounts one LUN 4 partition read-only (`EldenBtPartBluetooth` or `EldenBtPartModem`). */
int elden_bt_ufs_mount(EldenBtUfsLoader *loader, EldenBtPartId part_id, EldenBtPartInfo *info);

/* Reads, size-checks, and SHA-256-verifies one firmware blob.
 * On error, frees any temporary allocation and leaves *buf=NULL, *len=0. */
int elden_bt_ufs_read_spec(EldenBtUfsLoader *loader, const EldenBtBlobSpec *spec, uint8_t **buf, size_t *len);
int elden_bt_ufs_read_id(EldenBtUfsLoader *loader, EldenBtBlobId id, uint8_t **buf, size_t *len);
int elden_bt_ufs_read(EldenBtUfsLoader *loader, const char *name, uint8_t **buf, size_t *len);
void elden_bt_ufs_release(EldenBtUfsLoader *loader, uint8_t *buf, size_t len);

/* Read-only verification pass across all 5 blobs (mode 1): mounts both partitions,
 * reads + SHA-256-verifies all 5 blobs, frees every buffer before returning. */
int elden_bt_ufs_verify_all(EldenBtUfsLoader *loader, EldenBtVerifyReport *report);

/* Active-loader convenience bindings matching Wcn7861Startup / FirmwareFiles needs. */
void elden_bt_fw_bind(EldenBtUfsLoader *loader);
int  elden_bt_fw_read(const char *name, uint8_t **buf, size_t *len);
void elden_bt_fw_release(uint8_t *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_BT_UFS_FIRMWARE_H */

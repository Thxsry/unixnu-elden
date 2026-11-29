/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read-only UFS LUN 4 `modem_a` FAT split-MDT firmware loader for Elden TB322FC ADSP.
 * Adapted from UniXNU_elden drivers/EldenPmicGlink/AdspFirmware.c (modem: only, no VFS). */
#include <IOKit/IOLib.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>

extern "C" {
#include "FatVolume.h"
#include "QcomMdt.h"

int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);

extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
extern int native_ufs_part_find_ab(const char *baseName, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
extern char native_ufs_active_slot_suffix(void) __attribute__((weak_import));
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) __attribute__((weak_import));
}

namespace {

struct ModemPartition {
    uint32_t lun;
    uint64_t first, blocks;
    uint64_t cached;
    uint8_t block[4096];
};

ModemPartition *gPart = nullptr;
FatVolume *gVolume = nullptr;

int partitionRead(void *context, uint64_t offset, void *to, size_t length)
{
    auto *p = static_cast<ModemPartition *>(context);
    if (!p || !to || offset > p->blocks * 4096ull || length > p->blocks * 4096ull - offset) return EINVAL;
    auto *out = static_cast<uint8_t *>(to);
    while (length) {
        const uint64_t lba = offset / 4096ull;
        const size_t within = (size_t)(offset % 4096ull);
        if (!within && length >= 4096u) {
            const uint32_t n = (length / 4096u) > 256u ? 256u : (uint32_t)(length / 4096u);
            if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return EIO;
            out += (size_t)n * 4096u;
            offset += (uint64_t)n * 4096ull;
            length -= (size_t)n * 4096u;
            continue;
        }
        if (p->cached != lba) {
            p->cached = UINT64_MAX;
            if (!native_ufs_part_read(p->lun, p->first + lba, 1u, p->block)) return EIO;
            p->cached = lba;
        }
        const size_t take = (4096u - within) < length ? (4096u - within) : length;
        memcpy(out, p->block + within, take);
        out += take;
        offset += take;
        length -= take;
    }
    return 0;
}

int mountPartition()
{
    if (gVolume) return 0;
    if ((!native_ufs_part_find_ab && !native_ufs_part_find) || !native_ufs_part_read) return ENXIO;
    auto *p = static_cast<ModemPartition *>(IOMallocData(sizeof(ModemPartition)));
    auto *v = static_cast<FatVolume *>(IOMallocData(sizeof(FatVolume)));
    if (!p || !v) {
        if (p) IOFreeData(p, sizeof(ModemPartition));
        if (v) IOFreeData(v, sizeof(FatVolume));
        return ENOMEM;
    }
    bzero(p, sizeof(*p));
    bzero(v, sizeof(*v));
    uint64_t blocks = 0;
    int rc = ENOENT;
    int found = 0;
    if (native_ufs_part_find_ab) {
        found = native_ufs_part_find_ab("modem", &p->lun, &p->first, &blocks);
    } else {
        const char slot = native_ufs_active_slot_suffix ? native_ufs_active_slot_suffix() : 'a';
        const char *firstName  = (slot == 'b') ? "modem_b" : "modem_a";
        const char *secondName = (slot == 'b') ? "modem_a" : "modem_b";
        found = native_ufs_part_find(firstName, &p->lun, &p->first, &blocks) ||
                native_ufs_part_find(secondName, &p->lun, &p->first, &blocks);
    }
    if (!found) {
        rc = ENXIO;
    } else if (!blocks || blocks > UINT64_MAX / 4096ull || p->lun != 4u) {
        rc = EFTYPE;
    } else {
        p->blocks = blocks;
        p->cached = UINT64_MAX;
        rc = fat_mount(v, blocks * 4096ull, partitionRead, p) ? EFTYPE : 0;
    }
    if (rc) {
        IOFreeData(p, sizeof(ModemPartition));
        IOFreeData(v, sizeof(FatVolume));
        return rc;
    }
    gPart = p;
    gVolume = v;
    return 0;
}

struct ModemImage {
    QcomMdtSplit split;
    FatFile piece[QCOM_MDT_MAX_SEGMENTS];
};

int pieceRead(void *context, unsigned piece, uint64_t offset, void *to, size_t length)
{
    auto *m = static_cast<ModemImage *>(context);
    return fat_read(gVolume, &m->piece[piece], offset, to, length);
}

int openModem(const char *name, ModemImage **image, uint64_t *size)
{
    char path[48];
    int rc = mountPartition();
    if (rc) return rc;
    if (strcmp(name, "adsp") != 0 && strcmp(name, "adsp_dtb") != 0) return EINVAL;
    auto *m = static_cast<ModemImage *>(IOMallocData(sizeof(ModemImage)));
    if (!m) return ENOMEM;
    bzero(m, sizeof(*m));
    snprintf(path, sizeof(path), "image/%s.b00", name);
    FatFile headers;
    rc = fat_open(gVolume, path, &headers);
    if (rc == FatNotFound) rc = ENOENT;
    else if (rc) rc = EIO;
    else if (headers.size < 52u || headers.size > 64u * 1024u) rc = EFTYPE;
    uint8_t *bytes = rc ? nullptr : static_cast<uint8_t *>(IOMallocData((vm_size_t)headers.size));
    if (!rc && !bytes) rc = ENOMEM;
    if (!rc && fat_read(gVolume, &headers, 0u, bytes, (size_t)headers.size)) rc = EIO;
    if (!rc && qcom_mdt_split(&m->split, bytes, (size_t)headers.size)) rc = EFTYPE;
    if (bytes) IOFreeData(bytes, (vm_size_t)headers.size);
    for (unsigned i = 0; !rc && i < m->split.count; ++i) {
        if (!m->split.piece[i].size) continue;
        snprintf(path, sizeof(path), "image/%s.b%02u", name, i);
        if (fat_open(gVolume, path, &m->piece[i])) rc = ENOENT;
        else if (m->piece[i].size < m->split.piece[i].size) rc = EFTYPE;
    }
    if (rc) {
        IOFreeData(m, sizeof(ModemImage));
        return rc;
    }
    *image = m;
    *size = m->split.size;
    return 0;
}

} // namespace

extern "C" int sheng_fw_open(const char *path, void **handle, uint64_t *size)
{
    if (!path || !handle || !size) return EINVAL;
    *handle = nullptr;
    *size = 0;
    if (strncmp(path, "modem:", 6) != 0) return ENOENT;
    ModemImage *m = nullptr;
    int rc = openModem(path + 6, &m, size);
    if (!rc) *handle = m;
    return rc;
}

extern "C" int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length)
{
    auto *m = static_cast<ModemImage *>(handle);
    if (!m || !to || offset > (uint64_t)INT64_MAX || length > (uint64_t)INT64_MAX - offset) return EINVAL;
    return qcom_mdt_split_read(&m->split, pieceRead, m, offset, to, length) ? EIO : 0;
}

extern "C" void sheng_fw_close(void *handle)
{
    auto *m = static_cast<ModemImage *>(handle);
    if (m) IOFreeData(m, sizeof(ModemImage));
}

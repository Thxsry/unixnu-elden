/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read-only UFS LUN 4 WCN7861 Bluetooth firmware loader & SHA-256 verifier. */
#include "EldenBtUfsFirmware.h"
#include <string.h>

#if defined(KERNEL)
#include <libkern/crypto/sha2.h>
extern char native_ufs_active_slot_suffix(void) __attribute__((weak_import));
#endif

/* Active loader pointer (8 bytes in __bss; loader struct itself is heap-allocated). */
static EldenBtUfsLoader *g_bt_fw_loader;

static const EldenBtBlobSpec k_blob_specs[EldenBtBlobCount] = {
    {
        EldenBtPartBluetooth,
        "image/brhperifw20.tlv",
        "brhperifw20.tlv",
        19884u,
        {
            0x9a, 0x8d, 0xe0, 0x9a, 0x12, 0x7a, 0x59, 0x43,
            0xf8, 0xc2, 0x3d, 0x4e, 0xe6, 0x00, 0x55, 0x31,
            0xb9, 0x00, 0xf0, 0x85, 0x74, 0x0a, 0x29, 0x2c,
            0x9a, 0xb5, 0xa2, 0x0e, 0x76, 0xdb, 0x6c, 0xb5
        }
    },
    {
        EldenBtPartBluetooth,
        "image/brhperinv20.bin",
        "brhperinv20.bin",
        741u,
        {
            0x3c, 0x73, 0x21, 0x53, 0x52, 0xba, 0x64, 0x22,
            0xa9, 0xf2, 0x63, 0x91, 0x24, 0xd2, 0x7f, 0x64,
            0xec, 0x83, 0xa4, 0xd2, 0xaa, 0x91, 0xb3, 0x88,
            0x43, 0x9c, 0xa8, 0x8e, 0xa3, 0x10, 0x98, 0xd0
        }
    },
    {
        EldenBtPartModem,
        "image/tmel_peach_20.elf",
        "tmel_peach_20.elf",
        56752u,
        {
            0xa1, 0x75, 0xc8, 0xd9, 0xd0, 0xe6, 0xb3, 0x8b,
            0x5a, 0xe2, 0x3f, 0xf0, 0x17, 0x5d, 0xa7, 0x95,
            0xb1, 0x4b, 0x82, 0x68, 0x91, 0x94, 0x63, 0xd2,
            0xb6, 0xe1, 0xcb, 0x2b, 0xfe, 0xeb, 0xc9, 0xf8
        }
    },
    {
        EldenBtPartBluetooth,
        "image/brhbtfw20.tlv",
        "brhbtfw20.tlv",
        219296u,
        {
            0x83, 0x7a, 0xea, 0x39, 0xd3, 0x3e, 0x95, 0xa4,
            0xba, 0x27, 0x2e, 0xf2, 0xa2, 0x30, 0x6e, 0x5e,
            0xcf, 0x98, 0x48, 0x85, 0x33, 0x32, 0xd2, 0xf7,
            0xb8, 0x00, 0x29, 0x01, 0xd6, 0xaf, 0x77, 0x1d
        }
    },
    {
        EldenBtPartBluetooth,
        "image/brhbtnv20.bin",
        "brhbtnv20.bin",
        13319u,
        {
            0xf9, 0x13, 0x54, 0xb0, 0x87, 0x2f, 0x1f, 0x76,
            0x80, 0x14, 0x2d, 0xf6, 0x85, 0x2b, 0x2c, 0x8e,
            0x67, 0xe3, 0x15, 0x1e, 0xe2, 0xad, 0x40, 0x6b,
            0x3d, 0x18, 0x3a, 0x2f, 0xb5, 0x39, 0x70, 0x2e
        }
    }
};

#if defined(KERNEL)

void elden_bt_sha256(const uint8_t *data, size_t len, uint8_t out_digest[32])
{
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    if (data && len) SHA256_Update(&ctx, data, len);
    SHA256_Final(out_digest, &ctx);
}

#else

/* Compact FIPS 180-4 SHA-256 for host tests (kernel uses XNU libkern sha2). */
static uint32_t rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void sha256_compress(uint32_t state[8], const uint8_t block[64])
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    for (unsigned i = 0; i < 16u; ++i) w[i] = be32(block + 4u * i);
    for (unsigned i = 16u; i < 64u; ++i) {
        const uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        const uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (unsigned i = 0; i < 64u; ++i) {
        const uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + S1 + ch + k[i] + w[i];
        const uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

void elden_bt_sha256(const uint8_t *data, size_t len, uint8_t out_digest[32])
{
    uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    uint8_t tail[64];
    size_t off = 0;
    while (data && len - off >= 64u) {
        sha256_compress(state, data + off);
        off += 64u;
    }
    const size_t rem = data ? (len - off) : 0u;
    memset(tail, 0, sizeof(tail));
    if (rem) memcpy(tail, data + off, rem);
    tail[rem] = 0x80u;
    if (rem >= 56u) {
        sha256_compress(state, tail);
        memset(tail, 0, sizeof(tail));
    }
    const uint64_t bits = (uint64_t)len * 8ull;
    put_be32(tail + 56u, (uint32_t)(bits >> 32));
    put_be32(tail + 60u, (uint32_t)bits);
    sha256_compress(state, tail);
    for (unsigned i = 0; i < 8u; ++i) put_be32(out_digest + 4u * i, state[i]);
}

#endif /* KERNEL */

const EldenBtBlobSpec *elden_bt_blob_spec(EldenBtBlobId id)
{
    if ((unsigned)id >= EldenBtBlobCount) return NULL;
    return &k_blob_specs[id];
}

int elden_bt_blob_resolve(const char *name, EldenBtBlobId *out_id)
{
    if (!name || !name[0] || !out_id) return EldenBtFwArgument;
    static const struct {
        const char   *alias;
        EldenBtBlobId id;
    } k_aliases[] = {
        { "brhperifw20.tlv",                  EldenBtBlobPeriFw },
        { "image/brhperifw20.tlv",            EldenBtBlobPeriFw },
        { "qca/brhperifw20.tlv",              EldenBtBlobPeriFw },
        { "brhperinv20.bin",                  EldenBtBlobPeriNv },
        { "image/brhperinv20.bin",            EldenBtBlobPeriNv },
        { "qca/brhperinv20.bin",              EldenBtBlobPeriNv },
        { "tmel_peach_20.elf",                EldenBtBlobTmel   },
        { "image/tmel_peach_20.elf",          EldenBtBlobTmel   },
        { "qca/tmel_peach_20.elf",            EldenBtBlobTmel   },
        { "brhbtfw20.tlv",                    EldenBtBlobBtFw   },
        { "image/brhbtfw20.tlv",              EldenBtBlobBtFw   },
        { "qca/brhbtfw20.tlv",                EldenBtBlobBtFw   },
        { "brhbtnv20.bin",                    EldenBtBlobBtNv   },
        { "image/brhbtnv20.bin",              EldenBtBlobBtNv   },
        { "qca/brhbtnv20.bin",                EldenBtBlobBtNv   },
        { "qca/lenovo/tb322fc/brhbtnv20.bin", EldenBtBlobBtNv   },
    };
    for (unsigned i = 0; i < sizeof(k_aliases) / sizeof(k_aliases[0]); ++i) {
        if (strcmp(name, k_aliases[i].alias) == 0) {
            *out_id = k_aliases[i].id;
            return EldenBtFwOk;
        }
    }
    return EldenBtFwAbsent;
}

static int poison_part(EldenBtUfsPartition *p, int rc)
{
    p->poisoned = 1u;
    p->cached_lba = UINT64_MAX;
    p->fat.cached_sector = UINT64_MAX;
    p->last_error = rc;
    return rc;
}

static int part_read_cb(void *context, uint64_t offset, void *dst, size_t bytes)
{
    EldenBtUfsPartition *p = (EldenBtUfsPartition *)context;
    if (!p || !p->owner || !p->owner->io.read || (!dst && bytes) ||
        !p->blocks || p->blocks > UINT64_MAX / ELDEN_BT_UFS_BLOCK_BYTES) {
        return EldenBtFwArgument;
    }
    if (p->poisoned) return EldenBtFwPoisoned;
    const uint64_t limit = p->blocks * ELDEN_BT_UFS_BLOCK_BYTES;
    if (offset > limit || bytes > limit - offset) return EldenBtFwArgument;

    uint8_t *out = (uint8_t *)dst;
    const EldenBtUfsIo *io = &p->owner->io;
    while (bytes) {
        const uint64_t lba = offset / ELDEN_BT_UFS_BLOCK_BYTES;
        const size_t within = (size_t)(offset % ELDEN_BT_UFS_BLOCK_BYTES);
        if (!within && bytes >= ELDEN_BT_UFS_BLOCK_BYTES) {
            uint32_t count = (uint32_t)(bytes / ELDEN_BT_UFS_BLOCK_BYTES);
            if (count > ELDEN_BT_UFS_RUN_BLOCKS) count = ELDEN_BT_UFS_RUN_BLOCKS;
            if (!io->read(io->context, p->lun, p->first_lba + lba, count, out)) {
                return poison_part(p, EldenBtFwReadError);
            }
            ++p->reads;
            const size_t step = (size_t)count * ELDEN_BT_UFS_BLOCK_BYTES;
            out += step;
            offset += step;
            bytes -= step;
        } else {
            if (p->cached_lba != lba) {
                p->cached_lba = UINT64_MAX;
                if (!io->read(io->context, p->lun, p->first_lba + lba, 1u, p->block)) {
                    return poison_part(p, EldenBtFwReadError);
                }
                ++p->reads;
                p->cached_lba = lba;
            }
            size_t take = ELDEN_BT_UFS_BLOCK_BYTES - within;
            if (take > bytes) take = bytes;
            memcpy(out, p->block + within, take);
            out += take;
            offset += take;
            bytes -= take;
        }
    }
    return 0;
}

static void fill_part_info(const EldenBtUfsPartition *p, EldenBtPartInfo *info)
{
    if (!info) return;
    memset(info, 0, sizeof(*info));
    memcpy(info->part_name, p->part_name, sizeof(info->part_name));
    info->lun = p->lun;
    info->first_lba = p->first_lba;
    info->blocks = p->blocks;
    info->sector_bytes = p->fat.sector_bytes;
    info->cluster_bytes = p->fat.cluster_bytes;
    info->clusters = p->fat.clusters;
    info->fat_bits = p->fat.fat32 ? 32u : (p->fat.fat12 ? 12u : 16u);
}

void elden_bt_ufs_init(EldenBtUfsLoader *loader, const EldenBtUfsIo *io)
{
    if (!loader) return;
    memset(loader, 0, sizeof(*loader));
    if (io) loader->io = *io;
    for (unsigned i = 0; i < EldenBtPartCount; ++i) {
        loader->parts[i].owner = loader;
        loader->parts[i].cached_lba = UINT64_MAX;
    }
}

void elden_bt_ufs_set_active_slot(EldenBtUfsLoader *loader, char slot)
{
    if (loader) loader->active_slot = (slot == 'b' || slot == 'a') ? slot : 0;
}

void elden_bt_ufs_set_strict_hash(EldenBtUfsLoader *loader, uint8_t strict)
{
    if (loader) loader->strict_hash = strict ? 1u : 0u;
}

int elden_bt_ufs_mount(EldenBtUfsLoader *loader, EldenBtPartId part_id, EldenBtPartInfo *info)
{
    if (!loader || (unsigned)part_id >= EldenBtPartCount || !loader->io.find || !loader->io.read) {
        return EldenBtFwArgument;
    }
    EldenBtUfsPartition *p = &loader->parts[part_id];
    if (p->poisoned) return EldenBtFwPoisoned;
    if (p->mounted) {
        fill_part_info(p, info);
        return EldenBtFwOk;
    }

    static const char *const k_candidates_a[EldenBtPartCount][2] = {
        { "bluetooth_a", "bluetooth_b" },
        { "modem_a",     "modem_b"     },
    };
    static const char *const k_candidates_b[EldenBtPartCount][2] = {
        { "bluetooth_b", "bluetooth_a" },
        { "modem_b",     "modem_a"     },
    };
    char slot = loader->active_slot;
#if defined(KERNEL)
    if (!slot && native_ufs_active_slot_suffix) {
        slot = native_ufs_active_slot_suffix();
    }
#endif
    const char *const *cands = (slot == 'b') ? k_candidates_b[part_id] : k_candidates_a[part_id];
    uint32_t lun = 0;
    uint64_t first = 0, blocks = 0;
    const char *chosen = NULL;
    for (unsigned i = 0; i < 2u; ++i) {
        const char *cand = cands[i];
        if (loader->io.find(loader->io.context, cand, &lun, &first, &blocks)) {
            chosen = cand;
            break;
        }
    }
    if (!chosen) return EldenBtFwNotReady;
    if (lun != ELDEN_BT_UFS_LUN || !blocks ||
        blocks > UINT64_MAX / ELDEN_BT_UFS_BLOCK_BYTES ||
        first > UINT64_MAX - blocks) {
        return EldenBtFwIdentity;
    }

    p->lun = lun;
    p->first_lba = first;
    p->blocks = blocks;
    p->cached_lba = UINT64_MAX;
    const size_t nlen = strlen(chosen);
    memset(p->part_name, 0, sizeof(p->part_name));
    memcpy(p->part_name, chosen, nlen < sizeof(p->part_name) - 1u ? nlen : sizeof(p->part_name) - 1u);

    const int rc = fat_mount(&p->fat, blocks * ELDEN_BT_UFS_BLOCK_BYTES, part_read_cb, p);
    if (rc) {
#if defined(KERNEL)
        extern int printf(const char *, ...);
        const uint8_t *b = p->block;
        printf("ELDEN-BT: %s fat_mount rc=%d lun=%u lba=%llu blks=%llu bpb=%02x%02x%02x bps=%u spc=%u rsv=%u fats=%u root=%u tot16=%u tot32=%u fsz16=%u fsz32=%u sig=%02x%02x\n",
               p->part_name, rc, p->lun, (unsigned long long)p->first_lba, (unsigned long long)p->blocks,
               b[0], b[1], b[2],
               (unsigned)(b[11] | ((unsigned)b[12] << 8)), (unsigned)b[13],
               (unsigned)(b[14] | ((unsigned)b[15] << 8)), (unsigned)b[16],
               (unsigned)(b[17] | ((unsigned)b[18] << 8)),
               (unsigned)(b[19] | ((unsigned)b[20] << 8)),
               (unsigned)(b[32] | ((unsigned)b[33] << 8) | ((unsigned)b[34] << 16) | ((unsigned)b[35] << 24)),
               (unsigned)(b[22] | ((unsigned)b[23] << 8)),
               (unsigned)(b[36] | ((unsigned)b[37] << 8) | ((unsigned)b[38] << 16) | ((unsigned)b[39] << 24)),
               b[510], b[511]);
#endif
        return poison_part(p, p->poisoned ? EldenBtFwReadError : EldenBtFwGeometry);
    }
    if (p->fat.sector_bytes != 512u && p->fat.sector_bytes != 4096u) {
        return poison_part(p, EldenBtFwGeometry);
    }

    p->mounted = 1u;
    fill_part_info(p, info);
    return EldenBtFwOk;
}

int elden_bt_ufs_read_spec(EldenBtUfsLoader *loader, const EldenBtBlobSpec *spec, uint8_t **buf, size_t *len)
{
    if (buf) *buf = NULL;
    if (len) *len = 0;
    if (!loader || !spec || !spec->fat_path || !spec->expected_size ||
        (unsigned)spec->part >= EldenBtPartCount || !buf || !len ||
        !loader->io.alloc || !loader->io.free) {
        return EldenBtFwArgument;
    }

    int rc = elden_bt_ufs_mount(loader, spec->part, NULL);
    if (rc) return rc;

    EldenBtUfsPartition *p = &loader->parts[spec->part];
    FatFile f;
    rc = fat_open(&p->fat, spec->fat_path, &f);
    if (rc == FatNotFound) return EldenBtFwAbsent;
    if (rc) return poison_part(p, EldenBtFwReadError);
    if (f.directory || f.size == 0u || f.size > ELDEN_BT_FW_MAX_BYTES) return EldenBtFwSizeMismatch;
    if (loader->strict_hash && f.size != spec->expected_size) return EldenBtFwSizeMismatch;

    const size_t actual_size = (size_t)f.size;
    uint8_t *mem = (uint8_t *)loader->io.alloc(loader->io.context, actual_size);
    if (!mem) return EldenBtFwNoMem;

    for (size_t off = 0; off < actual_size;) {
        size_t chunk = actual_size - off;
        if (chunk > 65536u) chunk = 65536u;
        rc = fat_read(&p->fat, &f, off, mem + off, chunk);
        if (rc) {
            loader->io.free(loader->io.context, mem, actual_size);
            return poison_part(p, EldenBtFwReadError);
        }
        off += chunk;
    }

    uint8_t digest[32];
    elden_bt_sha256(mem, actual_size, digest);
    const int size_diff = (actual_size != spec->expected_size);
    const int hash_diff = (memcmp(digest, spec->sha256, sizeof(digest)) != 0);
    if (loader->strict_hash && hash_diff) {
        loader->io.free(loader->io.context, mem, actual_size);
        return EldenBtFwHashMismatch;
    }
    if (size_diff || hash_diff) {
#if defined(KERNEL)
        extern int printf(const char *, ...);
        printf("ELDEN-BT: non-reference %s size=%zu (ref=%zu) sha256=%02x%02x%02x%02x%02x%02x%02x%02x (proceeding with TLV/ELF verification)\n",
               spec->name ? spec->name : spec->fat_path, actual_size, spec->expected_size,
               digest[0], digest[1], digest[2], digest[3],
               digest[4], digest[5], digest[6], digest[7]);
#endif
    }

    *buf = mem;
    *len = actual_size;
    return EldenBtFwOk;
}

int elden_bt_ufs_read_id(EldenBtUfsLoader *loader, EldenBtBlobId id, uint8_t **buf, size_t *len)
{
    if (buf) *buf = NULL;
    if (len) *len = 0;
    const EldenBtBlobSpec *spec = elden_bt_blob_spec(id);
    if (!spec) return EldenBtFwAbsent;
    return elden_bt_ufs_read_spec(loader, spec, buf, len);
}

int elden_bt_ufs_read(EldenBtUfsLoader *loader, const char *name, uint8_t **buf, size_t *len)
{
    if (buf) *buf = NULL;
    if (len) *len = 0;
    EldenBtBlobId id = EldenBtBlobPeriFw;
    const int rc = elden_bt_blob_resolve(name, &id);
    if (rc) return rc;
    return elden_bt_ufs_read_id(loader, id, buf, len);
}

void elden_bt_ufs_release(EldenBtUfsLoader *loader, uint8_t *buf, size_t len)
{
    if (loader && loader->io.free && buf && len) {
        loader->io.free(loader->io.context, buf, len);
    }
}

int elden_bt_ufs_verify_all(EldenBtUfsLoader *loader, EldenBtVerifyReport *report)
{
    if (!loader || !report) return EldenBtFwArgument;
    memset(report, 0, sizeof(*report));

    int first_err = EldenBtFwOk;
    for (unsigned p = 0; p < EldenBtPartCount; ++p) {
        const int mrc = elden_bt_ufs_mount(loader, (EldenBtPartId)p, &report->parts[p]);
        report->part_ok[p] = (mrc == EldenBtFwOk) ? 1u : 0u;
        if (mrc && !first_err) first_err = mrc;
    }

    for (unsigned i = 0; i < EldenBtBlobCount; ++i) {
        uint8_t *buf = NULL;
        size_t len = 0;
        const int rc = elden_bt_ufs_read_id(loader, (EldenBtBlobId)i, &buf, &len);
        report->blob_rc[i] = rc;
        report->blob_size[i] = len;
        if (rc == EldenBtFwOk) {
            ++report->verified_count;
            elden_bt_ufs_release(loader, buf, len);
        } else if (!first_err) {
            first_err = rc;
        }
    }
    return report->verified_count == EldenBtBlobCount ? EldenBtFwOk : first_err;
}

void elden_bt_fw_bind(EldenBtUfsLoader *loader)
{
    __atomic_store_n(&g_bt_fw_loader, loader, __ATOMIC_RELEASE);
}

int elden_bt_fw_read(const char *name, uint8_t **buf, size_t *len)
{
    EldenBtUfsLoader *loader = __atomic_load_n(&g_bt_fw_loader, __ATOMIC_ACQUIRE);
    if (!loader) {
        if (buf) *buf = NULL;
        if (len) *len = 0;
        return EldenBtFwNotReady;
    }
    return elden_bt_ufs_read(loader, name, buf, len);
}

void elden_bt_fw_release(uint8_t *buf, size_t len)
{
    EldenBtUfsLoader *loader = __atomic_load_n(&g_bt_fw_loader, __ATOMIC_ACQUIRE);
    if (loader) elden_bt_ufs_release(loader, buf, len);
}

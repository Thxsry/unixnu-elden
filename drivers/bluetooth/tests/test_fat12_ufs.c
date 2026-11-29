/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Comprehensive host tests for:
 *   1. Patched FatVolume.{h,c} FAT12 (4 KiB sector + 512 B sector + sector-boundary
 *      straddling 12-bit entries + odd/even clusters), FAT16 (512 B & 4 KiB sectors),
 *      FAT32, LFNs, and malformed/cyclic/truncated error cases.
 *   2. Pure-C SHA-256 against NIST FIPS 180-4 test vectors.
 *   3. EldenBtUfsFirmware read-only LUN 4 partition mounting (bluetooth_a/b, modem_a/b),
 *      5-blob SHA-256 pass, tampered-byte rejection, size-mismatch rejection, and zero leaks. */
#include "FatVolume.h"
#include "EldenBtUfsFirmware.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_checks;
#define CHECK(expr) do { \
    ++g_checks; \
    if (!(expr)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint8_t short_checksum(const uint8_t sname[11])
{
    uint8_t s = 0;
    for (unsigned i = 0; i < 11; ++i) s = (uint8_t)(((s & 1u) << 7) + (s >> 1) + sname[i]);
    return s;
}

typedef struct {
    uint8_t *img;
    size_t   size;
    uint32_t bps;
    uint32_t spc;
    uint32_t reserved;
    uint32_t fats;
    uint32_t fat_sectors;
    uint32_t root_entries;
    uint32_t total_sectors;
    uint32_t fat_bits; /* 12, 16, or 32 */
    uint64_t fat_off;
    uint64_t root_off;
    uint64_t data_off;
    uint32_t cluster_bytes;
} SynthFat;

static void synth_set_fat(SynthFat *f, uint32_t cluster, uint32_t val)
{
    for (uint32_t copy = 0; copy < f->fats; ++copy) {
        const uint64_t base = f->fat_off + (uint64_t)copy * f->fat_sectors * f->bps;
        if (f->fat_bits == 12u) {
            const uint64_t at = base + (uint64_t)cluster + ((uint64_t)cluster >> 1);
            CHECK(at + 2 <= f->size);
            if (cluster & 1u) {
                f->img[at]     = (uint8_t)((f->img[at] & 0x0fu) | ((val & 0x0fu) << 4));
                f->img[at + 1] = (uint8_t)((val >> 4) & 0xffu);
            } else {
                f->img[at]     = (uint8_t)(val & 0xffu);
                f->img[at + 1] = (uint8_t)((f->img[at + 1] & 0xf0u) | ((val >> 8) & 0x0fu));
            }
        } else if (f->fat_bits == 16u) {
            const uint64_t at = base + (uint64_t)cluster * 2u;
            CHECK(at + 2 <= f->size);
            put16(f->img + at, (uint16_t)val);
        } else {
            const uint64_t at = base + (uint64_t)cluster * 4u;
            CHECK(at + 4 <= f->size);
            put32(f->img + at, val & 0x0fffffffu);
        }
    }
}

static uint32_t synth_eoc(const SynthFat *f)
{
    return f->fat_bits == 12u ? 0xfffu : (f->fat_bits == 16u ? 0xffffu : 0x0fffffffu);
}

static void synth_init(SynthFat *f, size_t total_bytes, uint32_t bps, uint32_t spc,
                       uint32_t fat_sectors, uint32_t root_entries, uint32_t fat_bits)
{
    memset(f, 0, sizeof(*f));
    f->size = total_bytes;
    f->img = calloc(1, total_bytes);
    CHECK(f->img != NULL);
    f->bps = bps;
    f->spc = spc;
    f->reserved = (fat_bits == 32u) ? 32u : 1u;
    f->fats = 2u;
    f->fat_sectors = fat_sectors;
    f->root_entries = (fat_bits == 32u) ? 0u : root_entries;
    f->total_sectors = (uint32_t)(total_bytes / bps);
    f->fat_bits = fat_bits;
    f->cluster_bytes = bps * spc;

    const uint32_t root_sectors = ((f->root_entries * 32u) + bps - 1u) / bps;
    f->fat_off  = (uint64_t)f->reserved * bps;
    f->root_off = (uint64_t)(f->reserved + f->fats * f->fat_sectors) * bps;
    f->data_off = (uint64_t)(f->reserved + f->fats * f->fat_sectors + root_sectors) * bps;

    uint8_t *b = f->img;
    b[0] = 0xeb; b[1] = 0x58; b[2] = 0x90;
    put16(b + 11, (uint16_t)bps);
    b[13] = (uint8_t)spc;
    put16(b + 14, (uint16_t)f->reserved);
    b[16] = (uint8_t)f->fats;
    put16(b + 17, (uint16_t)f->root_entries);
    if (f->total_sectors < 65536u) put16(b + 19, (uint16_t)f->total_sectors);
    else put32(b + 32, f->total_sectors);
    b[21] = 0xf8;
    if (fat_bits == 32u) {
        put32(b + 36, f->fat_sectors);
        put32(b + 44, 2u); /* root cluster = 2 */
    } else {
        put16(b + 22, (uint16_t)f->fat_sectors);
    }
    b[510] = 0x55;
    b[511] = 0xaa;

    synth_set_fat(f, 0, 0x0ffffff8u);
    synth_set_fat(f, 1, synth_eoc(f));
    if (fat_bits == 32u) {
        synth_set_fat(f, 2, synth_eoc(f));
    }
}

static uint8_t *synth_cluster_ptr(SynthFat *f, uint32_t cluster)
{
    CHECK(cluster >= 2u);
    const uint64_t off = f->data_off + (uint64_t)(cluster - 2u) * f->cluster_bytes;
    CHECK(off + f->cluster_bytes <= f->size);
    return f->img + off;
}

static size_t synth_write_dirent(uint8_t *dir, size_t cap, size_t off,
                                 const char *long_name, const uint8_t short11[11],
                                 uint8_t attr, uint32_t first_cluster, uint32_t file_size)
{
    if (long_name) {
        static const uint8_t slots[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
        const size_t n = strlen(long_name);
        const unsigned parts = (unsigned)((n + 12u) / 13u);
        const uint8_t sum = short_checksum(short11);
        for (unsigned p = parts; p >= 1u; --p) {
            CHECK(off + 32u <= cap);
            uint8_t *d = dir + off;
            memset(d, 0, 32u);
            d[0] = (uint8_t)(p | (p == parts ? 0x40u : 0u));
            d[11] = 0x0fu;
            d[13] = sum;
            for (unsigned k = 0; k < 13u; ++k) {
                const size_t idx = (size_t)(p - 1u) * 13u + k;
                uint16_t ch = idx < n ? (uint8_t)long_name[idx] : (idx == n ? 0x0000u : 0xffffu);
                put16(d + slots[k], ch);
            }
            off += 32u;
        }
    }
    CHECK(off + 32u <= cap);
    uint8_t *e = dir + off;
    memset(e, 0, 32u);
    memcpy(e, short11, 11u);
    e[11] = attr;
    put16(e + 20, (uint16_t)(first_cluster >> 16));
    put16(e + 26, (uint16_t)(first_cluster & 0xffffu));
    put32(e + 28, file_size);
    return off + 32u;
}

static void synth_write_chain(SynthFat *f, const uint32_t *chain, size_t count,
                              const uint8_t *data, size_t len)
{
    CHECK(count > 0);
    size_t pos = 0;
    for (size_t i = 0; i < count; ++i) {
        synth_set_fat(f, chain[i], i + 1u < count ? chain[i + 1u] : synth_eoc(f));
        uint8_t *dst = synth_cluster_ptr(f, chain[i]);
        if (pos < len) {
            size_t take = len - pos;
            if (take > f->cluster_bytes) take = f->cluster_bytes;
            memcpy(dst, data + pos, take);
            pos += take;
        }
    }
    CHECK(pos == len);
}

static int mem_fat_read(void *ctx, uint64_t offset, void *to, size_t length)
{
    const SynthFat *f = (const SynthFat *)ctx;
    if (offset > f->size || length > f->size - offset) return -1;
    memcpy(to, f->img + offset, length);
    return 0;
}

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    uint32_t x = seed;
    for (size_t i = 0; i < len; ++i) {
        x = x * 1664525u + 1013904223u;
        buf[i] = (uint8_t)(x >> 24);
    }
}

/* ---------------- Test 1: SHA-256 NIST Vectors ---------------- */
static void test_sha256_vectors(void)
{
    static const struct {
        const char *msg;
        uint8_t     exp[32];
    } k_vec[] = {
        { "", {
            0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
            0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
        }},
        { "abc", {
            0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
            0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
        }},
        { "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", {
            0x24,0x8d,0x6a,0x61,0xd2,0x06,0x38,0xb8,0xe5,0xc0,0x26,0x93,0x0c,0x3e,0x60,0x39,
            0xa3,0x3c,0xe4,0x59,0x64,0xff,0x21,0x67,0xf6,0xec,0xed,0xd4,0x19,0xdb,0x06,0xc1
        }},
        { "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu", {
            0xcf,0x5b,0x16,0xa7,0x78,0xaf,0x83,0x80,0x03,0x6c,0xe5,0x9e,0x7b,0x04,0x92,0x37,
            0x0b,0x24,0x9b,0x11,0xe8,0xf0,0x7a,0x51,0xaf,0xac,0x45,0x03,0x7a,0xfe,0xe9,0xd1
        }}
    };
    for (unsigned i = 0; i < sizeof(k_vec) / sizeof(k_vec[0]); ++i) {
        uint8_t got[32];
        elden_bt_sha256((const uint8_t *)k_vec[i].msg, strlen(k_vec[i].msg), got);
        CHECK(memcmp(got, k_vec[i].exp, 32) == 0);
    }
}

/* ---------------- Test 2: FAT12 (4 KiB sector + 512 B sector + straddling entries) ---------------- */
static void test_fat12_images(void)
{
    /* 2A: 8 MiB FAT12 with 4 KiB sectors (2048 sectors, spc=1 -> ~2039 clusters < 4085). */
    SynthFat f4k;
    synth_init(&f4k, 8u << 20, 4096u, 1u, 2u, 512u, 12u);
    uint8_t *root = f4k.img + f4k.root_off;
    size_t roff = 0;
    const uint8_t img_s[12] = "IMAGE      ";
    roff = synth_write_dirent(root, 512u * 32u, roff, NULL, img_s, 0x10u, 2u, 0u);
    synth_set_fat(&f4k, 2u, synth_eoc(&f4k));

    /* Put image/brhbtfw20.tlv (219,296 B = 54 clusters) on a deliberately fragmented odd/even chain! */
    const size_t btfw_len = 219296u;
    uint8_t *btfw = malloc(btfw_len);
    CHECK(btfw != NULL);
    fill_pattern(btfw, btfw_len, 0x12345678u);
    uint32_t chain54[54];
    for (unsigned i = 0; i < 54u; ++i) {
        /* Mix contiguous runs and jumps across odd/even cluster boundaries. */
        chain54[i] = (i < 20u) ? (10u + i) : (i < 40u ? (100u + (i - 20u) * 3u) : (1500u + (i - 40u)));
    }
    synth_write_chain(&f4k, chain54, 54u, btfw, btfw_len);

    uint8_t *imgdir = synth_cluster_ptr(&f4k, 2u);
    const uint8_t btfw_s[12] = "BRHBTF~1TLV";
    synth_write_dirent(imgdir, f4k.cluster_bytes, 0u, "brhbtfw20.tlv", btfw_s, 0x20u, chain54[0], (uint32_t)btfw_len);

    FatVolume v;
    CHECK(fat_mount(&v, f4k.size, mem_fat_read, &f4k) == FatOk);
    CHECK(v.fat12 == 1u && v.fat32 == 0u && v.sector_bytes == 4096u && v.clusters < 4085u);

    FatFile ff;
    CHECK(fat_open(&v, "image/brhbtfw20.tlv", &ff) == FatOk);
    CHECK(!ff.directory && ff.size == btfw_len);
    uint8_t *got = calloc(1, btfw_len);
    CHECK(got != NULL);
    CHECK(fat_read(&v, &ff, 0, got, btfw_len) == FatOk);
    CHECK(memcmp(got, btfw, btfw_len) == 0);
    /* Partial unaligned reads across cluster boundaries. */
    uint8_t slice[5000];
    CHECK(fat_read(&v, &ff, 4093u, slice, sizeof(slice)) == FatOk);
    CHECK(memcmp(slice, btfw + 4093u, sizeof(slice)) == 0);
    CHECK(fat_read(&v, &ff, btfw_len - 10u, slice, 11u) == FatRange);

    /* 2B: 12 MiB FAT12 with 4 KiB sectors (~3060 clusters): explicitly straddle 4 KiB FAT sector
     * boundary at cluster 2730 (offset 2730 + 1365 = 4095 -> byte 4095 of FAT sector 0 + byte 0 of FAT sector 1)! */
    SynthFat f4k_straddle;
    synth_init(&f4k_straddle, 12u << 20, 4096u, 1u, 2u, 512u, 12u);
    synth_write_dirent(f4k_straddle.img + f4k_straddle.root_off, 512u * 32u, 0u, NULL, img_s, 0x10u, 2u, 0u);
    synth_set_fat(&f4k_straddle, 2u, synth_eoc(&f4k_straddle));
    const uint32_t s_chain[6] = { 2728u, 2729u, 2730u, 2731u, 2732u, 2733u };
    const size_t s_len = 6u * 4096u - 17u;
    uint8_t *s_data = malloc(s_len), *s_got = calloc(1, s_len);
    CHECK(s_data && s_got);
    fill_pattern(s_data, s_len, 0xdeadbeefu);
    synth_write_chain(&f4k_straddle, s_chain, 6u, s_data, s_len);
    synth_write_dirent(synth_cluster_ptr(&f4k_straddle, 2u), 4096u, 0u, "brhperifw20.tlv",
                       (const uint8_t *)"BRHPER~1TLV", 0x20u, s_chain[0], (uint32_t)s_len);
    CHECK(fat_mount(&v, f4k_straddle.size, mem_fat_read, &f4k_straddle) == FatOk);
    CHECK(v.fat12 == 1u && v.sector_bytes == 4096u);
    CHECK(fat_open(&v, "IMAGE/BRHPERIFW20.TLV", &ff) == FatOk);
    CHECK(fat_read(&v, &ff, 0, s_got, s_len) == FatOk);
    CHECK(memcmp(s_got, s_data, s_len) == 0);
    free(s_data); free(s_got); free(f4k_straddle.img);

    /* 2C: 8 MiB FAT12 with 512 B sectors (spc=8 -> 4 KiB clusters, ~2040 clusters):
     * cluster 341 -> FAT offset 511 (straddles sector 0/1!),
     * cluster 682 -> FAT offset 1023 (straddles sector 1/2!),
     * cluster 1023 -> FAT offset 1534 (even/odd check), cluster 1024 -> 1536! */
    SynthFat f512_12;
    synth_init(&f512_12, 8u << 20, 512u, 8u, 7u, 512u, 12u);
    synth_write_dirent(f512_12.img + f512_12.root_off, 512u * 32u, 0u, NULL, img_s, 0x10u, 2u, 0u);
    synth_set_fat(&f512_12, 2u, synth_eoc(&f512_12));
    const uint32_t b512_chain[8] = { 340u, 341u, 342u, 681u, 682u, 683u, 1023u, 1024u };
    const size_t b512_len = 8u * 4096u - 333u;
    uint8_t *b512_data = malloc(b512_len), *b512_got = calloc(1, b512_len);
    CHECK(b512_data && b512_got);
    fill_pattern(b512_data, b512_len, 0xabcdef01u);
    synth_write_chain(&f512_12, b512_chain, 8u, b512_data, b512_len);
    synth_write_dirent(synth_cluster_ptr(&f512_12, 2u), 4096u, 0u, "brhbtnv20.bin",
                       (const uint8_t *)"BRHBTN~1BIN", 0x20u, b512_chain[0], (uint32_t)b512_len);
    CHECK(fat_mount(&v, f512_12.size, mem_fat_read, &f512_12) == FatOk);
    CHECK(v.fat12 == 1u && v.fat32 == 0u && v.sector_bytes == 512u);
    CHECK(fat_open(&v, "image/brhbtnv20.bin", &ff) == FatOk);
    CHECK(fat_read(&v, &ff, 0, b512_got, b512_len) == FatOk);
    CHECK(memcmp(b512_got, b512_data, b512_len) == 0);

    /* Cyclic chain in FAT12 must fail with FatDamaged once walked > v.clusters, never hang. */
    synth_set_fat(&f512_12, 1024u, 340u);
    v.cached_sector = UINT64_MAX;
    ff.size = (v.clusters + 2u) * 4096u;
    uint8_t tmp[64];
    CHECK(fat_read(&v, &ff, (uint64_t)(v.clusters + 1u) * 4096u, tmp, sizeof(tmp)) == FatDamaged);

    free(b512_data); free(b512_got); free(f512_12.img);
    free(btfw); free(got); free(f4k.img);
}

/* ---------------- Test 3: 8 MiB FAT16 (512 B sectors) + FAT32 regression ---------------- */
static void test_fat16_and_fat32(void)
{
    /* 8 MiB FAT16 with 512 B sectors, spc=1 -> ~16220 clusters (>= 4085, < 65525). */
    SynthFat f16;
    synth_init(&f16, 8u << 20, 512u, 1u, 64u, 512u, 16u);
    const uint8_t img_s[12] = "IMAGE      ";
    synth_write_dirent(f16.img + f16.root_off, 512u * 32u, 0u, NULL, img_s, 0x10u, 2u, 0u);
    synth_set_fat(&f16, 2u, synth_eoc(&f16));

    const size_t btfw_len = 219296u;
    const size_t nclus = (btfw_len + 511u) / 512u; /* 429 clusters */
    uint32_t *chain = malloc(nclus * sizeof(uint32_t));
    uint8_t *btfw = malloc(btfw_len), *got = calloc(1, btfw_len);
    CHECK(chain && btfw && got);
    fill_pattern(btfw, btfw_len, 0x55aa33ccu);
    for (size_t i = 0; i < nclus; ++i) chain[i] = (uint32_t)(100u + i);
    synth_write_chain(&f16, chain, nclus, btfw, btfw_len);
    synth_write_dirent(synth_cluster_ptr(&f16, 2u), 512u, 0u, "brhbtfw20.tlv",
                       (const uint8_t *)"BRHBTF~1TLV", 0x20u, chain[0], (uint32_t)btfw_len);

    FatVolume v;
    CHECK(fat_mount(&v, f16.size, mem_fat_read, &f16) == FatOk);
    CHECK(v.fat12 == 0u && v.fat32 == 0u && v.sector_bytes == 512u && v.clusters >= 4085u);
    FatFile ff;
    CHECK(fat_open(&v, "image/brhbtfw20.tlv", &ff) == FatOk);
    CHECK(fat_read(&v, &ff, 0, got, btfw_len) == FatOk);
    CHECK(memcmp(got, btfw, btfw_len) == 0);
    free(chain); free(btfw); free(got); free(f16.img);

    /* FAT32 regression: 40 MiB, 512 B sectors, spc=1 -> ~80000 clusters >= 65525. */
    SynthFat f32;
    synth_init(&f32, 40u << 20, 512u, 1u, 640u, 0u, 32u);
    const uint8_t data[123] = "fat32-regression-ok";
    uint32_t c3 = 3u;
    synth_write_chain(&f32, &c3, 1u, data, sizeof(data));
    synth_write_dirent(synth_cluster_ptr(&f32, 2u), 512u, 0u, NULL,
                       (const uint8_t *)"TEST    BIN", 0x20u, 3u, sizeof(data));
    CHECK(fat_mount(&v, f32.size, mem_fat_read, &f32) == FatOk);
    CHECK(v.fat32 == 1u && v.fat12 == 0u);
    CHECK(fat_open(&v, "test.bin", &ff) == FatOk);
    uint8_t out32[123] = {0};
    CHECK(fat_read(&v, &ff, 0, out32, sizeof(out32)) == FatOk);
    CHECK(memcmp(out32, data, sizeof(data)) == 0);
    free(f32.img);
}

/* ---------------- Test 4: EldenBtUfsFirmware 5-blob pass + tamper rejection ---------------- */
typedef struct {
    const char *bt_name;
    const char *modem_name;
    uint32_t    bt_lun;
    uint32_t    modem_lun;
    SynthFat   *bt_fat;
    SynthFat   *modem_fat;
    unsigned    allocs;
    unsigned    frees;
    size_t      live_bytes;
} MockUfs;

static int mock_ufs_find(void *ctx, const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
    MockUfs *u = (MockUfs *)ctx;
    if (u->bt_name && strcmp(name, u->bt_name) == 0) {
        *lun = u->bt_lun;
        *first = 1000u;
        *blocks = u->bt_fat->size / 4096u;
        return 1;
    }
    if (u->modem_name && strcmp(name, u->modem_name) == 0) {
        *lun = u->modem_lun;
        *first = 50000u;
        *blocks = u->modem_fat->size / 4096u;
        return 1;
    }
    return 0;
}

static int mock_ufs_read(void *ctx, uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
    MockUfs *u = (MockUfs *)ctx;
    if (lun == u->bt_lun && lba >= 1000u && lba + blocks <= 1000u + u->bt_fat->size / 4096u) {
        memcpy(dst, u->bt_fat->img + (lba - 1000u) * 4096u, (size_t)blocks * 4096u);
        return 1;
    }
    if (lun == u->modem_lun && lba >= 50000u && lba + blocks <= 50000u + u->modem_fat->size / 4096u) {
        memcpy(dst, u->modem_fat->img + (lba - 50000u) * 4096u, (size_t)blocks * 4096u);
        return 1;
    }
    return 0;
}

static void *mock_alloc(void *ctx, size_t bytes)
{
    MockUfs *u = (MockUfs *)ctx;
    void *p = malloc(bytes);
    if (p) { ++u->allocs; u->live_bytes += bytes; }
    return p;
}

static void mock_free(void *ctx, void *ptr, size_t bytes)
{
    MockUfs *u = (MockUfs *)ctx;
    if (ptr) { ++u->frees; u->live_bytes -= bytes; free(ptr); }
}

static void build_bt_and_modem_partitions(SynthFat *bt, SynthFat *modem,
                                          uint32_t bt_bps, uint32_t bt_spc, uint32_t bt_fatsz, uint32_t bt_bits,
                                          uint8_t *blobs[5], size_t sizes[5], uint32_t first_clus[5])
{
    synth_init(bt, 8u << 20, bt_bps, bt_spc, bt_fatsz, 512u, bt_bits);
    synth_init(modem, 20u << 20, 4096u, 1u, 6u, 512u, 16u);

    const uint8_t img_s[12] = "IMAGE      ";
    synth_write_dirent(bt->img + bt->root_off, 512u * 32u, 0u, NULL, img_s, 0x10u, 2u, 0u);
    synth_set_fat(bt, 2u, synth_eoc(bt));
    synth_write_dirent(modem->img + modem->root_off, 512u * 32u, 0u, NULL, img_s, 0x10u, 2u, 0u);
    synth_set_fat(modem, 2u, synth_eoc(modem));

    static const char *const names[5] = {
        "brhperifw20.tlv", "brhperinv20.bin", "tmel_peach_20.elf", "brhbtfw20.tlv", "brhbtnv20.bin"
    };
    static const uint8_t shorts[5][12] = {
        "BRHPER~1TLV", "BRHPER~1BIN", "TMEL_P~1ELF", "BRHBTF~1TLV", "BRHBTN~1BIN"
    };

    size_t bt_doff = 0, md_doff = 0;
    uint32_t bt_next = 10u, md_next = 10u;
    for (unsigned i = 0; i < 5u; ++i) {
        const EldenBtBlobSpec *prod = elden_bt_blob_spec((EldenBtBlobId)i);
        CHECK(prod != NULL);
        sizes[i] = prod->expected_size;
        blobs[i] = malloc(sizes[i]);
        CHECK(blobs[i] != NULL);
        fill_pattern(blobs[i], sizes[i], 0x9000u + i * 777u);

        SynthFat *target = (prod->part == EldenBtPartBluetooth) ? bt : modem;
        const size_t nc = (sizes[i] + target->cluster_bytes - 1u) / target->cluster_bytes;
        uint32_t *ch = malloc(nc * sizeof(uint32_t));
        CHECK(ch != NULL);
        uint32_t *cursor = (target == bt) ? &bt_next : &md_next;
        first_clus[i] = *cursor;
        for (size_t k = 0; k < nc; ++k) ch[k] = (*cursor)++;
        synth_write_chain(target, ch, nc, blobs[i], sizes[i]);
        free(ch);

        if (target == bt) {
            bt_doff = synth_write_dirent(synth_cluster_ptr(bt, 2u), bt->cluster_bytes, bt_doff,
                                         names[i], shorts[i], 0x20u, first_clus[i], (uint32_t)sizes[i]);
        } else {
            md_doff = synth_write_dirent(synth_cluster_ptr(modem, 2u), modem->cluster_bytes, md_doff,
                                         names[i], shorts[i], 0x20u, first_clus[i], (uint32_t)sizes[i]);
        }
    }
}

static void test_ufs_loader_round(uint32_t bt_bps, uint32_t bt_spc, uint32_t bt_fatsz, uint32_t bt_bits,
                                  const char *bt_part_name, const char *modem_part_name)
{
    SynthFat bt, modem;
    uint8_t *blobs[5] = {0};
    size_t sizes[5] = {0};
    uint32_t first_clus[5] = {0};
    build_bt_and_modem_partitions(&bt, &modem, bt_bps, bt_spc, bt_fatsz, bt_bits, blobs, sizes, first_clus);

    MockUfs u = { bt_part_name, modem_part_name, 4u, 4u, &bt, &modem, 0, 0, 0 };
    EldenBtUfsLoader *loader = calloc(1, sizeof(*loader));
    CHECK(loader != NULL);
    EldenBtUfsIo io = { &u, mock_ufs_find, mock_ufs_read, mock_alloc, mock_free };
    elden_bt_ufs_init(loader, &io);

    /* Mount both partitions and verify exact reported geometry + fallback names. */
    EldenBtPartInfo bti, mdi;
    CHECK(elden_bt_ufs_mount(loader, EldenBtPartBluetooth, &bti) == EldenBtFwOk);
    CHECK(strcmp(bti.part_name, bt_part_name) == 0 && bti.sector_bytes == bt_bps && bti.fat_bits == bt_bits);
    CHECK(elden_bt_ufs_mount(loader, EldenBtPartModem, &mdi) == EldenBtFwOk);
    CHECK(strcmp(mdi.part_name, modem_part_name) == 0 && mdi.sector_bytes == 4096u && mdi.fat_bits == 16u);

    /* 1. All 5 blobs PASS SHA-256 verification and match byte-for-byte. */
    EldenBtBlobSpec specs[5];
    for (unsigned i = 0; i < 5u; ++i) {
        specs[i] = *elden_bt_blob_spec((EldenBtBlobId)i);
        elden_bt_sha256(blobs[i], sizes[i], specs[i].sha256);
        uint8_t *out = NULL;
        size_t out_len = 0;
        CHECK(elden_bt_ufs_read_spec(loader, &specs[i], &out, &out_len) == EldenBtFwOk);
        CHECK(out != NULL && out_len == sizes[i] && memcmp(out, blobs[i], sizes[i]) == 0);
        elden_bt_ufs_release(loader, out, out_len);
    }
    CHECK(u.allocs == 5u && u.frees == 5u && u.live_bytes == 0u);

    /* 2. Default OTA-compatible mode (strict_hash=0) accepts non-reference SHA-256 and non-reference size (zero leaks!). */
    elden_bt_fw_bind(loader);
    uint8_t *ota_buf = NULL;
    size_t ota_len = 0;
    CHECK(elden_bt_fw_read("qca/brhperifw20.tlv", &ota_buf, &ota_len) == EldenBtFwOk);
    CHECK(ota_buf != NULL && ota_len == sizes[0] && memcmp(ota_buf, blobs[0], sizes[0]) == 0);
    elden_bt_fw_release(ota_buf, ota_len);
    EldenBtBlobSpec ota_diff_size = specs[0];
    ota_diff_size.expected_size -= 1u;
    CHECK(elden_bt_ufs_read_spec(loader, &ota_diff_size, &ota_buf, &ota_len) == EldenBtFwOk);
    CHECK(ota_buf != NULL && ota_len == sizes[0] && memcmp(ota_buf, blobs[0], sizes[0]) == 0);
    elden_bt_ufs_release(loader, ota_buf, ota_len);
    EldenBtVerifyReport ota_rep;
    CHECK(elden_bt_ufs_verify_all(loader, &ota_rep) == EldenBtFwOk);
    CHECK(ota_rep.verified_count == 5u && ota_rep.part_ok[0] == 1u && ota_rep.part_ok[1] == 1u && u.live_bytes == 0u);

    /* 3. Strict mode (strict_hash=1) rejects non-reference payload with EldenBtFwHashMismatch (zero leaks!). */
    elden_bt_ufs_set_strict_hash(loader, 1u);
    uint8_t *prod_buf = (uint8_t *)0x1;
    size_t prod_len = 999u;
    CHECK(elden_bt_fw_read("qca/brhperifw20.tlv", &prod_buf, &prod_len) == EldenBtFwHashMismatch);
    CHECK(prod_buf == NULL && prod_len == 0u && u.live_bytes == 0u);
    CHECK(elden_bt_fw_read("qca/lenovo/tb322fc/brhbtnv20.bin", &prod_buf, &prod_len) == EldenBtFwHashMismatch);
    CHECK(elden_bt_fw_read("../secret.bin", &prod_buf, &prod_len) == EldenBtFwAbsent);
    EldenBtVerifyReport rep;
    CHECK(elden_bt_ufs_verify_all(loader, &rep) == EldenBtFwHashMismatch);
    CHECK(rep.verified_count == 0u && rep.part_ok[0] == 1u && rep.part_ok[1] == 1u);
    for (unsigned i = 0; i < 5u; ++i) CHECK(rep.blob_rc[i] == EldenBtFwHashMismatch);
    elden_bt_fw_bind(NULL);

    /* 4. Strict mode: tamper 1 bit in EVERY blob -> MUST reject with EldenBtFwHashMismatch & free memory! */
    for (unsigned i = 0; i < 5u; ++i) {
        SynthFat *target = (specs[i].part == EldenBtPartBluetooth) ? &bt : &modem;
        uint8_t *p = synth_cluster_ptr(target, first_clus[i]);
        p[0] ^= 0x01u;
        /* Invalidate partition block cache so tampered byte is re-read from storage. */
        loader->parts[specs[i].part].cached_lba = UINT64_MAX;
        uint8_t *out = NULL;
        size_t out_len = 0;
        CHECK(elden_bt_ufs_read_spec(loader, &specs[i], &out, &out_len) == EldenBtFwHashMismatch);
        CHECK(out == NULL && out_len == 0u && u.live_bytes == 0u);
        p[0] ^= 0x01u; /* restore */
        loader->parts[specs[i].part].cached_lba = UINT64_MAX;
        CHECK(elden_bt_ufs_read_spec(loader, &specs[i], &out, &out_len) == EldenBtFwOk);
        elden_bt_ufs_release(loader, out, out_len);
    }

    /* 5. Strict mode: wrong expected size -> EldenBtFwSizeMismatch BEFORE allocating! */
    EldenBtBlobSpec bad_size = specs[0];
    bad_size.expected_size -= 1u;
    unsigned allocs_before = u.allocs;
    uint8_t *out = NULL; size_t out_len = 0;
    CHECK(elden_bt_ufs_read_spec(loader, &bad_size, &out, &out_len) == EldenBtFwSizeMismatch);
    CHECK(u.allocs == allocs_before && out == NULL && out_len == 0u);

    /* 6. Wrong LUN (!= 4) must fail with EldenBtFwIdentity. */
    u.bt_lun = 0u;
    elden_bt_ufs_init(loader, &io);
    CHECK(elden_bt_ufs_mount(loader, EldenBtPartBluetooth, NULL) == EldenBtFwIdentity);

    CHECK(u.allocs == u.frees && u.live_bytes == 0u);
    for (unsigned i = 0; i < 5u; ++i) free(blobs[i]);
    free(loader);
    free(bt.img);
    free(modem.img);
}

static void test_resolve_and_manifest(void)
{
    EldenBtBlobId id;
    CHECK(elden_bt_blob_resolve("brhperifw20.tlv", &id) == 0 && id == EldenBtBlobPeriFw);
    CHECK(elden_bt_blob_resolve("image/brhperifw20.tlv", &id) == 0 && id == EldenBtBlobPeriFw);
    CHECK(elden_bt_blob_resolve("qca/brhperifw20.tlv", &id) == 0 && id == EldenBtBlobPeriFw);
    CHECK(elden_bt_blob_resolve("qca/brhperinv20.bin", &id) == 0 && id == EldenBtBlobPeriNv);
    CHECK(elden_bt_blob_resolve("image/tmel_peach_20.elf", &id) == 0 && id == EldenBtBlobTmel);
    CHECK(elden_bt_blob_resolve("qca/brhbtfw20.tlv", &id) == 0 && id == EldenBtBlobBtFw);
    CHECK(elden_bt_blob_resolve("qca/lenovo/tb322fc/brhbtnv20.bin", &id) == 0 && id == EldenBtBlobBtNv);
    CHECK(elden_bt_blob_resolve("image/peach/amss20.bin", &id) == EldenBtFwAbsent);
    CHECK(elden_bt_blob_resolve(NULL, &id) == EldenBtFwArgument);
    CHECK(elden_bt_blob_resolve("", &id) == EldenBtFwArgument);

    /* Verify exact sizes of all 5 stock WCN7861 blobs. */
    static const size_t k_sizes[5] = { 19884u, 741u, 56752u, 219296u, 13319u };
    for (unsigned i = 0; i < 5u; ++i) {
        const EldenBtBlobSpec *s = elden_bt_blob_spec((EldenBtBlobId)i);
        CHECK(s != NULL && s->expected_size == k_sizes[i]);
    }
}

typedef struct {
    SynthFat *bt_a;
    SynthFat *bt_b;
    SynthFat *modem_a;
    SynthFat *modem_b;
    unsigned  allocs;
    unsigned  frees;
    size_t    live_bytes;
} MockDualSlotUfs;

static int mock_dual_find(void *ctx, const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
    MockDualSlotUfs *u = (MockDualSlotUfs *)ctx;
    if (u->bt_a && strcmp(name, "bluetooth_a") == 0)    { *lun = 4u; *first = 1000u;   *blocks = u->bt_a->size / 4096u;    return 1; }
    if (u->bt_b && strcmp(name, "bluetooth_b") == 0)    { *lun = 4u; *first = 20000u;  *blocks = u->bt_b->size / 4096u;    return 1; }
    if (u->modem_a && strcmp(name, "modem_a") == 0)     { *lun = 4u; *first = 50000u;  *blocks = u->modem_a->size / 4096u; return 1; }
    if (u->modem_b && strcmp(name, "modem_b") == 0)     { *lun = 4u; *first = 120000u; *blocks = u->modem_b->size / 4096u; return 1; }
    return 0;
}

static int mock_dual_read(void *ctx, uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
    MockDualSlotUfs *u = (MockDualSlotUfs *)ctx;
    if (lun != 4u) return 0;
    if (u->bt_a && lba >= 1000u && lba + blocks <= 1000u + u->bt_a->size / 4096u) {
        memcpy(dst, u->bt_a->img + (lba - 1000u) * 4096u, (size_t)blocks * 4096u); return 1;
    }
    if (u->bt_b && lba >= 20000u && lba + blocks <= 20000u + u->bt_b->size / 4096u) {
        memcpy(dst, u->bt_b->img + (lba - 20000u) * 4096u, (size_t)blocks * 4096u); return 1;
    }
    if (u->modem_a && lba >= 50000u && lba + blocks <= 50000u + u->modem_a->size / 4096u) {
        memcpy(dst, u->modem_a->img + (lba - 50000u) * 4096u, (size_t)blocks * 4096u); return 1;
    }
    if (u->modem_b && lba >= 120000u && lba + blocks <= 120000u + u->modem_b->size / 4096u) {
        memcpy(dst, u->modem_b->img + (lba - 120000u) * 4096u, (size_t)blocks * 4096u); return 1;
    }
    return 0;
}

static void *mock_dual_alloc(void *ctx, size_t bytes)
{
    MockDualSlotUfs *u = (MockDualSlotUfs *)ctx;
    void *p = malloc(bytes);
    if (p) { ++u->allocs; u->live_bytes += bytes; }
    return p;
}

static void mock_dual_free(void *ctx, void *ptr, size_t bytes)
{
    MockDualSlotUfs *u = (MockDualSlotUfs *)ctx;
    if (ptr) { ++u->frees; u->live_bytes -= bytes; free(ptr); }
}

static void test_ab_slot_and_ota_bounds(void)
{
    SynthFat bt_a, bt_b, modem_a, modem_b;
    uint8_t *ba[5] = {0}, *bb[5] = {0};
    size_t sa[5] = {0}, sb[5] = {0};
    uint32_t ca[5] = {0}, cb[5] = {0};
    build_bt_and_modem_partitions(&bt_a, &modem_a, 4096u, 1u, 2u, 12u, ba, sa, ca);
    build_bt_and_modem_partitions(&bt_b, &modem_b, 4096u, 1u, 2u, 12u, bb, sb, cb);

    /* Add an empty file and an oversized (> ELDEN_BT_FW_MAX_BYTES) file to bt_b to test OTA refusal bounds. */
    uint8_t *imgdir = synth_cluster_ptr(&bt_b, 2u);
    size_t empty_off = 4u * 32u * 3u; /* after existing 4 LFN+short entries */
    /* Find free directory slot cleanly */
    size_t pos = 0;
    while (pos + 64u <= bt_b.cluster_bytes && imgdir[pos] != 0u) pos += 32u;
    empty_off = synth_write_dirent(imgdir, bt_b.cluster_bytes, pos, "empty.tlv",
                                   (const uint8_t *)"EMPTY   TLV", 0x20u, 0u, 0u);
    synth_write_dirent(imgdir, bt_b.cluster_bytes, empty_off, "huge.tlv",
                       (const uint8_t *)"HUGE    TLV", 0x20u, 10u, ELDEN_BT_FW_MAX_BYTES + 1u);

    MockDualSlotUfs u = { &bt_a, &bt_b, &modem_a, &modem_b, 0, 0, 0 };
    EldenBtUfsIo io = { &u, mock_dual_find, mock_dual_read, mock_dual_alloc, mock_dual_free };
    EldenBtUfsLoader *loader = calloc(1, sizeof(*loader));
    CHECK(loader != NULL);

    /* 1. Active slot _b picks bluetooth_b + modem_b when both slots exist. */
    elden_bt_ufs_init(loader, &io);
    elden_bt_ufs_set_active_slot(loader, 'b');
    EldenBtPartInfo bti, mdi;
    CHECK(elden_bt_ufs_mount(loader, EldenBtPartBluetooth, &bti) == EldenBtFwOk);
    CHECK(strcmp(bti.part_name, "bluetooth_b") == 0 && bti.first_lba == 20000u);
    CHECK(elden_bt_ufs_mount(loader, EldenBtPartModem, &mdi) == EldenBtFwOk);
    CHECK(strcmp(mdi.part_name, "modem_b") == 0 && mdi.first_lba == 120000u);

    /* 2. Even in OTA mode (strict_hash=0), empty (0 B) and oversized (> 1 MiB) blobs fail BEFORE allocating! */
    EldenBtBlobSpec empty_spec = { EldenBtPartBluetooth, "image/empty.tlv", "empty.tlv", 100u, {0} };
    EldenBtBlobSpec huge_spec  = { EldenBtPartBluetooth, "image/huge.tlv",  "huge.tlv",  100u, {0} };
    unsigned allocs_before = u.allocs;
    uint8_t *out = NULL; size_t out_len = 0;
    CHECK(elden_bt_ufs_read_spec(loader, &empty_spec, &out, &out_len) == EldenBtFwSizeMismatch);
    CHECK(elden_bt_ufs_read_spec(loader, &huge_spec,  &out, &out_len) == EldenBtFwSizeMismatch);
    CHECK(u.allocs == allocs_before && out == NULL && out_len == 0u);

    /* 3. Active slot _a picks bluetooth_a + modem_a when both slots exist. */
    elden_bt_ufs_init(loader, &io);
    elden_bt_ufs_set_active_slot(loader, 'a');
    CHECK(elden_bt_ufs_mount(loader, EldenBtPartBluetooth, &bti) == EldenBtFwOk);
    CHECK(strcmp(bti.part_name, "bluetooth_a") == 0 && bti.first_lba == 1000u);
    CHECK(elden_bt_ufs_mount(loader, EldenBtPartModem, &mdi) == EldenBtFwOk);
    CHECK(strcmp(mdi.part_name, "modem_a") == 0 && mdi.first_lba == 50000u);

    /* 4. Active slot _b falls back to _a when _b partitions are missing. */
    u.bt_b = NULL; u.modem_b = NULL;
    elden_bt_ufs_init(loader, &io);
    elden_bt_ufs_set_active_slot(loader, 'b');
    CHECK(elden_bt_ufs_mount(loader, EldenBtPartBluetooth, &bti) == EldenBtFwOk);
    CHECK(strcmp(bti.part_name, "bluetooth_a") == 0 && bti.first_lba == 1000u);
    CHECK(elden_bt_ufs_mount(loader, EldenBtPartModem, &mdi) == EldenBtFwOk);
    CHECK(strcmp(mdi.part_name, "modem_a") == 0 && mdi.first_lba == 50000u);

    CHECK(u.allocs == u.frees && u.live_bytes == 0u);
    for (unsigned i = 0; i < 5u; ++i) { free(ba[i]); free(bb[i]); }
    free(loader);
    free(bt_a.img); free(bt_b.img); free(modem_a.img); free(modem_b.img);
}

int main(void)
{
    test_sha256_vectors();
    test_fat12_images();
    test_fat16_and_fat32();
    test_resolve_and_manifest();
    /* bluetooth_a as 8 MiB FAT12 (4 KiB sectors) + modem_a (4 KiB FAT16) */
    test_ufs_loader_round(4096u, 1u, 2u, 12u, "bluetooth_a", "modem_a");
    /* bluetooth_b fallback as 8 MiB FAT16 (512 B sectors) + modem_b fallback */
    test_ufs_loader_round(512u, 1u, 64u, 16u, "bluetooth_b", "modem_b");
    /* bluetooth_a as 8 MiB FAT12 (512 B sectors, 4 KiB clusters) */
    test_ufs_loader_round(512u, 8u, 7u, 12u, "bluetooth_a", "modem_a");
    /* Active A/B slot ordering + fallback + OTA size bounds */
    test_ab_slot_and_ota_bounds();

    printf("PASS: %u FAT12/FAT16/FAT32 + SHA-256 + EldenBtUfsFirmware assertions\n", g_checks);
    return 0;
}

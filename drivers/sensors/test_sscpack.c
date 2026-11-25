/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for EldenSscPackFs against the real TB322FC pack.bin (SSCPACK1, 1,863,919 B). */
#include "EldenSscPackFs.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *host_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n); }
static void host_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }

static int collect_dir(EldenSscPackFs *fs, const char *path, char names[][128], int max_n)
{
    int dh = elden_sscpack_opendir(fs, path);
    assert(dh > 0);
    int n = 0;
    for (;;) {
        uint32_t ino = 0;
        char buf[128] = {0};
        int eof = 0;
        assert(elden_sscpack_readdir(fs, dh, &ino, buf, sizeof(buf), &eof) == 0);
        if (eof) break;
        assert(ino != 0);
        assert(n < max_n);
        /* Verify zero duplicates. */
        for (int i = 0; i < n; ++i) {
            assert(strcmp(names[i], buf) != 0);
        }
        strncpy(names[n], buf, 127);
        names[n][127] = '\0';
        ++n;
    }
    assert(elden_sscpack_closedir(fs, dh) == 0);
    return n;
}

static int has_name(char names[][128], int n, const char *target)
{
    for (int i = 0; i < n; ++i) {
        if (strcmp(names[i], target) == 0) return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *pack_path = (argc > 1)
        ? argv[1]
        : (getenv("ELDEN_SENSORS_PACK") ? getenv("ELDEN_SENSORS_PACK") : "./local-inputs/firmware/pack.bin");

    FILE *fp = fopen(pack_path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long fsz = ftell(fp);
    assert(fsz == 1863919L);
    rewind(fp);
    uint8_t *pack = (uint8_t *)malloc((size_t)fsz);
    assert(pack != NULL);
    assert(fread(pack, 1, (size_t)fsz, fp) == (size_t)fsz);
    fclose(fp);

    EldenSscPackFs fs;
    assert(elden_sscpack_init(&fs, pack, (size_t)fsz, host_alloc, host_free, NULL) == 0);
    assert(fs.entry_count == 180u);

    /* 1. Path normalization & /persist alias tests. */
    char norm[ELDEN_SSCPACK_PATH_MAX];
    assert(elden_sscpack_normalize_path("/persist//sensors/./registry/../registry/parsed_file_list.csv", norm, sizeof(norm)) == 0);
    assert(strcmp(norm, "/mnt/vendor/persist/sensors/registry/parsed_file_list.csv") == 0);
    assert(elden_sscpack_normalize_path("/persist", norm, sizeof(norm)) == 0);
    assert(strcmp(norm, "/mnt/vendor/persist") == 0);
    assert(elden_sscpack_normalize_path("/../../etc/passwd", norm, sizeof(norm)) != 0);

    /* 2. /.pagani/library_path & getenv("ADSP_LIBRARY_PATH"). */
    char envbuf[256] = {0};
    uint32_t req = 0;
    assert(elden_sscpack_getenv(&fs, "ADSP_LIBRARY_PATH", envbuf, sizeof(envbuf), &req) == 0);
    assert(strstr(envbuf, "/vendor/dsp/adsp") != NULL);
    assert(req == strlen(envbuf) + 1u);
    assert(elden_sscpack_getenv(&fs, "NONEXISTENT_ENV", envbuf, sizeof(envbuf), &req) != 0);

    /* 3. /sys/devices/soc0/soc_id == "639\n". */
    int fd = elden_sscpack_open(&fs, "/sys/devices/soc0/soc_id", "rb");
    assert(fd > 0);
    char soc_buf[16] = {0};
    uint32_t nread = 0;
    int eof = 0;
    assert(elden_sscpack_read(&fs, fd, soc_buf, sizeof(soc_buf) - 1, &nread, &eof) == 0);
    assert(nread == 4u && eof == 1 && strcmp(soc_buf, "639\n") == 0);
    uint64_t flen = 0;
    assert(elden_sscpack_len(&fs, fd, &flen) == 0 && flen == 4u);
    assert(elden_sscpack_rewind(&fs, fd) == 0);
    char line[16] = {0};
    assert(elden_sscpack_fgets(&fs, fd, line, sizeof(line), &eof) == 0);
    assert(eof == 0 && strcmp(line, "639\n") == 0);
    assert(elden_sscpack_close(&fs, fd) == 0);

    /* 4. fopen_with_env("ADSP_LIBRARY_PATH", ";", "libsns_dynamic_loader_skel.so", "rb"). */
    fd = elden_sscpack_open_with_env(&fs, "ADSP_LIBRARY_PATH", ";", "libsns_dynamic_loader_skel.so", "rb");
    assert(fd > 0);
    uint8_t elf[4] = {0};
    assert(elden_sscpack_read(&fs, fd, elf, 4, &nread, &eof) == 0);
    assert(nread == 4u && eof == 0 && elf[0] == 0x7fu && elf[1] == 'E' && elf[2] == 'L' && elf[3] == 'F');
    assert(elden_sscpack_len(&fs, fd, &flen) == 0 && flen == 20704u);
    assert(elden_sscpack_close(&fs, fd) == 0);

    /* 5. Read-only enforcement outside /mnt/vendor/persist/sensors/. */
    assert(elden_sscpack_open(&fs, "/vendor/etc/sensors/config/hack.json", "wb") < 0);
    assert(elden_sscpack_remove(&fs, "/sys/devices/soc0/soc_id") < 0);
    assert(elden_sscpack_mkdir(&fs, "/vendor/etc/sensors/newdir") < 0);

    /* 6. Write, read, append, seek, trunc, rename, delete under /persist/sensors/registry/. */
    fd = elden_sscpack_open(&fs, "/persist/sensors/registry/fstempfile", "wb");
    assert(fd > 0);
    uint32_t nw = 0;
    const char *csv1 = "pakala_lsm6dsv_0.json,1\n";
    assert(elden_sscpack_write(&fs, fd, csv1, (uint32_t)strlen(csv1), &nw) == 0 && nw == strlen(csv1));
    assert(elden_sscpack_close(&fs, fd) == 0);

    /* Rename fstempfile -> parsed_file_list.csv across /persist and /mnt/vendor/persist aliases. */
    assert(elden_sscpack_rename(&fs, "/persist/sensors/registry/fstempfile",
                                "/mnt/vendor/persist/sensors/registry/parsed_file_list.csv") == 0);
    assert(elden_sscpack_exists(&fs, "/persist/sensors/registry/fstempfile") == 0);
    assert(elden_sscpack_exists(&fs, "/persist/sensors/registry/parsed_file_list.csv") == 1);

    /* Append via /persist alias and verify readback via /mnt/vendor/persist alias. */
    fd = elden_sscpack_open(&fs, "/persist/sensors/registry/parsed_file_list.csv", "a+");
    assert(fd > 0);
    const char *csv2 = "pakala_icm4x6xa_0.json,2\n";
    assert(elden_sscpack_write(&fs, fd, csv2, (uint32_t)strlen(csv2), &nw) == 0 && nw == strlen(csv2));
    assert(elden_sscpack_seek(&fs, fd, 0, ELDEN_SSC_SEEK_SET) == 0);
    char rbuf[128] = {0};
    assert(elden_sscpack_read(&fs, fd, rbuf, sizeof(rbuf) - 1, &nread, &eof) == 0);
    assert(nread == strlen(csv1) + strlen(csv2));
    assert(strncmp(rbuf, csv1, strlen(csv1)) == 0);
    assert(strcmp(rbuf + strlen(csv1), csv2) == 0);
    /* Truncate back to csv1 length. */
    assert(elden_sscpack_trunc(&fs, fd, (uint32_t)strlen(csv1)) == 0);
    assert(elden_sscpack_len(&fs, fd, &flen) == 0 && flen == strlen(csv1));
    assert(elden_sscpack_close(&fs, fd) == 0);

    /* 7. Merged opendir/readdir + tombstone shadowing of pack.bin entries. */
    char names[32][128];
    int count = collect_dir(&fs, "/persist/sensors/registry", names, 32);
    assert(count == 3); /* registry (dir), sns_reg_version (pack), parsed_file_list.csv (overlay) */
    assert(has_name(names, count, "registry"));
    assert(has_name(names, count, "sns_reg_version"));
    assert(has_name(names, count, "parsed_file_list.csv"));

    /* Override sns_reg_version (already in pack.bin) and verify ZERO duplicates in readdir. */
    fd = elden_sscpack_open(&fs, "/mnt/vendor/persist/sensors/registry/sns_reg_version", "wb");
    assert(fd > 0);
    assert(elden_sscpack_write(&fs, fd, "version=1\n", 10, &nw) == 0 && nw == 10u);
    assert(elden_sscpack_close(&fs, fd) == 0);
    count = collect_dir(&fs, "/mnt/vendor/persist/sensors/registry", names, 32);
    assert(count == 3);

    /* Delete both parsed_file_list.csv (overlay) and sns_reg_version (pack.bin tombstone). */
    assert(elden_sscpack_remove(&fs, "/persist/sensors/registry/parsed_file_list.csv") == 0);
    assert(elden_sscpack_remove(&fs, "/persist/sensors/registry/sns_reg_version") == 0);
    assert(elden_sscpack_exists(&fs, "/persist/sensors/registry/parsed_file_list.csv") == 0);
    assert(elden_sscpack_exists(&fs, "/mnt/vendor/persist/sensors/registry/sns_reg_version") == 0);
    count = collect_dir(&fs, "/mnt/vendor/persist/sensors/registry", names, 32);
    assert(count == 1 && has_name(names, count, "registry"));

    /* 8. mkdir / rmdir / stat. */
    assert(elden_sscpack_mkdir(&fs, "/persist/sensors/registry/sub") == 0);
    EldenSscStat st;
    assert(elden_sscpack_stat(&fs, "/mnt/vendor/persist/sensors/registry/sub", &st) == 0);
    assert(st.is_dir == 1u && st.from_overlay == 1u);
    fd = elden_sscpack_open(&fs, "/persist/sensors/registry/sub/a", "wb");
    assert(fd > 0);
    assert(elden_sscpack_close(&fs, fd) == 0);
    assert(elden_sscpack_rmdir(&fs, "/persist/sensors/registry/sub") < 0); /* non-empty must fail */
    assert(elden_sscpack_remove(&fs, "/persist/sensors/registry/sub/a") == 0);
    assert(elden_sscpack_rmdir(&fs, "/persist/sensors/registry/sub") == 0);
    assert(elden_sscpack_exists(&fs, "/persist/sensors/registry/sub") == 0);

    elden_sscpack_destroy(&fs);
    assert(fs.heap_used == 0u);
    free(pack);

    printf("PASS: test_sscpack (180 entries, soc_id=639, fopen_with_env ELF, persist RW/rename/tombstone/merged readdir)\n");
    return 0;
}

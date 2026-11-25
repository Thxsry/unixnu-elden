/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11 SSCPACK1 archive parser + writable /mnt/vendor/persist/sensors/ RAM overlay.
 * Zero libc / XNU dependencies (-mgeneral-regs-only safe) so host unit tests and kernel share 100% identical code. */
#ifndef ELDEN_SSC_PACK_FS_H
#define ELDEN_SSC_PACK_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_SSCPACK_MAGIC          "SSCPACK1"
#define ELDEN_SSCPACK_HEADER_BYTES   32u
#define ELDEN_SSCPACK_ENTRY_BYTES    24u

#define ELDEN_SSCPACK_PATH_MAX       256u
#define ELDEN_SSCPACK_MAX_OVERLAY    1024u
#define ELDEN_SSCPACK_MAX_HEAP       (4u * 1024u * 1024u) /* 4 MiB RAM overlay data cap (heap-allocated) */
#define ELDEN_SSCPACK_MAX_OPEN_FILES 128u
#define ELDEN_SSCPACK_MAX_OPEN_DIRS  64u

/* Seek whence values matching apps_std_SEEK / POSIX. */
enum {
    ELDEN_SSC_SEEK_SET = 0,
    ELDEN_SSC_SEEK_CUR = 1,
    ELDEN_SSC_SEEK_END = 2,
};

typedef void *(*EldenSscAllocFn)(void *ctx, size_t bytes);
typedef void (*EldenSscFreeFn)(void *ctx, void *ptr, size_t bytes);

typedef struct {
    uint64_t size;
    uint32_t ino;
    uint8_t  is_dir;
    uint8_t  from_overlay;
    uint8_t  reserved[2];
} EldenSscStat;

typedef struct {
    uint8_t  used;
    uint8_t  is_dir;
    uint8_t  deleted;
    uint8_t  reserved;
    uint32_t size;
    uint32_t cap;
    uint8_t *data;
    char     path[ELDEN_SSCPACK_PATH_MAX];
} EldenSscOverlayEntry;

typedef struct {
    uint8_t  used;
    uint8_t  can_read;
    uint8_t  can_write;
    uint8_t  append;
    uint8_t  eof;
    uint8_t  err;
    uint8_t  is_overlay;
    uint8_t  reserved;
    uint32_t entry_idx; /* pack index (0..count-1) or overlay index (0..MAX_OVERLAY-1) */
    uint32_t pos;
} EldenSscFileHandle;

typedef struct {
    uint8_t  used;
    uint8_t  phase; /* 0 = pack.bin, 1 = overlay, 2 = done */
    uint8_t  reserved[2];
    uint32_t idx;
    char     dir_path[ELDEN_SSCPACK_PATH_MAX];
} EldenSscDirHandle;

typedef struct {
    const uint8_t *pack;
    size_t         pack_size;
    uint32_t       entry_count;
    uint32_t       strings_size;
    uint64_t       total_size;
    uint64_t       str_base;
    uint64_t       data_base;

    EldenSscAllocFn alloc_fn;
    EldenSscFreeFn  free_fn;
    void           *alloc_ctx;
    size_t          heap_used;

    EldenSscOverlayEntry overlay[ELDEN_SSCPACK_MAX_OVERLAY];
    EldenSscFileHandle   files[ELDEN_SSCPACK_MAX_OPEN_FILES];
    EldenSscDirHandle    dirs[ELDEN_SSCPACK_MAX_OPEN_DIRS];
} EldenSscPackFs;

/* Normalize a path (collapse //, ., ..; alias /persist -> /mnt/vendor/persist).
 * Returns 0 on success, -1 on invalid path / root escape / overflow. */
int elden_sscpack_normalize_path(const char *in, char *out, size_t out_cap);

/* Initialize filesystem over an in-memory SSCPACK1 image (caller keeps pack buffer alive).
 * Validates header, entry table bounds, string table NULs, and lexicographical sort order.
 * Returns 0 on success, negative error code on failure. */
int elden_sscpack_init(EldenSscPackFs *fs, const uint8_t *pack, size_t pack_size,
                       EldenSscAllocFn alloc_fn, EldenSscFreeFn free_fn, void *alloc_ctx);

/* Free all RAM overlay buffers and reset open handles. */
void elden_sscpack_destroy(EldenSscPackFs *fs);

/* File operations (file handles are 1-based; negative return values indicate errors). */
int elden_sscpack_open(EldenSscPackFs *fs, const char *path, const char *mode);
int elden_sscpack_open_with_env(EldenSscPackFs *fs, const char *envvar, const char *delim,
                                const char *name, const char *mode);
int elden_sscpack_close(EldenSscPackFs *fs, int fd);
int elden_sscpack_read(EldenSscPackFs *fs, int fd, void *dst, uint32_t len, uint32_t *out_read, int *out_eof);
int elden_sscpack_fgets(EldenSscPackFs *fs, int fd, char *dst, uint32_t cap, int *out_eof);
int elden_sscpack_write(EldenSscPackFs *fs, int fd, const void *src, uint32_t len, uint32_t *out_written);
int elden_sscpack_seek(EldenSscPackFs *fs, int fd, int32_t offset, uint32_t whence);
int elden_sscpack_tell(EldenSscPackFs *fs, int fd, uint32_t *out_pos);
int elden_sscpack_len(EldenSscPackFs *fs, int fd, uint64_t *out_len);
int elden_sscpack_trunc(EldenSscPackFs *fs, int fd, uint32_t new_len);
int elden_sscpack_rewind(EldenSscPackFs *fs, int fd);
int elden_sscpack_feof(EldenSscPackFs *fs, int fd, int *out_eof);
int elden_sscpack_ferror(EldenSscPackFs *fs, int fd, int *out_err);
int elden_sscpack_clearerr(EldenSscPackFs *fs, int fd);

/* Path & metadata operations. */
int elden_sscpack_remove(EldenSscPackFs *fs, const char *path);
int elden_sscpack_rename(EldenSscPackFs *fs, const char *old_path, const char *new_path);
int elden_sscpack_mkdir(EldenSscPackFs *fs, const char *path);
int elden_sscpack_rmdir(EldenSscPackFs *fs, const char *path);
int elden_sscpack_stat(EldenSscPackFs *fs, const char *path, EldenSscStat *out_stat);
int elden_sscpack_exists(EldenSscPackFs *fs, const char *path);

/* Environment query (supports ADSP_LIBRARY_PATH backed by /.pagani/library_path).
 * Writes required length INCLUDING NUL into *out_req_len. Returns 0 on hit, -1 if unset. */
int elden_sscpack_getenv(EldenSscPackFs *fs, const char *name, char *out_val, uint32_t val_cap,
                         uint32_t *out_req_len);

/* Merged directory iteration (pack.bin + RAM overlay, deduplicated, tombstone-aware).
 * Directory handles are 1-based. readdir sets *out_eof=1 when exhausted. */
int elden_sscpack_opendir(EldenSscPackFs *fs, const char *path);
int elden_sscpack_readdir(EldenSscPackFs *fs, int dh, uint32_t *out_ino,
                          char *out_name, size_t name_cap, int *out_eof);
int elden_sscpack_closedir(EldenSscPackFs *fs, int dh);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_SSC_PACK_FS_H */

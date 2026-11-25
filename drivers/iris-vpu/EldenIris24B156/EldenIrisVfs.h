/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal BSD VFS read-only file helper for Elden Iris firmware (.mbn). */
#ifndef ELDEN_IRIS_VFS_H
#define ELDEN_IRIS_VFS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Read entire regular file at `path` into `dst` (up to `cap` bytes).
 * Writes actual file size into `*out_len`. Returns 0 on success or positive errno. */
int elden_iris_vfs_read_file(const char *path, uint8_t *dst, size_t cap, size_t *out_len);

/* Compute SHA-256 digest of `buf[0..len-1]` into `out_digest[32]`. */
void elden_iris_sha256(const uint8_t *buf, size_t len, uint8_t out_digest[32]);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_IRIS_VFS_H */

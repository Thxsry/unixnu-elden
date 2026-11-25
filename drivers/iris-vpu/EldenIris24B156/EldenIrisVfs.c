/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal BSD VFS read-only file helper + SHA-256 for Elden Iris firmware (.mbn). */
#include "EldenIrisVfs.h"
#include <libkern/crypto/sha2.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>

int elden_iris_vfs_read_file(const char *path, uint8_t *dst, size_t cap, size_t *out_len)
{
    if (!path || !dst || cap == 0u || !out_len) return EINVAL;
    *out_len = 0u;
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int err = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
    if (err) return err;

    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_type);
    VATTR_WANTED(&va, va_data_size);
    err = vnode_getattr(vp, &va, ctx);
    if (!err) {
        if (!VATTR_IS_SUPPORTED(&va, va_type) || va.va_type != VREG ||
            !VATTR_IS_SUPPORTED(&va, va_data_size) || va.va_data_size == 0u ||
            va.va_data_size > cap) {
            err = EFBIG;
        }
    }

    size_t file_len = err ? 0u : (size_t)va.va_data_size;
    size_t off = 0u;
    while (!err && off < file_len) {
        size_t chunk = file_len - off;
        if (chunk > (1u << 20)) chunk = (1u << 20);
        int resid = 0;
        err = vn_rdwr(UIO_READ, vp, (caddr_t)(dst + off), (int)chunk, (off_t)off,
                      UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (!err && resid != 0) err = EIO;
        off += chunk;
    }

    (void)vnode_close(vp, FREAD, ctx);
    if (!err) *out_len = file_len;
    return err;
}

void elden_iris_sha256(const uint8_t *buf, size_t len, uint8_t out_digest[32])
{
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    if (buf && len) SHA256_Update(&ctx, buf, len);
    SHA256_Final(out_digest, &ctx);
}

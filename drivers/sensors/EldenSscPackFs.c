/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11 SSCPACK1 archive parser + writable /mnt/vendor/persist/sensors/ RAM overlay. */
#include "EldenSscPackFs.h"

/* ---------------- freestanding byte/string helpers ---------------- */

static void mem_zero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = 0u;
}

static void mem_copy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

static size_t cstr_len(const char *s)
{
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}

static int cstr_cmp(const char *a, const char *b)
{
    size_t i = 0;
    while (a[i] && a[i] == b[i]) ++i;
    return (int)(uint8_t)a[i] - (int)(uint8_t)b[i];
}

static int cstr_ncmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i] || !a[i]) return (int)(uint8_t)a[i] - (int)(uint8_t)b[i];
    }
    return 0;
}

static int cstr_has_char(const char *s, char c)
{
    for (size_t i = 0; s[i]; ++i) {
        if (s[i] == c) return 1;
    }
    return 0;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

/* ---------------- SSCPACK1 entry accessors ---------------- */

typedef struct {
    uint64_t data_offset;
    uint64_t data_size;
    uint32_t path_offset;
    uint32_t flags;
} PackEntry;

static void read_pack_entry(const EldenSscPackFs *fs, uint32_t idx, PackEntry *out)
{
    const uint8_t *p = fs->pack + ELDEN_SSCPACK_HEADER_BYTES + (size_t)idx * ELDEN_SSCPACK_ENTRY_BYTES;
    out->data_offset = le64(p + 0);
    out->data_size   = le64(p + 8);
    out->path_offset = le32(p + 16);
    out->flags       = le32(p + 20);
}

static const char *pack_entry_path(const EldenSscPackFs *fs, uint32_t idx)
{
    PackEntry e;
    read_pack_entry(fs, idx, &e);
    return (const char *)(fs->pack + fs->str_base + e.path_offset);
}

static int pack_bsearch(const EldenSscPackFs *fs, const char *norm_path)
{
    uint32_t lo = 0u;
    uint32_t hi = fs->entry_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        int cmp = cstr_cmp(pack_entry_path(fs, mid), norm_path);
        if (cmp == 0) return (int)mid;
        if (cmp < 0) lo = mid + 1u;
        else hi = mid;
    }
    return -1;
}

/* ---------------- path normalization & prefix rules ---------------- */

static const char kPersistAlias[]     = "/persist";
static const char kPersistCanonical[] = "/mnt/vendor/persist";
static const char kWritablePrefix[]   = "/mnt/vendor/persist/sensors/";

int elden_sscpack_normalize_path(const char *in, char *out, size_t out_cap)
{
    if (!in || !out || out_cap < 2u || !in[0]) return -1;

    char tmp[ELDEN_SSCPACK_PATH_MAX];
    size_t len = 0u;
    size_t seg_starts[32];
    unsigned depth = 0u;

    const char *p = in;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;

        const char *seg = p;
        while (*p && *p != '/') ++p;
        size_t slen = (size_t)(p - seg);

        if (slen == 1u && seg[0] == '.') {
            continue;
        }
        if (slen == 2u && seg[0] == '.' && seg[1] == '.') {
            if (depth == 0u) return -1; /* reject root escape */
            len = seg_starts[--depth];
            continue;
        }
        if (depth >= 32u || len + 1u + slen >= sizeof(tmp)) return -1;
        seg_starts[depth++] = len;
        tmp[len++] = '/';
        mem_copy(tmp + len, seg, slen);
        len += slen;
    }

    if (len == 0u) {
        tmp[0] = '/';
        len = 1u;
    }
    tmp[len] = '\0';

    /* Canonicalize /persist and /persist/... -> /mnt/vendor/persist... */
    const size_t alias_len = sizeof(kPersistAlias) - 1u;
    const size_t canon_len = sizeof(kPersistCanonical) - 1u;
    if (len >= alias_len && cstr_ncmp(tmp, kPersistAlias, alias_len) == 0 &&
        (tmp[alias_len] == '\0' || tmp[alias_len] == '/')) {
        size_t tail_len = len - alias_len;
        if (canon_len + tail_len + 1u > out_cap) return -1;
        mem_copy(out, kPersistCanonical, canon_len);
        mem_copy(out + canon_len, tmp + alias_len, tail_len + 1u);
        return 0;
    }

    if (len + 1u > out_cap) return -1;
    mem_copy(out, tmp, len + 1u);
    return 0;
}

static bool is_writable_path(const char *norm_path)
{
    const size_t pfx_len = sizeof(kWritablePrefix) - 1u;
    return cstr_ncmp(norm_path, kWritablePrefix, pfx_len) == 0 && norm_path[pfx_len] != '\0';
}

static int parent_dir_of(const char *norm_path, char *out_parent, size_t cap)
{
    size_t len = cstr_len(norm_path);
    if (len == 0u || norm_path[0] != '/') return -1;
    if (len == 1u) {
        if (cap < 2u) return -1;
        out_parent[0] = '/';
        out_parent[1] = '\0';
        return 0;
    }
    size_t slash = len;
    while (slash > 0u && norm_path[slash - 1u] != '/') --slash;
    if (slash == 0u) return -1;
    size_t plen = (slash == 1u) ? 1u : (slash - 1u);
    if (plen + 1u > cap) return -1;
    mem_copy(out_parent, norm_path, plen);
    out_parent[plen] = '\0';
    return 0;
}

/* If `child` is a direct child of `dir`, returns pointer to basename inside `child`, else NULL. */
static const char *direct_child_name(const char *dir, const char *child)
{
    if (dir[0] == '/' && dir[1] == '\0') {
        if (child[0] != '/' || child[1] == '\0') return NULL;
        const char *name = child + 1;
        if (cstr_has_char(name, '/')) return NULL;
        return name;
    }
    size_t dlen = cstr_len(dir);
    if (cstr_ncmp(child, dir, dlen) != 0) return NULL;
    if (child[dlen] != '/' || child[dlen + 1u] == '\0') return NULL;
    const char *name = child + dlen + 1u;
    if (cstr_has_char(name, '/')) return NULL;
    return name;
}

/* ---------------- overlay management ---------------- */

static int overlay_find(const EldenSscPackFs *fs, const char *norm_path)
{
    for (uint32_t i = 0u; i < ELDEN_SSCPACK_MAX_OVERLAY; ++i) {
        if (fs->overlay[i].used && cstr_cmp(fs->overlay[i].path, norm_path) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static bool any_ancestor_deleted(const EldenSscPackFs *fs, const char *norm_path)
{
    char buf[ELDEN_SSCPACK_PATH_MAX];
    size_t len = cstr_len(norm_path);
    if (len >= sizeof(buf)) return false;
    mem_copy(buf, norm_path, len + 1u);

    for (size_t i = 1u; i < len; ++i) {
        if (buf[i] == '/') {
            buf[i] = '\0';
            int oi = overlay_find(fs, buf);
            buf[i] = '/';
            if (oi >= 0 && fs->overlay[oi].deleted) return true;
        }
    }
    return false;
}

static void overlay_free_buf(EldenSscPackFs *fs, EldenSscOverlayEntry *e)
{
    if (e->data && e->cap) {
        if (fs->free_fn) fs->free_fn(fs->alloc_ctx, e->data, e->cap);
        if (fs->heap_used >= e->cap) fs->heap_used -= e->cap;
        else fs->heap_used = 0u;
    }
    e->data = NULL;
    e->cap  = 0u;
    e->size = 0u;
}

static int overlay_reserve(EldenSscPackFs *fs, EldenSscOverlayEntry *e, uint32_t need)
{
    if (need <= e->cap) return 0;
    if (!fs->alloc_fn || !fs->free_fn) return -1;
    if (need > ELDEN_SSCPACK_MAX_HEAP) return -1;

    uint32_t new_cap = e->cap ? e->cap : 256u;
    while (new_cap < need) {
        if (new_cap >= ELDEN_SSCPACK_MAX_HEAP / 2u) {
            new_cap = ELDEN_SSCPACK_MAX_HEAP;
            break;
        }
        new_cap *= 2u;
    }
    if (new_cap > ELDEN_SSCPACK_MAX_HEAP) new_cap = ELDEN_SSCPACK_MAX_HEAP;
    if (new_cap < need) return -1;

    /* Check total heap budget (after freeing old cap). */
    size_t projected = (fs->heap_used - e->cap) + new_cap;
    if (projected > ELDEN_SSCPACK_MAX_HEAP) {
        /* Try exact fit before giving up. */
        new_cap = need;
        projected = (fs->heap_used - e->cap) + new_cap;
        if (projected > ELDEN_SSCPACK_MAX_HEAP) return -1;
    }

    uint8_t *nbuf = (uint8_t *)fs->alloc_fn(fs->alloc_ctx, new_cap);
    if (!nbuf) return -1;
    if (e->data && e->size) mem_copy(nbuf, e->data, e->size);
    if (e->data && e->cap) {
        fs->free_fn(fs->alloc_ctx, e->data, e->cap);
        fs->heap_used -= e->cap;
    }
    e->data = nbuf;
    e->cap  = new_cap;
    fs->heap_used += new_cap;
    return 0;
}

static int overlay_alloc_slot(EldenSscPackFs *fs, const char *norm_path)
{
    int existing = overlay_find(fs, norm_path);
    if (existing >= 0) return existing;

    for (uint32_t i = 0u; i < ELDEN_SSCPACK_MAX_OVERLAY; ++i) {
        if (!fs->overlay[i].used) {
            size_t plen = cstr_len(norm_path);
            if (plen + 1u > sizeof(fs->overlay[i].path)) return -1;
            mem_zero(&fs->overlay[i], sizeof(fs->overlay[i]));
            fs->overlay[i].used = 1u;
            mem_copy(fs->overlay[i].path, norm_path, plen + 1u);
            return (int)i;
        }
    }
    return -1;
}

static bool overlay_slot_referenced(const EldenSscPackFs *fs, uint32_t oi)
{
    for (uint32_t i = 0u; i < ELDEN_SSCPACK_MAX_OPEN_FILES; ++i) {
        if (fs->files[i].used && fs->files[i].is_overlay && fs->files[i].entry_idx == oi) {
            return true;
        }
    }
    return false;
}

/* Resolve a normalized path to either overlay or pack.bin.
 * Returns: 1 = overlay (*out_idx = overlay idx), 2 = pack.bin (*out_idx = pack idx), 0 = not found. */
static int resolve_path(const EldenSscPackFs *fs, const char *norm_path,
                        uint32_t *out_idx, bool *out_is_dir, uint64_t *out_size)
{
    int oi = overlay_find(fs, norm_path);
    if (oi >= 0) {
        const EldenSscOverlayEntry *e = &fs->overlay[oi];
        if (e->deleted) return 0;
        if (out_idx) *out_idx = (uint32_t)oi;
        if (out_is_dir) *out_is_dir = (e->is_dir != 0u);
        if (out_size) *out_size = e->size;
        return 1;
    }
    if (any_ancestor_deleted(fs, norm_path)) return 0;
    int pi = pack_bsearch(fs, norm_path);
    if (pi >= 0) {
        PackEntry pe;
        read_pack_entry(fs, (uint32_t)pi, &pe);
        if (out_idx) *out_idx = (uint32_t)pi;
        if (out_is_dir) *out_is_dir = ((pe.flags & 1u) != 0u);
        if (out_size) *out_size = pe.data_size;
        return 2;
    }
    return 0;
}

static bool dir_exists(const EldenSscPackFs *fs, const char *norm_dir)
{
    bool is_dir = false;
    int kind = resolve_path(fs, norm_dir, NULL, &is_dir, NULL);
    return kind != 0 && is_dir;
}

/* ---------------- init / destroy ---------------- */

int elden_sscpack_init(EldenSscPackFs *fs, const uint8_t *pack, size_t pack_size,
                       EldenSscAllocFn alloc_fn, EldenSscFreeFn free_fn, void *alloc_ctx)
{
    if (!fs || !pack || pack_size < ELDEN_SSCPACK_HEADER_BYTES) return -1;
    mem_zero(fs, sizeof(*fs));

    for (unsigned i = 0u; i < 8u; ++i) {
        if ((char)pack[i] != ELDEN_SSCPACK_MAGIC[i]) return -2;
    }
    uint32_t count        = le32(pack + 8);
    uint32_t strings_size = le32(pack + 12);
    uint64_t total_size   = le64(pack + 16);

    if (total_size < ELDEN_SSCPACK_HEADER_BYTES || total_size > pack_size) return -3;
    uint64_t table_bytes = (uint64_t)count * ELDEN_SSCPACK_ENTRY_BYTES;
    if (table_bytes > total_size - ELDEN_SSCPACK_HEADER_BYTES) return -4;
    uint64_t str_base = ELDEN_SSCPACK_HEADER_BYTES + table_bytes;
    if ((uint64_t)strings_size > total_size - str_base) return -5;
    uint64_t data_base = str_base + strings_size;

    fs->pack         = pack;
    fs->pack_size    = pack_size;
    fs->entry_count  = count;
    fs->strings_size = strings_size;
    fs->total_size   = total_size;
    fs->str_base     = str_base;
    fs->data_base    = data_base;
    fs->alloc_fn     = alloc_fn;
    fs->free_fn      = free_fn;
    fs->alloc_ctx    = alloc_ctx;

    const char *prev_path = NULL;
    for (uint32_t i = 0u; i < count; ++i) {
        PackEntry e;
        read_pack_entry(fs, i, &e);
        if (e.path_offset >= strings_size) return -6;
        /* Verify NUL termination inside string table. */
        uint32_t off = e.path_offset;
        while (off < strings_size && pack[str_base + off] != 0u) ++off;
        if (off >= strings_size) return -7;
        const char *path = (const char *)(pack + str_base + e.path_offset);
        if (prev_path && cstr_cmp(prev_path, path) >= 0) return -8; /* must be strictly sorted */
        prev_path = path;

        if ((e.flags & 1u) == 0u) {
            if (e.data_offset > total_size || e.data_size > total_size - e.data_offset) return -9;
            if (e.data_size > 0u && e.data_offset < data_base) return -10;
        }
    }
    return 0;
}

void elden_sscpack_destroy(EldenSscPackFs *fs)
{
    if (!fs) return;
    for (uint32_t i = 0u; i < ELDEN_SSCPACK_MAX_OVERLAY; ++i) {
        if (fs->overlay[i].used) {
            overlay_free_buf(fs, &fs->overlay[i]);
            fs->overlay[i].used = 0u;
        }
    }
    mem_zero(fs->files, sizeof(fs->files));
    mem_zero(fs->dirs, sizeof(fs->dirs));
}

/* ---------------- file handle helpers ---------------- */

static EldenSscFileHandle *get_fh(EldenSscPackFs *fs, int fd)
{
    if (!fs || fd < 1 || fd > (int)ELDEN_SSCPACK_MAX_OPEN_FILES) return NULL;
    EldenSscFileHandle *fh = &fs->files[fd - 1];
    return fh->used ? fh : NULL;
}

static int alloc_fh(EldenSscPackFs *fs)
{
    for (uint32_t i = 0u; i < ELDEN_SSCPACK_MAX_OPEN_FILES; ++i) {
        if (!fs->files[i].used) {
            mem_zero(&fs->files[i], sizeof(fs->files[i]));
            fs->files[i].used = 1u;
            return (int)(i + 1u);
        }
    }
    return -1;
}

static int copy_pack_to_overlay(EldenSscPackFs *fs, const char *norm_path, uint32_t pack_idx)
{
    PackEntry pe;
    read_pack_entry(fs, pack_idx, &pe);
    if (pe.flags & 1u) return -1;
    if (pe.data_size > ELDEN_SSCPACK_MAX_HEAP) return -1;

    int oi = overlay_alloc_slot(fs, norm_path);
    if (oi < 0) return -1;
    EldenSscOverlayEntry *e = &fs->overlay[oi];
    e->is_dir  = 0u;
    e->deleted = 0u;
    e->size    = 0u;
    if (pe.data_size > 0u) {
        if (overlay_reserve(fs, e, (uint32_t)pe.data_size) != 0) {
            overlay_free_buf(fs, e);
            e->used = 0u;
            return -1;
        }
        mem_copy(e->data, fs->pack + pe.data_offset, (size_t)pe.data_size);
        e->size = (uint32_t)pe.data_size;
    }
    return oi;
}

/* ---------------- file operations ---------------- */

int elden_sscpack_open(EldenSscPackFs *fs, const char *path, const char *mode)
{
    if (!fs || !fs->pack || !path || !mode || !mode[0]) return -1;

    char rw = mode[0];
    bool plus = (cstr_has_char(mode, '+') != 0);
    bool want_read  = false;
    bool want_write = false;
    bool want_creat = false;
    bool want_trunc = false;
    bool want_app   = false;

    if (rw == 'r') {
        want_read  = true;
        want_write = plus;
    } else if (rw == 'w') {
        want_write = true;
        want_read  = plus;
        want_creat = true;
        want_trunc = true;
    } else if (rw == 'a') {
        want_write = true;
        want_read  = plus;
        want_creat = true;
        want_app   = true;
    } else {
        return -1;
    }

    char norm[ELDEN_SSCPACK_PATH_MAX];
    if (elden_sscpack_normalize_path(path, norm, sizeof(norm)) != 0) return -1;

    uint32_t idx = 0u;
    bool is_dir = false;
    uint64_t fsize = 0u;
    int kind = resolve_path(fs, norm, &idx, &is_dir, &fsize);

    if (kind != 0 && is_dir) return -1; /* cannot fopen a directory */

    if (!want_write) {
        if (kind == 0) return -1;
        int fd = alloc_fh(fs);
        if (fd < 0) return -1;
        EldenSscFileHandle *fh = &fs->files[fd - 1];
        fh->can_read   = 1u;
        fh->is_overlay = (kind == 1) ? 1u : 0u;
        fh->entry_idx  = idx;
        fh->pos        = 0u;
        return fd;
    }

    /* Writable open: strictly restricted to /mnt/vendor/persist/sensors/... */
    if (!is_writable_path(norm)) return -1;

    char parent[ELDEN_SSCPACK_PATH_MAX];
    if (parent_dir_of(norm, parent, sizeof(parent)) != 0 || !dir_exists(fs, parent)) {
        return -1;
    }

    int oi = -1;
    if (kind == 0) {
        if (!want_creat) return -1;
        oi = overlay_alloc_slot(fs, norm);
        if (oi < 0) return -1;
        EldenSscOverlayEntry *e = &fs->overlay[oi];
        overlay_free_buf(fs, e);
        e->is_dir  = 0u;
        e->deleted = 0u;
    } else if (kind == 2) {
        /* File currently lives in pack.bin */
        if (want_trunc) {
            oi = overlay_alloc_slot(fs, norm);
            if (oi < 0) return -1;
            EldenSscOverlayEntry *e = &fs->overlay[oi];
            overlay_free_buf(fs, e);
            e->is_dir  = 0u;
            e->deleted = 0u;
        } else {
            oi = copy_pack_to_overlay(fs, norm, idx);
            if (oi < 0) return -1;
        }
    } else {
        /* File already in RAM overlay */
        oi = (int)idx;
        if (want_trunc) {
            fs->overlay[oi].size = 0u;
        }
    }

    int fd = alloc_fh(fs);
    if (fd < 0) return -1;
    EldenSscFileHandle *fh = &fs->files[fd - 1];
    fh->can_read   = want_read ? 1u : 0u;
    fh->can_write  = 1u;
    fh->append     = want_app ? 1u : 0u;
    fh->is_overlay = 1u;
    fh->entry_idx  = (uint32_t)oi;
    fh->pos        = want_app ? fs->overlay[oi].size : 0u;
    return fd;
}

int elden_sscpack_open_with_env(EldenSscPackFs *fs, const char *envvar, const char *delim,
                                const char *name, const char *mode)
{
    if (!fs || !name || !name[0] || !mode || !mode[0]) return -1;

    /* Absolute paths bypass search path prefixes. */
    if (name[0] == '/') {
        return elden_sscpack_open(fs, name, mode);
    }

    const char *sep = (delim && delim[0]) ? delim : ";";
    char env_val[256];
    uint32_t req = 0u;
    if (envvar && envvar[0] &&
        elden_sscpack_getenv(fs, envvar, env_val, sizeof(env_val), &req) == 0 &&
        req > 1u && req <= sizeof(env_val)) {
        const char *p = env_val;
        while (*p) {
            while (*p && cstr_has_char(sep, *p)) ++p;
            if (!*p) break;
            const char *start = p;
            while (*p && !cstr_has_char(sep, *p)) ++p;
            size_t plen = (size_t)(p - start);
            size_t nlen = cstr_len(name);
            if (plen > 0u && plen + 1u + nlen < ELDEN_SSCPACK_PATH_MAX) {
                char cand[ELDEN_SSCPACK_PATH_MAX];
                mem_copy(cand, start, plen);
                cand[plen] = '/';
                mem_copy(cand + plen + 1u, name, nlen + 1u);
                int fd = elden_sscpack_open(fs, cand, mode);
                if (fd > 0) return fd;
            }
        }
    }

    return elden_sscpack_open(fs, name, mode);
}

int elden_sscpack_close(EldenSscPackFs *fs, int fd)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh) return -1;
    uint8_t was_overlay = fh->is_overlay;
    uint32_t idx = fh->entry_idx;
    mem_zero(fh, sizeof(*fh));
    /* If the overlay entry was unlinked while still open, reclaim its buffer now. */
    if (was_overlay && idx < ELDEN_SSCPACK_MAX_OVERLAY) {
        EldenSscOverlayEntry *e = &fs->overlay[idx];
        if (e->used && e->deleted && !overlay_slot_referenced(fs, idx)) {
            overlay_free_buf(fs, e);
            if (pack_bsearch(fs, e->path) < 0) {
                e->used = 0u;
            }
        }
    }
    return 0;
}

static void fh_get_backing(const EldenSscPackFs *fs, const EldenSscFileHandle *fh,
                           const uint8_t **out_data, uint32_t *out_size)
{
    if (fh->is_overlay) {
        const EldenSscOverlayEntry *e = &fs->overlay[fh->entry_idx];
        *out_data = e->data;
        *out_size = e->size;
    } else {
        PackEntry pe;
        read_pack_entry(fs, fh->entry_idx, &pe);
        *out_data = fs->pack + pe.data_offset;
        *out_size = (uint32_t)pe.data_size;
    }
}

int elden_sscpack_read(EldenSscPackFs *fs, int fd, void *dst, uint32_t len,
                       uint32_t *out_read, int *out_eof)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh || !fh->can_read || (len > 0u && !dst)) return -1;

    const uint8_t *data = NULL;
    uint32_t size = 0u;
    fh_get_backing(fs, fh, &data, &size);

    uint32_t avail = (fh->pos < size) ? (size - fh->pos) : 0u;
    uint32_t n = (len < avail) ? len : avail;
    if (n > 0u && data) {
        mem_copy(dst, data + fh->pos, n);
        fh->pos += n;
    }
    int eof = (n < len) ? 1 : 0;
    if (eof) fh->eof = 1u;
    if (out_read) *out_read = n;
    if (out_eof)  *out_eof  = eof;
    return 0;
}

int elden_sscpack_fgets(EldenSscPackFs *fs, int fd, char *dst, uint32_t cap, int *out_eof)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh || !fh->can_read || !dst || cap == 0u) return -1;

    const uint8_t *data = NULL;
    uint32_t size = 0u;
    fh_get_backing(fs, fh, &data, &size);

    uint32_t written = 0u;
    uint32_t max_chars = cap - 1u;
    while (written < max_chars && fh->pos < size) {
        uint8_t ch = data ? data[fh->pos] : 0u;
        fh->pos++;
        dst[written++] = (char)ch;
        if (ch == '\n') break;
    }
    dst[written] = '\0';
    int eof = (written == 0u && fh->pos >= size) ? 1 : 0;
    if (eof) fh->eof = 1u;
    if (out_eof) *out_eof = eof;
    return 0;
}

int elden_sscpack_write(EldenSscPackFs *fs, int fd, const void *src, uint32_t len,
                        uint32_t *out_written)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh || !fh->can_write || !fh->is_overlay || (len > 0u && !src)) return -1;

    EldenSscOverlayEntry *e = &fs->overlay[fh->entry_idx];
    if (fh->append) fh->pos = e->size;
    if (len == 0u) {
        if (out_written) *out_written = 0u;
        return 0;
    }
    if (len > ELDEN_SSCPACK_MAX_HEAP || fh->pos > ELDEN_SSCPACK_MAX_HEAP - len) {
        fh->err = 1u;
        return -1;
    }
    uint32_t end_pos = fh->pos + len;
    if (overlay_reserve(fs, e, end_pos) != 0) {
        fh->err = 1u;
        return -1;
    }
    if (fh->pos > e->size) {
        mem_zero(e->data + e->size, fh->pos - e->size);
    }
    mem_copy(e->data + fh->pos, src, len);
    fh->pos = end_pos;
    if (end_pos > e->size) e->size = end_pos;
    fh->eof = 0u;
    if (out_written) *out_written = len;
    return 0;
}

int elden_sscpack_seek(EldenSscPackFs *fs, int fd, int32_t offset, uint32_t whence)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh) return -1;

    const uint8_t *data = NULL;
    uint32_t size = 0u;
    fh_get_backing(fs, fh, &data, &size);

    int64_t base = 0;
    if (whence == ELDEN_SSC_SEEK_SET) base = 0;
    else if (whence == ELDEN_SSC_SEEK_CUR) base = (int64_t)fh->pos;
    else if (whence == ELDEN_SSC_SEEK_END) base = (int64_t)size;
    else return -1;

    int64_t target = base + (int64_t)offset;
    if (target < 0 || target > 0x7fffffffLL) return -1;
    fh->pos = (uint32_t)target;
    fh->eof = 0u;
    return 0;
}

int elden_sscpack_tell(EldenSscPackFs *fs, int fd, uint32_t *out_pos)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh || !out_pos) return -1;
    *out_pos = fh->pos;
    return 0;
}

int elden_sscpack_len(EldenSscPackFs *fs, int fd, uint64_t *out_len)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh || !out_len) return -1;
    const uint8_t *data = NULL;
    uint32_t size = 0u;
    fh_get_backing(fs, fh, &data, &size);
    *out_len = size;
    return 0;
}

int elden_sscpack_trunc(EldenSscPackFs *fs, int fd, uint32_t new_len)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh || !fh->can_write || !fh->is_overlay) return -1;
    EldenSscOverlayEntry *e = &fs->overlay[fh->entry_idx];
    if (new_len > e->size) {
        if (overlay_reserve(fs, e, new_len) != 0) return -1;
        mem_zero(e->data + e->size, new_len - e->size);
    }
    e->size = new_len;
    if (fh->pos > new_len) fh->pos = new_len;
    return 0;
}

int elden_sscpack_rewind(EldenSscPackFs *fs, int fd)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh) return -1;
    fh->pos = 0u;
    fh->eof = 0u;
    fh->err = 0u;
    return 0;
}

int elden_sscpack_feof(EldenSscPackFs *fs, int fd, int *out_eof)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh || !out_eof) return -1;
    *out_eof = fh->eof ? 1 : 0;
    return 0;
}

int elden_sscpack_ferror(EldenSscPackFs *fs, int fd, int *out_err)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh || !out_err) return -1;
    *out_err = fh->err ? 1 : 0;
    return 0;
}

int elden_sscpack_clearerr(EldenSscPackFs *fs, int fd)
{
    EldenSscFileHandle *fh = get_fh(fs, fd);
    if (!fh) return -1;
    fh->eof = 0u;
    fh->err = 0u;
    return 0;
}

/* ---------------- path & metadata operations ---------------- */

int elden_sscpack_remove(EldenSscPackFs *fs, const char *path)
{
    if (!fs || !fs->pack || !path) return -1;
    char norm[ELDEN_SSCPACK_PATH_MAX];
    if (elden_sscpack_normalize_path(path, norm, sizeof(norm)) != 0) return -1;
    if (!is_writable_path(norm)) return -1;

    uint32_t idx = 0u;
    bool is_dir = false;
    int kind = resolve_path(fs, norm, &idx, &is_dir, NULL);
    if (kind == 0 || is_dir) return -1;

    int in_pack = (pack_bsearch(fs, norm) >= 0);
    if (kind == 1) {
        EldenSscOverlayEntry *e = &fs->overlay[idx];
        if (overlay_slot_referenced(fs, idx)) {
            e->deleted = 1u;
            return 0;
        }
        overlay_free_buf(fs, e);
        if (in_pack) {
            e->deleted = 1u;
            e->is_dir  = 0u;
        } else {
            e->used = 0u;
        }
        return 0;
    }

    /* File exists only in pack.bin: add tombstone in overlay. */
    int oi = overlay_alloc_slot(fs, norm);
    if (oi < 0) return -1;
    fs->overlay[oi].is_dir  = 0u;
    fs->overlay[oi].deleted = 1u;
    return 0;
}

int elden_sscpack_rename(EldenSscPackFs *fs, const char *old_path, const char *new_path)
{
    if (!fs || !fs->pack || !old_path || !new_path) return -1;
    char old_norm[ELDEN_SSCPACK_PATH_MAX];
    char new_norm[ELDEN_SSCPACK_PATH_MAX];
    if (elden_sscpack_normalize_path(old_path, old_norm, sizeof(old_norm)) != 0 ||
        elden_sscpack_normalize_path(new_path, new_norm, sizeof(new_norm)) != 0) {
        return -1;
    }
    if (!is_writable_path(old_norm) || !is_writable_path(new_norm)) return -1;

    uint32_t old_idx = 0u;
    bool old_is_dir = false;
    int old_kind = resolve_path(fs, old_norm, &old_idx, &old_is_dir, NULL);
    if (old_kind == 0 || old_is_dir) return -1;

    if (cstr_cmp(old_norm, new_norm) == 0) return 0;

    char new_parent[ELDEN_SSCPACK_PATH_MAX];
    if (parent_dir_of(new_norm, new_parent, sizeof(new_parent)) != 0 || !dir_exists(fs, new_parent)) {
        return -1;
    }

    uint32_t new_idx = 0u;
    bool new_is_dir = false;
    int new_kind = resolve_path(fs, new_norm, &new_idx, &new_is_dir, NULL);
    if (new_kind != 0 && new_is_dir) return -1;

    /* Prepare destination overlay slot. */
    int dst_oi = overlay_alloc_slot(fs, new_norm);
    if (dst_oi < 0) return -1;
    EldenSscOverlayEntry *dst = &fs->overlay[dst_oi];
    overlay_free_buf(fs, dst);
    dst->is_dir  = 0u;
    dst->deleted = 0u;

    if (old_kind == 1) {
        EldenSscOverlayEntry *src = &fs->overlay[old_idx];
        if (!overlay_slot_referenced(fs, old_idx)) {
            /* Zero-copy buffer transfer. */
            dst->data = src->data;
            dst->size = src->size;
            dst->cap  = src->cap;
            src->data = NULL;
            src->size = 0u;
            src->cap  = 0u;
        } else if (src->size > 0u) {
            if (overlay_reserve(fs, dst, src->size) != 0) {
                if (pack_bsearch(fs, new_norm) < 0) dst->used = 0u;
                return -1;
            }
            mem_copy(dst->data, src->data, src->size);
            dst->size = src->size;
        }
        if (pack_bsearch(fs, old_norm) >= 0 || overlay_slot_referenced(fs, old_idx)) {
            src->deleted = 1u;
        } else {
            src->used = 0u;
        }
    } else {
        /* Copy payload from pack.bin and tombstone old_norm. */
        PackEntry pe;
        read_pack_entry(fs, old_idx, &pe);
        if (pe.data_size > 0u) {
            if (overlay_reserve(fs, dst, (uint32_t)pe.data_size) != 0) {
                if (pack_bsearch(fs, new_norm) < 0) dst->used = 0u;
                return -1;
            }
            mem_copy(dst->data, fs->pack + pe.data_offset, (size_t)pe.data_size);
            dst->size = (uint32_t)pe.data_size;
        }
        int tomb = overlay_alloc_slot(fs, old_norm);
        if (tomb < 0) {
            overlay_free_buf(fs, dst);
            if (pack_bsearch(fs, new_norm) < 0) dst->used = 0u;
            return -1;
        }
        fs->overlay[tomb].is_dir  = 0u;
        fs->overlay[tomb].deleted = 1u;
    }
    return 0;
}

int elden_sscpack_mkdir(EldenSscPackFs *fs, const char *path)
{
    if (!fs || !fs->pack || !path) return -1;
    char norm[ELDEN_SSCPACK_PATH_MAX];
    if (elden_sscpack_normalize_path(path, norm, sizeof(norm)) != 0) return -1;
    if (!is_writable_path(norm)) return -1;
    if (resolve_path(fs, norm, NULL, NULL, NULL) != 0) return -1; /* already exists */

    char parent[ELDEN_SSCPACK_PATH_MAX];
    if (parent_dir_of(norm, parent, sizeof(parent)) != 0 || !dir_exists(fs, parent)) {
        return -1;
    }

    int oi = overlay_alloc_slot(fs, norm);
    if (oi < 0) return -1;
    overlay_free_buf(fs, &fs->overlay[oi]);
    fs->overlay[oi].is_dir  = 1u;
    fs->overlay[oi].deleted = 0u;
    return 0;
}

static bool dir_has_any_child(const EldenSscPackFs *fs, const char *norm_dir)
{
    for (uint32_t i = 0u; i < fs->entry_count; ++i) {
        const char *p = pack_entry_path(fs, i);
        if (direct_child_name(norm_dir, p)) {
            int oi = overlay_find(fs, p);
            if (oi < 0 || !fs->overlay[oi].deleted) return true;
        }
    }
    for (uint32_t i = 0u; i < ELDEN_SSCPACK_MAX_OVERLAY; ++i) {
        if (fs->overlay[i].used && !fs->overlay[i].deleted &&
            direct_child_name(norm_dir, fs->overlay[i].path)) {
            return true;
        }
    }
    return false;
}

int elden_sscpack_rmdir(EldenSscPackFs *fs, const char *path)
{
    if (!fs || !fs->pack || !path) return -1;
    char norm[ELDEN_SSCPACK_PATH_MAX];
    if (elden_sscpack_normalize_path(path, norm, sizeof(norm)) != 0) return -1;
    if (!is_writable_path(norm)) return -1;

    uint32_t idx = 0u;
    bool is_dir = false;
    int kind = resolve_path(fs, norm, &idx, &is_dir, NULL);
    if (kind == 0 || !is_dir) return -1;
    if (dir_has_any_child(fs, norm)) return -1; /* not empty */

    int in_pack = (pack_bsearch(fs, norm) >= 0);
    if (kind == 1) {
        EldenSscOverlayEntry *e = &fs->overlay[idx];
        overlay_free_buf(fs, e);
        if (in_pack) e->deleted = 1u;
        else e->used = 0u;
        return 0;
    }

    int oi = overlay_alloc_slot(fs, norm);
    if (oi < 0) return -1;
    fs->overlay[oi].is_dir  = 1u;
    fs->overlay[oi].deleted = 1u;
    return 0;
}

int elden_sscpack_stat(EldenSscPackFs *fs, const char *path, EldenSscStat *out_stat)
{
    if (!fs || !fs->pack || !path || !out_stat) return -1;
    char norm[ELDEN_SSCPACK_PATH_MAX];
    uint32_t idx = 0u;
    bool is_dir = false;
    uint64_t size = 0u;
    int kind = 0;

    if (path[0] == '/') {
        if (elden_sscpack_normalize_path(path, norm, sizeof(norm)) != 0) return -1;
        kind = resolve_path(fs, norm, &idx, &is_dir, &size);
    } else {
        /* Relative stat: search ADSP_LIBRARY_PATH first (matches hexagonrpcd apps_std_stat), then root. */
        char env_val[256];
        uint32_t req = 0u;
        if (elden_sscpack_getenv(fs, "ADSP_LIBRARY_PATH", env_val, sizeof(env_val), &req) == 0 &&
            req > 1u && req <= sizeof(env_val)) {
            const char *p = env_val;
            size_t nlen = cstr_len(path);
            while (*p && kind == 0) {
                while (*p && (*p == ';' || *p == ':')) ++p;
                if (!*p) break;
                const char *start = p;
                while (*p && *p != ';' && *p != ':') ++p;
                size_t plen = (size_t)(p - start);
                if (plen > 0u && plen + 1u + nlen < ELDEN_SSCPACK_PATH_MAX) {
                    char cand[ELDEN_SSCPACK_PATH_MAX];
                    mem_copy(cand, start, plen);
                    cand[plen] = '/';
                    mem_copy(cand + plen + 1u, path, nlen + 1u);
                    if (elden_sscpack_normalize_path(cand, norm, sizeof(norm)) == 0) {
                        kind = resolve_path(fs, norm, &idx, &is_dir, &size);
                    }
                }
            }
        }
        if (kind == 0 && elden_sscpack_normalize_path(path, norm, sizeof(norm)) == 0) {
            kind = resolve_path(fs, norm, &idx, &is_dir, &size);
        }
    }
    if (kind == 0) return -1;

    mem_zero(out_stat, sizeof(*out_stat));
    out_stat->size         = is_dir ? 0u : size;
    out_stat->is_dir       = is_dir ? 1u : 0u;
    out_stat->from_overlay = (kind == 1) ? 1u : 0u;
    out_stat->ino          = (kind == 1) ? (0x10000u + idx + 1u) : (idx + 1u);
    return 0;
}

int elden_sscpack_exists(EldenSscPackFs *fs, const char *path)
{
    if (!fs || !fs->pack || !path) return 0;
    char norm[ELDEN_SSCPACK_PATH_MAX];
    if (elden_sscpack_normalize_path(path, norm, sizeof(norm)) != 0) return 0;
    return resolve_path(fs, norm, NULL, NULL, NULL) != 0 ? 1 : 0;
}

int elden_sscpack_getenv(EldenSscPackFs *fs, const char *name, char *out_val,
                         uint32_t val_cap, uint32_t *out_req_len)
{
    if (!fs || !fs->pack || !name) return -1;
    if (cstr_cmp(name, "ADSP_AVS_CFG_PATH") == 0) {
        static const char kAvsCfg[] = "/vendor/etc/acdbdata";
        uint32_t len = (uint32_t)(sizeof(kAvsCfg) - 1u);
        if (out_req_len) *out_req_len = len + 1u;
        if (out_val && val_cap > 0u) {
            uint32_t copy_n = (len < val_cap - 1u) ? len : (val_cap - 1u);
            if (copy_n > 0u) mem_copy(out_val, kAvsCfg, copy_n);
            out_val[copy_n] = '\0';
        }
        return 0;
    }
    if (cstr_cmp(name, "ADSP_LIBRARY_PATH") != 0 &&
        cstr_cmp(name, "DSP_LIBRARY_PATH") != 0) {
        return -1;
    }

    uint32_t idx = 0u;
    bool is_dir = false;
    uint64_t fsize = 0u;
    int kind = resolve_path(fs, "/.pagani/library_path", &idx, &is_dir, &fsize);
    if (kind == 0 || is_dir) return -1;

    const uint8_t *src = NULL;
    uint32_t len = (uint32_t)fsize;
    if (kind == 1) {
        src = fs->overlay[idx].data;
    } else {
        PackEntry pe;
        read_pack_entry(fs, idx, &pe);
        src = fs->pack + pe.data_offset;
    }
    while (len > 0u && (src[len - 1u] == '\n' || src[len - 1u] == '\r' || src[len - 1u] == '\0')) {
        --len;
    }

    if (out_req_len) *out_req_len = len + 1u;
    if (out_val && val_cap > 0u) {
        uint32_t copy_n = (len < val_cap - 1u) ? len : (val_cap - 1u);
        if (copy_n > 0u) mem_copy(out_val, src, copy_n);
        out_val[copy_n] = '\0';
    }
    return 0;
}

/* ---------------- merged directory iteration ---------------- */

int elden_sscpack_opendir(EldenSscPackFs *fs, const char *path)
{
    if (!fs || !fs->pack || !path) return -1;
    char norm[ELDEN_SSCPACK_PATH_MAX];
    if (elden_sscpack_normalize_path(path, norm, sizeof(norm)) != 0) return -1;
    if (!dir_exists(fs, norm)) return -1;

    for (uint32_t i = 0u; i < ELDEN_SSCPACK_MAX_OPEN_DIRS; ++i) {
        if (!fs->dirs[i].used) {
            mem_zero(&fs->dirs[i], sizeof(fs->dirs[i]));
            fs->dirs[i].used  = 1u;
            fs->dirs[i].phase = 0u;
            fs->dirs[i].idx   = 0u;
            size_t n = cstr_len(norm);
            mem_copy(fs->dirs[i].dir_path, norm, n + 1u);
            return (int)(i + 1u);
        }
    }
    return -1;
}

int elden_sscpack_readdir(EldenSscPackFs *fs, int dh, uint32_t *out_ino,
                          char *out_name, size_t name_cap, int *out_eof)
{
    if (!fs || dh < 1 || dh > (int)ELDEN_SSCPACK_MAX_OPEN_DIRS || !out_eof) return -1;
    EldenSscDirHandle *d = &fs->dirs[dh - 1];
    if (!d->used) return -1;

    /* Phase 0: pack.bin direct children NOT present in overlay (neither overridden nor tombstoned). */
    while (d->phase == 0u) {
        if (d->idx >= fs->entry_count) {
            d->phase = 1u;
            d->idx   = 0u;
            break;
        }
        uint32_t cur = d->idx++;
        const char *p = pack_entry_path(fs, cur);
        const char *child = direct_child_name(d->dir_path, p);
        if (!child) continue;
        if (overlay_find(fs, p) >= 0) continue; /* handled or hidden by overlay */

        size_t nlen = cstr_len(child);
        if (out_name && name_cap > 0u) {
            size_t copy_n = (nlen < name_cap - 1u) ? nlen : (name_cap - 1u);
            mem_copy(out_name, child, copy_n);
            out_name[copy_n] = '\0';
        }
        if (out_ino) *out_ino = cur + 1u;
        *out_eof = 0;
        return 0;
    }

    /* Phase 1: live (non-deleted) RAM overlay direct children. */
    while (d->phase == 1u) {
        if (d->idx >= ELDEN_SSCPACK_MAX_OVERLAY) {
            d->phase = 2u;
            break;
        }
        uint32_t cur = d->idx++;
        const EldenSscOverlayEntry *e = &fs->overlay[cur];
        if (!e->used || e->deleted) continue;
        const char *child = direct_child_name(d->dir_path, e->path);
        if (!child) continue;

        size_t nlen = cstr_len(child);
        if (out_name && name_cap > 0u) {
            size_t copy_n = (nlen < name_cap - 1u) ? nlen : (name_cap - 1u);
            mem_copy(out_name, child, copy_n);
            out_name[copy_n] = '\0';
        }
        if (out_ino) *out_ino = 0x10000u + cur + 1u;
        *out_eof = 0;
        return 0;
    }

    if (out_name && name_cap > 0u) out_name[0] = '\0';
    if (out_ino) *out_ino = 0u;
    *out_eof = 1;
    return 0;
}

int elden_sscpack_closedir(EldenSscPackFs *fs, int dh)
{
    if (!fs || dh < 1 || dh > (int)ELDEN_SSCPACK_MAX_OPEN_DIRS) return -1;
    if (!fs->dirs[dh - 1].used) return -1;
    mem_zero(&fs->dirs[dh - 1], sizeof(fs->dirs[dh - 1]));
    return 0;
}

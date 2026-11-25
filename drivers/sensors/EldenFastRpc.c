/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750 ADSP FastRPC GLINK wire engine + adsp_listener + remotectl + apps_std reverse-RPC server. */
#include "EldenFastRpc.h"

/* ---------------- freestanding helpers ---------------- */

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

static int cstr_cmp(const char *a, const char *b)
{
    size_t i = 0;
    while (a[i] && a[i] == b[i]) ++i;
    return (int)(uint8_t)a[i] - (int)(uint8_t)b[i];
}

static uint32_t align_up32(uint32_t v, uint32_t a)
{
    return (v + (a - 1u)) & ~(a - 1u);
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

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)(v & 0xffffffffu));
    put32(p + 4, (uint32_t)(v >> 32));
}

static void emit_log(EldenFastRpc *rpc, const EldenFastRpcLogEvent *ev)
{
    if (rpc && rpc->io.log_event && ev) rpc->io.log_event(rpc->io.ctx, ev);
}

static bool arg_is_cstr(const EldenFastRpcArg *a)
{
    if (!a || !a->ptr || a->len == 0u) return false;
    return ((const uint8_t *)a->ptr)[a->len - 1u] == 0u;
}

/* ---------------- RX response parser ---------------- */

int elden_fastrpc_parse_rsp(const uint8_t *data, uint32_t len, EldenFastRpcRsp *out, bool *out_is_final)
{
    if (!data || len < 16u || !out) return -1;
    mem_zero(out, sizeof(*out));
    out->ctx    = le64(data + 0);
    out->retval = (int32_t)le32(data + 8);
    out->flags  = le32(data + 12);
    if (len >= 24u) {
        out->early_wake_time = le32(data + 16);
        out->version         = le32(data + 20);
    }
    /* v1 (16 B) is always final; v2 (>= 24 B) bit 0 of flags indicates early-wakeup hint (not final). */
    bool final_rsp = (len < 24u) || ((out->flags & 1u) == 0u);
    if (out_is_final) *out_is_final = final_rsp;
    return 0;
}

/* ---------------- init & DMA invoke engine ---------------- */

int elden_fastrpc_init(EldenFastRpc *rpc, const EldenFastRpcTransport *io, EldenSscPackFs *fs,
                       uint8_t *dma_va, uint32_t dma_iova, uint32_t dma_size,
                       uint8_t *work_buf, uint32_t work_size)
{
    if (!rpc || !io || !io->send_msg || !io->wait_rsp || !io->barrier || !fs) return -22;
    if (!dma_va || (dma_iova & 4095u) || dma_size < 65536u) return -22;
    if (!work_buf || work_size < 65536u) return -22;

    mem_zero(rpc, sizeof(*rpc));
    rpc->io         = *io;
    rpc->fs         = fs;
    rpc->dma_va     = dma_va;
    rpc->dma_iova   = dma_iova;
    rpc->dma_size   = dma_size;
    rpc->work_buf    = work_buf;
    rpc->work_size   = work_size;
    rpc->next_ctxid  = 1u;
    rpc->prev_result = -1; /* matches hexagonrpcd listener.c initial result=0xffffffff */
    return 0;
}

static uint32_t fastrpc_meta_bytes(uint32_t nscalars)
{
    /* Exact Linux drivers/misc/fastrpc.c:fastrpc_get_meta_size():
     *   (sizeof(remote_buf)=16 + sizeof(invoke_buf)=8 + sizeof(phy_page)=16) * nscalars
     *   + sizeof(u64)*16 (fdlist) + sizeof(u32)*64 (crclist) + sizeof(u32) (poll) */
    return 40u * nscalars +
           8u * ELDEN_FASTRPC_MAX_FDLIST +
           4u * ELDEN_FASTRPC_MAX_CRCLIST +
           4u;
}

int elden_fastrpc_invoke(EldenFastRpc *rpc, int32_t client_id, uint32_t handle, uint32_t sc,
                         EldenFastRpcArg *args, uint32_t timeout_ms, int32_t *out_retval)
{
    if (!rpc || !rpc->dma_va) return -22;
    uint32_t n_in  = ELDEN_REMOTE_SCALARS_INBUFS(sc);
    uint32_t n_out = ELDEN_REMOTE_SCALARS_OUTBUFS(sc);
    uint32_t n_tot = n_in + n_out;
    if (n_tot > ELDEN_FASTRPC_MAX_ARGS || (n_tot > 0u && !args)) return -22;

    uint32_t meta_sz  = fastrpc_meta_bytes(n_tot);
    uint32_t data_off = align_up32(meta_sz, ELDEN_FASTRPC_ALIGN);
    if (data_off > rpc->dma_size) return -28;

    /* Zero the metadata region completely (rpra + list + pages + fdlist + crclist + poll). */
    mem_zero(rpc->dma_va, data_off);

    uint8_t *rpra_base  = rpc->dma_va;
    uint8_t *list_base  = rpra_base + 16u * n_tot;
    uint8_t *pages_base = list_base + 8u * n_tot;

    uint32_t arg_off[ELDEN_FASTRPC_MAX_ARGS];
    uint32_t cur_off = data_off;

    for (uint32_t i = 0u; i < n_tot; ++i) {
        uint32_t len = args[i].len;
        arg_off[i] = 0u;

        /* list[i] = { num = len ? 1 : 0, pgidx = i } */
        put32(list_base + 8u * i + 0u, len ? 1u : 0u);
        put32(list_base + 8u * i + 4u, i);

        /* rpra[i].len = len */
        put64(rpra_base + 16u * i + 8u, (uint64_t)len);

        if (len == 0u) {
            put64(rpra_base + 16u * i + 0u, 0ULL);
            put64(pages_base + 16u * i + 0u, 0ULL);
            put64(pages_base + 16u * i + 8u, 0ULL);
            continue;
        }

        cur_off = align_up32(cur_off, ELDEN_FASTRPC_ALIGN);
        if (len > rpc->dma_size || cur_off > rpc->dma_size - len) return -28;

        uint32_t arg_iova = rpc->dma_iova + cur_off;
        uint32_t pg_start = arg_iova & ~4095u;
        uint32_t pg_end   = (arg_iova + len - 1u) & ~4095u;
        uint64_t pg_size  = (uint64_t)(pg_end - pg_start) + 4096ULL;

        /* rpra[i].pv carries arg_iova (matching low 12-bit page offset); pages[i].addr carries (4ULL<<32) SID. */
        put64(rpra_base + 16u * i + 0u, (uint64_t)arg_iova);
        put64(pages_base + 16u * i + 0u, elden_fastrpc_dsp_addr(pg_start));
        put64(pages_base + 16u * i + 8u, pg_size);

        if (i < n_in) {
            if (!args[i].ptr) return -22;
            mem_copy(rpc->dma_va + cur_off, args[i].ptr, len);
        } else {
            mem_zero(rpc->dma_va + cur_off, len);
        }

        arg_off[i] = cur_off;
        cur_off += len;
    }

    uint32_t pkt_size = align_up32(cur_off, 4096u);
    if (pkt_size > rpc->dma_size) {
        pkt_size = align_up32(cur_off, ELDEN_FASTRPC_ALIGN);
        if (pkt_size > rpc->dma_size) return -28;
    }

    uint64_t ctxid = rpc->next_ctxid++;
    if (ctxid == 0u) ctxid = rpc->next_ctxid++;
    uint64_t msg_ctx = (ctxid << 4) | (uint64_t)ELDEN_FASTRPC_PD_SENSORS;

    uint8_t msg[40];
    put32(msg + 0,  (uint32_t)client_id);
    put32(msg + 4,  (uint32_t)ELDEN_FASTRPC_TID);
    put64(msg + 8,  msg_ctx);
    put32(msg + 16, handle);
    put32(msg + 20, sc);
    put64(msg + 24, elden_fastrpc_dsp_addr(rpc->dma_iova));
    put64(msg + 32, (uint64_t)pkt_size);

    rpc->io.barrier(rpc->io.ctx);
    int rc = rpc->io.send_msg(rpc->io.ctx, msg, sizeof(msg));
    if (rc != 0) return rc;
    rpc->invokes_sent++;

    int32_t retval = -1;
    rc = rpc->io.wait_rsp(rpc->io.ctx, msg_ctx, timeout_ms, &retval);
    if (rc != 0) return rc;

    rpc->io.barrier(rpc->io.ctx);
    for (uint32_t i = n_in; i < n_tot; ++i) {
        if (args[i].len > 0u && args[i].ptr) {
            mem_copy(args[i].ptr, rpc->dma_va + arg_off[i], args[i].len);
        }
    }
    if (out_retval) *out_retval = retval;
    return 0;
}

int elden_fastrpc_attach_sensors_pd(EldenFastRpc *rpc, uint32_t timeout_ms, int32_t *out_retval)
{
    if (!rpc) return -22;
    uint8_t cid_buf[4];
    put32(cid_buf, (uint32_t)ELDEN_FASTRPC_CLIENT_ID);
    EldenFastRpcArg args[1];
    args[0].ptr = cid_buf;
    args[0].len = sizeof(cid_buf);

    int32_t rv = -1;
    int rc = elden_fastrpc_invoke(rpc, 0, ELDEN_FASTRPC_INIT_HANDLE,
                                  ELDEN_FASTRPC_SCALARS(ELDEN_FASTRPC_RMID_INIT_ATTACH, 1u, 0u),
                                  args, timeout_ms, &rv);
    if (out_retval) *out_retval = rv;
    if (rc == 0 && rv == 0) rpc->attached = true;
    return rc;
}

int elden_fastrpc_register_default_listener(EldenFastRpc *rpc, uint32_t timeout_ms,
                                            uint32_t *out_hdl, int32_t *out_retval)
{
    if (!rpc) return -22;
    if (out_hdl) *out_hdl = 0u;
    if (out_retval) *out_retval = -1;

    /* 1. remotectl_open("adsp_default_listener"): handle=0, method=0, sc=SCALARS(0, 2, 2). */
    static const char kMod[] = "adsp_default_listener";
    uint8_t open_in0[8];
    put32(open_in0 + 0, (uint32_t)sizeof(kMod));
    put32(open_in0 + 4, 256u);
    uint8_t open_out0[8];
    uint8_t open_err[256];
    mem_zero(open_out0, sizeof(open_out0));
    mem_zero(open_err, sizeof(open_err));

    EldenFastRpcArg open_args[4];
    open_args[0].ptr = open_in0;
    open_args[0].len = sizeof(open_in0);
    open_args[1].ptr = (void *)kMod;
    open_args[1].len = (uint32_t)sizeof(kMod);
    open_args[2].ptr = open_out0;
    open_args[2].len = sizeof(open_out0);
    open_args[3].ptr = open_err;
    open_args[3].len = sizeof(open_err);

    int32_t rv = -1;
    int rc = elden_fastrpc_invoke(rpc, ELDEN_FASTRPC_CLIENT_ID, ELDEN_FASTRPC_HANDLE_REMOTECTL,
                                  ELDEN_FASTRPC_SCALARS(0u, 2u, 2u),
                                  open_args, timeout_ms, &rv);
    if (rc != 0 || rv != 0) {
        if (out_retval) *out_retval = rv;
        return rc != 0 ? rc : -5;
    }

    uint32_t hdl   = le32(open_out0 + 0);
    uint32_t dlerr = le32(open_out0 + 4);
    if (out_hdl) *out_hdl = hdl;
    if (dlerr != 0u) {
        if (out_retval) *out_retval = (int32_t)dlerr;
        return -5;
    }

    /* 2. adsp_default_listener_register(hdl): handle=hdl, method=0, sc=SCALARS(0, 0, 0). */
    int32_t reg_rv = -1;
    rc = elden_fastrpc_invoke(rpc, ELDEN_FASTRPC_CLIENT_ID, hdl,
                              ELDEN_FASTRPC_SCALARS(0u, 0u, 0u),
                              NULL, timeout_ms, &reg_rv);

    /* 3. remotectl_close(hdl): handle=0, method=1, sc=SCALARS(1, 1, 2) (best effort). */
    uint8_t close_in0[8];
    put32(close_in0 + 0, hdl);
    put32(close_in0 + 4, 0u);
    uint8_t close_out0[4];
    mem_zero(close_out0, sizeof(close_out0));
    EldenFastRpcArg close_args[3];
    close_args[0].ptr = close_in0;
    close_args[0].len = sizeof(close_in0);
    close_args[1].ptr = close_out0;
    close_args[1].len = sizeof(close_out0);
    close_args[2].ptr = NULL;
    close_args[2].len = 0u;
    int32_t close_rv = 0;
    (void)elden_fastrpc_invoke(rpc, ELDEN_FASTRPC_CLIENT_ID, ELDEN_FASTRPC_HANDLE_REMOTECTL,
                               ELDEN_FASTRPC_SCALARS(1u, 1u, 2u),
                               close_args, timeout_ms, &close_rv);

    if (out_retval) *out_retval = reg_rv;
    return rc;
}

int elden_fastrpc_listener_init2(EldenFastRpc *rpc, uint32_t timeout_ms, int32_t *out_retval)
{
    if (!rpc) return -22;
    return elden_fastrpc_invoke(rpc, ELDEN_FASTRPC_CLIENT_ID, ELDEN_FASTRPC_HANDLE_LISTENER,
                                ELDEN_FASTRPC_SCALARS(ELDEN_FASTRPC_LISTENER_INIT2, 0u, 0u),
                                NULL, timeout_ms, out_retval);
}

/* ---------------- reverse-RPC: remotectl (handle 0) ---------------- */

static int32_t handle_remotectl(EldenFastRpc *rpc, uint32_t method,
                                const EldenFastRpcArg *in_args, uint32_t n_in,
                                EldenFastRpcArg *out_args, uint32_t n_out)
{
    if (method == 0u) {
        /* open(in string name, rout handle h, rout string dlerr, rout u32 dlerr_len) */
        if (n_in < 2u || !arg_is_cstr(&in_args[1]) || n_out < 1u || out_args[0].len < 8u) {
            return ELDEN_AEE_EBADPARM;
        }
        const char *name = (const char *)in_args[1].ptr;
        int32_t res = -5; /* matches hexagonrpcd localctl.c unknown interface error */
        if (cstr_cmp(name, "apps_std") == 0) {
            put32((uint8_t *)out_args[0].ptr + 0u, ELDEN_FASTRPC_HANDLE_APPS_STD);
            put32((uint8_t *)out_args[0].ptr + 4u, 0u);
            rpc->remotectl_opens++;
            res = ELDEN_AEE_SUCCESS;
        } else {
            put32((uint8_t *)out_args[0].ptr + 0u, 0u);
            put32((uint8_t *)out_args[0].ptr + 4u, (uint32_t)-5);
        }
        EldenFastRpcLogEvent ev;
        mem_zero(&ev, sizeof(ev));
        ev.kind     = ELDEN_FRPC_LOG_REMOTECTL;
        ev.handle   = ELDEN_FASTRPC_HANDLE_REMOTECTL;
        ev.method   = method;
        ev.n_in     = n_in;
        ev.n_out    = n_out;
        ev.in0_len  = in_args[0].len;
        ev.out0_len = out_args[0].len;
        ev.result   = res;
        ev.text     = name;
        emit_log(rpc, &ev);
        return res;
    }
    if (method == 1u) {
        /* close(in handle h, rout string dlerr, rout u32 dlerr_len) */
        if (n_out >= 1u && out_args[0].len >= 4u) {
            put32((uint8_t *)out_args[0].ptr, 0u);
        }
        return ELDEN_AEE_SUCCESS;
    }
    return ELDEN_AEE_EUNSUPPORTED;
}

/* ---------------- reverse-RPC: apps_std (handle 1) ---------------- */

static int32_t handle_apps_std(EldenFastRpc *rpc, uint32_t method,
                               const EldenFastRpcArg *in_args, uint32_t n_in,
                               EldenFastRpcArg *out_args, uint32_t n_out)
{
    rpc->apps_std_calls++;

    /* Log first occurrence of each method ID + in[0].len / out[0].len for bring-up verification. */
    if (method < 64u && !(rpc->apps_std_logged_mask & (1ULL << method))) {
        rpc->apps_std_logged_mask |= (1ULL << method);
        EldenFastRpcLogEvent ev;
        mem_zero(&ev, sizeof(ev));
        ev.kind     = ELDEN_FRPC_LOG_METHOD_FIRST;
        ev.handle   = ELDEN_FASTRPC_HANDLE_APPS_STD;
        ev.method   = method;
        ev.n_in     = n_in;
        ev.n_out    = n_out;
        ev.in0_len  = (n_in > 0u)  ? in_args[0].len  : 0u;
        ev.out0_len = (n_out > 0u) ? out_args[0].len : 0u;
        emit_log(rpc, &ev);
    }

    EldenSscPackFs *fs = rpc->fs;
    int32_t res = ELDEN_AEE_EUNSUPPORTED;

    switch (method) {
    case 0u: { /* fopen(in name, in mode, rout u32 fd) */
        if (n_in < 3u || !arg_is_cstr(&in_args[1]) || !arg_is_cstr(&in_args[2]) ||
            n_out < 1u || out_args[0].len < 4u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        int fd = elden_sscpack_open(fs, (const char *)in_args[1].ptr, (const char *)in_args[2].ptr);
        if (fd < 0) {
            res = ELDEN_AEE_EFAILED;
            break;
        }
        put32((uint8_t *)out_args[0].ptr, (uint32_t)fd);
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 2u:   /* fflush(in u32 fd) */
    case 23u: { /* fsync(in u32 fd) */
        if (n_in < 1u || in_args[0].len < 4u) { res = ELDEN_AEE_EBADPARM; break; }
        uint32_t pos = 0u;
        res = (elden_sscpack_tell(fs, (int)le32((const uint8_t *)in_args[0].ptr), &pos) == 0)
                  ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    case 3u: { /* fclose(in u32 fd) */
        if (n_in < 1u || in_args[0].len < 4u) { res = ELDEN_AEE_EBADPARM; break; }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr);
        res = (elden_sscpack_close(fs, fd) == 0) ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    case 4u: { /* fread(in {fd, req_len}, rout {nread, bEOF}, rout buf) */
        if (n_in < 1u || in_args[0].len < 8u ||
            n_out < 2u || out_args[0].len < 8u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr + 0);
        uint32_t req = le32((const uint8_t *)in_args[0].ptr + 4);
        if (req > out_args[1].len) req = out_args[1].len;
        uint32_t nread = 0u;
        int eof = 0;
        if (elden_sscpack_read(fs, fd, out_args[1].ptr, req, &nread, &eof) != 0) {
            res = ELDEN_AEE_EFAILED;
            break;
        }
        put32((uint8_t *)out_args[0].ptr + 0, nread);
        put32((uint8_t *)out_args[0].ptr + 4, (uint32_t)(eof ? 1u : 0u));
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 5u: { /* fwrite(in {fd, len}, in buf, rout {nwritten, bEOF}) */
        if (n_in < 2u || in_args[0].len < 8u ||
            n_out < 1u || out_args[0].len < 8u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr + 0);
        uint32_t wlen = le32((const uint8_t *)in_args[0].ptr + 4);
        if (wlen > in_args[1].len) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        uint32_t nw = 0u;
        if (elden_sscpack_write(fs, fd, in_args[1].ptr, wlen, &nw) != 0) {
            res = ELDEN_AEE_EFAILED;
            break;
        }
        put32((uint8_t *)out_args[0].ptr + 0, nw);
        put32((uint8_t *)out_args[0].ptr + 4, 0u);
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 8u: { /* ftell(in fd, rout pos) */
        if (n_in < 1u || in_args[0].len < 4u || n_out < 1u || out_args[0].len < 4u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr);
        uint32_t pos = 0u;
        if (elden_sscpack_tell(fs, fd, &pos) != 0) {
            res = ELDEN_AEE_EFAILED;
            break;
        }
        if (out_args[0].len >= 8u) put64((uint8_t *)out_args[0].ptr, (uint64_t)pos);
        else put32((uint8_t *)out_args[0].ptr, pos);
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 9u: { /* fseek(in {fd, offset, whence}) */
        if (n_in < 1u || in_args[0].len < 12u) { res = ELDEN_AEE_EBADPARM; break; }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr + 0);
        int32_t off = (int32_t)le32((const uint8_t *)in_args[0].ptr + 4);
        uint32_t whence = le32((const uint8_t *)in_args[0].ptr + 8);
        res = (elden_sscpack_seek(fs, fd, off, whence) == 0) ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    case 10u: { /* rewind(in fd) */
        if (n_in < 1u || in_args[0].len < 4u) { res = ELDEN_AEE_EBADPARM; break; }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr);
        res = (elden_sscpack_rewind(fs, fd) == 0) ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    case 11u: { /* feof(in fd, rout bEOF) */
        if (n_in < 1u || in_args[0].len < 4u || n_out < 1u || out_args[0].len < 4u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr);
        int eof = 0;
        if (elden_sscpack_feof(fs, fd, &eof) != 0) { res = ELDEN_AEE_EFAILED; break; }
        put32((uint8_t *)out_args[0].ptr, (uint32_t)(eof ? 1u : 0u));
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 12u: { /* ferror(in fd, rout err) */
        if (n_in < 1u || in_args[0].len < 4u || n_out < 1u || out_args[0].len < 4u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr);
        int err = 0;
        if (elden_sscpack_ferror(fs, fd, &err) != 0) { res = ELDEN_AEE_EFAILED; break; }
        put32((uint8_t *)out_args[0].ptr, (uint32_t)(err ? 1u : 0u));
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 13u: { /* clearerr(in fd) */
        if (n_in < 1u || in_args[0].len < 4u) { res = ELDEN_AEE_EBADPARM; break; }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr);
        res = (elden_sscpack_clearerr(fs, fd) == 0) ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    case 14u: { /* fprint_str(in fd, in str) */
        if (n_in >= 2u && arg_is_cstr(&in_args[1])) {
            EldenFastRpcLogEvent ev;
            mem_zero(&ev, sizeof(ev));
            ev.kind   = ELDEN_FRPC_LOG_FPRINT_STR;
            ev.handle = ELDEN_FASTRPC_HANDLE_APPS_STD;
            ev.method = method;
            ev.text   = (const char *)in_args[1].ptr;
            emit_log(rpc, &ev);
        }
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 15u: { /* flen(in fd, rout u64 len) */
        if (n_in < 1u || in_args[0].len < 4u || n_out < 1u || out_args[0].len < 4u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr);
        uint64_t flen = 0u;
        if (elden_sscpack_len(fs, fd, &flen) != 0) { res = ELDEN_AEE_EFAILED; break; }
        if (out_args[0].len >= 8u) put64((uint8_t *)out_args[0].ptr, flen);
        else put32((uint8_t *)out_args[0].ptr, (uint32_t)flen);
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 16u: { /* getenv(in name, rout valLenReq, rout val) */
        if (n_in < 2u || !arg_is_cstr(&in_args[1]) || n_out < 1u || out_args[0].len < 4u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        char *val_dst = (n_out >= 2u) ? (char *)out_args[1].ptr : NULL;
        uint32_t val_cap = (n_out >= 2u) ? out_args[1].len : 0u;
        uint32_t req_len = 0u;
        if (elden_sscpack_getenv(fs, (const char *)in_args[1].ptr, val_dst, val_cap, &req_len) != 0) {
            res = ELDEN_AEE_ENOSUCH;
            break;
        }
        put32((uint8_t *)out_args[0].ptr, req_len);
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 19u: { /* fopen_with_env(in envvar, in delim, in name, in mode, rout fd) */
        if (n_in < 5u || !arg_is_cstr(&in_args[1]) || !arg_is_cstr(&in_args[3]) ||
            !arg_is_cstr(&in_args[4]) || n_out < 1u || out_args[0].len < 4u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        const char *delim = arg_is_cstr(&in_args[2]) ? (const char *)in_args[2].ptr : ";";
        int fd = elden_sscpack_open_with_env(fs,
                                             (const char *)in_args[1].ptr,
                                             delim,
                                             (const char *)in_args[3].ptr,
                                             (const char *)in_args[4].ptr);
        if (fd < 0) {
            res = ELDEN_AEE_EFAILED;
            break;
        }
        put32((uint8_t *)out_args[0].ptr, (uint32_t)fd);
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 20u: { /* fgets(in {fd, max_len}, rout bEOF, rout line) */
        if (n_in < 1u || in_args[0].len < 8u || n_out < 2u || out_args[0].len < 4u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr + 0);
        uint32_t cap = le32((const uint8_t *)in_args[0].ptr + 4);
        if (cap > out_args[1].len) cap = out_args[1].len;
        int eof = 0;
        if (elden_sscpack_fgets(fs, fd, (char *)out_args[1].ptr, cap, &eof) != 0) {
            res = ELDEN_AEE_EFAILED;
            break;
        }
        put32((uint8_t *)out_args[0].ptr, (uint32_t)(eof ? 1u : 0u));
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 22u: { /* fileExists(in path, rout exists) */
        if (n_in < 2u || !arg_is_cstr(&in_args[1]) || n_out < 1u || out_args[0].len < 1u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        int ex = elden_sscpack_exists(fs, (const char *)in_args[1].ptr);
        mem_zero(out_args[0].ptr, out_args[0].len);
        ((uint8_t *)out_args[0].ptr)[0] = ex ? 1u : 0u;
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 24u: { /* fremove(in path) */
        if (n_in < 2u || !arg_is_cstr(&in_args[1])) { res = ELDEN_AEE_EBADPARM; break; }
        res = (elden_sscpack_remove(fs, (const char *)in_args[1].ptr) == 0)
                  ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    case 26u: { /* opendir(in path, rout apps_std_DIR {u64 handle}) */
        if (n_in < 2u || !arg_is_cstr(&in_args[1]) || n_out < 1u || out_args[0].len < 4u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        int dh = elden_sscpack_opendir(fs, (const char *)in_args[1].ptr);
        if (dh < 0) { res = ELDEN_AEE_EFAILED; break; }
        if (out_args[0].len >= 8u) put64((uint8_t *)out_args[0].ptr, (uint64_t)(uint32_t)dh);
        else put32((uint8_t *)out_args[0].ptr, (uint32_t)dh);
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 27u: { /* closedir(in apps_std_DIR) */
        if (n_in < 1u || in_args[0].len < 4u) { res = ELDEN_AEE_EBADPARM; break; }
        uint64_t h = (in_args[0].len >= 8u) ? le64((const uint8_t *)in_args[0].ptr)
                                            : (uint64_t)le32((const uint8_t *)in_args[0].ptr);
        res = (elden_sscpack_closedir(fs, (int)h) == 0) ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    case 28u: { /* readdir(in apps_std_DIR, rout apps_std_DIRENT {s32 ino, char name[255], pad} + s32 bEOF) */
        if (n_in < 1u || in_args[0].len < 4u || n_out < 1u || out_args[0].len < 264u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        uint64_t h = (in_args[0].len >= 8u) ? le64((const uint8_t *)in_args[0].ptr)
                                            : (uint64_t)le32((const uint8_t *)in_args[0].ptr);
        uint32_t ino = 0u;
        int eof = 0;
        uint8_t *ob = (uint8_t *)out_args[0].ptr;
        mem_zero(ob, out_args[0].len);
        if (elden_sscpack_readdir(fs, (int)h, &ino, (char *)(ob + 4u), 255u, &eof) != 0) {
            res = ELDEN_AEE_EFAILED;
            break;
        }
        put32(ob + 0u, ino);
        put32(ob + 260u, (uint32_t)(eof ? 1u : 0u));
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 29u: { /* mkdir(in path, in mode) */
        if (n_in < 2u || !arg_is_cstr(&in_args[1])) { res = ELDEN_AEE_EBADPARM; break; }
        res = (elden_sscpack_mkdir(fs, (const char *)in_args[1].ptr) == 0)
                  ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    case 30u: { /* rmdir(in path) */
        if (n_in < 2u || !arg_is_cstr(&in_args[1])) { res = ELDEN_AEE_EBADPARM; break; }
        res = (elden_sscpack_rmdir(fs, (const char *)in_args[1].ptr) == 0)
                  ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    case 31u: { /* stat(in path, rout apps_std_STAT (96 B)) */
        if (n_in < 2u || !arg_is_cstr(&in_args[1]) || n_out < 1u || out_args[0].len < 96u) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        EldenSscStat st;
        if (elden_sscpack_stat(fs, (const char *)in_args[1].ptr, &st) != 0) {
            res = ELDEN_AEE_EFAILED;
            break;
        }
        /* Exact Qualcomm apps_std_STAT layout (96 bytes):
         * +0x00 u64 tsz, +0x08 u64 dev, +0x10 u64 ino,
         * +0x18 u32 mode, +0x1c u32 nlink, +0x20 u64 rdev, +0x28 u64 size,
         * +0x30..+0x5f atime/atimensec/mtime/mtimensec/ctime/ctimensec (6 x i64). */
        uint8_t *ob = (uint8_t *)out_args[0].ptr;
        mem_zero(ob, out_args[0].len);
        uint32_t mode = st.is_dir ? (0040000u | 0755u) : (0100000u | 0644u);
        put64(ob + 0x00u, 0ULL); /* matches hexagonrpcd apps_std_stat: first_out->tsz = 0 */
        put64(ob + 0x08u, 1ULL);
        put64(ob + 0x10u, (uint64_t)st.ino);
        put32(ob + 0x18u, mode);
        put32(ob + 0x1cu, 1u);
        put64(ob + 0x20u, 0ULL);
        put64(ob + 0x28u, st.size);
        res = ELDEN_AEE_SUCCESS;
        break;
    }

    case 32u: { /* ftrunc(in {fd, offset}) */
        if (n_in < 1u || in_args[0].len < 8u) { res = ELDEN_AEE_EBADPARM; break; }
        int fd = (int)le32((const uint8_t *)in_args[0].ptr + 0);
        int32_t off = (int32_t)le32((const uint8_t *)in_args[0].ptr + 4);
        if (off < 0) { res = ELDEN_AEE_EBADPARM; break; }
        res = (elden_sscpack_trunc(fs, fd, (uint32_t)off) == 0)
                  ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    case 33u: { /* frename(in oldpath, in newpath) */
        if (n_in < 3u || !arg_is_cstr(&in_args[1]) || !arg_is_cstr(&in_args[2])) {
            res = ELDEN_AEE_EBADPARM;
            break;
        }
        res = (elden_sscpack_rename(fs, (const char *)in_args[1].ptr, (const char *)in_args[2].ptr) == 0)
                  ? ELDEN_AEE_SUCCESS : ELDEN_AEE_EFAILED;
        break;
    }

    default:
        res = ELDEN_AEE_EUNSUPPORTED;
        break;
    }

    if (res != ELDEN_AEE_SUCCESS) {
        rpc->apps_std_errors++;
        /* Emit diagnostic event with failing path/name for bring-up visibility (rate-limited by caller). */
        const char *fail_text = NULL;
        if ((method == 0u || method == 16u || method == 22u || method == 24u ||
             method == 26u || method == 29u || method == 30u || method == 31u || method == 33u) &&
            n_in >= 2u && arg_is_cstr(&in_args[1])) {
            fail_text = (const char *)in_args[1].ptr;
        } else if (method == 19u && n_in >= 4u && arg_is_cstr(&in_args[3])) {
            fail_text = (const char *)in_args[3].ptr;
        }
        EldenFastRpcLogEvent ev;
        mem_zero(&ev, sizeof(ev));
        ev.kind     = ELDEN_FRPC_LOG_ERROR;
        ev.handle   = ELDEN_FASTRPC_HANDLE_APPS_STD;
        ev.method   = method;
        ev.n_in     = n_in;
        ev.n_out    = n_out;
        ev.in0_len  = (n_in > 0u) ? in_args[0].len : 0u;
        ev.out0_len = (n_out > 0u) ? out_args[0].len : 0u;
        ev.result   = res;
        ev.text     = fail_text;
        emit_log(rpc, &ev);
    }
    return res;
}

/* ---------------- adsp_listener loop ---------------- */

int elden_fastrpc_listener_step(EldenFastRpc *rpc, uint32_t timeout_ms)
{
    if (!rpc || !rpc->work_buf || rpc->stop_flag) return -1;

    /* Partition work_buf cleanly into 3 non-overlapping regions:
     *   inbufs   : [0 .. cap)          (1/3 of work_buf, 8-byte aligned)
     *   out_pool : [cap .. 2*cap)      (1/3 of work_buf, 8-byte aligned)
     *   prevbufs : [2*cap .. 3*cap)    (1/3 of work_buf, 8-byte aligned) */
    uint32_t part_cap = (rpc->work_size / 3u) & ~7u;
    uint8_t *inbufs   = rpc->work_buf;
    uint8_t *out_pool = rpc->work_buf + part_cap;
    uint8_t *prevbufs = rpc->work_buf + 2u * part_cap;

    uint32_t init_in_max = (part_cap < ELDEN_FASTRPC_INIT_INBUFS_MAX)
                               ? part_cap : ELDEN_FASTRPC_INIT_INBUFS_MAX;

    /* Mandatory rule (tb322fc.patch:742): if prev_result != 0, force prevbufsLen = 0! */
    uint32_t send_prev_len = (rpc->prev_result != 0) ? 0u : rpc->prev_bufs_len;
    if (send_prev_len > part_cap) send_prev_len = 0u;

    uint8_t next_in0[16];
    put32(next_in0 + 0,  rpc->prev_ctx);
    put32(next_in0 + 4,  (uint32_t)rpc->prev_result);
    put32(next_in0 + 8,  send_prev_len);
    put32(next_in0 + 12, init_in_max);

    uint8_t next_out0[16];
    mem_zero(next_out0, sizeof(next_out0));

    EldenFastRpcArg next_args[4];
    next_args[0].ptr = next_in0;
    next_args[0].len = sizeof(next_in0);
    next_args[1].ptr = send_prev_len ? prevbufs : NULL;
    next_args[1].len = send_prev_len;
    next_args[2].ptr = next_out0;
    next_args[2].len = sizeof(next_out0);
    next_args[3].ptr = inbufs;
    next_args[3].len = init_in_max;

    int32_t rv = -1;
    int rc = elden_fastrpc_invoke(rpc, ELDEN_FASTRPC_CLIENT_ID, ELDEN_FASTRPC_HANDLE_LISTENER,
                                  ELDEN_FASTRPC_SCALARS(ELDEN_FASTRPC_LISTENER_NEXT2, 2u, 2u),
                                  next_args, timeout_ms, &rv);
    if (rc != 0) return rc;

    if (rv != 0) {
        /* On first call, some firmware expects adsp_listener_init2 (method 3) before next2. */
        if (rpc->listener_calls == 0u && !rpc->listener_init2_tried) {
            rpc->listener_init2_tried = true;
            int32_t init_rv = -1;
            int irc = elden_fastrpc_listener_init2(rpc, timeout_ms, &init_rv);
            if (irc == 0 && init_rv == 0) {
                rpc->prev_ctx      = 0u;
                rpc->prev_result   = 0;
                rpc->prev_bufs_len = 0u;
                return 0; /* retry next2 on next step */
            }
        }
        return -5;
    }

    rpc->listener_calls++;
    uint32_t rctx       = le32(next_out0 + 0);
    uint32_t rhandle    = le32(next_out0 + 4);
    uint32_t rsc        = le32(next_out0 + 8);
    uint32_t inbufs_req = le32(next_out0 + 12);

    /* Large-input continuation via adsp_listener_get_in_bufs2 (method 5). */
    if (inbufs_req > init_in_max) {
        if (inbufs_req > part_cap) {
            rpc->prev_ctx      = rctx;
            rpc->prev_result   = ELDEN_AEE_ENOMEMORY;
            rpc->prev_bufs_len = 0u;
            return 0;
        }
        uint32_t rem = inbufs_req - init_in_max;
        uint8_t get_in0[12];
        put32(get_in0 + 0, rctx);
        put32(get_in0 + 4, init_in_max);
        put32(get_in0 + 8, rem);

        uint8_t get_out0[4];
        mem_zero(get_out0, sizeof(get_out0));

        EldenFastRpcArg get_args[3];
        get_args[0].ptr = get_in0;
        get_args[0].len = sizeof(get_in0);
        get_args[1].ptr = get_out0;
        get_args[1].len = sizeof(get_out0);
        get_args[2].ptr = inbufs + init_in_max;
        get_args[2].len = rem;

        int32_t grv = -1;
        int grc = elden_fastrpc_invoke(rpc, ELDEN_FASTRPC_CLIENT_ID, ELDEN_FASTRPC_HANDLE_LISTENER,
                                       ELDEN_FASTRPC_SCALARS(ELDEN_FASTRPC_LISTENER_GET_IN_BUFS2, 1u, 2u),
                                       get_args, timeout_ms, &grv);
        rpc->get_in_bufs2_calls++;
        if (grc != 0 || grv != 0 || le32(get_out0) != inbufs_req) {
            rpc->prev_ctx      = rctx;
            rpc->prev_result   = ELDEN_AEE_EFAILED;
            rpc->prev_bufs_len = 0u;
            return 0;
        }
    }

    /* Unpack DSP -> HLOS inbufs with mandatory 8-byte alignment (exact hexagonrpcd iobuffer.c wire format:
     * inbufs carries ONLY the n_in input buffers; output buffer sizes come from the method IDL + prim_in!). */
    uint32_t method = ELDEN_REMOTE_SCALARS_METHOD(rsc);
    uint32_t n_in   = ELDEN_REMOTE_SCALARS_INBUFS(rsc);
    uint32_t n_out  = ELDEN_REMOTE_SCALARS_OUTBUFS(rsc);

    EldenFastRpcArg in_args[ELDEN_FASTRPC_MAX_ARGS];
    EldenFastRpcArg out_args[ELDEN_FASTRPC_MAX_ARGS];
    mem_zero(in_args, sizeof(in_args));
    mem_zero(out_args, sizeof(out_args));

    int32_t rpc_res = ELDEN_AEE_SUCCESS;
    if ((rsc & 0xffu) != 0u || n_in > ELDEN_FASTRPC_MAX_ARGS || n_out > ELDEN_FASTRPC_MAX_ARGS) {
        rpc_res = ELDEN_AEE_EBADPARM;
    } else {
        uint32_t cur = 0u;
        for (uint32_t i = 0u; i < n_in; ++i) {
            if (cur + 4u > inbufs_req) { rpc_res = ELDEN_AEE_EBADPARM; break; }
            uint32_t blen = le32(inbufs + cur);
            cur += 4u;
            if (blen > 0u) {
                cur = align_up32(cur, 8u);
                if (blen > inbufs_req || cur > inbufs_req - blen) {
                    rpc_res = ELDEN_AEE_EBADPARM;
                    break;
                }
                in_args[i].ptr = inbufs + cur;
                in_args[i].len = blen;
                cur += blen;
            }
        }
    }

    /* Extended method ID (hexagonrpcd listener.c:95-104): when sc method == 31, the real uint32 method
     * sits at the start of in_args[0] (prim_in), shifting the method's prim_in fields by +4 bytes! */
    if (rpc_res == ELDEN_AEE_SUCCESS && method == 31u) {
        if (n_in == 0u || in_args[0].len < 4u || !in_args[0].ptr) {
            rpc_res = ELDEN_AEE_EBADPARM;
        } else {
            method = le32((const uint8_t *)in_args[0].ptr);
            in_args[0].ptr = (uint8_t *)in_args[0].ptr + 4u;
            in_args[0].len -= 4u;
        }
    }

    /* Determine output buffer sizes from (rhandle, method, in_args[0]) matching hexagonrpcd alloc_outbufs4(). */
    if (rpc_res == ELDEN_AEE_SUCCESS && n_out > 0u) {
        uint32_t out_lens[ELDEN_FASTRPC_MAX_ARGS];
        mem_zero(out_lens, sizeof(out_lens));
        uint32_t exp_out = 0u;
        bool known_sig = true;

        if (rhandle == ELDEN_FASTRPC_HANDLE_REMOTECTL) {
            if (method == 0u) { /* open(in name, rout h, rout err[], rout err_len) */
                if (n_in < 1u || in_args[0].len < 8u) rpc_res = ELDEN_AEE_EBADPARM;
                else {
                    exp_out = 2u;
                    out_lens[0] = 8u;
                    out_lens[1] = le32((const uint8_t *)in_args[0].ptr + 4u);
                }
            } else if (method == 1u) { /* close(in h, rout err[], rout err_len) */
                if (n_in < 1u || in_args[0].len < 8u) rpc_res = ELDEN_AEE_EBADPARM;
                else {
                    exp_out = 2u;
                    out_lens[0] = 4u;
                    out_lens[1] = le32((const uint8_t *)in_args[0].ptr + 4u);
                }
            } else {
                known_sig = false;
            }
        } else if (rhandle == ELDEN_FASTRPC_HANDLE_APPS_STD) {
            switch (method) {
            case 0u:  /* fopen -> rout u32 fd */
            case 8u:  /* ftell -> rout i32 pos */
            case 11u: /* feof  -> rout i32 bEOF */
            case 12u: /* ferror -> rout i32 err */
            case 19u: /* fopen_with_env -> rout u32 fd */
                exp_out = 1u; out_lens[0] = 4u;
                break;
            case 4u:  /* fread -> rout {nread, bEOF}, rout buf[req_len] */
                if (n_in < 1u || in_args[0].len < 8u) rpc_res = ELDEN_AEE_EBADPARM;
                else {
                    exp_out = 2u;
                    out_lens[0] = 8u;
                    out_lens[1] = le32((const uint8_t *)in_args[0].ptr + 4u);
                }
                break;
            case 5u:  /* fwrite -> rout {nwritten, bEOF} */
            case 15u: /* flen   -> rout u64 len */
            case 26u: /* opendir -> rout u64 dir */
                exp_out = 1u; out_lens[0] = 8u;
                break;
            case 16u: /* getenv -> rout u32 valLenReq, rout val[valLen] */
            case 20u: /* fgets  -> rout i32 bEOF, rout line[maxLen] */
                if (n_in < 1u || in_args[0].len < 8u) rpc_res = ELDEN_AEE_EBADPARM;
                else {
                    exp_out = 2u;
                    out_lens[0] = 4u;
                    out_lens[1] = le32((const uint8_t *)in_args[0].ptr + 4u);
                }
                break;
            case 22u: /* fileExists -> rout u8 exists */
                exp_out = 1u; out_lens[0] = 1u;
                break;
            case 28u: /* readdir -> rout {u32 ino, char name[255], pad, u32 bEOF} (264 B) */
                exp_out = 1u; out_lens[0] = 264u;
                break;
            case 31u: /* stat -> rout apps_std_STAT (96 B) */
                exp_out = 1u; out_lens[0] = 96u;
                break;
            default:
                known_sig = false;
                break;
            }
        } else {
            known_sig = false;
        }

        if (rpc_res == ELDEN_AEE_SUCCESS && !known_sig) {
            rpc_res = ELDEN_AEE_EUNSUPPORTED;
        } else if (rpc_res == ELDEN_AEE_SUCCESS && n_out != exp_out) {
            /* Tolerate callers that omit empty trailing outbuf (e.g. n_out==1 for remotectl open without dlerr) */
            if (!(rhandle == ELDEN_FASTRPC_HANDLE_REMOTECTL && method == 0u && n_out == 1u)) {
                rpc_res = ELDEN_AEE_EBADPARM;
            }
        }

        uint32_t out_cur = 0u;
        for (uint32_t j = 0u; rpc_res == ELDEN_AEE_SUCCESS && j < n_out; ++j) {
            uint32_t olen = out_lens[j];
            if (olen > 0u) {
                out_cur = align_up32(out_cur, 8u);
                if (olen > part_cap || out_cur > part_cap - olen) {
                    rpc_res = ELDEN_AEE_ENOMEMORY;
                    break;
                }
                mem_zero(out_pool + out_cur, olen);
                out_args[j].ptr = out_pool + out_cur;
                out_args[j].len = olen;
                out_cur += olen;
            }
        }
    }

    /* Dispatch handler (error-continuation rule: never abort listener loop on RPC error!). */
    if (rpc_res == ELDEN_AEE_SUCCESS) {
        if (rhandle == ELDEN_FASTRPC_HANDLE_REMOTECTL) {
            rpc_res = handle_remotectl(rpc, method, in_args, n_in, out_args, n_out);
        } else if (rhandle == ELDEN_FASTRPC_HANDLE_APPS_STD) {
            rpc_res = handle_apps_std(rpc, method, in_args, n_in, out_args, n_out);
        } else {
            rpc_res = ELDEN_AEE_EUNSUPPORTED;
        }
    } else {
        EldenFastRpcLogEvent ev;
        mem_zero(&ev, sizeof(ev));
        ev.kind     = ELDEN_FRPC_LOG_ERROR;
        ev.handle   = rhandle;
        ev.method   = method;
        ev.n_in     = n_in;
        ev.n_out    = n_out;
        ev.in0_len  = (n_in > 0u) ? in_args[0].len : 0u;
        ev.out0_len = inbufs_req;
        ev.result   = rpc_res;
        emit_log(rpc, &ev);
    }

    /* Pack HLOS -> DSP prevbufs with mandatory 8-byte alignment (only when rpc_res == 0). */
    uint32_t packed_len = 0u;
    if (rpc_res == ELDEN_AEE_SUCCESS) {
        uint32_t cur = 0u;
        for (uint32_t j = 0u; j < n_out; ++j) {
            if (cur + 4u > part_cap) { rpc_res = ELDEN_AEE_ENOMEMORY; break; }
            put32(prevbufs + cur, out_args[j].len);
            cur += 4u;
            if (out_args[j].len > 0u) {
                uint32_t aligned = align_up32(cur, 8u);
                if (aligned > part_cap || out_args[j].len > part_cap - aligned) {
                    rpc_res = ELDEN_AEE_ENOMEMORY;
                    break;
                }
                if (aligned > cur) mem_zero(prevbufs + cur, aligned - cur);
                mem_copy(prevbufs + aligned, out_args[j].ptr, out_args[j].len);
                cur = aligned + out_args[j].len;
            }
        }
        packed_len = (rpc_res == ELDEN_AEE_SUCCESS) ? cur : 0u;
    }

    rpc->prev_ctx      = rctx;
    rpc->prev_result   = rpc_res;
    rpc->prev_bufs_len = packed_len;
    return 0;
}

int elden_fastrpc_listener_run(EldenFastRpc *rpc, uint32_t step_timeout_ms)
{
    if (!rpc) return -22;
    while (!rpc->stop_flag) {
        int rc = elden_fastrpc_listener_step(rpc, step_timeout_ms);
        if (rc != 0) return rc;
    }
    return 0;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750 ADSP FastRPC GLINK wire engine + adsp_listener + remotectl + apps_std reverse-RPC server.
 * Pure C11, -mgeneral-regs-only, zero libc/XNU dependencies. */
#ifndef ELDEN_FAST_RPC_H
#define ELDEN_FAST_RPC_H

#include "EldenSscPackFs.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SM8750 compute-cb@4 SID address encoding (sid_pos = 32, FASTRPC_CB_SID = 4). */
#define ELDEN_FASTRPC_CB_SID                4u
#define ELDEN_FASTRPC_SID_POS               32u

/* Static handles & method IDs (drivers/misc/fastrpc.c). */
#define ELDEN_FASTRPC_INIT_HANDLE           1u
#define ELDEN_FASTRPC_HANDLE_LISTENER       3u
#define ELDEN_FASTRPC_RMID_INIT_ATTACH      0u
#define ELDEN_FASTRPC_PD_SENSORS            2u
#define ELDEN_FASTRPC_CLIENT_ID             1000
#define ELDEN_FASTRPC_TID                   1000

#define ELDEN_FASTRPC_LISTENER_INIT2        3u
#define ELDEN_FASTRPC_LISTENER_NEXT2        4u
#define ELDEN_FASTRPC_LISTENER_GET_IN_BUFS2 5u

#define ELDEN_FASTRPC_HANDLE_REMOTECTL      0u
#define ELDEN_FASTRPC_HANDLE_APPS_STD       1u

#define ELDEN_FASTRPC_ALIGN                 128u
#define ELDEN_FASTRPC_MAX_FDLIST            16u
#define ELDEN_FASTRPC_MAX_CRCLIST           64u
#define ELDEN_FASTRPC_MAX_ARGS              16u
#define ELDEN_FASTRPC_INIT_INBUFS_MAX       16384u

/* Standard AEE error codes used by Hexagon FastRPC. */
#define ELDEN_AEE_SUCCESS                   0
#define ELDEN_AEE_EFAILED                   1
#define ELDEN_AEE_ENOMEMORY                 2
#define ELDEN_AEE_EBADPARM                  14
#define ELDEN_AEE_EUNSUPPORTED              20
#define ELDEN_AEE_ENOSUCH                   39

#define ELDEN_FASTRPC_BUILD_SCALARS(attr, method, in, out, oin, oout) \
    ((((uint32_t)(attr) & 0x7u) << 29) |                              \
     (((uint32_t)(method) & 0x1fu) << 24) |                           \
     (((uint32_t)(in) & 0xffu) << 16) |                               \
     (((uint32_t)(out) & 0xffu) << 8) |                               \
     (((uint32_t)(oin) & 0xfu) << 4) |                                \
     ((uint32_t)(oout) & 0xfu))

#define ELDEN_FASTRPC_SCALARS(method, in, out) \
    ELDEN_FASTRPC_BUILD_SCALARS(0u, (method), (in), (out), 0u, 0u)

#define ELDEN_REMOTE_SCALARS_METHOD(sc)  (((uint32_t)(sc) >> 24) & 0x1fu)
#define ELDEN_REMOTE_SCALARS_INBUFS(sc)  (((uint32_t)(sc) >> 16) & 0xffu)
#define ELDEN_REMOTE_SCALARS_OUTBUFS(sc) (((uint32_t)(sc) >> 8)  & 0xffu)

static inline uint64_t elden_fastrpc_dsp_addr(uint32_t iova32)
{
    return ((uint64_t)(ELDEN_FASTRPC_CB_SID & 0xfu) << ELDEN_FASTRPC_SID_POS) | (uint64_t)iova32;
}

/* GLINK TX packet (40 bytes). */
typedef struct {
    int32_t  client_id;
    int32_t  tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
} EldenFastRpcMsg;

/* GLINK RX packet (16 B v1 or 24 B v2). */
typedef struct {
    uint64_t ctx;
    int32_t  retval;
    uint32_t flags;
    uint32_t early_wake_time;
    uint32_t version;
} EldenFastRpcRsp;

/* DMA metadata structures. */
typedef struct {
    uint64_t pv;
    uint64_t len;
} EldenFastRpcRemoteBuf;

typedef struct {
    uint32_t num;
    uint32_t pgidx;
} EldenFastRpcInvokeBuf;

typedef struct {
    uint64_t addr;
    uint64_t size;
} EldenFastRpcPhyPage;

typedef struct {
    void    *ptr;
    uint32_t len;
} EldenFastRpcArg;

/* Diagnostic log event emitted on first occurrence of each apps_std method, remotectl open, or fprint_str. */
enum {
    ELDEN_FRPC_LOG_METHOD_FIRST = 1,
    ELDEN_FRPC_LOG_REMOTECTL    = 2,
    ELDEN_FRPC_LOG_FPRINT_STR   = 3,
    ELDEN_FRPC_LOG_ERROR        = 4,
};

typedef struct {
    uint32_t kind;
    uint32_t handle;
    uint32_t method;
    uint32_t n_in;
    uint32_t n_out;
    uint32_t in0_len;
    uint32_t out0_len;
    int32_t  result;
    const char *text;
} EldenFastRpcLogEvent;

typedef struct {
    void *ctx;
    int  (*send_msg)(void *ctx, const uint8_t *msg_bytes, uint32_t len);
    int  (*wait_rsp)(void *ctx, uint64_t want_ctx, uint32_t timeout_ms, int32_t *out_retval);
    void (*barrier)(void *ctx);
    void (*log_event)(void *ctx, const EldenFastRpcLogEvent *ev);
} EldenFastRpcTransport;

typedef struct {
    EldenFastRpcTransport io;
    EldenSscPackFs       *fs;

    /* DMA invoke buffer inside APPS SMMU CB82 IOVA arena (WC mapped on CPU). */
    uint8_t *dma_va;
    uint32_t dma_iova;
    uint32_t dma_size;

    /* Normal cacheable CPU work buffer (split into inbufs / out_scratch / prevbufs). */
    uint8_t *work_buf;
    uint32_t work_size;

    uint64_t next_ctxid;
    uint64_t apps_std_logged_mask;

    /* Listener loop state. */
    uint32_t prev_ctx;
    int32_t  prev_result;
    uint32_t prev_bufs_len;
    bool     attached;
    bool     listener_init2_tried;
    volatile uint32_t stop_flag;

    /* Counters for bring-up telemetry. */
    uint32_t invokes_sent;
    uint32_t listener_calls;
    uint32_t get_in_bufs2_calls;
    uint32_t apps_std_calls;
    uint32_t apps_std_errors;
    uint32_t remotectl_opens;
} EldenFastRpc;

/* Parse an incoming GLINK RX message (16 B v1 or >= 24 B v2).
 * Sets *out_is_final = true when the response completes the invoke (v1, or v2 with (flags & 1) == 0).
 * Returns 0 on valid packet, -1 if truncated/bad. */
int elden_fastrpc_parse_rsp(const uint8_t *data, uint32_t len, EldenFastRpcRsp *out, bool *out_is_final);

/* Initialize FastRPC engine (requires dma_size >= 64 KiB, dma_iova 4K-aligned, work_size >= 64 KiB). */
int elden_fastrpc_init(EldenFastRpc *rpc, const EldenFastRpcTransport *io, EldenSscPackFs *fs,
                       uint8_t *dma_va, uint32_t dma_iova, uint32_t dma_size,
                       uint8_t *work_buf, uint32_t work_size);

/* Generic synchronous FastRPC invoke (builds DMA metadata, calls barrier + send_msg + wait_rsp + barrier). */
int elden_fastrpc_invoke(EldenFastRpc *rpc, int32_t client_id, uint32_t handle, uint32_t sc,
                         EldenFastRpcArg *args, uint32_t timeout_ms, int32_t *out_retval);

/* Attach to SENSORS_PD (handle=1, method=0, PD=2, client_id=1000). */
int elden_fastrpc_attach_sensors_pd(EldenFastRpc *rpc, uint32_t timeout_ms, int32_t *out_retval);

/* Register default reverse-RPC listener with DSP (hexagonrpcd rpcd.c:register_fastrpc_listener):
 * remotectl_open("adsp_default_listener") -> adsp_default_listener_register(hdl) -> remotectl_close(hdl). */
int elden_fastrpc_register_default_listener(EldenFastRpc *rpc, uint32_t timeout_ms,
                                            uint32_t *out_hdl, int32_t *out_retval);

/* Mandatory adsp_listener_init2 (handle=3, method=3) called before the next2 loop. */
int elden_fastrpc_listener_init2(EldenFastRpc *rpc, uint32_t timeout_ms, int32_t *out_retval);

/* Execute one blocking iteration of adsp_listener_next2 (+ get_in_bufs2 if needed) and dispatch reverse-RPC.
 * Returns 0 to keep looping, negative on transport error / stop requested. */
int elden_fastrpc_listener_step(EldenFastRpc *rpc, uint32_t timeout_ms);

/* Run the blocking reverse-RPC listener loop until rpc->stop_flag is set or fatal transport error. */
int elden_fastrpc_listener_run(EldenFastRpc *rpc, uint32_t step_timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_FAST_RPC_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for EldenSensorsSmmu and EldenFastRpc (against real TB322FC pack.bin). */
#include "EldenSensorsSmmu.h"
#include "EldenFastRpc.h"
#include "EldenSscPackFs.h"
#include "EldenSensorService.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *host_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n); }
static void host_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* ==================== Part 1: APPS SMMU Mock & Unit Tests ==================== */

typedef struct {
    uint8_t *regs; /* 1 MiB mock MMIO space */
    uint32_t writes;
    uint32_t dcache_flushes;
    uint32_t s2cr_before_smr_ok;
    uint32_t smr_writes;
    uint8_t  s2cr_written[ELDEN_SNS_SMMU_MAX_SMRG];
} MockSmmu;

static uint32_t mock_rd32(void *ctx, uint32_t off)
{
    MockSmmu *m = (MockSmmu *)ctx;
    assert(off + 4u <= ELDEN_SNS_SMMU_BYTES);
    uint32_t v = 0;
    memcpy(&v, m->regs + off, 4u);
    return v;
}

static uint64_t mock_rd64(void *ctx, uint32_t off)
{
    MockSmmu *m = (MockSmmu *)ctx;
    assert(off + 8u <= ELDEN_SNS_SMMU_BYTES);
    uint64_t v = 0;
    memcpy(&v, m->regs + off, 8u);
    return v;
}

static void mock_wr32(void *ctx, uint32_t off, uint32_t v)
{
    MockSmmu *m = (MockSmmu *)ctx;
    assert(off + 4u <= ELDEN_SNS_SMMU_BYTES);
    m->writes++;
    if (off >= 0x0c00u && off < 0x0c00u + 4u * ELDEN_SNS_SMMU_MAX_SMRG) {
        uint32_t slot = (off - 0x0c00u) / 4u;
        m->s2cr_written[slot] = 1u;
    }
    if (off >= 0x0800u && off < 0x0800u + 4u * ELDEN_SNS_SMMU_MAX_SMRG) {
        uint32_t slot = (off - 0x0800u) / 4u;
        m->smr_writes++;
        /* Verify S2CR was already programmed BEFORE SMR! */
        if (m->s2cr_written[slot]) m->s2cr_before_smr_ok++;
    }
    /* Emulate Qualcomm MMU-500 quirks: FSR W1C, TLBSTATUS always 0, TCR2 TBI bits can read 1. */
    if ((off & 0xfffu) == ELDEN_SMMU_CB_FSR && off >= 0x80000u) {
        uint32_t cur = mock_rd32(ctx, off);
        cur &= ~v;
        memcpy(m->regs + off, &cur, 4u);
        return;
    }
    if ((off & 0xfffu) == ELDEN_SMMU_CB_TCR2 && off >= 0x80000u) {
        v |= 0x60u; /* TBI0|TBI1 quirk */
    }
    if ((off & 0xfffu) == ELDEN_SMMU_CB_SCTLR && off >= 0x80000u) {
        v &= ~0x1000u; /* ASIDPNE read-as-0 quirk */
    }
    memcpy(m->regs + off, &v, 4u);
}

static void mock_wr64(void *ctx, uint32_t off, uint64_t v)
{
    MockSmmu *m = (MockSmmu *)ctx;
    assert(off + 8u <= ELDEN_SNS_SMMU_BYTES);
    m->writes++;
    memcpy(m->regs + off, &v, 8u);
}

static void mock_barrier(void *ctx) { (void)ctx; }
static void mock_flush(void *ctx, const void *va, size_t bytes)
{
    MockSmmu *m = (MockSmmu *)ctx;
    (void)va;
    assert(bytes == 3u * 4096u);
    m->dcache_flushes++;
}

static void init_mock_smmu(MockSmmu *m)
{
    memset(m->regs, 0, ELDEN_SNS_SMMU_BYTES);
    m->writes = 0; m->dcache_flushes = 0; m->s2cr_before_smr_ok = 0; m->smr_writes = 0;
    memset(m->s2cr_written, 0, sizeof(m->s2cr_written));

    /* Real TB322FC APPS SMMU IDR0/1/2 values from hardware log. */
    uint32_t idr0 = 0x4c017e84u; /* NUMSMRG=132, S1TS=1 */
    uint32_t idr1 = 0x60000053u; /* 128 global pages -> CB0=0x80000, NUMCB=83 */
    uint32_t idr2 = 0x00005111u; /* IAS=36, OAS=36, UBS=36, PTFSV8_4KB=1 */
    memcpy(m->regs + ELDEN_SMMU_GR0_IDR0, &idr0, 4u);
    memcpy(m->regs + ELDEN_SMMU_GR0_IDR1, &idr1, 4u);
    memcpy(m->regs + ELDEN_SMMU_GR0_IDR2, &idr2, 4u);

    /* Populate live slots 0..15 (UFS, ABL/DPU/USB, Touch, Wi-Fi, Iris, Audio). */
    const uint32_t live_sids[16] = {
        0x0060, 0x0540, 0x0800, 0x0040, 0x0480, 0x0100, 0x0120,
        0x00b6, 0x00a3, 0x1401, 0x1940, 0x1947,
        0x1001, 0x1041, 0x1061, 0x1081
    };
    for (uint32_t i = 0; i < 16u; ++i) {
        uint32_t smr = 0x80000000u | live_sids[i];
        memcpy(m->regs + ELDEN_SMMU_GR0_SMR(i), &smr, 4u);
    }
    /* Mark CB7 (ASID=1) and CB8 (ASID=2) enabled. */
    uint32_t sctlr_on = 0x67u;
    uint64_t ttbr_wifi = (1ULL << 48) | 0x80000000ULL;
    uint64_t ttbr_iris = (2ULL << 48) | 0x81000000ULL;
    memcpy(m->regs + 0x80000u + 7u * 0x1000u + ELDEN_SMMU_CB_SCTLR, &sctlr_on, 4u);
    memcpy(m->regs + 0x80000u + 7u * 0x1000u + ELDEN_SMMU_CB_TTBR0, &ttbr_wifi, 8u);
    memcpy(m->regs + 0x80000u + 8u * 0x1000u + ELDEN_SMMU_CB_SCTLR, &sctlr_on, 4u);
    memcpy(m->regs + 0x80000u + 8u * 0x1000u + ELDEN_SMMU_CB_TTBR0, &ttbr_iris, 8u);
}

static void test_smmu(void)
{
    MockSmmu mock;
    mock.regs = (uint8_t *)calloc(1u, ELDEN_SNS_SMMU_BYTES);
    assert(mock.regs != NULL);
    init_mock_smmu(&mock);

    uint64_t *pt_va = (uint64_t *)calloc(3u * 512u, sizeof(uint64_t));
    assert(pt_va != NULL);

    /* Scatter-gather 512 physical pages above 4 GiB (within 36-bit PA). */
    uint64_t page_pas[ELDEN_SNS_SMMU_ARENA_PAGES];
    for (uint32_t i = 0; i < ELDEN_SNS_SMMU_ARENA_PAGES; ++i) {
        page_pas[i] = 0x240000000ULL + (uint64_t)(ELDEN_SNS_SMMU_ARENA_PAGES - 1u - i) * 4096ULL;
    }

    EldenSensorsSmmuIo io = { &mock, mock_rd32, mock_rd64, mock_wr32, mock_wr64, mock_barrier, mock_flush };
    EldenSensorsSmmu smmu;

    /* Test 1: Normal setup picks CB82, ASID=3, SMR slots 16..19, S2CR written before SMR. */
    int rc = elden_sensors_smmu_setup(&smmu, &io, pt_va, 0x210000000ULL, 3u,
                                      ELDEN_SNS_SMMU_IOVA_BASE, 0ULL, page_pas, ELDEN_SNS_SMMU_ARENA_PAGES);
    assert(rc == 0);
    assert(smmu.configured);
    assert(smmu.cb_index == 82u);
    assert(smmu.asid == 3u);
    assert(smmu.pt_pages_used == 3u);
    assert(mock.dcache_flushes == 1u);
    assert(mock.smr_writes == 4u && mock.s2cr_before_smr_ok == 4u);
    for (unsigned k = 0; k < 4u; ++k) {
        assert(smmu.smr_slots[k] == 16u + k);
        assert(mock_rd32(&mock, ELDEN_SMMU_GR0_S2CR(16u + k)) == 82u);
    }

    /* Walk L1 -> L2 -> L3 for first and last pages of 0x10000000..0x101fffff. */
    uint64_t l1e = pt_va[(0x10000000u >> 30) & 3u];
    assert((l1e & 3u) == 3u && (l1e & 0x0000fffffffff000ULL) == 0x210001000ULL);
    uint64_t l2e = pt_va[512u + ((0x10000000u >> 21) & 511u)];
    assert((l2e & 3u) == 3u && (l2e & 0x0000fffffffff000ULL) == 0x210002000ULL);
    assert((pt_va[1024u + 0u]   & 0x0000fffffffff000ULL) == page_pas[0]);
    assert((pt_va[1024u + 511u] & 0x0000fffffffff000ULL) == page_pas[511]);
    assert((pt_va[1024u + 0u]   & 0xfffu) == 0xf43u); /* nG|AF|SH=3|AP=1|NC|page */

    /* Test 2: Re-running on already-populated SMRs MUST fail with -16 and ZERO writes! */
    uint32_t writes_before = mock.writes;
    rc = elden_sensors_smmu_setup(&smmu, &io, pt_va, 0x210000000ULL, 3u,
                                  ELDEN_SNS_SMMU_IOVA_BASE, 0ULL, page_pas, ELDEN_SNS_SMMU_ARENA_PAGES);
    assert(rc == -16);
    assert(mock.writes == writes_before);

    /* Test 3: If CB82 is dirty, falls back cleanly to CB81. */
    init_mock_smmu(&mock);
    uint32_t dirty_cbar = 0x1f300u;
    memcpy(mock.regs + ELDEN_SMMU_GR1_CBAR(82u), &dirty_cbar, 4u);
    rc = elden_sensors_smmu_setup(&smmu, &io, pt_va, 0x210000000ULL, 3u,
                                  ELDEN_SNS_SMMU_IOVA_BASE, 0x220000000ULL, NULL, ELDEN_SNS_SMMU_ARENA_PAGES);
    assert(rc == 0 && smmu.cb_index == 81u && smmu.asid == 3u);

    EldenSensorsSmmuFaults flt;
    elden_sensors_smmu_read_faults(&smmu, &flt);
    assert(flt.gfsr == 0u && flt.cb_fsr == 0u);

    free(pt_va);
    free(mock.regs);
    printf("PASS: test_smmu (CB82/CB81, ASID=3, 3-lvl 4K scatter-gather walk, 2-phase SMR overlap guard)\n");
}

/* ==================== Part 2: FastRPC Reverse-RPC Mock DSP Simulation ==================== */

typedef struct {
    uint8_t *dma_va;
    uint32_t dma_iova;
    uint32_t dma_size;
    int      step;
    int32_t  next_rv;
    uint64_t last_ctx;
    uint32_t last_handle;
    uint32_t last_sc;

    /* Simulated DSP state. */
    uint32_t opened_fd;
    uint32_t temp_fd;
    uint64_t dir_handle;
    uint8_t  large_inbufs[24000];
    uint32_t large_inbufs_len;
    uint32_t method_logs;
    uint32_t init2_seen;
    uint32_t def_listener_opened;
    uint32_t def_listener_registered;
    uint32_t def_listener_closed;
} MockDsp;

static uint32_t align8(uint32_t v) { return (v + 7u) & ~7u; }

/* Helper to build DSP -> HLOS inbufs (exact hexagonrpcd iobuffer.c wire format: ONLY n_in buffers!). */
static uint32_t build_inbufs(uint8_t *dst,
                             const void *const *in_ptrs, const uint32_t *in_lens, uint32_t n_in)
{
    uint32_t cur = 0;
    for (uint32_t i = 0; i < n_in; ++i) {
        put32(dst + cur, in_lens[i]); cur += 4;
        if (in_lens[i]) {
            uint32_t a = align8(cur);
            if (a > cur) memset(dst + cur, 0, a - cur);
            memcpy(dst + a, in_ptrs[i], in_lens[i]);
            cur = a + in_lens[i];
        }
    }
    return cur;
}

/* Helper to read prevbufs out_arg[idx] from HLOS -> DSP prevbufs. */
static const uint8_t *read_prevbuf(const uint8_t *buf, uint32_t len, uint32_t idx, uint32_t *out_len)
{
    uint32_t cur = 0;
    for (uint32_t j = 0; j <= idx; ++j) {
        assert(cur + 4u <= len);
        uint32_t l = le32(buf + cur); cur += 4u;
        const uint8_t *p = NULL;
        if (l) {
            cur = align8(cur);
            assert(cur + l <= len);
            p = buf + cur;
            cur += l;
        }
        if (j == idx) { *out_len = l; return p; }
    }
    return NULL;
}

static uint8_t *dma_arg_ptr(MockDsp *dsp, uint32_t arg_idx, uint32_t *out_len)
{
    uint64_t pv  = le64(dsp->dma_va + 16u * arg_idx + 0u);
    uint64_t len = le64(dsp->dma_va + 16u * arg_idx + 8u);
    *out_len = (uint32_t)len;
    if (!len) return NULL;
    assert(pv >= dsp->dma_iova && pv + len <= dsp->dma_iova + dsp->dma_size);
    return dsp->dma_va + (pv - dsp->dma_iova);
}

static int mock_send(void *ctx, const uint8_t *msg_bytes, uint32_t len)
{
    MockDsp *dsp = (MockDsp *)ctx;
    assert(len == 40u);
    int32_t  cid    = (int32_t)le32(msg_bytes + 0);
    uint64_t mctx   = le64(msg_bytes + 8);
    uint32_t handle = le32(msg_bytes + 16);
    uint32_t sc     = le32(msg_bytes + 20);
    uint64_t addr   = le64(msg_bytes + 24);
    uint64_t size   = le64(msg_bytes + 32);

    /* Verify SM8750 SID=4 encoded in bits [35:32] of msg.addr AND pages[i].addr! */
    assert((mctx & 0xfu) == ELDEN_FASTRPC_PD_SENSORS);
    assert(addr == elden_fastrpc_dsp_addr(dsp->dma_iova));
    assert(size > 0u && size <= dsp->dma_size);

    uint32_t n_in  = ELDEN_REMOTE_SCALARS_INBUFS(sc);
    uint32_t n_out = ELDEN_REMOTE_SCALARS_OUTBUFS(sc);
    uint32_t n_tot = n_in + n_out;
    uint8_t *pages_base = dsp->dma_va + 24u * n_tot;
    for (uint32_t i = 0; i < n_tot; ++i) {
        uint64_t alen = le64(dsp->dma_va + 16u * i + 8u);
        uint64_t paddr = le64(pages_base + 16u * i + 0u);
        if (alen > 0u) {
            assert((paddr >> 32) == ELDEN_FASTRPC_CB_SID);
            assert((paddr & 0xfffu) == 0u);
        }
    }

    dsp->last_ctx    = mctx;
    dsp->last_handle = handle;
    dsp->last_sc     = sc;
    dsp->next_rv     = 0;

    if (handle == ELDEN_FASTRPC_INIT_HANDLE) {
        assert(cid == 0 && ELDEN_REMOTE_SCALARS_METHOD(sc) == 0u);
        uint32_t l0 = 0;
        uint8_t *a0 = dma_arg_ptr(dsp, 0, &l0);
        assert(l0 == 4u && le32(a0) == (uint32_t)ELDEN_FASTRPC_CLIENT_ID);
        return 0;
    }

    if (handle == ELDEN_FASTRPC_HANDLE_REMOTECTL) {
        assert(cid == ELDEN_FASTRPC_CLIENT_ID);
        uint32_t rm = ELDEN_REMOTE_SCALARS_METHOD(sc);
        if (rm == 0u) { /* remotectl_open("adsp_default_listener") */
            uint32_t l0 = 0, l1 = 0, lo0 = 0, lo1 = 0;
            uint8_t *a0 = dma_arg_ptr(dsp, 0, &l0);
            uint8_t *a1 = dma_arg_ptr(dsp, 1, &l1);
            uint8_t *o0 = dma_arg_ptr(dsp, 2, &lo0);
            uint8_t *o1 = dma_arg_ptr(dsp, 3, &lo1);
            assert(l0 == 8u && lo0 == 8u && lo1 == 256u && le32(a0) == l1);
            assert(strcmp((const char *)a1, "adsp_default_listener") == 0);
            put32(o0 + 0, 0x77u);
            put32(o0 + 4, 0u);
            memset(o1, 0, lo1);
            dsp->def_listener_opened++;
            return 0;
        }
        if (rm == 1u) { /* remotectl_close(0x77) */
            uint32_t l0 = 0, lo0 = 0;
            uint8_t *a0 = dma_arg_ptr(dsp, 0, &l0);
            uint8_t *o0 = dma_arg_ptr(dsp, 1, &lo0);
            assert(l0 == 8u && le32(a0) == 0x77u && lo0 == 4u);
            put32(o0, 0u);
            dsp->def_listener_closed++;
            return 0;
        }
    }

    if (handle == 0x77u) {
        assert(cid == ELDEN_FASTRPC_CLIENT_ID && sc == ELDEN_FASTRPC_SCALARS(0u, 0u, 0u));
        dsp->def_listener_registered++;
        return 0;
    }

    assert(handle == ELDEN_FASTRPC_HANDLE_LISTENER && cid == ELDEN_FASTRPC_CLIENT_ID);
    uint32_t lmethod = ELDEN_REMOTE_SCALARS_METHOD(sc);

    if (lmethod == ELDEN_FASTRPC_LISTENER_INIT2) {
        dsp->init2_seen++;
        return 0;
    }

    if (lmethod == ELDEN_FASTRPC_LISTENER_GET_IN_BUFS2) {
        uint32_t l0 = 0, lo0 = 0, lo1 = 0;
        uint8_t *a0  = dma_arg_ptr(dsp, 0, &l0);
        uint8_t *o0  = dma_arg_ptr(dsp, 1, &lo0);
        uint8_t *o1  = dma_arg_ptr(dsp, 2, &lo1);
        assert(l0 == 12u && lo0 == 4u);
        uint32_t off = le32(a0 + 4);
        uint32_t rem = le32(a0 + 8);
        assert(off + rem == dsp->large_inbufs_len && rem == lo1);
        put32(o0, dsp->large_inbufs_len);
        memcpy(o1, dsp->large_inbufs + off, rem);
        return 0;
    }

    assert(lmethod == ELDEN_FASTRPC_LISTENER_NEXT2);
    uint32_t l_in0 = 0, l_in1 = 0, l_out0 = 0, l_out1 = 0;
    uint8_t *in0  = dma_arg_ptr(dsp, 0, &l_in0);
    uint8_t *in1  = dma_arg_ptr(dsp, 1, &l_in1);
    uint8_t *out0 = dma_arg_ptr(dsp, 2, &l_out0);
    uint8_t *out1 = dma_arg_ptr(dsp, 3, &l_out1);
    assert(l_in0 == 16u && l_out0 == 16u);

    uint32_t prev_ctx = le32(in0 + 0);
    int32_t  prev_res = (int32_t)le32(in0 + 4);
    uint32_t prev_len = le32(in0 + 8);
    assert(prev_len == l_in1);

    /* Validate previous step result before emitting next reverse-RPC request! */
    int s = dsp->step++;
    if (s == 0) {
        /* First next2 must carry prev_ctx=0, prev_res=-1, prev_len=0 after upfront init2! */
        assert(dsp->def_listener_opened == 1u && dsp->def_listener_registered == 1u && dsp->def_listener_closed == 1u);
        assert(dsp->init2_seen == 1u);
        assert(prev_ctx == 0u && prev_res == -1 && prev_len == 0u);
        /* Request 1: remotectl::open("apps_std") with exact 2-in/2-out IDL */
        const char mod[] = "apps_std";
        uint8_t s0[8]; put32(s0 + 0, sizeof(mod)); put32(s0 + 4, 64u);
        const void *ip[2] = { s0, mod };
        uint32_t il[2] = { 8, sizeof(mod) };
        uint32_t n = build_inbufs(out1, ip, il, 2);
        put32(out0 + 0, 101u);
        put32(out0 + 4, ELDEN_FASTRPC_HANDLE_REMOTECTL);
        put32(out0 + 8, ELDEN_FASTRPC_SCALARS(0u, 2u, 2u));
        put32(out0 + 12, n);
    } else if (s == 1) {
        /* Check apps_std handle == 1 & dlerr==0, then send unknown remotectl::open("bogus") to test error continuation. */
        assert(prev_ctx == 101u && prev_res == 0);
        uint32_t bl = 0, el = 0;
        const uint8_t *b0 = read_prevbuf(in1, prev_len, 0, &bl);
        (void)read_prevbuf(in1, prev_len, 1, &el);
        assert(bl == 8u && le32(b0) == ELDEN_FASTRPC_HANDLE_APPS_STD && le32(b0 + 4) == 0u && el == 64u);

        const char mod[] = "bogus_mod";
        uint8_t s0[8]; put32(s0 + 0, sizeof(mod)); put32(s0 + 4, 32u);
        const void *ip[2] = { s0, mod };
        uint32_t il[2] = { 8, sizeof(mod) };
        uint32_t n = build_inbufs(out1, ip, il, 2);
        put32(out0 + 0, 102u);
        put32(out0 + 4, ELDEN_FASTRPC_HANDLE_REMOTECTL);
        put32(out0 + 8, ELDEN_FASTRPC_SCALARS(0u, 2u, 2u));
        put32(out0 + 12, n);
    } else if (s == 2) {
        /* Verify prevResult == -5 forced prevbufsLen == 0! Then call apps_std::fopen_with_env. */
        assert(prev_ctx == 102u && prev_res == -5 && prev_len == 0u);

        const char env[] = "ADSP_LIBRARY_PATH";
        const char del[] = ";";
        const char nam[] = "libsns_dynamic_loader_skel.so";
        const char mod[] = "rb";
        uint8_t s0[16];
        put32(s0 + 0, sizeof(env)); put32(s0 + 4, sizeof(del));
        put32(s0 + 8, sizeof(nam)); put32(s0 + 12, sizeof(mod));
        const void *ip[5] = { s0, env, del, nam, mod };
        uint32_t il[5] = { 16, sizeof(env), sizeof(del), sizeof(nam), sizeof(mod) };
        uint32_t n = build_inbufs(out1, ip, il, 5);
        put32(out0 + 0, 103u);
        put32(out0 + 4, ELDEN_FASTRPC_HANDLE_APPS_STD);
        put32(out0 + 8, ELDEN_FASTRPC_SCALARS(19u, 5u, 1u));
        put32(out0 + 12, n);
    } else if (s == 3) {
        /* Capture fd, call apps_std::fread(fd, 4) to verify ELF header. */
        assert(prev_ctx == 103u && prev_res == 0);
        uint32_t bl = 0;
        const uint8_t *b0 = read_prevbuf(in1, prev_len, 0, &bl);
        assert(bl == 4u);
        dsp->opened_fd = le32(b0);
        assert(dsp->opened_fd >= 1u);

        uint8_t s0[8]; put32(s0 + 0, dsp->opened_fd); put32(s0 + 4, 4u);
        const void *ip[1] = { s0 };
        uint32_t il[1] = { 8 };
        uint32_t n = build_inbufs(out1, ip, il, 1);
        put32(out0 + 0, 104u);
        put32(out0 + 4, ELDEN_FASTRPC_HANDLE_APPS_STD);
        put32(out0 + 8, ELDEN_FASTRPC_SCALARS(4u, 1u, 2u));
        put32(out0 + 12, n);
    } else if (s == 4) {
        /* Verify ELF header, open writable /persist/sensors/registry/big.bin. */
        assert(prev_ctx == 104u && prev_res == 0);
        uint32_t l0 = 0, l1 = 0;
        const uint8_t *b0 = read_prevbuf(in1, prev_len, 0, &l0);
        const uint8_t *b1 = read_prevbuf(in1, prev_len, 1, &l1);
        assert(l0 == 8u && le32(b0) == 4u && le32(b0 + 4) == 0u);
        assert(l1 == 4u && b1[0] == 0x7fu && b1[1] == 'E' && b1[2] == 'L' && b1[3] == 'F');

        const char path[] = "/persist/sensors/registry/big.bin";
        const char mode[] = "wb";
        uint8_t s0[8]; put32(s0, sizeof(path)); put32(s0 + 4, sizeof(mode));
        const void *ip[3] = { s0, path, mode };
        uint32_t il[3] = { 8, sizeof(path), sizeof(mode) };
        uint32_t n = build_inbufs(out1, ip, il, 3);
        put32(out0 + 0, 105u);
        put32(out0 + 4, ELDEN_FASTRPC_HANDLE_APPS_STD);
        put32(out0 + 8, ELDEN_FASTRPC_SCALARS(0u, 3u, 1u));
        put32(out0 + 12, n);
    } else if (s == 5) {
        /* Send 20 KiB fwrite (> 16 KiB!) to exercise adsp_listener_get_in_bufs2! */
        assert(prev_ctx == 105u && prev_res == 0);
        uint32_t bl = 0;
        const uint8_t *b0 = read_prevbuf(in1, prev_len, 0, &bl);
        dsp->temp_fd = le32(b0);
        assert(dsp->temp_fd >= 1u);

        static uint8_t payload[20000];
        for (uint32_t i = 0; i < sizeof(payload); ++i) payload[i] = (uint8_t)(i * 37u + 11u);
        uint8_t s0[8]; put32(s0, dsp->temp_fd); put32(s0 + 4, sizeof(payload));
        const void *ip[2] = { s0, payload };
        uint32_t il[2] = { 8, sizeof(payload) };
        dsp->large_inbufs_len = build_inbufs(dsp->large_inbufs, ip, il, 2);
        assert(dsp->large_inbufs_len > l_out1);
        memcpy(out1, dsp->large_inbufs, l_out1);
        put32(out0 + 0, 106u);
        put32(out0 + 4, ELDEN_FASTRPC_HANDLE_APPS_STD);
        put32(out0 + 8, ELDEN_FASTRPC_SCALARS(5u, 2u, 1u));
        put32(out0 + 12, dsp->large_inbufs_len);
    } else if (s == 6) {
        /* Verify 20000 bytes written, then extended-method stat(31) with in[0]={31, len}! */
        assert(prev_ctx == 106u && prev_res == 0);
        uint32_t bl = 0;
        const uint8_t *b0 = read_prevbuf(in1, prev_len, 0, &bl);
        assert(bl == 8u && le32(b0) == 20000u && le32(b0 + 4) == 0u);

        const char path[] = "/mnt/vendor/persist/sensors/registry/big.bin";
        uint8_t s0[8]; put32(s0 + 0, 31u); put32(s0 + 4, sizeof(path));
        const void *ip[2] = { s0, path };
        uint32_t il[2] = { 8, sizeof(path) };
        uint32_t n = build_inbufs(out1, ip, il, 2);
        put32(out0 + 0, 107u);
        put32(out0 + 4, ELDEN_FASTRPC_HANDLE_APPS_STD);
        put32(out0 + 8, ELDEN_FASTRPC_SCALARS(31u, 2u, 1u));
        put32(out0 + 12, n);
    } else if (s == 7) {
        /* Verify 96-byte apps_std_STAT has tsz==0 & size==20000, then extended frename(33)! */
        assert(prev_ctx == 107u && prev_res == 0);
        uint32_t bl = 0;
        const uint8_t *b0 = read_prevbuf(in1, prev_len, 0, &bl);
        assert(bl == 96u);
        assert(le64(b0 + 0x00u) == 0ULL);
        assert(le32(b0 + 0x18u) == (0100000u | 0644u));
        assert(le64(b0 + 0x28u) == 20000ULL);

        const char oldp[] = "/persist/sensors/registry/big.bin";
        const char newp[] = "/persist/sensors/registry/big2.bin";
        uint8_t s0[12]; put32(s0 + 0, 33u); put32(s0 + 4, sizeof(oldp)); put32(s0 + 8, sizeof(newp));
        const void *ip[3] = { s0, oldp, newp };
        uint32_t il[3] = { 12, sizeof(oldp), sizeof(newp) };
        uint32_t n = build_inbufs(out1, ip, il, 3);
        put32(out0 + 0, 1075u);
        put32(out0 + 4, ELDEN_FASTRPC_HANDLE_APPS_STD);
        put32(out0 + 8, ELDEN_FASTRPC_SCALARS(31u, 3u, 0u));
        put32(out0 + 12, n);
    } else if (s == 8) {
        /* Verify frename(33) succeeded, then opendir("/persist/sensors/registry"). */
        assert(prev_ctx == 1075u && prev_res == 0 && prev_len == 0u);

        const char path[] = "/persist/sensors/registry";
        uint8_t s0[4]; put32(s0, sizeof(path));
        const void *ip[2] = { s0, path };
        uint32_t il[2] = { 4, sizeof(path) };
        uint32_t n = build_inbufs(out1, ip, il, 2);
        put32(out0 + 0, 108u);
        put32(out0 + 4, ELDEN_FASTRPC_HANDLE_APPS_STD);
        put32(out0 + 8, ELDEN_FASTRPC_SCALARS(26u, 2u, 1u));
        put32(out0 + 12, n);
    } else if (s == 9) {
        /* Verify opendir returned handle, call readdir (264 B output). */
        assert(prev_ctx == 108u && prev_res == 0);
        uint32_t bl = 0;
        const uint8_t *b0 = read_prevbuf(in1, prev_len, 0, &bl);
        assert(bl == 8u);
        dsp->dir_handle = le64(b0);
        assert(dsp->dir_handle >= 1ULL);

        uint8_t s0[8];
        put32(s0 + 0, (uint32_t)dsp->dir_handle);
        put32(s0 + 4, (uint32_t)(dsp->dir_handle >> 32));
        const void *ip[1] = { s0 };
        uint32_t il[1] = { 8 };
        uint32_t n = build_inbufs(out1, ip, il, 1);
        put32(out0 + 0, 109u);
        put32(out0 + 4, ELDEN_FASTRPC_HANDLE_APPS_STD);
        put32(out0 + 8, ELDEN_FASTRPC_SCALARS(28u, 1u, 1u));
        put32(out0 + 12, n);
    } else {
        /* Final check of readdir output and stop! */
        assert(prev_ctx == 109u && prev_res == 0);
        uint32_t bl = 0;
        const uint8_t *b0 = read_prevbuf(in1, prev_len, 0, &bl);
        assert(bl == 264u && le32(b0 + 0u) != 0u && le32(b0 + 260u) == 0u && b0[4] != 0);
        return -99; /* clean test termination */
    }
    return 0;
}

static int mock_wait(void *ctx, uint64_t want_ctx, uint32_t timeout_ms, int32_t *out_retval)
{
    MockDsp *dsp = (MockDsp *)ctx;
    (void)timeout_ms;
    assert(want_ctx == dsp->last_ctx);
    *out_retval = dsp->next_rv;
    return 0;
}

static void mock_log(void *ctx, const EldenFastRpcLogEvent *ev)
{
    MockDsp *dsp = (MockDsp *)ctx;
    if (ev->kind == ELDEN_FRPC_LOG_METHOD_FIRST) dsp->method_logs++;
}

static void test_fastrpc(const char *pack_path)
{
    /* Verify v1 (16 B) and v2 (24 B early vs final) response parsing. */
    uint8_t rsp_v1[16] = {0};
    put32(rsp_v1 + 0, 0x12u); put32(rsp_v1 + 8, 0u);
    EldenFastRpcRsp r;
    bool is_final = false;
    assert(elden_fastrpc_parse_rsp(rsp_v1, 16u, &r, &is_final) == 0 && is_final && r.ctx == 0x12u && r.retval == 0);

    uint8_t rsp_v2_early[24] = {0};
    put32(rsp_v2_early + 0, 0x22u); put32(rsp_v2_early + 12, 1u); put32(rsp_v2_early + 20, 2u);
    assert(elden_fastrpc_parse_rsp(rsp_v2_early, 24u, &r, &is_final) == 0 && !is_final);
    put32(rsp_v2_early + 12, 0u);
    assert(elden_fastrpc_parse_rsp(rsp_v2_early, 24u, &r, &is_final) == 0 && is_final);

    /* Load real pack.bin. */
    FILE *fp = fopen(pack_path, "rb");
    assert(fp != NULL);
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    rewind(fp);
    uint8_t *pack = (uint8_t *)malloc((size_t)fsz);
    assert(pack != NULL && fread(pack, 1, (size_t)fsz, fp) == (size_t)fsz);
    fclose(fp);

    EldenSscPackFs fs;
    assert(elden_sscpack_init(&fs, pack, (size_t)fsz, host_alloc, host_free, NULL) == 0);

    uint32_t dma_size  = 256u * 1024u;
    uint32_t work_size = 256u * 1024u;
    uint8_t *dma_va    = (uint8_t *)calloc(1u, dma_size);
    uint8_t *work_buf  = (uint8_t *)calloc(1u, work_size);
    assert(dma_va && work_buf);

    MockDsp dsp;
    memset(&dsp, 0, sizeof(dsp));
    dsp.dma_va   = dma_va;
    dsp.dma_iova = ELDEN_SNS_SMMU_IOVA_BASE;
    dsp.dma_size = dma_size;

    EldenFastRpcTransport io = { &dsp, mock_send, mock_wait, mock_barrier, mock_log };
    EldenFastRpc rpc;
    assert(elden_fastrpc_init(&rpc, &io, &fs, dma_va, ELDEN_SNS_SMMU_IOVA_BASE, dma_size, work_buf, work_size) == 0);

    int32_t rv = -1;
    assert(elden_fastrpc_attach_sensors_pd(&rpc, 1000u, &rv) == 0 && rv == 0 && rpc.attached);

    uint32_t def_hdl = 0;
    assert(elden_fastrpc_register_default_listener(&rpc, 1000u, &def_hdl, &rv) == 0 && def_hdl == 0x77u && rv == 0);
    assert(elden_fastrpc_listener_init2(&rpc, 1000u, &rv) == 0 && rv == 0);

    int lrc = elden_fastrpc_listener_run(&rpc, 1000u);
    assert(lrc == -99); /* completed all 11 simulated reverse-RPC steps! */
    assert(rpc.remotectl_opens == 1u);
    assert(rpc.get_in_bufs2_calls == 1u);
    assert(rpc.apps_std_calls == 8u);
    assert(rpc.apps_std_errors == 0u);
    assert(dsp.method_logs == 8u);

    elden_sscpack_destroy(&fs);
    free(work_buf);
    free(dma_va);
    free(pack);
    printf("PASS: test_fastrpc (INIT_ATTACH PD=2, default_listener, init2, get_in_bufs2 20KB, extended stat/frename, 8 apps_std ops)\n");
}

static void test_imu_math(void)
{
    /* 1. IEEE-754 float32 bits -> IOFixed 16.16 */
    /* +9.80665f = 0x411ce80a -> +1.0 G = 65536 (0x10000) */
    int32_t g1 = elden_sns_f32_to_iofixed(0x411ce80au, ELDEN_SNS_SCALE_ACCEL_G_NUM, ELDEN_SNS_SCALE_ACCEL_G_SHIFT);
    assert(g1 >= 65535 && g1 <= 65537);
    /* -9.80665f = 0xc11ce80a -> -1.0 G = -65536 */
    int32_t gm1 = elden_sns_f32_to_iofixed(0xc11ce80au, ELDEN_SNS_SCALE_ACCEL_G_NUM, ELDEN_SNS_SCALE_ACCEL_G_SHIFT);
    assert(gm1 <= -65535 && gm1 >= -65537);
    /* 0, NaN, Inf -> 0 */
    assert(elden_sns_f32_to_iofixed(0x00000000u, ELDEN_SNS_SCALE_ACCEL_G_NUM, ELDEN_SNS_SCALE_ACCEL_G_SHIFT) == 0);
    assert(elden_sns_f32_to_iofixed(0x7fc00000u, ELDEN_SNS_SCALE_ACCEL_G_NUM, ELDEN_SNS_SCALE_ACCEL_G_SHIFT) == 0);
    assert(elden_sns_f32_to_iofixed(0x7f800000u, ELDEN_SNS_SCALE_ACCEL_G_NUM, ELDEN_SNS_SCALE_ACCEL_G_SHIFT) == 0);

    /* 2. TB322FC face-up & upright portrait accel: raw SSC -> Apple (-ssc / g) */
    uint32_t raw_faceup[3] = { 0x00000000u, 0x00000000u, 0x411ce80au };
    int32_t out[3] = {0};
    elden_sns_convert_accel(raw_faceup, 0u, out);
    assert(out[0] == 0 && out[1] == 0 && out[2] <= -65535 && out[2] >= -65537);
    uint32_t raw_portrait[3] = { 0x00000000u, 0x411ce80au, 0x00000000u };
    elden_sns_convert_accel(raw_portrait, 0u, out);
    assert(out[0] == 0 && out[1] <= -65535 && out[1] >= -65537 && out[2] == 0);
    uint32_t raw_land_left[3] = { 0x411ce80au, 0x00000000u, 0x00000000u };
    elden_sns_convert_accel(raw_land_left, 0u, out);
    assert(out[0] <= -65535 && out[0] >= -65537 && out[1] == 0 && out[2] == 0);

    /* 3. TB322FC gyro: raw SSC (+1.0, -1.0, +1.0 rad/s) -> deg/s: (+57.2958, -57.2958, +57.2958) */
    uint32_t raw_gyro[3] = { 0x3f800000u, 0xbf800000u, 0x3f800000u };
    elden_sns_convert_gyro(raw_gyro, true, 0u, out);
    int32_t exp_deg = 3754936; /* round(57.2957795 * 65536) */
    assert(out[0] >=  exp_deg - 4 && out[0] <=  exp_deg + 4);
    assert(out[1] >= -exp_deg - 4 && out[1] <= -exp_deg + 4);
    assert(out[2] >=  exp_deg - 4 && out[2] <=  exp_deg + 4);
    /* rad/s mode: (+1.0, -1.0, +1.0) */
    elden_sns_convert_gyro(raw_gyro, false, 0u, out);
    assert(out[0] == 65536 && out[1] == -65536 && out[2] == 65536);

    /* 4. Integer Hz -> IEEE-754 float32 bits */
    assert(elden_sns_hz_to_f32bits(100u) == 0x42c80000u);
    assert(elden_sns_hz_to_f32bits(50u)  == 0x42480000u);
    assert(elden_sns_hz_to_f32bits(200u) == 0x43480000u);
    assert(elden_sns_hz_to_f32bits(10u)  == 0x41200000u);
    assert(elden_sns_hz_to_f32bits(4u)   == 0x40800000u);

    /* 5. ALS float32 bits -> clamped uint32_t lux/ADC + ALS ReportInterval clamping */
    assert(elden_sns_f32_to_u32_clamped(0x00000000u, ELDEN_ALS_MAX_LUX) == 0u);     /* +0.0f */
    assert(elden_sns_f32_to_u32_clamped(0x80000000u, ELDEN_ALS_MAX_LUX) == 0u);     /* -0.0f */
    assert(elden_sns_f32_to_u32_clamped(0xbf800000u, ELDEN_ALS_MAX_LUX) == 0u);     /* -1.0f -> clamp 0 */
    assert(elden_sns_f32_to_u32_clamped(0x3effffffu, ELDEN_ALS_MAX_LUX) == 0u);     /* 0.49999997f -> 0 */
    assert(elden_sns_f32_to_u32_clamped(0x3f000000u, ELDEN_ALS_MAX_LUX) == 1u);     /* 0.5f -> 1 */
    assert(elden_sns_f32_to_u32_clamped(0x3f800000u, ELDEN_ALS_MAX_LUX) == 1u);     /* 1.0f -> 1 */
    assert(elden_sns_f32_to_u32_clamped(0x42c80000u, ELDEN_ALS_MAX_LUX) == 100u);   /* 100.0f */
    assert(elden_sns_f32_to_u32_clamped(0x43fa8000u, ELDEN_ALS_MAX_LUX) == 501u);   /* 501.0f */
    assert(elden_sns_f32_to_u32_clamped(0x449a522bu, ELDEN_ALS_MAX_LUX) == 1235u);  /* 1234.5677f -> 1235 */
    assert(elden_sns_f32_to_u32_clamped(0x47c35000u, ELDEN_ALS_MAX_LUX) == 100000u);/* 100000.0f */
    assert(elden_sns_f32_to_u32_clamped(0x7fc00000u, ELDEN_ALS_MAX_LUX) == 0u);     /* NaN -> 0 */
    assert(elden_sns_f32_to_u32_clamped(0x7f800000u, ELDEN_ALS_MAX_LUX) == ELDEN_ALS_MAX_LUX); /* +Inf -> clamp */
    assert(elden_sns_f32_to_u32_clamped(0x5f800000u, ELDEN_ALS_MAX_LUX) == ELDEN_ALS_MAX_LUX); /* 2^64 -> clamp */

    assert(elden_als_clamp_interval_us(0u) == 0u);                  /* 0 = pause */
    assert(elden_als_clamp_interval_us(50000u) == 100000u);         /* clamp to 10 Hz */
    assert(elden_als_clamp_interval_us(250000u) == 250000u);        /* 4 Hz */
    assert(elden_als_clamp_interval_us(5000000u) == 1000000u);      /* clamp to 1 Hz */
    assert(elden_als_interval_to_hz(0u) == 0u);
    assert(elden_als_interval_to_hz(250000u) == 4u);
    assert(elden_als_interval_to_hz(100000u) == 10u);
    assert(elden_als_interval_to_hz(1000000u) == 1u);

    /* 6. Hall float32 bits -> validated open(0)/closed(1) guard */
    bool closed = true;
    assert(elden_sns_f32_to_hall_state(0x00000000u, &closed) && !closed); /* +0.0f -> open */
    closed = true;
    assert(elden_sns_f32_to_hall_state(0x80000000u, &closed) && !closed); /* -0.0f -> open */
    closed = false;
    assert(elden_sns_f32_to_hall_state(0x3f800000u, &closed) && closed);  /* 1.0f -> closed */
    assert(!elden_sns_f32_to_hall_state(0x40000000u, &closed));           /* 2.0f -> invalid */
    assert(!elden_sns_f32_to_hall_state(0xbf800000u, &closed));           /* -1.0f -> invalid */
    assert(!elden_sns_f32_to_hall_state(0x7fc00000u, &closed));           /* NaN -> invalid */
    assert(!elden_sns_f32_to_hall_state(0x7f800000u, &closed));           /* +Inf -> invalid */
    printf("PASS: test_imu_math (integer f32->IOFixed, TB322FC accel/gyro, ALS f32->u32 & interval, Hall guard)\n");
}

int main(int argc, char **argv)
{
    const char *pack_path = (argc > 1)
        ? argv[1]
        : "<ELDEN_REPO>/drivers/android-stock-dump/pack.bin";
    test_imu_math();
    test_smmu();
    test_fastrpc(pack_path);
    return 0;
}

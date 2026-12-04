/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Adreno830Board.h"
#include "Adreno830Status.h"
#include "A830SelfTest.h"
#include "A830Zap.h"
#include "EldenAdreno830MetalFirmware.h"
#include <IOKit/IOLib.h>
#include <kern/debug.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" uint32_t elden_a830_metal_soc_id(void);
extern "C" int elden_a830_metal_metadata(void **, uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool);
extern "C" void elden_a830_pwr_report(void);
extern "C" void elden_a830_preempt_report(void);
extern "C" void native_adreno_report_clients(void);
extern "C" void native_adreno_report_rot_trace(void);
extern "C" volatile uint64_t native_adreno_p3_stats[8];
extern "C" volatile uint64_t native_adreno_p3_admit[8];
extern "C" volatile uint64_t native_adreno_surf_stats[8];
extern "C" volatile uint64_t native_adreno_l120_omit;
extern "C" volatile uint64_t native_adreno_imp_stats[8];
extern "C" volatile uint32_t native_adreno_quarantined_bos;
extern "C" volatile uint64_t native_adreno_vm_kind_us[5][3];
extern "C" void adreno830_dcvs_light120_report(uint32_t out[12]);
extern "C" volatile uint32_t elden_a830_p3_adapt = 1u;
static volatile uint32_t gEldenRotDiag;
static volatile uint32_t gEldenMetalFlags;
extern "C" uint32_t elden_rot_diag_enabled(void) {
    return __atomic_load_n(&gEldenRotDiag, __ATOMIC_RELAXED);
}
extern "C" uint32_t elden_metal_flags(void) {
    return __atomic_load_n(&gEldenMetalFlags, __ATOMIC_RELAXED);
}
extern "C" volatile uint32_t elden_a830_pwr_mask = 0;

extern "C" IOReturn armcpu_spi_disable(uint32_t irq)
{
    return armcpu_spi_mask(irq, true);
}

extern "C" IOReturn armcpu_spi_enable(uint32_t irq)
{
    return armcpu_spi_mask(irq, false);
}

namespace {
Adreno830Board *gBoard;
extern "C" volatile uint32_t native_adreno_io_coherent;   // NativeAdrenoVm
extern "C" volatile uint32_t native_adreno_fence_ccu_flush;   // NativeAdrenoRing: framed fence CCU flush instead of invalidate
extern "C" volatile uint32_t native_adreno_pool_stats[8];   // NativeAdrenoMemory: [0] mib [1] pooled [2] fallback [3] used [4] peak [5] scattered [6] spans [7] imp-spans
extern "C" volatile uint32_t native_adreno_dyn_stats[4];    // NativeAdrenoMemory: [0] allocs [1] spans [2] live MiB [3] peak MiB
extern "C" volatile uint32_t native_adreno_dyn_mode;        // NativeAdrenoUserClient: 0 static, 1 dynamic, 2 hybrid
extern "C" volatile uint32_t native_adreno_owned_coherent;  // NativeAdrenoUserClient: 1 enables OwnedCoherent when S8 reaches level 2
extern "C" volatile uint32_t native_adreno_table_pages[4];  // NativeAdrenoSmmuMemory: [0] live [1] taken [2] freed [3] refused
extern "C" volatile uint32_t native_adreno_table_switches[8]; // NativeAdrenoGpuContext/Ring/Submit: [0] cp [1] cpu [2] made [3] freed [4] live [5] peak [6] err [7] step
extern "C" volatile uint64_t native_adreno_prio_stats[9];      // NativeAdrenoSubmit/UserClient: [0] set_ok [1] hi_sub [2] lo_sub [3] yield [4] cap [5] bypass [6] err [7] hi_set [8] pace
extern "C" volatile uint64_t native_adreno_import_diag[10];   // NativeAdrenoUserClient: [0] calls [1] refused [2..9] last/first refusal
extern "C" volatile uint64_t native_adreno_import_live[3+8*4]; // [0] live [1] freeRefused [2] lastErr [3+i*4] va, pid<<40|bytes, handle, state

/* acd: qcom,acd-level of the stock bin 0xe8 table (android-fdt.dtb; bins 0xbe/0xdd carry the same values on shared levels).
 * Lenovo's stock device OPPs, in increasing order, and the Linux interconnect
 * peaks measured on this tablet. The first 11 rates are common to all bins. */
constexpr uint32_t ddrKbps[] = {0, 2136718, 5285156, 6074218, 8171875, 12449218, 16500000, 18597656};
constexpr Adreno830Level gpuLevels[] = {
    {160000, 0x032, 1, 1, 1, 0,0}, {222000, 0x034, 1, 1, 1, 0,0},
    {342000, 0x038, 2, 2, 2, 0,0}, {389000, 0x03c, 3, 3, 3, 0,0xc8285ffd},
    {443000, 0x040, 3, 4, 4, 0,0xc02e5ffd}, {525000, 0x050, 3, 4, 5, 0,0xc02e5ffd},
    {607000, 0x080, 4, 5, 5, 0,0xa82e5ffd}, {660000, 0x090, 4, 5, 6, 0,0x882c5ffd},
    {734000, 0x0c0, 5, 6, 6, 0,0xa82a5ffd}, {832000, 0x0e0, 6, 6, 6, 0,0x882a5ffd},
    {900000, 0x100, 6, 6, 6, 0,0x882a5ffd}, {967000, 0x140, 7, 7, 7, 0,0x882a5ffd},
    {1050000, 0x1a0, 7, 7, 7, 0,0xa8295ffd}, {1100000, 0x1c0, 7, 7, 7, 0,0x88295ffd},
};
constexpr uint32_t speedBins[] = {0xbe, 0xdd, 0xe8, 0xf2};
constexpr uint8_t levelCounts[] = {11, 13, 14, 14};

uint32_t readChosenU32(const char *key, uint32_t fallback)
{
    DTEntry chosen = nullptr;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
        const void *prop = nullptr;
        unsigned int size = 0;
        if (SecureDTGetProperty(chosen, key, &prop, &size) == kSuccess && prop && size >= sizeof(uint32_t)) {
            uint32_t raw = 0;
            memcpy(&raw, prop, sizeof(raw));
            return raw;
        }
    }
    return fallback;
}

void fillBoard(Adreno830Board &board, uint32_t soc)
{
    board.magic = Adreno830BoardMagic;
    board.version = Adreno830BoardVersion;
    board.gpu = {0x03d00000, 0x40000};
    board.rscc = {0x03d50000, 0x10000};
    board.cx_dbgc = {0x03d61000, 0x800};
    board.cx_misc = {0x03d9e000, 0x2000};
    board.gmu = {0x03d37000, 0x68000};
    board.gmu_ao = {0x03d40000, 0x10000};
    board.gpucc = {0x03d90000, 0x9800};
    board.gcc = {0x00100000, 0x1f4200};
    board.smmu = {0x03da0000, 0x40000};
    board.cmd_db = {0x81c60000, 0x20000};
    board.smem = {0x81d00000, 0x200000};
    board.zap = {0x9b09a000, 0x2000};
    board.qfprom = {0x221c8000, 0x1000};
    board.rsc_drv2 = {0x16520000, 0x2000};
    // SM8750 TSENS2 monitor. GPU sensors 1–8 feed the existing thermal policy.
    board.tsens_tm = {0x0c22a000, 0x1000};
    // AOSS QMP message RAM and IPCC (DT aoss_qmp / ipcc_mproc): the GPU ACD state message before the first GMU boot.
    board.aoss_msgram = {0x0c300000, 0x400};
    board.ipcc = {0x00406000, 0x1000};
    // LLCC v6 (DT cache-controller@24800000 "qcom,sun-llcc"): llcc0..3, broadcast OR, broadcast AND. Used only with knobs.llcc.
    const Adreno830Window llcc[Adreno830LlccWindows] = {{0x24800000, 0x200000}, {0x25800000, 0x200000}, {0x24c00000, 0x200000},
                                                        {0x25c00000, 0x200000}, {0x26800000, 0x200000}, {0x26c00000, 0x200000}};
    for (unsigned i = 0; i < Adreno830LlccWindows; ++i) board.llcc[i] = llcc[i];
    board.chip_id = 0x44050000;
    board.soc_id = soc;
    board.irq_gpu = 332;
    board.irq_cx_host = 112;
    board.irq_hfi = 336;
    board.irq_gmu = 337;
    board.irq_smmu_global = 706;
    for (unsigned i = 0; i < 4; ++i) board.irq_smmu_cb[i] = 710 + i;
    board.irq_scm_waitq = 994;
    board.sid_gpu = 0;
    board.sid_lpac = 1;
    board.sid_gmu = 5;
    board.slot_gpu = 0;
    board.slot_lpac = 1;
    board.slot_gmu = 5;
    board.cb_gpu = 0;
    board.cb_gmu = 2;
    board.smmu_actlr = 3;
    board.pool_mib = 64;
    board.qfprom_speedbin_offset = 0x138;
    board.speedbin_bits = 9;
    for (unsigned i = 0; i < sizeof speedBins / sizeof speedBins[0]; ++i) {
        board.levels[i] = gpuLevels;
        board.level_count[i] = levelCounts[i];
        board.initial_level[i] = 0;
        board.bin_speed[i] = speedBins[i];
    }
    board.common_level_count = 11;
    board.ddr_kbps = ddrKbps;
    board.ddr_levels = sizeof ddrKbps / sizeof ddrKbps[0];
    board.cnoc_levels[1] = 100;
    board.gmu_khz[0] = 500000;
    board.gmu_khz[1] = 650000;
    board.gmu_vlvl[0] = 0x40;
    board.gmu_vlvl[1] = 0x80;
    board.ubwc_mode = 5;
    board.highest_bank_bit = 16;
    board.min_access_length = 32;
    board.gmu_fw = eldenMetalGmu;
    board.sqe_fw = eldenMetalSqe;
    board.aqe_fw = eldenMetalAqe;
    board.zap_fw = eldenMetalZap;

    /* a830x: bit0 S8 self-test decides I/O coherence (no forced 0), bit1 512 MiB BO pool, bit2 SMMU ACTLR 0x303,
     * bit3 LLCC GPU slices 9/11, bit4 1536 MiB BO pool (supersedes bit1; steps down 1536->1280->1024->512->...),
     * bit5 dyn=1 (all non-contig BOs dynamic pageable, pool_mib=0), bit6 dyn=2 (hybrid 1536 MiB hot pool + dynamic pageable
     * overflow), bit7 cohtest=1 + OwnedCoherent opt-in. Default 0x1f (proven in Root-246..266). */
    uint32_t experiment = 0x1f;
    PE_parse_boot_argn("a830x", &experiment, sizeof(experiment));
    uint32_t fenceCcu = 0;
    PE_parse_boot_argn("fccu", &fenceCcu, sizeof(fenceCcu));
    native_adreno_fence_ccu_flush = fenceCcu ? 1u : 0u;
    const uint32_t chosenDyn = readChosenU32("elden-a830-dyn", 0u);
    if (chosenDyn == 2u) {
        native_adreno_dyn_mode = 2;
        board.pool_mib = 1536;
    } else if (chosenDyn == 1u) {
        native_adreno_dyn_mode = 1;
        board.pool_mib = 0;
    } else if (experiment & 32) {
        native_adreno_dyn_mode = 1;
        board.pool_mib = 0;
    } else if (experiment & 64) {
        native_adreno_dyn_mode = 2;
        board.pool_mib = 1536;
    } else {
        native_adreno_dyn_mode = 0;
        if (experiment & 16) board.pool_mib = 1536;
        else if (experiment & 2) board.pool_mib = 512;
    }
    if (experiment & 4) board.smmu_actlr = 0x303;
    Adreno830KnobDefaults(&board.knobs);
    /* Phase 2C Wave 1a: default to A830ProfileNative (2: HWCG + OOB_GPU clear + full RBBM/SMMU fault IRQs),
     * with instant boot-arg override pagani-gpu-profile=<0|1|2>, pagani-gpu-ifpc=<0|1>, pagani-gpu-slumber=<0|1|2>. */
    board.knobs.profile = A830ProfileNative;
    uint32_t reqProfile = board.knobs.profile;
    if (PE_parse_boot_argn("pagani-gpu-profile", &reqProfile, sizeof(reqProfile)) && reqProfile < A830ProfileCount)
        board.knobs.profile = reqProfile;
    uint32_t reqIfpc = board.knobs.ifpc;
    if (PE_parse_boot_argn("pagani-gpu-ifpc", &reqIfpc, sizeof(reqIfpc)) && reqIfpc <= 1)
        board.knobs.ifpc = reqIfpc;
    uint32_t reqSlumber = board.knobs.slumber;
    if (PE_parse_boot_argn("pagani-gpu-slumber", &reqSlumber, sizeof(reqSlumber)) && reqSlumber <= 2)
        board.knobs.slumber = reqSlumber;
    /* Runtime GPU power control via /chosen u32 `elden-a830-pwr` (default 0 -> identical to v26) with a830x bits 10..12 fallback:
     *   bit 0 (1) / a830x 0x0400 -> ifpc=1 (autonomous HW GX collapse; CX+SMMU+GMU stay ON)
     *   bit 1 (2) / a830x 0x0800 -> screenoff=2 (screenSlumber=CxKeep while screen off & idle >= 1 s)
     *   bit 2 (4) / a830x 0x1000 -> slumber=2 (always-on CxKeep slumber after idleMs)
     *   bit 3 (8)                -> screenoff|=8 (screenSlumber=Full CX collapse + SMMU TLB power guards + SPI 710/712 mask + host DDR floor 0) */
    uint32_t pwrMask = readChosenU32("elden-a830-pwr", 0u);
    uint32_t rotDiag = readChosenU32("elden-rot-diag", 0u);
    PE_parse_boot_argn("rot-diag", &rotDiag, sizeof(rotDiag));
    __atomic_store_n(&gEldenRotDiag, rotDiag ? 1u : 0u, __ATOMIC_RELEASE);
    uint32_t p3Adapt = readChosenU32("elden-a830-adapt", 1u);
    PE_parse_boot_argn("a830-adapt", &p3Adapt, sizeof(p3Adapt));
    __atomic_store_n(&elden_a830_p3_adapt, p3Adapt ? 1u : 0u, __ATOMIC_RELEASE);
    const uint32_t metalFlags =
        (readChosenU32("elden-scanout-seed-bump", 0u) ? 1u : 0u) |
        (readChosenU32("elden-pass-trace", 0u) ? 2u : 0u) |
        (rotDiag ? 4u : 0u) |
        (readChosenU32("elden-scanout-cover", 0u) ? 8u : 0u) |
        ((readChosenU32("elden-tu-debug", 0u) & 0xffffu) << 16);
    __atomic_store_n(&gEldenMetalFlags, metalFlags, __ATOMIC_RELEASE);
    if (rotDiag) printf("ELDEN-ROT-DIAG: enabled=1 metalFlags=0x%x\n", metalFlags);
    if (experiment & 0x400u) pwrMask |= 1u;
    if (experiment & 0x800u) pwrMask |= 2u;
    if (experiment & 0x1000u) pwrMask |= 4u;
    if (pwrMask & 1u) board.knobs.ifpc = 1u;
    if (pwrMask & 2u) board.knobs.screenoff |= 2u;
    if (pwrMask & 4u) board.knobs.slumber = 2u;
    if (pwrMask & 8u) board.knobs.screenoff |= 10u;
    if (board.knobs.slumber == 1u) board.knobs.slumber = 0u;
    const uint32_t effPwrMask = (board.knobs.ifpc ? 1u : 0u) | ((board.knobs.screenoff & 2u) ? 2u : 0u) |
                                (board.knobs.slumber == 2u ? 4u : 0u) | ((board.knobs.screenoff & 8u) ? 8u : 0u);
    __atomic_store_n(&elden_a830_pwr_mask, effPwrMask, __ATOMIC_RELEASE);
    board.knobs.actlr = board.smmu_actlr;
    if (experiment & 128) {
        board.knobs.cohtest = 1;
        native_adreno_owned_coherent = 1;
    } else {
        native_adreno_owned_coherent = 0;
    }
    uint32_t gpuDcvs = (experiment & 256) ? 1u : 0u;
    PE_parse_boot_argn("gpudcvs", &gpuDcvs, sizeof(gpuDcvs));
    board.knobs.ddr_boot = board.ddr_levels - 1;
    /* When gpuDcvs is active, release permanent host VDD_CX/VDD_MX turbo overdrive (rails=0 -> LOW_SVS;
     * GMU votes its own CX/MX via GPU RSC) and drop host+GMU DDR floor from level 7 (18.6 GB/s) to
     * level 2 (5.29 GB/s, 21.1 GB/s 4ch — well below ACV perfmode while feeding 120 Hz dual-DSI + UFS). */
    if (gpuDcvs >= 1) {
        board.knobs.rails = 0;
        board.knobs.ddr_floor = (gpuDcvs >= 2) ? 1 : 2;
    } else {
        board.knobs.ddr_floor = board.knobs.ddr_boot;
    }
    uint32_t gpuRails = board.knobs.rails;
    if (PE_parse_boot_argn("gpurails", &gpuRails, sizeof(gpuRails)) && gpuRails <= 1)
        board.knobs.rails = gpuRails;
    uint32_t gpuDdrFloor = board.knobs.ddr_floor;
    if (PE_parse_boot_argn("gpuddrfloor", &gpuDdrFloor, sizeof(gpuDdrFloor)) && gpuDdrFloor < board.ddr_levels)
        board.knobs.ddr_floor = gpuDdrFloor;
    board.knobs.perf = 1;
    uint32_t requestedLevel = 0, oppFlipMode = 0;
    if (PE_parse_boot_argn("elden-a830-opp", &requestedLevel, sizeof(requestedLevel)) &&
        requestedLevel >= 1 && (requestedLevel <= 7 ||
        (requestedLevel <= 14 && PE_parse_boot_argn("elden-flip", &oppFlipMode, sizeof(oppFlipMode)) && oppFlipMode == 1)))
        board.knobs.perf = requestedLevel;
    /* Above 734 MHz the GMU needs ACD (A830Dcvs: 734 MHz ceiling while ACD is off). Levels 10..14 tell the AOP ACD is on and send
     * the ACD table; if either step is refused the ceiling stays 734 MHz. */
    const bool acdLevel = board.knobs.perf >= 10;
    board.knobs.va = 4;
    uint32_t apertureGiB = 0;
    if (PE_parse_boot_argn("elden-a830-va", &apertureGiB, sizeof(apertureGiB)) && apertureGiB == 16)
        board.knobs.va = apertureGiB;
    board.knobs.speedbin = 1;
    board.knobs.hfi = 1;
    board.knobs.maxlevel = acdLevel ? board.knobs.perf : 14;
    board.knobs.acd = acdLevel ? 1 : 0;
    board.knobs.dcvs = gpuDcvs ? 1 : 0;
    board.knobs.trace = 0;
    uint32_t flipMode = 0;
    if (PE_parse_boot_argn("elden-flip", &flipMode, sizeof(flipMode)) && flipMode == 1)
        board.knobs.irq = 1;
    board.flags = (experiment & 1) ? 0u : 1u << Adreno830KnobCoherent;
    if (experiment & 8) board.knobs.llcc = 1;
    printf("ELDEN-A830-METAL: board x=%#x pwr=%#x profile=%u ifpc=%u slumber=%u screenoff=%u fence-ccu=%u coherent=%s cohtest=%u owned-coh=%u dyn=%u pool=%u actlr=%#x llcc=%u dcvs=%u rails=%u ddr-floor=%u\n",
           experiment, effPwrMask, board.knobs.profile, board.knobs.ifpc, board.knobs.slumber, board.knobs.screenoff,
           native_adreno_fence_ccu_flush, (experiment & 1) ? "selftest" : "forced-0",
           board.knobs.cohtest, native_adreno_owned_coherent, native_adreno_dyn_mode,
           board.pool_mib, board.knobs.actlr, board.knobs.llcc, board.knobs.dcvs, board.knobs.rails, board.knobs.ddr_floor);
}

IOReturn allocateZapMetadata(void *, size_t size, void **cpu, uint64_t *physical, void **handle)
{
    if (!cpu || !physical || !handle || !size || size > A830ZapPageBytes) return kIOReturnBadArgument;
    if (elden_a830_metal_metadata(cpu, physical)) return kIOReturnNoMemory;
    /* Per-boot page retained until tablet reset. */
    *handle = *cpu;
    return kIOReturnSuccess;
}

void releaseZapMetadata(void *, void *) {}
}

extern "C" const A830ZapMemoryOps *EldenAdreno830MetalZapMemory(void)
{
    static A830ZapMemoryOps ops;
    ops = *A830ZapKernelMemory();
    ops.metadataAlloc = allocateZapMetadata;
    ops.metadataFree = releaseZapMetadata;
    return &ops;
}

extern "C" void elden_a830_metal_start(void)
{
    static bool started;
    if (__atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL)) return;
    uint32_t soc = elden_a830_metal_soc_id();
    if (!soc) {
        printf("ELDEN-A830-METAL: SoC identity unavailable\n");
        return;
    }
    gBoard = static_cast<Adreno830Board *>(IOMallocZeroData(sizeof(Adreno830Board)));
    if (!gBoard) {
        printf("ELDEN-A830-METAL: board alloc failed\n");
        return;
    }
    Adreno830Board &board = *gBoard;
    fillBoard(board, soc);
    printf("ELDEN-A830-METAL: start chip=%08x soc=%u vaGiB=%u opp=%u\n",
        board.chip_id, board.soc_id, unsigned(board.knobs.va), unsigned(board.knobs.perf));
    IOReturn result = adreno830_start(&board);
    const auto &reported = adreno830_status;
    printf("ELDEN-A830-METAL: result=%08x stage=%u step=%x reason=%x\n",
        unsigned(result), unsigned(reported.stage), unsigned(reported.step), unsigned(reported.reason));
    printf("ELDEN-A830-METAL: reg=%llx value=%llx expect=%llx\n",
        static_cast<unsigned long long>(reported.reg), static_cast<unsigned long long>(reported.value),
        static_cast<unsigned long long>(reported.expect));
    if (result == kIOReturnSuccess && reported.stage == A830SRunning) {
        const auto &test = a830_selftest_last;
        printf("ELDEN-A830-METAL: CP selftest expected=%08x actual=%08x fence=%u\n",
            unsigned(A830SelfTestScratchValue), test.scratch, test.fence);
        // I/O coherence in effect (NativeAdrenoVm, set from the S8 tests or a forced knob), the tests' ceiling, the QMP/ACD step.
        const auto &coh = test.coherence;
        printf("ELDEN-A830-COH: io_coherent=%u limit=%u v4=%u v9a=%u v9b=%u v9c=%u to=%u qmp=%u owned_coh=%u dyn=%u\n",
            unsigned(native_adreno_io_coherent), unsigned(reported.coh_limit),
            unsigned(coh.v4), unsigned(coh.v9a), unsigned(coh.v9b), unsigned(coh.v9c), unsigned(coh.timed_out),
            unsigned(reported.qmp), unsigned(native_adreno_owned_coherent), unsigned(native_adreno_dyn_mode));
        printf("ELDEN-A830-POOL: mib=%u pooled=%u fallback=%u used=%u peak=%u scattered=%u spans=%u imp-spans=%u dyn=%u dyn-spans=%u dyn-used=%u dyn-peak=%u\n",
            native_adreno_pool_stats[0], native_adreno_pool_stats[1], native_adreno_pool_stats[2],
            native_adreno_pool_stats[3], native_adreno_pool_stats[4], native_adreno_pool_stats[5],
            native_adreno_pool_stats[6], native_adreno_pool_stats[7],
            native_adreno_dyn_stats[0], native_adreno_dyn_stats[1], native_adreno_dyn_stats[2], native_adreno_dyn_stats[3]);
        printf("ELDEN-A830-VM-TABLES: pages=%u/%u/%u/%u sw_cp=%u sw_cpu=%u vms=%u/%u/%u/%u err=0x%x/%u\n",
            native_adreno_table_pages[0], native_adreno_table_pages[1], native_adreno_table_pages[2], native_adreno_table_pages[3],
            native_adreno_table_switches[0], native_adreno_table_switches[1], native_adreno_table_switches[2],
            native_adreno_table_switches[3], native_adreno_table_switches[4], native_adreno_table_switches[5],
            native_adreno_table_switches[6], native_adreno_table_switches[7]);
    if (board.knobs.irq)
            printf("ELDEN-A830-IRQ: selftest attach=%08x readback=%04x irq_count=%llu fence_irqs=%llu wake_us=%u\n",
                test.attach_result, test.readback, static_cast<unsigned long long>(test.irq_count),
                static_cast<unsigned long long>(test.fence_irqs), test.wake_us);
        elden_a830_preempt_report();
    }
}

extern "C" void elden_a830_perf_report(void)
{
    const auto &status = adreno830_status;
    const uint64_t policy = __atomic_load_n(&status.aux[0], __ATOMIC_RELAXED);
    printf("ELDEN-A830-PERF: mhz=%u level=%u bus=%u votes=%u vote-failures=%u "
        "submits=%llu retired=%llu waits=%llu wait-timeouts=%llu late-wakeups=%llu fence-irqs=%llu faults=%u smmu=%u gmu=%u recoveries=%u "
        "profile=%u ceiling-mhz=%u sensor-c=%u coh=%u\n",
        status.mhz, status.gmu_level, status.bus_level, status.votes, status.vote_failures,
        static_cast<unsigned long long>(status.submits), static_cast<unsigned long long>(status.retired),
        static_cast<unsigned long long>(status.waits), static_cast<unsigned long long>(status.wait_timeouts),
        static_cast<unsigned long long>(status.late_wakeups), static_cast<unsigned long long>(status.fence_irqs),
        status.faults, status.smmu_faults,
        status.gmu_faults, status.recoveries, unsigned(status.profile),
        unsigned((policy >> 16) & 0xffff), unsigned(policy >> A830StatusTempShift), unsigned(native_adreno_io_coherent));
    printf("ELDEN-A830-POOL: mib=%u pooled=%u fallback=%u used=%u peak=%u scattered=%u spans=%u imp-spans=%u dyn=%u dyn-spans=%u dyn-used=%u dyn-peak=%u\n",
        native_adreno_pool_stats[0], native_adreno_pool_stats[1], native_adreno_pool_stats[2],
        native_adreno_pool_stats[3], native_adreno_pool_stats[4], native_adreno_pool_stats[5],
        native_adreno_pool_stats[6], native_adreno_pool_stats[7],
        native_adreno_dyn_stats[0], native_adreno_dyn_stats[1], native_adreno_dyn_stats[2], native_adreno_dyn_stats[3]);
    printf("ELDEN-A830-VM-TABLES: pages=%u/%u/%u/%u sw_cp=%u sw_cpu=%u vms=%u/%u/%u/%u err=0x%x/%u\n",
        native_adreno_table_pages[0], native_adreno_table_pages[1], native_adreno_table_pages[2], native_adreno_table_pages[3],
        native_adreno_table_switches[0], native_adreno_table_switches[1], native_adreno_table_switches[2],
        native_adreno_table_switches[3], native_adreno_table_switches[4], native_adreno_table_switches[5],
        native_adreno_table_switches[6], native_adreno_table_switches[7]);
    printf("ELDEN-A830-IMPORT: calls=%llu refused=%llu live=%llu freeRef=%llu",
        static_cast<unsigned long long>(native_adreno_import_diag[0]),
        static_cast<unsigned long long>(native_adreno_import_diag[1]),
        static_cast<unsigned long long>(native_adreno_import_live[0]),
        static_cast<unsigned long long>(native_adreno_import_live[1]));
    for (unsigned i = 0; i < 8; ++i) {
        const uint64_t va = native_adreno_import_live[3 + i * 4];
        const uint64_t pb = native_adreno_import_live[3 + i * 4 + 1];
        const uint64_t st = native_adreno_import_live[3 + i * 4 + 3];
        if (!va && !pb) continue;
        printf(" [%u:%lluK@%llx:s%u]", unsigned(pb >> 40),
               static_cast<unsigned long long>((pb & ((1ULL << 40) - 1)) >> 10),
               static_cast<unsigned long long>(va), unsigned(st));
    }
    printf("\n");
    printf("ELDEN-A830-PRIO: set=%llu hi_set=%llu hi=%llu lo=%llu yield=%llu cap=%llu pace=%llu bypass=%llu err=%llu\n",
        static_cast<unsigned long long>(native_adreno_prio_stats[0]),
        static_cast<unsigned long long>(native_adreno_prio_stats[7]),
        static_cast<unsigned long long>(native_adreno_prio_stats[1]),
        static_cast<unsigned long long>(native_adreno_prio_stats[2]),
        static_cast<unsigned long long>(native_adreno_prio_stats[3]),
        static_cast<unsigned long long>(native_adreno_prio_stats[4]),
        static_cast<unsigned long long>(native_adreno_prio_stats[8]),
        static_cast<unsigned long long>(native_adreno_prio_stats[5]),
        static_cast<unsigned long long>(native_adreno_prio_stats[6]));
    printf("ELDEN-A830-P3: ndef=%llu/%lluus exp=%llu hvy_in=%llu ahead=%llu/%lluus rema=%llu hvy=%llu\n",
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_stats[0], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_stats[1], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_stats[2], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_stats[3], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_stats[4], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_stats[5], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_stats[6], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_stats[7], __ATOMIC_RELAXED)));
    printf("ELDEN-A830-P3B: adapt=%u fits=%llu over=%llu shiv=%llu unp=%llu gexp=%llu hvy0=%llu oth=%llu off=%llu\n",
        unsigned(__atomic_load_n(&elden_a830_p3_adapt, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_admit[0], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_admit[1], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_admit[2], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_admit[3], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_admit[4], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_admit[5], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_admit[6], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_p3_admit[7], __ATOMIC_RELAXED)));
    printf("ELDEN-A830-SURF: sub=%llu wr=%llu rd=%llu haz=%llu cap=%llu hwm=%llu rb0=%llu rb1=%llu\n",
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_surf_stats[0], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_surf_stats[1], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_surf_stats[2], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_surf_stats[3], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_surf_stats[4], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_surf_stats[5], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_surf_stats[6], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_surf_stats[7], __ATOMIC_RELAXED)));
    {
        uint32_t l120[12] = {};
        adreno830_dcvs_light120_report(l120);
        printf("ELDEN-A830-L120: en=%u allow=%u streak=%u win=%u exit=%u busy=%u rema=%u gap=%u rb=%u rs=%u ri=%u rk=%u om=%llu\n",
            l120[0], l120[1], l120[2], l120[3], l120[4], l120[5], l120[6], l120[7],
            l120[8], l120[9], l120[10], l120[11],
            static_cast<unsigned long long>(__atomic_load_n(&native_adreno_l120_omit, __ATOMIC_RELAXED)));
    }
    printf("ELDEN-A830-IMP-US: task=%llu/%lluus surf=%llu/%lluus assoc=%llu/%lluus fail=%llu free=%lluus q=%u\n",
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_imp_stats[0], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_imp_stats[1], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_imp_stats[2], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_imp_stats[3], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_imp_stats[4], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_imp_stats[5], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_imp_stats[6], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_imp_stats[7], __ATOMIC_RELAXED)),
        __atomic_load_n(&native_adreno_quarantined_bos, __ATOMIC_RELAXED));
    printf("ELDEN-A830-VM-US: own=%llu/%lluus impEx=%llu/%lluus/%llu impSh=%llu/%lluus/%llu unmS=%llu/%lluus unmL=%llu/%lluus/%llu\n",
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[0][0], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[0][1], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[1][0], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[1][1], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[1][2], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[2][0], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[2][1], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[2][2], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[3][0], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[3][1], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[4][0], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[4][1], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&native_adreno_vm_kind_us[4][2], __ATOMIC_RELAXED)));
    native_adreno_report_clients();
    native_adreno_report_rot_trace();
    if (gBoard && gBoard->knobs.irq)
        printf("ELDEN-A830-IRQ: live irq_off=0x%08x irqs=%llu fence_irqs=%llu late_wakeups=%llu\n",
            __atomic_load_n(&status.irq_off, __ATOMIC_RELAXED),
            static_cast<unsigned long long>(__atomic_load_n(&status.irqs, __ATOMIC_RELAXED)),
            static_cast<unsigned long long>(__atomic_load_n(&status.fence_irqs, __ATOMIC_RELAXED)),
            static_cast<unsigned long long>(__atomic_load_n(&status.late_wakeups, __ATOMIC_RELAXED)));
    elden_a830_preempt_report();
    elden_a830_pwr_report();
}

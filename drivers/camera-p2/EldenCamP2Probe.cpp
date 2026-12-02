/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (elden / SM8750P) Dual Camera Subsystem Phase 2 XNU/IOKit Probe for iPadOS 24B156.
 *
 * Safety & footprint invariants:
 *   1. Camera hardware (PMIC/clocks/CCI/CSIPHY/sensors) is 100% INERT (0 mW idle) unless
 *      /chosen "elden-cam" >= 3, boot-arg "elden-cam" >= 3, or userspace opens kern.elden_cam_ctl.
 *      Only the 2-slot (~29.9 MiB) contiguous RDI0 DMA pool is pre-reserved at boot before RAM fragments.
 *   2. Zero static C++ constructors; zero FP/SIMD (-mgeneral-regs-only).
 *   3. All runtime state heap-allocated via IOMallocZeroData (__DATA_rw <= 64 B).
 *   4. Reuses Phase 1 WL2868C + CCI + Sensor bring-up and safe shared I2C10 leasing with AW99706
 *      display backlight (never resets I2C10; serializes GCC+0x52010 via weak sm8750_gcc_vote_owner).
 *   5. Bounded 4-frame RDI capture with hard per-frame timeout, Bayer variance & NV12 crop check,
 *      and strict reverse teardown of sensor / CSID / IFE / CSIPHY / PMIC / clocks (DMA pool retained). */

#include "EldenCamP2Probe.h"
#include "EldenCamWire.h"
#include "EldenCamCsiphy.h"
#include "EldenCamIfeRdi.h"
#include "EldenCamModes.h"
#include "EldenCamCci.h"
#include "EldenCamSensor.h"
#include "EldenWl2868c.h"
#include "EldenGt9764.h"
#include "EldenBacklightResources.h"
#include "EldenMm0Arbiter.h"
#include "GeniI2c.h"
#include "Sm8750Rpmh.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <string.h>

extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
__attribute__((weak)) volatile uint32_t sm8750_qup2_se2_owner;
__attribute__((weak_import)) int elden_mm0_set_vote(uint32_t client_bit, int active);
__attribute__((weak_import)) int elden_mmcx_set_vote(uint32_t client_bit, uint32_t vlvl);
__attribute__((weak_import)) int elden_disp_mm0_set(int active);
__attribute__((weak_import)) int elden_iris_is_active(void);
__attribute__((weak_import)) void elden_sleeptcs_command(const char *args);
__attribute__((weak_import)) extern volatile uint32_t pagani_screen_state;
extern uint32_t elden_psci_ss3_inhibit __attribute__((weak_import));
extern uint32_t elden_psci_in_ss3 __attribute__((weak_import));
void elden_bind_ncc0(unsigned core);
}

namespace {

constexpr uint32_t kGccCam2OwnerTag            = 0x43414d32u; /* 'CAM2' */
constexpr uint32_t kSe2CamOwnerTag             = 0x43414d57u; /* 'CAMW' (shared QUP2 SE2 / I2C10 lock) */
constexpr uint64_t kGccBasePa                  = ELDEN_BL_GCC_BASE;
constexpr uint32_t kGccMapBytes                = 0xb0000u;
constexpr uint64_t kCamBistMclkBasePa          = 0x01760000ULL;
constexpr uint32_t kCamBistMclkBytes           = 0x6000u;
constexpr uint64_t kCamCcBasePa                = 0x0ade0000ULL;
constexpr uint32_t kCamCcBytes                 = 0x20000u;
constexpr uint64_t kAppsSmmuBasePa             = 0x15000000ULL;
constexpr uint32_t kAppsSmmuBytes              = 0x00100000u;

/* Verified GCC camera CBCRs (gcc-sm8750.c). */
constexpr uint32_t kGccCamBistMclkAhbCbcr      = 0xa0004u;
constexpr uint32_t kGccCameraAhbCbcr           = 0x26004u;
constexpr uint32_t kGccCameraHfAxiCbcr         = 0x26014u;
constexpr uint32_t kGccCameraSfAxiCbcr         = 0x26024u;
constexpr uint32_t kGccCameraXoCbcr            = 0x26034u;

/* Verified CAM_CC TAYCAN_ELU PLL offsets & registers (camcc-sm8750.c, clk-alpha-pll.c). */
constexpr uint32_t kCamCcPll0Base              = 0x00000u; /* 1200 MHz (EVEN=600M, ODD=400M) */
constexpr uint32_t kCamCcPll3Base              = 0x03000u; /* 720.56 MHz (EVEN=360.28M -> TFE0) */
constexpr uint32_t kPllOffMode                 = 0x00u;
constexpr uint32_t kPllOffOpmode               = 0x04u;
constexpr uint32_t kPllOffState                = 0x08u;
constexpr uint32_t kPllOffStatus               = 0x0cu;
constexpr uint32_t kPllOffLVal                 = 0x10u;
constexpr uint32_t kPllOffAlphaVal             = 0x14u;
constexpr uint32_t kPllOffUserCtl              = 0x18u;
constexpr uint32_t kPllOffUserCtlU             = 0x1cu;
constexpr uint32_t kPllOffConfigCtl            = 0x20u;
constexpr uint32_t kPllOffConfigCtlU           = 0x24u;
constexpr uint32_t kPllOffConfigCtlU1          = 0x28u;
constexpr uint32_t kPllOutCtrl                 = 1u << 0;
constexpr uint32_t kPllResetN                  = 1u << 2;
constexpr uint32_t kPllLockDet                 = 1u << 31;
constexpr uint32_t kPllOpmodeRun               = 1u;
constexpr uint32_t kPllCalLVal                 = 0x44u; /* TRION_PLL_CAL_VAL << 16 */

/* Verified CAM_CC RCG, CBCR, and GDSC registers (camcc-sm8750.c). */
constexpr uint32_t kCamCcCsidCsiphyRxCbcr      = 0x10020u;
constexpr uint32_t kCamCcCsi3PhyTimerCmdRcgr   = 0x10064u;
constexpr uint32_t kCamCcCsi3PhyTimerCbcr      = 0x1007cu;
constexpr uint32_t kCamCcCsiphy3Cbcr           = 0x10080u;
constexpr uint32_t kCamCcCsi4PhyTimerCmdRcgr   = 0x10084u;
constexpr uint32_t kCamCcCsi4PhyTimerCbcr      = 0x1009cu;
constexpr uint32_t kCamCcCsiphy4Cbcr           = 0x100a0u;
constexpr uint32_t kCamCcFastAhbCmdRcgr        = 0x100dcu;
constexpr uint32_t kCamCcSlowAhbCmdRcgr        = 0x10100u;
constexpr uint32_t kCamCcTfe0Gdscr             = 0x11004u;
constexpr uint32_t kCamCcTfe0CmdRcgr           = 0x11018u;
constexpr uint32_t kCamCcTfe0MainCbcr          = 0x11030u;
constexpr uint32_t kCamCcCamnocRtTfe0MainCbcr  = 0x11040u;
constexpr uint32_t kCamCcTfe0MainFastAhbCbcr   = 0x11060u;
constexpr uint32_t kCamCcCphyRxCmdRcgr         = 0x11068u;
constexpr uint32_t kCamCcTfe1CmdRcgr           = 0x11098u;
constexpr uint32_t kCamCcCamnocRtTfe1MainCbcr  = 0x110c0u;
constexpr uint32_t kCamCcTfe2CmdRcgr           = 0x11100u;
constexpr uint32_t kCamCcCamnocRtTfe2MainCbcr  = 0x11128u;
constexpr uint32_t kCamCcCci0CmdRcgr           = 0x1126cu;
constexpr uint32_t kCamCcCci0Cbcr              = 0x11284u;
constexpr uint32_t kCamCcCci1CmdRcgr           = 0x11288u;
constexpr uint32_t kCamCcCci1Cbcr              = 0x112a0u;
constexpr uint32_t kCamCcCsidCmdRcgr           = 0x112c0u;
constexpr uint32_t kCamCcCsidCbcr              = 0x112d8u;
constexpr uint32_t kCamCcCamnocRtAxiCmdRcgr    = 0x112e8u;
constexpr uint32_t kCamCcCamnocRtAxiCbcr       = 0x11300u;
constexpr uint32_t kCamCcCamnocNrtAxiCbcr      = 0x11310u;
constexpr uint32_t kCamCcCamnocDcdXoCbcr       = 0x11320u;
constexpr uint32_t kCamCcCamnocXoCbcr          = 0x11324u;
constexpr uint32_t kCamCcQdssDebugXoCbcr       = 0x11348u;
constexpr uint32_t kCamCcTitanTopGdscr         = 0x1134cu;
constexpr uint32_t kCamCcCoreAhbCbcr           = 0x11360u;
constexpr uint32_t kCamCcXoCmdRcgr             = 0x11364u;
constexpr uint32_t kCamCcGdscClkCbcr           = 0x1137cu;
constexpr uint32_t kCamCcSleepClkCbcr          = 0x11398u;
constexpr uint32_t kCamCcCamTopFastAhbCbcr     = 0x1139cu;
constexpr uint32_t kCamCcCamTopAhbCbcr         = 0x113acu;
constexpr uint32_t kCamCcDrvXoCbcr             = 0x113c0u;
constexpr uint32_t kCamCcDrvAhbCbcr            = 0x113c4u;

/* SM8750 APPS SMMUv2 registers (verified live on TB322FC: 132 SMRGs, 83 CBs, 36-bit IAS/OAS). */
constexpr uint32_t kSmmuGr0Idr0                = 0x0020u;
constexpr uint32_t kSmmuGr0Idr1                = 0x0024u;
constexpr uint32_t kSmmuGr0Idr2                = 0x0028u;
constexpr uint32_t kSmmuGr0SmrBase             = 0x0800u;
constexpr uint32_t kSmmuGr0S2crBase            = 0x0c00u;
constexpr uint32_t kSmmuGr1CbarBase            = 0x1000u;
constexpr uint32_t kSmmuGr1Cba2rBase           = 0x1800u;
constexpr uint32_t kSmmuCbSctlr                = 0x000u;
constexpr uint32_t kSmmuCbTcr2                 = 0x010u;
constexpr uint32_t kSmmuCbTtbr0                = 0x020u;
constexpr uint32_t kSmmuCbTtbr1                = 0x028u;
constexpr uint32_t kSmmuCbTcr                  = 0x030u;
constexpr uint32_t kSmmuCbMair0                = 0x038u;
constexpr uint32_t kSmmuCbMair1                = 0x03cu;
constexpr uint32_t kSmmuCbFsr                  = 0x058u;
constexpr uint32_t kSmmuCbFar                  = 0x060u;
constexpr uint32_t kSmmuCbFsynr0               = 0x068u;
constexpr uint32_t kSmmuCbTlbiasid             = 0x610u;
constexpr uint32_t kSmmuCbTlbsync              = 0x7f0u;
constexpr uint32_t kSmmuCbTlbstatus            = 0x7f4u;
constexpr uint32_t kSmmuMaxSmrg                = 132u;
constexpr uint32_t kSmmuMinSlot                = 20u; /* Leave 0..19 for Boot/Touch/WiFi/Iris/Audio/Sensors */
constexpr uint32_t kSmmuMinCb                  = 9u;  /* Leave CB0..8 for Boot/WiFi/Iris */
constexpr uint32_t kSmmuPrefCbHi               = 78u; /* Leave CB79..82 for Sensors */
constexpr uint32_t kSmmuPrefAsid               = 4u;  /* Unused (WiFi=1, Iris=2, Sensors=3) */
constexpr uint32_t kSmmuFaultMask              = 0xc00001feu;

/* Strict 4 KiB Stage-1 L1->L2->L3 SMMU isolation layout for CAMSS SID 0x1c00:
 *   - 3 DMA slots at 32-bit IOVAs 0x1000_0000, 0x1200_0000, 0x1400_0000 (all under L1[0]).
 *   - Each slot maps ONLY its exact 4 KiB pages (3828 pages = 15,679,488 B) followed by >17 MiB
 *     of unmapped L3+L2 guard space; ALL other IOVAs (including kernel/zone/pmap) are unmapped.
 *   - Total table footprint: 1 L1 + 1 L2 + (3 * 8) L3 = 26 pages (104 KiB), non-contiguous 4 KiB! */
constexpr uint64_t kCamSmmuIovaBase            = 0x10000000ULL;
constexpr uint64_t kCamSmmuSlotStride          = 0x02000000ULL; /* 32 MiB/slot */
constexpr uint32_t kCamSmmuL3PerSlot           = 8u;            /* 8 * 2 MiB = 16 MiB >= 15,679,488 B */
constexpr uint32_t kCamSmmuTotalPtPages        = 2u + ELDEN_CAM_DMA_POOL_SLOTS * kCamSmmuL3PerSlot;
constexpr uint64_t kSmmuL3LeafAttr             = (3ULL << 53) | (1ULL << 11) | (1ULL << 10) |
                                                 (3ULL << 8)  | (1ULL << 6)  | 3ULL;

/* Verified CAM_BIST_MCLK_CC registers (cambistmclkcc-sm8750.c). */
constexpr uint32_t kCamBistMclk3CmdRcgr        = 0x4054u;
constexpr uint32_t kCamBistMclk3Cbcr           = 0x406cu;
constexpr uint32_t kCamBistMclk4CmdRcgr        = 0x4070u;
constexpr uint32_t kCamBistMclk4Cbcr           = 0x4088u;
constexpr uint32_t kCamBistSleepCbcr           = 0x40f8u;

/* GENI SE2 (I2C10) status/admission registers. */
constexpr uint32_t kGeniStatus                 = 0x40u;
constexpr uint32_t kGeniSStatusIrq             = 0x640u;
constexpr uint32_t kGeniTxFifoStatus           = 0x800u;
constexpr uint32_t kGeniGsiEventEn             = 0xe18u;
constexpr uint32_t kGeniPrimaryActive          = 1u << 0;
constexpr uint32_t kGeniSecondaryActive        = 1u << 12;
constexpr uint32_t kGeniPrimaryRxIrq           = 1u << 7;
constexpr uint32_t kGeniSecondaryRxLast        = 1u << 27;
constexpr uint32_t kGeniFifoCountMask          = 0x1ffffffu;

/* TLMM CFG/IO layout. */
constexpr uint32_t kTlmmPullNone               = 0u;
constexpr uint32_t kTlmmPullDown               = 1u;
constexpr uint32_t kTlmmPullUp                 = 3u;
constexpr uint32_t kTlmmFuncShift              = 2u;
constexpr uint32_t kTlmmDriveShift             = 6u;
constexpr uint32_t kTlmmOe                     = 1u << 9;
constexpr uint32_t kTlmmEgpioPresent           = 1u << 11;
constexpr uint32_t kTlmmEgpioEnable            = 1u << 12;
constexpr uint32_t kTlmmI2cPull                = 1u << 13;
constexpr uint32_t kTlmmOwnedMask              = 0x3fffu;
constexpr uint32_t kTlmmIoOut                  = 1u << 1;

enum P2Win {
    P2WinGcc = 0,
    P2WinI2c10 = 1,
    P2WinGpioPmicRst = 2,
    P2WinCamBist = 3,
    P2WinCamCc = 4,
    P2WinCci0 = 5,
    P2WinCci1 = 6,
    P2WinGpioRearRst = 7,
    P2WinGpioFrontRst = 8,
    P2WinGpioMclk3 = 9,
    P2WinGpioMclk4 = 10,
    P2WinGpioCci0Sda = 11,
    P2WinGpioCci0Scl = 12,
    P2WinGpioCci1Sda = 13,
    P2WinGpioCci1Scl = 14,
    P2WinCsiphy3 = 15,
    P2WinCsiphy4 = 16,
    P2WinCsid0 = 17,
    P2WinVfe0 = 18,
    P2WinAppsSmmu = 19,
    P2WinCount = 20,
};

constexpr uint32_t kSavedGeniRegs[11] = {
    GENI_DMA_MODE, GENI_TX_PACK0, GENI_TX_PACK1,
    GENI_RX_PACK0, GENI_RX_PACK1, GENI_BYTE_GRAN, GENI_TX_WATERMARK,
    GENI_M_IRQ_EN, GENI_SE_IRQ_EN, GENI_TX_LEN, GENI_RX_LEN,
};

constexpr uint32_t kWrap2Branches[5] = {
    0x232a0u, 0x2329cu, 0x23298u, 0x232b4u, 0x1e27cu,
};

struct P2ProbeState;

struct WinCtx {
    P2ProbeState *st;
    P2Win win;
};

struct P2ProbeState {
    unsigned mode;
    bool completed;
    IOLock *lock;

    IOMemoryMap *maps[P2WinCount];
    uintptr_t bases[P2WinCount];
    uint32_t sizes[P2WinCount];

    EldenWl2868c pmic;
    EldenCamCci cci0;
    EldenCamCci cci1;
    WinCtx cci0Ctx;
    WinCtx cci1Ctx;
    WinCtx phy3Ctx;
    WinCtx phy4Ctx;
    EldenCamSensor rearSensor;
    EldenCamSensor frontSensor;
    EldenGt9764 vcm;
    EldenCamCsiphy csiphy;
    EldenCamIfeRdi ife;

    uint32_t timerClkHz;
    bool pll0Ready;
    bool pll3Ready;
    bool pll0StartedByUs;
    bool pll3StartedByUs;

    struct {
        bool valid;
        bool hasMm0;
        bool hasMm1;
        bool arbHeld;
        bool arbHandledRails;
        uint32_t mxcAddr;
        uint32_t mmcxAddr;
        uint32_t mmcxActiveHlvl;
        uint32_t mmcxIdleHlvl;
        uint32_t mm0Addr;
        uint32_t mm1Addr;
    } rpmh;

    struct {
        bool active;
        uint32_t slot;
        uint32_t cb;
        uint32_t cbOff;
        uint32_t asid;
        uint64_t ptPa;
    } smmu;

    GeniI2c geni;
    uint32_t savedGeni[11];
    uint32_t savedRcg;
    uint32_t addedVotes;
    bool rootChanged;
    bool votesChanged;
    bool engineChanged;
    bool se2Locked;
    bool ss3Inhibited;
    bool camActiveHeld;

    EldenCamP2ProbeStatus status;
};

/* Minimal __DATA_rw footprint: 4 B + 8 B + 4 B (+ weak merged symbols) <= 64 B. */
static volatile uint32_t gP2Started;
static P2ProbeState *gP2State;
static volatile uint32_t gCamActiveCount;

static unsigned readConfigU32(const char *key, unsigned fallback)
{
    unsigned v = fallback;
    DTEntry chosen = nullptr;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
        const void *prop = nullptr;
        unsigned int size = 0;
        if (SecureDTGetProperty(chosen, key, &prop, &size) == kSuccess &&
            prop && size >= sizeof(uint32_t)) {
            uint32_t raw = 0;
            memcpy(&raw, prop, sizeof(raw));
            return static_cast<unsigned>(raw);
        }
    }
    if (PE_parse_boot_argn(key, &v, sizeof(v))) return v;
    return fallback;
}

static uint32_t mmioRd(const P2ProbeState *st, P2Win w, uint32_t off)
{
    const unsigned idx = static_cast<unsigned>(w);
    if (idx >= P2WinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return UINT32_MAX;
    }
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return v;
}

static void mmioWr(const P2ProbeState *st, P2Win w, uint32_t off, uint32_t val)
{
    const unsigned idx = static_cast<unsigned>(w);
    if (idx >= P2WinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return;
    }
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(st->bases[idx] + off) : "memory");
}

static uint64_t mmioRd64(const P2ProbeState *st, P2Win w, uint32_t off)
{
    const unsigned idx = static_cast<unsigned>(w);
    if (idx >= P2WinCount || (off & 7u) || off + 8u > st->sizes[idx] || !st->bases[idx]) {
        return UINT64_MAX;
    }
    uint64_t v = 0;
    __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return v;
}

static void mmioWr64(const P2ProbeState *st, P2Win w, uint32_t off, uint64_t val)
{
    const unsigned idx = static_cast<unsigned>(w);
    if (idx >= P2WinCount || (off & 7u) || off + 8u > st->sizes[idx] || !st->bases[idx]) {
        return;
    }
    __asm__ volatile("str %0, [%1]\n\tdsb sy" :: "r"(val), "r"(st->bases[idx] + off) : "memory");
}

static void cleanDcacheRange(const void *va, size_t bytes)
{
    if (!va || bytes == 0u) return;
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~static_cast<uintptr_t>(63u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(va) + bytes;
    while (p < end) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
        p += 64u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void cleanInvalidateDcacheRange(const void *va, size_t bytes)
{
    if (!va || bytes == 0u) return;
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~static_cast<uintptr_t>(63u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(va) + bytes;
    while (p < end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += 64u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void delayUs(void *, unsigned us)
{
    if (us >= 2000u) IOSleep(us / 1000u);
    else if (us > 0u) IODelay(us);
}

static void unmapWindows(P2ProbeState *st)
{
    for (unsigned i = 0u; i < P2WinCount; ++i) {
        OSSafeReleaseNULL(st->maps[i]);
        st->bases[i] = 0u;
        st->sizes[i] = 0u;
    }
}

static bool mapWindows(P2ProbeState *st)
{
    static const struct { uint64_t pa; uint32_t bytes; } kWinDesc[P2WinCount] = {
        [P2WinGcc]          = { kGccBasePa, kGccMapBytes },
        [P2WinI2c10]        = { ELDEN_BL_SE_BASE, ELDEN_BL_SE_BYTES },
        [P2WinGpioPmicRst]  = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_WL2868C_RESET_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P2WinCamBist]      = { kCamBistMclkBasePa, kCamBistMclkBytes },
        [P2WinCamCc]        = { kCamCcBasePa, kCamCcBytes },
        [P2WinCci0]         = { ELDEN_CCI0_PA, ELDEN_CCI_MMIO_BYTES },
        [P2WinCci1]         = { ELDEN_CCI1_PA, ELDEN_CCI_MMIO_BYTES },
        [P2WinGpioRearRst]  = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_S5KJNS_RESET_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P2WinGpioFrontRst] = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_GC08A8_RESET_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P2WinGpioMclk3]    = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_S5KJNS_MCLK_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P2WinGpioMclk4]    = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_GC08A8_MCLK_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P2WinGpioCci0Sda]  = { ELDEN_BL_TLMM_BASE + 113ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P2WinGpioCci0Scl]  = { ELDEN_BL_TLMM_BASE + 114ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P2WinGpioCci1Sda]  = { ELDEN_BL_TLMM_BASE + 117ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P2WinGpioCci1Scl]  = { ELDEN_BL_TLMM_BASE + 118ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P2WinCsiphy3]      = { ELDEN_CSIPHY3_PA, ELDEN_CSIPHY_MMIO_BYTES },
        [P2WinCsiphy4]      = { ELDEN_CSIPHY4_PA, ELDEN_CSIPHY_MMIO_BYTES },
        [P2WinCsid0]        = { ELDEN_CSID0_PA, ELDEN_CSID_FULL_MMIO_BYTES },
        [P2WinVfe0]         = { ELDEN_VFE0_PA, ELDEN_VFE_FULL_MMIO_BYTES },
        [P2WinAppsSmmu]     = { kAppsSmmuBasePa, kAppsSmmuBytes },
    };

    for (unsigned i = 0u; i < P2WinCount; ++i) {
        IODeviceMemory *mem = IODeviceMemory::withRange(kWinDesc[i].pa, kWinDesc[i].bytes);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        const uintptr_t va = map ? map->getVirtualAddress() : 0u;
        if (!va || (va & 3u) || map->getPhysicalAddress() != kWinDesc[i].pa ||
            map->getLength() < kWinDesc[i].bytes) {
            OSSafeReleaseNULL(map);
            unmapWindows(st);
            return false;
        }
        st->maps[i] = map;
        st->bases[i] = va;
        st->sizes[i] = kWinDesc[i].bytes;
    }
    return true;
}

static int gccVoteLock(bool acquire)
{
    if (!acquire) {
        uint32_t expected = kGccCam2OwnerTag;
        return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
    }
    for (unsigned i = 0u; i < 500u; ++i) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kGccCam2OwnerTag, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 0;
        }
        IODelay(10);
    }
    return -16;
}

static int se2LeaseLock(bool acquire)
{
    if (!acquire) {
        uint32_t expected = kSe2CamOwnerTag;
        return __atomic_compare_exchange_n(&sm8750_qup2_se2_owner, &expected, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
    }
    for (unsigned i = 0u; i < 50u; ++i) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_qup2_se2_owner, &expected, kSe2CamOwnerTag, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 0;
        }
        IODelay(2);
    }
    for (unsigned i = 0u; i < 250u; ++i) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_qup2_se2_owner, &expected, kSe2CamOwnerTag, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 0;
        }
        IOSleep(2);
    }
    return -16;
}

static int applyTlmmPin(const P2ProbeState *st, P2Win w, uint8_t func, uint8_t driveMa,
                        uint8_t pull, bool output, bool outHigh)
{
    const uint32_t before = mmioRd(st, w, 0u);
    if (before == UINT32_MAX) return -5;
    const uint32_t drive = (driveMa >= 2u && driveMa <= 16u) ? ((uint32_t)driveMa / 2u - 1u) : 0u;
    uint32_t ctl = (before & ~kTlmmOwnedMask) |
                   (pull & 3u) |
                   (((uint32_t)func & 15u) << kTlmmFuncShift) |
                   (drive << kTlmmDriveShift);
    if (output) ctl |= kTlmmOe;
    if (before & kTlmmEgpioPresent) ctl |= kTlmmEgpioPresent | kTlmmEgpioEnable;
    if (output) mmioWr(st, w, 4u, outHigh ? kTlmmIoOut : 0u);
    mmioWr(st, w, 0u, ctl);
    const uint32_t after = mmioRd(st, w, 0u);
    const uint32_t check = kTlmmOwnedMask & ~(kTlmmEgpioPresent | kTlmmI2cPull);
    return ((after & check) == (ctl & check)) ? 0 : -5;
}

/* ==================== Safe Shared I2C10 Lease Layer ==================== */

static uint32_t geniSeRead(void *ctx, uint32_t reg)
{
    return mmioRd(static_cast<const P2ProbeState *>(ctx), P2WinI2c10, reg);
}

static void geniSeWrite(void *ctx, uint32_t reg, uint32_t val)
{
    mmioWr(static_cast<const P2ProbeState *>(ctx), P2WinI2c10, reg, (reg == GENI_SE_IRQ_EN) ? 0u : val);
}

static bool i2c10HwIdle(const P2ProbeState *st, bool checkIrq)
{
    const uint32_t status = mmioRd(st, P2WinI2c10, kGeniStatus);
    const uint32_t gsi    = mmioRd(st, P2WinI2c10, kGeniGsiEventEn);
    const uint32_t dma    = mmioRd(st, P2WinI2c10, GENI_DMA_MODE);
    const uint32_t tx     = mmioRd(st, P2WinI2c10, kGeniTxFifoStatus);
    const uint32_t rx     = mmioRd(st, P2WinI2c10, GENI_RX_FIFO_STATUS);
    if (status == UINT32_MAX || gsi == UINT32_MAX || dma == UINT32_MAX ||
        tx == UINT32_MAX || rx == UINT32_MAX) {
        return false;
    }
    if ((status & (kGeniPrimaryActive | kGeniSecondaryActive)) || gsi || dma ||
        (tx & kGeniFifoCountMask) || (rx & kGeniFifoCountMask)) {
        return false;
    }
    if (checkIrq) {
        const uint32_t mIrq = mmioRd(st, P2WinI2c10, GENI_M_IRQ_STATUS);
        const uint32_t sIrq = mmioRd(st, P2WinI2c10, kGeniSStatusIrq);
        if (mIrq == UINT32_MAX || sIrq == UINT32_MAX) return false;
        if (mIrq & ~(GENI_M_TX_WATERMARK | kGeniPrimaryRxIrq)) return false;
        if (sIrq & ~kGeniSecondaryRxLast) return false;
    }
    return true;
}

static void i2c10ReleaseLease(P2ProbeState *st)
{
    if (st->engineChanged) {
        for (unsigned n = 0u; n < 500u && !i2c10HwIdle(st, false); ++n) IODelay(2);
        mmioWr(st, P2WinI2c10, GENI_SE_IRQ_EN, 0u);
        for (unsigned i = 0u; i < 11u; ++i) {
            if (kSavedGeniRegs[i] != GENI_SE_IRQ_EN) {
                mmioWr(st, P2WinI2c10, kSavedGeniRegs[i], st->savedGeni[i]);
            }
        }
        const uint32_t mIrq = mmioRd(st, P2WinI2c10, GENI_M_IRQ_STATUS);
        if (mIrq != UINT32_MAX && (mIrq & kGeniPrimaryRxIrq)) {
            mmioWr(st, P2WinI2c10, GENI_M_IRQ_CLEAR, kGeniPrimaryRxIrq | GENI_M_RX_WATERMARK | GENI_M_RX_LAST);
        }
        mmioWr(st, P2WinI2c10, GENI_SE_IRQ_EN, st->savedGeni[8]);
        st->engineChanged = false;
    }
    if (st->votesChanged) {
        if (gccVoteLock(true) == 0) {
            const uint32_t live = mmioRd(st, P2WinGcc, ELDEN_BL_GCC_VOTE);
            if (live != UINT32_MAX) {
                uint32_t drop = st->addedVotes;
                if (live & ELDEN_BL_GCC_SIBLINGS) drop &= ~ELDEN_BL_GCC_COMMON;
                const uint32_t next = live & ~drop;
                if (next != live) mmioWr(st, P2WinGcc, ELDEN_BL_GCC_VOTE, next);
            }
            (void)gccVoteLock(false);
        }
        st->addedVotes = 0u;
        st->votesChanged = false;
    }
    if (st->rootChanged) {
        const uint32_t live = mmioRd(st, P2WinGcc, ELDEN_BL_GCC_RCG);
        if (live != UINT32_MAX) {
            mmioWr(st, P2WinGcc, ELDEN_BL_GCC_RCG, (live & ~2u) | (st->savedRcg & 2u));
        }
        st->rootChanged = false;
    }
    if (st->se2Locked) {
        (void)se2LeaseLock(false);
        st->se2Locked = false;
    }
}

static int i2c10AcquireLease(P2ProbeState *st, uint8_t addr7)
{
    st->rootChanged = false;
    st->votesChanged = false;
    st->engineChanged = false;
    st->se2Locked = false;
    st->addedVotes = 0u;

    if (se2LeaseLock(true) != 0) return -16;
    st->se2Locked = true;

    st->savedRcg = mmioRd(st, P2WinGcc, ELDEN_BL_GCC_RCG);
    if (st->savedRcg == UINT32_MAX || (st->savedRcg & 1u)) {
        i2c10ReleaseLease(st);
        return -16;
    }
    if (!(st->savedRcg & 2u)) {
        mmioWr(st, P2WinGcc, ELDEN_BL_GCC_RCG, st->savedRcg | 2u);
        st->rootChanged = true;
    }
    bool rootUp = false;
    for (unsigned n = 0u; n < 1000u; ++n) {
        const uint32_t r = mmioRd(st, P2WinGcc, ELDEN_BL_GCC_RCG);
        if (r != UINT32_MAX && ((r & (2u | (1u << 31))) == 2u)) {
            rootUp = true;
            break;
        }
        IODelay(1);
    }
    if (!rootUp) {
        i2c10ReleaseLease(st);
        return -110;
    }

    if (gccVoteLock(true) != 0) {
        i2c10ReleaseLease(st);
        return -16;
    }
    const uint32_t live = mmioRd(st, P2WinGcc, ELDEN_BL_GCC_VOTE);
    if (live == UINT32_MAX) {
        (void)gccVoteLock(false);
        i2c10ReleaseLease(st);
        return -5;
    }
    const uint32_t want = ELDEN_BL_GCC_COMMON | ELDEN_BL_GCC_SE_VOTE;
    st->addedVotes = want & ~live;
    const uint32_t next = live | want;
    if (next != live) mmioWr(st, P2WinGcc, ELDEN_BL_GCC_VOTE, next);
    const bool ok = (mmioRd(st, P2WinGcc, ELDEN_BL_GCC_VOTE) == next);
    const int uerr = gccVoteLock(false);
    if (!ok || uerr != 0) {
        i2c10ReleaseLease(st);
        return -5;
    }
    st->votesChanged = (st->addedVotes != 0u);

    for (unsigned i = 0u; i < 5u; ++i) {
        bool up = false;
        for (unsigned n = 0u; n < 1000u; ++n) {
            const uint32_t v = mmioRd(st, P2WinGcc, kWrap2Branches[i]);
            if (v != UINT32_MAX && (!(v & (1u << 31)) || (v & 2u))) {
                up = true;
                break;
            }
            IODelay(1);
        }
        if (!up) {
            i2c10ReleaseLease(st);
            return -19;
        }
    }

    bool idle = false;
    for (unsigned retry = 0u; retry < 10u; ++retry) {
        if (i2c10HwIdle(st, true)) {
            idle = true;
            break;
        }
        IOSleep(5);
    }
    if (!idle) {
        i2c10ReleaseLease(st);
        return -16;
    }

    const uint32_t fw     = mmioRd(st, P2WinI2c10, GENI_FW_REVISION);
    const uint32_t ifDis  = mmioRd(st, P2WinI2c10, GENI_IF_DISABLE);
    const uint32_t clkCfg = mmioRd(st, P2WinI2c10, GENI_CLK_CFG);
    const uint32_t scl    = mmioRd(st, P2WinI2c10, GENI_SCL_COUNTERS);
    if (((fw >> 8) & 0xffu) != GENI_PROTO_I2C || (ifDis & 1u) ||
        !(clkCfg & 1u) || clkCfg == UINT32_MAX || !scl || scl == UINT32_MAX) {
        i2c10ReleaseLease(st);
        return -19;
    }

    for (unsigned i = 0u; i < 11u; ++i) {
        st->savedGeni[i] = mmioRd(st, P2WinI2c10, kSavedGeniRegs[i]);
    }
    st->engineChanged = true;
    mmioWr(st, P2WinI2c10, GENI_SE_IRQ_EN, 0u);
    const GeniIo gio = { geniSeRead, geniSeWrite, st };
    uint32_t cfg = 0u;
    if (geni_i2c_prepare(&st->geni, &gio, addr7, &cfg) != 0) {
        i2c10ReleaseLease(st);
        return -19;
    }
    return 0;
}

static int i2c10XferLocked(P2ProbeState *st, uint8_t addr7, uint8_t reg, uint8_t *val, bool writing)
{
    int rc = i2c10AcquireLease(st, addr7);
    if (rc != 0) return rc;

    const int startRc = writing ? geni_i2c_start_write(&st->geni, reg, *val)
                                : geni_i2c_start_read(&st->geni, reg);
    if (startRc != 0) {
        i2c10ReleaseLease(st);
        return -16;
    }

    int pollRc = GeniPending;
    for (unsigned stage = 0u; stage < 3u; ++stage) {
        for (unsigned n = 0u; n < 1000u; ++n) {
            pollRc = geni_i2c_poll(&st->geni);
            if (pollRc != GeniPending) break;
            IODelay(10);
        }
        if (pollRc != GeniPending) break;
        pollRc = geni_i2c_timeout(&st->geni);
        if (pollRc != GeniPending) break;
    }

    const uint8_t rxByte = st->geni.data;
    const uint8_t geniErr = st->geni.error;
    i2c10ReleaseLease(st);

    if (pollRc != GeniDone) {
        return (pollRc == GeniPending || geniErr == GeniErrTimeout) ? -110 : -5;
    }
    if (!writing) *val = rxByte;
    return 0;
}

static int pmicI2cRead8(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    auto *st = static_cast<P2ProbeState *>(ctx);
    IOLockLock(st->lock);
    const int rc = i2c10XferLocked(st, addr, reg, val, false);
    IOLockUnlock(st->lock);
    return rc;
}

static int pmicI2cWrite8(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    auto *st = static_cast<P2ProbeState *>(ctx);
    IOLockLock(st->lock);
    const int rc = i2c10XferLocked(st, addr, reg, &val, true);
    IOLockUnlock(st->lock);
    return rc;
}

static int pmicSetReset(void *ctx, bool assertReset)
{
    auto *st = static_cast<P2ProbeState *>(ctx);
    return applyTlmmPin(st, P2WinGpioPmicRst, 0u, 2u, kTlmmPullNone, true, !assertReset);
}

/* ==================== CAM_CC / CAMSS Clock & GDSC Control ==================== */

static uint32_t rpmhMapRd(void *ctx, uint32_t off)
{
    const uintptr_t base = *static_cast<const uintptr_t *>(ctx);
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}

static void rpmhMapWr(void *ctx, uint32_t off, uint32_t val)
{
    const uintptr_t base = *static_cast<const uintptr_t *>(ctx);
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(base + off) : "memory");
}

static int camssVoteRpmh(P2ProbeState *st)
{
    constexpr uint64_t kCmdDbPa = 0x81c60000ULL;
    constexpr uint32_t kCmdDbSz = 0x00020000u;
    constexpr uint64_t kRscPa   = 0x16520000ULL;
    constexpr uint32_t kRscSz   = 0x00010000u;

    memset(&st->rpmh, 0, sizeof(st->rpmh));

    auto *db = static_cast<Sm8750CmdDb *>(IOMallocZeroData(sizeof(Sm8750CmdDb)));
    if (!db) return -12;

    IODeviceMemory *dbMem = IODeviceMemory::withRange(kCmdDbPa, kCmdDbSz);
    IOMemoryMap *dbMap = dbMem ? dbMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(dbMem);
    if (!dbMap || !dbMap->getVirtualAddress()) {
        OSSafeReleaseNULL(dbMap);
        IOFreeData(db, sizeof(*db));
        return -12;
    }
    uintptr_t dbVa = dbMap->getVirtualAddress();
    Sm8750RpmhIo dbIo = { &dbVa, rpmhMapRd, nullptr, nullptr };
    int rc = Sm8750CmdDbCopy(&dbIo, db);
    OSSafeReleaseNULL(dbMap);
    if (rc != 0) {
        printf("ELDEN-CAM-P2: rpmh cmd-db copy fail rc=%d\n", rc);
        IOFreeData(db, sizeof(*db));
        return rc;
    }

    Sm8750RpmhArc mxc = {}, mmcx = {};
    unsigned mxcCnt = 0u, mmcxCnt = 0u;
    if (Sm8750CmdDbArc(db, "mxc.lvl", &mxc.addr, mxc.vlvl, &mxcCnt) != 0 ||
        Sm8750CmdDbArc(db, "mmcx.lvl", &mmcx.addr, mmcx.vlvl, &mmcxCnt) != 0) {
        printf("ELDEN-CAM-P2: rpmh cmd-db mxc/mmcx lookup fail\n");
        IOFreeData(db, sizeof(*db));
        return -19;
    }
    mxc.count = (uint8_t)mxcCnt; mxc.present = 1u;
    mmcx.count = (uint8_t)mmcxCnt; mmcx.present = 1u;

    uint32_t mxcHlvl = 0u, mmcxHlvl = 0u, mmcxIdleHlvl = 0u;
    if (Sm8750RpmhArcLevel(&mxc, ELDEN_MXC_VLVL_ACTIVE, &mxcHlvl) != 0) Sm8750RpmhArcTop(&mxc, &mxcHlvl);
    if (Sm8750RpmhArcLevel(&mmcx, ELDEN_MMCX_VLVL_ACTIVE, &mmcxHlvl) != 0) Sm8750RpmhArcTop(&mmcx, &mmcxHlvl);
    /* Match Display dark-standby floor (0x30 MIN_SVS) — never 0x40 which leaks standby power. */
    if (Sm8750RpmhArcLevel(&mmcx, ELDEN_MMCX_VLVL_DARK, &mmcxIdleHlvl) != 0) mmcxIdleHlvl = 0u;

    uint32_t mm0Addr = 0u, mm0Unit = 0u, mm1Addr = 0u, mm1Unit = 0u;
    uint16_t mm0Width = 0u, mm1Width = 0u;
    uint8_t mm0Vcd = 0u, mm1Vcd = 0u;
    const bool hasMm0 = (Sm8750CmdDbBcm(db, "MM0", &mm0Addr, &mm0Unit, &mm0Width, &mm0Vcd) == 0 && mm0Unit && mm0Width);
    const bool hasMm1 = (Sm8750CmdDbBcm(db, "MM1", &mm1Addr, &mm1Unit, &mm1Width, &mm1Vcd) == 0 && mm1Unit && mm1Width);

    /* CSIPHY3/4 analog VRM regulators (sm8750-lenovo-elden.dts):
     *   CSIPHY3 (Rear S5KJNS):  vreg_l1f_0p88 ("ldof1", 880 mV) + vreg_l3g_1p2 ("ldog3", 1200 mV)
     *   CSIPHY4 (Front GC08A8): vreg_l3i_0p88 ("ldoi3", 880 mV) + vreg_l3g_1p2 ("ldog3", 1200 mV) */
    struct { const char *name; uint32_t mv; uint32_t addr; int rc; } vrms[3] = {
        { "ldof1",  880u, 0u, -19 },
        { "ldog3", 1200u, 0u, -19 },
        { "ldoi3",  880u, 0u, -19 },
    };
    for (unsigned i = 0u; i < 3u; ++i) {
        if (Sm8750CmdDbVrm(db, vrms[i].name, &vrms[i].addr) != 0) {
            vrms[i].addr = 0u;
        }
    }
    IOFreeData(db, sizeof(*db));

    st->rpmh.valid = true;
    st->rpmh.hasMm0 = hasMm0;
    st->rpmh.hasMm1 = hasMm1;
    st->rpmh.mxcAddr = mxc.addr;
    st->rpmh.mmcxAddr = mmcx.addr;
    st->rpmh.mmcxActiveHlvl = mmcxHlvl;
    st->rpmh.mmcxIdleHlvl = mmcxIdleHlvl;
    st->rpmh.mm0Addr = mm0Addr;
    st->rpmh.mm1Addr = mm1Addr;

    /* Coordinate shared MM0 / mmcx.lvl / mxc.lvl / SLEEP_TCS via the multi-client arbiter.
     * When a backend is registered, the arbiter disarms SLEEP_TCS, invalidates stale HW
     * shadows after Dark-SS3, and raises mxc + mmcx + MM0 atomically. Otherwise fall back
     * to explicit SLEEP_TCS disarm + direct RPMh active writes. */
    const int arbRc = elden_pwr_arbiter_acquire(ELDEN_PWR_CLIENT_CAMERA, true,
                                                ELDEN_MMCX_VLVL_ACTIVE,
                                                ELDEN_MXC_VLVL_ACTIVE, true);
    if (arbRc < 0) {
        printf("ELDEN-CAM-P2: pwr arbiter acquire fail rc=%d\n", arbRc);
        st->rpmh.valid = false;
        return arbRc;
    }
    st->rpmh.arbHeld = true;
    st->rpmh.arbHandledRails = (arbRc == ELDEN_PWR_ARB_OK);

    IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscPa, kRscSz);
    IOMemoryMap *rscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(rscMem);
    if (!rscMap || !rscMap->getVirtualAddress()) {
        OSSafeReleaseNULL(rscMap);
        (void)elden_pwr_arbiter_release(ELDEN_PWR_CLIENT_CAMERA);
        st->rpmh.arbHeld = false;
        st->rpmh.arbHandledRails = false;
        st->rpmh.valid = false;
        return -12;
    }
    uintptr_t rscVa = rscMap->getVirtualAddress();
    Sm8750RpmhIo rscIo = { &rscVa, rpmhMapRd, rpmhMapWr, delayUs };
    Sm8750RpmhResult res = {};
    if (!st->rpmh.arbHandledRails) {
        const bool screenOff = (&pagani_screen_state == nullptr) ||
                               ((__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u);
        if (screenOff && elden_sleeptcs_command != nullptr) {
            elden_sleeptcs_command("disarm");
        }
        const Sm8750RpmhCmd mxcCmd[1] = { { mxc.addr, mxcHlvl } };
        rc = Sm8750RpmhWriteActive(&rscIo, mxcCmd, 1u, 0x1u, &res);
        if (rc != 0) {
            printf("ELDEN-CAM-P2: rpmh mxc fail rc=%d step=%u tcs=%u st=%#x\n", rc, res.step, res.tcs, res.status);
            OSSafeReleaseNULL(rscMap);
            (void)elden_pwr_arbiter_release(ELDEN_PWR_CLIENT_CAMERA);
            st->rpmh.arbHeld = false;
            st->rpmh.valid = false;
            return rc;
        }
        const int mmcxArbRc = (elden_mmcx_set_vote != nullptr)
            ? elden_mmcx_set_vote(ELDEN_PWR_CLIENT_CAMERA, ELDEN_MMCX_VLVL_ACTIVE)
            : -19;
        if (mmcxArbRc != 0) {
            const Sm8750RpmhCmd mmcxCmd[1] = { { mmcx.addr, mmcxHlvl } };
            rc = Sm8750RpmhWriteActive(&rscIo, mmcxCmd, 1u, 0x1u, &res);
            if (rc != 0) {
                printf("ELDEN-CAM-P2: rpmh mmcx fail rc=%d step=%u tcs=%u st=%#x\n", rc, res.step, res.tcs, res.status);
                OSSafeReleaseNULL(rscMap);
                (void)elden_pwr_arbiter_release(ELDEN_PWR_CLIENT_CAMERA);
                st->rpmh.arbHeld = false;
                st->rpmh.valid = false;
                return rc;
            }
        }
        const int mm0ArbRc = (elden_mm0_set_vote != nullptr)
            ? elden_mm0_set_vote(ELDEN_PWR_CLIENT_CAMERA, 1)
            : ((elden_disp_mm0_set != nullptr) ? elden_disp_mm0_set(1) : -19);
        if (mm0ArbRc != 0 && hasMm0) {
            uint64_t peak = (15000000ULL * mm0Width) / 32ULL;
            uint64_t vote = (peak * 1000ULL) / mm0Unit;
            if (vote < 1ULL) vote = 1ULL;
            if (vote > 0x3fffULL) vote = 0x3fffULL;
            const Sm8750RpmhCmd bcm0[1] = { { mm0Addr, Sm8750BcmCommand(1, 1, (uint32_t)vote, (uint32_t)vote) } };
            (void)Sm8750RpmhWriteActive(&rscIo, bcm0, 1u, 0x1u, &res);
        }
    }
    if (hasMm1) {
        uint64_t peak = (15000000ULL * mm1Width) / 32ULL;
        uint64_t vote = (peak * 1000ULL) / mm1Unit;
        if (vote < 1ULL) vote = 1ULL;
        if (vote > 0x3fffULL) vote = 0x3fffULL;
        const Sm8750RpmhCmd bcm1[1] = { { mm1Addr, Sm8750BcmCommand(1, 1, (uint32_t)vote, (uint32_t)vote) } };
        (void)Sm8750RpmhWriteActive(&rscIo, bcm1, 1u, 0x1u, &res);
    }
    /* Vote CSIPHY3/4 analog VRM supplies (voltage in mV @ +0, HPM=7 @ +8, enable=1 @ +4).
     * Never disable shared rails on teardown (shared with DSI and PCIe0/Wi-Fi). */
    for (unsigned i = 0u; i < 3u; ++i) {
        if (!vrms[i].addr) continue;
        const Sm8750RpmhCmd vrmCmds[3] = {
            { vrms[i].addr + 0x0u, vrms[i].mv },
            { vrms[i].addr + 0x8u, 7u /* PMIC5_LDO_MODE_HPM */ },
            { vrms[i].addr + 0x4u, 1u /* ENABLE */ },
        };
        vrms[i].rc = Sm8750RpmhWriteActive(&rscIo, vrmCmds, 3u, 0x7u, &res);
    }
    OSSafeReleaseNULL(rscMap);
    IODelay(500);
    printf("ELDEN-CAM-P2: rpmh OK arb=%u mxc=%#x(hlvl=%u) mmcx=%#x(hlvl=%u) mm0=%u mm1=%u "
           "ldof1=%#x(%d) ldog3=%#x(%d) ldoi3=%#x(%d)\n",
           (unsigned)st->rpmh.arbHandledRails, mxc.addr, mxcHlvl, mmcx.addr, mmcxHlvl,
           (unsigned)hasMm0, (unsigned)hasMm1,
           vrms[0].addr, vrms[0].rc, vrms[1].addr, vrms[1].rc, vrms[2].addr, vrms[2].rc);
    return 0;
}

static bool camssUnvoteRpmh(P2ProbeState *st)
{
    if (!st || !st->rpmh.valid) return false;
    constexpr uint64_t kRscPa = 0x16520000ULL;
    constexpr uint32_t kRscSz = 0x00010000u;

    bool mm0Dropped = false;

    /* Always drop camera-exclusive MM1 BCM vote. */
    if (st->rpmh.hasMm1 && st->rpmh.mm1Addr) {
        IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscPa, kRscSz);
        IOMemoryMap *rscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(rscMem);
        if (rscMap && rscMap->getVirtualAddress()) {
            uintptr_t rscVa = rscMap->getVirtualAddress();
            Sm8750RpmhIo rscIo = { &rscVa, rpmhMapRd, rpmhMapWr, delayUs };
            Sm8750RpmhResult res = {};
            const Sm8750RpmhCmd bcm1Off[1] = { { st->rpmh.mm1Addr, Sm8750BcmCommand(1, 0, 0u, 0u) } };
            (void)Sm8750RpmhWriteActive(&rscIo, bcm1Off, 1u, 0x1u, &res);
            OSSafeReleaseNULL(rscMap);
        }
    }

    if (st->rpmh.arbHandledRails) {
        /* Arbiter preserves MM0/mmcx/mxc if Display or Iris still votes, drops to Display's
         * 0x30 dark floor when scrOff==1, and re-arms deferred SLEEP_TCS when all idle. */
        (void)elden_pwr_arbiter_release(ELDEN_PWR_CLIENT_CAMERA);
        EldenPwrArbiterSnapshot snap = {};
        elden_pwr_arbiter_snapshot(&snap);
        mm0Dropped = !snap.mm0_hw_on;
        st->rpmh.arbHeld = false;
        st->rpmh.arbHandledRails = false;
    } else {
        if (st->rpmh.arbHeld) {
            (void)elden_pwr_arbiter_release(ELDEN_PWR_CLIENT_CAMERA);
            st->rpmh.arbHeld = false;
        }
        const bool screenOff = (&pagani_screen_state == nullptr) ||
                               ((__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u);
        const bool irisActive = (elden_iris_is_active != nullptr) && (elden_iris_is_active() != 0);

        bool mmcxHandled = false;
        if (elden_mm0_set_vote != nullptr) {
            if (elden_mm0_set_vote(ELDEN_PWR_CLIENT_CAMERA, 0) == 0) {
                mm0Dropped = (screenOff && !irisActive);
            }
        } else if (screenOff && !irisActive) {
            if (elden_disp_mm0_set != nullptr && elden_disp_mm0_set(0) == 0) {
                mm0Dropped = true;
            }
        }
        if (elden_mmcx_set_vote != nullptr && elden_mmcx_set_vote(ELDEN_PWR_CLIENT_CAMERA, 0u) == 0) {
            mmcxHandled = true;
        }

        IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscPa, kRscSz);
        IOMemoryMap *rscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(rscMem);
        if (rscMap && rscMap->getVirtualAddress()) {
            uintptr_t rscVa = rscMap->getVirtualAddress();
            Sm8750RpmhIo rscIo = { &rscVa, rpmhMapRd, rpmhMapWr, delayUs };
            Sm8750RpmhResult res = {};
            if (screenOff && !irisActive && !mm0Dropped && elden_mm0_set_vote == nullptr &&
                st->rpmh.hasMm0 && st->rpmh.mm0Addr) {
                const Sm8750RpmhCmd bcm0Off[1] = { { st->rpmh.mm0Addr, Sm8750BcmCommand(1, 0, 0u, 0u) } };
                if (Sm8750RpmhWriteActive(&rscIo, bcm0Off, 1u, 0x1u, &res) == 0) mm0Dropped = true;
            }
            if (screenOff && !irisActive && !mmcxHandled && st->rpmh.mmcxAddr) {
                const Sm8750RpmhCmd mmcxLow[1] = { { st->rpmh.mmcxAddr, st->rpmh.mmcxIdleHlvl } };
                (void)Sm8750RpmhWriteActive(&rscIo, mmcxLow, 1u, 0x1u, &res);
            }
            if (!irisActive && st->rpmh.mxcAddr) {
                const Sm8750RpmhCmd mxcOff[1] = { { st->rpmh.mxcAddr, 0u } };
                (void)Sm8750RpmhWriteActive(&rscIo, mxcOff, 1u, 0x1u, &res);
            }
            OSSafeReleaseNULL(rscMap);
        }
    }
    /* Shared VRM rails (ldof1/ldog3/ldoi3) intentionally kept enabled (shared w/ DSI & Wi-Fi). */
    st->rpmh.valid = false;
    return mm0Dropped;
}

static int enableCbcr(const P2ProbeState *st, P2Win w, uint32_t off)
{
    const uint32_t cur = mmioRd(st, w, off);
    if (cur == UINT32_MAX) {
        printf("ELDEN-CAM-P2: cbcr w=%u off=%#x rd=0xffffffff\n", (unsigned)w, off);
        return -5;
    }
    if (!(cur & 1u)) mmioWr(st, w, off, cur | 1u);
    /* Qualcomm BRANCH_HALT_VOTED / HW_CTL (bit 1): hardware gates CLK_OFF dynamically on demand. */
    if (cur & (1u << 1)) {
        IODelay(200);
        return 0;
    }
    uint32_t v = cur;
    for (unsigned n = 0u; n < 1000u; ++n) {
        v = mmioRd(st, w, off);
        if (v != UINT32_MAX && !(v & (1u << 31))) return 0;
        IODelay(5);
    }
    printf("ELDEN-CAM-P2: cbcr timeout w=%u off=%#x init=%#x last=%#x\n", (unsigned)w, off, cur, v);
    return -110;
}

static void disableCbcr(const P2ProbeState *st, P2Win w, uint32_t off)
{
    const uint32_t cur = mmioRd(st, w, off);
    if (cur != UINT32_MAX && (cur & 1u)) {
        mmioWr(st, w, off, cur & ~1u);
    }
}

static int enableGdsc(const P2ProbeState *st, uint32_t gdscrOff)
{
    /* Match camcc-sm8750.c: POLL_CFG_GDSCR | RETAIN_FF_ENABLE, en_rest=2, en_few=2, clk_dis=0xf. */
    constexpr uint32_t kGdscSwColl    = 1u << 0;
    constexpr uint32_t kGdscHwCtrl    = 1u << 1;
    constexpr uint32_t kGdscSwOver    = 1u << 2;
    constexpr uint32_t kGdscRetainFf  = 1u << 11;
    constexpr uint32_t kGdscWaitMask  = 0x00fff000u;
    constexpr uint32_t kGdscWaitVal   = 0x0022f000u; /* en_rest=2, en_few=2, clk_dis=0xf */
    constexpr uint32_t kCfgGdscPwrUp  = 1u << 16;    /* CFG_GDSCR (+4) BIT(16) */

    const uint32_t cur = mmioRd(st, P2WinCamCc, gdscrOff);
    if (cur == UINT32_MAX) {
        printf("ELDEN-CAM-P2: gdsc off=%#x rd=0xffffffff\n", gdscrOff);
        return -5;
    }
    const uint32_t prep = (cur & ~(kGdscWaitMask | kGdscHwCtrl | kGdscSwOver)) | kGdscWaitVal;
    if (prep != cur) mmioWr(st, P2WinCamCc, gdscrOff, prep);
    if (prep & kGdscSwColl) mmioWr(st, P2WinCamCc, gdscrOff, prep & ~kGdscSwColl);

    uint32_t cfg = 0u, gdscr = 0u;
    for (unsigned n = 0u; n < 2000u; ++n) {
        cfg = mmioRd(st, P2WinCamCc, gdscrOff + 4u);
        if (cfg != UINT32_MAX && (cfg & kCfgGdscPwrUp)) {
            IODelay(1);
            gdscr = mmioRd(st, P2WinCamCc, gdscrOff);
            if (gdscr != UINT32_MAX && !(gdscr & kGdscRetainFf)) {
                mmioWr(st, P2WinCamCc, gdscrOff, gdscr | kGdscRetainFf);
            }
            return 0;
        }
        IODelay(5);
    }
    gdscr = mmioRd(st, P2WinCamCc, gdscrOff);
    printf("ELDEN-CAM-P2: gdsc timeout off=%#x init=%#x last=%#x cfg=%#x\n", gdscrOff, cur, gdscr, cfg);
    return -110;
}

static void disableGdsc(const P2ProbeState *st, uint32_t gdscrOff)
{
    const uint32_t cur = mmioRd(st, P2WinCamCc, gdscrOff);
    if (cur != UINT32_MAX && !(cur & 1u)) {
        mmioWr(st, P2WinCamCc, gdscrOff, cur | 1u);
    }
}

static int enableCamCcPll(const P2ProbeState *st, uint32_t pllBase,
                          uint32_t lVal, uint32_t alphaVal, uint32_t userCtlVal,
                          bool *startedByUsOut)
{
    if (startedByUsOut) *startedByUsOut = false;

    const uint32_t mode = mmioRd(st, P2WinCamCc, pllBase + kPllOffMode);
    const uint32_t opmode = mmioRd(st, P2WinCamCc, pllBase + kPllOffOpmode);
    if (mode == UINT32_MAX || opmode == UINT32_MAX) return -5;

    if ((opmode & kPllOpmodeRun) && (mode & kPllOutCtrl) && (mode & kPllLockDet)) {
        return 0; /* Already configured, running, and locked */
    }

    /* Exact SM8750 TAYCAN_ELU sequence (clk_lucid_evo_pll_configure + alpha_pll_lucid_evo_enable,
     * proven on TB322FC VIDEO_CC_PLL0 in EldenIrisPower.c). */
    mmioWr(st, P2WinCamCc, pllBase + kPllOffOpmode, 0u);
    mmioWr(st, P2WinCamCc, pllBase + kPllOffMode, mode & ~kPllOutCtrl);
    mmioWr(st, P2WinCamCc, pllBase + kPllOffLVal, (kPllCalLVal << 16) | (lVal & 0xffffu));
    mmioWr(st, P2WinCamCc, pllBase + kPllOffAlphaVal, alphaVal);
    mmioWr(st, P2WinCamCc, pllBase + kPllOffConfigCtl, 0x19660387u);
    mmioWr(st, P2WinCamCc, pllBase + kPllOffConfigCtlU, 0x098060a0u);
    mmioWr(st, P2WinCamCc, pllBase + kPllOffConfigCtlU1, 0xb416cb20u);
    mmioWr(st, P2WinCamCc, pllBase + kPllOffUserCtl, userCtlVal);
    mmioWr(st, P2WinCamCc, pllBase + kPllOffUserCtlU, 0x00000002u);

    const uint32_t m1 = mmioRd(st, P2WinCamCc, pllBase + kPllOffMode);
    mmioWr(st, P2WinCamCc, pllBase + kPllOffMode, (m1 & ~kPllOutCtrl) | kPllResetN);
    mmioWr(st, P2WinCamCc, pllBase + kPllOffOpmode, kPllOpmodeRun);

    uint32_t mLock = 0u;
    for (unsigned us = 0u; us < 2000u; ++us) {
        mLock = mmioRd(st, P2WinCamCc, pllBase + kPllOffMode);
        if (mLock != UINT32_MAX && (mLock & kPllLockDet)) {
            mmioWr(st, P2WinCamCc, pllBase + kPllOffUserCtl, userCtlVal | 0x7u);
            mmioWr(st, P2WinCamCc, pllBase + kPllOffMode, mLock | kPllOutCtrl);
            if (startedByUsOut) *startedByUsOut = true;
            return 0;
        }
        IODelay(1);
    }

    printf("ELDEN-CAM-P2: pll lock timeout base=%#x mode=%#x op=%#x state=%#x st=%#x\n",
           pllBase, mLock,
           mmioRd(st, P2WinCamCc, pllBase + kPllOffOpmode),
           mmioRd(st, P2WinCamCc, pllBase + kPllOffState),
           mmioRd(st, P2WinCamCc, pllBase + kPllOffStatus));
    return -110;
}

static void disableCamCcPll(const P2ProbeState *st, uint32_t pllBase)
{
    /* Exact SM8750 TAYCAN_ELU standby sequence (matches Linux alpha_pll_lucid_evo_disable
     * and EldenIrisPower.c): clear OUTCTRL, gate outputs in USER_CTL[2:0], OPMODE=0 (STANDBY). */
    const uint32_t mode = mmioRd(st, P2WinCamCc, pllBase + kPllOffMode);
    if (mode != UINT32_MAX) {
        mmioWr(st, P2WinCamCc, pllBase + kPllOffMode, mode & ~kPllOutCtrl);
    }
    const uint32_t uctl = mmioRd(st, P2WinCamCc, pllBase + kPllOffUserCtl);
    if (uctl != UINT32_MAX) {
        mmioWr(st, P2WinCamCc, pllBase + kPllOffUserCtl, uctl & ~0x7u);
    }
    mmioWr(st, P2WinCamCc, pllBase + kPllOffOpmode, 0u);
}

static int configRcg2(const P2ProbeState *st, P2Win w, uint32_t cmdOff,
                      uint32_t srcSel, uint32_t hidDiv)
{
    /* Match clk_rcg2_shared_ops: assert ROOT_EN (BIT 1) while switching CFG_RCGR + UPDATE. */
    constexpr uint32_t kRcgUpdate  = 1u << 0;
    constexpr uint32_t kRcgForceEn = 1u << 1;
    constexpr uint32_t kRcgRootOff = 1u << 31;

    uint32_t cmd = mmioRd(st, w, cmdOff);
    const uint32_t cfg = mmioRd(st, w, cmdOff + 4u);
    if (cmd == UINT32_MAX || cfg == UINT32_MAX) return -5;

    const bool hadForce = (cmd & kRcgForceEn) != 0u;
    if (!hadForce) {
        mmioWr(st, w, cmdOff, cmd | kRcgForceEn);
        bool rootOn = false;
        for (unsigned n = 0u; n < 500u; ++n) {
            const uint32_t v = mmioRd(st, w, cmdOff);
            if (v != UINT32_MAX && ((v & (kRcgRootOff | kRcgForceEn)) == kRcgForceEn)) {
                rootOn = true;
                break;
            }
            IODelay(1);
        }
        if (!rootOn) {
            printf("ELDEN-CAM-P2: rcg force-en timeout w=%u off=%#x cmd=%#x\n",
                   (unsigned)w, cmdOff, mmioRd(st, w, cmdOff));
        }
    }

    const uint32_t nextCfg = (cfg & ~0x371fu) | ((srcSel & 7u) << 8) | (hidDiv & 0x1fu);
    mmioWr(st, w, cmdOff + 4u, nextCfg);
    cmd = mmioRd(st, w, cmdOff);
    mmioWr(st, w, cmdOff, cmd | kRcgUpdate);

    bool updated = false;
    uint32_t lastCmd = 0u;
    for (unsigned n = 0u; n < 500u; ++n) {
        lastCmd = mmioRd(st, w, cmdOff);
        if (lastCmd != UINT32_MAX && !(lastCmd & kRcgUpdate)) {
            updated = true;
            break;
        }
        IODelay(5);
    }

    if (!hadForce) {
        const uint32_t cur = mmioRd(st, w, cmdOff);
        if (cur != UINT32_MAX) mmioWr(st, w, cmdOff, cur & ~kRcgForceEn);
    }

    if (!updated) {
        printf("ELDEN-CAM-P2: rcg update timeout w=%u off=%#x src=%u div=%u cmd=%#x cfg=%#x\n",
               (unsigned)w, cmdOff, srcSel, hidDiv, lastCmd, mmioRd(st, w, cmdOff + 4u));
        return -110;
    }
    return 0;
}

static int camssClocksBringUp(P2ProbeState *st, enum EldenCciClkProfile *profileOut)
{
    /* 0. Vote RPMh mxc/mmcx + MM0/MM1 BCM + CSIPHY3/4 VRM rails before ungating camera clocks. */
    const int rpmhRc = camssVoteRpmh(st);
    if (rpmhRc != 0) return rpmhRc;

    /* 1. GCC camera AHB / XO branches first (HF_AXI & SF_AXI wait on TITAN_TOP GDSC handshake). */
    if (enableCbcr(st, P2WinGcc, kGccCamBistMclkAhbCbcr) != 0 ||
        enableCbcr(st, P2WinGcc, kGccCameraAhbCbcr) != 0 ||
        enableCbcr(st, P2WinGcc, kGccCameraXoCbcr) != 0) {
        return -19;
    }

    (void)enableCbcr(st, P2WinCamBist, kCamBistSleepCbcr);

    /* 2. CAM_CC critical branches. */
    (void)enableCbcr(st, P2WinCamCc, kCamCcDrvAhbCbcr);
    (void)enableCbcr(st, P2WinCamCc, kCamCcDrvXoCbcr);
    (void)enableCbcr(st, P2WinCamCc, kCamCcGdscClkCbcr);
    (void)enableCbcr(st, P2WinCamCc, kCamCcSleepClkCbcr);

    /* 3. Configure and lock CAM_CC_PLL0 (1200 MHz -> EVEN=600M, ODD=400M) and
     *    CAM_CC_PLL3 (720.56 MHz -> EVEN=360.28M for TFE0 / VFE0). */
    const int pll0Rc = enableCamCcPll(st, kCamCcPll0Base, 0x3eu, 0x8000u, 0x00008400u, &st->pll0StartedByUs);
    const int pll3Rc = enableCamCcPll(st, kCamCcPll3Base, 0x25u, 0x8777u, 0x00000400u, &st->pll3StartedByUs);
    st->pll0Ready = (pll0Rc == 0);
    st->pll3Ready = (pll3Rc == 0);

    /* 4. Power on TITAN_TOP & TFE_0 GDSCs (POLL_CFG_GDSCR | RETAIN_FF_ENABLE). */
    if (enableGdsc(st, kCamCcTitanTopGdscr) != 0 || enableGdsc(st, kCamCcTfe0Gdscr) != 0) {
        return -110;
    }

    /* 4b. Now that TITAN_TOP GDSC is powered on, enable GCC camera HF/SF AXI branches.
     * Note: on SM8750 GCC_CAMERA_HF/SF_AXI_CBCR use NOC_HANDSHAKE_FSM (BRANCH_HALT_DELAY in Linux). */
    {
        const uint32_t hfCur = mmioRd(st, P2WinGcc, kGccCameraHfAxiCbcr);
        if (hfCur != UINT32_MAX && !(hfCur & 1u)) mmioWr(st, P2WinGcc, kGccCameraHfAxiCbcr, hfCur | 1u);
        const uint32_t sfCur = mmioRd(st, P2WinGcc, kGccCameraSfAxiCbcr);
        if (sfCur != UINT32_MAX && !(sfCur & 1u)) mmioWr(st, P2WinGcc, kGccCameraSfAxiCbcr, sfCur | 1u);
        IODelay(200);
        printf("ELDEN-CAM-P2: post-gdsc axi hf=%#x sf=%#x\n",
               mmioRd(st, P2WinGcc, kGccCameraHfAxiCbcr),
               mmioRd(st, P2WinGcc, kGccCameraSfAxiCbcr));
    }

    /* 5. Configure CAM_CC RCGs (400 MHz CSIPHY/CSID/timer, 360.28 MHz TFE0, 300 MHz AXI/FAST_AHB,
     *    80 MHz SLOW_AHB, 37.5 MHz CCI0/1; fallback BI_TCXO 19.2 MHz only if PLL lock failed). */
    const bool pll0Ok     = st->pll0Ready;
    const bool pll3Ok     = st->pll3Ready;
    const uint32_t slowSrc = pll0Ok ? 2u : 0u; /* P_CAM_CC_PLL0_OUT_EVEN (600 MHz) */
    const uint32_t slowDiv = pll0Ok ? 14u : 1u;/* 2*7.5 - 1 = 14 -> 80 MHz */
    const uint32_t cciSrc  = pll0Ok ? 2u : 0u; /* P_CAM_CC_PLL0_OUT_EVEN (600 MHz) */
    const uint32_t cciDiv  = pll0Ok ? 31u : 1u;/* 2*16 - 1 = 31 -> 37.5 MHz */
    const uint32_t mainSrc = pll0Ok ? 1u : 0u; /* P_CAM_CC_PLL0_OUT_MAIN (1200 MHz) */
    const uint32_t div400  = pll0Ok ? 5u : 1u; /* 2*3 - 1 = 5 -> 400 MHz */
    const uint32_t evenSrc = pll0Ok ? 2u : 0u; /* P_CAM_CC_PLL0_OUT_EVEN (600 MHz) */
    const uint32_t div300  = pll0Ok ? 3u : 1u; /* 2*2 - 1 = 3 -> 300 MHz */
    const uint32_t tfe0Src = pll3Ok ? 6u : 0u; /* P_CAM_CC_PLL3_OUT_EVEN (360.28 MHz) */
    const uint32_t tfe0Div = 1u;               /* /1 -> 360.28 MHz */

    *profileOut = pll0Ok ? EldenCciClk37p5MHz : EldenCciClk19p2MHz;
    st->timerClkHz = pll0Ok ? ELDEN_CSIPHY_DEFAULT_TIMER_CLK_HZ : 19200000u;

    (void)configRcg2(st, P2WinCamCc, kCamCcXoCmdRcgr, 0u, 1u);
    if (configRcg2(st, P2WinCamCc, kCamCcSlowAhbCmdRcgr, slowSrc, slowDiv) != 0 ||
        configRcg2(st, P2WinCamCc, kCamCcFastAhbCmdRcgr, evenSrc, div300) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCamTopAhbCbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCamTopFastAhbCbcr) != 0 ||
        configRcg2(st, P2WinCamCc, kCamCcCci0CmdRcgr, cciSrc, cciDiv) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCci0Cbcr) != 0 ||
        configRcg2(st, P2WinCamCc, kCamCcCci1CmdRcgr, cciSrc, cciDiv) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCci1Cbcr) != 0 ||
        configRcg2(st, P2WinCamCc, kCamCcCamnocRtAxiCmdRcgr, evenSrc, div300) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCamnocRtAxiCbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCamnocNrtAxiCbcr) != 0 ||
        configRcg2(st, P2WinCamCc, kCamCcCphyRxCmdRcgr, mainSrc, div400) != 0 ||
        configRcg2(st, P2WinCamCc, kCamCcCsidCmdRcgr, mainSrc, div400) != 0 ||
        configRcg2(st, P2WinCamCc, kCamCcCsi3PhyTimerCmdRcgr, mainSrc, div400) != 0 ||
        configRcg2(st, P2WinCamCc, kCamCcCsi4PhyTimerCmdRcgr, mainSrc, div400) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCsidCbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCsidCsiphyRxCbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCsiphy3Cbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCsi3PhyTimerCbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCsiphy4Cbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCsi4PhyTimerCbcr) != 0 ||
        configRcg2(st, P2WinCamCc, kCamCcTfe0CmdRcgr, tfe0Src, tfe0Div) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcTfe0MainCbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcTfe0MainFastAhbCbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCamnocRtTfe0MainCbcr) != 0) {
        return -110;
    }

    /* Best-effort parity with Linux vfe_res_8750 / camcc: core_ahb (BRANCH_HALT_DELAY),
     * camnoc_xo, camnoc_dcd_xo, qdss_debug_xo, and cpas_vfe1/cpas_vfe2 (parked on BI_TCXO). */
    {
        const uint32_t coreAhb = mmioRd(st, P2WinCamCc, kCamCcCoreAhbCbcr);
        if (coreAhb != UINT32_MAX && !(coreAhb & 1u)) {
            mmioWr(st, P2WinCamCc, kCamCcCoreAhbCbcr, coreAhb | 1u);
            IODelay(20);
        }
        (void)enableCbcr(st, P2WinCamCc, kCamCcCamnocDcdXoCbcr);
        (void)enableCbcr(st, P2WinCamCc, kCamCcCamnocXoCbcr);
        (void)enableCbcr(st, P2WinCamCc, kCamCcQdssDebugXoCbcr);
        (void)configRcg2(st, P2WinCamCc, kCamCcTfe1CmdRcgr, 0u, 1u);
        (void)configRcg2(st, P2WinCamCc, kCamCcTfe2CmdRcgr, 0u, 1u);
        (void)enableCbcr(st, P2WinCamCc, kCamCcCamnocRtTfe1MainCbcr);
        (void)enableCbcr(st, P2WinCamCc, kCamCcCamnocRtTfe2MainCbcr);
    }

    printf("ELDEN-CAM-P2: clks OK pll0=%u(%#x) pll3=%u(%#x) timer=%u cci=%s tfe0_cfg=%#x csid_cfg=%#x\n",
           (unsigned)st->pll0Ready, mmioRd(st, P2WinCamCc, kCamCcPll0Base + kPllOffMode),
           (unsigned)st->pll3Ready, mmioRd(st, P2WinCamCc, kCamCcPll3Base + kPllOffMode),
           st->timerClkHz, pll0Ok ? "37.5M" : "19.2M",
           mmioRd(st, P2WinCamCc, kCamCcTfe0CmdRcgr + 4u),
           mmioRd(st, P2WinCamCc, kCamCcCsidCmdRcgr + 4u));

    if (applyTlmmPin(st, P2WinGpioCci0Sda, 1u, 2u, kTlmmPullUp, false, false) != 0 ||
        applyTlmmPin(st, P2WinGpioCci0Scl, 1u, 2u, kTlmmPullUp, false, false) != 0 ||
        applyTlmmPin(st, P2WinGpioCci1Sda, 1u, 2u, kTlmmPullUp, false, false) != 0 ||
        applyTlmmPin(st, P2WinGpioCci1Scl, 1u, 2u, kTlmmPullUp, false, false) != 0) {
        return -5;
    }
    return 0;
}

static void camssClocksTearDown(P2ProbeState *st)
{
    /* Strict symmetric reverse teardown of functional CAM_CC CBCRs, GDSCs, RCGs, PLL0/PLL3,
     * 9 root GCC/CAM_CC/CAM_BIST CBCRs, TLMM pins, and RPMh votes (zero standby power leak). */
    static constexpr uint32_t kCamCcFuncCbcrs[] = {
        kCamCcCsiphy3Cbcr, kCamCcCsi3PhyTimerCbcr, kCamCcCsiphy4Cbcr, kCamCcCsi4PhyTimerCbcr,
        kCamCcCsidCsiphyRxCbcr, kCamCcCsidCbcr,
        kCamCcCamnocRtTfe0MainCbcr, kCamCcCamnocRtTfe1MainCbcr, kCamCcCamnocRtTfe2MainCbcr,
        kCamCcTfe0MainFastAhbCbcr, kCamCcTfe0MainCbcr,
        kCamCcCamnocRtAxiCbcr, kCamCcCamnocNrtAxiCbcr,
        kCamCcCamnocDcdXoCbcr, kCamCcCamnocXoCbcr, kCamCcQdssDebugXoCbcr,
        kCamCcCci0Cbcr, kCamCcCci1Cbcr,
        kCamCcCamTopFastAhbCbcr, kCamCcCamTopAhbCbcr,
    };
    static constexpr uint32_t kCamCcParkRcgs[] = {
        kCamCcTfe0CmdRcgr, kCamCcTfe1CmdRcgr, kCamCcTfe2CmdRcgr,
        kCamCcCsi4PhyTimerCmdRcgr, kCamCcCsi3PhyTimerCmdRcgr,
        kCamCcCsidCmdRcgr, kCamCcCphyRxCmdRcgr,
        kCamCcCamnocRtAxiCmdRcgr, kCamCcCci1CmdRcgr, kCamCcCci0CmdRcgr,
        kCamCcFastAhbCmdRcgr, kCamCcSlowAhbCmdRcgr,
    };

    disableCbcr(st, P2WinCamBist, kCamBistMclk3Cbcr);
    disableCbcr(st, P2WinCamBist, kCamBistMclk4Cbcr);
    for (unsigned i = 0u; i < sizeof(kCamCcFuncCbcrs) / sizeof(kCamCcFuncCbcrs[0]); ++i) {
        disableCbcr(st, P2WinCamCc, kCamCcFuncCbcrs[i]);
    }
    disableGdsc(st, kCamCcTfe0Gdscr);
    IODelay(100);
    disableCbcr(st, P2WinGcc, kGccCameraHfAxiCbcr);
    disableCbcr(st, P2WinGcc, kGccCameraSfAxiCbcr);
    IODelay(200);
    disableGdsc(st, kCamCcTitanTopGdscr);

    /* Park all CAM_CC RCGs safely on BI_TCXO (src=0, div=1) BEFORE disabling PLL0/PLL3. */
    for (unsigned i = 0u; i < sizeof(kCamCcParkRcgs) / sizeof(kCamCcParkRcgs[0]); ++i) {
        (void)configRcg2(st, P2WinCamCc, kCamCcParkRcgs[i], 0u, 1u);
    }

    if (st->pll0StartedByUs) {
        disableCamCcPll(st, kCamCcPll0Base);
        st->pll0StartedByUs = false;
        st->pll0Ready = false;
    }
    if (st->pll3StartedByUs) {
        disableCamCcPll(st, kCamCcPll3Base);
        st->pll3StartedByUs = false;
        st->pll3Ready = false;
    }

    /* Disable the 9 root CAM_CC / CAM_BIST / GCC CBCRs enabled during bring-up. */
    disableCbcr(st, P2WinCamCc, kCamCcCoreAhbCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcSleepClkCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcGdscClkCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcDrvXoCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcDrvAhbCbcr);
    disableCbcr(st, P2WinCamBist, kCamBistSleepCbcr);
    disableCbcr(st, P2WinGcc, kGccCameraXoCbcr);
    disableCbcr(st, P2WinGcc, kGccCameraAhbCbcr);
    disableCbcr(st, P2WinGcc, kGccCamBistMclkAhbCbcr);

    (void)applyTlmmPin(st, P2WinGpioCci0Sda, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(st, P2WinGpioCci0Scl, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(st, P2WinGpioCci1Sda, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(st, P2WinGpioCci1Scl, 0u, 2u, kTlmmPullDown, false, false);

    const bool mm0Dropped = camssUnvoteRpmh(st);
    printf("ELDEN-CAM-P2: pm OFF mm0=%u mm1=0 mxc=0 pll0=%u pll3=%u\n",
           mm0Dropped ? 0u : 1u,
           st->pll0Ready ? 1u : 0u,
           st->pll3Ready ? 1u : 0u);
}

/* ==================== APPS SMMU Stage-1 1:1 Identity for SID 0x1c00 ==================== */

static int smmuSyncTlbAsid(const P2ProbeState *st, uint32_t cbOff, uint32_t asid)
{
    __asm__ volatile("dsb sy" ::: "memory");
    mmioWr(st, P2WinAppsSmmu, cbOff + kSmmuCbTlbiasid, asid);
    mmioWr(st, P2WinAppsSmmu, cbOff + kSmmuCbTlbsync, 0xffffffffu);
    for (unsigned i = 0u; i < 4096u; ++i) {
        const uint32_t s = mmioRd(st, P2WinAppsSmmu, cbOff + kSmmuCbTlbstatus);
        if (s == UINT32_MAX) return -5;
        if ((s & 1u) == 0u) return 0;
        IODelay(1);
    }
    return -110;
}

static int camSmmuGetRootPa(uint64_t *ptPaOut);

static void camSmmuCheckFault(P2ProbeState *st, const char *where)
{
    if (!st || !st->smmu.active) return;
    const uint32_t fsr = mmioRd(st, P2WinAppsSmmu, st->smmu.cbOff + kSmmuCbFsr);
    if (fsr != UINT32_MAX && (fsr & kSmmuFaultMask) != 0u) {
        const uint64_t far = mmioRd64(st, P2WinAppsSmmu, st->smmu.cbOff + kSmmuCbFar);
        const uint32_t fsynr0 = mmioRd(st, P2WinAppsSmmu, st->smmu.cbOff + kSmmuCbFsynr0);
        printf("ELDEN-CAM-P2: smmu FAULT (%s) cb=%u fsr=%#x far=%#llx fsynr0=%#x\n",
               where, st->smmu.cb, fsr, static_cast<unsigned long long>(far), fsynr0);
        mmioWr(st, P2WinAppsSmmu, st->smmu.cbOff + kSmmuCbFsr, fsr);
    }
}

static int camssSmmuSetup(P2ProbeState *st)
{
    /* SM8750 APPS SMMUv2 Stage-1 4 KiB strict-isolated table (SID 0x1c00, dma-coherent):
     *   - Maps ONLY the 3 persistent DMA pool slots at 32-bit IOVAs 0x1000_0000 / 0x1200_0000 /
     *     0x1400_0000 with >17 MiB unmapped guard holes after each slot.
     *   - Zero kernel/zone/pmap physical memory is mapped into CB78: out-of-bounds DMA is blocked
     *     in hardware by apps_smmu with CB78 FSR/FAR instead of ever corrupting DRAM. */
    constexpr uint32_t kCbarS1BypassS2    = 0x0001f300u;
    constexpr uint32_t kCba2rVa64         = 0x00000001u;
    constexpr uint32_t kTcrIdentity36b    = 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);
    constexpr uint32_t kMair0Wb           = 0x000000ffu;
    constexpr uint32_t kSctlrEnable       = 0x00001067u; /* ASIDPNE | CFIE | CFRE | AFE | TRE | M */
    constexpr uint32_t kSctlrReqMask      = 0x00000065u;
    constexpr uint32_t kSctlrRoTolMask    = 0x00001002u;
    constexpr uint32_t kTcr2TbiMask       = 0x00000060u;

    const uint32_t idr0 = mmioRd(st, P2WinAppsSmmu, kSmmuGr0Idr0);
    const uint32_t idr1 = mmioRd(st, P2WinAppsSmmu, kSmmuGr0Idr1);
    const uint32_t idr2 = mmioRd(st, P2WinAppsSmmu, kSmmuGr0Idr2);
    if (idr0 == UINT32_MAX || idr1 == UINT32_MAX || idr2 == UINT32_MAX) return -5;
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12))) return -19;

    const uint32_t pages   = 1u << (((idr1 >> 28) & 7u) + 1u);
    const uint32_t stride  = (idr1 >> 31) ? 65536u : 4096u;
    const uint32_t numSmrg = idr0 & 0xffu;
    const uint32_t numCb   = idr1 & 0xffu;
    const uint32_t numS2   = (idr1 >> 16) & 0xffu;
    const uint32_t iasCode = idr2 & 0xfu;
    const uint32_t oasCode = (idr2 >> 4) & 0xfu;
    if (stride != 4096u || numSmrg == 0u || numSmrg > kSmmuMaxSmrg ||
        numCb <= kSmmuMinCb || numCb > pages || numS2 >= numCb ||
        iasCode < 1u || oasCode < 1u || oasCode > 5u ||
        (uint64_t)(pages + numCb) * stride > kAppsSmmuBytes) {
        printf("ELDEN-CAM-P2: smmu bad geom idr0=%#x idr1=%#x idr2=%#x\n", idr0, idr1, idr2);
        return -19;
    }
    const uint32_t cb0Off = pages * stride;

    /* Ensure the persistent 26-page L1->L2->L3 table is allocated & clean to PoC. */
    uint64_t ptPa = 0ULL;
    int rc = camSmmuGetRootPa(&ptPa);
    if (rc != 0 || !ptPa || (ptPa & 4095ULL) || ptPa >= (1ULL << 36)) {
        return rc ? rc : -12;
    }

    /* Phase 1 (zero writes): assert no existing SMR overlaps SID 0x1c00, pick free slot >= 20. */
    uint32_t chosenSlot = UINT32_MAX;
    for (uint32_t slot = 0u; slot < numSmrg; ++slot) {
        const uint32_t smr = mmioRd(st, P2WinAppsSmmu, kSmmuGr0SmrBase + 4u * slot);
        if (smr == UINT32_MAX) return -5;
        if (smr & 0x80000000u) {
            const uint32_t mask = (smr >> 16) & 0x7fffu;
            const uint32_t id   = smr & 0x7fffu;
            if (((id ^ ELDEN_CAMSS_SMMU_SID) & 0x7fffu & ~mask) == 0u) {
                const uint32_t s2cr = mmioRd(st, P2WinAppsSmmu, kSmmuGr0S2crBase + 4u * slot);
                const uint32_t cb = s2cr & 0xffu;
                if (slot >= kSmmuMinSlot && mask == 0u && id == ELDEN_CAMSS_SMMU_SID &&
                    (s2cr & 0x30000u) == 0u && cb >= kSmmuMinCb && cb < numCb) {
                    const uint32_t off = cb0Off + cb * stride;
                    if (mmioRd(st, P2WinAppsSmmu, off + kSmmuCbSctlr) & 1u) {
                        const uint64_t ttbr0 = mmioRd64(st, P2WinAppsSmmu, off + kSmmuCbTtbr0);
                        const uint32_t asid = static_cast<uint32_t>((ttbr0 >> 48) & 0xffffu);
                        st->smmu.active = true;
                        st->smmu.slot   = slot;
                        st->smmu.cb     = cb;
                        st->smmu.cbOff  = off;
                        st->smmu.asid   = asid;
                        st->smmu.ptPa   = ptPa;
                        camSmmuCheckFault(st, "reopen");
                        if (asid != 0u) (void)smmuSyncTlbAsid(st, off, asid);
                        return 0;
                    }
                }
                printf("ELDEN-CAM-P2: smmu sid 0x1c00 overlap slot=%u smr=%#x s2cr=%#x\n",
                       slot, smr, s2cr);
                return -16;
            }
        } else if (slot >= kSmmuMinSlot && chosenSlot == UINT32_MAX) {
            chosenSlot = slot;
        }
    }
    if (chosenSlot == UINT32_MAX) return -28;

    /* Pick a clean disabled Stage-1 CB top-down 78..max(9, numS2). */
    const uint32_t minCb = (numS2 > kSmmuMinCb) ? numS2 : kSmmuMinCb;
    const uint32_t maxCb = (numCb - 1u < kSmmuPrefCbHi) ? (numCb - 1u) : kSmmuPrefCbHi;
    uint32_t chosenCb = UINT32_MAX;
    for (uint32_t cb = maxCb; cb >= minCb; --cb) {
        const uint32_t cbar  = mmioRd(st, P2WinAppsSmmu, kSmmuGr1CbarBase + 4u * cb);
        const uint32_t cba2r = mmioRd(st, P2WinAppsSmmu, kSmmuGr1Cba2rBase + 4u * cb);
        const uint32_t off   = cb0Off + cb * stride;
        const uint32_t sctlr = mmioRd(st, P2WinAppsSmmu, off + kSmmuCbSctlr);
        const uint32_t fsr   = mmioRd(st, P2WinAppsSmmu, off + kSmmuCbFsr);
        if (cbar == 0u && cba2r == 0u && !(sctlr & 1u) && !(fsr & kSmmuFaultMask)) {
            chosenCb = cb;
            break;
        }
        if (cb == 0u) break;
    }
    if (chosenCb == UINT32_MAX) return -28;

    /* Pick an unused ASID (prefer 4). */
    uint8_t usedAsid[256];
    memset(usedAsid, 0, sizeof(usedAsid));
    usedAsid[0] = 1u;
    for (uint32_t cb = 0u; cb < numCb; ++cb) {
        const uint32_t off = cb0Off + cb * stride;
        const uint32_t sctlr = mmioRd(st, P2WinAppsSmmu, off + kSmmuCbSctlr);
        if (sctlr != UINT32_MAX && (sctlr & 1u)) {
            const uint64_t ttbr0 = mmioRd64(st, P2WinAppsSmmu, off + kSmmuCbTtbr0);
            const uint32_t a = static_cast<uint32_t>((ttbr0 >> 48) & 0xffffu);
            if (a < 256u) usedAsid[a] = 1u;
        }
    }
    uint32_t chosenAsid = 0u;
    if (!usedAsid[kSmmuPrefAsid]) {
        chosenAsid = kSmmuPrefAsid;
    } else {
        for (uint32_t a = 1u; a < 256u; ++a) {
            if (!usedAsid[a]) { chosenAsid = a; break; }
        }
    }
    if (chosenAsid == 0u) return -28;

    const uint32_t cbOff = cb0Off + chosenCb * stride;
    const uint32_t pasize = (oasCode < iasCode) ? oasCode : iasCode;
    const uint32_t wantTcr2 = (7u << 15) | (1u << 4) | pasize;
    const uint64_t wantTtbr0 = (static_cast<uint64_t>(chosenAsid) << 48) | ptPa;
    const uint64_t wantTtbr1 = (static_cast<uint64_t>(chosenAsid) << 48);

    mmioWr(st, P2WinAppsSmmu, cbOff + kSmmuCbSctlr, 0u);
    mmioWr(st, P2WinAppsSmmu, kSmmuGr1Cba2rBase + 4u * chosenCb, kCba2rVa64);
    mmioWr(st, P2WinAppsSmmu, kSmmuGr1CbarBase + 4u * chosenCb, kCbarS1BypassS2);
    mmioWr(st, P2WinAppsSmmu, cbOff + kSmmuCbTcr2, wantTcr2);
    mmioWr(st, P2WinAppsSmmu, cbOff + kSmmuCbTcr, kTcrIdentity36b);
    mmioWr64(st, P2WinAppsSmmu, cbOff + kSmmuCbTtbr0, wantTtbr0);
    mmioWr64(st, P2WinAppsSmmu, cbOff + kSmmuCbTtbr1, wantTtbr1);
    mmioWr(st, P2WinAppsSmmu, cbOff + kSmmuCbMair0, kMair0Wb);
    mmioWr(st, P2WinAppsSmmu, cbOff + kSmmuCbMair1, 0u);
    mmioWr(st, P2WinAppsSmmu, cbOff + kSmmuCbFsr, 0xffffffffu);

    rc = smmuSyncTlbAsid(st, cbOff, chosenAsid);
    if (rc == 0) {
        if (mmioRd(st, P2WinAppsSmmu, kSmmuGr1Cba2rBase + 4u * chosenCb) != kCba2rVa64 ||
            mmioRd(st, P2WinAppsSmmu, kSmmuGr1CbarBase + 4u * chosenCb) != kCbarS1BypassS2 ||
            ((mmioRd(st, P2WinAppsSmmu, cbOff + kSmmuCbTcr2) ^ wantTcr2) & ~kTcr2TbiMask) != 0u ||
            mmioRd(st, P2WinAppsSmmu, cbOff + kSmmuCbTcr) != kTcrIdentity36b ||
            mmioRd64(st, P2WinAppsSmmu, cbOff + kSmmuCbTtbr0) != wantTtbr0 ||
            mmioRd(st, P2WinAppsSmmu, cbOff + kSmmuCbMair0) != kMair0Wb) {
            rc = -5;
        }
    }
    if (rc == 0) {
        mmioWr(st, P2WinAppsSmmu, cbOff + kSmmuCbSctlr, kSctlrEnable);
        const uint32_t obsSctlr = mmioRd(st, P2WinAppsSmmu, cbOff + kSmmuCbSctlr);
        const uint32_t obsFsr   = mmioRd(st, P2WinAppsSmmu, cbOff + kSmmuCbFsr);
        if ((obsSctlr & kSctlrReqMask) != kSctlrReqMask ||
            ((obsSctlr ^ kSctlrEnable) & ~kSctlrRoTolMask) != 0u ||
            (obsFsr & kSmmuFaultMask) != 0u) {
            rc = -5;
        }
    }
    if (rc == 0) {
        /* Phase 2 commit: S2CR[slot] = cb BEFORE SMR[slot] = VALID | 0x1c00. */
        const uint32_t smrVal = 0x80000000u | ELDEN_CAMSS_SMMU_SID;
        mmioWr(st, P2WinAppsSmmu, kSmmuGr0S2crBase + 4u * chosenSlot, chosenCb);
        if (mmioRd(st, P2WinAppsSmmu, kSmmuGr0S2crBase + 4u * chosenSlot) != chosenCb) {
            rc = -5;
        } else {
            mmioWr(st, P2WinAppsSmmu, kSmmuGr0SmrBase + 4u * chosenSlot, smrVal);
            if (mmioRd(st, P2WinAppsSmmu, kSmmuGr0SmrBase + 4u * chosenSlot) != smrVal) {
                mmioWr(st, P2WinAppsSmmu, kSmmuGr0SmrBase + 4u * chosenSlot, 0u);
                mmioWr(st, P2WinAppsSmmu, kSmmuGr0S2crBase + 4u * chosenSlot, 0u);
                rc = -5;
            }
        }
    }

    if (rc != 0) {
        mmioWr(st, P2WinAppsSmmu, cbOff + kSmmuCbSctlr, 0u);
        (void)smmuSyncTlbAsid(st, cbOff, chosenAsid);
        mmioWr(st, P2WinAppsSmmu, kSmmuGr1Cba2rBase + 4u * chosenCb, 0u);
        mmioWr(st, P2WinAppsSmmu, kSmmuGr1CbarBase + 4u * chosenCb, 0u);
        printf("ELDEN-CAM-P2: smmu setup fail rc=%d slot=%u cb=%u asid=%u\n",
               rc, chosenSlot, chosenCb, chosenAsid);
        return rc;
    }

    st->smmu.active = true;
    st->smmu.slot   = chosenSlot;
    st->smmu.cb     = chosenCb;
    st->smmu.cbOff  = cbOff;
    st->smmu.asid   = chosenAsid;
    st->smmu.ptPa   = ptPa;
    printf("ELDEN-CAM-P2: smmu OK sid=0x%04x slot=%u cb=%u asid=%u pt=%#llx mode=4k-iso idr0=%#x idr2=%#x\n",
           ELDEN_CAMSS_SMMU_SID, chosenSlot, chosenCb, chosenAsid,
           static_cast<unsigned long long>(ptPa), idr0, idr2);
    return 0;
}

/* ==================== MMIO & Sensor Callback Bridges ==================== */

static uint32_t winMmioRd(void *ctx, uint32_t off)
{
    auto *c = static_cast<WinCtx *>(ctx);
    return mmioRd(c->st, c->win, off);
}

static void winMmioWr(void *ctx, uint32_t off, uint32_t val)
{
    auto *c = static_cast<WinCtx *>(ctx);
    mmioWr(c->st, c->win, off, val);
}

static uint32_t ifeCsidRd(void *ctx, uint32_t off)
{
    return mmioRd(static_cast<const P2ProbeState *>(ctx), P2WinCsid0, off);
}

static void ifeCsidWr(void *ctx, uint32_t off, uint32_t val)
{
    mmioWr(static_cast<const P2ProbeState *>(ctx), P2WinCsid0, off, val);
}

static uint32_t ifeVfeRd(void *ctx, uint32_t off)
{
    return mmioRd(static_cast<const P2ProbeState *>(ctx), P2WinVfe0, off);
}

static void ifeVfeWr(void *ctx, uint32_t off, uint32_t val)
{
    mmioWr(static_cast<const P2ProbeState *>(ctx), P2WinVfe0, off, val);
}

static int sensorSetReset(void *ctx, uint8_t gpio, bool assertReset)
{
    auto *st = static_cast<P2ProbeState *>(ctx);
    P2Win w = P2WinCount;
    if (gpio == ELDEN_S5KJNS_RESET_GPIO) w = P2WinGpioRearRst;
    else if (gpio == ELDEN_GC08A8_RESET_GPIO) w = P2WinGpioFrontRst;
    else return -22;
    return applyTlmmPin(st, w, 0u, 2u, kTlmmPullNone, true, !assertReset);
}

static int sensorSetMclk(void *ctx, uint8_t mclkId, bool enable, uint32_t hz)
{
    auto *st = static_cast<P2ProbeState *>(ctx);
    uint32_t cmdOff = 0u, cbcrOff = 0u;
    P2Win pinWin = P2WinCount;
    if (mclkId == ELDEN_S5KJNS_MCLK_ID) {
        cmdOff = kCamBistMclk3CmdRcgr;
        cbcrOff = kCamBistMclk3Cbcr;
        pinWin = P2WinGpioMclk3;
    } else if (mclkId == ELDEN_GC08A8_MCLK_ID) {
        cmdOff = kCamBistMclk4CmdRcgr;
        cbcrOff = kCamBistMclk4Cbcr;
        pinWin = P2WinGpioMclk4;
    } else {
        return -22;
    }
    if (!enable) {
        disableCbcr(st, P2WinCamBist, cbcrOff);
        return 0;
    }
    if (hz != 19200000u) return -22;
    int rc = applyTlmmPin(st, pinWin, 1u, 2u, kTlmmPullNone, false, false);
    if (rc != 0) return rc;
    rc = configRcg2(st, P2WinCamBist, cmdOff, 0u, 1u);
    if (rc != 0) return rc;
    return enableCbcr(st, P2WinCamBist, cbcrOff);
}

/* ==================== Shared Sensor + CSIPHY + IFE RDI + DMA Bring-Up ==================== */

static int camDmaPoolAcquireLease(uint32_t frameBytes, EldenCamDmaLease *leaseOut);
static void camDmaPoolReleaseLease(EldenCamDmaLease *lease);

struct CamActiveStream {
    EldenCamSensor *sensor;
    EldenCamCci *cci;
    const EldenCamModeDesc *mode;
    uint32_t stride;
    uint32_t frameBytes;
    uint16_t chipId;
    EldenCamDmaLease dmaLease;
    EldenCamDmaBuf dmaBuf[ELDEN_CAM_DMA_POOL_SLOTS];
    uint8_t *dmaVirt[ELDEN_CAM_DMA_POOL_SLOTS];
    bool sensorPowered;
    bool phyEnabled;
    bool ifeStarted;
    bool sensorStreaming;
};

static void camStreamHwStop(P2ProbeState *st, CamActiveStream *a)
{
    if (a->sensorStreaming) (void)elden_cam_mode_set_stream(a->cci, a->mode, false);
    if (a->ifeStarted) (void)elden_cam_ife_stop(&st->ife);
    if (a->phyEnabled) (void)elden_csiphy_disable(&st->csiphy);
    if (a->sensorPowered) (void)elden_cam_sensor_power_off(a->sensor);
    camSmmuCheckFault(st, "stop");
    camDmaPoolReleaseLease(&a->dmaLease);
    for (uint32_t i = 0u; i < ELDEN_CAM_DMA_POOL_SLOTS; ++i) {
        a->dmaVirt[i] = nullptr;
    }
    a->sensorStreaming = a->ifeStarted = a->phyEnabled = a->sensorPowered = false;
}

static int camStreamHwStart(P2ProbeState *st, EldenCamSensor *sensor, EldenCamCci *cci,
                            enum EldenCamModeId modeId, CamActiveStream *a)
{
    memset(a, 0, sizeof(*a));
    a->sensor = sensor;
    a->cci = cci;
    a->mode = elden_cam_mode_get(modeId);
    if (!a->mode) return -22;
    a->stride = elden_cam_raw10_stride(a->mode->width);
    a->frameBytes = elden_cam_raw10_frame_bytes(a->mode->width, a->mode->height);
    if (!a->stride || !a->frameBytes) return -22;

    int rc = 0;
    do {
        rc = camDmaPoolAcquireLease(a->frameBytes, &a->dmaLease);
        if (rc != 0) break;
        if (st->smmu.active && st->smmu.asid != 0u) {
            (void)smmuSyncTlbAsid(st, st->smmu.cbOff, st->smmu.asid);
        }
        for (uint32_t i = 0u; i < a->dmaLease.count && i < ELDEN_CAM_DMA_POOL_SLOTS; ++i) {
            a->dmaVirt[i] = a->dmaLease.virt[i];
            a->dmaBuf[i] = a->dmaLease.buf[i];
        }

        rc = elden_cam_sensor_power_on(sensor);
        if (rc != 0) break;
        a->sensorPowered = true;

        rc = elden_cam_sensor_read_chip_id(sensor, &a->chipId);
        if (rc != 0) break;

        rc = elden_cam_mode_apply(cci, a->mode, delayUs, nullptr);
        if (rc != 0) break;

        WinCtx *phyCtx = (a->mode->csiphy_id == 3u) ? &st->phy3Ctx : &st->phy4Ctx;
        const EldenCsiphyIo phyIo = { phyCtx, winMmioRd, winMmioWr, delayUs };
        rc = elden_csiphy_init(&st->csiphy, a->mode->csiphy_id, &phyIo);
        if (rc != 0) break;

        EldenCsiphyConfig phyCfg;
        phyCfg.csiphy_id = a->mode->csiphy_id;
        phyCfg.phase = EldenCsiphyMode2PhGen2;
        phyCfg.num_data_lanes = a->mode->num_data_lanes;
        for (uint8_t i = 0u; i < 4u; ++i) phyCfg.sensor_lanes[i] = a->mode->sensor_lanes[i];
        phyCfg.link_freq_hz = a->mode->link_freq_hz;
        phyCfg.timer_clk_hz = st->timerClkHz;
        phyCfg.enable_skew_cal = false;

        rc = elden_csiphy_enable(&st->csiphy, &phyCfg);
        if (rc != 0) break;
        a->phyEnabled = true;
        (void)elden_csiphy_clear_irqs(&st->csiphy, nullptr);

        const EldenCamIfeIo ifeIo = { st, ifeCsidRd, ifeCsidWr, ifeVfeRd, ifeVfeWr, delayUs };
        rc = elden_cam_ife_init(&st->ife, false, &ifeIo);
        if (rc != 0) break;
        for (uint32_t i = 0u; i < a->dmaLease.count && i < ELDEN_CAM_DMA_POOL_SLOTS; ++i) {
            rc = elden_cam_ife_queue_buf(&st->ife, &a->dmaBuf[i]);
            if (rc != 0) break;
        }
        if (rc != 0) break;

        EldenCamIfeStreamCfg ifeCfg;
        memset(&ifeCfg, 0, sizeof(ifeCfg));
        ifeCfg.csiphy_id = a->mode->csiphy_id;
        ifeCfg.rdi_index = 0u;
        ifeCfg.num_data_lanes = a->mode->num_data_lanes;
        ifeCfg.lane_assign = st->csiphy.lane_map.csid_lane_assign;
        ifeCfg.csi2_dt = a->mode->csi2_dt;
        ifeCfg.width = a->mode->width;
        ifeCfg.height = a->mode->height;
        rc = elden_cam_ife_start(&st->ife, &ifeCfg);
        if (rc != 0) break;
        a->ifeStarted = true;

        rc = elden_cam_mode_set_stream(cci, a->mode, true);
        if (rc != 0) break;
        a->sensorStreaming = true;
    } while (false);

    if (rc != 0) camStreamHwStop(st, a);
    return rc;
}

/* ==================== Bounded 4-Frame RDI Capture Test ==================== */

static void runBoundedCaptureTest(P2ProbeState *st, EldenCamSensor *sensor, EldenCamCci *cci,
                                  enum EldenCamModeId modeId, EldenCamP2SensorResult *res)
{
    res->attempted = 1u;
    res->passed = 0u;

    CamActiveStream act;
    int rc = camStreamHwStart(st, sensor, cci, modeId, &act);
    res->chip_id = act.chipId;
    res->csiphy_hw_ver = st->csiphy.hw_version;
    res->csiphy_settle = st->csiphy.settle_cnt;
    res->csid_hw_ver = st->ife.csid_hw_version;
    if (rc != 0) {
        res->rc = rc;
        return;
    }

    uint32_t captured = 0u;
    uint32_t lastBufIdx = 0u;
    for (unsigned poll = 0u; poll < 800u && captured < ELDEN_CAM_P2_CAPTURE_FRAMES; ++poll) {
        EldenCamIfeIrqEvent ev;
        if (elden_cam_ife_poll_irq(&st->ife, &ev) == -5 && ev.overflow) {
            (void)elden_cam_ife_recover_overflow(&st->ife);
        }
        EldenCamFrameDone done;
        while (elden_cam_ife_dequeue_frame(&st->ife, &done) == 0) {
            if (!done.error && done.buf.cookie < ELDEN_CAM_DMA_POOL_SLOTS) {
                captured++;
                lastBufIdx = done.buf.cookie;
            }
            (void)elden_cam_ife_queue_buf(&st->ife, &done.buf);
        }
        IOSleep(1);
    }

    res->sof_count = st->ife.sof_count;
    res->frames_done = captured;
    res->overflows = st->ife.overflows;
    res->recoveries = st->ife.recoveries;

    if (captured < ELDEN_CAM_P2_CAPTURE_FRAMES) {
        rc = -110;
    } else {
        cleanInvalidateDcacheRange(act.dmaVirt[lastBufIdx], act.frameBytes);
        EldenCamBayerStats stats;
        rc = elden_cam_raw10_bayer_stats(act.dmaVirt[lastBufIdx], act.mode->width, act.mode->height,
                                         act.stride, &stats);
        if (rc == 0) {
            res->bayer_min = stats.min_val;
            res->bayer_max = stats.max_val;
            res->bayer_variance_q8 = stats.variance_q8;
            if (stats.variance_q8 == 0ULL || stats.nonzero_count == 0ULL) rc = -42;
        }
    }

    camStreamHwStop(st, &act);
    res->rc = rc;
    res->passed = (rc == 0) ? 1u : 0u;
}

static void camSs3InhibitSet(P2ProbeState *st, bool hold)
{
    if (hold) {
        if (!st->camActiveHeld) {
            __atomic_fetch_add(&gCamActiveCount, 1u, __ATOMIC_ACQ_REL);
            st->camActiveHeld = true;
        }
        if (&elden_psci_ss3_inhibit != nullptr && !st->ss3Inhibited) {
            __atomic_fetch_add(&elden_psci_ss3_inhibit, 1u, __ATOMIC_ACQ_REL);
            st->ss3Inhibited = true;
            /* Drain any CPU currently inside APSS SS3 before touching I2C10 / RPMh / CAMSS. */
            if (&elden_psci_in_ss3 != nullptr) {
                for (unsigned w = 0u; w < 200u && __atomic_load_n(&elden_psci_in_ss3, __ATOMIC_ACQUIRE) != 0u; ++w) {
                    IODelay(100);
                }
            }
        }
    } else {
        if (&elden_psci_ss3_inhibit != nullptr && st->ss3Inhibited) {
            __atomic_fetch_sub(&elden_psci_ss3_inhibit, 1u, __ATOMIC_RELEASE);
            st->ss3Inhibited = false;
        }
        if (st->camActiveHeld) {
            __atomic_fetch_sub(&gCamActiveCount, 1u, __ATOMIC_RELEASE);
            st->camActiveHeld = false;
        }
    }
}

static int camHwPowerUp(P2ProbeState *st, enum EldenCciClkProfile *clkProfOut)
{
    /* Hold APSS SS3 inhibit across the entire camera hardware-on window so SLEEP_TCS
     * (armed when scrOff==1) cannot drop MM0/mxc mid-IOSleep(15) during sensor power-on. */
    camSs3InhibitSet(st, true);
    if (!mapWindows(st)) {
        camSs3InhibitSet(st, false);
        return -12;
    }
    const EldenWl2868cIo pmicIo = { st, pmicI2cRead8, pmicI2cWrite8, pmicSetReset, delayUs };
    int rc = elden_wl2868c_init(&st->pmic, &pmicIo, ELDEN_WL2868C_I2C_ADDR, false);
    if (rc != 0) {
        unmapWindows(st);
        camSs3InhibitSet(st, false);
        return rc;
    }
    elden_wl2868c_apply_tb322fc_limits(&st->pmic);
    rc = camssClocksBringUp(st, clkProfOut);
    if (rc != 0) {
        (void)elden_wl2868c_shutdown_all(&st->pmic, false);
        camssClocksTearDown(st);
        unmapWindows(st);
        camSs3InhibitSet(st, false);
        return rc;
    }
    rc = camssSmmuSetup(st);
    if (rc != 0) {
        (void)elden_wl2868c_shutdown_all(&st->pmic, false);
        camssClocksTearDown(st);
        unmapWindows(st);
        camSs3InhibitSet(st, false);
        return rc;
    }
    st->cci0Ctx = { st, P2WinCci0 };
    st->cci1Ctx = { st, P2WinCci1 };
    st->phy3Ctx = { st, P2WinCsiphy3 };
    st->phy4Ctx = { st, P2WinCsiphy4 };
    return 0;
}

static void camHwPowerDown(P2ProbeState *st)
{
    (void)elden_wl2868c_shutdown_all(&st->pmic, false);
    camssClocksTearDown(st);
    unmapWindows(st);
    camSs3InhibitSet(st, false);
}

static void cameraP2ProbeThread(void *arg, wait_result_t)
{
    auto *st = static_cast<P2ProbeState *>(arg);
    elden_bind_ncc0(2);

    /* Wait for display backlight qualification on shared I2C10 to settle. */
    IOSleep(3500);

    enum EldenCciClkProfile clkProf = EldenCciClk37p5MHz;
    const int upRc = camHwPowerUp(st, &clkProf);
    st->status.pmic_id = st->pmic.chip_id;
    st->status.pmic_ok = (upRc == 0) ? 1u : 0u;
    st->status.pmic_rc = upRc;
    if (upRc != 0) {
        st->status.rear.rc = upRc;
        st->status.front.rc = upRc;
        printf("ELDEN-CAM-P2: hw up failed rc=%d mode=%u\n", upRc, st->mode);
        goto done;
    }

    {
        const EldenCciIo cci0Io = { &st->cci0Ctx, winMmioRd, winMmioWr, delayUs };
        const EldenCciIo cci1Io = { &st->cci1Ctx, winMmioRd, winMmioWr, delayUs };
        const EldenCamSensorOps sOps = { st, sensorSetReset, sensorSetMclk, delayUs };

        if (st->mode == 3u || st->mode >= 5u) {
            const int cci0Rc = elden_cci_init(&st->cci0, &cci0Io, clkProf);
            if (cci0Rc == 0) {
                const EldenCamSensorSpec rearSpec = elden_cam_sensor_s5kjns_spec();
                (void)elden_cam_sensor_init(&st->rearSensor, &rearSpec, &st->pmic, &st->cci0, &sOps);
                runBoundedCaptureTest(st, &st->rearSensor, &st->cci0,
                                      EldenCamModeS5kjns4080x3072, &st->status.rear);
            } else {
                st->status.rear.attempted = 1u;
                st->status.rear.rc = cci0Rc;
            }
        }

        if (st->mode == 4u || st->mode >= 5u) {
            const int cci1Rc = elden_cci_init(&st->cci1, &cci1Io, clkProf);
            if (cci1Rc == 0) {
                const EldenCamSensorSpec frontSpec = elden_cam_sensor_gc08a8_spec();
                (void)elden_cam_sensor_init(&st->frontSensor, &frontSpec, &st->pmic, &st->cci1, &sOps);
                runBoundedCaptureTest(st, &st->frontSensor, &st->cci1,
                                      EldenCamModeGc08a8_3264x2448, &st->status.front);
            } else {
                st->status.front.attempted = 1u;
                st->status.front.rc = cci1Rc;
            }
        }

        camHwPowerDown(st);
        printf("ELDEN-CAM-P2: done mode=%u rear(ok=%u rc=%d f=%u) front(ok=%u rc=%d f=%u)\n",
               st->mode,
               static_cast<unsigned>(st->status.rear.passed), st->status.rear.rc, st->status.rear.frames_done,
               static_cast<unsigned>(st->status.front.passed), st->status.front.rc, st->status.front.frames_done);
    }

done:
    st->completed = true;
    __atomic_store_n(&gP2State, st, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

/* ==================== Phase 3: On-Demand Dual Camera Sysctl & Streaming Engine ==================== */

constexpr uint64_t kCamP3IdleTimeoutNs       = 30ULL * 1000000000ULL;
constexpr uint32_t kCamP3SnapFrames          = 10u;
constexpr uint32_t kCamP3PubSlots            = 3u;
constexpr uint64_t kCamP3VcmCooldownNs       = 100000000ULL; /* AN971 100 ms */
constexpr uint64_t kCamP3FrameWaitNs         = 40000000ULL;  /* 40 ms max wait-on-frame */
constexpr uint64_t kCamP3StallRecoverNs      = 350ULL * 1000000ULL;
constexpr uint64_t kCamP3HardTimeoutNs       = 1800ULL * 1000000ULL;
constexpr uint32_t kCamP3MaxStallRecoveries  = 3u;

struct CamP3PubSlot {
    uint8_t *buf;
    uint32_t cap;
    uint32_t bytes;
    uint32_t seq;
    uint32_t readers;
};

struct CamP3Runtime {
    IOLock *ctlLock;
    IOLock *frameLock;
    IOLock *poolLock;
    P2ProbeState hw;
    EldenCamDmaPool dmaPool;
    IOBufferMemoryDescriptor *smmuPtDesc;
    uint8_t *smmuPtVa;
    uint64_t smmuPtPa[kCamSmmuTotalPtPages];
    uint64_t slotPhys0[ELDEN_CAM_DMA_POOL_SLOTS];
    uint32_t slotSegLen0[ELDEN_CAM_DMA_POOL_SLOTS];
    uint32_t slotSegCount[ELDEN_CAM_DMA_POOL_SLOTS];
    bool     smmuTablesReady;

    volatile uint32_t stopReq;
    volatile uint32_t workerRunning;
    uint32_t targetFrames;
    uint32_t reqSensor;
    uint32_t activeSensor;

    volatile uint32_t manualAe;
    volatile uint32_t reqExp;
    volatile uint32_t reqGain;
    volatile uint32_t reqExpGen;
    volatile uint32_t flickerHz;
    volatile uint32_t reqFocus;
    volatile uint32_t reqFocusGen;
    uint32_t curFocus;
    uint64_t lastVcmOffNs;

    CamP3PubSlot pubSlots[kCamP3PubSlots];
    int8_t   pubIdx;
    int8_t   writeIdx;
    bool     frameValid;
    bool     snapPending;
    bool     deferFreeAll;
    uint32_t frameWait;

    uint32_t seq;
    uint32_t width;
    uint32_t height;
    uint32_t curExp;
    uint32_t curGain;
    uint32_t bayerMin;
    uint32_t bayerMax;
    uint32_t bayerMean;
    uint32_t sofCount;
    uint32_t errCount;
    int32_t  lastRc;
    uint64_t lastReadNs;
};

static volatile uint32_t gP3InitState;
static CamP3Runtime *gP3;

static uint64_t camP3NowNs(void)
{
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static bool camP3ParseU32(const char *s, const char **endOut, uint32_t *valOut)
{
    if (!s || *s < '0' || *s > '9') return false;
    uint32_t v = 0u;
    while (*s >= '0' && *s <= '9') {
        if (v > 400000000u) return false;
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
    }
    if (endOut) *endOut = s;
    if (valOut) *valOut = v;
    return true;
}

static CamP3Runtime *camP3GetRuntime(bool create)
{
    if (__atomic_load_n(&gP3InitState, __ATOMIC_ACQUIRE) == 2u) {
        return gP3;
    }
    if (!create) return nullptr;

    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&gP3InitState, &expected, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        auto *rt = static_cast<CamP3Runtime *>(IOMallocZeroData(sizeof(CamP3Runtime)));
        if (rt) {
            rt->ctlLock = IOLockAlloc();
            rt->frameLock = IOLockAlloc();
            rt->poolLock = IOLockAlloc();
            rt->hw.lock = IOLockAlloc();
            if (!rt->ctlLock || !rt->frameLock || !rt->poolLock || !rt->hw.lock) {
                if (rt->ctlLock) IOLockFree(rt->ctlLock);
                if (rt->frameLock) IOLockFree(rt->frameLock);
                if (rt->poolLock) IOLockFree(rt->poolLock);
                if (rt->hw.lock) IOLockFree(rt->hw.lock);
                IOFreeData(rt, sizeof(*rt));
                rt = nullptr;
            } else {
                elden_cam_dma_pool_init(&rt->dmaPool, elden_cam_dma_pool_max_frame_bytes());
                rt->flickerHz = 50u;
                rt->curFocus = ELDEN_GT9764_POS_INIT;
                rt->reqFocus = ELDEN_GT9764_POS_INIT;
                rt->pubIdx = -1;
                rt->writeIdx = 0;
            }
        }
        if (rt) {
            gP3 = rt;
            __atomic_store_n(&gP3InitState, 2u, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&gP3InitState, 0u, __ATOMIC_RELEASE);
        }
        return rt;
    }

    for (unsigned i = 0u; i < 500u; ++i) {
        const uint32_t st = __atomic_load_n(&gP3InitState, __ATOMIC_ACQUIRE);
        if (st == 2u) return gP3;
        if (st == 0u) return nullptr;
        IOSleep(1);
    }
    return nullptr;
}

static int camSmmuEnsureTablesLocked(CamP3Runtime *rt)
{
    if (!rt) return -22;
    if (rt->smmuTablesReady) return 0;

    constexpr uint32_t kPtBytes = kCamSmmuTotalPtPages * 4096u;
    const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                              static_cast<IOOptionBits>(kIOMemoryMapperNone);
    /* Non-contiguous 4 KiB wired pages: zero vm_page_find_contiguous pressure! */
    IOBufferMemoryDescriptor *ptDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, opts, kPtBytes, 0x0000000ffffff000ULL);
    if (!ptDesc) return -12;
    if (ptDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        OSSafeReleaseNULL(ptDesc);
        return -12;
    }
    auto *ptVa = static_cast<uint8_t *>(ptDesc->getBytesNoCopy());
    if (!ptVa || (reinterpret_cast<uintptr_t>(ptVa) & 4095u) != 0u) {
        ptDesc->complete(kIODirectionInOut);
        OSSafeReleaseNULL(ptDesc);
        return -12;
    }

    uint64_t pagePa[kCamSmmuTotalPtPages];
    for (uint32_t p = 0u; p < kCamSmmuTotalPtPages; ++p) {
        IOByteCount segLen = 0;
        const addr64_t pa = ptDesc->getPhysicalSegment(static_cast<IOByteCount>(p) * 4096u,
                                                       &segLen, kIOMemoryMapperNone);
        if (!pa || segLen < 4096u || (pa & 4095ULL) != 0ULL ||
            pa < (2ULL << 30) || pa + 4096ULL > (1ULL << 36)) {
            ptDesc->complete(kIODirectionInOut);
            OSSafeReleaseNULL(ptDesc);
            return -12;
        }
        pagePa[p] = static_cast<uint64_t>(pa);
    }

    memset(ptVa, 0, kPtBytes);
    auto *l1 = reinterpret_cast<uint64_t *>(ptVa);
    /* Only L1[0] (0..1 GiB) is populated -> points to L2 table (page 1); L1[1..63] unmapped. */
    l1[0] = pagePa[1] | 3ULL;
    cleanDcacheRange(ptVa, kPtBytes);

    rt->smmuPtDesc = ptDesc;
    rt->smmuPtVa = ptVa;
    for (uint32_t p = 0u; p < kCamSmmuTotalPtPages; ++p) {
        rt->smmuPtPa[p] = pagePa[p];
    }
    rt->smmuTablesReady = true;
    return 0;
}

static int camSmmuGetRootPa(uint64_t *ptPaOut)
{
    if (!ptPaOut) return -22;
    CamP3Runtime *rt = camP3GetRuntime(true);
    if (!rt) return -12;
    IOLockLock(rt->poolLock);
    const int rc = camSmmuEnsureTablesLocked(rt);
    if (rc == 0) {
        cleanDcacheRange(rt->smmuPtVa, kCamSmmuTotalPtPages * 4096u);
        *ptPaOut = rt->smmuPtPa[0];
    }
    IOLockUnlock(rt->poolLock);
    return rc;
}

static void camSmmuUnmapSlotLocked(CamP3Runtime *rt, uint32_t slotIdx)
{
    if (!rt || !rt->smmuTablesReady || slotIdx >= ELDEN_CAM_DMA_POOL_SLOTS) return;
    const uint64_t slotIova = kCamSmmuIovaBase + static_cast<uint64_t>(slotIdx) * kCamSmmuSlotStride;
    const uint32_t l2Base = static_cast<uint32_t>((slotIova >> 21) & 511u);
    auto *l2 = reinterpret_cast<uint64_t *>(rt->smmuPtVa + 4096u);
    for (uint32_t k = 0u; k < kCamSmmuL3PerSlot; ++k) {
        l2[l2Base + k] = 0ULL;
        uint8_t *l3Page = rt->smmuPtVa + static_cast<size_t>(2u + slotIdx * kCamSmmuL3PerSlot + k) * 4096u;
        memset(l3Page, 0, 4096u);
        cleanDcacheRange(l3Page, 4096u);
    }
    cleanDcacheRange(l2, 4096u);
    rt->slotPhys0[slotIdx] = 0ULL;
    rt->slotSegLen0[slotIdx] = 0u;
    rt->slotSegCount[slotIdx] = 0u;
}

static int camSmmuMapSlotLocked(CamP3Runtime *rt, uint32_t slotIdx,
                                IOBufferMemoryDescriptor *desc, uint32_t bytes,
                                uint64_t *iovaOut)
{
    if (!rt || !desc || !iovaOut || slotIdx >= ELDEN_CAM_DMA_POOL_SLOTS || bytes == 0u) return -22;
    const uint32_t numPages = (bytes + 4095u) >> 12;
    if (numPages == 0u || numPages > kCamSmmuL3PerSlot * 512u) return -22;

    int rc = camSmmuEnsureTablesLocked(rt);
    if (rc != 0) return rc;

    const uint64_t slotIova = kCamSmmuIovaBase + static_cast<uint64_t>(slotIdx) * kCamSmmuSlotStride;
    const uint32_t l2Base = static_cast<uint32_t>((slotIova >> 21) & 511u);
    const uint32_t l3StartPage = 2u + slotIdx * kCamSmmuL3PerSlot;
    auto *l2 = reinterpret_cast<uint64_t *>(rt->smmuPtVa + 4096u);

    for (uint32_t k = 0u; k < kCamSmmuL3PerSlot; ++k) {
        memset(rt->smmuPtVa + static_cast<size_t>(l3StartPage + k) * 4096u, 0, 4096u);
    }

    uint64_t firstPa = 0ULL;
    uint32_t firstSegLen = 0u;
    uint32_t segCount = 0u;
    uint32_t pageIdx = 0u;
    IOByteCount off = 0;
    while (off < bytes) {
        IOByteCount segLen = 0;
        const addr64_t segPa = desc->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!segPa || segLen < 4096u || (segPa & 4095ULL) != 0ULL ||
            segPa < (2ULL << 30) || segPa + segLen > (1ULL << 36)) {
            camSmmuUnmapSlotLocked(rt, slotIdx);
            return -12;
        }
        if (segCount == 0u) {
            firstPa = static_cast<uint64_t>(segPa);
            firstSegLen = (segLen > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(segLen);
        }
        segCount++;

        const IOByteCount rem = bytes - off;
        const IOByteCount useLen = (segLen < rem) ? segLen : rem;
        const uint32_t segPages = static_cast<uint32_t>((useLen + 4095u) >> 12);
        for (uint32_t p = 0u; p < segPages && pageIdx < numPages; ++p, ++pageIdx) {
            const uint32_t l3Idx = pageIdx >> 9;
            const uint32_t entryIdx = pageIdx & 511u;
            auto *l3 = reinterpret_cast<uint64_t *>(
                rt->smmuPtVa + static_cast<size_t>(l3StartPage + l3Idx) * 4096u);
            l3[entryIdx] = (static_cast<uint64_t>(segPa) + static_cast<uint64_t>(p) * 4096ULL) |
                           kSmmuL3LeafAttr;
        }
        off += useLen;
    }
    if (pageIdx != numPages) {
        camSmmuUnmapSlotLocked(rt, slotIdx);
        return -12;
    }

    const uint32_t usedL3 = (numPages + 511u) >> 9;
    for (uint32_t k = 0u; k < kCamSmmuL3PerSlot; ++k) {
        cleanDcacheRange(rt->smmuPtVa + static_cast<size_t>(l3StartPage + k) * 4096u, 4096u);
        l2[l2Base + k] = (k < usedL3) ? (rt->smmuPtPa[l3StartPage + k] | 3ULL) : 0ULL;
    }
    cleanDcacheRange(l2, 4096u);

    rt->slotPhys0[slotIdx] = firstPa;
    rt->slotSegLen0[slotIdx] = firstSegLen;
    rt->slotSegCount[slotIdx] = segCount;
    *iovaOut = slotIova;
    return 0;
}

static int camDmaPoolAllocSlot(void *ctx, uint32_t slotIdx, uint32_t bytes, void **handleOut,
                               uint8_t **virtOut, uint64_t *iovaOut)
{
    auto *rt = static_cast<CamP3Runtime *>(ctx);
    if (!rt || !handleOut || !virtOut || !iovaOut || bytes == 0u ||
        slotIdx >= ELDEN_CAM_DMA_POOL_SLOTS) {
        return -22;
    }
    /* Regular non-contiguous 4 KiB wired pages (NO kIOMemoryPhysicallyContiguous):
     *   - Zero vm_page_find_contiguous(3828) scans or fragmentation stalls!
     *   - Mapped contiguously into isolated 32-bit SMMU IOVA with >17 MiB guard holes. */
    const uint32_t allocBytes = (bytes + 4095u) & ~4095u;
    if (allocBytes < bytes) return -22;
    const IOOptionBits dmaOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                 static_cast<IOOptionBits>(kIOMemoryMapperNone);
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, dmaOpts, allocBytes, 0x0000000ffffff000ULL);
    if (!desc) return -12;
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        OSSafeReleaseNULL(desc);
        return -12;
    }
    auto *virt = static_cast<uint8_t *>(desc->getBytesNoCopy());
    if (!virt || (reinterpret_cast<uintptr_t>(virt) & 4095u) != 0u) {
        desc->complete(kIODirectionInOut);
        OSSafeReleaseNULL(desc);
        return -12;
    }

    uint64_t iova = 0ULL;
    const int mapRc = camSmmuMapSlotLocked(rt, slotIdx, desc, allocBytes, &iova);
    if (mapRc != 0) {
        desc->complete(kIODirectionInOut);
        OSSafeReleaseNULL(desc);
        return mapRc;
    }

    *handleOut = desc;
    *virtOut = virt;
    *iovaOut = iova;
    return 0;
}

static void camDmaPoolFreeSlot(void *ctx, uint32_t slotIdx, void *handle)
{
    auto *rt = static_cast<CamP3Runtime *>(ctx);
    if (rt && slotIdx < ELDEN_CAM_DMA_POOL_SLOTS) {
        camSmmuUnmapSlotLocked(rt, slotIdx);
    }
    auto *desc = static_cast<IOBufferMemoryDescriptor *>(handle);
    if (!desc) return;
    desc->complete(kIODirectionInOut);
    OSSafeReleaseNULL(desc);
}

static void camDmaPoolZeroClean(void *, uint8_t *virt, uint32_t bytes)
{
    if (!virt || bytes == 0u) return;
    memset(virt, 0, bytes);
    cleanInvalidateDcacheRange(virt, bytes);
}

static int camDmaPoolAcquireLease(uint32_t frameBytes, EldenCamDmaLease *leaseOut)
{
    CamP3Runtime *rt = camP3GetRuntime(true);
    if (!rt) return -12;
    const EldenCamDmaPoolOps ops = {
        rt, camDmaPoolAllocSlot, camDmaPoolFreeSlot, camDmaPoolZeroClean,
    };
    IOLockLock(rt->poolLock);
    const int rc = elden_cam_dma_pool_acquire(&rt->dmaPool, &ops, frameBytes, leaseOut);
    IOLockUnlock(rt->poolLock);
    return rc;
}

static void camDmaPoolReleaseLease(EldenCamDmaLease *lease)
{
    if (!lease || !lease->active) return;
    CamP3Runtime *rt = camP3GetRuntime(false);
    if (!rt) return;
    const EldenCamDmaPoolOps ops = {
        rt, camDmaPoolAllocSlot, camDmaPoolFreeSlot, camDmaPoolZeroClean,
    };
    IOLockLock(rt->poolLock);
    elden_cam_dma_pool_release(&rt->dmaPool, &ops, lease);
    IOLockUnlock(rt->poolLock);
}

static void camP3ReserveDmaPoolBoot(void)
{
    CamP3Runtime *rt = camP3GetRuntime(true);
    if (!rt) {
        printf("ELDEN-CAM-P3: boot DMA pool reserve skipped (runtime alloc failed)\n");
        return;
    }
    const EldenCamDmaPoolOps ops = {
        rt, camDmaPoolAllocSlot, camDmaPoolFreeSlot, camDmaPoolZeroClean,
    };
    IOLockLock(rt->poolLock);
    const int rc = elden_cam_dma_pool_reserve(&rt->dmaPool, &ops);
    uint32_t readySlots = 0u;
    uint32_t totalBytes = 0u;
    uint64_t iova[ELDEN_CAM_DMA_POOL_SLOTS] = {};
    uint64_t pa0[ELDEN_CAM_DMA_POOL_SLOTS] = {};
    uint32_t seg0[ELDEN_CAM_DMA_POOL_SLOTS] = {};
    uint32_t nseg[ELDEN_CAM_DMA_POOL_SLOTS] = {};
    for (uint32_t i = 0u; i < ELDEN_CAM_DMA_POOL_SLOTS; ++i) {
        if (rt->dmaPool.slots[i].valid) {
            readySlots++;
            totalBytes += rt->dmaPool.slots[i].capacity;
            iova[i] = rt->dmaPool.slots[i].iova;
            pa0[i] = rt->slotPhys0[i];
            seg0[i] = rt->slotSegLen0[i];
            nseg[i] = rt->slotSegCount[i];
        }
    }
    const uint64_t ptPa = rt->smmuTablesReady ? rt->smmuPtPa[0] : 0ULL;
    IOLockUnlock(rt->poolLock);
    printf("ELDEN-CAM-P3: boot DMA pool slots=%u/%u total=%u B (%u KiB) pt=%#llx "
           "s0(iova=%#llx pa0=%#llx seg=%#x nseg=%u) "
           "s1(iova=%#llx pa0=%#llx seg=%#x nseg=%u) "
           "s2(iova=%#llx pa0=%#llx seg=%#x nseg=%u) rc=%d\n",
           readySlots, static_cast<unsigned>(ELDEN_CAM_DMA_POOL_SLOTS),
           totalBytes, totalBytes >> 10, static_cast<unsigned long long>(ptPa),
           static_cast<unsigned long long>(iova[0]), static_cast<unsigned long long>(pa0[0]), seg0[0], nseg[0],
           static_cast<unsigned long long>(iova[1]), static_cast<unsigned long long>(pa0[1]), seg0[1], nseg[1],
           static_cast<unsigned long long>(iova[2]), static_cast<unsigned long long>(pa0[2]), seg0[2], nseg[2],
           rc);
}

static void camP3FreePubSlots(CamP3Runtime *rt, bool keepPub)
{
    uint8_t *toFree[kCamP3PubSlots] = {};
    uint32_t freeCap[kCamP3PubSlots] = {};

    IOLockLock(rt->frameLock);
    for (uint32_t i = 0u; i < kCamP3PubSlots; ++i) {
        if (keepPub && static_cast<int8_t>(i) == rt->pubIdx) continue;
        if (rt->pubSlots[i].buf && rt->pubSlots[i].readers == 0u) {
            toFree[i] = rt->pubSlots[i].buf;
            freeCap[i] = rt->pubSlots[i].cap;
            rt->pubSlots[i].buf = nullptr;
            rt->pubSlots[i].cap = 0u;
            rt->pubSlots[i].bytes = 0u;
            rt->pubSlots[i].seq = 0u;
            if (static_cast<int8_t>(i) == rt->pubIdx) {
                rt->pubIdx = -1;
                rt->frameValid = false;
            }
        }
    }
    if (!keepPub && rt->pubIdx < 0) {
        rt->deferFreeAll = false;
        rt->snapPending = false;
    }
    IOLockUnlock(rt->frameLock);

    for (uint32_t i = 0u; i < kCamP3PubSlots; ++i) {
        if (toFree[i]) IOFreeData(toFree[i], freeCap[i]);
    }
}

static int camP3AllocPubSlots(CamP3Runtime *rt, uint32_t needBytes)
{
    /* Wait briefly for any in-flight sysctlCamFrame copyout to finish before reallocating. */
    for (unsigned tries = 0u; tries < 50u; ++tries) {
        IOLockLock(rt->frameLock);
        uint32_t busy = 0u;
        for (uint32_t i = 0u; i < kCamP3PubSlots; ++i) busy += rt->pubSlots[i].readers;
        IOLockUnlock(rt->frameLock);
        if (busy == 0u) break;
        IOSleep(1);
    }

    camP3FreePubSlots(rt, false);

    uint8_t *fresh[kCamP3PubSlots] = {};
    for (uint32_t i = 0u; i < kCamP3PubSlots; ++i) {
        fresh[i] = static_cast<uint8_t *>(IOMallocZeroData(needBytes));
        if (!fresh[i]) {
            for (uint32_t j = 0u; j < i; ++j) IOFreeData(fresh[j], needBytes);
            return ENOMEM;
        }
    }

    IOLockLock(rt->frameLock);
    for (uint32_t i = 0u; i < kCamP3PubSlots; ++i) {
        if (rt->pubSlots[i].buf) {
            /* Slot still pinned by a slow reader; free our fresh buffer and fail cleanly. */
            IOLockUnlock(rt->frameLock);
            for (uint32_t j = 0u; j < kCamP3PubSlots; ++j) IOFreeData(fresh[j], needBytes);
            return EBUSY;
        }
    }
    for (uint32_t i = 0u; i < kCamP3PubSlots; ++i) {
        rt->pubSlots[i].buf = fresh[i];
        rt->pubSlots[i].cap = needBytes;
        rt->pubSlots[i].bytes = 0u;
        rt->pubSlots[i].seq = 0u;
        rt->pubSlots[i].readers = 0u;
    }
    rt->pubIdx = -1;
    rt->writeIdx = 0;
    rt->frameValid = false;
    rt->snapPending = false;
    rt->deferFreeAll = false;
    IOLockUnlock(rt->frameLock);
    return 0;
}

static void camP3RunAe(EldenCamCci *cci, const EldenCamModeDesc *mode,
                       uint32_t weightedMean10, uint32_t clipPermille, uint32_t flickerHz,
                       uint32_t *curExp, uint32_t *curGain)
{
    const EldenCamAeResult ae = elden_cam_ae_compute_next(
        mode, weightedMean10, clipPermille, flickerHz, *curExp, *curGain);
    if (!ae.changed) return;

    uint32_t appliedExp = *curExp, appliedGain = *curGain;
    if (elden_cam_mode_set_exposure_gain(cci, mode, 0u, ae.next_exp, ae.next_gain,
                                         nullptr, &appliedExp, &appliedGain) == 0) {
        *curExp = appliedExp;
        *curGain = appliedGain;
    }
}

static void camP3WorkerThread(void *arg, wait_result_t)
{
    auto *rt = static_cast<CamP3Runtime *>(arg);
    elden_bind_ncc0(2);

    const uint32_t sensorId = rt->reqSensor;
    const bool isRear = (sensorId == ELDEN_CAM_SENSOR_REAR);
    const enum EldenCamModeId modeId = isRear ? EldenCamModeS5kjns4080x3072 : EldenCamModeGc08a8_3264x2448;
    const EldenCamModeDesc *mode = elden_cam_mode_get(modeId);
    if (!mode) {
        IOLockLock(rt->frameLock);
        rt->lastRc = -22;
        __atomic_store_n(&rt->workerRunning, 0u, __ATOMIC_RELEASE);
        IOLockWakeup(rt->frameLock, &rt->frameWait, false);
        IOLockUnlock(rt->frameLock);
        thread_terminate(current_thread());
        return;
    }

    const uint32_t outW = mode->width >> 1;
    const uint32_t outH = mode->height >> 1;
    const uint32_t payloadBytes = outW * outH * 4u;

    P2ProbeState *st = &rt->hw;
    IOLock *savedLock = st->lock;
    memset(st, 0, sizeof(*st));
    st->lock = savedLock;

    CamActiveStream act;
    memset(&act, 0, sizeof(act));
    bool hwUp = false, streamUp = false, vcmUp = false;
    int rc = 0;

    EldenCamSensor *sensor = isRear ? &st->rearSensor : &st->frontSensor;
    EldenCamCci *cci = isRear ? &st->cci0 : &st->cci1;

    do {
        enum EldenCciClkProfile clkProf = EldenCciClk37p5MHz;
        rc = camHwPowerUp(st, &clkProf);
        if (rc != 0) break;
        hwUp = true;

        const EldenCciIo cciIo = { isRear ? &st->cci0Ctx : &st->cci1Ctx, winMmioRd, winMmioWr, delayUs };
        const EldenCamSensorOps sOps = { st, sensorSetReset, sensorSetMclk, delayUs };

        rc = elden_cci_init(cci, &cciIo, clkProf);
        if (rc != 0) break;
        const EldenCamSensorSpec spec = isRear ? elden_cam_sensor_s5kjns_spec() : elden_cam_sensor_gc08a8_spec();
        rc = elden_cam_sensor_init(sensor, &spec, &st->pmic, cci, &sOps);
        if (rc != 0) break;

        rc = camStreamHwStart(st, sensor, cci, modeId, &act);
        if (rc != 0) break;
        streamUp = true;

        /* Rear GT9764 VCM bring-up (WL2868C LDO5=2.808V + shared LDO7=1.8V, cci0_i2c0 @ 0x0c).
         * Enforce AN971 100 ms power-off cooldown ONLY if previous rear power-off was <100 ms ago. */
        if (isRear) {
            if (rt->lastVcmOffNs != 0ULL) {
                const uint64_t nowNs = camP3NowNs();
                const uint64_t elapsed = (nowNs > rt->lastVcmOffNs) ? (nowNs - rt->lastVcmOffNs) : 0ULL;
                if (elapsed < kCamP3VcmCooldownNs) {
                    const uint32_t remMs = static_cast<uint32_t>(
                        (kCamP3VcmCooldownNs - elapsed + 999999ULL) / 1000000ULL);
                    if (remMs > 0u) IOSleep(remMs);
                }
            }
            EldenGt9764Config vcmCfg = elden_gt9764_tb322fc_config();
            if (elden_gt9764_init_cci(&st->vcm, &vcmCfg, &st->pmic, cci, delayUs, nullptr) == 0) {
                elden_gt9764_set_deferred_cooldown(&st->vcm, true);
                const int vrc = elden_gt9764_power_on(&st->vcm);
                if (vrc == 0) {
                    vcmUp = true;
                    /* Use 1 ms hop settle during live CDAF (next exposure is 33 ms later);
                     * soft_land_step_us remains 7000 us for smooth power-off landing. */
                    st->vcm.cfg.settling_time_us = 1000u;
                    rt->curFocus = elden_gt9764_get_position(&st->vcm);
                    printf("ELDEN-CAM-P3: vcm gt9764 ON pos=%u info=%#x ver=%#x\n",
                           rt->curFocus, static_cast<unsigned>(st->vcm.ic_info),
                           static_cast<unsigned>(st->vcm.ic_version));
                } else {
                    printf("ELDEN-CAM-P3: vcm gt9764 init rc=%d (fixed-focus fallback)\n", vrc);
                }
            }
        }

        uint32_t curExp = mode->exposure_default;
        uint32_t curGain = mode->gain_default;
        uint32_t appliedExpGen = __atomic_load_n(&rt->reqExpGen, __ATOMIC_ACQUIRE);
        uint32_t appliedFocusGen = __atomic_load_n(&rt->reqFocusGen, __ATOMIC_ACQUIRE);
        uint32_t localFrames = 0u;
        uint64_t lastFrameNs = camP3NowNs();
        uint32_t stallRecoveries = 0u;
        rt->activeSensor = sensorId;
        rt->curExp = curExp;
        rt->curGain = curGain;

        IOLockLock(rt->poolLock);
        const uint32_t poolHits = rt->dmaPool.reuse_hits;
        const uint32_t poolAllocs = rt->dmaPool.alloc_calls;
        uint64_t pa0[ELDEN_CAM_DMA_POOL_SLOTS] = {};
        uint32_t seg0[ELDEN_CAM_DMA_POOL_SLOTS] = {};
        for (uint32_t i = 0u; i < ELDEN_CAM_DMA_POOL_SLOTS; ++i) {
            const uint8_t sidx = act.dmaLease.slot_index[i];
            if (sidx < ELDEN_CAM_DMA_POOL_SLOTS) {
                pa0[i] = rt->slotPhys0[sidx];
                seg0[i] = rt->slotSegLen0[sidx];
            }
        }
        IOLockUnlock(rt->poolLock);

        printf("ELDEN-CAM-P3: stream ON sensor=%s id=0x%04x out=%ux%u target=%u pool_hits=%u pool_allocs=%u "
               "s0=%#llx(pa0=%#llx/seg=%#x) s1=%#llx(pa0=%#llx/seg=%#x) s2=%#llx(pa0=%#llx/seg=%#x)\n",
               isRear ? "rear" : "front", static_cast<unsigned>(act.chipId), outW, outH, rt->targetFrames,
               poolHits, poolAllocs,
               static_cast<unsigned long long>(act.dmaBuf[0].iova), static_cast<unsigned long long>(pa0[0]), seg0[0],
               static_cast<unsigned long long>(act.dmaBuf[1].iova), static_cast<unsigned long long>(pa0[1]), seg0[1],
               static_cast<unsigned long long>(act.dmaBuf[2].iova), static_cast<unsigned long long>(pa0[2]), seg0[2]);

        while (!__atomic_load_n(&rt->stopReq, __ATOMIC_ACQUIRE)) {
            const uint64_t now = camP3NowNs();
            if (rt->targetFrames == 0u) {
                IOLockLock(rt->frameLock);
                const uint64_t lastRd = rt->lastReadNs;
                IOLockUnlock(rt->frameLock);
                if (now > lastRd && (now - lastRd) > kCamP3IdleTimeoutNs) {
                    printf("ELDEN-CAM-P3: idle timeout 30s sensor=%s -> closing\n", isRear ? "rear" : "front");
                    break;
                }
            }

            const uint32_t expGen = __atomic_load_n(&rt->reqExpGen, __ATOMIC_ACQUIRE);
            if (expGen != appliedExpGen) {
                appliedExpGen = expGen;
                uint32_t aExp = curExp, aGain = curGain;
                if (elden_cam_mode_set_exposure_gain(cci, mode, 0u, rt->reqExp, rt->reqGain,
                                                     nullptr, &aExp, &aGain) == 0) {
                    curExp = aExp;
                    curGain = aGain;
                }
            }

            const uint32_t focusGen = __atomic_load_n(&rt->reqFocusGen, __ATOMIC_ACQUIRE);
            if (focusGen != appliedFocusGen) {
                appliedFocusGen = focusGen;
                if (isRear && vcmUp) {
                    uint16_t appliedPos = static_cast<uint16_t>(rt->curFocus);
                    if (elden_gt9764_set_position(&st->vcm, rt->reqFocus, &appliedPos) == 0) {
                        rt->curFocus = appliedPos;
                    }
                }
            }

            EldenCamIfeIrqEvent ev;
            if (elden_cam_ife_poll_irq(&st->ife, &ev) == -5 && ev.overflow) {
                EldenCamFrameDone flushDone;
                while (elden_cam_ife_dequeue_frame(&st->ife, &flushDone) == 0) {
                    (void)elden_cam_ife_queue_buf(&st->ife, &flushDone.buf);
                }
                rt->errCount++;
                const int recRc = elden_cam_ife_recover_overflow(&st->ife);
                if (recRc != 0 || !st->ife.streaming) {
                    printf("ELDEN-CAM-P3: overflow recovery failed sensor=%s rc=%d seq=%u\n",
                           isRear ? "rear" : "front", recRc, rt->seq);
                    rc = recRc ? recRc : -5;
                    break;
                }
            }

            bool gotAny = false;
            EldenCamFrameDone done;
            while (elden_cam_ife_dequeue_frame(&st->ife, &done) == 0) {
                if (!done.error && done.buf.cookie < ELDEN_CAM_DMA_POOL_SLOTS) {
                    gotAny = true;
                    lastFrameNs = camP3NowNs();
                    stallRecoveries = 0u;
                    localFrames++;
                    const uint32_t idx = done.buf.cookie;
                    cleanInvalidateDcacheRange(act.dmaVirt[idx], act.frameBytes);

                    /* Pick a free write slot (never equal to pubIdx and zero active readers). */
                    IOLockLock(rt->frameLock);
                    int8_t wIdx = -1;
                    if (rt->writeIdx >= 0 && rt->writeIdx < static_cast<int8_t>(kCamP3PubSlots) &&
                        rt->writeIdx != rt->pubIdx &&
                        rt->pubSlots[rt->writeIdx].buf &&
                        rt->pubSlots[rt->writeIdx].readers == 0u) {
                        wIdx = rt->writeIdx;
                    } else {
                        for (uint32_t k = 0u; k < kCamP3PubSlots; ++k) {
                            if (static_cast<int8_t>(k) != rt->pubIdx &&
                                rt->pubSlots[k].buf && rt->pubSlots[k].readers == 0u) {
                                wIdx = static_cast<int8_t>(k);
                                break;
                            }
                        }
                    }
                    uint8_t *dstBuf = (wIdx >= 0) ? rt->pubSlots[wIdx].buf : nullptr;
                    const uint32_t nextSeq = rt->seq + 1u;
                    IOLockUnlock(rt->frameLock);

                    if (dstBuf) {
                        EldenCamRaw2x2Stats fStats = {};
                        auto *hdr = reinterpret_cast<EldenCamFrameHdr *>(dstBuf);
                        auto *pix = reinterpret_cast<uint32_t *>(dstBuf + sizeof(EldenCamFrameHdr));
                        (void)elden_cam_raw10_to_rgb10_2x2(act.dmaVirt[idx], mode->width, mode->height,
                                                           act.stride, mode->bayer_order, pix, &fStats);

                        hdr->magic = ELDEN_CAM_FRAME_MAGIC;
                        hdr->version = ELDEN_CAM_FRAME_VERSION;
                        hdr->seq = nextSeq;
                        hdr->sensor_id = sensorId;
                        hdr->width = outW;
                        hdr->height = outH;
                        hdr->rotation_deg = mode->rotation_deg;
                        hdr->black_level = mode->black_level_10b;
                        hdr->bayer_min = fStats.bayer_min;
                        hdr->bayer_max = fStats.bayer_max;
                        hdr->bayer_mean = fStats.weighted_mean_g;
                        hdr->exp_lines = curExp;
                        hdr->gain_code = curGain;
                        hdr->payload_bytes = payloadBytes;
                        hdr->timestamp_ns = camP3NowNs();

                        IOLockLock(rt->frameLock);
                        rt->pubSlots[wIdx].bytes = static_cast<uint32_t>(sizeof(EldenCamFrameHdr)) + payloadBytes;
                        rt->pubSlots[wIdx].seq = nextSeq;
                        rt->pubIdx = wIdx;
                        rt->frameValid = true;
                        rt->seq = nextSeq;
                        rt->width = outW;
                        rt->height = outH;
                        rt->curExp = curExp;
                        rt->curGain = curGain;
                        rt->bayerMin = fStats.bayer_min;
                        rt->bayerMax = fStats.bayer_max;
                        rt->bayerMean = fStats.weighted_mean_g;
                        rt->sofCount = st->ife.sof_count;
                        for (uint32_t k = 0u; k < kCamP3PubSlots; ++k) {
                            if (static_cast<int8_t>(k) != rt->pubIdx && rt->pubSlots[k].readers == 0u) {
                                rt->writeIdx = static_cast<int8_t>(k);
                                break;
                            }
                        }
                        IOLockWakeup(rt->frameLock, &rt->frameWait, false);
                        IOLockUnlock(rt->frameLock);

                        if (!__atomic_load_n(&rt->manualAe, __ATOMIC_ACQUIRE) &&
                            (localFrames == 2u || localFrames == 5u || localFrames == 8u ||
                             (localFrames > 8u && (localFrames & 3u) == 0u))) {
                            const uint32_t flk = __atomic_load_n(&rt->flickerHz, __ATOMIC_ACQUIRE);
                            camP3RunAe(cci, mode, fStats.weighted_mean_g, fStats.clip_permille,
                                       flk, &curExp, &curGain);
                        }
                    }
                }
                /* Always return buffer to IFE ring while streaming so WM23 never starves before stop. */
                (void)elden_cam_ife_queue_buf(&st->ife, &done.buf);
            }

            if (rt->targetFrames > 0u && localFrames >= rt->targetFrames) {
                break;
            }
            if (!gotAny) {
                const uint64_t stallNow = camP3NowNs();
                const uint64_t stallNs = (stallNow > lastFrameNs) ? (stallNow - lastFrameNs) : 0ULL;
                if (stallRecoveries < kCamP3MaxStallRecoveries &&
                    stallNs >= kCamP3StallRecoverNs * static_cast<uint64_t>(stallRecoveries + 1u) &&
                    st->ife.streaming) {
                    EldenCamFrameDone flushDone;
                    while (elden_cam_ife_dequeue_frame(&st->ife, &flushDone) == 0) {
                        (void)elden_cam_ife_queue_buf(&st->ife, &flushDone.buf);
                    }
                    stallRecoveries++;
                    rt->errCount++;
                    printf("ELDEN-CAM-P3: RDI stall %llu ms sensor=%s seq=%u sof=%u -> inline CSID/WM recovery #%u\n",
                           static_cast<unsigned long long>(stallNs / 1000000ULL),
                           isRear ? "rear" : "front", rt->seq, st->ife.sof_count, stallRecoveries);
                    const int recRc = elden_cam_ife_recover_overflow(&st->ife);
                    if (recRc != 0 || !st->ife.streaming) {
                        rc = recRc ? recRc : -110;
                        break;
                    }
                } else if (stallNs >= kCamP3HardTimeoutNs) {
                    rc = -110;
                    break;
                }
            }
            IOSleep(1);
        }
    } while (false);

    /* Soft-land and power down rear VCM BEFORE camStreamHwStop (keeps LDO7 up during ramp). */
    if (vcmUp) {
        (void)elden_gt9764_power_off(&st->vcm);
        rt->lastVcmOffNs = camP3NowNs();
        vcmUp = false;
    }
    if (streamUp) camStreamHwStop(st, &act);
    if (hwUp) camHwPowerDown(st);

    IOLockLock(rt->frameLock);
    rt->activeSensor = ELDEN_CAM_SENSOR_NONE;
    rt->lastRc = rc;
    const bool keepSnapSlot = (rt->targetFrames > 0u && rt->frameValid && rt->pubIdx >= 0);
    rt->snapPending = keepSnapSlot;
    rt->deferFreeAll = !keepSnapSlot;
    __atomic_store_n(&rt->workerRunning, 0u, __ATOMIC_RELEASE);
    IOLockWakeup(rt->frameLock, &rt->frameWait, false);
    IOLockUnlock(rt->frameLock);

    /* Free all 3 publish slots immediately on live stream stop (0 B idle RAM);
     * on snap:, free the 2 non-published slots immediately and keep only the snap slot until read. */
    camP3FreePubSlots(rt, keepSnapSlot);

    printf("ELDEN-CAM-P3: stream OFF sensor=%s rc=%d seq=%u exp=%u gain=%u mean=%u min=%u max=%u underruns=%u\n",
           isRear ? "rear" : "front", rc, rt->seq, rt->curExp, rt->curGain,
           rt->bayerMean, rt->bayerMin, rt->bayerMax, st->ife.underruns);

    thread_terminate(current_thread());
}

static void camP3StopLocked(CamP3Runtime *rt)
{
    __atomic_store_n(&rt->stopReq, 1u, __ATOMIC_RELEASE);
    for (unsigned i = 0u; i < 300u && __atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) != 0u; ++i) {
        IOSleep(10);
    }
    camP3FreePubSlots(rt, false);
}

static int camP3StartLocked(CamP3Runtime *rt, uint32_t sensorId, uint32_t targetFrames)
{
    /* If already streaming the requested sensor and caller asked for a snap, wait 1 frame & return. */
    if (targetFrames > 0u &&
        __atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) != 0u &&
        rt->activeSensor == sensorId) {
        IOLockLock(rt->frameLock);
        const uint32_t s0 = rt->seq;
        uint64_t delta = 0ULL;
        nanoseconds_to_absolutetime(300ULL * 1000000ULL, &delta);
        const uint64_t deadline = mach_absolute_time() + delta;
        while (__atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) != 0u && rt->seq == s0) {
            if (mach_absolute_time() >= deadline) break;
            int wr = IOLockSleepDeadline(rt->frameLock, &rt->frameWait, deadline, THREAD_ABORTSAFE);
            if (wr == THREAD_TIMED_OUT || wr == THREAD_INTERRUPTED) break;
        }
        const bool ok = rt->frameValid;
        IOLockUnlock(rt->frameLock);
        return ok ? 0 : ETIMEDOUT;
    }

    camP3StopLocked(rt);
    if (__atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) != 0u) {
        return EBUSY;
    }

    const enum EldenCamModeId modeId = (sensorId == ELDEN_CAM_SENSOR_REAR)
                                           ? EldenCamModeS5kjns4080x3072
                                           : EldenCamModeGc08a8_3264x2448;
    const EldenCamModeDesc *mode = elden_cam_mode_get(modeId);
    if (!mode) return EINVAL;
    const uint32_t needBytes = static_cast<uint32_t>(sizeof(EldenCamFrameHdr)) +
                               (mode->width >> 1) * (mode->height >> 1) * 4u;
    const int allocRc = camP3AllocPubSlots(rt, needBytes);
    if (allocRc != 0) return allocRc;

    IOLockLock(rt->frameLock);
    const uint32_t prevSeq = rt->seq;
    rt->lastReadNs = camP3NowNs();
    rt->lastRc = 0;
    IOLockUnlock(rt->frameLock);

    rt->reqSensor = sensorId;
    rt->targetFrames = targetFrames;
    __atomic_store_n(&rt->manualAe, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rt->stopReq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&rt->workerRunning, 1u, __ATOMIC_RELEASE);

    thread_t thr = THREAD_NULL;
    if (kernel_thread_start(camP3WorkerThread, rt, &thr) != KERN_SUCCESS || thr == THREAD_NULL) {
        __atomic_store_n(&rt->workerRunning, 0u, __ATOMIC_RELEASE);
        camP3FreePubSlots(rt, false);
        return ENOMEM;
    }
    thread_deallocate(thr);

    if (targetFrames > 0u) {
        for (unsigned i = 0u; i < 450u && __atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) != 0u; ++i) {
            IOSleep(10);
        }
        const int rc = rt->lastRc;
        if (rc != 0) return (rc < 0) ? -rc : rc;
        return (rt->seq > prevSeq) ? 0 : ETIMEDOUT;
    }

    /* Wait for Frame 0 or worker failure using event wakeup (<1 ms wake latency). */
    IOLockLock(rt->frameLock);
    uint64_t delta = 0ULL;
    nanoseconds_to_absolutetime(2500ULL * 1000000ULL, &delta);
    const uint64_t deadline = mach_absolute_time() + delta;
    while (rt->seq <= prevSeq && __atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) != 0u) {
        if (mach_absolute_time() >= deadline) break;
        int wr = IOLockSleepDeadline(rt->frameLock, &rt->frameWait, deadline, THREAD_ABORTSAFE);
        if (wr == THREAD_TIMED_OUT || wr == THREAD_INTERRUPTED) break;
    }
    const bool gotFirst = (rt->seq > prevSeq);
    const bool stillRunning = (__atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) != 0u);
    const int lastRc = rt->lastRc;
    IOLockUnlock(rt->frameLock);

    if (gotFirst) return 0;
    if (!stillRunning) return (lastRc < 0) ? -lastRc : (lastRc ? lastRc : EIO);
    return ETIMEDOUT;
}

static int sysctlCamCtl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char status[256];
    CamP3Runtime *rt = camP3GetRuntime(false);
    int slen = 0;
    if (!rt) {
        slen = snprintf(status, sizeof(status),
                        "v=3 state=idle sensor=none seq=0 w=0 h=0 exp=0 gain=0 min=0 max=0 mean=0 sof=0 err=0 rc=0 vcm=512 flk=50");
    } else {
        IOLockLock(rt->frameLock);
        const bool streaming = (__atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) != 0u);
        const char *sname = (rt->activeSensor == ELDEN_CAM_SENSOR_REAR) ? "rear"
                          : (rt->activeSensor == ELDEN_CAM_SENSOR_FRONT) ? "front" : "none";
        slen = snprintf(status, sizeof(status),
                        "v=3 state=%s sensor=%s seq=%u w=%u h=%u exp=%u gain=%u min=%u max=%u mean=%u sof=%u err=%u rc=%d vcm=%u flk=%u",
                        streaming ? "streaming" : "idle", sname,
                        rt->seq, rt->width, rt->height, rt->curExp, rt->curGain,
                        rt->bayerMin, rt->bayerMax, rt->bayerMean,
                        rt->sofCount, rt->errCount, rt->lastRc,
                        rt->curFocus, __atomic_load_n(&rt->flickerHz, __ATOMIC_ACQUIRE));
        IOLockUnlock(rt->frameLock);
    }
    if (slen < 0) return EIO;
    size_t outLen = ((size_t)slen < sizeof(status)) ? (size_t)slen + 1u : sizeof(status);
    status[sizeof(status) - 1u] = '\0';

    int error = SYSCTL_OUT(req, status, outLen);
    if (error || req->newptr == USER_ADDR_NULL) {
        return error;
    }
    if (!kauth_cred_issuser(kauth_cred_get())) {
        return EPERM;
    }
    if (req->newlen == 0u || req->newlen > 63u) {
        return EINVAL;
    }

    char cmd[64];
    memset(cmd, 0, sizeof(cmd));
    error = SYSCTL_IN(req, cmd, req->newlen);
    if (error) return error;
    size_t n = req->newlen;
    while (n > 0u && (cmd[n - 1u] == '\0' || cmd[n - 1u] == '\n' || cmd[n - 1u] == '\r' || cmd[n - 1u] == ' ')) {
        cmd[--n] = '\0';
    }
    if (n == 0u) return EINVAL;

    rt = camP3GetRuntime(true);
    if (!rt) return ENOMEM;

    /* Lock-free fast paths for live CDAF focus & flicker controls (never block on open/close). */
    if (strncmp(cmd, "focus:", 6) == 0) {
        const char *p = cmd + 6;
        uint32_t pos = 0u;
        if (!camP3ParseU32(p, &p, &pos) || *p != '\0') return EINVAL;
        if (pos > ELDEN_GT9764_POS_MAX) pos = ELDEN_GT9764_POS_MAX;
        if (__atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) != 0u &&
            rt->activeSensor == ELDEN_CAM_SENSOR_REAR) {
            __atomic_store_n(&rt->reqFocus, pos, __ATOMIC_RELEASE);
            __atomic_fetch_add(&rt->reqFocusGen, 1u, __ATOMIC_ACQ_REL);
        }
        return 0;
    }
    if (strncmp(cmd, "flicker:", 8) == 0) {
        const char *p = cmd + 8;
        uint32_t hz = 0u;
        if (!camP3ParseU32(p, &p, &hz) || *p != '\0' || (hz != 0u && hz != 50u && hz != 60u)) {
            return EINVAL;
        }
        __atomic_store_n(&rt->flickerHz, hz, __ATOMIC_RELEASE);
        return 0;
    }

    IOLockLock(rt->ctlLock);
    int rc = EINVAL;
    if (strcmp(cmd, "open:rear") == 0) {
        rc = camP3StartLocked(rt, ELDEN_CAM_SENSOR_REAR, 0u);
    } else if (strcmp(cmd, "open:front") == 0) {
        rc = camP3StartLocked(rt, ELDEN_CAM_SENSOR_FRONT, 0u);
    } else if (strcmp(cmd, "snap:rear") == 0) {
        rc = camP3StartLocked(rt, ELDEN_CAM_SENSOR_REAR, kCamP3SnapFrames);
    } else if (strcmp(cmd, "snap:front") == 0) {
        rc = camP3StartLocked(rt, ELDEN_CAM_SENSOR_FRONT, kCamP3SnapFrames);
    } else if (strcmp(cmd, "close") == 0) {
        camP3StopLocked(rt);
        rc = 0;
    } else if (strncmp(cmd, "exp:", 4) == 0) {
        const char *p = cmd + 4;
        uint32_t lines = 0u, gain = 0u;
        if (camP3ParseU32(p, &p, &lines) && *p == ':' && camP3ParseU32(p + 1, &p, &gain) && *p == '\0') {
            rt->reqExp = lines;
            rt->reqGain = gain;
            __atomic_store_n(&rt->manualAe, 1u, __ATOMIC_RELEASE);
            __atomic_fetch_add(&rt->reqExpGen, 1u, __ATOMIC_ACQ_REL);
            rc = 0;
        }
    }
    IOLockUnlock(rt->ctlLock);
    return rc;
}

static int sysctlCamFrame SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    if (!kauth_cred_issuser(kauth_cred_get())) {
        return EPERM;
    }
    /* Return ETIMEDOUT (never EAGAIN) when no fresh frame is ready: XNU userland_sysctl()
     * transparently retries EAGAIN up to 8x, which turned a 40 ms wait into a 320 ms stall! */
    CamP3Runtime *rt = camP3GetRuntime(false);
    if (!rt) return ETIMEDOUT;

    bool wantWait = false;
    uint32_t reqSeq = 0u;
    if (req->newptr != USER_ADDR_NULL) {
        if (req->newlen != sizeof(uint32_t)) return EINVAL;
        const int inErr = SYSCTL_IN(req, &reqSeq, sizeof(reqSeq));
        if (inErr) return inErr;
        wantWait = true;
    }

    IOLockLock(rt->frameLock);
    if (wantWait) {
        uint64_t delta = 0ULL;
        nanoseconds_to_absolutetime(kCamP3FrameWaitNs, &delta);
        const uint64_t deadline = mach_absolute_time() + delta;
        while (__atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) != 0u &&
               (!rt->frameValid || rt->pubIdx < 0 || (reqSeq != 0u && rt->seq == reqSeq))) {
            if (mach_absolute_time() >= deadline) break;
            const int wr = IOLockSleepDeadline(rt->frameLock, &rt->frameWait, deadline, THREAD_ABORTSAFE);
            if (wr == THREAD_TIMED_OUT || wr == THREAD_INTERRUPTED) break;
        }
        if (!rt->frameValid || rt->pubIdx < 0 || (reqSeq != 0u && rt->seq == reqSeq)) {
            IOLockUnlock(rt->frameLock);
            return ETIMEDOUT;
        }
    } else if (!rt->frameValid || rt->pubIdx < 0) {
        IOLockUnlock(rt->frameLock);
        return ETIMEDOUT;
    }

    const int8_t idx = rt->pubIdx;
    if (idx < 0 || idx >= static_cast<int8_t>(kCamP3PubSlots) ||
        !rt->pubSlots[idx].buf || rt->pubSlots[idx].bytes < sizeof(EldenCamFrameHdr)) {
        IOLockUnlock(rt->frameLock);
        return ETIMEDOUT;
    }
    rt->lastReadNs = camP3NowNs();
    const uint8_t *buf = rt->pubSlots[idx].buf;
    const uint32_t bytes = rt->pubSlots[idx].bytes;
    rt->pubSlots[idx].readers++;
    IOLockUnlock(rt->frameLock);

    const int err = SYSCTL_OUT(req, buf, bytes);

    uint8_t *toFree[kCamP3PubSlots] = {};
    uint32_t freeCap[kCamP3PubSlots] = {};
    IOLockLock(rt->frameLock);
    rt->pubSlots[idx].readers--;
    const bool idleNow = (__atomic_load_n(&rt->workerRunning, __ATOMIC_ACQUIRE) == 0u);
    const bool releaseSnap = (idleNow && rt->snapPending && req->oldptr != USER_ADDR_NULL && err == 0);
    if (idleNow && (rt->deferFreeAll || releaseSnap)) {
        for (uint32_t i = 0u; i < kCamP3PubSlots; ++i) {
            if (rt->pubSlots[i].buf && rt->pubSlots[i].readers == 0u) {
                toFree[i] = rt->pubSlots[i].buf;
                freeCap[i] = rt->pubSlots[i].cap;
                rt->pubSlots[i].buf = nullptr;
                rt->pubSlots[i].cap = 0u;
                rt->pubSlots[i].bytes = 0u;
                rt->pubSlots[i].seq = 0u;
                if (static_cast<int8_t>(i) == rt->pubIdx) {
                    rt->pubIdx = -1;
                    rt->frameValid = false;
                }
            }
        }
        if (rt->pubIdx < 0) {
            rt->snapPending = false;
            rt->deferFreeAll = false;
        }
    }
    IOLockUnlock(rt->frameLock);

    for (uint32_t i = 0u; i < kCamP3PubSlots; ++i) {
        if (toFree[i]) IOFreeData(toFree[i], freeCap[i]);
    }
    return err;
}

} // namespace

SYSCTL_PROC(_kern, OID_AUTO, elden_cam_ctl,
            CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlCamCtl, "A",
            "camera-ctl");

SYSCTL_PROC(_kern, OID_AUTO, elden_cam_frame,
            CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlCamFrame, "-",
            "camera-frame");

extern "C" void elden_cam_p2_probe(void)
{
    /* Pre-reserve 3 x 15 MiB SMMU-isolated RDI0 DMA slots (regular 4 KiB wired pages mapped
     * into strict 4 KiB L1->L2->L3 CB78 tables): zero vm_page_find_contiguous, 0 mW idle HW. */
    camP3ReserveDmaPoolBoot();

    const unsigned mode = readConfigU32("elden-cam", 0u);
    if (mode < 3u) return;
    if (__atomic_exchange_n(&gP2Started, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    auto *st = static_cast<P2ProbeState *>(IOMallocZeroData(sizeof(P2ProbeState)));
    if (!st) {
        printf("ELDEN-CAM-P2: alloc failed\n");
        return;
    }
    st->mode = mode;
    st->status.mode = mode;
    st->lock = IOLockAlloc();
    if (!st->lock) {
        IOFreeData(st, sizeof(*st));
        return;
    }

    thread_t thr = THREAD_NULL;
    const kern_return_t kr = kernel_thread_start(cameraP2ProbeThread, st, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        printf("ELDEN-CAM-P2: thread start failed kr=%d\n", static_cast<int>(kr));
        IOLockFree(st->lock);
        IOFreeData(st, sizeof(*st));
    }
}

extern "C" int elden_cam_is_active(void)
{
    return (__atomic_load_n(&gCamActiveCount, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

extern "C" int elden_cam_p2_probe_status(EldenCamP2ProbeStatus *out)
{
    if (!out) return -22;
    P2ProbeState *st = __atomic_load_n(&gP2State, __ATOMIC_ACQUIRE);
    if (!st || !st->completed) return -19;
    *out = st->status;
    return 0;
}

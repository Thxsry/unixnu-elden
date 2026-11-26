/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (elden / SM8750P) Dual Camera Subsystem Phase 2 XNU/IOKit Probe for iPadOS 24B156.
 *
 * Safety & footprint invariants:
 *   1. 100% INERT unless /chosen "elden-cam" >= 3 OR boot-arg "elden-cam" >= 3.
 *   2. Zero static C++ constructors; zero FP/SIMD (-mgeneral-regs-only).
 *   3. All runtime state heap-allocated via IOMallocZeroData (__DATA_rw <= 64 B).
 *   4. Reuses Phase 1 WL2868C + CCI + Sensor bring-up and safe shared I2C10 leasing with AW99706
 *      display backlight (never resets I2C10; serializes GCC+0x52010 via weak sm8750_gcc_vote_owner).
 *   5. Bounded 4-frame RDI capture with hard per-frame timeout, Bayer variance & NV12 crop check,
 *      and strict reverse teardown of sensor / CSID / IFE / CSIPHY / PMIC / clocks / DMA. */

#include "EldenCamP2Probe.h"
#include "EldenCamCsiphy.h"
#include "EldenCamIfeRdi.h"
#include "EldenCamModes.h"
#include "EldenCamCci.h"
#include "EldenCamSensor.h"
#include "EldenWl2868c.h"
#include "EldenBacklightResources.h"
#include "GeniI2c.h"
#include "Sm8750Rpmh.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
void elden_bind_ncc0(unsigned core);
}

namespace {

constexpr uint32_t kGccCam2OwnerTag            = 0x43414d32u; /* 'CAM2' */
constexpr uint64_t kGccBasePa                  = ELDEN_BL_GCC_BASE;
constexpr uint32_t kGccMapBytes                = 0xb0000u;
constexpr uint64_t kCamBistMclkBasePa          = 0x01760000ULL;
constexpr uint32_t kCamBistMclkBytes           = 0x6000u;
constexpr uint64_t kCamCcBasePa                = 0x0ade0000ULL;
constexpr uint32_t kCamCcBytes                 = 0x20000u;

/* Verified GCC camera CBCRs (gcc-sm8750.c). */
constexpr uint32_t kGccCamBistMclkAhbCbcr      = 0xa0004u;
constexpr uint32_t kGccCameraAhbCbcr           = 0x26004u;
constexpr uint32_t kGccCameraHfAxiCbcr         = 0x26014u;
constexpr uint32_t kGccCameraSfAxiCbcr         = 0x26024u;
constexpr uint32_t kGccCameraXoCbcr            = 0x26034u;

/* Verified CAM_CC registers (camcc-sm8750.c). */
constexpr uint32_t kCamCcPll0Mode              = 0x00000u;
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
constexpr uint32_t kCamCcTfe0MainCbcr          = 0x11030u;
constexpr uint32_t kCamCcCamnocRtTfe0MainCbcr  = 0x11040u;
constexpr uint32_t kCamCcTfe0MainFastAhbCbcr   = 0x11060u;
constexpr uint32_t kCamCcCphyRxCmdRcgr         = 0x11068u;
constexpr uint32_t kCamCcCci0CmdRcgr           = 0x1126cu;
constexpr uint32_t kCamCcCci0Cbcr              = 0x11284u;
constexpr uint32_t kCamCcCci1CmdRcgr           = 0x11288u;
constexpr uint32_t kCamCcCci1Cbcr              = 0x112a0u;
constexpr uint32_t kCamCcCsidCmdRcgr           = 0x112c0u;
constexpr uint32_t kCamCcCsidCbcr              = 0x112d8u;
constexpr uint32_t kCamCcCamnocRtAxiCmdRcgr    = 0x112e8u;
constexpr uint32_t kCamCcCamnocRtAxiCbcr       = 0x11300u;
constexpr uint32_t kCamCcCamnocNrtAxiCbcr      = 0x11310u;
constexpr uint32_t kCamCcTitanTopGdscr         = 0x1134cu;
constexpr uint32_t kCamCcGdscClkCbcr           = 0x1137cu;
constexpr uint32_t kCamCcSleepClkCbcr          = 0x11398u;
constexpr uint32_t kCamCcCamTopFastAhbCbcr     = 0x1139cu;
constexpr uint32_t kCamCcCamTopAhbCbcr         = 0x113acu;
constexpr uint32_t kCamCcDrvXoCbcr             = 0x113c0u;
constexpr uint32_t kCamCcDrvAhbCbcr            = 0x113c4u;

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

constexpr uint32_t kDiagCropW                  = 64u;
constexpr uint32_t kDiagCropH                  = 48u;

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
    P2WinCount = 19,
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
    EldenCamCsiphy csiphy;
    EldenCamIfeRdi ife;

    uint32_t timerClkHz;

    GeniI2c geni;
    uint32_t savedGeni[11];
    uint32_t savedRcg;
    uint32_t addedVotes;
    bool rootChanged;
    bool votesChanged;
    bool engineChanged;

    EldenCamP2ProbeStatus status;
};

/* Minimal __DATA_rw footprint: 4 B + 8 B (+ 4 B weak merged symbol) = 16 B raw <= 64 B. */
static volatile uint32_t gP2Started;
static P2ProbeState *gP2State;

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
}

static int i2c10AcquireLease(P2ProbeState *st, uint8_t addr7)
{
    st->rootChanged = false;
    st->votesChanged = false;
    st->engineChanged = false;
    st->addedVotes = 0u;

    st->savedRcg = mmioRd(st, P2WinGcc, ELDEN_BL_GCC_RCG);
    if (st->savedRcg == UINT32_MAX || (st->savedRcg & 1u)) return -16;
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

static int camssVoteRpmh(void)
{
    constexpr uint64_t kCmdDbPa = 0x81c60000ULL;
    constexpr uint32_t kCmdDbSz = 0x00020000u;
    constexpr uint64_t kRscPa   = 0x16520000ULL;
    constexpr uint32_t kRscSz   = 0x00010000u;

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

    uint32_t mxcHlvl = 0u, mmcxHlvl = 0u;
    if (Sm8750RpmhArcLevel(&mxc, 0x100u, &mxcHlvl) != 0) Sm8750RpmhArcTop(&mxc, &mxcHlvl);
    if (Sm8750RpmhArcLevel(&mmcx, 0x100u, &mmcxHlvl) != 0) Sm8750RpmhArcTop(&mmcx, &mmcxHlvl);

    uint32_t mm0Addr = 0u, mm0Unit = 0u, mm1Addr = 0u, mm1Unit = 0u;
    uint16_t mm0Width = 0u, mm1Width = 0u;
    uint8_t mm0Vcd = 0u, mm1Vcd = 0u;
    const bool hasMm0 = (Sm8750CmdDbBcm(db, "MM0", &mm0Addr, &mm0Unit, &mm0Width, &mm0Vcd) == 0 && mm0Unit && mm0Width);
    const bool hasMm1 = (Sm8750CmdDbBcm(db, "MM1", &mm1Addr, &mm1Unit, &mm1Width, &mm1Vcd) == 0 && mm1Unit && mm1Width);
    IOFreeData(db, sizeof(*db));

    IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscPa, kRscSz);
    IOMemoryMap *rscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(rscMem);
    if (!rscMap || !rscMap->getVirtualAddress()) {
        OSSafeReleaseNULL(rscMap);
        return -12;
    }
    uintptr_t rscVa = rscMap->getVirtualAddress();
    Sm8750RpmhIo rscIo = { &rscVa, rpmhMapRd, rpmhMapWr, delayUs };
    Sm8750RpmhResult res = {};
    const Sm8750RpmhCmd railCmds[2] = { { mxc.addr, mxcHlvl }, { mmcx.addr, mmcxHlvl } };
    rc = Sm8750RpmhWriteActive(&rscIo, railCmds, 2u, 0x3u, &res);
    if (rc != 0) {
        printf("ELDEN-CAM-P2: rpmh rails fail rc=%d step=%u tcs=%u st=%#x\n", rc, res.step, res.tcs, res.status);
        OSSafeReleaseNULL(rscMap);
        return rc;
    }
    if (hasMm1) {
        uint64_t peak = (15000000ULL * mm1Width) / 32ULL;
        uint64_t vote = (peak * 1000ULL) / mm1Unit;
        if (vote < 1ULL) vote = 1ULL;
        if (vote > 0x3fffULL) vote = 0x3fffULL;
        const Sm8750RpmhCmd bcm1[1] = { { mm1Addr, Sm8750BcmCommand(1, 1, (uint32_t)vote, (uint32_t)vote) } };
        (void)Sm8750RpmhWriteActive(&rscIo, bcm1, 1u, 0x1u, &res);
    }
    if (hasMm0) {
        uint64_t peak = (15000000ULL * mm0Width) / 32ULL;
        uint64_t vote = (peak * 1000ULL) / mm0Unit;
        if (vote < 1ULL) vote = 1ULL;
        if (vote > 0x3fffULL) vote = 0x3fffULL;
        const Sm8750RpmhCmd bcm0[1] = { { mm0Addr, Sm8750BcmCommand(1, 1, (uint32_t)vote, (uint32_t)vote) } };
        (void)Sm8750RpmhWriteActive(&rscIo, bcm0, 1u, 0x1u, &res);
    }
    OSSafeReleaseNULL(rscMap);
    printf("ELDEN-CAM-P2: rpmh OK mxc=%#x(hlvl=%u) mmcx=%#x(hlvl=%u) mm0=%u mm1=%u\n",
           mxc.addr, mxcHlvl, mmcx.addr, mmcxHlvl, (unsigned)hasMm0, (unsigned)hasMm1);
    return 0;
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
    const uint32_t cur = mmioRd(st, P2WinCamCc, gdscrOff);
    if (cur == UINT32_MAX) {
        printf("ELDEN-CAM-P2: gdsc off=%#x rd=0xffffffff\n", gdscrOff);
        return -5;
    }
    if (cur & 1u) mmioWr(st, P2WinCamCc, gdscrOff, cur & ~1u);
    uint32_t v = cur;
    for (unsigned n = 0u; n < 2000u; ++n) {
        v = mmioRd(st, P2WinCamCc, gdscrOff);
        if (v != UINT32_MAX && (v & (1u << 31))) return 0;
        IODelay(5);
    }
    printf("ELDEN-CAM-P2: gdsc timeout off=%#x init=%#x last=%#x\n", gdscrOff, cur, v);
    return -110;
}

static void disableGdsc(const P2ProbeState *st, uint32_t gdscrOff)
{
    const uint32_t cur = mmioRd(st, P2WinCamCc, gdscrOff);
    if (cur != UINT32_MAX && !(cur & 1u)) {
        mmioWr(st, P2WinCamCc, gdscrOff, cur | 1u);
    }
}

static int configRcg2(const P2ProbeState *st, P2Win w, uint32_t cmdOff,
                      uint32_t srcSel, uint32_t hidDiv)
{
    const uint32_t cmd = mmioRd(st, w, cmdOff);
    const uint32_t cfg = mmioRd(st, w, cmdOff + 4u);
    if (cmd == UINT32_MAX || cfg == UINT32_MAX) return -5;

    const uint32_t nextCfg = (cfg & ~0x371fu) | ((srcSel & 7u) << 8) | (hidDiv & 0x1fu);
    mmioWr(st, w, cmdOff + 4u, nextCfg);
    mmioWr(st, w, cmdOff, cmd | 1u);
    for (unsigned n = 0u; n < 500u; ++n) {
        const uint32_t v = mmioRd(st, w, cmdOff);
        if (v != UINT32_MAX && !(v & 1u)) return 0;
        IODelay(5);
    }
    return -110;
}

static int camssClocksBringUp(P2ProbeState *st, enum EldenCciClkProfile *profileOut)
{
    /* 0. Vote RPMh mxc/mmcx + MM0/MM1 BCM before ungating SM8750 GCC camera clocks. */
    const int rpmhRc = camssVoteRpmh();
    if (rpmhRc != 0) return rpmhRc;

    /* 1. GCC camera AHB / XO branches first (HF_AXI & SF_AXI wait on TITAN_TOP GDSC handshake). */
    if (enableCbcr(st, P2WinGcc, kGccCamBistMclkAhbCbcr) != 0 ||
        enableCbcr(st, P2WinGcc, kGccCameraAhbCbcr) != 0 ||
        enableCbcr(st, P2WinGcc, kGccCameraXoCbcr) != 0) {
        return -19;
    }

    (void)enableCbcr(st, P2WinCamBist, kCamBistSleepCbcr);

    /* 2. CAM_CC critical branches + TITAN_TOP & TFE_0 GDSCs. */
    (void)enableCbcr(st, P2WinCamCc, kCamCcDrvAhbCbcr);
    (void)enableCbcr(st, P2WinCamCc, kCamCcDrvXoCbcr);
    (void)enableCbcr(st, P2WinCamCc, kCamCcGdscClkCbcr);
    (void)enableCbcr(st, P2WinCamCc, kCamCcSleepClkCbcr);
    /* QDSS debug XO branch is optional/debug-only and stays halted without QDSS enable; skip wait. */

    if (enableGdsc(st, kCamCcTitanTopGdscr) != 0 || enableGdsc(st, kCamCcTfe0Gdscr) != 0) {
        return -110;
    }

    /* 2b. Now that TITAN_TOP GDSC is powered on, enable GCC camera HF/SF AXI branches.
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

    /* 3. Determine PLL0 availability (1200 MHz -> 400 MHz CSIPHY/CSID/timer, 37.5 MHz CCI;
     *    fallback BI_TCXO 19.2 MHz if PLL0 is not locked). */
    const uint32_t pll0 = mmioRd(st, P2WinCamCc, kCamCcPll0Mode);
    const bool pll0Locked = (pll0 != UINT32_MAX) && ((pll0 & (1u << 31)) != 0u);
    const uint32_t cciSrc   = pll0Locked ? 2u : 0u;
    const uint32_t cciDiv   = pll0Locked ? 31u : 1u;
    const uint32_t mainSrc  = pll0Locked ? 1u : 0u; /* P_CAM_CC_PLL0_OUT_MAIN (1200 MHz) */
    const uint32_t div400   = pll0Locked ? 5u : 1u; /* 2*3 - 1 = 5 -> 400 MHz */
    const uint32_t evenSrc  = pll0Locked ? 2u : 0u; /* P_CAM_CC_PLL0_OUT_EVEN (600 MHz) */
    const uint32_t div300   = pll0Locked ? 3u : 1u; /* 2*2 - 1 = 3 -> 300 MHz */

    *profileOut = pll0Locked ? EldenCciClk37p5MHz : EldenCciClk19p2MHz;
    st->timerClkHz = pll0Locked ? ELDEN_CSIPHY_DEFAULT_TIMER_CLK_HZ : 19200000u;

    if (configRcg2(st, P2WinCamCc, kCamCcSlowAhbCmdRcgr, 0u, 1u) != 0 ||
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
        enableCbcr(st, P2WinCamCc, kCamCcTfe0MainCbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcTfe0MainFastAhbCbcr) != 0 ||
        enableCbcr(st, P2WinCamCc, kCamCcCamnocRtTfe0MainCbcr) != 0) {
        return -110;
    }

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
    disableCbcr(st, P2WinCamBist, kCamBistMclk3Cbcr);
    disableCbcr(st, P2WinCamBist, kCamBistMclk4Cbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCsiphy3Cbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCsi3PhyTimerCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCsiphy4Cbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCsi4PhyTimerCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCsidCsiphyRxCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCsidCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCamnocRtTfe0MainCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcTfe0MainFastAhbCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcTfe0MainCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCamnocRtAxiCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCamnocNrtAxiCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCci0Cbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCci1Cbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCamTopFastAhbCbcr);
    disableCbcr(st, P2WinCamCc, kCamCcCamTopAhbCbcr);
    disableGdsc(st, kCamCcTfe0Gdscr);

    (void)applyTlmmPin(st, P2WinGpioCci0Sda, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(st, P2WinGpioCci0Scl, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(st, P2WinGpioCci1Sda, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(st, P2WinGpioCci1Scl, 0u, 2u, kTlmmPullDown, false, false);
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

/* ==================== Bounded 4-Frame RDI Capture Test ==================== */

static void runBoundedCaptureTest(P2ProbeState *st, EldenCamSensor *sensor, EldenCamCci *cci,
                                  enum EldenCamModeId modeId, EldenCamP2SensorResult *res)
{
    res->attempted = 1u;
    res->passed = 0u;

    const EldenCamModeDesc *mode = elden_cam_mode_get(modeId);
    if (!mode) {
        res->rc = -22;
        return;
    }

    const uint32_t stride = elden_cam_raw10_stride(mode->width);
    const uint32_t frameBytes = elden_cam_raw10_frame_bytes(mode->width, mode->height);
    if (stride == 0u || frameBytes == 0u) {
        res->rc = -22;
        return;
    }

    /* 1. Allocate 2 contiguous 256-byte aligned DMA ping-pong frame buffers. */
    IOBufferMemoryDescriptor *dmaDesc[ELDEN_CAM_INIT_BUF_COUNT] = { nullptr, nullptr };
    EldenCamDmaBuf dmaBuf[ELDEN_CAM_INIT_BUF_COUNT];
    uint8_t *dmaVirt[ELDEN_CAM_INIT_BUF_COUNT] = { nullptr, nullptr };

    for (uint32_t i = 0u; i < ELDEN_CAM_INIT_BUF_COUNT; ++i) {
        const IOOptionBits dmaOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                     static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
        dmaDesc[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, dmaOpts, frameBytes, 0x000000ffffffff00ULL);
        if (!dmaDesc[i] || dmaDesc[i]->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            res->rc = -12;
            goto cleanup_dma;
        }
        IOByteCount segLen = 0;
        const addr64_t phys = dmaDesc[i]->getPhysicalSegment(0, &segLen, 0);
        if (!phys || segLen < frameBytes || (phys & (ELDEN_CAM_DMA_ALIGN_BYTES - 1u)) != 0u) {
            res->rc = -12;
            goto cleanup_dma;
        }
        dmaVirt[i] = static_cast<uint8_t *>(dmaDesc[i]->getBytesNoCopy());
        if (!dmaVirt[i]) {
            res->rc = -12;
            goto cleanup_dma;
        }
        memset(dmaVirt[i], 0, frameBytes);
        dmaBuf[i].iova = static_cast<uint64_t>(phys);
        dmaBuf[i].size = frameBytes;
        dmaBuf[i].cookie = i;
    }

    {
        bool sensorPowered = false;
        bool sensorStreaming = false;
        bool phyEnabled = false;
        bool ifeStarted = false;
        int rc = 0;

        do {
            /* 2. Power on sensor & verify chip ID via Phase 1 driver. */
            rc = elden_cam_sensor_power_on(sensor);
            if (rc != 0) break;
            sensorPowered = true;

            rc = elden_cam_sensor_read_chip_id(sensor, &res->chip_id);
            if (rc != 0) break;

            /* 3. Program verified streaming mode registers over CCI. */
            rc = elden_cam_mode_apply(cci, mode, delayUs, nullptr);
            if (rc != 0) break;

            /* 4. Configure & enable SM8750 CSIPHY (3=rear, 4=front). */
            WinCtx *phyCtx = (mode->csiphy_id == 3u) ? &st->phy3Ctx : &st->phy4Ctx;
            const EldenCsiphyIo phyIo = { phyCtx, winMmioRd, winMmioWr, delayUs };
            rc = elden_csiphy_init(&st->csiphy, mode->csiphy_id, &phyIo);
            if (rc != 0) break;
            res->csiphy_hw_ver = st->csiphy.hw_version;

            EldenCsiphyConfig phyCfg;
            phyCfg.csiphy_id = mode->csiphy_id;
            phyCfg.phase = EldenCsiphyMode2PhGen2;
            phyCfg.num_data_lanes = mode->num_data_lanes;
            for (uint8_t i = 0u; i < 4u; ++i) phyCfg.sensor_lanes[i] = mode->sensor_lanes[i];
            phyCfg.link_freq_hz = mode->link_freq_hz;
            phyCfg.timer_clk_hz = st->timerClkHz;
            phyCfg.enable_skew_cal = false;

            rc = elden_csiphy_enable(&st->csiphy, &phyCfg);
            if (rc != 0) break;
            phyEnabled = true;
            res->csiphy_settle = st->csiphy.settle_cnt;

            /* 5. Initialize CSID-980 + VFE-gen4 IFE0 RDI0, queue ping-pong DMA buffers, start RDI. */
            const EldenCamIfeIo ifeIo = { st, ifeCsidRd, ifeCsidWr, ifeVfeRd, ifeVfeWr, delayUs };
            rc = elden_cam_ife_init(&st->ife, false, &ifeIo);
            if (rc != 0) break;
            res->csid_hw_ver = st->ife.csid_hw_version;

            for (uint32_t i = 0u; i < ELDEN_CAM_INIT_BUF_COUNT; ++i) {
                rc = elden_cam_ife_queue_buf(&st->ife, &dmaBuf[i]);
                if (rc != 0) break;
            }
            if (rc != 0) break;

            EldenCamIfeStreamCfg ifeCfg;
            memset(&ifeCfg, 0, sizeof(ifeCfg));
            ifeCfg.csiphy_id = mode->csiphy_id;
            ifeCfg.rdi_index = 0u;
            ifeCfg.num_data_lanes = mode->num_data_lanes;
            ifeCfg.lane_assign = st->csiphy.lane_map.csid_lane_assign;
            ifeCfg.csi2_dt = mode->csi2_dt;
            ifeCfg.virtual_channel = 0u;
            ifeCfg.width = mode->width;
            ifeCfg.height = mode->height;
            ifeCfg.crop_enable = false;

            rc = elden_cam_ife_start(&st->ife, &ifeCfg);
            if (rc != 0) break;
            ifeStarted = true;

            /* 6. Start sensor MIPI streaming and run bounded 4-frame capture poll loop. */
            rc = elden_cam_mode_set_stream(cci, mode, true);
            if (rc != 0) break;
            sensorStreaming = true;

            uint32_t captured = 0u;
            uint32_t lastBufIdx = 0u;
            /* Hard cap: 800 ms total across 4 frames (~133 ms nominal @ 30 fps) -> never hangs. */
            for (unsigned poll = 0u; poll < 800u && captured < ELDEN_CAM_P2_CAPTURE_FRAMES; ++poll) {
                EldenCamIfeIrqEvent ev;
                const int prc = elden_cam_ife_poll_irq(&st->ife, &ev);
                if (prc == -5 && ev.overflow) {
                    (void)elden_cam_ife_recover_overflow(&st->ife);
                }
                EldenCamFrameDone done;
                while (elden_cam_ife_dequeue_frame(&st->ife, &done) == 0) {
                    if (!done.error && done.buf.cookie < ELDEN_CAM_INIT_BUF_COUNT) {
                        captured++;
                        lastBufIdx = done.buf.cookie;
                    }
                    if (captured < ELDEN_CAM_P2_CAPTURE_FRAMES) {
                        (void)elden_cam_ife_queue_buf(&st->ife, &done.buf);
                    }
                }
                IOSleep(1);
            }

            res->sof_count = st->ife.sof_count;
            res->frames_done = captured;
            res->overflows = st->ife.overflows;
            res->recoveries = st->ife.recoveries;

            if (captured < ELDEN_CAM_P2_CAPTURE_FRAMES) {
                rc = -110;
                break;
            }

            /* 7. Verify non-zero Bayer pixel variance & run diagnostic 64x48 RAW10 -> NV12 check. */
            EldenCamBayerStats stats;
            rc = elden_cam_raw10_bayer_stats(dmaVirt[lastBufIdx], mode->width, mode->height,
                                             stride, &stats);
            if (rc == 0) {
                res->bayer_min = stats.min_val;
                res->bayer_max = stats.max_val;
                res->bayer_variance_q8 = stats.variance_q8;

                const size_t yBytes = (size_t)kDiagCropW * (size_t)kDiagCropH;
                const size_t uvBytes = yBytes / 2u;
                auto *nv12 = static_cast<uint8_t *>(IOMallocZeroData(yBytes + uvBytes));
                if (nv12) {
                    const uint32_t cropY = (mode->height - kDiagCropH) / 2u;
                    const uint8_t *cropPtr = dmaVirt[lastBufIdx] + (size_t)cropY * (size_t)stride;
                    if (elden_cam_raw10_to_nv12(cropPtr, kDiagCropW, kDiagCropH, stride,
                                                mode->bayer_order, EldenColorBt601Full,
                                                mode->black_level_10b,
                                                nv12, kDiagCropW, nv12 + yBytes, kDiagCropW) == 0) {
                        res->nv12_center_y = nv12[(kDiagCropH / 2u) * kDiagCropW + (kDiagCropW / 2u)];
                    }
                    IOFreeData(nv12, yBytes + uvBytes);
                }

                if (stats.variance_q8 == 0ULL || stats.nonzero_count == 0ULL) {
                    rc = -42; /* Flat / zero frame */
                }
            }
        } while (false);

        if (sensorStreaming) (void)elden_cam_mode_set_stream(cci, mode, false);
        if (ifeStarted) (void)elden_cam_ife_stop(&st->ife);
        if (phyEnabled) (void)elden_csiphy_disable(&st->csiphy);
        if (sensorPowered) (void)elden_cam_sensor_power_off(sensor);
        res->rc = rc;
        res->passed = (rc == 0) ? 1u : 0u;
    }

cleanup_dma:
    for (uint32_t i = 0u; i < ELDEN_CAM_INIT_BUF_COUNT; ++i) {
        if (dmaDesc[i]) {
            dmaDesc[i]->complete(kIODirectionInOut);
            OSSafeReleaseNULL(dmaDesc[i]);
        }
    }
}

static void cameraP2ProbeThread(void *arg, wait_result_t)
{
    auto *st = static_cast<P2ProbeState *>(arg);
    elden_bind_ncc0(2);

    /* Wait for display backlight qualification on shared I2C10 to settle. */
    IOSleep(3500);

    if (!mapWindows(st)) {
        st->status.pmic_rc = -12;
        printf("ELDEN-CAM-P2: mmio map failed mode=%u\n", st->mode);
        goto done;
    }

    {
        const EldenWl2868cIo pmicIo = { st, pmicI2cRead8, pmicI2cWrite8, pmicSetReset, delayUs };
        const int pmicRc = elden_wl2868c_init(&st->pmic, &pmicIo, ELDEN_WL2868C_I2C_ADDR, false);
        st->status.pmic_rc = pmicRc;
        st->status.pmic_id = st->pmic.chip_id;
        st->status.pmic_ok = (pmicRc == 0) ? 1u : 0u;
        if (pmicRc != 0) {
            printf("ELDEN-CAM-P2: wl2868c init failed rc=%d id=%#x\n",
                   pmicRc, static_cast<unsigned>(st->pmic.chip_id));
            goto cleanup_unmap;
        }
        elden_wl2868c_apply_tb322fc_limits(&st->pmic);

        enum EldenCciClkProfile clkProf = EldenCciClk37p5MHz;
        const int clkRc = camssClocksBringUp(st, &clkProf);
        if (clkRc != 0) {
            st->status.rear.rc = clkRc;
            st->status.front.rc = clkRc;
            printf("ELDEN-CAM-P2: camss clocks failed rc=%d\n", clkRc);
            (void)elden_wl2868c_shutdown_all(&st->pmic, false);
            goto cleanup_unmap;
        }

        st->cci0Ctx = { st, P2WinCci0 };
        st->cci1Ctx = { st, P2WinCci1 };
        st->phy3Ctx = { st, P2WinCsiphy3 };
        st->phy4Ctx = { st, P2WinCsiphy4 };

        const EldenCciIo cci0Io = { &st->cci0Ctx, winMmioRd, winMmioWr, delayUs };
        const EldenCciIo cci1Io = { &st->cci1Ctx, winMmioRd, winMmioWr, delayUs };
        const EldenCamSensorOps sOps = { st, sensorSetReset, sensorSetMclk, delayUs };

        const bool runRear  = (st->mode == 3u || st->mode >= 5u);
        const bool runFront = (st->mode == 4u || st->mode >= 5u);

        if (runRear) {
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

        if (runFront) {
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

        (void)elden_wl2868c_shutdown_all(&st->pmic, false);
        camssClocksTearDown(st);

        printf("ELDEN-CAM-P2: done mode=%u pmic_id=0x%02x rear(ok=%u rc=%d id=0x%04x phy=%08x csid=%08x frames=%u sof=%u min=%u max=%u var=%llu y=%u) "
               "front(ok=%u rc=%d id=0x%04x phy=%08x csid=%08x frames=%u sof=%u min=%u max=%u var=%llu y=%u)\n",
               st->mode, static_cast<unsigned>(st->status.pmic_id),
               static_cast<unsigned>(st->status.rear.passed), st->status.rear.rc,
               static_cast<unsigned>(st->status.rear.chip_id),
               st->status.rear.csiphy_hw_ver, st->status.rear.csid_hw_ver,
               st->status.rear.frames_done, st->status.rear.sof_count,
               static_cast<unsigned>(st->status.rear.bayer_min),
               static_cast<unsigned>(st->status.rear.bayer_max),
               static_cast<unsigned long long>(st->status.rear.bayer_variance_q8),
               static_cast<unsigned>(st->status.rear.nv12_center_y),
               static_cast<unsigned>(st->status.front.passed), st->status.front.rc,
               static_cast<unsigned>(st->status.front.chip_id),
               st->status.front.csiphy_hw_ver, st->status.front.csid_hw_ver,
               st->status.front.frames_done, st->status.front.sof_count,
               static_cast<unsigned>(st->status.front.bayer_min),
               static_cast<unsigned>(st->status.front.bayer_max),
               static_cast<unsigned long long>(st->status.front.bayer_variance_q8),
               static_cast<unsigned>(st->status.front.nv12_center_y));
    }

cleanup_unmap:
    unmapWindows(st);
done:
    st->completed = true;
    __atomic_store_n(&gP2State, st, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

} // namespace

extern "C" void elden_cam_p2_probe(void)
{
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

extern "C" int elden_cam_p2_probe_status(EldenCamP2ProbeStatus *out)
{
    if (!out) return -22;
    P2ProbeState *st = __atomic_load_n(&gP2State, __ATOMIC_ACQUIRE);
    if (!st || !st->completed) return -19;
    *out = st->status;
    return 0;
}

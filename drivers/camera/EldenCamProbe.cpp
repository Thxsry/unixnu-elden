/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (elden / SM8750P) Dual Camera Subsystem Phase 1 XNU/IOKit Probe for 24B156.
 *
 * Safety & footprint invariants:
 *   1. 100% INERT unless /chosen "elden-cam" >= 1 OR boot-arg "elden-cam" >= 1.
 *   2. Zero static C++ constructors (__GLOBAL__sub_I_); zero FP/SIMD (-mgeneral-regs-only).
 *   3. All runtime state heap-allocated via IOMallocZeroData (__DATA_rw <= 64 B).
 *   4. Safe I2C10 sharing with AW99706 display backlight (0x00888000):
 *      - NEVER resets or re-initializes I2C10 clocks/SCL while backlight is active.
 *      - Checks exact GENI hardware idleness (active/GSI/DMA/FIFO/IRQ) before every lease.
 *      - Saves & restores all 11 GENI engine registers across every transaction.
 *      - Serializes GCC+0x52010 via shared weak sm8750_gcc_vote_owner (tag 'CAM0' 0x43414d30)
 *        plus an internal IOLock; NEVER drops Wrap2 common bits while any sibling is voted. */

#include "EldenCamProbe.h"
#include "EldenCamCci.h"
#include "EldenCamSensor.h"
#include "EldenWl2868c.h"
#include "EldenBacklightResources.h"
#include "GeniI2c.h"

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

constexpr uint32_t kGccCamOwnerTag       = 0x43414d30u; /* 'CAM0' */
constexpr uint64_t kGccBasePa            = ELDEN_BL_GCC_BASE;
constexpr uint32_t kGccMapBytes          = 0xb0000u;    /* Covers 0x1e27c..0xa0004 */
constexpr uint64_t kCamBistMclkBasePa    = 0x01760000ULL;
constexpr uint32_t kCamBistMclkBytes     = 0x6000u;
constexpr uint64_t kCamCcBasePa          = 0x0ade0000ULL;
constexpr uint32_t kCamCcBytes           = 0x20000u;

/* GCC camera AHB / XO branch CBCRs (verified from gcc-sm8750.c lines 3238-3240). */
constexpr uint32_t kGccCamBistMclkAhbCbcr = 0xa0004u;
constexpr uint32_t kGccCameraAhbCbcr      = 0x26004u;
constexpr uint32_t kGccCameraXoCbcr       = 0x26034u;

/* CAM_CC registers (verified from camcc-sm8750.c). */
constexpr uint32_t kCamCcPll0Mode         = 0x00000u;
constexpr uint32_t kCamCcSlowAhbCmdRcgr   = 0x10100u;
constexpr uint32_t kCamCcCci0CmdRcgr      = 0x1126cu;
constexpr uint32_t kCamCcCci0Cbcr         = 0x11284u;
constexpr uint32_t kCamCcCci1CmdRcgr      = 0x11288u;
constexpr uint32_t kCamCcCci1Cbcr         = 0x112a0u;
constexpr uint32_t kCamCcTitanTopGdscr    = 0x1134cu;
constexpr uint32_t kCamCcGdscClkCbcr      = 0x1137cu;
constexpr uint32_t kCamCcSleepClkCbcr     = 0x11398u;
constexpr uint32_t kCamCcCamTopAhbCbcr    = 0x113acu;
constexpr uint32_t kCamCcDrvXoCbcr        = 0x113c0u;
constexpr uint32_t kCamCcDrvAhbCbcr       = 0x113c4u;

/* CAM_BIST_MCLK_CC registers (verified from cambistmclkcc-sm8750.c). */
constexpr uint32_t kCamBistMclk3CmdRcgr   = 0x4054u;
constexpr uint32_t kCamBistMclk3Cbcr      = 0x406cu;
constexpr uint32_t kCamBistMclk4CmdRcgr   = 0x4070u;
constexpr uint32_t kCamBistMclk4Cbcr      = 0x4088u;
constexpr uint32_t kCamBistSleepCbcr      = 0x40f8u;

/* GENI SE2 (I2C10) status/admission registers (matching backlight/Platform.c). */
constexpr uint32_t kGeniStatus            = 0x40u;
constexpr uint32_t kGeniSStatusIrq        = 0x640u;
constexpr uint32_t kGeniTxFifoStatus      = 0x800u;
constexpr uint32_t kGeniGsiEventEn        = 0xe18u;
constexpr uint32_t kGeniPrimaryActive     = 1u << 0;
constexpr uint32_t kGeniSecondaryActive   = 1u << 12;
constexpr uint32_t kGeniPrimaryRxIrq      = 1u << 7;
constexpr uint32_t kGeniSecondaryRxLast   = 1u << 27;
constexpr uint32_t kGeniFifoCountMask     = 0x1ffffffu;

/* TLMM CFG/IO bit layout (pinctrl-sm8750.c). */
constexpr uint32_t kTlmmPullNone          = 0u;
constexpr uint32_t kTlmmPullDown          = 1u;
constexpr uint32_t kTlmmPullUp            = 3u;
constexpr uint32_t kTlmmFuncShift         = 2u;
constexpr uint32_t kTlmmDriveShift        = 6u;
constexpr uint32_t kTlmmOe                = 1u << 9;
constexpr uint32_t kTlmmEgpioPresent      = 1u << 11;
constexpr uint32_t kTlmmEgpioEnable       = 1u << 12;
constexpr uint32_t kTlmmI2cPull           = 1u << 13;
constexpr uint32_t kTlmmOwnedMask         = 0x3fffu;
constexpr uint32_t kTlmmIoOut             = 1u << 1;

enum CamWin {
    CamWinGcc = 0,
    CamWinI2c10 = 1,
    CamWinGpioPmicRst = 2, /* GPIO 126 */
    CamWinCamBist = 3,
    CamWinCamCc = 4,
    CamWinCci0 = 5,
    CamWinCci1 = 6,
    CamWinGpioRearRst = 7, /* GPIO 11 */
    CamWinGpioFrontRst = 8, /* GPIO 7 */
    CamWinGpioMclk3 = 9,   /* GPIO 92 */
    CamWinGpioMclk4 = 10,  /* GPIO 93 */
    CamWinGpioCci0Sda = 11, /* GPIO 113 */
    CamWinGpioCci0Scl = 12, /* GPIO 114 */
    CamWinGpioCci1Sda = 13, /* GPIO 117 */
    CamWinGpioCci1Scl = 14, /* GPIO 118 */
    CamWinCount = 15,
};

constexpr uint32_t kSavedGeniRegs[11] = {
    GENI_DMA_MODE, GENI_TX_PACK0, GENI_TX_PACK1,
    GENI_RX_PACK0, GENI_RX_PACK1, GENI_BYTE_GRAN, GENI_TX_WATERMARK,
    GENI_M_IRQ_EN, GENI_SE_IRQ_EN, GENI_TX_LEN, GENI_RX_LEN,
};

constexpr uint32_t kWrap2Branches[5] = {
    0x232a0u, 0x2329cu, 0x23298u, 0x232b4u, 0x1e27cu,
};

struct CamProbeState;

struct CciCtx {
    CamProbeState *st;
    CamWin win;
};

struct CamProbeState {
    unsigned mode;
    bool completed;
    IOLock *lock;

    IOMemoryMap *maps[CamWinCount];
    uintptr_t bases[CamWinCount];
    uint32_t sizes[CamWinCount];

    EldenWl2868c pmic;
    EldenCamCci cci0;
    EldenCamCci cci1;
    CciCtx cci0Ctx;
    CciCtx cci1Ctx;
    EldenCamSensor rearSensor;
    EldenCamSensor frontSensor;

    /* Temporary I2C10 lease state (only touched while st->lock is held). */
    GeniI2c geni;
    uint32_t savedGeni[11];
    uint32_t savedRcg;
    uint32_t addedVotes;
    bool rootChanged;
    bool votesChanged;
    bool engineChanged;

    EldenCamProbeStatus status;
};

/* Strictly minimal __DATA_rw footprint: 4 B + 8 B (+ 4 B weak merged symbol) = 16 B raw <= 64 B. */
static volatile uint32_t gStarted;
static CamProbeState *gState;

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

static uint32_t mmioRd(const CamProbeState *st, CamWin w, uint32_t off)
{
    const unsigned idx = static_cast<unsigned>(w);
    if (idx >= CamWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return UINT32_MAX;
    }
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return v;
}

static void mmioWr(const CamProbeState *st, CamWin w, uint32_t off, uint32_t val)
{
    const unsigned idx = static_cast<unsigned>(w);
    if (idx >= CamWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return;
    }
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(st->bases[idx] + off) : "memory");
}

static void delayUs(void *, unsigned us)
{
    if (us >= 2000u) IOSleep(us / 1000u);
    else if (us > 0u) IODelay(us);
}

static void unmapWindows(CamProbeState *st)
{
    for (unsigned i = 0; i < CamWinCount; ++i) {
        OSSafeReleaseNULL(st->maps[i]);
        st->bases[i] = 0;
        st->sizes[i] = 0;
    }
}

static bool mapWindows(CamProbeState *st, unsigned count)
{
    static const struct { uint64_t pa; uint32_t bytes; } kWinDesc[CamWinCount] = {
        [CamWinGcc]         = { kGccBasePa, kGccMapBytes },
        [CamWinI2c10]       = { ELDEN_BL_SE_BASE, ELDEN_BL_SE_BYTES },
        [CamWinGpioPmicRst] = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_WL2868C_RESET_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [CamWinCamBist]     = { kCamBistMclkBasePa, kCamBistMclkBytes },
        [CamWinCamCc]       = { kCamCcBasePa, kCamCcBytes },
        [CamWinCci0]        = { ELDEN_CCI0_PA, ELDEN_CCI_MMIO_BYTES },
        [CamWinCci1]        = { ELDEN_CCI1_PA, ELDEN_CCI_MMIO_BYTES },
        [CamWinGpioRearRst] = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_S5KJNS_RESET_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [CamWinGpioFrontRst]= { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_GC08A8_RESET_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [CamWinGpioMclk3]   = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_S5KJNS_MCLK_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [CamWinGpioMclk4]   = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_GC08A8_MCLK_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [CamWinGpioCci0Sda] = { ELDEN_BL_TLMM_BASE + 113ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [CamWinGpioCci0Scl] = { ELDEN_BL_TLMM_BASE + 114ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [CamWinGpioCci1Sda] = { ELDEN_BL_TLMM_BASE + 117ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [CamWinGpioCci1Scl] = { ELDEN_BL_TLMM_BASE + 118ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
    };
    if (count > CamWinCount) return false;
    for (unsigned i = 0; i < count; ++i) {
        IODeviceMemory *mem = IODeviceMemory::withRange(kWinDesc[i].pa, kWinDesc[i].bytes);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        const uintptr_t va = map ? map->getVirtualAddress() : 0;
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
        uint32_t expected = kGccCamOwnerTag;
        return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
    }
    for (unsigned i = 0; i < 500u; ++i) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kGccCamOwnerTag, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 0;
        }
        IODelay(10);
    }
    return -16;
}

static int applyTlmmPin(const CamProbeState *st, CamWin w, uint8_t func, uint8_t driveMa,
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

/* ==================== Safe Shared I2C10 (QUP2 SE2) Lease Layer ==================== */

static uint32_t geniSeRead(void *ctx, uint32_t reg)
{
    return mmioRd(static_cast<const CamProbeState *>(ctx), CamWinI2c10, reg);
}

static void geniSeWrite(void *ctx, uint32_t reg, uint32_t val)
{
    /* Poll mode: keep physical SE IRQ forwarding masked while status bits drive geni_i2c_poll. */
    mmioWr(static_cast<const CamProbeState *>(ctx), CamWinI2c10, reg, (reg == GENI_SE_IRQ_EN) ? 0u : val);
}

static bool i2c10HwIdle(const CamProbeState *st, bool checkIrq)
{
    const uint32_t status = mmioRd(st, CamWinI2c10, kGeniStatus);
    const uint32_t gsi    = mmioRd(st, CamWinI2c10, kGeniGsiEventEn);
    const uint32_t dma    = mmioRd(st, CamWinI2c10, GENI_DMA_MODE);
    const uint32_t tx     = mmioRd(st, CamWinI2c10, kGeniTxFifoStatus);
    const uint32_t rx     = mmioRd(st, CamWinI2c10, GENI_RX_FIFO_STATUS);
    if (status == UINT32_MAX || gsi == UINT32_MAX || dma == UINT32_MAX ||
        tx == UINT32_MAX || rx == UINT32_MAX) {
        return false;
    }
    if ((status & (kGeniPrimaryActive | kGeniSecondaryActive)) || gsi || dma ||
        (tx & kGeniFifoCountMask) || (rx & kGeniFifoCountMask)) {
        return false;
    }
    if (checkIrq) {
        const uint32_t mIrq = mmioRd(st, CamWinI2c10, GENI_M_IRQ_STATUS);
        const uint32_t sIrq = mmioRd(st, CamWinI2c10, kGeniSStatusIrq);
        if (mIrq == UINT32_MAX || sIrq == UINT32_MAX) return false;
        /* Match backlight/Platform.c: tolerate SM8750's sticky idle M_RX_IRQ (0x80) and S_RX_LAST. */
        if (mIrq & ~(GENI_M_TX_WATERMARK | kGeniPrimaryRxIrq)) return false;
        if (sIrq & ~kGeniSecondaryRxLast) return false;
    }
    return true;
}

static void i2c10ReleaseLease(CamProbeState *st)
{
    if (st->engineChanged) {
        /* Wait briefly for hardware idle before restoring backlight's saved engine configuration. */
        for (unsigned n = 0; n < 500u && !i2c10HwIdle(st, false); ++n) IODelay(2);
        mmioWr(st, CamWinI2c10, GENI_SE_IRQ_EN, 0u);
        for (unsigned i = 0; i < 11u; ++i) {
            if (kSavedGeniRegs[i] != GENI_SE_IRQ_EN) {
                mmioWr(st, CamWinI2c10, kSavedGeniRegs[i], st->savedGeni[i]);
            }
        }
        const uint32_t mIrq = mmioRd(st, CamWinI2c10, GENI_M_IRQ_STATUS);
        if (mIrq != UINT32_MAX && (mIrq & kGeniPrimaryRxIrq)) {
            mmioWr(st, CamWinI2c10, GENI_M_IRQ_CLEAR, kGeniPrimaryRxIrq | GENI_M_RX_WATERMARK | GENI_M_RX_LAST);
        }
        mmioWr(st, CamWinI2c10, GENI_SE_IRQ_EN, st->savedGeni[8]);
        st->engineChanged = false;
    }
    if (st->votesChanged) {
        if (gccVoteLock(true) == 0) {
            const uint32_t live = mmioRd(st, CamWinGcc, ELDEN_BL_GCC_VOTE);
            if (live != UINT32_MAX) {
                uint32_t drop = st->addedVotes;
                if (live & ELDEN_BL_GCC_SIBLINGS) drop &= ~ELDEN_BL_GCC_COMMON;
                const uint32_t next = live & ~drop;
                if (next != live) mmioWr(st, CamWinGcc, ELDEN_BL_GCC_VOTE, next);
            }
            (void)gccVoteLock(false);
        }
        st->addedVotes = 0u;
        st->votesChanged = false;
    }
    if (st->rootChanged) {
        const uint32_t live = mmioRd(st, CamWinGcc, ELDEN_BL_GCC_RCG);
        if (live != UINT32_MAX) {
            mmioWr(st, CamWinGcc, ELDEN_BL_GCC_RCG, (live & ~2u) | (st->savedRcg & 2u));
        }
        st->rootChanged = false;
    }
}

static int i2c10AcquireLease(CamProbeState *st, uint8_t addr7)
{
    st->rootChanged = false;
    st->votesChanged = false;
    st->engineChanged = false;
    st->addedVotes = 0u;

    /* 1. Preserve bootloader/backlight RCG source & divider; only assert ROOT_EN if off. */
    st->savedRcg = mmioRd(st, CamWinGcc, ELDEN_BL_GCC_RCG);
    if (st->savedRcg == UINT32_MAX || (st->savedRcg & 1u)) return -16;
    if (!(st->savedRcg & 2u)) {
        mmioWr(st, CamWinGcc, ELDEN_BL_GCC_RCG, st->savedRcg | 2u);
        st->rootChanged = true;
    }
    bool rootUp = false;
    for (unsigned n = 0; n < 1000u; ++n) {
        const uint32_t r = mmioRd(st, CamWinGcc, ELDEN_BL_GCC_RCG);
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

    /* 2. Vote Wrap2 common + SE2 under shared sm8750_gcc_vote_owner ('CAM0'). */
    if (gccVoteLock(true) != 0) {
        i2c10ReleaseLease(st);
        return -16;
    }
    const uint32_t live = mmioRd(st, CamWinGcc, ELDEN_BL_GCC_VOTE);
    if (live == UINT32_MAX) {
        (void)gccVoteLock(false);
        i2c10ReleaseLease(st);
        return -5;
    }
    const uint32_t want = ELDEN_BL_GCC_COMMON | ELDEN_BL_GCC_SE_VOTE;
    st->addedVotes = want & ~live;
    const uint32_t next = live | want;
    if (next != live) mmioWr(st, CamWinGcc, ELDEN_BL_GCC_VOTE, next);
    const bool ok = (mmioRd(st, CamWinGcc, ELDEN_BL_GCC_VOTE) == next);
    const int uerr = gccVoteLock(false);
    if (!ok || uerr != 0) {
        i2c10ReleaseLease(st);
        return -5;
    }
    st->votesChanged = (st->addedVotes != 0u);

    /* 3. Confirm Wrap2 AHB/core/SE2 branches are running. */
    for (unsigned i = 0; i < 5u; ++i) {
        bool up = false;
        for (unsigned n = 0; n < 1000u; ++n) {
            const uint32_t v = mmioRd(st, CamWinGcc, kWrap2Branches[i]);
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

    /* 4. NEVER reset or re-init I2C10 while AW99706 backlight is active!
     *    Require firmware-configured I2C engine + hardware idle (with brief backoff if BL busy). */
    bool idle = false;
    for (unsigned retry = 0; retry < 10u; ++retry) {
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

    const uint32_t fw = mmioRd(st, CamWinI2c10, GENI_FW_REVISION);
    const uint32_t ifDis = mmioRd(st, CamWinI2c10, GENI_IF_DISABLE);
    const uint32_t clkCfg = mmioRd(st, CamWinI2c10, GENI_CLK_CFG);
    const uint32_t scl = mmioRd(st, CamWinI2c10, GENI_SCL_COUNTERS);
    if (((fw >> 8) & 0xffu) != GENI_PROTO_I2C || (ifDis & 1u) ||
        !(clkCfg & 1u) || clkCfg == UINT32_MAX || !scl || scl == UINT32_MAX) {
        i2c10ReleaseLease(st);
        return -19;
    }

    /* 5. Snapshot all 11 engine registers and prepare non-destructive poll session. */
    for (unsigned i = 0; i < 11u; ++i) {
        st->savedGeni[i] = mmioRd(st, CamWinI2c10, kSavedGeniRegs[i]);
    }
    st->engineChanged = true;
    mmioWr(st, CamWinI2c10, GENI_SE_IRQ_EN, 0u);
    const GeniIo gio = { geniSeRead, geniSeWrite, st };
    uint32_t cfg = 0;
    if (geni_i2c_prepare(&st->geni, &gio, addr7, &cfg) != 0) {
        i2c10ReleaseLease(st);
        return -19;
    }
    return 0;
}

static int i2c10XferLocked(CamProbeState *st, uint8_t addr7, uint8_t reg, uint8_t *val, bool writing)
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
    for (unsigned stage = 0; stage < 3u; ++stage) {
        for (unsigned n = 0; n < 1000u; ++n) {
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
    auto *st = static_cast<CamProbeState *>(ctx);
    IOLockLock(st->lock);
    const int rc = i2c10XferLocked(st, addr, reg, val, false);
    IOLockUnlock(st->lock);
    return rc;
}

static int pmicI2cWrite8(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    auto *st = static_cast<CamProbeState *>(ctx);
    IOLockLock(st->lock);
    const int rc = i2c10XferLocked(st, addr, reg, &val, true);
    IOLockUnlock(st->lock);
    return rc;
}

static int pmicSetReset(void *ctx, bool assertReset)
{
    auto *st = static_cast<CamProbeState *>(ctx);
    /* GPIO 126 ACTIVE_LOW: assertReset=true -> LOW, false -> HIGH. */
    return applyTlmmPin(st, CamWinGpioPmicRst, 0u, 2u, kTlmmPullNone, true, !assertReset);
}

/* ==================== CAM_CC / CAM_BIST_MCLK_CC / Sensor Ops ==================== */

static int enableCbcr(const CamProbeState *st, CamWin w, uint32_t off)
{
    const uint32_t cur = mmioRd(st, w, off);
    if (cur == UINT32_MAX) return -5;
    if (!(cur & 1u)) mmioWr(st, w, off, cur | 1u);
    if (cur & (1u << 1)) {
        IODelay(200);
        return 0;
    }
    for (unsigned n = 0; n < 1000u; ++n) {
        const uint32_t v = mmioRd(st, w, off);
        if (v != UINT32_MAX && !(v & (1u << 31))) return 0;
        IODelay(5);
    }
    return -110;
}

static void disableCbcr(const CamProbeState *st, CamWin w, uint32_t off)
{
    const uint32_t cur = mmioRd(st, w, off);
    if (cur != UINT32_MAX && (cur & 1u)) {
        mmioWr(st, w, off, cur & ~1u);
    }
}

static int configRcg2(const CamProbeState *st, CamWin w, uint32_t cmdOff,
                      uint32_t srcSel, uint32_t hidDiv)
{
    const uint32_t cmd = mmioRd(st, w, cmdOff);
    const uint32_t cfg = mmioRd(st, w, cmdOff + 4u);
    if (cmd == UINT32_MAX || cfg == UINT32_MAX) return -5;

    const uint32_t nextCfg = (cfg & ~0x371fu) | ((srcSel & 7u) << 8) | (hidDiv & 0x1fu);
    mmioWr(st, w, cmdOff + 4u, nextCfg);
    mmioWr(st, w, cmdOff, cmd | 1u); /* UPDATE */
    for (unsigned n = 0; n < 500u; ++n) {
        const uint32_t v = mmioRd(st, w, cmdOff);
        if (v != UINT32_MAX && !(v & 1u)) return 0;
        IODelay(5);
    }
    return -110;
}

static int camClocksBringUp(CamProbeState *st, enum EldenCciClkProfile *profileOut)
{
    /* 1. Ensure GCC camera & MCLK AHB/XO branches are enabled. */
    if (enableCbcr(st, CamWinGcc, kGccCamBistMclkAhbCbcr) != 0 ||
        enableCbcr(st, CamWinGcc, kGccCameraAhbCbcr) != 0 ||
        enableCbcr(st, CamWinGcc, kGccCameraXoCbcr) != 0) {
        return -19;
    }

    /* 2. Enable CAM_BIST_MCLK_CC sleep CBCR (0x40f8). */
    (void)enableCbcr(st, CamWinCamBist, kCamBistSleepCbcr);

    /* 3. Enable CAM_CC critical CBCRs & TITAN_TOP GDSC (0x1134c). */
    (void)enableCbcr(st, CamWinCamCc, kCamCcDrvAhbCbcr);
    (void)enableCbcr(st, CamWinCamCc, kCamCcDrvXoCbcr);
    (void)enableCbcr(st, CamWinCamCc, kCamCcGdscClkCbcr);
    (void)enableCbcr(st, CamWinCamCc, kCamCcSleepClkCbcr);

    const uint32_t gdsc = mmioRd(st, CamWinCamCc, kCamCcTitanTopGdscr);
    if (gdsc == UINT32_MAX) return -5;
    if (gdsc & 1u) { /* SW_COLLAPSE */
        mmioWr(st, CamWinCamCc, kCamCcTitanTopGdscr, gdsc & ~1u);
    }
    bool gdscOn = false;
    for (unsigned n = 0; n < 2000u; ++n) {
        const uint32_t v = mmioRd(st, CamWinCamCc, kCamCcTitanTopGdscr);
        if (v != UINT32_MAX && (v & (1u << 31))) { /* PWR_ON */
            gdscOn = true;
            break;
        }
        IODelay(5);
    }
    if (!gdscOn) return -110;

    /* 4. Check CAM_CC_PLL0 lock: if locked -> 37.5 MHz (PLL0_OUT_EVEN / 16); else 19.2 MHz BI_TCXO. */
    const uint32_t pll0 = mmioRd(st, CamWinCamCc, kCamCcPll0Mode);
    const bool pll0Locked = (pll0 != UINT32_MAX) && ((pll0 & (1u << 31)) != 0u);
    const uint32_t cciSrc = pll0Locked ? 2u : 0u;  /* 2=PLL0_OUT_EVEN, 0=BI_TCXO */
    const uint32_t cciDiv = pll0Locked ? 31u : 1u; /* 2*16-1=31 -> 37.5 MHz; 2*1-1=1 -> 19.2 MHz */
    *profileOut = pll0Locked ? EldenCciClk37p5MHz : EldenCciClk19p2MHz;

    if (configRcg2(st, CamWinCamCc, kCamCcSlowAhbCmdRcgr, 0u, 1u) != 0 ||
        enableCbcr(st, CamWinCamCc, kCamCcCamTopAhbCbcr) != 0 ||
        configRcg2(st, CamWinCamCc, kCamCcCci0CmdRcgr, cciSrc, cciDiv) != 0 ||
        enableCbcr(st, CamWinCamCc, kCamCcCci0Cbcr) != 0 ||
        configRcg2(st, CamWinCamCc, kCamCcCci1CmdRcgr, cciSrc, cciDiv) != 0 ||
        enableCbcr(st, CamWinCamCc, kCamCcCci1Cbcr) != 0) {
        return -110;
    }

    /* 5. Configure CCI0 (GPIO 113/114) & CCI1 (GPIO 117/118) pins (func 1, 2 mA, pull-up). */
    if (applyTlmmPin(st, CamWinGpioCci0Sda, 1u, 2u, kTlmmPullUp, false, false) != 0 ||
        applyTlmmPin(st, CamWinGpioCci0Scl, 1u, 2u, kTlmmPullUp, false, false) != 0 ||
        applyTlmmPin(st, CamWinGpioCci1Sda, 1u, 2u, kTlmmPullUp, false, false) != 0 ||
        applyTlmmPin(st, CamWinGpioCci1Scl, 1u, 2u, kTlmmPullUp, false, false) != 0) {
        return -5;
    }
    return 0;
}

static void camClocksTearDown(CamProbeState *st)
{
    disableCbcr(st, CamWinCamBist, kCamBistMclk3Cbcr);
    disableCbcr(st, CamWinCamBist, kCamBistMclk4Cbcr);
    disableCbcr(st, CamWinCamCc, kCamCcCci0Cbcr);
    disableCbcr(st, CamWinCamCc, kCamCcCci1Cbcr);
    disableCbcr(st, CamWinCamCc, kCamCcCamTopAhbCbcr);
    /* Return CCI pins to DTS sleep state (func 0, 2 mA, pull-down). */
    (void)applyTlmmPin(st, CamWinGpioCci0Sda, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(st, CamWinGpioCci0Scl, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(st, CamWinGpioCci1Sda, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(st, CamWinGpioCci1Scl, 0u, 2u, kTlmmPullDown, false, false);
}

static uint32_t cciMmioRd(void *ctx, uint32_t off)
{
    auto *c = static_cast<CciCtx *>(ctx);
    return mmioRd(c->st, c->win, off);
}

static void cciMmioWr(void *ctx, uint32_t off, uint32_t val)
{
    auto *c = static_cast<CciCtx *>(ctx);
    mmioWr(c->st, c->win, off, val);
}

static int sensorSetReset(void *ctx, uint8_t gpio, bool assertReset)
{
    auto *st = static_cast<CamProbeState *>(ctx);
    CamWin w = CamWinCount;
    if (gpio == ELDEN_S5KJNS_RESET_GPIO) w = CamWinGpioRearRst;
    else if (gpio == ELDEN_GC08A8_RESET_GPIO) w = CamWinGpioFrontRst;
    else return -22;
    /* ACTIVE_LOW: assertReset=true -> LOW, false -> HIGH. */
    return applyTlmmPin(st, w, 0u, 2u, kTlmmPullNone, true, !assertReset);
}

static int sensorSetMclk(void *ctx, uint8_t mclkId, bool enable, uint32_t hz)
{
    auto *st = static_cast<CamProbeState *>(ctx);
    uint32_t cmdOff = 0u, cbcrOff = 0u;
    CamWin pinWin = CamWinCount;
    if (mclkId == ELDEN_S5KJNS_MCLK_ID) {
        cmdOff = kCamBistMclk3CmdRcgr;
        cbcrOff = kCamBistMclk3Cbcr;
        pinWin = CamWinGpioMclk3;
    } else if (mclkId == ELDEN_GC08A8_MCLK_ID) {
        cmdOff = kCamBistMclk4CmdRcgr;
        cbcrOff = kCamBistMclk4Cbcr;
        pinWin = CamWinGpioMclk4;
    } else {
        return -22;
    }
    if (!enable) {
        disableCbcr(st, CamWinCamBist, cbcrOff);
        return 0;
    }
    if (hz != 19200000u) return -22;
    /* Configure GPIO 92 (cam_mclk) or GPIO 93 (cam_aon_mclk4), func 1, 2 mA, no-pull. */
    int rc = applyTlmmPin(st, pinWin, 1u, 2u, kTlmmPullNone, false, false);
    if (rc != 0) return rc;
    /* 19.2 MHz straight from BI_TCXO (src_sel=0, hid_div=1 -> no PLL needed). */
    rc = configRcg2(st, CamWinCamBist, cmdOff, 0u, 1u);
    if (rc != 0) return rc;
    return enableCbcr(st, CamWinCamBist, cbcrOff);
}

static void cameraProbeThread(void *arg, wait_result_t)
{
    auto *st = static_cast<CamProbeState *>(arg);
    elden_bind_ncc0(2);

    /* Wait for display backlight (AW99706 on shared I2C10) initial qualification to settle. */
    IOSleep(3000);

    const unsigned winCount = (st->mode == 1u) ? 3u : static_cast<unsigned>(CamWinCount);
    if (!mapWindows(st, winCount)) {
        st->status.pmic_rc = -12;
        printf("ELDEN-CAM: mmio map failed mode=%u\n", st->mode);
        goto done;
    }

    {
        const EldenWl2868cIo pmicIo = { st, pmicI2cRead8, pmicI2cWrite8, pmicSetReset, delayUs };
        const bool idOnly = (st->mode == 1u);
        int pmicRc = elden_wl2868c_init(&st->pmic, &pmicIo, ELDEN_WL2868C_I2C_ADDR, idOnly);
        st->status.pmic_rc = pmicRc;
        st->status.pmic_id = st->pmic.chip_id;
        st->status.pmic_ok = (pmicRc == 0) ? 1u : 0u;
        printf("ELDEN-CAM: mode=%u wl2868c(0x2f) rc=%d id=%#x\n",
               st->mode, pmicRc, static_cast<unsigned>(st->pmic.chip_id));
        if (pmicRc != 0 || idOnly) goto cleanup_unmap;

        elden_wl2868c_apply_tb322fc_limits(&st->pmic);

        enum EldenCciClkProfile clkProf = EldenCciClk37p5MHz;
        int clkRc = camClocksBringUp(st, &clkProf);
        if (clkRc != 0) {
            st->status.rear_rc = clkRc;
            st->status.front_rc = clkRc;
            printf("ELDEN-CAM: cam_cc bring-up failed rc=%d\n", clkRc);
            (void)elden_wl2868c_shutdown_all(&st->pmic, false);
            goto cleanup_unmap;
        }

        st->cci0Ctx = { st, CamWinCci0 };
        st->cci1Ctx = { st, CamWinCci1 };
        const EldenCciIo cci0Io = { &st->cci0Ctx, cciMmioRd, cciMmioWr, delayUs };
        const EldenCciIo cci1Io = { &st->cci1Ctx, cciMmioRd, cciMmioWr, delayUs };
        const int cci0Rc = elden_cci_init(&st->cci0, &cci0Io, clkProf);
        const int cci1Rc = elden_cci_init(&st->cci1, &cci1Io, clkProf);
        printf("ELDEN-CAM: cci clk=%s cci0(rc=%d ver=%#x) cci1(rc=%d ver=%#x)\n",
               (clkProf == EldenCciClk37p5MHz) ? "37.5MHz" : "19.2MHz",
               cci0Rc, st->cci0.hw_version, cci1Rc, st->cci1.hw_version);

        const EldenCamSensorOps sOps = { st, sensorSetReset, sensorSetMclk, delayUs };

        if (cci0Rc == 0) {
            const EldenCamSensorSpec rearSpec = elden_cam_sensor_s5kjns_spec();
            (void)elden_cam_sensor_init(&st->rearSensor, &rearSpec, &st->pmic, &st->cci0, &sOps);
            uint16_t rearId = 0u;
            int rrc = elden_cam_sensor_probe_id(&st->rearSensor, &rearId);
            st->status.rear_rc = rrc;
            st->status.rear_chip_id = rearId;
            st->status.rear_ok = (rrc == 0) ? 1u : 0u;
        } else {
            st->status.rear_rc = cci0Rc;
        }

        if (cci1Rc == 0) {
            const EldenCamSensorSpec frontSpec = elden_cam_sensor_gc08a8_spec();
            (void)elden_cam_sensor_init(&st->frontSensor, &frontSpec, &st->pmic, &st->cci1, &sOps);
            uint16_t frontId = 0u;
            int frc = elden_cam_sensor_probe_id(&st->frontSensor, &frontId);
            st->status.front_rc = frc;
            st->status.front_chip_id = frontId;
            st->status.front_ok = (frc == 0) ? 1u : 0u;
        } else {
            st->status.front_rc = cci1Rc;
        }

        (void)elden_wl2868c_shutdown_all(&st->pmic, false);
        camClocksTearDown(st);

        printf("ELDEN-CAM: probe done rear(s5kjns@0x56 rc=%d id=%#x ok=%u) "
               "front(gc08a8@0x31 rc=%d id=%#x ok=%u)\n",
               st->status.rear_rc, static_cast<unsigned>(st->status.rear_chip_id),
               static_cast<unsigned>(st->status.rear_ok),
               st->status.front_rc, static_cast<unsigned>(st->status.front_chip_id),
               static_cast<unsigned>(st->status.front_ok));
    }

cleanup_unmap:
    unmapWindows(st);
done:
    st->completed = true;
    __atomic_store_n(&gState, st, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

} // namespace

extern "C" void elden_cam_probe(void)
{
    const unsigned mode = readConfigU32("elden-cam", 0u);
    if (mode == 0u || mode >= 3u) return;
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    auto *st = static_cast<CamProbeState *>(IOMallocZeroData(sizeof(CamProbeState)));
    if (!st) {
        printf("ELDEN-CAM: alloc failed\n");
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
    const kern_return_t kr = kernel_thread_start(cameraProbeThread, st, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        printf("ELDEN-CAM: thread start failed kr=%d\n", static_cast<int>(kr));
        IOLockFree(st->lock);
        IOFreeData(st, sizeof(*st));
    }
}

extern "C" int elden_cam_probe_status(EldenCamProbeStatus *out)
{
    if (!out) return -22;
    CamProbeState *st = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
    if (!st || !st->completed) return -19;
    *out = st->status;
    return 0;
}

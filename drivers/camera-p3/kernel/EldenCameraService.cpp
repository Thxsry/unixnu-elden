/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual Camera Phase 3 IOService (EldenCameraService) for iPadOS 27.2.1 (24B156).
 *
 * Compiled with -Oz -Wall -Wextra -Werror -mgeneral-regs-only -fno-sanitize=signed-integer-overflow.
 * __DATA,__mod_init_func is stripped and __GLOBAL__sub_I_EldenCameraService.cpp /
 * __GLOBAL__sub_I_EldenCameraUserClient.cpp are globalized for explicit preModLoad/postModLoad
 * registration in elden_camera_service_publish() (identical to EldenButtonsService/EldenAudioDevice). */

#include "EldenCameraService.h"
#include "EldenCameraUserClient.h"
#include "EldenCamRing.h"
#include "EldenGt9764.h"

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
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
void elden_bind_ncc0(unsigned core);
void elden_cam_svc_static_init(void) __asm__("__GLOBAL__sub_I_EldenCameraService.cpp");
void elden_cam_uc_static_init(void)  __asm__("__GLOBAL__sub_I_EldenCameraUserClient.cpp");
}

#define super IOService
OSDefineMetaClassAndStructors(EldenCameraService, IOService)

namespace {

constexpr uint32_t kGccCam3OwnerTag        = 0x43414d33u; /* 'CAM3' */
constexpr uint64_t kGccBasePa              = ELDEN_BL_GCC_BASE;
constexpr uint32_t kGccMapBytes            = 0xb0000u;
constexpr uint64_t kCamBistMclkBasePa      = 0x01760000ULL;
constexpr uint32_t kCamBistMclkBytes       = 0x6000u;
constexpr uint64_t kCamCcBasePa            = 0x0ade0000ULL;
constexpr uint32_t kCamCcBytes             = 0x20000u;
constexpr uint64_t kAppsSmmuBasePa         = 0x15000000ULL;
constexpr uint32_t kAppsSmmuBytes          = 0x00100000u;

/* S5KJNS indoor-usable cold-start operating point (31.43 ms @ 8.0x; see S5KJNS-DARK-FRAME-AUDIT.md). */
constexpr uint32_t kS5kjnsInitExposure     = 0x0bc0u; /* 3008 lines (< VTS-10 = 3174) */
constexpr uint32_t kS5kjnsInitGain         = 256u;    /* 8.0x (1/32 steps) */

/* GCC / CAM_CC / CAM_BIST / SMMU / GENI / TLMM register offsets (hardware-proven in Phase 2). */
constexpr uint32_t kGccCamBistMclkAhbCbcr     = 0xa0004u;
constexpr uint32_t kGccCameraAhbCbcr          = 0x26004u;
constexpr uint32_t kGccCameraHfAxiCbcr        = 0x26014u;
constexpr uint32_t kGccCameraSfAxiCbcr        = 0x26024u;
constexpr uint32_t kGccCameraXoCbcr           = 0x26034u;

constexpr uint32_t kCamCcPll0Base             = 0x00000u;
constexpr uint32_t kCamCcPll3Base             = 0x03000u;
constexpr uint32_t kPllOffMode                = 0x00u;
constexpr uint32_t kPllOffOpmode              = 0x04u;
constexpr uint32_t kPllOffLVal                = 0x10u;
constexpr uint32_t kPllOffAlphaVal            = 0x14u;
constexpr uint32_t kPllOffUserCtl             = 0x18u;
constexpr uint32_t kPllOffUserCtlU            = 0x1cu;
constexpr uint32_t kPllOffConfigCtl           = 0x20u;
constexpr uint32_t kPllOffConfigCtlU          = 0x24u;
constexpr uint32_t kPllOffConfigCtlU1         = 0x28u;
constexpr uint32_t kPllOutCtrl                = 1u << 0;
constexpr uint32_t kPllResetN                 = 1u << 2;
constexpr uint32_t kPllLockDet                = 1u << 31;
constexpr uint32_t kPllOpmodeRun              = 1u;
constexpr uint32_t kPllCalLVal                = 0x44u;

constexpr uint32_t kCamCcCsidCsiphyRxCbcr     = 0x10020u;
constexpr uint32_t kCamCcCsi3PhyTimerCmdRcgr  = 0x10064u;
constexpr uint32_t kCamCcCsi3PhyTimerCbcr     = 0x1007cu;
constexpr uint32_t kCamCcCsiphy3Cbcr          = 0x10080u;
constexpr uint32_t kCamCcCsi4PhyTimerCmdRcgr  = 0x10084u;
constexpr uint32_t kCamCcCsi4PhyTimerCbcr     = 0x1009cu;
constexpr uint32_t kCamCcCsiphy4Cbcr          = 0x100a0u;
constexpr uint32_t kCamCcFastAhbCmdRcgr       = 0x100dcu;
constexpr uint32_t kCamCcSlowAhbCmdRcgr       = 0x10100u;
constexpr uint32_t kCamCcTfe0Gdscr            = 0x11004u;
constexpr uint32_t kCamCcTfe0CmdRcgr          = 0x11018u;
constexpr uint32_t kCamCcTfe0MainCbcr         = 0x11030u;
constexpr uint32_t kCamCcCamnocRtTfe0MainCbcr = 0x11040u;
constexpr uint32_t kCamCcTfe0MainFastAhbCbcr  = 0x11060u;
constexpr uint32_t kCamCcCphyRxCmdRcgr        = 0x11068u;
constexpr uint32_t kCamCcTfe1CmdRcgr          = 0x11098u;
constexpr uint32_t kCamCcCamnocRtTfe1MainCbcr = 0x110c0u;
constexpr uint32_t kCamCcTfe2CmdRcgr          = 0x11100u;
constexpr uint32_t kCamCcCamnocRtTfe2MainCbcr = 0x11128u;
constexpr uint32_t kCamCcCci0CmdRcgr          = 0x1126cu;
constexpr uint32_t kCamCcCci0Cbcr             = 0x11284u;
constexpr uint32_t kCamCcCci1CmdRcgr          = 0x11288u;
constexpr uint32_t kCamCcCci1Cbcr             = 0x112a0u;
constexpr uint32_t kCamCcCsidCmdRcgr          = 0x112c0u;
constexpr uint32_t kCamCcCsidCbcr             = 0x112d8u;
constexpr uint32_t kCamCcCamnocRtAxiCmdRcgr   = 0x112e8u;
constexpr uint32_t kCamCcCamnocRtAxiCbcr      = 0x11300u;
constexpr uint32_t kCamCcCamnocNrtAxiCbcr     = 0x11310u;
constexpr uint32_t kCamCcCamnocDcdXoCbcr      = 0x11320u;
constexpr uint32_t kCamCcCamnocXoCbcr         = 0x11324u;
constexpr uint32_t kCamCcQdssDebugXoCbcr      = 0x11348u;
constexpr uint32_t kCamCcTitanTopGdscr        = 0x1134cu;
constexpr uint32_t kCamCcCoreAhbCbcr          = 0x11360u;
constexpr uint32_t kCamCcXoCmdRcgr            = 0x11364u;
constexpr uint32_t kCamCcGdscClkCbcr          = 0x1137cu;
constexpr uint32_t kCamCcSleepClkCbcr         = 0x11398u;
constexpr uint32_t kCamCcCamTopFastAhbCbcr    = 0x1139cu;
constexpr uint32_t kCamCcCamTopAhbCbcr        = 0x113acu;
constexpr uint32_t kCamCcDrvXoCbcr            = 0x113c0u;
constexpr uint32_t kCamCcDrvAhbCbcr           = 0x113c4u;

constexpr uint32_t kCamBistMclk3CmdRcgr       = 0x4054u;
constexpr uint32_t kCamBistMclk3Cbcr          = 0x406cu;
constexpr uint32_t kCamBistMclk4CmdRcgr       = 0x4070u;
constexpr uint32_t kCamBistMclk4Cbcr          = 0x4088u;
constexpr uint32_t kCamBistSleepCbcr          = 0x40f8u;

constexpr uint32_t kSmmuGr0Idr0               = 0x0020u;
constexpr uint32_t kSmmuGr0Idr1               = 0x0024u;
constexpr uint32_t kSmmuGr0Idr2               = 0x0028u;
constexpr uint32_t kSmmuGr0SmrBase            = 0x0800u;
constexpr uint32_t kSmmuGr0S2crBase           = 0x0c00u;
constexpr uint32_t kSmmuGr1CbarBase           = 0x1000u;
constexpr uint32_t kSmmuGr1Cba2rBase          = 0x1800u;
constexpr uint32_t kSmmuCbSctlr               = 0x000u;
constexpr uint32_t kSmmuCbTcr2                = 0x010u;
constexpr uint32_t kSmmuCbTtbr0               = 0x020u;
constexpr uint32_t kSmmuCbTtbr1               = 0x028u;
constexpr uint32_t kSmmuCbTcr                 = 0x030u;
constexpr uint32_t kSmmuCbMair0               = 0x038u;
constexpr uint32_t kSmmuCbMair1               = 0x03cu;
constexpr uint32_t kSmmuCbFsr                 = 0x058u;
constexpr uint32_t kSmmuCbTlbiasid            = 0x610u;
constexpr uint32_t kSmmuCbTlbsync             = 0x7f0u;
constexpr uint32_t kSmmuCbTlbstatus           = 0x7f4u;
constexpr uint32_t kSmmuMaxSmrg               = 132u;
constexpr uint32_t kSmmuMinSlot               = 20u;
constexpr uint32_t kSmmuMinCb                 = 9u;
constexpr uint32_t kSmmuPrefCbHi              = 78u;
constexpr uint32_t kSmmuPrefAsid              = 4u;
constexpr uint32_t kSmmuFaultMask             = 0xc00001feu;

constexpr uint32_t kGeniStatus                = 0x40u;
constexpr uint32_t kGeniSStatusIrq            = 0x640u;
constexpr uint32_t kGeniTxFifoStatus          = 0x800u;
constexpr uint32_t kGeniGsiEventEn            = 0xe18u;
constexpr uint32_t kGeniPrimaryActive         = 1u << 0;
constexpr uint32_t kGeniSecondaryActive       = 1u << 12;
constexpr uint32_t kGeniPrimaryRxIrq          = 1u << 7;
constexpr uint32_t kGeniSecondaryRxLast       = 1u << 27;
constexpr uint32_t kGeniFifoCountMask         = 0x1ffffffu;

constexpr uint32_t kTlmmPullNone              = 0u;
constexpr uint32_t kTlmmPullDown              = 1u;
constexpr uint32_t kTlmmPullUp                = 3u;
constexpr uint32_t kTlmmFuncShift             = 2u;
constexpr uint32_t kTlmmDriveShift            = 6u;
constexpr uint32_t kTlmmOe                    = 1u << 9;
constexpr uint32_t kTlmmEgpioPresent          = 1u << 11;
constexpr uint32_t kTlmmEgpioEnable           = 1u << 12;
constexpr uint32_t kTlmmI2cPull               = 1u << 13;
constexpr uint32_t kTlmmOwnedMask             = 0x3fffu;
constexpr uint32_t kTlmmIoOut                 = 1u << 1;

enum P3Win {
    P3WinGcc = 0,
    P3WinI2c10,
    P3WinGpioPmicRst,
    P3WinCamBist,
    P3WinCamCc,
    P3WinCci0,
    P3WinCci1,
    P3WinGpioRearRst,
    P3WinGpioFrontRst,
    P3WinGpioMclk3,
    P3WinGpioMclk4,
    P3WinGpioCci0Sda,
    P3WinGpioCci0Scl,
    P3WinGpioCci1Sda,
    P3WinGpioCci1Scl,
    P3WinCsiphy3,
    P3WinCsiphy4,
    P3WinCsid0,
    P3WinVfe0,
    P3WinAppsSmmu,
    P3WinCount,
};

constexpr uint32_t kSavedGeniRegs[11] = {
    GENI_DMA_MODE, GENI_TX_PACK0, GENI_TX_PACK1,
    GENI_RX_PACK0, GENI_RX_PACK1, GENI_BYTE_GRAN, GENI_TX_WATERMARK,
    GENI_M_IRQ_EN, GENI_SE_IRQ_EN, GENI_TX_LEN, GENI_RX_LEN,
};

constexpr uint32_t kWrap2Branches[5] = {
    0x232a0u, 0x2329cu, 0x23298u, 0x232b4u, 0x1e27cu,
};

/* Minimal __DATA_rw footprint: 16 B (+ 4 B weak merged symbol). */
static volatile uint32_t gCamP3Registered;
static EldenCameraService *gCamService;

static uint64_t hostTimeNsNow(void)
{
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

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

static int gccVoteLock(bool acquire)
{
    if (!acquire) {
        uint32_t expected = kGccCam3OwnerTag;
        return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
    }
    for (unsigned i = 0u; i < 500u; ++i) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kGccCam3OwnerTag, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 0;
        }
        IODelay(10);
    }
    return -16;
}

} // namespace

struct EldenCamWinCtx {
    EldenCamHwState *hw;
    P3Win win;
};

struct EldenCamHwState {
    EldenCameraService *service;
    IOLock *lock;        /* Serializes control operations & ring state */
    IOLock *i2c10Lock;   /* Serializes shared I2C10 GENI leases */

    IOMemoryMap *maps[P3WinCount];
    uintptr_t bases[P3WinCount];
    uint32_t sizes[P3WinCount];
    bool windowsMapped;
    bool hwPowered;
    bool smmuReady;
    bool smmuReused;
    IOBufferMemoryDescriptor *smmuPtDesc;

    EldenWl2868c pmic;
    EldenCamCci cci0;
    EldenCamCci cci1;
    EldenCamWinCtx cci0Ctx;
    EldenCamWinCtx cci1Ctx;
    EldenCamWinCtx phy3Ctx;
    EldenCamWinCtx phy4Ctx;
    EldenCamSensor rearSensor;
    EldenCamSensor frontSensor;
    EldenGt9764 rearVcm;
    EldenCamCsiphy csiphy;
    EldenCamIfeRdi ife;

    enum EldenCciClkProfile clkProfile;
    uint32_t timerClkHz;
    bool pll0Ready;
    bool pll3Ready;

    GeniI2c geni;
    uint32_t savedGeni[11];
    uint32_t savedRcg;
    uint32_t addedVotes;
    bool rootChanged;
    bool votesChanged;
    bool engineChanged;

    /* Per-sensor open ownership (supports opening both descriptors while serializing VFE0 stream). */
    EldenCameraUserClient *openOwner[ELDEN_CAM_MAX_SENSORS];
    uint16_t verifiedChipId[ELDEN_CAM_MAX_SENSORS];
    EldenCamFrameReadyFn notifyFn[ELDEN_CAM_MAX_SENSORS];

    /* Active streaming session state (serialized on proven CSID0 + VFE0 RDI0). */
    bool streaming;
    bool stopRequested;
    bool workerRunning;
    uint32_t activeSensorId;
    uint32_t activeModeId;
    EldenCameraUserClient *streamOwner;
    const EldenCamModeDesc *activeMode;
    uint32_t curVts;
    uint32_t curExposure;
    uint32_t curGain;
    uint32_t curLensPos;
    bool sensorPowered;
    bool vcmPowered;
    bool phyEnabled;
    bool ifeStarted;

    /* 4-slot shared DMA ring memory descriptors (mapped read-only to owning client). */
    IOBufferMemoryDescriptor *hdrDesc;
    EldenCamSharedRingHeader *hdrVirt;
    IOBufferMemoryDescriptor *slotDesc[ELDEN_CAM_RING_SLOTS];
    uint8_t *slotVirt[ELDEN_CAM_RING_SLOTS];
    uint64_t slotIova[ELDEN_CAM_RING_SLOTS];
    uint32_t slotBytes[ELDEN_CAM_RING_SLOTS];
    bool ringAllocated;
    EldenCamRing ring;
};

namespace {

static uint32_t mmioRd(const EldenCamHwState *hw, P3Win w, uint32_t off)
{
    const unsigned idx = static_cast<unsigned>(w);
    if (idx >= P3WinCount || (off & 3u) || off + 4u > hw->sizes[idx] || !hw->bases[idx]) {
        return UINT32_MAX;
    }
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(hw->bases[idx] + off) : "memory");
    return v;
}

static void mmioWr(const EldenCamHwState *hw, P3Win w, uint32_t off, uint32_t val)
{
    const unsigned idx = static_cast<unsigned>(w);
    if (idx >= P3WinCount || (off & 3u) || off + 4u > hw->sizes[idx] || !hw->bases[idx]) return;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(hw->bases[idx] + off) : "memory");
}

static uint64_t mmioRd64(const EldenCamHwState *hw, P3Win w, uint32_t off)
{
    const unsigned idx = static_cast<unsigned>(w);
    if (idx >= P3WinCount || (off & 7u) || off + 8u > hw->sizes[idx] || !hw->bases[idx]) {
        return UINT64_MAX;
    }
    uint64_t v = 0;
    __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(hw->bases[idx] + off) : "memory");
    return v;
}

static void mmioWr64(const EldenCamHwState *hw, P3Win w, uint32_t off, uint64_t val)
{
    const unsigned idx = static_cast<unsigned>(w);
    if (idx >= P3WinCount || (off & 7u) || off + 8u > hw->sizes[idx] || !hw->bases[idx]) return;
    __asm__ volatile("str %0, [%1]\n\tdsb sy" :: "r"(val), "r"(hw->bases[idx] + off) : "memory");
}

static void unmapWindows(EldenCamHwState *hw)
{
    for (unsigned i = 0u; i < P3WinCount; ++i) {
        OSSafeReleaseNULL(hw->maps[i]);
        hw->bases[i] = 0u;
        hw->sizes[i] = 0u;
    }
    hw->windowsMapped = false;
}

static bool mapWindows(EldenCamHwState *hw)
{
    if (hw->windowsMapped) return true;
    static const struct { uint64_t pa; uint32_t bytes; } kWinDesc[P3WinCount] = {
        [P3WinGcc]          = { kGccBasePa, kGccMapBytes },
        [P3WinI2c10]        = { ELDEN_BL_SE_BASE, ELDEN_BL_SE_BYTES },
        [P3WinGpioPmicRst]  = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_WL2868C_RESET_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P3WinCamBist]      = { kCamBistMclkBasePa, kCamBistMclkBytes },
        [P3WinCamCc]        = { kCamCcBasePa, kCamCcBytes },
        [P3WinCci0]         = { ELDEN_CCI0_PA, ELDEN_CCI_MMIO_BYTES },
        [P3WinCci1]         = { ELDEN_CCI1_PA, ELDEN_CCI_MMIO_BYTES },
        [P3WinGpioRearRst]  = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_S5KJNS_RESET_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P3WinGpioFrontRst] = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_GC08A8_RESET_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P3WinGpioMclk3]    = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_S5KJNS_MCLK_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P3WinGpioMclk4]    = { ELDEN_BL_TLMM_BASE + (uint64_t)ELDEN_GC08A8_MCLK_GPIO * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P3WinGpioCci0Sda]  = { ELDEN_BL_TLMM_BASE + 113ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P3WinGpioCci0Scl]  = { ELDEN_BL_TLMM_BASE + 114ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P3WinGpioCci1Sda]  = { ELDEN_BL_TLMM_BASE + 117ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P3WinGpioCci1Scl]  = { ELDEN_BL_TLMM_BASE + 118ULL * ELDEN_BL_GPIO_STRIDE, ELDEN_BL_GPIO_STRIDE },
        [P3WinCsiphy3]      = { ELDEN_CSIPHY3_PA, ELDEN_CSIPHY_MMIO_BYTES },
        [P3WinCsiphy4]      = { ELDEN_CSIPHY4_PA, ELDEN_CSIPHY_MMIO_BYTES },
        [P3WinCsid0]        = { ELDEN_CSID0_PA, ELDEN_CSID_FULL_MMIO_BYTES },
        [P3WinVfe0]         = { ELDEN_VFE0_PA, ELDEN_VFE_FULL_MMIO_BYTES },
        [P3WinAppsSmmu]     = { kAppsSmmuBasePa, kAppsSmmuBytes },
    };

    for (unsigned i = 0u; i < P3WinCount; ++i) {
        IODeviceMemory *mem = IODeviceMemory::withRange(kWinDesc[i].pa, kWinDesc[i].bytes);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        const uintptr_t va = map ? map->getVirtualAddress() : 0u;
        if (!va || (va & 3u) || map->getPhysicalAddress() != kWinDesc[i].pa ||
            map->getLength() < kWinDesc[i].bytes) {
            OSSafeReleaseNULL(map);
            unmapWindows(hw);
            return false;
        }
        hw->maps[i] = map;
        hw->bases[i] = va;
        hw->sizes[i] = kWinDesc[i].bytes;
    }
    hw->windowsMapped = true;
    return true;
}

static int applyTlmmPin(const EldenCamHwState *hw, P3Win w, uint8_t func, uint8_t driveMa,
                        uint8_t pull, bool output, bool outHigh)
{
    const uint32_t before = mmioRd(hw, w, 0u);
    if (before == UINT32_MAX) return -5;
    const uint32_t drive = (driveMa >= 2u && driveMa <= 16u) ? ((uint32_t)driveMa / 2u - 1u) : 0u;
    uint32_t ctl = (before & ~kTlmmOwnedMask) |
                   (pull & 3u) |
                   (((uint32_t)func & 15u) << kTlmmFuncShift) |
                   (drive << kTlmmDriveShift);
    if (output) ctl |= kTlmmOe;
    if (before & kTlmmEgpioPresent) ctl |= kTlmmEgpioPresent | kTlmmEgpioEnable;
    if (output) mmioWr(hw, w, 4u, outHigh ? kTlmmIoOut : 0u);
    mmioWr(hw, w, 0u, ctl);
    const uint32_t after = mmioRd(hw, w, 0u);
    const uint32_t check = kTlmmOwnedMask & ~(kTlmmEgpioPresent | kTlmmI2cPull);
    return ((after & check) == (ctl & check)) ? 0 : -5;
}

/* ==================== Safe Shared I2C10 Lease Layer ==================== */

static uint32_t geniSeRead(void *ctx, uint32_t reg)
{
    return mmioRd(static_cast<const EldenCamHwState *>(ctx), P3WinI2c10, reg);
}

static void geniSeWrite(void *ctx, uint32_t reg, uint32_t val)
{
    mmioWr(static_cast<const EldenCamHwState *>(ctx), P3WinI2c10, reg, (reg == GENI_SE_IRQ_EN) ? 0u : val);
}

static bool i2c10HwIdle(const EldenCamHwState *hw, bool checkIrq)
{
    const uint32_t status = mmioRd(hw, P3WinI2c10, kGeniStatus);
    const uint32_t gsi    = mmioRd(hw, P3WinI2c10, kGeniGsiEventEn);
    const uint32_t dma    = mmioRd(hw, P3WinI2c10, GENI_DMA_MODE);
    const uint32_t tx     = mmioRd(hw, P3WinI2c10, kGeniTxFifoStatus);
    const uint32_t rx     = mmioRd(hw, P3WinI2c10, GENI_RX_FIFO_STATUS);
    if (status == UINT32_MAX || gsi == UINT32_MAX || dma == UINT32_MAX ||
        tx == UINT32_MAX || rx == UINT32_MAX) return false;
    if ((status & (kGeniPrimaryActive | kGeniSecondaryActive)) || gsi || dma ||
        (tx & kGeniFifoCountMask) || (rx & kGeniFifoCountMask)) return false;
    if (checkIrq) {
        const uint32_t mIrq = mmioRd(hw, P3WinI2c10, GENI_M_IRQ_STATUS);
        const uint32_t sIrq = mmioRd(hw, P3WinI2c10, kGeniSStatusIrq);
        if (mIrq == UINT32_MAX || sIrq == UINT32_MAX) return false;
        if (mIrq & ~(GENI_M_TX_WATERMARK | kGeniPrimaryRxIrq)) return false;
        if (sIrq & ~kGeniSecondaryRxLast) return false;
    }
    return true;
}

static void i2c10ReleaseLease(EldenCamHwState *hw)
{
    if (hw->engineChanged) {
        for (unsigned n = 0u; n < 500u && !i2c10HwIdle(hw, false); ++n) IODelay(2);
        mmioWr(hw, P3WinI2c10, GENI_SE_IRQ_EN, 0u);
        for (unsigned i = 0u; i < 11u; ++i) {
            if (kSavedGeniRegs[i] != GENI_SE_IRQ_EN) {
                mmioWr(hw, P3WinI2c10, kSavedGeniRegs[i], hw->savedGeni[i]);
            }
        }
        const uint32_t mIrq = mmioRd(hw, P3WinI2c10, GENI_M_IRQ_STATUS);
        if (mIrq != UINT32_MAX && (mIrq & kGeniPrimaryRxIrq)) {
            mmioWr(hw, P3WinI2c10, GENI_M_IRQ_CLEAR, kGeniPrimaryRxIrq | GENI_M_RX_WATERMARK | GENI_M_RX_LAST);
        }
        mmioWr(hw, P3WinI2c10, GENI_SE_IRQ_EN, hw->savedGeni[8]);
        hw->engineChanged = false;
    }
    if (hw->votesChanged) {
        if (gccVoteLock(true) == 0) {
            const uint32_t live = mmioRd(hw, P3WinGcc, ELDEN_BL_GCC_VOTE);
            if (live != UINT32_MAX) {
                uint32_t drop = hw->addedVotes;
                if (live & ELDEN_BL_GCC_SIBLINGS) drop &= ~ELDEN_BL_GCC_COMMON;
                const uint32_t next = live & ~drop;
                if (next != live) mmioWr(hw, P3WinGcc, ELDEN_BL_GCC_VOTE, next);
            }
            (void)gccVoteLock(false);
        }
        hw->addedVotes = 0u;
        hw->votesChanged = false;
    }
    if (hw->rootChanged) {
        const uint32_t live = mmioRd(hw, P3WinGcc, ELDEN_BL_GCC_RCG);
        if (live != UINT32_MAX) {
            mmioWr(hw, P3WinGcc, ELDEN_BL_GCC_RCG, (live & ~2u) | (hw->savedRcg & 2u));
        }
        hw->rootChanged = false;
    }
}

static int i2c10AcquireLease(EldenCamHwState *hw, uint8_t addr7)
{
    hw->rootChanged = false;
    hw->votesChanged = false;
    hw->engineChanged = false;
    hw->addedVotes = 0u;

    hw->savedRcg = mmioRd(hw, P3WinGcc, ELDEN_BL_GCC_RCG);
    if (hw->savedRcg == UINT32_MAX || (hw->savedRcg & 1u)) return -16;
    if (!(hw->savedRcg & 2u)) {
        mmioWr(hw, P3WinGcc, ELDEN_BL_GCC_RCG, hw->savedRcg | 2u);
        hw->rootChanged = true;
    }
    bool rootUp = false;
    for (unsigned n = 0u; n < 1000u; ++n) {
        const uint32_t r = mmioRd(hw, P3WinGcc, ELDEN_BL_GCC_RCG);
        if (r != UINT32_MAX && ((r & (2u | (1u << 31))) == 2u)) { rootUp = true; break; }
        IODelay(1);
    }
    if (!rootUp) { i2c10ReleaseLease(hw); return -110; }

    if (gccVoteLock(true) != 0) { i2c10ReleaseLease(hw); return -16; }
    const uint32_t live = mmioRd(hw, P3WinGcc, ELDEN_BL_GCC_VOTE);
    if (live == UINT32_MAX) { (void)gccVoteLock(false); i2c10ReleaseLease(hw); return -5; }
    const uint32_t want = ELDEN_BL_GCC_COMMON | ELDEN_BL_GCC_SE_VOTE;
    hw->addedVotes = want & ~live;
    const uint32_t next = live | want;
    if (next != live) mmioWr(hw, P3WinGcc, ELDEN_BL_GCC_VOTE, next);
    const bool ok = (mmioRd(hw, P3WinGcc, ELDEN_BL_GCC_VOTE) == next);
    const int uerr = gccVoteLock(false);
    if (!ok || uerr != 0) { i2c10ReleaseLease(hw); return -5; }
    hw->votesChanged = (hw->addedVotes != 0u);

    for (unsigned i = 0u; i < 5u; ++i) {
        bool up = false;
        for (unsigned n = 0u; n < 1000u; ++n) {
            const uint32_t v = mmioRd(hw, P3WinGcc, kWrap2Branches[i]);
            if (v != UINT32_MAX && (!(v & (1u << 31)) || (v & 2u))) { up = true; break; }
            IODelay(1);
        }
        if (!up) { i2c10ReleaseLease(hw); return -19; }
    }

    bool idle = false;
    for (unsigned retry = 0u; retry < 10u; ++retry) {
        if (i2c10HwIdle(hw, true)) { idle = true; break; }
        IOSleep(5);
    }
    if (!idle) { i2c10ReleaseLease(hw); return -16; }

    const uint32_t fw     = mmioRd(hw, P3WinI2c10, GENI_FW_REVISION);
    const uint32_t ifDis  = mmioRd(hw, P3WinI2c10, GENI_IF_DISABLE);
    const uint32_t clkCfg = mmioRd(hw, P3WinI2c10, GENI_CLK_CFG);
    const uint32_t scl    = mmioRd(hw, P3WinI2c10, GENI_SCL_COUNTERS);
    if (((fw >> 8) & 0xffu) != GENI_PROTO_I2C || (ifDis & 1u) ||
        !(clkCfg & 1u) || clkCfg == UINT32_MAX || !scl || scl == UINT32_MAX) {
        i2c10ReleaseLease(hw);
        return -19;
    }

    for (unsigned i = 0u; i < 11u; ++i) hw->savedGeni[i] = mmioRd(hw, P3WinI2c10, kSavedGeniRegs[i]);
    hw->engineChanged = true;
    mmioWr(hw, P3WinI2c10, GENI_SE_IRQ_EN, 0u);
    const GeniIo gio = { geniSeRead, geniSeWrite, hw };
    uint32_t cfg = 0u;
    if (geni_i2c_prepare(&hw->geni, &gio, addr7, &cfg) != 0) {
        i2c10ReleaseLease(hw);
        return -19;
    }
    return 0;
}

static int i2c10XferLocked(EldenCamHwState *hw, uint8_t addr7, uint8_t reg, uint8_t *val, bool writing)
{
    int rc = i2c10AcquireLease(hw, addr7);
    if (rc != 0) return rc;
    const int startRc = writing ? geni_i2c_start_write(&hw->geni, reg, *val)
                                : geni_i2c_start_read(&hw->geni, reg);
    if (startRc != 0) { i2c10ReleaseLease(hw); return -16; }

    int pollRc = GeniPending;
    for (unsigned stage = 0u; stage < 3u; ++stage) {
        for (unsigned n = 0u; n < 1000u; ++n) {
            pollRc = geni_i2c_poll(&hw->geni);
            if (pollRc != GeniPending) break;
            IODelay(10);
        }
        if (pollRc != GeniPending) break;
        pollRc = geni_i2c_timeout(&hw->geni);
        if (pollRc != GeniPending) break;
    }
    const uint8_t rxByte = hw->geni.data;
    const uint8_t geniErr = hw->geni.error;
    i2c10ReleaseLease(hw);
    if (pollRc != GeniDone) return (pollRc == GeniPending || geniErr == GeniErrTimeout) ? -110 : -5;
    if (!writing) *val = rxByte;
    return 0;
}

static int pmicI2cRead8(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    auto *hw = static_cast<EldenCamHwState *>(ctx);
    IOLockLock(hw->i2c10Lock);
    const int rc = i2c10XferLocked(hw, addr, reg, val, false);
    IOLockUnlock(hw->i2c10Lock);
    return rc;
}

static int pmicI2cWrite8(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    auto *hw = static_cast<EldenCamHwState *>(ctx);
    IOLockLock(hw->i2c10Lock);
    const int rc = i2c10XferLocked(hw, addr, reg, &val, true);
    IOLockUnlock(hw->i2c10Lock);
    return rc;
}

static int pmicSetReset(void *ctx, bool assertReset)
{
    auto *hw = static_cast<EldenCamHwState *>(ctx);
    return applyTlmmPin(hw, P3WinGpioPmicRst, 0u, 2u, kTlmmPullNone, true, !assertReset);
}

/* ==================== RPMh + CAM_CC + SMMU Bring-up ==================== */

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
    if (rc != 0) { IOFreeData(db, sizeof(*db)); return rc; }

    Sm8750RpmhArc mxc = {}, mmcx = {};
    unsigned mxcCnt = 0u, mmcxCnt = 0u;
    if (Sm8750CmdDbArc(db, "mxc.lvl", &mxc.addr, mxc.vlvl, &mxcCnt) != 0 ||
        Sm8750CmdDbArc(db, "mmcx.lvl", &mmcx.addr, mmcx.vlvl, &mmcxCnt) != 0) {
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

    struct { const char *name; uint32_t mv; uint32_t addr; } vrms[3] = {
        { "ldof1",  880u, 0u },
        { "ldog3", 1200u, 0u },
        { "ldoi3",  880u, 0u },
    };
    for (unsigned i = 0u; i < 3u; ++i) {
        if (Sm8750CmdDbVrm(db, vrms[i].name, &vrms[i].addr) != 0) vrms[i].addr = 0u;
    }
    IOFreeData(db, sizeof(*db));

    IODeviceMemory *rscMem = IODeviceMemory::withRange(kRscPa, kRscSz);
    IOMemoryMap *rscMap = rscMem ? rscMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(rscMem);
    if (!rscMap || !rscMap->getVirtualAddress()) { OSSafeReleaseNULL(rscMap); return -12; }

    uintptr_t rscVa = rscMap->getVirtualAddress();
    Sm8750RpmhIo rscIo = { &rscVa, rpmhMapRd, rpmhMapWr, delayUs };
    Sm8750RpmhResult res = {};
    const Sm8750RpmhCmd railCmds[2] = { { mxc.addr, mxcHlvl }, { mmcx.addr, mmcxHlvl } };
    rc = Sm8750RpmhWriteActive(&rscIo, railCmds, 2u, 0x3u, &res);
    if (rc == 0) {
        if (hasMm1) {
            uint64_t vote = (((15000000ULL * mm1Width) / 32ULL) * 1000ULL) / mm1Unit;
            if (vote < 1ULL) vote = 1ULL;
            if (vote > 0x3fffULL) vote = 0x3fffULL;
            const Sm8750RpmhCmd bcm[1] = { { mm1Addr, Sm8750BcmCommand(1, 1, (uint32_t)vote, (uint32_t)vote) } };
            (void)Sm8750RpmhWriteActive(&rscIo, bcm, 1u, 0x1u, &res);
        }
        if (hasMm0) {
            uint64_t vote = (((15000000ULL * mm0Width) / 32ULL) * 1000ULL) / mm0Unit;
            if (vote < 1ULL) vote = 1ULL;
            if (vote > 0x3fffULL) vote = 0x3fffULL;
            const Sm8750RpmhCmd bcm[1] = { { mm0Addr, Sm8750BcmCommand(1, 1, (uint32_t)vote, (uint32_t)vote) } };
            (void)Sm8750RpmhWriteActive(&rscIo, bcm, 1u, 0x1u, &res);
        }
        for (unsigned i = 0u; i < 3u; ++i) {
            if (!vrms[i].addr) continue;
            const Sm8750RpmhCmd vc[3] = {
                { vrms[i].addr + 0x0u, vrms[i].mv },
                { vrms[i].addr + 0x8u, 7u },
                { vrms[i].addr + 0x4u, 1u },
            };
            (void)Sm8750RpmhWriteActive(&rscIo, vc, 3u, 0x7u, &res);
        }
    }
    OSSafeReleaseNULL(rscMap);
    if (rc == 0) IODelay(500);
    return rc;
}

static int enableCbcr(const EldenCamHwState *hw, P3Win w, uint32_t off)
{
    const uint32_t cur = mmioRd(hw, w, off);
    if (cur == UINT32_MAX) return -5;
    if (!(cur & 1u)) mmioWr(hw, w, off, cur | 1u);
    if (cur & (1u << 1)) { IODelay(200); return 0; }
    for (unsigned n = 0u; n < 1000u; ++n) {
        const uint32_t v = mmioRd(hw, w, off);
        if (v != UINT32_MAX && !(v & (1u << 31))) return 0;
        IODelay(5);
    }
    return -110;
}

static void disableCbcr(const EldenCamHwState *hw, P3Win w, uint32_t off)
{
    const uint32_t cur = mmioRd(hw, w, off);
    if (cur != UINT32_MAX && (cur & 1u)) mmioWr(hw, w, off, cur & ~1u);
}

static int enableGdsc(const EldenCamHwState *hw, uint32_t gdscrOff)
{
    constexpr uint32_t kGdscSwColl   = 1u << 0;
    constexpr uint32_t kGdscHwCtrl   = 1u << 1;
    constexpr uint32_t kGdscSwOver   = 1u << 2;
    constexpr uint32_t kGdscRetainFf = 1u << 11;
    constexpr uint32_t kGdscWaitMask = 0x00fff000u;
    constexpr uint32_t kGdscWaitVal  = 0x0022f000u;
    constexpr uint32_t kCfgGdscPwrUp = 1u << 16;

    const uint32_t cur = mmioRd(hw, P3WinCamCc, gdscrOff);
    if (cur == UINT32_MAX) return -5;
    const uint32_t prep = (cur & ~(kGdscWaitMask | kGdscHwCtrl | kGdscSwOver)) | kGdscWaitVal;
    if (prep != cur) mmioWr(hw, P3WinCamCc, gdscrOff, prep);
    if (prep & kGdscSwColl) mmioWr(hw, P3WinCamCc, gdscrOff, prep & ~kGdscSwColl);

    for (unsigned n = 0u; n < 2000u; ++n) {
        const uint32_t cfg = mmioRd(hw, P3WinCamCc, gdscrOff + 4u);
        if (cfg != UINT32_MAX && (cfg & kCfgGdscPwrUp)) {
            IODelay(1);
            const uint32_t g = mmioRd(hw, P3WinCamCc, gdscrOff);
            if (g != UINT32_MAX && !(g & kGdscRetainFf)) mmioWr(hw, P3WinCamCc, gdscrOff, g | kGdscRetainFf);
            return 0;
        }
        IODelay(5);
    }
    return -110;
}

static void disableGdsc(const EldenCamHwState *hw, uint32_t gdscrOff)
{
    const uint32_t cur = mmioRd(hw, P3WinCamCc, gdscrOff);
    if (cur != UINT32_MAX && !(cur & 1u)) mmioWr(hw, P3WinCamCc, gdscrOff, cur | 1u);
}

static int enableCamCcPll(const EldenCamHwState *hw, uint32_t pllBase,
                          uint32_t lVal, uint32_t alphaVal, uint32_t userCtlVal)
{
    const uint32_t mode = mmioRd(hw, P3WinCamCc, pllBase + kPllOffMode);
    const uint32_t opmode = mmioRd(hw, P3WinCamCc, pllBase + kPllOffOpmode);
    if (mode == UINT32_MAX || opmode == UINT32_MAX) return -5;
    if ((opmode & kPllOpmodeRun) && (mode & kPllOutCtrl) && (mode & kPllLockDet)) return 0;

    mmioWr(hw, P3WinCamCc, pllBase + kPllOffOpmode, 0u);
    mmioWr(hw, P3WinCamCc, pllBase + kPllOffMode, mode & ~kPllOutCtrl);
    mmioWr(hw, P3WinCamCc, pllBase + kPllOffLVal, (kPllCalLVal << 16) | (lVal & 0xffffu));
    mmioWr(hw, P3WinCamCc, pllBase + kPllOffAlphaVal, alphaVal);
    mmioWr(hw, P3WinCamCc, pllBase + kPllOffConfigCtl, 0x19660387u);
    mmioWr(hw, P3WinCamCc, pllBase + kPllOffConfigCtlU, 0x098060a0u);
    mmioWr(hw, P3WinCamCc, pllBase + kPllOffConfigCtlU1, 0xb416cb20u);
    mmioWr(hw, P3WinCamCc, pllBase + kPllOffUserCtl, userCtlVal);
    mmioWr(hw, P3WinCamCc, pllBase + kPllOffUserCtlU, 0x00000002u);

    const uint32_t m1 = mmioRd(hw, P3WinCamCc, pllBase + kPllOffMode);
    mmioWr(hw, P3WinCamCc, pllBase + kPllOffMode, (m1 & ~kPllOutCtrl) | kPllResetN);
    mmioWr(hw, P3WinCamCc, pllBase + kPllOffOpmode, kPllOpmodeRun);

    for (unsigned us = 0u; us < 2000u; ++us) {
        const uint32_t ml = mmioRd(hw, P3WinCamCc, pllBase + kPllOffMode);
        if (ml != UINT32_MAX && (ml & kPllLockDet)) {
            mmioWr(hw, P3WinCamCc, pllBase + kPllOffUserCtl, userCtlVal | 0x7u);
            mmioWr(hw, P3WinCamCc, pllBase + kPllOffMode, ml | kPllOutCtrl);
            return 0;
        }
        IODelay(1);
    }
    return -110;
}

static int configRcg2(const EldenCamHwState *hw, P3Win w, uint32_t cmdOff,
                      uint32_t srcSel, uint32_t hidDiv)
{
    constexpr uint32_t kRcgUpdate  = 1u << 0;
    constexpr uint32_t kRcgForceEn = 1u << 1;
    constexpr uint32_t kRcgRootOff = 1u << 31;

    uint32_t cmd = mmioRd(hw, w, cmdOff);
    const uint32_t cfg = mmioRd(hw, w, cmdOff + 4u);
    if (cmd == UINT32_MAX || cfg == UINT32_MAX) return -5;

    const bool hadForce = (cmd & kRcgForceEn) != 0u;
    if (!hadForce) {
        mmioWr(hw, w, cmdOff, cmd | kRcgForceEn);
        for (unsigned n = 0u; n < 500u; ++n) {
            const uint32_t v = mmioRd(hw, w, cmdOff);
            if (v != UINT32_MAX && ((v & (kRcgRootOff | kRcgForceEn)) == kRcgForceEn)) break;
            IODelay(1);
        }
    }

    mmioWr(hw, w, cmdOff + 4u, (cfg & ~0x371fu) | ((srcSel & 7u) << 8) | (hidDiv & 0x1fu));
    cmd = mmioRd(hw, w, cmdOff);
    mmioWr(hw, w, cmdOff, cmd | kRcgUpdate);

    bool updated = false;
    for (unsigned n = 0u; n < 500u; ++n) {
        const uint32_t lc = mmioRd(hw, w, cmdOff);
        if (lc != UINT32_MAX && !(lc & kRcgUpdate)) { updated = true; break; }
        IODelay(5);
    }
    if (!hadForce) {
        const uint32_t cur = mmioRd(hw, w, cmdOff);
        if (cur != UINT32_MAX) mmioWr(hw, w, cmdOff, cur & ~kRcgForceEn);
    }
    return updated ? 0 : -110;
}

static int camssClocksBringUp(EldenCamHwState *hw)
{
    int rc = camssVoteRpmh();
    if (rc != 0) return rc;

    if (enableCbcr(hw, P3WinGcc, kGccCamBistMclkAhbCbcr) != 0 ||
        enableCbcr(hw, P3WinGcc, kGccCameraAhbCbcr) != 0 ||
        enableCbcr(hw, P3WinGcc, kGccCameraXoCbcr) != 0) return -19;

    (void)enableCbcr(hw, P3WinCamBist, kCamBistSleepCbcr);
    (void)enableCbcr(hw, P3WinCamCc, kCamCcDrvAhbCbcr);
    (void)enableCbcr(hw, P3WinCamCc, kCamCcDrvXoCbcr);
    (void)enableCbcr(hw, P3WinCamCc, kCamCcGdscClkCbcr);
    (void)enableCbcr(hw, P3WinCamCc, kCamCcSleepClkCbcr);

    hw->pll0Ready = (enableCamCcPll(hw, kCamCcPll0Base, 0x3eu, 0x8000u, 0x00008400u) == 0);
    hw->pll3Ready = (enableCamCcPll(hw, kCamCcPll3Base, 0x25u, 0x8777u, 0x00000400u) == 0);

    if (enableGdsc(hw, kCamCcTitanTopGdscr) != 0 || enableGdsc(hw, kCamCcTfe0Gdscr) != 0) return -110;

    const uint32_t hfCur = mmioRd(hw, P3WinGcc, kGccCameraHfAxiCbcr);
    if (hfCur != UINT32_MAX && !(hfCur & 1u)) mmioWr(hw, P3WinGcc, kGccCameraHfAxiCbcr, hfCur | 1u);
    const uint32_t sfCur = mmioRd(hw, P3WinGcc, kGccCameraSfAxiCbcr);
    if (sfCur != UINT32_MAX && !(sfCur & 1u)) mmioWr(hw, P3WinGcc, kGccCameraSfAxiCbcr, sfCur | 1u);
    IODelay(200);

    const bool p0 = hw->pll0Ready, p3 = hw->pll3Ready;
    const uint32_t slowSrc = p0 ? 2u : 0u, slowDiv = p0 ? 14u : 1u;
    const uint32_t cciSrc  = p0 ? 2u : 0u, cciDiv  = p0 ? 31u : 1u;
    const uint32_t mainSrc = p0 ? 1u : 0u, div400  = p0 ? 5u  : 1u;
    const uint32_t evenSrc = p0 ? 2u : 0u, div300  = p0 ? 3u  : 1u;
    const uint32_t tfe0Src = p3 ? 6u : 0u;

    hw->clkProfile = p0 ? EldenCciClk37p5MHz : EldenCciClk19p2MHz;
    hw->timerClkHz = p0 ? ELDEN_CSIPHY_DEFAULT_TIMER_CLK_HZ : 19200000u;

    (void)configRcg2(hw, P3WinCamCc, kCamCcXoCmdRcgr, 0u, 1u);
    if (configRcg2(hw, P3WinCamCc, kCamCcSlowAhbCmdRcgr, slowSrc, slowDiv) != 0 ||
        configRcg2(hw, P3WinCamCc, kCamCcFastAhbCmdRcgr, evenSrc, div300) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCamTopAhbCbcr) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCamTopFastAhbCbcr) != 0 ||
        configRcg2(hw, P3WinCamCc, kCamCcCci0CmdRcgr, cciSrc, cciDiv) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCci0Cbcr) != 0 ||
        configRcg2(hw, P3WinCamCc, kCamCcCci1CmdRcgr, cciSrc, cciDiv) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCci1Cbcr) != 0 ||
        configRcg2(hw, P3WinCamCc, kCamCcCamnocRtAxiCmdRcgr, evenSrc, div300) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCamnocRtAxiCbcr) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCamnocNrtAxiCbcr) != 0 ||
        configRcg2(hw, P3WinCamCc, kCamCcCphyRxCmdRcgr, mainSrc, div400) != 0 ||
        configRcg2(hw, P3WinCamCc, kCamCcCsidCmdRcgr, mainSrc, div400) != 0 ||
        configRcg2(hw, P3WinCamCc, kCamCcCsi3PhyTimerCmdRcgr, mainSrc, div400) != 0 ||
        configRcg2(hw, P3WinCamCc, kCamCcCsi4PhyTimerCmdRcgr, mainSrc, div400) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCsidCbcr) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCsidCsiphyRxCbcr) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCsiphy3Cbcr) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCsi3PhyTimerCbcr) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCsiphy4Cbcr) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCsi4PhyTimerCbcr) != 0 ||
        configRcg2(hw, P3WinCamCc, kCamCcTfe0CmdRcgr, tfe0Src, 1u) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcTfe0MainCbcr) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcTfe0MainFastAhbCbcr) != 0 ||
        enableCbcr(hw, P3WinCamCc, kCamCcCamnocRtTfe0MainCbcr) != 0) {
        return -110;
    }

    const uint32_t coreAhb = mmioRd(hw, P3WinCamCc, kCamCcCoreAhbCbcr);
    if (coreAhb != UINT32_MAX && !(coreAhb & 1u)) {
        mmioWr(hw, P3WinCamCc, kCamCcCoreAhbCbcr, coreAhb | 1u);
        IODelay(20);
    }
    (void)enableCbcr(hw, P3WinCamCc, kCamCcCamnocDcdXoCbcr);
    (void)enableCbcr(hw, P3WinCamCc, kCamCcCamnocXoCbcr);
    (void)enableCbcr(hw, P3WinCamCc, kCamCcQdssDebugXoCbcr);
    (void)configRcg2(hw, P3WinCamCc, kCamCcTfe1CmdRcgr, 0u, 1u);
    (void)configRcg2(hw, P3WinCamCc, kCamCcTfe2CmdRcgr, 0u, 1u);
    (void)enableCbcr(hw, P3WinCamCc, kCamCcCamnocRtTfe1MainCbcr);
    (void)enableCbcr(hw, P3WinCamCc, kCamCcCamnocRtTfe2MainCbcr);

    if (applyTlmmPin(hw, P3WinGpioCci0Sda, 1u, 2u, kTlmmPullUp, false, false) != 0 ||
        applyTlmmPin(hw, P3WinGpioCci0Scl, 1u, 2u, kTlmmPullUp, false, false) != 0 ||
        applyTlmmPin(hw, P3WinGpioCci1Sda, 1u, 2u, kTlmmPullUp, false, false) != 0 ||
        applyTlmmPin(hw, P3WinGpioCci1Scl, 1u, 2u, kTlmmPullUp, false, false) != 0) {
        return -5;
    }
    return 0;
}

static void camssClocksTearDown(EldenCamHwState *hw)
{
    disableCbcr(hw, P3WinCamBist, kCamBistMclk3Cbcr);
    disableCbcr(hw, P3WinCamBist, kCamBistMclk4Cbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCsiphy3Cbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCsi3PhyTimerCbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCsiphy4Cbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCsi4PhyTimerCbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCsidCsiphyRxCbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCsidCbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCamnocRtTfe0MainCbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcTfe0MainFastAhbCbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcTfe0MainCbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCamnocRtAxiCbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCamnocNrtAxiCbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCci0Cbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCci1Cbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCamTopFastAhbCbcr);
    disableCbcr(hw, P3WinCamCc, kCamCcCamTopAhbCbcr);
    disableGdsc(hw, kCamCcTfe0Gdscr);
    (void)applyTlmmPin(hw, P3WinGpioCci0Sda, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(hw, P3WinGpioCci0Scl, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(hw, P3WinGpioCci1Sda, 0u, 2u, kTlmmPullDown, false, false);
    (void)applyTlmmPin(hw, P3WinGpioCci1Scl, 0u, 2u, kTlmmPullDown, false, false);
}

static int smmuSyncTlbAsid(const EldenCamHwState *hw, uint32_t cbOff, uint32_t asid)
{
    __asm__ volatile("dsb sy" ::: "memory");
    mmioWr(hw, P3WinAppsSmmu, cbOff + kSmmuCbTlbiasid, asid);
    mmioWr(hw, P3WinAppsSmmu, cbOff + kSmmuCbTlbsync, 0xffffffffu);
    for (unsigned i = 0u; i < 4096u; ++i) {
        const uint32_t s = mmioRd(hw, P3WinAppsSmmu, cbOff + kSmmuCbTlbstatus);
        if (s == UINT32_MAX) return -5;
        if ((s & 1u) == 0u) return 0;
        IODelay(1);
    }
    return -110;
}

static int camssSmmuEnsure(EldenCamHwState *hw)
{
    if (hw->smmuReady) return 0;

    constexpr uint32_t kCbarS1BypassS2 = 0x0001f300u;
    constexpr uint32_t kCba2rVa64      = 0x00000001u;
    constexpr uint32_t kTcrIdentity36b = 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);
    constexpr uint32_t kMair0Wb        = 0x000000ffu;
    constexpr uint32_t kSctlrEnable    = 0x00001067u;
    constexpr uint32_t kSctlrReqMask   = 0x00000065u;

    const uint32_t idr0 = mmioRd(hw, P3WinAppsSmmu, kSmmuGr0Idr0);
    const uint32_t idr1 = mmioRd(hw, P3WinAppsSmmu, kSmmuGr0Idr1);
    const uint32_t idr2 = mmioRd(hw, P3WinAppsSmmu, kSmmuGr0Idr2);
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
        (uint64_t)(pages + numCb) * stride > kAppsSmmuBytes) {
        return -19;
    }
    const uint32_t cb0Off = pages * stride;

    uint32_t chosenSlot = UINT32_MAX;
    for (uint32_t slot = 0u; slot < numSmrg; ++slot) {
        const uint32_t smr = mmioRd(hw, P3WinAppsSmmu, kSmmuGr0SmrBase + 4u * slot);
        if (smr == UINT32_MAX) return -5;
        if (smr & 0x80000000u) {
            const uint32_t mask = (smr >> 16) & 0x7fffu;
            const uint32_t id   = smr & 0x7fffu;
            if (((id ^ ELDEN_CAMSS_SMMU_SID) & 0x7fffu & ~mask) == 0u) {
                /* Reuse existing resident SID 0x1c00 identity mapping (e.g. from Phase 2 probe). */
                const uint32_t s2cr = mmioRd(hw, P3WinAppsSmmu, kSmmuGr0S2crBase + 4u * slot);
                const uint32_t cb = s2cr & 0xffu;
                if (mask == 0u && cb < numCb) {
                    const uint32_t sctlr = mmioRd(hw, P3WinAppsSmmu, cb0Off + cb * stride + kSmmuCbSctlr);
                    if ((sctlr & 1u) != 0u) {
                        hw->smmuReady = true;
                        hw->smmuReused = true;
                        return 0;
                    }
                }
                return -16;
            }
        } else if (slot >= kSmmuMinSlot && chosenSlot == UINT32_MAX) {
            chosenSlot = slot;
        }
    }
    if (chosenSlot == UINT32_MAX) return -28;

    const uint32_t minCb = (numS2 > kSmmuMinCb) ? numS2 : kSmmuMinCb;
    const uint32_t maxCb = (numCb - 1u < kSmmuPrefCbHi) ? (numCb - 1u) : kSmmuPrefCbHi;
    uint32_t chosenCb = UINT32_MAX;
    for (uint32_t cb = maxCb; cb >= minCb; --cb) {
        const uint32_t cbar  = mmioRd(hw, P3WinAppsSmmu, kSmmuGr1CbarBase + 4u * cb);
        const uint32_t cba2r = mmioRd(hw, P3WinAppsSmmu, kSmmuGr1Cba2rBase + 4u * cb);
        const uint32_t off   = cb0Off + cb * stride;
        const uint32_t sctlr = mmioRd(hw, P3WinAppsSmmu, off + kSmmuCbSctlr);
        const uint32_t fsr   = mmioRd(hw, P3WinAppsSmmu, off + kSmmuCbFsr);
        if (cbar == 0u && cba2r == 0u && !(sctlr & 1u) && !(fsr & kSmmuFaultMask)) {
            chosenCb = cb;
            break;
        }
        if (cb == 0u) break;
    }
    if (chosenCb == UINT32_MAX) return -28;

    uint8_t usedAsid[256];
    memset(usedAsid, 0, sizeof(usedAsid));
    usedAsid[0] = 1u;
    for (uint32_t cb = 0u; cb < numCb; ++cb) {
        const uint32_t off = cb0Off + cb * stride;
        const uint32_t sctlr = mmioRd(hw, P3WinAppsSmmu, off + kSmmuCbSctlr);
        if (sctlr != UINT32_MAX && (sctlr & 1u)) {
            const uint32_t a = static_cast<uint32_t>((mmioRd64(hw, P3WinAppsSmmu, off + kSmmuCbTtbr0) >> 48) & 0xffffu);
            if (a < 256u) usedAsid[a] = 1u;
        }
    }
    uint32_t chosenAsid = !usedAsid[kSmmuPrefAsid] ? kSmmuPrefAsid : 0u;
    for (uint32_t a = 1u; chosenAsid == 0u && a < 256u; ++a) {
        if (!usedAsid[a]) chosenAsid = a;
    }
    if (chosenAsid == 0u) return -28;

    const IOOptionBits ptOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    IOBufferMemoryDescriptor *ptDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, ptOpts, 4096u, 0x0000000ffffff000ULL);
    if (!ptDesc || ptDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        OSSafeReleaseNULL(ptDesc);
        return -12;
    }
    IOByteCount segLen = 0;
    const addr64_t ptPa = ptDesc->getPhysicalSegment(0, &segLen, 0);
    auto *ptVa = static_cast<uint64_t *>(ptDesc->getBytesNoCopy());
    if (!ptPa || !ptVa || segLen < 4096u || (ptPa & 4095ULL) || ptPa >= (1ULL << 36)) {
        ptDesc->complete(kIODirectionInOut);
        OSSafeReleaseNULL(ptDesc);
        return -12;
    }

    memset(ptVa, 0, 4096u);
    for (uint64_t i = 2ULL; i < 64ULL; ++i) {
        ptVa[i] = (i << 30) | (3ULL << 53) | (1ULL << 11) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
    }
    cleanDcacheRange(ptVa, 4096u);

    const uint32_t cbOff = cb0Off + chosenCb * stride;
    const uint32_t pasize = (oasCode < iasCode) ? oasCode : iasCode;
    const uint32_t wantTcr2 = (7u << 15) | (1u << 4) | pasize;
    const uint64_t wantTtbr0 = (static_cast<uint64_t>(chosenAsid) << 48) | static_cast<uint64_t>(ptPa);
    const uint64_t wantTtbr1 = (static_cast<uint64_t>(chosenAsid) << 48);

    mmioWr(hw, P3WinAppsSmmu, cbOff + kSmmuCbSctlr, 0u);
    mmioWr(hw, P3WinAppsSmmu, kSmmuGr1Cba2rBase + 4u * chosenCb, kCba2rVa64);
    mmioWr(hw, P3WinAppsSmmu, kSmmuGr1CbarBase + 4u * chosenCb, kCbarS1BypassS2);
    mmioWr(hw, P3WinAppsSmmu, cbOff + kSmmuCbTcr2, wantTcr2);
    mmioWr(hw, P3WinAppsSmmu, cbOff + kSmmuCbTcr, kTcrIdentity36b);
    mmioWr64(hw, P3WinAppsSmmu, cbOff + kSmmuCbTtbr0, wantTtbr0);
    mmioWr64(hw, P3WinAppsSmmu, cbOff + kSmmuCbTtbr1, wantTtbr1);
    mmioWr(hw, P3WinAppsSmmu, cbOff + kSmmuCbMair0, kMair0Wb);
    mmioWr(hw, P3WinAppsSmmu, cbOff + kSmmuCbMair1, 0u);
    mmioWr(hw, P3WinAppsSmmu, cbOff + kSmmuCbFsr, 0xffffffffu);

    int rc = smmuSyncTlbAsid(hw, cbOff, chosenAsid);
    if (rc == 0) {
        mmioWr(hw, P3WinAppsSmmu, cbOff + kSmmuCbSctlr, kSctlrEnable);
        const uint32_t obs = mmioRd(hw, P3WinAppsSmmu, cbOff + kSmmuCbSctlr);
        if ((obs & kSctlrReqMask) != kSctlrReqMask) rc = -5;
    }
    if (rc == 0) {
        const uint32_t smrVal = 0x80000000u | ELDEN_CAMSS_SMMU_SID;
        mmioWr(hw, P3WinAppsSmmu, kSmmuGr0S2crBase + 4u * chosenSlot, chosenCb);
        mmioWr(hw, P3WinAppsSmmu, kSmmuGr0SmrBase + 4u * chosenSlot, smrVal);
        if (mmioRd(hw, P3WinAppsSmmu, kSmmuGr0SmrBase + 4u * chosenSlot) != smrVal) {
            mmioWr(hw, P3WinAppsSmmu, kSmmuGr0SmrBase + 4u * chosenSlot, 0u);
            mmioWr(hw, P3WinAppsSmmu, kSmmuGr0S2crBase + 4u * chosenSlot, 0u);
            rc = -5;
        }
    }
    if (rc != 0) {
        mmioWr(hw, P3WinAppsSmmu, cbOff + kSmmuCbSctlr, 0u);
        (void)smmuSyncTlbAsid(hw, cbOff, chosenAsid);
        ptDesc->complete(kIODirectionInOut);
        OSSafeReleaseNULL(ptDesc);
        return rc;
    }

    hw->smmuPtDesc = ptDesc;
    hw->smmuReady = true;
    hw->smmuReused = false;
    return 0;
}

/* ==================== Callback Bridges ==================== */

static uint32_t winMmioRd(void *ctx, uint32_t off)
{
    auto *c = static_cast<EldenCamWinCtx *>(ctx);
    return mmioRd(c->hw, c->win, off);
}

static void winMmioWr(void *ctx, uint32_t off, uint32_t val)
{
    auto *c = static_cast<EldenCamWinCtx *>(ctx);
    mmioWr(c->hw, c->win, off, val);
}

static uint32_t ifeCsidRd(void *ctx, uint32_t off)
{
    return mmioRd(static_cast<const EldenCamHwState *>(ctx), P3WinCsid0, off);
}

static void ifeCsidWr(void *ctx, uint32_t off, uint32_t val)
{
    mmioWr(static_cast<const EldenCamHwState *>(ctx), P3WinCsid0, off, val);
}

static uint32_t ifeVfeRd(void *ctx, uint32_t off)
{
    return mmioRd(static_cast<const EldenCamHwState *>(ctx), P3WinVfe0, off);
}

static void ifeVfeWr(void *ctx, uint32_t off, uint32_t val)
{
    mmioWr(static_cast<const EldenCamHwState *>(ctx), P3WinVfe0, off, val);
}

static int sensorSetReset(void *ctx, uint8_t gpio, bool assertReset)
{
    auto *hw = static_cast<EldenCamHwState *>(ctx);
    P3Win w = P3WinCount;
    if (gpio == ELDEN_S5KJNS_RESET_GPIO) w = P3WinGpioRearRst;
    else if (gpio == ELDEN_GC08A8_RESET_GPIO) w = P3WinGpioFrontRst;
    else return -22;
    return applyTlmmPin(hw, w, 0u, 2u, kTlmmPullNone, true, !assertReset);
}

static int sensorSetMclk(void *ctx, uint8_t mclkId, bool enable, uint32_t hz)
{
    auto *hw = static_cast<EldenCamHwState *>(ctx);
    uint32_t cmdOff = 0u, cbcrOff = 0u;
    P3Win pinWin = P3WinCount;
    if (mclkId == ELDEN_S5KJNS_MCLK_ID) {
        cmdOff = kCamBistMclk3CmdRcgr;
        cbcrOff = kCamBistMclk3Cbcr;
        pinWin = P3WinGpioMclk3;
    } else if (mclkId == ELDEN_GC08A8_MCLK_ID) {
        cmdOff = kCamBistMclk4CmdRcgr;
        cbcrOff = kCamBistMclk4Cbcr;
        pinWin = P3WinGpioMclk4;
    } else {
        return -22;
    }
    if (!enable) {
        disableCbcr(hw, P3WinCamBist, cbcrOff);
        return 0;
    }
    if (hz != 19200000u) return -22;
    int rc = applyTlmmPin(hw, pinWin, 1u, 2u, kTlmmPullNone, false, false);
    if (rc != 0) return rc;
    rc = configRcg2(hw, P3WinCamBist, cmdOff, 0u, 1u);
    if (rc != 0) return rc;
    return enableCbcr(hw, P3WinCamBist, cbcrOff);
}

static IOReturn errnoToIOReturn(int rc)
{
    if (rc == 0) return kIOReturnSuccess;
    if (rc == -11) return kIOReturnUnderrun;
    if (rc == -12) return kIOReturnNoMemory;
    if (rc == -16) return kIOReturnBusy;
    if (rc == -19) return kIOReturnNoDevice;
    if (rc == -22) return kIOReturnBadArgument;
    if (rc == -95) return kIOReturnUnsupported;
    if (rc == -110) return kIOReturnTimeout;
    return kIOReturnIOError;
}

static bool modeMatchesSensor(uint32_t sensorId, uint32_t modeId)
{
    if (sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) {
        return (modeId == ELDEN_CAM_MODE_S5KJNS_4080x3072 || modeId == ELDEN_CAM_MODE_S5KJNS_1920x1080);
    }
    if (sensorId == ELDEN_CAM_SENSOR_FRONT_GC08A8) {
        return (modeId == ELDEN_CAM_MODE_GC08A8_3264x2448 || modeId == ELDEN_CAM_MODE_GC08A8_1632x1224);
    }
    return false;
}

static void fillSensorCaps(uint32_t sensorId, uint16_t chipId, EldenCamSensorCaps *out)
{
    memset(out, 0, sizeof(*out));
    out->abi_magic   = ELDEN_CAM_ABI_MAGIC;
    out->abi_version = ELDEN_CAM_ABI_VERSION;
    out->sensor_id   = sensorId;
    out->chip_id     = chipId;
    out->default_fps = 30u;
    out->black_level_10b = 64u;

    if (sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) {
        out->has_vcm_af       = 1u;
        out->full_width       = ELDEN_S5KJNS_FULL_WIDTH;
        out->full_height      = ELDEN_S5KJNS_FULL_HEIGHT;
        out->preview_width    = ELDEN_S5KJNS_PREVIEW_WIDTH;
        out->preview_height   = ELDEN_S5KJNS_PREVIEW_HEIGHT;
        out->bayer_order      = ELDEN_CAM_BAYER_GRBG;
        out->rotation_deg     = 90u;
        out->exposure_min     = ELDEN_S5KJNS_EXPOSURE_MIN;
        out->exposure_max     = ELDEN_S5KJNS_FULL_VTS - ELDEN_S5KJNS_EXPOSURE_MARGIN;
        out->exposure_default = kS5kjnsInitExposure;
        out->gain_min         = ELDEN_S5KJNS_GAIN_MIN;
        out->gain_max         = ELDEN_S5KJNS_GAIN_MAX;
        out->gain_default     = kS5kjnsInitGain;
        out->gain_unit_1x     = 32u;
        out->focus_max        = ELDEN_GT9764_POS_MAX;
        out->focus_default    = ELDEN_GT9764_POS_INIT;
    } else {
        out->has_vcm_af       = 0u;
        out->full_width       = ELDEN_GC08A8_FULL_WIDTH;
        out->full_height      = ELDEN_GC08A8_FULL_HEIGHT;
        out->preview_width    = ELDEN_GC08A8_PREVIEW_WIDTH;
        out->preview_height   = ELDEN_GC08A8_PREVIEW_HEIGHT;
        out->bayer_order      = ELDEN_CAM_BAYER_RGGB;
        out->rotation_deg     = 270u;
        out->exposure_min     = ELDEN_GC08A8_EXPOSURE_MIN;
        out->exposure_max     = ELDEN_GC08A8_FULL_VTS - ELDEN_GC08A8_EXPOSURE_MARGIN;
        out->exposure_default = ELDEN_GC08A8_EXPOSURE_DEFAULT;
        out->gain_min         = ELDEN_GC08A8_GAIN_MIN;
        out->gain_max         = ELDEN_GC08A8_GAIN_MAX;
        out->gain_default     = ELDEN_GC08A8_GAIN_DEFAULT;
        out->gain_unit_1x     = 1024u;
        out->focus_max        = 0u;
        out->focus_default    = 0u;
    }
}

} // namespace

/* ==================== EldenCameraService Lifecycle ==================== */

bool EldenCameraService::init(OSDictionary *dictionary)
{
    if (!super::init(dictionary)) return false;
    mHw = static_cast<EldenCamHwState *>(IOMallocZeroData(sizeof(EldenCamHwState)));
    if (!mHw) return false;
    mHw->service = this;
    mHw->lock = IOLockAlloc();
    mHw->i2c10Lock = IOLockAlloc();
    if (!mHw->lock || !mHw->i2c10Lock) {
        if (mHw->i2c10Lock) IOLockFree(mHw->i2c10Lock);
        if (mHw->lock) IOLockFree(mHw->lock);
        IOFreeData(mHw, sizeof(*mHw));
        mHw = nullptr;
        return false;
    }
    return true;
}

bool EldenCameraService::start(IOService *provider)
{
    if (!super::start(provider)) return false;
    setProperty("IOUserClientClass", ELDEN_CAM_USERCLIENT_CLASS_NAME);
    setProperty("EldenCamAbiVersion", static_cast<unsigned long long>(ELDEN_CAM_ABI_VERSION), 32);
    setProperty("EldenCamRingSlots", static_cast<unsigned long long>(ELDEN_CAM_RING_SLOTS), 32);
    registerService();
    printf("ELDEN-CAM-P3: EldenCameraService started (UserClient=%s, slots=%u)\n",
           ELDEN_CAM_USERCLIENT_CLASS_NAME, ELDEN_CAM_RING_SLOTS);
    return true;
}

void EldenCameraService::stop(IOService *provider)
{
    if (mHw && mHw->lock) {
        IOLockLock(mHw->lock);
        stopActiveStreamLocked();
        releaseRingBuffersLocked();
        for (uint32_t i = 0u; i < ELDEN_CAM_MAX_SENSORS; ++i) {
            mHw->openOwner[i] = nullptr;
            mHw->notifyFn[i] = nullptr;
        }
        teardownHardwareIdleLocked();
        unmapWindows(mHw);
        IOLockUnlock(mHw->lock);
    }
    super::stop(provider);
}

void EldenCameraService::free()
{
    if (mHw) {
        if (mHw->lock) {
            IOLockLock(mHw->lock);
            stopActiveStreamLocked();
            releaseRingBuffersLocked();
            teardownHardwareIdleLocked();
            unmapWindows(mHw);
            IOLockUnlock(mHw->lock);
        }
        if (mHw->i2c10Lock) { IOLockFree(mHw->i2c10Lock); mHw->i2c10Lock = nullptr; }
        if (mHw->lock) { IOLockFree(mHw->lock); mHw->lock = nullptr; }
        IOFreeData(mHw, sizeof(*mHw));
        mHw = nullptr;
    }
    super::free();
}

IOReturn EldenCameraService::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                           OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (isInactive()) return kIOReturnNotAttached;

    EldenCameraUserClient *uc = OSTypeAlloc(EldenCameraUserClient);
    if (!uc) return kIOReturnNoMemory;

    if (!uc->initWithTask(owningTask, securityID, type, properties)) {
        uc->release();
        return kIOReturnNotPrivileged;
    }
    if (!uc->attach(this)) {
        uc->release();
        return kIOReturnInternalError;
    }
    if (!uc->start(this)) {
        uc->detach(this);
        uc->release();
        return kIOReturnInternalError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

/* ==================== Hardware & Ring Helpers (mHw->lock held) ==================== */

int EldenCameraService::ensureHardwareReadyLocked()
{
    if (mHw->hwPowered) return 0;
    if (!mapWindows(mHw)) return -12;

    const EldenWl2868cIo pmicIo = { mHw, pmicI2cRead8, pmicI2cWrite8, pmicSetReset, delayUs };
    int rc = elden_wl2868c_init(&mHw->pmic, &pmicIo, ELDEN_WL2868C_I2C_ADDR, false);
    if (rc != 0) return rc;
    elden_wl2868c_apply_tb322fc_limits(&mHw->pmic);

    rc = camssClocksBringUp(mHw);
    if (rc != 0) {
        (void)elden_wl2868c_shutdown_all(&mHw->pmic, false);
        return rc;
    }

    rc = camssSmmuEnsure(mHw);
    if (rc != 0) {
        (void)elden_wl2868c_shutdown_all(&mHw->pmic, false);
        camssClocksTearDown(mHw);
        return rc;
    }

    mHw->cci0Ctx = { mHw, P3WinCci0 };
    mHw->cci1Ctx = { mHw, P3WinCci1 };
    mHw->phy3Ctx = { mHw, P3WinCsiphy3 };
    mHw->phy4Ctx = { mHw, P3WinCsiphy4 };

    const EldenCciIo cci0Io = { &mHw->cci0Ctx, winMmioRd, winMmioWr, delayUs };
    const EldenCciIo cci1Io = { &mHw->cci1Ctx, winMmioRd, winMmioWr, delayUs };
    rc = elden_cci_init(&mHw->cci0, &cci0Io, mHw->clkProfile);
    if (rc != 0) {
        (void)elden_wl2868c_shutdown_all(&mHw->pmic, false);
        camssClocksTearDown(mHw);
        return rc;
    }
    rc = elden_cci_init(&mHw->cci1, &cci1Io, mHw->clkProfile);
    if (rc != 0) {
        (void)elden_wl2868c_shutdown_all(&mHw->pmic, false);
        camssClocksTearDown(mHw);
        return rc;
    }

    const EldenCamSensorOps sOps = { mHw, sensorSetReset, sensorSetMclk, delayUs };
    const EldenCamSensorSpec rearSpec = elden_cam_sensor_s5kjns_spec();
    const EldenCamSensorSpec frontSpec = elden_cam_sensor_gc08a8_spec();
    (void)elden_cam_sensor_init(&mHw->rearSensor, &rearSpec, &mHw->pmic, &mHw->cci0, &sOps);
    (void)elden_cam_sensor_init(&mHw->frontSensor, &frontSpec, &mHw->pmic, &mHw->cci1, &sOps);

    const EldenGt9764Config vcmCfg = elden_gt9764_tb322fc_config();
    (void)elden_gt9764_init_cci(&mHw->rearVcm, &vcmCfg, &mHw->pmic, &mHw->cci0, delayUs, nullptr);

    mHw->hwPowered = true;
    return 0;
}

void EldenCameraService::teardownHardwareIdleLocked()
{
    if (!mHw->hwPowered) return;
    if (mHw->openOwner[0] || mHw->openOwner[1] || mHw->streaming) return;

    (void)elden_gt9764_power_off(&mHw->rearVcm);
    (void)elden_cam_sensor_power_off(&mHw->rearSensor);
    (void)elden_cam_sensor_power_off(&mHw->frontSensor);
    (void)elden_wl2868c_shutdown_all(&mHw->pmic, false);
    camssClocksTearDown(mHw);
    mHw->hwPowered = false;
}

void EldenCameraService::releaseRingBuffersLocked()
{
    for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
        if (mHw->slotDesc[i]) {
            mHw->slotDesc[i]->complete(kIODirectionInOut);
            OSSafeReleaseNULL(mHw->slotDesc[i]);
        }
        mHw->slotVirt[i] = nullptr;
        mHw->slotIova[i] = 0ULL;
        mHw->slotBytes[i] = 0u;
    }
    if (mHw->hdrDesc) {
        mHw->hdrDesc->complete(kIODirectionInOut);
        OSSafeReleaseNULL(mHw->hdrDesc);
    }
    mHw->hdrVirt = nullptr;
    mHw->ringAllocated = false;
}

int EldenCameraService::allocateRingBuffersLocked(uint32_t frameBytes)
{
    if (frameBytes == 0u || frameBytes > (32u * 1024u * 1024u)) return -22;
    /* Round each slot up to a 4096 B page boundary (always 256 B aligned). */
    const uint32_t allocBytes = (frameBytes + 4095u) & ~4095u;
    if (mHw->ringAllocated && mHw->slotBytes[0] >= allocBytes) {
        return 0;
    }
    releaseRingBuffersLocked();

    IOBufferMemoryDescriptor *hdr = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut, ELDEN_CAM_RING_HEADER_BYTES, 4096u);
    if (!hdr || hdr->prepare(kIODirectionInOut) != kIOReturnSuccess || !hdr->getBytesNoCopy()) {
        OSSafeReleaseNULL(hdr);
        return -12;
    }
    mHw->hdrDesc = hdr;
    mHw->hdrVirt = static_cast<EldenCamSharedRingHeader *>(hdr->getBytesNoCopy());
    memset(mHw->hdrVirt, 0, ELDEN_CAM_RING_HEADER_BYTES);

    const IOOptionBits dmaOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                 static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
        IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, dmaOpts, allocBytes, 0x0000000fffffff00ULL);
        if (!d || d->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            OSSafeReleaseNULL(d);
            releaseRingBuffersLocked();
            return -12;
        }
        IOByteCount segLen = 0;
        const addr64_t phys = d->getPhysicalSegment(0, &segLen, 0);
        auto *va = static_cast<uint8_t *>(d->getBytesNoCopy());
        if (!phys || !va || segLen < allocBytes ||
            (phys & (ELDEN_CAM_RING_DMA_ALIGN - 1u)) != 0u ||
            phys < (2ULL << 30) || phys + allocBytes > (64ULL << 30)) {
            d->complete(kIODirectionInOut);
            OSSafeReleaseNULL(d);
            releaseRingBuffersLocked();
            return -12;
        }
        memset(va, 0, allocBytes);
        cleanInvalidateDcacheRange(va, allocBytes);
        mHw->slotDesc[i]  = d;
        mHw->slotVirt[i]  = va;
        mHw->slotIova[i]  = static_cast<uint64_t>(phys);
        mHw->slotBytes[i] = allocBytes;
    }

    mHw->ringAllocated = true;
    return 0;
}

void EldenCameraService::stopActiveStreamLocked()
{
    if (!mHw->streaming && !mHw->workerRunning) return;

    mHw->stopRequested = true;
    IOLockWakeup(mHw->lock, &mHw->ring, false);

    /* Wait up to 1000 ms for capture worker thread to exit cleanly. */
    while (mHw->workerRunning) {
        uint64_t deadline = 0ULL;
        clock_interval_to_deadline(50, kMillisecondScale, &deadline);
        (void)IOLockSleepDeadline(mHw->lock, &mHw->workerRunning, deadline, THREAD_UNINT);
    }

    EldenCamCci *cci = (mHw->activeSensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) ? &mHw->cci0 : &mHw->cci1;
    EldenCamSensor *sensor = (mHw->activeSensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) ? &mHw->rearSensor : &mHw->frontSensor;

    if (mHw->streaming && mHw->activeMode) {
        (void)elden_cam_mode_set_stream(cci, mHw->activeMode, false);
    }
    if (mHw->ifeStarted) {
        (void)elden_cam_ife_stop(&mHw->ife);
        mHw->ifeStarted = false;
    }
    if (mHw->phyEnabled) {
        (void)elden_csiphy_disable(&mHw->csiphy);
        mHw->phyEnabled = false;
    }
    if (mHw->vcmPowered) {
        /* Smooth GT9764 soft-landing ramp before cutting LDO5/LDO7. */
        (void)elden_gt9764_power_off(&mHw->rearVcm);
        mHw->vcmPowered = false;
    }
    if (mHw->sensorPowered) {
        (void)elden_cam_sensor_power_off(sensor);
        mHw->sensorPowered = false;
    }

    if (mHw->ring.initialized) {
        elden_cam_ring_set_streaming(&mHw->ring, false);
        (void)elden_cam_ring_reset(&mHw->ring, true);
    }

    mHw->streaming = false;
    mHw->stopRequested = false;
    mHw->streamOwner = nullptr;
    mHw->activeMode = nullptr;
    IOLockWakeup(mHw->lock, &mHw->ring, false);
}

/* ==================== Capture Worker Thread ==================== */

void EldenCameraService::captureThreadEntry(void *arg, wait_result_t)
{
    auto *svc = static_cast<EldenCameraService *>(arg);
    if (svc) {
        elden_bind_ncc0(2);
        svc->runCaptureLoop();
        svc->release(); /* Balances retain() taken before kernel_thread_start(). */
    }
    thread_terminate(current_thread());
}

void EldenCameraService::runCaptureLoop()
{
    while (true) {
        EldenCameraUserClient *notifyClient = nullptr;
        EldenCamFrameReadyFn notifyFn = nullptr;
        uint32_t notifySid = 0u, notifySlot = 0u, notifySeq = 0u;
        uint64_t notifySofNs = 0ULL;
        bool shouldNotify = false;

        IOLockLock(mHw->lock);
        if (mHw->stopRequested || !mHw->streaming || !mHw->ifeStarted) {
            mHw->workerRunning = false;
            IOLockWakeup(mHw->lock, &mHw->workerRunning, false);
            IOLockUnlock(mHw->lock);
            return;
        }

        /* 1. Keep hardware DMA fed with >= 2 buffers (reclaim oldest READY_USER if userspace stalled). */
        while (mHw->ring.hw_queued_count < 3u) {
            uint32_t slotIdx = 0u;
            uint64_t iova = 0ULL;
            uint32_t sz = 0u;
            int crc = elden_cam_ring_claim_for_hw(&mHw->ring, &slotIdx, &iova, &sz);
            if (crc != 0) {
                if (mHw->ring.hw_queued_count < ELDEN_CAM_INIT_BUF_COUNT &&
                    elden_cam_ring_reclaim_oldest_ready(&mHw->ring, nullptr) == 0) {
                    crc = elden_cam_ring_claim_for_hw(&mHw->ring, &slotIdx, &iova, &sz);
                }
            }
            if (crc != 0) break;

            EldenCamDmaBuf db = { iova, mHw->ring.hdr->frame_bytes, slotIdx };
            if (elden_cam_ife_queue_buf(&mHw->ife, &db) != 0) {
                (void)elden_cam_ring_cancel_hw(&mHw->ring, slotIdx);
                break;
            }
        }

        /* 2. Poll CSID-980 IRQs and recover cleanly on overflow/epoch violation. */
        EldenCamIfeIrqEvent ev;
        const int prc = elden_cam_ife_poll_irq(&mHw->ife, &ev);
        if (prc == -5 && ev.overflow) {
            (void)elden_cam_ife_recover_overflow(&mHw->ife);
            elden_cam_ring_note_overflow_recovery(&mHw->ring);
        }

        /* 3. Harvest completed DMA buffers, invalidate CPU cache, and publish into shared ring. */
        EldenCamFrameDone done;
        while (elden_cam_ife_dequeue_frame(&mHw->ife, &done) == 0) {
            const uint32_t slotIdx = done.buf.cookie;
            if (slotIdx >= ELDEN_CAM_RING_SLOTS) continue;

            cleanInvalidateDcacheRange(mHw->slotVirt[slotIdx], mHw->ring.hdr->frame_bytes);
            const uint64_t nowNs = hostTimeNsNow();
            const uint64_t sofNs = (nowNs > 15000000ULL) ? (nowNs - 15000000ULL) : nowNs;
            const uint32_t flags = done.error ? ELDEN_CAM_FRAME_FLAG_ERROR : 0u;

            if (elden_cam_ring_on_hw_complete(&mHw->ring, slotIdx, done.sequence,
                                              sofNs, nowNs, mHw->curExposure,
                                              mHw->curGain, mHw->curLensPos, flags) == 0) {
                IOLockWakeup(mHw->lock, &mHw->ring, false);
                notifySid = mHw->activeSensorId;
                notifyClient = mHw->streamOwner;
                notifyFn = (notifySid < ELDEN_CAM_MAX_SENSORS) ? mHw->notifyFn[notifySid] : nullptr;
                if (notifyClient && notifyFn) {
                    notifyClient->retain();
                    notifySlot = slotIdx;
                    notifySeq = done.sequence;
                    notifySofNs = sofNs;
                    shouldNotify = true;
                }
            }
        }
        IOLockUnlock(mHw->lock);

        if (shouldNotify && notifyClient && notifyFn) {
            notifyFn(notifyClient, notifySid, notifySlot, notifySeq, notifySofNs);
            notifyClient->release();
        }

        /* 1 ms poll cadence: <= 1 ms latency on 33.3 ms 30 fps frame period, negligible CPU load. */
        IOSleep(1);
    }
}

/* ==================== UserClient Service Operations ==================== */

IOReturn EldenCameraService::openSensor(EldenCameraUserClient *client, uint32_t sensorId,
                                        EldenCamSensorCaps *capsOut)
{
    if (!client || !capsOut || sensorId >= ELDEN_CAM_MAX_SENSORS || !mHw) return kIOReturnBadArgument;

    IOLockLock(mHw->lock);
    if (mHw->openOwner[sensorId] && mHw->openOwner[sensorId] != client) {
        IOLockUnlock(mHw->lock);
        return kIOReturnExclusiveAccess;
    }

    int rc = ensureHardwareReadyLocked();
    if (rc != 0) {
        IOLockUnlock(mHw->lock);
        return errnoToIOReturn(rc);
    }

    /* Probe chip ID once on first open to guarantee sensor liveness before exposing stream. */
    if (mHw->verifiedChipId[sensorId] == 0u) {
        EldenCamSensor *s = (sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) ? &mHw->rearSensor : &mHw->frontSensor;
        uint16_t cid = 0u;
        rc = elden_cam_sensor_probe_id(s, &cid);
        if (rc != 0) {
            teardownHardwareIdleLocked();
            IOLockUnlock(mHw->lock);
            return errnoToIOReturn(rc);
        }
        mHw->verifiedChipId[sensorId] = cid;
    }

    mHw->openOwner[sensorId] = client;
    fillSensorCaps(sensorId, mHw->verifiedChipId[sensorId], capsOut);
    IOLockUnlock(mHw->lock);
    return kIOReturnSuccess;
}

IOReturn EldenCameraService::closeSensor(EldenCameraUserClient *client, uint32_t sensorId)
{
    if (!client || sensorId >= ELDEN_CAM_MAX_SENSORS || !mHw) return kIOReturnBadArgument;

    IOLockLock(mHw->lock);
    if (mHw->openOwner[sensorId] != client) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotOpen;
    }
    if (mHw->streaming && mHw->activeSensorId == sensorId && mHw->streamOwner == client) {
        stopActiveStreamLocked();
        releaseRingBuffersLocked();
    }
    mHw->notifyFn[sensorId] = nullptr;
    mHw->openOwner[sensorId] = nullptr;
    teardownHardwareIdleLocked();
    IOLockUnlock(mHw->lock);
    return kIOReturnSuccess;
}

IOReturn EldenCameraService::startStream(EldenCameraUserClient *client,
                                         const EldenCamStreamStartReq *req,
                                         EldenCamStreamInfo *infoOut)
{
    if (!client || !req || !infoOut || !mHw) return kIOReturnBadArgument;
    if (req->sensor_id >= ELDEN_CAM_MAX_SENSORS || !modeMatchesSensor(req->sensor_id, req->mode_id)) {
        return kIOReturnBadArgument;
    }

    const EldenCamModeDesc *mode = elden_cam_mode_get(static_cast<enum EldenCamModeId>(req->mode_id));
    if (!mode) return kIOReturnBadArgument;

    const uint32_t stride = elden_cam_raw10_stride(mode->width);
    const uint32_t frameBytes = elden_cam_raw10_frame_bytes(mode->width, mode->height);
    if (stride == 0u || frameBytes == 0u) return kIOReturnBadArgument;

    IOLockLock(mHw->lock);
    if (mHw->openOwner[req->sensor_id] != client) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotOpen;
    }
    if (mHw->streaming) {
        IOLockUnlock(mHw->lock);
        return kIOReturnExclusiveAccess;
    }

    int rc = ensureHardwareReadyLocked();
    if (rc == 0) rc = allocateRingBuffersLocked(frameBytes);
    if (rc != 0) {
        IOLockUnlock(mHw->lock);
        return errnoToIOReturn(rc);
    }

    EldenCamRingGeometry geom;
    memset(&geom, 0, sizeof(geom));
    geom.sensor_id       = req->sensor_id;
    geom.mode_id         = req->mode_id;
    geom.width           = mode->width;
    geom.height          = mode->height;
    geom.stride          = stride;
    geom.frame_bytes     = frameBytes;
    geom.bayer_order     = static_cast<uint32_t>(mode->bayer_order);
    geom.black_level_10b = mode->black_level_10b;
    geom.rotation_deg    = mode->rotation_deg;
    for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
        geom.slot_iova[i] = mHw->slotIova[i];
        geom.slot_size[i] = mHw->slotBytes[i];
    }
    rc = elden_cam_ring_init(&mHw->ring, mHw->hdrVirt, &geom);
    if (rc != 0) {
        IOLockUnlock(mHw->lock);
        return errnoToIOReturn(rc);
    }

    EldenCamCci *cci = (req->sensor_id == ELDEN_CAM_SENSOR_REAR_S5KJNS) ? &mHw->cci0 : &mHw->cci1;
    EldenCamSensor *sensor = (req->sensor_id == ELDEN_CAM_SENSOR_REAR_S5KJNS) ? &mHw->rearSensor : &mHw->frontSensor;

    mHw->activeSensorId = req->sensor_id;
    mHw->activeModeId   = req->mode_id;
    mHw->activeMode     = mode;
    mHw->streamOwner    = client;
    mHw->curVts         = mode->vts;
    mHw->curLensPos     = 0u;

    do {
        rc = elden_cam_sensor_power_on(sensor);
        if (rc != 0) break;
        mHw->sensorPowered = true;

        rc = elden_cam_mode_apply(cci, mode, delayUs, nullptr);
        if (rc != 0) break;

        /* Apply indoor-usable initial exposure/gain (fixes S5KJNS 256-line 1x dark-frame cold start). */
        const uint32_t initExp = req->initial_exposure
                                     ? req->initial_exposure
                                     : ((req->sensor_id == ELDEN_CAM_SENSOR_REAR_S5KJNS)
                                            ? kS5kjnsInitExposure
                                            : mode->exposure_default);
        const uint32_t initGain = req->initial_gain
                                      ? req->initial_gain
                                      : ((req->sensor_id == ELDEN_CAM_SENSOR_REAR_S5KJNS)
                                             ? kS5kjnsInitGain
                                             : mode->gain_default);
        rc = elden_cam_mode_set_exposure(cci, mode, mHw->curVts, initExp, &mHw->curExposure);
        if (rc != 0) break;
        rc = elden_cam_mode_set_analog_gain(cci, mode, initGain, &mHw->curGain);
        if (rc != 0) break;

        /* Bring up GT9764 rear VCM autofocus actuator if rear camera is starting. */
        if (req->sensor_id == ELDEN_CAM_SENSOR_REAR_S5KJNS) {
            if (elden_gt9764_power_on(&mHw->rearVcm) == 0) {
                mHw->vcmPowered = true;
                uint16_t appliedPos = ELDEN_GT9764_POS_INIT;
                if (req->initial_focus <= ELDEN_GT9764_POS_MAX) {
                    (void)elden_gt9764_set_position(&mHw->rearVcm, req->initial_focus, &appliedPos);
                } else {
                    appliedPos = elden_gt9764_get_position(&mHw->rearVcm);
                }
                mHw->curLensPos = appliedPos;
            }
        }

        EldenCamWinCtx *phyCtx = (mode->csiphy_id == 3u) ? &mHw->phy3Ctx : &mHw->phy4Ctx;
        const EldenCsiphyIo phyIo = { phyCtx, winMmioRd, winMmioWr, delayUs };
        rc = elden_csiphy_init(&mHw->csiphy, mode->csiphy_id, &phyIo);
        if (rc != 0) break;

        EldenCsiphyConfig phyCfg;
        phyCfg.csiphy_id       = mode->csiphy_id;
        phyCfg.phase           = EldenCsiphyMode2PhGen2;
        phyCfg.num_data_lanes  = mode->num_data_lanes;
        for (uint8_t i = 0u; i < 4u; ++i) phyCfg.sensor_lanes[i] = mode->sensor_lanes[i];
        phyCfg.link_freq_hz    = mode->link_freq_hz;
        phyCfg.timer_clk_hz    = mHw->timerClkHz;
        phyCfg.enable_skew_cal = false;
        rc = elden_csiphy_enable(&mHw->csiphy, &phyCfg);
        if (rc != 0) break;
        mHw->phyEnabled = true;
        (void)elden_csiphy_clear_irqs(&mHw->csiphy, nullptr);

        const EldenCamIfeIo ifeIo = { mHw, ifeCsidRd, ifeCsidWr, ifeVfeRd, ifeVfeWr, delayUs };
        rc = elden_cam_ife_init(&mHw->ife, false, &ifeIo);
        if (rc != 0) break;

        /* Prime initial 2 ping-pong slots from our 4-slot shared DMA ring. */
        for (uint32_t i = 0u; i < ELDEN_CAM_INIT_BUF_COUNT; ++i) {
            uint32_t slotIdx = 0u;
            uint64_t iova = 0ULL;
            rc = elden_cam_ring_claim_for_hw(&mHw->ring, &slotIdx, &iova, nullptr);
            if (rc != 0) break;
            EldenCamDmaBuf db = { iova, frameBytes, slotIdx };
            rc = elden_cam_ife_queue_buf(&mHw->ife, &db);
            if (rc != 0) {
                (void)elden_cam_ring_cancel_hw(&mHw->ring, slotIdx);
                break;
            }
        }
        if (rc != 0) break;

        EldenCamIfeStreamCfg ifeCfg;
        memset(&ifeCfg, 0, sizeof(ifeCfg));
        ifeCfg.csiphy_id      = mode->csiphy_id;
        ifeCfg.rdi_index      = 0u;
        ifeCfg.num_data_lanes = mode->num_data_lanes;
        ifeCfg.lane_assign    = mHw->csiphy.lane_map.csid_lane_assign;
        ifeCfg.csi2_dt        = mode->csi2_dt;
        ifeCfg.width          = mode->width;
        ifeCfg.height         = mode->height;
        rc = elden_cam_ife_start(&mHw->ife, &ifeCfg);
        if (rc != 0) break;
        mHw->ifeStarted = true;

        rc = elden_cam_mode_set_stream(cci, mode, true);
        if (rc != 0) break;

        mHw->streaming = true;
        mHw->stopRequested = false;
        mHw->workerRunning = true;
        elden_cam_ring_set_streaming(&mHw->ring, true);

        retain(); /* Released by captureThreadEntry on exit. */
        thread_t thr = THREAD_NULL;
        if (kernel_thread_start(&EldenCameraService::captureThreadEntry, this, &thr) != KERN_SUCCESS ||
            thr == THREAD_NULL) {
            release();
            mHw->workerRunning = false;
            rc = -12;
            break;
        }
        thread_deallocate(thr);
    } while (false);

    if (rc != 0) {
        stopActiveStreamLocked();
        IOLockUnlock(mHw->lock);
        return errnoToIOReturn(rc);
    }

    memset(infoOut, 0, sizeof(*infoOut));
    infoOut->sensor_id       = req->sensor_id;
    infoOut->mode_id         = req->mode_id;
    infoOut->width           = mode->width;
    infoOut->height          = mode->height;
    infoOut->stride          = stride;
    infoOut->frame_bytes     = frameBytes;
    infoOut->slot_bytes      = mHw->slotBytes[0];
    infoOut->slot_count      = ELDEN_CAM_RING_SLOTS;
    infoOut->bayer_order     = static_cast<uint32_t>(mode->bayer_order);
    infoOut->rotation_deg    = mode->rotation_deg;
    infoOut->black_level_10b = mode->black_level_10b;
    infoOut->fps             = mode->fps;
    infoOut->vts             = mHw->curVts;
    infoOut->exposure_lines  = mHw->curExposure;
    infoOut->analog_gain     = mHw->curGain;
    infoOut->lens_position   = mHw->curLensPos;

    IOLockUnlock(mHw->lock);
    return kIOReturnSuccess;
}

IOReturn EldenCameraService::stopStream(EldenCameraUserClient *client, uint32_t sensorId)
{
    if (!client || sensorId >= ELDEN_CAM_MAX_SENSORS || !mHw) return kIOReturnBadArgument;

    IOLockLock(mHw->lock);
    if (!mHw->streaming || mHw->activeSensorId != sensorId || mHw->streamOwner != client) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotOpen;
    }
    stopActiveStreamLocked();
    IOLockUnlock(mHw->lock);
    return kIOReturnSuccess;
}

IOReturn EldenCameraService::getRingInfo(EldenCameraUserClient *client, uint32_t sensorId,
                                         EldenCamRingInfo *infoOut)
{
    if (!client || !infoOut || sensorId >= ELDEN_CAM_MAX_SENSORS || !mHw) return kIOReturnBadArgument;

    IOLockLock(mHw->lock);
    if (mHw->openOwner[sensorId] != client || !mHw->ringAllocated || !mHw->hdrVirt) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotReady;
    }
    memset(infoOut, 0, sizeof(*infoOut));
    infoOut->abi_magic    = ELDEN_CAM_ABI_MAGIC;
    infoOut->abi_version  = ELDEN_CAM_ABI_VERSION;
    infoOut->sensor_id    = mHw->hdrVirt->sensor_id;
    infoOut->mode_id      = mHw->hdrVirt->mode_id;
    infoOut->slot_count   = ELDEN_CAM_RING_SLOTS;
    infoOut->header_bytes = ELDEN_CAM_RING_HEADER_BYTES;
    infoOut->slot_bytes   = mHw->hdrVirt->slot_bytes;
    infoOut->frame_bytes  = mHw->hdrVirt->frame_bytes;
    infoOut->width        = mHw->hdrVirt->width;
    infoOut->height       = mHw->hdrVirt->height;
    infoOut->stride       = mHw->hdrVirt->stride;
    infoOut->streaming    = mHw->streaming ? 1u : 0u;
    IOLockUnlock(mHw->lock);
    return kIOReturnSuccess;
}

IOReturn EldenCameraService::dequeueFrame(EldenCameraUserClient *client, uint32_t sensorId,
                                          uint32_t timeoutMs, EldenCamRingSlotMeta *metaOut)
{
    if (!client || !metaOut || sensorId >= ELDEN_CAM_MAX_SENSORS || !mHw) return kIOReturnBadArgument;

    uint64_t deadline = 0ULL;
    if (timeoutMs > 0u) clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);

    IOLockLock(mHw->lock);
    while (true) {
        if (!mHw->streaming || mHw->activeSensorId != sensorId || mHw->streamOwner != client) {
            IOLockUnlock(mHw->lock);
            return kIOReturnNotOpen;
        }
        int rc = elden_cam_ring_dequeue_user(&mHw->ring, metaOut);
        if (rc == 0) {
            IOLockUnlock(mHw->lock);
            return kIOReturnSuccess;
        }
        if (timeoutMs == 0u) {
            IOLockUnlock(mHw->lock);
            return kIOReturnUnderrun;
        }
        const int wrc = IOLockSleepDeadline(mHw->lock, &mHw->ring, deadline, THREAD_ABORTSAFE);
        if (wrc == THREAD_TIMED_OUT) {
            IOLockUnlock(mHw->lock);
            return kIOReturnTimeout;
        }
        if (wrc == THREAD_INTERRUPTED) {
            IOLockUnlock(mHw->lock);
            return kIOReturnAborted;
        }
    }
}

IOReturn EldenCameraService::requeueFrame(EldenCameraUserClient *client, uint32_t sensorId,
                                          uint32_t slotIndex)
{
    if (!client || sensorId >= ELDEN_CAM_MAX_SENSORS || slotIndex >= ELDEN_CAM_RING_SLOTS || !mHw) {
        return kIOReturnBadArgument;
    }

    IOLockLock(mHw->lock);
    if (!mHw->streaming || mHw->activeSensorId != sensorId || mHw->streamOwner != client) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotOpen;
    }
    const int rc = elden_cam_ring_requeue_user(&mHw->ring, slotIndex);
    IOLockUnlock(mHw->lock);
    return errnoToIOReturn(rc);
}

IOReturn EldenCameraService::setExposureGain(EldenCameraUserClient *client,
                                             const EldenCamExpGainReq *req,
                                             EldenCamExpGainResp *respOut)
{
    if (!client || !req || !respOut || req->sensor_id >= ELDEN_CAM_MAX_SENSORS || !mHw) {
        return kIOReturnBadArgument;
    }

    IOLockLock(mHw->lock);
    if (!mHw->streaming || mHw->activeSensorId != req->sensor_id || mHw->streamOwner != client ||
        !mHw->activeMode) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotOpen;
    }

    EldenCamCci *cci = (req->sensor_id == ELDEN_CAM_SENSOR_REAR_S5KJNS) ? &mHw->cci0 : &mHw->cci1;
    int rc = 0;
    if (req->vts_opt != 0u) {
        rc = elden_cam_mode_set_vts(cci, mHw->activeMode, req->vts_opt, &mHw->curVts);
    }
    if (rc == 0 && req->exposure_lines != 0u) {
        rc = elden_cam_mode_set_exposure(cci, mHw->activeMode, mHw->curVts,
                                         req->exposure_lines, &mHw->curExposure);
    }
    if (rc == 0 && req->analog_gain_code != 0u) {
        rc = elden_cam_mode_set_analog_gain(cci, mHw->activeMode, req->analog_gain_code, &mHw->curGain);
    }
    respOut->applied_vts      = mHw->curVts;
    respOut->applied_exposure = mHw->curExposure;
    respOut->applied_gain     = mHw->curGain;
    respOut->reserved         = 0u;
    IOLockUnlock(mHw->lock);
    return errnoToIOReturn(rc);
}

IOReturn EldenCameraService::setFocus(EldenCameraUserClient *client, uint32_t sensorId,
                                      uint32_t pos, uint32_t *appliedPosOut)
{
    if (!client || !appliedPosOut || sensorId >= ELDEN_CAM_MAX_SENSORS || !mHw) {
        return kIOReturnBadArgument;
    }
    if (sensorId != ELDEN_CAM_SENSOR_REAR_S5KJNS) return kIOReturnUnsupported;

    IOLockLock(mHw->lock);
    if (mHw->openOwner[sensorId] != client) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotOpen;
    }
    uint16_t applied = 0u;
    const int rc = elden_gt9764_set_position(&mHw->rearVcm, pos, &applied);
    if (rc == 0) {
        mHw->curLensPos = applied;
        *appliedPosOut = applied;
    }
    IOLockUnlock(mHw->lock);
    return errnoToIOReturn(rc);
}

IOReturn EldenCameraService::setTestPattern(EldenCameraUserClient *client, uint32_t sensorId,
                                            uint32_t pattern)
{
    if (!client || sensorId >= ELDEN_CAM_MAX_SENSORS || !mHw) return kIOReturnBadArgument;

    IOLockLock(mHw->lock);
    if (!mHw->streaming || mHw->activeSensorId != sensorId || mHw->streamOwner != client ||
        !mHw->activeMode) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotOpen;
    }
    EldenCamCci *cci = (sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) ? &mHw->cci0 : &mHw->cci1;
    const int rc = elden_cam_mode_set_test_pattern(cci, mHw->activeMode,
                                                   static_cast<enum EldenCamTestPattern>(pattern));
    IOLockUnlock(mHw->lock);
    return errnoToIOReturn(rc);
}

IOReturn EldenCameraService::getStats(EldenCameraUserClient *client, uint32_t sensorId,
                                      EldenCamStreamStats *statsOut)
{
    if (!client || !statsOut || sensorId >= ELDEN_CAM_MAX_SENSORS || !mHw) return kIOReturnBadArgument;

    IOLockLock(mHw->lock);
    if (mHw->openOwner[sensorId] != client) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotOpen;
    }
    memset(statsOut, 0, sizeof(*statsOut));
    if (mHw->ring.initialized && mHw->activeSensorId == sensorId) {
        elden_cam_ring_get_stats(&mHw->ring, mHw->ife.sof_count, mHw->ife.eof_count, statsOut);
    }
    IOLockUnlock(mHw->lock);
    return kIOReturnSuccess;
}

IOReturn EldenCameraService::registerFrameCallback(EldenCameraUserClient *client, uint32_t sensorId,
                                                   EldenCamFrameReadyFn fn)
{
    if (!client || sensorId >= ELDEN_CAM_MAX_SENSORS || !mHw) return kIOReturnBadArgument;

    IOLockLock(mHw->lock);
    if (mHw->openOwner[sensorId] != client) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotOpen;
    }
    mHw->notifyFn[sensorId] = fn;
    IOLockUnlock(mHw->lock);
    return kIOReturnSuccess;
}

IOReturn EldenCameraService::copyRingMemory(EldenCameraUserClient *client, uint32_t memType,
                                            IOMemoryDescriptor **memoryOut)
{
    if (!client || !memoryOut || !mHw) return kIOReturnBadArgument;
    *memoryOut = nullptr;

    IOLockLock(mHw->lock);
    if (!mHw->ringAllocated || mHw->streamOwner != client) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotReady;
    }

    IOMemoryDescriptor *desc = nullptr;
    if (memType == ELDEN_CAM_MEM_RING_HEADER) {
        desc = mHw->hdrDesc;
    } else if (memType >= ELDEN_CAM_MEM_SLOT_0 && memType < ELDEN_CAM_MEM_TYPE_COUNT) {
        desc = mHw->slotDesc[memType - ELDEN_CAM_MEM_SLOT_0];
    } else {
        IOLockUnlock(mHw->lock);
        return kIOReturnBadArgument;
    }

    if (!desc) {
        IOLockUnlock(mHw->lock);
        return kIOReturnNotReady;
    }
    desc->retain();
    *memoryOut = desc;
    IOLockUnlock(mHw->lock);
    return kIOReturnSuccess;
}

void EldenCameraService::clientDisconnected(EldenCameraUserClient *client)
{
    if (!client || !mHw || !mHw->lock) return;

    IOLockLock(mHw->lock);
    if (mHw->streamOwner == client) {
        stopActiveStreamLocked();
        releaseRingBuffersLocked();
    }
    for (uint32_t i = 0u; i < ELDEN_CAM_MAX_SENSORS; ++i) {
        if (mHw->openOwner[i] == client) {
            mHw->notifyFn[i] = nullptr;
            mHw->openOwner[i] = nullptr;
        }
    }
    teardownHardwareIdleLocked();
    IOLockUnlock(mHw->lock);
}

/* ==================== C Bridge for Boot / Probe Integration ==================== */

extern "C" int elden_camera_service_publish(void)
{
    if (__atomic_load_n(&gCamService, __ATOMIC_ACQUIRE) != nullptr) return 0;

    if (__atomic_exchange_n(&gCamP3Registered, 1u, __ATOMIC_ACQ_REL) == 0u) {
        void *ctx = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!ctx) {
            __atomic_store_n(&gCamP3Registered, 0u, __ATOMIC_RELEASE);
            return -1;
        }
        elden_cam_svc_static_init();
        elden_cam_uc_static_init();
        const IOReturn pr = OSMetaClass::postModLoad(ctx);
        if (pr != kIOReturnSuccess) {
            __atomic_store_n(&gCamP3Registered, 0u, __ATOMIC_RELEASE);
            return -2;
        }
    }

    IOService *resources = IOService::getResourceService();
    if (!resources) return -3;

    EldenCameraService *svc = OSTypeAlloc(EldenCameraService);
    if (!svc) return -12;
    if (!svc->init(nullptr)) {
        svc->release();
        return -5;
    }
    if (!svc->attach(resources)) {
        svc->release();
        return -6;
    }
    if (!svc->start(resources)) {
        svc->detach(resources);
        svc->release();
        return -7;
    }

    __atomic_store_n(&gCamService, svc, __ATOMIC_RELEASE);
    return 0;
}

extern "C" void elden_camera_p3_init(void)
{
    const unsigned mode = readConfigU32("elden-cam", 0u);
    if (mode < 10u) return;
    const int rc = elden_camera_service_publish();
    if (rc != 0) {
        printf("ELDEN-CAM-P3: publish failed rc=%d\n", rc);
    }
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Elden TB322FC Native Wi-Fi Board Platform (WCN7861 "Peach" HW2.0, 17cb:110e) for 24B156.
 * Boot-arg `wifi=<mode>` (default 0 = completely inert):
 *   wifi=1: Phase 1 hardware qualification — read-only LUN 4 modem_a Peach FW verification,
 *           APPS SMMU SID 0x1401 Stage-1 + 128 MiB NC/WC DMA arena, WCN shared rails + WLAN_EN,
 *           PCIe0 root power + 127-write TB322FC PHY + LTSSM L0 + live 17cb:110e BAR0 Peach major=2
 *           + DesignWare local iMSI receiver (INTID 173), then clean physical stop (PERST# low + WLAN off).
 *   wifi=2+: Reserved for Phase 2/3 Ath12kWifi + WifiNet (en0) full wireless stack.
 *
 * Serialization:
 *   - SPMI observer-only rail reads serialize through EldenSpmi/TransactionGate (EldenSpmiBtOwner).
 *   - AOSS QMP serializes through sm8750_aoss_qmp_owner with bounded retry loop.
 *   - RPMh DRV2 serializes through Sm8750RpmhWriteActive (sm8750_rpmh_drv2_owner).
 *   - GCC votes serialize through sm8750_gcc_vote_owner. */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include "EldenWifiResources.h"
#include "EldenBluetoothResources.h"
#include "EldenRebootResources.h"
#include "EldenAdcResources.h"
#include "hw/wcn/EldenBluetoothBoard.h"
#include "hw/wcn/EldenTouchBoard.h"
#include "hw/smmu/DmaMemory.h"
#include "nw_abi.h"
#include "nw_awdl_probe.h"
#include "nw_control_endpoint.h"

extern "C" {
#include "TransactionGate.h"
#include "Sm8750Rpmh.h"
#include "Sm8750AossQmp.h"
#include "hw/wcn/WcnPower.h"
#include "hw/wcn/WcnSharedPower.h"
#include "hw/wcn/WcnSharedPowerApi.h"
#include "hw/wcn/WlanGpio.h"
#include "hw/wcn/WlanPower.h"
#include "hw/wcn/OlCprPlan.h"
#include "hw/pcie/Root.h"
#include "hw/pcie/Pins.h"
#include "hw/pcie/Power.h"
#include "hw/pcie/Endpoint.h"
#include "hw/pcie/Config.h"
#include "hw/pcie/Msi.h"
#include "hw/smmu/BootRoute.h"
#include "hw/smmu/Select.h"
#include "hw/smmu/Domain.h"
#include "hw/wifi/ModemFiles.h"
#include "hw/wifi/DmaArena.h"
#include "hw/wifi/QmiPowerBinding.h"
#include "hw/wifi/PlatformShutdownApi.h"

extern void _disable_preemption(void);
extern void _enable_preemption(void);

extern volatile int native_owner_data_status;
__attribute__((weak)) volatile int32_t native_adsp_stats[16];
extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
extern int native_ufs_part_find_ab(const char *baseName, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
extern char native_ufs_active_slot_suffix(void) __attribute__((weak_import));
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) __attribute__((weak_import));
extern IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *ctx, uint32_t *flags, uint64_t *router) __attribute__((weak_import));
extern IOReturn armcpu_spi_share(uint32_t intid, void (*handler)(void *), void *ctx) __attribute__((weak_import));
extern IOReturn armcpu_spi_mask(uint32_t intid, bool mask) __attribute__((weak_import));
extern void nw_wifi_pm_config(uint32_t wow_flags, uint32_t extra_events, uint32_t pat_mask);
extern void elden_pm_extend_dark_wake(uint32_t ms) __attribute__((weak_import));
extern void elden_pm_narrow_dark_wake(uint32_t ms) __attribute__((weak_import));
extern volatile uint32_t pagani_screen_state __attribute__((weak_import));
__attribute__((weak)) volatile uint32_t sm8750_aoss_qmp_owner;
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
volatile int32_t elden_wifi_stats[12];
}

namespace {

constexpr uint32_t kAossWifiOwner = 0x57434e50u;
constexpr uint32_t kGccPcieOwner = 0x50434945u;
constexpr uint64_t kSpmiObsBase = 0x0c440000ull;
constexpr uint32_t kSpmiObsBytes = 0x8000u; /* EE0 observer: 896 * 0x20 = 0x7000 < 0x8000 */

volatile uint32_t gWifiStarted = 0;

struct MmioWin {
    IOMemoryMap *keep = nullptr;
    uintptr_t va = 0;
    uint32_t bytes = 0;

    ~MmioWin() { if (keep) keep->release(); }

    bool map(uint64_t pa, uint32_t len) {
        if (keep) return false;
        IODeviceMemory *m = IODeviceMemory::withRange(pa, len);
        if (!m) return false;
        keep = m->map(kIOMapAnywhere | kIOMapInhibitCache);
        m->release();
        if (!keep) return false;
        va = (uintptr_t)keep->getVirtualAddress();
        bytes = len;
        return va != 0;
    }

    uint32_t rd32(uint32_t off) const {
        if (!va || (off & 3u) || bytes < 4u || off > bytes - 4u) return 0xffffffffu;
        uint32_t v;
        __asm__ volatile("ldr %w0,[%1]" : "=r"(v) : "r"(va + off) : "memory");
        return v;
    }

    int rd32Checked(uint32_t off, uint32_t *out) const {
        if (!va || !out || (off & 3u) || bytes < 4u || off > bytes - 4u) return -14;
        uint32_t v;
        __asm__ volatile("ldr %w0,[%1]" : "=r"(v) : "r"(va + off) : "memory");
        *out = v;
        return 0;
    }

    int rd64Checked(uint32_t off, uint64_t *out) const {
        if (!va || !out || (off & 7u) || bytes < 8u || off > bytes - 8u) return -14;
        uint64_t v;
        __asm__ volatile("ldr %0,[%1]" : "=r"(v) : "r"(va + off) : "memory");
        *out = v;
        return 0;
    }

    int wr32Checked(uint32_t off, uint32_t v) const {
        if (!va || (off & 3u) || bytes < 4u || off > bytes - 4u) return -14;
        __asm__ volatile("str %w0,[%1]\n\tdsb sy" :: "r"(v), "r"(va + off) : "memory");
        return 0;
    }

    int wr64Checked(uint32_t off, uint64_t v) const {
        if (!va || (off & 7u) || bytes < 8u || off > bytes - 8u) return -14;
        __asm__ volatile("str %0,[%1]\n\tdsb sy" :: "r"(v), "r"(va + off) : "memory");
        return 0;
    }

    void wr32(uint32_t off, uint32_t v) const { (void)wr32Checked(off, v); }
};

uint64_t nowUs(void *)
{
    uint64_t t;
    __asm__ volatile("mrs %0,cntpct_el0" : "=r"(t));
    return (t / 96ull) * 5ull + ((t % 96ull) * 5ull) / 96ull;
}

void delayUs(void *, unsigned us)
{
    if (us >= 1000u) IOSleep((us + 999u) / 1000u);
    else IODelay(us);
}

void spmiGateDelay(void *, unsigned us) { IODelay(us); }

struct WifiPlatform {
    static void *operator new(size_t n) noexcept { return IOMalloc(n); }
    static void operator delete(void *p) noexcept { if (p) IOFree(p, sizeof(WifiPlatform)); }

    /* Shared WCN/PMIC/RPMh/QMP mappings */
    MmioWin gcc, spmiCore, spmiOwner, spmiObs, aoss, ipcc, rsc, wlanGpioWin;
    Sm8750CmdDb cmdDb = {};
    uint32_t wcnVrm[EldenWcnRailCount] = {};
    Sm8750RpmhIo rpmhIo = {};
    Sm8750AossQmpIo aossIo = {}, ipccIo = {};
    Sm8750AossQmp qmp = {};
    EldenWlanGpio wlanGpio = {};
    EldenWcnSharedPower wcnShared = {};
    MmioWin btChanWin;
    int btApid = -1;
    volatile uint32_t sleepClkState = 0;
    uint64_t btNextEpoch = 0;
    volatile uint64_t btActiveEpoch = 0;
    volatile uint64_t btStoppedEpoch = 0;
    bool spmiUncertain = false, aossUncertain = false, rscUncertain = false;

    /* PCIe0 root/endpoint/MSI mappings */
    MmioWin pcieWin[EldenPcieWindowCount];
    MmioWin pciePinsWin;    /* GPIO 102 + 103 + 104 (PCIE0_WAKE#) */
    MmioWin wcnSwPinsWin;   /* GPIO 18 (wcn_sw_ctrl) + 19 (wcn_sw) */
    MmioWin wlanHostSolWin; /* GPIO 202 (wlan_host_sol) */
    MmioWin bar0Win;
    EldenPciePins pciePins = {};
    EldenPcieRoot pcieRoot = {};
    EldenPcieEndpoint pcieEp = {};
    EldenPcieConfigAccess pcieCfg = {};
    EldenPcieMsi pcieMsi = {};
    EldenPciePowerPlan pciePwrPlan = {};
    uint64_t wlanEpoch = 0;
    bool rootPowerReady = false, endpointConfirmed = false, msiReady = false;
    volatile uint32_t msiWakeToken = 0;
    volatile uint32_t msiWaiting = 0;

    /* APPS SMMU + 128 MiB NC/WC DMA Arena */
    MmioWin smmuWin;
    EldenSmmuSelection smmuSel = {};
    EldenSmmuDomain smmuDomain = {};
    EldenWifiDmaMemory *dmaMem = nullptr;
    EldenWifiDmaMemoryReport dmaRep = {};
    EldenWifiDmaBlock *arenaBlocks = nullptr;
    EldenWifiDmaArena dmaArena = {};
    bool smmuReady = false, arenaReady = false;

    /* LUN 4 modem_a read-only firmware accessor & Phase 2/3 Peach runtime state */
    EldenWifiFiles modemFiles = {};
    bool modemMounted = false;
    bool runtimeMode = false;
    volatile uint32_t scanDoneCount = 0;
    uint32_t rtLogCount = 0;
    bool logVerbose = false;
    bool aspmEnabled = false;
    bool l1ssEnabled = false;
    bool l1ssManual = false;
    uint32_t wifiPmMask = 0xfu;
    uint32_t pcieMxAddr = 0, pcieCxAddr = 0, pcieSn4Addr = 0, pcieSh1Addr = 0;
    uint32_t pcieActiveMxIdx = 0, pcieActiveCxIdx = 0, pcieActiveSn4 = 0;
    uint32_t pcieLowMxIdx = 0, pcieLowCxIdx = 0;
    uint32_t pcieFloorCur = 2u;
    volatile uint32_t pcieFloorReq = 0xffffffffu;
    bool pcieFloorManual = false;
    volatile uint32_t pmWowEnabled = 1u;
    volatile uint32_t pmSleepReq = 0u;   /* 0=none, 1=suspend, 2=resume, 3=claiming */
    volatile uint32_t pmSleepState = 0u; /* 0=active, 1=suspended (M3+WoW) */
    volatile int32_t pmSleepRc = 0;
    uint32_t pmSuspendCount = 0u, pmResumeCount = 0u;
    uint32_t epPmCap = 0u;
    bool pcieGlobalAttached = false, pcieWakeGpioAttached = false;
    bool pcieClkreqAttached = false, pcieWakePinAttached = false;
    volatile uint32_t pcieGlobalIrqCount = 0u, pcieGlobalStorm = 0u;
    volatile uint32_t lastGlobalParf = 0u, lastGlobalRtsta = 0u;
    volatile uint32_t g104IrqCount = 0u;
    volatile uint32_t g103WakeIrqCount = 0u, g104WakeIrqCount = 0u;
    volatile uint32_t g103BusyAtSleep = 0u, g103ArmedInSleep = 0u, g104ArmedInSleep = 0u;
    volatile uint32_t lastWowReason = 0u;
    volatile uint32_t wowPageFaultCount = 0u;
    uint32_t pmWowFlags = 0x2u, pmWowExtraEv = 0u, pmWowPatMask = 0x6u;
    volatile uint32_t pmD3Enabled = 1u;
    volatile uint32_t pmD3DelayMs = 20u;
    uint32_t parfMaskSaved = 0u;
    bool epInD3hot = false;
    uint32_t pmSavedFloor = 1u;
    IOLock *dmaLock = nullptr;
    IOLock *fwLock = nullptr;
    struct FwSlot {
        const char *key;
        const char *path;
        uint8_t *data;
        size_t size;
        bool tried;
    };
    FwSlot fwSlots[8] = {
        { "amss.bin",              "image/peach/amss20.bin",            nullptr, 0, false },
        { "m3.bin",                "image/peach/phy_ucode20.elf",       nullptr, 0, false },
        { "aux_ucode.bin",         "image/peach/aux_ucode20.elf",       nullptr, 0, false },
        { "tmel.bin",              "image/tmel_peach_20.elf",           nullptr, 0, false },
        { "regdb.bin",             "image/peach/regdb.bin",             nullptr, 0, false },
        { "board.bin",             "image/peach/bdwlan.elf",            nullptr, 0, false },
        { "qdss_trace_config.bin", "image/peach/qdss_trace_config_v2.cfg", nullptr, 0, false },
        { "data.msc",              "image/peach/data20.msc",            nullptr, 0, false },
    };
    char macText[40] = {};
    size_t macTextLen = 0;

    bool mapWcnBase() {
        return gcc.map(ELDEN_BT_GCC_BASE, ELDEN_BT_GCC_BYTES) &&
               spmiCore.map(ELDEN_ADC_SPMI_CORE, ELDEN_ADC_SPMI_CORE_BYTES) &&
               spmiOwner.map(ELDEN_ADC_SPMI_OWNER, ELDEN_ADC_SPMI_OWNER_BYTES) &&
               spmiObs.map(kSpmiObsBase, kSpmiObsBytes) &&
               aoss.map(0x0c300000ull, 0x400u) &&
               ipcc.map(0x00406000ull, 0x1000u) &&
               rsc.map(0x16520000ull, 0x10000u) &&
               wlanGpioWin.map(ELDEN_BT_TLMM_BASE + (uint64_t)ELDEN_BT_PIN_WLAN_EN * ELDEN_BT_GPIO_STRIDE, 0x1000u) &&
               wcnSwPinsWin.map(0x0f112000ull, 0x2000u) &&
               wlanHostSolWin.map(0x0f1ca000ull, 0x1000u) &&
               pciePinsWin.map(0x0f166000ull, 0x3000u);
    }

    bool mapWifiBase() {
        return smmuWin.map(ELDEN_WIFI_SMMU_BASE, 0x100000u) && mapPcieWindows();
    }

    bool mapPcieWindows() {
        for (unsigned i = 0; i < EldenPcieWindowCount; ++i) {
            if (!pcieWin[i].map(elden_pcie_window_base(i), elden_pcie_window_bytes(i))) {
                printf("ELDEN-WIFI-P1: map pcie win %u failed\n", i);
                return false;
            }
        }
        return true;
    }
};

WifiPlatform *gPlat = nullptr;
volatile uint32_t gWcnInitState = 0;

/* ---------------- Observer-only SPMI helpers (serialized via EldenSpmi/TransactionGate) ---------------- */

int spmiFindPpid(const WifiPlatform *p, unsigned ppid, int *outOwner)
{
    uint32_t ver = p->spmiCore.rd32(0u);
    uint32_t cnt = p->spmiCore.rd32(4u) & 0x7ffu;
    if (ver != ELDEN_ADC_SPMI_VERSION || cnt != ELDEN_ADC_SPMI_APIDS) return -95;
    int found = -19, foundOwner = -1;
    for (unsigned i = 0; i < cnt; ++i) {
        uint32_t row = p->spmiCore.rd32(0x2000u + 4u * i);
        if (!row || ((row >> 8) & 0xfffu) != ppid) continue;
        int owner = (int)(p->spmiOwner.rd32(4u * i) & 7u);
        if (found < 0 || owner == 0) { found = (int)i; foundOwner = owner; }
    }
    if (outOwner) *outOwner = foundOwner;
    return found;
}

int spmiObsRead8(WifiPlatform *p, int apid, uint8_t reg, uint8_t *out)
{
    if (p->spmiUncertain || apid < 0 || !out) return -71;
    const uint32_t ch = (uint32_t)apid * 0x20u;
    if (ch + 0x1cu >= kSpmiObsBytes) return -22;

    int grc = elden_spmi_transaction_acquire(EldenSpmiBtOwner, nullptr, spmiGateDelay);
    if (grc) {
        printf("ELDEN-WIFI-P1: spmi gate err=%d state=%u apid=%d reg=%02x\n",
               grc, elden_spmi_transaction_state(), apid, reg);
        return grc;
    }

    p->spmiObs.wr32(ch + 0x00u, (1u << 27) | ((uint32_t)reg << 4));
    int rc = -110;
    for (unsigned n = 0; n < 2000u; ++n) {
        uint32_t st = p->spmiObs.rd32(ch + 0x08u);
        if (st & 1u) {
            if (st & 0xeu) {
                rc = -5;
            } else {
                *out = (uint8_t)p->spmiObs.rd32(ch + 0x18u);
                rc = 0;
            }
            break;
        }
        IODelay(1);
    }
    if (rc) p->spmiUncertain = true;
    (void)elden_spmi_transaction_release(EldenSpmiBtOwner, rc != 0);
    return rc;
}

int spmiChanWrite8(WifiPlatform *p, MmioWin *chanWin, int apid, uint8_t reg, uint8_t val)
{
    if (p->spmiUncertain || !chanWin || !chanWin->va || apid < 0) return -71;
    int grc = elden_spmi_transaction_acquire(EldenSpmiBtOwner, nullptr, spmiGateDelay);
    if (grc) return grc;

    chanWin->wr32(0x10u, val);
    chanWin->wr32(0x00u, (0u << 27) | ((uint32_t)reg << 4));
    int rc = -110;
    for (unsigned n = 0; n < 2000u; ++n) {
        uint32_t st = chanWin->rd32(0x08u);
        if (st & 1u) {
            rc = (st & 0xeu) ? -5 : 0;
            break;
        }
        IODelay(1);
    }
    if (rc) p->spmiUncertain = true;
    (void)elden_spmi_transaction_release(EldenSpmiBtOwner, rc != 0);
    return rc;
}

void prepareSleepClockAndWcnPins(WifiPlatform *p)
{
    for (;;) {
        uint32_t st = __atomic_load_n(&p->sleepClkState, __ATOMIC_ACQUIRE);
        if (st == 2u) return;
        if (st == 0u) {
            uint32_t expected = 0u;
            if (__atomic_compare_exchange_n(&p->sleepClkState, &expected, 1u,
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                break;
        }
        IOSleep(10);
    }
    /* 1. Enable PMK8550 GPIO3 (SID 0, PPID 0x0ba, 32.768 kHz alt_sleep_clk).
     *    Peach hw_params sets internal_sleep_clock=false; UEFI leaves 0x0ba off,
     *    causing WCN7861 AON to wedge permanently upon first idle sleep. */
    static const uint8_t kGpioRegs[8] = { 0x04u, 0x05u, 0x40u, 0x41u, 0x42u, 0x44u, 0x45u, 0x46u };
    int owner = -1;
    int apid = spmiFindPpid(p, 0x0bau, &owner);
    uint8_t before[8] = {}, after[8] = {};
    int clkRc = 0;
    if (apid < 0) {
        clkRc = apid;
    } else {
        for (unsigned i = 0; i < 8u && !clkRc; ++i)
            clkRc = spmiObsRead8(p, apid, kGpioRegs[i], &before[i]);
        for (unsigned i = 0; i < 8u; ++i) after[i] = before[i];
        const bool alreadyOn = !clkRc && (before[7] & 0x80u) && ((before[2] & 3u) == 1u) && ((before[5] & 0x0fu) == 2u);
        if (!clkRc && !alreadyOn) {
            if (owner != 0) {
                clkRc = -13;
            } else if (before[0] != 0x10u || before[1] < 0x10u || before[1] > 0x13u) {
                clkRc = -95;
            } else {
                MmioWin chanWin;
                if (!chanWin.map(0x0c500000ull + (uint64_t)(unsigned)apid * 0x1000ull, 0x1000u)) {
                    clkRc = -12;
                } else {
                    static const uint8_t kSeq[5][2] = {
                        { 0x42u, 0x05u }, /* DIG_PULL_CTL = no-pull */
                        { 0x41u, 0x00u }, /* DIG_VIN_CTL = power-source 0 */
                        { 0x44u, 0x02u }, /* DIG_OUT_SOURCE_CTL = func1 (32.768 kHz) */
                        { 0x40u, 0x01u }, /* MODE_CTL = output enable */
                        { 0x46u, 0x80u }, /* EN_CTL = enable */
                    };
                    for (unsigned i = 0; i < 5u && !clkRc; ++i)
                        clkRc = spmiChanWrite8(p, &chanWin, apid, kSeq[i][0], kSeq[i][1]);
                    if (!clkRc) {
                        for (unsigned i = 0; i < 8u && !clkRc; ++i)
                            clkRc = spmiObsRead8(p, apid, kGpioRegs[i], &after[i]);
                        if (!clkRc && !((after[7] & 0x80u) && ((after[2] & 3u) == 1u) && ((after[5] & 0x0fu) == 2u)))
                            clkRc = -5;
                    }
                }
            }
        }
    }
    printf("ELDEN-WIFI-P1: sleep_clk ppid=0ba apid=%d owner=%d before=%02x/%02x/%02x/%02x/%02x/%02x after=%02x/%02x/%02x/%02x/%02x/%02x rc=%d\n",
           apid, owner,
           before[2], before[3], before[4], before[5], before[6], before[7],
           after[2], after[3], after[4], after[5], after[6], after[7], clkRc);

    /* 2. Configure SM8750 TLMM handshake pins required by AOSS wlan_pdc + WLFW:
     *    - GPIO 18 (wcn_sw_ctrl): func 1, input (AOSS wlan_pdc rf handshake)
     *    - GPIO 19 (wcn_sw):      func 1, input (AOSS wlan_pdc bb handshake)
     *    - GPIO 202 (wlan_host_sol): func 0, 4mA, pull-down, output-low, egpio_enable(bit 12)=0
     *    - GPIO 104 (PCIE0_WAKE#):   func 0, 2mA, pull-up, input */
    const uint32_t g18Old = p->wcnSwPinsWin.rd32(0x0u);
    const uint32_t g18New = (g18Old & ~((0xfu << 2) | (1u << 9))) | (1u << 2);
    p->wcnSwPinsWin.wr32(0x0u, g18New);

    const uint32_t g19Old = p->wcnSwPinsWin.rd32(0x1000u);
    const uint32_t g19New = (g19Old & ~((0xfu << 2) | (1u << 9))) | (1u << 2);
    p->wcnSwPinsWin.wr32(0x1000u, g19New);

    const uint32_t g202Old = p->wlanHostSolWin.rd32(0x0u);
    p->wlanHostSolWin.wr32(0x4u, 0x0u); /* output-low before OE */
    const uint32_t g202New = (g202Old & ~((1u << 12) | 0x3ffu)) | 0x241u;
    p->wlanHostSolWin.wr32(0x0u, g202New);

    const uint32_t g104Old = p->pciePinsWin.rd32(0x2000u);
    const uint32_t g104New = (g104Old & ~0x3ffu) | 0x3u;
    p->pciePinsWin.wr32(0x2000u, g104New);

    printf("ELDEN-WIFI-P1: tlmm_wcn g18=%08x->%08x g19=%08x->%08x g202=%08x->%08x g104=%08x->%08x\n",
           g18Old, p->wcnSwPinsWin.rd32(0x0u),
           g19Old, p->wcnSwPinsWin.rd32(0x1000u),
           g202Old, p->wlanHostSolWin.rd32(0x0u),
           g104Old, p->pciePinsWin.rd32(0x2000u));
    __atomic_store_n(&p->sleepClkState, 2u, __ATOMIC_RELEASE);
}

/* ---------------- WCN Shared Power Callbacks ---------------- */

uint32_t dbRd(void *ctx, uint32_t reg) { return static_cast<MmioWin *>(ctx)->rd32(reg); }
uint32_t rscRd(void *ctx, uint32_t reg) { return static_cast<WifiPlatform *>(ctx)->rsc.rd32(reg); }
void rscWr(void *ctx, uint32_t reg, uint32_t v) { static_cast<WifiPlatform *>(ctx)->rsc.wr32(reg, v); }
uint32_t aossRd(void *ctx, uint32_t reg) { return static_cast<WifiPlatform *>(ctx)->aoss.rd32(reg); }
void aossWr(void *ctx, uint32_t reg, uint32_t v) { static_cast<WifiPlatform *>(ctx)->aoss.wr32(reg, v); }
uint32_t ipccRd(void *ctx, uint32_t reg) { return static_cast<WifiPlatform *>(ctx)->ipcc.rd32(reg); }
void ipccWr(void *ctx, uint32_t reg, uint32_t v) { static_cast<WifiPlatform *>(ctx)->ipcc.wr32(reg, v); }

int wcnPreflight(void *ctx)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (p->spmiCore.rd32(0u) != ELDEN_ADC_SPMI_VERSION ||
        (p->spmiCore.rd32(4u) & 0x7ffu) != ELDEN_ADC_SPMI_APIDS)
        return -95;
    MmioWin dbWin;
    if (!dbWin.map(0x81c60000ull, 0x20000u)) return -12;
    Sm8750RpmhIo reader = { &dbWin, dbRd, nullptr, nullptr };
    int rc = Sm8750CmdDbCopy(&reader, &p->cmdDb);
    if (rc) return rc;
    for (unsigned i = 0; i < EldenWcnRailCount; ++i) {
        rc = Sm8750CmdDbVrm(&p->cmdDb, elden_wcn_rail_specs[i].resource, &p->wcnVrm[i]);
        if (rc) return rc;
    }
    bool qmpLocked = false;
    for (unsigned i = 0; i < 300u; ++i) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_aoss_qmp_owner, &expected, kAossWifiOwner,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            qmpLocked = true;
            break;
        }
        IOSleep(10);
    }
    if (!qmpLocked) {
        printf("ELDEN-WIFI-P1: wcnPreflight qmp lock timeout owner=%08x\n",
               __atomic_load_n(&sm8750_aoss_qmp_owner, __ATOMIC_ACQUIRE));
        return -16;
    }
    uint32_t off = p->aoss.rd32(0x38u), sz = p->aoss.rd32(0x34u);
    uint32_t magic = p->aoss.rd32(0u), ver = p->aoss.rd32(4u);
    uint32_t pending = (off <= 0x3fcu && !(off & 3u)) ? p->aoss.rd32(off) : 1u;
    __atomic_store_n(&sm8750_aoss_qmp_owner, 0u, __ATOMIC_RELEASE);
    if (magic != Sm8750AossQmpMagic || ver != 1u ||
        (off & 3u) || off < 0x3cu || sz < 68u || off > 0x400u || sz > 0x400u - off ||
        pending != 0u) {
        printf("ELDEN-WIFI-P1: wcnPreflight aoss bad magic=%08x ver=%u off=%x sz=%x pend=%x\n",
               magic, ver, off, sz, pending);
        return -71;
    }
    return 0;
}

int wcnRailRead(void *ctx, EldenWcnRail rail, EldenWcnRailState *out)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (rail >= EldenWcnRailCount || !out) return -22;
    int owner = -1;
    int apid = spmiFindPpid(p, elden_wcn_rail_specs[rail].ppid, &owner);
    if (apid < 0) {
        printf("ELDEN-WIFI-P1: wcnRailRead rail=%u ppid=%03x find rc=%d\n",
               (unsigned)rail, elden_wcn_rail_specs[rail].ppid, apid);
        return apid;
    }
    static const uint8_t regs[5] = { 0x08u, 0x46u, 0x45u, 0x40u, 0x41u };
    uint8_t vals[5] = {};
    for (unsigned i = 0; i < 5u; ++i) {
        int rc = spmiObsRead8(p, apid, regs[i], &vals[i]);
        if (rc) {
            printf("ELDEN-WIFI-P1: wcnRailRead rail=%u apid=%d reg=%02x rc=%d\n",
                   (unsigned)rail, apid, regs[i], rc);
            return rc;
        }
    }
    *out = { (uint16_t)(vals[3] | ((uint16_t)vals[4] << 8)), vals[0], vals[1], vals[2] };
    return 0;
}

int rpmhWriteActiveRetry(WifiPlatform *p, const Sm8750RpmhCmd *cmds, unsigned count,
                         uint32_t waitMask, Sm8750RpmhResult *out)
{
    int rc = 0;
    for (unsigned tries = 0; tries < 10u; ++tries) {
        rc = Sm8750RpmhWriteActive(&p->rpmhIo, cmds, count, waitMask, out);
        if (rc != Sm8750RpmhBusy || out->step >= Sm8750RpmhStepProgram)
            return rc;
        IOSleep(50);
    }
    return rc;
}

int wcnRailVote(void *ctx, EldenWcnRail rail, uint16_t mv, uint8_t mode, bool enable)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (p->rscUncertain || rail >= EldenWcnRailCount || !enable || mode != 7u ||
        mv < elden_wcn_rail_specs[rail].minimum || mv > elden_wcn_rail_specs[rail].maximum)
        return -71;
    uint32_t base = p->wcnVrm[rail];
    const Sm8750RpmhCmd cmds[3] = { {base, mv}, {base + 8u, mode}, {base + 4u, 1u} };
    Sm8750RpmhResult res = {};
    int rc = rpmhWriteActiveRetry(p, cmds, 3u, 7u, &res);
    if (rc) {
        printf("ELDEN-WIFI-P1: wcnRailVote rail=%u mv=%u rc=%d step=%u tcs=%u busy=%x hw=%08x cfg=%08x owner=%08x\n",
               (unsigned)rail, mv, rc, res.step, res.tcs, res.busy, res.hardware, res.config, Sm8750RpmhDrv2Owner());
        if (res.step >= Sm8750RpmhStepProgram) p->rscUncertain = true;
    }
    return rc;
}

int wcnQmpSend(void *ctx, const char *text)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (p->aossUncertain) return -71;
    bool locked = false;
    for (unsigned i = 0; i < 300u; ++i) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_aoss_qmp_owner, &expected, kAossWifiOwner,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            locked = true;
            break;
        }
        IOSleep(10);
    }
    if (!locked) {
        printf("ELDEN-WIFI-P1: wcnQmpSend lock timeout owner=%08x\n",
               __atomic_load_n(&sm8750_aoss_qmp_owner, __ATOMIC_ACQUIRE));
        return -16;
    }
    int rc = Sm8750AossQmpSend(&p->qmp, text);
    if (rc) {
        printf("ELDEN-WIFI-P1: wcnQmpSend rc=%d step=%u reg=%x val=%08x exp=%08x text=%s\n",
               rc, p->qmp.step, p->qmp.reg, p->qmp.value, p->qmp.expect, text);
        p->aossUncertain = true;
        __atomic_store_n(&sm8750_aoss_qmp_owner, 0u, __ATOMIC_RELEASE);
        return rc;
    }
    printf("ELDEN-WIFI-P2: qmp %s\n", text);
    __atomic_store_n(&sm8750_aoss_qmp_owner, 0u, __ATOMIC_RELEASE);
    return 0;
}

int spmiFindUniqueEe0(const WifiPlatform *p, unsigned ppid)
{
    uint32_t ver = p->spmiCore.rd32(0u);
    uint32_t cnt = p->spmiCore.rd32(4u) & 0x7ffu;
    if (ver != ELDEN_ADC_SPMI_VERSION || cnt != ELDEN_ADC_SPMI_APIDS) return -95;
    int found = -19;
    unsigned ee0Matches = 0;
    for (unsigned i = 0; i < cnt; ++i) {
        uint32_t row = p->spmiCore.rd32(0x2000u + 4u * i);
        if (!row || ((row >> 8) & 0xfffu) != ppid) continue;
        if ((p->spmiOwner.rd32(4u * i) & 7u) == 0u) {
            found = (int)i;
            ++ee0Matches;
        }
    }
    return (found >= 0 && ee0Matches == 1u) ? found : -1;
}

int wcnBtGet(void *ctx, bool *high)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    int owner = -1;
    int apid = (p->btApid >= 0) ? p->btApid : spmiFindPpid(p, ELDEN_BT_ENABLE_PPID, &owner);
    if (apid < 0) return apid;
    static const uint8_t regs[8] = { 0x04u, 0x05u, 0x40u, 0x41u, 0x42u, 0x44u, 0x45u, 0x46u };
    uint8_t r[8] = {};
    for (unsigned i = 0; i < 8u; ++i) {
        int rc = spmiObsRead8(p, apid, regs[i], &r[i]);
        if (rc) return rc;
    }
    if (r[0] != 0x10u || r[1] < 0x10u || r[1] > 0x13u) return -95;
    *high = (r[7] & 0x80u) && ((r[2] & 3u) == 1u) && ((r[5] & 0x80u) != 0u);
    return 0;
}

int wcnBtSet(void *ctx, bool high)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (p->spmiUncertain) return -71;
    if (p->btApid < 0) {
        int apid = spmiFindUniqueEe0(p, ELDEN_BT_ENABLE_PPID);
        if (apid < 0) return apid;
        if (!p->btChanWin.map(0x0c500000ull + (uint64_t)(unsigned)apid * 0x1000ull, 0x1000u))
            return -12;
        p->btApid = apid;
    }
    if ((p->spmiOwner.rd32(4u * (unsigned)p->btApid) & 7u) != 0u) return -1;
    static const uint8_t regs8[8] = { 0x04u, 0x05u, 0x40u, 0x41u, 0x42u, 0x44u, 0x45u, 0x46u };
    uint8_t before[8] = {};
    for (unsigned i = 0; i < 8u; ++i) {
        int rc = spmiObsRead8(p, p->btApid, regs8[i], &before[i]);
        if (rc) return rc;
    }
    if (before[0] != 0x10u || before[1] < 0x10u || before[1] > 0x13u) return -95;
    const uint8_t wrRegs[6] = { 0x42u, 0x41u, 0x45u, 0x44u, 0x40u, 0x46u };
    const uint8_t wrVals[6] = {
        (uint8_t)((before[4] & ~7u) | 5u),
        (uint8_t)((before[3] & ~7u) | 1u),
        (uint8_t)(before[6] & ~0x30u),
        (uint8_t)((before[5] & ~0x8fu) | (high ? 0x80u : 0u)),
        (uint8_t)((before[2] & ~3u) | 1u),
        (uint8_t)(before[7] | 0x80u),
    };
    for (unsigned i = 0; i < 6u; ++i) {
        int rc = spmiChanWrite8(p, &p->btChanWin, p->btApid, wrRegs[i], wrVals[i]);
        if (rc) return rc;
    }
    uint8_t after[8] = {};
    for (unsigned i = 0; i < 8u; ++i) {
        int rc = spmiObsRead8(p, p->btApid, regs8[i], &after[i]);
        if (rc) return rc;
    }
    if ((after[2] & 3u) != 1u || (after[3] & 7u) != 1u || (after[4] & 7u) != 5u ||
        (after[5] & 0x0fu) != 0u || (after[6] & 0x30u) != 0u || (after[7] & 0x80u) == 0u ||
        ((after[5] & 0x80u) != 0u) != high) {
        p->spmiUncertain = true;
        return -71;
    }
    return 0;
}

int wcnWlanGet(void *ctx, bool *high)
{
    uint32_t v = static_cast<WifiPlatform *>(ctx)->wlanGpioWin.rd32(4u);
    if (v == 0xffffffffu) return -5;
    *high = (v & 1u) != 0u;
    return 0;
}

int wcnParents(void *ctx, uint32_t *mainHz, uint32_t *evenHz)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    uint32_t mode = p->gcc.rd32(0u), op = p->gcc.rd32(4u), l = p->gcc.rd32(0x10u);
    uint32_t alpha = p->gcc.rd32(0x14u), user = p->gcc.rd32(0x18u);
    if (mode != p->gcc.rd32(0u) || op != p->gcc.rd32(4u) || l != p->gcc.rd32(0x10u) ||
        alpha != p->gcc.rd32(0x14u) || user != p->gcc.rd32(0x18u)) {
        printf("ELDEN-WIFI-P1: wcnParents unstable mode=%08x op=%08x l=%08x alpha=%08x user=%08x\n",
               mode, op, l, alpha, user);
        return -16;
    }
    int prc = elden_wcn_parent_decode(mode, op, l, alpha, user, mainHz, evenHz);
    if (prc)
        printf("ELDEN-WIFI-P1: wcnParents decode rc=%d mode=%08x op=%08x l=%08x alpha=%08x user=%08x\n",
               prc, mode, op, l, alpha, user);
    return prc;
}

int wlanGpioRd(void *ctx, unsigned off, uint32_t *v)
{
    if (off != 0u && off != 4u && off != 8u) return -22;
    *v = static_cast<WifiPlatform *>(ctx)->wlanGpioWin.rd32(off);
    return (*v == 0xffffffffu) ? -5 : 0;
}

int wlanGpioWr(void *ctx, unsigned off, uint32_t v)
{
    if (off != 0u && off != 4u) return -22;
    auto *p = static_cast<WifiPlatform *>(ctx);
    p->wlanGpioWin.wr32(off, v);
    uint32_t actual = p->wlanGpioWin.rd32(off);
    return (actual == 0xffffffffu) ? -5 : (((actual ^ v) & (off == 4u ? 2u : 0x3ffu)) ? -71 : 0);
}

int wlanGpioSetCb(void *ctx, bool high)
{
    return elden_wlan_gpio_set(&static_cast<WifiPlatform *>(ctx)->wlanGpio, high);
}

WifiPlatform *ensureWcnPlatform(void)
{
    for (;;) {
        uint32_t st = __atomic_load_n(&gWcnInitState, __ATOMIC_ACQUIRE);
        if (st == 2u) return gPlat;
        if (st == 3u) return nullptr;
        if (st == 0u) {
            uint32_t expected = 0u;
            if (__atomic_compare_exchange_n(&gWcnInitState, &expected, 1u,
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                auto *p = new WifiPlatform;
                if (!p || !p->mapWcnBase()) {
                    if (p) delete p;
                    __atomic_store_n(&gWcnInitState, 3u, __ATOMIC_RELEASE);
                    return nullptr;
                }
                p->rpmhIo = { p, rscRd, rscWr, delayUs };
                p->aossIo = { p, aossRd, aossWr, delayUs };
                p->ipccIo = { p, ipccRd, ipccWr, delayUs };
                Sm8750AossQmpInit(&p->qmp, &p->aossIo, 0x400u, &p->ipccIo);
                p->wlanGpio = { p, wlanGpioRd, wlanGpioWr, delayUs, false, false };
                p->wcnShared.supply.io = { p, wcnPreflight, wcnRailRead, wcnRailVote, wcnQmpSend,
                                           wcnBtSet, wcnBtGet, wcnWlanGet, wcnParents, nowUs, delayUs };
                p->wcnShared.wlan_set = wlanGpioSetCb;
                {
                    uint32_t wifiDiag = 0;
                    PE_parse_boot_argn("log-wifi", &wifiDiag, sizeof(wifiDiag));
                    p->logVerbose = (wifiDiag != 0u);
                }
                gPlat = p;
                __atomic_store_n(&gWcnInitState, 2u, __ATOMIC_RELEASE);
                return p;
            }
        }
        IOSleep(10);
    }
}

/* ---------------- PCIe0 Root Power + Root/Endpoint/Config/MSI Callbacks ---------------- */

int readRootRail(WifiPlatform *p, unsigned idx, EldenPcieRail *out)
{
    static const unsigned kPpid[2] = { 0x5c1u, 0x6c3u };
    static const uint8_t kRegs[7] = { 0x04u, 0x05u, 0x08u, 0x40u, 0x41u, 0x45u, 0x46u };
    if (idx >= 2u || p->spmiUncertain) return -71;
    int owner = -1;
    int apid = spmiFindPpid(p, kPpid[idx], &owner);
    if (apid < 0) return apid;
    uint8_t vals[7] = {};
    for (unsigned n = 0; n < 7u; ++n) {
        int rc = spmiObsRead8(p, apid, kRegs[n], &vals[n]);
        if (rc) return rc;
    }
    *out = { (uint16_t)(vals[3] | ((uint16_t)vals[4] << 8)), vals[0], vals[1], vals[2], vals[6], vals[5] };
    return 0;
}

int preparePcieRootPower(WifiPlatform *p, unsigned maxGen)
{
    EldenPcieRail before[2] = {};
    for (unsigned i = 0; i < 2u; ++i) {
        int rc = readRootRail(p, i, &before[i]);
        if (rc) return rc;
    }
    EldenPciePowerPlan plan = {};
    int rc = elden_pcie_power_plan(&p->cmdDb, before, nullptr, maxGen, EldenPciePowerMinimum, &plan);
    if (rc) return rc;
    Sm8750RpmhResult res = {};
    rc = rpmhWriteActiveRetry(p, plan.commands, plan.count, plan.wait_mask, &res);
    if (rc) {
        printf("ELDEN-WIFI-P1: preparePcieRootPower rpmh rc=%d step=%u tcs=%u busy=%x hw=%08x cfg=%08x\n",
               rc, res.step, res.tcs, res.busy, res.hardware, res.config);
        if (res.step >= Sm8750RpmhStepProgram) p->rscUncertain = true;
        return rc;
    }
    for (unsigned i = 0; i < 2u; ++i) {
        EldenPcieRail after = {};
        rc = readRootRail(p, i, &after);
        if (!rc && (after.type != 4u || after.subtype != 0xadu || !(after.status & 0x80u) ||
                    !(after.enable & 0x80u) || (after.mode & 7u) != 7u || after.mode == 0xeeu ||
                    after.mv < plan.rail_mv[i] || after.mv > (i ? 1256u : 920u)))
            rc = -19;
        if (rc) return rc;
    }
    p->pciePwrPlan = plan;
    p->pcieMxAddr = plan.commands[0].addr;
    p->pcieCxAddr = plan.commands[1].addr;
    p->pcieSn4Addr = plan.commands[8].addr;
    p->pcieSh1Addr = plan.commands[9].addr;
    p->pcieActiveMxIdx = plan.mx_index;
    p->pcieActiveCxIdx = plan.cx_index;
    p->pcieActiveSn4 = plan.sn4_applied;
    p->pcieFloorCur = 2u;
    {
        /* Resolve minimum operational active corner (LOW_SVS = 0x40, strictly above 0x10 retention). */
        Sm8750RpmhArc mxArc = {}, cxArc = {};
        unsigned mxCnt = 0, cxCnt = 0;
        uint32_t lowMx = plan.mx_index, lowCx = plan.cx_index;
        if (Sm8750CmdDbArc(&p->cmdDb, "mx.lvl", &mxArc.addr, mxArc.vlvl, &mxCnt) == 0 && mxCnt >= 2u) {
            mxArc.count = (uint8_t)mxCnt; mxArc.present = 1u;
            (void)Sm8750RpmhArcLevel(&mxArc, Sm8750RpmhLowSvs, &lowMx);
        }
        if (Sm8750CmdDbArc(&p->cmdDb, "cx.lvl", &cxArc.addr, cxArc.vlvl, &cxCnt) == 0 && cxCnt >= 2u) {
            cxArc.count = (uint8_t)cxCnt; cxArc.present = 1u;
            (void)Sm8750RpmhArcLevel(&cxArc, Sm8750RpmhLowSvs, &lowCx);
        }
        p->pcieLowMxIdx = lowMx;
        p->pcieLowCxIdx = lowCx;
    }
    p->rootPowerReady = true;
    printf("ELDEN-WIFI-P1: pcie pwr gen=%u mx=%u(%u)/low=%u cx=%u(%u)/low=%u sn4=%u(min=%u) rails=%u/%umV\n",
           maxGen, plan.mx_index, plan.mx_level, p->pcieLowMxIdx,
           plan.cx_index, plan.cx_level, p->pcieLowCxIdx,
           plan.sn4_applied, plan.sn4_minimum, plan.rail_mv[0], plan.rail_mv[1]);
    return 0;
}

int setPcieRpmhFloor(WifiPlatform *p, unsigned level)
{
    if (!p || !p->rootPowerReady || p->rscUncertain ||
        !p->pcieSn4Addr || !p->pcieSh1Addr)
        return -19;
    if (level > 2u) return -22;
    if (level == p->pcieFloorCur) return 0;

    /* UFS 4.0 (ufs@1d84000) runs at 403 MHz requiring VDD_CX=NOM (0x100) on DRV-2 while active;
     * keep cx.lvl/mx.lvl at active NOM here and relax only PCIe0's SN4/SH1 interconnect votes.
     * Full cx/mx collapse belongs in APSS RSC SLEEP_TCS when UFS is in Hibern8 + APSS in SS3. */
    Sm8750RpmhCmd cmds[2] = {};
    uint32_t sn4Val = 0, sh1Val = 0;
    if (level == 2u) {
        sn4Val = p->pcieActiveSn4;
        sh1Val = 1u;
        cmds[0] = { p->pcieSn4Addr, Sm8750BcmCommand(1, 1, sn4Val, sn4Val) };
        cmds[1] = { p->pcieSh1Addr, Sm8750BcmCommand(1, 1, 0u, 1u) };
    } else if (level == 1u) {
        sn4Val = 1u;
        sh1Val = 1u;
        cmds[0] = { p->pcieSn4Addr, Sm8750BcmCommand(1, 1, 1u, 1u) };
        cmds[1] = { p->pcieSh1Addr, Sm8750BcmCommand(1, 1, 0u, 1u) };
    } else {
        sn4Val = 0u;
        sh1Val = 0u;
        cmds[0] = { p->pcieSn4Addr, Sm8750BcmCommand(1, 0, 0u, 0u) };
        cmds[1] = { p->pcieSh1Addr, Sm8750BcmCommand(1, 0, 0u, 0u) };
    }
    Sm8750RpmhResult res = {};
    const int rc = rpmhWriteActiveRetry(p, cmds, 2u, 0x3u, &res);
    const unsigned prev = p->pcieFloorCur;
    if (rc == 0) {
        p->pcieFloorCur = level;
    } else if (res.step >= Sm8750RpmhStepProgram) {
        p->rscUncertain = true;
    }
    printf("ELDEN-WIFI-PM: floor=%u->%u rc=%d sn4=%u sh1=%u\n",
           prev, level, rc, sn4Val, sh1Val);
    return rc;
}

int pcieAdmit(void *ctx, uint64_t epoch)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (epoch) {
        if (epoch != p->wlanEpoch || !p->rootPowerReady) return -11;
        return elden_wcn_shared_check(&p->wcnShared, EldenWcnWlan, epoch);
    }
    uint32_t io = p->wlanGpioWin.rd32(4u);
    return (io == 0xffffffffu) ? -5 : ((io & 1u) ? -16 : 0);
}

int pciePinRd(void *ctx, unsigned off, uint32_t *v) { return static_cast<WifiPlatform *>(ctx)->pciePinsWin.rd32Checked(off, v); }
int pciePinWr(void *ctx, unsigned off, uint32_t v) { return static_cast<WifiPlatform *>(ctx)->pciePinsWin.wr32Checked(off, v); }
int pciePinsCb(void *ctx, bool high) { return elden_pcie_pins_set(&static_cast<WifiPlatform *>(ctx)->pciePins, high); }

int pciePowerUpCb(void *ctx, unsigned maxGen, uint64_t *outEpoch)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    prepareSleepClockAndWcnPins(p);
    const uint64_t epoch = 1ull;
    int rc = 0;
    for (unsigned attempt = 0; attempt < 10u; ++attempt) {
        rc = elden_wcn_shared_acquire(&p->wcnShared, EldenWcnWlan, epoch);
        if (!rc) break;
        bool bt = false, wlan = false;
        int btRc = wcnBtGet(p, &bt), wlRc = wcnWlanGet(p, &wlan);
        printf("ELDEN-WIFI-P1: wcn_shared_acquire try=%u rc=%d qmp=%u votes=%u held=%u spmi=%u aoss=%08x drv2=%08x bt=%d(%d) wl=%d(%d)\n",
               attempt, rc, p->wcnShared.supply.qmp_messages, p->wcnShared.supply.rail_votes,
               p->wcnShared.held ? 1u : 0u, elden_spmi_transaction_state(),
               __atomic_load_n(&sm8750_aoss_qmp_owner, __ATOMIC_ACQUIRE), Sm8750RpmhDrv2Owner(),
               bt ? 1 : 0, btRc, wlan ? 1 : 0, wlRc);
        for (unsigned i = 0; i < EldenWcnRailCount; ++i) {
            const auto &s = p->wcnShared.supply.before[i];
            const auto &r = elden_wcn_rail_specs[i];
            printf("ELDEN-WIFI-P1:   rail[%u] %s mv=%u(max=%u) st=%02x en=%02x mode=%02x\n",
                   i, r.resource, s.mv, r.maximum, s.status, s.enable, s.mode);
        }
        if (rc == EldenWcnPowerAgain && !p->wcnShared.held && !p->wcnShared.supply.quarantined &&
            p->wcnShared.state[EldenWcnWlan] == EldenWcnLeaseOff) {
            IOSleep(50);
            continue;
        }
        if (rc != EldenWcnPowerIdentity || p->wcnShared.prepared || p->wcnShared.held)
            return rc;
        IOSleep(200);
    }
    if (rc) return rc;
    p->wlanEpoch = epoch;
    *outEpoch = epoch;
    rc = preparePcieRootPower(p, maxGen);
    if (rc) printf("ELDEN-WIFI-P1: preparePcieRootPower rc=%d\n", rc);
    return rc;
}

int pcieGccGateCb(void *, bool take)
{
    if (!take) {
        uint32_t expected = kGccPcieOwner;
        return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -71;
    }
    for (unsigned n = 0; n < 100u; ++n) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kGccPcieOwner, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return 0;
        IODelay(1);
    }
    return -16;
}

int pcieRdCb(void *ctx, unsigned w, uint32_t off, uint32_t *v)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    return (w < EldenPcieWindowCount) ? p->pcieWin[w].rd32Checked(off, v) : -22;
}

int pcieWrCb(void *ctx, unsigned w, uint32_t off, uint32_t v)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    return (w < EldenPcieWindowCount) ? p->pcieWin[w].wr32Checked(off, v) : -22;
}

int epMapBar0Cb(void *ctx, uint64_t addr, uint32_t bytes)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (addr < 0x40300000ull || addr >= 0x44000000ull || !bytes || bytes > 0x44000000ull - addr ||
        (addr & 0xfffu) || (bytes & 0xfffu))
        return -22;
    return p->bar0Win.map(addr, bytes) ? 0 : -12;
}
int epRdBar0Cb(void *ctx, uint32_t off, uint32_t *v) { return static_cast<WifiPlatform *>(ctx)->bar0Win.rd32Checked(off, v); }
int epWrBar0Cb(void *ctx, uint32_t off, uint32_t v) { return static_cast<WifiPlatform *>(ctx)->bar0Win.wr32Checked(off, v); }

int cfgAdmitCb(void *ctx, bool)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    return (p && p->endpointConfirmed && p->pcieRoot.clocks_ready && p->pcieRoot.perst_high && p->bar0Win.va) ? 0 : -19;
}
int cfgRdCb(void *ctx, uint32_t off, uint32_t *v) { return static_cast<WifiPlatform *>(ctx)->pcieWin[EldenPcieConfig].rd32Checked(off, v); }
int cfgWrCb(void *ctx, uint32_t off, uint32_t v) { return static_cast<WifiPlatform *>(ctx)->pcieWin[EldenPcieConfig].wr32Checked(off, v); }
int cfgMasterRefused(void *) { return -95; } /* Phase 1 keeps BM=0 */
int cfgMasterAllowed(void *ctx)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    return (p && p->runtimeMode && p->endpointConfirmed && p->smmuReady && p->arenaReady && p->msiReady) ? 0 : -11;
}

int msiAdmitCb(void *ctx)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    return (p && p->endpointConfirmed && p->smmuReady && p->arenaReady) ? 0 : -11;
}
int msiQuiescedCb(void *ctx)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    uint32_t id = 0, cmd = 0;
    int rc = elden_pcie_cfg_read(&p->pcieCfg, 0, 4, &id, true);
    if (rc || id != 0x110e17cbu) return rc ? rc : -19;
    rc = elden_pcie_cfg_read(&p->pcieCfg, 4, 2, &cmd, true);
    return rc ? rc : (((cmd & 7u) == 2u) ? 0 : -16);
}
int msiDbiRdCb(void *ctx, uint32_t off, uint32_t *v) { return static_cast<WifiPlatform *>(ctx)->pcieWin[EldenPcieDbi].rd32Checked(off, v); }
int msiDbiWrCb(void *ctx, uint32_t off, uint32_t v) { return static_cast<WifiPlatform *>(ctx)->pcieWin[EldenPcieDbi].wr32Checked(off, v); }
int msiAttachCb(void *, uint32_t id, void (*fn)(void *), void *cookie, uint32_t *flags, uint64_t *router)
{
    if (!armcpu_spi_attach || id != EldenMsiIntid) return -95;
    return (int)armcpu_spi_attach(id, false, fn, cookie, flags, router);
}
int msiMaskCb(void *, uint32_t id, bool mask)
{
    if (!armcpu_spi_mask || id != EldenMsiIntid) return -95;
    return (int)armcpu_spi_mask(id, mask);
}
void msiWakeCb(void *ctx)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    __atomic_store_n(&p->msiWakeToken, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&p->msiWaiting, __ATOMIC_SEQ_CST))
        thread_wakeup((event_t)&p->msiWakeToken);
}

/* Round 24C4: PCIe0 Global / Root Port PME ISR (GIC SPI 140 = INTID 172) with storm guard.
 * IMPORTANT: PARF_INT_ALL_MASK (0x22c) bits 22..30 gate PARF_INT_MSI_DEV_0_7! Never clear 0x22c
 * or touch bits 22..31 in PARF_INT_ALL_CLEAR (0x228). */
void pcieGlobalIsr(void *ctx)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (!p) return;
    uint32_t parfSt = 0, rtSta = 0;
    const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;
    if (p->pcieWin[EldenPcieParf].va) {
        parfSt = p->pcieWin[EldenPcieParf].rd32(0x224u);
        if (parfSt & 0x00010000u) {
            /* Round 24F: One-shot mask BIT(16) in PARF_INT_ALL_MASK (keeping bits 22..30 MSI intact)
             * because PM_PME is level-sensitive while EP remains in D3hot until host resumes Wi-Fi. */
            const uint32_t msk = p->pcieWin[EldenPcieParf].rd32(0x22cu);
            p->pcieWin[EldenPcieParf].wr32(0x22cu, msk & ~0x00010000u);
        }
    }
    /* Clear Root Port PME_Status FIRST, then PARF_INT_ALL_CLEAR (never touch bits 22..31). */
    if (p->pcieWin[EldenPcieDbi].va) {
        rtSta = p->pcieWin[EldenPcieDbi].rd32(rcCapOff + 0x20u);
        if (rtSta & 0x00010000u) p->pcieWin[EldenPcieDbi].wr32(rcCapOff + 0x20u, 0x00010000u);
    }
    if (p->pcieWin[EldenPcieParf].va && (parfSt & 0x003fffffu)) {
        p->pcieWin[EldenPcieParf].wr32(0x228u, parfSt & 0x003fffffu);
    }
    __atomic_store_n(&p->lastGlobalParf, parfSt, __ATOMIC_RELAXED);
    __atomic_store_n(&p->lastGlobalRtsta, rtSta, __ATOMIC_RELAXED);
    const uint32_t c = __atomic_add_fetch(&p->pcieGlobalIrqCount, 1u, __ATOMIC_RELAXED);
    if (c >= 64u) {
        if (armcpu_spi_mask) (void)armcpu_spi_mask(172u, true);
        __atomic_store_n(&p->pcieGlobalStorm, 1u, __ATOMIC_RELEASE);
    }
    msiWakeCb(p);
}

/* Round 24C4: Sideband PCIE0_WAKE# (GPIO 104, active-low) ISR on shared TLMM summary INTID 240. */
void pcieWakeGpioIsr(void *ctx)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (!p || !p->pciePinsWin.va) return;
    if (p->pciePinsWin.rd32(0x200cu) & 1u) {
        p->pciePinsWin.wr32(0x200cu, 0u);
        __atomic_add_fetch(&p->g104IrqCount, 1u, __ATOMIC_RELAXED);
        msiWakeCb(p);
    }
}

/* Round 39: PDC Pin 131 -> GIC SPI 718 = INTID 750 (GPIO 103 PCIE0_CLKREQ#, PDC falling -> GIC rising edge). */
void pcieClkreqWakeIsr(void *ctx)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (!p) return;
    __atomic_add_fetch(&p->g103WakeIrqCount, 1u, __ATOMIC_RELAXED);
    msiWakeCb(p);
}

/* Round 39: PDC Pin 132 -> GIC SPI 719 = INTID 751 (GPIO 104 PCIE0_WAKE#, PDC falling -> GIC rising edge). */
void pcieWakePinIsr(void *ctx)
{
    auto *p = static_cast<WifiPlatform *>(ctx);
    if (!p) return;
    __atomic_add_fetch(&p->g104WakeIrqCount, 1u, __ATOMIC_RELAXED);
    msiWakeCb(p);
}

uint32_t findPcieStdCap(const MmioWin &win, uint8_t wantId)
{
    uint32_t cap = 0;
    if (win.rd32Checked(0x34u, &cap) != 0) return 0u;
    cap &= 0xfcu;
    for (unsigned step = 0; step < 32u && cap >= 0x40u && cap <= 0xfcu; ++step) {
        uint32_t hdr = 0;
        if (win.rd32Checked(cap, &hdr) != 0 || hdr == 0xffffffffu) break;
        if ((hdr & 0xffu) == wantId) return cap;
        cap = (hdr >> 8) & 0xfcu;
    }
    return 0u;
}

void preparePciePmeBeforeSuspend(WifiPlatform *p)
{
    if (!p || !p->endpointConfirmed) return;
    const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;
    if (!p->epPmCap) p->epPmCap = findPcieStdCap(p->pcieWin[EldenPcieConfig], 0x01u);

    uint32_t epPmcsr = 0, rcRtCtl = 0;
    /* Phase A (link still in D0, BEFORE MHI M3 / D3hot): enable EP PMCSR.PME_En + RC PMEIE,
     * while keeping PARF BIT(16) MASKED so pre-sleep stray packets during d3delay cannot disarm it. */
    if (p->epPmCap && p->pcieWin[EldenPcieConfig].rd32Checked(p->epPmCap + 4u, &epPmcsr) == 0) {
        (void)p->pcieWin[EldenPcieConfig].wr32Checked(p->epPmCap + 4u, (epPmcsr & 0x7fffu) | 0x8100u);
    }
    if (p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x1cu, &rcRtCtl) == 0) {
        (void)p->pcieWin[EldenPcieDbi].wr32Checked(rcCapOff + 0x1cu, (rcRtCtl & 0xffffu) | 0x0008u);
        (void)p->pcieWin[EldenPcieDbi].wr32Checked(rcCapOff + 0x20u, 0x00010000u);
    }
    if (p->pcieWin[EldenPcieParf].va) {
        const uint32_t curMsk = p->pcieWin[EldenPcieParf].rd32(0x22cu);
        if (!p->parfMaskSaved) p->parfMaskSaved = curMsk & ~0x00010000u;
        p->pcieWin[EldenPcieParf].wr32(0x22cu, curMsk & ~0x00010000u);
        p->pcieWin[EldenPcieParf].wr32(0x228u, 0x003fffffu);
    }
}

void disarmPciePmeAndWake(WifiPlatform *p)
{
    if (!p || !p->endpointConfirmed) return;
    const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;
    if (!p->epPmCap) p->epPmCap = findPcieStdCap(p->pcieWin[EldenPcieConfig], 0x01u);

    uint32_t epPmcsr = 0, rcRtSta = 0;
    uint32_t g103In = 9u, g103Cfg = 0u, g104In = 9u, g104St = 0u, parfSt = 0u, parfMsk = 0u;
    if (p->pciePinsWin.va) {
        g103In = p->pciePinsWin.rd32(0x1004u) & 1u;
        g103Cfg = p->pciePinsWin.rd32(0x1008u);
        /* Respect hw/pcie/Pins.h:21,36: NEVER set BIT(0) or touch GPIO 103 CTL; only clear BIT(7). */
        if (g103Cfg & ((1u << 7) | 1u)) {
            p->pciePinsWin.wr32(0x1008u, g103Cfg & ~((1u << 7) | 1u));
        }
        g104In = p->pciePinsWin.rd32(0x2004u) & 1u;
        g104St = p->pciePinsWin.rd32(0x200cu) & 1u;
        p->pciePinsWin.wr32(0x2008u, 0x31au); /* BIT(7)=0, BIT(0)=0 while awake */
        p->pciePinsWin.wr32(0x200cu, 0u);
    }
    __atomic_store_n(&p->g103ArmedInSleep, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&p->g104ArmedInSleep, 0u, __ATOMIC_RELEASE);
    if (p->pcieWin[EldenPcieDbi].va) (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x20u, &rcRtSta);
    if (p->pcieWin[EldenPcieParf].va) {
        parfSt = p->pcieWin[EldenPcieParf].rd32(0x224u);
        parfMsk = p->pcieWin[EldenPcieParf].rd32(0x22cu);
        /* Re-mask BIT(16) while awake (keep bits 22..30 MSI intact) and clear stale BIT(16). */
        if (parfMsk & 0x00010000u)
            p->pcieWin[EldenPcieParf].wr32(0x22cu, parfMsk & ~0x00010000u);
        if (parfSt & 0x00010000u)
            p->pcieWin[EldenPcieParf].wr32(0x228u, 0x00010000u);
    }
    if (p->epPmCap) (void)p->pcieWin[EldenPcieConfig].rd32Checked(p->epPmCap + 4u, &epPmcsr);
    if (rcRtSta & 0x00010000u) (void)p->pcieWin[EldenPcieDbi].wr32Checked(rcCapOff + 0x20u, 0x00010000u);
    if (p->epPmCap && (epPmcsr & 0x8000u)) (void)p->pcieWin[EldenPcieConfig].wr32Checked(p->epPmCap + 4u, epPmcsr);
    printf("ELDEN-WIFI-WAKE: ep_pmcsr=%04x rc_rtsta=%08x parf=%08x(m=%08x) g103=(in=%u,cfg=%03x,irq=%u,busy=%u) g104=(in=%u,st=%u,irq=%u,pdc=%u) glbl=%u(st=%u,p=%08x,r=%08x) msi=%u\n",
           epPmcsr & 0xffffu, rcRtSta, parfSt, parfMsk,
           g103In, g103Cfg & 0xfffu, p->g103WakeIrqCount, p->g103BusyAtSleep,
           g104In, g104St, p->g104IrqCount, p->g104WakeIrqCount,
           p->pcieGlobalIrqCount, p->pcieGlobalStorm, p->lastGlobalParf, p->lastGlobalRtsta,
           p->pcieMsi.irq_count);
}

/* ---------------- SMMU Callbacks ---------------- */

int smmuAdmitCb(void *ctx) { return ctx ? 0 : -22; }
int smmuSelRd32(void *ctx, uint32_t off, uint32_t *v) { return static_cast<WifiPlatform *>(ctx)->smmuWin.rd32Checked(off, v); }
int smmuDomRd32(void *ctx, size_t off, uint32_t *v) { return static_cast<WifiPlatform *>(ctx)->smmuWin.rd32Checked((uint32_t)off, v); }
int smmuDomRd64(void *ctx, size_t off, uint64_t *v) { return static_cast<WifiPlatform *>(ctx)->smmuWin.rd64Checked((uint32_t)off, v); }
int smmuDomWr32(void *ctx, size_t off, uint32_t v) { return static_cast<WifiPlatform *>(ctx)->smmuWin.wr32Checked((uint32_t)off, v); }
int smmuDomWr64(void *ctx, size_t off, uint64_t v) { return static_cast<WifiPlatform *>(ctx)->smmuWin.wr64Checked((uint32_t)off, v); }
int smmuBarrier(void *) { __asm__ volatile("dsb sy\n\tisb" ::: "memory"); return 0; }

/* ---------------- UFS modem_a Callbacks ---------------- */

int ufsFindCb(void *, const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
    return native_ufs_part_find ? native_ufs_part_find(name, lun, first, blocks) : 0;
}
int ufsReadCb(void *, uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
    return native_ufs_part_read ? native_ufs_part_read(lun, lba, blocks, dst) : 0;
}

/* ---------------- Phase 2/3 Peach Runtime Platform & Board Glue ---------------- */

uint64_t rtNowNs(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
uint64_t rtBootNs(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns;
}
uint64_t rtNowMs(void) { return rtNowNs() / 1000000ull; }
void rtSleepMs(unsigned ms) { if (ms) IOSleep(ms); }
void rtBusyDelayUs(unsigned us) { IODelay(us); }
void rtPoll(void)
{
    if (!gPlat) return;
    const uint32_t bits = elden_pcie_msi_pending(&gPlat->pcieMsi);
    if (bits) nw_wifi_irq_pending(bits);
}
void logWifiDiag(WifiPlatform *p, const char *tag, bool stuckProbe)
{
    if (!p) return;
    uint32_t rcLnk = 0, epLnk = 0, dbg0 = 0, pLtssm = 0, pPm = 0;
    uint32_t gfsr = 0, cbFsr = 0, cbFarLo = 0, cbFarHi = 0, cbFsynr0 = 0;
    (void)p->pcieWin[EldenPcieDbi].rd32Checked(0x80u, &rcLnk);
    (void)p->pcieWin[EldenPcieConfig].rd32Checked(0x80u, &epLnk);
    (void)p->pcieWin[EldenPcieDbi].rd32Checked(0x728u, &dbg0);
    (void)p->pcieWin[EldenPcieParf].rd32Checked(0x1b0u, &pLtssm);
    (void)p->pcieWin[EldenPcieParf].rd32Checked(0x20u, &pPm);
    if (p->smmuReady) {
        const uint32_t cb = ELDEN_TOUCH_DMA_CB0_OFFSET + 4096u * p->smmuSel.route.bank;
        (void)p->smmuWin.rd32Checked(0x48u, &gfsr);
        (void)p->smmuWin.rd32Checked(cb + 0x58u, &cbFsr);
        (void)p->smmuWin.rd32Checked(cb + 0x60u, &cbFarLo);
        (void)p->smmuWin.rd32Checked(cb + 0x64u, &cbFarHi);
        (void)p->smmuWin.rd32Checked(cb + 0x68u, &cbFsynr0);
    }
    printf("ELDEN-WIFI-DIAG[%s]: rc=%08x ep=%08x ltssm=%02x parf=%08x pm=%08x smmu=(gfsr=%08x fsr=%08x far=%08x%08x syn=%08x)\n",
           tag, rcLnk, epLnk, dbg0 & 0x3fu, pLtssm, pPm, gfsr, cbFsr, cbFarHi, cbFarLo, cbFsynr0);
    if (stuckProbe && p->bar0Win.va) {
        uint32_t bhiOff = 0, bhiEe = 0, bhiErr = 0, d1 = 0, d2 = 0, d3 = 0, mhiCtl = 0, mhiSt = 0;
        (void)p->bar0Win.rd32Checked(0x28u, &bhiOff);
        (void)p->bar0Win.rd32Checked(0x38u, &mhiCtl);
        (void)p->bar0Win.rd32Checked(0x48u, &mhiSt);
        if (bhiOff && bhiOff <= 0x10000u) {
            (void)p->bar0Win.rd32Checked(bhiOff + 0x28u, &bhiEe);
            (void)p->bar0Win.rd32Checked(bhiOff + 0x30u, &bhiErr);
            (void)p->bar0Win.rd32Checked(bhiOff + 0x34u, &d1);
            (void)p->bar0Win.rd32Checked(bhiOff + 0x38u, &d2);
            (void)p->bar0Win.rd32Checked(bhiOff + 0x3cu, &d3);
        }
        uint32_t oldWin = 0, hp = 0, tp = 0, cookie = 0, rstCause = 0;
        (void)p->bar0Win.rd32Checked(0x3278u, &oldWin);
        (void)p->bar0Win.wr32Checked(0x3004u, 1u); /* PCIE_SOC_WAKE_PCIE_LOCAL_REG */
        IODelay(5000);
        (void)p->bar0Win.wr32Checked(0x3278u, 0x40000037u);
        (void)p->bar0Win.rd32Checked(0x86400u, &hp);
        (void)p->bar0Win.rd32Checked(0x86404u, &tp);
        (void)p->bar0Win.wr32Checked(0x3278u, 0x4000003fu);
        (void)p->bar0Win.rd32Checked(0x80500u, &cookie);
        (void)p->bar0Win.rd32Checked(0x8060cu, &rstCause);
        if (oldWin) (void)p->bar0Win.wr32Checked(0x3278u, oldWin);
        printf("ELDEN-WIFI-STUCK: bhi=(off=%x ee=%x err=%08x dbg=%08x/%08x/%08x) mhi=%08x/%08x wake_ce3=%u/%u cookie=%08x rst=%08x\n",
               bhiOff, bhiEe, bhiErr, d1, d2, d3, mhiCtl, mhiSt, hp, tp, cookie, rstCause);
    }
}

static bool containsSubstr(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle) return false;
    const size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        if (*p == *needle && strncmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

void rtLog(int level, const char *line)
{
    if (!gPlat || !line) return;
    if (strncmp(line, "ELDEN-AWDL-PROBE:", 17) == 0) {
        printf("%s\n", line);
        return;
    }
    static uint32_t stuckProbed = 0;
    if (containsSubstr(line, "stuck: wmi credits") && __atomic_exchange_n(&stuckProbed, 1u, __ATOMIC_ACQ_REL) == 0u) {
        logWifiDiag(gPlat, "stuck", true);
    }
    if (level >= 7 && !gPlat->logVerbose) return;
    if (level >= 6 && !gPlat->logVerbose) {
        static uint32_t healthyRxStats = 0;
        const bool healthyReo = containsSubstr(line, "wifi: rx reo ") &&
                                containsSubstr(line, "err 0 push 0 0 0 0") &&
                                !containsSubstr(line, "=");
        const bool healthyRefill = containsSubstr(line, "wifi: rx rings refill ") &&
                                   containsSubstr(line, "waiting 0 0 0 0; queued 0, dropped 0");
        if ((healthyReo || healthyRefill) && __atomic_fetch_add(&healthyRxStats, 1u, __ATOMIC_RELAXED) >= 4u) {
            return;
        }
    }
    const bool keyOrEapol = containsSubstr(line, "EAPOL") || containsSubstr(line, "set_key");
    if (keyOrEapol) {
        static uint32_t keyLogCount = 0;
        if (__atomic_fetch_add(&keyLogCount, 1u, __ATOMIC_RELAXED) < 512u) {
            printf("ELDEN-WIFI-RT[%d]: %s\n", level, line);
            return;
        }
    }
    const bool rxErrOrStats = containsSubstr(line, "wifi: rx ") &&
                              (containsSubstr(line, "dma") || containsSubstr(line, "reo"));
    if (rxErrOrStats) {
        static uint32_t rxDiagLogCount = 0;
        if (__atomic_fetch_add(&rxDiagLogCount, 1u, __ATOMIC_RELAXED) < 512u) {
            printf("ELDEN-WIFI-RT[%d]: %s\n", level, line);
            return;
        }
    }
    const bool pmImportant = containsSubstr(line, "wow") || containsSubstr(line, "wifi: pm") ||
                             containsSubstr(line, "mac vdev");
    if (pmImportant) {
        static uint32_t pmLogCount = 0;
        if (__atomic_fetch_add(&pmLogCount, 1u, __ATOMIC_RELAXED) < 120u) {
            printf("ELDEN-WIFI-RT[%d]: %s\n", level, line);
            return;
        }
    }
    const uint32_t n = __atomic_fetch_add(&gPlat->rtLogCount, 1u, __ATOMIC_RELAXED);
    if (level <= 4) {
        if (n < 400u) printf("ELDEN-WIFI-RT[%d]: %s\n", level, line);
    } else if (n < 220u) {
        printf("ELDEN-WIFI-RT[%d]: %s\n", level, line);
    }
}
void rtHalt(void)
{
    printf("ELDEN-WIFI-RT: HALT called\n");
    for (;;) IOSleep(1000);
}
void *rtAlloc(size_t n)
{
    uint8_t *raw = static_cast<uint8_t *>(IOMallocData(n + 16u));
    if (!raw) return nullptr;
    *reinterpret_cast<size_t *>(raw) = n + 16u;
    return raw + 16u;
}
void rtFree(void *ptr)
{
    if (!ptr) return;
    uint8_t *raw = static_cast<uint8_t *>(ptr) - 16u;
    IOFreeData(raw, *reinterpret_cast<size_t *>(raw));
}
void *rtDmaAlloc(size_t n, uint64_t *bus)
{
    if (bus) *bus = 0;
    if (!gPlat || !gPlat->dmaLock || !bus) return nullptr;
    void *cpu = nullptr;
    IOLockLock(gPlat->dmaLock);
    int rc = elden_wifi_dma_arena_alloc(&gPlat->dmaArena, gPlat, gPlat->wlanEpoch, n, &cpu, bus);
    IOLockUnlock(gPlat->dmaLock);
    return rc == 0 ? cpu : nullptr;
}
void rtDmaFree(size_t n, void *cpu, uint64_t bus)
{
    if (!gPlat || !gPlat->dmaLock || !cpu) return;
    IOLockLock(gPlat->dmaLock);
    (void)elden_wifi_dma_arena_free(&gPlat->dmaArena, gPlat, gPlat->wlanEpoch, n, cpu, bus);
    IOLockUnlock(gPlat->dmaLock);
}
uint64_t rtDmaMap(void *cpu, size_t n, int dir)
{
    if (!gPlat || !gPlat->dmaLock || !cpu) return 0;
    uint64_t bus = 0;
    IOLockLock(gPlat->dmaLock);
    int rc = elden_wifi_dma_arena_map(&gPlat->dmaArena, gPlat, gPlat->wlanEpoch, cpu, n, dir, &bus);
    IOLockUnlock(gPlat->dmaLock);
    return rc == 0 ? bus : 0;
}
void rtDmaSync(uint64_t, size_t, int)
{
    /* Arena is mapped Normal Non-Cacheable / Write-Combine (PAR=0x44); DSB orders stores before doorbells. */
    __asm__ volatile("dsb sy" ::: "memory");
}
bool rtBoardMac(uint8_t mac[6])
{
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    uint64_t seed = 0;
    if (id && id->getLength() >= sizeof(seed)) memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
    if (!seed) seed = 0x5442333232464301ull;
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8u; ++i) h = (h ^ ((seed >> (8u * i)) & 0xffu)) * 0x100000001b3ull;
    for (unsigned i = 0; i < 6u; ++i) mac[i] = (uint8_t)(h >> (8u * i));
    mac[0] = (uint8_t)((mac[0] & 0xfeu) | 0x02u);
    bool chosenOk = false, wlanOk = false;
    if (chosen) {
        if (!chosen->getProperty("mac-address-wifi0"))
            chosen->setProperty("mac-address-wifi0", mac, 6);
        chosenOk = chosen->getProperty("mac-address-wifi0") != nullptr;
        chosen->release();
    }
    if (IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane)) {
        if (!wlan->getProperty("local-mac-address"))
            wlan->setProperty("local-mac-address", mac, 6);
        wlanOk = wlan->getProperty("local-mac-address") != nullptr;
        wlan->release();
    }
    static uint32_t macLogged = 0;
    if (__atomic_exchange_n(&macLogged, 1u, __ATOMIC_ACQ_REL) == 0u) {
        printf("ELDEN-WIFI-MAC: published %02x:%02x:%02x:%02x:%02x:%02x chosen=%u wlan=%u\n",
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], chosenOk ? 1u : 0u, wlanOk ? 1u : 0u);
    }
    return true;
}
int rtFwGet(const char *path, const uint8_t **data, size_t *size)
{
    if (data) *data = nullptr;
    if (size) *size = 0;
    if (!gPlat || !gPlat->fwLock || !path || !data || !size) return -22;
    const char *base = path;
    for (const char *c = path; *c; ++c) if (*c == '/') base = c + 1;
    IOLockLock(gPlat->fwLock);
    if (!strcmp(base, "wlan_mac.bin")) {
        if (!gPlat->macTextLen) {
            uint8_t m[6] = {};
            rtBoardMac(m);
            gPlat->macTextLen = (size_t)snprintf(gPlat->macText, sizeof(gPlat->macText),
                "address=%02x%02x%02x%02x%02x%02x\n", m[0], m[1], m[2], m[3], m[4], m[5]);
        }
        *data = reinterpret_cast<const uint8_t *>(gPlat->macText);
        *size = gPlat->macTextLen;
        IOLockUnlock(gPlat->fwLock);
        return 0;
    }
    if (!gPlat->modemMounted) {
        IOLockUnlock(gPlat->fwLock);
        return -2;
    }
    int rc = -2;
    for (auto &slot : gPlat->fwSlots) {
        if (strcmp(base, slot.key) != 0) continue;
        if (!slot.tried) {
            slot.tried = true;
            EldenWifiFile f = {};
            if (elden_wifi_file_open(&gPlat->modemFiles, slot.path, &f) == 0 &&
                f.file.size > 0 && f.file.size <= ELDEN_WIFI_FILE_MAX) {
                uint8_t *buf = static_cast<uint8_t *>(IOMallocData(f.file.size));
                if (buf) {
                    int rrc = 0;
                    for (size_t off = 0; off < f.file.size;) {
                        size_t chunk = f.file.size - off;
                        if (chunk > 65536u) chunk = 65536u;
                        rrc = elden_wifi_file_read(&f, off, buf + off, chunk);
                        if (rrc) break;
                        off += chunk;
                    }
                    if (!rrc) {
                        slot.data = buf;
                        slot.size = f.file.size;
                        printf("ELDEN-WIFI-P2: fw %s -> %s (%zuB)\n", base, slot.path, slot.size);
                    } else {
                        IOFreeData(buf, f.file.size);
                        printf("ELDEN-WIFI-P2: fw read %s failed rc=%d\n", slot.path, rrc);
                    }
                }
            } else {
                printf("ELDEN-WIFI-P2: fw open %s failed\n", slot.path);
            }
        }
        if (slot.data && slot.size) {
            *data = slot.data;
            *size = slot.size;
            rc = 0;
        }
        break;
    }
    IOLockUnlock(gPlat->fwLock);
    if (rc != 0) printf("ELDEN-WIFI-P2: fw miss %s rc=%d\n", path, rc);
    return rc;
}
int rtCfgRead(int off, int size, uint32_t *v)
{
    return gPlat ? elden_pcie_cfg_read(&gPlat->pcieCfg, off, size, v, false) : -19;
}
int rtCfgWrite(int off, int size, uint32_t v)
{
    return gPlat ? elden_pcie_cfg_write(&gPlat->pcieCfg, off, size, v, false) : -19;
}
int rtMsiTarget(uint32_t *lo, uint32_t *hi, uint32_t *data)
{
    if (!gPlat || !lo || !hi || !data) return -22;
    *lo = (uint32_t)gPlat->dmaArena.iova;
    *hi = (uint32_t)(gPlat->dmaArena.iova >> 32);
    *data = 0;
    return 0;
}
void rtMsiWait(WifiPlatform *p, unsigned ms)
{
    if (!ms) return;
    if (__atomic_exchange_n(&p->msiWakeToken, 0u, __ATOMIC_SEQ_CST)) return;
    __atomic_store_n(&p->msiWaiting, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_exchange_n(&p->msiWakeToken, 0u, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&p->msiWaiting, 0u, __ATOMIC_RELEASE);
        return;
    }
    assert_wait_timeout((event_t)&p->msiWakeToken, THREAD_UNINT, ms, NSEC_PER_MSEC);
    if (__atomic_exchange_n(&p->msiWakeToken, 0u, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&p->msiWaiting, 0u, __ATOMIC_RELEASE);
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    thread_block(THREAD_CONTINUE_NULL);
    __atomic_store_n(&p->msiWaiting, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&p->msiWakeToken, 0u, __ATOMIC_RELEASE);
}
extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void native_wifi_net_static_init(void) __asm__("__GLOBAL__sub_I_WifiNet.cpp");
void sheng_wifi_net_start(const uint8_t mac[6]);
bool sheng_wifi_net_pull_tx(void);
uint32_t sheng_wifi_net_get_ipv4(void);
}

struct ControlClient { uint64_t session; uint32_t unit; };
kern_ctl_ref gControlRef = nullptr;
IOLock *gControlLock = nullptr;
ControlClient *gControlClient = nullptr;

errno_t controlError(int status)
{
    switch (status) {
        case NW_CONTROL_OK: return 0;
        case NW_CONTROL_INVALID: return EINVAL;
        case NW_CONTROL_BUSY: return EWOULDBLOCK;
        case NW_CONTROL_NOT_READY: return ENXIO;
        case NW_CONTROL_AUTH_FAILED: return EACCES;
        case NW_CONTROL_TIMED_OUT: return ETIMEDOUT;
        case NW_CONTROL_UNSUPPORTED: return EOPNOTSUPP;
        case NW_CONTROL_NO_MEMORY: return ENOBUFS;
        case NW_CONTROL_NOT_FOUND: return ENOENT;
        case NW_CONTROL_STALE: return ESTALE;
        default: return EIO;
    }
}
errno_t controlConnect(kern_ctl_ref, sockaddr_ctl *address, void **information)
{
    auto *owner = static_cast<ControlClient *>(IOMalloc(sizeof(ControlClient)));
    if (!owner) return ENOMEM;
    const int status = nw_wifi_control_attach(&owner->session);
    if (status) { IOFree(owner, sizeof(*owner)); return controlError(status); }
    owner->unit = address->sc_unit;
    IOLockLock(gControlLock); gControlClient = owner; IOLockUnlock(gControlLock);
    *information = owner;
    printf("ELDEN-WIFI-P3: control client connected unit=%u session=%llu\n",
           owner->unit, (unsigned long long)owner->session);
    return 0;
}
errno_t controlDisconnect(kern_ctl_ref, uint32_t, void *information)
{
    if (!information) return 0;
    auto *owner = static_cast<ControlClient *>(information);
    nw_wifi_control_detach(owner->session);
    IOLockLock(gControlLock); if (gControlClient == owner) gControlClient = nullptr; IOLockUnlock(gControlLock);
    printf("ELDEN-WIFI-P3: control client disconnected session=%llu\n", (unsigned long long)owner->session);
    IOFree(owner, sizeof(*owner));
    return 0;
}
int controlReadMbuf(void *source, void *destination, size_t length)
{
    return mbuf_copydata(static_cast<mbuf_t>(source), 0, length, destination);
}
errno_t controlReceive(kern_ctl_ref, uint32_t, void *information, mbuf_t packet, int)
{
    auto *owner = static_cast<ControlClient *>(information);
    const int status = nw_wifi_control_receive(owner->session, mbuf_pkthdr_len(packet), controlReadMbuf, packet);
    mbuf_freem(packet);
    return controlError(status);
}
void controlReceived(kern_ctl_ref, uint32_t, void *information, int)
{
    nw_wifi_control_writable(static_cast<ControlClient *>(information)->session);
}
errno_t controlGetOption(kern_ctl_ref, uint32_t, void *information, int option, void *bytes, size_t *length)
{
    if (option != NW_CONTROL_GET_SESSION) return ENOPROTOOPT;
    if (!length) return EINVAL;
    if (!bytes || *length < sizeof(uint64_t)) { *length = sizeof(uint64_t); return EMSGSIZE; }
    const uint64_t session = static_cast<ControlClient *>(information)->session;
    memcpy(bytes, &session, sizeof(session));
    *length = sizeof(session);
    return 0;
}
int controlSend(void *, uint64_t session, const void *bytes, size_t length)
{
    IOLockLock(gControlLock);
    const bool active = gControlClient && gControlClient->session == session;
    const uint32_t unit = active ? gControlClient->unit : 0;
    IOLockUnlock(gControlLock);
    if (!active) return NW_CONTROL_SEND_CLOSED;
    const errno_t result = ctl_enqueuedata(gControlRef, unit, const_cast<void *>(bytes), length, CTL_DATA_EOR);
    if (!result) return NW_CONTROL_SEND_OK;
    if (result == ENOBUFS || result == EWOULDBLOCK) return NW_CONTROL_SEND_AGAIN;
    return NW_CONTROL_SEND_CLOSED;
}
void rtOnScanDone(void)
{
    if (gPlat) __atomic_fetch_add(&gPlat->scanDoneCount, 1u, __ATOMIC_RELEASE);
}
int rtCtrlSendStub(void *, uint64_t, const void *, size_t)
{
    return NW_CONTROL_SEND_CLOSED;
}
void rtCtrlWake(void *)
{
    if (gPlat) msiWakeCb(gPlat);
}
int controlStart()
{
    if (gControlRef) return 0;
    if (!gControlLock) gControlLock = IOLockAlloc();
    if (!gControlLock) return ENOMEM;
    kern_ctl_reg registration = {};
    snprintf(registration.ctl_name, sizeof(registration.ctl_name), "%s", NW_CONTROL_NAME);
    registration.ctl_flags = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
    registration.ctl_sendsize = 256 * 1024;
    registration.ctl_recvsize = 512 * 1024;
    registration.ctl_connect = controlConnect;
    registration.ctl_disconnect = controlDisconnect;
    registration.ctl_send = controlReceive;
    registration.ctl_getopt = controlGetOption;
    registration.ctl_rcvd = controlReceived;
    const errno_t result = ctl_register(&registration, &gControlRef);
    if (result) return result;
    const nw_control_transport transport = { nullptr, controlSend, rtCtrlWake };
    const int status = nw_wifi_control_transport_set(&transport);
    if (status) { ctl_deregister(gControlRef); gControlRef = nullptr; return controlError(status); }
    return 0;
}
void netStart()
{
    struct nw_wifi_status status = {};
    nw_wifi_status_get(&status);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("ELDEN-WIFI-P3: OSMetaClass::preModLoad failed\n");
        return;
    }
    native_wifi_net_static_init();
    const OSReturn r = OSMetaClass::postModLoad(handle);
    if (r) {
        printf("ELDEN-WIFI-P3: OSMetaClass::postModLoad failed rc=%d\n", (int)r);
        return;
    }
    printf("ELDEN-WIFI-P3: starting WifiNet en0 mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           status.mac[0], status.mac[1], status.mac[2], status.mac[3], status.mac[4], status.mac[5]);
    sheng_wifi_net_start(status.mac);
}

void findPcieExtCap(const MmioWin &win, uint16_t wantId, uint32_t *outOff,
                    uint32_t *outCap, uint32_t *outCtl1, uint32_t *outCtl2)
{
    *outOff = 0; *outCap = 0; *outCtl1 = 0; *outCtl2 = 0;
    uint32_t off = 0x100u;
    for (unsigned step = 0; step < 32u && off >= 0x100u && off <= 0xff0u && !(off & 3u); ++step) {
        uint32_t hdr = 0;
        if (win.rd32Checked(off, &hdr) != 0 || hdr == 0u || hdr == 0xffffffffu) break;
        if ((hdr & 0xffffu) == wantId) {
            *outOff = off;
            (void)win.rd32Checked(off + 4u, outCap);
            (void)win.rd32Checked(off + 8u, outCtl1);
            (void)win.rd32Checked(off + 12u, outCtl2);
            return;
        }
        const uint32_t next = (hdr >> 20) & 0xffcu;
        if (!next || next == off) break;
        off = next;
    }
}

int setPcieAspmL1(WifiPlatform *p, bool enable, bool verbose)
{
    if (!p || !p->endpointConfirmed || !p->pcieRoot.clocks_ready || !p->pcieRoot.perst_high)
        return -19;
    const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;
    const uint32_t epCapOff = p->pcieCfg.pcie_cap ? p->pcieCfg.pcie_cap : 0x70u;
    uint32_t rcLnkCap = 0, rcLnk = 0, epLnkCap = 0, epLnk = 0, parfPm = 0;
    int rc = p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x0cu, &rcLnkCap);
    if (!rc) rc = p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x10u, &rcLnk);
    if (!rc) rc = p->pcieWin[EldenPcieConfig].rd32Checked(epCapOff + 0x0cu, &epLnkCap);
    if (!rc) rc = p->pcieWin[EldenPcieConfig].rd32Checked(epCapOff + 0x10u, &epLnk);
    if (!rc) rc = p->pcieWin[EldenPcieParf].rd32Checked(0x20u, &parfPm);

    uint32_t rcL1Off = 0, rcL1Cap = 0, rcL1Ctl1 = 0, rcL1Ctl2 = 0;
    uint32_t epL1Off = 0, epL1Cap = 0, epL1Ctl1 = 0, epL1Ctl2 = 0;
    if (verbose) {
        findPcieExtCap(p->pcieWin[EldenPcieDbi], 0x001eu, &rcL1Off, &rcL1Cap, &rcL1Ctl1, &rcL1Ctl2);
        findPcieExtCap(p->pcieWin[EldenPcieConfig], 0x001eu, &epL1Off, &epL1Cap, &epL1Ctl1, &epL1Ctl2);
    }

    const uint32_t oldRcCtl = rcLnk & 0xffffu;
    const uint32_t oldEpCtl = epLnk & 0xffffu;
    uint32_t newRcCtl = oldRcCtl, newEpCtl = oldEpCtl, newParfPm = parfPm;

    if (!rc && enable) {
        const bool rcSupL1 = (rcLnkCap & (1u << 11)) != 0u;
        const bool epSupL1 = (epLnkCap & (1u << 11)) != 0u;
        if (!rcSupL1 || !epSupL1) {
            rc = -95;
        } else {
            /* PCIe spec order: enable ASPM L1 (0x2, never L0s) on RC first, then EP (+CLKPM if supported), then clear PARF REQ_NOT_ENTR_L1. */
            const uint32_t wantRc = (oldRcCtl & ~3u) | 2u;
            rc = p->pcieWin[EldenPcieDbi].wr32Checked(rcCapOff + 0x10u, wantRc & 0xffffu);
            if (!rc) {
                uint32_t rb = 0;
                rc = p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x10u, &rb);
                if (!rc) newRcCtl = rb & 0xffffu;
                if (!rc && newRcCtl != wantRc) rc = -71;
            }
            if (!rc) {
                uint32_t wantEp = (oldEpCtl & ~3u) | 2u;
                if (epLnkCap & (1u << 18)) wantEp |= 0x0100u; /* Clock Power Management (CLKREQ#) */
                rc = elden_pcie_cfg_write(&p->pcieCfg, (int)(0x80000000u | 0x10u), 2, wantEp, false);
                if (!rc) {
                    uint32_t rb = 0;
                    rc = elden_pcie_cfg_read(&p->pcieCfg, (int)(0x80000000u | 0x10u), 2, &rb, false);
                    if (!rc) newEpCtl = rb & 0xffffu;
                }
            }
            if (!rc) {
                const uint32_t wantPm = parfPm & ~(1u << 5);
                rc = p->pcieWin[EldenPcieParf].wr32Checked(0x20u, wantPm);
                if (!rc) rc = p->pcieWin[EldenPcieParf].rd32Checked(0x20u, &newParfPm);
                if (!rc && (newParfPm & (1u << 5))) rc = -71;
            }
            if (!rc) p->aspmEnabled = true;
        }
    } else if (!rc && !enable) {
        /* Disable in reverse order: block L1 in PARF, then clear EP CLKPM/ASPM, then RC ASPM. */
        const uint32_t wantPm = parfPm | (1u << 5);
        rc = p->pcieWin[EldenPcieParf].wr32Checked(0x20u, wantPm);
        if (!rc) rc = p->pcieWin[EldenPcieParf].rd32Checked(0x20u, &newParfPm);
        if (!rc) {
            const uint32_t wantEp = oldEpCtl & ~(3u | 0x0100u);
            rc = elden_pcie_cfg_write(&p->pcieCfg, (int)(0x80000000u | 0x10u), 2, wantEp, false);
            if (!rc) newEpCtl = wantEp;
        }
        if (!rc) {
            const uint32_t wantRc = oldRcCtl & ~3u;
            rc = p->pcieWin[EldenPcieDbi].wr32Checked(rcCapOff + 0x10u, wantRc & 0xffffu);
            if (!rc) newRcCtl = wantRc;
        }
        if (!rc) p->aspmEnabled = false;
    }

    if (verbose || rc) {
        printf("ELDEN-WIFI-PCIE-PM: en=%u mask=0x%x rcCap=%08x epCap=%08x rcL1ss=%x/%08x epL1ss=%x/%08x rcCtl=%04x->%04x epCtl=%04x->%04x pm=%02x->%02x rc=%d\n",
               enable ? 1u : 0u, p->wifiPmMask, rcLnkCap, epLnkCap,
               rcL1Off, rcL1Cap, epL1Off, epL1Cap,
               oldRcCtl, newRcCtl, oldEpCtl, newEpCtl,
               parfPm & 0xffu, newParfPm & 0xffu, rc);
    }
    return rc;
}

int setPcieL1ss(WifiPlatform *p, unsigned level)
{
    /* level: 0 = disable L1SS, 1 = L1.1 (ASPM+PCIPM), 2 = L1.1+L1.2+LTR (PCIe 5.0 §5.5.4 order). */
    if (!p || !p->endpointConfirmed || !p->pcieRoot.clocks_ready || !p->pcieRoot.perst_high)
        return -19;
    const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;
    const uint32_t epCapOff = p->pcieCfg.pcie_cap ? p->pcieCfg.pcie_cap : 0x70u;
    uint32_t rcL1Off = 0, rcL1Cap = 0, rcL1Ctl1 = 0, rcL1Ctl2 = 0;
    uint32_t epL1Off = 0, epL1Cap = 0, epL1Ctl1 = 0, epL1Ctl2 = 0;
    findPcieExtCap(p->pcieWin[EldenPcieDbi], 0x001eu, &rcL1Off, &rcL1Cap, &rcL1Ctl1, &rcL1Ctl2);
    findPcieExtCap(p->pcieWin[EldenPcieConfig], 0x001eu, &epL1Off, &epL1Cap, &epL1Ctl1, &epL1Ctl2);
    uint32_t rcDevCap2 = 0, rcDevCtl2 = 0, epDevCap2 = 0, epDevCtl2 = 0;
    (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x24u, &rcDevCap2);
    (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x28u, &rcDevCtl2);
    (void)p->pcieWin[EldenPcieConfig].rd32Checked(epCapOff + 0x24u, &epDevCap2);
    (void)p->pcieWin[EldenPcieConfig].rd32Checked(epCapOff + 0x28u, &epDevCtl2);
    if (!rcL1Off || !epL1Off) {
        printf("ELDEN-WIFI-L1SS: missing cap rc=%x ep=%x\n", rcL1Off, epL1Off);
        return -95;
    }

    const bool wasAspm = p->aspmEnabled;
    int rc = setPcieAspmL1(p, false, false);
    if (rc) return rc;

    if (level == 0u) {
        rc = p->pcieWin[EldenPcieConfig].wr32Checked(epL1Off + 8u, epL1Ctl1 & ~0x0fu);
        if (!rc) rc = p->pcieWin[EldenPcieDbi].wr32Checked(rcL1Off + 8u, rcL1Ctl1 & ~0x0fu);
    } else {
        const uint32_t rcTcm = (rcL1Cap >> 8) & 0xffu;
        const uint32_t epTcm = (epL1Cap >> 8) & 0xffu;
        const uint32_t tcm = rcTcm > epTcm ? rcTcm : epTcm;
        const bool ltrOk = ((rcDevCap2 & (1u << 11)) != 0u) && ((epDevCap2 & (1u << 11)) != 0u);
        uint32_t bits = 0x0au; /* ASPM L1.1 (bit 3) | PCI-PM L1.1 (bit 1) */
        uint32_t ltrField = 0u;
        if (level >= 2u && ltrOk && ((rcL1Cap & 5u) == 5u) && ((epL1Cap & 5u) == 5u)) {
            /* Enable LTR on RC & EP DEVCTL2 (bit 10) before L1.2. */
            rc = p->pcieWin[EldenPcieDbi].wr32Checked(rcCapOff + 0x28u, (rcDevCtl2 & 0xffffu) | 0x0400u);
            if (!rc) rc = p->pcieWin[EldenPcieConfig].wr32Checked(epCapOff + 0x28u, (epDevCtl2 & 0xffffu) | 0x0400u);
            if (!rc) {
                /* T_POWER_ON >= 10 us (scale=0 -> 2 us, val=5 -> 0x28). */
                const uint32_t tpo = (rcL1Ctl2 & 0xfbu) ? (rcL1Ctl2 & 0xfbu) : 0x28u;
                rc = p->pcieWin[EldenPcieDbi].wr32Checked(rcL1Off + 12u, tpo);
                if (!rc) rc = p->pcieWin[EldenPcieConfig].wr32Checked(epL1Off + 12u, tpo);
                bits = 0x0fu; /* L1.1 + L1.2 (ASPM + PCI-PM) */
                ltrField = (2u << 29) | (150u << 16); /* 150 * 1024 ns = 153.6 us */
            }
        }
        if (!rc) {
            const uint32_t wantRcCtl1 = (rcL1Ctl1 & ~0xe3ffff0fu) | ltrField | (tcm << 8) | bits;
            const uint32_t wantEpCtl1 = (epL1Ctl1 & ~0xe3ff000fu) | ltrField | bits;
            rc = p->pcieWin[EldenPcieDbi].wr32Checked(rcL1Off + 8u, wantRcCtl1);
            if (!rc) rc = p->pcieWin[EldenPcieConfig].wr32Checked(epL1Off + 8u, wantEpCtl1);
        }
    }

    if (!rc && wasAspm) rc = setPcieAspmL1(p, true, false);
    uint32_t rbRc1 = 0, rbRc2 = 0, rbEp1 = 0, rbEp2 = 0, rbRcD2 = 0, rbEpD2 = 0;
    (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcL1Off + 8u, &rbRc1);
    (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcL1Off + 12u, &rbRc2);
    (void)p->pcieWin[EldenPcieConfig].rd32Checked(epL1Off + 8u, &rbEp1);
    (void)p->pcieWin[EldenPcieConfig].rd32Checked(epL1Off + 12u, &rbEp2);
    (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x28u, &rbRcD2);
    (void)p->pcieWin[EldenPcieConfig].rd32Checked(epCapOff + 0x28u, &rbEpD2);
    printf("ELDEN-WIFI-L1SS: lvl=%u rc=%d dcap2=%08x/%08x dctl2=%04x/%04x rcL1=%08x/%02x epL1=%08x/%02x\n",
           level, rc, rcDevCap2, epDevCap2, rbRcD2 & 0xffffu, rbEpD2 & 0xffffu,
           rbRc1, rbRc2 & 0xffu, rbEp1, rbEp2 & 0xffu);
    if (rc == 0) p->l1ssEnabled = (level != 0u);
    return rc;
}

void runPhase2(WifiPlatform *p, unsigned mode)
{
    static const struct lx_platform plat = {
        rtNowMs, rtSleepMs, rtPoll, rtLog, rtHalt,
        rtAlloc, rtFree, rtDmaAlloc, rtDmaFree, rtDmaMap, rtDmaSync,
        rtFwGet, rtNowNs, rtBootNs, rtBusyDelayUs,
        _disable_preemption, _enable_preemption
    };
    static struct nw_board board = {};
    board.bar = reinterpret_cast<void *>(p->bar0Win.va);
    board.bar_len = (size_t)p->bar0Win.bytes;
    board.device_id = 0x110eu;
    board.msi_cap = (uint16_t)p->pcieCfg.msi_cap;
    board.irq_base = 1000;
    board.cfg_read = rtCfgRead;
    board.cfg_write = rtCfgWrite;
    board.msi_target = rtMsiTarget;
    board.map_phys = nullptr;
    board.diagnostics = 0;

    static const struct nw_wifi_events events = {
        rtOnScanDone, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
    };

    nw_wifi_set_platform(&plat);
    nw_wifi_set_events(&events);
    nw_wifi_irq_mode(1);
    int ctrlRc = 0;
    if (mode >= 3u) {
        ctrlRc = controlStart();
        printf("ELDEN-WIFI-P3: control socket (%s) rc=%d\n", NW_CONTROL_NAME, ctrlRc);
    } else {
        static const struct nw_control_transport ctrl = { nullptr, rtCtrlSendStub, rtCtrlWake };
        ctrlRc = nw_wifi_control_transport_set(&ctrl);
        printf("ELDEN-WIFI-P2: control transport rc=%d\n", ctrlRc);
    }

    const uint64_t tStart = rtNowMs();
    printf("ELDEN-WIFI-P2: starting Peach runtime bar=%p/%zu msi_cap=0x%x\n",
           board.bar, board.bar_len, board.msi_cap);
    const int startRc = nw_wifi_start(&plat, &board);
    printf("ELDEN-WIFI-P2: start rc=%d elapsed=%llums stage=%u last_err=%d msi=(calls=%u,cnt=%u,empty=%u) arena=(used=%u,peak=%u,live=%u,fail=%llu)\n",
           startRc, (unsigned long long)(rtNowMs() - tStart),
           nw_wifi_stats.stage, nw_wifi_stats.last_err,
           p->pcieMsi.irq_calls, p->pcieMsi.irq_count, p->pcieMsi.empty_count,
           p->dmaArena.used, p->dmaArena.peak, p->dmaArena.live,
           (unsigned long long)p->dmaArena.allocation_failures);
    logWifiDiag(p, "stage2", false);

    if (startRc == 0) {
        uint32_t wifiPm = 0xfu;
        PE_parse_boot_argn("wifipm", &wifiPm, sizeof(wifiPm));
        p->wifiPmMask = wifiPm;
        uint32_t awdlProbe = 0u;
        PE_parse_boot_argn("awdl-probe", &awdlProbe, sizeof(awdlProbe));
        nw_wifi_awdl_probe_set(awdlProbe >= 2u ? NW_AWDL_CMD_ALWAYS_ON : (awdlProbe ? 1 : 0));

        bool scanTriggered = false, apsLogged = false, firstTickDiag = false;
        bool lastScreenOff = false;
        uint64_t scanDoneAt = 0;
        uint64_t nextStatus = rtNowMs() + 3000ull;
        const uint64_t deadline = rtNowMs() + 45000ull;
        unsigned busyStreak = 0;

        auto readScreenOff = []() -> bool {
            return (&pagani_screen_state != nullptr) &&
                   ((__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u);
        };
        auto syncScreenOff = [&](bool screenOffNow, bool forceAwdlSync) {
            const bool changed = (screenOffNow != lastScreenOff);
            if (changed) {
                lastScreenOff = screenOffNow;
                nw_wifi_set_screen_off(screenOffNow ? 1 : 0);
                if (scanTriggered && (p->wifiPmMask & 1u)) {
                    /* Disable 802.11 STA PS while screen is ON (eliminates 100-405 ms DTIM wake
                     * latency spikes during scrolling/image loads); keep 100 ms PS while screen OFF
                     * so dark standby stays at 0.248 W with WoWLAN/MHI M3. */
                    nw_wifi_set_power_save(screenOffNow ? 1 : 0, 100);
                }
            }
            if (changed || forceAwdlSync) {
                nw_wifi_awdl_probe_set(screenOffNow ? NW_AWDL_CMD_SCREEN_OFF : NW_AWDL_CMD_SCREEN_ON);
            }
        };

        while (mode >= 3u || rtNowMs() < deadline) {
            /* Handle synchronous S2Idle WoWLAN + MHI M3 suspend/resume requests on the worker thread. */
            {
                const uint32_t sreq = __atomic_load_n(&p->pmSleepReq, __ATOMIC_ACQUIRE);
                if (sreq == 1u) {
                    const uint64_t t0 = rtNowMs();
                    const bool screenOffNow = readScreenOff();
                    syncScreenOff(screenOffNow, true);
                    if (p->pcieFloorCur == 0u) (void)setPcieRpmhFloor(p, 1u);
                    /* Ensure awdl0 vdev1 tears down cleanly and pending WMI/mgmt_tx/PS state
                     * drains BEFORE configuring WoW + MHI M3 (nw_wifi_pm_suspend also calls
                     * nw_awdl_probe_suspend under wiphy_lock as a final safety net). */
                    nw_wifi_awdl_probe_set(NW_AWDL_CMD_PM_SUSPEND);
                    rtPoll();
                    (void)nw_wifi_step();
                    rtPoll();
                    const uint32_t ip4 = sheng_wifi_net_get_ipv4();
                    nw_wifi_set_ipv4(ip4);
                    preparePciePmeBeforeSuspend(p);
                    const int sRc = nw_wifi_pm_suspend(1);
                    __atomic_store_n(&p->pmSleepRc, sRc, __ATOMIC_RELEASE);
                    if (sRc == 0) {
                        p->pmSuspendCount++;
                        /* Round 24D: Enter PCIe D3hot (PMCSR[1:0]=3, PME_En=1, No_Soft_Reset=1) AFTER MHI M3
                         * so WCN7861 is legally allowed by PCIe PM spec to assert in-band PM_PME / WAKE#. */
                        if (__atomic_load_n(&p->pmD3Enabled, __ATOMIC_ACQUIRE) && p->epPmCap) {
                            const uint32_t d3Dly = __atomic_load_n(&p->pmD3DelayMs, __ATOMIC_ACQUIRE);
                            if (d3Dly && d3Dly <= 2000u) IOSleep(d3Dly);
                            const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;
                            uint32_t preRt = 0, postRt = 0, preParf = 0, postParf = 0;
                            if (p->pcieWin[EldenPcieDbi].va) (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x20u, &preRt);
                            if (p->pcieWin[EldenPcieParf].va) preParf = p->pcieWin[EldenPcieParf].rd32(0x224u);
                            uint32_t pmPre = 0, pmPost = 0;
                            if (p->pcieWin[EldenPcieConfig].rd32Checked(p->epPmCap + 4u, &pmPre) == 0) {
                                (void)p->pcieWin[EldenPcieConfig].wr32Checked(p->epPmCap + 4u, (pmPre & 0x7ffcu) | 0x8103u);
                                (void)p->pcieWin[EldenPcieConfig].rd32Checked(p->epPmCap + 4u, &pmPost);
                                p->epInD3hot = ((pmPost & 3u) == 3u);
                                IOSleep(2);
                                if (p->pcieWin[EldenPcieDbi].va) (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x20u, &postRt);
                                if (p->pcieWin[EldenPcieParf].va) postParf = p->pcieWin[EldenPcieParf].rd32(0x224u);
                                printf("ELDEN-WIFI-D3: suspend pmcsr=%04x->%04x in_d3=%u dly=%u rt=%08x->%08x p=%08x->%08x glbl=%u\n",
                                       pmPre & 0xffffu, pmPost & 0xffffu, p->epInD3hot ? 1u : 0u, d3Dly,
                                       preRt, postRt, preParf, postParf, p->pcieGlobalIrqCount);
                            }
                        }
                        /* Round 39: Do NOT unmask PARF BIT(16) or TLMM wake bits here while IRQs are still
                         * enabled (prevents pre-sleep one-shot disarm race). Only ensure GIC SPI 172 is
                         * unmasked at GICD so armcpu_sleep_keep() retains it; elden_wifi_s2idle_arm_irq(1)
                         * arms PARF BIT(16) and GPIO 103/104 BIT(7) atomically with DAIF=0xf inside prepare(). */
                        if (p->pcieGlobalAttached && armcpu_spi_mask) {
                            __atomic_store_n(&p->pcieGlobalStorm, 0u, __ATOMIC_RELEASE);
                            (void)armcpu_spi_mask(172u, false);
                        }
                        /* Drop active PCIe0 interconnect floor (SN4=0, SH1=0) while in M3/D3hot. */
                        p->pmSavedFloor = p->pcieFloorCur;
                        if (p->pcieFloorCur != 0u) (void)setPcieRpmhFloor(p, 0u);
                        __atomic_store_n(&p->pmSleepState, 1u, __ATOMIC_RELEASE);
                    } else {
                        disarmPciePmeAndWake(p);
                        nw_wifi_awdl_probe_set(NW_AWDL_CMD_PM_RESUME);
                        __atomic_store_n(&p->pmSleepState, 0u, __ATOMIC_RELEASE);
                    }
                    __atomic_store_n(&p->pmSleepReq, 0u, __ATOMIC_RELEASE);
                    thread_wakeup((event_t)&p->pmSleepState);
                    uint32_t dbg0 = 0;
                    (void)p->pcieWin[EldenPcieDbi].rd32Checked(0x728u, &dbg0);
                    char pmStats[96] = {};
                    nw_wifi_pm_stats(pmStats, sizeof(pmStats));
                    printf("ELDEN-WIFI-PM: sys_suspend rc=%d ms=%llu ip4=%u.%u.%u.%u ltssm=%02x d3=%u %s\n",
                           sRc, (unsigned long long)(rtNowMs() - t0),
                           ip4 & 0xffu, (ip4 >> 8) & 0xffu, (ip4 >> 16) & 0xffu, (ip4 >> 24) & 0xffu,
                           dbg0 & 0x3fu, p->epInD3hot ? 1u : 0u, pmStats);
                } else if (sreq == 2u) {
                    const uint64_t t0 = rtNowMs();
                    if (p->pcieFloorCur != p->pmSavedFloor)
                        (void)setPcieRpmhFloor(p, p->pmSavedFloor ? p->pmSavedFloor : 1u);
                    if (p->epInD3hot && p->epPmCap) {
                        const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;
                        uint32_t rcRtSta = 0, parfSt = 0, pmPre = 0, pmPost = 0;
                        const uint32_t g104In = p->pciePinsWin.va ? (p->pciePinsWin.rd32(0x2004u) & 1u) : 9u;
                        const uint32_t g104St = p->pciePinsWin.va ? (p->pciePinsWin.rd32(0x200cu) & 1u) : 9u;
                        if (p->pcieWin[EldenPcieDbi].va) (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x20u, &rcRtSta);
                        if (p->pcieWin[EldenPcieParf].va) parfSt = p->pcieWin[EldenPcieParf].rd32(0x224u);
                        (void)p->pcieWin[EldenPcieConfig].rd32Checked(p->epPmCap + 4u, &pmPre);
                        /* Restore D3hot -> D0 (PMCSR[1:0]=0), W1C PME_Status, wait mandatory PCIe 10ms recovery. */
                        (void)p->pcieWin[EldenPcieConfig].wr32Checked(p->epPmCap + 4u, (pmPre & 0x7ffcu) | 0x8100u);
                        (void)p->pcieWin[EldenPcieConfig].rd32Checked(p->epPmCap + 4u, &pmPost);
                        IOSleep(10);
                        p->epInD3hot = false;
                        printf("ELDEN-WIFI-D3: resume pmcsr=%04x->%04x rtsta=%08x parf=%08x g104=(%u/%u/%u) glbl=%u\n",
                               pmPre & 0xffffu, pmPost & 0xffffu, rcRtSta, parfSt,
                               g104In, g104St, p->g104IrqCount, p->pcieGlobalIrqCount);
                    }
                    /* Sync live screenOff BEFORE nw_wifi_pm_resume() calls nw_awdl_probe_resume(),
                     * keeping awdl0 suspended on dark/watchdog wakes until screenOff == 0. */
                    const bool screenOffNow = readScreenOff();
                    syncScreenOff(screenOffNow, true);
                    rtPoll();
                    const int rRc = nw_wifi_pm_resume();
                    const uint32_t wowReason = nw_wifi_last_wow_reason();
                    __atomic_store_n(&p->lastWowReason, wowReason, __ATOMIC_RELEASE);
                    if (wowReason == 58u) { /* WOW_REASON_PAGE_FAULT: narrow 10s tentative hold to 1.5s */
                        __atomic_add_fetch(&p->wowPageFaultCount, 1u, __ATOMIC_RELAXED);
                        if (elden_pm_narrow_dark_wake) elden_pm_narrow_dark_wake(1500u);
                    } else if (wowReason != 0u) {
                        if (elden_pm_extend_dark_wake) elden_pm_extend_dark_wake(10000u);
                    }
                    disarmPciePmeAndWake(p);
                    rtPoll();
                    __atomic_store_n(&p->pmSleepRc, rRc, __ATOMIC_RELEASE);
                    if (rRc == 0) p->pmResumeCount++;
                    __atomic_store_n(&p->pmSleepState, 0u, __ATOMIC_RELEASE);
                    __atomic_store_n(&p->pmSleepReq, 0u, __ATOMIC_RELEASE);
                    thread_wakeup((event_t)&p->pmSleepState);
                    uint32_t dbg0 = 0;
                    (void)p->pcieWin[EldenPcieDbi].rd32Checked(0x728u, &dbg0);
                    char pmStats[96] = {};
                    nw_wifi_pm_stats(pmStats, sizeof(pmStats));
                    printf("ELDEN-WIFI-PM: sys_resume rc=%d ms=%llu wow=%u pf=%u ltssm=%02x g103_irq=%u g104_pdc=%u g103_busy=%u %s\n",
                           rRc, (unsigned long long)(rtNowMs() - t0), wowReason,
                           __atomic_load_n(&p->wowPageFaultCount, __ATOMIC_RELAXED), dbg0 & 0x3fu,
                           p->g103WakeIrqCount, p->g104WakeIrqCount, p->g103BusyAtSleep, pmStats);
                }
                if (__atomic_load_n(&p->pmSleepState, __ATOMIC_ACQUIRE) != 0u) {
                    rtMsiWait(p, 500u);
                    continue;
                }
            }
            const bool screenOff = readScreenOff();
            syncScreenOff(screenOff, false);
            rtPoll();
            bool pulled = sheng_wifi_net_pull_tx();
            const int busy = nw_wifi_step();
            if (!busy && !pulled) pulled = sheng_wifi_net_pull_tx();
            const uint64_t now = rtNowMs();

            if (!scanTriggered && nw_wifi_stats.stage >= 4u) {
                struct nw_wifi_status st = {};
                nw_wifi_status_get(&st);
                printf("ELDEN-WIFI-P2: READY stage=%u state=%u mac=%02x:%02x:%02x:%02x:%02x:%02x ch=%u msi=%u\n",
                       nw_wifi_stats.stage, st.state,
                       st.mac[0], st.mac[1], st.mac[2], st.mac[3], st.mac[4], st.mac[5],
                       st.channels, p->pcieMsi.irq_count);
                logWifiDiag(p, "ready4", false);
                if (p->wifiPmMask & 2u) (void)setPcieAspmL1(p, true, true);
                if (p->wifiPmMask & 1u) nw_wifi_set_power_save(screenOff ? 1 : 0, 100);
                if (mode >= 3u) {
                    netStart();
                } else {
                    int scRc = nw_wifi_scan(nullptr, 0);
                    printf("ELDEN-WIFI-P2: scan trigger rc=%d\n", scRc);
                }
                scanTriggered = true;
            }

            if (mode == 2u && scanTriggered && !apsLogged &&
                (__atomic_load_n(&p->scanDoneCount, __ATOMIC_ACQUIRE) > 0 || nw_wifi_bss_count() > 0)) {
                if (__atomic_load_n(&p->scanDoneCount, __ATOMIC_ACQUIRE) > 0) {
                    const int count = nw_wifi_bss_count();
                    printf("ELDEN-WIFI-P2: SCAN COMPLETE bss=%d scans=%u beacons=%u\n",
                           count, nw_wifi_stats.scans, nw_wifi_stats.beacons);
                    for (int i = 0; i < count && i < 24; ++i) {
                        struct nw_bss_info bss = {};
                        if (nw_wifi_bss_get(i, &bss) == 0) {
                            char ssid[33] = {};
                            const size_t sl = bss.ssid_len <= 32 ? bss.ssid_len : 32;
                            for (size_t k = 0; k < sl; ++k) {
                                const uint8_t ch = bss.ssid[k];
                                ssid[k] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
                            }
                            printf("ELDEN-WIFI-P2: AP[%d] ssid=\"%s\" bssid=%02x:%02x:%02x:%02x:%02x:%02x freq=%uMHz rssi=%ddBm\n",
                                   i, ssid,
                                   bss.bssid[0], bss.bssid[1], bss.bssid[2],
                                   bss.bssid[3], bss.bssid[4], bss.bssid[5],
                                   bss.freq_mhz, (int)bss.signal_dbm);
                        }
                    }
                    apsLogged = true;
                    scanDoneAt = now;
                }
            }

            if (mode == 2u && apsLogged && now >= scanDoneAt + 3000ull)
                break;

            {
                struct nw_wifi_status stNow = {};
                nw_wifi_status_get(&stNow);
                /* Engage PCIe0 L1SS (L1.1+L1.2 -> MHI M2) ONLY while screen is OFF and associated (st==6).
                 * Keep L1SS=0 while screen is ON so MHI stays in M0 and inbound LAN/ARP/TCP never stalls. */
                if (scanTriggered && ((p->wifiPmMask & 6u) == 6u) && !p->l1ssManual) {
                    static uint64_t darkAssocSince = 0;
                    if (screenOff && stNow.state == 6u) {
                        if (!darkAssocSince) darkAssocSince = now;
                        if (!p->l1ssEnabled && (now - darkAssocSince) >= 1500ull)
                            (void)setPcieL1ss(p, 2u);
                    } else {
                        darkAssocSince = 0;
                        if (p->l1ssEnabled)
                            (void)setPcieL1ss(p, 0u);
                    }
                }
                /* Handle manual wifipm floor CLI requests on worker thread (serialized DRV-2 access). */
                {
                    const uint32_t req = __atomic_exchange_n(&p->pcieFloorReq, 0xffffffffu, __ATOMIC_ACQ_REL);
                    if (req <= 2u) {
                        p->pcieFloorManual = true;
                        (void)setPcieRpmhFloor(p, req);
                    } else if (req == 3u) {
                        p->pcieFloorManual = false;
                        printf("ELDEN-WIFI-PM: floor auto enabled\n");
                    }
                }
                /* Automatic PCIe0 RPMh floor relaxation (NOM/3773 <-> LOW_SVS/SN4=1):
                 * - Screen off: relax after 1.0s once L1SS is active.
                 * - Screen on (Round 31): relax after 2.5s of zero Wi-Fi packet activity while associated
                 *   (MHI remains in M0 for 0ms inbound wake latency); restore to NOM immediately on any TX/RX. */
                if (scanTriggered && (p->wifiPmMask & 8u) && !p->pcieFloorManual) {
                    static uint64_t darkFloorSince = 0, netIdleSince = 0;
                    static uint32_t lastFrames = 0;
                    const uint32_t curFrames = nw_wifi_stats.frames;
                    if (pulled || curFrames != lastFrames || stNow.state != 6u) {
                        lastFrames = curFrames;
                        netIdleSince = 0;
                    } else if (!netIdleSince) {
                        netIdleSince = now;
                    }
                    const bool wantDarkLow = (screenOff && p->l1ssEnabled && stNow.state == 6u);
                    const bool wantScreenIdleLow = (!screenOff && stNow.state == 6u && netIdleSince && (now - netIdleSince) >= 60000ull);
                    if (wantDarkLow) {
                        if (!darkFloorSince) darkFloorSince = now;
                        if (p->pcieFloorCur != 1u && (now - darkFloorSince) >= 1000ull)
                            (void)setPcieRpmhFloor(p, 1u);
                    } else if (wantScreenIdleLow) {
                        darkFloorSince = 0;
                        if (p->pcieFloorCur != 1u)
                            (void)setPcieRpmhFloor(p, 1u);
                    } else {
                        darkFloorSince = 0;
                        if (p->pcieFloorCur != 2u)
                            (void)setPcieRpmhFloor(p, 2u);
                    }
                }
                static uint32_t lastTickStage = 0xffffffffu, lastTickState = 0xffffffffu;
                static int lastTickErr = 0;
                const bool changed = (nw_wifi_stats.stage != lastTickStage ||
                                      stNow.state != lastTickState ||
                                      nw_wifi_stats.last_err != lastTickErr);
                if (now >= nextStatus || (firstTickDiag && changed)) {
                    const bool steadyHealthy = (mode >= 3u && !p->logVerbose &&
                                                nw_wifi_stats.stage >= 4u &&
                                                stNow.state == 6u &&
                                                nw_wifi_stats.last_err == 0);
                    nextStatus = now + (steadyHealthy ? 60000ull : (mode >= 3u ? 10000ull : 5000ull));
                    lastTickStage = nw_wifi_stats.stage;
                    lastTickState = stNow.state;
                    lastTickErr = nw_wifi_stats.last_err;
                    /* Sample RC LTSSM & PARF PM BEFORE touching EP config/BAR0 so L1_IDLE (0x14) is observed undisturbed. */
                    uint32_t dbg0 = 0, parfPm = 0, lnk = 0, mhistat = 0;
                    (void)p->pcieWin[EldenPcieDbi].rd32Checked(0x728u, &dbg0);
                    (void)p->pcieWin[EldenPcieParf].rd32Checked(0x20u, &parfPm);
                    (void)p->pcieWin[EldenPcieConfig].rd32Checked(0x80u, &lnk);
                    if (p->bar0Win.va) (void)p->bar0Win.rd32Checked(0x48u, &mhistat);
                    char pmStats[96] = {};
                    nw_wifi_pm_stats(pmStats, sizeof(pmStats));
                    printf("ELDEN-WIFI-P%u: tick t=%llums st=%u bss=%d fr=%u err=%d msi=%u ltssm=%02x pm=%02x lnk=%04x mhi=%04x %s\n",
                           mode >= 3u ? 3u : 2u,
                           (unsigned long long)(now - tStart),
                           stNow.state, nw_wifi_bss_count(),
                           nw_wifi_stats.frames, nw_wifi_stats.last_err,
                           p->pcieMsi.irq_count, dbg0 & 0x3fu, parfPm & 0xffu,
                           lnk >> 16, mhistat & 0xffffu, pmStats);
                    if (!firstTickDiag) {
                        firstTickDiag = true;
                        logWifiDiag(p, "tick1", false);
                    }
                }
            }

            if (!busy && !pulled) {
                busyStreak = 0;
                const unsigned waitMs = nw_wifi_wait_ms(screenOff ? 1000u : 200u);
                if (waitMs) rtMsiWait(p, waitMs);
            } else if ((++busyStreak & 63u) == 0u) {
                thread_yield_to_preemption();
            }
        }
    }

    if (mode == 2u) {
        const int sdRc = nw_wifi_platform_shutdown();
        const int bmRc = elden_pcie_cfg_master(&p->pcieCfg, false);
        int msiStopRc = 0;
        if (p->pcieMsi.state != EldenMsiIdle)
            msiStopRc = elden_pcie_msi_stop(&p->pcieMsi, nowUs(nullptr) + 1000000ull);
        const int perstRc = elden_pcie_pins_set(&p->pciePins, false);
        IODelay(1000);
        const int wcnStopRc = elden_wcn_shared_stop(&p->wcnShared, EldenWcnWlan, p->wlanEpoch);
        printf("ELDEN-WIFI-P2: stop shutdown=%d bm=%d msi=%d perst=%d wcn=%d\n",
               sdRc, bmRc, msiStopRc, perstRc, wcnStopRc);
    }
}

/* ---------------- Phase 1/2 Bring-Up Worker ---------------- */

void runPhase1(unsigned mode)
{
    for (unsigned i = 0; i < 120 && __atomic_load_n(&native_owner_data_status, __ATOMIC_ACQUIRE) != 0; ++i)
        IOSleep(250);
    IOSleep(3000);

    WifiPlatform *p = ensureWcnPlatform();
    if (!p || !p->mapWifiBase()) {
        printf("ELDEN-WIFI-P1: base/pcie map failed\n");
        return;
    }

    /* Step 1: Verify LUN 4 active-slot modem (modem_a/modem_b) Peach HW2.0 firmware files (read-only). */
    uint32_t mLun = 0;
    uint64_t mFirst = 0, mBlocks = 0;
    unsigned fwFound = 0;
    uint64_t fwTotalBytes = 0;
    const char activeSlot = native_ufs_active_slot_suffix ? native_ufs_active_slot_suffix() : 'a';
    const char *firstModem = (activeSlot == 'b') ? "modem_b" : "modem_a";
    const char *altModem   = (activeSlot == 'b') ? "modem_a" : "modem_b";
    bool modemFound = false;
    if (native_ufs_part_find_ab) {
        modemFound = native_ufs_part_find_ab("modem", &mLun, &mFirst, &mBlocks) != 0;
    } else if (native_ufs_part_find) {
        modemFound = native_ufs_part_find(firstModem, &mLun, &mFirst, &mBlocks) != 0 ||
                     native_ufs_part_find(altModem, &mLun, &mFirst, &mBlocks) != 0;
    }
    if (modemFound && mLun == 4u) {
        EldenWifiFileIo fio = { p, ufsFindCb, ufsReadCb, mFirst, mBlocks };
        elden_wifi_files_init(&p->modemFiles, &fio);
        elden_wifi_files_set_active_slot(&p->modemFiles, activeSlot);
        int mrc = elden_wifi_files_mount(&p->modemFiles);
        static const char *const kBlobs[] = {
            "image/peach/amss20.bin", "image/peach/bdwlan.elf", "image/peach/regdb.bin",
            "image/peach/phy_ucode20.elf", "image/peach/aux_ucode20.elf",
            "image/peach/data20.msc", "image/peach/qdss_trace_config_v2.cfg",
            "image/tmel_peach_20.elf"
        };
        if (!mrc) {
            p->modemMounted = true;
            for (const char *path : kBlobs) {
                EldenWifiFile f = {};
                if (elden_wifi_file_open(&p->modemFiles, path, &f) == 0) {
                    ++fwFound;
                    fwTotalBytes += f.file.size;
                }
            }
        }
        printf("ELDEN-WIFI-P1: modem(slot=_%c) lun=%u first=%llu blocks=%llu mount=%d blobs=%u/8 total=%lluB\n",
               activeSlot, mLun, (unsigned long long)mFirst, (unsigned long long)mBlocks, mrc, fwFound, (unsigned long long)fwTotalBytes);
    } else {
        printf("ELDEN-WIFI-P1: modem(slot=_%c) not found on lun 4\n", activeSlot);
    }

    /* Step 2: APPS SMMU SID 0x1401 Stage-1 + 128 MiB NC/WC DMA Arena. */
    EldenSmmuSelectIo selIo = { p, smmuAdmitCb, smmuSelRd32 };
    int rc = elden_smmu_select_boot_domain(&selIo, &p->smmuSel);
    printf("ELDEN-WIFI-P1: smmu select rc=%d stage=%u cr0=%08x slot=%u bank=%u asid=%u off=%x val=%08x\n",
           rc, p->smmuSel.stage, p->smmuSel.cr0, p->smmuSel.route.slot, p->smmuSel.route.bank, p->smmuSel.asid,
           p->smmuSel.last_offset, p->smmuSel.last_value);
    if (!rc) {
        rc = EldenWifiDmaMemory::createWithReport(&p->dmaMem, p->smmuSel.id0, p->smmuSel.id2, &p->dmaRep);
        printf("ELDEN-WIFI-P1: dma mem rc=%d stage=%u reason=%u data_pa=%llx/%llx tbl_pa=%llx/%llx par=%llx\n",
               rc, p->dmaRep.stage, p->dmaRep.reason,
               (unsigned long long)p->dmaRep.data_base, (unsigned long long)p->dmaRep.data_segment_bytes,
               (unsigned long long)p->dmaRep.table_base, (unsigned long long)p->dmaRep.table_segment_bytes,
               (unsigned long long)p->dmaRep.par);
    }
    if (!rc) {
        EldenSmmuDomainOps domOps = {
            p, smmuAdmitCb, nowUs, delayUs, nullptr,
            { p, 0x100000u, smmuDomRd32, smmuDomRd64, smmuDomWr32, smmuDomWr64, smmuBarrier }
        };
        for (unsigned retry = 0; retry < 3u; ++retry) {
            rc = elden_smmu_domain_start(&p->smmuDomain, &domOps, &p->smmuSel, p->dmaMem->tables());
            printf("ELDEN-WIFI-P1: smmu domain try=%u rc=%d stage=%u mode=%u pages=%u slot=%u bank=%u\n",
                   retry, rc, p->smmuDomain.stage, p->smmuDomain.translation_mode, p->smmuDomain.software_pages,
                   p->smmuSel.route.slot, p->smmuSel.route.bank);
            if (!rc) {
                (void)elden_smmu_boot_route_seal();
                p->smmuReady = true;
                break;
            }
            /* Re-select SMR/CB if another driver (e.g. Audio) claimed our slot during DMA allocation. */
            if (rc != -71 || p->smmuDomain.stage != 1u || retry + 1u >= 3u) break;
            memset(&p->smmuDomain, 0, sizeof(p->smmuDomain));
            if (elden_smmu_select_boot_domain(&selIo, &p->smmuSel) != 0) break;
        }
    }
    if (!rc) {
        p->arenaBlocks = static_cast<EldenWifiDmaBlock *>(IOMalloc(EldenWifiArenaMaxBlocks * sizeof(EldenWifiDmaBlock)));
        if (p->arenaBlocks) {
            rc = elden_wifi_dma_arena_init(&p->dmaArena, p, 1ull, p->dmaMem->data(),
                                           EldenWifiDmaIova, EldenWifiDmaBytes, p->arenaBlocks, EldenWifiArenaMaxBlocks);
            if (!rc) p->arenaReady = true;
        } else {
            rc = -12;
        }
        printf("ELDEN-WIFI-P1: dma arena rc=%d iova=0x%x size=%uMiB\n", rc, EldenWifiDmaIova, EldenWifiDmaBytes >> 20);
    }
    if (rc) {
        elden_wifi_stats[0] = -1;
        elden_wifi_stats[1] = rc;
        return;
    }

    /* Step 3: Wait for ADSP boot to settle (if batt=3 active) so AOSS QMP / RPMh DRV-2 never race. */
    unsigned battMode = 0;
    if (PE_parse_boot_argn("batt", &battMode, sizeof(battMode)) && battMode == 3u) {
        for (unsigned w = 0; w < 80u; ++w) {
            int32_t st = __atomic_load_n(&native_adsp_stats[0], __ATOMIC_ACQUIRE);
            if (st >= 11 || st < 0) break;
            IOSleep(100);
        }
        IOSleep(500);
    }

    /* Shared WCN power/QMP/RPMh/TLMM state is initialized once in ensureWcnPlatform(). */

    p->pciePins = { p, pciePinRd, pciePinWr, delayUs, false, false };
    p->pcieRoot.io = { p, pcieAdmit, pciePinsCb, pciePowerUpCb, pcieGccGateCb, pcieRdCb, pcieWrCb, nowUs, delayUs };
    rc = elden_pcie_root_start(&p->pcieRoot, 3u);
    printf("ELDEN-WIFI-P1: pcie root rc=%d stage=%u root=%08x ep=%08x link=%04x writes=%u phy=%u\n",
           rc, p->pcieRoot.stage, p->pcieRoot.root_id, p->pcieRoot.endpoint_id,
           p->pcieRoot.link_status, p->pcieRoot.writes, p->pcieRoot.phy.writes);
    if (rc) {
        elden_wifi_stats[0] = -2;
        elden_wifi_stats[1] = rc;
        return;
    }

    /* Step 4: BAR0 Peach HW2.0 identity + PCIe Config/MSI cap + DesignWare local iMSI receiver (INTID 173). */
    p->pcieEp.root = &p->pcieRoot;
    p->pcieEp.io = { p, epMapBar0Cb, epRdBar0Cb, epWrBar0Cb };
    rc = elden_pcie_endpoint_identify(&p->pcieEp);
    const unsigned major = (p->pcieEp.chip_version >> 8) & 15u;
    const unsigned minor = (p->pcieEp.chip_version >> 4) & 15u;
    printf("ELDEN-WIFI-P1: ep rc=%d stage=%u chip=%08x major=%u minor=%u bar0=%llx/%llx bar2=%llx/%llx\n",
           rc, p->pcieEp.stage, p->pcieEp.chip_version, major, minor,
           (unsigned long long)p->pcieEp.bars[0].address, (unsigned long long)p->pcieEp.bars[0].bytes,
           (unsigned long long)p->pcieEp.bars[2].address, (unsigned long long)p->pcieEp.bars[2].bytes);
    if (rc) {
        elden_wifi_stats[0] = -3;
        elden_wifi_stats[1] = rc;
        return;
    }
    p->endpointConfirmed = true;

    const uint64_t msiSink = p->dmaArena.iova;
    p->runtimeMode = (mode >= 2u);
    if (p->runtimeMode) {
        p->dmaLock = IOLockAlloc();
        p->fwLock = IOLockAlloc();
    }
    p->pcieCfg.io = { p, cfgAdmitCb, cfgRdCb, cfgWrCb, p->runtimeMode ? cfgMasterAllowed : cfgMasterRefused };
    rc = elden_pcie_cfg_open(&p->pcieCfg, msiSink);
    if (!rc) {
        p->pcieMsi.io = { p, msiAdmitCb, msiQuiescedCb, msiDbiRdCb, msiDbiWrCb,
                          msiAttachCb, msiMaskCb, msiWakeCb, nowUs, delayUs };
        rc = elden_pcie_msi_prepare(&p->pcieMsi, msiSink, 0ull);
        if (!rc) rc = elden_pcie_msi_arm(&p->pcieMsi);
        if (!rc) p->msiReady = true;
        if (!rc && p->runtimeMode) {
            /* Round 24C4: Attach storm-guarded PCIe0 Global/PME (INTID 172) and shared TLMM GPIO 104 (INTID 240). */
            uint32_t parfSt0 = 0, parfMsk0 = 0;
            if (p->pcieWin[EldenPcieParf].va) {
                parfSt0 = p->pcieWin[EldenPcieParf].rd32(0x224u);
                parfMsk0 = p->pcieWin[EldenPcieParf].rd32(0x22cu);
                /* Keep PARF_INT_ALL_MASK (0x22c) intact so PARF_INT_MSI_DEV_0_7 stays enabled! */
                if (parfSt0 & 0x003fffffu) p->pcieWin[EldenPcieParf].wr32(0x228u, parfSt0 & 0x003fffffu);
            }
            if (armcpu_spi_attach) {
                IOReturn grc = armcpu_spi_attach(172u, false, pcieGlobalIsr, p, nullptr, nullptr);
                p->pcieGlobalAttached = (grc == kIOReturnSuccess);
                /* Round 39: Attach PDC Range 3 wake SPIs (750 = PDC 131 / GPIO 103 CLKREQ#,
                 * 751 = PDC 132 / GPIO 104 WAKE#; PDC inverts falling-edge -> GIC rising-edge). */
                IOReturn crc = armcpu_spi_attach(750u, true, pcieClkreqWakeIsr, p, nullptr, nullptr);
                p->pcieClkreqAttached = (crc == kIOReturnSuccess);
                IOReturn wrc2 = armcpu_spi_attach(751u, true, pcieWakePinIsr, p, nullptr, nullptr);
                p->pcieWakePinAttached = (wrc2 == kIOReturnSuccess);
            }
            if (armcpu_spi_share && p->pciePinsWin.va) {
                p->pciePinsWin.wr32(0x2008u, 0x31au);
                p->pciePinsWin.wr32(0x200cu, 0u);
                IOReturn wrc = armcpu_spi_share(240u, pcieWakeGpioIsr, p);
                p->pcieWakeGpioAttached = (wrc == kIOReturnSuccess);
            }
            p->epPmCap = findPcieStdCap(p->pcieWin[EldenPcieConfig], 0x01u);
            printf("ELDEN-WIFI-P1: wake_irqs glbl172=%u clkreq750=%u wake751=%u g104_240=%u ep_pmcap=0x%x parf_init=(st=%08x,msk=%08x)\n",
                   p->pcieGlobalAttached ? 1u : 0u, p->pcieClkreqAttached ? 1u : 0u,
                   p->pcieWakePinAttached ? 1u : 0u, p->pcieWakeGpioAttached ? 1u : 0u,
                   p->epPmCap, parfSt0, parfMsk0);
        }
    }
    printf("ELDEN-WIFI-P1: msi rc=%d stage=%u state=%u pcie_cap=%x msi_cap=%x sink=%llx\n",
           rc, p->pcieMsi.stage, p->pcieMsi.state, p->pcieCfg.pcie_cap, p->pcieCfg.msi_cap, (unsigned long long)msiSink);
    if (!rc) {
        elden_wifi_stats[0] = 1;
        elden_wifi_stats[2] = (int32_t)p->pcieRoot.endpoint_id;
        elden_wifi_stats[3] = (int32_t)p->pcieEp.chip_version;
        elden_wifi_stats[4] = (int32_t)fwFound;
        printf("ELDEN-WIFI-P1: PASS modem=%u/8 smmu=(slot=%u,bank=%u,asid=%u) pcie=(ep=%08x,chip=%08x,gen=%u,w=%u) msi=armed(173)\n",
               fwFound, p->smmuSel.route.slot, p->smmuSel.route.bank, p->smmuSel.asid,
               p->pcieRoot.endpoint_id, p->pcieEp.chip_version,
               (p->pcieRoot.link_status >> 16) & 0xfu, (p->pcieRoot.link_status >> 20) & 0x3fu);
        logWifiDiag(p, "p1pass", false);
    } else {
        elden_wifi_stats[0] = -4;
        elden_wifi_stats[1] = rc;
    }

    /* Step 5: Phase 1 (wifi=1) cleanly tears down; Phase 2+ (wifi=2/3) boots Peach runtime! */
    if (!rc && mode >= 2u) {
        runPhase2(p, mode);
    } else if (mode == 1u) {
        int msiStopRc = 0;
        if (p->pcieMsi.state != EldenMsiIdle)
            msiStopRc = elden_pcie_msi_stop(&p->pcieMsi, nowUs(nullptr) + 1000000ull);
        int perstRc = elden_pcie_pins_set(&p->pciePins, false);
        IODelay(1000);
        int wcnStopRc = elden_wcn_shared_stop(&p->wcnShared, EldenWcnWlan, p->wlanEpoch);
        printf("ELDEN-WIFI-P1: stop msi=%d perst=%d wcn=%d\n", msiStopRc, perstRc, wcnStopRc);
    }
}

void wifiWorker(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "elden-wifi");
    runPhase1((unsigned)(uintptr_t)arg);
    thread_terminate(current_thread());
}

} // namespace

extern "C" int elden_wcn_bt_acquire(uint64_t *out_epoch)
{
    if (!out_epoch) return -22;
    *out_epoch = 0;
    WifiPlatform *p = ensureWcnPlatform();
    if (!p) return -12;
    prepareSleepClockAndWcnPins(p);
    const uint64_t epoch = __atomic_add_fetch(&p->btNextEpoch, 1ull, __ATOMIC_ACQ_REL);
    int rc = EldenWcnPowerAgain;
    for (unsigned attempt = 0; attempt < 60u; ++attempt) {
        rc = elden_wcn_shared_acquire(&p->wcnShared, EldenWcnBluetooth, epoch);
        if (!rc) break;
        if (rc == EldenWcnPowerAgain && !p->wcnShared.held && !p->wcnShared.supply.quarantined &&
            p->wcnShared.state[EldenWcnBluetooth] == EldenWcnLeaseOff) {
            IOSleep(50);
            continue;
        }
        if (rc == EldenWcnPowerIdentity && !p->wcnShared.prepared && !p->wcnShared.held && attempt < 10u) {
            IOSleep(200);
            continue;
        }
        break;
    }
    if (rc) {
        printf("ELDEN-BT-PWR: acquire epoch=%llu rc=%d qmp=%u votes=%u held=%u spmi=%u\n",
               (unsigned long long)epoch, rc, p->wcnShared.supply.qmp_messages,
               p->wcnShared.supply.rail_votes, p->wcnShared.held ? 1u : 0u,
               elden_spmi_transaction_state());
        return rc;
    }
    __atomic_store_n(&p->btStoppedEpoch, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&p->btActiveEpoch, epoch, __ATOMIC_RELEASE);
    *out_epoch = epoch;
    return 0;
}

extern "C" int elden_wcn_bt_stop(uint64_t epoch)
{
    WifiPlatform *p = gPlat;
    if (!p || !epoch) return -11;
    int rc = EldenWcnPowerAgain;
    for (unsigned attempt = 0; attempt < 60u; ++attempt) {
        rc = elden_wcn_shared_stop(&p->wcnShared, EldenWcnBluetooth, epoch);
        if (!rc) break;
        if (rc == EldenWcnPowerAgain && !p->wcnShared.held && !p->wcnShared.supply.quarantined &&
            p->wcnShared.state[EldenWcnBluetooth] == EldenWcnLeaseOn &&
            p->wcnShared.epoch[EldenWcnBluetooth] == epoch) {
            IOSleep(50);
            continue;
        }
        break;
    }
    if (!rc) {
        __atomic_store_n(&p->btActiveEpoch, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&p->btStoppedEpoch, epoch, __ATOMIC_RELEASE);
    }
    return rc;
}

extern "C" int elden_wcn_power_lease_check(uint64_t epoch, unsigned operation)
{
    WifiPlatform *p = gPlat;
    if (!p || !epoch) return -11;
    if (operation == 1u || operation == 2u)
        return elden_wcn_shared_check(&p->wcnShared, EldenWcnBluetooth, epoch);
    if (operation == 3u) {
        if (__atomic_load_n(&p->wcnShared.faulted, __ATOMIC_ACQUIRE))
            return -11;
        if (__atomic_load_n(&p->btStoppedEpoch, __ATOMIC_ACQUIRE) != epoch)
            return -11;
        return elden_wcn_shared_check(&p->wcnShared, EldenWcnBluetooth, epoch) != 0 ? 0 : -11;
    }
    return -22;
}

extern "C" uint32_t elden_wcn_power_parent_hz(uint64_t epoch, unsigned source)
{
    WifiPlatform *p = gPlat;
    if (!p || !epoch) return 0u;
    const bool live = elden_wcn_shared_check(&p->wcnShared, EldenWcnBluetooth, epoch) == 0;
    const bool stopped = !__atomic_load_n(&p->wcnShared.faulted, __ATOMIC_ACQUIRE) &&
                         __atomic_load_n(&p->btStoppedEpoch, __ATOMIC_ACQUIRE) == epoch;
    if (!live && !stopped) return 0u;
    uint32_t mainHz = 0, evenHz = 0;
    if (wcnParents(p, &mainHz, &evenHz)) return 0u;
    return source == 1u ? mainHz : (source == 6u ? evenHz : 0u);
}

extern "C" int elden_wlan_power_ready(const void *provider, uint64_t epoch)
{
    if (!gPlat || provider != gPlat || !epoch || epoch != gPlat->wlanEpoch || !gPlat->rootPowerReady)
        return -19;
    return elden_wcn_shared_check(&gPlat->wcnShared, EldenWcnWlan, epoch);
}

extern "C" int elden_wlan_power_cpr(const void *provider, uint64_t epoch,
                                    const EldenWcnPmuParam *params, size_t count)
{
    if (!gPlat || provider != gPlat || !epoch || epoch != gPlat->wlanEpoch)
        return -19;
    int rc = elden_wcn_shared_cpr(&gPlat->wcnShared, EldenWcnWlan, epoch, params, count);
    printf("ELDEN-WIFI-P2: QMI OL-CPR count=%zu rc=%d\n", count, rc);
    return rc;
}

extern "C" int elden_wifi_runtime_bind(void *consumer)
{
    if (!gPlat || !consumer) return -22;
    int rc = elden_wlan_qmi_bind(static_cast<struct device *>(consumer), gPlat, gPlat->wlanEpoch);
    printf("ELDEN-WIFI-P2: runtime_bind rc=%d\n", rc);
    return rc;
}

extern "C" int elden_wifi_runtime_unbind(void *consumer)
{
    if (!gPlat || !consumer) return -22;
    int rc = elden_wlan_qmi_unbind(static_cast<struct device *>(consumer), gPlat, gPlat->wlanEpoch);
    printf("ELDEN-WIFI-P2: runtime_unbind rc=%d\n", rc);
    return rc;
}

extern "C" int elden_wifi_runtime_enable_master(void)
{
    if (!gPlat) return -19;
    int rc = elden_pcie_cfg_master(&gPlat->pcieCfg, true);
    printf("ELDEN-WIFI-P2: enable_master rc=%d\n", rc);
    return rc;
}

extern "C" void native_wifi_logf(int level, const char *fmt, ...)
{
    char line[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    printf("ELDEN-WIFI-NET[%d]: %s\n", level, line);
}

extern "C" int sheng_wifi_file(const char *, const uint8_t **data, size_t *size)
{
    if (data) *data = nullptr;
    if (size) *size = 0;
    return -2;
}

extern "C" void sheng_wifi_wake(void)
{
    if (gPlat) msiWakeCb(gPlat);
}

extern "C" __attribute__((weak)) int boot_kthread_report(const char *, char *out, unsigned size)
{
    if (out && size) out[0] = 0;
    return -1;
}

extern "C" __attribute__((weak)) unsigned boot_cpu_kick(char *out, unsigned size)
{
    if (out && size) out[0] = 0;
    return 0;
}

/* Round 39: Lock-free, DAIF=0xf-safe Wi-Fi S2Idle wake hooks called from elden_usb_console.c
 * inside sleepBootWait() (prepare / should_wake / restore) and USB Safety Guard. */
extern "C" uint32_t elden_wifi_s2idle_can_wake(void)
{
    WifiPlatform *p = gPlat;
    if (!p || !p->endpointConfirmed || nw_wifi_stats.stage < 4u) return 0u;
    if (!__atomic_load_n(&p->pmWowEnabled, __ATOMIC_ACQUIRE)) return 0u;
    uint32_t cap = 0u;
    if (p->pcieGlobalAttached) cap |= 1u;
    if (p->pcieClkreqAttached) cap |= 2u;
    if (p->pcieWakePinAttached) cap |= 4u;
    return cap;
}

extern "C" uint32_t elden_wifi_s2idle_arm_irq(uint32_t enable)
{
    WifiPlatform *p = gPlat;
    if (!p || !p->endpointConfirmed) return 0u;
    const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;

    if (enable != 0u) {
        if (__atomic_load_n(&p->pmSleepState, __ATOMIC_ACQUIRE) != 1u) return 0u;
        const uint32_t parfSt = p->pcieWin[EldenPcieParf].va ? p->pcieWin[EldenPcieParf].rd32(0x224u) : 0u;
        const uint32_t rtSta = p->pcieWin[EldenPcieDbi].va ? p->pcieWin[EldenPcieDbi].rd32(rcCapOff + 0x20u) : 0u;
        /* Pre-sleep race guard: if PME is ALREADY pending, abort sleep WITHOUT clearing BIT(16)! */
        if ((parfSt & 0x00010000u) || (rtSta & 0x00010000u)) {
            return (1u << 31);
        }
        uint32_t bits = 0u;
        if (p->pcieWin[EldenPcieParf].va) {
            const uint32_t curMsk = p->pcieWin[EldenPcieParf].rd32(0x22cu);
            if (!p->parfMaskSaved) p->parfMaskSaved = curMsk & ~0x00010000u;
            /* Unmask ONLY BIT(16) (PM_PME -> INTID 172), preserving bits 22..30 MSI intact. */
            p->pcieWin[EldenPcieParf].wr32(0x22cu, curMsk | 0x00010000u);
            if (p->pcieGlobalAttached) bits |= 1u;
        }
        if (p->pciePinsWin.va) {
            /* GPIO 103 (PCIE0_CLKREQ#, +0x1000): respect hw/pcie/Pins.h:21,36!
             * NEVER set BIT(0) (INTR_ENABLE) and NEVER touch CTL (+0x1000).
             * ONLY set BIT(7) (INTR_WAKEUP_ENABLE) when pad IN == 1 (L1.2 idle). */
            const uint32_t g103In = p->pciePinsWin.rd32(0x1004u) & 1u;
            if (g103In == 1u) {
                const uint32_t cfg103 = p->pciePinsWin.rd32(0x1008u);
                p->pciePinsWin.wr32(0x1008u, (cfg103 & ~1u) | (1u << 7));
                __atomic_store_n(&p->g103ArmedInSleep, 1u, __ATOMIC_RELEASE);
                if (p->pcieClkreqAttached) bits |= 2u;
            } else {
                __atomic_store_n(&p->g103ArmedInSleep, 0u, __ATOMIC_RELEASE);
                __atomic_add_fetch(&p->g103BusyAtSleep, 1u, __ATOMIC_RELAXED);
            }
            /* GPIO 104 (PCIE0_WAKE#, +0x2000): set BIT(7) (INTR_WAKEUP_ENABLE) when IN == 1. */
            const uint32_t g104In = p->pciePinsWin.rd32(0x2004u) & 1u;
            if (g104In == 1u) {
                const uint32_t cfg104 = p->pciePinsWin.rd32(0x2008u);
                p->pciePinsWin.wr32(0x2008u, (cfg104 & ~1u) | (1u << 7));
                __atomic_store_n(&p->g104ArmedInSleep, 1u, __ATOMIC_RELEASE);
                if (p->pcieWakePinAttached) bits |= 4u;
            } else {
                __atomic_store_n(&p->g104ArmedInSleep, 0u, __ATOMIC_RELEASE);
            }
        }
        return bits;
    }

    /* enable == 0 (restore path, DAIF=0xf, before GICD_ISENABLER restore): mask PARF BIT(16) and clear BIT(7). */
    if (p->pcieWin[EldenPcieParf].va) {
        const uint32_t curMsk = p->pcieWin[EldenPcieParf].rd32(0x22cu);
        if (curMsk & 0x00010000u) {
            p->pcieWin[EldenPcieParf].wr32(0x22cu, curMsk & ~0x00010000u);
        }
    }
    if (p->pciePinsWin.va) {
        const uint32_t cfg103 = p->pciePinsWin.rd32(0x1008u);
        if (cfg103 & ((1u << 7) | 1u)) {
            p->pciePinsWin.wr32(0x1008u, cfg103 & ~((1u << 7) | 1u));
        }
        const uint32_t cfg104 = p->pciePinsWin.rd32(0x2008u);
        if (cfg104 & ((1u << 7) | 1u)) {
            p->pciePinsWin.wr32(0x2008u, cfg104 & ~((1u << 7) | 1u));
        }
    }
    __atomic_store_n(&p->g103ArmedInSleep, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&p->g104ArmedInSleep, 0u, __ATOMIC_RELEASE);
    return 0u;
}

extern "C" int elden_wifi_s2idle_poll_pending(void)
{
    WifiPlatform *p = gPlat;
    if (!p || !p->endpointConfirmed || __atomic_load_n(&p->pmSleepState, __ATOMIC_ACQUIRE) != 1u) return 0;
    const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;
    if (p->pcieWin[EldenPcieParf].va && (p->pcieWin[EldenPcieParf].rd32(0x224u) & 0x00010000u)) return 1;
    if (p->pcieWin[EldenPcieDbi].va && (p->pcieWin[EldenPcieDbi].rd32(rcCapOff + 0x20u) & 0x00010000u)) return 1;
    if (p->pciePinsWin.va) {
        if (__atomic_load_n(&p->g103ArmedInSleep, __ATOMIC_ACQUIRE) && !(p->pciePinsWin.rd32(0x1004u) & 1u)) return 1;
        if (__atomic_load_n(&p->g104ArmedInSleep, __ATOMIC_ACQUIRE) && !(p->pciePinsWin.rd32(0x2004u) & 1u)) return 1;
    }
    return 0;
}

extern "C" void elden_wifi_dump_wake_pins(void)
{
    WifiPlatform *p = gPlat;
    if (!p || !p->pciePinsWin.va) {
        printf("ELDEN-WIFI-REGS: pciePinsWin not mapped\n");
        return;
    }
    const uint32_t g103Ctl = p->pciePinsWin.rd32(0x1000u);
    const uint32_t g103Io  = p->pciePinsWin.rd32(0x1004u);
    const uint32_t g103Cfg = p->pciePinsWin.rd32(0x1008u);
    const uint32_t g103St  = p->pciePinsWin.rd32(0x100cu);
    const uint32_t g104Ctl = p->pciePinsWin.rd32(0x2000u);
    const uint32_t g104Io  = p->pciePinsWin.rd32(0x2004u);
    const uint32_t g104Cfg = p->pciePinsWin.rd32(0x2008u);
    const uint32_t g104St  = p->pciePinsWin.rd32(0x200cu);
    const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;
    const uint32_t parfSt  = p->pcieWin[EldenPcieParf].va ? p->pcieWin[EldenPcieParf].rd32(0x224u) : 0u;
    const uint32_t parfMsk = p->pcieWin[EldenPcieParf].va ? p->pcieWin[EldenPcieParf].rd32(0x22cu) : 0u;
    uint32_t rtSta = 0u;
    if (p->pcieWin[EldenPcieDbi].va) (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x20u, &rtSta);
    printf("ELDEN-WIFI-REGS: g103=(ctl=%03x in=%u cfg=%03x[wkPres=%u,wkEn=%u,en=%u] st=%u irq750=%u busy=%u) "
           "g104=(ctl=%03x in=%u cfg=%03x[wkPres=%u,wkEn=%u,en=%u] st=%u irq751=%u irq240=%u) "
           "parf=(st=%08x msk=%08x) rtsta=%08x d3=%u(%ums) pat=0x%x lastWow=%u\n",
           g103Ctl & 0xfffu, g103Io & 1u, g103Cfg & 0xfffu,
           (g103Cfg >> 6) & 1u, (g103Cfg >> 7) & 1u, g103Cfg & 1u, g103St & 1u,
           p->g103WakeIrqCount, p->g103BusyAtSleep,
           g104Ctl & 0xfffu, g104Io & 1u, g104Cfg & 0xfffu,
           (g104Cfg >> 6) & 1u, (g104Cfg >> 7) & 1u, g104Cfg & 1u, g104St & 1u,
           p->g104WakeIrqCount, p->g104IrqCount,
           parfSt, parfMsk, rtSta,
           __atomic_load_n(&p->pmD3Enabled, __ATOMIC_ACQUIRE),
           __atomic_load_n(&p->pmD3DelayMs, __ATOMIC_ACQUIRE),
           p->pmWowPatMask,
           __atomic_load_n(&p->lastWowReason, __ATOMIC_ACQUIRE));
}

extern "C" int elden_wifi_system_sleep(uint32_t suspend)
{
    WifiPlatform *p = gPlat;
    if (!p || !p->endpointConfirmed || nw_wifi_stats.stage < 4u) return 0;
    if (suspend) {
        if (!__atomic_load_n(&p->pmWowEnabled, __ATOMIC_ACQUIRE)) return 0;
        if (__atomic_load_n(&p->pmSleepState, __ATOMIC_ACQUIRE) != 0u) return 0;
        uint32_t expected = 0u;
        if (!__atomic_compare_exchange_n(&p->pmSleepReq, &expected, 3u,
                                         false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return -16;
        __atomic_store_n(&p->pmSleepRc, -110, __ATOMIC_RELEASE);
        __atomic_store_n(&p->pmSleepReq, 1u, __ATOMIC_RELEASE);
        msiWakeCb(p);
        for (unsigned i = 0; i < 1200u; ++i) {
            if (__atomic_load_n(&p->pmSleepReq, __ATOMIC_ACQUIRE) == 0u)
                return __atomic_load_n(&p->pmSleepRc, __ATOMIC_ACQUIRE);
            IOSleep(5);
        }
        printf("ELDEN-WIFI-PM: sys_suspend timeout\n");
        __atomic_store_n(&p->pmSleepReq, 0u, __ATOMIC_RELEASE);
        return -110;
    } else {
        if (__atomic_load_n(&p->pmSleepState, __ATOMIC_ACQUIRE) == 0u) return 0;
        uint32_t expected = 0u;
        if (!__atomic_compare_exchange_n(&p->pmSleepReq, &expected, 3u,
                                         false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return -16;
        __atomic_store_n(&p->pmSleepRc, -110, __ATOMIC_RELEASE);
        __atomic_store_n(&p->pmSleepReq, 2u, __ATOMIC_RELEASE);
        msiWakeCb(p);
        for (unsigned i = 0; i < 1200u; ++i) {
            if (__atomic_load_n(&p->pmSleepReq, __ATOMIC_ACQUIRE) == 0u)
                return __atomic_load_n(&p->pmSleepRc, __ATOMIC_ACQUIRE);
            IOSleep(5);
        }
        printf("ELDEN-WIFI-PM: sys_resume timeout\n");
        __atomic_store_n(&p->pmSleepReq, 0u, __ATOMIC_RELEASE);
        return -110;
    }
}

extern "C" void elden_wifi_pm_command(const char *args)
{
    WifiPlatform *p = gPlat;
    if (!p || !p->endpointConfirmed) {
        printf("ELDEN-WIFI-PM: not ready\n");
        return;
    }
    if (args && !strncmp(args, "wow ", 4)) {
        const uint32_t on = (args[4] == '1') ? 1u : 0u;
        __atomic_store_n(&p->pmWowEnabled, on, __ATOMIC_RELEASE);
        printf("ELDEN-WIFI-PM: wow=%u\n", on);
        return;
    }
    if (args && !strncmp(args, "d3delay ", 8)) {
        uint32_t ms = 0u;
        for (const char *q = args + 8; *q >= '0' && *q <= '9'; ++q) ms = ms * 10u + (uint32_t)(*q - '0');
        if (ms > 2000u) ms = 2000u;
        __atomic_store_n(&p->pmD3DelayMs, ms, __ATOMIC_RELEASE);
        printf("ELDEN-WIFI-PM: d3delay=%ums\n", ms);
        return;
    }
    if (args && !strncmp(args, "d3 ", 3)) {
        const uint32_t on = (args[3] == '1') ? 1u : 0u;
        __atomic_store_n(&p->pmD3Enabled, on, __ATOMIC_RELEASE);
        printf("ELDEN-WIFI-PM: d3=%u\n", on);
        return;
    }
    if (args && !strncmp(args, "wowcfg ", 7)) {
        uint32_t flg = p->pmWowFlags, ev = p->pmWowExtraEv, pat = p->pmWowPatMask;
        const char *q = args + 7;
        auto parseHex = [](const char **sp, uint32_t *out) -> bool {
            const char *s = *sp;
            while (*s == ' ') ++s;
            if (!*s) return false;
            if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
            uint32_t v = 0;
            bool any = false;
            while ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f') || (*s >= 'A' && *s <= 'F')) {
                uint32_t d = (*s <= '9') ? (uint32_t)(*s - '0') : ((*s >= 'a') ? (uint32_t)(*s - 'a' + 10) : (uint32_t)(*s - 'A' + 10));
                v = (v << 4) | d;
                ++s;
                any = true;
            }
            if (!any) return false;
            *out = v;
            *sp = s;
            return true;
        };
        if (parseHex(&q, &flg)) {
            (void)parseHex(&q, &ev);
            (void)parseHex(&q, &pat);
            p->pmWowFlags = flg; p->pmWowExtraEv = ev; p->pmWowPatMask = pat;
            nw_wifi_pm_config(flg, ev, pat);
            printf("ELDEN-WIFI-PM: wowcfg flags=0x%x ev=0x%x pat=0x%x\n", flg, ev, pat);
        } else {
            printf("ELDEN-WIFI-PM: wowcfg usage: wifipm wowcfg <flags_hex> [ev_hex] [pat_hex]\n");
        }
        return;
    }
    if (args && !strcmp(args, "regs")) {
        elden_wifi_dump_wake_pins();
        return;
    }
    if (args && !strcmp(args, "suspend")) {
        const int rc = elden_wifi_system_sleep(1u);
        printf("ELDEN-WIFI-PM: manual suspend rc=%d state=%u\n", rc, __atomic_load_n(&p->pmSleepState, __ATOMIC_ACQUIRE));
        return;
    }
    if (args && !strcmp(args, "resume")) {
        const int rc = elden_wifi_system_sleep(0u);
        printf("ELDEN-WIFI-PM: manual resume rc=%d state=%u\n", rc, __atomic_load_n(&p->pmSleepState, __ATOMIC_ACQUIRE));
        return;
    }
    if (args && !strncmp(args, "ps ", 3)) {
        const int on = (args[3] == '1') ? 1 : 0;
        nw_wifi_set_power_save(on, 100);
        msiWakeCb(p);
        printf("ELDEN-WIFI-PM: set ps=%d queued\n", on);
        return;
    }
    if (args && !strncmp(args, "aspm ", 5)) {
        const bool on = (args[5] == '1');
        const int rc = setPcieAspmL1(p, on, true);
        printf("ELDEN-WIFI-PM: set aspm=%u rc=%d\n", on ? 1u : 0u, rc);
        return;
    }
    if (args && !strncmp(args, "l1ss ", 5)) {
        const unsigned lvl = (args[5] >= '0' && args[5] <= '2') ? (unsigned)(args[5] - '0') : 0u;
        p->l1ssManual = true;
        (void)setPcieL1ss(p, lvl);
        return;
    }
    if (args && !strncmp(args, "floor ", 6)) {
        uint32_t req = 0xffffffffu;
        if (!strcmp(args + 6, "auto")) req = 3u;
        else if (args[6] >= '0' && args[6] <= '2') req = (uint32_t)(args[6] - '0');
        if (req != 0xffffffffu) {
            __atomic_store_n(&p->pcieFloorReq, req, __ATOMIC_RELEASE);
            msiWakeCb(p);
            printf("ELDEN-WIFI-PM: floor req=%u queued\n", req);
        } else {
            printf("ELDEN-WIFI-PM: floor usage: wifipm floor <0|1|2|auto>\n");
        }
        return;
    }
    /* Read RC-side LTSSM/PARF/TLMM FIRST without waking the EP from PCIe L1/M3. */
    uint32_t dbg0 = 0, parfLtssm = 0, parfPm = 0, parfInt = 0, rcLnk = 0, rcRtSta = 0, epLnk = 0, mhistat = 0;
    const uint32_t rcCapOff = p->pcieRoot.root_pcie_cap ? p->pcieRoot.root_pcie_cap : 0x70u;
    (void)p->pcieWin[EldenPcieDbi].rd32Checked(0x728u, &dbg0);
    (void)p->pcieWin[EldenPcieParf].rd32Checked(0x1b0u, &parfLtssm);
    (void)p->pcieWin[EldenPcieParf].rd32Checked(0x20u, &parfPm);
    (void)p->pcieWin[EldenPcieParf].rd32Checked(0x224u, &parfInt);
    (void)p->pcieWin[EldenPcieDbi].rd32Checked(0x80u, &rcLnk);
    (void)p->pcieWin[EldenPcieDbi].rd32Checked(rcCapOff + 0x20u, &rcRtSta);
    const uint32_t g104In = p->pciePinsWin.va ? (p->pciePinsWin.rd32(0x2004u) & 1u) : 9u;
    const uint32_t g104St = p->pciePinsWin.va ? (p->pciePinsWin.rd32(0x200cu) & 1u) : 9u;
    char pmStats[96] = {};
    nw_wifi_pm_stats(pmStats, sizeof(pmStats));
    if (args && !strcmp(args, "probe")) {
        (void)p->pcieWin[EldenPcieConfig].rd32Checked(0x80u, &epLnk);
        if (p->bar0Win.va) (void)p->bar0Win.rd32Checked(0x48u, &mhistat);
        printf("ELDEN-WIFI-PM: mask=0x%x aspm=%u floor=%u wow=%u susp=%u/%u ltssm=%02x parf=%08x pm=%02x rc=%08x ep=%08x mhi=%04x msi=%u glbl=%u/%u g104=%u/%u/%u rtsta=%08x pint=%08x %s\n",
               p->wifiPmMask, p->aspmEnabled ? 1u : 0u, p->pcieFloorCur,
               __atomic_load_n(&p->pmWowEnabled, __ATOMIC_ACQUIRE), p->pmSuspendCount, p->pmResumeCount,
               dbg0 & 0x3fu, parfLtssm, parfPm & 0xffu,
               rcLnk, epLnk, mhistat & 0xffffu, p->pcieMsi.irq_count,
               p->pcieGlobalIrqCount, p->pcieGlobalStorm, g104In, g104St, p->g104IrqCount,
               rcRtSta, parfInt, pmStats);
    } else {
        printf("ELDEN-WIFI-PM: mask=0x%x aspm=%u floor=%u wow=%u susp=%u/%u ltssm=%02x parf=%08x pm=%02x rc=%08x msi=%u glbl=%u/%u g104=%u/%u/%u rtsta=%08x pint=%08x %s\n",
               p->wifiPmMask, p->aspmEnabled ? 1u : 0u, p->pcieFloorCur,
               __atomic_load_n(&p->pmWowEnabled, __ATOMIC_ACQUIRE), p->pmSuspendCount, p->pmResumeCount,
               dbg0 & 0x3fu, parfLtssm, parfPm & 0xffu,
               rcLnk, p->pcieMsi.irq_count,
               p->pcieGlobalIrqCount, p->pcieGlobalStorm, g104In, g104St, p->g104IrqCount,
               rcRtSta, parfInt, pmStats);
    }
}

extern "C" void elden_wifi_probe(void)
{
    unsigned mode = 0;
    if (!PE_parse_boot_argn("wifi", &mode, sizeof(mode)) || mode == 0 || mode > 3) return;
    if (__atomic_exchange_n(&gWifiStarted, 1u, __ATOMIC_ACQ_REL) != 0) return;
    /* Publish /chosen/mac-address-wifi0 and /arm-io/wlan/local-mac-address synchronously
     * BEFORE launchd/MobileGestalt starts so Settings -> Wi-Fi and wifid WifiAddressData work. */
    uint8_t earlyMac[6] = {};
    rtBoardMac(earlyMac);
    thread_t t = nullptr;
    if (kernel_thread_start(wifiWorker, (void *)(uintptr_t)mode, &t) == KERN_SUCCESS)
        thread_deallocate(t);
    else
        printf("ELDEN-WIFI: failed to start worker thread\n");
}

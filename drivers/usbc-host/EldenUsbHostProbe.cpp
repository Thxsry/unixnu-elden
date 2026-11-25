/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8750P (TB322FC / elden) USB-C Host OTG (xHCI) Phase 1 kernel probe for iPadOS 27.2.1 (24B156).
 *
 * Safety & footprint invariants:
 *   1. 100% INERT unless /chosen elden-usb-host >= 1 OR boot-arg elden-usb-host >= 1.
 *   2. Safety guard: refuses to mutate DWC3 if elden-usb-early is enabled (preserving ELDEN-XNU
 *      USB gadget console!) unless explicit elden-usb-host=2 override is set; mode=1 performs
 *      strictly read-only DWC3/xHCI/GPIO29/PTN3222DUK survey without disturbing active gadget.
 *   3. Zero static C++ constructors (__GLOBAL__sub_I_); zero FP/SIMD (-mgeneral-regs-only).
 *   4. ALL runtime state heap-allocated via IOMallocZeroData (__DATA_rw <= 64 B).
 *   5. GCC+0x52008 votes serialized via exact shared weak sm8750_gcc_vote_owner (tag 'USBH'). */
#include "EldenUsbHostProbe.h"
#include "EldenUsbHostHw.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
extern int elden_usb_console_release(void) __attribute__((weak_import));
extern int elden_usb_console_reclaim(void) __attribute__((weak_import));
}

namespace {

constexpr uint32_t kDmaPageBytes = 4096u;
constexpr uint8_t  kPhase1MaxSlots = 32u;

struct UsbHostProbeState {
    unsigned mode;
    unsigned requestedPort;
    bool usbEarlyEnabled;
    bool consoleReleased;

    IOMemoryMap *maps[EldenUsbHostWinCount];
    uintptr_t bases[EldenUsbHostWinCount];
    uint32_t sizes[EldenUsbHostWinCount];

    IOBufferMemoryDescriptor *dcbaaBuf;
    IOBufferMemoryDescriptor *crcrBuf;

    EldenUsbHostHw hw;
    EldenDwc3Survey survey;
    EldenUsbMuxState mux;
    EldenPtn3222State ptn;
    EldenXhciCaps caps;
    EldenXhciPortStatus ports[8];
    EldenXhciPortResetResult resetResult;
};

static volatile uint32_t gStarted;

static unsigned readConfigU32(const char *key, unsigned fallback)
{
    unsigned v = fallback;
    DTEntry chosen = nullptr;
    if (key && SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
        const void *prop = nullptr;
        unsigned int size = 0;
        if (SecureDTGetProperty(chosen, key, &prop, &size) == kSuccess &&
            prop && size >= sizeof(uint32_t)) {
            uint32_t raw = 0;
            memcpy(&raw, prop, sizeof(raw));
            return (unsigned)raw;
        }
    }
    if (key && PE_parse_boot_argn(key, &v, sizeof(v))) return v;
    return fallback;
}

static void unmapWindows(UsbHostProbeState *st)
{
    for (unsigned i = 0; i < EldenUsbHostWinCount; ++i) {
        OSSafeReleaseNULL(st->maps[i]);
        st->bases[i] = 0;
        st->sizes[i] = 0;
    }
}

static bool mapWindows(UsbHostProbeState *st)
{
    static const struct {
        uint64_t pa;
        uint32_t mapBytes;
        uint32_t pageOff;
        uint32_t winBytes;
    } kWinDesc[EldenUsbHostWinCount] = {
        [EldenUsbHostWinDwc3]    = { ELDEN_USBH_DWC3_PA,          ELDEN_USBH_DWC3_BYTES,    0u,                           ELDEN_USBH_DWC3_BYTES     },
        [EldenUsbHostWinQscratch]= { ELDEN_USBH_QSCRATCH_PAGE_PA, 0x1000u,                  ELDEN_USBH_QSCRATCH_PAGE_OFF, ELDEN_USBH_QSCRATCH_BYTES },
        [EldenUsbHostWinGcc]     = { ELDEN_USBH_GCC_PA,           ELDEN_USBH_GCC_BYTES,     0u,                           ELDEN_USBH_GCC_BYTES      },
        [EldenUsbHostWinTlmmMux] = { ELDEN_USBH_TLMM_MUX_PA,      ELDEN_USBH_GPIO_STRIDE,   0u,                           ELDEN_USBH_GPIO_STRIDE    },
        [EldenUsbHostWinI2c5Se]  = { ELDEN_USBH_I2C5_SE_PA,       ELDEN_USBH_I2C5_SE_BYTES, 0u,                           ELDEN_USBH_I2C5_SE_BYTES  },
        [EldenUsbHostWinI2c5Sda] = { ELDEN_USBH_TLMM_I2C5_SDA_PA, ELDEN_USBH_GPIO_STRIDE,   0u,                           ELDEN_USBH_GPIO_STRIDE    },
        [EldenUsbHostWinI2c5Scl] = { ELDEN_USBH_TLMM_I2C5_SCL_PA, ELDEN_USBH_GPIO_STRIDE,   0u,                           ELDEN_USBH_GPIO_STRIDE    },
    };

    for (unsigned i = 0; i < EldenUsbHostWinCount; ++i) {
        IODeviceMemory *mem = IODeviceMemory::withRange(kWinDesc[i].pa, kWinDesc[i].mapBytes);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        const uintptr_t va = map ? map->getVirtualAddress() : 0;
        if (!va || (va & 3u) || map->getPhysicalAddress() != kWinDesc[i].pa ||
            map->getLength() < kWinDesc[i].mapBytes) {
            OSSafeReleaseNULL(map);
            unmapWindows(st);
            return false;
        }
        st->maps[i]  = map;
        st->bases[i] = va + kWinDesc[i].pageOff;
        st->sizes[i] = kWinDesc[i].winBytes;
    }
    return true;
}

static uint32_t hwRead32(void *ctx, enum EldenUsbHostWin w, uint32_t off)
{
    auto *st = static_cast<UsbHostProbeState *>(ctx);
    const unsigned idx = (unsigned)w;
    if (idx >= EldenUsbHostWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return UINT32_MAX;
    }
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return v;
}

static void hwWrite32(void *ctx, enum EldenUsbHostWin w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<UsbHostProbeState *>(ctx);
    const unsigned idx = (unsigned)w;
    if (idx >= EldenUsbHostWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return;
    }
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(st->bases[idx] + off) : "memory");
}

static void hwDelayUs(void *, unsigned us)
{
    if (us >= 2000u) IOSleep(us / 1000u);
    else IODelay(us);
}

static void hwBarrier(void *)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static int hwGccLock(void *, bool acquire)
{
    if (!acquire) {
        uint32_t expected = ELDEN_USBH_GCC_OWNER_TAG;
        return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED)
                   ? ELDEN_USBH_OK
                   : ELDEN_USBH_ERR_BUSY;
    }
    for (unsigned i = 0; i < 500u; ++i) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected,
                                        ELDEN_USBH_GCC_OWNER_TAG, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return ELDEN_USBH_OK;
        }
        IODelay(10);
    }
    return ELDEN_USBH_ERR_BUSY;
}

static void logSurvey(const UsbHostProbeState *st, int dwcRc, int muxRc, int xhciRc, int ptnRc)
{
    printf("ELDEN-USBH: survey mode=%u early=%u dwc_rc=%d pwr=%u clk=%u snpsid=%08x ver=%08x gctl=%08x prtcap=%u gsts=%08x qs_hs=%08x qs_ss=%08x\n",
           st->mode, (unsigned)st->usbEarlyEnabled, dwcRc,
           (unsigned)st->survey.power_on, (unsigned)st->survey.core_clocks_on,
           st->survey.snpsid, st->survey.ver_number, st->survey.gctl,
           st->survey.prtcapdir, st->survey.gsts,
           st->survey.qs_hs_phy_ctrl, st->survey.qs_ss_phy_ctrl);

    printf("ELDEN-USBH: mux_rc=%d gpio29 cfg=%08x io=%08x oe=%u lvl=%u port=%s | ptn_rc=%d id=%06x(%u) tune=%02x/%02x/%02x/%02x xfers=%u/%u\n",
           muxRc, st->mux.cfg_reg, st->mux.in_out_reg, (unsigned)st->mux.oe_driven,
           (unsigned)st->mux.level,
           (st->mux.port == EldenUsbPortShortEdge) ? "short-edge" : "long-edge",
           ptnRc, st->ptn.id24, (unsigned)st->ptn.id_valid,
           (unsigned)st->ptn.tune_06, (unsigned)st->ptn.tune_07,
           (unsigned)st->ptn.tune_08, (unsigned)st->ptn.tune_0a,
           st->hw.i2c5_transfers, st->hw.i2c5_failures);

    printf("ELDEN-USBH: xhci_rc=%d caplen=%#x ver=%04x slots=%u intrs=%u ports=%u ac64=%u sp=%u dboff=%#x rtsoff=%#x\n",
           xhciRc, (unsigned)st->caps.caplength, (unsigned)st->caps.hciversion,
           (unsigned)st->caps.max_slots, (unsigned)st->caps.max_intrs,
           (unsigned)st->caps.max_ports, (unsigned)st->caps.ac64,
           (unsigned)st->caps.max_scratchpad_bufs, st->caps.dboff, st->caps.rtsoff);
}

static void logRootPorts(UsbHostProbeState *st, const char *tag)
{
    if (!st->caps.valid) return;
    const uint8_t count = (st->caps.max_ports > 8u) ? 8u : st->caps.max_ports;
    for (uint8_t p = 0; p < count; ++p) {
        int rc = elden_usbh_xhci_read_portsc(&st->hw, p, &st->ports[p]);
        if (rc == ELDEN_USBH_OK) {
            const EldenXhciPortStatus &ps = st->ports[p];
            printf("ELDEN-USBH: %s port[%u] raw=%08x ccs=%u ped=%u pr=%u pp=%u pls=%u spd=%u csc=%u prc=%u\n",
                   tag, (unsigned)p, ps.raw, (unsigned)ps.ccs, (unsigned)ps.ped,
                   (unsigned)ps.pr, (unsigned)ps.pp, (unsigned)ps.pls,
                   (unsigned)ps.speed, (unsigned)ps.csc, (unsigned)ps.prc);
        }
    }
}

static IOBufferMemoryDescriptor *allocDmaPage(uint64_t *outPa)
{
    IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
            IOOptionBits(kIOMemoryMapperNone),
        kDmaPageBytes, kDmaPageBytes);
    if (!buf) return nullptr;
    void *va = buf->getBytesNoCopy();
    if (!va) {
        buf->release();
        return nullptr;
    }
    bzero(va, kDmaPageBytes);
    const uint64_t pa = buf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!pa || (pa & 0x3fULL) != 0ULL) {
        buf->release();
        return nullptr;
    }
    *outPa = pa;
    return buf;
}

static void runActiveBringup(UsbHostProbeState *st)
{
    /* If console is active under explicit mode=2 override, hand off cleanly when symbol is linked. */
    if (st->usbEarlyEnabled && elden_usb_console_release) {
        int rel = elden_usb_console_release();
        printf("ELDEN-USBH: override console release rc=%d\n", rel);
        if (rel < 0) {
            printf("ELDEN-USBH: console refused release (%d); aborting active bring-up\n", rel);
            return;
        }
        st->consoleReleased = (rel == 0);
    }

    const enum EldenUsbPort port =
        (st->requestedPort != 0u) ? EldenUsbPortShortEdge : EldenUsbPortLongEdge;
    int muxRc = elden_usbh_mux_select(&st->hw, port);
    printf("ELDEN-USBH: mux select port=%s rc=%d\n",
           (port == EldenUsbPortShortEdge) ? "short-edge" : "long-edge", muxRc);

    int hostRc = elden_usbh_dwc3_set_host_mode(&st->hw, false);
    int capRc  = (hostRc == ELDEN_USBH_OK) ? elden_usbh_xhci_read_caps(&st->hw, &st->caps) : hostRc;
    int rstRc  = (capRc  == ELDEN_USBH_OK) ? elden_usbh_xhci_reset(&st->hw) : capRc;
    printf("ELDEN-USBH: host bringup role_rc=%d cap_rc=%d hcrst_rc=%d\n", hostRc, capRc, rstRc);

    uint64_t dcbaapPa = 0, crcrPa = 0;
    int opRc = rstRc;
    if (opRc == ELDEN_USBH_OK) {
        st->dcbaaBuf = allocDmaPage(&dcbaapPa);
        st->crcrBuf  = allocDmaPage(&crcrPa);
        if (!st->dcbaaBuf || !st->crcrBuf) {
            opRc = -12;
        } else {
            const uint8_t slots = (st->caps.max_slots < kPhase1MaxSlots)
                                      ? st->caps.max_slots
                                      : kPhase1MaxSlots;
            opRc = elden_usbh_xhci_configure_op(&st->hw, slots, dcbaapPa, crcrPa, true);
        }
    }
    int startRc = (opRc == ELDEN_USBH_OK) ? elden_usbh_xhci_start(&st->hw) : opRc;
    printf("ELDEN-USBH: xhci op_rc=%d start_rc=%d dcbaap=%llx crcr=%llx slots=%u\n",
           opRc, startRc, (unsigned long long)dcbaapPa, (unsigned long long)crcrPa,
           st->hw.max_slots_en);

    if (startRc == ELDEN_USBH_OK) {
        IOSleep(100);
        logRootPorts(st, "active");
        const uint8_t count = (st->caps.max_ports > 8u) ? 8u : st->caps.max_ports;
        for (uint8_t p = 0; p < count; ++p) {
            if (st->ports[p].ccs) {
                int prRc = elden_usbh_xhci_port_reset(&st->hw, p, &st->resetResult);
                printf("ELDEN-USBH: port[%u] reset rc=%d state=%u spd=%u pls=%u portsc=%08x->%08x polls=%u\n",
                       (unsigned)p, prRc, (unsigned)st->resetResult.state,
                       (unsigned)st->resetResult.negotiated_speed,
                       (unsigned)st->resetResult.final_pls,
                       st->resetResult.initial_portsc, st->resetResult.final_portsc,
                       st->resetResult.polls_used);
                break;
            }
        }
    }

    int tdRc = elden_usbh_teardown(&st->hw, true);
    printf("ELDEN-USBH: teardown rc=%d\n", tdRc);

    OSSafeReleaseNULL(st->crcrBuf);
    OSSafeReleaseNULL(st->dcbaaBuf);

    if (st->consoleReleased && elden_usb_console_reclaim) {
        int recRc = elden_usb_console_reclaim();
        printf("ELDEN-USBH: console reclaim rc=%d\n", recRc);
        st->consoleReleased = false;
    }
}

static void usbHostWorker(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "elden-usbh-p1");
    auto *st = static_cast<UsbHostProbeState *>(arg);

    /* Wait briefly for Touch SPI4 (Wrap1 SE4) and early boot devices to settle before I2C5 GCC vote. */
    IOSleep(2000);

    const enum EldenUsbHostAction action =
        elden_usbh_policy_evaluate(st->mode, st->usbEarlyEnabled);

    if (action == EldenUsbHostActionRefusedGadgetActive) {
        printf("ELDEN-USBH: REFUSED mode=%u because elden-usb-early=1 (preserving ELDEN-XNU gadget console; pass elden-usb-host=2 to override or =1 for read-only survey)\n",
               st->mode);
        IOFreeData(st, sizeof(*st));
        thread_terminate(current_thread());
        return;
    }

    if (!mapWindows(st)) {
        printf("ELDEN-USBH: mmio map failed mode=%u\n", st->mode);
        IOFreeData(st, sizeof(*st));
        thread_terminate(current_thread());
        return;
    }

    const EldenUsbHostIo hwIo = { st, hwRead32, hwWrite32, hwDelayUs, hwBarrier, hwGccLock };
    (void)elden_usbh_init(&st->hw, &hwIo);

    /* Step 1: Strictly read-only DWC3 / QSCRATCH / xHCI / GPIO29 survey (never disturbs active gadget). */
    const int dwcRc  = elden_usbh_dwc3_survey(&st->hw, &st->survey);
    const int muxRc  = elden_usbh_mux_read(&st->hw, &st->mux);
    const int xhciRc = (dwcRc == ELDEN_USBH_OK) ? elden_usbh_xhci_read_caps(&st->hw, &st->caps) : dwcRc;

    /* Step 2: Non-destructive I2C5 PTN3222DUK repeater survey (independent bus, serialized via sm8750_gcc_vote_owner). */
    int ptnRc = elden_usbh_i2c5_init(&st->hw);
    if (ptnRc == ELDEN_USBH_OK) {
        ptnRc = elden_usbh_ptn3222_read_state(&st->hw, &st->ptn);
        (void)elden_usbh_i2c5_release(&st->hw);
    }

    logSurvey(st, dwcRc, muxRc, xhciRc, ptnRc);
    if (xhciRc == ELDEN_USBH_OK) {
        logRootPorts(st, "survey");
    }

    if (action == EldenUsbHostActionActiveBringup) {
        runActiveBringup(st);
    }

    unmapWindows(st);
    IOFreeData(st, sizeof(*st));
    thread_terminate(current_thread());
}

} // namespace

extern "C" void elden_usb_host_probe(void)
{
    const unsigned mode = readConfigU32("elden-usb-host", 0u);
    if (mode == 0u) return; /* 100% inert by default */
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    auto *st = static_cast<UsbHostProbeState *>(IOMallocZeroData(sizeof(UsbHostProbeState)));
    if (!st) {
        printf("ELDEN-USBH: state alloc failed\n");
        return;
    }
    st->mode = mode;
    st->requestedPort = readConfigU32("elden-usb-host-port", 0u);
    st->usbEarlyEnabled = (readConfigU32("elden-usb-early", 0u) != 0u);

    thread_t thr = THREAD_NULL;
    const kern_return_t kr = kernel_thread_start(usbHostWorker, st, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        printf("ELDEN-USBH: thread start failed kr=%d\n", (int)kr);
        IOFreeData(st, sizeof(*st));
    }
}

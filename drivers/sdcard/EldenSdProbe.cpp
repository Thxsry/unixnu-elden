/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC SM8750P microSD (sdhc_2 @ 0x08804000) kernel orchestrator for iPadOS 27.2.1 (24B156).
 *
 * Safety & footprint invariants:
 *   1. 100% INERT unless /chosen elden-sd >= 1 OR boot-arg elden-sd >= 1.
 *   2. ZERO static C++ constructors (__GLOBAL__sub_I_); ZERO FP/SIMD (-mgeneral-regs-only).
 *   3. All runtime state heap-allocated via IOMallocZeroData (kernel __DATA stays 16 bytes!).
 *   4. RPMh DRV-2 access serialized via exact shared weak `sm8750_rpmh_drv2_owner` (tag 'SDCC').
 *   5. Mode 1 is strictly read-only PIO (zero SMMU writes, zero card writes); Mode 2 publishes
 *      EldenSdBlockDevice (PCI-Express + External + Removable + Ejectable) with hot-plug polling. */

#include "EldenSdProbe.h"
#include "EldenSdBlockDevice.h"
#include "EldenSdHw.h"
#include "EldenSdhciCore.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_rpmh_drv2_owner;
void elden_bind_ncc0(unsigned core);
}

namespace {

static constexpr uint32_t kHotplugPollMs = 250u;
static constexpr uint32_t kDebounceCount = 2u; /* 2 consecutive samples = 500 ms debounce */

struct SdProbeState {
    unsigned mode;
    unsigned cdPol;
    unsigned forcePio;
    bool     dmaReady;
    bool     stopping;

    IOLock      *ctrlLock;
    IOMemoryMap *maps[EldenSdWinCount];
    uintptr_t    bases[EldenSdWinCount];
    uint32_t     sizes[EldenSdWinCount];

    /* Optional SMMU SID 0x540 Stage-1 4K PT + 68 KiB DMA bounce arena (Mode 2 only). */
    IOBufferMemoryDescriptor *ptDesc;
    uint64_t                 *ptVa;
    uint64_t                  ptPa;
    IOBufferMemoryDescriptor *arenaDesc;
    uint8_t                  *arenaVa;

    EldenSdHw    hw;
    EldenSdhci   sd;
    IOService   *platformProvider;
    IOService   *blockDev;
    uint8_t      probeSector[512];
};

static volatile uint32_t gStarted;
static SdProbeState     *gState;

static unsigned readConfigU32(const char *key, unsigned fallback)
{
    unsigned v = fallback;
    DTEntry chosen = nullptr;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
        const void *prop = nullptr;
        unsigned int size = 0u;
        if (SecureDTGetProperty(chosen, key, &prop, &size) == kSuccess &&
            prop && size >= sizeof(uint32_t)) {
            uint32_t raw = 0u;
            memcpy(&raw, prop, sizeof(raw));
            return static_cast<unsigned>(raw);
        }
    }
    if (PE_parse_boot_argn(key, &v, sizeof(v))) return v;
    return fallback;
}

static void cleanInvalDcache(const void *addr, size_t len)
{
    if (!addr || !len) return;
    uint64_t ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 15u);
    uintptr_t p = reinterpret_cast<uintptr_t>(addr) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(addr) + len;
    for (; p < end; p += line) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void unmapWindows(SdProbeState *st)
{
    for (unsigned i = 0u; i < EldenSdWinCount; ++i) {
        OSSafeReleaseNULL(st->maps[i]);
        st->bases[i] = 0u;
        st->sizes[i] = 0u;
    }
}

static bool mapWindows(SdProbeState *st)
{
    static const struct { uint64_t pa; uint32_t bytes; } winDesc[EldenSdWinCount] = {
        [EldenSdWinSdhc2]    = { ELDEN_SD_SDHC2_PA,     ELDEN_SD_SDHC2_BYTES     },
        [EldenSdWinGcc]      = { ELDEN_SD_GCC_PA,       ELDEN_SD_GCC_BYTES       },
        [EldenSdWinTlmmCd]   = { ELDEN_SD_TLMM_CD_PA,   ELDEN_SD_TLMM_CD_BYTES   },
        [EldenSdWinQdsd]     = { ELDEN_SD_QDSD_PA,      ELDEN_SD_QDSD_BYTES      },
        [EldenSdWinCmdDb]    = { ELDEN_SD_CMDDB_PA,     ELDEN_SD_CMDDB_BYTES     },
        [EldenSdWinRpmhDrv2] = { ELDEN_SD_RPMH_DRV2_PA, ELDEN_SD_RPMH_DRV2_BYTES },
        [EldenSdWinSmmu]     = { ELDEN_SD_SMMU_PA,      ELDEN_SD_SMMU_BYTES      },
    };
    for (unsigned i = 0u; i < EldenSdWinCount; ++i) {
        IODeviceMemory *mem = IODeviceMemory::withRange(winDesc[i].pa, winDesc[i].bytes);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        uintptr_t va = map ? map->getVirtualAddress() : 0u;
        if (!va || (va & 3u) || map->getPhysicalAddress() != winDesc[i].pa ||
            map->getLength() < winDesc[i].bytes) {
            OSSafeReleaseNULL(map);
            unmapWindows(st);
            return false;
        }
        st->maps[i] = map;
        st->bases[i] = va;
        st->sizes[i] = winDesc[i].bytes;
    }
    return true;
}

static uint8_t hwRead8(void *ctx, enum EldenSdHwWin w, uint32_t off)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    unsigned idx = static_cast<unsigned>(w);
    if (idx >= EldenSdWinCount || off + 1u > st->sizes[idx] || !st->bases[idx]) return 0xFFu;
    uint32_t v = 0u;
    __asm__ volatile("ldrb %w0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return static_cast<uint8_t>(v);
}

static uint16_t hwRead16(void *ctx, enum EldenSdHwWin w, uint32_t off)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    unsigned idx = static_cast<unsigned>(w);
    if (idx >= EldenSdWinCount || (off & 1u) || off + 2u > st->sizes[idx] || !st->bases[idx]) return 0xFFFFu;
    uint32_t v = 0u;
    __asm__ volatile("ldrh %w0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return static_cast<uint16_t>(v);
}

static uint32_t hwRead32(void *ctx, enum EldenSdHwWin w, uint32_t off)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    unsigned idx = static_cast<unsigned>(w);
    if (idx >= EldenSdWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) return UINT32_MAX;
    uint32_t v = 0u;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return v;
}

static uint64_t hwRead64(void *ctx, enum EldenSdHwWin w, uint32_t off)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    unsigned idx = static_cast<unsigned>(w);
    if (idx >= EldenSdWinCount || (off & 7u) || off + 8u > st->sizes[idx] || !st->bases[idx]) return UINT64_MAX;
    uint64_t v = 0u;
    __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return v;
}

static void hwWrite8(void *ctx, enum EldenSdHwWin w, uint32_t off, uint8_t val)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    unsigned idx = static_cast<unsigned>(w);
    if (idx >= EldenSdWinCount || off + 1u > st->sizes[idx] || !st->bases[idx]) return;
    __asm__ volatile("strb %w0, [%1]\n\tdsb sy" :: "r"(static_cast<uint32_t>(val)), "r"(st->bases[idx] + off) : "memory");
}

static void hwWrite16(void *ctx, enum EldenSdHwWin w, uint32_t off, uint16_t val)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    unsigned idx = static_cast<unsigned>(w);
    if (idx >= EldenSdWinCount || (off & 1u) || off + 2u > st->sizes[idx] || !st->bases[idx]) return;
    __asm__ volatile("strh %w0, [%1]\n\tdsb sy" :: "r"(static_cast<uint32_t>(val)), "r"(st->bases[idx] + off) : "memory");
}

static void hwWrite32(void *ctx, enum EldenSdHwWin w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    unsigned idx = static_cast<unsigned>(w);
    if (idx >= EldenSdWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) return;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(st->bases[idx] + off) : "memory");
}

static void hwWrite64(void *ctx, enum EldenSdHwWin w, uint32_t off, uint64_t val)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    unsigned idx = static_cast<unsigned>(w);
    if (idx >= EldenSdWinCount || (off & 7u) || off + 8u > st->sizes[idx] || !st->bases[idx]) return;
    __asm__ volatile("str %0, [%1]\n\tdsb sy" :: "r"(val), "r"(st->bases[idx] + off) : "memory");
}

static void hwDelayUs(void *, uint32_t us)
{
    if (us >= 2000u) IOSleep(us / 1000u);
    else IODelay(us);
}

static void hwBarrier(void *)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static void hwFlushDcache(void *, const void *va, size_t bytes)
{
    cleanInvalDcache(va, bytes);
}

static int hwRpmhLock(void *, bool acquire)
{
    if (!acquire) {
        __atomic_store_n(&sm8750_rpmh_drv2_owner, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    for (uint32_t i = 0u; i < 200000u; ++i) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected,
                                        ELDEN_SD_RPMH_OWNER_TAG, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return 0;
        }
        IODelay(10u);
    }
    return ELDEN_SD_EBUSY;
}

/* ---------------- Mode 2 SMMU SID 0x540 bounce arena allocation ---------------- */

static void releaseDmaArena(SdProbeState *st)
{
    elden_sd_hw_smmu_teardown(&st->hw);
    if (st->arenaDesc) {
        st->arenaDesc->complete();
        OSSafeReleaseNULL(st->arenaDesc);
    }
    st->arenaVa = nullptr;
    if (st->ptDesc) {
        st->ptDesc->complete();
        OSSafeReleaseNULL(st->ptDesc);
    }
    st->ptVa = nullptr;
    st->ptPa = 0u;
    st->dmaReady = false;
}

static bool setupDmaArena(SdProbeState *st)
{
    const size_t ptBytes = static_cast<size_t>(ELDEN_SD_SMMU_PT_PAGES) * 4096u;
    const size_t arenaBytes = static_cast<size_t>(ELDEN_SD_DMA_TOTAL_PAGES) * 4096u;

    /* Page tables must be physically contiguous across all 3 pages (12 KiB). */
    st->ptDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        ptBytes, 0x000000FFFFFFFFFFULL);
    if (!st->ptDesc || st->ptDesc->prepare() != kIOReturnSuccess) {
        releaseDmaArena(st);
        return false;
    }
    IOByteCount ptSegLen = 0u;
    st->ptPa = st->ptDesc->getPhysicalSegment(0u, &ptSegLen);
    st->ptVa = static_cast<uint64_t *>(st->ptDesc->getBytesNoCopy());
    if (!st->ptVa || !st->ptPa || (st->ptPa & 4095u) || ptSegLen < ptBytes) {
        releaseDmaArena(st);
        return false;
    }

    /* Arena can be scatter-gather 4K pages mapped contiguously at IOVA 0x18000000. */
    st->arenaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut, arenaBytes, 0x000000FFFFFFFFFFULL);
    if (!st->arenaDesc || st->arenaDesc->prepare() != kIOReturnSuccess) {
        releaseDmaArena(st);
        return false;
    }
    st->arenaVa = static_cast<uint8_t *>(st->arenaDesc->getBytesNoCopy());
    if (!st->arenaVa) {
        releaseDmaArena(st);
        return false;
    }
    memset(st->arenaVa, 0, arenaBytes);

    uint64_t pagePas[ELDEN_SD_DMA_TOTAL_PAGES];
    for (uint32_t i = 0u; i < ELDEN_SD_DMA_TOTAL_PAGES; ++i) {
        IOByteCount segLen = 0u;
        uint64_t pa = st->arenaDesc->getPhysicalSegment(static_cast<IOByteCount>(i) * 4096u, &segLen);
        if (!pa || (pa & 4095u) || segLen < 4096u) {
            releaseDmaArena(st);
            return false;
        }
        pagePas[i] = pa;
    }

    uint8_t *dataVa = st->arenaVa;
    auto *descVa = reinterpret_cast<EldenSdhciAdma64Desc *>(st->arenaVa + ELDEN_SD_DMA_DATA_BYTES);
    int rc = elden_sd_hw_smmu_setup(&st->hw, st->ptVa, st->ptPa, ELDEN_SD_SMMU_PT_PAGES,
                                    pagePas, ELDEN_SD_DMA_TOTAL_PAGES, dataVa, descVa);
    if (rc != ELDEN_SD_OK) {
        printf("ELDEN-SD: smmu sid=0x540 setup rc=%d existing_slot=%#x (falling back to PIO)\n",
               rc, st->hw.smmu.existing_smr_slot);
        releaseDmaArena(st);
        return false;
    }

    st->dmaReady = true;
    printf("ELDEN-SD: smmu sid=0x540 ready slot=%u cb=%u asid=%u iova=%#x data=%uK\n",
           st->hw.smmu.smr_slot, st->hw.smmu.cb_index, st->hw.smmu.asid,
           ELDEN_SD_SMMU_IOVA_BASE, ELDEN_SD_DMA_DATA_BYTES / 1024u);
    return true;
}

/* ---------------- Block Device callbacks (serialized by ctrlLock) ---------------- */

static int blkReadBlocks(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    IOLockLock(st->ctrlLock);
    int rc = elden_sdhci_read_blocks(&st->sd, lba, count, buf);
    IOLockUnlock(st->ctrlLock);
    return rc;
}

static int blkWriteBlocks(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    IOLockLock(st->ctrlLock);
    int rc = elden_sdhci_write_blocks(&st->sd, lba, count, buf);
    IOLockUnlock(st->ctrlLock);
    return rc;
}

static int blkSyncCache(void *ctx)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    IOLockLock(st->ctrlLock);
    uint32_t r1 = 0u;
    int rc = elden_sdhci_card_status(&st->sd, &r1);
    IOLockUnlock(st->ctrlLock);
    return rc;
}

static int blkEjectMedia(void *ctx)
{
    auto *st = static_cast<SdProbeState *>(ctx);
    IOLockLock(st->ctrlLock);
    int rc = elden_sdhci_power_down(&st->sd);
    (void)elden_sd_hw_clocks_off(&st->hw);
    IOLockUnlock(st->ctrlLock);
    printf("ELDEN-SD: software eject complete rc=%d\n", rc);
    return rc;
}

/* ---------------- MBR / GPT / FAT signature helper (Phase 1 read-only diagnostic) ---------------- */

static const char *classifyLba0(const uint8_t sec[512])
{
    if (sec[510] != 0x55u || sec[511] != 0xAAu) return "no-55aa";
    if (memcmp(sec + 3, "EXFAT   ", 8) == 0) return "exFAT-superfloppy";
    if (memcmp(sec + 82, "FAT32   ", 8) == 0) return "FAT32-superfloppy";
    for (unsigned p = 0u; p < 4u; ++p) {
        if (sec[446u + p * 16u + 4u] == 0xEEu) return "GPT-protective-MBR";
    }
    return "MBR-partitioned";
}

static IOService *waitForPlatformProvider(unsigned timeoutMs)
{
    for (unsigned elapsed = 0u; elapsed < timeoutMs; elapsed += 100u) {
        OSDictionary *match = IOService::serviceMatching("IOPlatformExpertDevice");
        IOService *svc = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (svc) return svc;
        IOSleep(100u);
    }
    return nullptr;
}

static void sdWorkerThread(void *arg, wait_result_t)
{
    auto *st = static_cast<SdProbeState *>(arg);
    elden_bind_ncc0(2u);

    /* Let UFS root, SourceStorage, and RPMh boot voters settle before probing SDHC2. */
    IOSleep(2000u);

    if (!mapWindows(st)) {
        printf("ELDEN-SD: mmio map failed mode=%u\n", st->mode);
        goto fail_cleanup;
    }

    {
        const EldenSdHwIo hwIo = {
            st, hwRead8, hwRead16, hwRead32, hwRead64,
            hwWrite8, hwWrite16, hwWrite32, hwWrite64,
            hwDelayUs, hwBarrier, hwFlushDcache, hwRpmhLock
        };
        int hrc = elden_sd_hw_init(&st->hw, &hwIo);
        int src = elden_sd_hw_smmu_survey(&st->hw);

        EldenSdhciIo sdIo;
        elden_sd_hw_bind_sdhci_io(&st->hw, &sdIo);

        EldenSdhciConfig cfg;
        cfg.mci_removed = true;
        cfg.max_freq_hz = ELDEN_SD_FREQ_HS_CAP_HZ; /* 37.5 MHz level-shifter cap */
        cfg.use_dma     = false;                   /* Mode 1 always safe PIO */
        cfg.read_only   = (st->mode < 2u);
        cfg.cd_polarity = (st->cdPol == 1u) ? EldenSdCdActiveHigh
                        : (st->cdPol == 2u) ? EldenSdCdForceOn
                                            : EldenSdCdActiveLow;

        if (st->mode >= 2u && !st->forcePio) {
            if (setupDmaArena(st)) cfg.use_dma = true;
        }

        (void)elden_sdhci_init(&st->sd, &sdIo, &cfg);

        bool cdPresent = false;
        uint32_t cdRaw = 0u;
        (void)elden_sdhci_check_cd(&st->sd, &cdPresent, &cdRaw);

        printf("ELDEN-SD: mode=%u hw=%d vrm=(ok=%u l9b=%#x l8b=%#x) cd=(raw=%u pol=%u present=%u) "
               "smmu=(rc=%d idr0=%#x existing=%#x dma=%u)\n",
               st->mode, hrc, (unsigned)st->hw.cmd_db_ready,
               st->hw.vrm_ldob9, st->hw.vrm_ldob8,
               cdRaw, st->cdPol, (unsigned)cdPresent,
               src, st->hw.smmu.idr0, st->hw.smmu.existing_smr_slot, (unsigned)cfg.use_dma);

        if (st->mode == 1u) {
            /* Phase 1 safe read-only probe: enumerate card (if inserted), read LBA 0, never write. */
            if (!cdPresent) {
                (void)elden_sdhci_power_down(&st->sd);
                (void)elden_sd_hw_clocks_off(&st->hw);
                printf("ELDEN-SD: mode=1 no card present, ldob8/ldob9 powered down cleanly\n");
                goto fail_cleanup;
            }

            int prc = elden_sdhci_probe_card(&st->sd);
            printf("ELDEN-SD: probe rc=%d hver=%#x mci=%#x caps=%#x/%#x pwr_acks=%u\n",
                   prc, (unsigned)st->sd.host_version, st->sd.mci_version,
                   st->sd.caps0, st->sd.caps1, st->sd.stats.pwrctl_acks);

            if (prc == ELDEN_SD_OK) {
                const EldenSdCardInfo &c = st->sd.card;
                printf("ELDEN-SD: card mid=%#x pnm=\"%s\" psn=%#x rca=%#x csd_v%u hc=%u "
                       "width=%u hs=%u clk=%uHz sectors=%llu (%llu MiB)\n",
                       (unsigned)c.mid, c.pnm, c.psn, (unsigned)c.rca,
                       (unsigned)(c.csd_structure + 1u), (unsigned)c.high_capacity,
                       (unsigned)c.bus_width, (unsigned)c.high_speed, c.clock_hz,
                       (unsigned long long)c.sector_count,
                       (unsigned long long)(c.capacity_bytes >> 20));

                memset(st->probeSector, 0, sizeof(st->probeSector));
                int rrc = elden_sdhci_read_blocks(&st->sd, 0u, 1u, st->probeSector);
                printf("ELDEN-SD: lba0 read rc=%d sig=%02x%02x kind=%s p0_type=%#x\n",
                       rrc, (unsigned)st->probeSector[510], (unsigned)st->probeSector[511],
                       (rrc == 0) ? classifyLba0(st->probeSector) : "read-err",
                       (unsigned)st->probeSector[450]);
            }
            (void)elden_sdhci_power_down(&st->sd);
            (void)elden_sd_hw_clocks_off(&st->hw);
            goto fail_cleanup;
        }

        /* Mode >= 2: Register and publish EldenSdBlockDevice + debounced hot-plug monitor. */
        st->platformProvider = waitForPlatformProvider(30000u);
        int regRc = st->platformProvider ? elden_sd_block_device_register() : ELDEN_SD_ENODEV;
        if (regRc == 0) {
            const EldenSdBlockOps bops = { st, blkReadBlocks, blkWriteBlocks, blkSyncCache, blkEjectMedia };
            IOService *dev = elden_sd_block_device_create(&bops, false);
            bool att = dev && dev->attach(st->platformProvider);
            bool started = att && dev->start(st->platformProvider);
            printf("ELDEN-SD: blockdev reg=%d create=%u attach=%u start=%u\n",
                   regRc, (unsigned)(dev != nullptr), (unsigned)att, (unsigned)started);
            if (started) {
                st->blockDev = dev;
            } else {
                if (att) dev->detach(st->platformProvider);
                OSSafeReleaseNULL(dev);
            }
        } else {
            printf("ELDEN-SD: blockdev registration skipped rc=%d\n", regRc);
        }

        if (!st->blockDev) {
            (void)elden_sdhci_power_down(&st->sd);
            (void)elden_sd_hw_clocks_off(&st->hw);
            goto fail_cleanup;
        }

        __atomic_store_n(&gState, st, __ATOMIC_RELEASE);

        /* Initial bring-up if card already seated at boot. */
        bool lastStable = false;
        if (cdPresent) {
            IOLockLock(st->ctrlLock);
            int prc = elden_sdhci_probe_card(&st->sd);
            IOLockUnlock(st->ctrlLock);
            if (prc == ELDEN_SD_OK) {
                lastStable = true;
                elden_sd_block_device_set_media(st->blockDev, true, st->sd.card.sector_count,
                                                false, st->sd.card.pnm);
                printf("ELDEN-SD: online \"%s\" %llu MiB %u-bit %uHz dma=%u\n",
                       st->sd.card.pnm, (unsigned long long)(st->sd.card.capacity_bytes >> 20),
                       (unsigned)st->sd.card.bus_width, st->sd.card.clock_hz,
                       (unsigned)st->sd.cfg.use_dma);
            } else {
                printf("ELDEN-SD: boot card probe failed rc=%d\n", prc);
            }
        } else {
            (void)elden_sdhci_power_down(&st->sd);
            (void)elden_sd_hw_clocks_off(&st->hw);
        }

        /* Debounced hot-plug monitor loop (250 ms poll, 2 consecutive samples = 500 ms). */
        uint32_t diffStreak = 0u;
        while (!st->stopping) {
            IOSleep(kHotplugPollMs);
            bool nowPresent = false;
            uint32_t raw = 0u;
            if (elden_sdhci_check_cd(&st->sd, &nowPresent, &raw) != ELDEN_SD_OK) continue;

            if (nowPresent == lastStable) {
                diffStreak = 0u;
                continue;
            }
            if (++diffStreak < kDebounceCount) continue;
            diffStreak = 0u;

            if (nowPresent) {
                IOLockLock(st->ctrlLock);
                int prc = elden_sdhci_probe_card(&st->sd);
                IOLockUnlock(st->ctrlLock);
                if (prc == ELDEN_SD_OK) {
                    lastStable = true;
                    elden_sd_block_device_set_media(st->blockDev, true, st->sd.card.sector_count,
                                                    false, st->sd.card.pnm);
                    printf("ELDEN-SD: hotplug insert \"%s\" %llu MiB %u-bit %uHz\n",
                           st->sd.card.pnm, (unsigned long long)(st->sd.card.capacity_bytes >> 20),
                           (unsigned)st->sd.card.bus_width, st->sd.card.clock_hz);
                } else {
                    printf("ELDEN-SD: hotplug probe failed rc=%d\n", prc);
                }
            } else {
                lastStable = false;
                elden_sd_block_device_set_media(st->blockDev, false, 0u, false, nullptr);
                IOLockLock(st->ctrlLock);
                (void)elden_sdhci_power_down(&st->sd);
                (void)elden_sd_hw_clocks_off(&st->hw);
                IOLockUnlock(st->ctrlLock);
                printf("ELDEN-SD: hotplug remove (rails off, media offline)\n");
            }
        }
    }

    thread_terminate(current_thread());
    return;

fail_cleanup:
    releaseDmaArena(st);
    OSSafeReleaseNULL(st->platformProvider);
    unmapWindows(st);
    if (st->ctrlLock) {
        IOLockFree(st->ctrlLock);
        st->ctrlLock = nullptr;
    }
    IOFreeData(st, sizeof(*st));
    thread_terminate(current_thread());
}

} // namespace

extern "C" void elden_sd_probe(void)
{
    const unsigned mode = readConfigU32("elden-sd", 0u);
    if (mode == 0u) return;
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    auto *st = static_cast<SdProbeState *>(IOMallocZeroData(sizeof(SdProbeState)));
    if (!st) {
        printf("ELDEN-SD: alloc failed\n");
        return;
    }
    st->mode     = mode;
    st->cdPol    = readConfigU32("elden-sd-cd-pol", 0u);
    st->forcePio = readConfigU32("elden-sd-pio", 0u);
    st->ctrlLock = IOLockAlloc();
    if (!st->ctrlLock) {
        IOFreeData(st, sizeof(*st));
        return;
    }

    thread_t thr = THREAD_NULL;
    kern_return_t kr = kernel_thread_start(sdWorkerThread, st, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        printf("ELDEN-SD: thread start failed kr=%d\n", static_cast<int>(kr));
        IOLockFree(st->ctrlLock);
        IOFreeData(st, sizeof(*st));
    }
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual AW88461 Stereo Speakers + WCD9395 Dual Analog Microphones kernel orchestrator (24B156).
 *
 * Bring-up safety invariants:
 *   1. Completely inert unless /chosen or boot-arg elden-audio >= 1 OR elden-mic >= 1.
 *   2. elden-mic == 0 (default) skips ALL WCD9395/SWR2/LPASS/RPMh/TX code and preserves Phase 1C speakers 100%.
 *   3. Zero static C++ initializers; zero large static arrays (runtime state heap-allocated when active).
 *   4. Reuses linked _geni_i2c_* (I2C9 Wrap2 SE1), sm8750_gcc_vote_owner, sm8750_rpmh_drv2_owner, and
 *      sheng_adsp_channel("adsp_apps").
 *   5. SMMU bypass maps audio SIDs 0x1001/1041/1061/1081 ONLY onto free slots >= 9 targeting UFS CB0.
 *   6. Speaker order: PRM MI2S_IBIT (src=7) -> BE GRAPH_START (src=3) -> AW88461 start -> FE GRAPH_START.
 *   7. Mic order: RPMh rails -> GPIO101 reset -> PRM MACRO/DCODEC/TX_MCLK -> LPI/VA/TX/SWR2 -> WCD9395 ->
 *      TX BE(0x4008)/FE(0x4003) START -> settle -> unmute TX DEC0/1 -> RD_SHMEM into DMA +0x8000. */

#include "EldenAudioProbe.h"
#include "EldenAudioDevice.h"
#include "EldenAudioHw.h"
#include "EldenAudioReach.h"
#include "EldenAw88461.h"
#include "EldenWcd9395.h"
#include "ShengAdsp.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t sm8750_rpmh_drv2_owner;
void elden_bind_ncc0(unsigned core);
}

namespace {

static constexpr unsigned kReplySlots  = 16u;
static constexpr unsigned kDmaSlots    = 8u;   /* 8 * 1920 B = 15,360 B inside first 32 KiB of 64 KiB DMA */
static constexpr unsigned kCapDmaSlots = 8u;   /* 8 * 1920 B = 15,360 B inside second 32 KiB (+0x8000) */
static constexpr unsigned kInFlight    = 4u;
static constexpr unsigned kCapInFlight = 4u;

struct CapDoneEntry {
    uint64_t address;
    uint32_t dataBytes;
    uint32_t offset;
    uint32_t status;
};

struct AudioState {
    unsigned mode;
    unsigned toneMode;
    unsigned volume;
    unsigned volMax;
    unsigned ceilingDb;

    /* Built-in WCD9395 microphone config & status (gated behind elden-mic). */
    unsigned micMode;
    unsigned micGain;
    unsigned micChannels;
    bool hasSpeakers;
    bool micReady;
    bool micPrmVoted;
    bool micPmEnabled;
    bool micHwAwake;
    bool adspReady;

    /* Native 'bltn' Speaker + DigitalMic CoreAudio IOAudio2Device state (independent RX/TX engines). */
    volatile uint32_t wantRx;
    volatile uint32_t rxGen;
    volatile uint32_t wantTx;
    volatile uint32_t txGen;
    volatile uint32_t volStep;
    volatile uint32_t volMuted;
    volatile uint32_t volDirty;

    IOMemoryMap *maps[EldenAudWinCount];
    uintptr_t bases[EldenAudWinCount];
    uint32_t sizes[EldenAudWinCount];

    IOMemoryMap *wcdMaps[EldenWcdWinCount];
    uintptr_t wcdBases[EldenWcdWinCount];
    uint32_t wcdSizes[EldenWcdWinCount];

    EldenAudHw hw;
    EldenAwAmp left;
    EldenAwAmp right;
    EldenWcd9395 wcd;

    /* ADSP GLINK "adsp_apps" async reply & capture rings (fed from ADSP callback thread). */
    IOLock *lock;
    ShengAdspChannel *chan;
    volatile int linkUp;
    uint32_t nextToken;

    EldenArReply replies[kReplySlots];
    int replyKinds[kReplySlots];
    unsigned rHead, rTail, rCount;

    CapDoneEntry capRing[kReplySlots];
    unsigned capHead, capTail, capCount;

    uint32_t writeDoneCount;
    uint32_t writeErrCount;
    uint32_t readDoneCount;
    uint32_t readErrCount;
    uint32_t rxTotal;

    /* Physically contiguous < 4 GiB 64 KiB DMA buffer (first 32 KiB RX playback, second 32 KiB +0x8000 TX capture). */
    IOBufferMemoryDescriptor *dmaDesc;
    IOMemoryMap *dmaFixedMap;
    uint8_t *dmaVa;
    uint64_t dmaPa;
    uint64_t dspBase;
    uint32_t memHandle;

    EldenLimiter limiter;
    int16_t rawPeriod[ELDEN_AUD_PERIOD_FRAMES * ELDEN_AUD_CHANNELS];
    uint8_t pktBuf[ELDEN_GPR_MAX_PACKET];
};

static volatile uint32_t gStarted;
static volatile uint32_t gMicProbePending;
static volatile uint32_t gAudioActiveMask; /* bit0: RX active, bit1: TX active, bit2: RX want, bit3: TX want */

static unsigned readConfigU32(const char *key, unsigned fallback)
{
    unsigned v = fallback;
    DTEntry chosen = nullptr;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess && chosen) {
        const void *prop = nullptr;
        unsigned int size = 0;
        if (SecureDTGetProperty(chosen, key, &prop, &size) == kSuccess && prop && size >= sizeof(uint32_t)) {
            uint32_t raw = 0;
            memcpy(&raw, prop, sizeof(raw));
            return (unsigned)raw;
        }
    }
    if (PE_parse_boot_argn(key, &v, sizeof(v))) return v;
    return fallback;
}

static bool mapSingleWin(uint64_t pa, uint32_t bytes, IOMemoryMap **outMap, uintptr_t *outBase, uint32_t *outSize)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, bytes);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    uintptr_t va = map ? map->getVirtualAddress() : 0;
    if (!va || (va & 3u) || map->getPhysicalAddress() != pa || map->getLength() < bytes) {
        OSSafeReleaseNULL(map);
        return false;
    }
    *outMap = map;
    *outBase = va;
    *outSize = bytes;
    return true;
}

static void unmapWindows(AudioState *st)
{
    for (unsigned i = 0; i < EldenAudWinCount; ++i) {
        OSSafeReleaseNULL(st->maps[i]);
        st->bases[i] = 0;
        st->sizes[i] = 0;
    }
}

static bool mapWindows(AudioState *st, bool needSpeakerHw, bool needSmmu)
{
    static const struct { uint64_t pa; uint32_t bytes; } winDesc[EldenAudWinCount] = {
        [EldenAudWinGcc]     = { ELDEN_AUD_GCC_PA,  ELDEN_AUD_GCC_BYTES  },
        [EldenAudWinSe]      = { ELDEN_AUD_SE_PA,   ELDEN_AUD_SE_BYTES   },
        [EldenAudWinSmmu]    = { ELDEN_AUD_SMMU_PA, ELDEN_AUD_SMMU_BYTES },
        [EldenAudWinPinSda]  = { ELDEN_AUD_TLMM_PA + (uint64_t)ELDEN_AUD_GPIO_SDA      * ELDEN_AUD_GPIO_STRIDE, ELDEN_AUD_GPIO_STRIDE },
        [EldenAudWinPinScl]  = { ELDEN_AUD_TLMM_PA + (uint64_t)ELDEN_AUD_GPIO_SCL      * ELDEN_AUD_GPIO_STRIDE, ELDEN_AUD_GPIO_STRIDE },
        [EldenAudWinPinRstL] = { ELDEN_AUD_TLMM_PA + (uint64_t)ELDEN_AUD_GPIO_RST_L    * ELDEN_AUD_GPIO_STRIDE, ELDEN_AUD_GPIO_STRIDE },
        [EldenAudWinPinRstR] = { ELDEN_AUD_TLMM_PA + (uint64_t)ELDEN_AUD_GPIO_RST_R    * ELDEN_AUD_GPIO_STRIDE, ELDEN_AUD_GPIO_STRIDE },
        [EldenAudWinPinSck]  = { ELDEN_AUD_TLMM_PA + (uint64_t)ELDEN_AUD_GPIO_MI2S_SCK * ELDEN_AUD_GPIO_STRIDE, ELDEN_AUD_GPIO_STRIDE },
        [EldenAudWinPinWs]   = { ELDEN_AUD_TLMM_PA + (uint64_t)ELDEN_AUD_GPIO_MI2S_WS  * ELDEN_AUD_GPIO_STRIDE, ELDEN_AUD_GPIO_STRIDE },
        [EldenAudWinPinSd1]  = { ELDEN_AUD_TLMM_PA + (uint64_t)ELDEN_AUD_GPIO_MI2S_SD1 * ELDEN_AUD_GPIO_STRIDE, ELDEN_AUD_GPIO_STRIDE },
    };
    for (unsigned i = 0; i < EldenAudWinCount; ++i) {
        if (i == EldenAudWinSmmu) {
            if (!needSmmu) continue;
        } else if (!needSpeakerHw) {
            continue;
        }
        if (!mapSingleWin(winDesc[i].pa, winDesc[i].bytes, &st->maps[i], &st->bases[i], &st->sizes[i])) {
            unmapWindows(st);
            return false;
        }
    }
    return true;
}

static void unmapWcdWindows(AudioState *st)
{
    for (unsigned i = 0; i < EldenWcdWinCount; ++i) {
        OSSafeReleaseNULL(st->wcdMaps[i]);
        st->wcdBases[i] = 0;
        st->wcdSizes[i] = 0;
    }
}

static bool mapWcdWindows(AudioState *st)
{
    static const struct { uint64_t pa; uint32_t bytes; } desc[EldenWcdWinCount] = {
        [EldenWcdWinCmdDb]    = { ELDEN_WCD_CMDDB_PA, ELDEN_WCD_CMDDB_BYTES },
        [EldenWcdWinRsc]      = { ELDEN_WCD_RSC_PA,   ELDEN_WCD_RSC_BYTES   },
        [EldenWcdWinResetPin] = { ELDEN_AUD_TLMM_PA + (uint64_t)ELDEN_WCD_RST_GPIO * ELDEN_AUD_GPIO_STRIDE, ELDEN_AUD_GPIO_STRIDE },
        [EldenWcdWinLpi]      = { ELDEN_WCD_LPI_PA,   ELDEN_WCD_LPI_BYTES   },
        [EldenWcdWinVa]       = { ELDEN_WCD_VA_PA,    ELDEN_WCD_VA_BYTES    },
        [EldenWcdWinTx]       = { ELDEN_WCD_TX_PA,    ELDEN_WCD_TX_BYTES    },
        [EldenWcdWinSwr2]     = { ELDEN_WCD_SWR2_PA,  ELDEN_WCD_SWR2_BYTES  },
    };
    for (unsigned i = 0; i < EldenWcdWinCount; ++i) {
        if (!mapSingleWin(desc[i].pa, desc[i].bytes, &st->wcdMaps[i], &st->wcdBases[i], &st->wcdSizes[i])) {
            unmapWcdWindows(st);
            return false;
        }
    }
    return true;
}

static uint32_t hwRead32(void *ctx, enum EldenAudWin w, uint32_t off)
{
    auto *st = static_cast<AudioState *>(ctx);
    unsigned idx = (unsigned)w;
    if (idx >= EldenAudWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) return UINT32_MAX;
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return v;
}

static void hwWrite32(void *ctx, enum EldenAudWin w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<AudioState *>(ctx);
    unsigned idx = (unsigned)w;
    if (idx >= EldenAudWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) return;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(st->bases[idx] + off) : "memory");
}

static uint32_t wcdRead32(void *ctx, enum EldenWcdWin w, uint32_t off)
{
    auto *st = static_cast<AudioState *>(ctx);
    unsigned idx = (unsigned)w;
    if (idx >= EldenWcdWinCount || (off & 3u) || off + 4u > st->wcdSizes[idx] || !st->wcdBases[idx]) return UINT32_MAX;
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->wcdBases[idx] + off) : "memory");
    return v;
}

static void wcdWrite32(void *ctx, enum EldenWcdWin w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<AudioState *>(ctx);
    unsigned idx = (unsigned)w;
    if (idx >= EldenWcdWinCount || (off & 3u) || off + 4u > st->wcdSizes[idx] || !st->wcdBases[idx]) return;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(st->wcdBases[idx] + off) : "memory");
}

static void hwDelayUs(void *, unsigned us)
{
    if (us >= 2000u) IOSleep(us / 1000u);
    else IODelay(us);
}

static int hwGccLock(void *, bool acquire)
{
    if (!acquire) {
        uint32_t expected = ELDEN_AUD_GCC_OWNER_TAG;
        return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
    }
    for (unsigned i = 0; i < 500u; ++i) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, ELDEN_AUD_GCC_OWNER_TAG, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 0;
        }
        IODelay(10);
    }
    return -16;
}

static int wcdRpmhLock(void *, bool acquire)
{
    if (!acquire) {
        __atomic_store_n(&sm8750_rpmh_drv2_owner, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    for (unsigned i = 0; i < 200000u; ++i) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, ELDEN_WCD_RPMH_OWNER_TAG, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return 0;
        }
        IODelay(10);
    }
    return -16;
}

static int awRead16(void *ctx, uint8_t addr, uint8_t reg, uint16_t *val)
{
    return elden_aud_hw_i2c_read16(&static_cast<AudioState *>(ctx)->hw, addr, reg, val);
}

static int awWrite16(void *ctx, uint8_t addr, uint8_t reg, uint16_t val)
{
    return elden_aud_hw_i2c_write16(&static_cast<AudioState *>(ctx)->hw, addr, reg, val);
}

static int awSetReset(void *ctx, uint8_t ch, bool assertReset)
{
    return elden_aud_hw_set_reset(&static_cast<AudioState *>(ctx)->hw, ch, assertReset);
}

/* ---------------- ADSP GLINK "adsp_apps" callbacks (non-blocking) ---------------- */

static void onAdspState(void *ctx, int up)
{
    auto *st = static_cast<AudioState *>(ctx);
    __atomic_store_n(&st->linkUp, up, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&st->linkUp);
}

static void onAdspReceive(void *ctx, const uint8_t *data, uint32_t length)
{
    auto *st = static_cast<AudioState *>(ctx);
    EldenArReply rep;
    int kind = elden_ar_parse_reply(data, length, &rep);
    if (kind == EldenArBad) return;

    IOLockLock(st->lock);
    ++st->rxTotal;
    if (kind == EldenArWriteDone) {
        ++st->writeDoneCount;
        if (rep.status != 0) ++st->writeErrCount;
    } else if (kind == EldenArReadDone) {
        ++st->readDoneCount;
        if (rep.status != 0) ++st->readErrCount;
        if (st->capCount < kReplySlots) {
            st->capRing[st->capTail] = { rep.address, rep.data_bytes, rep.offset, rep.status };
            st->capTail = (st->capTail + 1u) % kReplySlots;
            ++st->capCount;
        }
    } else if (st->rCount < kReplySlots) {
        st->replies[st->rTail] = rep;
        st->replyKinds[st->rTail] = kind;
        st->rTail = (st->rTail + 1u) % kReplySlots;
        ++st->rCount;
    }
    IOLockUnlock(st->lock);
    thread_wakeup((event_t)&st->rCount);
}

static bool popCapDone(AudioState *st, CapDoneEntry *out)
{
    bool got = false;
    IOLockLock(st->lock);
    if (st->capCount > 0u) {
        *out = st->capRing[st->capHead];
        st->capHead = (st->capHead + 1u) % kReplySlots;
        --st->capCount;
        got = true;
    }
    IOLockUnlock(st->lock);
    return got;
}

static void flushCapDone(AudioState *st)
{
    IOLockLock(st->lock);
    st->capHead = st->capTail = st->capCount = 0u;
    IOLockUnlock(st->lock);
}

static int sendAndWait(AudioState *st, uint32_t pktLen, uint32_t token, unsigned timeoutMs,
                       int *kindOut, EldenArReply *repOut)
{
    if (!pktLen || !st->chan) return -22;
    int rc = sheng_adsp_send(st->chan, st->pktBuf, pktLen);
    if (rc != 0) return rc;

    for (unsigned elapsed = 0; elapsed < timeoutMs; elapsed += 10u) {
        IOLockLock(st->lock);
        unsigned scanned = 0;
        while (scanned < st->rCount) {
            unsigned idx = (st->rHead + scanned) % kReplySlots;
            if (st->replies[idx].token == token) {
                if (kindOut) *kindOut = st->replyKinds[idx];
                if (repOut)  *repOut  = st->replies[idx];
                for (unsigned k = scanned; k + 1u < st->rCount; ++k) {
                    unsigned cur = (st->rHead + k) % kReplySlots;
                    unsigned nxt = (st->rHead + k + 1u) % kReplySlots;
                    st->replies[cur] = st->replies[nxt];
                    st->replyKinds[cur] = st->replyKinds[nxt];
                }
                st->rTail = (st->rTail + kReplySlots - 1u) % kReplySlots;
                --st->rCount;
                IOLockUnlock(st->lock);
                return 0;
            }
            ++scanned;
        }
        IOLockUnlock(st->lock);
        IOSleep(10);
    }
    return -110;
}

static int sendCmdExpectOk(AudioState *st, uint32_t pktLen, uint32_t token, unsigned timeoutMs, const char *label)
{
    int kind = 0;
    EldenArReply rep = {};
    int rc = sendAndWait(st, pktLen, token, timeoutMs, &kind, &rep);
    if (rc != 0) {
        printf("ELDEN-AUDIO: %s timeout/send rc=%d tok=%u\n", label, rc, token);
        return rc;
    }
    if ((kind == EldenArBasicResult || kind == EldenArPrmDone) && rep.status == 0u) return 0;
    printf("ELDEN-AUDIO: %s fail kind=%d op=%#x res=%#x st=%#x\n",
           label, kind, rep.opcode, rep.result_opcode, rep.status);
    return -5;
}

static void cleanToPoc(const void *va, size_t bytes)
{
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~63ull;
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + bytes;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void cleanInvToPoc(const void *va, size_t bytes)
{
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~63ull;
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + bytes;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void syncCapDma(const AudioState *st, const void *va, size_t bytes)
{
    if (!st->dmaFixedMap) cleanInvToPoc(va, bytes);
    else __asm__ volatile("dsb sy" ::: "memory");
}

static bool allocDmaBuffer(AudioState *st)
{
    const uint32_t fixedPa = readConfigU32("elden-audio-dma", 0u);
    if (fixedPa != 0u && (fixedPa & 0xffffu) == 0u) {
        IODeviceMemory *mem = IODeviceMemory::withRange((IOPhysicalAddress)fixedPa, ELDEN_AUD_DMA_BYTES);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (map && map->getVirtualAddress() && map->getPhysicalAddress() == fixedPa &&
            map->getLength() >= ELDEN_AUD_DMA_BYTES) {
            st->dmaFixedMap = map;
            st->dmaVa = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
            st->dmaPa = fixedPa;
            st->dspBase = elden_ar_dsp_addr(fixedPa, ELDEN_AUD_PRIMARY_SID);
            memset(st->dmaVa, 0, ELDEN_AUD_DMA_BYTES);
            __asm__ volatile("dsb sy" ::: "memory");
            return true;
        }
        OSSafeReleaseNULL(map);
        printf("ELDEN-AUDIO: fixed dma %#x map failed\n", fixedPa);
        return false;
    }

    st->dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        ELDEN_AUD_DMA_BYTES,
        0x00000000fffff000ULL);
    if (!st->dmaDesc) return false;
    if (st->dmaDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        OSSafeReleaseNULL(st->dmaDesc);
        return false;
    }
    IOByteCount segLen = 0;
    addr64_t pa = st->dmaDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!pa || segLen < ELDEN_AUD_DMA_BYTES || pa + ELDEN_AUD_DMA_BYTES > 0x100000000ULL) {
        st->dmaDesc->complete(kIODirectionInOut);
        OSSafeReleaseNULL(st->dmaDesc);
        return false;
    }
    st->dmaVa = static_cast<uint8_t *>(st->dmaDesc->getBytesNoCopy());
    st->dmaPa = pa;
    st->dspBase = elden_ar_dsp_addr(pa, ELDEN_AUD_PRIMARY_SID);
    memset(st->dmaVa, 0, ELDEN_AUD_DMA_BYTES);
    cleanToPoc(st->dmaVa, ELDEN_AUD_DMA_BYTES);
    return true;
}

static void freeDmaBuffer(AudioState *st)
{
    OSSafeReleaseNULL(st->dmaFixedMap);
    if (st->dmaDesc) {
        st->dmaDesc->complete(kIODirectionInOut);
        OSSafeReleaseNULL(st->dmaDesc);
    }
    st->dmaVa = nullptr;
    st->dmaPa = 0;
}

static bool bringUpAdspAndDma(AudioState *st, const char *tag)
{
    if (st->adspReady) return true;
    static const ShengAdspClient client = { onAdspState, onAdspReceive };
    unsigned regWaitMs = 0;
    for (; regWaitMs < 30000u; regWaitMs += 25u) {
        st->chan = sheng_adsp_channel("adsp_apps", 1024u, 24u, 0, &client, st);
        if (st->chan) break;
        IOSleep(25);
    }
    if (!st->chan) {
        printf("ELDEN-AUDIO: %s adsp_apps register failed after %ums\n", tag, regWaitMs);
        return false;
    }
    printf("ELDEN-AUDIO: %s adsp_apps registered after %ums\n", tag, regWaitMs);
    for (unsigned elapsed = 0; elapsed < 25000u; elapsed += 100u) {
        if (__atomic_load_n(&st->linkUp, __ATOMIC_ACQUIRE)) break;
        IOSleep(100);
    }
    if (!__atomic_load_n(&st->linkUp, __ATOMIC_ACQUIRE)) {
        printf("ELDEN-AUDIO: %s adsp_apps link timeout\n", tag);
        return false;
    }
    bool spfReady = false;
    for (unsigned i = 0; i < 15u; ++i) {
        uint32_t tok = ++st->nextToken;
        uint32_t len = elden_ar_get_spf_state(st->pktBuf, sizeof(st->pktBuf), tok);
        int kind = 0;
        EldenArReply rep = {};
        if (sendAndWait(st, len, tok, 1000u, &kind, &rep) == 0 && kind == EldenArSpfState && rep.status == 1u) {
            spfReady = true;
            break;
        }
        IOSleep(200);
    }
    printf("ELDEN-AUDIO: %s adsp_apps up spf=%u rx=%u\n", tag, (unsigned)spfReady, st->rxTotal);
    if (!spfReady) return false;

    if (!allocDmaBuffer(st)) {
        printf("ELDEN-AUDIO: %s dma alloc <4GiB failed\n", tag);
        return false;
    }
    int rc = elden_aud_hw_smmu_map_audio(&st->hw, st->dmaPa, ELDEN_AUD_DMA_BYTES);
    printf("ELDEN-AUDIO: %s dma pa=%#llx dsp=%#llx smmu rc=%d bank=%u slots=%u,%u,%u,%u\n",
           tag, (unsigned long long)st->dmaPa, (unsigned long long)st->dspBase, rc, st->hw.smmu_bank,
           st->hw.smmu_slots[0], st->hw.smmu_slots[1], st->hw.smmu_slots[2], st->hw.smmu_slots[3]);
    if (rc != 0) { freeDmaBuffer(st); return false; }

    uint32_t tok = ++st->nextToken;
    uint32_t len = elden_ar_mem_map(st->pktBuf, sizeof(st->pktBuf), tok, st->dspBase, ELDEN_AUD_DMA_BYTES);
    int kind = 0;
    EldenArReply rep = {};
    rc = sendAndWait(st, len, tok, 2000u, &kind, &rep);
    if (rc != 0 || kind != EldenArMapped || !rep.handle) {
        printf("ELDEN-AUDIO: %s mem_map fail rc=%d kind=%d h=%#x\n", tag, rc, kind, rep.handle);
        freeDmaBuffer(st);
        return false;
    }
    st->memHandle = rep.handle;
    st->adspReady = true;
    return true;
}

static void releaseAdspDma(AudioState *st)
{
    if (st->memHandle) {
        uint32_t tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_mem_unmap(st->pktBuf, sizeof(st->pktBuf), tok, st->memHandle),
                              tok, 1000u, "mem-unmap");
        st->memHandle = 0;
    }
    freeDmaBuffer(st);
    st->adspReady = false;
}

/* ---------------- Phase 1: WCD9395 + SoundWire2 + ADSP TX Capture Bring-Up & Probe ---------------- */

static int micPrmEnable(AudioState *st, bool enable)
{
    if (enable) {
        uint32_t tok = ++st->nextToken;
        if (sendCmdExpectOk(st, elden_ar_prm_hw_vote(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_HW_MACRO_VOTE, true),
                            tok, 2000u, "mic-prm-macro") != 0) {
            return -5;
        }
        tok = ++st->nextToken;
        if (sendCmdExpectOk(st, elden_ar_prm_hw_vote(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_HW_DCODEC_VOTE, true),
                            tok, 2000u, "mic-prm-dcodec") != 0) {
            tok = ++st->nextToken;
            (void)sendCmdExpectOk(st, elden_ar_prm_hw_vote(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_HW_MACRO_VOTE, false),
                                  tok, 1000u, "mic-prm-macro-rel");
            return -5;
        }
        /* Try 19.2 MHz COUPLE_NO, then 9.6 MHz COUPLE_NO, then 19.2 MHz attr=0 (matching proven SM8550/SM8750 ladder). */
        static const struct { uint32_t hz, attr; } clks[3] = {
            { ELDEN_AR_TX_MCLK_HZ,     ELDEN_AR_CLK_COUPLE_NO },
            { ELDEN_AR_TX_MCLK_ALT_HZ, ELDEN_AR_CLK_COUPLE_NO },
            { ELDEN_AR_TX_MCLK_HZ,     0u },
        };
        bool clkOk = false;
        for (unsigned i = 0; i < 3u; ++i) {
            tok = ++st->nextToken;
            if (sendCmdExpectOk(st, elden_ar_prm_clk(st->pktBuf, sizeof(st->pktBuf), tok,
                                                     ELDEN_AR_CLK_TX_CORE_MCLK, clks[i].hz, clks[i].attr),
                                tok, 2000u, "mic-prm-mclk") == 0) {
                clkOk = true;
                printf("ELDEN-MIC: prm mclk=%u attr=%u OK\n", clks[i].hz, clks[i].attr);
                break;
            }
        }
        st->micPrmVoted = true;
        return clkOk ? 0 : -5;
    }
    if (!st->micPrmVoted) return 0;
    uint32_t tok = ++st->nextToken;
    (void)sendCmdExpectOk(st, elden_ar_prm_clk(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_CLK_TX_CORE_MCLK, 0u, 0u),
                          tok, 1000u, "mic-prm-mclk-off");
    tok = ++st->nextToken;
    (void)sendCmdExpectOk(st, elden_ar_prm_hw_vote(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_HW_DCODEC_VOTE, false),
                          tok, 1000u, "mic-prm-dcodec-off");
    tok = ++st->nextToken;
    (void)sendCmdExpectOk(st, elden_ar_prm_hw_vote(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_HW_MACRO_VOTE, false),
                          tok, 1000u, "mic-prm-macro-off");
    st->micPrmVoted = false;
    return 0;
}

static bool submitCapRead(AudioState *st, uint32_t slotIdx, uint32_t capPeriodBytes)
{
    const uint32_t slot = slotIdx % kCapDmaSlots;
    const uint32_t offset = ELDEN_AUD_CAP_DMA_OFFSET + slot * capPeriodBytes;
    syncCapDma(st, st->dmaVa + offset, capPeriodBytes);
    uint32_t tok = ++st->nextToken;
    uint32_t len = elden_ar_read_buf(st->pktBuf, sizeof(st->pktBuf), tok,
                                     st->dspBase + offset, st->memHandle, capPeriodBytes);
    return len && sheng_adsp_send(st->chan, st->pktBuf, len) == 0;
}

static int startTxGraphs(AudioState *st, bool &beOpen, bool &feOpen, bool &beStarted, bool &feStarted,
                         unsigned settleMs)
{
    const uint16_t ch = (uint16_t)st->micChannels;
    const uint32_t chMask = (ch == 2u) ? 0x03u : 0x01u;
    uint32_t tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_open_mic_be(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "tx-be-open") != 0) return -5;
    beOpen = true;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_config_mic_be(st->pktBuf, sizeof(st->pktBuf), tok, ch, chMask), tok, 2000u, "tx-be-cfg") != 0) return -5;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_open_capture_fe(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "tx-fe-open") != 0) return -5;
    feOpen = true;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_config_capture_fe(st->pktBuf, sizeof(st->pktBuf), tok, ch), tok, 2000u, "tx-fe-cfg") != 0) return -5;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_PREPARE, ELDEN_AR_SG_MIC), tok, 2000u, "tx-be-prep") != 0) return -5;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_PREPARE, ELDEN_AR_SG_CAPTURE), tok, 2000u, "tx-fe-prep") != 0) return -5;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_START, ELDEN_AR_SG_MIC), tok, 2000u, "tx-be-start") != 0) return -5;
    beStarted = true;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_START, ELDEN_AR_SG_CAPTURE), tok, 2000u, "tx-fe-start") != 0) return -5;
    feStarted = true;
    if (settleMs) IOSleep(settleMs);
    (void)elden_wcd_set_mute(&st->wcd, false);
    /* Drop TX Macro HPF from 150 Hz DC-settle down to 4 Hz normal capture (matches lpass-tx-macro.c). */
    (void)elden_wcd_set_hpf(&st->wcd, 0u);
    return 0;
}

static void stopTxGraphs(AudioState *st, bool &beOpen, bool &feOpen, bool &beStarted, bool &feStarted)
{
    (void)elden_wcd_set_mute(&st->wcd, true);
    /* Restore 150 Hz HPF so the next startTxGraphs() unmutes cleanly without DC thump. */
    (void)elden_wcd_set_hpf(&st->wcd, 2u);
    if (feStarted) {
        uint32_t tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_STOP, ELDEN_AR_SG_CAPTURE), tok, 1000u, "tx-fe-stop");
        feStarted = false;
    }
    if (beStarted) {
        uint32_t tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_STOP, ELDEN_AR_SG_MIC), tok, 1000u, "tx-be-stop");
        beStarted = false;
    }
    if (feOpen) {
        uint32_t tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_CLOSE, ELDEN_AR_SG_CAPTURE), tok, 1000u, "tx-fe-close");
        feOpen = false;
    }
    if (beOpen) {
        uint32_t tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_CLOSE, ELDEN_AR_SG_MIC), tok, 1000u, "tx-be-close");
        beOpen = false;
    }
}

static bool bringUpAndProbeMicInner(AudioState *st)
{
    if (st->micMode == 0u || !st->adspReady) return false;
    if (!mapWcdWindows(st)) {
        printf("ELDEN-MIC: mmio map failed\n");
        return false;
    }
    const EldenWcdIo wio = { st, wcdRead32, wcdWrite32, hwDelayUs, wcdRpmhLock };
    int rc = elden_wcd_init(&st->wcd, &wio);
    if (rc != 0) { unmapWcdWindows(st); return false; }

    rc = elden_wcd_enable_rails(&st->wcd);
    printf("ELDEN-MIC: rails rc=%d ldob15=%#x bob1=%#x ldoi2=%#x tcs=%u\n",
           rc, st->wcd.vrm_ldob15, st->wcd.vrm_bob1, st->wcd.vrm_ldoi2, st->wcd.rpmh_tcs);
    if (rc != 0) { unmapWcdWindows(st); return false; }

    rc = elden_wcd_reset_codec(&st->wcd);
    if (rc != 0) {
        printf("ELDEN-MIC: gpio101 reset fail rc=%d\n", rc);
        unmapWcdWindows(st);
        return false;
    }

    /* Mandatory: ADSP PRM votes BEFORE touching ANY LPASS MMIO (LPI/VA/TX/SWR2). */
    rc = micPrmEnable(st, true);
    if (rc != 0) {
        printf("ELDEN-MIC: prm enable fail rc=%d\n", rc);
        (void)micPrmEnable(st, false);
        unmapWcdWindows(st);
        return false;
    }

    rc = elden_wcd_swr_bringup(&st->wcd);
    printf("ELDEN-MIC: swr rc=%d ver=%#x link=%#x slv=%#x dev=%u id=%#x/%#x ef=%#x cid=%#x/%#x scp=%#x to=%u\n",
           rc, st->wcd.swr_ver, st->wcd.swr_link_status, st->wcd.swr_slaves,
           (unsigned)st->wcd.swr_dev_num, st->wcd.swr_dev_id1, st->wcd.swr_dev_id2,
           (unsigned)st->wcd.efuse0, (unsigned)st->wcd.chip_id0, (unsigned)st->wcd.chip_id1,
           (unsigned)st->wcd.scp_dev_id, st->wcd.swr_timeouts);
    if (rc != 0) {
        (void)micPrmEnable(st, false);
        unmapWcdWindows(st);
        return false;
    }

    rc = elden_wcd_codec_configure(&st->wcd, (uint8_t)st->micChannels, (uint8_t)st->micGain);
    printf("ELDEN-MIC: codec cfg rc=%d ch=%u mask=%#x gain=%u bank=%u rw=%u/%u to=%u\n",
           rc, st->micChannels, (unsigned)st->wcd.ch_mask, (unsigned)st->wcd.adc_gain,
           (unsigned)st->wcd.swr_bank, st->wcd.swr_reads, st->wcd.swr_writes, st->wcd.swr_timeouts);
    if (rc != 0) {
        (void)micPrmEnable(st, false);
        unmapWcdWindows(st);
        return false;
    }

    /* Phase 1 self-test: capture 50 x 10 ms periods (~0.5 s) into DMA +0x8000 and compute integer PCM stats. */
    bool beOpen = false, feOpen = false, beStarted = false, feStarted = false;
    flushCapDone(st);
    const uint32_t capPeriodBytes = ELDEN_AUD_PERIOD_FRAMES * st->micChannels * 2u;
    const uint32_t frameBytes = st->micChannels * 2u;
    uint32_t asked = 0u, got = 0u, rerr = 0u;
    constexpr uint32_t kProbeTargetFrames = 50u * ELDEN_AUD_PERIOD_FRAMES; /* 24000 frames = 500 ms */
    constexpr uint32_t kProbeMaxPeriods = 54u; /* allow 1 short initial RD_SH_MEM boundary flush */
    uint32_t firstBytes = 0u;
    EldenMicStats stats;
    elden_mic_stats_init(&stats);

    if (startTxGraphs(st, beOpen, feOpen, beStarted, feStarted, 200u) == 0) {
        for (uint32_t i = 0; i < kCapInFlight; ++i) {
            if (submitCapRead(st, asked, capPeriodBytes)) ++asked;
        }
        for (unsigned waited = 0; waited < 2200u && got < kProbeMaxPeriods && stats.frames < kProbeTargetFrames; waited += 5u) {
            CapDoneEntry ev;
            while (popCapDone(st, &ev) && got < kProbeMaxPeriods && stats.frames < kProbeTargetFrames) {
                ++got;
                if (ev.status != 0u) {
                    ++rerr;
                } else if (ev.address >= st->dspBase + ELDEN_AUD_CAP_DMA_OFFSET) {
                    const uint32_t slot = (uint32_t)((ev.address - (st->dspBase + ELDEN_AUD_CAP_DMA_OFFSET)) / capPeriodBytes) % kCapDmaSlots;
                    uint32_t off = (ev.offset < capPeriodBytes) ? (ev.offset & ~(frameBytes - 1u)) : 0u;
                    uint32_t bytes = ev.dataBytes ? ev.dataBytes : capPeriodBytes;
                    if (bytes > capPeriodBytes - off) bytes = capPeriodBytes - off;
                    if (got == 1u) firstBytes = bytes;
                    const uint8_t *src = st->dmaVa + ELDEN_AUD_CAP_DMA_OFFSET + slot * capPeriodBytes + off;
                    syncCapDma(st, src, bytes);
                    uint32_t nframes = bytes / frameBytes;
                    if (stats.frames + nframes > kProbeTargetFrames)
                        nframes = kProbeTargetFrames - stats.frames;
                    /* Skip initial partial RD_SH_MEM boundary flush (< full period) so stats cover 50 full periods. */
                    if (got == 1u && nframes < ELDEN_AUD_PERIOD_FRAMES) {
                        /* discard partial boundary frame */
                    } else {
                        elden_mic_stats_feed(&stats, reinterpret_cast<const int16_t *>(src), nframes, (uint16_t)st->micChannels);
                    }
                }
                if (asked < kProbeMaxPeriods && stats.frames < kProbeTargetFrames &&
                    submitCapRead(st, asked, capPeriodBytes)) ++asked;
            }
            if (got < kProbeMaxPeriods && stats.frames < kProbeTargetFrames) IOSleep(5);
        }
    }
    stopTxGraphs(st, beOpen, feOpen, beStarted, feStarted);

    const uint32_t meanL = elden_mic_stats_mean_abs(stats.sum_abs_l, stats.frames);
    const uint32_t meanR = elden_mic_stats_mean_abs(stats.sum_abs_r, stats.frames);
    const uint32_t hzL   = elden_mic_stats_est_hz(stats.zcr_l, stats.frames, ELDEN_AUD_RATE);
    const uint32_t hzR   = elden_mic_stats_est_hz(stats.zcr_r, stats.frames, ELDEN_AUD_RATE);
    printf("ELDEN-MIC: probe ch=%u got=%u/%u rerr=%u frames=%u firstB=%u peakL=%u peakR=%u meanL=%u meanR=%u hzL=%u hzR=%u nz=%u/%u\n",
           st->micChannels, got, kProbeMaxPeriods, rerr, stats.frames, firstBytes,
           stats.peak_l, stats.peak_r, meanL, meanR, hzL, hzR, stats.nonzero_l, stats.nonzero_r);

    st->micReady = (got > 0u && rerr < got);
    st->micHwAwake = st->micReady;
    if (st->micMode < 2u || !st->micReady) {
        (void)elden_wcd_suspend(&st->wcd);
        (void)micPrmEnable(st, false);
        (void)elden_wcd_disable_rails(&st->wcd);
        st->micHwAwake = false;
        unmapWcdWindows(st);
    } else if (st->micPmEnabled) {
        /* Release ADSP PRM clocks, SoundWire2, WCD9395 MICBIAS/ADCs, and RPMh rail votes while no recording is active. */
        int src = elden_wcd_suspend(&st->wcd);
        int prc = micPrmEnable(st, false);
        int rrc = elden_wcd_disable_rails(&st->wcd);
        st->micHwAwake = false;
        printf("ELDEN-MIC: idle suspend swr=%d prm=%d rails=%d (on-demand resume ready)\n", src, prc, rrc);
    }
    return st->micReady;
}

static void suspendMicHw(AudioState *st)
{
    if (!st || !st->micHwAwake || !st->micPmEnabled) return;
    int src = elden_wcd_suspend(&st->wcd);
    int prc = micPrmEnable(st, false);
    int rrc = elden_wcd_disable_rails(&st->wcd);
    st->micHwAwake = false;
    printf("ELDEN-MIC: idle suspend swr=%d prm=%d rails=%d\n", src, prc, rrc);
}

static bool resumeMicHw(AudioState *st)
{
    if (!st || !st->micReady) return false;
    if (st->micHwAwake) return true;
    int rc = elden_wcd_enable_rails(&st->wcd);
    if (rc != 0) {
        printf("ELDEN-MIC: resume rails fail rc=%d\n", rc);
        return false;
    }
    rc = elden_wcd_reset_codec(&st->wcd);
    if (rc != 0) {
        printf("ELDEN-MIC: resume reset fail rc=%d\n", rc);
        (void)elden_wcd_disable_rails(&st->wcd);
        return false;
    }
    rc = micPrmEnable(st, true);
    if (rc != 0) {
        printf("ELDEN-MIC: resume prm fail rc=%d\n", rc);
        (void)micPrmEnable(st, false);
        (void)elden_wcd_disable_rails(&st->wcd);
        return false;
    }
    rc = elden_wcd_swr_bringup(&st->wcd);
    if (rc == 0) rc = elden_wcd_codec_configure(&st->wcd, (uint8_t)st->micChannels, (uint8_t)st->micGain);
    if (rc != 0) {
        printf("ELDEN-MIC: resume codec fail rc=%d\n", rc);
        (void)elden_wcd_suspend(&st->wcd);
        (void)micPrmEnable(st, false);
        (void)elden_wcd_disable_rails(&st->wcd);
        return false;
    }
    st->micHwAwake = true;
    printf("ELDEN-MIC: resume ok dev=%u bank=%u\n", (unsigned)st->wcd.swr_dev_num, (unsigned)st->wcd.swr_bank);
    return true;
}

static bool bringUpAndProbeMic(AudioState *st)
{
    bool ok = bringUpAndProbeMicInner(st);
    __atomic_store_n(&gMicProbePending, 0u, __ATOMIC_RELEASE);
    return ok;
}

/* ---------------- Phase 1B: Boot Tone Test ---------------- */

static int streamToneSegment(AudioState *st, uint32_t hz, uint32_t ms, uint32_t attenDb, uint8_t chMask,
                             uint32_t &submitted, uint32_t &slotCursor)
{
    EldenTone tone;
    elden_tone_init(&tone, hz, ms, attenDb, chMask);

    unsigned tailSilent = 2u;
    while (!elden_tone_done(&tone) || tailSilent > 0u) {
        if (elden_tone_done(&tone)) --tailSilent;
        for (unsigned waited = 0; waited < 200u; ++waited) {
            IOLockLock(st->lock);
            uint32_t done = st->writeDoneCount;
            IOLockUnlock(st->lock);
            if (submitted - done < kInFlight) break;
            IOSleep(5);
        }

        elden_tone_fill(&tone, st->rawPeriod, ELDEN_AUD_PERIOD_FRAMES);
        const uint32_t slot = slotCursor++ % kDmaSlots;
        const uint32_t offset = slot * ELDEN_AUD_PERIOD_BYTES;
        auto *dst = reinterpret_cast<int16_t *>(st->dmaVa + offset);
        elden_limiter_run(&st->limiter, st->rawPeriod, dst, ELDEN_AUD_PERIOD_FRAMES);
        cleanToPoc(dst, ELDEN_AUD_PERIOD_BYTES);

        uint32_t tok = ++st->nextToken;
        uint32_t len = elden_ar_write_buf(st->pktBuf, sizeof(st->pktBuf), tok,
                                          st->dspBase + offset, st->memHandle, ELDEN_AUD_PERIOD_BYTES);
        int rc = sheng_adsp_send(st->chan, st->pktBuf, len);
        if (rc != 0) return rc;
        ++submitted;
    }
    return 0;
}

static void runPhase1B(AudioState *st)
{
    if (!bringUpAdspAndDma(st, "1B")) return;

    bool clkOn = false, beOpen = false, feOpen = false, beStarted = false, feStarted = false;
    uint32_t tok = ++st->nextToken;
    int rc = sendCmdExpectOk(st, elden_ar_prm_sec_mi2s_clk(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AUD_IBIT_HZ),
                             tok, 2000u, "prm-clk-on");
    if (rc != 0) goto cleanup;
    clkOn = true;

    rc = elden_aud_hw_set_mi2s_pins(&st->hw, true);
    if (rc != 0) { printf("ELDEN-AUDIO: mi2s pins fail rc=%d\n", rc); goto cleanup; }

    tok = ++st->nextToken;
    if ((rc = sendCmdExpectOk(st, elden_ar_open_speaker_be(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "be-open")) != 0) goto cleanup;
    beOpen = true;
    tok = ++st->nextToken;
    if ((rc = sendCmdExpectOk(st, elden_ar_config_speaker_be(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "be-cfg")) != 0) goto cleanup;
    tok = ++st->nextToken;
    if ((rc = sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_PREPARE, ELDEN_AR_SG_SPEAKER), tok, 2000u, "be-prep")) != 0) goto cleanup;
    tok = ++st->nextToken;
    if ((rc = sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_START, ELDEN_AR_SG_SPEAKER), tok, 2000u, "be-start")) != 0) goto cleanup;
    beStarted = true;

    {
        int rl = elden_aw88461_start(&st->left,  (uint16_t)st->volume);
        int rr = elden_aw88461_start(&st->right, (uint16_t)st->volume);
        printf("ELDEN-AUDIO: amps start L=%d(st=%#x) R=%d(st=%#x) vol=%u\n",
               rl, st->left.last_sysst, rr, st->right.last_sysst, st->volume);
        if (rl != 0 && rr != 0) goto cleanup;
    }

    tok = ++st->nextToken;
    if ((rc = sendCmdExpectOk(st, elden_ar_open_playback_fe(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "fe-open")) != 0) goto cleanup;
    feOpen = true;
    tok = ++st->nextToken;
    if ((rc = sendCmdExpectOk(st, elden_ar_config_playback_fe(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "fe-cfg")) != 0) goto cleanup;
    tok = ++st->nextToken;
    if ((rc = sendCmdExpectOk(st, elden_ar_config_playback_shmem(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "fe-shm")) != 0) goto cleanup;
    tok = ++st->nextToken;
    if ((rc = sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_PREPARE, ELDEN_AR_SG_PLAY), tok, 2000u, "fe-prep")) != 0) goto cleanup;
    tok = ++st->nextToken;
    if ((rc = sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_START, ELDEN_AR_SG_PLAY), tok, 2000u, "fe-start")) != 0) goto cleanup;
    feStarted = true;

    elden_limiter_init(&st->limiter, st->ceilingDb);
    {
        uint32_t submitted = 0, slotCursor = 0;
        if (st->toneMode == 2u) {
            (void)streamToneSegment(st, 440u, 800u, 30u, EldenToneLeft,   submitted, slotCursor);
            (void)streamToneSegment(st, 440u, 200u, 90u, 0u,              submitted, slotCursor);
            (void)streamToneSegment(st, 660u, 800u, 30u, EldenToneRight,  submitted, slotCursor);
            (void)streamToneSegment(st, 440u, 200u, 90u, 0u,              submitted, slotCursor);
            (void)streamToneSegment(st, 440u, 800u, 30u, EldenToneStereo, submitted, slotCursor);
        } else {
            (void)streamToneSegment(st, 440u, 1200u, 30u, EldenToneStereo, submitted, slotCursor);
        }
        for (unsigned waited = 0; waited < 200u; ++waited) {
            IOLockLock(st->lock);
            uint32_t done = st->writeDoneCount;
            IOLockUnlock(st->lock);
            if (done >= submitted) break;
            IOSleep(10);
        }
        printf("ELDEN-AUDIO: tone=%u done sub=%u wd=%u werr=%u peak=%u/%u lim=%u/%u clamp=%u\n",
               st->toneMode, submitted, st->writeDoneCount, st->writeErrCount,
               st->limiter.peak_in, st->limiter.peak_out, st->limiter.limited,
               st->limiter.blocks, st->limiter.clamps);
    }

cleanup:
    (void)elden_aw88461_stop(&st->left);
    (void)elden_aw88461_stop(&st->right);
    if (feStarted) {
        tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_STOP, ELDEN_AR_SG_PLAY), tok, 1000u, "fe-stop");
    }
    if (feOpen) {
        tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_CLOSE, ELDEN_AR_SG_PLAY), tok, 1000u, "fe-close");
    }
    if (beStarted) {
        tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_STOP, ELDEN_AR_SG_SPEAKER), tok, 1000u, "be-stop");
    }
    if (beOpen) {
        tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_CLOSE, ELDEN_AR_SG_SPEAKER), tok, 1000u, "be-close");
    }
    (void)elden_aud_hw_set_mi2s_pins(&st->hw, false);
    if (clkOn) {
        tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_prm_sec_mi2s_clk(st->pktBuf, sizeof(st->pktBuf), tok, 0u), tok, 1000u, "prm-clk-off");
    }
    if (st->micMode >= 1u) (void)bringUpAndProbeMic(st);
    releaseAdspDma(st);
}

/* ---------------- Phase 1C + Phase 2: CoreAudio IOAudio2Device persistent ADSP streaming ---------------- */

static uint16_t mapStepToAwVol(uint32_t rawStep, bool muted, uint32_t volMax)
{
    if (muted || rawStep == 0u || volMax == 0u) return 0u;
    if (rawStep > ELDEN_AUD_VOL_STEPS) rawStep = ELDEN_AUD_VOL_STEPS;
    if (volMax > 1023u) volMax = 1023u;
    /* CoreAudio range map is 0.1875 dB/step (0..192 -> -36..0 dB); AW88461 is 0.125 dB/step (1.5x exact). */
    uint32_t atten = ((ELDEN_AUD_VOL_STEPS - rawStep) * 3u) / 2u;
    return (atten >= volMax) ? 0u : (uint16_t)(volMax - atten);
}

static int devOnRxStartIO(void *ctx)
{
    auto *st = static_cast<AudioState *>(ctx);
    IOLockLock(st->lock);
    __atomic_add_fetch(&st->rxGen, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&st->wantRx, 1u, __ATOMIC_RELEASE);
    __atomic_fetch_or(&gAudioActiveMask, 4u, __ATOMIC_RELEASE);
    IOLockWakeup(st->lock, const_cast<uint32_t *>(&st->wantRx), false);
    IOLockUnlock(st->lock);
    return 0;
}

static void devOnRxStopIO(void *ctx)
{
    auto *st = static_cast<AudioState *>(ctx);
    IOLockLock(st->lock);
    __atomic_store_n(&st->wantRx, 0u, __ATOMIC_RELEASE);
    __atomic_fetch_and(&gAudioActiveMask, ~4u, __ATOMIC_RELEASE);
    IOLockWakeup(st->lock, const_cast<uint32_t *>(&st->wantRx), false);
    IOLockUnlock(st->lock);
}

static int devOnTxStartIO(void *ctx)
{
    auto *st = static_cast<AudioState *>(ctx);
    IOLockLock(st->lock);
    __atomic_add_fetch(&st->txGen, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&st->wantTx, 1u, __ATOMIC_RELEASE);
    __atomic_fetch_or(&gAudioActiveMask, 8u, __ATOMIC_RELEASE);
    IOLockWakeup(st->lock, const_cast<uint32_t *>(&st->wantRx), false);
    IOLockUnlock(st->lock);
    return 0;
}

static void devOnTxStopIO(void *ctx)
{
    auto *st = static_cast<AudioState *>(ctx);
    IOLockLock(st->lock);
    __atomic_store_n(&st->wantTx, 0u, __ATOMIC_RELEASE);
    __atomic_fetch_and(&gAudioActiveMask, ~8u, __ATOMIC_RELEASE);
    IOLockWakeup(st->lock, const_cast<uint32_t *>(&st->wantRx), false);
    IOLockUnlock(st->lock);
}

static void devOnVolume(void *ctx, uint32_t rawStep, uint32_t, bool muted)
{
    auto *st = static_cast<AudioState *>(ctx);
    __atomic_store_n(&st->volStep, rawStep, __ATOMIC_RELEASE);
    __atomic_store_n(&st->volMuted, muted ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&st->volDirty, 1u, __ATOMIC_RELEASE);
}

struct RxSession {
    bool active, clkOn, beOpen, feOpen, beStarted, feStarted;
    uint32_t sessionId, myGen;
    uint32_t baseDone, lastDone, submitted, slotCursor;
    uint32_t nonzeroPeriods, untouchedPeriods, zeroedPeriods, lowPeriods;
    uint64_t hwSample, ztsSample, readFrame;
    bool loggedNonzero;
};

static bool startRxPath(AudioState *st, RxSession &rx, uint32_t session)
{
    static constexpr uint32_t kInFlight1C = 2u;
    if (rx.active || !st->hasSpeakers) return rx.active;
    uint32_t tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_prm_sec_mi2s_clk(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AUD_IBIT_HZ),
                        tok, 2000u, "1c-prm-on") != 0) return false;
    rx.clkOn = true;
    if (elden_aud_hw_set_mi2s_pins(&st->hw, true) != 0) return false;

    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_open_speaker_be(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "1c-be-open") != 0) return false;
    rx.beOpen = true;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_config_speaker_be(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "1c-be-cfg") != 0) return false;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_PREPARE, ELDEN_AR_SG_SPEAKER), tok, 2000u, "1c-be-prep") != 0) return false;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_START, ELDEN_AR_SG_SPEAKER), tok, 2000u, "1c-be-start") != 0) return false;
    rx.beStarted = true;

    if (elden_aud_hw_i2c_resume(&st->hw) != 0) return false;
    uint32_t vstep = __atomic_load_n(&st->volStep, __ATOMIC_ACQUIRE);
    bool muted = (__atomic_load_n(&st->volMuted, __ATOMIC_ACQUIRE) != 0u);
    __atomic_store_n(&st->volDirty, 0u, __ATOMIC_RELEASE);
    uint16_t awVol = mapStepToAwVol(vstep, muted, st->volMax);
    int rl = elden_aw88461_start(&st->left,  awVol);
    int rr = elden_aw88461_start(&st->right, awVol);
    printf("ELDEN-AUDIO: 1C sess#%u amps L=%d(%#x) R=%d(%#x) step=%u mute=%u awVol=%u\n",
           session, rl, st->left.last_sysst, rr, st->right.last_sysst, vstep, (unsigned)muted, awVol);
    if (rl != 0 && rr != 0) return false;

    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_open_playback_fe(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "1c-fe-open") != 0) return false;
    rx.feOpen = true;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_config_playback_fe(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "1c-fe-cfg") != 0) return false;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_config_playback_shmem(st->pktBuf, sizeof(st->pktBuf), tok), tok, 2000u, "1c-fe-shm") != 0) return false;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_PREPARE, ELDEN_AR_SG_PLAY), tok, 2000u, "1c-fe-prep") != 0) return false;
    tok = ++st->nextToken;
    if (sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_START, ELDEN_AR_SG_PLAY), tok, 2000u, "1c-fe-start") != 0) return false;
    rx.feStarted = true;

    elden_limiter_init(&st->limiter, st->ceilingDb);
    IOLockLock(st->lock);
    rx.baseDone = rx.lastDone = st->writeDoneCount;
    IOLockUnlock(st->lock);
    rx.sessionId = session;
    rx.submitted = rx.slotCursor = rx.nonzeroPeriods = rx.untouchedPeriods = rx.zeroedPeriods = rx.lowPeriods = 0u;
    rx.loggedNonzero = false;
    rx.hwSample = 0u;
    rx.ztsSample = 0u;
    rx.readFrame = (uint64_t)kInFlight1C * ELDEN_AUD_PERIOD_FRAMES;

    for (uint32_t p = 0; p < kInFlight1C; ++p) {
        uint32_t slot = rx.slotCursor++ % kDmaSlots;
        uint32_t offset = slot * ELDEN_AUD_PERIOD_BYTES;
        int16_t *dst = reinterpret_cast<int16_t *>(st->dmaVa + offset);
        memset(dst, 0, ELDEN_AUD_PERIOD_BYTES);
        cleanToPoc(dst, ELDEN_AUD_PERIOD_BYTES);
        tok = ++st->nextToken;
        uint32_t len = elden_ar_write_buf(st->pktBuf, sizeof(st->pktBuf), tok,
                                          st->dspBase + offset, st->memHandle, ELDEN_AUD_PERIOD_BYTES);
        if (sheng_adsp_send(st->chan, st->pktBuf, len) == 0) ++rx.submitted;
    }
    elden_audio_device_update_status(0u, mach_absolute_time(), true);
    rx.active = true;
    __atomic_fetch_or(&gAudioActiveMask, 1u, __ATOMIC_RELEASE);
    return true;
}

static void stopRxPath(AudioState *st, RxSession &rx)
{
    if (rx.active) {
        printf("ELDEN-AUDIO: 1C sess#%u stopping sub=%u unt=%u zro=%u low=%u nz=%u werr=%u peak=%u/%u\n",
               rx.sessionId, rx.submitted, rx.untouchedPeriods, rx.zeroedPeriods, rx.lowPeriods, rx.nonzeroPeriods,
               st->writeErrCount, st->limiter.peak_in, st->limiter.peak_out);
    }
    if (st->hasSpeakers && st->hw.clocks_on) {
        (void)elden_aw88461_stop(&st->left);
        (void)elden_aw88461_stop(&st->right);
    }
    if (rx.feStarted) {
        uint32_t tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_STOP, ELDEN_AR_SG_PLAY), tok, 1000u, "1c-fe-stop");
        rx.feStarted = false;
    }
    if (rx.feOpen) {
        uint32_t tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_CLOSE, ELDEN_AR_SG_PLAY), tok, 1000u, "1c-fe-close");
        rx.feOpen = false;
    }
    if (rx.beStarted) {
        uint32_t tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_STOP, ELDEN_AR_SG_SPEAKER), tok, 1000u, "1c-be-stop");
        rx.beStarted = false;
    }
    if (rx.beOpen) {
        uint32_t tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_graph_cmd(st->pktBuf, sizeof(st->pktBuf), tok, ELDEN_AR_OP_GRAPH_CLOSE, ELDEN_AR_SG_SPEAKER), tok, 1000u, "1c-be-close");
        rx.beOpen = false;
    }
    if (st->hasSpeakers) (void)elden_aud_hw_set_mi2s_pins(&st->hw, false);
    if (rx.clkOn) {
        uint32_t tok = ++st->nextToken;
        (void)sendCmdExpectOk(st, elden_ar_prm_sec_mi2s_clk(st->pktBuf, sizeof(st->pktBuf), tok, 0u), tok, 1000u, "1c-prm-off");
        rx.clkOn = false;
    }
    if (st->hasSpeakers) {
        (void)elden_aud_hw_i2c_suspend(&st->hw);
    }
    rx.active = false;
    __atomic_fetch_and(&gAudioActiveMask, ~1u, __ATOMIC_RELEASE);
}

struct TxSession {
    bool active, beOpen, feOpen, beStarted, feStarted;
    uint32_t sessionId, myGen;
    uint32_t asked, done, inFlight, peakL, peakR, nonzero;
    uint64_t hwSample, ztsSample, writeFrame;
    bool loggedFirst;
};

static bool startTxPath(AudioState *st, TxSession &tx, uint32_t session)
{
    if (tx.active || !st->micReady) return tx.active;
    if (!st->micHwAwake && !resumeMicHw(st)) return false;
    flushCapDone(st);
    const uint32_t capPeriodBytes = ELDEN_AUD_PERIOD_FRAMES * st->micChannels * 2u;
    if (startTxGraphs(st, tx.beOpen, tx.feOpen, tx.beStarted, tx.feStarted, 120u) != 0) {
        stopTxGraphs(st, tx.beOpen, tx.feOpen, tx.beStarted, tx.feStarted);
        suspendMicHw(st);
        return false;
    }
    tx.sessionId = session;
    tx.asked = tx.done = tx.inFlight = tx.peakL = tx.peakR = tx.nonzero = 0u;
    tx.hwSample = 0u;
    tx.ztsSample = 0u;
    tx.writeFrame = 0u;
    tx.loggedFirst = false;
    for (uint32_t i = 0; i < kCapInFlight; ++i) {
        if (submitCapRead(st, tx.asked, capPeriodBytes)) {
            ++tx.asked;
            ++tx.inFlight;
        }
    }
    elden_audio_device_update_in_status(0u, mach_absolute_time(), true);
    tx.active = true;
    __atomic_fetch_or(&gAudioActiveMask, 2u, __ATOMIC_RELEASE);
    return true;
}

static void stopTxPath(AudioState *st, TxSession &tx)
{
    if (tx.active) {
        printf("ELDEN-MIC: sess#%u stopping cap=%u rerr=%u peakL=%u peakR=%u nz=%u\n",
               tx.sessionId, tx.done, st->readErrCount, tx.peakL, tx.peakR, tx.nonzero);
    }
    stopTxGraphs(st, tx.beOpen, tx.feOpen, tx.beStarted, tx.feStarted);
    suspendMicHw(st);
    tx.active = false;
    tx.inFlight = 0u;
    __atomic_fetch_and(&gAudioActiveMask, ~2u, __ATOMIC_RELEASE);
}

static void advanceZts(uint64_t hwSampleTime, uint64_t &ztsSampleTime, uint32_t ringFrames, bool isInput)
{
    if (hwSampleTime < ztsSampleTime + ringFrames) return;
    uint64_t now = mach_absolute_time();
    while (hwSampleTime >= ztsSampleTime + ringFrames) {
        ztsSampleTime += ringFrames;
    }
    uint64_t overFrames = hwSampleTime - ztsSampleTime;
    uint64_t overTicks = 0u;
    if (overFrames) {
        nanoseconds_to_absolutetime((overFrames * 1000000000ULL) / 48000ULL, &overTicks);
    }
    if (isInput) elden_audio_device_update_in_status(ztsSampleTime, now - overTicks, false);
    else         elden_audio_device_update_status(ztsSampleTime, now - overTicks, false);
}

static void runPhase1C(AudioState *st)
{
    if (!bringUpAdspAndDma(st, "1C")) return;

    /* Run Phase 1 mic bring-up & 0.5 s capture probe BEFORE publishing IOAudio2Device when elden-mic >= 1. */
    bool enableInput = false;
    if (st->micMode >= 1u) {
        bool ok = bringUpAndProbeMic(st);
        enableInput = (st->micMode >= 2u && ok);
    }
    if (!st->hasSpeakers && !enableInput) {
        printf("ELDEN-AUDIO: 1C nothing to publish (spk=%u mic=%u)\n", (unsigned)st->hasSpeakers, (unsigned)enableInput);
        releaseAdspDma(st);
        return;
    }

    st->volStep = 128u;
    st->volMuted = 0u;
    st->volDirty = 0u;
    st->wantRx = 0u;
    st->rxGen = 0u;
    st->wantTx = 0u;
    st->txGen = 0u;
    const EldenAudioDeviceHooks hooks = {
        st, devOnRxStartIO, devOnRxStopIO, devOnVolume,
        st->hasSpeakers, enableInput, devOnTxStartIO, devOnTxStopIO
    };
    EldenAudioDeviceState ds = {};
    int prc = elden_audio_device_publish(&hooks, &ds);
    printf("ELDEN-AUDIO: 1C IOAudio2Device publish=%d reg=%d cr=%d att=%d spk=%d mic=%d volMax=%u ceil=%udB\n",
           prc, ds.registered, ds.created, ds.attached, ds.started, ds.mic_started, st->volMax, st->ceilingDb);
    if (prc != 0) return;

    uint32_t ringFrames = ELDEN_AUD_RING_FRAMES;
    int16_t *ringPcm = st->hasSpeakers ? elden_audio_device_ring_pcm(&ringFrames) : nullptr;
    int16_t *inRingPcm = enableInput ? elden_audio_device_in_ring_pcm(&ringFrames) : nullptr;
    if ((!ringPcm && !inRingPcm) || !ringFrames) return;

    constexpr uint32_t kInFlight1C = 2u; /* 20 ms DMA pipeline; matches output latency=960, safetyOffset=1440 */
    const uint32_t capPeriodBytes = ELDEN_AUD_PERIOD_FRAMES * st->micChannels * 2u;
    const uint32_t capFrameBytes = st->micChannels * 2u;

    RxSession rx = {};
    TxSession tx = {};
    uint32_t rxSessCount = 0u, txSessCount = 0u;

    /* Gate I2C9 GCC Wrap2 SE1 clocks while idle so Audio holds 0 QUP2 votes during standby;
     * startRxPath() resumes I2C9 on demand and stopRxPath() re-suspends it. */
    if (st->hasSpeakers) {
        (void)elden_aud_hw_i2c_suspend(&st->hw);
    }

    for (;;) {
        const bool wantRx = st->hasSpeakers && ringPcm && (__atomic_load_n(&st->wantRx, __ATOMIC_ACQUIRE) != 0u);
        const uint32_t curRxGen = __atomic_load_n(&st->rxGen, __ATOMIC_ACQUIRE);
        const bool wantTx = enableInput && inRingPcm && (__atomic_load_n(&st->wantTx, __ATOMIC_ACQUIRE) != 0u);
        const uint32_t curTxGen = __atomic_load_n(&st->txGen, __ATOMIC_ACQUIRE);

        if (rx.active && (!wantRx || rx.myGen != curRxGen)) {
            stopRxPath(st, rx);
        }
        if (wantRx && !rx.active) {
            rx.myGen = curRxGen;
            if (!startRxPath(st, rx, ++rxSessCount)) {
                stopRxPath(st, rx);
                IOSleep(250);
            }
        }

        if (tx.active && (!wantTx || tx.myGen != curTxGen)) {
            stopTxPath(st, tx);
        }
        if (wantTx && !tx.active) {
            tx.myGen = curTxGen;
            if (!startTxPath(st, tx, ++txSessCount)) {
                stopTxPath(st, tx);
                IOSleep(250);
            }
        }

        if (!rx.active && !tx.active) {
            IOLockLock(st->lock);
            const bool anyWant =
                (st->hasSpeakers && ringPcm && (__atomic_load_n(&st->wantRx, __ATOMIC_ACQUIRE) != 0u)) ||
                (enableInput && inRingPcm && (__atomic_load_n(&st->wantTx, __ATOMIC_ACQUIRE) != 0u));
            if (!anyWant) {
                uint64_t dl = 0;
                clock_interval_to_deadline(5000u, kMillisecondScale, &dl);
                IOLockSleepDeadline(st->lock, const_cast<uint32_t *>(&st->wantRx), dl, THREAD_UNINT);
            }
            IOLockUnlock(st->lock);
            continue;
        }

        /* Apply live Volume/Mute changes to AW88461 when RX is active; retry up to 3x on transient I2C error. */
        if (rx.active && __atomic_exchange_n(&st->volDirty, 0u, __ATOMIC_ACQ_REL) != 0u) {
            uint32_t vstep = __atomic_load_n(&st->volStep, __ATOMIC_ACQUIRE);
            bool muted = (__atomic_load_n(&st->volMuted, __ATOMIC_ACQUIRE) != 0u);
            uint16_t awVol = mapStepToAwVol(vstep, muted, st->volMax);
            int rl = -5, rr = -5;
            for (unsigned attempt = 0; attempt < 3u; ++attempt) {
                if (rl != 0) rl = elden_aw88461_set_volume(&st->left, awVol);
                if (rr != 0) rr = elden_aw88461_set_volume(&st->right, awVol);
                if (rl == 0 && rr == 0) break;
                IOSleep(2);
            }
            printf("ELDEN-AUDIO: 1C vol step=%u mute=%u -> awVol=%u L=%d R=%d\n",
                   vstep, (unsigned)muted, awVol, rl, rr);
        }

        bool didWork = false;

        /* 1. Service TX capture completions on DigitalMic's own ZeroTimeStamp clock. */
        if (tx.active) {
            CapDoneEntry ev;
            while (popCapDone(st, &ev)) {
                didWork = true;
                if (tx.inFlight) --tx.inFlight;
                ++tx.done;
                uint32_t copiedFrames = ELDEN_AUD_PERIOD_FRAMES;
                if (ev.status == 0u && ev.address >= st->dspBase + ELDEN_AUD_CAP_DMA_OFFSET) {
                    const uint32_t slot = (uint32_t)((ev.address - (st->dspBase + ELDEN_AUD_CAP_DMA_OFFSET)) / capPeriodBytes) % kCapDmaSlots;
                    uint32_t off = (ev.offset < capPeriodBytes) ? (ev.offset & ~(capFrameBytes - 1u)) : 0u;
                    uint32_t bytes = ev.dataBytes ? ev.dataBytes : capPeriodBytes;
                    if (bytes > capPeriodBytes - off) bytes = capPeriodBytes - off;
                    const uint8_t *srcRaw = st->dmaVa + ELDEN_AUD_CAP_DMA_OFFSET + slot * capPeriodBytes + off;
                    syncCapDma(st, srcRaw, bytes);
                    const int16_t *src = reinterpret_cast<const int16_t *>(srcRaw);
                    copiedFrames = bytes / capFrameBytes;
                    const uint32_t micSrc = elden_audio_device_mic_source();

                    for (uint32_t f = 0; f < copiedFrames; ++f) {
                        uint32_t dstIdx = (uint32_t)((tx.writeFrame + f) % ringFrames);
                        int16_t ch0 = src[f * st->micChannels];
                        int16_t ch1 = (st->micChannels == 2u) ? src[f * st->micChannels + 1u] : ch0;
                        int16_t sl = (micSrc == 0x736d6963u /* 'smic' */) ? ch1 : ch0;
                        int16_t sr = (micSrc == 0x696d6963u /* 'imic' */) ? ch0 : ch1;
                        inRingPcm[dstIdx * 2u + 0u] = sl;
                        inRingPcm[dstIdx * 2u + 1u] = sr;
                        uint32_t al = (uint32_t)(sl < 0 ? -(int32_t)sl : (int32_t)sl);
                        uint32_t ar = (uint32_t)(sr < 0 ? -(int32_t)sr : (int32_t)sr);
                        if (al > tx.peakL) tx.peakL = al;
                        if (ar > tx.peakR) tx.peakR = ar;
                        if (al || ar) ++tx.nonzero;
                    }
                    __asm__ volatile("dmb ish" ::: "memory");
                    tx.writeFrame += copiedFrames;
                    if (!tx.loggedFirst && (tx.peakL >= 4u || tx.peakR >= 4u)) {
                        tx.loggedFirst = true;
                        printf("ELDEN-MIC: sess#%u FIRST LIVE CAPTURE peakL=%u peakR=%u frame=%llu icpos=%llu\n",
                               tx.sessionId, tx.peakL, tx.peakR, (unsigned long long)tx.writeFrame,
                               (unsigned long long)elden_audio_device_client_in_pos());
                    }
                } else {
                    /* On erroneous capture completion, zero-fill and advance writeFrame in lockstep with hwSample. */
                    for (uint32_t f = 0; f < copiedFrames; ++f) {
                        uint32_t dstIdx = (uint32_t)((tx.writeFrame + f) % ringFrames);
                        inRingPcm[dstIdx * 2u + 0u] = 0;
                        inRingPcm[dstIdx * 2u + 1u] = 0;
                    }
                    __asm__ volatile("dmb ish" ::: "memory");
                    tx.writeFrame += copiedFrames;
                }
                tx.hwSample += copiedFrames;
                advanceZts(tx.hwSample, tx.ztsSample, ringFrames, true);
                while (tx.inFlight < kCapInFlight && submitCapRead(st, tx.asked, capPeriodBytes)) {
                    ++tx.asked;
                    ++tx.inFlight;
                }
                if ((tx.done % 500u) == 0u) {
                    printf("ELDEN-MIC: sess#%u cap=%u rerr=%u peakL=%u peakR=%u nz=%u icpos=%llu hw=%llu\n",
                           tx.sessionId, tx.done, st->readErrCount, tx.peakL, tx.peakR, tx.nonzero,
                           (unsigned long long)elden_audio_device_client_in_pos(),
                           (unsigned long long)tx.hwSample);
                }
            }
        }

        /* 2. Service RX playback completions on Speaker's own ZeroTimeStamp clock. */
        if (rx.active) {
            IOLockLock(st->lock);
            uint32_t curDone = st->writeDoneCount;
            IOLockUnlock(st->lock);
            if (curDone > rx.lastDone) {
                uint32_t delta = curDone - rx.lastDone;
                rx.lastDone = curDone;
                rx.hwSample += (uint64_t)delta * ELDEN_AUD_PERIOD_FRAMES;
                advanceZts(rx.hwSample, rx.ztsSample, ringFrames, false);
            }

            uint32_t inFlight = rx.submitted - (curDone - rx.baseDone);
            if (inFlight < kInFlight1C) {
                didWork = true;
                bool muted = (__atomic_load_n(&st->volMuted, __ATOMIC_ACQUIRE) != 0u);
                uint32_t ringIdx = (uint32_t)(rx.readFrame % ringFrames);
                uint32_t chunk1 = ELDEN_AUD_PERIOD_FRAMES;
                if (ringIdx + chunk1 > ringFrames) chunk1 = ringFrames - ringIdx;
                uint32_t chunk2 = ELDEN_AUD_PERIOD_FRAMES - chunk1;

                if (muted) {
                    memset(st->rawPeriod, 0, ELDEN_AUD_PERIOD_BYTES);
                } else {
                    memcpy(st->rawPeriod, ringPcm + ringIdx * 2u, chunk1 * 4u);
                    if (chunk2) memcpy(st->rawPeriod + chunk1 * 2u, ringPcm, chunk2 * 4u);
                }
                for (uint32_t i = 0; i < chunk1 * 2u; ++i) ringPcm[ringIdx * 2u + i] = 1;
                for (uint32_t i = 0; i < chunk2 * 2u; ++i) ringPcm[i] = 1;
                rx.readFrame += ELDEN_AUD_PERIOD_FRAMES;

                bool allSentinel = !muted;
                uint32_t periodPeak = 0u;
                for (unsigned i = 0; i < ELDEN_AUD_PERIOD_FRAMES * ELDEN_AUD_CHANNELS; ++i) {
                    int32_t s = st->rawPeriod[i];
                    if (s != 1) allSentinel = false;
                    uint32_t a = (uint32_t)(s < 0 ? -s : s);
                    if (a > periodPeak) periodPeak = a;
                }
                if (allSentinel) {
                    ++rx.untouchedPeriods;
                    memset(st->rawPeriod, 0, ELDEN_AUD_PERIOD_BYTES);
                } else if (periodPeak == 0u) {
                    ++rx.zeroedPeriods;
                } else if (periodPeak < 4u) {
                    ++rx.lowPeriods;
                } else {
                    ++rx.nonzeroPeriods;
                    if (!rx.loggedNonzero) {
                        rx.loggedNonzero = true;
                        printf("ELDEN-AUDIO: 1C sess#%u FIRST LIVE PCM peak=%u frame=%llu cpos=%llu\n",
                               rx.sessionId, periodPeak, (unsigned long long)rx.readFrame,
                               (unsigned long long)elden_audio_device_client_pos());
                    }
                }

                uint32_t slot = rx.slotCursor++ % kDmaSlots;
                uint32_t offset = slot * ELDEN_AUD_PERIOD_BYTES;
                int16_t *dst = reinterpret_cast<int16_t *>(st->dmaVa + offset);
                elden_limiter_run(&st->limiter, st->rawPeriod, dst, ELDEN_AUD_PERIOD_FRAMES);
                cleanToPoc(dst, ELDEN_AUD_PERIOD_BYTES);

                uint32_t tok = ++st->nextToken;
                uint32_t len = elden_ar_write_buf(st->pktBuf, sizeof(st->pktBuf), tok,
                                                  st->dspBase + offset, st->memHandle, ELDEN_AUD_PERIOD_BYTES);
                if (sheng_adsp_send(st->chan, st->pktBuf, len) == 0) {
                    ++rx.submitted;
                }
                if ((rx.submitted % 500u) == 0u) {
                    printf("ELDEN-AUDIO: 1C sess#%u sub=%u unt=%u zro=%u low=%u nz=%u werr=%u peak=%u/%u cpos=%llu hw=%llu\n",
                           rx.sessionId, rx.submitted, rx.untouchedPeriods, rx.zeroedPeriods, rx.lowPeriods, rx.nonzeroPeriods,
                           st->writeErrCount, st->limiter.peak_in, st->limiter.peak_out,
                           (unsigned long long)elden_audio_device_client_pos(),
                           (unsigned long long)rx.hwSample);
                }
            }
        }

        if (!didWork) IOSleep(2);
    }
}

static void audioThread(void *arg, wait_result_t)
{
    auto *st = static_cast<AudioState *>(arg);
    thread_set_thread_name(current_thread(), "elden-audio");
    elden_bind_ncc0(2);

    /* Wait for display/backlight & early boot to settle (avoids contending with early I2C10/ADSP boot). */
    IOSleep(4000);

    const bool needSpk = (st->mode >= 1u);
    const bool needSmmu = (st->mode >= 2u || st->micMode >= 1u);
    if (!mapWindows(st, needSpk, needSmmu)) {
        printf("ELDEN-AUDIO: mmio map failed mode=%u mic=%u\n", st->mode, st->micMode);
        goto out;
    }

    {
        const EldenAudHwIo hwIo = { st, hwRead32, hwWrite32, hwDelayUs, hwGccLock };
        st->hw.io = hwIo;

        if (needSpk) {
            int rc = elden_aud_hw_i2c_init(&st->hw, &hwIo);
            printf("ELDEN-AUDIO: mode=%u i2c9 init=%d fw=%#x cfg=%#x\n",
                   st->mode, rc, st->hw.se_fw, st->hw.se_config);
            if (rc == 0) {
                const EldenAwIo awIo = { st, awRead16, awWrite16, awSetReset, hwDelayUs };
                int rl = elden_aw88461_probe_and_load(&st->left,  &awIo, ELDEN_AW88461_LEFT_ADDR,  0u);
                int rr = elden_aw88461_probe_and_load(&st->right, &awIo, ELDEN_AW88461_RIGHT_ADDR, 1u);
                printf("ELDEN-AUDIO: aw88461 L(0x34)=%d id=%#x i2s=%#x sc=%#x | R(0x37)=%d id=%#x i2s=%#x sc=%#x xfers=%u/%u\n",
                       rl, st->left.chip_id, st->left.last_i2sctrl1, st->left.last_sysctrl,
                       rr, st->right.chip_id, st->right.last_i2sctrl1, st->right.last_sysctrl,
                       st->hw.transfers, st->hw.failures);
                st->hasSpeakers = (rl == 0 || rr == 0);
            }
        }

        if (st->mode >= 3u && st->hasSpeakers) {
            runPhase1C(st);
        } else if (st->mode == 2u && st->hasSpeakers) {
            runPhase1B(st);
        } else if (st->micMode >= 2u) {
            runPhase1C(st);
        } else if (st->micMode == 1u) {
            if (bringUpAdspAndDma(st, "MIC1")) {
                (void)bringUpAndProbeMic(st);
                releaseAdspDma(st);
            }
        }

        if (needSpk) (void)elden_aud_hw_i2c_release(&st->hw);
    }

    unmapWindows(st);
out:
    __atomic_store_n(&gMicProbePending, 0u, __ATOMIC_RELEASE);
    /* If st->chan was registered on AdspProbe, keep AudioState & its lock alive so late callbacks cannot UAF. */
    if (!st->chan) {
        if (st->lock) { IOLockFree(st->lock); st->lock = nullptr; }
        IOFreeData(st, sizeof(*st));
    }
    thread_terminate(current_thread());
}

} // namespace

extern "C" bool elden_audio_mic_probe_pending(void)
{
    return __atomic_load_n(&gMicProbePending, __ATOMIC_ACQUIRE) != 0u;
}

extern "C" int elden_audio_is_active(void)
{
    return (__atomic_load_n(&gAudioActiveMask, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

extern "C" void elden_audio_probe(void)
{
    unsigned mode = readConfigU32("elden-audio", 0u);
    unsigned micMode = readConfigU32("elden-mic", 0u);
    if (mode == 0u && micMode == 0u) return;
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    if (micMode >= 1u) {
        __atomic_store_n(&gMicProbePending, 1u, __ATOMIC_RELEASE);
    }

    auto *st = static_cast<AudioState *>(IOMallocZeroData(sizeof(AudioState)));
    if (!st) {
        __atomic_store_n(&gMicProbePending, 0u, __ATOMIC_RELEASE);
        printf("ELDEN-AUDIO: alloc failed\n");
        return;
    }
    st->mode        = mode;
    st->toneMode    = readConfigU32("elden-audio-tone", 1u);
    st->volume      = readConfigU32("elden-audio-vol", 900u);
    st->volMax      = readConfigU32("elden-audio-vol-max", 900u);
    st->ceilingDb   = readConfigU32("elden-audio-ceil", ELDEN_LIM_DEFAULT_DB);
    st->micMode     = micMode;
    st->micPmEnabled = (readConfigU32("elden-mic-pm", 1u) != 0u);
    st->micGain     = readConfigU32("elden-mic-gain", ELDEN_WCD_DEFAULT_ADC_GAIN);
    st->micChannels = readConfigU32("elden-mic-ch", 2u);
    if (st->micChannels != 1u && st->micChannels != 2u) st->micChannels = 2u;
    st->lock        = IOLockAlloc();
    if (!st->lock) {
        __atomic_store_n(&gMicProbePending, 0u, __ATOMIC_RELEASE);
        IOFreeData(st, sizeof(*st));
        return;
    }

    thread_t thr = THREAD_NULL;
    kern_return_t kr = kernel_thread_start(audioThread, st, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        __atomic_store_n(&gMicProbePending, 0u, __ATOMIC_RELEASE);
        printf("ELDEN-AUDIO: thread start failed kr=%d\n", (int)kr);
        IOLockFree(st->lock);
        IOFreeData(st, sizeof(*st));
    }
}

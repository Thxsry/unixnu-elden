/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual X-Axis Haptics (2x Awinic AW86937) Phase 1 kernel probe & click helper for 24B156.
 *
 * Safety & footprint invariants:
 *   1. 100% INERT unless /chosen elden-haptics >= 1 OR boot-arg elden-haptics >= 1.
 *   2. Zero static C++ constructors (__GLOBAL__sub_I_); zero FP/SIMD (-mgeneral-regs-only).
 *   3. All runtime state heap-allocated via IOMallocZeroData (kernel __DATA stays near zero).
 *   4. GCC+0x52008 vote serialized via exact shared weak sm8750_gcc_vote_owner (tag 'HAPT').
 *   5. Boost voltage hard-capped at 8.5 V (PLAYCFG1 = 0x0f, stock TB322FC DT); mandatory 2-step STOP. */

#include "EldenHapticsProbe.h"
#include "EldenAw86937.h"
#include "EldenHapticsHw.h"
#include "EldenHapticsSysctl.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
__attribute__((weak)) bool elden_audio_mic_probe_pending(void);
void elden_bind_ncc0(unsigned core);
}

namespace {

struct HapticsState {
    unsigned mode;
    unsigned playMode; /* 0 = CONT short pulse, 1 = inline RAM click */
    bool leftReady;
    bool rightReady;

    IOLock *lock;
    IOMemoryMap *maps[EldenHaptWinCount];
    uintptr_t bases[EldenHaptWinCount];
    uint32_t sizes[EldenHaptWinCount];

    EldenHaptHw hw;
    EldenAw86937 left;
    EldenAw86937 right;
};

static volatile uint32_t gStarted;
static HapticsState *gState;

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
            return (unsigned)raw;
        }
    }
    if (PE_parse_boot_argn(key, &v, sizeof(v))) return v;
    return fallback;
}

static void unmapWindows(HapticsState *st)
{
    for (unsigned i = 0; i < EldenHaptWinCount; ++i) {
        OSSafeReleaseNULL(st->maps[i]);
        st->bases[i] = 0;
        st->sizes[i] = 0;
    }
}

static bool mapWindows(HapticsState *st)
{
    static const struct { uint64_t pa; uint32_t bytes; } winDesc[EldenHaptWinCount] = {
        [EldenHaptWinGcc]     = { ELDEN_HAPT_GCC_PA, ELDEN_HAPT_GCC_BYTES },
        [EldenHaptWinSe]      = { ELDEN_HAPT_SE_PA,  ELDEN_HAPT_SE_BYTES  },
        [EldenHaptWinPinSda]  = { ELDEN_HAPT_TLMM_PA + (uint64_t)ELDEN_HAPT_GPIO_SDA   * ELDEN_HAPT_GPIO_STRIDE, ELDEN_HAPT_GPIO_STRIDE },
        [EldenHaptWinPinScl]  = { ELDEN_HAPT_TLMM_PA + (uint64_t)ELDEN_HAPT_GPIO_SCL   * ELDEN_HAPT_GPIO_STRIDE, ELDEN_HAPT_GPIO_STRIDE },
        [EldenHaptWinPinRstL] = { ELDEN_HAPT_TLMM_PA + (uint64_t)ELDEN_HAPT_GPIO_RST_L * ELDEN_HAPT_GPIO_STRIDE, ELDEN_HAPT_GPIO_STRIDE },
        [EldenHaptWinPinRstR] = { ELDEN_HAPT_TLMM_PA + (uint64_t)ELDEN_HAPT_GPIO_RST_R * ELDEN_HAPT_GPIO_STRIDE, ELDEN_HAPT_GPIO_STRIDE },
    };
    for (unsigned i = 0; i < EldenHaptWinCount; ++i) {
        IODeviceMemory *mem = IODeviceMemory::withRange(winDesc[i].pa, winDesc[i].bytes);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        uintptr_t va = map ? map->getVirtualAddress() : 0;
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

static uint32_t hwRead32(void *ctx, enum EldenHaptWin w, uint32_t off)
{
    auto *st = static_cast<HapticsState *>(ctx);
    unsigned idx = (unsigned)w;
    if (idx >= EldenHaptWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return UINT32_MAX;
    }
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(st->bases[idx] + off) : "memory");
    return v;
}

static void hwWrite32(void *ctx, enum EldenHaptWin w, uint32_t off, uint32_t val)
{
    auto *st = static_cast<HapticsState *>(ctx);
    unsigned idx = (unsigned)w;
    if (idx >= EldenHaptWinCount || (off & 3u) || off + 4u > st->sizes[idx] || !st->bases[idx]) {
        return;
    }
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(st->bases[idx] + off) : "memory");
}

static void hwDelayUs(void *, unsigned us)
{
    if (us >= 2000u) IOSleep(us / 1000u);
    else IODelay(us);
}

static int hwGccLock(void *, bool acquire)
{
    if (!acquire) {
        uint32_t expected = ELDEN_HAPT_GCC_OWNER_TAG;
        return __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -16;
    }
    for (unsigned i = 0; i < 500u; ++i) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected,
                                        ELDEN_HAPT_GCC_OWNER_TAG, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 0;
        }
        IODelay(10);
    }
    return -16;
}

static int awRead8(void *ctx, uint8_t addr, uint8_t reg, uint8_t *val)
{
    return elden_hapt_hw_i2c_read8(&static_cast<HapticsState *>(ctx)->hw, addr, reg, val);
}

static int awWrite8(void *ctx, uint8_t addr, uint8_t reg, uint8_t val)
{
    return elden_hapt_hw_i2c_write8(&static_cast<HapticsState *>(ctx)->hw, addr, reg, val);
}

static int awReadBurst(void *ctx, uint8_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
    return elden_hapt_hw_i2c_read_burst(&static_cast<HapticsState *>(ctx)->hw, addr, reg, buf, len);
}

static int awWriteBurst(void *ctx, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t len)
{
    return elden_hapt_hw_i2c_write_burst(&static_cast<HapticsState *>(ctx)->hw, addr, reg, buf, len);
}

static int awSetReset(void *ctx, uint8_t ch, bool assertReset)
{
    return elden_hapt_hw_set_reset(&static_cast<HapticsState *>(ctx)->hw, ch, assertReset);
}

/* Executes one crisp pulse on selected channels while caller holds st->lock. */
static int runTapLocked(HapticsState *st, unsigned mask, unsigned gain, bool logStatus, const char *tag)
{
    const bool useL = ((mask & ELDEN_HAPTICS_MASK_LEFT) != 0u) && st->leftReady;
    const bool useR = ((mask & ELDEN_HAPTICS_MASK_RIGHT) != 0u) && st->rightReady;
    if (!useL && !useR) return -19;

    const bool useRam = (st->playMode == 1u) &&
                        (!useL || st->left.ram_loaded) &&
                        (!useR || st->right.ram_loaded);

    const uint8_t maxLvl = useRam ? AW86937_RAM_GAIN_MAX : AW86937_CONT_DRV1_LVL_MAX;
    uint8_t lvl = (gain == 0u) ? (useRam ? AW86937_RAM_GAIN_DEFAULT : AW86937_CONT_DRV1_LVL_DEFAULT)
                               : (uint8_t)(gain > maxLvl ? maxLvl : gain);

    uint8_t preGlbL = 0, preIntL = 0, preGlbR = 0, preIntR = 0;
    if (useL) (void)elden_aw86937_check_status(&st->left,  &preGlbL, &preIntL);
    if (useR) (void)elden_aw86937_check_status(&st->right, &preGlbR, &preIntR);

    int rcL = 0, rcR = 0;
    if (useRam) {
        if (useL) rcL = elden_aw86937_ram_arm(&st->left,  lvl, 2u);
        if (useR) rcR = elden_aw86937_ram_arm(&st->right, lvl, 2u);
    } else {
        if (useL) rcL = elden_aw86937_cont_arm(&st->left,  lvl);
        if (useR) rcR = elden_aw86937_cont_arm(&st->right, lvl);
    }
    if ((!useL || rcL == 0) && (!useR || rcR == 0)) {
        if (useL) rcL = elden_aw86937_go(&st->left);
        if (useR) rcR = elden_aw86937_go(&st->right);
    }

    uint8_t midGlbL = 0, midIntL = 0, midGlbR = 0, midIntR = 0;
    const unsigned slices = useRam ? 4u : 5u; /* RAM ~20 ms, CONT 25 ms */
    for (unsigned s = 0; s < slices; ++s) {
        IOSleep(5);
        uint8_t gL = 0, iL = 0, gR = 0, iR = 0;
        if (useL && rcL == 0) {
            int chk = elden_aw86937_check_status(&st->left, &gL, &iL);
            if (s == 0u) { midGlbL = gL; midIntL = iL; }
            if (chk != 0) rcL = chk;
        }
        if (useR && rcR == 0) {
            int chk = elden_aw86937_check_status(&st->right, &gR, &iR);
            if (s == 0u) { midGlbR = gR; midIntR = iR; }
            if (chk != 0) rcR = chk;
        }
    }

    if (useL) {
        int sL = elden_aw86937_stop(&st->left);
        if (rcL == 0) rcL = sL;
    }
    if (useR) {
        int sR = elden_aw86937_stop(&st->right);
        if (rcR == 0) rcR = sR;
    }

    uint8_t postGlbL = 0, postIntL = 0, postGlbR = 0, postIntR = 0;
    if (useL) {
        int chk = elden_aw86937_check_status(&st->left, &postGlbL, &postIntL);
        if (rcL == 0) rcL = chk;
    }
    if (useR) {
        int chk = elden_aw86937_check_status(&st->right, &postGlbR, &postIntR);
        if (rcR == 0) rcR = chk;
    }

    if (logStatus) {
        printf("ELDEN-HAPTICS: %s mode=%s lvl=%#x L(rc=%d glb=%#x->%#x->%#x int=%#x/%#x/%#x) R(rc=%d glb=%#x->%#x->%#x int=%#x/%#x/%#x)\n",
               tag ? tag : "tap", useRam ? "ram" : "cont", (unsigned)lvl,
               rcL, (unsigned)preGlbL, (unsigned)midGlbL, (unsigned)postGlbL,
               (unsigned)preIntL, (unsigned)midIntL, (unsigned)postIntL,
               rcR, (unsigned)preGlbR, (unsigned)midGlbR, (unsigned)postGlbR,
               (unsigned)preIntR, (unsigned)midIntR, (unsigned)postIntR);
    }
    return (rcL != 0) ? rcL : rcR;
}

static void runSelfTest(HapticsState *st)
{
    /* Wait t+3s after probe, and serialize after ELDEN-MIC boot probe so LRA vibration never clips mic capture. */
    IOSleep(3000);
    for (unsigned waited = 0u; waited < 8000u && elden_audio_mic_probe_pending && elden_audio_mic_probe_pending(); waited += 50u) {
        IOSleep(50);
    }
    printf("ELDEN-HAPTICS: self-test start (L 2x -> 300ms -> R 2x -> 300ms -> Dual L+R)\n");

    IOLockLock(st->lock);
    if (st->leftReady) {
        (void)runTapLocked(st, ELDEN_HAPTICS_MASK_LEFT, AW86937_CONT_DRV1_LVL_DEFAULT, true, "L-tap1");
        IOSleep(120);
        (void)runTapLocked(st, ELDEN_HAPTICS_MASK_LEFT, AW86937_CONT_DRV1_LVL_DEFAULT, true, "L-tap2");
    }
    IOSleep(300);
    if (st->rightReady) {
        (void)runTapLocked(st, ELDEN_HAPTICS_MASK_RIGHT, AW86937_CONT_DRV1_LVL_DEFAULT, true, "R-tap1");
        IOSleep(120);
        (void)runTapLocked(st, ELDEN_HAPTICS_MASK_RIGHT, AW86937_CONT_DRV1_LVL_DEFAULT, true, "R-tap2");
    }
    IOSleep(300);
    if (st->leftReady || st->rightReady) {
        (void)runTapLocked(st, ELDEN_HAPTICS_MASK_BOTH, AW86937_CONT_DRV1_LVL_DEFAULT, true, "Dual-LR");
    }
    IOLockUnlock(st->lock);

    printf("ELDEN-HAPTICS: self-test done L(glb=%#x fault=%u) R(glb=%#x fault=%u) xfers=%u/%u\n",
           (unsigned)st->left.last_glbrd5, (unsigned)st->left.faulted,
           (unsigned)st->right.last_glbrd5, (unsigned)st->right.faulted,
           st->hw.transfers, st->hw.failures);
}

static void hapticsThread(void *arg, wait_result_t)
{
    auto *st = static_cast<HapticsState *>(arg);
    thread_set_thread_name(current_thread(), "elden-haptics");
    elden_bind_ncc0(2);

    /* Wait briefly for Touch SPI4 (Wrap1 SE4) and early boot to settle before touching GCC+0x52008. */
    IOSleep(2500);

    if (!mapWindows(st)) {
        printf("ELDEN-HAPTICS: mmio map failed mode=%u\n", st->mode);
        goto fail_free;
    }

    {
        const EldenHaptHwIo hwIo = { st, hwRead32, hwWrite32, hwDelayUs, hwGccLock };
        int rc = elden_hapt_hw_i2c_init(&st->hw, &hwIo);
        printf("ELDEN-HAPTICS: mode=%u play=%u i2c6 init=%d fw=%#x cfg=%#x votes=%#x\n",
               st->mode, st->playMode, rc, st->hw.se_fw, st->hw.se_config, st->hw.added_votes);
        if (rc != 0) goto fail_unmap;

        const EldenAw86937Io awIo = {
            st, awRead8, awWrite8, awReadBurst, awWriteBurst, awSetReset, hwDelayUs
        };
        int rl = elden_aw86937_probe(&st->left,  &awIo, ELDEN_AW86937_LEFT_ADDR,  0u);
        int rr = elden_aw86937_probe(&st->right, &awIo, ELDEN_AW86937_RIGHT_ADDR, 1u);

        int ramL = (rl == 0) ? elden_aw86937_load_ram_waveform(&st->left)  : rl;
        int ramR = (rr == 0) ? elden_aw86937_load_ram_waveform(&st->right) : rr;

        st->leftReady  = (rl == 0);
        st->rightReady = (rr == 0);

        printf("ELDEN-HAPTICS: L(0x5a)=%d id=%#x rev=%#x cfg1=%#x glb=%#x int=%#x ram=%d | "
               "R(0x5b)=%d id=%#x rev=%#x cfg1=%#x glb=%#x int=%#x ram=%d xfers=%u/%u\n",
               rl, (unsigned)st->left.chip_id, (unsigned)st->left.rev_id,
               (unsigned)st->left.last_playcfg1, (unsigned)st->left.last_glbrd5,
               (unsigned)st->left.last_sysint, ramL,
               rr, (unsigned)st->right.chip_id, (unsigned)st->right.rev_id,
               (unsigned)st->right.last_playcfg1, (unsigned)st->right.last_glbrd5,
               (unsigned)st->right.last_sysint, ramR,
               st->hw.transfers, st->hw.failures);

        if (!st->leftReady && !st->rightReady) {
            (void)elden_hapt_hw_i2c_release(&st->hw);
            goto fail_unmap;
        }

        /* Publish live state for elden_haptics_click() (serialized via st->lock). */
        __atomic_store_n(&gState, st, __ATOMIC_RELEASE);

        if (st->mode >= 2u) {
            runSelfTest(st);
        }
        if (elden_haptics_p2_publish(st->lock, &st->left, &st->right,
                                     st->leftReady, st->rightReady,
                                     st->mode, st->playMode) == 0) {
            elden_haptics_p2_run();
        }
    }

    thread_terminate(current_thread());
    return;

fail_unmap:
    unmapWindows(st);
fail_free:
    if (st->lock) {
        IOLockFree(st->lock);
        st->lock = nullptr;
    }
    IOFreeData(st, sizeof(*st));
    thread_terminate(current_thread());
}

} // namespace

extern "C" void elden_haptics_probe(void)
{
    const unsigned mode = readConfigU32("elden-haptics", 0u);
    if (mode == 0u) return;
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    auto *st = static_cast<HapticsState *>(IOMallocZeroData(sizeof(HapticsState)));
    if (!st) {
        printf("ELDEN-HAPTICS: alloc failed\n");
        return;
    }
    st->mode = mode;
    st->playMode = readConfigU32("elden-haptics-play", 0u);
    st->lock = IOLockAlloc();
    if (!st->lock) {
        IOFreeData(st, sizeof(*st));
        return;
    }

    thread_t thr = THREAD_NULL;
    kern_return_t kr = kernel_thread_start(hapticsThread, st, &thr);
    if (kr == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    } else {
        printf("ELDEN-HAPTICS: thread start failed kr=%d\n", (int)kr);
        IOLockFree(st->lock);
        IOFreeData(st, sizeof(*st));
    }
}

extern "C" int elden_haptics_click(unsigned mask, unsigned gain)
{
    HapticsState *st = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return -19;
    if ((mask & ELDEN_HAPTICS_MASK_BOTH) == 0u) return -22;

    IOLockLock(st->lock);
    int rc = runTapLocked(st, mask, gain, false, "click");
    IOLockUnlock(st->lock);
    return rc;
}

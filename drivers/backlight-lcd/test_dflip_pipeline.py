#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan unit test suite for NativeLegacyDisplay's DirectFlip 3-stage pipeline,
RB1 fence IRQ wakeups, exact 120 Hz refresh period, and idle-to-active touch-wake hook.

Extracts and compiles the real production methods directly from NativeLegacyDisplay.cpp.
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

def locate_source():
    if len(sys.argv) > 1:
        return Path(sys.argv[1])
    here = Path(__file__).resolve().parent
    for cand in (here / 'NativeLegacyDisplay.cpp', here.parent / 'NativeLegacyDisplay.cpp'):
        if cand.is_file():
            return cand
    raise SystemExit('Could not locate NativeLegacyDisplay.cpp; pass its path as argv[1]')

source = locate_source()
text = source.read_text()

def slice_between(start_marker, end_marker, keep=''):
    at = text.index(start_marker)
    end = text.index(end_marker, at)
    return text[at:end].replace(' override', '') + keep

snippets = [
    # 1. Validated queue & FIFO sequencing helpers
    slice_between('    bool isValidated(', '    uint64_t traceRequestIds[8];'),
    slice_between('    uint64_t sinceValidated(', '    void noteFlipDelay('),
    slice_between('    void addValidated(', '#include "EldenLegacyScanout.inc"'),
    # 2. GPU fence IRQ handler
    slice_between('    static void onGpuFenceRetired(', '    void attachFenceIrq('),
    # 3. gpuWrote + fenceTick
    slice_between('    bool gpuWrote(', '    static void fenceFired('),
    slice_between('    void fenceTick()', '    static void latchFired('),
    # 4. DirectFlip 3-stage pipeline (struct DflipFrame .. end of dflipKick)
    slice_between('    struct DflipFrame {', '    // Back to the boot loader\'s memory'),
    # 5. Exact panel refresh period & Mach tick conversion
    slice_between('    static constexpr uint64_t kEldenPanel120PeriodNs=', '    void startVsync('),
    # 6. Idle-to-active touch-wake hook
    slice_between('    void noteTouchWake()', '    IOReturn setScanoutProbeHold('),
    # 7. getRefreshAttributes
    slice_between('    bool getRefreshAttributes(', '    bool kicking='),
    # 8. cancelSwapsAfterTimeout
    slice_between('    bool cancelSwapsAfterTimeout()', '\n    }\n#endif', '\n    }\n'),
]

# Remove kernel-only CPU-fill/hash/IOLog heavy helpers that reference IODeviceMemory/IOMemoryMap
# by replacing dflipCpuFill body with a host stub inside the extracted block.
dflip_idx = 6
dflip_block = snippets[dflip_idx]
cpu_fill_start = dflip_block.index('    bool dflipCpuFill(')
cpu_fill_end = dflip_block.index('    DflipFrame dflipCopyFrame(')
dflip_block = (
    dflip_block[:cpu_fill_start]
    + '    bool dflipCpuFill(int,IOMemoryDescriptor *,uint64_t,uint32_t,uint32_t,bool) { return true; }\n'
    + dflip_block[cpu_fill_end:]
)
hash_start = dflip_block.index('    bool dflipHash(')
hash_end = dflip_block.index('    static void dfCount(')
dflip_block = (
    dflip_block[:hash_start]
    + '    bool dflipHash(int,uint32_t out[2]) { out[0]=0; out[1]=0; return false; }\n'
    + '    void dflipCheckFlip(int,uint32_t) {}\n'
    + dflip_block[hash_end:]
)
start_idx = dflip_block.index('    void dflipStart(')
active_idx = dflip_block.index('    // The copy client owns')
snippets[dflip_idx] = dflip_block[:start_idx] + dflip_block[active_idx:]

harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

struct OSObject {
    unsigned refs=1;
    void retain() { ++refs; }
    void release() { assert(refs>0); --refs; }
};
#define OSSafeReleaseNULL(p) do { if(p){ (p)->release(); (p)=nullptr; } } while(0)

struct IOMemoryDescriptor : public OSObject {
    uint64_t pa=0;
    uint64_t len=1904ull*3040ull*4ull;
    int prepare() { return 0; }
    void complete() {}
    uint64_t getLength() const { return len; }
    uint64_t getPhysicalSegment(uint64_t off, uint64_t *outLen, unsigned) {
        *outLen = len - off;
        return pa + off;
    }
};

static constexpr int kIOReturnSuccess=0;
static constexpr unsigned kIOMemoryMapperNone=0;
using IOByteCount=uint64_t;
using addr64_t=uint64_t;
static constexpr unsigned kRequestSurfaces=0;

struct OriginalLegacySwapRequest {
    OSObject *surface=nullptr;
    uint32_t id=0;
};

struct FrameInfoLatch {
    uint64_t time=0;
    uint32_t line=0;
};

// Host clock: 19.2 MHz timebase (52.083333... ns/tick) to verify exact nsToAbsNearest rounding!
static uint64_t gNowNs=1000000000ull; // 1.0 s
static uint64_t mach_absolute_time() {
    // 19.2 MHz = 19,200,000 ticks/sec = 192 / 10000 ticks/ns
    return uint64_t((__uint128_t(gNowNs) * 19200000ull) / 1000000000ull);
}
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *out) {
    *out = uint64_t((__uint128_t(ticks) * 1000000000ull) / 19200000ull);
}
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) {
    *out = uint64_t((__uint128_t(ns) * 19200000ull) / 1000000000ull);
}

static uint32_t native_legacy_direct[14];
static uint32_t native_legacy_dflip[24];
static uint64_t native_legacy_dflip_pipe[10];
static uint64_t native_legacy_swap_timeouts;
static uint32_t native_legacy_early_retires;
static uint32_t native_legacy_swap_count;
static uint64_t gSwapRingBuf[4096][4];
static volatile uint64_t (*native_legacy_swap_ring)[4] = gSwapRingBuf;

static unsigned gRefreshHz=120;
static unsigned gVsyncFixed=0;
static uint32_t gCustomPeriodNs=0;
static bool PE_parse_boot_argn(const char *name, void *out, int) {
    if(!std::strcmp(name,"vsync-fixed")) { *static_cast<unsigned *>(out)=gVsyncFixed; return gVsyncFixed!=0; }
    if(!std::strcmp(name,"vsync-period-ns") && gCustomPeriodNs) { *static_cast<uint32_t *>(out)=gCustomPeriodNs; return true; }
    return false;
}
static unsigned native_legacy_refresh_hz() { return gRefreshHz; }
static void native_legacy_vsync_observed(unsigned,unsigned) {}
static void native_legacy_swap_stage(unsigned) {}
static void native_legacy_transfer_observed(int,const OriginalLegacySwapRequest *,uint64_t) {}
static void native_legacy_gpu_fallback_observed(int) {}
static bool native_legacy_gpu_flip_ready() { return true; }
static uint32_t elden_rot_diag_enabled() { return 0; }
static void adreno830_dcvs_late_frame(uint32_t) {}

#define IOLog(...) ((void)0)

// Fake GPU fences (RB0 + per-surface RB1)
static bool gGpuKnown=true;
static uint32_t gGpuSubmitted=10, gGpuRetired=10;
static bool gRb1Enabled=false;
static uint64_t gRb1Pa=0;
static uint32_t gRb1Fence=0x80000001u;
static bool gRb1Done=true;

static bool native_adreno_fences_detail(uint32_t *sub,uint32_t *ret,uint32_t *extra) {
    extra[0]=0; extra[1]=0; extra[2]=2;
    if(!gGpuKnown)return false;
    *sub=gGpuSubmitted; *ret=gGpuRetired;
    return true;
}
static bool native_adreno_fences(uint32_t *sub,uint32_t *ret) {
    uint32_t extra[3]={};
    return native_adreno_fences_detail(sub,ret,extra);
}
static bool native_adreno_surface_write_fence_pa(uint64_t pa,uint32_t *outFence,bool *done) {
    if(!gRb1Enabled || pa!=gRb1Pa)return false;
    *outFence=gRb1Fence;
    *done=gRb1Done;
    return true;
}

static bool eldenDisplayFenceAtOrAfter(uint32_t retired,uint32_t target) {
    return int32_t(retired-target)>=0;
}

struct FakeSurface : public OSObject {
    IOMemoryDescriptor mem;
    uint32_t fmt=0x42475241u; // 'BGRA'
    uint32_t planes=0;
};
static IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *s) {
    return s ? &static_cast<FakeSurface *>(s)->mem : nullptr;
}
static uint32_t native_legacy_surface_format(OSObject *s) {
    return s ? static_cast<FakeSurface *>(s)->fmt : 0;
}
static uint32_t native_legacy_surface_planes(OSObject *s) {
    return s ? static_cast<FakeSurface *>(s)->planes : 0;
}
static bool nativeBgra(uint32_t fmt,uint32_t planes) { return fmt==0x42475241u && planes==0; }

// Copy-client mock
static bool gCopyOfferAccept=true;
static bool gCopyOrdered=false;
static uint64_t gLastCopyTicket=0;
static uint32_t gLastCopySlot=0;
static bool native_legacy_gpu_offer_flip(void *,IOMemoryDescriptor *,uint64_t,uint32_t,uint32_t,uint32_t,uint64_t ticket,uint32_t slot,bool *ordered) {
    if(!gCopyOfferAccept)return false;
    gLastCopyTicket=ticket; gLastCopySlot=slot; *ordered=gCopyOrdered;
    return true;
}

enum {GpuTraceDisplayFence=22};
template<class... Args> static void gpuTraceEvent(Args...) {}

struct IOTimerEventSource {
    unsigned delay=0, sets=0, cancels=0;
    void setTimeoutUS(unsigned us) { delay=us; ++sets; }
    void cancelTimeout() { delay=0; ++cancels; }
};
struct IOInterruptEventSource {
    unsigned wakes=0;
    void interruptOccurred(void *,void *,int) { ++wakes; }
};

struct NativeLegacyDisplay;
static NativeLegacyDisplay *gDirectDisplay=nullptr;

struct IOMobileFramebufferLegacy : public OSObject {
    bool getRefreshAttributes(uint64_t *words,bool) {
        // Stock 60 Hz default before override
        words[0]=71582788ull; words[1]=320000ull;
        words[2]=178956970ull; words[3]=800000ull;
        return true;
    }
};

struct NativeLegacyDisplay : public IOMobileFramebufferLegacy {
    static constexpr unsigned kDirectSlots=6;
    static constexpr uint32_t kCtlFlush=0x15018;
    static constexpr uint32_t kFencePollUs=100, kFenceSafetyPollUs=2000;
    static constexpr uint32_t kLatchPollUs=100, kLatchSafetyPollUs=12000;

    struct DirectSlot {
        OSObject *surface=nullptr;
        IOMemoryDescriptor *memory=nullptr;
        uint32_t iova=0;
        uint64_t used=0;
        uint64_t physical=0;
        uint32_t stride=0,width=0,height=0;
        bool leaveValid=false;
        uint32_t flipHash=0,latchHash=0,leaveHash=0;
    };
    DirectSlot directSlots[kDirectSlots]={};
    uint64_t directClock=0;
    int shownSlot=-1, pendingSlot=-1;
    bool boardDpu=true, directBoot=true, shadowValid=false;

    // Hardware DPU register model
    uint32_t mdpRegs[0x40000/4]={};
    volatile uint32_t *mdp=mdpRegs;
    uint32_t hwUnderruns=0;
    bool hwVsyncActive=true, hwVsyncFaulted=false;
    uint32_t hwVsyncSeq=0;
    uint64_t hwVsyncAbs=0, hwVsyncCont=0;
    uint64_t dpuAvrLastFlipUs=0;
    bool dpuAvrActive=false;
    uint32_t dpuAvrActiveFlag=0;
    uint64_t touchWakeAtUs=0, touchWakeVsyncAbs=0, touchWakeVsyncCont=0;
    uint32_t touchWakePending=0;
    bool displaySleeping=false;
    uint32_t dispHwCollapsed=0;
    bool vsyncClientsWanted=false;

    // Swap queue model (mirrors IOMobileFramebufferLegacy tailq)
    std::vector<const OriginalLegacySwapRequest *> swapQueue;
    std::vector<uint32_t> retiredIds;
    std::vector<uint64_t> retiredFrameInfoTimes;
    std::vector<uint32_t> flippedIovas;

    // Validated tracking
    const OriginalLegacySwapRequest *validated[8]={};
    uint64_t validatedAt[8]={}, validatedKickAt[8]={}, validatedSeq[8]={}, traceRequestIds[8]={};
    uint64_t validatedNextSeq=0;
    uint32_t validatedFence[8]={};
    uint8_t validatedFenceValid[8]={};

    // Fence / timers / events
    const OriginalLegacySwapRequest *fenceFor=nullptr, *gpuRequest=nullptr, *flipGpuRequest=nullptr;
    uint32_t fenceTarget=0, fenceWaiting=0, fenceTargetAtomic=0, fenceIrqWakes=0, lastGpuFenceWaitUs=0;
    uint64_t fenceSince=0, gpuDoneUs=0, latchStart=0;
    bool fenceCaptured=false, fenceSlow=false, traceGpuComplete=false, gpuRetired=false;
    bool transferred=false, rekick=false, fenceIrqRegistered=true, flipSubmitOrdered=false;
    uint32_t native_legacy_tear[12]={};
    struct { bool drawing(){return false;} } *flipQueue=nullptr;

    IOTimerEventSource fenceTimerObj, latchTimerObj;
    IOTimerEventSource *fenceTimer=&fenceTimerObj, *latchTimer=&latchTimerObj;
    IOInterruptEventSource fenceIrqObj, vsyncIrqObj;
    IOInterruptEventSource *fenceIrqEvent=&fenceIrqObj, *vsyncIrqEvent=&vsyncIrqObj;

    uint64_t nowUs() const { return gNowNs/1000ull; }
    uint64_t traceId(const OriginalLegacySwapRequest *r) const { return r ? r->id : 0; }
    void stat(unsigned) {}
    void note(unsigned,int,const OriginalLegacySwapRequest *) {}
    void noteFlipDelay(const OriginalLegacySwapRequest *) {}
    void countFormat(unsigned) {}
    bool dflipCheckConfig() const { return false; }
    bool vsyncWanted() const { return vsyncClientsWanted; }
    uint32_t latchPollIntervalUs(bool sameFrame) const {
        return (sameFrame && hwVsyncActive && !hwVsyncFaulted) ? kLatchSafetyPollUs : kLatchPollUs;
    }
    uint64_t currentHardwareVsyncContTime(uint32_t *line) const {
        if(line)*line=0;
        return hwVsyncCont ? hwVsyncCont : mach_absolute_time();
    }
    const OriginalLegacySwapRequest *pendingSwapRequest() const {
        return swapQueue.empty() ? nullptr : swapQueue.front();
    }
    bool retireSwap(const OriginalLegacySwapRequest *req, bool, FrameInfoLatch timing={}) {
        if(swapQueue.empty() || swapQueue.front()!=req)return false;
        swapQueue.erase(swapQueue.begin());
        removeValidated(req);
        retiredIds.push_back(req->id);
        if(timing.time) {
            if(!retiredFrameInfoTimes.empty()) {
                assert(timing.time >= retiredFrameInfoTimes.back());
            }
            retiredFrameInfoTimes.push_back(timing.time);
        }
        return true;
    }
    void flip(uint32_t iova,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t) {
        assert((mdp[kCtlFlush/4] & 0x3u) == 0u); // Never write over an unlatched flush
        mdp[kCtlFlush/4] = 0x3u;
        dpuAvrLastFlipUs = nowUs();
        flippedIovas.push_back(iova);
    }
    int directSlot(OSObject *surface, IOMemoryDescriptor *memory) {
        ++directClock;
        for(unsigned k=0;k<kDirectSlots;++k) {
            if(directSlots[k].surface==surface && directSlots[k].memory==memory) {
                directSlots[k].used=directClock;
                return int(k);
            }
        }
        int pick=-1;
        for(unsigned k=0;k<kDirectSlots;++k) {
            if(int(k)==shownSlot || int(k)==pendingSlot || (dfReady.valid && dfReady.slot==int(k)))continue;
            if(pick<0 || !directSlots[k].surface || (directSlots[pick].surface && directSlots[k].used<directSlots[pick].used))
                pick=int(k);
        }
        if(pick<0)return -1;
        DirectSlot &slot=directSlots[pick];
        if(slot.surface) { OSSafeReleaseNULL(slot.memory); OSSafeReleaseNULL(slot.surface); }
        surface->retain(); memory->retain();
        slot={surface,memory,0x80000000u + uint32_t(pick)*0x02000000u,directClock,memory->pa,0,0,0,false,0,0,0};
        return pick;
    }

    void kickSwapQueue() {
        for(unsigned guard=0; guard<8; ++guard) {
            rekick=false;
            if(transferred || __atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE))return;
            const OriginalLegacySwapRequest *req = dflipNextRequest();
            if(!req)return;
            auto *surf = static_cast<FakeSurface *>(req->surface);
            dflipKick(req, surf, &surf->mem, 1904, 3040, 1904*4, surf->mem.len, surf->fmt==0x52476841u, 0);
            if(!rekick)break;
        }
    }

    // Mirrors sleep/wake DirectFlip transitions from setDisplaySleepGated()
    void simulateSleep() {
        __atomic_store_n(&displaySleeping,true,__ATOMIC_RELEASE);
        __atomic_store_n(&fenceWaiting,0u,__ATOMIC_RELEASE);
        if(fenceTimer)fenceTimer->cancelTimeout();
        if(dfPending.valid && (mdp[kCtlFlush/4] & 0x3u)==0u) dflipLatchTick();
    }
    void simulateWake() {
        __atomic_store_n(&displaySleeping,false,__ATOMIC_RELEASE);
        if(dfPending.valid && latchTimer) latchTimer->setTimeoutUS(latchPollIntervalUs(true));
        else if(!dfPending.valid && dfReady.valid) {
            const DflipFrame n=dfReady; dfReady={};
            native_legacy_dflip_pipe[1]=native_legacy_dflip_pipe[1]+1;
            dflipFlipNow(n);
        }
        if(fenceFor && !dfReady.valid && !dfCopy.valid) transferred=false;
        else dflipUpdateTransferred();
        kickSwapQueue();
    }

    void enqueueSwap(OriginalLegacySwapRequest *req) {
        swapQueue.push_back(req);
        addValidated(req);
        kickSwapQueue();
    }
    void simulateVsyncEdge(uint64_t advanceNs) {
        gNowNs += advanceNs;
        mdp[(0x35000+0xac)/4] += 1;
        // Hardware VSync latches CTL_FLUSH
        mdp[kCtlFlush/4] &= ~0x3u;
        const uint64_t ticks = mach_absolute_time();
        ++hwVsyncSeq;
        hwVsyncAbs = ticks;
        hwVsyncCont = ticks;
        ++hwVsyncSeq;
        dflipLatchTick();
    }
    void deliverFenceIrqIfWoken() {
        if(fenceIrqObj.wakes > 0) {
            fenceIrqObj.wakes = 0;
            if(fenceFor) fenceTick();
        }
    }

#include "methods.inc"
};

static void resetGlobals() {
    std::memset(native_legacy_direct,0,sizeof native_legacy_direct);
    std::memset(native_legacy_dflip,0,sizeof native_legacy_dflip);
    std::memset(native_legacy_dflip_pipe,0,sizeof native_legacy_dflip_pipe);
    native_legacy_swap_timeouts=0;
    native_legacy_early_retires=0;
    native_legacy_swap_count=0;
    gNowNs=1000000000ull;
    gGpuKnown=true; gGpuSubmitted=10; gGpuRetired=10;
    gRb1Enabled=false; gRb1Done=true;
    gCopyOfferAccept=true; gCopyOrdered=false;
}

static void initDisplay(NativeLegacyDisplay &d) {
    d.dflipOn=true;
    d.dflipMode=2;
    d.dflipReservedCount=3;
    d.dflipReservedPa[0]=0xfc800000ull;
    d.dflipReservedPa[1]=0xfe000000ull;
    d.dflipReservedPa[2]=0xff800000ull;
    d.dflipCopyW=1904; d.dflipCopyH=3040; d.dflipCopyStride=1904*4; d.dflipCopyFmt=0x236ffu;
    d.shownSlot=int(NativeLegacyDisplay::kDirectSlots); // boot reserved slot 0
    gDirectDisplay=&d;
}

int main() {
    // =========================================================================
    // TEST 1: Front-buffer safety invariant (never retire dfShown before CTL_FLUSH clears)
    // =========================================================================
    {
        resetGlobals();
        NativeLegacyDisplay d{};
        initDisplay(d);
        FakeSurface s1, s2; s1.mem.pa=0x100000000ull; s2.mem.pa=0x102000000ull;
        OriginalLegacySwapRequest r1{&s1, 1}, r2{&s2, 2};
        const int initialShown = d.shownSlot;

        d.enqueueSwap(&r1);
        assert(d.dfPending.valid && d.dfPending.request==&r1);
        assert((d.mdp[NativeLegacyDisplay::kCtlFlush/4] & 0x3u) == 0x3u);
        assert(d.shownSlot == initialShown);      // Boot front-buffer STILL scanning!
        assert(d.retiredIds.empty());             // Swap 1 NOT retired before latch!

        // Spurious early tick while CTL_FLUSH is still armed: MUST NOT retire or advance shownSlot!
        gNowNs += 2000000ull; // +2 ms
        d.dflipLatchTick();
        assert(d.dfPending.valid && d.dfPending.request==&r1);
        assert(d.shownSlot == initialShown);
        assert(d.retiredIds.empty());

        // Swap 2 arrives while Swap 1 awaits VSync: stages into dfReady, slot must not collide!
        d.enqueueSwap(&r2);
        const int r1Slot = d.dfPending.slot;
        const int r2Slot = d.dfReady.slot;
        assert(d.dfReady.valid && d.dfReady.request==&r2);
        assert(r2Slot != d.shownSlot && r2Slot != r1Slot);
        assert(d.retiredIds.empty());

        // DirectSlot allocator with 6 slots full must NEVER evict shownSlot, pendingSlot, or dfReady.slot!
        FakeSurface extras[6];
        for(unsigned i=0;i<6;++i) {
            extras[i].mem.pa = 0x110000000ull + uint64_t(i)*0x2000000ull;
            int sl = d.directSlot(&extras[i], &extras[i].mem);
            assert(sl>=0 && sl!=d.shownSlot && sl!=d.pendingSlot && sl!=d.dfReady.slot);
        }

        // Now VSync arrives -> CTL_FLUSH clears -> Swap 1 becomes shownSlot & retires, Swap 2 flips IMMEDIATELY!
        d.simulateVsyncEdge(6333061ull);
        assert(d.retiredIds.size()==1 && d.retiredIds[0]==1);
        assert(d.shownSlot == r1Slot);
        assert(d.dfPending.valid && d.dfPending.request==&r2 && d.pendingSlot==r2Slot && !d.dfReady.valid);
        assert((d.mdp[NativeLegacyDisplay::kCtlFlush/4] & 0x3u) == 0x3u);
        std::puts("  [1/8] PASS: Front-buffer safety & slot protection invariant");
    }

    // =========================================================================
    // TEST 2: Rapid 120 Hz triple-buffer arrivals — ZERO +8.33 ms queue-lock & honest telemetry
    // =========================================================================
    {
        resetGlobals();
        NativeLegacyDisplay d{};
        initDisplay(d);
        FakeSurface bufs[3];
        for(unsigned i=0;i<3;++i) bufs[i].mem.pa = 0x200000000ull + uint64_t(i)*0x2000000ull;
        OriginalLegacySwapRequest reqs[10];

        // Frame 0 arrives ready at t=0 -> flips immediately for VSync 1
        reqs[0]={&bufs[0], 100};
        d.enqueueSwap(&reqs[0]);
        assert(d.dfPending.valid && d.dfPending.request==&reqs[0]);
        assert(d.flippedIovas.size()==1);

        // Simulate 9 consecutive 120 Hz triple-buffered frames:
        // Each frame k arrives 6.333 ms BEFORE VSync k (2 ms after VSync k-1),
        // with GPU work taking 1.5 ms (finishing 4.833 ms BEFORE VSync k).
        for(unsigned k=1; k<10; ++k) {
            reqs[k]={&bufs[k%3], 100+k};
            gNowNs += 2000000ull; // +2.0 ms into frame
            gGpuSubmitted = 10 + k;
            gGpuRetired   = 10 + k - 1; // GPU still busy on frame k!
            d.enqueueSwap(&reqs[k]);
            // Must NOT be blocked by dfPending! Must already be waiting on frame k's GPU fence via IRQ!
            assert(d.fenceFor == &reqs[k]);
            assert(d.fenceWaiting == 1u);
            assert(!d.dfReady.valid);

            // +1.5 ms later, GPU finishes frame k -> fence IRQ wakes workloop -> stages into dfReady!
            gNowNs += 1500000ull;
            gGpuRetired = 10 + k;
            NativeLegacyDisplay::onGpuFenceRetired(gGpuRetired);
            assert(d.fenceIrqObj.wakes == 1u);
            d.deliverFenceIrqIfWoken();
            assert(d.fenceFor == nullptr);
            assert(d.dfReady.valid && d.dfReady.request==&reqs[k]);
            assert(d.dfReady.gpuFenceWaitUs == 1500u);
            assert(d.dfReady.preKickWaitUs == 0u);

            // +4.833061 ms later: VSync k edge!
            // Previous frame latches & retires, AND frame k promotes dfReady->dfPending in SAME dflipLatchTick!
            d.simulateVsyncEdge(4833061ull);
            assert(d.retiredIds.size() == k);
            assert(d.retiredIds.back() == 100 + k - 1);
            assert(d.dfPending.valid && d.dfPending.request==&reqs[k]);
            assert(!d.dfReady.valid);
            assert(d.dfPending.gpuFenceWaitUs == 1500u);
            assert(d.dfPending.queueWaitUs >= 4830u && d.dfPending.queueWaitUs <= 4835u);
        }
        // Final VSync latches frame 9
        d.simulateVsyncEdge(8333061ull);
        assert(d.retiredIds.size() == 10);
        for(unsigned k=0; k<10; ++k) assert(d.retiredIds[k] == 100+k);
        assert(native_legacy_dflip_pipe[0] == 9);  // 9 staged into dfReady
        assert(native_legacy_dflip_pipe[1] == 9);  // 9 promoted in same latch tick
        assert(native_legacy_dflip_pipe[6] == 9);  // 9 RB0 fence IRQs
        assert(native_legacy_swap_count == 10);
        // Check ELDEN-SWAP honest telemetry on frame 1 (row index 1):
        // gpu - arrival == 1500 us (real GPU wait), flip - gpu == 4833 us (queue/ready wait), latch - flip == 8333 us (1 VSync!)
        const uint64_t arr1 = gSwapRingBuf[1][0], gpu1 = gSwapRingBuf[1][1], flp1 = gSwapRingBuf[1][2], lat1 = gSwapRingBuf[1][3];
        assert(gpu1 - arr1 == 1500ull);
        assert(flp1 - gpu1 == 4833ull);
        assert(lat1 - flp1 == 8333ull);
        std::puts("  [2/8] PASS: 10-frame 120 Hz triple-buffer burst — zero +8.33 ms queue-lock, honest gpu vs queue telemetry");
    }

    // =========================================================================
    // TEST 3: GPU-late frame (finishes AFTER VSync 1 while dfPending already latched)
    // =========================================================================
    {
        resetGlobals();
        NativeLegacyDisplay d{};
        initDisplay(d);
        FakeSurface s1, s2; s1.mem.pa=0x300000000ull; s2.mem.pa=0x302000000ull;
        OriginalLegacySwapRequest r1{&s1, 1}, r2{&s2, 2};

        d.enqueueSwap(&r1);
        gNowNs += 2000000ull;
        gGpuSubmitted=20; gGpuRetired=19;
        d.enqueueSwap(&r2);
        assert(d.fenceFor == &r2 && d.fenceWaiting == 1u);

        // VSync 1 arrives BEFORE GPU finishes r2!
        d.simulateVsyncEdge(6333061ull);
        assert(d.retiredIds.size()==1 && d.retiredIds[0]==1);
        assert(!d.dfPending.valid && !d.dfReady.valid);
        assert(d.fenceFor == &r2 && d.fenceWaiting == 1u); // Still cleanly armed!

        // 1.7 ms AFTER VSync 1, GPU finishes r2 -> IRQ wakes -> flips immediately into dfPending!
        gNowNs += 1700000ull;
        gGpuRetired=20;
        NativeLegacyDisplay::onGpuFenceRetired(20);
        d.deliverFenceIrqIfWoken();
        assert(d.dfPending.valid && d.dfPending.request==&r2);
        assert(d.dfPending.gpuFenceWaitUs >= 8030u); // 6333 + 1700 us real GPU wait!
        assert(d.dfPending.queueWaitUs == 0u);       // Zero queue wait (flipped immediately when GPU finished)!

        d.simulateVsyncEdge(6633061ull);
        assert(d.retiredIds.size()==2 && d.retiredIds[1]==2);
        std::puts("  [3/8] PASS: GPU-late frame preserves fence IRQ across VSync and flips immediately upon completion");
    }

    // =========================================================================
    // TEST 4: RB1 GPU fence IRQ wakeup (fenceWaiting == 2u) pipelined behind dfPending
    // =========================================================================
    {
        resetGlobals();
        NativeLegacyDisplay d{};
        initDisplay(d);
        FakeSurface s1, s2; s1.mem.pa=0x400000000ull; s2.mem.pa=0x402000000ull;
        OriginalLegacySwapRequest r1{&s1, 1}, r2{&s2, 2};

        d.enqueueSwap(&r1);
        gNowNs += 2000000ull;
        gRb1Enabled=true; gRb1Pa=s2.mem.pa; gRb1Fence=0x80000077u; gRb1Done=false;
        d.enqueueSwap(&r2);
        assert(d.fenceFor == &r2);
        assert(d.fenceWaiting == 2u);
        assert(d.fenceTimerObj.delay == NativeLegacyDisplay::kFenceSafetyPollUs); // 2000 us safety timer, NOT 100 us poll!

        // RB1 IRQ fires 1.2 ms later (note ISR passes RB0 retired unchanged!)
        gNowNs += 1200000ull;
        gRb1Done=true;
        NativeLegacyDisplay::onGpuFenceRetired(gGpuRetired);
        assert(native_legacy_dflip_pipe[7] == 1); // rb1_irq counted!
        assert(d.fenceIrqObj.wakes == 1);
        d.deliverFenceIrqIfWoken();
        assert(d.dfReady.valid && d.dfReady.request==&r2);
        assert(d.dfReady.gpuFenceWaitUs == 1200u);

        d.simulateVsyncEdge(5133061ull);
        assert(d.retiredIds.size()==1 && d.retiredIds[0]==1);
        assert(d.dfPending.valid && d.dfPending.request==&r2);
        d.simulateVsyncEdge(8333061ull);
        assert(d.retiredIds.size()==2 && d.retiredIds[1]==2);
        std::puts("  [4/8] PASS: RB1 fence IRQ wakeup (fenceWaiting=2) pipelines into dfReady without 100 us polling");
    }

    // =========================================================================
    // TEST 5: 3+ queued swaps in rapid burst — strict FIFO order, zero dfReady overwrite
    // =========================================================================
    {
        resetGlobals();
        NativeLegacyDisplay d{};
        initDisplay(d);
        FakeSurface s[4];
        OriginalLegacySwapRequest r[4];
        for(unsigned i=0;i<4;++i) { s[i].mem.pa=0x500000000ull+uint64_t(i)*0x2000000ull; r[i]={&s[i], i+1}; }

        d.enqueueSwap(&r[0]); // -> dfPending
        gNowNs += 500000ull;
        d.enqueueSwap(&r[1]); // -> dfReady
        gNowNs += 500000ull;
        d.enqueueSwap(&r[2]); // -> stays in validated[] (dfReady is busy!)
        gNowNs += 500000ull;
        d.enqueueSwap(&r[3]); // -> stays in validated[]

        assert(d.dfPending.valid && d.dfPending.request==&r[0]);
        assert(d.dfReady.valid   && d.dfReady.request==&r[1]);
        assert(d.dflipNextRequest() == nullptr); // Must NOT overwrite dfReady!

        // VSync 1: r0 retires, r1 promotes to dfPending, r2 immediately kicks into dfReady!
        d.simulateVsyncEdge(6833061ull);
        assert(d.retiredIds.size()==1 && d.retiredIds[0]==1);
        assert(d.dfPending.valid && d.dfPending.request==&r[1]);
        assert(d.dfReady.valid   && d.dfReady.request==&r[2]);

        // VSync 2: r1 retires, r2 promotes to dfPending, r3 kicks into dfReady!
        d.simulateVsyncEdge(8333061ull);
        assert(d.retiredIds.size()==2 && d.retiredIds[1]==2);
        assert(d.dfPending.valid && d.dfPending.request==&r[2]);
        assert(d.dfReady.valid   && d.dfReady.request==&r[3]);

        // VSync 3 & 4: drain cleanly
        d.simulateVsyncEdge(8333061ull);
        d.simulateVsyncEdge(8333061ull);
        assert(d.retiredIds.size()==4);
        assert(d.retiredIds[0]==1 && d.retiredIds[1]==2 && d.retiredIds[2]==3 && d.retiredIds[3]==4);
        std::puts("  [5/8] PASS: 4-deep rapid swap burst preserves strict FIFO order with zero dfReady overwrite");
    }

    // =========================================================================
    // TEST 6: Copy-fallback early-retire monotonicity guard (!dfPending.valid)
    // =========================================================================
    {
        resetGlobals();
        NativeLegacyDisplay d{};
        initDisplay(d);
        FakeSurface s1, s2;
        s1.mem.pa=0x600000000ull;
        s2.mem.pa=0x602000000ull;
        s2.fmt=0x32345678u; // Non-BGRA format forces GPU copy fallback!
        OriginalLegacySwapRequest r1{&s1, 1}, r2{&s2, 2};

        d.enqueueSwap(&r1); // direct -> dfPending
        assert(d.dfPending.valid && d.dfPending.request==&r1);

        // r2 arrives (needs copy) while r1 is unlatched in dfPending
        gNowNs += 1000000ull;
        d.enqueueSwap(&r2);
        assert(d.dfCopy.valid && d.dfCopy.request==&r2);
        // CRITICAL: r2 MUST NOT early-retire before r1 latches!
        assert(!d.dfCopy.retired && d.retiredIds.empty());

        // Copy completes BEFORE VSync 1 -> stages into dfReady, STILL must NOT retire before r1!
        gNowNs += 1000000ull;
        d.dflipCopyDone(gLastCopyTicket, gLastCopySlot, 0, false);
        assert(!d.dfCopy.valid);
        assert(d.dfReady.valid && d.dfReady.request==&r2 && !d.dfReady.retired);
        assert(d.retiredIds.empty());

        // VSync 1: r1 latches & retires (#1), r2 promotes to dfPending
        d.simulateVsyncEdge(6333061ull);
        assert(d.retiredIds.size()==1 && d.retiredIds[0]==1);
        assert(d.dfPending.valid && d.dfPending.request==&r2);

        // VSync 2: r2 latches & retires (#2) with strictly monotonic FrameInfo!
        d.simulateVsyncEdge(8333061ull);
        assert(d.retiredIds.size()==2 && d.retiredIds[1]==2);
        assert(d.retiredFrameInfoTimes.size()==2 && d.retiredFrameInfoTimes[1] > d.retiredFrameInfoTimes[0]);
        std::puts("  [6/8] PASS: Copy-fallback pipelined behind dfPending enforces strict FIFO & monotonic FrameInfo");
    }

    // =========================================================================
    // TEST 7: Screen-off sleep/wake + timeout cancellation teardown
    // =========================================================================
    {
        resetGlobals();
        NativeLegacyDisplay d{};
        initDisplay(d);
        FakeSurface s1, s2, s3;
        s1.mem.pa=0x700000000ull; s2.mem.pa=0x702000000ull; s3.mem.pa=0x704000000ull;
        OriginalLegacySwapRequest r1{&s1, 1}, r2{&s2, 2}, r3{&s3, 3};

        d.enqueueSwap(&r1); // dfPending
        d.enqueueSwap(&r2); // dfReady
        // VSync latches r1 right before sleep
        d.mdp[NativeLegacyDisplay::kCtlFlush/4] = 0;
        d.simulateSleep();
        // r1 drained during sleep, r2 MUST stay held in dfReady (never flip while displaySleeping!)
        assert(d.retiredIds.size()==1 && d.retiredIds[0]==1);
        assert(!d.dfPending.valid && d.dfReady.valid && d.dfReady.request==&r2);
        assert(d.fenceWaiting == 0u);

        // Enqueue r3 while asleep -> must not kick while sleeping
        d.enqueueSwap(&r3);
        assert(!d.dfPending.valid && d.dfReady.request==&r2);

        // Wake display -> r2 flips immediately, r3 stages into dfReady!
        d.simulateWake();
        assert(d.dfPending.valid && d.dfPending.request==&r2);
        assert(d.dfReady.valid && d.dfReady.request==&r3);

        // Now test 5-second timeout cancellation: clears dfReady, fenceFor, validated[],
        // marks dfPending.retired=true, and NEVER touches shownSlot (front-buffer safety!)
        const int shownBeforeCancel = d.shownSlot;
        assert(d.cancelSwapsAfterTimeout());
        assert(!d.dfReady.valid);
        assert(d.dfPending.valid && d.dfPending.request==nullptr && d.dfPending.retired);
        assert(d.shownSlot == shownBeforeCancel);
        assert(!d.transferred && !d.fenceFor && d.fenceWaiting==0u);
        for(unsigned i=0;i<8;++i) assert(d.validated[i]==nullptr);
        // Hardware flush finishes later without double-retiring cancelled r2
        d.swapQueue.clear();
        d.simulateVsyncEdge(8333061ull);
        assert(d.retiredIds.size()==1); // No double-retire!
        std::puts("  [7/8] PASS: Screen-off sleep/wake hold-and-resume + cancelSwapsAfterTimeout front-buffer safety");
    }

    // =========================================================================
    // TEST 8: Exact 120 Hz Refresh Attributes + Idle-to-Active noteTouchWake()
    // =========================================================================
    {
        resetGlobals();
        NativeLegacyDisplay d{};
        initDisplay(d);

        // Exact hardware 120 Hz panel period (8,333,061 ns) -> 32.32 fixed-point 35790224, 159995 ticks @ 19.2 MHz
        uint64_t words[4]={};
        gRefreshHz=120; gVsyncFixed=0; gCustomPeriodNs=0;
        assert(d.getRefreshAttributes(words, false));
        assert(words[0] == 35790224ull);
        assert(words[1] == 159995ull);
        assert(words[2] == 178956970ull); // Max interval preserved when not fixed
        assert(d.getRefreshAttributes(words, true));
        assert(words[2] == 35790224ull && words[3] == 159995ull);

        // Boot-arg vsync-period-ns override works
        gCustomPeriodNs=8333333u;
        assert(d.getRefreshAttributes(words, true));
        assert(words[0] == 35791393ull && words[1] == 160000ull);
        gCustomPeriodNs=0;

        // noteTouchWake(): active (<100 ms since flip) does NOT count as idle hit
        d.dpuAvrLastFlipUs = d.nowUs();
        d.dpuAvrActiveFlag = 1u;
        d.hwVsyncSeq = 2; d.hwVsyncAbs = 12345678ull; d.hwVsyncCont = 87654321ull;
        gNowNs += 50000000ull; // +50 ms (active!)
        d.noteTouchWake();
        assert(native_legacy_dflip_pipe[8] == 1 && native_legacy_dflip_pipe[9] == 0);
        assert(d.vsyncIrqObj.wakes == 0);

        // Deduplicated within 10 ms even if idle
        gNowNs += 5000000ull; // +5 ms (<10 ms dedup)
        d.dpuAvrLastFlipUs = d.nowUs() - 200000ull;
        d.noteTouchWake();
        assert(native_legacy_dflip_pipe[8] == 1 && d.vsyncIrqObj.wakes == 0);

        // After >100 ms idle and >10 ms since previous wake: records hwVsync & wakes vsyncIrqEvent for AVR exit!
        gNowNs += 20000000ull; // +20 ms
        d.noteTouchWake();
        assert(native_legacy_dflip_pipe[8] == 2 && native_legacy_dflip_pipe[9] == 1);
        assert(d.touchWakeVsyncAbs == 12345678ull && d.touchWakeVsyncCont == 87654321ull);
        assert(d.touchWakePending == 1u);
        assert(d.vsyncIrqObj.wakes == 1u);

        // When AVR inactive AND no VSync clients, records snapshot but does NOT wake vsyncIrqEvent spuriously
        d.dpuAvrActiveFlag = 0u; d.vsyncClientsWanted = false;
        gNowNs += 20000000ull;
        d.noteTouchWake();
        assert(native_legacy_dflip_pipe[9] == 2 && d.vsyncIrqObj.wakes == 1u);

        // When legacy type-5 VSync clients exist, DOES wake vsyncIrqEvent!
        d.vsyncClientsWanted = true;
        gNowNs += 20000000ull;
        d.noteTouchWake();
        assert(native_legacy_dflip_pipe[9] == 3 && d.vsyncIrqObj.wakes == 2u);

        // When displaySleeping, ignores touch wake completely
        d.displaySleeping = true;
        gNowNs += 20000000ull;
        d.noteTouchWake();
        assert(native_legacy_dflip_pipe[9] == 3 && d.vsyncIrqObj.wakes == 2u);
        std::puts("  [8/8] PASS: Exact 120 Hz refresh period (35790224 / 159995 ticks) & idle-to-active noteTouchWake()");
    }

    std::puts("PASS: All 8 DirectFlip 3-stage pipeline, RB1 IRQ, refresh period & touch-wake ASan+UBSan tests passed!");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='dflip-pipeline-test-') as directory:
    root = Path(directory)
    (root / 'methods.inc').write_text('\n'.join(snippets))
    (root / 'test.cpp').write_text(harness)
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-parameter', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(root / 'test.cpp'), '-o', str(root / 'test')], check=True)
    subprocess.run([str(root / 'test')], check=True)

// SPDX-License-Identifier: MIT
// Userspace GPU handoff. V1 writes the firmware scanout. V2 writes only the offered destination slot.
#pragma once
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <unistd.h>
#include <memory>
#include "GpuScanoutPresenter.h"

extern "C" void NBWaitInFlight(uint64_t beforeUs) __attribute__((weak_import));
extern "C" void NBTraceSwap(uint64_t offered,uint64_t copied,uint64_t completed,uint32_t sequence,uint32_t result) __attribute__((weak_import));

namespace gpuscanout {

struct Transport {
    void *context;
    int (*call)(void *context, uint32_t method, const void *in, size_t inSize, void *out, size_t outSize);
    int (*mapScanout)(void *context, uint32_t type, uint64_t *address, uint64_t *length);
    // Captures the connection so the buffer deallocator may unmap from its release thread.
    void (^unmapScanout)(uint32_t type, uint64_t address);
    void (*mark)(void *context, uint32_t value);
};

struct Stats {
    uint64_t frames, failures, timeouts;
    int lastResult, step, error;
    uint64_t verified, mismatchRows;
    uint32_t lastMs;
    uint64_t totalMs;
    uint64_t flipGeneration;
    uint32_t flipSlots;
};

class Client {
public:
    bool open(id<MTLDevice> device, const Transport &transport, Stats *stats, bool preferFlip) {
        transport_ = transport;
        stats_ = stats;
        NGPMode mode = {};
        note(0x6710);
        int status = call(NGP_METHOD_MODE, nullptr, 0, &mode, sizeof mode);
        note(0x6711);
        if (status || mode.version != NGP_VERSION || !validMode(mode)) return fail(2, status);
        presenter_ = std::make_unique<gpupresent::Presenter>(device);
        note(0x6712);
        status = attach(0, kLegacyMemory, mode, false);
        note(0x6715);
        if (status) return fail(3, status);
        stats_->step = 4;
        mach_timebase_info(&timebase_);
        flipProbeUntil_ = preferFlip ? nowNs() + 30 * kSecond : 0;
        gpupresent::gHalfRows.store(false, std::memory_order_relaxed);
        return true;
    }

    bool retryLegacy() const { return retryLegacy_; }

    // There is no outstanding V1 offer at negotiation. Each wait is paired with its completion here.
    bool serveOne(uint64_t timeoutMs) {
        if (!probeFlip()) return false;
        const bool flip = stats_->flipGeneration != 0;
        NGPFlipSwap offer = {};
        NGPSwap &swap = offer.frame;
        if (!stats_->timeouts && !stats_->frames) note(0x6720);
        int status;
        if (flip) {
            const NGPFlipWait wait = {timeoutMs, stats_->flipGeneration};
            if (flipWait_ == FlipWait::Legacy) {
                status = call(NGP_METHOD_WAIT_FLIP, &wait, sizeof wait, &offer, sizeof offer);
            } else {
                status = call(NGP_METHOD_WAIT_ORDERED_FLIP, &wait, sizeof wait, &offer, sizeof offer);
                if (flipWait_ == FlipWait::Probe && ((uint32_t)status == kUnsupported ||
                                                     (uint32_t)status == kNotPermitted)) {
                    flipWait_ = FlipWait::Legacy;
                    offer = {};
                    status = call(NGP_METHOD_WAIT_FLIP, &wait, sizeof wait, &offer, sizeof offer);
                } else {
                    flipWait_ = FlipWait::Ordered;
                }
            }
        } else {
            const NGPWait wait = {timeoutMs};
            status = call(NGP_METHOD_WAIT_SWAP, &wait, sizeof wait, &swap, sizeof swap);
        }
        if (status) {
            if ((uint32_t)status == kTimeout) {++stats_->timeouts; return true;}
            return stop(status);
        }
        NGPFlipGpuTimingComplete timing = {};
        NGPFlipTimedComplete *const sample = flip && completionBytes_ >= sizeof(NGPFlipTimedComplete) ?
            &timing.timed : nullptr;
        NGPFlipGpuTimingComplete *const gpu = flip && completionBytes_ == sizeof timing ? &timing : nullptr;
        if (sample) sample->received_us = gpupresent::uptimeUs();

        const bool validOffer = !flip || (offer.generation == stats_->flipGeneration && offer.slot < stats_->flipSlots &&
                                          !offer.reserved && swap.sequence);
        const unsigned target = validOffer && flip ? offer.slot + 1 : 0;
        note(0x6730);
        const uint64_t offeredUs = nowNs() / 1000;
        if (validOffer && NBWaitInFlight) NBWaitInFlight(offeredUs);
        const uint64_t began = mach_absolute_time();
        const size_t length = rounded(swap.bytes);
        gpupresent::Result result = gpupresent::kBadFrame;
        if (validOffer && length && swap.address <= UINTPTR_MAX - length) {
            void (^queued)(void) = nil;
            if (flip && flipWait_ == FlipWait::Ordered) {
                const NGPFlipQueued acknowledgment = {swap.sequence, offer.generation, offer.slot, 0};
                queued = ^{
                    // Even a refused acknowledgment leaves the fence completion pending.
                    call(NGP_METHOD_QUEUED_FLIP, &acknowledgment, sizeof acknowledgment, nullptr, 0);
                };
            }
            result = presenter_->present({(const void *)(uintptr_t)swap.address, length, (size_t)swap.stride,
                                          swap.width, swap.height, swap.reserved, swap.format}, target, sample, gpu, queued);
        }
        stats_->lastMs = (uint32_t)(((mach_absolute_time() - began) * timebase_.numer / timebase_.denom) / 1000000);
        stats_->totalMs += stats_->lastMs;
        stats_->lastResult = (int)result;
        // Slot zero can be the same physical buffer as the V1 scanout. Keep V1 if its GPU writes might still be live.
        if (!flip && result == gpupresent::kGpuFailed) flipProbeUntil_ = 0;
        if (result == gpupresent::kOk && swap.format == NGP_BGRX8888 && swap.width == kWidth && swap.height == kHeight && stats_->verified < 4) verify(swap, target);
        note(0x6731);
        const uint64_t copiedUs = nowNs() / 1000;
        // Echo the complete offer identity even for a failed render. The kernel owns quarantine and retirement.
        const NGPComplete done = {swap.sequence, result == gpupresent::kOk ? 0u : kError, 0};
        if (flip) {
            timing.timed.complete = {done, offer.generation, offer.slot, 0};
            status = call(NGP_METHOD_COMPLETE_FLIP, &timing, completionBytes_, nullptr, 0);
            while ((uint32_t)status == kBadArgument && completionBytes_ != sizeof(NGPFlipComplete)) {
                completionBytes_ = completionBytes_ == sizeof timing ?
                    sizeof(NGPFlipTimedComplete) : sizeof(NGPFlipComplete);
                status = call(NGP_METHOD_COMPLETE_FLIP, &timing, completionBytes_, nullptr, 0);
            }
        } else {
            status = call(NGP_METHOD_COMPLETE_SWAP, &done, sizeof done, nullptr, 0);
        }
        if (NBTraceSwap) NBTraceSwap(offeredUs, copiedUs, nowNs() / 1000, (uint32_t)swap.sequence, (uint32_t)result);
        if (status) return stop(status);
        if (result == gpupresent::kOk) ++stats_->frames; else ++stats_->failures;
        return true;
    }

private:
    enum class FlipWait { Probe, Legacy, Ordered };
    static constexpr uint32_t kLegacyMemory = 0x5343;
    static constexpr uint32_t kError = 0xe00002bcu, kBadArgument = 0xe00002c2u, kNoResources = 0xe00002beu;
    static constexpr uint32_t kUnsupported = 0xe00002c7u, kNotPermitted = 0xe00002e2u;
    static constexpr uint32_t kBusy = 0xe00002d5u, kTimeout = 0xe00002d6u, kNotReady = 0xe00002d8u;
    static constexpr uint64_t kSecond = 1000000000;
    static constexpr uint64_t kFlipAlignment = 16384, kFlipBytes = 0x1618000;
    static constexpr uint64_t kWidth = 1904, kHeight = 3040, kStride = 7616, kVisible = 23152640;
    static_assert(kStride == kWidth * 4 && kVisible == kStride * kHeight &&
                  kFlipBytes == ((kVisible + kFlipAlignment - 1) & ~(kFlipAlignment - 1)));

    static uint64_t nowNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
    static size_t rounded(uint64_t bytes) {
        const size_t page = (size_t)getpagesize();
        if (!bytes || bytes > SIZE_MAX - (page - 1)) return 0;
        return (size_t)((bytes + page - 1) & ~(page - 1));
    }
    static bool validMode(const NGPMode &mode) {
        return (mode.format == NGP_BGRX8888 || mode.format == NGP_XRGB2101010_P3) && mode.width && mode.width <= UINT32_MAX &&
               mode.height && mode.height <= UINT32_MAX && mode.stride >= mode.width * 4 &&
               mode.stride <= mode.bytes / mode.height && rounded(mode.bytes);
    }
    int attach(unsigned target, uint32_t type, const NGPMode &mode, bool flip) {
        uint64_t address = 0, length = 0;
        int status = transport_.mapScanout(transport_.context, type, &address, &length);
        if (status || !address) return status ? status : (int)kBadArgument;
        const size_t mapped = flip ? kFlipBytes : rounded(mode.bytes);
        bool valid = mapped && address <= UINTPTR_MAX - mapped && length >= mapped;
        if (flip) {
            valid = valid && !(address & (kFlipAlignment - 1)) && length == mapped;
            for (unsigned i = 0; valid && i < target; ++i) {
                const gpupresent::Scanout &previous = presenter_->scanout(i);
                const uint64_t old = (uint64_t)(uintptr_t)previous.base;
                valid = address + mapped <= old || old + previous.bytes <= address;
            }
        }
        void (^unmap)(uint32_t, uint64_t) = transport_.unmapScanout;
        if (!valid) {
            unmap(type, address);
            return (int)kBadArgument;
        }
        const gpupresent::Scanout scanout = {(void *)(uintptr_t)address, mapped, (size_t)mode.stride,
                                           (uint32_t)mode.width, (uint32_t)mode.height};
        if (!presenter_->attach(target, scanout, ^(void *, NSUInteger) { unmap(type, address); })) {
            unmap(type, address);
            return (int)kNoResources;
        }
        // A runtime copy would not establish a GPU write to the exact destination pages.
        return !flip || presenter_->imported(target) ? 0 : (int)kNoResources;
    }
    bool probeFlip() {
        if (!flipProbeUntil_) return true;
        const uint64_t now = nowNs();
        if (now >= flipProbeUntil_) { flipProbeUntil_ = 0; return true; }
        if (now < nextFlipProbe_) return true;
        NGPFlipMode reply = {};
        const int status = call(NGP_METHOD_FLIP_MODE, nullptr, 0, &reply, sizeof reply);
        if ((uint32_t)status == kNotReady || (uint32_t)status == kBusy) {
            nextFlipProbe_ = now + kSecond / 4;
            return true;
        }
        flipProbeUntil_ = 0;
        if (status) return true;
        const NGPMode &mode = reply.mode;
        int failed = 0;
        if (mode.version != NGP_FLIP_VERSION || !validMode(mode) || mode.width > kWidth || mode.height > kHeight ||
            mode.stride < mode.width * 4 || mode.stride > kStride || mode.bytes > kVisible ||
            !reply.generation || reply.reserved ||
            (reply.slots != 2 && reply.slots != NGP_FLIP_MAX_SLOTS)) {
            failed = (int)kBadArgument;
        } else {
            for (unsigned slot = 0; slot < reply.slots && !failed; ++slot)
                failed = attach(slot + 1, NGP_FLIP_MEMORY_BASE + slot, mode, true);
        }
        if (failed) {
            // A successful MODE reserved the connection. A new connection is needed for V1.
            retryLegacy_ = true;
            return stop(failed);
        }
        stats_->flipGeneration = reply.generation;
        stats_->flipSlots = reply.slots;
        presenter_->releaseLegacyTarget();
        note(0x6722);
        return true;
    }
    void verify(const NGPSwap &swap, unsigned target) {
        const gpupresent::Scanout &scanout = presenter_->scanout(target);
        if (swap.stride & 3) return;
        const uint32_t rows = swap.height < 400 ? swap.height : 400;
        const volatile uint32_t *shown = (const volatile uint32_t *)scanout.base;
        const volatile uint32_t *surface = (const volatile uint32_t *)(uintptr_t)swap.address;
        for (uint32_t y = 0; y < rows; ++y) {
            const volatile uint32_t *a = shown + (size_t)y * (scanout.stride / 4), *b = surface + (size_t)y * (swap.stride / 4);
            for (uint32_t x = 0; x < swap.width; ++x)
                if (a[x] != b[x]) {++stats_->mismatchRows; break;}
        }
        ++stats_->verified;
    }
    int call(uint32_t method, const void *in, size_t inSize, void *out, size_t outSize) const {
        return transport_.call(transport_.context, method, in, inSize, out, outSize);
    }
    void note(uint32_t value) {if (transport_.mark) transport_.mark(transport_.context, value);}
    bool fail(int step, int error) {stats_->step = step; stats_->error = error; return false;}
    bool stop(int error) {++stats_->failures; stats_->error = error; return false;}

    Transport transport_ = {};
    std::unique_ptr<gpupresent::Presenter> presenter_;
    Stats *stats_ = nullptr;
    mach_timebase_info_data_t timebase_ = {};
    uint64_t flipProbeUntil_ = 0, nextFlipProbe_ = 0;
    FlipWait flipWait_ = FlipWait::Probe;
    bool retryLegacy_ = false;
    size_t completionBytes_ = sizeof(NGPFlipGpuTimingComplete);
};

}  // namespace gpuscanout

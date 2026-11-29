// SPDX-License-Identifier: BSD-2-Clause-Patent
// Private members of NativeLegacyDisplay. Runs on the display work loop.
    // IOService allocation zeroes this state before the stock constructor.
    EldenScanoutQueue *flipQueue;
    IOTimerEventSource *flipTimer;
    const OriginalLegacySwapRequest *flipGpuRequest;
    uint64_t flipLastProgress;
    uint64_t flipLastPhase;
    uint64_t flipTimerAt;
    uint64_t flipTimerSample;
    uint64_t flipOfferedAt;
    uint64_t flipSubmitted;
    unsigned flipSlots;
    unsigned flipWakeSamples;
    unsigned flipDeferredSamples;
    uint32_t flipTimerFrame;
    uint32_t flipSampleFrame;
    uint32_t flipCommitFrame;
    unsigned flipPolicy;
    bool flipHaveCommit;
    bool flipTimerForBlank;
    bool flipFailed;
    bool flipSubmitOrdered;

    void traceBondedScanout(uint32_t event, EldenScanoutQueue::Ticket ticket, uint32_t frame,
                           uint32_t detail0, uint32_t detail1, uint32_t code = 0)
    {
        EldenScanoutRecord record{nowUs(), ticket.id, event, ticket.slot, frame, detail0, detail1, code, 0, 0};
        if (event == 1 && flipGpuRequest) {
            record.fenceKnown = elden_a830_metal_fence_range(&record.gpuSubmitted, &record.gpuRetired);
        } else if (event == 7 || event == 9) {
            uint64_t deadlineNs;
            absolutetime_to_nanoseconds(flipTimerSample, &deadlineNs);
            const uint64_t deadlineUs = deadlineNs / 1000;
            record.gpuSubmitted = record.timestamp > deadlineUs ? uint32_t(record.timestamp - deadlineUs) : 0;
            if (event == 9)
                record.gpuRetired = flipSampleFrame;
        }
        elden_scanout_trace(&record);
    }

    bool usesBondedScanout() const
    {
        // Direct scanout (dpu-scanout=2) fetches the compositor's surface itself.
        return !directOn && (flipQueue || flipFailed || native_legacy_gpu_flip_ready());
    }

    void failBondedScanout(const char *reason)
    {
        if (flipFailed)
            return;
        flipFailed = true;
        flipTimerAt = 0;
        if (flipTimer)
            flipTimer->cancelTimeout();
        IOLog("ELDEN-SCANOUT: stopped reason=%s submitted=%llu\n", reason, flipSubmitted);
    }

    bool startBondedScanout()
    {
        if (flipFailed)
            return false;
        if (flipQueue)
            return true;
        auto *loop = getWorkLoop();
        flipQueue = new EldenScanoutQueue;
        flipTimer = loop ? IOTimerEventSource::timerEventSource(kIOTimerEventSourceOptionsPriorityHigh, this,
                                                                &NativeLegacyDisplay::flipFired) : nullptr;
        if (!flipQueue || !flipTimer || loop->addEventSource(flipTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(flipTimer);
            failBondedScanout("work-loop-init");
            return false;
        }
        flipSlots = elden_scanout_start(this);
        flipPolicy = elden_scanout_policy();
        if (!flipQueue->start(flipSlots)) {
            failBondedScanout("hardware-init");
            return false;
        }
        IOLog("ELDEN-SCANOUT: active slots=%u policy=%#x\n", flipSlots, flipPolicy);
        return true;
    }

    void stopBondedScanout()
    {
        if (!flipQueue)
            return;
        failBondedScanout("display-stop");
        if (flipTimer) {
            if (auto *loop = getWorkLoop())
                loop->removeEventSource(flipTimer);
            OSSafeReleaseNULL(flipTimer);
        }
        flipGpuRequest = nullptr;
        flipSubmitOrdered = false;
        delete flipQueue;
        flipQueue = nullptr;
    }

    static void flipFired(OSObject *owner, IOTimerEventSource *)
    {
        static_cast<NativeLegacyDisplay *>(owner)->serviceBondedScanout();
    }

    void scheduleBondedScanoutAt(uint64_t deadline, bool forBlank = false, uint32_t frame = 0)
    {
        if (flipTimerAt && flipTimerAt <= deadline)
            return;
        flipTimerAt = deadline;
        flipTimerForBlank = forBlank;
        flipTimerFrame = frame;
        if (flipTimer->wakeAtTime(kIOTimeOptionsWithLeeway, deadline, 0) != kIOReturnSuccess)
            failBondedScanout("timer-schedule");
    }

    void scheduleBondedScanoutSoon(uint32_t delay)
    {
        uint64_t deadline;
        clock_interval_to_deadline(delay, kMicrosecondScale, &deadline);
        scheduleBondedScanoutAt(deadline);
    }

    void armBondedScanout(bool replaced)
    {
        if (flipFailed || !flipQueue || !flipTimer)
            return;
        if (!flipLastProgress)
            flipLastPhase = flipLastProgress = nowUs();
        // A newer ready frame can use the already armed scanout opportunity.
        if (!replaced || !flipTimerAt)
            scheduleBondedScanoutSoon(1);
    }

    void serviceBondedScanout()
    {
        if (flipFailed || !flipQueue || !flipLastProgress)
            return;
        const bool wokeForBlank = flipTimerForBlank;
        const bool hadTimer = (flipTimerAt != 0);
        flipSampleFrame = flipTimerFrame;
        flipTimerSample = flipTimerAt;
        flipTimerAt = 0;
        const uint64_t now = nowUs();
        const bool stalled = now - flipLastProgress > 100000;
        EldenBondedPhase phase;
        if (!elden_scanout_phase(&phase)) {
            if (now - flipLastPhase > 100000) {
                failBondedScanout("paired-phase-timeout");
                return;
            }
            if (flipWakeSamples < 64) {
                ++flipWakeSamples;
                traceBondedScanout(7, flipQueue->ready(), 0, UINT32_MAX, UINT32_MAX);
            }
            scheduleBondedScanoutSoon(30);
            return;
        }
        flipLastPhase = now;
        if (flipWakeSamples < 64) {
            ++flipWakeSamples;
            traceBondedScanout(7, flipQueue->ready(), phase.frame, phase.line0, phase.line1);
        }
        if (wokeForBlank && flipQueue->ready() &&
            (phase.frame != flipSampleFrame || phase.line0 > kEldenScanoutStageLast || phase.line1 > kEldenScanoutStageLast))
            traceBondedScanout(9, flipQueue->ready(), phase.frame, phase.line0, phase.line1);
        bool freed = false;
        uint32_t nextRelease = 0;
        const bool retireDue = flipQueue->nextReleaseFrame(phase.frame, nextRelease) &&
            int32_t(phase.frame - nextRelease) >= 0;
        if (retireDue && elden_scanout_consumed(flipQueue->front())) {
            for (unsigned slot = 0; slot < flipSlots; ++slot) {
                const auto old = flipQueue->release(slot, phase.frame);
                if (old) {
                    freed = true;
                    traceBondedScanout(3, old, phase.frame, phase.line0, phase.line1);
                }
            }
        } else if (retireDue && stalled) {
            failBondedScanout("physical-retirement-timeout");
            return;
        }
        const auto next = flipQueue->ready();
        const bool anyLine = flipPolicy & 1;
        const unsigned releaseLag = (flipPolicy >> 8) & 0xf;
        const auto inAnyWindow = [](const EldenBondedPhase &p) {
            return p.line0 >= kEldenScanoutAnyFirst && p.line0 <= kEldenScanoutStageLast &&
                p.line1 >= kEldenScanoutAnyFirst && p.line1 <= kEldenScanoutStageLast;
        };
        // Wake ahead of blank, then confirm the two physical line counters.
        // Only the guarded hardware transaction masks interrupts.
        constexpr uint32_t approach = kEldenScanoutStageFirst - 520;
        if (anyLine) {
            // One flush per frame: a commit in this frame is still pending.
            if (next && inAnyWindow(phase) && !(flipHaveCommit && phase.frame == flipCommitFrame)) {
                if (!elden_scanout_preflight(flipQueue->front())) {
                    failBondedScanout("hardware-route-preflight");
                    return;
                }
                EldenBondedRejection rejected{};
                const auto result = elden_scanout_submit_any(flipQueue->front(), next.slot, &phase, &rejected);
                if (result == EldenBondedAttempt::Fault) {
                    failBondedScanout("hardware-route");
                    return;
                }
                if (result == EldenBondedAttempt::Submitted) {
                    flipQueue->submitted(phase.frame, releaseLag);
                    flipCommitFrame = phase.frame;
                    flipHaveCommit = true;
                    flipLastProgress = nowUs();
                    ++flipSubmitted;
                    traceBondedScanout(2, next, phase.frame, phase.line0, phase.line1);
                } else if (flipDeferredSamples < 128) {
                    ++flipDeferredSamples;
                    traceBondedScanout(8, next, phase.frame, rejected.line0, rejected.line1,
                                      uint32_t(rejected.reason));
                }
            }
        } else if (next && phase.line0 >= approach && phase.line0 <= kEldenScanoutStageLast) {
            if (!elden_scanout_preflight(flipQueue->front())) {
                failBondedScanout("hardware-route-preflight");
                return;
            }
            const uint32_t targetFrame = phase.frame;
            const uint64_t limit = nowUs() + 1350;
            while (nowUs() < limit && phase.frame == targetFrame &&
                   phase.line0 <= kEldenScanoutStageLast && phase.line1 <= kEldenScanoutStageLast) {
                if (phase.line0 >= kEldenScanoutStageFirst && phase.line1 >= kEldenScanoutStageFirst) {
                    EldenBondedRejection rejected{};
                    const auto result = elden_scanout_submit(flipQueue->front(), next.slot, &phase, &rejected);
                    if (result == EldenBondedAttempt::Fault) {
                        failBondedScanout("hardware-route");
                        return;
                    }
                    if (result == EldenBondedAttempt::Submitted) {
                        flipQueue->submitted(phase.frame, releaseLag);
                        flipLastProgress = nowUs();
                        ++flipSubmitted;
                        traceBondedScanout(2, next, phase.frame, phase.line0, phase.line1);
                        break;
                    }
                    if (flipDeferredSamples < 128) {
                        ++flipDeferredSamples;
                        traceBondedScanout(8, next, phase.frame, rejected.line0, rejected.line1,
                                          uint32_t(rejected.reason));
                    }
                    if (result == EldenBondedAttempt::Reverted)
                        break;
                }
                IODelay(1);
                if (!elden_scanout_phase(&phase)) {
                    phase.sampledAt = 0;
                    break;
                }
            }
        }
        if (freed) {
            flipLastProgress = nowUs();
            kickSwapQueue();
        }

        // A successful submit reports the stage coordinates, not a fresh clock
        // sample. Realign before deriving another absolute hardware deadline.
        if (!phase.sampledAt && !elden_scanout_phase(&phase)) {
            scheduleBondedScanoutSoon(30);
            return;
        }

        uint32_t waitLines = UINT32_MAX;
        bool forBlank = false;
        uint32_t blankFrame = 0;
        if (flipQueue->ready() && anyLine) {
            if (inAnyWindow(phase) && !(flipHaveCommit && phase.frame == flipCommitFrame)) {
                waitLines = 8;  // Deferred inside the window (e.g. link skew): retry shortly.
                blankFrame = phase.frame;
            } else {
                waitLines = phase.line0 < kEldenScanoutAnyFirst ? kEldenScanoutAnyFirst - phase.line0 :
                    kEldenScanoutLines - phase.line0 + kEldenScanoutAnyFirst;
                blankFrame = phase.frame + (phase.line0 >= kEldenScanoutAnyFirst);
            }
            forBlank = true;
        } else if (flipQueue->ready()) {
            waitLines = phase.line0 < approach ? approach - phase.line0 :
                kEldenScanoutLines - phase.line0 + approach;
            blankFrame = phase.frame + (phase.line0 >= approach);
            forBlank = true;
        }
        if (flipQueue->nextReleaseFrame(phase.frame, nextRelease)) {
            const int32_t until = int32_t(nextRelease - phase.frame);
            const uint32_t laps = until > 0 ? uint32_t(until) : 0;
            const uint32_t releaseLines = laps ? laps * kEldenScanoutLines - phase.line0 + 12 : 24;
            if (releaseLines < waitLines) {
                waitLines = releaseLines;
                forBlank = false;
            }
        }
        if (waitLines == UINT32_MAX) {
            flipLastProgress = 0;
            if (hadTimer && flipTimer) {
                flipTimer->cancelTimeout();
            }
            return;
        }
        // 8.333 ms / 3400 lines, rounded slightly early. Anchor to the counter
        // read so the phase check and swap processing don't postpone the wake.
        uint64_t interval;
        nanoseconds_to_absolutetime(uint64_t(waitLines) * 2450, &interval);
        if (!flipFailed)
            scheduleBondedScanoutAt(phase.sampledAt + interval, forBlank, blankFrame);
    }

    void retireBondedProducer(EldenScanoutQueue::Ticket ticket)
    {
        if (!flipSubmitOrdered || !flipQueue || !isValidated(flipGpuRequest))
            return;
        const auto drawing = flipQueue->drawing();
        if (drawing.id != ticket.id || drawing.slot != ticket.slot)
            return;
        // The scoped presenter has accepted native submission. The fenced
        // completion still owns the copy and determines when this slot is ready.
        flipSubmitOrdered = false;
        if (retireSwap(flipGpuRequest, true)) {
            traceBondedScanout(10, ticket, 0, 0, 0);
            native_legacy_early_retires = native_legacy_early_retires + 1;
        }
    }

    void finishBondedWrite(EldenScanoutQueue::Ticket ticket, const OriginalLegacySwapRequest *request,
                           int status, bool mayStillWrite)
    {
        if (!flipQueue)
            return;
        EldenScanoutQueue::Ticket discarded;
        if (!flipQueue->complete(ticket, status == 0, mayStillWrite, discarded))
            return;
        const uint64_t elapsedUs = nowUs() - flipOfferedAt;
        traceBondedScanout(status ? 6 : 1, ticket, 0, uint32_t(status), uint32_t(elapsedUs));
        if (status == 0 && elapsedUs > 7500 && &adreno830_dcvs_late_frame)
            adreno830_dcvs_late_frame(uint32_t(elapsedUs > 0xffffffffull ? 0xffffffffull : elapsedUs));
        flipGpuRequest = nullptr;
        flipSubmitOrdered = false;
        if (discarded)
            traceBondedScanout(4, discarded, 0, 0, 0);
        if (status) {
            native_legacy_gpu_fallback_observed(status);
            IOLog("ELDEN-SCANOUT: write failed ticket=%llu slot=%u status=%#x quarantined=%u\n",
                  ticket.id, ticket.slot, unsigned(status), unsigned(mayStillWrite));
        } else if (request) {
            native_legacy_transfer_observed(kIOReturnSuccess, request, 1904ull * 3040 * 4);
        }
        if (isValidated(request))
            (void)retireSwap(request, true);
        transferred = false;
        armBondedScanout(bool(discarded));
        kickSwapQueue();
    }

    void prepareBondedSwap(const OriginalLegacySwapRequest *request, IOMemoryDescriptor *memory,
                           uint64_t stride, uint32_t width, uint32_t height, uint32_t format)
    {
        if (!startBondedScanout())
            return;
        const auto ticket = flipQueue->reserve();
        if (!ticket)
            return;
        transferred = true;
        flipOfferedAt = nowUs();
        traceBondedScanout(0, ticket, 0, format, 0);
        bool ordered = false;
        if (memory && native_legacy_gpu_offer_flip(this, memory, stride, width, height, format,
                                                  ticket.id, ticket.slot, &ordered)) {
            flipGpuRequest = request;
            flipSubmitOrdered = ordered;
            native_legacy_swap_stage(1);
            // Clients using the original wait protocol release the producer
            // here. Ordered clients release it on QUEUED or fenced completion.
            if (!ordered && retireSwap(request, true))
                native_legacy_early_retires = native_legacy_early_retires + 1;
            return;
        }

        traceBondedScanout(5, ticket, 0, format, 0);
        auto *destination = elden_scanout_map_slot(ticket.slot);
        auto *source = memory && destination ? memory->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache) : nullptr;
        bool copied = false;
        if (destination) {
            auto *pixels = reinterpret_cast<volatile void *>(destination->getVirtualAddress());
            const uint64_t length = destination->getLength();
            unsigned p3_10 = 0;
            PE_parse_boot_argn("elden-scanout-10bit", &p3_10, sizeof(p3_10));
            const bool out10 = (p3_10 != 0);
            const bool isHalf = (format != NGP_BGRX8888 && format != NGP_BGRX8888_TO_P3_10);
            uint32_t dstW = 1904u, dstH = 3040u, dstStride = 7616u;
            (void)elden_scanout_qseed_geometry(&dstW, &dstH, &dstStride);
            if (!memory) {
                copied = native_legacy_fill_pixels(pixels, length, dstStride, dstW, dstH, out10 ? 0xc0000000U : 0xff000000U);
            } else if (source && source->getVirtualAddress() && source->getLength() == memory->getLength()) {
                const auto address = source->getVirtualAddress();
                flush_dcache64((addr64_t)address, (unsigned)source->getLength(), false);
                auto *input = reinterpret_cast<const void *>(address);
                if (width != dstW || height != dstH || out10) {
                    copied = copyScaledCpu(pixels, length, dstStride, dstW, dstH, input, source->getLength(),
                                           stride, width, height, isHalf, out10);
                } else {
                    copied = !isHalf ? native_legacy_copy_pixels(pixels, length, dstStride, input,
                                  source->getLength(), stride, width, height) : convertHalfRows(pixels, length, dstStride,
                                  input, source->getLength(), stride, width, height);
                }
            }
        }
        __asm__ volatile("dsb sy" ::: "memory");
        OSSafeReleaseNULL(source);
        OSSafeReleaseNULL(destination);
        finishBondedWrite(ticket, request, copied ? kIOReturnSuccess : kIOReturnNotReady, false);
    }

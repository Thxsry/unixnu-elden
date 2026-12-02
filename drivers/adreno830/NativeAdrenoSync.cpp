/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoSync.h"
#include <IOKit/IOReturn.h>

#define super OSObject
OSDefineMetaClassAndFinalStructors(NativeAdrenoSyncObj, OSObject)

NativeAdrenoSyncObj *NativeAdrenoSyncObj::withInitialValue(uint64_t initial)
{
    NativeAdrenoSyncObj *obj = new NativeAdrenoSyncObj;
    if (!obj) return nullptr;
    if (!obj->initWithValue(initial)) {
        obj->release();
        return nullptr;
    }
    return obj;
}

bool NativeAdrenoSyncObj::initWithValue(uint64_t initial)
{
    if (!super::init()) return false;
    lock_ = IOLockAlloc();
    if (!lock_) return false;
    host_value_ = initial;
    promised_ = initial;
    count_ = 0;
    return true;
}

void NativeAdrenoSyncObj::free()
{
    if (lock_) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
    super::free();
}

static inline bool syncFencePassed(uint32_t tagged_fence, uint64_t completed_pair)
{
    const uint32_t ring = (tagged_fence >> 31) & 1u;
    const uint32_t seq = tagged_fence & 0x7FFFFFFFu;
    const uint32_t comp = ring ? static_cast<uint32_t>(completed_pair >> 32) : static_cast<uint32_t>(completed_pair);
    return static_cast<int32_t>((comp - seq) << 1) >= 0;
}

static inline bool syncSeqNewer(uint32_t a_tagged, uint32_t b_tagged)
{
    return static_cast<int32_t>(((a_tagged & 0x7FFFFFFFu) - (b_tagged & 0x7FFFFFFFu)) << 1) > 0;
}

void NativeAdrenoSyncObj::foldLocked(uint64_t completed_pair)
{
    unsigned write = 0;
    for (unsigned i = 0; i < count_; ++i) {
        if (syncFencePassed(points_[i].fence, completed_pair)) {
            if (points_[i].value > host_value_) host_value_ = points_[i].value;
        } else {
            if (write != i) points_[write] = points_[i];
            ++write;
        }
    }
    count_ = write;
}

uint64_t NativeAdrenoSyncObj::currentValue(uint64_t completed_pair)
{
    IOLockLock(lock_);
    foldLocked(completed_pair);
    const uint64_t v = host_value_;
    IOLockUnlock(lock_);
    return v;
}

bool NativeAdrenoSyncObj::isAvailable(uint64_t target, uint64_t completed_pair, uint64_t *out_current)
{
    IOLockLock(lock_);
    foldLocked(completed_pair);
    const uint64_t cur = host_value_;
    const bool avail = (target <= cur) || (target <= promised_);
    IOLockUnlock(lock_);
    if (out_current) *out_current = cur;
    return avail;
}

bool NativeAdrenoSyncObj::isOrderedForRing(uint64_t target, uint32_t target_ring, uint64_t completed_pair,
                                           uint64_t *out_current,
                                           uint32_t *out_same_ring_fence,
                                           uint32_t *out_cross_ring_fence)
{
    if (out_same_ring_fence) *out_same_ring_fence = 0u;
    if (out_cross_ring_fence) *out_cross_ring_fence = 0u;
    IOLockLock(lock_);
    foldLocked(completed_pair);
    const uint64_t cur = host_value_;
    if (target <= cur) {
        IOLockUnlock(lock_);
        if (out_current) *out_current = cur;
        return true;
    }
    if (target > promised_) {
        IOLockUnlock(lock_);
        if (out_current) *out_current = cur;
        return false;
    }
    /* Find the smallest attached point value that satisfies >= target. */
    bool have_cover = false;
    uint64_t min_cover = 0;
    for (unsigned i = 0; i < count_; ++i) {
        if (points_[i].value >= target && (!have_cover || points_[i].value < min_cover)) {
            have_cover = true;
            min_cover = points_[i].value;
        }
    }
    if (!have_cover) {
        IOLockUnlock(lock_);
        if (out_current) *out_current = cur;
        return false;
    }
    const uint32_t want_ring = target_ring & 1u;
    uint32_t same_fence = 0u;
    uint32_t cross_fence = 0u;
    for (unsigned i = 0; i < count_; ++i) {
        if (points_[i].value > min_cover) continue;
        const uint32_t f = points_[i].fence;
        const uint32_t r = (f >> 31) & 1u;
        if (r != want_ring) {
            if (!cross_fence || syncSeqNewer(f, cross_fence)) cross_fence = f;
        } else {
            if (!same_fence || syncSeqNewer(f, same_fence)) same_fence = f;
        }
    }
    IOLockUnlock(lock_);
    if (out_current) *out_current = cur;
    if (cross_fence) {
        if (out_cross_ring_fence) *out_cross_ring_fence = cross_fence;
        return false;
    }
    if (out_same_ring_fence) *out_same_ring_fence = same_fence;
    return true;
}

IOReturn NativeAdrenoSyncObj::signalHost(uint64_t value, uint64_t completed_pair)
{
    IOLockLock(lock_);
    foldLocked(completed_pair);
    if (value <= promised_) {
        /* Not increasing (Metal allows an event to be set lower; another process may already have promised more). A timeline cannot
         * go down: keep the current value. Success, so no client treats a stale cross-process value as a lost device. */
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    host_value_ = value;
    promised_ = value;
    count_ = 0;
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoSyncObj::canAttach(uint64_t value, uint64_t completed_pair)
{
    IOLockLock(lock_);
    foldLocked(completed_pair);
    (void)value;   /* attachPoint accepts every value (stale ones are ignored, a full table coalesces) */
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoSyncObj::attachPoint(uint64_t value, uint32_t fence, uint64_t completed_pair)
{
    IOLockLock(lock_);
    foldLocked(completed_pair);
    if (value <= promised_) {
        /* Stale (another submitter already promised more): nothing to record, and nothing a waiter could miss. */
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    if (syncFencePassed(fence, completed_pair)) {
        host_value_ = value;
        promised_ = value;
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    if (count_ >= kMaxPoints) {
        /* Full: coalesce into the newest point on the SAME ring so a faster ring never retires a slower ring's point early. */
        const uint32_t ring = (fence >> 31) & 1u;
        int same = -1;
        for (int i = static_cast<int>(count_) - 1; i >= 0; --i) {
            if (((points_[i].fence >> 31) & 1u) == ring) { same = i; break; }
        }
        if (same >= 0) {
            Point &p = points_[same];
            if (value > p.value) p.value = value;
            if (syncSeqNewer(fence, p.fence)) p.fence = fence;
        } else {
            /* All kMaxPoints belong to the other ring: fold its newest two into one slot and append this ring's point. */
            Point &prev = points_[count_ - 2];
            Point &last = points_[count_ - 1];
            if (last.value > prev.value) prev.value = last.value;
            if (syncSeqNewer(last.fence, prev.fence)) prev.fence = last.fence;
            points_[count_ - 1] = {value, fence};
        }
        promised_ = value;
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    points_[count_++] = {value, fence};
    promised_ = value;
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

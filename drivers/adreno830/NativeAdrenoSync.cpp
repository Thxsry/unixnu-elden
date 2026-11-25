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

void NativeAdrenoSyncObj::foldLocked(uint32_t completed_fence)
{
    unsigned write = 0;
    for (unsigned i = 0; i < count_; ++i) {
        if (static_cast<int32_t>(completed_fence - points_[i].fence) >= 0) {
            if (points_[i].value > host_value_) host_value_ = points_[i].value;
        } else {
            if (write != i) points_[write] = points_[i];
            ++write;
        }
    }
    count_ = write;
}

uint64_t NativeAdrenoSyncObj::currentValue(uint32_t completed_fence)
{
    IOLockLock(lock_);
    foldLocked(completed_fence);
    const uint64_t v = host_value_;
    IOLockUnlock(lock_);
    return v;
}

bool NativeAdrenoSyncObj::isAvailable(uint64_t target, uint32_t completed_fence, uint64_t *out_current)
{
    IOLockLock(lock_);
    foldLocked(completed_fence);
    const uint64_t cur = host_value_;
    const bool avail = (target <= cur) || (target <= promised_);
    IOLockUnlock(lock_);
    if (out_current) *out_current = cur;
    return avail;
}

IOReturn NativeAdrenoSyncObj::signalHost(uint64_t value, uint32_t completed_fence)
{
    IOLockLock(lock_);
    foldLocked(completed_fence);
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

IOReturn NativeAdrenoSyncObj::canAttach(uint64_t value, uint32_t completed_fence)
{
    IOLockLock(lock_);
    foldLocked(completed_fence);
    (void)value;   /* attachPoint accepts every value (stale ones are ignored, a full table coalesces) */
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoSyncObj::attachPoint(uint64_t value, uint32_t fence, uint32_t completed_fence)
{
    IOLockLock(lock_);
    foldLocked(completed_fence);
    if (value <= promised_) {
        /* Stale (another submitter already promised more): nothing to record, and nothing a waiter could miss. */
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    if (static_cast<int32_t>(completed_fence - fence) >= 0) {
        host_value_ = value;
        promised_ = value;
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    if (count_ >= kMaxPoints) {
        /* Full: coalesce into the newest point (the larger value at the later fence). The earlier value then becomes visible only when
         * the later job retires: late, never early, and no submitted job ever loses its signal. */
        Point &last = points_[count_ - 1];
        last.value = value;
        if (static_cast<int32_t>(fence - last.fence) > 0) last.fence = fence;
        promised_ = value;
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    points_[count_++] = {value, fence};
    promised_ = value;
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_SYNC_H
#define NATIVE_ADRENO_SYNC_H
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSObject.h>
#include <stdint.h>

/* Kernel-backed timeline sync object (ABI methods 19..25):
 * - Cross-process shareable via IOUserClient::copyPortNameForObjectInTask / copyObjectForPortNameInTask
 *   (IKOT_IOKIT_IDENT Mach send right, movable across XPC / mach_msg).
 * - Monotonic u64 timeline backed by host signals and in-order A830 ring fence seqnos.
 * - Value is computed lazily against the ring's completed fence:
 *     value(completed) = max(host_value, max{ p.value | (int32_t)(completed - p.fence) >= 0 }).
 */
class NativeAdrenoSyncObj final : public OSObject {
    OSDeclareFinalStructors(NativeAdrenoSyncObj)
public:
    enum : unsigned { kMaxPoints = 32 };
    struct Point {
        uint64_t value;
        uint32_t fence;
    };

    static NativeAdrenoSyncObj *withInitialValue(uint64_t initial);
    bool initWithValue(uint64_t initial);
    void free() override;

    uint64_t currentValue(uint32_t completed_fence);
    /* Wait-before-signal availability: target <= current OR target <= highest attached/promised point. */
    bool isAvailable(uint64_t target, uint32_t completed_fence, uint64_t *out_current = nullptr);
    /* Monotonic host signal: a value <= promised is ignored (success). */
    IOReturn signalHost(uint64_t value, uint32_t completed_fence);
    /* Pre-check before GPU submission so SubmitSync fails cleanly without partial signals. */
    IOReturn canAttach(uint64_t value, uint32_t completed_fence);
    /* Attach a GPU ring-fence signal. Never fails: a value <= promised is ignored, a full table coalesces into the newest point. */
    IOReturn attachPoint(uint64_t value, uint32_t fence, uint32_t completed_fence);

private:
    void foldLocked(uint32_t completed_fence);

    IOLock *lock_ = nullptr;
    uint64_t host_value_ = 0;
    uint64_t promised_ = 0;
    Point points_[kMaxPoints]{};
    unsigned count_ = 0;
};

#endif

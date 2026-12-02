/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_SYNC_H
#define NATIVE_ADRENO_SYNC_H
#include <IOKit/IOLocks.h>
#ifdef ADRENO830_HOST_TEST
class OSObject {
public:
    virtual ~OSObject() = default;
    virtual bool init() { return true; }
    virtual void free() {}
    void release() { free(); delete this; }
};
#define OSDeclareFinalStructors(cls)
#define OSDefineMetaClassAndFinalStructors(cls, sup)
#else
#include <libkern/c++/OSObject.h>
#endif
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
    enum : unsigned { kMaxPoints = 64 };
    struct Point {
        uint64_t value;
        uint32_t fence;
    };

    static NativeAdrenoSyncObj *withInitialValue(uint64_t initial);
    bool initWithValue(uint64_t initial);
    void free() override;

    uint64_t currentValue(uint64_t completed_pair);
    /* Wait-before-signal availability: target <= current OR target <= highest attached/promised point. */
    bool isAvailable(uint64_t target, uint64_t completed_pair, uint64_t *out_current = nullptr);
    /* Ring-aware ordering check (Wave 2 async timeline waits):
     * Returns true without blocking GPU completion when `target` is already completed (host/GPU)
     * OR every pending point up to the earliest point covering `target` lives strictly on `target_ring`
     * (whose FIFO executes in order without a CPU fence stall).
     * When true and still in-flight on `target_ring`, `*out_same_ring_fence` receives the newest
     * ring-tagged dependency fence (0 if already completed).
     * When false because a covering/earlier point is pending on the OTHER ring, `*out_cross_ring_fence`
     * receives the newest ring-tagged fence on that other ring (for priority inheritance). */
    bool isOrderedForRing(uint64_t target, uint32_t target_ring, uint64_t completed_pair,
                          uint64_t *out_current = nullptr,
                          uint32_t *out_same_ring_fence = nullptr,
                          uint32_t *out_cross_ring_fence = nullptr);
    /* Monotonic host signal: a value <= promised is ignored (success). */
    IOReturn signalHost(uint64_t value, uint64_t completed_pair);
    /* Pre-check before GPU submission so SubmitSync fails cleanly without partial signals. */
    IOReturn canAttach(uint64_t value, uint64_t completed_pair);
    /* Attach a GPU ring-fence signal. Never fails: a value <= promised is ignored, a full table coalesces per-ring. */
    IOReturn attachPoint(uint64_t value, uint32_t fence, uint64_t completed_pair);

private:
    void foldLocked(uint64_t completed_pair);

    IOLock *lock_ = nullptr;
    uint64_t host_value_ = 0;
    uint64_t promised_ = 0;
    Point points_[kMaxPoints]{};
    unsigned count_ = 0;
};

#endif

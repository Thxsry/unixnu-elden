/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_VM_H
#define NATIVE_ADRENO_VM_H
#include "NativeAdrenoSmmuContext.h"
#include "NativeAdrenoHandleIndex.h"

struct NativeAdrenoVmRegion {
    NativeAdrenoTablePages *tables;
    ArmSmmu4KLiveArena *arena;
    ArmSmmu4KLiveState *state;
};
struct NativeAdrenoVmResult {
    ArmSmmu4KStatus operation,quarantine;
    size_t completed_spans;
    bool complete;
};

/* Kernel-owned BO mapping transactions of one SMMU address space (either the primary kernel VM
 * or a detached per-process VM with its own ASID and on-demand page tables).
 * Phase 2A architecture:
 *  - No flat 20 MiB ranges_ array and no O(N) memmove shifts on map/unmap.
 *  - Intrusive Red-Black tree (O(log M)) per region for IOVA overlap/lookup/findAddress/diagnostics.
 *  - Dynamically growable mappings_ (starts at 128, doubles up to NativeAdrenoVmMaxObjects) and
 *    growable changes_ scratch (only sized to the largest single BO's spans).
 *  - On-demand 4 KiB page-table pages via NativeAdrenoTablePages. */
enum : size_t {NativeAdrenoVmMaxObjects=32768,NativeAdrenoVmInitialObjects=128,NativeAdrenoVmMaxWindows=4};
enum : size_t {NativeAdrenoVmRenderReserveObjects=8192,NativeAdrenoVmRenderReserveSpans=32768};
extern "C" volatile uint32_t native_adreno_vm_reserve_refused[2];
enum NativeAdrenoVmCoherence : unsigned {NativeAdrenoCoherenceOff=0,NativeAdrenoCoherenceReadImports=1,NativeAdrenoCoherenceCached=2};
extern "C" volatile uint32_t native_adreno_io_coherent;
extern "C" int (*native_adreno_dram_read32)(uint64_t physical,uint32_t *value);
extern "C" int (*native_adreno_cached_read32)(uint64_t physical,uint32_t *value);
extern "C" int (*native_adreno_line_audit)(uint64_t physical,size_t bytes,uint32_t *dirty,uint32_t *stale);

class NativeAdrenoVm final {
    static constexpr uint32_t kNil=UINT32_MAX;
    struct Mapping {
        NativeAdrenoMemory *memory=nullptr;
        uint64_t handle=0,iova=0,bytes=0,last_use=0;
        size_t spans=0,mapped_spans=0;
        unsigned permissions=0,writeback=0,shareability=0,jobs=0;
        uint32_t prev=kNil,next=kNil;             /* maintained list (non-coherent RO imports) */
        uint32_t rb_parent=kNil,rb_left=kNil,rb_right=kNil;   /* intrusive RB-tree by iova */
        uint8_t rb_red=0,upper=0;
        bool maintained=false;
    };
    Mapping *mappings_=nullptr;
    size_t mapping_cap_=0;
    NativeAdrenoHandleIndex<NativeAdrenoVmMaxObjects> index_;   /* live handle -> mappings_ slot */
    size_t free_hint_=0;
    size_t high_=0;
    uint32_t rb_root_[2]{kNil,kNil};
    size_t class_spans_[16]{};
    size_t import_spans_[16]{};
    uint32_t maintained_head_=kNil;
    size_t maintained_count_=0;
    NativeAdrenoVmRegion regions_[2]{};
    ArmSmmu4KLiveVisibility visibility_[2]{};
    ArmSmmu4KIo io_{};
    ArmSmmu4KContextConfig *context_=nullptr;
    NativeAdrenoSmmuProgrammer programmer_{};
    bool has_programmer_=false;
    bool sync_after_map_=false;
    bool keep_streams_on_failure_=false;
    ArmSmmu4KStreamState *kit_streams_=nullptr;
    ArmSmmu4KStream streams_[NativeAdrenoSmmuContext::MaxStreams]{};
    size_t stream_count_=0;
    unsigned bank_=0;
    uint64_t context_offset_=0;
    struct Window {uint64_t iova,bytes;unsigned upper;} windows_[NativeAdrenoVmMaxWindows]{};
    size_t window_count_=0;
    const volatile uint32_t *fence_=nullptr;
    const volatile uint32_t *fence1_=nullptr;
    void *lock_=nullptr;
    /* Per-transaction scratch for the single BO being mapped or unmapped (no flat full-VM array). */
    ArmSmmu4KRange *changes_=nullptr;
    size_t change_cap_=0;
    size_t capacity_=0,lower_count_=0,upper_count_=0,objects_=0;
    uint64_t bytes_=0;
    unsigned budget_=0;
    uint64_t next_handle_=1;
    bool attached_=false,poisoned_=false,distrust_write_combined_=false,coherent_walk_=false;
    NativeAdrenoVmResult result_{};

    ArmSmmu4KLiveRegion regionEmpty(unsigned upper) const;
    ArmSmmu4KLiveRegion regionWith(unsigned upper,const ArmSmmu4KRange *ranges,size_t count) const;
    IOReturn fail(ArmSmmu4KStatus);
    Mapping *find(uint64_t);
    const Mapping *find(uint64_t) const;
    bool growMappings();
    bool ensureChanges(size_t spans);

    /* Intrusive Red-Black tree (key = Mapping::iova, non-overlapping [iova, iova+bytes)). */
    void rbRotateLeft(unsigned u,uint32_t x);
    void rbRotateRight(unsigned u,uint32_t y);
    void rbTransplant(unsigned u,uint32_t a,uint32_t b);
    uint32_t rbMin(uint32_t n) const;
    uint32_t rbNext(uint32_t n) const;
    uint32_t rbLowerBound(unsigned u,uint64_t iova) const;
    uint32_t rbFindContaining(unsigned u,uint64_t iova) const;
    bool rbOverlaps(unsigned u,uint64_t iova,uint64_t bytes) const;
    void rbInsert(unsigned u,uint32_t z);
    void rbEraseFixup(unsigned u,uint32_t x,uint32_t p);
    void rbErase(unsigned u,uint32_t z);

    IOReturn preflight(const NativeAdrenoMemory *,unsigned,uint64_t,unsigned,unsigned,unsigned,bool exclusive) const;
    bool exclusivePages(const NativeAdrenoMemory *,unsigned cls) const;
    bool forbidden(uint64_t iova,uint64_t bytes) const;
    bool completed(uint64_t fence) const;
    void linkMaintained(Mapping &);
    void unlinkMaintained(Mapping &);
    IOReturn attachCommon(const ArmSmmu4KIo *,ArmSmmu4KContextConfig *,const NativeAdrenoVmRegion *,const NativeAdrenoVmRegion *,
        size_t,unsigned);
    IOReturn verifyAndSeed();
    IOReturn mapLocked(NativeAdrenoMemory *,unsigned,uint64_t,unsigned,unsigned,unsigned,uint64_t *);
    void lock() const;
    void unlock() const;
public:
    NativeAdrenoVm()=default;
    ~NativeAdrenoVm()=default;
    NativeAdrenoVm(const NativeAdrenoVm &)=delete;
    NativeAdrenoVm &operator=(const NativeAdrenoVm &)=delete;

    /* For detached per-process VMs: a failure poisons only this VM and never faults the shared CB0 streams. */
    void keepStreamsOnFailure() {keep_streams_on_failure_=true;}
    IOReturn attach(const NativeAdrenoSmmuBinding &smmu,const NativeAdrenoVmRegion *lower,const NativeAdrenoVmRegion *upper,
        size_t max_spans,unsigned poll_budget);
    IOReturn attach(const ArmSmmu4KIo *,ArmSmmu4KContextConfig *,ArmSmmu4KStreamState *,
        const NativeAdrenoVmRegion *lower,const NativeAdrenoVmRegion *upper,
        size_t max_spans,unsigned poll_budget);
    IOReturn detach();
    IOReturn reserveWindow(uint64_t iova,uint64_t bytes);
    IOReturn findAddress(unsigned upper,size_t bytes,uint64_t alignment,uint64_t *iova) const;
    IOReturn map(NativeAdrenoMemory *,unsigned upper,uint64_t iova,
        unsigned permissions,unsigned writeback,unsigned shareability,uint64_t *handle);
    IOReturn mapClient(NativeAdrenoMemory *,uint64_t iova,unsigned permissions,unsigned writeback,unsigned shareability,
        uint64_t *handle,size_t keep_objects=0,size_t keep_spans=0);
    size_t freeObjects() const {return NativeAdrenoVmMaxObjects>objects_?NativeAdrenoVmMaxObjects-objects_:0;}
    size_t freeSpans() const {return capacity_>spanCount()?capacity_-spanCount():0;}
    static void attributes(const NativeAdrenoMemory &memory,unsigned permissions,unsigned requested_writeback,
        unsigned requested_shareability,unsigned *writeback,unsigned *shareability);
    static void setCoherence(unsigned level);
    static unsigned coherence();
    IOReturn unmap(uint64_t handle);
    IOReturn holdJob(uint64_t handle);
    IOReturn retireJobAfterCompletion(uint64_t handle);
    void setFenceSource(const volatile uint32_t *completed);
    const volatile uint32_t *fenceSource() const {return fence_;}
    void setSecondaryFenceSource(const volatile uint32_t *completed1);
    const volatile uint32_t *secondaryFenceSource() const {return fence1_;}
    IOReturn noteUse(uint64_t handle,uint64_t fence);
    uint64_t lastUse(uint64_t handle) const;
    bool idle(uint64_t handle) const;
    IOReturn cleanForSubmission();
    size_t maintainedCount() const;
    IOReturn publishMapped();
    IOReturn acquireImported();
    IOReturn setTableWalkCoherent(bool coherent);
    bool tableWalkCoherent() const {return coherent_walk_;}
    /* TLBIALL for the context bank plus TLBSYNC (recovery). */
    IOReturn invalidateTlb();
    /* TLBIASID for THIS VM's ASID plus TLBSYNC (per-process VM teardown before freeing table pages). */
    IOReturn invalidateAsid();
    /* TTBR0 value (root PA | ASID << 48) for this VM's lower region (0 if unattached). */
    uint64_t ttbr0() const
    {
        return attached_ && regions_[0].arena && context_?
            (regions_[0].arena->config.table_physical|(uint64_t(context_->asid)<<48)):0;
    }
    unsigned asid() const {return attached_ && context_?context_->asid:0;}
    void distrustWriteCombined() {distrust_write_combined_=true;}
    bool writeCombinedTrusted() const {return !distrust_write_combined_;}
    IOReturn sampleWord(uint64_t iova,uint32_t *cached,uint32_t *dram) const;
    IOReturn reassertWriteCombined(uint32_t *reset) const;
    IOReturn auditRange(uint64_t iova,size_t bytes,uint32_t *lines,uint32_t *dirty,uint32_t *stale) const;
    IOReturn describe(uint64_t handle,uint64_t *iova,size_t *bytes,unsigned *permissions) const;
    IOReturn peekWords(uint64_t iova,uint32_t *out,size_t count) const;
    IOReturn peekWordsUncached(uint64_t iova,uint32_t *out,size_t count) const;
    IOReturn faultState(uint32_t out[4]) const;
    uint64_t nextHandle() const {return next_handle_;}
    uint64_t handleAt(uint64_t iova) const;
    bool poisoned() const {return poisoned_;}
    bool attached() const {return attached_;}
    size_t objectCount() const {return objects_;}
    uint64_t mappedBytes() const {return __atomic_load_n(&bytes_,__ATOMIC_RELAXED);}
    size_t spanCount() const {return lower_count_+upper_count_;}
    NativeAdrenoVmResult lastResult() const {return result_;}
    unsigned bank() const {return bank_;}
};
#endif

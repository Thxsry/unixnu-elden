/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_GPU_CONTEXT_H
#define NATIVE_ADRENO_GPU_CONTEXT_H
#include "NativeAdrenoGmuContext.h"

/* GPU SMMU context (CB0, ASID 1, SID 0 + LPAC SID 1) with on-demand NativeAdrenoTablePages
 * and per-process Stage-1 TTBR0 address spaces (NativeAdrenoProcessVm, ASIDs 16..4095).
 * Every process VM maps all shared kernel buffers (rings, memptrs, SQE/AQE, preemption records,
 * smmu_info, postamble) at identical fixed IOVAs below GpuClientBase so CP_SMMU_TABLE_UPDATE
 * (0x53) and hardware ring preemption switch user VA spaces without moving kernel buffers. */
enum : uint64_t {
    GpuSqeIova=0x100000, GpuAqeIova=0x180000, GpuRingIova=0x200000, GpuRing1Iova=0x208000,
    GpuMemptrsIova=0x300000, GpuPwrupIova=0x301000, GpuScratchIova=0x302000,
    GpuMemptrs1Iova=0x303000, GpuSmmuInfo0Iova=0x304000, GpuSmmuInfo1Iova=0x305000, GpuPostambleIova=0x306000,
    GpuNullGuardBytes=0x100000, GpuGmemIova=0x4000000, GpuGmemBytes=0xC00000,
    GpuPreempt0Iova=0x5000000, GpuPreempt1Iova=0x6000000,
    GpuApertureBytes=0x100000000, GpuApertureBytes2G=0x80000000, GpuApertureBytes16G=0x400000000, GpuClientBase=0x20000000
};
enum : size_t {
    GpuSqeBytes=0x1C000, GpuAqeBytes=0x7000, GpuRingBytes=0x8000, GpuPageBytes=0x1000,
    GpuPreempt0Bytes=0xD38000, GpuPreempt1Bytes=0xD38000
};
enum NativeAdrenoGpuBufferIndex : unsigned {
    GpuBufferSqe,GpuBufferAqe,GpuBufferRing,GpuBufferMemptrs,GpuBufferPwrup,GpuBufferScratch,
    GpuBufferRing1,GpuBufferMemptrs1,GpuBufferSmmuInfo0,GpuBufferSmmuInfo1,GpuBufferPostamble,
    GpuBufferPreempt0,GpuBufferPreempt1,GpuBufferCount
};
struct NativeAdrenoGpuBuffer {uint64_t physical,bytes,iova;volatile void *cpu;};
struct NativeAdrenoGpuContextConfig {
    const NativeAdrenoSmmuProgrammer *programmer;
    unsigned bank,asid;             /* CB0, 1 */
    unsigned slot,lpac_slot;        /* surveyed GPU and LPAC slots */
    uint16_t sid,lpac_sid;          /* 0, 1 */
    unsigned output_bits;           /* 0: from programmer's IDR2 (capped at 40) */
    uint32_t aperture_gib;          /* 16 (34-bit input), 4 or 2; pages allocated on demand */
    uint32_t pool_mib;              /* BO pool MiB; 0: dynamic pageable BOs */
    bool write_combined_pool;
};

/* Per-process GPU page-table switch counters (exported for ELDEN-A830-VM-TABLES telemetry):
 * [0] CP switches (CP_SMMU_TABLE_UPDATE), [1] CPU switches (writeTtbr0), [2] VMs created,
 * [3] VMs destroyed, [4] VMs live, [5] VMs peak, [6] last error, [7] last step. */
extern "C" volatile uint32_t native_adreno_table_switches[8];

class NativeAdrenoProcessVm final {
    friend class NativeAdrenoGpuContext;
    NativeAdrenoTablePages tables_;
    ArmSmmu4KLiveArena arena_{};
    ArmSmmu4KLiveState state_{};
    ArmSmmu4KLiveVisibility visibility_{};
    ArmSmmu4KContextConfig config_{};
    NativeAdrenoVm vm_;
    uint64_t handles_[GpuBufferCount]{};
    unsigned asid_=0;
    bool attached_=false;
public:
    NativeAdrenoProcessVm()=default;
    NativeAdrenoProcessVm(const NativeAdrenoProcessVm &)=delete;
    NativeAdrenoProcessVm &operator=(const NativeAdrenoProcessVm &)=delete;
    NativeAdrenoVm *vm() {return attached_?&vm_:nullptr;}
    unsigned asid() const {return asid_;}
    uint64_t ttbr0() const {return attached_?vm_.ttbr0():0;}
    size_t tablePages() const {return tables_.pageCount();}
};

class NativeAdrenoGpuContext final {
    NativeAdrenoTablePages tables_;
    NativeAdrenoMemory guard_,buffers_[GpuBufferCount];
    uint64_t handles_[GpuBufferCount]{};
    NativeAdrenoSmmuContext smmu_;
    NativeAdrenoVm vm_;
    uint64_t *asids_=nullptr;       /* heap bitmap: 64 words = 4096 ASIDs */
    void *vm_lock_=nullptr;         /* IOLock serializing ASID allocation/release */
    uint64_t aperture_=0;
    unsigned output_bits_=0;
    unsigned kernel_asid_=0;
    uint32_t pool_mib_=0;
    uint32_t live_vms_=0;
    bool ready_=false,used_=false,switching_=false;
public:
    enum Step : uint32_t {Allocate=1,Prepare,Program,Attach,Lpac,VmAttach,Map,Ready};
    enum : unsigned {MaxAsids=4096,FirstProcessAsid=16};
    NativeAdrenoGpuContext()=default;
    NativeAdrenoGpuContext(const NativeAdrenoGpuContext &)=delete;
    NativeAdrenoGpuContext &operator=(const NativeAdrenoGpuContext &)=delete;
    IOReturn bringUp(const NativeAdrenoGpuContextConfig &config,void (*progress)(uint32_t step),NativeAdrenoGmuContextReport *report);
    bool ready() const {return ready_;}
    const NativeAdrenoMemory &buffer(unsigned index) const {return buffers_[index];}
    IOReturn buffers(NativeAdrenoGpuBuffer out[GpuBufferCount]) const;
    NativeAdrenoVm *vm() {return ready_?&vm_:nullptr;}
    NativeAdrenoSmmuContext &smmu() {return smmu_;}
    uint64_t apertureBytes() const {return aperture_;}
    unsigned inputBits() const {return aperture_>GpuApertureBytes?34u:32u;}
    uint64_t guardTable() const {return guard_.spanCount()?guard_.spans()[0].physical:0;}
    unsigned outputBits() const {return output_bits_;}
    uint32_t poolMib() const {return pool_mib_;}
    uint64_t clientEnd() const {return aperture_;}
    /* Per-process SMMU Stage-1 TTBR0 switching lifecycle. */
    IOReturn enableSwitching();
    void disableSwitching();
    bool switching() const {return __atomic_load_n(&switching_,__ATOMIC_ACQUIRE);}
    IOReturn writeTtbr0(uint64_t ttbr0);
    IOReturn readTtbr0(uint64_t *out) const;
    IOReturn createVm(NativeAdrenoProcessVm **out);
    IOReturn destroyVm(NativeAdrenoProcessVm *p);
    uint32_t liveVms() const {return __atomic_load_n(&live_vms_,__ATOMIC_RELAXED);}
};

extern "C" IOReturn NativeAdrenoGpuContextBuffers(NativeAdrenoGpuBuffer out[GpuBufferCount]);
extern "C" NativeAdrenoVm *NativeAdrenoGpuContextVm();
extern "C" NativeAdrenoGpuContext *NativeAdrenoGpuContextObject();
#endif

/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoGpuContext.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>

static const uint64_t kIovas[GpuBufferCount]={
    GpuSqeIova,GpuAqeIova,GpuRingIova,GpuMemptrsIova,GpuPwrupIova,GpuScratchIova,
    GpuRing1Iova,GpuMemptrs1Iova,GpuSmmuInfo0Iova,GpuSmmuInfo1Iova,GpuPostambleIova,
    GpuPreempt0Iova,GpuPreempt1Iova};
static const size_t kBytes[GpuBufferCount]={
    GpuSqeBytes,GpuAqeBytes,GpuRingBytes,GpuPageBytes,GpuPageBytes,GpuPageBytes,
    GpuRingBytes,GpuPageBytes,GpuPageBytes,GpuPageBytes,GpuPageBytes,
    GpuPreempt0Bytes,GpuPreempt1Bytes};
static const unsigned kPermissions[GpuBufferCount]={
    ArmSmmu4KRead|ArmSmmu4KExecute,ArmSmmu4KRead|ArmSmmu4KExecute,ArmSmmu4KRead|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged,ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged,
    ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged};
static NativeAdrenoGpuContext *board_gpu_context;
extern "C" {volatile uint32_t native_adreno_table_switches[8];}

static unsigned smmuInputBits(uint32_t idr2)
{
    static const uint8_t bits[6]={32,36,40,42,44,48};
    const unsigned code=(idr2>>8)&15;
    return code>5?0u:bits[code];
}

IOReturn NativeAdrenoGpuContext::bringUp(const NativeAdrenoGpuContextConfig &config,void (*progress)(uint32_t),
    NativeAdrenoGmuContextReport *report)
{
    if(!report)return kIOReturnBadArgument;
    *report={};
    if(used_)return kIOReturnBusy;
    const NativeAdrenoSmmuProgrammer *programmer=config.programmer;
    if(!programmer || config.bank>63 || !config.asid || config.asid>0xffff || config.slot>127 || config.lpac_slot>127 ||
        config.slot==config.lpac_slot || config.sid==config.lpac_sid || config.sid>0x7fff || config.lpac_sid>0x7fff ||
        (config.aperture_gib!=2 && config.aperture_gib!=4 && config.aperture_gib!=16) || config.output_bits>48)
        return kIOReturnBadArgument;
    used_=true;kernel_asid_=config.asid;
    IOReturn status=kIOReturnSuccess;
    auto step=[&](Step s) {report->step=s;if(progress)progress(s);};
    step(Allocate);
    unsigned bits=config.output_bits?config.output_bits:NativeAdrenoSmmuOutputBits(programmer->id2);
    if(bits>40)bits=40;
    output_bits_=bits;report->output_bits=bits;
    if(!bits)status=kIOReturnUnsupported;
    const bool wide=config.aperture_gib==16 && smmuInputBits(programmer->id2)>=34;
    aperture_=config.aperture_gib==2?uint64_t(GpuApertureBytes2G):wide?uint64_t(GpuApertureBytes16G):uint64_t(GpuApertureBytes);
    if(!status && config.pool_mib)
        status=NativeAdrenoMemory::reservePoolBestEffort(bits,config.pool_mib,16,config.write_combined_pool,&pool_mib_);
    if(!status)status=NativeAdrenoPrepareGuardTable(&guard_,bits);
    for(unsigned i=0;!status && i<GpuBufferCount;++i) {
        const bool contig=(i<GpuBufferPreempt0);
        status=buffers_[i].allocate(kBytes[i],bits,contig,kBytes[i]);
        if(!status)status=buffers_[i].makeWriteCombined();
    }
    if(!status) {
        asids_=IONewZero(uint64_t,MaxAsids/64);
        vm_lock_=IOLockAlloc();
        if(!asids_ || !vm_lock_)status=kIOReturnNoMemory;
    }
    if(!status) {
        step(Prepare);
        status=smmu_.prepare(&tables_,0,0,aperture_,size_t(aperture_/4096),config.bank,config.asid,4000,bits,inputBits());
        if(!status)status=smmu_.setUpperGuard(guard_.spans()[0].physical);
    }
    if(!status) {
        step(Program);
        const ArmSmmu4KStream route{config.slot,config.sid};
        status=smmu_.program(programmer,&route,1);
        report->program=*smmu_.programReport();
    }
    if(!status) {
        step(Attach);
        status=smmu_.attach();
    }
    if(!status) {
        step(Lpac);
        status=smmu_.addStream({config.lpac_slot,config.lpac_sid});
    }
    report->streams=uint32_t(smmu_.attached()?smmu_.streamCount():0);
    if(!status) {
        step(VmAttach);
        NativeAdrenoVmRegion lower={&tables_,smmu_.arenaHandle(),smmu_.stateHandle()};
        status=vm_.attach(smmu_.binding(),&lower,nullptr,2097152,524288);
        if(!status)status=vm_.reserveWindow(0,GpuNullGuardBytes);
        if(!status)status=vm_.reserveWindow(GpuGmemIova,GpuGmemBytes);
    }
    if(!status) {
        step(Map);
        for(unsigned i=0;!status && i<GpuBufferCount;++i)
            status=vm_.map(&buffers_[i],0,kIovas[i],kPermissions[i],0,2,&handles_[i]);
        report->spans=uint32_t(vm_.spanCount());
        report->table_pages=uint32_t(tables_.pageCount());
    }
    if(!status) {
        step(Ready);
        ready_=true;
        board_gpu_context=this;
    }
    report->status=status;
    return status;
}

IOReturn NativeAdrenoGpuContext::enableSwitching()
{
    if(!ready_)return kIOReturnNotReady;
    const NativeAdrenoSmmuBinding bind=smmu_.binding();
    if(!bind.programmer || !bind.context_offset || !bind.programmer->set_switched ||
        !bind.programmer->write_ttbr0 || !bind.programmer->read_ttbr0)
        return kIOReturnUnsupported;
    smmu_.configHandle()->ttbr0_switched=1;
    const IOReturn status=bind.programmer->set_switched(bind.programmer->cookie,bind.bank,true);
    if(status) {smmu_.configHandle()->ttbr0_switched=0;return status;}
    __atomic_store_n(&switching_,true,__ATOMIC_RELEASE);
    return kIOReturnSuccess;
}
void NativeAdrenoGpuContext::disableSwitching()
{
    if(!ready_)return;
    __atomic_store_n(&switching_,false,__ATOMIC_RELEASE);
    const NativeAdrenoSmmuBinding bind=smmu_.binding();
    if(bind.programmer && bind.programmer->set_switched)
        (void)bind.programmer->set_switched(bind.programmer->cookie,bind.bank,false);
    smmu_.configHandle()->ttbr0_switched=0;
}
IOReturn NativeAdrenoGpuContext::writeTtbr0(uint64_t ttbr0)
{
    if(!ready_ || !switching())return kIOReturnNotReady;
    const NativeAdrenoSmmuBinding bind=smmu_.binding();
    if(!bind.programmer || !bind.programmer->write_ttbr0)return kIOReturnUnsupported;
    return bind.programmer->write_ttbr0(bind.programmer->cookie,bind.bank,ttbr0);
}
IOReturn NativeAdrenoGpuContext::readTtbr0(uint64_t *out) const
{
    if(!out)return kIOReturnBadArgument;*out=0;
    if(!ready_)return kIOReturnNotReady;
    NativeAdrenoSmmuContext &smmu=const_cast<NativeAdrenoSmmuContext &>(smmu_);
    const NativeAdrenoSmmuBinding bind=smmu.binding();
    if(!bind.programmer || !bind.programmer->read_ttbr0)return kIOReturnUnsupported;
    return bind.programmer->read_ttbr0(bind.programmer->cookie,bind.bank,out);
}

IOReturn NativeAdrenoGpuContext::createVm(NativeAdrenoProcessVm **out)
{
    if(!out)return kIOReturnBadArgument;*out=nullptr;
    if(!ready_ || !switching() || !asids_ || !vm_lock_)return kIOReturnNotReady;
    const NativeAdrenoSmmuBinding bind=smmu_.binding();
    if(!bind.programmer || !bind.context_offset)return kIOReturnNotReady;
    unsigned asid=0;
    IOLockLock(static_cast<IOLock *>(vm_lock_));
    for(unsigned a=FirstProcessAsid;a<MaxAsids;++a) {
        if(a!=kernel_asid_ && !((asids_[a>>6]>>(a&63))&1ull)) {
            asids_[a>>6]|=1ull<<(a&63);
            asid=a;
            break;
        }
    }
    IOLockUnlock(static_cast<IOLock *>(vm_lock_));
    if(!asid) {native_adreno_table_switches[6]=uint32_t(kIOReturnNoResources);native_adreno_table_switches[7]=1;return kIOReturnNoResources;}
    auto releaseAsid=[&]() {
        IOLockLock(static_cast<IOLock *>(vm_lock_));
        asids_[asid>>6]&=~(1ull<<(asid&63));
        IOLockUnlock(static_cast<IOLock *>(vm_lock_));
    };
    NativeAdrenoProcessVm *p=new NativeAdrenoProcessVm;
    if(!p) {releaseAsid();native_adreno_table_switches[6]=uint32_t(kIOReturnNoMemory);native_adreno_table_switches[7]=2;return kIOReturnNoMemory;}
    const unsigned in_bits=inputBits();
    IOReturn status=NativeAdrenoPrepareSmmuMemory(&p->tables_,in_bits,output_bits_,0,aperture_,0,size_t(aperture_/4096),
        &p->arena_,&p->state_,&p->visibility_);
    if(status)native_adreno_table_switches[7]=3;
    if(!status) {
        p->config_=*smmu_.configHandle();
        p->config_.lower=&p->arena_.config;
        p->config_.lower_tables=&p->state_.tables;
        p->config_.asid=asid;
        p->config_.ttbr0_switched=1;
        p->state_.detached=1;
        p->state_.context_offset=bind.context_offset;
        NativeAdrenoSmmuBinding pbind=bind;
        pbind.context=&p->config_;
        NativeAdrenoVmRegion lower={&p->tables_,&p->arena_,&p->state_};
        p->vm_.keepStreamsOnFailure();
        status=p->vm_.attach(pbind,&lower,nullptr,2097152,524288);
        if(status)native_adreno_table_switches[7]=4;
        else p->attached_=true;
    }
    if(!status && vm_.tableWalkCoherent()) {
        status=p->vm_.setTableWalkCoherent(true);
        if(status)native_adreno_table_switches[7]=5;
    }
    if(!status && vm_.fenceSource())p->vm_.setFenceSource(vm_.fenceSource());
    if(!status && vm_.secondaryFenceSource())p->vm_.setSecondaryFenceSource(vm_.secondaryFenceSource());
    if(!status)status=p->vm_.reserveWindow(0,GpuNullGuardBytes);
    if(!status)status=p->vm_.reserveWindow(GpuGmemIova,GpuGmemBytes);
    for(unsigned i=0;!status && i<GpuBufferCount;++i) {
        status=p->vm_.map(&buffers_[i],0,kIovas[i],kPermissions[i],0,2,&p->handles_[i]);
        if(status)native_adreno_table_switches[7]=10+i;
    }
    if(status) {
        native_adreno_table_switches[6]=uint32_t(status);
        if(!p->vm_.poisoned()) {
            bool clean=true;
            for(auto &h:p->handles_)if(h) {if(p->vm_.unmap(h))clean=false;else h=0;}
            if(clean && p->attached_ && p->vm_.detach())clean=false;
            if(clean && !p->tables_.release()) {releaseAsid();delete p;return status;}
        }
        return status;
    }
    p->asid_=asid;
    const uint32_t live=__atomic_fetch_add(&live_vms_,1u,__ATOMIC_RELAXED)+1u;
    __atomic_fetch_add(&native_adreno_table_switches[2],1u,__ATOMIC_RELAXED);
    __atomic_store_n(&native_adreno_table_switches[4],live,__ATOMIC_RELAXED);
    uint32_t peak=__atomic_load_n(&native_adreno_table_switches[5],__ATOMIC_RELAXED);
    while(live>peak && !__atomic_compare_exchange_n(&native_adreno_table_switches[5],&peak,live,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    *out=p;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoGpuContext::destroyVm(NativeAdrenoProcessVm *p)
{
    if(!p || !p->attached_)return kIOReturnBadArgument;
    IOReturn status=kIOReturnSuccess;
    for(auto &h:p->handles_)if(h) {
        status=p->vm_.unmap(h);
        if(status)break;
        h=0;
    }
    if(!status)status=p->vm_.invalidateAsid();
    if(!status)status=p->vm_.detach();
    if(!status) {
        p->attached_=false;
        status=p->tables_.release();
    }
    if(status) {
        native_adreno_table_switches[6]=uint32_t(status)|0x80000000u;
        return status;
    }
    const unsigned asid=p->asid_;
    if(asids_ && vm_lock_ && asid<MaxAsids) {
        IOLockLock(static_cast<IOLock *>(vm_lock_));
        asids_[asid>>6]&=~(1ull<<(asid&63));
        IOLockUnlock(static_cast<IOLock *>(vm_lock_));
    }
    const uint32_t live=__atomic_fetch_sub(&live_vms_,1u,__ATOMIC_RELAXED)-1u;
    __atomic_fetch_add(&native_adreno_table_switches[3],1u,__ATOMIC_RELAXED);
    __atomic_store_n(&native_adreno_table_switches[4],live,__ATOMIC_RELAXED);
    delete p;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoGpuContext::buffers(NativeAdrenoGpuBuffer out[GpuBufferCount]) const
{
    if(!out)return kIOReturnBadArgument;
    for(unsigned i=0;i<GpuBufferCount;++i)out[i]={};
    if(!ready_)return kIOReturnNotReady;
    for(unsigned i=0;i<GpuBufferCount;++i) {
        const NativeAdrenoMemory &m=buffers_[i];
        if(i<GpuBufferPreempt0) {
            if(m.spanCount()!=1 || m.spans()[0].bytes!=m.bytes())return kIOReturnUnsupported;
            out[i]={m.spans()[0].physical,m.bytes(),kIovas[i],m.mapping()};
        } else {
            if(!m.spanCount() || !m.mapping())return kIOReturnUnsupported;
            out[i]={m.spans()[0].physical,m.bytes(),kIovas[i],m.mapping()};
        }
    }
    return kIOReturnSuccess;
}
extern "C" IOReturn NativeAdrenoGpuContextBuffers(NativeAdrenoGpuBuffer out[GpuBufferCount])
{
    if(!out)return kIOReturnBadArgument;
    if(!board_gpu_context) {
        for(unsigned i=0;i<GpuBufferCount;++i)out[i]={};
        return kIOReturnNotReady;
    }
    return board_gpu_context->buffers(out);
}
extern "C" NativeAdrenoVm *NativeAdrenoGpuContextVm()
{
    return board_gpu_context?board_gpu_context->vm():nullptr;
}
extern "C" NativeAdrenoGpuContext *NativeAdrenoGpuContextObject()
{
    return board_gpu_context && board_gpu_context->ready()?board_gpu_context:nullptr;
}

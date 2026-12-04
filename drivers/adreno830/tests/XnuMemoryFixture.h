/* SPDX-License-Identifier: MIT */
/* Deliberately small authored host doubles, not original XNU headers or ABI. */
#ifndef NATIVE_ADRENO_XNU_MEMORY_FIXTURE_H
#define NATIVE_ADRENO_XNU_MEMORY_FIXTURE_H
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <mutex>
#include <vector>
using IOReturn=int;
using IOOptionBits=unsigned;
using IOByteCount=size_t;
using addr64_t=uint64_t;
constexpr IOReturn kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnBusy=2,
 kIOReturnNoResources=3,kIOReturnNoMemory=4,kIOReturnUnsupported=5,
 kIOReturnNotReady=6,kIOReturnIOError=7,kIOReturnTimeout=8;
using IODirection=unsigned;
constexpr unsigned kIODirectionNone=0,kIODirectionIn=1,kIODirectionOut=2,kIODirectionInOut=3,kIODirectionOutIn=3,
 kIOMemoryTypePhysical=0x20,kIOMemoryTypePhysical64=0x70,kIOMemoryTypeMask=0xf0,
 kIOMemoryMapperNone=0x800,kIOMemoryPhysicallyContiguous=0x10,kIOMemoryPreparedReadOnly=0x8000,
 kIOMemoryPersistent=0x10000,kIOMemoryPageable=0x20000,kIOMapWriteCombineCache=0x40000,
 kIOMemoryThreadSafe=0x100000;
inline void *kernel_task=reinterpret_cast<void *>(1);
using task_t=void *;
/* Fixture-only aperture: low addresses below 4 GiB also exercise the
 * production ledger's fallback bank. These are not copied XNU ABI values. */
extern "C" {inline uint64_t gPhysBase=UINT64_C(0x180000000),gPhysSize=UINT64_C(0x100000000);}
/* ScatterUnlessContiguous: what the tablet does, one physical page per span unless the caller asked for contiguous memory. */
enum SegmentMode {Contiguous,Scattered,ZeroPhysical,UnalignedPhysical,ShortSegment,HighPhysical,Paired,ScatterUnlessContiguous};
class IOBufferMemoryDescriptor;
struct MemoryFixture {
    unsigned created=0,prepared=0,completed=0,released=0,cache_calls=0,segment_calls=0;
    unsigned allocation_fail_count=0;
    bool allocation_fail=false,prepare_fail=false,complete_fail=false,metadata_fail=false;
    bool write_protected_imports=false;   /* user ranges that can only be pinned for reading: prepare() of a writable one reports KERN_PROTECTION_FAILURE */
    bool null_mapping=false,unaligned_mapping=false,wrong_length=false;
    unsigned cache_fail_call=0;
    uint64_t next_physical=0x30000000;
    size_t contiguous_limit=0;   /* nonzero: physically contiguous requests above this many bytes fail (a fragmented tablet) */
    unsigned imported=0,imports_live=0;
    unsigned physical_calls=0;size_t physical_bytes=0;   /* NativeAdrenoMaintainPhysicalPages doubles */
    void (*allocation_hook)(unsigned options,size_t bytes)=nullptr;   /* sees every IOBufferMemoryDescriptor request, refused ones too */
    IOReturn cpu_status=kIOReturnSuccess;
    SegmentMode mode=Contiguous;
    std::vector<IOBufferMemoryDescriptor *> live;
    std::vector<void *> metadata;
    std::vector<unsigned> cache_operations;
};
inline MemoryFixture fixture;
inline std::mutex fixture_meta_lock;
inline void *fixtureMetadata(size_t bytes) {
    if(fixture.metadata_fail)return nullptr;
    void *p=std::calloc(1,bytes);
    if(p){std::lock_guard<std::mutex> lk(fixture_meta_lock);fixture.metadata.push_back(p);}
    return p;
}
inline void fixtureMetadataFree(void *p) {
    std::lock_guard<std::mutex> lk(fixture_meta_lock);
    auto at=std::find(fixture.metadata.begin(),fixture.metadata.end(),p);
    if(at==fixture.metadata.end())std::abort();fixture.metadata.erase(at);std::free(p);
}
#define IONewData(type,count) static_cast<type *>(fixtureMetadata(sizeof(type)*(count)))
#define IODeleteData(ptr,type,count) do {fixtureMetadataFree(ptr);ptr=nullptr;}while(0)
#define IONewZero(type,count) static_cast<type *>(std::calloc((count),sizeof(type)))
struct IOLock {std::mutex m;};
inline IOLock *IOLockAlloc() {return new IOLock;}
inline void IOLockFree(IOLock *l) {delete l;}
inline void IOLockLock(IOLock *l) {if(l)l->m.lock();}
inline void IOLockUnlock(IOLock *l) {if(l)l->m.unlock();}
/* The ownership ledger and reserved-pool free list persist for the simulated
 * kernel's lifetime, not a single allocation test. */
inline void *IOMallocZero(size_t bytes) {return fixture.metadata_fail?nullptr:std::calloc(1,bytes);}
class IOBufferMemoryDescriptor {
public:
    void *raw=nullptr;
    size_t bytes=0;
    uint64_t mask=0;
    uint64_t physical_base=0;
    bool contiguous=false;
    unsigned allocationOptions=0;
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *task,unsigned options,size_t bytes,uint64_t mask) {
        if(task!=kernel_task || !(options&kIOMemoryMapperNone))std::abort();
        if(fixture.allocation_hook)fixture.allocation_hook(options,bytes);
        if(fixture.allocation_fail)return nullptr;
        if(fixture.allocation_fail_count) {--fixture.allocation_fail_count;return nullptr;}
        if(fixture.contiguous_limit && (options&kIOMemoryPhysicallyContiguous) && bytes>fixture.contiguous_limit)return nullptr;
        auto *d=new IOBufferMemoryDescriptor;
        d->bytes=bytes;d->mask=mask;d->physical_base=fixture.next_physical;d->contiguous=options&kIOMemoryPhysicallyContiguous;d->allocationOptions=options;
        fixture.next_physical+=2*bytes+0x10000;
        if(posix_memalign(&d->raw,4096,bytes+4096))std::abort();
        std::memset(d->raw,0xa5,bytes+4096);++fixture.created;fixture.live.push_back(d);return d;
    }
    static IOBufferMemoryDescriptor *inTaskWithOptions(void *task,unsigned options,size_t bytes,size_t alignment) {
        if(task || alignment!=4096 || !(options&kIOMemoryPageable) ||
            !(options&kIOMemoryMapperNone) || (options&kIOMemoryPhysicallyContiguous))std::abort();
        /* Unlike inTaskWithPhysicalMask, the pageable request has no output
         * address mask. Its physical segments are audited by the real code. */
        return inTaskWithPhysicalMask(kernel_task,options,bytes,(UINT64_C(1)<<48)-4096);
    }
    IOReturn prepare() {++fixture.prepared;return fixture.prepare_fail?kIOReturnIOError:kIOReturnSuccess;}
    IOReturn complete() {++fixture.completed;return fixture.complete_fail?kIOReturnIOError:kIOReturnSuccess;}
    void release() {
        ++fixture.released;auto at=std::find(fixture.live.begin(),fixture.live.end(),this);
        if(at==fixture.live.end())std::abort();fixture.live.erase(at);std::free(raw);delete this;
    }
    void *getBytesNoCopy() {return fixture.null_mapping?nullptr:static_cast<char *>(raw)+(fixture.unaligned_mapping?8:0);}
    size_t getLength() {return bytes+(fixture.wrong_length?4096:0);}
    uint64_t getPhysicalSegment(size_t offset,size_t *length,unsigned options) {
        if((offset&4095) || offset>=bytes || options!=kIOMemoryMapperNone)std::abort();
        ++fixture.segment_calls;*length=bytes-offset;
        uint64_t base=physical_base,physical=base+offset;
        if(fixture.mode==Scattered || (fixture.mode==ScatterUnlessContiguous && !contiguous)) {
            physical=base+2*offset;
            *length=4096;
        }
        if(fixture.mode==Paired) {
            physical=base+offset+((offset/8192)*4096);
            *length=std::min(*length,8192-offset%8192);
        }
        if(fixture.mode>=ZeroPhysical && fixture.mode<=HighPhysical && !offset)*length=4096;
        if(offset==4096) {
            if(fixture.mode==ZeroPhysical)physical=0;
            if(fixture.mode==UnalignedPhysical)++physical;
            if(fixture.mode==ShortSegment)*length=4095;
            if(fixture.mode==HighPhysical)physical=(mask|4095)+1;
        }
        return physical;
    }
};
/* A user range pinned with withAddressRange/prepare: pages at a fixed physical stride (every other page), so imports are scattered. */
class IOMemoryDescriptor {
public:
    uint64_t address=0,bytes=0,physical_base=0;unsigned options=0;
    IODirection last_prepare_dir=0,last_complete_dir=0;
    static IOMemoryDescriptor *withAddressRange(uint64_t address,uint64_t bytes,unsigned options,task_t task) {
        if(!task || task==kernel_task || !(options&kIOMemoryMapperNone))std::abort();
        if(fixture.allocation_fail)return nullptr;
        auto *d=new IOMemoryDescriptor;d->options=options;d->address=address;d->bytes=bytes;d->physical_base=fixture.next_physical;
        fixture.next_physical+=2*bytes+0x10000;++fixture.imported;++fixture.imports_live;return d;
    }
    uint64_t getFlags() const {return options;}
    IODirection getDirection() const {return static_cast<IODirection>(options&kIODirectionOutIn);}
    IOReturn prepare(IODirection dir=kIODirectionNone) {
        ++fixture.prepared;
        last_prepare_dir=dir;
        const unsigned eff=(dir&kIODirectionOutIn)?(dir&kIODirectionOutIn):(options&kIODirectionOutIn);
        if(fixture.write_protected_imports && (eff&1))return 2;
        return fixture.prepare_fail?kIOReturnIOError:kIOReturnSuccess;
    }
    IOReturn complete(IODirection dir=kIODirectionNone) {
        ++fixture.completed;
        last_complete_dir=dir;
        return fixture.complete_fail?kIOReturnIOError:kIOReturnSuccess;
    }
    void release() {--fixture.imports_live;delete this;}
    uint64_t getLength() {return bytes;}
    uint64_t getPhysicalSegment(size_t offset,size_t *length,unsigned opts) {
        if((offset&4095) || offset>=bytes || opts!=kIOMemoryMapperNone)std::abort();
        ++fixture.segment_calls;*length=4096;
        if(fixture.mode==ZeroPhysical && offset==0)return 0;
        return physical_base+2*offset;
    }
};
#endif

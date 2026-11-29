// SPDX-License-Identifier: BSD-2-Clause-Patent
// Transfer completed GPU pixels to actual firmware scanout. No CPU rendering,
// fabricated refresh event, Metal discovery or original display publication.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/codesign.h>
#include <sys/ubc.h>
#include <sys/vm.h>
#include "NativeGOPWire.h"
#include "NativeGOPFlipWire.h"
extern "C" {
volatile uint32_t native_gop_ready,native_gop_failures;
volatile uint64_t native_gop_transfers,native_gop_bytes,native_gop_physical,native_gop_virtual;
volatile uint64_t native_gop_gpu_offers,native_gop_gpu_completions,native_gop_gpu_failures,native_gop_gpu_abandoned;
/* waitSwap: [0] calls, [1] timeouts, [2] the requested timeout of the last call (ms), [3] time the last timed-out call really waited (ns), [4] the shortest
 * and [5] the longest such wait (ns), [6] total ns waited in timed-out calls. A timed wait that returns long before its deadline shows here. */
volatile uint64_t native_gop_wait_stats[7];
/* The waits that ended without a swap, the newest 64: [0] microseconds since boot at the end, [1] ns waited | wake reason << 56 (0 deadline passed, 1 interrupted,
 * 2 any other result), [2] the waiting process | swap offered << 32 | swap delivered << 33 | online << 34 | requested timeout in ms << 40. The object waited
 * on is always the presenter's swap slot. native_gop_wait_reasons: [0] deadline, [1] interrupted, [2] other, [3] woken with a swap. */
volatile uint64_t native_gop_wait_ring[64][3];volatile uint32_t native_gop_wait_ring_count;volatile uint32_t native_gop_wait_reasons[4];
int proc_selfpid(void);
void *get_bsdtask_info(task_t);
int proc_pid(proc_t);
proc_t proc_find(int);
int proc_rele(proc_t);
IOService *native_gop_presenter_create(void);
void native_gop_note_display_client(task_t task);
bool native_gop_is_compositor_task(task_t task);
bool native_gop_gpu_offer(IOService *,void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
void native_gop_presenter_set_source(IOService *presenter,IOService *nub);
// Provided by the display driver: finishes (status 0) or fails the swap that was offered.
void native_legacy_gpu_complete(void *display,int status);
extern volatile uint32_t native_legacy_retirement_calls;
unsigned elden_scanout_buffer_layout(uint64_t *addresses, unsigned capacity);
bool elden_scanout_qseed_geometry(uint32_t *w, uint32_t *h, uint32_t *stride);
void native_legacy_gpu_complete_flip(void *display, uint64_t ticket, uint32_t slot, int status, bool mayStillWrite);
void native_legacy_gpu_queued_flip(void *display,uint64_t ticket,uint32_t slot);
void elden_scanout_timed_complete(uint64_t ticket,uint32_t slot,const NGPFlipTimedComplete *timed);
void elden_scanout_gpu_timed_complete(uint64_t ticket,uint32_t slot,const NGPFlipGpuTimingComplete *timed);
}
namespace {
constexpr uint64_t eldenGopBase = 0xfc800000;
constexpr uint64_t eldenGopApertureEnd = 0xff300000;
constexpr uint64_t eldenGopWidth = 1904, eldenGopHeight = 3040;
constexpr uint64_t eldenGopStride = eldenGopWidth * 4;
constexpr uint64_t eldenGopVisible = eldenGopStride * eldenGopHeight;
// The Metal process can map a 16 KiB page; Adreno imports 4 KiB pages.
constexpr uint64_t eldenGopMapAlign = 16384;
constexpr uint64_t eldenGopMapped = (eldenGopVisible + eldenGopMapAlign - 1) & ~(eldenGopMapAlign - 1);
static_assert(!(eldenGopBase & (eldenGopMapAlign - 1)));
static_assert(eldenGopMapped <= eldenGopApertureEnd - eldenGopBase);
static_assert(eldenGopMapped == 0x1618000);

struct HandoffScope {
    const void *connection;
    const bool *closing;
    uint64_t generation;

    bool open() const {
        return connection && closing && !__atomic_load_n(closing, __ATOMIC_ACQUIRE);
    }
};

// Display compositor identity tracked dynamically by kernel capability (live platform binaries that opened
// IOMobileFramebuffer display type 0 via NativeLegacyDisplay::newUserClient), zero hardcoded process names.
// Multiple platform daemons may open IOMFB type 0 at boot; once the active display compositor claims the
// GPU presenter handoff, it is promoted as the sole active compositor until its PID exits.
constexpr unsigned kMaxDisplayClients = 8;
struct DisplayClientSlot { task_t task; int pid; };
static DisplayClientSlot gDisplayClients[kMaxDisplayClients];
static task_t gActiveCompositorTask = TASK_NULL;
static int gActiveCompositorPid = 0;
static IOLock *gDisplayClientLock = nullptr;

static IOLock *displayClientLock()
{
    IOLock *l = __atomic_load_n(&gDisplayClientLock, __ATOMIC_ACQUIRE);
    if (l) return l;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gDisplayClientLock, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return expected;
    }
    return fresh;
}

static bool pidAlive(int pid)
{
    if (pid <= 0) return false;
    proc_t p = proc_find(pid);
    if (!p) return false;
    proc_rele(p);
    return true;
}

static void promoteActiveCompositor(task_t task)
{
    if (!task || task == kernel_task) return;
    if (__atomic_load_n(&gActiveCompositorTask, __ATOMIC_ACQUIRE) == task) return;
    proc_t p = static_cast<proc_t>(get_bsdtask_info(task));
    if (!p || !csproc_get_platform_binary(p)) return;
    const int pid = proc_pid(p);
    IOLock *l = displayClientLock();
    if (!l) return;
    task_t drop = TASK_NULL;
    IOLockLock(l);
    if (gActiveCompositorTask != task && (gActiveCompositorTask == TASK_NULL || !pidAlive(gActiveCompositorPid))) {
        task_reference(task);
        drop = gActiveCompositorTask;
        __atomic_store_n(&gActiveCompositorTask, task, __ATOMIC_RELEASE);
        __atomic_store_n(&gActiveCompositorPid, pid, __ATOMIC_RELEASE);
        IOLog("ELDEN-GOP-GPU: active compositor promoted pid=%d\n", pid);
    }
    IOLockUnlock(l);
    if (drop != TASK_NULL) task_deallocate(drop);
}

bool isDisplayCompositor(task_t task)
{
    if (!task || task != current_task()) return false;
    auto caller = current_proc();
    if (!caller || !csproc_get_platform_binary(caller)) return false;
    return native_gop_is_compositor_task(task);
}
}

extern "C" void native_gop_note_display_client(task_t task)
{
    if (!task || task == kernel_task) return;
    proc_t p = static_cast<proc_t>(get_bsdtask_info(task));
    if (!p || !csproc_get_platform_binary(p)) return;
    const int pid = proc_pid(p);
    IOLock *l = displayClientLock();
    if (!l) return;
    task_t drop = TASK_NULL;
    bool added = false;
    int freeSlot = -1;
    IOLockLock(l);
    for (unsigned i = 0; i < kMaxDisplayClients; ++i) {
        if (gDisplayClients[i].task == task) {
            IOLockUnlock(l);
            return;
        }
        if (freeSlot < 0 && gDisplayClients[i].task == TASK_NULL) freeSlot = int(i);
    }
    if (freeSlot < 0) {
        for (unsigned i = 0; i < kMaxDisplayClients; ++i) {
            if (!pidAlive(gDisplayClients[i].pid)) {
                drop = gDisplayClients[i].task;
                freeSlot = int(i);
                break;
            }
        }
    }
    if (freeSlot >= 0) {
        task_reference(task);
        gDisplayClients[freeSlot].task = task;
        gDisplayClients[freeSlot].pid = pid;
        added = true;
    }
    IOLockUnlock(l);
    if (drop != TASK_NULL) task_deallocate(drop);
    if (added) IOLog("ELDEN-GOP-GPU: display client registered pid=%d slot=%d\n", pid, freeSlot);
}

extern "C" bool native_gop_is_compositor_task(task_t task)
{
    if (!task || task == kernel_task) return false;
    if (__atomic_load_n(&gActiveCompositorTask, __ATOMIC_ACQUIRE) == task) return true;
    IOLock *l = __atomic_load_n(&gDisplayClientLock, __ATOMIC_ACQUIRE);
    if (!l) return false;
    IOLockLock(l);
    bool ok = false;
    if (gActiveCompositorTask != TASK_NULL && pidAlive(gActiveCompositorPid)) {
        ok = (gActiveCompositorTask == task);
    } else {
        for (unsigned i = 0; i < kMaxDisplayClients; ++i) {
            if (gDisplayClients[i].task == task) {
                ok = true;
                break;
            }
        }
    }
    IOLockUnlock(l);
    return ok;
}

namespace {
}

class NativeGOPClient;
class NativeGOPPresenter;
static NativeGOPPresenter *gHandoff;   // the presenter in GPU mode: the hand-off entry points below reach it without the registry
class NativeGOPPresenter : public IOService {
    OSDeclareDefaultStructors(NativeGOPPresenter)
    friend class NativeGOPClient;
    IOMemoryMap *mapping=nullptr;
    IOMemoryDescriptor *gpuMapping=nullptr;
    IOLock *gate=nullptr;
    IOService *owner=nullptr;
    NGPMode mode={};
    bool online=false;
    IOService *memorySource=nullptr;
    // GPU hand-off (fb-gpu=1): one offered frame at a time, from the display driver to the privileged client.
    bool gpuMode=false,gpuClient=false;
    task_t handoffOwner=TASK_NULL;
    const void *handoffConnection=nullptr;
    IOMemoryDescriptor *flipTargets[NGP_FLIP_MAX_SLOTS]={};
    uint32_t flipSlots=0, flipGrantedMask=0;
    uint64_t flipGeneration=0, generationCounter=0;
    bool flipPreparing=false, flipLayoutAttempted=false, flipEngaged=false, flipOrdered=false;
    bool legacyUnscopedWriter=false;

    bool legacyBlocked() const {return flipGeneration || flipEngaged;}
    bool scopeMatches(task_t task, const HandoffScope *scope) const {
        if(handoffOwner!=task || (scope && (!scope->open() || handoffConnection!=scope->connection)))
            return false;
        return scope && scope->generation ? flipGeneration==scope->generation : !legacyBlocked();
    }
    void claim(task_t task, const HandoffScope *scope) {
        if(!handoffOwner) {
            task_reference(task);
            handoffOwner=task;
            handoffConnection=scope?scope->connection:nullptr;
        }
    }
    struct {bool offered,delivered;uint64_t sequence,offeredAt;void *display;IOMemoryDescriptor *memory;IOMemoryMap *map;
            uint64_t stride;uint32_t width,height,format;
            uint64_t flipTicket=0;uint32_t flipSlot=0;bool flipIssued=false,flipQueued=false;} swap={};
    bool deliveredSwapMatches(task_t task,uint64_t sequence,const HandoffScope *scope,uint32_t slot) const {
        return online && scopeMatches(task,scope) && swap.offered && swap.delivered && swap.sequence==sequence &&
            (!swap.flipTicket || (swap.flipIssued && swap.flipSlot==slot));
    }
    uint64_t swapSequence=0;
    // The compositor swaps the same few surfaces. Each one's mapping into the client stays here under an id (NGPSwap reserved), so the client
    // keeps its GPU import of those pages and neither side maps 12000 scattered pages again per frame (untagged-203fd45bf: a half-float
    // frame's import and mapping took most of its 22 ms commit-to-complete). The client keeps fewer imports (4) than these mappings.
    struct Kept {IOMemoryDescriptor *memory;IOMemoryMap *map;task_t task;uint32_t id;uint64_t used;};
    static constexpr unsigned kKept=6;
    Kept kept[kKept]={};
    uint32_t keptId=0;uint64_t keptUse=0;
    IOReturn waitSwap(task_t,uint64_t timeoutMs,NGPSwap *,const HandoffScope *scope=nullptr,
                      NGPFlipSwap *flip=nullptr,bool ordered=false);
    IOReturn queueFlip(task_t task,uint64_t sequence,const HandoffScope &scope,uint32_t slot);
    IOReturn completeSwap(task_t,uint64_t sequence,int status,const HandoffScope *scope=nullptr,uint32_t slot=0,
                          const NGPFlipTimedComplete *timed=nullptr,const NGPFlipGpuTimingComplete *gpuTimed=nullptr);
    void abandonSwap(task_t task=TASK_NULL,uint64_t sequence=0,int status=kIOReturnAborted,
                     const HandoffScope *scope=nullptr,bool providerStopping=false);
    IOReturn flipMode(task_t task,const HandoffScope &scope,NGPFlipMode *out);
public:
    void setMemorySource(IOService *source) {memorySource=source;}
    static IOReturn handoffCall(uint32_t op,task_t task,const void *in,size_t inSize,void *out,size_t outSize,
                                const HandoffScope *scope=nullptr);
    static IOMemoryDescriptor *handoffMemory(task_t task=TASK_NULL,const HandoffScope *scope=nullptr);
    static IOMemoryDescriptor *flipMemory(task_t task,const HandoffScope &scope,uint32_t slot);
    static IOMemoryDescriptor *lookupMemory(task_t task,uint64_t address,uint64_t bytes,
                                            uint64_t *mappedAddress,uint64_t *mappedBytes);
    static void handoffClosed(task_t,const HandoffScope *scope=nullptr);
    bool flipReady();
    bool offerFlip(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,
                   uint32_t format,uint64_t ticket,uint32_t slot,bool *ordered);
    bool offer(void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
private:
    IOReturn transfer(task_t,const NGPPresent &,NGPTransfer *);
public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    bool handleOpen(IOService *client,IOOptionBits,void *) override {if(owner)return false;owner=client;return true;}
    void handleClose(IOService *client,IOOptionBits) override {if(owner==client)owner=nullptr;}
    bool handleIsOpen(const IOService *client) const override {return client?owner==client:owner!=nullptr;}
    IOReturn newUserClient(task_t,void *,UInt32,OSDictionary *,IOUserClient **) override;
};
class NativeGOPClient : public IOUserClient {
    OSDeclareDefaultStructors(NativeGOPClient)
    NativeGOPPresenter *controller=nullptr;
    task_t task=TASK_NULL;
    bool opened=false;
    static IOReturn modeAction(OSObject *,void *,IOExternalMethodArguments *);
    static IOReturn presentAction(OSObject *,void *,IOExternalMethodArguments *);
    static IOReturn waitAction(OSObject *,void *,IOExternalMethodArguments *);
    static IOReturn completeAction(OSObject *,void *,IOExternalMethodArguments *);
public:
    bool initWithTask(task_t,void *,UInt32,OSDictionary *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn clientClose() override {terminate();return kIOReturnSuccess;}
    IOReturn externalMethod(uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *) override;
    IOReturn clientMemoryForType(UInt32,IOOptionBits *,IOMemoryDescriptor **) override;
};
OSDefineMetaClassAndStructors(NativeGOPPresenter,IOService)
OSDefineMetaClassAndStructors(NativeGOPClient,IOUserClient)
IOService *native_gop_presenter_create(void) {return new NativeGOPPresenter;}
bool NativeGOPPresenter::start(IOService *provider) {
    if(!IOService::start(provider))return false;
    PE_Video video={};
    if(PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height ||
       video.v_width>16384 || video.v_height>16384 || video.v_depth!=32 || video.v_rotate ||
       video.v_rowBytes<video.v_width*4 || video.v_rowBytes>UINT64_MAX/video.v_height)return false;
    // The hand-off presenter is attached away from the display subsystem's node (the original display code enumerates that node's children),
    // so the framebuffer memory comes from the node it names instead of its provider.
    mapping=(memorySource?memorySource:provider)->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache);
    if(!mapping || !mapping->getVirtualAddress() || mapping->getPhysicalAddress()!=video.v_baseAddr ||
       mapping->getLength()!=video.v_rowBytes*video.v_height)return false;
    gate=IOLockAlloc();if(!gate)return false;
    unsigned gpu=0;
    PE_parse_boot_argn("fb-gpu",&gpu,sizeof gpu);
    if(gpu==1) {
        if(video.v_baseAddr!=eldenGopBase || video.v_width!=eldenGopWidth ||
           video.v_height!=eldenGopHeight || video.v_rowBytes!=eldenGopStride ||
           mapping->getLength()!=eldenGopVisible) {
            IOLog("ELDEN-GOP-GPU: framebuffer geometry refused\n");
            return false;
        }
        // Keep the visible mode exact. This private descriptor includes the
        // tail of the final page within Elden's reserved splash aperture.
        gpuMapping=IODeviceMemory::withRange(eldenGopBase,eldenGopMapped);
        if(!gpuMapping) return false;
        gpuMode=true;
        IOLog("ELDEN-GOP-GPU: visible=%llu mapped=%llu stride=%llu physical=%llx\n",
              eldenGopVisible,eldenGopMapped,eldenGopStride,eldenGopBase);
    }
    unsigned p3_10=0;
    PE_parse_boot_argn("elden-scanout-10bit",&p3_10,sizeof p3_10);
    mode={NGP_VERSION,p3_10?NGP_XRGB2101010_P3:NGP_BGRX8888,video.v_width,video.v_height,video.v_rowBytes,mapping->getLength()};
    native_gop_physical=mapping->getPhysicalAddress();native_gop_virtual=mapping->getVirtualAddress();
    online=true;native_gop_ready=1;
    if(gpuMode)__atomic_store_n(&gHandoff,this,__ATOMIC_RELEASE);
    registerService();return true;
}
void NativeGOPPresenter::stop(IOService *provider) {
    auto *expected=this;
    (void)__atomic_compare_exchange_n(&gHandoff,&expected,static_cast<NativeGOPPresenter *>(nullptr),false,
                                       __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    if(gate)IOLockLock(gate);online=false;native_gop_ready=0;if(gate){IOLockWakeup(gate,&swap,false);IOLockUnlock(gate);}
    abandonSwap(TASK_NULL,0,kIOReturnAborted,nullptr,true);
    IOService::stop(provider);
}
void NativeGOPPresenter::free() {
    for(auto &target:flipTargets)OSSafeReleaseNULL(target);
    OSSafeReleaseNULL(gpuMapping);OSSafeReleaseNULL(mapping);if(gate){IOLockFree(gate);gate=nullptr;}IOService::free();
}
IOReturn NativeGOPPresenter::transfer(task_t task,const NGPPresent &q,NGPTransfer *result) {
    if(gpuMode)return kIOReturnUnsupported;   // in GPU mode no CPU copy exists, not even on request
    if(!q.address || q.bytes!=mode.bytes || q.width!=mode.width || q.height!=mode.height ||
       q.stride!=mode.stride || q.format!=mode.format || q.address>UINT64_MAX-q.bytes)return kIOReturnBadArgument;
    IOMemoryDescriptor *input=IOMemoryDescriptor::withAddressRange(q.address,q.bytes,kIODirectionIn,task);
    if(!input)return kIOReturnNoMemory;
    IOReturn status=input->prepare(kIODirectionIn);
    if(status==kIOReturnSuccess) {
        IOLockLock(gate);
        if(!online)status=kIOReturnNotReady;
        else if(input->readBytes(0,reinterpret_cast<void *>(mapping->getVirtualAddress()),q.bytes)!=q.bytes)status=kIOReturnUnderrun;
        else {
            __asm__ volatile("dsb oshst" ::: "memory");
            native_gop_transfers=native_gop_transfers+1;result->sequence=native_gop_transfers;
            result->bytes=q.bytes;native_gop_bytes=native_gop_bytes+q.bytes;
        }
        IOLockUnlock(gate);
        IOReturn completion=input->complete(kIODirectionIn);if(status==kIOReturnSuccess)status=completion;
    }
    input->release();if(status!=kIOReturnSuccess)__atomic_fetch_add(&native_gop_failures,1,__ATOMIC_RELAXED);return status;
}
// The display driver offers a finished frame. Accepted only while the privileged GPU client is alive and waiting for work; otherwise the
// display driver keeps its own path (counted by it as a fallback).
bool NativeGOPPresenter::offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,uint32_t format) {
    if(!gpuMode || !memory || !display || !gate)return false;
    IOLockLock(gate);
    bool accepted=online && !legacyBlocked() && gpuClient && !swap.offered;
    if(accepted) {
        memory->retain();
        swap={true,false,++swapSequence,mach_absolute_time(),display,memory,nullptr,stride,width,height,format};
        native_gop_gpu_offers=native_gop_gpu_offers+1;
        IOLockWakeup(gate,&swap,false);
    }
    IOLockUnlock(gate);return accepted;
}
// Sticky once the opted-in waiter takes ownership of scanout.
bool NativeGOPPresenter::flipReady() {
    if(!gate)return false;
    IOLockLock(gate);
    const bool ready=flipEngaged;
    IOLockUnlock(gate);
    return ready;
}

bool NativeGOPPresenter::offerFlip(void *display,IOMemoryDescriptor *memory,uint64_t stride,
                                   uint32_t width,uint32_t height,uint32_t format,uint64_t ticket,uint32_t slot,
                                   bool *ordered) {
    if(!gate || !gpuMode || !display || !memory || !ticket || !ordered)return false;
    IOLockLock(gate);
    const bool accepted=online && flipEngaged && flipGeneration && gpuClient && handoffOwner &&
        slot<flipSlots && !swap.offered;
    if(accepted) {
        memory->retain();
        static_cast<IOService *>(display)->retain();
        swap={true,false,++swapSequence,mach_absolute_time(),display,memory,nullptr,stride,width,height,format};
        swap.flipTicket=ticket;
        swap.flipSlot=slot;
        *ordered=flipOrdered;
        native_gop_gpu_offers=native_gop_gpu_offers+1;
        IOLockWakeup(gate,&swap,false);
    }
    IOLockUnlock(gate);
    return accepted;
}

IOReturn NativeGOPPresenter::flipMode(task_t task,const HandoffScope &scope,NGPFlipMode *out) {
    if(!__atomic_load_n(&native_legacy_retirement_calls,__ATOMIC_RELAXED))return kIOReturnNotReady;
    IOLockLock(gate);
    if(!online || !scope.open()) {IOLockUnlock(gate);return kIOReturnNotOpen;}
    // An existing writable alias from an unscoped legacy caller cannot be revoked here.
    if(legacyUnscopedWriter) {IOLockUnlock(gate);return kIOReturnUnsupported;}
    if(flipPreparing || (handoffOwner && (handoffOwner!=task || handoffConnection!=scope.connection)) ||
       (swap.offered && !flipGeneration)) {
        IOLockUnlock(gate);return kIOReturnBusy;
    }
    if((flipLayoutAttempted && !flipSlots) || (flipEngaged && !flipGeneration)) {
        IOLockUnlock(gate);return kIOReturnUnsupported;
    }
    const bool hadOwner=handoffOwner!=TASK_NULL;
    claim(task,&scope);
    if(!flipGeneration) {
        if(!++generationCounter)++generationCounter;
        flipGeneration=generationCounter;
        flipGrantedMask=0;
        IOLockWakeup(gate,&swap,false);
    }
    const uint64_t generation=flipGeneration;
    if(!flipSlots) {
        flipLayoutAttempted=true;
        flipPreparing=true;
        IOLockUnlock(gate);

        uint64_t addresses[NGP_FLIP_MAX_SLOTS]={};
        IOMemoryDescriptor *targets[NGP_FLIP_MAX_SLOTS]={};
        const unsigned count=elden_scanout_buffer_layout(addresses,NGP_FLIP_MAX_SLOTS);
        bool valid=count>=2 && count<=NGP_FLIP_MAX_SLOTS && addresses[0]==eldenGopBase;
        for(unsigned i=0;valid && i<count;++i) {
            const uint64_t pa=addresses[i];
            valid=pa && !(pa & (eldenGopMapAlign-1)) && pa<=UINT64_C(0x100000000)-eldenGopMapped;
            for(unsigned j=0;valid && j<i;++j)
                valid=pa+eldenGopMapped<=addresses[j] || addresses[j]+eldenGopMapped<=pa;
            if(valid) {
                targets[i]=IODeviceMemory::withRange(pa,eldenGopMapped);
                IOByteCount extent=0;
                valid=targets[i] && targets[i]->getLength()==eldenGopMapped &&
                    targets[i]->getPhysicalSegment(0,&extent,kIOMemoryMapperNone)==pa &&
                    extent==eldenGopMapped;
            }
        }
        if(!valid)for(auto &target:targets)OSSafeReleaseNULL(target);

        IOLockLock(gate);
        flipPreparing=false;
        if(valid && online) {
            for(unsigned i=0;i<count;++i)flipTargets[i]=targets[i];
            flipSlots=count;
        } else if(valid) {
            for(auto &target:targets)OSSafeReleaseNULL(target);
        }
        if(!online || !scope.open() || handoffOwner!=task || handoffConnection!=scope.connection ||
           generation!=flipGeneration) {
            IOLockUnlock(gate);return kIOReturnAborted;
        }
        if(!flipSlots) {
            flipGeneration=0;
            if(!hadOwner) {handoffOwner=TASK_NULL;handoffConnection=nullptr;}
            IOLockUnlock(gate);
            if(!hadOwner)task_deallocate(task);
            return kIOReturnUnsupported;
        }
    }
    out->mode=mode;
    uint32_t qw=0,qh=0,qstride=0;
    if(elden_scanout_qseed_geometry(&qw,&qh,&qstride) && qw<=mode.width && qh<=mode.height &&
       qstride>=qw*4u && uint64_t(qstride)*qh<=mode.bytes) {
        out->mode.width=qw;
        out->mode.height=qh;
        out->mode.stride=qstride;
        out->mode.bytes=uint64_t(qstride)*qh;
        IOLog("ELDEN-GOP-GPU: flip-mode qseed=%ux%u stride=%u bytes=%llu\n",
              qw,qh,qstride,(unsigned long long)out->mode.bytes);
    }
    out->mode.version=NGP_FLIP_VERSION;
    out->generation=generation;
    out->slots=flipSlots;
    IOLockUnlock(gate);
    return kIOReturnSuccess;
}

IOMemoryDescriptor *NativeGOPPresenter::flipMemory(task_t task,const HandoffScope &scope,uint32_t slot) {
    if(!isDisplayCompositor(task))return nullptr;
    auto *p=__atomic_load_n(&gHandoff,__ATOMIC_ACQUIRE);
    if(!p || !p->gpuMode)return nullptr;
    IOLockLock(p->gate);
    IOMemoryDescriptor *memory=nullptr;
    if(p->online && scope.open() && p->handoffOwner==task && p->handoffConnection==scope.connection &&
       p->flipGeneration && slot<p->flipSlots) {
        memory=p->flipTargets[slot];
        memory->retain();
        p->flipGrantedMask|=1u<<slot;
    }
    IOLockUnlock(p->gate);
    return memory;
}

// BO imports may reference a scanout mapping already present in this task. This lookup cannot grant one.
IOMemoryDescriptor *NativeGOPPresenter::lookupMemory(task_t task,uint64_t address,uint64_t bytes,
                                                      uint64_t *mappedAddress,uint64_t *mappedBytes) {
    if(!isDisplayCompositor(task) || !address || !bytes || !mappedAddress || !mappedBytes)
        return nullptr;
    auto *p=__atomic_load_n(&gHandoff,__ATOMIC_ACQUIRE);
    if(!p || !p->gpuMode)return nullptr;
    IOMemoryDescriptor *candidates[NGP_FLIP_MAX_SLOTS]={};
    IOLockLock(p->gate);
    const uint64_t generation=p->flipGeneration;
    if(p->online && generation && p->handoffOwner==task && p->handoffConnection) {
        for(unsigned i=0;i<p->flipSlots;++i)
            if(p->flipGrantedMask&(1u<<i))candidates[i]=p->flipTargets[i];
    } else if(p->online && !p->legacyBlocked())candidates[0]=p->gpuMapping;
    for(auto *memory:candidates)if(memory)memory->retain();
    IOLockUnlock(p->gate);

    IOMemoryDescriptor *matched=nullptr;
    for(auto *&memory:candidates) {
        if(!memory || matched)continue;
        IOMemoryMap *map=memory->createMappingInTask(task,0,kIOMapAnywhere|kIOMapReference,0,0);
        if(!map)continue;
        const uint64_t base=map->getAddress(), length=map->getLength();
        map->release();
        if(base && address>=base && address-base<length && bytes<=length-(address-base)) {
            IOLockLock(p->gate);
            const bool current=p->online && (generation?
                p->flipGeneration==generation && p->handoffOwner==task:!p->legacyBlocked());
            IOLockUnlock(p->gate);
            if(current) {
                matched=memory;memory=nullptr;
                *mappedAddress=base;*mappedBytes=length;
            }
        }
    }
    for(auto &memory:candidates)OSSafeReleaseNULL(memory);
    return matched;
}

IOReturn NativeGOPPresenter::waitSwap(task_t task,uint64_t timeoutMs,NGPSwap *out,
                                     const HandoffScope *scope,NGPFlipSwap *flip,bool ordered) {
    if(!gpuMode)return kIOReturnUnsupported;
    if(timeoutMs>1000)timeoutMs=1000;
    uint64_t deadline;clock_interval_to_deadline((uint32_t)timeoutMs,kMillisecondScale,&deadline);
    const uint64_t began=mach_absolute_time();
    native_gop_wait_stats[0]=native_gop_wait_stats[0]+1;native_gop_wait_stats[2]=timeoutMs;
    IOLockLock(gate);
    if(!online || (scope && !scope->open()) ||
       (flip ? !scopeMatches(task,scope) : legacyBlocked() || (handoffOwner && !scopeMatches(task,scope)))) {
        IOLockUnlock(gate);
        return kIOReturnNotOpen;
    }
    if(flip) {
        if(flipPreparing || flipSlots<2 || flipGrantedMask!=(1u<<flipSlots)-1u) {
            IOLockUnlock(gate);
            return kIOReturnNotReady;
        }
        if(flipEngaged && flipOrdered!=ordered) {
            IOLockUnlock(gate);
            return kIOReturnBadArgument;
        }
        flipOrdered=ordered;
        flipEngaged=true;
    }
    claim(task,scope);
    gpuClient=true;
    while(online && scopeMatches(task,scope) && (!swap.offered || swap.delivered)) {
        const wait_result_t woke=IOLockSleepDeadline(gate,&swap,deadline,THREAD_ABORTSAFE);
        if(woke!=THREAD_AWAKENED) {
            const uint64_t state=(uint64_t)swap.offered<<32|(uint64_t)swap.delivered<<33|(uint64_t)online<<34|timeoutMs<<40;
            IOLockUnlock(gate);
            uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-began,&ns);
            const unsigned reason=woke==THREAD_TIMED_OUT?0:woke==THREAD_INTERRUPTED?1:2;
            native_gop_wait_reasons[reason]=native_gop_wait_reasons[reason]+1;
            if(ns>=100000000ull) {
                uint64_t end=0;absolutetime_to_nanoseconds(mach_absolute_time(),&end);
                const uint32_t n=native_gop_wait_ring_count;volatile uint64_t *at=native_gop_wait_ring[n&63];
                at[0]=end/1000;at[1]=ns|(uint64_t)reason<<56;at[2]=state|(uint32_t)proc_selfpid();
                native_gop_wait_ring_count=n+1;
            }
            native_gop_wait_stats[1]=native_gop_wait_stats[1]+1;native_gop_wait_stats[3]=ns;
            if(!native_gop_wait_stats[4] || ns<native_gop_wait_stats[4])native_gop_wait_stats[4]=ns;
            if(ns>native_gop_wait_stats[5])native_gop_wait_stats[5]=ns;
            native_gop_wait_stats[6]=native_gop_wait_stats[6]+ns;
            return kIOReturnTimeout;
        }
    }
    if(!online || !scopeMatches(task,scope)) {IOLockUnlock(gate);return kIOReturnNotReady;}
    native_gop_wait_reasons[3]=native_gop_wait_reasons[3]+1;
    swap.delivered=true;
    IOMemoryDescriptor *memory=swap.memory;memory->retain();
    const uint64_t sequence=swap.sequence,stride=swap.stride;const uint32_t width=swap.width,height=swap.height,format=swap.format;
    IOMemoryMap *map=nullptr;uint32_t id=0;
    for(Kept &k:kept)if(k.map && k.memory==memory && k.task==task && k.map->getLength()==memory->getLength()) {
        map=k.map;map->retain();id=k.id;k.used=++keptUse;break;
    }
    IOLockUnlock(gate);
    // The frame's pages go into the client's task here, writable like any import (the GPU maps them for reading; the kernel pins and maintains them).
    if(!map) {
        map=memory->createMappingInTask(task,0,kIOMapAnywhere);
        if(map && map->getVirtualAddress()) {
            IOLockLock(gate);
            Kept old={};
            if(online && scopeMatches(task,scope) && swap.offered && swap.sequence==sequence) {
                Kept *victim=&kept[0];
                for(Kept &k:kept) {if(!k.map) {victim=&k;break;} if(k.used<victim->used)victim=&k;}
                old=*victim;
                memory->retain();map->retain();task_reference(task);
                id=++keptId;if(!id)id=++keptId;
                *victim={memory,map,task,id,++keptUse};
            }
            IOLockUnlock(gate);
            OSSafeReleaseNULL(old.map);OSSafeReleaseNULL(old.memory);if(old.task)task_deallocate(old.task);
        }
    }
    memory->release();
    IOLockLock(gate);
    if(!online || !scopeMatches(task,scope) || !swap.offered || swap.sequence!=sequence) {
        IOLockUnlock(gate);OSSafeReleaseNULL(map);return kIOReturnAborted;
    }
    if(!map || !map->getVirtualAddress()) {
        IOLockUnlock(gate);OSSafeReleaseNULL(map);
        __atomic_fetch_add(&native_gop_gpu_failures,1,__ATOMIC_RELAXED);
        abandonSwap(task,sequence,kIOReturnNoMemory,scope);
        return kIOReturnNoMemory;
    }
    swap.map=map;
    out->sequence=sequence;out->address=map->getVirtualAddress();out->bytes=map->getLength();out->stride=stride;
    out->width=width;out->height=height;out->format=format;out->reserved=id;
    if(flip) {
        flip->generation=scope->generation;
        flip->slot=swap.flipSlot;
        swap.flipIssued=true;
    }
    IOLockUnlock(gate);return kIOReturnSuccess;
}
IOReturn NativeGOPPresenter::queueFlip(task_t task,uint64_t sequence,const HandoffScope &scope,uint32_t slot) {
    IOLockLock(gate);
    if(!flipOrdered || !swap.flipTicket || swap.flipQueued || !deliveredSwapMatches(task,sequence,&scope,slot)) {
        IOLockUnlock(gate);
        return kIOReturnBadArgument;
    }
    auto *display=static_cast<IOService *>(swap.display);
    const uint64_t ticket=swap.flipTicket;
    display->retain();
    swap.flipQueued=true;
    IOLockUnlock(gate);
    native_legacy_gpu_queued_flip(display,ticket,slot);
    display->release();
    return kIOReturnSuccess;
}

IOReturn NativeGOPPresenter::completeSwap(task_t task,uint64_t sequence,int status,
                                         const HandoffScope *scope,uint32_t slot,const NGPFlipTimedComplete *timed,
                                         const NGPFlipGpuTimingComplete *gpuTimed) {
    IOLockLock(gate);
    if(!deliveredSwapMatches(task,sequence,scope,slot)) {
        IOLockUnlock(gate);return kIOReturnBadArgument;
    }
    auto done=swap;swap={};
    IOLockUnlock(gate);
    OSSafeReleaseNULL(done.map);done.memory->release();
    uint64_t count;
    if(status)count=__atomic_add_fetch(&native_gop_gpu_failures,1,__ATOMIC_RELAXED);
    else count=__atomic_add_fetch(&native_gop_gpu_completions,1,__ATOMIC_RELAXED);
    if(count<=16 || count%120==0) {
        uint64_t ns=0;
        absolutetime_to_nanoseconds(mach_absolute_time()-done.offeredAt,&ns);
        IOLog("ELDEN-GOP-GPU: complete sequence=%llu status=%08x format=%u us=%llu count=%llu\n",
              sequence,(unsigned)status,done.format,ns/1000,count);
    }
    if(done.flipTicket) {
        if(gpuTimed)elden_scanout_gpu_timed_complete(done.flipTicket,done.flipSlot,gpuTimed);
        else if(timed)elden_scanout_timed_complete(done.flipTicket,done.flipSlot,timed);
        native_legacy_gpu_complete_flip(done.display,done.flipTicket,done.flipSlot,status,status!=0);
        static_cast<IOService *>(done.display)->release();
    } else native_legacy_gpu_complete(done.display,status);
    return kIOReturnSuccess;
}
// The client went away with a frame outstanding: the display driver is told it failed, so it can use its own path instead of waiting forever.
// The kept mappings go with the client (its task's mappings, the surfaces they hold).
void NativeGOPPresenter::abandonSwap(task_t task,uint64_t sequence,int status,
                                         const HandoffScope *scope,bool providerStopping) {
    if(!gate)return;
    Kept all[kKept];
    IOLockLock(gate);
    if((task && handoffOwner!=task) || (scope && (handoffConnection!=scope->connection ||
       (scope->generation && flipGeneration!=scope->generation))) ||
       (!scope && !providerStopping && legacyBlocked()) || (sequence && (!swap.offered || swap.sequence!=sequence))) {
        IOLockUnlock(gate);return;
    }
    gpuClient=false;
    task_t previous=handoffOwner;handoffOwner=TASK_NULL;handoffConnection=nullptr;
    flipGeneration=0;flipGrantedMask=0;
    auto done=swap;swap={};
    for(unsigned i=0;i<kKept;++i){all[i]=kept[i];kept[i]={};}
    IOLockWakeup(gate,&swap,false);
    IOLockUnlock(gate);
    for(Kept &k:all){OSSafeReleaseNULL(k.map);OSSafeReleaseNULL(k.memory);if(k.task)task_deallocate(k.task);}
    if(previous)task_deallocate(previous);
    if(!done.offered)return;
    OSSafeReleaseNULL(done.map);if(done.memory)done.memory->release();
    const uint64_t count=__atomic_add_fetch(&native_gop_gpu_abandoned,1,__ATOMIC_RELAXED);
    if(count<=16)
        IOLog("ELDEN-GOP-GPU: abandoned sequence=%llu status=%08x\n",done.sequence,(unsigned)status);
    if(done.flipTicket) {
        native_legacy_gpu_complete_flip(done.display,done.flipTicket,done.flipSlot,status,done.flipIssued);
        static_cast<IOService *>(done.display)->release();
    } else native_legacy_gpu_complete(done.display,status);
}
extern "C" void native_gop_presenter_set_source(IOService *presenter,IOService *nub) {
    if(NativeGOPPresenter *p=OSDynamicCast(NativeGOPPresenter,presenter))p->setMemorySource(nub);
}
extern "C" bool native_gop_gpu_offer(IOService *presenter,void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,uint32_t format) {
    NativeGOPPresenter *p=OSDynamicCast(NativeGOPPresenter,presenter);
    return p && p->offer(display,memory,stride,width,height,format);
}
// Entry points for the GPU client that reaches the hand-off through an already admitted connection (the Adreno accelerator's user client, which
// the original sandbox profiles allow where they do not allow this service): op 0 mode, 2 wait for a frame, 3 complete it (the NGP_METHOD_*
// numbers). Same checks as the service's own methods; sizes are the wire records'.
IOReturn NativeGOPPresenter::handoffCall(uint32_t op,task_t task,const void *in,size_t inSize,void *out,
                                         size_t outSize,const HandoffScope *scope) {
    if(!isDisplayCompositor(task) || (scope && !scope->open()))
        return kIOReturnNotPermitted;
    promoteActiveCompositor(task);
    NativeGOPPresenter *p=__atomic_load_n(&gHandoff,__ATOMIC_ACQUIRE);
    if(!p || !p->gpuMode)return kIOReturnNotReady;
    switch(op) {
    case NGP_METHOD_MODE:
        if(inSize || !out || outSize!=sizeof(NGPMode))return kIOReturnBadArgument;
        IOLockLock(p->gate);
        if(!p->online || p->legacyBlocked() || (scope && !scope->open())) {
            IOLockUnlock(p->gate);return kIOReturnNotReady;
        }
        memcpy(out,&p->mode,sizeof(NGPMode));
        IOLockUnlock(p->gate);return kIOReturnSuccess;
    case NGP_METHOD_WAIT_SWAP: {
        if(!in || inSize!=sizeof(NGPWait) || !out || outSize!=sizeof(NGPSwap))return kIOReturnBadArgument;
        NGPWait q={};NGPSwap swap={};memcpy(&q,in,sizeof(q));
        IOReturn status=p->waitSwap(task,q.timeout_ms,&swap,scope);
        if(status==kIOReturnSuccess)memcpy(out,&swap,sizeof(swap));return status;
    }
    case NGP_METHOD_COMPLETE_SWAP: {
        if(!in || inSize!=sizeof(NGPComplete) || outSize)return kIOReturnBadArgument;
        NGPComplete q={};memcpy(&q,in,sizeof(q));
        return p->completeSwap(task,q.sequence,(int)q.status,scope);
    }
    case NGP_METHOD_FLIP_MODE: {
        if(!scope)return kIOReturnUnsupported;
        if(inSize || !out || outSize!=sizeof(NGPFlipMode))return kIOReturnBadArgument;
        NGPFlipMode reply={};
        IOReturn status=p->flipMode(task,*scope,&reply);
        if(!status)memcpy(out,&reply,sizeof(reply));
        return status;
    }
    case NGP_METHOD_WAIT_FLIP:
    case NGP_METHOD_WAIT_ORDERED_FLIP: {
        if(!scope)return kIOReturnUnsupported;
        if(!in || inSize!=sizeof(NGPFlipWait) || !out || outSize!=sizeof(NGPFlipSwap))
            return kIOReturnBadArgument;
        NGPFlipWait q={};memcpy(&q,in,sizeof(q));
        if(!q.generation)return kIOReturnBadArgument;
        HandoffScope request=*scope;request.generation=q.generation;
        NGPFlipSwap reply={};
        IOReturn status=p->waitSwap(task,q.timeout_ms,&reply.frame,&request,&reply,op==NGP_METHOD_WAIT_ORDERED_FLIP);
        if(!status)memcpy(out,&reply,sizeof(reply));
        return status;
    }
    case NGP_METHOD_QUEUED_FLIP: {
        if(!scope)return kIOReturnNotPermitted;
        if(!in || inSize!=sizeof(NGPFlipQueued) || outSize)return kIOReturnBadArgument;
        NGPFlipQueued q={};memcpy(&q,in,sizeof(q));
        if(!q.generation || q.reserved)return kIOReturnBadArgument;
        HandoffScope request=*scope;request.generation=q.generation;
        return p->queueFlip(task,q.sequence,request,q.slot);
    }
    case NGP_METHOD_COMPLETE_FLIP: {
        if(!scope)return kIOReturnNotPermitted;
        const bool hasGpuTiming=inSize==sizeof(NGPFlipGpuTimingComplete);
        const bool hasTiming=inSize==sizeof(NGPFlipTimedComplete);
        if(!in || (!hasGpuTiming && !hasTiming && inSize!=sizeof(NGPFlipComplete)) || outSize)
            return kIOReturnBadArgument;
        NGPFlipGpuTimingComplete completion={};memcpy(&completion,in,inSize);
        const auto &q=completion.timed.complete;
        if(!q.generation || q.reserved || q.frame.reserved)return kIOReturnBadArgument;
        HandoffScope request=*scope;request.generation=q.generation;
        return p->completeSwap(task,q.frame.sequence,(int)q.frame.status,&request,q.slot,
                               hasTiming?&completion.timed:nullptr,hasGpuTiming?&completion:nullptr);
    }
    default:return kIOReturnUnsupported;
    }
}
// The scanout as a writable, retained descriptor (GPU mode only); the caller maps it into its task.
IOMemoryDescriptor *NativeGOPPresenter::handoffMemory(task_t task,const HandoffScope *scope) {
    if(!isDisplayCompositor(task?task:current_task()))return nullptr;
    NativeGOPPresenter *p=__atomic_load_n(&gHandoff,__ATOMIC_ACQUIRE);
    if(!p || !p->gpuMode)return nullptr;
    IOLockLock(p->gate);
    IOMemoryDescriptor *memory=nullptr;
    if(p->online && !p->legacyBlocked() &&
       (!scope || (task && task==current_task() && scope->open() &&
                   (!p->handoffOwner || p->scopeMatches(task,scope))))) {
        memory=p->gpuMapping;
        if(memory) {
            if(scope)p->claim(task,scope);
            else p->legacyUnscopedWriter=true;
            memory->retain();
        }
    }
    IOLockUnlock(p->gate);
    return memory;
}
void NativeGOPPresenter::handoffClosed(task_t task,const HandoffScope *scope) {
    if(!task)return;
    if(auto *p=__atomic_load_n(&gHandoff,__ATOMIC_ACQUIRE))p->abandonSwap(task,0,kIOReturnAborted,scope);
}
extern "C" IOReturn native_gop_handoff_call(uint32_t op,task_t task,const void *in,size_t inSize,void *out,size_t outSize) {
    return NativeGOPPresenter::handoffCall(op,task,in,inSize,out,outSize);
}
extern "C" IOMemoryDescriptor *native_gop_handoff_memory(void) {return NativeGOPPresenter::handoffMemory();}
extern "C" void native_gop_handoff_closed(task_t task) {NativeGOPPresenter::handoffClosed(task);}
extern "C" IOReturn native_gop_scoped_handoff_call(uint32_t op,task_t task,const void *connection,
                                                   const bool *closing,const void *in,size_t inSize,
                                                   void *out,size_t outSize) {
    const HandoffScope scope={connection,closing,0};
    return NativeGOPPresenter::handoffCall(op,task,in,inSize,out,outSize,&scope);
}
extern "C" IOMemoryDescriptor *native_gop_scoped_handoff_memory(task_t task,const void *connection,
                                                               const bool *closing) {
    const HandoffScope scope={connection,closing,0};
    return NativeGOPPresenter::handoffMemory(task,&scope);
}
extern "C" IOMemoryDescriptor *native_gop_flip_handoff_memory(task_t task,const void *connection,
                                                             const bool *closing,uint32_t slot) {
    return NativeGOPPresenter::flipMemory(task,{connection,closing,0},slot);
}
extern "C" IOMemoryDescriptor *native_gop_lookup_handoff_memory(task_t task,uint64_t address,uint64_t bytes,
                                                               uint64_t *mappedAddress,uint64_t *mappedBytes) {
    return NativeGOPPresenter::lookupMemory(task,address,bytes,mappedAddress,mappedBytes);
}
extern "C" void native_gop_scoped_handoff_closed(task_t task,const void *connection) {
    const HandoffScope scope={connection,nullptr,0};
    NativeGOPPresenter::handoffClosed(task,&scope);
}
extern "C" bool native_gop_gpu_flip_ready(IOService *presenter) {
    auto *p=OSDynamicCast(NativeGOPPresenter,presenter);
    return p && p->flipReady();
}
extern "C" bool native_gop_gpu_offer_flip(IOService *presenter,void *display,IOMemoryDescriptor *memory,
                                         uint64_t stride,uint32_t width,uint32_t height,uint32_t format,
                                         uint64_t ticket,uint32_t slot,bool *ordered) {
    auto *p=OSDynamicCast(NativeGOPPresenter,presenter);
    return p && p->offerFlip(display,memory,stride,width,height,format,ticket,slot,ordered);
}
IOReturn NativeGOPPresenter::newUserClient(task_t task,void *security,UInt32 type,OSDictionary *properties,IOUserClient **out) {
    if(!out || type)return kIOReturnBadArgument;
    *out=nullptr;
    // GPU access uses the accelerator's scoped handoff connection.
    if(gpuMode)return kIOReturnUnsupported;
    NativeGOPClient *client=new NativeGOPClient;if(!client)return kIOReturnNoMemory;
    bool attached=false;
    if(!client->initWithTask(task,security,type,properties) || !(attached=client->attach(this)) || !client->start(this)) {
        if(attached)client->detach(this);client->release();return kIOReturnNotOpen;
    }
    *out=client;return kIOReturnSuccess;
}
bool NativeGOPClient::initWithTask(task_t ownerTask,void *security,UInt32 type,OSDictionary *properties) {
    if(!ownerTask || type || clientHasPrivilege(security,kIOClientPrivilegeAdministrator)!=kIOReturnSuccess ||
       !IOUserClient::initWithTask(ownerTask,security,type,properties))return false;
    task=ownerTask;task_reference(task);return true;
}
bool NativeGOPClient::start(IOService *provider) {
    controller=OSDynamicCast(NativeGOPPresenter,provider);
    if(!controller || !IOUserClient::start(provider))return false;
    opened=controller->open(this);return opened;
}
void NativeGOPClient::stop(IOService *provider) {
    if(opened){if(controller)controller->abandonSwap();controller->close(this);opened=false;}controller=nullptr;IOUserClient::stop(provider);
}
void NativeGOPClient::free() {if(task){task_deallocate(task);task=TASK_NULL;}IOUserClient::free();}
IOReturn NativeGOPClient::modeAction(OSObject *target,void *,IOExternalMethodArguments *a) {
    NativeGOPClient *client=OSDynamicCast(NativeGOPClient,target);
    if(!client || !client->opened || !client->controller)return kIOReturnNotOpen;
    if(a->structureOutputDescriptor || !a->structureOutput)return kIOReturnUnsupported;
    memcpy(a->structureOutput,&client->controller->mode,sizeof(NGPMode));return kIOReturnSuccess;
}
IOReturn NativeGOPClient::presentAction(OSObject *target,void *,IOExternalMethodArguments *a) {
    NativeGOPClient *client=OSDynamicCast(NativeGOPClient,target);
    if(!client || !client->opened || !client->controller)return kIOReturnNotOpen;
    if(a->structureInputDescriptor || a->structureOutputDescriptor || !a->structureInput || !a->structureOutput)return kIOReturnUnsupported;
    NGPPresent q={};NGPTransfer result={};memcpy(&q,a->structureInput,sizeof(q));
    IOReturn status=client->controller->transfer(client->task,q,&result);
    if(status==kIOReturnSuccess)memcpy(a->structureOutput,&result,sizeof(result));return status;
}
IOReturn NativeGOPClient::waitAction(OSObject *target,void *,IOExternalMethodArguments *a) {
    NativeGOPClient *client=OSDynamicCast(NativeGOPClient,target);
    if(!client || !client->opened || !client->controller)return kIOReturnNotOpen;
    if(a->structureInputDescriptor || a->structureOutputDescriptor || !a->structureInput || !a->structureOutput)return kIOReturnUnsupported;
    NGPWait q={};NGPSwap swap={};memcpy(&q,a->structureInput,sizeof(q));
    IOReturn status=client->controller->waitSwap(client->task,q.timeout_ms,&swap);
    if(status==kIOReturnSuccess)memcpy(a->structureOutput,&swap,sizeof(swap));return status;
}
IOReturn NativeGOPClient::completeAction(OSObject *target,void *,IOExternalMethodArguments *a) {
    NativeGOPClient *client=OSDynamicCast(NativeGOPClient,target);
    if(!client || !client->opened || !client->controller)return kIOReturnNotOpen;
    if(a->structureInputDescriptor || a->structureOutputDescriptor || !a->structureInput)return kIOReturnUnsupported;
    NGPComplete q={};memcpy(&q,a->structureInput,sizeof(q));
    return client->controller->completeSwap(client->task,q.sequence,(int)q.status);
}
IOReturn NativeGOPClient::externalMethod(uint32_t selector,IOExternalMethodArguments *a,IOExternalMethodDispatch *,OSObject *,void *) {
    static const IOExternalMethodDispatch methods[]={{modeAction,0,0,0,sizeof(NGPMode)},
                                                    {presentAction,0,sizeof(NGPPresent),0,sizeof(NGPTransfer)},
                                                    {waitAction,0,sizeof(NGPWait),0,sizeof(NGPSwap)},
                                                    {completeAction,0,sizeof(NGPComplete),0,0}};
    if(selector>=4)return kIOReturnUnsupported;
    return IOUserClient::externalMethod(selector,a,const_cast<IOExternalMethodDispatch *>(methods+selector),this,nullptr);
}
IOReturn NativeGOPClient::clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory) {
    if(type>NGP_MEMORY_SCANOUT_RW || !options || !memory)return kIOReturnBadArgument;
    *memory=nullptr;
    if(!opened || !controller)return kIOReturnNotReady;
    const bool writable=type==NGP_MEMORY_SCANOUT_RW;
    IOLockLock(controller->gate);
    IOReturn status=kIOReturnSuccess;
    if(!controller->online || (writable && controller->legacyBlocked()))status=kIOReturnNotReady;
    else if(writable && !controller->gpuMode)status=kIOReturnUnsupported;
    else {
        *memory=controller->mapping->getMemoryDescriptor();
        if(!*memory)status=kIOReturnNoMemory;
        else {
            (*memory)->retain();
            if(writable)controller->legacyUnscopedWriter=true;
            else *options|=kIOMapReadOnly;
        }
    }
    IOLockUnlock(controller->gate);
    return status;
}

/* SPDX-License-Identifier: MIT */
/* The A830 orchestrator (ARCHITECTURE 3.4, IMPLEMENTATION_PLAN M0-M13): S0..S10 on the device object g830, every failure
 * recorded as stage, step, reason, IOReturn and the register touched, no retry but the GMU cold boot of S5, nothing published
 * unless every stage before S9 succeeded. It also binds the operations the power state machine (A830PowerState) and the
 * recovery (A830Recovery) run later: the same stage bodies, re-entered without the once-per-boot parts. The bring-up
 * profile (A830Profile.h) is set in S0; what it changes here is listed in Adreno830Start.h. */
#include "Adreno830Start.h"
#include "Adreno830Status.h"
#include "A830Profile.h"
#include "A830Regs.h"
#include "A830Votes.h"
#include "A830Smmu.h"
#include "A830GmuFirmware.h"
#include "A830Gmu.h"
#include "A830Hfi.h"
#include "A830Cp.h"
#include "A830Zap.h"
extern "C" const A830ZapMemoryOps *EldenAdreno830MetalZapMemory(void);
#include "A830Irq.h"
#include "A830Fence.h"
#include "A830SelfTest.h"
#include "A830PowerState.h"
#include "A830Recovery.h"
#include "A830Dcvs.h"
#include "A830Preempt.h"
#include "A830Trace.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoFirmware.h"
#include "NativeAdrenoGmuContext.h"
#include "NativeAdrenoGmuMemory.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoPublish.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoStatus.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoTimer.h"
#include "NativeAdrenoUserClient.h"
#include "AdrenoPM4.h"
#include "Sm8750AossQmp.h"
#include "Sm8750Llcc.h"
#include "Sm8750Tsens.h"
#include <string.h>
#ifdef ADRENO830_HOST_TEST
#include <new>
#endif

#ifndef ADRENO830_HOST_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/debug.h>
#include <pexpert/pexpert.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
#endif

/* An A830Irq window the bring-up trace forwards to (A830Trace.h): the window as bound, and its id for the lines. */
struct A830TraceMmio {A830Mmio raw;unsigned window;};

/* ===== The device object (ARCHITECTURE 2.3) ======================================================================== */
struct Adreno830Device {
    const Adreno830Board *board;
    Adreno830Mmio win[A830WinCount];
    Adreno830Failure failure;
    uint64_t started_us;
    bool started,running;
    /* S0 */
    Sm8750RpmhResources rpmh;
    Sm8750SocInfo soc;
    uint32_t speed_bin;                 /* A830VotesNoFuse when the fuse read failed */
    Sm8750GpuLevelTable levels;
    uint8_t perf_level,max_level;       /* clamped to [1, levels.count] (max_level 0 stays 0) */
    bool acd_enabled;                   /* re-evaluated after speed-bin OPP clamping */
    A830VoteTables votes;
    A830GmuBlocks gmu_blocks;
    /* S1/S2 */
    Sm8750RpmhIo cmd_db_io,drv2_io;
    Sm8750RpmhHost host;
    Sm8750GpuPowerIo power_io;
    Sm8750GpuPowerTrace power;
    Sm8750AossQmpIo qmp_msgram,qmp_ipcc;
    Sm8750AossQmp qmp;
    bool acd_ready,acd_running;         /* P3: the AOP was told ACD is on (QMP val 1) / the GMU acknowledged the ACD table */
    Sm8750ScmOps scm_ops;
    Sm8750Scm scm;
    void *scm_mutex;
    /* S3 */
    A830SmmuMmio smmu_mmio;
    ArmSmmu4KIo smmu_io;
    ArmSmmu4KIo smmu_raw;               /* pagani-gpu-trace: the io A830SmmuBindMmio bound, which smmu_io forwards to */
    A830Smmu smmu;
    void *smmu_fault_call;
    uint32_t fault_lines[2];            /* the bottom half's: A830SmmuFaultLine this boot, [1] the GPU's bank, [0] the others */
    bool smmu_claimed;
    NativeAdrenoGmuMemory gmu_memory;
    NativeAdrenoGmuContext gmu_context;
    NativeAdrenoGpuContext gpu_context;
    NativeAdrenoGpuBuffer buffers[GpuBufferCount];
    NativeAdrenoGmuContextReport gmu_report,gpu_report;
    /* S4/S5 */
    A830GmuMmio gmu_mmio;
    A830GmuIo gmu_io;
    A830GmuIo gmu_raw;                  /* pagani-gpu-trace: the io A830GmuBindMmio bound, which gmu_io forwards to */
    A830GmuOs gmu_os;
    A830GmuIrqOps gmu_irq_ops;
    A830GmuHooks gmu_hooks;
    A830GmuGxVoter gx_voter;
    A830CxMisc cx_timer;
    A830Gmu gmu;
    A830HfiIo hfi_io;
    A830Hfi hfi;
    void *hfi_mutex;
    bool gmu_bound,hfi_initialized,floor_done;
    uint8_t level,bus;                  /* the M9 vote of S5 */
    /* S6/S7 */
    NativeAdrenoRingIo ring_io;
    NativeAdrenoRingCache ring_cache;
    NativeAdrenoRingClock clock;
    NativeAdrenoRing ring;
    NativeAdrenoRing ring1;
    A830Preempt preempt;
    A830CpIo cp_io;
    A830CpSmmu cp_smmu;
    A830Cp cp;
    void *mmio_mutex;
    Sm8750LlccIo llcc_io;
    Sm8750Llcc llcc;
    uint32_t llcc_scid;
    A830Zap zap;
    /* S8 */
    A830Irq irq;
    A830TraceMmio irq_windows[3];       /* pagani-gpu-trace: the GPU, GMU and CX_MISC windows A830Irq gets, as bound */
    A830Fence fence;
    NativeAdrenoTimeIo time_io;
    NativeAdrenoTimer timer;
    NativeAdrenoMemory probe[3];
    A830SelfTestReport selftest;
    /* S9 */
    NativeAdrenoSubmit submit;
    NativeAdrenoAbiDeviceInfo info;
    Adreno830MetalReport metal;
    bool published;
    /* S10 */
    A830PowerIo power_win;
    A830PowerEnv power_env;
    A830PowerOps power_ops;
    A830RecoveryOps recovery_ops;
    A830PowerState power_state;
    A830Recovery recovery;
    A830Dcvs dcvs;
    Sm8750TsensIo tsens_io;
    void *power_mutex;
    void *oob_mutex;
    char power_event;
    bool power_bound;
};

extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_aoss_qmp_owner;
extern volatile uint32_t elden_a830_pwr_mask;
extern volatile uint32_t elden_a830_pwr_ifpc_fail;
extern volatile uint32_t elden_a830_pwr_slumber_fail;
}
namespace {
struct Adreno830PlacementTag {};
}
inline void *operator new(size_t, Adreno830PlacementTag, void *p) noexcept {return p;}
namespace {
/* Heap-allocated on first use so the 75 KiB device state does not live in the fixed kernel __DATA segment. */
Adreno830Device *g830Ptr;
Adreno830Device *ensureG830()
{
    Adreno830Device *p=__atomic_load_n(&g830Ptr,__ATOMIC_ACQUIRE);
    if(p)return p;
#ifdef ADRENO830_HOST_TEST
    void *raw=::operator new(sizeof(Adreno830Device));
    if(raw)memset(raw,0,sizeof(Adreno830Device));
#else
    void *raw=IOMallocZero(sizeof(Adreno830Device));
#endif
    if(!raw)return nullptr;
    Adreno830Device *made=new (Adreno830PlacementTag{},raw) Adreno830Device();
    Adreno830Device *expected=nullptr;
    if(!__atomic_compare_exchange_n(&g830Ptr,&expected,made,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        made->~Adreno830Device();
#ifdef ADRENO830_HOST_TEST
        ::operator delete(raw);
#else
        IOFree(raw,sizeof(Adreno830Device));
#endif
        return expected;
    }
    return made;
}
#define g830 (*g830Ptr)
/* The cmd-db snapshot: 128 KiB, heap-allocated on S0 (never a stack object: XNU stacks are 16 KiB; keeps __DATA compact). */
Sm8750CmdDb *cmdDbSnapshot;

/* ===== Kernel services ============================================================================================== */
#ifndef ADRENO830_HOST_TEST
extern "C" kmod_info_t g_kernel_kmod_info;
/* NativeAdrenoAccelerator.cpp's class initializer, moved out of __mod_init_func by scripts/build-adreno830.py: it may run only
 * after IOGPUFamily is loaded (ARCHITECTURE 3.3, 7.1.2). */
extern "C" void native_adreno_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");

uint64_t kNowUs()
{
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000;
}
void kDelayUs(uint32_t us) {IODelay(us);}
void kSleepUs(uint32_t us)
{
    if(us>=1000)IOSleep(us/1000);
    if(us%1000)IODelay(us%1000);
}
struct KernelMap {volatile void *va;IOMemoryMap *map;};
KernelMap kernelMaps[48];
volatile void *kMap(uint64_t phys,uint64_t bytes,uint32_t mode)
{
    IODeviceMemory *memory=IODeviceMemory::withRange(phys,bytes);
    if(!memory)return nullptr;
    IOMemoryMap *map=memory->map(kIOMapAnywhere|(mode==Adreno830MapWriteCombined?kIOMapWriteCombineCache:kIOMapInhibitCache));
    memory->release();
    if(!map)return nullptr;
    volatile void *va=reinterpret_cast<volatile void *>(map->getVirtualAddress());
    for(auto &slot:kernelMaps)
        if(!slot.map) {slot={va,map};return va;}
    map->release();   /* more windows than slots: refuse rather than lose track of a mapping */
    return nullptr;
}
void kUnmap(volatile void *va,uint64_t)
{
    for(auto &slot:kernelMaps)
        if(slot.map && slot.va==va) {slot.map->release();slot={};return;}
}
void *kMutexAlloc() {return IOLockAlloc();}
void kMutexLock(void *mutex) {IOLockLock(static_cast<IOLock *>(mutex));}
void kMutexUnlock(void *mutex) {IOLockUnlock(static_cast<IOLock *>(mutex));}
void kWait(const void *event,uint32_t timeout_us)
{
    if(assert_wait_timeout(event_t(const_cast<void *>(event)),THREAD_UNINT,timeout_us,NSEC_PER_USEC)==THREAD_WAITING)
        thread_block(THREAD_CONTINUE_NULL);
}
void kWake(const void *event) {thread_wakeup(event_t(const_cast<void *>(event)));}
struct KernelBody {void (*body)(void *);void *argument;};
KernelBody kernelBodies[4];
void kThreadEntry(void *parameter,wait_result_t)
{
    KernelBody *slot=static_cast<KernelBody *>(parameter);
    slot->body(slot->argument);
}
IOReturn kThreadStart(void (*body)(void *),void *argument)
{
    for(auto &slot:kernelBodies)
        if(!slot.body) {
            slot={body,argument};
            thread_t thread=nullptr;
            if(kernel_thread_start(kThreadEntry,&slot,&thread)!=KERN_SUCCESS) {slot={};return kIOReturnNoResources;}
            thread_deallocate(thread);
            return kIOReturnSuccess;
        }
    return kIOReturnNoResources;
}
KernelBody kernelCalls[8];
void kCallEntry(thread_call_param_t param0,thread_call_param_t)
{
    KernelBody *slot=static_cast<KernelBody *>(param0);
    slot->body(slot->argument);
}
void *kCallAllocate(void (*function)(void *),void *argument)
{
    for(auto &slot:kernelCalls)
        if(!slot.body) {
            slot={function,argument};
            thread_call_t call=thread_call_allocate_with_options(kCallEntry,&slot,THREAD_CALL_PRIORITY_KERNEL_HIGH,
                                                                 THREAD_CALL_OPTIONS_ONCE);
            if(!call)slot={};
            return call;
        }
    return nullptr;
}
void kCallEnter(void *call) {if(call)thread_call_enter(static_cast<thread_call_t>(call));}
uint64_t kCounter() {return mach_absolute_time();}
uintptr_t kIrqDisable() {return uintptr_t(ml_set_interrupts_enabled(FALSE));}
void kIrqRestore(uintptr_t state) {ml_set_interrupts_enabled(boolean_t(state));}

/* publishMetal (ARCHITECTURE 3.3, sheng GpuPowerProbe publishMetal): prepare stops before anything is attached. */
extern "C" uint32_t elden_metal_flags(void);
IOService *metalAccelerator;
IOReturn kMetalPrepare(Adreno830MetalReport *report)
{
    *report={};
    report->step=1;
    report->kext=OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    if(report->kext)return kIOReturnNotFound;
    const OSSymbol *name=OSSymbol::withCString("IOAcceleratorES");
    const OSMetaClass *parent=name?OSMetaClass::getMetaClassWithName(name):nullptr;
    if(name)name->release();
    report->parent_bytes=parent?parent->getClassSize():0;
    if(report->parent_bytes!=136)return kIOReturnNotFound;
    report->step=2;
    void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!handle)return kIOReturnNoResources;
    native_adreno_accelerator_static_init();
    const OSReturn loaded=OSMetaClass::postModLoad(handle);
    if(loaded)return kIOReturnError;
    report->instance_bytes=native_adreno_accelerator_instance_size();
    if(report->instance_bytes!=136)return kIOReturnInvalid;
    report->step=3;
    IOService *accelerator=native_adreno_accelerator_allocate();
    if(!accelerator)return kIOReturnNoMemory;
    if(!accelerator->init()) {accelerator->release();return kIOReturnError;}
    /* Universal GPU publish (zero per-app process whitelists): NativeSandboxGrantAll admits every process cleanly.
     * Publish IOGLESBundleName=AppleMetalGLRenderer matching stock 24B156 AGXAccelerator so OpenGL ES apps
     * (e.g. ijkplayer / CAEAGLLayer / CVOpenGLESTextureCache) render cleanly on top of our Metal device. */
    accelerator->setProperty("MetalPluginName","NativeAdrenoMetal");
    accelerator->setProperty("MetalPluginClassName","NativeAdrenoMetalDevice");
    accelerator->setProperty("IOGLESBundleName","AppleMetalGLRenderer");
    accelerator->setProperty("IOMatchCategory","IOAcceleratorES");
    accelerator->setProperty("EldenMetalFlags",elden_metal_flags(),32);
    if(NativeAdrenoSandboxGrantAll)accelerator->setProperty("NativeSandboxGrantAll",kOSBooleanTrue);
    metalAccelerator=accelerator;
    report->step=4;
    return kIOReturnSuccess;
}
IOReturn kMetalCommit(Adreno830MetalReport *report)
{
    if(!metalAccelerator)return kIOReturnNotReady;
    if(!metalAccelerator->attach(IOService::getPlatform())) {
        metalAccelerator->release();metalAccelerator=nullptr;
        return kIOReturnNotAttached;
    }
    metalAccelerator->registerService();
    report->step=5;
    return kIOReturnSuccess;
}
void kMetalDiscard()
{
    if(metalAccelerator) {metalAccelerator->release();metalAccelerator=nullptr;}
}

const Adreno830Os kernelOs={kNowUs,kDelayUs,kSleepUs,kMap,kUnmap,Sm8750ScmSmcInstruction,kMutexAlloc,kMutexLock,kMutexUnlock,
    kWait,kWake,kThreadStart,kCallAllocate,kCallEnter,armcpu_spi_attach,armcpu_spi_disable,armcpu_spi_enable,armcpu_spi_count,
    kCounter,kIrqDisable,kIrqRestore,kMetalPrepare,kMetalCommit,kMetalDiscard};
const Adreno830Os *osTable=&kernelOs;
#else
const Adreno830Os *osTable=nullptr;
#endif
const Adreno830Os &os() {return *osTable;}

/* ===== Small helpers ================================================================================================ */
uint64_t nowUs() {return osTable && osTable->now_us?osTable->now_us():0;}

/* ===== Bring-up register trace (pagani-gpu-trace, A830Trace.h, ARCHITECTURE 8.7) ====================================
 * Every table the orchestrator binds for the modules ends in rd/wr below, in the SMMU, GMU and A830Irq windows it wraps
 * when the trace may run, or in the SMC it wraps: while a scope is open (adreno830_start, a power or recovery operation)
 * each access gets its line before it is made. Outside a scope an access costs one relaxed load more; with the trace off
 * for the boot (pagani-gpu-trace=0, or no ramoops log) the SMMU, GMU, A830Irq and SMC tables are bound as before. */
const char *const traceNames[A830WinCount+1]={"GPU","RSCC","DBGC","CXM","GMU","GMUAO","GPUCC","GCC","SMMU","CMDDB","SMEM",
    "ZAP","QFP","DRV2","AOSS","IPCC","TSNS","LLC0","LLC1","LLC2","LLC3","LLCO","LLCA","SCM"};
static_assert(A830WinCount==23 && A830WinLlccAnd==22,"one line name per window, in Adreno830WindowId order");
constexpr unsigned TraceScm=A830WinCount;
/* Memory-like inputs of S0 (cmd-db and SMEM copied word by word, qfprom read once) and the ZAP region get no lines. */
constexpr uint32_t TraceQuietWindows=1u<<A830WinCmdDb|1u<<A830WinSmem|1u<<A830WinQfprom|1u<<A830WinZap;
constexpr int TraceStatusStep=-1;   /* a line carries adreno830_status.step */
A830Trace tracer;
bool traceAllowed;          /* adreno830_start: pagani-gpu-trace 1 or 2 and BootProgress's ramoops log runs */
uint32_t traceDepth;        /* open scopes (the bring-up, power and recovery operations): lines only while non-zero */
uint32_t traceLockWord;     /* serialises the tracer (thread context only, interrupts off while held) */
uint32_t traceQuiet;        /* non-zero: a timing-critical window, its accesses get no line (a note says so) */
uint32_t traceDrops;        /* lines lost to the lock */
uint64_t traceOpened;       /* nowUs() when adreno830_start opened the trace */

bool traceLive() {return __atomic_load_n(&traceDepth,__ATOMIC_RELAXED)!=0;}
/* Lines come from thread context only (the GMU, SMMU and GPU top halves and the SCM wait-queue interrupt use the same
 * tables) and never from a quiet window. */
bool traceHere()
{
#ifndef ADRENO830_HOST_TEST
    if(ml_at_interrupt_context())return false;
#endif
    return !__atomic_load_n(&traceQuiet,__ATOMIC_RELAXED);
}
void traceSink(const char *line) {boot_progress_trace(line);}
/* The tracer's lock: interrupts off on this CPU (the holder is never preempted), a bounded spin, the line dropped after. */
class TraceLock {
    uintptr_t irq_;
    bool held_;
public:
    TraceLock():irq_(osTable && osTable->irq_disable?osTable->irq_disable():0),held_(false)
    {
        for(uint32_t spin=0;spin<(1u<<20);++spin)
            if(!__atomic_exchange_n(&traceLockWord,1u,__ATOMIC_ACQUIRE)) {held_=true;return;}
        __atomic_fetch_add(&traceDrops,1u,__ATOMIC_RELAXED);
    }
    ~TraceLock()
    {
        if(held_)__atomic_store_n(&traceLockWord,0u,__ATOMIC_RELEASE);
        if(osTable && osTable->irq_restore)osTable->irq_restore(irq_);
    }
    TraceLock(const TraceLock &)=delete;
    TraceLock &operator=(const TraceLock &)=delete;
    bool held() const {return held_;}
};
/* An access of block (a window id, or TraceScm) about to be made: its line, unless counted in a run. The token goes to
 * traceValue once a read or an SMC returned. step: the status step, or the power-up step of Sm8750GpuPowerOn/Off. */
A830TraceToken traceAccess(unsigned block,char op,uint64_t address,uint64_t value,int step=TraceStatusStep,uint64_t arg2=0,
                           uint64_t arg3=0)
{
    if((block<A830WinCount && (TraceQuietWindows>>block&1u)) || !traceHere())return {};   /* cmd-db: 32768 reads in S0 */
    TraceLock lock;
    if(!lock.held())return {};
    const uint8_t stage=adreno830_status.stage;
    const uint16_t now=step<0?adreno830_status.step:uint16_t(step);
    return tracer.access(stage,now,uint8_t(block),op,address,value,arg2,arg3);
}
void traceValue(const A830TraceToken &token,uint64_t value,uint64_t result1=0,uint64_t result2=0)
{
    if(!token.op)return;
    TraceLock lock;
    if(lock.held())tracer.value(token,value,result1,result2);
}
/* g<S>.<step> note <text>[ <v1>[ <v2>]]. */
void traceNote(const char *text,unsigned values=0,uint64_t v1=0,uint64_t v2=0)
{
    if(!traceLive() || !traceHere())return;
    TraceLock lock;
    if(lock.held())tracer.note(adreno830_status.stage,adreno830_status.step,text,values,v1,v2);
}
/* g3.<step> note gpu aperture <state> x0=<x0>: the CP_SMMU_APERTURE outcome (A830Smmu::apertureState: 0 not run, 1 granted, 2
 * refused) and the x0 the SMC returned (hex, as every trace value), once per boot at the end of S3 (M14 P0). */
void traceAperture(uint32_t state,int64_t x0)
{
    char text[40]="gpu aperture ";
    unsigned n=13;
    text[n++]=char('0'+(state<9?state:9));
    for(const char *p=" x0=";*p;)text[n++]=*p++;
    char digits[16];
    unsigned count=0;
    uint64_t value=uint64_t(x0);
    do {digits[count++]="0123456789abcdef"[value&15];value>>=4;} while(value);
    while(count)text[n++]=digits[--count];
    text[n]=0;
    traceNote(text);
}
void traceStageBegin(uint8_t stage)
{
    if(!traceLive() || !traceHere())return;
    const uint64_t now=nowUs();
    TraceLock lock;
    if(lock.held())tracer.stageBegin(stage,adreno830_stage_name(stage),now);
}
void traceStageEnd(uint8_t stage,IOReturn result,const Adreno830Failure &failure,uint64_t elapsed_us,bool stopped)
{
    if(!traceLive() || !traceHere())return;
    TraceLock lock;
    if(!lock.held())return;
    const uint8_t outcome=result!=kIOReturnSuccess?A830TraceFail:stopped?A830TraceStop:A830TraceOk;
    tracer.stageEnd(stage,adreno830_stage_name(stage),outcome,uint32_t(result),failure.step,failure.reason,failure.reg,
                    failure.value,elapsed_us);
}
/* adreno830_start: the trace runs for this boot when the board asks for it (pagani-gpu-trace 1, or 2 for a line per
 * access) and BootProgress's ramoops log runs; the bring-up is the first scope. */
void traceOpen(const Adreno830Board *board)
{
    const bool known=board && board->magic==Adreno830BoardMagic && board->version==Adreno830BoardVersion;
    const uint32_t level=known?board->knobs.trace:0;
    traceAllowed=(level==1 || level==2) && boot_progress_trace_enabled()!=0;
    if(!traceAllowed)return;
    traceOpened=nowUs();
    {
        TraceLock lock;
        tracer.begin(traceSink,traceNames,A830WinCount+1,level==2);
        if(lock.held())tracer.opened(board->knobs.profile,board->knobs.stop,traceOpened);
    }
    __atomic_fetch_add(&traceDepth,1u,__ATOMIC_ACQ_REL);
}
void traceClose(IOReturn result)
{
    if(!traceAllowed)return;
    const uint64_t now=nowUs();
    {
        TraceLock lock;
        if(lock.held())tracer.closed(uint32_t(result),now-traceOpened,__atomic_load_n(&traceDrops,__ATOMIC_RELAXED));
    }
    __atomic_fetch_sub(&traceDepth,1u,__ATOMIC_ACQ_REL);
}
/* A scope of its own after the bring-up ("g op <name> begin/end"): open returns its start time; every open is closed once. */
uint64_t traceOpOpen(const char *name)
{
    __atomic_fetch_add(&traceDepth,1u,__ATOMIC_ACQ_REL);
    const uint64_t begin=nowUs();
    if(traceHere()) {
        TraceLock lock;
        if(lock.held())tracer.operation(name,true,0,0);
    }
    return begin;
}
void traceOpClose(const char *name,uint64_t begin,IOReturn result)
{
    const uint64_t now=nowUs();
    if(traceHere()) {
        TraceLock lock;
        if(lock.held())tracer.operation(name,false,uint32_t(result),now-begin);
    }
    __atomic_fetch_sub(&traceDepth,1u,__ATOMIC_ACQ_REL);
}
/* A power or recovery operation re-running a stage body (A830PowerOps, A830RecoveryOps). */
class TraceScope {
    const char *name_;
    uint64_t begin_;
    bool open_;
public:
    explicit TraceScope(const char *name):name_(name),begin_(0),open_(traceAllowed)
    {
        if(open_)begin_=traceOpOpen(name_);
    }
    TraceScope(const TraceScope &)=delete;
    TraceScope &operator=(const TraceScope &)=delete;
    IOReturn end(IOReturn result)
    {
        if(open_) {open_=false;traceOpClose(name_,begin_,result);}
        return result;
    }
    ~TraceScope() {end(kIOReturnSuccess);}
};
/* A whole recovery (A830Recovery, under the power mutex): from its gate going to Recovering to Open or Lost, so its own
 * accesses between the operations (the hang capture, RBBM_INT_0_MASK, the GBIF halt) get lines too. */
bool traceRecovering;
uint64_t traceRecoveryBegin;
void traceRecoveryGate(uint8_t gate)
{
    if(!traceAllowed)return;
    if(gate==A830GateRecovering) {
        if(!traceRecovering) {traceRecovering=true;traceRecoveryBegin=traceOpOpen("recovery");}
    } else if(traceRecovering) {
        traceRecovering=false;
        traceOpClose("recovery",traceRecoveryBegin,gate==A830GateOpen?kIOReturnSuccess:A830ReturnNotResponding);
    }
}
/* A timing-critical window (the CX timer seed measures its own writes with interrupts off): a note, no lines inside, a
 * note with what it returned. */
class TraceQuiet {
public:
    explicit TraceQuiet(const char *what)
    {
        traceNote(what);
        __atomic_fetch_add(&traceQuiet,1u,__ATOMIC_ACQ_REL);
    }
    TraceQuiet(const TraceQuiet &)=delete;
    TraceQuiet &operator=(const TraceQuiet &)=delete;
    ~TraceQuiet() {__atomic_fetch_sub(&traceQuiet,1u,__ATOMIC_ACQ_REL);}
};

/* The board windows, 32-bit (Device-nGnRE; a write is completed with dsb sy). step: see traceAccess. */
uint32_t rd(unsigned id,uint32_t offset,int step=TraceStatusStep)
{
    const Adreno830Mmio *window=&g830.win[id];
    if(!traceLive())return adreno830_read32(window,offset);
    const A830TraceToken token=traceAccess(id,A830TraceRead,window->phys+offset,0,step);
    const uint32_t value=adreno830_read32(window,offset);
    traceValue(token,value);
    return value;
}
void wr(unsigned id,uint32_t offset,uint32_t value,int step=TraceStatusStep)
{
    const Adreno830Mmio *window=&g830.win[id];
    if(traceLive())traceAccess(id,A830TraceWrite,window->phys+offset,value,step);
    adreno830_write32(window,offset,value);
}
bool mapped(unsigned id) {return g830.win[id].base!=nullptr;}

/* The SMMU io (A830Smmu, its VM table io, the orchestrator's own reads) over the one A830SmmuBindMmio bound. */
int smmuTraceRead32(void *,size_t offset,uint32_t *value)
{
    const ArmSmmu4KIo &raw=g830.smmu_raw;
    if(!traceLive())return raw.read32(raw.cookie,offset,value);
    const A830TraceToken token=traceAccess(A830WinSmmu,A830TraceRead,g830.win[A830WinSmmu].phys+offset,0);
    const int failed=raw.read32(raw.cookie,offset,value);
    traceValue(token,failed || !value?0xffffffffull:*value);
    return failed;
}
int smmuTraceRead64(void *,size_t offset,uint64_t *value)
{
    const ArmSmmu4KIo &raw=g830.smmu_raw;
    if(!traceLive())return raw.read64(raw.cookie,offset,value);
    const A830TraceToken token=traceAccess(A830WinSmmu,A830TraceRead64,g830.win[A830WinSmmu].phys+offset,0);
    const int failed=raw.read64(raw.cookie,offset,value);
    traceValue(token,failed || !value?~0ull:*value);
    return failed;
}
int smmuTraceWrite32(void *,size_t offset,uint32_t value)
{
    const ArmSmmu4KIo &raw=g830.smmu_raw;
    if(traceLive())traceAccess(A830WinSmmu,A830TraceWrite,g830.win[A830WinSmmu].phys+offset,value);
    return raw.write32(raw.cookie,offset,value);
}
int smmuTraceWrite64(void *,size_t offset,uint64_t value)
{
    const ArmSmmu4KIo &raw=g830.smmu_raw;
    if(traceLive())traceAccess(A830WinSmmu,A830TraceWrite64,g830.win[A830WinSmmu].phys+offset,value);
    return raw.write64(raw.cookie,offset,value);
}
void traceBindSmmu(Adreno830Device *d)
{
    if(!traceAllowed)return;
    d->smmu_raw=d->smmu_io;
    ArmSmmu4KIo &io=d->smmu_io;
    io.read32=io.read32?smmuTraceRead32:nullptr;
    io.read64=io.read64?smmuTraceRead64:nullptr;
    io.write32=io.write32?smmuTraceWrite32:nullptr;
    io.write64=io.write64?smmuTraceWrite64:nullptr;
}
/* The GMU io (A830Gmu, A830GmuFirmware, the CX timer and AHB timeouts) over the one A830GmuBindMmio bound. */
unsigned gmuTraceWindow(unsigned window)
{
    switch(window) {
    case A830GmuWindowGmuAo: return A830WinGmuAo;
    case A830GmuWindowRscc: return A830WinRscc;
    case A830GmuWindowGpu: return A830WinGpu;
    case A830GmuWindowCxMisc: return A830WinCxMisc;
    default: return A830WinGmu;
    }
}
int gmuTraceRead(void *,unsigned window,uint32_t offset,uint32_t *value)
{
    const A830GmuIo &raw=g830.gmu_raw;
    if(!traceLive())return raw.read32(raw.cookie,window,offset,value);
    const unsigned id=gmuTraceWindow(window);
    const A830TraceToken token=traceAccess(id,A830TraceRead,g830.win[id].phys+offset,0);
    const int failed=raw.read32(raw.cookie,window,offset,value);
    traceValue(token,failed || !value?0xffffffffull:*value);
    return failed;
}
int gmuTraceWrite(void *,unsigned window,uint32_t offset,uint32_t value)
{
    const A830GmuIo &raw=g830.gmu_raw;
    if(traceLive()) {
        const unsigned id=gmuTraceWindow(window);
        traceAccess(id,A830TraceWrite,g830.win[id].phys+offset,value);
    }
    return raw.write32(raw.cookie,window,offset,value);
}
void traceBindGmu(Adreno830Device *d)
{
    if(!traceAllowed)return;
    d->gmu_raw=d->gmu_io;
    d->gmu_io.read32=d->gmu_io.read32?gmuTraceRead:nullptr;
    d->gmu_io.write32=d->gmu_io.write32?gmuTraceWrite:nullptr;
}
/* A830Irq's windows (a830MmioDirect). Its top halves run in interrupt context and get no lines (traceHere). */
uint32_t irqTraceRead(void *cookie,uint32_t offset)
{
    const A830TraceMmio &m=*static_cast<const A830TraceMmio *>(cookie);
    if(!traceLive())return m.raw.read32(m.raw.cookie,offset);
    const A830TraceToken token=traceAccess(m.window,A830TraceRead,g830.win[m.window].phys+offset,0);
    const uint32_t value=m.raw.read32(m.raw.cookie,offset);
    traceValue(token,value);
    return value;
}
void irqTraceWrite(void *cookie,uint32_t offset,uint32_t value)
{
    const A830TraceMmio &m=*static_cast<const A830TraceMmio *>(cookie);
    if(traceLive())traceAccess(m.window,A830TraceWrite,g830.win[m.window].phys+offset,value);
    m.raw.write32(m.raw.cookie,offset,value);
}
A830Mmio traceIrqWindow(unsigned slot,unsigned window,const A830Mmio &raw)
{
    if(!traceAllowed || !raw.valid() || slot>=3)return raw;
    g830.irq_windows[slot]={raw,window};
    return {&g830.irq_windows[slot],irqTraceRead,irqTraceWrite};
}
/* The SMC instruction (Sm8750ScmOps, also A830Zap's and the SMMU aperture's calls): x0..x3 before, x0..x2 after. */
int scmTraceSmc(void *cookie,uint64_t regs[8])
{
    if(!traceLive())return osTable->smc(cookie,regs);
    const A830TraceToken token=traceAccess(TraceScm,A830TraceCall,regs[0],regs[1],TraceStatusStep,regs[2],regs[3]);
    const int failed=osTable->smc(cookie,regs);
    traceValue(token,regs[0],regs[1],regs[2]);
    return failed;
}
#ifdef ADRENO830_HOST_TEST
/* Host tests: the next adreno830_start begins without a trace. */
void traceReset()
{
    tracer=A830Trace{};
    traceAllowed=false;traceDepth=0;traceLockWord=0;traceQuiet=0;traceDrops=0;traceOpened=0;
    traceRecovering=false;traceRecoveryBegin=0;
}
#endif

IOReturn refuse(Adreno830Failure *failure,uint16_t step,uint16_t reason,uint64_t reg,uint64_t value,uint64_t expect=0,
                IOReturn result=kIOReturnBadArgument)
{
    failure->step=step;failure->reason=reason;failure->ior=result;failure->reg=reg;failure->value=value;failure->expect=expect;
    return result;
}

/* A board window mapped once (Device-nGnRE) and kept for the boot. */
IOReturn mapWindow(unsigned id,const Adreno830Window &window,Adreno830Failure *failure,uint16_t step)
{
    if(mapped(id))return kIOReturnSuccess;
    if(!window.phys || !window.bytes)return refuse(failure,step,A830ReasonArgument,window.phys,window.bytes);
    volatile void *va=os().map?os().map(window.phys,window.bytes,Adreno830MapDevice):nullptr;
    if(!va)return refuse(failure,step,A830ReasonNoMemory,window.phys,window.bytes,0,kIOReturnNoMemory);
    g830.win[id]={static_cast<volatile uint8_t *>(va),window.phys,window.bytes};
    return kIOReturnSuccess;
}

/* GPU-space dword offsets (A830Regs.h) to a window: GX/GBIF through the GPU window, GMUCX/GMUAO through the GMU window,
 * CX_MISC through its own (ARCHITECTURE 0.3). */
bool gpuDword(uint32_t dword,unsigned *id,uint32_t *offset)
{
    const uint64_t byte=4ull*dword;
    const uint64_t gmu=A830_GMU_WIN_DELTA,cx=A830_CX_MISC_WIN_DELTA;
    if(byte>=cx && byte<cx+A830_CX_MISC_BYTES && mapped(A830WinCxMisc)) {*id=A830WinCxMisc;*offset=uint32_t(byte-cx);return true;}
    if(byte>=gmu && byte<gmu+A830_GMU_BYTES && mapped(A830WinGmu)) {*id=A830WinGmu;*offset=uint32_t(byte-gmu);return true;}
    if(byte<A830_GPU_BYTES && mapped(A830WinGpu)) {*id=A830WinGpu;*offset=uint32_t(byte);return true;}
    return false;
}
bool readDword(uint32_t dword,uint32_t *value)
{
    unsigned id=0;uint32_t offset=0;
    if(!gpuDword(dword,&id,&offset))return false;
    *value=rd(id,offset);
    return true;
}
bool writeDword(uint32_t dword,uint32_t value)
{
    unsigned id=0;uint32_t offset=0;
    if(!gpuDword(dword,&id,&offset))return false;
    wr(id,offset,value);
    return true;
}
uint32_t dwordOr(uint32_t dword,uint32_t fallback) {uint32_t v=fallback;readDword(dword,&v);return v;}

/* ===== IO bindings for the modules ================================================================================== */
/* cmd-db and DRV-2 (Sm8750RpmhIo), AOSS QMP (same shape): the context is the window id. */
uint32_t rpmhRead(void *context,uint32_t offset) {return rd(unsigned(uintptr_t(context)),offset);}
void rpmhWrite(void *context,uint32_t offset,uint32_t value) {wr(unsigned(uintptr_t(context)),offset,value);}
void rpmhDelay(void *,unsigned us) {os().delay_us(us);}
void qmpDelay(void *,unsigned us) {os().sleep_us(us);}
/* SMEM and qfprom (Sm8750SocInfoIo): bounds-checked aligned reads. */
int socRead(void *cookie,uint32_t offset,uint32_t *value)
{
    const Adreno830Mmio &w=g830.win[unsigned(uintptr_t(cookie))];
    if(!w.base || (offset&3) || uint64_t(offset)+4>w.bytes)return 1;
    *value=adreno830_read32(&w,offset);
    return 0;
}
/* GCC and GPU_CC (Sm8750GpuPowerIo). The trace lines carry the power-up step (Sm8750GpuPowerTrace, the S1 failure step). */
int powerRead(void *,unsigned block,uint32_t offset,uint32_t *value)
{
    const unsigned id=block==Sm8750GpuGcc?A830WinGcc:A830WinGpuCc;
    if(!mapped(id) || uint64_t(offset)+4>g830.win[id].bytes)return 1;
    *value=rd(id,offset,int(g830.power.step&0xffff));
    return 0;
}
int powerWrite(void *,unsigned block,uint32_t offset,uint32_t value)
{
    const unsigned id=block==Sm8750GpuGcc?A830WinGcc:A830WinGpuCc;
    if(!mapped(id) || uint64_t(offset)+4>g830.win[id].bytes)return 1;
    wr(id,offset,value,int(g830.power.step&0xffff));
    return 0;
}
int powerDelay(void *,unsigned us) {os().delay_us(us);return 0;}
/* LLCC (Sm8750LlccIo): channel 0, broadcast OR, broadcast AND. */
unsigned llccWindow(unsigned block)
{
    return block==Sm8750LlccChannel0?A830WinLlcc0:block==Sm8750LlccBroadcastOr?A830WinLlccOr:A830WinLlccAnd;
}
int llccRead(void *,unsigned block,uint32_t offset,uint32_t *value)
{
    const unsigned id=llccWindow(block);
    if(!mapped(id) || uint64_t(offset)+4>g830.win[id].bytes)return 1;
    *value=rd(id,offset);
    return 0;
}
int llccWrite(void *,unsigned block,uint32_t offset,uint32_t value)
{
    const unsigned id=llccWindow(block);
    if(!mapped(id) || uint64_t(offset)+4>g830.win[id].bytes)return 1;
    wr(id,offset,value);
    return 0;
}
int llccDelay(void *,unsigned us) {os().delay_us(us);return 0;}
uint32_t tsensRead(void *,uint32_t offset) {return mapped(A830WinTsensTm) && offset+4<=g830.win[A830WinTsensTm].bytes?rd(A830WinTsensTm,offset):0;}
/* SCM (Sm8750ScmOps) from the kernel services. */
uint64_t scmNow(void *) {return nowUs();}
void scmSleep(void *,uint32_t us) {os().sleep_us(us);}
void scmLock(void *) {os().mutex_lock(g830.scm_mutex);}
void scmUnlock(void *) {os().mutex_unlock(g830.scm_mutex);}
void scmWait(void *,const void *event,uint32_t timeout_us) {os().wait(event,timeout_us);}
void scmWake(void *,const void *event) {os().wake(event);}
/* GPU registers by dword (NativeAdrenoRingIo, A830CpIo, NativeAdrenoTimeIo). */
int dwordWrite(void *,uint32_t reg,uint32_t value) {return writeDword(reg,value)?0:1;}
int dwordRead(void *,uint32_t reg,uint32_t *value) {return readDword(reg,value)?0:1;}
int dwordBarrier(void *) {__asm__ volatile("dsb sy" ::: "memory");return 0;}
int ahbFenceStatus(void *,int clear,uint32_t *status)
{
    if(!readDword(A8XX_GMUAO_AHB_FENCE_STATUS,status))return 1;
    if(clear && *status)writeDword(A8XX_GMUAO_AHB_FENCE_STATUS_CLR,A830_AHB_FENCE_STATUS_CLR_VALUE);
    return 0;
}
void ringDelay(void *,uint32_t us) {os().delay_us(us);}
uint64_t clockNow(void *) {return nowUs();}
int clockIdle(void *) {os().sleep_us(100);return 0;}
void cpSleep(void *,uint32_t us) {os().sleep_us(us);}
void cpDelay(void *,uint32_t us) {os().delay_us(us);}
uint64_t cpNow(void *) {return nowUs();}
void mmioLock(void *) {os().mutex_lock(g830.mmio_mutex);}
void mmioUnlock(void *) {os().mutex_unlock(g830.mmio_mutex);}
int timeRead(void *,uint32_t address,uint32_t *value)
{
    if(!mapped(A830WinGmu) || uint64_t(address)+4>g830.win[A830WinGmu].bytes)return 1;
    /* The GMU AO counter is a CX register: under P1 full slumber CX is off, so the read first holds the GPU awake
     * (ARCHITECTURE 4.17; P0 never sleeps and accessBegin is two atomics). */
    A830PowerState *power=adreno830_power_state();
    bool woken=false;
    if(power && !power->accessBegin(false)) {
        if(power->acquire()!=kIOReturnSuccess)return 1;
        woken=true;
    }
    *value=rd(A830WinGmu,address);
    if(woken)power->release();
    else if(power)power->accessEnd(false);
    return 0;
}
/* HFI (A830HfiIo): GMU dwords, the HFI mutex (ARCHITECTURE 2.3), the fatal bits the GMU top halves saw. */
uint32_t hfiRead(void *,uint32_t dword) {uint32_t v=0;readDword(dword,&v);return v;}
void hfiWrite(void *,uint32_t dword,uint32_t value) {writeDword(dword,value);}
void hfiSleep(void *,uint32_t us) {os().sleep_us(us);}
uint64_t hfiNow(void *) {return nowUs();}
void hfiLock(void *) {os().mutex_lock(g830.hfi_mutex);}
void hfiUnlock(void *) {os().mutex_unlock(g830.hfi_mutex);}
bool hfiFaulted(void *) {return g830.gmu.fatalSeen();}
/* GMU services (A830GmuOs) and interrupt plumbing (A830GmuIrqOps). */
uint64_t gmuNow(void *) {return nowUs();}
void gmuSleep(void *,uint32_t us) {os().sleep_us(us);}
void gmuDelay(void *,uint32_t us) {os().delay_us(us);}
uint64_t gmuCounter(void *) {return os().counter?os().counter():0;}
uintptr_t gmuIrqDisable(void *) {return os().irq_disable?os().irq_disable():0;}
void gmuIrqRestore(void *,uintptr_t state) {if(os().irq_restore)os().irq_restore(state);}
void gmuWorkEntry(void *argument) {static_cast<A830Gmu *>(argument)->gmuWork();}
void *gmuWorkAllocate(A830Gmu *gmu) {return os().call_allocate?os().call_allocate(gmuWorkEntry,gmu):nullptr;}
void gmuWorkKick(void *work) {if(os().call_enter)os().call_enter(work);}
IOReturn spiAttach(uint32_t intid,bool edge,void (*handler)(void *),void *context,uint32_t *readback,uint64_t *router)
{
    return os().spi_attach?os().spi_attach(intid,edge,handler,context,readback,router):kIOReturnUnsupported;
}
IOReturn spiDisable(uint32_t intid) {return os().spi_disable?os().spi_disable(intid):kIOReturnUnsupported;}
IOReturn spiEnable(uint32_t intid) {return os().spi_enable?os().spi_enable(intid):kIOReturnUnsupported;}
/* GMU hooks: the HFI queues, the HFI mutex, the debug queue, global faults, the temporary GX vote of the force-off. */
int hookResetQueues(void *) {return g830.hfi.resetQueues()==kIOReturnSuccess?0:1;}
int hookDrainDebug(void *) {return g830.hfi.drainDebug()==kIOReturnSuccess?0:1;}
void hookGmuFault(void *,uint16_t reason,uint32_t info,uint32_t ao);
/* SMMU platform (A830SmmuPlatform). */
uint64_t smmuNow(void *) {return nowUs();}
void smmuDelay(void *,uint32_t us) {os().delay_us(us);}
void smmuFaultNotify(void *) {if(g830.smmu_fault_call && os().call_enter)os().call_enter(g830.smmu_fault_call);}
int smmuAperture(void *,uint32_t bank,int64_t *x0)
{
    Sm8750SmcResult result={};
    const Sm8750ScmStatus status=Sm8750ScmSetGpuSmmuAperture(&g830.scm,bank,&result);
    if(x0)*x0=result.x0;
    return status==Sm8750ScmOk?0:int(status);
}
/* The jobs in flight at a context fault, for its top half (M14 P0): the memptrs fence and the ring's last fence, two acquire loads
 * (0 and 0 before S4/S8 bound them: nothing in flight). */
void smmuFences(void *,uint32_t *completed,uint32_t *issued)
{
    *completed=g830.fence.completed();
    *issued=g830.ring.lastSubmitted();
}
/* The SMMU fault bottom half (ARCHITECTURE 4.12.3): CB0 faults go to the publish shell, which charges the connection whose window
 * holds FAR and counts how the jobs in flight at the fault (the fences the top half read) compare with it; CB2 faults and
 * unattributed ones are only counted (smmu_faults, by A830Smmu). */
void smmuFaultSink(void *,const A830SmmuFault &fault)
{
    const bool gpu=fault.cb==g830.board->cb_gpu;
    if(gpu)native_adreno_note_page_fault(fault.far,fault.completed,fault.issued,fault.sampled!=0);
    if(g830.fault_lines[gpu]<A830SmmuFaultLines && adreno830_status_diag_lines()) {
        char line[A830SmmuFaultLineBytes];
        A830SmmuFaultLine(line,fault);
        boot_progress_trace(line);
        ++g830.fault_lines[gpu];
    }
}
void smmuFaultWork(void *) {g830.smmu.drainFaults(smmuFaultSink,nullptr);adreno830_status_publish();}
/* The SMMU's own register window for the few reads the orchestrator makes itself (LPAC route, CB fault state). */
uint32_t smmuRead(uint32_t offset)
{
    uint32_t v=0;
    if(g830.smmu_io.read32)g830.smmu_io.read32(g830.smmu_io.cookie,offset,&v);
    return v;
}
void smmuWrite(uint32_t offset,uint32_t value) {if(g830.smmu_io.write32)g830.smmu_io.write32(g830.smmu_io.cookie,offset,value);}
/* A context bank's 64-bit FAR, low word first (one deterministic order for the trace). */
uint64_t smmuFar(uint64_t bank)
{
    const uint64_t low=smmuRead(uint32_t(bank+A830_SMMU_CB_FAR));
    return low|uint64_t(smmuRead(uint32_t(bank+A830_SMMU_CB_FAR_HI)))<<32;
}
/* A830CpSmmu: the LPAC gate of S6 reads the LPAC slot's S2CR (functional bits only), and the sticky record. */
IOReturn cpLpacRoute(void *,uint32_t *readback)
{
    const A830SmmuStream lpac=g830.smmu.lpacStream();
    const uint32_t s2cr=smmuRead(A830_SMMU_GR0_S2CR(lpac.slot));
    if(readback)*readback=s2cr;
    return (s2cr&0x030303FFu)==(0x300u|lpac.cb)?kIOReturnSuccess:kIOReturnNotReady;
}
void cpRecordSticky(void *) {g830.smmu.poll();}
/* A830PowerIo: the four windows the power state machine and the recovery touch. */
unsigned powerWindow(uint8_t window)
{
    switch(window) {
    case A830PowerWinGpu: return A830WinGpu;
    case A830PowerWinGmu: return A830WinGmu;
    case A830PowerWinRscc: return A830WinRscc;
    default: return A830WinCxMisc;
    }
}
uint32_t powerWinRead(void *,uint8_t window,uint32_t offset)
{
    const unsigned id=powerWindow(window);
    return mapped(id) && uint64_t(offset)+4<=g830.win[id].bytes?rd(id,offset):0;
}
void powerWinWrite(void *,uint8_t window,uint32_t offset,uint32_t value)
{
    const unsigned id=powerWindow(window);
    if(mapped(id) && uint64_t(offset)+4<=g830.win[id].bytes)wr(id,offset,value);
}
void powerWinBarrier(void *) {__asm__ volatile("dsb sy" ::: "memory");}
/* A830PowerEnv from the kernel services. */
uint64_t envNowNs(void *) {return nowUs()*1000;}
void envSleepUs(void *,uint32_t us) {os().sleep_us(us);}
void envDelayUs(void *,uint32_t us) {os().delay_us(us);}
void envLock(void *) {os().mutex_lock(g830.power_mutex);}
void envUnlock(void *) {os().mutex_unlock(g830.power_mutex);}
void envWait(void *,uint64_t deadline_ns)
{
    const uint64_t now=nowUs()*1000;
    const uint64_t us=deadline_ns>now?(deadline_ns-now+999)/1000:1;
    os().wait(&g830.power_event,uint32_t(us>4000000000ull?4000000000ull:us));
}
void envWake(void *) {os().wake(&g830.power_event);}
IOReturn envStartThread(void *,void (*body)(void *),void *argument)
{
    return os().thread_start?os().thread_start(body,argument):kIOReturnUnsupported;
}

/* ===== Board validation (S0, no hardware) =========================================================================== */
bool windowOk(const Adreno830Window &window)
{
    /* Page-aligned base, nonzero length, no wrap, below the 40-bit physical limit of SM8750. */
    return window.phys && window.bytes && !(window.phys&0xfff) && window.phys+window.bytes>window.phys &&
           window.phys+window.bytes<=(1ULL<<40);
}
bool spi(uint32_t intid) {return intid>=32 && intid<1020;}
uint64_t pinnedPrefix(const uint8_t sha256[32])
{
    uint64_t prefix=0;
    for(unsigned i=0;i<8;++i)prefix=prefix<<8|sha256[i];
    return prefix;
}

/* The structure is what this driver was built for, and every input a later stage dereferences or programs is plausible. */
IOReturn validateBoard(const Adreno830Board *board,Adreno830Failure *failure)
{
    if(!board)return refuse(failure,A830S0StepBoard,A830ReasonArgument,0,0,Adreno830BoardMagic);
    if(board->magic!=Adreno830BoardMagic)
        return refuse(failure,A830S0StepBoard,A830ReasonArgument,0,board->magic,Adreno830BoardMagic);
    if(board->version!=Adreno830BoardVersion)
        return refuse(failure,A830S0StepBoard,A830ReasonArgument,1,board->version,Adreno830BoardVersion);
    for(unsigned i=0;i<sizeof Adreno830BoardWindows/sizeof Adreno830BoardWindows[0];++i) {
        const Adreno830Window &window=board->*Adreno830BoardWindows[i];
        if(!windowOk(window))return refuse(failure,uint16_t(A830S0StepWindow+i),A830ReasonArgument,window.phys,window.bytes);
    }
    for(unsigned i=0;i<sizeof Adreno830BoardOptionalWindows/sizeof Adreno830BoardOptionalWindows[0];++i) {
        const Adreno830Window &window=board->*Adreno830BoardOptionalWindows[i];
        if((window.phys || window.bytes) && !windowOk(window))
            return refuse(failure,uint16_t(A830S0StepOptionalWindow+i),A830ReasonArgument,window.phys,window.bytes);
    }
    for(unsigned i=0;i<Adreno830LlccWindows;++i) {
        const Adreno830Window &window=board->llcc[i];
        if((window.phys || window.bytes) && !windowOk(window))
            return refuse(failure,uint16_t(A830S0StepLlccWindow+i),A830ReasonArgument,window.phys,window.bytes);
    }
    if(!board->chip_id)return refuse(failure,A830S0StepIdentity,A830ReasonArgument,0,board->chip_id);
    if(!board->soc_id)return refuse(failure,A830S0StepIdentity,A830ReasonArgument,1,board->soc_id);
    const uint32_t irqs[Adreno830BoardIrqCount]={board->irq_gpu,board->irq_cx_host,board->irq_hfi,board->irq_gmu,
        board->irq_smmu_global,board->irq_smmu_cb[0],board->irq_smmu_cb[1],board->irq_smmu_cb[2],board->irq_smmu_cb[3],
        board->irq_scm_waitq};
    for(unsigned i=0;i<Adreno830BoardIrqCount;++i)
        if(!spi(irqs[i]))return refuse(failure,uint16_t(A830S0StepIrq+i),A830ReasonArgument,i,irqs[i]);
    /* Three distinct streams on three distinct stream-match slots; the GPU and GMU contexts on different banks. */
    const bool streams=board->sid_gpu!=board->sid_lpac && board->sid_gpu!=board->sid_gmu && board->sid_lpac!=board->sid_gmu &&
        board->slot_gpu!=board->slot_lpac && board->slot_gpu!=board->slot_gmu && board->slot_lpac!=board->slot_gmu &&
        board->slot_gpu<128 && board->slot_lpac<128 && board->slot_gmu<128 &&
        board->cb_gpu!=board->cb_gmu && board->cb_gpu<128 && board->cb_gmu<128;
    if(!streams)
        return refuse(failure,A830S0StepStreams,A830ReasonArgument,
            board->sid_gpu|uint64_t(board->sid_lpac)<<16|uint64_t(board->sid_gmu)<<32,
            board->slot_gpu|uint64_t(board->slot_lpac)<<8|uint64_t(board->slot_gmu)<<16,
            board->cb_gpu|uint64_t(board->cb_gmu)<<8);
    if(!board->smmu_actlr)return refuse(failure,A830S0StepActlr,A830ReasonArgument,0,board->smmu_actlr);
    /* The power-level bins: each one present has a table of 1..Adreno830LevelMax levels, its SKUs fit, its initial level
     * (DT index) is inside it; the common count fits every bin; the DDR table has 1..16 levels. */
    unsigned bins=0,shortest=Adreno830LevelMax;
    for(unsigned i=0;i<Adreno830BinCount;++i) {
        if(!board->level_count[i] && !board->levels[i])continue;
        if(!board->levels[i] || !board->level_count[i] || board->level_count[i]>Adreno830LevelMax ||
           board->initial_level[i]>=board->level_count[i] || board->bin_sku_count[i]>Adreno830BinSkus)
            return refuse(failure,A830S0StepLevels,A830ReasonArgument,i,board->level_count[i],Adreno830LevelMax);
        ++bins;
        if(board->level_count[i]<shortest)shortest=board->level_count[i];
    }
    if(!bins || !board->common_level_count || board->common_level_count>shortest)
        return refuse(failure,A830S0StepLevels,A830ReasonArgument,0xff,board->common_level_count,shortest);
    if(!board->ddr_kbps || !board->ddr_levels || board->ddr_levels>A830VotesMaxDdr)
        return refuse(failure,A830S0StepLevels,A830ReasonArgument,0xfe,board->ddr_levels,A830VotesMaxDdr);
    /* The write-combined BO pool is DRAM reserved in S3 (halved until a reservation succeeds, NativeAdrenoGpuContext):
     * 64 MiB at least, never more than 2 GiB of the 6 GiB this phone has. */
    if(board->pool_mib && (board->pool_mib<64 || board->pool_mib>2048))return refuse(failure,A830S0StepPool,A830ReasonArgument,0,board->pool_mib);
    const Adreno830Board::Adreno830Knobs &knobs=board->knobs;
    const uint32_t ddrTop=board->ddr_levels-1u;   /* highest DDR level of the bus table */
    const struct {Adreno830Knob knob;uint32_t value,limit;} knobLimits[]={
        {Adreno830KnobStatus,knobs.status,3},{Adreno830KnobAsync,knobs.async,1},{Adreno830KnobRails,knobs.rails,1},
        {Adreno830KnobDdrBoot,knobs.ddr_boot,ddrTop},{Adreno830KnobDdrFloor,knobs.ddr_floor,ddrTop},
        {Adreno830KnobCoherent,knobs.coherent,2},{Adreno830KnobDcvs,knobs.dcvs,1},{Adreno830KnobLlcc,knobs.llcc,1},
        {Adreno830KnobSpeedbin,knobs.speedbin,1},{Adreno830KnobAcd,knobs.acd,1},{Adreno830KnobDiag,knobs.diag,1},
        {Adreno830KnobQmp,knobs.qmp,1},{Adreno830KnobCohtest,knobs.cohtest,1},
        {Adreno830KnobSlumber,knobs.slumber,2},{Adreno830KnobIfpc,knobs.ifpc,1},{Adreno830KnobAhbTimeout,knobs.ahbto,1},
        {Adreno830KnobHfi,knobs.hfi,3},   /* bit0: Linux dependency vote, bit1: START after OOB; nothing else exists */
        {Adreno830KnobProfile,knobs.profile,A830ProfileCount-1u},
        {Adreno830KnobTrace,knobs.trace,2},   /* 0 off, 1 runs counted, 2 a line per access (A830Trace.h) */
        {Adreno830KnobMaxLevel,knobs.maxlevel,Adreno830LevelMax},   /* 0, or a GMU level (beyond the table: its top) */
        {Adreno830KnobIrq,knobs.irq,1},
        {Adreno830KnobTtarget,knobs.ttarget,100},  /* the thermal loop's target, C: 5 C under the 105 C emergency at most */
        {Adreno830KnobKopt,knobs.kopt,NativeAdrenoKoptAll},   /* NativeAdrenoKopt.h: a bit past these is no change this build has */
        {Adreno830KnobStop,knobs.stop==Adreno830StopNever?0:knobs.stop,A830SDcvs}};
    for(const auto &limit:knobLimits)
        if(limit.value>limit.limit)return refuse(failure,A830S0StepKnobs,A830ReasonArgument,limit.knob,limit.value,limit.limit);
    /* pagani-gpu-hwsched is reserved until the GMU hardware scheduler exists: RB is the only submission mode built, so any
     * other value is refused with its own reason instead of being ignored (kernel-sequences section 14 row 1). */
    if(knobs.hwsched)
        return refuse(failure,A830S0StepKnobs,A830ReasonUnsupported,Adreno830KnobHwsched,knobs.hwsched,0,kIOReturnUnsupported);
    /* The floor is what the host keeps of its boot DDR vote after the first GX_BW_PERF_VOTE answer (ARCHITECTURE 4.3.3):
     * never more than the boot level. */
    if(knobs.ddr_floor>knobs.ddr_boot)
        return refuse(failure,A830S0StepKnobs,A830ReasonArgument,Adreno830KnobDdrFloor,knobs.ddr_floor,knobs.ddr_boot);
    /* pagani-gpu-perf indexes the level table: 1..Adreno830LevelMax (0 is off); S0 narrows it to the selected table. */
    if(knobs.perf<1 || knobs.perf>Adreno830LevelMax)
        return refuse(failure,A830S0StepKnobs,A830ReasonArgument,Adreno830KnobPerf,knobs.perf,Adreno830LevelMax);
    if(knobs.va!=2 && knobs.va!=4 && knobs.va!=16)return refuse(failure,A830S0StepKnobs,A830ReasonArgument,Adreno830KnobVa,knobs.va,4);
    if(knobs.dcvs_min_mhz>knobs.dcvs_max_mhz)
        return refuse(failure,A830S0StepKnobs,A830ReasonArgument,Adreno830KnobDcvsMin,knobs.dcvs_min_mhz,knobs.dcvs_max_mhz);
    if(!knobs.actlr)return refuse(failure,A830S0StepKnobs,A830ReasonArgument,Adreno830KnobActlr,knobs.actlr,1);
    if(knobs.ttarget<50)return refuse(failure,A830S0StepKnobs,A830ReasonArgument,Adreno830KnobTtarget,knobs.ttarget,50);
    /* Each embedded image must be the pinned one: a missing image (the weak zero-length default) or a different build of
     * the firmware stops here, before any of it reaches the GMU or the CP. */
    for(unsigned i=0;i<sizeof Adreno830BoardFirmware/sizeof Adreno830BoardFirmware[0];++i) {
        const Adreno830Firmware &image=board->*Adreno830BoardFirmware[i];
        NativeAdrenoFirmwareRules rules={image.length,{}};
        memcpy(rules.sha256,image.sha256,sizeof rules.sha256);
        NativeAdrenoFirmwareView view;
        const IOReturn result=NativeAdrenoFirmware::validate(image.bytes,image.length,&rules,&view);
        if(result!=kIOReturnSuccess) {
            adreno830_status.aux[0]|=A830S0FirmwareChecked;
            return refuse(failure,uint16_t(A830S0StepFirmware+i),A830ReasonFirmware,i,image.length,
                          pinnedPrefix(image.sha256),result);
        }
    }
    adreno830_status.aux[0]|=A830S0FirmwareChecked|A830S0FirmwareOk;
    return kIOReturnSuccess;
}

/* ===== S0: board inputs ============================================================================================== */
IOReturn stageInputs(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    IOReturn r=validateBoard(b,f);
    if(r!=kIOReturnSuccess)return r;
    Adreno830Status &s=adreno830_status;
    /* The bring-up profile, before any module reads it (the vote tables below may already depend on it), and the
     * performance knobs the RUN row will show. */
    adreno830_profile_value=b->knobs.profile;
    s.profile=uint8_t(b->knobs.profile);s.profile_set=1;
    adreno830_status_knobs(b->knobs.maxlevel,b->knobs.irq);
    NativeAdrenoMemory::setKopt(b->knobs.kopt);   /* before S3 reserves the pool and maintains it */
    /* cmd-db (4.1.1): aligned 32-bit copy into the static snapshot, then only the snapshot is parsed. */
    adreno830_status_step(A830S0StepCmdDb);
    if((r=mapWindow(A830WinCmdDb,b->cmd_db,f,A830S0StepMap))!=kIOReturnSuccess)return r;
    d->cmd_db_io={reinterpret_cast<void *>(uintptr_t(A830WinCmdDb)),rpmhRead,rpmhWrite,rpmhDelay};
    if(!cmdDbSnapshot) {
#ifdef ADRENO830_HOST_TEST
        cmdDbSnapshot=static_cast<Sm8750CmdDb *>(calloc(1,sizeof(*cmdDbSnapshot)));
#else
        cmdDbSnapshot=static_cast<Sm8750CmdDb *>(IOMallocZero(sizeof(*cmdDbSnapshot)));
#endif
        if(!cmdDbSnapshot)return refuse(f,A830S0StepCmdDb,A830ReasonCmdDb,b->cmd_db.phys,0,0,kIOReturnNoMemory);
    }
    int rc=Sm8750CmdDbCopy(&d->cmd_db_io,cmdDbSnapshot);
    if(rc==Sm8750RpmhOk)rc=Sm8750RpmhResourcesParse(cmdDbSnapshot,&d->rpmh);
    if(rc!=Sm8750RpmhOk)
        return refuse(f,A830S0StepCmdDb,A830ReasonCmdDb,b->cmd_db.phys,uint64_t(int64_t(rc)),d->rpmh.failed,kIOReturnNotReady);
    s.aux[0]|=A830Votes::statusAux(d->rpmh,s.aux);
    /* SMEM socinfo (4.1.2): only the two readable ranges are ever touched. */
    adreno830_status_step(A830S0StepSocInfo);
    if((r=mapWindow(A830WinSmem,b->smem,f,A830S0StepMap+1))!=kIOReturnSuccess)return r;
    const Sm8750SocInfoIo smem={reinterpret_cast<void *>(uintptr_t(A830WinSmem)),socRead};
    const Sm8750SocInfoStatus soc=Sm8750SocInfoRead(&smem,&d->soc);
    if(soc!=Sm8750SocInfoOk)
        return refuse(f,A830S0StepSocInfo,A830ReasonSocInfo,b->smem.phys+d->soc.last_offset,soc,0,kIOReturnNotReady);
    s.soc_id=d->soc.id;s.aux[0]|=A830S0SocId;
    if(!(d->soc.flags&Sm8750SocInfoFlagNoFeature)) {s.feature_code=d->soc.feature_code;s.aux[0]|=A830S0FeatureCode;}
    if(d->soc.id!=b->soc_id)return refuse(f,A830S0StepSocId,A830ReasonSocInfo,b->smem.phys,d->soc.id,b->soc_id,kIOReturnUnsupported);
    /* Speed-bin fuse (4.1.3): read and recorded; a failed read leaves the common table (no bin can match). */
    d->speed_bin=A830VotesNoFuse;
    if(mapWindow(A830WinQfprom,b->qfprom,f,A830S0StepMap+2)==kIOReturnSuccess) {
        const Sm8750SocInfoIo qfprom={reinterpret_cast<void *>(uintptr_t(A830WinQfprom)),socRead};
        uint32_t bin=0;
        if(Sm8750SpeedBinRead(&qfprom,b->qfprom_speedbin_offset,0,b->speedbin_bits,&bin)==Sm8750SocInfoOk) {
            d->speed_bin=bin;s.speed_bin=bin;s.aux[0]|=A830S0SpeedBin;
        }
    }
    *f={};
    /* The level table (4.1.4): the common levels, plus the matched bin's faster ones with pagani-gpu-speedbin=1. */
    adreno830_status_step(A830S0StepLevelTable);
    Sm8750GpuBin bins[Adreno830BinCount]={};
    const unsigned count=A830Votes::boardBins(*b,bins);
    const Sm8750SocInfoStatus selected=Sm8750GpuLevelsSelect(bins,count,d->speed_bin,d->soc.soc_code,int(b->knobs.speedbin),
                                                             &d->levels);
    if(selected!=Sm8750SocInfoOk || !d->levels.count || d->levels.count<b->common_level_count)
        return refuse(f,A830S0StepLevelTable,A830ReasonArgument,count,selected,b->common_level_count);
    uint32_t effPerf=b->knobs.perf;
    if(effPerf>d->levels.count) {
        const uint32_t reqPerf=effPerf;
        effPerf=d->levels.count;
#ifndef ADRENO830_HOST_TEST
        printf("ELDEN-A830: clamped perf opp %u -> %u for speed bin 0x%x\n",reqPerf,effPerf,d->speed_bin);
#else
        (void)reqPerf;
#endif
    }
    if(effPerf<1u)effPerf=1u;
    d->perf_level=uint8_t(effPerf);
    uint32_t effMax=b->knobs.maxlevel;
    if(effMax>d->levels.count)effMax=d->levels.count;
    d->max_level=uint8_t(effMax);
    if(d->max_level!=b->knobs.maxlevel)adreno830_status_knobs(d->max_level,b->knobs.irq);
    d->acd_enabled=b->knobs.acd!=0 && !(b->knobs.perf>d->levels.count && d->perf_level<10u);
    /* The GX/CX/dependency votes, the GMU bandwidth table and the ACD table, kept for every later GMU boot (4.7.7).
     * pagani-gpu-maxlevel: the annibale profile keeps the whole selected table too (A830VotesFullTable). */
    adreno830_status_step(A830S0StepVotes);
    const uint32_t options=((b->knobs.hfi&1u)?uint32_t(A830VotesLinuxDependency):0u)|
                           (d->max_level?uint32_t(A830VotesFullTable):0u);
    if((r=A830Votes::build(d->rpmh,*b,d->levels,options,&d->votes))!=kIOReturnSuccess)
        return refuse(f,A830S0StepVotes,A830ReasonCmdDb,d->votes.error_resource,
                      uint64_t(d->votes.error_step)<<16|(d->votes.error_value&0xffff),0,r);
    if(!A830Votes::levelAtOrAbove(d->votes,b->knobs.dcvs_min_mhz) || !A830Votes::levelAtOrBelow(d->votes,b->knobs.dcvs_max_mhz))
        return refuse(f,A830S0StepLevelTable,A830ReasonArgument,Adreno830KnobDcvsMax,b->knobs.dcvs_max_mhz,b->knobs.dcvs_min_mhz);
    /* gen80000_gmu.bin blocks (4.7.1): the PREALLOC requests size the GMU memory of S3. */
    adreno830_status_step(A830S0StepGmuImage);
    if((r=A830GmuFirmware::parse(b->gmu_fw.bytes,size_t(b->gmu_fw.length),&d->gmu_blocks))!=kIOReturnSuccess)
        return refuse(f,A830S0StepGmuImage,A830ReasonFirmware,0,r,0,r);
    return kIOReturnSuccess;
}

/* ===== S1: power ===================================================================================================== */
void bindGmuServices(Adreno830Device *d);
void recordTcs(const Sm8750RpmhResult &result)
{
    uint64_t &w=adreno830_status.aux[5];
    w=(w&(A830S1Power|A830S1Scm))|A830S1Tcs|
      A830StatusTcs(result.tcs>15?0xf:result.tcs,result.status,result.command[0],result.command[1],result.command[2]);
}
uint16_t powerReason(Sm8750GpuPowerStatus status)
{
    switch(status) {
    case Sm8750GpuPowerTimeout: return A830ReasonTimeout;
    case Sm8750GpuPowerUnexpectedState: return A830ReasonUnexpectedState;
    case Sm8750GpuPowerIoError: return A830ReasonReadback;
    default: return A830ReasonArgument;
    }
}
void recordPower(bool cm3Valid,uint32_t cm3)
{
    const Sm8750GpuPowerTrace &t=g830.power;
    const uint32_t step=t.step>Sm8750GpuStepBranches?uint32_t(Sm8750GpuStepBranches):t.step;
    const uint32_t pll=mapped(A830WinGpuCc)?rd(A830WinGpuCc,SM8750_GPUCC_PLL0_MODE):0;
    Adreno830Status &s=adreno830_status;
    s.aux[0]=(step&0xff)|uint64_t(t.block&0xff)<<8|(cm3Valid?1ull<<16:0)|uint64_t(cm3&1)<<17|uint64_t(t.offset)<<32;
    s.aux[1]=t.value|uint64_t(pll)<<32;
    s.aux[5]|=A830S1Power;
}
IOReturn mapPowerWindows(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    const struct {unsigned id;const Adreno830Window *window;} windows[]={
        {A830WinGpu,&b->gpu},{A830WinRscc,&b->rscc},{A830WinCxDbgc,&b->cx_dbgc},{A830WinCxMisc,&b->cx_misc},
        {A830WinGmu,&b->gmu},{A830WinGmuAo,&b->gmu_ao},{A830WinGpuCc,&b->gpucc},{A830WinGcc,&b->gcc},{A830WinSmmu,&b->smmu},
        {A830WinRscDrv2,&b->rsc_drv2}};
    for(const auto &w:windows) {
        const IOReturn r=mapWindow(w.id,*w.window,f,uint16_t(A830S1StepMap+w.id));
        if(r!=kIOReturnSuccess)return r;
    }
    /* Optional windows of later stages: absent or unmappable ones leave their feature off (TSENS cap, LLCC). */
    Adreno830Failure ignored={};
    if(b->tsens_tm.phys)mapWindow(A830WinTsensTm,b->tsens_tm,&ignored,0);
    if(b->knobs.llcc)
        for(unsigned i=0;i<Adreno830LlccWindows;++i)
            if(b->llcc[i].phys)mapWindow(A830WinLlcc0+i,b->llcc[i],&ignored,0);
    return kIOReturnSuccess;
}
IOReturn stagePower(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    Adreno830Status &s=adreno830_status;
    /* Optional first step (4.17 P3 row): tell the AOP the GPU ACD state before the first GMU boot, as KGSL does. With
     * pagani-gpu-qmp=1 the message is val 0 (ACD off); pagani-gpu-acd=1 sends val 1 and enables ACD (HFI M3 in S5) only
     * once the AOP took it. The result is recorded; it never fails the stage. */
    d->acd_ready=false;
    if((b->knobs.qmp || d->acd_enabled) && b->aoss_msgram.phys && b->ipcc.phys) {
        adreno830_status_step(A830S1StepQmp);
        Adreno830Failure ignored={};
        if(mapWindow(A830WinAossMsgram,b->aoss_msgram,&ignored,0)==kIOReturnSuccess &&
           mapWindow(A830WinIpcc,b->ipcc,&ignored,0)==kIOReturnSuccess) {
            d->qmp_msgram={reinterpret_cast<void *>(uintptr_t(A830WinAossMsgram)),rpmhRead,rpmhWrite,qmpDelay};
            d->qmp_ipcc={reinterpret_cast<void *>(uintptr_t(A830WinIpcc)),rpmhRead,rpmhWrite,qmpDelay};
            Sm8750AossQmpInit(&d->qmp,&d->qmp_msgram,uint32_t(b->aoss_msgram.bytes),&d->qmp_ipcc);
            /* One message at a time on the channel PaganiAdsp and PaganiWifi share: their lock word, a 3 s wait, then this message anyway. */
            bool qmpLocked=false;
            for(unsigned waited=0;waited<3000 && !qmpLocked;++waited) {
                uint32_t expected=0;
                qmpLocked=__atomic_compare_exchange_n(&sm8750_aoss_qmp_owner,&expected,uint32_t(Sm8750RpmhLockOwnerGpu),false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED);
                if(!qmpLocked)qmpDelay(nullptr,1000);
            }
            const int rc=Sm8750AossQmpSendAcdState(&d->qmp,d->acd_enabled?1:0);
            if(qmpLocked) {
                uint32_t expected=uint32_t(Sm8750RpmhLockOwnerGpu);
                __atomic_compare_exchange_n(&sm8750_aoss_qmp_owner,&expected,0u,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
            }
            s.qmp=uint8_t(Sm8750AossQmpStatusCode(rc));
            d->acd_ready=d->acd_enabled && rc==Sm8750AossQmpOk;
        } else s.qmp=A830QmpRefused;
    }
    IOReturn r=mapPowerWindows(d,f);
    if(r!=kIOReturnSuccess)return r;
    /* The host mx/cx votes (4.3.3), mx first when raising: the table top (pagani-gpu-rails=1, measured) or LOW_SVS. */
    adreno830_status_step(A830S1StepRails);
    d->drv2_io={reinterpret_cast<void *>(uintptr_t(A830WinRscDrv2)),rpmhRead,rpmhWrite,rpmhDelay};
    Sm8750RpmhHostInit(&d->host,&d->drv2_io,&d->rpmh);
    int rc=Sm8750RpmhHostRails(&d->host,int(b->knobs.rails));
    recordTcs(d->host.last);
    if(rc!=Sm8750RpmhOk)
        return refuse(f,A830S1StepRails,A830ReasonRpmh,d->host.last.step,uint64_t(int64_t(rc)),d->host.last.tcs,
                      rc==Sm8750RpmhTimeout?kIOReturnTimeout:kIOReturnIOError);
    /* GCC/GPU_CC power-up (4.2.1). */
    d->power_io={nullptr,powerRead,powerWrite,powerDelay};
    d->power={};
    const Sm8750GpuPowerStatus power=Sm8750GpuPowerOn(&d->power_io,&d->power);
    if(power!=Sm8750GpuPowerOk) {
        recordPower(false,0);
        const uint64_t base=d->power.block==Sm8750GpuGcc?b->gcc.phys:b->gpucc.phys;
        return refuse(f,uint16_t(d->power.step),powerReason(power),base+d->power.offset,d->power.value,0,
                      power==Sm8750GpuPowerTimeout?kIOReturnTimeout:kIOReturnIOError);
    }
    /* CX_MISC AHB timeouts (annibale kernel-sequences 2.3 step 8, section 14 row 6; ARCHITECTURE 4.4.2): HUB runs at 200 MHz
     * and the branches are on, so CX_AHB_{AON,GMU,CP,VBIF_SMMU,HOST}_CNTL get 0x1B12 (2^19 HUB cycles, about 2.6 ms, under the
     * 3.4 ms NOC limit) and a stuck AHB access ends in an AHB error instead of a hung bus. The annibale profile reads each one
     * back exactly (a830CxAhbTimeout); the design profile writes them only with pagani-gpu-ahbto=1 (M13 c), without read
     * back. CX_MISC keeps them while CX stays up; a wake after CX collapsed writes them again (opCxPowerOn). */
    if(adreno830_annibale() || b->knobs.ahbto) {
        adreno830_status_step(A830S1StepAhbTimeout);
        bindGmuServices(d);
        if((r=a830CxAhbTimeout(d->cx_timer))!=kIOReturnSuccess)
            return refuse(f,A830S1StepAhbTimeout,A830ReasonReadback,d->cx_timer.ahb_reg,d->cx_timer.ahb_read,
                          A830_CX_AHB_CNTL_VALUE,r);
    }
    /* CM3_SYSRESET: recorded only (expected 1; B1 writes it anyway, 4.2.1 step 10). */
    adreno830_status_step(A830S1StepCm3);
    recordPower(true,dwordOr(A8XX_GMUCX_CM3_SYSRESET,0));
    return kIOReturnSuccess;
}

/* ===== S2: secure CX ================================================================================================= */
IOReturn stageSecureCx(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    Adreno830Status &s=adreno830_status;
    if(!d->scm_mutex)d->scm_mutex=os().mutex_alloc?os().mutex_alloc():nullptr;
    /* Every SMC of the boot (this stage, the ZAP of S7, the SMMU aperture) goes through this table; the trace wraps it. */
    d->scm_ops={nullptr,traceAllowed && os().smc?scmTraceSmc:os().smc,scmNow,scmSleep,d->scm_mutex?scmLock:nullptr,
                d->scm_mutex?scmUnlock:nullptr,scmWait,scmWake};
    Sm8750ScmInit(&d->scm,&d->scm_ops);
    /* The TZ wait-queue interrupt before the first SMC (4.12.2, optional: without it GET_WQ_CTX is polled every 1 ms). */
    adreno830_status_step(A830S2StepWaitq);
    uint32_t queues=0,intid=0;
    Sm8750SmcResult info={};
    if(Sm8750ScmWaitqInfo(&d->scm,&queues,&intid,&info)!=Sm8750ScmOk || intid<32 || intid>=1020)intid=b->irq_scm_waitq;
    uint32_t readback=0;uint64_t router=0;
    const IOReturn attached=spiAttach(intid,true,Sm8750ScmWaitqIrq,&d->scm,&readback,&router);
    if(attached==kIOReturnSuccess && (readback&A830IrqReadbackMask)==A830IrqReadbackEdge)Sm8750ScmSetIrqAttached(&d->scm,1);
    else adreno830_status_irq_off(A830IrqOffScmWaitq);
    adreno830_status_step(A830S2StepProbe);
    uint32_t available=0;
    Sm8750ScmProbeGpu(&d->scm,&available);   /* recorded in scm.available */
    /* GPU_INIT_REGS(ALWAYS_EN | TSENSE_EN), once per boot (4.4.1): x0 0 or -4; x1 is not looked at. */
    adreno830_status_step(A830S2StepInitRegs);
    Sm8750SmcResult init={};
    const Sm8750ScmStatus scm=Sm8750ScmGpuInitRegs(&d->scm,A830_SCM_GPU_INIT_REQ,&init);
    s.aux[2]=uint64_t(init.x0);s.aux[3]=uint32_t(init.x1)|uint64_t(init.calls)<<32;s.aux[5]|=A830S1Scm;
    if(scm!=Sm8750ScmOk)
        return refuse(f,A830S2StepInitRegs,A830ReasonSmc,SM8750_SCM_GPU_INIT_REGS,uint64_t(init.x0),init.x1,
                      scm==Sm8750ScmTimeout?kIOReturnTimeout:kIOReturnIOError);
    /* Host CN0 (keepalive 0x60000001) and the DDR boot vote (pagani-gpu-ddr, level 11 measured), ACV BIT(0) (4.3.3). */
    adreno830_status_step(A830S2StepCn0);
    int rc=Sm8750RpmhHostCn0(&d->host);
    recordTcs(d->host.last);
    if(rc!=Sm8750RpmhOk)
        return refuse(f,A830S2StepCn0,A830ReasonRpmh,d->host.last.step,uint64_t(int64_t(rc)),d->host.last.tcs,kIOReturnIOError);
    adreno830_status_step(A830S2StepDdr);
    const uint32_t kbps=adreno830_ddr_kbps(b->knobs.ddr_boot);
    rc=Sm8750RpmhHostDdr(&d->host,kbps);
    recordTcs(d->host.last);
    if(rc!=Sm8750RpmhOk)
        return refuse(f,A830S2StepDdr,A830ReasonRpmh,d->host.last.step,uint64_t(int64_t(rc)),kbps,kIOReturnIOError);
    /* The software fuses, recorded only (a non-zero value also shows TZ ran INIT_REGS, 4.4.2). TCM_RET_CNTL read only. */
    adreno830_status_step(A830S2StepFuse);
    const uint32_t fuse=dwordOr(A8XX_CX_MISC_SW_FUSE_VALUE,0);   /* in this order (the trace shows it) */
    s.aux[4]=fuse|uint64_t(dwordOr(A8XX_CX_MISC_SW_FUSE_FREQ_LIMIT_STATUS,0))<<32;
    (void)dwordOr(A8XX_CX_MISC_TCM_RET_CNTL,0);
    return kIOReturnSuccess;
}

/* ===== S3: SMMU ====================================================================================================== */
IOReturn smmuFailure(Adreno830Failure *f,IOReturn r)
{
    const A830SmmuFailure &sf=g830.smmu.failure();
    return refuse(f,sf.step,sf.reason?sf.reason:A830ReasonSmmuRoute,sf.reg,sf.value,sf.expect,r);
}
IOReturn gmuMap(void *,NativeAdrenoVm *vm) {return g830.gmu_memory.mapInto(vm);}
/* A context bring-up failure: the programmer's own step (the 4.5.4 register steps) when the programmer failed, else the
 * context step under A830S3StepContext. */
IOReturn contextFailure(Adreno830Failure *f,const NativeAdrenoGmuContextReport &report,uint16_t bank,IOReturn r,
                        uint32_t programStep,uint32_t attachStep)
{
    if(report.step==programStep || report.step==attachStep) {
        const A830SmmuFailure &sf=g830.smmu.failure();
        if(sf.step)return smmuFailure(f,r);
    }
    const uint16_t reason=r==kIOReturnNoMemory || r==kIOReturnNoResources?A830ReasonNoMemory:A830ReasonSmmuRoute;
    return refuse(f,uint16_t(bank+A830S3StepContext),reason,report.step,uint64_t(uint32_t(r)),report.program.step,r);
}
IOReturn stageSmmu(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    Adreno830Status &s=adreno830_status;
    d->smmu_mmio={d->win[A830WinSmmu].base,size_t(d->win[A830WinSmmu].bytes)};
    IOReturn r=A830SmmuBindMmio(&d->smmu_mmio,&d->smmu_io);
    if(r!=kIOReturnSuccess)return refuse(f,A830S3StepIds,A830ReasonArgument,b->smmu.phys,b->smmu.bytes,0,r);
    traceBindSmmu(d);   /* A830Smmu copies the io in init: every SMMU access of the boot is traced from here on */
    if(!d->smmu_fault_call && os().call_allocate)d->smmu_fault_call=os().call_allocate(smmuFaultWork,nullptr);
    A830SmmuConfig config={};
    config.io=&d->smmu_io;config.phys=b->smmu.phys;
    config.platform={nullptr,smmuNow,smmuDelay,spiAttach,spiDisable,spiEnable,smmuFaultNotify,smmuAperture,smmuFences};
    config.actlr=b->knobs.actlr;config.cb_gpu=b->cb_gpu;config.cb_gmu=b->cb_gmu;
    config.slot_gpu=b->slot_gpu;config.slot_lpac=b->slot_lpac;config.slot_gmu=b->slot_gmu;
    config.sid_gpu=b->sid_gpu;config.sid_lpac=b->sid_lpac;config.sid_gmu=b->sid_gmu;
    for(unsigned i=0;i<4;++i)config.irq_cb[i]=b->irq_smmu_cb[i];
    config.irq_global=b->irq_smmu_global;config.status=&adreno830_status;
    if((r=d->smmu.init(config))!=kIOReturnSuccess)return refuse(f,A830S3StepIds,A830ReasonArgument,b->smmu.phys,r,0,r);
    /* 4.5.3: the read-only survey (IDs, CLIENTPD, no valid route to CB0/CB2 or SMR covering our SIDs, the slot choice). */
    adreno830_status_step(A830S3StepIds);
    A830SmmuSurvey survey={};
    r=d->smmu.survey(&survey);
    d->smmu.fillStatus(&s);
    s.smmu_slots=survey.slot_gpu|uint32_t(survey.slot_lpac)<<8|uint32_t(survey.slot_gmu)<<16;
    if(r!=kIOReturnSuccess)return smmuFailure(f,r);
    /* Steps 3 and 4: sACR CACHE_LOCK and sGFSR, written back and only recorded (the annibale profile of A830Smmu reads and
     * records them only, section 14 row 9). */
    adreno830_status_step(A830S3StepAcr);
    d->smmu.releaseCacheLock();
    adreno830_status_step(A830S3StepGfsr);
    d->smmu.clearGlobalFault();
    /* Both banks reset (SCTLR 0, FSR cleared) before their fault interrupts are attached (4.5.4). */
    adreno830_status_step(A830S3StepBankReset+A830S3Cb2);
    if((r=d->smmu.resetBank(b->cb_gmu))!=kIOReturnSuccess)return smmuFailure(f,r);
    adreno830_status_step(A830S3StepBankReset+A830S3Cb0);
    if((r=d->smmu.resetBank(b->cb_gpu))!=kIOReturnSuccess)return smmuFailure(f,r);
    adreno830_status_step(A830S3StepIrqs);
    d->smmu.attachIrqs();   /* 710/712, optional: failures are in irq_off and the banks are polled (annibale: never attached) */
    d->smmu_claimed=true;
    /* The write-combined BO pool (pagani-gpu-pool, 512 MiB) while memory is still unfragmented, before the context tables:
     * halved until a reservation succeeds, 64 MiB at least; none at all only costs scattered BOs (the GPU context keeps it). */
    adreno830_status_step(A830S3StepPool);
    const unsigned oas=survey.output_bits>40?40:survey.output_bits;
    /* When owned_coherent=1 with cohtest enabled, keep the contiguous BO pool write-back so level-2
     * IO-coherent user BOs allocate straight out of the 256 MiB contiguous pool (zero scattered 4 KiB
     * pages / SMMU span explosion). If S8 does not prove full coherence, probePolicy() converts it to WC. */
    const bool want_wc=!(b->knobs.cohtest && native_adreno_owned_coherent);
    uint32_t reserved=0;
    if(b->pool_mib && (r=NativeAdrenoMemory::reservePoolBestEffort(oas?oas:40,b->pool_mib,64,want_wc,&reserved))!=kIOReturnSuccess)
        return refuse(f,A830S3StepPool,A830ReasonNoMemory,0,b->pool_mib,reserved,r);
    /* The GMU context (CB2, slot 1, SID 5, ASID 3) with every region of the firmware's PREALLOC plan mapped: the GMU fetches
     * its code from DDR through it (4.7.1-4.7.2). */
    adreno830_status_step(A830S3StepContext+A830S3Cb2);
    NativeAdrenoGmuPlan plan={};
    if((r=A830GmuFirmware::plan(d->gmu_blocks,NativeAdrenoGmuPageBytes,&plan))!=kIOReturnSuccess)
        return refuse(f,A830S3StepContext+A830S3Cb2,A830ReasonFirmware,0,r,0,r);
    if((r=d->gmu_memory.allocate(plan,oas?oas:40))!=kIOReturnSuccess)
        return refuse(f,A830S3StepContext+A830S3Cb2,A830ReasonNoMemory,plan.count,r,plan.cache_bytes,r);
    const NativeAdrenoGmuContextConfig gmu={d->smmu.programmer(),b->cb_gmu,unsigned(b->cb_gmu)+1u,survey.slot_gmu,b->sid_gmu,0,
                                            gmuMap,nullptr};
    if((r=d->gmu_context.bringUp(gmu,nullptr,&d->gmu_report))!=kIOReturnSuccess)
        return contextFailure(f,d->gmu_report,A830S3Cb2,r,NativeAdrenoGmuContext::Program,NativeAdrenoGmuContext::Attach);
    /* The GPU context (CB0, slot 0, SID 0, ASID 1) with the BO pool reserved first, the TTBR1 guard, the LPAC stream (SID 1
     * on slot 3, before CP_SQE_CNTL = 1, 4.5.5) and the kernel buffers of 4.6.2. */
    adreno830_status_step(A830S3StepContext+A830S3Cb0);
    NativeAdrenoGpuContextConfig gpu={};
    gpu.programmer=d->smmu.programmer();gpu.bank=b->cb_gpu;gpu.asid=unsigned(b->cb_gpu)+1u;
    gpu.slot=survey.slot_gpu;gpu.lpac_slot=survey.slot_lpac;gpu.sid=b->sid_gpu;gpu.lpac_sid=b->sid_lpac;gpu.output_bits=0;
    gpu.aperture_gib=b->knobs.va;gpu.pool_mib=b->pool_mib;gpu.write_combined_pool=want_wc;
    if((r=d->gpu_context.bringUp(gpu,nullptr,&d->gpu_report))!=kIOReturnSuccess) {
        const uint16_t bank=d->gpu_report.step==NativeAdrenoGpuContext::Lpac?A830S3Lpac:A830S3Cb0;
        return contextFailure(f,d->gpu_report,bank,r,NativeAdrenoGpuContext::Program,NativeAdrenoGpuContext::Lpac);
    }
    /* The aperture the context built, in GiB, and its table pages (hex, as every trace value): pagani-gpu-va=16 falls back to 4 GiB
     * without a 34-bit UBS or the 32 MiB of tables. In both profiles: only the design profile's CB0 TCR (T0SZ 30) shows it otherwise,
     * the annibale profile writes T0SZ 25 for any aperture. */
    traceNote("gpu aperture GiB, table pages",2,d->gpu_context.apertureBytes()>>30,d->gpu_report.table_pages);
    if((r=d->gpu_context.buffers(d->buffers))!=kIOReturnSuccess)
        return refuse(f,A830S3StepContext+A830S3Cb0,A830ReasonNoMemory,NativeAdrenoGpuContext::Ready,r,0,r);
    /* 4.5.6: CP_SMMU_APERTURE for CB0, recorded only: on the S3 page (" AP<state>"), in one note per boot ("gpu aperture <state>
     * x0=<x0>"; the SCM lines of the trace go round the events ring long before anybody reads them) and on the meter line (M14 P0). */
    adreno830_status_step(A830S3StepAperture);
    d->smmu.grantAperture(b->cb_gpu);
    d->smmu.fillStatus(&s);
    int64_t x0=0;
    const uint32_t aperture=d->smmu.apertureState(&x0);
    adreno830_status_aperture(aperture);
    traceAperture(aperture,x0);
    printf("ELDEN-A830-APERTURE: state=%u x0=0x%llx\n",aperture,(unsigned long long)x0);
    return kIOReturnSuccess;
}

/* ===== S4: firmware memory =========================================================================================== */
void bindGmuServices(Adreno830Device *d)
{
    d->gmu_mmio={};
    const unsigned ids[A830GmuWindows]={A830WinGmu,A830WinGmuAo,A830WinRscc,A830WinGpu,A830WinCxMisc};
    for(unsigned i=0;i<A830GmuWindows;++i) {d->gmu_mmio.base[i]=d->win[ids[i]].base;d->gmu_mmio.bytes[i]=uint32_t(d->win[ids[i]].bytes);}
    A830GmuBindMmio(&d->gmu_mmio,&d->gmu_io);
    traceBindGmu(d);
    d->gmu_os={nullptr,gmuNow,gmuSleep,gmuDelay,gmuCounter,gmuIrqDisable,gmuIrqRestore};
    d->gmu_irq_ops={spiAttach,spiDisable,spiEnable,gmuWorkAllocate,gmuWorkKick};
    d->cx_timer.io=&d->gmu_io;d->cx_timer.os=&d->gmu_os;
}
IOReturn stageFirmware(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    Adreno830Status &s=adreno830_status;
    bindGmuServices(d);
    /* 4.4.2: the CX always-on counter seeded from the CPU counter, before the GMU firmware is loaded; once per boot (a830CxTimerSeed
     * is a no-op once seeded, so a recovery with CX up never reseeds it). */
    adreno830_status_step(A830S4StepTimer);
    IOReturn r;
    {   /* the seed times its own AO_COUNTER writes with interrupts off: no lines inside */
        TraceQuiet quiet("cx timer seed: AO_COUNTER 3d9e200/204 writes not logged");
        r=a830CxTimerSeed(d->cx_timer);
    }
    traceNote("cx timer seed",2,uint32_t(r),d->cx_timer.seeds);
    if(r!=kIOReturnSuccess)return refuse(f,A830S4StepTimer,A830ReasonUnexpectedState,A830_CX_MISC_PHYS+0x200,r,0,r);
    s.aux[0]=d->cx_timer.seed;s.aux[1]=d->cx_timer.skew;
    /* The DDR blocks of the GMU image into the regions CB2 maps; the log and HFI regions zeroed (the persistent one only at
     * allocation). The TCM blocks follow at B4 of every cold boot. */
    adreno830_status_step(A830S4StepGmuFirmware);
    A830GmuLoadCheck check={};
    if((r=A830GmuFirmware::load(d->gmu_blocks,d->gmu_io,d->gmu_memory,A830GmuLoadDdr,&check))!=kIOReturnSuccess) {
        /* The annibale profile compares every DDR block with the image (section 14 row 16): the word that differed. */
        if(check.mismatch || check.read_failed)
            return refuse(f,A830S4StepGmuFirmware,A830ReasonReadback,check.addr,check.read,check.expect,r);
        return refuse(f,A830S4StepGmuFirmware,r==kIOReturnBadArgument?A830ReasonFirmware:r==kIOReturnNotReady?A830ReasonNoMemory:
                      A830ReasonReadback,0,r,0,r);
    }
    d->gmu_memory.clear(1u<<NativeAdrenoGmuRegionLog|1u<<NativeAdrenoGmuRegionHfi);
    uint32_t tcm=0;
    for(uint32_t i=d->gmu_blocks.metadata;i<d->gmu_blocks.count;++i)
        if(d->gmu_blocks.block[i].target!=A830GmuTargetDdr)tcm+=d->gmu_blocks.block[i].size;
    s.aux[2]=d->gmu_blocks.count|uint64_t(d->gmu_memory.layout().cache_bytes)<<32;s.aux[4]=tcm;
    /* SQE and AQE without their first dword into the GPU buffers at 0x100000 / 0x180000 (4.9). */
    size_t sqe=0,aqe=0;
    adreno830_status_step(A830S4StepSqe);
    const NativeAdrenoGpuBuffer &sqeBuffer=d->buffers[GpuBufferSqe],&aqeBuffer=d->buffers[GpuBufferAqe];
    if((r=A830Cp::stageMicrocode(b->sqe_fw.bytes,b->sqe_fw.length,const_cast<void *>(sqeBuffer.cpu),size_t(sqeBuffer.bytes),&sqe))
       !=kIOReturnSuccess)
        return refuse(f,A830S4StepSqe,A830ReasonFirmware,sqeBuffer.iova,b->sqe_fw.length,sqeBuffer.bytes,r);
    adreno830_status_step(A830S4StepAqe);
    if((r=A830Cp::stageMicrocode(b->aqe_fw.bytes,b->aqe_fw.length,const_cast<void *>(aqeBuffer.cpu),size_t(aqeBuffer.bytes),&aqe))
       !=kIOReturnSuccess)
        return refuse(f,A830S4StepAqe,A830ReasonFirmware,aqeBuffer.iova,b->aqe_fw.length,aqeBuffer.bytes,r);
    s.aux[3]=sqe|uint64_t(aqe)<<32;
    /* The ring and memptrs (cleared by the ring object), and a zero power-up list page (filled after the ZAP, 4.11 step 10). */
    adreno830_status_step(A830S4StepBuffers);
    d->ring_io={nullptr,dwordWrite,dwordRead,dwordBarrier,nullptr,ahbFenceStatus,ringDelay};
    d->ring_cache={nullptr,nullptr,nullptr};
    d->clock={nullptr,clockNow,clockIdle};
    const NativeAdrenoGpuBuffer &ring=d->buffers[GpuBufferRing],&memptrs=d->buffers[GpuBufferMemptrs],&pwrup=d->buffers[GpuBufferPwrup];
    d->ring.setRingId(0);
    if(!d->ring.attached() &&
       (r=d->ring.attach(&d->ring_io,&d->ring_cache,const_cast<void *>(ring.cpu),size_t(ring.bytes),ring.iova,
                         const_cast<void *>(memptrs.cpu),size_t(memptrs.bytes),memptrs.iova))!=kIOReturnSuccess)
        return refuse(f,A830S4StepBuffers,A830ReasonArgument,ring.iova,r,0,r);
    d->ring.setTimestampsEnabled(true);
    const NativeAdrenoGpuBuffer &ring1=d->buffers[GpuBufferRing1],&memptrs1=d->buffers[GpuBufferMemptrs1];
    d->ring1.setRingId(1);
    if(!d->ring1.attached() && ring1.cpu && memptrs1.cpu &&
       (r=d->ring1.attach(&d->ring_io,&d->ring_cache,const_cast<void *>(ring1.cpu),size_t(ring1.bytes),ring1.iova,
                          const_cast<void *>(memptrs1.cpu),size_t(memptrs1.bytes),memptrs1.iova))!=kIOReturnSuccess)
        return refuse(f,A830S4StepBuffers,A830ReasonArgument,ring1.iova,r,0,r);
    if(d->ring1.attached())d->ring1.setTimestampsEnabled(true);
    /* Default to Level-0 hardware 2-ring preemption (mode=1: STOP|LEVEL(0), RB0 compositor + RB1 apps).
     * Proven 100% reliable (to=0) on A830 gen8_0_0 (0x44050001); Level-1 mid-IB1 modes (2/3/4) hit a
     * gen80000_sqe BR 0x10f->0x13b PC_BUSY restore hang on 2.7% of L1 restores and stay opt-in via a830-preempt=. */
    uint32_t preemptMode=A830PreemptLevel0;
#ifndef ADRENO830_HOST_TEST
    PE_parse_boot_argn("a830-preempt",&preemptMode,sizeof preemptMode);
#endif
    if(adreno830_bringup_lite())preemptMode=A830PreemptOff;
    const A830PreemptIo preemptIo={nullptr,dwordWrite,dwordRead,dwordBarrier,nullptr,ahbFenceStatus,ringDelay,envNowNs};
    if(d->ring1.attached()) {
        const IOReturn pr=d->preempt.init(preemptIo,&d->ring,&d->ring1,d->buffers,preemptMode);
        if(pr!=kIOReturnSuccess)printf("ELDEN-A830-PREEMPT: init FAIL err=0x%08x -> single-ring\n",uint32_t(pr));
    }
    memset(const_cast<void *>(pwrup.cpu),0,size_t(pwrup.bytes));
    __asm__ volatile("dsb sy" ::: "memory");
    return kIOReturnSuccess;
}

/* ===== S5: GMU and HFI =============================================================================================== */
enum : uint32_t {AnnibaleFirstVoteMhz=160};   /* annibale profile: the frequency of the first GX_BW_PERF_VOTE (6.1) */
uint8_t busOfLevel(uint8_t level)
{
    const A830VoteTables &v=g830.votes;
    return level>=1 && level<=v.levels?v.level[level-1].bus:2;
}
/* The late HFI drain's counters (A830HfiStats late_*, since the boot) into hfi_late (A830StatusLate packing). */
void recordLate()
{
    const A830HfiStats &st=g830.hfi.stats();
    adreno830_status.hfi_late=A830StatusLate(st.late_drains,st.late_messages,st.late_acks,st.late_errors);
}
/* annibale (field-notes 9-1, K/redwood_gpu_dispatch.c:166-178): the GMU often reports a failure after the driver stopped
 * waiting, so before a failure of S6-S8 or a hang verdict is written, its msg and dbg queues are read for 3 s more
 * (A830Hfi::drainLate; the design profile returns at once). Only while the GMU runs: one forced off or in reset sends nothing
 * (and after a CX collapse its registers are gone). A failed HFI command of S5 has drained itself. What it found goes to
 * hfi_late, which the S5, S6/S7 and S8 pages show. */
void drainHfiLate()
{
    if(g830.hfi_initialized && g830.gmu.booted())(void)g830.hfi.drainLate();
    recordLate();
}
/* The S5 page (Adreno830Status.h) and the GMU's global words: the annibale fields (TCM words read back at B4, GENERAL_11
 * before B6, RSC_STATUS0_DRV0 at B3) stay 0 in the design profile; the AO status is the sticky word the page shows. */
void recordGmu()
{
    Adreno830Status &s=adreno830_status;
    const A830GmuReport &r=g830.gmu.report();
    const A830Hfi &h=g830.hfi;
    auto u16=[](uint32_t v) {return uint64_t(v<0xffffu?v:0xffffu);};
    s.aux[0]=r.core|uint64_t(r.hfi)<<32;
    s.aux[1]=r.init_result|u16(r.init_us/1000)<<32|u16(r.tcm_verified)<<48;
    s.aux[2]=h.status(A830HfiM1Perf)|uint64_t(h.status(A830HfiM2Bw))<<16|uint64_t(h.status(A830HfiM6CoreFwStart))<<32|
             uint64_t(h.status(A830HfiM8Start))<<48;
    s.aux[3]=h.status(A830HfiM9Vote)|uint64_t(h.status(A830HfiM5Ifpc))<<16|uint64_t(r.oob_us)<<32;
    s.aux[4]=r.gx_pwrclk|uint64_t(r.rpmh_state)<<32;
    s.aux[5]=r.rsc_status|uint64_t(r.info_last)<<32;
    s.gmu_general11=r.general11;
    adreno830_status_sticky(A830StickyGmuAo,r.ao_last);
    recordLate();
}
IOReturn gmuFailure(Adreno830Failure *f,IOReturn r)
{
    const A830GmuFailure &gf=g830.gmu.failure();
    return refuse(f,gf.step,gf.reason?gf.reason:A830ReasonTimeout,gf.reg,gf.value,gf.expect,r);
}
IOReturn hfiFailure(Adreno830Failure *f,IOReturn r)
{
    const A830HfiFailure &hf=g830.hfi.failure();
    return refuse(f,hf.step,hf.reason?hf.reason:A830ReasonHfiStatus,hf.hdr,hf.value,hf.expect,hf.ior?hf.ior:r);
}
IOReturn bindGmu(Adreno830Device *d,Adreno830Failure *f)
{
    if(d->gmu_bound)return kIOReturnSuccess;
    const Adreno830Board *b=d->board;
    if(!d->hfi_mutex)d->hfi_mutex=os().mutex_alloc?os().mutex_alloc():nullptr;
    if(!d->hfi_mutex)return refuse(f,A830S5StepBind,A830ReasonNoMemory,0,0,0,kIOReturnNoMemory);
    d->hfi_io={nullptr,hfiRead,hfiWrite,hfiSleep,hfiNow,hfiLock,hfiUnlock,hfiFaulted};
    d->hfi.setIo(d->hfi_io);
    d->gx_voter={};d->gx_voter.drv2=&d->drv2_io;d->gx_voter.res=&d->rpmh;
    d->gmu_hooks={nullptr,hookResetQueues,hfiLock,hfiUnlock,hookDrainDebug,hookGmuFault,A830GmuGxVote,&d->gx_voter};
    A830GmuConfig config={};
    A830GmuDefaultConfig(&config);
    config.diag=b->knobs.diag;config.hfi_irq=b->irq_hfi;config.gmu_irq=b->irq_gmu;
    const IOReturn r=d->gmu.bind(d->gmu_io,d->gmu_os,config,&d->gmu_blocks,&d->gmu_memory,&d->gmu_hooks);
    if(r!=kIOReturnSuccess)return refuse(f,A830S5StepBind,A830ReasonArgument,0,r,0,r);
    d->gmu_bound=true;
    return kIOReturnSuccess;
}
IOReturn hfiInit(Adreno830Device *d,A830HfiLayout layout,Adreno830Failure *f)
{
    NativeAdrenoMemory *shared=d->gmu_memory.hfi();
    const IOReturn r=shared && shared->mapping()?
        d->hfi.init(static_cast<volatile uint32_t *>(shared->mapping()),NativeAdrenoGmuHfiIova,layout):kIOReturnNotReady;
    if(r!=kIOReturnSuccess)return refuse(f,A830S5StepHfiInit,A830ReasonArgument,NativeAdrenoGmuHfiIova,r,0,r);
    d->hfi_initialized=true;
    return kIOReturnSuccess;
}
/* One GMU start after the firmware DDR blocks are in place: B1-B8, the HFI start messages (M9 = level/bus), the host DDR
 * floor once per boot, OOB_GPU and the GX power confirmation, the GMU-side counters. *fatal (when not null) says a retry
 * cannot help: a host resource request (reason 22) or the GX confirmation (no GX register may be touched, 4.7.8). */
IOReturn gmuStartOnce(Adreno830Device *d,uint8_t level,uint8_t bus,bool ifpc,Adreno830Failure *f,bool *fatal)
{
    const Adreno830Board *b=d->board;
    if(fatal)*fatal=false;
    uint32_t init=0;
    IOReturn r=d->gmu.coldBoot(&init);
    if(r!=kIOReturnSuccess)return gmuFailure(f,r);
    /* 336/337 after B8 (4.12.2, optional: a failure is in irq_off and the fatal bits are polled). In the annibale profile
     * A830Gmu attaches neither and polls both (section 14 row 18). */
    if(!d->gmu.interruptsWired() && !d->gmu.interruptsOff()) {
        adreno830_status_step(A830S5StepIrqs);
        d->gmu.attachInterrupts(d->gmu_irq_ops);
    }
    A830HfiStartOptions options={};
    options.flags=A830HfiStartDefault|((b->knobs.hfi&2u)?A830HfiStartDeferStart:0u)|(ifpc?A830HfiStartIfpc:0u)|
                  (d->acd_ready && d->votes.acd_levels?A830HfiStartAcd:0u);
    options.level=level;options.bus=bus;options.ifpc_hysteresis=0x1680;options.hfi_version=d->gmu.report().hfi;
    adreno830_status_step(A830S5StepM1);
    if((r=d->hfi.start(d->votes,options))!=kIOReturnSuccess) {
        if(fatal)*fatal=d->hfi.failure().reason==A830ReasonGmuHostResource;
        return hfiFailure(f,r);
    }
    d->acd_running=(options.flags&A830HfiStartAcd)!=0;
    /* After the first GX_BW_PERF_VOTE answer: the host DDR floor (default = the boot level: nothing is sent), then the
     * software fuse once more (4.3.3, 4.7.6). */
    if(!d->floor_done) {
        adreno830_status_step(A830S5StepDdrFloor);
        if(b->knobs.ddr_floor<b->knobs.ddr_boot) {
            const int rc=Sm8750RpmhHostDdr(&d->host,adreno830_ddr_kbps(b->knobs.ddr_floor));
            if(rc!=Sm8750RpmhOk) {
                if(fatal)*fatal=true;
                return refuse(f,A830S5StepDdrFloor,A830ReasonRpmh,d->host.last.step,uint64_t(int64_t(rc)),
                              adreno830_ddr_kbps(b->knobs.ddr_floor),kIOReturnIOError);
            }
        }
        (void)dwordOr(A8XX_CX_MISC_SW_FUSE_VALUE,0);
        d->floor_done=true;
    }
    adreno830_status_step(A830S5StepOob);
    uint32_t ack=0;
    if((r=d->gmu.oobSet(&ack))!=kIOReturnSuccess)return gmuFailure(f,r);
    if(b->knobs.hfi&2u) {   /* KGSL non-hwsched order: START after the OOB (pagani-gpu-hfi bit1) */
        adreno830_status_step(A830S5StepM1+7);
        if((r=d->hfi.sendStart())!=kIOReturnSuccess)return hfiFailure(f,r);
    }
    adreno830_status_step(A830S5StepGx);
    if((r=d->gmu.waitGxOn(A830_T_GX_ON_US))!=kIOReturnSuccess) {
        if(fatal)*fatal=true;
        return gmuFailure(f,r);
    }
    adreno830_status_step(A830S5StepCounters);
    if((r=d->gmu.writeCounters())!=kIOReturnSuccess) {
        if(fatal)*fatal=true;
        return gmuFailure(f,r);
    }
    return kIOReturnSuccess;
}
IOReturn stageGmu(Adreno830Device *d,Adreno830Failure *f)
{
    Adreno830Status &s=adreno830_status;
    IOReturn r=bindGmu(d,f);
    if(r!=kIOReturnSuccess)return r;
    /* The HFI queues are built while the GMU is held in reset (4.7.5). */
    adreno830_status_step(A830S5StepHfiInit);
    A830HfiLayout layout=A830HfiLayoutLinux;
    if((r=hfiInit(d,layout,f))!=kIOReturnSuccess)return r;
    /* The level of the first GX_BW_PERF_VOTE (HFI M9): the board's initial level (design), or the 160 MHz level every K90
     * bin starts from (annibale: {1, 1, 2}, level 1 and its DDR level 2 on PKX110; kernel-sequences 6.1, section 14 rows 2
     * and 24). The DCVS starts from it in both profiles. */
    d->level=d->votes.initial?d->votes.initial:2;
    if(adreno830_annibale()) {
        const uint8_t slowest=A830Votes::levelAtOrAbove(d->votes,AnnibaleFirstVoteMhz);
        d->level=slowest?slowest:1;
    }
    d->bus=busOfLevel(d->level);
    /* B1-B8, M1..M9, OOB, GX: at most three cold boots with a forced power-off between them (4.7.3); the last failure keeps
     * its state for the diagnosis. Fix #1a: pass ifpc directly at boot so P2 comes up with zero mid-boot slumber cycle. */
    const bool ifpc=d->board->knobs.ifpc!=0;
    for(uint16_t attempt=1;;++attempt) {
        s.attempts=attempt;
        bool fatal=false;
        *f={};
        r=gmuStartOnce(d,d->level,d->bus,ifpc,f,&fatal);
        recordGmu();
        if(r==kIOReturnSuccess) {
            d->irq.setIfpc(ifpc);
            return kIOReturnSuccess;
        }
        if(fatal || attempt>=3) {
            if(ifpc)__atomic_fetch_add(&elden_a830_pwr_ifpc_fail,1u,__ATOMIC_RELAXED);
            return r;
        }
        /* Not one acknowledgement with the Linux queue layout: the KGSL layout on the next attempt (4.7.5). */
        const bool kgsl=layout==A830HfiLayoutLinux && f->step>=A830S5StepM1 && f->step<=A830S5StepM9 && !d->hfi.firstAckSeen();
        d->gmu.forceOff();
        d->hfi.stop();
        if(kgsl) {
            layout=A830HfiLayoutKgsl;
            Adreno830Failure ignored={};
            hfiInit(d,layout,&ignored);
        }
    }
}

/* ===== S6: command processor ========================================================================================= */
IOReturn cpFailure(Adreno830Failure *f,IOReturn r)
{
    const A830CpFailure &cf=g830.cp.failure();
    return refuse(f,cf.step,cf.reason?cf.reason:A830ReasonCpFault,cf.reg,cf.value,cf.expect,r);
}
/* A830CpHealth, the annibale profile's checks that need other modules (kernel-sequences 9.7 steps 5, 6, 9 and 10; A830Cp
 * calls neither with the MMIO lock held, the design profile never):
 *  - global_fault: sGFSR read through the SMMU window, never written back (the hypervisor emulates the global space and
 *    A830Smmu never stores it in this profile either); 0 on a completed read;
 *  - gmu_fault: one HFI-style poll as annibale makes in every round of its waits, GMU2HOST_INTR_INFO bit 15 (CM3 fault) or an
 *    NMI bit of CM3_FW_INIT_RESULT, read only (the interrupt bits stay for the HFI and pollFatal; 0xFFFFFFFF is no answer, as
 *    A830Gmu reads it), else a fatal bit a GMU top half or pollFatal already took (A830Gmu::fatalSeen). The nonzero result is
 *    the value the CP failure records: the INFO or INIT_RESULT word, 1 for the earlier fatal. */
int cpGlobalFault(void *,uint32_t *sgfsr)
{
    return g830.smmu_io.read32?g830.smmu_io.read32(g830.smmu_io.cookie,A830_SMMU_GR0_SGFSR,sgfsr):1;
}
int cpGmuFault(void *)
{
    uint32_t info=0,init=0;
    if(readDword(A8XX_GMUCX_GMU2HOST_INTR_INFO,&info) && info!=0xffffffffu && (info&A830_GMU2HOST_CM3_FAULT))
        return static_cast<int>(info);
    if(readDword(A8XX_GMUCX_CM3_FW_INIT_RESULT,&init) && init!=0xffffffffu && (init&A830_GMU_FW_INIT_NMI_MASK))
        return static_cast<int>(init);
    return g830.gmu.fatalSeen()?1:0;
}
IOReturn bindCp(Adreno830Device *d,Adreno830Failure *f)
{
    if(d->cp.attached())return kIOReturnSuccess;
    if(!d->mmio_mutex)d->mmio_mutex=os().mutex_alloc?os().mutex_alloc():nullptr;
    d->cp_io={nullptr,dwordWrite,dwordRead,dwordBarrier,cpSleep,cpDelay,cpNow,d->mmio_mutex?mmioLock:nullptr,
              d->mmio_mutex?mmioUnlock:nullptr};
    d->cp_smmu={nullptr,cpLpacRoute,cpRecordSticky};
    const IOReturn r=d->cp.attach(&d->cp_io,&d->ring,&d->cp_smmu);
    if(r!=kIOReturnSuccess)return refuse(f,A830S6StepAttach,A830ReasonArgument,0,r,0,r);
    const A830CpHealth health={nullptr,cpGlobalFault,cpGmuFault};
    d->cp.setHealth(&health);
    return kIOReturnSuccess;
}
/* hw_init, microcode bases, ring, SQE start and CP_ME_INIT (4.8, 4.9): the idle criterion within 2 s in the design profile;
 * annibale's criterion and its gates within 2000 polls of 100 us, 200 ms (kernel-sequences 9.7 step 9, section 14 row 33). */
IOReturn cpStartOnce(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    A830HwInitConfig config=A830HwInitDefaults();
    config.ubwc_mode=b->ubwc_mode;config.highest_bank_bit=b->highest_bank_bit;config.min_access_length=b->min_access_length;
    config.gmem_base=A830_GMEM_BASE;config.uche_trap_base=A830_UCHE_TRAP_ADDR;config.llcc_scid=d->llcc_scid;
    IOReturn r=d->cp.hwInit(config);
    if(r!=kIOReturnSuccess)return cpFailure(f,r);
    if((r=d->cp.loadMicrocode(GpuSqeIova,GpuAqeIova))!=kIOReturnSuccess)return cpFailure(f,r);
    const NativeAdrenoGpuBuffer &ring=d->buffers[GpuBufferRing],&memptrs=d->buffers[GpuBufferMemptrs];
    if((r=d->cp.startRing(ring.iova,ring.bytes,memptrs.iova))!=kIOReturnSuccess)return cpFailure(f,r);
    d->preempt.hwInit(d->gpu_context.vm()?d->gpu_context.vm()->ttbr0():0ull);
    uint32_t fence=0;
    if((r=d->cp.startCp(GpuPwrupIova,&fence))!=kIOReturnSuccess) {
        d->cp.dumpStall(&adreno830_status);
        return cpFailure(f,r);
    }
    return kIOReturnSuccess;
}
IOReturn stageCp(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    /* M11: the LLCC slices 9 (GPU) and 11 (GPUHTW), pagani-gpu-llcc=1 only; any failure leaves LLCC off (4.15). */
    d->llcc_scid=0;
    if(b->knobs.llcc && mapped(A830WinLlcc0) && mapped(A830WinLlccOr) && mapped(A830WinLlccAnd)) {
        adreno830_status_step(A830S6StepLlcc);
        d->llcc_io={nullptr,llccRead,llccWrite,llccDelay};
        if(Sm8750LlccProbe(&d->llcc_io,&d->llcc)==Sm8750LlccOk && Sm8750LlccEnableGpu(&d->llcc_io,&d->llcc)==Sm8750LlccOk) {
            const int scid=Sm8750LlccGpuScid(&d->llcc);
            d->llcc_scid=scid>0?uint32_t(scid):0;
        }
    }
    IOReturn r=bindCp(d,f);
    if(r!=kIOReturnSuccess)return r;
    adreno830_status_step(A830CpStepClearHalt);
    if((r=cpStartOnce(d,f))!=kIOReturnSuccess)return r;
    d->cp.dumpStall(&adreno830_status);   /* the S6 page: RPTR/WPTR, RBBM, SQE PCs (record) */
    return kIOReturnSuccess;
}

/* ===== S7: ZAP and secure exit ======================================================================================= */
IOReturn stageZap(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    adreno830_status_step(A830S7StepZapInit);
#ifndef ADRENO830_HOST_TEST
    const A830ZapMemoryOps *memory=EldenAdreno830MetalZapMemory();
#else
    const A830ZapMemoryOps *memory=nullptr;
#endif
    IOReturn r=d->zap.init(&d->scm,memory);
    if(r!=kIOReturnSuccess)return refuse(f,A830S7StepZapInit,A830ReasonArgument,0,r,0,r);
    /* 4.11 steps 1-7: MDT checks, metadata, PAS_INIT_IMAGE, MEM_SETUP, segment copy, AUTH_AND_RESET; once per boot. */
    adreno830_status_step(A830ZapStepParse);
    r=d->zap.load(b->zap_fw.bytes,size_t(b->zap_fw.length),b->zap.phys,b->zap.bytes);
    d->zap.noteStatus();
    if(r!=kIOReturnSuccess) {
        A830ZapFailure zf={};
        d->zap.failure(&zf);
        return refuse(f,zf.step,zf.reason?zf.reason:A830ReasonSmc,zf.reg,zf.value,zf.expect,r);
    }
    /* Steps 8-11: CP_SET_SECURE_MODE 0 and idle, RB_GC_GMEM_PROTECT, the power-up list (first time), HWCG. */
    adreno830_status_step(A830ZapStepSecureMode);
    if((r=d->cp.finishSecure(const_cast<void *>(d->buffers[GpuBufferPwrup].cpu),A830_T_CP_IDLE_US))!=kIOReturnSuccess) {
        d->cp.dumpStall(&adreno830_status);
        return cpFailure(f,r);
    }
    if(!adreno830_bringup_lite() && d->preempt.mode()!=A830PreemptOff) {
        const IOReturn pr=d->preempt.start(&d->cp,A830_T_CP_IDLE_US);
        if(pr!=kIOReturnSuccess) {
            printf("ELDEN-A830-PREEMPT: start FAIL err=0x%08x -> fallback single-ring\n",uint32_t(pr));
            d->preempt.disable();
        }
    }
    /* Step 12: OOB_GPU cleared in Design (0) and Native (2) so GMU IFPC/slumber power collapse can engage. */
    if(!adreno830_bringup_lite()) {
        adreno830_status_step(A830ZapStepOobClear);
        d->gmu.oobClear();
    }
    d->zap.noteStatus();
    return kIOReturnSuccess;
}

/* ===== S8: interrupts, fences, coherence ============================================================================= */
uint8_t faultCause(uint8_t kind)
{
    switch(kind) {
    case A830IrqFaultHang: return A830FaultHang;
    case A830IrqFaultCpHwError: return A830FaultCpHwError;
    case A830IrqFaultWatchdog: return A830FaultWatchdog;
    case A830IrqFaultGmu: return A830FaultGmu;
    case A830FaultWptr: return A830FaultWptrFence;
    case A830IrqFaultSelfTest: return A830FaultSelfTest;
    default: return A830FaultHfi;
    }
}
void irqDeviceLost(void *,const A830FaultReport *report)
{
    g830.recovery.report(faultCause(report->kind),report->detail);
}
void hookGmuFault(void *,uint16_t reason,uint32_t info,uint32_t ao)
{
    const uint8_t cause=(ao&1u) && reason!=A830ReasonF2hError?A830FaultGmuWatchdog:A830FaultGmu;
    g830.recovery.report(cause,uint64_t(info)|uint64_t(ao)<<32);
}
void irqRetire(void *,uint32_t) {native_adreno_retire_completed();}
void irqSmmuSnapshot(void *,uint32_t *fsr,uint64_t *far)
{
    const uint64_t cb=g830.smmu.contextOffset(g830.board->cb_gpu);
    *fsr=smmuRead(uint32_t(cb+A830_SMMU_CB_FSR));
    *far=smmuFar(cb);
}
void irqErrorNoted(void *,uint32_t) {}
void irqPreemptSw(void *) {g830.preempt.onSwIrq();}
void irqPreemptRetire(void *) {g830.preempt.onRetire();}
/* The self-test's view of the GPU address space (V4 and V9, 4.14.2): one cacheable probe page at a time, mapped at a fixed
 * kernel address below the GMEM window. */
enum : uint64_t {ProbeIova=0x00310000};
IOReturn probeAllocate(void *,A830SelfTestPage *page)
{
    for(auto &memory:g830.probe)
        if(!memory.backed()) {
            const unsigned bits=g830.gpu_context.outputBits();
            const IOReturn r=memory.allocate(NativeAdrenoGmuPageBytes,bits?bits:40,true,NativeAdrenoGmuPageBytes);
            if(r!=kIOReturnSuccess)return r;
            page->cpu=static_cast<volatile uint32_t *>(memory.mapping());
            page->physical=memory.spans()?memory.spans()[0].physical:0;
            page->owner=&memory;
            return page->cpu?kIOReturnSuccess:kIOReturnNoMemory;
        }
    return kIOReturnNoResources;
}
void probeRelease(void *,A830SelfTestPage *page)
{
    if(page->owner)static_cast<NativeAdrenoMemory *>(page->owner)->release();
    page->owner=nullptr;page->cpu=nullptr;
}
IOReturn probeMap(void *,A830SelfTestPage *page,unsigned mode)
{
    NativeAdrenoVm *vm=g830.gpu_context.vm();
    if(!vm || !page->owner)return kIOReturnNotReady;
    unsigned permissions=ArmSmmu4KRead,writeback=0,shareability=2;
    if(mode==A830SelfTestMapCoherentRo) {writeback=1;shareability=3;}
    else if(mode==A830SelfTestMapCoherentRw) {permissions|=ArmSmmu4KWrite;writeback=1;shareability=3;}
    const bool walk=vm->tableWalkCoherent();
    if(mode==A830SelfTestMapCachedTable)vm->setTableWalkCoherent(true);   /* V4: the new leaf with dsb ishst only */
    page->iova=ProbeIova+uint64_t(mode)*NativeAdrenoGmuPageBytes;
    const IOReturn r=vm->map(static_cast<NativeAdrenoMemory *>(page->owner),0,page->iova,permissions,writeback,shareability,
                             &page->handle);
    if(mode==A830SelfTestMapCachedTable)vm->setTableWalkCoherent(walk);
    return r;
}
IOReturn probeUnmap(void *,A830SelfTestPage *page)
{
    NativeAdrenoVm *vm=g830.gpu_context.vm();
    return vm?vm->unmap(page->handle):kIOReturnNotReady;
}
void probeMaintain(void *,A830SelfTestPage *page,unsigned op)
{
    const NativeAdrenoCacheOperation operation=op==A830SelfTestClean?NativeAdrenoClean:
        op==A830SelfTestInvalidate?NativeAdrenoInvalidate:NativeAdrenoCleanInvalidate;
    NativeAdrenoMaintainOwnedPages(const_cast<uint32_t *>(page->cpu),NativeAdrenoGmuPageBytes,operation);
}
uint32_t probeFaults(void *,uint64_t *far)
{
    const uint64_t cb=g830.smmu.contextOffset(g830.board->cb_gpu);
    const uint32_t fsr=smmuRead(uint32_t(cb+A830_SMMU_CB_FSR))&A830_SMMU_FSR_FAULT_MASK;
    if(fsr) {
        if(far)*far=smmuFar(cb);
        smmuWrite(uint32_t(cb+A830_SMMU_CB_FSR),fsr);
        adreno830_status_sticky(A830StickyCb0Fsr,fsr);
    }
    return fsr;
}
void probePolicy(void *,const A830CoherenceResult *result)
{
    NativeAdrenoVm::setCoherence(result->level);
    adreno830_status.coh_limit=result->limit;
    /* M10 (4.6.1): a proved coherent table walk publishes page-table changes with dsb ishst only. */
    if(result->tables_cacheable && g830.gpu_context.vm())g830.gpu_context.vm()->setTableWalkCoherent(true);
    /* If S3 left the contiguous BO pool write-back for owned_coherent=1, convert it to write-combined
     * whenever S8 did not prove full level-2 coherence (or owned_coherent is disabled). */
    if(native_adreno_wc_enabled && (!native_adreno_owned_coherent || result->level<NativeAdrenoCoherenceCached))
        (void)NativeAdrenoMemory::writeCombinePool();
}
IOReturn ringSubmit(void *ring,const uint32_t *words,size_t count,uint32_t *fence)
{
    return static_cast<NativeAdrenoRing *>(ring)->submit(words,count,fence);
}
uint64_t aoCounter(void *timer)
{
    uint64_t ticks=0;
    return static_cast<NativeAdrenoTimer *>(timer)->read(&ticks)==kIOReturnSuccess?ticks:0;
}
IOReturn selfTestRecover(void *,uint16_t)
{
    return g830.recovery.recover(A830FaultSelfTest,0);
}
/* S8 of the annibale profile (kernel-sequences section 14 row 36, first round): 332 is not attached (the K90 port wires no
 * GPU, GMU or SMMU interrupt, and A830Cp leaves RBBM_INT_0_MASK at 0 there), so it cannot be a gate. This is
 * A830SelfTest::run without its attach step: CP_MEM_WRITE passes on the fence its waiter polls (16 ms slice) and on the
 * scratch read-back, while its interrupt criteria (count + 1, woken by the interrupt) are only recorded; the counters and
 * the coherence checks follow as in run(). Attaching 332 is the later single variable: pagani-gpu-irq=1 attaches it first
 * (A830Irq unmasks the fence interrupt only, own_mask) and keeps it when the CP_MEM_WRITE check also met the interrupt
 * criteria; a refused attach (irq_off bit 0 already set) or missed criteria (A830Irq::fallBack) leave the polled fences of
 * the first round, and S8 goes on either way. */
IOReturn selfTestPolled(Adreno830Device *d,A830SelfTest &test,const A830SelfTestEnv &env,A830SelfTestFailure *failure)
{
    A830SelfTestReport &report=d->selftest;
    report={};*failure={};
    if(d->board->knobs.irq) {
        adreno830_status_step(A830S8StepAttach);
        report.attach_result=uint32_t(d->irq.attach(d->board->irq_gpu));
    }
    const bool live=d->irq.attached() && !d->irq.off();
    IOReturn r=test.memWrite(env.scratch_iova+A830SelfTestScratchMemWrite,env.scratch+A830SelfTestScratchMemWrite/4,
                             A830SelfTestScratchValue,&report,failure);
    if(r!=kIOReturnSuccess && (failure->step==A830S8StepIrq || failure->step==A830S8StepWake)) {
        if(live)d->irq.fallBack();   /* attached, but its fence interrupt did not arrive or did not wake the waiter */
        r=kIOReturnSuccess;*failure={};
    }
    test.timestamps(&report.cp_counter,&report.ao_counter);
    if(r==kIOReturnSuccess)r=test.coherence(env.cohtest,&report.coherence,failure,&report.recovered);
    else {report.coherence.limit=A830CoherenceOff;report.coherence.level=A830CoherenceOff;}
    A830SelfTest::record(report);
    a830_selftest_last=report;
    return r;
}
void bindPower(Adreno830Device *d);
IOReturn stageFence(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    adreno830_status_step(A830S8StepStart);
    A830IrqConfig irq={};
    irq.gpu=traceIrqWindow(0,A830WinGpu,a830MmioDirect(d->win[A830WinGpu].base));
    irq.gmu=traceIrqWindow(1,A830WinGmu,a830MmioDirect(d->win[A830WinGmu].base));
    irq.cx_misc=traceIrqWindow(2,A830WinCxMisc,a830MmioDirect(d->win[A830WinCxMisc].base));
    irq.platform=nullptr;irq.fence=&d->fence;
    irq.hooks={nullptr,d->mmio_mutex?mmioLock:nullptr,d->mmio_mutex?mmioUnlock:nullptr,irqRetire,irqDeviceLost,irqSmmuSnapshot,
               irqErrorNoted,irqPreemptSw,irqPreemptRetire};
    /* Annibale lite with pagani-gpu-irq=1: hw_init masked every RBBM IRQ, so A830Irq owns fence-only mask.
     * Design (0) and Native (2) unmask full A8XX_INT_MASK in hw_init, so own_mask stays 0. */
    irq.own_mask=adreno830_bringup_lite() && b->knobs.irq?uint32_t(A830_INT_MASK_FENCE_ONLY):0u;
    IOReturn r=d->irq.start(irq);
    if(r!=kIOReturnSuccess)return refuse(f,A830S8StepStart,A830ReasonNoMemory,0,r,0,r);
    /* Fix #1a: ensure IRQ IFPC keepAlive state matches S5 GMU boot before 332 is attached. */
    d->irq.setIfpc(b->knobs.ifpc!=0);
    const A830FenceConfig fence={static_cast<volatile uint32_t *>(const_cast<void *>(d->buffers[GpuBufferMemptrs].cpu)),&d->irq,
                                 0,0,0};
    if((r=d->fence.start(fence))!=kIOReturnSuccess)return refuse(f,A830S8StepStart,A830ReasonNoMemory,1,r,0,r);
    if(d->buffers[GpuBufferMemptrs1].cpu)
        d->fence.setSecondaryMemptrs(static_cast<volatile uint32_t *>(const_cast<void *>(d->buffers[GpuBufferMemptrs1].cpu)));
    /* The completion waits, and the queue meter's stamp of every fenced submission (ARCHITECTURE 4.13.5). */
    const NativeAdrenoRingWaiter waiter={&d->fence,A830Fence::ringWaiter,A830Fence::ringStamp};
    d->ring.setWaiter(&waiter);
    if(d->ring1.attached()) {
        const NativeAdrenoRingWaiter waiter1={&d->fence,A830Fence::ring1Waiter,nullptr};
        d->ring1.setWaiter(&waiter1);
    }
    /* The GMU AO counter for GetTimestamp and the S8 counter comparison (1.3 #5). */
    adreno830_status_step(A830S8StepTimer);
    d->time_io={nullptr,timeRead};
    if(!d->timer.attached() && (r=d->timer.attach(&d->time_io,NativeAdrenoTimeGmu))!=kIOReturnSuccess)
        return refuse(f,A830S8StepTimer,A830ReasonArgument,b->gmu.phys+NativeAdrenoTimer::gmuLowOffset(),r,0,r);
    /* The minimal recovery (M10) exists from here on: a V9b/V9c timeout of a cohtest image recovers instead of stopping. */
    bindPower(d);
    /* 332 (the only hard interrupt dependency), CP_MEM_WRITE with an IRQ fence, the counters, V4 and V9a; V9b/V9c only with
     * pagani-gpu-cohtest=1 (4.14.2). The annibale profile leaves 332 out and runs the same checks on polled fences
     * (pagani-gpu-irq=1: 332 attached first, kept only when its fence interrupt works; selfTestPolled). */
    A830SelfTestEnv env={};
    env.irq=&d->irq;env.fence=&d->fence;env.ring=&d->ring;env.submit=ringSubmit;
    env.scratch=static_cast<volatile uint32_t *>(const_cast<void *>(d->buffers[GpuBufferScratch].cpu));
    env.scratch_iova=GpuScratchIova;
    env.vm={nullptr,probeAllocate,probeRelease,probeMap,probeUnmap,probeMaintain,probeFaults,probePolicy};
    env.timer=&d->timer;env.ao_counter=aoCounter;
    env.recovery=nullptr;env.recover=selfTestRecover;
    env.coherent=b->knobs.coherent;env.coherent_given=(b->flags&(1u<<Adreno830KnobCoherent))!=0;
    env.cohtest=b->knobs.cohtest!=0;env.timeout_us=0;
    A830SelfTest test(env);
    A830SelfTestFailure failure={};
    /* Fix #1a: S7 cleared OOB_GPU in Design/Native; while boot-time IFPC is active, hold OOB_GPU across S8
     * (irq.attach RBBM reads/writes and timestamps CP_ALWAYS_ON_COUNTER) so GX cannot collapse mid-selftest. */
    bool heldOob=false;
    if(b->knobs.ifpc && !adreno830_bringup_lite()) {
        uint32_t oobAck=0;
        if((r=d->gmu.oobSet(&oobAck))!=kIOReturnSuccess) {
            __atomic_fetch_add(&elden_a830_pwr_ifpc_fail,1u,__ATOMIC_RELAXED);
            return gmuFailure(f,r);
        }
        heldOob=true;
    }
    r=adreno830_bringup_lite()?selfTestPolled(d,test,env,&failure):test.run(b->irq_gpu,&d->selftest,&failure);
    if(heldOob)d->gmu.oobClear();
    if(r!=kIOReturnSuccess)
        return refuse(f,failure.step,failure.reason?failure.reason:A830ReasonIrqWiring,failure.reg,failure.value,failure.expect,r);
    /* 112 (GPU_CC frequency-limit events), optional. */
    adreno830_status_step(A830S8StepCxHost);
    d->irq.attachCxHost(b->irq_cx_host);
    return kIOReturnSuccess;
}

/* ===== S9: Metal service ============================================================================================= */
IOReturn stageMetal(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    Adreno830Status &s=adreno830_status;
    /* DeviceInfo of ARCHITECTURE 6.4. */
    adreno830_status_step(A830S9StepInfo);
    NativeAdrenoAbiDeviceInfo &info=d->info;
    info={};
    info.chip_id=b->chip_id;info.gmem_bytes=A830_GMEM_BYTES;info.gmem_base=A830_GMEM_BASE;info.uche_trap_base=A830_UCHE_TRAP_ADDR;
    info.va_start=A830_GPU_VA_CLIENT_BASE;
    /* The aperture the GPU context actually built (pagani-gpu-va=16 falls back to 4 GiB without a 34-bit UBS or its 32 MiB of tables):
     * the publish shell picks its client windows from this VA (NativeAdrenoClientWindowsFor). */
    const uint64_t aperture=d->gpu_context.apertureBytes();
    info.va_size=(aperture>A830_GPU_VA_CLIENT_END_4G?A830_GPU_VA_CLIENT_END_16G:b->knobs.va==2?A830_GPU_VA_CLIENT_END_2G:
        A830_GPU_VA_CLIENT_END_4G)-A830_GPU_VA_CLIENT_BASE;
    info.highest_bank_bit=b->highest_bank_bit;info.ubwc_swizzle=A830_UBWC_SWIZZLE;info.macrotile_mode=A830_UBWC_MACROTILE_MODE;
    info.ubwc_version=b->ubwc_mode;
    info.flags=NativeAdrenoDeviceClientIova|(d->selftest.coherence.level>=A830CoherenceFull?NativeAdrenoDeviceCachedCoherent:0u);
    info.reserved=0;
    adreno830_status_step(A830S9StepSubmit);
    NativeAdrenoVm *vm=d->gpu_context.vm();
    IOReturn r=d->submit.attach(vm,&d->ring);
    if(r!=kIOReturnSuccess)return refuse(f,A830S9StepSubmit,A830ReasonPublish,0,r,0,r);
    if(d->ring1.attached())d->submit.attachSecondaryRing(&d->ring1);
    /* Install the live fence sources before per-process table self-test so probe VM unmaps see completed fences. */
    if(d->ring.memptrs())vm->setFenceSource(d->ring.memptrs()+1);
    if(d->ring1.attached() && d->ring1.memptrs())vm->setSecondaryFenceSource(d->ring1.memptrs()+1);
    /* Phase 2A: enable & self-test per-process SMMU Stage-1 TTBR0 switching (Mode 2 CP_SMMU_TABLE_UPDATE -> Mode 1 CPU fallback). */
    {
        uint32_t ppMode=1;
        PE_parse_boot_argn("a830-pp",&ppMode,sizeof ppMode);
        if(ppMode==0) {
            printf("ELDEN-A830-TTBR0: disabled by boot-arg (a830-pp=0)\n");
        } else {
            auto writeTtbr0Cb=[](void *cookie,uint64_t ttbr0) -> IOReturn {
                return static_cast<NativeAdrenoGpuContext *>(cookie)->writeTtbr0(ttbr0);
            };
            int64_t apX0=0;
            const uint32_t apState=d->smmu.apertureState(&apX0);
            IOReturn swErr=d->gpu_context.enableSwitching();
            NativeAdrenoProcessVm *probe=nullptr;
            if(!swErr)swErr=d->gpu_context.createVm(&probe);
            if(swErr || !probe) {
                printf("ELDEN-A830-TTBR0: init FAIL err=0x%08x ap=%u\n",uint32_t(swErr),apState);
                d->gpu_context.disableSwitching();
            } else {
                const uint64_t targetIova=0x40000000ull,ibIova=0x40010000ull;
                const uint32_t kMagic=0xCAFE23A0u;
                NativeAdrenoMemory targetPage,ibPage;
                uint64_t targetHandle=0,ibHandle=0;
                const unsigned oas=d->gpu_context.outputBits();
                IOReturn prep=targetPage.allocate(4096,oas,true,4096);
                if(!prep)prep=targetPage.makeWriteCombined();
                if(!prep)prep=ibPage.allocate(4096,oas,true,4096);
                if(!prep)prep=ibPage.makeWriteCombined();
                if(!prep)prep=probe->vm()->map(&targetPage,0,targetIova,ArmSmmu4KRead|ArmSmmu4KWrite,0,2,&targetHandle);
                if(!prep)prep=probe->vm()->map(&ibPage,0,ibIova,ArmSmmu4KRead,0,2,&ibHandle);
                bool passed=false;
                unsigned activeMode=0;
                uint32_t seenVal=0,seenFsr=0;
                uint64_t hwTtbr0=0;
                if(!prep) {
                    volatile uint32_t *tcpu=static_cast<volatile uint32_t *>(targetPage.mapping());
                    volatile uint32_t *icpu=static_cast<volatile uint32_t *>(ibPage.mapping());
                    uint32_t hdrWrite=0,hdrWait=0;
                    AdrenoPM4Type7(A8XX_PM4_CP_MEM_WRITE,3,&hdrWrite);
                    AdrenoPM4Type7(A8XX_PM4_CP_WAIT_MEM_WRITES,0,&hdrWait);
                    icpu[0]=hdrWrite;
                    icpu[1]=uint32_t(targetIova);
                    icpu[2]=uint32_t(targetIova>>32);
                    icpu[3]=kMagic;
                    icpu[4]=hdrWait;
                    const NativeAdrenoSubmitBuffer ib={ibHandle,ibIova,20};
                    /* Hold OOB_GPU across S9 direct TTBR0 probe submits while IFPC is active
                     * (S8 released OOB_GPU on exit, and d->submit.submit bypasses publish power acquire). */
                    bool heldS9Oob=false;
                    if(b->knobs.ifpc && !adreno830_bringup_lite()) {
                        uint32_t s9OobAck=0;
                        if(d->gmu.oobSet(&s9OobAck)==kIOReturnSuccess)heldS9Oob=true;
                        else __atomic_fetch_add(&elden_a830_pwr_ifpc_fail,1u,__ATOMIC_RELAXED);
                    }
                    auto runMode=[&](unsigned mode) -> bool {
                        *tcpu=0x11223344u;
                        __asm__ volatile("dsb sy" ::: "memory");
                        (void)probeFaults(nullptr,nullptr);
                        if(d->submit.setTableSwitching(mode,writeTtbr0Cb,&d->gpu_context)!=kIOReturnSuccess)return false;
                        uint32_t fence=0;
                        IOReturn sr=d->submit.submit(probe->vm(),&ib,1,0,&fence,nullptr,0,NativeAdrenoRingSourceKernel,true);
                        if(!sr && fence)sr=d->submit.wait(fence,&d->clock,500000);
                        __asm__ volatile("dsb sy" ::: "memory");
                        seenVal=*tcpu;
                        (void)d->gpu_context.readTtbr0(&hwTtbr0);
                        seenFsr=d->smmu.readFsr(b->cb_gpu)&A830_SMMU_FSR_FAULT_MASK;
                        if(seenFsr)(void)probeFaults(nullptr,nullptr);
                        (void)d->submit.forgetVm(probe->vm(),&d->clock,500000);
                        return !sr && seenVal==kMagic && hwTtbr0==probe->ttbr0() && seenFsr==0;
                    };
                    if(ppMode!=2 && apState==1) {
                        if(runMode(2)) {passed=true;activeMode=2;}
                        else {
                            printf("ELDEN-A830-TTBR0: mode=2 probe FAIL asid=%u val=0x%08x ttbr0=0x%llx/0x%llx fsr=0x%x -> trying mode=1\n",
                                probe->asid(),seenVal,(unsigned long long)hwTtbr0,(unsigned long long)probe->ttbr0(),seenFsr);
                        }
                    }
                    if(!passed) {
                        if(runMode(1)) {passed=true;activeMode=1;}
                    }
                    /* Gen8 2-ring hardware preemption boot self-test: prove RB0->RB1 and RB1->RB0 CP_SW round-trip before publishing Metal. */
                    if(passed && activeMode==2 && d->preempt.active()) {
                        *tcpu=0x55667788u;
                        __asm__ volatile("dsb sy" ::: "memory");
                        (void)probeFaults(nullptr,nullptr);
                        uint32_t rb1Fence=0,rb0Fence=0;
                        IOReturn sr1=d->submit.submit(probe->vm(),&ib,1,1,&rb1Fence,nullptr,0,NativeAdrenoRingSourceExternal,false);
                        if(!sr1 && rb1Fence)sr1=d->submit.wait(rb1Fence,&d->clock,500000);
                        __asm__ volatile("dsb sy" ::: "memory");
                        const uint32_t val1=*tcpu;
                        const uint32_t fsr1=d->smmu.readFsr(b->cb_gpu)&A830_SMMU_FSR_FAULT_MASK;
                        if(fsr1)(void)probeFaults(nullptr,nullptr);
                        *tcpu=0x99AABBCCu;
                        __asm__ volatile("dsb sy" ::: "memory");
                        IOReturn sr0=kIOReturnError;
                        uint32_t val0=0,fsr0=0;
                        if(!sr1 && val1==kMagic && !fsr1) {
                            sr0=d->submit.submit(probe->vm(),&ib,1,0,&rb0Fence,nullptr,0,NativeAdrenoRingSourceKernel,true);
                            if(!sr0 && rb0Fence)sr0=d->submit.wait(rb0Fence,&d->clock,500000);
                            __asm__ volatile("dsb sy" ::: "memory");
                            val0=*tcpu;
                            fsr0=d->smmu.readFsr(b->cb_gpu)&A830_SMMU_FSR_FAULT_MASK;
                            if(fsr0)(void)probeFaults(nullptr,nullptr);
                        }
                        (void)d->submit.forgetVm(probe->vm(),&d->clock,500000);
                        const A830PreemptStats ps=d->preempt.stats();
                        const bool pPass=!sr1 && !sr0 && (rb1Fence>>31)==1u && (rb0Fence>>31)==0u &&
                            val1==kMagic && val0==kMagic && fsr1==0 && fsr0==0 && ps.sw_irqs>=2 && ps.faults==0;
                        printf("ELDEN-A830-PREEMPT: selftest %s mode=%u sr1=0x%x f1=0x%x v1=0x%x sr0=0x%x f0=0x%x v0=0x%x fsr=0x%x/0x%x sw=%llu r0to1=%llu r1to0=%llu faults=%u\n",
                            pPass?"PASS":"FAIL",d->preempt.mode(),uint32_t(sr1),rb1Fence,val1,uint32_t(sr0),rb0Fence,val0,
                            fsr1,fsr0,(unsigned long long)ps.sw_irqs,(unsigned long long)ps.rb0_to_rb1,
                            (unsigned long long)ps.rb1_to_rb0,ps.faults);
                        if(!pPass)d->preempt.disable();
                    }
                    if(heldS9Oob)d->gmu.oobClear();
                }
                const unsigned probeAsid=probe->asid();
                const uint64_t probeTtbr0=probe->ttbr0();
                const size_t probePages=probe->tablePages();
                if(targetHandle)(void)probe->vm()->unmap(targetHandle);
                if(ibHandle)(void)probe->vm()->unmap(ibHandle);
                (void)targetPage.release();
                (void)ibPage.release();
                if(!passed) {
                    (void)d->submit.setTableSwitching(0,nullptr,nullptr);
                    d->gpu_context.disableSwitching();
                }
                const IOReturn dr=d->gpu_context.destroyVm(probe);
                printf("ELDEN-A830-TTBR0: selftest %s mode=%u ap=%u asid=%u val=0x%08x ttbr0=0x%llx/0x%llx fsr=0x%x pages=%zu destroy=0x%08x\n",
                    passed?"PASS":"FAIL",activeMode,apState,probeAsid,seenVal,(unsigned long long)hwTtbr0,
                    (unsigned long long)probeTtbr0,seenFsr,probePages,uint32_t(dr));
            }
        }
    }
    /* publishMetal up to the properties first: whatever can fail does before any service is registered (3.3). */
    adreno830_status_step(A830S9StepPrepare);
    r=os().metal_prepare?os().metal_prepare(&d->metal):kIOReturnUnsupported;
    s.aux[1]=d->metal.step|uint64_t(uint32_t(d->metal.kext))<<32;
    if(r!=kIOReturnSuccess) {
        if(os().metal_discard)os().metal_discard();
        return refuse(f,uint16_t(A830S9StepPrepare+d->metal.step),A830ReasonPublish,d->metal.parent_bytes,r,d->metal.instance_bytes,r);
    }
    adreno830_status_step(A830S9StepPublish);
    r=native_adreno_publish(vm,&d->submit,&d->ring,&d->clock,&d->timer,&info,d->gpu_context.inputBits(),d->smmu.outputBits());
    s.aux[0]=uint32_t(r);
    if(r!=kIOReturnSuccess) {
        if(os().metal_discard)os().metal_discard();
        return refuse(f,A830S9StepPublish,A830ReasonPublish,0,r,0,r);
    }
    d->published=true;   /* the direct service owns the VM, ring and submit object from here on */
    /* S3's note again, where a run keeps it: the events ring has turned over S3's lines by the first UFS round, this one is the only proof of the
     * aperture the windows above were cut for (no log of a run since 2026-10-31 holds S3's). */
    traceNote("gpu aperture GiB, table pages",2,d->gpu_context.apertureBytes()>>30,d->gpu_report.table_pages);
    adreno830_status_step(A830S9StepCommit);
    r=os().metal_commit?os().metal_commit(&d->metal):kIOReturnUnsupported;
    s.aux[0]|=uint64_t(uint32_t(r))<<32;
    s.aux[1]=d->metal.step|uint64_t(uint32_t(d->metal.kext))<<32;
    if(r!=kIOReturnSuccess) {
        /* NativeAdrenoGpu is registered but the accelerator is not: the direct service must not stay usable on its own. */
        native_adreno_device_lost(A830ReasonPublish);
        return refuse(f,uint16_t(A830S9StepCommit+d->metal.step),A830ReasonPublish,0,r,0,r);
    }
    return kIOReturnSuccess;
}

/* ===== S10: DCVS (and the power/recovery bindings, from S8 on) ======================================================= */
/* A830PowerOps (ARCHITECTURE 4.17 P1, 4.13.4): the stage bodies again, without their once-per-boot parts. The ones that
 * re-run a stage body open a trace scope ("g op <name>", A830Trace.h): their accesses get lines as the bring-up's did. The
 * OOB, interrupt-line and counter operations (P2 calls them around GX accesses) do not. */
IOReturn opCxPowerOn(void *)
{
    TraceScope scope("cxPowerOn");
    /* Restore host DDR floor vote before turning GPU_CX / GMU back on. */
    if(g830.board) {
        const uint32_t floorKbps=adreno830_ddr_kbps(g830.board->knobs.ddr_floor);
        (void)Sm8750RpmhHostDdr(&g830.host,floorKbps);
    }
    g830.power={};
    if(Sm8750GpuPowerOn(&g830.power_io,&g830.power)!=Sm8750GpuPowerOk)return scope.end(kIOReturnIOError);
    /* CX_MISC lost the AHB timeouts with CX: the annibale profile writes them again as S1 did, read back exactly (the design's
     * pagani-gpu-ahbto=1 is A830PowerState's armAhbTimeout after this operation). */
    if(adreno830_annibale() && a830CxAhbTimeout(g830.cx_timer)!=kIOReturnSuccess)return scope.end(kIOReturnIOError);
    /* If CX never actually lost power (Sm8750GpuOffCxStillOn), bringUp skips opSmmuRestore: flush any deferred
     * VM TLB invalidation and re-open table_io_ here. When cxLost is true, opSmmuRestore() re-opens it after CB0/CB2 restore. */
    if(!g830.power_state.cxLost())g830.smmu.resumePower(true);
    return scope.end(kIOReturnSuccess);
}
IOReturn opCxPowerOff(void *,uint32_t *warnings)
{
    TraceScope scope("cxPowerOff");
    /* Gate concurrent SMMU MMIOs and mask SMMU CB0/CB2 SPIs (710/712) before cutting GPU_CX clocks/GDSC. */
    if(!g830.smmu.suspendPower()) {
        if(warnings)*warnings=0;
        return scope.end(kIOReturnTimeout);
    }
    g830.power={};
    const Sm8750GpuPowerStatus status=Sm8750GpuPowerOff(&g830.power_io,&g830.power);
    if(warnings)*warnings=g830.power.warnings;
    if(status!=Sm8750GpuPowerOk) {
        g830.smmu.resumePower(true);
        g830.smmu.resumeIrqs();
        return scope.end(kIOReturnIOError);
    }
    /* Release host GPU DDR floor + HLOS ACV bit 0 while GPU_CX is collapsed (restored in opCxPowerOn). */
    (void)Sm8750RpmhHostDdr(&g830.host,0u);
    return scope.end(kIOReturnSuccess);
}
IOReturn opSmmuRestore(void *)
{
    TraceScope scope("smmuRestore");
    const IOReturn r=g830.smmu.restore();
    /* Fix #1b: SMMU restore reprogrammed CB0 TTBR0 to KernelVm; synchronize software table tracking defensively. */
    if(r==kIOReturnSuccess)g830.submit.resetTableTracking();
    return scope.end(r);
}
void opCxTimerSeed(void *)
{
    TraceScope scope("cxTimerSeed");
    a830CxTimerLost(g830.cx_timer);
    IOReturn r;
    {
        TraceQuiet quiet("cx timer seed: AO_COUNTER 3d9e200/204 writes not logged");
        r=a830CxTimerSeed(g830.cx_timer);
    }
    traceNote("cx timer seed",2,uint32_t(r),g830.cx_timer.seeds);
}
IOReturn opGmuStart(void *,const A830GmuStartArgs *args,uint16_t *step)
{
    TraceScope scope("gmuStart");
    Adreno830Failure f={};
    /* S4 reload: the DDR blocks again only after CX lost power (the TCM blocks are written by B4 of every boot). */
    if(args->cxLost) {
        const IOReturn r=A830GmuFirmware::load(g830.gmu_blocks,g830.gmu_io,g830.gmu_memory,A830GmuLoadDdr);
        if(r!=kIOReturnSuccess) {if(step)*step=A830S4StepGmuFirmware;return scope.end(r);}
    }
    g830.gmu_memory.clear(1u<<NativeAdrenoGmuRegionLog|1u<<NativeAdrenoGmuRegionHfi);
    Adreno830Failure ignored={};
    hfiInit(&g830,g830.hfi.layout(),&ignored);
    const IOReturn r=gmuStartOnce(&g830,args->level,args->bus,args->ifpc,&f,nullptr);
    recordGmu();
    if(r!=kIOReturnSuccess) {
        if(step)*step=f.step;
        g830.failure=f;g830.failure.stage=A830SGmu;
        return scope.end(r);
    }
    g830.level=args->level;g830.bus=args->bus;
    /* P2: with IFPC on (FEATURE_CTRL{IFPC,1,0x1680}) the GPU top half keeps GX up and polls the AHB fence (4.12.1, 4.17). */
    g830.irq.setIfpc(args->ifpc);
    return scope.end(kIOReturnSuccess);
}
IOReturn opGmuForceOff(void *)
{
    TraceScope scope("gmuForceOff");
    g830.preempt.disable();
    const IOReturn r=g830.gmu.forceOff();
    g830.hfi.stop();
    return scope.end(r);
}
IOReturn opRsccSleep(void *)
{
    TraceScope scope("rsccSleep");
    return scope.end(g830.gmu.rsccSleep());
}
IOReturn opOobSet(void *)
{
    if(g830.oob_mutex)os().mutex_lock(g830.oob_mutex);
    uint32_t ack=0;
    const IOReturn r=g830.gmu.oobSet(&ack);
    if(g830.oob_mutex)os().mutex_unlock(g830.oob_mutex);
    return r;
}
void opOobClear(void *)
{
    if(g830.oob_mutex)os().mutex_lock(g830.oob_mutex);
    g830.gmu.oobClear();
    if(g830.oob_mutex)os().mutex_unlock(g830.oob_mutex);
}
IOReturn opHfiSend(void *,uint8_t id,const uint32_t *payload,uint8_t dwords)
{
    TraceScope scope("hfiSend");
    return scope.end(g830.hfi.send(id,payload,dwords,nullptr));
}
IOReturn opCpStart(void *,uint32_t /*fence*/,uint16_t *step)
{
    TraceScope scope("cpStart");
    Adreno830Failure f={};
    g830.preempt.disable();
    uint32_t last0=0,last1=0;
    /* Each ring keeps its own 31-bit seqno domain; ignore the summed fence argument and restore both rings cleanly. */
    const uint32_t issued0=g830.ring.lastSubmitted();
    const uint32_t issued1=g830.ring1.attached()?g830.ring1.lastSubmitted():0u;
    g830.fence.queueSkip(issued0);
    g830.ring.recover(&last0);
    if(g830.ring1.attached())g830.ring1.recover(&last1);
    /* Fix #1b: restore CB0 TTBR0 to KernelVm (in case CxKeep slumber left a client VM installed) and reset
     * table_vm_ / installed_table_ back to KernelVm so the very first post-wake client submission ALWAYS emits
     * CP_SMMU_TABLE_UPDATE instead of faulting under KernelVm TTBR0. */
    if(g830.gpu_context.switching() && g830.gpu_context.vm())
        (void)g830.gpu_context.writeTtbr0(g830.gpu_context.vm()->ttbr0());
    g830.submit.resetTableTracking();
    IOReturn r=cpStartOnce(&g830,&f);
    if(r!=kIOReturnSuccess) {
        if(step)*step=f.step;
        g830.failure=f;g830.failure.stage=A830SCp;
        return scope.end(r);
    }
    /* startRing cleared the memptrs: both rings' completed fences go back to their own last issued seqnos. */
    volatile uint32_t *memptrs0=static_cast<volatile uint32_t *>(const_cast<void *>(g830.buffers[GpuBufferMemptrs].cpu));
    __atomic_store_n(&memptrs0[3],issued0,__ATOMIC_RELEASE);
    __atomic_store_n(&memptrs0[1],issued0,__ATOMIC_RELEASE);
    if(g830.buffers[GpuBufferMemptrs1].cpu) {
        volatile uint32_t *memptrs1=static_cast<volatile uint32_t *>(const_cast<void *>(g830.buffers[GpuBufferMemptrs1].cpu));
        __atomic_store_n(&memptrs1[3],issued1,__ATOMIC_RELEASE);
        __atomic_store_n(&memptrs1[1],issued1,__ATOMIC_RELEASE);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    g830.fence.wakeAll();
    return scope.end(kIOReturnSuccess);
}
IOReturn opSecureResume(void *,uint16_t *step)
{
    TraceScope scope("secureResume");
    IOReturn r=g830.zap.resume(A830ZapResumeSecureMode);
    if(r!=kIOReturnSuccess) {if(step)*step=A830ZapStepRemoteState;return scope.end(r);}
    if((r=g830.cp.finishSecure(nullptr,A830_T_CP_IDLE_US))!=kIOReturnSuccess) {
        if(step)*step=g830.cp.failure().step;
        return scope.end(r);
    }
    if(!adreno830_bringup_lite() && g830.preempt.mode()!=A830PreemptOff) {
        const IOReturn pr=g830.preempt.start(&g830.cp,A830_T_CP_IDLE_US);
        if(pr!=kIOReturnSuccess) {
            printf("ELDEN-A830-PREEMPT: resume start FAIL err=0x%08x -> fallback single-ring\n",uint32_t(pr));
            g830.preempt.disable();
        }
    }
    /* As S7: Design (0) and Native (2) clear OOB_GPU after secureResume so GMU IFPC/slumber engages cleanly. */
    if(!adreno830_bringup_lite())opOobClear(nullptr);
    return scope.end(kIOReturnSuccess);
}
void opIrqEnable(void *,uint32_t lines,bool enable)
{
    if(lines&A830PowerIrqGpu) {
        if(enable)g830.irq.restore();
        else g830.irq.quiesce(true);
    }
    if(lines&A830PowerIrqCxHost) {
        if(enable)g830.irq.cxGuard().resume();
        else g830.irq.cxGuard().suspend();
    }
    if(lines&(A830PowerIrqSmmuCb0|A830PowerIrqSmmuCb2)) {
        if(enable)g830.smmu.resumeIrqs();
        else g830.smmu.suspendIrqs();
    }
    if((lines&(A830PowerIrqHfi|A830PowerIrqGmu)) && enable)g830.gmu.reenableInterrupts();
}
uint32_t opLastSubmitted(void *)
{
    return uint32_t(g830.ring.lastSubmitted()+(g830.ring1.attached()?g830.ring1.lastSubmitted():0u));
}
uint32_t opRetired(void *)
{
    if(g830.preempt.inProgress())return opLastSubmitted(nullptr)-1u;
    return uint32_t(g830.fence.completedRing(0)+(g830.ring1.attached()?g830.fence.completedRing(1):0u));
}
/* A830RecoveryOps: the publish shell's gate and fault accounting, the fence, the interrupt lines, the CP pipe registers. */
uint32_t ropFailInflight(void *)
{
    return g830.ring.outstanding()+(g830.ring1.attached()?g830.ring1.outstanding():0u);
}
/* The publish shell halts the ring and faults the connections with work in flight whatever the cause; only a hang a client's job can
 * produce (A830FaultBlamesClient) is also charged to the process whose job the CP stood in. */
void ropGate(void *,uint8_t gate,uint8_t cause)
{
    if(gate==A830GateRecovering) {traceRecoveryGate(gate);native_adreno_recovery_begin(A830FaultBlamesClient(cause));}
    else if(gate==A830GateOpen) {native_adreno_recovery_end(true);traceRecoveryGate(gate);}
    else {native_adreno_recovery_end(false);traceRecoveryGate(gate);}
}
void ropFenceSignal(void *) {g830.fence.wakeAll();}
void ropIrqRestore(void *)
{
    TraceScope scope("irqRestore");
    g830.irq.restore();
    g830.gmu.reenableInterrupts();
}
IOReturn ropReadPipe(void *,uint8_t pipe,uint32_t reg,uint32_t *value) {return g830.cp.readPipe(pipe,reg,value);}
/* The hang verdict's snapshot (A830Recovery, before the status block is written and before the GMU is forced off): the CP pipe
 * and SMMU bank registers, then (annibale, CX up) the GMU's late report drained into hfi_late. */
void ropSnapshot(void *,A830HangSnapshot *snapshot)
{
    TraceScope scope("snapshot");
    for(uint8_t pipe=0;pipe<2;++pipe) {
        g830.cp.readPipe(uint8_t(pipe+1),A8XX_CP_HW_FAULT_STATUS_PIPE,&snapshot->pipeHwFault[pipe]);
        g830.cp.readPipe(uint8_t(pipe+1),A8XX_CP_INTERRUPT_STATUS_PIPE,&snapshot->pipeIntStatus[pipe]);
        g830.cp.readPipe(uint8_t(pipe+1),A8XX_CP_PIPE_STATUS_PIPE,&snapshot->pipeStatus[pipe]);
        g830.cp.readPipe(uint8_t(pipe+1),A8XX_CP_PROTECT_STATUS_PIPE,&snapshot->pipeProtect[pipe]);
    }
    const uint8_t banks[2]={g830.board->cb_gpu,g830.board->cb_gmu};
    for(unsigned i=0;i<2;++i) {
        const uint64_t cb=g830.smmu.contextOffset(banks[i]);
        snapshot->smmuFsr[i]=smmuRead(uint32_t(cb+A830_SMMU_CB_FSR));
        snapshot->smmuFar[i]=smmuFar(cb);
    }
    if(snapshot->cxOn)drainHfiLate();
}
void powerFaultSink(void *,uint8_t cause,uint64_t detail) {g830.recovery.report(cause,detail);}
/* The power state machine and the recovery, bound once (S8; started in S10). */
void bindPower(Adreno830Device *d)
{
    if(d->power_bound)return;
    d->power_bound=true;
    d->power_mutex=os().mutex_alloc?os().mutex_alloc():nullptr;
    d->oob_mutex=os().mutex_alloc?os().mutex_alloc():nullptr;
    d->power_win={nullptr,powerWinRead,powerWinWrite,powerWinBarrier};
    d->power_env={nullptr,envNowNs,envSleepUs,envDelayUs,envLock,envUnlock,envWait,envWake,envStartThread};
    d->power_ops={nullptr,opCxPowerOn,opCxPowerOff,opSmmuRestore,opCxTimerSeed,opGmuStart,opGmuForceOff,opRsccSleep,opOobSet,
                  opOobClear,opHfiSend,opCpStart,opSecureResume,opIrqEnable,opLastSubmitted,opRetired};
    d->recovery_ops={nullptr,ropFailInflight,ropGate,ropFenceSignal,ropIrqRestore,ropReadPipe,ropSnapshot};
    /* P0 by default (ARCHITECTURE 4.17): no slumber, no IFPC; the machine still owns the transitions the recovery runs.
     * pagani-gpu-slumber selects P1 (1: full collapse, 2: keeping CX), pagani-gpu-ifpc P2 and pagani-gpu-ahbto the CX_AHB
     * timeout detection of each GMU start (IMPLEMENTATION_PLAN M13 c, e, f). */
    const Adreno830Board::Adreno830Knobs &knobs=d->board->knobs;
    A830PowerConfig power;
    /* Block A830SlumberFull (CX collapse) until SMMU TLB power guards & SPI 710/712 mask are implemented. */
    power.slumber=knobs.slumber==2?A830SlumberCxKeep:A830SlumberOff;
    power.ifpc=knobs.ifpc!=0;power.ahbTimeout=knobs.ahbto!=0;power.defaultLevel=d->level;power.defaultBus=d->bus;
    power.ifpcBurstMs=power.ifpc?20u:0u;
    power.ifpcTouchBurstMs=power.ifpc?45u:0u;
    /* elden-a830-pwr bit 1: CxKeep slumber; bit 3 (8): Full CX collapse (with SMMU TLB power guards + SPI 710/712 mask). */
    power.screenSlumber=(knobs.screenoff&8u)?A830SlumberFull:((knobs.screenoff&2u)?A830SlumberCxKeep:A830SlumberOff);
    d->power_state.init(power,d->power_win,d->power_env,d->power_ops);
    d->power_state.setFaultSink(powerFaultSink,nullptr);
    A830RecoveryConfig recovery;
    recovery.enabled=true;   /* M10: a global loss is recovered first */
    d->recovery.init(recovery,d->power_win,d->power_env,d->power_ops,d->recovery_ops,&d->power_state);
    d->power_state.start(d->level,d->bus);
}
IOReturn dcvsPerfVote(void *,uint8_t level,uint32_t bw)
{
    const uint8_t bus=uint8_t(bw&0xff);
    if(bw&0x100u) {
        const uint32_t top=adreno830_ddr_kbps(g830.board->ddr_levels-1u);
        const uint64_t ab=uint64_t(bw>>16)*top*4ull/65536ull;
        return g830.hfi.perfVote(level,bus,uint32_t(ab));
    }
    return g830.hfi.perfVote(level,bus);
}
IOReturn dcvsHostDdr(void *,uint32_t kbps)
{
    return Sm8750RpmhHostDdr(&g830.host,kbps)==Sm8750RpmhOk?kIOReturnSuccess:kIOReturnIOError;
}
void dcvsPollFaults(void *)
{
    if(g830.gmu.interruptsOff() || !g830.gmu.interruptsWired())g830.gmu.pollFatal();
    g830.smmu.poll();
    /* Without 332 (annibale profile, or turned off by the storm guard) nobody runs the fence interrupt's retire call:
     * completed jobs are retired here, once a second, so they never pin buffers or job slots (waiters poll on their own). */
    if(!g830.irq.attached() || g830.irq.off())native_adreno_retire_completed();
}
void dcvsMemoryRow(void *,uint32_t *pool,uint32_t *used,uint32_t *imports,uint32_t *coherent)
{
    *pool=g830.gpu_context.poolMib();
    NativeAdrenoVm *vm=g830.gpu_context.vm();
    /* used: the BO pool's MiB in use (it was always 0 here, which hid how much the clients hold); the VM's bytes go to the row's vm. */
    uint32_t pool_mib=0,used_mib=0;
    NativeAdrenoMemory::usage(&pool_mib,&used_mib,nullptr);
    *used=used_mib;*imports=vm?uint32_t(vm->objectCount()):0;
    adreno830_status_vm(vm?vm->mappedBytes():0);
    *coherent=native_adreno_coherent_imports();
    /* The publish shell's second: orphaned cores retried, then who holds the GPU memory (the MEM row's tail, ARCHITECTURE 8.4). */
    Adreno830StatusClients clients{};
    adreno830_status_clients(native_adreno_client_tick(&clients)?&clients:nullptr);
}
/* Once a second: the ring's queue over the last period (A830Fence's meter) for the run page's IRQ and MEM rows (ARCHITECTURE
 * 4.13.5), then the ramoops meter line's window (on the diagnostic pages at most one line a minute, only a changed one; M14 P0). */
void dcvsQueueRow(void *)
{
    Adreno830StatusQueue queue={};
    g830.fence.takeQueue(&queue);
    adreno830_status_queue(&queue);
    adreno830_status_meter();
}
uint32_t pwrXoclkLock=0;
uint64_t pwrXoclk1Last=0,pwrXoclk1Total=0;
uint64_t pwrXoclk4Last=0,pwrXoclk4Total=0;
bool pwrXoclkPrimed=false;

uint64_t readGmuCounter64(uint32_t regLo,uint32_t regHi)
{
    const uint32_t loOff=A830_GMU_REG_BYTE(regLo),hiOff=A830_GMU_REG_BYTE(regHi);
    if(!mapped(A830WinGmu) || uint64_t(hiOff)+4>g830.win[A830WinGmu].bytes)return 0;
    const uint32_t hi1=rd(A830WinGmu,hiOff);
    uint32_t lo=rd(A830WinGmu,loOff);
    const uint32_t hi2=rd(A830WinGmu,hiOff);
    if(hi2!=hi1)lo=rd(A830WinGmu,loOff);
    return uint64_t(hi2)<<32|lo;
}

void samplePwrXoclk(uint64_t *x1TotalOut,uint64_t *x4TotalOut)
{
    bool sampled=false;
    uint64_t cur1=0,cur4=0;
    if(g830Ptr && g830.power_bound && g830.power_state.accessBegin(false)) {
        cur1=readGmuCounter64(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_1,A8XX_GMUCX_POWER_COUNTER_XOCLK_H_1);
        cur4=readGmuCounter64(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_4,A8XX_GMUCX_POWER_COUNTER_XOCLK_H_4);
        g830.power_state.accessEnd(false);
        sampled=true;
    }
    while(__atomic_exchange_n(&pwrXoclkLock,1u,__ATOMIC_ACQUIRE)) {
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
    }
    if(sampled) {
        if(!pwrXoclkPrimed) {
            pwrXoclk1Last=cur1;pwrXoclk4Last=cur4;pwrXoclkPrimed=true;
        } else {
            const uint64_t d1=cur1>=pwrXoclk1Last?cur1-pwrXoclk1Last:cur1;
            const uint64_t d4=cur4>=pwrXoclk4Last?cur4-pwrXoclk4Last:cur4;
            pwrXoclk1Last=cur1;pwrXoclk1Total+=d1;
            pwrXoclk4Last=cur4;pwrXoclk4Total+=d4;
        }
    }
    const uint64_t t1=pwrXoclk1Total,t4=pwrXoclk4Total;
    __atomic_store_n(&pwrXoclkLock,0u,__ATOMIC_RELEASE);
    if(x1TotalOut)*x1TotalOut=t1;
    if(x4TotalOut)*x4TotalOut=t4;
}

IOReturn stageDcvs(Adreno830Device *d,Adreno830Failure *f)
{
    const Adreno830Board *b=d->board;
    adreno830_status_step(A830S10StepPower);
    bindPower(d);
    adreno830_status_step(A830S10StepDcvs);
    A830DcvsConfig config;
    config.governor=b->knobs.dcvs!=0;
    config.minMhz=b->knobs.dcvs_min_mhz;config.maxMhz=b->knobs.dcvs_max_mhz;
    config.maxGiven=(b->flags&(1u<<Adreno830KnobDcvsMax))!=0;
    config.maxLevel=d->max_level;                 /* pagani-gpu-maxlevel: clamped to levels.count (0 = default) */
    config.thermalTargetDeci=int32_t(b->knobs.ttarget)*10;   /* pagani-gpu-ttarget (S0 checked 50..100 C) */
    config.fixedLevel=d->perf_level;
    config.acd=d->acd_running;   /* P3 (pagani-gpu-acd=1): the AOP took val 1 and the GMU acknowledged the ACD table */
    config.abVote=d->hfi.abSupported();
    config.initialLevel=d->level;config.initialBus=d->bus;
    config.hostBootKbps=adreno830_ddr_kbps(b->knobs.ddr_boot);
    config.hostFloorKbps=adreno830_ddr_kbps(b->knobs.ddr_floor);
    const A830DcvsTable table={d->votes.level,d->votes.levels,b->ddr_kbps,b->ddr_levels};
    const A830DcvsOps ops={nullptr,dcvsPerfVote,dcvsHostDdr,dcvsPollFaults,dcvsMemoryRow,dcvsQueueRow};
    d->tsens_io={nullptr,tsensRead};
    IOReturn r=d->dcvs.init(config,table,d->power_win,d->power_env,ops,&d->power_state,&d->recovery,
                            mapped(A830WinTsensTm)?&d->tsens_io:nullptr);
    if(r!=kIOReturnSuccess)return refuse(f,A830S10StepDcvs,A830ReasonArgument,0,r,0,r);
    /* pagani-gpu-dcvs=0: one GX_BW_PERF_VOTE {perf, bus} and the level stays; =1: the governor. The service thread starts
     * in both modes (recovery, watchdog, fault polls, the status rows). */
    if((r=d->dcvs.start())!=kIOReturnSuccess)
        return refuse(f,A830S10StepDcvs,A830ReasonHfiStatus,d->perf_level,r,busOfLevel(d->perf_level),r);
    samplePwrXoclk(nullptr,nullptr);
    return kIOReturnSuccess;
}

using Stage=IOReturn (*)(Adreno830Device *,Adreno830Failure *);
const Stage stages[A830StageCount]={stageInputs,stagePower,stageSecureCx,stageSmmu,stageFirmware,stageGmu,stageCp,stageZap,
                                    stageFence,stageMetal,stageDcvs};

bool stopAfter(const Adreno830Board *board,uint8_t stage) {return board->knobs.stop!=Adreno830StopNever && stage>=board->knobs.stop;}

/* A failure after S3: the claimed streams back to FAULT and the banks disabled, so no live route points at tables nobody
 * maintains (4.5.7). Not after S9 published: the services own the device then. */
void rollbackStreams(uint8_t stage)
{
    if(g830.smmu_claimed && stage>=A830SSmmu && !g830.published) {
        g830.smmu.releaseAll();
        g830.smmu_claimed=false;
    }
}

/* S0..S10 in order: the first failure stops the bring-up (written once the late GMU report and the stream rollback are
 * done), pagani-gpu-stop stops after its stage, else the GPU runs. Each stage gets its begin and end trace lines. */
IOReturn runStages(const Adreno830Board *board)
{
    for(uint8_t stage=A830SInputs;stage<A830StageCount;++stage) {
        adreno830_status_begin(stage);
        traceStageBegin(stage);
        const uint64_t begin=nowUs();
        Adreno830Failure failure={};
        const IOReturn result=stages[stage](&g830,&failure);
        const uint64_t elapsed=nowUs()-begin;
        adreno830_status_end(stage,uint32_t(elapsed>UINT32_MAX?UINT32_MAX:elapsed));
        const bool stop=result==kIOReturnSuccess && stopAfter(board,stage);
        traceStageEnd(stage,result,failure,elapsed,stop);
        if(result!=kIOReturnSuccess) {
            failure.stage=stage;failure.ior=result;
            g830.failure=failure;
            /* S6-S8 (annibale): the GMU's late report is drained while its stream still routes, before the streams FAULT
             * and the failure is written. */
            if(stage>=A830SCp && stage<=A830SFence)drainHfiLate();
            rollbackStreams(stage);
            adreno830_status_fail(stage,failure.step,failure.reason,result,failure.reg,failure.value,failure.expect);
            return result;
        }
        if(stop) {
            adreno830_status_stop(stage,A830ReasonStopped);
            return kIOReturnSuccess;
        }
    }
    g830.running=true;
    adreno830_status_running();
    return kIOReturnSuccess;
}
}

/* ===== Entry and accessors =========================================================================================== */
extern "C" IOReturn adreno830_start(const Adreno830Board *board)
{
    if(!ensureG830())return kIOReturnNoMemory;
    if(__atomic_exchange_n(&g830.started,true,__ATOMIC_ACQ_REL))return kIOReturnBusy;
    g830.board=board;g830.started_us=nowUs();
    adreno830_status_reset();
    const bool known=board && board->magic==Adreno830BoardMagic && board->version==Adreno830BoardVersion;
    adreno830_status_mode(known?board->knobs.status:1);
    adreno830_status_diag(known && board->system_diag);
    if(!osTable || !osTable->now_us || !osTable->map) {
        Adreno830Failure failure={};
        refuse(&failure,A830S0StepBoard,A830ReasonArgument,0,0,0,kIOReturnNotReady);
        adreno830_status_fail(A830SInputs,failure.step,failure.reason,failure.ior,0,0,0);
        return kIOReturnNotReady;
    }
    /* pagani-gpu-trace: the bring-up is the first trace scope (A830Trace.h); its last line names the outcome. */
    traceOpen(board);
    const IOReturn result=runStages(board);
    traceClose(result);
    return result;
}

const Adreno830Os *adreno830_os(void) {return osTable;}
const Adreno830Mmio *adreno830_window(unsigned id) {return g830Ptr && id<A830WinCount?&g830.win[id]:nullptr;}
const Adreno830Board *adreno830_board(void) {return g830Ptr?g830.board:nullptr;}
const Sm8750CmdDb *adreno830_cmd_db(void) {return (cmdDbSnapshot && cmdDbSnapshot->bytes)?cmdDbSnapshot:nullptr;}
const Sm8750RpmhResources *adreno830_rpmh_resources(void) {return g830Ptr && g830.rpmh.gfx.present?&g830.rpmh:nullptr;}
const Sm8750SocInfo *adreno830_soc_info(void) {return g830Ptr && g830.soc.id?&g830.soc:nullptr;}
const Sm8750GpuLevelTable *adreno830_levels(void) {return g830Ptr && g830.levels.count?&g830.levels:nullptr;}
const Sm8750RpmhIo *adreno830_drv2_io(void) {return g830Ptr && g830.drv2_io.read?&g830.drv2_io:nullptr;}
Sm8750RpmhHost *adreno830_rpmh_host(void) {return g830Ptr && g830.host.drv2?&g830.host:nullptr;}
const Sm8750GpuPowerIo *adreno830_power_io(void) {return g830Ptr && g830.power_io.read32?&g830.power_io:nullptr;}
Sm8750Scm *adreno830_scm(void) {return g830Ptr && g830.scm.ops?&g830.scm:nullptr;}
uint32_t adreno830_ddr_kbps(unsigned level)
{
    const Adreno830Board *b=g830Ptr?g830.board:nullptr;
    return b && b->ddr_kbps && level<b->ddr_levels?b->ddr_kbps[level]:0;
}
const Adreno830Failure *adreno830_last_failure(void)
{
    static const Adreno830Failure zero={};
    return g830Ptr?&g830.failure:&zero;
}
bool adreno830_running(void) {return g830Ptr && __atomic_load_n(&g830.running,__ATOMIC_ACQUIRE);}

#ifdef ADRENO830_HOST_TEST
/* Host tests: a fresh device (rebuilt in place on the heap) and the host's kernel services. */
extern "C" void adreno830_start_reset(void)
{
    if(ensureG830()) {
        g830.~Adreno830Device();
        memset(g830Ptr,0,sizeof(Adreno830Device));
        new (Adreno830PlacementTag{},g830Ptr) Adreno830Device();
    }
    if(cmdDbSnapshot)memset(cmdDbSnapshot,0,sizeof(*cmdDbSnapshot));
    traceReset();
}
void adreno830_set_os(const Adreno830Os *table) {osTable=table;}
Adreno830Device *adreno830_device_for_test(void) {return ensureG830();}
#endif

extern "C" bool elden_a830_metal_fence_range(uint32_t *submitted, uint32_t *retired)
{
    if (!g830Ptr || adreno830_status.stage != A830SRunning || !submitted || !retired) return false;
    const uint32_t render = g830.submit.lastRenderSubmitted();
    const uint32_t hi = render ? render : g830.submit.lastHighSubmitted();
    *submitted = hi ? hi : g830.ring.lastSubmitted();
    *retired = g830.fence.completed();
    return *submitted && *retired;
}

extern "C" bool native_adreno_surface_write_fence(uint32_t surface_id, uint32_t *out_fence)
{
    if (!g830Ptr || adreno830_status.stage != A830SRunning) return false;
    return g830.submit.surfaceWriteFence(surface_id, out_fence);
}

extern "C" bool native_adreno_surface_write_fence_pa(uint64_t pa0, uint32_t *out_fence, bool *completed)
{
    if (!g830Ptr || adreno830_status.stage != A830SRunning) return false;
    return g830.submit.surfaceWriteFenceByPa(pa0, out_fence, completed);
}

extern "C" bool native_adreno_wait_surface_write(uint32_t surface_id, uint64_t timeout_ns)
{
    uint32_t wf = 0;
    if (!native_adreno_surface_write_fence(surface_id, &wf) || g830.submit.completed(wf)) return true;
    const uint64_t us64 = (timeout_ns + 999ull) / 1000ull;
    const uint32_t timeout_us = us64 > 5000000ull ? 5000000u : static_cast<uint32_t>(us64);
    uint32_t observed = 0;
    return g830.submit.observeFence(wf, &g830.clock, timeout_us, &observed) == NativeAdrenoRingFenceComplete;
}

extern "C" void elden_a830_pwr_report(void)
{
#ifndef ADRENO830_HOST_TEST
    if (!g830Ptr || !g830.power_bound) return;
    const A830PowerState &ps = g830.power_state;
    const A830PowerStats &st = ps.stats();
    const A830PowerConfig &cfg = ps.config();
    const NativeAdrenoRingWptrStats &wptr = g830.ring.wptrStats();
    const A830IrqStats irq = g830.irq.stats();
    uint64_t x1Ticks = 0, x4Ticks = 0;
    samplePwrXoclk(&x1Ticks, &x4Ticks);
    const uint32_t ifpcFail = __atomic_load_n(&elden_a830_pwr_ifpc_fail, __ATOMIC_RELAXED);
    const uint32_t slumberFail = __atomic_load_n(&elden_a830_pwr_slumber_fail, __ATOMIC_RELAXED);
    printf("ELDEN-A830-PWR: pwr_mask=0x%x ifpcActive=%u screenSlumber=%u screenOff=%u "
           "cxOn=%u cxLost=%u warn=0x%x entries=%u wakes=%u wakeUs=%u/%u tlbSkip=%u ifpcFail=%u slumberFail=%u "
           "xoclk1_ifpc_ms=%llu x4=%llu wptr=%u/%u ka_to=%llu\n",
           unsigned(__atomic_load_n(&elden_a830_pwr_mask, __ATOMIC_RELAXED)),
           ps.ifpcActive() ? 1u : 0u,
           unsigned(cfg.screenSlumber),
           ps.screenOff() ? 1u : 0u,
           ps.cxOn() ? 1u : 0u,
           ps.cxLost() ? 1u : 0u,
           st.warnings,
           st.entries,
           st.wakes,
           st.lastWakeUs,
           st.maxWakeUs,
           g830.smmu.tlbSkips(),
           ifpcFail,
           slumberFail,
           static_cast<unsigned long long>(x1Ticks / 19200ull),
           static_cast<unsigned long long>(x4Ticks),
           wptr.retries,
           wptr.failures,
           static_cast<unsigned long long>(irq.keepalive_timeouts));
#endif
}

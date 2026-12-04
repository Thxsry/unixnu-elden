// SPDX-License-Identifier: MIT
// Native Metal API frontend over the bridge (bridge/NativeMetalObjects.h): the metal2vulkan runtime on Turnip, on the Adreno 740 through
// NativeAdreno. Same shape as the offline frontend: the device is a dynamically allocated subclass of the target's own _MTLDevice that
// only adds this file's implementations; every other object is an own class answering the Metal protocol methods it implements.
// Every result comes from the runtime and the GPU: a refused call returns nil/NO with the runtime's reason, an encoder call the runtime
// refuses fails its command buffer (status Error, handlers run) instead of being dropped. A selector this frontend does not implement is
// reported through the missing-selector hook before the usual exception, so a hardware run names the gap.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include "NativeRenderServer.h"
#include <os/log.h>
#include <algorithm>
#include <array>
#include <memory>
#include <deque>
#include <list>
#include <cmath>
#include <cstdarg>
#include <atomic>
#include <optional>
#include <mutex>
#include <map>
#include <tuple>
#include <set>
#include <pthread.h>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <dirent.h>
#include <sys/mman.h>
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <execinfo.h>
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <thread>
#include <fcntl.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/sysctl.h>
#include <fts.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "bridge/NativeMetalObjects.h"
#include "SharedShaderCache.h"
#include "QueuePriority.h"
#include "NativeBridgeMetalFrontend.h"
#include "ImportSweepPolicy.h"
#include "TextureTransferLayout.h"
#include "EncodeWakePolicy.h"
#include "SurfaceSyncPolicy.h"
#include "NBCompilePool.h"
#include "NativeGpuTrace.h"
#include "NativeGpuLatency.h"

extern "C" void sys_dcache_flush(void *start, size_t length);

static NmbDevice *gDevice;
static std::string gLoaderPath;   // the Turnip library the runtime loaded (its own handle is local to it)
static id gDeviceObject;
static bool (*gFrameTransport)(uint32_t,const void *,uint32_t);
static std::atomic<uint64_t> gFrameNumber{0};
// The kernel trace (gpu-trace=1) takes only the identities of the render, encode and completion threads, which the kernel's
// CPU sampler follows. Everything else of this process goes to the frame trace file.
static bool gpuTraceOn(){static const bool on=getenv("SHENG_GPU_TRACE")!=nullptr;return on;}
static void traceRuntimeWide(uint64_t,uint32_t,uint32_t);
static void frameRuntime(uint32_t event,uint64_t id,uint64_t a,uint64_t b){if(event==39 && a>=40 && native_gpu_latency_stage((uint32_t)a))traceRuntimeWide(id,(uint32_t)a,(uint32_t)b);}

// DEBUG (the guest's memory corruption, 2026-10-26): with NATIVE_METAL_ABORT_PROBE=1 in its environment, a process that aborts
// (a __stack_chk_fail among them) or faults (SIGSEGV, SIGBUS) first writes to its standard error whether the stack guard changed
// since this library loaded, the words around the guard, the thread's registers with, for each one that points at mapped
// memory, the first words there and how many of the 512 words of its 4 KiB page are zero (a page the kernel dropped reads all
// zero), and the thread's frames (fp, lr and the 12 words below each fp, where a frame keeps its copy of the guard).
extern "C" uintptr_t __stack_chk_guard;
static uintptr_t gGuardAtLoad;
static char *probeHex(char *at, uint64_t value) {
 for (int i = 15; i >= 0; --i) *at++ = "0123456789abcdef"[(value >> (i * 4)) & 0xf];
 return at;
}
static char *probeText(char *at, const char *text) {while (*text) *at++ = *text++; return at;}
extern "C" kern_return_t mach_vm_region(vm_map_read_t, mach_vm_address_t *, mach_vm_size_t *, vm_region_flavor_t, vm_region_info_t,
                                        mach_msg_type_number_t *, mach_port_t *);
extern "C" kern_return_t mach_vm_region_recurse(vm_map_read_t, mach_vm_address_t *, mach_vm_size_t *, natural_t *,
                                                vm_region_recurse_info_t, mach_msg_type_number_t *);
// Whether [address, address + 4096) is mapped readable.
static bool probeReadable(uint64_t address) {
 mach_vm_address_t start = address & ~4095ull; mach_vm_size_t size = 0;
 vm_region_basic_info_data_64_t info; mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object = MACH_PORT_NULL;
 if (mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object)) return false;
 return start <= (address & ~4095ull) && (address & ~4095ull) + 4096 <= start + size && (info.protection & VM_PROT_READ);
}
static void abortProbe(int signal, siginfo_t *si, void *context) {
 char line[512], *at = line;
 at = probeText(at, "native-metal abort probe: signal "); *at++ = char('0' + signal / 10); *at++ = char('0' + signal % 10);
 at = probeText(at, " address "); at = probeHex(at, (uint64_t)(uintptr_t)si->si_addr); *at++ = '\n';
 (void)!write(2, line, (size_t)(at - line)); at = line;
 const __darwin_arm_thread_state64 &ss = ((ucontext_t *)context)->uc_mcontext->__ss;
 for (int r = 0; r < 33; ++r) {
  const uint64_t value = r < 29 ? ss.__x[r] : r == 29 ? __darwin_arm_thread_state64_get_fp(ss) : r == 30 ? (uint64_t)(uintptr_t)__darwin_arm_thread_state64_get_lr_fptr(ss) : r == 31 ? __darwin_arm_thread_state64_get_sp(ss) : (uint64_t)(uintptr_t)__darwin_arm_thread_state64_get_pc_fptr(ss);
  at = line; at = probeText(at, "  r"); *at++ = char('0' + r / 10); *at++ = char('0' + r % 10); *at++ = ' ';
  at = probeHex(at, value & 0x0000ffffffffffffull);
  const uint64_t pointer = value & 0x0000ffffffffffffull;
  if (pointer >= 0x100000000ull && pointer < 0x1000000000ull && probeReadable(pointer)) {
   const volatile uint64_t *page = (const volatile uint64_t *)(pointer & ~4095ull);
   unsigned zero = 0;
   for (unsigned w = 0; w < 512; ++w) zero += !page[w];
   at = probeText(at, " zero words in its page ");
   *at++ = char('0' + zero / 100); *at++ = char('0' + zero / 10 % 10); *at++ = char('0' + zero % 10);
   at = probeText(at, ", at it:");
   const volatile uint64_t *word = (const volatile uint64_t *)(pointer & ~7ull);
   for (int i = 0; i < 4 && ((uint64_t)(uintptr_t)(word + i) & 4095) >= ((uint64_t)(uintptr_t)word & 4095); ++i) {*at++ = ' '; at = probeHex(at, word[i]);}
  }
  *at++ = '\n'; (void)!write(2, line, (size_t)(at - line));
 }
 at = line;
 at = probeText(at, "native-metal abort probe: stack guard now "); at = probeHex(at, __stack_chk_guard);
 at = probeText(at, ", at load "); at = probeHex(at, gGuardAtLoad); at = probeText(at, "; around it:");
 const volatile uintptr_t *guard = &__stack_chk_guard;
 for (int i = -4; i <= 4; ++i) {*at++ = ' '; at = probeHex(at, guard[i]);}
 *at++ = '\n'; (void)!write(2, line, (size_t)(at - line));
 uint64_t fp = __darwin_arm_thread_state64_get_fp(((ucontext_t *)context)->uc_mcontext->__ss);
 for (int frame = 0; frame < 8 && fp && !(fp & 7); ++frame) {
  if (!probeReadable(fp) || !probeReadable(fp - 96)) break;
  const volatile uint64_t *f = (const volatile uint64_t *)fp;
  at = line;
  at = probeText(at, "  frame "); *at++ = char('0' + frame);
  at = probeText(at, " fp "); at = probeHex(at, fp);
  at = probeText(at, " lr "); at = probeHex(at, f[1] & 0x0000ffffffffffffull);
  at = probeText(at, " below:");
  for (int i = 1; i <= 12; ++i) {*at++ = ' '; at = probeHex(at, f[-i]);}
  *at++ = '\n'; (void)!write(2, line, (size_t)(at - line));
  fp = f[0];
  if (!probeReadable(fp)) break;
 }
 if (signal != SIGABRT) {   // the fault happens again, unhandled: the crash report as before
  struct sigaction fallback = {}; fallback.sa_handler = SIG_DFL; sigaction(signal, &fallback, nullptr);
 }
}
// NATIVE_METAL_TIMING=1: the telemetry table (where the CPU side's time went: pipelines, libraries, compiles and the shader cache)
// written to standard error every 20 s (an app the system ends at the end of a test never reaches atexit).
extern "C" size_t native_bridge_metal_telemetry(char *out,size_t size);
static void *reportTiming(void *) {
 static char table[6144];
 for(;;) {
  sleep(20);
  const size_t length=native_bridge_metal_telemetry(table,sizeof table);
  const char *title="native-metal timing:\n";
  (void)!write(2,title,strlen(title));(void)!write(2,table,length);
 }
}
__attribute__((constructor)) static void installTimingReport() {
 if(!getenv("NATIVE_METAL_TIMING"))return;
 pthread_t thread;
 if(!pthread_create(&thread,nullptr,reportTiming,nullptr))pthread_detach(thread);
}
__attribute__((constructor)) static void installAbortProbe() {
 if (!getenv("NATIVE_METAL_ABORT_PROBE")) return;
 gGuardAtLoad = __stack_chk_guard;
 struct sigaction action = {};
 action.sa_sigaction = abortProbe; action.sa_flags = SA_SIGINFO;
 sigaction(SIGABRT, &action, nullptr); sigaction(SIGSEGV, &action, nullptr); sigaction(SIGBUS, &action, nullptr);
}
static uint64_t gRegistryID;
static NSString *gName;
static void (*gMissing)(const char *, const char *);

// What this device has been asked and refused, for the plugin's status line (native_bridge_metal_status): commits, render/compute pipelines made,
// refusals, and the last two refusals' texts. Counters only; nothing here changes a result.
static std::atomic<uint64_t> gCommits,gCommitFailures,gPipelines,gProblems,gCompleted,gWaitTimeouts;
// What the render server actually asks of the GPU (int-141: 59 commits in 200 s, and a desktop that behaves like CPU compositing): render passes,
// draws, the pixels of their first colour attachment, compute dispatches, blits and the largest pass (pixels).
static std::atomic<uint64_t> gPasses,gDraws,gPassPixels,gDispatches,gBlits,gBiggestPass,gFullScreenPasses;
// What the screen-size passes (2 Mpx and up) could draw on, for the SA row: how many ended, of them those whose draws' scissors reach
// 90 % of the target and those that drew nothing, and the pixels of the targets and of the scissors' bounding boxes. A bound from above:
// a draw may cover less than its scissor, and a pass that never sets one counts whole.
static std::atomic<uint64_t> gTileDispatches,gTilePipelines;   // tile dispatches encoded and tile pipeline states made (the SA row)
static std::atomic<uint64_t> gBigPassesEnded,gBigPassesWhole,gBigPassesEmpty,gBigPassTargetPixels,gBigPassScissorPixels;
// Where the time goes on the CPU side of the bridge: pipeline, library and function creation (count, total and slowest, in microseconds), and the
// last commits with what each held and how long the GPU took (commit to completion).
static uint64_t nowNs() {return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);}
static uint64_t nowUs() {return nowNs()/1000;}
struct Timed {std::atomic<uint64_t> count{0},total{0},slowest{0};
 void add(uint64_t began){const uint64_t took=nowUs()-began;count++;total+=took;uint64_t seen=slowest.load();while(took>seen && !slowest.compare_exchange_weak(seen,took)){}}};
static Timed gTimePipeline,gTimeLibrary,gTimeFunction,gTimeEncodeToCommit,gTimeKernelGate;
static std::atomic<uint64_t> gKernelGateDeclined,gGatePublishUs,gGatePendingUs,gGatePublishMax,gGatePendingMax,gGateFirstHit,gGateWaited;
// Where a frame's time goes, as histograms over power-of-two millisecond buckets (<1, <2, <4 ... <256, more): commit to completion of the
// command buffers that hold a full-screen pass (a frame's), of every other one, and a frame's encoding (creation to commit).
static std::atomic<uint64_t> gHistFrameGpu[10],gHistOtherGpu[10],gHistFrameEncode[10];
static void histAdd(std::atomic<uint64_t> *bins,uint64_t us) {unsigned b=0;const uint64_t ms=us/1000;while(b<9 && ms>=(1ull<<b))++b;bins[b]++;}
static Timed gTimeCompile;                     // the system compiler's requests (codeGenRequest), the shader cache's misses
static std::atomic<uint64_t> gCompileCached;   // requests the shader cache answered
static Timed gTimeWaitScheduled,gTimeWaitCompleted;
static Timed gTimeResourceWait;
static std::atomic<uint64_t> gResourceChecks,gResourceSkipped;
static Timed gTimeSurfaceFlush;
// Where the render server's frame gaps went (the FG rows): resource creation (buffers, textures and heaps made; IOSurface textures and
// no-copy buffers imported), timed like the rows above; then, at the commit of each frame (a command buffer with a screen-size pass),
// the time since the frame before, bucketed (25-50, 50-100, 100-250, 250-1000 ms; a longer one is an idle screen), and for the last
// eight gaps of 50 ms or more what the process's calls took in them: the frame's own encoding (creation to commit), pipelines and
// functions, libraries, system compiles, creation, imports, scheduled and completed waits, surface flushes (ms each). A gap with
// little of these is time outside the plugin: the render server's own work, or no update from its clients. Totals are the
// process's, from every thread (the shader primer's too). A few atomic loads per frame.
static Timed gTimeAlloc,gTimeImport;
static std::mutex gSlowImpLock;
static uint64_t gSlowImpUs,gSlowImpSurfUs,gSlowImpTexUs,gSlowImpBytes;
static char gSlowImpKind='-';
static void noteSlowImport(char kind,uint64_t totalUs,uint64_t surfUs,uint64_t texUs,uint64_t bytes) {
 if(totalUs<=gTimeImport.slowest.load(std::memory_order_relaxed) && totalUs<50000ull)return;
 std::lock_guard<std::mutex> lock(gSlowImpLock);
 if(totalUs>gSlowImpUs){gSlowImpUs=totalUs;gSlowImpKind=kind;gSlowImpSurfUs=surfUs;gSlowImpTexUs=texUs;gSlowImpBytes=bytes;}
}
static std::atomic<uint32_t> gSlowMemLogs{0};
struct TimedScope {
 Timed &timed;
 const char *tag;
 uint64_t detail;
 const uint64_t began=nowUs();
 TimedScope(Timed &t,const char *k=nullptr,uint64_t d=0):timed(t),tag(k),detail(d){}
 ~TimedScope(){
  const uint64_t took=nowUs()-began;
  timed.add(began);
  if(tag && took>=50000ull && gSlowMemLogs.fetch_add(1,std::memory_order_relaxed)<16u) {
   os_log(OS_LOG_DEFAULT,"ELDEN-METAL-SLOW: %{public}s detail=%llu ms=%llu",tag,(unsigned long long)detail,(unsigned long long)(took/1000ull));
  }
 }
};
struct GapTotals {uint64_t pipeline,library,compile,alloc,import,wait,flush;};
struct FrameGap {uint64_t endMs;uint32_t gapMs,encodeMs,pipelineMs,libraryMs,compileMs,allocMs,importMs,waitMs,flushMs;};
static std::mutex gGapLock;
static FrameGap gGaps[8];
static unsigned gGapCount;
static uint64_t gGapBins[4],gLastFrameUs;
// The four gaps since boot in which the process's calls took the most time (encoding, pipelines, libraries, compiles, creation,
// imports, waits): the kernel prints the table only when a report is asked for, so the last eight alone missed most of a run.
static FrameGap gTopGaps[4];
static uint32_t gapCalls(const FrameGap &g) {return g.encodeMs+g.pipelineMs+g.libraryMs+g.compileMs+g.allocMs+g.importMs+g.waitMs;}
static GapTotals gLastGapTotals;
static GapTotals gapTotals() {
 return {gTimePipeline.total.load()+gTimeFunction.total.load(),gTimeLibrary.total.load(),gTimeCompile.total.load(),gTimeAlloc.total.load(),
         gTimeImport.total.load(),gTimeWaitScheduled.total.load()+gTimeWaitCompleted.total.load()+gTimeResourceWait.total.load(),
         gTimeSurfaceFlush.total.load()};
}
static void noteFrameGap(uint64_t committedUs,uint64_t createdUs) {
 const GapTotals now=gapTotals();
 std::lock_guard<std::mutex> lock(gGapLock);
 const uint64_t last=gLastFrameUs;const GapTotals before=gLastGapTotals;
 gLastFrameUs=committedUs;gLastGapTotals=now;
 if(!last || committedUs<=last)return;
 const uint64_t gap=committedUs-last;
 if(gap<25000 || gap>=1000000)return;
 gGapBins[gap<50000?0:gap<100000?1:gap<250000?2:3]++;
 if(gap<50000)return;
 auto ms=[](uint64_t a,uint64_t b){return (uint32_t)(a>b?(a-b)/1000:0);};
 gGaps[gGapCount++%8]={committedUs/1000,(uint32_t)(gap/1000),ms(committedUs,createdUs),ms(now.pipeline,before.pipeline),
                       ms(now.library,before.library),ms(now.compile,before.compile),ms(now.alloc,before.alloc),
                       ms(now.import,before.import),ms(now.wait,before.wait),ms(now.flush,before.flush)};
 const FrameGap &noted=gGaps[(gGapCount-1)%8];
 unsigned least=0;
 for(unsigned k=1;k<4;k++)if(gapCalls(gTopGaps[k])<gapCalls(gTopGaps[least]))least=k;
 if(gapCalls(noted)>gapCalls(gTopGaps[least]))gTopGaps[least]=noted;
}
// Render passes' GPU time by shape (the PT rows), where TU_PASS_TRACE is set (the plugin sets it from /chosen elden-pass-trace=1):
// Turnip stamps each pass's GPU begin and end and keeps the last 512 passes in its ring (tu_pass_ring_read); a thread reads it every
// 50 ms, each pass once it ran, and sums them since boot by render mode (0 GMEM, 1 system memory the autotuner chose, 2 system memory
// for another reason) and by shape: mode, size, first color's VkFormat, colors, samples and flags (1 mutable view, 2 linear, 4
// unpadded, 8 loaded, 16 stored). Passes the ring dropped before they were read are counted as lost, those never run as unrun.
struct PassTraceRec {uint64_t ns;uint32_t seq;uint16_t width,height;uint8_t mode,colors,flags,swap;uint16_t draws,format;uint32_t kpx;
 uint64_t gpuBegin,gpuEnd;uint16_t fsInstrs,fsTex,fsSy,fsSs;int8_t fsWaves,fsRegs;uint8_t samples,ds;uint32_t bandwidth,verts,fsHash;};
static_assert(sizeof(PassTraceRec)==72,"turnip pass record");
struct PassShapeKey {uint16_t width,height,format;uint8_t mode,colors,samples,flags;
 bool operator<(const PassShapeKey &o) const {
  return std::tie(width,height,format,mode,colors,samples,flags)<std::tie(o.width,o.height,o.format,o.mode,o.colors,o.samples,o.flags);}};
struct PassShapeCost {uint64_t passes=0,gpuNs=0,maxNs=0,draws=0;uint16_t fsInstrs=0,fsTex=0,fsSy=0,fsSs=0;int8_t fsWaves=0,fsRegs=0;uint32_t bandwidth=0;};
static std::mutex gPassTraceLock;
static std::map<PassShapeKey,PassShapeCost> gPassShapes;
static uint64_t gPassModeCount[3],gPassModeNs[3],gPassLost,gPassUnrun;
struct CsTraceRec {
 uint32_t seq,csHash,gx,gy,gz,flushBits,pvtmemSize;
 uint16_t instrs,tex,systall,sstall,lx,ly,lz,pad0;
 int8_t waves,regs;uint8_t flags,pad1;
 uint64_t gpuPreFlush,gpuPreCs,gpuPostCs;
};
static_assert(sizeof(CsTraceRec)==72,"turnip cs record");
struct CsShapeKey {
 uint32_t csHash,gx,gy;uint16_t lx,ly;
 bool operator<(const CsShapeKey &o) const {
  return std::tie(csHash,gx,gy,lx,ly)<std::tie(o.csHash,o.gx,o.gy,o.lx,o.ly);
 }
};
struct CsShapeCost {
 uint64_t dispatches=0,execNs=0,flushNs=0,maxExecNs=0;
 uint32_t flushMask=0,pvtmem=0;
 uint16_t instrs=0,tex=0,systall=0,sstall=0;
 int8_t waves=0,regs=0;
};
static std::map<CsShapeKey,CsShapeCost> gCsShapes;
static uint64_t gCsTotalCount,gCsExecNs,gCsFlushNs,gCsLost,gCsUnrun;
static bool rotDiagOn() {static const bool on=getenv("NATIVE_METAL_ROT_DIAG")!=nullptr;return on;}
static void kernelLine(const char *format,...) __attribute__((format(printf,1,2)));
static void startPassTrace() {
 static std::atomic<bool> started{false};
 if(!getenv("TU_PASS_TRACE") || started.exchange(true))return;
 std::thread([]{
  pthread_setname_np("native-metal-passes");
  uint32_t (*passRead)(uint32_t,PassTraceRec *,uint32_t,uint32_t *)=nullptr;
  uint32_t (*csRead)(uint32_t,CsTraceRec *,uint32_t,uint32_t *)=nullptr;
  uint32_t from=0,csFrom=0;
  static PassTraceRec recs[256];
  static CsTraceRec csRecs[256];
  bool drained=false;
  uint64_t lastEmitUs=0,lastTotal=0;
  for(;;usleep(drained?5000:15000)) {
   drained=false;
   if(!passRead) {
    if(gLoaderPath.empty())continue;
    void *turnip=dlopen(gLoaderPath.c_str(),RTLD_NOW|RTLD_NOLOAD);
    if(turnip) {
     passRead=(uint32_t (*)(uint32_t,PassTraceRec *,uint32_t,uint32_t *))dlsym(turnip,"tu_pass_ring_read");
     csRead=(uint32_t (*)(uint32_t,CsTraceRec *,uint32_t,uint32_t *))dlsym(turnip,"tu_cs_ring_read");
    }
    if(!passRead)continue;
   }
   for(;;) {
    uint32_t newest=0;
    const uint32_t n=passRead(from,recs,256,&newest);
    if(!n)break;
    const uint32_t backlog=newest>=from?newest-from:0;
    const uint64_t staleUs=backlog>256?30000:100000;
    const uint64_t now=nowUs();
    const uint64_t stale=now>staleUs?now-staleUs:0;
    uint32_t taken=0;
    std::lock_guard<std::mutex> lock(gPassTraceLock);
    if(from && recs[0].seq>from)gPassLost+=recs[0].seq-from;
    for(;taken<n;taken++) {
     const PassTraceRec &p=recs[taken];
     if(!p.gpuEnd && p.ns/1000>stale)break;   // not run yet: read again at the next turn
     from=p.seq+1;
     drained=true;
     if(!p.gpuEnd || p.gpuEnd<p.gpuBegin || !p.gpuBegin){gPassUnrun++;continue;}
     const uint64_t ns=p.gpuEnd-p.gpuBegin;
     const unsigned mode=p.mode<3?p.mode:2;
     gPassModeCount[mode]++;gPassModeNs[mode]+=ns;
     PassShapeCost &c=gPassShapes[PassShapeKey{p.width,p.height,p.format,p.mode,p.colors,p.samples,(uint8_t)(p.flags&31)}];
     c.passes++;c.gpuNs+=ns;c.draws+=p.draws;
     if(ns>=c.maxNs){c.maxNs=ns;c.fsInstrs=p.fsInstrs;c.fsTex=p.fsTex;c.fsSy=p.fsSy;c.fsSs=p.fsSs;c.fsWaves=p.fsWaves;c.fsRegs=p.fsRegs;c.bandwidth=p.bandwidth;}
    }
    if(taken<n || n<256)break;
   }
   if(csRead) {
    for(;;) {
     uint32_t newest=0;
     const uint32_t n=csRead(csFrom,csRecs,256,&newest);
     if(!n)break;
     uint32_t taken=0;
     std::lock_guard<std::mutex> lock(gPassTraceLock);
     if(csFrom && csRecs[0].seq>csFrom)gCsLost+=csRecs[0].seq-csFrom;
     for(;taken<n;taken++) {
      const CsTraceRec &r=csRecs[taken];
      if(!r.gpuPostCs && newest-r.seq<512u)break;
      csFrom=r.seq+1;
      drained=true;
      if(!r.gpuPostCs || !r.gpuPreCs || !r.gpuPreFlush || r.gpuPostCs<r.gpuPreCs || r.gpuPreCs<r.gpuPreFlush){gCsUnrun++;continue;}
      const uint64_t fNs=r.gpuPreCs-r.gpuPreFlush;
      const uint64_t eNs=r.gpuPostCs-r.gpuPreCs;
      gCsTotalCount++;gCsFlushNs+=fNs;gCsExecNs+=eNs;
      CsShapeCost &c=gCsShapes[CsShapeKey{r.csHash,r.gx,r.gy,r.lx,r.ly}];
      c.dispatches++;c.execNs+=eNs;c.flushNs+=fNs;c.flushMask|=r.flushBits;
      if(eNs>=c.maxExecNs){c.maxExecNs=eNs;c.instrs=r.instrs;c.tex=r.tex;c.systall=r.systall;c.sstall=r.sstall;c.waves=r.waves;c.regs=r.regs;c.pvtmem=r.pvtmemSize;}
     }
     if(taken<n || n<256)break;
    }
   }
   if(rotDiagOn() && !nativeIsRenderServer()) {
    const uint64_t now=nowUs();
    if(now>=lastEmitUs+4000000ull) {
     uint64_t m0=0,m1=0,m2=0,ns0=0,ns1=0,ns2=0;
     std::vector<std::pair<PassShapeKey,PassShapeCost>> top;
     {
      std::lock_guard<std::mutex> lock(gPassTraceLock);
      m0=gPassModeCount[0];m1=gPassModeCount[1];m2=gPassModeCount[2];
      ns0=gPassModeNs[0];ns1=gPassModeNs[1];ns2=gPassModeNs[2];
      if(m0+m1+m2>lastTotal) {
       lastTotal=m0+m1+m2;
       top.assign(gPassShapes.begin(),gPassShapes.end());
      }
     }
     if(!top.empty()) {
      lastEmitUs=now;
      std::sort(top.begin(),top.end(),[](const auto &x,const auto &y){return x.second.gpuNs>y.second.gpuNs;});
      kernelLine("rpt sum g%llu/%llums s%llu/%llums o%llu/%llums",(unsigned long long)m0,(unsigned long long)(ns0/1000000),
                 (unsigned long long)m1,(unsigned long long)(ns1/1000000),(unsigned long long)m2,(unsigned long long)(ns2/1000000));
      for(size_t i=0;i<top.size() && i<3;i++) {
       const PassShapeKey &k=top[i].first;const PassShapeCost &c=top[i].second;
       kernelLine("rpt%zu m%u %ux%u f%u c%u s%u d%llu fl%x n%llu a%llu x%llu",i,(unsigned)k.mode,(unsigned)k.width,(unsigned)k.height,
                  (unsigned)k.format,(unsigned)k.colors,(unsigned)k.samples,(unsigned long long)(c.passes?c.draws/c.passes:0),
                  (unsigned)k.flags,(unsigned long long)c.passes,
                  (unsigned long long)(c.passes?c.gpuNs/c.passes/1000:0),(unsigned long long)(c.maxNs/1000));
       if(i==0)
        kernelLine("rsh0 i%u t%u sy%u ss%u w%d r%d bw%u",(unsigned)c.fsInstrs,(unsigned)c.fsTex,(unsigned)c.fsSy,
                   (unsigned)c.fsSs,(int)c.fsWaves,(int)c.fsRegs,(unsigned)c.bandwidth);
      }
     }
    }
   }
  }
 }).detach();
}
static std::atomic<uint64_t> gSurfaceFlushBytes,gSurfaceFlushDuplicates;
struct EncodedWork {uint32_t passes,draws,dispatches,blits;uint64_t pixels;};
struct CommitRecord {uint64_t committedUs=0,callbackUs=0,ageUs=0;int64_t scheduledUs=-1;uint32_t index=0;EncodedWork work={};};
static CommitRecord gCommitRing[32];
// Where the time between two render commits goes, by how long that interval was: [0] under 11 ms, [1] to 16.7, [2] to 33, [3] to 200 ms
// (longer ones are idle). pg = the earlier render buffer's commit-to-callback, enc = this buffer's creation-to-commit, res = what is left
// (negative when the two overlapped), kpx = the earlier one's thousands of pixels, hv = how many earlier ones were over 30 Mpx.
// ---- frame trace: one record per command buffer and per wait, appended to a file by a writer thread ----
// The file is read by the kernel's diagnostic export (BootDiagExport.c lists it), so a hang or a reset still leaves everything up to then.
// 72-byte records: type 1 command buffer {idx, t0 created, t1 committed, t2 scheduled (0: unknown), t3 completion callback, a passes, b draws,
// c thousands of pixels, d blits, tid creator thread, cpu0/cpu1 its cumulative CPU microseconds at creation and at commit, tid2 committing
// thread}; type 2 waitUntilCompleted {t0 begin, t1 end, tid, a caller (low 32 bits), cpu0 the thread's CPU time at the start, cpu1 at the end};
// type 3 the same for waitUntilScheduled; type 4 a thread's name {tid, 24 characters in t0..t2}; type 0 the file's first record {t0 nowUs() now, t1 wall clock microseconds, b process id, c wall clock
// seconds, d format version 2}; type 7 a render pass from Turnip's ring (tu_pass_ring_read) {t0 recorded, t1 its sequence, a width | height << 16, b mode (0 GMEM, 1 SYSMEM
// by the autotuner, 2 SYSMEM otherwise) | colour attachments << 8 | flags (1 mutable view, 2 linear, 4 unpadded, 8 loaded, 16 stored, 32 FDM) << 16 | the first colour
// attachment's view swap << 24, c draws | VkFormat << 16, d thousands of pixels, t2/t3 when the GPU began and ended it in microseconds of its always-on counter (0: not
// run when read; read 300 ms after it was recorded)}; type 8 a kernel submission from the Turnip kmd's ring (tu_darwin_submit_ring_read) {t0 when
// it began, t1 its sequence, a the kernel fence, b microseconds waiting for an unsubmitted sync, c microseconds in the kernel calls, d of those waiting for ring space,
// cpu0 busy answers | chunks << 16 | indirect buffers << 24}; type 12 a runtime command buffer stage (nmb_stage_ring_read, bridge patch 0022) {t0 when (us of the
// uptime clock), t1 the command buffer's id (its shared state's address; 0 the scheduler thread), a stage, b arg, c sequence}. Times are nowUs().
struct TraceRec {uint32_t type,idx;uint64_t t0,t1,t2,t3;uint32_t a,b,c,d,tid,cpu0,cpu1,tid2;};
static_assert(sizeof(TraceRec)==72,"trace record");
static TraceRec gTrace[16384];
static std::atomic<uint32_t> gTraceHead{0};
static std::atomic<bool> gTraceStarted{false};
// What this process's queues asked for with setGPUPriority:/setBackgroundGPUPriority: and how many of those reached the driver.
static std::atomic<uint32_t> gAskFg{0xffffffffu},gAskBg{0xffffffffu},gAskCount{0},gAskSent{0};
static bool nbForwardPriority(uint32_t foreground,uint32_t background);
static NBQueuePriorities gQueuePriorities;
static std::mutex gPriorityLock;
// Every diagnostic of this process (the frame trace, the sampler, Turnip's pass stamps and submission ring, the runtime's stage ring) runs only
// with SHENG_DIAG set, which the plugin sets from the boot argument diag=1 before the device opens (NativeAdrenoMetalPlugin.mm).
static bool diagOn() {static const bool on=getenv("SHENG_DIAG")!=nullptr;return on;}
static uint32_t threadCpuUs() {
 thread_basic_info_data_t info;mach_msg_type_number_t count=THREAD_BASIC_INFO_COUNT;
 if(thread_info(pthread_mach_thread_np(pthread_self()),THREAD_BASIC_INFO,(thread_info_t)&info,&count)!=KERN_SUCCESS)return 0;
 return (uint32_t)((uint64_t)(info.user_time.seconds+info.system_time.seconds)*1000000ull+(uint64_t)(info.user_time.microseconds+info.system_time.microseconds));
}
static uint32_t threadIdLow() {uint64_t id=0;pthread_threadid_np(NULL,&id);return (uint32_t)id;}
static bool traceWanted() {static const bool on=diagOn() && nativeIsRenderServer();return on;}
static void tracePush(const TraceRec &rec) {
 if(!traceWanted())return;
 if(rec.type==12 && (rec.a>=40 || !native_gpu_latency_stage(rec.a)))return;
 if(rec.type==9 || rec.type==10 || rec.type==11)return;
 const uint32_t at=gTraceHead.fetch_add(1);
 gTrace[at%16384]=rec;
 gTrace[at%16384].idx=rec.type==1?rec.idx:at;
}
// The runtime's compact stage ring has a 16-bit argument. Keep memory sizes and
// handle halves directly from its full-width diagnostic hook in the file.
static void traceRuntimeWide(uint64_t id,uint32_t stage,uint32_t argument) {
 TraceRec rec{};rec.type=22;rec.t0=nowUs();rec.t1=id;rec.a=stage;rec.b=argument;tracePush(rec);
}
static thread_local uint64_t tEncodeBatchId;
static void traceThread(uint32_t role) {
 if(!diagOn() || !gpuTraceOn() || !gFrameTransport)return;
 uint64_t tid=0;pthread_threadid_np(nullptr,&tid);
 static std::atomic<uint64_t> seen[128];const uint64_t key=(tid<<2)|role;
 for(auto &slot:seen) {
  uint64_t value=slot.load();if(value==key)return;
  if(!value && slot.compare_exchange_strong(value,key)) {
   NativeGpuTraceRecord rec{};rec.event=GpuTraceThread;rec.value[0]=tid;rec.value[1]=role;
   pthread_getname_np(pthread_self(),(char *)&rec.value[2],32);(void)gFrameTransport(NativeGpuTraceMethod,&rec,sizeof(rec));return;
  }
 }
}
// Types 14/15 persist CPU-side phases beside runtime stages in frames.trace.
static void frontStage(uint64_t command,uint64_t commit,uint32_t phase,uint64_t bytes=0,uint32_t surfaces=0) {
 if(!diagOn())return;
 uint64_t tid=0;pthread_threadid_np(nullptr,&tid);
 TraceRec rec={};rec.type=15;rec.t0=nowUs();rec.t1=command;rec.t2=commit;rec.t3=tEncodeBatchId;
 rec.a=phase;rec.b=(uint32_t)tid;rec.c=surfaces;rec.d=(uint32_t)(bytes>>10);tracePush(rec);
}
// d: at a batch's end (phase 3), the CPU time the encoding thread spent in it, in us (the rest of its run was waiting).
static void batchStage(uint64_t batch,uint32_t phase,uint64_t queuedUs,uint32_t tasks,uint32_t depth,uint32_t cpuUs=0) {
 if(!diagOn())return;
 TraceRec rec={};rec.type=14;rec.t0=nowUs();rec.t1=batch;rec.t2=queuedUs;rec.a=phase;rec.b=tasks;rec.c=depth;rec.d=cpuUs;rec.tid=threadIdLow();tracePush(rec);
}
static thread_local uint64_t tDetailCommand;
static std::atomic<uint64_t> gDetailSequence{0};
static uint64_t blockInvoke(id block) {
 if(!block)return 0;
 uintptr_t function=0;memcpy(&function,(const char *)(__bridge const void *)block+16,sizeof function);return function;
}
static void detailDefinition(uint64_t key,const char *label) {
 static std::atomic<uint64_t> seen[1024];
 if(!key || !label)return;
 for(auto &slot:seen) {
  uint64_t old=slot.load(std::memory_order_relaxed);if(old==key)return;
  if(!old && slot.compare_exchange_strong(old,key)) {
   char text[64]={};strncpy(text,label,sizeof text-1);
   for(unsigned part=0;part<2;++part) {
    uint64_t words[4]={};memcpy(words,text+part*32,32);
    TraceRec rec{};rec.type=19;rec.t0=key;rec.a=part;memcpy(&rec.t1,words,24);memcpy(&rec.b,(char *)words+24,8);tracePush(rec);
   }
   return;
  }
 }
}
static void detailPoint(uint64_t id,uint32_t kind,uint32_t phase,uint64_t command,uint64_t object,uint64_t function,
                        uint64_t began,uint64_t parent,uint64_t queued,uint32_t line=0,uint64_t ended=0) {
 const uint64_t now=ended?ended:nowUs();
 uint64_t tid=0;pthread_threadid_np(nullptr,&tid);
 TraceRec rec{};rec.type=17;rec.t0=now;rec.t1=id;rec.t2=command;rec.t3=object;
 rec.a=kind|(phase<<16);rec.b=(uint32_t)tid;rec.c=(uint32_t)function;rec.d=(uint32_t)(function>>32);
 rec.cpu0=(uint32_t)(began?now-began:0);rec.cpu1=line;tracePush(rec);
 if(phase!=1) {
  TraceRec link{};link.type=18;link.t0=now;link.t1=id;link.t2=parent;link.t3=queued;
  link.a=(uint32_t)began;link.b=(uint32_t)(began>>32);tracePush(link);
 }
}
struct DetailCommandScope {
 uint64_t previous;
 explicit DetailCommandScope(uint64_t command):previous(tDetailCommand){tDetailCommand=command;}
 ~DetailCommandScope(){tDetailCommand=previous;}
};
struct DetailSpan {
 uint64_t id=0,began=0,command=0,object=0,function=0,parent=0;uint32_t kind=0;bool announced=false;
 DetailSpan(uint32_t k,uint64_t o,uint64_t f=0,bool announce=false):object(o),function(f),kind(k),announced(announce) {
  if(!diagOn())return;
  id=++gDetailSequence;began=nowUs();command=tDetailCommand;
  if(announce){detailPoint(id,kind,1,command,object,function,0,parent,0);began=nowUs();}
 }
 ~DetailSpan(){if(id){uint64_t end=nowUs();if(announced || end-began>=250)detailPoint(id,kind,2,command,object,function,began,parent,0,0,end);}}
};
static uint64_t encodeCommandOf(id);
static void traceStartWriter();
// type 5 swap served by the scanout client: {idx, t0 offer arrived, t1 GPU copy returned, t2 swap completed, a sequence, b result}
extern "C" void NBTraceSwap(uint64_t offered,uint64_t copied,uint64_t completed,uint32_t sequence,uint32_t result) {
 TraceRec rec={};rec.type=5;rec.t0=offered;rec.t1=copied;rec.t2=completed;rec.a=sequence;rec.b=result;tracePush(rec);
 traceStartWriter();
}
static void traceNote(uint32_t tid) {
 static std::atomic<uint32_t> seen[64];
 for(unsigned i=0;i<64;i++){uint32_t v=seen[i].load();if(v==tid)return;if(!v){uint32_t zero=0;if(seen[i].compare_exchange_strong(zero,tid))break;if(seen[i].load()==tid)return;}}
 TraceRec rec={};rec.type=4;rec.tid=tid;pthread_getname_np(pthread_self(),(char *)&rec.t0,24);tracePush(rec);
}

// The runtime loads Turnip after this process may have started; its handle is local to it, so the exported setter is found by the path.
static bool nbForwardPriority(uint32_t foreground,uint32_t background) {
 typedef bool (*SetPriority)(uint32_t,uint32_t);
 static std::atomic<SetPriority> setter{nullptr};
 SetPriority fn=setter.load();
 if(!fn) {
  if(gLoaderPath.empty())return false;
  void *turnip=dlopen(gLoaderPath.c_str(),RTLD_NOW|RTLD_NOLOAD);
  if(!turnip)return false;
  fn=(SetPriority)dlsym(turnip,"tu_darwin_set_priority");
  dlclose(turnip);
  if(!fn)return false;
  setter.store(fn);
 }
 gAskCount.fetch_add(1);
 if(!fn(foreground,background))return false;
 gAskSent.fetch_add(1);gAskFg.store(foreground);gAskBg.store(background);return true;
}
static void traceStartWriter() {
 // The file is the render server's: SpringBoard, which runs as the same user, opened the same path with O_TRUNC and the two processes'
 // records overwrote each other's at their own offsets (untagged-3f2bd680: SpringBoard's header, two interleaved stage sequences).
 // Only the render server writes the file; no other process reads its Turnip rings.
 static const bool render=nativeIsRenderServer();
 if(!diagOn() || !render)return;
 bool expected=false;
 if(!gTraceStarted.compare_exchange_strong(expected,true))return;
 std::thread([]{
  pthread_setname_np("frame-trace");
  int fd=-1;
  // The render server's trace file: backboardd's cache on iPadOS; on macOS a directory of its own under /private/var/tmp, which
  // WindowServer may write (its shader cache lies beside it).
  static const char *const paths[]={"/private/var/mobile/Library/Caches/com.apple.backboardd/m2v/frames.trace","/private/var/root/Library/Caches/com.apple.backboardd/m2v/frames.trace",
   "/private/var/tmp/NativeAdrenoMetal.trace/frames.trace"};
  mkdir("/private/var/tmp/NativeAdrenoMetal.trace",0755);
  uint32_t written=0;
  struct PassRec {uint64_t ns;uint32_t seq;uint16_t width,height;uint8_t mode,colors,flags,swap;uint16_t draws,format;uint32_t kpx;uint64_t gpuBegin,gpuEnd;uint16_t fsInstrs,fsTex,fsSy,fsSs;int8_t fsWaves,fsRegs;uint8_t samples,ds;uint32_t bandwidth,verts,fsHash;};
  struct SubRec {uint64_t ns;uint32_t seq,fence,syncWaitUs,callUs,spaceWaitUs;uint16_t busy;uint8_t chunks,buffers;};
  static_assert(sizeof(PassRec)==72 && sizeof(SubRec)==32,"turnip ring records");
  uint32_t passFrom=0,subFrom=0;
  void *turnip=nullptr;
  uint32_t (*passRead)(uint32_t,PassRec *,uint32_t,uint32_t *)=nullptr;
  uint32_t (*subRead)(uint32_t,SubRec *,uint32_t,uint32_t *)=nullptr;
  void (*copyStats)(uint64_t *)=nullptr;
  uint64_t copyLast[16]={};
  bool header=false;
  for(;;) {
   usleep(250000);
   if(render && fd<0)for(const char *path:paths){fd=open(path,O_WRONLY|O_CREAT|O_TRUNC,0644);if(fd>=0)break;}
   if(render && fd<0)continue;
   if(!turnip && !gLoaderPath.empty()) {   // the runtime loads Turnip after this thread may have started
    turnip=dlopen(gLoaderPath.c_str(),RTLD_NOW|RTLD_NOLOAD);
    if(turnip) {
     passRead=(uint32_t (*)(uint32_t,PassRec *,uint32_t,uint32_t *))dlsym(turnip,"tu_pass_ring_read");
     subRead=(uint32_t (*)(uint32_t,SubRec *,uint32_t,uint32_t *))dlsym(turnip,"tu_darwin_submit_ring_read");
     copyStats=(void (*)(uint64_t *))dlsym(turnip,"tu_copy_row_stats");
    }
   }
   if(render && !header) {
    header=true;
    struct timeval wall;gettimeofday(&wall,nullptr);
    TraceRec rec={};rec.type=0;rec.t0=nowUs();rec.t1=(uint64_t)wall.tv_sec*1000000ull+(uint64_t)wall.tv_usec;rec.b=(uint32_t)getpid();rec.c=(uint32_t)wall.tv_sec;rec.d=2;tracePush(rec);
   }
   // Turnip's own rings (render passes, kernel submissions) go into the same file, in the order they are read.
   if(passRead) {
    PassRec recs[64];uint32_t newest=0;
    for(;;) {
     const uint32_t n=passRead(passFrom,recs,64,&newest);
     // A pass recorded in the last 300 ms may not have run yet: it is read, with its GPU times, at the next turn.
     const uint64_t ripe=nowUs()-300000;
     uint32_t taken=0;
     for(uint32_t i=0;i<n && recs[i].ns/1000<=ripe;i++,taken++) {
      const PassRec &p=recs[i];
      TraceRec rec={};rec.type=7;rec.t0=p.ns/1000;rec.t1=p.seq;rec.a=p.width|(uint32_t)p.height<<16;
      rec.b=p.mode|(uint32_t)p.colors<<8|(uint32_t)p.flags<<16|(uint32_t)p.swap<<24;rec.c=p.draws|(uint32_t)p.format<<16;rec.d=p.kpx;
      rec.t2=p.gpuBegin/1000;rec.t3=p.gpuEnd/1000;
      if(render) {
       tracePush(rec);
       // type 13, the pass's shader and geometry figures (read with type 7 by seq): a = instructions | texture fetches << 16, b = (sy) | (ss) stalls << 16,
       // c = waves | GPR << 8 | samples << 16 | depth/stencil << 24, d = bandwidth per sample, tid = vertices
       TraceRec detail={};detail.type=13;detail.t0=p.ns/1000;detail.t1=p.seq;
       detail.a=p.fsInstrs|(uint32_t)p.fsTex<<16;detail.b=p.fsSy|(uint32_t)p.fsSs<<16;
       detail.c=(uint8_t)p.fsWaves|(uint32_t)(uint8_t)p.fsRegs<<8|(uint32_t)p.samples<<16|(uint32_t)p.ds<<24;
       detail.d=p.bandwidth;detail.tid=p.verts;
       detail.cpu0=p.fsHash;   // the heaviest fragment shader's tu_hash32, joined to the pipeline log's names
       tracePush(detail);
      }
      passFrom=p.seq+1;
     }
     if(n<64 || taken<n)break;
    }
   }
   if(!render)continue;   // the submissions, stages and file are the render server's
   if(subRead) {
    SubRec recs[64];uint32_t newest=0;
    for(;;) {
     const uint32_t n=subRead(subFrom,recs,64,&newest);
     for(uint32_t i=0;i<n;i++) {
      const SubRec &p=recs[i];
      TraceRec rec={};rec.type=8;rec.t0=p.ns/1000;rec.t1=p.seq;rec.a=p.fence;rec.b=p.syncWaitUs;rec.c=p.callUs;rec.d=p.spaceWaitUs;
      rec.cpu0=p.busy|(uint32_t)p.chunks<<16|(uint32_t)p.buffers<<24;
      tracePush(rec);subFrom=p.seq+1;
     }
     if(n<64)break;
    }
   }
   {
    struct StageRec {uint64_t ns,id;uint32_t seq;uint16_t stage,arg;};
    static_assert(sizeof(StageRec)==24,"stage record");
    static uint64_t stageFrom=0;
    StageRec recs[256];
    for(;;) {
     uint64_t next=stageFrom;
     const size_t n=nmb_stage_ring_read(stageFrom,recs,256,&next);
     for(size_t i=0;i<n;i++) {
      TraceRec rec={};rec.type=12;rec.t0=recs[i].ns/1000;rec.t1=recs[i].id;rec.a=recs[i].stage;rec.b=recs[i].arg;rec.c=recs[i].seq;
      tracePush(rec);
     }
     stageFrom=next;
     if(n<256)break;
    }
   }
   if(copyStats) {
    uint64_t now[16]={};copyStats(now);
    if(memcmp(now,copyLast,sizeof now)) {
     memcpy(copyLast,now,sizeof now);
     TraceRec rec={};rec.type=11;rec.t0=nowUs();rec.t1=now[0]|now[3]<<32;rec.t2=now[1]|now[4]<<32;rec.t3=now[2];
     rec.a=(uint32_t)now[5];rec.b=(uint32_t)now[6];rec.c=(uint32_t)now[7];rec.d=(uint32_t)now[9];rec.tid=(uint32_t)now[8];rec.cpu0=(uint32_t)(now[8]>>32);
     tracePush(rec);
    }
   }
   uint32_t head=gTraceHead.load();
   if(head<written+4)continue;
   head-=4;                                   // records still being filled stay for the next round
   if(head-written>16000)written=head-16000;   // the ring lapped the writer: the oldest are gone
   // The file stops growing at kFramesTraceCap (64 MiB): it stays within half of the diagnostic export region, and Data never
   // holds more than that of it. Later records are dropped.
   static constexpr uint64_t kFramesTraceCap=64ull<<20;
   static uint64_t fileBytes=0;
   while(written<head){
    uint32_t n=head-written;const uint32_t room=16384-written%16384;if(n>room)n=room;
    const uint64_t left=(kFramesTraceCap-fileBytes)/sizeof(TraceRec);
    if(!left){written=head;break;}
    if(n>left)n=(uint32_t)left;
    if(write(fd,&gTrace[written%16384],n*sizeof(TraceRec))<0)break;
    written+=n;fileBytes+=n*sizeof(TraceRec);
   }
   // A test boot ends in a reset, not a shutdown: what was written reaches the disk every two seconds at the latest.
   static uint64_t syncedBytes=0;static uint32_t turns=0;
   if(++turns%8==0 && syncedBytes!=fileBytes){fsync(fd);syncedBytes=fileBytes;}
  }
 }).detach();
}

struct FrameAttribution {
 uint64_t prevCommitUs=0,prevCtcUs=0,prevKpx=0;
 struct Bin {uint32_t n=0,heavy=0;uint64_t sumI=0,sumPg=0,sumEnc=0,sumKpx=0;int64_t sumRes=0;} bins[4];
};
static FrameAttribution gAttribution;
// Who calls waitUntilCompleted: the caller's return address (the 36 low bits) and its caller's, with a count and the total wait.
struct WaitCaller {std::atomic<uint64_t> lr{0},lr2{0};std::atomic<uint32_t> n{0};std::atomic<uint64_t> us{0};char thread[24]={0},symbol[28]={0};};
static WaitCaller gWaitCallers[8];
static void noteWaitCaller(uint64_t lr,uint64_t lr2,uint64_t us) {
 for(unsigned i=0;i<8;i++) {
  uint64_t seen=gWaitCallers[i].lr.load();
  if(!seen){uint64_t zero=0;if(gWaitCallers[i].lr.compare_exchange_strong(zero,lr)){
   gWaitCallers[i].lr2=lr2;pthread_getname_np(pthread_self(),gWaitCallers[i].thread,sizeof gWaitCallers[i].thread);
   Dl_info info;if(dladdr((void*)(uintptr_t)lr2,&info)&&info.dli_sname)strlcpy(gWaitCallers[i].symbol,info.dli_sname,sizeof gWaitCallers[i].symbol);
  }seen=gWaitCallers[i].lr.load();}
  if(seen==lr){gWaitCallers[i].n++;gWaitCallers[i].us+=us;return;}
 }
}
static std::mutex gCommitLock;
static std::atomic<uint64_t> gLastCommitUs{0};
// Command buffers committed in the last windowUs microseconds (at most the ring's 32): shader priming waits while the render server animates.
extern "C" unsigned native_bridge_metal_recent_commits(uint64_t windowUs) {
 const uint64_t now=nowUs();unsigned n=0;
 std::lock_guard<std::mutex> lock(gCommitLock);
 for(const CommitRecord &r: gCommitRing)if(r.index && r.committedUs<=now && now-r.committedUs<=windowUs)n++;
 return n;
}
extern "C" uint64_t native_bridge_metal_last_commit_age_us(void) {
 const uint64_t last=gLastCommitUs.load(std::memory_order_acquire);
 if(!last)return UINT64_MAX;
 const uint64_t now=nowUs();
 return now>=last?(now-last):0;
}
static std::mutex gProblemLock;
static char gLastProblems[2][200];
// The process's first problem, kept: a client process has no telemetry table, and its first refusal is usually the cause of the rest.
static char gFirstProblem[200];
// Called once with the first problem, on the thread that hit it: a polling reader missed WidgetRenderer's, which crashed within its first second.
void (*native_bridge_metal_problem_hook)(const char *);
// One diagnostic line (at most 62 characters) into the kernel's console log, set by the plugin for client processes (bili Root-409: a
// GL flush waited forever on a command buffer whose scheduled handlers never ran, with nothing in any log a board reads).
void (*native_bridge_metal_kernel_line_hook)(const char *);
static void kernelLine(const char *format,...) __attribute__((format(printf,1,2)));
static void kernelLine(const char *format,...) {
 char text[64];va_list args;va_start(args,format);vsnprintf(text,sizeof text,format,args);va_end(args);
 if(native_bridge_metal_kernel_line_hook)native_bridge_metal_kernel_line_hook(text);
}
// A long text (a refusal) whole, in continuation lines of 40 characters: "<tag> #n .k <part>" (at most 8 lines, 320 characters).
static void kernelText(uint32_t n,const char *tag,const char *text) {
 if(!text || !text[0])return;
 const size_t length=strlen(text);
 for(size_t at=0,k=0;at<length && k<8;at+=40,k++)kernelLine("%s #%u .%zu %.40s",tag,n,k,text+at);
}
// Shader priming's thread: its refusals (a vertex function primed without the vertex descriptor its app gives it) are counted, not
// reported, so the first problem and the last ones stay the clients' own.
// Process-local evidence in a diagnostic boot, carried in the existing kernel text channel.
// Only the selected client emits these notifications. They do not schedule GPU work.
static bool iconMetalTrace() {
 return gpuTraceOn() && gFrameTransport && getenv("NATIVE_METAL_TRACE_CLIENT")!=nullptr;
}
static void iconMetalText(const char *line) {
 NativeGpuTraceRecord rec{};
 rec.event=GpuTraceProblem;
 strlcpy((char *)&rec.value[1],line,sizeof(rec.value)-sizeof(rec.value[0]));
 (void)gFrameTransport(NativeGpuTraceMethod,&rec,sizeof(rec));
}
static thread_local bool tQuietProblems;
extern "C" void native_bridge_metal_quiet_problems(bool quiet) {tQuietProblems=quiet;}
// Notes every process makes and that change nothing it draws: they must not stand in the one line a client's failure is reported on.
static bool harmlessProblem(NSString *what) {
 for(NSString *prefix in @[@"native-metal: no device answer",@"native-metal: setGPUPriority",@"native-metal: setBackgroundGPUPriority",
                           @"native-metal: binary archive refused",@"native-metal: texture layouts are"])
  if([what hasPrefix:prefix])return true;
 return false;
}
static void noteProblem(NSString *what) {
 gProblems++;
 if(tQuietProblems)return;
 std::lock_guard<std::mutex> lock(gProblemLock);
 // The client's line shows its latest real problem (a later failure is what ends a process; the first one was often a harmless note).
 if(!harmlessProblem(what)) {
  char line[sizeof gFirstProblem];
  strlcpy(line,what.UTF8String?:"?",sizeof line);
  if(strcmp(line,gFirstProblem)) {
   memcpy(gFirstProblem,line,sizeof line);
   if(native_bridge_metal_problem_hook)native_bridge_metal_problem_hook(gFirstProblem);
  }
 }
 // With gpu-trace=1 each distinct refusal text reaches the kernel GPU ring (event 65, 88 characters a part), for the processes
 // whose crash follows a nil Metal object (iconservicesagent in untagged-102cb4a069).
 if(gpuTraceOn() && gFrameTransport) {
  const char *text=what.UTF8String?:"?";const size_t length=strlen(text);
  for(uint64_t part=0;part<2 && part*88<length;++part) {
   NativeGpuTraceRecord rec{};rec.event=GpuTraceProblem;rec.value[0]=part;
   strncpy((char *)&rec.value[1],text+part*88,88);(void)gFrameTransport(NativeGpuTraceMethod,&rec,sizeof(rec));
  }
 }
 memcpy(gLastProblems[1],gLastProblems[0],sizeof gLastProblems[0]);
 strlcpy(gLastProblems[0],what.UTF8String?:"?",sizeof gLastProblems[0]);
}
// A note from the plugin (NativeAdrenoMetalPlugin.mm), for the telemetry's problem lines.
extern "C" void native_bridge_metal_note(const char *what) {noteProblem([NSString stringWithUTF8String:what]?:@"?");}
// NMB_LOG_STDERR: also on stderr (a daemon's NSLog reaches only the unified log, which a bring-up board does not read).
static bool logToStderr() {static bool on=getenv("NMB_LOG_STDERR")!=nullptr;return on;}
// The GPU stack's log lines (log-gpu=1 on the boot line: the plugin sets SHENG_LOG_GPU): the log output, the pipeline journal. The problem notes that feed
// the status rows (noteProblem) are kept either way. A line goes to the system log as a public string: NSLog's object arguments are
// stored redacted on macOS 27 (every line of a refusal's text read "<private>" in the log archive).
static bool logGpuOn() {static const bool on=getenv("SHENG_LOG_GPU")!=nullptr;return on;}
#define GLOG(...) do{if(logGpuOn()){NSString *glogText=[NSString stringWithFormat:__VA_ARGS__];\
 os_log(OS_LOG_DEFAULT,"%{public}s",glogText.UTF8String?:"?");}}while(0)
#define NBLOG(...) do{NSString *nbText=[NSString stringWithFormat:__VA_ARGS__];GLOG(@"%@",nbText);noteProblem(nbText);\
 if(logToStderr())fprintf(stderr,"%s: %.140s\n",getprogname(),nbText.UTF8String?:"?");}while(0)
// The render server does not get past the loss of its GPU context: CoreAnimation keeps submitting to the dead context and
// the display shows the surfaces it composed last until backboardd restarts (the hang's evidence is in the host's KGSL log
// and the context's loss mask, not here). End it once its completed handlers have seen the error; launchd starts it
// again, SpringBoard with it, and the screen comes back at the lock screen. Other clients get AccessRevoked and decide.
static bool isRenderServer() {return nativeIsRenderServer();}
static void endRenderServerAfterGpuLoss() {
 static std::atomic<bool> ending{false};
 if(!isRenderServer() || ending.exchange(true))return;
 NBLOG(@"native-metal: the render server's GPU context is lost; ending %s so launchd starts it again",getprogname());
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(500*NSEC_PER_MSEC)),dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),^{
  kill(getpid(),SIGTERM);
 });
}
// The pixel formats textures were asked for (first eight distinct), with how many were refused: native_bridge_metal_formats.
static uint32_t gFormats[8];static unsigned gFormatCount;static std::atomic<uint64_t> gTextureRefusals;
// Textures over IOSurfaces: made, refused, and how many of the requests named a planar surface.
static std::atomic<uint64_t> gSurfaceTextures,gSurfaceRefusals,gSurfacePlanar,gSurfaceB3a8;
static std::atomic<uint64_t> gSurfaceRotations[5];
static uint64_t textureRotation(id descriptor) {
 SEL sel=sel_registerName("rotation");
 return [descriptor respondsToSelector:sel]?((NSUInteger (*)(id,SEL))objc_msgSend)(descriptor,sel):0;
}
static bool textureFlag(id descriptor,const char *name) {
 SEL sel=sel_registerName(name);
 return [descriptor respondsToSelector:sel] && ((BOOL (*)(id,SEL))objc_msgSend)(descriptor,sel);
}
// Diagnostic, render server only, while /private/var/ngpu/debug/texture-log exists when it starts: every texture made over an
// IOSurface or a no-copy buffer is logged "native-metal: texture-log ..." with the surface's own size, rows, format and planes
// next to the texture's, to tell which memory and which shape a garbled layer was drawn from.
static const bool gLogTextures=isRenderServer() && access("/private/var/ngpu/debug/texture-log",F_OK)==0;
static std::atomic<uint64_t> gTexturesLogged;
// The first 2000 texture-log lines, then every 100th: the uploads run every frame.
static bool textureLogTurn() {const uint64_t n=++gTexturesLogged;return n<=2000 || n%100==0;}
static void logTexture(const char *kind,MTLTextureDescriptor *d,IOSurfaceRef surface,NSUInteger plane,const void *bytes,
                       NSUInteger offset,NSUInteger row,bool made) {
 if(!textureLogTurn())return;
 const uint64_t n=gTexturesLogged.load();
 if(surface)
  GLOG(@"native-metal: texture-log %llu %s %s desc %lux%lu fmt %lu rot %lu | surface id %u %zux%zu rows %zu fmt %08x planes %zu "
        @"plane %lu alloc %zu | offset %lu rows %lu",(unsigned long long)n,kind,made?"made":"REFUSED",(unsigned long)d.width,
        (unsigned long)d.height,(unsigned long)d.pixelFormat,(unsigned long)textureRotation(d),IOSurfaceGetID(surface),
        IOSurfaceGetWidth(surface),IOSurfaceGetHeight(surface),IOSurfaceGetBytesPerRow(surface),IOSurfaceGetPixelFormat(surface),
        IOSurfaceGetPlaneCount(surface),(unsigned long)plane,IOSurfaceGetAllocSize(surface),(unsigned long)offset,(unsigned long)row);
 else
  GLOG(@"native-metal: texture-log %llu %s %s desc %lux%lu fmt %lu | memory %p offset %lu rows %lu",(unsigned long long)n,kind,
        made?"made":"REFUSED",(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.pixelFormat,bytes,(unsigned long)offset,
        (unsigned long)row);
}
// The last refused surface texture: the check that refused it (1 plane, 2 base, 3 plane range, 4 import, 5 texture), the surface's format,
// planes, requested plane, plane offset, plane row bytes and allocation, and the descriptor's size and pixel format.
struct SurfaceRefusal {uint32_t step,format,planes,plane,pixelFormat;uint64_t offset,row,allocation,width,height,surfaceWidth,surfaceHeight,rotation;bool framebufferOnly;};
static SurfaceRefusal gSurfaceLastRefusal;
#if !TARGET_OS_OSX
// Shader priming's progress (PrimeShaders.h, in the plugin), for the PR row. Weak here: the plugin's own definition wins, and a host
// binary that links the frontend without the plugin (every check-*-host.py test) has zeroes instead of an undefined symbol.
extern "C" {
__attribute__((weak)) volatile uint32_t native_prime_compiling;
__attribute__((weak)) volatile uint32_t native_prime_libraries_done;
__attribute__((weak)) volatile uint32_t native_prime_libraries_total;
__attribute__((weak)) volatile uint32_t native_prime_made;
__attribute__((weak)) volatile uint32_t native_prime_rate;
__attribute__((weak)) volatile uint32_t native_prime_functions_resumed;
__attribute__((weak)) volatile uint32_t native_prime_libraries_primed;   // libraries this process's passes compiled
__attribute__((weak)) volatile uint32_t native_prime_libraries_skipped;  // other GPUs' driver bundles (whole system) or not loaded here
__attribute__((weak)) volatile uint32_t native_prime_pass_complete;
__attribute__((weak)) volatile uint32_t native_prime_libraries_failed;
__attribute__((weak)) volatile uint32_t native_prime_functions_refused;
__attribute__((weak)) volatile uint32_t native_prime_functions_skipped;
__attribute__((weak)) volatile uint32_t native_prime_inventory_failed;
__attribute__((weak)) volatile uint32_t native_prime_scope;              // 0 no pass yet, 1 loaded bundles only, 2 the whole system
}
#endif
static void refuseSurface(uint32_t step,IOSurfaceRef surface,MTLTextureDescriptor *d,NSUInteger plane,uint64_t offset,uint64_t row) {
 const uint32_t n=++gSurfaceRefusals;
 SurfaceRefusal r={step,surface?IOSurfaceGetPixelFormat(surface):0,surface?(uint32_t)IOSurfaceGetPlaneCount(surface):0,(uint32_t)plane,
                   d?(uint32_t)d.pixelFormat:0,offset,row,surface?IOSurfaceGetAllocSize(surface):0,d?d.width:0,d?d.height:0,
                   surface?IOSurfaceGetWidth(surface):0,surface?IOSurfaceGetHeight(surface):0,textureRotation(d),textureFlag(d,"framebufferOnly")};
 if(step<=3 && (n<=8 || (n&63)==0))
  NBLOG(@"refuseSurface step=%u n=%u sf=%#x planes=%u/%u pf=%u off=%llu row=%llu alloc=%llu d=%lux%lu s=%lux%lu rot=%llu fbo=%u",
        r.step,n,r.format,r.plane,r.planes,r.pixelFormat,(unsigned long long)r.offset,(unsigned long long)r.row,
        (unsigned long long)r.allocation,(unsigned long)r.width,(unsigned long)r.height,
        (unsigned long)r.surfaceWidth,(unsigned long)r.surfaceHeight,(unsigned long long)r.rotation,(unsigned)r.framebufferOnly);
 std::lock_guard<std::mutex> lock(gProblemLock);gSurfaceLastRefusal=r;
}
static void noteFormat(uint32_t format,bool made) {
 std::lock_guard<std::mutex> lock(gProblemLock);
 if(!made)gTextureRefusals++;
 for(unsigned i=0;i<gFormatCount;i++)if(gFormats[i]==format)return;
 if(gFormatCount<8)gFormats[gFormatCount++]=format;
}
// The system's own front end (MTLCompiler.framework, which MTLCompilerService runs for Apple's newLibraryWithSource: and stitched
// libraries) answers a request here, in the client, with a metallib of AIR, which is then loaded as any library from data. The reply,
// to a block called before the request returns, is a header whose u32s at 8 and 12 are its own size and that of the warnings after it,
// then the metallib. One service per process, one request at a time.
typedef void (^NBCodeGenReply)(int32_t status,const void *reply,size_t length,const char *message);
// The compiler was written for MTLCompilerService's threads and recurses deeply; here it runs on whatever thread asked, and a dispatch
// worker's 512 KiB stack was too small for it (Aztec Ruins' shaders: a stack-protector abort inside libGPUCompilerImplLazy). A request
// runs on a thread of its own with a 16 MiB stack, the caller waiting.
// Persistent 16 MiB MSL/stitch worker pool: eliminates per-call 16 MiB pthread_create/pthread_join churn.
static void onLargeStack(void (^body)(void)) {
 nbcompile::pool().runSyncOnMsl(body);
}
// A request's reply depends only on its bytes and the compiler, so writable same-user caches share it
// (native-metal-shaders/SHA256.reply, SHA-256 of MTLCompiler's LC_UUID, the request type and its bytes): an
// app that compiles its shaders from source at every launch (GFXBench spends minutes of Clang and LLVM loading a test)
// compiles each one once. A file is the magic, the warning and metallib lengths and the SHA-256 of both, then both; it is
// written to a temporary name and renamed, and one that does not check out is compiled again. Failures are not kept.
// NATIVE_METAL_NO_SHADER_CACHE=1 turns it off.
// The directory is the same-user shared one, else the directory the device's pipeline cache opened in (gCacheRoot), which the
// plugin has found writable under the process's sandbox, else the user's Caches directory. macOS's iconservicesagent may write
// its Metal cache directory but not Library/Caches: with the replies only there it kept none, and each of its launches compiled
// every request again.
static std::string gCacheRoot;   // the pipeline cache directory the device opened with (native_bridge_metal_open)
// The system shader cache as this process uses it (native_bridge_metal_system_cache): 0 not named, 1 read as a layer, 2 filled by
// this process, 3 refused; its directory or the refusal's reason; and the compiler replies the layer answered.
static int gSystemCacheState;
static std::string gSystemCacheText;
static std::atomic<uint64_t> gCompileSystem;
struct NBShaderCacheHeader {uint32_t magic,warningBytes;uint64_t metallibBytes;unsigned char digest[CC_SHA256_DIGEST_LENGTH];};
static const uint32_t kNBShaderCacheMagic=0x3143534e;   // "NSC1"
static NSString *shaderCacheName(const unsigned char uuid[16],uint32_t type,const std::vector<uint8_t> &request) {
 CC_SHA256_CTX context;CC_SHA256_Init(&context);
 CC_SHA256_Update(&context,uuid,16);CC_SHA256_Update(&context,&type,sizeof type);
 CC_SHA256_Update(&context,request.data(),(CC_LONG)request.size());
 unsigned char key[CC_SHA256_DIGEST_LENGTH];CC_SHA256_Final(key,&context);
 char name[2*CC_SHA256_DIGEST_LENGTH+8];
 for(int i=0;i<CC_SHA256_DIGEST_LENGTH;i++)snprintf(name+2*i,3,"%02x",key[i]);
 strlcat(name,".reply",sizeof name);
 return @(name);
}
static NSString *shaderCachePath(NSString *name) {
 static std::mutex dirLock;
 static NSString *directory;
 if(getenv("NATIVE_METAL_NO_SHADER_CACHE"))return nil;
 NSString *dir=nil;
 {
  std::lock_guard<std::mutex> guard(dirLock);
  if(!directory) {
   const std::string shared=sharedShaderCacheDirectory();
   NSMutableArray<NSString *> *roots=[NSMutableArray array];
   // The process that fills the system cache keeps its replies there, where every process reads them.
   if(gSystemCacheState==2 && !gCacheRoot.empty())[roots addObject:@(gCacheRoot.c_str())];
   if(!shared.empty())[roots addObject:@(shared.c_str())];
   if(!gCacheRoot.empty())[roots addObject:@(gCacheRoot.c_str())];
   if(NSString *caches=NSSearchPathForDirectoriesInDomains(NSCachesDirectory,NSUserDomainMask,YES).firstObject)[roots addObject:caches];
   for(NSString *root in roots) {
    NSString *path=[root stringByAppendingPathComponent:@"native-metal-shaders"];
    if([[NSFileManager defaultManager] createDirectoryAtPath:path withIntermediateDirectories:YES attributes:nil error:nil] &&
       access(path.fileSystemRepresentation,W_OK)==0){directory=path;break;}
   }
  }
  dir=directory;
 }
 if(!dir)return nil;
 return [dir stringByAppendingPathComponent:name];
}
static bool shaderCacheDecode(NSData *file,NSData **metallib,NSString **warnings) {
 NBShaderCacheHeader header;
 if(file.length<sizeof header)return false;
 memcpy(&header,file.bytes,sizeof header);
 if(header.magic!=kNBShaderCacheMagic || !header.metallibBytes || sizeof header+header.warningBytes+header.metallibBytes!=file.length)return false;
 const uint8_t *payload=(const uint8_t *)file.bytes+sizeof header;
 unsigned char digest[CC_SHA256_DIGEST_LENGTH];
 CC_SHA256(payload,(CC_LONG)(header.warningBytes+header.metallibBytes),digest);
 if(memcmp(digest,header.digest,sizeof digest))return false;
 *warnings=header.warningBytes?[[NSString alloc] initWithBytes:payload length:header.warningBytes encoding:NSUTF8StringEncoding]:nil;
 *metallib=[NSData dataWithBytes:payload+header.warningBytes length:(NSUInteger)header.metallibBytes];
 return true;
}
// The reply at `path` in this process's directory, else the one of that name the system layer holds (the render server's, read by
// the layer's owner and mode rules), checked the same way: a reply the layer holds is one this process does not compile.
static bool shaderCacheRead(NSString *path,NSString *name,NSData **metallib,NSString **warnings) {
 NSData *file=path?[NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil]:nil;
 if(shaderCacheDecode(file,metallib,warnings))return true;
 if(gSystemCacheState!=1 || getenv("NATIVE_METAL_NO_SHADER_CACHE"))return false;
 size_t length=0;
 uint8_t *bytes=nmb_system_cache_read([@"native-metal-shaders/" stringByAppendingString:name].UTF8String,256u<<20,&length);
 if(!bytes)return false;
 const bool good=shaderCacheDecode([NSData dataWithBytesNoCopy:bytes length:length freeWhenDone:YES],metallib,warnings);
 nmb_system_cache_verdict(good,length);
 if(good)gCompileSystem++;
 return good;
}
static void shaderCacheWrite(NSString *path,NSData *metallib,NSString *warnings) {
 if(!path || !metallib.length)return;
 NSData *warned=[warnings dataUsingEncoding:NSUTF8StringEncoding];
 NBShaderCacheHeader header={kNBShaderCacheMagic,(uint32_t)warned.length,metallib.length,{}};
 NSMutableData *file=[NSMutableData dataWithCapacity:sizeof header+warned.length+metallib.length];
 [file appendBytes:&header length:sizeof header];
 if(warned.length)[file appendData:warned];
 [file appendData:metallib];
 uint8_t *bytes=(uint8_t *)file.mutableBytes;
 CC_SHA256(bytes+sizeof header,(CC_LONG)(warned.length+metallib.length),((NBShaderCacheHeader *)bytes)->digest);
 NSString *temporary=[path stringByAppendingFormat:@".%d.%u.tmp",getpid(),pthread_mach_thread_np(pthread_self())];
 if(![file writeToFile:temporary atomically:NO] || rename(temporary.fileSystemRepresentation,path.fileSystemRepresentation))
  unlink(temporary.fileSystemRepresentation);
}
// For refusal texts: the compiler version loaded ("top", "Current", the version directory's number, "none") and stitched libraries made
// and refused.
static char gCompilerLoaded[16]="untried";
static std::atomic<uint32_t> gStitchMade,gStitchFailed;
static NSData *codeGenRequest(uint32_t type,const std::vector<uint8_t> &request,NSString **warnings,NSString **failure) {
 static void *service;
 static void (*build)(void *,void *,uint32_t,const void *,size_t,NBCodeGenReply);
 static unsigned char cacheUuid[16];
 static dispatch_once_t uuidOnce,compilerOnce;
 static std::mutex lock;
 // Identify the OS/compiler build from already-loaded Metal.framework LC_UUID (zero dlopen on cache hits!).
 dispatch_once(&uuidOnce,^{
  for(uint32_t i=0,n=_dyld_image_count();i<n;i++) {
   const char *name=_dyld_get_image_name(i);
   if(!name || !strstr(name,"/Metal.framework/") || strcmp(strrchr(name,'/'),"/Metal"))continue;
   const mach_header_64 *header=(const mach_header_64 *)_dyld_get_image_header(i);
   const uint8_t *command=(const uint8_t *)(header+1);
   for(uint32_t c=0;c<header->ncmds;c++,command+=((const load_command *)command)->cmdsize)
    if(((const load_command *)command)->cmd==LC_UUID){memcpy(cacheUuid,((const uuid_command *)command)->uuid,16);break;}
   break;
  }
 });
 // For MSL source compiles (type 13), strip per-process -fmodules-cache-path=... from the cache key so processes share hits.
 std::vector<uint8_t> keyReq;
 const std::vector<uint8_t> *keySrc=&request;
 if(type==13 && request.size()>16) {
  uint64_t srcBytes=0,optBytes=0;
  memcpy(&srcBytes,request.data(),8);memcpy(&optBytes,request.data()+8,8);
  if(16+srcBytes+optBytes==request.size() && optBytes>0) {
   std::string opts((const char *)request.data()+16+srcBytes,(size_t)optBytes-1);
   const size_t pos=opts.find("-fmodules-cache-path=");
   if(pos!=std::string::npos) {
    size_t end=pos;
    if(pos>0 && opts[pos-1]=='"') {
     const size_t q=opts.find('"',pos);
     end=(q!=std::string::npos)?q+1:opts.size();
     opts.erase(pos-1,end-(pos-1));
    } else {
     const size_t sp=opts.find(' ',pos);
     end=(sp!=std::string::npos)?sp:opts.size();
     opts.erase(pos,end-pos);
    }
    const uint64_t newOptBytes=opts.size()+1;
    keyReq.resize(16+srcBytes+newOptBytes,0);
    memcpy(keyReq.data(),&srcBytes,8);memcpy(keyReq.data()+8,&newOptBytes,8);
    memcpy(keyReq.data()+16,request.data()+16,(size_t)srcBytes);
    memcpy(keyReq.data()+16+srcBytes,opts.data(),opts.size());
    keySrc=&keyReq;
   }
  }
 }
 NSString *cachedName=shaderCacheName(cacheUuid,type,*keySrc);
 NSString *cached=shaderCachePath(cachedName);
 NSData *kept=nil;NSString *keptWarnings=nil;
 if(shaderCacheRead(cached,cachedName,&kept,&keptWarnings)) {
  gCompileCached++;
  *warnings=keptWarnings;*failure=nil;
  return kept;
 }
 // Cache miss: lazily load MTLCompiler.framework only when compilation is actually needed.
 dispatch_once(&compilerOnce,^{
  static const char kFramework[]="/System/Library/PrivateFrameworks/MTLCompiler.framework";
  // The top-level path, then the version the framework's own Current link names (macOS), then the highest version directory: iOS 27
  // ships the framework with no top-level link and no Current (Versions/32023 and 32024 in the shared cache, each directory holding only
  // its Info.plist on disk), and every version's library exports the same codegen service. Without one, every stitched library (Core
  // Image's create_metal_dag, RenderBox's custom_blend) and every source compile was refused.
  std::string path=std::string(kFramework)+"/MTLCompiler";
  void *library=dlopen(path.c_str(),RTLD_NOW);
  // The version Apple's Metal.framework itself loads: the compiler path recorded among its C strings (24A446: Versions/32023). Read from
  // the loaded image, so a sandbox that refuses to list the framework's directory does not matter.
  if(!library) {
   static const char kPrefix[]="/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/";
   for(uint32_t i=0,n=_dyld_image_count();i<n && !library;i++) {
    const char *name=_dyld_get_image_name(i);
    if(!name || !strstr(name,"/Metal.framework/") || strcmp(strrchr(name,'/'),"/Metal"))continue;
    unsigned long size=0;
    const char *strings=(const char *)getsectiondata((const struct mach_header_64 *)_dyld_get_image_header(i),"__TEXT","__cstring",&size);
    for(unsigned long at=0;strings && at+sizeof kPrefix<size;) {
     const char *text=strings+at;const size_t length=strnlen(text,size-at);
     if(!strncmp(text,kPrefix,sizeof kPrefix-1) && length>sizeof kPrefix && !strcmp(text+length-12,"/MTLCompiler")) {
      path.assign(text,length);library=dlopen(path.c_str(),RTLD_NOW);break;
     }
     at+=length+1;
    }
   }
  }
  if(!library && !access((std::string(kFramework)+"/Versions/Current/MTLCompiler").c_str(),R_OK)) {
   path=std::string(kFramework)+"/Versions/Current/MTLCompiler";
   library=dlopen(path.c_str(),RTLD_NOW);
  }
  if(!library) {
   unsigned long highest=0;
   for(NSString *entry in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:[@(kFramework) stringByAppendingString:@"/Versions"] error:nil]) {
    const unsigned long version=strtoul(entry.UTF8String,nullptr,10);
    if(version>highest && [entry isEqualToString:[NSString stringWithFormat:@"%lu",version]])highest=version;
   }
   if(highest) {
    path=std::string(kFramework)+"/Versions/"+std::to_string(highest)+"/MTLCompiler";
    library=dlopen(path.c_str(),RTLD_NOW);
   }
  }
  if(library && path!=std::string(kFramework)+"/MTLCompiler")GLOG(@"native-metal: Metal compiler loaded from %s",path.c_str());
  const size_t versions=path.find("/Versions/");
  strlcpy(gCompilerLoaded,!library?"none":versions==std::string::npos?"top":path.substr(versions+10,path.rfind('/')-versions-10).c_str(),
          sizeof gCompilerLoaded);
  void *(*create)(const std::string *)=library?(void *(*)(const std::string *))dlsym(library,"MTLCodeGenServiceCreate"):nullptr;
  build=library?(void (*)(void *,void *,uint32_t,const void *,size_t,NBCodeGenReply))dlsym(library,"MTLCodeGenServiceBuildRequest"):nullptr;
  const std::string serviceName("native-metal");
  service=create && build?create(&serviceName):nullptr;
 });
 if(!service){*failure=@"the system's Metal compiler (MTLCompiler.framework) is not available";return nil;}
 __block NSData *metallib=nil;
 __block NSString *warned=nil,*message=nil;
 __block bool called=false,hitInsideLock=false;
 // Never hold `lock` across onLargeStack() (which waits on nb-msl-worker): async stitched compiles run
 // on nb-msl-worker and call codeGenRequest(), so locking outside onLargeStack() caused an AB-BA deadlock.
 // Re-checking shaderCacheRead() inside `lock` and writing before unlock also eliminates N-way duplicate
 // compiles when concurrent GCD workers (e.g. iconservicesagent) miss on the same CoreImage DAG.
 onLargeStack(^{
  std::lock_guard<std::mutex> guard(lock);
  NSData *rechecked=nil;NSString *recheckedWarnings=nil;
  if(shaderCacheRead(cached,cachedName,&rechecked,&recheckedWarnings)) {
   metallib=rechecked;warned=recheckedWarnings;called=true;hitInsideLock=true;
   return;
  }
  const uint64_t compileBegan=nowUs();
  build(service,nullptr,type,request.data(),request.size(),^(int32_t status,const void *reply,size_t length,const char *why) {
   called=true;
   uint32_t header=0,warning=0;
   if(reply && length>=16){memcpy(&header,(const uint8_t *)reply+8,4);memcpy(&warning,(const uint8_t *)reply+12,4);}
   if(status || !reply || length<16 || (uint64_t)header+warning>length) {
    message=why && *why?@(why):[NSString stringWithFormat:@"the Metal compiler failed (status %d)",status];
    return;
   }
   if(warning)warned=[[NSString alloc] initWithBytes:(const uint8_t *)reply+header length:warning encoding:NSUTF8StringEncoding];
   metallib=[NSData dataWithBytes:(const uint8_t *)reply+header+warning length:length-header-warning];
  });
  gTimeCompile.add(compileBegan);
  if(called && !message)shaderCacheWrite(cached,metallib,warned);
 });
 if(hitInsideLock) {
  gCompileCached++;
  *warnings=warned;*failure=nil;
  return metallib;
 }
 if(!called)message=@"the Metal compiler did not answer";
 *warnings=warned;*failure=message;
 return message?nil:metallib;
}
// Metal source, request 13: two little-endian u64 lengths, the source NUL-padded to a multiple of 4 bytes and the arguments
// NUL-terminated.
// DEBUG: NATIVE_METAL_DUMP_TESS=1 writes to standard error every Metal source with a patch function, and every tessellation
// pipeline's tessellation state and vertex inputs (what an app's tessellation asks of the bridge).
static const bool gDumpTessellation=getenv("NATIVE_METAL_DUMP_TESS")!=nullptr;
static void dumpText(NSString *text) {NSData *bytes=[text dataUsingEncoding:NSUTF8StringEncoding];(void)!write(2,bytes.bytes,bytes.length);}
static NSData *compileMetalSource(NSString *source,NSString *arguments,NSString **warnings,NSString **failure) {
 if(gDumpTessellation && [source containsString:@"[[patch"])
  dumpText([NSString stringWithFormat:@"\n=== native-metal tessellation source (options %@) ===\n%@\n=== end ===\n",arguments,source]);
 NSData *text=[source dataUsingEncoding:NSUTF8StringEncoding];
 const char *options=arguments.UTF8String;
 const uint64_t sourceBytes=(text.length+1+3)&~uint64_t(3),optionBytes=strlen(options)+1;
 std::vector<uint8_t> request(16+sourceBytes+optionBytes,0);
 memcpy(request.data(),&sourceBytes,8);memcpy(request.data()+8,&optionBytes,8);
 memcpy(request.data()+16,text.bytes,text.length);memcpy(request.data()+16+sourceBytes,options,optionBytes);
 return codeGenRequest(13,request,warnings,failure);
}
// The front end's arguments for a set of compile options, as Metal passes them: the language version, math mode and FP32 functions,
// invariance, size optimization and the preprocessor macros; module caches in this process's temporary directory, which a sandboxed
// client may write.
static NSString *compileArgument(NSString *text) {
 if([text rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@" \t\"\\'"]].location==NSNotFound)return text;
 NSString *escaped=[[text stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"] stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
 return [NSString stringWithFormat:@"\"%@\"",escaped];
}
static NSString *compileArguments(MTLCompileOptions *options) {
 NSMutableArray<NSString *> *arguments=[NSMutableArray arrayWithObjects:@"--driver-mode=metal",@"-x",@"metal",nil];
 const NSUInteger version=options && options.languageVersion?(NSUInteger)options.languageVersion:(NSUInteger)MTLLanguageVersion3_1;
 const unsigned major=(unsigned)(version>>16),minor=(unsigned)(version&0xffff);
 [arguments addObject:[NSString stringWithFormat:major>=3?@"-std=metal%u.%u":@"-std=ios-metal%u.%u",major,minor]];
 const SEL modeSelector=sel_registerName("mathMode"),functionsSelector=sel_registerName("mathFloatingPointFunctions");
 NSString *modeName=nil,*functionsName=nil;
 if([options respondsToSelector:modeSelector] && [options respondsToSelector:functionsSelector]) {
  switch(((NSInteger (*)(id,SEL))objc_msgSend)(options,modeSelector)) {
   case MTLMathModeSafe:modeName=@"safe";break;
   case MTLMathModeRelaxed:modeName=@"relaxed";break;
   case MTLMathModeFast:modeName=@"fast";break;
  }
  switch(((NSInteger (*)(id,SEL))objc_msgSend)(options,functionsSelector)) {
   case MTLMathFloatingPointFunctionsFast:functionsName=@"fast";break;
   case MTLMathFloatingPointFunctionsPrecise:functionsName=@"precise";break;
  }
 }
 if(modeName && functionsName) {
  [arguments addObject:[@"-fmetal-math-mode=" stringByAppendingString:modeName]];
  [arguments addObject:[@"-fmetal-math-fp32-functions=" stringByAppendingString:functionsName]];
 } else {
  const BOOL fast=options?((BOOL (*)(id,SEL))objc_msgSend)(options,sel_registerName("fastMathEnabled")):YES;
  [arguments addObject:fast?@"-ffast-math":@"-fno-fast-math"];
 }
 if(options.preserveInvariance)[arguments addObject:@"-fpreserve-invariance"];
 if(options.optimizationLevel==MTLLibraryOptimizationLevelSize)[arguments addObject:@"-Os"];
 if(options && options.libraryType==MTLLibraryTypeDynamic) {
  [arguments addObject:@"-dynamiclib"];
  if(options.installName.length) {
   [arguments addObject:@"-install_name"];
   [arguments addObject:compileArgument(options.installName)];
  }
 }
 if(options && [options respondsToSelector:@selector(compileSymbolVisibility)] &&
    options.compileSymbolVisibility==MTLCompileSymbolVisibilityHidden)
  [arguments addObject:@"-fvisibility=hidden"];
 [options.preprocessorMacros enumerateKeysAndObjectsUsingBlock:^(NSString *name,NSObject *value,BOOL *) {
  [arguments addObject:compileArgument([NSString stringWithFormat:@"-D%@=%@",name,value])];
 }];
 [arguments addObject:compileArgument([@"-fmodules-cache-path=" stringByAppendingString:[NSTemporaryDirectory() stringByAppendingPathComponent:@"m2v-msl"]])];
 return [arguments componentsJoinedByString:@" "];
}
static NSError *nbError(NSString *why) {
 return [NSError errorWithDomain:@"org.blu-sharky.native-metal" code:-1 userInfo:@{NSLocalizedDescriptionKey:why?:@"refused"}];
}
static NSString *lastError() {return [NSString stringWithUTF8String:nmb_last_error()];}
// The render pipeline journal: one line per render pipeline creation (when, on which thread, how long, the outcome, both functions with
// every constant value, the attachments, blending and vertex descriptor) appended to pipelines.log in the runtime's cache directory, which
// the board log exports with the caches (CacheExport.h): every pipeline a boot made, or was refused, can be made again on the host.
static std::mutex gJournalLock;
static std::string gJournalPath;
static uint64_t gJournalBegan;
static void journal(const std::string &line) {
 if(gJournalPath.empty())return;
 std::lock_guard<std::mutex> lock(gJournalLock);
 if(FILE *f=fopen(gJournalPath.c_str(),"a")){fwrite(line.data(),1,line.size(),f);fputc('\n',f);fclose(f);}
 // A test boot ends in a reset: every 32 lines the file is synced to disk.
 static uint32_t lines=0;
 if(++lines%32==0){const int fd=open(gJournalPath.c_str(),O_RDONLY);if(fd>=0){fsync(fd);close(fd);}}
}

// A selector this file lacks (iPadOS 27's QuartzCore sends setResponsibleTaskIDs:count: to every command buffer, which 17 never did): answered
// once as a no-op returning nil/0, and noted once, instead of the NSInvalidArgumentException that ended the render server. respondsToSelector:
// still answers NO, so a caller that asks first keeps its own fallback.
static NSMethodSignature *missingSignature(id self,SEL selector) {
 static std::mutex lock;static std::unordered_set<std::string> seen;
 std::string key=std::string(class_getName(object_getClass(self)))+" "+sel_getName(selector);
 {std::lock_guard<std::mutex> hold(lock);if(!seen.insert(key).second)return [NSMethodSignature signatureWithObjCTypes:"@@:"];}
 if(gMissing)gMissing(class_getName(object_getClass(self)),sel_getName(selector));
 noteProblem([NSString stringWithFormat:@"missing %s (answered nil)",key.c_str()]);
 return [NSMethodSignature signatureWithObjCTypes:"@@:"];
}
// The objects declare their Metal protocols, so a selector they lack can come with the protocol's own signature: a void method takes
// no return value (setting one traps in NSInvocation, SpringBoard crashed at launch) and a struct or double is answered with zeroes
// of its own size.
static void answerMissing(NSInvocation *invocation) {
 const NSUInteger length=invocation.methodSignature.methodReturnLength;
 if(!length)return;
 alignas(16) unsigned char zero[256]={};
 if(length<=sizeof zero)[invocation setReturnValue:zero];
}

@interface NBObject : NSObject
@property(atomic,copy) NSString *label;
// A command buffer names the object from now on (YES) until it completed or went (NO): a buffer or a texture is not discarded
// meanwhile (nmb_buffer_hold). YES where the object is discarded as the hold begins. Nothing for any other object.
- (BOOL)purgeHold:(BOOL)hold;
@end
// What the caller asked of setPurgeableState: (MTLResource, MTLHeap), for the telemetry's PG row: how much memory the process has declared
// discardable. [0..2] requests on buffers, textures, heaps; [3] bytes of the objects whose state is Volatile now, [4] of those whose
// state is Empty now; [5] bytes ever made volatile or empty, [6] bytes made non-volatile again, [7] the largest such object. An
// object carries which of [3] and [4] counts it (`counted`), so the two are exact for the states the caller was last told: one the
// bridge discarded since (NativeMetalPurge.rs) stays under Volatile until the caller asks again, and the bytes discarded now are the
// PGb row's.
static std::atomic<uint64_t> gPurgeable[8];
static void countPurgeable(uint8_t &counted,uint8_t slot,uint64_t bytes) {
 if(counted==slot)return;
 if(counted)gPurgeable[counted].fetch_sub(bytes,std::memory_order_relaxed);
 if(slot)gPurgeable[slot].fetch_add(bytes,std::memory_order_relaxed);
 if(slot && !counted) {
  gPurgeable[5].fetch_add(bytes,std::memory_order_relaxed);
  uint64_t big=gPurgeable[7].load(std::memory_order_relaxed);
  while(bytes>big && !gPurgeable[7].compare_exchange_weak(big,bytes,std::memory_order_relaxed)){}
 } else if(!slot && counted) gPurgeable[6].fetch_add(bytes,std::memory_order_relaxed);
 counted=slot;
}
static void armPurgeAge();
// A command names a buffer or texture that is discarded: its caller did not set it NonVolatile first, which Metal's contract asks
// for, and the command will find the resource placed again and emptied (what a purged resource shows on any GPU). Such a caller
// shows wrong pixels wherever the system purges, and here whenever a resource stays Volatile and idle for the purge age, so the
// first four distinct callers are kept with their call stacks, taken on the calling thread: for the telemetry's PU rows in the
// render server, and one line each in the system log of any process with diag=1 or log-gpu=1.
struct LateUse {uint64_t count;int depth;void *frames[10];};
static std::mutex gLateUseLock;
static LateUse gLateUses[4];
static unsigned gLateUseSites;
static std::atomic<uint64_t> gLateUseCount;
// A return address as its image and offset, for a line that names a caller without symbols.
static void lateUseFrame(const void *address,char *out,size_t size) {
 Dl_info info={};
 if(dladdr(address,&info) && info.dli_fbase) {
  const char *name=info.dli_fname?strrchr(info.dli_fname,'/'):nullptr;
  snprintf(out,size,"%.14s+%llx",name?name+1:"?",(unsigned long long)((uintptr_t)address-(uintptr_t)info.dli_fbase));
 } else snprintf(out,size,"%llx",(unsigned long long)(uintptr_t)address);
}
__attribute__((noinline)) static void noteLateUse() {
 gLateUseCount++;
 void *stack[12];
 const int depth=backtrace(stack,12);
 // Without this function and the command buffer's own: : the frontend method that named the resource, then its callers.
 const int skip=2,kept=std::max(0,std::min(depth-skip,10));
 std::lock_guard<std::mutex> lock(gLateUseLock);
 for(unsigned i=0;i<gLateUseSites;i++)
  if(gLateUses[i].depth==kept && !memcmp(gLateUses[i].frames,stack+skip,sizeof(void *)*(size_t)kept)){gLateUses[i].count++;return;}
 if(gLateUseSites==4)return;
 LateUse &site=gLateUses[gLateUseSites++];
 site.count=1;site.depth=kept;memcpy(site.frames,stack+skip,sizeof(void *)*(size_t)kept);
 if(!diagOn() && !logGpuOn())return;
 char text[10][32]={};
 for(int f=0;f<kept;f++)lateUseFrame(site.frames[f],text[f],sizeof text[f]);
 os_log(OS_LOG_DEFAULT,"NativeAdrenoMetal late use: a command names a discarded resource whose caller did not set it NonVolatile | "
  "%{public}s %{public}s %{public}s %{public}s %{public}s %{public}s %{public}s %{public}s",text[0],text[1],text[2],text[3],text[4],
  text[5],text[6],text[7]);
}
// The bridge's answer to setPurgeableState: (0: the call failed) as Metal's, counted. `before` is the state before the call (the
// state now for a query); the state after is the one asked, but Volatile asked of an Empty object leaves it Empty, as Metal does.
static MTLPurgeableState notePurgeable(unsigned kind,uint64_t answer,MTLPurgeableState asked,uint64_t bytes,uint8_t &counted,const char *what) {
 if(!answer){NBLOG(@"native-metal: %s setPurgeableState refused: %@",what,lastError());return (MTLPurgeableState)0;}
 // The contents were discarded and the object could not be placed again: it stays without memory, the answer is still Empty, and
 // its next use tries again and fails as an allocation fails.
 if(answer&NMB_PURGE_AGAIN_FAILED)NBLOG(@"native-metal: %s could not be placed again after its discard: %@",what,lastError());
 const MTLPurgeableState before=(MTLPurgeableState)(answer&0xff);
 gPurgeable[kind].fetch_add(1,std::memory_order_relaxed);
 const MTLPurgeableState after=asked==MTLPurgeableStateKeepCurrent || (answer&NMB_PURGE_AGAIN_FAILED) ||
                               (before==MTLPurgeableStateEmpty && asked==MTLPurgeableStateVolatile)?before:asked;
 countPurgeable(counted,after==MTLPurgeableStateVolatile?3:after==MTLPurgeableStateEmpty?4:0,bytes);
 // An object that may be discarded by age: the timer runs while there is one.
 if(after==MTLPurgeableStateVolatile || after==MTLPurgeableStateEmpty)armPurgeAge();
 return before;
}

@implementation NBObject
- (id<MTLDevice>)device {return gDeviceObject;}
- (BOOL)purgeHold:(BOOL)hold {(void)hold;return NO;}
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector {
 NSMethodSignature *signature=[super methodSignatureForSelector:selector];
 return signature?signature:missingSignature(self,selector);
}
- (void)forwardInvocation:(NSInvocation *)invocation {answerMissing(invocation);}
// SPI that attributes a resource's memory to another process (iPadOS 27 QuartzCore sends it for every buffer and texture). Nothing to attribute.
- (void)setResponsibleProcess:(int)pid {(void)pid;}
@end

// ---- resources ----
// The wait takes a strong snapshot of already-committed buffers; new commits require the
// caller's usual resource synchronization. Storage dependency checks are in the runtime.
static NSMutableSet *gInFlight;
static void waitForResource(id resource);
// Resource SPI the runtime has no state for: no protected content (Metal's default options), and no owner transfer
// (memory attribution is the kernel driver's, by the importing task), refused as not supported.
#define NB_RESOURCE_SPI \
- (uint64_t)protectionOptions {return 0;} \
- (id<MTLHeap>)heap {return _parentHeap;} \
- (int)setOwnerWithIdentity:(unsigned)identity {(void)identity;return 46; /* KERN_NOT_SUPPORTED */} \
- (void)waitUntilComplete {waitForResource(self);}
@interface NBBuffer : NBObject
@property(nonatomic) NmbBuffer *handle;
@property(nonatomic) MTLResourceOptions options;
@property(nonatomic) void *wrapped;
@property(nonatomic,strong) id<MTLHeap> parentHeap;   // the heap that made the buffer, nil otherwise
@property(nonatomic) NSUInteger heapOffset;
// A surface import's own surface object, which the runtime buffer retains until it is freed (surfaceBuffer); nullptr otherwise.
@property(nonatomic) IOSurfaceRef importedSurface;
@property(nonatomic) BOOL surfaceAssociated;   // verified via KMD BoAssociateSurface for SubmitSurface sync
@end
@interface NBTexture : NBObject
@property(nonatomic) NmbTexture *handle;
@property(nonatomic) uint32_t pvrtc;   // the PVRTC format the texture was asked for, decoded into its RGBA8 (0: none)
- (void)replacePvrtcRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes length:(size_t)length;
@property(nonatomic) NmbTextureDescriptor descriptor;
@property(nonatomic) BOOL msaaCapped;          // giant memoryless 4x MSAA created at largeMsaaCap() samples
@property(nonatomic) uint32_t requestedSamples; // caller-visible sampleCount when msaaCapped
@property(nonatomic) uint64_t requestedType;    // caller-visible textureType when msaaCapped
- (void)configureCappedMsaa:(const NmbTextureDescriptor &)requested;
- (NmbTexture *)fullSampleHandle;
- (NmbTexture *)privateSingleHandle;
- (NmbTexture *)tiledShadowHandle;
- (NmbTexture *)tiledShadowViewHandleForParentShadow:(NmbTexture *)parentShadow;
- (BOOL)isWholeUnswizzledView;
@property(nonatomic,strong) NBBuffer *buffer;
- (NBBuffer *)backingBuffer;
@property(nonatomic) IOSurfaceRef surface;
@property(nonatomic) NSUInteger surfacePlane;
@property(nonatomic) NSUInteger offset,rowBytes;
@property(nonatomic,strong) id<MTLTexture> parent;
@property(nonatomic,strong) id<MTLHeap> parentHeap;
@property(nonatomic) NSUInteger heapOffset;
@property(nonatomic) BOOL counted;   // legacy ivar (IOSurface use count is tracked per in-flight command buffer in NBCommandBuffer own:/disown)
- (void)countUse;
@end
// IOSurface use counts are held strictly while a command buffer references the texture (NBCommandBuffer own:/disown), matching Apple Metal
// semantics uniformly across all processes so pooled clients (e.g. WebKit.GPU) can recycle idle IOSurfaces without thrashing SMMU imports.
static const bool gCountsSurfaceUse=true;
// A no-copy import keeps its pages until the runtime frees it, which can be after the buffer object goes (a command buffer still using
// it). The owner's release (Metal's deallocator, an IOSurface's mapping) waits for that, as Metal's does: run earlier, the owner could
// unmap or reuse pages the GPU still reads or writes.
static std::atomic<uint64_t> gNoCopyAll,gNoCopyMade,gNoCopyReleased,gSurfaceImportsMade,gSurfaceImportsReleased;
static void releaseBlock(void *context,void *pointer,uint64_t length) {
 gNoCopyReleased++;
 DetailSpan timing(6,(uintptr_t)pointer,blockInvoke((__bridge id)context),true);
 void (^deallocator)(void *,NSUInteger)=(__bridge_transfer void (^)(void *,NSUInteger))context;deallocator(pointer,(NSUInteger)length);
}
static void releaseSurface(void *context,void *,uint64_t) {DetailSpan timing(7,(uintptr_t)context);gSurfaceImportsReleased++;CFRelease((IOSurfaceRef)context);}
extern "C" bool NBScanoutUsesHostImport(id<MTLBuffer> resource) {
 return [resource isKindOfClass:[NBBuffer class]] && nmb_buffer_imported_by_pointer(((NBBuffer *)resource).handle);
}
@implementation NBBuffer {
 uint8_t _purgeCounted;   // which of gPurgeable[3] and [4] counts its bytes (0: neither)
 std::atomic<uint32_t> _gpuHolds;   // command buffers that name the buffer and have not completed (purgeHold: pairs)
}
- (BOOL)isAliasable {return nmb_buffer_is_aliasable(_handle);}
- (void)makeAliasable {if(!nmb_buffer_make_aliasable(_handle))NBLOG(@"native-metal: buffer makeAliasable: %@",lastError());}
- (void)dealloc {
 DetailSpan timing(4,(uintptr_t)_handle);
 if(_purgeCounted)countPurgeable(_purgeCounted,0,nmb_buffer_length(_handle));
 nmb_buffer_release(_handle);
 // A heap whose last resource went may be discarded now: the age timer runs again if the heap waits for it.
 if(_parentHeap)armPurgeAge();
}
- (BOOL)purgeHold:(BOOL)hold {
 if(hold){_gpuHolds.fetch_add(1);return nmb_buffer_hold(_handle);}
 _gpuHolds.fetch_sub(1);nmb_buffer_unhold(_handle);return NO;
}
// As NBTexture's: GL's buffer resources ask it before a CPU write.
- (BOOL)isComplete {return _gpuHolds.load()==0;}
- (NSUInteger)length {return nmb_buffer_length(_handle);}
- (void *)contents {return nmb_buffer_contents(_handle);}
- (uint64_t)gpuAddress {return nmb_buffer_gpu_address(_handle);}
- (MTLResourceOptions)resourceOptions {return _options;}
- (MTLStorageMode)storageMode {return (MTLStorageMode)((_options&MTLResourceStorageModeMask)>>MTLResourceStorageModeShift);}
- (MTLCPUCacheMode)cpuCacheMode {return (MTLCPUCacheMode)((_options&MTLResourceCPUCacheModeMask)>>MTLResourceCPUCacheModeShift);}
- (MTLHazardTrackingMode)hazardTrackingMode {return (MTLHazardTrackingMode)((_options&MTLResourceHazardTrackingModeMask)>>MTLResourceHazardTrackingModeShift);}
- (void)didModifyRange:(NSRange)range {(void)range;}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
 return notePurgeable(0,nmb_buffer_set_purgeable_state(_handle,state),state,[self allocatedSize],_purgeCounted,"buffer");
}
- (NSUInteger)allocatedSize {return nmb_buffer_length(_handle);}
- (IOSurfaceRef)iosurface {return nullptr;}   // a buffer is never the backing of a surface here (surfaces back textures)
NB_RESOURCE_SPI
@end
// Reuse only an import still held by a texture/view or pending command. Weak
// values never extend a GPU allocation's lifetime. The strong buffer snapshot
// and its retained surface prevent object/address reuse during a hit. A new
// mapping, allocation identity or size needs a separate import; ordinary
// caller-owned no-copy buffers do not enter this cache.
static NSMapTable<NSValue *,NBBuffer *> *gSurfaceImports;
static std::mutex gSurfaceImportLock;
// Per-process IOSurface imported-backing O(1) LRU cache:
//  - Global IOSurfaces (IOSurfaceGetID != 0): keyed by (globalId, bytes) in O(1) with 0 syscalls.
//  - Non-global / Mach-port-backed IOSurfaces (IOSurfaceGetID == 0, e.g. WebKit.GPU <-> backboardd swapchains):
//      1) Fast O(1) hit on (baseVA, bytes) — safe because the cached entry retains entry.surface (preventing VA reuse).
//      2) Secondary hit on 64-bit XNU kernel VM object identity (VM_REGION_SUBMAP_INFO_V2_COUNT_64 object_id_full + offset),
//         deduplicating identical physical pages mapped at different VAs on every IOSurfaceLookupFromMachPort!
//  - Every hit and prune verifies kIOSurfacePurgeableNonVolatile + address/size stability (zero stale pixels).
//  - All eviction/cleanup releases NBBuffer outside gSurfaceImportLock (zero lock inversion, leak-proof).
struct NBSurfVaKey {
 uint64_t addr,bytes;
 bool operator==(const NBSurfVaKey &o) const {return addr==o.addr && bytes==o.bytes;}
};
struct NBSurfVaHash {
 size_t operator()(const NBSurfVaKey &k) const {return std::hash<uint64_t>{}(k.addr) ^ (std::hash<uint64_t>{}(k.bytes)*0x9e3779b97f4a7c15ull);}
};
struct NBSurfGlobalKey {
 uint32_t id;uint64_t bytes;
 bool operator==(const NBSurfGlobalKey &o) const {return id==o.id && bytes==o.bytes;}
};
struct NBSurfGlobalHash {
 size_t operator()(const NBSurfGlobalKey &k) const {return std::hash<uint64_t>{}(((uint64_t)k.id<<32) ^ k.bytes);}
};
struct NBSurfVmKey {
 uint64_t objectIdFull,offset,bytes,multiHash;
 bool operator==(const NBSurfVmKey &o) const {
  return objectIdFull==o.objectIdFull && offset==o.offset && bytes==o.bytes && multiHash==o.multiHash;
 }
};
struct NBSurfVmHash {
 size_t operator()(const NBSurfVmKey &k) const {
  uint64_t h=k.objectIdFull ^ (k.offset*0x9e3779b97f4a7c15ull) ^ (k.bytes*0xbf58476d1ce4e5b9ull) ^ (k.multiHash*0x94d049bb133111ebull);
  return (size_t)(h ^ (h>>32));
 }
};
struct HeldImport {
 NBBuffer *buffer;
 IOSurfaceRef surface; // unretained alias of buffer.importedSurface (guaranteed alive while buffer lives)
 uint64_t base;
 uint64_t bytes;
 uint32_t globalId;
 bool hasVmKey;
 NBSurfVmKey vmKey;
 uint64_t lastUsedUs;
 uint64_t idleSinceUs;
 uint64_t revision; // changes on every insertion/touch, even within one microsecond
};
struct NBSurfaceImportCache {
 std::list<HeldImport> lru;
 std::unordered_map<NBSurfVaKey,std::list<HeldImport>::iterator,NBSurfVaHash> byVa;
 std::unordered_map<NBSurfGlobalKey,std::list<HeldImport>::iterator,NBSurfGlobalHash> byGlobal;
 std::unordered_map<NBSurfVmKey,std::list<HeldImport>::iterator,NBSurfVmHash> byVm;
 uint64_t totalBytes=0,sequence=0;
 void eraseLocked(std::list<HeldImport>::iterator it,std::vector<NBBuffer *> &gone) {
  auto vaIt=byVa.find({it->base,it->bytes});
  if(vaIt!=byVa.end() && vaIt->second==it)byVa.erase(vaIt);
  if(it->globalId) {
   auto gIt=byGlobal.find({it->globalId,it->bytes});
   if(gIt!=byGlobal.end() && gIt->second==it)byGlobal.erase(gIt);
  }
  if(it->hasVmKey) {
   auto vmIt=byVm.find(it->vmKey);
   if(vmIt!=byVm.end() && vmIt->second==it)byVm.erase(vmIt);
  }
  totalBytes=totalBytes>=it->bytes?totalBytes-it->bytes:0;
  gone.push_back(it->buffer);
  lru.erase(it);
 }
};
// Under gSurfaceImportLock. Never destroyed: a completion thread may still trim it while the process exits.
static auto &gImportCache=*new NBSurfaceImportCache;
static std::atomic<uint64_t> gLastImportTrimUs{0};
static NSUInteger gSurfaceImportsPruned=64;     // weak-table size at which dead associations are next pruned
static std::atomic<uint64_t> gImportHits{0},gImportVmHits{0},gImportMisses{0},gImportEvictInvalid{0},gImportEvictTtl{0},gImportEvictCap{0},gImportEvictPressure{0};

// Only a purged (Empty) IOSurface is unusable: our kernel importBo wires pages via prepare() so Volatile surfaces remain intact.
static bool surfaceUsable(IOSurfaceRef s) {
 if(!s)return false;
 uint32_t st=kIOSurfacePurgeableNonVolatile;
 const kern_return_t kr=IOSurfaceSetPurgeable(s,kIOSurfacePurgeableKeepCurrent,&st);
 if(kr!=KERN_SUCCESS)return true;
 return st!=kIOSurfacePurgeableEmpty;
}
static bool surfaceBackingValid(IOSurfaceRef s,uint64_t expectBase,uint64_t expectBytes) {
 if(!surfaceUsable(s))return false;
 const size_t page=(size_t)getpagesize();
 const size_t alloc=IOSurfaceGetAllocSize(s);
 const size_t aligned=(alloc+page-1)&~(page-1);
 return (uint64_t)(uintptr_t)IOSurfaceGetBaseAddress(s)==expectBase && aligned==expectBytes;
}
static bool querySurfaceVmKey(void *base,size_t bytes,NBSurfVmKey &out) {
 if(!base || !bytes)return false;
 const uint64_t start=(uint64_t)(uintptr_t)base;
 const uint64_t end=start+bytes;
 if(end<start)return false;
 uint64_t cur=start;
 unsigned spans=0;
 uint64_t firstObj=0,firstOff=0;
 uint64_t multiHash=14695981039346656037ull;
 while(cur<end) {
  mach_vm_address_t addr=cur;
  mach_vm_size_t size=0;
  natural_t depth=0;
  vm_region_submap_info_data_64_t info{};
  mach_msg_type_number_t count=VM_REGION_SUBMAP_INFO_V2_COUNT_64;
  bool found=false;
  for(unsigned tries=0;tries<16;++tries) {
   count=VM_REGION_SUBMAP_INFO_V2_COUNT_64;
   addr=cur;
   size=0;
   if(mach_vm_region_recurse(mach_task_self(),&addr,&size,&depth,(vm_region_recurse_info_t)&info,&count)!=KERN_SUCCESS)return false;
   if(addr>cur || cur>=addr+size)return false;
   if(info.is_submap){++depth;continue;}
   found=true;break;
  }
  if(!found || !(info.protection & VM_PROT_READ) || !info.object_id_full)return false;
  const uint64_t regionEnd=addr+size;
  const uint64_t take=(regionEnd<end?regionEnd:end)-cur;
  const uint64_t off=info.offset+(cur-addr);
  if(spans==0){firstObj=info.object_id_full;firstOff=off;}
  multiHash^=info.object_id_full;multiHash*=1099511628211ull;
  multiHash^=off;multiHash*=1099511628211ull;
  multiHash^=take;multiHash*=1099511628211ull;
  ++spans;
  if(spans>32)return false;
  cur+=take;
 }
 out={firstObj,firstOff,(uint64_t)bytes,spans>1?(multiHash|1ull):0ull};
 return true;
}
// Full-cache validation is maintenance work, not render/submit work.  The
// old sweep held gSurfaceImportLock across an IOSurface purge query, mapping
// and use-count query for every cached entry. One miss could thus serialize
// all rendering threads behind hundreds of kernel calls. Snapshot strong
// buffers and revisions under the lock; examine backing outside it, and
// apply only if the entry has not been touched/replaced in the meantime.
struct ImportSweepItem {
 NBBuffer *buffer;
 uint64_t base,bytes,revision;
 bool valid=false,idle=false;
};
static Timed gTimeImportSweep;
static std::atomic<uint64_t> gImportSweepVisits{0},gImportSweepStale{0};
static bool sweepHeldImports(bool all) {
 std::vector<NBBuffer *> gone;
 if(all) {
  std::lock_guard<std::mutex> lock(gSurfaceImportLock);
  while(!gImportCache.lru.empty()) {
   gImportCache.eraseLocked(std::prev(gImportCache.lru.end()),gone);
   gImportEvictPressure.fetch_add(1,std::memory_order_relaxed);
  }
  return false;
 }
 const uint64_t began=nowUs();
 const auto limits=ImportSweepPolicy::limits(isRenderServer());
 std::vector<ImportSweepItem> items;
 {
  std::lock_guard<std::mutex> lock(gSurfaceImportLock);
  items.reserve(gImportCache.lru.size());
  for(auto it=gImportCache.lru.rbegin();it!=gImportCache.lru.rend();++it)
   items.push_back({it->buffer,it->base,it->bytes,it->revision});
 }
 gImportSweepVisits.fetch_add(items.size(),std::memory_order_relaxed);
 for(auto &item:items) {
  IOSurfaceRef surface=item.buffer.importedSurface;
  item.valid=surfaceBackingValid(surface,item.base,item.bytes);
  item.idle=item.valid && !IOSurfaceIsInUse(surface) && CFGetRetainCount(surface)<=1;
 }
 const uint64_t now=nowUs();
 size_t idleCount=0;uint64_t idleBytes=0;
 {
  std::lock_guard<std::mutex> lock(gSurfaceImportLock);
  auto current=[&](const ImportSweepItem &item) {
   auto found=gImportCache.byVa.find({item.base,item.bytes});
   if(found==gImportCache.byVa.end())return gImportCache.lru.end();
   auto it=found->second;
   if(it->buffer!=item.buffer || !ImportSweepPolicy::sameRevision(item.revision,it->revision))return gImportCache.lru.end();
   return it;
  };
  for(const auto &item:items) {
   auto it=current(item);
   if(it==gImportCache.lru.end()){gImportSweepStale++;continue;}
   if(!item.valid) {
    gImportCache.eraseLocked(it,gone);gImportEvictInvalid++;continue;
   }
   if(!item.idle){it->idleSinceUs=0;continue;}
   if(!it->idleSinceUs)it->idleSinceUs=now;
   if(ImportSweepPolicy::expired(now,it->idleSinceUs,limits.ttlUs)) {
    gImportCache.eraseLocked(it,gone);gImportEvictTtl++;continue;
   }
   ++idleCount;idleBytes+=it->bytes;
  }
  // Snapshot order is oldest first; recently used/replaced entries are not
  // eligible. Dropping a cache reference never drops a live command's owner.
  for(const auto &item:items) {
   if(!ImportSweepPolicy::overLimit(limits,idleCount,idleBytes))break;
   if(!item.idle)continue;
   auto it=current(item);
   if(it==gImportCache.lru.end())continue;
   const uint64_t bytes=it->bytes;
   gImportCache.eraseLocked(it,gone);gImportEvictCap++;
   --idleCount;idleBytes=idleBytes>=bytes?idleBytes-bytes:0;
  }
 }
 gone.clear();items.clear(); // all potentially slow release work outside lock
 gTimeImportSweep.add(began);
 return idleCount>0;
}
static std::atomic<bool> gImportIdleTrimArmed{false},gImportSweepQueued{false};
static void trimHeldImports(bool all);
static void armImportIdleTrim() {
 if(gImportIdleTrimArmed.exchange(true,std::memory_order_acq_rel))return;
 const int64_t trimMs=isRenderServer()?15050:5050;
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,trimMs*NSEC_PER_MSEC),
                dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
  gImportIdleTrimArmed.store(false,std::memory_order_release);
  trimHeldImports(false);
 });
}
static void trimHeldImports(bool all) {
 if(all){sweepHeldImports(true);return;}
 const uint64_t now=nowUs();
 const uint64_t last=gLastImportTrimUs.load(std::memory_order_relaxed);
 if(now>=last && now-last<250000u)return;
 if(gImportSweepQueued.exchange(true,std::memory_order_acq_rel))return;
 gLastImportTrimUs.store(now,std::memory_order_relaxed);
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
  @autoreleasepool {
   const bool hasIdle=sweepHeldImports(false);
   gImportSweepQueued.store(false,std::memory_order_release);
   if(hasIdle)armImportIdleTrim();
  }
 });
}
extern "C" void native_bridge_metal_trim_surface_imports(void) {trimHeldImports(false);}
// The system's memory pressure events this process got, for the telemetry's PE row: [0] warnings, [1] critical ones, [2] the blocks
// the runtime gave back at them.
static std::atomic<uint64_t> gPressureEvents[3];
// Discards the buffers, textures and heaps the caller declared Volatile or Empty that nothing uses (NativeMetalPurge.rs): all of
// them for cause 0, the system's memory pressure signal, as the kernel purges volatile memory when it needs pages; for cause 1 those
// idle for idleMs. The bytes discarded. Nothing with the boot argument gpu-purge=0.
// With diag=1, a process other than the render server (whose table has the PGb and PGc rows) writes a line for each pass that
// discarded something: the pass's MiB and cause, then the process's totals (nmb_device_purge_counts): MiB discarded now, at
// pressure and by age, placed again by a NonVolatile request and by another use (a caller that used a discarded resource without
// setting it NonVolatile first), Empty answers, MiB never discardable because a pointer or address was handed out, placements again
// that failed. At most one line a pass, and the age timer passes twice an age.
extern "C" uint64_t native_bridge_metal_purge(uint32_t cause,uint64_t idleMs) {
 if(!gDevice)return 0;
 const uint64_t discarded=nmb_device_purge(gDevice,cause,idleMs);
 if(discarded && diagOn() && !isRenderServer()) {
  uint64_t pg[16]={};
  (void)nmb_device_purge_counts(gDevice,pg);
  os_log(OS_LOG_DEFAULT,"NativeAdrenoMetal purge: %lluK by %{public}s | out %lluM pressure %lluM age %lluM | again %lluM use %lluM empty %llu | "
   "pinned %lluM fail %llu",(unsigned long long)(discarded>>10),cause?"age":"pressure",(unsigned long long)(pg[9]>>20),
   (unsigned long long)(pg[1]>>20),(unsigned long long)(pg[3]>>20),(unsigned long long)(pg[5]>>20),(unsigned long long)(pg[7]>>20),
   (unsigned long long)pg[8],(unsigned long long)(pg[11]>>20),(unsigned long long)pg[15]);
 }
 return discarded;
}
extern "C" bool native_bridge_metal_purge_counts(uint64_t out[16]) {return gDevice && nmb_device_purge_counts(gDevice,out);}
// What a memory pressure event gives back: the surface imports held between frames, what the caller declared discardable (first,
// so the blocks it empties go with the rest), then the runtime's parked objects and its spare and kept empty blocks (bridge patches
// 0021 and 0034), as Metal's resource cache gives memory back. The bytes discarded.
static uint64_t reclaimIdleTiledShadows(uint64_t nowNsVal,uint64_t maxIdleNs,uint64_t *pendingIdleOut=nullptr);
extern "C" uint64_t native_bridge_metal_relieve_memory(void) {
 trimHeldImports(true);
 const uint64_t reclaimedShadows=reclaimIdleTiledShadows(nowNs(),0);
 const uint64_t discarded=native_bridge_metal_purge(0,0);
 if(gDevice)gPressureEvents[2]+=nmb_device_release_kept_memory(gDevice);
 if(reclaimedShadows && rotDiagOn())
  kernelLine("tsh-reclaim pressure n=%llu",(unsigned long long)reclaimedShadows);
 return discarded;
}
// A wallpaper/gallery extension can keep its device alive long after the
// view disappears; pressure events are rare while the backing pages are
// wired. After a quiet period, drop cached imports, idle tiled shadows,
// parked objects and empty/spare blocks (3s quiet / 5s shadow idle for
// non-compositor clients; gentle 20s quiet / 15s shadow idle with 0 in-flight
// CBs for the render server). Never discard a nonvolatile texture owned by
// the caller, or force a GPU completion.
static std::atomic<uint64_t> gIdleCacheActivity{0},gIdleCacheTrims{0},gIdleCacheBlocks{0},gTiledShadowReclaims{0};
static std::atomic<bool> gIdleCacheArmed{false};
static void noteIdleCacheActivity() {
 const uint64_t now=nowUs();uint64_t old=gIdleCacheActivity.load(std::memory_order_relaxed);
 while(now>old && !gIdleCacheActivity.compare_exchange_weak(old,now,std::memory_order_release,std::memory_order_relaxed)){}
}
static void armIdleCacheTrim() {
 if(!gDevice || gIdleCacheArmed.exchange(true,std::memory_order_acq_rel))return;
 const bool rs=isRenderServer();
 const uint64_t quietUs=rs?20000000ull:3000000ull;
 const uint64_t shadowIdleNs=rs?15000000000ull:5000000000ull;
 const int64_t delayMs=rs?20000:3000;
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,delayMs*NSEC_PER_MSEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
  @autoreleasepool {
   gIdleCacheArmed.store(false,std::memory_order_release);
   const uint64_t now=nowUs(),last=gIdleCacheActivity.load(std::memory_order_acquire);
   bool commandsPending;
   @synchronized(gInFlight){commandsPending=gInFlight.count>0;}
   if(commandsPending || now<last || now-last<quietUs){armIdleCacheTrim();return;}
   if(rs) {
    (void)sweepHeldImports(false);
    uint64_t pendingIdle=0;
    const uint64_t reclaimed=reclaimIdleTiledShadows(nowNs(),shadowIdleNs,&pendingIdle);
    bool stillIdle=false;
    @synchronized(gInFlight){stillIdle=gInFlight.count==0;}
    stillIdle=stillIdle && gIdleCacheActivity.load(std::memory_order_acquire)==last;
    uint64_t blocks=0;
    if(stillIdle)blocks=nmb_device_release_kept_memory(gDevice);
    if(blocks || reclaimed) {
     gIdleCacheTrims++;gIdleCacheBlocks+=blocks;
     if(rotDiagOn())
      kernelLine("idle-cache-trim blocks=%llu tsh=%llu",(unsigned long long)blocks,(unsigned long long)reclaimed);
    }
    if(pendingIdle)armIdleCacheTrim();
    return;
   }
   uint64_t pendingIdle=0;
   const uint64_t reclaimed=reclaimIdleTiledShadows(nowNs(),shadowIdleNs,&pendingIdle);
   uint64_t imports=0,mc[10]={};
   {std::lock_guard<std::mutex> guard(gSurfaceImportLock);imports=gImportCache.totalBytes;}
   const bool haveCounts=nmb_device_memory_counts(gDevice,mc);
   const bool large=imports>=(32ull<<20) || (haveCounts && (mc[2]>=(16ull<<20) || mc[0]+mc[3]+mc[4]>=(128ull<<20)));
   if(large || reclaimed) {
    if(large)trimHeldImports(true);
    const uint64_t blocks=nmb_device_release_kept_memory(gDevice);
    gIdleCacheTrims++;gIdleCacheBlocks+=blocks;
    kernelLine("idle-cache-trim blocks=%llu imports=%lluM tsh=%llu",(unsigned long long)blocks,(unsigned long long)(imports>>20),(unsigned long long)reclaimed);
   }
   if(pendingIdle)armIdleCacheTrim();
  }
 });
}
// Pressure events are rare on a system whose GPU memory is wired (one warning in the five boots of run61's log archive, with 3.1 of
// 4.72 GiB wired), so what stays Volatile or Empty and idle for the runtime's spare block age goes by age too. The timer runs only
// while something may still go: armed by a setPurgeableState: that leaves an object Volatile or Empty, and again by a pass that
// left some. Two passes an age, so an object goes at most half an age late.
static void armPurgeAge() {
 static std::atomic<bool> armed;
 if(!gDevice || !nmb_device_purge_pending(gDevice) || armed.exchange(true))return;
 const uint64_t age=nmb_purge_age_ms();
 dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(age/2)*(int64_t)NSEC_PER_MSEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
  armed.store(false);
  native_bridge_metal_purge(1,age);
  armPurgeAge();
 });
}
static void watchImportPressure() {
 static dispatch_once_t once;
 // The source lives as long as the process: a source whose last reference goes is taken off its event queue, and this file's
 // objects are reference counted by the compiler, so one held only by a local of the block below never delivered an event.
 static dispatch_source_t source;
 dispatch_once(&once,^{
  source=dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE,0,
   DISPATCH_MEMORYPRESSURE_WARN|DISPATCH_MEMORYPRESSURE_CRITICAL,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
  if(!source)return;
  dispatch_source_set_event_handler(source,^{
   gPressureEvents[dispatch_source_get_data(source)&DISPATCH_MEMORYPRESSURE_CRITICAL?1:0]++;
   native_bridge_metal_relieve_memory();
  });
  dispatch_activate(source);
 });
}
static void cacheTouchLocked(std::list<HeldImport>::iterator it,uint64_t now) {
 it->lastUsedUs=now;
 it->revision=++gImportCache.sequence;
 it->idleSinceUs=0;
 if(it!=gImportCache.lru.begin())gImportCache.lru.splice(gImportCache.lru.begin(),gImportCache.lru,it);
}
static void cacheInsertLocked(NBBuffer *buffer,uint32_t globalId,uint64_t base,uint64_t bytes,bool hasVmKey,
                              const NBSurfVmKey &vmKey,uint64_t now,std::vector<NBBuffer *> &gone) {
 auto vaIt=gImportCache.byVa.find({base,bytes});
 if(vaIt!=gImportCache.byVa.end())gImportCache.eraseLocked(vaIt->second,gone);
 if(globalId) {
  auto gIt=gImportCache.byGlobal.find({globalId,bytes});
  if(gIt!=gImportCache.byGlobal.end())gImportCache.eraseLocked(gIt->second,gone);
 }
 if(hasVmKey) {
  auto vmIt=gImportCache.byVm.find(vmKey);
  if(vmIt!=gImportCache.byVm.end())gImportCache.eraseLocked(vmIt->second,gone);
 }
 gImportCache.lru.push_front({buffer,buffer.importedSurface,base,bytes,globalId,hasVmKey,vmKey,now,0,++gImportCache.sequence});
 auto it=gImportCache.lru.begin();
 gImportCache.byVa[{base,bytes}]=it;
 if(globalId)gImportCache.byGlobal[{globalId,bytes}]=it;
 if(hasVmKey)gImportCache.byVm[vmKey]=it;
 gImportCache.totalBytes+=bytes;
}
using NativeSurfaceAssociate = bool (*)(uint64_t memory,uint64_t bytes,uint32_t surfaceId);
using NativePushImportSurfaceHint = void (*)(const void *,uint64_t,uint32_t,void *);
using NativePopImportSurfaceHint = void (*)(const void *);
using NativeSurfacePending = bool (*)(uint64_t device,uint64_t semaphore,uint64_t value);
using NativeSurfaceSyncEnabledFn = bool (*)();
using NativeLastAssocDiagFn = void (*)(uint32_t *);
using NativeS4DiagCopyFn = uint32_t (*)(uint32_t,char *,size_t);
struct NativeTurnipSymbols {
 std::atomic<bool> resolved{false};
 NativeSurfaceSyncEnabledFn surfaceSyncEnabled=nullptr;
 NativeSurfaceAssociate surfaceAssociate=nullptr;
 NativeLastAssocDiagFn lastAssocDiag=nullptr;
 NativeS4DiagCopyFn s4DiagCopy=nullptr;
 NativeSurfacePending surfacePending=nullptr;
 NativePushImportSurfaceHint pushImportHint=nullptr;
 NativePopImportSurfaceHint popImportHint=nullptr;
};
static std::atomic<void *> gTurnipHandle{nullptr};
static std::mutex gTurnipSymLock;
static NativeTurnipSymbols gTurnipSyms;
static void *nativeTurnipHandle() {
 void *h=gTurnipHandle.load(std::memory_order_acquire);
 if(h)return h;
 std::lock_guard<std::mutex> lock(gTurnipSymLock);
 h=gTurnipHandle.load(std::memory_order_relaxed);
 if(h || gLoaderPath.empty())return h;
 h=dlopen(gLoaderPath.c_str(),RTLD_NOW|RTLD_NOLOAD);
 if(h)gTurnipHandle.store(h,std::memory_order_release);
 return h;
}
static const NativeTurnipSymbols *nativeTurnipSymbols() {
 if(gTurnipSyms.resolved.load(std::memory_order_acquire))return &gTurnipSyms;
 void *turnip=nativeTurnipHandle();
 if(!turnip)return nullptr;   // library not yet loaded: do NOT permanently cache null
 std::lock_guard<std::mutex> lock(gTurnipSymLock);
 if(!gTurnipSyms.resolved.load(std::memory_order_relaxed)) {
  gTurnipSyms.surfaceSyncEnabled=reinterpret_cast<NativeSurfaceSyncEnabledFn>(dlsym(turnip,"tu_darwin_surface_sync_enabled"));
  gTurnipSyms.surfaceAssociate=reinterpret_cast<NativeSurfaceAssociate>(dlsym(turnip,"tu_darwin_bo_associate_surface"));
  gTurnipSyms.lastAssocDiag=reinterpret_cast<NativeLastAssocDiagFn>(dlsym(turnip,"tu_darwin_last_assoc_diag"));
  gTurnipSyms.s4DiagCopy=reinterpret_cast<NativeS4DiagCopyFn>(dlsym(turnip,"tu_s4_diag_copy"));
  gTurnipSyms.surfacePending=reinterpret_cast<NativeSurfacePending>(dlsym(turnip,"tu_darwin_surface_submission_pending"));
  gTurnipSyms.pushImportHint=reinterpret_cast<NativePushImportSurfaceHint>(dlsym(turnip,"tu_darwin_push_import_surface_hint"));
  gTurnipSyms.popImportHint=reinterpret_cast<NativePopImportSurfaceHint>(dlsym(turnip,"tu_darwin_pop_import_surface_hint"));
  gTurnipSyms.resolved.store(true,std::memory_order_release);
 }
 return &gTurnipSyms;
}
static bool nativeSurfaceSyncEnabled() {
 const auto *s=nativeTurnipSymbols();
 return s && s->surfaceSyncEnabled && s->surfaceSyncEnabled();
}
static NativeSurfaceAssociate nativeSurfaceAssociate() {
 const auto *s=nativeTurnipSymbols();
 return (s && s->surfaceSyncEnabled && s->surfaceSyncEnabled()) ? s->surfaceAssociate : nullptr;
}
static void nativeLastAssocDiag(uint32_t out[6]) {
 memset(out,0,6*sizeof(uint32_t));
 const auto *s=nativeTurnipSymbols();
 if(s && s->lastAssocDiag)s->lastAssocDiag(out);
}
static uint32_t nativeS4DiagCopy(uint32_t idx,char *dst,size_t cap) {
 const auto *s=nativeTurnipSymbols();
 return (s && s->s4DiagCopy) ? s->s4DiagCopy(idx,dst,cap) : 0u;
}
static NativeSurfacePending nativeSurfaceSubmissionPending() {
 const auto *s=nativeTurnipSymbols();
 return s ? s->surfacePending : nullptr;
}
struct ScopedImportSurfaceHint {
 NativePopImportSurfaceHint popFn=nullptr;
 alignas(8) uint8_t saved[24]={};
 static_assert(sizeof(saved)==24,"opaque hint save slot size");
 ScopedImportSurfaceHint(const void *pointer,uint64_t size,uint32_t surfaceId) {
  const auto *s=nativeTurnipSymbols();
  if(s && s->pushImportHint && s->popImportHint) {
   s->pushImportHint(pointer,size,surfaceId,saved);
   popFn=s->popImportHint;
  }
 }
 ~ScopedImportSurfaceHint() {
  if(popFn)popFn(saved);
 }
 ScopedImportSurfaceHint(const ScopedImportSurfaceHint &)=delete;
 ScopedImportSurfaceHint &operator=(const ScopedImportSurfaceHint &)=delete;
};
static NBBuffer *surfaceBuffer(IOSurfaceRef surface,void *base,size_t bytes) {
 struct Key {uint64_t identity,address,bytes;};
 const uint32_t globalId=IOSurfaceGetID(surface);
 const uint64_t baseAddr=(uint64_t)(uintptr_t)base;
 const bool cacheable=(base && bytes && surfaceUsable(surface));
 watchImportPressure();
 std::vector<NBBuffer *> gone;   // declared before any lock: released after lock scope exits
 const uint64_t now=nowUs();
 NSValue *key=nil;
 // Step 1: O(1) fast path by global IOSurfaceID or retained VA; validate surfaceBackingValid()
 // OUTSIDE gSurfaceImportLock using revision-checked snapshot so concurrent lookups never serialize on kernel traps.
 // On revision/entry mismatch after relocking, NEVER return stale cand or bypass VM-identity checks for globalId==0.
 if(cacheable) {
  bool skipWeak=false;
  for(int attempt=0;attempt<2;++attempt) {
   NBBuffer *cand=nil;
   IOSurfaceRef candSurf=nullptr;
   uint64_t candBase=0,candBytes=0,candRev=0;
   {
    std::lock_guard<std::mutex> lock(gSurfaceImportLock);
    if(globalId) {
     auto gIt=gImportCache.byGlobal.find({globalId,bytes});
     if(gIt!=gImportCache.byGlobal.end()) {
      cand=gIt->second->buffer;candSurf=gIt->second->surface;
      candBase=gIt->second->base;candBytes=gIt->second->bytes;candRev=gIt->second->revision;
     }
    } else {
     auto vaIt=gImportCache.byVa.find({baseAddr,bytes});
     if(vaIt!=gImportCache.byVa.end() && vaIt->second->surface==surface) {
      cand=vaIt->second->buffer;candSurf=vaIt->second->surface;
      candBase=vaIt->second->base;candBytes=vaIt->second->bytes;candRev=vaIt->second->revision;
     }
    }
   }
   if(!cand)break;
   const bool valid=surfaceBackingValid(candSurf,candBase,candBytes);
   std::lock_guard<std::mutex> lock(gSurfaceImportLock);
   bool matched=false,retryable=false;
   if(globalId) {
    auto gIt=gImportCache.byGlobal.find({globalId,bytes});
    if(gIt!=gImportCache.byGlobal.end()) {
     if(gIt->second->buffer==cand && ImportSweepPolicy::sameRevision(candRev,gIt->second->revision)) {
      matched=true;
      if(valid) {
       cacheTouchLocked(gIt->second,now);
       gImportHits.fetch_add(1,std::memory_order_relaxed);
       return cand;
      }
      gImportCache.eraseLocked(gIt->second,gone);
      gImportEvictInvalid.fetch_add(1,std::memory_order_relaxed);
     } else {
      retryable=true;
     }
    }
   } else {
    auto vaIt=gImportCache.byVa.find({baseAddr,bytes});
    if(vaIt!=gImportCache.byVa.end() && vaIt->second->buffer==cand &&
       vaIt->second->surface==surface && ImportSweepPolicy::sameRevision(candRev,vaIt->second->revision)) {
     matched=true;
     if(valid) {
      cacheTouchLocked(vaIt->second,now);
      gImportHits.fetch_add(1,std::memory_order_relaxed);
      return cand;
     }
     gImportCache.eraseLocked(vaIt->second,gone);
     gImportEvictInvalid.fetch_add(1,std::memory_order_relaxed);
     skipWeak=true;
    } else {
     skipWeak=true;   // globalId==0 mismatch/replacement: bypass weak map straight to Step 2 VM identity check
    }
   }
   if(matched || !retryable)break;
  }
  // Weak-map fallback (only allocate NSValue on cache miss of gImportCache).
  const Key value={(uint64_t)globalId,baseAddr,bytes};
  key=[NSValue valueWithBytes:&value objCType:@encode(Key)];
  if(!skipWeak) {
   NBBuffer *weakHit=nil;
   {
    std::lock_guard<std::mutex> lock(gSurfaceImportLock);
    if(!gSurfaceImports)gSurfaceImports=[NSMapTable strongToWeakObjectsMapTable];
    weakHit=[gSurfaceImports objectForKey:key];
   }
   const bool weakIdentityOk=weakHit && (globalId!=0u || weakHit.importedSurface==surface);
   if(weakIdentityOk) {
    std::lock_guard<std::mutex> lock(gSurfaceImportLock);
    // Revalidate any concurrently published winner INSIDE gSurfaceImportLock, never overwrite strong-index
    // conflicts, and validate weakHit itself ONLY inside the lock after verifying it was not just evicted invalid.
    bool weakInvalidated=false;
    if(globalId) {
     auto gIt=gImportCache.byGlobal.find({globalId,bytes});
     if(gIt!=gImportCache.byGlobal.end()) {
      if(surfaceBackingValid(gIt->second->surface,gIt->second->base,gIt->second->bytes)) {
       cacheTouchLocked(gIt->second,now);
       gImportHits.fetch_add(1,std::memory_order_relaxed);
       return gIt->second->buffer;
      }
      if(gIt->second->buffer==weakHit)weakInvalidated=true;
      gImportCache.eraseLocked(gIt->second,gone);
      gImportEvictInvalid.fetch_add(1,std::memory_order_relaxed);
     }
    }
    auto vaIt=gImportCache.byVa.find({baseAddr,bytes});
    if(vaIt!=gImportCache.byVa.end()) {
     const bool sameIdentity=(globalId!=0u)?(vaIt->second->globalId==globalId):(vaIt->second->surface==surface);
     if(sameIdentity) {
      if(surfaceBackingValid(vaIt->second->surface,vaIt->second->base,vaIt->second->bytes)) {
       cacheTouchLocked(vaIt->second,now);
       gImportHits.fetch_add(1,std::memory_order_relaxed);
       return vaIt->second->buffer;
      }
      if(vaIt->second->buffer==weakHit)weakInvalidated=true;
      gImportCache.eraseLocked(vaIt->second,gone);
      gImportEvictInvalid.fetch_add(1,std::memory_order_relaxed);
     }
    }
    const bool noStrongConflict=(gImportCache.byVa.find({baseAddr,bytes})==gImportCache.byVa.end()) &&
                                (!globalId || gImportCache.byGlobal.find({globalId,bytes})==gImportCache.byGlobal.end());
    if(!weakInvalidated && noStrongConflict && [gSurfaceImports objectForKey:key]==weakHit &&
       surfaceBackingValid(weakHit.importedSurface,baseAddr,bytes)) {
     NBSurfVmKey emptyVm{};
     cacheInsertLocked(weakHit,globalId,baseAddr,bytes,false,emptyVm,now,gone);
     gImportHits.fetch_add(1,std::memory_order_relaxed);
     return weakHit;
    }
   }
  }
 }
 // Step 2: For non-global Mach-port surfaces (ID==0) that missed by VA, query 64-bit XNU VM object identity outside the lock
 // to deduplicate identical physical pages mapped at fresh VAs by IOSurfaceLookupFromMachPort.
 NBSurfVmKey vmKey{};
 const bool hasVmKey=(cacheable && !globalId) && querySurfaceVmKey(base,bytes,vmKey);
 if(hasVmKey) {
  std::lock_guard<std::mutex> lock(gSurfaceImportLock);
  auto vmIt=gImportCache.byVm.find(vmKey);
  if(vmIt!=gImportCache.byVm.end()) {
   if(surfaceBackingValid(vmIt->second->surface,vmIt->second->base,vmIt->second->bytes)) {
    cacheTouchLocked(vmIt->second,now);
    gImportVmHits.fetch_add(1,std::memory_order_relaxed);
    return vmIt->second->buffer;
   }
   gImportCache.eraseLocked(vmIt->second,gone);
   gImportEvictInvalid.fetch_add(1,std::memory_order_relaxed);
  }
 }
 // Step 3: True cache miss — perform BoImport outside gSurfaceImportLock so concurrent cache hits never stall.
 // ScopedImportSurfaceHint binds {base, bytes, globalId} (even globalId==0 masks outer hints) with RAII restore.
 gImportMisses.fetch_add(1,std::memory_order_relaxed);
 NmbBuffer *handle=nullptr;
 {
  ScopedImportSurfaceHint hintScope(base,bytes,globalId);
  handle=nmb_buffer_new_no_copy_releasing(gDevice,base,bytes,MTLResourceStorageModeShared,releaseSurface,(void *)CFRetain(surface));
 }
 if(!handle){CFRelease(surface);NBLOG(@"native-metal: surface import refused: %@",lastError());return nil;}
 bool associated=false;
 if(globalId)if(const auto associate=nativeSurfaceAssociate())
  associated=nmb_buffer_associate_surface(handle,globalId,associate);
 if(rotDiagOn() && !isRenderServer() && globalId) {
  static std::atomic<uint32_t> assocLogs{0};
  const uint32_t n=assocLogs.fetch_add(1,std::memory_order_relaxed);
  if(n<4u) {
   uint32_t diag[6]={};nativeLastAssocDiag(diag);
   kernelLine("assoc#%u id=%u alloc=%zu b=%zu ok=%d en=%d st=%u kr=%#x fl=%#x tun=%#x ms=%u bs=%u",
              n+1u,globalId,IOSurfaceGetAllocSize(surface),bytes,associated?1:0,
              nativeSurfaceSyncEnabled()?1:0,diag[0],diag[1],diag[2],diag[3],diag[4],diag[5]);
  }
 }
 gSurfaceImportsMade++;
 NBBuffer *buffer=[NBBuffer new];
 buffer.handle=handle;buffer.options=MTLResourceStorageModeShared;buffer.importedSurface=surface;
 buffer.surfaceAssociated=associated;
 if(cacheable) {
  std::lock_guard<std::mutex> lock(gSurfaceImportLock);
  // Check if another thread imported the exact same backing concurrently; keep the winner and drop the duplicate outside lock.
  if(globalId) {
   auto gIt=gImportCache.byGlobal.find({globalId,bytes});
   if(gIt!=gImportCache.byGlobal.end() && surfaceBackingValid(gIt->second->surface,gIt->second->base,gIt->second->bytes)) {
    cacheTouchLocked(gIt->second,now);
    gone.push_back(buffer);
    return gIt->second->buffer;
   }
  } else if(hasVmKey) {
   auto vmIt=gImportCache.byVm.find(vmKey);
   if(vmIt!=gImportCache.byVm.end() && surfaceBackingValid(vmIt->second->surface,vmIt->second->base,vmIt->second->bytes)) {
    cacheTouchLocked(vmIt->second,now);
    gone.push_back(buffer);
    return vmIt->second->buffer;
   }
  }
  if(!gSurfaceImports)gSurfaceImports=[NSMapTable strongToWeakObjectsMapTable];
  if(gSurfaceImports.count>=gSurfaceImportsPruned) {
   for(NSValue *old in gSurfaceImports.keyEnumerator.allObjects)
    if(![gSurfaceImports objectForKey:old])[gSurfaceImports removeObjectForKey:old];
   gSurfaceImportsPruned=MAX(gSurfaceImports.count*2,(NSUInteger)64);
  }
  if(key)[gSurfaceImports setObject:buffer forKey:key];
  cacheInsertLocked(buffer,globalId,baseAddr,bytes,hasVmKey,vmKey,now,gone);
 }
 if(cacheable)trimHeldImports(false);
 return buffer;
}
// PVRTC (PowerVR's compressed formats, MTLPixelFormatPVRTC_* 160-167) has no Vulkan format on Adreno, and metal2vulkan keeps such a
// texture's blocks for copies only: every command that samples it is refused (GFXBench's T-Rex drew nothing, half its command
// buffers refused). So a PVRTC texture is made RGBA8 (sRGB for the sRGB formats), still answers its own pixelFormat, and its blocks
// are decoded on the CPU as they are written: replaceRegion, and a copy from a buffer, which is done as the copy is encoded. The
// decoder is PVRTC1's: a block (8 bytes, 4 x 4 texels at 4 bits, 8 x 4 at 2) is a modulation word and a colour word with two
// colours, A (bits 15-1) and B (bits 31-16), each opaque (RGB 5:5:4 or 5:5:5) or translucent (ARGB 3:4:4:3 or 3:4:4:4); every
// texel blends the A and B images, each interpolated bilinearly between the four block centres around it (wrapping at the edges),
// by its modulation value. A level's blocks lie in Morton order, the y bit lowest. The 2-bit format's interpolated modulation
// mode is approximated (the texels it stores, their neighbours' mean between).
static bool isPvrtc(uint64_t format) {return format>=160 && format<=167;}
static uint64_t pvrtcCarrier(uint64_t format) {return (format&1)?71 /* RGBA8Unorm_sRGB */:70 /* RGBA8Unorm */;}
struct PvrtcColor {float r,g,b,a;};
static int pvrtc45(int v) {return (v<<1)|(v>>3);}
static int pvrtc35(int v) {return (v<<2)|(v>>1);}
static PvrtcColor pvrtcColor(uint32_t word,bool b) {
 const uint32_t w=b?word>>16:word&0xffff;
 int r,g,bl,a;
 if(w&0x8000) {
  r=(w>>10)&31;g=(w>>5)&31;bl=b?(int)(w&31):pvrtc45((w>>1)&15);a=15;
 } else {
  r=pvrtc45((w>>8)&15);g=pvrtc45((w>>4)&15);bl=b?pvrtc45(w&15):pvrtc35((w>>1)&7);a=((w>>12)&7)<<1;
 }
 return {r/31.0f,g/31.0f,bl/31.0f,a/15.0f};
}
static uint32_t pvrtcMorton(uint32_t x,uint32_t y,uint32_t across,uint32_t down) {
 const uint32_t smaller=std::min(across,down);
 uint32_t index=0,shift=0;
 for(uint32_t bit=1;bit<smaller;bit<<=1){if(y&bit)index|=1u<<shift;shift++;if(x&bit)index|=1u<<shift;shift++;}
 if(across>down)index|=(x/smaller)<<shift;else if(down>across)index|=(y/smaller)<<shift;
 return index;
}
// Decodes a level of width x height texels from `length` bytes of blocks into RGBA8 rows of width * 4 bytes.
static void pvrtcDecode(const uint8_t *data,size_t length,uint32_t width,uint32_t height,bool twoBit,bool alpha,uint8_t *out) {
 const int bw=twoBit?8:4,bh=4;
 uint32_t across=1,down=1;
 while(across*bw<width)across<<=1;
 while(down*bh<height)down<<=1;
 std::vector<PvrtcColor> colorA(across*down),colorB(across*down);
 std::vector<uint32_t> modulation(across*down),mode(across*down);
 for(uint32_t y=0;y<down;y++)for(uint32_t x=0;x<across;x++) {
  const size_t at=(size_t)pvrtcMorton(x,y,across,down)*8;uint32_t m=0,c=0;
  if(at+8<=length){memcpy(&m,data+at,4);memcpy(&c,data+at+4,4);}
  const size_t i=y*across+x;modulation[i]=m;mode[i]=c&1;colorA[i]=pvrtcColor(c,false);colorB[i]=pvrtcColor(c,true);
 }
 static const int fourBit[2][4]={{0,3,5,8},{0,4,4,8}};
 for(uint32_t y=0;y<height;y++)for(uint32_t x=0;x<width;x++) {
  // The four block centres around the texel, and its weights between them.
  const int px=(int)x-bw/2,py=(int)y-bh/2;
  const int x0=px>=0?px/bw:-((bw-1-px)/bw),y0=py>=0?py/bh:-((bh-1-py)/bh);
  const float fx=(float)(px-x0*bw)/bw,fy=(float)(py-y0*bh)/bh;
  auto at=[&](int bx,int by){return (size_t)(((by%(int)down)+(int)down)%(int)down)*across+(size_t)(((bx%(int)across)+(int)across)%(int)across);};
  const size_t p=at(x0,y0),q=at(x0+1,y0),r=at(x0,y0+1),t=at(x0+1,y0+1);
  auto blend=[&](const std::vector<PvrtcColor> &c){
   PvrtcColor o;
   o.r=(c[p].r*(1-fx)+c[q].r*fx)*(1-fy)+(c[r].r*(1-fx)+c[t].r*fx)*fy;
   o.g=(c[p].g*(1-fx)+c[q].g*fx)*(1-fy)+(c[r].g*(1-fx)+c[t].g*fx)*fy;
   o.b=(c[p].b*(1-fx)+c[q].b*fx)*(1-fy)+(c[r].b*(1-fx)+c[t].b*fx)*fy;
   o.a=(c[p].a*(1-fx)+c[q].a*fx)*(1-fy)+(c[r].a*(1-fx)+c[t].a*fx)*fy;
   return o;};
  const PvrtcColor a=blend(colorA),b=blend(colorB);
  // The texel's own block: its modulation.
  const size_t own=(size_t)(y/bh)%down*across+(size_t)(x/bw)%across;
  const uint32_t m=modulation[own],tx=x%bw,ty=y%bh;
  int weight=0;bool punch=false;
  if(!twoBit) {
   const int v=(int)((m>>(2*(ty*4+tx)))&3);weight=fourBit[mode[own]][v];punch=mode[own] && v==2;
  } else if(!mode[own]) {
   weight=((m>>(ty*8+tx))&1)?8:0;
  } else {
   auto stored=[&](uint32_t sx){return fourBit[0][(m>>(2*((ty*8+sx)/2)))&3];};
   weight=((tx+ty)&1)?(stored((tx+7)%8)+stored((tx+1)%8))/2:stored(tx);
  }
  const float w=weight/8.0f;
  uint8_t *o=out+((size_t)y*width+x)*4;
  o[0]=(uint8_t)lrintf((a.r+(b.r-a.r)*w)*255.0f);o[1]=(uint8_t)lrintf((a.g+(b.g-a.g)*w)*255.0f);
  o[2]=(uint8_t)lrintf((a.b+(b.b-a.b)*w)*255.0f);
  o[3]=!alpha?255:punch?0:(uint8_t)lrintf((a.a+(b.a-a.a)*w)*255.0f);
 }
}
static size_t pvrtcLevelBytes(uint32_t width,uint32_t height,bool twoBit) {
 uint32_t across=1,down=1;
 while(across*(twoBit?8u:4u)<width)across<<=1;
 while(down*4u<height)down<<=1;
 return (size_t)across*down*8;
}
// Multisampling is real by default (Turnip's A8XX MSAA passes the GPU suite's render/msaa4-* on root-370: 4 distinct samples, averaged
// resolve, per-sample shading). NATIVE_METAL_SINGLE_SAMPLE=1 (or NativeMetalMultisample=false in an app's Info.plist) brings back the
// one-sample emulation, which draws every multisample texture and pipeline with one sample (a shader reading texture2d_ms then reads 0).
static bool singleSample() {
 static const bool enabled=[] {
  if(const char *value=getenv("NATIVE_METAL_SINGLE_SAMPLE"))return strcmp(value,"0")!=0;
  return false;
 }();
 return enabled;
}
// Cap sampleCount (4 -> 1 direct single-sample resolve by default) on giant (>= 4 Mpx, e.g. 1904x3040)
// non-compositor memoryless resolve-only 4x MSAA render passes, cutting giant wallpaper GPU cost from
// ~17-22 ms (4x) / ~13.7-19.2 ms (2x) down into <8 ms (within 120 Hz budget) while eliminating MSAA resolve
// bandwidth. NATIVE_METAL_LARGE_MSAA_CAP=1 (default), 2, or 0/4 (disabled). Render pipelines lazily build
// a matching sample-count variant on demand so Vulkan render-pass and pipeline rasterizationSamples stay
// 100% consistent.
static constexpr uint64_t kLargeMsaaMinPixels=1500000ull;
static uint32_t largeMsaaCap() {
 static const uint32_t cap=[] {
  if(singleSample() || isRenderServer())return 0u;
  const char *value=getenv("NATIVE_METAL_LARGE_MSAA_CAP");
  if(!value || !*value)return 1u;
  char *end=nullptr;
  const unsigned long parsed=strtoul(value,&end,10);
  if(end==value || *end!='\0')return 1u;
  if(parsed==0 || parsed>=4)return 0u;
  if(parsed==1 || parsed==2)return (uint32_t)parsed;
  return 1u;
 }();
 return cap;
}
static bool isGiantMemoryless4xDescriptor(const NmbTextureDescriptor &d) {
 const uint32_t cap=largeMsaaCap();
 if(!cap || d.samples!=4)return false;
 if(d.type!=MTLTextureType2DMultisample && d.type!=MTLTextureType2DMultisampleArray)return false;
 if((d.options&MTLResourceStorageModeMask)!=MTLResourceStorageModeMemoryless)return false;
 if((d.usage&(MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite))!=0)return false;
 if(d.height==0 || d.width>(UINT64_MAX/d.height))return false;
 return d.width*d.height>=kLargeMsaaMinPixels;
}
static uint64_t packedSwizzle(MTLTextureSwizzleChannels s) {
 return (1ull<<32)|(uint64_t)s.red|((uint64_t)s.green<<8)|((uint64_t)s.blue<<16)|((uint64_t)s.alpha<<24);
}
// AppleMetalGLRenderer sets private swizzleKey to explicit missing-channel constants
// (R001 for R*, RG01 for RG*, RGB1 for 3-channel RGB*, 000A for A8Unorm) alongside
// MTLTextureUsageRenderTarget and writeSwizzleEnabled=YES. In both Metal and Vulkan,
// reading missing channels with the identity swizzle (R, G, B, A) already yields
// G=0, B=0, A=1, and writes only store existing channels. Canonicalize these exact
// no-op swizzles to identity (0x05040302) before handing the descriptor to
// metal2vulkan-runtime (which rejects non-identity swizzle + RenderTarget/ShaderWrite
// with SwizzleWithWrites), while preserving the caller's requested swizzleKey on
// NBTexture so GLDTextureRec::getMetalSwizzleKey() comparisons stay exact.
static bool nbIsNoOpMissingChannelSwizzle(uint64_t format,uint32_t key) {
 switch((MTLPixelFormat)format) {
  case MTLPixelFormatA8Unorm:
   return key==0x05000000u;   // (Zero, Zero, Zero, Alpha)
  case MTLPixelFormatR8Unorm:
  case MTLPixelFormatR8Unorm_sRGB:
  case MTLPixelFormatR8Snorm:
  case MTLPixelFormatR8Uint:
  case MTLPixelFormatR8Sint:
  case MTLPixelFormatR16Unorm:
  case MTLPixelFormatR16Snorm:
  case MTLPixelFormatR16Uint:
  case MTLPixelFormatR16Sint:
  case MTLPixelFormatR16Float:
  case MTLPixelFormatR32Uint:
  case MTLPixelFormatR32Sint:
  case MTLPixelFormatR32Float:
   return key==0x01000002u;   // (Red, Zero, Zero, One)
  case MTLPixelFormatRG8Unorm:
  case MTLPixelFormatRG8Unorm_sRGB:
  case MTLPixelFormatRG8Snorm:
  case MTLPixelFormatRG8Uint:
  case MTLPixelFormatRG8Sint:
  case MTLPixelFormatRG16Unorm:
  case MTLPixelFormatRG16Snorm:
  case MTLPixelFormatRG16Uint:
  case MTLPixelFormatRG16Sint:
  case MTLPixelFormatRG16Float:
  case MTLPixelFormatRG32Uint:
  case MTLPixelFormatRG32Sint:
  case MTLPixelFormatRG32Float:
   return key==0x01000302u;   // (Red, Green, Zero, One)
  case MTLPixelFormatB5G6R5Unorm:
  case MTLPixelFormatRG11B10Float:
  case MTLPixelFormatRGB9E5Float:
   return key==0x01040302u;   // (Red, Green, Blue, One)
  default:
   return false;
 }
}
static uint64_t sanitizeTextureOptions(MTLResourceOptions options) {
 // Keep defined CPU cache (0..3), storage (4..7), and hazard tracking (8..9) fields; strip Apple private SPI hint bits (e.g. 0x600000).
 return (uint64_t)options&0x3FFull;
}
static uint64_t sanitizeBufferOptions(MTLResourceOptions options,bool allowPrivateBit) {
 // Keep defined fields + BIT_20 (0x100000) and optionally PRIVATE_BIT (1<<24); strip unknown Apple private SPI hint bits (e.g. 0x600000).
 return (uint64_t)options&(allowPrivateBit?0x11003FFull:0x1003FFull);
}
static bool textureDescriptor(MTLTextureDescriptor *d,NmbTextureDescriptor *out,uint32_t *requestedSwizzleKeyOut=nullptr) {
 if(!d)return false;
 if(requestedSwizzleKeyOut)*requestedSwizzleKeyOut=0;
 *out={(uint64_t)d.textureType,(uint64_t)d.pixelFormat,d.width,d.height,d.depth,d.mipmapLevelCount,d.sampleCount,d.arrayLength,(uint64_t)d.usage,sanitizeTextureOptions(d.resourceOptions),
       textureRotation(d),textureFlag(d,"framebufferOnly"),textureFlag(d,"isDrawable"),packedSwizzle(d.swizzle),(uint64_t)d.allowGPUOptimizedContents};
 // The OpenGL ES renderer sets the swizzle through the descriptor's private swizzleKey (same byte layout as the public swizzle).
 if([d respondsToSelector:@selector(swizzleKey)]) {
  const uint32_t key=((uint32_t (*)(id,SEL))objc_msgSend)(d,@selector(swizzleKey));
  if(key)out->swizzle=(1ull<<32)|key;
 }
 if((out->swizzle>>32)!=0) {
  const uint32_t effKey=(uint32_t)(out->swizzle&0xffffffffu);
  if(nbIsNoOpMissingChannelSwizzle(out->format,effKey)) {
   if(requestedSwizzleKeyOut)*requestedSwizzleKeyOut=effKey;
   out->swizzle=(1ull<<32)|0x05040302u;
  }
 }
 if(singleSample() && out->samples>1) {
  out->samples=1;
  if(out->type==MTLTextureType2DMultisample)out->type=MTLTextureType2D;
  if(out->type==MTLTextureType2DMultisampleArray)out->type=MTLTextureType2DArray;
  // A preserved attachment may be copied to its resolve target after the pass.
  if((out->options&MTLResourceStorageModeMask)==MTLResourceStorageModeMemoryless)
   out->options=(out->options&~MTLResourceStorageModeMask)|MTLResourceStorageModePrivate;
 }
 if(isPvrtc(out->format)) {
  static std::atomic<bool> told;
  if(!told.exchange(true)){const char *note="native-metal: PVRTC textures are made RGBA8 and decoded on the CPU\n";(void)!write(2,note,strlen(note));}
  out->format=pvrtcCarrier(out->format);out->usage|=MTLTextureUsageShaderRead;
 }
 return true;
}
static std::mutex gStandingSeedLock;
// Strict lock order: gTiledShadowListLock -> NBTexture::_fullHandleLock.
// NmbTexture handles are always released outside both locks; -[NBTexture dealloc]
// unregisters under gTiledShadowListLock before tearing down ivars or handles.
static std::mutex gTiledShadowListLock;
static std::vector<void *> gTiledShadowTextures;
static std::atomic<uint64_t> gTiledShadowBytes{0};
static uint64_t tiledShadowBudgetBytes() {
 return isRenderServer()?(64ull<<20):(32ull<<20);
}
static constexpr uint64_t kNbFmtBGRA10_XR      = 552ull; // MTLPixelFormatBGRA10_XR (8 Bpp -> VK_FORMAT_R16G16B16A16_UINT)
static constexpr uint64_t kNbFmtBGRA10_XR_sRGB = 553ull; // MTLPixelFormatBGRA10_XR_sRGB (8 Bpp -> VK_FORMAT_R16G16B16A16_UINT)
static constexpr uint64_t kNbFmtBGR10_XR       = 554ull; // MTLPixelFormatBGR10_XR (4 Bpp -> VK_FORMAT_R32_UINT)
static constexpr uint64_t kNbFmtBGR10_XR_sRGB  = 555ull; // MTLPixelFormatBGR10_XR_sRGB (4 Bpp -> VK_FORMAT_R32_UINT)
#if TARGET_OS_IPHONE
static_assert((uint64_t)MTLPixelFormatBGRA10_XR == kNbFmtBGRA10_XR, "MTLPixelFormatBGRA10_XR mismatch");
static_assert((uint64_t)MTLPixelFormatBGRA10_XR_sRGB == kNbFmtBGRA10_XR_sRGB, "MTLPixelFormatBGRA10_XR_sRGB mismatch");
static_assert((uint64_t)MTLPixelFormatBGR10_XR == kNbFmtBGR10_XR, "MTLPixelFormatBGR10_XR mismatch");
static_assert((uint64_t)MTLPixelFormatBGR10_XR_sRGB == kNbFmtBGR10_XR_sRGB, "MTLPixelFormatBGR10_XR_sRGB mismatch");
#endif
static uint64_t tiledShadowEstimateBytes(const NmbTextureDescriptor &d) {
 const uint64_t bpp=(d.format==MTLPixelFormatRGBA16Float ||
                     d.format==kNbFmtBGRA10_XR ||
                     d.format==kNbFmtBGRA10_XR_sRGB)?8ull:4ull;
 return d.width*d.height*bpp;
}
static uint64_t reclaimIdleTiledShadows(uint64_t nowNsVal,uint64_t maxIdleNs,uint64_t *pendingIdleOut);
static bool dvmBlockFormat(MTLPixelFormat format, NSUInteger &bytes, NSUInteger &width, NSUInteger &height);
static std::optional<TextureTransferLayout> hostTransfer(MTLPixelFormat format, MTLSize size, NSUInteger row,
                                                        const NSUInteger *image) {
 NSUInteger blockBytes=0, blockWidth=1, blockHeight=1;
 dvmBlockFormat(format,blockBytes,blockWidth,blockHeight);
 return textureTransferLayout(size.width,size.height,size.depth,row,
                              image?std::optional<uint64_t>(*image):std::nullopt,
                              blockBytes,blockWidth,blockHeight);
}
@implementation NBTexture {
 uint8_t _purgeCounted;   // as NBBuffer's
 NmbTexture *_fullHandle;   // lazily created 4x fallback handle if a capped memoryless texture joins an uncapped pass
 NmbTexture *_privateSingleHandle; // lazily created 1x Private handle for rotated resolve targets (avoids rotated-color/unrotated-depth mismatch)
 NmbTextureDescriptor _requestedDescriptor;
 // Cached view-creation parameters so a PixelFormatView child of a _tiledShadowEligible parent
 // can lazily create a matching zero-copy Vulkan view over parent->_tiledShadowHandle.
 uint64_t _viewFormat,_viewType,_viewLevels[2],_viewSlices[2],_viewSwizzle;
 bool _viewWhole,_viewHasSwizzle;
 NmbTexture *_tiledShadowViewHandle;
 NmbTexture *_tiledShadowViewSource;
@public
 std::atomic<uint32_t> _gpuHolds;   // command buffers that name the texture and have not completed (purgeHold: pairs)
 std::mutex _fullHandleLock;
 NmbTexture *_tiledShadowHandle;   // lazily created Private TILED+UBWC shadow for unrotated RenderTarget IOSurfaces
 uint64_t _tiledShadowBytes;       // tracked bytes accounted in gTiledShadowBytes while _tiledShadowHandle is live
 std::atomic<uint64_t> _standingState;   // (1ull << 32) | last verified IOSurface seed, or 0 when unverified
 std::atomic<uint64_t> _tiledShadowLastUseNs;   // CLOCK_UPTIME_RAW ns when _tiledShadowHandle was last used/completed
 std::atomic<bool> _tiledShadowRegistered;      // present in gTiledShadowTextures
 bool _externalStanding;   // rotated framebufferOnly IOSurface texture opted into seed-verified shadow standing
 bool _tiledShadowEligible; // unrotated RenderTarget IOSurface using TILED+UBWC Private shadow
 uint32_t _requestedSwizzleKey; // preserved caller swizzleKey when canonicalized from a no-op missing-channel swizzle
}
- (void)configureCappedMsaa:(const NmbTextureDescriptor &)requested {
 _msaaCapped=YES;
 _requestedSamples=(uint32_t)requested.samples;
 _requestedType=requested.type;
 _requestedDescriptor=requested;
}
- (NmbTexture *)fullSampleHandle {
 if(!_msaaCapped)return _handle;
 std::lock_guard<std::mutex> guard(_fullHandleLock);
 if(!_fullHandle) {
  _fullHandle=nmb_texture_new(gDevice,&_requestedDescriptor);
  if(!_fullHandle)NBLOG(@"native-metal: 4x MSAA fallback texture (%llux%llu fmt %llu) refused: %@",
                        (unsigned long long)_requestedDescriptor.width,(unsigned long long)_requestedDescriptor.height,
                        (unsigned long long)_requestedDescriptor.format,lastError());
 }
 return _fullHandle;
}
- (NmbTexture *)privateSingleHandle {
 if(!_msaaCapped)return _handle;
 std::lock_guard<std::mutex> guard(_fullHandleLock);
 if(!_privateSingleHandle) {
  NmbTextureDescriptor d=_descriptor;
  d.samples=1;
  if(d.type==MTLTextureType2DMultisample)d.type=MTLTextureType2D;
  if(d.type==MTLTextureType2DMultisampleArray)d.type=MTLTextureType2DArray;
  if((d.options&MTLResourceStorageModeMask)==MTLResourceStorageModeMemoryless)
   d.options=(d.options&~MTLResourceStorageModeMask)|MTLResourceStorageModePrivate;
  _privateSingleHandle=nmb_texture_new(gDevice,&d);
  if(!_privateSingleHandle)NBLOG(@"native-metal: 1x Private fallback texture (%llux%llu fmt %llu) refused: %@",
                                 (unsigned long long)d.width,(unsigned long long)d.height,
                                 (unsigned long long)d.format,lastError());
 }
 return _privateSingleHandle;
}
- (NmbTexture *)tiledShadowHandle {
 if(!_tiledShadowEligible)return nullptr;
 const uint64_t estBytes=tiledShadowEstimateBytes(_descriptor);
 const uint64_t budget=tiledShadowBudgetBytes();
 bool needReclaim=false;
 {
  std::lock_guard<std::mutex> guard(_fullHandleLock);
  if(_tiledShadowHandle) {
   _tiledShadowLastUseNs.store(nowNs(),std::memory_order_release);
   return _tiledShadowHandle;
  }
  needReclaim=(gTiledShadowBytes.load(std::memory_order_acquire)+estBytes>budget);
 }
 // Reclaim idle tiled shadows outside _fullHandleLock to preserve strict lock order
 // (gTiledShadowListLock -> NBTexture::_fullHandleLock).
 if(needReclaim)reclaimIdleTiledShadows(nowNs(),0,nullptr);
 NmbTexture *sh=nullptr;
 {
  std::lock_guard<std::mutex> guard(_fullHandleLock);
  if(!_tiledShadowHandle) {
   const uint64_t curBytes=gTiledShadowBytes.load(std::memory_order_acquire);
   if(curBytes+estBytes<=budget) {
    NmbTextureDescriptor d=_descriptor;
    d.options=(d.options&~MTLResourceStorageModeMask)|MTLResourceStorageModePrivate;
    d.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead|
            (_descriptor.usage&MTLTextureUsagePixelFormatView);
    d.framebuffer_only=0;
    d.is_drawable=0;
    d.rotation=0;
    _tiledShadowHandle=nmb_texture_new(gDevice,&d);
    if(_tiledShadowHandle) {
     const uint64_t allocBytes=nmb_texture_allocated_size(_tiledShadowHandle);
     _tiledShadowBytes=allocBytes?allocBytes:estBytes;
     gTiledShadowBytes.fetch_add(_tiledShadowBytes,std::memory_order_acq_rel);
    } else {
     NBLOG(@"native-metal: tiled scanout shadow (%llux%llu fmt %llu) refused: %@",
           (unsigned long long)d.width,(unsigned long long)d.height,
           (unsigned long long)d.format,lastError());
    }
   }
  }
  sh=_tiledShadowHandle;
  if(sh)_tiledShadowLastUseNs.store(nowNs(),std::memory_order_release);
 }
 if(sh && !_tiledShadowRegistered.load(std::memory_order_acquire)) {
  std::lock_guard<std::mutex> regGuard(gTiledShadowListLock);
  if(!_tiledShadowRegistered.load(std::memory_order_relaxed)) {
   gTiledShadowTextures.push_back((__bridge void *)self);
   _tiledShadowRegistered.store(true,std::memory_order_release);
  }
 }
 return sh;
}
- (NmbTexture *)tiledShadowViewHandleForParentShadow:(NmbTexture *)parentShadow {
 if(!parentShadow || !_parent)return nullptr;
 NmbTexture *stale=nullptr;
 NmbTexture *result=nullptr;
 {
  std::lock_guard<std::mutex> guard(_fullHandleLock);
  if(_tiledShadowViewHandle && _tiledShadowViewSource==parentShadow) {
   return _tiledShadowViewHandle;
  }
  stale=_tiledShadowViewHandle;
  _tiledShadowViewHandle=nullptr;
  _tiledShadowViewSource=nullptr;
  NmbTexture *made=nullptr;
  if(_viewHasSwizzle) {
   made=nmb_texture_new_view_swizzle(parentShadow,_viewFormat,_viewType,_viewLevels,_viewSlices,_viewSwizzle);
  } else if(_viewWhole) {
   made=nmb_texture_new_view(parentShadow,_viewFormat,0,nullptr,nullptr,true);
  } else {
   made=nmb_texture_new_view(parentShadow,_viewFormat,_viewType,_viewLevels,_viewSlices,false);
  }
  if(made) {
   _tiledShadowViewHandle=made;
   _tiledShadowViewSource=parentShadow;
   result=made;
  }
 }
 if(stale)nmb_texture_release(stale);
 return result;
}
- (BOOL)isWholeUnswizzledView {
 return _viewWhole && !_viewHasSwizzle;
}
- (BOOL)purgeHold:(BOOL)hold {
 if(hold){_gpuHolds.fetch_add(1);return nmb_texture_hold(_handle);}
 if(_tiledShadowEligible)_tiledShadowLastUseNs.store(nowNs(),std::memory_order_release);
 _gpuHolds.fetch_sub(1);nmb_texture_unhold(_handle);return NO;
}
// Metal's resource SPI isComplete: no GPU work that names the texture is outstanding. AppleMetalGLRenderer's
// GLRTextureResource::testIdle asks it before the CPU touches a texture (unanswered it was NO: never idle).
- (BOOL)isComplete {return _gpuHolds.load()==0;}
// MTLTexture SPI swizzleKey: the swizzle as four MTLTextureSwizzle bytes, red lowest (GLDTextureRec::getMetalSwizzleKey builds the
// same key and recreates a texture whose key differs; unanswered it was 0, every channel zero, and every GL framebuffer was
// GL_FRAMEBUFFER_UNSUPPORTED).
- (uint32_t)swizzleKey {if(_requestedSwizzleKey)return _requestedSwizzleKey;const uint64_t s=_descriptor.swizzle;return (s>>32)?(uint32_t)s:0x05040302u;}
- (NSUInteger)allocatedSize {return nmb_texture_allocated_size(_handle);}
- (BOOL)isAliasable {return nmb_texture_is_aliasable(_handle);}
- (void)makeAliasable {if(!nmb_texture_make_aliasable(_handle))NBLOG(@"native-metal: texture makeAliasable: %@",lastError());}
- (MTLTextureSwizzleChannels)swizzle {
 const uint64_t s=_requestedSwizzleKey?((1ull<<32)|_requestedSwizzleKey):_descriptor.swizzle;
 return MTLTextureSwizzleChannelsMake((MTLTextureSwizzle)(s&255),(MTLTextureSwizzle)((s>>8)&255),(MTLTextureSwizzle)((s>>16)&255),(MTLTextureSwizzle)((s>>24)&255));
}
- (void)dealloc {
 DetailSpan timing(5,(uintptr_t)_handle);
 if(_tiledShadowEligible) {
  std::lock_guard<std::mutex> regGuard(gTiledShadowListLock);
  auto it=std::find(gTiledShadowTextures.begin(),gTiledShadowTextures.end(),(__bridge void *)self);
  if(it!=gTiledShadowTextures.end())gTiledShadowTextures.erase(it);
  _tiledShadowRegistered.store(false,std::memory_order_release);
 }
 if(_purgeCounted)countPurgeable(_purgeCounted,0,nmb_texture_allocated_size(_handle));
 if(_fullHandle)nmb_texture_release(_fullHandle);
 if(_privateSingleHandle)nmb_texture_release(_privateSingleHandle);
 if(_tiledShadowViewHandle)nmb_texture_release(_tiledShadowViewHandle);
 if(_tiledShadowHandle) {
  if(_tiledShadowBytes)gTiledShadowBytes.fetch_sub(_tiledShadowBytes,std::memory_order_acq_rel);
  _tiledShadowBytes=0;
  nmb_texture_release(_tiledShadowHandle);
 }
 nmb_texture_release(_handle);if(_surface){if(_counted)IOSurfaceDecrementUseCount(_surface);CFRelease(_surface);armImportIdleTrim();}
 // What it was made of (a viewed texture, a buffer, a heap) may be discarded now: the age timer runs again if that waits for it.
 if(_parent || _parentHeap || _buffer)armPurgeAge();
}
// Texture creation does not pin IOSurfaceIsInUse(); active command buffers own the IOSurface use count in NBCommandBuffer own:/disown.
- (void)countUse {}
- (MTLTextureType)textureType {return (MTLTextureType)(_msaaCapped?_requestedType:_descriptor.type);}
- (MTLPixelFormat)pixelFormat {return (MTLPixelFormat)(_pvrtc?_pvrtc:_descriptor.format);}
- (NSUInteger)width {return _descriptor.width;}
- (NSUInteger)height {return _descriptor.height;}
- (NSUInteger)depth {return _descriptor.depth;}
- (NSUInteger)mipmapLevelCount {return _descriptor.levels;}
- (NSUInteger)sampleCount {return _msaaCapped?(NSUInteger)_requestedSamples:(NSUInteger)_descriptor.samples;}
- (NSUInteger)arrayLength {return _descriptor.array_length;}
- (MTLTextureUsage)usage {return (MTLTextureUsage)_descriptor.usage;}
- (MTLResourceOptions)resourceOptions {return (MTLResourceOptions)_descriptor.options;}
- (MTLStorageMode)storageMode {return (MTLStorageMode)((_descriptor.options&MTLResourceStorageModeMask)>>MTLResourceStorageModeShift);}
- (MTLCPUCacheMode)cpuCacheMode {return (MTLCPUCacheMode)((_descriptor.options&MTLResourceCPUCacheModeMask)>>MTLResourceCPUCacheModeShift);}
- (BOOL)isFramebufferOnly {return _descriptor.framebuffer_only!=0;}
- (BOOL)isDrawable {return _descriptor.is_drawable!=0;}
- (BOOL)allowGPUOptimizedContents {return _descriptor.allow_gpu_optimized_contents!=0;}
- (IOSurfaceRef)iosurface {return _surface;}
- (NSUInteger)iosurfacePlane {return _surfacePlane;}
- (id<MTLBuffer>)buffer {return _surface?nil:(id<MTLBuffer>)_buffer;}
- (NBBuffer *)backingBuffer {return _buffer;}
- (NSUInteger)bufferOffset {return _offset;}
- (NSUInteger)bufferBytesPerRow {return _rowBytes;}
- (id<MTLTexture>)parentTexture {return _parent;}
- (NSUInteger)rotation {return _descriptor.rotation;}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
 return notePurgeable(1,nmb_texture_set_purgeable_state(_handle,state),state,[self allocatedSize],_purgeCounted,"texture");
}
NB_RESOURCE_SPI
- (id<MTLTexture>)view:(NmbTexture *)handle format:(uint64_t)format type:(uint64_t)type levels:(const uint64_t *)levels slices:(const uint64_t *)slices swizzle:(uint64_t)swizzle whole:(bool)whole hasSwizzle:(bool)hasSwizzle {
 if(!handle){NBLOG(@"native-metal: texture view refused: %@",lastError());return nil;}
 NBTexture *view=[NBTexture new];view.handle=handle;NmbTextureDescriptor descriptor;nmb_texture_describe(handle,&descriptor);view.descriptor=descriptor;
 view.parent=(id<MTLTexture>)self;view.buffer=_buffer;view.offset=_offset;view.rowBytes=_rowBytes;
 view->_viewFormat=format;view->_viewType=type;view->_viewWhole=whole;view->_viewHasSwizzle=hasSwizzle;view->_viewSwizzle=swizzle;
 if(levels){view->_viewLevels[0]=levels[0];view->_viewLevels[1]=levels[1];}
 if(slices){view->_viewSlices[0]=slices[0];view->_viewSlices[1]=slices[1];}
 if(_surface){view.surface=(IOSurfaceRef)CFRetain(_surface);view.surfacePlane=_surfacePlane;}
 return (id<MTLTexture>)view;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format {
 if(isPvrtc(format))format=(MTLPixelFormat)pvrtcCarrier(format);
 return [self view:nmb_texture_new_view(_handle,format,0,nullptr,nullptr,true)
            format:format type:0 levels:nullptr slices:nullptr swizzle:0 whole:true hasSwizzle:false];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices {
 const uint64_t l[2]={levels.location,levels.length},s[2]={slices.location,slices.length};
 if(isPvrtc(format))format=(MTLPixelFormat)pvrtcCarrier(format);
 return [self view:nmb_texture_new_view(_handle,format,type,l,s,false)
            format:format type:type levels:l slices:s swizzle:0 whole:false hasSwizzle:false];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)swizzle {
 const uint64_t l[2]={levels.location,levels.length},r[2]={slices.location,slices.length};
 if(isPvrtc(format))format=(MTLPixelFormat)pvrtcCarrier(format);
 const uint64_t packed=packedSwizzle(swizzle);
 return [self view:nmb_texture_new_view_swizzle(_handle,format,type,l,r,packed)
            format:format type:type levels:l slices:r swizzle:packed whole:false hasSwizzle:true];
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row imagePitch:(const NSUInteger *)image {
 const uint64_t region[6]={r.origin.x,r.origin.y,r.origin.z,r.size.width,r.size.height,r.size.depth};
 if(gLogTextures && textureLogTurn())
  GLOG(@"native-metal: texture-log %llu replaceRegion origin %lu,%lu size %lux%lu level %lu slice %lu rows %lu | texture %llux%llu fmt %llu "
        @"options %llx surface %u",(unsigned long long)gTexturesLogged.load(),(unsigned long)r.origin.x,(unsigned long)r.origin.y,
        (unsigned long)r.size.width,(unsigned long)r.size.height,(unsigned long)level,(unsigned long)slice,(unsigned long)row,
        (unsigned long long)_descriptor.width,(unsigned long long)_descriptor.height,(unsigned long long)_descriptor.format,
        (unsigned long long)_descriptor.options,_surface?IOSurfaceGetID(_surface):0u);
 if(_pvrtc) {   // PVRTC blocks: decoded into the RGBA8 texture (the region taken as a whole level of its size)
  [self replacePvrtcRegion:r mipmapLevel:level slice:slice withBytes:bytes length:pvrtcLevelBytes((uint32_t)r.size.width,(uint32_t)r.size.height,
   _pvrtc==160 || _pvrtc==161 || _pvrtc==164 || _pvrtc==165)];
  return;
 }
 const auto transfer=hostTransfer((MTLPixelFormat)_descriptor.format,r.size,row,image);
 if(!transfer){NBLOG(@"native-metal: replaceRegion invalid transfer layout");return;}
 if(_externalStanding || _tiledShadowEligible) {
  std::lock_guard<std::mutex> guard(gStandingSeedLock);
  _standingState.store(0,std::memory_order_release);
  if(_externalStanding)nmb_texture_invalidate_standing(_handle);
 }
 if(!nmb_texture_replace(_handle,region,level,slice,bytes,row,transfer->imagePitch,transfer->length))NBLOG(@"native-metal: replaceRegion refused: %@",lastError());
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image {
 [self replaceRegion:r mipmapLevel:level slice:slice withBytes:bytes bytesPerRow:row imagePitch:&image];
}
- (void)replacePvrtcRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes length:(size_t)length {
 const bool twoBit=_pvrtc==160 || _pvrtc==161 || _pvrtc==164 || _pvrtc==165,alpha=_pvrtc>=164;
 const uint32_t width=(uint32_t)r.size.width,height=(uint32_t)r.size.height;
 if(!bytes || !width || !height)return;
 std::vector<uint8_t> rgba((size_t)width*height*4);
 pvrtcDecode((const uint8_t *)bytes,length,width,height,twoBit,alpha,rgba.data());
 const uint64_t region[6]={r.origin.x,r.origin.y,r.origin.z,width,height,1};
 if(!nmb_texture_replace(_handle,region,level,slice,rgba.data(),(uint64_t)width*4,(uint64_t)width*4*height,rgba.size()))
  NBLOG(@"native-metal: PVRTC replaceRegion refused: %@",lastError());
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row {
 [self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:row imagePitch:nullptr];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row imagePitch:(const NSUInteger *)image fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
 const uint64_t region[6]={r.origin.x,r.origin.y,r.origin.z,r.size.width,r.size.height,r.size.depth};
 const auto transfer=hostTransfer((MTLPixelFormat)_descriptor.format,r.size,row,image);
 if(!transfer){NBLOG(@"native-metal: getBytes invalid transfer layout");return;}
 if(!nmb_texture_get_bytes(_handle,bytes,row,transfer->imagePitch,transfer->length,region,level,slice))NBLOG(@"native-metal: getBytes refused: %@",lastError());
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
 [self getBytes:bytes bytesPerRow:row imagePitch:&image fromRegion:r mipmapLevel:level slice:slice];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level {
 [self getBytes:bytes bytesPerRow:row imagePitch:nullptr fromRegion:r mipmapLevel:level slice:0];
}
@end
// Reclaim idle Private TILED+UBWC shadows whose owning NBTexture has no in-flight GPU/CB holds
// (_gpuHolds == 0, which also implies it is not in any CB's _dirtyTiledShadows).
// Lock order: gTiledShadowListLock -> NBTexture::_fullHandleLock; NmbTexture release is outside both locks.
static uint64_t reclaimIdleTiledShadows(uint64_t nowNsVal,uint64_t maxIdleNs,uint64_t *pendingIdleOut) {
 std::vector<NmbTexture *> toRelease;
 uint64_t pendingIdle=0;
 {
  std::lock_guard<std::mutex> regGuard(gTiledShadowListLock);
  size_t writeIdx=0;
  for(size_t i=0;i<gTiledShadowTextures.size();++i) {
   void *ptr=gTiledShadowTextures[i];
   __unsafe_unretained NBTexture *tex=(__bridge NBTexture *)ptr;
   bool keep=true;
   if(tex->_gpuHolds.load(std::memory_order_acquire)==0) {
    const uint64_t lastUse=tex->_tiledShadowLastUseNs.load(std::memory_order_acquire);
    const bool expired=(maxIdleNs==0) || (nowNsVal>=lastUse && (nowNsVal-lastUse)>=maxIdleNs);
    if(expired) {
     std::lock_guard<std::mutex> handleGuard(tex->_fullHandleLock);
     if(tex->_gpuHolds.load(std::memory_order_acquire)==0) {
      const uint64_t lastUseLocked=tex->_tiledShadowLastUseNs.load(std::memory_order_acquire);
      const bool stillExpired=(maxIdleNs==0) || (nowNsVal>=lastUseLocked && (nowNsVal-lastUseLocked)>=maxIdleNs);
      if(stillExpired) {
       if(tex->_tiledShadowHandle) {
        toRelease.push_back(tex->_tiledShadowHandle);
        tex->_tiledShadowHandle=nullptr;
        if(tex->_tiledShadowBytes) {
         gTiledShadowBytes.fetch_sub(tex->_tiledShadowBytes,std::memory_order_acq_rel);
         tex->_tiledShadowBytes=0;
        }
       }
       tex->_standingState.store(0,std::memory_order_release);
       tex->_tiledShadowRegistered.store(false,std::memory_order_release);
       keep=false;
      } else {
       ++pendingIdle;
      }
     }
    } else {
     ++pendingIdle;
    }
   }
   if(keep)gTiledShadowTextures[writeIdx++]=ptr;
  }
  gTiledShadowTextures.resize(writeIdx);
 }
 for(NmbTexture *h:toRelease)nmb_texture_release(h);
 const uint64_t reclaimed=(uint64_t)toRelease.size();
 if(reclaimed)gTiledShadowReclaims.fetch_add(reclaimed,std::memory_order_relaxed);
 if(pendingIdleOut)*pendingIdleOut=pendingIdle;
 return reclaimed;
}
// A command can use many independent imports/views of one IOSurface. Their
// owners keep the mapping live through this phase. Maintain each exact CPU
// range once; no address identity or decision is carried into another phase
// or command, and distinct/partially overlapping ranges retain their calls.
// iPadOS 27's sys_dcache_flush is a barrier alone (dsb ish; ret): the call did no maintenance, while finding each surface's base address
// (IOSurfaceGetBaseAddress maps it into the task the first time) and sorting the ranges cost CPU on every commit and completion. The
// kernel keeps imports right without it: read-only ones are mapped coherent, GPU-written ones are cleaned and invalidated when mapped and
// unmapped, and write-combined surfaces hold no line at all.
#if (defined(__IPHONE_OS_VERSION_MIN_REQUIRED) && __IPHONE_OS_VERSION_MIN_REQUIRED >= 270000) || \
    (TARGET_OS_OSX && defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 270000)
static constexpr bool kSurfaceFlush=false;
#else
static constexpr bool kSurfaceFlush=true;
#endif
// Diagnostic: while /private/var/ngpu/debug/no-surface-flush exists when the process starts, no surface is flushed here either.
static const bool gSkipSurfaceFlush=access("/private/var/ngpu/debug/no-surface-flush",F_OK)==0;
static uint64_t flushSurfaces(NSMutableSet *surfaces) {
 if(!kSurfaceFlush || !surfaces.count || gSkipSurfaceFlush)return 0;
 std::vector<std::pair<uintptr_t,size_t>> ranges;
 ranges.reserve(surfaces.count);
 for(NBTexture *texture in surfaces)if(texture.surface)
  ranges.emplace_back(reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(texture.surface)),IOSurfaceGetAllocSize(texture.surface));
 std::sort(ranges.begin(),ranges.end());
 const auto last=std::unique(ranges.begin(),ranges.end());
 gSurfaceFlushDuplicates+=(uint64_t)(ranges.end()-last);
 uint64_t flushed=0;
 for(auto it=ranges.begin();it!=last;++it) {
  const uint64_t began=nowUs();
  sys_dcache_flush(reinterpret_cast<void *>(it->first),it->second);
  gSurfaceFlushBytes+=it->second;gTimeSurfaceFlush.add(began);flushed+=it->second;
 }
 return flushed;
}
static NBTexture *textureOnBuffer(NBBuffer *buffer,MTLTextureDescriptor *d,NSUInteger offset,NSUInteger row,bool surface) {
 NmbTextureDescriptor descriptor;uint32_t reqSwizzleKey=0;if(!buffer || !textureDescriptor(d,&descriptor,&reqSwizzleKey))return nil;
 NmbTexture *handle=nmb_texture_new_on_buffer(buffer.handle,&descriptor,offset,row,surface);
 if(!handle){NBLOG(@"native-metal: texture over buffer refused: %@",lastError());return nil;}
 NBTexture *texture=[NBTexture new];texture.handle=handle;nmb_texture_describe(handle,&descriptor);texture.descriptor=descriptor;
 texture->_requestedSwizzleKey=reqSwizzleKey;
 texture.buffer=buffer;texture.offset=offset;texture.rowBytes=row;return texture;
}
// myron: a two-plane extended-range surface ('b3a8', RGB10A8_2P_XR10) whose planes report no row bytes. IOSurfaceGetBytesPerRowOfPlane
// answers 0 for it on these ports, so the texture used to be refused (step 3) and its layer left undrawn (Data A Live bb43, same SoC, the
// App Library there). Its allocation is two linear planes, rows aligned to 64 bytes, one after the other: {offset0, row0, offset1, row1},
// or false when the surface reports its rows itself or the computed planes do not fit the allocation.
static bool b3a8Planes(IOSurfaceRef surface,size_t allocation,size_t planes[4]) {
 if(!surface || IOSurfaceGetPixelFormat(surface)!=0x62336138 || IOSurfaceGetPlaneCount(surface)!=2)return false;
 if(IOSurfaceGetBytesPerRowOfPlane(surface,0) && IOSurfaceGetBytesPerRowOfPlane(surface,1))return false;
 const size_t w=IOSurfaceGetWidth(surface),h=IOSurfaceGetHeight(surface);
 const size_t row0=(w*4+63)&~(size_t)63,row1=(w+63)&~(size_t)63;
 if(!w || !h || row0*h+row1*h>allocation)return false;
 planes[0]=0;planes[1]=row0;planes[2]=row0*h;planes[3]=row1;
 static std::atomic<int> told{0};
 if(told.fetch_add(1)<8)GLOG(@"native-metal: b3a8 %lux%lu planes computed (row %lu at 0, row %lu at %lu; %lu of %lu bytes)",(unsigned long)w,
  (unsigned long)h,(unsigned long)row0,(unsigned long)row1,(unsigned long)(row0*h),(unsigned long)(row0*h+row1*h),(unsigned long)allocation);
 gSurfaceB3a8++;
 return true;
}
// QuartzCore's MetalContext::get_surface(dst='420f', is_dest=true) wraps two-plane YCbCr capture
// targets with pixelFormat=500 (YCBCR8_420_2P), framebufferOnly=YES, usage=ShaderRead|RenderTarget,
// and rotation=3 in Landscape (width/height swapped relative to the IOSurface planes) only so
// MetalContext::copy_surface can fetch [tex iosurface] and dispatch rgb_to_420f onto plane 0
// (R8Unorm, ShaderWrite) + plane 1 (RG8Unorm, ShaderWrite). metal2vulkan refuses rotated YCbCr
// textures (buffer_texture.rs) and allocates an unused ~30 MiB R16G16B16A16_SFLOAT converted shadow
// when RenderTarget is set. Un-rotate to the physical IOSurface plane dimensions (and pass ShaderRead
// in the render server so planes_alone avoids dead VRAM while lazily materializing if ever rendered),
// preserving the caller's requested width/height/rotation/usage on the ObjC NBTexture descriptor.
static bool isYCbCrDestWrapper(const NmbTextureDescriptor &d,NSUInteger plane) {
 return d.format==500 && plane==0 && d.framebuffer_only!=0 && (d.usage&MTLTextureUsageRenderTarget)!=0;
}
// A texture over a two-plane surface: the runtime reads plane 1 from the surface's own layout (two-plane RGB and YCbCr formats).
static NBTexture *textureOnSurface(NBBuffer *buffer,MTLTextureDescriptor *d,IOSurfaceRef surface,NSUInteger plane,NSUInteger offset,NSUInteger row) {
 NmbTextureDescriptor descriptor;uint32_t reqSwizzleKey=0;if(!buffer || !textureDescriptor(d,&descriptor,&reqSwizzleKey))return nil;
 const bool ycbcrDest=isYCbCrDestWrapper(descriptor,plane);
 const uint64_t askedWidth=descriptor.width,askedHeight=descriptor.height,
                askedRotation=descriptor.rotation,askedUsage=descriptor.usage;
 if(ycbcrDest) {
  if(askedRotation!=0) {
   descriptor.rotation=0;
   if((askedRotation==1 || askedRotation==3 || askedRotation==4) &&
      descriptor.width==IOSurfaceGetHeight(surface) && descriptor.height==IOSurfaceGetWidth(surface)) {
    std::swap(descriptor.width,descriptor.height);
   }
  }
  if(isRenderServer())descriptor.usage=MTLTextureUsageShaderRead;
 }
 const uint64_t base=(uintptr_t)IOSurfaceGetBaseAddress(surface),chroma=(uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface,1);
 uint64_t chromaOffset=chroma>=base?chroma-base:0,chromaRow=IOSurfaceGetBytesPerRowOfPlane(surface,1);
 size_t computed[4];   // myron: a 'b3a8' surface without plane rows
 if(!chromaRow && b3a8Planes(surface,IOSurfaceGetAllocSize(surface),computed)){chromaOffset=computed[2];chromaRow=computed[3];}
 char ycbcrMatrixBuf[64]={};
 if(CFTypeRef matrixVal=IOSurfaceCopyValue(surface,CFSTR("IOSurfaceYCbCrMatrix"))) {
  if(CFGetTypeID(matrixVal)==CFStringGetTypeID())
   (void)CFStringGetCString((CFStringRef)matrixVal,ycbcrMatrixBuf,sizeof ycbcrMatrixBuf,kCFStringEncodingUTF8);
  CFRelease(matrixVal);
 }
 NmbTexture *handle=nmb_texture_new_on_surface(buffer.handle,&descriptor,offset,row,IOSurfaceGetPixelFormat(surface),plane,
  IOSurfaceGetWidth(surface),IOSurfaceGetHeight(surface),chromaOffset,chromaRow,ycbcrMatrixBuf[0]?ycbcrMatrixBuf:nullptr);
 if(!handle){NBLOG(@"native-metal: texture over surface refused: %@",lastError());return nil;}
 NBTexture *texture=[NBTexture new];texture.handle=handle;nmb_texture_describe(handle,&descriptor);
 if(ycbcrDest) {
  descriptor.width=askedWidth;descriptor.height=askedHeight;
  descriptor.rotation=askedRotation;descriptor.usage=askedUsage;
 }
 texture.descriptor=descriptor;
 texture->_requestedSwizzleKey=reqSwizzleKey;
 texture.buffer=buffer;texture.offset=offset;texture.rowBytes=row;return texture;
}
// Textures over host pages whose rows or offset are not whole 64-byte steps, which no linear image of this GPU lays out (fd6_layout: a
// linear pitch of 64 bytes): the runtime keeps them as shadows and copies their bytes in. Count, bytes, and the largest one's size and
// caller, for the telemetry's TB row.
static std::mutex gUnalignedLock;
static uint64_t gUnalignedCount,gUnalignedBytes,gUnalignedLargest,gUnalignedCaller;
static uint32_t gUnalignedSize[3];
static char gUnalignedImage[24];
static void noteUnalignedTexture(MTLTextureDescriptor *d,NSUInteger offset,NSUInteger row,const void *caller) {
 if(!(row%64) && !(offset%64))return;
 const uint64_t bytes=(uint64_t)row*d.height*(d.depth?d.depth:1);
 std::lock_guard<std::mutex> lock(gUnalignedLock);
 gUnalignedCount++;gUnalignedBytes+=bytes;
 if(bytes<=gUnalignedLargest)return;
 gUnalignedLargest=bytes;gUnalignedSize[0]=(uint32_t)d.width;gUnalignedSize[1]=(uint32_t)d.height;gUnalignedSize[2]=(uint32_t)row;
 Dl_info info={};
 if(dladdr(caller,&info) && info.dli_fbase) {
  gUnalignedCaller=(uint64_t)caller-(uint64_t)info.dli_fbase;
  const char *name=info.dli_fname?strrchr(info.dli_fname,'/'):nullptr;
  strlcpy(gUnalignedImage,name?name+1:(info.dli_fname?info.dli_fname:"?"),sizeof gUnalignedImage);
 } else {gUnalignedCaller=(uint64_t)caller;gUnalignedImage[0]=0;}
}
static void nbHeapTrack(id heap,id resource);
@implementation NBBuffer (Textures)
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row {
 if(self.wrapped)noteUnalignedTexture(d,offset,row,__builtin_return_address(0));
 NBTexture *texture=textureOnBuffer(self,d,offset,row,false);
 if(texture && self.parentHeap)nbHeapTrack(self.parentHeap,texture);
 if(gLogTextures && self.wrapped)logTexture("no-copy",d,nullptr,0,self.wrapped,offset,row,texture!=nil);
 return (id<MTLTexture>)texture;
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image {
 NmbTextureDescriptor descriptor;uint32_t reqSwizzleKey=0;if(!textureDescriptor(d,&descriptor,&reqSwizzleKey))return nil;
 NmbTexture *handle=nmb_texture_new_linear(self.handle,&descriptor,offset,row,image);
 if(!handle){NBLOG(@"native-metal: linear texture refused: %@",lastError());return nil;}
 NBTexture *texture=[NBTexture new];texture.handle=handle;nmb_texture_describe(handle,&descriptor);texture.descriptor=descriptor;
 texture->_requestedSwizzleKey=reqSwizzleKey;
 texture.buffer=self;texture.offset=offset;texture.rowBytes=row;
 if(self.parentHeap)nbHeapTrack(self.parentHeap,texture);
 return (id<MTLTexture>)texture;
}
@end

// ---- libraries, functions, states ----
@interface NBLibrary : NBObject
@property(nonatomic) NmbLibrary *handle;
@property(nonatomic,strong) id storage;          // what keeps the metallib's bytes mapped: its functions' bitcode, for stitching
@property(nonatomic) const uint8_t *bytes;
@property(nonatomic) size_t length;
- (id<MTLFunction>)nb_newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values zeroRest:(BOOL)zeroRest
                                    error:(NSError **)error;
@end
@interface NBFunction : NBObject
@property(nonatomic) NmbFunction *handle;
@property(nonatomic,copy) NSString *sourceName;
@property(nonatomic,copy) NSString *name;
@property(nonatomic) MTLFunctionType functionType;
@property(nonatomic) std::string constantsText;   // name:type:hex of each constant value it was specialized with (the journal's)
@property(nonatomic,strong) NBLibrary *library;      // where it came from (stitching reads its bitcode), and the values it was
@property(nonatomic,strong) NSData *bitCodeHashData;
@property(nonatomic,strong) MTLFunctionConstantValues *constantValues;   // specialized with (nil: none), for the zero-rest rebuild of a refused pipeline
@end
@interface NBDynamicLibrary : NBObject
@property(nonatomic) NmbDynamicLibrary *handle;
@end
@interface NBFunctionHandle : NBObject
@property(nonatomic) NmbFunctionHandle *handle;
@property(nonatomic) MTLFunctionType functionType;
@end
@interface NBVisibleFunctionTable : NBObject
@property(nonatomic) NmbVisibleFunctionTable *handle;
@end
@interface NBRasterizationRateMap : NBObject
@property(nonatomic) NmbRateMap *handle;
@end
@interface NBFunctionConstant : NSObject
@property(nonatomic,copy) NSString *name;
@property(nonatomic) MTLDataType type;
@property(nonatomic) NSUInteger index;
@property(nonatomic) BOOL required;
- (BOOL)isRequired;
@end
@implementation NBFunctionConstant
- (BOOL)isRequired {return _required;}
@end
@interface NBFunctionAttribute : NSObject
@property(nonatomic,copy) NSString *name;
@property(nonatomic) NSUInteger attributeIndex;
@property(nonatomic) MTLDataType attributeType;
@property(nonatomic,getter=isActive) BOOL active;
@property(nonatomic,getter=isPatchData) BOOL patchData;
@property(nonatomic,getter=isPatchControlPointData) BOOL patchControlPointData;
@end
@implementation NBFunctionAttribute
@end
static void libraryAirBytes(NBLibrary *library,const void *bytes,size_t length) {
 const uint8_t *file=(const uint8_t *)bytes;
 library.bytes=file;library.length=length;
 if(length<8 || memcmp(file,"\xca\xfe\xba\xbe",4))return;
 auto word=[&](size_t at) {return ((uint32_t)file[at]<<24)|((uint32_t)file[at+1]<<16)|((uint32_t)file[at+2]<<8)|file[at+3];};
 const uint32_t count=word(4);
 if(count>(length-8)/20)return;
 for(uint32_t i=0;i<count;i++) {
  const size_t at=8+20*(size_t)i;if(at>length || length-at<20)return;
  if(word(at)!=0x01000017)continue;
  const size_t offset=word(at+8),size=word(at+12);
  if(offset>length || size>length-offset)return;
  library.bytes=file+offset;library.length=size;return;
 }
}
@implementation NBFunction
- (NSArray *)stageInputAttributes {
 if(!_handle)return nil;
 int32_t count=nmb_function_attribute_count(_handle);if(count<=0)return nil;
 NSMutableArray *attributes=[NSMutableArray arrayWithCapacity:count];
 for(int32_t i=0;i<count;i++) {
  char name[1024];uint64_t facts[5]={};
  size_t length=nmb_function_attribute_at(_handle,(uint32_t)i,name,sizeof name,facts);
  if(!length || length>sizeof name)return nil;
  NBFunctionAttribute *a=[NBFunctionAttribute new];a.name=@(name);a.attributeIndex=facts[0];a.attributeType=(MTLDataType)facts[1];
  a.active=facts[2];a.patchData=facts[3];a.patchControlPointData=facts[4];[attributes addObject:a];
 }
 return attributes;
}
- (NSArray *)vertexAttributes {return self.functionType==MTLFunctionTypeVertex?[self stageInputAttributes]:nil;}
- (NSDictionary<NSString *,MTLFunctionConstant *> *)functionConstantsDictionary {
 NSMutableDictionary *result=[NSMutableDictionary dictionary];
 if(!_handle)return result;
 for(uint32_t i=0,n=nmb_function_constant_count(_handle);i<n;i++) {
  const size_t size=nmb_function_constant_name_size(_handle,i);if(!size)return nil;
  std::vector<char> name(size);uint64_t index=0,type=0;bool required=false;
  if(!nmb_function_constant_at(_handle,i,name.data(),name.size(),&index,&type,&required))return nil;
  NBFunctionConstant *c=[NBFunctionConstant new];c.name=@(name.data());c.index=index;c.type=(MTLDataType)type;c.required=required;
  result[c.name]=c;
 }
 return result;
}
- (void)dealloc {DetailSpan timing(8,(uintptr_t)_handle);if(_handle)nmb_function_release(_handle);}
- (MTLFunctionOptions)options {return _handle?(MTLFunctionOptions)nmb_function_options(_handle):MTLFunctionOptionNone;}
// _MTLFunction's bitCodeHash (32 bytes), read by the stitched-library path (createStitchingScriptHash): a digest naming this function
// object, its name and a serial no other function in the process has.
- (const void *)bitCodeHash {
 @synchronized(self) {
  if(!_bitCodeHashData) {
   static std::atomic<uint64_t> serial;
   NSData *text=[[NSString stringWithFormat:@"%@#%llu",_name,(unsigned long long)++serial] dataUsingEncoding:NSUTF8StringEncoding];
   NSMutableData *digest=[NSMutableData dataWithLength:CC_SHA256_DIGEST_LENGTH];
   CC_SHA256(text.bytes,(CC_LONG)text.length,(unsigned char *)digest.mutableBytes);
   _bitCodeHashData=digest;
  }
  return _bitCodeHashData.bytes;
 }
}
- (MTLPatchType)patchType {return _handle?(MTLPatchType)nmb_function_patch_type(_handle):MTLPatchTypeNone;}
- (NSInteger)patchControlPointCount {return _handle?(NSInteger)nmb_function_patch_control_point_count(_handle):0;}
@end
// The target's own accessors of MTLFunctionConstantValues (as the offline frontend reads them); their ABI is checked before any call.
@interface MTLFunctionConstantValues (NBOriginalConstantAccess)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end
@protocol NBOriginalConstantValue
- (NSUInteger)dataType;
- (void *)data;
- (NSUInteger)index;
- (NSString *)name;
@end
static bool methodABI(id object,SEL selector,const char *encoding) {
 Method method=class_getInstanceMethod(object_getClass(object),selector);
 return method && !strcmp(method_getTypeEncoding(method),encoding);
}
// Packed bytes of scalar and vector function constants.
static uint64_t constantBytes(uint64_t type) {
 switch(type) {
  case 3:case 29:case 33:return 4;
  case 4:case 30:case 34:return 8;
  case 5:case 31:case 35:return 12;
  case 6:case 32:case 36:return 16;
  case 16:case 37:case 41:case 121:return 2;
  case 17:case 38:case 42:case 122:return 4;
  case 18:case 39:case 43:case 123:return 6;
  case 19:case 40:case 44:case 124:return 8;
  case 45:case 49:case 53:return 1;
  case 46:case 50:case 54:return 2;
  case 47:case 51:case 55:return 3;
  case 48:case 52:case 56:return 4;
  case 81:case 85:return 8;
  case 82:case 86:return 16;
  case 83:case 87:return 24;
  case 84:case 88:return 32;
  default:return 0;
 }
}
static std::string quartzCoreCallers();
// A Core Image kernel library (metallib file_type 1: ci_stdlib, ci_filters, ci_raw, ci_stdlib_h) lists its kernels as TYPE 5 entries over
// one shared module. Metal names none of them (functionNames is empty) yet answers newFunctionWithName: and
// newFunctionWithName:constantValues:error: with a function of functionType 4 (Apple's Metal on macOS 26.5.1 with its own ci_stdlib.metallib:
// _add, _srcOver). Core Image's DAG path takes its precompiled kernels so (CI::MetalDAGHelper::get_precompiled_kernel) and stitches them;
// without them create_metal_dag ended in a null program and iconservicesagent crashed in create_program_and_arguments. Such a function has
// no runtime handle: it is stitched from its bitcode (functionBitcode) and refused as a pipeline's own function.
static NBFunction *ciKernelFunction(NBLibrary *library,NSString *name);
static bool forEachLibraryEntry(NBLibrary *library,const std::function<bool(const std::string &,int)> &visit);
static NSError *functionLookupError(NBLibrary *library, NSString *name, NSString *detail) {
 const char *wanted = name.UTF8String;
 bool found = false;
 // Core Image can search several libraries for the same kernel. Keep a missing
 // function distinguishable from a failure to specialize a function that exists.
 if(wanted && forEachLibraryEntry(library,[&](const std::string &entry,int) {
  found = entry == wanted;
  return !found;
 }) && !found) {
  return [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound
                         userInfo:@{NSLocalizedDescriptionKey:detail}];
 }
 return nbError(detail);
}
@implementation NBLibrary
- (void)dealloc {DetailSpan timing(9,(uintptr_t)_handle);nmb_library_release(_handle);}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {
 return [self nb_newFunctionWithName:name constantValues:values zeroRest:NO error:error];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values
                       pipelineLibrary:(id)pipelineLibrary error:(NSError **)error {
 (void)pipelineLibrary;
 return [self nb_newFunctionWithName:name constantValues:values zeroRest:NO error:error];
}
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values
            pipelineLibrary:(id)pipelineLibrary completionHandler:(void (^)(id<MTLFunction>,NSError *))handler {
 (void)pipelineLibrary;
 NSString *nameSnap=[name copy];
 MTLFunctionConstantValues *valuesSnap=[values copy];
 void (^cb)(id<MTLFunction>,NSError *)=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;id<MTLFunction> function=[self newFunctionWithName:nameSnap constantValues:valuesSnap error:&error];
  if(cb)cb(function,error);
 });
}
// zeroRest: every constant the function declares that values leaves out is zero (nmb_function_new_specialized_zero_rest); only for the
// retry of a pipeline the runtime refused because such a constant had no value.
- (id<MTLFunction>)nb_newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values zeroRest:(BOOL)zeroRest
                                    error:(NSError **)error {
 if(NBFunction *kernel=ciKernelFunction(self,name)){if(error)*error=nil;return (id<MTLFunction>)kernel;}
 if(!values)values=[MTLFunctionConstantValues new];
 if(!name || !values || !methodABI(values,@selector(newIndexedConstantArray),"@16@0:8") || !methodABI(values,@selector(newNamedConstantArray),"@16@0:8")) {
  if(error)*error=nbError(@"unqualified function constant values");return nil;
 }
 MTLFunctionConstantValues *snapshot=[values copy];
 NSArray *indexed=[snapshot newIndexedConstantArray],*named=[snapshot newNamedConstantArray];
 std::vector<NmbConstant> constants;
 for(unsigned group=0;group<2;group++)for(id value in (group?named:indexed)) {
  if(!methodABI(value,@selector(dataType),"Q16@0:8") || !methodABI(value,@selector(data),"^v16@0:8") ||
     !methodABI(value,group?@selector(name):@selector(index),group?"@16@0:8":"Q16@0:8")) {
   if(error)*error=nbError(@"unqualified constant value ABI");return nil;
  }
  id<NBOriginalConstantValue> v=value;
  const uint64_t bytes=constantBytes(v.dataType);
  if(!bytes || !v.data){if(error)*error=nbError([NSString stringWithFormat:@"constant type %lu is not qualified",(unsigned long)v.dataType]);return nil;}
  constants.push_back({v.dataType,group?0:v.index,group?v.name.UTF8String:nullptr,v.data,bytes});
 }
 std::string text;
 for(const NmbConstant &c:constants) {
  char head[32];if(!c.name)snprintf(head,sizeof head,"#%llu",(unsigned long long)c.index);
  text+=text.empty()?"":" ";text+=c.name?c.name:head;snprintf(head,sizeof head,":%llu:",(unsigned long long)c.type);text+=head;
  for(uint64_t i=0;i<c.length;i++){snprintf(head,sizeof head,"%02x",((const uint8_t *)c.bytes)[i]);text+=head;}
 }
 const uint64_t functionBegan=nowUs();
 NmbFunction *handle=(zeroRest?nmb_function_new_specialized_zero_rest:nmb_function_new_specialized)(_handle,name.UTF8String,constants.data(),
     (uint32_t)constants.size());gTimeFunction.add(functionBegan);
 // One S line per specialization (int-155: every QuartzCore pipeline was made on its draw, and a refused generic function would leave its
 // generic pipeline unmade without a word): the function, its constants, the time, the refusal and QuartzCore's callers.
 if(!gJournalPath.empty()) {
  char head[96];snprintf(head,sizeof head,"S t=%llu us=%llu ok=%d name=",(unsigned long long)((functionBegan-gJournalBegan)/1000),
      (unsigned long long)(nowUs()-functionBegan),handle?1:0);
  journal(head+std::string(name.UTF8String?:"?")+" k="+text+(handle?std::string():" err="+std::string(lastError().UTF8String?:"?"))+" | "+quartzCoreCallers());
 }
 if(!handle){
  NSString *err=lastError();
  if(!err || [err rangeOfString:@"EntryNotFound"].location==NSNotFound)
   noteProblem([NSString stringWithFormat:@"specialized function %@: %@",name,err]);
  if(error)*error=functionLookupError(self,name,[NSString stringWithFormat:@"specialized function: %@",err]);
  return nil;
 }
 NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.sourceName=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);
 function.constantsText=text;function.library=self;function.constantValues=snapshot;if(error)*error=nil;return (id<MTLFunction>)function;
}
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values completionHandler:(void (^)(id<MTLFunction>,NSError *))handler {
 NSString *nameSnap=[name copy];
 MTLFunctionConstantValues *valuesSnap=[values copy];
 void (^cb)(id<MTLFunction>,NSError *)=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;id<MTLFunction> function=[self newFunctionWithName:nameSnap constantValues:valuesSnap error:&error];
  if(cb)cb(function,error);
 });
}
- (MTLLibraryType)type {return (MTLLibraryType)nmb_library_type(_handle);}
- (NSString *)installName {
 char buf[4096];const size_t n=nmb_library_install_name(_handle,buf,sizeof buf);
 return n?[NSString stringWithUTF8String:buf]:nil;
}
// A specialized name is the exported link symbol; sourceName keeps library lookup exact.
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d error:(NSError **)error {
 if(!d || !d.name){if(error)*error=nbError(@"a function name is required");return nil;}
 if(!d.constantValues && !d.options && !d.specializedName) {
  if(NBFunction *kernel=ciKernelFunction(self,d.name)){if(error)*error=nil;return (id<MTLFunction>)kernel;}
 }
 MTLFunctionConstantValues *snapshot=nil;NSArray *indexed=nil,*named=nil;
 std::vector<NmbConstant> constants;std::string text;
 if(d.constantValues) {
  if(!methodABI(d.constantValues,@selector(newIndexedConstantArray),"@16@0:8") ||
     !methodABI(d.constantValues,@selector(newNamedConstantArray),"@16@0:8")) {
   if(error)*error=nbError(@"unqualified function constant values");return nil;
  }
  snapshot=[d.constantValues copy];
  indexed=[snapshot newIndexedConstantArray];named=[snapshot newNamedConstantArray];
  for(unsigned group=0;group<2;group++)for(id value in (group?named:indexed)) {
   if(!methodABI(value,@selector(dataType),"Q16@0:8") || !methodABI(value,@selector(data),"^v16@0:8") ||
      !methodABI(value,group?@selector(name):@selector(index),group?"@16@0:8":"Q16@0:8")) {
    if(error)*error=nbError(@"unqualified constant value ABI");return nil;
   }
   id<NBOriginalConstantValue> v=value;
   const uint64_t bytes=constantBytes(v.dataType);
   if(!bytes || !v.data){if(error)*error=nbError([NSString stringWithFormat:@"constant type %lu is not qualified",(unsigned long)v.dataType]);return nil;}
   constants.push_back({v.dataType,group?0:v.index,group?v.name.UTF8String:nullptr,v.data,bytes});
  }
  for(const NmbConstant &c:constants) {
   char head[32];if(!c.name)snprintf(head,sizeof head,"#%llu",(unsigned long long)c.index);
   text+=text.empty()?"":" ";text+=c.name?c.name:head;snprintf(head,sizeof head,":%llu:",(unsigned long long)c.type);text+=head;
   for(uint64_t i=0;i<c.length;i++){snprintf(head,sizeof head,"%02x",((const uint8_t *)c.bytes)[i]);text+=head;}
  }
 }
 const uint64_t functionBegan=nowUs();
 NmbFunction *handle=nmb_function_new_with_descriptor(_handle,d.name.UTF8String,
     d.specializedName?d.specializedName.UTF8String:nullptr,constants.data(),(uint32_t)constants.size(),
     d.constantValues!=nil,(uint64_t)d.options);
 gTimeFunction.add(functionBegan);
 if(!handle) {
  if(error)*error=functionLookupError(self,d.name,[NSString stringWithFormat:@"function %@: %@",d.name,lastError()]);
  return nil;
 }
 NBFunction *function=[NBFunction new];function.handle=handle;function.name=d.specializedName?:d.name;function.sourceName=d.name;
 function.functionType=(MTLFunctionType)nmb_function_type(handle);function.constantsText=text;
 function.library=self;function.constantValues=snapshot;
 if(error)*error=nil;return (id<MTLFunction>)function;
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d completionHandler:(void (^)(id<MTLFunction>,NSError *))handler {
 MTLFunctionDescriptor *snap=[d respondsToSelector:@selector(copyWithZone:)]?[d copy]:d;
 void (^cb)(id<MTLFunction>,NSError *)=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;id<MTLFunction> function=[self newFunctionWithDescriptor:snap error:&error];
  if(cb)cb(function,error);
 });
}
- (NSArray<NSString *> *)functionNames {
 NSMutableArray *names=[NSMutableArray array];
 for(uint32_t i=0,n=nmb_library_function_count(_handle);i<n;i++) {
  char name[256];nmb_library_function_name(_handle,i,name,sizeof name);[names addObject:[NSString stringWithUTF8String:name]];
 }
 return names;
}
- (NSArray<NSString *> *)nb_primeFunctionNames {
 NSMutableArray<NSString *> *names=[NSMutableArray array];
 if(!forEachLibraryEntry(self,[&](const std::string &entry,int type) {
  if((type==0 || type==2) && !entry.empty())[names addObject:@(entry.c_str())];
  return true;
 }))return self.functionNames;
 return names;
}
// _MTLLibrary's externFunctionNames: the entries of external linkage (TYPE 5), an empty array for a library without any. iPadOS 27's Core
// Image collects the precompiled kernels' names so (DAGPrecompiledKernels: [CIKernelLibrary externFunctionNames] of ci_stdlib and
// ci_filters) and links a kernel into its DAG only when its name is there or in a stitchable library; without the answer (nil, an unknown
// selector) create_metal_dag gave a null program and iconservicesagent crashed in create_program_and_arguments. Apple's Metal on macOS
// 26.5.1 answers 228 names for its ci_stdlib and 612 for ci_filters, none for a stitchable library.
- (NSArray<NSString *> *)externFunctionNames {
 NSMutableArray<NSString *> *names=[NSMutableArray array];
 forEachLibraryEntry(self,[&](const std::string &entry,int type) {
  if(type==5 && !entry.empty())if(NSString *name=@(entry.c_str()))[names addObject:name];
  return true;
 });
 return names;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name {
 const uint64_t functionBegan=nowUs();
 if(NBFunction *kernel=ciKernelFunction(self,name)){gTimeFunction.add(functionBegan);return (id<MTLFunction>)kernel;}
 NmbFunction *handle=name?nmb_function_new(_handle,name.UTF8String):nullptr;gTimeFunction.add(functionBegan);
 if(!handle) {
  static std::atomic<int> told{0};
  if(told.fetch_add(1)<64)NBLOG(@"native-metal: function %@ refused: %@",name,lastError());
  return nil;
 }
 NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.sourceName=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);
 function.library=self;return (id<MTLFunction>)function;
}
// Shader priming (PrimeShaders.h): the function with each of its function constants set to zero, or nil.
- (id<MTLFunction>)nb_newFunctionWithZeroConstants:(NSString *)name {
 NmbFunction *handle=name?nmb_function_new_zero_constants(_handle,name.UTF8String):nullptr;
 if(!handle)return nil;
 NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.sourceName=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);
 function.library=self;
 return (id<MTLFunction>)function;
}
@end
// A function's wrapped bitcode in its library's metallib: the function list's entry NAMEd as the function, MDSZ bytes at OFFT's bitcode
// offset into the bitcode section (header: function list at 24, bitcode section offset and size at 72 and 80; tags a fourcc, a u16
// length and the bytes, up to ENDT).
static NSData *functionBitcode(NBFunction *function) {
 NBLibrary *library=function.library;const uint8_t *file=library.bytes;const size_t length=library.length;
 const char *wanted=(function.sourceName?:function.name).UTF8String;
 if(!file || !wanted || length<88 || memcmp(file,"MTLB",4))return nil;
 uint64_t listAt,bitcodeAt,bitcodeSize;memcpy(&listAt,file+24,8);memcpy(&bitcodeAt,file+72,8);memcpy(&bitcodeSize,file+80,8);
 if(listAt>length-4 || bitcodeAt>length || bitcodeSize>length-bitcodeAt)return nil;
 uint32_t count;memcpy(&count,file+listAt,4);
 size_t at=listAt+4;
 for(uint32_t i=0;i<count;i++) {
  uint32_t size;if(at>length-4)return nil;memcpy(&size,file+at,4);
  if(size<8 || size>length-at)return nil;
  const size_t end=at+size;
  std::string name;uint64_t bytes=0,offset=0;bool sized=false,placed=false;
  for(size_t t=at+4;t+4<=end && memcmp(file+t,"ENDT",4);) {
   if(t+6>end)return nil;
   uint16_t n;memcpy(&n,file+t+4,2);const uint8_t *v=file+t+6;
   if(n>end-(t+6))return nil;
   if(!memcmp(file+t,"NAME",4))name.assign((const char *)v,strnlen((const char *)v,n));
   else if(!memcmp(file+t,"MDSZ",4) && n>=8){memcpy(&bytes,v,8);sized=true;}
   else if(!memcmp(file+t,"OFFT",4) && n>=24){memcpy(&offset,v+16,8);placed=true;}
   t+=6+n;
  }
  if(name==wanted) {
   if(!sized || !placed || offset>bitcodeSize || bytes>bitcodeSize-offset)return nil;
   return [NSData dataWithBytes:file+bitcodeAt+offset length:(NSUInteger)bytes];
  }
  at=end;
 }
 return nil;
}
// Each entry of a metallib's function list, in file order, as its name and TYPE (-1: none); false for a list that is not well formed.
static bool forEachLibraryEntry(NBLibrary *library,const std::function<bool(const std::string &,int)> &visit) {
 const uint8_t *file=library.bytes;const size_t length=library.length;
 if(!file || length<88 || memcmp(file,"MTLB",4))return false;
 uint64_t listAt;memcpy(&listAt,file+24,8);
 if(listAt>length-4)return false;
 uint32_t count;memcpy(&count,file+listAt,4);
 size_t at=listAt+4;
 for(uint32_t i=0;i<count;i++) {
  uint32_t size;if(at>length-4)return false;memcpy(&size,file+at,4);
  if(size<8 || size>length-at)return false;
  const size_t end=at+size;
  std::string entry;int type=-1;
  for(size_t t=at+4;t+4<=end && memcmp(file+t,"ENDT",4);) {
   if(t+6>end)return false;
   uint16_t n;memcpy(&n,file+t+4,2);const uint8_t *v=file+t+6;
   if(n>end-(t+6))return false;
   if(!memcmp(file+t,"NAME",4))entry.assign((const char *)v,strnlen((const char *)v,n));
   else if(!memcmp(file+t,"TYPE",4) && n>=1)type=v[0];
   t+=6+n;
  }
  if(!visit(entry,type))return true;
  at=end;
 }
 return true;
}
static NBFunction *ciKernelFunction(NBLibrary *library,NSString *name) {
 const uint8_t *file=library.bytes;const char *wanted=name.UTF8String;
 if(!file || !wanted || library.length<88 || file[10]!=1)return nil;
 NBFunction *found=nil;
 forEachLibraryEntry(library,[&](const std::string &entry,int type) {
  if(entry!=wanted)return true;
  if(type==5) {
   found=[NBFunction new];found.name=name;found.sourceName=name;found.functionType=(MTLFunctionType)4;found.library=library;
  }
  return false;
 });
 return found;
}
static bool linkedHandles(NSArray<id<MTLFunction>> *functions,std::vector<NmbFunction *> &out);
static bool fillRateMapDescriptor(MTLRasterizationRateMapDescriptor *d,NmbRateMapDescriptor &out,std::vector<NmbRateMapLayer> &layers) {
 if(!d)return false;
 out={};layers.clear();
 out.screen_width=(uint32_t)d.screenSize.width;
 out.screen_height=(uint32_t)d.screenSize.height;
 out.label=d.label?d.label.UTF8String:nullptr;
 if([d respondsToSelector:sel_registerName("mutability")])
  out.mutability=((NSUInteger (*)(id,SEL))objc_msgSend)(d,sel_registerName("mutability"));
 const NSUInteger count=d.layerCount;
 layers.reserve(count);
 for(NSUInteger i=0;i<count;i++) {
  MTLRasterizationRateLayerDescriptor *layer=[d layerAtIndex:i];
  if(!layer)return false;
  const MTLSize sc=layer.sampleCount;
  layers.push_back({layer.horizontalSampleStorage,sc.width,layer.verticalSampleStorage,sc.height});
 }
 out.layers=layers.empty()?nullptr:layers.data();
 out.layer_count=layers.size();
 return true;
}
@implementation NBDynamicLibrary
- (void)dealloc {if(_handle)nmb_dynamic_library_release(_handle);}
- (NSString *)installName {
 char buf[4096];const size_t n=nmb_dynamic_library_install_name(_handle,buf,sizeof buf);
 return n?[NSString stringWithUTF8String:buf]:@"";
}
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
 if(!url.isFileURL) {
  if(error)*error=[NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile
                                  userInfo:@{NSLocalizedDescriptionKey:@"a file URL is required"}];
  return NO;
 }
 if(!nmb_dynamic_library_serialize(_handle,url.fileSystemRepresentation)) {
  if(error)*error=[NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile
                                  userInfo:@{NSLocalizedDescriptionKey:lastError()}];
  return NO;
 }
 if(error)*error=nil;return YES;
}
@end
@implementation NBFunctionHandle
- (void)dealloc {if(_handle)nmb_function_handle_release(_handle);}
- (NSString *)name {
 char buf[1024];const size_t n=nmb_function_handle_name(_handle,buf,sizeof buf);
 return n?[NSString stringWithUTF8String:buf]:@"";
}
- (MTLResourceID)gpuResourceID {MTLResourceID r={};return r;}
- (BOOL)isEqual:(id)other {
 if(self==other)return YES;
 if(![other isKindOfClass:[NBFunctionHandle class]])return NO;
 return nmb_function_handle_equal(_handle,[(NBFunctionHandle *)other handle]);
}
- (NSUInteger)hash {return [self.name hash];}
@end
@implementation NBVisibleFunctionTable
- (void)dealloc {if(_handle)nmb_vft_release(_handle);}
- (MTLResourceID)gpuResourceID {uint64_t v[2]={};nmb_vft_info(_handle,v);MTLResourceID r;r._impl=v[0];return r;}
- (NSUInteger)allocatedSize {uint64_t v[2]={};nmb_vft_info(_handle,v);return (NSUInteger)v[1];}
- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index {
 if(function && ![(id)function isKindOfClass:[NBFunctionHandle class]]){NBLOG(@"native-metal: VFT setFunction: foreign handle");return;}
 if(!nmb_vft_set_function(_handle,function?[(NBFunctionHandle *)function handle]:nullptr,(uint32_t)index))
  NBLOG(@"native-metal: VFT setFunction: %@",lastError());
}
- (void)setFunctions:(const id<MTLFunctionHandle> __unsafe_unretained [])functions withRange:(NSRange)range {
 if(!range.length || !functions)return;
 std::vector<const NmbFunctionHandle *> handles(range.length,nullptr);
 for(NSUInteger k=0;k<range.length;k++) {
  id f=functions[k];
  if(f && ![f isKindOfClass:[NBFunctionHandle class]]){NBLOG(@"native-metal: VFT setFunctions: foreign handle");return;}
  handles[k]=f?[(NBFunctionHandle *)f handle]:nullptr;
 }
 if(!nmb_vft_set_functions(_handle,handles.data(),handles.size(),(uint32_t)range.location))
  NBLOG(@"native-metal: VFT setFunctions: %@",lastError());
}
- (MTLStorageMode)storageMode {return MTLStorageModePrivate;}
- (MTLCPUCacheMode)cpuCacheMode {return MTLCPUCacheModeDefaultCache;}
- (MTLHazardTrackingMode)hazardTrackingMode {return MTLHazardTrackingModeTracked;}
- (MTLResourceOptions)resourceOptions {return MTLResourceStorageModePrivate|MTLResourceHazardTrackingModeTracked;}
- (id<MTLHeap>)heap {return nil;}
- (NSUInteger)heapOffset {return 0;}
- (BOOL)isAliasable {return NO;}
- (void)makeAliasable {}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {(void)state;return MTLPurgeableStateNonVolatile;}
- (uint64_t)protectionOptions {return 0;}
@end
@implementation NBRasterizationRateMap
- (void)dealloc {if(_handle)nmb_rate_map_release(_handle);}
- (MTLSize)screenSize {uint64_t v[9]={};nmb_rate_map_info(_handle,v);return MTLSizeMake(v[0],v[1],v[2]);}
- (MTLSize)physicalGranularity {uint64_t v[9]={};nmb_rate_map_info(_handle,v);return MTLSizeMake(v[3],v[4],v[5]);}
- (NSUInteger)layerCount {uint64_t v[9]={};nmb_rate_map_info(_handle,v);return (NSUInteger)v[6];}
- (MTLSizeAndAlign)parameterBufferSizeAndAlign {uint64_t v[9]={};nmb_rate_map_info(_handle,v);return MTLSizeAndAlign{(NSUInteger)v[7],(NSUInteger)v[8]};}
- (MTLSize)physicalSizeForLayer:(NSUInteger)layerIndex {uint64_t v[3]={};nmb_rate_map_physical_size(_handle,layerIndex,v);return MTLSizeMake(v[0],v[1],v[2]);}
- (MTLCoordinate2D)mapScreenToPhysicalCoordinates:(MTLCoordinate2D)c forLayer:(NSUInteger)layerIndex {
 float out[2]={};nmb_rate_map_screen_to_physical(_handle,c.x,c.y,layerIndex,out);return MTLCoordinate2DMake(out[0],out[1]);
}
- (MTLCoordinate2D)mapPhysicalToScreenCoordinates:(MTLCoordinate2D)c forLayer:(NSUInteger)layerIndex {
 float out[2]={};nmb_rate_map_physical_to_screen(_handle,c.x,c.y,layerIndex,out);return MTLCoordinate2DMake(out[0],out[1]);
}
- (void)copyParameterDataToBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset {
 if(![(id)buffer isKindOfClass:[NBBuffer class]]){NBLOG(@"native-metal: rate map copyParameterDataToBuffer: foreign buffer");return;}
 if(!nmb_rate_map_copy_parameters(_handle,[(NBBuffer *)buffer handle],offset))
  NBLOG(@"native-metal: rate map copyParameterDataToBuffer: %@",lastError());
}
- (void)resetUsingDescriptor:(MTLRasterizationRateMapDescriptor *)d {
 NmbRateMapDescriptor desc={};std::vector<NmbRateMapLayer> layers;
 if(!fillRateMapDescriptor(d,desc,layers))return;
 if(!nmb_rate_map_reset(_handle,&desc))NBLOG(@"native-metal: rate map reset: %@",lastError());
 else self.label=d.label;
}
@end
@interface NBComputePipeline : NBObject
@property(nonatomic) NmbComputePipeline *handle;
@end
@implementation NBComputePipeline
- (void)dealloc {DetailSpan timing(10,(uintptr_t)_handle);nmb_compute_pipeline_release(_handle);}
- (NSUInteger)maxTotalThreadsPerThreadgroup {return nmb_compute_pipeline_max_threads(_handle);}
- (NSUInteger)threadExecutionWidth {return nmb_compute_pipeline_execution_width(_handle);}
- (NSUInteger)staticThreadgroupMemoryLength {return nmb_compute_pipeline_static_threadgroup_memory(_handle);}
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dimensions {
 const std::array<uint64_t,3> d={dimensions.width,dimensions.height,dimensions.depth};
 return nmb_compute_pipeline_imageblock_memory_length(_handle,d.data());
}
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function {
 if(!function || ![(id)function isKindOfClass:[NBFunction class]] || ![(NBFunction *)function handle])return nil;
 NmbFunctionHandle *h=nmb_compute_pipeline_function_handle(_handle,[(NBFunction *)function handle]);
 if(!h)return nil;
 NBFunctionHandle *fh=[NBFunctionHandle new];fh.handle=h;fh.functionType=function.functionType;
 return (id<MTLFunctionHandle>)fh;
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)d {
 if(!d)return nil;
 NmbVisibleFunctionTable *h=nmb_compute_pipeline_new_vft(_handle,d.functionCount);
 if(!h){NBLOG(@"native-metal: compute newVisibleFunctionTableWithDescriptor: %@",lastError());return nil;}
 NBVisibleFunctionTable *t=[NBVisibleFunctionTable new];t.handle=h;return (id<MTLVisibleFunctionTable>)t;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray<id<MTLFunction>> *)functions error:(NSError **)error {
 std::vector<NmbFunction *> handles;
 if(!linkedHandles(functions,handles)){if(error)*error=nbError(@"foreign binary function");return nil;}
 NmbComputePipeline *h=nmb_compute_pipeline_add_binary_functions(_handle,handles.data(),handles.size());
 if(!h){if(error)*error=nbError([NSString stringWithFormat:@"add compute binary functions: %@",lastError()]);return nil;}
 NBComputePipeline *state=[NBComputePipeline new];state.handle=h;state.label=self.label;gPipelines++;
 if(error)*error=nil;return (id<MTLComputePipelineState>)state;
}
@end
static NmbRenderPipeline *buildCappedRenderPipeline(id descriptor,MTLPipelineOption options,uint32_t samples);
@interface NBRenderPipeline : NBObject
@property(nonatomic) NmbRenderPipeline *handle;
@property(nonatomic,copy) NSString *dumpInfo;   // NATIVE_METAL_DUMP_CB: its functions, formats and vertex layout
@property(nonatomic) uint32_t stateFormat;   // its colour 0 pixel format (the DF rows)
@property(nonatomic) uint32_t rasterSamples; // actual sample count of self.handle
@property(nonatomic,copy) NSString *traceInfo;   // client processes: functions, GL IR, colour 0 mask/blend, vertex layout (bd# lines)
@property(nonatomic) std::array<uint32_t,31> traceStrides;   // its vertex layouts' strides, buffers 0-30
// Its vertex function is one of Apple's OpenGL ES front end (made by newFunctionWithGLESIR:: GL IR or an ES1 state program), whose
// position the translator stores in OpenGL's clip volume (`z' = (z + w) / 2`, metal2vulkan lower::stage_io::gl_clip_z): an encoder
// gives the viewport the depth range [2n - f, f] for Metal's [n, f] while it is bound (NBRenderEncoder -sendViewport:).
@property(nonatomic) BOOL glClip;
- (void)configureCappedMsaa:(uint32_t)cap options:(MTLPipelineOption)options descriptor:(id)descriptor;
- (NmbRenderPipeline *)handleForSampleCount:(uint32_t)samples;
@end
@implementation NBRenderPipeline {
 std::mutex _variantLock;
 std::atomic<NmbRenderPipeline *> _cappedHandle;
 uint32_t _cappedSamples;
 BOOL _cappedAttempted;
 MTLPipelineOption _sourceOptions;
 id _sourceDescriptor;
}
- (void)configureCappedMsaa:(uint32_t)cap options:(MTLPipelineOption)options descriptor:(id)descriptor {
 _cappedSamples=cap;
 _sourceOptions=options;
 _sourceDescriptor=[descriptor respondsToSelector:@selector(copyWithZone:)]?[descriptor copy]:descriptor;
}
- (NmbRenderPipeline *)handleForSampleCount:(uint32_t)samples {
 if(!samples || samples==_rasterSamples || samples!=_cappedSamples)return _handle;
 if(NmbRenderPipeline *cached=_cappedHandle.load(std::memory_order_acquire))return cached;
 std::lock_guard<std::mutex> guard(_variantLock);
 if(NmbRenderPipeline *cached=_cappedHandle.load(std::memory_order_relaxed))return cached;
 if(_cappedAttempted || !_sourceDescriptor)return _handle;
 _cappedAttempted=YES;
 NmbRenderPipeline *made=buildCappedRenderPipeline(_sourceDescriptor,_sourceOptions,samples);
 if(made) {
  _cappedHandle.store(made,std::memory_order_release);
  _sourceDescriptor=nil;
  return made;
 }
 return _handle;
}
- (void)dealloc {
 DetailSpan timing(11,(uintptr_t)_handle);
 if(NmbRenderPipeline *capped=_cappedHandle.load(std::memory_order_acquire))nmb_render_pipeline_release(capped);
 nmb_render_pipeline_release(_handle);
}
// The threadgroup size a tile dispatch of this pipeline could use: the device's limit (no tile shaders are offered).
- (NSUInteger)maxTotalThreadsPerThreadgroup {
 uint64_t s[3]={};if(!nmb_device_max_threads_per_threadgroup(gDevice,s))return 0;
 return s[0];
}
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup {uint64_t info[11]={};return nmb_render_pipeline_mesh_info(_handle,info)?(NSUInteger)info[0]:0;}
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup {uint64_t info[11]={};return nmb_render_pipeline_mesh_info(_handle,info)?(NSUInteger)info[1]:0;}
- (NSUInteger)objectThreadExecutionWidth {uint64_t info[11]={};return nmb_render_pipeline_mesh_info(_handle,info)?(NSUInteger)info[2]:0;}
- (NSUInteger)meshThreadExecutionWidth {uint64_t info[11]={};return nmb_render_pipeline_mesh_info(_handle,info)?(NSUInteger)info[3]:0;}
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid {uint64_t info[11]={};return nmb_render_pipeline_mesh_info(_handle,info)?(NSUInteger)info[4]:0;}
- (MTLSize)requiredThreadsPerObjectThreadgroup {uint64_t info[11]={};return nmb_render_pipeline_mesh_info(_handle,info)?MTLSizeMake(info[5],info[6],info[7]):MTLSizeMake(0,0,0);}
- (MTLSize)requiredThreadsPerMeshThreadgroup {uint64_t info[11]={};return nmb_render_pipeline_mesh_info(_handle,info)?MTLSizeMake(info[8],info[9],info[10]):MTLSizeMake(0,0,0);}
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage {
 if(!function || ![(id)function isKindOfClass:[NBFunction class]] || ![(NBFunction *)function handle])return nil;
 NmbFunctionHandle *h=nmb_render_pipeline_function_handle(_handle,[(NBFunction *)function handle],(uint64_t)stage);
 if(!h)return nil;
 NBFunctionHandle *fh=[NBFunctionHandle new];fh.handle=h;fh.functionType=function.functionType;
 return (id<MTLFunctionHandle>)fh;
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)d stage:(MTLRenderStages)stage {
 if(!d)return nil;
 NmbVisibleFunctionTable *h=nmb_render_pipeline_new_vft(_handle,d.functionCount,(uint64_t)stage);
 if(!h){NBLOG(@"native-metal: render newVisibleFunctionTableWithDescriptor: %@",lastError());return nil;}
 NBVisibleFunctionTable *t=[NBVisibleFunctionTable new];t.handle=h;return (id<MTLVisibleFunctionTable>)t;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithAdditionalBinaryFunctions:(MTLRenderPipelineFunctionsDescriptor *)d error:(NSError **)error {
 if(!d){if(error)*error=nbError(@"nil additional binary functions descriptor");return nil;}
 std::vector<NmbFunction *> v,f,t;
 if(!linkedHandles(d.vertexAdditionalBinaryFunctions,v) || !linkedHandles(d.fragmentAdditionalBinaryFunctions,f) ||
    !linkedHandles(d.tileAdditionalBinaryFunctions,t)) {
  if(error)*error=nbError(@"foreign binary function");return nil;
 }
 NmbRenderPipeline *h=nmb_render_pipeline_add_binary_functions(_handle,v.data(),v.size(),f.data(),f.size(),t.data(),t.size());
 if(!h){if(error)*error=nbError([NSString stringWithFormat:@"add render binary functions: %@",lastError()]);return nil;}
 NBRenderPipeline *state=[NBRenderPipeline new];state.handle=h;state.label=self.label;state.stateFormat=self.stateFormat;
 state.rasterSamples=self.rasterSamples;
 if(self->_cappedSamples) {
  NmbRenderPipeline *baseCapped=[self handleForSampleCount:self->_cappedSamples];
  if(baseCapped && baseCapped!=self->_handle) {
   if(NmbRenderPipeline *cappedAdded=nmb_render_pipeline_add_binary_functions(baseCapped,v.data(),v.size(),f.data(),f.size(),t.data(),t.size())) {
    state->_cappedSamples=self->_cappedSamples;
    state->_cappedAttempted=YES;
    state->_cappedHandle.store(cappedAdded,std::memory_order_release);
   }
  }
 }
 state.glClip=self.glClip;state.traceInfo=self.traceInfo;state.traceStrides=self.traceStrides;state.dumpInfo=self.dumpInfo;
 gPipelines++;if(error)*error=nil;return (id<MTLRenderPipelineState>)state;
}
@end
@interface NBSampler : NBObject
@property(nonatomic) NmbSampler *handle;
@property(nonatomic) NmbSamplerDescriptor descriptor;   // what made it, for a binding that replaces its LOD clamps
@end
@implementation NBSampler {
 NSMutableDictionary<NSString *,NBSampler *> *_clamped;
}
- (void)dealloc {DetailSpan timing(12,(uintptr_t)_handle);nmb_sampler_release(_handle);}
- (NSUInteger)pixelFormat {return MTLPixelFormatInvalid;}   // SPI: a sampler built from a plain descriptor names no format
// This sampler with its LOD clamps replaced (a binding's lodMinClamp:lodMaxClamp:, which GFXBench's Car Chase uses): made once per pair
// and kept, at most 64 pairs (a caller that varies them every draw starts over rather than growing without bound).
- (NBSampler *)withLodMin:(float)lodMin max:(float)lodMax {
 if(lodMin==_descriptor.lod_min && lodMax==_descriptor.lod_max)return self;
 NSString *key=[NSString stringWithFormat:@"%a %a",lodMin,lodMax];
 @synchronized(self) {
  if(!_clamped || _clamped.count>=64)_clamped=[NSMutableDictionary dictionary];
  if(NBSampler *found=_clamped[key])return found;
  NmbSamplerDescriptor d=_descriptor;d.lod_min=lodMin;d.lod_max=lodMax;
  NmbSampler *handle=nmb_sampler_new(gDevice,&d);
  if(!handle){NBLOG(@"native-metal: sampler with LOD clamps refused: %@",lastError());return nil;}
  NBSampler *sampler=[NBSampler new];sampler.handle=handle;sampler.descriptor=d;_clamped[key]=sampler;
  return sampler;
 }
}
@end
@interface NBDepthStencil : NBObject
@property(nonatomic) NmbDepthStencil *handle;
@property(nonatomic,copy) NSString *dumpInfo;   // NATIVE_METAL_DUMP_CB: its depth test and write
@property(nonatomic,copy) NSString *traceInfo;   // client processes: depth and stencil state (bd# lines)
@end
@implementation NBDepthStencil
- (void)dealloc {DetailSpan timing(13,(uintptr_t)_handle);nmb_depth_stencil_release(_handle);}
@end

// ---- events and fences ----
@interface MTLSharedEventHandle (NBOriginalSharedHandle)
- (instancetype)initWithSharedEvent:(id)event;
- (mach_port_t)eventPort;
@end
typedef bool (*NBSyncExportPortFn)(uint64_t,uint64_t,uint32_t *);
typedef bool (*NBSyncImportPortFn)(uint64_t,uint64_t,uint32_t);
static NBSyncExportPortFn nbTurnipSyncExportPort() {
 static NBSyncExportPortFn fn=nullptr;static dispatch_once_t once;
 dispatch_once(&once,^{
  if(!gLoaderPath.empty())if(void *lib=dlopen(gLoaderPath.c_str(),RTLD_NOW|RTLD_NOLOAD))
   fn=(NBSyncExportPortFn)dlsym(lib,"tu_darwin_sync_export_port");
 });
 return fn;
}
static NBSyncImportPortFn nbTurnipSyncImportPort() {
 static NBSyncImportPortFn fn=nullptr;static dispatch_once_t once;
 dispatch_once(&once,^{
  if(!gLoaderPath.empty())if(void *lib=dlopen(gLoaderPath.c_str(),RTLD_NOW|RTLD_NOLOAD))
   fn=(NBSyncImportPortFn)dlsym(lib,"tu_darwin_sync_import_port");
 });
 return fn;
}
@interface NBEvent : NBObject
@property(nonatomic) NmbEvent *handle;
@end
@implementation NBEvent
- (void)dealloc {DetailSpan timing(14,(uintptr_t)_handle);nmb_event_release(_handle);}
@end
@interface NBSharedEvent : NBEvent {
 mach_port_t _exportPort;
}
@end
static void notified(void *context,uint64_t value);
@implementation NBSharedEvent
- (void)dealloc {
 if(_exportPort){mach_port_deallocate(mach_task_self(),_exportPort);_exportPort=0;}
}
- (uint64_t)signaledValue {return nmb_shared_event_value(self.handle);}
- (void)setSignaledValue:(uint64_t)value {nmb_shared_event_set_value(self.handle,value);}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {BOOL result=nmb_shared_event_wait(self.handle,value,milliseconds);return result;}
// The block runs on the listener's dispatch queue (Metal's contract); the bridge's listener thread only forwards it there.
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
 if(!block)return;
 dispatch_queue_t queue=listener.dispatchQueue?:dispatch_get_global_queue(QOS_CLASS_DEFAULT,0);
 NSArray *job=@[self,queue,[block copy]];
 if(!nmb_shared_event_notify(self.handle,value,notified,(__bridge_retained void *)job)) {
  (void)(__bridge_transfer NSArray *)(__bridge void *)job;
  NBLOG(@"native-metal: notifyListener refused: %@",lastError());
 }
}
- (mach_port_t)eventPort {
 if(_exportPort)return _exportPort;
 uint64_t vkDev=0,vkSem=0;
 if(!nmb_shared_event_raw_vk(self.handle,&vkDev,&vkSem))return MACH_PORT_NULL;
 NBSyncExportPortFn exp=nbTurnipSyncExportPort();
 uint32_t port=0;
 if(!exp || !exp(vkDev,vkSem,&port) || !port)return MACH_PORT_NULL;
 _exportPort=(mach_port_t)port;
 return _exportPort;
}
- (uint64_t)labelTraceID {return (uint64_t)(uintptr_t)self.handle;}
- (MTLSharedEventHandle *)newSharedEventHandle {
 Class cls=NSClassFromString(@"MTLSharedEventHandle");
 if(!cls || ![cls instancesRespondToSelector:@selector(initWithSharedEvent:)])return nil;
 if(!MACH_PORT_VALID([self eventPort]))return nil;
 return [[cls alloc] initWithSharedEvent:self];
}
@end
// Apple's MTLSharedEventHandle rejects non-NSXPCCoder archives ("This object may only be encoded by an NSXPCCoder.").
// Swizzle encodeWithCoder:/initWithCoder: so NSXPCCoder still goes untouched to Apple's IMP for cross-process XPC,
// while same-process NSKeyedArchiver/NSKeyedUnarchiver NSSecureCoding round-trips cleanly via initWithSharedEvent:.
@interface NBSharedEventProxy : NSObject
@property(nonatomic) mach_port_t eventPort;
@property(nonatomic,copy) NSString *label;
@property(nonatomic) uint64_t labelTraceID;
@end
@implementation NBSharedEventProxy
@end
@interface NBSharedEventHandleCoding : NSObject
- (mach_port_t)eventPort;
- (NSString *)label;
- (uint64_t)labelTraceID;
- (instancetype)initWithSharedEvent:(id)event;
- (void)nb_encodeWithCoder:(NSCoder *)coder;
- (instancetype)nb_initWithCoder:(NSCoder *)coder __attribute__((objc_method_family(init)));
@end
@implementation NBSharedEventHandleCoding
- (mach_port_t)eventPort {return MACH_PORT_NULL;}
- (NSString *)label {return nil;}
- (uint64_t)labelTraceID {return 0;}
- (instancetype)initWithSharedEvent:(id)event {(void)event;return nil;}
- (void)nb_encodeWithCoder:(NSCoder *)coder {
 Class xpcCls=NSClassFromString(@"NSXPCCoder");
 if(xpcCls && [coder isKindOfClass:xpcCls]) {
  [self nb_encodeWithCoder:coder];
  return;
 }
 const mach_port_t port=[self eventPort];
 [coder encodeInt32:(int32_t)getpid() forKey:@"nb_pid"];
 [coder encodeInt32:(int32_t)port forKey:@"nb_port"];
 uint64_t traceID=0;
 if([self respondsToSelector:@selector(labelTraceID)])traceID=[self labelTraceID];
 [coder encodeInt64:(int64_t)traceID forKey:@"nb_trace_id"];
 NSString *lbl=[self label];
 if(lbl)[coder encodeObject:lbl forKey:@"nb_label"];
}
- (instancetype)nb_initWithCoder:(NSCoder *)coder {
 Class xpcCls=NSClassFromString(@"NSXPCCoder");
 if(xpcCls && [coder isKindOfClass:xpcCls]) {
  self=[self nb_initWithCoder:coder];
  return self;
 }
 const int32_t pid=[coder decodeInt32ForKey:@"nb_pid"];
 const mach_port_t port=(mach_port_t)(uint32_t)[coder decodeInt32ForKey:@"nb_port"];
 const uint64_t traceID=(uint64_t)[coder decodeInt64ForKey:@"nb_trace_id"];
 NSString *lbl=[coder decodeObjectOfClass:[NSString class] forKey:@"nb_label"];
 mach_port_type_t ptype=0;
 if(pid!=getpid() || !MACH_PORT_VALID(port) ||
    mach_port_type(mach_task_self(),port,&ptype)!=KERN_SUCCESS ||
    !(ptype & MACH_PORT_TYPE_SEND)) {
  return nil;
 }
 NBSharedEventProxy *proxy=[NBSharedEventProxy new];
 proxy.eventPort=port;proxy.label=lbl;proxy.labelTraceID=traceID;
 self=[self initWithSharedEvent:proxy];
 return self;
}
@end
static void installSharedEventHandleCoding() {
 static dispatch_once_t once;
 dispatch_once(&once,^{
  Class cls=NSClassFromString(@"MTLSharedEventHandle");
  Class src=[NBSharedEventHandleCoding class];
  if(!cls || ![cls instancesRespondToSelector:@selector(initWithSharedEvent:)])return;
  if(Method orig=class_getInstanceMethod(cls,@selector(encodeWithCoder:)),
            mine=class_getInstanceMethod(src,@selector(nb_encodeWithCoder:)); orig && mine) {
   if(class_addMethod(cls,@selector(nb_encodeWithCoder:),method_getImplementation(mine),method_getTypeEncoding(mine))) {
    if(Method added=class_getInstanceMethod(cls,@selector(nb_encodeWithCoder:)))
     method_exchangeImplementations(orig,added);
   }
  }
  if(Method orig=class_getInstanceMethod(cls,@selector(initWithCoder:)),
            mine=class_getInstanceMethod(src,@selector(nb_initWithCoder:)); orig && mine) {
   if(class_addMethod(cls,@selector(nb_initWithCoder:),method_getImplementation(mine),method_getTypeEncoding(mine))) {
    if(Method added=class_getInstanceMethod(cls,@selector(nb_initWithCoder:)))
     method_exchangeImplementations(orig,added);
   }
  }
 });
}
static void notified(void *context,uint64_t value) {
 NSArray *job=(__bridge_transfer NSArray *)context;
 id<MTLSharedEvent> event=job[0];MTLSharedEventNotificationBlock block=job[2];
 dispatch_async(job[1],^{block(event,value);});
}
@interface NBFence : NBObject
@property(nonatomic) NmbFence *handle;
@end
@implementation NBFence
- (void)dealloc {DetailSpan timing(15,(uintptr_t)_handle);nmb_fence_release(_handle);}
@end

// ---- Metal Tier 2: residency sets (MTLResidencySet) and timestamp counter sample buffers (MTLCounterSampleBuffer) ----
@class NBCommandBuffer;

@interface NBResidencySet : NBObject
- (instancetype)initWithCapacity:(NSUInteger)capacity;
- (uint64_t)generation;
- (NSArray<id<MTLAllocation>> *)committedSnapshot:(uint64_t *)outGeneration;
@end
@implementation NBResidencySet {
 std::mutex _lock;
 NSMutableSet<id> *_staged;
 NSMutableSet<id> *_committed;
 NSArray<id<MTLAllocation>> *_committedArray;
 uint64_t _allocatedSize;
 std::atomic<uint64_t> _generation;
 BOOL _resident;
}
- (instancetype)initWithCapacity:(NSUInteger)capacity {
 if((self=[super init])) {
  _staged=capacity?[NSMutableSet setWithCapacity:capacity]:[NSMutableSet set];
  _committed=[NSMutableSet set];
  _committedArray=@[];
  _allocatedSize=0;
  _generation.store(1,std::memory_order_relaxed);
  _resident=NO;
 }
 return self;
}
- (instancetype)init {return [self initWithCapacity:0];}
- (void)dealloc {
 if(_resident) {
  for(id obj in _committed) {
   if([obj isKindOfClass:[NBObject class]])[(NBObject *)obj purgeHold:NO];
  }
 }
}
- (uint64_t)generation {return _generation.load(std::memory_order_acquire);}
- (uint64_t)allocatedSize {
 std::lock_guard<std::mutex> guard(_lock);
 return _allocatedSize;
}
- (NSUInteger)allocationCount {
 std::lock_guard<std::mutex> guard(_lock);
 return _committed.count;
}
- (NSArray<id<MTLAllocation>> *)allAllocations {
 std::lock_guard<std::mutex> guard(_lock);
 return [_committedArray copy];
}
- (BOOL)containsAllocation:(id<MTLAllocation>)anAllocation {
 if(!anAllocation)return NO;
 std::lock_guard<std::mutex> guard(_lock);
 return [_committed containsObject:anAllocation];
}
- (void)addAllocation:(id<MTLAllocation>)allocation {
 if(!allocation)return;
 std::lock_guard<std::mutex> guard(_lock);
 [_staged addObject:allocation];
}
- (void)addAllocations:(const id<MTLAllocation> __unsafe_unretained [])allocations count:(NSUInteger)count {
 if(!allocations || !count)return;
 std::lock_guard<std::mutex> guard(_lock);
 for(NSUInteger i=0;i<count;i++)if(allocations[i])[_staged addObject:allocations[i]];
}
- (void)removeAllocation:(id<MTLAllocation>)allocation {
 if(!allocation)return;
 std::lock_guard<std::mutex> guard(_lock);
 [_staged removeObject:allocation];
}
- (void)removeAllocations:(const id<MTLAllocation> __unsafe_unretained [])allocations count:(NSUInteger)count {
 if(!allocations || !count)return;
 std::lock_guard<std::mutex> guard(_lock);
 for(NSUInteger i=0;i<count;i++)if(allocations[i])[_staged removeObject:allocations[i]];
}
- (void)removeAllAllocations {
 std::lock_guard<std::mutex> guard(_lock);
 [_staged removeAllObjects];
}
- (void)commit {
 std::lock_guard<std::mutex> guard(_lock);
 if(_resident) {
  for(id obj in _staged) {
   if(![_committed containsObject:obj] && [obj isKindOfClass:[NBObject class]])[(NBObject *)obj purgeHold:YES];
  }
  for(id obj in _committed) {
   if(![_staged containsObject:obj] && [obj isKindOfClass:[NBObject class]])[(NBObject *)obj purgeHold:NO];
  }
 }
 _committed=[_staged mutableCopy];
 _committedArray=[_committed.allObjects copy];
 uint64_t total=0;
 for(id obj in _committedArray) {
  if([obj respondsToSelector:@selector(allocatedSize)])total+=[(id<MTLAllocation>)obj allocatedSize];
  else if([obj respondsToSelector:@selector(currentAllocatedSize)])total+=[(id<MTLHeap>)obj currentAllocatedSize];
 }
 _allocatedSize=total;
 _generation.fetch_add(1,std::memory_order_release);
}
- (void)requestResidency {
 std::lock_guard<std::mutex> guard(_lock);
 if(_resident)return;
 _resident=YES;
 for(id obj in _committed) {
  if([obj isKindOfClass:[NBObject class]])[(NBObject *)obj purgeHold:YES];
 }
}
- (void)endResidency {
 std::lock_guard<std::mutex> guard(_lock);
 if(!_resident)return;
 _resident=NO;
 for(id obj in _committed) {
  if([obj isKindOfClass:[NBObject class]])[(NBObject *)obj purgeHold:NO];
 }
}
- (NSArray<id<MTLAllocation>> *)committedSnapshot:(uint64_t *)outGeneration {
 std::lock_guard<std::mutex> guard(_lock);
 if(outGeneration)*outGeneration=_generation.load(std::memory_order_acquire);
 return _committedArray;
}
@end

@interface NBCounter : NSObject
@property(nonatomic,copy) NSString *name;
@end
@implementation NBCounter
@end

@interface NBTimestampCounterSet : NSObject
@property(nonatomic,copy) NSString *name;
@property(nonatomic,copy) NSArray<id<MTLCounter>> *counters;
@end
@implementation NBTimestampCounterSet
@end

static NBTimestampCounterSet *nbTimestampCounterSet() {
 static NBTimestampCounterSet *set=nil;
 static dispatch_once_t once;
 dispatch_once(&once,^{
  NBCounter *ts=[NBCounter new];
  ts.name=MTLCommonCounterTimestamp;
  set=[NBTimestampCounterSet new];
  set.name=MTLCommonCounterSetTimestamp;
  set.counters=@[(id<MTLCounter>)ts];
 });
 return set;
}

@interface NBCounterSampleBuffer : NBObject
@property(nonatomic,readonly) NSUInteger sampleCount;
@property(nonatomic,readonly) MTLStorageMode storageMode;
- (instancetype)initWithSampleCount:(NSUInteger)count storageMode:(MTLStorageMode)mode label:(NSString *)label;
- (void)addPendingWriter:(NBCommandBuffer *)cb;
- (void)removePendingWriter:(NBCommandBuffer *)cb;
- (void)writeTimestamp:(uint64_t)timestampNs atIndex:(NSUInteger)index;
- (BOOL)copySamplesInRange:(NSRange)range toBytes:(void *)dst;
@end

struct NBSampleRecord {
 NBCounterSampleBuffer *buffer;
 NSUInteger index;
 uint32_t encoderOrdinal;
 uint32_t encoderStartWork;
 uint32_t workBefore;
 uint8_t boundaryKind;   // 0=start, 1=explicit, 2=endOfVertex, 3=startOfFragment, 4=end
};
struct NBResolveRecord {
 NBCounterSampleBuffer *buffer;
 NSRange range;
 NBBuffer *destination;
 NSUInteger destinationOffset;
};
struct NBDeferredEndSample {
 NBCounterSampleBuffer *buffer;
 NSUInteger index;
 uint8_t boundaryKind;   // 2=endOfVertex, 3=startOfFragment, 4=end
};

// ---- command buffers and encoders ----
@interface NBQueue : NBObject {
 NBQueuePriorities::Request _priority;
 std::mutex _residencyLock;
 NSMutableSet<NBResidencySet *> *_residencySets;
@public
 std::atomic<uint64_t> _residencyMutation;
}
@property(nonatomic) NmbQueue *handle;
@property(atomic,strong) dispatch_queue_t completionQueue;   // SPI: where command buffers' handlers run (nil: the runtime's thread)
- (NSArray<NBResidencySet *> *)residencySetsSnapshot:(uint64_t *)outMutation;
@end
// Diagnostic, render server only, while /private/var/ngpu/debug/source-race exists when it starts: each small source a command buffer
// samples (a texture over an IOSurface or over a no-copy buffer, at most 1 MiB of rows) is hashed at commit and again at completion.
// One that changed in between was rewritten by its client while the GPU could read it, which puts two frames' rows into one frame
// (garbled labels, the status bar clock). Logged "native-metal: source-race ...", the first 50 of each kind and every 500th.
static const bool gWatchSources=isRenderServer() && access("/private/var/ngpu/debug/source-race",F_OK)==0;
struct WatchedSource {const uint8_t *bytes;size_t length;uint64_t hash;bool surface;uint32_t width,height,row;};
static std::atomic<uint64_t> gSourcesWatched[2],gSourcesRaced[2];
static uint64_t hashSource(const uint8_t *bytes,size_t length) {
 uint64_t hash=1469598103934665603ull,word;size_t at=0;
 for(;at+8<=length;at+=8){memcpy(&word,bytes+at,8);hash=(hash^word)*1099511628211ull;}
 for(;at<length;at++)hash=(hash^bytes[at])*1099511628211ull;
 return hash;
}
// With the texture log on, the 30 commits after /private/var/ngpu/debug/dump-now is touched (its modification time changes;
// the render server may read it but not remove it) list every texture they use in surf/manifest.txt of this process's temporary
// directory, and write the bytes of each IOSurface of at most 1 MiB once, named by the surface's id, the texture's size and
// pixel format and the surface's own size, rows and format: what the client drew, next to how this process reads it.
static void dumpSurfacesOnce(NSSet *textures,NSSet *owners) {
 static std::atomic<int64_t> seen{0};
 static std::atomic<int> left{0};
 static std::mutex lock;
 static NSMutableSet *written;
 struct stat trigger;
 if(stat("/private/var/ngpu/debug/dump-now",&trigger)!=0)return;
 const int64_t stamp=(int64_t)trigger.st_mtimespec.tv_sec*1000000000+trigger.st_mtimespec.tv_nsec;
 if(seen.exchange(stamp)!=stamp)left=30;
 if(left<=0)return;
 left--;
 std::lock_guard<std::mutex> guard(lock);
 if(!written)written=[NSMutableSet new];
 NSString *directory=[NSTemporaryDirectory() stringByAppendingPathComponent:@"surf"];
 [[NSFileManager defaultManager] createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:nil];
 FILE *manifest=fopen([directory stringByAppendingPathComponent:@"manifest.txt"].fileSystemRepresentation,"a");
 if(manifest)fprintf(manifest,"commit %d: %lu textures\n",30-left.load(),(unsigned long)owners.count);
 for(id object in owners) {
  if(![object isKindOfClass:[NBTexture class]])continue;
  NBTexture *texture=(NBTexture *)object;const NmbTextureDescriptor d=texture.descriptor;IOSurfaceRef surface=texture.surface;
  const uint32_t f=surface?IOSurfaceGetPixelFormat(surface):0;
  char name[200];
  if(surface)snprintf(name,sizeof name,"%u-%llux%llu-f%llu-%zux%zu-r%zu-%c%c%c%c-o%lu",IOSurfaceGetID(surface),(unsigned long long)d.width,
                      (unsigned long long)d.height,(unsigned long long)d.format,IOSurfaceGetWidth(surface),IOSurfaceGetHeight(surface),
                      IOSurfaceGetBytesPerRow(surface),(char)(f>>24),(char)(f>>16),(char)(f>>8),(char)f,(unsigned long)texture.offset);
  else snprintf(name,sizeof name,"texture %llux%llu-f%llu-levels%llu%s",(unsigned long long)d.width,(unsigned long long)d.height,
                (unsigned long long)d.format,(unsigned long long)d.levels,texture.buffer.wrapped?"-nocopy":texture.buffer?"-buffer":"");
  if(manifest)fprintf(manifest,"  %s%s rows %lu offset %lu\n",name,[textures containsObject:texture]?" sampled-or-target":"",
                      (unsigned long)texture.rowBytes,(unsigned long)texture.offset);
  if(!surface && texture.buffer.wrapped && texture.rowBytes) {
   // A texture over a client's memory (a no-copy buffer): its rows as this process reads them, once per place and shape.
   const size_t span=(size_t)texture.rowBytes*(size_t)d.height;
   const uint8_t *start=(const uint8_t *)texture.buffer.wrapped+texture.offset;
   NSString *tag=[NSString stringWithFormat:@"nc-%p-%llux%llu-f%llu-r%lu",start,(unsigned long long)d.width,(unsigned long long)d.height,
                  (unsigned long long)d.format,(unsigned long)texture.rowBytes];
   if(span && span<=(1u<<20) && ![written containsObject:tag]) {
    [written addObject:tag];
    FILE *out=fopen([directory stringByAppendingPathComponent:[tag stringByAppendingString:@".raw"]].fileSystemRepresentation,"wb");
    if(out){fwrite(start,1,span,out);fclose(out);}
   }
   continue;
  }
  const size_t alloc=surface?IOSurfaceGetAllocSize(surface):0;
  NSNumber *key=@(surface?IOSurfaceGetID(surface):0);
  if(!alloc || alloc>(1u<<20) || [written containsObject:key])continue;
  [written addObject:key];
  FILE *out=fopen([directory stringByAppendingPathComponent:[NSString stringWithFormat:@"%s.raw",name]].fileSystemRepresentation,"wb");
  if(!out)continue;
  fwrite(IOSurfaceGetBaseAddress(surface),1,alloc,out);fclose(out);
 }
 if(manifest)fclose(manifest);
}
@class NBEncoder;
@interface NBCommandBuffer : NBObject {
@public
 EncodedWork encodedWork;   // the command buffer's single encoder thread, not global counter deltas
 uint64_t createdUs;
 uint64_t traceNumber;
 uint32_t createCpu,createTid,commitCpu,commitTid;
 BOOL kernelGate;     // scheduled handlers wait for the kernel to accept this command buffer into RB0 FIFO (didSchedule)
 BOOL earlyEligible;   // made by the render server's thread: its completed handlers may run at submission (see fireEarly)
 BOOL scheduleStuckReported;   // the scheduling watchdog reported this command buffer (watchdogAt:)
 BOOL _seedBumped;     // written IOSurfaces already received scanoutSeedBump (in didSchedule or finish)
 BOOL _kmdSurfaceSync; // KMD SubmitSurface enforces cross-ring ordering; waitUntilScheduled pipelines
 BOOL _hasRateMap;     // render pass attached a rasterizationRateMap (pieces>0 omits SubmitSurface)
 BOOL _hasMsaaCappedPass; // render pass attached an msaaCapped texture (forces synchronous _surfaceReady)
 BOOL _hasWaitEvent;   // command buffer encoded waitForEvent (never block synchronously inside -commit)
 BOOL _hasNoCopyWrite; // command buffer wrote a CPU no-copy buffer (must complete+invalidate before CPU reads)
 uint32_t _writtenSurfaceCount;   // snapshot at submit for lock-free rotDiag logging
 std::atomic<uint64_t> _scheduledAtUs; // post-waitKernelAccepted timestamp (excludes KMD pacing wait)
 uint32_t rotKGatePubUs,rotKGatePendUs;
 BOOL rotKGateDeclined;
 std::vector<WatchedSource> watched;
 std::mutex surfaceUseLock;
 std::vector<IOSurfaceRef> countedSurfaces;
 std::mutex _tier2Lock;
 NSMutableSet<NBResidencySet *> *_residencySets;
 std::atomic<uint64_t> _residencyMutation;
 std::vector<NBSampleRecord> _counterSamples;
 std::vector<NBResolveRecord> _counterResolves;
 uint32_t _encoderOrdinalNext;
 uint32_t _totalWorkOps;
 NBEncoder *_openEncoder;
 NSMutableSet<NBTexture *> *_dirtyTiledShadows;
 uint32_t _tshFlushes,_tshPreCopies,_tshShadowReads;
}
- (BOOL)hasDirtyTiledShadow:(NBTexture *)texture;
- (void)clearDirtyTiledShadow:(NBTexture *)texture;
@property(nonatomic) NmbCommandBuffer *handle;
@property(nonatomic,strong) NBQueue *queue;
@property(atomic,copy) NSString *encodeFailure;
@property(atomic) BOOL committed,failedLocally;
@property(atomic) BOOL submitted;   // the runtime has been given the commit (the encoding thread's half of it, -submit)
@property(nonatomic) uint64_t committedUs;
@property(nonatomic) uint32_t commitIndex;
@property(nonatomic,strong) NSMutableArray *scheduledHandlers,*completedHandlers,*presentHandlers;
@property(nonatomic,strong) NSMutableSet *surfaces,*writtenSurfaces;
// Runtime handles retain GPU storage, but only the Objective-C owner retains
// a no-copy deallocator, its memory owner and texture/heap ancestry.
@property(nonatomic,strong) NSMutableSet *resourceOwners;
// Adds a resource a command names to resourceOwners, and holds it against a discard until the command buffer completed or went
// (purgeHold:). Called on the thread that makes the call, before the command reaches the runtime.
- (void)own:(id)resource;
// The sampled sources watched for a rewrite while the GPU could read them (gWatchSources), kept alive until completion.
@property(nonatomic,strong) NSMutableSet *sampled;
- (void)watchTexture:(NBTexture *)texture;
@property(nonatomic,strong) dispatch_group_t handlers;
@property(nonatomic,strong) dispatch_group_t schedulingHandlers;
// Publication readiness is independent of arbitrary client completion handlers.
@property(nonatomic,strong) dispatch_group_t surfaceReady;
@property(nonatomic) BOOL schedulingDelivered;
// NATIVE_METAL_DUMP_CB: the textures this command buffer wrote, met while it was encoded (dumpTargets), the render pass's attachments
// waiting for their encoder (dumpPending), how many passes and kernels it encoded so far, and whether it is the plugin's own readback.
@property(nonatomic,strong) NSMutableArray *dumpTargets,*dumpPending;
@property(nonatomic,strong) NSMutableArray *dumpPassReads;
@property(nonatomic) uint64_t dumpAppIndex;
@property(nonatomic) uint32_t dumpPasses,dumpKernels;
@property(nonatomic) BOOL dumpReadback,dumpCapture;
@property(nonatomic,strong) NBTexture *wallpaperOutput;
@property(nonatomic,strong) NSMutableArray<NSString *> *dumpLog;   // its passes and first draws, as encoded (NBEncoder dumpDraw:)
- (void)refuse:(NSString *)what;
- (void)waitUntilCompleted;
- (void)waitUntilCompletedWithQueued:(void (^)(void))queued caller:(uintptr_t)caller;
- (void)watchdogAt:(uint64_t)now;
- (void)applyResidencySetsToEncoder:(id)encoder;
- (void)recordCounterSample:(NBCounterSampleBuffer *)buffer atIndex:(NSUInteger)index encoderOrdinal:(uint32_t)ord
           encoderStartWork:(uint32_t)startWork workBefore:(uint32_t)workBefore boundaryKind:(uint8_t)kind;
- (void)recordCounterResolve:(NBCounterSampleBuffer *)buffer range:(NSRange)range destination:(NBBuffer *)dst offset:(NSUInteger)offset;
@end

@implementation NBCounterSampleBuffer {
 std::mutex _lock;
 std::vector<MTLCounterResultTimestamp> _samples;
 NSHashTable<NBCommandBuffer *> *_pendingWriters;
}
- (instancetype)initWithSampleCount:(NSUInteger)count storageMode:(MTLStorageMode)mode label:(NSString *)label {
 if((self=[super init])) {
  _sampleCount=count;
  _storageMode=mode;
  self.label=label;
  _samples.assign(count,MTLCounterResultTimestamp{MTLCounterErrorValue});
  _pendingWriters=[NSHashTable weakObjectsHashTable];
 }
 return self;
}
- (void)addPendingWriter:(NBCommandBuffer *)cb {
 if(!cb)return;
 std::lock_guard<std::mutex> guard(_lock);
 [_pendingWriters addObject:cb];
}
- (void)removePendingWriter:(NBCommandBuffer *)cb {
 if(!cb)return;
 std::lock_guard<std::mutex> guard(_lock);
 [_pendingWriters removeObject:cb];
}
- (void)writeTimestamp:(uint64_t)timestampNs atIndex:(NSUInteger)index {
 std::lock_guard<std::mutex> guard(_lock);
 if(index<_samples.size())_samples[index].timestamp=timestampNs;
}
- (void)waitForCommittedWriters {
 NSArray<NBCommandBuffer *> *toWait=nil;
 {
  std::lock_guard<std::mutex> guard(_lock);
  if(_pendingWriters.count) {
   NSMutableArray<NBCommandBuffer *> *arr=[NSMutableArray arrayWithCapacity:_pendingWriters.count];
   for(NBCommandBuffer *cb in _pendingWriters)if(cb.committed)[arr addObject:cb];
   toWait=arr;
  }
 }
 for(NBCommandBuffer *cb in toWait)[cb waitUntilCompleted];
}
- (BOOL)copySamplesInRange:(NSRange)range toBytes:(void *)dst {
 if(!dst || !range.length || range.location>_sampleCount || range.length>_sampleCount-range.location)return NO;
 std::lock_guard<std::mutex> guard(_lock);
 memcpy(dst,_samples.data()+range.location,range.length*sizeof(MTLCounterResultTimestamp));
 return YES;
}
- (NSData *)resolveCounterRange:(NSRange)range {
 if(_storageMode!=MTLStorageModeShared)return nil;
 if(!range.length || range.location>_sampleCount || range.length>_sampleCount-range.location)return nil;
 [self waitForCommittedWriters];
 std::lock_guard<std::mutex> guard(_lock);
 return [NSData dataWithBytes:_samples.data()+range.location length:range.length*sizeof(MTLCounterResultTimestamp)];
}
@end
// Diagnostic isolation: opt-in only via explicit NATIVE_METAL_FREEZE_WALLPAPER=1 env var (zero process-name filtering).
static bool freezeWallpaperOn() {
 static const bool enabled=[] {
  const char *value=getenv("NATIVE_METAL_FREEZE_WALLPAPER");
  return value && !strcmp(value,"1");
 }();
 return enabled;
}
// Serializes admission with the completion transition. Recursive because an empty
// or immediately completed runtime commit may deliver its callback on this thread.
static std::recursive_mutex gWallpaperLock;
static uint64_t gWallpaperFrozenCommand,gWallpaperFrozenAt,gWallpaperAllowed,gWallpaperParked;
static NBTexture *gWallpaperFrozenOutput;
struct SingleSampleCopy {
 NmbTexture *source,*destination;
 uint64_t sourceLevel,sourceSlice,destinationLevel,destinationSlice;
 std::array<uint64_t,3> sourceOrigin,destinationOrigin,size;
};
// bili black video (Root-416: its one GL draw per frame left the drawable all zero, alpha too): what a client's video or triangle-fan
// draw was given, read at the draw into the kernel log as "bd#" lines. Armed in a client process by its first video-format IOSurface
// import or triangle fan; from then each of its encoders keeps the last bindings here (a few words each, nothing per draw).
static std::atomic<bool> gDrawTraceArmed{false};
static bool nbVideoFormat(uint32_t f);
static void nbFourCC(uint32_t f,char out[5]);
struct NBDrawTrace {
 struct Bind {__strong id buffer;NSUInteger offset=0;uint8_t bytes[64]={};uint32_t length=0;bool set=false;};
 Bind vertex[31],fragment[31];   // every buffer index (the GL renderer binds attributes at 15 and up)
 __strong id fragmentTexture[8];
 __strong id pipeline,depth;
 MTLScissorRect scissor={};bool hasScissor=false,storeSet=false;NSUInteger store=0;
 uint32_t stencilFront=0,stencilBack=0;bool hasStencilRef=false;
 Bind *slot(uint32_t stage,NSUInteger index) {return stage==1 && index<31?&vertex[index]:stage==2 && index<31?&fragment[index]:nullptr;}
 void bind(uint32_t stage,NSUInteger index,id buffer,NSUInteger offset,const void *bytes,NSUInteger length) {
  Bind *b=slot(stage,index);if(!b)return;
  b->buffer=buffer;b->offset=offset;b->set=true;b->length=bytes?(uint32_t)length:0;
  if(bytes && length)memcpy(b->bytes,bytes,std::min<NSUInteger>(length,sizeof b->bytes));
 }
 void moveOffset(uint32_t stage,NSUInteger index,NSUInteger offset) {if(Bind *b=slot(stage,index))b->offset=offset;}
 void texture(uint32_t stage,NSUInteger index,id texture) {if(stage==2 && index<8)fragmentTexture[index]=texture;}
};
@interface NBEncoder : NBObject {
@public
 uint32_t _encoderOrdinal;
 uint32_t _encoderStartWork;
 uint64_t _residencyKey;
 NSUInteger _residencySetCount;
 NSMutableSet *_residencyApplied;
 std::vector<NBDeferredEndSample> _endSamples;
 bool _ended;
 bool _autoEndedOnCommit;
}
@property(nonatomic) NmbEncoder *handle;
@property(nonatomic,strong) NBCommandBuffer *commandBuffer;
@property(nonatomic) std::vector<SingleSampleCopy> resolveCopies;
@property(nonatomic,strong) NSMutableArray *dumpEntries;   // its NATIVE_METAL_DUMP_CB targets, given its label at endEncoding
// NATIVE_METAL_DUMP_CB: what is bound (stage << 8 | index: an [buffer, offset] pair or the bytes), the pipeline and depth/stencil state
// set, and how many draws so far.
@property(nonatomic,strong) NSMutableDictionary *dumpBound;
@property(nonatomic,strong) id dumpPipeline,dumpDepth;
@property(nonatomic) uint32_t dumpDraws;
@property(nonatomic,strong) NSMutableArray *dumpRuns;
@property(nonatomic) std::shared_ptr<NBDrawTrace> drawTrace;   // bili black video: its bindings, once the process is armed
- (NBDrawTrace *)trace;
- (NBDrawTrace *)traceIfAny;   // without arming one
@property(nonatomic) uint32_t drawIndex;   // this encoder's draws so far, for NATIVE_METAL_SKIP_DRAWS   // [pipeline info, depth info, first draw, count] for each run of draws with one state
- (void)noteState:(uint32_t)kind key:(uint32_t)key object:(const void *)object value:(uint64_t)value;
- (void)noteDraw;
@end
// NATIVE_METAL_DUMP_CB=FIRST[:COUNT]: the app's command buffers FIRST..FIRST+COUNT-1 (counted from 1, the plugin's own readbacks left
// out) have what they rendered read back after them, by a command buffer of the plugin's own on the same queue: every render pass's
// attachments and every texture a kernel could write, in the order first met. For each, standard error gets its channels' minimum,
// maximum and mean, its NaNs and infinities, and a 32x8 grid of brightness ('.' exactly black, 0-9, '+' above 1, '!' a NaN), from 64
// rows spread down it: where a frame goes black or wrong, the first texture that does names the pass.
static std::atomic<uint64_t> gAppCommits;
static std::pair<uint32_t,uint32_t> dumpRange() {
 static const std::pair<uint32_t,uint32_t> range=[]{
  unsigned first=0,count=0;const char *v=getenv("NATIVE_METAL_DUMP_CB");
  if(v && sscanf(v,"%u:%u",&first,&count)>=1)return std::make_pair((uint32_t)first,(uint32_t)(count?count:1));
  return std::make_pair(0u,0u);
 }();
 return range;
}
// Whether a command buffer being encoded now may be one to dump: its number is not known until it commits, and others may commit first.
static bool dumpMaybe(NBCommandBuffer *commandBuffer) {
 const auto range=dumpRange();
 if(!range.first || commandBuffer.dumpReadback)return false;
 if(commandBuffer.dumpCapture)return true;
 const uint64_t next=gAppCommits.load()+1;
 const bool capture=next+16>=range.first && next<(uint64_t)range.first+range.second;
 // Keep a selected buffer's complete encoding when other buffers commit before it.
 if(capture)commandBuffer.dumpCapture=YES;
 return capture;
}
static bool dumpAtPassEnd() {
 static const bool enabled=getenv("NATIVE_METAL_DUMP_PASS")!=nullptr;
 return enabled;
}
static void dumpPassSnapshot(NBCommandBuffer *commands,NSArray *targets);
// A line of the command buffer's NATIVE_METAL_DUMP_CB log (its passes, first draws and their state), printed before its readback.
// NATIVE_METAL_DUMP_ONLY=1: only the NATIVE_METAL_DUMP_IMAGE targets are read back and written, with no log, so a long range of
// command buffers (a small texture over hundreds of frames) costs little.
static bool dumpOnly() {static const bool only=getenv("NATIVE_METAL_DUMP_ONLY")!=nullptr;return only;}
static void dumpLine(NBCommandBuffer *commandBuffer,NSString *line) {
 if(dumpOnly() || !dumpMaybe(commandBuffer))return;
 if(!commandBuffer.dumpLog)commandBuffer.dumpLog=[NSMutableArray array];
 if(commandBuffer.dumpLog.count<20000)[commandBuffer.dumpLog addObject:line];
}
// The first 16 words of bound data as floats (NATIVE_METAL_DUMP_WORDS=N: N of them), and how many of its first 256 words are zero
// or NaN.
static NSString *dumpWords(const uint8_t *p,size_t n) {
 static const size_t words=[]{const char *v=getenv("NATIVE_METAL_DUMP_WORDS");return v && atoi(v)>0?size_t(atoi(v)):size_t(16);}();
 NSMutableString *s=[NSMutableString string];
 for(size_t i=0;i<std::min<size_t>(n/4,words);i++){float f;memcpy(&f,p+4*i,4);[s appendFormat:@" %.4g",f];}
 [s appendString:@" hex"];
 for(size_t i=0;i<std::min<size_t>(n/4,words);i++){uint32_t v;memcpy(&v,p+4*i,4);[s appendFormat:@" %08x",v];}
 size_t zero=0,nan=0;const size_t all=std::min<size_t>(n/4,256);
 for(size_t i=0;i<all;i++){uint32_t w;memcpy(&w,p+4*i,4);float f;memcpy(&f,&w,4);zero+=!w;nan+=std::isnan(f);}
 [s appendFormat:@" (of %zu words %zu zero, %zu NaN)",all,zero,nan];
 return s;
}
// NATIVE_METAL_DUMP_DRAWS=FIRST:LAST: which draws of each pass (counted from 1) are written in full, with the state set before them
// (default the first 6).
static bool dumpShown(uint32_t draw) {
 static const std::pair<unsigned,unsigned> shown=[]{
  unsigned first=1,last=6;const char *v=getenv("NATIVE_METAL_DUMP_DRAWS");
  if(v && sscanf(v,"%u:%u",&first,&last)!=2){first=1;last=6;}
  return std::make_pair(first,last);
 }();
 return draw>=shown.first && draw<=shown.second;
}
// NATIVE_METAL_DUMP_DRAWS_MATCH=TEXT: also every draw whose pipeline's description holds TEXT (renderDumpInfo, e.g. "c5=f92b" for
// the pipelines that blend into color 5), whatever its number.
static bool dumpMatched(NSString *pipeline) {
 static NSString *const text=[]{const char *v=getenv("NATIVE_METAL_DUMP_DRAWS_MATCH");return v?@(v):nil;}();
 return text.length && [pipeline containsString:text];
}
static void dumpNote(NBCommandBuffer *commandBuffer,NSMutableArray *into,id texture,NSUInteger level,NSUInteger slice,NSString *where) {
 if(!texture || ![texture isKindOfClass:[NBTexture class]])return;
 if(!dumpAtPassEnd())for(NSDictionary *seen in commandBuffer.dumpTargets)
  if(seen[@"texture"]==texture && [seen[@"level"] unsignedIntegerValue]==level && [seen[@"slice"] unsignedIntegerValue]==slice)return;
 for(NSDictionary *seen in commandBuffer.dumpPending)
  if(seen[@"texture"]==texture && [seen[@"level"] unsignedIntegerValue]==level && [seen[@"slice"] unsignedIntegerValue]==slice)return;
 [into addObject:[NSMutableDictionary dictionaryWithDictionary:@{@"texture":texture,@"level":@(level),@"slice":@(slice),@"where":where}]];
}
// The encoding thread, in the render server: the runtime's half of each encoder call -- binding, draws, the end of a pass, an encoder's
// making and a command buffer's submission -- runs on a thread of the process's own, in the order the calls were made, and the caller
// goes on once it has recorded the call. The render server's display thread spent most of a frame in the runtime (a home-screen drag:
// about 60% of a thread busy 90% of the time); split, CoreAnimation's own encoding and the runtime's run on two cores at once (the
// display thread at 34%, the drag 10% faster on as many cycles a frame). What reads a command buffer's state back -- a wait, its status,
// the in-flight use of a resource -- first lets the thread catch up (encodeDrain). Other processes keep each call on the caller's
// thread: where the runtime is nearly all a thread's work the split only adds its cost (GFXBench's Driver Overhead 2: 12% fewer frames
// on 40% more CPU a frame). Switches read when a process starts: /private/var/ngpu/debug/encode-thread puts every process on one,
// no-encode-thread none.
static const bool gEncodeThread=access("/private/var/ngpu/debug/no-encode-thread",F_OK)!=0 &&
                                (isRenderServer() || access("/private/var/ngpu/debug/encode-thread",F_OK)==0);
// One thread of its own runs the work, in batches a calling thread hands over at 64 calls, at an encoder's end, at a commit and before a
// wait: a dispatch queue took a call at a time and woke one of the pool's threads for each, a cost above a cheap call's own (GFXBench's
// Driver Overhead 2 drew 16% fewer frames on 60% more CPU a frame), and spread the work over half a dozen threads.
// A call is a C++ closure (it holds what it uses as the call made it; an object strongly, `self` too) moved into its batch's own memory
// and run and destroyed there: a block per call cost a heap copy, the block runtime and a free on the other thread (6% of the thread's
// busy time in an App Library swipe went to releasing a batch's blocks). Batches go back to the calling side to be filled again.
class EncodeBatch {
 struct Chunk {std::unique_ptr<uint8_t[]> bytes;size_t capacity=0,used=0;};
 struct Header {void (*run)(void *closure);size_t size;};
 static constexpr size_t kAlign=16,kChunk=16384;
 static constexpr size_t rounded(size_t n) {return (n+kAlign-1)&~(kAlign-1);}
 std::vector<Chunk> chunks;
 std::vector<Chunk> dataChunks;
 size_t at=0,dataAt=0;
public:
 uint64_t serial=0,enqueuedUs=0;
 size_t count=0;
 // Per-batch bump arena for inline setVertexBytes/setFragmentBytes/setBytes payloads (zero per-draw heap churn).
 const void *copyBytes(const void *src,size_t length) {
  if(!src || !length)return nullptr;
  const size_t need=rounded(length);
  while(dataAt<dataChunks.size() && dataChunks[dataAt].used+need>dataChunks[dataAt].capacity)dataAt++;
  if(dataAt==dataChunks.size()) {
   Chunk chunk;chunk.capacity=std::max(kChunk,need);chunk.bytes.reset(new uint8_t[chunk.capacity]);
   dataChunks.push_back(std::move(chunk));
  }
  Chunk &chunk=dataChunks[dataAt];
  uint8_t *dst=chunk.bytes.get()+chunk.used;chunk.used+=need;
  memcpy(dst,src,length);
  return dst;
 }
 template<class F> void add(F &&work) {
  using Closure=std::decay_t<F>;
  static_assert(alignof(Closure)<=kAlign,"an encoder call's closure is aligned beyond its batch's slots");
  const size_t need=rounded(sizeof(Header))+rounded(sizeof(Closure));
  while(at<chunks.size() && chunks[at].used+need>chunks[at].capacity)at++;
  if(at==chunks.size()) {
   static_assert(kAlign<=__STDCPP_DEFAULT_NEW_ALIGNMENT__,"operator new aligns a chunk for its slots");
   Chunk chunk;chunk.capacity=std::max(kChunk,need);chunk.bytes.reset(new uint8_t[chunk.capacity]);
   chunks.push_back(std::move(chunk));
  }
  Chunk &chunk=chunks[at];
  uint8_t *slot=chunk.bytes.get()+chunk.used;chunk.used+=need;count++;
  new(slot) Header{[](void *closure){Closure &call=*static_cast<Closure *>(closure);call();call.~Closure();},need};
  new(slot+rounded(sizeof(Header))) Closure(std::forward<F>(work));
 }
 // Each call in the order added, each destroyed once it ran; the batch is empty after.
 void run() {
  for(Chunk &chunk:chunks) {
   for(size_t offset=0;offset<chunk.used;) {
    const Header &header=*reinterpret_cast<const Header *>(chunk.bytes.get()+offset);
    header.run(chunk.bytes.get()+offset+rounded(sizeof(Header)));
    offset+=header.size;
   }
   chunk.used=0;
  }
  for(Chunk &chunk:dataChunks)chunk.used=0;
  at=0;dataAt=0;count=0;
 }
};
struct EncodeDrainWaiter {
 uint64_t target=0;
 EncodeDrainWaiter *next=nullptr;
 dispatch_semaphore_t signal=dispatch_semaphore_create(0);
};
struct EncodeThread {
 std::mutex lock;
 // Native semaphore wakeups are exactly edge-triggered. The old condition
 // variables signalled on *every* batch (including when no one was waiting)
 // and broadcast to every drain waiter on every completed batch. Backboardd
 // under scrolling/telemetry load hit the native psynch_cvsignal -> waitq
 // interrupt-disabled watchdog. Do not relax the watchdog or skip a drain.
 dispatch_semaphore_t work=dispatch_semaphore_create(0);
 EncodeWakePolicy::Consumer consumer;
 EncodeDrainWaiter *waiters=nullptr;
 std::deque<EncodeBatch *> batches;
 std::vector<EncodeBatch *> spare;
 uint64_t queued=0,done=0;
};
static std::atomic<uint64_t> gEncodeBatches{0},gEncodeWakes{0},gEncodeDrains{0},gEncodeDrainWakes{0};
static Timed gEncodeDrainWait;
static thread_local bool tOnEncodeThread;
static thread_local EncodeBatch *tBatch;
// The encoding thread and compositor runtime workers do the render server's frame work for CoreAnimation's render thread, so they
// adopt that thread's real-time / fixed-priority Mach scheduling policy and priority (UniXNU/AdrenoMetal PR #84).
// Captured directly on CoreAnimation's render thread using pthread_mach_thread_np (borrowing the Mach port name with zero send-right
// allocation/leak) and published both to native-metal-encode and to metal2vulkan-runtime's compositor workers.
static std::atomic<pthread_t> gEncodeReference{nullptr};
static std::atomic<bool> gCompositorSchedReady{false};
static NmbCompositorSchedPolicy gCompositorSched{};
static bool setMachPolicyRetry(mach_port_t port,thread_policy_flavor_t flavor,thread_policy_t info,mach_msg_type_number_t count) {
 if(port==MACH_PORT_NULL)return false;
 for(int attempt=0;attempt<3;++attempt) {
  const kern_return_t kr=thread_policy_set(port,flavor,info,count);
  if(kr==KERN_SUCCESS)return true;
  if(kr!=KERN_ABORTED)return false;
 }
 return false;
}
static void applyCompositorSchedToSelf(const NmbCompositorSchedPolicy &p) {
 (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE,0);
 if(!p.valid)return;
 // pthread_mach_thread_np borrows the thread's Mach port without taking an extra send right.
 const mach_port_t selfPort=pthread_mach_thread_np(pthread_self());
 bool applied=false;
 if(p.has_time_constraint) {
  thread_time_constraint_policy_data_t tc={p.period,p.computation,p.constraint,(boolean_t)p.preemptible};
  applied=setMachPolicyRetry(selfPort,THREAD_TIME_CONSTRAINT_POLICY,(thread_policy_t)&tc,THREAD_TIME_CONSTRAINT_POLICY_COUNT);
 } else {
  if(p.has_extended && !p.timeshare) {
   thread_extended_policy_data_t ext={FALSE};
   applied|=setMachPolicyRetry(selfPort,THREAD_EXTENDED_POLICY,(thread_policy_t)&ext,THREAD_EXTENDED_POLICY_COUNT);
  }
  if(p.has_precedence && p.importance!=0) {
   thread_precedence_policy_data_t prec={p.importance};
   applied|=setMachPolicyRetry(selfPort,THREAD_PRECEDENCE_POLICY,(thread_policy_t)&prec,THREAD_PRECEDENCE_POLICY_COUNT);
  }
 }
 if(!applied && p.pthread_policy!=SCHED_OTHER && p.pthread_priority>0) {
  sched_param param{};param.sched_priority=p.pthread_priority;
  (void)pthread_setschedparam(pthread_self(),p.pthread_policy,&param);
 }
}
static void captureCompositorSchedReference() {
 pthread_t none=nullptr;
 if(!gEncodeReference.compare_exchange_strong(none,pthread_self(),std::memory_order_acq_rel))return;
 NmbCompositorSchedPolicy p{};
 int policy=SCHED_OTHER;sched_param param{};
 if(pthread_getschedparam(pthread_self(),&policy,&param)==0) {
  p.pthread_policy=policy;
  p.pthread_priority=param.sched_priority;
 }
 const mach_port_t selfPort=pthread_mach_thread_np(pthread_self());
 if(selfPort!=MACH_PORT_NULL) {
  thread_time_constraint_policy_data_t tc{};
  mach_msg_type_number_t tcCount=THREAD_TIME_CONSTRAINT_POLICY_COUNT;
  boolean_t getDefault=FALSE;
  if(thread_policy_get(selfPort,THREAD_TIME_CONSTRAINT_POLICY,(thread_policy_t)&tc,&tcCount,&getDefault)==KERN_SUCCESS &&
     !getDefault && tc.computation>0 && tc.constraint>0) {
   p.has_time_constraint=1;
   p.period=tc.period;p.computation=tc.computation;p.constraint=tc.constraint;p.preemptible=tc.preemptible?1u:0u;
  }
  thread_extended_policy_data_t ext{};
  mach_msg_type_number_t extCount=THREAD_EXTENDED_POLICY_COUNT;
  getDefault=FALSE;
  if(thread_policy_get(selfPort,THREAD_EXTENDED_POLICY,(thread_policy_t)&ext,&extCount,&getDefault)==KERN_SUCCESS &&
     !getDefault) {
   p.has_extended=1;p.timeshare=ext.timeshare?1u:0u;
  }
  thread_precedence_policy_data_t prec{};
  mach_msg_type_number_t precCount=THREAD_PRECEDENCE_POLICY_COUNT;
  getDefault=FALSE;
  if(thread_policy_get(selfPort,THREAD_PRECEDENCE_POLICY,(thread_policy_t)&prec,&precCount,&getDefault)==KERN_SUCCESS &&
     !getDefault) {
   p.has_precedence=1;p.importance=prec.importance;
  }
 }
 if(p.has_time_constraint || (p.has_extended && !p.timeshare) || (p.has_precedence && p.importance!=0) ||
    (p.pthread_policy!=SCHED_OTHER && p.pthread_priority>0)) {
  p.valid=1;
  gCompositorSched=p;
  gCompositorSchedReady.store(true,std::memory_order_release);
  nmb_set_compositor_sched_policy(&p);
 }
}
static void encodeAdoptReference() {
 static bool adopted=false;
 if(adopted)return;
 if(gCompositorSchedReady.load(std::memory_order_acquire)) {
  adopted=true;
  applyCompositorSchedToSelf(gCompositorSched);
  return;
 }
 const pthread_t reference=gEncodeReference.load(std::memory_order_acquire);
 if(!reference)return;
 adopted=true;
 int policy=SCHED_OTHER;sched_param param{};
 if(pthread_getschedparam(reference,&policy,&param) || policy==SCHED_OTHER)return;
 (void)pthread_setschedparam(pthread_self(),policy,&param);
}
static EncodeThread &encodeThread() {
 static EncodeThread *thread=[]{
  EncodeThread *t=new EncodeThread;
  pthread_t id;pthread_attr_t attr;pthread_attr_init(&attr);
  pthread_attr_set_qos_class_np(&attr,QOS_CLASS_USER_INTERACTIVE,0);
  pthread_create(&id,&attr,[](void *arg)->void * {
   EncodeThread &t=*(EncodeThread *)arg;tOnEncodeThread=true;
   pthread_setname_np("native-metal-encode");traceThread(2);
   std::unique_lock<std::mutex> lock(t.lock);
   for(;;) {
    while(t.batches.empty()) {
     t.consumer.arm();
     lock.unlock();dispatch_semaphore_wait(t.work,DISPATCH_TIME_FOREVER);lock.lock();
    }
    EncodeBatch *batch=t.batches.front();t.batches.pop_front();
    const uint32_t depth=(uint32_t)t.batches.size(),tasks=(uint32_t)batch->count;
    lock.unlock();tEncodeBatchId=batch->serial;
    encodeAdoptReference();
    batchStage(batch->serial,2,batch->enqueuedUs,tasks,depth);
    const uint64_t cpuBefore=diagOn()?threadCpuUs():0;
    @autoreleasepool {batch->run();}
    batchStage(batch->serial,3,batch->enqueuedUs,tasks,depth,diagOn()?(uint32_t)(threadCpuUs()-cpuBefore):0);tEncodeBatchId=0;
    lock.lock();t.done=batch->serial;t.spare.push_back(batch);
    EncodeDrainWaiter *ready=EncodeWakePolicy::takeReady(t.waiters,t.done);
    // No signal with the queue lock held, and no wake before the target's
    // entire batch has run and released its captured objects. A waiter may
    // destroy its stack node as soon as signalled, so read next first.
    if(ready) {
     lock.unlock();
     while(ready) {
      EncodeDrainWaiter *next=ready->next;
      dispatch_semaphore_t signal=ready->signal;
      gEncodeDrainWakes++;dispatch_semaphore_signal(signal);
      ready=next;
     }
     lock.lock();
    }
   }
   return nullptr;
  },t);
  pthread_attr_destroy(&attr);
  return t;
 }();
 return *thread;
}
static bool onEncodeQueue() {return tOnEncodeThread;}
static void encodeFlush() {
 if(!tBatch || !tBatch->count)return;
 EncodeThread &t=encodeThread();
 uint64_t serial,queuedUs;uint32_t tasks,depth;
 bool wake;
 {std::lock_guard<std::mutex> lock(t.lock);
  tBatch->serial=serial=++t.queued;tBatch->enqueuedUs=queuedUs=nowUs();
  tasks=(uint32_t)tBatch->count;depth=(uint32_t)t.batches.size();
  t.batches.push_back(tBatch);tBatch=nullptr;
  wake=t.consumer.takeWake();
 }
 gEncodeBatches++;
 batchStage(serial,1,queuedUs,tasks,depth);
 if(wake){gEncodeWakes++;dispatch_semaphore_signal(t.work);}
}
static EncodeBatch *encodeCurrentBatch() {
 if(!tBatch) {
  EncodeThread &t=encodeThread();
  {std::lock_guard<std::mutex> lock(t.lock);if(!t.spare.empty()){tBatch=t.spare.back();t.spare.pop_back();}}
  if(!tBatch)tBatch=new EncodeBatch;
 }
 return tBatch;
}
// A closure takes what it uses by value (C arrays as std::array) or strongly (the objects whose handles it passes), as the call made it.
template<class F> static void encodeLaterRaw(F &&work) {
 if(!gEncodeThread || onEncodeQueue()){work();return;}
 EncodeBatch *batch=encodeCurrentBatch();
 batch->add(std::forward<F>(work));
 if(batch->count>=64)encodeFlush();
}
static void encodeDrain() {
 if(!gEncodeThread || onEncodeQueue())return;
 encodeFlush();
 EncodeThread &t=encodeThread();
 std::unique_lock<std::mutex> lock(t.lock);
 const uint64_t target=t.queued;
 if(t.done>=target)return;
 EncodeDrainWaiter waiter;
 EncodeWakePolicy::push(t.waiters,&waiter,target);
 gEncodeDrains++;
 const uint64_t began=nowUs();
 lock.unlock();
 dispatch_semaphore_wait(waiter.signal,DISPATCH_TIME_FOREVER);
 gEncodeDrainWait.add(began);
 lock.lock(); // pair with the completion's queue-lock release
}
template<class F> struct TracedEncodeCall {
 std::optional<F> work;const char *label;uint32_t line;uint64_t id,command,parent,queued;
 void operator()() {
  DetailCommandScope scope(command);const uint64_t began=nowUs();
  (*work)();const uint64_t ran=nowUs();
  if(ran-began>=250) {
   detailDefinition((uintptr_t)label,label);
   detailPoint(id,1,2,command,tEncodeBatchId,(uintptr_t)label,began,parent,queued,line,ran);
  }
  const uint64_t releasing=nowUs();work.reset();
  const uint64_t released=nowUs();
  if(released-releasing>=250)detailPoint(id,2,2,command,tEncodeBatchId,(uintptr_t)label,releasing,parent,queued,line,released);
 }
};
template<class F> static void encodeLater(F &&work,const char *label,uint32_t line,uint64_t command) {
 if(!diagOn()){encodeLaterRaw(std::forward<F>(work));return;}
 using Closure=std::decay_t<F>;
 encodeLaterRaw(TracedEncodeCall<Closure>{std::optional<Closure>(std::forward<F>(work)),label,line,
                ++gDetailSequence,command,0,nowUs()});
}
// Copy inline bytes into the active EncodeBatch's bump arena and enqueue `make(staged)` into that same batch (zero per-draw heap churn).
template<class Make> static void encodeLaterWithBytes(const void *bytes,size_t length,Make &&make,const char *label,uint32_t line,uint64_t command) {
 if(!gEncodeThread || onEncodeQueue()){make(bytes)();return;}
 EncodeBatch *batch=encodeCurrentBatch();
 const void *staged=batch->copyBytes(bytes,length);
 auto work=make(staged);
 if(!diagOn()) {
  batch->add(std::move(work));
 } else {
  using Closure=std::decay_t<decltype(work)>;
  batch->add(TracedEncodeCall<Closure>{std::optional<Closure>(std::move(work)),label,line,++gDetailSequence,command,0,nowUs()});
 }
 if(batch->count>=64)encodeFlush();
}
#define ENCODE(...) encodeLater([=]{__VA_ARGS__;},__func__,__LINE__,diagOn()?encodeCommandOf(self):0)
// Held while a resource wait reads an in-flight command buffer's runtime handle and while a locally refused command buffer frees it.
static std::mutex gRuntimeHandleLock;
static void waitForResource(id resource) {
 encodeDrain();   // every committed command buffer's uses recorded
 const uint64_t began=nowUs();
 NSArray *pending;@synchronized(gInFlight){pending=gInFlight.allObjects;}
 for(NBCommandBuffer *commandBuffer in pending) {
  int dependency=-1;
  {
   std::lock_guard<std::mutex> guard(gRuntimeHandleLock);
   if([resource isKindOfClass:[NBBuffer class]])dependency=nmb_command_buffer_uses_buffer(commandBuffer.handle,[(NBBuffer *)resource handle]);
   else if([resource isKindOfClass:[NBTexture class]])dependency=nmb_command_buffer_uses_texture(commandBuffer.handle,[(NBTexture *)resource handle]);
  }
  gResourceChecks++;
  // An unknown result retains the old conservative wait. False means no matching storage
  // (or GPU work already completed), not a fabricated completion for a pending dependency.
  if(dependency!=0)[(id<MTLCommandBuffer>)commandBuffer waitUntilCompleted];else gResourceSkipped++;
 }
 gTimeResourceWait.add(began);
}
// /private/var/ngpu/debug/draw-stats (read when a process starts): for each draw, which kinds of an encoder's state changed since the draw
// before it in the encoder -- a setter that binds what is already bound changes nothing -- tallied per process into
// ngpu-draw-stats-<process>.txt in its temporary directory every 2000 draws (the render server's sandbox refuses /private/var/tmp): how
// often a draw binds what the draw before it bound, which a runtime that kept the last draw's bind work could skip.
// Which pipeline formats draw into which pass targets (telemetry DF rows): a pass key (colour 0 format, load action, a surface, a big target)
// with the bound pipeline's colour 0 format, counted at each pipeline bind. A state format that is not its target's is the case plain Metal
// stores with the target's byte order (BGRA8 exchanges bytes 0 and 2).
static std::mutex gPassFormatLock;
static struct {uint64_t key,n;} gPassFormatRows[32];
static unsigned gPassFormatCount;
static void noteFormats(uint64_t key) {
 std::lock_guard<std::mutex> lock(gPassFormatLock);
 for(unsigned i=0;i<gPassFormatCount;i++)if(gPassFormatRows[i].key==key){gPassFormatRows[i].n++;return;}
 if(gPassFormatCount<32){gPassFormatRows[gPassFormatCount].key=key;gPassFormatRows[gPassFormatCount].n=1;gPassFormatCount++;}
}
static const bool gDrawStats=access("/private/var/ngpu/debug/draw-stats",F_OK)==0;
enum : uint32_t {kDSPipeline=1,kDSBuffer=2,kDSOffset=4,kDSBytes=8,kDSTexture=16,kDSSampler=32,kDSDepth=64,kDSViewport=128,kDSOther=256,kDSFirst=512};
struct DrawStateNote {std::unordered_map<uint32_t,std::pair<uintptr_t,uint64_t>> bound;uint32_t changed=kDSFirst;};
static std::atomic<uint64_t> gDSMasks[1024],gDSDraws,gDSRebinds;
static uint64_t hashBytes(const void *bytes,size_t length) {return bytes?hashSource((const uint8_t *)bytes,length)^length:0;}
static void writeDrawStats() {
 static std::mutex lock;std::lock_guard<std::mutex> guard(lock);
 std::vector<std::pair<uint64_t,uint32_t>> masks;
 for(uint32_t m=0;m<1024;m++)if(uint64_t n=gDSMasks[m].load())masks.push_back({n,m});
 std::sort(masks.rbegin(),masks.rend());
 NSString *path=[NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"ngpu-draw-stats-%s.txt",getprogname()]];
 FILE *f=fopen(path.fileSystemRepresentation,"w");if(!f)return;
 const uint64_t draws=gDSDraws.load();
 fprintf(f,"draws %llu, setters binding what was bound %llu\n",(unsigned long long)draws,(unsigned long long)gDSRebinds.load());
 static const char *const kinds[]={"pipeline","buffer","offset","bytes","texture","sampler","depth","viewport","other","first"};
 for(auto &[n,m]:masks) {
  std::string what;for(int k=0;k<10;k++)if(m&(1u<<k)){if(!what.empty())what+="+";what+=kinds[k];}
  fprintf(f,"%6.2f%% %llu %s\n",100.0*n/draws,(unsigned long long)n,what.empty()?"(nothing)":what.c_str());
 }
 fclose(f);
}
static uint64_t encodeCommandOf(id object) {
 if([object isKindOfClass:[NBCommandBuffer class]])return ((NBCommandBuffer *)object)->traceNumber;
 if([object isKindOfClass:[NBEncoder class]])return ((NBEncoder *)object).commandBuffer->traceNumber;
 return 0;
}
@implementation NBEncoder {
 std::unique_ptr<DrawStateNote> _drawNote;
}
- (void)dealloc {
 DetailSpan timing(16,(uintptr_t)_handle);
 if(NmbEncoder *h=_handle) {
  _handle=nullptr;
  const bool shouldEnd=!_ended && _commandBuffer && !_commandBuffer.committed;
  if(gEncodeThread)encodeLaterRaw([h,shouldEnd]{if(shouldEnd)nmb_encoder_end(h);else nmb_encoder_discard(h);});
  else {if(shouldEnd)nmb_encoder_end(h);else nmb_encoder_discard(h);}
 }
}
- (NBDrawTrace *)trace {
 if(!_drawTrace && gDrawTraceArmed.load(std::memory_order_relaxed))_drawTrace=std::make_shared<NBDrawTrace>();
 return _drawTrace.get();
}
- (NBDrawTrace *)traceIfAny {return _drawTrace.get();}
// A setter of `kind` at `key` (UINT32_MAX: one not compared) binding `object` with `value`, for the draw-stats tally.
- (void)noteState:(uint32_t)kind key:(uint32_t)key object:(const void *)object value:(uint64_t)value {
 if(!_drawNote)_drawNote.reset(new DrawStateNote);
 if(key!=UINT32_MAX) {
  auto &slot=_drawNote->bound[kind<<16|key];
  if(slot.first==(uintptr_t)object && slot.second==value){gDSRebinds++;return;}
  slot={(uintptr_t)object,value};
 }
 _drawNote->changed|=kind;
}
- (void)noteDraw {
 if(!_drawNote)_drawNote.reset(new DrawStateNote);
 gDSMasks[_drawNote->changed&1023]++;_drawNote->changed=0;
 if(++gDSDraws%2000==0)writeDrawStats();
}
- (bool)check:(bool)ok what:(const char *)what {
 if(!ok)[_commandBuffer refuse:[NSString stringWithFormat:@"%s: %@",what,lastError()]];
 return ok;
}
- (void)endEncoding {
 NBCommandBuffer *cb=_commandBuffer;
 if(cb) {
  @synchronized(cb) {
   if(_ended) {
    if(_autoEndedOnCommit)return;
   }
   _ended=true;
   if(cb->_openEncoder==self)cb->_openEncoder=nil;
  }
 } else {
  if(_ended && _autoEndedOnCommit)return;
  _ended=true;
 }
 if(!_endSamples.empty() && _commandBuffer) {
  const uint32_t workNow=_commandBuffer->_totalWorkOps;
  for(const NBDeferredEndSample &s:_endSamples)
   [_commandBuffer recordCounterSample:s.buffer atIndex:s.index encoderOrdinal:_encoderOrdinal
                      encoderStartWork:_encoderStartWork workBefore:workNow boundaryKind:s.boundaryKind];
  _endSamples.clear();
 }
 if(self.label.length)for(NSMutableDictionary *entry in _dumpEntries)entry[@"encoder"]=self.label;
 if(_dumpDraws)dumpLine(_commandBuffer,[NSString stringWithFormat:@"pass %u: %u draws %@",_commandBuffer.dumpPasses,_dumpDraws,self.label?:@""]);
 if(_dumpRuns.count>1 || _dumpDraws>6)for(NSArray *run in _dumpRuns)
  dumpLine(_commandBuffer,[NSString stringWithFormat:@"pass %u run: draws %@..%lu | %@ | depth %@",_commandBuffer.dumpPasses,run[2],
                           (unsigned long)([run[2] unsignedIntegerValue]+[run[3] unsignedIntegerValue]-1),run[0],run[1]]);
 ENCODE(NmbEncoder *handle=self->_handle;self->_handle=nullptr;
        if(!handle){[self->_commandBuffer refuse:@"endEncoding twice"];return;}
        if(![self check:nmb_encoder_end(handle) what:"endEncoding"])return;
        if(!self->_resolveCopies.empty()) {
         NmbEncoder *blit=nmb_blit_encoder_new(self->_commandBuffer.handle);
         if(!blit){[self check:false what:"single-sample resolve"];return;}
         for(const auto &c:self->_resolveCopies)
          [self check:nmb_blit_copy_texture(blit,c.source,c.sourceSlice,c.sourceLevel,c.sourceOrigin.data(),c.size.data(),
            c.destination,c.destinationSlice,c.destinationLevel,c.destinationOrigin.data()) what:"single-sample resolve"];
         [self check:nmb_encoder_end(blit) what:"single-sample resolve end"];
         self->_resolveCopies.clear();
        });
 encodeFlush();
}
- (void)insertDebugSignpost:(NSString *)s {(void)s;}
- (void)pushDebugGroup:(NSString *)s {(void)s;}
- (void)popDebugGroup {}
// NATIVE_METAL_DUMP_CB: what a stage has bound at an index, for the draws' lines.
- (void)dumpBind:(id)what index:(NSUInteger)index stage:(uint32_t)stage {
 if(!dumpMaybe(_commandBuffer) || stage>3)return;
 if(!_dumpBound)_dumpBound=[NSMutableDictionary dictionary];
 _dumpBound[@(stage<<8|(uint32_t)index)]=what?:[NSNull null];
}
// NATIVE_METAL_DUMP_CB: the first 6 draws of each pass, with the pipeline, the depth/stencil state and every bound buffer's first words.
// A caller builds a dump's text only under dumpMaybe(): without NATIVE_METAL_DUMP_CB the text was made and thrown away on every call
// (a setScissorRect: was a fifth of GFXBench's Driver Overhead 2 thread, and every drawPrimitives: formatted its line).
- (void)dumpDraw:(NSString *)what {
 if(!dumpMaybe(_commandBuffer))return;
 // Runs of draws with one pipeline and depth state, every draw counted: a pass's structure (geometry, then light volumes, ...).
 NSString *pipeline=[_dumpPipeline dumpInfo]?:@"no pipeline",*depth=_dumpDepth?[_dumpDepth dumpInfo]:@"none";
 NSMutableArray *last=_dumpRuns.lastObject;
 if(last && [last[0] isEqualToString:pipeline] && [last[1] isEqualToString:depth])last[3]=@([last[3] unsignedIntegerValue]+1);
 else if(_dumpRuns.count<200) {
  if(!_dumpRuns)_dumpRuns=[NSMutableArray array];
  [_dumpRuns addObject:[NSMutableArray arrayWithObjects:pipeline,depth,@(_dumpDraws+1),@1,nil]];
 }
 if(!dumpShown(++_dumpDraws) && !dumpMatched(pipeline))return;
 dumpLine(_commandBuffer,[NSString stringWithFormat:@"pass %u draw %u: %@ | %@ | depth %@",_commandBuffer.dumpPasses,_dumpDraws,what,
                          [_dumpPipeline dumpInfo]?:@"no pipeline",_dumpDepth?[_dumpDepth dumpInfo]:@"none"]);
 for(NSNumber *key in [_dumpBound.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
  const uint32_t k=key.unsignedIntValue;id value=_dumpBound[key];
  // Key stage << 8 | index: stages 0-2 buffers and bytes, 4-6 textures, 8-10 samplers (compute, vertex, fragment).
  const uint32_t stage=(k>>8)&3,kind=(k>>8)>>2;
  NSString *where=[NSString stringWithFormat:@"  %s %s %u",stage==1?"vertex":stage==2?"fragment":"kernel",kind==1?"texture":kind==2?"sampler":"",
                   k&0xff];
  if(kind==1 && [value isKindOfClass:[NBTexture class]]) {
   NBTexture *t=value;const NmbTextureDescriptor d=t.descriptor;
   dumpLine(_commandBuffer,[NSString stringWithFormat:@"%@: type %llu f%llu %llux%llux%llu array %llu mips %llu%@",where,(unsigned long long)d.type,
                            (unsigned long long)d.format,(unsigned long long)d.width,(unsigned long long)d.height,(unsigned long long)d.depth,
                            (unsigned long long)d.array_length,(unsigned long long)d.levels,t.label.length?[@" " stringByAppendingString:t.label]:@""]);
  } else if(kind==2 && [value isKindOfClass:[NBSampler class]]) {
   const NmbSamplerDescriptor d=[(NBSampler *)value descriptor];
   dumpLine(_commandBuffer,[NSString stringWithFormat:@"%@: min %llu mag %llu mip %llu address %llu,%llu,%llu compare %llu lod %g..%g",where,
                            (unsigned long long)d.min_filter,(unsigned long long)d.mag_filter,(unsigned long long)d.mip_filter,
                            (unsigned long long)d.s_address,(unsigned long long)d.t_address,(unsigned long long)d.r_address,
                            (unsigned long long)d.compare,d.lod_min,d.lod_max]);
  } else if([value isKindOfClass:[NSData class]]) {
   NSData *data=value;
   dumpLine(_commandBuffer,[NSString stringWithFormat:@"%@ bytes %lu:%@",where,(unsigned long)data.length,dumpWords((const uint8_t *)data.bytes,data.length)]);
  } else if([value isKindOfClass:[NSArray class]]) {
   id<MTLBuffer> buffer=value[0];const NSUInteger offset=[value[1] unsignedIntegerValue];const uint8_t *contents=(const uint8_t *)buffer.contents;
   dumpLine(_commandBuffer,[NSString stringWithFormat:@"%@ buffer %lu+%lu%@:%@",where,(unsigned long)buffer.length,(unsigned long)offset,
                            buffer.label.length?[@" " stringByAppendingString:buffer.label]:@"",
                            contents && offset<buffer.length?dumpWords(contents+offset,buffer.length-offset):@" not CPU-visible"]);
  } else dumpLine(_commandBuffer,[where stringByAppendingString:@" nil"]);
 }
}
// Stage 0 compute, 1 vertex, 2 fragment (the bridge's numbering).
- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {
 if(buffer && ![(id)buffer isKindOfClass:[NBBuffer class]]){[_commandBuffer refuse:@"foreign buffer"];return;}
 if(buffer) {
  [_commandBuffer own:buffer];
  if(stage==0 && [(NBBuffer *)buffer wrapped])_commandBuffer->_hasNoCopyWrite=YES;
 }
 if(NBDrawTrace *t=[self trace])t->bind(stage,index,buffer,offset,nullptr,0);
 if(gDrawStats)[self noteState:kDSBuffer key:stage<<8|(uint32_t)index object:(__bridge const void *)buffer value:offset];
 if(dumpMaybe(_commandBuffer))[self dumpBind:buffer?@[buffer,@(offset)]:nil index:index stage:stage];
 ENCODE([self check:nmb_encoder_set_buffer(self->_handle,stage,buffer?[(NBBuffer *)buffer handle]:nullptr,offset,(uint32_t)index) what:"setBuffer"]);
}
- (void)texture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage {
 if(texture && ![(id)texture isKindOfClass:[NBTexture class]]){[_commandBuffer refuse:@"foreign texture"];return;}
 if(gDrawStats)[self noteState:kDSTexture key:stage<<8|(uint32_t)index object:(__bridge const void *)texture value:0];
 static const bool captureInputs=getenv("NATIVE_METAL_DUMP_INPUTS")!=nullptr;
 const bool captureInput=stage==2 && captureInputs;
 if(texture && ((stage==0 && (texture.usage&MTLTextureUsageShaderWrite)) || captureInput) && dumpMaybe(_commandBuffer)) {
  if(!_dumpEntries)_dumpEntries=[NSMutableArray array];
  if(!_commandBuffer.dumpTargets)_commandBuffer.dumpTargets=[NSMutableArray array];
  const NSUInteger before=_commandBuffer.dumpTargets.count;
  dumpNote(_commandBuffer,_commandBuffer.dumpTargets,texture,0,0,
           captureInput?[NSString stringWithFormat:@"pass %u input texture %lu",_commandBuffer.dumpPasses,(unsigned long)index]:
                        [NSString stringWithFormat:@"kernel %u texture %lu",_commandBuffer.dumpKernels,(unsigned long)index]);
  if(_commandBuffer.dumpTargets.count>before)[_dumpEntries addObject:_commandBuffer.dumpTargets.lastObject];
 }
 if(texture){[_commandBuffer own:texture];}
 if(NBDrawTrace *t=[self trace])t->texture(stage,index,texture);
 [self dumpBind:texture index:index stage:stage+4];
 if(texture && [(NBTexture *)texture surface]) {
  [_commandBuffer.surfaces addObject:texture];
  const MTLTextureUsage u=texture.usage;
  if((u&MTLTextureUsageShaderWrite) || u==MTLTextureUsageUnknown)[_commandBuffer.writtenSurfaces addObject:texture];
 }
 if(texture && gWatchSources)[_commandBuffer watchTexture:(NBTexture *)texture];
 NmbTexture *texHandle=texture?[(NBTexture *)texture handle]:nullptr;
 if(texture) {
  NBTexture *nbTex=(NBTexture *)texture;
  // Zero-copy shadow read redirect for both NBRenderEncoder (stages 1..5) and NBComputeEncoder
  // (setTexture:atIndex:/setTextures:withRange:, stage 0; _tiledShadowEligible forbids ShaderWrite
  // and shadow handle has ShaderRead, avoiding any compute-encoder flush stall).
  // For PixelFormatView child views of a dirty tiled-shadow parent, lazily create a matching
  // view over parent->_tiledShadowHandle so sRGB/linear reinterpretation reads up-to-date pixels.
  if(nbTex->_tiledShadowEligible && [_commandBuffer hasDirtyTiledShadow:nbTex]) {
   if(NmbTexture *sh=[nbTex tiledShadowHandle]){texHandle=sh;_commandBuffer->_tshShadowReads++;}
  } else if(nbTex.parent && [(id)nbTex.parent isKindOfClass:[NBTexture class]]) {
   NBTexture *parent=(NBTexture *)nbTex.parent;
   if(parent->_tiledShadowEligible && [_commandBuffer hasDirtyTiledShadow:parent]) {
    [_commandBuffer own:parent];
    if(NmbTexture *sh=[parent tiledShadowHandle]) {
     if(NmbTexture *vh=[nbTex tiledShadowViewHandleForParentShadow:sh]) {
      texHandle=vh;
      _commandBuffer->_tshShadowReads++;
     }
    }
   }
  }
 }
 ENCODE([self check:nmb_encoder_set_texture(self->_handle,stage,texHandle,(uint32_t)index) what:"setTexture"]);
}
- (void)sampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(uint32_t)stage {
 if(sampler && ![(id)sampler isKindOfClass:[NBSampler class]]){[_commandBuffer refuse:@"foreign sampler"];return;}
 [self dumpBind:sampler index:index stage:stage+8];
 if(gDrawStats)[self noteState:kDSSampler key:stage<<8|(uint32_t)index object:(__bridge const void *)sampler value:0];
 ENCODE([self check:nmb_encoder_set_sampler(self->_handle,stage,sampler?[(NBSampler *)sampler handle]:nullptr,(uint32_t)index) what:"setSamplerState"]);
}
- (void)sampler:(id<MTLSamplerState>)sampler lodMin:(float)lodMin max:(float)lodMax index:(NSUInteger)index stage:(uint32_t)stage {
 if(sampler && ![(id)sampler isKindOfClass:[NBSampler class]]){[_commandBuffer refuse:@"foreign sampler"];return;}
 NBSampler *clamped=sampler?[(NBSampler *)sampler withLodMin:lodMin max:lodMax]:nil;
 if(sampler && !clamped){[_commandBuffer refuse:@"sampler with LOD clamps refused"];return;}
 [self sampler:(id<MTLSamplerState>)clamped index:index stage:stage];
}
- (void)bytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage {
 if(NBDrawTrace *t=[self trace])t->bind(stage,index,nil,0,bytes,length);
 if(dumpMaybe(_commandBuffer))[self dumpBind:[NSData dataWithBytes:bytes length:length] index:index stage:stage];
 if(gDrawStats)[self noteState:kDSBytes key:stage<<8|(uint32_t)index object:nullptr value:hashBytes(bytes,length)];
 if(!gEncodeThread || onEncodeQueue()){[self check:nmb_encoder_set_bytes(_handle,stage,bytes,length,(uint32_t)index) what:"setBytes"];return;}
 encodeLaterWithBytes(bytes,length,[=](const void *staged){
  return [=]{[self check:nmb_encoder_set_bytes(self->_handle,stage,staged,length,(uint32_t)index) what:"setBytes"];};
 },__func__,__LINE__,diagOn()?encodeCommandOf(self):0);
}
- (void)fence:(id<MTLFence>)fence stages:(uint64_t)stages update:(bool)update {
 if(![(id)fence isKindOfClass:[NBFence class]]){[_commandBuffer refuse:@"foreign fence"];return;}
 ENCODE(NmbFence *handle=[(NBFence *)fence handle];
        [self check:update?nmb_encoder_update_fence(self->_handle,handle,stages):nmb_encoder_wait_fence(self->_handle,handle,stages)
               what:update?"updateFence":"waitForFence"]);
}
- (void)updateFence:(id<MTLFence>)fence {[self fence:fence stages:0 update:true];}
- (void)waitForFence:(id<MTLFence>)fence {[self fence:fence stages:0 update:false];}
- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {
 id bound=_dumpBound[@(stage<<8|(uint32_t)index)];
 if(NBDrawTrace *t=[self trace])t->moveOffset(stage,index,offset);
 if(gDrawStats)[self noteState:kDSOffset key:stage<<8|(uint32_t)index object:nullptr value:offset];
 if([bound isKindOfClass:[NSArray class]])[self dumpBind:@[bound[0],@(offset)] index:index stage:stage];
 ENCODE([self check:nmb_encoder_set_buffer_offset(self->_handle,stage,offset,(uint32_t)index) what:"setBufferOffset"]);
}
- (void)vft:(id<MTLVisibleFunctionTable>)table index:(NSUInteger)index stage:(uint32_t)stage {
 if(table && ![(id)table isKindOfClass:[NBVisibleFunctionTable class]]){[_commandBuffer refuse:@"foreign visible function table"];return;}
 if(table)[_commandBuffer own:table];
 ENCODE([self check:nmb_encoder_set_vft(self->_handle,stage,table?[(NBVisibleFunctionTable *)table handle]:nullptr,(uint32_t)index) what:"setVisibleFunctionTable"]);
}
@end

static void nbNoteUsedResource(NBCommandBuffer *cb,id<MTLResource> r,MTLResourceUsage u) {
 if(!cb || !r)return;
 [cb own:r];
 if([(id)r isKindOfClass:[NBTexture class]]) {
  NBTexture *tex=(NBTexture *)r;
  if(tex.surface) {
   [cb.surfaces addObject:tex];
   if(u&MTLResourceUsageWrite)[cb.writtenSurfaces addObject:tex];
  }
 }
}
// useResource, useHeap and executeCommandsInBuffer for both encoders (defined with the heaps, argument encoders and ICBs below).
static bool nbUseResource(NBEncoder *encoder,id resource,MTLResourceUsage usage,uint64_t stages);
static bool nbUseHeap(NBEncoder *encoder,id<MTLHeap> heap,uint64_t stages);
static void nbExecuteIcb(NBEncoder *encoder,id<MTLIndirectCommandBuffer> icb,NSRange range);
static void nbRenderMemoryBarrierResources(NBEncoder *encoder,const id<MTLResource> __unsafe_unretained *rs,NSUInteger n,MTLRenderStages after,MTLRenderStages before);
static void nbSampleCounters(NBEncoder *encoder,id<MTLCounterSampleBuffer> sampleBuffer,NSUInteger sampleIndex,BOOL barrier) {
 (void)barrier;
 if(!sampleBuffer)return;
 if(![(id)sampleBuffer isKindOfClass:[NBCounterSampleBuffer class]]){[encoder.commandBuffer refuse:@"foreign counter sample buffer"];return;}
 NBCounterSampleBuffer *sb=(NBCounterSampleBuffer *)sampleBuffer;
 if(sampleIndex>=sb.sampleCount){[encoder.commandBuffer refuse:@"counter sample index out of bounds"];return;}
 [encoder.commandBuffer recordCounterSample:sb atIndex:sampleIndex encoderOrdinal:encoder->_encoderOrdinal
                           encoderStartWork:encoder->_encoderStartWork workBefore:encoder.commandBuffer->_totalWorkOps boundaryKind:1];
}
static void nbComputeMemoryBarrierResources(NBEncoder *encoder,const id<MTLResource> __unsafe_unretained *rs,NSUInteger n);

@interface NBComputeEncoder : NBEncoder {
 @public
 MTLDispatchType _dispatchType;
}
@end
@implementation NBComputeEncoder
- (MTLDispatchType)dispatchType {return _dispatchType;}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
 if(![(id)state isKindOfClass:[NBComputePipeline class]]){[self.commandBuffer refuse:@"foreign compute pipeline"];return;}
 ENCODE([self check:nmb_compute_set_pipeline(self.handle,[(NBComputePipeline *)state handle]) what:"setComputePipelineState"]);
}
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {[self buffer:b offset:o index:i stage:0];}
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {[self offset:o index:i stage:0];}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self buffer:b[k] offset:o[k] index:r.location+k stage:0];
}
- (void)setBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {[self bytes:p length:n index:i stage:0];}
- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:0];}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self texture:t[k] index:r.location+k stage:0];
}
- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {[self sampler:s index:i stage:0];}
- (void)setSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {[self sampler:s lodMin:a max:b index:i stage:0];}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] index:r.location+k stage:0];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float [])a lodMaxClamps:(const float [])b withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] lodMin:a[k] max:b[k] index:r.location+k stage:0];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {[self vft:t index:i stage:0];}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])ts withBufferRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self vft:ts[k] index:r.location+k stage:0];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i {
 ENCODE([self check:nmb_compute_set_threadgroup_memory(self.handle,(uint32_t)n,(uint32_t)i) what:"setThreadgroupMemoryLength"]);
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
 ENCODE([self check:nmb_compute_set_imageblock_size(self.handle,width,height) what:"setImageblockWidth:height:"]);
}
- (void)dispatch:(MTLSize)size group:(MTLSize)group threads:(bool)threads {
 [self.commandBuffer applyResidencySetsToEncoder:self];
 gDispatches++;self.commandBuffer->encodedWork.dispatches++;self.commandBuffer->_totalWorkOps++;
 const std::array<uint64_t,3> s={size.width,size.height,size.depth},g={group.width,group.height,group.depth};
 ENCODE([self check:nmb_compute_dispatch(self.handle,s.data(),g.data(),threads) what:"dispatch"]);
}
- (void)dispatchThreads:(MTLSize)t threadsPerThreadgroup:(MTLSize)g {[self dispatch:t group:g threads:true];}
- (void)dispatchThreadgroups:(MTLSize)t threadsPerThreadgroup:(MTLSize)g {[self dispatch:t group:g threads:false];}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset threadsPerThreadgroup:(MTLSize)group {
 if(![(id)buffer isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign indirect buffer"];return;}
 [self.commandBuffer applyResidencySetsToEncoder:self];
 [self.commandBuffer own:buffer];
 gDispatches++;self.commandBuffer->encodedWork.dispatches++;self.commandBuffer->_totalWorkOps++;
 const std::array<uint64_t,3> g={group.width,group.height,group.depth};
 ENCODE([self check:nmb_compute_dispatch_indirect(self.handle,[(NBBuffer *)buffer handle],offset,g.data()) what:"indirect dispatch"]);
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {if(r){nbNoteUsedResource(self.commandBuffer,r,u);id held=r;ENCODE([self check:nbUseResource(self,held,u,0) what:"useResource"]);}}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])rs count:(NSUInteger)n usage:(MTLResourceUsage)u {if(!rs)return;for(NSUInteger k=0;k<n;k++)[self useResource:rs[k] usage:u];}
- (void)useHeap:(id<MTLHeap>)heap {
 if(!heap)return;
 [self.commandBuffer own:heap];
 id held=heap;
 ENCODE([self check:nbUseHeap(self,held,0) what:"useHeap"]);
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)n {if(!heaps)return;for(NSUInteger k=0;k<n;k++)[self useHeap:heaps[k]];}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
 [self.commandBuffer applyResidencySetsToEncoder:self];
 self.commandBuffer->_totalWorkOps++;
 nbExecuteIcb(self,icb,range);
}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier {
 nbSampleCounters(self,sampleBuffer,sampleIndex,barrier);
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)s {
 ENCODE([self check:nmb_compute_memory_barrier_scope(self.handle,s) what:"memoryBarrierWithScope"]);
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])rs count:(NSUInteger)n {
 nbComputeMemoryBarrierResources(self,rs,n);
}
@end

@interface NBRenderEncoder : NBEncoder {
 @public
 // The pass's target size, its current scissor (x0, y0, x1, y1; the whole target until set) and the bounding box of the scissors its
 // draws ran under (empty until a draw), for the SA row.
 uint32_t _targetW,_targetH,_scissor[4],_drawn[4];
 uint32_t _tileW,_tileH;   // the pass's tile size (tileWidth, tileHeight)
 uint32_t _passSamples;    // actual Vulkan sample count of this render pass (1, 2, or 4)
 uint32_t _covSurface,_covLS;   // elden-scanout-cover: colour 0's IOSurface ID (the resolve's if colour 0 has none), load | store << 8
 bool _covSmall;   // elden-scanout-cover: an IOSurface target under 2 MP whose draw box is kept for the cover alone (not in the SA row)
 bool _covScissored,_covResolve;   // elden-scanout-cover: the pass set a scissor; its surface is colour 0's resolve target
 uint32_t _covSeed;   // elden-scanout-cover: the surface's IOSurfaceGetSeed when the pass began
 // Apple's private colorAttachment.yInvert, which the GL renderer sets for drawable-backed targets (AppleMetalGLRenderer
 // buildRenderPassDescriptor): the store writes the rows flipped, so a drawable is stored top-down while an FBO stays bottom-up,
 // with the same GL viewport for both. Emulated by mirroring viewports and scissors about the target height and swapping the
 // winding (gl_FragCoord.y and dFdy come out mirrored, where Apple flips after rasterization). gpu-suite/notes/gl-drawable-flip.md.
 bool _yInvert;uint32_t _invertH;
 // GL-on-Metal private state (AppleMetalGLRenderer): the pass's render area, and the viewport transform switch. With the transform off
 // (the renderer's framebuffer-blit helper passes) vertex positions are window coordinates, which Vulkan cannot take: the encoder
 // draws under the full-area viewport and setVertexBytes: at index 0 turns them into clip coordinates. _vp is the app's own viewport,
 // restored when the transform comes back on.
 uint32_t _rtW,_rtH;bool _vtOff,_hasVP;MTLViewport _vp;
 uint32_t _fanFrom,_fanN;bool _inFan;   // the GL fan or loop being drawn as a list (bd# lines)
 uint32_t _tracedDraw;   // the last bd# number this pass printed (its store action is told at endEncoding)
 bool _glClip;   // the bound pipeline's vertex function stores OpenGL's clip volume (NBRenderPipeline.glClip): GL depth range
 uint8_t _cullMode,_windingMode,_fillMode;   // direct ivars replacing per-draw objc_get/setAssociatedObject hash locks
}
@property(nonatomic,strong) MTLRenderPassDescriptor *tracePass;   // bili black video: the pass as asked, once the process is armed
@property(nonatomic) uint64_t passKey;   // colour 0 format | load << 16 | surface << 18 | big << 19
@end
// /chosen elden-scanout-cover=1 (the plugin sets NATIVE_METAL_SCANOUT_COVER): in the render server, every write into an IOSurface (a
// render pass whose colour 0, or its resolve, is one, whatever its size, or a blit copy into one) is summed per surface, so the
// telemetry's SCV rows say whether the compositor itself drew or copied into the right half (x >= width/2: x >= 760 of the 1520-wide
// scanout buffers, the half the display's stale check finds unchanged) of each buffer, or never asked for it. 16 surfaces are kept
// (the least recently written replaced); the rows show the 4 written most, which are the compositor's scanout buffers.
// A pass's box: the whole target where it clears colour 0 or resolves into the surface (both write the whole render area), else the
// union of the scissors its draws ran under (Metal gives no geometry extents), an upper bound: a pass that set no scissor ("ns")
// reads as its whole target whatever it drew. A pass that stores DontCare writes nothing and is not counted. A blit's box is exact.
static bool scanoutCoverOn() {static const bool on=getenv("NATIVE_METAL_SCANOUT_COVER")!=nullptr && isRenderServer();return on;}
// The surface's key: its global IOSurface ID, or (a port-only surface, whose ID is 0) its address >> 4 with the top bit set.
static uint32_t scanoutCoverKey(IOSurfaceRef surface) {
 if(!surface)return 0;
 const uint32_t id=IOSurfaceGetID(surface);
 return id?id:((uint32_t)((uintptr_t)surface>>4)|0x80000000u);
}
// /chosen elden-scanout-seed-bump=1 (NATIVE_METAL_SCANOUT_SEED_BUMP): after the GPU completes a command buffer, every screen-size
// IOSurface it wrote is locked and unlocked for writing (no cache sync), which moves its seed as a CPU write does, before the completed
// handlers run. Enabled for all processes (not just render server) so Wallpaper/PosterBoard/SpringBoard screen-size IOSurfaces also bump
// their seed when composited into Notification Center / lock-screen transitions.
static bool scanoutSeedBumpOn() {static const bool on=getenv("NATIVE_METAL_SCANOUT_SEED_BUMP")!=nullptr;return on;}
static std::atomic<uint64_t> gSeedBumps{0},gSeedBumpUs{0},gSeedBumpMaxUs{0},gSeedBumpFails{0};
static std::atomic<uint64_t> gStandingSeedInv{0},gStandingSeedReset{0},gStandingSeedCasFail{0};
static void nbVerifyStanding(NBTexture *texture) {
 if(!texture || !texture->_externalStanding || !texture.surface)return;
 std::lock_guard<std::mutex> guard(gStandingSeedLock);
 const uint32_t seed=IOSurfaceGetSeed(texture.surface);
 const uint64_t want=(1ull<<32)|seed;
 if(texture->_standingState.load(std::memory_order_acquire)!=want) {
  gStandingSeedInv++;
  nmb_texture_invalidate_standing(texture.handle);
  texture->_standingState.store(want,std::memory_order_release);
 }
}
static void scanoutSeedBump(NSSet *surfaces) {
 const uint64_t minPixels=isRenderServer()?2000000ull:1ull;
 for(NBTexture *texture in surfaces) {
  IOSurfaceRef surface=texture.surface;
  if(!surface || (uint64_t)IOSurfaceGetWidth(surface)*IOSurfaceGetHeight(surface)<minPixels)continue;
  const uint64_t began=nowUs();
  uint32_t seed=0;
  if(texture->_externalStanding || texture->_tiledShadowEligible) {
   std::lock_guard<std::mutex> guard(gStandingSeedLock);
   const uint32_t seedPre=IOSurfaceGetSeed(surface);
   if(IOSurfaceLock(surface,kIOSurfaceLockAvoidSync,&seed)!=0){texture->_standingState.store(0,std::memory_order_release);gSeedBumpFails++;continue;}
   IOSurfaceUnlock(surface,kIOSurfaceLockAvoidSync,&seed);
   const uint32_t seedPost=IOSurfaceGetSeed(surface);
   if(seedPost==seedPre+1u) {
    uint64_t expected=(1ull<<32)|seedPre;
    if(!texture->_standingState.compare_exchange_strong(expected,(1ull<<32)|seedPost,std::memory_order_acq_rel))gStandingSeedCasFail++;
   } else if(seedPost!=seedPre) {
    gStandingSeedReset++;
    texture->_standingState.store(0,std::memory_order_release);
   }
  } else {
   if(IOSurfaceLock(surface,kIOSurfaceLockAvoidSync,&seed)!=0){gSeedBumpFails++;continue;}
   IOSurfaceUnlock(surface,kIOSurfaceLockAvoidSync,&seed);
  }
  const uint64_t took=nowUs()-began;
  gSeedBumps++;gSeedBumpUs+=took;
  uint64_t seen=gSeedBumpMaxUs.load();while(took>seen && !gSeedBumpMaxUs.compare_exchange_weak(seen,took)){}
 }
}
struct ScanoutCover {
 uint32_t surface,width,height,writes,passes,blits,loads,noScissor;
 uint32_t right;   // writes whose box reaches past x = width/2
 uint32_t rightFull;   // writes whose box covers the whole right half (x width/2..width, every row)
 uint32_t leftFull,framesSinceLeft;   // the same for the left half (x 0..width/2): the stale half is whichever is not animating
 uint32_t history;   // 1 per write that covered the whole right half, newest lowest
 uint32_t framesSince;   // command buffers (frames) that wrote the surface since one covered the whole right half
 uint32_t lastLoad;   // the last write's load action (a blit: 9), | 16 where its pass set no scissor
 uint32_t lastSeed,seedSame;   // IOSurfaceGetSeed at the last write's encoding; writes that found it as the write before left it
 uint32_t box[3][4];   // the last 3 writes' boxes (x0,y0,x1,y1; 0s for a pass that drew nothing), newest first
 uint64_t lastCb,lastUs;bool fullInCb,leftInCb;
};
static std::mutex gCoverLock;
static ScanoutCover gCover[16];
static void scanoutCoverNote(uint32_t surface,uint32_t width,uint32_t height,bool blit,uint32_t load,bool scissored,uint32_t seed,const uint32_t box[4],
                             uint64_t cb) {
 if(!surface || !width || !height)return;
 const bool drew=box[2]>box[0] && box[3]>box[1];
 const bool right=drew && box[2]>width/2;
 const bool full=drew && box[0]<=width/2 && box[2]>=width && box[1]==0 && box[3]>=height;
 std::lock_guard<std::mutex> hold(gCoverLock);
 ScanoutCover *c=nullptr,*oldest=&gCover[0];
 for(auto &e:gCover){if(e.surface==surface){c=&e;break;}if(e.lastUs<oldest->lastUs)oldest=&e;}
 if(!c){c=oldest;*c=ScanoutCover{};c->surface=surface;}
 const bool leftFull=drew && box[0]==0 && box[2]>=width/2 && box[1]==0 && box[3]>=height;
 if(cb!=c->lastCb){
  if(c->lastCb && !c->fullInCb)c->framesSince++;
  if(c->lastCb && !c->leftInCb)c->framesSinceLeft++;
  c->lastCb=cb;c->fullInCb=c->leftInCb=false;
 }
 if(full){c->fullInCb=true;c->framesSince=0;}
 if(leftFull){c->leftInCb=true;c->framesSinceLeft=0;}
 c->width=width;c->height=height;c->writes++;(blit?c->blits:c->passes)++;
 if(!blit && load==(uint32_t)MTLLoadActionLoad)c->loads++;
 if(!blit && !scissored)c->noScissor++;
 c->right+=right;c->rightFull+=full;c->leftFull+=leftFull;c->history=(c->history<<1)|(full?1u:0u);
 c->lastLoad=(blit?9u:load)|(!blit && !scissored?16u:0u);
 // Does the seed move between our writes (Apple's driver bumps it on GPU writes; a seed that never moves could let the compositor
 // trust a per-surface history our writes changed)?
 if(c->writes>1 && seed==c->lastSeed)c->seedSame++;
 c->lastSeed=seed;
 memmove(c->box[1],c->box[0],2*sizeof c->box[0]);memcpy(c->box[0],box,sizeof c->box[0]);c->lastUs=nowUs();
}
static void scanoutCoverRows(const std::function<void(const char *)> &emit) {
 if(scanoutSeedBumpOn()) {   // SCVc seed bumps: count, total and slowest lock+unlock, refused locks
  char text[120];
  snprintf(text,sizeof text,"SCVc bumps %llu %llums max %lluus fail %llu",(unsigned long long)gSeedBumps.load(),
           (unsigned long long)(gSeedBumpUs.load()/1000),(unsigned long long)gSeedBumpMaxUs.load(),(unsigned long long)gSeedBumpFails.load());
  emit(text);
 }
 if(!scanoutCoverOn())return;
 ScanoutCover copy[16];
 {std::lock_guard<std::mutex> hold(gCoverLock);memcpy(copy,gCover,sizeof copy);}
 std::sort(copy,copy+16,[](const ScanoutCover &a,const ScanoutCover &b){return a.writes>b.writes;});
 std::sort(copy,copy+4,[](const ScanoutCover &a,const ScanoutCover &b){return a.surface<b.surface;});
 for(int i=0;i<4;i++) {
  const ScanoutCover &c=copy[i];
  if(!c.surface)continue;
  // The union of the last 3 writes' boxes (3 buffers rotate: what reached this surface over about one rotation).
  uint32_t u[4]={UINT32_MAX,UINT32_MAX,0,0};
  for(const auto &b:c.box)if(b[2]>b[0] && b[3]>b[1]){u[0]=std::min(u[0],b[0]);u[1]=std::min(u[1],b[1]);u[2]=std::max(u[2],b[2]);u[3]=std::max(u[3],b[3]);}
  if(u[2]<=u[0])u[0]=u[1]=u[2]=u[3]=0;
  char text[120];
  // SCV s<surface (top bit: an address, no global ID)> f<frames since a write covered the whole right half> Rf<writes that did>
  //     fl<frames since one covered the whole left half> Lf<writes that did>
  //     R<writes reaching past x = w/2> w<writes> p<passes> b<blits> ld<Load passes> ns<passes without a scissor>
  //     c<last write's command buffer> <w>x<h>
  // SCVb s<surface> h<last 32 writes, 1 = covered the whole right half, newest lowest> L<last load action, 9 a blit, +16 no scissor>
  //     sd<IOSurfaceGetSeed at the last write>/<writes that found the seed unchanged since the write before>
  //     <last box x0,y0-x1,y1> u3 <union of the last 3 boxes>
  snprintf(text,sizeof text,"SCV s%x f%u Rf%u fl%u Lf%u R%u w%u p%u b%u ld%u ns%u c%llu %ux%u",c.surface,c.framesSince,c.rightFull,c.framesSinceLeft,c.leftFull,c.right,c.writes,c.passes,
           c.blits,c.loads,c.noScissor,(unsigned long long)c.lastCb,c.width,c.height);
  emit(text);
  snprintf(text,sizeof text,"SCVb s%x h%08x L%u sd%x/%u %u,%u-%u,%u u3 %u,%u-%u,%u",c.surface,c.history,c.lastLoad,c.lastSeed,c.seedSame,c.box[0][0],c.box[0][1],
           c.box[0][2],c.box[0][3],u[0],u[1],u[2],u[3]);
  emit(text);
 }
}
@implementation NBRenderEncoder
- (void)noteDrawArea {
 if(!_targetW)return;
 if(_drawn[2]<=_drawn[0] || _drawn[3]<=_drawn[1]){memcpy(_drawn,_scissor,sizeof _drawn);return;}
 _drawn[0]=std::min(_drawn[0],_scissor[0]);_drawn[1]=std::min(_drawn[1],_scissor[1]);
 _drawn[2]=std::max(_drawn[2],_scissor[2]);_drawn[3]=std::max(_drawn[3],_scissor[3]);
}
- (void)noteScissor:(const MTLScissorRect *)r count:(NSUInteger)count {
 if(!_targetW)return;
 _covScissored=true;
 uint32_t box[4]={UINT32_MAX,UINT32_MAX,0,0};
 for(NSUInteger i=0;i<count;i++) {
  const uint64_t x1=std::min<uint64_t>(r[i].x+r[i].width,_targetW),y1=std::min<uint64_t>(r[i].y+r[i].height,_targetH);
  box[0]=std::min<uint32_t>(box[0],(uint32_t)std::min<uint64_t>(r[i].x,_targetW));box[1]=std::min<uint32_t>(box[1],(uint32_t)std::min<uint64_t>(r[i].y,_targetH));
  box[2]=std::max<uint32_t>(box[2],(uint32_t)x1);box[3]=std::max<uint32_t>(box[3],(uint32_t)y1);
 }
 memcpy(_scissor,box,sizeof _scissor);
}
- (void)endEncoding {
 if(_ended && _autoEndedOnCommit)return;
 if(_targetW) {
  const uint64_t target=(uint64_t)_targetW*_targetH;
  const uint64_t drawn=_drawn[2]>_drawn[0] && _drawn[3]>_drawn[1]?(uint64_t)(_drawn[2]-_drawn[0])*(_drawn[3]-_drawn[1]):0;
  if(!_covSmall) {
   gBigPassesEnded++;gBigPassTargetPixels+=target;gBigPassScissorPixels+=drawn;
   if(!drawn)gBigPassesEmpty++;else if(drawn*10>=target*9)gBigPassesWhole++;
  }
  if(_covSurface) {
   // A cleared colour 0 or a resolve into the surface writes the whole render area; a DontCare store (the surface as colour 0) writes nothing.
   const uint32_t load=_covLS&0xff,store=(_covLS>>8)&0xff;
   const uint32_t none[4]={0,0,0,0},whole[4]={0,0,_targetW,_targetH};
   // A resolve target is written only by a resolving store (MultisampleResolve, StoreAndMultisampleResolve, or Unknown: decided later).
   const bool resolves=store==(uint32_t)MTLStoreActionMultisampleResolve || store==(uint32_t)MTLStoreActionStoreAndMultisampleResolve ||
                       store==(uint32_t)MTLStoreActionUnknown;
   if(_covResolve?resolves:store!=(uint32_t)MTLStoreActionDontCare)
    scanoutCoverNote(_covSurface,_targetW,_targetH,false,load,_covScissored,_covSeed,
                     _covResolve || load==(uint32_t)MTLLoadActionClear?whole:drawn?_drawn:none,self.commandBuffer->traceNumber);
   _covSurface=0;
  }
  _covScissored=_covResolve=false;
  _covSmall=false;
  _targetW=0;
 }
 if(_tracedDraw) {   // bd#: the colour 0 store action the GL renderer decided by the pass's end (Unknown at the draw)
  NBDrawTrace *tr=[self traceIfAny];
  kernelLine("bd#%u.e end store %lu%s",_tracedDraw,(unsigned long)(tr && tr->storeSet?tr->store:self.tracePass.colorAttachments[0].storeAction),
             tr && tr->storeSet?" (set)":" (never set)");
 }
 [super endEncoding];
 if(dumpAtPassEnd() && dumpMaybe(self.commandBuffer))dumpPassSnapshot(self.commandBuffer,self.dumpEntries);
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {
 if(![(id)state isKindOfClass:[NBRenderPipeline class]]){[self.commandBuffer refuse:@"foreign render pipeline"];return;}
 if(dumpRange().first)self.dumpPipeline=state;
 if(NBDrawTrace *t=[self trace])t->pipeline=state;
 const bool glClip=((NBRenderPipeline *)state).glClip;
 if(glClip!=_glClip) {   // the viewport's depth range follows the clip volume of the vertex function now bound
  _glClip=glClip;
  if(!_vtOff && (_hasVP || glClip))[self sendViewport:_hasVP?_vp:(MTLViewport){0,0,(double)_rtW,(double)_rtH,0,1}];
 }
 noteFormats(self.passKey|((uint64_t)((NBRenderPipeline *)state).stateFormat<<32));
 if(gDrawStats)[self noteState:kDSPipeline key:0 object:(__bridge const void *)state value:0];
 NBRenderPipeline *pipeline=(NBRenderPipeline *)state;
 NmbRenderPipeline *pipelineHandle=[pipeline handleForSampleCount:_passSamples];
 ENCODE((void)pipeline;[self check:nmb_render_set_pipeline(self.handle,pipelineHandle) what:"setRenderPipelineState"]);
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {[self buffer:b offset:o index:i stage:1];}
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {[self buffer:b offset:o index:i stage:2];}
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {[self offset:o index:i stage:1];}
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {[self offset:o index:i stage:2];}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self buffer:b[k] offset:o[k] index:r.location+k stage:1];
}
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self buffer:b[k] offset:o[k] index:r.location+k stage:2];
}
// With the viewport transform off, index 0 holds window coordinates (x right, y down from the top row, w 1): the clip coordinates of the
// full-area viewport are what the runtime draws (the renderer's clear and blit helpers, clearVertex and texturedVertex2D).
- (void)setVertexBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {
 if(_vtOff && i==0 && p && n && !(n&15)) {
  std::vector<float> v((const float *)p,(const float *)p+n/4);
  size_t converted=0;
  for(size_t k=0;k+3<v.size();k+=4) {
   if(v[k+3]!=1.0f)continue;
   v[k]=2.0f*v[k]/(float)_rtW-1.0f;v[k+1]=1.0f-2.0f*v[k+1]/(float)_rtH;converted++;
  }
  static std::atomic<int> told{0};
  if(told.fetch_add(1)<4)NBLOG(@"native-metal: viewport transform off: %zu of %zu index-0 positions taken as window coordinates of %ux%u%s",
                               converted,(size_t)(n/16),_rtW,_rtH,_yInvert?" (yInvert pass)":"");
  [self bytes:v.data() length:n index:i stage:1];
  return;
 }
 [self bytes:p length:n index:i stage:1];
}
- (void)setFragmentBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {[self bytes:p length:n index:i stage:2];}
- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:1];}
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self texture:t[k] index:r.location+k stage:1];
}
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:2];}
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self texture:t[k] index:r.location+k stage:2];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {[self sampler:s index:i stage:1];}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {[self sampler:s index:i stage:2];}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {[self sampler:s lodMin:a max:b index:i stage:1];}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {[self sampler:s lodMin:a max:b index:i stage:2];}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] index:r.location+k stage:1];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] index:r.location+k stage:2];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float [])a lodMaxClamps:(const float [])b withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] lodMin:a[k] max:b[k] index:r.location+k stage:1];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float [])a lodMaxClamps:(const float [])b withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] lodMin:a[k] max:b[k] index:r.location+k stage:2];
}
- (void)setVertexVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {[self vft:t index:i stage:1];}
- (void)setVertexVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])ts withBufferRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self vft:ts[k] index:r.location+k stage:1];
}
- (void)setFragmentVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {[self vft:t index:i stage:2];}
- (void)setFragmentVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])ts withBufferRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self vft:ts[k] index:r.location+k stage:2];
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {
 if(state && ![(id)state isKindOfClass:[NBDepthStencil class]]){[self.commandBuffer refuse:@"foreign depth/stencil state"];return;}
 if(dumpRange().first)self.dumpDepth=state;
 if(NBDrawTrace *t=[self trace])t->depth=state;
 if(gDrawStats)[self noteState:kDSDepth key:0 object:(__bridge const void *)state value:0];
 ENCODE([self check:nmb_render_set_depth_stencil(self.handle,state?[(NBDepthStencil *)state handle]:nullptr) what:"setDepthStencilState"]);
}
static MTLScissorRect flipScissor(MTLScissorRect r,uint32_t H) {
 const NSUInteger y0=std::min<NSUInteger>(r.y,H),y1=std::min<NSUInteger>(r.y+r.height,H);
 return MTLScissorRect{r.x,H-y1,r.width,y1-y0};
}
- (void)setViewport:(MTLViewport)v {
 _vp=v;_hasVP=true;
 if(_vtOff)return;   // the full-area viewport holds until the transform is on again
 [self sendViewport:v];
}
// OpenGL's depth range for a vertex function in OpenGL's clip volume (NBRenderPipeline.glClip): Metal's [n, f] maps OpenGL's z/w
// in [-1, 1] by n + (f - n) z/w; the translator stores (z/w + 1) / 2, which Vulkan's range [2n - f, f] takes to the same depth.
// Apple's renderer gives n = (a + b) / 2, f = b for glDepthRange(a, b), so this is [a, b]; clamped to Vulkan's [0, 1].
static void glDepthRange(double &n,double &f) {
 const double near=std::min(1.0,std::max(0.0,2*n-f)),far=std::min(1.0,std::max(0.0,f));
 n=near;f=far;
}
- (void)sendViewport:(MTLViewport)v {
 if(_glClip)glDepthRange(v.znear,v.zfar);
 if(_yInvert){v.originY=(double)_invertH-v.originY;v.height=-v.height;}
 const std::array<double,6> values={v.originX,v.originY,v.width,v.height,v.znear,v.zfar};
 if(dumpMaybe(self.commandBuffer) && dumpShown(self.dumpDraws+1))dumpLine(self.commandBuffer,[NSString stringWithFormat:@"pass %u viewport %g,%g %gx%g depth %g..%g",self.commandBuffer.dumpPasses,
                                                 v.originX,v.originY,v.width,v.height,v.znear,v.zfar]);
 if(gDrawStats)[self noteState:kDSViewport key:0 object:nullptr value:hashBytes(values.data(),sizeof values)];
 ENCODE([self check:nmb_render_set_viewport(self.handle,values.data()) what:"setViewport"]);
}
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)count {
 if(!v || !count || count>16){[self.commandBuffer refuse:@"invalid viewport array"];return;}
 std::vector<double> values;values.reserve(count*6);
 for(NSUInteger i=0;i<count;i++)values.insert(values.end(),{v[i].originX,v[i].originY,v[i].width,v[i].height,v[i].znear,v[i].zfar});
 if(_glClip)for(NSUInteger i=0;i<count;i++)glDepthRange(values[i*6+4],values[i*6+5]);
 if(_yInvert)for(NSUInteger i=0;i<count;i++){double &oy=values[i*6+1],&h=values[i*6+3];oy=(double)_invertH-oy;h=-h;}
 ENCODE([self check:nmb_render_set_viewports(self.handle,values.data(),count) what:"setViewports"]);
}
// GL-only private calls (AppleMetalGLRenderer; the runtime's apple_only.rs and render/provoking.rs, restart.rs, late_resolve.rs).
- (void)setProvokingVertexMode:(NSUInteger)mode {ENCODE([self check:nmb_render_set_provoking_vertex_mode(self.handle,mode) what:"setProvokingVertexMode"]);}
- (void)setPrimitiveRestartEnabled:(BOOL)on index:(NSUInteger)index {
 ENCODE([self check:nmb_render_set_primitive_restart(self.handle,on,index) what:"setPrimitiveRestartEnabled"]);
}
// The one-argument form: OpenGL ES 3's fixed index, the index type's all-ones value (the runtime reads it as 0xffff for 16-bit indices).
- (void)setPrimitiveRestartEnabled:(BOOL)on {[self setPrimitiveRestartEnabled:on index:UINT64_MAX];}
- (void)setAlphaTestReferenceValue:(float)value {ENCODE([self check:nmb_render_set_alpha_test_reference(self.handle,value) what:"setAlphaTestReferenceValue"]);}
// Not Apple's: the yInvert emulation's mirror height for GL fragment functions (runtime patch 0081, render/window_flip.rs); 0: none.
- (void)setWindowFlipHeight:(float)height {ENCODE([self check:nmb_render_set_window_flip(self.handle,height) what:"setWindowFlip"]);}
- (void)setViewportTransformEnabled:(BOOL)on {
 if(on==!_vtOff)return;
 if(on) {
  _vtOff=false;
  [self sendViewport:_hasVP?_vp:(MTLViewport){0,0,(double)_rtW,(double)_rtH,0,1}];
 } else {
  static std::atomic<int> told{0};
  if(!_rtW || !_rtH){if(told.fetch_add(1)<4)NBLOG(@"native-metal: setViewportTransformEnabled:NO without a render area; ignored");return;}
  _vtOff=true;
  if(told.fetch_add(1)<8)NBLOG(@"native-metal: setViewportTransformEnabled:NO over %ux%u%s",_rtW,_rtH,_yInvert?" (yInvert pass)":"");
  [self sendViewport:(MTLViewport){0,0,(double)_rtW,(double)_rtH,0,1}];
 }
}
// A late resolve target (the renderer's framebuffer blits and multisample resolves into the pass it is rendering: the texture set last
// before endEncoding is resolved into). Only this plain form is answered, never setColorResolveTexture:...yInvert:atIndex:, on purpose:
// the renderer asks respondsToSelector: for the yInvert form as each encoder starts (GLDContextRec, 0x247aaf320 -> ctx[0x3de]), and
// without it gldBlitFramebufferData resolves through this form only where source and destination have the same yInvert bit (0x247abb95c),
// so both are stored the same way up under this file's yInvert emulation and a plain resolve is exact. A multisample FBO resolved into a
// drawable then takes the renderer's own draw path (texturedFragment2D*Multisample* into a yInvert pass, viewport transform off), which
// the emulation's mirrored viewport already stores top-down: no row flip, no extra copy. gpu-suite/notes/gl-flags.md.
- (void)setColorResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level
                       atIndex:(NSUInteger)index {
 if(texture && ![(id)texture isKindOfClass:[NBTexture class]]){[self.commandBuffer refuse:@"foreign resolve texture"];return;}
 if(singleSample() || _passSamples==1){static std::atomic<int> told{0};if(told.fetch_add(1)<4)NBLOG(@"native-metal: late resolve target ignored (single-sample mode)");return;}
 NBTexture *target=(NBTexture *)texture;
 if(target)[self.commandBuffer own:target];
 if(target.surface){[self.commandBuffer.surfaces addObject:target];[self.commandBuffer.writtenSurfaces addObject:target];}
 if(target && target->_tiledShadowEligible)target->_standingState.store(0,std::memory_order_release);
 NmbTexture *handle=target?target.handle:nullptr;
 ENCODE([self check:nmb_render_set_color_resolve_target(self.handle,handle,slice,depthPlane,level,(uint32_t)index) what:"setColorResolveTexture"]);
}
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)count {
 if(!r || !count || count>16){[self.commandBuffer refuse:@"invalid scissor array"];return;}
 if(NBDrawTrace *t=[self trace]){t->scissor=r[0];t->hasScissor=true;}
 [self noteScissor:r count:count];
 std::vector<uint64_t> values;values.reserve(count*4);
 for(NSUInteger i=0;i<count;i++){const MTLScissorRect q=_yInvert?flipScissor(r[i],_invertH):r[i];values.insert(values.end(),{q.x,q.y,q.width,q.height});}
 ENCODE([self check:nmb_render_set_scissors(self.handle,values.data(),count) what:"setScissorRects"]);
}
- (void)setScissorRect:(MTLScissorRect)r {
 const MTLScissorRect q=_yInvert?flipScissor(r,_invertH):r;
 if(NBDrawTrace *t=[self trace]){t->scissor=r;t->hasScissor=true;}
 const std::array<uint64_t,4> values={q.x,q.y,q.width,q.height};
 [self noteScissor:&r count:1];
 if(dumpMaybe(self.commandBuffer) && dumpShown(self.dumpDraws+1))dumpLine(self.commandBuffer,[NSString stringWithFormat:@"pass %u scissor %lu,%lu %lux%lu",self.commandBuffer.dumpPasses,
                                                 (unsigned long)r.x,(unsigned long)r.y,(unsigned long)r.width,(unsigned long)r.height]);
 if(gDrawStats)[self noteState:kDSViewport key:1 object:nullptr value:hashBytes(values.data(),sizeof values)];
 ENCODE([self check:nmb_render_set_scissor(self.handle,values.data()) what:"setScissorRect"]);
}
// The runtime takes cull mode, winding and fill mode together; this encoder keeps Metal's defaults until each is set.
- (void)raster {
 if(dumpMaybe(self.commandBuffer) && dumpShown(self.dumpDraws+1))dumpLine(self.commandBuffer,[NSString stringWithFormat:@"pass %u cull %u winding %u fill %u",self.commandBuffer.dumpPasses,
                                                 (unsigned)_cullMode,(unsigned)_windingMode,(unsigned)_fillMode]);
 if(gDrawStats)[self noteState:kDSOther key:UINT32_MAX object:nullptr value:0];const uint64_t wind=(uint64_t)_windingMode^(_yInvert?1:0);   // mirrored rows swap the winding (unset: clockwise)
 ENCODE([self check:nmb_render_set_raster(self.handle,_cullMode,wind,_fillMode) what:"raster state"]);
}
- (void)setCullMode:(MTLCullMode)m {_cullMode=(uint8_t)m;[self raster];}
- (void)setFrontFacingWinding:(MTLWinding)w {_windingMode=(uint8_t)w;[self raster];}
- (void)setTriangleFillMode:(MTLTriangleFillMode)f {_fillMode=(uint8_t)f;[self raster];}
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp {
 if(gDrawStats)[self noteState:kDSOther key:UINT32_MAX object:nullptr value:0];ENCODE([self check:nmb_render_set_depth_bias(self.handle,bias,slope,clamp) what:"setDepthBias"]);
}
- (void)setLineWidth:(float)width {ENCODE([self check:nmb_render_set_line_width(self.handle,width) what:"setLineWidth"]);}
- (void)setDepthClipMode:(MTLDepthClipMode)mode {
 static std::atomic<bool> told{false};
 if(mode!=MTLDepthClipModeClip && !told.exchange(true))NBLOG(@"native-metal: depth clamp requested; drawn with depth clipping");
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
 ENCODE([self check:nmb_render_set_visibility_mode(self.handle,mode,offset) what:"setVisibilityResultMode"]);
}
- (void)setFragmentTexture:(id<MTLTexture>)t atTextureIndex:(NSUInteger)ti samplerState:(id<MTLSamplerState>)s atSamplerIndex:(NSUInteger)si {
 [self texture:t index:ti stage:2];[self sampler:s index:si stage:2];
}
// Tile shaders (a render pipeline state made from a tile descriptor, dispatched per tile of the pass) go to the runtime, which runs the
// tile function as a compute dispatch between two instances of the pass. The tile stage is stage 3 of the binders.
// The tile size is the pass descriptor's, or Metal's default for the pass's samples (32, and 16 at 4 samples); it is answered here
// because the runtime's encoder is made later, on the encoding thread.
- (NSUInteger)tileWidth {return _tileW;}
- (NSUInteger)tileHeight {return _tileH;}
- (void)setTileBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {[self buffer:b offset:o index:i stage:3];}
- (void)setTileBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {[self offset:o index:i stage:3];}
- (void)setTileBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self buffer:b[k] offset:o[k] index:r.location+k stage:3];
}
- (void)setTileBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {[self bytes:p length:n index:i stage:3];}
- (void)setTileTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:3];}
- (void)setTileTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self texture:t[k] index:r.location+k stage:3];
}
- (void)setTileSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {[self sampler:s index:i stage:3];}
- (void)setTileSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {[self sampler:s lodMin:a max:b index:i stage:3];}
- (void)setTileSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] index:r.location+k stage:3];
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float [])a lodMaxClamps:(const float [])b withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] lodMin:a[k] max:b[k] index:r.location+k stage:3];
}
- (void)setTileVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {[self vft:t index:i stage:3];}
- (void)setTileVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])ts withBufferRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self vft:ts[k] index:r.location+k stage:3];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index {
 ENCODE([self check:nmb_render_set_threadgroup_memory_length(self.handle,length,offset,(uint32_t)index) what:"setThreadgroupMemoryLength"]);
}
- (void)dispatchThreadsPerTile:(MTLSize)size {
 [self.commandBuffer applyResidencySetsToEncoder:self];
 const uint64_t threads[3]={size.width,size.height,size.depth};gTileDispatches++;self.commandBuffer->_totalWorkOps++;
 ENCODE([self check:nmb_render_dispatch_threads_per_tile(self.handle,threads) what:"dispatchThreadsPerTile"]);
}
- (void)dispatchThreadsPerTile:(MTLSize)size inRegion:(MTLRegion)region {
 [self.commandBuffer applyResidencySetsToEncoder:self];
 const uint64_t threads[3]={size.width,size.height,size.depth};
 const uint64_t words[6]={region.origin.x,region.origin.y,region.origin.z,region.size.width,region.size.height,region.size.depth};gTileDispatches++;self.commandBuffer->_totalWorkOps++;
 ENCODE([self check:nmb_render_dispatch_threads_per_tile_in_region(self.handle,threads,words) what:"dispatchThreadsPerTile"]);
}
// Object & Mesh shader bindings (stages 4 object, 5 mesh) and mesh draws.
- (void)setObjectBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {[self buffer:b offset:o index:i stage:4];}
- (void)setObjectBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {[self offset:o index:i stage:4];}
- (void)setObjectBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self buffer:b[k] offset:o[k] index:r.location+k stage:4];
}
- (void)setObjectBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {[self bytes:p length:n index:i stage:4];}
- (void)setObjectTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:4];}
- (void)setObjectTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self texture:t[k] index:r.location+k stage:4];
}
- (void)setObjectSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {[self sampler:s index:i stage:4];}
- (void)setObjectSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {[self sampler:s lodMin:a max:b index:i stage:4];}
- (void)setObjectSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] index:r.location+k stage:4];
}
- (void)setObjectSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float [])a lodMaxClamps:(const float [])b withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] lodMin:a[k] max:b[k] index:r.location+k stage:4];
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
 ENCODE([self check:nmb_render_set_object_threadgroup_memory(self.handle,(uint32_t)length,(uint32_t)index) what:"setObjectThreadgroupMemoryLength"]);
}
- (void)setMeshBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {[self buffer:b offset:o index:i stage:5];}
- (void)setMeshBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {[self offset:o index:i stage:5];}
- (void)setMeshBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self buffer:b[k] offset:o[k] index:r.location+k stage:5];
}
- (void)setMeshBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {[self bytes:p length:n index:i stage:5];}
- (void)setMeshTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self texture:t index:i stage:5];}
- (void)setMeshTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self texture:t[k] index:r.location+k stage:5];
}
- (void)setMeshSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {[self sampler:s index:i stage:5];}
- (void)setMeshSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {[self sampler:s lodMin:a max:b index:i stage:5];}
- (void)setMeshSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] index:r.location+k stage:5];
}
- (void)setMeshSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float [])a lodMaxClamps:(const float [])b withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self sampler:s[k] lodMin:a[k] max:b[k] index:r.location+k stage:5];
}
- (void)drawMeshThreadgroups:(MTLSize)grid threadsPerObjectThreadgroup:(MTLSize)objTG threadsPerMeshThreadgroup:(MTLSize)meshTG {
 [self.commandBuffer applyResidencySetsToEncoder:self];
 if([self skipDraw])return;
 gDraws++;self.commandBuffer->encodedWork.draws++;self.commandBuffer->_totalWorkOps++;
 if(gDrawStats)[self noteDraw];[self noteDrawArea];
 const std::array<uint64_t,3> g={grid.width,grid.height,grid.depth},o={objTG.width,objTG.height,objTG.depth},m={meshTG.width,meshTG.height,meshTG.depth};
 ENCODE([self check:nmb_render_draw_mesh_threadgroups(self.handle,g.data(),o.data(),m.data()) what:"drawMeshThreadgroups"]);
}
- (void)drawMeshThreads:(MTLSize)threads threadsPerObjectThreadgroup:(MTLSize)objTG threadsPerMeshThreadgroup:(MTLSize)meshTG {
 [self.commandBuffer applyResidencySetsToEncoder:self];
 if([self skipDraw])return;
 gDraws++;self.commandBuffer->encodedWork.draws++;self.commandBuffer->_totalWorkOps++;
 if(gDrawStats)[self noteDraw];[self noteDrawArea];
 const std::array<uint64_t,3> t={threads.width,threads.height,threads.depth},o={objTG.width,objTG.height,objTG.depth},m={meshTG.width,meshTG.height,meshTG.depth};
 ENCODE([self check:nmb_render_draw_mesh_threads(self.handle,t.data(),o.data(),m.data()) what:"drawMeshThreads"]);
}
- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)ib indirectBufferOffset:(NSUInteger)io
                   threadsPerObjectThreadgroup:(MTLSize)objTG threadsPerMeshThreadgroup:(MTLSize)meshTG {
 if(![(id)ib isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign indirect buffer"];return;}
 [self.commandBuffer applyResidencySetsToEncoder:self];
 [self.commandBuffer own:ib];
 if([self skipDraw])return;
 gDraws++;self.commandBuffer->encodedWork.draws++;self.commandBuffer->_totalWorkOps++;
 if(gDrawStats)[self noteDraw];[self noteDrawArea];
 const std::array<uint64_t,3> o={objTG.width,objTG.height,objTG.depth},m={meshTG.width,meshTG.height,meshTG.depth};
 ENCODE([self check:nmb_render_draw_mesh_threadgroups_indirect(self.handle,[(NBBuffer *)ib handle],io,o.data(),m.data()) what:"drawMeshThreadgroupsIndirect"]);
}
- (void)setStencilReferenceValue:(uint32_t)v {if(NBDrawTrace *t=[self trace]){t->stencilFront=t->stencilBack=v;t->hasStencilRef=true;}if(gDrawStats)[self noteState:kDSOther key:UINT32_MAX object:nullptr value:0];ENCODE([self check:nmb_render_set_stencil_reference(self.handle,v,v) what:"setStencilReferenceValue"]);}
// Store actions for attachments the pass named MTLStoreActionUnknown (Apple's OpenGL ES renderer opens every pass that way and
// decides here; unanswered, nothing was stored and every GL frame read back black).
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index {
 if(index==0)if(NBDrawTrace *t=[self trace]){t->store=action;t->storeSet=true;}
 ENCODE([self check:nmb_render_set_store_action(self.handle,0,(uint32_t)index,action) what:"setColorStoreAction"]);}
- (void)setDepthStoreAction:(MTLStoreAction)action {ENCODE([self check:nmb_render_set_store_action(self.handle,1,0,action) what:"setDepthStoreAction"]);}
- (void)setStencilStoreAction:(MTLStoreAction)action {ENCODE([self check:nmb_render_set_store_action(self.handle,2,0,action) what:"setStencilStoreAction"]);}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
 if(NBDrawTrace *t=[self trace]){t->stencilFront=f;t->stencilBack=b;t->hasStencilRef=true;}
 if(gDrawStats)[self noteState:kDSOther key:UINT32_MAX object:nullptr value:0];ENCODE([self check:nmb_render_set_stencil_reference(self.handle,f,b) what:"setStencilReferenceValues"]);
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
 const std::array<float,4> c={r,g,b,a};if(gDrawStats)[self noteState:kDSOther key:UINT32_MAX object:nullptr value:0];ENCODE([self check:nmb_render_set_blend_color(self.handle,c.data()) what:"setBlendColor"]);
}
// bili black video: one draw's state as "bd#<n>" kernel lines, for a draw sampling a video plane or drawn from a GL fan (the first 6,
// then every 600th): target and load/store/clear, viewport, scissor, raster, the draw and its first indices, the pipeline (functions,
// GL IR, colour 0 write mask and blending, vertex layout), each vertex binding's first floats from the draw's first vertex, each fragment
// texture and the fragment bindings' first floats (GL uniforms).
static void traceFloats(uint32_t m,const char *what,const uint8_t *p,size_t n) {
 float f[24]={};const size_t count=std::min<size_t>(n/4,24);memcpy(f,p,count*4);
 for(size_t at=0;at<count;at+=4)kernelLine("bd#%u.%s %.4g %.4g %.4g %.4g",m,what,f[at],f[at+1],f[at+2],f[at+3]);
}
- (void)traceDraw:(MTLPrimitiveType)t start:(NSUInteger)s count:(NSUInteger)n instances:(NSUInteger)inst indexType:(MTLIndexType)k
      indexBuffer:(id<MTLBuffer>)ib offset:(NSUInteger)o baseVertex:(NSInteger)bv {
 NBDrawTrace *tr=[self traceIfAny];if(!tr)return;
 bool video=false;
 for(unsigned j=0;j<8;j++){NBTexture *x=tr->fragmentTexture[j];if(x.surface && nbVideoFormat(IOSurfaceGetPixelFormat(x.surface)))video=true;}
 if(!video && !_inFan)return;
 static std::atomic<uint32_t> traced{0};
 const uint32_t m=++traced;if(m>6 && m%600)return;
 MTLRenderPassDescriptor *pd=self.tracePass;MTLRenderPassColorAttachmentDescriptor *c0=pd.colorAttachments[0];
 NBTexture *rt=[(id)c0.texture isKindOfClass:[NBTexture class]]?(NBTexture *)c0.texture:nil;
 kernelLine("bd#%u %s%s rt%ux%u yi%d/%u vt%d pass%d",m,video?"video":"",_inFan?" fan":"",_rtW,_rtH,_yInvert,_invertH,_vtOff,pd!=nil);
 kernelLine("bd#%u.p c0 s%u f%lu %lux%lu l%lu ld%lu st%lu%s ds%d/%d",m,rt.surface?IOSurfaceGetID(rt.surface):0,(unsigned long)c0.texture.pixelFormat,
            (unsigned long)c0.texture.width,(unsigned long)c0.texture.height,(unsigned long)c0.level,(unsigned long)c0.loadAction,
            (unsigned long)(tr->storeSet?tr->store:c0.storeAction),tr->storeSet?"*":"",pd.depthAttachment.texture!=nil,tr->depth!=nil);
 const MTLClearColor cc=c0.clearColor;
 kernelLine("bd#%u.c clear %.3f %.3f %.3f %.3f",m,cc.red,cc.green,cc.blue,cc.alpha);
 MTLRenderPassDepthAttachmentDescriptor *za=pd.depthAttachment;MTLRenderPassStencilAttachmentDescriptor *sa=pd.stencilAttachment;
 kernelLine("bd#%u.z d f%lu ld%lu st%lu clr%.3f s f%lu ld%lu clr%u",m,(unsigned long)za.texture.pixelFormat,(unsigned long)za.loadAction,
            (unsigned long)za.storeAction,za.clearDepth,(unsigned long)sa.texture.pixelFormat,(unsigned long)sa.loadAction,sa.clearStencil);
 NBDepthStencil *dss=tr->depth;
 kernelText(m,"bd.dss",dss?(dss.traceInfo.length?dss.traceInfo.UTF8String:"(no info)"):"none (always, no write)");
 if(tr->hasStencilRef)kernelLine("bd#%u.r stencil ref %u/%u",m,tr->stencilFront,tr->stencilBack);
 kernelLine("bd#%u.v vp %.1f,%.1f %.1fx%.1f z%.2f-%.2f set%d",m,_vp.originX,_vp.originY,_vp.width,_vp.height,_vp.znear,_vp.zfar,_hasVP);
 NSNumber *cull=objc_getAssociatedObject(self,"cull"),*wind=objc_getAssociatedObject(self,"winding"),*fill=objc_getAssociatedObject(self,"fill");
 kernelLine("bd#%u.s sc %lu,%lu %lux%lu set%d cull%llu w%llu f%llu",m,(unsigned long)tr->scissor.x,(unsigned long)tr->scissor.y,
            (unsigned long)tr->scissor.width,(unsigned long)tr->scissor.height,tr->hasScissor,cull.unsignedLongLongValue,wind.unsignedLongLongValue,
            fill.unsignedLongLongValue);
 kernelLine("bd#%u.d p%lu s%lu n%lu i%lu bv%ld %s off%lu",m,(unsigned long)t,(unsigned long)s,(unsigned long)n,(unsigned long)inst,(long)bv,
            ib?(k==MTLIndexTypeUInt16?"u16":"u32"):"arrays",(unsigned long)o);
 if(_inFan)kernelLine("bd#%u.f GL fan/loop from %u count %u",m,_fanFrom,_fanN);
 if(ib) {
  const uint8_t *ix=(const uint8_t *)ib.contents;const unsigned size=k==MTLIndexTypeUInt16?2:4;
  uint32_t v[8]={};unsigned got=0;
  for(;ix && got<8 && o+(got+1)*size<=ib.length;got++)memcpy(&v[got],ix+o+got*size,size);
  kernelLine("bd#%u.i (%u) %u %u %u %u %u %u %u %u",m,got,v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7]);
 }
 NBRenderPipeline *ps=tr->pipeline;
 kernelText(m,"bd.pso",ps?(ps.traceInfo.length?ps.traceInfo.UTF8String:"(no info)"):"no pipeline");
 _tracedDraw=m;
 for(unsigned j=0;j<31;j++) {
  const NBDrawTrace::Bind &b=tr->vertex[j];if(!b.set)continue;
  const uint32_t stride=ps?ps.traceStrides[j]:0;const size_t skip=stride && bv>0?(size_t)bv*stride:0;
  char what[8];snprintf(what,sizeof what,"vb%u",j);
  if(b.length) {
   kernelLine("bd#%u.%s bytes %u st%u skip%zu",m,what,b.length,stride,skip);
   if(skip<std::min<size_t>(b.length,sizeof b.bytes))traceFloats(m,what,b.bytes+skip,std::min<size_t>(b.length,sizeof b.bytes)-skip);
  } else {
   id<MTLBuffer> buffer=b.buffer;const uint8_t *p=(const uint8_t *)buffer.contents;
   kernelLine("bd#%u.%s buf %lu+%lu st%u skip%zu",m,what,(unsigned long)buffer.length,(unsigned long)b.offset,stride,skip);
   if(p && b.offset+skip<buffer.length)traceFloats(m,what,p+b.offset+skip,std::min<size_t>(buffer.length-b.offset-skip,80));
  }
 }
 for(unsigned j=0;j<8;j++) {
  NBTexture *x=tr->fragmentTexture[j];if(!x)continue;
  char f[5]="-";if(x.surface)nbFourCC(IOSurfaceGetPixelFormat(x.surface),f);
  kernelLine("bd#%u.ft%u s%u %s p%lu f%lu %lux%lu",m,j,x.surface?IOSurfaceGetID(x.surface):0,f,(unsigned long)x.surfacePlane,
             (unsigned long)x.pixelFormat,(unsigned long)x.width,(unsigned long)x.height);
 }
 for(unsigned j=0;j<31;j++) {
  const NBDrawTrace::Bind &b=tr->fragment[j];if(!b.set)continue;
  char what[8];snprintf(what,sizeof what,"fb%u",j);
  if(b.length){kernelLine("bd#%u.%s bytes %u",m,what,b.length);traceFloats(m,what,b.bytes,std::min<size_t>(b.length,sizeof b.bytes));}
  else {
   id<MTLBuffer> buffer=b.buffer;const uint8_t *p=(const uint8_t *)buffer.contents;
   kernelLine("bd#%u.%s buf %lu+%lu",m,what,(unsigned long)buffer.length,(unsigned long)b.offset);
   if(p && b.offset<buffer.length)traceFloats(m,what,p+b.offset,std::min<size_t>(buffer.length-b.offset,64));
  }
 }
}
// NATIVE_METAL_SKIP_DRAWS=PASS:FIRST:LAST: every command buffer's render pass PASS (counted from 1) leaves out its draws FIRST..LAST
// (counted from 1), to find which draws make what a frame shows.
- (BOOL)skipDraw {
 struct Skip {unsigned pass,first,last;};
 static const Skip skip=[]{
  Skip s={};const char *v=getenv("NATIVE_METAL_SKIP_DRAWS");
  if(v && sscanf(v,"%u:%u:%u",&s.pass,&s.first,&s.last)!=3)s.pass=0;
  return s;
 }();
 const uint32_t index=++self.drawIndex;
 return skip.pass && self.commandBuffer.dumpPasses==skip.pass && index>=skip.first && index<=skip.last;
}
// Apple's private primitive types 5 (line loop) and 6 (triangle fan): AppleMetalGLRenderer's sPrimType maps GL_LINE_LOOP and
// GL_TRIANGLE_FAN straight to them (gldRender* converts only immediate-mode and quad primitives), and Apple's GPUs draw them. Vulkan
// and this runtime have neither, so the draw becomes an indexed triangle list (fan) or line list (loop) of the same topology class as
// the pipeline's. Every bili-universal video frame (a GL_TRIANGLE_FAN quad) was refused "primitive 6 is not a Metal value" (Root-410).
static const MTLPrimitiveType kNBPrimitiveLineLoop=(MTLPrimitiveType)5,kNBPrimitiveTriangleFan=(MTLPrimitiveType)6;
// One shared fan index buffer, uint32 (0,k,k+1) for k = 1..: a fan of n vertices from `start` is its first 3(n-2) indices with baseVertex
// start. It only grows; a replaced buffer stays alive in the command buffers that own it.
static id<MTLBuffer> fanIndices(NSUInteger vertices) {
 static id<MTLBuffer> buffer;static NSUInteger covered;static NSObject *lock=[NSObject new];
 @synchronized(lock) {
  if(vertices>covered || !buffer) {
   NSUInteger want=covered?covered:64;while(want<vertices)want*=2;
   std::vector<uint32_t> indices(3*(want-2));
   for(NSUInteger k=1;k+1<want;k++){indices[3*(k-1)]=0;indices[3*(k-1)+1]=(uint32_t)k;indices[3*(k-1)+2]=(uint32_t)(k+1);}
   id<MTLBuffer> made=[gDeviceObject newBufferWithBytes:indices.data() length:indices.size()*4 options:MTLResourceStorageModeShared];
   if(!made)return nil;
   buffer=made;covered=want;
  }
  return buffer;
 }
}
// The GL fan/loop's vertex indices (a source index list, or start..start+n-1) as a triangle list (fan) or line list (loop); a primitive
// restart index (all ones for the index type, always on in Metal) starts a new fan or loop.
static std::vector<uint32_t> nbFanLoopIndices(bool fan,const uint8_t *source,unsigned size,NSUInteger n,NSUInteger start) {
 std::vector<uint32_t> out;
 const uint32_t restart=size==2?0xffffu:0xffffffffu;
 std::vector<uint32_t> run;
 auto flush=[&]{
  if(fan){for(size_t k=1;k+1<run.size();k++){out.push_back(run[0]);out.push_back(run[k]);out.push_back(run[k+1]);}}
  else if(run.size()>=2){for(size_t k=0;k+1<run.size();k++){out.push_back(run[k]);out.push_back(run[k+1]);}out.push_back(run.back());out.push_back(run[0]);}
  run.clear();
 };
 for(NSUInteger j=0;j<n;j++) {
  uint32_t index=(uint32_t)(start+j);
  if(source){index=0;memcpy(&index,source+j*size,size);if(index==restart){flush();continue;}}
  run.push_back(index);
 }
 flush();
 return out;
}
- (void)drawFanOrLoop:(MTLPrimitiveType)t vertexStart:(NSUInteger)s count:(NSUInteger)n indexType:(MTLIndexType)k indexBuffer:(id<MTLBuffer>)ib
    indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)i baseVertex:(NSInteger)v baseInstance:(NSUInteger)bi {
 const bool fan=t==kNBPrimitiveTriangleFan;
 const MTLPrimitiveType as=fan?MTLPrimitiveTypeTriangle:MTLPrimitiveTypeLine;
 static std::atomic<uint32_t> converted{0};
 if(diagOn() && ++converted==1)kernelLine("converting GL %s draws (private primitive type %u)",fan?"triangle fan":"line loop",(unsigned)t);
 if(diagOn() && !isRenderServer())gDrawTraceArmed=true;
 _inFan=true;_fanFrom=(uint32_t)s;_fanN=(uint32_t)n;
 struct Done {NBRenderEncoder *e;~Done(){e->_inFan=false;}} done{self};
 if(!ib && fan) {   // the common case (a video quad): the shared fan list, no per-draw buffer
  if(n<3 || !i)return;
  id<MTLBuffer> list=fanIndices(n);
  if(!list){[self.commandBuffer refuse:@"triangle fan: no index buffer"];return;}
  [self drawIndexedPrimitives:as indexCount:3*(n-2) indexType:MTLIndexTypeUInt32 indexBuffer:list indexBufferOffset:0 instanceCount:i
                   baseVertex:(NSInteger)s baseInstance:bi];
  return;
 }
 const unsigned size=k==MTLIndexTypeUInt16?2:4;
 const uint8_t *source=nullptr;
 if(ib) {
  if(![(id)ib isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign index buffer"];return;}
  source=(const uint8_t *)ib.contents;
  if(!source || o+n*size>ib.length){[self.commandBuffer refuse:[NSString stringWithFormat:@"%s: index buffer unreadable or short",fan?"triangle fan":"line loop"]];return;}
  source+=o;
 }
 const std::vector<uint32_t> list=nbFanLoopIndices(fan,source,size,n,ib?0:s);
 if(list.empty() || !i)return;
 id<MTLBuffer> made=[gDeviceObject newBufferWithBytes:list.data() length:list.size()*4 options:MTLResourceStorageModeShared];
 if(!made){[self.commandBuffer refuse:@"triangle fan/line loop: no index buffer"];return;}
 [self drawIndexedPrimitives:as indexCount:list.size() indexType:MTLIndexTypeUInt32 indexBuffer:made indexBufferOffset:0 instanceCount:i
                  baseVertex:ib?v:0 baseInstance:bi];
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
 if(t==kNBPrimitiveTriangleFan || t==kNBPrimitiveLineLoop) {
  [self drawFanOrLoop:t vertexStart:s count:n indexType:MTLIndexTypeUInt32 indexBuffer:nil indexBufferOffset:0 instanceCount:i baseVertex:0 baseInstance:b];
  return;
 }
 [self.commandBuffer applyResidencySetsToEncoder:self];
 if([self skipDraw])return;
 if([self traceIfAny])[self traceDraw:t start:s count:n instances:i indexType:MTLIndexTypeUInt32 indexBuffer:nil offset:0 baseVertex:(NSInteger)s];
 gDraws++;self.commandBuffer->encodedWork.draws++;self.commandBuffer->_totalWorkOps++;if(gDrawStats)[self noteDraw];[self noteDrawArea];
 if(dumpMaybe(self.commandBuffer))[self dumpDraw:[NSString stringWithFormat:@"prim %lu start %lu count %lu instances %lu base %lu",(unsigned long)t,(unsigned long)s,(unsigned long)n,
                 (unsigned long)i,(unsigned long)b]];
 ENCODE([self check:nmb_render_draw(self.handle,t,(uint32_t)s,(uint32_t)n,(uint32_t)i,(uint32_t)b) what:"drawPrimitives"]);
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i {
 [self drawPrimitives:t vertexStart:s vertexCount:n instanceCount:i baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n {
 [self drawPrimitives:t vertexStart:s vertexCount:n instanceCount:1 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)k indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o
                instanceCount:(NSUInteger)i baseVertex:(NSInteger)v baseInstance:(NSUInteger)bi {
 if(t==kNBPrimitiveTriangleFan || t==kNBPrimitiveLineLoop) {
  [self drawFanOrLoop:t vertexStart:0 count:n indexType:k indexBuffer:b indexBufferOffset:o instanceCount:i baseVertex:v baseInstance:bi];
  return;
 }
 if(![(id)b isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign index buffer"];return;}
 [self.commandBuffer applyResidencySetsToEncoder:self];
 [self.commandBuffer own:b];
 if([self skipDraw])return;
 if([self traceIfAny])[self traceDraw:t start:0 count:n instances:i indexType:k indexBuffer:b offset:o baseVertex:v];
 gDraws++;self.commandBuffer->encodedWork.draws++;self.commandBuffer->_totalWorkOps++;if(gDrawStats)[self noteDraw];[self noteDrawArea];
 if(dumpMaybe(self.commandBuffer) && dumpShown(self.dumpDraws+1)) {
  const uint8_t *indices=(const uint8_t *)b.contents;const unsigned size=k==MTLIndexTypeUInt16?2:4;
  NSMutableString *first=[NSMutableString string];
  for(NSUInteger j=0;indices && j<4 && o+(j+1)*size<=b.length;j++) {
   uint32_t index=0;memcpy(&index,indices+o+j*size,size);[first appendFormat:@" %u",index];
  }
  [self dumpDraw:[NSString stringWithFormat:@"indexed prim %lu count %lu type %lu offset %lu of %lu (first%@) instances %lu baseVertex %ld base %lu",
                  (unsigned long)t,(unsigned long)n,(unsigned long)k,(unsigned long)o,(unsigned long)b.length,first.length?first:@" unseen",
                  (unsigned long)i,(long)v,(unsigned long)bi]];
 } else [self dumpDraw:@"indexed"];
 ENCODE([self check:nmb_render_draw_indexed(self.handle,t,(uint32_t)n,k,[(NBBuffer *)b handle],o,(uint32_t)i,(int32_t)v,(uint32_t)bi) what:"drawIndexedPrimitives"]);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)k indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o
                instanceCount:(NSUInteger)i {
 [self drawIndexedPrimitives:t indexCount:n indexType:k indexBuffer:b indexBufferOffset:o instanceCount:i baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)k indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o {
 [self drawIndexedPrimitives:t indexCount:n indexType:k indexBuffer:b indexBufferOffset:o instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)t indirectBuffer:(id<MTLBuffer>)ib indirectBufferOffset:(NSUInteger)io {
 if(![(id)ib isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign indirect buffer"];return;}
 [self.commandBuffer applyResidencySetsToEncoder:self];
 [self.commandBuffer own:ib];
 if([self skipDraw])return;
 gDraws++;self.commandBuffer->encodedWork.draws++;self.commandBuffer->_totalWorkOps++;if(gDrawStats)[self noteDraw];[self noteDrawArea];
 if(dumpMaybe(self.commandBuffer))[self dumpDraw:[NSString stringWithFormat:@"indirect prim %lu offset %lu of %lu",(unsigned long)t,(unsigned long)io,(unsigned long)ib.length]];
 ENCODE([self check:nmb_render_draw_indirect(self.handle,t,[(NBBuffer *)ib handle],io) what:"drawPrimitivesIndirect"]);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexType:(MTLIndexType)k indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o
               indirectBuffer:(id<MTLBuffer>)ib indirectBufferOffset:(NSUInteger)io {
 if(![(id)b isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign index buffer"];return;}
 if(![(id)ib isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign indirect buffer"];return;}
 [self.commandBuffer applyResidencySetsToEncoder:self];
 [self.commandBuffer own:b];[self.commandBuffer own:ib];
 if([self skipDraw])return;
 gDraws++;self.commandBuffer->encodedWork.draws++;self.commandBuffer->_totalWorkOps++;if(gDrawStats)[self noteDraw];[self noteDrawArea];
 if(dumpMaybe(self.commandBuffer))[self dumpDraw:[NSString stringWithFormat:@"indexed indirect prim %lu type %lu idxOffset %lu indOffset %lu",(unsigned long)t,(unsigned long)k,(unsigned long)o,(unsigned long)io]];
 ENCODE([self check:nmb_render_draw_indexed_indirect(self.handle,t,k,[(NBBuffer *)b handle],o,[(NBBuffer *)ib handle],io) what:"drawIndexedPrimitivesIndirect"]);
}
// ---- tessellation ----
// A buffer a patch draw reads, kept alive with the command buffer; NO (refused) for one this frontend did not make.
- (BOOL)own:(id<MTLBuffer>)b what:(NSString *)what {
 if(!b)return YES;
 if(![(id)b isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:[@"foreign " stringByAppendingString:what]];return NO;}
 [self.commandBuffer own:b];return YES;
}
- (void)setTessellationFactorBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o instanceStride:(NSUInteger)stride {
 if(![self own:b what:@"tessellation factor buffer"])return;
 ENCODE([self check:nmb_render_set_tessellation_factor_buffer(self.handle,b?[(NBBuffer *)b handle]:nullptr,o,stride) what:"setTessellationFactorBuffer"]);
}
- (void)setTessellationFactorScale:(float)scale {
 ENCODE([self check:nmb_render_set_tessellation_factor_scale(self.handle,scale) what:"setTessellationFactorScale"]);
}
- (void)patches:(NSUInteger)points start:(NSUInteger)start count:(NSUInteger)count patchIndex:(id<MTLBuffer>)pi offset:(NSUInteger)po
          points:(id<MTLBuffer>)ci offset:(NSUInteger)co instances:(NSUInteger)instances base:(NSUInteger)base indirect:(id<MTLBuffer>)ib offset:(NSUInteger)io {
 if(![self own:pi what:@"patch index buffer"] || ![self own:ci what:@"control point index buffer"] || ![self own:ib what:@"indirect buffer"])return;
 [self.commandBuffer applyResidencySetsToEncoder:self];
 if([self skipDraw])return;
 gDraws++;self.commandBuffer->encodedWork.draws++;self.commandBuffer->_totalWorkOps++;if(gDrawStats)[self noteDraw];[self noteDrawArea];
 if(dumpMaybe(self.commandBuffer))[self dumpDraw:[NSString stringWithFormat:@"patches %lu start %lu count %lu instances %lu base %lu%@",(unsigned long)points,(unsigned long)start,
                 (unsigned long)count,(unsigned long)instances,(unsigned long)base,ib?@" indirect":@""]];
 ENCODE([self check:nmb_render_draw_patches(self.handle,(uint32_t)points,(uint32_t)start,(uint32_t)count,pi?[(NBBuffer *)pi handle]:nullptr,po,
     ci?[(NBBuffer *)ci handle]:nullptr,co,(uint32_t)instances,(uint32_t)base,ib?[(NBBuffer *)ib handle]:nullptr,io) what:"drawPatches"]);
}
- (void)drawPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c patchIndexBuffer:(id<MTLBuffer>)pi patchIndexBufferOffset:(NSUInteger)po
      instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
 [self patches:n start:s count:c patchIndex:pi offset:po points:nil offset:0 instances:i base:b indirect:nil offset:0];
}
- (void)drawPatches:(NSUInteger)n patchIndexBuffer:(id<MTLBuffer>)pi patchIndexBufferOffset:(NSUInteger)po indirectBuffer:(id<MTLBuffer>)ib
 indirectBufferOffset:(NSUInteger)io {
 if(!ib){[self.commandBuffer refuse:@"nil indirect buffer"];return;}
 [self patches:n start:0 count:0 patchIndex:pi offset:po points:nil offset:0 instances:0 base:0 indirect:ib offset:io];
}
- (void)drawIndexedPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c patchIndexBuffer:(id<MTLBuffer>)pi
    patchIndexBufferOffset:(NSUInteger)po controlPointIndexBuffer:(id<MTLBuffer>)ci controlPointIndexBufferOffset:(NSUInteger)co
             instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
 if(!ci){[self.commandBuffer refuse:@"nil control point index buffer"];return;}
 [self patches:n start:s count:c patchIndex:pi offset:po points:ci offset:co instances:i base:b indirect:nil offset:0];
}
- (void)drawIndexedPatches:(NSUInteger)n patchIndexBuffer:(id<MTLBuffer>)pi patchIndexBufferOffset:(NSUInteger)po
   controlPointIndexBuffer:(id<MTLBuffer>)ci controlPointIndexBufferOffset:(NSUInteger)co indirectBuffer:(id<MTLBuffer>)ib
      indirectBufferOffset:(NSUInteger)io {
 if(!ci || !ib){[self.commandBuffer refuse:@"nil control point index or indirect buffer"];return;}
 [self patches:n start:0 count:0 patchIndex:pi offset:po points:ci offset:co instances:0 base:0 indirect:ib offset:io];
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)st {if(r){nbNoteUsedResource(self.commandBuffer,r,u);id held=r;ENCODE([self check:nbUseResource(self,held,u,st) what:"useResource"]);}}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])rs count:(NSUInteger)n usage:(MTLResourceUsage)u stages:(MTLRenderStages)st {if(!rs)return;for(NSUInteger k=0;k<n;k++)[self useResource:rs[k] usage:u stages:st];}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {[self useResource:r usage:u stages:MTLRenderStageVertex|MTLRenderStageFragment];}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])rs count:(NSUInteger)n usage:(MTLResourceUsage)u {[self useResources:rs count:n usage:u stages:MTLRenderStageVertex|MTLRenderStageFragment];}
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)st {
 if(!heap)return;
 [self.commandBuffer own:heap];
 id held=heap;
 ENCODE([self check:nbUseHeap(self,held,st) what:"useHeap"]);
}
- (void)useHeap:(id<MTLHeap>)heap {[self useHeap:heap stages:MTLRenderStageVertex|MTLRenderStageFragment];}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)n stages:(MTLRenderStages)st {if(!heaps)return;for(NSUInteger k=0;k<n;k++)[self useHeap:heaps[k] stages:st];}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)n {[self useHeaps:heaps count:n stages:MTLRenderStageVertex|MTLRenderStageFragment];}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
 if(!scope || !after || !before)return;
 ENCODE([self check:nmb_render_memory_barrier_scope(self.handle,scope,after,before) what:"memoryBarrierWithScope"]);
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])rs count:(NSUInteger)n afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
 if(!rs || !n || !after || !before)return;
 nbRenderMemoryBarrierResources(self,rs,n,after,before);
}
- (void)textureBarrier {[self memoryBarrierWithScope:(MTLBarrierScope)(1u<<2) afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment];}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
 [self.commandBuffer applyResidencySetsToEncoder:self];
 self.commandBuffer->_totalWorkOps++;
 nbExecuteIcb(self,icb,range);
}
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {[self fence:fence stages:stages update:true];}
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {[self fence:fence stages:stages update:false];}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier {
 nbSampleCounters(self,sampleBuffer,sampleIndex,barrier);
}
@end

static NBTexture *nbTiledShadowRoot(NBTexture *texture) {
 NBTexture *cur=texture;
 while(cur && !cur->_tiledShadowEligible && cur.parent && [(id)cur.parent isKindOfClass:[NBTexture class]]) {
  cur=(NBTexture *)cur.parent;
 }
 return (cur && cur->_tiledShadowEligible)?cur:nil;
}
static bool nbIsFullTiledShadowOverwrite(NBTexture *dst,NBTexture *dstRoot,NSUInteger slice,NSUInteger level,MTLOrigin origin,MTLSize size) {
 return dst==dstRoot && slice==0 && level==0 && origin.x==0 && origin.y==0 && origin.z==0 &&
        size.width==dstRoot.descriptor.width && size.height==dstRoot.descriptor.height && size.depth==1;
}

@interface NBBlitEncoder : NBEncoder
@end
@implementation NBBlitEncoder
// The arguments are passed as a plain array: an NSArray literal raises on a nil element, and a nil resource (a refused allocation) must fail the
// command buffer like any invalid argument, not abort the host process.
#define NB_OBJECTS(...) ((__unsafe_unretained id[]){__VA_ARGS__})
- (void)flushTiledShadowIfDirty:(NBTexture *)texture {
 NBCommandBuffer *cb=self.commandBuffer;
 if(!cb)return;
 NBTexture *root=nbTiledShadowRoot(texture);
 if(!root || ![cb hasDirtyTiledShadow:root])return;
 NmbTexture *sh=[root tiledShadowHandle];
 [cb clearDirtyTiledShadow:root];
 if(!sh)return;
 [cb own:root];
 cb->_tshFlushes++;
 const std::array<uint64_t,3> zero={0,0,0};
 const std::array<uint64_t,3> size={root.descriptor.width,root.descriptor.height,1};
 NmbTexture *dstHandle=root.handle;
 ENCODE([self check:nmb_blit_copy_texture(self.handle,sh,0,0,zero.data(),size.data(),dstHandle,0,0,zero.data())
               what:"tiled shadow targeted blit flush"]);
}
- (void)prepareBlitWriteForTexture:(NBTexture *)dst sourceRoot:(NBTexture *)srcRoot
                             slice:(NSUInteger)slice level:(NSUInteger)level origin:(MTLOrigin)origin size:(MTLSize)size {
 NBTexture *dstRoot=nbTiledShadowRoot(dst);
 if(!dstRoot)return;
 NBCommandBuffer *cb=self.commandBuffer;
 if(cb && [cb hasDirtyTiledShadow:dstRoot]) {
  if(dstRoot!=srcRoot && nbIsFullTiledShadowOverwrite(dst,dstRoot,slice,level,origin,size)) {
   // Full-surface overwrite of an eligible 2D level-0 slice-0 texture replaces every texel
   // in dstRoot.handle; discard dirty shadow state instead of paying a wasted shadow->linear copy.
   [cb clearDirtyTiledShadow:dstRoot];
  } else {
   [self flushTiledShadowIfDirty:dstRoot];
  }
 }
 dstRoot->_standingState.store(0,std::memory_order_release);
}
- (bool)buffers:(__unsafe_unretained id *)objects count:(size_t)count {
 for(size_t i=0;i<count;i++)if(![objects[i] isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"missing or foreign blit buffer"];return false;}
 for(size_t i=0;i<count;i++)[self.commandBuffer own:objects[i]];
 return true;
}
- (bool)textures:(__unsafe_unretained id *)objects count:(size_t)count {
 for(size_t i=0;i<count;i++) {
  id o=objects[i];
  if(![o isKindOfClass:[NBTexture class]]){[self.commandBuffer refuse:@"missing or foreign blit texture"];return false;}
  [self.commandBuffer own:o];
  if([(NBTexture *)o surface])[self.commandBuffer.surfaces addObject:o];
 }
 return true;
}
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)dO size:(NSUInteger)n {
 if(![self buffers:NB_OBJECTS(s,d) count:2])return;
 if([(NBBuffer *)d wrapped])self.commandBuffer->_hasNoCopyWrite=YES;
 self.commandBuffer->_totalWorkOps++;
 ENCODE([self check:nmb_blit_copy_buffer(self.handle,[(NBBuffer *)s handle],so,[(NBBuffer *)d handle],dO,n) what:"copyFromBuffer:toBuffer:"]);
}
- (void)fillBuffer:(id<MTLBuffer>)b range:(NSRange)r value:(uint8_t)v {
 if(![self buffers:NB_OBJECTS(b) count:1])return;
 if([(NBBuffer *)b wrapped])self.commandBuffer->_hasNoCopyWrite=YES;
 self.commandBuffer->_totalWorkOps++;
 ENCODE([self check:nmb_blit_fill_buffer(self.handle,[(NBBuffer *)b handle],r.location,r.location+r.length,v) what:"fillBuffer"]);
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)z
              toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dO {
 if(![self textures:NB_OBJECTS(s,d) count:2])return;
 if([(NBTexture *)d surface])[self.commandBuffer.writtenSurfaces addObject:d];
 NBTexture *srcRoot=nbTiledShadowRoot((NBTexture *)s);
 [self flushTiledShadowIfDirty:(NBTexture *)s];
 [self prepareBlitWriteForTexture:(NBTexture *)d sourceRoot:srcRoot slice:ds level:dl origin:dO size:z];
 self.commandBuffer->_totalWorkOps++;
 if(scanoutCoverOn() && [(NBTexture *)d surface]) {   // elden-scanout-cover: a copy into an IOSurface, its destination box
  const uint32_t box[4]={(uint32_t)dO.x,(uint32_t)dO.y,(uint32_t)(dO.x+z.width),(uint32_t)(dO.y+z.height)};
  scanoutCoverNote(scanoutCoverKey([(NBTexture *)d surface]),(uint32_t)d.width,(uint32_t)d.height,true,0,true,
                   IOSurfaceGetSeed([(NBTexture *)d surface]),box,self.commandBuffer->traceNumber);
 }
 const std::array<uint64_t,3> a={so.x,so.y,so.z},size={z.width,z.height,z.depth},b={dO.x,dO.y,dO.z};
 ENCODE([self check:nmb_blit_copy_texture(self.handle,[(NBTexture *)s handle],ss,sl,a.data(),size.data(),[(NBTexture *)d handle],ds,dl,b.data())
                what:"copyFromTexture:toTexture:"]);
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id<MTLTexture>)d
 destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)ns levelCount:(NSUInteger)nl {
 if(![self textures:NB_OBJECTS(s,d) count:2])return;
 auto slices=[](id<MTLTexture> t)->NSUInteger {return t.arrayLength*((t.textureType==MTLTextureTypeCube || t.textureType==MTLTextureTypeCubeArray)?6:1);};
 if(sl>s.mipmapLevelCount || nl>s.mipmapLevelCount-sl || dl>d.mipmapLevelCount || nl>d.mipmapLevelCount-dl ||
    ss>slices(s) || ns>slices(s)-ss || ds>slices(d) || ns>slices(d)-ds) {[self.commandBuffer refuse:@"texture copy range out of bounds"];return;}
 for(NSUInteger slice=0;slice<ns;slice++)for(NSUInteger level=0;level<nl;level++) {
  const NSUInteger mip=sl+level;
  MTLSize size=MTLSizeMake(MAX(s.width>>mip,(NSUInteger)1),MAX(s.height>>mip,(NSUInteger)1),MAX(s.depth>>mip,(NSUInteger)1));
  [self copyFromTexture:s sourceSlice:ss+slice sourceLevel:mip sourceOrigin:MTLOriginMake(0,0,0) sourceSize:size
    toTexture:d destinationSlice:ds+slice destinationLevel:dl+level destinationOrigin:MTLOriginMake(0,0,0)];
 }
}
- (void)copyFromTexture:(id<MTLTexture>)s toTexture:(id<MTLTexture>)d {
 if(![self textures:NB_OBJECTS(s,d) count:2])return;
 const NSUInteger levels=MIN(s.mipmapLevelCount,d.mipmapLevelCount),slices=MIN(s.arrayLength,d.arrayLength);
 for(NSUInteger slice=0;slice<slices;slice++)for(NSUInteger level=0;level<levels;level++) {
  MTLSize size=MTLSizeMake(MAX(s.width>>level,(NSUInteger)1),MAX(s.height>>level,(NSUInteger)1),MAX(s.depth>>level,(NSUInteger)1));
  [self copyFromTexture:s sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0,0,0) sourceSize:size toTexture:d destinationSlice:slice
       destinationLevel:level destinationOrigin:MTLOriginMake(0,0,0)];
 }
}
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)o sourceBytesPerRow:(NSUInteger)row sourceBytesPerImage:(NSUInteger)image
            sourceSize:(MTLSize)z toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)dO {
 if(![self buffers:NB_OBJECTS(s) count:1] || ![self textures:NB_OBJECTS(d) count:1])return;
 if([(NBTexture *)d surface])[self.commandBuffer.writtenSurfaces addObject:d];
 [self prepareBlitWriteForTexture:(NBTexture *)d sourceRoot:nil slice:slice level:level origin:dO size:z];
 if(gLogTextures && textureLogTurn()) {
  const NmbTextureDescriptor t=[(NBTexture *)d descriptor];
  GLOG(@"native-metal: texture-log %llu bufferToTexture size %lux%lu origin %lu,%lu level %lu slice %lu | rows %lu image %lu offset %lu "
        @"buffer %lu%s | texture %llux%llu fmt %llu options %llx",(unsigned long long)gTexturesLogged.load(),(unsigned long)z.width,
        (unsigned long)z.height,(unsigned long)dO.x,(unsigned long)dO.y,(unsigned long)level,(unsigned long)slice,(unsigned long)row,
        (unsigned long)image,(unsigned long)o,(unsigned long)[s length],[(NBBuffer *)s wrapped]?" no-copy":"",
        (unsigned long long)t.width,(unsigned long long)t.height,(unsigned long long)t.format,(unsigned long long)t.options);
 }
 if([(NBTexture *)d pvrtc]) {   // PVRTC blocks: decoded from the buffer's contents now, as the copy is encoded
  const uint8_t *contents=(const uint8_t *)[s contents];
  if(!contents){[self.commandBuffer refuse:@"a PVRTC copy from a buffer with no CPU contents"];return;}
  const uint32_t f=[(NBTexture *)d pvrtc];const bool twoBit=f==160 || f==161 || f==164 || f==165;
  const size_t want=pvrtcLevelBytes((uint32_t)z.width,(uint32_t)z.height,twoBit),have=[s length]>o?[s length]-o:0;
  [(NBTexture *)d replacePvrtcRegion:MTLRegionMake2D(dO.x,dO.y,z.width,z.height) mipmapLevel:level slice:slice withBytes:contents+o length:std::min(want,have)];
  return;
 }
 if(scanoutCoverOn() && [(NBTexture *)d surface]) {   // elden-scanout-cover: a copy into an IOSurface, its destination box
  const uint32_t box[4]={(uint32_t)dO.x,(uint32_t)dO.y,(uint32_t)(dO.x+z.width),(uint32_t)(dO.y+z.height)};
  scanoutCoverNote(scanoutCoverKey([(NBTexture *)d surface]),(uint32_t)d.width,(uint32_t)d.height,true,0,true,
                   IOSurfaceGetSeed([(NBTexture *)d surface]),box,self.commandBuffer->traceNumber);
 }
 const std::array<uint64_t,3> size={z.width,z.height,z.depth},b={dO.x,dO.y,dO.z};
 self.commandBuffer->_totalWorkOps++;
 ENCODE([self check:nmb_blit_buffer_to_texture(self.handle,[(NBBuffer *)s handle],o,row,image,size.data(),[(NBTexture *)d handle],slice,level,b.data())
                what:"copyFromBuffer:toTexture:"]);
}
static bool nbIsCombinedDepthStencilFormat(MTLPixelFormat f) {
 return f==MTLPixelFormatDepth32Float_Stencil8 || f==(MTLPixelFormat)255 /* Depth24Unorm_Stencil8 */;
}
- (void)copyFromBuffer:(id<MTLBuffer>)s sourceOffset:(NSUInteger)o sourceBytesPerRow:(NSUInteger)row sourceBytesPerImage:(NSUInteger)image
            sourceSize:(MTLSize)z toTexture:(id<MTLTexture>)d destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)dO options:(MTLBlitOption)options {
 if((options&MTLBlitOptionStencilFromDepthStencil) && d && nbIsCombinedDepthStencilFormat(d.pixelFormat)) {
  [self.commandBuffer refuse:@"copyFromBuffer:toTexture:options: StencilFromDepthStencil unsupported by C bridge"];
  return;
 }
 if((options&MTLBlitOptionRowLinearPVRTC) && [(id)d isKindOfClass:[NBTexture class]] && [(NBTexture *)d pvrtc]) {
  [self.commandBuffer refuse:@"copyFromBuffer:toTexture:options: RowLinearPVRTC unsupported on PVRTC decode path"];
  return;
 }
 [self copyFromBuffer:s sourceOffset:o sourceBytesPerRow:row sourceBytesPerImage:image sourceSize:z
            toTexture:d destinationSlice:slice destinationLevel:level destinationOrigin:dO];
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)z
               toBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)o destinationBytesPerRow:(NSUInteger)row destinationBytesPerImage:(NSUInteger)image {
 if(![self textures:NB_OBJECTS(s) count:1] || ![self buffers:NB_OBJECTS(d) count:1])return;
 [self flushTiledShadowIfDirty:(NBTexture *)s];
 if([(NBBuffer *)d wrapped])self.commandBuffer->_hasNoCopyWrite=YES;
 const std::array<uint64_t,3> a={so.x,so.y,so.z},size={z.width,z.height,z.depth};
 self.commandBuffer->_totalWorkOps++;
 ENCODE([self check:nmb_blit_texture_to_buffer(self.handle,[(NBTexture *)s handle],slice,level,a.data(),size.data(),[(NBBuffer *)d handle],o,row,image)
                what:"copyFromTexture:toBuffer:"]);
}
- (void)copyFromTexture:(id<MTLTexture>)s sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)z
               toBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)o destinationBytesPerRow:(NSUInteger)row destinationBytesPerImage:(NSUInteger)image
                options:(MTLBlitOption)options {
 if((options&MTLBlitOptionStencilFromDepthStencil) && s && nbIsCombinedDepthStencilFormat(s.pixelFormat)) {
  [self.commandBuffer refuse:@"copyFromTexture:toBuffer:options: StencilFromDepthStencil unsupported by C bridge"];
  return;
 }
 [self copyFromTexture:s sourceSlice:slice sourceLevel:level sourceOrigin:so sourceSize:z
              toBuffer:d destinationOffset:o destinationBytesPerRow:row destinationBytesPerImage:image];
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)t {
 if(![self textures:NB_OBJECTS(t) count:1])return;
 [self flushTiledShadowIfDirty:(NBTexture *)t];
 if(NBTexture *root=nbTiledShadowRoot((NBTexture *)t))root->_standingState.store(0,std::memory_order_release);
 // A refusal names the texture's pixel format, type and levels: what decides whether the runtime can filter it.
 const std::string what=[NSString stringWithFormat:@"generateMipmapsForTexture: (pixel format %lu, type %lu, %lu levels)",
                         (unsigned long)t.pixelFormat,(unsigned long)t.textureType,(unsigned long)t.mipmapLevelCount].UTF8String;
 self.commandBuffer->_totalWorkOps++;
 ENCODE([self check:nmb_blit_generate_mipmaps(self.handle,[(NBTexture *)t handle]) what:what.c_str()]);
}
// Layout optimization hints: Turnip/metal2vulkan manages Vulkan image layout transitions automatically, so GPU hints are no-ops;
// explicit CPU-access / synchronize hints flush only the targeted texture if its tiled shadow is currently dirty.
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)t {(void)t;}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l {(void)t;(void)s;(void)l;}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)t {
 if(t && [(id)t isKindOfClass:[NBTexture class]])[self flushTiledShadowIfDirty:(NBTexture *)t];
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l {
 (void)s;(void)l;
 if(t && [(id)t isKindOfClass:[NBTexture class]])[self flushTiledShadowIfDirty:(NBTexture *)t];
}
- (void)synchronizeResource:(id<MTLResource>)r {
 if(r && [(id)r isKindOfClass:[NBTexture class]])[self flushTiledShadowIfDirty:(NBTexture *)r];
}
- (void)synchronizeTexture:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l {
 (void)s;(void)l;
 if(t && [(id)t isKindOfClass:[NBTexture class]])[self flushTiledShadowIfDirty:(NBTexture *)t];
}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier {
 nbSampleCounters(self,sampleBuffer,sampleIndex,barrier);
}
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer inRange:(NSRange)range destinationBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset {
 if(!sampleBuffer || ![(id)sampleBuffer isKindOfClass:[NBCounterSampleBuffer class]]){[self.commandBuffer refuse:@"foreign counter sample buffer"];return;}
 if(!destinationBuffer || ![(id)destinationBuffer isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign resolve destination buffer"];return;}
 NBCounterSampleBuffer *sb=(NBCounterSampleBuffer *)sampleBuffer;
 NBBuffer *dst=(NBBuffer *)destinationBuffer;
 if(!range.length || range.location>sb.sampleCount || range.length>sb.sampleCount-range.location) {
  [self.commandBuffer refuse:@"resolveCounters range out of bounds"];return;
 }
 const size_t bytes=range.length*sizeof(MTLCounterResultTimestamp);
 if(destinationOffset>dst.length || bytes>dst.length-destinationOffset) {
  [self.commandBuffer refuse:@"resolveCounters destination buffer too small"];return;
 }
 [self.commandBuffer own:dst];
 [self.commandBuffer recordCounterResolve:sb range:range destination:dst offset:destinationOffset];
}
@end

static void completed(void *context);
static void scheduled(void *context);
// The display scans the render server's IOSurfaces directly and waits for every GPU fence handed out before a swap arrives. The runtime
// reports Scheduled (and runs the scheduled handlers, from which the render server sends its swap) while a batch is still held in its
// grouping buffer, before any kernel submission; on Apple GPUs Scheduled means the kernel has the work. The render server's command
// buffers that render into IOSurfaces therefore run their scheduled handlers only once Turnip installed the batch in the native FIFO.
using NativeScanoutPending = bool (*)(uint64_t device,uint64_t semaphore,uint64_t value);
static NativeScanoutPending nativeScanoutPending();
// kgate=0 on the boot-args turns the gate off (A/B of its cost; the display then flips unrendered surfaces again).
static bool renderPassQualifiesForLargeMsaaCap(MTLRenderPassDescriptor *d) {
 if(!largeMsaaCap() || !d)return false;
 bool hasResolvedColor=false;
 for(unsigned i=0;i<8;i++) {
  MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[i];
  if(!c.texture)continue;
  if(![(id)c.texture isKindOfClass:[NBTexture class]])return false;
  NBTexture *t=(NBTexture *)c.texture;
  if(!t.msaaCapped)return false;
  if(c.loadAction==MTLLoadActionLoad)return false;
  if(c.storeAction==MTLStoreActionMultisampleResolve) {
   if(!c.resolveTexture || ![(id)c.resolveTexture isKindOfClass:[NBTexture class]])return false;
   hasResolvedColor=true;
  } else if(c.storeAction!=MTLStoreActionDontCare) {
   return false;
  }
 }
 if(!hasResolvedColor)return false;
 for(MTLRenderPassAttachmentDescriptor *ds in @[d.depthAttachment,d.stencilAttachment]) {
  if(!ds.texture)continue;
  if(![(id)ds.texture isKindOfClass:[NBTexture class]])return false;
  NBTexture *t=(NBTexture *)ds.texture;
  if(!t.msaaCapped)return false;
  if(ds.loadAction==MTLLoadActionLoad)return false;
  if(ds.storeAction!=MTLStoreActionDontCare || ds.resolveTexture!=nil)return false;
 }
 return true;
}
// KMD SubmitSurface (ABI 26/27) carries up to 16 distinct surface BOs per batch
// (VK_ELDEN_SURFACE_ACCESS_MAX) and enforces GPU-to-GPU cross-ring (RB1->RB0)
// write-before-read ordering only. Stock IOSurface.kext CPU IOSurfaceLock() does
// NOT wait on NativeAdreno fences or trigger NativeAdrenoVm::acquireImported()
// cache invalidation. Pipelined waitUntilScheduled (_kmdSurfaceSync) is therefore
// safe only for displayable GPU->GPU render-target surfaces (single-plane RGB/XR
// or 'b3a8'), NEVER for planar/YCbCr video surfaces (420f/420v/x420/...) or
// compute-only ShaderWrite surfaces that CPU encoders (AppleJPEG/CMPhoto/
// VideoToolbox/CoreImage) read immediately after waitUntilScheduled.
static bool nbNonDisplaySurface(IOSurfaceRef surface,MTLTextureUsage usage) {
 const uint32_t fmt=IOSurfaceGetPixelFormat(surface);
 if(nbVideoFormat(fmt) || fmt=='2vuy' || fmt=='yuvs' || fmt=='444f' || fmt=='444v' ||
    fmt=='422f' || fmt=='422v' || fmt=='v210')return true;
 if(IOSurfaceGetPlaneCount(surface)>=2 && fmt!=0x62336138)return true;
 if((usage&MTLTextureUsageShaderWrite) && !(usage&MTLTextureUsageRenderTarget))return true;
 return false;
}
static bool writtenSurfacesNeedSyncOnCommit(NSSet *writtenSurfaces) {
 for(NBTexture *texture in writtenSurfaces) {
  IOSurfaceRef surface=texture.surface;
  if(surface && nbNonDisplaySurface(surface,texture.usage))return true;
 }
 return false;
}
static bool writtenSurfacesKmdSynced(NSSet *writtenSurfaces,NSSet *allSurfaces) {
 if(!writtenSurfaces.count)return false;
 for(NBTexture *texture in writtenSurfaces) {
  IOSurfaceRef surface=texture.surface;
  if(!surface || IOSurfaceGetID(surface)==0)return false;
  if(nbNonDisplaySurface(surface,texture.usage))return false;
  NBBuffer *buf=[texture backingBuffer];
  if(!buf || !buf.surfaceAssociated)return false;
 }
 if(allSurfaces.count>16) {
  std::vector<NBBuffer *> distinct;
  distinct.reserve(16);
  for(NBTexture *texture in allSurfaces) {
   NBBuffer *buf=[texture backingBuffer];
   if(!buf || !buf.surfaceAssociated)continue;
   if(std::find(distinct.begin(),distinct.end(),buf)==distinct.end()) {
    if(distinct.size()>=16)return false;
    distinct.push_back(buf);
   }
  }
 }
 return true;
}
static std::mutex gSurfaceExecLock;
static SurfaceSyncPolicy::ProducerWindow gSurfaceExecWindow;
static void recordSurfaceProducerExec(uint64_t now,uint64_t execUs) {
 std::lock_guard<std::mutex> guard(gSurfaceExecLock);
 gSurfaceExecWindow.record(now,execUs);
}
static bool heavySurfaceProducer(uint64_t now) {
 std::lock_guard<std::mutex> guard(gSurfaceExecLock);
 return gSurfaceExecWindow.isHeavy(now);
}
static bool kernelGateOn() {
 static const bool on=[]{size_t n=0;sysctlbyname("kern.bootargs",nullptr,&n,nullptr,0);std::string s(n,'\0');
  if(n && !sysctlbyname("kern.bootargs",s.data(),&n,nullptr,0))return (" "+std::string(s.c_str())+" ").find(" kgate=0 ")==std::string::npos;return true;}();
 return on;
}
// Early completed handlers. The render server starts its next frame from the completed handler of the previous one, so a frame's encoding
// waited for the GPU of the frame before it (interval = GPU time + encode time). The handlers of the server's own render buffers run at submission
// instead; the swap offered by them is held back by the scanout client until the GPU finished everything committed before the offer
// (NBWaitInFlight), and waitUntilCompleted, the resource waits and the real completion work (surface flushes, release) are unchanged.
static bool earlyOn() {return false;}   // reverted: with the handlers early the blur passes read frames that were not finished (i343, i344)
extern "C" void NBWaitInFlight(uint64_t beforeUs);
// ---- NATIVE_METAL_DUMP_CB ----
static float dumpHalf(const uint8_t *p) {__fp16 h;memcpy(&h,p,2);return (float)h;}
// A packed unsigned float of `mantissa` mantissa bits and 5 exponent bits (RG11B10Float's channels).
static float dumpSmallFloat(uint32_t bits,int mantissa) {
 const uint32_t m=bits&((1u<<mantissa)-1),e=bits>>mantissa;
 if(e==31)return m?NAN:INFINITY;
 if(!e)return ldexpf((float)m,-14-mantissa);
 return ldexpf(1.0f+(float)m/(float)(1u<<mantissa),(int)e-15);
}
// A texel of `format` as up to four floats (red first); returns its bytes, 0 for a format not decoded here.
static unsigned dumpTexel(uint32_t format,const uint8_t *p,float c[4],unsigned *channels) {
 uint32_t v=0;
 switch(format) {
  case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Unorm_sRGB: *channels=1;c[0]=p[0]/255.f;return 1;
  case MTLPixelFormatR8Uint: *channels=1;c[0]=p[0];return 1;
  case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Unorm_sRGB: *channels=2;c[0]=p[0]/255.f;c[1]=p[1]/255.f;return 2;
  case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: *channels=4;for(int i=0;i<4;i++)c[i]=p[i]/255.f;return 4;
  case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB:
   *channels=4;c[0]=p[2]/255.f;c[1]=p[1]/255.f;c[2]=p[0]/255.f;c[3]=p[3]/255.f;return 4;
  case MTLPixelFormatR16Unorm: *channels=1;c[0]=*(const uint16_t *)p/65535.f;return 2;
  case MTLPixelFormatR16Uint: *channels=1;c[0]=*(const uint16_t *)p;return 2;
  case MTLPixelFormatRG16Unorm: *channels=2;for(int i=0;i<2;i++)c[i]=((const uint16_t *)p)[i]/65535.f;return 4;
  case MTLPixelFormatRGBA16Unorm: *channels=4;for(int i=0;i<4;i++)c[i]=((const uint16_t *)p)[i]/65535.f;return 8;
  case MTLPixelFormatR16Float: *channels=1;c[0]=dumpHalf(p);return 2;
  case MTLPixelFormatRG16Float: *channels=2;for(int i=0;i<2;i++)c[i]=dumpHalf(p+2*i);return 4;
  case MTLPixelFormatRGBA16Float: *channels=4;for(int i=0;i<4;i++)c[i]=dumpHalf(p+2*i);return 8;
  case MTLPixelFormatR32Float: case MTLPixelFormatDepth32Float: *channels=1;memcpy(c,p,4);return 4;
  case MTLPixelFormatR32Uint: *channels=1;memcpy(&v,p,4);c[0]=(float)v;return 4;
  case MTLPixelFormatRG32Float: *channels=2;memcpy(c,p,8);return 8;
  case MTLPixelFormatRGBA32Float: *channels=4;memcpy(c,p,16);return 16;
  case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatBGR10A2Unorm: {
   memcpy(&v,p,4);*channels=4;const bool bgr=format==MTLPixelFormatBGR10A2Unorm;
   c[bgr?2:0]=(v&1023)/1023.f;c[1]=((v>>10)&1023)/1023.f;c[bgr?0:2]=((v>>20)&1023)/1023.f;c[3]=(v>>30)/3.f;return 4;
  }
  case MTLPixelFormatRG11B10Float:
   memcpy(&v,p,4);*channels=3;c[0]=dumpSmallFloat(v&0x7ff,6);c[1]=dumpSmallFloat((v>>11)&0x7ff,6);c[2]=dumpSmallFloat(v>>22,5);return 4;
  case MTLPixelFormatRGB9E5Float: {
   memcpy(&v,p,4);*channels=3;const int e=(int)(v>>27)-24;
   c[0]=ldexpf((float)(v&511),e);c[1]=ldexpf((float)((v>>9)&511),e);c[2]=ldexpf((float)((v>>18)&511),e);return 4;
  }
  default: return 0;
 }
}
static void dumpWrite(const char *format,...) {
 va_list args;va_start(args,format);char *text=nullptr;
 const int length=vasprintf(&text,format,args);va_end(args);
 if(length<0 || !text)return;
 fwrite(text,1,(size_t)length,stderr);
 static const bool file=getenv("NATIVE_METAL_DUMP_FILE")!=nullptr;
 if(file && !gCacheRoot.empty()) {
  static std::mutex lock;
  static int fd=-1;
  static size_t written=0;
  static bool stopped=false;
  std::lock_guard<std::mutex> hold(lock);
  if(!stopped) {
   if(fd<0)fd=open((gCacheRoot+"/command-buffer.log").c_str(),O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);
   constexpr size_t limit=2*1024*1024;
   const char capped[]="native-metal dump capture limit reached\n";
   const bool fits=(size_t)length<=limit-sizeof capped-written;
   const char *data=fits?text:capped;
   size_t left=fits?(size_t)length:sizeof capped-1;
   while(fd>=0 && left) {
    const ssize_t n=write(fd,data,left);
    if(n<0 && errno==EINTR)continue;
    if(n<=0){close(fd);fd=-1;stopped=true;break;}
    written+=(size_t)n;data+=n;left-=(size_t)n;
   }
   if(!fits && fd>=0){close(fd);fd=-1;stopped=true;}
  }
 }
 static const bool unified=[]{const char *value=getenv("NATIVE_METAL_DUMP_LOG");return value && !strcmp(value,"1");}();
 if(unified) {
  static std::atomic<uint64_t> sequence;
  const uint64_t entry=sequence.fetch_add(1)+1;
  const size_t parts=((size_t)length+511)/512;
  for(size_t part=0;part<parts;++part) {
   const size_t at=part*512;
   std::string chunk(text+at,std::min<size_t>(512,(size_t)length-at));
   os_log(OS_LOG_DEFAULT,"NativeAdrenoMetal CB dump %llu %zu/%zu: %{public}s",(unsigned long long)entry,part+1,parts,chunk.c_str());
  }
 }
 free(text);
}
static void dumpShaderFunction(NBFunction *function) {
 static NSArray<NSString *> *wanted=[]{
  const char *value=getenv("NATIVE_METAL_DUMP_FUNCTIONS");
  return value?[@(value) componentsSeparatedByString:@","]:@[];
 }();
 NSString *name=function.sourceName?:function.name;
 bool selected=false;
 for(NSString *prefix in wanted)if(prefix.length && ([prefix isEqualToString:@"all"] || [name containsString:prefix])){selected=true;break;}
 if(!selected)return;
 static std::mutex lock;static std::unordered_set<std::string> seen;static uint64_t sequence;
 const std::string key=std::to_string((uintptr_t)function.library.bytes)+":"+(name.UTF8String?:"");
 uint64_t entry;
 {std::lock_guard<std::mutex> guard(lock);if(!seen.insert(key).second)return;entry=++sequence;}
 NSData *data=functionBitcode(function);
 if(!data.length || data.length>512*1024){dumpWrite("native-metal dump function %llu %s: unavailable (%lu bytes)\n",
     (unsigned long long)entry,name.UTF8String,(unsigned long)data.length);return;}
 NSString *encoded=[data base64EncodedStringWithOptions:0];
 dumpWrite("native-metal dump function %llu %s: %s\n",(unsigned long long)entry,name.UTF8String,encoded.UTF8String);
}
static void dumpPrint(uint64_t appIndex,NSDictionary *read) {
 NSDictionary *t=read[@"target"];NBTexture *texture=t[@"texture"];const NmbTextureDescriptor d=texture.descriptor;
 NSString *encoder=t[@"encoder"];
 char head[400];
 snprintf(head,sizeof head,"native-metal dump cb %llu: %s%s%s%s texture %s@%p %llux%llu f%llu L%lu S%lu",(unsigned long long)appIndex,
          [t[@"where"] UTF8String],encoder?" (":"",encoder?encoder.UTF8String:"",encoder?")":"",texture.label.length?texture.label.UTF8String:"-",
          (__bridge void *)texture,
          (unsigned long long)d.width,(unsigned long long)d.height,(unsigned long long)d.format,
          (unsigned long)[t[@"level"] unsignedIntegerValue],(unsigned long)[t[@"slice"] unsignedIntegerValue]);
 if(read[@"skip"]){dumpWrite("%s: %s\n",head,[read[@"skip"] UTF8String]);return;}
 const unsigned w=[read[@"w"] unsignedIntValue],rows=[read[@"rows"] unsignedIntValue],bpp=[read[@"bpp"] unsignedIntValue];
 const uint32_t format=[read[@"format"] unsignedIntValue];
 const uint8_t *bytes=(const uint8_t *)[(id<MTLBuffer>)read[@"buffer"] contents];
 if(!bytes){dumpWrite("%s: no readback contents\n",head);return;}
 double sum[4]={},lo[4]={INFINITY,INFINITY,INFINITY,INFINITY},hi[4]={-INFINITY,-INFINITY,-INFINITY,-INFINITY};
 uint64_t finite[4]={},nans=0,infs=0,black=0,texels=0;unsigned channels=1;
 double cell[8][32]={};uint32_t cellCount[8][32]={},cellNan[8][32]={},cellLit[8][32]={};
 for(unsigned r=0;r<rows;r++)for(unsigned x=0;x<w;x++) {
  float c[4]={};dumpTexel(format,bytes+((size_t)r*w+x)*bpp,c,&channels);
  bool nan=false,zero=true;double light=0;unsigned lit=0;
  for(unsigned i=0;i<channels;i++) {
   if(std::isnan(c[i])){nan=true;continue;}
   if(std::isinf(c[i])){infs++;continue;}
   sum[i]+=c[i];finite[i]++;lo[i]=std::min(lo[i],(double)c[i]);hi[i]=std::max(hi[i],(double)c[i]);
   if(c[i]!=0)zero=false;
   if(i<3){light+=c[i];lit++;}
  }
  nans+=nan;texels++;black+=zero && !nan;
  const unsigned gy=std::min(7u,r*8/rows),gx=std::min(31u,x*32/w);
  cellCount[gy][gx]++;cellNan[gy][gx]+=nan;
  if(lit){cell[gy][gx]+=light/lit;if(!zero)cellLit[gy][gx]++;}
 }
 std::string line=head;char part[120];
 for(unsigned i=0;i<channels;i++) {
  if(!finite[i]){snprintf(part,sizeof part," c%u none finite",i);line+=part;continue;}
  snprintf(part,sizeof part," c%u %.4g..%.4g mean %.4g",i,lo[i],hi[i],sum[i]/finite[i]);line+=part;
 }
 snprintf(part,sizeof part,"; nan %llu inf %llu black %.1f%% of %llu",(unsigned long long)nans,(unsigned long long)infs,
          texels?100.0*black/texels:0.0,(unsigned long long)texels);line+=part;
 dumpWrite("%s\n",line.c_str());
 for(unsigned gy=0;gy<8;gy++) {
  char grid[33]={};
  for(unsigned gx=0;gx<32;gx++) {
   const uint32_t n=cellCount[gy][gx];const double mean=n?cell[gy][gx]/n:0;
   grid[gx]=!n?' ':cellNan[gy][gx]?'!':!cellLit[gy][gx]?'.':mean>1?'+':mean<0?'-':(char)('0'+std::min(9,(int)(mean*10)));
  }
  dumpWrite("native-metal dump cb %llu:   |%s|\n",(unsigned long long)appIndex,grid);
 }
 // NATIVE_METAL_DUMP_IMAGE: the whole texture, its rows top down as the format stores them, in base64 lines of 6 KiB.
 if([read[@"image"] boolValue]) {
  NSString *text=[[NSData dataWithBytesNoCopy:(void *)bytes length:(NSUInteger)rows*w*bpp freeWhenDone:NO] base64EncodedStringWithOptions:0];
  const NSUInteger part=8192,parts=(text.length+part-1)/part;
  for(NSUInteger i=0;i<parts;i++)
   dumpWrite("native-metal dump image cb %llu: %s|%ux%u f%u bpp %u|%lu/%lu|%s\n",(unsigned long long)appIndex,[t[@"where"] UTF8String],w,rows,format,bpp,
           (unsigned long)i+1,(unsigned long)parts,[text substringWithRange:NSMakeRange(i*part,std::min(part,text.length-i*part))].UTF8String);
 }
}
// NATIVE_METAL_DUMP_IMAGE=WHERE[,WHERE...]: the NATIVE_METAL_DUMP_CB targets whose place ("pass 7 color 0", "kernel 2 texture 1")
// contains one of these are read back whole and written out (dumpPrint); "all" names every one.
static bool dumpImageWanted(NSString *where) {
 static NSArray<NSString *> *wanted=[]{
  const char *v=getenv("NATIVE_METAL_DUMP_IMAGE");
  return v?[@(v) componentsSeparatedByString:@","]:@[];
 }();
 for(NSString *w in wanted)if(w.length && ([w isEqualToString:@"all"] || [where containsString:w]))return true;
 return false;
}
static NSArray *dumpEncodeReads(NBCommandBuffer *commands,NSArray *targets) {
 id<MTLBlitCommandEncoder> blit=[(id<MTLCommandBuffer>)commands blitCommandEncoder];
 NSMutableArray *reads=[NSMutableArray array];
 for(NSDictionary *t in targets) {
  NBTexture *texture=t[@"texture"];const NmbTextureDescriptor d=texture.descriptor;
  const NSUInteger level=[t[@"level"] unsignedIntegerValue],slice=[t[@"slice"] unsignedIntegerValue];
  float c[4];unsigned channels=0;const uint8_t zero[16]={};
  const unsigned bpp=texture.pvrtc?0:dumpTexel((uint32_t)d.format,zero,c,&channels);
  NSString *skip=!bpp?@"format not read back":d.samples>1?@"multisampled":d.type==MTLTextureType3D?@"3D":
                 texture.storageMode==MTLStorageModeMemoryless?@"memoryless":
                 dumpAtPassEnd() && t[@"store"] && [t[@"store"] unsignedIntegerValue]==MTLStoreActionDontCare?@"store action DontCare":nil;
  if(skip){[reads addObject:@{@"target":t,@"skip":skip}];continue;}
  const NSUInteger w=std::max<NSUInteger>(1,(NSUInteger)d.width>>level),h=std::max<NSUInteger>(1,(NSUInteger)d.height>>level);
  const bool image=dumpImageWanted(t[@"where"]);
  const NSUInteger rows=image?h:std::min<NSUInteger>(h,64),rowBytes=w*bpp;
  id<MTLBuffer> buffer=[gDeviceObject newBufferWithLength:rowBytes*rows options:MTLResourceStorageModeShared];
  if(!buffer){[reads addObject:@{@"target":t,@"skip":@"no readback buffer"}];continue;}
  for(NSUInteger r=0;r<rows;r++)
   [blit copyFromTexture:(id<MTLTexture>)texture sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0,(2*r+1)*h/(2*rows),0)
              sourceSize:MTLSizeMake(w,1,1) toBuffer:buffer destinationOffset:r*rowBytes destinationBytesPerRow:rowBytes
              destinationBytesPerImage:rowBytes];
  [reads addObject:@{@"target":t,@"buffer":buffer,@"w":@(w),@"rows":@(rows),@"bpp":@(bpp),@"format":@((uint32_t)d.format),@"image":@(image)}];
 }
 [blit endEncoding];
 return reads;
}
// Snapshot a stored attachment immediately after its encoder, before heap reuse or a later pass can overwrite it.
static void dumpPassSnapshot(NBCommandBuffer *commands,NSArray *targets) {
 if(dumpOnly())targets=[targets filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSDictionary *t,NSDictionary *bindings){(void)bindings;
  return dumpImageWanted(t[@"where"]);
 }]];
 if(!targets.count)return;
 if(!commands.dumpPassReads)commands.dumpPassReads=[NSMutableArray array];
 [commands.dumpPassReads addObjectsFromArray:dumpEncodeReads(commands,targets)];
}
// The readback of `source`'s targets, by a command buffer of the plugin's own committed after it on its queue.
static void dumpReadback(NBCommandBuffer *source,uint64_t appIndex) {
 NSArray *targets=[source.dumpTargets copy];
 if(dumpOnly())targets=[targets filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSDictionary *t,NSDictionary *bindings){(void)bindings;
  return dumpImageWanted(t[@"where"]);
 }]];
 else dumpWrite("native-metal dump cb %llu: %lu targets, %u passes, %u kernels%s\n",(unsigned long long)appIndex,
              (unsigned long)targets.count,source.dumpPasses,source.dumpKernels,dumpAtPassEnd()?"; pass snapshots":"");
 for(NSString *line in source.dumpLog)dumpWrite("native-metal dump cb %llu: %s\n",(unsigned long long)appIndex,line.UTF8String);
 if(dumpAtPassEnd() || !targets.count)return;
 NBCommandBuffer *readback=(NBCommandBuffer *)[(id<MTLCommandQueue>)source.queue commandBuffer];
 if(!readback)return;
 readback.dumpReadback=YES;
 NSArray *reads=dumpEncodeReads(readback,targets);
 [(id<MTLCommandBuffer>)readback addCompletedHandler:^(id<MTLCommandBuffer> done) {
  if(done.error){dumpWrite("native-metal dump cb %llu: readback failed: %s\n",(unsigned long long)appIndex,
                         done.error.localizedDescription.UTF8String);return;}
  for(NSDictionary *read in reads)dumpPrint(appIndex,read);
 }];
 [(id<MTLCommandBuffer>)readback commit];
}

// Retain the surface's colour-space description and serialized-property hash with each sample.
// ---- bili black video (Root-413/414): where the picture is lost, in client processes only ----
// A surface's plane as the CPU sees it now: its format, the plane's size and rows, 4 bytes at its centre and the mean of 64 bytes spread
// over its rows (all 16 / 128: a video-range black frame; 0: never written). Read-only lock; nothing is written.
struct NBPlaneSample {uint32_t format,width,height,planes;size_t row;uint8_t centre[4];uint32_t mean;bool ok;};
static NBPlaneSample samplePlane(IOSurfaceRef surface,size_t plane) {
 NBPlaneSample out={};if(!surface)return out;
 out.format=IOSurfaceGetPixelFormat(surface);out.planes=(uint32_t)IOSurfaceGetPlaneCount(surface);
 const bool planar=out.planes>0;if(planar && plane>=out.planes)return out;
 if(IOSurfaceLock(surface,kIOSurfaceLockReadOnly,nullptr)!=0)return out;   // kIOReturnSuccess
 const uint8_t *base=(const uint8_t *)(planar?IOSurfaceGetBaseAddressOfPlane(surface,plane):IOSurfaceGetBaseAddress(surface));
 out.width=(uint32_t)(planar?IOSurfaceGetWidthOfPlane(surface,plane):IOSurfaceGetWidth(surface));
 out.height=(uint32_t)(planar?IOSurfaceGetHeightOfPlane(surface,plane):IOSurfaceGetHeight(surface));
 out.row=planar?IOSurfaceGetBytesPerRowOfPlane(surface,plane):IOSurfaceGetBytesPerRow(surface);
 const size_t element=planar?IOSurfaceGetBytesPerElementOfPlane(surface,plane):IOSurfaceGetBytesPerElement(surface);
 if(base && out.width && out.height && out.row && element) {
  const uint8_t *c=base+(size_t)(out.height/2)*out.row+(size_t)(out.width/2)*element;
  memcpy(out.centre,c,element<4?element:4);
  uint32_t sum=0;
  for(uint32_t k=0;k<64;k++)sum+=base[(size_t)(out.height*k/64)*out.row+(size_t)(out.width*k/64)*element];
  out.mean=sum/64;out.ok=true;
 }
 IOSurfaceUnlock(surface,kIOSurfaceLockReadOnly,nullptr);
 return out;
}
static bool nbVideoFormat(uint32_t f) {
 return f=='420v' || f=='420f' || f=='x420' || f=='x422' || f=='xf20' || f=='&8v0' || f=='&8f0' || f=='&xv0' || f=='&xf0' || f=='sv2f' || f=='y420';
}
static void nbFourCC(uint32_t f,char out[5]) {
 for(int i=0;i<4;i++){const char c=(char)((f>>(24-8*i))&0xff);out[i]=c>=32 && c<127?c:'.';}
 out[4]=0;
}
// One line per surface: "<tag> s<id> <fourcc> p<plane>/<planes> <w>x<h> r<row> c<centre bytes> m<mean>".
static void kernelPlane(const char *tag,IOSurfaceRef surface,size_t plane,uint32_t metalFormat) {
 const NBPlaneSample a=samplePlane(surface,plane);char f[5];nbFourCC(a.format,f);
 kernelLine("%s s%u %s p%zu/%u %ux%u r%zu f%u c%02x%02x%02x%02x m%u%s",tag,surface?IOSurfaceGetID(surface):0,f,plane,a.planes,a.width,a.height,
            a.row,metalFormat,a.centre[0],a.centre[1],a.centre[2],a.centre[3],a.mean,a.ok?"":" unread");
}
// Once a second, while the process has committed command buffers: each in flight is checked by watchdogAt: (no GPU work, no wait).
static void startScheduleWatchdog() {
 static dispatch_once_t once;
 dispatch_once(&once,^{
  dispatch_source_t timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
  dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,(int64_t)NSEC_PER_SEC),NSEC_PER_SEC,NSEC_PER_SEC/4);
  dispatch_source_set_event_handler(timer,^{
   NSArray *pending;@synchronized(gInFlight){pending=gInFlight.allObjects;}
   const uint64_t now=nowUs();
   for(id commandBuffer in pending)[(NBCommandBuffer *)commandBuffer watchdogAt:now];
  });
  dispatch_resume(timer);   // lives as long as the process
 });
}
@implementation NBCommandBuffer
// IOGPUMetalCommandBuffer's userDictionary: a mutable dictionary per command buffer, which MPS keeps its per-buffer state in (nil lost it).
static char kUserDictionaryKey;
- (id)userDictionary {
 @synchronized(self) {
  NSMutableDictionary *dictionary=objc_getAssociatedObject(self,&kUserDictionaryKey);
  if(!dictionary){dictionary=[NSMutableDictionary dictionary];objc_setAssociatedObject(self,&kUserDictionaryKey,dictionary,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
  return dictionary;
 }
}
// iPadOS 27: QuartzCore names the tasks a command buffer works for (GPU time attribution), on every buffer; there is no such accounting here.
- (void)setResponsibleTaskIDs:(const void *)ids count:(NSUInteger)count {(void)ids;(void)count;}
- (instancetype)init {
 if((self=[super init])) {
  _scheduledHandlers=[NSMutableArray array];_completedHandlers=[NSMutableArray array];
  _presentHandlers=[NSMutableArray array];
  _surfaces=[NSMutableSet set];_writtenSurfaces=[NSMutableSet set];_resourceOwners=[NSMutableSet set];
  _dirtyTiledShadows=[NSMutableSet set];
  _residencySets=[NSMutableSet set];_residencyMutation.store(0,std::memory_order_relaxed);
  _scheduledAtUs.store(0,std::memory_order_relaxed);
  _encoderOrdinalNext=0;_totalWorkOps=0;
  _handlers=dispatch_group_create();_schedulingHandlers=dispatch_group_create();
 }
 if(self) {
  traceNumber=++gFrameNumber;createdUs=nowUs();
  if(traceWanted()){createCpu=threadCpuUs();createTid=threadIdLow();}
  earlyEligible=isRenderServer();
  if(earlyEligible){captureCompositorSchedReference();traceThread(1);}
  frontStage(traceNumber,0,1);
 }
 return self;
}
- (void)unregisterCounterWriters {
 std::vector<NBSampleRecord> samples;
 {std::lock_guard<std::mutex> guard(_tier2Lock);samples.swap(_counterSamples);_counterResolves.clear();}
 for(const NBSampleRecord &r:samples)[r.buffer removePendingWriter:self];
}
- (void)dealloc {DetailSpan timing(17,(uintptr_t)_handle);[self unregisterCounterWriters];[self disown];nmb_command_buffer_release(_handle);}
- (void)useResidencySet:(id<MTLResidencySet>)residencySet {
 if(!residencySet)return;
 if(![(id)residencySet isKindOfClass:[NBResidencySet class]]){[self refuse:@"foreign residency set"];return;}
 if(self.committed){[self refuse:@"useResidencySet: after commit"];return;}
 std::lock_guard<std::mutex> guard(_tier2Lock);
 [_residencySets addObject:(NBResidencySet *)residencySet];
 _residencyMutation.fetch_add(1,std::memory_order_release);
}
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])residencySets count:(NSUInteger)count {
 if(!residencySets || !count)return;
 for(NSUInteger i=0;i<count;i++)[self useResidencySet:residencySets[i]];
}
- (void)applyResidencySetsToEncoder:(id)encoderObj {
 if(!encoderObj)return;
 const uint64_t cbMut=_residencyMutation.load(std::memory_order_acquire);
 const uint64_t qMut=_queue?_queue->_residencyMutation.load(std::memory_order_acquire):0;
 if(cbMut==0 && qMut==0)return;
 NBEncoder *encoder=(NBEncoder *)encoderObj;
 const bool isCompute=[encoder isKindOfClass:[NBComputeEncoder class]];
 const bool isRender=!isCompute && [encoder isKindOfClass:[NBRenderEncoder class]];
 if(!isCompute && !isRender)return;
 uint64_t qSnapMut=0;
 NSArray<NBResidencySet *> *queueSets=_queue?[_queue residencySetsSnapshot:&qSnapMut]:nil;
 NSArray<NBResidencySet *> *cbSets=nil;
 {
  std::lock_guard<std::mutex> guard(_tier2Lock);
  if(_residencySets.count)cbSets=_residencySets.allObjects;
 }
 const NSUInteger totalSets=queueSets.count+cbSets.count;
 if(!totalSets)return;
 uint64_t key=(qSnapMut*0x9e3779b97f4a7c15ull)^(cbMut*0xbf58476d1ce4e5b9ull)^(uint64_t)totalSets;
 auto mix=[&](NBResidencySet *rs) {
  const uint64_t ptr=(uint64_t)(uintptr_t)(__bridge const void *)rs;
  const uint64_t gen=[rs generation];
  key^=(ptr*0x94d049bb133111ebull)^(gen*0x2545f4914f6cdd1dull);
  key=(key<<13)|(key>>51);
 };
 for(NBResidencySet *rs in queueSets)mix(rs);
 for(NBResidencySet *rs in cbSets)mix(rs);
 if(encoder->_residencyKey==key && encoder->_residencySetCount==totalSets)return;
 encoder->_residencyKey=key;
 encoder->_residencySetCount=totalSets;
 const MTLRenderStages allStages=(MTLRenderStages)(MTLRenderStageVertex|MTLRenderStageFragment|MTLRenderStageTile|(1u<<3)|(1u<<4));
 std::unordered_set<const void *> visitedSets;
 static Class heapCls=nullptr,icbCls=nullptr;
 if(!heapCls)heapCls=objc_getClass("NBHeap");
 if(!icbCls)icbCls=objc_getClass("NBIcb");
 if(!encoder->_residencyApplied)encoder->_residencyApplied=[NSMutableSet set];
 auto applySet=[&](NBResidencySet *rs) {
  if(!rs || !visitedSets.insert((__bridge const void *)rs).second)return;
  NSArray<id<MTLAllocation>> *allocs=[rs committedSnapshot:nullptr];
  for(id alloc in allocs) {
   if([encoder->_residencyApplied containsObject:alloc])continue;
   [encoder->_residencyApplied addObject:alloc];
   if(heapCls && [alloc isKindOfClass:heapCls]) {
    if(isCompute)[(NBComputeEncoder *)encoder useHeap:(id<MTLHeap>)alloc];
    else [(NBRenderEncoder *)encoder useHeap:(id<MTLHeap>)alloc stages:allStages];
   } else if([alloc isKindOfClass:[NBBuffer class]] || (icbCls && [alloc isKindOfClass:icbCls])) {
    const MTLResourceUsage usage=MTLResourceUsageRead|MTLResourceUsageWrite;
    if(isCompute)[(NBComputeEncoder *)encoder useResource:(id<MTLResource>)alloc usage:usage];
    else [(NBRenderEncoder *)encoder useResource:(id<MTLResource>)alloc usage:usage stages:allStages];
   } else if([alloc isKindOfClass:[NBTexture class]]) {
    NBTexture *tex=(NBTexture *)alloc;
    if(tex.storageMode==MTLStorageModeMemoryless)continue;
    const MTLResourceUsage usage=MTLResourceUsageRead|((tex.usage&MTLTextureUsageShaderWrite)?MTLResourceUsageWrite:0);
    if(isCompute)[(NBComputeEncoder *)encoder useResource:(id<MTLResource>)tex usage:usage];
    else [(NBRenderEncoder *)encoder useResource:(id<MTLResource>)tex usage:usage stages:allStages];
   }
  }
 };
 for(NBResidencySet *rs in queueSets)applySet(rs);
 for(NBResidencySet *rs in cbSets)applySet(rs);
}
- (void)recordCounterSample:(NBCounterSampleBuffer *)buffer atIndex:(NSUInteger)index encoderOrdinal:(uint32_t)ord
           encoderStartWork:(uint32_t)startWork workBefore:(uint32_t)workBefore boundaryKind:(uint8_t)kind {
 if(!buffer)return;
 [self own:buffer];
 [buffer addPendingWriter:self];
 std::lock_guard<std::mutex> guard(_tier2Lock);
 _counterSamples.push_back({buffer,index,ord,startWork,workBefore,kind});
}
- (void)recordCounterResolve:(NBCounterSampleBuffer *)buffer range:(NSRange)range destination:(NBBuffer *)dst offset:(NSUInteger)offset {
 if(!buffer || !dst)return;
 [self own:buffer];
 [self own:dst];
 std::lock_guard<std::mutex> guard(_tier2Lock);
 _counterResolves.push_back({buffer,range,dst,offset});
}
- (void)finalizeCounterSamples {
 std::vector<NBSampleRecord> samples;
 std::vector<NBResolveRecord> resolves;
 {
  std::lock_guard<std::mutex> guard(_tier2Lock);
  samples.swap(_counterSamples);
  resolves.swap(_counterResolves);
 }
 if(samples.empty() && resolves.empty())return;
 const bool ok=!self.failedLocally && _handle && nmb_command_buffer_status(_handle)==MTLCommandBufferStatusCompleted;
 if(ok && !samples.empty()) {
  uint64_t gpuNs[2]={0,0};
  bool hasGpu=nmb_command_buffer_gpu_time_nanos(_handle,gpuNs);
  if(!hasGpu || gpuNs[0]==0) {
   uint64_t cpuNs=0,gpuNow=0;
   if(gDevice && nmb_device_sample_timestamps(gDevice,&cpuNs,&gpuNow) && gpuNow>0) {
    gpuNs[0]=gpuNow;gpuNs[1]=gpuNow;
   } else {
    const uint64_t mono=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    gpuNs[0]=mono?mono:1;gpuNs[1]=gpuNs[0];
   }
  }
  const uint64_t tStart=gpuNs[0];
  const uint64_t tEnd=gpuNs[1]>=tStart?gpuNs[1]:tStart;
  const uint64_t span=tEnd-tStart;
  if(samples.size()==1) {
   const uint64_t ts=samples[0].boundaryKind==0?tStart:tEnd;
   [samples[0].buffer writeTimestamp:ts atIndex:samples[0].index];
  } else {
   std::vector<uint64_t> units(samples.size(),0);
   uint64_t prevUnit=0;
   for(size_t i=0;i<samples.size();i++) {
    const NBSampleRecord &r=samples[i];
    const uint64_t bonus=r.boundaryKind==0?0u:(r.boundaryKind==4?2u:1u);
    uint64_t u=(uint64_t)r.workBefore*4u+(uint64_t)r.encoderOrdinal*2u+bonus;
    if(i>0 && u<prevUnit)u=prevUnit;
    units[i]=u;prevUnit=u;
   }
   const uint64_t minUnit=units.front();
   const uint64_t maxUnit=units.back();
   uint64_t prevTs=tStart;
   for(size_t i=0;i<samples.size();i++) {
    uint64_t ts=tStart;
    if(maxUnit>minUnit) {
     ts=tStart+(uint64_t)((__uint128_t)span*(units[i]-minUnit)/(maxUnit-minUnit));
    } else if(samples.size()>1) {
     ts=tStart+(uint64_t)((__uint128_t)span*i/(samples.size()-1));
    }
    if(ts<prevTs)ts=prevTs;
    if(ts>tEnd)ts=tEnd;
    prevTs=ts;
    [samples[i].buffer writeTimestamp:ts atIndex:samples[i].index];
   }
  }
 }
 if(ok) {
  for(const NBResolveRecord &r:resolves) {
   void *contents=[r.destination contents];
   if(contents && r.destinationOffset<=r.destination.length &&
      r.range.length*sizeof(MTLCounterResultTimestamp)<=r.destination.length-r.destinationOffset) {
    [r.buffer copySamplesInRange:r.range toBytes:(uint8_t *)contents+r.destinationOffset];
   }
  }
 }
 for(const NBSampleRecord &r:samples)[r.buffer removePendingWriter:self];
}
- (void)attachLinearPassSampleBuffers:(id)attachments forEncoder:(NBEncoder *)encoder {
 if(!attachments || !encoder)return;
 for(NSUInteger i=0;i<4;i++) {
  id att=nil;
  @try{att=attachments[i];}@catch(...){break;}
  if(!att)continue;
  id sb=[att respondsToSelector:@selector(sampleBuffer)]?[att performSelector:@selector(sampleBuffer)]:nil;
  if(!sb)continue;
  if(![sb isKindOfClass:[NBCounterSampleBuffer class]]){[self refuse:@"foreign counter sample buffer"];continue;}
  NBCounterSampleBuffer *buf=(NBCounterSampleBuffer *)sb;
  const NSUInteger startIdx=((NSUInteger (*)(id,SEL))objc_msgSend)(att,@selector(startOfEncoderSampleIndex));
  const NSUInteger endIdx=((NSUInteger (*)(id,SEL))objc_msgSend)(att,@selector(endOfEncoderSampleIndex));
  if(startIdx!=MTLCounterDontSample) {
   if(startIdx>=buf.sampleCount){[self refuse:@"startOfEncoderSampleIndex out of bounds"];continue;}
   [self recordCounterSample:buf atIndex:startIdx encoderOrdinal:encoder->_encoderOrdinal
            encoderStartWork:encoder->_encoderStartWork workBefore:_totalWorkOps boundaryKind:0];
  }
  if(endIdx!=MTLCounterDontSample) {
   if(endIdx>=buf.sampleCount){[self refuse:@"endOfEncoderSampleIndex out of bounds"];continue;}
   encoder->_endSamples.push_back({buf,endIdx,4});
  }
 }
}
- (void)attachRenderPassSampleBuffers:(MTLRenderPassSampleBufferAttachmentDescriptorArray *)attachments forEncoder:(NBEncoder *)encoder {
 if(!attachments || !encoder)return;
 for(NSUInteger i=0;i<4;i++) {
  MTLRenderPassSampleBufferAttachmentDescriptor *att=nil;
  @try{att=attachments[i];}@catch(...){break;}
  if(!att || !att.sampleBuffer)continue;
  if(![(id)att.sampleBuffer isKindOfClass:[NBCounterSampleBuffer class]]){[self refuse:@"foreign counter sample buffer"];continue;}
  NBCounterSampleBuffer *buf=(NBCounterSampleBuffer *)att.sampleBuffer;
  const NSUInteger sv=att.startOfVertexSampleIndex,ev=att.endOfVertexSampleIndex;
  const NSUInteger sf=att.startOfFragmentSampleIndex,ef=att.endOfFragmentSampleIndex;
  if(sv!=MTLCounterDontSample) {
   if(sv>=buf.sampleCount){[self refuse:@"startOfVertexSampleIndex out of bounds"];continue;}
   [self recordCounterSample:buf atIndex:sv encoderOrdinal:encoder->_encoderOrdinal
            encoderStartWork:encoder->_encoderStartWork workBefore:_totalWorkOps boundaryKind:0];
  }
  if(ev!=MTLCounterDontSample) {
   if(ev>=buf.sampleCount){[self refuse:@"endOfVertexSampleIndex out of bounds"];continue;}
   encoder->_endSamples.push_back({buf,ev,2});
  }
  if(sf!=MTLCounterDontSample) {
   if(sf>=buf.sampleCount){[self refuse:@"startOfFragmentSampleIndex out of bounds"];continue;}
   encoder->_endSamples.push_back({buf,sf,3});
  }
  if(ef!=MTLCounterDontSample) {
   if(ef>=buf.sampleCount){[self refuse:@"endOfFragmentSampleIndex out of bounds"];continue;}
   encoder->_endSamples.push_back({buf,ef,4});
  }
 }
}
- (void)own:(id)resource {
 const NSUInteger before=_resourceOwners.count;
 [_resourceOwners addObject:resource];
 if(_resourceOwners.count!=before) {
  if([(NBObject *)resource purgeHold:YES])noteLateUse();
  if(gCountsSurfaceUse && [resource isKindOfClass:[NBTexture class]]) {
   IOSurfaceRef surface=((NBTexture *)resource).surface;
   if(surface) {
    std::lock_guard<std::mutex> guard(surfaceUseLock);
    if(std::find(countedSurfaces.begin(),countedSurfaces.end(),surface)==countedSurfaces.end()) {
     countedSurfaces.push_back((IOSurfaceRef)CFRetain(surface));
     IOSurfaceIncrementUseCount(surface);
    }
   }
  }
 }
}
// Idempotent early release of counted IOSurface in-use pins (must run BEFORE waking waitUntilScheduled
// waiters so IOSurfaceIsInUse() sees the just-completed surface as free immediately).
- (void)releaseCountedSurfaces {
 std::vector<IOSurfaceRef> releaseSurfaces;
 {
  std::lock_guard<std::mutex> guard(surfaceUseLock);
  releaseSurfaces.swap(countedSurfaces);
 }
 for(IOSurfaceRef surface:releaseSurfaces) {
  IOSurfaceDecrementUseCount(surface);
  CFRelease(surface);
 }
}
// The resources go: the command buffer completed, was refused, or was released without a commit.
- (void)disown {
 for(NBObject *resource in _resourceOwners)[resource purgeHold:NO];
 [_resourceOwners removeAllObjects];
 [self releaseCountedSurfaces];
}
- (void)watchTexture:(NBTexture *)texture {
 const uint8_t *bytes=texture.surface?(const uint8_t *)IOSurfaceGetBaseAddress(texture.surface):(const uint8_t *)texture.buffer.wrapped;
 const size_t length=(size_t)texture.rowBytes*(size_t)texture.descriptor.height;
 if(!bytes || !length || length>(1u<<20) || self.committed)return;
 if(!_sampled)_sampled=[NSMutableSet set];
 if([_sampled containsObject:texture])return;
 [_sampled addObject:texture];
 watched.push_back({bytes+texture.offset,length,0,texture.surface!=nullptr,(uint32_t)texture.descriptor.width,
                    (uint32_t)texture.descriptor.height,(uint32_t)texture.rowBytes});
}
- (id<MTLCommandQueue>)commandQueue {return (id<MTLCommandQueue>)_queue;}
- (BOOL)retainedReferences {return YES;}
// Protected content is not supported (the runtime's AppleOnlyCall::SetProtectionOptions takes Metal's default only): any other option fails
// the command buffer.
- (uint64_t)protectionOptions {return 0;}
- (void)setProtectionOptions:(uint64_t)options {if(options)[self refuse:[NSString stringWithFormat:@"protection options 0x%llx",options]];}
- (void)refuse:(NSString *)what {
 if(!self.encodeFailure){self.encodeFailure=what;NBLOG(@"native-metal: command buffer refused: %@",what);}
 // Recovery creates a new runtime device; launchd restarts a render server whose retained objects belong to the previous device.
 if([what rangeOfString:@"MadeBeforeRecovery"].location!=NSNotFound)endRenderServerAfterGpuLoss();
}
- (MTLCommandBufferStatus)status {
 if(self.failedLocally)return MTLCommandBufferStatusError;
 // The runtime submits on the committing thread: a commit that submits its own last batch runs the scheduled handlers before
 // nmb_command_buffer_commit returns, and Metal's status reads Scheduled inside them (as its wait returns after them); the frontend's
 // own `submitted` is only set after the call, so the runtime's status answers once scheduling has been delivered.
 if(self.committed && !self.submitted && !_schedulingDelivered)return MTLCommandBufferStatusCommitted;
 return (MTLCommandBufferStatus)nmb_command_buffer_status(_handle);
}
- (NSError *)error {
 if(self.failedLocally)return nbError(self.encodeFailure);
 if(!self.submitted)return nil;
 if(self.status!=MTLCommandBufferStatusError)return nil;
 char text[512]={};nmb_command_buffer_error(_handle,text,sizeof text);
 uint64_t code=nmb_command_buffer_metal_error_code(_handle);
#if TARGET_OS_IPHONE
 // The runtime uses Metal's macOS code 11 for Vulkan DeviceLost. iOS has no
 // removable GPU: this is revoked access after the process's context fault,
 // represented by AccessRevoked (4), not the unavailable DeviceRemoved code.
 if(code==11)code=MTLCommandBufferErrorAccessRevoked;
#endif
 if(code)return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:(NSInteger)code
                              userInfo:@{NSLocalizedDescriptionKey:[NSString stringWithUTF8String:text]}];
 return nbError([NSString stringWithUTF8String:text]);
}
// Debug groups and cache hints name work for tools and the driver's caches; they change nothing the GPU computes here.
- (void)pushDebugGroup:(NSString *)name {(void)name;}
- (void)popDebugGroup {}
- (void)encodeCacheHintTag:(uint64_t)tag resourceGroups:(const id __unsafe_unretained [])groups count:(NSUInteger)count {(void)tag;(void)groups;(void)count;}
- (void)encodeCacheHintFinalize:(uint64_t)tag resourceGroups:(const id __unsafe_unretained [])groups count:(NSUInteger)count {(void)tag;(void)groups;(void)count;}
// The kernel driver's own submission times are not recorded: 0 is Metal's answer where they are unavailable.
- (CFTimeInterval)kernelStartTime {return 0;}
- (CFTimeInterval)kernelEndTime {return 0;}
- (BOOL)commitAndWaitUntilSubmitted {[(id<MTLCommandBuffer>)self commit];[self waitUntilScheduled];return !self.failedLocally;}
- (CFTimeInterval)GPUStartTime {return self.submitted && !self.failedLocally?nmb_command_buffer_gpu_time(_handle,false):0;}
- (CFTimeInterval)GPUEndTime {return self.submitted && !self.failedLocally?nmb_command_buffer_gpu_time(_handle,true):0;}
// An encoder whose runtime half `make` makes, on the encoding thread when that is on. A refused encoder is still an object: its calls
// fail on the null handle and the buffer completes with an error. RenderBox caches the encoder's IMPs with methodForSelector:, and on
// nil it called address 0 (i568: WidgetRenderer_Default crashed eight launches running, then hit its open cap and lost the device).
- (BOOL)hasDirtyTiledShadow:(NBTexture *)texture {
 return texture && [_dirtyTiledShadows containsObject:texture];
}
- (void)clearDirtyTiledShadow:(NBTexture *)texture {
 if(texture)[_dirtyTiledShadows removeObject:texture];
}
- (void)flushTiledShadows {
 if(!_dirtyTiledShadows.count)return;
 std::vector<SingleSampleCopy> copies;
 for(NBTexture *t in _dirtyTiledShadows) {
  NmbTexture *sh=[t tiledShadowHandle];
  if(sh)copies.push_back({sh,t.handle,0,0,0,0,{0,0,0},{0,0,0},
                         {t.descriptor.width,t.descriptor.height,1}});
 }
 [_dirtyTiledShadows removeAllObjects];
 if(copies.empty())return;
 _tshFlushes+=(uint32_t)copies.size();
 NmbCommandBuffer *handle=_handle;
 ENCODE(if(!self.encodeFailure && handle) {
         NmbEncoder *blit=nmb_blit_encoder_new(handle);
         if(!blit){[self refuse:[NSString stringWithFormat:@"tiled shadow flush: %@",lastError()]];return;}
         for(const auto &c:copies) {
          if(!nmb_blit_copy_texture(blit,c.source,c.sourceSlice,c.sourceLevel,c.sourceOrigin.data(),c.size.data(),
                                    c.destination,c.destinationSlice,c.destinationLevel,c.destinationOrigin.data()))
           [self refuse:[NSString stringWithFormat:@"tiled shadow copy: %@",lastError()]];
         }
         if(!nmb_encoder_end(blit))[self refuse:[NSString stringWithFormat:@"tiled shadow flush end: %@",lastError()]];
        });
}
- (id)encoder:(NBEncoder *)encoder make:(NmbEncoder *(^)(void))make what:(NSString *)what {
 if(self.committed){[self refuse:[what stringByAppendingString:@" after commit"]];return nil;}
 NBEncoder *prev=nil;
 @synchronized(self) {
  if(_openEncoder && !_openEncoder->_ended) {
   prev=_openEncoder;
   prev->_autoEndedOnCommit=true;
   _openEncoder=nil;
  }
 }
 if(prev)[prev endEncoding];
 // Wave 3: NBBlitEncoder flushes individual dirty tiled shadows on demand only when a blit
 // actually reads/writes that texture (or its PixelFormatView), instead of blanket-flushing
 // 23-46 MiB scanout shadows on unrelated buffer/atlas blit encoders. Remaining dirty shadows
 // flush once at -commit (or before -encodeSignalEvent:).
 encoder.commandBuffer=self;
 @synchronized(self){_openEncoder=encoder;}
 encoder->_encoderOrdinal=_encoderOrdinalNext++;
 encoder->_encoderStartWork=_totalWorkOps;
 make=[make copy];   // the caller's block literal is on its stack; the encoding thread calls it later
 ENCODE(NmbEncoder *handle=make();
        if(!handle)[self refuse:[NSString stringWithFormat:@"%@: %@",what,lastError()]];
        encoder.handle=handle);
 if([encoder isKindOfClass:[NBComputeEncoder class]])_dumpKernels++;
 if(_dumpPending.count) {
  if(!_dumpTargets)_dumpTargets=[NSMutableArray array];
  [_dumpTargets addObjectsFromArray:_dumpPending];encoder.dumpEntries=_dumpPending;_dumpPending=nil;
 }
 return encoder;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
 NBComputeEncoder *enc=[NBComputeEncoder new];
 enc->_dispatchType=MTLDispatchTypeSerial;
 NmbCommandBuffer *handle=_handle;
 id<MTLComputeCommandEncoder> made=[self encoder:enc make:^{return nmb_compute_encoder_new(handle);} what:@"computeCommandEncoder"];
 if(made)[self applyResidencySetsToEncoder:made];
 return made;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type {
 NBComputeEncoder *enc=[NBComputeEncoder new];
 enc->_dispatchType=(type==MTLDispatchTypeConcurrent)?MTLDispatchTypeConcurrent:MTLDispatchTypeSerial;
 NmbCommandBuffer *handle=_handle;
 const uint64_t rawType=(uint64_t)type;
 id<MTLComputeCommandEncoder> made=[self encoder:enc make:^{return nmb_compute_encoder_new_with_dispatch_type(handle,rawType);} what:@"computeCommandEncoderWithDispatchType:"];
 if(made)[self applyResidencySetsToEncoder:made];
 return made;
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
 gBlits++;encodedWork.blits++;
 NmbCommandBuffer *handle=_handle;
 return [self encoder:[NBBlitEncoder new] make:^{return nmb_blit_encoder_new(handle);} what:@"blitCommandEncoder"];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)d {
 id<MTLBlitCommandEncoder> made=[self blitCommandEncoder];
 if(made && d)[self attachLinearPassSampleBuffers:d.sampleBufferAttachments forEncoder:(NBEncoder *)made];
 return made;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)d {
 id<MTLComputeCommandEncoder> made=[self computeCommandEncoderWithDispatchType:d?d.dispatchType:MTLDispatchTypeSerial];
 if(made && d)[self attachLinearPassSampleBuffers:d.sampleBufferAttachments forEncoder:(NBEncoder *)made];
 return made;
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
 NmbRenderPassDescriptor pass={};
 std::vector<SingleSampleCopy> resolveCopies,preShadowCopies;
 _dumpPasses++;
 if(dumpMaybe(self)) {
  if(!_dumpTargets)_dumpTargets=[NSMutableArray array];
  _dumpPending=[NSMutableArray array];
  for(unsigned i=0;i<8;i++) {
   MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[i];
   const NSUInteger before=_dumpPending.count;
   if(c.resolveTexture)dumpNote(self,_dumpPending,c.resolveTexture,c.resolveLevel,c.resolveSlice,
                                [NSString stringWithFormat:@"pass %u resolve %u",_dumpPasses,i]);
   else dumpNote(self,_dumpPending,c.texture,c.level,c.slice,[NSString stringWithFormat:@"pass %u color %u",_dumpPasses,i]);
   if(_dumpPending.count>before)_dumpPending.lastObject[@"store"]=@(c.storeAction);
  }
  dumpNote(self,_dumpPending,d.depthAttachment.texture,d.depthAttachment.level,d.depthAttachment.slice,
           [NSString stringWithFormat:@"pass %u depth",_dumpPasses]);
  // Load 0 don't care, 1 load, 2 clear; store 0 don't care, 1 store, 2 resolve, 3 store and resolve.
  NSMutableString *line=[NSMutableString stringWithFormat:@"pass %u %lux%lu",_dumpPasses,(unsigned long)d.renderTargetWidth,(unsigned long)d.renderTargetHeight];
  auto describe=[&](NSString *name,MTLRenderPassAttachmentDescriptor *a,NSString *clear) {
   if(!a.texture)return;
   [line appendFormat:@"; %@ f%lu %lux%lu%@ load %lu store %lu%@%@",name,(unsigned long)a.texture.pixelFormat,(unsigned long)a.texture.width,
    (unsigned long)a.texture.height,a.texture.storageMode==MTLStorageModeMemoryless?@" memoryless":@"",(unsigned long)a.loadAction,
    (unsigned long)a.storeAction,a.loadAction==MTLLoadActionClear?clear:@"",a.resolveTexture?@" resolve":@""];
  };
  for(unsigned i=0;i<8;i++) {
   MTLClearColor c=d.colorAttachments[i].clearColor;
   describe([NSString stringWithFormat:@"c%u",i],d.colorAttachments[i],[NSString stringWithFormat:@" clear %g,%g,%g,%g",c.red,c.green,c.blue,c.alpha]);
  }
  describe(@"depth",d.depthAttachment,[NSString stringWithFormat:@" clear %g",d.depthAttachment.clearDepth]);
  describe(@"stencil",d.stencilAttachment,[NSString stringWithFormat:@" clear %u",d.stencilAttachment.clearStencil]);
  dumpLine(self,line);
 }
 {
  id<MTLTexture> first=d.colorAttachments[0].texture;
  if(first) {
   const uint64_t pixels=(uint64_t)first.width*first.height;
   gPasses++;gPassPixels+=pixels;encodedWork.passes++;encodedWork.pixels+=pixels;
   uint64_t seen=gBiggestPass.load();while(pixels>seen && !gBiggestPass.compare_exchange_weak(seen,pixels)){}
   if(pixels>=2000000)gFullScreenPasses++;
  }
 }
 const uint32_t msaaCap=renderPassQualifiesForLargeMsaaCap(d)?largeMsaaCap():0u;
 if(rotDiagOn() && !isRenderServer() && d.colorAttachments[0].texture) {
  id<MTLTexture> c0t=d.colorAttachments[0].texture;
  const uint64_t px=(uint64_t)c0t.width*c0t.height;
  const uint32_t reqS=[(id)c0t isKindOfClass:[NBTexture class]]?((NBTexture *)c0t).requestedSamples:(uint32_t)c0t.sampleCount;
  if(px>=1500000ull && (c0t.sampleCount>=4 || reqS>=4)) {
   static std::atomic<uint32_t> ms4Logs{0};
   const uint32_t n=ms4Logs.fetch_add(1,std::memory_order_relaxed);
   if(n<4u) {
    MTLRenderPassColorAttachmentDescriptor *c0=d.colorAttachments[0];
    id<MTLTexture> rt=c0.resolveTexture,dt=d.depthAttachment.texture;
    NBTexture *c0nb=[(id)c0t isKindOfClass:[NBTexture class]]?(NBTexture *)c0t:nil;
    NBTexture *dtnb=[(id)dt isKindOfClass:[NBTexture class]]?(NBTexture *)dt:nil;
    kernelLine("ms4a#%u %lux%lu c=%lu,s%lu,st%lu,u%lx,l%lu,so%lu,mc%d",
               n+1u,(unsigned long)c0t.width,(unsigned long)c0t.height,(unsigned long)c0t.pixelFormat,
               (unsigned long)c0t.sampleCount,(unsigned long)c0t.storageMode,(unsigned long)c0t.usage,
               (unsigned long)c0.loadAction,(unsigned long)c0.storeAction,c0nb&&c0nb.msaaCapped?1:0);
    kernelLine("ms4b#%u r=%lu,st%lu ds=%lu,st%lu,l%lu,so%lu,mc%d cap=%u",
               n+1u,(unsigned long)(rt?rt.pixelFormat:0),(unsigned long)(rt?rt.storageMode:0),
               (unsigned long)(dt?dt.pixelFormat:0),(unsigned long)(dt?dt.storageMode:0),
               (unsigned long)d.depthAttachment.loadAction,(unsigned long)d.depthAttachment.storeAction,
               dtnb&&dtnb.msaaCapped?1:0,msaaCap);
   }
  }
 }
 const bool directSingleResolve=singleSample() || msaaCap==1u;
 uint32_t actualPassSamples=0;
 if(msaaCap) {
  static std::atomic<int> told{0};
  if(told.fetch_add(1)<4) {
   id<MTLTexture> c0=d.colorAttachments[0].texture;
   NBLOG(@"native-metal: large memoryless MSAA pass %lux%lu capped 4x -> %ux",
         (unsigned long)(c0?c0.width:0),(unsigned long)(c0?c0.height:0),msaaCap);
  }
 }
 unsigned traceAttachment=0;
 auto attachment=[&](MTLRenderPassAttachmentDescriptor *a,NmbPassAttachment &out)->bool {
  const unsigned attachmentIndex=traceAttachment++;
  if(!a.texture)return true;
  if(![(id)a.texture isKindOfClass:[NBTexture class]])return false;
  NBTexture *texture=(NBTexture *)a.texture;if(texture.surface){[_surfaces addObject:texture];if(a.storeAction!=MTLStoreActionDontCare)[_writtenSurfaces addObject:texture];nbVerifyStanding(texture);}else if(texture.buffer && texture.buffer.wrapped && a.storeAction!=MTLStoreActionDontCare){_hasNoCopyWrite=YES;}
  [self own:texture];
  const size_t copiesBefore=resolveCopies.size();
  NmbTexture *texHandle=texture.handle;
  uint32_t texSamples=(uint32_t)texture.descriptor.samples;
  if(msaaCap && texture.msaaCapped)_hasMsaaCappedPass=YES;
  if(texture.msaaCapped && !msaaCap) {
   texHandle=[texture fullSampleHandle];
   if(!texHandle)return false;
   texSamples=texture.requestedSamples;
  }
  if(!actualPassSamples && texSamples)actualPassSamples=texSamples;
  bool usedParentShadowView=false;
  if(texture.parent && [(id)texture.parent isKindOfClass:[NBTexture class]]) {
   NBTexture *parent=(NBTexture *)texture.parent;
   if(parent->_tiledShadowEligible) {
    // Wave 2: keep whole, unswizzled PixelFormatView color targets (e.g. sRGB<->linear views of
    // App Switcher / CoreAnimation IOSurface backing stores) on parent's Private TILED+UBWC shadow
    // instead of triggering a mid-frame 23-46 MiB shadow->linear flush and falling back to linear.
    NmbTexture *vh=nullptr;
    if(attachmentIndex<8 && !a.resolveTexture && a.level==0 && a.slice==0 &&
       [texture isWholeUnswizzledView] &&
       (a.storeAction!=MTLStoreActionDontCare || [_dirtyTiledShadows containsObject:parent])) {
     [self own:parent];
     if(NmbTexture *sh=[parent tiledShadowHandle]) {
      vh=[texture tiledShadowViewHandleForParentShadow:sh];
      if(vh) {
       if(parent.surface) {
        [_surfaces addObject:parent];
        if(a.storeAction!=MTLStoreActionDontCare)[_writtenSurfaces addObject:parent];
        nbVerifyStanding(parent);
       }
       if(![_dirtyTiledShadows containsObject:parent]) {
        std::lock_guard<std::mutex> guard(gStandingSeedLock);
        const uint32_t seed=parent.surface?IOSurfaceGetSeed(parent.surface):0u;
        const uint64_t want=(1ull<<32)|seed;
        const bool valid=parent->_standingState.load(std::memory_order_acquire)==want;
        if(!valid && a.loadAction==MTLLoadActionLoad) {
         preShadowCopies.push_back({parent.handle,sh,0,0,0,0,{0,0,0},{0,0,0},
                                    {parent.descriptor.width,parent.descriptor.height,1}});
         _tshPreCopies++;
        }
        parent->_standingState.store(want,std::memory_order_release);
       }
       texHandle=vh;
       usedParentShadowView=true;
       if(a.storeAction!=MTLStoreActionDontCare)[_dirtyTiledShadows addObject:parent];
      }
     }
    }
    if(!usedParentShadowView) {
     if([_dirtyTiledShadows containsObject:parent]) {
      if(NmbTexture *sh=[parent tiledShadowHandle]) {
       preShadowCopies.push_back({sh,parent.handle,0,0,0,0,{0,0,0},{0,0,0},
                                  {parent.descriptor.width,parent.descriptor.height,1}});
       _tshFlushes++;
      }
      [_dirtyTiledShadows removeObject:parent];
     }
     if(a.storeAction!=MTLStoreActionDontCare)
      parent->_standingState.store(0,std::memory_order_release);
    }
   }
  }
  out.texture=texHandle;out.level=a.level;out.slice=a.slice;out.depth_plane=a.depthPlane;out.load=a.loadAction;out.store=a.storeAction;
  if(attachmentIndex<8 && !a.resolveTexture && texture->_tiledShadowEligible && a.level==0 && a.slice==0 &&
     (a.storeAction!=MTLStoreActionDontCare || [_dirtyTiledShadows containsObject:texture])) {
   NmbTexture *sh=[texture tiledShadowHandle];
   if(sh) {
    if(![_dirtyTiledShadows containsObject:texture]) {
     std::lock_guard<std::mutex> guard(gStandingSeedLock);
     const uint32_t seed=texture.surface?IOSurfaceGetSeed(texture.surface):0u;
     const uint64_t want=(1ull<<32)|seed;
     const bool valid=texture->_standingState.load(std::memory_order_acquire)==want;
     if(!valid && a.loadAction==MTLLoadActionLoad) {
      preShadowCopies.push_back({texture.handle,sh,0,0,0,0,{0,0,0},{0,0,0},
                                 {texture.descriptor.width,texture.descriptor.height,1}});
      _tshPreCopies++;
     }
     texture->_standingState.store(want,std::memory_order_release);
    }
    out.texture=sh;
    if(a.storeAction!=MTLStoreActionDontCare)[_dirtyTiledShadows addObject:texture];
   } else if(a.storeAction!=MTLStoreActionDontCare) {
    texture->_standingState.store(0,std::memory_order_release);
   }
  }
  if(a.resolveTexture) {
   if(![(id)a.resolveTexture isKindOfClass:[NBTexture class]])return false;
   NBTexture *resolve=(NBTexture *)a.resolveTexture;
   [self own:resolve];if(resolve.surface){[_surfaces addObject:resolve];if(a.storeAction==MTLStoreActionMultisampleResolve || a.storeAction==MTLStoreActionStoreAndMultisampleResolve)[_writtenSurfaces addObject:resolve];nbVerifyStanding(resolve);}
   const bool resolves=a.storeAction==MTLStoreActionMultisampleResolve || a.storeAction==MTLStoreActionStoreAndMultisampleResolve;
   bool resolveUsesTiledShadow=false;
   if(directSingleResolve) {
    if(resolves) {
     const uint64_t width=std::max<uint64_t>(1,texture.width>>a.level),height=std::max<uint64_t>(1,texture.height>>a.level);
     const uint64_t rWidth=std::max<uint64_t>(1,resolve.width>>a.resolveLevel),rHeight=std::max<uint64_t>(1,resolve.height>>a.resolveLevel);
     const bool directTargetOk=a.loadAction!=MTLLoadActionLoad &&
                               a.storeAction==MTLStoreActionMultisampleResolve &&
                               resolve.descriptor.rotation==texture.descriptor.rotation &&
                               rWidth==width && rHeight==height;
     if(directTargetOk) {
      // The source is discarded and unrotated relative to the pass, so draw into the final attachment directly.
      // When resolve is an eligible unrotated large RenderTarget IOSurface, draw into its TILED+UBWC shadow
      // (a.loadAction != Load, so no pre-copy is needed) and flush to the linear IOSurface on commit.
      NmbTexture *targetHandle=resolve.handle;
      if(attachmentIndex<8 && resolve->_tiledShadowEligible && a.resolveLevel==0 && a.resolveSlice==0) {
       if(NmbTexture *sh=[resolve tiledShadowHandle]) {
        if(![_dirtyTiledShadows containsObject:resolve]) {
         std::lock_guard<std::mutex> guard(gStandingSeedLock);
         const uint32_t seed=resolve.surface?IOSurfaceGetSeed(resolve.surface):0u;
         resolve->_standingState.store((1ull<<32)|seed,std::memory_order_release);
        }
        targetHandle=sh;
        [_dirtyTiledShadows addObject:resolve];
        resolveUsesTiledShadow=true;
       }
      }
      out.texture=targetHandle;out.level=a.resolveLevel;out.slice=a.resolveSlice;out.depth_plane=a.resolveDepthPlane;
     } else {
      // Load/StoreAndResolve or rotated resolve target: render into an unrotated 1x Private attachment and blit to resolve.
      NmbTexture *copySrc=texHandle;
      if(texture.msaaCapped) {
       copySrc=[texture privateSingleHandle];
       if(!copySrc)return false;
       out.texture=copySrc;
      }
      const uint64_t layers=d.renderTargetArrayLength?d.renderTargetArrayLength:1;
      for(uint64_t layer=0;layer<layers;layer++)
       resolveCopies.push_back({copySrc,resolve.handle,a.level,a.slice+layer,a.resolveLevel,a.resolveSlice+layer,
          {0,0,a.depthPlane},{0,0,a.resolveDepthPlane},{width,height,1}});
     }
     out.store=MTLStoreActionStore;
    }
   } else {
    out.resolve_texture=resolve.handle;out.resolve_level=a.resolveLevel;
    out.resolve_slice=a.resolveSlice;out.resolve_depth_plane=a.resolveDepthPlane;
   }
   if(resolves && resolve->_tiledShadowEligible && !resolveUsesTiledShadow) {
    if([_dirtyTiledShadows containsObject:resolve]) {
     if(NmbTexture *sh=[resolve tiledShadowHandle]) {
      preShadowCopies.push_back({sh,resolve.handle,0,0,0,0,{0,0,0},{0,0,0},
                                 {resolve.descriptor.width,resolve.descriptor.height,1}});
      _tshFlushes++;
     }
     [_dirtyTiledShadows removeObject:resolve];
    }
    resolve->_standingState.store(0,std::memory_order_release);
   }
  }
  if(diagOn()) {
   TraceRec rec{};rec.type=16;rec.t0=nowUs();rec.t1=traceNumber;rec.t2=(uintptr_t)out.texture;rec.t3=(uintptr_t)out.resolve_texture;
   rec.a=_dumpPasses;rec.b=attachmentIndex;rec.c=(uint32_t)out.load|((uint32_t)out.store<<8)|((uint32_t)texSamples<<16);
   rec.d=(uint32_t)a.texture.pixelFormat;rec.tid=(uint32_t)texture.width;rec.cpu0=texture.height;
   rec.cpu1=texture.surface?IOSurfaceGetID(texture.surface):0;rec.tid2=texSamples;tracePush(rec);
  }
  if(freezeWallpaperOn() && attachmentIndex<8) {
   auto output=[&](NBTexture *written) {
    if(written.surface && written.width*written.height>=2000000 &&
       (!self.wallpaperOutput || written.width*written.height>self.wallpaperOutput.width*self.wallpaperOutput.height))
     self.wallpaperOutput=written;
   };
   if(out.store==MTLStoreActionStore || out.store==MTLStoreActionStoreAndMultisampleResolve)
    output(a.resolveTexture && out.texture!=texHandle?(NBTexture *)a.resolveTexture:texture);
   if(out.resolve_texture || resolveCopies.size()>copiesBefore)output((NBTexture *)a.resolveTexture);
  }
  return true;
 };
 for(unsigned i=0;i<8;i++) {
  MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[i];
  if(!attachment(c,pass.colors[i])){[self refuse:@"foreign color attachment"];return nil;}
  pass.colors[i].clear[0]=c.clearColor.red;pass.colors[i].clear[1]=c.clearColor.green;pass.colors[i].clear[2]=c.clearColor.blue;pass.colors[i].clear[3]=c.clearColor.alpha;
 }
 if(!attachment(d.depthAttachment,pass.depth) || !attachment(d.stencilAttachment,pass.stencil)){[self refuse:@"foreign depth/stencil attachment"];return nil;}
 pass.depth.clear[0]=d.depthAttachment.clearDepth;pass.stencil.clear[0]=d.stencilAttachment.clearStencil;
 pass.depth.resolve_filter=d.depthAttachment.depthResolveFilter;pass.stencil.resolve_filter=d.stencilAttachment.stencilResolveFilter;
 pass.width=d.renderTargetWidth;pass.height=d.renderTargetHeight;pass.array_length=d.renderTargetArrayLength;
 pass.samples=singleSample() && d.defaultRasterSampleCount?1:(msaaCap && d.defaultRasterSampleCount==4?msaaCap:d.defaultRasterSampleCount);
 if(!actualPassSamples)actualPassSamples=(uint32_t)pass.samples;
 pass.tile_width=d.tileWidth;pass.tile_height=d.tileHeight;pass.imageblock_sample_length=d.imageblockSampleLength;pass.threadgroup_memory_length=d.threadgroupMemoryLength;
 if(d.visibilityResultBuffer) {
  if(![(id)d.visibilityResultBuffer isKindOfClass:[NBBuffer class]]){[self refuse:@"foreign visibility result buffer"];return nil;}
  [self own:d.visibilityResultBuffer];
  pass.visibility=[(NBBuffer *)d.visibilityResultBuffer handle];
 }
 if(d.rasterizationRateMap) {
  if(![(id)d.rasterizationRateMap isKindOfClass:[NBRasterizationRateMap class]]){[self refuse:@"foreign rasterization rate map"];return nil;}
  [self own:d.rasterizationRateMap];
  pass.rate_map=[(NBRasterizationRateMap *)d.rasterizationRateMap handle];
  _hasRateMap=YES;
 }
 NmbCommandBuffer *handle=_handle;
 id<MTLRenderCommandEncoder> made=nil;
 if(preShadowCopies.empty()) {
  made=[self encoder:[NBRenderEncoder new] make:^{return nmb_render_encoder_new(handle,&pass);} what:@"renderCommandEncoder"];
 } else {
  std::vector<SingleSampleCopy> preCopies=std::move(preShadowCopies);
  made=[self encoder:[NBRenderEncoder new] make:^{
   NmbEncoder *blit=nmb_blit_encoder_new(handle);
   if(!blit)return (NmbEncoder *)nullptr;
   for(const auto &c:preCopies) {
    if(!nmb_blit_copy_texture(blit,c.source,c.sourceSlice,c.sourceLevel,c.sourceOrigin.data(),c.size.data(),
                              c.destination,c.destinationSlice,c.destinationLevel,c.destinationOrigin.data())) {
     (void)nmb_encoder_end(blit);
     return (NmbEncoder *)nullptr;
    }
   }
   if(!nmb_encoder_end(blit))return (NmbEncoder *)nullptr;
   return nmb_render_encoder_new(handle,&pass);
  } what:@"renderCommandEncoder"];
 }
 if(made) {
  ((NBRenderEncoder *)made).resolveCopies=std::move(resolveCopies);
  ((NBRenderEncoder *)made)->_passSamples=actualPassSamples;
  if(gDrawTraceArmed.load(std::memory_order_relaxed))((NBRenderEncoder *)made).tracePass=[d copy];
  id<MTLTexture> t0=d.colorAttachments[0].texture;
  {
   // tileWidth and tileHeight: the descriptor's, or Metal's default for the pass's samples (32, and 16 at 4 samples).
   const NSUInteger samples=actualPassSamples?(NSUInteger)actualPassSamples:(t0?t0.sampleCount:(NSUInteger)pass.samples);
   const uint32_t fallback=samples>=4?16:32;
   ((NBRenderEncoder *)made)->_tileW=d.tileWidth?(uint32_t)d.tileWidth:fallback;
   ((NBRenderEncoder *)made)->_tileH=d.tileHeight?(uint32_t)d.tileHeight:fallback;
  }
  const uint64_t big=t0 && (uint64_t)t0.width*t0.height>=2000000;
  if(big) {
   NBRenderEncoder *encoder=(NBRenderEncoder *)made;
   encoder->_targetW=(uint32_t)t0.width;encoder->_targetH=(uint32_t)t0.height;
   encoder->_scissor[0]=encoder->_scissor[1]=0;encoder->_scissor[2]=encoder->_targetW;encoder->_scissor[3]=encoder->_targetH;
  }
  if(t0 && scanoutCoverOn()) {   // elden-scanout-cover: a pass into an IOSurface of any size (a smaller one keeps its draw box too)
   NBRenderEncoder *encoder=(NBRenderEncoder *)made;
   MTLRenderPassColorAttachmentDescriptor *c0=d.colorAttachments[0];
   NBTexture *s=[(id)t0 isKindOfClass:[NBTexture class]]?(NBTexture *)t0:nil,*r=[(id)c0.resolveTexture isKindOfClass:[NBTexture class]]?(NBTexture *)c0.resolveTexture:nil;
   IOSurfaceRef surface=s.surface?s.surface:r.surface;
   encoder->_covSurface=scanoutCoverKey(surface);
   encoder->_covResolve=surface && !s.surface;
   encoder->_covSeed=surface?IOSurfaceGetSeed(surface):0;
   encoder->_covLS=(uint32_t)c0.loadAction|((uint32_t)c0.storeAction<<8);
   if(encoder->_covSurface && !big) {
    encoder->_covSmall=true;
    encoder->_targetW=(uint32_t)t0.width;encoder->_targetH=(uint32_t)t0.height;
    encoder->_scissor[0]=encoder->_scissor[1]=0;encoder->_scissor[2]=encoder->_targetW;encoder->_scissor[3]=encoder->_targetH;
   }
  }
  {
   SEL ySel=sel_registerName("yInvert");
   unsigned textured=0,inverted=0;uint32_t w=0,h=0;
   for(unsigned i=0;i<8;i++) {
    MTLRenderPassColorAttachmentDescriptor *c=d.colorAttachments[i];
    if(!c.texture)continue;
    textured++;
    if(!h){w=(uint32_t)MAX(c.texture.width>>c.level,(NSUInteger)1);h=(uint32_t)MAX(c.texture.height>>c.level,(NSUInteger)1);}
    if([c respondsToSelector:ySel] && ((BOOL (*)(id,SEL))objc_msgSend)(c,ySel))inverted++;
   }
   // The render area of a pass without a textured colour: its depth (else stencil) attachment at its level, else the descriptor's
   // renderTargetWidth/Height (an attachmentless pass).
   for(MTLRenderPassAttachmentDescriptor *a in @[d.depthAttachment,d.stencilAttachment]) {
    if(h || !a.texture)continue;
    w=(uint32_t)MAX(a.texture.width>>a.level,(NSUInteger)1);h=(uint32_t)MAX(a.texture.height>>a.level,(NSUInteger)1);
   }
   if(!h && d.renderTargetWidth && d.renderTargetHeight){w=(uint32_t)d.renderTargetWidth;h=(uint32_t)d.renderTargetHeight;}
   ((NBRenderEncoder *)made)->_rtW=w;((NBRenderEncoder *)made)->_rtH=h;
   if(inverted) {
    NBRenderEncoder *e=(NBRenderEncoder *)made;
    static std::atomic<int> told{0};
    if(inverted!=textured && told.fetch_add(1)<8)NBLOG(@"native-metal: yInvert on %u of %u color attachments; applied to the whole pass",inverted,textured);
    e->_yInvert=true;e->_invertH=h;
    [e setViewport:(MTLViewport){0,0,(double)w,(double)h,0,1}];   // Metal's default viewport, mirrored
    [e raster];                                                    // the default winding, swapped
    // GL fragment functions read gl_FragCoord.y, gl_PointCoord.y and dFdy as the unmirrored pass gives them (runtime patch 0081).
    [e setWindowFlipHeight:(float)h];
   }
  }
  ((NBRenderEncoder *)made).passKey=(t0?(uint64_t)t0.pixelFormat:0)|((uint64_t)d.colorAttachments[0].loadAction<<16)|
   (uint64_t)([(id)t0 isKindOfClass:[NBTexture class]] && ((NBTexture *)t0).surface?1:0)<<18|big<<19;
  if(d)[self attachRenderPassSampleBuffers:d.sampleBufferAttachments forEncoder:(NBEncoder *)made];
  [self applyResidencySetsToEncoder:made];
 }
 return made;
}
static bool presentOnCompleteEnv() {
 static const bool on=[]{const char *v=getenv("ELDEN_PRESENT_ON_COMPLETE");return v && v[0]=='1' && v[1]=='\0';}();
 return on;
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)block {if(block)@synchronized(self){[_scheduledHandlers addObject:[block copy]];}}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {if(block)@synchronized(self){[_completedHandlers addObject:[block copy]];}}
- (void)addPresentHandler:(MTLCommandBufferHandler)block {if(block)@synchronized(self){[_presentHandlers addObject:[block copy]];}}
// When KMD SubmitSurface (ABI 26/27) enforces cross-ring write-before-read fences (_kmdSurfaceSync),
// drawable presentation triggers from -didSchedule (strictly after waitKernelAccepted + bumpWrittenSurfaceSeeds)
// so CAMetalLayer apps pipeline without an unconditional GPU-completion barrier. Fallback to -finish when
// _kmdSurfaceSync is inactive, kernelGate declines, or ELDEN_PRESENT_ON_COMPLETE=1 is set.
- (void)presentDrawable:(id<MTLDrawable>)drawable {[self addPresentHandler:^(id<MTLCommandBuffer>){[drawable present];}];}
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time {[self addPresentHandler:^(id<MTLCommandBuffer>){[drawable presentAtTime:time];}];}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {[self addPresentHandler:^(id<MTLCommandBuffer>){[drawable presentAfterMinimumDuration:duration];}];}
- (void)enqueue {}
- (void)event:(id<MTLEvent>)event value:(uint64_t)value signal:(bool)signal {
 if(![(id)event isKindOfClass:[NBEvent class]]){[self refuse:@"foreign event"];return;}
 if(self.committed){[self refuse:@"event encoded after commit"];return;}
 if(signal)[self flushTiledShadows];
 ENCODE(NmbEvent *handle=[(NBEvent *)event handle];
        if(!(signal?nmb_command_buffer_signal_event(self->_handle,handle,value):nmb_command_buffer_wait_event(self->_handle,handle,value)))
         [self refuse:[NSString stringWithFormat:@"%s: %@",signal?"encodeSignalEvent":"encodeWaitForEvent",lastError()]]);
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {[self event:event value:value signal:true];}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {_hasWaitEvent=YES;[self event:event value:value signal:false];}
// Atomically bump IOSurface seeds at most once (either in didSchedule when KMD SubmitSurface
// enforces cross-ring RB1->RB0 write-before-read ordering, or in finish on GPU completion).
- (void)bumpWrittenSurfaceSeeds {
 if(!scanoutSeedBumpOn() || self.failedLocally)return;
 NSSet *toBump=nil;
 @synchronized(self) {
  if(_seedBumped || !_writtenSurfaces.count)return;
  _seedBumped=YES;
  toBump=[_writtenSurfaces copy];
 }
 scanoutSeedBump(toBump);
}
// The runtime has submitted the work. Deliver scheduling without waiting for GPU completion.
- (void)didSchedule {
 {
  const uint64_t took=nowUs()-self.committedUs;
  std::lock_guard<std::mutex> lock(gCommitLock);
  CommitRecord &r=gCommitRing[self.commitIndex%32];
  if(r.index==self.commitIndex)r.scheduledUs=took;
 }
 NSArray *handlers;
 @synchronized(self){
  // -finish delivers the handlers of a command buffer that completed (or was refused) without this callback: never twice.
  if(_schedulingDelivered)return;
  _schedulingDelivered=YES;handlers=[_scheduledHandlers copy];[_scheduledHandlers removeAllObjects];
 }
 void (^run)(void)=^{
  for(MTLCommandBufferHandler block in handlers)block((id<MTLCommandBuffer>)self);
  dispatch_group_leave(self->_schedulingHandlers);
 };
 // Run on the runtime's scheduled-handler thread, preserving its ordering and own-wait
 // deadlock checks. The queue's completionQueue routes completed handlers only.
 NSArray *scheduledPresents=nil;
 if(kernelGate) {
  [self waitKernelAccepted];
  if(!rotKGateDeclined)_scheduledAtUs.store(nowUs(),std::memory_order_release);
  if(_kmdSurfaceSync && !rotKGateDeclined) {
   /* KMD SubmitSurface (ABI 26/27) already registered the RB1 write hazard fence in the kernel
    * FIFO. kIOSurfaceLockAvoidSync only increments the seed counter without touching pixels, so
    * bumping here lets waitUntilScheduled return and presentDrawable: fire without blocking on
    * GPU completion. */
   [self bumpWrittenSurfaceSeeds];
   if(!presentOnCompleteEnv()) {
    @synchronized(self){
     if(_presentHandlers.count){scheduledPresents=[_presentHandlers copy];[_presentHandlers removeAllObjects];}
    }
   }
  }
 }
 for(MTLCommandBufferHandler block in scheduledPresents)block((id<MTLCommandBuffer>)self);
 run();
}
// Bounded (50 ms): the group holding the batch is sent at once (the signal query wakes the scheduler as a completion wait does).
- (void)waitKernelAccepted {
 const uint64_t began=nowUs();
 const auto probe=nativeScanoutPending();
 const auto surfProbe=_kmdSurfaceSync?nativeSurfaceSubmissionPending():nullptr;
 uint64_t signal[3]={};bool installed=false;uint64_t published=0;bool first=true,waited=false;unsigned spins=0;
 while(probe && nowUs()-began<50000) {
  if(!signal[2] && !nmb_command_buffer_scanout_submission_signal(_handle,signal)){signal[2]=0;first=false;waited=true;if(spins++<8)sched_yield();else usleep(10);continue;}
  if(first && !published)gGateFirstHit++;else if(waited && !published)gGateWaited++;
  if(!published)published=nowUs();
  if(probe(signal[0],signal[1],signal[2])){
   installed=!_kmdSurfaceSync || (surfProbe && surfProbe(signal[0],signal[1],signal[2]));
   break;
  }
  if(spins++<8)sched_yield();else usleep(15);
 }
 // The two phases: until the runtime published the batch's Vulkan submission, then until Turnip installed it in the native FIFO.
 const uint64_t end=nowUs(),pub=(published?published:end)-began,pend=published?end-published:0;
 gGatePublishUs+=pub;gGatePendingUs+=pend;
 uint64_t seen=gGatePublishMax.load();while(pub>seen && !gGatePublishMax.compare_exchange_weak(seen,pub)){}
 seen=gGatePendingMax.load();while(pend>seen && !gGatePendingMax.compare_exchange_weak(seen,pend)){}
 gTimeKernelGate.add(began);
 if(!installed)gKernelGateDeclined++;
 rotKGatePubUs=(uint32_t)pub;rotKGatePendUs=(uint32_t)pend;rotKGateDeclined=!installed;
}
// After completion (or a refusal): invalidate the CPU's view of imported surfaces, then completed handlers, once.
- (void)finish {
 DetailCommandScope commandScope(traceNumber);
 traceThread(3);
 frontStage(traceNumber,self.commitIndex,8);
 const uint64_t flushed=flushSurfaces(_surfaces);
 frontStage(traceNumber,self.commitIndex,9,flushed,(uint32_t)_surfaces.count);
 struct RotSurfSnap {IOSurfaceRef s;uint32_t id,w,h,fmt,sdPre,sdPost;};
 RotSurfSnap rotSnaps[2]={};
 unsigned rotSnapN=0;
 const bool doRotDiag=rotDiagOn() && !self.failedLocally;
 if(doRotDiag) {
  if(getenv("TU_PASS_TRACE"))startPassTrace();
  if(!isRenderServer() && _writtenSurfaces.count) {
   for(NBTexture *t in _writtenSurfaces) {
    IOSurfaceRef s=t.surface;
    if(!s || rotSnapN>=2)continue;
    rotSnaps[rotSnapN++]={s,IOSurfaceGetID(s),(uint32_t)IOSurfaceGetWidth(s),(uint32_t)IOSurfaceGetHeight(s),
                          (uint32_t)IOSurfaceGetPixelFormat(s),IOSurfaceGetSeed(s),0u};
   }
  }
 }
 // A command admitted by the frontend can still fail before its GPU write completes.
 const bool completed=!self.failedLocally && nmb_command_buffer_status(_handle)==MTLCommandBufferStatusCompleted;
 if(completed) {
  [self bumpWrittenSurfaceSeeds];
  const uint64_t schedUs=_scheduledAtUs.load(std::memory_order_acquire);
  if(!isRenderServer() && _writtenSurfaceCount>0 && schedUs>0) {
   const uint64_t tDone=nowUs();
   recordSurfaceProducerExec(tDone,tDone>=schedUs?(tDone-schedUs):0);
  }
 } else {
  for(NBTexture *t in _writtenSurfaces)
   if(t->_tiledShadowEligible)t->_standingState.store(0,std::memory_order_release);
 }
 for(unsigned i=0;i<rotSnapN;i++)rotSnaps[i].sdPost=IOSurfaceGetSeed(rotSnaps[i].s);
 // Release IOSurface use-count pins BEFORE waking waitUntilScheduled waiters so producers checking
 // IOSurfaceIsInUse() immediately see their just-finished surface as recyclable rather than allocating a new one.
 [self releaseCountedSurfaces];
 // At this point GPU execution and IOSurface publication are complete. Do
 // not make a scheduling waiter queue behind resource pruning or arbitrary
 // client completion handlers on _queue.completionQueue.
 if(_surfaceReady)dispatch_group_leave(_surfaceReady);
 if(doRotDiag && !isRenderServer()) {
  static std::atomic<uint32_t> s4Dumped{0};
  for(uint32_t idx=s4Dumped.load(std::memory_order_relaxed);idx<8u;idx++) {
   char buf[64]={};
   if(!nativeS4DiagCopy(idx,buf,sizeof buf))break;
   uint32_t expect=idx;
   if(s4Dumped.compare_exchange_strong(expect,idx+1u,std::memory_order_acq_rel))
    kernelLine("tus4#%u %s",idx+1u,buf);
  }
 }
 if(doRotDiag && isRenderServer()) {
  const uint64_t tDone=nowUs();
  const uint64_t c2d=tDone>=self.committedUs?(tDone-self.committedUs):0;
  const uint64_t enc=self.committedUs>=createdUs?(self.committedUs-createdUs):0;
  static std::atomic<uint32_t> rsLogs{0};
  if(c2d>=7000 && rsLogs.fetch_add(1,std::memory_order_relaxed)<64u) {
   kernelLine("brcb#%u p%u d%u c%u b%u tf%u tp%u tr%u e%u c2d%u",self.commitIndex,encodedWork.passes,encodedWork.draws,
              encodedWork.dispatches,encodedWork.blits,_tshFlushes,_tshPreCopies,_tshShadowReads,(unsigned)enc,(unsigned)c2d);
  }
 }
 if(doRotDiag && !isRenderServer()) {
  const uint64_t tDone=nowUs();
  const uint64_t c2d=tDone>=self.committedUs?(tDone-self.committedUs):0;
  const uint64_t enc=self.committedUs>=createdUs?(self.committedUs-createdUs):0;
  if(rotSnapN>0 || c2d>=8000) {
   kernelLine("rcb#%u p%u d%u c%u b%u e%u c2d%u kg%u/%u/%d tf%u tp%u tr%u",self.commitIndex,encodedWork.passes,encodedWork.draws,
              encodedWork.dispatches,encodedWork.blits,(unsigned)enc,(unsigned)c2d,rotKGatePubUs,rotKGatePendUs,rotKGateDeclined?1:0,
              _tshFlushes,_tshPreCopies,_tshShadowReads);
   for(unsigned i=0;i<rotSnapN;i++) {
    kernelLine("rsf#%u id=%u %ux%u f=%08x sd=%u>%u",self.commitIndex,rotSnaps[i].id,rotSnaps[i].w,rotSnaps[i].h,
               rotSnaps[i].fmt,rotSnaps[i].sdPre,rotSnaps[i].sdPost);
   }
  }
 }
 if(diagOn() && !isRenderServer() && !self.failedLocally && _surfaces.count) {   // bili black video: what the GL draw wrote, after completion
  bool video=false;
  for(NBTexture *texture in _surfaces)if(texture.surface && nbVideoFormat(IOSurfaceGetPixelFormat(texture.surface)))video=true;
  static std::atomic<uint32_t> shown{0},anyShown{0};
  const bool any=!video && encodedWork.draws && anyShown.load()<6 && ++anyShown<=6;   // the process's first few, whatever they sample
  if(video || any) {
   const uint32_t n=video?++shown:1000+anyShown.load();
   if(any || n<=8 || n%300==0) {
    kernelLine("vcb#%u cb=%u st=%llu p%u d%u surfaces=%u",n,self.commitIndex,(unsigned long long)nmb_command_buffer_status(_handle),
               encodedWork.passes,encodedWork.draws,(unsigned)_surfaces.count);
    unsigned k=0;
    for(NBTexture *texture in _surfaces) {
     if(!texture.surface || k++>=4)continue;
     char tag[24];snprintf(tag,sizeof tag,"vcb#%u.%u",n,k);
     kernelPlane(tag,texture.surface,texture.surfacePlane,(uint32_t)texture.pixelFormat);
    }
   }
  }
 }
 if(_dumpAppIndex) {
  if(self.status==MTLCommandBufferStatusCompleted)for(NSDictionary *read in _dumpPassReads)dumpPrint(_dumpAppIndex,read);
  else dumpWrite("native-metal dump cb %llu: pass snapshots failed: %s\n",(unsigned long long)_dumpAppIndex,self.error.localizedDescription.UTF8String?:"command refused");
  _dumpPassReads=nil;
 }
 if(freezeWallpaperOn() && !self.failedLocally && self.status==MTLCommandBufferStatusCompleted &&
    self.wallpaperOutput && encodedWork.draws) {
  std::lock_guard<std::recursive_mutex> guard(gWallpaperLock);
  if(!gWallpaperFrozenCommand) {
   gWallpaperFrozenOutput=self.wallpaperOutput;gWallpaperFrozenCommand=traceNumber;gWallpaperFrozenAt=nowUs();
   GLOG(@"native-metal: wallpaper frozen after completed command %llu surface %u; later GPU commits remain pending",
        (unsigned long long)traceNumber,IOSurfaceGetID(gWallpaperFrozenOutput.surface));
  }
 }
 // Populate hardware timestamp counter samples and pending counter resolves before releasing resources or running completed handlers.
 [self finalizeCounterSamples];
 // Actual GPU completion (or a local refusal that never submitted) is the
 // release point. A retained completed command must not pin every old frame.
 frontStage(traceNumber,self.commitIndex,10);
 @synchronized(self){_openEncoder=nil;[_surfaces removeAllObjects];[_writtenSurfaces removeAllObjects];[_dirtyTiledShadows removeAllObjects];}
 [self disown];
 self.wallpaperOutput=nil;
 @synchronized(gInFlight){[gInFlight removeObject:self];}
 noteIdleCacheActivity();armIdleCacheTrim();
 // Surfaces this command buffer kept alive may now have no other owner: their held imports go.
 // Rate-limit routine import pruning off every 8.3ms frame completion (keep <=250ms responsiveness).
 {
  static std::atomic<uint64_t> lastTrimUs{0};
  const uint64_t tNow=nowUs();
  uint64_t prev=lastTrimUs.load(std::memory_order_relaxed);
  if(tNow>=prev+250000ull && lastTrimUs.compare_exchange_strong(prev,tNow,std::memory_order_relaxed))
   trimHeldImports(false);
 }
 frontStage(traceNumber,self.commitIndex,11);
 // A local refusal never reaches the runtime's completion: its runtime command buffer, which holds every resource its encoders
 // recorded, goes now, as Metal releases a failed command buffer's resources once it completes with its error, however long the
 // caller keeps the command buffer object. Every later answer of it is the frontend's (failedLocally).
 if(self.failedLocally) {
  std::lock_guard<std::mutex> guard(gRuntimeHandleLock);
  NmbCommandBuffer *handle=_handle;_handle=nullptr;
  nmb_command_buffer_release(handle);
 }
 NSArray *completedHandlers,*lateScheduled=nil,*fallbackPresents=nil;
 @synchronized(self){
  // A frontend refusal, a failed submission or a runtime completion without its scheduled callback (device loss) never scheduled.
  if(!_schedulingDelivered){_schedulingDelivered=YES;lateScheduled=[_scheduledHandlers copy];[_scheduledHandlers removeAllObjects];}
  if(_presentHandlers.count){fallbackPresents=[_presentHandlers copy];[_presentHandlers removeAllObjects];}
  completedHandlers=[_completedHandlers copy];[_completedHandlers removeAllObjects];
 }
 if(lateScheduled) {
  // Metal runs every scheduled handler once, before the completed handlers, whatever the command buffer's end (status Error here).
  // Dropping them hung AppleMetalGLRenderer's GLDContextRec::flushContextInternal for good: it commits, then waits with no timeout
  // on a group its scheduled handler leaves (bili Root-409, after a CVOpenGLESTextureCache video frame).
  static std::atomic<uint32_t> forced{0};
  const uint32_t n=++forced;
  if(n<=16 || n%256==0) {
   kernelLine("sched-late #%u cb=%u fail=%d sub=%d h=%u",n,self.commitIndex,self.failedLocally?1:0,self.submitted?1:0,(unsigned)lateScheduled.count);
   kernelText(n,"sched-late",self.encodeFailure.UTF8String);
  }
  for(MTLCommandBufferHandler block in lateScheduled)block((id<MTLCommandBuffer>)self);
  dispatch_group_leave(_schedulingHandlers);
 }
 if(!watched.empty()) {
  // A command buffer refused before its commit never hashed its sources.
  for(const WatchedSource &source:watched)
   if(!self.failedLocally && hashSource(source.bytes,source.length)!=source.hash) {
    const uint64_t raced=++gSourcesRaced[source.surface];
    if(raced<=50 || raced%500==0)
     GLOG(@"native-metal: source-race %s %ux%u, rows %u bytes: rewritten while the GPU could read it (%llu of %llu such sources)",
           source.surface?"IOSurface":"no-copy buffer",source.width,source.height,source.row,(unsigned long long)raced,
           (unsigned long long)gSourcesWatched[source.surface].load());
   }
  watched.clear();[_sampled removeAllObjects];
 }
 // The runtime reports Vulkan's DeviceLost as Metal's code 11 (see -error).
 const bool lost=!self.failedLocally && nmb_command_buffer_metal_error_code(_handle)==11;
 void (^run)(void)=^{
  frontStage(self->traceNumber,self.commitIndex,12);
  DetailCommandScope commandScope(self->traceNumber);
  for(MTLCommandBufferHandler block in fallbackPresents){DetailSpan timing(3,(uintptr_t)(__bridge void *)block,blockInvoke(block),true);block((id<MTLCommandBuffer>)self);}
  for(MTLCommandBufferHandler block in completedHandlers){DetailSpan timing(3,(uintptr_t)(__bridge void *)block,blockInvoke(block),true);block((id<MTLCommandBuffer>)self);}
  frontStage(self->traceNumber,self.commitIndex,13);
  dispatch_group_leave(self->_handlers);
  if(lost)endRenderServerAfterGpuLoss();
 };
 dispatch_queue_t queue=_queue.completionQueue;
 if(queue)dispatch_async(queue,run);else run();
 frontStage(traceNumber,self.commitIndex,14);
}
- (void)commit {
 if(self.committed){NBLOG(@"native-metal: commit twice");return;}
 // Guard against GLES-on-Metal (AppleMetalGLRenderer) committing while an encoder is still open
 // (bili-universal sched-late cb=7508 Problem::EncoderOpen). Auto-end cleanly before submit.
 NBEncoder *open=nil;
 @synchronized(self) {
  if(_openEncoder && !_openEncoder->_ended) {
   open=_openEncoder;
   open->_autoEndedOnCommit=true;
   _openEncoder=nil;
  }
 }
 if(open)[open endEncoding];
 [self flushTiledShadows];
 self.committed=YES;
 self.committedUs=nowUs();
 gLastCommitUs.store(self.committedUs,std::memory_order_release);
 noteIdleCacheActivity();
 if(traceWanted()){commitCpu=threadCpuUs();commitTid=threadIdLow();}
 if(encodedWork.pixels>=2000000)noteFrameGap(self.committedUs,createdUs);   // a frame's (the FG rows)
 {
  std::lock_guard<std::mutex> lock(gCommitLock);
  // Assign once under the same lock as publication. A concurrent commit cannot reuse this index.
  const uint32_t index=(uint32_t)(gCommits.fetch_add(1)+1);self.commitIndex=index;
  CommitRecord &r=gCommitRing[index%32];
  r={};r.index=index;r.committedUs=self.committedUs;r.ageUs=self.committedUs-createdUs;r.work=encodedWork;
 }
 dispatch_group_enter(_handlers);
 dispatch_group_enter(_schedulingHandlers);
 @synchronized(gInFlight){[gInFlight addObject:self];}
 startScheduleWatchdog();
 frontStage(traceNumber,self.commitIndex,2);
 const bool syncNonDisplay=!isRenderServer() && !_hasWaitEvent &&
  (_hasNoCopyWrite || writtenSurfacesNeedSyncOnCommit(_writtenSurfaces));
 ENCODE([self submit]);
 encodeFlush();
 // Stock IOSurface.kext IOSurfaceLock() does not wait on NativeAdreno fences or run
 // NativeAdrenoVm::acquireImported() CPU cache invalidation. Media/camera pipelines
 // (VTMetalTransfer/BWPixelTransfer/CMPhoto/AppleJPEG) may commit planar YCbCr or
 // no-copy GPU work and read it on CPU without calling waitUntilCompleted. Wait
 // synchronously on commit for non-display/no-copy writes (never UI render targets,
 // never if waitForEvent is encoded).
 if(syncNonDisplay && self.submitted && !self.failedLocally) {
  [self waitUntilCompleted];
 }
}
// The runtime's half of a commit, on the encoding thread after the command buffer's encoders.
- (void)submit {
 DetailCommandScope commandScope(traceNumber);
 frontStage(traceNumber,self.commitIndex,3);
 std::unique_lock<std::recursive_mutex> wallpaperLock(gWallpaperLock,std::defer_lock);
 if(freezeWallpaperOn()) {
  wallpaperLock.lock();
  if(gWallpaperFrozenCommand) {
   ++gWallpaperParked;
   // gInFlight and the runtime queue lease retain this pending command and its
   // resources. No GPU commit, scheduled callback or completed callback is made.
   return;
  }
  ++gWallpaperAllowed;
 }
 if(!self.encodeFailure) {
  frontStage(traceNumber,self.commitIndex,4);
  const uint64_t flushed=flushSurfaces(_surfaces);
  frontStage(traceNumber,self.commitIndex,5,flushed,(uint32_t)_surfaces.count);
  for(NBTexture *texture in _surfaces)nbVerifyStanding(texture);
  if(rotDiagOn() && isRenderServer()) {
   struct CmpSeen {uint32_t id,w,h,sd;};
   static std::mutex cmpLock;
   static CmpSeen cmpSeen[12]={};
   static unsigned cmpNext=0;
   static uint32_t lastWrW=0,lastWrH=0;
   std::lock_guard<std::mutex> guard(cmpLock);
   for(NBTexture *texture in _surfaces) {
    IOSurfaceRef s=texture.surface;
    if(!s)continue;
    const uint32_t w=(uint32_t)IOSurfaceGetWidth(s),h=(uint32_t)IOSurfaceGetHeight(s);
    if((uint64_t)w*h<500000ull)continue;
    const uint32_t sid=IOSurfaceGetID(s),sd=IOSurfaceGetSeed(s);
    if([_writtenSurfaces containsObject:texture]) {
     if(w!=lastWrW || h!=lastWrH) {
      lastWrW=w;lastWrH=h;
      kernelLine("rdim#%u id=%u %ux%u sd=%u",self.commitIndex,sid,w,h,sd);
     }
     continue;
    }
    int found=-1;
    for(int i=0;i<12;i++)if(cmpSeen[i].id==sid){found=i;break;}
    if(found<0 || cmpSeen[found].w!=w || cmpSeen[found].h!=h || cmpSeen[found].sd!=sd) {
     const int idx=found>=0?found:(int)(cmpNext++%12);
     cmpSeen[idx]={sid,w,h,sd};
     kernelLine("rcmp#%u id=%u %ux%u sd=%u",self.commitIndex,sid,w,h,sd);
    }
   }
  }
  if(gLogTextures)dumpSurfacesOnce(_surfaces,_resourceOwners);
  for(WatchedSource &source:watched){source.hash=hashSource(source.bytes,source.length);gSourcesWatched[source.surface]++;}
  // Completion owns this reference; the runtime orders the non-owning scheduled callback before it.
  void *context=(__bridge_retained void *)self;
  const uint64_t appIndex=self.dumpReadback?0:gAppCommits.fetch_add(1)+1;
  const auto range=dumpRange();
  const bool capture=appIndex && range.first && appIndex>=range.first && appIndex<(uint64_t)range.first+range.second;
  if(capture && dumpAtPassEnd()){self.dumpAppIndex=appIndex;dumpReadback(self,appIndex);}
  frontStage(traceNumber,self.commitIndex,6);
  _writtenSurfaceCount=(uint32_t)_writtenSurfaces.count;
  kernelGate=(earlyEligible ? _surfaces.count : _writtenSurfaces.count) && kernelGateOn() && nativeScanoutPending() && nmb_command_buffer_track_scanout_submission(_handle);
  // When KMD SubmitSurface (ABI 26/27) is active and every written IOSurface has a verified
  // global ID (<= 16 tracked surfaces, no rate-map split, and kernelGate ensures the
  // SubmitSurface ioctl reached KMD before didSchedule returns), cross-ring RB1->RB0
  // write-before-read ordering is enforced in KMD. Gate waitUntilScheduled pipelining to
  // light/normal (<= 8.5 ms) non-msaaCapped surface producers and bump seeds in didSchedule;
  // heavy producers and msaaCapped passes preserve the synchronous _surfaceReady wait.
  const bool heavyProd=heavySurfaceProducer(nowUs());
  const bool syncEn=nativeSurfaceSyncEnabled();
  const bool wsfOk=writtenSurfacesKmdSynced(_writtenSurfaces,_surfaces);
  const bool kmdSurfaceSync=!isRenderServer() && _writtenSurfaces.count && kernelGate && !_hasRateMap &&
   !_hasMsaaCappedPass && !heavyProd && syncEn && wsfOk;
  _kmdSurfaceSync=kmdSurfaceSync;
  if(rotDiagOn() && !isRenderServer() && _writtenSurfaces.count && !kmdSurfaceSync) {
   static std::atomic<uint32_t> ksyncLogs{0};
   const uint32_t n=ksyncLogs.fetch_add(1,std::memory_order_relaxed);
   if(n<4u) {
    unsigned id0=0,nonDisp=0,unassoc=0;
    for(NBTexture *t in _writtenSurfaces) {
     IOSurfaceRef s=t.surface;
     if(!s || IOSurfaceGetID(s)==0)id0++;
     else if(nbNonDisplaySurface(s,t.usage))nonDisp++;
     else if(![t backingBuffer] || ![t backingBuffer].surfaceAssociated)unassoc++;
    }
    kernelLine("ksync#%u kg%d rm%d mc%d hv%d en%d ok%d w%u/%u i%u n%u u%u",
               n+1u,kernelGate?1:0,_hasRateMap?1:0,_hasMsaaCappedPass?1:0,heavyProd?1:0,syncEn?1:0,wsfOk?1:0,
               (unsigned)_writtenSurfaces.count,(unsigned)_surfaces.count,id0,nonDisp,unassoc);
   }
  }
  // Encoding is drained before any state-reading wait. Install this group
  // before the runtime can call finish, and keep it for the CB's lifetime.
  if(!isRenderServer() && _writtenSurfaces.count && !kmdSurfaceSync) {
   _surfaceReady=dispatch_group_create();dispatch_group_enter(_surfaceReady);
  }
  if(nmb_command_buffer_on_completed(_handle,completed,context) &&
     nmb_command_buffer_on_scheduled(_handle,scheduled,context) && nmb_command_buffer_commit(_handle)) {
   frontStage(traceNumber,self.commitIndex,7);
   self.submitted=YES;
   if(capture && !dumpAtPassEnd())dumpReadback(self,appIndex);
   [self fireEarly];return;
  }
  (void)CFBridgingRelease(context);   // refused registration/commit cannot call the registered handlers
  [self refuse:[@"commit: " stringByAppendingString:lastError()]];
 }
 self.failedLocally=YES;gCommitFailures++;
 self.submitted=YES;
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),^{[self finish];});
}
- (void)fireEarly {
 if(!earlyEligible || encodedWork.passes==0 || !earlyOn())return;
 NSArray *handlers;
 @synchronized(self){handlers=[_completedHandlers copy];[_completedHandlers removeAllObjects];}
 if(!handlers.count)return;
 dispatch_queue_t queue=_queue.completionQueue?:dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0);
 dispatch_async(queue,^{for(MTLCommandBufferHandler block in handlers)block((id<MTLCommandBuffer>)self);});
}
using NativeScanoutPending = bool (*)(uint64_t device,uint64_t semaphore,uint64_t value);
static NativeScanoutPending nativeScanoutPending() {
 static const auto probe=[] {
  if(gLoaderPath.empty())return (NativeScanoutPending)nullptr;
  void *turnip=dlopen(gLoaderPath.c_str(),RTLD_NOW|RTLD_NOLOAD);
  return turnip ? (NativeScanoutPending)dlsym(turnip,"tu_darwin_scanout_submission_pending") : nullptr;
 }();
 return probe;
}
- (void)waitUntilCompleted {
 [self waitUntilCompletedWithQueued:nil caller:(uintptr_t)__builtin_return_address(0)];
}
- (void)waitUntilCompletedWithQueued:(void (^)(void))queued caller:(uintptr_t)caller {
 if(!self.committed)return;
 encodeDrain();
 if(queued && self.submitted && !self.failedLocally) {
  const auto probe=nativeScanoutPending();
  uint64_t signal[3]={};
  if(probe && nmb_command_buffer_scanout_submission_signal(_handle,signal) &&
     probe(signal[0],signal[1],signal[2]))queued();
 }
 const uint64_t began=nowUs();
 // As Metal's waitUntilCompleted: until the command buffer completes, with an error when the GPU was restarted under it (the kernel's
 // hangcheck ends a hang and the client whose work hung sees its device lost), never after a fixed time.
 if(!self.failedLocally && nmb_command_buffer_wait(_handle,0)!=0) {
  gWaitTimeouts++;
  NBLOG(@"native-metal: completion wait failed (status %llu)",(unsigned long long)nmb_command_buffer_status(_handle));
 }
 const uint32_t cpuStart=traceWanted()?threadCpuUs():0;
 dispatch_group_wait(_handlers,DISPATCH_TIME_FOREVER);
 if(traceWanted()) {
  TraceRec rec={};rec.type=2;rec.t0=began;rec.t1=nowUs();rec.tid=threadIdLow();rec.a=(uint32_t)caller;
  rec.cpu0=cpuStart;rec.cpu1=threadCpuUs();traceNote(rec.tid);tracePush(rec);
 }
 noteWaitCaller((uint64_t)caller&0xfffffffffull,(uint64_t)caller,nowUs()-began);
 if(rotDiagOn() && !isRenderServer()) {
  const uint64_t waited=nowUs()-began;
  if(_writtenSurfaces.count || waited>=5000)
   kernelLine("rwuc#%u w%u wsf%u",self.commitIndex,(unsigned)waited,(unsigned)_writtenSurfaces.count);
 }
 gTimeWaitCompleted.add(began);
}
// The scheduling watchdog (startScheduleWatchdog): a committed command buffer whose scheduled handlers have not run 2 s after its commit
// is reported once to the kernel log, with what decides the path: given to the runtime (sub), refused locally (fail, and the refusal's
// start), the runtime's status, and its encoded work. A legitimately long wait (a wait event nobody signals yet) reports too.
- (void)watchdogAt:(uint64_t)now {
 if(!self.committed || scheduleStuckReported || now<self.committedUs+2000000)return;
 @synchronized(self){if(_schedulingDelivered)return;}
 scheduleStuckReported=YES;
 static std::atomic<uint32_t> stuck{0};
 const uint32_t n=++stuck;
 if(n>16 && n%256)return;
 const bool sub=self.submitted,fail=self.failedLocally;
 unsigned long long status=0;
 if(sub && !fail){std::lock_guard<std::mutex> guard(gRuntimeHandleLock);if(_handle)status=nmb_command_buffer_status(_handle);}
 kernelLine("sched-stuck #%u cb=%u %llums sub=%d fail=%d st=%llu p%u d%u b%u",n,self.commitIndex,
            (unsigned long long)((now-self.committedUs)/1000),sub?1:0,fail?1:0,status,encodedWork.passes,encodedWork.draws,encodedWork.blits);
 kernelText(n,"sched-stuck",self.encodeFailure.UTF8String);
}
- (void)waitUntilScheduled {
 if(!self.committed)return;
 encodeDrain();
 const uint64_t began=nowUs();
 /* Cross-ring RB1->RB0 synchronization for CAMetalLayer.presentsWithTransaction=YES clients:
  * When KMD SubmitSurface (ABI 26/27) is NOT active or a written IOSurface lacks a verified
  * global ID (id==0), _surfaceReady is installed in -submit and we wait for full GPU completion +
  * IOSurface publication so RB0 (backboardd) never composites unwritten pixels or a stale seed.
  * When KMD SubmitSurface IS active with verified global IOSurface IDs, _surfaceReady is nil,
  * -didSchedule waits for kernelGate (SubmitSurface in KMD FIFO) + bumps the seed, and this call
  * waits only for scheduling so CPU frame N+1 pipelines over GPU frame N. */
 dispatch_group_t ready=_surfaceReady;
 if(ready && !self.failedLocally) {
  if(nmb_command_buffer_wait(_handle,0)!=0) {
   gWaitTimeouts++;
   NBLOG(@"native-metal: waitUntilScheduled(surface) wait failed (status %llu)",(unsigned long long)nmb_command_buffer_status(_handle));
  }
  const uint32_t cpuStart=traceWanted()?threadCpuUs():0;
  dispatch_group_wait(ready,DISPATCH_TIME_FOREVER);
  if(traceWanted()) {
   TraceRec rec={};rec.type=3;rec.t0=began;rec.t1=nowUs();rec.tid=threadIdLow();rec.a=(uint32_t)(uintptr_t)__builtin_return_address(0);
   rec.cpu0=cpuStart;rec.cpu1=threadCpuUs();traceNote(rec.tid);tracePush(rec);
  }
  gTimeWaitScheduled.add(began);
  if(rotDiagOn()) {
   const uint64_t waited=nowUs()-began;
   kernelLine("rwus#%u w%u sync=1 wsf%u",self.commitIndex,(unsigned)waited,_writtenSurfaceCount);
  }
  return;
 }
 if(!self.failedLocally && !nmb_command_buffer_wait_scheduled(_handle)){
  NBLOG(@"native-metal: waitUntilScheduled refused: %@",lastError());return;
 }
 const uint32_t cpuStart=traceWanted()?threadCpuUs():0;
 dispatch_group_wait(_schedulingHandlers,DISPATCH_TIME_FOREVER);
 if(_kmdSurfaceSync && rotKGateDeclined && !self.failedLocally) {
  // Rare 50 ms kernelGate timeout fallback: wait for GPU completion before presenting.
  if(nmb_command_buffer_wait(_handle,0)!=0) {
   gWaitTimeouts++;
   NBLOG(@"native-metal: waitUntilScheduled(kgate-fallback) wait failed (status %llu)",(unsigned long long)nmb_command_buffer_status(_handle));
  } else if(nmb_command_buffer_status(_handle)==MTLCommandBufferStatusCompleted) {
   [self bumpWrittenSurfaceSeeds];
  }
 }
 if(traceWanted()) {
  TraceRec rec={};rec.type=3;rec.t0=began;rec.t1=nowUs();rec.tid=threadIdLow();rec.a=(uint32_t)(uintptr_t)__builtin_return_address(0);
  rec.cpu0=cpuStart;rec.cpu1=threadCpuUs();traceNote(rec.tid);tracePush(rec);
 }
 gTimeWaitScheduled.add(began);
 if(rotDiagOn() && !isRenderServer()) {
  const uint64_t waited=nowUs()-began;
  if(_writtenSurfaceCount || waited>=5000)
   kernelLine("rwus#%u w%u kg%d dec%d wsf%u",self.commitIndex,(unsigned)waited,kernelGate?1:0,rotKGateDeclined?1:0,_writtenSurfaceCount);
 }
}
@end
extern "C" bool NBScanoutTrackSubmission(id<MTLCommandBuffer> commands) {
 if(!nativeScanoutPending() || ![commands isKindOfClass:[NBCommandBuffer class]])return false;
 return nmb_command_buffer_track_scanout_submission(((NBCommandBuffer *)commands).handle);
}
extern "C" void NBScanoutWaitForCompletion(id<MTLCommandBuffer> commands,void (^queued)(void)) {
 [(NBCommandBuffer *)commands waitUntilCompletedWithQueued:queued caller:(uintptr_t)__builtin_return_address(0)];
}
extern "C" bool NBScanoutReadCommandTiming(id<MTLCommandBuffer> commands, uint64_t *times) {
 if (![commands isKindOfClass:[NBCommandBuffer class]]) return false;
 NBCommandBuffer *buffer = (NBCommandBuffer *)commands;
 return buffer.submitted && !buffer.failedLocally && nmb_command_buffer_scanout_timing(buffer.handle,times);
}
// The scanout client: before it copies an offered frame, the GPU work committed up to then must be done.
extern "C" void NBWaitInFlight(uint64_t beforeUs) {
 if(!earlyOn())return;
 NSArray *pending;@synchronized(gInFlight){pending=gInFlight.allObjects;}
 for(NBCommandBuffer *commandBuffer in pending)
  if(commandBuffer.committed && !commandBuffer.failedLocally && commandBuffer.committedUs<=beforeUs)nmb_command_buffer_wait(commandBuffer.handle,0);
}
static void scheduled(void *context) {[(__bridge NBCommandBuffer *)context didSchedule];}
// A large extension can reach its Jetsam limit without system memory pressure.
// Sample its live footprint on a utility worker so cache reclamation cannot
// hold the GPU completion thread. Admit one check per second per process.
static void scheduleFootprintCheck() {
 if(isRenderServer())return;
 static std::atomic<uint64_t> nextCheckUs{0};
 const uint64_t now=nowUs();
 uint64_t due=nextCheckUs.load(std::memory_order_relaxed);
 if(now<due || !nextCheckUs.compare_exchange_strong(due,UINT64_MAX,std::memory_order_relaxed))return;
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
  @autoreleasepool {
   task_vm_info_data_t vmInfo{};
   mach_msg_type_number_t count=TASK_VM_INFO_COUNT;
   if(task_info(mach_task_self(),TASK_VM_INFO,(task_info_t)&vmInfo,&count)==KERN_SUCCESS &&
      vmInfo.phys_footprint>=(288ull<<20))
    native_bridge_metal_relieve_memory();
  }
  nextCheckUs.store(nowUs()+1000000ull,std::memory_order_relaxed);
 });
}
// The runtime's completion: the command buffer's own reference, taken at commit, is given back here.
static void completed(void *context) {
 gCompleted++;
 NBCommandBuffer *commandBuffer=(__bridge_transfer NBCommandBuffer *)context;
 // Release read-only IOSurface use-count pins (e.g. compositor reads) immediately after GPU
 // fence retirement, ahead of commit-ring statistics and gCommitLock, so pooled producers
 // checking IOSurfaceIsInUse() see retired frames free with minimum latency.
 if(!commandBuffer.writtenSurfaces.count) {
  [commandBuffer releaseCountedSurfaces];
 }
 if(iconMetalTrace() && !commandBuffer.failedLocally &&
    (commandBuffer->encodedWork.draws || commandBuffer->encodedWork.dispatches)) {
  static std::atomic<unsigned> sampled{0};
  if(sampled.load(std::memory_order_relaxed)<8 && sampled.fetch_add(1,std::memory_order_relaxed)<8) {
   const auto &work=commandBuffer->encodedWork;
   char text[88];
   snprintf(text,sizeof(text),"metal-work cb=%u st=%llu pass=%u draw=%u dispatch=%u px=%llu",
     (unsigned)commandBuffer.commitIndex,(unsigned long long)nmb_command_buffer_status(commandBuffer.handle),
     work.passes,work.draws,work.dispatches,(unsigned long long)work.pixels);
   iconMetalText(text);
  }
 }
 {
  const uint64_t took=nowUs()-commandBuffer.committedUs;
  {
   const bool frame=commandBuffer->encodedWork.pixels>=2000000;
   histAdd(frame?gHistFrameGpu:gHistOtherGpu,took);
   if(frame)histAdd(gHistFrameEncode,commandBuffer.committedUs-commandBuffer->createdUs);
  }
  gTimeEncodeToCommit.count++;gTimeEncodeToCommit.total+=took;
  uint64_t seen=gTimeEncodeToCommit.slowest.load();while(took>seen && !gTimeEncodeToCommit.slowest.compare_exchange_weak(seen,took)){}
  std::lock_guard<std::mutex> lock(gCommitLock);
  CommitRecord &r=gCommitRing[commandBuffer.commitIndex%32];
  if(r.index==commandBuffer.commitIndex) {
   r.callbackUs=took;
   if(traceWanted()) {
    traceStartWriter();traceNote(commandBuffer->createTid);
    if(commandBuffer->commitTid!=commandBuffer->createTid)traceNote(commandBuffer->commitTid);
    TraceRec rec={};rec.type=1;rec.idx=r.index;rec.t0=commandBuffer->createdUs;rec.t1=r.committedUs;rec.t2=r.scheduledUs>=0?r.committedUs+(uint64_t)r.scheduledUs:0;
    rec.t3=r.committedUs+took;rec.a=r.work.passes;rec.b=r.work.draws;rec.c=(uint32_t)(r.work.pixels>>10);rec.d=r.work.blits;
    rec.tid=commandBuffer->createTid;rec.cpu0=commandBuffer->createCpu;rec.cpu1=commandBuffer->commitCpu;rec.tid2=commandBuffer->commitTid;
    tracePush(rec);
   }
   if(r.work.passes>0 && r.work.pixels>0) {
    FrameAttribution &a=gAttribution;
    const uint64_t interval=a.prevCommitUs?r.committedUs-a.prevCommitUs:0;
    if(interval && interval<200000) {
     FrameAttribution::Bin &b=a.bins[interval<11000?0:interval<16700?1:interval<33000?2:3];
     b.n++;b.sumI+=interval;b.sumPg+=a.prevCtcUs;b.sumEnc+=r.ageUs;b.sumKpx+=a.prevKpx;
     b.sumRes+=(int64_t)interval-(int64_t)a.prevCtcUs-(int64_t)r.ageUs;
     if(a.prevKpx>30000)b.heavy++;
    }
    a.prevCommitUs=r.committedUs;a.prevCtcUs=took;a.prevKpx=r.work.pixels>>10;
   }
  }
 }
 [commandBuffer finish];
 scheduleFootprintCheck();
}

@implementation NBQueue
- (instancetype)init {
 if((self=[super init])) {
  _residencySets=[NSMutableSet set];
  _residencyMutation.store(0,std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(gPriorityLock);
  gQueuePriorities.add(_priority);auto p=gQueuePriorities.aggregate();nbForwardPriority(p.foreground,p.background);
 }
 return self;
}
- (void)dealloc {
 DetailSpan timing(18,(uintptr_t)_handle);
 nmb_queue_release(_handle);
 std::lock_guard<std::mutex> lock(gPriorityLock);
 gQueuePriorities.remove(_priority);auto p=gQueuePriorities.aggregate();nbForwardPriority(p.foreground,p.background);
}
- (void)addResidencySet:(id<MTLResidencySet>)residencySet {
 if(!residencySet || ![(id)residencySet isKindOfClass:[NBResidencySet class]])return;
 std::lock_guard<std::mutex> lock(_residencyLock);
 [_residencySets addObject:(NBResidencySet *)residencySet];
 _residencyMutation.fetch_add(1,std::memory_order_release);
}
- (void)addResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])residencySets count:(NSUInteger)count {
 if(!residencySets || !count)return;
 std::lock_guard<std::mutex> lock(_residencyLock);
 for(NSUInteger i=0;i<count;i++) {
  id rs=residencySets[i];
  if([rs isKindOfClass:[NBResidencySet class]])[_residencySets addObject:(NBResidencySet *)rs];
 }
 _residencyMutation.fetch_add(1,std::memory_order_release);
}
- (void)removeResidencySet:(id<MTLResidencySet>)residencySet {
 if(!residencySet || ![(id)residencySet isKindOfClass:[NBResidencySet class]])return;
 std::lock_guard<std::mutex> lock(_residencyLock);
 [_residencySets removeObject:(NBResidencySet *)residencySet];
 _residencyMutation.fetch_add(1,std::memory_order_release);
}
- (void)removeResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])residencySets count:(NSUInteger)count {
 if(!residencySets || !count)return;
 std::lock_guard<std::mutex> lock(_residencyLock);
 for(NSUInteger i=0;i<count;i++) {
  id rs=residencySets[i];
  if([rs isKindOfClass:[NBResidencySet class]])[_residencySets removeObject:(NBResidencySet *)rs];
 }
 _residencyMutation.fetch_add(1,std::memory_order_release);
}
- (NSArray<NBResidencySet *> *)residencySetsSnapshot:(uint64_t *)outMutation {
 std::lock_guard<std::mutex> lock(_residencyLock);
 if(outMutation)*outMutation=_residencyMutation.load(std::memory_order_acquire);
 return _residencySets.count?_residencySets.allObjects:nil;
}
- (id<MTLCommandBuffer>)commandBuffer {
 NmbCommandBuffer *handle=nmb_command_buffer_new(_handle);
 if(!handle){NBLOG(@"native-metal: commandBuffer refused: %@",lastError());return nil;}
 NBCommandBuffer *commandBuffer=[NBCommandBuffer new];commandBuffer.handle=handle;commandBuffer.queue=self;return (id<MTLCommandBuffer>)commandBuffer;
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {return [self commandBuffer];}
- (void)setSubmissionQueue:(dispatch_queue_t)queue {(void)queue;}   // submission happens on the caller's thread here
// setCompletionQueue: is the property's setter.
// Forward the current aggregate for this process's shared Vulkan queue.
- (BOOL)updatePriority:(NSUInteger)value background:(BOOL)background {
 if(value>5 || !NBQueuePriorities::valid((uint32_t)value,background))return NO;
 std::lock_guard<std::mutex> lock(gPriorityLock);
 const auto old=_priority;gQueuePriorities.remove(old);
 if(background)_priority.background=(uint32_t)value;else _priority.foreground=(uint32_t)value;
 gQueuePriorities.add(_priority);const auto effective=gQueuePriorities.aggregate();
 const bool accepted=nbForwardPriority(effective.foreground,effective.background);
 if(accepted)return YES;
 gQueuePriorities.remove(_priority);_priority=old;gQueuePriorities.add(old);return NO;
}
- (BOOL)setGPUPriority:(NSUInteger)priority {return [self updatePriority:priority background:NO];}
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority {return [self updatePriority:priority background:YES];}
- (NSUInteger)getGPUPriority {std::lock_guard<std::mutex> lock(gPriorityLock);return _priority.foreground;}
- (NSUInteger)getBackgroundGPUPriority {std::lock_guard<std::mutex> lock(gPriorityLock);return _priority.background;}
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)d {(void)d;return [self commandBuffer];}
@end

// ---- the device ----
template <typename T> static T failWith(NSError **error,NSString *what,T value) {
 static std::atomic<int> told{0};
 if(told.fetch_add(1)<64)NBLOG(@"native-metal: %@ refused: %@",what,lastError());else noteProblem([NSString stringWithFormat:@"%@: %@",what,lastError()]);
 if(error)*error=nbError([NSString stringWithFormat:@"%@: %@",what,lastError()]);
 return value;
}
// OS-version-independent caller offset list for pipeline journal diagnostics (zero hardcoded dyld offsets).
static std::string quartzCoreCallers() {
 void *frames[24];const int n=backtrace(frames,24);
 std::string out="bt";char item[64];unsigned kept=0;
 for(int i=1;i<n && kept<8;i++) {
  Dl_info info{};
  if(!dladdr(frames[i],&info) || !info.dli_fname || !info.dli_fbase)continue;
  const char *base=strrchr(info.dli_fname,'/');base=base?base+1:info.dli_fname;
  snprintf(item,sizeof item," %.20s+%lx",base,(unsigned long)((uintptr_t)frames[i]-(uintptr_t)info.dli_fbase));
  out+=item;++kept;
 }
 return out;
}
// What a creation cost beyond its wall time (int-156: a translation the host does in 6 ms took 665 ms on the tablet, whose single core is
// as fast): this thread's CPU time (user and system, microseconds) and the task's page faults, page-ins and context switches. A creation
// whose CPU time is near its wall time computed; one whose faults are many paid the 4 KiB fault path; one far below it waited.
struct NBCost {
 uint64_t user=0,system=0;int64_t faults=0,pageins=0,switches=0;
 static NBCost now() {
  NBCost c;thread_basic_info_data_t t{};mach_msg_type_number_t n=THREAD_BASIC_INFO_COUNT;mach_port_t self=mach_thread_self();
  if(thread_info(self,THREAD_BASIC_INFO,(thread_info_t)&t,&n)==KERN_SUCCESS) {
   c.user=(uint64_t)t.user_time.seconds*1000000+t.user_time.microseconds;c.system=(uint64_t)t.system_time.seconds*1000000+t.system_time.microseconds;
  }
  mach_port_deallocate(mach_task_self(),self);
  task_events_info_data_t e{};n=TASK_EVENTS_INFO_COUNT;
  if(task_info(mach_task_self(),TASK_EVENTS_INFO,(task_info_t)&e,&n)==KERN_SUCCESS){c.faults=e.faults;c.pageins=e.pageins;c.switches=e.csw;}
  return c;
 }
 std::string since(const NBCost &b) const {
  char text[128];snprintf(text,sizeof text," cpu=%llu sys=%llu flt=%lld pin=%lld csw=%lld",(unsigned long long)(user+system-b.user-b.system),
      (unsigned long long)(system-b.system),(long long)(faults-b.faults),(long long)(pageins-b.pageins),(long long)(switches-b.switches));
  return text;
 }
};
// One journal line of a render pipeline creation begun at `began` (microseconds), `refused` its refusal or null. The label is the
// caller's name for the pipeline (QuartzCore's: its spec's encoded name).
static void journalRenderPipeline(MTLRenderPipelineDescriptor *d,uint64_t began,const char *refused,const std::string &cost) {
 if(gJournalPath.empty())return;
 const uint64_t ended=nowUs();uint64_t tid=0;pthread_threadid_np(nullptr,&tid);
 char head[256];
 snprintf(head,sizeof head,"R t=%llu tid=%llu main=%d us=%llu ok=%d samples=%lu topo=%lu ds=%lu/%lu",(unsigned long long)((began-gJournalBegan)/1000),
     (unsigned long long)tid,pthread_main_np(),(unsigned long long)(ended-began),refused?0:1,(unsigned long)d.rasterSampleCount,
     (unsigned long)d.inputPrimitiveTopology,(unsigned long)d.depthAttachmentPixelFormat,(unsigned long)d.stencilAttachmentPixelFormat);
 std::string line=head;
 line+=cost;
 line+=" label=";line+=d.label.length?d.label.UTF8String:"-";
 for(unsigned i=0;i<8;i++) {
  MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[i];if(a.pixelFormat==MTLPixelFormatInvalid)continue;
  snprintf(head,sizeof head," c%u=%lu:%lu:%d:%lu:%lu:%lu:%lu:%lu:%lu",i,(unsigned long)a.pixelFormat,(unsigned long)a.writeMask,(int)a.blendingEnabled,
      (unsigned long)a.sourceRGBBlendFactor,(unsigned long)a.destinationRGBBlendFactor,(unsigned long)a.rgbBlendOperation,(unsigned long)a.sourceAlphaBlendFactor,
      (unsigned long)a.destinationAlphaBlendFactor,(unsigned long)a.alphaBlendOperation);
  line+=head;
 }
 if(MTLVertexDescriptor *v=d.vertexDescriptor)for(unsigned i=0;i<31;i++) {
  MTLVertexAttributeDescriptor *a=v.attributes[i];if(a.format==MTLVertexFormatInvalid)continue;
  MTLVertexBufferLayoutDescriptor *l=v.layouts[a.bufferIndex<31?a.bufferIndex:0];
  snprintf(head,sizeof head," a%u=%lu:%lu:%lu:%lu:%lu:%lu",i,(unsigned long)a.format,(unsigned long)a.offset,(unsigned long)a.bufferIndex,(unsigned long)l.stride,
      (unsigned long)l.stepFunction,(unsigned long)l.stepRate);
  line+=head;
 }
 NBFunction *vf=[(id)d.vertexFunction isKindOfClass:[NBFunction class]]?(NBFunction *)d.vertexFunction:nil;
 NBFunction *ff=[(id)d.fragmentFunction isKindOfClass:[NBFunction class]]?(NBFunction *)d.fragmentFunction:nil;
 line+=" | v ";line+=vf?vf.name.UTF8String:"-";line+=" ";line+=vf?vf.constantsText:"";
 line+=" | f ";line+=ff?ff.name.UTF8String:"-";line+=" ";line+=ff?ff.constantsText:"";
 if(refused){line+=" | refused ";line+=refused;}
 line+=" | ";line+=quartzCoreCallers();
 for(char &c:line)if(c=='\n')c=' ';
 journal(line);
}
// A render pipeline descriptor in the bridge's form; false, with the error, for a function of another device.
// A render descriptor with the storage its linked-function and preloaded-library arrays point into (it outlives every call that reads the descriptor).
struct NBRenderDescriptor : NmbRenderPipelineDescriptor {
 std::vector<NmbFunction *> linked[6];
 std::vector<NmbDynamicLibrary *> preloaded[2];
};
static bool dynamicLibraryHandles(NSArray<id<MTLDynamicLibrary>> *libraries,std::vector<NmbDynamicLibrary *> &out) {
 out.clear();
 for(id lib in libraries) {
  if(![lib isKindOfClass:[NBDynamicLibrary class]] || ![(NBDynamicLibrary *)lib handle])return false;
  out.push_back([(NBDynamicLibrary *)lib handle]);
 }
 return true;
}
// The OpenGL ES renderer's private pipeline-descriptor properties (Apple SPI on _MTLRenderPipelineDescriptor: alpha test, logic operation,
// sample mask/coverage, OpenGL mode), read by key where the descriptor answers (a bool's getter is `name` or `isName`); nil where not.
static NSNumber *privateDescriptorValue(id d,const char *name) {
 char is[64];snprintf(is,sizeof is,"is%c%s",(char)toupper((unsigned char)name[0]),name+1);
 for(const char *getter:{name,(const char *)is}) {
  if(![d respondsToSelector:sel_registerName(getter)])continue;
  @try{id v=[d valueForKey:@(getter)];if([v isKindOfClass:[NSNumber class]])return v;}@catch(...){}
 }
 return nil;
}
static void privateRenderState(MTLRenderPipelineDescriptor *d,NmbRenderPipelineDescriptor::NmbPrivateRenderState *out) {
 NSNumber *mask=privateDescriptorValue(d,"sampleMask"),*coverage=privateDescriptorValue(d,"sampleCoverage"),*invert=privateDescriptorValue(d,"sampleCoverageInvert"),
  *alpha=privateDescriptorValue(d,"alphaTestEnabled"),*alphaFunction=privateDescriptorValue(d,"alphaTestFunction"),
  *logic=privateDescriptorValue(d,"logicOperationEnabled"),*logicOperation=privateDescriptorValue(d,"logicOperation"),
  *clip=privateDescriptorValue(d,"clipDistanceEnableMask"),*clamp=privateDescriptorValue(d,"fragmentDepthCompareClampMask"),
  *gl=privateDescriptorValue(d,"openGLModeEnabled");
 const uint64_t sampleMask=mask?mask.unsignedLongLongValue:UINT64_MAX;
 const float sampleCoverage=coverage?coverage.floatValue:1.0f;
 // Metal's defaults (the runtime's PrivateRenderState::new) leave the descriptor as it was: only a descriptor that sets something sends it.
 const bool changed=(mask && (sampleMask&0xffffffffull)!=0xffffffffull) || sampleCoverage!=1.0f || alpha.boolValue || logic.boolValue ||
                    clamp.unsignedIntValue!=0 || gl.boolValue;
 if(!changed)return;
 uint32_t coverageBits;memcpy(&coverageBits,&sampleCoverage,sizeof coverageBits);
 *out={1,sampleMask,(uint64_t)coverageBits,(uint64_t)invert.boolValue,(uint64_t)alpha.boolValue,alphaFunction.unsignedLongLongValue,
       (uint64_t)logic.boolValue,logicOperation.unsignedLongLongValue,clip?clip.unsignedLongLongValue:0xff,(uint64_t)clamp.unsignedIntValue,(uint64_t)gl.boolValue};
 static std::atomic<int> told{0};
 if(told.fetch_add(1)<8)NBLOG(@"native-metal: GL pipeline state: alpha test %d func %llu logic %d op %llu coverage %g mask %llx clamp %x glmode %d",
  (int)alpha.boolValue,alphaFunction.unsignedLongLongValue,(int)logic.boolValue,logicOperation.unsignedLongLongValue,sampleCoverage,
  (unsigned long long)sampleMask,clamp.unsignedIntValue,(int)gl.boolValue);
}
static bool renderDescriptor(MTLRenderPipelineDescriptor *d,NBRenderDescriptor *p,NSError **error) {
 if(![(id)d.vertexFunction isKindOfClass:[NBFunction class]] || (d.fragmentFunction && ![(id)d.fragmentFunction isKindOfClass:[NBFunction class]])) {
  if(error)*error=nbError(@"foreign function");return false;
 }
 if(![(NBFunction *)d.vertexFunction handle] || (d.fragmentFunction && ![(NBFunction *)d.fragmentFunction handle])) {
  if(error)*error=nbError(@"a Core Image kernel function is only stitched");return false;
 }
 p->vertex=[(NBFunction *)d.vertexFunction handle];p->fragment=d.fragmentFunction?[(NBFunction *)d.fragmentFunction handle]:nullptr;
 // Each stage's visible functions (MTLRenderPipelineDescriptor vertexLinkedFunctions/fragmentLinkedFunctions): RenderBox's fragment
 // functions call custom_blend through them; without them the runtime refused the pipeline (MissingInput LinkedFunction) and the render
 // server aborted in CA::OGL::MetalContext::create_pipeline_state.
 MTLLinkedFunctions *stages[2]={d.vertexLinkedFunctions,d.fragmentLinkedFunctions};
 for(unsigned stage=0;stage<2;++stage) {
  MTLLinkedFunctions *linked=stages[stage];
  if(!linkedHandles(linked.functions,p->linked[stage*3]) || !linkedHandles(linked.privateFunctions,p->linked[stage*3+1]) ||
     !linkedHandles(linked.binaryFunctions,p->linked[stage*3+2])) {
   if(error)*error=nbError(@"foreign linked function");return false;
  }
 }
 if(!dynamicLibraryHandles(d.vertexPreloadedLibraries,p->preloaded[0]) ||
    !dynamicLibraryHandles(d.fragmentPreloadedLibraries,p->preloaded[1])) {
  if(error)*error=nbError(@"foreign dynamic library");return false;
 }
 p->vertex_linked=p->linked[0].data();p->vertex_linked_count=p->linked[0].size();
 p->vertex_private_linked=p->linked[1].data();p->vertex_private_linked_count=p->linked[1].size();
 p->vertex_binary_linked=p->linked[2].data();p->vertex_binary_linked_count=p->linked[2].size();
 p->fragment_linked=p->linked[3].data();p->fragment_linked_count=p->linked[3].size();
 p->fragment_private_linked=p->linked[4].data();p->fragment_private_linked_count=p->linked[4].size();
 p->fragment_binary_linked=p->linked[5].data();p->fragment_binary_linked_count=p->linked[5].size();
 p->vertex_preloaded=p->preloaded[0].data();p->vertex_preloaded_count=p->preloaded[0].size();
 p->fragment_preloaded=p->preloaded[1].data();p->fragment_preloaded_count=p->preloaded[1].size();
 p->support_adding_vertex_binary_functions=d.supportAddingVertexBinaryFunctions;
 p->support_adding_fragment_binary_functions=d.supportAddingFragmentBinaryFunctions;
 p->max_vertex_call_stack_depth=d.maxVertexCallStackDepth;
 p->max_fragment_call_stack_depth=d.maxFragmentCallStackDepth;
 for(unsigned i=0;i<8;i++) {
  MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[i];
  p->colors[i]={(uint64_t)a.pixelFormat,(uint64_t)a.writeMask,(uint64_t)a.blendingEnabled,(uint64_t)a.sourceRGBBlendFactor,(uint64_t)a.destinationRGBBlendFactor,
      (uint64_t)a.rgbBlendOperation,(uint64_t)a.sourceAlphaBlendFactor,(uint64_t)a.destinationAlphaBlendFactor,(uint64_t)a.alphaBlendOperation};
 }
 p->depth_format=d.depthAttachmentPixelFormat;p->stencil_format=d.stencilAttachmentPixelFormat;p->samples=singleSample()?1:d.rasterSampleCount;
 p->topology=d.inputPrimitiveTopology;p->rasterization=d.rasterizationEnabled;
 p->indirect=d.supportIndirectCommandBuffers;
 privateRenderState(d,&p->private_state);
 if(MTLVertexDescriptor *v=d.vertexDescriptor) {
  for(unsigned i=0;i<31;i++) {
   MTLVertexAttributeDescriptor *a=v.attributes[i];if(a.format==MTLVertexFormatInvalid)continue;
   p->vertex_inputs=1;p->attributes[i]={(uint64_t)a.format,a.offset,a.bufferIndex};
   if(a.bufferIndex<31){MTLVertexBufferLayoutDescriptor *l=v.layouts[a.bufferIndex];p->layouts[a.bufferIndex]={l.stride,(uint64_t)l.stepFunction,l.stepRate};}
  }
 }
 // A post-tessellation vertex function's pipeline draws patches with the descriptor's tessellation state (GFXBench's Car Chase).
 if(nmb_function_patch_type(p->vertex)!=MTLPatchTypeNone)
  p->tessellation={1,d.maxTessellationFactor,(uint64_t)d.tessellationPartitionMode,(uint64_t)d.tessellationFactorFormat,
      (uint64_t)d.tessellationFactorStepFunction,(uint64_t)d.tessellationOutputWindingOrder,(uint64_t)d.tessellationControlPointIndexType,
      (uint64_t)d.tessellationFactorScaleEnabled};
 if(gDumpTessellation && p->tessellation.tessellates) {
  NSMutableString *line=[NSMutableString stringWithFormat:@"=== native-metal tessellation pipeline %@: vertex %@ fragment %@ patch type %llu control points %llu "
   @"max factor %lu partition %lu factor format %lu step %lu winding %lu index type %lu scale %d\n",d.label,d.vertexFunction.name,d.fragmentFunction.name,
   (unsigned long long)nmb_function_patch_type(p->vertex),(unsigned long long)nmb_function_patch_control_point_count(p->vertex),
   (unsigned long)d.maxTessellationFactor,(unsigned long)d.tessellationPartitionMode,(unsigned long)d.tessellationFactorFormat,
   (unsigned long)d.tessellationFactorStepFunction,(unsigned long)d.tessellationOutputWindingOrder,(unsigned long)d.tessellationControlPointIndexType,
   d.tessellationFactorScaleEnabled];
  if(MTLVertexDescriptor *v=d.vertexDescriptor)for(unsigned i=0;i<31;i++) {
   MTLVertexAttributeDescriptor *a=v.attributes[i];if(a.format==MTLVertexFormatInvalid)continue;
   MTLVertexBufferLayoutDescriptor *l=v.layouts[a.bufferIndex];
   [line appendFormat:@"    attribute %u format %lu offset %lu buffer %lu stride %lu step %lu rate %lu\n",i,(unsigned long)a.format,(unsigned long)a.offset,
    (unsigned long)a.bufferIndex,(unsigned long)l.stride,(unsigned long)l.stepFunction,(unsigned long)l.stepRate];
  }
  dumpText(line);
 }
 return true;
}
// NATIVE_METAL_DUMP_CB: a render pipeline's functions, color formats (b blends, m its write mask), depth format and vertex layout
// (attribute=format@offset/buffer, layout=stride/step/rate), for its draws' lines.
// A client pipeline's short description for the bd# lines: "v <name>[glir tag/bytes] f <name>[...] c0 f<fmt> wm<mask> bl<on> s,d,op/s,d,op
// a<i>=<fmt>:<offset>:<buffer>:<stride>".
static NSString *pipelineTraceInfo(MTLRenderPipelineDescriptor *d,std::array<uint32_t,31> &strides) {
 auto fn=[](id<MTLFunction> f)->NSString * {
  if(!f)return @"-";
  NSData *blob=objc_getAssociatedObject(f,sel_registerName("nbGLESIRBlob"));
  uint32_t tag=0;if(blob.length>=4)memcpy(&tag,blob.bytes,4);
  return blob?[NSString stringWithFormat:@"%@[gl%u/%lu]",f.name.length?f.name:@"?",tag,(unsigned long)blob.length]:(f.name.length?f.name:@"?");
 };
 MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[0];
 NSMutableString *s=[NSMutableString stringWithFormat:@"v %@ f %@ c0 f%lu wm%lu bl%d %lu,%lu,%lu/%lu,%lu,%lu",fn(d.vertexFunction),fn(d.fragmentFunction),
   (unsigned long)a.pixelFormat,(unsigned long)a.writeMask,(int)a.blendingEnabled,(unsigned long)a.sourceRGBBlendFactor,(unsigned long)a.destinationRGBBlendFactor,
   (unsigned long)a.rgbBlendOperation,(unsigned long)a.sourceAlphaBlendFactor,(unsigned long)a.destinationAlphaBlendFactor,(unsigned long)a.alphaBlendOperation];
 strides.fill(0);
 if(MTLVertexDescriptor *v=d.vertexDescriptor) {
  for(unsigned i=0;i<31;i++)strides[i]=(uint32_t)v.layouts[i].stride;
  for(unsigned i=0;i<31;i++) {
   MTLVertexAttributeDescriptor *x=v.attributes[i];if(x.format==MTLVertexFormatInvalid)continue;
   [s appendFormat:@" a%u=%lu:%lu:%lu:%u",i,(unsigned long)x.format,(unsigned long)x.offset,(unsigned long)x.bufferIndex,
    x.bufferIndex<31?strides[x.bufferIndex]:0];
  }
 } else [s appendString:@" novd"];
 return s;
}
static NSString *renderDumpInfo(MTLRenderPipelineDescriptor *d) {
 if(dumpRange().first) {
  NBFunction *vertex=[(id)d.vertexFunction isKindOfClass:[NBFunction class]]?(NBFunction *)d.vertexFunction:nil;
  NBFunction *fragment=[(id)d.fragmentFunction isKindOfClass:[NBFunction class]]?(NBFunction *)d.fragmentFunction:nil;
  dumpWrite("native-metal dump pipeline %s | v %s source %s %s | f %s source %s %s\n",d.label.UTF8String?:"-",
      vertex.name.UTF8String?:"-",vertex.sourceName.UTF8String?:"-",vertex?vertex.constantsText.c_str():"",
      fragment.name.UTF8String?:"-",fragment.sourceName.UTF8String?:"-",fragment?fragment.constantsText.c_str():"");
  if(vertex)dumpShaderFunction(vertex);if(fragment)dumpShaderFunction(fragment);
 }
 NSMutableString *s=[NSMutableString stringWithFormat:@"%@ v=%@ f=%@",d.label?:@"-",d.vertexFunction.name?:@"-",d.fragmentFunction.name?:@"-"];
 for(unsigned i=0;i<8;i++) {
  MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[i];if(a.pixelFormat==MTLPixelFormatInvalid)continue;
  [s appendFormat:@" c%u=f%lu%@",i,(unsigned long)a.pixelFormat,a.blendingEnabled?@"b":@""];
  if(a.writeMask!=MTLColorWriteMaskAll)[s appendFormat:@"m%lu",(unsigned long)a.writeMask];
 }
 if(d.depthAttachmentPixelFormat)[s appendFormat:@" d=f%lu",(unsigned long)d.depthAttachmentPixelFormat];
 if(d.stencilAttachmentPixelFormat)[s appendFormat:@" s=f%lu",(unsigned long)d.stencilAttachmentPixelFormat];
 if(d.rasterSampleCount>1)[s appendFormat:@" samples %lu",(unsigned long)d.rasterSampleCount];
 if(!d.rasterizationEnabled)[s appendString:@" no rasterization"];
 if(MTLVertexDescriptor *v=d.vertexDescriptor)for(unsigned i=0;i<31;i++) {
  MTLVertexAttributeDescriptor *a=v.attributes[i];if(a.format==MTLVertexFormatInvalid)continue;
  MTLVertexBufferLayoutDescriptor *l=v.layouts[a.bufferIndex];
  [s appendFormat:@" a%u=%lu@%lu/b%lu=%lu/%lu/%lu",i,(unsigned long)a.format,(unsigned long)a.offset,(unsigned long)a.bufferIndex,
   (unsigned long)l.stride,(unsigned long)l.stepFunction,(unsigned long)l.stepRate];
 }
 return s;
}

// ---- pipeline reflection ----
// The `reflection:` of a pipeline's creation, from the runtime's JSON (nmb_*_pipeline_reflection): subclasses of Metal's own reflection
// classes (MTLArgument, which also answers MTLBinding's selectors, MTLStructType, MTLStructMember, MTLArrayType, MTLPointerType,
// MTLTextureReferenceType and the pipeline reflections), so a caller's class checks pass and a getter not answered here is the base
// class's. GFXBench's NGL engine (Aztec Ruins) reads every uniform's offset and every texture's index from it: without it, it binds
// nothing and every draw reads zeros.
@class NBStructType,NBArrayType,NBPointerType,NBTextureReferenceType;
static NSUInteger reflectionValue(NSDictionary *json,NSString *key) {return [json[key] unsignedIntegerValue];}
static NBStructType *reflectionStruct(NSDictionary *json);
static NBArrayType *reflectionArray(NSDictionary *json);
static NBPointerType *reflectionPointer(NSDictionary *json);
static NBTextureReferenceType *reflectionTexture(NSDictionary *json);
@interface NBTextureReferenceType : MTLTextureReferenceType
@property(nonatomic,strong) NSDictionary *json;
@end
@implementation NBTextureReferenceType
- (MTLDataType)dataType {return MTLDataTypeTexture;}
- (MTLDataType)textureDataType {return (MTLDataType)reflectionValue(_json,@"dataType");}
- (MTLTextureType)textureType {return (MTLTextureType)reflectionValue(_json,@"textureType");}
- (MTLBindingAccess)access {return (MTLBindingAccess)reflectionValue(_json,@"access");}
- (BOOL)isDepthTexture {return [_json[@"depth"] boolValue];}
@end
@interface NBPointerType : MTLPointerType
@property(nonatomic,strong) NSDictionary *json;
@end
@implementation NBPointerType
- (MTLDataType)dataType {return MTLDataTypePointer;}
- (MTLDataType)elementType {return (MTLDataType)reflectionValue(_json,@"elementType");}
- (MTLBindingAccess)access {return (MTLBindingAccess)reflectionValue(_json,@"access");}
- (NSUInteger)alignment {return reflectionValue(_json,@"alignment");}
- (NSUInteger)dataSize {return reflectionValue(_json,@"size");}
- (BOOL)elementIsArgumentBuffer {return [_json[@"argumentBuffer"] boolValue];}
- (MTLStructType *)elementStructType {return (MTLStructType *)reflectionStruct(_json[@"struct"]);}
- (MTLArrayType *)elementArrayType {return (MTLArrayType *)reflectionArray(_json[@"array"]);}
@end
@interface NBArrayType : MTLArrayType
@property(nonatomic,strong) NSDictionary *json;
@end
@implementation NBArrayType
- (MTLDataType)dataType {return MTLDataTypeArray;}
- (MTLDataType)elementType {return (MTLDataType)reflectionValue(_json,@"elementType");}
- (NSUInteger)arrayLength {return reflectionValue(_json,@"length");}
- (NSUInteger)stride {return reflectionValue(_json,@"stride");}
- (NSUInteger)argumentIndexStride {return reflectionValue(_json,@"argumentIndexStride");}
- (MTLStructType *)elementStructType {return (MTLStructType *)reflectionStruct(_json[@"struct"]);}
- (MTLArrayType *)elementArrayType {return (MTLArrayType *)reflectionArray(_json[@"array"]);}
- (MTLPointerType *)elementPointerType {return (MTLPointerType *)reflectionPointer(_json[@"pointer"]);}
- (MTLTextureReferenceType *)elementTextureReferenceType {return (MTLTextureReferenceType *)reflectionTexture(_json[@"texture"]);}
@end
@interface NBStructMember : MTLStructMember
@property(nonatomic,strong) NSDictionary *json;
@end
@implementation NBStructMember
- (NSString *)name {return _json[@"name"];}
- (NSUInteger)offset {return reflectionValue(_json,@"offset");}
- (MTLDataType)dataType {return (MTLDataType)reflectionValue(_json,@"dataType");}
- (NSUInteger)argumentIndex {return reflectionValue(_json,@"argumentIndex");}
- (MTLStructType *)structType {return (MTLStructType *)reflectionStruct(_json[@"struct"]);}
- (MTLArrayType *)arrayType {return (MTLArrayType *)reflectionArray(_json[@"array"]);}
- (MTLPointerType *)pointerType {return (MTLPointerType *)reflectionPointer(_json[@"pointer"]);}
- (MTLTextureReferenceType *)textureReferenceType {return (MTLTextureReferenceType *)reflectionTexture(_json[@"texture"]);}
@end
@interface NBStructType : MTLStructType
@property(nonatomic,strong) NSArray *memberList;
@end
@implementation NBStructType
- (MTLDataType)dataType {return MTLDataTypeStruct;}
- (NSArray<MTLStructMember *> *)members {return _memberList;}
- (MTLStructMember *)memberByName:(NSString *)name {
 for(NBStructMember *member in _memberList)if([member.name isEqualToString:name])return member;
 return nil;
}
@end
static NBStructType *reflectionStruct(NSDictionary *json) {
 if(![json isKindOfClass:[NSDictionary class]])return nil;
 NSMutableArray *members=[NSMutableArray array];
 for(NSDictionary *m in json[@"members"]){NBStructMember *member=[NBStructMember new];member.json=m;[members addObject:member];}
 NBStructType *type=[NBStructType new];type.memberList=members;return type;
}
static NBArrayType *reflectionArray(NSDictionary *json) {
 if(![json isKindOfClass:[NSDictionary class]])return nil;
 NBArrayType *type=[NBArrayType new];type.json=json;return type;
}
static NBPointerType *reflectionPointer(NSDictionary *json) {
 if(![json isKindOfClass:[NSDictionary class]])return nil;
 NBPointerType *type=[NBPointerType new];type.json=json;return type;
}
static NBTextureReferenceType *reflectionTexture(NSDictionary *json) {
 if(![json isKindOfClass:[NSDictionary class]])return nil;
 NBTextureReferenceType *type=[NBTextureReferenceType new];type.json=json;return type;
}
// One argument: MTLArgument's getters, and MTLBinding's (with MTLBufferBinding's, MTLTextureBinding's and MTLThreadgroupBinding's),
// whose `type` values are MTLArgumentType's.
@interface NBArgument : MTLArgument
@property(nonatomic,strong) NSDictionary *json;
@property(nonatomic,strong) NBStructType *madeStruct;   // made once: callers walk its members by identity
@end
@implementation NBArgument
- (NSString *)name {return _json[@"name"];}
- (MTLArgumentType)type {return (MTLArgumentType)reflectionValue(_json,@"type");}
- (MTLBindingAccess)access {return (MTLBindingAccess)reflectionValue(_json,@"access");}
- (NSUInteger)index {return reflectionValue(_json,@"index");}
- (BOOL)isActive {return [_json[@"used"] boolValue];}
- (BOOL)isUsed {return self.isActive;}
- (BOOL)isArgument {return [_json[@"argument"] boolValue];}
- (NSUInteger)bufferAlignment {return reflectionValue(_json[@"buffer"],@"alignment");}
- (NSUInteger)bufferDataSize {return reflectionValue(_json[@"buffer"],@"size");}
- (MTLDataType)bufferDataType {return (MTLDataType)reflectionValue(_json[@"buffer"],@"dataType");}
- (MTLStructType *)bufferStructType {
 if(!_madeStruct)_madeStruct=reflectionStruct(_json[@"buffer"][@"struct"]);
 return _madeStruct;
}
- (MTLPointerType *)bufferPointerType {return (MTLPointerType *)reflectionPointer(_json[@"buffer"][@"pointer"]);}
- (NSUInteger)threadgroupMemoryAlignment {return reflectionValue(_json[@"threadgroup"],@"alignment");}
- (NSUInteger)threadgroupMemoryDataSize {return reflectionValue(_json[@"threadgroup"],@"size");}
- (MTLTextureType)textureType {return (MTLTextureType)reflectionValue(_json[@"texture"],@"textureType");}
- (MTLDataType)textureDataType {return (MTLDataType)reflectionValue(_json[@"texture"],@"dataType");}
- (BOOL)isDepthTexture {return [_json[@"texture"][@"depth"] boolValue];}
- (NSUInteger)arrayLength {return _json[@"texture"]?reflectionValue(_json[@"texture"],@"arrayLength"):1;}
- (NSString *)description {return [NSString stringWithFormat:@"<NBArgument %@ type %lu index %lu>",self.name,(unsigned long)self.type,(unsigned long)self.index];}
@end
@interface NBRenderPipelineReflection : MTLRenderPipelineReflection
@property(nonatomic,strong) NSArray *vertexList,*fragmentList,*objectList,*meshList;
@property(nonatomic) uint64_t usage;
@end
@implementation NBRenderPipelineReflection
- (NSArray *)vertexArguments {return _vertexList?:@[];}
- (NSArray *)fragmentArguments {return _fragmentList?:@[];}
- (NSArray *)tileArguments {return @[];}
- (NSArray *)vertexBindings {return _vertexList?:@[];}
- (NSArray *)fragmentBindings {return _fragmentList?:@[];}
- (NSArray *)tileBindings {return @[];}
- (NSArray *)objectBindings {return _objectList?:@[];}
- (NSArray *)meshBindings {return _meshList?:@[];}
// Metal's private -[MTLRenderPipelineReflectionInternal usageFlags] (the `flags:` its driver gave the reflection's init; the base class
// has no such method). Apple's GL renderer sends it to every reflection it asks for: -[GLRRenderPipelineStateES
// initWithPipelineState:reflection:] (AppleMetalGLRenderer 24B156, 0x247ab47ac). Unanswered, the first scissored glClear (whose
// clearVertex/clearFragment pipeline is the first GL pipeline whose reflection the runtime answers) died in an unrecognized-selector
// NSException (GL program pipelines had come back with a nil reflection, which reads 0, so they never met it). The renderer reads
// bits 3/4 (re-dirty state, 0x247ab3ad4), 6 (telemetry) and 7. Bit 7 is "the vertex function writes a point size": every GL_POINTS
// draw path of the renderer (gldRenderVertexArray 0x247ab2e84/0x247ab2f98/0x247ab30c4, gldEndPrimitiveBuffer 0x247abd01c) skips the
// draw while ctx+0x178 (the 1<<mode mask of the draw's GL primitive mode; the triangle paths test 0x70 = 1<<4..6) has bit 0 set and
// the pipeline's usageFlags (ctx+0x8a0, setRenderPipeline 0x247ab3ac4) lacks bit 7. Answering 0 dropped every point (gles/point-*,
// glfix3). `usage` is 0x80 where the runtime's pipeline writes [[point_size]]; bits 3, 4 and 6 stay 0.
- (uint64_t)usageFlags {return _usage;}
@end
@interface NBComputePipelineReflection : MTLComputePipelineReflection
@property(nonatomic,strong) NSArray *argumentList;
@end
@implementation NBComputePipelineReflection
- (NSArray *)arguments {return _argumentList;}
- (NSArray *)bindings {return _argumentList;}
- (uint64_t)usageFlags {return 0;}   // -[MTLComputePipelineReflectionInternal usageFlags]: as the render reflection's
@end
// The runtime's JSON as objects (nil, with the reason logged, for a refusal).
static NSDictionary *reflectionJSON(NmbReflection *reflection,const char *what) {
 if(!reflection){NBLOG(@"native-metal: %s reflection refused: %@",what,lastError());return nil;}
 const char *text=nmb_reflection_json(reflection);
 NSData *data=text?[NSData dataWithBytes:text length:strlen(text)]:nil;
 NSDictionary *json=data?[NSJSONSerialization JSONObjectWithData:data options:0 error:nil]:nil;
 nmb_reflection_release(reflection);
 if(![json isKindOfClass:[NSDictionary class]]){NBLOG(@"native-metal: %s reflection is not JSON",what);return nil;}
 return json;
}
static NSArray *reflectionArguments(NSArray *bindings) {
 NSMutableArray *arguments=[NSMutableArray array];
 for(NSDictionary *b in bindings)if([b isKindOfClass:[NSDictionary class]]){NBArgument *argument=[NBArgument new];argument.json=b;[arguments addObject:argument];}
 return arguments;
}
// Metal answers a reflection where the options ask for argument or buffer type information.
static bool wantsReflection(MTLPipelineOption options) {return options&(MTLPipelineOptionArgumentInfo|MTLPipelineOptionBufferTypeInfo);}
// A GL pipeline (the descriptor's private openGLModeEnabled, which Apple's GL renderer always sets) whose reflection the runtime refuses
// still answers one, with no bindings: the renderer asks every pipeline for a reflection and reads only its usageFlags, which carry
// whether the vertex function writes a point size (without it the renderer draws no GL_POINTS). The runtime refuses the reflection of
// every GL program pipeline: the default uniform buffer argument (air.buffer at location 12) states no air.arg_type_name.
static id renderReflection(const NmbRenderPipelineDescriptor *p,const NmbRenderPipeline *pipeline) {
 const bool gl=p->private_state.present && p->private_state.open_gl_mode_enabled;
 NmbReflection *answer=nmb_render_pipeline_reflection(p);
 NSDictionary *json=nil;
 if(answer || !gl)json=reflectionJSON(answer,"render pipeline");
 else {
  static std::atomic<int> told{0};
  if(told.fetch_add(1)<4)GLOG(@"native-metal: GL pipeline reflection refused (%@): answered with no bindings",lastError());
 }
 if(!json && !gl)return nil;
 NBRenderPipelineReflection *reflection=[NBRenderPipelineReflection new];
 reflection.vertexList=json?reflectionArguments(json[@"vertex"]):@[];reflection.fragmentList=json?reflectionArguments(json[@"fragment"]):@[];
 reflection.usage=pipeline && nmb_render_pipeline_writes_point_size(pipeline)?0x80:0;
 return reflection;
}
static id computeReflection(const NmbComputePipelineDescriptor *p) {
 NSDictionary *json=reflectionJSON(nmb_compute_pipeline_reflection(p),"compute pipeline");
 if(!json)return nil;
 NBComputePipelineReflection *reflection=[NBComputePipelineReflection new];reflection.argumentList=reflectionArguments(json[@"bindings"]);
 return reflection;
}
static id meshReflection(const NmbMeshPipelineDescriptor *p) {
 NSDictionary *json=reflectionJSON(nmb_mesh_pipeline_reflection(p),"mesh pipeline");
 if(!json)return nil;
 NBRenderPipelineReflection *reflection=[NBRenderPipelineReflection new];
 reflection.objectList=reflectionArguments(json[@"object"]);
 reflection.meshList=reflectionArguments(json[@"mesh"]);
 reflection.fragmentList=reflectionArguments(json[@"fragment"]);
 return reflection;
}

// ---- heaps ----
// Metal heaps over the runtime's: an automatic heap places each resource, a placement heap takes an offset. Resources made from one keep it
// alive (their `heap`); a heap's resources share its storage mode, CPU cache mode and (here) hazard tracking mode.
// DroidVM's texture layout (newTextureLayoutWithDescriptor:isHeapOrBufferBacked:): a block-compressed format's blocks row after row,
// each level after the one before, each slice's chain of levels after the slice before. Its watermark names it, so data ImageIO laid
// out for another GPU's layout is refused rather than read as this one.
typedef struct {uint64_t words[2];} DVMLayoutWatermark;
static bool dvmBlockFormat(MTLPixelFormat format, NSUInteger &bytes, NSUInteger &width, NSUInteger &height) {
 switch(format){
#define DVM_ASTC(W,H) case MTLPixelFormatASTC_##W##x##H##_sRGB: case MTLPixelFormatASTC_##W##x##H##_LDR: case MTLPixelFormatASTC_##W##x##H##_HDR: \
  bytes=16;width=W;height=H;return true;
 DVM_ASTC(4,4) DVM_ASTC(5,4) DVM_ASTC(5,5) DVM_ASTC(6,5) DVM_ASTC(6,6) DVM_ASTC(8,5) DVM_ASTC(8,6) DVM_ASTC(8,8) DVM_ASTC(10,5) DVM_ASTC(10,6)
 DVM_ASTC(10,8) DVM_ASTC(10,10) DVM_ASTC(12,10) DVM_ASTC(12,12)
#undef DVM_ASTC
 case MTLPixelFormatETC2_RGB8: case MTLPixelFormatETC2_RGB8_sRGB: case MTLPixelFormatETC2_RGB8A1: case MTLPixelFormatETC2_RGB8A1_sRGB:
 case MTLPixelFormatEAC_R11Unorm: case MTLPixelFormatEAC_R11Snorm:
 case MTLPixelFormatBC1_RGBA: case MTLPixelFormatBC1_RGBA_sRGB: case MTLPixelFormatBC4_RUnorm: case MTLPixelFormatBC4_RSnorm:
  bytes=8;width=height=4;return true;
 case MTLPixelFormatEAC_RG11Unorm: case MTLPixelFormatEAC_RG11Snorm: case MTLPixelFormatEAC_RGBA8: case MTLPixelFormatEAC_RGBA8_sRGB:
 case MTLPixelFormatBC2_RGBA: case MTLPixelFormatBC2_RGBA_sRGB: case MTLPixelFormatBC3_RGBA: case MTLPixelFormatBC3_RGBA_sRGB:
 case MTLPixelFormatBC5_RGUnorm: case MTLPixelFormatBC5_RGSnorm: case MTLPixelFormatBC6H_RGBFloat: case MTLPixelFormatBC6H_RGBUfloat:
 case MTLPixelFormatBC7_RGBAUnorm: case MTLPixelFormatBC7_RGBAUnorm_sRGB:
  bytes=16;width=height=4;return true;
 default:return false;
 }
}
@interface DVMLinearTextureLayout : NSObject
+ (instancetype)layoutWithDescriptor:(MTLTextureDescriptor *)d;
- (NSUInteger)size;
- (void)upload:(const uint8_t *)memory into:(id<MTLTexture>)texture;
@end
@implementation DVMLinearTextureLayout {
 NSUInteger _block,_bw,_bh,_width,_height,_depth,_levels,_slices,_chain;
}
+ (instancetype)layoutWithDescriptor:(MTLTextureDescriptor *)d {
 NSUInteger bytes=0,width=0,height=0;
 if(!d||!dvmBlockFormat(d.pixelFormat,bytes,width,height))return nil;
 DVMLinearTextureLayout *layout=[self new];
 layout->_block=bytes;layout->_bw=width;layout->_bh=height;
 layout->_width=std::max<NSUInteger>(d.width,1);layout->_height=std::max<NSUInteger>(d.height,1);
 layout->_depth=d.textureType==MTLTextureType3D?std::max<NSUInteger>(d.depth,1):1;
 layout->_levels=std::max<NSUInteger>(d.mipmapLevelCount,1);
 const bool cube=d.textureType==MTLTextureTypeCube||d.textureType==MTLTextureTypeCubeArray;
 layout->_slices=std::max<NSUInteger>(d.arrayLength,1)*(cube?6:1);
 for(NSUInteger level=0;level<layout->_levels;level++)layout->_chain+=[layout imageBytes:level]*[layout levelDepth:level];
 static std::atomic<bool> told{false};
 if(!told.exchange(true))NBLOG(@"native-metal: texture layouts are DroidVM's linear ones (block-compressed formats; format %lu first)",(unsigned long)d.pixelFormat);
 return layout;
}
- (NSUInteger)levelDepth:(NSUInteger)level {return std::max<NSUInteger>(_depth>>level,1);}
- (NSUInteger)blocksAcross:(NSUInteger)level {return (std::max<NSUInteger>(_width>>level,1)+_bw-1)/_bw;}
- (NSUInteger)blocksDown:(NSUInteger)level {return (std::max<NSUInteger>(_height>>level,1)+_bh-1)/_bh;}
- (NSUInteger)rowBytes:(NSUInteger)level {return [self blocksAcross:level]*_block;}
- (NSUInteger)imageBytes:(NSUInteger)level {return [self rowBytes:level]*[self blocksDown:level];}
- (NSUInteger)offsetOfSlice:(NSUInteger)slice level:(NSUInteger)level {
 NSUInteger at=slice*_chain;
 for(NSUInteger l=0;l<level;l++)at+=[self imageBytes:l]*[self levelDepth:l];
 return at;
}
- (NSUInteger)size {return _chain*_slices;}
- (NSUInteger)alignment {return 16384;}
- (MTLSize)copyGranularity {return MTLSizeMake(_bw,_bh,1);}
- (DVMLayoutWatermark)watermark {
 static const char mark[16]={'D','r','o','i','d','V','M',' ','l','i','n','e','a','r',' ','1'};
 DVMLayoutWatermark watermark;
 memcpy(&watermark,mark,sizeof watermark);
 return watermark;
}
- (void)initializeTextureMemory:(void *)memory {(void)memory;}
- (void)finalizeTextureMemory:(void *)memory {(void)memory;}
// The region's blocks between the texture memory and linear bytes (rows of blockBytes, images of rows), clipped to the level.
- (void)move:(MTLRegion)region slice:(NSUInteger)slice level:(NSUInteger)level memory:(uint8_t *)memory linear:(uint8_t *)linear
    rowBytes:(NSUInteger)rowBytes imageBytes:(NSUInteger)imageBytes toMemory:(bool)toMemory {
 if(!memory||!linear||slice>=_slices||level>=_levels)return;
 const NSUInteger across=[self blocksAcross:level],down=[self blocksDown:level],depth=[self levelDepth:level];
 const NSUInteger bx=region.origin.x/_bw,by=region.origin.y/_bh;
 if(bx>=across||by>=down||region.origin.z>=depth)return;
 const NSUInteger bw=std::min((region.origin.x+region.size.width+_bw-1)/_bw,across)-bx;
 const NSUInteger bh=std::min((region.origin.y+region.size.height+_bh-1)/_bh,down)-by;
 const NSUInteger bd=std::min<NSUInteger>(region.origin.z+std::max<NSUInteger>(region.size.depth,1),depth)-region.origin.z;
 const NSUInteger row=[self rowBytes:level],image=[self imageBytes:level];
 uint8_t *base=memory+[self offsetOfSlice:slice level:level];
 for(NSUInteger z=0;z<bd;z++)
  for(NSUInteger y=0;y<bh;y++){
   uint8_t *texel=base+(region.origin.z+z)*image+(by+y)*row+bx*_block;
   uint8_t *line=linear+z*imageBytes+y*rowBytes;
   if(toMemory)memcpy(texel,line,bw*_block);else memcpy(line,texel,bw*_block);
  }
}
- (void)copyFromLinearBytes:(const void *)bytes linearOffset:(NSUInteger)offset linearBytesPerRow:(NSUInteger)rowBytes
       linearBytesPerImage:(NSUInteger)imageBytes toTextureMemory:(void *)memory textureSlice:(NSUInteger)slice
              textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region {
 if(!bytes)return;
 [self move:region slice:slice level:level memory:(uint8_t *)memory linear:(uint8_t *)bytes+offset rowBytes:rowBytes imageBytes:imageBytes toMemory:true];
}
- (void)copyFromTextureMemory:(const void *)memory textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region
                toLinearBytes:(void *)bytes linearOffset:(NSUInteger)offset linearBytesPerRow:(NSUInteger)rowBytes
          linearBytesPerImage:(NSUInteger)imageBytes {
 if(!bytes)return;
 [self move:region slice:slice level:level memory:(uint8_t *)memory linear:(uint8_t *)bytes+offset rowBytes:rowBytes imageBytes:imageBytes toMemory:false];
}
// Texture memory in this layout copied into a texture, every slice's every level.
- (void)upload:(const uint8_t *)memory into:(id<MTLTexture>)texture {
 for(NSUInteger slice=0;slice<_slices;slice++)
  for(NSUInteger level=0;level<_levels;level++){
   const MTLRegion region=MTLRegionMake3D(0,0,0,std::max<NSUInteger>(_width>>level,1),std::max<NSUInteger>(_height>>level,1),[self levelDepth:level]);
   [texture replaceRegion:region mipmapLevel:level slice:slice withBytes:memory+[self offsetOfSlice:slice level:level]
              bytesPerRow:[self rowBytes:level] bytesPerImage:[self imageBytes:level]];
  }
}
@end
// The deallocator of the memory a texture was made over, run when the texture goes.
@interface DVMMemoryRelease : NSObject
- (instancetype)initWithBytes:(void *)bytes length:(NSUInteger)length deallocator:(void (^)(void *,NSUInteger))deallocator;
@end
@implementation DVMMemoryRelease {
 void *_bytes;NSUInteger _length;void (^_deallocator)(void *,NSUInteger);
}
- (instancetype)initWithBytes:(void *)bytes length:(NSUInteger)length deallocator:(void (^)(void *,NSUInteger))deallocator {
 if((self=[super init])){_bytes=bytes;_length=length;_deallocator=[deallocator copy];}
 return self;
}
- (void)dealloc {DetailSpan timing(21,(uintptr_t)_bytes,blockInvoke(_deallocator),true);if(_deallocator)_deallocator(_bytes,_length);}
@end
static char dvmMemoryReleaseKey;

@interface NBHeap : NBObject
@property(nonatomic) NmbHeap *handle;
@property(nonatomic) MTLResourceOptions options;
@property(nonatomic) MTLHeapType heapType;
@end
@implementation NBHeap {
 uint8_t _purgeCounted;   // as NBBuffer's
 std::mutex _resourcesLock;
 NSHashTable *_resources;   // weak refs to live resources placed in this heap (or over its buffers) for useHeap:
}
- (instancetype)init {
 if((self=[super init]))_resources=[NSHashTable weakObjectsHashTable];
 return self;
}
- (void)trackResource:(id<MTLResource>)resource {
 if(!resource)return;
 std::lock_guard<std::mutex> lock(_resourcesLock);
 [_resources addObject:resource];
}
- (NSArray<id<MTLResource>> *)liveResources {
 std::lock_guard<std::mutex> lock(_resourcesLock);
 return _resources.allObjects;
}
- (void)dealloc {DetailSpan timing(19,(uintptr_t)_handle);if(_purgeCounted)countPurgeable(_purgeCounted,0,nmb_heap_size(_handle));nmb_heap_release(_handle);}
- (NSUInteger)size {return nmb_heap_size(_handle);}
- (NSUInteger)usedSize {
 const NSUInteger runtimeUsed=nmb_heap_used_size(_handle);
 if(runtimeUsed || _heapType!=MTLHeapTypePlacement)return runtimeUsed;
 std::vector<std::pair<uint64_t,uint64_t>> spans;
 {
  std::lock_guard<std::mutex> lock(_resourcesLock);
  for(id obj in _resources) {
   if(!obj)continue;
   uint64_t off=0,len=0;
   if([obj isKindOfClass:[NBBuffer class]]) {
    NBBuffer *buf=(NBBuffer *)obj;
    off=(uint64_t)buf.heapOffset;
    len=(uint64_t)[buf allocatedSize];
   } else if([obj isKindOfClass:[NBTexture class]]) {
    NBTexture *tex=(NBTexture *)obj;
    off=(uint64_t)tex.heapOffset;
    len=(uint64_t)[tex allocatedSize];
   }
   if(len)spans.emplace_back(off,off+len);
  }
 }
 if(spans.empty())return 0;
 std::sort(spans.begin(),spans.end());
 uint64_t total=0,curStart=spans[0].first,curEnd=spans[0].second;
 for(size_t i=1;i<spans.size();++i) {
  if(spans[i].first<=curEnd) {
   if(spans[i].second>curEnd)curEnd=spans[i].second;
  } else {
   total+=curEnd-curStart;
   curStart=spans[i].first;
   curEnd=spans[i].second;
  }
 }
 total+=curEnd-curStart;
 const uint64_t cap=nmb_heap_size(_handle);
 return (NSUInteger)std::min<uint64_t>(total,cap);
}
- (NSUInteger)currentAllocatedSize {return nmb_heap_allocated_size(_handle);}
- (NSUInteger)allocatedSize {return nmb_heap_allocated_size(_handle);}
- (BOOL)purgeHold:(BOOL)hold {if(hold)return nmb_heap_hold(_handle);nmb_heap_unhold(_handle);return NO;}
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {return nmb_heap_max_available_size(_handle,alignment);}
- (MTLResourceOptions)resourceOptions {return _options;}
- (MTLStorageMode)storageMode {return (MTLStorageMode)((_options&MTLResourceStorageModeMask)>>MTLResourceStorageModeShift);}
- (MTLCPUCacheMode)cpuCacheMode {return (MTLCPUCacheMode)((_options&MTLResourceCPUCacheModeMask)>>MTLResourceCPUCacheModeShift);}
- (MTLHazardTrackingMode)hazardTrackingMode {return (MTLHazardTrackingMode)((_options&MTLResourceHazardTrackingModeMask)>>MTLResourceHazardTrackingModeShift);}
- (MTLHeapType)type {return _heapType;}
- (uint64_t)protectionOptions {return 0;}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
 return notePurgeable(2,nmb_heap_set_purgeable_state(_handle,state),state,[self size],_purgeCounted,"heap");
}
- (id<MTLBuffer>)bufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(uint64_t)offset {
 const uint64_t cleanOptions=sanitizeBufferOptions(options,true);
 NmbBuffer *handle=nmb_heap_new_buffer(_handle,length,cleanOptions,offset);
 if(!handle){NBLOG(@"native-metal: heap buffer refused: %@",lastError());return nil;}
 NBBuffer *buffer=[NBBuffer new];buffer.handle=handle;buffer.options=(MTLResourceOptions)cleanOptions;buffer.parentHeap=(id<MTLHeap>)self;
 buffer.heapOffset=offset==UINT64_MAX?0:offset;[self trackResource:(id<MTLResource>)buffer];return (id<MTLBuffer>)buffer;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {return [self bufferWithLength:length options:options offset:UINT64_MAX];}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
 return [self bufferWithLength:length options:options offset:offset];
}
- (id<MTLTexture>)textureWithDescriptor:(MTLTextureDescriptor *)d offset:(uint64_t)offset {
 NmbTextureDescriptor descriptor;uint32_t reqSwizzleKey=0;if(!textureDescriptor(d,&descriptor,&reqSwizzleKey))return nil;
 NmbTexture *handle=nmb_heap_new_texture(_handle,&descriptor,offset);
 // An automatic heap promises its textures no shared memory, only a place: one the heap cannot take is made on its own, so the caller
 // (Core Image's intermediate images, iconservicesagent, i-33765e1ad) gets a texture instead of nil, which it dereferenced. A placement
 // heap's texture aliases the memory at its offset; that one stays refused.
 if(!handle) {
  // The tail (what a client's problem row keeps) is the arithmetic: the texture's answered size and alignment against the heap's size,
  // used size and room at that alignment.
  NSString *why=lastError();
  uint64_t answer[2]={0,0};
  (void)nmb_device_heap_texture_size_and_align(gDevice,&descriptor,answer);
  GLOG(@"native-metal: heap texture refused: %@ | fmt %lu %lux%lu L%lu type %lu needs %#llx@%#llx heap %#lx used %#lx room %#lx usage %#lx options %#lx optimized %d descriptor %p",why,
        (unsigned long)d.pixelFormat,(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.mipmapLevelCount,
        (unsigned long)_heapType,(unsigned long long)answer[0],(unsigned long long)answer[1],(unsigned long)nmb_heap_size(_handle),
        (unsigned long)nmb_heap_used_size(_handle),(unsigned long)nmb_heap_max_available_size(_handle,answer[1]?answer[1]:1),
        (unsigned long)d.usage,(unsigned long)d.resourceOptions,(int)d.allowGPUOptimizedContents,d);
  if(offset!=UINT64_MAX)return nil;
  handle=nmb_texture_new(gDevice,&descriptor);
  if(!handle){NBLOG(@"native-metal: texture (fmt %lu %lux%lu, %lu levels) refused: %@",(unsigned long)d.pixelFormat,(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.mipmapLevelCount,lastError());return nil;}
 }
 NBTexture *texture=[NBTexture new];texture.handle=handle;nmb_texture_describe(handle,&descriptor);texture.descriptor=descriptor;
 texture->_requestedSwizzleKey=reqSwizzleKey;
 if(isPvrtc(d.pixelFormat))texture.pvrtc=(uint32_t)d.pixelFormat;
 texture.parentHeap=(id<MTLHeap>)self;texture.heapOffset=offset==UINT64_MAX?0:offset;[self trackResource:(id<MTLResource>)texture];return (id<MTLTexture>)texture;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d {return [self textureWithDescriptor:d offset:UINT64_MAX];}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset {return [self textureWithDescriptor:d offset:offset];}
@end
static void nbHeapTrack(id heap,id resource) {
 if([heap isKindOfClass:[NBHeap class]] && resource)[(NBHeap *)heap trackResource:(id<MTLResource>)resource];
}
static bool nbUseHeap(NBEncoder *encoder,id<MTLHeap> heap,uint64_t stages) {
 if(!heap)return true;
 if(![(id)heap isKindOfClass:[NBHeap class]]){[encoder.commandBuffer refuse:@"foreign heap"];return false;}
 return nmb_encoder_use_heap(encoder.handle,((NBHeap *)heap).handle,stages);
}
// Apple's SPI resource groups name resources for cache hints (encodeCacheHintTag:/Finalize:); a group only keeps its resources alive.
@interface NBResourceGroup : NBObject
@property(nonatomic,strong) NSArray *resources;
@end
@implementation NBResourceGroup
@end

// Creation and archive population must use the same complete supported descriptor.
// The handles of a linked-function list, false for one the frontend did not make.
static bool linkedHandles(NSArray<id<MTLFunction>> *functions,std::vector<NmbFunction *> &out) {
 for(id<MTLFunction> f in functions){if(![(id)f isKindOfClass:[NBFunction class]] || ![(NBFunction *)f handle])return false;out.push_back([(NBFunction *)f handle]);}
 return true;
}

// A refused pipeline's function again with every constant it declares and was not given set to zero (nil: not the reason, or no
// library). Counted in gZeroRest.
static std::atomic<unsigned> gZeroRest{0};
static NBFunction *zeroRestFunction(NBFunction *f) {
 NSString *why=lastError();
 if(!f.library || ![why containsString:@"FunctionConstant"])return nil;
 NBFunction *rebuilt=(NBFunction *)[f.library nb_newFunctionWithName:f.sourceName?:f.name constantValues:f.constantValues zeroRest:YES error:nil];
 if(rebuilt) {
  if(![f.name isEqualToString:rebuilt.name]) {
   if(rebuilt.handle && !nmb_function_set_specialized_name(rebuilt.handle,f.name.UTF8String))return nil;
   rebuilt.name=f.name;
  }
  gZeroRest++;
 }
 return rebuilt;
}
// A compute descriptor with the storage its linked-function and preloaded-library arrays point into.
struct NBComputeDescriptor : NmbComputePipelineDescriptor {
 std::vector<NmbFunction *> linkedStore,privateStore,binaryStore;
 std::vector<NmbDynamicLibrary *> preloadedStore;
};
static bool computeDescriptor(MTLComputePipelineDescriptor *d,NBComputeDescriptor *p,NSError **error) {
 if(!d || ![(id)d.computeFunction isKindOfClass:[NBFunction class]] || ![(NBFunction *)d.computeFunction handle]){if(error)*error=nbError(@"foreign compute function");return false;}
 // Metal may materialize empty stage/linked descriptors on access. Preserve the
 // default meaning while refusing state this frontend cannot yet represent.
 MTLStageInputOutputDescriptor *stage=d.stageInputDescriptor;
 bool empty=!stage || (stage.indexType==MTLIndexTypeUInt16 && stage.indexBufferIndex==0);
 for(NSUInteger index=0;stage && index<31;++index) {
  MTLAttributeDescriptor *a=stage.attributes[index];MTLBufferLayoutDescriptor *b=stage.layouts[index];
  empty=empty && a.format==MTLAttributeFormatInvalid && !a.offset && !a.bufferIndex && !b.stride &&
        b.stepFunction==MTLStepFunctionPerVertex && b.stepRate==1;
 }
 if(!empty){if(error)*error=nbError(@"compute stage inputs are not implemented");return false;}
 MTLLinkedFunctions *linked=d.linkedFunctions;
 if(!linkedHandles(linked.functions,p->linkedStore) || !linkedHandles(linked.privateFunctions,p->privateStore) ||
    !linkedHandles(linked.binaryFunctions,p->binaryStore)) {
  if(error)*error=nbError(@"foreign linked function");return false;
 }
 NSArray<id<MTLDynamicLibrary>> *preloaded=d.preloadedLibraries.count?d.preloadedLibraries:d.insertLibraries;
 if(!dynamicLibraryHandles(preloaded,p->preloadedStore)) {
  if(error)*error=nbError(@"foreign dynamic library");return false;
 }
 p->linked=p->linkedStore.data();p->linked_count=p->linkedStore.size();
 p->private_linked=p->privateStore.data();p->private_linked_count=p->privateStore.size();
 p->binary_linked=p->binaryStore.data();p->binary_linked_count=p->binaryStore.size();
 p->preloaded=p->preloadedStore.data();p->preloaded_count=p->preloadedStore.size();
 p->function=[(NBFunction *)d.computeFunction handle];p->max_threads=d.maxTotalThreadsPerThreadgroup;
 p->multiple_of_execution_width=d.threadGroupSizeIsMultipleOfThreadExecutionWidth;p->indirect=d.supportIndirectCommandBuffers;
 p->max_call_stack_depth=d.maxCallStackDepth;p->adding_binary_functions=d.supportAddingBinaryFunctions;
 for(NSUInteger index=0;index<31;++index)p->mutability[index]=d.buffers[index].mutability;
 return true;
}

struct NBMeshDescriptor : NmbMeshPipelineDescriptor {
 std::vector<NmbFunction *> linked[9];
};
static bool meshDescriptor(MTLMeshRenderPipelineDescriptor *d,NBMeshDescriptor *p,NSError **error) {
 if(!d){if(error)*error=nbError(@"nil mesh render pipeline descriptor");return false;}
 if(![(id)d.meshFunction isKindOfClass:[NBFunction class]] || ![(NBFunction *)d.meshFunction handle]) {
  if(error)*error=nbError(@"mesh pipeline: foreign or missing mesh function");return false;
 }
 if(d.objectFunction && (![(id)d.objectFunction isKindOfClass:[NBFunction class]] || ![(NBFunction *)d.objectFunction handle])) {
  if(error)*error=nbError(@"mesh pipeline: foreign object function");return false;
 }
 if(d.fragmentFunction && (![(id)d.fragmentFunction isKindOfClass:[NBFunction class]] || ![(NBFunction *)d.fragmentFunction handle])) {
  if(error)*error=nbError(@"mesh pipeline: foreign fragment function");return false;
 }
 p->object=d.objectFunction?[(NBFunction *)d.objectFunction handle]:nullptr;
 p->mesh=[(NBFunction *)d.meshFunction handle];
 p->fragment=d.fragmentFunction?[(NBFunction *)d.fragmentFunction handle]:nullptr;
 MTLLinkedFunctions *stages[3]={d.objectLinkedFunctions,d.meshLinkedFunctions,d.fragmentLinkedFunctions};
 for(unsigned stage=0;stage<3;++stage) {
  MTLLinkedFunctions *linked=stages[stage];
  if(!linkedHandles(linked.functions,p->linked[stage*3]) || !linkedHandles(linked.privateFunctions,p->linked[stage*3+1]) ||
     !linkedHandles(linked.binaryFunctions,p->linked[stage*3+2])) {
   if(error)*error=nbError(@"mesh pipeline: foreign linked function");return false;
  }
 }
 p->object_linked=p->linked[0].data();p->object_linked_count=p->linked[0].size();
 p->object_private_linked=p->linked[1].data();p->object_private_linked_count=p->linked[1].size();
 p->object_binary_linked=p->linked[2].data();p->object_binary_linked_count=p->linked[2].size();
 p->mesh_linked=p->linked[3].data();p->mesh_linked_count=p->linked[3].size();
 p->mesh_private_linked=p->linked[4].data();p->mesh_private_linked_count=p->linked[4].size();
 p->mesh_binary_linked=p->linked[5].data();p->mesh_binary_linked_count=p->linked[5].size();
 p->fragment_linked=p->linked[6].data();p->fragment_linked_count=p->linked[6].size();
 p->fragment_private_linked=p->linked[7].data();p->fragment_private_linked_count=p->linked[7].size();
 p->fragment_binary_linked=p->linked[8].data();p->fragment_binary_linked_count=p->linked[8].size();
 for(unsigned i=0;i<8;i++) {
  MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[i];
  p->colors[i]={(uint64_t)a.pixelFormat,(uint64_t)a.writeMask,(uint64_t)a.blendingEnabled,(uint64_t)a.sourceRGBBlendFactor,(uint64_t)a.destinationRGBBlendFactor,
      (uint64_t)a.rgbBlendOperation,(uint64_t)a.sourceAlphaBlendFactor,(uint64_t)a.destinationAlphaBlendFactor,(uint64_t)a.alphaBlendOperation};
 }
 p->depth_format=d.depthAttachmentPixelFormat;
 p->stencil_format=d.stencilAttachmentPixelFormat;
 p->samples=singleSample()?1:d.rasterSampleCount;
 p->rasterization=d.rasterizationEnabled;
 p->alpha_to_coverage=d.alphaToCoverageEnabled;
 p->alpha_to_one=d.alphaToOneEnabled;
 p->indirect=d.supportIndirectCommandBuffers;
 p->max_threads_object=d.maxTotalThreadsPerObjectThreadgroup;
 p->max_threads_mesh=d.maxTotalThreadsPerMeshThreadgroup;
 p->max_groups_mesh_grid=d.maxTotalThreadgroupsPerMeshGrid;
 p->object_multiple_of_width=d.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth;
 p->mesh_multiple_of_width=d.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth;
 p->payload_memory_length=d.payloadMemoryLength;
 p->max_vertex_amplification_count=d.maxVertexAmplificationCount;
 if(@available(iOS 26.0,macOS 26.0,*)) {
  if([d respondsToSelector:@selector(requiredThreadsPerObjectThreadgroup)]) {
   const MTLSize o=d.requiredThreadsPerObjectThreadgroup;
   p->required_object_tg[0]=o.width;p->required_object_tg[1]=o.height;p->required_object_tg[2]=o.depth;
  }
  if([d respondsToSelector:@selector(requiredThreadsPerMeshThreadgroup)]) {
   const MTLSize m=d.requiredThreadsPerMeshThreadgroup;
   p->required_mesh_tg[0]=m.width;p->required_mesh_tg[1]=m.height;p->required_mesh_tg[2]=m.depth;
  }
 }
 return true;
}

// ---- binary archives ----
@interface NBBinaryArchive : NBObject
@property(nonatomic) NmbBinaryArchive *handle;
@end
@implementation NBBinaryArchive
- (void)dealloc {DetailSpan timing(20,(uintptr_t)_handle);nmb_binary_archive_release(_handle);}
- (NSUInteger)options {return 0;}
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
 auto *p=new NBRenderDescriptor();
 const bool ok=renderDescriptor(d,p,error) && nmb_binary_archive_add_render(_handle,p);delete p;
 if(!ok)return failWith<BOOL>(error,@"archive render pipeline",NO);
 if(error)*error=nil;return YES;
}
- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)d error:(NSError **)error {
 auto *p=new NBMeshDescriptor();
 const bool ok=meshDescriptor(d,p,error) && nmb_binary_archive_add_mesh(_handle,p);delete p;
 if(!ok)return failWith<BOOL>(error,@"archive mesh pipeline",NO);
 if(error)*error=nil;return YES;
}
- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)error {
 NBComputeDescriptor p{};
 if(!computeDescriptor(d,&p,error))return NO;
 if(!nmb_binary_archive_add_compute_descriptor(_handle,&p))return failWith<BOOL>(error,@"archive compute pipeline",NO);
 if(error)*error=nil;return YES;
}
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
 if(!url.isFileURL){if(error)*error=nbError(@"a file URL is required");return NO;}
 if(!nmb_binary_archive_serialize(_handle,url.fileSystemRepresentation))return failWith<BOOL>(error,@"archive serialize",NO);
 if(error)*error=nil;return YES;
}
@end

static bool pipelineArchives(NSArray *list,std::vector<NmbBinaryArchive *> &archives,NSError **error) {
 for(id archive in list) {
  if(![archive isKindOfClass:[NBBinaryArchive class]]){if(error)*error=nbError(@"foreign binary archive");return false;}
  archives.push_back([(NBBinaryArchive *)archive handle]);
 }
 return true;
}

static NmbRenderPipeline *buildCappedRenderPipeline(id descriptor,MTLPipelineOption options,uint32_t samples) {
 if(!descriptor || !samples)return nullptr;
 NSError *err=nil;
 if([descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]]) {
  MTLRenderPipelineDescriptor *d=(MTLRenderPipelineDescriptor *)descriptor;
  auto *p=new NBRenderDescriptor();
  if(!renderDescriptor(d,p,&err)){delete p;return nullptr;}
  p->samples=samples;
  std::vector<NmbBinaryArchive *> archives;
  if(!pipelineArchives(d.binaryArchives,archives,&err)){delete p;return nullptr;}
  const NmbPipelineOptions creation={(uint64_t)options,archives.data(),archives.size()};
  const uint64_t began=nowUs();
  NmbRenderPipeline *handle=nmb_render_pipeline_new_with_options(gDevice,p,&creation);
  gTimePipeline.add(began);
  delete p;
  if(!handle) {
   static std::atomic<int> told{0};
   if(told.fetch_add(1)<16)NBLOG(@"native-metal: %ux MSAA render pipeline variant refused (frag %@): %@",samples,d.fragmentFunction.name,lastError());
  }
  return handle;
 }
 if([descriptor isKindOfClass:[MTLMeshRenderPipelineDescriptor class]]) {
  MTLMeshRenderPipelineDescriptor *d=(MTLMeshRenderPipelineDescriptor *)descriptor;
  auto *p=new NBMeshDescriptor();
  if(!meshDescriptor(d,p,&err)){delete p;return nullptr;}
  p->samples=samples;
  std::vector<NmbBinaryArchive *> archives;
  if(!pipelineArchives(d.binaryArchives,archives,&err)){delete p;return nullptr;}
  const NmbPipelineOptions creation={(uint64_t)options,archives.data(),archives.size()};
  const uint64_t began=nowUs();
  NmbRenderPipeline *handle=nmb_mesh_pipeline_new(gDevice,p,&creation);
  gTimePipeline.add(began);
  delete p;
  if(!handle) {
   static std::atomic<int> told{0};
   if(told.fetch_add(1)<16)NBLOG(@"native-metal: %ux MSAA mesh pipeline variant refused: %@",samples,lastError());
  }
  return handle;
 }
 if([descriptor isKindOfClass:[MTLTileRenderPipelineDescriptor class]]) {
  MTLTileRenderPipelineDescriptor *d=(MTLTileRenderPipelineDescriptor *)descriptor;
  NBFunction *tile=[(id)d.tileFunction isKindOfClass:[NBFunction class]]?(NBFunction *)d.tileFunction:nil;
  if(!tile)return nullptr;
  NmbTilePipelineDescriptor p={};
  p.tile=tile.handle;
  for(unsigned i=0;i<8;i++)p.formats[i]=d.colorAttachments[i].pixelFormat;
  p.samples=samples;
  p.threadgroup_matches_tile=d.threadgroupSizeMatchesTileSize;
  p.max_threads=d.maxTotalThreadsPerThreadgroup;
  p.max_call_stack_depth=d.maxCallStackDepth;
  p.adding_binary_functions=d.supportAddingBinaryFunctions;
  for(unsigned i=0;i<31;i++)p.mutability[i]=d.tileBuffers[i].mutability;
  std::vector<NmbFunction *> linkedStore,privateStore,binaryStore;
  std::vector<NmbDynamicLibrary *> preloadedStore;
  MTLLinkedFunctions *linked=d.linkedFunctions;
  if(!linkedHandles(linked.functions,linkedStore) || !linkedHandles(linked.privateFunctions,privateStore) ||
     !linkedHandles(linked.binaryFunctions,binaryStore))return nullptr;
  if(!dynamicLibraryHandles(d.preloadedLibraries,preloadedStore))return nullptr;
  p.linked=linkedStore.data();p.linked_count=linkedStore.size();
  p.private_linked=privateStore.data();p.private_linked_count=privateStore.size();
  p.binary_linked=binaryStore.data();p.binary_linked_count=binaryStore.size();
  p.preloaded=preloadedStore.data();p.preloaded_count=preloadedStore.size();
  std::vector<NmbBinaryArchive *> archives;
  if(!pipelineArchives(d.binaryArchives,archives,&err))return nullptr;
  const NmbPipelineOptions creation={(uint64_t)options,archives.data(),archives.size()};
  const uint64_t began=nowUs();
  NmbRenderPipeline *handle=nmb_tile_pipeline_new(gDevice,&p,&creation);
  gTimePipeline.add(began);
  if(!handle) {
   static std::atomic<int> told{0};
   if(told.fetch_add(1)<16)NBLOG(@"native-metal: %ux MSAA tile pipeline variant refused: %@",samples,lastError());
  }
  return handle;
 }
 return nullptr;
}

// The target's own _MTLDevice method that writes stitching graphs as the DAG text Metal's compiler reads (the base class of the device).
@protocol NBOriginalStitching
- (NSString *)newDagStringWithGraphs:(NSArray<MTLFunctionStitchingGraph *> *)graphs;
@end
@interface NBDeviceMethods : NSObject
@end
static void fillBaseLimits(id device);
@implementation NBDeviceMethods
- (NSString *)name {return gName;}
// MPSCore reads the GPU core count of every Apple GPU family (no count: no MPS device, and its image cache is nil); the Adreno's
// shader processors count as eight cores, which only sizes MPS's kernel choices.
- (NSUInteger)gpuCoreCount {return 8;}
// A texture over a buffer starts where a linear texture may: the texel-buffer alignment the runtime answers for the linear one.
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format {
 return ((NSUInteger (*)(id,SEL,NSUInteger))objc_msgSend)(self,sel_registerName("minimumLinearTextureAlignmentForPixelFormat:"),format);
}
// SPI: the row alignment a read-only or writable texture over an IOSurface needs. Real Apple Silicon GPUs return 16, matching
// CoreImage's CreateSurface(alignment=16) for 2x-supersampled @2x SF Symbols (bytesPerRow 96/112/144/160/176); returning 64/128
// caused _CIMetalTextureCreateFromPaddedIOSurface to reject those IOSurfaces before calling Metal. metal2vulkan-runtime routes
// non-64B-aligned pitches through Route::Shadowed while keeping 64B-aligned window-server surfaces zero-copy in-place.
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes {return 16;}
- (NSUInteger)iosurfaceTextureAlignmentBytes {return 16;}
- (NSUInteger)linearTextureAlignmentBytes {
 return ((NSUInteger (*)(id,SEL,NSUInteger))objc_msgSend)(self,sel_registerName("minimumLinearTextureAlignmentForPixelFormat:"),MTLPixelFormatRGBA16Float);
}
- (NSUInteger)deviceLinearTextureAlignmentBytes {
 return ((NSUInteger (*)(id,SEL,NSUInteger))objc_msgSend)(self,sel_registerName("minimumLinearTextureAlignmentForPixelFormat:"),MTLPixelFormatRGBA16Float);
}
- (uint64_t)registryID {return gRegistryID;}
- (NSUInteger)maxBufferLength {return nmb_device_max_buffer_length(gDevice);}
- (BOOL)hasUnifiedMemory {return YES;}
- (BOOL)respondsToSelector:(SEL)selector {
 if(selector==sel_registerName("targetDeviceInfo"))return NO;   // the inherited _MTLDevice one, NULL without IOGPU
 return [super respondsToSelector:selector];
}
static uint64_t sandboxSafePhysicalMemory() {
 uint64_t bytes=0;size_t size=sizeof bytes;
 if(!sysctlbyname("hw.memsize",&bytes,&size,nullptr,0)&&bytes>0)return bytes;
 size=sizeof bytes;
 if(!sysctlbyname("hw.memsize_physical",&bytes,&size,nullptr,0)&&bytes>0)return bytes;
 mach_msg_type_number_t count=HOST_BASIC_INFO_COUNT;
 host_basic_info_data_t info{};
 if(host_info(mach_host_self(),HOST_BASIC_INFO,(host_info_t)&info,&count)==KERN_SUCCESS&&info.max_mem>0)
  return (uint64_t)info.max_mem;
 return std::max<uint64_t>(gDevice?nmb_device_max_buffer_length(gDevice):0,1ull<<30);
}
// Core Image's CIMetalDeviceGetLimits reads both (Apple's GPU devices answer them; _MTLDevice does not): without them every CIContext
// creation threw and iconservicesagent aborted while rasterizing symbol glyphs. The GPU has no memory of its own; it shares the system's.
- (uint64_t)dedicatedMemorySize {return 0;}
- (uint64_t)sharedMemorySize {return sandboxSafePhysicalMemory();}
- (BOOL)isLowPower {return NO;}
- (BOOL)isRemovable {return NO;}
- (BOOL)isHeadless {return NO;}
- (BOOL)supportsRaytracing {return NO;}
- (BOOL)supportsRaytracingFromRender {return NO;}
- (BOOL)supportsPrimitiveMotionBlur {return NO;}
// supportsFamily: and the other queries the runtime answers are installed from it (installAnswers); supportsFamily: also answers the target
// hardware's families (the bridge's TARGET_FAMILIES, journaled with their waived rows as F lines). A legacy feature set is a family at an OS
// release: iOS_GPUFamilyN_vM is MTLGPUFamilyAppleN on an iOS that has vM (this one has them all), so it is answered as supportsFamily:
// answers that family. The base implementation would read Apple tables this device does not have; answering NO had GFXBench refuse
// Car Chase (UNSUPPORTED_TC_TYPE: ASTC is iOS_GPUFamily2_v1) and turn off tessellation. macOS and tvOS sets are not this platform.
- (BOOL)supportsFeatureSet:(MTLFeatureSet)set {
 static const uint8_t families[]={1,2,1,2,3,1,2,3,1,2,3,4,1,2,3,4,5};   // MTLFeatureSet_iOS_GPUFamily1_v1 (0) to iOS_GPUFamily5_v1 (16)
 if((NSUInteger)set>=sizeof families)return NO;
 return [(id<MTLDevice>)self supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1+families[set]-1)];
}
// The original discovery (_MTLAddDevice) runs these four on every device it registers. The target's own versions fill the base class's limits
// and feature tables from a hardware profile (`featureProfile`, `indirectArgumentBufferCapabilities`, a table of Apple GPUs) that this device
// has not got: running them would claim an Apple GPU's capabilities. They are empty here, so a limit or feature the runtime measured is answered
// by this file's own answers (installAnswers) and any other stays the base class's neutral 0/NO. Nothing is claimed that nothing measured.
// The limits are the exception to "empty": some system code reads the base class's limits structure itself instead of asking the getters
// (fillBaseLimits below), so the measured answers are written into it.
- (void)initLimits {fillBaseLimits(self);}
- (void)initFeatureQueries {}
- (void)initGPUFamilySupport {}
- (void)initWorkarounds {}
- (NSString *)productName {return gName;}
- (NSString *)vendorName {char name[64]={};nmb_device_vendor_name(gDevice,name,sizeof name);return [NSString stringWithUTF8String:name];}
- (MTLSize)maxThreadsPerThreadgroup {
 uint64_t s[3]={};if(!nmb_device_max_threads_per_threadgroup(gDevice,s))NBLOG(@"native-metal: maxThreadsPerThreadgroup: %@",lastError());
 return MTLSizeMake(s[0],s[1],s[2]);
}
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector {
 NSMethodSignature *signature=[super methodSignatureForSelector:selector];
 return signature?signature:missingSignature(self,selector);
}
- (void)forwardInvocation:(NSInvocation *)invocation {answerMissing(invocation);}
- (id<MTLEvent>)newEvent {
 NmbEvent *handle=nmb_event_new(gDevice,false);if(!handle)return nil;
 NBEvent *event=[NBEvent new];event.handle=handle;return (id<MTLEvent>)event;
}
- (id<MTLSharedEvent>)newSharedEvent {
 NmbEvent *handle=nmb_shared_event_new_direct(gDevice);
 if(!handle)handle=nmb_event_new(gDevice,true);
 if(!handle)return nil;
 NBSharedEvent *event=[NBSharedEvent new];event.handle=handle;return (id<MTLSharedEvent>)event;
}
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle {
 if(!handle || ![handle respondsToSelector:@selector(eventPort)])return nil;
 mach_port_t port=[handle eventPort];
 if(!MACH_PORT_VALID(port))return nil;
 NBSyncImportPortFn imp=nbTurnipSyncImportPort();
 if(!imp)return nil;
 NmbEvent *h=nmb_shared_event_new_direct(gDevice);
 if(!h)return nil;
 uint64_t vkDev=0,vkSem=0;
 if(!nmb_shared_event_raw_vk(h,&vkDev,&vkSem) || !imp(vkDev,vkSem,(uint32_t)port)) {
  nmb_event_release(h);
  return nil;
 }
 NBSharedEvent *event=[NBSharedEvent new];event.handle=h;
 if(handle.label)event.label=handle.label;
 return (id<MTLSharedEvent>)event;
}
// The options only choose Apple's event storage; the event is the same.
- (id<MTLSharedEvent>)newSharedEventWithOptions:(NSUInteger)options {(void)options;return [(id<MTLDevice>)self newSharedEvent];}
- (id<MTLFence>)newFence {
 NmbFence *handle=nmb_fence_new(gDevice);if(!handle)return nil;
 NBFence *fence=[NBFence new];fence.handle=handle;return (id<MTLFence>)fence;
}
- (NSUInteger)currentAllocatedSize {return nmb_device_current_allocated_size(gDevice);}
- (NSUInteger)recommendedMaxWorkingSetSize {
 // A process's cache budget is a quarter of the RAM exposed by the selected board (sandbox-safe).
 uint64_t bytes=sandboxSafePhysicalMemory();
 return (NSUInteger)std::min<uint64_t>(std::max<uint64_t>(bytes/4,256ull<<20),2ull<<30);
}
- (id<MTLCommandQueue>)newCommandQueue {
 NmbQueue *handle=nmb_queue_new(gDevice);if(!handle)return nil;
 if(iconMetalTrace()) {static std::atomic<bool> seen{false};if(!seen.exchange(true))iconMetalText("metal-queue allocated from client MTLDevice");}
 NBQueue *queue=[NBQueue new];queue.handle=handle;return (id<MTLCommandQueue>)queue;
}
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)d {
 TimedScope timing{gTimeAlloc,"newHeap",d?d.size:0};   // the FG rows
 if(!d)return nil;
 const uint64_t cleanOptions=sanitizeBufferOptions(d.resourceOptions,true);
 NmbHeap *handle=nmb_heap_new(gDevice,d.type,d.size,cleanOptions);
 if(!handle){NBLOG(@"native-metal: heap refused: %@",lastError());return nil;}
 NBHeap *heap=[NBHeap new];heap.handle=handle;heap.options=(MTLResourceOptions)cleanOptions;heap.heapType=d.type;return (id<MTLHeap>)heap;
}
// A descriptor the runtime refuses answers {0, 0}, as Metal answers one it makes no texture of.
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d {
 NmbTextureDescriptor descriptor;uint64_t answer[2]={0,0};
 if(textureDescriptor(d,&descriptor)&&!nmb_device_heap_texture_size_and_align(gDevice,&descriptor,answer))
  NBLOG(@"native-metal: heap texture size (fmt %lu %lux%lu, %lu levels) refused: %@",(unsigned long)d.pixelFormat,(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.mipmapLevelCount,lastError());
 if(iconMetalTrace()) {
  static std::atomic<unsigned> queries{0};
  if(queries.fetch_add(1)<64)GLOG(@"native-metal: heap query fmt %lu %lux%lu L%lu usage %#lx options %#lx optimized %d -> %#llx@%#llx descriptor %p",
      (unsigned long)d.pixelFormat,(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.mipmapLevelCount,
      (unsigned long)d.usage,(unsigned long)d.resourceOptions,(int)d.allowGPUOptimizedContents,
      (unsigned long long)answer[0],(unsigned long long)answer[1],d);
 }
 return (MTLSizeAndAlign){answer[0],answer[1]};
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
 uint64_t answer[2]={0,0};
 if(!nmb_device_heap_buffer_size_and_align(gDevice,length,(uint64_t)options,answer))NBLOG(@"native-metal: heap buffer size refused: %@",lastError());
 return (MTLSizeAndAlign){answer[0],answer[1]};
}
- (id)newResourceGroupFromResources:(const id __unsafe_unretained [])resources count:(NSUInteger)count {
 NBResourceGroup *group=[NBResourceGroup new];
 NSMutableArray *held=[NSMutableArray arrayWithCapacity:count];
 for(NSUInteger i=0;i<count;i++)if(resources[i])[held addObject:resources[i]];
 group.resources=held;return group;
}
// Apple's texture layout is not known: a block-compressed format's layout and a texture over memory in it are DroidVM's own
// (DVMLinearTextureLayout); any other format is refused, with the reason, rather than answered with a guessed shape.
- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)d deallocator:(void (^)(void *,NSUInteger))deallocator {
 DVMLinearTextureLayout *layout=[DVMLinearTextureLayout layoutWithDescriptor:d];
 if(layout && length==0)length=layout.size;
 if(!layout||!bytes||length<layout.size){
  NBLOG(@"native-metal: newTextureWithBytesNoCopy:length:descriptor:deallocator: is made only over DroidVM's layout of a block-compressed format (format %lu, %lu bytes)",
        (unsigned long)d.pixelFormat,(unsigned long)length);
  return nil;
 }
 MTLTextureDescriptor *shared=[d copy];
 shared.storageMode=MTLStorageModeShared;
 id<MTLTexture> texture=[(id<MTLDevice>)self newTextureWithDescriptor:shared];
 if(!texture)return nil;
 [layout upload:(const uint8_t *)bytes into:texture];
 if(deallocator)objc_setAssociatedObject(texture,&dvmMemoryReleaseKey,[[DVMMemoryRelease alloc] initWithBytes:bytes length:length deallocator:deallocator],
                                         OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 return texture;
}
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)d isHeapOrBufferBacked:(BOOL)backed {
 (void)backed;
 DVMLinearTextureLayout *layout=[DVMLinearTextureLayout layoutWithDescriptor:d];
 if(!layout)NBLOG(@"native-metal: newTextureLayoutWithDescriptor:isHeapOrBufferBacked: has no layout for format %lu (Apple's is not known)",(unsigned long)d.pixelFormat);
 return layout;
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
 NmbQueue *handle=nmb_queue_new_with_max_command_buffer_count(gDevice,count);
 if(!handle){NBLOG(@"native-metal: command queue refused: %@",lastError());return nil;}
 if(iconMetalTrace()) {static std::atomic<bool> seen{false};if(!seen.exchange(true))iconMetalText("metal-queue allocated from client MTLDevice");}
 NBQueue *queue=[NBQueue new];queue.handle=handle;return (id<MTLCommandQueue>)queue;
}
// MTLCommandQueueDescriptor (maxCommandBufferCount; Apple's OpenGL ES renderer also sets its private isOpenGLQueue, which changes
// nothing here). Without this the device answered nil, and AppleMetalGLRenderer's gldCreateContext failed: every EAGLContext was nil.
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(id)d {
 NSUInteger count=0;
 if([d respondsToSelector:@selector(maxCommandBufferCount)])count=((NSUInteger (*)(id,SEL))objc_msgSend)(d,@selector(maxCommandBufferCount));
 id<MTLCommandQueue> queue=count?[(id<MTLDevice>)self newCommandQueueWithMaxCommandBufferCount:count]:[(id<MTLDevice>)self newCommandQueue];
 if(queue && [d respondsToSelector:@selector(label)]) {
  NSString *label=((id (*)(id,SEL))objc_msgSend)(d,@selector(label));
  if([label isKindOfClass:NSString.class])queue.label=label;
 }
 return queue;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
 TimedScope timing{gTimeAlloc,"newBuf",length};   // the FG rows
 const uint64_t cleanOptions=sanitizeBufferOptions(options,false);
 NmbBuffer *handle=nmb_buffer_new(gDevice,length,cleanOptions,nullptr);
 if(!handle){NBLOG(@"native-metal: buffer refused: %@",lastError());return nil;}
 NBBuffer *buffer=[NBBuffer new];buffer.handle=handle;buffer.options=(MTLResourceOptions)cleanOptions;return (id<MTLBuffer>)buffer;
}
- (id<MTLBuffer>)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options {
 TimedScope timing{gTimeAlloc,"newBufBytes",length};   // the FG rows
 if(!bytes)return nil;
 const uint64_t cleanOptions=sanitizeBufferOptions(options,false);
 NmbBuffer *handle=nmb_buffer_new(gDevice,length,cleanOptions,bytes);
 if(!handle){NBLOG(@"native-metal: buffer refused: %@",lastError());return nil;}
 NBBuffer *buffer=[NBBuffer new];buffer.handle=handle;buffer.options=(MTLResourceOptions)cleanOptions;return (id<MTLBuffer>)buffer;
}
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options deallocator:(void (^)(void *,NSUInteger))deallocator {
 TimedScope timing{gTimeImport,"newBufNoCopy",length};   // the FG rows
 const uint64_t cleanOptions=sanitizeBufferOptions(options,true);
 void *context=deallocator?(__bridge_retained void *)[deallocator copy]:nullptr;
 const uint64_t t0=nowUs();
 NmbBuffer *handle=nmb_buffer_new_no_copy_releasing(gDevice,pointer,length,cleanOptions,context?releaseBlock:nullptr,context);
 const uint64_t took=nowUs()-t0;
 noteSlowImport('N',took,took,0,length);
 if(!handle) {
  if(context)(void)(__bridge_transfer id)context;
  NBLOG(@"native-metal: no-copy buffer refused: %@",lastError());return nil;
 }
 gNoCopyAll++;if(context)gNoCopyMade++;
 NBBuffer *buffer=[NBBuffer new];buffer.handle=handle;buffer.options=(MTLResourceOptions)cleanOptions;buffer.wrapped=pointer;
 return (id<MTLBuffer>)buffer;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d {
 TimedScope timing{gTimeAlloc,"newTex",d?(uint64_t)d.width*d.height:0};   // the FG rows
 NmbTextureDescriptor descriptor;uint32_t reqSwizzleKey=0;if(!textureDescriptor(d,&descriptor,&reqSwizzleKey))return nil;
 const NmbTextureDescriptor requestedDescriptor=descriptor;
 const bool msaaCapped=isGiantMemoryless4xDescriptor(descriptor);
 if(msaaCapped) {
  const uint32_t cap=largeMsaaCap();
  descriptor.samples=cap;
  if(cap==1u) {
   if(descriptor.type==MTLTextureType2DMultisample)descriptor.type=MTLTextureType2D;
   if(descriptor.type==MTLTextureType2DMultisampleArray)descriptor.type=MTLTextureType2DArray;
  }
 }
 NmbTexture *handle=nmb_texture_new(gDevice,&descriptor);noteFormat((uint32_t)descriptor.format,handle!=nullptr);
 if(gLogTextures && textureLogTurn())
  GLOG(@"native-metal: texture-log %llu texture %llux%llu fmt %llu type %llu levels %llu usage %llx options %llx %s",
        (unsigned long long)gTexturesLogged.load(),(unsigned long long)descriptor.width,(unsigned long long)descriptor.height,
        (unsigned long long)descriptor.format,(unsigned long long)descriptor.type,(unsigned long long)descriptor.levels,
        (unsigned long long)descriptor.usage,(unsigned long long)descriptor.options,handle?"made":"REFUSED");
 if(!handle){NBLOG(@"native-metal: texture (fmt %lu %lux%lu, %lu levels) refused: %@",(unsigned long)d.pixelFormat,(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.mipmapLevelCount,lastError());return nil;}
 NBTexture *texture=[NBTexture new];texture.handle=handle;nmb_texture_describe(handle,&descriptor);texture.descriptor=descriptor;
 texture->_requestedSwizzleKey=reqSwizzleKey;
 if(msaaCapped)[texture configureCappedMsaa:requestedDescriptor];
 if(isPvrtc(d.pixelFormat))texture.pvrtc=(uint32_t)d.pixelFormat;
 return (id<MTLTexture>)texture;
}
static bool tiledScanoutDisabled() {static const bool off=getenv("NATIVE_METAL_NO_TILED_SCANOUT")!=nullptr;return off;}
static bool xrDirectEnabled() {
 static const bool on=[]{const char *v=getenv("NATIVE_METAL_XR_DIRECT");return !v || strcmp(v,"0")!=0;}();
 return on;
}
static bool isTiledShadowEligible(const NmbTextureDescriptor &d,NSUInteger plane) {
 if(tiledScanoutDisabled())return false;
 if(d.rotation!=0 || plane!=0)return false;
 if(d.type!=MTLTextureType2D || d.samples!=1 || d.levels!=1 || d.array_length!=1)return false;
 if(d.height==0 || d.width>(UINT64_MAX/d.height) || d.width*d.height<65536ull)return false;
 if((d.usage&MTLTextureUsageRenderTarget)==0)return false;
 if((d.usage&MTLTextureUsageShaderWrite)!=0)return false;
 const bool isXr=(d.format==kNbFmtBGR10_XR || d.format==kNbFmtBGR10_XR_sRGB ||
                  d.format==kNbFmtBGRA10_XR || d.format==kNbFmtBGRA10_XR_sRGB);
 // R42: WebKit/App non-framebufferOnly ShaderRead XR backing stores ('w30r', fb=0, u=5) incur
 // 41.2 MB/CB of linear->tiled pre-copy + tiled->linear flush on MTLLoadActionLoad passes;
 // keep them direct linear while preserving backboardd's framebufferOnly=YES XR tiled shadow.
 if(isXr && xrDirectEnabled() && !d.framebuffer_only && (d.usage&MTLTextureUsageShaderRead)!=0)return false;
 if(d.format!=MTLPixelFormatBGRA8Unorm && d.format!=MTLPixelFormatBGRA8Unorm_sRGB &&
    d.format!=MTLPixelFormatRGBA8Unorm && d.format!=MTLPixelFormatRGBA8Unorm_sRGB &&
    d.format!=MTLPixelFormatBGR10A2Unorm && d.format!=MTLPixelFormatRGBA16Float &&
    !isXr)return false;
 return !isYCbCrDestWrapper(d,plane);
}
// The surface's pages are the texels: its mapping in this process is imported without a copy (pinned by the kernel, mapped into the GPU's
// 4 KiB context by Turnip), so every process that imports the surface renders and samples the same memory.
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane {
 TimedScope timing{gTimeImport,"newTexIOSurf",surface?(uint64_t)IOSurfaceGetAllocSize(surface):0};   // the FG rows
 // A planar surface (Apple's lossless-compressed BGRA spelling has one plane, video formats two) is imported whole; the texture starts at
 // the plane's own address and rows. Only a plain surface has no planes, and then only plane 0 exists.
 const size_t planes=surface?IOSurfaceGetPlaneCount(surface):0;
 if(!surface || !d || (planes?plane>=planes:plane!=0)){refuseSurface(1,surface,d,plane,0,0);return nil;}
 const uint64_t rotation=textureRotation(d);if(rotation<5)gSurfaceRotations[rotation]++;
 if(planes)gSurfacePlanar++;
 void *base=IOSurfaceGetBaseAddress(surface);const size_t page=(size_t)getpagesize(),allocation=IOSurfaceGetAllocSize(surface);
 if(!page || (page&(page-1)) || !base || ((uintptr_t)base&(page-1)) || !allocation || allocation>SIZE_MAX-(page-1)){refuseSurface(2,surface,d,plane,(uintptr_t)base,0);return nil;}
 uintptr_t start=planes?(uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface,plane):(uintptr_t)base;
 size_t row=planes?IOSurfaceGetBytesPerRowOfPlane(surface,plane):IOSurfaceGetBytesPerRow(surface);
 size_t computed[4];   // myron: a 'b3a8' surface without plane rows
 if(!row && plane<2 && b3a8Planes(surface,allocation,computed)){start=(uintptr_t)base+computed[plane*2];row=computed[plane*2+1];}
 if(start<(uintptr_t)base || start-(uintptr_t)base>=allocation || !row){refuseSurface(3,surface,d,plane,start-(uintptr_t)base,row);return nil;}
 const size_t bytes=(allocation+page-1)&~(page-1);
 const uint64_t tSurf=nowUs();
 NBBuffer *buffer=surfaceBuffer(surface,base,bytes);if(!buffer){refuseSurface(4,surface,d,plane,start-(uintptr_t)base,row);return nil;}
 const uint64_t tTex=nowUs();
 NBTexture *texture=planes>=2?textureOnSurface(buffer,d,surface,plane,start-(uintptr_t)base,row):textureOnBuffer(buffer,d,start-(uintptr_t)base,row,true);
 const uint64_t tDone=nowUs();
 noteSlowImport(planes>=2?'P':'I',tDone-tSurf,tTex-tSurf,tDone-tTex,bytes);
 if(!texture){refuseSurface(5,surface,d,plane,start-(uintptr_t)base,row);return nil;}
 if(gLogTextures)logTexture("iosurface",d,surface,plane,base,start-(uintptr_t)base,row,texture!=nil);
 if(diagOn() && !isRenderServer() && nbVideoFormat(IOSurfaceGetPixelFormat(surface))) {   // bili black video: what a video plane import sees
  static std::atomic<uint32_t> imports{0};
  const uint32_t n=++imports;gDrawTraceArmed=true;
  if(n<=24 || n%500==0){char tag[24];snprintf(tag,sizeof tag,"vtex#%u",n);kernelPlane(tag,surface,plane,(uint32_t)d.pixelFormat);}
 } else if(diagOn() && !isRenderServer() && IOSurfaceGetWidth(surface)*IOSurfaceGetHeight(surface)>=300000) {   // a video frame VT converted to RGB, a drawable
  static std::atomic<uint32_t> others{0};
  const uint32_t n=++others;
  if(n<=8){char tag[24];snprintf(tag,sizeof tag,"otex#%u",n);kernelPlane(tag,surface,plane,(uint32_t)d.pixelFormat);}
 }
 gSurfaceTextures++;texture.surface=(IOSurfaceRef)CFRetain(surface);texture.surfacePlane=plane;
 if(texture.descriptor.framebuffer_only && texture.descriptor.rotation!=0 && !isYCbCrDestWrapper(texture.descriptor,plane)) {
  nmb_texture_enable_external_standing(texture.handle);
  texture->_externalStanding=true;
  texture->_standingState.store((1ull<<32)|IOSurfaceGetSeed(surface),std::memory_order_release);
 } else if(isTiledShadowEligible(texture.descriptor,plane)) {
  texture->_tiledShadowEligible=true;
  texture->_standingState.store(0,std::memory_order_release);
  static std::atomic<uint32_t> tshCount{0};
  const uint32_t n=++tshCount;
  if(rotDiagOn() && n<=12)
   kernelLine("tsh#%u id=%u %llux%llu f=%llu u=%llx fb=%llu",n,IOSurfaceGetID(surface),
              (unsigned long long)texture.descriptor.width,(unsigned long long)texture.descriptor.height,
              (unsigned long long)texture.descriptor.format,(unsigned long long)texture.descriptor.usage,
              (unsigned long long)texture.descriptor.framebuffer_only);
 } else if(rotDiagOn() && texture.descriptor.rotation==0 && plane==0 &&
           texture.descriptor.height!=0 && texture.descriptor.width<=(UINT64_MAX/texture.descriptor.height) &&
           texture.descriptor.width*texture.descriptor.height>=2000000ull &&
           (texture.descriptor.usage&MTLTextureUsageRenderTarget)!=0) {
  static std::atomic<uint32_t> tshSkip{0};
  const uint32_t n=++tshSkip;
  if(n<=8)
   kernelLine("tsh-skip#%u id=%u %llux%llu f=%llu u=%llx fb=%llu",n,IOSurfaceGetID(surface),
              (unsigned long long)texture.descriptor.width,(unsigned long long)texture.descriptor.height,
              (unsigned long long)texture.descriptor.format,(unsigned long long)texture.descriptor.usage,
              (unsigned long long)texture.descriptor.framebuffer_only);
 }
 return (id<MTLTexture>)texture;
}
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
 const void *bytes=nullptr;size_t size=0;dispatch_data_t mapped=dispatch_data_create_map(data,&bytes,&size);
 const uint64_t libraryBegan=nowUs();
 NmbLibrary *handle=nmb_library_new(gDevice,bytes,size,false);gTimeLibrary.add(libraryBegan);
 if(!handle)return failWith<id<MTLLibrary>>(error,@"library",nil);
 NBLibrary *library=[NBLibrary new];library.handle=handle;library.storage=mapped;libraryAirBytes(library,bytes,size);
 if(error)*error=nil;return (id<MTLLibrary>)library;
}
// A library file that cannot be read (macOS run36: QuartzCore's default.metallib failed with NSCocoaErrorDomain 260 on a fresh Data
// volume and WindowServer exited): the path, the read's errno and each component's lstat (mode, device, inode) and link target.
static void reportUnreadableLibrary(NSString *path) {
 const char *full=path.fileSystemRepresentation;if(!full)return;
 const int fd=open(full,O_RDONLY);const int openErrno=fd<0?errno:0;if(fd>=0)close(fd);
 std::string walk;std::string prefix;
 for(const char *at=full;*at;) {
  const char *next=strchr(at+1,'/');const std::string part(at,next?next-at:strlen(at));prefix+=part;
  struct stat st={};const int r=lstat(prefix.c_str(),&st);char link[256]={};
  if(r==0 && S_ISLNK(st.st_mode))readlink(prefix.c_str(),link,sizeof link-1);
  char item[400];snprintf(item,sizeof item," [%s %d %o %d/%llu%s%s]",part.c_str(),r==0?0:errno,st.st_mode,st.st_dev,(unsigned long long)st.st_ino,
                          link[0]?" ->":"",link);
  walk+=item;if(!next)break;at=next;
 }
 os_log(OS_LOG_DEFAULT,"NativeAdrenoMetal library unreadable: %{public}s open errno %d:%{public}s",full,openErrno,walk.c_str());
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)path error:(NSError **)error {
 NSData *bytes=path?[NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:error]:nil;
 if(!bytes){if(path)reportUnreadableLibrary(path);return nil;}
 const uint64_t libraryBegan=nowUs();
 NmbLibrary *handle=nmb_library_new(gDevice,bytes.bytes,bytes.length,false);gTimeLibrary.add(libraryBegan);
 if(!handle)return failWith<id<MTLLibrary>>(error,@"library",nil);
 NBLibrary *library=[NBLibrary new];library.handle=handle;library.storage=bytes;libraryAirBytes(library,bytes.bytes,bytes.length);
 if(error)*error=nil;return (id<MTLLibrary>)library;
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
 if(!url.isFileURL){if(error)*error=nbError(@"a file URL is required");return nil;}
 return [(id<MTLDevice>)self newLibraryWithFile:url.path error:error];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
 NSURL *url=[bundle URLForResource:@"default" withExtension:@"metallib"];
 if(!url){if(error)*error=nbError(@"the bundle has no default.metallib");return nil;}
 return [(id<MTLDevice>)self newLibraryWithURL:url error:error];
}
- (id<MTLLibrary>)newDefaultLibrary {return [(id<MTLDevice>)self newDefaultLibraryWithBundle:[NSBundle mainBundle] error:nil];}
- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error {
 if(![(id)library isKindOfClass:[NBLibrary class]] || ![(NBLibrary *)library handle]) {
  if(error)*error=[NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile
                                  userInfo:@{NSLocalizedDescriptionKey:@"foreign or nil library"}];
  return nil;
 }
 NmbDynamicLibrary *handle=nmb_dynamic_library_new(gDevice,[(NBLibrary *)library handle]);
 if(!handle) {
  if(error)*error=[NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorCompilationFailure
                                  userInfo:@{NSLocalizedDescriptionKey:lastError()}];
  return nil;
 }
 NBDynamicLibrary *dyn=[NBDynamicLibrary new];dyn.handle=handle;
 if(error)*error=nil;return (id<MTLDynamicLibrary>)dyn;
}
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error {
 if(!url.isFileURL) {
  if(error)*error=[NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile
                                  userInfo:@{NSLocalizedDescriptionKey:@"a file URL is required"}];
  return nil;
 }
 NmbDynamicLibrary *handle=nmb_dynamic_library_new_with_url(gDevice,url.fileSystemRepresentation);
 if(!handle) {
  if(error)*error=[NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile
                                  userInfo:@{NSLocalizedDescriptionKey:lastError()}];
  return nil;
 }
 NBDynamicLibrary *dyn=[NBDynamicLibrary new];dyn.handle=handle;
 if(error)*error=nil;return (id<MTLDynamicLibrary>)dyn;
}
- (id<MTLRasterizationRateMap>)newRasterizationRateMapWithDescriptor:(MTLRasterizationRateMapDescriptor *)d {
 NmbRateMapDescriptor desc={};std::vector<NmbRateMapLayer> layers;
 if(!fillRateMapDescriptor(d,desc,layers))return nil;
 NmbRateMap *handle=nmb_rate_map_new(gDevice,&desc);
 if(!handle){NBLOG(@"native-metal: newRasterizationRateMapWithDescriptor: %@",lastError());return nil;}
 NBRasterizationRateMap *map=[NBRasterizationRateMap new];map.handle=handle;map.label=d.label;
 return (id<MTLRasterizationRateMap>)map;
}
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
 if(!source){if(error)*error=nbError(@"no source");return nil;}
 if(options && options.libraryType==MTLLibraryTypeDynamic && !options.installName.length) {
  if(error)*error=[NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                  userInfo:@{NSLocalizedDescriptionKey:@"installName is required for dynamic libraries"}];
  return nil;
 }
 NSString *args=compileArguments(options);
 NSMutableArray<NSString *> *tempDynLibs=nil;
 if(options && options.libraries.count) {
  static std::atomic<uint64_t> dynSerial{0};
  tempDynLibs=[NSMutableArray arrayWithCapacity:options.libraries.count];
  NSMutableString *extra=[NSMutableString stringWithString:args];
  for(id lib in options.libraries) {
   if(![lib isKindOfClass:[NBDynamicLibrary class]]) {
    for(NSString *p in tempDynLibs)unlink(p.fileSystemRepresentation);
    if(error)*error=nbError(@"foreign dynamic library in compile options");return nil;
   }
   NSString *tmpPath=[NSTemporaryDirectory() stringByAppendingPathComponent:
       [NSString stringWithFormat:@"m2v-dyn-%d-%llu.metallib",getpid(),(unsigned long long)++dynSerial]];
   NSError *serErr=nil;
   if(![(NBDynamicLibrary *)lib serializeToURL:[NSURL fileURLWithPath:tmpPath] error:&serErr]) {
    for(NSString *p in tempDynLibs)unlink(p.fileSystemRepresentation);
    if(error)*error=serErr?:nbError(@"failed to serialize dynamic library dependency");return nil;
   }
   [tempDynLibs addObject:tmpPath];
   [extra appendFormat:@" -x none %@ -x metal",compileArgument(tmpPath)];
  }
  args=extra;
 }
 NSString *warnings=nil,*failure=nil;
 NSData *metallib=compileMetalSource(source,args,&warnings,&failure);
 for(NSString *p in tempDynLibs)unlink(p.fileSystemRepresentation);
 if(!metallib) {
  NBLOG(@"native-metal: newLibraryWithSource: %@ | compiler %s",[failure substringToIndex:MIN(failure.length,(NSUInteger)300)],gCompilerLoaded);
  if(error)*error=[NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:@{NSLocalizedDescriptionKey:failure}];
  return nil;
 }
 dispatch_data_t data=dispatch_data_create(metallib.bytes,metallib.length,nullptr,^{(void)metallib;});
 id<MTLLibrary> library=[(id<MTLDevice>)self newLibraryWithData:data error:error];
 // As Metal does: a library compiled with warnings comes with them as a CompileWarning error.
 if(library && warnings.length && error)
  *error=[NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileWarning userInfo:@{NSLocalizedDescriptionKey:warnings}];
 return library;
}
- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options completionHandler:(MTLNewLibraryCompletionHandler)handler {
 NSString *sourceSnap=[source copy];
 MTLCompileOptions *optionsSnap=[options respondsToSelector:@selector(copyWithZone:)]?[options copy]:options;
 MTLNewLibraryCompletionHandler cb=[handler copy];
 nbcompile::pool().enqueueMsl(^{
  NSError *error=nil;
  id<MTLLibrary> library=[(id<MTLDevice>)self newLibraryWithSource:sourceSnap options:optionsSnap error:&error];
  if(cb)cb(library,error);
 });
}
// Function stitching (Core Image makes its kernels so: a DAG of ci_stdlib_stitchable's functions with builtin and buffer nodes) is the
// front end's request 14, as Metal's own MTLLibraryBuilder writes it: u32 fourcc tags, 'dag ' and the graphs' DAG text NUL-terminated,
// 'numf' and the u32 count of functions, then for each function 'bitc', the u32 size and its wrapped bitcode. The reply is a metallib
// with the stitched functions. Metal's own path wants its own function objects (their library data) and refuses these.
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)d error:(NSError **)error {
 NSArray<MTLFunctionStitchingGraph *> *graphs=d.functionGraphs;NSArray<id<MTLFunction>> *functions=d.functions;
 if(!graphs.count || !functions.count){if(error)*error=nbError(@"a stitched library needs graphs and functions");return nil;}
 NSString *dag=[(id<NBOriginalStitching>)self newDagStringWithGraphs:graphs];
 if(!dag.length){if(error)*error=nbError(@"the stitching graphs have no DAG text");return nil;}
 return [self nb_newLibraryWithDAG:dag functions:functions error:error];
}
// SPI newLibraryWithDAG:functions:error: — the DAG text already written (MetalPerformanceShadersGraph's stitched regions). Unanswered,
// _MTLDevice's own one built an MTLCompilerStitchingRequest of our functions, read their (absent) library data and crashed (SIGSEGV
// in MTLCompilerStitchingRequest::serializedRequest; GPU suite web/mpsgraph-matmul).
- (id<MTLLibrary>)newLibraryWithDAG:(NSString *)dag functions:(NSArray<id<MTLFunction>> *)functions error:(NSError **)error {
 if(!dag.length || !functions.count){if(error)*error=nbError(@"a DAG library needs DAG text and functions");return nil;}
 return [self nb_newLibraryWithDAG:dag functions:functions error:error];
}
// A specialized function's bitcode for a stitched library: the compiler folds the constants into the generic bitcode (request 15, as
// Metal's newFunctionWithName:constantValues: does); stitching generic bitcode fails with "unresolved function constants". Request:
// a 0x128-byte header (0x08 table offset, 0x0c table length, 0x58 name offset, 0x60 bitcode offset, 0x64 padded bitcode size; the
// others informational), the table (u32 count, then per constant u16 index, u8 MTLDataType, the packed value), the name NUL-padded to
// 8 and the wrapped generic bitcode padded to 16. The reply's metallib holds the specialized wrapped bitcode (0x0B17C0DE).
// A function made with a specializedName (MTLFunctionDescriptor; the DAG names it so) is renamed by the same request: the name after
// the padded bitcode, NUL-padded to 8, its offset at 0xa8 and stored length at 0xac (both required); with no constants the table is
// just its count, 0.
// Returns the generic bitcode for a function with neither constants nor a specialized name, nil (with *why) on failure.
static NSData *stitchBitcode(NBFunction *function,NSString **why) {
 NSData *generic=functionBitcode(function);
 if(!generic){*why=@"no bitcode";return nil;}
 NSString *source=function.sourceName?:function.name;
 const bool renamed=function.name.length && ![function.name isEqualToString:source];
 MTLFunctionConstantValues *values=function.constantValues;
 const bool valuesABI=values && methodABI(values,@selector(newIndexedConstantArray),"@16@0:8") &&
     methodABI(values,@selector(newNamedConstantArray),"@16@0:8");
 NSArray *indexed=valuesABI?[values newIndexedConstantArray]:@[],*named=valuesABI?[values newNamedConstantArray]:@[];
 if(!indexed.count && !named.count && !renamed)return generic;
 NSDictionary<NSString *,MTLFunctionConstant *> *reflection=nil;
 if(named.count) {
  NBFunction *plain=(NBFunction *)[function.library newFunctionWithName:function.sourceName?:function.name];
  reflection=[plain respondsToSelector:@selector(functionConstantsDictionary)]?[plain functionConstantsDictionary]:nil;
 }
 std::vector<uint8_t> table(4,0);uint32_t count=0;
 for(unsigned group=0;group<2;group++)for(id value in (group?named:indexed)) {
  if(!methodABI(value,@selector(dataType),"Q16@0:8") || !methodABI(value,@selector(data),"^v16@0:8")){*why=@"constant value ABI";return nil;}
  id<NBOriginalConstantValue> v=value;
  uint64_t index=0;
  if(group){MTLFunctionConstant *c=reflection[v.name];if(!c){*why=[NSString stringWithFormat:@"constant %@ not in the function",v.name];return nil;}index=c.index;}
  else index=v.index;
  const uint64_t bytes=constantBytes(v.dataType);
  if(!bytes || !v.data || index>0xffff){*why=[NSString stringWithFormat:@"constant type %lu",(unsigned long)v.dataType];return nil;}
  table.push_back(index&255);table.push_back(index>>8);table.push_back((uint8_t)v.dataType);
  table.insert(table.end(),(const uint8_t *)v.data,(const uint8_t *)v.data+bytes);count++;
 }
 memcpy(table.data(),&count,4);
 std::string name(source.UTF8String?:"");name.push_back(0);while(name.size()%8)name.push_back(0);
 std::string specialized;
 if(renamed){specialized=function.name.UTF8String?:"";specialized.push_back(0);while(specialized.size()%8)specialized.push_back(0);}
 const size_t header=0x128,nameAt=(header+table.size()+7)&~size_t(7),codeAt=nameAt+name.size(),codePadded=(generic.length+15)&~size_t(15);
 const size_t specializedAt=codeAt+codePadded;
 std::vector<uint8_t> request(specializedAt+specialized.size(),0);
 auto put=[&](size_t at,uint32_t v){memcpy(request.data()+at,&v,4);};
 put(0x08,(uint32_t)header);put(0x0c,(uint32_t)table.size());put(0x10,(uint32_t)(header+table.size()));put(0x18,(uint32_t)nameAt);
 put(0x58,(uint32_t)nameAt);put(0x5c,3);put(0x60,(uint32_t)codeAt);put(0x64,(uint32_t)codePadded);put(0x68,(uint32_t)request.size());
 if(renamed){put(0xa8,(uint32_t)specializedAt);put(0xac,(uint32_t)specialized.size());}
 memcpy(request.data()+header,table.data(),table.size());memcpy(request.data()+nameAt,name.data(),name.size());
 memcpy(request.data()+codeAt,generic.bytes,generic.length);
 if(renamed)memcpy(request.data()+specializedAt,specialized.data(),specialized.size());
 NSString *warnings=nil,*failure=nil;
 NSData *reply=codeGenRequest(15,request,&warnings,&failure);
 if(!reply){*why=[@"specialize: " stringByAppendingString:failure?:@"?"];return nil;}
 const uint8_t *r=(const uint8_t *)reply.bytes;const size_t n=reply.length;
 for(size_t i=0;i+16<=n;i++) if(!memcmp(r+i,"\xDE\xC0\x17\x0B",4)) {
  uint32_t offset,size;memcpy(&offset,r+i+8,4);memcpy(&size,r+i+12,4);
  if((uint64_t)i+offset+size<=n)return [NSData dataWithBytes:r+i length:offset+size];
 }
 *why=@"specialize: no bitcode in the reply";return nil;
}
- (id<MTLLibrary>)nb_newLibraryWithDAG:(NSString *)dag functions:(NSArray<id<MTLFunction>> *)functions error:(NSError **)error {
 std::vector<uint8_t> request;
 auto word=[&](uint32_t v){const uint8_t *b=(const uint8_t *)&v;request.insert(request.end(),b,b+4);};
 const char *text=dag.UTF8String;
 word(0x64616720 /* 'dag ' */);request.insert(request.end(),text,text+strlen(text)+1);
 word(0x6e756d66 /* 'numf' */);word((uint32_t)functions.count);
 for(id function in functions) {
  NSString *why=@"not a function of this device";
  NSData *bitcode=[function isKindOfClass:[NBFunction class]]?stitchBitcode((NBFunction *)function,&why):nil;
  if(!bitcode) {
   noteProblem([NSString stringWithFormat:@"stitched function %@: %@",[function name],why]);
   if(error)*error=nbError([NSString stringWithFormat:@"stitched function %@: %@",[function name],why]);return nil;
  }
  word(0x62697463 /* 'bitc' */);word((uint32_t)bitcode.length);
  const uint8_t *b=(const uint8_t *)bitcode.bytes;request.insert(request.end(),b,b+bitcode.length);
 }
 // macOS 27's compiler (MTLCompilerObject::stitchFunctionDag) reads three more tagged slots after the functions, each a tag that
 // is consumed whether or not it matches, and aborts when the request ends before them: 'nums' and the count of scripts, 'ptfm'
 // and the platform, 'arid' and the size of an archive id. None of them, as zeros.
 word(0x6e756d73 /* 'nums' */);word(0);word(0x7074666d /* 'ptfm' */);word(0);word(0x61726964 /* 'arid' */);word(0);
 NSString *warnings=nil,*failure=nil;
 NSData *metallib=codeGenRequest(14,request,&warnings,&failure);
 if(!metallib) {
  gStitchFailed++;
  NBLOG(@"native-metal: stitched library: %@",[failure substringToIndex:MIN(failure.length,(NSUInteger)300)]);
  noteProblem([@"stitched library: " stringByAppendingString:[failure substringToIndex:MIN(failure.length,(NSUInteger)120)]]);
  if(error)*error=[NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:@{NSLocalizedDescriptionKey:failure}];
  return nil;
 }
 gStitchMade++;
 dispatch_data_t data=dispatch_data_create(metallib.bytes,metallib.length,nullptr,^{(void)metallib;});
 return [(id<MTLDevice>)self newLibraryWithData:data error:error];
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)d destinationBinaryArchive:(id<MTLBinaryArchive>)archive error:(NSError **)error {
 (void)archive;return [(id<MTLDevice>)self newLibraryWithStitchedDescriptor:d error:error];
}
- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)d completionHandler:(MTLNewLibraryCompletionHandler)handler {
 MTLStitchedLibraryDescriptor *snap=[d respondsToSelector:@selector(copyWithZone:)]?[d copy]:d;
 MTLNewLibraryCompletionHandler cb=[handler copy];
 nbcompile::pool().enqueueMsl(^{
  NSError *error=nil;
  id<MTLLibrary> library=[(id<MTLDevice>)self newLibraryWithStitchedDescriptor:snap error:&error];
  if(cb)cb(library,error);
 });
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function error:(NSError **)error {
 return [(id<MTLDevice>)self newComputePipelineStateWithFunction:function options:MTLPipelineOptionNone reflection:nil error:error];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options
                                                         reflection:(MTLAutoreleasedComputePipelineReflection *)reflection error:(NSError **)error {
 if(reflection)*reflection=nil;
 if(![(id)function isKindOfClass:[NBFunction class]] || ![(NBFunction *)function handle]){if(error)*error=nbError(@"foreign function");return nil;}
 const NmbPipelineOptions creation={(uint64_t)options,nullptr,0};
 const uint64_t pipelineBegan=nowUs();
 NmbComputePipeline *handle=nmb_compute_pipeline_new_with_options(gDevice,[(NBFunction *)function handle],&creation);
 NBFunction *built=(NBFunction *)function;
 if(!handle)if(NBFunction *rebuilt=zeroRestFunction((NBFunction *)function)) {
  handle=nmb_compute_pipeline_new_with_options(gDevice,rebuilt.handle,&creation);if(handle)built=rebuilt;
 }
 gTimePipeline.add(pipelineBegan);
 if(!handle) {
  NBFunction *f=(NBFunction *)function;
  noteProblem([NSString stringWithFormat:@"compute %@ k=%s: %@",f.name,f.constantsText.c_str(),lastError()]);
  return failWith<id<MTLComputePipelineState>>(error,@"compute pipeline",nil);
 }
 if(reflection && wantsReflection(options)) {
  NmbComputePipelineDescriptor p={};p.function=built.handle;p.max_call_stack_depth=1;
  *reflection=(MTLComputePipelineReflection *)computeReflection(&p);
 }
 NBComputePipeline *state=[NBComputePipeline new];state.handle=handle;gPipelines++;if(error)*error=nil;return (id<MTLComputePipelineState>)state;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)options
                                                       reflection:(MTLAutoreleasedComputePipelineReflection *)reflection error:(NSError **)error {
 if(reflection)*reflection=nil;
 NBComputeDescriptor p{};
 if(!computeDescriptor(d,&p,error))return nil;
 std::vector<NmbBinaryArchive *> archives;
 if(!pipelineArchives(d.binaryArchives,archives,error))return nil;
 const NmbPipelineOptions creation={(uint64_t)options,archives.data(),archives.size()};
 const uint64_t pipelineBegan=nowUs();
 NmbComputePipeline *handle=nmb_compute_pipeline_new_with_descriptor(gDevice,&p,&creation);
 // Metal builds a kernel that reads a constant nobody set; the runtime refuses it: once more with those constants zero.
 if(!handle) {
  NBFunction *rebuilt=zeroRestFunction((NBFunction *)d.computeFunction);
  if(rebuilt){p.function=rebuilt.handle;handle=nmb_compute_pipeline_new_with_descriptor(gDevice,&p,&creation);}
 }
 gTimePipeline.add(pipelineBegan);
 if(!handle) {
  NBFunction *f=(NBFunction *)d.computeFunction;
  noteProblem([NSString stringWithFormat:@"compute %@ k=%s: %@",f.name,f.constantsText.c_str(),lastError()]);
  return failWith<id<MTLComputePipelineState>>(error,@"compute pipeline",nil);
 }
 if(reflection && wantsReflection(options))*reflection=(MTLComputePipelineReflection *)computeReflection(&p);
 NBComputePipeline *state=[NBComputePipeline new];state.handle=handle;state.label=d.label;gPipelines++;
 if(error)*error=nil;return (id<MTLComputePipelineState>)state;
}
// iPadOS 27's QuartzCore builds its backdrop compute pipelines (Liquid Glass luma, backdrop capture) with this short form: unanswered, the
// render server got nil and aborted with "Metal failed to build compute pipeline" on the first backdrop (a respring).
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d completionHandler:(void (^)(id<MTLComputePipelineState>,NSError *))handler {
 MTLComputePipelineDescriptor *snap=[d respondsToSelector:@selector(copyWithZone:)]?[d copy]:d;
 void (^cb)(id<MTLComputePipelineState>,NSError *)=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;
  id<MTLComputePipelineState> state=[(id<MTLDevice>)self newComputePipelineStateWithDescriptor:snap options:MTLPipelineOptionNone reflection:nil error:&error];
  if(cb)cb(state,error);
 });
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)error {
 return [(id<MTLDevice>)self newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:error];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
 MTLComputePipelineDescriptor *snap=[d respondsToSelector:@selector(copyWithZone:)]?[d copy]:d;
 MTLNewComputePipelineStateWithReflectionCompletionHandler cb=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;MTLComputePipelineReflection *reflection=nil;
  id<MTLComputePipelineState> state=[(id<MTLDevice>)self newComputePipelineStateWithDescriptor:snap options:options reflection:&reflection error:&error];
  if(cb)cb(state,reflection,error);
 });
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
 return [(id<MTLDevice>)self newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {
 if(reflection)*reflection=nil;
 auto *p=new NBRenderDescriptor();
 if(!renderDescriptor(d,p,error)) {
  static std::atomic<int> told{0};
  if(told.fetch_add(1)<64)NBLOG(@"native-metal: render pipeline descriptor refused (vertex %@, fragment %@): %@",d.vertexFunction.name,
                               d.fragmentFunction.name,error?(*error).localizedDescription:@"?");
  delete p;return nil;
 }
 std::vector<NmbBinaryArchive *> archives;
 if(!pipelineArchives(d.binaryArchives,archives,error)){delete p;return nil;}
 const NmbPipelineOptions creation={(uint64_t)options,archives.data(),archives.size()};
 const uint64_t pipelineBegan=nowUs();const NBCost costBegan=gJournalPath.empty()?NBCost{}:NBCost::now();
 uint64_t cacheBefore[10]={};if(!gJournalPath.empty())nmb_device_work_stats(gDevice,cacheBefore);
 NmbRenderPipeline *handle=nmb_render_pipeline_new_with_options(gDevice,p,&creation);gTimePipeline.add(pipelineBegan);
 // With diagnostics on: which Metal functions the program Turnip just built for this pipeline belongs to (tu_darwin_last_program gives
 // the vertex and fragment shader hashes of the last program this thread built; the pass records of the frame trace name a pass's
 // heaviest fragment shader by the same hash). One line per fragment hash, at most 512.
 if(handle && diagOn()) {
  static void (*lastProgram)(uint32_t *,uint32_t *)=nullptr;
  static dispatch_once_t lastProgramOnce;
  dispatch_once(&lastProgramOnce,^{
   if(!gLoaderPath.empty()) {
    if(void *turnip=dlopen(gLoaderPath.c_str(),RTLD_NOW|RTLD_NOLOAD))
     lastProgram=(void (*)(uint32_t *,uint32_t *))dlsym(turnip,"tu_darwin_last_program");
   }
  });
  uint32_t vs=0,fs=0;
  if(lastProgram)lastProgram(&vs,&fs);
  if(fs) {
   static std::mutex seenLock;static std::set<uint32_t> seen;
   bool fresh=false;{std::lock_guard<std::mutex> lock(seenLock);fresh=seen.size()<512 && seen.insert(fs).second;}
   if(fresh)os_log(OS_LOG_DEFAULT,"NativeAdrenoMetal shader fs %{public}08x vs %{public}08x | frag %{public}@ vert %{public}@ | %llu us",fs,vs,
                   d.fragmentFunction.name,d.vertexFunction.name,(unsigned long long)(nowUs()-pipelineBegan));
  }
 }
 if(handle && reflection && wantsReflection(options))*reflection=(MTLRenderPipelineReflection *)renderReflection(p,handle);
 delete p;
 std::string cost=gJournalPath.empty()?std::string():NBCost::now().since(costBegan);
 if(!gJournalPath.empty()) {   // what the shader cache did for this making: artifacts found, not found, handed to the directory
  uint64_t after[10]={};nmb_device_work_stats(gDevice,after);
  char text[96];snprintf(text,sizeof text," cache hit=%llu miss=%llu wr=%llu",(unsigned long long)(after[7]-cacheBefore[7]),(unsigned long long)(after[8]-cacheBefore[8]),
   (unsigned long long)(after[9]-cacheBefore[9]));
  cost+=text;
 }
 journalRenderPipeline(d,pipelineBegan,handle?nullptr:nmb_last_error(),cost);
 if(!handle) {
  // The tail of the text (what a client's problem row keeps) names the fragment function, the linked functions given and the compiler's
  // state: a missing linked function there is RenderBox's stitched custom_blend, which needs the compiler.
  NSString *why=[NSString stringWithFormat:@"%@ | frag %@ linked %lu stitched %u/%u compiler %s",lastError(),d.fragmentFunction.name,
      (unsigned long)d.fragmentLinkedFunctions.functions.count,gStitchMade.load(),gStitchMade.load()+gStitchFailed.load(),gCompilerLoaded];
  static std::atomic<int> told{0};
  if(told.fetch_add(1)<64)NBLOG(@"native-metal: render pipeline refused: %@",why);else noteProblem([@"render pipeline: " stringByAppendingString:why]);
  if(error)*error=nbError([@"render pipeline: " stringByAppendingString:why]);
  return nil;
 }
 NBRenderPipeline *state=[NBRenderPipeline new];state.handle=handle;state.stateFormat=(uint32_t)d.colorAttachments[0].pixelFormat;
 const uint32_t builtSamples=(uint32_t)(singleSample()?1:(d.rasterSampleCount?:1));
 state.rasterSamples=builtSamples;
 if(const uint32_t cap=largeMsaaCap();cap && builtSamples==4)[state configureCappedMsaa:cap options:options descriptor:d];
 state.glClip=d.vertexFunction && objc_getAssociatedObject(d.vertexFunction,sel_registerName("nbGLESIRBlob"))!=nil;gPipelines++;if(error)*error=nil;
 if(!isRenderServer() && gDrawTraceArmed.load(std::memory_order_relaxed)){std::array<uint32_t,31> strides{};state.traceInfo=pipelineTraceInfo(d,strides);state.traceStrides=strides;}
 if(dumpRange().first)state.dumpInfo=renderDumpInfo(d);
 return (id<MTLRenderPipelineState>)state;
}
// The asynchronous forms make the pipeline on the caller's thread and call the handler before returning, as the library's
// newFunctionWithName:constantValues:completionHandler: does (RenderBox's pipeline loader, Core Image's bilateral solver).
// A tile pipeline (MTLTileRenderPipelineDescriptor): the runtime compiles the tile function as a compute kernel under the descriptor's
// colour formats; a render encoder dispatches it per tile of its pass.
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                                                          reflection:(MTLRenderPipelineReflection **)reflection error:(NSError **)error {
 if(reflection)*reflection=nil;
 NBFunction *tile=[(id)d.tileFunction isKindOfClass:[NBFunction class]]?(NBFunction *)d.tileFunction:nil;
 if(!tile){if(error)*error=nbError(@"tile pipeline: foreign or missing tile function");return nil;}
 NmbTilePipelineDescriptor p={};
 p.tile=tile.handle;
 for(unsigned i=0;i<8;i++)p.formats[i]=d.colorAttachments[i].pixelFormat;
 p.samples=singleSample()?1:d.rasterSampleCount;
 p.threadgroup_matches_tile=d.threadgroupSizeMatchesTileSize;
 p.max_threads=d.maxTotalThreadsPerThreadgroup;
 p.max_call_stack_depth=d.maxCallStackDepth;
 p.adding_binary_functions=d.supportAddingBinaryFunctions;
 for(unsigned i=0;i<31;i++)p.mutability[i]=d.tileBuffers[i].mutability;
 std::vector<NmbFunction *> linkedStore,privateStore,binaryStore;
 std::vector<NmbDynamicLibrary *> preloadedStore;
 MTLLinkedFunctions *linked=d.linkedFunctions;
 if(!linkedHandles(linked.functions,linkedStore) || !linkedHandles(linked.privateFunctions,privateStore) ||
    !linkedHandles(linked.binaryFunctions,binaryStore)) {
  if(error)*error=nbError(@"tile pipeline: foreign linked function");return nil;
 }
 if(!dynamicLibraryHandles(d.preloadedLibraries,preloadedStore)) {
  if(error)*error=nbError(@"tile pipeline: foreign dynamic library");return nil;
 }
 p.linked=linkedStore.data();p.linked_count=linkedStore.size();
 p.private_linked=privateStore.data();p.private_linked_count=privateStore.size();
 p.binary_linked=binaryStore.data();p.binary_linked_count=binaryStore.size();
 p.preloaded=preloadedStore.data();p.preloaded_count=preloadedStore.size();
 std::vector<NmbBinaryArchive *> archives;
 if(!pipelineArchives(d.binaryArchives,archives,error))return nil;
 const NmbPipelineOptions creation={(uint64_t)options,archives.data(),archives.size()};
 const uint64_t began=nowUs();
 NmbRenderPipeline *handle=nmb_tile_pipeline_new(gDevice,&p,&creation);gTimePipeline.add(began);
 if(!handle) {
  NSString *why=[NSString stringWithFormat:@"%@ | tile %@",lastError(),tile.name];
  static std::atomic<int> told{0};
  if(told.fetch_add(1)<64)NBLOG(@"native-metal: tile pipeline refused: %@",why);else noteProblem([@"tile pipeline: " stringByAppendingString:why]);
  if(error)*error=nbError([@"tile pipeline: " stringByAppendingString:why]);
  return nil;
 }
 NBRenderPipeline *state=[NBRenderPipeline new];state.handle=handle;state.stateFormat=(uint32_t)d.colorAttachments[0].pixelFormat;
 const uint32_t builtSamples=(uint32_t)(singleSample()?1:(d.rasterSampleCount?:1));
 state.rasterSamples=builtSamples;
 if(const uint32_t cap=largeMsaaCap();cap && builtSamples==4)[state configureCappedMsaa:cap options:options descriptor:d];
 gPipelines++;gTilePipelines++;if(error)*error=nil;
 return (id<MTLRenderPipelineState>)state;
}
- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
 MTLTileRenderPipelineDescriptor *snap=[d respondsToSelector:@selector(copyWithZone:)]?[d copy]:d;
 MTLNewRenderPipelineStateWithReflectionCompletionHandler cb=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;MTLRenderPipelineReflection *reflection=nil;
  id<MTLRenderPipelineState> state=[(id<MTLDevice>)self newRenderPipelineStateWithTileDescriptor:snap options:options reflection:&reflection error:&error];
  if(cb)cb(state,reflection,error);
 });
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {
 if(reflection)*reflection=nil;
 auto *p=new NBMeshDescriptor();
 if(!meshDescriptor(d,p,error)){delete p;return nil;}
 std::vector<NmbBinaryArchive *> archives;
 if(!pipelineArchives(d.binaryArchives,archives,error)){delete p;return nil;}
 const NmbPipelineOptions creation={(uint64_t)options,archives.data(),archives.size()};
 const uint64_t began=nowUs();
 NmbRenderPipeline *handle=nmb_mesh_pipeline_new(gDevice,p,&creation);
 gTimePipeline.add(began);
 if(handle && reflection && wantsReflection(options))*reflection=(MTLRenderPipelineReflection *)meshReflection(p);
 delete p;
 if(!handle) {
  NSString *why=[NSString stringWithFormat:@"%@ | obj %@ mesh %@ frag %@",lastError(),
                 d.objectFunction.name?:@"-",d.meshFunction.name?:@"-",d.fragmentFunction.name?:@"-"];
  static std::atomic<int> told{0};
  if(told.fetch_add(1)<64)NBLOG(@"native-metal: mesh pipeline refused: %@",why);else noteProblem([@"mesh pipeline: " stringByAppendingString:why]);
  if(error)*error=nbError([@"mesh pipeline: " stringByAppendingString:why]);
  return nil;
 }
 NBRenderPipeline *state=[NBRenderPipeline new];state.handle=handle;state.label=d.label;state.stateFormat=(uint32_t)d.colorAttachments[0].pixelFormat;
 const uint32_t builtSamples=(uint32_t)(singleSample()?1:(d.rasterSampleCount?:1));
 state.rasterSamples=builtSamples;
 if(const uint32_t cap=largeMsaaCap();cap && builtSamples==4)[state configureCappedMsaa:cap options:options descriptor:d];
 gPipelines++;if(error)*error=nil;
 return (id<MTLRenderPipelineState>)state;
}
- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
 MTLMeshRenderPipelineDescriptor *snap=[d respondsToSelector:@selector(copyWithZone:)]?[d copy]:d;
 MTLNewRenderPipelineStateWithReflectionCompletionHandler cb=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;MTLRenderPipelineReflection *reflection=nil;
  id<MTLRenderPipelineState> state=[(id<MTLDevice>)self newRenderPipelineStateWithMeshDescriptor:snap options:options reflection:&reflection error:&error];
  if(cb)cb(state,reflection,error);
 });
}
- (id<MTLResidencySet>)newResidencySetWithDescriptor:(MTLResidencySetDescriptor *)desc error:(NSError **)error {
 if(!desc) {
  if(error)*error=nbError(@"nil residency set descriptor");
  return nil;
 }
 NBResidencySet *set=[[NBResidencySet alloc] initWithCapacity:desc.initialCapacity];
 set.label=desc.label;
 if(error)*error=nil;
 return (id<MTLResidencySet>)set;
}
- (NSArray<id<MTLCounterSet>> *)counterSets {
 return @[(id<MTLCounterSet>)nbTimestampCounterSet()];
}
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint {
 switch(samplingPoint) {
  case MTLCounterSamplingPointAtStageBoundary:
  case MTLCounterSamplingPointAtDrawBoundary:
  case MTLCounterSamplingPointAtDispatchBoundary:
  case MTLCounterSamplingPointAtBlitBoundary:
   return YES;
  default:
   return NO;
 }
}
- (id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)descriptor error:(NSError **)error {
 auto failCounter=[&](MTLCounterSampleBufferError code,NSString *msg)->id<MTLCounterSampleBuffer> {
  if(error)*error=[NSError errorWithDomain:MTLCounterErrorDomain code:code userInfo:@{NSLocalizedDescriptionKey:msg}];
  return nil;
 };
 if(!descriptor)return failCounter(MTLCounterSampleBufferErrorInvalid,@"nil counter sample buffer descriptor");
 if(!descriptor.counterSet || ![descriptor.counterSet.name isEqualToString:MTLCommonCounterSetTimestamp])
  return failCounter(MTLCounterSampleBufferErrorInvalid,@"unsupported counterSet (only MTLCommonCounterSetTimestamp is supported)");
 if(descriptor.storageMode!=MTLStorageModeShared && descriptor.storageMode!=MTLStorageModePrivate)
  return failCounter(MTLCounterSampleBufferErrorInvalid,@"unsupported counter sample buffer storageMode");
 if(descriptor.sampleCount==0 || descriptor.sampleCount>(1u<<20))
  return failCounter(MTLCounterSampleBufferErrorInvalid,@"invalid counter sampleCount");
 NBCounterSampleBuffer *sb=[[NBCounterSampleBuffer alloc] initWithSampleCount:descriptor.sampleCount
                                                                  storageMode:descriptor.storageMode
                                                                        label:descriptor.label];
 if(error)*error=nil;
 return (id<MTLCounterSampleBuffer>)sb;
}
- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp {
 uint64_t cpu=0,gpu=0;
 if(!gDevice || !nmb_device_sample_timestamps(gDevice,&cpu,&gpu)) {
  const uint64_t fallback=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
  cpu=fallback;gpu=fallback;
 }
 if(cpuTimestamp)*cpuTimestamp=(MTLTimestamp)cpu;
 if(gpuTimestamp)*gpuTimestamp=(MTLTimestamp)gpu;
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
 MTLRenderPipelineDescriptor *snap=[d respondsToSelector:@selector(copyWithZone:)]?[d copy]:d;
 MTLNewRenderPipelineStateCompletionHandler cb=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;id<MTLRenderPipelineState> state=[(id<MTLDevice>)self newRenderPipelineStateWithDescriptor:snap error:&error];
  if(cb)cb(state,error);
 });
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
 MTLRenderPipelineDescriptor *snap=[d respondsToSelector:@selector(copyWithZone:)]?[d copy]:d;
 MTLNewRenderPipelineStateWithReflectionCompletionHandler cb=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;MTLRenderPipelineReflection *reflection=nil;
  id<MTLRenderPipelineState> state=[(id<MTLDevice>)self newRenderPipelineStateWithDescriptor:snap options:options reflection:&reflection error:&error];
  if(cb)cb(state,reflection,error);
 });
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
 MTLNewComputePipelineStateCompletionHandler cb=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;id<MTLComputePipelineState> state=[(id<MTLDevice>)self newComputePipelineStateWithFunction:function error:&error];
  if(cb)cb(state,error);
 });
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
 MTLNewComputePipelineStateWithReflectionCompletionHandler cb=[handler copy];
 nbcompile::pool().enqueuePipeline(nbcompile::kPriorityAsync,^{
  NSError *error=nil;MTLComputePipelineReflection *reflection=nil;
  id<MTLComputePipelineState> state=[(id<MTLDevice>)self newComputePipelineStateWithFunction:function options:options reflection:&reflection error:&error];
  if(cb)cb(state,reflection,error);
 });
}
// SPI: a precompiled pipeline library (RenderBox.framework/default.pipelinelib) holds Apple GPU binaries. None is opened; the caller logs the
// error and builds its pipelines from the shader library instead (RB::Device::render_pipeline_state).
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error {
 if(error)*error=nbError([NSString stringWithFormat:@"no pipeline library on this GPU: %@",path.lastPathComponent]);
 return nil;
}
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)d error:(NSError **)error {
 if(d.url && !d.url.isFileURL){if(error)*error=nbError(@"a file URL is required");return nil;}
 // SPI (QuartzCore MetalContext): private descriptor option 0x20 probes an Apple AGX precompiled binary
 // archive embedded in a system .metallib (e.g. QuartzCore.framework/default.metallib). Like
 // newPipelineLibraryWithFilePath: above, refuse it so QuartzCore does not mistake an empty archive for
 // precompiled AGX machine code and blast unsupported Apple4+ RasterOrderGroups shaders in warmup_shaders().
 if(d.url && [d.url.pathExtension.lowercaseString isEqualToString:@"metallib"]){
  SEL optSel=sel_registerName("options");
  if([d respondsToSelector:optSel]){
   const NSUInteger opts=((NSUInteger (*)(id,SEL))objc_msgSend)(d,optSel);
   if((opts & 0x20u)!=0){
    if(error)*error=nbError([NSString stringWithFormat:@"no precompiled binary archive in metallib on this GPU: %@",d.url.lastPathComponent]);
    return nil;
   }
  }
 }
 NmbBinaryArchive *handle=nmb_binary_archive_new(gDevice,d.url?d.url.fileSystemRepresentation:nullptr);
 if(!handle)return failWith<id<MTLBinaryArchive>>(error,@"binary archive",nil);
 NBBinaryArchive *archive=[NBBinaryArchive new];archive.handle=handle;if(error)*error=nil;return (id<MTLBinaryArchive>)archive;
}
- (NSUInteger)requiredLinearTextureBytesPerRowForDescriptor:(MTLTextureDescriptor *)d {
 const uint64_t row=nmb_device_linear_bytes_per_row(gDevice,d.pixelFormat,d.width);
 if(!row)NBLOG(@"native-metal: requiredLinearTextureBytesPerRow: %@",lastError());
 return row;
}
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)d {
 NmbSamplerDescriptor s={(uint64_t)d.minFilter,(uint64_t)d.magFilter,(uint64_t)d.mipFilter,(uint64_t)d.sAddressMode,(uint64_t)d.tAddressMode,(uint64_t)d.rAddressMode,
     (uint64_t)d.borderColor,(uint64_t)d.normalizedCoordinates,d.maxAnisotropy,(uint64_t)d.compareFunction,(uint64_t)d.lodAverage,d.lodMinClamp,d.lodMaxClamp};
 NmbSampler *handle=nmb_sampler_new(gDevice,&s);
 if(!handle){NBLOG(@"native-metal: sampler refused: %@",lastError());return nil;}
 NBSampler *sampler=[NBSampler new];sampler.handle=handle;sampler.descriptor=s;return (id<MTLSamplerState>)sampler;
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)d {
 auto face=[](MTLStencilDescriptor *s)->NmbStencil {
  return {(uint64_t)s.stencilCompareFunction,(uint64_t)s.stencilFailureOperation,(uint64_t)s.depthFailureOperation,(uint64_t)s.depthStencilPassOperation,s.readMask,s.writeMask};
 };
 NmbDepthStencilDescriptor s={(uint64_t)d.depthCompareFunction,(uint64_t)d.depthWriteEnabled,face(d.frontFaceStencil),face(d.backFaceStencil)};
 NmbDepthStencil *handle=nmb_depth_stencil_new(gDevice,&s);
 if(!handle){NBLOG(@"native-metal: depth/stencil state refused: %@",lastError());return nil;}
 NBDepthStencil *state=[NBDepthStencil new];state.handle=handle;
 if(!isRenderServer() && gDrawTraceArmed.load(std::memory_order_relaxed)) {   // bd# lines: compare, write; each face's stencil compare, fail/depth-fail/pass ops, read/write masks
  MTLStencilDescriptor *f=d.frontFaceStencil,*b=d.backFaceStencil;
  state.traceInfo=[NSString stringWithFormat:@"dc%lu dw%d sf c%lu o%lu,%lu,%lu m%x/%x sb c%lu o%lu,%lu,%lu m%x/%x",(unsigned long)d.depthCompareFunction,
   d.depthWriteEnabled,(unsigned long)f.stencilCompareFunction,(unsigned long)f.stencilFailureOperation,(unsigned long)f.depthFailureOperation,
   (unsigned long)f.depthStencilPassOperation,f.readMask,f.writeMask,(unsigned long)b.stencilCompareFunction,(unsigned long)b.stencilFailureOperation,
   (unsigned long)b.depthFailureOperation,(unsigned long)b.depthStencilPassOperation,b.readMask,b.writeMask];
 }
 if(dumpRange().first)state.dumpInfo=[NSString stringWithFormat:@"compare %lu write %d%@",(unsigned long)d.depthCompareFunction,d.depthWriteEnabled,
                                      d.frontFaceStencil.stencilCompareFunction!=MTLCompareFunctionAlways || d.frontFaceStencil.depthStencilPassOperation?@" stencil":@""];
 return (id<MTLDepthStencilState>)state;
}
@end

// The device queries the runtime answers (nmb_device_answer_selector), as methods of the device class. One without an argument is read once
// and installed only where the device has an answer of its own; one with an argument asks the runtime once per argument and keeps the answer
// (every answer is a fixed property of the device; QuartzCore asks thousands a second while the screen moves), and a refusal answers 0/NO
// with the reason logged once.
static std::unordered_map<SEL,uint64_t> gAnswers;
static NSUInteger countAnswer(id,SEL cmd) {return (NSUInteger)gAnswers.at(cmd);}
static BOOL flagAnswer(id,SEL cmd) {return gAnswers.at(cmd)!=0;}
// Diagnostic A/B switch, read when the process starts: ask the runtime on every call again.
static const bool gNoAnswerCache=access("/private/var/ngpu/debug/no-answer-cache",F_OK)==0;
static uint64_t askAnswer(SEL cmd,NSUInteger arg) {
 static std::mutex lock;
 static std::unordered_map<SEL,std::unordered_map<NSUInteger,uint64_t>> kept;
 if(!gNoAnswerCache) {std::lock_guard<std::mutex> hold(lock);
  auto answers=kept.find(cmd);
  if(answers!=kept.end()){auto answer=answers->second.find(arg);if(answer!=answers->second.end())return answer->second;}}
 uint64_t value=0;
 if(!nmb_device_answer(gDevice,sel_getName(cmd),arg,&value)){NBLOG(@"native-metal: %s(%lu): %@",sel_getName(cmd),(unsigned long)arg,lastError());value=0;}
 if(gNoAnswerCache)return value;
 std::lock_guard<std::mutex> hold(lock);
 kept[cmd][arg]=value;
 return value;
}
static NSUInteger countArgAnswer(id,SEL cmd,NSUInteger arg) {return (NSUInteger)askAnswer(cmd,arg);}
static BOOL flagArgAnswer(id,SEL cmd,NSUInteger arg) {return askAnswer(cmd,arg)!=0;}
// The base class keeps its limits in one plain structure inside the device object ([device limits] returns its address) and its own getters
// read their fields from it. This device answers the getters itself, but macOS's IconRendering reads the 2D texture bounds from the structure:
// finding 0 x 0 it treated every icon texture as too large ("Attempting to create too large MTLTexture (max: 0x0)"), and iconservicesagent
// grew to 450 MB within seconds, was killed for it and started again, without end (sheng macOS run49).
// The original initLimits fills the structure from an Apple GPU table. Here every field a base getter reads gets the answer this device
// gives for the same selector: the field is found by writing a marker into the structure and calling the base class's getter, so no
// offset of any OS version is assumed. A selector whose base getter does not read one field of it is left alone; fields without an answer stay 0.
static void fillBaseLimits(id device) {
 Class base=objc_getClass("_MTLDevice");
 SEL limitsSel=sel_registerName("limits");
 if(!base || !device || ![device isKindOfClass:base] || !class_getInstanceMethod(base,limitsSel))return;
 uint8_t *limits=((uint8_t *(*)(id,SEL))objc_msgSend)(device,limitsSel);
 const ptrdiff_t at=limits-(uint8_t *)(__bridge void *)device;
 const ptrdiff_t instance=(ptrdiff_t)class_getInstanceSize(base);
 if(!limits || at<=0 || at>=instance)return;
 // The structure ends where the next instance variable of the base class begins.
 ptrdiff_t end=instance;bool found=false;
 unsigned count=0;Ivar *ivars=class_copyIvarList(base,&count);
 for(unsigned i=0;i<count;i++) {
  const ptrdiff_t offset=ivar_getOffset(ivars[i]);
  if(offset==at)found=true;
  else if(offset>at && offset<end)end=offset;
 }
 free(ivars);
 if(!found || end-at<8)return;
 const size_t size=(size_t)(end-at);
 unsigned filled=0;
 for(const auto &answer:gAnswers) {
  const char *name=sel_getName(answer.first);
  if(strncmp(name,"max",3) && strncmp(name,"min",3))continue;
  Method own=class_getInstanceMethod(object_getClass(device),answer.first),original=class_getInstanceMethod(base,answer.first);
  if(!own || !original || method_getTypeEncoding(own)[0]!='Q' || method_getNumberOfArguments(original)!=2)continue;
  NSUInteger (*getter)(id,SEL)=(NSUInteger (*)(id,SEL))method_getImplementation(original);
  for(size_t offset=0;offset+4<=size;offset+=4) {
   uint32_t saved;memcpy(&saved,limits+offset,4);
   const uint32_t marker=0x5a17c000u|(uint32_t)(offset&0xfff);
   memcpy(limits+offset,&marker,4);
   const NSUInteger seen=getter(device,answer.first);
   memcpy(limits+offset,&saved,4);
   if((uint32_t)seen!=marker || (seen>>32)!=0)continue;
   // A 64-bit field also reads the next four bytes.
   bool wide=false;
   if(offset+8<=size) {
    uint32_t next,one=1;memcpy(&next,limits+offset+4,4);
    memcpy(limits+offset,&marker,4);memcpy(limits+offset+4,&one,4);
    wide=(getter(device,answer.first)>>32)==1;
    memcpy(limits+offset,&saved,4);memcpy(limits+offset+4,&next,4);
   }
   const uint64_t value=answer.second;
   if(wide)memcpy(limits+offset,&value,8);
   else {const uint32_t narrow=value>UINT32_MAX?UINT32_MAX:(uint32_t)value;memcpy(limits+offset,&narrow,4);}
   ++filled;
   break;
  }
 }
 // A log line, not a problem: as a problem it stood in every client's one problem row in place of the client's own refusal.
 GLOG(@"native-metal: base limits: %u fields of %zu bytes filled from the device's answers",filled,size);
}
static void installAnswers(Class cls) {
 uint32_t kind=0;
 for(size_t i=0;const char *name=nmb_device_answer_selector(i,&kind);i++) {
  SEL sel=sel_registerName(name);uint64_t value=0;
  switch(kind) {
  case NMB_ANSWER_COUNT: case NMB_ANSWER_FLAG:
   if(!nmb_device_answer(gDevice,name,0,&value)){NBLOG(@"native-metal: no device answer: %@",lastError());continue;}
   // Uniformly report supportsExtendedXR10Formats = NO across ALL processes (zero process-name filtering):
   // metal2vulkan's emulated XR10 compressed blit and 'b3a8' two-plane stride heuristics corrupt wide-color UIKit/CA views.
   if(!strcmp(name,"supportsExtendedXR10Formats")) value=0;
   if(!strcmp(name,"supportsRaytracing") || !strcmp(name,"supportsRaytracingFromRender") || !strcmp(name,"supportsPrimitiveMotionBlur")) value=0;
   gAnswers[sel]=value;
   class_addMethod(cls,sel,kind==NMB_ANSWER_COUNT?(IMP)countAnswer:(IMP)flagAnswer,kind==NMB_ANSWER_COUNT?"Q16@0:8":"B16@0:8");
   break;
  case NMB_ANSWER_COUNT_ARG: class_addMethod(cls,sel,(IMP)countArgAnswer,"Q24@0:8Q16");break;
  case NMB_ANSWER_FLAG_ARG: class_addMethod(cls,sel,(IMP)flagArgAnswer,"B24@0:8Q16");break;
  }
 }
 // Answers the runtime does not give. maxFramebufferStorageBits: the bits one pixel of all colour attachments may take (Metal's
 // feature table: 512 for Apple4/Apple5 families; raised from 256 in v30 Tier 1). AppleMetalGLRenderer's GLDFramebufferRec::updateState
 // refuses a framebuffer whose attachments need more; unanswered, the base class read 0 from its limits and every OpenGL ES framebuffer
 // was GL_FRAMEBUFFER_UNSUPPORTED. fillBaseLimits writes it into the base class's limits as well (other readers go there directly).
 static const std::pair<const char *,uint64_t> frontendCounts[]={{"maxFramebufferStorageBits",512}};
 for(const auto &[name,value]:frontendCounts) {
  SEL sel=sel_registerName(name);
  if(gAnswers.count(sel))continue;
  gAnswers[sel]=value;
  class_addMethod(cls,sel,(IMP)countAnswer,"Q16@0:8");
 }
}

// With metal-flow= set (NATIVE_METAL_FLOW), the warm pass and work placement counts go to os_log every ten seconds when they changed.
static void logFlowCounts() {
 const char *setting=getenv("NATIVE_METAL_FLOW");
 if(!setting)return;
 const int on=strcmp(setting,"0")!=0;
 static dispatch_source_t timer;
 timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
 dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,10*NSEC_PER_SEC),10*NSEC_PER_SEC,2*NSEC_PER_SEC);
 dispatch_source_set_event_handler(timer,^{
  static uint64_t last[8];
  uint64_t c[8]={};
  if(!nmb_device_flow_counts(gDevice,c) || !memcmp(c,last,sizeof c))return;
  memcpy(last,c,sizeof c);
  os_log(OS_LOG_DEFAULT,"FL flow=%d w %llu/%llu/%llu %lluK cm %llu/%llu lw %llu le %llu",on,(unsigned long long)c[0],(unsigned long long)c[1],
   (unsigned long long)c[2],(unsigned long long)(c[3]>>10),(unsigned long long)c[4],(unsigned long long)c[5],(unsigned long long)c[6],(unsigned long long)c[7]);
 });
 dispatch_resume(timer);
}

// With diag=1, a process other than the render server (which has the telemetry table) writes what it compiled to the system log
// every 30 s while that changes: pipeline states, libraries and compiler requests made with their total and longest times, the
// driver pipelines made (in all, at a state's creation, at a draw or dispatch) and the driver's time in them, the shader cache's
// hits, misses and writes, and the MiB of the runtime's pooled, kept and dedicated blocks. One line a process, so a boot's log
// says which app compiled how much at first use.
static void logClientWork() {
 if(!diagOn() || isRenderServer())return;
 static dispatch_source_t timer;
 timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
 dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,30*NSEC_PER_SEC),30*NSEC_PER_SEC,5*NSEC_PER_SEC);
 dispatch_source_set_event_handler(timer,^{
  static uint64_t last[3];
  uint64_t vp[8]={},work[10]={},mc[10]={},sy[4]={};
  if(!nmb_device_pipeline_counts(gDevice,vp))return;
  (void)nmb_system_cache_counts(sy);
  const uint64_t now[3]={gTimePipeline.count.load(),gTimeCompile.count.load()+gCompileCached.load(),vp[0]};
  if(!memcmp(now,last,sizeof now))return;
  memcpy(last,now,sizeof now);
  (void)nmb_device_work_stats(gDevice,work);(void)nmb_device_memory_counts(gDevice,mc);
  os_log(OS_LOG_DEFAULT,"NativeAdrenoMetal work: pipeline %llu/%llums/%llums library %llu/%llums compile %llu/%llums cached %llu | vk %llu "
   "create %llu/%llu step %llu drv %llu+%llums | cache hit %llu miss %llu wr %llu | system %llu/%lluK rej %llu refused %llu replies %llu | "
   "mem %llu/%llu/%lluM | problems %llu",
   (unsigned long long)gTimePipeline.count.load(),(unsigned long long)(gTimePipeline.total.load()/1000),
   (unsigned long long)(gTimePipeline.slowest.load()/1000),(unsigned long long)gTimeLibrary.count.load(),
   (unsigned long long)(gTimeLibrary.total.load()/1000),(unsigned long long)gTimeCompile.count.load(),
   (unsigned long long)(gTimeCompile.total.load()/1000),(unsigned long long)gCompileCached.load(),(unsigned long long)vp[0],
   (unsigned long long)vp[1],(unsigned long long)vp[2],(unsigned long long)vp[3],(unsigned long long)(vp[4]/1000000),
   (unsigned long long)(vp[5]/1000000),(unsigned long long)work[7],(unsigned long long)work[8],(unsigned long long)work[9],
   (unsigned long long)sy[0],(unsigned long long)(sy[3]>>10),(unsigned long long)sy[1],(unsigned long long)sy[2],
   (unsigned long long)gCompileSystem.load(),
   (unsigned long long)(mc[0]>>20),(unsigned long long)(mc[2]>>20),(unsigned long long)(mc[3]>>20),(unsigned long long)gProblems.load());
 });
 dispatch_resume(timer);
}

// With diag=1, a process other than the render server also writes where its GPU memory is each time the runtime's blocks pass the
// next power of two from 64 MiB up: a process the kernel ends within seconds of its start (iconservicesagent, which reached
// 450 to 700 MiB of blocks in 2 to 6 s) never reaches the 30 s line above. The line separates what only this stack keeps from what
// the process holds: the bytes of the pooled blocks against the bytes placed in them (the rest is room the pools keep and
// fragmentation), the kept empty blocks, the dedicated blocks and the imports; then what the process declared discardable
// (setPurgeableState:, notePurgeable): requests on buffers, textures and heaps, the bytes volatile and empty now, ever made so,
// made non-volatile again, and the largest such object; then what was done with it (nmb_device_purge_counts): the bytes discarded
// now, discarded at memory pressure and by age so far, placed again by a NonVolatile request and by another use, and those never
// discardable because a CPU pointer or GPU address was handed out. RenderBox keeps its recycled buffers, textures and heaps volatile. At most one line per doubling: a
// 250 ms check that writes nothing else.
static void logClientMemory() {
 if(!diagOn() || isRenderServer())return;
 static dispatch_source_t timer;
 timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));
 dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,250*NSEC_PER_MSEC),250*NSEC_PER_MSEC,100*NSEC_PER_MSEC);
 dispatch_source_set_event_handler(timer,^{
  static uint64_t next=64ull<<20;
  uint64_t mc[10]={},pg[16]={};
  if(!nmb_device_memory_counts(gDevice,mc))return;
  const uint64_t blocks=mc[0]+mc[2]+mc[3];
  if(blocks<next)return;
  while(next<=blocks)next<<=1;
  (void)nmb_device_purge_counts(gDevice,pg);
  os_log(OS_LOG_DEFAULT,"NativeAdrenoMetal memory: pooled %lluM placed %lluM empty %lluM dedicated %lluM imported %lluM blocks %llu+%llu | "
   "purgeable req %llu/%llu/%llu volatile %lluM empty %lluM ever %lluM back %lluM largest %lluK | "
   "discarded %lluM pressure %lluM age %lluM again %lluM use %lluM pinned %lluM",
   (unsigned long long)(mc[0]>>20),(unsigned long long)(mc[1]>>20),(unsigned long long)(mc[2]>>20),(unsigned long long)(mc[3]>>20),
   (unsigned long long)(mc[4]>>20),(unsigned long long)mc[6],(unsigned long long)mc[7],
   (unsigned long long)gPurgeable[0].load(),(unsigned long long)gPurgeable[1].load(),(unsigned long long)gPurgeable[2].load(),
   (unsigned long long)(gPurgeable[3].load()>>20),(unsigned long long)(gPurgeable[4].load()>>20),
   (unsigned long long)(gPurgeable[5].load()>>20),(unsigned long long)(gPurgeable[6].load()>>20),
   (unsigned long long)(gPurgeable[7].load()>>10),
   (unsigned long long)(pg[9]>>20),(unsigned long long)(pg[1]>>20),(unsigned long long)(pg[3]>>20),
   (unsigned long long)(pg[5]>>20),(unsigned long long)(pg[7]>>20),(unsigned long long)(pg[11]>>20));
 });
 dispatch_resume(timer);
}

extern "C" bool native_bridge_metal_system_cache(const char *reader,const uint32_t *owners,unsigned count,bool writer) {
 if(gDeviceObject)return false;
 nmb_cache_readable_by_all(writer);
 gSystemCacheState=writer?2:0;gSystemCacheText=writer?"filled here":"";
 if(writer || !reader){(void)nmb_system_cache_open(nullptr,nullptr,0);return writer;}
 if(nmb_system_cache_open(reader,owners,count)){gSystemCacheState=1;gSystemCacheText=reader;return true;}
 gSystemCacheState=3;gSystemCacheText=nmb_last_error();
 return false;
}
// Whether the cache directory the device opens in survives a boot (the SD row): its files and bytes as the device opens (fts, at most
// 200000 entries), the builds under its v1/, and a stamp file the render server rewrites at each open: how many opens it counted and
// the boot session that wrote it last. A stamp of another boot with files 0 is a directory emptied between boots; no stamp, a new one.
static std::mutex gCacheDirMu;
static std::string gCacheDirReport;
static std::string gCacheTries;   // what each cache directory candidate came to (the plugin's device open), the SDb row
extern "C" void native_bridge_metal_cache_tries(const char *text) {if(text)gCacheTries=text;}
static void noteCacheDirectory(const std::string &root) {
 uint64_t files=0,bytes=0,builds=0;
 const bool surveyed=diagOn();
 if(surveyed) {
  char *paths[]={const_cast<char *>(root.c_str()),nullptr};
  if(FTS *fts=fts_open(paths,FTS_PHYSICAL|FTS_NOCHDIR|FTS_XDEV,nullptr)) {
   while(FTSENT *e=fts_read(fts)) {
    if(e->fts_info==FTS_F){files++;bytes+=(uint64_t)e->fts_statp->st_size;}
    if(e->fts_info==FTS_D && e->fts_level==2 && e->fts_parent && !strcmp(e->fts_parent->fts_name,"v1"))builds++;
    if(files+builds>=200000)break;
   }
   fts_close(fts);
  }
 }
 char boot[40]={};size_t size=sizeof boot-1;
 if(sysctlbyname("kern.bootsessionuuid",boot,&size,nullptr,0))strlcpy(boot,"unknown",sizeof boot);
 const std::string stamp=root+"/elden-boot-stamp";
 char prev[40]={};unsigned opens=0;
 if(FILE *f=fopen(stamp.c_str(),"r")){if(fscanf(f,"%u %39s",&opens,prev)!=2){opens=0;prev[0]=0;}fclose(f);}
 bool wrote=false;
 if(FILE *f=fopen(stamp.c_str(),"w")){wrote=fprintf(f,"%u %s\n",opens+1,boot)>0;wrote=fclose(f)==0 && wrote;}
 const char *tail=root.size()>34?root.c_str()+root.size()-34:root.c_str();
 char text[200];
 if(surveyed)
  snprintf(text,sizeof text,"SD %s files %llu %lluM v1 %llu | opens %u prev %.8s %s %.8s%s",tail,(unsigned long long)files,
   (unsigned long long)(bytes>>20),(unsigned long long)builds,opens,prev[0]?prev:"none",strncmp(prev,boot,36)?"!=":"==",boot,
   wrote?"":" stamp-unwritten");
 else
  snprintf(text,sizeof text,"SD %s unsurveyed | opens %u prev %.8s %s %.8s%s",tail,opens,prev[0]?prev:"none",
   strncmp(prev,boot,36)?"!=":"==",boot,wrote?"":" stamp-unwritten");
 std::lock_guard<std::mutex> lock(gCacheDirMu);
 gCacheDirReport=text;
}
extern "C" id native_bridge_metal_open(const char *loader,const char *cache,uint64_t registryID,void (*missing)(const char *,const char *)) {
 if(gDeviceObject)return gDeviceObject;
 gMissing=missing;gInFlight=[NSMutableSet set];
 if(cache && *cache){configureShaderDiskCache(cache);gCacheRoot=cache;}
 if(!gCacheRoot.empty() && nativeIsRenderServer()) {
  std::string root=gCacheRoot;
  dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_BACKGROUND,0),^{
   noteCacheDirectory(root);
  });
 }
 if(diagOn() && !gCacheRoot.empty() && (nativeIsRenderServer() || getenv("NATIVE_METAL_DUMP_CB"))) {
  const std::string path=gCacheRoot+"/runtime-stderr.log";
  const int fd=open(path.c_str(),O_WRONLY|O_CREAT|(nativeIsRenderServer()?O_APPEND:O_TRUNC)|O_CLOEXEC|O_NOFOLLOW,0600);
  if(fd>=0) {
   dprintf(fd,"native-metal runtime stderr boot=%s pid=%d\n",getenv("NATIVE_METAL_BOOT_SESSION")?:"unknown",getpid());
   if(fd!=STDERR_FILENO){dup2(fd,STDERR_FILENO);close(fd);}
  }
 }
 gDevice=nmb_device_open(loader,cache);
 if(loader)gLoaderPath=loader;
 if(loader)if(void *lib=dlopen(loader,RTLD_NOW|RTLD_NOLOAD))nmb_set_driver_refusal_reader((size_t (*)(char *,size_t))dlsym(lib,"tu_darwin_last_refusal"));
 if(diagOn() && loader) {
  if(gpuTraceOn())if(void *library=dlopen(loader,RTLD_NOW|RTLD_NOLOAD))
   gFrameTransport=(bool (*)(uint32_t,const void *,uint32_t))dlsym(library,"tu_darwin_frame_diagnostic");
  nmb_gpu_diagnostic_hook(frameRuntime);
 }
 if(!gDevice){NBLOG(@"native-metal: device refused: %s",nmb_last_error());return nil;}
 watchImportPressure();
 logFlowCounts();
 logClientWork();
 logClientMemory();
 // Where this process's pipeline cache is and whose it is: a cache serves the processes of its user that may write its directory.
 // Then the system layer: read from its directory, filled by this process, refused with the level and why, or not named.
 if(diagOn() || logGpuOn()) {
  static const char *const kStates[]={"none","read","filled","refused"};
  os_log(OS_LOG_DEFAULT,"NativeAdrenoMetal cache: %{public}s uid %d system %{public}s %{public}s",cache?cache:"none",(int)getuid(),
   kStates[gSystemCacheState],gSystemCacheText.c_str());
 }
 if(cache && logGpuOn()) {
  // The render server's journal lies beside its frame trace where that directory exists (macOS: the test run reads it back from there).
  std::string directory=cache;
  if(nativeIsRenderServer() && (mkdir("/private/var/tmp/NativeAdrenoMetal.trace",0755)==0 || errno==EEXIST) &&
     access("/private/var/tmp/NativeAdrenoMetal.trace",W_OK)==0)directory="/private/var/tmp/NativeAdrenoMetal.trace";
  gJournalPath=directory+"/pipelines-"+std::to_string(getpid())+".log";gJournalBegan=nowUs();
  if(directory!=cache)unlink(gJournalPath.c_str());   // one boot's journal: the render server has the same pid at every boot
 }
 char name[128]={};nmb_device_name(gDevice,name,sizeof name);gName=[NSString stringWithUTF8String:name];gRegistryID=registryID;
 // The target families supportsFamily: answers true, with the rows of Apple's tables the device does not meet in them (nmb_device_family_waivers).
 {char waived[4096]={};nmb_device_family_waivers(gDevice,waived,sizeof waived);
  for(char *line=waived,*next;*line;line=next){next=strchr(line,'\n');if(next)*next++=0;else next=line+strlen(line);journal(std::string("F ")+line);}}
 Class base=objc_getClass("_MTLDevice");
#if !TARGET_OS_IPHONE
 // Host instrument: on NSObject every selector a client sends that this file lacks reaches the missing hook, instead of the host's
 // own _MTLDevice implementation.
 if(getenv("NMB_DEVICE_BASE_NSOBJECT"))base=[NSObject class];
#endif
#if TARGET_OS_IPHONE
 // The target's base class ABI (iPadOS 17.7.11, 536 bytes): the dynamic subclass adds no instance variables and reads none of the base's,
 // so only 17's size is held to; the arm64e build (iPadOS 27, whose _MTLDevice is larger) needs the class to exist.
#if defined(__arm64e__)
 if(!base){NBLOG(@"native-metal: no _MTLDevice");return nil;}
#else
 if(!base || class_getInstanceSize(base)!=536){NBLOG(@"native-metal: unexpected _MTLDevice ABI");return nil;}
#endif
#endif
 if(!base)base=[NSObject class];
 Class cls=objc_allocateClassPair(base,"NativeBridgeMetalDevice",0);if(!cls)return nil;
 unsigned count=0;Method *methods=class_copyMethodList([NBDeviceMethods class],&count);
 for(unsigned i=0;i<count;i++)class_addMethod(cls,method_getName(methods[i]),method_getImplementation(methods[i]),method_getTypeEncoding(methods[i]));
 free(methods);installAnswers(cls);class_addProtocol(cls,@protocol(MTLDevice));
 // The original registration (_MTLAddDevice) asserts that a plugin's device conforms to Metal's private device protocol as well; the target's own
 // drivers get it from their IOGPU base class. Conformance only answers conformsToProtocol:, the methods are still looked up one by one.
 if(Protocol *spi=objc_getProtocol("MTLDeviceSPI"))class_addProtocol(cls,spi);
{// Clients check the object protocols (MPSCommandBufferImageCache's init returns nil for a command buffer that is not an MTLCommandBuffer).
  static const char *const conformances[][2]={
   {"NBBuffer","MTLBuffer"},{"NBTexture","MTLTexture"},{"NBLibrary","MTLLibrary"},{"NBFunction","MTLFunction"},
   {"NBComputePipeline","MTLComputePipelineState"},{"NBRenderPipeline","MTLRenderPipelineState"},{"NBSampler","MTLSamplerState"},
   {"NBDepthStencil","MTLDepthStencilState"},{"NBEvent","MTLEvent"},{"NBSharedEvent","MTLSharedEvent"},{"NBFence","MTLFence"},
   {"NBQueue","MTLCommandQueue"},{"NBArgumentEncoder","MTLArgumentEncoder"},{"NBIcb","MTLIndirectCommandBuffer"},{"NBIcbRenderCommand","MTLIndirectRenderCommand"},{"NBIcbComputeCommand","MTLIndirectComputeCommand"},{"NBCommandBuffer","MTLCommandBuffer"},{"NBEncoder","MTLCommandEncoder"},
   {"NBComputeEncoder","MTLComputeCommandEncoder"},{"NBRenderEncoder","MTLRenderCommandEncoder"},{"NBBlitEncoder","MTLBlitCommandEncoder"},
   {"NBHeap","MTLHeap"},{"NBBinaryArchive","MTLBinaryArchive"},{"NBDynamicLibrary","MTLDynamicLibrary"},
   {"NBFunctionHandle","MTLFunctionHandle"},{"NBVisibleFunctionTable","MTLVisibleFunctionTable"},
   {"NBRasterizationRateMap","MTLRasterizationRateMap"},
   {"NBBuffer","MTLAllocation"},{"NBTexture","MTLAllocation"},{"NBHeap","MTLAllocation"},
   {"NBIcb","MTLAllocation"},{"NBVisibleFunctionTable","MTLAllocation"},
   {"NBResidencySet","MTLResidencySet"},{"NBCounter","MTLCounter"},
   {"NBTimestampCounterSet","MTLCounterSet"},{"NBCounterSampleBuffer","MTLCounterSampleBuffer"}};
  for(const auto &c:conformances){Class k=objc_getClass(c[0]);Protocol *pr=objc_getProtocol(c[1]);if(k&&pr)class_addProtocol(k,pr);}}
 objc_registerClassPair(cls);
 installSharedEventHandleCoding();
 gDeviceObject=[cls new];
 if(gDeviceObject && iconMetalTrace()) {
  char text[88];
  snprintf(text,sizeof(text),"metal-device %s reg=%llx %.42s",class_getName(cls),(unsigned long long)registryID,name);
  iconMetalText(text);
 }
 return gDeviceObject;
}

// Bare AIR bitcode (no metallib wrapper), which Metal itself refuses: for the bridge's own fixtures only.
extern "C" id native_bridge_metal_library_with_air(const void *bytes,size_t length) {
 NmbLibrary *handle=gDevice?nmb_library_new(gDevice,bytes,length,true):nullptr;if(!handle)return nil;
 NBLibrary *library=[NBLibrary new];library.handle=handle;return library;
}
extern "C" bool native_bridge_metal_shader_cache_stats(NmbShaderCacheStats *out) {
 return gDevice && nmb_device_shader_cache_stats(gDevice,out);
}
extern "C" bool native_bridge_metal_work_stats(uint64_t out[10]) {
 return gDevice && nmb_device_work_stats(gDevice,out);
}

extern "C" size_t native_bridge_metal_status(char *out,size_t size) {
 std::lock_guard<std::mutex> lock(gProblemLock);
 return (size_t)snprintf(out,size,"c%llu/%llu d%llu p%llu x%llu R%llu D%llu F%llu M%llu C%llu B%llu %s | %s",(unsigned long long)gCommits.load(),(unsigned long long)gCommitFailures.load(),(unsigned long long)gCompleted.load(),
  (unsigned long long)gPipelines.load(),(unsigned long long)gProblems.load(),(unsigned long long)gPasses.load(),(unsigned long long)gDraws.load(),(unsigned long long)gFullScreenPasses.load(),(unsigned long long)(gBiggestPass.load()>>10),(unsigned long long)gDispatches.load(),(unsigned long long)gBlits.load(),gLastProblems[0],gLastProblems[1]);
}

static size_t native_bridge_metal_formats_locked(char *out,size_t size) {
 int n=snprintf(out,size,"tex x%llu s%llu/%llu p%llu b%llu f",(unsigned long long)gTextureRefusals.load(),(unsigned long long)gSurfaceTextures.load(),
              (unsigned long long)gSurfaceRefusals.load(),(unsigned long long)gSurfacePlanar.load(),(unsigned long long)gSurfaceB3a8.load());
 for(unsigned i=0;i<gFormatCount && n>0 && (size_t)n<size;i++)n+=snprintf(out+n,size-(size_t)n,"%u ",gFormats[i]);
 return n>0?(size_t)n:0;
}
// The benchmark's rows (native_bridge_metal_benchmark), kept for the telemetry table.
static std::mutex gBenchLock;
static char gBench[4][96];
static std::atomic<unsigned> gBenchRuns;
extern "C" size_t native_bridge_metal_benchmark(id device,const char *metallib,unsigned pairs,char *out,size_t size) {
 auto now=[]{return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);};
 // the first run fills rows 0-1 (Y, Y1), a later one rows 2-3 (Z, Z1), so a busy and an idle run are both kept
 const unsigned base=gBenchRuns++?2u:0u;
 auto put=[&](unsigned row,const char *format,auto... args){std::lock_guard<std::mutex> lock(gBenchLock);snprintf(gBench[base+row],sizeof gBench[base+row],format,args...);
  if(base)gBench[base+row][0]='Z';};
 // compute: a dependent integer chain (no memory), 100M steps
 uint64_t t=now(),x=0x9e3779b97f4a7c15ull;
 for(uint32_t i=0;i<100000000u;i++){x^=x<<13;x^=x>>7;x^=x<<17;}
 const uint64_t computeUs=(now()-t)/1000;
 // first touch: 32 MiB of fresh anonymous memory (the tablet's free memory is small), one store per 4 KiB page (the kernel's fault and zero-fill), then four memsets of it
 const size_t bytes=32u<<20;
 uint64_t faultUs=0,fillUs=0,shaUs=0;
 void *m=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
 if(m!=MAP_FAILED) {
  volatile uint8_t *b=(volatile uint8_t *)m;
  t=now();for(size_t at=0;at<bytes;at+=4096)b[at]=1;faultUs=(now()-t)/1000;
  t=now();for(int k=0;k<4;k++)memset(m,k,bytes);fillUs=(now()-t)/1000;
  unsigned char digest[CC_SHA256_DIGEST_LENGTH];
  t=now();CC_SHA256(m,(CC_LONG)(16u<<20),digest);shaUs=(now()-t)/1000;
  x^=digest[0];
  munmap(m,bytes);
 }
 put(0,"Y cpu=%llums(100M) fault=%lluus/32MiB=%lluns/pg fill=%lluMB/s sha=%lluMB/s %llx",(unsigned long long)(computeUs/1000),
  (unsigned long long)faultUs,(unsigned long long)(faultUs*1000/8192),(unsigned long long)(fillUs?4ull*32*1000000/fillUs:0),
  (unsigned long long)(shaUs?16ull*1000000/shaUs:0),(unsigned long long)(x&0xf));
 // pipelines: the host tool's pairs, in its order
 uint64_t made=0,refused=0,createUs=0,createMax=0,drawUs=0,drawMax=0,libraryUs=0;
 @autoreleasepool {
  id<MTLDevice> dev=(id<MTLDevice>)device;NSError *error=nil;
  t=now();
  id<MTLLibrary> qc=metallib?[dev newLibraryWithURL:[NSURL fileURLWithPath:@(metallib)] error:&error]:nil;
  libraryUs=(now()-t)/1000;
  if(qc) {
   NSArray<NSString *> *names=qc.functionNames;
   id<MTLCommandQueue> queue=[dev newCommandQueue];
   MTLTextureDescriptor *td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
   td.usage=MTLTextureUsageRenderTarget;
   id<MTLTexture> target=[dev newTextureWithDescriptor:td];
   id<MTLBuffer> zeros=[dev newBufferWithLength:65536 options:MTLResourceStorageModeShared];
   unsigned n=0;
   for(NSString *name in names) {
    if(n>=pairs)break;
    id<MTLFunction> f=[qc newFunctionWithName:name];
    if(f.functionType!=MTLFunctionTypeVertex)continue;
    NSString *fragmentName=[name stringByReplacingOccurrencesOfString:@"_vert_" withString:@"_frag_"];
    if([fragmentName isEqualToString:name] || ![names containsObject:fragmentName])continue;
    ++n;
    MTLRenderPipelineDescriptor *d=[MTLRenderPipelineDescriptor new];
    d.vertexFunction=f;d.fragmentFunction=[qc newFunctionWithName:fragmentName];
    d.colorAttachments[0].pixelFormat=MTLPixelFormatBGRA8Unorm;
    t=now();
    id<MTLRenderPipelineState> state=[dev newRenderPipelineStateWithDescriptor:d error:&error];
    const uint64_t took=(now()-t)/1000;
    if(!state){++refused;continue;}
    ++made;createUs+=took;createMax=std::max(createMax,took);
    t=now();
    MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture=target;pass.colorAttachments[0].loadAction=MTLLoadActionClear;pass.colorAttachments[0].storeAction=MTLStoreActionStore;
    id<MTLCommandBuffer> commands=[queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder=[commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:state];
    for(NSUInteger i=0;i<8;++i){[encoder setVertexBuffer:zeros offset:0 atIndex:i];[encoder setFragmentBuffer:zeros offset:0 atIndex:i];}
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];[commands commit];[commands waitUntilCompleted];
    const uint64_t drew=(now()-t)/1000;
    drawUs+=drew;drawMax=std::max(drawMax,drew);
   }
  }
 }
 put(1,"Y1 qc lib=%llums made=%llu refused=%llu create=%llums max=%llums draw=%llums max=%llums",(unsigned long long)(libraryUs/1000),
  (unsigned long long)made,(unsigned long long)refused,(unsigned long long)(createUs/1000),(unsigned long long)(createMax/1000),
  (unsigned long long)(drawUs/1000),(unsigned long long)(drawMax/1000));
 size_t at=0;
 if(out && size) {
  std::lock_guard<std::mutex> lock(gBenchLock);
  out[0]=0;for(unsigned r=base;r<base+2;r++)at+=(size_t)snprintf(out+at,size>at?size-at:0,"%s\n",gBench[r]);
 }
 return at;
}
// The process's threads by the CPU time they used since the last call (the first call: since each began), for the telemetry's TH rows:
// what the process's CPU share in a process listing is made of, taken in the process itself, where a sampling tool on a loaded
// system got 15 to 47 samples in four seconds. Names lose "com.apple.", and "coreanimation." and "metal2vulkan-" become "ca." and
// "m2v-"; a thread without one is its id's low 16 bits.
struct ThreadCpu {uint64_t us;char name[16];};
static unsigned threadCpuTop(ThreadCpu *top,unsigned max,uint64_t *totalUs,uint64_t *windowUs) {
 static std::mutex lock;
 static std::unordered_map<uint64_t,uint64_t> last;
 static uint64_t lastAt;
 std::lock_guard<std::mutex> hold(lock);
 thread_act_array_t threads=nullptr;mach_msg_type_number_t count=0;
 if(task_threads(mach_task_self(),&threads,&count)!=KERN_SUCCESS)return 0;
 std::unordered_map<uint64_t,uint64_t> seen;
 std::vector<ThreadCpu> used;
 uint64_t total=0;
 for(mach_msg_type_number_t i=0;i<count;i++) {
  thread_identifier_info_data_t id={};mach_msg_type_number_t idCount=THREAD_IDENTIFIER_INFO_COUNT;
  thread_extended_info_data_t info={};mach_msg_type_number_t infoCount=THREAD_EXTENDED_INFO_COUNT;
  if(thread_info(threads[i],THREAD_IDENTIFIER_INFO,(thread_info_t)&id,&idCount)==KERN_SUCCESS &&
     thread_info(threads[i],THREAD_EXTENDED_INFO,(thread_info_t)&info,&infoCount)==KERN_SUCCESS) {
   const uint64_t us=(info.pth_user_time+info.pth_system_time)/1000;
   seen[id.thread_id]=us;
   const auto before=last.find(id.thread_id);
   const uint64_t delta=before==last.end()?us:us>before->second?us-before->second:0;
   total+=delta;
   if(delta>=1000) {   // a millisecond or more: the rows show milliseconds
    ThreadCpu t={delta,{}};
    const char *name=info.pth_name;
    if(!strncmp(name,"com.apple.",10))name+=10;
    if(!strncmp(name,"metal2vulkan-",13))snprintf(t.name,sizeof t.name,"m2v-%s",name+13);
    else if(!strncmp(name,"coreanimation.",14))snprintf(t.name,sizeof t.name,"ca.%s",name+14);
    else if(name[0])strlcpy(t.name,name,sizeof t.name);
    else snprintf(t.name,sizeof t.name,"#%04llx",(unsigned long long)(id.thread_id&0xffff));
    for(char &c:t.name)if(c==' ' || c==':')c='_';
    used.push_back(t);
   }
  }
  mach_port_deallocate(mach_task_self(),threads[i]);
 }
 vm_deallocate(mach_task_self(),(vm_address_t)threads,count*sizeof(thread_act_t));
 last.swap(seen);
 const uint64_t now=nowUs();
 *windowUs=lastAt?now-lastAt:0;lastAt=now;*totalUs=total;
 std::sort(used.begin(),used.end(),[](const ThreadCpu &a,const ThreadCpu &b){return a.us>b.us;});
 const unsigned n=(unsigned)std::min<size_t>(used.size(),max);
 for(unsigned i=0;i<n;i++)top[i]=used[i];
 return n;
}
// The telemetry table the plugin streams to the kernel's log: newline-separated rows of at most 90 characters. The kernel keeps the
// first 48 rows, so the rows come in the order of what a boot is read for: where the GPU memory is, what was compiled and what it
// cost, which threads used the CPU, the last problems, then the frame work and the last command buffers.
extern "C" size_t native_bridge_metal_telemetry(char *out,size_t size) {
 size_t at=0;out[0]=0;
 auto row=[&](const char *format,auto... args){
  char text[200];int n=snprintf(text,sizeof text,format,args...);if(n<=0)return;if(n>90)n=90;
  if(at+(size_t)n+2>=size)return;memcpy(out+at,text,(size_t)n);at+=(size_t)n;out[at++]='\n';out[at]=0;};
 auto ms=[](uint64_t us){return (unsigned long long)(us/1000);};
 using ull=unsigned long long;
 // Turnip's own counters, once the runtime has loaded it.
 static void *turnip;
 static void (*cacheStats)(uint64_t *),(*modeStats)(uint64_t *),(*sideStats)(uint64_t *);
 static void (*p3OptStats)(uint64_t[8]),(*p3LoadStats)(uint64_t[4]);
 static uint64_t (*d9ProbeInfo)(char *,size_t,char *,size_t);
 static size_t (*d9IsaCopy)(char *,size_t);
 static bool d9IsaSaved=false;
 static size_t d9IsaSavedBytes=0;
 static int d9IsaLastErr=0;
 if(!turnip && !gLoaderPath.empty() && (turnip=dlopen(gLoaderPath.c_str(),RTLD_NOW|RTLD_NOLOAD))) {
  cacheStats=(void (*)(uint64_t *))dlsym(turnip,"tu_darwin_bo_cache_stats");
  modeStats=(void (*)(uint64_t *))dlsym(turnip,"tu_render_mode_stats");
  sideStats=(void (*)(uint64_t *))dlsym(turnip,"tu_gmem_side_stats");
  p3OptStats=(void (*)(uint64_t[8]))dlsym(turnip,"tu_p3_opt_stats");
  p3LoadStats=(void (*)(uint64_t[4]))dlsym(turnip,"tu_p3_load_stats");
  d9ProbeInfo=(uint64_t (*)(char *,size_t,char *,size_t))dlsym(turnip,"tu_d9_probe_info");
  d9IsaCopy=(size_t (*)(char *,size_t))dlsym(turnip,"tu_d9_isa_copy");
 }
 // ---- where this process's GPU memory is ----
 if(gDevice) {
  // MiB: the runtime's pooled blocks (placed in them), empty kept blocks and spares, dedicated blocks, host imports, allocated so
  // far; live pooled and dedicated block counts; GPU pool blocks made and released; then Turnip's cache of freed BOs now and at
  // most (tu_darwin_bo_cache_stats). The kernel's [gpu objects] and [bo owners] rows have the process's own BOs: what is neither
  // the runtime's nor the cache's is Turnip's own (command streams, shaders, the attachments it backs itself: the ML row).
  uint64_t mc[10]={},bc[8]={};
  if(cacheStats)cacheStats(bc);
  if(nmb_device_memory_counts(gDevice,mc)) {
   row("MEM pool %llu(%llu) empty %llu ded %llu imp %llu alloc %llu | blk %llu/%llu gp %llu-%llu | tuc %llu/%llu n%llu/%llu",
    (ull)(mc[0]>>20),(ull)(mc[1]>>20),(ull)(mc[2]>>20),(ull)(mc[3]>>20),(ull)(mc[4]>>20),(ull)(mc[5]>>20),(ull)mc[6],(ull)mc[7],
    (ull)mc[8],(ull)mc[9],(ull)(bc[5]>>20),(ull)(bc[6]>>20),(ull)bc[2],(ull)bc[3]);
  }
  // The heap sets' descriptor pools made (the texture and sampler tables, one big driver BO each): how many, KiB of their descriptors
  // (an estimate at Turnip's sizes), and the largest one's KiB. Each layout's own line is in the memory log.
  uint64_t hs[3]={};
  if(nmb_heap_set_pool_stats(hs))row("HSET pools %llu desc %lluK max %lluK",(ull)hs[0],(ull)(hs[1]>>10),(ull)(hs[2]>>10));
  // Turnip's BO cache: lookups, hits (an allocation served without a kernel call), inserts, evictions, whole flushes (memory pressure).
  if(cacheStats)row("TUC look %llu hit %llu put %llu evict %llu flush %llu",(ull)bc[0],(ull)bc[1],(ull)bc[2],(ull)bc[3],(ull)bc[4]);
  // The same blocks by size (nmb_device_memory_kinds): how many of at most 16, 32, 40, 48, 56 and 64 MiB and of more, for the
  // pooled blocks in use and those kept empty (MK), the spare image blocks and the dedicated blocks of an image, with their MiB
  // (MKb), and the dedicated blocks of a buffer with theirs and buffers' own imported pages (MKc). A full-screen 3048x2032
  // RGBA16Float image is 47.3 MiB, a pooled block grows from 4 to 64 MiB.
  uint64_t mk[48]={};
  if(nmb_device_memory_kinds(gDevice,mk)) {
   auto classes=[&](char *text,size_t bytes,const uint64_t *c){
    snprintf(text,bytes,"%llu/%llu/%llu/%llu/%llu/%llu/%llu",(ull)c[0],(ull)c[1],(ull)c[2],(ull)c[3],(ull)c[4],(ull)c[5],(ull)c[6]);};
   char a[40],b[40];
   classes(a,sizeof a,mk);classes(b,sizeof b,mk+7);
   row("MK 16/32/40/48/56/64/+ pool %s empty %s",a,b);
   classes(a,sizeof a,mk+14);classes(b,sizeof b,mk+21);
   row("MKb spare %s %lluM | dedi %s %lluM",a,(ull)(mk[35]>>20),b,(ull)(mk[36]>>20));
   classes(a,sizeof a,mk+28);
   row("MKc dedb %s %lluM | own pages %llu %lluM",a,(ull)(mk[37]>>20),(ull)mk[46],(ull)(mk[47]>>20));
   // Lazily allocated memory (Metal's memoryless attachments): the blocks with a placement, their MiB, how many of them the driver
   // backed and the MiB it backed (a pass that rendered the attachment outside tile memory); then the same of the blocks kept
   // empty or spare. Backed MiB here are buffer objects Turnip made itself, inside the runtime's pool, empty and dedicated figures.
   row("ML lazy used %llu %lluM backed %llu %lluM | kept %llu %lluM backed %llu %lluM",(ull)mk[38],(ull)(mk[39]>>20),(ull)mk[40],
    (ull)(mk[41]>>20),(ull)mk[42],(ull)(mk[43]>>20),(ull)mk[44],(ull)(mk[45]>>20));
  }
  // What the process declared discardable (notePurgeable): requests on buffers/textures/heaps, MiB volatile and empty now, MiB ever
  // declared and taken back, the largest object.
  row("PG req %llu/%llu/%llu | vol %lluM empty %lluM | to %lluM back %lluM big %lluM",(ull)gPurgeable[0].load(),
   (ull)gPurgeable[1].load(),(ull)gPurgeable[2].load(),(ull)(gPurgeable[3].load()>>20),(ull)(gPurgeable[4].load()>>20),
   (ull)(gPurgeable[5].load()>>20),(ull)(gPurgeable[6].load()>>20),(ull)(gPurgeable[7].load()>>20));
  // What was done with it (nmb_device_purge_counts): MiB discarded and not placed again now; MiB discarded at memory pressure and
  // by age so far; MiB placed again by a NonVolatile request and by another use; answers of Empty for discarded contents. PGc: of
  // the MiB that became Volatile or Empty, those never discardable because a CPU pointer or GPU address was handed out; what the
  // last pass left, in MiB, because it was in use, had a view or a placed resource, or was not idle long enough; placements again
  // that failed. All zero with the boot argument gpu-purge=0.
  {
   uint64_t pg[16]={};
   (void)nmb_device_purge_counts(gDevice,pg);
   row("PGb out %lluM | pres %lluM age %lluM | again %lluM use %lluM | empty %llu",(ull)(pg[9]>>20),(ull)(pg[1]>>20),(ull)(pg[3]>>20),
    (ull)(pg[5]>>20),(ull)(pg[7]>>20),(ull)pg[8]);
   row("PGc decl %lluM pin %lluM | left use %lluM tie %lluM young %lluM | fail %llu",(ull)(pg[10]>>20),(ull)(pg[11]>>20),
    (ull)(pg[12]>>20),(ull)(pg[13]>>20),(ull)(pg[14]>>20),(ull)pg[15]);
  }
  // Commands that named a discarded resource whose caller had not set it NonVolatile (noteLateUse): how many in all, then the first
  // two distinct callers, each with its count and its return addresses as image+offset. No row while there was none.
  if(gLateUseCount.load()) {
   LateUse sites[2];unsigned n;
   {std::lock_guard<std::mutex> lock(gLateUseLock);n=std::min(gLateUseSites,2u);memcpy(sites,gLateUses,sizeof(LateUse)*n);}
   for(unsigned i=0;i<n;i++) {
    char text[10][32]={};
    for(int f=0;f<sites[i].depth;f++)lateUseFrame(sites[i].frames[f],text[f],sizeof text[f]);
    row("PU%u all %llu n%llu %s %s %s",i,(ull)gLateUseCount.load(),(ull)sites[i].count,text[0],text[1],text[2]);
    row("PU%ub %s %s %s %s",i,text[3],text[4],text[5],text[6]);
   }
  }
  // The system's memory pressure events this process got (warnings, critical ones) and the blocks the runtime gave back at them;
  // then the surface imports held between frames and their MiB, which go back at such an event, and how often Turnip emptied its BO
  // cache (at its own pressure events and when an allocation failed).
  {
   uint64_t held=0,heldBytes=0;
   {std::lock_guard<std::mutex> lock(gSurfaceImportLock);
    for(const auto &entry:gImportCache.lru){++held;heldBytes+=nmb_buffer_length(entry.buffer.handle);}}
   row("PE warn %llu crit %llu freed %llu | imports held %llu %lluM | tuc flush %llu",(ull)gPressureEvents[0].load(),
    (ull)gPressureEvents[1].load(),(ull)gPressureEvents[2].load(),(ull)held,(ull)(heldBytes>>20),(ull)bc[4]);
  }
  row("IMT sweep n%llu %llums max%lluus visit%llu stale%llu",(ull)gTimeImportSweep.count.load(),
      ms(gTimeImportSweep.total.load()),(ull)gTimeImportSweep.slowest.load(),(ull)gImportSweepVisits.load(),(ull)gImportSweepStale.load());
  row("IMT idle n%llu blocks%llu tsh%llu",(ull)gIdleCacheTrims.load(),(ull)gIdleCacheBlocks.load(),(ull)gTiledShadowReclaims.load());
  // Two-plane YCbCr surface textures (video frames; bridge patch 0035): made over their planes alone and made with a converted
  // image, images made later at a slot binding that could not read the planes in place, textures another call made whole, the
  // converted images alive and their MiB; then why a texture kept its image: the device, the layout, a swizzle, the planes'
  // offset, their element count, planes past the surface, no texel buffer view. Only once such a texture was made.
  {
   uint64_t yc[14]={};
   if(nmb_ycbcr_surface_counts(gDevice,yc) && (yc[0] || yc[1]))
    row("YC planes %llu conv %llu later %llu whole %llu | img %llu %lluM | kept %llu/%llu/%llu/%llu/%llu/%llu/%llu",(ull)yc[0],(ull)yc[1],
     (ull)yc[2],(ull)yc[3],(ull)yc[4],(ull)(yc[5]>>20),(ull)yc[7],(ull)yc[8],(ull)yc[9],(ull)yc[10],(ull)yc[11],(ull)yc[12],(ull)yc[13]);
  }
  // How Turnip rendered the passes (tu_render_mode_stats): GMEM passes and their Mpx, SYSMEM passes the autotuner chose and theirs,
  // SYSMEM passes for another reason and theirs, then GMEM passes with an attachment loaded or stored over its texels alone.
  {
   uint64_t rm[8]={};
   if(modeStats) {
    modeStats(rm);
    row("RM gmem %llu %lluM | sys auto %llu %lluM other %llu %lluM | exact %llu",(ull)rm[0],(ull)(rm[1]/1000),(ull)rm[2],
     (ull)(rm[3]/1000),(ull)rm[4],(ull)(rm[5]/1000),(ull)rm[6]);
   }
  }
  // Where passes cost more than one pass in tile memory: passes begun as instances, split inline; instance splits for a barrier, tile
  // memory, a memoryless write, a pending pipeline; stand-ins made and MiB; stand-in copies, of them at draws.
  uint64_t pc[10]={};
  if(nmb_device_pass_counts(gDevice,pc))
   row("PS ins %llu inl %llu | bar %llu tile %llu ml %llu pend %llu | sti %llu %lluM cp %llu/%llu",(ull)pc[0],(ull)pc[1],(ull)pc[2],
    (ull)pc[3],(ull)pc[4],(ull)pc[5],(ull)pc[6],(ull)(pc[7]>>20),(ull)pc[8],(ull)pc[9]);
  // Memoryless colors' backings in ordinary memory (pooled made/taken/in flight, kept made) and why passes with memoryless colors
  // record as they do: opened inline, kept out for a memoryless color or a first draw's write, split at a later write (which then renders the color in ordinary memory).
  uint64_t bk[8]={};
  if(nmb_device_backing_counts(gDevice,bk))
   row("BK pool %llu/%llu/%llu kept %llu | inline %llu out ml %llu mlw %llu | split mlw %llu",(ull)bk[0],(ull)bk[1],(ull)bk[2],
    (ull)bk[3],(ull)bk[4],(ull)bk[5],(ull)bk[6],(ull)bk[7]);
  scanoutCoverRows([&](const char *text){row("%s",text);});
  // Who allocated the device memory (4 MiB or more at once, so far, freed since or not): the three call stacks with the most bytes,
  // as MiB, allocations and return addresses relative to their image (+offset in the plugin, whose link map NativeAdrenoMetal.map
  // names them; *offset in another).
  {
   uint64_t sites[3*12]={};
   const size_t n=nmb_allocation_sites(sites,3);
   for(size_t i=0;i<n;++i) {
    const uint64_t *site=sites+i*12;
    char frames[10][12]={};
    for(unsigned f=0;f<10 && site[2+f];++f) {
     Dl_info info={};
     const bool found=dladdr((const void *)site[2+f],&info) && info.dli_fbase;
     static Dl_info self={};static bool selfFound=dladdr((const void *)&nmb_allocation_sites,&self);
     const bool mine=found && selfFound && info.dli_fbase==self.dli_fbase;
     snprintf(frames[f],sizeof frames[f],"%c%llx",mine?'+':'*',(ull)(found?site[2+f]-(uint64_t)info.dli_fbase:site[2+f]));
    }
    row("MA%zu %lluM n%llu %s %s %s %s %s",i,(ull)(site[0]>>20),(ull)site[1],frames[0],frames[1],frames[2],frames[3],frames[4]);
    row("MA%zub %s %s %s %s %s",i,frames[5],frames[6],frames[7],frames[8],frames[9]);
   }
  }
 }
 // ---- what was compiled, and what it cost ----
 row("T pipeline n=%llu total=%llums max=%llums",(ull)gTimePipeline.count.load(),ms(gTimePipeline.total.load()),ms(gTimePipeline.slowest.load()));
 row("T library n=%llu total=%llums max=%llums",(ull)gTimeLibrary.count.load(),ms(gTimeLibrary.total.load()),ms(gTimeLibrary.slowest.load()));
 row("T compile n=%llu total=%llums max=%llums cached=%llu",(ull)gTimeCompile.count.load(),ms(gTimeCompile.total.load()),
  ms(gTimeCompile.slowest.load()),(ull)gCompileCached.load());
 row("T function n=%llu total=%llums max=%llums",(ull)gTimeFunction.count.load(),ms(gTimeFunction.total.load()),ms(gTimeFunction.slowest.load()));
 if(gDevice) {
  // The driver pipelines the runtime made (nmb_device_pipeline_counts): VkPipelines in all, those made at a state's creation and how
  // many of those a draw or dispatch took, those made at a draw or dispatch (a host step: the ones a frame waits for); the driver's
  // time in its graphics and compute pipeline makings; functions translated and shader modules made. Shader priming's makings are
  // in these too (the PR row has its count).
  uint64_t vp[8]={};
  if(nmb_device_pipeline_counts(gDevice,vp))
   row("VP made %llu create %llu/%llu step %llu | drv gfx %llums cmp %llums | fn %llu mod %llu",(ull)vp[0],(ull)vp[1],(ull)vp[2],
    (ull)vp[3],(ull)(vp[4]/1000000),(ull)(vp[5]/1000000),(ull)vp[6],(ull)vp[7]);
  // The runtime's creation log's VkPipeline makings, where a host tool turned it on (METAL2VULKAN_LOG_PIPELINES; the plugin leaves it
  // off), and its shader cache: hits, misses and writes, then the device's messages by severity.
  uint64_t work[10]={};
  if(nmb_device_work_stats(gDevice,work)) {
   if(work[0])
    row("V vkpipe n=%llu total=%llums max=%llums waited=%llums failed=%llu",(ull)work[0],ms(work[1]),ms(work[2]),ms(work[3]),(ull)work[4]);
   row("V cache hit%llu miss%llu wr%llu | msg i%llu w%llu",(ull)work[7],(ull)work[8],(ull)work[9],(ull)work[5],(ull)work[6]);
  }
  // The shader cache's full counts (nmb_device_shader_cache_detail): functions found/translated, driver data found/unchanged, render pipelines found/compiled, entries
  // rejected, unreadable, handed to the directory (queued, written on the asking thread), bytes written, failed writes, evictions, the driver's own
  // pipeline cache: loads, saves, hits, misses.
  {
   std::string report;
   {std::lock_guard<std::mutex> lock(gCacheDirMu);report=gCacheDirReport;}
   if(!report.empty())row("%s",report.c_str());
  }
 if(!gCacheTries.empty())row("SDb tries %.80s",gCacheTries.c_str());
 uint64_t sc[24]={};
  if(nmb_device_shader_cache_detail(gDevice,sc)) {
   row("SC fn %llu/%llu data %llu/%llu rp %llu/%llu rej %llu rd-fail %llu",(ull)sc[2],(ull)sc[3],(ull)sc[4],(ull)sc[5],(ull)sc[6],(ull)sc[7],
    (ull)sc[8],(ull)sc[9]);
   row("SCb wr %llu q %llu thr %llu %lluK wfail %llu evict %llu qhit %llu | drv load %llu save %llu hit %llu miss %llu",(ull)sc[10],(ull)sc[11],
    (ull)sc[12],(ull)(sc[13]>>10),(ull)sc[15],(ull)sc[16],(ull)sc[14],(ull)sc[17],(ull)sc[20],(ull)sc[18],(ull)sc[19]);
   row("SCc drv truncated %llu mismatched %llu",(ull)sc[21],(ull)sc[22]);
  }
 }
#if !TARGET_OS_OSX
 row("PR compiling=%u libs=%u/%u made=%u rate=%u resumed=%u",native_prime_compiling,native_prime_libraries_done,native_prime_libraries_total,native_prime_made,native_prime_rate,native_prime_functions_resumed);
 row("PRc state=%u failed=%u refused=%u bad=%u missing=%u",native_prime_pass_complete,native_prime_libraries_failed,
  native_prime_functions_refused,native_prime_functions_skipped,native_prime_inventory_failed);
#endif
 // Priming's reach and the system shader cache. PRb: the pass's scope (1 the bundles loaded here, 2 the whole system), the libraries
 // it compiled itself, those it leaves out (other GPUs' driver bundles, or not loaded here), the system cache's state here (0 not
 // named, 1 read, 2 filled by this process, 3 refused) and what this process published: the entries and KiB its cache directory
 // took while it is the system layer. SY, in a process that reads the layer: the entries it answered, their KiB, the contents
 // refused, the levels refused for owner or mode, and the compiler replies it answered.
 {
  uint64_t sc[24]={},sy[4]={};
  if(gDevice)(void)nmb_device_shader_cache_detail(gDevice,sc);
  (void)nmb_system_cache_counts(sy);
#if !TARGET_OS_OSX
  row("PRb scope=%u primed=%u left=%u | system %d pub %llu/%lluK",native_prime_scope,native_prime_libraries_primed,
   native_prime_libraries_skipped,gSystemCacheState,(ull)(gSystemCacheState==2?sc[11]+sc[12]:0),(ull)(gSystemCacheState==2?sc[13]>>10:0));
#else
  row("SY system %d pub %llu/%lluK",gSystemCacheState,(ull)(gSystemCacheState==2?sc[11]+sc[12]:0),(ull)(gSystemCacheState==2?sc[13]>>10:0));
#endif
  if(gSystemCacheState==1 || gSystemCacheState==3)
   row("SY read %llu/%lluK rej %llu refused %llu replies %llu",(ull)sy[0],(ull)(sy[3]>>10),(ull)sy[1],(ull)sy[2],(ull)gCompileSystem.load());
 }
 if(gDevice) {
  uint64_t fast[15]={};
  if(nmb_device_fast_path_counts(gDevice,fast)) {
   row("FP group %llu/%llu pools %llu/%llu linear %llu/%llu evict %llu",(ull)fast[0],(ull)fast[1],(ull)fast[2],(ull)fast[3],
    (ull)fast[4],(ull)fast[5],(ull)fast[6]);
   if(fast[9]==UINT64_MAX)row("CMa n%llu tot%llu",(ull)fast[7],(ull)fast[8]);
   else {
    row("CMa n%llu tot%llu low%llu rec%llu pipe%llu",(ull)fast[7],(ull)fast[8],(ull)fast[9],(ull)fast[10],(ull)fast[11]);
    row("CMb lock%llu pass%llu sub%llu",(ull)fast[12],(ull)fast[13],(ull)fast[14]);
   }
  }
  // The warm pass (records warmed, failed, unread, KiB of driver data) and where work ran: scheduler passes and batches at commit, render
  // log waits, encoder ends on the lowering thread.
  uint64_t flow[8]={};
  if(nmb_device_flow_counts(gDevice,flow))
   row("FL w %llu/%llu/%llu %lluK cm %llu/%llu lw %llu le %llu",(ull)flow[0],(ull)flow[1],(ull)flow[2],(ull)(flow[3]>>10),(ull)flow[4],
    (ull)flow[5],(ull)flow[6],(ull)flow[7]);
 }
 // ---- which threads used the CPU since the last table ----
 {
  ThreadCpu top[6]={};uint64_t total=0,window=0;
  const unsigned n=threadCpuTop(top,6,&total,&window);
  if(n) {
   char text[2][80]={};
   for(unsigned i=0;i<n;i++) {
    char *line=text[i/3];const size_t used=strlen(line);
    snprintf(line+used,sizeof text[0]-used," %s:%llu",top[i].name,ms(top[i].us));
   }
   row("TH cpu %llums in %llums |%s",ms(total),ms(window),text[0]);
   if(text[1][0])row("THb%s",text[1]);
  }
 }
 // ---- the last problems ----
 {
  std::lock_guard<std::mutex> lock(gProblemLock);
  row("P0 %.86s",gLastProblems[0]);if(strlen(gLastProblems[0])>86)row("P0b %.86s",gLastProblems[0]+86);
  row("P1 %.86s",gLastProblems[1]);if(strlen(gLastProblems[1])>86)row("P1b %.86s",gLastProblems[1]+86);
  char formats[160];native_bridge_metal_formats_locked(formats,sizeof formats);row("F %.86s",formats);
 }
 if(gDevice) {
  char warning[200];size_t n=nmb_last_warning(warning,sizeof warning);
  if(n){row("W %.86s",warning);if(n>86)row("Wb %.86s",warning+86);}
  char wsum[120];if(nmb_warning_summary(wsum,sizeof wsum))row("Wt %.86s",wsum);
 }
 // ---- the frame work ----
 {std::lock_guard<std::mutex> lock(gBenchLock);for(unsigned r=0;r<4;r++)if(gBench[r][0])row("%.90s",gBench[r]);}
 row("S c%llu/%llu d%llu p%llu x%llu R%llu D%llu F%llu M%lluk C%llu B%llu",(ull)gCommits.load(),(ull)gCommitFailures.load(),
  (ull)gCompleted.load(),(ull)gPipelines.load(),(ull)gProblems.load(),(ull)gPasses.load(),
  (ull)gDraws.load(),(ull)gFullScreenPasses.load(),(ull)(gBiggestPass.load()>>10),
  (ull)gDispatches.load(),(ull)gBlits.load());
 // The screen-size passes that ended: how many, those whose draws' scissors reach 90 % of the target, those that drew nothing; then the
 // targets' megapixels and the megapixels inside the draws' scissors (a bound from above on what the passes drew on).
 row("SA big %llu whole %llu empty %llu | target %lluM scissors %lluM | tile pipelines %llu dispatches %llu",(ull)gBigPassesEnded.load(),
  (ull)gBigPassesWhole.load(),(ull)gBigPassesEmpty.load(),(ull)(gBigPassTargetPixels.load()/1000000),(ull)(gBigPassScissorPixels.load()/1000000),
  (ull)gTilePipelines.load(),(ull)gTileDispatches.load());
 row("G commit-to-complete n=%llu total=%llums max=%llums mean=%lluus",(ull)gTimeEncodeToCommit.count.load(),ms(gTimeEncodeToCommit.total.load()),
  ms(gTimeEncodeToCommit.slowest.load()),(ull)(gTimeEncodeToCommit.count.load()?gTimeEncodeToCommit.total.load()/gTimeEncodeToCommit.count.load():0));
 for(int k=0;k<3;k++) {
  const std::atomic<uint64_t> *bins=k==0?gHistFrameGpu:k==1?gHistOtherGpu:gHistFrameEncode;
  row("H %s <1=%llu <2=%llu <4=%llu <8=%llu <16=%llu <32=%llu <64=%llu <128=%llu <256=%llu more=%llu",k==0?"frame-gpu":k==1?"other-gpu":"frame-enc",
   (ull)bins[0].load(),(ull)bins[1].load(),(ull)bins[2].load(),(ull)bins[3].load(),
   (ull)bins[4].load(),(ull)bins[5].load(),(ull)bins[6].load(),(ull)bins[7].load(),
   (ull)bins[8].load(),(ull)bins[9].load());
 }
 // Frame gaps (noteFrameGap): counts per bucket, creation and import totals, then the last eight gaps of 50 ms or more, newest
 // first: t the commit (ms of uptime, the kernel log's clock), g the gap, e its frame's encoding, then p pipelines and functions,
 // l libraries, c compiles, a creation, i imports, w waits, f surface flushes (ms).
 {
  char impDetail[36]={};
  {
   std::lock_guard<std::mutex> ilock(gSlowImpLock);
   if(gSlowImpUs>=1000ull)
    snprintf(impDetail,sizeof impDetail,"[%c s%llu t%llu %lluK]",gSlowImpKind,(ull)ms(gSlowImpSurfUs),(ull)ms(gSlowImpTexUs),(ull)(gSlowImpBytes>>10));
  }
  std::lock_guard<std::mutex> lock(gGapLock);
  row("FG 25+%llu 50+%llu 100+%llu 250+%llu | a n%llu %llum m%llu | i n%llu %llum m%llu%s",(ull)gGapBins[0],
   (ull)gGapBins[1],(ull)gGapBins[2],(ull)gGapBins[3],(ull)gTimeAlloc.count.load(),ms(gTimeAlloc.total.load()),
   ms(gTimeAlloc.slowest.load()),(ull)gTimeImport.count.load(),ms(gTimeImport.total.load()),ms(gTimeImport.slowest.load()),impDetail);
  const unsigned kept=gGapCount<8?gGapCount:8;
  for(unsigned r=0;r<kept;r+=2) {
   char text[2][48]={};
   for(unsigned k=0;k<2 && r+k<kept;k++) {
    const FrameGap &g=gGaps[(gGapCount-1-r-k)%8];
    snprintf(text[k],sizeof text[k],"t%llu g%u e%u p%u l%u c%u a%u i%u w%u f%u",(ull)g.endMs,g.gapMs,g.encodeMs,g.pipelineMs,
     g.libraryMs,g.compileMs,g.allocMs,g.importMs,g.waitMs,g.flushMs);
   }
   row("FG%c %s %s",'a'+r/2,text[0],text[1]);
  }
  for(unsigned r=0;r<4;r+=2) {
   char text[2][48]={};
   for(unsigned k=0;k<2;k++) {
    const FrameGap &g=gTopGaps[r+k];
    if(g.endMs)snprintf(text[k],sizeof text[k],"t%llu g%u e%u p%u l%u c%u a%u i%u w%u f%u",(ull)g.endMs,g.gapMs,g.encodeMs,
     g.pipelineMs,g.libraryMs,g.compileMs,g.allocMs,g.importMs,g.waitMs,g.flushMs);
   }
   if(text[0][0])row("FG%c %s %s",'e'+r/2,text[0],text[1]);
  }
 }
 // Render passes' GPU time (startPassTrace): by mode, then the eight shapes with the most GPU time: mode, size, VkFormat, colors,
 // samples, flags, passes, mean draws, total ms, mean and longest us.
 startPassTrace();
 {
  std::lock_guard<std::mutex> lock(gPassTraceLock);
  if(gPassModeCount[0]+gPassModeCount[1]+gPassModeCount[2]+gPassUnrun) {
   row("PT gmem n%llu %llums | sys n%llu %llums | oth n%llu %llums | lost %llu unrun %llu",(ull)gPassModeCount[0],
    (ull)(gPassModeNs[0]/1000000),(ull)gPassModeCount[1],(ull)(gPassModeNs[1]/1000000),(ull)gPassModeCount[2],
    (ull)(gPassModeNs[2]/1000000),(ull)gPassLost,(ull)gPassUnrun);
   std::vector<std::pair<PassShapeKey,PassShapeCost>> top(gPassShapes.begin(),gPassShapes.end());
   std::sort(top.begin(),top.end(),[](const auto &x,const auto &y){return x.second.gpuNs>y.second.gpuNs;});
   for(size_t i=0;i<top.size() && i<8;i++) {
    const PassShapeKey &k=top[i].first;const PassShapeCost &c=top[i].second;
    row("PT%c m%u %ux%u f%u c%u s%u fl%u n%llu d%llu %llums avg%llu max%llu",(char)('a'+i),(unsigned)k.mode,(unsigned)k.width,
     (unsigned)k.height,(unsigned)k.format,(unsigned)k.colors,(unsigned)k.samples,(unsigned)k.flags,(ull)c.passes,
     (ull)(c.passes?c.draws/c.passes:0),(ull)(c.gpuNs/1000000),(ull)(c.passes?c.gpuNs/c.passes/1000:0),(ull)(c.maxNs/1000));
   }
  }
  if(gCsTotalCount+gCsUnrun) {
   row("CT n%llu exec %llums flush %llums | lost %llu unrun %llu",(ull)gCsTotalCount,
    (ull)(gCsExecNs/1000000),(ull)(gCsFlushNs/1000000),(ull)gCsLost,(ull)gCsUnrun);
   std::vector<std::pair<CsShapeKey,CsShapeCost>> ctop(gCsShapes.begin(),gCsShapes.end());
   std::sort(ctop.begin(),ctop.end(),[](const auto &x,const auto &y){return (x.second.execNs+x.second.flushNs)>(y.second.execNs+y.second.flushNs);});
   for(size_t i=0;i<ctop.size() && i<8;i++) {
    const CsShapeKey &k=ctop[i].first;const CsShapeCost &c=ctop[i].second;
    row("CT%c %08x g%ux%u l%ux%u n%llu e%llum/%llu f%llum/%llu i%u t%u w%d r%d p%u fl%x",
     (char)('a'+i),(unsigned)k.csHash,(unsigned)k.gx,(unsigned)k.gy,(unsigned)k.lx,(unsigned)k.ly,
     (ull)c.dispatches,(ull)(c.execNs/1000000),(ull)(c.dispatches?c.execNs/c.dispatches/1000:0),
     (ull)(c.flushNs/1000000),(ull)(c.dispatches?c.flushNs/c.dispatches/1000:0),
     (unsigned)c.instrs,(unsigned)c.tex,(int)c.waves,(int)c.regs,(unsigned)c.pvtmem,(unsigned)c.flushMask);
   }
  }
 }
 row("J scheduled wait n=%llu total=%llums max=%llums",(ull)gTimeWaitScheduled.count.load(),ms(gTimeWaitScheduled.total.load()),ms(gTimeWaitScheduled.slowest.load()));
 row("EQ batch n%llu wake%llu drain%llu dw%llu us%llu max%llu",(ull)gEncodeBatches.load(),(ull)gEncodeWakes.load(),(ull)gEncodeDrains.load(),(ull)gEncodeDrainWakes.load(),(ull)gEncodeDrainWait.total.load(),(ull)gEncodeDrainWait.slowest.load());
 row("J completed wait n=%llu total=%llums max=%llums t=%llu",(ull)gTimeWaitCompleted.count.load(),ms(gTimeWaitCompleted.total.load()),ms(gTimeWaitCompleted.slowest.load()),(ull)gWaitTimeouts.load());
 row("K kernel gate n=%llu total=%llums max=%lluus declined=%llu",(ull)gTimeKernelGate.count.load(),ms(gTimeKernelGate.total.load()),(ull)gTimeKernelGate.slowest.load(),(ull)gKernelGateDeclined.load());
 row("Kb pub %llums max%lluus | tu %llums max%lluus | 1st %llu/wait %llu %s",ms(gGatePublishUs.load()),(ull)gGatePublishMax.load(),ms(gGatePendingUs.load()),(ull)gGatePendingMax.load(),(ull)gGateFirstHit.load(),(ull)gGateWaited.load(),kernelGateOn()?"on":"off");
 row("J resource wait n=%llu total=%llums max=%llums",(ull)gTimeResourceWait.count.load(),ms(gTimeResourceWait.total.load()),ms(gTimeResourceWait.slowest.load()));
 row("J resource checks=%llu skipped=%llu",(ull)gResourceChecks.load(),(ull)gResourceSkipped.load());
 row("J surface cache n=%llu bytes=%llu dup=%llu us=%llu max=%llu",(ull)gTimeSurfaceFlush.count.load(),
  (ull)gSurfaceFlushBytes.load(),(ull)gSurfaceFlushDuplicates.load(),
  (ull)gTimeSurfaceFlush.total.load(),(ull)gTimeSurfaceFlush.slowest.load());
 row("N no-copy %llu dealloc %llu/%llu surface %llu/%llu icache hit=%llu vm=%llu miss=%llu ev=%llu/%llu/%llu/%llu",(ull)gNoCopyAll.load(),(ull)gNoCopyReleased.load(),
  (ull)gNoCopyMade.load(),
  (ull)gSurfaceImportsReleased.load(),(ull)gSurfaceImportsMade.load(),
  (ull)gImportHits.load(),(ull)gImportVmHits.load(),(ull)gImportMisses.load(),
  (ull)gImportEvictInvalid.load(),(ull)gImportEvictTtl.load(),(ull)gImportEvictCap.load(),(ull)gImportEvictPressure.load());
 {uint64_t remaps[2]={};if(nmb_no_copy_remaps(remaps))row("N no-copy ranges checked %llu remapped %llu",(ull)remaps[0],(ull)remaps[1]);}
 if(gDevice) {
  // Where textures over buffers and surfaces cost copies: host-page textures in place (of them at Metal's pitch), shadowed for their
  // pitch and for no driver image; shadowed textures, their copies in, texels copied back; host-page render targets shadowed.
  uint64_t tc[8]={};
  if(nmb_device_texture_counts(gDevice,tc))
   row("L inp %llu/%llu rf %llu/%llu sh %llu cp %llu bk %llu rt %llu",(ull)tc[0],(ull)tc[1],(ull)tc[2],
    (ull)tc[3],(ull)tc[4],(ull)tc[5],(ull)tc[6],(ull)tc[7]);
  uint64_t tce[8]={};
  if(nmb_device_texture_counts_ext(gDevice,tce))
   row("Lb rw %llu pl %llu ex %llu lz %llu/%llu ap %llu st %llu/%llu",(ull)tce[0],(ull)tce[1],(ull)tce[2],
    (ull)tce[3],(ull)tce[4],(ull)tce[5],(ull)tce[6],(ull)tce[7]);
  uint64_t prc[17]={};
  if(nmb_device_pass_run_counts(prc)) {
   row("Lr rot %llu/%llu/%llu cmp %llu/%llu rej %llx pl %llu/%llu",(ull)prc[0],(ull)prc[1],(ull)prc[2],
    (ull)prc[3],(ull)prc[4],(ull)prc[5],(ull)prc[6],(ull)prc[7]);
   row("Lrb end %llu/%llu/%llu/%llu m%llx stp %llu ut %llu in %llu rr %llu si %llu/%llu/%llu",(ull)prc[8],(ull)prc[9],(ull)prc[10],
    (ull)prc[11],(ull)prc[12],(ull)prc[13],(ull)prc[14],(ull)prc[15],(ull)prc[16],
    (ull)gStandingSeedInv.load(),(ull)gStandingSeedCasFail.load(),(ull)gStandingSeedReset.load());
   uint64_t pc[12]={};
   if(nmb_device_pass_run_cause_counts(pc)) {
    uint64_t imm = pc[0] >= (pc[1] + pc[2]) ? (pc[0] - pc[1] - pc[2]) : 0;
    row("Lrc st %llu imm %llu dm %llu de %llu tk %llu nrp %llu | ro %llu mt %llu",(ull)pc[0],(ull)imm,(ull)pc[1],(ull)pc[2],(ull)pc[3],(ull)pc[4],(ull)pc[10],(ull)pc[11]);
    row("Lrd cmp q%llu b%llu m%llx | rrm %llx rrb %llu",(ull)pc[5],(ull)pc[6],(ull)pc[7],(ull)pc[8],(ull)pc[9]);
   }
   uint64_t cr[6]={};
   if(nmb_device_pta_crop_stats(cr)) {
    row("L Pc tot%llu el%llu cr%llu kpx%llu/%llu r%llx",(ull)cr[0],(ull)cr[1],(ull)cr[2],(ull)cr[3],(ull)cr[5],(ull)cr[4]);
   }
   if(p3OptStats) {
    uint64_t t3[8]={};p3OptStats(t3);
    row("L T3 e%llu cul%llu ret%llu t2%llu rj%llu/%llx cr%llu tt%llu",
     (ull)t3[0],(ull)t3[1],(ull)t3[2],(ull)t3[3],(ull)t3[4],(ull)t3[5],(ull)t3[6],(ull)t3[7]);
   }
   if(p3LoadStats) {
    uint64_t t4[4]={};p3LoadStats(t4);
    row("L T4 wr%llu lp%llu lt%llu fb%llu",(ull)t4[0],(ull)t4[1],(ull)t4[2],(ull)t4[3]);
   }
   if(d9IsaCopy && !d9IsaSaved && !gCacheRoot.empty() && nativeIsRenderServer()) {
    const size_t isaLen=d9IsaCopy(nullptr,0);
    if(isaLen>0) {
     std::vector<char> isa(isaLen);
     const size_t got=d9IsaCopy(isa.data(),isaLen);
     const size_t nwrite=std::min(got,isaLen);
     const std::string tmpPath=gCacheRoot+"/d9-isa.log.tmp";
     const std::string finalPath=gCacheRoot+"/d9-isa.log";
     const int fd=open(tmpPath.c_str(),O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600);
     if(fd>=0) {
      size_t off=0;bool ok=true;
      while(off<nwrite) {
       const ssize_t w=write(fd,isa.data()+off,nwrite-off);
       if(w>0){off+=(size_t)w;continue;}
       if(w<0 && errno==EINTR)continue;
       d9IsaLastErr=errno;ok=false;break;
      }
      if(close(fd)!=0 && ok){d9IsaLastErr=errno;ok=false;}
      if(ok && rename(tmpPath.c_str(),finalPath.c_str())==0) {
       d9IsaSaved=true;d9IsaSavedBytes=off;d9IsaLastErr=0;
      } else {
       if(ok)d9IsaLastErr=errno;
       unlink(tmpPath.c_str());
      }
     } else {
      d9IsaLastErr=errno;
     }
    }
   }
   if(d9ProbeInfo) {
    char b1[128]={},b2[128]={};
    if(d9ProbeInfo(b1,sizeof b1,b2,sizeof b2)) {
     row("L D9i %.72s",b1);
     row("L D9c %.72s",b2);
     row("L D9f saved=%u bytes=%zu err=%d",d9IsaSaved?1u:0u,d9IsaSavedBytes,d9IsaLastErr);
    }
   }
  }
  // Textures over host pages at rows or offsets this GPU's linear images cannot take: how many, MiB, the largest and who made it.
  {
   std::lock_guard<std::mutex> lock(gUnalignedLock);
   if(gUnalignedCount)
    row("TB n%llu %lluM big %ux%u row%u %.20s+%llx",(ull)gUnalignedCount,(ull)(gUnalignedBytes>>20),
     gUnalignedSize[0],gUnalignedSize[1],gUnalignedSize[2],gUnalignedImage,(ull)gUnalignedCaller);
  }
  // The tile-memory side of GMEM loads and stores (tu_gmem_side_stats), per site: 3D store source, 3D load source, 2D store source, input attachment; each
  // transfers / of them with a swap other than WZYX / with MUTABLEEN / of a linear image. The second number must stay 0 for linear images.
  {
   uint64_t gm[16]={};
   if(sideStats) {
    sideStats(gm);
    row("GM s3d %llu/%llu/%llu/%llu l3d %llu/%llu/%llu/%llu",(ull)gm[0],(ull)gm[1],(ull)gm[2],(ull)gm[3],
     (ull)gm[4],(ull)gm[5],(ull)gm[6],(ull)gm[7]);
    row("GMb s2d %llu/%llu/%llu/%llu in %llu/%llu/%llu/%llu",(ull)gm[8],(ull)gm[9],(ull)gm[10],(ull)gm[11],
     (ull)gm[12],(ull)gm[13],(ull)gm[14],(ull)gm[15]);
   }
  }
 }
 {
  // The five most used (pass target, pipeline) format pairs: p target format, s pipeline format, l load action, S an IOSurface, B a screen-size target.
  struct {uint64_t key,n;} top[5]={};
  {std::lock_guard<std::mutex> lock(gPassFormatLock);
   for(unsigned i=0;i<gPassFormatCount;i++)for(unsigned t=0;t<5;t++)if(gPassFormatRows[i].n>top[t].n){for(unsigned u=4;u>t;u--)top[u]=top[u-1];top[t]={gPassFormatRows[i].key,gPassFormatRows[i].n};break;}}
  for(unsigned t=0;t<5 && top[t].n;t++)
   row("DF p%u s%u l%u %s%s n%llu",(unsigned)(top[t].key&0xffff),(unsigned)(top[t].key>>32),(unsigned)(top[t].key>>16&3),top[t].key>>18&1?"S":"-",
    top[t].key>>19&1?"B":"-",(ull)top[t].n);
 }
 {
  std::lock_guard<std::mutex> lock(gProblemLock);
  const SurfaceRefusal &r=gSurfaceLastRefusal;
  if(r.step)row("SR %u %08x %c%c%c%c pl%u/%u o%llx rb%llu a%llx %llux%llu pf%u",r.step,r.format,(char)(r.format>>24),(char)(r.format>>16),(char)(r.format>>8),
   (char)r.format,r.plane,r.planes,(ull)r.offset,(ull)r.row,(ull)r.allocation,(ull)r.width,
   (ull)r.height,r.pixelFormat);
  if(r.step)row("SR layout surface=%llux%llu rotation=%llu framebuffer=%u",(ull)r.surfaceWidth,
   (ull)r.surfaceHeight,(ull)r.rotation,r.framebufferOnly);
  row("ROT imports 0=%llu 1=%llu 2=%llu 3=%llu 4=%llu",(ull)gSurfaceRotations[0].load(),
   (ull)gSurfaceRotations[1].load(),(ull)gSurfaceRotations[2].load(),
   (ull)gSurfaceRotations[3].load(),(ull)gSurfaceRotations[4].load());
 }
 {
  std::lock_guard<std::mutex> lock(gCommitLock);
  const uint32_t newest=(uint32_t)gCommits.load();
  row("%s","Q timing v2: per-buffer API counts; ctc=commit-to-callback; age includes caller idle");
  for(unsigned i=0;i<8;i++) {
   const WaitCaller &w=gWaitCallers[i];
   if(!w.n.load())continue;
   row("WC%u lr=%llx n%u us%llu t=%.23s s=%.27s",i,(ull)w.lr.load(),w.n.load(),(ull)w.us.load(),w.thread,w.symbol);
  }
  for(unsigned i=0;i<4;i++) {
   const FrameAttribution::Bin &b=gAttribution.bins[i];
   if(!b.n)continue;
   row("FA%u n%u I%llu pg%llu enc%llu res%lld kpx%llu hv%u",i,b.n,(ull)(b.sumI/b.n),(ull)(b.sumPg/b.n),
    (ull)(b.sumEnc/b.n),(long long)(b.sumRes/(int64_t)b.n),(ull)(b.sumKpx/b.n),b.heavy);
  }
  for(uint32_t k=0;k<20 && k<newest;k++) {
   const CommitRecord &r=gCommitRing[(newest-k)%32];
   if(r.index!=newest-k)continue;
   row("K%u t=%llu.%03llus rp%u dr%u kpx%llu cs%u bl%u ctc=%lluus",r.index,(ull)(r.committedUs/1000000),(ull)((r.committedUs/1000)%1000),
    r.work.passes,r.work.draws,(ull)(r.work.pixels>>10),r.work.dispatches,r.work.blits,(ull)r.callbackUs);
   if(k<4)row("E%u age=%lluus scheduled=%lldus",r.index,(ull)r.ageUs,(long long)r.scheduledUs);
  }
 }
 return at;
}

extern "C" uint64_t native_bridge_metal_first_problem(char *out,size_t size) {
 std::lock_guard<std::mutex> lock(gProblemLock);
 if(size)strlcpy(out,gFirstProblem,size);
 return gProblems.load();
}
extern "C" size_t native_bridge_metal_formats(char *out,size_t size) {
 std::lock_guard<std::mutex> lock(gProblemLock);
 return native_bridge_metal_formats_locked(out,size);
}

// ---- argument encoders and indirect command buffers -------------------------------------------------------------------------------
// MTLArgumentEncoder and MTLIndirectCommandBuffer over the runtime's argument_encoder.rs and indirect_command_buffer.rs (bridge
// nmb_argument_encoder_* / nmb_icb_*). Before this the device and functions answered nil for both (GPU suite features/argument-buffer,
// features/icb-render), and useResource: did nothing.
static NmbBuffer *nbBufferHandle(id b) {return [(id)b isKindOfClass:[NBBuffer class]]?((NBBuffer *)b).handle:nullptr;}
static NmbTexture *nbTextureHandle(id t) {return [(id)t isKindOfClass:[NBTexture class]]?((NBTexture *)t).handle:nullptr;}

@interface NBIcb : NBObject
@property(nonatomic) NmbIcb *handle;
@property(nonatomic) MTLResourceOptions options;
@end
@interface NBArgumentEncoder : NBObject
@property(nonatomic) NmbArgumentEncoder *handle;
@end
@implementation NBArgumentEncoder
- (void)dealloc {nmb_argument_encoder_release(_handle);}
- (NSUInteger)encodedLength {uint64_t s[2]={};nmb_argument_encoder_sizes(_handle,s);return (NSUInteger)s[0];}
- (NSUInteger)alignment {uint64_t s[2]={};nmb_argument_encoder_sizes(_handle,s);return (NSUInteger)s[1];}
- (void)note:(bool)ok what:(const char *)what {if(!ok)NBLOG(@"native-metal: argument encoder %s: %@",what,lastError());}
- (void)setArgumentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o {[self setArgumentBuffer:b startOffset:o arrayElement:0];}
- (void)setArgumentBuffer:(id<MTLBuffer>)b startOffset:(NSUInteger)o arrayElement:(NSUInteger)e {
 [self note:nmb_argument_encoder_set_argument_buffer(_handle,nbBufferHandle(b),o,e) what:"setArgumentBuffer"];
}
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
 [self note:nmb_argument_encoder_set_buffer(_handle,nbBufferHandle(b),o,(uint32_t)i) what:"setBuffer"];
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger [])o withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self setBuffer:b[k] offset:o[k] atIndex:r.location+k];
}
- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {[self note:nmb_argument_encoder_set_texture(_handle,nbTextureHandle(t),(uint32_t)i) what:"setTexture"];}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self setTexture:t[k] atIndex:r.location+k];
}
- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {
 NmbSampler *h=[(id)s isKindOfClass:[NBSampler class]]?((NBSampler *)s).handle:nullptr;
 [self note:nmb_argument_encoder_set_sampler(_handle,h,(uint32_t)i) what:"setSamplerState"];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self setSamplerState:s[k] atIndex:r.location+k];
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)p atIndex:(NSUInteger)i {
 NmbRenderPipeline *h=[(id)p isKindOfClass:[NBRenderPipeline class]]?((NBRenderPipeline *)p).handle:nullptr;
 [self note:nmb_argument_encoder_set_render_pipeline(_handle,h,(uint32_t)i) what:"setRenderPipelineState"];
}
- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> __unsafe_unretained [])p withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self setRenderPipelineState:p[k] atIndex:r.location+k];
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)p atIndex:(NSUInteger)i {
 NmbComputePipeline *h=[(id)p isKindOfClass:[NBComputePipeline class]]?((NBComputePipeline *)p).handle:nullptr;
 [self note:nmb_argument_encoder_set_compute_pipeline(_handle,h,(uint32_t)i) what:"setComputePipelineState"];
}
- (void)setComputePipelineStates:(const id<MTLComputePipelineState> __unsafe_unretained [])p withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self setComputePipelineState:p[k] atIndex:r.location+k];
}
- (void)setIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb atIndex:(NSUInteger)i {
 NmbIcb *h=[(id)icb isKindOfClass:[NBIcb class]]?((NBIcb *)icb).handle:nullptr;
 [self note:nmb_argument_encoder_set_icb(_handle,h,(uint32_t)i) what:"setIndirectCommandBuffer"];
}
- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> __unsafe_unretained [])icbs withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self setIndirectCommandBuffer:icbs[k] atIndex:r.location+k];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atIndex:(NSUInteger)i {
 const NmbVisibleFunctionTable *h=[(id)t isKindOfClass:[NBVisibleFunctionTable class]]?[(NBVisibleFunctionTable *)t handle]:nullptr;
 [self note:nmb_argument_encoder_set_vft(_handle,h,(uint32_t)i) what:"setVisibleFunctionTable"];
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])ts withRange:(NSRange)r {
 for(NSUInteger k=0;k<r.length;k++)[self setVisibleFunctionTable:ts[k] atIndex:r.location+k];
}
- (void *)constantDataAtIndex:(NSUInteger)i {
 void *p=nmb_argument_encoder_constant_data(_handle,(uint32_t)i);
 if(!p)NBLOG(@"native-metal: argument encoder constantDataAtIndex: %@",lastError());
 return p;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)i {
 NmbArgumentEncoder *h=nmb_argument_encoder_nested(_handle,(uint32_t)i);
 if(!h)return nil;   // plain Metal answers nil for an index that names no nested argument buffer
 NBArgumentEncoder *e=[NBArgumentEncoder new];e.handle=h;return (id<MTLArgumentEncoder>)e;
}
@end

@interface NBIcbRenderCommand : NBObject
@property(nonatomic,strong) NBIcb *icb;
@property(nonatomic) NSUInteger index;
@end
@interface NBIcbComputeCommand : NBObject
@property(nonatomic,strong) NBIcb *icb;
@property(nonatomic) NSUInteger index;
@end


@implementation NBIcb
- (void)dealloc {nmb_icb_release(_handle);}
- (NSUInteger)size {uint64_t v[2]={};nmb_icb_info(_handle,v);return (NSUInteger)v[0];}
- (MTLResourceID)gpuResourceID {uint64_t v[2]={};nmb_icb_info(_handle,v);MTLResourceID r;r._impl=v[1];return r;}
- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)i {NBIcbRenderCommand *c=[NBIcbRenderCommand new];c.icb=self;c.index=i;return (id<MTLIndirectRenderCommand>)c;}
- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)i {NBIcbComputeCommand *c=[NBIcbComputeCommand new];c.icb=self;c.index=i;return (id<MTLIndirectComputeCommand>)c;}
- (void)resetWithRange:(NSRange)r {if(!nmb_icb_reset(_handle,r.location,r.length))NBLOG(@"native-metal: ICB reset: %@",lastError());}
- (MTLResourceOptions)resourceOptions {return _options;}
- (MTLStorageMode)storageMode {return (MTLStorageMode)((_options&MTLResourceStorageModeMask)>>MTLResourceStorageModeShift);}
- (MTLCPUCacheMode)cpuCacheMode {return (MTLCPUCacheMode)(_options&MTLResourceCPUCacheModeMask);}
- (MTLHazardTrackingMode)hazardTrackingMode {return MTLHazardTrackingModeTracked;}
- (NSUInteger)allocatedSize {return [self size];}
- (id<MTLHeap>)heap {return nil;}
- (NSUInteger)heapOffset {return 0;}
- (BOOL)isAliasable {return NO;}
- (void)makeAliasable {}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {(void)state;return MTLPurgeableStateNonVolatile;}
@end

static void nbIcbCommand(bool render,NBIcb *icb,NSUInteger at,const NmbIcbCommand &c,const char *what) {
 if(!(render?nmb_icb_render_command(icb.handle,at,&c):nmb_icb_compute_command(icb.handle,at,&c)))
  NBLOG(@"native-metal: ICB %s: %@",what,lastError());
}

@implementation NBIcbRenderCommand
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)p {
 NmbIcbCommand c{};c.op=0;c.pipeline=[(id)p isKindOfClass:[NBRenderPipeline class]]?((NBRenderPipeline *)p).handle:nullptr;
 if(!c.pipeline){NBLOG(@"native-metal: ICB setRenderPipelineState: foreign or nil state");return;}
 nbIcbCommand(true,_icb,_index,c,"setRenderPipelineState");
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
 NmbIcbCommand c{};c.op=1;c.buffer=nbBufferHandle(b);c.offset=o;c.index=(uint32_t)i;nbIcbCommand(true,_icb,_index,c,"setVertexBuffer");
}
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
 NmbIcbCommand c{};c.op=2;c.buffer=nbBufferHandle(b);c.offset=o;c.index=(uint32_t)i;nbIcbCommand(true,_icb,_index,c,"setFragmentBuffer");
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi {
 NmbIcbCommand c{};c.op=3;c.primitive=t;c.a=s;c.b=n;c.c=ic;c.d=bi;nbIcbCommand(true,_icb,_index,c,"drawPrimitives");
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)n indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib
            indexBufferOffset:(NSUInteger)io instanceCount:(NSUInteger)ic baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
 NmbIcbCommand c{};c.op=4;c.primitive=t;c.a=n;c.b=it;c.buffer=nbBufferHandle(ib);c.offset=io;c.c=ic;c.base_vertex=bv;c.d=bi;
 nbIcbCommand(true,_icb,_index,c,"drawIndexedPrimitives");
}
- (void)reset {NmbIcbCommand c{};c.op=5;nbIcbCommand(true,_icb,_index,c,"reset");}
@end

@implementation NBIcbComputeCommand
- (void)setComputePipelineState:(id<MTLComputePipelineState>)p {
 NmbIcbCommand c{};c.op=0;c.pipeline=[(id)p isKindOfClass:[NBComputePipeline class]]?((NBComputePipeline *)p).handle:nullptr;
 if(!c.pipeline){NBLOG(@"native-metal: ICB setComputePipelineState: foreign or nil state");return;}
 nbIcbCommand(false,_icb,_index,c,"setComputePipelineState");
}
- (void)setKernelBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
 NmbIcbCommand c{};c.op=1;c.buffer=nbBufferHandle(b);c.offset=o;c.index=(uint32_t)i;nbIcbCommand(false,_icb,_index,c,"setKernelBuffer");
}
- (void)concurrentDispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)t {
 NmbIcbCommand c{};c.op=2;uint64_t s[6]={g.width,g.height,g.depth,t.width,t.height,t.depth};memcpy(c.size,s,sizeof s);
 nbIcbCommand(false,_icb,_index,c,"concurrentDispatchThreadgroups");
}
- (void)concurrentDispatchThreads:(MTLSize)g threadsPerThreadgroup:(MTLSize)t {
 NmbIcbCommand c{};c.op=3;uint64_t s[6]={g.width,g.height,g.depth,t.width,t.height,t.depth};memcpy(c.size,s,sizeof s);
 nbIcbCommand(false,_icb,_index,c,"concurrentDispatchThreads");
}
- (void)reset {NmbIcbCommand c{};c.op=5;nbIcbCommand(false,_icb,_index,c,"reset");}
- (void)setBarrier {NmbIcbCommand c{};c.op=6;nbIcbCommand(false,_icb,_index,c,"setBarrier");}
- (void)clearBarrier {NmbIcbCommand c{};c.op=7;nbIcbCommand(false,_icb,_index,c,"clearBarrier");}
@end

@implementation NBFunction (ArgumentEncoders)
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)i {
 NmbArgumentEncoder *h=self.handle?nmb_argument_encoder_from_function(self.handle,(uint32_t)i):nullptr;
 if(!h){NBLOG(@"native-metal: newArgumentEncoderWithBufferIndex:%lu: %@",(unsigned long)i,lastError());return nil;}
 NBArgumentEncoder *e=[NBArgumentEncoder new];e.handle=h;return (id<MTLArgumentEncoder>)e;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)i reflection:(MTLAutoreleasedArgument *)reflection {
 if(reflection)*reflection=nil;
 return [self newArgumentEncoderWithBufferIndex:i];
}
@end

@implementation NBDeviceMethods (IndirectCommandBuffers)
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)d maxCommandCount:(NSUInteger)n
                                                               options:(MTLResourceOptions)options {
 if(!d)return nil;
 NmbIcbDescriptor x{(uint64_t)d.commandTypes,(uint64_t)d.inheritPipelineState,(uint64_t)d.inheritBuffers,(uint64_t)d.maxVertexBufferBindCount,
                    (uint64_t)d.maxFragmentBufferBindCount,(uint64_t)d.maxKernelBufferBindCount};
 const uint64_t clean=sanitizeBufferOptions(options,false);
 NmbIcb *h=nmb_icb_new(gDevice,&x,n,clean);
 if(!h){NBLOG(@"native-metal: newIndirectCommandBufferWithDescriptor: %@",lastError());return nil;}
 NBIcb *icb=[NBIcb new];icb.handle=h;icb.options=(MTLResourceOptions)clean;return (id<MTLIndirectCommandBuffer>)icb;
}
@end

static bool nbUseResource(NBEncoder *encoder,id resource,MTLResourceUsage usage,uint64_t stages) {
 if([resource isKindOfClass:[NBBuffer class]])return nmb_encoder_use_resource(encoder.handle,0,((NBBuffer *)resource).handle,usage,stages);
 if([resource isKindOfClass:[NBTexture class]])return nmb_encoder_use_resource(encoder.handle,1,((NBTexture *)resource).handle,usage,stages);
 if([resource isKindOfClass:[NBIcb class]])return nmb_encoder_use_resource(encoder.handle,2,((NBIcb *)resource).handle,usage,stages);
 return true;   // a heap's or a foreign object: nothing the runtime tracks
}
static void nbExecuteIcb(NBEncoder *encoder,id<MTLIndirectCommandBuffer> icb,NSRange range) {
 if(![(id)icb isKindOfClass:[NBIcb class]]){NBLOG(@"native-metal: executeCommandsInBuffer: foreign ICB");return;}
 NBIcb *held=(NBIcb *)icb;
 [encoder.commandBuffer own:held];
 const NSRange r=range;
 auto run=[=]{[encoder check:nmb_encoder_execute_icb(encoder.handle,held.handle,r.location,r.length) what:"executeCommandsInBuffer"];};
 encodeLater(run,__func__,__LINE__,0);
}
static void nbComputeMemoryBarrierResources(NBEncoder *encoder,const id<MTLResource> __unsafe_unretained *rs,NSUInteger n) {
 if(!rs || !n)return;
 std::vector<uint32_t> kinds;kinds.reserve(n);
 std::vector<void *> handles;handles.reserve(n);
 NSMutableArray *held=[NSMutableArray arrayWithCapacity:n];
 for(NSUInteger k=0;k<n;k++) {
  id r=rs[k];
  if(!r)continue;
  if([r isKindOfClass:[NBBuffer class]]) {
   [encoder.commandBuffer own:r];
   kinds.push_back(0);handles.push_back(((NBBuffer *)r).handle);
  } else if([r isKindOfClass:[NBTexture class]]) {
   [encoder.commandBuffer own:r];
   NBTexture *nbTex=(NBTexture *)r;
   NmbTexture *h=nbTex.handle;
   if(nbTex->_tiledShadowEligible && [encoder.commandBuffer hasDirtyTiledShadow:nbTex]) {
    if(NmbTexture *sh=[nbTex tiledShadowHandle])h=sh;
   }
   kinds.push_back(1);handles.push_back(h);
  } else if([r isKindOfClass:[NBIcb class]]) {
   [encoder.commandBuffer own:r];
   kinds.push_back(2);handles.push_back(((NBIcb *)r).handle);
  } else continue;
  [held addObject:r];
 }
 if(kinds.empty())return;
 auto run=[encoder,held,kinds=std::move(kinds),handles=std::move(handles)]{
  (void)held;
  [encoder check:nmb_compute_memory_barrier_resources(encoder.handle,kinds.data(),handles.data(),kinds.size())
            what:"memoryBarrierWithResources"];
 };
 encodeLater(std::move(run),__func__,__LINE__,diagOn()?encodeCommandOf(encoder):0);
}
static void nbRenderMemoryBarrierResources(NBEncoder *encoder,const id<MTLResource> __unsafe_unretained *rs,NSUInteger n,MTLRenderStages after,MTLRenderStages before) {
 if(!rs || !n)return;
 std::vector<uint32_t> kinds;kinds.reserve(n);
 std::vector<void *> handles;handles.reserve(n);
 NSMutableArray *held=[NSMutableArray arrayWithCapacity:n];
 for(NSUInteger k=0;k<n;k++) {
  id r=rs[k];
  if(!r)continue;
  if([r isKindOfClass:[NBBuffer class]]) {
   [encoder.commandBuffer own:r];
   kinds.push_back(0);handles.push_back(((NBBuffer *)r).handle);
  } else if([r isKindOfClass:[NBTexture class]]) {
   [encoder.commandBuffer own:r];
   NBTexture *nbTex=(NBTexture *)r;
   NmbTexture *h=nbTex.handle;
   if(nbTex->_tiledShadowEligible && [encoder.commandBuffer hasDirtyTiledShadow:nbTex]) {
    if(NmbTexture *sh=[nbTex tiledShadowHandle])h=sh;
   }
   kinds.push_back(1);handles.push_back(h);
  } else if([r isKindOfClass:[NBIcb class]]) {
   [encoder.commandBuffer own:r];
   kinds.push_back(2);handles.push_back(((NBIcb *)r).handle);
  } else continue;
  [held addObject:r];
 }
 if(kinds.empty())return;
 auto run=[encoder,held,kinds=std::move(kinds),handles=std::move(handles),after,before]{
  (void)held;
  [encoder check:nmb_render_memory_barrier_resources(encoder.handle,kinds.data(),handles.data(),kinds.size(),after,before)
            what:"memoryBarrierWithResources"];
 };
 encodeLater(std::move(run),__func__,__LINE__,diagOn()?encodeCommandOf(encoder):0);
}

// OpenGL ES: Apple's GL engine hands each shader to Metal through this method as a tagged blob (u32 tag, then its body), which
// _MTLDevice's own implementation wraps in an _MTLFunctionInternal of bitcodeType 3 that no pipeline of this device can use. Its bytes
// are read back from that object (bitcodeDataInternal; the IR argument's own layout is private). Apple's reader of the blob is
// oglCodeGenServiceGenerateIR in libGLVMPlugin32023 (OpenGLES.framework), which switches on the tag (24B156 0x24f0c6a10): 0 bitcode,
// 1 an OpenGL ES 1 fixed-function vertex state (224 bytes, glpVertexStateToLLVMModule), 2 a fixed-function fragment state (72 bytes,
// glpFragmentStateToLLVMModule), 3 GL IR (a GLSL shader's replay log; artifacts/24b156/glir-spike/FORMAT.md), 4 an ARB program,
// 0x0b17c0de a bitcode wrapper.
// - Tag 3 is opened by the translator, which replays GL IR itself (metal2vulkan-air glir).
// - Every other tag (ES1 draws: tags 1 and 2) is turned into AIR bitcode by Apple's own generator, loaded from the shared cache and
//   called in process (the code Metal's compiler runs for these functions), and the bitcode is opened like any AIR module (its
//   language is `OpenGL ES Program`). The same path is the fallback for GL IR the translator refuses.
// The blob and the bitcode made from it stay on the function as associated objects (keys: the selectors nbGLESIRBlob and nbGLESIRAir)
// for the GPU suite's records. Where nothing works the Apple object is returned as before (the GL renderer's pipeline is then refused
// as a foreign function and nothing draws).
namespace {
struct GLVMPlugin {
 void *(*generate)(void *context,const void *blob,size_t length)=nullptr;   // oglCodeGenServiceGenerateIR: llvm::Module * or null
 void *(*contextCreate)()=nullptr;void (*contextDispose)(void *)=nullptr;
 void *(*writeBitcode)(void *module)=nullptr;const char *(*bufferStart)(void *)=nullptr;size_t (*bufferSize)(void *)=nullptr;
 void (*bufferDispose)(void *)=nullptr;void (*moduleDispose)(void *)=nullptr;
 std::mutex lock;
};
}
static GLVMPlugin *glvmPlugin() {
 static GLVMPlugin *plugin=[]()->GLVMPlugin *{
  static const char *paths[]={"/System/Library/Frameworks/OpenGLES.framework/libGLVMPlugin32023.dylib",
   "/System/iOSSupport/System/Library/Frameworks/OpenGLES.framework/Libraries/libGLVMPlugin32023.dylib"};
  void *h=nullptr;
  for(const char *path:paths)if((h=dlopen(path,RTLD_NOW|RTLD_LOCAL)))break;
  if(!h){NBLOG(@"native-metal: GL fixed-function: no libGLVMPlugin32023 (%s)",dlerror()?:"?");return nullptr;}
  GLVMPlugin *g=new GLVMPlugin;
  // The LLVM-C entry points come from the libLLVM the plugin links (GPUCompiler's): dlsym on the plugin's handle searches its dependents.
  bool ok=true;
  auto sym=[&](const char *name){void *f=dlsym(h,name);if(!f){ok=false;NBLOG(@"native-metal: GL fixed-function: no %s",name);}return f;};
  g->generate=(void *(*)(void *,const void *,size_t))sym("oglCodeGenServiceGenerateIR");
  g->contextCreate=(void *(*)())sym("LLVMContextCreate");g->contextDispose=(void (*)(void *))sym("LLVMContextDispose");
  g->writeBitcode=(void *(*)(void *))sym("LLVMWriteBitcodeToMemoryBuffer");
  g->bufferStart=(const char *(*)(void *))sym("LLVMGetBufferStart");g->bufferSize=(size_t (*)(void *))sym("LLVMGetBufferSize");
  g->bufferDispose=(void (*)(void *))sym("LLVMDisposeMemoryBuffer");g->moduleDispose=(void (*)(void *))sym("LLVMDisposeModule");
  if(!ok){delete g;return nullptr;}
  return g;
 }();
 return plugin;
}
// The AIR bitcode Apple's generator makes of a tagged GL blob, nil where it makes none.
static NSData *glvmBitcode(NSData *blob) {
 GLVMPlugin *g=glvmPlugin();
 if(!g || blob.length<4)return nil;
 std::lock_guard<std::mutex> hold(g->lock);
 void *context=g->contextCreate();
 if(!context)return nil;
 NSData *bitcode=nil;
 if(void *module=g->generate(context,blob.bytes,blob.length)) {
  if(void *buffer=g->writeBitcode(module)) {
   if(g->bufferSize(buffer))bitcode=[NSData dataWithBytes:g->bufferStart(buffer) length:g->bufferSize(buffer)];
   g->bufferDispose(buffer);
  }
  g->moduleDispose(module);
 }
 g->contextDispose(context);
 return bitcode;
}
// bili black video: each distinct GL IR blob of bili-universal (or of any client with NATIVE_METAL_GLIR_DUMP set) in hex into the kernel
// log once, for an offline replay through the translator (elden-upstream-board/scripts/elden-glir-extract.py reassembles them):
// "gir#<n> h tag<tag> t<function type> <length>B fnv<FNV-1a 32> glir|glvm|refused", the reason where it was not taken as GL IR, then
// "gir#<n> <hex offset> <24 bytes in hex>" lines. At most 64 blobs per process.
static void nbGlirDump(NSData *blob,NSUInteger type,bool made,bool viaGlvm,NSString *why) {
 static const bool on=(getenv("NATIVE_METAL_GLIR_DUMP")!=nullptr);
 if(!on || !blob.length || isRenderServer())return;
 const uint8_t *p=(const uint8_t *)blob.bytes;
 uint32_t h=2166136261u;for(NSUInteger i=0;i<blob.length;i++){h^=p[i];h*=16777619u;}
 static std::mutex lock;static std::set<uint32_t> seen;static uint32_t count=0;
 uint32_t n=0;{std::lock_guard<std::mutex> hold(lock);if(seen.size()>=64 || !seen.insert(h).second)return;n=++count;}
 uint32_t tag=0;memcpy(&tag,p,std::min<NSUInteger>(4,blob.length));
 kernelLine("gir#%u h tag%u t%lu %luB fnv%08x %s",n,tag,(unsigned long)type,(unsigned long)blob.length,h,!made?"refused":viaGlvm?"glvm":"glir");
 if(why.length && (viaGlvm || !made))kernelText(n,"gir.why",why.UTF8String);
 for(NSUInteger at=0;at<blob.length;at+=24) {
  char hex[49]={};const NSUInteger k=std::min<NSUInteger>(24,blob.length-at);
  for(NSUInteger i=0;i<k;i++)snprintf(hex+2*i,3,"%02x",p[at+i]);
  kernelLine("gir#%u %lx %s",n,(unsigned long)at,hex);
 }
}
@implementation NBDeviceMethods (GLES)
- (id<MTLFunction>)newFunctionWithGLESIR:(void *)ir inputsDescription:(void *)inputs functionType:(NSUInteger)type {
 static IMP base=class_getMethodImplementation(objc_getClass("_MTLDevice"),_cmd);
 id apple=base?((id (*)(id,SEL,void *,void *,NSUInteger))base)(self,_cmd,ir,inputs,type):nil;
 if(!apple || !gDevice)return apple;
 SEL dataSel=sel_registerName("bitcodeDataInternal");
 id data=[apple respondsToSelector:dataSel]?((id (*)(id,SEL))objc_msgSend)(apple,dataSel):nil;
 if(![data isKindOfClass:[NSData class]]){noteProblem(@"GL IR: no bitcodeDataInternal");return apple;}
 NSData *blob=[(NSData *)data copy];
 uint32_t tag=UINT32_MAX;
 if(blob.length>=4)memcpy(&tag,blob.bytes,4);
 NSString *name=[apple respondsToSelector:@selector(name)]?[(id<MTLFunction>)apple name]:nil;
 if(!name.length)name=@"#main";
 const uint64_t began=nowUs();
 NSData *air=nil;
 NmbLibrary *handle=nullptr;
 NSString *why=nil;
 if(tag==3) {
  handle=nmb_library_new(gDevice,blob.bytes,blob.length,true);
  if(!handle)why=lastError();
 }
 if(!handle) {
  air=glvmBitcode(blob);
  if(air)handle=nmb_library_new(gDevice,air.bytes,air.length,true);
  else if(!why)why=glvmPlugin()?@"Apple's GLVM plugin made no module":@"no GLVM plugin";
  if(!handle && air)why=[NSString stringWithFormat:@"%@%@AIR of the GLVM plugin (%lu bytes): %@",why?:@"",why?@"; ":@"",(unsigned long)air.length,lastError()];
  else if(handle && tag==3) {
   static std::atomic<int> told{0};
   if(told.fetch_add(1)<8)NBLOG(@"native-metal: GL IR refused (%@): drawn from the GLVM plugin's AIR instead",why);
  }
 }
 gTimeLibrary.add(began);
 nbGlirDump(blob,type,handle!=nullptr,handle && air,why);
 // A GL IR program the translator refused, once per program in every client: drawn through Apple's GLVM bitcode instead, or not at all.
 // bili's video blur was refused ("add_incoming with a count other than 1") and its GLVM pipeline drew nothing, with no line anywhere.
 if(tag==3 && (!handle || air) && !isRenderServer()) {
  const uint8_t *p=(const uint8_t *)blob.bytes;uint32_t h=2166136261u;for(NSUInteger i=0;i<blob.length;i++){h^=p[i];h*=16777619u;}
  static std::mutex lock;static std::set<uint32_t> seen;
  bool fresh=false;{std::lock_guard<std::mutex> hold(lock);fresh=seen.size()<32 && seen.insert(h).second;}
  if(fresh) {
   static std::atomic<uint32_t> told{0};const uint32_t n=++told;
   kernelLine("glir-refused #%u fnv%08x t%lu %luB -> %s",n,h,(unsigned long)type,(unsigned long)blob.length,handle?"GLVM AIR":"none");
   kernelText(n,"glir-why",(why?:@"?").UTF8String);
  }
 }
 if(!handle) {
  static std::atomic<int> told{0};
  if(told.fetch_add(1)<32)NBLOG(@"native-metal: GL IR tag %u type %lu (%lu bytes) refused: %@",tag,(unsigned long)type,(unsigned long)blob.length,why);
  noteProblem([NSString stringWithFormat:@"GL IR tag %u: %@",tag,why?:@"?"]);
  return apple;
 }
 NBLibrary *library=[NBLibrary new];library.handle=handle;
 id<MTLFunction> function=[(id<MTLLibrary>)library newFunctionWithName:name];
 if(!function){noteProblem([NSString stringWithFormat:@"GL IR: no function %@: %@",name,lastError()]);return apple;}
 objc_setAssociatedObject(function,sel_registerName("nbGLESIRBlob"),blob,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 if(air)objc_setAssociatedObject(function,sel_registerName("nbGLESIRAir"),air,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 if(air && why)objc_setAssociatedObject(function,sel_registerName("nbGLESIRWhy"),why,OBJC_ASSOCIATION_RETAIN_NONATOMIC);   // the GPU suite's records
 return function;
}
@end

// newArgumentEncoderWithArguments: (WebGPU's bind group layouts: without it every layout, and so every WebGPU pipeline, was invalid).
@implementation NBDeviceMethods (ArgumentDescriptors)
- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)arguments {
 if(!arguments.count || !gDevice)return nil;
 std::vector<NmbArgumentDescriptor> list;
 for(MTLArgumentDescriptor *a in arguments)
  list.push_back({(uint64_t)a.dataType,(uint64_t)a.index,(uint64_t)a.arrayLength,(uint64_t)a.access,(uint64_t)a.textureType,(uint64_t)a.constantBlockAlignment});
 NmbArgumentEncoder *h=nmb_argument_encoder_from_arguments(gDevice,list.data(),list.size());
 if(!h){NBLOG(@"native-metal: newArgumentEncoderWithArguments: (%lu): %@",(unsigned long)arguments.count,lastError());
        noteProblem([@"newArgumentEncoderWithArguments: " stringByAppendingString:lastError()?:@"?"]);return nil;}
 NBArgumentEncoder *e=[NBArgumentEncoder new];e.handle=h;return (id<MTLArgumentEncoder>)e;
}
@end

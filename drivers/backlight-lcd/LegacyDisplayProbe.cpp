#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded offline original lifecycle instrument; no desktop claim.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
extern "C" void elden_backlight_service_static_init(void) __asm__("__GLOBAL__sub_I_EldenBacklightService.cpp");
extern "C" void elden_vtpv_static_init(void) __asm__("__GLOBAL__sub_I_EldenVideoToolboxPV.cpp");
extern "C" bool elden_vtpv_publish(void);
// elden: board GOP geometry (board.toml [board.hardware.gop_framebuffer]), generated into EldenGopConstants.h by the builder.
#include "EldenGopConstants.h"
// Optional stage observation is omitted from the normal kernel image.
#ifndef ELDEN_BUILD_STAGE_TRACE
#define ELDEN_BUILD_STAGE_TRACE 0
#endif
#if ELDEN_BUILD_STAGE_TRACE
#include "EldenDisplayStageTrace.h"
#endif
#include "EldenLcd24B156/EldenLcd24B156.h"
// elden-gop-console=1 (elden-gop-console.patch) sets bit 0 of PE_state.video.v_baseAddr as initialize_screen's "physical address"
// marker. PE_state is read-only after lockdown (writing it here panicked root-48), so PE_current_console() returns the base with the
// marker cleared instead (elden-24b156-current-console-base.patch); nothing to do here.
// Log (never fail) when the firmware handoff differs from the board constants: the driver itself follows the handoff.
static void eldenCheckGopGeometry(const PE_Video &v) {
    if(v.v_baseAddr!=kEldenGopBase || v.v_width!=kEldenGopWidth || v.v_height!=kEldenGopHeight || v.v_rowBytes!=kEldenGopRowBytes || v.v_depth!=32)
        IOLog("NativeLegacyDisplay: GOP handoff %#lx %lux%lu stride %lu depth %lu differs from the elden board constants %#llx %ux%u stride %u\n",
              (unsigned long)v.v_baseAddr,(unsigned long)v.v_width,(unsigned long)v.v_height,(unsigned long)v.v_rowBytes,(unsigned long)v.v_depth,
              (unsigned long long)kEldenGopBase,kEldenGopWidth,kEldenGopHeight,kEldenGopRowBytes);
}
static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter,*activeGOPNub;
// GPU hand-off presenter (fb-gpu=1, phase 4): lives beside the display driver, which offers it frames instead of copying them.
static IOService *gpuHandoffPresenter;
extern "C" bool native_gop_gpu_offer(IOService *,void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
extern "C" void native_gop_presenter_set_source(IOService *presenter,IOService *nub);
volatile uint32_t native_legacy_gpu_fallbacks,native_legacy_gpu_last_status;
static IOService *activeLegacyDisplay;
// Keep one diagnostic mapping alive until reboot, even after backend stop.
// The pulse is permanently closed before any system-frame copy.
static IOMemoryMap *diagnosticAnchorMapping;
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) __attribute__((weak_import));
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded,unitRotationAdded;
static void finishUnitScalePolicy(bool keep) {
    if(unitScaleChosen && !keep) {
        if(unitScaleAdded)unitScaleChosen->removeProperty("display-scale");
        if(unitRotationAdded)unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);unitScaleAdded=false;unitRotationAdded=false;
}
static bool publishOrMatchWord(IORegistryEntry *entry,const char *key,uint32_t value,bool &added) {
    OSObject *previous=entry->getProperty(key);
    if(previous) {
        OSData *data=OSDynamicCast(OSData,previous);uint32_t word=0;
        if(!data || data->getLength()!=sizeof(word))return false;
        memcpy(&word,data->getBytesNoCopy(),sizeof(word));return word==value;
    }
    OSData *data=OSData::withBytes(&value,sizeof(value));
    bool result=data && entry->setProperty(key,data);OSSafeReleaseNULL(data);added=result;return result;
}
extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status=-1;
volatile uint32_t native_legacy_init_result,native_legacy_start_result,native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match,native_legacy_object_size,native_legacy_released;
volatile uint64_t native_legacy_object,native_legacy_nub,native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object,native_legacy_guard_caller;
volatile int native_legacy_surface_status=-1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base,native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map,native_legacy_gop_virtual,native_legacy_gop_physical,native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width,native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls,native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status=-1;
volatile uint32_t native_legacy_unit_scale_calls,native_legacy_chosen_scale,native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage,native_legacy_pm_calls,native_legacy_pm_callbacks,native_legacy_pm_ordinal;
volatile int native_legacy_pm_status=-1;
volatile uint32_t native_legacy_swap_validation_calls,native_legacy_swap_validation_result,native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request,native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status=-1;
volatile uint64_t native_legacy_transfer_bytes,native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls,native_legacy_retired_generation,native_legacy_presented_generation,native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current,native_legacy_retired_pending;
char native_legacy_properties[4096];
volatile uint32_t native_legacy_client_calls,native_legacy_client_type;
volatile int native_legacy_client_pid,native_legacy_client_status=-1;
volatile uint64_t native_legacy_client_task,native_legacy_client_object;
char native_legacy_client_class[64];
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern int boot_progress_prepare_scanout(void) __attribute__((weak_import));
extern void boot_progress_cancel_scanout(void) __attribute__((weak_import));
extern void boot_progress_stage(const char *) __attribute__((weak_import));
volatile uint32_t native_legacy_prepare_calls,native_legacy_prepare_reason,native_legacy_prepare_attempts;
volatile uint32_t native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts;
volatile uint64_t native_legacy_prepare_wait_us;
static uint64_t probeNowUs(void) {uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
bool native_legacy_prepare_scanout(void) {
    native_legacy_prepare_calls=native_legacy_prepare_calls+1;native_legacy_prepare_reason=0;native_legacy_prepare_attempts=0;
    if (!boot_progress_prepare_scanout) return true;
    if (ml_at_interrupt_context()) {native_legacy_prepare_reason=1;return false;}
    if (!ml_get_interrupts_enabled()) {native_legacy_prepare_reason=2;return false;}
    // Yield to any in-flight diagnostic writer; never spin on a preempted
    // holder or claim a frame that the console can still overwrite.
    const uint64_t began=probeNowUs();
    for (unsigned attempt=0;attempt<100;++attempt) {
        native_legacy_prepare_attempts=attempt+1;
        if (boot_progress_prepare_scanout()) {
            if(attempt) {
                native_legacy_prepare_retried=native_legacy_prepare_retried+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
                if(attempt+1>native_legacy_prepare_max_attempts)native_legacy_prepare_max_attempts=attempt+1;
            }
            return true;
        }
        IOSleep(1);
    }
    native_legacy_prepare_failures=native_legacy_prepare_failures+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
    native_legacy_prepare_reason=3;
    if(boot_progress_cancel_scanout)boot_progress_cancel_scanout();
    return false;
}
// Every exit of the display probes passes here. A probe that did not publish the display (stage 10) says where it stopped, once
// per exit: without the display the OS finds no framebuffer, and the stage is otherwise visible only in memory.
__attribute__((noinline)) void native_legacy_display_checkpoint(void) {
    __asm__ volatile("" ::: "memory");
    if(native_legacy_stage==10)return;
    IOLog("NativeLegacyDisplay: not published: stage %u meta %d init %u surface %d/%u probe %u start %u dt %u scale %d\n",
          native_legacy_stage,native_legacy_meta_status,native_legacy_init_result,native_legacy_surface_status,
          native_legacy_surface_found,native_legacy_probe_match,native_legacy_start_result,native_legacy_dt_attached,
          native_legacy_unit_scale_status);
}
__attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void) {__asm__ volatile("" ::: "memory");}
__attribute__((noinline)) void native_legacy_client_checkpoint(void) {__asm__ volatile("" ::: "memory");}
void native_legacy_pm_observed(unsigned stage,IOReturn status,unsigned long ordinal) {
    native_legacy_pm_stage=stage;native_legacy_pm_status=status;native_legacy_pm_ordinal=(uint32_t)ordinal;
    native_legacy_pm_calls=native_legacy_pm_calls+1;
    if(stage==3)native_legacy_pm_callbacks=native_legacy_pm_callbacks+1;
    elden_lcd_24b156_pm_observed(stage,status,ordinal);
}
__attribute__((noinline)) void native_legacy_swap_validation_checkpoint(bool,unsigned,const void *,const void *) {__asm__ volatile("" ::: "memory");}
// Last rejected swap request, copied from the original request layout the validator reads (offsets
// qualified in NativeLegacyDisplay::validateSwap). Observation only; nothing here changes the verdict.
volatile uint32_t native_legacy_swap_accepted_count,native_legacy_swap_rejected_count,native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surfaces[4];
volatile uint32_t native_legacy_rej_state[3],native_legacy_rej_options[3],native_legacy_rej_size[2],native_legacy_rej_rects[2][4];
char native_legacy_rej_class[32];
volatile uint64_t native_legacy_rej_surface[7];   // width, height, format, planes, stride, allocation, descriptor bytes of the last rejected surface
void native_legacy_surface_rejected(uint64_t width,uint64_t height,uint32_t format,uint32_t planes,uint64_t stride,uint64_t allocation,uint64_t bytes) {
    native_legacy_rej_surface[0]=width;native_legacy_rej_surface[1]=height;native_legacy_rej_surface[2]=format;native_legacy_rej_surface[3]=planes;
    native_legacy_rej_surface[4]=stride;native_legacy_rej_surface[5]=allocation;native_legacy_rej_surface[6]=bytes;
}
// The display's request layout (rectangles, masks, options, dimensions, surfaces); the iPadOS 17 one when the display has none.
extern "C" const unsigned native_legacy_request_layout[6] __attribute__((weak_import));
static void recordRejectedSwap(unsigned reason,const void *request,const void *surface) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(request);
    if(!bytes)return;
    static const unsigned ios17[6]={17,81,792,804,816,2624};
    const unsigned *layout=&native_legacy_request_layout?native_legacy_request_layout:ios17;
    native_legacy_rej_reason=reason;
    uint64_t surfaces[4]={};memcpy(surfaces,bytes+layout[5],sizeof(surfaces));
    for(unsigned i=0;i<4;++i)native_legacy_rej_surfaces[i]=surfaces[i];
    for(unsigned i=0;i<3;++i){uint32_t a=0,b=0;memcpy(&a,bytes+layout[2]+4*i,4);memcpy(&b,bytes+layout[3]+4*i,4);
        native_legacy_rej_state[i]=a;native_legacy_rej_options[i]=b;}
    uint32_t w=0,h=0;memcpy(&w,bytes+layout[4],4);memcpy(&h,bytes+layout[4]+4,4);native_legacy_rej_size[0]=w;native_legacy_rej_size[1]=h;
    const unsigned rectOffsets[2]={layout[0],layout[1]};
    for(unsigned r=0;r<2;++r){uint32_t rect[4]={};memcpy(rect,bytes+rectOffsets[r],sizeof(rect));
        for(unsigned i=0;i<4;++i)native_legacy_rej_rects[r][i]=rect[i];}
    char name[32]={};
    if(surface){const OSObject *object=reinterpret_cast<const OSObject *>(surface);
        const OSMetaClass *meta=object->getMetaClass();const char *cls=meta?meta->getClassName():nullptr;
        if(cls)strlcpy(name,cls,sizeof(name));}
    memcpy(native_legacy_rej_class,name,sizeof(name));
}
// Content statistics of presented frames (copy = kind 0, blank fill = kind 1): the first 32 are kept, with the time
// in seconds since the first frame. A per-frame record shows the animation cadence and when the OS blanks the panel.
#define NATIVE_LEGACY_FRAMES 32
volatile uint32_t native_legacy_frame_count;
volatile uint32_t native_legacy_frame_kind[NATIVE_LEGACY_FRAMES];
volatile uint32_t native_legacy_frame_time[NATIVE_LEGACY_FRAMES];
volatile uint64_t native_legacy_frame_stats[NATIVE_LEGACY_FRAMES][5];
static uint64_t frameEpoch;
void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy) {
    extern bool elden_a830_metal_fence_range(uint32_t *, uint32_t *);
    const unsigned capture = native_legacy_frame_count;
    if (capture < 16 || capture % 32 == 0) {
        uint32_t issued = 0, retired = 0;
        const bool ready = elden_a830_metal_fence_range(&issued, &retired);
        IOLog("ELDEN-GLASS: display frame=%u kind=%u GPU=%u issued=%u retired=%u time=%llu\n",
            capture + 1, kind, unsigned(ready), issued, retired, static_cast<unsigned long long>(probeNowUs()));
    }
    uint32_t n=native_legacy_frame_count;
    uint64_t now,frequency;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(now));__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
    if(!frameEpoch)frameEpoch=now;
    if(n<NATIVE_LEGACY_FRAMES) {
        native_legacy_frame_kind[n]=kind;
        native_legacy_frame_time[n]=frequency?(uint32_t)((now-frameEpoch)/frequency):0;
        native_legacy_frame_stats[n][0]=count;native_legacy_frame_stats[n][1]=minx;native_legacy_frame_stats[n][2]=miny;
        native_legacy_frame_stats[n][3]=maxx;native_legacy_frame_stats[n][4]=maxy;
    }
    native_legacy_frame_count=n+1;
    if(n<NATIVE_LEGACY_FRAMES)
        printf("elden-fb: frame %u kind %u: %llu lit pixels in (%llu,%llu)-(%llu,%llu)\n",n,kind,count,minx,miny,maxx,maxy);
}
volatile uint32_t native_legacy_frame_colors[8][4];
volatile uint64_t native_legacy_frame_color_counts[8][4],native_legacy_frame_color_other[8];
// Called right after the matching native_legacy_frame_observed(); fills slot count-1 (or the blank slot).
void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other) {
    uint32_t n=native_legacy_frame_count;
    if(!n || n>8)return;   // dominant colours are kept for the first eight frames only
    n-=1;
    for(unsigned i=0;i<4;++i){native_legacy_frame_colors[n][i]=colors[i];native_legacy_frame_color_counts[n][i]=counts[i];}
    native_legacy_frame_color_other[n]=other;
}
// The life of every accepted swap, from the kernel's side: validated (the client submitted it), offered to the GPU copy (or started on the CPU),
// and retired. Times are microseconds since boot; the last 64 are kept.
struct SwapEvent {uint64_t submitted,offered,done;uint32_t number;};
static SwapEvent swapEvents[64];static uint32_t swapEventCount;
extern "C" void native_legacy_swap_stage(unsigned stage) {
    const uint64_t now=probeNowUs();
    uint32_t total=__atomic_load_n(&swapEventCount,__ATOMIC_ACQUIRE);
    if(stage==0) {
        SwapEvent &e=swapEvents[total%64];
        __atomic_store_n(&e.number,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&e.submitted,now,__ATOMIC_RELAXED);
        __atomic_store_n(&e.offered,0ull,__ATOMIC_RELAXED);
        __atomic_store_n(&e.done,0ull,__ATOMIC_RELAXED);
        __atomic_store_n(&e.number,total+1,__ATOMIC_RELEASE);
        __atomic_store_n(&swapEventCount,total+1,__ATOMIC_RELEASE);return;
    }
    uint32_t first=total>64?total-64:0;
    for(uint32_t i=first;i<total;++i) {
        SwapEvent &e=swapEvents[i%64];
        const uint64_t offer=__atomic_load_n(&e.offered,__ATOMIC_RELAXED);
        const uint64_t done=__atomic_load_n(&e.done,__ATOMIC_RELAXED);
        if(stage==1 && !offer && !done){__atomic_store_n(&e.offered,now,__ATOMIC_RELAXED);return;}
        if(stage==2 && !done){
            if(!offer)__atomic_store_n(&e.offered,now,__ATOMIC_RELAXED);
            __atomic_store_n(&e.done,now,__ATOMIC_RELEASE);return;
        }
    }
}
extern "C" unsigned native_legacy_swap_timeline(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    uint32_t total=swapEventCount,first=total>40?total-40:0;
    for(uint32_t i=first;i<total && at+90<cap;++i) {
        const SwapEvent &e=swapEvents[i%64];
        uint64_t previous=i>first?swapEvents[(i-1)%64].submitted:e.submitted;
        at+=snprintf(out+at,cap-at,"W%u t=%llu.%03llus +%llums offer=%lldms done=%lldms\n",e.number,(unsigned long long)(e.submitted/1000000),
            (unsigned long long)((e.submitted/1000)%1000),(unsigned long long)((e.submitted-previous)/1000),
            e.offered?(long long)((e.offered-e.submitted)/1000):-1LL,e.done?(long long)((e.done-e.submitted)/1000):-1LL);
    }
    return at;
}
// The display refresh tick (NativeLegacyDisplay, vsync): vsync messages sent, arms, idle stops, late ticks, starts, refresh
// properties reported at that rate, and the rate.
static volatile uint64_t vsyncEvents[6];
static volatile unsigned vsyncHz;
// Each tick event while the diagnostic export holds a ring (BootDiagExport.c kernel.vsync.bin): (mach time << 3) | event, events as above
// (0 armed, 1 sent, 2 idle stop, 3 late, 4 started, 5 refresh reported). native_legacy_vsync_count counts every one.
extern "C" {uint64_t *native_legacy_vsync_ring;volatile uint32_t native_legacy_vsync_count;}
void native_legacy_vsync_observed(unsigned event,unsigned hz) {
    if(event<6)vsyncEvents[event]=vsyncEvents[event]+1;
    vsyncHz=hz;
    if(uint64_t *ring=native_legacy_vsync_ring) {
        const uint32_t n=__atomic_fetch_add(&native_legacy_vsync_count,1u,__ATOMIC_RELAXED);
        ring[n&65535]=(mach_absolute_time()<<3)|(event&7);
    }
}
// What the compositor presents and where each frame goes (NativeLegacyDisplay.cpp native_legacy_formats).
extern "C" volatile uint32_t native_legacy_formats[10] __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_direct[14] __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_dflip[24] __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_dflip_rects[19] __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_dflip_check[4] __attribute__((weak_import));
extern "C" volatile uint64_t native_legacy_dflip_stale[64][4] __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_dflip_stale_count __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_tear[12] __attribute__((weak_import));
extern "C" volatile uint64_t (*native_legacy_swap_ring)[4] __attribute__((weak_import));
extern "C" char native_adreno_metal_rows[64][96] __attribute__((weak_import));
struct EldenAdrenoClientRecord { char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal, hangs; };
struct EldenAdrenoClientText { char name[20]; char text[64]; };
struct EldenAdrenoMetalDiag {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];
    char reader[3][17];
    char name_reader[17];
    char starter[3][17];
    char report[64];
    char report2[64];
    uint32_t grants;
};
extern "C" EldenAdrenoClientRecord native_adreno_client_log[64] __attribute__((weak_import));
extern "C" EldenAdrenoClientText native_adreno_client_text[32] __attribute__((weak_import));
extern "C" EldenAdrenoMetalDiag native_adreno_metal_diag __attribute__((weak_import));
extern "C" volatile uint32_t native_adreno_view_diag[6] __attribute__((weak_import));
extern "C" volatile uint32_t native_adreno_mount_fail[4] __attribute__((weak_import));
extern "C" volatile uint32_t native_legacy_swap_count __attribute__((weak_import));
#if ELDEN_BUILD_STAGE_TRACE
extern "C" uint64_t native_legacy_display_stage_count(void) __attribute__((weak_import));
extern "C" bool native_legacy_display_stage_read(uint64_t,EldenDisplayStageRecord *) __attribute__((weak_import));
static ELDEN_STAGE_COMPACT void reportDisplayStages() {
    if(!&native_legacy_display_stage_count || !&native_legacy_display_stage_read)return;
    static uint64_t printed;
    const uint64_t total=native_legacy_display_stage_count();
    if(total<=printed)return;
    const uint64_t from=total-printed>512?total-512:printed;
    uint64_t lost=from-printed;
    for(uint64_t i=from;i<total;++i) {
        EldenDisplayStageRecord r;
        if(!native_legacy_display_stage_read(i,&r)){++lost;continue;}
        using ull=unsigned long long;
        // Compact, versioned row; fixed field order is in the host parser.
        printf("ELDEN-STAGE2: %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
            (ull)i,(ull)r.serial,(ull)r.swapIndexPlusOne,(ull)r.validatedUs,(ull)r.kickUs,(ull)r.pollUs,
            (ull)r.hookUs,(ull)r.fenceWorkUs,(ull)r.fenceObservedUs,(ull)r.flipUs,(ull)r.latchUs,
            (ull)r.retireBeginUs,(ull)r.retireEnterUs,(ull)r.retireReturnUs,(ull)r.validatedSubmitted,(ull)r.validatedRetired,
            (ull)r.target,(ull)r.observeRetired,(ull)r.hookRetired,(ull)r.flags);
    }
    printf("ELDEN-STAGE: end total=%llu lost=%llu\n",(unsigned long long)total,(unsigned long long)lost);
    printed=total;
}
#endif
extern "C" volatile uint64_t native_legacy_tear_ring[64][4] __attribute__((weak_import));
// The scanout report: the prepare counters, the refresh tick (sent stays 0 while no client asks for vsync messages: the macOS render server
// paces itself with its own display timer at the published refresh interval), then the formats: swaps accepted as BGRA/compressed BGRA/half
// float, refused for their format with the last such format, and the frames' paths: fetched by the display pipes, copied by the GPU client
// (8-bit/half float), converted by the CPU (8-bit/half float).
extern "C" unsigned native_legacy_prepare_report(char *out,unsigned cap) {
    unsigned at=(unsigned)snprintf(out,cap,"prepare calls=%u failures=%u retried=%u max_attempts=%u waited_ms=%llu vsync hz=%u sent=%llu arms=%llu idle=%llu late=%llu start=%llu refresh=%llu",
        native_legacy_prepare_calls,native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts,
        (unsigned long long)(native_legacy_prepare_wait_us/1000),vsyncHz,(unsigned long long)vsyncEvents[1],(unsigned long long)vsyncEvents[0],
        (unsigned long long)vsyncEvents[2],(unsigned long long)vsyncEvents[3],(unsigned long long)vsyncEvents[4],(unsigned long long)vsyncEvents[5]);
    if(&native_legacy_formats && at<cap) {
        const volatile uint32_t *f=native_legacy_formats;
        at+=(unsigned)snprintf(out+at,cap-at," fmt %u/%u/%u no %u:%08x direct %u gpu %u/%u cpu %u/%u",f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],f[9]);
    }
    return at;
}
// Print outside the display work loop. Each sequence is published last.
extern "C" volatile uint64_t native_gop_gpu_offers,native_gop_gpu_completions,native_gop_gpu_failures,native_gop_gpu_abandoned;
extern "C" void elden_a830_perf_report(void);
extern "C" bool elden_a830_metal_fence_range(uint32_t *, uint32_t *);
extern "C" void elden_native_present_report(void) {
    elden_a830_perf_report();
    auto *display = reinterpret_cast<IOService *>(native_legacy_object);
    OSObject *property = display ? display->copyProperty("IOMFBDisplayRefresh") : nullptr;
    auto *refresh = OSDynamicCast(OSDictionary, property);
    static const char *const keys[] = {
        "displayMinRefreshInterval", "displayMinRefreshIntervalMachTime",
        "displayMaxRefreshInterval", "displayMaxRefreshIntervalMachTime",
        "displayRefreshStep", "displayRefreshStepMachTime",
    };
    uint64_t words[6] = {};
    unsigned found = 0;
    if (refresh) {
        for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
            auto *number = OSDynamicCast(OSNumber, refresh->getObject(keys[i]));
            if (!number) continue;
            words[i] = number->unsigned64BitValue();
            found |= 1U << i;
        }
    }
    printf("ELDEN-PRESENT: refresh-dict=%u fields=%#x min=%llx/%llu max=%llx/%llu step=%llx/%llu\n",
        unsigned(refresh != nullptr), found, words[0], words[1], words[2], words[3], words[4], words[5]);
    OSSafeReleaseNULL(property);
    uint32_t submitted = 0, retired = 0;
    const bool fences = elden_a830_metal_fence_range(&submitted, &retired);
    printf("ELDEN-PRESENT: cp-fence valid=%u submitted=%u retired=%u sampleUs=%llu\n",
           unsigned(fences), submitted, retired, probeNowUs());
    printf("ELDEN-PRESENT: sample steady-vsync-hz=%u nowUs=%llu offers=%llu completions=%llu failures=%llu abandoned=%llu\n",
        __atomic_load_n(&vsyncHz,__ATOMIC_RELAXED),probeNowUs(),
        native_gop_gpu_offers,native_gop_gpu_completions,native_gop_gpu_failures,native_gop_gpu_abandoned);
    char info[300];
    native_legacy_prepare_report(info,sizeof(info));
    printf("ELDEN-PRESENT: %s\n",info);
    if(native_legacy_swap_rejected_count) {
        printf("ELDEN-REJECT: count=%u reason=%u dims=%ux%u r0=(%u,%u,%u,%u) r1=(%u,%u,%u,%u) st=%x/%x/%x opt=%x/%x/%x surf=%llux%llu fmt=%08x pl=%u str=%llu\n",
            native_legacy_swap_rejected_count,native_legacy_rej_reason,
            native_legacy_rej_size[0],native_legacy_rej_size[1],
            native_legacy_rej_rects[0][0],native_legacy_rej_rects[0][1],native_legacy_rej_rects[0][2],native_legacy_rej_rects[0][3],
            native_legacy_rej_rects[1][0],native_legacy_rej_rects[1][1],native_legacy_rej_rects[1][2],native_legacy_rej_rects[1][3],
            native_legacy_rej_state[0],native_legacy_rej_state[1],native_legacy_rej_state[2],
            native_legacy_rej_options[0],native_legacy_rej_options[1],native_legacy_rej_options[2],
            (unsigned long long)native_legacy_rej_surface[0],(unsigned long long)native_legacy_rej_surface[1],
            (unsigned)native_legacy_rej_surface[2],(unsigned)native_legacy_rej_surface[3],
            (unsigned long long)native_legacy_rej_surface[4]);
    }
    if(&native_legacy_direct) {
        const volatile uint32_t *d=native_legacy_direct;
        printf("ELDEN-DIRECT: flips=%u maps=%u map-failures=%u latch-timeouts=%u latch-max-us=%u latch-sum-us=%u remaps=%u no-slot=%u to-boot=%u fence-waits=%u fence-sum-us=%u fence-max-us=%u fence-slow=%u fence-over-8ms=%u\n",
            d[0],d[1],d[2],d[3],d[4],d[5],d[6],d[7],d[8],d[9],d[10],d[11],d[12],d[13]);
    }
    if(&native_legacy_dflip && native_legacy_dflip[0]) {
        // Direct Flip (elden-direct-flip): see native_legacy_dflip in NativeLegacyDisplay.cpp.
        const volatile uint32_t *f=native_legacy_dflip;
        // Two lines: the kernel's printf cuts a line at about 380 characters (Root-417/420 lost everything after "fp16-u").
        printf("ELDEN-DFLIP: mode=%u direct=%u copy=%u blank=%u fb-format=%u fb-geometry=%u fb-map=%u fb-fp16=%u cpu=%u copy-fail=%u latches=%u latch-sum-us=%u latch-max-us=%u\n",
            f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],f[9],f[10],f[11],f[12]);
        printf("ELDEN-DFLIP-2: latch-overdue=%u engine-stopped=%u retire-at-latch=%u retire-early=%u replays=%u flush-busy=%u fp16-underruns=%u fp16-off=%u pipe-programs=%u quarantined=%u slot-waits=%u\n",
            f[13],f[14],f[15],f[16],f[17],f[18],f[19],f[20],f[21],f[22],f[23]);
    }
    if(&native_legacy_dflip_rects && native_legacy_dflip_rects[0]) {
        const volatile uint32_t *q=native_legacy_dflip_rects;
        printf("ELDEN-DFLIP-RECTS: swaps=%u r0-differs=%u r1-differs=%u last r0=%u,%u,%u,%u r1=%u,%u,%u,%u first r0=%u,%u,%u,%u r1=%u,%u,%u,%u\n",
            q[0],q[1],q[2],q[3],q[4],q[5],q[6],q[7],q[8],q[9],q[10],q[11],q[12],q[13],q[14],q[15],q[16],q[17],q[18]);
    }
    if(&native_legacy_dflip_check && native_legacy_dflip_check[0]) {
        const volatile uint32_t *c=native_legacy_dflip_check;
        printf("ELDEN-DFLIP-CHECK: hashes=%u unchanged-since-leave=%u stale-shown=%u hash-max-us=%u\n",c[0],c[1],c[2],c[3]);
        const uint32_t n=&native_legacy_dflip_stale_count?native_legacy_dflip_stale_count:0;
        for(uint32_t i=0;i<n && i<64;++i) {
            const volatile uint64_t *e=native_legacy_dflip_stale[i];
            const uint64_t w1=e[1],w2=e[2],w3=e[3];
            // bands: the 96-pixel source column bands (bit b: x 96b..96b+95) unchanged since it left / of those, differing on the pipes.
            printf("ELDEN-DFLIP-STALE: us=%llu slot=%u shown=%u halves=%u hash=%08x/%08x left-us=%u submits-since-left=%u bands=%04x/%04x\n",
                (unsigned long long)e[0],unsigned(w1&0xff),unsigned((w1>>8)&0xff),unsigned((w1>>16)&0xff),
                unsigned(w2>>32),unsigned(w2&0xffffffffu),unsigned(w3>>32),unsigned(w3&0xffffffffu),
                unsigned((w1>>32)&0xffff),unsigned((w1>>48)&0xffff));
        }
    }
    if(&native_adreno_metal_rows) {
        // The Metal plugin's telemetry table (diag=1 in the render server streams it every six seconds).
        for(unsigned i=0;i<64;++i)if(native_adreno_metal_rows[i][0])printf("ELDEN-METAL-ROW: %02u %.95s\n",i,native_adreno_metal_rows[i]);
    }
    if(&native_adreno_metal_diag) {
        const auto &m = native_adreno_metal_diag;
        printf("ELDEN-METAL-DIAG: opens=%u closes=%u marks_total=%u sel0=%#x tunnel=%u report=%.63s | report2=%.63s\n",
               m.opens, m.closes, m.marks_total, m.sel_bits[0], m.tunnel_calls, m.report, m.report2);
        printf("ELDEN-METAL-MARKS: %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x\n",
               m.marks[0], m.marks[1], m.marks[2], m.marks[3], m.marks[4], m.marks[5], m.marks[6], m.marks[7],
               m.marks[8], m.marks[9], m.marks[10], m.marks[11], m.marks[12], m.marks[13], m.marks[14], m.marks[15]);
    }
    if(&native_adreno_view_diag) {
        const volatile uint32_t *v = native_adreno_view_diag;
        printf("ELDEN-METAL-VIEW: calls=%u new=%u cached=%u refused=%u last_err=%08x inside=%u\n",
               v[0], v[1], v[2], v[3], v[4], v[5]);
    }
    if(&native_adreno_mount_fail) {
        const volatile uint32_t *f = native_adreno_mount_fail;
        printf("ELDEN-METAL-MFAIL: why=%u status=%08x slot=%u count=%u\n", f[0], f[1], f[2], f[3]);
    }
    if(&native_adreno_client_log) {
        for(unsigned i=0;i<64;++i) {
            const auto &c = native_adreno_client_log[i];
            if(c.name[0]) printf("ELDEN-METAL-CLIENT: %-20.20s opens=%u ref=%u closes=%u slot=%u peak=%uM last=%08x hangs=%u\n",
                                 c.name, c.opens, c.refused, c.closes, c.slot, c.peak_mib, c.last_refusal, c.hangs);
        }
    }
    if(&native_adreno_client_text) {
        for(unsigned i=0;i<32;++i) {
            const auto &t = native_adreno_client_text[i];
            if(t.name[0] || t.text[0]) printf("ELDEN-METAL-TEXT: %-20.20s %.63s\n", t.name, t.text);
        }
    }
    if(&native_legacy_swap_ring && native_legacy_swap_ring) {
        // Rows not printed by an earlier report: validated, then GPU done / flipped / latched relative to it (us).
        static uint32_t printed;
        const uint32_t total=native_legacy_swap_count;
        uint32_t from=total-printed>4096?total-4096:printed;
        for(uint32_t i=from;i<total;++i) {
            const volatile uint64_t *r=native_legacy_swap_ring[i&4095];
            const uint64_t a=r[0];
            printf("ELDEN-SWAP: n=%u at=%llu gpu=%lld flip=%lld latch=%lld\n",i,(unsigned long long)a,(long long)(r[1]-a),(long long)(r[2]-a),(long long)(r[3]-a));
        }
        printed=total;
    }
#if ELDEN_BUILD_STAGE_TRACE
    reportDisplayStages();
#endif
    if(&native_legacy_tear) {
        const volatile uint32_t *x=native_legacy_tear;
        printf("ELDEN-TEAR: enabled=%u hashed=%u same-as-last-shown=%u written-after-flip=%u changed-on-panel=%u hash-max-us=%u hash-over-1ms=%u slot-maps=%u events=%u gpu-idle-at-swap=%u/%u stale-shown=%u\n",
            x[6],x[0],x[1],x[2],x[3],x[4],x[8],x[5],x[7],x[9],x[10],x[11]);
        const uint32_t events=x[7]<64?x[7]:64;
        for(uint32_t i=0;i<events;++i) {
            const uint64_t w1=native_legacy_tear_ring[i][1],w2=native_legacy_tear_ring[i][2],w3=native_legacy_tear_ring[i][3];
            printf("ELDEN-TEAR: event=%u atUs=%llu type=%u slot=%u frame=%u before=%08x after=%08x submitted=%u retired=%u\n",i,
                (unsigned long long)native_legacy_tear_ring[i][0],unsigned(w1>>56),unsigned((w1>>48)&0xff),unsigned(w1&0xffffffff),
                unsigned(w2>>32),unsigned(w2),unsigned(w3>>32),unsigned(w3));
        }
    }
    uint32_t total=__atomic_load_n(&swapEventCount,__ATOMIC_ACQUIRE);
    const uint32_t first=total>64?total-64:0;
    for(uint32_t i=first;i<total;++i) {
        const SwapEvent &row=swapEvents[i%64];
        if(__atomic_load_n(&row.number,__ATOMIC_ACQUIRE)!=i+1)continue;
        const uint64_t submit=__atomic_load_n(&row.submitted,__ATOMIC_RELAXED);
        const uint64_t offer=__atomic_load_n(&row.offered,__ATOMIC_RELAXED);
        const uint64_t done=__atomic_load_n(&row.done,__ATOMIC_RELAXED);
        if(__atomic_load_n(&row.number,__ATOMIC_ACQUIRE)!=i+1)continue;
        printf("ELDEN-PRESENT: seq=%u submitUs=%llu offerUs=%llu doneUs=%llu retireUs=0\n",i+1,submit,offer,done);
    }
    printf("ELDEN-PRESENT: end\n");
}

void native_legacy_swap_validation_observed(bool accepted,unsigned reason,const void *request,const void *surface) {
    if(accepted)native_legacy_swap_stage(0);
    if(accepted)native_legacy_swap_accepted_count=native_legacy_swap_accepted_count+1;
    else {native_legacy_swap_rejected_count=native_legacy_swap_rejected_count+1;recordRejectedSwap(reason,request,surface);}
    native_legacy_swap_validation_calls=native_legacy_swap_validation_calls+1;
    native_legacy_swap_validation_result=accepted;native_legacy_swap_validation_reason=reason;
    native_legacy_swap_request=(uintptr_t)request;native_legacy_swap_surface=(uintptr_t)surface;
    native_legacy_swap_validation_checkpoint(accepted,reason,request,surface);
}
// Time of the pixel copy into the scanout buffer (counter ticks): swaps completed, last/maximum/sum, for the banner.
volatile uint64_t native_legacy_copy_n,native_legacy_copy_last,native_legacy_copy_max,native_legacy_copy_sum,native_legacy_copy_bytes_last,native_legacy_copy_bytes_sum;
void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes) {
    native_legacy_copy_bytes_last=bytes;native_legacy_copy_bytes_sum=native_legacy_copy_bytes_sum+bytes;
    native_legacy_copy_n=native_legacy_copy_n+1;native_legacy_copy_last=ticks;native_legacy_copy_sum=native_legacy_copy_sum+ticks;
    if(ticks>native_legacy_copy_max)native_legacy_copy_max=ticks;
    if(native_legacy_copy_n<=32) {
        uint64_t frequency;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
        printf("elden-fb: copy %u: %llu bytes in %llu us\n",(unsigned)native_legacy_copy_n,bytes,frequency?ticks*1000000/frequency:0);
    }
}
__attribute__((noinline)) void native_legacy_transfer_observed(IOReturn status,const void *request,uint64_t bytes) {
    native_legacy_transfer_calls=native_legacy_transfer_calls+1;
    if(status==kIOReturnSuccess)native_legacy_swap_stage(2);
    native_legacy_transfer_status=status;native_legacy_transfer_request=(uintptr_t)request;native_legacy_transfer_bytes=bytes;
    if(status!=kIOReturnSuccess && boot_progress_stage) {
        char message[120];snprintf(message,sizeof(message),"DISPLAY COPY FAILED status=%08x prepare=%u tries=%u",
          (unsigned)status,native_legacy_prepare_reason,native_legacy_prepare_attempts);
        boot_progress_stage(message);
    }
}
bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,uint32_t format) {
    return gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter,display,memory,stride,width,height,format);
}
void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status=(uint32_t)status;native_legacy_gpu_fallbacks=native_legacy_gpu_fallbacks+1;
}
__attribute__((noinline)) void native_legacy_retirement_observed(IOService *display) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(display);
    uint64_t current=0,pending=0;uint32_t completed=0,presented=0,frames=0;
    memcpy(&current,bytes+5472,8);memcpy(&pending,bytes+5480,8);
    memcpy(&completed,bytes+5820,4);memcpy(&presented,bytes+5824,4);memcpy(&frames,bytes+252,4);
    native_legacy_retired_current=current;native_legacy_retired_pending=pending;
    native_legacy_retired_generation=completed;native_legacy_presented_generation=presented;native_legacy_retired_frames=frames;
    native_legacy_retirement_calls=native_legacy_retirement_calls+1;
}
// The display object's properties as they are now (the registration copy above predates setDisplayRefreshProperties and the rest): for the
// UFS log. Returns the bytes written (NUL-terminated).
extern "C" unsigned native_legacy_properties_now(char *out,unsigned cap) {
    if(!out || !cap)return 0;
    out[0]=0;
    IOService *display=reinterpret_cast<IOService *>(native_legacy_object);
    if(!display)return 0;
    OSSerialize *xml=OSSerialize::withCapacity(8192);
    unsigned size=0;
    if(xml && display->serializeProperties(xml)) {
        size=xml->getLength();if(size>=cap)size=cap-1;
        memcpy(out,xml->text(),size);out[size]=0;
    }
    OSSafeReleaseNULL(xml);
    return size;
}
void native_legacy_registration_observed(IOService *display) {
    native_legacy_registration_calls=native_legacy_registration_calls+1;
    OSSerialize *xml=OSSerialize::withCapacity(2048);
    if(xml && display->serializeProperties(xml)) {
        unsigned size=xml->getLength();if(size>=sizeof(native_legacy_properties))size=sizeof(native_legacy_properties)-1;
        memcpy(native_legacy_properties,xml->text(),size);native_legacy_properties[size]=0;native_legacy_properties_length=size;
    }
    OSSafeReleaseNULL(xml);
}
void native_legacy_client_enter(task_t task,uint32_t type) {
    native_legacy_client_calls=native_legacy_client_calls+1;native_legacy_client_task=(uintptr_t)task;
    native_legacy_client_type=type;native_legacy_client_pid=task?proc_pid((proc_t)get_bsdtask_info(task)):0;
}
// Every framebuffer user client seen (object, pid), with what it does: the original client's vtable is copied and two entries (externalMethod, slot 168,
// and registerNotificationPort(port,type,refCon), slot 175) are pointed at wrappers that count and forward to the original function. The original code
// is not touched; only this object's vptr names the copy. XNU's ARM64 vptr points at slot 0 (the original code dispatches with ldr x8,[vptr,#slot*8]).
enum {kSeenClients=8,kSelectors=96,kRegEvents=8,kVtableSlots=256};
struct ClientStat {
    uintptr_t object;int pid;uint32_t calls,fails;uint32_t selector_calls[kSelectors],selector_fails[kSelectors],selector_status[kSelectors];
    unsigned regs;struct {uint32_t type;uint64_t port;uint32_t ref,status;} reg[kRegEvents];
    uint64_t sel6_first[3],sel6_last[3];uint32_t sel6_distinct;uint64_t sel6_seen[8][3];uint32_t sel6_calls[8],sel6_fails[8],sel6_status[8];
    uint32_t seq_count;struct {uint32_t a,b,c,status,done,presented;} seq[24];
    uintptr_t original_external,original_register;
};
static ClientStat seenClients[kSeenClients];static unsigned seenClientCount;
typedef IOReturn (*ExternalFn)(IOUserClient *,uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *);
typedef IOReturn (*RegisterFn)(IOUserClient *,mach_port_t,UInt32,UInt32);
static ClientStat *statFor(IOUserClient *client) {
    for(unsigned i=0;i<seenClientCount;++i)if(seenClients[i].object==(uintptr_t)client)return &seenClients[i];
    return nullptr;
}
static IOReturn wrappedExternal(IOUserClient *client,uint32_t selector,IOExternalMethodArguments *args,IOExternalMethodDispatch *dispatch,OSObject *target,void *ref) {
    ClientStat *stat=statFor(client);
    IOReturn status=stat?reinterpret_cast<ExternalFn>(stat->original_external)(client,selector,args,dispatch,target,ref):kIOReturnNotAttached;
    if(stat) {
        if(selector==6 && args && args->scalarInput && args->scalarInputCount>=3) {
            const uint64_t *in=args->scalarInput;
            if(!stat->sel6_distinct && !stat->sel6_first[0] && !stat->sel6_first[1])memcpy(stat->sel6_first,in,sizeof stat->sel6_first);
            memcpy(stat->sel6_last,in,sizeof stat->sel6_last);
            int at=-1;
            for(unsigned k=0;k<stat->sel6_distinct && k<8;++k)if(!memcmp(stat->sel6_seen[k],in,24))at=(int)k;
            if(at<0 && stat->sel6_distinct<8){at=(int)stat->sel6_distinct++;memcpy(stat->sel6_seen[at],in,24);}
            if(stat->seq_count<24){
                auto &e=stat->seq[stat->seq_count++];e.a=(uint32_t)in[0];e.b=(uint32_t)in[1];e.c=(uint32_t)in[2];e.status=(uint32_t)status;
                const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
                e.done=e.presented=0;if(object){memcpy(&e.done,object+5820,4);memcpy(&e.presented,object+5824,4);}
            }
            if(at>=0){++stat->sel6_calls[at];if(status)++stat->sel6_fails[at];stat->sel6_status[at]=(uint32_t)status;}
        }
        ++stat->calls;if(status)++stat->fails;
        if(selector<kSelectors){++stat->selector_calls[selector];if(status)++stat->selector_fails[selector];stat->selector_status[selector]=(uint32_t)status;}
    }
    return status;
}
static IOReturn wrappedRegister(IOUserClient *client,mach_port_t port,UInt32 type,UInt32 refCon) {
    ClientStat *stat=statFor(client);
    IOReturn status=stat?reinterpret_cast<RegisterFn>(stat->original_register)(client,port,type,refCon):kIOReturnNotAttached;
    if(stat && stat->regs<kRegEvents){auto &e=stat->reg[stat->regs++];e.type=type;e.port=(uint64_t)(uintptr_t)port;e.ref=refCon;e.status=(uint32_t)status;}
    return status;
}
static void interpose(IOUserClient *client,int pid) {
#if __has_feature(ptrauth_calls)
    // The vtable pointer and its entries are signed: a copied vtable would not authenticate. Clients are not interposed.
    (void)client;(void)pid;return;
#endif
    if(seenClientCount>=kSeenClients)return;
    ClientStat &stat=seenClients[seenClientCount];
    memset(&stat,0,sizeof stat);
    uintptr_t *vtable=*reinterpret_cast<uintptr_t **>(client);
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kVtableSlots*sizeof(uintptr_t)));
    if(!copy)return;
    memcpy(copy,vtable,kVtableSlots*sizeof(uintptr_t));
    stat.object=(uintptr_t)client;stat.pid=pid;stat.original_external=copy[168];stat.original_register=copy[175];
    copy[168]=(uintptr_t)&wrappedExternal;copy[175]=(uintptr_t)&wrappedRegister;
    ++seenClientCount;
    *reinterpret_cast<uintptr_t **>(client)=copy;
}
// The display object's state words the original wait selector tests (offsets 5832..5864, as dwords), for the log.
extern "C" unsigned native_legacy_state_words(char *out,unsigned cap) {
    out[0]=0;
    const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
    if(!object)return 0;
    unsigned at=snprintf(out,cap,"d+5808:");
    for(unsigned o=5808;o<5872 && at+16<cap;o+=4){uint32_t v;memcpy(&v,object+o,4);at+=snprintf(out+at,cap-at," %x",v);}
    return at;
}
extern "C" unsigned native_legacy_clients_dump(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    for(unsigned c=0;c<seenClientCount && at+120<cap;++c) {
        const ClientStat &s=seenClients[c];
        at+=snprintf(out+at,cap-at,"C%u pid=%d calls=%u fails=%u regs=%u",c,s.pid,s.calls,s.fails,s.regs);
        for(unsigned r=0;r<s.regs && r<kRegEvents && at+60<cap;++r)
            at+=snprintf(out+at,cap-at," reg(t%u,p%llx,r%x)=%x",s.reg[r].type,(unsigned long long)s.reg[r].port,s.reg[r].ref,s.reg[r].status);
        at+=snprintf(out+at,cap-at,"\n");
        for(unsigned k=0;k<s.sel6_distinct && k<8 && at+100<cap;++k)
            at+=snprintf(out+at,cap-at,"  sel6 args %llx %llx %llx: %u calls %u fails last %x\n",(unsigned long long)s.sel6_seen[k][0],(unsigned long long)s.sel6_seen[k][1],(unsigned long long)s.sel6_seen[k][2],s.sel6_calls[k],s.sel6_fails[k],s.sel6_status[k]);
        for(unsigned k=0;k<s.seq_count && at+90<cap;++k)
            at+=snprintf(out+at,cap-at,"  s6#%u %x %x %x -> %x [5820]=%x [5824]=%x\n",k,s.seq[k].a,s.seq[k].b,s.seq[k].c,s.seq[k].status,s.seq[k].done,s.seq[k].presented);
        unsigned n=0;
        for(unsigned sel=0;sel<kSelectors && at+40<cap;++sel) {
            if(!s.selector_calls[sel])continue;
            if(!n)at+=snprintf(out+at,cap-at,"  sel");
            at+=snprintf(out+at,cap-at," %u:%u/%u/%x",sel,s.selector_calls[sel],s.selector_fails[sel],s.selector_status[sel]);
            if(++n%6==0)at+=snprintf(out+at,cap-at,"\n  sel");
        }
        if(n)at+=snprintf(out+at,cap-at,"\n");
    }
    return at;
}
void native_legacy_client_observed(IOReturn status,IOUserClient *client) {
    if(client && !status)interpose(client,native_legacy_client_pid);
    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;
    if(client)strlcpy(native_legacy_client_class,client->getMetaClass()->getClassName(),sizeof(native_legacy_client_class));
    native_legacy_client_checkpoint();
}
__attribute__((noinline)) bool native_legacy_gop_mapping_observed(IOService *object,IOMemoryMap *mapping,uint32_t width,uint32_t height) {
    if((uintptr_t)object!=native_legacy_object)panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map=(uintptr_t)mapping;native_legacy_gop_virtual=mapping->getVirtualAddress();
    native_legacy_gop_physical=mapping->getPhysicalAddress();native_legacy_gop_bytes=mapping->getLength();
    native_legacy_gop_width=width;native_legacy_gop_height=height;
    if(boot_progress_pulse_anchor && !diagnosticAnchorMapping) {
        PE_Video anchorVideo={};
        if(!PE_current_console(&anchorVideo) && anchorVideo.v_depth==32 &&
           anchorVideo.v_rowBytes<=65536 &&
           anchorVideo.v_width==width && anchorVideo.v_height==height &&
           anchorVideo.v_baseAddr==mapping->getPhysicalAddress() && !anchorVideo.v_rotate) {
            mapping->retain();
            if(boot_progress_pulse_anchor(mapping->getVirtualAddress(),mapping->getLength(),width,height,
                (unsigned)anchorVideo.v_rowBytes))diagnosticAnchorMapping=mapping;
            else mapping->release();
        }
    }
    native_legacy_gop_mapping_checkpoint();
    unsigned enabled=0;PE_parse_boot_argn("offline-legacy-unit-scale",&enabled,sizeof(enabled));
    if(!enabled)return true;
    native_legacy_unit_scale_calls=native_legacy_unit_scale_calls+1;native_legacy_unit_scale_status=1;
    unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    PE_Video video={};
    // The value is the UI scale: logical points = actual scanout pixels / scale (1..3). It changes
    // only the published display-scale; the scanout copy still moves one actual pixel per pixel.
    if(enabled<1 || enabled>3 || phase!=4 || unitScaleChosen || PE_current_console(&video) ||
       video.v_width!=width || video.v_height!=height || video.v_rotate ||
       mapping->getPhysicalAddress()!=video.v_baseAddr)return false;
    // Explicit offline UI policy: `enabled` actual GOP scanout pixels per logical
    // point in each direction (1 = native pixels). This is not physical pixel density,
    // panel timing, an Apple device identity or a synthesized mode list.
    unitScaleChosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    if(!unitScaleChosen || !publishOrMatchWord(unitScaleChosen,"display-scale",enabled,unitScaleAdded) ||
       !publishOrMatchWord(unitScaleChosen,"display-rotation",video.v_rotate,unitRotationAdded)) {
        finishUnitScalePolicy(false);return false;
    }
    OSData *scale=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-scale"));
    OSData *rotation=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-rotation"));
    uint32_t actualScale=0,actualRotation=0;
    if(!scale || !rotation || scale->getLength()!=4 || rotation->getLength()!=4) {
        finishUnitScalePolicy(false);return false;
    }
    memcpy(&actualScale,scale->getBytesNoCopy(),4);memcpy(&actualRotation,rotation->getBytesNoCopy(),4);
    native_legacy_chosen_scale=actualScale;native_legacy_chosen_rotation=actualRotation;
    native_legacy_unit_scale_status=actualScale==enabled && actualRotation==video.v_rotate?0:2;
    if(native_legacy_unit_scale_status){finishUnitScalePolicy(false);return false;}
    return true;
}
__attribute__((noreturn,noinline)) void native_legacy_backend_guard(unsigned slot,void *object,void *caller) {
    native_legacy_guard_slot=slot;native_legacy_guard_object=(uintptr_t)object;native_legacy_guard_caller=(uintptr_t)caller;
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u handoff=%u/%u",
      slot,(uint64_t)(uintptr_t)caller,native_legacy_stage,native_legacy_pm_stage,
      native_legacy_swap_validation_result,native_legacy_swap_validation_reason,
      (unsigned)native_legacy_transfer_status,native_legacy_transfer_bytes,native_legacy_retirement_calls,
      native_legacy_prepare_reason,native_legacy_prepare_attempts);
}
void native_legacy_display_probe(void);
void native_legacy_display_probe(void) {
    // The registration path and optional original-userclient inspection both
    // reach this boot-thread entry. Run class constructors only once; a second
    // postModLoad would attempt to register the same metaclasses again.
    if(native_legacy_stage)return;
    native_legacy_stage=1;void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!handle){native_legacy_display_checkpoint();return;}
    native_legacy_display_static_init();native_gop_presenter_static_init();elden_backlight_service_static_init();elden_vtpv_static_init();native_legacy_meta_status=OSMetaClass::postModLoad(handle);
    if(native_legacy_meta_status){native_legacy_display_checkpoint();return;}
    PE_Video video={};native_legacy_stage=2;
    if(PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height || video.v_depth!=32
        || video.v_rotate || video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4
        || video.v_rowBytes>UINT64_MAX/video.v_height){native_legacy_display_checkpoint();return;}
    IOService *display=native_legacy_display_allocate();native_legacy_object=(uintptr_t)display;
    if(!display){native_legacy_display_checkpoint();return;}
    native_legacy_object_size=display->getMetaClass()->getClassSize();
    native_legacy_parent_match=(display->metaCast("IOMobileFramebufferLegacy") && display->metaCast("IOMobileFramebuffer") && display->metaCast("IOService"));
    native_legacy_stage=3;native_legacy_init_result=display->init();
    unsigned phase=1;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    if(native_legacy_init_result && (phase==2 || phase==3 || phase==4)) {
        // IOSurface matches the real IOBSD resource, published by bsd_autoconf.
        // Retain this actual object until that normal lifecycle boundary.
        pendingLegacyDisplay=display;return;
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
void native_legacy_display_late_probe(void);
extern void native_keystore_probe(void);   // KeyStoreProbe.cpp: boot-arg gated (offline-key-events / aks / offline-keystore), inert by default
extern void elden_touch_probe(void);       // EldenTouchProbe.cpp (build-elden-touch-24b156.py): boot-arg gated (elden-touch=<mask>), spawns a thread, inert by default
extern void elden_battery_probe(void);     // EldenBattery24B156.cpp (build-elden-battery-24b156.py): boot-arg gated (batt=<1..4>), spawns a thread, inert by default
extern void elden_wifi_probe(void);        // EldenWifi24B156.cpp (build-elden-wifi-24b156.py): boot-arg gated (wifi=<1..3>), spawns a thread, inert by default
extern void elden_iris_probe(void);        // EldenIris24B156.cpp (build-elden-iris-24b156.py): boot-arg gated (iris=1), spawns a thread, inert by default
extern void elden_buttons_probe(void);     // EldenButtonsProbe.cpp: /chosen elden-btns=<1|2>, inert by default
extern void elden_audio_probe(void);       // EldenAudioProbe.cpp: /chosen elden-audio=<1|2|3>, inert by default
extern void elden_sensors_probe(void);     // EldenSensorsProbe.cpp: /chosen elden-sns=2 or sns=2, inert by default
extern void elden_haptics_probe(void);     // EldenHapticsProbe.cpp: /chosen elden-haptics=<1|2>, inert by default
extern void elden_bt_probe(void);          // EldenBtPhase1Probe.cpp: /chosen elden-bt=<1|2|3|4>, inert by default
extern void elden_usb_xhci_probe(void);    // EldenUsbXhciProbe.cpp: /chosen elden-usb-host=<1|2|3>, inert by default
extern void elden_cam_probe(void);         // EldenCamProbe.cpp: /chosen elden-cam=<1|2>, inert by default
extern void elden_cam_p2_probe(void);      // EldenCamP2Probe.cpp: /chosen elden-cam=<3|4|5>, inert by default
extern void elden_dp_probe(void);          // EldenDpProbe.cpp: /chosen elden-dp=<1|2>, inert by default
void native_legacy_display_late_probe(void) {
    // elden: only the display and the (boot-arg gated) keystore state service. The sheng board drivers (cpufreq, GPU power, touch/HID,
    // Wi-Fi, Bluetooth, USB, ADSP, battery, audio, buttons, DPU, software AES, thermal, video) do not exist on this board.
    native_keystore_probe();
    elden_touch_probe();
    elden_battery_probe();
    elden_wifi_probe();
    elden_vtpv_publish();
    elden_iris_probe();
    elden_buttons_probe();
    elden_audio_probe();
    elden_sensors_probe();
    elden_haptics_probe();
    elden_bt_probe();
    elden_usb_xhci_probe();
    elden_cam_probe();
    elden_cam_p2_probe();
    elden_dp_probe();
    IOService *display=pendingLegacyDisplay;if(!display){native_legacy_display_checkpoint();return;}pendingLegacyDisplay=nullptr;
    native_legacy_surface_status=OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    // The IOSurface root service: iOS and iPadOS name it IOCoreSurfaceRoot; macOS leaves it unnamed, so its name is its class,
    // IOSurfaceRoot. IONameMatch takes either.
    OSDictionary *matching=OSDictionary::withCapacity(1);
    {
        const OSObject *names[]={OSString::withCString("IOCoreSurfaceRoot"),OSString::withCString("IOSurfaceRoot")};
        OSArray *list=names[0] && names[1]?OSArray::withObjects(names,2):nullptr;
        if(!matching || !list || !matching->setObject(gIONameMatchKey,list))OSSafeReleaseNULL(matching);
        OSSafeReleaseNULL(list);
        for(const OSObject *name:names)if(name)name->release();
    }
    IOService *surface=matching?IOService::waitForMatchingService(matching,5000000000ULL):nullptr;
    native_legacy_surface_found=surface!=nullptr;OSSafeReleaseNULL(surface);OSSafeReleaseNULL(matching);
    PE_Video video={};
    if(!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video)
        && video.v_baseAddr && video.v_width && video.v_height && video.v_depth==32
        && !video.v_rotate && video.v_width<=16384 && video.v_height<=16384
        && video.v_rowBytes>=video.v_width*4 && video.v_rowBytes<=UINT64_MAX/video.v_height) {
        native_legacy_video_base=video.v_baseAddr;native_legacy_video_bytes=video.v_rowBytes*video.v_height;
        eldenCheckGopGeometry(video);
        // A real firmware framebuffer resource, with addresses and extent
        // obtained from the actual GOP handoff. It has no invented compatible,
        // display list, panel timing, GPU/fence completion or vendor registers.
        // A plain service: an IOPlatformDevice expects the platform expert as its provider (compareName calls it), not the resources.
        native_legacy_stage=4;IOService *nub=new IOService;
        native_legacy_nub=(uintptr_t)nub;bool nubAttached=false,nubStarted=false,attached=false,started=false;
        IORegistryEntry *displayTreeParent=nullptr;bool dtAttached=false;
        IOService *parent=IOService::getResourceService();
        IODeviceMemory *memory=IODeviceMemory::withRange(video.v_baseAddr,video.v_rowBytes*video.v_height);
        OSArray *ranges=OSArray::withCapacity(1);
        if(nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);nub->setDeviceMemory(ranges);nub->setName("NativeGOPFramebuffer");
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
            // macOS: the panel's density (12.4 inch, 3048 x 2032: 294 dots per inch), which the framebuffer reports as its dot pitch
            // and turns into the display's physical size. Without one WindowServer saw a 0 x 0 inch panel and made the unscaled
            // 3048 x 2032 mode the default (macOS run40); with it the default is the 2x mode, 1524 x 1016 points.
            {
                const uint32_t dotsPerInch=294;
                if(OSData *pitch=OSData::withBytes(&dotsPerInch,sizeof(dotsPerInch))){nub->setProperty("dot-pitch",pitch);pitch->release();}
            }
#endif
            {
                // elden: the panel is 118 x 190 mm (board.toml). iPadOS has no reason to read a dot pitch from a GOP provider, so it is
                // published only on request (elden-fb-dot-pitch=1, dots per inch from the board size) to compare against the stock behaviour.
                unsigned wantPitch=0;PE_parse_boot_argn("elden-fb-dot-pitch",&wantPitch,sizeof(wantPitch));
                if(wantPitch==1) {
                    const uint32_t dotsPerInch=kEldenGopDotsPerInch;
                    if(OSData *pitch=OSData::withBytes(&dotsPerInch,sizeof(dotsPerInch))){nub->setProperty("dot-pitch",pitch);pitch->release();}
                }
            }
            nubAttached=nub->attach(parent);if(nubAttached)nubStarted=nub->start(parent);
            if(nubStarted) {
                unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
                if(phase==4) {
                    // This is the actually implemented GOP display subsystem,
                    // attached to its real firmware framebuffer memory resource.
                    // No Apple/vendor compatible or panel timing is supplied.
                    displayTreeParent=IORegistryEntry::fromPath("/arm-io",gIODTPlane);
                    const char type[]="display-subsystem";OSData *data=OSData::withBytes(type,sizeof(type));
                    if(displayTreeParent && data && nub->setProperty("device_type",data)) {
                        nub->setName("gop-display",gIODTPlane);dtAttached=nub->attachToParent(displayTreeParent,gIODTPlane);
                    }
                    OSSafeReleaseNULL(data);native_legacy_dt_attached=dtAttached;
                }
                if(phase==3) {
                    IOService *presenter=native_gop_presenter_create();bool presenterAttached=false;
                    if(presenter && presenter->init() && (presenterAttached=presenter->attach(nub)) && presenter->start(nub)) {
                        // Explicit own transport service only. The incomplete
                        // original framebuffer backend is never published.
                        activeGOPPresenter=presenter;activeGOPNub=nub;nub=nullptr;nubAttached=false;nubStarted=false;
                    } else {if(presenterAttached)presenter->detach(nub);OSSafeReleaseNULL(presenter);}
                } else {
                    SInt32 score=0;native_legacy_probe_match=(phase!=4 || dtAttached) && display->probe(nub,&score)==display;
                    if(native_legacy_probe_match)attached=display->attach(nub);
                    if(attached){
                        if(phase==4)elden_lcd_24b156_prepare();
                        native_legacy_stage=5;started=display->start(nub);native_legacy_start_result=started;
                        if(!started && phase==4)elden_lcd_24b156_cancel_start();
                    }
                    if(started && phase==4) {
                        activeLegacyDisplay=display;activeGOPNub=nub;native_legacy_stage=10;
                        {
                            unsigned gpu=0;PE_parse_boot_argn("fb-gpu",&gpu,sizeof gpu);
                            if(gpu==1) {
                                IOService *handoff=native_gop_presenter_create();
                                // Not a child of the display subsystem's node: the original display code enumerates that node's children (int-075/077:
                                // SpringBoard found no display and crashed with the presenter attached there, registered or not).
                                IOService *home=IOService::getResourceService();
                                bool handoffAttached=false;
                                if(handoff && home)native_gop_presenter_set_source(handoff,nub);
                                if(handoff && home && handoff->init() && (handoffAttached=handoff->attach(home)) && handoff->start(home))gpuHandoffPresenter=handoff;
                                else {if(handoffAttached)handoff->detach(home);OSSafeReleaseNULL(handoff);}
                            }
                        }
                        finishUnitScalePolicy(true);
                        OSSafeReleaseNULL(displayTreeParent);
                        elden_lcd_24b156_activate(display);
                        native_legacy_display_checkpoint();return;
                    }
                }
            }
        }
        native_legacy_stage=6;finishUnitScalePolicy(false);
        if(started)display->stop(nub);if(attached)display->detach(nub);
        if(dtAttached)nub->detachFromParent(displayTreeParent,gIODTPlane);
        if(nubStarted)nub->stop(parent);if(nubAttached)nub->detach(parent);
        OSSafeReleaseNULL(ranges);OSSafeReleaseNULL(memory);OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
}

extern "C" bool native_gop_gpu_flip_ready(IOService *presenter);
extern "C" bool native_gop_gpu_offer_flip(IOService *presenter, void *display, IOMemoryDescriptor *memory,
                                         uint64_t stride, uint32_t width, uint32_t height, uint32_t format,
                                         uint64_t ticket, uint32_t slot, bool *ordered);

extern "C" bool native_legacy_gpu_flip_ready(void)
{
    return gpuHandoffPresenter && native_gop_gpu_flip_ready(gpuHandoffPresenter);
}

extern "C" bool native_legacy_gpu_offer_flip(void *display, IOMemoryDescriptor *memory, uint64_t stride,
                                            uint32_t width, uint32_t height, uint32_t format,
                                            uint64_t ticket, uint32_t slot, bool *ordered)
{
    return gpuHandoffPresenter && native_gop_gpu_offer_flip(gpuHandoffPresenter, display, memory,
                                                            stride, width, height, format, ticket, slot, ordered);
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included after the LegacyDisplayProbe.cpp GOP publication state.
#include <kern/clock.h>
#include <mach/vm_param.h>

namespace {
// Linux sm8750.dtsi places MDP at 0x0ae01000. The DPU 12.0 SM8750
// catalog puts DSI controllers 0 and 1 at offsets 0x35000 and 0x36000.
constexpr IOPhysicalAddress64 kPanelInterfaces[] = {0x0ae36000, 0x0ae37000};
constexpr IOByteCount kPanelInterfaceBytes = 0x4bc;
constexpr unsigned kPanelTimingEnable = 0x000;
constexpr unsigned kPanelHsyncCtl = 0x008;
constexpr unsigned kPanelVsyncPeriod = 0x00c;
constexpr unsigned kPanelCountEnable = 0x0a8;
constexpr unsigned kPanelFrameCount = 0x0ac;
constexpr unsigned kPanelLineCount = 0x0b0;
constexpr unsigned kPanelMisrControl = 0x180;
constexpr unsigned kPanelMisrSignature = 0x184;
constexpr unsigned kPanelStatus = 0x26c;
// DPU video data, one frame per signature, with continuous refresh.
constexpr uint32_t kPanelMisrEnable = 1U << 8;
constexpr uint32_t kPanelMisrReady = 1U << 9;
constexpr uint32_t kPanelMisrClear = 1U << 10;
constexpr uint32_t kPanelMisrInputData = 1U << 24;
constexpr uint32_t kPanelMisrConfig = (1U << 31) | kPanelMisrInputData | kPanelMisrEnable | 1;
static_assert(kPanelStatus + sizeof(uint32_t) <= kPanelInterfaceBytes);

struct EldenPanelMap {
    IOMemoryMap *mapping = nullptr;
    bool ownsMisr = false;
    uint32_t inheritedMisr = 0;

    ~EldenPanelMap()
    {
        stopMisr();
        OSSafeReleaseNULL(mapping);
    }

    bool open(IOPhysicalAddress64 physical)
    {
        IODeviceMemory *memory = IODeviceMemory::withRange(physical, kPanelInterfaceBytes);
        if (!memory)
            return false;
        mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        return mapping && mapping->getVirtualAddress() &&
            mapping->getPhysicalAddress() == physical &&
            mapping->getLength() == kPanelInterfaceBytes;
    }

    uint32_t read(unsigned offset) const
    {
        const auto address = mapping->getVirtualAddress() + offset;
        return *reinterpret_cast<const volatile uint32_t *>(address);
    }

    bool startMisr()
    {
        inheritedMisr = read(kPanelMisrControl);
        // The inherited video-data selector may be set with capture disabled.
        // Preserve that selector. Decline any active or different profile.
        if (inheritedMisr != 0 && inheritedMisr != kPanelMisrInputData)
            return false;
        ownsMisr = true;
        writeMisr(kPanelMisrClear);
        writeMisr(kPanelMisrConfig);
        return (read(kPanelMisrControl) & ~kPanelMisrReady) == kPanelMisrConfig;
    }

    void stopMisr()
    {
        if (!ownsMisr)
            return;
        writeMisr(kPanelMisrClear);
        writeMisr(inheritedMisr);
        ownsMisr = false;
    }

private:
    void writeMisr(uint32_t value)
    {
        const auto address = mapping->getVirtualAddress() + kPanelMisrControl;
        *reinterpret_cast<volatile uint32_t *>(address) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct EldenPanelSample {
    uint64_t ticks;
    uint32_t status, enable, countEnable, hsync, vsyncPeriod, frame, line;

    bool readable() const
    {
        return status != UINT32_MAX && enable != UINT32_MAX && countEnable != UINT32_MAX;
    }

    bool active() const
    {
        return readable() && (status & 1);
    }
};

static bool eldenPanelHasGop()
{
    PE_Video video{};
    return PAGE_SIZE == 4096 && activeLegacyDisplay && native_legacy_stage == 10 &&
        native_legacy_gop_map && native_legacy_gop_physical == kEldenGopBase &&
        native_legacy_gop_width == 1904 && native_legacy_gop_height == 3040 &&
        native_legacy_gop_bytes >= uint64_t(kEldenGopRowBytes) * 3040 &&
        !PE_current_console(&video) && video.v_baseAddr == kEldenGopBase &&
        video.v_width == 1904 && video.v_height == 3040 && video.v_depth == 32 &&
        video.v_rowBytes == kEldenGopRowBytes && !video.v_rotate;
}

static EldenPanelSample eldenPanelSample(const EldenPanelMap &panel)
{
    EldenPanelSample sample{};
    sample.status = panel.read(kPanelStatus);
    sample.enable = panel.read(kPanelTimingEnable);
    sample.countEnable = panel.read(kPanelCountEnable);
    if (sample.active() && (sample.enable & 1)) {
        sample.hsync = panel.read(kPanelHsyncCtl);
        sample.vsyncPeriod = panel.read(kPanelVsyncPeriod);
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            sample.frame = panel.read(kPanelFrameCount);
            sample.line = panel.read(kPanelLineCount) & 0xffff;
            const uint64_t ticks = mach_absolute_time();
            if (sample.frame == panel.read(kPanelFrameCount)) {
                sample.ticks = ticks;
                break;
            }
        }
    }
    return sample;
}

static void eldenPanelPrint(unsigned intf, const EldenPanelSample &first,
                           const EldenPanelSample &last)
{
    uint64_t ns = 0;
    if (first.ticks && last.ticks > first.ticks)
        absolutetime_to_nanoseconds(last.ticks - first.ticks, &ns);
    const uint64_t us = ns / 1000;
    const uint32_t delta = us ? last.frame - first.frame : 0;
    const bool stable = first.hsync && first.hsync != UINT32_MAX && first.hsync == last.hsync &&
        first.vsyncPeriod && first.vsyncPeriod != UINT32_MAX && first.vsyncPeriod == last.vsyncPeriod;
    const bool valid = stable && us >= 500000 && us <= 1500000 && delta && delta <= 1000;
    const uint64_t mhz = valid ? uint64_t(delta) * 1000000000 / us : 0;
    const uint32_t htotal = first.hsync >> 16;
    const uint32_t vtotal = htotal && first.vsyncPeriod % htotal == 0 ? first.vsyncPeriod / htotal : 0;
    uint64_t phaseMillihertz = 0;
    if (valid && vtotal && vtotal <= 65536 && first.line < vtotal && last.line < vtotal) {
        const uint64_t lines = uint64_t(delta) * vtotal + last.line - first.line;
        phaseMillihertz = lines * 1000000000 / (us * vtotal);
    }
    IOLog("ELDEN-PANEL: intf=%u readable=%u/%u active=%u/%u enable=%#x/%#x count_en=%#x/%#x "
          "frame=%u/%u line=%u/%u delta=%u interval_us=%llu hz_milli=%llu valid=%u hsync=%#x/%#x period=%u/%u phase_hz_milli=%llu\n",
          intf, unsigned(first.readable()), unsigned(last.readable()), unsigned(first.active()), unsigned(last.active()),
          first.enable, last.enable, first.countEnable, last.countEnable,
          first.frame, last.frame, first.line, last.line, delta, us, mhz, unsigned(valid),
          first.hsync, last.hsync, first.vsyncPeriod, last.vsyncPeriod, phaseMillihertz);
}
} // namespace

// Run from an ordinary sleepable kernel thread while the primary GOP is live.
extern "C" void elden_panel_timing_report(void)
{
    if (ml_at_interrupt_context() || !ml_get_interrupts_enabled())
        return;
    if (!eldenPanelHasGop()) {
        IOLog("ELDEN-PANEL: refused GOP geometry or publication state\n");
        return;
    }
    EldenPanelMap panels[2];
    for (unsigned i = 0; i < 2; ++i) {
        if (!panels[i].open(kPanelInterfaces[i])) {
            IOLog("ELDEN-PANEL: refused intf=%u mapping\n", i + 1);
            return;
        }
    }

    const EldenPanelSample initial[] = {eldenPanelSample(panels[0]), eldenPanelSample(panels[1])};
    if (!initial[0].active() || !initial[1].active() || !(initial[0].enable & initial[1].enable & 1)) {
        IOLog("ELDEN-PANEL: two active DSI interfaces required for a cadence sample\n");
        for (unsigned i = 0; i < 2; ++i)
            eldenPanelPrint(i + 1, initial[i], initial[i]);
        return;
    }
    // The inherited video counters run with COUNT_EN reading zero.
    IOSleep(750);
    if (!eldenPanelHasGop()) {
        IOLog("ELDEN-PANEL: GOP changed during sample\n");
        return;
    }
    const EldenPanelSample last[] = {eldenPanelSample(panels[0]), eldenPanelSample(panels[1])};
    for (unsigned i = 0; i < 2; ++i)
        eldenPanelPrint(i + 1, initial[i], last[i]);
}

// Optional scanout-content evidence. Each record includes both hardware
// signatures at the same frame number. Pixels and display timings stay in place.
extern "C" void elden_panel_frame_report(void)
{
    if (ml_at_interrupt_context() || !ml_get_interrupts_enabled() || !eldenPanelHasGop()) {
        IOLog("ELDEN-PANEL-FRAMES: refused inactive GOP\n");
        return;
    }
    EldenPanelMap panels[2];
    for (unsigned i = 0; i < 2; ++i) {
        if (!panels[i].open(kPanelInterfaces[i])) {
            IOLog("ELDEN-PANEL-FRAMES: refused intf=%u mapping\n", i + 1);
            return;
        }
        const EldenPanelSample mode = eldenPanelSample(panels[i]);
        if (!mode.active() || !(mode.enable & 1) || mode.hsync != 0x01a80010 ||
            mode.vsyncPeriod != 1441600) {
            IOLog("ELDEN-PANEL-FRAMES: refused intf=%u timing\n", i + 1);
            return;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (!panels[i].startMisr()) {
            IOLog("ELDEN-PANEL-FRAMES: refused intf=%u MISR before=%#x control=%#x attempted=%u\n",
                  i + 1, panels[i].inheritedMisr, panels[i].read(kPanelMisrControl), unsigned(panels[i].ownsMisr));
            return;
        }
    }
    struct Frame {
        uint64_t us;
        uint32_t sequence, first, second, line;
    };
    constexpr unsigned frameLimit = 320;
    auto *frames = static_cast<Frame *>(IOMalloc(sizeof(Frame) * frameLimit));
    if (!frames) {
        IOLog("ELDEN-PANEL-FRAMES: refused capture allocation\n");
        return;
    }
    const uint64_t start = probeNowUs();
    IOLog("ELDEN-PANEL-FRAMES: ready startUs=%llu\n", start);
    unsigned count = 0;
    while (count < frameLimit && probeNowUs() - start < 2600000) {
        const uint32_t seq = panels[0].read(kPanelFrameCount);
        const uint32_t line = panels[0].read(kPanelLineCount) & 0xffff;
        const bool early = line < 1300;
        const bool fresh = !count || seq != frames[count - 1].sequence;
        const bool ready = (panels[0].read(kPanelMisrControl) &
                            panels[1].read(kPanelMisrControl) & kPanelMisrReady);
        if (early && fresh && ready && seq == panels[1].read(kPanelFrameCount)) {
            const uint32_t first = panels[0].read(kPanelMisrSignature);
            const uint32_t second = panels[1].read(kPanelMisrSignature);
            const uint64_t now = probeNowUs();
            if (seq == panels[0].read(kPanelFrameCount) && seq == panels[1].read(kPanelFrameCount))
                frames[count++] = {now, seq, first, second, line};
        }
        IOSleep(2);
    }
    for (auto &panel : panels)
        panel.stopMisr();
    for (unsigned i = 0; i < count; ++i) {
        const Frame &f = frames[i];
        IOLog("ELDEN-PANEL-FRAMES: seq=%u atUs=%llu line=%u crc=%08x/%08x\n",
              f.sequence, f.us, f.line, f.first, f.second);
    }
    IOLog("ELDEN-PANEL-FRAMES: end samples=%u restored=%#x/%#x\n", count,
          panels[0].read(kPanelMisrControl), panels[1].read(kPanelMisrControl));
    IOFree(frames, sizeof(Frame) * frameLimit);
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Include after EldenPanelTiming.inc in the 24B156 display probe.

extern "C" void elden_panel_route_report(void);

namespace {
constexpr IOPhysicalAddress64 kEldenRouteMdss = 0x0ae00000;
constexpr IOPhysicalAddress64 kEldenRouteMdp = 0x0ae01000;
constexpr unsigned kEldenRouteCtlCount = 6;
constexpr unsigned kEldenRouteMixerCount = 8;
constexpr uint32_t kEldenRouteDsiMask = 0x6; // INTF1 and INTF2

struct EldenRouteRegion {
    IOMemoryMap *map = nullptr;
    uintptr_t address = 0;
    IOByteCount length = 0;

    ~EldenRouteRegion()
    {
        OSSafeReleaseNULL(map);
    }

    bool open(IOPhysicalAddress64 physical, IOByteCount bytes, IOOptionBits access = kIOMapReadOnly)
    {
        IODeviceMemory *memory = IODeviceMemory::withRange(physical, bytes);
        if (!memory)
            return false;
        map = memory->map(kIOMapAnywhere | kIOMapInhibitCache | access);
        memory->release();
        if (!map || map->getPhysicalAddress() != physical || map->getLength() != bytes)
            return false;
        const auto virtualAddress = map->getVirtualAddress();
        if (!virtualAddress || (virtualAddress & 3) || bytes > UINTPTR_MAX - virtualAddress)
            return false;
        address = virtualAddress;
        length = bytes;
        return true;
    }

    uint32_t read(unsigned offset) const
    {
        if (!address || (offset & 3) || offset >= length || length - offset < sizeof(uint32_t))
            return UINT32_MAX;
        return *reinterpret_cast<const volatile uint32_t *>(address + offset);
    }
};

struct EldenRouteCtl {
    uint32_t top, status, flush, dsc, intf, fetch, active, layers, master;
    uint32_t legacy[6];
    bool mapped;

    uint32_t dsiMask() const
    {
        if (!mapped || intf == UINT32_MAX || top == UINT32_MAX)
            return 0;
        if (intf)
            return intf & kEldenRouteDsiMask;
        // CTL_TOP uses enum dpu_intf in legacy routing. INTF_0 starts at 1.
        const unsigned legacyIntf = (top >> 4) & 0xf;
        return legacyIntf == 2 || legacyIntf == 3 ? 1U << (legacyIntf - 1) : 0;
    }
};

static EldenRouteCtl eldenRouteReadCtl(unsigned ctl)
{
    EldenRouteRegion region;
    if (!region.open(kEldenRouteMdp + 0x15000 + 0x1000 * ctl, 0x1000))
        return {};
    return {region.read(0x14), region.read(0x64), region.read(0x18),
            region.read(0xe8), region.read(0xf4), region.read(0xfc),
            region.read(0x12c), region.read(0x130), region.read(0x134),
            {region.read(0), region.read(4), region.read(8), region.read(0xc),
             region.read(0x10), region.read(0x24)}, true};
}

// DPU v12 LM source slots: type[7:6]=DMA(0)/VIG(1), rect[5:4],
// index[3:0]. Report hints using the CTL fetch/active mask bit positions.
static uint32_t eldenRouteMixerSources(uint32_t word)
{
    uint32_t pipes = 0;
    for (unsigned shift = 0; shift < 16; shift += 8) {
        const unsigned source = (word >> shift) & 0xff;
        const unsigned index = source & 0xf;
        if ((source >> 6) == 0 && index < 6)
            pipes |= 1U << index;
        if ((source >> 6) == 1 && index < 4)
            pipes |= 1U << (16 + index);
    }
    return pipes;
}

static uint32_t eldenRouteMixerReport(unsigned lm)
{
    EldenRouteRegion region;
    if (!region.open(kEldenRouteMdp + 0x44000 + 0x1000 * lm, 0x400)) {
        IOLog("ELDEN-ROUTE: lm=%u mapping-refused\n", lm);
        return 0;
    }
    const uint32_t background = region.read(0x14);
    uint32_t stages[11];
    uint32_t pipes = eldenRouteMixerSources(background);
    for (unsigned i = 0; i < 11; ++i) {
        stages[i] = region.read(0x44 + i * 0x30);
        pipes |= eldenRouteMixerSources(stages[i]);
    }
    IOLog("ELDEN-ROUTE: lm=%u op=%#x size=%#x bg=%#x fg=%x/%x/%x/%x/%x/%x/%x/%x/%x/%x/%x pipe_hint=%#x\n",
          lm, region.read(0), region.read(4), background,
          stages[0], stages[1], stages[2], stages[3], stages[4], stages[5], stages[6],
          stages[7], stages[8], stages[9], stages[10], pipes);
    return pipes;
}

struct EldenRoutePipe {
    const char *name;
    unsigned offset, fetchBit, flushBit;
};

// Linux DPU 12.0 SM8750 catalog and CTL fetch/flush tables.
constexpr EldenRoutePipe kEldenRoutePipes[] = {
    {"vig0", 0x04000, 16, 0}, {"vig1", 0x06000, 17, 1},
    {"vig2", 0x08000, 18, 2}, {"vig3", 0x0a000, 19, 18},
    {"dma0", 0x24000, 0, 11}, {"dma1", 0x26000, 1, 12},
    {"dma2", 0x28000, 2, 24}, {"dma3", 0x2a000, 3, 25},
    {"dma4", 0x2c000, 4, 13}, {"dma5", 0x2e000, 5, 14},
};

static void eldenRoutePipeReport(const EldenRoutePipe &pipe, uint32_t hints)
{
    EldenRouteRegion region;
    const bool hinted = hints & (1U << pipe.fetchBit);
    if (!region.open(kEldenRouteMdp + pipe.offset, 0x344)) {
        if (hinted)
            IOLog("ELDEN-ROUTE: pipe=%s mapping-refused\n", pipe.name);
        return;
    }
    const uint32_t source0 = region.read(0x14);
    const uint32_t source1 = region.read(0x18);
    const uint32_t stride = region.read(0x24);
    const uint32_t sourceSize = region.read(0);
    const bool programmed = source0 && source0 != UINT32_MAX && stride && stride != UINT32_MAX &&
        sourceSize && sourceSize != UINT32_MAX;
    if (!hinted && !programmed)
        return;
    IOLog("ELDEN-ROUTE: pipe=%s offset=%#x hint=%u flush_bit=%u sz=%#x img=%#x xy=%#x out=%#x outxy=%#x "
          "addr=%x/%x/%x/%x stride=%x/%x fmt=%#x unpack=%#x op=%#x rect=%#x rect1sz=%#x rect1xy=%#x src_secure=%#x\n",
          pipe.name, pipe.offset, unsigned(hinted), pipe.flushBit,
          sourceSize, region.read(4), region.read(8), region.read(0xc), region.read(0x10),
          source0, source1, region.read(0x1c), region.read(0x20), stride, region.read(0x28),
          region.read(0x30), region.read(0x34), region.read(0x38), region.read(0x170),
          region.read(0x16c), region.read(0x168), region.read(0x70));
}

static void eldenRouteSmmuStream(const EldenRouteRegion &global, const EldenRouteRegion &gr1,
                                uint32_t sid, uint32_t scr0, uint32_t id0, uint32_t id1)
{
    constexpr IOPhysicalAddress64 base = 0x15000000;
    constexpr unsigned aperture = 0x100000; // sm8750.dtsi apps_smmu
    const bool extended = (id0 & 0x100) && (scr0 & 8);
    const uint32_t sidMask = extended ? 0xffff : 0x7fff;
    unsigned matches = 0, selected = 0;
    uint32_t smr = 0, s2cr = 0;
    for (unsigned group = 0; group < (id0 & 0xff); ++group) {
        const uint32_t entry = global.read(0x800 + 4 * group);
        const uint32_t route = global.read(0xc00 + 4 * group);
        if (entry == UINT32_MAX || route == UINT32_MAX ||
            !(extended ? route & (1U << 10) : entry & (1U << 31)) ||
            ((entry ^ sid) & sidMask & ~(entry >> 16)))
            continue;
        if (++matches == 1) {
            selected = group;
            smr = entry;
            s2cr = route;
        }
    }
    if (matches != 1) {
        IOLog("ELDEN-ROUTE: sid=%#x matches=%u\n", sid, matches);
        return;
    }

    const unsigned type = (s2cr >> 16) & 3;
    const unsigned bank = s2cr & 0xff;
    const unsigned bankOffset = ((2U << ((id1 >> 28) & 7)) + bank) << 12;
    EldenRouteRegion context;
    if (type != 0 || bank >= (id1 & 0xff) || bankOffset > aperture - 0x1000 ||
        !gr1.address || !context.open(base + bankOffset, 0x1000)) {
        IOLog("ELDEN-ROUTE: sid=%#x group=%u smr=%#x s2cr=%#x type=%u bank=%u context=unread\n",
              sid, selected, smr, s2cr, type, bank);
        return;
    }
    IOLog("ELDEN-ROUTE: sid=%#x group=%u smr=%#x s2cr=%#x type=%u bank=%u "
          "cbar=%#x cba2r=%#x sctlr=%#x tcr=%#x ttbr0=%08x%08x fsr=%#x\n",
          sid, selected, smr, s2cr, type, bank, gr1.read(4 * bank), gr1.read(0x800 + 4 * bank),
          context.read(0), context.read(0x30), context.read(0x24), context.read(0x20), context.read(0x58));
}

static void eldenRouteSmmuReport()
{
    EldenRouteRegion global;
    if (!global.open(0x15000000, 0x1000)) {
        IOLog("ELDEN-ROUTE: SMMU global mapping-refused\n");
        return;
    }
    const uint32_t scr0 = global.read(0), id0 = global.read(0x20), id1 = global.read(0x24);
    // Qualify the same 4 KiB MMU-500 register geometry used by Elden UFS.
    if (scr0 == UINT32_MAX || id0 == UINT32_MAX || id1 == UINT32_MAX ||
        !(id0 & (1U << 27)) || !(id0 & 0xff) || (id1 & (1U << 31))) {
        IOLog("ELDEN-ROUTE: SMMU unsupported scr0=%#x id0=%#x id1=%#x\n", scr0, id0, id1);
        return;
    }
    IOLog("ELDEN-ROUTE: SMMU scr0=%#x id0=%#x id1=%#x\n", scr0, id0, id1);
    EldenRouteRegion gr1;
    gr1.open(0x15001000, 0x1000);
    // SM8750 MDSS iommus <&apps_smmu 0x800 0x2>.
    eldenRouteSmmuStream(global, gr1, 0x800, scr0, id0, id1);
    eldenRouteSmmuStream(global, gr1, 0x802, scr0, id0, id1);
}
} // namespace

// Read-only colour path state: DSPP0/1 PCC and GC (DPU 12 sblk +0x1700/+0x17c0),
// the CTL0 DSPP sub-flush words, PINGPONG0/1 dither and the DSI0/1 command DMA setup.
static void eldenRouteColorReport()
{
    static const struct { const char *name; IOPhysicalAddress64 base; unsigned words; } blocks[] = {
        {"dspp0-pcc", 0x0ae56700, 13}, {"dspp0-gc", 0x0ae567c0, 8},
        {"dspp1-pcc", 0x0ae58700, 13}, {"dspp1-gc", 0x0ae587c0, 8},
        {"ctl0-dspp-flush", 0x0ae1613c, 4}, {"pp0-dither", 0x0ae6a0e0, 4}, {"pp1-dither", 0x0ae6b0e0, 4},
        {"dsi0-ctrl", 0x0ae94000, 2}, {"dsi0-dma", 0x0ae94038, 5}, {"dsi0-trig", 0x0ae94080, 4},
        {"dsi1-ctrl", 0x0ae96000, 2}, {"dsi1-dma", 0x0ae96038, 5}, {"dsi1-trig", 0x0ae96080, 4},
    };
    for (const auto &block : blocks) {
        const IOPhysicalAddress64 page = block.base & ~IOPhysicalAddress64(0xfff);
        EldenRouteRegion region;
        if (!region.open(page, 0x1000)) {
            IOLog("ELDEN-COLOR: %s mapping-refused\n", block.name);
            continue;
        }
        char line[160];
        unsigned used = 0;
        for (unsigned i = 0; i < block.words && used + 12 < sizeof(line); ++i)
            used += snprintf(line + used, sizeof(line) - used, " %08x", region.read(unsigned(block.base - page) + 4 * i));
        IOLog("ELDEN-COLOR: %s@%#llx%s\n", block.name, block.base, line);
    }
}

extern "C" void elden_panel_route_report(void)
{
    if (ml_at_interrupt_context() || !ml_get_interrupts_enabled())
        return;
    if (!eldenPanelHasGop()) {
        IOLog("ELDEN-ROUTE: refused GOP geometry or publication state\n");
        return;
    }
    uint32_t mixers = 0;
    for (unsigned i = 0; i < 2; ++i) {
        EldenRouteRegion region;
        if (!region.open(kPanelInterfaces[i], kPanelInterfaceBytes)) {
            IOLog("ELDEN-ROUTE: intf=%u mapping-refused\n", i + 1);
            return;
        }
        const uint32_t enabled = region.read(kPanelTimingEnable);
        const uint32_t status = region.read(kPanelStatus);
        const uint32_t mux = region.read(0x25c);
        const unsigned pingpong = mux & 0xf;
        IOLog("ELDEN-ROUTE: intf=%u enable=%#x status=%#x mux=%#x hsync=%#x period=%u frame=%u line=%u\n",
              i + 1, enabled, status, mux, region.read(kPanelHsyncCtl),
              region.read(kPanelVsyncPeriod), region.read(kPanelFrameCount), region.read(kPanelLineCount));
        if (enabled == UINT32_MAX || status == UINT32_MAX || !(enabled & status & 1)) {
            IOLog("ELDEN-ROUTE: refused inactive bonded display\n");
            return;
        }
        // Each SM8750 LM has the matching pingpong index. A disabled or
        // split-link mux encoding must be resolved from additional evidence.
        if (pingpong < kEldenRouteMixerCount)
            mixers |= 1U << pingpong;
    }
    {
        EldenRouteRegion mdss;
        if (!mdss.open(kEldenRouteMdss, 0x1000)) {
            IOLog("ELDEN-ROUTE: MDSS mapping-refused\n");
            return;
        }
        const auto revision = mdss.read(0);
        // MDSS_HW_VERSION encodes major/minor in the upper 16 bits.
        IOLog("ELDEN-ROUTE: MDSS revision=%#x\n", revision);
        if ((revision >> 16) != 0xc000)
            return;
    }
    EldenRouteRegion top;
    if (top.open(kEldenRouteMdp, 0x494))
        IOLog("ELDEN-ROUTE: top split=%#x flush_spare=%#x upper=%#x lower=%#x\n",
              top.read(0x2f4), top.read(0x28), top.read(0x2f8), top.read(0x3f0));
    EldenRouteCtl ctls[kEldenRouteCtlCount];
    uint32_t routed = 0;
    for (unsigned i = 0; i < kEldenRouteCtlCount; ++i) {
        ctls[i] = eldenRouteReadCtl(i);
        routed |= ctls[i].dsiMask();
    }
    uint32_t pipes = 0;
    for (unsigned i = 0; i < kEldenRouteCtlCount; ++i) {
        const auto &ctl = ctls[i];
        const uint32_t links = ctl.dsiMask();
        if (!ctl.mapped || (routed == kEldenRouteDsiMask && !links))
            continue;
        IOLog("ELDEN-ROUTE: ctl=%u links=%#x top=%#x status=%#x flush=%#x dsc=%#x intf=%#x "
              "fetch=%#x pipe=%#x layers=%#x master=%#x layer_legacy=%x/%x/%x/%x/%x/%x\n",
              i, links, ctl.top, ctl.status, ctl.flush, ctl.dsc, ctl.intf, ctl.fetch,
              ctl.active, ctl.layers, ctl.master, ctl.legacy[0], ctl.legacy[1], ctl.legacy[2],
              ctl.legacy[3], ctl.legacy[4], ctl.legacy[5]);
        if (links) {
            if (ctl.fetch != UINT32_MAX)
                pipes |= ctl.fetch;
            if (ctl.active != UINT32_MAX)
                pipes |= ctl.active;
            if (ctl.layers != UINT32_MAX)
                mixers |= ctl.layers;
        }
    }
    for (unsigned i = 0; i < kEldenRouteMixerCount; ++i)
        if (mixers & (1U << i))
            pipes |= eldenRouteMixerReport(i);
    for (const auto &pipe : kEldenRoutePipes)
        eldenRoutePipeReport(pipe, pipes);
    eldenRouteSmmuReport();
    eldenRouteColorReport();
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Include after EldenPanelRoute.inc.
#include <arm/pmap_public.h>
#include <pexpert/device_tree.h>

extern "C" bool arm_vm_outside_range(unsigned, pmap_paddr_t *, pmap_paddr_t *);

namespace {
constexpr uint64_t kScanoutReserveBase = 0xba000000;
constexpr uint64_t kScanoutReserveBytes = 0x1618000;
constexpr uint64_t kScanoutReserveEnd = kScanoutReserveBase + kScanoutReserveBytes;
constexpr uint64_t kEldenBufferPa[] = {0xfc800000, kScanoutReserveBase, kScanoutReserveEnd};
static_assert((kScanoutReserveBase | kScanoutReserveBytes) % 16384 == 0);
static_assert(kScanoutReserveEnd + kScanoutReserveBytes < UINT32_MAX);
static_assert(1904 * 3040 * 4 <= kScanoutReserveBytes);

struct EldenMemoryRange {
    uint64_t base, size;

    bool valid() const
    {
        return size && base <= UINT64_MAX - size;
    }

    bool overlaps(EldenMemoryRange other) const
    {
        return valid() && other.valid() && base < other.base + other.size && other.base < base + size;
    }
};

static bool eldenScanoutRanges(DTEntry chosen, const char *name, EldenMemoryRange buffer, bool kept)
{
    const void *bytes = nullptr;
    unsigned length = 0;
    if (SecureDTGetProperty(chosen, name, &bytes, &length) != kSuccess || !bytes ||
        !length || length > 64 * sizeof(EldenMemoryRange) || length % sizeof(EldenMemoryRange))
        return false;
    unsigned matches = 0;
    for (unsigned offset = 0; offset < length; offset += sizeof(EldenMemoryRange)) {
        EldenMemoryRange range;
        memcpy(&range, static_cast<const char *>(bytes) + offset, sizeof(range));
        if (!range.base && !range.size)
            continue;
        if (!range.valid() || (range.base | range.size) % PAGE_SIZE)
            return false;
        if (!range.overlaps(buffer))
            continue;
        if (kept ? range.base != buffer.base || range.size != buffer.size
                 : range.base > buffer.base || range.base + range.size < buffer.base + buffer.size)
            return false;
        ++matches;
    }
    return matches == 1;
}

static bool eldenScanoutLoaderExcluded(DTEntry chosen, EldenMemoryRange buffer)
{
    struct LoaderInput {
        EldenMemoryRange range;
        uint32_t type, state;
        uint64_t usable;
    };
    static_assert(sizeof(LoaderInput) == 32);
    const void *bytes = nullptr;
    unsigned length = 0;
    // DarwinBoot supplies two 32-byte records. Base and byte count lead each.
    if (SecureDTGetProperty(chosen, "darwinboot-loader-inputs", &bytes, &length) != kSuccess ||
        !bytes || length != 64)
        return false;
    bool payloadLocated = false;
    for (unsigned offset = 0; offset < length; offset += sizeof(LoaderInput)) {
        LoaderInput input;
        memcpy(&input, static_cast<const char *>(bytes) + offset, sizeof(input));
        IOLog("ELDEN-BACKBUFFER: loader=%u pa=%#llx size=%#llx type=%u state=%#x\n",
              unsigned(offset / sizeof(LoaderInput)), input.range.base, input.range.size, input.type, input.state);
        if ((input.range.size && !input.range.valid()) || input.range.overlaps(buffer))
            return false;
        if (!offset)
            payloadLocated = (input.state & 1) && input.range.valid();
    }
    return payloadLocated;
}

static bool eldenScanoutOutsideVm(EldenMemoryRange buffer)
{
    pmap_paddr_t base = 0, end = 0;
    for (unsigned i = 0; i < 128; ++i) {
        if (!arm_vm_outside_range(i, &base, &end))
            return i > 0;
        if (end <= base || EldenMemoryRange{base, end - base}.overlaps(buffer))
            return false;
    }
    return false;
}

struct EldenScanoutPhase {
    uint32_t cfg, start, end, activeStart, activeEnd, prefetch, frames, lines, underruns;
};

static bool eldenScanoutReservationQualified(uint64_t address = kScanoutReserveBase)
{
    if (ml_at_interrupt_context() || !ml_get_interrupts_enabled() || !eldenPanelHasGop()) {
        IOLog("ELDEN-BACKBUFFER: refused GOP geometry or publication state\n");
        return false;
    }
    DTEntry chosen;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess) {
        IOLog("ELDEN-BACKBUFFER: refused missing chosen\n");
        return false;
    }
    const EldenMemoryRange buffer{address, kScanoutReserveBytes};
    const bool efi = eldenScanoutRanges(chosen, "darwinboot-memory-outside", buffer, false);
    const bool kept = eldenScanoutRanges(chosen, "darwinboot-memory-outside-kept", buffer, true);
    const bool loader = eldenScanoutLoaderExcluded(chosen, buffer);
    const bool vm = eldenScanoutOutsideVm(buffer);
    IOLog("ELDEN-BACKBUFFER: pa=%#llx bytes=%#llx efi=%u kept=%u loader_clear=%u vm_clear=%u\n",
          address, kScanoutReserveBytes, unsigned(efi), unsigned(kept), unsigned(loader), unsigned(vm));
    return efi && kept && loader && vm;
}
} // namespace

extern "C" void elden_panel_reserve_report(void)
{
    if (!eldenScanoutReservationQualified())
        return;

    EldenRouteRegion memory;
    const bool readonly = memory.open(kScanoutReserveBase, kScanoutReserveBytes);
    IOLog("ELDEN-BACKBUFFER: mapping_ro=%u\n", unsigned(readonly));

    EldenRouteRegion interfaces[2], ctl;
    if (!interfaces[0].open(kPanelInterfaces[0], kPanelInterfaceBytes) ||
        !interfaces[1].open(kPanelInterfaces[1], kPanelInterfaceBytes) ||
        !ctl.open(kEldenRouteMdp + 0x15000, 0x1000)) {
        IOLog("ELDEN-BACKBUFFER: refused register mapping\n");
        return;
    }
    EldenScanoutPhase phase[2];
    for (unsigned i = 0; i < 2; ++i) {
        const auto &region = interfaces[i];
        phase[i] = {region.read(4), region.read(0x1c), region.read(0x24),
                    region.read(0x2c), region.read(0x34), region.read(0x170),
                    region.read(kPanelFrameCount), region.read(kPanelLineCount), region.read(0x268)};
    }
    for (unsigned i = 0; i < 2; ++i) {
        const auto &p = phase[i];
        IOLog("ELDEN-BACKBUFFER: intf=%u cfg=%#x display_v=%u/%u active_v=%u/%u fetch=%u frame=%u line=%u underrun=%u\n",
              i + 1, p.cfg, p.start, p.end, p.activeStart, p.activeEnd, p.prefetch, p.frames, p.lines, p.underruns);
    }
    IOLog("ELDEN-BACKBUFFER: ctl_flush=%#x ctl_flush_mask=%#x\n", ctl.read(0x18), ctl.read(0x90));
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Include after the Elden panel timing, route and reserve reports.

#include "EldenScanoutHardware.h"

extern "C" IOReturn native_legacy_scanout_probe_hold(IOService *, bool);

namespace {
constexpr uint32_t kProbeFront = 0xfc800000;
constexpr uint32_t kProbeBack = uint32_t(kScanoutReserveBase);
constexpr uint32_t kVigSource = 0x14;
constexpr uint32_t kCtlFlush = 0x18;
constexpr uint32_t kVigFlushMask = 3;
// R160: line 3374 starts blanking. Programmed fetch begins late in line 3399.
// Leave at least two full lines after active and nine before fetch.
constexpr uint32_t kBlankFirst = 3376;
constexpr uint32_t kBlankLast = 3389;

struct EldenProbeCrc {
    uint32_t left, right;

    bool equals(EldenProbeCrc other) const { return left == other.left && right == other.right; }
};

struct EldenProbeFlip {
    const char *state = "missed-common-blank";
    uint32_t frame = 0, line0 = 0, line1 = 0, pending = 0;
    bool sent = false;
    bool staged = false;
    EldenBondedRejection rejection{};
};

struct EldenProbeCapture {
    struct Sample { uint32_t frame; EldenProbeCrc crc; uint32_t pending; };
    Sample samples[10];
    unsigned count = 0;

    void add(uint32_t frame, EldenProbeCrc crc, uint32_t pending)
    {
        if (count < sizeof(samples) / sizeof(samples[0]) && (!count || samples[count - 1].frame != frame))
            samples[count++] = {frame, crc, pending};
    }

    bool boundary(const char *direction, uint32_t issue, EldenProbeCrc before, EldenProbeCrc after) const
    {
        bool arrived = false;
        bool valid = count >= 2;
        for (unsigned i = 0; i < count; ++i) {
            const auto &sample = samples[i];
            IOLog("ELDEN-LATCH: boundary=%s frame=%u crc=%08x/%08x pending=%#x\n",
                  direction, sample.frame, sample.crc.left, sample.crc.right, sample.pending);
            if (sample.frame != issue + i + 1)
                valid = false;
            if (sample.crc.equals(after))
                arrived = true;
            else if (arrived || !sample.crc.equals(before))
                valid = false;
        }
        return valid && arrived;
    }
};

struct EldenLatchProbe {
    EldenPanelMap panel[2];
    EldenRouteRegion vig[2], ctl, smmu, gr1, bank;

    bool open()
    {
        EldenRouteRegion mdss;
        if (!mdss.open(kEldenRouteMdss, 0x1000) || mdss.read(0) != 0xc0000000 ||
            !smmu.open(0x15000000, 0x1000) || !gr1.open(0x15001000, 0x1000) ||
            !bank.open(0x15082000, 0x1000) || !smmuIdentity())
            return false;
        for (unsigned i = 0; i < 2; ++i)
            if (!panel[i].open(kPanelInterfaces[i]) ||
                !vig[i].open(kEldenRouteMdp + 0x4000 + i * 0x2000, 0x2000, 0))
                return false;
        if (!ctl.open(kEldenRouteMdp + 0x15000, 0x1000, 0) || !qualified(kProbeFront))
            return false;
        qseedVer[0] = vig[0].read(0xa00);
        qseedVer[1] = vig[1].read(0xa00);
        unsigned qm = 0;
        if (PE_parse_boot_argn("dpu-qseed", &qm, sizeof(qm)) && qm <= 5u)
            __atomic_store_n(&gEldenQseedMode, qm, __ATOMIC_RELEASE);
        IOLog("ELDEN-DPU-QSEED: vig0_ver=%#x vig1_ver=%#x csc=%#x/%#x op=%#x/%#x dir_w=%#x/%#x mode=%u\n",
              qseedVer[0], qseedVer[1], vig[0].read(0x1a00), vig[1].read(0x1a00),
              vig[0].read(0xa04), vig[1].read(0xa04), vig[0].read(0xa60), vig[1].read(0xa60),
              __atomic_load_n(&gEldenQseedMode, __ATOMIC_RELAXED));
        return true;
    }
    uint32_t qseedVer[2] = {0, 0};
    uint32_t lastQseedMode = UINT32_MAX;
    static volatile uint32_t gEldenQseedMode;

    bool smmuIdentity() const
    {
        if (smmu.read(0) != 0x2d0406 || smmu.read(0x20) != 0x4c017e84 ||
            smmu.read(0x24) != 0x60000053 || gr1.read(8) != 0x1f000 ||
            gr1.read(0x808) != 1 || bank.read(0) != 0xe0 || bank.read(0x20) ||
            bank.read(0x24) || bank.read(0x30))
            return false;
        if (smmu.read(0x808) != 0x80020800 || smmu.read(0xc08) != 2)
            return false;
        for (unsigned group = 0; group < 0x84; ++group) {
            const uint32_t entry = smmu.read(0x800 + 4 * group);
            if (group == 2 || !(entry & (1U << 31)))
                continue;
            const uint32_t compare = 0x7fff & ~(entry >> 16);
            if (!((entry ^ 0x800) & compare) || !((entry ^ 0x802) & compare))
                return false;
        }
        return true;
    }

    bool qualified(uint32_t base) const
    {
        if (!eldenPanelHasGop() || !smmuIdentity() ||
            ctl.read(0x14) != 0xf0000000 || ctl.read(0xe8) != 3 ||
            ctl.read(0xf4) != 6 || ctl.read(0xfc) != 0x30000 ||
            ctl.read(0x12c) != 0x30000 || ctl.read(0x130) != 3 ||
            ctl.read(0x134) != 2 || ctl.read(0x90) != 0 || ctl.read(kCtlFlush) != 0)
            return false;
        for (unsigned i = 0; i < 2; ++i) {
            const auto &p = panel[i];
            const auto &v = vig[i];
            if (p.read(kPanelTimingEnable) != 1 || p.read(kPanelStatus) != 1 ||
                p.read(kPanelHsyncCtl) != 0x01a80010 || p.read(kPanelVsyncPeriod) != 1441600 ||
                p.read(4) != 0x80800000 || p.read(0x1c) != 141616 || p.read(0x24) != 1430575 ||
                p.read(0x2c) || p.read(0x34) || p.read(0x170) != 1441177 ||
                p.read(0x25c) != 0xf0000 + i ||
                v.read(0) != 0x0be003b8 || v.read(8) != i * 0x3b8 ||
                v.read(0xc) != 0x0be003b8 || v.read(0x10) != i * 0x3b8 ||
                v.read(kVigSource) != base || v.read(0x18) || v.read(0x1c) || v.read(0x20) ||
                v.read(0x24) != 0x1dc0 || v.read(0x28) || (v.read(0x30) != 0x237ff && v.read(0x30) != 0x276ff) ||
                v.read(0x34) != 0x03020001 || v.read(0x38) != 0x80000000 ||
                v.read(0x170) || v.read(0x70))
                return false;
        }
        return true;
    }

    // The only writable display registers are the two source addresses and a
    // literal flush of VIG0 and VIG1 on their already active controller.
    static void store(EldenRouteRegion &region, unsigned offset, uint32_t value)
    {
        *reinterpret_cast<volatile uint32_t *>(region.address + offset) = value;
    }

    bool blank(uint32_t &frame, uint32_t &line0, uint32_t &line1,
               uint32_t first = kBlankFirst, uint32_t last = kBlankLast) const
    {
        frame = panel[0].read(kPanelFrameCount);
        line0 = panel[0].read(kPanelLineCount) & 0xffff;
        if (line0 < first || line0 > last)
            return false;
        line1 = panel[1].read(kPanelLineCount) & 0xffff;
        return line1 >= first && line1 <= last &&
            frame == panel[0].read(kPanelFrameCount) && frame == panel[1].read(kPanelFrameCount);
    }

    // Program VIG0/VIG1 SSPP source geometry, pixel-extension, CSC10 bypass, and QSEED3LITE v3.4 scaler.
    // All registers are double-buffered behind CTL0_FLUSH (bits 0|1) and latch atomically on VBlank.
    static void programPipeGeometry(EldenRouteRegion &v, unsigned i, uint32_t srcW, uint32_t srcH,
                                    uint32_t stride, uint32_t fmt, uint32_t qm)
    {
        const uint32_t halfSrcW = srcW / 2u;
        const uint32_t srcSize = (srcH << 16) | halfSrcW;
        const uint32_t srcXy = i * halfSrcW;
        const uint32_t dstSize = (3040u << 16) | 952u;
        const uint32_t dstXy = i * 952u;
        const bool isDx10 = (fmt & (1u << 14)) != 0u;
        const bool scaled = (srcW != 1904u || srcH != 3040u);

        // Ensure CSC10 is bypassed for RGB input.
        const uint32_t csc = v.read(0x1a00);
        if (csc & 1u)
            store(v, 0x1a00, csc & ~1u);

        store(v, 0x00, srcSize);       // SSPP_SRC_SIZE
        store(v, 0x08, srcXy);         // SSPP_SRC_XY
        store(v, 0x0c, dstSize);       // SSPP_OUT_SIZE
        store(v, 0x10, dstXy);         // SSPP_OUT_XY
        store(v, 0x24, stride & 0xffffu); // SSPP_SRC_YSTRIDE0
        store(v, 0x30, fmt);           // SSPP_SRC_FORMAT
        store(v, 0x34, 0x03020001u);   // SSPP_SRC_UNPACK_PATTERN ({B,G,R,A/X})
        store(v, 0x38, 0x80000000u);   // SSPP_SRC_OP_MODE (PE_OVERRIDE)

        // Pixel extension + QSEED3LITE v3.4 scaler at +0xa00 (verified against Qualcomm sde_plane.c & dpu_hw_util.c).
        if (scaled) {
            const bool symFtch = (qm >= 2u && qm <= 5u && halfSrcW >= 8u);
            const uint32_t leftFtch = (i == 1u && symFtch) ? 4u : 0u;
            const uint32_t rightFtch = (i == 0u && halfSrcW >= 8u) ? 4u : 0u;
            const uint32_t lrPe = (leftFtch << 8) | (rightFtch << 24);
            const uint32_t reqW = halfSrcW + leftFtch + rightFtch;
            const uint32_t reqSize = (srcH << 16) | reqW;
            store(v, 0x100, lrPe);     // SW_PIX_EXT_C0_LR
            store(v, 0x104, 0u);       // SW_PIX_EXT_C0_TB
            store(v, 0x108, reqSize);  // SW_PIX_EXT_C0_REQ_PIXELS
            store(v, 0x110, lrPe);     // SW_PIX_EXT_C1C2_LR
            store(v, 0x114, 0u);       // SW_PIX_EXT_C1C2_TB
            store(v, 0x118, reqSize);  // SW_PIX_EXT_C1C2_REQ_PIXELS
            store(v, 0x120, lrPe);     // SW_PIX_EXT_C3_LR
            store(v, 0x124, 0u);       // SW_PIX_EXT_C3_TB
            store(v, 0x128, reqSize);  // SW_PIX_EXT_C3_REQ_PIXELS

            const uint32_t stepX = uint32_t(((uint64_t(1u << 21) * srcW + 952u) / 1904u) & 0xffffffu);
            const uint32_t stepY = uint32_t(((uint64_t(1u << 21) * srcH + 1520u) / 3040u) & 0xffffffu);
            const bool candB = (qm == 3u || qm == 5u);
            const uint32_t phaseInitH = (i == 1u && symFtch && candB) ? ((leftFtch << 15) & 0x1fffffu) : 0u;
            const uint32_t preloadH = (i == 1u && symFtch && !candB) ? (4u + leftFtch) : 4u;
            const uint32_t preloadVal = (2u << 24) | (preloadH << 16) | (2u << 8) | preloadH;
            store(v, 0xa90, phaseInitH); // QSEED3_PHASE_INIT_Y_H
            store(v, 0xa94, 0u);         // QSEED3_PHASE_INIT_Y_V
            store(v, 0xa98, phaseInitH); // QSEED3_PHASE_INIT_UV_H
            store(v, 0xa9c, 0u);         // QSEED3_PHASE_INIT_UV_V
            store(v, 0xa10, stepX);      // QSEED3_PHASE_STEP_Y_H
            store(v, 0xa14, stepY);      // QSEED3_PHASE_STEP_Y_V
            store(v, 0xa18, stepX);      // QSEED3_PHASE_STEP_UV_H
            store(v, 0xa1c, stepY);      // QSEED3_PHASE_STEP_UV_V
            store(v, 0xa20, preloadVal); // QSEED3_PRELOAD (QSEED4/v3.4: H=4[+leftFtch], V=2)
            store(v, 0xa40, reqSize);    // QSEED3_SRC_SIZE_Y_RGB_A
            store(v, 0xa44, reqSize);    // QSEED3_SRC_SIZE_UV
            store(v, 0xa48, dstSize);    // QSEED3_DST_SIZE
            store(v, 0xa4c, 0u);         // QSEED3_COEF_LUT_CTRL (hardcoded silicon modes need no LUT)
            uint32_t opMode;
            if (qm == 1u || qm == 2u || qm == 3u) {
                store(v, 0xa60, 0xffu);  // QSEED3L_DIR_FILTER_WEIGHT
                // 2D_4X4 + dir_en, blend_cfg=0 (circular), BIT(14)=!DX
                opMode = isDx10 ? 0x00000011u : 0x00004011u;
            } else if (qm == 4u || qm == 5u) {
                // 2D_CIR, blend_cfg=0, BIT(14)=!DX
                opMode = isDx10 ? 0x00010001u : 0x00014001u;
            } else {
                // Default bilinear: BIT(0)=enable, (3<<16)=DPU_SCALE_BIL, BIT(31)=blend_cfg=1, BIT(14)=!DX
                opMode = isDx10 ? 0x80030001u : 0x80034001u;
            }
            store(v, 0xa04, opMode);
        } else {
            store(v, 0x100, 0u);       // SW_PIX_EXT_C0_LR
            store(v, 0x104, 0u);       // SW_PIX_EXT_C0_TB
            store(v, 0x108, srcSize);  // SW_PIX_EXT_C0_REQ_PIXELS
            store(v, 0x110, 0u);       // SW_PIX_EXT_C1C2_LR
            store(v, 0x114, 0u);       // SW_PIX_EXT_C1C2_TB
            store(v, 0x118, srcSize);  // SW_PIX_EXT_C1C2_REQ_PIXELS
            store(v, 0x120, 0u);       // SW_PIX_EXT_C3_LR
            store(v, 0x124, 0u);       // SW_PIX_EXT_C3_TB
            store(v, 0x128, srcSize);  // SW_PIX_EXT_C3_REQ_PIXELS
            store(v, 0xa04, isDx10 ? 0x00000000u : 0x00004000u);
        }
    }

    // Both callers establish the inherited routing before entering this short
    // write path. All staged values are restored if the blank closes early.
    bool submitInBlank(uint32_t from, uint32_t to, EldenProbeFlip &result,
                       uint32_t first = kBlankFirst, uint32_t stageLast = kBlankLast,
                       uint32_t commitLast = kBlankLast, uint32_t targetFmt = 0x237ff,
                       uint32_t targetW = 1904u, uint32_t targetH = 3040u, uint32_t targetStride = 0x1dc0u)
    {
        const boolean_t interrupts = ml_set_interrupts_enabled(FALSE);
        result.line1 = UINT32_MAX;
        if (!blank(result.frame, result.line0, result.line1, first, stageLast)) {
            result.rejection = {EldenBondedGate::StagePhase, result.line0, result.line1};
            ml_set_interrupts_enabled(interrupts);
            return false;
        }
        if (ctl.read(kCtlFlush) != 0) {
            result.rejection = {EldenBondedGate::FlushPending, result.line0, result.line1};
            ml_set_interrupts_enabled(interrupts);
            return false;
        }
        const uint32_t prevFmt = vig[0].read(0x30);
        const uint32_t prevSize = vig[0].read(0x00);
        const uint32_t prevW = (prevSize & 0xffffu) * 2u;
        const uint32_t prevH = (prevSize >> 16) & 0xffffu;
        const uint32_t prevStride = vig[0].read(0x24) & 0xffffu;
        const uint32_t curQm = __atomic_load_n(&gEldenQseedMode, __ATOMIC_ACQUIRE);
        const uint32_t prevQm = (lastQseedMode <= 5u) ? lastQseedMode : 0u;
        const bool geomChanged = (targetW != prevW || targetH != prevH || targetStride != prevStride || curQm != lastQseedMode);
        result.staged = true;
        if (geomChanged) {
            programPipeGeometry(vig[0], 0, targetW, targetH, targetStride, targetFmt, curQm);
            programPipeGeometry(vig[1], 1, targetW, targetH, targetStride, targetFmt, curQm);
        } else if (targetFmt != prevFmt) {
            store(vig[0], 0x30, targetFmt);
            store(vig[1], 0x30, targetFmt);
        }
        store(vig[0], kVigSource, to);
        store(vig[1], kVigSource, to);
        __asm__ volatile("dsb sy" ::: "memory");
        uint32_t stagedFrame, stagedLine0 = UINT32_MAX, stagedLine1 = UINT32_MAX;
        const bool addresses = vig[0].read(kVigSource) == to && vig[1].read(kVigSource) == to;
        if (addresses && blank(stagedFrame, stagedLine0, stagedLine1, first, commitLast) && stagedFrame == result.frame) {
            store(ctl, kCtlFlush, kVigFlushMask);
            __asm__ volatile("dsb sy" ::: "memory");
            result.pending = ctl.read(kCtlFlush);
            result.state = "submitted";
            result.sent = true;
            lastQseedMode = curQm;
        } else {
            if (geomChanged) {
                programPipeGeometry(vig[0], 0, prevW, prevH, prevStride, prevFmt, prevQm);
                programPipeGeometry(vig[1], 1, prevW, prevH, prevStride, prevFmt, prevQm);
            } else if (targetFmt != prevFmt) {
                store(vig[0], 0x30, prevFmt);
                store(vig[1], 0x30, prevFmt);
            }
            store(vig[0], kVigSource, from);
            store(vig[1], kVigSource, from);
            __asm__ volatile("dsb sy" ::: "memory");
            result.rejection = {addresses ? EldenBondedGate::CommitPhase : EldenBondedGate::AddressReadback,
                                stagedLine0, stagedLine1};
            result.state = "staged-address-reverted";
        }
        ml_set_interrupts_enabled(interrupts);
        return true;
    }

    EldenProbeFlip flip(uint32_t from, uint32_t to, uint32_t first = kBlankFirst, uint32_t stageLast = kBlankLast,
                        uint32_t commitLast = kBlankLast)
    {
        EldenProbeFlip result;
        if (!qualified(from)) {
            result.state = "route-changed";
            return result;
        }
        const uint64_t deadline = probeNowUs() + 40000;
        while (probeNowUs() < deadline) {
            if (!blank(result.frame, result.line0, result.line1, first, stageLast)) {
                // About 408 lines per millisecond: sleep only while the window is well ahead.
                if (result.line0 + 900 < first || (result.line0 > stageLast && result.line0 + 900 < first + 3400))
                    IOSleep(1);
                else
                    IODelay(1);
                continue;
            }
            if (submitInBlank(from, to, result, first, stageLast, commitLast))
                return result;
        }
        return result;
    }

    // Count two matching, consecutive completed physical frames. The first
    // scan after a request may belong to the previous buffer or its prefetch.
    bool settled(uint32_t address, uint32_t firstFrame, uint32_t minimumAge,
                 EldenProbeCrc &crc, uint32_t &sequence, EldenProbeCapture *capture = nullptr) const
    {
        const uint64_t deadline = probeNowUs() + 65000;
        bool havePrevious = false;
        while (probeNowUs() < deadline) {
            const uint32_t frame = panel[0].read(kPanelFrameCount);
            if ((!havePrevious || frame != sequence) && frame - firstFrame >= (capture ? 1 : minimumAge) &&
                (panel[0].read(kPanelLineCount) & 0xffff) < 1300 &&
                (panel[1].read(kPanelLineCount) & 0xffff) < 1300 &&
                (panel[0].read(kPanelMisrControl) & panel[1].read(kPanelMisrControl) & kPanelMisrReady)) {
                const uint32_t pending = ctl.read(kCtlFlush);
                const EldenProbeCrc observed{panel[0].read(kPanelMisrSignature), panel[1].read(kPanelMisrSignature)};
                if (frame == panel[0].read(kPanelFrameCount) && frame == panel[1].read(kPanelFrameCount)) {
                    if (capture)
                        capture->add(frame, observed, pending);
                    const bool target = !pending && frame - firstFrame >= minimumAge &&
                        vig[0].read(kVigSource) == address && vig[1].read(kVigSource) == address;
                    const bool repeated = target && havePrevious && frame - sequence == 1 && crc.equals(observed);
                    crc = observed;
                    sequence = frame;
                    havePrevious = target;
                    if (repeated)
                        return true;
                }
            }
            IODelay(100);
        }
        return false;
    }
};

volatile uint32_t EldenLatchProbe::gEldenQseedMode = 0u;

static void eldenProbePrintFlip(const char *name, const EldenProbeFlip &r)
{
    IOLog("ELDEN-LATCH: transition=%s state=%s frame=%u lines=%u/%u pending=%#x\n",
          name, r.state, r.frame, r.line0, r.line1, r.pending);
}

// This hardware owner is created by the normal display work loop and remains
// live while the RAM boot can scan any of its buffers.
EldenLatchProbe *gEldenBondedScanout;
unsigned gEldenBondedSlots;
uint32_t gEldenBondedFsr;
uint32_t gEldenLastCommit;
bool gEldenHaveCommit;
uint32_t gEldenActiveW = 1904u, gEldenActiveH = 3040u, gEldenActiveStride = 0x1dc0u;
uint32_t gEldenQseedVer = 0;
bool gEldenQseedLogged = false;
constexpr unsigned kEldenTraceSlots = 2048;
EldenScanoutRecord *gEldenTrace;
uint64_t gEldenTraceWritten;
} // namespace

extern "C" void elden_scanout_trace(const EldenScanoutRecord *record)
{
    if (gEldenTrace) {
        gEldenTrace[gEldenTraceWritten % kEldenTraceSlots] = *record;
        ++gEldenTraceWritten;
    }
}

extern "C" unsigned elden_scanout_trace_snapshot(EldenScanoutRecord *out, unsigned capacity, uint64_t *written)
{
    if (!out || !capacity || !written)
        return 0;
    *written = gEldenTraceWritten;
    if (!gEldenTrace)
        return 0;
    unsigned count = gEldenTraceWritten < kEldenTraceSlots ? unsigned(gEldenTraceWritten) : kEldenTraceSlots;
    if (count > capacity)
        count = capacity;
    const uint64_t first = gEldenTraceWritten - count;
    for (unsigned i = 0; i < count; ++i)
        out[i] = gEldenTrace[(first + i) % kEldenTraceSlots];
    return count;
}

extern "C" unsigned native_legacy_scanout_trace_copy(IOService *, EldenScanoutRecord *, unsigned, uint64_t *);
extern "C" unsigned native_adreno_report_rows(char rows[3][68]);

// SPDX-License-Identifier: BSD-2-Clause-Patent
// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeGOPFlipWire.h"

namespace {
struct EldenTimedWrite {
    uint64_t ticket, kernelReceived, received, sourceBegin, sourceEnd, encoded, committed, waited;
    uint64_t submitBegin, submitEnd, gpuBegin, gpuEnd, fenceSeen;
    uint32_t slot;
};

constexpr unsigned kEldenTimingSlots = 1024;
struct EldenTimingRing {
    IOLock *gate;
    uint64_t written, rejected;
    EldenTimedWrite rows[kEldenTimingSlots];
};
EldenTimingRing *gEldenTiming;

void eldenStartScanoutTimings()
{
    auto *timing = static_cast<EldenTimingRing *>(IOMallocData(sizeof(EldenTimingRing)));
    if (!timing)
        return;
    timing->gate = IOLockAlloc();
    if (!timing->gate) {
        IOFreeData(timing, sizeof(EldenTimingRing));
        return;
    }
    timing->written = timing->rejected = 0;
    __atomic_store_n(&gEldenTiming, timing, __ATOMIC_RELEASE);
}

void eldenReportScanoutTimings()
{
    auto *timing = __atomic_load_n(&gEldenTiming, __ATOMIC_ACQUIRE);
    if (!timing)
        return;
    constexpr size_t bytes = kEldenTimingSlots * sizeof(EldenTimedWrite);
    auto *rows = static_cast<EldenTimedWrite *>(IOMallocData(bytes));
    if (!rows)
        return;
    IOLockLock(timing->gate);
    const uint64_t written = timing->written, rejected = timing->rejected;
    const unsigned count = written < kEldenTimingSlots ? unsigned(written) : kEldenTimingSlots;
    for (unsigned i = 0; i < count; ++i)
        rows[i] = timing->rows[(written - count + i) % kEldenTimingSlots];
    IOLockUnlock(timing->gate);
    IOLog("ELDEN-SCANOUT-TIMING: report count=%u written=%llu rejected=%llu\n", count, written, rejected);
    for (unsigned i = 0; i < count; ++i) {
        const auto &r = rows[i];
        IOLog("ELDEN-SCANOUT-TIMING: ticket=%llu slot=%u kernel=%llu recv=%llu source=%llu/%llu encode=%llu commit=%llu wait=%llu submit=%llu/%llu gpu=%llu/%llu seen=%llu\n",
              r.ticket, r.slot, r.kernelReceived, r.received, r.sourceBegin, r.sourceEnd, r.encoded, r.committed,
              r.waited, r.submitBegin, r.submitEnd, r.gpuBegin, r.gpuEnd, r.fenceSeen);
        if ((i & 31) == 31)
            IOSleep(1);
    }
    IOFreeData(rows, bytes);
}
void eldenCaptureScanoutTiming(uint64_t ticket, uint32_t slot, const NGPFlipTimedComplete &timed,
                               const NGPFlipGpuTimingComplete *gpu)
{
    const uint64_t received = probeNowUs();
    auto *timing = __atomic_load_n(&gEldenTiming, __ATOMIC_ACQUIRE);
    if (!timing || !ticket || slot >= NGP_FLIP_MAX_SLOTS || timed.complete.frame.status)
        return;
    const uint64_t ordered[] = {timed.received_us, timed.source_begin_us, timed.source_end_us,
                                timed.encoded_us, timed.committed_us, timed.waited_us, received};
    bool valid = ordered[0] != 0;
    for (unsigned i = 1; i < sizeof(ordered) / sizeof(ordered[0]); ++i)
        valid &= ordered[i] >= ordered[i - 1];
    EldenTimedWrite row{ticket, received, ordered[0], ordered[1], ordered[2], ordered[3], ordered[4], ordered[5],
                        0, 0, 0, 0, 0, slot};
    if (gpu && valid) {
        if (gpu->submit_begin_us >= row.received && gpu->submit_begin_us <= gpu->submit_end_us &&
            gpu->submit_end_us <= row.waited) {
            row.submitBegin = gpu->submit_begin_us;
            row.submitEnd = gpu->submit_end_us;
        }
        if (gpu->gpu_begin_us >= row.received && gpu->gpu_begin_us <= gpu->gpu_end_us &&
            gpu->gpu_end_us <= row.kernelReceived) {
            row.gpuBegin = gpu->gpu_begin_us;
            row.gpuEnd = gpu->gpu_end_us;
        }
        if (gpu->fence_seen_us >= row.received && gpu->fence_seen_us <= row.waited)
            row.fenceSeen = gpu->fence_seen_us;
    }
    IOLockLock(timing->gate);
    if (valid) {
        timing->rows[timing->written % kEldenTimingSlots] = row;
        ++timing->written;
    } else {
        ++timing->rejected;
    }
    IOLockUnlock(timing->gate);
}
} // namespace

extern "C" void elden_scanout_timed_complete(uint64_t ticket, uint32_t slot, const NGPFlipTimedComplete *timed)
{
    if (timed)
        eldenCaptureScanoutTiming(ticket, slot, *timed, nullptr);
}

extern "C" void elden_scanout_gpu_timed_complete(uint64_t ticket, uint32_t slot,
                                                const NGPFlipGpuTimingComplete *gpu)
{
    if (gpu)
        eldenCaptureScanoutTiming(ticket, slot, gpu->timed, gpu);
}

extern "C" void elden_panel_flips_report(void)
{
    char gpu[3][68]{};
    const unsigned gpuRows = native_adreno_report_rows(gpu);
    for (unsigned i = 0; i < gpuRows && i < 3; ++i)
        IOLog("ELDEN-SCANOUT: gpu[%u]=%s\n", i, gpu[i]);
    auto *records = static_cast<EldenScanoutRecord *>(IOMallocData(kEldenTraceSlots * sizeof(EldenScanoutRecord)));
    uint64_t total = 0;
    const unsigned count = records ? native_legacy_scanout_trace_copy(activeLegacyDisplay, records, kEldenTraceSlots, &total) : 0;
    const unsigned policy = elden_scanout_policy();
    IOLog("ELDEN-SCANOUT: report count=%u written=%llu slots=%u window=%u/%u/%u policy=%#x\n", count, total,
          gEldenBondedSlots, (policy & 1) ? kEldenScanoutAnyFirst : kEldenScanoutStageFirst,
          kEldenScanoutStageLast, kEldenScanoutCommitLast, policy);
    for (unsigned i = 0; i < count; ++i) {
        const auto &r = records[i];
        IOLog("ELDEN-SCANOUT: event=%u us=%llu ticket=%llu slot=%u frame=%u data=%u/%u cp=%u/%u known=%u\n",
              r.event, r.timestamp, r.ticket, r.slot, r.frame, r.detail0, r.detail1, r.gpuSubmitted, r.gpuRetired, r.fenceKnown);
        if ((i & 15) == 15)
            IOSleep(1);
    }
    if (records)
        IOFreeData(records, kEldenTraceSlots * sizeof(EldenScanoutRecord));
    eldenReportScanoutTimings();
    IOLog("ELDEN-SCANOUT: end\n");
}

extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *ctx,
                                      uint32_t *readback, uint64_t *router);
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked);

extern "C" int elden_dpu_vsync_irq_attach(void (*handler)(void *), void *ctx, uint32_t *readback, uint64_t *router)
{
    // SM8750 MDSS GIC_SPI 83 (IRQ_TYPE_LEVEL_HIGH) -> GICv3 INTID 115.
    return int(armcpu_spi_attach(115u, false, handler, ctx, readback, router));
}

extern "C" int elden_dpu_vsync_irq_mask(bool masked)
{
    return int(armcpu_spi_mask(115u, masked));
}

extern "C" bool elden_scanout_qseed_geometry(uint32_t *w, uint32_t *h, uint32_t *stride)
{
    unsigned canvas = 0, qseed = 0;
    PE_parse_boot_argn("elden-canvas", &canvas, sizeof(canvas));
    PE_parse_boot_argn("dpu-qseed", &qseed, sizeof(qseed));
    if (canvas != 1 || qseed == 0)
        return false;
    if (w) *w = 1520u;
    if (h) *h = 2432u;
    if (stride) *stride = 6144u; // 0x1800, 256-byte aligned (1520*4=6080)
    return true;
}

extern "C" void elden_scanout_active_geometry(uint32_t *w, uint32_t *h, uint32_t *stride)
{
    if (w) *w = gEldenActiveW;
    if (h) *h = gEldenActiveH;
    if (stride) *stride = gEldenActiveStride;
}

extern "C" uint32_t elden_scanout_qseed_hw_version(void)
{
    return gEldenQseedVer;
}

extern "C" unsigned elden_scanout_buffer_layout(uint64_t *addresses, unsigned capacity)
{
    unsigned flip = 0, gopText = 1, direct = 0, gpu = 0, canvas = 1, p3_10 = 0, qseed = 0;
    PE_parse_boot_argn("elden-flip", &flip, sizeof(flip));
    PE_parse_boot_argn("elden-gop-text", &gopText, sizeof(gopText));
    PE_parse_boot_argn("fb-gpu", &gpu, sizeof(gpu));
    PE_parse_boot_argn("dpu-scanout", &direct, sizeof(direct));
    PE_parse_boot_argn("elden-canvas", &canvas, sizeof(canvas));
    PE_parse_boot_argn("elden-scanout-10bit", &p3_10, sizeof(p3_10));
    PE_parse_boot_argn("dpu-qseed", &qseed, sizeof(qseed));
    if (p3_10 != 0 || (canvas != 0 && qseed == 0))
        direct = 0;
    if (!addresses || capacity < 2 || flip != 1 || gopText || direct || gpu != 1 ||
        !eldenScanoutReservationQualified(kEldenBufferPa[1]))
        return 0;
    unsigned count = 2;
    if (capacity >= 3 && eldenScanoutReservationQualified(kEldenBufferPa[2]))
        count = 3;
    for (unsigned slot = 0; slot < count; ++slot)
        addresses[slot] = kEldenBufferPa[slot];
    return count;
}

extern "C" unsigned elden_scanout_start(void *display)
{
    if (display != activeLegacyDisplay || gEldenBondedScanout || !native_legacy_prepare_scanout())
        return 0;
    uint64_t addresses[3];
    const unsigned slots = elden_scanout_buffer_layout(addresses, 3);
    if (!slots)
        return 0;
    auto *scanout = new EldenLatchProbe;
    if (!scanout || !scanout->open()) {
        delete scanout;
        return 0;
    }
    gEldenBondedFsr = scanout->bank.read(0x58);
    gEldenBondedSlots = slots;
    gEldenActiveW = 1904u;
    gEldenActiveH = 3040u;
    gEldenActiveStride = 0x1dc0u;
    gEldenQseedVer = scanout->qseedVer[0];
    gEldenQseedLogged = false;
    gEldenBondedScanout = scanout;
    // On unless elden-present-trace=0: the boot line has had no room for =1 since v22a4-10bit (matches elden_usb_console.c).
    unsigned trace = 1;
    PE_parse_boot_argn("elden-present-trace", &trace, sizeof(trace));
    if (trace) {
        gEldenTrace = static_cast<EldenScanoutRecord *>(IOMallocData(kEldenTraceSlots * sizeof(EldenScanoutRecord)));
        eldenStartScanoutTimings();
    }
    return slots;
}

extern "C" bool elden_scanout_phase(EldenBondedPhase *phase)
{
    auto *scanout = gEldenBondedScanout;
    if (!scanout || !phase)
        return false;
    const auto &a = scanout->panel[0];
    const auto &b = scanout->panel[1];
    const uint32_t frame = a.read(kPanelFrameCount);
    const uint32_t bframe = b.read(kPanelFrameCount);
    const uint32_t line0 = a.read(kPanelLineCount) & 0xffff;
    const uint64_t sampledAt = mach_absolute_time();
    const uint32_t line1 = b.read(kPanelLineCount) & 0xffff;
    if (line0 >= kEldenScanoutLines || line1 >= kEldenScanoutLines || frame != bframe ||
        a.read(kPanelFrameCount) != frame || b.read(kPanelFrameCount) != frame)
        return false;
    *phase = {frame, line0, line1, sampledAt};
    return true;
}

extern "C" bool elden_scanout_consumed(unsigned front)
{
    const auto *scanout = gEldenBondedScanout;
    return scanout && front < gEldenBondedSlots && !scanout->ctl.read(kCtlFlush) &&
        scanout->vig[0].read(kVigSource) == kEldenBufferPa[front] &&
        scanout->vig[1].read(kVigSource) == kEldenBufferPa[front] &&
        scanout->bank.read(0x58) == gEldenBondedFsr && scanout->bank.read(0) == 0xe0 &&
        (scanout->panel[0].read(kPanelStatus) & scanout->panel[1].read(kPanelStatus) & 1);
}

extern "C" bool elden_scanout_preflight(unsigned from)
{
    const auto *scanout = gEldenBondedScanout;
    if (!scanout || from >= gEldenBondedSlots ||
        scanout->bank.read(0x58) != gEldenBondedFsr || scanout->bank.read(0) != 0xe0 ||
        scanout->ctl.read(0x90) != 0 || scanout->ctl.read(0xe8) != 3 || scanout->ctl.read(0xf4) != 6)
        return false;
    for (unsigned i = 0; i < 2; ++i) {
        const auto &panel = scanout->panel[i];
        const auto &vig = scanout->vig[i];
        if (panel.read(kPanelTimingEnable) != 1 || panel.read(kPanelStatus) != 1 ||
            panel.read(kPanelVsyncPeriod) != 1441600 || panel.read(kPanelHsyncCtl) != 0x01a80010 ||
            panel.read(4) != 0x80800000 || panel.read(0x24) != 1430575 || panel.read(0x2c) || panel.read(0x34) ||
            panel.read(0x170) != 1441177 || (vig.read(0x24) & 0xffffu) != gEldenActiveStride ||
            vig.read(kVigSource) != kEldenBufferPa[from])
            return false;
    }
    return true;
}

extern "C" EldenBondedAttempt elden_scanout_submit(unsigned from, unsigned to, EldenBondedPhase *phase,
                                                   EldenBondedRejection *rejection)
{
    auto *scanout = gEldenBondedScanout;
    if (!scanout || !phase || !rejection || from >= gEldenBondedSlots || to >= gEldenBondedSlots || from == to)
        return EldenBondedAttempt::Fault;
    EldenProbeFlip result;
    if (gEldenHaveCommit && phase->frame == gEldenLastCommit) {
        *rejection = {EldenBondedGate::RepeatedFrame, phase->line0, phase->line1};
        return EldenBondedAttempt::Deferred;
    }
    // The applied mode ends active video before line 3374 and fetches at
    // line 3399. Start one line after active and leave at least five complete
    // lines before fetch after the final paired phase read and CTL write.
    unsigned p3_10 = 0;
    PE_parse_boot_argn("elden-scanout-10bit", &p3_10, sizeof(p3_10));
    uint32_t tw = 1904u, th = 3040u, tstride = 0x1dc0u;
    const bool qseedOn = elden_scanout_qseed_geometry(&tw, &th, &tstride);
    const uint32_t tfmt = p3_10 ? 0x276ffu : (qseedOn ? 0x236ffu : 0x237ffu);
    scanout->submitInBlank(uint32_t(kEldenBufferPa[from]), uint32_t(kEldenBufferPa[to]), result,
                           kEldenScanoutStageFirst, kEldenScanoutStageLast, kEldenScanoutCommitLast,
                           tfmt, tw, th, tstride);
    if (!result.sent) {
        // If the staged addresses could not be reversed, keep all ownership.
        if (scanout->vig[0].read(kVigSource) != kEldenBufferPa[from] ||
            scanout->vig[1].read(kVigSource) != kEldenBufferPa[from])
            return EldenBondedAttempt::Fault;
        *rejection = result.rejection;
        return result.staged ? EldenBondedAttempt::Reverted : EldenBondedAttempt::Deferred;
    }
    gEldenActiveW = tw;
    gEldenActiveH = th;
    gEldenActiveStride = tstride;
    if (qseedOn && !gEldenQseedLogged) {
        gEldenQseedLogged = true;
        IOLog("ELDEN-DPU-QSEED: active %ux%u (stride=%#x) -> 1904x3040 fmt=%#x op=%#x/%#x\n",
              tw, th, tstride, tfmt, scanout->vig[0].read(0xa04), scanout->vig[1].read(0xa04));
    }
    gEldenLastCommit = result.frame;
    gEldenHaveCommit = true;
    *phase = {result.frame, result.line0, result.line1, 0};
    return EldenBondedAttempt::Submitted;
}

extern "C" unsigned elden_scanout_policy(void)
{
    // bit 0: stage at any line outside the latch guard; bits 8..11: frames before an old slot is released.
    // Any-line staging is qualified (Roots 180-182); elden-flip-any=0 restores the blank window.
    unsigned any = 1, release = 0;
    PE_parse_boot_argn("elden-flip-any", &any, sizeof(any));
    PE_parse_boot_argn("elden-flip-release", &release, sizeof(release));
    if (release < 1 || release > 2)
        release = any ? 1 : 2;
    return (any == 1 ? 1u : 0u) | (release << 8);
}

extern "C" EldenBondedAttempt elden_scanout_submit_any(unsigned from, unsigned to, EldenBondedPhase *phase,
                                                       EldenBondedRejection *rejection)
{
    auto *scanout = gEldenBondedScanout;
    if (!scanout || !phase || !rejection || from >= gEldenBondedSlots || to >= gEldenBondedSlots || from == to)
        return EldenBondedAttempt::Fault;
    EldenProbeFlip result;
    if (gEldenHaveCommit && phase->frame == gEldenLastCommit) {
        *rejection = {EldenBondedGate::RepeatedFrame, phase->line0, phase->line1};
        return EldenBondedAttempt::Deferred;
    }
    // SSPP source addresses are double buffered behind CTL0 FLUSH and apply at
    // the programmed fetch (line 3399). Stage anywhere from line 4 and finish
    // the paired check and flush at least six lines before that fetch.
    unsigned p3_10 = 0;
    PE_parse_boot_argn("elden-scanout-10bit", &p3_10, sizeof(p3_10));
    uint32_t tw = 1904u, th = 3040u, tstride = 0x1dc0u;
    const bool qseedOn = elden_scanout_qseed_geometry(&tw, &th, &tstride);
    const uint32_t tfmt = p3_10 ? 0x276ffu : (qseedOn ? 0x236ffu : 0x237ffu);
    scanout->submitInBlank(uint32_t(kEldenBufferPa[from]), uint32_t(kEldenBufferPa[to]), result,
                           kEldenScanoutAnyFirst, kEldenScanoutStageLast, kEldenScanoutCommitLast,
                           tfmt, tw, th, tstride);
    if (!result.sent) {
        if (scanout->vig[0].read(kVigSource) != kEldenBufferPa[from] ||
            scanout->vig[1].read(kVigSource) != kEldenBufferPa[from])
            return EldenBondedAttempt::Fault;
        *rejection = result.rejection;
        return result.staged ? EldenBondedAttempt::Reverted : EldenBondedAttempt::Deferred;
    }
    gEldenActiveW = tw;
    gEldenActiveH = th;
    gEldenActiveStride = tstride;
    if (qseedOn && !gEldenQseedLogged) {
        gEldenQseedLogged = true;
        IOLog("ELDEN-DPU-QSEED: active %ux%u (stride=%#x) -> 1904x3040 fmt=%#x op=%#x/%#x\n",
              tw, th, tstride, tfmt, scanout->vig[0].read(0xa04), scanout->vig[1].read(0xa04));
    }
    gEldenLastCommit = result.frame;
    gEldenHaveCommit = true;
    *phase = {result.frame, result.line0, result.line1, 0};
    return EldenBondedAttempt::Submitted;
}

extern "C" IOMemoryMap *elden_scanout_map_slot(unsigned slot)
{
    if (slot >= gEldenBondedSlots)
        return nullptr;
    auto *memory = IODeviceMemory::withRange(kEldenBufferPa[slot], kScanoutReserveBytes);
    auto *mapping = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(memory);
    if (mapping && (!mapping->getVirtualAddress() || mapping->getPhysicalAddress() != kEldenBufferPa[slot] ||
                    mapping->getLength() != kScanoutReserveBytes))
        OSSafeReleaseNULL(mapping);
    return mapping;
}

extern "C" uint32_t elden_scanout_active_format(void)
{
    const auto *scanout = gEldenBondedScanout;
    return scanout ? scanout->vig[0].read(0x30) : 0x237ffu;
}

extern "C" void elden_panel_latch_report(void)
{
    unsigned normalFlip = 0;
    PE_parse_boot_argn("elden-flip", &normalFlip, sizeof(normalFlip));
    if (normalFlip) {
        IOLog("ELDEN-LATCH: end result=reserved-for-desktop restored=1 thawed=1\n");
        return;
    }
    if (!eldenScanoutReservationQualified()) {
        IOLog("ELDEN-LATCH: end result=reservation-refused restored=1 thawed=1\n");
        return;
    }
    EldenLatchProbe probe;
    EldenRouteRegion back;
    if (!probe.open() || !back.open(kScanoutReserveBase, kScanoutReserveBytes, 0)) {
        IOLog("ELDEN-LATCH: end result=route-or-mapping-refused restored=1 thawed=1\n");
        return;
    }
    unsigned gopText = 1, earlyRetire = 1, gpu = 0;
    PE_parse_boot_argn("elden-gop-text", &gopText, sizeof(gopText));
    PE_parse_boot_argn("early-retire", &earlyRetire, sizeof(earlyRetire));
    PE_parse_boot_argn("fb-gpu", &gpu, sizeof(gpu));
    if (gopText || earlyRetire || gpu != 1) {
        IOLog("ELDEN-LATCH: end result=display-policy-refused restored=1 thawed=1\n");
        return;
    }
    auto *pixels = reinterpret_cast<volatile uint32_t *>(back.address);
    for (unsigned y = 0; y < 3040; ++y)
        for (unsigned x = 0; x < 1904; ++x)
            pixels[y * 1904 + x] = (x < 952) == (y < 1520) ? 0xffda265e : 0xff0dbc89;
    __asm__ volatile("dsb sy" ::: "memory");
    if (!probe.panel[0].startMisr() || !probe.panel[1].startMisr()) {
        IOLog("ELDEN-LATCH: end result=crc-unavailable restored=1 thawed=1\n");
        return;
    }

    IOService *display = activeLegacyDisplay;
    display->retain();
    const uint64_t deadline = probeNowUs() + 250000;
    IOReturn hold;
    do {
        hold = native_legacy_scanout_probe_hold(display, true);
        if (hold == kIOReturnBusy)
            IOSleep(8);
    } while (hold == kIOReturnBusy && probeNowUs() < deadline);
    if (hold != kIOReturnSuccess) {
        display->release();
        IOLog("ELDEN-LATCH: end result=front-writer-busy code=%#x restored=1 thawed=1\n", unsigned(hold));
        return;
    }

    // elden-latch-line=<L> stages and flushes mid-frame, at lines L..L+40 (commit by L+60),
    // to show the double-buffered SSPP address applies only at the frame boundary.
    uint32_t latchLine = 0;
    PE_parse_boot_argn("elden-latch-line", &latchLine, sizeof(latchLine));
    if (latchLine < 4 || latchLine > 3300)
        latchLine = 0;
    const uint32_t stageFirst = latchLine ? latchLine : kBlankFirst;
    const uint32_t stageLast = latchLine ? latchLine + 40 : kBlankLast;
    const uint32_t commitLast = latchLine ? latchLine + 60 : kBlankLast;
    IOLog("ELDEN-LATCH: window=%u/%u/%u\n", stageFirst, stageLast, commitLast);
    const uint32_t fsr = probe.bank.read(0x58);
    const char *result = "front-crc-unstable";
    bool restored = true;
    bool boundary = false;
    EldenProbeCrc initial{}, alternate{}, returned{};
    uint32_t originalFrame = 0, alternateFrame = 0, returnedFrame = 0;
    const uint32_t first = probe.panel[0].read(kPanelFrameCount);
    if (probe.settled(kProbeFront, first, 2, initial, originalFrame)) {
        IOLog("ELDEN-LATCH: front frame=%u crc=%08x/%08x\n", originalFrame, initial.left, initial.right);
        const auto next = probe.flip(kProbeFront, kProbeBack, stageFirst, stageLast, commitLast);
        eldenProbePrintFlip("front-to-back", next);
        if (next.sent) {
            restored = false;
            EldenProbeCapture forward, reverseCapture;
            const bool different = probe.settled(kProbeBack, next.frame, 2, alternate, alternateFrame, &forward) &&
                initial.left != alternate.left && initial.right != alternate.right;
            IOLog("ELDEN-LATCH: back frame=%u crc=%08x/%08x distinct=%u\n",
                  alternateFrame, alternate.left, alternate.right, unsigned(different));
            if (different)
                IOSleep(175); // Leave the immutable pattern up for the external camera.
            const auto reverse = probe.flip(kProbeBack, kProbeFront, stageFirst, stageLast, commitLast);
            eldenProbePrintFlip("back-to-front", reverse);
            restored = reverse.sent && probe.settled(kProbeFront, reverse.frame, 2, returned, returnedFrame, &reverseCapture) &&
                initial.equals(returned) && probe.qualified(kProbeFront) && probe.bank.read(0x58) == fsr;
            IOLog("ELDEN-LATCH: returned frame=%u crc=%08x/%08x fsr=%#x/%#x\n",
                  returnedFrame, returned.left, returned.right, fsr, probe.bank.read(0x58));
            const bool forwardClean = forward.boundary("front-to-back", next.frame, initial, alternate);
            const bool reverseClean = reverseCapture.boundary("back-to-front", reverse.frame, alternate, returned);
            boundary = restored && different && forwardClean && reverseClean;
            result = restored ? (different ? "roundtrip-pass" : "back-crc-unconfirmed") : "restore-unconfirmed";
        } else {
            restored = probe.qualified(kProbeFront) &&
                probe.settled(kProbeFront, originalFrame, 1, returned, returnedFrame) && initial.equals(returned);
            result = next.state;
        }
    }
    for (auto &panel : probe.panel)
        panel.stopMisr();
    const bool thawed = restored && native_legacy_scanout_probe_hold(display, false) == kIOReturnSuccess;
    display->release();
    IOLog("ELDEN-LATCH: end result=%s boundary=%u restored=%u thawed=%u misr=%#x/%#x\n", result,
          unsigned(boundary), unsigned(restored), unsigned(thawed), probe.panel[0].read(kPanelMisrControl),
          probe.panel[1].read(kPanelMisrControl));
}

// ---------------------------------------------------------------------------
// Direct scanout (P2, dpu-scanout=2): stage 1 translation for the display's
// SMMU context bank so the VIG pipes can fetch the compositor's IOSurface pages.
// Port of ShengUfs dpuEnable/native_ufs_dpu_map (SM8550, SIDs 0x1c00/0x1c02) to
// Elden's MDSS streams 0x800/0x802 (Root-156 route report: SMR group 2, bank 2,
// translation off). The table keeps 0x80000000..0xffffffff identity-mapped
// (GOP 0xfc800000, the two reserved slots, DSI command DMA 0xd4efe000) and adds
// four 32 MiB windows at 0x10000000 for compositor surfaces.
// ---------------------------------------------------------------------------
namespace {
constexpr IOPhysicalAddress64 kDpuSmmu = 0x15000000;
constexpr uint32_t kDpuWindow = 0x10000000U, kDpuSlots = 4, kDpuSlotBytes = 64U << 20,
                   kDpuSlotTables = kDpuSlotBytes >> 21;
constexpr uint32_t kDpuFaults = 0xc00001feU;
IOMemoryMap *gDpuSmmuMap;
volatile uint32_t *gDpuCbRegs;
uint64_t *gDpuTables;
IOLock *gDpuLock;
uint32_t gDpuState;   // 0 untouched, bit 31 on | bank, 0xdead000n refused at step n
uint32_t gDpuCheck[8];

inline uint32_t dpuRead(volatile uint32_t *base, unsigned offset) { return base[offset / 4]; }
inline void dpuWrite(volatile uint32_t *base, unsigned offset, uint32_t value) { base[offset / 4] = value; }

void dpuClean(const void *start, size_t length)
{
    for (size_t off = 0; off < length; off += 64)
        __asm__ volatile("dc civac, %0" ::"r"(static_cast<const uint8_t *>(start) + off) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

bool dpuTlbFlush(volatile uint32_t *cb)
{
    dpuWrite(cb, 0x618, 0);   // TLBIALL
    dpuWrite(cb, 0x7f0, 0);   // TLBSYNC
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned spin = 0; spin < 100000; ++spin)
        if (!(dpuRead(cb, 0x7f4) & 1))
            return true;
    return false;
}
} // namespace

extern "C" uint32_t elden_dpu_state(void) { return gDpuState; }

extern "C" uint32_t elden_dpu_enable(void)
{
    if (gDpuState)
        return gDpuState;
    auto *memory = IODeviceMemory::withRange(kDpuSmmu, 0x100000);
    gDpuSmmuMap = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(memory);
    if (!gDpuSmmuMap || !gDpuSmmuMap->getVirtualAddress())
        return gDpuState = 0xdead0006U;
    auto *s = reinterpret_cast<volatile uint32_t *>(gDpuSmmuMap->getVirtualAddress());
    const uint32_t idr0 = dpuRead(s, 0x20), idr1 = dpuRead(s, 0x24);
    const unsigned groups = (idr0 & 255) > 128 ? 128 : (idr0 & 255), banks = idr1 & 255;
    const unsigned pages = 1U << (((idr1 >> 28) & 7) + 1);
    unsigned bank = UINT32_MAX, group = 0;
    uint32_t smr = 0, s2cr = 0;
    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t value = dpuRead(s, 0x800 + 4 * i);
        if (!(value & 0x80000000U))
            continue;
        const uint32_t mask = (value >> 16) & 0x7fff;
        if ((value ^ 0x800U) & 0x7fff & ~mask)
            continue;
        group = i; smr = value; s2cr = dpuRead(s, 0xc00 + 4 * i); bank = s2cr & 255;
        break;
    }
    if (bank >= banks || ((s2cr >> 16) & 3) != 0 || (pages + banks) * 4096 > 0x100000)
        return gDpuState = 0xdead0001U;
    auto *cb = reinterpret_cast<volatile uint32_t *>(gDpuSmmuMap->getVirtualAddress() + (pages + bank) * 4096);
    const uint32_t cbar = dpuRead(s, 0x1000 + 4 * bank), oldSctlr = dpuRead(cb, 0x0);
    IOLog("ELDEN-DPU-SMMU: group=%u smr=%#x s2cr=%#x bank=%u cbar=%#x sctlr=%#x fsr=%#x\n", group, smr, s2cr, bank,
          cbar, oldSctlr, dpuRead(cb, 0x58));
    if (((cbar >> 16) & 3) != 1 || (oldSctlr & 1))
        return gDpuState = 0xdead0001U;
    const size_t bytes = (2 + kDpuSlots * kDpuSlotTables) * 4096;
    auto *tables = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) | IOOptionBits(kIOMemoryMapperNone), bytes, 4096);
    gDpuLock = IOLockAlloc();
    if (!tables || !gDpuLock)
        return gDpuState = 0xdead0002U;
    auto *l1 = static_cast<uint64_t *>(tables->getBytesNoCopy());
    const uint64_t pa = tables->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    bzero(l1, bytes);
    const uint64_t attrs = (1ULL << 10) | (1ULL << 6);   // AF, AP EL0/EL1 RW, attribute 0
    // One table serves level 0/1 (entry 0 points back at itself, sheng i564).
    l1[0] = pa | 3;
    l1[2] = 0x80000000ULL | attrs | 1;
    l1[3] = 0xc0000000ULL | attrs | 1;
    for (uint32_t t = 0; t < kDpuSlots * kDpuSlotTables; ++t)
        l1[(kDpuWindow >> 21) + t] = (pa + (2 + t) * 4096ULL) | 3;
    dpuClean(l1, bytes);
    const uint32_t old[5] = {dpuRead(cb, 0x20), dpuRead(cb, 0x24), dpuRead(cb, 0x10), dpuRead(cb, 0x30), dpuRead(cb, 0x38)};
    dpuWrite(cb, 0x20, uint32_t(pa));
    dpuWrite(cb, 0x24, uint32_t(pa >> 32));
    dpuWrite(cb, 0x10, 5U | (7U << 15));            // TCR2: 48-bit PA, SEP 7
    dpuWrite(cb, 0x30, 32U | (1U << 23));           // TCR: T0SZ 32, 4 KiB, no TTBR1
    dpuWrite(cb, 0x38, 0x44);                       // MAIR0 attr 0: normal non-cacheable
    __asm__ volatile("dsb sy" ::: "memory");
    gDpuCheck[0] = dpuRead(cb, 0x20); gDpuCheck[1] = dpuRead(cb, 0x30); gDpuCheck[2] = dpuRead(cb, 0x58);
    const auto undo = [&](uint32_t why) {
        dpuWrite(cb, 0x0, oldSctlr);
        __asm__ volatile("dsb sy; isb" ::: "memory");
        dpuWrite(cb, 0x20, old[0]); dpuWrite(cb, 0x24, old[1]); dpuWrite(cb, 0x10, old[2]);
        dpuWrite(cb, 0x30, old[3]); dpuWrite(cb, 0x38, old[4]);
        const uint32_t fsr = dpuRead(cb, 0x58);
        if (fsr & (1U << 30)) dpuWrite(cb, 0x8, 1);
        if (fsr & kDpuFaults) dpuWrite(cb, 0x58, fsr);
        dpuTlbFlush(cb);
        IOLog("ELDEN-DPU-SMMU: refused step=%#x check=%#x/%#x/%#x/%#x far=%#x/%#x fsynr=%#x us=%u\n", why, gDpuCheck[0],
              gDpuCheck[1], gDpuCheck[2], gDpuCheck[3], gDpuCheck[4], gDpuCheck[5], gDpuCheck[6], gDpuCheck[7]);
        return gDpuState = why;
    };
    if (gDpuCheck[0] != uint32_t(pa) || gDpuCheck[1] != (32U | (1U << 23)))
        return undo(0xdead0003U);
    if (!dpuTlbFlush(cb))
        return undo(0xdead0004U);
    dpuWrite(cb, 0x0, 1U | (1U << 5) | (1U << 6));  // SCTLR: M, CFRE, CFIE (fault terminates, no stall)
    __asm__ volatile("dsb sy; isb" ::: "memory");
    uint32_t fsr = 0, us = 0;
    for (; us < 50000; us += 500) {                  // six frames of the live scanout through the new table
        fsr = dpuRead(cb, 0x58);
        if (fsr & kDpuFaults)
            break;
        IODelay(500);
    }
    gDpuCheck[3] = fsr; gDpuCheck[7] = us;
    if (fsr & kDpuFaults) {
        gDpuCheck[4] = dpuRead(cb, 0x60); gDpuCheck[5] = dpuRead(cb, 0x64); gDpuCheck[6] = dpuRead(cb, 0x68);
        return undo(0xdead0005U);
    }
    gDpuTables = l1;
    gDpuCbRegs = cb;
    IOLog("ELDEN-DPU-SMMU: stage1 on bank=%u tables=%#llx window=%#x slots=%u\n", bank, pa, kDpuWindow, kDpuSlots);
    return gDpuState = 0x80000000U | bank;
}

extern "C" uint32_t elden_dpu_live(unsigned reg)
{
    return gDpuCbRegs ? dpuRead(gDpuCbRegs, reg ? 0x58 : 0x0) : 0xffffffffU;
}

extern "C" uint32_t elden_dpu_map(unsigned slot, const uint64_t *pages, unsigned count)
{
    if (!gDpuTables || slot >= kDpuSlots || count > kDpuSlotBytes / 4096)
        return 0;
    uint64_t *l3 = gDpuTables + 1024 + size_t(slot) * kDpuSlotTables * 512;
    const uint64_t attrs = (1ULL << 10) | (1ULL << 6);
    for (unsigned i = 0; i < kDpuSlotTables * 512; ++i) {
        if (i < count && (pages[i] & 0xfff))
            return 0;
        l3[i] = i < count ? (pages[i] | attrs | 3) : 0;
    }
    dpuClean(l3, kDpuSlotTables * 4096);
    IOLockLock(gDpuLock);
    const bool synced = dpuTlbFlush(gDpuCbRegs);
    IOLockUnlock(gDpuLock);
    return synced ? kDpuWindow + slot * kDpuSlotBytes : 0;
}


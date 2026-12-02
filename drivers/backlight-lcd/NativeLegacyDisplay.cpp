#define NATIVE_GPU_TRACE_OPTIONAL
#include "NativeGpuTrace.h"
#include "NativeLegacyRequest.h"
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the unchanged original generic framebuffer implementation. Unknown
// backend leaves stop; this class is not yet a published system display.
#include "OriginalLegacyFramebufferABI.h"
#include "NativeGOPWire.h"
#include "NativeHalfCodes.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include "EldenScanoutHardware.h"
#include "EldenScanoutQueue.h"
extern "C" void elden_native_present_report(void);
extern "C" bool native_legacy_gpu_flip_ready(void);
extern "C" bool elden_a830_metal_fence_range(uint32_t *, uint32_t *);
extern "C" bool native_legacy_gpu_offer_flip(void *, IOMemoryDescriptor *, uint64_t, uint32_t, uint32_t,
                                            uint32_t, uint64_t, uint32_t, bool *);
extern "C" int elden_mmcx_set_vote(uint32_t client_bit, uint32_t vlvl) __attribute__((weak_import));
extern "C" int elden_disp_mm0_set(int active) __attribute__((weak_import));
extern "C" void elden_cpugov_wake_kick(void) __attribute__((weak_import));
extern "C" uint32_t elden_rot_diag_enabled(void) __attribute__((weak_import));
extern "C" boolean_t ml_set_interrupts_enabled(boolean_t enable);
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>
#endif
#if defined(NATIVE_LEGACY_RELEASE_CONSOLE) && NATIVE_LEGACY_RELEASE_CONSOLE
extern "C" void PE_elden_release_gop_console(void);
#endif
extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned,void *,void *);
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);
extern "C" void native_legacy_registration_observed(IOService *);
extern "C" void native_legacy_swap_stage(unsigned);
extern "C" void native_legacy_client_enter(task_t,uint32_t);
extern "C" void native_legacy_client_observed(IOReturn,IOUserClient *);
extern "C" void native_gop_note_display_client(task_t);
extern "C" void native_legacy_pm_observed(unsigned,IOReturn,unsigned long);
#if defined(NATIVE_LEGACY_ELDEN_LCD_DIAGNOSTIC) && NATIVE_LEGACY_ELDEN_LCD_DIAGNOSTIC
extern "C" bool elden_lcd_24b156_trace_enabled();
extern "C" void elden_lcd_24b156_trace_state_request(uint32_t,uint32_t,uint32_t,uint32_t,bool,int);
extern "C" void elden_lcd_24b156_display_power(uint32_t,int);
#endif
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy);
extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other);
extern "C" void native_legacy_swap_validation_observed(bool,unsigned,const void *,const void *);
// The surface of a rejected swap, as the validator read it: width, height, format, planes, stride, allocation, descriptor length.
extern "C" void native_legacy_surface_rejected(uint64_t,uint64_t,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t);
extern "C" bool native_legacy_prepare_scanout(void);
extern "C" void native_legacy_transfer_observed(IOReturn,const void *,uint64_t);
extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);
extern "C" void native_legacy_retirement_observed(IOService *);
// GPU hand-off (boot-arg fb-gpu=1): the frame is offered to the privileged GPU client instead of being copied; the swap retires when the
// client reports the GPU copy done (native_legacy_gpu_complete). A refused offer or a failed copy uses the CPU copy below and is counted.
// format: NGP_BGRX8888, or for a half-float surface NGP_RGBA16F_LINEAR / NGP_RGBA16F_ENCODED (the client converts it on the GPU).
extern "C" bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
// The compositor's swapped surfaces, for a display that fetches them itself: [0] distinct surfaces seen, [1] swaps checked; for the first four, at
// [2 + 3 * k]: allocation bytes, physical segments, largest segment (KiB). The pages are wired for the count and released.
extern "C" {volatile uint32_t native_legacy_surfaces[14];}
// Direct scanout (dpu-scanout=2): the display's two pipes fetch the compositor's surface through the display bank's window
// (NativeUfs native_ufs_dpu_map). [0] flips, [1] surfaces mapped, [2] map failures, [3] latches that took over 50 ms, [4] longest latch (us),
// [5] latch total (us, for the mean), [6] surfaces let go, [7] swaps that fell back to the copy, [8] flips back to the boot memory,
// [9] swaps held back until the GPU had written the frame (the compositor submits the swap when the command buffer is scheduled), [10] total
// and [11] longest wait (us), [12] waits that reached 250 ms, [13] waits of 8 ms or more (longer than a refresh at 120 Hz: the frame missed a flip).
extern "C" {volatile uint32_t native_legacy_direct[14];}
// Direct Flip (elden-direct-flip, /chosen u32 or boot-arg; 0 = off, the copy path as before): the display pipes fetch the compositor's
// surface whenever it is fetchable and its GPU fence has passed; any other frame is copied by the GPU client into a reserved scanout slot
// and that slot is flipped by the same engine. native_legacy_dflip: [0] mode, [1] direct flips, [2] copy flips, [3] blank flips,
// copy fallbacks for [4] format, [5] geometry/stride, [6] no direct slot or map failure, [7] the FP16 guard; [8] CPU copies (the GPU client
// refused or failed), [9] GPU copy failures, [10] latches, [11] latch total (us), [12] longest latch (us), [13] latches still pending
// three frames after the flush, [14] retired with the timing engine stopped, [15] copy swaps whose retirement waited for a latch (the
// held surface was still on the pipes), [16] copy swaps retired at submission, [17] replays (a surface flipped with no GPU submission
// since it left the pipes: its content cannot have changed), [18] flips held for a busy flush, [19] underrun count at the last FP16 check,
// [20] FP16 fetch turned off by the underrun guard, [21] pipe programs (format or geometry changes), [22] quarantined slots,
// [23] waits for a free reserved slot.
extern "C" {volatile uint32_t native_legacy_dflip[24];}
// DirectFlip 3-stage pipeline & wake telemetry: [0] staged into dfReady while dfPending awaited VSync,
// [1] promoted directly dfReady->dfPending in dflipLatchTick(), [2] real gpuFenceWaitUs sum, [3] max,
// [4] queueWaitUs (prior-slot wait) sum, [5] max, [6] RB0 fence IRQ wakes, [7] RB1 fence IRQ wakes,
// [8] touch wake calls, [9] touch wakes after >100 ms display idle.
extern "C" {volatile uint64_t native_legacy_dflip_pipe[10];}
// The swap rectangles QuartzCore sends with Direct Flip on (both request rectangles, four words each as the request holds them):
// [0] swaps seen, [1] swaps whose first rectangle is not the last full one seen, [2] same for the second rectangle, [3..6] the first
// rectangle and [7..10] the second rectangle of the most recent such swap, [11..14] / [15..18] the most common (first seen) ones.
// A partial update rectangle means the compositor expects the display to keep the rest of the previous picture.
extern "C" {volatile uint32_t native_legacy_dflip_rects[19];}
// Stale-buffer check (elden-dflip-check, /chosen u32 or boot-arg, default 0; costs about 1 ms of work loop per frame): a sparse hash of
// each half of a direct surface (VIG0 / VIG1 = MISR link 1 / 2; every 32nd row, every 4th word) when it is flipped and when it leaves
// the pipes. native_legacy_dflip_check: [0] hashes, [1] flips of a surface unchanged in both halves since it left the pipes, [2]
// stale-shown events (unchanged in a half since it left, and that half differs from the picture on the pipes: the panel steps back),
// [3] longest hash (us). native_legacy_dflip_stale (the first 64 stale-shown events): {us, slot | shown << 8 | stale halves << 16
// (bit 0 left, bit 1 right), flip hash left << 32 | right, us since it left << 32 | GPU submissions since it left}.
extern "C" {volatile uint32_t native_legacy_dflip_check[4];volatile uint64_t native_legacy_dflip_stale[64][4];volatile uint32_t native_legacy_dflip_stale_count;}
#include <pexpert/device_tree.h>
static unsigned dflipCheckConfig()
{
    static int cached=-1;
    if(cached>=0)return unsigned(cached);
    uint32_t value=0;
    if(!PE_parse_boot_argn("elden-dflip-check",&value,sizeof(value))) {
        DTEntry chosen=nullptr;const void *prop=nullptr;unsigned int length=0;
        if(SecureDTLookupEntry(nullptr,"/chosen",&chosen)==kSuccess && SecureDTGetProperty(chosen,"elden-dflip-check",&prop,&length)==kSuccess &&
           prop && length==sizeof(uint32_t))memcpy(&value,prop,sizeof(value));
    }
    cached=value?1:0;
    return unsigned(cached);
}
#include <pexpert/device_tree.h>
// elden-copy-fence (/chosen u32 or boot-arg, default 0): the bonded copy path (Direct Flip off) offers a swap to the GPU copy only
// after the swap's validated GPU fence passed. GPU queue order alone did not keep the copy behind the render it reads (Root-412
// period-2 alternations on the copy path; none when the same buffers were fetched after the fence, Root-415).
static unsigned copyFenceConfig()
{
    static int cached=-1;
    if(cached>=0)return unsigned(cached);
    uint32_t value=0;
    if(!PE_parse_boot_argn("elden-copy-fence",&value,sizeof(value))) {
        DTEntry chosen=nullptr;const void *prop=nullptr;unsigned int length=0;
        if(SecureDTLookupEntry(nullptr,"/chosen",&chosen)==kSuccess && SecureDTGetProperty(chosen,"elden-copy-fence",&prop,&length)==kSuccess &&
           prop && length==sizeof(uint32_t))memcpy(&value,prop,sizeof(value));
    }
    cached=value?1:0;
    return unsigned(cached);
}
// A boot-arg wins when present, else the /chosen u32 of the same name (pack_elden_system_gpu.py --chosen-u32), else 0.
static unsigned dflipConfig()
{
    static int cached=-1;
    if(cached>=0)return unsigned(cached);
    uint32_t value=0;
    if(!PE_parse_boot_argn("elden-direct-flip",&value,sizeof(value))) {
        DTEntry chosen=nullptr;const void *prop=nullptr;unsigned int length=0;
        if(SecureDTLookupEntry(nullptr,"/chosen",&chosen)==kSuccess && SecureDTGetProperty(chosen,"elden-direct-flip",&prop,&length)==kSuccess &&
           prop && length==sizeof(uint32_t))memcpy(&value,prop,sizeof(value));
    }
    if(value>2)value=0;
    cached=int(value);
    return value;
}
// Direct scanout content checks (elden-tear-check, default 1): a sparse hash of the scanned surface (every 64th row, every 4th pixel,
// after an incoherent-IO flush of those rows) taken when the surface is flipped, when its flip has latched (it is on the panel) and when
// the next flip has latched (it left the panel). native_legacy_tear: [0] surfaces hashed, [1] stale at flip (same hash as when this surface
// last left the panel: the compositor's render had not reached it), [2] written between flip and latch (the GPU wrote it after the fence
// passed), [3] written while on the panel (a tear: the picture changed during scanout), [4] longest hash (us), [5] slot remaps,
// [6] enabled (dpu-scanout=3, or elden-tear-check), [7] events recorded, [8] hashes over 1 ms, [9] direct swaps whose first fence look found
// the GPU idle (every fence handed out already retired: the frame's render was not in the kernel yet, or there was none), [10] direct
// swaps looked at ([9] and [10] are counted with the checks off too). native_legacy_tear_ring: the first 64 type 2/3 events
// {us, type<<56|slot<<48|frame, before<<32|after, submitted<<32|retired}.
// Per-swap timeline of the direct path (the newest 4096 latched swaps): {validated (the swap reached the driver), GPU writes
// complete, flipped, latched} in microseconds since boot; native_legacy_swap_count counts every entry written.
extern "C" {volatile uint64_t (*native_legacy_swap_ring)[4]=nullptr;volatile uint32_t native_legacy_swap_count;}
extern "C" {volatile uint32_t native_legacy_tear[12];volatile uint64_t native_legacy_tear_ring[64][4];}
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired) __attribute__((weak_import));
extern "C" bool native_adreno_fences_detail(uint32_t *,uint32_t *,uint32_t *) __attribute__((weak_import));
extern "C" bool native_adreno_surface_write_fence_pa(uint64_t pa0,uint32_t *out_fence,bool *completed) __attribute__((weak_import));
extern "C" void adreno830_dcvs_late_frame(uint32_t late_us) __attribute__((weak_import));
extern "C" void adreno830_dcvs_vsync(void) __attribute__((weak_import));
extern "C" __attribute__((weak)) volatile uint32_t pagani_input_touch_events;
extern "C" void adreno830_register_display_fence_hook(void (*fn)(uint32_t retired)) __attribute__((weak_import));
// The swap lifecycle: native_legacy_ring holds the newest native_legacy_ring_cap events (allocated at start: a static array of this size no longer fits the kernel's data segment), {[0] microseconds since boot (64 bit), [1] event << 56 | slot + 1 << 48 |
// swaps validated and not retired << 40 | GPU fences outstanding << 24 | the request's tag (24 bits)}. Events: 1 swap validated, 2 fence wait
// begun, 3 fence passed, 4 flipped to a slot, 5 latched, 6 retired, 7 offered to the GPU copy, 8 blank frame. native_legacy_snap is the 64
// events before the first swap whose validation to flip took over 100 ms (native_legacy_snap_count 1 once taken). native_legacy_swapstat:
// [0] swaps validated, [1] kicks, [2] kicks refused for a swap in flight (transferred), [3] refused while the display is not ready, [4] with no
// validated head, [5] direct flips refused for a latch in flight, [6] fence waits begun, [7] swaps that took the copy path, [8] blank frames,
// [9] flips, [10] latches, [11] retires, [12] validation to flip over 100 ms, [13] the longest (us), [14] their total (us), [15] most swaps
// validated and not yet retired.
extern "C" {volatile uint64_t native_legacy_center_half[2];}
extern "C" {volatile uint64_t (*native_legacy_ring)[2]=nullptr;volatile uint32_t native_legacy_ring_cap=0;volatile uint32_t native_legacy_ring_count;volatile uint64_t native_legacy_snap[64][2];volatile uint32_t native_legacy_snap_count;volatile uint32_t native_legacy_swapstat[16];}
// What the compositor presents and where each frame goes: swaps accepted with [0] plain 'BGRA', [1] one-plane compressed '&BGA', [2] half-float
// 'RGhA'; [3] swaps refused for the surface's format and [4] that format (the last one); frames [5] the display pipes fetch themselves (8-bit
// only), handed to the GPU client as [6] 8-bit and [7] half float, converted by the CPU as [8] 8-bit and [9] half float. A render server
// that takes the device for a virtual machine draws half float (QuartzCore's IOMFBDisplay::framebuffer_pixel_format), which the display pipes
// cannot fetch: every such frame costs one more full-screen pass.
extern "C" {volatile uint32_t native_legacy_formats[10];}
static inline void countFormat(unsigned index) {native_legacy_formats[index]=native_legacy_formats[index]+1;}
extern "C" uint32_t native_ufs_dpu_map(unsigned slot,const uint64_t *pages,unsigned count) __attribute__((weak_import));
extern "C" volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
// Board display-SMMU provider (Elden: LegacyDisplayProbe.cpp), preferred over the ShengUfs one.
extern "C" uint32_t elden_dpu_enable(void) __attribute__((weak_import));
extern "C" uint32_t elden_dpu_map(unsigned slot,const uint64_t *pages,unsigned count) __attribute__((weak_import));
static void noteSurface(OSObject *surface,IOMemoryDescriptor *memory)
{
    static OSObject *seen[4];
    native_legacy_surfaces[1]=native_legacy_surfaces[1]+1;
    for(OSObject *known:seen)if(known==surface)return;
    const unsigned k=native_legacy_surfaces[0];
    native_legacy_surfaces[0]=k+1;
    if(k>=4)return;
    seen[k]=surface;
    if(memory->prepare()!=kIOReturnSuccess)return;
    uint32_t segments=0;uint64_t largest=0;
    for(IOByteCount offset=0,length=0;offset<memory->getLength() && segments<100000;offset+=length,++segments) {
        if(!memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone) || !length)break;
        if(length>largest)largest=length;
    }
    memory->complete();
    native_legacy_surfaces[2+3*k]=uint32_t(memory->getLength());native_legacy_surfaces[3+3*k]=segments;native_legacy_surfaces[4+3*k]=uint32_t(largest>>10);
}
extern "C" void native_legacy_gpu_fallback_observed(int status);
// Swaps retired when the GPU client took the frame (before its copy finished), and copies that then failed after such a retirement.
extern "C" {volatile uint64_t native_legacy_early_retires,native_legacy_early_failures;}
// Swaps the family gave up on after waiting 5 s for them (cancelSwapsAfterTimeout).
extern "C" {volatile uint64_t native_legacy_swap_timeouts;}
// Display refresh tick (boot-arg vsync=<Hz>, 0 or absent: off). The original family sends the compositor's vsync message (type 5)
// through native_legacy_vsync_notify, the unchanged original sender, but only a platform subclass calls it from the panel's vblank and
// that subclass is not part of this port: without it the render server never saw a vsync. The GOP scanout has no vblank interrupt, so a
// work-loop timer stands in for it while at least one client has vsync notifications enabled. Events: 0 armed, 1 sent, 2 idle (no client),
// 3 late (deadline passed, cadence restarted), 4 started, 5 refresh properties reported at that rate.
extern "C" void native_legacy_vsync_notify(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval);
// The panel's refresh rate in Hz for the tick and the refresh properties below (0: none, the render server's own 1/60 s). By default
// boot-arg vsync; a platform may answer otherwise (its display device's mode).
extern "C" __attribute__((weak)) unsigned native_legacy_refresh_hz(void) {
    unsigned hz=0;PE_parse_boot_argn("vsync",&hz,sizeof(hz));return hz;
}
// The unchanged original setDisplayRefreshProperties: publishes IOMFBDisplayRefresh from slot 301 (getRefreshAttributes below).
extern "C" bool native_legacy_set_refresh_properties(void *display);
extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);
extern "C" uint64_t mach_continuous_time(void);
extern "C" void flush_dcache64(addr64_t addr,unsigned count,int phys);
// 32-bit BGRA, plain ('BGRA') or in Apple's lossless-compressed spelling ('&BGA', one plane): the GPU that renders the surface here writes plain rows
// either way (no compression is implemented), so the bytes are the same.
static inline bool nativeBgra(uint32_t format,uint32_t planes) {
    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1);
}
// 64-bit RGBA half float ('RGhA', one plane): iPadOS 27's render server picks it for this panel's framebuffer once a Metal device renders
// (every Metal frame was refused while only BGRA was taken). The copy converts it to the scanout's BGRA (convertHalfRows below).
static inline bool nativeHalf(uint32_t format,uint32_t planes) {return format==0x52476841 && !planes;}
static inline bool nativeScanoutFormat(uint32_t format,uint32_t planes) {return nativeBgra(format,planes) || nativeHalf(format,planes);}
// One byte per positive half bit pattern (32768); negative values and NaNs give 0, values of 1.0 and above 255.
static uint8_t *halfTable() {
    static uint8_t *table;
    if(table)return table;
    uint8_t *made=static_cast<uint8_t *>(IOMalloc(32768));
    if(!made)return nullptr;
    unsigned mode=1;PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
    const uint16_t *thresholds=mode==2?native_half::kEncoded:native_half::kLinear;
    unsigned code=0;
    for(unsigned bits=0;bits<32768;++bits) {
        while(code<255 && bits>=thresholds[code])++code;
        made[bits]=(bits>=0x7c00)?(bits==0x7c00?255:0):uint8_t(code);
    }
    if(!__sync_bool_compare_and_swap(&table,(uint8_t *)nullptr,made))IOFree(made,32768);
    return table;
}
// Rows of RGBA half floats to the scanout's BGRA rows (alpha opaque). Returns false when the table cannot be made or a row runs past either end.
static bool convertHalfRows(volatile void *dst,uint64_t dstLength,uint64_t dstStride,const void *src,uint64_t srcLength,uint64_t srcStride,
                            uint32_t width,uint32_t height) {
    const uint8_t *table=halfTable();
    if(!table || dstStride<uint64_t(width)*4 || srcStride<uint64_t(width)*8 || !height ||
       dstStride*(height-1)+uint64_t(width)*4>dstLength || srcStride*(height-1)+uint64_t(width)*8>srcLength)return false;
    for(uint32_t y=0;y<height;++y) {
        const uint64_t *in=reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src)+srcStride*y);
        volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(dst)+dstStride*y);
        for(uint32_t x=0;x<width;++x) {
            const uint64_t p=in[x];
            const uint32_t r=uint32_t(p)&0xffff,g=uint32_t(p>>16)&0xffff,b=uint32_t(p>>32)&0xffff;
            const uint32_t rv=(r&0x8000)?0:table[r],gv=(g&0x8000)?0:table[g],bv=(b&0x8000)?0:table[b];
            out[x]=0xff000000u|(rv<<16)|(gv<<8)|bv;
        }
    }
    return true;
}
// Nearest-neighbor CPU fallback for early boot frames (before the Metal GPU presenter engages) when
// scanning a logical canvas smaller than the panel (e.g. 1520x2432 -> 1904x3040) or 10-bit output.
static bool copyScaledCpu(volatile void *dst,uint64_t dstLength,uint64_t dstStride,uint32_t dstW,uint32_t dstH,
                          const void *src,uint64_t srcLength,uint64_t srcStride,uint32_t srcW,uint32_t srcH,
                          bool half,bool out10) {
    const uint8_t *table=half?halfTable():nullptr;
    const uint64_t srcBpp=half?8:4;
    if((half && !table) || !dstW || !dstH || !srcW || !srcH ||
       dstStride<uint64_t(dstW)*4 || srcStride<uint64_t(srcW)*srcBpp ||
       dstStride*(dstH-1)+uint64_t(dstW)*4>dstLength || srcStride*(srcH-1)+uint64_t(srcW)*srcBpp>srcLength)return false;
    for(uint32_t y=0;y<dstH;++y) {
        const uint32_t sy=uint32_t((uint64_t(y)*srcH)/dstH);
        const uint8_t *srow=static_cast<const uint8_t *>(src)+uint64_t(sy)*srcStride;
        volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(dst)+uint64_t(y)*dstStride);
        for(uint32_t x=0;x<dstW;++x) {
            const uint32_t sx=uint32_t((uint64_t(x)*srcW)/dstW);
            uint32_t rv,gv,bv;
            if(half) {
                const uint64_t p=reinterpret_cast<const uint64_t *>(srow)[sx];
                const uint32_t r=uint32_t(p)&0xffff,g=uint32_t(p>>16)&0xffff,b=uint32_t(p>>32)&0xffff;
                rv=(r&0x8000)?0:table[r];gv=(g&0x8000)?0:table[g];bv=(b&0x8000)?0:table[b];
            } else {
                const uint32_t px=reinterpret_cast<const uint32_t *>(srow)[sx];
                rv=(px>>16)&0xffu;gv=(px>>8)&0xffu;bv=px&0xffu;
            }
            if(out10) {
                const uint32_t r10=(rv<<2)|(rv>>6),g10=(gv<<2)|(gv>>6),b10=(bv<<2)|(bv>>6);
                out[x]=0xc0000000u|(r10<<20)|(g10<<10)|b10;
            } else {
                out[x]=0xff000000u|(rv<<16)|(gv<<8)|bv;
            }
        }
    }
    return true;
}
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
// macOS: the family's swap-info sender (swap_info_notify_dispatch_gated, bound by the build) and this kernel's own async result
// sender (protected in IOUserClient.h).
extern "C" void native_legacy_swap_info_dispatch(void *display,void *blob);
IOReturn nativeSendAsyncResult(io_user_reference_t *reference,IOReturn result,io_user_reference_t *args,UInt32 count,IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");
// macOS reads the display's modes from its timing and color elements (CoreDisplay, WindowServer): IOAVFamily's constructors, bound
// by the build (IOAVVideoTimingElement::withData, ::setColorElements, IOAVVideoColorElement::withCapabilities). The enumerations
// are passed as their integer values.
extern "C" OSObject *native_legacy_ioav_timing(const void *data,uint32_t standardType,uint32_t timingStandard);
extern "C" void native_legacy_ioav_timing_colors(OSObject *timing,OSArray *colors);
// IOMobileFramebufferLegacy::hotPlug_notify(unsigned long long) (macOS): the digital out state IOMobileFramebufferGetDigitalOutState answers.
extern "C" void native_legacy_hotplug_notify(void *display,uint64_t state);
// The request fields validateSwap reads (rectangles, layer masks, options, dimensions, surfaces), for the rejection report of the board probe.
extern "C" const unsigned native_legacy_request_layout[6]={kRequestRect0,kRequestRect1,kRequestMasks,kRequestOptions,kRequestDims,kRequestSurfaces};
extern "C" OSObject *native_legacy_ioav_color(uint32_t standardType,uint32_t depth,uint32_t encoding,uint32_t range,uint32_t eotf,
    uint32_t colorimetry,bool,const OSDictionary *,const OSDictionary *,const OSDictionary *,const OSSet *);
// IOAVElement: its ID (u64) and score (u32); the byte after the score marks an invalid score (IOAVElement::init clears the ID,
// copyProperties reads all three, hasValidScore tests the byte, 26C5035r).
static constexpr unsigned kIOAVElementID=16,kIOAVElementScore=24;
static constexpr uint64_t kDisplayColorID=100,kDisplayTimingID=1000;
#else
// iPadOS: kernel async-result sender (protected in IOUserClient.h), used for opt-in FrameInfo hardware VSync phase-lock (vsync-fi=1).
IOReturn nativeSendAsyncResult(io_user_reference_t *reference,IOReturn result,io_user_reference_t *args,UInt32 count,IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");
#endif
class NativeLegacyDisplay;
static NativeLegacyDisplay *gDirectDisplay=nullptr;
static volatile uint32_t gEldenDirectQseedMode=2u; // Proven bit-exact QSEED4 2D_4X4+dir_en + symmetric VIG1 leftFtch=4, PRELOAD_H=8 (override: dpu-qseed=0..3)
extern "C" void elden_dpu_qseed_cmd(const char *arg);
static NativeLegacyDisplay *gColorDisplay=nullptr;
static NativeLegacyDisplay *gScanoutProbeOwner=nullptr;
extern "C" volatile uint64_t native_gop_gpu_offers,native_gop_gpu_completions;
extern "C" volatile uint64_t native_gop_gpu_failures,native_gop_gpu_abandoned;
extern "C" void native_legacy_direct_snapshot(void);
class NativeLegacyDisplay : public IOMobileFramebufferLegacy {
    struct FrameInfoLatch {
        uint64_t time;
        uint32_t line;
    };
    OSDeclareDefaultStructors(NativeLegacyDisplay)
    IOMemoryMap *bootMapping=nullptr;
    void *shadow=nullptr;uint64_t shadowBytes=0;bool shadowValid=false;
    bool primary=false;
    bool logicalPM=false;
    bool transferred=false;
    // Every request the validator accepted and the family has not retired yet. A client may submit swap N+1 while swap N is still on the GPU
    // (int-131: swap 3 was validated during swap 2's GPU copy and one remembered pointer lost swap 2, which then never retired and left
    // every wait on it busy), so more than one can be pending.
    const OriginalLegacySwapRequest *validated[8]={};
    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if(!request)return false;
        for(auto entry: validated)if(entry==request)return true;
        return false;
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {for(unsigned i=0;i<8;++i)if(validated[i]==request){validated[i]=nullptr;validatedAt[i]=0;validatedKickAt[i]=0;validatedSeq[i]=0;traceRequestIds[i]=0;validatedFence[i]=0;validatedFenceValid[i]=0;}}
    uint64_t traceRequestIds[8];
    uint64_t traceNextRequest=0;
    uint64_t traceId(const OriginalLegacySwapRequest *r) {for(unsigned i=0;i<8;++i)if(validated[i]==r){if(!traceRequestIds[i])traceRequestIds[i]=++traceNextRequest;return traceRequestIds[i];}return 0;}
    uint64_t validatedAt[8];   // no initializer: IOKit objects are allocated zeroed, and a member memset would push the constructor's call to the original C2 out of the binding check's window
    uint64_t validatedKickAt[8];
    uint64_t validatedSeq[8];
    uint64_t validatedNextSeq;
    uint32_t validatedFence[8];
    uint8_t validatedFenceValid[8];
    static uint64_t nowUs() {uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
    unsigned validatedCount() const {unsigned n=0;for(auto entry: validated)if(entry)++n;return n;}
    void stat(unsigned index) {native_legacy_swapstat[index]=native_legacy_swapstat[index]+1;}
    void note(unsigned event,int slot,const OriginalLegacySwapRequest *request) {
        if(&native_gpu_trace_enabled && native_gpu_trace_enabled()) {
            OSObject *surface=nullptr;
            if(request)memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
            IOMemoryDescriptor *memory=surface?native_legacy_surface_descriptor(surface):nullptr;
            uint64_t physical=0;
            // Validation precedes prepare(). Only a retained direct slot owns wired pages.
            for(const auto &wired:directSlots)if(wired.surface==surface && wired.memory==memory){physical=wired.physical;break;}
            gpuTraceEvent(GpuTraceDisplay,0,traceId(request),event,uint64_t(uintptr_t(request)),uint64_t(uintptr_t(surface)),physical,
                          slot,shownSlot,pendingSlot,validatedCount());
            if(surface && (event==1 || event==4))gpuTraceEvent(GpuTraceDisplaySurface,0,traceId(request),physical,native_legacy_surface_width(surface),
                native_legacy_surface_height(surface),native_legacy_surface_stride(surface),native_legacy_surface_format(surface),
                native_legacy_surface_allocation(surface),memory?memory->getLength():0);
        }
        uint32_t submitted=0,retired=0;uint32_t outstanding=0;
        if(&native_adreno_fences && native_adreno_fences(&submitted,&retired)){const int32_t d=int32_t(submitted-retired);outstanding=d>0?(d>255?255:uint32_t(d)):0;}
        if(!native_legacy_ring_cap)return;
        const uint32_t n=native_legacy_ring_count;volatile uint64_t *at=native_legacy_ring[n&(native_legacy_ring_cap-1)];
        at[0]=nowUs();
        at[1]=uint64_t(event)<<56|uint64_t(slot+1)<<48|uint64_t(validatedCount()&255)<<40|uint64_t(outstanding)<<24|((uintptr_t(request)>>4)&0xffffff);
        native_legacy_ring_count=n+1;
    }
    // Microseconds since this request was validated, 0 when it is not tracked.
    uint64_t sinceValidated(const OriginalLegacySwapRequest *request) const {
        for(unsigned i=0;i<8;++i)if(validated[i]==request && validatedAt[i])return nowUs()-validatedAt[i];
        return 0;
    }
    void noteFlipDelay(const OriginalLegacySwapRequest *request) {
        const uint64_t us=sinceValidated(request);
        if(!us)return;
        native_legacy_swapstat[14]=native_legacy_swapstat[14]+uint32_t(us);
        if(us>native_legacy_swapstat[13])native_legacy_swapstat[13]=uint32_t(us>0xffffffffull?0xffffffffull:us);
        if(us>100000) {
            stat(12);
            if(!native_legacy_snap_count && native_legacy_ring_cap) {
                const uint32_t n=native_legacy_ring_count;
                for(unsigned i=0;i<64;++i) {
                    const uint32_t from=n>=64?n-64+i:i;
                    const uint32_t mask=native_legacy_ring_cap-1;native_legacy_snap[i][0]=from<n?native_legacy_ring[from&mask][0]:0;native_legacy_snap[i][1]=from<n?native_legacy_ring[from&mask][1]:0;
                }
                native_legacy_snap_count=1;
            }
        }
    }
    void addValidated(const OriginalLegacySwapRequest *request) {
        if(isValidated(request))return;
        uint32_t sub=0,ret=0;
        const bool haveFence=(&native_adreno_fences && native_adreno_fences(&sub,&ret));
        unsigned slot=0;
        for(unsigned i=0;i<8;++i)if(!validated[i]){slot=i;break;}
        validated[slot]=request;validatedAt[slot]=nowUs();validatedKickAt[slot]=0;validatedSeq[slot]=++validatedNextSeq;
        validatedFence[slot]=sub;validatedFenceValid[slot]=haveFence?1:0;
    }
    uint64_t validatedSeqFor(const OriginalLegacySwapRequest *request) const {
        for(unsigned i=0;i<8;++i)if(validated[i]==request)return validatedSeq[i];
        return 0;
    }
    uint32_t noteKickStart(const OriginalLegacySwapRequest *request) {
        const uint64_t now=nowUs();
        for(unsigned i=0;i<8;++i)if(validated[i]==request) {
            if(!validatedKickAt[i])validatedKickAt[i]=now;
            const uint64_t arr=validatedAt[i];
            if(!arr || validatedKickAt[i]<=arr)return 0;
            const uint64_t d=validatedKickAt[i]-arr;
            return d>0xffffffffull?0xffffffffu:uint32_t(d);
        }
        return 0;
    }
    bool validatedFenceFor(const OriginalLegacySwapRequest *request,uint32_t *target) const {
        for(unsigned i=0;i<8;++i)if(validated[i]==request && validatedFenceValid[i]){*target=validatedFence[i];return true;}
        return false;
    }
#include "EldenLegacyScanout.inc"
    const OriginalLegacySwapRequest *gpuRequest=nullptr;
    uint64_t gpuTraceRequest=0;
    uint64_t gpuLength=0;
    bool gpuBypass=false;
    // The swap of the frame the GPU client is copying already retired (boot-arg early-retire, default 1). Retiring the offered
    // swap releases the frame shown before it, whose copy has finished (transferred held this one back); the offered frame itself stays
    // in use until the next swap retires, so the compositor never writes a frame the GPU is still reading.
    bool gpuRetired=false;
    // How a half-float surface is encoded (boot-arg fb-half=2: values already sRGB-encoded), as the GPU client converts it.
    static uint32_t halfOfferFormat() {
        unsigned mode=1,p3_10=0;
        PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
        PE_parse_boot_argn("elden-scanout-10bit",&p3_10,sizeof(p3_10));
        if(p3_10==1)return mode==2?NGP_RGBA16F_ENCODED_P3_10:NGP_RGBA16F_LINEAR_P3_10;
        if(p3_10==2)return mode==2?NGP_RGBA16F_ENCODED_P3_DIRECT_10:NGP_RGBA16F_LINEAR_P3_DIRECT_10;
        return mode==2?NGP_RGBA16F_ENCODED:NGP_RGBA16F_LINEAR;
    }
    // The refresh tick runs on the family's work loop, the loop of the command gate that registers and removes the vsync clients, so the
    // client queue (kLegacyVsyncClients) never changes while the sender walks it.
    IOTimerEventSource *vsyncTimer=nullptr;
    uint64_t vsyncInterval=0,vsyncNext=0;
    unsigned vsyncHz=0;
    bool vsyncArmed=false;
    // Direct scanout state, used on the work loop only. DPU 9.2 inside the MDP block (0xae01000): VIG 0 and 1 at 0x4000 and 0x6000 (source
    // address 0 at +0x14, stride 0 at +0x24; VIG 1 takes the right half through its own source x), CTL 0 at 0x15000 (flush at +0x18, VIG 0
    // and 1 are bits 0 and 1). i562: a flush of the two pipes latched within 5.4 ms with no start (the panel refreshes by itself).
    struct DirectSlot {OSObject *surface;IOMemoryDescriptor *memory;uint32_t iova;uint64_t used,physical;uint32_t flipHash,latchHash,leaveHash;bool leaveValid;uint32_t stride,width,height;};
    static constexpr unsigned kDirectSlots=4;
    DirectSlot directSlots[kDirectSlots]={};
    IOMemoryMap *mdpMap=nullptr;
    volatile uint32_t *mdp=nullptr;
    uint64_t *directPages=nullptr;
    IOTimerEventSource *latchTimer=nullptr;
    const OriginalLegacySwapRequest *latchRequest=nullptr;
    uint64_t latchStart=0,directClock=0;
    int shownSlot=-1,pendingSlot=-1;
    uint32_t shownStride=0;
    // Zero-initialized by IOKit allocation (no inline initializers so constructor stays inside C2 check window).
    uint32_t directActiveW,directActiveH,directActiveFmt,directActiveUnpack,directActiveQm;
    IOMemoryMap *mdssIrqMap;
    volatile uint32_t *mdssRegs;
    volatile uint32_t *mdpIrqRegs;
    IOInterruptEventSource *vsyncIrqEvent;
    uint64_t hwVsyncAbs,hwVsyncCont,hwVsyncPrevAbs,hwVsyncCount,hwVsyncPeriodTicks,hwVsyncLastDelivered;
    uint32_t hwVsyncFrame,hwVsyncLine,hwVsyncDtMin,hwVsyncDtMax,hwVsyncDtLast,hwVsyncSeq;
    uint32_t hwIrqSpuriousStreak,hwIrqSpuriousTotal,hwUnderruns,hwVsyncRb;
    uint64_t hwVsyncRouter;
    uint32_t hwVsyncActive,hwVsyncFaulted,hwVsyncLogged,hwVsyncEnabled,displaySleeping;
    uint32_t dispHwCollapsed,mdssIsrActive,colorPendingOnWake,dispPmMask,dispSleepMmcxVlvl,dispStateMask,dispPmInited;
    uint32_t dispSavedDsi0Ctrl,dispSavedDsi1Ctrl,dispSavedDsi0Clk,dispSavedDsi1Clk,dispSavedExtraMask;
    uint32_t dispSleepCount,dispWakeCount,dispWakeFailCount;
    IOMemoryMap *dispDsiMap,*dispCcMap,*dispGccMap;
    volatile uint32_t *dispDsi0,*dispDsi1,*dispCc,*dispGcc;
    // Keep the first successful fence snapshot for this request across pending and busy polls.
    const OriginalLegacySwapRequest *fenceFor=nullptr;
    uint32_t fenceTarget=0;
    uint64_t fenceSince=0;
    bool fenceCaptured=false,fenceSlow=false;
    IOTimerEventSource *fenceTimer=nullptr;
    IOInterruptEventSource *fenceIrqEvent=nullptr;
    bool fenceIrqRegistered=false;
    uint32_t fenceWaiting=0,fenceTargetAtomic=0,fenceIrqWakes=0,latchTimerPolls=0,latchIrqHits=0;
    uint32_t lastGpuFenceWaitUs;
    uint64_t touchWakeAtUs,touchWakeVsyncAbs,touchWakeVsyncCont;
    uint32_t touchWakePending;
    bool directOn=false,directBoot=true;
    static constexpr uint32_t kVig[2]={0x4000,0x6000},kCtlFlush=0x15018;
    // Poll periods: when hardware VSync IRQ or GPU CP fence IRQ is live, timers act only as low-rate safety nets;
    // fallback polling stays 100 us if an IRQ path is unavailable or a flush is overdue past the next frame edge.
    static constexpr uint32_t kLatchPollUs=100,kFencePollUs=100;
    static constexpr uint32_t kLatchSafetyPollUs=12000,kFenceSafetyPollUs=2000;
    uint32_t latchPollIntervalUs(bool sameFrame) const {
        return (sameFrame && __atomic_load_n(&hwVsyncActive,__ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&hwVsyncFaulted,__ATOMIC_ACQUIRE)) ? kLatchSafetyPollUs : kLatchPollUs;
    }
    static void onGpuFenceRetired(uint32_t retired) {
        NativeLegacyDisplay *d=__atomic_load_n(&gDirectDisplay,__ATOMIC_ACQUIRE);
        if(!d || !d->fenceIrqEvent)return;
        const uint32_t mode=__atomic_load_n(&d->fenceWaiting,__ATOMIC_ACQUIRE);
        if(!mode)return;
        if(mode==1u) {
            const uint32_t target=__atomic_load_n(&d->fenceTargetAtomic,__ATOMIC_RELAXED);
            if(!eldenDisplayFenceAtOrAfter(retired,target))return;
            __atomic_store_n(&d->fenceWaiting,0u,__ATOMIC_RELEASE);
            __atomic_fetch_add(&d->fenceIrqWakes,1u,__ATOMIC_RELAXED);
            __atomic_fetch_add(&native_legacy_dflip_pipe[6],1ull,__ATOMIC_RELAXED);
            d->fenceIrqEvent->interruptOccurred(nullptr,nullptr,0);
        } else if(mode==2u) {
            // RB1 surface write fence: KMD invokes this hook on every CP_CACHE_FLUSH_TS IRQ (RB0 or RB1)
            // with RB0's completed seq31. Wake the display workloop to re-check RB1 completion lock-safely.
            __atomic_store_n(&d->fenceWaiting,0u,__ATOMIC_RELEASE);
            __atomic_fetch_add(&d->fenceIrqWakes,1u,__ATOMIC_RELAXED);
            __atomic_fetch_add(&native_legacy_dflip_pipe[7],1ull,__ATOMIC_RELAXED);
            d->fenceIrqEvent->interruptOccurred(nullptr,nullptr,0);
        }
    }
    static void fenceIrqFired(OSObject *owner,IOInterruptEventSource *,int) {
        auto *d=static_cast<NativeLegacyDisplay *>(owner);
        if(d->fenceFor)d->fenceTick();
    }
    void attachFenceIrq(IOWorkLoop *loop) {
        if(!loop || fenceIrqEvent || !&adreno830_register_display_fence_hook)return;
        IOInterruptEventSource *ev=IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::fenceIrqFired);
        if(!ev || loop->addEventSource(ev)!=kIOReturnSuccess){OSSafeReleaseNULL(ev);return;}
        fenceIrqEvent=ev;
        adreno830_register_display_fence_hook(&NativeLegacyDisplay::onGpuFenceRetired);
        fenceIrqRegistered=true;
    }
    // The boot loader's scanout, read from VIG 0 when direct scanout starts (sheng: 0xb8000000/0x2fa0; Elden: 0xfc800000/0x1dc0).
    uint32_t kBootIova=0xb8000000U,kBootStride=0x2fa0;
    bool boardDpu=false;
    uint32_t dpuMap(unsigned slot,const uint64_t *pages,unsigned count) {
        return boardDpu?elden_dpu_map(slot,pages,count):native_ufs_dpu_map(slot,pages,count);
    }
    void startDirect() {
        unsigned mode=0,canvas=1,p3_10=0,qseed=0;
        PE_parse_boot_argn("dpu-scanout",&mode,sizeof(mode));
        PE_parse_boot_argn("elden-canvas",&canvas,sizeof(canvas));
        PE_parse_boot_argn("elden-scanout-10bit",&p3_10,sizeof(p3_10));
        PE_parse_boot_argn("dpu-qseed",&qseed,sizeof(qseed));
        const unsigned flipMode=dflipConfig();
        native_legacy_dflip[0]=flipMode;
        if(flipMode) {
            // Direct Flip starts at the first kick after the copy client engaged flip mode (dflipActivate): at start() the GOP
            // publication is not complete and the reserved slots do not qualify yet (Root-412: reserved=0).
            if(!primary)return;
            dflipMode=flipMode;dflipArmed=true;
            IOLog("ELDEN-DFLIP: armed mode=%u\n",flipMode);
            return;
        }
        if(mode<2 || !primary || p3_10!=0 || (canvas!=0 && qseed==0))return;
        boardDpu=&elden_dpu_enable && &elden_dpu_map && (elden_dpu_enable()>>31);
        if(!boardDpu && (!&native_ufs_dpu_map || !&native_ufs_dpu_state || !(native_ufs_dpu_state>>31)))return;
        IODeviceMemory *memory=IODeviceMemory::withRange(0xae01000,0x8f000);
        mdpMap=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(memory)memory->release();
        directPages=static_cast<uint64_t *>(IOMallocData(16384*sizeof(uint64_t)));
        IOWorkLoop *loop=getWorkLoop();
        latchTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::latchFired):nullptr;
        fenceTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::fenceFired):nullptr;
        if(!mdpMap || !directPages || !latchTimer || !fenceTimer || loop->addEventSource(fenceTimer)!=kIOReturnSuccess || loop->addEventSource(latchTimer)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(mdpMap);OSSafeReleaseNULL(latchTimer);OSSafeReleaseNULL(fenceTimer);
            if(directPages){IOFreeData(directPages,16384*sizeof(uint64_t));directPages=nullptr;}
            return;
        }
        mdp=reinterpret_cast<volatile uint32_t *>(mdpMap->getVirtualAddress());
        kBootIova=mdp[(kVig[0]+0x14)/4];kBootStride=mdp[(kVig[0]+0x24)/4]&0xffff;
        IOLog("NativeLegacyDisplay: direct scanout on (%s window), boot scanout %#x stride %#x\n",boardDpu?"board":"ufs",kBootIova,kBootStride);
        directOn=true;__atomic_store_n(&gDirectDisplay,this,__ATOMIC_RELEASE);
        attachFenceIrq(loop);
    }
    // Fails closed: every refusal leaves the display SMMU and the pipes untouched, so the bonded copy path runs as without the knob.
    void dflipActivate() {
        dflipArmed=false;
        uint64_t reserved[3]={};
        const unsigned count=elden_scanout_buffer_layout(reserved,3);
        if(count<2 || !&elden_dpu_enable || !&elden_dpu_map) {
            IOLog("ELDEN-DFLIP: off mode=%u reserved=%u board=%u (copy path kept)\n",dflipMode,count,unsigned(&elden_dpu_enable!=nullptr));
            return;
        }
        IOWorkLoop *loop=getWorkLoop();
        IODeviceMemory *memory=IODeviceMemory::withRange(0xae01000,0x8f000);
        mdpMap=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        OSSafeReleaseNULL(memory);
        directPages=static_cast<uint64_t *>(IOMallocData(16384*sizeof(uint64_t)));
        latchTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::latchFired):nullptr;
        fenceTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::fenceFired):nullptr;
        bool latchAdded=false,fenceAdded=false;
        if(loop && latchTimer)latchAdded=loop->addEventSource(latchTimer)==kIOReturnSuccess;
        if(loop && fenceTimer)fenceAdded=loop->addEventSource(fenceTimer)==kIOReturnSuccess;
        uint32_t smmu=0;
        if(mdpMap && directPages && latchAdded && fenceAdded)smmu=elden_dpu_enable();   // last: it is the only step that changes hardware
        if(!(smmu>>31)) {
            IOLog("ELDEN-DFLIP: off mode=%u setup map=%u pages=%u timers=%u/%u smmu=%#x (copy path kept)\n",dflipMode,unsigned(mdpMap!=nullptr),
                  unsigned(directPages!=nullptr),unsigned(latchAdded),unsigned(fenceAdded),smmu);
            if(latchAdded)loop->removeEventSource(latchTimer);
            if(fenceAdded)loop->removeEventSource(fenceTimer);
            OSSafeReleaseNULL(mdpMap);OSSafeReleaseNULL(latchTimer);OSSafeReleaseNULL(fenceTimer);
            if(directPages){IOFreeData(directPages,16384*sizeof(uint64_t));directPages=nullptr;}
            return;
        }
        boardDpu=true;
        mdp=reinterpret_cast<volatile uint32_t *>(mdpMap->getVirtualAddress());
        kBootIova=mdp[(kVig[0]+0x14)/4];kBootStride=mdp[(kVig[0]+0x24)/4]&0xffff;
        IOLog("NativeLegacyDisplay: direct scanout on (board window), boot scanout %#x stride %#x\n",kBootIova,kBootStride);
        directOn=true;__atomic_store_n(&gDirectDisplay,this,__ATOMIC_RELEASE);
        attachFenceIrq(loop);
        dflipStart(dflipMode,reserved,count);
    }
    // The diagnostic screenshot reads the boot memory, which the display no longer scans: draw the surface on screen into it (rows of the
    // visible width) so the picture shows what the panel shows.
    friend void elden_dpu_qseed_cmd(const char *arg);
    bool dpuAvrActive,dpuAvrAuto,dpuAvrInited,dpuAvrPrimed,dpuAvrIdleArmed,dpuAvrWant60;
    uint32_t dpuAvrTouchSeen,dpuAvrDrops,dpuAvrWakes,dpuAvrSlowStreak,dpuAvrPrimeFrame,dpuAvrActiveFlag;
    uint64_t dpuAvrLastActUs,dpuAvrLastFlipUs,dpuAvrLastTouchUs,dpuAvrLastChangeUs;
    __attribute__((noinline,minsize)) void dpuAvrPrime() {
        if(!directOn || !mdp || __atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE) ||
           __atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE) || !(mdp[0x35000/4]&1u))return;
        if(mdp[kCtlFlush/4]&((1u<<31)|0x3u))return;
        if((mdp[0x350b0/4]&0xffffu)>=2800u)return;
        if(dispDsi0 && dispDsi1){dispDsi0[4]|=1u<<29;dispDsi1[4]|=1u<<29;}
        mdp[(0x3527cu)/4]=2883200u;mdp[(0x3627cu)/4]=2883200u;
        mdp[(0x35274u)/4]=0u;mdp[(0x36274u)/4]=0u;
        mdp[(0x35270u)/4]=0u;mdp[(0x36270u)/4]=0u;
        __asm__ volatile("dsb sy" ::: "memory");
        mdp[0x15110u/4]=6u;mdp[kCtlFlush/4]=1u<<31;
        __asm__ volatile("dsb sy" ::: "memory");
        dpuAvrPrimeFrame=__atomic_load_n(&hwVsyncFrame,__ATOMIC_ACQUIRE);
        dpuAvrPrimed=true;
    }
    __attribute__((noinline,minsize)) void dpuAvrApply(bool to60,bool forceNow=false) {
        if(!directOn || !mdp || __atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE) ||
           __atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE) || !(mdp[0x35000/4]&1u))return;
        const uint64_t now=nowUs();
        if(!forceNow) {
            /* Serialize CTL_FLUSH: never overlap a pending VIG or AVR flush, enforce 150 ms dwell,
             * and only commit during safe active scanlines (<2800) well ahead of VFP/VSync. */
            if(mdp[kCtlFlush/4]&((1u<<31)|0x3u))return;
            if(dpuAvrLastChangeUs && now>=dpuAvrLastChangeUs && (now-dpuAvrLastChangeUs)<150000ull)return;
            if((mdp[0x350b0/4]&0xffffu)>=2800u)return;
        }
        if(to60) {
            /* Pre-latch AVR_TOTAL=2883200 on an earlier frame with AVR_CONTROL=0 so the hardware never
             * enables AVR against a stale/reset 0 total (which wraps 2^32 pixel clocks = 24.83s). */
            if(!dpuAvrPrimed || mdp[(0x3527cu)/4]!=2883200u || mdp[(0x3627cu)/4]!=2883200u) {
                dpuAvrPrime();
                return;
            }
            if(__atomic_load_n(&hwVsyncFrame,__ATOMIC_ACQUIRE)==dpuAvrPrimeFrame)return;
        }
        const uint32_t en=to60?1u:0u;
        mdp[(0x35270u)/4]=en;mdp[(0x36270u)/4]=en;
        __asm__ volatile("dsb sy" ::: "memory");
        mdp[0x15110u/4]=6u;mdp[kCtlFlush/4]=1u<<31;
        __asm__ volatile("dsb sy" ::: "memory");
        if(to60 && !dpuAvrActive)++dpuAvrDrops;
        else if(!to60 && dpuAvrActive)++dpuAvrWakes;
        if(dpuAvrActive!=to60 && &elden_rot_diag_enabled && elden_rot_diag_enabled()) {
            IOLog("ELDEN-ROT-DISP: t=%llu avr=%u->%u slow=%u\n",
                  (unsigned long long)now, dpuAvrActive?1u:0u, to60?1u:0u, dpuAvrSlowStreak);
        }
        dpuAvrActive=to60;
        __atomic_store_n(&dpuAvrActiveFlag,to60?1u:0u,__ATOMIC_RELEASE);
        dpuAvrLastChangeUs=now;
    }
    __attribute__((noinline,minsize)) void dpuAvrNoteActivity() {
        const uint64_t now=nowUs();
        const uint32_t t=pagani_input_touch_events;
        if(t!=dpuAvrTouchSeen){dpuAvrTouchSeen=t;dpuAvrLastTouchUs=now;dpuAvrSlowStreak=0;dpuAvrIdleArmed=false;}
        const uint64_t dt=(dpuAvrLastFlipUs && now>=dpuAvrLastFlipUs)?(now-dpuAvrLastFlipUs):0ull;
        __atomic_store_n(&dpuAvrLastFlipUs,now,__ATOMIC_RELEASE);
        const bool touchRecent=(dpuAvrLastTouchUs && now>=dpuAvrLastTouchUs && (now-dpuAvrLastTouchUs)<1500000ull);
        /* Publish AVR intent only (zero CTL_FLUSH inside flip()): dpuAvrTick() on VSync workloop commits safely. */
        const bool burstFromIdle=dpuAvrIdleArmed && dt>0ull && dt<=45000ull;
        if(dt>=250000ull)dpuAvrIdleArmed=true;
        else if(burstFromIdle)dpuAvrIdleArmed=false;
        const bool steady60Video=!touchRecent && dt>=15000ull && dt<=18500ull;
        const bool uiAnimFrame=dt>0ull && dt<55000ull && !steady60Video;
        if(touchRecent || burstFromIdle || (dt>0ull && dt<13500ull)) {
            dpuAvrSlowStreak=0;
            dpuAvrLastActUs=now;
            dpuAvrWant60=false;
        } else if(uiAnimFrame) {
            dpuAvrSlowStreak=0;
            dpuAvrLastActUs=now;
            if(dt<=45000ull)dpuAvrWant60=false;
        } else if(steady60Video) {
            if(dpuAvrSlowStreak<64u)++dpuAvrSlowStreak;
            if(dpuAvrSlowStreak<30u)dpuAvrLastActUs=now;
        } else {
            if(dpuAvrSlowStreak<64u)++dpuAvrSlowStreak;
        }
    }
    __attribute__((noinline,minsize)) void dpuAvrTick() {
        if(!directOn || !mdp)return;
        const uint64_t now=nowUs();
        if(!dpuAvrInited) {
            dpuAvrInited=true;unsigned en=0;PE_parse_boot_argn("dpu-avr",&en,sizeof(en));
            dpuAvrAuto=en!=0;dpuAvrLastActUs=now+2000000ull;dpuAvrLastTouchUs=now;dpuAvrTouchSeen=pagani_input_touch_events;
            if(dpuAvrAuto)dpuAvrPrime();
            return;
        }
        if(!dpuAvrAuto)return;
        if(!dpuAvrPrimed){dpuAvrPrime();return;}
        const uint32_t t=pagani_input_touch_events;
        if(t!=dpuAvrTouchSeen){dpuAvrTouchSeen=t;dpuAvrLastTouchUs=now;dpuAvrLastActUs=now;dpuAvrSlowStreak=0;dpuAvrWant60=false;}
        if(dpuAvrActive && !dpuAvrWant60) {
            if(!latchRequest && !__atomic_load_n(&dfAwait,__ATOMIC_ACQUIRE))dpuAvrApply(false);
            return;
        }
        const bool touchQuiet=!dpuAvrLastTouchUs || (now>=dpuAvrLastTouchUs && (now-dpuAvrLastTouchUs)>=1500000ull);
        const bool staticIdle=dpuAvrLastActUs && now>=dpuAvrLastActUs && (now-dpuAvrLastActUs)>=500000ull;
        if(!dpuAvrActive && touchQuiet && (staticIdle || dpuAvrSlowStreak>=30u) &&
           !latchRequest && !__atomic_load_n(&dfAwait,__ATOMIC_ACQUIRE)) {
            dpuAvrWant60=true;
            dpuAvrApply(true);
        }
    }
    __attribute__((noinline,minsize)) void dpuAvrCmd(const char *arg) {
        if(!directOn || !mdp)return;
        const bool awake=!__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE) && (mdp[0x35000/4]&1u);
        if(arg && !strcmp(arg,"auto")){dpuAvrInited=true;dpuAvrAuto=true;dpuAvrLastActUs=nowUs();dpuAvrTouchSeen=pagani_input_touch_events;if(awake && !dpuAvrPrimed)dpuAvrPrime();}
        else if(arg && !strcmp(arg,"off")){dpuAvrInited=true;dpuAvrAuto=false;dpuAvrWant60=false;if(awake && dpuAvrActive){dpuAvrApply(false,true);IOSleep(30);}}
        else if(awake && arg && (!strcmp(arg,"60") || !strcmp(arg,"120"))){
            dpuAvrInited=true;dpuAvrAuto=false;
            if(arg[0]=='6' && !dpuAvrPrimed){dpuAvrPrime();IOSleep(20);}
            dpuAvrWant60=(arg[0]=='6');
            dpuAvrApply(arg[0]=='6',true);IOSleep(40);
        }
        IOLog("ELDEN-DPU-AVR: %s aw=%u auto=%u act=%u d=%u w=%u ctl=%#x/%#x vtot=%u vsync=%u ur=%u\n",
              (arg&&arg[0])?arg:"st",unsigned(awake),unsigned(dpuAvrAuto),unsigned(dpuAvrActive),
              dpuAvrDrops,dpuAvrWakes,mdp[0x35270u/4],mdp[0x36270u/4],mdp[0x3527cu/4],
              __atomic_load_n(&hwVsyncDtLast,__ATOMIC_RELAXED),__atomic_load_n(&hwUnderruns,__ATOMIC_RELAXED));
    }
    __attribute__((noinline,minsize)) void dpuQseedCmd(const char *arg) {
        if(arg && !strncmp(arg,"avr",3) && (arg[3]==0 || arg[3]==' ')) {
            dpuAvrCmd(arg[3]?arg+4:"status");
            return;
        }
        if(!directOn || !mdp) {
            IOLog("ELDEN-DPU-QSEED-CMD: direct-flip inactive\n");
            return;
        }
        const bool awake=(__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE)==0u && (mdp[(0x35000+0x00)/4]&1u)!=0u);
        uint32_t reqMode=__atomic_load_n(&gEldenDirectQseedMode,__ATOMIC_ACQUIRE);
        bool applied=false;
        if(arg && arg[0]>='0' && arg[0]<='3' && (arg[1]==0 || arg[1]==' ')) {
            reqMode=uint32_t(arg[0]-'0');
            __atomic_store_n(&gEldenDirectQseedMode,reqMode,__ATOMIC_RELEASE);
            if(awake && directActiveW && directActiveH) {
                for(unsigned w=0;w<25u && (mdp[kCtlFlush/4]&0x3u);++w)IOSleep(1);
                const uint32_t activeUnpack=directActiveUnpack?directActiveUnpack:0x03020001u;
                programDirectPipe(0,directActiveW,directActiveH,directActiveFmt,activeUnpack,reqMode);
                programDirectPipe(1,directActiveW,directActiveH,directActiveFmt,activeUnpack,reqMode);
                directActiveQm=reqMode;
                __asm__ volatile("dsb sy" ::: "memory");
                mdp[kCtlFlush/4]=0x3u;
                __asm__ volatile("dsb sy" ::: "memory");
                applied=true;
                for(unsigned w=0;w<25u && (mdp[kCtlFlush/4]&0x3u);++w)IOSleep(1);
                IOSleep(12);
            }
        }
        uint32_t lmSig[2]={0,0};
        unsigned lmRdy[2]={0,0};
        if(awake) {
            constexpr uint32_t kLm0=0x44000u,kLm1=0x45000u;
            mdp[(kLm0+0x310u)/4]=0x400u;
            mdp[(kLm1+0x310u)/4]=0x400u;
            __asm__ volatile("dsb sy" ::: "memory");
            IODelay(10);
            mdp[(kLm0+0x310u)/4]=0x80000101u;
            mdp[(kLm1+0x310u)/4]=0x80000101u;
            __asm__ volatile("dsb sy" ::: "memory");
            for(unsigned t=0;t<250u;++t) {
                lmRdy[0]=(mdp[(kLm0+0x310u)/4]&0x200u)?1u:0u;
                lmRdy[1]=(mdp[(kLm1+0x310u)/4]&0x200u)?1u:0u;
                if(lmRdy[0] && lmRdy[1])break;
                IODelay(100);
            }
            lmSig[0]=mdp[(kLm0+0x314u)/4];
            lmSig[1]=mdp[(kLm1+0x314u)/4];
            mdp[(kLm0+0x310u)/4]=0u;
            mdp[(kLm1+0x310u)/4]=0u;
        }
        const uint32_t v0=kVig[0],v1=kVig[1];
        IOLog("ELDEN-DPU-QSEED-CMD: mode=%u applied=%u awake=%u ver=%#x/%#x active=%ux%u "
              "v0(op=%#x pre=%#x ph=%#x pe=%#x req=%#x dw=%#x) "
              "v1(op=%#x pre=%#x ph=%#x pe=%#x req=%#x dw=%#x) "
              "lm=%08x/%08x rdy=%u/%u eq=%u\n",
              reqMode,unsigned(applied),unsigned(awake),mdp[(v0+0xa00)/4],mdp[(v1+0xa00)/4],
              directActiveW,directActiveH,
              mdp[(v0+0xa04)/4],mdp[(v0+0xa20)/4],mdp[(v0+0xa90)/4],mdp[(v0+0x100)/4],mdp[(v0+0xa40)/4],mdp[(v0+0xa60)/4],
              mdp[(v1+0xa04)/4],mdp[(v1+0xa20)/4],mdp[(v1+0xa90)/4],mdp[(v1+0x100)/4],mdp[(v1+0xa40)/4],mdp[(v1+0xa60)/4],
              lmSig[0],lmSig[1],lmRdy[0],lmRdy[1],unsigned(lmRdy[0] && lmRdy[1] && lmSig[0]==lmSig[1]));
    }
    friend void native_legacy_direct_snapshot(void);
    void snapshot() {
        // Direct Flip: the boot memory is reserved slot 0, a scanout target of its own.
        if(!directOn || dflipOn || directBoot || shownSlot<0 || shownSlot>=int(kDirectSlots) || !bootMapping || !shownStride)return;
        IOMemoryDescriptor *source=directSlots[shownSlot].memory;
        PE_Video video={};uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        if(!source || PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() || video.v_width!=width || video.v_height!=height)return;
        uint8_t *out=reinterpret_cast<uint8_t *>(bootMapping->getVirtualAddress());
        for(uint32_t y=0;y<height && uint64_t(y+1)*video.v_rowBytes<=bootMapping->getLength();++y)
            if(source->readBytes(uint64_t(y)*shownStride,out+uint64_t(y)*video.v_rowBytes,uint64_t(width)*4)!=uint64_t(width)*4)return;
    }
    struct CaptureReq { unsigned div; uint16_t *out; uint32_t maxPixels; uint32_t ow,oh,w,h; int rc; };
    int captureRgb565Gated(CaptureReq *req) {
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        if(!width || !height || width>8192 || height>8192)return -2;
        const unsigned div=req->div<2?2:(req->div>8?8:req->div);
        const uint32_t ow=width/div,oh=height/div;
        if(!ow || !oh || uint64_t(ow)*oh>req->maxPixels)return -3;
        req->ow=ow;req->oh=oh;req->w=width;req->h=height;
        const bool dispAsleep=(__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE)!=0u)||(__atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE)!=0u);
        const uint32_t activeFmt=dispAsleep?(directActiveFmt?directActiveFmt:(dflipCopyFmt?dflipCopyFmt:0x237ffu)):
            (mdp?mdp[(kVig[0]+0x30)/4]:elden_scanout_active_format());
        const bool is10=(activeFmt==0x276ffu);
        auto pack565=[is10](uint32_t px)->uint16_t {
            if(is10) {
                const uint32_t r=(px>>20)&0x3ffu,g=(px>>10)&0x3ffu,b=px&0x3ffu;
                return uint16_t(((r>>5)<<11)|((g>>4)<<5)|(b>>5));
            }
            const uint32_t b=px&0xffu,g=(px>>8)&0xffu,r=(px>>16)&0xffu;
            return uint16_t(((r&0xf8u)<<8)|((g&0xfcu)<<3)|(b>>3));
        };
        if(dflipOn && !directBoot && shownSlot>=int(kDirectSlots) && unsigned(shownSlot)-kDirectSlots<dflipReservedCount) {
            // A reserved slot on the pipes (the copy fallback): read it as the copy client wrote it.
            const uint32_t sw=dflipCopyW,sh=dflipCopyH,sow=sw/div,soh=sh/div;
            if(!sow || !soh || uint64_t(sow)*soh>req->maxPixels)return -3;
            req->ow=sow;req->oh=soh;req->w=sw;req->h=sh;
            IODeviceMemory *device=IODeviceMemory::withRange(dflipReservedPa[unsigned(shownSlot)-kDirectSlots],uint64_t(dflipCopyStride)*sh);
            IOMemoryMap *slotMap=device?device->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
            OSSafeReleaseNULL(device);
            if(!slotMap || !slotMap->getVirtualAddress()){OSSafeReleaseNULL(slotMap);return -7;}
            const uint8_t *base=reinterpret_cast<const uint8_t *>(slotMap->getVirtualAddress());
            for(uint32_t y=0;y<soh;++y) {
                const uint32_t *row=reinterpret_cast<const uint32_t *>(base+uint64_t(y*div)*dflipCopyStride);
                uint16_t *dst=req->out+uint64_t(y)*sow;
                for(uint32_t x=0;x<sow;++x)dst[x]=pack565(row[x*div]);
            }
            OSSafeReleaseNULL(slotMap);
            return 0;
        }
        if(directOn && !directBoot && shownSlot>=0 && shownSlot<int(kDirectSlots) && directSlots[shownSlot].memory) {
            const bool fp16=(activeFmt==0x336ffu);
            const uint32_t bpp=fp16?8u:4u;
            const uint32_t sw=directSlots[shownSlot].width?directSlots[shownSlot].width:width;
            const uint32_t sh=directSlots[shownSlot].height?directSlots[shownSlot].height:height;
            const uint32_t sow=sw/div,soh=sh/div;
            if(!sow || !soh || uint64_t(sow)*soh>req->maxPixels || shownStride<uint64_t(sw)*bpp)return -3;
            req->ow=sow;req->oh=soh;req->w=sw;req->h=sh;
            IOMemoryDescriptor *source=directSlots[shownSlot].memory;
            const uint64_t rowBytes=uint64_t(sw)*bpp;
            const uint8_t *table=fp16?halfTable():nullptr;
            if(fp16 && !table)return -4;
            uint32_t *row=static_cast<uint32_t *>(IOMallocData(rowBytes));
            if(!row)return -4;
            int rc=0;
            for(uint32_t y=0;y<soh;++y) {
                const uint64_t off=uint64_t(y*div)*shownStride;
                if(off+rowBytes>source->getLength()){rc=-5;break;}
                source->performOperation(kIOMemoryIncoherentIOFlush,off,rowBytes);
                if(source->readBytes(off,row,rowBytes)!=rowBytes){rc=-6;break;}
                uint16_t *dst=req->out+uint64_t(y)*sow;
                if(fp16) {
                    const uint64_t *px=reinterpret_cast<const uint64_t *>(row);
                    for(uint32_t x=0;x<sow;++x) {
                        const uint64_t p=px[x*div];
                        const uint32_t r=uint32_t(p)&0xffff,g=uint32_t(p>>16)&0xffff,b=uint32_t(p>>32)&0xffff;
                        const uint32_t rv=(r&0x8000)?0:table[r],gv=(g&0x8000)?0:table[g],bv=(b&0x8000)?0:table[b];
                        dst[x]=uint16_t(((rv&0xf8u)<<8)|((gv&0xfcu)<<3)|(bv>>3));
                    }
                } else for(uint32_t x=0;x<sow;++x)dst[x]=pack565(row[x*div]);
            }
            IOFreeData(row,rowBytes);
            return rc;
        }
        if(flipQueue) {
            IOMemoryMap *slotMap=elden_scanout_map_slot(flipQueue->front());
            if(slotMap && slotMap->getVirtualAddress()) {
                uint32_t sw=width,sh=height,sstride=width*4u;
                elden_scanout_active_geometry(&sw,&sh,&sstride);
                if(!sw || !sh || sstride<sw*4u){sw=width;sh=height;sstride=width*4u;}
                const uint32_t sow=sw/div,soh=sh/div;
                if(!sow || !soh || uint64_t(sow)*soh>req->maxPixels){OSSafeReleaseNULL(slotMap);return -3;}
                req->ow=sow;req->oh=soh;req->w=sw;req->h=sh;
                const uint64_t stride=sstride;
                const uint8_t *base=reinterpret_cast<const uint8_t *>(slotMap->getVirtualAddress());
                const uint64_t len=slotMap->getLength();
                int rc=0;
                for(uint32_t y=0;y<soh;++y) {
                    const uint64_t off=uint64_t(y*div)*stride;
                    if(off+uint64_t(sw)*4>len){rc=-7;break;}
                    const uint32_t *row=reinterpret_cast<const uint32_t *>(base+off);
                    uint16_t *dst=req->out+uint64_t(y)*sow;
                    for(uint32_t x=0;x<sow;++x)dst[x]=pack565(row[x*div]);
                }
                OSSafeReleaseNULL(slotMap);
                return rc;
            }
            OSSafeReleaseNULL(slotMap);
        }
        if(bootMapping) {
            PE_Video video={};
            const uint64_t stride=(!PE_current_console(&video) && video.v_rowBytes>=uint64_t(width)*4)?video.v_rowBytes:uint64_t(width)*4;
            const uint8_t *base=reinterpret_cast<const uint8_t *>(bootMapping->getVirtualAddress());
            const uint64_t len=bootMapping->getLength();
            for(uint32_t y=0;y<oh;++y) {
                const uint64_t off=uint64_t(y*div)*stride;
                if(off+uint64_t(width)*4>len)return -7;
                const uint32_t *row=reinterpret_cast<const uint32_t *>(base+off);
                uint16_t *dst=req->out+uint64_t(y)*ow;
                for(uint32_t x=0;x<ow;++x)dst[x]=pack565(row[x*div]);
            }
            return 0;
        }
        return -8;
    }
    public:
    int captureRgb565(unsigned div,uint16_t *out,uint32_t maxPixels,uint32_t *outW,uint32_t *outH,uint32_t *origW,uint32_t *origH) {
        if(!out || !maxPixels)return -1;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return -9;
        CaptureReq req={div,out,maxPixels,0,0,0,0,-10};
        auto action=[](OSObject *owner,void *a0,void *,void *,void *)->IOReturn {
            auto *self=static_cast<NativeLegacyDisplay *>(owner);
            auto *r=static_cast<CaptureReq *>(a0);
            r->rc=self->captureRgb565Gated(r);
            return kIOReturnSuccess;
        };
        if(loop->runAction(action,this,&req)!=kIOReturnSuccess)return -11;
        if(outW)*outW=req.ow;
        if(outH)*outH=req.oh;
        if(origW)*origW=req.w;
        if(origH)*origH=req.h;
        return req.rc;
    }
    protected:
    struct CaptureBgraSnap {
        unsigned div;
        uint64_t dstCap;
        uint32_t ow,oh,w,h,fmt,kind;
        uint64_t stride,srcPa,srcLen;
        IOMemoryDescriptor *srcMem;
        OSObject *srcSurf;
        IOMemoryMap *srcMap;
        int rc;
    };
    int captureBgra8AcquireGated(CaptureBgraSnap *snap) {
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        if(!width || !height || width>8192 || height>8192)return -2;
        const unsigned div=snap->div<1?1:(snap->div>8?8:snap->div);
        snap->div=div;
        const bool dispAsleep=(__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE)!=0u)||(__atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE)!=0u);
        const uint32_t activeFmt=dispAsleep?(directActiveFmt?directActiveFmt:(dflipCopyFmt?dflipCopyFmt:0x237ffu)):
            (mdp?mdp[(kVig[0]+0x30)/4]:elden_scanout_active_format());
        snap->fmt=activeFmt;
        if(dflipOn && !directBoot && shownSlot>=int(kDirectSlots) && unsigned(shownSlot)-kDirectSlots<dflipReservedCount) {
            const uint32_t sw=dflipCopyW,sh=dflipCopyH,sow=sw/div,soh=sh/div;
            const uint64_t outRowBytes=uint64_t(sow)*4u;
            if(!sow || !soh || outRowBytes*soh>snap->dstCap)return -3;
            snap->ow=sow;snap->oh=soh;snap->w=sw;snap->h=sh;snap->kind=1u;
            snap->stride=dflipCopyStride;
            snap->srcPa=dflipReservedPa[unsigned(shownSlot)-kDirectSlots];
            snap->srcLen=uint64_t(dflipCopyStride)*sh;
            return 0;
        }
        if(directOn && !directBoot && shownSlot>=0 && shownSlot<int(kDirectSlots) && directSlots[shownSlot].memory) {
            const bool fp16=(activeFmt==0x336ffu);
            const uint32_t bpp=fp16?8u:4u;
            const uint32_t sw=directSlots[shownSlot].width?directSlots[shownSlot].width:width;
            const uint32_t sh=directSlots[shownSlot].height?directSlots[shownSlot].height:height;
            const uint64_t stride=directSlots[shownSlot].stride?directSlots[shownSlot].stride:shownStride;
            const uint32_t sow=sw/div,soh=sh/div;
            const uint64_t outRowBytes=uint64_t(sow)*4u;
            if(!sow || !soh || outRowBytes*soh>snap->dstCap || stride<uint64_t(sw)*bpp)return -3;
            IOMemoryDescriptor *source=directSlots[shownSlot].memory;
            const uint64_t rowBytes=uint64_t(sw)*bpp;
            const uint64_t totalSrc=uint64_t((soh-1)*div)*stride+rowBytes;
            if(totalSrc>source->getLength())return -5;
            if(source->prepare()!=kIOReturnSuccess)return -5;
            source->retain();
            OSObject *surf=directSlots[shownSlot].surface;
            if(surf)surf->retain();
            snap->ow=sow;snap->oh=soh;snap->w=sw;snap->h=sh;snap->kind=2u;
            snap->stride=stride;snap->srcLen=totalSrc;
            snap->srcMem=source;snap->srcSurf=surf;
            return 0;
        }
        if(flipQueue) {
            IOMemoryMap *slotMap=elden_scanout_map_slot(flipQueue->front());
            if(slotMap && slotMap->getVirtualAddress()) {
                uint32_t sw=width,sh=height,sstride=width*4u;
                elden_scanout_active_geometry(&sw,&sh,&sstride);
                if(!sw || !sh || sstride<sw*4u){sw=width;sh=height;sstride=width*4u;}
                const uint32_t sow=sw/div,soh=sh/div;
                const uint64_t outRowBytes=uint64_t(sow)*4u;
                if(!sow || !soh || outRowBytes*soh>snap->dstCap){OSSafeReleaseNULL(slotMap);return -3;}
                snap->ow=sow;snap->oh=soh;snap->w=sw;snap->h=sh;snap->kind=3u;
                snap->stride=sstride;snap->srcMap=slotMap;
                return 0;
            }
            OSSafeReleaseNULL(slotMap);
        }
        if(bootMapping) {
            const uint32_t ow=width/div,oh=height/div;
            const uint64_t outRowBytes=uint64_t(ow)*4u;
            if(!ow || !oh || outRowBytes*oh>snap->dstCap)return -3;
            PE_Video video={};
            const uint64_t stride=(!PE_current_console(&video) && video.v_rowBytes>=uint64_t(width)*4)?video.v_rowBytes:uint64_t(width)*4;
            bootMapping->retain();
            snap->ow=ow;snap->oh=oh;snap->w=width;snap->h=height;snap->kind=4u;
            snap->stride=stride;snap->srcMap=bootMapping;
            return 0;
        }
        return -8;
    }
    int captureBgra8Copy(CaptureBgraSnap *snap,IOMemoryDescriptor *dstMem) {
        const unsigned div=snap->div;
        const bool is10=(snap->fmt==0x276ffu);
        const bool fp16=(snap->fmt==0x336ffu);
        auto packBgra=[is10](uint32_t px)->uint32_t {
            if(is10) {
                const uint32_t r=((px>>20)&0x3ffu)>>2,g=((px>>10)&0x3ffu)>>2,b=(px&0x3ffu)>>2;
                return 0xff000000u|(r<<16)|(g<<8)|b;
            }
            return px|0xff000000u;
        };
        const uint64_t outRowBytes=uint64_t(snap->ow)*4u;
        uint32_t *outRow=static_cast<uint32_t *>(IOMallocData(outRowBytes));
        if(!outRow)return -4;
        int rc=0;
        if(snap->kind==1u) {
            IODeviceMemory *device=IODeviceMemory::withRange(snap->srcPa,snap->srcLen);
            IOMemoryMap *slotMap=device?device->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
            OSSafeReleaseNULL(device);
            if(!slotMap || !slotMap->getVirtualAddress()){OSSafeReleaseNULL(slotMap);IOFreeData(outRow,outRowBytes);return -7;}
            const uint8_t *base=reinterpret_cast<const uint8_t *>(slotMap->getVirtualAddress());
            for(uint32_t y=0;y<snap->oh;++y) {
                const uint32_t *row=reinterpret_cast<const uint32_t *>(base+uint64_t(y*div)*snap->stride);
                for(uint32_t x=0;x<snap->ow;++x)outRow[x]=packBgra(row[x*div]);
                if(dstMem->writeBytes(uint64_t(y)*outRowBytes,outRow,outRowBytes)!=outRowBytes){rc=-12;break;}
            }
            OSSafeReleaseNULL(slotMap);
        } else if(snap->kind==2u) {
            const uint32_t bpp=fp16?8u:4u;
            const uint64_t rowBytes=uint64_t(snap->w)*bpp;
            const uint8_t *table=fp16?halfTable():nullptr;
            if(fp16 && !table){IOFreeData(outRow,outRowBytes);return -4;}
            /* Single bulk cache invalidation + direct mapping outside Display IOWorkLoop gate:
             * eliminates 27-82 ms slow_latch stalls caused by holding runAction() across 1,520 row reads. */
            snap->srcMem->performOperation(kIOMemoryIncoherentIOFlush,0,snap->srcLen);
            IOMemoryMap *srcMap=snap->srcMem->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
            const uint8_t *mappedBase=(srcMap && srcMap->getVirtualAddress() && srcMap->getLength()>=snap->srcLen)
                ?reinterpret_cast<const uint8_t *>(srcMap->getVirtualAddress()):nullptr;
            uint32_t *rowBuf=mappedBase?nullptr:static_cast<uint32_t *>(IOMallocData(rowBytes));
            if(!mappedBase && !rowBuf){OSSafeReleaseNULL(srcMap);IOFreeData(outRow,outRowBytes);return -4;}
            for(uint32_t y=0;y<snap->oh;++y) {
                const uint64_t off=uint64_t(y*div)*snap->stride;
                const uint32_t *row=nullptr;
                if(mappedBase) {
                    row=reinterpret_cast<const uint32_t *>(mappedBase+off);
                } else {
                    if(snap->srcMem->readBytes(off,rowBuf,rowBytes)!=rowBytes){rc=-6;break;}
                    row=rowBuf;
                }
                if(fp16) {
                    const uint64_t *px=reinterpret_cast<const uint64_t *>(row);
                    for(uint32_t x=0;x<snap->ow;++x) {
                        const uint64_t p=px[x*div];
                        const uint32_t r=uint32_t(p)&0xffff,g=uint32_t(p>>16)&0xffff,b=uint32_t(p>>32)&0xffff;
                        const uint32_t rv=(r&0x8000)?0:table[r],gv=(g&0x8000)?0:table[g],bv=(b&0x8000)?0:table[b];
                        outRow[x]=0xff000000u|(rv<<16)|(gv<<8)|bv;
                    }
                } else {
                    for(uint32_t x=0;x<snap->ow;++x)outRow[x]=packBgra(row[x*div]);
                }
                if(dstMem->writeBytes(uint64_t(y)*outRowBytes,outRow,outRowBytes)!=outRowBytes){rc=-12;break;}
            }
            if(rowBuf)IOFreeData(rowBuf,rowBytes);
            OSSafeReleaseNULL(srcMap);
        } else if((snap->kind==3u || snap->kind==4u) && snap->srcMap && snap->srcMap->getVirtualAddress()) {
            const uint8_t *base=reinterpret_cast<const uint8_t *>(snap->srcMap->getVirtualAddress());
            const uint64_t len=snap->srcMap->getLength();
            for(uint32_t y=0;y<snap->oh;++y) {
                const uint64_t off=uint64_t(y*div)*snap->stride;
                if(off+uint64_t(snap->w)*4u>len){rc=-7;break;}
                const uint32_t *row=reinterpret_cast<const uint32_t *>(base+off);
                for(uint32_t x=0;x<snap->ow;++x)outRow[x]=packBgra(row[x*div]);
                if(dstMem->writeBytes(uint64_t(y)*outRowBytes,outRow,outRowBytes)!=outRowBytes){rc=-12;break;}
            }
        } else {
            rc=-8;
        }
        IOFreeData(outRow,outRowBytes);
        return rc;
    }
    public:
    int captureBgra8(unsigned div,IOMemoryDescriptor *dstMem,uint64_t dstCap,uint32_t *outW,uint32_t *outH,uint32_t *origW,uint32_t *origH,uint32_t *outFmt,uint32_t *outKind) {
        if(!dstMem || !dstCap)return -1;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return -9;
        CaptureBgraSnap snap={div,dstCap,0,0,0,0,0,0,0,0,0,nullptr,nullptr,nullptr,-10};
        auto action=[](OSObject *owner,void *a0,void *,void *,void *)->IOReturn {
            auto *self=static_cast<NativeLegacyDisplay *>(owner);
            auto *s=static_cast<CaptureBgraSnap *>(a0);
            s->rc=self->captureBgra8AcquireGated(s);
            return kIOReturnSuccess;
        };
        if(loop->runAction(action,this,&snap)!=kIOReturnSuccess)return -11;
        int rc=snap.rc;
        if(rc==0)rc=captureBgra8Copy(&snap,dstMem);
        if(snap.srcMem){snap.srcMem->complete();snap.srcMem->release();snap.srcMem=nullptr;}
        OSSafeReleaseNULL(snap.srcSurf);
        OSSafeReleaseNULL(snap.srcMap);
        if(outW)*outW=snap.ow;
        if(outH)*outH=snap.oh;
        if(origW)*origW=snap.w;
        if(origH)*origH=snap.h;
        if(outFmt)*outFmt=snap.fmt;
        if(outKind)*outKind=snap.kind;
        return rc;
    }
    protected:
    int tearCheck=-1;uint32_t tearFrames=0;
    uint64_t gpuDoneUs=0,pendArrival=0,pendGpu=0,pendFlip=0;
    bool tearOn() {
        if(tearCheck<0) {
            unsigned mode=0,v=0;PE_parse_boot_argn("dpu-scanout",&mode,sizeof(mode));v=mode==3;
            PE_parse_boot_argn("elden-tear-check",&v,sizeof(v));tearCheck=v?1:0;native_legacy_tear[6]=uint32_t(tearCheck);
        }
        return tearCheck;
    }
    uint32_t surfaceHash(unsigned k) {
        DirectSlot &s=directSlots[k];
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        if(s.width)width=s.width;
        if(s.height)height=s.height;
        if(!s.memory || !s.stride || !width || width>2048)return 0;
        uint32_t *row=static_cast<uint32_t *>(IOMallocData(size_t(width)*sizeof(uint32_t)));
        if(!row)return 0;
        const uint64_t start=mach_absolute_time();
        uint32_t h=2166136261u;
        bool ok=true;
        for(uint32_t y=32;y<height;y+=64) {
            const uint64_t offset=uint64_t(y)*s.stride;const uint64_t bytes=uint64_t(width)*4;
            if(offset+bytes>s.memory->getLength())break;
            s.memory->performOperation(kIOMemoryIncoherentIOFlush,offset,bytes);
            if(s.memory->readBytes(offset,row,bytes)!=bytes){ok=false;break;}
            for(uint32_t x=0;x<width;x+=4){h^=row[x];h*=16777619u;}
        }
        IOFreeData(row,size_t(width)*sizeof(uint32_t));
        if(!ok)return 0;
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-start,&ns);
        if(uint32_t(ns/1000)>native_legacy_tear[4])native_legacy_tear[4]=uint32_t(ns/1000);
        if(ns>=1000000)native_legacy_tear[8]=native_legacy_tear[8]+1;
        native_legacy_tear[0]=native_legacy_tear[0]+1;
        return h?h:1;
    }
    void tearEvent(unsigned type,unsigned k,uint32_t before,uint32_t after) {
        native_legacy_tear[type]=native_legacy_tear[type]+1;
        const uint32_t n=native_legacy_tear[7];
        if(n>=64 || type==1)return;
        uint32_t submitted=0,retired=0;if(&native_adreno_fences)(void)native_adreno_fences(&submitted,&retired);
        native_legacy_tear_ring[n][0]=nowUs();
        native_legacy_tear_ring[n][1]=uint64_t(type)<<56|uint64_t(k)<<48|tearFrames;
        native_legacy_tear_ring[n][2]=uint64_t(before)<<32|after;
        native_legacy_tear_ring[n][3]=uint64_t(submitted)<<32|retired;
        native_legacy_tear[7]=n+1;
    }
    void programDirectPipe(unsigned i,uint32_t srcW,uint32_t srcH,uint32_t fmt,uint32_t unpack=0x03020001u,uint32_t qm=0u) {
        const uint32_t vig=kVig[i];
        const uint32_t halfSrcW=srcW/2u;
        const uint32_t srcSize=(srcH<<16)|halfSrcW;
        const uint32_t dstSize=(3040u<<16)|952u;
        const bool isDx10=(fmt&(1u<<14))!=0u;
        const bool scaled=(srcW!=1904u || srcH!=3040u);
        const uint32_t csc=mdp[(vig+0x1a00)/4];
        if(csc&1u)mdp[(vig+0x1a00)/4]=csc&~1u;
        mdp[(vig+0x00)/4]=srcSize;
        mdp[(vig+0x08)/4]=i*halfSrcW;
        mdp[(vig+0x0c)/4]=dstSize;
        mdp[(vig+0x10)/4]=i*952u;
        mdp[(vig+0x30)/4]=fmt;
        mdp[(vig+0x34)/4]=unpack;
        mdp[(vig+0x38)/4]=0x80000000u;
        if(scaled) {
            // Dual-SSPP QSEED3LITE/QSEED4 (0x3004) scaler strictly obeying Qualcomm
            // _sde_plane_validate_scaler_v2: REQ_PIXELS == QSEED3_SRC_SIZE == src + ftch (rpt=0).
            // Mode 0: bilinear (0x80034001), VIG0 rightFtch=4.
            // Mode 1: 2D_4X4+dir_en (0x00004011, dir_w=0xff), VIG0 rightFtch=4.
            // Mode 2/3: 2D_4X4+dir_en + symmetric VIG1 leftFtch=4 (Cand A preload+4 vs Cand B phase_init=4<<15).
            // Mode 4/5: 2D_CIR (0x00014001) + symmetric VIG1 leftFtch=4 (Cand A vs Cand B).
            const bool symFtch=(qm>=2u && qm<=5u && halfSrcW>=8u);
            const uint32_t leftFtch=(i==1u && symFtch)?4u:0u;
            const uint32_t rightFtch=(i==0u && halfSrcW>=8u)?4u:0u;
            const uint32_t lrPe=(leftFtch<<8)|(rightFtch<<24);
            const uint32_t reqW=halfSrcW+leftFtch+rightFtch;
            const uint32_t reqSize=(srcH<<16)|reqW;
            mdp[(vig+0x100)/4]=lrPe;mdp[(vig+0x104)/4]=0u;mdp[(vig+0x108)/4]=reqSize;
            mdp[(vig+0x110)/4]=lrPe;mdp[(vig+0x114)/4]=0u;mdp[(vig+0x118)/4]=reqSize;
            mdp[(vig+0x120)/4]=lrPe;mdp[(vig+0x124)/4]=0u;mdp[(vig+0x128)/4]=reqSize;

            const uint32_t stepX=uint32_t(((uint64_t(1u<<21)*srcW+952u)/1904u)&0xffffffu);
            const uint32_t stepY=uint32_t(((uint64_t(1u<<21)*srcH+1520u)/3040u)&0xffffffu);
            const bool candB=(qm==3u || qm==5u);
            const uint32_t phaseInitH=(i==1u && symFtch && candB)?((leftFtch<<15)&0x1fffffu):0u;
            const uint32_t preloadH=(i==1u && symFtch && !candB)?(4u+leftFtch):4u;
            const uint32_t preloadVal=(2u<<24)|(preloadH<<16)|(2u<<8)|preloadH;
            mdp[(vig+0xa90)/4]=phaseInitH;mdp[(vig+0xa94)/4]=0u;
            mdp[(vig+0xa98)/4]=phaseInitH;mdp[(vig+0xa9c)/4]=0u;
            mdp[(vig+0xa10)/4]=stepX;mdp[(vig+0xa14)/4]=stepY;
            mdp[(vig+0xa18)/4]=stepX;mdp[(vig+0xa1c)/4]=stepY;
            mdp[(vig+0xa20)/4]=preloadVal;
            mdp[(vig+0xa40)/4]=reqSize;mdp[(vig+0xa44)/4]=reqSize;
            mdp[(vig+0xa48)/4]=dstSize;mdp[(vig+0xa4c)/4]=0u;
            uint32_t opMode;
            if(qm==1u || qm==2u || qm==3u) {
                mdp[(vig+0xa60)/4]=0xd9u; // SM8750 0x3004 factory-calibrated QSEED3L_DIR_FILTER_WEIGHT
                opMode=isDx10?0x00000011u:0x00004011u;
            } else {
                opMode=isDx10?0x80030001u:0x80034001u;
            }
            mdp[(vig+0xa04)/4]=opMode;
        } else {
            mdp[(vig+0x100)/4]=0u;mdp[(vig+0x104)/4]=0u;mdp[(vig+0x108)/4]=srcSize;
            mdp[(vig+0x110)/4]=0u;mdp[(vig+0x114)/4]=0u;mdp[(vig+0x118)/4]=srcSize;
            mdp[(vig+0x120)/4]=0u;mdp[(vig+0x124)/4]=0u;mdp[(vig+0x128)/4]=srcSize;
            mdp[(vig+0xa04)/4]=isDx10?0x00000000u:0x00004000u;
        }
    }
    void flip(uint32_t iova,uint32_t stride,uint32_t srcW=1904u,uint32_t srcH=3040u,uint32_t fmt=0x237ffu,uint32_t unpack=0x03020001u) {
        shownStride=stride;
        // directActiveUnpack 0 (never programmed) stands for the inherited BGRA pattern.
        const uint32_t activeUnpack=directActiveUnpack?directActiveUnpack:0x03020001u;
        const uint32_t curQm=__atomic_load_n(&gEldenDirectQseedMode,__ATOMIC_ACQUIRE);
        if(srcW!=directActiveW || srcH!=directActiveH || fmt!=directActiveFmt || unpack!=activeUnpack || curQm!=directActiveQm) {
            programDirectPipe(0,srcW,srcH,fmt,unpack,curQm);
            programDirectPipe(1,srcW,srcH,fmt,unpack,curQm);
            directActiveW=srcW;directActiveH=srcH;directActiveFmt=fmt;directActiveUnpack=unpack;directActiveQm=curQm;
            if(dflipOn)native_legacy_dflip[21]=native_legacy_dflip[21]+1;
        }
        for(uint32_t vig:kVig){mdp[(vig+0x14)/4]=iova;mdp[(vig+0x24)/4]=stride&0xffff;}
        __asm__ volatile("dsb sy" ::: "memory");
        mdp[kCtlFlush/4]=0x3;
        dpuAvrNoteActivity();
        __asm__ volatile("dsb sy" ::: "memory");
    }
    // The slot that holds this surface, mapping it into a free one (never the one on screen or the one waiting to latch) the first time.
    int directSlot(OSObject *surface,IOMemoryDescriptor *memory) {
        ++directClock;
        int pick=-1;
        for(unsigned k=0;k<kDirectSlots;++k)if(directSlots[k].surface==surface && directSlots[k].memory==memory){directSlots[k].used=directClock;return int(k);}
        for(unsigned k=0;k<kDirectSlots;++k) {
            if(int(k)==shownSlot || int(k)==pendingSlot || (dfReady.valid && dfReady.slot==int(k)))continue;
            if(pick<0 || !directSlots[k].surface || (directSlots[pick].surface && directSlots[k].used<directSlots[pick].used))pick=int(k);
        }
        if(pick<0)return -1;
        DirectSlot &slot=directSlots[pick];
        if(slot.surface) {
            slot.memory->complete();OSSafeReleaseNULL(slot.memory);OSSafeReleaseNULL(slot.surface);
            native_legacy_direct[6]=native_legacy_direct[6]+1;
        }
        const uint64_t maxDirectBytes=boardDpu?(64ull<<20):(32ull<<20);
        if(memory->getLength()>maxDirectBytes || memory->prepare()!=kIOReturnSuccess){native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        unsigned count=0;bool ok=true;
        for(IOByteCount offset=0;offset<memory->getLength() && ok;) {
            IOByteCount length=0;
            const addr64_t pa=memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!pa || (pa&0xfff) || !length){ok=false;break;}
            for(IOByteCount at=0;at<length && offset+at<memory->getLength();at+=4096)directPages[count++]=pa+at;
            offset+=length;
        }
        const uint32_t iova=ok?dpuMap(unsigned(pick),directPages,count):0;
        if(!iova){memory->complete();native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        surface->retain();memory->retain();
        slot={surface,memory,iova,directClock,directPages[0],0,0,0,false,0,0,0};native_legacy_tear[5]=native_legacy_tear[5]+1;
        dflipLeftValid[pick]=false;dfHashLeaveValid[pick]=false;dfHashFlipValid[pick]=false;
        native_legacy_direct[1]=native_legacy_direct[1]+1;
        IOLog("ELDEN-DIRECT-SLOT: slot=%d surface=%p iova=%#x pa=%#llx\n",pick,surface,iova,(unsigned long long)directPages[0]);
        return pick;
    }
    // A provider's failed query is not completion. Poll without blocking the display work loop;
    // a slow GPU leaves the previous frame on screen until completion or family cancellation.
    bool traceGpuComplete=false;
    bool gpuWrote(const OriginalLegacySwapRequest *request) {
        traceGpuComplete=false;
        lastGpuFenceWaitUs=0;
        if(fenceFor!=request) {
            fenceFor=request;fenceTarget=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;
        }
        uint32_t submitted=0,retired=0,detail[3]={0,0,4};
        // Preserve the CPU-only backend when no GPU fence interface is linked.
        if(!&native_adreno_fences_detail && !&native_adreno_fences) {
            gpuDoneUs=nowUs();
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),0,0,0,0,0,0,0,4);return true;
        }
        const bool known=&native_adreno_fences_detail?native_adreno_fences_detail(&submitted,&retired,detail):
            (&native_adreno_fences && native_adreno_fences(&submitted,&retired));
        uint32_t sfence=0;bool sdone=false,haveSurfaceFence=false;
        uint64_t pa0=0;
        if(request && &native_adreno_surface_write_fence_pa) {
            OSObject *surface=nullptr;
            memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
            IOMemoryDescriptor *memory=surface?native_legacy_surface_descriptor(surface):nullptr;
            for(const auto &wired:directSlots)if(wired.surface==surface && wired.memory==memory){pa0=wired.physical;break;}
            if(!pa0 && memory && memory->prepare()==kIOReturnSuccess) {
                IOByteCount segLen=0;pa0=memory->getPhysicalSegment(0,&segLen,kIOMemoryMapperNone);
                memory->complete();
            }
            if(pa0)haveSurfaceFence=native_adreno_surface_write_fence_pa(pa0,&sfence,&sdone);
        }
        if(haveSurfaceFence && (sfence&0x80000000u) && !sdone) {
            if(!fenceSince){fenceSince=mach_absolute_time();native_legacy_direct[9]=native_legacy_direct[9]+1;stat(6);note(2,-1,request);}
            uint64_t rb1Ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&rb1Ns);
            if(rb1Ns>=250000000ull && !fenceSlow) {
                gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),2,sfence,submitted,retired,rb1Ns,detail[0],detail[1],detail[2]);
                native_legacy_direct[12]=native_legacy_direct[12]+1;
                fenceSlow=true;
            }
            if(fenceIrqRegistered) {
                __atomic_store_n(&fenceTargetAtomic,sfence,__ATOMIC_RELAXED);
                __atomic_store_n(&fenceWaiting,2u,__ATOMIC_RELEASE);
                /* Re-check once after arming fenceWaiting=2 to close any lost-wakeup window with the GPU ISR. */
                uint32_t sf2=0;bool sd2=false;
                if(pa0 && native_adreno_surface_write_fence_pa(pa0,&sf2,&sd2) && (((sf2&0x80000000u)==0u) || sd2)) {
                    __atomic_store_n(&fenceWaiting,0u,__ATOMIC_RELEASE);
                    sfence=sf2;sdone=sd2;
                } else {
                    fenceTimer->setTimeoutUS(kFenceSafetyPollUs);
                    return false;
                }
            } else {
                fenceTimer->setTimeoutUS(kFencePollUs);
                return false;
            }
        }
        if(known && !fenceCaptured) {
            static int useValidatedFence=-1;
            if(useValidatedFence<0){unsigned v=1;PE_parse_boot_argn("vfence",&v,sizeof(v));useValidatedFence=v?1:0;}
            uint32_t vtarget=0;
            if(useValidatedFence && validatedFenceFor(request,&vtarget))fenceTarget=vtarget;
            else fenceTarget=submitted;
            if(haveSurfaceFence && sfence && !(sfence&0x80000000u) && !eldenDisplayFenceAtOrAfter(fenceTarget,sfence))
                fenceTarget=sfence;
            fenceCaptured=true;
            native_legacy_tear[10]=native_legacy_tear[10]+1;
            if(eldenDisplayFenceAtOrAfter(retired,fenceTarget))native_legacy_tear[9]=native_legacy_tear[9]+1;
        }
        auto completeWait=[&](uint32_t subNow,uint32_t retNow,const uint32_t detNow[3]) {
            __atomic_store_n(&fenceWaiting,0u,__ATOMIC_RELEASE);
            if(fenceTimer)fenceTimer->cancelTimeout();
            traceGpuComplete=true;gpuDoneUs=nowUs();lastGpuFenceWaitUs=0;
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),1,fenceTarget,subNow,retNow,0,detNow[0],detNow[1],detNow[2]);
            if(fenceSince) {
                note(3,-1,request);
                uint64_t waitNs=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&waitNs);
                const uint32_t us=uint32_t(waitNs/1000);
                lastGpuFenceWaitUs=us;
                native_legacy_direct[10]=native_legacy_direct[10]+us;
                if(us>native_legacy_direct[11])native_legacy_direct[11]=us;
                if(us>=8000)native_legacy_direct[13]=native_legacy_direct[13]+1;
                if(us>=4500 && &adreno830_dcvs_late_frame)adreno830_dcvs_late_frame(us);
            }
            fenceFor=nullptr;
        };
        if(known && eldenDisplayFenceAtOrAfter(retired,fenceTarget)) {
            completeWait(submitted,retired,detail);
            return true;
        }
        if(!fenceSince) {fenceSince=mach_absolute_time();native_legacy_direct[9]=native_legacy_direct[9]+1;stat(6);note(2,-1,request);}
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
        if(ns>=250000000ull && !fenceSlow) {
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),2,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
            native_legacy_direct[12]=native_legacy_direct[12]+1;
            fenceSlow=true;
        }
        gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),known?3:4,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
        if(known && fenceIrqRegistered) {
            __atomic_store_n(&fenceTargetAtomic,fenceTarget,__ATOMIC_RELAXED);
            __atomic_store_n(&fenceWaiting,1u,__ATOMIC_RELEASE);
            /* Re-read once after arming fenceWaiting to close any lost-wakeup window with the GPU ISR. */
            uint32_t s2=0,r2=0,d2[3]={0,0,4};
            const bool k2=&native_adreno_fences_detail?native_adreno_fences_detail(&s2,&r2,d2):
                (&native_adreno_fences && native_adreno_fences(&s2,&r2));
            if(k2 && eldenDisplayFenceAtOrAfter(r2,fenceTarget)) {
                completeWait(s2,r2,d2);
                return true;
            }
            fenceTimer->setTimeoutUS(kFenceSafetyPollUs);
        } else {
            fenceTimer->setTimeoutUS(kFencePollUs);
        }
        return false;
    }
    static void fenceFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->fenceTick();}
    // The fence poll timer for the bonded path's elden-copy-fence (the direct paths create theirs at activation).
    bool copyFenceTimer() {
        if(fenceTimer)return true;
        IOWorkLoop *loop=getWorkLoop();
        IOTimerEventSource *timer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::fenceFired):nullptr;
        if(!timer || loop->addEventSource(timer)!=kIOReturnSuccess){OSSafeReleaseNULL(timer);return false;}
        fenceTimer=timer;
        return true;
    }
    void fenceTick() {transferred=false;kickSwapQueue();}
    static void latchFired(OSObject *owner,IOTimerEventSource *) {
        auto *d=static_cast<NativeLegacyDisplay *>(owner);
        __atomic_fetch_add(&d->latchTimerPolls,1u,__ATOMIC_RELAXED);
        d->latchTick();
    }
    void latchTick() {
        if(__atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE)){if(latchTimer)latchTimer->cancelTimeout();return;}
        if(dflipOn){dflipLatchTick();return;}
        if(!latchRequest)return;
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-latchStart,&ns);
        gpuTraceEvent(GpuTraceDisplayLatch,0,traceId(latchRequest),mdp[kCtlFlush/4],ns,shownSlot,pendingSlot);
        if((mdp[kCtlFlush/4]&0x3) && ns<50000000ull){latchTimer->setTimeoutUS(latchPollIntervalUs(ns<8500000ull));return;}
        if(latchTimer)latchTimer->cancelTimeout();
        FrameInfoLatch timing{};
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
        timing.time=currentHardwareVsyncContTime(&timing.line);
#endif
        if(ns>=50000000ull)native_legacy_direct[3]=native_legacy_direct[3]+1;
        const uint32_t us=uint32_t(ns/1000);
        if(us>native_legacy_direct[4])native_legacy_direct[4]=us;
        native_legacy_direct[5]=native_legacy_direct[5]+us;
        if(tearOn()) {
            if(pendingSlot>=0) {
                DirectSlot &in=directSlots[pendingSlot];
                in.latchHash=surfaceHash(unsigned(pendingSlot));
                if(in.flipHash && in.latchHash && in.latchHash!=in.flipHash)tearEvent(2,unsigned(pendingSlot),in.flipHash,in.latchHash);
            }
            if(shownSlot>=0 && shownSlot!=pendingSlot) {
                DirectSlot &out=directSlots[shownSlot];
                out.leaveHash=surfaceHash(unsigned(shownSlot));out.leaveValid=out.leaveHash!=0;
                if(out.latchHash && out.leaveHash && out.leaveHash!=out.latchHash)tearEvent(3,unsigned(shownSlot),out.latchHash,out.leaveHash);
            }
        }
        shownSlot=pendingSlot;pendingSlot=-1;
        stat(10);note(5,shownSlot,latchRequest);
        if(native_legacy_swap_ring) {
            const uint32_t n=native_legacy_swap_count;volatile uint64_t *row=native_legacy_swap_ring[n&4095];
            row[0]=pendArrival;row[1]=pendGpu;row[2]=pendFlip;row[3]=nowUs();native_legacy_swap_count=n+1;
        }
        const OriginalLegacySwapRequest *request=latchRequest;latchRequest=nullptr;
        native_legacy_swap_stage(2);
        finishTransfer(request,true,timing);
    }
    // ---- Direct Flip (elden-direct-flip). Work loop only. One engine owns VIG0/VIG1 and CTL0 FLUSH. Rules:
    // a surface is flipped only after its validated GPU fence passed; a flip is one CTL0 FLUSH write after CTL_FLUSH and CTL_SW_RESET read
    // clear; a swap retires (the family then hands the surface before it back to the compositor) only after the pipes latched away from
    // that surface; a frame that cannot be fetched is copied by the GPU client into a reserved slot and flipped by the same engine.
    // Nothing here ever shows a different buffer than the one the swap names.
    struct DflipFrame {
        const OriginalLegacySwapRequest *request;
        int slot;
        uint32_t iova,stride,width,height,fmt,unpack,flipFrame;
        uint64_t arrival,gpuDone,stagedAt,flippedAt;
        uint32_t gpuFenceWaitUs,preKickWaitUs,queueWaitUs;
        bool valid,retired,direct,overdue;
    };
    struct DflipCopy {
        const OriginalLegacySwapRequest *request;
        IOMemoryDescriptor *memory;
        int slot;
        uint64_t ticket,offeredAt,arrival,stride;
        uint32_t width,height;
        bool valid,retired,ordered,half;
    };
    static constexpr unsigned kDflipReserved=3;
    static constexpr unsigned kDflipMaxSuperseded=8;
    static constexpr uint32_t kDflipFastGpuUs=4000u;
    static constexpr uint32_t kDflipQlockWaitUs=4000u;
    static constexpr uint32_t kDflipQlockDrainUs=3500u;
    static constexpr uint8_t  kDflipQlockStreakThreshold=2u;
    unsigned dflipMode,dflipReservedCount;
    bool dflipOn,dflipArmed,dflipFp16Off,dflipFp16Noted,dfAwait;
    uint64_t dflipReservedPa[kDflipReserved],dflipReservedUsed[kDflipReserved];
    bool dflipQuarantined[kDflipReserved];
    uint32_t dflipCopyW,dflipCopyH,dflipCopyStride,dflipCopyFmt;
    DflipFrame dfPending,dfReady;
    DflipCopy dfCopy;
    // Wave 3 qlock elimination: superseded unflipped direct requests are held here and retired in strict
    // FIFO order ONLY once the superseding frame latches on DPU (after prior shownSlot has left the pipes).
    const OriginalLegacySwapRequest *dfPendingSuperseded[kDflipMaxSuperseded];
    const OriginalLegacySwapRequest *dfReadySuperseded[kDflipMaxSuperseded];
    uint8_t dfPendingSupersededCount,dfReadySupersededCount,dfQlockStreak;
    uint64_t dfDrainDeadlineUs,dfSupersededTotal,dfQlockDrains;
    int dflipHeld;   // directSlots index + 1 of the surface the family holds (the last retired swap was a direct frame), 0: none
    uint64_t dflipTicket,dflipClock,dflipStallSince;
    uint32_t dflipFp16Base,dflipStallFrame,dflipOverdueLogged;
    uint32_t dflipLeftSubmitted[kDirectSlots];
    bool dflipLeftValid[kDirectSlots];
    // elden-dflip-check state per direct slot: the hashes when it was last flipped and when it last left the pipes.
    uint32_t dfHashFlip[kDirectSlots][2],dfHashLeave[kDirectSlots][2];
    uint64_t dfLeaveUs[kDirectSlots];
    bool dfHashLeaveValid[kDirectSlots],dfHashFlipValid[kDirectSlots];
    uint8_t dfSlotBpp[kDirectSlots];   // bytes per pixel of the slot's last flip (0: not hashed yet, read as 4)
    bool dflipHash(int k,uint32_t out[2]) {
        if(k<0 || k>=int(kDirectSlots))return false;
        DirectSlot &s=directSlots[k];
        const uint32_t bpp=dfSlotBpp[k]==8?8u:4u;
        if(!s.memory || !s.stride || !s.width || !s.height)return false;
        const uint64_t rowBytes=uint64_t(s.width)*bpp,words=rowBytes/4,half=words/2;
        uint32_t *row=static_cast<uint32_t *>(IOMallocData(size_t(rowBytes)));
        if(!row)return false;
        const uint64_t start=mach_absolute_time();
        uint32_t h[2]={2166136261u,2166136261u};
        bool ok=true;
        for(uint32_t y=16;y<s.height && ok;y+=32) {
            const uint64_t offset=uint64_t(y)*s.stride;
            if(offset+rowBytes>s.memory->getLength())break;
            s.memory->performOperation(kIOMemoryIncoherentIOFlush,offset,rowBytes);
            if(s.memory->readBytes(offset,row,rowBytes)!=rowBytes){ok=false;break;}
            for(uint64_t x=0;x<words;x+=4){const unsigned side=x>=half?1:0;h[side]^=row[x];h[side]*=16777619u;}
        }
        IOFreeData(row,size_t(rowBytes));
        if(!ok)return false;
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-start,&ns);
        native_legacy_dflip_check[0]=native_legacy_dflip_check[0]+1;
        if(uint32_t(ns/1000)>native_legacy_dflip_check[3])native_legacy_dflip_check[3]=uint32_t(ns/1000);
        out[0]=h[0];out[1]=h[1];
        return true;
    }
    // At a direct flip: was this surface left unchanged in a half since it left the pipes, while that half of the picture on the pipes
    // differs (the panel would step back to an older picture)?
    void dflipCheckFlip(int k,uint32_t fmt) {
        dfSlotBpp[k]=fmt==0x336ffu?8:4;
        uint32_t h[2];
        dfHashFlipValid[k]=dflipHash(k,h);
        if(!dfHashFlipValid[k])return;
        dfHashFlip[k][0]=h[0];dfHashFlip[k][1]=h[1];
        if(!dfHashLeaveValid[k])return;
        const bool same0=h[0]==dfHashLeave[k][0],same1=h[1]==dfHashLeave[k][1];
        if(same0 && same1)native_legacy_dflip_check[1]=native_legacy_dflip_check[1]+1;
        const int shown=shownSlot;
        if(shown<0 || shown>=int(kDirectSlots) || shown==k || !dfHashFlipValid[shown])return;
        const unsigned stale=(same0 && dfHashFlip[shown][0]!=h[0]?1u:0u)|(same1 && dfHashFlip[shown][1]!=h[1]?2u:0u);
        if(!stale)return;
        native_legacy_dflip_check[2]=native_legacy_dflip_check[2]+1;
        const uint32_t n=native_legacy_dflip_stale_count;
        if(n>=64)return;
        uint32_t submitted=0,retired=0;
        if(&native_adreno_fences)(void)native_adreno_fences(&submitted,&retired);
        const uint64_t now=nowUs();
        native_legacy_dflip_stale[n][0]=now;
        native_legacy_dflip_stale[n][1]=uint64_t(unsigned(k))|uint64_t(unsigned(shown))<<8|uint64_t(stale)<<16;
        native_legacy_dflip_stale[n][2]=uint64_t(h[0])<<32|h[1];
        native_legacy_dflip_stale[n][3]=uint64_t(uint32_t(now-dfLeaveUs[k]))<<32|uint32_t(submitted-dflipLeftSubmitted[k]);
        native_legacy_dflip_stale_count=n+1;
    }

    static void dfCount(unsigned i,uint32_t n=1) {native_legacy_dflip[i]=native_legacy_dflip[i]+n;}
    void dflipStart(unsigned mode,const uint64_t *reserved,unsigned count) {
        unsigned qmArg=2u;
        if(PE_parse_boot_argn("dpu-qseed",&qmArg,sizeof(qmArg)) && qmArg<=3u)
            __atomic_store_n(&gEldenDirectQseedMode,qmArg,__ATOMIC_RELEASE);
        dflipMode=mode;
        dflipReservedCount=count>kDflipReserved?kDflipReserved:count;
        for(unsigned i=0;i<dflipReservedCount;++i)dflipReservedPa[i]=reserved[i];
        uint32_t w=1904u,h=3040u,stride=0x1dc0u;
        const bool qseed=elden_scanout_qseed_geometry(&w,&h,&stride);
        unsigned p3_10=0;PE_parse_boot_argn("elden-scanout-10bit",&p3_10,sizeof(p3_10));
        dflipCopyW=w;dflipCopyH=h;dflipCopyStride=stride;
        dflipCopyFmt=p3_10?0x276ffu:(qseed?0x236ffu:0x237ffu);
        // The pipes still scan the boot memory, which is reserved slot 0 (the copy client's first target): it is on screen.
        for(unsigned i=0;i<dflipReservedCount;++i)
            if(dflipReservedPa[i]==uint64_t(kBootIova))shownSlot=int(kDirectSlots+i);
        dflipOn=true;
        IOLog("ELDEN-DFLIP: on mode=%u reserved=%u pa=%#llx/%#llx/%#llx copy=%ux%u stride=%u fmt=%#x shown=%d\n",mode,dflipReservedCount,
              (unsigned long long)dflipReservedPa[0],(unsigned long long)dflipReservedPa[1],(unsigned long long)dflipReservedPa[2],
              dflipCopyW,dflipCopyH,dflipCopyStride,dflipCopyFmt,shownSlot);
    }
    // The copy client owns its scanout targets once it engaged flip mode; before that the boot memory path runs as before.
    bool dflipActive() const {return dflipOn && native_legacy_gpu_flip_ready();}
    uint32_t dflipFrameCount() const {return mdp?mdp[(0x35000+0xac)/4]:0;}
    bool dflipSlotBusy(int k) const {
        return k==shownSlot || k==pendingSlot || (dfReady.valid && dfReady.slot==k) || (dfCopy.valid && dfCopy.slot==k);
    }
    // The surface the family holds (it goes back to the compositor at the next retirement) is still fetched by the pipes.
    bool dflipHeldOnPipes() const {
        if(!dflipHeld)return false;
        const int k=dflipHeld-1;
        return k==shownSlot || k==pendingSlot || (dfReady.valid && dfReady.slot==k);
    }
    int dflipFreeReserved() const {
        int pick=-1;
        for(unsigned i=0;i<dflipReservedCount;++i) {
            const int k=int(kDirectSlots+i);
            if(dflipQuarantined[i] || dflipSlotBusy(k))continue;
            if(pick<0 || dflipReservedUsed[i]<dflipReservedUsed[unsigned(pick)-kDirectSlots])pick=k;
        }
        return pick;
    }
    static bool dflipQlockDrainEnabled() {
        unsigned v=1u;
        if(PE_parse_boot_argn("dflip-qlock-drain",&v,sizeof(v)))return v!=0u;
        return true;
    }
    void dflipResetSuperseded() {
        for(unsigned i=0;i<kDflipMaxSuperseded;++i){dfPendingSuperseded[i]=nullptr;dfReadySuperseded[i]=nullptr;}
        dfPendingSupersededCount=0;dfReadySupersededCount=0;dfQlockStreak=0;dfDrainDeadlineUs=0;
    }
    bool dflipIsSuperseded(const OriginalLegacySwapRequest *req) const {
        if(!req)return false;
        for(unsigned i=0;i<dfPendingSupersededCount;++i)if(dfPendingSuperseded[i]==req)return true;
        for(unsigned i=0;i<dfReadySupersededCount;++i)if(dfReadySuperseded[i]==req)return true;
        return false;
    }
    bool dflipCanSupersedeReady() const {
        return dflipQlockDrainEnabled() &&
               dfReady.valid && !dfReady.retired && dfReady.direct &&
               !dfCopy.valid && !__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE) &&
               (dfPending.valid || dfDrainDeadlineUs!=0ull) &&
               dfReadySupersededCount<kDflipMaxSuperseded;
    }
    // Select the next swap eligible for DirectFlip preparation while preserving strict FIFO order:
    // - When dfPending awaits VSync (or dfReady is in a bounded qlock-drain window), pre-wait on the
    //   next validated swap's GPU fence so a fresher direct frame can supersede an unflipped dfReady
    //   without touching CTL_FLUSH or releasing shownSlot before latch.
    const OriginalLegacySwapRequest *dflipNextRequest() const {
        const OriginalLegacySwapRequest *head=pendingSwapRequest();
        if(!head || !isValidated(head))return nullptr;
        const OriginalLegacySwapRequest *anchor=nullptr;
        if(dfReady.valid && !dfReady.retired) {
            if(!dflipCanSupersedeReady())return nullptr;
            anchor=dfReady.request;
        } else if(dfCopy.valid) {
            return nullptr;
        } else if(dfPending.valid && !dfPending.retired) {
            anchor=dfPending.request;
        } else {
            return dflipIsSuperseded(head)?nullptr:head;
        }
        const uint64_t anchorSeq=anchor?validatedSeqFor(anchor):0ull;
        if(!anchorSeq)return nullptr;
        const OriginalLegacySwapRequest *best=nullptr;
        uint64_t bestSeq=UINT64_MAX;
        for(unsigned i=0;i<8;++i) {
            const OriginalLegacySwapRequest *cand=validated[i];
            if(!cand || cand==anchor || dflipIsSuperseded(cand))continue;
            const uint64_t seq=validatedSeq[i];
            if(seq<=anchorSeq || seq>=bestSeq)continue;
            best=cand;bestSeq=seq;
        }
        return best;
    }
    void dflipUpdateTransferred() {
        transferred=dfCopy.valid || (fenceFor!=nullptr) || (dfReady.valid && !dflipCanSupersedeReady());
    }
    bool dflipRetire(const OriginalLegacySwapRequest *request,int held,FrameInfoLatch timing={}) {
        if(!request || !isValidated(request) || !retireSwap(request,true,timing))return false;
        dflipHeld=held;
        return true;
    }
    void dflipFlipNow(DflipFrame f) {
        if((mdp[kCtlFlush/4]&0x3) || (mdp[0x15030/4]&1)) {
            // A flush is still pending, or the controller resets after an underrun (Linux waits for both): hold the frame, the latch
            // poll retries. Keep dfReadySuperseded intact for the retry.
            dfCount(18);
            dfReady=f;
            dfDrainDeadlineUs=0;
            __atomic_store_n(&dfAwait,true,__ATOMIC_RELEASE);
            latchTimer->setTimeoutUS(latchPollIntervalUs(true));
            return;
        }
        if(f.fmt==0x336ffu && !dflipFp16Noted) {
            dflipFp16Noted=true;dflipFp16Base=__atomic_load_n(&hwUnderruns,__ATOMIC_RELAXED);
            IOLog("ELDEN-DFLIP: first FP16 fetch %ux%u stride=%u underruns=%u\n",f.width,f.height,f.stride,dflipFp16Base);
        }
        if(f.direct && dflipCheckConfig())dflipCheckFlip(f.slot,f.fmt);
        native_legacy_swap_stage(1);
        // Arm the VSync wake before CTL_FLUSH can latch. The workloop gate
        // keeps the latch handler behind the MMIO write and dfPending setup.
        __atomic_store_n(&dfAwait,true,__ATOMIC_RELEASE);
        flip(f.iova,f.stride,f.width,f.height,f.fmt,f.unpack);
        directBoot=false;
        const uint64_t flipNow=nowUs();
        f.flippedAt=flipNow;f.flipFrame=dflipFrameCount();f.overdue=false;
        const uint64_t readyWait=(f.stagedAt && flipNow>=f.stagedAt)?(flipNow-f.stagedAt):0ull;
        const uint64_t qWait=uint64_t(f.preKickWaitUs)+readyWait;
        f.queueWaitUs=qWait>0xffffffffull?0xffffffffu:uint32_t(qWait);
        native_legacy_dflip_pipe[2]=native_legacy_dflip_pipe[2]+f.gpuFenceWaitUs;
        if(f.gpuFenceWaitUs>native_legacy_dflip_pipe[3])native_legacy_dflip_pipe[3]=f.gpuFenceWaitUs;
        native_legacy_dflip_pipe[4]=native_legacy_dflip_pipe[4]+f.queueWaitUs;
        if(f.queueWaitUs>native_legacy_dflip_pipe[5])native_legacy_dflip_pipe[5]=f.queueWaitUs;
        // Transfer any superseded unflipped requests staged ahead of f into dfPendingSuperseded so they
        // retire in strict FIFO order only after f latches on DPU and prior shownSlot leaves the pipes.
        dfPendingSupersededCount=dfReadySupersededCount;
        for(unsigned i=0;i<kDflipMaxSuperseded;++i) {
            dfPendingSuperseded[i]=(i<dfPendingSupersededCount)?dfReadySuperseded[i]:nullptr;
            dfReadySuperseded[i]=nullptr;
        }
        dfReadySupersededCount=0;
        dfDrainDeadlineUs=0;
        dfPending=f;pendingSlot=f.slot;
        if(f.slot>=int(kDirectSlots))dflipReservedUsed[unsigned(f.slot)-kDirectSlots]=++dflipClock;
        if(f.direct){dfCount(1);native_legacy_direct[0]=native_legacy_direct[0]+1;countFormat(5);}
        else dfCount(2);
        stat(9);
        if(f.request){note(4,f.slot,f.request);noteFlipDelay(f.request);}
        latchStart=mach_absolute_time();
        dflipStallFrame=f.flipFrame;dflipStallSince=latchStart;
        latchTimer->setTimeoutUS(latchPollIntervalUs(true));
    }
    void dflipSubmit(DflipFrame f) {
        f.stagedAt=nowUs();
        const bool sleeping=__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE);
        if(!sleeping && !dfPending.valid && dfReady.valid && dfDrainDeadlineUs!=0ull &&
           dfReady.direct && !dfReady.retired && f.direct && dfReadySupersededCount<kDflipMaxSuperseded) {
            // Fast frame completed inside the bounded qlock-drain window: supersede stale dfReady
            // and flip the latest frame immediately for the upcoming VSync (-8.33 ms latency!).
            if(dfReady.request)dfReadySuperseded[dfReadySupersededCount++]=dfReady.request;
            ++dfSupersededTotal;
            dfReady={};
            dfDrainDeadlineUs=0;
            dfQlockStreak=0;
            if(latchTimer)latchTimer->cancelTimeout();
            dflipFlipNow(f);
            return;
        }
        if(!sleeping && dfPending.valid && dfReady.valid &&
           dfReady.direct && !dfReady.retired && f.direct && dfReadySupersededCount<kDflipMaxSuperseded) {
            // Rapid burst while dfPending awaits VSync: coalesce stale unflipped dfReady into the
            // latest GPU-ready frame; dfReady.request stays queued and retires FIFO upon f's latch.
            if(dfReady.request)dfReadySuperseded[dfReadySupersededCount++]=dfReady.request;
            ++dfSupersededTotal;
            dfReady=f;
            native_legacy_dflip_pipe[0]=native_legacy_dflip_pipe[0]+1;
            return;
        }
        if(dfPending.valid || dfReady.valid || sleeping) {
            dfReady=f;   // flipped immediately when the pending flush has latched or display wakes
            native_legacy_dflip_pipe[0]=native_legacy_dflip_pipe[0]+1;
        } else {
            dflipFlipNow(f);
        }
    }
    // Vsync interrupt work and the safety poll. The VIG flush bits read clear once the pipes took the new addresses at a frame start.
    void dflipLatchTick() {
        if(__atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE)) {
            __atomic_store_n(&dfAwait,false,__ATOMIC_RELEASE);
            dfDrainDeadlineUs=0;
            if(latchTimer)latchTimer->cancelTimeout();
            return;
        }
        if(!dfPending.valid) {
            __atomic_store_n(&dfAwait,false,__ATOMIC_RELEASE);
            const bool sleeping=__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE);
            if(dfDrainDeadlineUs!=0ull) {
                const uint64_t nowU=nowUs();
                if(!sleeping && nowU<dfDrainDeadlineUs) {
                    const uint64_t rem=dfDrainDeadlineUs-nowU;
                    if(latchTimer)latchTimer->setTimeoutUS(uint32_t(rem>kDflipQlockDrainUs?kDflipQlockDrainUs:rem));
                    return;
                }
                dfDrainDeadlineUs=0;
                dfQlockStreak=0;
            }
            if(latchTimer)latchTimer->cancelTimeout();
            if(dfReady.valid && !sleeping) {
                const DflipFrame n=dfReady;dfReady={};
                native_legacy_dflip_pipe[1]=native_legacy_dflip_pipe[1]+1;
                dflipFlipNow(n);
            }
            dflipUpdateTransferred();
            if(!transferred && !sleeping)kickSwapQueue();
            return;
        }
        const uint64_t now=mach_absolute_time();
        const uint32_t frame=dflipFrameCount();
        if(mdp[kCtlFlush/4]&0x3) {
            if(frame-dfPending.flipFrame>=3 && !dfPending.overdue) {
                dfPending.overdue=true;dfCount(13);
                if(dflipOverdueLogged<16) {
                    ++dflipOverdueLogged;
                    IOLog("ELDEN-DFLIP: flush pending %u frames slot=%d flush=%#x reset=%#x\n",frame-dfPending.flipFrame,dfPending.slot,
                          mdp[kCtlFlush/4],mdp[0x15030/4]);
                }
            }
            if(frame!=dflipStallFrame){dflipStallFrame=frame;dflipStallSince=now;}
            uint64_t stall=0;absolutetime_to_nanoseconds(now-dflipStallSince,&stall);
            // Never hand a surface back while the pipes may still fetch it. Only a timing engine that has started no frame for 100 ms
            // fetches nothing; the pending flush then applies before it fetches again.
            if(stall<100000000ull){latchTimer->setTimeoutUS(latchPollIntervalUs(frame==dfPending.flipFrame));return;}
            dfCount(14);
        }
        __atomic_store_n(&dfAwait,false,__ATOMIC_RELEASE);
        if(latchTimer)latchTimer->cancelTimeout();
        FrameInfoLatch timing{};
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
        timing.time=currentHardwareVsyncContTime(&timing.line);
#endif
        uint64_t ns=0;absolutetime_to_nanoseconds(now-latchStart,&ns);
        const uint32_t us=uint32_t(ns/1000);
        dfCount(10);dfCount(11,us);
        if(us>native_legacy_dflip[12])native_legacy_dflip[12]=us;
        if(us>=10000u && &elden_rot_diag_enabled && elden_rot_diag_enabled()) {
            IOLog("ELDEN-ROT-DISP: t=%llu slow_latch=%uus slot=%d direct=%u fmt=%#x avr=%u gpu_wait=%uus q_wait=%uus\n",
                  (unsigned long long)nowUs(), us, dfPending.slot, dfPending.direct?1u:0u, dfPending.fmt, dpuAvrActive?1u:0u,
                  dfPending.gpuFenceWaitUs, dfPending.queueWaitUs);
        }
        const int left=shownSlot;
        shownSlot=dfPending.slot;pendingSlot=-1;
        if(left>=0 && left<int(kDirectSlots) && left!=shownSlot) {
            uint32_t submitted=0,retired=0;
            dflipLeftValid[left]=&native_adreno_fences && native_adreno_fences(&submitted,&retired);
            dflipLeftSubmitted[left]=submitted;
            if(dflipCheckConfig()) {
                uint32_t h[2];
                dfHashLeaveValid[left]=dflipHash(left,h);
                dfHashLeave[left][0]=h[0];dfHashLeave[left][1]=h[1];dfLeaveUs[left]=nowUs();
            }
        }
        stat(10);
        const DflipFrame done=dfPending;dfPending={};
        if(done.direct && done.gpuFenceWaitUs<=kDflipFastGpuUs && done.queueWaitUs>=kDflipQlockWaitUs) {
            if(dfQlockStreak<255u)++dfQlockStreak;
        } else {
            dfQlockStreak=0u;
        }
        if(done.request)note(5,shownSlot,done.request);
        if(native_legacy_swap_ring) {
            const uint32_t n=native_legacy_swap_count;volatile uint64_t *row=native_legacy_swap_ring[n&4095];
            // Separate real GPU fence completion from prior-slot queue wait: if the GPU fence was already retired
            // when gpuWrote() first checked it (gpuFenceWaitUs==0), record gpuDone at arrival rather than inflating
            // ELDEN-SWAP gpu= with pre-kick slot wait; flip - gpu then reports the exact queue/slot wait.
            const uint64_t honestGpuUs=(!done.direct || done.gpuFenceWaitUs)?done.gpuDone:done.arrival;
            row[0]=done.arrival;row[1]=honestGpuUs;row[2]=done.flippedAt;row[3]=nowUs();native_legacy_swap_count=n+1;
        }
        native_legacy_swap_stage(2);
        if(done.fmt==0x336ffu) {
            const uint32_t underruns=__atomic_load_n(&hwUnderruns,__ATOMIC_RELAXED)-dflipFp16Base;
            native_legacy_dflip[19]=underruns;
            if(underruns>2 && !dflipFp16Off) {
                dflipFp16Off=true;native_legacy_dflip[20]=1;
                IOLog("ELDEN-DFLIP: FP16 fetch off after %u underruns; RGhA frames take the copy\n",underruns);
            }
        }
        // Prior shownSlot has now left the DPU pipes: safely retire any superseded unflipped requests
        // ahead of done.request in strict FIFO order before retiring done.request itself.
        for(unsigned i=0;i<dfPendingSupersededCount;++i) {
            const OriginalLegacySwapRequest *sup=dfPendingSuperseded[i];
            dfPendingSuperseded[i]=nullptr;
            if(sup)(void)dflipRetire(sup,0,timing);
        }
        dfPendingSupersededCount=0;
        if(done.request && !done.retired) {
            if(!done.direct)dfCount(15);
            (void)dflipRetire(done.request,done.direct?done.slot+1:0,timing);
        }
        if(dfReady.valid && !__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE)) {
            const bool wantQlockDrain=dflipQlockDrainEnabled() &&
                dfQlockStreak>=kDflipQlockStreakThreshold &&
                dfReady.direct && !dfReady.retired && !dfCopy.valid &&
                dfReady.gpuFenceWaitUs<=kDflipFastGpuUs &&
                dfReadySupersededCount<kDflipMaxSuperseded;
            if(wantQlockDrain) {
                // Stuck in 2-deep queue-lock with fast (<4 ms) GPU: hold dfReady for up to 3.5 ms
                // (still leaving 4.83 ms before next 120 Hz VSync) so a freshly arriving fast frame
                // can supersede stale dfReady and collapse back to 1-deep (~7.3 ms) latency.
                dfDrainDeadlineUs=nowUs()+kDflipQlockDrainUs;
                ++dfQlockDrains;
                if(latchTimer)latchTimer->setTimeoutUS(kDflipQlockDrainUs);
            } else {
                const DflipFrame n=dfReady;dfReady={};
                native_legacy_dflip_pipe[1]=native_legacy_dflip_pipe[1]+1;
                dflipFlipNow(n);
            }
        }
        dflipUpdateTransferred();
        if(transferred && !dfPending.valid && !dfReady.valid && !dfCopy.valid && fenceFor &&
           !__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE)) {
            transferred=false;
        }
        if(!transferred && !__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE))kickSwapQueue();
    }
    // CPU copy (or black fill when memory is null) into a reserved slot, in the copy client's scanout format.
    bool dflipCpuFill(int slot,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,bool half) {
        const unsigned r=unsigned(slot)-kDirectSlots;
        const uint64_t bytes=uint64_t(dflipCopyStride)*dflipCopyH;
        IODeviceMemory *device=IODeviceMemory::withRange(dflipReservedPa[r],bytes);
        IOMemoryMap *target=device?device->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        OSSafeReleaseNULL(device);
        if(!target || !target->getVirtualAddress()){OSSafeReleaseNULL(target);return false;}
        auto *pixels=reinterpret_cast<volatile void *>(target->getVirtualAddress());
        const bool out10=dflipCopyFmt==0x276ffu;
        bool ok=false;
        if(!memory) {
            ok=native_legacy_fill_pixels(pixels,target->getLength(),dflipCopyStride,dflipCopyW,dflipCopyH,out10?0xc0000000u:0xff000000u);
        } else {
            IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
            if(source && source->getVirtualAddress()) {
                flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);
                ok=copyScaledCpu(pixels,target->getLength(),dflipCopyStride,dflipCopyW,dflipCopyH,
                                 reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),stride,width,height,half,out10);
            }
            OSSafeReleaseNULL(source);
        }
        __asm__ volatile("dsb sy" ::: "memory");
        OSSafeReleaseNULL(target);
        return ok;
    }
    DflipFrame dflipCopyFrame(const OriginalLegacySwapRequest *request,bool retired,int slot,uint64_t arrival) const {
        DflipFrame f={};
        f.request=request;f.retired=retired;f.slot=slot;
        f.iova=uint32_t(dflipReservedPa[unsigned(slot)-kDirectSlots]);
        f.stride=dflipCopyStride;f.width=dflipCopyW;f.height=dflipCopyH;f.fmt=dflipCopyFmt;f.unpack=0x03020001u;
        f.arrival=arrival;f.gpuDone=nowUs();f.valid=true;f.direct=false;
        return f;
    }
    // A copied frame: the compositor's surface was only read by the copy, so the swap may retire before the flip unless the surface the
    // family holds now is still on the pipes or another unlatched flip is already pending on DPU (keeps FrameInfo monotonic).
    void dflipSubmitCopied(DflipFrame f) {
        if(f.request && !f.retired && !dfPending.valid && !dflipHeldOnPipes() && dflipRetire(f.request,0))f.retired=true;
        dflipSubmit(f);
    }
    uint64_t dflipArrival(const OriginalLegacySwapRequest *request) const {
        const uint64_t now=nowUs(),since=sinceValidated(request);
        return since && since<now?now-since:now;
    }
    // CPU path for a frame the copy client cannot take. Without a free slot the swap waits (the family cancels it after 5 s).
    void dflipCpuFrame(const OriginalLegacySwapRequest *request,bool retired,IOMemoryDescriptor *memory,uint64_t stride,
                       uint32_t width,uint32_t height,bool half,int slot,uint64_t arrival) {
        if(slot<0 || dflipQuarantined[unsigned(slot)-kDirectSlots] || dflipSlotBusy(slot))slot=dflipFreeReserved();
        if(slot<0){dfCount(23);IOLog("ELDEN-DFLIP: no reserved slot for a CPU frame\n");return;}
        if(memory)dfCount(8);
        if(!dflipCpuFill(slot,memory,stride,width,height,half)) {
            dfCount(9);
            IOLog("ELDEN-DFLIP: CPU copy failed slot=%d\n",slot);
            return;
        }
        if(request && !retired)native_legacy_transfer_observed(kIOReturnSuccess,request,uint64_t(dflipCopyStride)*dflipCopyH);
        dflipSubmitCopied(dflipCopyFrame(request,retired,slot,arrival));
    }
    void dflipStartCopy(const OriginalLegacySwapRequest *request,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,
                        uint32_t height,uint32_t offerFmt,bool half) {
        const int slot=dflipFreeReserved();
        if(slot<0){dfCount(23);transferred=true;return;}   // a latch frees one and kicks again
        const unsigned r=unsigned(slot)-kDirectSlots;
        dflipReservedUsed[r]=++dflipClock;
        const uint64_t ticket=++dflipTicket,arrival=dflipArrival(request);
        bool ordered=false;
        if(native_legacy_gpu_offer_flip(this,memory,stride,width,height,offerFmt,ticket,r,&ordered)) {
            memory->retain();
            dfCopy={};
            dfCopy.request=request;dfCopy.memory=memory;dfCopy.slot=slot;dfCopy.ticket=ticket;dfCopy.offeredAt=nowUs();
            dfCopy.arrival=arrival;dfCopy.stride=stride;dfCopy.width=width;dfCopy.height=height;
            dfCopy.valid=true;dfCopy.ordered=ordered;dfCopy.half=half;
            transferred=true;
            native_legacy_swap_stage(1);countFormat(half?7:6);stat(7);note(7,-1,request);
            // Clients of the original wait protocol release the producer at the offer, ordered ones once the copy is queued.
            if(!ordered)dflipCopyRetireEarly();
            return;
        }
        transferred=true;
        dflipCpuFrame(request,false,memory,stride,width,height,half,slot,arrival);
        dflipUpdateTransferred();
    }
    void dflipCopyRetireEarly() {
        if(!dfCopy.valid || dfCopy.retired || !dfCopy.request || dfPending.valid || dflipHeldOnPipes())return;
        if(dflipRetire(dfCopy.request,0)) {
            dfCopy.retired=true;dfCount(16);
            native_legacy_early_retires=native_legacy_early_retires+1;
        }
    }
    void dflipCopyQueued(uint64_t ticket,uint32_t slot) {
        if(dfCopy.valid && dfCopy.ticket==ticket && dfCopy.slot==int(kDirectSlots+slot) && dfCopy.ordered)dflipCopyRetireEarly();
    }
    void dflipCopyDone(uint64_t ticket,uint32_t slot,int status,bool mayStillWrite) {
        if(!dfCopy.valid || dfCopy.ticket!=ticket || dfCopy.slot!=int(kDirectSlots+slot))return;
        DflipCopy c=dfCopy;dfCopy={};
        if(mayStillWrite && slot<kDflipReserved && !dflipQuarantined[slot]) {
            dflipQuarantined[slot]=true;dfCount(22);
            IOLog("ELDEN-DFLIP: slot %u quarantined (copy may still write) status=%#x\n",slot,unsigned(status));
        }
        const uint64_t elapsed=nowUs()-c.offeredAt;
        if(!status && !mayStillWrite) {
            if(elapsed>7500 && &adreno830_dcvs_late_frame)adreno830_dcvs_late_frame(uint32_t(elapsed>0xffffffffull?0xffffffffull:elapsed));
            if(c.request)native_legacy_transfer_observed(kIOReturnSuccess,c.request,uint64_t(dflipCopyStride)*dflipCopyH);
            dflipSubmitCopied(dflipCopyFrame(c.request,c.retired,c.slot,c.arrival));
        } else {
            // The frame still has to reach the pipes before the surface ahead of it may go back: copy it on the CPU instead.
            dfCount(9);native_legacy_gpu_fallback_observed(status);
            dflipCpuFrame(c.request,c.retired,c.memory,c.stride,c.width,c.height,c.half,mayStillWrite?-1:c.slot,c.arrival);
        }
        OSSafeReleaseNULL(c.memory);
        dflipUpdateTransferred();
        if(!transferred && !__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE))kickSwapQueue();
    }
    void dflipBlank(const OriginalLegacySwapRequest *request) {
        if(dfCopy.valid || dfReady.valid){transferred=true;return;}
        const int slot=dflipFreeReserved();
        if(slot<0){dfCount(23);transferred=true;return;}
        dfCount(3);stat(8);note(8,-1,request);
        transferred=true;
        dflipCpuFrame(request,false,nullptr,0,0,0,false,slot,dflipArrival(request));
        dflipUpdateTransferred();
        if(!transferred) {
            const OriginalLegacySwapRequest *next=dflipNextRequest();
            if(next && next!=request)rekick=true;
        }
    }
    // One swap: flip the compositor's surface itself when the pipes can fetch it, else copy it into a reserved slot.
    void dflipKick(const OriginalLegacySwapRequest *request,OSObject *surface,IOMemoryDescriptor *memory,uint32_t srcW,uint32_t srcH,
                   uint64_t stride,uint64_t allocation,bool half,uint32_t offerFmt) {
        const bool superseding=dflipCanSupersedeReady() && dfReady.request!=request;
        // A frame of this swap is already being copied or waits for the flush: a repeated kick changes nothing.
        if(dfCopy.valid || (dfReady.valid && !superseding) || (dfPending.valid && dfPending.request==request && !dfPending.retired)){transferred=true;return;}
        const uint32_t preKickWaitUs=noteKickStart(request);
        const uint32_t format=native_legacy_surface_format(surface),planes=native_legacy_surface_planes(surface);
        uint32_t fmt=0,unpack=0,bpp=4;
        unsigned reason=0;
        if(nativeBgra(format,planes)){fmt=0x236ffu;unpack=0x03020001u;}   // XRGB8888, bytes B,G,R,A
        else if(half && dflipMode>=2 && !dflipFp16Off){fmt=0x336ffu;unpack=0x03010002u;bpp=8;}   // downstream SDE XBGR16161616F
        else reason=(half && dflipMode>=2)?7:4;
        if(!reason && !((srcW&1u)==0u && srcW<=1904u && srcH<=3040u && srcW*4u>=1904u && srcH*4u>=3040u))reason=5;
        if(!reason && (stride<uint64_t(srcW)*bpp || (stride&15) || stride>0xffffu))reason=5;
        const uint64_t maxDirectBytes=boardDpu?(64ull<<20):(32ull<<20);
        if(!reason && (allocation>maxDirectBytes || memory->getLength()>maxDirectBytes))reason=6;
        // Only direct-flippable frames may supersede an unflipped dfReady; copy-fallback frames wait in FIFO.
        if(superseding && reason){transferred=true;return;}
        if(!reason) {
            if(!gpuWrote(request)){transferred=true;return;}   // the fence IRQ/poll kicks again
            const int slot=directSlot(surface,memory);
            if(slot>=0) {
                directSlots[slot].stride=uint32_t(stride);directSlots[slot].width=srcW;directSlots[slot].height=srcH;
                uint32_t target=0;
                const bool replay=dflipLeftValid[slot] && validatedFenceFor(request,&target) && target==dflipLeftSubmitted[slot];
                if(replay)dfCount(17);
                /* Round 31: never substitute a different shownSlot on replay — fence equality alone
                 * does not prove two distinct IOSurfaces have identical pixels across rotation transitions. */
                const int flipSlot=slot;
                DflipFrame f={};
                f.request=request;f.slot=flipSlot;f.iova=directSlots[flipSlot].iova;
                f.stride=directSlots[flipSlot].stride?directSlots[flipSlot].stride:uint32_t(stride);
                f.width=directSlots[flipSlot].width?directSlots[flipSlot].width:srcW;
                f.height=directSlots[flipSlot].height?directSlots[flipSlot].height:srcH;
                f.fmt=fmt;f.unpack=unpack;f.arrival=dflipArrival(request);f.gpuDone=gpuDoneUs;
                f.gpuFenceWaitUs=lastGpuFenceWaitUs;f.preKickWaitUs=preKickWaitUs;
                f.valid=true;f.direct=true;
                shadowValid=false;
                dflipSubmit(f);
                dflipUpdateTransferred();
                if(!transferred) {
                    const OriginalLegacySwapRequest *next=dflipNextRequest();
                    if(next && next!=request)rekick=true;
                }
                return;
            }
            if(superseding){transferred=true;return;}
            reason=6;
        }
        // The copy also waits for the validated fence: GPU queue order alone did not keep a copy behind the render it reads
        // (Root-412: period-2 alternations on the copy path, none when the same buffers are fetched after the fence, Root-415).
        if(!gpuWrote(request)){transferred=true;return;}
        dfCount(reason);
        native_legacy_direct[7]=native_legacy_direct[7]+1;
        dflipStartCopy(request,memory,stride,srcW,srcH,offerFmt,half);
    }
    // Back to the boot loader's memory (the blank frame and the copy are drawn there).
    void directToBoot() {
        if(!directOn || directBoot)return;
        flip(kBootIova,kBootStride,1904u,3040u,0x237ffu);directBoot=true;shownSlot=-1;
        native_legacy_direct[8]=native_legacy_direct[8]+1;
    }
    bool vsyncWanted() const {
        const void *head=nullptr;memcpy(&head,reinterpret_cast<const unsigned char *>(this)+kLegacyVsyncClients,sizeof(head));return head;
    }
    // Selector 72's registration of a vsync client ends in kickSwapQueue (slot 290), which arms the tick; the tick stops by itself once
    // the last client is removed. When the SM8750 DPU12 MDSS VBlank IRQ (INTID 115) is live, it drives notifications directly and the
    // software timer stays disarmed unless the IRQ storms or stalls.
    void armVsync() {
        if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;
        if(__atomic_load_n(&hwVsyncActive,__ATOMIC_ACQUIRE) || __atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE))return;
        vsyncArmed=true;vsyncNext=mach_absolute_time()+vsyncInterval;
        vsyncTimer->wakeAtTime(vsyncNext);native_legacy_vsync_observed(0,vsyncHz);
    }
    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}
    void vsyncTick() {
        vsyncArmed=false;
        if(!vsyncTimer)return;
        if(__atomic_load_n(&hwVsyncActive,__ATOMIC_ACQUIRE) || __atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE))return;
        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}
        const uint64_t now=mach_absolute_time();
        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);
        native_legacy_vsync_observed(1,vsyncHz);
        vsyncNext+=vsyncInterval;
        if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}
        vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);
    }
    // Primary ISR for SM8750 MDSS GIC_SPI 83 (INTID 115, level-high).
    // Runs with IRQs masked: strictly O(1), zero locks, zero allocations, zero logging.
    static void mdssVsyncIrq(void *ctx) {
        auto *self=static_cast<NativeLegacyDisplay *>(ctx);
        if(!self)return;
        __atomic_fetch_add(&self->mdssIsrActive,1u,__ATOMIC_ACQ_REL);
        if(__atomic_load_n(&self->displaySleeping,__ATOMIC_ACQUIRE) ||
           __atomic_load_n(&self->dispHwCollapsed,__ATOMIC_ACQUIRE)) {
            (void)elden_dpu_vsync_irq_mask(true);
            __atomic_fetch_sub(&self->mdssIsrActive,1u,__ATOMIC_RELEASE);
            return;
        }
        volatile uint32_t *regs=self->mdpIrqRegs;
        if(!regs){__atomic_fetch_sub(&self->mdssIsrActive,1u,__ATOMIC_RELEASE);return;}
        const uint32_t st=regs[0x14/4];
        if(st) {
            regs[0x18/4]=st;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if(st&((1u<<26)|(1u<<28)))
            __atomic_fetch_add(&self->hwUnderruns,1u,__ATOMIC_RELAXED);
        if(st&(1u<<27)) {
            const uint64_t absNow=mach_absolute_time();
            const uint64_t contNow=mach_continuous_time();
            const uint32_t frame=regs[0x350ac/4];
            const uint32_t line=regs[0x350b0/4]&0xffffu;
            const uint64_t period=self->hwVsyncPeriodTicks?self->hwVsyncPeriodTicks:self->vsyncInterval;
            const uint32_t maxLines=__atomic_load_n(&self->dpuAvrActiveFlag,__ATOMIC_ACQUIRE)?6800u:3400u;
            const uint64_t lineTicks=(line<maxLines && period)?((uint64_t)line*period)/3400ull:0ull;
            const uint64_t edgeAbs=absNow>=lineTicks?(absNow-lineTicks):absNow;
            const uint64_t edgeCont=contNow>=lineTicks?(contNow-lineTicks):contNow;
            const uint64_t prevAbs=self->hwVsyncPrevAbs;
            if(prevAbs && edgeAbs>prevAbs && period) {
                const uint32_t dt=uint32_t(((edgeAbs-prevAbs)*8333ull)/period);
                __atomic_store_n(&self->hwVsyncDtLast,dt,__ATOMIC_RELAXED);
                const uint32_t dmin=__atomic_load_n(&self->hwVsyncDtMin,__ATOMIC_RELAXED);
                if(!dmin || dt<dmin)__atomic_store_n(&self->hwVsyncDtMin,dt,__ATOMIC_RELAXED);
                if(dt>__atomic_load_n(&self->hwVsyncDtMax,__ATOMIC_RELAXED))
                    __atomic_store_n(&self->hwVsyncDtMax,dt,__ATOMIC_RELAXED);
            }
            self->hwVsyncPrevAbs=edgeAbs;
            const uint32_t seq=__atomic_load_n(&self->hwVsyncSeq,__ATOMIC_RELAXED);
            __atomic_store_n(&self->hwVsyncSeq,seq+1u,__ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_RELEASE);
            __atomic_store_n(&self->hwVsyncAbs,edgeAbs,__ATOMIC_RELAXED);
            __atomic_store_n(&self->hwVsyncCont,edgeCont,__ATOMIC_RELAXED);
            __atomic_store_n(&self->hwVsyncFrame,frame,__ATOMIC_RELAXED);
            __atomic_store_n(&self->hwVsyncLine,line,__ATOMIC_RELAXED);
            __atomic_store_n(&self->hwVsyncSeq,seq+2u,__ATOMIC_RELEASE);
            __atomic_store_n(&self->hwIrqSpuriousStreak,0u,__ATOMIC_RELAXED);
            const uint64_t cnt=__atomic_add_fetch(&self->hwVsyncCount,1ull,__ATOMIC_RELEASE);
            // Only wake the display workloop when a workloop consumer actually needs VSync delivery
            // (first activation to disarm software timer, legacy vsync client, direct latch, or periodic tick log).
            if(self->vsyncIrqEvent &&
               (!__atomic_load_n(&self->hwVsyncActive,__ATOMIC_RELAXED) ||
                self->vsyncWanted() ||
                __atomic_load_n(&self->latchRequest,__ATOMIC_RELAXED) || __atomic_load_n(&self->dfAwait,__ATOMIC_ACQUIRE) ||
                (self->dpuAvrAuto && ((cnt&31u)==0u || (self->dpuAvrActive && (!self->dpuAvrWant60 || pagani_input_touch_events!=self->dpuAvrTouchSeen)))) ||
                cnt==1 || cnt==2 || cnt==120 || cnt==600 || (cnt%3600)==0)) {
                self->vsyncIrqEvent->interruptOccurred(nullptr,nullptr,0);
            }
            __atomic_fetch_sub(&self->mdssIsrActive,1u,__ATOMIC_RELEASE);
            return;
        }
        __atomic_fetch_add(&self->hwIrqSpuriousTotal,1u,__ATOMIC_RELAXED);
        const uint32_t streak=__atomic_add_fetch(&self->hwIrqSpuriousStreak,1u,__ATOMIC_RELAXED);
        if(streak>=64u) {
            regs[0x10/4]=0u;
            __asm__ volatile("dsb sy" ::: "memory");
            (void)elden_dpu_vsync_irq_mask(true);
            __atomic_store_n(&self->hwVsyncFaulted,1u,__ATOMIC_RELEASE);
            if(self->vsyncIrqEvent)self->vsyncIrqEvent->interruptOccurred(nullptr,nullptr,0);
        }
        __atomic_fetch_sub(&self->mdssIsrActive,1u,__ATOMIC_RELEASE);
    }
    static void hwVsyncWork(OSObject *owner,IOInterruptEventSource *,int) {
        static_cast<NativeLegacyDisplay *>(owner)->onHwVsyncWork();
    }
    void onHwVsyncWork() {
        if(__atomic_load_n(&hwVsyncFaulted,__ATOMIC_ACQUIRE)) {
            if(hwVsyncEnabled) {
                hwVsyncEnabled=0;
                __atomic_store_n(&hwVsyncActive,0u,__ATOMIC_RELEASE);
                IOLog("ELDEN-VSYNC-IRQ: storm-fallback spurious=%u mdss_st=%#x mdp_st=%#x\n",
                      __atomic_load_n(&hwIrqSpuriousTotal,__ATOMIC_RELAXED),
                      mdssRegs?mdssRegs[0x10/4]:0u,mdpIrqRegs?mdpIrqRegs[0x14/4]:0u);
                armVsync();
            }
            return;
        }
        if(__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE))return;
        const bool touchWake=__atomic_exchange_n(&touchWakePending,0u,__ATOMIC_ACQ_REL)!=0u;
        if(touchWake) {
            const uint64_t now=nowUs();
            dpuAvrLastTouchUs=now;dpuAvrLastActUs=now;dpuAvrSlowStreak=0;dpuAvrWant60=false;
        }
        const uint64_t cnt=__atomic_load_n(&hwVsyncCount,__ATOMIC_ACQUIRE);
        if(!cnt){if(touchWake)dpuAvrTick();return;}
        const bool newEdge=(cnt!=hwVsyncLastDelivered);
        if(newEdge)hwVsyncLastDelivered=cnt;
        uint64_t absNow=0,contNow=0;
        uint32_t frame=0,line=0;
        bool validSnapshot=false;
        for(unsigned tries=0;tries<4;++tries) {
            const uint32_t s0=__atomic_load_n(&hwVsyncSeq,__ATOMIC_ACQUIRE);
            if(s0&1u)continue;
            absNow=__atomic_load_n(&hwVsyncAbs,__ATOMIC_RELAXED);
            contNow=__atomic_load_n(&hwVsyncCont,__ATOMIC_RELAXED);
            frame=__atomic_load_n(&hwVsyncFrame,__ATOMIC_RELAXED);
            line=__atomic_load_n(&hwVsyncLine,__ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if(__atomic_load_n(&hwVsyncSeq,__ATOMIC_RELAXED)==s0) {
                validSnapshot=true;
                break;
            }
        }
        if(!__atomic_load_n(&hwVsyncActive,__ATOMIC_RELAXED)) {
            __atomic_store_n(&hwVsyncActive,1u,__ATOMIC_RELEASE);
            if(vsyncTimer && vsyncArmed){vsyncTimer->cancelTimeout();vsyncArmed=false;}
        }
        if(newEdge && validSnapshot && (cnt==1 || cnt==2 || cnt==120 || cnt==600 || (cnt%3600)==0)) {
            IOLog("ELDEN-VSYNC-IRQ: tick count=%llu frame=%u line=%u dt_us=%u min=%u max=%u underrun=%u spurious=%u\n",
                  (unsigned long long)cnt,frame,line,
                  __atomic_load_n(&hwVsyncDtLast,__ATOMIC_RELAXED),
                  __atomic_load_n(&hwVsyncDtMin,__ATOMIC_RELAXED),
                  __atomic_load_n(&hwVsyncDtMax,__ATOMIC_RELAXED),
                  __atomic_load_n(&hwUnderruns,__ATOMIC_RELAXED),__atomic_load_n(&hwIrqSpuriousTotal,__ATOMIC_RELAXED));
        }
        if(validSnapshot && vsyncWanted() && (newEdge || touchWake)) {
            const uint64_t effInterval=dpuAvrActive?(vsyncInterval*2ull):vsyncInterval;
            const uint32_t effHz=dpuAvrActive?60u:vsyncHz;
            native_legacy_vsync_notify(this,absNow,contNow,effInterval);
            native_legacy_vsync_observed(1,effHz);
        }
        if(newEdge && &adreno830_dcvs_vsync)adreno830_dcvs_vsync();
        if(latchRequest || __atomic_load_n(&dfAwait,__ATOMIC_ACQUIRE)){__atomic_fetch_add(&latchIrqHits,1u,__ATOMIC_RELAXED);latchTick();}
        dpuAvrTick();
    }
    void startVsyncIrq() {
        unsigned en=1;
        PE_parse_boot_argn("dpu-vsync-irq",&en,sizeof(en));
        if(en==0 || vsyncIrqEvent || mdssIrqMap)return;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return;
        IODeviceMemory *mem=IODeviceMemory::withRange(0x0ae00000,0x90000);
        mdssIrqMap=mem?mem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(mem)mem->release();
        if(!mdssIrqMap || !mdssIrqMap->getVirtualAddress()){OSSafeReleaseNULL(mdssIrqMap);return;}
        mdssRegs=reinterpret_cast<volatile uint32_t *>(mdssIrqMap->getVirtualAddress());
        mdpIrqRegs=mdssRegs+(0x1000/4);
        vsyncIrqEvent=IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::hwVsyncWork);
        if(!vsyncIrqEvent || loop->addEventSource(vsyncIrqEvent)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(vsyncIrqEvent);
            mdssRegs=nullptr;mdpIrqRegs=nullptr;OSSafeReleaseNULL(mdssIrqMap);
            return;
        }
        const uint32_t initMdssSt=mdssRegs[0x10/4];
        const uint32_t initMdpEn=mdpIrqRegs[0x10/4];
        const uint32_t initMdpSt=mdpIrqRegs[0x14/4];
        // Mask unused MDP/INTF/TEAR IRQ enables and clear stale status before attaching shared GIC SPI 83.
        mdpIrqRegs[0x08/4]=0u;        // MDP_INTR2_EN
        mdpIrqRegs[0x1c/4]=0u;        // MDP_HIST_INTR_EN
        mdpIrqRegs[0x351c0/4]=0u;     // INTF1_INTR_EN
        mdpIrqRegs[0x361c0/4]=0u;     // INTF2_INTR_EN
        mdpIrqRegs[0x35800/4]=0u;     // INTF1_TEAR_INTR_EN
        mdpIrqRegs[0x36800/4]=0u;     // INTF2_TEAR_INTR_EN
        mdpIrqRegs[0x2c/4]=0xffffffffu; // MDP_INTR2_CLEAR
        mdpIrqRegs[0x24/4]=0xffffffffu; // MDP_HIST_INTR_CLEAR
        mdpIrqRegs[0x18/4]=0xffffffffu; // MDP_INTR_CLEAR
        __asm__ volatile("dsb sy" ::: "memory");
        if(initMdssSt&0x30u) {
            // Clear any stray DSI0/DSI1 level IRQ enables left by UEFI so INTID 115 cannot storm.
            IODeviceMemory *dsimem=IODeviceMemory::withRange(0x0ae94000,0x3000);
            IOMemoryMap *dsimap=dsimem?dsimem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
            if(dsimem)dsimem->release();
            if(dsimap && dsimap->getVirtualAddress()) {
                auto *dsi=reinterpret_cast<volatile uint32_t *>(dsimap->getVirtualAddress());
                if(dsi[0]==0x20090000u) {
                    dsi[0x110/4]=0x01010001u;
                    dsi[0x2110/4]=0x01010001u;
                } else {
                    dsi[0x10c/4]=0x01010001u;
                    dsi[0x210c/4]=0x01010001u;
                }
                __asm__ volatile("dsb sy" ::: "memory");
            }
            OSSafeReleaseNULL(dsimap);
        }
        const uint32_t mask=(1u<<27)|(1u<<26)|(1u<<28); // INTF1 VSync + INTF1/INTF2 Underrun
        mdpIrqRegs[0x10/4]=mask;
        __asm__ volatile("dsb sy" ::: "memory");
        const int rc=elden_dpu_vsync_irq_attach(&NativeLegacyDisplay::mdssVsyncIrq,this,&hwVsyncRb,&hwVsyncRouter);
        IOLog("ELDEN-VSYNC-IRQ: attach rc=%d intid=115 rb=%#x router=%#llx init_mdss=%#x init_en=%#x init_st=%#x en=%#x\n",
              rc,hwVsyncRb,(unsigned long long)hwVsyncRouter,initMdssSt,initMdpEn,initMdpSt,mdpIrqRegs[0x10/4]);
        if(rc==0) {
            hwVsyncEnabled=1;
        } else {
            mdpIrqRegs[0x10/4]=0u;
            __asm__ volatile("dsb sy" ::: "memory");
            loop->removeEventSource(vsyncIrqEvent);
            OSSafeReleaseNULL(vsyncIrqEvent);
            mdssRegs=nullptr;mdpIrqRegs=nullptr;OSSafeReleaseNULL(mdssIrqMap);
        }
        initDispPm();
    }
    void initDispPm() {
        if(dispPmInited)return;
        dispPmInited=1u;
        uint32_t mask=0x2fu,mmcxVlvl=0x30u;
        if(!PE_parse_boot_argn("elden-disp-pm",&mask,sizeof(mask))) {
            DTEntry chosen=nullptr;const void *prop=nullptr;unsigned int length=0;
            if(SecureDTLookupEntry(nullptr,"/chosen",&chosen)==kSuccess &&
               SecureDTGetProperty(chosen,"elden-disp-pm",&prop,&length)==kSuccess &&
               prop && length==sizeof(uint32_t))memcpy(&mask,prop,sizeof(mask));
        }
        if(!PE_parse_boot_argn("elden-disp-mmcx",&mmcxVlvl,sizeof(mmcxVlvl))) {
            DTEntry chosen=nullptr;const void *prop=nullptr;unsigned int length=0;
            if(SecureDTLookupEntry(nullptr,"/chosen",&chosen)==kSuccess &&
               SecureDTGetProperty(chosen,"elden-disp-mmcx",&prop,&length)==kSuccess &&
               prop && length==sizeof(uint32_t))memcpy(&mmcxVlvl,prop,sizeof(mmcxVlvl));
        }
        if(mmcxVlvl<0x10u)mmcxVlvl=0x10u;
        if(mmcxVlvl>0x100u)mmcxVlvl=0x100u;
        dispPmMask=mask;
        dispSleepMmcxVlvl=mmcxVlvl;
        auto mapReg=[](uint64_t pa,uint32_t len,volatile uint32_t **out)->IOMemoryMap * {
            *out=nullptr;
            IODeviceMemory *m=IODeviceMemory::withRange(pa,len);
            IOMemoryMap *mp=m?m->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
            if(m)m->release();
            if(!mp || !mp->getVirtualAddress() || mp->getLength()<len){OSSafeReleaseNULL(mp);return nullptr;}
            *out=reinterpret_cast<volatile uint32_t *>(mp->getVirtualAddress());
            return mp;
        };
        volatile uint32_t *dsiBase=nullptr;
        dispDsiMap=mapReg(0x0ae94000ull,0x3000u,&dsiBase);
        if(dsiBase && dsiBase[0]==0x20090000u && dsiBase[0x2000/4]==0x20090000u) {
            dispDsi0=dsiBase;
            dispDsi1=dsiBase+(0x2000/4);
        } else {
            OSSafeReleaseNULL(dispDsiMap);
            dispDsi0=nullptr;dispDsi1=nullptr;
        }
        dispCcMap=mapReg(0x0af00000ull,0x10000u,&dispCc);
        dispGccMap=mapReg(0x00127000ull,0x1000u,&dispGcc);
        volatile uint32_t *intf1=mdssRegs?(mdssRegs+(0x36000/4)):nullptr;
        volatile uint32_t *intf2=mdssRegs?(mdssRegs+(0x37000/4)):nullptr;
        IOLog("ELDEN-DISP-PM: init mask=0x%x mmcx=0x%x intf=%#x/%#x dsi_ctrl=%#x/%#x dsi_clk=%#x/%#x dsi_clkst=%#x/%#x dsi_cphy=%#x/%#x mdp_cbcr=%#x ahb_cbcr=%#x gdsc=%#x hf_cbcr=%#x\n",
              dispPmMask,dispSleepMmcxVlvl,
              intf1?intf1[0x26c/4]:0u,intf2?intf2[0x26c/4]:0u,
              dispDsi0?dispDsi0[0x04/4]:0u,dispDsi1?dispDsi1[0x04/4]:0u,
              dispDsi0?dispDsi0[0x11c/4]:0u,dispDsi1?dispDsi1[0x11c/4]:0u,
              dispDsi0?dispDsi0[0x120/4]:0u,dispDsi1?dispDsi1[0x120/4]:0u,
              dispDsi0?dispDsi0[0x2d8/4]:0u,dispDsi1?dispDsi1[0x2d8/4]:0u,
              dispCc?dispCc[0x8010/4]:0u,dispCc?dispCc[0x80b0/4]:0u,
              dispCc?dispCc[0x9000/4]:0u,dispGcc?dispGcc[0x008/4]:0u);
        // One-time read-only Stage 23.0 hardware survey of DSI PHY0/1 and DISP_CC 0x8000..0x80fc.
        volatile uint32_t *phy0=nullptr,*phy1=nullptr;
        IOMemoryMap *phy0Map=mapReg(0x0ae95000ull,0x1000u,&phy0);
        IOMemoryMap *phy1Map=mapReg(0x0ae97000ull,0x1000u,&phy1);
        if(phy0 && phy1) {
            IOLog("ELDEN-DISP-PM: phy0 cfg=%#x/%#x c0=%#x pll=%#x lc0=%#x st=%#x/%#x phy1 cfg=%#x/%#x c0=%#x pll=%#x lc0=%#x st=%#x/%#x\n",
                  phy0[0x10/4],phy0[0x14/4],phy0[0x24/4],phy0[0x3c/4],phy0[0xa0/4],phy0[0x148/4],phy0[0x14c/4],
                  phy1[0x10/4],phy1[0x14/4],phy1[0x24/4],phy1[0x3c/4],phy1[0xa0/4],phy1[0x148/4],phy1[0x14c/4]);
        }
        OSSafeReleaseNULL(phy0Map);OSSafeReleaseNULL(phy1Map);
        if(dispCc) {
            char line[256];
            unsigned at=0;
            for(uint32_t off=0x8000u;off<=0x80fcu;off+=4u) {
                const uint32_t v=dispCc[off/4u];
                if(!v)continue;
                if(at>210u){IOLog("ELDEN-DISP-PM: dispcc%s\n",line);at=0;}
                at+=(unsigned)snprintf(line+at,sizeof(line)-at," %x=%x",off,v);
            }
            if(at)IOLog("ELDEN-DISP-PM: dispcc%s\n",line);
        }
    }
    void stopDispPm() {
        dispDsi0=nullptr;dispDsi1=nullptr;dispCc=nullptr;dispGcc=nullptr;
        OSSafeReleaseNULL(dispDsiMap);
        OSSafeReleaseNULL(dispCcMap);
        OSSafeReleaseNULL(dispGccMap);
        dispPmInited=0u;
    }
    void stopVsyncIrq() {
        stopDispPm();
        if(hwVsyncEnabled) {
            (void)elden_dpu_vsync_irq_mask(true);
            hwVsyncEnabled=0;
        }
        __atomic_store_n(&hwVsyncActive,0u,__ATOMIC_RELEASE);
        if(mdpIrqRegs) {
            mdpIrqRegs[0x10/4]=0u;
            mdpIrqRegs[0x18/4]=0xffffffffu;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if(vsyncIrqEvent) {
            if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(vsyncIrqEvent);
            OSSafeReleaseNULL(vsyncIrqEvent);
        }
        mdssRegs=nullptr;mdpIrqRegs=nullptr;
        OSSafeReleaseNULL(mdssIrqMap);
    }
    static constexpr uint64_t kEldenPanel120PeriodNs=8333061ull;
    static uint64_t panelPeriodNs(unsigned hz) {
        if(!hz)return 0;
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
        if(hz==120u) {
            uint32_t custom=0;
            if(PE_parse_boot_argn("vsync-period-ns",&custom,sizeof(custom)) && custom>=4000000u && custom<=20000000u)
                return custom;
            return kEldenPanel120PeriodNs;
        }
#endif
        return (1000000000ull+(hz/2u))/hz;
    }
    static uint64_t nsToAbsNearest(uint64_t ns) {
        uint64_t ticks=0,nsLo=0,nsHi=0;
        nanoseconds_to_absolutetime(ns,&ticks);
        absolutetime_to_nanoseconds(ticks,&nsLo);
        absolutetime_to_nanoseconds(ticks+1,&nsHi);
        if(nsLo<ns && nsHi>=ns && (nsHi-ns)<(ns-nsLo))++ticks;
        return ticks;
    }
    void startVsync() {
        unsigned hz=native_legacy_refresh_hz();
        if(!hz || hz>240 || !primary || !bootMapping || vsyncTimer)return;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return;
        IOTimerEventSource *timer=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::vsyncFired);
        if(!timer)return;
        if(loop->addEventSource(timer)!=kIOReturnSuccess){timer->release();return;}
        const uint64_t periodNs=panelPeriodNs(hz);
        vsyncInterval=nsToAbsNearest(periodNs);
        hwVsyncPeriodTicks=vsyncInterval;
        vsyncHz=hz;vsyncTimer=timer;native_legacy_vsync_observed(4,hz);
        startVsyncIrq();
        // A client may already have registered: arm under the gate, like the registration does.
        loop->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->armVsync();return kIOReturnSuccess;
        },this);
    }
    void stopVsync() {
        stopVsyncIrq();
        if(!vsyncTimer)return;
        vsyncTimer->cancelTimeout();
        if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(vsyncTimer);
        OSSafeReleaseNULL(vsyncTimer);vsyncArmed=false;
    }
    void setDisplaySleepGated(bool sleeping) {
        constexpr uint32_t kMdpVsyncMask=(1u<<27)|(1u<<26)|(1u<<28); // 0x1c000000
        // Hardware + mainline dispcc-sm8750.c verified active display branch CBCRs (slave->master, leaf->parent).
        static constexpr uint32_t kDispCcExtraOffs[9]={
            0x8008u, // disp_cc_mdss_pclk1_clk
            0x8004u, // disp_cc_mdss_pclk0_clk
            0x8040u, // disp_cc_mdss_byte1_intf_clk
            0x803cu, // disp_cc_mdss_byte1_clk
            0x8038u, // disp_cc_mdss_byte0_intf_clk
            0x8034u, // disp_cc_mdss_byte0_clk
            0x8048u, // disp_cc_mdss_esc1_clk
            0x8044u, // disp_cc_mdss_esc0_clk
            0x8030u, // disp_cc_mdss_vsync_clk
        };
        volatile uint32_t *intf1=mdssRegs?(mdssRegs+(0x36000/4)):nullptr;
        volatile uint32_t *intf2=mdssRegs?(mdssRegs+(0x37000/4)):nullptr;
        if(sleeping) {
            if(__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE))return;
            const uint64_t t0=nowUs();
            __atomic_store_n(&displaySleeping,1u,__ATOMIC_RELEASE);
            if(mdpIrqRegs && hwVsyncEnabled && !__atomic_load_n(&hwVsyncFaulted,__ATOMIC_ACQUIRE)) {
                mdpIrqRegs[0x10/4]=0u;
                mdpIrqRegs[0x18/4]=kMdpVsyncMask;
                __asm__ volatile("dsb sy" ::: "memory");
                (void)elden_dpu_vsync_irq_mask(true);
            }
            for(unsigned i=0;i<200u && __atomic_load_n(&mdssIsrActive,__ATOMIC_ACQUIRE)!=0u;++i)IODelay(10);
            if(vsyncTimer && vsyncArmed){vsyncTimer->cancelTimeout();vsyncArmed=false;}
            // Drain any in-flight CTL0 flush cleanly BEFORE stopping INTF1/2 timing engines.
            if(dflipOn) {
                if(dfPending.valid && mdp) {
                    for(unsigned i=0;i<200u && (mdp[kCtlFlush/4]&0x3u);++i)IODelay(100);
                    dflipLatchTick();
                }
            } else if(latchRequest && mdp) {
                for(unsigned i=0;i<200u && (mdp[kCtlFlush/4]&0x3u);++i)IODelay(100);
                latchTick();
            }
            // Unconditionally cancel display timers and disarm AVR before any clock/rail gating.
            if(dpuAvrActive && mdp) {
                mdp[(0x35000u+0x270u)/4]=0u;
                mdp[(0x36000u+0x270u)/4]=0u;
                __asm__ volatile("dsb sy" ::: "memory");
                mdp[0x15110u/4]=0x6u;
                mdp[kCtlFlush/4]=(1u<<31);
                __asm__ volatile("dsb sy" ::: "memory");
                dpuAvrActive=false;
                dpuAvrWant60=false;
                __atomic_store_n(&dpuAvrActiveFlag,0u,__ATOMIC_RELEASE);
            }
            dpuAvrPrimed=false;
            __atomic_store_n(&fenceWaiting,0u,__ATOMIC_RELEASE);
            if(latchTimer)latchTimer->cancelTimeout();
            if(fenceTimer)fenceTimer->cancelTimeout();

            uint32_t doneMask=0u;
            uint32_t intfSt1=0u,intfSt2=0u,dsiSt0=0u,dsiSt1=0u,ulpsSt0=0u,ulpsSt1=0u;
            uint32_t mdpCbcrPre=0u,mdpCbcrPost=0u,hfCbcrPre=0u,hfCbcrPost=0u,extraOffMask=0u;
            int mm0Rc=0,mmcxRc=0;
            const uint32_t pmMask=dispPmMask;
            if((pmMask&0x01u) && intf1 && intf2 && dispDsi0 && dispDsi1) {
                // Prevent any concurrent MMIO caller (applyColor, capture, FrameInfo) from touching MDSS/MDP.
                __atomic_store_n(&dispHwCollapsed,1u,__ATOMIC_RELEASE);
                __asm__ volatile("dsb sy" ::: "memory");
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
                if(colorLock){IOLockLock(colorLock);IOLockUnlock(colorLock);}
#endif
                // Stage 23A: stop INTF2 then INTF1 timing engines -> halts 1904x3040@120Hz DDR scanout.
                intf2[0]=0u;
                intf1[0]=0u;
                __asm__ volatile("dsb sy" ::: "memory");
                bool intfStopped=false;
                for(unsigned i=0;i<250u;++i) {
                    intfSt1=intf1[0x26c/4];
                    intfSt2=intf2[0x26c/4];
                    if(((intfSt1|intfSt2)&1u)==0u){intfStopped=true;break;}
                    IODelay(100);
                }
                if(!intfStopped) {
                    // Fail safe: restore INTF1/2 and keep soft sleep.
                    const boolean_t prevIrq=ml_set_interrupts_enabled(FALSE);
                    intf1[0]=1u;intf2[0]=1u;
                    __asm__ volatile("dsb sy" ::: "memory");
                    (void)ml_set_interrupts_enabled(prevIrq);
                    __atomic_store_n(&dispHwCollapsed,0u,__ATOMIC_RELEASE);
                    IOLog("ELDEN-DISP-PM: sleep=1 ABORT intf-stop-timeout st=%#x/%#x\n",intfSt1,intfSt2);
                } else {
                    // Stop bonded DSI video mode engines: SLAVE DSI1 before MASTER DSI0 (keep DSI_EN & CMD_MODE_EN).
                    dispSavedDsi1Ctrl=dispDsi1[0x04/4];
                    dispSavedDsi0Ctrl=dispDsi0[0x04/4];
                    dispDsi1[0x04/4]=dispSavedDsi1Ctrl&~2u;
                    __asm__ volatile("dsb sy" ::: "memory");
                    dispDsi0[0x04/4]=dispSavedDsi0Ctrl&~2u;
                    __asm__ volatile("dsb sy" ::: "memory");
                    for(unsigned i=0;i<200u;++i) {
                        dsiSt1=dispDsi1[0x08/4];
                        dsiSt0=dispDsi0[0x08/4];
                        if(((dsiSt0|dsiSt1)&8u)==0u)break;
                        IODelay(100);
                    }
                    doneMask|=0x01u;
                    // Stage 23C (bit 0x10): C-PHY 3-trio data-lane ULPS (mask 0x07, NEVER BIT(4) clock lane!)
                    // Must execute while DSI_CLK_CTRL and DISP_CC byte/esc clocks are still ON (slave DSI1 first).
                    if(pmMask&0x10u) {
                        const uint32_t lc1=dispDsi1[0x0ac/4]&(1u<<24);
                        const uint32_t lc0=dispDsi0[0x0ac/4]&(1u<<24);
                        dispDsi1[0x0ac/4]=lc1|0x07u;
                        __asm__ volatile("dsb sy" ::: "memory");
                        dispDsi0[0x0ac/4]=lc0|0x07u;
                        __asm__ volatile("dsb sy" ::: "memory");
                        IODelay(120);
                        ulpsSt0=dispDsi0[0x0a8/4];
                        ulpsSt1=dispDsi1[0x0a8/4];
                        if(((ulpsSt0&0x0700u)==0u) && ((ulpsSt1&0x0700u)==0u)) {
                            doneMask|=0x10u;
                        } else {
                            // Fail safe: force stop state before clearing ULPS request so data lane 0 stays ready for LP CMD DMA.
                            dispDsi0[0x0ac/4]=lc0|0x070000u;
                            dispDsi1[0x0ac/4]=lc1|0x070000u;
                            __asm__ volatile("dsb sy" ::: "memory");
                            dispDsi0[0x0ac/4]=lc0;
                            dispDsi1[0x0ac/4]=lc1;
                            __asm__ volatile("dsb sy" ::: "memory");
                        }
                    }
                    // Stage 23B/23C: gate DSI_CLK_CTRL (+0x11c, NEVER +0x118!), extra DISP_CC CBCRs, MDP_CBCR, GCC_DISP_HF_AXI.
                    // Keep MDSS_GDSCR (0x9000) and DISP_CC_MDSS_AHB_CBCR (0x80b0) ON for 100% state retention.
                    if((pmMask&0x02u) && dispCc && dispGcc) {
                        dispSavedDsi1Clk=dispDsi1[0x11c/4];
                        dispSavedDsi0Clk=dispDsi0[0x11c/4];
                        dispDsi1[0x11c/4]=0u;
                        __asm__ volatile("dsb sy" ::: "memory");
                        dispDsi0[0x11c/4]=0u;
                        __asm__ volatile("dsb sy" ::: "memory");

                        if(pmMask&0x20u) {
                            uint32_t savedEx=0u;
                            for(unsigned k=0;k<9u;++k) {
                                const uint32_t off=kDispCcExtraOffs[k];
                                const uint32_t v=dispCc[off/4u];
                                if(v&1u) {
                                    savedEx|=(1u<<k);
                                    dispCc[off/4u]=v&~1u;
                                    __asm__ volatile("dsb sy" ::: "memory");
                                    for(unsigned i=0;i<100u;++i) {
                                        if(dispCc[off/4u]&0x80000000u){extraOffMask|=(1u<<k);break;}
                                        IODelay(10);
                                    }
                                }
                            }
                            dispSavedExtraMask=savedEx;
                            if(savedEx)doneMask|=0x20u;
                        }

                        mdpCbcrPre=dispCc[0x8010/4];
                        dispCc[0x8010/4]=mdpCbcrPre&~1u;
                        __asm__ volatile("dsb sy" ::: "memory");
                        for(unsigned i=0;i<200u;++i) {
                            mdpCbcrPost=dispCc[0x8010/4];
                            if(mdpCbcrPost&0x80000000u)break;
                            IODelay(10);
                        }

                        hfCbcrPre=dispGcc[0x008/4];
                        dispGcc[0x008/4]=hfCbcrPre&~1u;
                        __asm__ volatile("dsb sy" ::: "memory");
                        for(unsigned i=0;i<200u;++i) {
                            hfCbcrPost=dispGcc[0x008/4];
                            if(hfCbcrPost&0x80000000u)break;
                            IODelay(10);
                        }
                        doneMask|=0x02u;
                    }
                    if((pmMask&0x04u) && &elden_disp_mm0_set) {
                        mm0Rc=elden_disp_mm0_set(0);
                        if(mm0Rc==0)doneMask|=0x04u;
                    }
                    if((pmMask&0x08u) && (doneMask&0x02u) && &elden_mmcx_set_vote) {
                        const uint32_t vlvl=(dispSleepMmcxVlvl>=0x10u && dispSleepMmcxVlvl<=0x100u)?dispSleepMmcxVlvl:0x40u;
                        mmcxRc=elden_mmcx_set_vote(1u,vlvl);
                        if(mmcxRc==0)doneMask|=0x08u;
                    }
                }
            }
            dispStateMask=doneMask;
            ++dispSleepCount;
            IOLog("ELDEN-DISP-PM: sleep=1 n=%u st=0x%x intf=%#x/%#x dsi_st=%#x/%#x ulps=%#x/%#x ex_off=0x%x mdp=%#x->%#x hf=%#x->%#x mm0=%d mmcx=%d(v=0x%x) us=%llu\n",
                  dispSleepCount,doneMask,intfSt1,intfSt2,dsiSt0,dsiSt1,ulpsSt0,ulpsSt1,extraOffMask,
                  mdpCbcrPre,mdpCbcrPost,hfCbcrPre,hfCbcrPost,
                  mm0Rc,mmcxRc,dispSleepMmcxVlvl,(unsigned long long)(nowUs()-t0));
            IOLog("ELDEN-VSYNC-IRQ: sleep=1 mdp_en=0 df_pend=%u df_ready=%u latch_irq=%u latch_poll=%u fence_irq=%u\n",
                  unsigned(dfPending.valid),unsigned(dfReady.valid),
                  __atomic_load_n(&latchIrqHits,__ATOMIC_RELAXED),
                  __atomic_load_n(&latchTimerPolls,__ATOMIC_RELAXED),
                  __atomic_load_n(&fenceIrqWakes,__ATOMIC_RELAXED));
            return;
        }
        if(!__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE))return;
        if(&elden_cpugov_wake_kick)elden_cpugov_wake_kick();
        const uint64_t t0=nowUs();
        const uint32_t wasMask=dispStateMask;
        int mmcxRc=0,mm0Rc=0;
        uint32_t hfCbcrPost=0u,mdpCbcrPost=0u,extraOnMask=0u,ulpsExitSt0=0u,ulpsExitSt1=0u;
        uint32_t intfSt1=0u,intfSt2=0u,line1=0u,line2=0u,fc1=0u,fc2=0u;
        bool intfResumed=true;
        // Strict reverse wake order: mmcx NOM -> MM0 -> GCC_DISP_HF_AXI -> DISP_CC_MDP -> extra DISP_CC CBCRs ->
        // DSI0/1 clk -> C-PHY ULPS exit (DSI0 then DSI1) -> DSI0/1 ctrl -> INTF1/2.
        if((wasMask&0x08u) && &elden_mmcx_set_vote)
            mmcxRc=elden_mmcx_set_vote(1u,0x100u);
        if((wasMask&0x04u) && &elden_disp_mm0_set)
            mm0Rc=elden_disp_mm0_set(1);
        if((wasMask&0x02u) && dispGcc && dispCc && dispDsi0 && dispDsi1) {
            dispGcc[0x008/4]=dispGcc[0x008/4]|1u;
            __asm__ volatile("dsb sy" ::: "memory");
            for(unsigned i=0;i<500u;++i) {
                hfCbcrPost=dispGcc[0x008/4];
                if(!(hfCbcrPost&0x80000000u))break;
                IODelay(10);
            }
            dispCc[0x8010/4]=dispCc[0x8010/4]|1u;
            __asm__ volatile("dsb sy" ::: "memory");
            for(unsigned i=0;i<500u;++i) {
                mdpCbcrPost=dispCc[0x8010/4];
                if(!(mdpCbcrPost&0x80000000u))break;
                IODelay(10);
            }
            if(wasMask&0x20u) {
                for(int k=8;k>=0;--k) {
                    if(!(dispSavedExtraMask&(1u<<unsigned(k))))continue;
                    const uint32_t off=kDispCcExtraOffs[k];
                    dispCc[off/4u]=dispCc[off/4u]|1u;
                    __asm__ volatile("dsb sy" ::: "memory");
                    for(unsigned i=0;i<200u;++i) {
                        if(!(dispCc[off/4u]&0x80000000u)){extraOnMask|=(1u<<unsigned(k));break;}
                        IODelay(10);
                    }
                }
                dispSavedExtraMask=0u;
            }
            dispDsi0[0x11c/4]=dispSavedDsi0Clk?dispSavedDsi0Clk:0x23fu;
            __asm__ volatile("dsb sy" ::: "memory");
            dispDsi1[0x11c/4]=dispSavedDsi1Clk?dispSavedDsi1Clk:0x23fu;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if((wasMask&0x10u) && dispDsi0 && dispDsi1) {
            // Exit C-PHY 3-trio ULPS (MASTER DSI0 before SLAVE DSI1) per QCOM dsi_ctrl_hw_cmn_ulps_exit().
            const uint32_t e0=dispDsi0[0x0b4/4]&0x011111u;
            const uint32_t e1=dispDsi1[0x0b4/4]&0x011111u;
            if(e0)dispDsi0[0x0b4/4]=e0;
            if(e1)dispDsi1[0x0b4/4]=e1;
            const uint32_t p0=dispDsi0[0x0ac/4]&(1u<<24);
            const uint32_t p1=dispDsi1[0x0ac/4]&(1u<<24);
            dispDsi0[0x0ac/4]=p0|0x0700u;
            __asm__ volatile("dsb sy" ::: "memory");
            dispDsi1[0x0ac/4]=p1|0x0700u;
            __asm__ volatile("dsb sy" ::: "memory");
            IODelay(1050); // MIPI T_WAKEUP >= 1 ms
            dispDsi0[0x0ac/4]=p0|0x070000u; // force stop state
            dispDsi1[0x0ac/4]=p1|0x070000u;
            __asm__ volatile("dsb sy" ::: "memory");
            dispDsi0[0x0ac/4]=p0;
            dispDsi1[0x0ac/4]=p1;
            __asm__ volatile("dsb sy" ::: "memory");
            ulpsExitSt0=dispDsi0[0x0a8/4];
            ulpsExitSt1=dispDsi1[0x0a8/4];
        }
        if((wasMask&0x01u) && dispDsi0 && dispDsi1 && intf1 && intf2) {
            // Restore MASTER DSI0 before SLAVE DSI1; clear W1C DSI_INT_CTRL with all masks=0.
            dispDsi0[0x04/4]=dispSavedDsi0Ctrl?dispSavedDsi0Ctrl:0x77u;
            __asm__ volatile("dsb sy" ::: "memory");
            dispDsi1[0x04/4]=dispSavedDsi1Ctrl?dispSavedDsi1Ctrl:0x77u;
            __asm__ volatile("dsb sy" ::: "memory");
            dispDsi0[0x110/4]=0x01010001u;
            dispDsi1[0x110/4]=0x01010001u;
            __asm__ volatile("dsb sy" ::: "memory");
            // Enable SLAVE INTF2 before MASTER INTF1 back-to-back with IRQs disabled
            // (matches Linux dpu_encoder.c slave-before-master bonded video timing lock).
            const boolean_t prevIrq=ml_set_interrupts_enabled(FALSE);
            intf2[0]=1u;
            intf1[0]=1u;
            __asm__ volatile("dsb sy" ::: "memory");
            (void)ml_set_interrupts_enabled(prevIrq);
            intfResumed=false;
            for(unsigned i=0;i<250u;++i) {
                intfSt1=intf1[0x26c/4];
                intfSt2=intf2[0x26c/4];
                if((intfSt1&1u) && (intfSt2&1u)){intfResumed=true;break;}
                IODelay(100);
            }
            const uint32_t line1a=intf1[0x0b0/4]&0xffffu;
            line2=intf2[0x0b0/4]&0xffffu;
            const uint32_t line1b=intf1[0x0b0/4]&0xffffu;
            line1=(line1a==line1b)?line1a:line1b;
            fc1=intf1[0x0ac/4];
            fc2=intf2[0x0ac/4];
            if(!intfResumed)++dispWakeFailCount;
        }
        dispStateMask=0u;
        ++dispWakeCount;
        __atomic_store_n(&dispHwCollapsed,0u,__ATOMIC_RELEASE);
        __asm__ volatile("dsb sy" ::: "memory");
        // Reset hwVsyncPrevAbs before re-enabling MDP_INTR_EN so sleep duration never pollutes hwVsyncDtMax.
        hwVsyncPrevAbs=0;
        __atomic_store_n(&hwIrqSpuriousStreak,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&displaySleeping,0u,__ATOMIC_RELEASE);
        if(mdpIrqRegs && hwVsyncEnabled && !__atomic_load_n(&hwVsyncFaulted,__ATOMIC_ACQUIRE)) {
            mdpIrqRegs[0x18/4]=kMdpVsyncMask;
            __asm__ volatile("dsb sy" ::: "memory");
            mdpIrqRegs[0x10/4]=kMdpVsyncMask;
            __asm__ volatile("dsb sy" ::: "memory");
            (void)elden_dpu_vsync_irq_mask(false);
        }
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
        if(__atomic_exchange_n(&colorPendingOnWake,0u,__ATOMIC_ACQ_REL) && colorLock) {
            IOLockLock(colorLock);
            applyColor();
            IOLockUnlock(colorLock);
        }
#endif
        armVsync();
        if(dflipOn) {
            if(dfPending.valid && latchTimer)latchTimer->setTimeoutUS(latchPollIntervalUs(true));
            else if(!dfPending.valid && dfReady.valid) {
                const DflipFrame n=dfReady;dfReady={};
                native_legacy_dflip_pipe[1]=native_legacy_dflip_pipe[1]+1;
                dflipFlipNow(n);
            }
            if(fenceFor && !dfReady.valid && !dfCopy.valid)transferred=false;
            else dflipUpdateTransferred();
        }
        kickSwapQueue();
        IOLog("ELDEN-DISP-PM: sleep=0 n=%u was=0x%x ok=%u fail=%u intf=%#x/%#x line=%u/%u fc=%u/%u ex_on=0x%x ulps_ex=%#x/%#x mdp=%#x hf=%#x mm0=%d mmcx=%d us=%llu\n",
              dispWakeCount,wasMask,unsigned(intfResumed),dispWakeFailCount,intfSt1,intfSt2,
              line1,line2,fc1,fc2,extraOnMask,ulpsExitSt0,ulpsExitSt1,mdpCbcrPost,hfCbcrPost,mm0Rc,mmcxRc,(unsigned long long)(nowUs()-t0));
        IOLog("ELDEN-VSYNC-IRQ: sleep=0 mdp_en=%#x df_pend=%u df_ready=%u\n",
              mdpIrqRegs?mdpIrqRegs[0x10/4]:0u,unsigned(dfPending.valid),unsigned(dfReady.valid));
    }
public:
    void setDisplaySleep(bool sleeping) {
        if(IOWorkLoop *loop=getWorkLoop()) {
            loop->runAction([](OSObject *owner,void *flag,void *,void *,void *)->IOReturn {
                static_cast<NativeLegacyDisplay *>(owner)->setDisplaySleepGated(flag!=nullptr);
                return kIOReturnSuccess;
            },this,sleeping?this:nullptr);
        } else {
            setDisplaySleepGated(sleeping);
        }
    }

    // Lock-free touch-down wake hook called from EldenTouchProbe / EldenTouchService on touch-down.
    // Records the latest hardware DPU VSync timestamp after >100 ms display idle and wakes vsyncIrqEvent
    // when safe (60->120 Hz AVR exit or legacy type-5 VSync clients).
    // Audit constraint (24B156 IOMobileFramebufferLegacy):
    //   - Legacy type-5 VSync (native_legacy_vsync_notify @ 0xfffffe000a2e6730) is pure notification with
    //     zero swap/CAImageQueue coupling and is safe without a swap when vsyncWanted() is true.
    //   - Type-3 FrameInfo ({1, swapID, pres}) is strictly paired 1:1 with completeCurrentSwap()'s swapID
    //     in stock IOMFB / QuartzCore IOMFBDisplay and MUST NOT be synthesized without a real swap;
    //     reporting the exact hardware period (8,333,061 ns) in getRefreshAttributes() minimizes idle
    //     CADisplayTimer phase drift until the first latched wake swap publishes real FrameInfo.
    void noteTouchWake() {
        const uint64_t now=nowUs();
        const uint64_t prevWake=__atomic_load_n(&touchWakeAtUs,__ATOMIC_RELAXED);
        if(prevWake && now>=prevWake && (now-prevWake)<10000ull)return;
        __atomic_store_n(&touchWakeAtUs,now,__ATOMIC_RELEASE);
        __atomic_fetch_add(&native_legacy_dflip_pipe[8],1ull,__ATOMIC_RELAXED);
        if(__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE) ||
           __atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE))return;
        const uint64_t lastFlip=__atomic_load_n(&dpuAvrLastFlipUs,__ATOMIC_RELAXED);
        const bool afterIdle=!lastFlip || (now>=lastFlip && (now-lastFlip)>=100000ull);
        if(!afterIdle)return;
        __atomic_fetch_add(&native_legacy_dflip_pipe[9],1ull,__ATOMIC_RELAXED);
        uint64_t vsAbs=0,vsCont=0;
        for(unsigned tries=0;tries<4;++tries) {
            const uint32_t s0=__atomic_load_n(&hwVsyncSeq,__ATOMIC_ACQUIRE);
            if(s0&1u)continue;
            vsAbs=__atomic_load_n(&hwVsyncAbs,__ATOMIC_RELAXED);
            vsCont=__atomic_load_n(&hwVsyncCont,__ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if(__atomic_load_n(&hwVsyncSeq,__ATOMIC_RELAXED)==s0)break;
        }
        if(vsAbs)__atomic_store_n(&touchWakeVsyncAbs,vsAbs,__ATOMIC_RELEASE);
        if(vsCont)__atomic_store_n(&touchWakeVsyncCont,vsCont,__ATOMIC_RELEASE);
        __atomic_store_n(&touchWakePending,1u,__ATOMIC_RELEASE);
        if(vsyncIrqEvent && (__atomic_load_n(&dpuAvrActiveFlag,__ATOMIC_ACQUIRE) || vsyncWanted())) {
            vsyncIrqEvent->interruptOccurred(nullptr,nullptr,0);
        }
    }

    IOReturn setScanoutProbeHold(bool hold)
    {
        auto *loop = getWorkLoop();
        if (!loop)
            return kIOReturnNotReady;
        auto action = [](OSObject *owner, void *flag, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<NativeLegacyDisplay *>(owner);
            if (flag) {
                if (!self->primary || !self->logicalPM || !self->bootMapping || self->directOn ||
                    self->transferred || self->gpuRequest || self->kicking || gScanoutProbeOwner || self->usesBondedScanout())
                    return kIOReturnBusy;
                const uint64_t offers = __atomic_load_n(&native_gop_gpu_offers, __ATOMIC_ACQUIRE);
                const uint64_t completions = __atomic_load_n(&native_gop_gpu_completions, __ATOMIC_ACQUIRE);
                // Completion status is recorded after the owner's GPU wait.
                // Count only a clean history because cancellation can clear
                // gpuRequest before the device has stopped touching the GOP.
                if (!offers || offers != completions ||
                    __atomic_load_n(&native_gop_gpu_failures, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&native_gop_gpu_abandoned, __ATOMIC_ACQUIRE))
                    return kIOReturnBusy;
                gScanoutProbeOwner = self;
            } else {
                if (gScanoutProbeOwner != self)
                    return kIOReturnNotOpen;
                gScanoutProbeOwner = nullptr;
                self->kickSwapQueue();
            }
            return kIOReturnSuccess;
        };
        return loop->runAction(action, this, hold ? this : nullptr);
    }

    void gpuFlipQueued(uint64_t ticket, uint32_t slot)
    {
        EldenScanoutQueue::Ticket queued{ticket, slot};
        if (auto *loop = getWorkLoop()) {
            loop->runAction([](OSObject *owner, void *data, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<NativeLegacyDisplay *>(owner);
                const auto &t = *static_cast<const EldenScanoutQueue::Ticket *>(data);
                if (self->dflipOn) self->dflipCopyQueued(t.id, t.slot);
                else self->retireBondedProducer(t);
                return kIOReturnSuccess;
            }, this, &queued);
        }
    }

    void gpuFlipComplete(uint64_t ticket, uint32_t slot, int status, bool mayStillWrite)
    {
        struct Args { uint64_t ticket; uint32_t slot; int status; bool uncertain; };
        Args args{ticket, slot, status, mayStillWrite};
        if (auto *loop = getWorkLoop()) {
            loop->runAction([](OSObject *owner, void *data, void *, void *, void *) -> IOReturn {
                const auto &a = *static_cast<const Args *>(data);
                auto *self = static_cast<NativeLegacyDisplay *>(owner);
                if (self->dflipOn) self->dflipCopyDone(a.ticket, a.slot, a.status, a.uncertain);
                else self->finishBondedWrite({a.ticket, a.slot}, self->flipGpuRequest, a.status, a.uncertain);
                return kIOReturnSuccess;
            }, this, &args);
        }
    }

    unsigned scanoutTraceCopy(EldenScanoutRecord *out, unsigned capacity, uint64_t *written)
    {
        struct Args { EldenScanoutRecord *out; unsigned capacity, count; uint64_t *written; };
        Args args{out, capacity, 0, written};
        if (auto *loop = getWorkLoop()) {
            loop->runAction([](OSObject *, void *data, void *, void *, void *) -> IOReturn {
                auto &a = *static_cast<Args *>(data);
                a.count = elden_scanout_trace_snapshot(a.out, a.capacity, a.written);
                return kIOReturnSuccess;
            }, this, &args);
        }
        return args.count;
    }

    // Called by the GPU client's completion (any thread): the swap is finished on the framebuffer's work loop.
    void gpuComplete(int status) {
        struct Args {NativeLegacyDisplay *display;int status;} args={this,status};
        IOWorkLoop *loop=getWorkLoop();
        auto action=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
            Args *a=static_cast<Args *>(a0);a->display->finishGpuSwap(a->status);return kIOReturnSuccess;
        };
        if(loop)loop->runAction(action,this,&args);else finishGpuSwap(status);
    }
    void free() override {stopBondedScanout();stopVsync();if(logicalPM){PMstop();logicalPM=false;}primary=false;OSSafeReleaseNULL(bootMapping);IOMobileFramebufferLegacy::free();}
    void stop(IOService *provider) override {
        if (gScanoutProbeOwner == this) gScanoutProbeOwner = nullptr;
        stopBondedScanout();
        stopVsync();
        transferred=false;for(unsigned i=0;i<8;++i){validated[i]=nullptr;validatedAt[i]=0;validatedKickAt[i]=0;validatedSeq[i]=0;validatedFence[i]=0;validatedFenceValid[i]=0;}gpuRequest=nullptr;gpuRetired=false;
        directToBoot();latchRequest=nullptr;pendingSlot=-1;
        __atomic_store_n(&dfAwait,false,__ATOMIC_RELEASE);
        dfPending={};dfReady={};dfCopy={};dflipResetSuperseded();dflipOn=false;
        fenceFor=nullptr;fenceTarget=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;
        __atomic_store_n(&fenceWaiting,0u,__ATOMIC_RELEASE);
        if(fenceIrqRegistered && &adreno830_register_display_fence_hook){adreno830_register_display_fence_hook(nullptr);fenceIrqRegistered=false;}
        if(__atomic_load_n(&gDirectDisplay,__ATOMIC_ACQUIRE)==this)__atomic_store_n(&gDirectDisplay,nullptr,__ATOMIC_RELEASE);
        if(fenceIrqEvent){if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(fenceIrqEvent);OSSafeReleaseNULL(fenceIrqEvent);}
        if(fenceTimer){fenceTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(fenceTimer);OSSafeReleaseNULL(fenceTimer);}
        if(latchTimer){latchTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(latchTimer);OSSafeReleaseNULL(latchTimer);}
        directOn=false;
        if(logicalPM){PMstop();logicalPM=false;}
        primary=false;IOMobileFramebufferLegacy::stop(provider);OSSafeReleaseNULL(bootMapping);
    }
    // The panel is already lit by the firmware's GOP framebuffer, which is the one thing the original code's power-state word (the "powered" word
    // of the state pair) is meant to say; the platform subclass that normally writes it is not part of this
    // port, so without it the user client's wait (selector 6) answers kIOReturnBusy forever and the compositor never presents. This is the
    // original state setter (the virtual the original code calls with this same request shape) with only the powered word named.
    void announcePoweredByFirmware() {
        OriginalLegacyStateRequest request={1,0,0,1,1,{}};
        applyStateRequest(&request,false);
    }
#if defined(NATIVE_LEGACY_ELDEN_LCD_DIAGNOSTIC) && NATIVE_LEGACY_ELDEN_LCD_DIAGNOSTIC
    IOReturn eldenRequestDisplayPower(uint32_t state,void *options) override {
        IOReturn status=IOMobileFramebufferLegacy::eldenRequestDisplayPower(state,options);
        if(primary)elden_lcd_24b156_display_power(state,status);
        return status;
    }
    int applyStateRequest(OriginalLegacyStateRequest *request,bool gated) override {
        if(!primary || !request || !elden_lcd_24b156_trace_enabled())
            return IOMobileFramebufferLegacy::applyStateRequest(request,gated);
        const uint32_t skipRequested=request->skipRequested,requested=request->requested;
        const uint32_t skipPowered=request->skipPowered,powered=request->powered;
        const int status=IOMobileFramebufferLegacy::applyStateRequest(request,gated);
        elden_lcd_24b156_trace_state_request(skipRequested,requested,skipPowered,powered,gated,status);
        return status;
    }
#endif
    bool start(IOService *provider) override {
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
        fiCompletion=nullptr;
#endif
        if(!startDisplay(provider))return false;
        publishOneLayer();
        startVsync();startDirect();return true;
    }
    // CoreAnimation reads how many layers the display scans out from IOMFBNumLayers (MaxNumLayers). Without the property it may hand a
    // full-screen layer (an app's Metal layer) to the display as a detached layer of its own, copied through the IOSurfaceAccelerator
    // scaler, which does not exist here (backboardd aborts: "Failed to create IOSurfaceAccelerator"). This display scans out one layer.
    void publishOneLayer() {
        OSDictionary *layers=OSDictionary::withCapacity(1);
        OSNumber *count=OSNumber::withNumber(1ULL,32);
        if(layers && count && layers->setObject("MaxNumLayers",count))setProperty("IOMFBNumLayers",layers);
        OSSafeReleaseNULL(count);OSSafeReleaseNULL(layers);
    }
    bool startDisplay(IOService *provider) {
        if(!IOMobileFramebufferLegacy::start(provider))return false;
        startColor();
        if(!native_legacy_swap_ring)native_legacy_swap_ring=(volatile uint64_t (*)[4])IOMallocZero(sizeof(uint64_t)*4*4096);
        if(!native_legacy_ring) {
            const uint32_t cap=65536;
            volatile uint64_t (*memory)[2]=(volatile uint64_t (*)[2])IOMallocZero(sizeof(uint64_t)*2*cap);
            if(memory) {native_legacy_ring=memory;native_legacy_ring_cap=cap;}
        }
        if(primary && bootMapping)announcePoweredByFirmware();
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-pm",&enabled,sizeof(enabled));
        if(!enabled)return true;
        unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
        if(enabled!=1 || phase!=4 || !provider || !bootMapping || !primary) {
            native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;
        }
        // Actual IOKit PM lifecycle for logical scanout scheduling only. GOP
        // provides no panel power switch: neither state advertises physical
        // power output, power control or a hardware power transition.
        static IOPMPowerState states[2]={};
        states[0].version=states[1].version=1;
        states[1].capabilityFlags=kIOPMDeviceUsable;
        PMinit();logicalPM=initialized;
        if(!logicalPM){native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;}
        provider->joinPMtree(this);
        IOReturn status=registerPowerDriver(this,states,2);native_legacy_pm_observed(1,status,0);
        if(status==kIOReturnSuccess){status=changePowerStateToPriv(1);native_legacy_pm_observed(2,status,1);}
        if(status!=kIOReturnSuccess){PMstop();logicalPM=false;IOMobileFramebufferLegacy::stop(provider);return false;}
        return true;
    }
    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {
        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        if(ordinal>1 || !bootMapping){native_legacy_pm_observed(3,kIOReturnUnsupported,ordinal);return kIOReturnUnsupported;}
        native_legacy_pm_observed(3,kIOReturnSuccess,ordinal);
        IOReturn status=IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        native_legacy_pm_observed(4,status,ordinal);return status;
    }
    // The explicit offline system-client experiment publishes only the real
    // GOP mode. Unknown backend calls retain their stop-with-caller guards.
    void registerService(IOOptionBits options=0) override {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-register",&enabled,sizeof(enabled));
        if(enabled!=1)native_legacy_backend_guard(84,this,__builtin_return_address(0));
        // Nothing in the family publishes IOMFBDisplayRefresh (its platform subclass does), and without it the render server keeps its own
        // 1/60 s heartbeat (int-210: refresh=0). Publish it before any client can find the display, only when vsync asks for more.
        unsigned hz=native_legacy_refresh_hz();
        if(primary && hz>60 && hz<=240)native_legacy_set_refresh_properties(this);
        IOService::registerService(options);native_legacy_registration_observed(this);
    }
    bool isMainDisplay() override {return primary;}
    // The render server paces its display timer by the minimum refresh interval in IOMFBDisplayRefresh (int-209: no vsync client ever
    // registered, frames came every 16.7 ms), and the generic slot 301 fixes it at 1/60 s. With vsync=<Hz> it reports the panel's
    // own rate instead; the maximum interval and the step keep the original values. Words in 32.32 seconds, then their mach times.
    // The original maximum interval is 1/24 s (int-240), which offers the render server a 24 to vsync Hz range. The panel has no
    // variable refresh, so vsync-fixed=1 reports the maximum interval equal to the minimum: one fixed rate.
    bool getRefreshAttributes(uint64_t *words,bool fixed) override {
        if(!IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed) || !words)return false;
        unsigned hz=native_legacy_refresh_hz();
        if(hz<=60 || hz>240)return true;
        unsigned locked=0;PE_parse_boot_argn("vsync-fixed",&locked,sizeof(locked));
        const uint64_t periodNs=panelPeriodNs(hz);
        // 32.32 fixed-point seconds rounded to nearest LSB + nearest Mach tick to match hardware panel period
        // (8,333,061 ns at 120 Hz -> 35790224 vs truncated 35791394, eliminating +32.7 us/s idle drift).
        const uint64_t interval=uint64_t(((__uint128_t(periodNs)<<32)+500000000ull)/1000000000ull);
        const uint64_t machTime=nsToAbsNearest(periodNs);
        words[0]=interval;words[1]=machTime;
        if(fixed || locked==1){words[2]=interval;words[3]=machTime;}
        native_legacy_vsync_observed(5,hz);
        return true;
    }
    // A swap the client submitted while the previous one was still on its way (transferred) is not kicked by the family again: without the
    // re-kick after each retirement it waited for the next submission (int-143: every offer came one frame late, a still screen showed the
    // previous frame until the user touched it again). A retirement inside a kick only asks the running kick to loop.
    bool kicking=false,rekick=false;
    void kickSwapQueue() override {
        armVsync();
        if (gScanoutProbeOwner == this) return;
        if(kicking){rekick=true;return;}
        kicking=true;
        do {
            rekick=false;
            kickOnce();
            gpuBypass=false;
        } while(rekick && !transferred);
        kicking=false;
    }
    void kickOnce() {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-transfer",&enabled,sizeof(enabled));
        stat(1);
        if(enabled!=1 || !logicalPM || !bootMapping || !primary){stat(3);return;}
        if(transferred){stat(2);return;}
        if(__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE)) {
            const OriginalLegacySwapRequest *sleepReq=pendingSwapRequest();
            if(!sleepReq || !isValidated(sleepReq)){stat(4);return;}
            OSObject *sleepSurface=nullptr;
            memcpy(&sleepSurface,reinterpret_cast<const unsigned char *>(sleepReq)+kRequestSurfaces,sizeof(sleepSurface));
            if(!sleepSurface && (!dflipOn || !dflipHeldOnPipes()))(void)retireSwap(sleepReq,true);
            return;
        }
        if(dflipArmed && native_legacy_gpu_flip_ready())dflipActivate();
        const OriginalLegacySwapRequest *request=dflipActive()?dflipNextRequest():pendingSwapRequest();
        if(!request || !isValidated(request)){stat(4);return;}
        // This bounded first-frame transfer preserves the original queue's
        // resource ownership. Separately gated retirement follows the copy;
        // neither path signals a hardware fence, announces a vblank or
        // claims general producer synchronization.
        // The owned GPU instrument completes its work before submission.
        // The separate original software-renderer experiment uses completed
        // synchronous CPU surfaces, with no GPU or display fence fabricated.
        OSObject *surface=nullptr;
        memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
        if(!surface) {
            // Validated blank swap (all layers disabled over black): solid-fill the actual GOP.
            PE_Video blank={};
            uint32_t bw=0,bh=0;getDisplayDimensions(&bw,&bh);
            uint64_t blankLength=(uint64_t)bw*bh*4;
            if(PE_current_console(&blank) || blank.v_baseAddr!=bootMapping->getPhysicalAddress() ||
               blank.v_width!=bw || blank.v_height!=bh || blank.v_depth!=32 || blank.v_rotate ||
               !native_legacy_surface_bounds(bw,bh,blank.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            if(dflipActive()){dflipBlank(request);return;}
            if (usesBondedScanout()) {
                prepareBondedSwap(request, nullptr, blank.v_rowBytes, bw, bh, NGP_BGRX8888);
                return;
            }
            directToBoot();
            if(!native_legacy_fill_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),blank.v_rowBytes,bw,bh,0xff000000U)) {
                native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            shadowValid=false;
            transferred=true;
            native_legacy_frame_observed(1,0,0,0,0,0);
            stat(8);note(8,-1,request);
            {const uint32_t colors[4]={0xff000000U,0,0,0};const uint64_t counts[4]={(uint64_t)bw*bh,0,0,0};native_legacy_frame_colors_observed(colors,counts,0);}
            native_legacy_transfer_observed(kIOReturnSuccess,request,blankLength);
            finishTransfer(request);
            return;
        }
        if(!surface->metaCast("IOSurface"))return;
        IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
        PE_Video video={};
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        uint32_t srcW=width,srcH=height;
        {
            uint32_t r0[4]={};memcpy(r0,reinterpret_cast<const unsigned char *>(request)+kRequestRect0,sizeof(r0));
            if(r0[2]>0 && r0[2]<=width && r0[3]>0 && r0[3]<=height){srcW=r0[2];srcH=r0[3];}
        }
        const bool scaled=(srcW!=width || srcH!=height);
        unsigned p3_10=0;PE_parse_boot_argn("elden-scanout-10bit",&p3_10,sizeof(p3_10));
        uint64_t length=(uint64_t)width*height*4;
        uint64_t sourceStride=native_legacy_surface_stride(surface);
        uint64_t allocation=native_legacy_surface_allocation(surface);
        if(!memory || !memory->metaCast("IOMemoryDescriptor") || !native_legacy_surface_bounds(srcW,srcH,sourceStride,allocation,memory->getLength()) ||
           native_legacy_surface_width(surface)<srcW || native_legacy_surface_height(surface)<srcH ||
           !nativeScanoutFormat(native_legacy_surface_format(surface),native_legacy_surface_planes(surface)) ||
           PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() ||
           video.v_width!=width || video.v_height!=height || video.v_depth!=32 || video.v_rotate ||
           !native_legacy_surface_bounds(width,height,video.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        // The diagnostic renderer repaints the page over the scanout until it is told the system owns the display; the GPU path needs that as much
        // as the CPU copy (int-093: accepted swaps were GPU-copied under a page that kept drawing).
        if(!gpuBypass) {
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
        }
        noteSurface(surface,memory);
        const bool half=nativeHalf(native_legacy_surface_format(surface),native_legacy_surface_planes(surface));
        const uint32_t offerFmt=half?halfOfferFormat():(p3_10?NGP_BGRX8888_TO_P3_10:NGP_BGRX8888);
        if(half) {
            // Every 32nd half-float frame: the centre pixel's four raw components and the sample count, for the boot log. They tell
            // whether a compositor writes linear or encoded values (a mid grey is 0.214 linear and 0.5 encoded).
            static uint32_t tick;
            if((tick++&31)==0) {
                uint16_t pixel[4]={};
                IOMemoryDescriptor *descriptor=OSDynamicCast(IOMemoryDescriptor,memory);
                const uint64_t offset=(uint64_t)(srcH/2)*sourceStride+(uint64_t)(srcW/2)*8;
                if(descriptor && offset+8<=descriptor->getLength() && descriptor->readBytes(offset,pixel,8)==8) {
                    native_legacy_center_half[0]=(uint64_t)pixel[0]|(uint64_t)pixel[1]<<16|(uint64_t)pixel[2]<<32|(uint64_t)pixel[3]<<48;
                    native_legacy_center_half[1]=native_legacy_center_half[1]+1;
                }
            }
        }
        if(dflipActive()) {
            static const OriginalLegacySwapRequest *rectsSeen;   // count each swap once, not every fence-poll re-kick
            if(rectsSeen!=request) {
                rectsSeen=request;
                uint32_t r0[4]={},r1[4]={};
                memcpy(r0,reinterpret_cast<const unsigned char *>(request)+kRequestRect0,sizeof(r0));
                memcpy(r1,reinterpret_cast<const unsigned char *>(request)+kRequestRect1,sizeof(r1));
                volatile uint32_t *q=native_legacy_dflip_rects;
                if(!q[0])for(unsigned i=0;i<4;++i){q[11+i]=r0[i];q[15+i]=r1[i];}
                q[0]=q[0]+1;
                bool d0=false,d1=false;
                for(unsigned i=0;i<4;++i){d0|=r0[i]!=q[11+i];d1|=r1[i]!=q[15+i];}
                if(d0)q[1]=q[1]+1;
                if(d1)q[2]=q[2]+1;
                if(d0 || d1)for(unsigned i=0;i<4;++i){q[3+i]=r0[i];q[7+i]=r1[i];}
            }
            dflipKick(request,surface,memory,srcW,srcH,sourceStride,allocation,half,offerFmt);
            return;
        }
        if (usesBondedScanout()) {
            // elden-copy-fence: wait (non-blocking, polled) until the GPU finished everything submitted before this swap was validated.
            if (copyFenceConfig() && copyFenceTimer() && !gpuWrote(request)) {
                transferred = true;
                return;
            }
            prepareBondedSwap(request, memory, sourceStride, srcW, srcH, offerFmt);
            return;
        }
        if(directOn && !dflipOn && !half && !p3_10 && !gpuBypass && latchRequest)stat(5);
        if(directOn && !dflipOn && !half && !p3_10 && !gpuBypass && !latchRequest) {
            if(!gpuWrote(request)) {transferred=true;return;}
            const int slot=directSlot(surface,memory);
            if(slot>=0) {
                directSlots[slot].stride=uint32_t(sourceStride);
                directSlots[slot].width=srcW;
                directSlots[slot].height=srcH;
                if(tearOn()) {
                    ++tearFrames;
                    const uint32_t h=surfaceHash(unsigned(slot));directSlots[slot].flipHash=h;
                    if(h && directSlots[slot].leaveValid && h==directSlots[slot].leaveHash)tearEvent(1,unsigned(slot),directSlots[slot].leaveHash,h);
                    // [11] stale-shown: unchanged since it left the panel and different from the picture shown now, so the panel steps
                    // back to an older picture (the old/new/new period-3 flicker of Root-217).
                    if(h && directSlots[slot].leaveValid && h==directSlots[slot].leaveHash && shownSlot>=0 && shownSlot!=slot &&
                       directSlots[shownSlot].latchHash && directSlots[shownSlot].latchHash!=h)tearEvent(11,unsigned(slot),directSlots[shownSlot].latchHash,h);
                }
                int flipSlot=slot;
                {
                    static uint32_t lastFlipTarget=0,lastFlipValid=0,idleFlips=0;
                    static int skipIdleFlip=-1;
                    if(skipIdleFlip<0){unsigned v=1;PE_parse_boot_argn("skip-idle-flip",&v,sizeof(v));skipIdleFlip=v?1:0;}
                    if(fenceCaptured) {
                        if(lastFlipValid && fenceTarget==lastFlipTarget && shownSlot>=0 && slot!=shownSlot) {
                            ++idleFlips;
                            if(idleFlips<=24)IOLog("ELDEN-IDLE-FLIP: n=%u slot=%d shown=%d target=%u skip=%d\n",idleFlips,slot,shownSlot,fenceTarget,skipIdleFlip);
                            if(skipIdleFlip)flipSlot=shownSlot;
                        } else {
                            lastFlipTarget=fenceTarget;lastFlipValid=1;
                        }
                    }
                }
                native_legacy_swap_stage(1);
                const uint32_t fw=directSlots[flipSlot].width?directSlots[flipSlot].width:srcW;
                const uint32_t fh=directSlots[flipSlot].height?directSlots[flipSlot].height:srcH;
                flip(directSlots[flipSlot].iova,uint32_t(directSlots[flipSlot].stride?directSlots[flipSlot].stride:sourceStride),fw,fh,0x236ffu);directBoot=false;
                native_legacy_direct[0]=native_legacy_direct[0]+1;countFormat(5);
                stat(9);note(4,flipSlot,request);noteFlipDelay(request);
                {const uint64_t now=nowUs(),since=sinceValidated(request);pendArrival=since&&since<now?now-since:now;pendGpu=gpuDoneUs;pendFlip=now;}
                shadowValid=false;pendingSlot=flipSlot;latchRequest=request;transferred=true;
                latchStart=mach_absolute_time();latchTimer->setTimeoutUS(latchPollIntervalUs(true));
                return;
            }
            native_legacy_direct[7]=native_legacy_direct[7]+1;
        }
        directToBoot();
        stat(7);note(7,-1,request);
        if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,srcW,srcH,offerFmt)) {
            // The GPU writes the scanout memory behind the CPU's back: the differential copy's picture of it is stale from now on.
            native_legacy_swap_stage(1);countFormat(half?7:6);
            shadowValid=false;gpuRequest=request;gpuTraceRequest=traceId(request);gpuLength=length;transferred=true;
            // The compositor renders the next frame only after this swap retires, so retiring at the end of the copy serialized render and
            // copy (int-243: about 4.4 ms render then about 3 ms copy per frame). Retire now: the presenter holds its own reference to this
            // frame's memory, the previous frame's copy has finished (transferred held this one back), and the next swap still waits for
            // the copy because transferred stays set until finishGpuSwap.
            unsigned early=1;PE_parse_boot_argn("early-retire",&early,sizeof(early));
            if(early==1 && retireSwap(request,true)) {
                gpuRetired=true;native_legacy_early_retires=native_legacy_early_retires+1;
            }
            return;
        }
        // Surfaces may be write-combined (iPadOS 27 display surfaces are): reading them uncached costs seconds per frame. Read through
        // a cacheable view, after cleaning and invalidating it so lines from the previous frame are not reused.
        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;
        }
        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);
        if(scaled || p3_10!=0) {
            if(!native_legacy_prepare_scanout()) {OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
            if(!copyScaledCpu(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,width,height,
                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,srcW,srcH,half,false)) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,length);}
            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;countFormat(half?9:8);
            native_legacy_transfer_observed(kIOReturnSuccess,request,length);
            finishTransfer(request);
            return;
        }
        if(half) {
            if(!native_legacy_prepare_scanout()) {OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
            if(!convertHalfRows(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,
                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height)) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,length);}
            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;countFormat(9);
            native_legacy_transfer_observed(kIOReturnSuccess,request,length);
            finishTransfer(request);
            return;
        }
        if(!native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
            bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
            source->getLength(),sourceStride,width,height)) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
        }
        if(!native_legacy_prepare_scanout()) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
        uint64_t stored=UINT64_MAX;
        {
            // Store only what changed since the previous frame (the scanout memory is slow device memory).
            uint64_t need=(uint64_t)width*height*4;
            // Differential copy is opt-in (fb-diff=1): on hardware it reads the whole source every frame and was not faster
            // than the plain copy (143-285 ms per swap either way), and the first boots with it were followed by an unresponsive
            // lock screen that disappeared with the plain copy (int-005).
            static int diffOff=-1;
            if(diffOff<0){unsigned v=0;PE_parse_boot_argn("fb-diff",&v,sizeof v);diffOff=(v!=1);}
            if(!diffOff && !shadow && need<=(64ull<<20)){shadow=IOMallocAligned((vm_size_t)need,16384);if(shadow){shadowBytes=need;shadowValid=false;}}
            if(!diffOff && shadow && shadowBytes>=need)
                stored=native_legacy_copy_diff(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                    source->getLength(),sourceStride,width,height,shadow,shadowValid);
            if(stored!=UINT64_MAX)shadowValid=true;
        }
        if(stored==UINT64_MAX) {
            shadowValid=false;
            if(!native_legacy_copy_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                source->getLength(),sourceStride,width,height)) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            stored=length;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}
        OSSafeReleaseNULL(source);transferred=true;countFormat(8);
        native_legacy_transfer_observed(kIOReturnSuccess,request,length);
        finishTransfer(request);
    }
    // The GPU client reported its copy (status 0) or lost it. Success retires the swap like a finished copy; anything else uses the CPU copy.
    void finishGpuSwap(int status) {
        const OriginalLegacySwapRequest *request=gpuRequest;
        if(!request)return;
        gpuRequest=nullptr;
        if(gpuRetired) {
            // The swap retired when the client took it; its copy ending only releases the next frame. A failed copy loses this frame
            // (the next one takes the CPU copy).
            gpuRetired=false;
            if(status==0)native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            else {native_legacy_early_failures=native_legacy_early_failures+1;native_legacy_gpu_fallback_observed(status);gpuBypass=true;}
            transferred=false;kickSwapQueue();return;
        }
        if(status==0) {
            native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            finishTransfer(request,true);return;
        }
        native_legacy_gpu_fallback_observed(status);
        transferred=false;gpuBypass=true;kickSwapQueue();
    }
    void completeSwapWithFrameInfo(const OriginalLegacySwapRequest *request,FrameInfoLatch timing) {
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
        // The gated family call reports the current request synchronously
        // before releasing it. Untimed retirements have no stamp to publish.
        if(!timing.time) {
            IOMobileFramebufferLegacy::completeCurrentSwap();
            return;
        }
        FrameInfoCompletion scoped{request,timing,fiCompletion};
        fiCompletion=&scoped;
#else
        (void)request;
        (void)timing;
#endif
        IOMobileFramebufferLegacy::completeCurrentSwap();
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
        if(fiCompletion==&scoped)fiCompletion=scoped.previous;
#endif
    }
    // Hands the pending head to the unchanged family's completion. Leaves transferred alone: the callers decide when the next frame may go.
    bool retireSwap(const OriginalLegacySwapRequest *request,bool force,FrameInfoLatch timing={}) {
        unsigned retire=0,cpuPresent=0;
        PE_parse_boot_argn("offline-legacy-retire",&retire,sizeof(retire));
        PE_parse_boot_argn("offline-legacy-cpu-present",&cpuPresent,sizeof(cpuPresent));
        if(!(retire==1 || cpuPresent==1 || force))return false;
        if(!activateOnlyPendingSwap(request))return false;
        stat(11);note(6,-1,request);
        removeValidated(request);
        completeSwapWithFrameInfo(request,timing);
        native_legacy_retirement_observed(this);
        return true;
    }
    // Separately gated retirement after a real scanout store, shared by copied and blank frames.
    void finishTransfer(const OriginalLegacySwapRequest *request,bool force=false,FrameInfoLatch timing={}) {
        // Only after the real copy and store barrier: select the actual pending head and let the unchanged family release it and wake
        // waiters. This reports memory scanout completion, not a panel vblank or hardware fence.
        if(!retireSwap(request,force,timing))return;
        // The unchanged family has retired this generation and released its current reference. Permit the next independently validated
        // single pending frame. Keep the latch set while completion can reenter this method, and whenever retirement remains disabled.
        transferred=false;
        if(!__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE))kickSwapQueue();
    }
#if defined(NATIVE_LEGACY_CANCEL_SWAPS) && NATIVE_LEGACY_CANCEL_SWAPS
    // swap_wait_gated gives up on a swap that has not completed in 5 s ("CommandWake didn't happen even after 5 seconds ... cancelling
    // swaps") and calls this first, then cancels its own queue. Forget the swaps this class tracks: a GPU copy that ends later finds no
    // request (finishGpuSwap), a request the family cancelled is no longer its queue's head, so nothing completes twice and the next
    // frame is not held behind the cancelled one. The family only logs the result; the slot used to be a guard that panicked.
    bool cancelSwapsAfterTimeout() override {
        native_legacy_swap_timeouts=native_legacy_swap_timeouts+1;
        __atomic_store_n(&fenceWaiting,0u,__ATOMIC_RELEASE);
        if(fenceTimer)fenceTimer->cancelTimeout();
        fenceFor=nullptr;fenceTarget=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;traceGpuComplete=false;
        for(unsigned i=0;i<8;++i){validated[i]=nullptr;validatedAt[i]=0;validatedKickAt[i]=0;validatedSeq[i]=0;validatedFence[i]=0;validatedFenceValid[i]=0;}
        gpuRequest=nullptr;gpuRetired=false;
        flipGpuRequest=nullptr;
        flipSubmitOrdered=false;
        transferred=flipQueue && bool(flipQueue->drawing());
        if(dflipOn) {
            // The family cancelled the swaps: frames already flipped still latch (their surfaces stay owned until then), nothing of
            // theirs retires again, and a frame not flipped yet is dropped. A copy still writing keeps its slot until it reports.
            dfPending.request=nullptr;dfPending.retired=true;
            dfReady={};
            dflipResetSuperseded();
            if(dfCopy.valid){dfCopy.request=nullptr;dfCopy.retired=true;}
            transferred=dfCopy.valid;
        }
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        // macOS names this slot are_timings_enabled: disp_has_no_clients_gated reprograms the display with a dummy swap when it is
        // true. The virtual-machine display answers false, as a display with no timing generator does.
        return false;
#else
        return true;
#endif
    }
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    // macOS: the family calls this slot (notify_swap_done_gated) as the current swap completes. Its swap info goes to the clients
    // that asked for it (swap_info_notify_dispatch_gated, which calls doSwapInfoNotify per request) unless notifications are held,
    // then the held ones go first. Layout and words as the virtual-machine display fills them: swap ID, then the family's swap time,
    // 0, and the swap's two completion words.
    struct SwapInfo {uint32_t swapID,pad;uint64_t words[5];};
    static_assert(sizeof(SwapInfo)==48,"IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing=6;
    SwapInfo swapInfo[kSwapInfoRing];   // no initializers: IOKit objects are allocated zeroed (see validatedAt)
    unsigned swapInfoRead,swapInfoWrite;
    IOReturn collectCompletionReports(uint32_t swapID,void *,uint32_t *,uint32_t) override {
        auto self=reinterpret_cast<unsigned char *>(this);
        const unsigned char *swap=nullptr;memcpy(&swap,self+kLegacyCurrentSwap,sizeof(swap));
        uint32_t dropped=0;
        if(swap)memcpy(&dropped,swap+kRequestDropReasons,4);
        if(!swap || dropped)return kIOReturnUnsupported;
        SwapInfo &info=swapInfo[swapInfoWrite];
        info={};info.swapID=swapID;
        memcpy(&info.words[0],self+kLegacySwapInfoTime,8);
        memcpy(&info.words[2],swap+kRequestSwapInfoA,8);
        uint32_t second=0;memcpy(&second,swap+kRequestSwapInfoB,4);info.words[3]=second;
        uint16_t held=0;memcpy(&held,self+kLegacySwapInfoHeld,2);
        if(held){swapInfoWrite=(swapInfoWrite+1)%kSwapInfoRing;return kIOReturnSuccess;}
        for(;swapInfoRead!=swapInfoWrite;swapInfoRead=(swapInfoRead+1)%kSwapInfoRing)native_legacy_swap_info_dispatch(this,&swapInfo[swapInfoRead]);
        native_legacy_swap_info_dispatch(this,&info);
        return kIOReturnSuccess;
    }
    // The client's async result: the mask, the swap ID and each word the mask asks for (word 1 is the time since its previous
    // notification), as 64-bit values or, with mask bit 31, 32-bit halves; at most 12 values.
    IOReturn doSwapInfoNotify(void *request,const void *blob) override {
        auto r=static_cast<unsigned char *>(request);
        auto info=static_cast<const SwapInfo *>(blob);
        uint32_t mask=0;memcpy(&mask,r+kNotifyMask,4);
        uint64_t last=0;memcpy(&last,r+kNotifyLastTime,8);
        io_user_reference_t args[12]={mask,info->swapID};
        unsigned count=2;
        for(unsigned word=0;word<5;++word) {
            if(!(mask>>word&1))continue;
            const uint64_t value=word==1?info->words[0]-last:info->words[word];
            const unsigned need=mask>>31?2:1;
            if(count+need>12){IOLog("IOMFB Packer put: ran out of space\n");continue;}
            if(need==2){args[count++]=uint32_t(value);args[count++]=value>>32;}
            else args[count++]=value;
        }
        memcpy(r+kNotifyLastTime,&info->words[0],8);
        return nativeSendAsyncResult(reinterpret_cast<io_user_reference_t *>(r+kNotifyAsyncReference),kIOReturnSuccess,args,count,
                                     kIOUserNotifyOptionCanDrop);
    }
    // Swap info notifications (type 3) keep their word mask in the request; the display has no other notification type.
    IOReturn setNotifyTagMaskGated(uint32_t type,void *request,uint32_t mask) override {
        if(type!=3)return kIOReturnBadArgument;
        memcpy(static_cast<unsigned char *>(request)+kNotifyMask,&mask,4);return kIOReturnSuccess;
    }
    // No factory calibration, frame-info trace or CRC on a GOP scanout.
    IOReturn factoryPortal(void *,task_t) override {return kIOReturnUnsupported;}
    IOReturn executeFactoryConfigurations() override {return kIOReturnUnsupported;}
    IOReturn setFrameInfoNotificationState(void *,bool) override {return kIOReturnSuccess;}
    IOReturn notifyCrcReady(uint32_t) override {return kIOReturnSuccess;}
#else
    // Opt-in hardware DPU VSync FrameInfo telemetry (boot-arg vsync-fi=1, default 0):
    // Delivers sub-microsecond hardware DPU VSync "Presentation_time" via IOMobileFramebuffer type-3 FrameInfo notifications
    // so QuartzCore's IOMFBDisplay::add_timing() + CADisplayTimerAlignPhase lock both backboardd and app CADisplayLinks to real DPU VSync.
    // Zero-initialized by IOKit allocation (no inline initializers so constructor stays inside the original C2 binding check window).
    static constexpr uint32_t kIntf0Line=0x350b0;
    static constexpr unsigned kLegacySwapInfoClients=0x1a98,kNotifyAsyncRef=0x18,kFrameInfoMaxClients=8;
    void *fiClients[kFrameInfoMaxClients];
    uint32_t fiMasks[kFrameInfoMaxClients];
    struct FrameInfoCompletion {
        const OriginalLegacySwapRequest *request;
        FrameInfoLatch timing;
        FrameInfoCompletion *previous;
    };
    FrameInfoCompletion *fiCompletion;
    uint32_t fiSent,fiFail,fiReg,fiMaskCalls,fiLineMax;
    int fiEnabled;
    bool frameInfoOn() {
        if(!fiEnabled) {
            unsigned v=0;PE_parse_boot_argn("vsync-fi",&v,sizeof(v));
            fiEnabled=v?2:1;
        }
        return fiEnabled==2;
    }
    uint64_t currentHardwareVsyncContTime(uint32_t *outLine=nullptr) {
        // Always derive the current frame's line-0 VSync timestamp from the live hardware scanline counter
        // (sub-2 us accuracy, immune to CPU0 IRQ latency, stale-by-1-VSync rollover, and duplicate pres=).
        const uint64_t ct=mach_continuous_time();
        if(__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE) ||
           __atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE)) {
            if(outLine)*outLine=0;
            return ct;
        }
        uint32_t line=0;
        bool haveLine=false;
        const uint32_t maxLines=__atomic_load_n(&dpuAvrActiveFlag,__ATOMIC_ACQUIRE)?6800u:3400u;
        volatile uint32_t *regs=mdp?mdp:mdpIrqRegs;
        if(regs) {
            line=regs[kIntf0Line/4]&0xffffu;
            haveLine=(line<maxLines);
        } else {
            EldenBondedPhase phase{};
            if(elden_scanout_phase(&phase) && phase.line0<maxLines) {
                line=phase.line0;
                haveLine=true;
            }
        }
        if(outLine)*outLine=line;
        if(haveLine && line>fiLineMax)fiLineMax=line;
        const uint64_t lineNs=haveLine?((uint64_t)line*kEldenPanel120PeriodNs)/3400ull:0ull;
        uint64_t lineTicks=0;
        if(lineNs)nanoseconds_to_absolutetime(lineNs,&lineTicks);
        return ct>=lineTicks?(ct-lineTicks):ct;
    }
    bool usesDataQueueForFrameInfo() override {return !frameInfoOn();}
    IOReturn setFrameInfoNotificationState(void *request,bool enabled) override {
        if(!frameInfoOn())return kIOReturnUnsupported;
        if(enabled) {
            ++fiReg;
            IOLog("ELDEN-FRAMEINFO: state req=%p en=1 reg=%u\n",request,fiReg);
        } else {
            for(unsigned i=0;i<kFrameInfoMaxClients;++i)
                if(fiClients[i]==request){fiClients[i]=nullptr;fiMasks[i]=0;}
            IOLog("ELDEN-FRAMEINFO: state req=%p en=0\n",request);
        }
        return kIOReturnSuccess;
    }
    IOReturn setNotifyTagMaskGated(uint32_t type,void *request,uint32_t mask) override {
        if(!frameInfoOn())return kIOReturnUnsupported;
        if(type!=3 || !request)return kIOReturnBadArgument;
        unsigned slot=kFrameInfoMaxClients;
        for(unsigned i=0;i<kFrameInfoMaxClients;++i) {
            if(fiClients[i]==request){slot=i;break;}
            if(slot==kFrameInfoMaxClients && !fiClients[i])slot=i;
        }
        if(slot<kFrameInfoMaxClients){fiClients[slot]=request;fiMasks[slot]=mask;}
        ++fiMaskCalls;
        IOLog("ELDEN-FRAMEINFO: mask req=%p mask=%#x calls=%u\n",request,mask,fiMaskCalls);
        return kIOReturnSuccess;
    }
    IOReturn collectCompletionReports(uint32_t swapID,void *,uint32_t *count,uint32_t) override {
        if(count)*count=0;
        if(!frameInfoOn())return kIOReturnUnsupported;
        uint32_t line=0;
        uint64_t pres=0;
        if(fiCompletion && fiCompletion->timing.time) {
            const OriginalLegacySwapRequest *current=nullptr;
            memcpy(&current,reinterpret_cast<const unsigned char *>(this)+kLegacyCurrentSwap,sizeof(current));
            if(current==fiCompletion->request) {
                pres=fiCompletion->timing.time;
                line=fiCompletion->timing.line;
                // Remove the consumed stack reference before notifying clients.
                fiCompletion=fiCompletion->previous;
            }
        }
        if(!pres)pres=currentHardwareVsyncContTime(&line);
        void *req=nullptr;
        memcpy(&req,reinterpret_cast<const unsigned char *>(this)+kLegacySwapInfoClients,sizeof(req));
        while(req) {
            uint32_t mask=0;
            for(unsigned i=0;i<kFrameInfoMaxClients;++i)
                if(fiClients[i]==req){mask=fiMasks[i];break;}
            if(mask&1u) {
                io_user_reference_t args[3]={1u,swapID,pres};
                auto *ref=reinterpret_cast<io_user_reference_t *>(reinterpret_cast<unsigned char *>(req)+kNotifyAsyncRef);
                const IOReturn kr=nativeSendAsyncResult(ref,kIOReturnSuccess,args,3,kIOUserNotifyOptionCanDrop);
                if(kr==kIOReturnSuccess) {
                    ++fiSent;
                    if(fiSent<=8 || (fiSent&511)==0)
                        IOLog("ELDEN-FRAMEINFO: sent=%u fail=%u swap=%u line=%u lmax=%u pres=%llu\n",fiSent,fiFail,swapID,line,fiLineMax,pres);
                } else {
                    ++fiFail;
                    if(fiFail<=8)IOLog("ELDEN-FRAMEINFO: send err=%#x swap=%u\n",kr,swapID);
                }
            }
            void *next=nullptr;
            memcpy(&next,req,sizeof(next));
            req=next;
        }
        return kIOReturnSuccess;
    }
#endif
#if (defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS) || (defined(NATIVE_LEGACY_RELEASE_CONSOLE) && NATIVE_LEGACY_RELEASE_CONSOLE)
    bool consoleReleased=false;
#endif
    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        // Qualified original request fields are packed; use memcpy for each
        // access. Accept only one full-frame, untransformed, nonplanar BGRA
        // surface with real original backing memory. No generic capability
        // or success is supplied for other layer/format/geometry contracts.
        auto bytes=reinterpret_cast<const unsigned char *>(request);
        auto word=[&](unsigned offset){uint32_t value=0;memcpy(&value,bytes+offset,4);return value;};
        OSObject *surface=nullptr;unsigned reason=1;bool accepted=false;
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-validate",&enabled,sizeof(enabled));
        if(enabled==1 && logicalPM && primary && bootMapping && request) {
            reason=2;OSObject *surfaces[4]={};memcpy(surfaces,bytes+kRequestSurfaces,sizeof(surfaces));surface=surfaces[0];
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            if(surface && surface->metaCast("IOSurface") && !surfaces[1] && !surfaces[2] && !surfaces[3] &&
               native_legacy_single_layer_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {
                reason=3;
                uint32_t r0[4]={},r1[4]={};
                memcpy(r0,bytes+kRequestRect0,sizeof(r0));
                memcpy(r1,bytes+kRequestRect1,sizeof(r1));
                const uint32_t srcW=r0[2],srcH=r0[3];
                const bool scaled=(srcW!=width || srcH!=height);
                const bool qseedOk=((srcW&1u)==0u && srcW*4u>=width && srcH*4u>=height);
                const bool rectangles=(r0[0]==0 && r0[1]==0 && srcW>0 && srcH>0 && srcW<=width && srcH<=height &&
                                       r1[0]==0 && r1[1]==0 && r1[2]==width && r1[3]==height && (!scaled || !directOn || qseedOk));
                bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
                if(width && height && rectangles && options && word(kRequestDims)==width && word(kRequestDims+4)==height) {
                    reason=4;
                    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
                    // A surface larger than the source rectangle (rows or lines padded to the GPU's alignment) is accepted.
                    const uint32_t format=native_legacy_surface_format(surface),planes=native_legacy_surface_planes(surface);
                    if(native_legacy_surface_width(surface)>=srcW && native_legacy_surface_height(surface)>=srcH &&
                       nativeScanoutFormat(format,planes) &&
                       memory && memory->metaCast("IOMemoryDescriptor") &&
                       native_legacy_surface_bounds(srcW,srcH,native_legacy_surface_stride(surface),
                           native_legacy_surface_allocation(surface),memory->getLength())) {
                        reason=0;accepted=true;
                        countFormat(nativeHalf(format,planes)?2:format==0x26424741?1:0);
                    } else {
                        if(!nativeScanoutFormat(format,planes)) {countFormat(3);native_legacy_formats[4]=format;}
                        native_legacy_surface_rejected(native_legacy_surface_width(surface),native_legacy_surface_height(surface),
                            native_legacy_surface_format(surface),native_legacy_surface_planes(surface),native_legacy_surface_stride(surface),
                            native_legacy_surface_allocation(surface),memory?memory->getLength():0);
                    }
                }
            }
        }
        if(!accepted && reason==2 && !surface && enabled==1) {
            // No surface in any slot and every updated layer disabled over black: present a blank screen.
            OSObject *none[4]={};memcpy(none,bytes+kRequestSurfaces,sizeof(none));
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
            if(!none[0] && !none[1] && !none[2] && !none[3] && width && height && options &&
               word(kRequestDims)==width && word(kRequestDims+4)==height && native_legacy_blank_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {
                reason=5;accepted=true;
            }
        }
        if(accepted){
            // The OS's compositor now owns the panel: the kernel console stops drawing into the framebuffer and stays on the serial
            // console, as IOFramebuffer does when the window server takes a Mac's display over. With vc-text=1 (text console on the
            // boot framebuffer), console lines kept landing over the compositor's frames (macOS run35).
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
            if(!consoleReleased){consoleReleased=true;PE_initialize_console(nullptr,kPEDisableScreen);}
#elif defined(NATIVE_LEGACY_RELEASE_CONSOLE) && NATIVE_LEGACY_RELEASE_CONSOLE
            // iPadOS (verbose boot on the GOP): stop the text console drawing into the panel but keep the console stream. A bare
            // kPEDisableScreen would also set disableConsoleOutput and silence the board's USB log hook in _cnputc, and
            // switch_to_serial_console() is a no-op without a UART (root-52). The board kernel supplies the helper.
            if(!consoleReleased){consoleReleased=true;PE_elden_release_gop_console();IOLog("elden-fb: GOP console released\n");}
#endif
            addValidated(request);stat(0);note(1,-1,request);const unsigned depth=validatedCount();if(depth>native_legacy_swapstat[15])native_legacy_swapstat[15]=depth;}
        else removeValidated(request);
        native_legacy_swap_validation_observed(accepted,reason,request,surface);return accepted;
    }
    // The original slot-188 caller passes a uint32_t output and consumes an
    // IOReturn. Its implementation assumes an AppleARMIODevice provider.
    // Query our actual generic provider instead; GOP supplies no dot pitch.
    IOReturn getDotPitch(uint32_t *pitch) override {
        if(!pitch)return kIOReturnBadArgument;
        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;
        OSObject *property=provider->getProperty("dot-pitch");
        if(!property)return kIOReturnNotFound;
        OSData *data=OSDynamicCast(OSData,property);
        if(!data || data->getLength()!=sizeof(*pitch))return kIOReturnBadArgument;
        memcpy(pitch,data->getBytesNoCopy(),sizeof(*pitch));return kIOReturnSuccess;
    }
    // Selector 74 enumerates optional frame-info trace keys, not display modes.
    // With vsync-fi=1 (iPadOS), advertise Presentation_time using Mach async notifications (*mask=0).
    IOReturn supportedFrameInfo(uint32_t index,uint32_t *count,char *key,uint32_t *mask) override {
        if(!count || !key || !mask)return kIOReturnBadArgument;
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
        if(frameInfoOn()) {
            *count=1;*mask=0;bzero(key,64);
            if(index!=0)return kIOReturnBadArgument;
            strlcpy(key,"Presentation_time",64);
            return kIOReturnSuccess;
        }
#endif
        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;
    }
    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client) override {
        native_legacy_client_enter(task,type);
        IOReturn status=IOMobileFramebufferLegacy::newUserClient(task,security,type,client);
        if(status==kIOReturnSuccess && type==0 && task && task!=kernel_task)
            native_gop_note_display_client(task);
        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;
    }
    bool startHardware() override {
        unsigned enabled=0;
        PE_parse_boot_argn("offline-legacy-gop",&enabled,sizeof(enabled));
        if(enabled!=1)return false;
        PE_Video video={};IOService *provider=getProvider();
        if(!provider || PE_current_console(&video) || !video.v_baseAddr ||
           !video.v_width || !video.v_height || video.v_depth!=32 || video.v_rotate ||
           video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4 ||
           video.v_rowBytes>UINT64_MAX/video.v_height)return false;
        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache);
        if(!mapping)return false;
        bool valid=mapping->getVirtualAddress() && mapping->getPhysicalAddress()==video.v_baseAddr &&
                   mapping->getLength()==video.v_rowBytes*video.v_height;
        if(valid) {
            installBootDimensions((uint32_t)video.v_width,(uint32_t)video.v_height);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=width==video.v_width && height==video.v_height;
            if(valid) {
                OSSafeReleaseNULL(bootMapping);bootMapping=mapping;mapping=nullptr;primary=video.v_display==1;
                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);
#if defined(NATIVE_LEGACY_DEFAULT_SURFACE) && NATIVE_LEGACY_DEFAULT_SURFACE
                // The family calls its void slot 316 after startHardware. Our backend supplies the client's default surface.
                if(valid)valid=installDefaultSurface(width,height);
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
                if(valid && !publishDisplayAttributes(width,height))IOLog("NativeLegacyDisplay: display attributes not published\n");
                if(valid)publishDisplayContainer(width,height);
                // The panel is always connected: reported plugged in, as Apple's virtual-machine display does in start_hardware. While the
                // state stays unplugged, WindowServer keeps this display disabled and composites a virtual main display (macOS-DroidVM).
                if(valid)native_legacy_hotplug_notify(this,1);
#endif
            }
        }
        OSSafeReleaseNULL(mapping);return valid;
    }
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    static bool putNumber(OSDictionary *d,const char *key,uint64_t value,unsigned bits=32) {
        OSNumber *n=OSNumber::withNumber(value,bits);bool ok=n && d->setObject(key,n);OSSafeReleaseNULL(n);return ok;
    }
    static bool putString(OSDictionary *d,const char *key,const char *value) {
        OSString *v=OSString::withCString(value);bool ok=v && d->setObject(key,v);OSSafeReleaseNULL(v);return ok;
    }
    static OSDictionary *point(uint32_t x,uint32_t y) {
        OSDictionary *d=OSDictionary::withCapacity(3);
        if(d && (!putNumber(d,"X",x) || !putNumber(d,"Y",y)))OSSafeReleaseNULL(d);
        return d;
    }
    static bool putPoint(OSDictionary *d,const char *key,uint32_t x,uint32_t y) {
        OSDictionary *v=point(x,y);bool ok=v && d->setObject(key,v);OSSafeReleaseNULL(v);return ok;
    }
    // The display as macOS reads it: one timing element and one color element, the display attributes, the transport and the
    // source and scaling limits, as the virtual-machine display (AppleParavirtDisplay) publishes them for its single mode.
    // What is measured: the active size is the GOP mode this backend scans out, the refresh rate is the rate of its own refresh
    // tick (vsync=, 60 by default). What is derived: the blanking, from the CVT reduced-blanking rule for that size (a GOP display
    // has no timing generator), and the pixel clock from it. The color element is 8-bit RGB SDR with sRGB chromaticities. The
    // physical size comes only from the provider's dot pitch; without one it is left out, as no panel size is known here.
    bool publishDisplayAttributes(uint32_t width,uint32_t height) {
        unsigned hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;
        uint8_t timingData[80]={};
        uint32_t hTotal=width+160,vTotal=height+23;
        auto word=[&](unsigned offset,uint32_t value){memcpy(timingData+offset,&value,4);};
        word(4,hTotal);word(8,width);word(12,32);word(16,80);word(20,48);word(28,1);
        word(36,vTotal);word(40,height);word(44,6);word(48,14);word(52,3);word(56,hz<<16);
        word(68,(uint32_t)((uint64_t)hTotal*vTotal*hz));
        OSObject *timing=native_legacy_ioav_timing(timingData,2,4);
        OSObject *color=native_legacy_ioav_color(2,8,0,0,0,16,false,nullptr,nullptr,nullptr,nullptr);
        OSDictionary *attributes=OSDictionary::withCapacity(16),*product=OSDictionary::withCapacity(8),*chromaticity=OSDictionary::withCapacity(3);
        OSDictionary *white=point(20493,21561),*transport=OSDictionary::withCapacity(2),*source=OSDictionary::withCapacity(5),*scaling=OSDictionary::withCapacity(2);
        OSArray *colors=OSArray::withCapacity(1),*timings=OSArray::withCapacity(1),*timingColors=OSArray::withCapacity(1);
        bool done=false;
        do {
            if(!timing || !color || !attributes || !product || !chromaticity || !white || !transport || !source || !scaling ||
               !colors || !timings || !timingColors)break;
            auto ident=[](OSObject *element,uint64_t id){
                auto base=reinterpret_cast<uint8_t *>(element);uint32_t score=(uint32_t)id;
                memcpy(base+kIOAVElementID,&id,8);memcpy(base+kIOAVElementScore,&score,4);
            };
            ident(color,kDisplayColorID);ident(timing,kDisplayTimingID);
            if(!colors->setObject(color) || !timingColors->setObject(color) || !timings->setObject(timing))break;
            native_legacy_ioav_timing_colors(timing,timingColors);
            if(!putString(product,"ManufacturerID","UNX") || !putNumber(product,"ProductID",0) || !putNumber(product,"SerialNumber",0) ||
               !putString(product,"ProductName","UniXNU Display"))break;
            if(!putPoint(chromaticity,"Red",41943,21627) || !putPoint(chromaticity,"Green",19661,39322) ||
               !putPoint(chromaticity,"Blue",9830,3932) || !putNumber(white,"Gamma",144179))break;
            if(!attributes->setObject("SupportsPQEOTF",kOSBooleanFalse) || !attributes->setObject("ProductAttributes",product) ||
               !attributes->setObject("Chromaticity",chromaticity) || !attributes->setObject("DefaultColorSpaceIsSRGB",kOSBooleanFalse) ||
               !attributes->setObject("DefaultWhitePoint",white) || !attributes->setObject("SupportsStandby",kOSBooleanTrue) ||
               !putNumber(attributes,"ContinuousFrequencySupport",3) ||
               !putNumber(attributes,"NativeFormatHorizontalPixels",width) || !putNumber(attributes,"NativeFormatVerticalPixels",height) ||
               !putNumber(attributes,"PreciseAspectRatio",((uint64_t)width<<16)/height))break;
            uint32_t pitch=0;
            if(getDotPitch(&pitch)==kIOReturnSuccess && pitch) {
                // Dot pitch in dots per inch; image size in centimetres.
                if(!putNumber(attributes,"MaxHorizontalImageSize",(width*254ULL/pitch+50)/100) ||
                   !putNumber(attributes,"MaxVerticalImageSize",(height*254ULL/pitch+50)/100))break;
            }
            if(!putString(transport,"Upstream","Other") || !putString(transport,"Downstream","Other"))break;
            if(!putNumber(source,"MaxSrcBufferWidth",16384) || !putNumber(source,"MaxSrcBufferHeight",16384) ||
               !putNumber(source,"MaxSrcRectWidth",8192) || !putNumber(source,"MaxSrcRectTotal",0) ||
               !putNumber(source,"IOMFBMaxCompressedSizeInBytes",0))break;
            if(!putNumber(scaling,"RGBLayer_MinScaleFraction",4) || !putNumber(scaling,"RGBLayer_MaxScale",4))break;
            done=setProperty("DisplayAttributes",attributes) && setProperty("Transport",transport) && setProperty("ColorElements",colors) &&
                 setProperty("TimingElements",timings) && setProperty("IOMFBMaxSrcPixels",source) && setProperty("IOMFBScalingLimits",scaling);
        } while(false);
        OSSafeReleaseNULL(attributes);OSSafeReleaseNULL(product);OSSafeReleaseNULL(chromaticity);OSSafeReleaseNULL(white);
        OSSafeReleaseNULL(transport);OSSafeReleaseNULL(source);OSSafeReleaseNULL(scaling);OSSafeReleaseNULL(colors);
        OSSafeReleaseNULL(timings);OSSafeReleaseNULL(timingColors);OSSafeReleaseNULL(color);OSSafeReleaseNULL(timing);
        return done;
    }
    // The display's container identifier, as macOS ties a touch screen to its display: WindowServer (WSHIDDisplayEventListener) takes
    // a digitizer's kUSBContainerID string as a UUID and finds the display whose CoreDisplay container ID equals it
    // (CGXDisplayDeviceWithContainerID). CoreDisplay reads that ID (IODisplayCreateInfoDictionary, "ContainerID") from the IODisplayEDID of
    // the first IODisplay at or below the display's service: the Container ID data block (tag 0x29, revision 0, 16 bytes) of a
    // DisplayID extension (tag 0x70). So a display object of the original IOGraphicsFamily class, never started or registered (no
    // IOGraphics display behavior), sits below this framebuffer with a 256-byte EDID: a base block describing the scanned-out mode
    // (the same derived timing as the timing element) and that extension. The touch screen (ShengHidInput) publishes the same UUID.
    static void containerID(uint8_t uuid[16]) {
        // FNV-1a of /chosen/unique-chip-id, then of the label; name-based (version 5 bits), RFC 4122 variant. The touch device makes it the
        // same way (NativeHidInput.cpp); without a chip id both use the label alone.
        uint64_t seed=0;
        if(IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane)) {
            OSData *id=OSDynamicCast(OSData,chosen->getProperty("unique-chip-id"));
            if(id && id->getLength()>=sizeof(seed))memcpy(&seed,id->getBytesNoCopy(),sizeof(seed));
            chosen->release();
        }
        static const char label[]="builtin-display-container";
        uint64_t h=0xcbf29ce484222325ull;
        for(unsigned i=0;i<8;++i)h=(h^((seed>>(8*i))&0xff))*0x100000001b3ull;
        for(unsigned half=0;half<2;++half) {
            for(const char *c=label;*c;++c)h=(h^(uint8_t)*c)*0x100000001b3ull;
            h=(h^half)*0x100000001b3ull;
            for(unsigned i=0;i<8;++i)uuid[half*8+i]=(uint8_t)(h>>(8*i));
        }
        uuid[6]=(uint8_t)((uuid[6]&0x0f)|0x50);uuid[8]=(uint8_t)((uuid[8]&0x3f)|0x80);
    }
    void publishDisplayContainer(uint32_t width,uint32_t height) {
        uint8_t edid[256]={};
        static const uint8_t header[8]={0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00};
        memcpy(edid,header,8);
        edid[8]=0x55;edid[9]=0xd8;            // manufacturer "UNX", as the display attributes' ManufacturerID
        edid[10]=0x01;                         // product 1
        edid[17]=2026-1990;edid[18]=1;edid[19]=4;   // EDID 1.4
        edid[20]=0xa0;                         // digital, 8 bits per color
        uint32_t pitch=0;
        uint32_t widthMm=0,heightMm=0;
        if(getDotPitch(&pitch)==kIOReturnSuccess && pitch){widthMm=(uint32_t)(width*254ULL/pitch/10);heightMm=(uint32_t)(height*254ULL/pitch/10);}
        edid[21]=(uint8_t)((widthMm+5)/10>255?255:(widthMm+5)/10);edid[22]=(uint8_t)((heightMm+5)/10>255?255:(heightMm+5)/10);
        edid[23]=120;                          // gamma 2.2
        edid[24]=0x02;                         // RGB 4:4:4; the preferred timing is the native mode
        static const uint8_t srgb[10]={0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,0x0f,0x50,0x54};
        memcpy(edid+25,srgb,10);
        for(unsigned i=38;i<54;++i)edid[i]=0x01;   // no standard timings
        // Detailed timing: the derived reduced-blanking timing of publishDisplayAttributes (blanking 160 x 23, sync 32 x 6, front 48 x 3).
        unsigned hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;
        const uint32_t hBlank=160,vBlank=23,hFront=48,hSync=32,vFront=3,vSync=6;
        uint64_t clock=(uint64_t)(width+hBlank)*(height+vBlank)*hz/10000;if(clock>0xffff)clock=0xffff;
        uint8_t *d=edid+54;
        d[0]=(uint8_t)clock;d[1]=(uint8_t)(clock>>8);
        d[2]=(uint8_t)width;d[3]=(uint8_t)hBlank;d[4]=(uint8_t)(((width>>8)&0xf)<<4|((hBlank>>8)&0xf));
        d[5]=(uint8_t)height;d[6]=(uint8_t)vBlank;d[7]=(uint8_t)(((height>>8)&0xf)<<4|((vBlank>>8)&0xf));
        d[8]=(uint8_t)hFront;d[9]=(uint8_t)hSync;d[10]=(uint8_t)((vFront&0xf)<<4|(vSync&0xf));d[11]=0;
        d[12]=(uint8_t)widthMm;d[13]=(uint8_t)heightMm;d[14]=(uint8_t)(((widthMm>>8)&0xf)<<4|((heightMm>>8)&0xf));
        d[17]=0x1a;                            // digital separate sync, h- v+ (CVT reduced blanking)
        static const uint8_t name[18]={0,0,0,0xfc,0,'U','n','i','X','N','U','\n',' ',' ',' ',' ',' ',' '};
        memcpy(edid+72,name,18);
        for(unsigned at=90;at<126;at+=18)edid[at+3]=0x10;   // dummy descriptors
        edid[126]=1;
        uint8_t *x=edid+128;
        x[0]=0x70;x[1]=0x20;x[2]=19;x[3]=0;x[4]=0;   // DisplayID 2.0 section: 19 bytes of data blocks
        x[5]=0x29;x[6]=0;x[7]=16;containerID(x+8);
        unsigned sum=0;for(unsigned i=1;i<24;++i)sum+=x[i];x[24]=(uint8_t)(0x100-(sum&0xff));
        for(unsigned block=0;block<2;++block) {
            unsigned total=0;for(unsigned i=0;i<127;++i)total+=edid[block*128+i];edid[block*128+127]=(uint8_t)(0x100-(total&0xff));
        }
        // The display's UUID, read by QuartzCore's IOMFB display (IOMobileFramebufferCopyProperty "IOMFBUUID", a string) before it makes
        // one up. WindowServer ties a touch screen to the display whose UUID is the digitizer's "displayUUID" property
        // (WSHIDDisplayEventListener::handle_digitizer_added; macOS run41: "no usable displayUUID property; treating as no digitizer
        // added"), so the framebuffer gives the one the touch device publishes: the container UUID.
        {
            uint8_t u[16];containerID(u);char text[37];
            snprintf(text,sizeof(text),"%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],
                     u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
            setProperty("IOMFBUUID",text);
        }
        OSData *data=OSData::withBytes(edid,sizeof(edid));
        if(!data)return;
        setProperty("NativeDisplayEDID",data);   // kept for the worker below, which attaches the display object
        data->release();
        retain();
        thread_t thread=nullptr;
        if(kernel_thread_start(attachDisplayObject,this,&thread)==KERN_SUCCESS)thread_deallocate(thread);
        else release();
    }
    // The IODisplay class is IOGraphicsFamily's, loaded here if nothing has loaded it yet (outside the framebuffer's start).
    static void attachDisplayObject(void *context,wait_result_t) {
        NativeLegacyDisplay *self=static_cast<NativeLegacyDisplay *>(context);
        const OSReturn loaded=OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *object=(loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)?OSMetaClass::allocClassWithName("IODisplay"):nullptr;
        IOService *display=OSDynamicCast(IOService,object);
        OSData *edid=OSDynamicCast(OSData,self->getProperty("NativeDisplayEDID"));
        bool attached=false;
        if(display && edid && display->init()) {
            const uint8_t *bytes=static_cast<const uint8_t *>(edid->getBytesNoCopy());
            display->setProperty("IODisplayEDID",edid);
            display->setProperty("DisplayVendorID",(unsigned long long)(bytes[8]<<8|bytes[9]),32);
            display->setProperty("DisplayProductID",(unsigned long long)(bytes[10]|bytes[11]<<8),32);
            display->setName("NativeDisplay");
            attached=display->attach(self);
        }
        IOLog("NativeLegacyDisplay: display object %s (kext %d)\n",attached?"attached":"not attached",(int)loaded);
        OSSafeReleaseNULL(object);
        self->release();
        thread_terminate(current_thread());
    }
    // Family slots whose IOMobileFramebufferLegacy code answers kIOReturnUnsupported and that macOS's display clients call to bring
    // the display up, implemented as the virtual-machine display does. The mode is the one color and timing element published
    // above; the active size stays the GOP mode the backend scans out.
    uint32_t colorRemapMode=0;   // kIOMFBColorRemapModeNormal (0); returning invalid sentinel 6 disables QuartzCore GPU clone copy (Screen Recording)
    IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID) override {
        if(colorID!=kDisplayColorID || timingID!=kDisplayTimingID)return kIOReturnBadArgument;
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        setProperty("DisplayWidth",width,32);setProperty("DisplayHeight",height,32);setProperty("DPTimingModeId",timingID,32);
        return kIOReturnSuccess;
    }
    IOReturn setDisplayDevice(uint32_t) override {return kIOReturnSuccess;}
    // No gamma hardware: the scanout is the surface as given. The family's get_gamma_table keeps answering unsupported.
    IOReturn setGammaTable(void *) override {return kIOReturnSuccess;}
    IOReturn setColorRemapMode(uint32_t mode) override {colorRemapMode=mode;return kIOReturnSuccess;}
    IOReturn getColorRemapMode(uint32_t *mode) override {if(!mode)return kIOReturnBadArgument;*mode=colorRemapMode;return kIOReturnSuccess;}
    // No color matrix hardware either; the compositor's matrix is accepted, as the virtual-machine display accepts it.
    IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t) override {return kIOReturnSuccess;}
#endif
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
    // ---- Display colour: the compositor's colour matrix, matrix scale, colour remap, white-point matrices and gamma table reach these
    // original family slots (IOMobileFramebufferUserClient selectors 0x45, 0x44 id 3, 0x33/0x39, 0x37/0x36, 0x11/0x1b; the family base
    // answers unsupported). They are composed into the DSPP PCC (3x3 plus offsets) of both bonded pipes, in the panel's encoded space.
    // Values are signed 31.32 fixed point throughout (no floating point arithmetic). artifacts/24b156/display/re-iomfb-color/FINDINGS.md.
    static constexpr int64_t kOne=int64_t(1)<<32;
    static constexpr uint32_t kPcc[2]={0x55700,0x57700},kDsppFlush=0x1513c,kCtlFlushDspp=1u<<29;
    IOLock *colorLock=nullptr;
    IOMemoryMap *colorMap=nullptr;
    volatile uint32_t *colorRegs=nullptr;
    int64_t axMatrix[9]={kOne,0,0,0,kOne,0,0,0,kOne},axPre[3]={},axPost[3]={};
    int64_t locMatrix[4][9]={};bool locSet[4]={};
    uint64_t matrixScale=0x10000;
    uint32_t remapMode=0,edrBits=0,colorTest=0,colorCalls=0,colorWrites=0; // 0 = kIOMFBColorRemapModeNormal (6 disables QuartzCore GPU clone copy)
    uint32_t pccConstShift=17;   // offset encoding under test: value>>shift (1.0 = 0x8000 at 17)
    uint8_t gammaTable[0xc0c]={};bool gammaSet=false;
    static int64_t fixMul(int64_t a,int64_t b) {return int64_t((__int128)a*b>>32);}
    static int64_t fixFromDoubleBits(uint64_t bits) {
        const unsigned exponent=unsigned(bits>>52)&0x7ff;
        if(!exponent)return 0;
        const uint64_t mantissa=(bits&((uint64_t(1)<<52)-1))|(uint64_t(1)<<52);
        const int shift=int(exponent)-1043;   // value*2^32 = mantissa*2^(exponent-1075+32)
        int64_t v=shift>=0?(shift>10?INT64_MAX:int64_t(mantissa<<shift)):(shift>-64?int64_t(mantissa>>-shift):0);
        return bits>>63?-v:v;
    }
    volatile uint32_t *colorBase() {
        if(colorRegs)return colorRegs;
        if(mdp){colorRegs=mdp;return colorRegs;}
        IODeviceMemory *memory=IODeviceMemory::withRange(0xae01000,0x8f000);
        colorMap=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(memory)memory->release();
        colorRegs=colorMap?reinterpret_cast<volatile uint32_t *>(colorMap->getVirtualAddress()):nullptr;
        return colorRegs;
    }
    static void matMul(const int64_t *a,const int64_t *b,int64_t *out) {
        for(int r=0;r<3;++r)for(int c=0;c<3;++c)out[r*3+c]=fixMul(a[r*3],b[c])+fixMul(a[r*3+1],b[3+c])+fixMul(a[r*3+2],b[6+c]);
    }
    // The composed transform out = M*in + k: remap * white point matrices * (scale * AX * (in + pre) + post).
    void composeColor(int64_t *m,int64_t *k) {
        static const int64_t kTests[6][12]={
            {kOne,0,0,0,kOne,0,0,0,kOne,0,0,0},
            {0,0,kOne,0,kOne,0,kOne,0,0,0,0,0},                      // 1: swap red and blue
            {kOne/2,0,0,0,kOne/2,0,0,0,kOne/2,0,0,0},                // 2: half
            {-kOne,0,0,0,-kOne,0,0,0,-kOne,kOne,kOne,kOne},          // 3: invert
            {kOne,0,0,0,0,0,0,0,0,0,0,0},                            // 4: red only
            {0,0,0,0,0,0,0,0,0,kOne/2,kOne/2,kOne/2}};               // 5: flat mid grey (offset only)
        if(colorTest && colorTest<6){for(int i=0;i<9;++i)m[i]=kTests[colorTest][i];for(int i=0;i<3;++i)k[i]=kTests[colorTest][9+i];return;}
        const int64_t scale=int64_t(matrixScale)<<16;
        int64_t a[9];for(int i=0;i<9;++i)a[i]=fixMul(axMatrix[i],scale);
        for(int r=0;r<3;++r)k[r]=fixMul(a[r*3],axPre[0])+fixMul(a[r*3+1],axPre[1])+fixMul(a[r*3+2],axPre[2])+axPost[r];
        for(int i=0;i<9;++i)m[i]=a[i];
        for(unsigned l=0;l<4;++l)if(locSet[l]) {
            int64_t t[9];matMul(locMatrix[l],m,t);for(int i=0;i<9;++i)m[i]=t[i];
            int64_t kk[3];for(int r=0;r<3;++r)kk[r]=fixMul(locMatrix[l][r*3],k[0])+fixMul(locMatrix[l][r*3+1],k[1])+fixMul(locMatrix[l][r*3+2],k[2]);
            for(int r=0;r<3;++r)k[r]=kk[r];
        }
        if(remapMode==3 || remapMode==4) {
            // Rec. 709 luma; 4 also inverts.
            const int64_t luma[3]={913110045,3071760630,310096639};
            int64_t g[9];for(int r=0;r<3;++r)for(int c=0;c<3;++c)g[r*3+c]=remapMode==4?-luma[c]:luma[c];
            int64_t t[9];matMul(g,m,t);for(int i=0;i<9;++i)m[i]=t[i];
            int64_t kk[3];for(int r=0;r<3;++r)kk[r]=fixMul(g[r*3],k[0])+fixMul(g[r*3+1],k[1])+fixMul(g[r*3+2],k[2])+(remapMode==4?kOne:0);
            for(int r=0;r<3;++r)k[r]=kk[r];
        }
    }
    static uint32_t pccCoeff(int64_t v) {
        int64_t q=v>=0?(v+(1<<16))>>17:-((-v+(1<<16))>>17);
        if(q>0x1ffff)q=0x1ffff;if(q<-0x20000)q=-0x20000;
        return uint32_t(q)&0x3ffff;
    }
    uint32_t pccConst(int64_t v) const {
        int64_t q=v>=0?v>>pccConstShift:-((-v)>>pccConstShift);
        return uint32_t(q)&0x3ffff;
    }
    // PCC: +0 enable, +4/+8/+c red/green/blue offset, then RED_R GREEN_R BLUE_R (+0x10..0x18), RED_G.. (+0x1c..), RED_B.. (+0x28..):
    // output channel = sum over inputs; *_R are the coefficients of the red input. DSPP flush (PCC bit 4) then CTL_FLUSH bit 29.
    void applyColor() {
        if(__atomic_load_n(&displaySleeping,__ATOMIC_ACQUIRE) ||
           __atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE)) {
            __atomic_store_n(&colorPendingOnWake,1u,__ATOMIC_RELEASE);
            return;
        }
        volatile uint32_t *regs=colorBase();
        if(!regs)return;
        int64_t m[9],k[3];composeColor(m,k);
        bool identity=!k[0] && !k[1] && !k[2];
        for(int i=0;i<9 && identity;++i)identity=m[i]==((i%4)==0?kOne:0);
        for(uint32_t base:kPcc) {
            if(!identity) {
                for(unsigned out=0;out<3;++out)regs[(base+4u+out*4u)/4u]=pccConst(k[out]);
                for(unsigned in=0;in<3;++in)for(unsigned out=0;out<3;++out)regs[(base+0x10u+in*0xcu+out*4u)/4u]=pccCoeff(m[out*3u+in]);
            }
            regs[base/4]=identity?0:1;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        regs[kDsppFlush/4]=1u<<4;regs[(kDsppFlush+4)/4]=1u<<4;
        regs[kCtlFlush/4]=kCtlFlushDspp|(regs[kCtlFlush/4]&0x3);
        __asm__ volatile("dsb sy" ::: "memory");
        ++colorWrites;
    }
    void colorLog(const char *what,uint32_t a,uint32_t b) {
        if(++colorCalls<=24)IOLog("NativeLegacyDisplay: color %s %u %u (writes %u)\n",what,a,b,colorWrites);
    }
public:
    IOReturn swapSetColorMatrix(const long *m,uint32_t location,uint32_t flag) override {
        if(!colorLock)return kIOReturnNotReady;
        IOLockLock(colorLock);
        if(!m) {for(int i=0;i<9;++i)axMatrix[i]=(i%4)==0?kOne:0;for(int i=0;i<3;++i)axPre[i]=axPost[i]=0;}
        else {for(int i=0;i<3;++i){axPre[i]=m[i];axPost[i]=m[12+i];}for(int i=0;i<9;++i)axMatrix[i]=m[3+i];}
        applyColor();
        IOLockUnlock(colorLock);
        colorLog(m?"matrix":"matrix-reset",location,m?uint32_t(uint64_t(m[3])>>16):flag);
        return kIOReturnSuccess;
    }
    IOReturn setMatrixScale(uint64_t scale) override {
        if(!colorLock)return kIOReturnNotReady;
        IOLockLock(colorLock);matrixScale=scale?scale:0x10000;applyColor();IOLockUnlock(colorLock);
        colorLog("scale",uint32_t(scale),0);
        return kIOReturnSuccess;
    }
    IOReturn setColorRemapMode(uint32_t mode) override {
        if(!colorLock)return kIOReturnNotReady;
        IOLockLock(colorLock);remapMode=mode;applyColor();IOLockUnlock(colorLock);
        colorLog("remap",mode,0);
        return kIOReturnSuccess;
    }
    IOReturn getColorRemapMode(uint32_t *mode) override {if(!mode)return kIOReturnBadArgument;*mode=remapMode;return kIOReturnSuccess;}
    IOReturn setMatrix(uint32_t location,const double *values) override {
        if(!colorLock || !values || location>=4)return kIOReturnBadArgument;
        uint64_t bits[9];memcpy(bits,values,sizeof bits);
        IOLockLock(colorLock);
        for(int i=0;i<9;++i)locMatrix[location][i]=fixFromDoubleBits(bits[i]);
        locSet[location]=true;applyColor();
        IOLockUnlock(colorLock);
        colorLog("white-matrix",location,uint32_t(uint64_t(locMatrix[location][0])>>16));
        return kIOReturnSuccess;
    }
    IOReturn getMatrix(uint32_t location,double *values) override {
        if(!values || location>=4)return kIOReturnBadArgument;
        return kIOReturnUnsupported;   // the set values are kept as fixed point only
    }
    IOReturn setGammaTable(void *table) override {
        if(!table)return kIOReturnBadArgument;
        memcpy(gammaTable,table,sizeof gammaTable);gammaSet=true;
        colorLog("gamma",reinterpret_cast<const uint32_t *>(table)[0],reinterpret_cast<const uint32_t *>(table)[256]);
        return kIOReturnSuccess;
    }
    IOReturn getGammaTable(void *table) override {
        if(!table)return kIOReturnBadArgument;
        if(!gammaSet)return kIOReturnUnsupported;
        memcpy(table,gammaTable,sizeof gammaTable);return kIOReturnSuccess;
    }
    void setEdrFactor(float factor) override {
        memcpy(&edrBits,&factor,sizeof edrBits);
        colorLog("edr-factor-bits",edrBits,0);
    }
    // USB console: "color dump", "color test N" (0 returns to the compositor's state), "color shift N" (offset encoding),
    // "color raw OFFSET VALUE" (PCC/GC/DSPP flush registers only, then the DSPP flush).
    int colorCommand(const char *args,char *reply,size_t size) {
        if(!colorLock)return snprintf(reply,size,"not ready");
        auto number=[](const char *&p)->uint64_t {while(*p==' ')++p;uint64_t v=0;
            if(p[0]=='0' && (p[1]=='x'||p[1]=='X')){p+=2;for(;;++p){const char c=*p;const int d=c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:c>='A'&&c<='F'?c-'A'+10:-1;if(d<0)break;v=v*16+unsigned(d);}}
            else for(;*p>='0'&&*p<='9';++p)v=v*10+unsigned(*p-'0');
            return v;};
        IOLockLock(colorLock);
        int n=0;
        volatile uint32_t *regs=colorBase();
        if(!strncmp(args,"disppm",6)) {
            const char *p=args+6;
            while(*p==' ')++p;
            if(!strncmp(p,"mask",4)) {
                p+=4;
                dispPmMask=uint32_t(number(p));
            } else if(!strncmp(p,"mmcx",4)) {
                p+=4;
                uint32_t v=uint32_t(number(p));
                if(v<0x10u)v=0x10u;
                if(v>0x100u)v=0x100u;
                dispSleepMmcxVlvl=v;
            }
            const bool asleep=(__atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE)!=0u);
            volatile uint32_t *intf1=(!asleep && mdssRegs)?(mdssRegs+(0x36000/4)):nullptr;
            volatile uint32_t *intf2=(!asleep && mdssRegs)?(mdssRegs+(0x37000/4)):nullptr;
            n=snprintf(reply,size,"disppm mask=0x%x mmcx=0x%x st=0x%x collapsed=%u sleep=%u wake=%u fail=%u intf=%#x/%#x mdp_cbcr=%#x hf_cbcr=%#x",
                       dispPmMask,dispSleepMmcxVlvl,dispStateMask,unsigned(asleep),
                       dispSleepCount,dispWakeCount,dispWakeFailCount,
                       intf1?intf1[0x26c/4]:0u,intf2?intf2[0x26c/4]:0u,
                       dispCc?dispCc[0x8010/4]:0u,dispGcc?dispGcc[0x008/4]:0u);
            IOLog("ELDEN-DISP-PM: %s\n",reply);
            IOLockUnlock(colorLock);
            return n;
        }
        if(!strncmp(args,"perf",4)) {
            IOLockUnlock(colorLock);
            elden_native_present_report();
            uint32_t aw=0,ah=0,as=0;
            elden_scanout_active_geometry(&aw,&ah,&as);
            const bool asleep=(__atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE)!=0u);
            IOLog("ELDEN-VSYNC-IRQ: active=%u en=%u fault=%u count=%llu frame=%u line=%u dt=%u/%u/%u underrun=%u spurious=%u rb=%#x\n",
                  __atomic_load_n(&hwVsyncActive,__ATOMIC_RELAXED),hwVsyncEnabled,
                  __atomic_load_n(&hwVsyncFaulted,__ATOMIC_RELAXED),
                  (unsigned long long)__atomic_load_n(&hwVsyncCount,__ATOMIC_RELAXED),
                  __atomic_load_n(&hwVsyncFrame,__ATOMIC_RELAXED),__atomic_load_n(&hwVsyncLine,__ATOMIC_RELAXED),
                  hwVsyncDtMin,hwVsyncDtLast,hwVsyncDtMax,
                  __atomic_load_n(&hwUnderruns,__ATOMIC_RELAXED),__atomic_load_n(&hwIrqSpuriousTotal,__ATOMIC_RELAXED),hwVsyncRb);
            IOLog("ELDEN-DPU-QSEED: ver=%#x active=%ux%u stride=%#x fmt=%#x direct=%u flips=%u\n",
                  elden_scanout_qseed_hw_version(),aw,ah,as,
                  asleep?(directActiveFmt?directActiveFmt:0x237ffu):elden_scanout_active_format(),
                  directOn?1u:0u,native_legacy_direct[0]);
            IOLog("ELDEN-SWAP-PIPE: staged=%llu promoted=%llu gpu_us=%llu(max %llu) q_us=%llu(max %llu) rb0_irq=%llu rb1_irq=%llu twake=%llu/%llu\n",
                  (unsigned long long)native_legacy_dflip_pipe[0],(unsigned long long)native_legacy_dflip_pipe[1],
                  (unsigned long long)native_legacy_dflip_pipe[2],(unsigned long long)native_legacy_dflip_pipe[3],
                  (unsigned long long)native_legacy_dflip_pipe[4],(unsigned long long)native_legacy_dflip_pipe[5],
                  (unsigned long long)native_legacy_dflip_pipe[6],(unsigned long long)native_legacy_dflip_pipe[7],
                  (unsigned long long)native_legacy_dflip_pipe[8],(unsigned long long)native_legacy_dflip_pipe[9]);
            return snprintf(reply,size,"perf ok");
        }
        if(__atomic_load_n(&dispHwCollapsed,__ATOMIC_ACQUIRE)) {
            n=snprintf(reply,size,"sleeping");
            IOLockUnlock(colorLock);
            return n;
        }
        if(!strncmp(args,"test",4)){const char *p=args+4;colorTest=uint32_t(number(p));applyColor();n=snprintf(reply,size,"test %u",colorTest);}
        else if(!strncmp(args,"shift",5)){const char *p=args+5;pccConstShift=uint32_t(number(p));applyColor();n=snprintf(reply,size,"shift %u",pccConstShift);}
        else if(!strncmp(args,"raw",3) && regs){const char *p=args+3;const uint32_t off=uint32_t(number(p)),val=uint32_t(number(p));
            const bool ok=(off>=0x55700 && off<0x55800)||(off>=0x57700 && off<0x57800)||off==kDsppFlush||off==kDsppFlush+4;
            if(ok){regs[off/4]=val;__asm__ volatile("dsb sy" ::: "memory");regs[kDsppFlush/4]=3u<<4;regs[(kDsppFlush+4)/4]=3u<<4;regs[kCtlFlush/4]=kCtlFlushDspp|(regs[kCtlFlush/4]&0x3);}
            n=snprintf(reply,size,"raw %#x=%#x %s",off,val,ok?"ok":"refused");}
        else if(regs){n=snprintf(reply,size,"pcc0 %08x %08x %08x %08x | %08x %08x %08x | %08x %08x %08x | %08x %08x %08x remap=%u scale=%#llx test=%u shift=%u writes=%u calls=%u edr=%08x gamma=%u",
            regs[kPcc[0]/4],regs[kPcc[0]/4+1],regs[kPcc[0]/4+2],regs[kPcc[0]/4+3],regs[kPcc[0]/4+4],regs[kPcc[0]/4+5],regs[kPcc[0]/4+6],
            regs[kPcc[0]/4+7],regs[kPcc[0]/4+8],regs[kPcc[0]/4+9],regs[kPcc[0]/4+10],regs[kPcc[0]/4+11],regs[kPcc[0]/4+12],
            remapMode,(unsigned long long)matrixScale,colorTest,pccConstShift,colorWrites,colorCalls,edrBits,gammaSet?1u:0u);}
        else n=snprintf(reply,size,"no registers");
        IOLockUnlock(colorLock);
        return n;
    }
    void startColor() {
        colorLock=IOLockAlloc();
        __atomic_store_n(&gColorDisplay,this,__ATOMIC_RELEASE);
        // SetParameter(6) reaches setEdrFactor only with the family's EDR-scaling byte set (Legacy::init reads iomfb_enable_edr_scaling).
        unsigned edr=0;
        if(PE_parse_boot_argn("elden-edr",&edr,sizeof edr) && edr==1)reinterpret_cast<unsigned char *>(this)[0x1db8]=1;
    }
#else
    void startColor() {}
#endif
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override { native_legacy_backend_guard(n,this,__builtin_return_address(0)); }
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};
OSDefineMetaClassAndStructors(NativeLegacyDisplay,IOMobileFramebufferLegacy)
extern "C" void native_legacy_direct_snapshot(void) {if(gDirectDisplay)gDirectDisplay->snapshot();}
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
extern "C" int elden_display_color_command(const char *args,char *reply,size_t size)
{
    if(!gColorDisplay){return snprintf(reply,size,"no display");}
    return gColorDisplay->colorCommand(args?args:"",reply,size);
}
extern "C" int elden_display_capture_rgb565(unsigned div,uint16_t *out,uint32_t maxPixels,uint32_t *outW,uint32_t *outH,uint32_t *origW,uint32_t *origH)
{
    NativeLegacyDisplay *disp=gDirectDisplay?gDirectDisplay:gColorDisplay;
    if(!disp)return -1;
    return disp->captureRgb565(div,out,maxPixels,outW,outH,origW,origH);
}
extern "C" task_t current_task(void);
extern "C" int elden_display_capture_bgra8_user(uint64_t userBuf,uint64_t bufBytes,unsigned div,
                                                uint32_t *outW,uint32_t *outH,uint32_t *outStride,
                                                uint32_t *origW,uint32_t *origH,uint32_t *outFmt,uint32_t *outKind)
{
    NativeLegacyDisplay *disp=gDirectDisplay?gDirectDisplay:gColorDisplay;
    if(!disp || !userBuf || bufBytes<4096u || bufBytes>(64u*1024u*1024u))return -1;
    IOMemoryDescriptor *dstMem=IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(userBuf),
        static_cast<mach_vm_size_t>(bufBytes),
        kIODirectionInOut,current_task());
    if(!dstMem)return -4;
    if(dstMem->prepare(kIODirectionInOut)!=kIOReturnSuccess) {
        dstMem->release();
        return -13;
    }
    uint32_t w=0,h=0,ow=0,oh=0,fmt=0,kind=0;
    const int rc=disp->captureBgra8(div,dstMem,bufBytes,&w,&h,&ow,&oh,&fmt,&kind);
    dstMem->complete(kIODirectionInOut);
    dstMem->release();
    if(rc==0) {
        if(outW)*outW=w;
        if(outH)*outH=h;
        if(outStride)*outStride=w*4u;
        if(origW)*origW=ow;
        if(origH)*origH=oh;
        if(outFmt)*outFmt=fmt;
        if(outKind)*outKind=kind;
    }
    return rc;
}
extern "C" void elden_display_set_sleep(int sleeping)
{
    NativeLegacyDisplay *disp=gDirectDisplay?gDirectDisplay:gColorDisplay;
    if(disp)disp->setDisplaySleep(sleeping!=0);
}
extern "C" void elden_display_note_touch_wake(void)
{
    NativeLegacyDisplay *disp=__atomic_load_n(&gDirectDisplay,__ATOMIC_ACQUIRE);
    if(!disp)disp=__atomic_load_n(&gColorDisplay,__ATOMIC_ACQUIRE);
    if(disp)disp->noteTouchWake();
}
extern "C" void elden_dpu_qseed_cmd(const char *arg)
{
    NativeLegacyDisplay *disp=__atomic_load_n(&gDirectDisplay,__ATOMIC_ACQUIRE);
    if(disp)disp->dpuQseedCmd(arg);
    else IOLog("ELDEN-DPU-QSEED-CMD: gDirectDisplay null\n");
}
#endif
IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}
extern "C" void native_legacy_gpu_complete(void *display,int status) {if(display)static_cast<NativeLegacyDisplay *>(display)->gpuComplete(status);}

extern "C" IOReturn native_legacy_scanout_probe_hold(IOService *display, bool hold)
{
    auto *legacy = OSDynamicCast(NativeLegacyDisplay, display);
    return legacy ? legacy->setScanoutProbeHold(hold) : kIOReturnBadArgument;
}

extern "C" void native_legacy_gpu_queued_flip(void *display, uint64_t ticket, uint32_t slot)
{
    if (display)
        static_cast<NativeLegacyDisplay *>(display)->gpuFlipQueued(ticket, slot);
}

extern "C" void native_legacy_gpu_complete_flip(void *display, uint64_t ticket, uint32_t slot, int status, bool mayStillWrite)
{
    if (display)
        static_cast<NativeLegacyDisplay *>(display)->gpuFlipComplete(ticket, slot, status, mayStillWrite);
}

extern "C" unsigned native_legacy_scanout_trace_copy(IOService *display, EldenScanoutRecord *out,
                                                      unsigned capacity, uint64_t *written)
{
    auto *legacy = OSDynamicCast(NativeLegacyDisplay, display);
    return legacy ? legacy->scanoutTraceCopy(out, capacity, written) : 0;
}

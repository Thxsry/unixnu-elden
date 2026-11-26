#import "Suite.h"
#import <IOSurface/IOSurfaceRef.h>
#import <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <os/proc.h>

static id<MTLComputePipelineState> Pipe(NSString *fn) {
    return [GSDevice() newComputePipelineStateWithFunction:[GSLibrary() newFunctionWithName:fn] error:nil];
}

// A symbol of the loaded image whose path holds `part` (NULL when none is loaded or it lacks the symbol).
static void *LoadedSymbol(const char *part, const char *symbol) {
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name || !strstr(name, part)) continue;
        void *h = dlopen(name, RTLD_NOLOAD | RTLD_LAZY);
        return h ? dlsym(h, symbol) : NULL;
    }
    return NULL;
}

// What a buffer allocation that came back nil had to work with, for the failure message (Root-403/405: 512 MiB and 1 GiB came back
// nil at times, with nothing in the kernel log). Each part names one refusal point:
// - metal: the plugin's status line (counters and its last two problems, each cut at 200 characters);
// - bridge: the bridge's whole error text for this thread (nmb_last_error: the runtime's refused call, "[turnip: ...]");
// - turnip: Turnip's last refusal on this thread (tu_darwin_last_refusal): the stage (GPU range, BoAlloc, BoMap, BoCpuMap, or the
//   CPU map IOConnectMapMemory64) with the kernel's status, the GPU range used and its largest hole, retired and cached BOs;
// - gpuAlloc: the device's currentAllocatedSize; avail: os_proc_available_memory (the app's jetsam headroom);
// - sysFree: the system's free pages; va: the task's address space, its largest free range (a shared buffer needs a CPU view of its
//   whole length in one range) and all of its free bytes, within the map's bounds.
static NSString *AllocFailureNote(void) {
    NSMutableArray *parts = [NSMutableArray new];
    NSString *status = GSMetalStatusLine();
    [parts addObject:[NSString stringWithFormat:@"metal: %@", status.length ? status : @"?"]];
    const char *(*lastError)(void) = (const char *(*)(void))LoadedSymbol("NativeAdrenoMetal.bundle/NativeAdrenoMetal", "nmb_last_error");
    const char *bridge = lastError ? lastError() : NULL;
    [parts addObject:[NSString stringWithFormat:@"bridge: %s", bridge && *bridge ? bridge : "?"]];
    size_t (*refusal)(char *, size_t) = (size_t (*)(char *, size_t))LoadedSymbol("libvulkan_freedreno", "tu_darwin_last_refusal");
    char tu[512] = {0};
    if (refusal) refusal(tu, sizeof tu);
    [parts addObject:[NSString stringWithFormat:@"turnip: %s", tu[0] ? tu : "none on this thread"]];
    const uint64_t allocated = [GSDevice() respondsToSelector:@selector(currentAllocatedSize)] ? GSDevice().currentAllocatedSize : 0;
    const size_t availBytes = os_proc_available_memory();
    const uint64_t physMem = NSProcessInfo.processInfo.physicalMemory;
    NSString *availStr = (availBytes > physMem)
        ? @"unlimited"
        : [NSString stringWithFormat:@"%zuMB", (size_t)(availBytes >> 20)];
    [parts addObject:[NSString stringWithFormat:@"gpuAlloc %lluMB avail %@", (unsigned long long)(allocated >> 20), availStr]];
    vm_size_t page = 4096;
    host_page_size(mach_host_self(), &page);
    vm_statistics64_data_t vm;
    mach_msg_type_number_t vmCount = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm, &vmCount) == KERN_SUCCESS)
        [parts addObject:[NSString stringWithFormat:@"sysFree %lluMB", (unsigned long long)vm.free_count * page >> 20]];
    task_vm_info_data_t ti;
    mach_msg_type_number_t tiCount = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&ti, &tiCount) == KERN_SUCCESS && ti.max_address > ti.min_address) {
        uint64_t prevEnd = ti.min_address, largest = 0, largestAt = 0, freeBytes = 0;
        vm_address_t at = (vm_address_t)ti.min_address;
        for (;;) {
            vm_size_t size = 0;
            vm_region_basic_info_data_64_t info;
            mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t object = MACH_PORT_NULL;
            if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object) != KERN_SUCCESS)
                break;
            if (at >= ti.max_address) break;
            if (at > prevEnd) {
                freeBytes += at - prevEnd;
                if (at - prevEnd > largest) { largest = at - prevEnd; largestAt = prevEnd; }
            }
            if (at + size > prevEnd) prevEnd = at + size;
            at += size;
        }
        if (ti.max_address > prevEnd) {
            freeBytes += ti.max_address - prevEnd;
            if (ti.max_address - prevEnd > largest) { largest = ti.max_address - prevEnd; largestAt = prevEnd; }
        }
        [parts addObject:[NSString stringWithFormat:@"va: largest free %lluMB at 0x%llx, free %lluMB in [0x%llx,0x%llx), footprint %lluMB",
                          (unsigned long long)(largest >> 20), (unsigned long long)largestAt, (unsigned long long)(freeBytes >> 20),
                          (unsigned long long)ti.min_address, (unsigned long long)ti.max_address,
                          (unsigned long long)(ti.phys_footprint >> 20)]];
    }
    NSString *tags = GSVMSummary()[@"text"];
    if (tags.length) [parts addObject:[NSString stringWithFormat:@"vm tags: %@", tags]];
    return [parts componentsJoinedByString:@"; "];
}

void GSRegisterStressTests(void) {
    GSRegister(@"stress", @"sustained-compute-20s", 60, ^GSResult * {
        id<MTLComputePipelineState> p = Pipe(@"k_fma_chain");
        if (!p) return [GSResult fail:@"pipeline"];
        const NSUInteger n = 1 << 20; uint32_t iters = 512;
        id<MTLBuffer> ref = nil;
        NSUInteger batches = 0, mismatched = 0, errors = 0;
        double t0 = GSNow(), firstSec = 0, lastSec = 0; NSUInteger inFirst = 0, inLast = 0;
        NSString *firstErr = nil;
        while (GSNow() - t0 < 20) @autoreleasepool {
            id<MTLBuffer> o = [GSDevice() newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
            if (!o) { errors++; if (!firstErr) firstErr = @"newBufferWithLength returned nil"; continue; }
            id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:p]; [e setBuffer:o offset:0 atIndex:0]; [e setBytes:&iters length:4 atIndex:1];
            [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [e endEncoding];
            NSString *err = GSCommitWait(cb, 10);
            batches++;
            double el = GSNow() - t0;
            if (el < 3) { inFirst++; firstSec = el; } else if (el > 17) { inLast++; lastSec = el - 17; }
            if (err) { errors++; if (!firstErr) firstErr = err; continue; }
            if (!ref) ref = o;
            else if (memcmp(ref.contents, o.contents, n * 4)) mismatched++;
        }
        double r0 = inFirst / MAX(firstSec, 0.001), r1 = inLast / MAX(lastSec, 0.001);
        NSString *s = [NSString stringWithFormat:@"%lu batches, %.1f/s first 3 s -> %.1f/s last 3 s, thermal %ld",
                       (unsigned long)batches, r0, r1, (long)NSProcessInfo.processInfo.thermalState];
        GSResult *r = (errors || mismatched) ? [GSResult fail:[NSString stringWithFormat:@"%@; %lu errors (%@), %lu nondeterministic", s, (unsigned long)errors, firstErr, (unsigned long)mismatched]]
                                             : [GSResult pass:s];
        r.details[@"rate_first"] = @(r0); r.details[@"rate_last"] = @(r1); r.details[@"batches"] = @(batches);
        return r;
    });

    GSRegister(@"stress", @"multi-queue-threads", 60, ^GSResult * {
        id<MTLComputePipelineState> p = Pipe(@"k_add");
        if (!p) return [GSResult fail:@"pipeline"];
        __block NSUInteger bad = 0, errs = 0, total = 0;
        NSLock *lk = [NSLock new];
        dispatch_group_t g = dispatch_group_create();
        for (int t = 0; t < 4; t++) dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            id<MTLCommandQueue> q = [GSDevice() newCommandQueue];
            const NSUInteger n = 65536;
            double end = GSNow() + 10;
            while (GSNow() < end) @autoreleasepool {
                id<MTLBuffer> a = [GSDevice() newBufferWithLength:n * 4 options:0], b = [GSDevice() newBufferWithLength:n * 4 options:0],
                              o = [GSDevice() newBufferWithLength:n * 4 options:0];
                float *pa = a.contents, *pb = b.contents; float seed = (float)(t * 1000 + (arc4random() % 1000));
                for (NSUInteger i = 0; i < n; i++) { pa[i] = seed + i; pb[i] = (float)(i & 255); }
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                [e setComputePipelineState:p]; [e setBuffer:a offset:0 atIndex:0]; [e setBuffer:b offset:0 atIndex:1]; [e setBuffer:o offset:0 atIndex:2];
                [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
                [e endEncoding];
                NSString *err = GSCommitWait(cb, 10);
                NSUInteger wrong = 0;
                if (!err) for (NSUInteger i = 0; i < n; i++) if (((float *)o.contents)[i] != pa[i] + pb[i] * 2.0f) wrong++;
                [lk lock]; total++; if (err) errs++; if (wrong) bad++; [lk unlock];
            }
        });
        dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
        NSString *s = [NSString stringWithFormat:@"%lu batches on 4 queues/threads, %lu errors, %lu corrupted", (unsigned long)total, (unsigned long)errs, (unsigned long)bad];
        return (errs || bad) ? [GSResult fail:s] : [GSResult pass:s];
    });

    GSRegister(@"stress", @"allocation-churn", 60, ^GSResult * {
        // Many short-lived buffers/textures of odd sizes, each used by the GPU once (SMMU map/unmap churn).
        id<MTLComputePipelineState> p = Pipe(@"k_add");
        if (!p) return [GSResult fail:@"pipeline"];
        NSUInteger bad = 0, allocFail = 0, done = 0;
        for (int i = 0; i < 1500; i++) @autoreleasepool {
            NSUInteger n = 1024 + (arc4random() % 300000);
            id<MTLBuffer> a = [GSDevice() newBufferWithLength:n * 4 options:0], o = [GSDevice() newBufferWithLength:n * 4 options:0];
            if (!a || !o) { allocFail++; continue; }
            float *pa = a.contents; pa[0] = 1; pa[n - 1] = 3;
            id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:p]; [e setBuffer:a offset:0 atIndex:0]; [e setBuffer:a offset:0 atIndex:1]; [e setBuffer:o offset:0 atIndex:2];
            [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [e endEncoding];
            if (i % 50 == 0 || i == 1499) {
                if (GSCommitWait(cb, 10)) { bad++; continue; }
                if (((float *)o.contents)[0] != 3 || ((float *)o.contents)[n - 1] != 9) bad++;
            } else [cb commit];
            done++;
        }
        [[GSQueue() commandBuffer] commit];
        NSString *s = [NSString stringWithFormat:@"%lu dispatches, %lu alloc failures, %lu bad checks", (unsigned long)done, (unsigned long)allocFail, (unsigned long)bad];
        return (bad || allocFail) ? [GSResult fail:s] : [GSResult pass:s];
    });

    GSRegister(@"stress", @"large-buffers", 60, ^GSResult * {
        NSMutableArray *res = [NSMutableArray new];
        NSMutableDictionary *details = [NSMutableDictionary new];
        BOOL fail = NO;
        // A size within the device's own maxBufferLength must work; beyond it nil is the honest answer.
        const NSUInteger maxLen = GSDevice().maxBufferLength;
        [res addObject:[NSString stringWithFormat:@"max=%luMB", (unsigned long)(maxLen >> 20)]];
        for (NSNumber *mb in @[@64, @256, @512, @1024]) @autoreleasepool {
            NSUInteger len = mb.unsignedIntegerValue << 20;
            id<MTLBuffer> b = [GSDevice() newBufferWithLength:len options:MTLResourceStorageModeShared];
            if (!b && len > maxLen) { [res addObject:[NSString stringWithFormat:@"%@MB:alloc-fail(over max, ok)", mb]]; continue; }
            if (!b) {
                // Within maxLength nil is a bug: say what refused it, then ask once more after 300 ms with everything still held (a
                // refusal that passes then is a race with frees or reclaim still in flight, not a limit).
                fail = YES;
                NSString *note = AllocFailureNote();
                details[[NSString stringWithFormat:@"%@MB", mb]] = note;
                [NSThread sleepForTimeInterval:0.3];
                id<MTLBuffer> again = [GSDevice() newBufferWithLength:len options:MTLResourceStorageModeShared];
                [res addObject:[NSString stringWithFormat:@"%@MB:alloc-fail[%@; retry after 300ms: %@]", mb, note, again ? @"ok" : @"nil"]];
                again = nil;
                continue;
            }
            id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder]; [bl fillBuffer:b range:NSMakeRange(0, len) value:0x5a]; [bl endEncoding];
            NSString *err = GSCommitWait(cb, 20);
            const uint8_t *p = b.contents; NSUInteger wrong = 0;
            if (!err) for (NSUInteger off = 0; off < len; off += 4093) if (p[off] != 0x5a) wrong++;
            if (!err && p[len - 1] != 0x5a) wrong++;
            [res addObject:[NSString stringWithFormat:@"%@MB:%@", mb, err ? @"gpu-error" : wrong ? [NSString stringWithFormat:@"%lu-wrong", (unsigned long)wrong] : @"ok"]];
            if (err || wrong) fail = YES;
        }
        NSString *s = [res componentsJoinedByString:@" "];
        GSResult *r = fail ? [GSResult fail:s] : [GSResult pass:s];
        [r.details addEntriesFromDictionary:details];
        return r;
    });

    GSRegister(@"stress", @"iosurface-churn", 60, ^GSResult * {
        // Create/render/destroy IOSurface-backed render targets (WebKit/AVPlayer-style swapchains).
        NSUInteger bad = 0;
        for (int i = 0; i < 300; i++) @autoreleasepool {
            size_t W = 256 + (i % 7) * 100, H = 256 + (i % 5) * 80;
            NSDictionary *props = @{(id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4,
                                    (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_32BGRA)};
            IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            if (!s) { bad++; continue; }
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
            id<MTLTexture> t = [GSDevice() newTextureWithDescriptor:td iosurface:s plane:0];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake((i % 255) / 255.0, 0, 0, 1); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
            if (GSCommitWait(cb, 10)) { bad++; CFRelease(s); continue; }
            IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
            const uint8_t *p = (const uint8_t *)IOSurfaceGetBaseAddress(s) + (H - 1) * IOSurfaceGetBytesPerRow(s) + (W - 1) * 4;
            if (p[2] != (uint8_t)(i % 255)) bad++;
            IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
            CFRelease(s);
        }
        return bad ? [GSResult fail:[NSString stringWithFormat:@"%lu of 300 surfaces wrong", (unsigned long)bad]] : [GSResult pass:@"300 surfaces"];
    });

    GSRegister(@"stress", @"concurrent-shader-compile", 120, ^GSResult * {
        // 4 threads compile 8 distinct libraries each (compiler pool thread safety).
        __block NSUInteger ok = 0, fail = 0; __block NSString *firstErr = nil;
        NSLock *lk = [NSLock new];
        dispatch_group_t g = dispatch_group_create();
        double t0 = GSNow();
        for (int t = 0; t < 4; t++) dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            for (int k = 0; k < 8; k++) {
                NSString *src = [NSString stringWithFormat:
                    @"#include <metal_stdlib>\nusing namespace metal;\n"
                    @"kernel void k(device float *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { float x = float(i) * %d.0; "
                    @"for (int j = 0; j < %d; j++) x = sin(x) * %d.5 + cos(x * %d.0); o[i] = x; }\n"
                    @"fragment float4 f%d(float4 p [[position]]) { return float4(p.x * 0.00%d, 0.5, 0.25, 1); }\n", t + 1, k + 2, k, t, k, k + 1];
                NSError *e = nil;
                id<MTLLibrary> l = [GSDevice() newLibraryWithSource:src options:nil error:&e];
                id<MTLComputePipelineState> p = l ? [GSDevice() newComputePipelineStateWithFunction:[l newFunctionWithName:@"k"] error:&e] : nil;
                [lk lock]; if (p) ok++; else { fail++; if (!firstErr) firstErr = e.localizedDescription ?: @"nil"; } [lk unlock];
            }
        });
        dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
        NSString *s = [NSString stringWithFormat:@"%lu/32 compiled in %.1f s", (unsigned long)ok, GSNow() - t0];
        return fail ? [GSResult fail:[NSString stringWithFormat:@"%@; first error: %@", s, firstErr]] : [GSResult pass:s];
    });

    GSRegister(@"stress", @"post-spike-map", 120, ^GSResult * {
        // After a large shared spike is released, a buffer of another size class must still be mapped for the CPU: the freed
        // buffers' CPU views (cached in the driver) must not take the task's address space (about 7.4 GiB for an app without the
        // extended virtual addressing entitlement). Allocate 64 MiB shared buffers until nil (cap 12 GiB), touch each, free all, then
        // make buffers of other size classes and write and read each by the CPU.
        NSMutableArray *held = [NSMutableArray new];
        NSUInteger mib = 0;
        while (mib < 12 * 1024) @autoreleasepool {
            id<MTLBuffer> b = [GSDevice() newBufferWithLength:64u << 20 options:MTLResourceStorageModeShared];
            if (!b) break;
            ((uint8_t *)b.contents)[0] = 1;
            [held addObject:b]; mib += 64;
        }
        [held removeAllObjects];
        usleep(500 * 1000);
        const NSUInteger sizes[] = {48u << 20, 100u << 20, 17u << 20, 200u << 20, 5u << 20, 33u << 20};
        NSMutableArray *bad = [NSMutableArray new];
        NSMutableArray *keep = [NSMutableArray new];
        for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) @autoreleasepool {
            id<MTLBuffer> b = [GSDevice() newBufferWithLength:sizes[i] options:MTLResourceStorageModeShared];
            if (!b) { [bad addObject:[NSString stringWithFormat:@"%lu MiB: nil", (unsigned long)(sizes[i] >> 20)]]; continue; }
            uint8_t *p = b.contents;
            if (!p) { [bad addObject:[NSString stringWithFormat:@"%lu MiB: no CPU pointer", (unsigned long)(sizes[i] >> 20)]]; continue; }
            p[0] = 0xA5; p[sizes[i] / 2] = 0x5A; p[sizes[i] - 1] = (uint8_t)i;
            if (p[0] != 0xA5 || p[sizes[i] / 2] != 0x5A || p[sizes[i] - 1] != (uint8_t)i)
                [bad addObject:[NSString stringWithFormat:@"%lu MiB: read back wrong", (unsigned long)(sizes[i] >> 20)]];
            [keep addObject:b];
        }
        NSString *msg = [NSString stringWithFormat:@"held %lu MiB; %lu other-size buffers mapped%@", (unsigned long)mib,
                         (unsigned long)keep.count, bad.count ? [@"; " stringByAppendingString:[bad componentsJoinedByString:@", "]] : @""];
        GSResult *r = bad.count ? [GSResult fail:msg] : [GSResult pass:msg];
        r.details[@"mib"] = @(mib);
        return r;
    });

    GSRegister(@"stress", @"alloc-until-fail-then-recover", 120, ^GSResult * {
        // GPU memory exhaustion must be recoverable: allocate 64 MiB GPU-touched buffers until nil (cap 12 GiB), free them all,
        // then a fresh allocation + dispatch must work again.
        // The process's ceiling moved from 6848 MiB (Root-390) to 3840-3904 (391/395), 1984 (403) and 1280 (405): what refused the
        // buffer at the ceiling (AllocFailureNote, taken before anything is freed) goes into the details and the message.
        NSMutableArray *held = [NSMutableArray new];
        NSUInteger mib = 0; NSString *stop = @"cap", *atNil = nil;
        while (mib < 12 * 1024) @autoreleasepool {
            id<MTLBuffer> b = [GSDevice() newBufferWithLength:64u << 20 options:MTLResourceStorageModeShared];
            if (!b) { stop = @"nil"; atNil = AllocFailureNote(); break; }
            id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder]; [bl fillBuffer:b range:NSMakeRange(0, b.length) value:1]; [bl endEncoding];
            NSString *err = GSCommitWait(cb, 10);
            if (err) { stop = err; break; }
            [held addObject:b]; mib += 64;
        }
        [held removeAllObjects];
        usleep(500 * 1000);
        id<MTLBuffer> again = [GSDevice() newBufferWithLength:64u << 20 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        if (again) [bl fillBuffer:again range:NSMakeRange(0, again.length) value:7];
        [bl endEncoding];
        NSString *err = GSCommitWait(cb, 10);
        BOOL ok = again && !err && ((uint8_t *)again.contents)[12345] == 7;
        NSString *msg = [NSString stringWithFormat:@"held %lu MiB before %@; recovery %@", (unsigned long)mib, stop, ok ? @"ok" : (err ?: @"alloc nil")];
        if (atNil) msg = [msg stringByAppendingFormat:@" [at nil: %@]", atNil];
        GSResult *r = ok ? [GSResult pass:msg] : [GSResult fail:msg];
        r.details[@"mib"] = @(mib);
        if (atNil) r.details[@"at-nil"] = atNil;
        return r;
    });
}

// Opt-in only (FILTER=crash/...): the process dies with GPU memory held and GPU work in flight, the way the Root-366 runs did.
void GSRegisterCrashTests(void) {
    NSString *filter = [NSBundle.mainBundle objectForInfoDictionaryKey:@"GSFilter"];
    if (![filter hasPrefix:@"crash/"]) return;
    GSRegister(@"crash", @"die-holding-gpu-memory", 60, ^GSResult * {
        NSMutableArray *held = [NSMutableArray new];
        for (int i = 0; i < 20; i++) @autoreleasepool {      // ~1.25 GiB
            id<MTLBuffer> b = [GSDevice() newBufferWithLength:64u << 20 options:MTLResourceStorageModeShared];
            if (!b) break;
            [held addObject:b];
        }
        id<MTLComputePipelineState> p = [GSDevice() newComputePipelineStateWithFunction:[GSLibrary() newFunctionWithName:@"k_fma_chain"] error:nil];
        uint32_t iters = 20000;
        for (int k = 0; k < 8; k++) {                         // long jobs still running at exit
            id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:p]; [e setBuffer:held[k % held.count] offset:0 atIndex:0]; [e setBytes:&iters length:4 atIndex:1];
            [e dispatchThreads:MTLSizeMake(1 << 20, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [e endEncoding]; [cb commit];
        }
        // A command buffer waiting forever on an event (Mesa holds it; GPU never sees it).
        id<MTLSharedEvent> ev = [GSDevice() newSharedEvent];
        id<MTLCommandBuffer> w = [GSQueue() commandBuffer]; [w encodeWaitForEvent:ev value:99]; [w commit];
        usleep(100 * 1000);
        abort();
        return [GSResult fail:@"unreachable"];
    });
}

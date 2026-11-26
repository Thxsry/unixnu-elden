// Metal Tier 2 tests (DEV v31):
//   - tier2/residency-set-lifecycle-and-gpu-read (MTLResidencySet staged commit, queue & CB residency, argbuf + gpuAddress GPU read)
//   - tier2/counter-sample-buffer-timestamps (MTLCommonCounterSetTimestamp, explicit + pass-attachment sampling, resolveCounterRange & blit resolve)
//   - tier2/mesh-shader-triangle (MTLMeshRenderPipelineDescriptor, Metal 3 [[mesh]] shader, setMeshBytes, drawMeshThreadgroups, pixel readback)
#import "Suite.h"
#include <simd/simd.h>
#include <math.h>
#include <string.h>

static id<MTLLibrary> CompileTier2MSL(NSString *source, NSString **err) {
    MTLCompileOptions *opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion3_0;
    NSError *e = nil;
    id<MTLLibrary> lib = [GSDevice() newLibraryWithSource:source options:opts error:&e];
    if (!lib) {
        *err = [NSString stringWithFormat:@"MSL 3.0 compile failed: %@", e.localizedDescription ?: @"unknown"];
        return nil;
    }
    return lib;
}

static NSData *ReadTextureRGBA8(id<MTLTexture> tex, NSString **err) {
    const NSUInteger w = tex.width, h = tex.height, rowBytes = w * 4;
    id<MTLBuffer> dst = [GSDevice() newBufferWithLength:rowBytes * h options:MTLResourceStorageModeShared];
    if (!dst) { *err = @"readback buffer nil"; return nil; }
    id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
               toBuffer:dst destinationOffset:0 destinationBytesPerRow:rowBytes destinationBytesPerImage:rowBytes * h];
    [bl endEncoding];
    *err = GSCommitWait(cb, 10);
    return *err ? nil : [NSData dataWithBytes:dst.contents length:dst.length];
}

void GSRegisterMetalTier2Tests(void) {
    // 1. MTLResidencySet (Metal 3.2): staged add/remove/commit, allocatedSize/containsAllocation,
    //    command-buffer useResidencySet: (argument buffer) + command-queue addResidencySet: (direct gpuAddress read).
    GSRegister(@"tier2", @"residency-set-lifecycle-and-gpu-read", 30, ^GSResult * {
        id<MTLDevice> dev = GSDevice();
        if (![dev respondsToSelector:@selector(newResidencySetWithDescriptor:error:)]) {
            return [GSResult fail:@"MTLDevice does not respond to newResidencySetWithDescriptor:error:"];
        }

        NSError *err = nil;
        MTLResidencySetDescriptor *rsd = [MTLResidencySetDescriptor new];
        rsd.label = @"tier2-residency-cb";
        rsd.initialCapacity = 8;
        id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:rsd error:&err];
        if (!rs) {
            return [GSResult fail:[NSString stringWithFormat:@"newResidencySetWithDescriptor failed: %@", err.localizedDescription ?: @"nil"]];
        }
        if (rs.device != dev) return [GSResult fail:@"residencySet.device mismatch"];
        if (![rs.label isEqualToString:@"tier2-residency-cb"]) return [GSResult fail:@"residencySet.label mismatch"];
        if (rs.allocationCount != 0 || rs.allocatedSize != 0) {
            return [GSResult fail:[NSString stringWithFormat:@"empty residency set has count=%lu size=%llu",
                                   (unsigned long)rs.allocationCount, (unsigned long long)rs.allocatedSize]];
        }

        enum { N = 64 };
        id<MTLBuffer> dataBuf = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> extraBuf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outArgBuf = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        if (!dataBuf || !extraBuf || !outArgBuf) return [GSResult fail:@"buffer allocation failed"];
        float *dv = (float *)dataBuf.contents;
        for (NSUInteger i = 0; i < N; i++) dv[i] = 10.0f + (float)i;

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                      width:4 height:1 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        if (!tex) return [GSResult fail:@"texture allocation failed"];
        const float tv[4] = {0.5f, 0.25f, 0.125f, 0.0625f};
        [tex replaceRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0 withBytes:tv bytesPerRow:16];

        // Verify staged mutations are NOT visible before commit.
        [rs addAllocation:dataBuf];
        [rs addAllocation:extraBuf];
        [rs addAllocation:tex];
        if (rs.allocationCount != 0 || rs.allocatedSize != 0 || [rs containsAllocation:dataBuf]) {
            return [GSResult fail:@"staged addAllocation leaked before commit"];
        }

        // Commit and verify atomic visibility.
        [rs commit];
        if (rs.allocationCount != 3 || ![rs containsAllocation:dataBuf] || ![rs containsAllocation:extraBuf] || ![rs containsAllocation:tex]) {
            return [GSResult fail:[NSString stringWithFormat:@"post-commit membership wrong (count=%lu)", (unsigned long)rs.allocationCount]];
        }
        const uint64_t expectedMinSize = (uint64_t)dataBuf.allocatedSize + (uint64_t)extraBuf.allocatedSize;
        if (rs.allocatedSize < expectedMinSize) {
            return [GSResult fail:[NSString stringWithFormat:@"allocatedSize %llu < expected min %llu",
                                   (unsigned long long)rs.allocatedSize, (unsigned long long)expectedMinSize]];
        }
        if (rs.allAllocations.count != 3) {
            return [GSResult fail:[NSString stringWithFormat:@"allAllocations.count=%lu want 3", (unsigned long)rs.allAllocations.count]];
        }

        // Verify staged removal stays committed until commit.
        [rs removeAllocation:extraBuf];
        if (![rs containsAllocation:extraBuf] || rs.allocationCount != 3) {
            return [GSResult fail:@"staged removeAllocation took effect before commit"];
        }
        [rs commit];
        if ([rs containsAllocation:extraBuf] || rs.allocationCount != 2 || ![rs containsAllocation:dataBuf] || ![rs containsAllocation:tex]) {
            return [GSResult fail:@"post-remove commit state invalid"];
        }
        [rs requestResidency];

        // Part A: Command-buffer useResidencySet: driving k_argbuf WITHOUT explicit useResource: calls.
        id<MTLFunction> argFn = [GSLibrary() newFunctionWithName:@"k_argbuf"];
        if (!argFn) return [GSResult fail:@"k_argbuf missing from GSLibrary"];
        id<MTLComputePipelineState> argPso = [dev newComputePipelineStateWithFunction:argFn error:&err];
        if (!argPso) return [GSResult fail:[NSString stringWithFormat:@"k_argbuf pipeline: %@", err.localizedDescription]];
        id<MTLArgumentEncoder> ae = [argFn newArgumentEncoderWithBufferIndex:0];
        if (!ae) return [GSResult fail:@"newArgumentEncoderWithBufferIndex:0 returned nil"];
        id<MTLBuffer> argsBuf = [dev newBufferWithLength:MAX(ae.encodedLength, (NSUInteger)32) options:MTLResourceStorageModeShared];
        [ae setArgumentBuffer:argsBuf offset:0];
        [ae setBuffer:dataBuf offset:0 atIndex:0];
        [ae setTexture:tex atIndex:1];

        id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];
        [cb useResidencySet:rs];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:argPso];
        [ce setBuffer:argsBuf offset:0 atIndex:0];
        [ce setBuffer:outArgBuf offset:0 atIndex:1];
        // Deliberately NO [ce useResource:...] — residency must come from [cb useResidencySet:rs]!
        [ce dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding];
        NSString *werr = GSCommitWait(cb, 10);
        if (werr) return [GSResult fail:[NSString stringWithFormat:@"CB residency dispatch failed: %@", werr]];

        float wantArg[N];
        for (NSUInteger i = 0; i < N; i++) wantArg[i] = 2.0f * (10.0f + (float)i) + tv[i % 4];
        NSString *firstMismatch = nil;
        NSUInteger badArg = GSCompareFloats((const float *)outArgBuf.contents, wantArg, N, 1e-4f, &firstMismatch);
        if (badArg) {
            return [GSResult fail:[NSString stringWithFormat:@"CB residency argbuf %lu mismatches: %@", (unsigned long)badArg, firstMismatch]];
        }

        // Part B: Command-queue addResidencySet: driving direct GPU device address (gpuAddress) pointer read.
        NSString *ptrSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void k_tier2_ptr_read(constant uint64_t &addr [[buffer(0)]],\n"
             "                             device float *out [[buffer(1)]],\n"
             "                             uint i [[thread_position_in_grid]]) {\n"
             "    device const float *src = reinterpret_cast<device const float *>(addr);\n"
             "    out[i] = src[i] * 3.0f + 1.0f;\n"
             "}\n";
        NSString *cerr = nil;
        id<MTLLibrary> ptrLib = CompileTier2MSL(ptrSrc, &cerr);
        if (!ptrLib) return [GSResult fail:cerr];
        id<MTLFunction> ptrFn = [ptrLib newFunctionWithName:@"k_tier2_ptr_read"];
        id<MTLComputePipelineState> ptrPso = [dev newComputePipelineStateWithFunction:ptrFn error:&err];
        if (!ptrPso) return [GSResult fail:[NSString stringWithFormat:@"k_tier2_ptr_read pipeline: %@", err.localizedDescription]];

        id<MTLBuffer> ptrSrcBuf = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ptrOutBuf = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        float *pv = (float *)ptrSrcBuf.contents;
        for (NSUInteger i = 0; i < N; i++) pv[i] = (float)(i + 1) * 0.5f;
        uint64_t gpuAddr = ptrSrcBuf.gpuAddress;
        if (gpuAddr == 0) return [GSResult fail:@"ptrSrcBuf.gpuAddress is 0"];

        MTLResidencySetDescriptor *qrsd = [MTLResidencySetDescriptor new];
        qrsd.label = @"tier2-residency-queue";
        id<MTLResidencySet> qrs = [dev newResidencySetWithDescriptor:qrsd error:&err];
        if (!qrs) return [GSResult fail:[NSString stringWithFormat:@"queue residency set nil: %@", err.localizedDescription]];
        [qrs addAllocation:ptrSrcBuf];
        [qrs commit];
        [qrs requestResidency];

        id<MTLCommandQueue> dedicatedQueue = [dev newCommandQueue];
        [dedicatedQueue addResidencySet:qrs];
        id<MTLCommandBuffer> cb2 = [dedicatedQueue commandBuffer];
        id<MTLComputeCommandEncoder> ce2 = [cb2 computeCommandEncoder];
        [ce2 setComputePipelineState:ptrPso];
        [ce2 setBytes:&gpuAddr length:sizeof(gpuAddr) atIndex:0];
        [ce2 setBuffer:ptrOutBuf offset:0 atIndex:1];
        // Deliberately NO useResource: and NO [cb2 useResidencySet:] — residency comes from [dedicatedQueue addResidencySet:qrs]!
        [ce2 dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce2 endEncoding];
        werr = GSCommitWait(cb2, 10);
        [dedicatedQueue removeResidencySet:qrs];
        [qrs endResidency];
        if (werr) return [GSResult fail:[NSString stringWithFormat:@"queue residency gpuAddress dispatch failed: %@", werr]];

        float wantPtr[N];
        for (NSUInteger i = 0; i < N; i++) wantPtr[i] = pv[i] * 3.0f + 1.0f;
        NSUInteger badPtr = GSCompareFloats((const float *)ptrOutBuf.contents, wantPtr, N, 1e-4f, &firstMismatch);
        if (badPtr) {
            return [GSResult fail:[NSString stringWithFormat:@"queue residency gpuAddress %lu mismatches: %@", (unsigned long)badPtr, firstMismatch]];
        }

        // Cleanup lifecycle: endResidency + removeAllAllocations + commit.
        [rs endResidency];
        [rs removeAllAllocations];
        [rs commit];
        if (rs.allocationCount != 0 || rs.allocatedSize != 0) {
            return [GSResult fail:@"removeAllAllocations + commit did not clear residency set"];
        }

        GSResult *res = [GSResult pass:[NSString stringWithFormat:@"staged commit + CB argbuf + Queue gpuAddress(0x%llx) verified",
                                        (unsigned long long)gpuAddr]];
        res.details[@"gpuAddress"] = [NSString stringWithFormat:@"0x%llx", (unsigned long long)gpuAddr];
        return res;
    });

    // 2. MTLCounterSampleBuffer (Timestamp Counter Set):
    //    device.counterSets, supportsCounterSampling:, sampleTimestamps:, explicit sampleCountersInBuffer:,
    //    compute + render pass sampleBufferAttachments, resolveCounterRange:, blit resolveCounters:, MTLCounterErrorValue for unsampled slots.
    GSRegister(@"tier2", @"counter-sample-buffer-timestamps", 30, ^GSResult * {
        id<MTLDevice> dev = GSDevice();
        id<MTLCounterSet> tsSet = nil;
        for (id<MTLCounterSet> set in dev.counterSets) {
            if ([set.name isEqualToString:MTLCommonCounterSetTimestamp]) { tsSet = set; break; }
        }
        if (!tsSet) return [GSResult fail:@"MTLCommonCounterSetTimestamp missing from device.counterSets"];

        BOOL hasTsCounter = NO;
        for (id<MTLCounter> c in tsSet.counters) {
            if ([c.name isEqualToString:MTLCommonCounterTimestamp]) { hasTsCounter = YES; break; }
        }
        if (!hasTsCounter) return [GSResult fail:@"MTLCommonCounterTimestamp missing from timestamp counterSet"];

        if (![dev supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary] ||
            ![dev supportsCounterSampling:MTLCounterSamplingPointAtDrawBoundary] ||
            ![dev supportsCounterSampling:MTLCounterSamplingPointAtDispatchBoundary] ||
            ![dev supportsCounterSampling:MTLCounterSamplingPointAtBlitBoundary]) {
            return [GSResult fail:@"supportsCounterSampling: did not return YES for all 4 boundary points"];
        }

        MTLTimestamp cpu0 = 0, gpu0 = 0;
        [dev sampleTimestamps:&cpu0 gpuTimestamp:&gpu0];
        if (cpu0 == 0 || gpu0 == 0) {
            return [GSResult fail:[NSString stringWithFormat:@"sampleTimestamps returned zero (cpu=%llu gpu=%llu)",
                                   (unsigned long long)cpu0, (unsigned long long)gpu0]];
        }

        // Validate descriptor rejection (sampleCount == 0).
        NSError *err = nil;
        MTLCounterSampleBufferDescriptor *badDesc = [MTLCounterSampleBufferDescriptor new];
        badDesc.counterSet = tsSet;
        badDesc.storageMode = MTLStorageModeShared;
        badDesc.sampleCount = 0;
        id<MTLCounterSampleBuffer> badSb = [dev newCounterSampleBufferWithDescriptor:badDesc error:&err];
        if (badSb != nil || !err || ![err.domain isEqualToString:MTLCounterErrorDomain]) {
            return [GSResult fail:@"expected MTLCounterErrorDomain error for sampleCount=0"];
        }

        // Create 8-slot shared timestamp counter sample buffer.
        err = nil;
        MTLCounterSampleBufferDescriptor *desc = [MTLCounterSampleBufferDescriptor new];
        desc.counterSet = tsSet;
        desc.storageMode = MTLStorageModeShared;
        desc.sampleCount = 8;
        desc.label = @"tier2-timestamps";
        id<MTLCounterSampleBuffer> sb = [dev newCounterSampleBufferWithDescriptor:desc error:&err];
        if (!sb) {
            return [GSResult fail:[NSString stringWithFormat:@"newCounterSampleBufferWithDescriptor failed: %@", err.localizedDescription ?: @"nil"]];
        }
        if (sb.sampleCount != 8 || ![sb.label isEqualToString:@"tier2-timestamps"]) {
            return [GSResult fail:@"counter sample buffer sampleCount/label mismatch"];
        }

        // Prepare real compute + render workloads.
        id<MTLFunction> fmaFn = [GSLibrary() newFunctionWithName:@"k_fma_chain"];
        id<MTLComputePipelineState> fmaPso = [dev newComputePipelineStateWithFunction:fmaFn error:&err];
        if (!fmaPso) return [GSResult fail:[NSString stringWithFormat:@"k_fma_chain pipeline: %@", err.localizedDescription]];
        id<MTLBuffer> fmaOut = [dev newBufferWithLength:4096 * sizeof(float) options:MTLResourceStorageModeShared];

        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [GSLibrary() newFunctionWithName:@"v_tri"];
        rpd.fragmentFunction = [GSLibrary() newFunctionWithName:@"f_col"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> renderPso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!renderPso) return [GSResult fail:[NSString stringWithFormat:@"render pipeline: %@", err.localizedDescription]];

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> blitResolved = [dev newBufferWithLength:8 * sizeof(MTLCounterResultTimestamp) options:MTLResourceStorageModeShared];
        memset(blitResolved.contents, 0, blitResolved.length);

        id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];

        // Compute pass: pass attachment start=0, end=3 + explicit sample 1 before dispatch & sample 2 after dispatch.
        MTLComputePassDescriptor *cpd = [MTLComputePassDescriptor computePassDescriptor];
        cpd.sampleBufferAttachments[0].sampleBuffer = sb;
        cpd.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
        cpd.sampleBufferAttachments[0].endOfEncoderSampleIndex = 3;
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoderWithDescriptor:cpd];
        [ce sampleCountersInBuffer:sb atSampleIndex:1 withBarrier:YES];
        [ce setComputePipelineState:fmaPso];
        uint32_t iters = 512;
        [ce setBuffer:fmaOut offset:0 atIndex:0];
        [ce setBytes:&iters length:sizeof(iters) atIndex:1];
        [ce dispatchThreads:MTLSizeMake(4096, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce sampleCountersInBuffer:sb atSampleIndex:2 withBarrier:YES];
        [ce endEncoding];

        // Render pass: pass attachment startOfVertex=4, endOfFragment=5.
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = rt;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        pass.sampleBufferAttachments[0].sampleBuffer = sb;
        pass.sampleBufferAttachments[0].startOfVertexSampleIndex = 4;
        pass.sampleBufferAttachments[0].endOfVertexSampleIndex = MTLCounterDontSample;
        pass.sampleBufferAttachments[0].startOfFragmentSampleIndex = MTLCounterDontSample;
        pass.sampleBufferAttachments[0].endOfFragmentSampleIndex = 5;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass];
        [re setRenderPipelineState:renderPso];
        simd_float4 tri[6] = {{-0.8f, -0.8f, 0, 0}, {1, 0, 0, 1}, {0.8f, -0.8f, 0, 0}, {0, 1, 0, 1}, {0, 0.8f, 0, 0}, {0, 0, 1, 1}};
        [re setVertexBytes:tri length:sizeof(tri) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];

        // Blit pass: resolveCounters: into shared buffer (slots 6 and 7 left unsampled).
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl resolveCounters:sb inRange:NSMakeRange(0, 8) destinationBuffer:blitResolved destinationOffset:0];
        [bl endEncoding];

        // Commit and let resolveCounterRange: wait for completion automatically!
        [cb commit];
        NSData *resolved = [sb resolveCounterRange:NSMakeRange(0, 8)];
        if (!resolved || resolved.length != 8 * sizeof(MTLCounterResultTimestamp)) {
            return [GSResult fail:[NSString stringWithFormat:@"resolveCounterRange returned bad length %lu", (unsigned long)resolved.length]];
        }
        if (cb.status != MTLCommandBufferStatusCompleted) {
            return [GSResult fail:[NSString stringWithFormat:@"command buffer did not complete (status=%lu err=%@)",
                                   (unsigned long)cb.status, cb.error.localizedDescription]];
        }

        const MTLCounterResultTimestamp *t = (const MTLCounterResultTimestamp *)resolved.bytes;
        const MTLCounterResultTimestamp *tb = (const MTLCounterResultTimestamp *)blitResolved.contents;

        for (int i = 0; i < 6; i++) {
            if (t[i].timestamp == 0 || t[i].timestamp == MTLCounterErrorValue) {
                return [GSResult fail:[NSString stringWithFormat:@"sampled slot %d invalid: 0x%llx",
                                       i, (unsigned long long)t[i].timestamp]];
            }
            if (i > 0 && t[i].timestamp < t[i - 1].timestamp) {
                return [GSResult fail:[NSString stringWithFormat:@"non-monotonic timestamps: t[%d]=%llu < t[%d]=%llu",
                                       i, (unsigned long long)t[i].timestamp, i - 1, (unsigned long long)t[i - 1].timestamp]];
            }
        }
        if (t[6].timestamp != MTLCounterErrorValue || t[7].timestamp != MTLCounterErrorValue) {
            return [GSResult fail:[NSString stringWithFormat:@"unsampled slots 6/7 not MTLCounterErrorValue (got 0x%llx, 0x%llx)",
                                   (unsigned long long)t[6].timestamp, (unsigned long long)t[7].timestamp]];
        }
        if (memcmp(t, tb, 8 * sizeof(MTLCounterResultTimestamp)) != 0) {
            return [GSResult fail:@"blit resolveCounters buffer differs from resolveCounterRange"];
        }

        MTLTimestamp cpu1 = 0, gpu1 = 0;
        [dev sampleTimestamps:&cpu1 gpuTimestamp:&gpu1];
        if (cpu1 < cpu0 || gpu1 < gpu0) {
            return [GSResult fail:[NSString stringWithFormat:@"sampleTimestamps went backwards: cpu %llu->%llu gpu %llu->%llu",
                                   (unsigned long long)cpu0, (unsigned long long)cpu1,
                                   (unsigned long long)gpu0, (unsigned long long)gpu1]];
        }

        const uint64_t totalSpanNs = t[5].timestamp - t[0].timestamp;
        GSResult *res = [GSResult pass:[NSString stringWithFormat:@"6 monotonic GPU timestamps (span=%llu ns), unsampled=MTLCounterErrorValue, blit resolve exact",
                                        (unsigned long long)totalSpanNs]];
        res.details[@"t0_ns"] = @(t[0].timestamp);
        res.details[@"t5_ns"] = @(t[5].timestamp);
        res.details[@"span_ns"] = @(totalSpanNs);
        res.details[@"gpu0_ns"] = @(gpu0);
        res.details[@"gpu1_ns"] = @(gpu1);
        return res;
    });

    // 3. Mesh Shaders (Metal 3 MTLMeshRenderPipelineDescriptor):
    //    Compiles real [[mesh]] + fragment shader, creates mesh render pipeline with reflection,
    //    renders solid colored triangle via drawMeshThreadgroups:, verifies exact rendered pixel color vs clear color.
    GSRegister(@"tier2", @"mesh-shader-triangle", 30, ^GSResult * {
        id<MTLDevice> dev = GSDevice();
        NSString *meshSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct MeshVert {\n"
             "    float4 position [[position]];\n"
             "    float4 color;\n"
             "};\n"
             "using TriMesh = metal::mesh<MeshVert, void, 3, 1, metal::topology::triangle>;\n"
             "[[mesh]]\n"
             "void m_tier2_tri(TriMesh output,\n"
             "                 constant float4 &color [[buffer(0)]],\n"
             "                 uint tid [[thread_index_in_threadgroup]]) {\n"
             "    if (tid == 0) {\n"
             "        output.set_primitive_count(1);\n"
             "        MeshVert v0; v0.position = float4(-0.75f, -0.75f, 0.0f, 1.0f); v0.color = color;\n"
             "        MeshVert v1; v1.position = float4( 0.75f, -0.75f, 0.0f, 1.0f); v1.color = color;\n"
             "        MeshVert v2; v2.position = float4( 0.0f,   0.75f, 0.0f, 1.0f); v2.color = color;\n"
             "        output.set_vertex(0, v0);\n"
             "        output.set_vertex(1, v1);\n"
             "        output.set_vertex(2, v2);\n"
             "        output.set_index(0, 0);\n"
             "        output.set_index(1, 1);\n"
             "        output.set_index(2, 2);\n"
             "    }\n"
             "}\n"
             "fragment float4 f_tier2_mesh(MeshVert in [[stage_in]]) {\n"
             "    return in.color;\n"
             "}\n";

        NSString *cerr = nil;
        id<MTLLibrary> lib = CompileTier2MSL(meshSrc, &cerr);
        if (!lib) return [GSResult fail:cerr];
        id<MTLFunction> meshFn = [lib newFunctionWithName:@"m_tier2_tri"];
        id<MTLFunction> fragFn = [lib newFunctionWithName:@"f_tier2_mesh"];
        if (!meshFn || !fragFn) return [GSResult fail:@"mesh or fragment function missing from compiled library"];

        MTLMeshRenderPipelineDescriptor *md = [MTLMeshRenderPipelineDescriptor new];
        md.label = @"tier2-mesh-tri";
        md.meshFunction = meshFn;
        md.fragmentFunction = fragFn;
        md.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;

        NSError *err = nil;
        MTLRenderPipelineReflection *refl = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithMeshDescriptor:md
                                                                               options:MTLPipelineOptionArgumentInfo
                                                                            reflection:&refl
                                                                                 error:&err];
        if (!pso) {
            return [GSResult fail:[NSString stringWithFormat:@"newRenderPipelineStateWithMeshDescriptor failed: %@",
                                   err.localizedDescription ?: @"nil"]];
        }
        if (pso.maxTotalThreadsPerMeshThreadgroup == 0 || pso.meshThreadExecutionWidth == 0) {
            return [GSResult fail:[NSString stringWithFormat:@"invalid mesh PSO limits: maxTG=%lu execW=%lu",
                                   (unsigned long)pso.maxTotalThreadsPerMeshThreadgroup,
                                   (unsigned long)pso.meshThreadExecutionWidth]];
        }

        const NSUInteger W = 64, H = 64;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [dev newTextureWithDescriptor:td];
        if (!target) return [GSResult fail:@"render target texture nil"];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

        id<MTLCommandBuffer> cb = [GSQueue() commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        simd_float4 triColor = {0.25f, 0.75f, 1.0f, 1.0f}; // expected RGBA8: (64, 191, 255, 255)
        [re setMeshBytes:&triColor length:sizeof(triColor) atIndex:0];
        [re drawMeshThreadgroups:MTLSizeMake(1, 1, 1)
     threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
       threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
        [re endEncoding];

        NSString *werr = GSCommitWait(cb, 15);
        if (werr) return [GSResult fail:[NSString stringWithFormat:@"mesh draw failed: %@", werr]];

        NSData *pixels = ReadTextureRGBA8(target, &werr);
        if (!pixels) return [GSResult fail:werr];
        const uint8_t *px = (const uint8_t *)pixels.bytes;
        const uint8_t *center = px + ((H / 2) * W + (W / 2)) * 4;
        const uint8_t *corner = px + (2 * W + 2) * 4;

        const BOOL centerOk = abs((int)center[0] - 64) <= 2 && abs((int)center[1] - 191) <= 2 &&
                              abs((int)center[2] - 255) <= 2 && abs((int)center[3] - 255) <= 2;
        const BOOL cornerOk = corner[0] == 0 && corner[1] == 0 && corner[2] == 0 && corner[3] == 255;

        if (!centerOk || !cornerOk) {
            return [GSResult fail:[NSString stringWithFormat:@"center=(%u,%u,%u,%u) want~(64,191,255,255); corner=(%u,%u,%u,%u) want(0,0,0,255)",
                                   center[0], center[1], center[2], center[3],
                                   corner[0], corner[1], corner[2], corner[3]]];
        }

        GSResult *res = [GSResult pass:[NSString stringWithFormat:@"mesh triangle rendered center=(%u,%u,%u,%u) maxMeshTG=%lu execW=%lu meshBindings=%lu",
                                        center[0], center[1], center[2], center[3],
                                        (unsigned long)pso.maxTotalThreadsPerMeshThreadgroup,
                                        (unsigned long)pso.meshThreadExecutionWidth,
                                        (unsigned long)refl.meshBindings.count]];
        res.details[@"maxMeshTG"] = @(pso.maxTotalThreadsPerMeshThreadgroup);
        res.details[@"meshExecWidth"] = @(pso.meshThreadExecutionWidth);
        res.details[@"meshBindings"] = @(refl.meshBindings.count);
        return res;
    });
}

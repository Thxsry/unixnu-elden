// SPDX-License-Identifier: MIT
// GPU presentation: the GPU copies a finished BGRA frame (the compositor's IOSurface pages) into the firmware scanout memory. Both are
// imported without a copy (newBufferWithBytesNoCopy: pinned by the kernel and mapped into the GPU's 4 KiB context), the copy is a blit on
// the GPU's queue, and the call returns after the GPU retired it. A half-float frame (RGBA 16F, what iPadOS 27's render server draws
// once a Metal device renders) is converted by a compute kernel (shaders/scanout_convert.ll) through the display driver's own table of
// codes (NativeHalfCodes.h), so the bytes match its CPU path. A BGRA frame goes through the kernel scanout_opaque, which copies it with
// alpha 0xff, as the half-float conversion stores it: the display blends the scanout by its per-pixel alpha (SSPP SRC_FORMAT 0x237ff),
// and the compositor's framebuffer alpha is not opacity (translucent tinted blocks around Liquid Glass, i23c80d087); a device without
// the kernel blits it. No CPU touches a pixel; there is no staging copy and no software fallback here. Used through the public Metal API, on any device (the native frontend on the tablet, the Mac's device for the host check).
#pragma once
#import <Metal/Metal.h>
#include <unistd.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <atomic>
#include "../GopFramebuffer/NativeGOPWire.h"
#include "../GopFramebuffer/NativeGOPFlipWire.h"
#include "../GopFramebuffer/NativeHalfCodes.h"
#include "GpuScanoutTiming.h"
#include "ScanoutScaleMetallib.h"

// The conversion kernel's AIR and the frontend's loader for bare AIR (both in the plugin; weak, so a device without them only blits).
extern "C" const void *nmb_scanout_convert_air(size_t *length) __attribute__((weak_import));
extern "C" id native_bridge_metal_library_with_air(const void *bytes, size_t length) __attribute__((weak_import));
extern "C" bool NBScanoutUsesHostImport(id<MTLBuffer>) __attribute__((weak_import));
extern "C" bool NBScanoutReadCommandTiming(id<MTLCommandBuffer>, uint64_t *) __attribute__((weak_import));
extern "C" bool NBScanoutTrackSubmission(id<MTLCommandBuffer>) __attribute__((weak_import));
extern "C" void NBScanoutWaitForCompletion(id<MTLCommandBuffer>, void (^)(void)) __attribute__((weak_import));

namespace gpupresent {

// Measurement only: when set, the copy covers the upper half of the rows (the GPU cost of the copy is what is being measured).
inline std::atomic<bool> gHalfRows{false};
inline uint64_t uptimeUs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000; }

struct Scanout {
    void *base;       // writable mapping of the firmware framebuffer (page aligned)
    size_t bytes;     // whole extent, a multiple of the page size
    size_t stride;    // bytes per row
    uint32_t width, height;
};

struct Frame {
    const void *base; // page-aligned mapping of the surface pages
    size_t bytes;     // allocation size, a multiple of the page size
    size_t stride;
    uint32_t width, height;
    uint32_t mapping; // the kernel's id for this mapping of the surface (0: none, imported for this frame only)
    uint32_t format;  // NGP_BGRX8888, NGP_RGBA16F_LINEAR or NGP_RGBA16F_ENCODED
};

enum Result { kOk = 0, kBadFrame, kBadScanout, kNoResource, kGpuFailed };

class Presenter {
    struct Target { Scanout scanout; id<MTLBuffer> buffer; };
public:
    explicit Presenter(id<MTLDevice> device) : device_(device), queue_([device newCommandQueue]) {
        warmPipelines();
    }
    void warmPipelines() {
        if (!device_) return;
        (void)scalePipeline(scaleOpaque_, scaleOpaqueFailed_, @"scanout_scale_opaque");
        (void)pipeline(opaque_, opaqueFailed_, @"scanout_opaque");
        (void)scalePipeline(convertP3_10_, convertP3_10Failed_, @"scanout_convert_p3_10bit");
    }
    Presenter(id<MTLDevice> device, const Scanout &scanout) : Presenter(device) {
        attach(0, scanout, nil);
    }
    // Target 0 is the legacy scanout. V2 slots start at target 1 and share this queue and source cache.
    bool attach(unsigned index, const Scanout &scanout, void (^release)(void *, NSUInteger)) {
        if (index > NGP_FLIP_MAX_SLOTS || targets_[index].buffer || !validScanout(scanout) || !queue_) return false;
        id<MTLBuffer> buffer = [device_ newBufferWithBytesNoCopy:scanout.base length:scanout.bytes
                                                      options:MTLResourceStorageModeShared deallocator:release];
        if (!buffer) return false;
        targets_[index] = {scanout, buffer};
        return true;
    }
    bool ready(unsigned index = 0) const { return index <= NGP_FLIP_MAX_SLOTS && targets_[index].buffer != nil; }
    bool imported(unsigned index) const {
        return ready(index) && NBScanoutUsesHostImport && NBScanoutUsesHostImport(targets_[index].buffer);
    }
    void releaseLegacyTarget() { targets_[0] = {}; }
    const Scanout &scanout(unsigned index) const { return targets_[index].scanout; }
    // One frame: encodes the GPU copy, commits, waits for the GPU. Rows are copied as whole rows of width*4 bytes.
    Result present(const Frame &frame, unsigned index = 0, NGPFlipTimedComplete *timing = nullptr,
                   NGPFlipGpuTimingComplete *gpu = nullptr, void (^queued)(void) = nil) {
        if (!ready(index)) return kBadScanout;
        const Target &target = targets_[index];
        const Scanout &scanout = target.scanout;
        const bool halfFloat = frame.format == NGP_RGBA16F_LINEAR || frame.format == NGP_RGBA16F_ENCODED ||
                               frame.format == NGP_RGBA16F_LINEAR_P3_10 || frame.format == NGP_RGBA16F_ENCODED_P3_10 ||
                               frame.format == NGP_RGBA16F_LINEAR_P3_DIRECT_10 || frame.format == NGP_RGBA16F_ENCODED_P3_DIRECT_10;
        const bool bgra = frame.format == NGP_BGRX8888 || frame.format == NGP_BGRX8888_TO_P3_10;
        if (!halfFloat && !bgra) return kBadFrame;
        const size_t page = (size_t)getpagesize(), row = (size_t)frame.width * (halfFloat ? 8 : 4);
        if (!frame.base || ((uintptr_t)frame.base & (page - 1)) || !frame.bytes || (frame.bytes & (page - 1)) ||
            !frame.width || !frame.height || frame.width > scanout.width || frame.height > scanout.height ||
            frame.stride < row || frame.bytes < row || (frame.height - 1) > (frame.bytes - row) / frame.stride ||
            frame.stride / 4 > UINT32_MAX) return kBadFrame;
        const bool scaled = frame.width != scanout.width || frame.height != scanout.height;
        if (halfFloat) {
            if (!scaled && (frame.format == NGP_RGBA16F_LINEAR || frame.format == NGP_RGBA16F_ENCODED))
                return convert(frame, target, timing, gpu, queued);
            return convertScale(frame, target, timing, gpu, queued);
        }
        if (scaled || frame.format == NGP_BGRX8888_TO_P3_10)
            return scaleOpaque(frame, target, timing, gpu, queued);
        const uint32_t rows = !index && gHalfRows.load(std::memory_order_relaxed) ? frame.height / 2 : frame.height;
        id<MTLBuffer> source = sourceFor(frame, timing);
        if (!source) return kNoResource;
        if (!(frame.stride & 3) && !(scanout.stride & 3) && pipeline(opaque_, opaqueFailed_, @"scanout_opaque")) {
            id<MTLCommandBuffer> commands = [queue_ commandBuffer];
            id<MTLComputeCommandEncoder> encoder = commands ? [commands computeCommandEncoder] : nil;
            if (!encoder) return kNoResource;
            const uint32_t params[4] = {frame.width, rows, (uint32_t)(frame.stride / 4), (uint32_t)(scanout.stride / 4)};
            [encoder setComputePipelineState:opaque_];
            [encoder setBuffer:source offset:0 atIndex:0];
            [encoder setBuffer:target.buffer offset:0 atIndex:1];
            [encoder setBytes:params length:sizeof params atIndex:3];
            [encoder dispatchThreadgroups:MTLSizeMake((frame.width + 15) / 16, (rows + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
            [encoder endEncoding];
            return finish(commands, timing, gpu, queued);
        }
        id<MTLCommandBuffer> commands = [queue_ commandBuffer];
        id<MTLBlitCommandEncoder> blit = commands ? [commands blitCommandEncoder] : nil;
        if (!blit) return kNoResource;
        if (frame.stride == scanout.stride) {
            // Equal pitch: the rows are one contiguous run.
            [blit copyFromBuffer:source sourceOffset:0 toBuffer:target.buffer destinationOffset:0 size:frame.stride * (rows - 1) + row];
        } else {
            // A linear texture over the surface pages reads them with the surface's pitch and writes the scanout's pitch.
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:frame.width
                                                                                       height:frame.height mipmapped:NO];
            d.storageMode = MTLStorageModeShared;
            d.usage = MTLTextureUsageShaderRead;
            if (frame.stride % [device_ minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatBGRA8Unorm]) {
                for (uint32_t y = 0; y < rows; ++y)
                    [blit copyFromBuffer:source sourceOffset:y * frame.stride toBuffer:target.buffer destinationOffset:y * scanout.stride size:row];
            } else {
                id<MTLTexture> texture = [source newTextureWithDescriptor:d offset:0 bytesPerRow:frame.stride];
                if (!texture) {[blit endEncoding]; return kNoResource;}
                [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(frame.width, rows, 1) toBuffer:target.buffer destinationOffset:0
                    destinationBytesPerRow:scanout.stride destinationBytesPerImage:scanout.stride * frame.height];
            }
        }
        [blit endEncoding];
        return finish(commands, timing, gpu, queued);
    }
private:
    // A half-float frame: one thread per pixel, 16 x 8 threads a group (the kernel skips threads past the edges).
    Result convert(const Frame &frame, const Target &target, NGPFlipTimedComplete *timing,
                   NGPFlipGpuTimingComplete *gpu, void (^queued)(void)) {
        const Scanout &scanout = target.scanout;
        if ((frame.stride & 3) || (scanout.stride & 3)) return kBadFrame;
        const bool encoded = frame.format == NGP_RGBA16F_ENCODED;
        if (!pipeline(convert_, convertFailed_, @"scanout_convert") || !table(encoded)) return kNoResource;
        id<MTLBuffer> source = sourceFor(frame, timing);
        if (!source) return kNoResource;
        id<MTLCommandBuffer> commands = [queue_ commandBuffer];
        id<MTLComputeCommandEncoder> encoder = commands ? [commands computeCommandEncoder] : nil;
        if (!encoder) return kNoResource;
        const uint32_t params[4] = {frame.width, frame.height, (uint32_t)(frame.stride / 4), (uint32_t)(scanout.stride / 4)};
        [encoder setComputePipelineState:convert_];
        [encoder setBuffer:source offset:0 atIndex:0];
        [encoder setBuffer:target.buffer offset:0 atIndex:1];
        [encoder setBuffer:tables_[encoded] offset:0 atIndex:2];
        [encoder setBytes:params length:sizeof params atIndex:3];
        [encoder dispatchThreadgroups:MTLSizeMake((frame.width + 15) / 16, (frame.height + 7) / 8, 1)
                threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
        [encoder endEncoding];
        return finish(commands, timing, gpu, queued);
    }
    static Result finish(id<MTLCommandBuffer> commands, NGPFlipTimedComplete *timing,
                         NGPFlipGpuTimingComplete *gpu, void (^queued)(void)) {
        const bool tracked = queued && NBScanoutTrackSubmission && NBScanoutWaitForCompletion &&
                             NBScanoutTrackSubmission(commands);
        const ClockOffset before = gpu ? scanoutClockOffset() : ClockOffset{};
        if (timing) timing->encoded_us = uptimeUs();
        [commands commit];
        if (timing) timing->committed_us = uptimeUs();
        if (tracked) NBScanoutWaitForCompletion(commands, queued);
        else [commands waitUntilCompleted];
        if (timing) timing->waited_us = uptimeUs();
        if (commands.status != MTLCommandBufferStatusCompleted) return kGpuFailed;
        if (gpu && NBScanoutReadCommandTiming) {
            const ClockOffset after = scanoutClockOffset();
            uint64_t runtimeTimes[5] = {};
            if (NBScanoutReadCommandTiming(commands, runtimeTimes))
                recordGpuTiming(*gpu, runtimeTimes, before, after);
        }
        return kOk;
    }
    struct ScaleParams {
        uint32_t dstW, dstH, srcW, srcH;
        uint32_t srcStride, dstStride, stepX, stepY;
        uint32_t flags, pad0, pad1, pad2;
    };
    Result scaleOpaque(const Frame &frame, const Target &target, NGPFlipTimedComplete *timing,
                       NGPFlipGpuTimingComplete *gpu, void (^queued)(void)) {
        const Scanout &scanout = target.scanout;
        if ((frame.stride & 3) || (scanout.stride & 3)) return kBadFrame;
        if (!scalePipeline(scaleOpaque_, scaleOpaqueFailed_, @"scanout_scale_opaque")) return kNoResource;
        id<MTLBuffer> source = sourceFor(frame, timing);
        if (!source) return kNoResource;
        id<MTLCommandBuffer> commands = [queue_ commandBuffer];
        id<MTLComputeCommandEncoder> encoder = commands ? [commands computeCommandEncoder] : nil;
        if (!encoder) return kNoResource;
        const bool out10 = frame.format == NGP_BGRX8888_TO_P3_10;
        const bool scaled = frame.width != scanout.width || frame.height != scanout.height;
        const ScaleParams params = {
            scanout.width, scanout.height, frame.width, frame.height,
            (uint32_t)(frame.stride / 4), (uint32_t)(scanout.stride / 4),
            (uint32_t)(((uint64_t)frame.width << 19) / scanout.width),
            (uint32_t)(((uint64_t)frame.height << 19) / scanout.height),
            (out10 ? 1u : 0u) | (scaled ? 4u : 0u), 0u, 0u, 0u
        };
        [encoder setComputePipelineState:scaleOpaque_];
        [encoder setBuffer:source offset:0 atIndex:0];
        [encoder setBuffer:target.buffer offset:0 atIndex:1];
        [encoder setBytes:&params length:sizeof params atIndex:3];
        [encoder dispatchThreadgroups:MTLSizeMake((scanout.width + 15) / 16, (scanout.height + 7) / 8, 1)
                threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
        [encoder endEncoding];
        return finish(commands, timing, gpu, queued);
    }
    Result convertScale(const Frame &frame, const Target &target, NGPFlipTimedComplete *timing,
                        NGPFlipGpuTimingComplete *gpu, void (^queued)(void)) {
        const Scanout &scanout = target.scanout;
        if ((frame.stride & 3) || (scanout.stride & 3)) return kBadFrame;
        const bool encoded = frame.format == NGP_RGBA16F_ENCODED ||
                             frame.format == NGP_RGBA16F_ENCODED_P3_10 ||
                             frame.format == NGP_RGBA16F_ENCODED_P3_DIRECT_10;
        const bool out10 = frame.format == NGP_RGBA16F_LINEAR_P3_10 ||
                           frame.format == NGP_RGBA16F_ENCODED_P3_10 ||
                           frame.format == NGP_RGBA16F_LINEAR_P3_DIRECT_10 ||
                           frame.format == NGP_RGBA16F_ENCODED_P3_DIRECT_10;
        const bool applyMat = frame.format == NGP_RGBA16F_LINEAR_P3_10 ||
                              frame.format == NGP_RGBA16F_ENCODED_P3_10;
        const bool scaled = frame.width != scanout.width || frame.height != scanout.height;
        if (!scalePipeline(convertP3_10_, convertP3_10Failed_, @"scanout_convert_p3_10bit") || !floatTable(encoded))
            return kNoResource;
        id<MTLBuffer> source = sourceFor(frame, timing);
        if (!source) return kNoResource;
        id<MTLCommandBuffer> commands = [queue_ commandBuffer];
        id<MTLComputeCommandEncoder> encoder = commands ? [commands computeCommandEncoder] : nil;
        if (!encoder) return kNoResource;
        const ScaleParams params = {
            scanout.width, scanout.height, frame.width, frame.height,
            (uint32_t)(frame.stride / 4), (uint32_t)(scanout.stride / 4),
            (uint32_t)(((uint64_t)frame.width << 19) / scanout.width),
            (uint32_t)(((uint64_t)frame.height << 19) / scanout.height),
            (out10 ? 1u : 0u) | (applyMat ? 2u : 0u) | (scaled ? 4u : 0u) | (encoded ? 8u : 0u), 0u, 0u, 0u
        };
        [encoder setComputePipelineState:convertP3_10_];
        [encoder setBuffer:source offset:0 atIndex:0];
        [encoder setBuffer:target.buffer offset:0 atIndex:1];
        [encoder setBuffer:floatTables_[encoded] offset:0 atIndex:2];
        [encoder setBytes:&params length:sizeof params atIndex:3];
        [encoder dispatchThreadgroups:MTLSizeMake((scanout.width + 15) / 16, (scanout.height + 7) / 8, 1)
                threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
        [encoder endEncoding];
        return finish(commands, timing, gpu, queued);
    }
    bool scalePipeline(__strong id<MTLComputePipelineState> &state, bool &failed, NSString *name) {
        if (state || failed) return state != nil;
        failed = true;
        if (!scaleLibrary_) {
            dispatch_data_t dd = dispatch_data_create(kScanoutScaleMetallib, sizeof kScanoutScaleMetallib, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            NSError *libErr = nil;
            scaleLibrary_ = dd ? [device_ newLibraryWithData:dd error:&libErr] : nil;
        }
        id<MTLFunction> function = [scaleLibrary_ newFunctionWithName:name];
        NSError *error = nil;
        state = function ? [device_ newComputePipelineStateWithFunction:function error:&error] : nil;
        if (state && state.maxTotalThreadsPerThreadgroup < 128) state = nil;
        failed = state == nil;
        return state != nil;
    }
    id<MTLBuffer> floatTable(bool encoded) {
        if (floatTables_[encoded]) return floatTables_[encoded];
        id<MTLBuffer> buffer = [device_ newBufferWithLength:65536 * sizeof(float) options:MTLResourceStorageModeShared];
        if (!buffer) return nil;
        float *lut = (float *)buffer.contents;
        for (uint32_t bits = 0; bits < 65536; ++bits) {
            const uint32_t mag = bits & 0x7fffu;
            float v = 0.0f;
            if (mag > 0x7c00u) {
                v = 0.0f;
            } else if (mag == 0x7c00u) {
                v = (bits & 0x8000u) ? -65504.0f : 65504.0f;
            } else {
                const uint16_t h16 = (uint16_t)bits;
                __fp16 hf;
                memcpy(&hf, &h16, sizeof hf);
                v = (float)hf;
            }
            if (encoded) {
                const float a = fabsf(v);
                const float lin = (a <= 0.04045f) ? (a / 12.92f) : powf((a + 0.055f) / 1.055f, 2.4f);
                lut[bits] = (v < 0.0f) ? -lin : lin;
            } else {
                lut[bits] = v;
            }
        }
        floatTables_[encoded] = buffer;
        return buffer;
    }
    // A kernel of the scanout library, made once; a failure is not retried (every later half-float frame then goes back to the display
    // driver's own path, every BGRA frame to the blit).
    bool pipeline(__strong id<MTLComputePipelineState> &state, bool &failed, NSString *name) {
        if (state || failed) return state != nil;
        failed = true;
        if (!nmb_scanout_convert_air || !native_bridge_metal_library_with_air) return false;
        size_t length = 0;
        const void *air = nmb_scanout_convert_air(&length);
        id<MTLLibrary> library = air && length ? native_bridge_metal_library_with_air(air, length) : nil;
        id<MTLFunction> function = [library newFunctionWithName:name];
        NSError *error = nil;
        state = function ? [device_ newComputePipelineStateWithFunction:function error:&error] : nil;
        if (state && state.maxTotalThreadsPerThreadgroup < 128) state = nil;
        failed = state == nil;
        return state != nil;
    }
    // The 8-bit code of every 16-bit half pattern, as 32-bit words (65536 of them, 256 KiB).
    id<MTLBuffer> table(bool encoded) {
        if (tables_[encoded]) return tables_[encoded];
        id<MTLBuffer> buffer = [device_ newBufferWithLength:65536 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (!buffer) return nil;
        uint32_t *codes = (uint32_t *)buffer.contents;
        for (uint32_t bits = 0; bits < 65536; ++bits) codes[bits] = native_half::code((uint16_t)bits, encoded);
        tables_[encoded] = buffer;
        return buffer;
    }
    // The compositor cycles through a few surfaces and the kernel keeps each one's mapping under one id, so the GPU import (pinning and
    // mapping the pages, milliseconds per frame otherwise) is made once per surface. The kernel keeps more mappings (6) than kSources, so
    // every import cached here still has its mapping.
    static constexpr unsigned kSources = 4;
    struct Source { uint32_t mapping; const void *base; size_t bytes; uint64_t used; id<MTLBuffer> buffer; };
    id<MTLBuffer> sourceFor(const Frame &frame, NGPFlipTimedComplete *timing) {
        if (timing) timing->source_begin_us = uptimeUs();
        id<MTLBuffer> source = sourceFor(frame);
        if (timing) timing->source_end_us = uptimeUs();
        return source;
    }
    id<MTLBuffer> sourceFor(const Frame &frame) {
        if (!frame.mapping)
            return [device_ newBufferWithBytesNoCopy:(void *)frame.base length:frame.bytes options:MTLResourceStorageModeShared deallocator:nil];
        unsigned victim = 0;
        for (unsigned i = 0; i < kSources; ++i) {
            Source &s = sources_[i];
            if (s.buffer && s.mapping == frame.mapping && s.base == frame.base && s.bytes == frame.bytes) {s.used = ++uses_; return s.buffer;}
            if (!sources_[i].buffer || sources_[i].used < sources_[victim].used) victim = i;
        }
        id<MTLBuffer> buffer = [device_ newBufferWithBytesNoCopy:(void *)frame.base length:frame.bytes options:MTLResourceStorageModeShared deallocator:nil];
        if (buffer) sources_[victim] = {frame.mapping, frame.base, frame.bytes, ++uses_, buffer};
        return buffer;
    }
    static bool validScanout(const Scanout &scanout) {
        const size_t page = (size_t)getpagesize();
        return scanout.base && !((uintptr_t)scanout.base & (page - 1)) && scanout.bytes && !(scanout.bytes & (page - 1)) &&
               scanout.width && scanout.height && scanout.stride >= (size_t)scanout.width * 4 &&
               scanout.stride <= scanout.bytes / scanout.height && scanout.stride / 4 <= UINT32_MAX;
    }
    id<MTLDevice> device_;
    id<MTLCommandQueue> queue_;
    Target targets_[1 + NGP_FLIP_MAX_SLOTS] = {};
    id<MTLLibrary> scaleLibrary_ = nil;
    id<MTLComputePipelineState> convert_ = nil, opaque_ = nil, scaleOpaque_ = nil, convertP3_10_ = nil;
    bool convertFailed_ = false, opaqueFailed_ = false, scaleOpaqueFailed_ = false, convertP3_10Failed_ = false;
    id<MTLBuffer> tables_[2] = {nil, nil};
    id<MTLBuffer> floatTables_[2] = {nil, nil};
    Source sources_[kSources] = {};
    uint64_t uses_ = 0;
};

}  // namespace gpupresent

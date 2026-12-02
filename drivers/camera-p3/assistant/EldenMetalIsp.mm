/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Metal Compute + IOSurface NV12 ISP Implementation with automatic NEON CPU fallback. */

#import "EldenMetalIsp.h"
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#include <string.h>

namespace {

/* Must match EldenIspParams & EldenIspGpuStats in EldenIspKernels.metal verbatim. */
struct MetalIspParams {
    uint32_t width;
    uint32_t height;
    uint32_t raw_stride;
    uint32_t bayer_order;
    uint32_t matrix;
    uint32_t black_level_10b;
    uint32_t rotation_deg;
    uint32_t apply_gamma;
    float    gain_r;
    float    gain_g;
    float    gain_b;
    float    blc_scale;
};

struct MetalIspGpuStats {
    uint32_t sum_r_lo;
    uint32_t sum_g_lo;
    uint32_t sum_b_lo;
    uint32_t awb_samples;
    uint32_t luma_sum_lo;
    uint32_t luma_samples;
    uint32_t hist[16];
};

static CVPixelBufferPoolRef createNv12Pool(uint32_t outW, uint32_t outH)
{
    NSDictionary *pbAttrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(outW),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(outH),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey: @YES,
        (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @(64),
    };
    NSDictionary *poolAttrs = @{
        (__bridge NSString *)kCVPixelBufferPoolMinimumBufferCountKey: @(10),
        (__bridge NSString *)kCVPixelBufferPoolMaximumBufferAgeKey: @(1.0),
    };
    CVPixelBufferPoolRef pool = nullptr;
    if (CVPixelBufferPoolCreate(kCFAllocatorDefault,
                                (__bridge CFDictionaryRef)poolAttrs,
                                (__bridge CFDictionaryRef)pbAttrs,
                                &pool) != kCVReturnSuccess) {
        return nullptr;
    }
    return pool;
}

} // namespace

@implementation EldenMetalIsp {
    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    id<MTLComputePipelineState> _pipeline;
    id<MTLBuffer> _rawScratch;
    size_t _rawScratchLen;
    id<MTLBuffer> _statsBuf;
    MTLTextureDescriptor *_cachedYDesc;
    MTLTextureDescriptor *_cachedUVDesc;
    CVPixelBufferPoolRef _pool;
    uint32_t _poolW;
    uint32_t _poolH;
    BOOL _preferMetal;
}

- (instancetype)initWithMetalLibraryPath:(NSString *)metallibPath
                         metalSourcePath:(NSString *)metalSourcePath
                             preferMetal:(BOOL)preferMetal
{
    self = [super init];
    if (!self) return nil;

    _preferMetal = preferMetal;
    if (preferMetal) {
        [self setupMetalWithLibraryPath:metallibPath sourcePath:metalSourcePath];
    }
    return self;
}

- (void)dealloc
{
    if (_pool) {
        CVPixelBufferPoolRelease(_pool);
        _pool = nullptr;
    }
}

- (BOOL)metalAvailable
{
    return (_device != nil && _queue != nil && _pipeline != nil);
}

- (BOOL)usingMetal
{
    return _preferMetal && self.metalAvailable;
}

- (void)setupMetalWithLibraryPath:(NSString *)metallibPath sourcePath:(NSString *)sourcePath
{
    _device = MTLCreateSystemDefaultDevice();
    if (!_device) return;

    NSError *err = nil;
    id<MTLLibrary> lib = nil;
    if (metallibPath.length > 0 && [[NSFileManager defaultManager] fileExistsAtPath:metallibPath]) {
        NSURL *url = [NSURL fileURLWithPath:metallibPath];
        lib = [_device newLibraryWithURL:url error:&err];
    }
    if (!lib && sourcePath.length > 0 && [[NSFileManager defaultManager] fileExistsAtPath:sourcePath]) {
        NSString *src = [NSString stringWithContentsOfFile:sourcePath encoding:NSUTF8StringEncoding error:&err];
        if (src.length > 0) {
            MTLCompileOptions *opts = [MTLCompileOptions new];
            lib = [_device newLibraryWithSource:src options:opts error:&err];
        }
    }
    if (!lib) {
        _device = nil;
        return;
    }

    id<MTLFunction> fn = [lib newFunctionWithName:@"elden_isp_raw10_to_nv12"];
    if (!fn) {
        _device = nil;
        return;
    }

    _pipeline = [_device newComputePipelineStateWithFunction:fn error:&err];
    if (!_pipeline) {
        _device = nil;
        return;
    }
    _queue = [_device newCommandQueue];
    _statsBuf = [_device newBufferWithLength:sizeof(MetalIspGpuStats) options:MTLResourceStorageModeShared];
    if (!_queue || !_statsBuf) {
        _device = nil;
        _pipeline = nil;
        _queue = nil;
        _statsBuf = nil;
    }
}

- (BOOL)ensurePoolWidth:(uint32_t)outW height:(uint32_t)outH
{
    if (_pool && _poolW == outW && _poolH == outH) return YES;
    if (_pool) {
        CVPixelBufferPoolRelease(_pool);
        _pool = nullptr;
    }
    _pool = createNv12Pool(outW, outH);
    if (!_pool) return NO;
    _poolW = outW;
    _poolH = outH;
    _cachedYDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                      width:outW
                                                                     height:outH
                                                                  mipmapped:NO];
    _cachedYDesc.usage = MTLTextureUsageShaderWrite;
    _cachedYDesc.storageMode = MTLStorageModeShared;
    _cachedUVDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                       width:outW / 2u
                                                                      height:outH / 2u
                                                                   mipmapped:NO];
    _cachedUVDesc.usage = MTLTextureUsageShaderWrite;
    _cachedUVDesc.storageMode = MTLStorageModeShared;
    return YES;
}

- (nullable CVPixelBufferRef)processRaw10Bytes:(const uint8_t *)raw10
                                     byteCount:(size_t)byteCount
                                        config:(const EldenIspConfig *)config
                                      statsOut:(nullable EldenIspStats *)statsOut
                                         error:(NSError * _Nullable *)outError
{
    if (!raw10 || !config) {
        if (outError) {
            *outError = [NSError errorWithDomain:@"EldenMetalIsp" code:-22 userInfo:nil];
        }
        return nullptr;
    }

    uint32_t outW = 0u, outH = 0u;
    if (elden_isp_output_dims(config->width, config->height, config->rotation_deg, &outW, &outH) != 0) {
        if (outError) {
            *outError = [NSError errorWithDomain:@"EldenMetalIsp" code:-22 userInfo:nil];
        }
        return nullptr;
    }
    const size_t minBytes = (size_t)config->raw_stride * (size_t)config->height;
    if (byteCount < minBytes) {
        if (outError) {
            *outError = [NSError errorWithDomain:@"EldenMetalIsp" code:-22 userInfo:nil];
        }
        return nullptr;
    }
    if (![self ensurePoolWidth:outW height:outH]) {
        if (outError) {
            *outError = [NSError errorWithDomain:@"EldenMetalIsp" code:-12 userInfo:nil];
        }
        return nullptr;
    }

    CVPixelBufferRef pb = nullptr;
    if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, _pool, &pb) != kCVReturnSuccess || !pb) {
        if (outError) {
            *outError = [NSError errorWithDomain:@"EldenMetalIsp" code:-12 userInfo:nil];
        }
        return nullptr;
    }

    if (self.usingMetal) {
        IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
        if (surf && _cachedYDesc && _cachedUVDesc) {
            id<MTLTexture> yTex = [_device newTextureWithDescriptor:_cachedYDesc iosurface:surf plane:0];
            id<MTLTexture> uvTex = [_device newTextureWithDescriptor:_cachedUVDesc iosurface:surf plane:1];

            if (yTex && uvTex) {
                /* Zero-copy page-aligned wrap when raw10 is page-aligned (kernel DMA slots are 4096 B aligned!),
                 * else reuse persistent shared staging buffer. */
                id<MTLBuffer> rawBuf = nil;
                const uintptr_t addr = reinterpret_cast<uintptr_t>(raw10);
                if ((addr & 4095u) == 0u && (byteCount & 4095u) == 0u) {
                    rawBuf = [_device newBufferWithBytesNoCopy:const_cast<uint8_t *>(raw10)
                                                        length:byteCount
                                                       options:MTLResourceStorageModeShared
                                                   deallocator:nil];
                }
                if (!rawBuf) {
                    if (!_rawScratch || _rawScratchLen < minBytes) {
                        _rawScratch = [_device newBufferWithLength:minBytes options:MTLResourceStorageModeShared];
                        _rawScratchLen = _rawScratch ? minBytes : 0u;
                    }
                    if (_rawScratch) {
                        memcpy(_rawScratch.contents, raw10, minBytes);
                        rawBuf = _rawScratch;
                    }
                }

                if (rawBuf) {
                    memset(_statsBuf.contents, 0, sizeof(MetalIspGpuStats));
                    MetalIspParams mp = {};
                    mp.width           = config->width;
                    mp.height          = config->height;
                    mp.raw_stride      = config->raw_stride;
                    mp.bayer_order     = static_cast<uint32_t>(config->bayer);
                    mp.matrix          = static_cast<uint32_t>(config->matrix);
                    mp.black_level_10b = config->black_level_10b;
                    mp.rotation_deg    = config->rotation_deg;
                    mp.apply_gamma     = config->apply_gamma ? 1u : 0u;
                    mp.gain_r          = (config->awb_gain_r_q8 ? config->awb_gain_r_q8 : 256.0f) / 256.0f;
                    mp.gain_g          = (config->awb_gain_g_q8 ? config->awb_gain_g_q8 : 256.0f) / 256.0f;
                    mp.gain_b          = (config->awb_gain_b_q8 ? config->awb_gain_b_q8 : 256.0f) / 256.0f;
                    const float effBl  = (config->black_level_10b >= 1022u) ? 0.0f : (float)config->black_level_10b;
                    mp.blc_scale       = 1023.0f / (1023.0f - effBl);

                    @autoreleasepool {
                        id<MTLCommandBuffer> cmd = [_queue commandBufferWithUnretainedReferences];
                        if (!cmd) cmd = [_queue commandBuffer];
                        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
                        [enc setComputePipelineState:_pipeline];
                        [enc setBuffer:rawBuf offset:0 atIndex:0];
                        [enc setBytes:&mp length:sizeof(mp) atIndex:1];
                        [enc setBuffer:_statsBuf offset:0 atIndex:2];
                        [enc setTexture:yTex atIndex:0];
                        [enc setTexture:uvTex atIndex:1];

                        const MTLSize tg = MTLSizeMake(8, 8, 1);
                        const MTLSize grid = MTLSizeMake(config->width / 2u, config->height / 2u, 1);
                        [enc dispatchThreads:grid threadsPerThreadgroup:tg];
                        [enc endEncoding];
                        [cmd commit];
                        [cmd waitUntilCompleted];

                        if (cmd.status == MTLCommandBufferStatusCompleted) {
                            if (statsOut) {
                                const auto *gs = static_cast<const MetalIspGpuStats *>(_statsBuf.contents);
                                memset(statsOut, 0, sizeof(*statsOut));
                                statsOut->sum_r        = static_cast<uint64_t>(gs->sum_r_lo) << 2;
                                statsOut->sum_g        = static_cast<uint64_t>(gs->sum_g_lo) << 2;
                                statsOut->sum_b        = static_cast<uint64_t>(gs->sum_b_lo) << 2;
                                statsOut->awb_samples  = gs->awb_samples;
                                statsOut->luma_sum     = static_cast<uint64_t>(gs->luma_sum_lo) << 2;
                                statsOut->luma_samples = static_cast<uint64_t>(gs->luma_samples) << 2;
                                uint64_t histTotal = 0u;
                                for (uint32_t b = 0u; b < ELDEN_ISP_HIST_BINS; ++b) {
                                    statsOut->hist[b] = gs->hist[b];
                                    histTotal += gs->hist[b];
                                }
                                if (gs->luma_samples > 0u) {
                                    statsOut->mean_y = static_cast<uint8_t>(gs->luma_sum_lo / gs->luma_samples);
                                }
                                uint64_t acc = 0u, half = histTotal / 2u;
                                for (uint32_t b = 0u; b < ELDEN_ISP_HIST_BINS; ++b) {
                                    acc += gs->hist[b];
                                    if (acc >= half) {
                                        statsOut->p50_y = static_cast<uint8_t>(b * 16u + 8u);
                                        break;
                                    }
                                }
                            }
                            return pb;
                        }
                    }
                }
            }
        }
    }

    /* Automatic NEON CPU fallback (zero-copy direct write into CVPixelBuffer IOSurface planes). */
    CVPixelBufferLockBaseAddress(pb, 0);
    auto *yBase  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    auto *uvBase = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const uint32_t yStride  = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(pb, 0));
    const uint32_t uvStride = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
    const int rc = elden_isp_process_frame_neon(config, raw10, yBase, yStride, uvBase, uvStride, statsOut);
    CVPixelBufferUnlockBaseAddress(pb, 0);

    if (rc != 0) {
        CVPixelBufferRelease(pb);
        if (outError) {
            *outError = [NSError errorWithDomain:@"EldenMetalIsp" code:rc userInfo:nil];
        }
        return nullptr;
    }
    return pb;
}

@end

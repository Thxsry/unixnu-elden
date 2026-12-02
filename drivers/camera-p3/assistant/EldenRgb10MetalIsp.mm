/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 830 Metal GPU Compute ISP Runner (Objective-C++):
 *   - Loads embedded precompiled iOS .metallib via dispatch_data_create + newLibraryWithData:error:
 *     (zero filesystem/sandbox/MTLCompilerService dependency on TB322FC!).
 *   - Also supports optional runtime source compilation when optional_source_path is passed
 *     (used by macOS host Metal unit tests).
 *   - Uses a persistent MTLResourceStorageModeShared staging buffer for RGB10 input and wraps
 *     the destination CVPixelBuffer's IOSurface as two separate single-plane textures
 *     (plane 0 R8Unorm Y, plane 1 RG8Unorm UV) matching Turnip's Track A '420f' support.
 *   - Returns non-zero cleanly on ANY GPU/pipeline/command-buffer error so EldenCamAssistant
 *     immediately falls back to ARM64 NEON with zero crashes or dropped streams. */

#import "EldenRgb10MetalIsp.h"

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(ELDEN_HAS_EMBEDDED_METALLIB)
#include "EldenRgb10MetalLib.h"
#endif

namespace {

static constexpr uint32_t kMetalTexCacheSlots = 12u;

struct MetalTexCacheEntry {
    IOSurfaceID    surfId;
    uintptr_t      surfPtr;
    uint32_t       dstW;
    uint32_t       dstH;
    uint64_t       lastUse;
    id<MTLTexture> texY;
    id<MTLTexture> texUV;
};

static uint64_t metalNowUs(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000ULL;
}

struct MetalRgb10Params {
    uint32_t src_w;
    uint32_t src_h;
    uint32_t dst_w;
    uint32_t dst_h;

    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t crop_w;
    uint32_t crop_h;

    uint32_t black_level;
    uint32_t flip180;
    float    lsc_k1;
    float    lsc_k2;

    float    gain_r;
    float    gain_g;
    float    gain_b;
    float    denoise_strength;

    float    sharpen_strength;
    float    sharpen_coring;
    float    denoise_sigma;
    float    _pad0;

    float    ccm_row0[4];
    float    ccm_row1[4];
    float    ccm_row2[4];
};

static_assert(sizeof(MetalRgb10Params) == 128, "MetalRgb10Params must match MSL layout (128 bytes)");

static void copyErr(char *buf, size_t len, const char *msg)
{
    if (!buf || len == 0) return;
    snprintf(buf, len, "%s", msg ? msg : "unknown error");
}

} // namespace

struct EldenRgb10MetalIsp {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> pipeline;
    id<MTLBuffer> stagingBuf;
    size_t stagingLen;
    MTLTextureDescriptor *cachedYDesc;
    MTLTextureDescriptor *cachedUVDesc;
    uint32_t cachedDstW;
    uint32_t cachedDstH;
    MetalTexCacheEntry texCache[kMetalTexCacheSlots];
    uint64_t texCacheTick;
    EldenRgb10MetalStats stats;
    char deviceName[128];
    uint32_t consecutiveFailures;
};

static void flushTexCacheLocked(EldenRgb10MetalIsp *ctx)
{
    if (!ctx) return;
    for (uint32_t i = 0u; i < kMetalTexCacheSlots; ++i) {
        ctx->texCache[i].surfId = 0u;
        ctx->texCache[i].surfPtr = 0u;
        ctx->texCache[i].dstW = 0u;
        ctx->texCache[i].dstH = 0u;
        ctx->texCache[i].lastUse = 0ULL;
        ctx->texCache[i].texY = nil;
        ctx->texCache[i].texUV = nil;
    }
    ctx->texCacheTick = 0ULL;
}

EldenRgb10MetalIsp *elden_rgb10_metal_isp_create(const char *optional_source_path,
                                                 char *err_buf, size_t err_buf_len)
{
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            copyErr(err_buf, err_buf_len, "MTLCreateSystemDefaultDevice returned nil");
            return nullptr;
        }

        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            copyErr(err_buf, err_buf_len, "newCommandQueue returned nil");
            return nullptr;
        }

        id<MTLLibrary> lib = nil;
        NSError *err = nil;

#if defined(ELDEN_HAS_EMBEDDED_METALLIB)
        if (!optional_source_path || optional_source_path[0] == '\0') {
            dispatch_data_t libData = dispatch_data_create(
                kEldenRgb10MetalLib,
                (size_t)kEldenRgb10MetalLibLen,
                dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0),
                DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            if (libData) {
                lib = [dev newLibraryWithData:libData error:&err];
            }
        }
#endif

        if (!lib && optional_source_path && optional_source_path[0] != '\0') {
            NSString *path = [NSString stringWithUTF8String:optional_source_path];
            NSString *src = [NSString stringWithContentsOfFile:path
                                                      encoding:NSUTF8StringEncoding
                                                         error:&err];
            if (src.length > 0) {
                MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
                lib = [dev newLibraryWithSource:src options:opts error:&err];
            }
        }

        if (!lib) {
            copyErr(err_buf, err_buf_len,
                    err.localizedDescription.UTF8String ?: "failed to load Metal library");
            return nullptr;
        }

        id<MTLFunction> fn = [lib newFunctionWithName:@"elden_rgb10_isp_nv12"];
        if (!fn) {
            copyErr(err_buf, err_buf_len, "elden_rgb10_isp_nv12 kernel not found in metallib");
            return nullptr;
        }

        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!pso) {
            copyErr(err_buf, err_buf_len,
                    err.localizedDescription.UTF8String ?: "newComputePipelineStateWithFunction failed");
            return nullptr;
        }

        EldenRgb10MetalIsp *ctx = new EldenRgb10MetalIsp();
        ctx->device = dev;
        ctx->queue = q;
        ctx->pipeline = pso;
        ctx->stagingBuf = nil;
        ctx->stagingLen = 0;
        ctx->cachedYDesc = nil;
        ctx->cachedUVDesc = nil;
        ctx->cachedDstW = 0u;
        ctx->cachedDstH = 0u;
        ctx->texCacheTick = 0ULL;
        memset(&ctx->stats, 0, sizeof(ctx->stats));
        ctx->consecutiveFailures = 0;
        const char *name = dev.name.UTF8String;
        snprintf(ctx->deviceName, sizeof(ctx->deviceName), "%s", name ? name : "MetalGPU");
        return ctx;
    }
}

void elden_rgb10_metal_isp_flush_cache(EldenRgb10MetalIsp *ctx)
{
    if (!ctx) return;
    @autoreleasepool {
        flushTexCacheLocked(ctx);
    }
}

void elden_rgb10_metal_isp_destroy(EldenRgb10MetalIsp *ctx)
{
    if (!ctx) return;
    @autoreleasepool {
        flushTexCacheLocked(ctx);
        ctx->cachedYDesc = nil;
        ctx->cachedUVDesc = nil;
        ctx->stagingBuf = nil;
        ctx->pipeline = nil;
        ctx->queue = nil;
        ctx->device = nil;
    }
    delete ctx;
}

const char *elden_rgb10_metal_isp_device_name(const EldenRgb10MetalIsp *ctx)
{
    return ctx ? ctx->deviceName : "none";
}

void elden_rgb10_metal_isp_get_stats(const EldenRgb10MetalIsp *ctx, EldenRgb10MetalStats *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!ctx) return;
    *out = ctx->stats;
}

int elden_rgb10_metal_isp_render_cvpb(EldenRgb10MetalIsp *ctx,
                                      EldenRgb10IspState *st,
                                      const uint32_t *src_rgb10,
                                      uint32_t src_w, uint32_t src_h,
                                      uint16_t black_level,
                                      bool flip180,
                                      CVPixelBufferRef dst_pb,
                                      const EldenRgb10MetalTuning *tuning,
                                      EldenRgb10FrameMetrics *metrics_out)
{
    if (!ctx || !ctx->device || !ctx->queue || !ctx->pipeline || !st || !src_rgb10 || !dst_pb) {
        return -22;
    }
    if (src_w < 8u || src_h < 8u) return -22;

    IOSurfaceRef surf = CVPixelBufferGetIOSurface(dst_pb);
    if (!surf) return -19;

    const uint32_t dst_w = (uint32_t)CVPixelBufferGetWidth(dst_pb);
    const uint32_t dst_h = (uint32_t)CVPixelBufferGetHeight(dst_pb);
    if (dst_w < 8u || dst_h < 8u || (dst_w & 1u) != 0u || (dst_h & 1u) != 0u) {
        return -22;
    }
    if (CVPixelBufferGetPlaneCount(dst_pb) < 2) return -22;

    /* Run identical stride-4 AWB & gentle trim update as NEON. */
    uint32_t awb_samples = 0u;
    elden_rgb10_update_awb_and_trim(st, src_rgb10, src_w, src_h, black_level, &awb_samples);

    uint32_t crop_x = 0u, crop_y = 0u, crop_w = 0u, crop_h = 0u;
    elden_rgb10_compute_crop(src_w, src_h, dst_w, dst_h, st->zoom_factor,
                             &crop_x, &crop_y, &crop_w, &crop_h);
    st->crop_x = crop_x;
    st->crop_y = crop_y;
    st->crop_w = crop_w;
    st->crop_h = crop_h;

    const size_t srcBytes = (size_t)src_w * (size_t)src_h * sizeof(uint32_t);
    const size_t alignedSrcBytes = (srcBytes + 4095u) & ~(size_t)4095u;

    @autoreleasepool {
        if (!ctx->stagingBuf || ctx->stagingLen < srcBytes) {
            ctx->stagingBuf = [ctx->device newBufferWithLength:alignedSrcBytes
                                                        options:MTLResourceStorageModeShared];
            if (!ctx->stagingBuf) {
                ctx->stagingLen = 0;
                ctx->consecutiveFailures++;
                ctx->stats.gpu_errors++;
                return -12;
            }
            ctx->stagingLen = alignedSrcBytes;
            ctx->stats.staging_allocs++;
        }
        memcpy(ctx->stagingBuf.contents, src_rgb10, srcBytes);

        /* Cache MTLTextureDescriptor pair across steady-state frames; flush IOSurface wrapper
         * cache cleanly whenever output dimensions change (e.g. 1080p <-> 720p preset switch). */
        if (!ctx->cachedYDesc || !ctx->cachedUVDesc ||
            ctx->cachedDstW != dst_w || ctx->cachedDstH != dst_h) {
            flushTexCacheLocked(ctx);

            MTLTextureDescriptor *yDesc = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                             width:dst_w
                                            height:dst_h
                                         mipmapped:NO];
            yDesc.usage = MTLTextureUsageShaderWrite;
            yDesc.storageMode = MTLStorageModeShared;

            MTLTextureDescriptor *uvDesc = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                             width:(dst_w >> 1u)
                                            height:(dst_h >> 1u)
                                         mipmapped:NO];
            uvDesc.usage = MTLTextureUsageShaderWrite;
            uvDesc.storageMode = MTLStorageModeShared;

            ctx->cachedYDesc = yDesc;
            ctx->cachedUVDesc = uvDesc;
            ctx->cachedDstW = dst_w;
            ctx->cachedDstH = dst_h;
        }

        /* Reuse IOSurface-backed MTLTexture wrappers across CVPixelBufferPool recycling so
         * Turnip/Metal avoids recreating 2 VkImage+VkImageView handles on every 30fps frame. */
        const IOSurfaceID surfId = IOSurfaceGetID(surf);
        const uintptr_t surfPtr = (uintptr_t)surf;
        id<MTLTexture> texY = nil;
        id<MTLTexture> texUV = nil;
        ctx->texCacheTick++;
        for (uint32_t i = 0u; i < kMetalTexCacheSlots; ++i) {
            MetalTexCacheEntry &e = ctx->texCache[i];
            if (e.texY && e.texUV && e.surfPtr == surfPtr && e.surfId == surfId &&
                e.dstW == dst_w && e.dstH == dst_h) {
                e.lastUse = ctx->texCacheTick;
                texY = e.texY;
                texUV = e.texUV;
                ctx->stats.tex_cache_hits++;
                break;
            }
        }
        if (!texY || !texUV) {
            texY = [ctx->device newTextureWithDescriptor:ctx->cachedYDesc
                                               iosurface:surf
                                                   plane:0];
            texUV = [ctx->device newTextureWithDescriptor:ctx->cachedUVDesc
                                                iosurface:surf
                                                    plane:1];
            if (!texY || !texUV) {
                ctx->consecutiveFailures++;
                ctx->stats.gpu_errors++;
                return -5;
            }
            ctx->stats.tex_cache_misses++;

            /* Insert into empty or LRU slot (bounded to 12 pool buffers). */
            uint32_t victim = 0u;
            uint64_t oldest = UINT64_MAX;
            for (uint32_t i = 0u; i < kMetalTexCacheSlots; ++i) {
                if (!ctx->texCache[i].texY) {
                    victim = i;
                    break;
                }
                if (ctx->texCache[i].lastUse < oldest) {
                    oldest = ctx->texCache[i].lastUse;
                    victim = i;
                }
            }
            ctx->texCache[victim].surfId = surfId;
            ctx->texCache[victim].surfPtr = surfPtr;
            ctx->texCache[victim].dstW = dst_w;
            ctx->texCache[victim].dstH = dst_h;
            ctx->texCache[victim].lastUse = ctx->texCacheTick;
            ctx->texCache[victim].texY = texY;
            ctx->texCache[victim].texUV = texUV;
        }

        /* Gain-adaptive lightweight denoise + subtle cored sharpening defaults. */
        uint32_t gcode = tuning ? tuning->gain_code : 0u;
        float gainNorm = 0.0f;
        if (st->sensor_id == ELDEN_ISP_SENSOR_FRONT) {
            /* GC08A8: 1024 = 1x, 16384 = 16x */
            gainNorm = (gcode > 1024u) ? fminf((float)(gcode - 1024u) / 12288.0f, 1.0f) : 0.0f;
        } else {
            /* S5KJNS: 32 = 1x, 512 = 16x */
            gainNorm = (gcode > 32u) ? fminf((float)(gcode - 32u) / 480.0f, 1.0f) : 0.0f;
        }

        float denoiseStrength = 0.25f + 0.40f * gainNorm;
        float denoiseSigma    = 0.045f + 0.045f * gainNorm;
        float sharpenStrength = 0.22f * (1.0f - 0.35f * gainNorm);
        float sharpenCoring   = 0.015f + 0.012f * gainNorm;

        if (tuning) {
            if (tuning->denoise_strength >= 0.0f) denoiseStrength = fminf(tuning->denoise_strength, 1.0f);
            if (tuning->sharpen_strength >= 0.0f) sharpenStrength = fminf(tuning->sharpen_strength, 0.6f);
            if (tuning->sharpen_coring   >= 0.0f) sharpenCoring   = fminf(tuning->sharpen_coring, 0.08f);
            if (tuning->denoise_sigma    >= 0.0f) denoiseSigma    = fmaxf(fminf(tuning->denoise_sigma, 0.20f), 0.015f);
        }

        MetalRgb10Params params;
        memset(&params, 0, sizeof(params));
        params.src_w = src_w;
        params.src_h = src_h;
        params.dst_w = dst_w;
        params.dst_h = dst_h;
        params.crop_x = crop_x;
        params.crop_y = crop_y;
        params.crop_w = crop_w;
        params.crop_h = crop_h;
        params.black_level = (uint32_t)black_level;
        params.flip180 = flip180 ? 1u : 0u;
        params.lsc_k1 = (float)st->profile.lsc_k1_q10 / 1024.0f;
        params.lsc_k2 = (float)st->profile.lsc_k2_q10 / 1024.0f;
        params.gain_r = (float)(st->awb_r * st->digital_trim);
        params.gain_g = (float)(1.0 * st->digital_trim);
        params.gain_b = (float)(st->awb_b * st->digital_trim);
        params.denoise_strength = denoiseStrength;
        params.sharpen_strength = sharpenStrength;
        params.sharpen_coring = sharpenCoring;
        params.denoise_sigma = denoiseSigma;
        for (int c = 0; c < 3; ++c) {
            params.ccm_row0[c] = (float)st->profile.ccm_q10[0][c] / 1024.0f;
            params.ccm_row1[c] = (float)st->profile.ccm_q10[1][c] / 1024.0f;
            params.ccm_row2[c] = (float)st->profile.ccm_q10[2][c] / 1024.0f;
        }

        const uint64_t t0Us = metalNowUs();
        /* All resources (pipeline, stagingBuf, texY, texUV) remain strongly retained across
         * synchronous waitUntilCompleted -> use unretained command buffer to skip per-frame
         * Metal retain-table churn at 30fps (falls back to commandBuffer if unavailable). */
        id<MTLCommandBuffer> cmdBuf = [ctx->queue commandBufferWithUnretainedReferences];
        if (!cmdBuf) {
            cmdBuf = [ctx->queue commandBuffer];
        }
        if (!cmdBuf) {
            ctx->consecutiveFailures++;
            ctx->stats.gpu_errors++;
            return -5;
        }
        id<MTLComputeCommandEncoder> enc = [cmdBuf computeCommandEncoder];
        if (!enc) {
            ctx->consecutiveFailures++;
            ctx->stats.gpu_errors++;
            return -5;
        }

        [enc setComputePipelineState:ctx->pipeline];
        [enc setBuffer:ctx->stagingBuf offset:0 atIndex:0];
        [enc setBytes:&params length:sizeof(params) atIndex:1];
        [enc setTexture:texY atIndex:0];
        [enc setTexture:texUV atIndex:1];

        const NSUInteger tgW = 8;
        const NSUInteger tgH = 8;
        const NSUInteger gridW = ((dst_w >> 1u) + tgW - 1u) / tgW;
        const NSUInteger gridH = ((dst_h >> 1u) + tgH - 1u) / tgH;
        [enc dispatchThreadgroups:MTLSizeMake(gridW, gridH, 1)
            threadsPerThreadgroup:MTLSizeMake(tgW, tgH, 1)];
        [enc endEncoding];

        [cmdBuf commit];
        [cmdBuf waitUntilCompleted];
        const uint64_t gpuUs = metalNowUs() - t0Us;

        if (cmdBuf.status != MTLCommandBufferStatusCompleted || cmdBuf.error != nil) {
            ctx->consecutiveFailures++;
            ctx->stats.gpu_errors++;
            return -5;
        }
        ctx->consecutiveFailures = 0;
        ctx->stats.frames_rendered++;
        ctx->stats.last_gpu_us = gpuUs;
        if (gpuUs > ctx->stats.max_gpu_us) {
            ctx->stats.max_gpu_us = gpuUs;
        }
    }

    if (metrics_out) {
        memset(metrics_out, 0, sizeof(*metrics_out));
        metrics_out->awb_samples = awb_samples;
        metrics_out->awb_gain_r = st->awb_r;
        metrics_out->awb_gain_b = st->awb_b;
        metrics_out->digital_trim = st->digital_trim;
    }
    return 0;
}

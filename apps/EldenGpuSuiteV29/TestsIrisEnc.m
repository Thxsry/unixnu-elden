// SPDX-License-Identifier: BSD-2-Clause-Patent
// Iris VPU35 hardware video encoder verification tests for iPadOS 27.2.1 (24B156 / v29).
#import "Suite.h"
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

// 8-bar SMPTE-like color bar table in linear sRGB (0..1):
// White, Yellow, Cyan, Green, Magenta, Red, Blue, Dark Grey.
static const float kColorBarsRGB[8][3] = {
    { 0.90f, 0.90f, 0.90f }, // 0: White
    { 0.85f, 0.85f, 0.10f }, // 1: Yellow
    { 0.10f, 0.85f, 0.85f }, // 2: Cyan
    { 0.10f, 0.82f, 0.10f }, // 3: Green
    { 0.82f, 0.10f, 0.82f }, // 4: Magenta
    { 0.85f, 0.10f, 0.10f }, // 5: Red
    { 0.10f, 0.10f, 0.85f }, // 6: Blue
    { 0.18f, 0.18f, 0.18f }, // 7: Dark Grey
};

static inline uint8_t clampU8(long v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

// BT.709 limited/video-range YCbCr conversion.
static void IrisRGBToYCbCr709(float r, float g, float b, uint8_t *outY, uint8_t *outCb, uint8_t *outCr) {
    float y  = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    float cb = (b - y) / 1.8556f;
    float cr = (r - y) / 1.5748f;
    *outY  = clampU8(lroundf(16.0f + 219.0f * y));
    *outCb = clampU8(lroundf(128.0f + 224.0f * cb));
    *outCr = clampU8(lroundf(128.0f + 224.0f * cr));
}

// Create an NV12 (420v) pixel buffer with 8 vertical color bars plus a subtle bottom-band frame motion strip.
static CVPixelBufferRef IrisCreateColorBarNV12(size_t W, size_t H, int frameIndex) {
    NSDictionary *attrs = @{
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
    };
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferCreate(NULL, W, H, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            (__bridge CFDictionaryRef)attrs, &pb) != kCVReturnSuccess || !pb) {
        return NULL;
    }

    uint8_t barY[8], barCb[8], barCr[8];
    for (int i = 0; i < 8; ++i) {
        IrisRGBToYCbCr709(kColorBarsRGB[i][0], kColorBarsRGB[i][1], kColorBarsRGB[i][2],
                          &barY[i], &barCb[i], &barCr[i]);
    }

    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *yPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    uint8_t *uvPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

    // Precompute one horizontal scanline of Y and UV for fast 1080p/4K generation.
    uint8_t *rowY = (uint8_t *)malloc(W);
    uint8_t *rowUV = (uint8_t *)malloc(W);
    for (size_t x = 0; x < W; ++x) {
        int bar = (int)((x * 8) / W);
        if (bar > 7) bar = 7;
        rowY[x] = barY[bar];
        if ((x & 1) == 0 && x + 1 < W) {
            rowUV[x]     = barCb[bar];
            rowUV[x + 1] = barCr[bar];
        }
    }

    // Main color-bar region occupies top 88%; bottom 12% carries a moving white pulse for inter-frame motion.
    size_t motionStartY = (H * 88) / 100;
    size_t pulseW = W / 10;
    size_t pulseX = ((size_t)(frameIndex * 97)) % (W - pulseW);

    for (size_t y = 0; y < H; ++y) {
        uint8_t *dstY = yPlane + y * yStride;
        memcpy(dstY, rowY, W);
        if (y >= motionStartY) {
            for (size_t x = pulseX; x < pulseX + pulseW && x < W; ++x) {
                dstY[x] = 225;
            }
        }
        if ((y & 1) == 0) {
            uint8_t *dstUV = uvPlane + (y / 2) * uvStride;
            memcpy(dstUV, rowUV, W);
            if (y >= motionStartY) {
                size_t px0 = pulseX & ~(size_t)1;
                for (size_t x = px0; x + 1 < pulseX + pulseW && x + 1 < W; x += 2) {
                    dstUV[x] = 128;
                    dstUV[x + 1] = 128;
                }
            }
        }
    }

    free(rowY);
    free(rowUV);
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

// Create a realistic natural-spectrum animated textured NV12 buffer (multi-frequency waves,
// 8x8 spatially coherent textured blocks, crisp edges, and smooth pan motion) so 1 Mbps vs 10 Mbps
// targets genuinely diverge across any spec-compliant H.264 hardware encoder (unlike uncorrelated
// per-pixel white noise, whose irreducible Shannon entropy exceeds 1 Mbps even at QP=51).
static CVPixelBufferRef IrisCreateTexturedNV12(size_t W, size_t H, int frameIndex) {
    NSDictionary *attrs = @{
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
    };
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferCreate(NULL, W, H, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            (__bridge CFDictionaryRef)attrs, &pb) != kCVReturnSuccess || !pb) {
        return NULL;
    }

    static uint8_t cosLut[256];
    static int lutInit = 0;
    if (!lutInit) {
        for (int i = 0; i < 256; ++i)
            cosLut[i] = (uint8_t)(32.0 + 31.5 * cos((double)i * 6.28318530718 / 256.0));
        lutInit = 1;
    }

    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *yPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    uint8_t *uvPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

    uint32_t dx = (uint32_t)(frameIndex * 9u);
    uint32_t dy = (uint32_t)(frameIndex * 6u);
    for (size_t y = 0; y < H; ++y) {
        uint8_t *dstY = yPlane + y * yStride;
        uint32_t wy = (uint32_t)y + dy;
        uint32_t by = wy >> 3;
        uint32_t w1 = cosLut[(wy * 3u) & 255u];
        uint32_t w2 = cosLut[(wy * 7u + (uint32_t)frameIndex * 5u) & 255u];
        for (size_t x = 0; x < W; ++x) {
            uint32_t wx = (uint32_t)x + dx;
            uint32_t bx = wx >> 3;
            uint32_t h = (bx * 2654435761u) ^ (by * 2246822519u);
            uint32_t tile = (h >> 26) & 0x3fu;
            uint32_t fine = cosLut[(wx * 5u + wy * 3u) & 255u] >> 1;
            uint32_t edge = (((wx & 15u) == 0u || (wy & 15u) == 0u) ? 28u : 0u);
            uint32_t v = ((w1 + w2) >> 1) + tile + fine + edge;
            dstY[x] = (uint8_t)(20u + (v % 210u));
        }
        if ((y & 1) == 0) {
            uint8_t *dstUV = uvPlane + (y / 2) * uvStride;
            uint32_t cy = wy >> 1;
            for (size_t x = 0; x + 1 < W; x += 2) {
                uint32_t cx = (uint32_t)((x + dx) >> 1);
                dstUV[x]     = (uint8_t)(80u + cosLut[(cx * 2u + cy) & 255u]);
                dstUV[x + 1] = (uint8_t)(80u + cosLut[(cx + cy * 3u) & 255u]);
            }
        }
    }

    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

// Compute Y, Cb, Cr PSNR (dB) between two NV12 CVPixelBuffers over the primary color-bar area (top 85%).
static BOOL IrisComputeNV12PSNR(CVPixelBufferRef refPB,
                                CVPixelBufferRef decPB,
                                double *outPsnrY,
                                double *outPsnrCb,
                                double *outPsnrCr) {
    size_t W = CVPixelBufferGetWidth(refPB);
    size_t H = CVPixelBufferGetHeight(refPB);
    if (CVPixelBufferGetWidth(decPB) != W || CVPixelBufferGetHeight(decPB) != H) return NO;

    size_t evalH = (H * 85) / 100;
    evalH &= ~(size_t)1;

    CVPixelBufferLockBaseAddress(refPB, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferLockBaseAddress(decPB, kCVPixelBufferLock_ReadOnly);

    const uint8_t *ry = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(refPB, 0);
    const uint8_t *dy = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(decPB, 0);
    size_t rys = CVPixelBufferGetBytesPerRowOfPlane(refPB, 0);
    size_t dys = CVPixelBufferGetBytesPerRowOfPlane(decPB, 0);

    const uint8_t *ruv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(refPB, 1);
    const uint8_t *duv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(decPB, 1);
    size_t ruvs = CVPixelBufferGetBytesPerRowOfPlane(refPB, 1);
    size_t duvs = CVPixelBufferGetBytesPerRowOfPlane(decPB, 1);

    double sseY = 0.0, sseCb = 0.0, sseCr = 0.0;
    size_t countY = W * evalH;
    size_t countC = (W / 2) * (evalH / 2);

    for (size_t y = 0; y < evalH; ++y) {
        const uint8_t *rp = ry + y * rys;
        const uint8_t *dp = dy + y * dys;
        for (size_t x = 0; x < W; ++x) {
            int d = (int)rp[x] - (int)dp[x];
            sseY += (double)(d * d);
        }
    }
    for (size_t y = 0; y < evalH / 2; ++y) {
        const uint8_t *rp = ruv + y * ruvs;
        const uint8_t *dp = duv + y * duvs;
        for (size_t x = 0; x < W; x += 2) {
            int dcb = (int)rp[x] - (int)dp[x];
            int dcr = (int)rp[x + 1] - (int)dp[x + 1];
            sseCb += (double)(dcb * dcb);
            sseCr += (double)(dcr * dcr);
        }
    }

    CVPixelBufferUnlockBaseAddress(decPB, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferUnlockBaseAddress(refPB, kCVPixelBufferLock_ReadOnly);

    double mseY  = sseY  / (double)countY;
    double mseCb = sseCb / (double)countC;
    double mseCr = sseCr / (double)countC;
    *outPsnrY  = (mseY  <= 1e-9) ? 99.0 : 10.0 * log10((255.0 * 255.0) / mseY);
    *outPsnrCb = (mseCb <= 1e-9) ? 99.0 : 10.0 * log10((255.0 * 255.0) / mseCb);
    *outPsnrCr = (mseCr <= 1e-9) ? 99.0 : 10.0 * log10((255.0 * 255.0) / mseCr);
    return YES;
}

// Verify center sample of each of the 8 color bars in decoded NV12 matches expected BT.709 YCbCr.
static NSString *IrisVerifyColorBarsNV12(CVPixelBufferRef decPB, int tol) {
    size_t W = CVPixelBufferGetWidth(decPB);
    size_t H = CVPixelBufferGetHeight(decPB);
    size_t sampleY = (H * 40) / 100;
    sampleY &= ~(size_t)1;

    CVPixelBufferLockBaseAddress(decPB, kCVPixelBufferLock_ReadOnly);
    const uint8_t *yPlane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(decPB, 0);
    const uint8_t *uvPlane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(decPB, 1);
    size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(decPB, 0);
    size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(decPB, 1);

    NSMutableArray<NSString *> *bad = [NSMutableArray array];
    for (int bar = 0; bar < 8; ++bar) {
        size_t x = ((size_t)bar * W + W / 2) / 8;
        x &= ~(size_t)1;
        uint8_t wy, wcb, wcr;
        IrisRGBToYCbCr709(kColorBarsRGB[bar][0], kColorBarsRGB[bar][1], kColorBarsRGB[bar][2], &wy, &wcb, &wcr);
        uint8_t gy = yPlane[sampleY * yStride + x];
        uint8_t gcb = uvPlane[(sampleY / 2) * uvStride + x];
        uint8_t gcr = uvPlane[(sampleY / 2) * uvStride + x + 1];
        if (abs((int)gy - (int)wy) > tol || abs((int)gcb - (int)wcb) > tol || abs((int)gcr - (int)wcr) > tol) {
            [bad addObject:[NSString stringWithFormat:@"bar%d got(%u,%u,%u) want(%u,%u,%u)",
                            bar, gy, gcb, gcr, wy, wcb, wcr]];
        }
    }
    CVPixelBufferUnlockBaseAddress(decPB, kCVPixelBufferLock_ReadOnly);
    return bad.count ? [bad componentsJoinedByString:@"; "] : nil;
}

// Inspect AVCC/HVCC 4-byte big-endian length-prefixed NAL stream validity and optional H.264 IDR presence.
static BOOL IrisValidateNalFraming(CMSampleBufferRef sb, BOOL isH264, BOOL *outHasIdrNal, size_t *outBytes) {
    if (outHasIdrNal) *outHasIdrNal = NO;
    if (outBytes) *outBytes = 0;
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    if (!bb) return NO;
    size_t totalLen = CMBlockBufferGetDataLength(bb);
    if (outBytes) *outBytes = totalLen;
    if (totalLen < 5) return NO;

    uint8_t *buf = (uint8_t *)malloc(totalLen);
    if (!buf) return NO;
    OSStatus st = CMBlockBufferCopyDataBytes(bb, 0, totalLen, buf);
    if (st != kCMBlockBufferNoErr) {
        free(buf);
        return NO;
    }

    size_t pos = 0;
    int nalCount = 0;
    BOOL valid = YES;
    while (pos + 4 <= totalLen) {
        uint32_t nalLen = ((uint32_t)buf[pos] << 24) | ((uint32_t)buf[pos + 1] << 16) |
                          ((uint32_t)buf[pos + 2] << 8) | (uint32_t)buf[pos + 3];
        pos += 4;
        if (nalLen == 0 || pos + nalLen > totalLen) {
            valid = NO;
            break;
        }
        uint8_t hdr = buf[pos];
        if (isH264) {
            uint8_t nalType = hdr & 0x1fu;
            if (nalType == 5u && outHasIdrNal) *outHasIdrNal = YES;
        } else {
            uint8_t nalType = (hdr >> 1) & 0x3fu;
            if ((nalType == 19u || nalType == 20u || nalType == 21u) && outHasIdrNal) *outHasIdrNal = YES;
        }
        pos += nalLen;
        nalCount++;
    }
    free(buf);
    return valid && nalCount > 0 && pos == totalLen;
}

static BOOL IrisSampleIsSync(CMSampleBufferRef sb) {
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (!atts || CFArrayGetCount(atts) == 0) return YES;
    CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
    if (!dict) return YES;
    CFBooleanRef notSync = (CFBooleanRef)CFDictionaryGetValue(dict, kCMSampleAttachmentKey_NotSync);
    return (notSync != kCFBooleanTrue);
}

static NSData *IrisExtractConfigAtom(CMFormatDescriptionRef fd, NSString *atomKey) {
    if (!fd) return nil;
    CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(
        fd, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return nil;
    NSDictionary *dict = (__bridge NSDictionary *)atoms;
    id val = dict[atomKey];
    return [val isKindOfClass:[NSData class]] ? (NSData *)val : nil;
}

typedef struct {
    CMSampleBufferRef samples[128];
    int count;
    OSStatus firstErr;
    size_t totalBytes;
} IrisEncCollect;

static void IrisEncOutputCB(void *refCon, void *srcRef, OSStatus status,
                            VTEncodeInfoFlags infoFlags, CMSampleBufferRef sb) {
    (void)srcRef;
    (void)infoFlags;
    IrisEncCollect *c = (IrisEncCollect *)refCon;
    if (status != noErr) {
        if (c->firstErr == noErr) c->firstErr = status;
        return;
    }
    if (!sb) return;
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    if (bb) c->totalBytes += CMBlockBufferGetDataLength(bb);
    if (c->count < 128) {
        CFRetain(sb);
        c->samples[c->count++] = sb;
    }
}

typedef struct {
    CVPixelBufferRef firstFrame;
    int decodedCount;
    OSStatus firstErr;
} IrisDecCollect;

static void IrisDecOutputCB(void *refCon, void *srcRef, OSStatus status, VTDecodeInfoFlags flags,
                            CVImageBufferRef imageBuffer, CMTime pts, CMTime dur) {
    (void)srcRef;
    (void)flags;
    (void)pts;
    (void)dur;
    IrisDecCollect *d = (IrisDecCollect *)refCon;
    if (status != noErr) {
        if (d->firstErr == noErr) d->firstErr = status;
        return;
    }
    if (imageBuffer) {
        d->decodedCount++;
        if (!d->firstFrame) {
            d->firstFrame = (CVPixelBufferRef)CFRetain(imageBuffer);
        }
    }
}

static GSResult *Run1080pHardwareRoundtrip(CMVideoCodecType codec, NSString *label, int bitrateBps) {
    const size_t W = 1920, H = 1080;
    enum { kFrames = 12 };
    const BOOL isH264 = (codec == kCMVideoCodecType_H264);

    CVPixelBufferRef srcFrames[kFrames];
    memset(srcFrames, 0, sizeof(srcFrames));
    for (int i = 0; i < kFrames; ++i) {
        srcFrames[i] = IrisCreateColorBarNV12(W, H, i);
        if (!srcFrames[i]) {
            for (int j = 0; j < i; ++j) CVPixelBufferRelease(srcFrames[j]);
            return [GSResult fail:[NSString stringWithFormat:@"%@: failed to allocate 1080p NV12 frame %d", label, i]];
        }
    }

    IrisEncCollect ec = {0};
    VTCompressionSessionRef cs = NULL;
    OSStatus st = VTCompressionSessionCreate(NULL, (int32_t)W, (int32_t)H, codec,
                                             NULL, NULL, NULL, IrisEncOutputCB, &ec, &cs);
    if (st != noErr || !cs) {
        for (int i = 0; i < kFrames; ++i) CVPixelBufferRelease(srcFrames[i]);
        return [GSResult fail:[NSString stringWithFormat:@"%@: VTCompressionSessionCreate failed (%d)", label, (int)st]];
    }

    VTSessionSetProperty(cs, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(bitrateBps));
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@30);
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@30);
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_ProfileLevel,
                         isH264 ? kVTProfileLevel_H264_High_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel);
    VTCompressionSessionPrepareToEncodeFrames(cs);

    double t0 = GSNow();
    for (int i = 0; i < kFrames; ++i) {
        NSDictionary *frameProps = (i == 0) ? @{ (id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES } : nil;
        OSStatus est = VTCompressionSessionEncodeFrame(cs, srcFrames[i], CMTimeMake(i, 30), CMTimeMake(1, 30),
                                                       (__bridge CFDictionaryRef)frameProps, NULL, NULL);
        if (est != noErr && ec.firstErr == noErr) ec.firstErr = est;
    }
    OSStatus cst = VTCompressionSessionCompleteFrames(cs, kCMTimeInvalid);
    double encodeSec = GSNow() - t0;

    CFBooleanRef hwEnc = NULL;
    VTSessionCopyProperty(cs, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hwEnc);
    BOOL isHwEnc = (hwEnc == kCFBooleanTrue);
    if (hwEnc) CFRelease(hwEnc);

    VTCompressionSessionInvalidate(cs);
    CFRelease(cs);

    double msPerFrame = (ec.count > 0) ? (encodeSec * 1000.0 / (double)ec.count) : 0.0;
    double encodeFps  = (encodeSec > 1e-6 && ec.count > 0) ? ((double)ec.count / encodeSec) : 0.0;

    if (!isHwEnc) {
        for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);
        for (int i = 0; i < kFrames; ++i) CVPixelBufferRelease(srcFrames[i]);
        GSResult *r = [GSResult fail:[NSString stringWithFormat:@"%@: UsingHardwareAcceleratedVideoEncoder == false (expected HW Iris VPU35)", label]];
        r.details[@"hw_encoder"] = @NO;
        r.details[@"frames_encoded"] = @(ec.count);
        return r;
    }
    if (ec.firstErr != noErr || cst != noErr || ec.count < kFrames) {
        for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);
        for (int i = 0; i < kFrames; ++i) CVPixelBufferRelease(srcFrames[i]);
        return [GSResult fail:[NSString stringWithFormat:@"%@: encode error=%d complete=%d frames=%d/%d",
                               label, (int)ec.firstErr, (int)cst, ec.count, kFrames]];
    }

    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(ec.samples[0]);
    NSString *atomKey = isH264 ? @"avcC" : @"hvcC";
    NSData *cfgAtom = IrisExtractConfigAtom(fd, atomKey);
    if (cfgAtom.length == 0) {
        for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);
        for (int i = 0; i < kFrames; ++i) CVPixelBufferRelease(srcFrames[i]);
        return [GSResult fail:[NSString stringWithFormat:@"%@: missing %@ config atom in CMFormatDescription", label, atomKey]];
    }

    // Hardware decode via VTDecompressionSession.
    NSDictionary *dstAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    IrisDecCollect dc = {0};
    VTDecompressionOutputCallbackRecord cbr = { IrisDecOutputCB, &dc };
    VTDecompressionSessionRef ds = NULL;
    OSStatus dst = VTDecompressionSessionCreate(NULL, fd, NULL, (__bridge CFDictionaryRef)dstAttrs, &cbr, &ds);
    if (dst != noErr || !ds) {
        for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);
        for (int i = 0; i < kFrames; ++i) CVPixelBufferRelease(srcFrames[i]);
        return [GSResult fail:[NSString stringWithFormat:@"%@: VTDecompressionSessionCreate failed (%d)", label, (int)dst]];
    }

    for (int i = 0; i < ec.count; ++i) {
        OSStatus dft = VTDecompressionSessionDecodeFrame(ds, ec.samples[i], 0, NULL, NULL);
        if (dft != noErr && dc.firstErr == noErr) dc.firstErr = dft;
    }
    VTDecompressionSessionWaitForAsynchronousFrames(ds);

    CFBooleanRef hwDec = NULL;
    VTSessionCopyProperty(ds, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hwDec);
    BOOL isHwDec = (hwDec == kCFBooleanTrue);
    if (hwDec) CFRelease(hwDec);

    VTDecompressionSessionInvalidate(ds);
    CFRelease(ds);

    GSResult *r = nil;
    double psnrY = 0.0, psnrCb = 0.0, psnrCr = 0.0;
    NSString *barErr = nil;

    if (!dc.firstFrame || dc.decodedCount == 0) {
        r = [GSResult fail:[NSString stringWithFormat:@"%@: hardware decode produced no frames (err=%d)", label, (int)dc.firstErr]];
    } else if (!IrisComputeNV12PSNR(srcFrames[0], dc.firstFrame, &psnrY, &psnrCb, &psnrCr)) {
        r = [GSResult fail:[NSString stringWithFormat:@"%@: decoded frame dimension mismatch", label]];
    } else {
        barErr = IrisVerifyColorBarsNV12(dc.firstFrame, 20);
        if (psnrY < 28.0) {
            r = [GSResult fail:[NSString stringWithFormat:@"%@: Y PSNR too low (%.2f dB < 28.0 dB)", label, psnrY]];
        } else if (barErr) {
            r = [GSResult fail:[NSString stringWithFormat:@"%@: color-bar mismatch: %@", label, barErr]];
        } else {
            r = [GSResult pass:[NSString stringWithFormat:@"%@ 1080p HW enc->dec OK: %.1f fps (%.2f ms/f), PSNR Y=%.1f Cb=%.1f Cr=%.1f dB",
                                label, encodeFps, msPerFrame, psnrY, psnrCb, psnrCr]];
        }
    }

    r.details[@"hw_encoder"] = @(isHwEnc);
    r.details[@"hw_decoder"] = @(isHwDec);
    r.details[@"frames_encoded"] = @(ec.count);
    r.details[@"frames_decoded"] = @(dc.decodedCount);
    r.details[@"encode_ms_total"] = @(encodeSec * 1000.0);
    r.details[@"ms_per_frame"] = @(msPerFrame);
    r.details[@"encode_fps"] = @(encodeFps);
    r.details[@"total_bytes"] = @(ec.totalBytes);
    r.details[@"config_atom"] = atomKey;
    r.details[@"config_bytes"] = @(cfgAtom.length);
    r.details[@"psnr_y_db"] = @(psnrY);
    r.details[@"psnr_cb_db"] = @(psnrCb);
    r.details[@"psnr_cr_db"] = @(psnrCr);
    r.details[@"color_bars_ok"] = @(barErr == nil);

    if (dc.firstFrame) CVPixelBufferRelease(dc.firstFrame);
    for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);
    for (int i = 0; i < kFrames; ++i) CVPixelBufferRelease(srcFrames[i]);
    return r;
}

void GSRegisterIrisEncTests(void) {
    GSRegister(@"iris-enc", @"h264-1080p-hw-roundtrip", 60, ^GSResult * {
        return Run1080pHardwareRoundtrip(kCMVideoCodecType_H264, @"H.264", 8000000);
    });

    GSRegister(@"iris-enc", @"hevc-1080p-hw-roundtrip", 60, ^GSResult * {
        return Run1080pHardwareRoundtrip(kCMVideoCodecType_HEVC, @"HEVC", 6000000);
    });

    GSRegister(@"iris-enc", @"bitrate-and-idr-control", 60, ^GSResult * {
        const size_t W = 1280, H = 720;
        const int kPhaseFrames = 30;
        const int kTotalFrames = kPhaseFrames * 2;
        const int kLowBps = 1000000;
        const int kHighBps = 10000000;

        IrisEncCollect ec = {0};
        VTCompressionSessionRef cs = NULL;
        OSStatus st = VTCompressionSessionCreate(NULL, (int32_t)W, (int32_t)H, kCMVideoCodecType_H264,
                                                 NULL, NULL, NULL, IrisEncOutputCB, &ec, &cs);
        if (st != noErr || !cs) {
            return [GSResult fail:[NSString stringWithFormat:@"VTCompressionSessionCreate failed (%d)", (int)st]];
        }

        VTSessionSetProperty(cs, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@30);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@120);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel);
        OSStatus lowSetSt = VTSessionSetProperty(cs, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(kLowBps));
        VTCompressionSessionPrepareToEncodeFrames(cs);

        // Phase 1: Low bitrate (1 Mbps), forced IDRs at frames 0, 10, 20.
        for (int i = 0; i < kPhaseFrames; ++i) {
            CVPixelBufferRef pb = IrisCreateTexturedNV12(W, H, i);
            if (!pb) {
                VTCompressionSessionInvalidate(cs); CFRelease(cs);
                for (int k = 0; k < ec.count; ++k) CFRelease(ec.samples[k]);
                return [GSResult fail:@"textured NV12 allocation failed"];
            }
            BOOL forceIdr = (i == 0 || i == 10 || i == 20);
            NSDictionary *fp = forceIdr ? @{ (id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES } : nil;
            OSStatus est = VTCompressionSessionEncodeFrame(cs, pb, CMTimeMake(i, 30), CMTimeMake(1, 30),
                                                           (__bridge CFDictionaryRef)fp, NULL, NULL);
            CVPixelBufferRelease(pb);
            if (est != noErr && ec.firstErr == noErr) ec.firstErr = est;
        }
        VTCompressionSessionCompleteFrames(cs, CMTimeMake(kPhaseFrames - 1, 30));

        // Dynamically raise target AverageBitRate to 10 Mbps on the live session.
        OSStatus highSetSt = VTSessionSetProperty(cs, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(kHighBps));

        // Phase 2: High bitrate (10 Mbps), forced IDRs at frames 30, 45.
        for (int i = kPhaseFrames; i < kTotalFrames; ++i) {
            CVPixelBufferRef pb = IrisCreateTexturedNV12(W, H, i);
            if (!pb) {
                VTCompressionSessionInvalidate(cs); CFRelease(cs);
                for (int k = 0; k < ec.count; ++k) CFRelease(ec.samples[k]);
                return [GSResult fail:@"textured NV12 allocation failed"];
            }
            BOOL forceIdr = (i == 30 || i == 45);
            NSDictionary *fp = forceIdr ? @{ (id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES } : nil;
            OSStatus est = VTCompressionSessionEncodeFrame(cs, pb, CMTimeMake(i, 30), CMTimeMake(1, 30),
                                                           (__bridge CFDictionaryRef)fp, NULL, NULL);
            CVPixelBufferRelease(pb);
            if (est != noErr && ec.firstErr == noErr) ec.firstErr = est;
        }
        VTCompressionSessionCompleteFrames(cs, kCMTimeInvalid);

        CFBooleanRef hwEnc = NULL;
        VTSessionCopyProperty(cs, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hwEnc);
        BOOL isHwEnc = (hwEnc == kCFBooleanTrue);
        if (hwEnc) CFRelease(hwEnc);

        VTCompressionSessionInvalidate(cs);
        CFRelease(cs);

        if (!isHwEnc) {
            for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);
            GSResult *r = [GSResult fail:@"UsingHardwareAcceleratedVideoEncoder == false"];
            r.details[@"hw_encoder"] = @NO;
            return r;
        }
        if (ec.count < kTotalFrames) {
            for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);
            return [GSResult fail:[NSString stringWithFormat:@"encoded only %d/%d frames (err=%d)",
                                   ec.count, kTotalFrames, (int)ec.firstErr]];
        }

        const int expectedIdr[5] = { 0, 10, 20, 30, 45 };
        size_t lowBytes = 0, highBytes = 0;
        int nonSyncCount = 0;
        NSMutableArray<NSNumber *> *observedIdrs = [NSMutableArray array];
        NSMutableArray<NSString *> *missingIdrs = [NSMutableArray array];

        for (int i = 0; i < ec.count; ++i) {
            BOOL hasIdrNal = NO;
            size_t nBytes = 0;
            BOOL validFraming = IrisValidateNalFraming(ec.samples[i], YES, &hasIdrNal, &nBytes);
            BOOL isSync = IrisSampleIsSync(ec.samples[i]);
            if (i < kPhaseFrames) lowBytes += nBytes;
            else highBytes += nBytes;
            if (isSync || hasIdrNal) [observedIdrs addObject:@(i)];
            else nonSyncCount++;

            if (!validFraming) {
                for (int k = 0; k < ec.count; ++k) CFRelease(ec.samples[k]);
                return [GSResult fail:[NSString stringWithFormat:@"invalid AVCC NAL framing at frame %d", i]];
            }
        }

        for (int k = 0; k < 5; ++k) {
            int idx = expectedIdr[k];
            BOOL hasIdrNal = NO;
            IrisValidateNalFraming(ec.samples[idx], YES, &hasIdrNal, NULL);
            BOOL isSync = IrisSampleIsSync(ec.samples[idx]);
            if (!isSync && !hasIdrNal) {
                [missingIdrs addObject:[NSString stringWithFormat:@"%d", idx]];
            }
        }

        for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);

        double lowKbps  = ((double)lowBytes * 8.0) / 1000.0;
        double highKbps = ((double)highBytes * 8.0) / 1000.0;
        double ratio    = (lowBytes > 0) ? ((double)highBytes / (double)lowBytes) : 0.0;

        GSResult *r = nil;
        if (lowSetSt != noErr || highSetSt != noErr) {
            r = [GSResult fail:[NSString stringWithFormat:@"AverageBitRate set failed (low=%d high=%d)",
                                (int)lowSetSt, (int)highSetSt]];
        } else if (missingIdrs.count > 0) {
            r = [GSResult fail:[NSString stringWithFormat:@"ForceKeyFrame missed IDR at frames: %@",
                                [missingIdrs componentsJoinedByString:@","]]];
        } else if (nonSyncCount == 0) {
            r = [GSResult fail:@"encoder emitted only keyframes (no P-frames)"];
        } else if (highBytes <= lowBytes) {
            r = [GSResult fail:[NSString stringWithFormat:@"dynamic bitrate did not increase output (low=%.0f kbps, high=%.0f kbps)",
                                lowKbps, highKbps]];
        } else {
            r = [GSResult pass:[NSString stringWithFormat:@"IDRs verified (5/5 forced, %d P-frames); bitrate tracked %.0f -> %.0f kbps (%.2fx)",
                                nonSyncCount, lowKbps, highKbps, ratio]];
        }

        r.details[@"hw_encoder"] = @(isHwEnc);
        r.details[@"low_target_bps"] = @(kLowBps);
        r.details[@"high_target_bps"] = @(kHighBps);
        r.details[@"low_bytes"] = @(lowBytes);
        r.details[@"high_bytes"] = @(highBytes);
        r.details[@"low_kbps"] = @(lowKbps);
        r.details[@"high_kbps"] = @(highKbps);
        r.details[@"bitrate_ratio"] = @(ratio);
        r.details[@"non_sync_frames"] = @(nonSyncCount);
        r.details[@"observed_idr_indices"] = observedIdrs;
        return r;
    });

    GSRegister(@"iris-enc", @"4k-hevc-encode-smoke", 60, ^GSResult * {
        const size_t W = 3840, H = 2160;
        const int kFrames = 5;

        IrisEncCollect ec = {0};
        VTCompressionSessionRef cs = NULL;
        OSStatus st = VTCompressionSessionCreate(NULL, (int32_t)W, (int32_t)H, kCMVideoCodecType_HEVC,
                                                 NULL, NULL, NULL, IrisEncOutputCB, &ec, &cs);
        if (st != noErr || !cs) {
            return [GSResult fail:[NSString stringWithFormat:@"4K HEVC VTCompressionSessionCreate failed (%d)", (int)st]];
        }

        VTSessionSetProperty(cs, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@18000000);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@30);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@30);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_HEVC_Main_AutoLevel);
        VTCompressionSessionPrepareToEncodeFrames(cs);

        double t0 = GSNow();
        for (int i = 0; i < kFrames; ++i) {
            CVPixelBufferRef pb = IrisCreateColorBarNV12(W, H, i);
            if (!pb) {
                VTCompressionSessionInvalidate(cs); CFRelease(cs);
                for (int k = 0; k < ec.count; ++k) CFRelease(ec.samples[k]);
                return [GSResult fail:[NSString stringWithFormat:@"failed to allocate 4K NV12 frame %d", i]];
            }
            NSDictionary *fp = (i == 0) ? @{ (id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES } : nil;
            OSStatus est = VTCompressionSessionEncodeFrame(cs, pb, CMTimeMake(i, 30), CMTimeMake(1, 30),
                                                           (__bridge CFDictionaryRef)fp, NULL, NULL);
            CVPixelBufferRelease(pb);
            if (est != noErr && ec.firstErr == noErr) ec.firstErr = est;
        }
        OSStatus cst = VTCompressionSessionCompleteFrames(cs, kCMTimeInvalid);
        double encodeSec = GSNow() - t0;

        CFBooleanRef hwEnc = NULL;
        VTSessionCopyProperty(cs, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hwEnc);
        BOOL isHwEnc = (hwEnc == kCFBooleanTrue);
        if (hwEnc) CFRelease(hwEnc);

        VTCompressionSessionInvalidate(cs);
        CFRelease(cs);

        if (!isHwEnc) {
            for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);
            GSResult *r = [GSResult fail:@"4K HEVC UsingHardwareAcceleratedVideoEncoder == false"];
            r.details[@"hw_encoder"] = @NO;
            return r;
        }
        if (ec.firstErr != noErr || cst != noErr || ec.count < kFrames) {
            for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);
            return [GSResult fail:[NSString stringWithFormat:@"4K HEVC encode failed (err=%d complete=%d frames=%d/%d)",
                                   (int)ec.firstErr, (int)cst, ec.count, kFrames]];
        }

        // Verify valid hvcC format description (ISO 14496-15 >= 23 bytes, configurationVersion == 1)
        // and non-empty valid 4-byte HVCC NAL framing on all 5 frames.
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(ec.samples[0]);
        NSData *hvcc = IrisExtractConfigAtom(fd, @"hvcC");
        uint8_t hvccVer = (hvcc.length >= 1) ? ((const uint8_t *)hvcc.bytes)[0] : 0;

        BOOL allValidHvcc = YES;
        int badFrame = -1;
        for (int i = 0; i < ec.count; ++i) {
            size_t nb = 0;
            if (!IrisValidateNalFraming(ec.samples[i], NO, NULL, &nb) || nb == 0) {
                allValidHvcc = NO;
                badFrame = i;
                break;
            }
        }
        for (int i = 0; i < ec.count; ++i) CFRelease(ec.samples[i]);

        double msPerFrame = (encodeSec * 1000.0) / (double)ec.count;
        double encodeFps  = (encodeSec > 1e-6) ? ((double)ec.count / encodeSec) : 0.0;

        GSResult *r = nil;
        if (!hvcc || hvcc.length < 23 || hvccVer != 1) {
            r = [GSResult fail:[NSString stringWithFormat:@"invalid hvcC format description (len=%lu ver=%u)",
                                (unsigned long)hvcc.length, (unsigned)hvccVer]];
        } else if (!allValidHvcc) {
            r = [GSResult fail:[NSString stringWithFormat:@"invalid/empty HVCC payload at frame %d", badFrame]];
        } else {
            r = [GSResult pass:[NSString stringWithFormat:@"4K HEVC HW smoke OK: %d frames, %zu B HVCC, hvcC=%lu B (v%u), %.1f fps (%.1f ms/f)",
                                ec.count, ec.totalBytes, (unsigned long)hvcc.length, (unsigned)hvccVer, encodeFps, msPerFrame]];
        }

        r.details[@"hw_encoder"] = @(isHwEnc);
        r.details[@"width"] = @(W);
        r.details[@"height"] = @(H);
        r.details[@"frames_encoded"] = @(ec.count);
        r.details[@"total_bytes"] = @(ec.totalBytes);
        r.details[@"hvcc_bytes"] = @(hvcc.length);
        r.details[@"hvcc_version"] = @(hvccVer);
        r.details[@"encode_ms_total"] = @(encodeSec * 1000.0);
        r.details[@"ms_per_frame"] = @(msPerFrame);
        r.details[@"encode_fps"] = @(encodeFps);
        return r;
    });
}

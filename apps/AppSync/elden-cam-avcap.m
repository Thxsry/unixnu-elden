// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone headless AVFoundation capture helper (/usr/libexec/elden-cam-avcap) for TB322FC (24B156).
// Signed with identifier "com.apple.avcapture" (whitelisted in 24B156 CMCapture data_1ee76b340 ->
// clientType=6 -> applicationState=2 Foreground, zero Apple binary patching).
// Pumps CFRunLoopRunInMode on main thread while AVCaptureSession runs on a dedicated session queue
// so CoreFoundation/AVFoundation main-runloop callbacks never deadlock.
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurfaceRef.h>

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t avcapNowNs(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}

static double avcapElapsedMs(uint64_t startNs) {
    uint64_t now = avcapNowNs();
    if (now <= startNs) return 0.0;
    return (double)(now - startNs) / 1000000.0;
}

static NSString *avcapAuthStatusName(AVAuthorizationStatus st) {
    switch (st) {
        case AVAuthorizationStatusNotDetermined: return @"not_determined";
        case AVAuthorizationStatusRestricted:    return @"restricted";
        case AVAuthorizationStatusDenied:        return @"denied";
        case AVAuthorizationStatusAuthorized:    return @"authorized";
    }
    return @"unknown";
}

static NSString *avcapPositionName(AVCaptureDevicePosition pos) {
    switch (pos) {
        case AVCaptureDevicePositionBack:        return @"back";
        case AVCaptureDevicePositionFront:       return @"front";
        case AVCaptureDevicePositionUnspecified: return @"unspecified";
    }
    return @"unknown";
}

static NSString *avcapFourCCString(OSType fmt) {
    if (fmt == 0) return @"none";
    char s[5] = {
        (char)((fmt >> 24) & 0xff),
        (char)((fmt >> 16) & 0xff),
        (char)((fmt >> 8)  & 0xff),
        (char)(fmt & 0xff),
        0,
    };
    for (int i = 0; i < 4; ++i) {
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] > 0x7e) {
            return [NSString stringWithFormat:@"0x%08x", (unsigned)fmt];
        }
    }
    return [NSString stringWithUTF8String:s];
}

static void avcapEmitJson(NSDictionary *dict) {
    NSError *jerr = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:dict options:0 error:&jerr];
    if (data && data.length > 0) {
        fwrite(data.bytes, 1, data.length, stdout);
        fputc('\n', stdout);
    } else {
        fprintf(stdout, "{\"ok\":false,\"error\":\"json_serialize_failed\"}\n");
    }
    fflush(stdout);
}

static NSData *avcapEncodeRgbaToJpeg(const uint8_t *rgba, uint32_t w, uint32_t h, BOOL isBgra, double quality) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) cs = CGColorSpaceCreateDeviceRGB();
    if (!cs) return nil;
    CGBitmapInfo bi = isBgra
        ? (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst)
        : (CGBitmapInfo)(kCGBitmapByteOrderDefault | kCGImageAlphaNoneSkipLast);
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, rgba, (size_t)w * (size_t)h * 4u, NULL);
    CGImageRef img = dp
        ? CGImageCreate(w, h, 8, 32, (size_t)w * 4u, cs, bi, dp, NULL, false, kCGRenderingIntentDefault)
        : NULL;
    if (dp) CGDataProviderRelease(dp);
    CGColorSpaceRelease(cs);
    if (!img) return nil;

    NSMutableData *jpg = [NSMutableData data];
    CGImageDestinationRef dst = CGImageDestinationCreateWithData(
        (__bridge CFMutableDataRef)jpg, CFSTR("public.jpeg"), 1, NULL);
    if (dst) {
        NSDictionary *opts = @{ (__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @(quality) };
        CGImageDestinationAddImage(dst, img, (__bridge CFDictionaryRef)opts);
        if (!CGImageDestinationFinalize(dst)) jpg = nil;
        CFRelease(dst);
    } else {
        jpg = nil;
    }
    CGImageRelease(img);
    return jpg;
}

static NSData *avcapEncodePixelBufferToJpeg(CVPixelBufferRef pb,
                                            uint32_t *outW,
                                            uint32_t *outH,
                                            OSType *outFmt,
                                            BOOL *outIOSurface) {
    if (!pb) return nil;
    OSType fmt = CVPixelBufferGetPixelFormatType(pb);
    BOOL iosurf = (CVPixelBufferGetIOSurface(pb) != NULL);
    if (outFmt) *outFmt = fmt;
    if (outIOSurface) *outIOSurface = iosurf;

    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return nil;
    }
    uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
    uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
    NSData *jpg = nil;

    if (w > 0 && h > 0 && w <= 8192 && h <= 8192) {
        uint8_t *tight = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
        if (tight) {
            if (fmt == kCVPixelFormatType_32BGRA) {
                size_t bpr = CVPixelBufferGetBytesPerRow(pb);
                const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
                if (base && bpr >= (size_t)w * 4u) {
                    for (uint32_t y = 0; y < h; ++y) {
                        memcpy(tight + (size_t)y * w * 4u, base + (size_t)y * bpr, (size_t)w * 4u);
                    }
                    jpg = avcapEncodeRgbaToJpeg(tight, w, h, YES, 0.88);
                }
            } else if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
                       fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
                const uint8_t *yPlane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
                const uint8_t *uvPlane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
                size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                if (yPlane && uvPlane && yStride >= w && uvStride >= w) {
                    BOOL fullRange = (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
                    // BT.601 full-range (JFIF) inverse matrix (matches EldenCamAssistant's ITU-R BT.601 NV12 output):
                    // Full-range Q8: R = Y + 359*Cr/256, G = Y - (88*Cb + 183*Cr)/256, B = Y + 454*Cb/256
                    // Video-range Q8: Ys = max(Y-16,0)*298, R = (Ys+409*Cr)/256, G = (Ys-100*Cb-208*Cr)/256, B = (Ys+516*Cb)/256
                    for (uint32_t y = 0; y < h; ++y) {
                        const uint8_t *yp = yPlane + (size_t)y * yStride;
                        const uint8_t *uvp = uvPlane + (size_t)(y >> 1) * uvStride;
                        uint8_t *dst = tight + (size_t)y * w * 4u;
                        for (uint32_t x = 0; x < w; ++x) {
                            int Y = yp[x];
                            int Cb = (int)uvp[(x & ~1u)] - 128;
                            int Cr = (int)uvp[(x & ~1u) + 1u] - 128;
                            int r, g, b;
                            if (fullRange) {
                                int yScaled = Y << 8;
                                r = (yScaled + 359 * Cr + 128) >> 8;
                                g = (yScaled - 88 * Cb - 183 * Cr + 128) >> 8;
                                b = (yScaled + 454 * Cb + 128) >> 8;
                            } else {
                                int yScaled = (Y > 16 ? (Y - 16) : 0) * 298;
                                r = (yScaled + 409 * Cr + 128) >> 8;
                                g = (yScaled - 100 * Cb - 208 * Cr + 128) >> 8;
                                b = (yScaled + 516 * Cb + 128) >> 8;
                            }
                            dst[x * 4u + 0u] = (uint8_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
                            dst[x * 4u + 1u] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
                            dst[x * 4u + 2u] = (uint8_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
                            dst[x * 4u + 3u] = 255u;
                        }
                    }
                    jpg = avcapEncodeRgbaToJpeg(tight, w, h, NO, 0.88);
                }
            }
            free(tight);
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

    if (jpg.length > 0) {
        if (outW) *outW = w;
        if (outH) *outH = h;
    }
    return jpg;
}

@interface EldenAvCapState : NSObject
@property (nonatomic, assign) BOOL didStart;
@property (nonatomic, assign) BOOL didStop;
@property (nonatomic, assign) BOOL startReturned;
@property (nonatomic, assign) BOOL stopReturned;
@property (nonatomic, assign) BOOL interrupted;
@property (nonatomic, assign) NSInteger interruptionReason;
@property (nonatomic, copy) NSString *runtimeError;
@property (nonatomic, copy) NSString *runtimeErrorDomain;
@property (nonatomic, assign) NSInteger runtimeErrorCode;
@property (nonatomic, copy) NSString *underlyingError;
@property (nonatomic, copy) NSString *underlyingErrorDomain;
@property (nonatomic, assign) NSInteger underlyingErrorCode;
@end

@implementation EldenAvCapState
- (instancetype)init {
    self = [super init];
    if (self) {
        _interruptionReason = -1;
        _runtimeError = @"";
        _runtimeErrorDomain = @"";
        _underlyingError = @"";
        _underlyingErrorDomain = @"";
    }
    return self;
}
@end

@interface EldenAvCapGrabber : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate> {
@public
    _Atomic int _doneFlag;
    CVPixelBufferRef _lastBuffer;
}
@property (nonatomic, assign) int targetFrame;
@property (nonatomic, assign) int frameCount;
@property (nonatomic, assign) uint32_t width;
@property (nonatomic, assign) uint32_t height;
@property (nonatomic, assign) OSType pixelFormat;
@property (nonatomic, assign) BOOL iosurfaceBacked;
@property (nonatomic, strong) NSData *jpegData;
@end

@implementation EldenAvCapGrabber
- (instancetype)init {
    self = [super init];
    if (self) {
        atomic_store(&_doneFlag, 0);
        _lastBuffer = NULL;
    }
    return self;
}

- (void)dealloc {
    if (_lastBuffer) {
        CVPixelBufferRelease(_lastBuffer);
        _lastBuffer = NULL;
    }
}

- (void)captureOutput:(AVCaptureOutput *)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection *)connection {
    (void)output; (void)connection;
    if (atomic_load(&_doneFlag)) return;

    CVImageBufferRef ib = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!ib) return;

    int count = 0;
    @synchronized(self) {
        if (atomic_load(&_doneFlag)) return;
        self.frameCount++;
        count = self.frameCount;
        if (_lastBuffer) {
            CVPixelBufferRelease(_lastBuffer);
            _lastBuffer = NULL;
        }
        _lastBuffer = CVPixelBufferRetain(ib);
    }

    if (count < self.targetFrame) return;

    uint32_t w = 0, h = 0;
    OSType fmt = 0;
    BOOL iosurf = NO;
    NSData *jpg = avcapEncodePixelBufferToJpeg(ib, &w, &h, &fmt, &iosurf);
    @synchronized(self) {
        self.pixelFormat = fmt;
        self.iosurfaceBacked = iosurf;
        if (jpg.length > 0) {
            self.width = w;
            self.height = h;
            self.jpegData = jpg;
            if (_lastBuffer) {
                CVPixelBufferRelease(_lastBuffer);
                _lastBuffer = NULL;
            }
            atomic_store(&_doneFlag, 1);
        }
    }
}

- (void)finalizeFallbackIfNeeded {
    CVPixelBufferRef pb = NULL;
    @synchronized(self) {
        if (self.jpegData.length > 0 || !_lastBuffer) return;
        pb = CVPixelBufferRetain(_lastBuffer);
    }
    if (!pb) return;
    uint32_t w = 0, h = 0;
    OSType fmt = 0;
    BOOL iosurf = NO;
    NSData *jpg = avcapEncodePixelBufferToJpeg(pb, &w, &h, &fmt, &iosurf);
    CVPixelBufferRelease(pb);
    @synchronized(self) {
        self.pixelFormat = fmt;
        self.iosurfaceBacked = iosurf;
        if (jpg.length > 0) {
            self.width = w;
            self.height = h;
            self.jpegData = jpg;
        }
        if (_lastBuffer) {
            CVPixelBufferRelease(_lastBuffer);
            _lastBuffer = NULL;
        }
    }
}
@end

static NSArray<AVCaptureDevice *> *avcapDiscoverDevices(void) {
    NSMutableArray<AVCaptureDeviceType> *types = [NSMutableArray array];
    [types addObject:AVCaptureDeviceTypeBuiltInWideAngleCamera];
    if (@available(iOS 17.0, *)) {
        [types addObject:AVCaptureDeviceTypeExternal];
    }
    AVCaptureDeviceDiscoverySession *disc = [AVCaptureDeviceDiscoverySession
        discoverySessionWithDeviceTypes:types
                              mediaType:AVMediaTypeVideo
                               position:AVCaptureDevicePositionUnspecified];
    return disc.devices ?: @[];
}

static BOOL avcapDeviceHasC2Format(AVCaptureDevice *dev) {
    for (AVCaptureDeviceFormat *f in dev.formats) {
        CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
        if ((d.width == 1280 && d.height == 720) ||
            (d.width == 1920 && d.height == 1080) ||
            (d.width == 1280 && d.height == 960) ||
            (d.width == 1440 && d.height == 1080)) {
            return YES;
        }
    }
    return NO;
}

static AVCaptureDeviceFormat *avcapSelectFormat(AVCaptureDevice *dev) {
    static const struct { int32_t w; int32_t h; } kPrefs[] = {
        { 1280,  720 },
        { 1920, 1080 },
        { 1280,  960 },
        { 1440, 1080 },
    };
    for (size_t i = 0; i < sizeof(kPrefs) / sizeof(kPrefs[0]); ++i) {
        AVCaptureDeviceFormat *fallbackDim = nil;
        for (AVCaptureDeviceFormat *f in dev.formats) {
            CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
            if (d.width == kPrefs[i].w && d.height == kPrefs[i].h) {
                FourCharCode sub = CMFormatDescriptionGetMediaSubType(f.formatDescription);
                if (sub == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
                    return f;
                }
                if (!fallbackDim) fallbackDim = f;
            }
        }
        if (fallbackDim) return fallbackDim;
    }

    AVCaptureDeviceFormat *best = nil;
    int64_t bestArea = -1;
    for (AVCaptureDeviceFormat *f in dev.formats) {
        CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
        if (d.width <= 0 || d.height <= 0) continue;
        int64_t area = (int64_t)d.width * (int64_t)d.height;
        if (d.width <= 1920 && d.height <= 1080 && area > bestArea) {
            bestArea = area;
            best = f;
        }
    }
    return best ?: dev.formats.firstObject;
}

static NSArray<NSDictionary *> *avcapSummarizeDevices(NSArray<AVCaptureDevice *> *devs) {
    NSMutableArray<NSDictionary *> *list = [NSMutableArray arrayWithCapacity:devs.count];
    for (AVCaptureDevice *d in devs) {
        NSMutableArray<NSString *> *fmts = [NSMutableArray array];
        for (AVCaptureDeviceFormat *f in d.formats) {
            CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
            [fmts addObject:[NSString stringWithFormat:@"%dx%d(%@)",
                             dim.width, dim.height,
                             avcapFourCCString(CMFormatDescriptionGetMediaSubType(f.formatDescription))]];
        }
        [list addObject:@{
            @"uniqueID": d.uniqueID ?: @"",
            @"localizedName": d.localizedName ?: @"",
            @"deviceType": d.deviceType ?: @"",
            @"position": @(d.position),
            @"positionName": avcapPositionName(d.position),
            @"connected": @(d.connected),
            @"formats": fmts,
        }];
    }
    return list;
}

static BOOL avcapWriteFileAtomic(NSString *path, NSData *data, int *outErrno) {
    if (!path.length || !data.length) {
        if (outErrno) *outErrno = EINVAL;
        return NO;
    }
    const char *cpath = path.fileSystemRepresentation;
    int fd = open(cpath, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (outErrno) *outErrno = errno;
        return NO;
    }
    const uint8_t *p = (const uint8_t *)data.bytes;
    size_t rem = data.length;
    while (rem > 0) {
        ssize_t w = write(fd, p, rem);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (outErrno) *outErrno = errno;
            close(fd);
            unlink(cpath);
            return NO;
        }
        p += (size_t)w;
        rem -= (size_t)w;
    }
    close(fd);
    return YES;
}

@interface EldenAvCapPhotoDelegate : NSObject <AVCapturePhotoCaptureDelegate> {
@public
    _Atomic int _photoDone;
}
@property (nonatomic, strong) NSData *photoData;
@property (nonatomic, copy) NSString *photoError;
@property (nonatomic, copy) NSString *photoErrorDomain;
@property (nonatomic, assign) NSInteger photoErrorCode;
@property (nonatomic, copy) NSString *photoUnderlyingError;
@property (nonatomic, assign) BOOL didWillCapture;
@property (nonatomic, assign) BOOL didCapture;
@end

@implementation EldenAvCapPhotoDelegate
- (void)captureOutput:(AVCapturePhotoOutput *)output willCapturePhotoForResolvedSettings:(AVCaptureResolvedPhotoSettings *)resolvedSettings {
    (void)output; (void)resolvedSettings;
    @synchronized(self) { self.didWillCapture = YES; }
}
- (void)captureOutput:(AVCapturePhotoOutput *)output didCapturePhotoForResolvedSettings:(AVCaptureResolvedPhotoSettings *)resolvedSettings {
    (void)output; (void)resolvedSettings;
    @synchronized(self) { self.didCapture = YES; }
}
- (void)captureOutput:(AVCapturePhotoOutput *)output didFinishProcessingPhoto:(AVCapturePhoto *)photo error:(NSError *)error {
    (void)output;
    @synchronized(self) {
        if (error) {
            self.photoError = error.localizedDescription ?: @"photo_error";
            self.photoErrorDomain = error.domain ?: @"";
            self.photoErrorCode = error.code;
            NSError *ue = error.userInfo[NSUnderlyingErrorKey];
            self.photoUnderlyingError = ue ? [NSString stringWithFormat:@"%@:%ld:%@", ue.domain ?: @"", (long)ue.code, ue.localizedDescription ?: @""] : @"";
        } else {
            self.photoData = [photo fileDataRepresentation];
            if (!self.photoData.length) {
                self.photoError = @"empty_fileDataRepresentation";
            }
        }
    }
    atomic_store(&_photoDone, 1);
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        uint64_t startNs = avcapNowNs();

        NSString *sensor = @"rear";
        NSString *fmtArg = @"420f";
        NSString *outPath = nil;
        double timeoutSec = 10.0;
        int targetFrame = 4;
        BOOL photoMode = NO;

        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--sensor") == 0 && i + 1 < argc) {
                sensor = [NSString stringWithUTF8String:argv[++i]] ?: @"rear";
            } else if (strcmp(argv[i], "--fmt") == 0 && i + 1 < argc) {
                fmtArg = [NSString stringWithUTF8String:argv[++i]] ?: @"420f";
            } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
                outPath = [NSString stringWithUTF8String:argv[++i]];
            } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
                timeoutSec = strtod(argv[++i], NULL);
            } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
                targetFrame = atoi(argv[++i]);
            } else if (strcmp(argv[i], "--photo") == 0) {
                photoMode = YES;
            }
        }

        if (![sensor isEqualToString:@"rear"] && ![sensor isEqualToString:@"front"]) {
            avcapEmitJson(@{
                @"ok": @NO,
                @"error": @"invalid_sensor",
                @"sensor": sensor,
                @"elapsedMs": @(avcapElapsedMs(startNs)),
            });
            return 2;
        }
        if (![fmtArg isEqualToString:@"420f"] && ![fmtArg isEqualToString:@"bgra"]) {
            avcapEmitJson(@{
                @"ok": @NO,
                @"error": @"invalid_format",
                @"requestedFormat": fmtArg,
                @"elapsedMs": @(avcapElapsedMs(startNs)),
            });
            return 2;
        }
        if (!outPath.length) {
            avcapEmitJson(@{
                @"ok": @NO,
                @"error": @"missing_out_path",
                @"elapsedMs": @(avcapElapsedMs(startNs)),
            });
            return 2;
        }
        if (timeoutSec < 1.0) timeoutSec = 1.0;
        if (timeoutSec > 30.0) timeoutSec = 30.0;
        if (targetFrame < 1) targetFrame = 1;
        if (targetFrame > 60) targetFrame = 60;

        id obsStart = nil;
        id obsStop = nil;
        id obsErr = nil;
        id obsInt = nil;
        AVCaptureSession *session = nil;
        BOOL stopCompleted = YES;
        int exitCode = 1;

        @try {
            // Pump main CFRunLoop once before AVFoundation calls so main runloop infrastructure is warm.
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);

            AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
            NSArray<AVCaptureDevice *> *devs = avcapDiscoverDevices();
            NSArray<NSDictionary *> *devSummary = avcapSummarizeDevices(devs);

            BOOL wantFront = [sensor isEqualToString:@"front"];
            AVCaptureDevicePosition wantPos = wantFront ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack;

            // Strict selection by device.position, with strict External-camera fallback (AVCaptureDeviceTypeExternal
            // reports AVCaptureDevicePositionUnspecified == 0, distinguishing Rear vs Front by uniqueID / localizedName).
            // NEVER cross-select Rear when Front is requested.
            BOOL (^matchesSensor)(AVCaptureDevice *) = ^BOOL(AVCaptureDevice *d) {
                if (d.position == wantPos) return YES;
                if (d.position != AVCaptureDevicePositionUnspecified) return NO;
                NSString *uid = d.uniqueID ?: @"";
                NSString *name = d.localizedName ?: @"";
                if (wantFront) {
                    if ([uid hasPrefix:@"E1DE0002"]) return YES;
                    return ([name rangeOfString:@"Front" options:NSCaseInsensitiveSearch].location != NSNotFound) &&
                           ([name rangeOfString:@"Rear" options:NSCaseInsensitiveSearch].location == NSNotFound);
                } else {
                    if ([uid hasPrefix:@"E1DE0001"]) return YES;
                    return ([name rangeOfString:@"Rear" options:NSCaseInsensitiveSearch].location != NSNotFound) &&
                           ([name rangeOfString:@"Front" options:NSCaseInsensitiveSearch].location == NSNotFound);
                }
            };

            AVCaptureDevice *chosen = nil;
            for (AVCaptureDevice *d in devs) {
                if (matchesSensor(d) && avcapDeviceHasC2Format(d)) {
                    chosen = d;
                    break;
                }
            }
            if (!chosen) {
                for (AVCaptureDevice *d in devs) {
                    if (matchesSensor(d)) {
                        chosen = d;
                        break;
                    }
                }
            }

            if (!chosen) {
                avcapEmitJson(@{
                    @"ok": @NO,
                    @"error": devs.count == 0 ? @"no_avcapture_devices" : @"no_device_for_position",
                    @"sensor": sensor,
                    @"wantPosition": @(wantPos),
                    @"wantPositionName": avcapPositionName(wantPos),
                    @"authStatus": @(auth),
                    @"authStatusName": avcapAuthStatusName(auth),
                    @"devices": devSummary,
                    @"elapsedMs": @(avcapElapsedMs(startNs)),
                });
                return 2;
            }

            if (auth != AVAuthorizationStatusAuthorized) {
                avcapEmitJson(@{
                    @"ok": @NO,
                    @"error": @"tcc_not_authorized",
                    @"sensor": sensor,
                    @"authStatus": @(auth),
                    @"authStatusName": avcapAuthStatusName(auth),
                    @"device": chosen.localizedName ?: @"",
                    @"uniqueID": chosen.uniqueID ?: @"",
                    @"position": @(chosen.position),
                    @"deviceType": chosen.deviceType ?: @"",
                    @"elapsedMs": @(avcapElapsedMs(startNs)),
                });
                return 3;
            }

            NSError *inputErr = nil;
            AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:chosen error:&inputErr];
            if (!input) {
                NSError *ue = inputErr.userInfo[NSUnderlyingErrorKey];
                avcapEmitJson(@{
                    @"ok": @NO,
                    @"error": @"input_failed",
                    @"detail": inputErr.localizedDescription ?: @"?",
                    @"errorDomain": inputErr.domain ?: @"",
                    @"errorCode": @(inputErr.code),
                    @"underlyingError": ue.localizedDescription ?: @"",
                    @"underlyingErrorDomain": ue.domain ?: @"",
                    @"underlyingErrorCode": @(ue ? ue.code : 0),
                    @"sensor": sensor,
                    @"device": chosen.localizedName ?: @"",
                    @"uniqueID": chosen.uniqueID ?: @"",
                    @"position": @(chosen.position),
                    @"deviceType": chosen.deviceType ?: @"",
                    @"elapsedMs": @(avcapElapsedMs(startNs)),
                });
                return 1;
            }

            AVCaptureDeviceFormat *targetFmt = avcapSelectFormat(chosen);
            NSString *activeFmtDesc = @"";
            if (targetFmt) {
                CMVideoDimensions td = CMVideoFormatDescriptionGetDimensions(targetFmt.formatDescription);
                activeFmtDesc = [NSString stringWithFormat:@"%dx%d(%@)",
                                 td.width, td.height,
                                 avcapFourCCString(CMFormatDescriptionGetMediaSubType(targetFmt.formatDescription))];
            }

            session = [[AVCaptureSession alloc] init];
            EldenAvCapState *state = [[EldenAvCapState alloc] init];
            NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];

            obsStart = [nc addObserverForName:AVCaptureSessionDidStartRunningNotification
                                       object:session
                                        queue:nil
                                   usingBlock:^(NSNotification *note) {
                (void)note;
                @synchronized(state) { state.didStart = YES; }
            }];
            obsStop = [nc addObserverForName:AVCaptureSessionDidStopRunningNotification
                                      object:session
                                       queue:nil
                                  usingBlock:^(NSNotification *note) {
                (void)note;
                @synchronized(state) { state.didStop = YES; }
            }];
            obsErr = [nc addObserverForName:AVCaptureSessionRuntimeErrorNotification
                                     object:session
                                      queue:nil
                                 usingBlock:^(NSNotification *note) {
                NSError *re = note.userInfo[AVCaptureSessionErrorKey];
                NSError *ue = re.userInfo[NSUnderlyingErrorKey];
                @synchronized(state) {
                    state.runtimeError = re.localizedDescription ?: @"runtime_error";
                    state.runtimeErrorDomain = re.domain ?: @"";
                    state.runtimeErrorCode = re.code;
                    if (ue) {
                        state.underlyingError = ue.localizedDescription ?: @"";
                        state.underlyingErrorDomain = ue.domain ?: @"";
                        state.underlyingErrorCode = ue.code;
                    }
                }
            }];
            obsInt = [nc addObserverForName:AVCaptureSessionWasInterruptedNotification
                                     object:session
                                      queue:nil
                                 usingBlock:^(NSNotification *note) {
                NSNumber *r = note.userInfo[AVCaptureSessionInterruptionReasonKey];
                @synchronized(state) {
                    state.interrupted = YES;
                    state.interruptionReason = r ? r.integerValue : -1;
                }
            }];

            [session beginConfiguration];
            session.usesApplicationAudioSession = NO;
            session.automaticallyConfiguresApplicationAudioSession = NO;
            session.sessionPreset = AVCaptureSessionPresetInputPriority;

            if (![session canAddInput:input]) {
                [session commitConfiguration];
                avcapEmitJson(@{
                    @"ok": @NO,
                    @"error": @"cannot_add_input",
                    @"sensor": sensor,
                    @"device": chosen.localizedName ?: @"",
                    @"uniqueID": chosen.uniqueID ?: @"",
                    @"position": @(chosen.position),
                    @"deviceType": chosen.deviceType ?: @"",
                    @"activeFormat": activeFmtDesc,
                    @"elapsedMs": @(avcapElapsedMs(startNs)),
                });
                return 1;
            }
            [session addInput:input];

            if (targetFmt) {
                NSError *lockErr = nil;
                if ([chosen lockForConfiguration:&lockErr]) {
                    chosen.activeFormat = targetFmt;
                    [chosen unlockForConfiguration];
                }
            }

            AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
            NSArray<NSNumber *> *availFmts = output.availableVideoCVPixelFormatTypes ?: @[];
            NSMutableArray<NSString *> *availNames = [NSMutableArray arrayWithCapacity:availFmts.count];
            for (NSNumber *n in availFmts) {
                [availNames addObject:avcapFourCCString((OSType)n.unsignedIntValue)];
            }

            OSType desiredFourCC = [fmtArg isEqualToString:@"bgra"]
                ? kCVPixelFormatType_32BGRA
                : kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
            NSNumber *negotiatedNum = nil;
            if ([availFmts containsObject:@(desiredFourCC)]) {
                negotiatedNum = @(desiredFourCC);
            } else if ([fmtArg isEqualToString:@"420f"] &&
                       [availFmts containsObject:@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)]) {
                negotiatedNum = @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            } else {
                [session commitConfiguration];
                avcapEmitJson(@{
                    @"ok": @NO,
                    @"error": @"unsupported_pixel_format",
                    @"sensor": sensor,
                    @"requestedFormat": fmtArg,
                    @"availableFormats": availNames,
                    @"device": chosen.localizedName ?: @"",
                    @"elapsedMs": @(avcapElapsedMs(startNs)),
                });
                return 1;
            }

            output.videoSettings = @{ (id)kCVPixelBufferPixelFormatTypeKey: negotiatedNum };
            output.alwaysDiscardsLateVideoFrames = YES;

            EldenAvCapGrabber *grabber = [[EldenAvCapGrabber alloc] init];
            grabber.targetFrame = targetFrame;
            dispatch_queue_t sampleQueue = dispatch_queue_create("com.apple.avcapture.samplequeue", DISPATCH_QUEUE_SERIAL);
            [output setSampleBufferDelegate:grabber queue:sampleQueue];

            if (![session canAddOutput:output]) {
                [session commitConfiguration];
                avcapEmitJson(@{
                    @"ok": @NO,
                    @"error": @"cannot_add_output",
                    @"sensor": sensor,
                    @"device": chosen.localizedName ?: @"",
                    @"elapsedMs": @(avcapElapsedMs(startNs)),
                });
                return 1;
            }
            [session addOutput:output];
            AVCapturePhotoOutput *photoOut = nil;
            EldenAvCapPhotoDelegate *photoDel = nil;
            NSArray<NSString *> *availPhotoCodecs = @[];
            if (photoMode) {
                photoOut = [[AVCapturePhotoOutput alloc] init];
                if ([session canAddOutput:photoOut]) {
                    [session addOutput:photoOut];
                    availPhotoCodecs = photoOut.availablePhotoCodecTypes ?: @[];
                } else {
                    photoOut = nil;
                }
            }
            [session commitConfiguration];

            // Run startRunning on a dedicated serial session queue while main thread pumps CFRunLoop.
            dispatch_queue_t sessionQueue = dispatch_queue_create("com.apple.avcapture.sessionqueue", DISPATCH_QUEUE_SERIAL);
            dispatch_async(sessionQueue, ^{
                [session startRunning];
                @synchronized(state) { state.startReturned = YES; }
            });

            uint64_t deadlineNs = startNs + (uint64_t)(timeoutSec * 1000000000.0);
            while (!atomic_load(&grabber->_doneFlag)) {
                if (avcapNowNs() >= deadlineNs) break;
                BOOL fatalErr = NO;
                @synchronized(state) {
                    if (state.runtimeErrorCode != 0 && state.startReturned && !session.isRunning) {
                        fatalErr = YES;
                    }
                }
                if (fatalErr) break;
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
            }

            if (photoMode && photoOut && session.isRunning) {
                photoDel = [[EldenAvCapPhotoDelegate alloc] init];
                AVCapturePhotoSettings *ps = [AVCapturePhotoSettings photoSettings];
                dispatch_async(sessionQueue, ^{
                    [photoOut capturePhotoWithSettings:ps delegate:photoDel];
                });
                uint64_t pDeadline = avcapNowNs() + 8000000000ULL;
                while (!atomic_load(&photoDel->_photoDone) && avcapNowNs() < pDeadline) {
                    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
                }
            }

            BOOL wasRunning = session.isRunning;

            // Stop session asynchronously while continuing to pump CFRunLoop (bounded 2s teardown).
            stopCompleted = NO;
            dispatch_async(sessionQueue, ^{
                if (session.isRunning) {
                    [session stopRunning];
                }
                @synchronized(state) { state.stopReturned = YES; }
            });
            uint64_t stopDeadlineNs = avcapNowNs() + 2000000000ULL;
            while (avcapNowNs() < stopDeadlineNs) {
                BOOL sr = NO;
                @synchronized(state) { sr = state.stopReturned; }
                if (sr) {
                    stopCompleted = YES;
                    break;
                }
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
            }

            // If at least 1 frame arrived before timeout (fewer than targetFrame), encode it now.
            [grabber finalizeFallbackIfNeeded];

            NSData *jpgData = nil;
            int frames = 0;
            uint32_t capW = 0, capH = 0;
            OSType capFmt = 0;
            BOOL capIOSurface = NO;
            @synchronized(grabber) {
                jpgData = grabber.jpegData;
                frames = grabber.frameCount;
                capW = grabber.width;
                capH = grabber.height;
                capFmt = grabber.pixelFormat;
                capIOSurface = grabber.iosurfaceBacked;
            }

            BOOL didStart = NO, interrupted = NO;
            NSInteger intReason = -1, errCode = 0, uErrCode = 0;
            NSString *errStr = @"", *errDom = @"", *uErrStr = @"", *uErrDom = @"";
            @synchronized(state) {
                didStart = state.didStart;
                interrupted = state.interrupted;
                intReason = state.interruptionReason;
                errStr = state.runtimeError ?: @"";
                errDom = state.runtimeErrorDomain ?: @"";
                errCode = state.runtimeErrorCode;
                uErrStr = state.underlyingError ?: @"";
                uErrDom = state.underlyingErrorDomain ?: @"";
                uErrCode = state.underlyingErrorCode;
            }

            NSString *negFmtStr = avcapFourCCString((OSType)negotiatedNum.unsignedIntValue);
            NSString *capFmtStr = capFmt ? avcapFourCCString(capFmt) : negFmtStr;

            if (photoMode) {
                NSData *pData = nil;
                NSString *pErr = @"", *pDom = @"", *pUErr = @"";
                NSInteger pCode = 0;
                BOOL pWill = NO, pDid = NO;
                if (photoDel) {
                    @synchronized(photoDel) {
                        pData = photoDel.photoData;
                        pErr = photoDel.photoError ?: @"";
                        pDom = photoDel.photoErrorDomain ?: @"";
                        pCode = photoDel.photoErrorCode;
                        pUErr = photoDel.photoUnderlyingError ?: @"";
                        pWill = photoDel.didWillCapture;
                        pDid = photoDel.didCapture;
                    }
                }
                if (pData.length > 0) {
                    int writeErr = 0;
                    avcapWriteFileAtomic(outPath, pData, &writeErr);
                }
                avcapEmitJson(@{
                    @"ok": @(pData.length > 0),
                    @"photoMode": @YES,
                    @"photoAdded": @(photoOut != nil),
                    @"availablePhotoCodecTypes": availPhotoCodecs,
                    @"didWillCapture": @(pWill),
                    @"didCapture": @(pDid),
                    @"photoBytes": @(pData.length),
                    @"photoError": pErr,
                    @"photoErrorDomain": pDom,
                    @"photoErrorCode": @(pCode),
                    @"photoUnderlyingError": pUErr,
                    @"videoFrames": @(frames),
                    @"sensor": sensor,
                    @"device": chosen.localizedName ?: @"",
                    @"elapsedMs": @(avcapElapsedMs(startNs)),
                });
                exitCode = (pData.length > 0) ? 0 : 1;
            } else if (jpgData.length > 0) {
                int writeErr = 0;
                if (!avcapWriteFileAtomic(outPath, jpgData, &writeErr)) {
                    avcapEmitJson(@{
                        @"ok": @NO,
                        @"error": @"write_out_failed",
                        @"errno": @(writeErr),
                        @"detail": @(strerror(writeErr)),
                        @"outPath": outPath,
                        @"elapsedMs": @(avcapElapsedMs(startNs)),
                    });
                    exitCode = 1;
                } else {
                    avcapEmitJson(@{
                        @"ok": @YES,
                        @"sensor": sensor,
                        @"device": chosen.localizedName ?: @"",
                        @"uniqueID": chosen.uniqueID ?: @"",
                        @"position": @(chosen.position),
                        @"positionName": avcapPositionName(chosen.position),
                        @"deviceType": chosen.deviceType ?: @"",
                        @"activeFormat": activeFmtDesc,
                        @"requestedFormat": fmtArg,
                        @"negotiatedFormat": negFmtStr,
                        @"pixelFormat": capFmtStr,
                        @"width": @(capW),
                        @"height": @(capH),
                        @"frames": @(frames),
                        @"iosurface": @(capIOSurface),
                        @"jpegBytes": @(jpgData.length),
                        @"outPath": outPath,
                        @"didStart": @(didStart),
                        @"running": @(wasRunning),
                        @"interrupted": @(interrupted),
                        @"interruptionReason": @(intReason),
                        @"runtimeError": errStr,
                        @"runtimeErrorDomain": errDom,
                        @"runtimeErrorCode": @(errCode),
                        @"underlyingError": uErrStr,
                        @"underlyingErrorDomain": uErrDom,
                        @"underlyingErrorCode": @(uErrCode),
                        @"elapsedMs": @(avcapElapsedMs(startNs)),
                    });
                    exitCode = 0;
                }
            } else {
                NSString *errTag = interrupted
                    ? @"avcapture_interrupted"
                    : (errCode != 0 ? @"avcapture_runtime_error" : @"avcapture_timeout");
                avcapEmitJson(@{
                    @"ok": @NO,
                    @"error": errTag,
                    @"sensor": sensor,
                    @"device": chosen.localizedName ?: @"",
                    @"uniqueID": chosen.uniqueID ?: @"",
                    @"position": @(chosen.position),
                    @"positionName": avcapPositionName(chosen.position),
                    @"deviceType": chosen.deviceType ?: @"",
                    @"activeFormat": activeFmtDesc,
                    @"requestedFormat": fmtArg,
                    @"negotiatedFormat": negFmtStr,
                    @"pixelFormat": capFmtStr,
                    @"width": @(capW),
                    @"height": @(capH),
                    @"frames": @(frames),
                    @"iosurface": @(capIOSurface),
                    @"didStart": @(didStart),
                    @"running": @(wasRunning),
                    @"interrupted": @(interrupted),
                    @"interruptionReason": @(intReason),
                    @"runtimeError": errStr,
                    @"runtimeErrorDomain": errDom,
                    @"runtimeErrorCode": @(errCode),
                    @"underlyingError": uErrStr,
                    @"underlyingErrorDomain": uErrDom,
                    @"underlyingErrorCode": @(uErrCode),
                    @"authStatus": @(auth),
                    @"authStatusName": avcapAuthStatusName(auth),
                    @"elapsedMs": @(avcapElapsedMs(startNs)),
                });
                exitCode = 1;
            }
        } @catch (NSException *ex) {
            avcapEmitJson(@{
                @"ok": @NO,
                @"error": @"avcapture_exception",
                @"exception": ex.name ?: @"",
                @"reason": ex.reason ?: @"",
                @"elapsedMs": @(avcapElapsedMs(startNs)),
            });
            exitCode = 1;
        } @finally {
            NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
            if (obsStart) [nc removeObserver:obsStart];
            if (obsStop) [nc removeObserver:obsStop];
            if (obsErr) [nc removeObserver:obsErr];
            if (obsInt) [nc removeObserver:obsInt];
        }

        if (!stopCompleted) {
            fflush(stdout);
            _exit(exitCode);
        }
        return exitCode;
    }
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC Dual Camera iPadOS 27.2.1 (24B156) CoreMediaIO CMIOExtension LaunchDaemon.
// Modeled 1:1 on Apple's stock /usr/libexec/UVCAssistant LaunchDaemon contract:
//   - Subscribes to com.apple.cmio.registerassistantservice.system-extensions.matching
//   - Publishes Rear Samsung S5KJNS (1020x768 NV12 @ 30fps, position=Back) &
//     Front GalaxyCore GC08A8 (816x612 NV12 @ 30fps, position=Front) with distinct UUIDs/names
//   - Streams live hardware DMA frames from kern.elden_cam_{ctl,frame} through EldenCamIsp.h -> IOSurface CVPixelBuffer
//   - Zero idle power draw: opens hardware ONLY on startStreamAndReturnError:, closes on stopStreamAndReturnError:.
//
// 24B156 CMCapture / AVFCapture metadata contract:
//   When cameracaptured sees kern.hv_vmm_present==1 (required by BWFigCaptureDeviceVendor init
//   when no Apple ISP driver is present), CMCapture _FigCaptureExternalCameraReplacesBuiltIn
//   returns 1 with *outIsFront=0, collapsing ALL CMIOExtension devices onto built-in_video:0 /
//   "Back Camera" / position=1. Disabling _FigCaptureExternalCameraReplacesBuiltIn via boot
//   text-fixup (CMCapture 0x1b05e8fe4) lets CMCapture honor CMIOExtensionPropertyStreamPosition
//   (1=Back, 2=Front) and per-device uniqueID/localizedName; pairing with the DeviceType=@2 fixup
//   (CMCapture 0x1b097facc) keeps AVCaptureDeviceTypeBuiltInWideAngleCamera so AVFCapture
//   -[AVCaptureFigVideoDevice _initWithFigCaptureSource:] preserves position=1/2 instead of zeroing it.
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurfaceRef.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#import "EldenCamWire.h"
#import "EldenCamIsp.h"

// --- Forward declarations for CoreMediaIO CMIOExtension classes exported by 24B156 arm64e CoreMediaIO.tbd ---
typedef NSString *CMIOExtensionProperty;
typedef NS_ENUM(NSInteger, CMIOExtensionStreamDirection) {
    CMIOExtensionStreamDirectionSource = 0,
    CMIOExtensionStreamDirectionSink   = 1,
};
typedef NS_ENUM(NSInteger, CMIOExtensionStreamClockType) {
    CMIOExtensionStreamClockTypeHostTime = 0,
};
typedef NS_OPTIONS(uint32_t, CMIOExtensionStreamDiscontinuityFlags) {
    CMIOExtensionStreamDiscontinuityFlagNone    = 0,
    CMIOExtensionStreamDiscontinuityFlagUnknown = (1u << 0),
    CMIOExtensionStreamDiscontinuityFlagTime    = (1u << 1),
};

extern CMIOExtensionProperty const CMIOExtensionPropertyProviderName;
extern CMIOExtensionProperty const CMIOExtensionPropertyProviderManufacturer;
extern CMIOExtensionProperty const CMIOExtensionPropertyDeviceModel;
extern CMIOExtensionProperty const CMIOExtensionPropertyDeviceIsSuspended;
extern CMIOExtensionProperty const CMIOExtensionPropertyDeviceTransportType;
extern CMIOExtensionProperty const CMIOExtensionPropertyDeviceCanBeDefaultInputDevice;
extern CMIOExtensionProperty const CMIOExtensionPropertyDeviceManufacturer;
extern CMIOExtensionProperty const CMIOExtensionPropertyDeviceNameNonLocalized;
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamActiveFormatIndex;
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamFrameDuration;
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamMaxFrameDuration;
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamLatency;
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamPosition;
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamDeviceHasWideCamera;

@interface CMIOExtensionClient : NSObject
@property (atomic, readonly) NSUUID *clientID;
@end

@interface CMIOExtensionPropertyAttributes : NSObject
+ (instancetype)readOnlyPropertyAttribute;
@end

@interface CMIOExtensionPropertyState : NSObject
+ (instancetype)propertyStateWithValue:(nullable id)value
                            attributes:(nullable CMIOExtensionPropertyAttributes *)attributes;
@end

@interface CMIOExtensionProviderProperties : NSObject
+ (instancetype)providerPropertiesWithDictionary:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *)dict;
@property (atomic, strong, nullable) NSString *name;
@property (atomic, strong, nullable) NSString *manufacturer;
@end

@interface CMIOExtensionDeviceProperties : NSObject
+ (instancetype)devicePropertiesWithDictionary:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *)dict;
@property (atomic, strong, nullable) NSString *model;
@property (atomic, strong, nullable) NSNumber *suspended;
@property (atomic, strong, nullable) NSNumber *transportType;
- (void)setPropertyState:(nullable CMIOExtensionPropertyState *)propertyState forProperty:(CMIOExtensionProperty)property;
@end

@interface CMIOExtensionStreamProperties : NSObject
+ (instancetype)streamPropertiesWithDictionary:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *)dict;
@property (atomic, strong, nullable) NSNumber *activeFormatIndex;
@property (atomic, strong, nullable) NSDictionary *frameDuration;
@property (atomic, strong, nullable) NSDictionary *maxFrameDuration;
- (void)setPropertyState:(nullable CMIOExtensionPropertyState *)propertyState forProperty:(CMIOExtensionProperty)property;
@end

@interface CMIOExtensionStreamFormat : NSObject
+ (instancetype)streamFormatWithFormatDescription:(CMFormatDescriptionRef)formatDescription
                                 maxFrameDuration:(CMTime)maxFrameDuration
                                 minFrameDuration:(CMTime)minFrameDuration
                              validFrameDurations:(nullable NSArray<NSDictionary *> *)validFrameDurations;
@end

@protocol CMIOExtensionProviderSource <NSObject>
- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError * _Nullable *)outError;
- (void)disconnectClient:(CMIOExtensionClient *)client;
@property (atomic, readonly, copy) NSSet<CMIOExtensionProperty> *availableProperties;
- (nullable CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError * _Nullable *)outError;
- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError * _Nullable *)outError;
@end

@protocol CMIOExtensionDeviceSource <NSObject>
@property (atomic, readonly, copy) NSSet<CMIOExtensionProperty> *availableProperties;
- (nullable CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError * _Nullable *)outError;
- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError * _Nullable *)outError;
@end

@protocol CMIOExtensionStreamSource <NSObject>
@property (atomic, readonly) NSArray<CMIOExtensionStreamFormat *> *formats;
@property (atomic, readonly, copy) NSSet<CMIOExtensionProperty> *availableProperties;
- (nullable CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError * _Nullable *)outError;
- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError * _Nullable *)outError;
- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client;
- (BOOL)startStreamAndReturnError:(NSError * _Nullable *)outError;
- (BOOL)stopStreamAndReturnError:(NSError * _Nullable *)outError;
@end

@interface CMIOExtensionProvider : NSObject
+ (void)startServiceWithProvider:(CMIOExtensionProvider *)provider;
+ (instancetype)providerWithSource:(id<CMIOExtensionProviderSource>)source clientQueue:(nullable dispatch_queue_t)clientQueue;
- (BOOL)addDevice:(id)device error:(NSError * _Nullable *)outError;
@end

@interface CMIOExtensionDevice : NSObject
+ (instancetype)deviceWithLocalizedName:(NSString *)localizedName
                               deviceID:(NSUUID *)deviceID
                         legacyDeviceID:(nullable NSString *)legacyDeviceID
                                 source:(id<CMIOExtensionDeviceSource>)source;
- (BOOL)addStream:(id)stream error:(NSError * _Nullable *)outError;
@end

@interface CMIOExtensionStream : NSObject
+ (instancetype)streamWithLocalizedName:(NSString *)localizedName
                               streamID:(NSUUID *)streamID
                              direction:(CMIOExtensionStreamDirection)direction
                              clockType:(CMIOExtensionStreamClockType)clockType
                                 source:(id<CMIOExtensionStreamSource>)source;
- (void)sendSampleBuffer:(CMSampleBufferRef)sampleBuffer
           discontinuity:(CMIOExtensionStreamDiscontinuityFlags)discontinuity
   hostTimeInNanoseconds:(uint64_t)hostTimeInNanoseconds;
@end

// --- Console logger ---
static void camLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void camLog(const char *fmt, ...)
{
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (fd >= 0) {
        (void)write(fd, buf, len);
        if (buf[len - 1] != '\n') (void)write(fd, "\n", 1);
        close(fd);
    }
    NSLog(@"%.*s", (int)len, buf);
}

static int camSysctlCtl(const char *cmd)
{
    if (sysctlbyname("kern.elden_cam_ctl", NULL, NULL, (void *)cmd, strlen(cmd)) != 0) {
        return errno ? errno : EIO;
    }
    return 0;
}

static uint64_t camNowNs(void)
{
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return (t * tb.numer) / tb.denom;
}

// Single shared serial queue & active-stream pointer guarding the single kernel RDI0 DMA pipeline
// (kern.elden_cam_ctl open:rear / open:front / close) so Rear<->Front switching is atomic and
// stopping an inactive stream can NEVER close the currently streaming sensor.
@class EldenCamStreamSource;
static __weak EldenCamStreamSource *gActiveStream = nil;
static dispatch_queue_t camHwQueue(void)
{
    static dispatch_queue_t q = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        q = dispatch_queue_create("com.apple.cmio.eldencamassistant.hw", DISPATCH_QUEUE_SERIAL);
    });
    return q;
}

// --- Stream Source ---
@interface EldenCamStreamSource : NSObject <CMIOExtensionStreamSource>
@property (nonatomic, copy) NSString *sensorKey; // "rear" or "front"
@property (nonatomic, assign) uint32_t width;
@property (nonatomic, assign) uint32_t height;
@property (nonatomic, strong) CMIOExtensionStream *stream;
@property (atomic, strong) NSArray<CMIOExtensionStreamFormat *> *formats;
@property (nonatomic, assign) CMFormatDescriptionRef formatDesc;
@property (nonatomic, strong) NSDictionary *pixelBufferAttachments;
@property (nonatomic, assign) CVPixelBufferPoolRef bufferPool;
@property (nonatomic, strong) dispatch_source_t timer;
@property (nonatomic, assign) CMTime activeFrameDuration;
@property (nonatomic, assign) CMTime activeMaxFrameDuration;
@property (nonatomic, assign) uint32_t lastSeq;
@property (nonatomic, assign) uint64_t sentFrames;
@property (nonatomic, assign) BOOL streaming;
@property (nonatomic, assign) uint8_t *rawBuf;
@property (nonatomic, assign) size_t rawCap;
- (instancetype)initWithSensor:(NSString *)sensorKey width:(uint32_t)w height:(uint32_t)h streamID:(NSUUID *)sid name:(NSString *)name;
- (void)stopStreamLockedOnHwQueue;
@end

@implementation EldenCamStreamSource

- (instancetype)initWithSensor:(NSString *)sensorKey width:(uint32_t)w height:(uint32_t)h streamID:(NSUUID *)sid name:(NSString *)name
{
    self = [super init];
    if (!self) return nil;
    _sensorKey = [sensorKey copy];
    _width = w;
    _height = h;
    _rawCap = sizeof(EldenCamFrameHdr) + (size_t)w * (size_t)h * 4u;
    _rawBuf = (uint8_t *)malloc(_rawCap);
    _activeFrameDuration = CMTimeMake(1, 30);
    _activeMaxFrameDuration = CMTimeMake(1, 15);

    _pixelBufferAttachments = @{
        (__bridge NSString *)kCVImageBufferColorPrimariesKey: (__bridge NSString *)kCVImageBufferColorPrimaries_ITU_R_709_2,
        (__bridge NSString *)kCVImageBufferTransferFunctionKey: (__bridge NSString *)kCVImageBufferTransferFunction_ITU_R_709_2,
        (__bridge NSString *)kCVImageBufferYCbCrMatrixKey: (__bridge NSString *)kCVImageBufferYCbCrMatrix_ITU_R_601_4,
    };
    CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
                                   kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                   (int32_t)w, (int32_t)h,
                                   (__bridge CFDictionaryRef)_pixelBufferAttachments, &_formatDesc);
    CMTime dur30 = CMTimeMake(1, 30);
    CMTime dur15 = CMTimeMake(1, 15);
    // Continuous 15-30 fps range (validFrameDurations = nil), matching stock UVCAssistant.
    CMIOExtensionStreamFormat *fmt = [CMIOExtensionStreamFormat
        streamFormatWithFormatDescription:_formatDesc
                         maxFrameDuration:dur15
                         minFrameDuration:dur30
                      validFrameDurations:nil];
    _formats = @[fmt];

    NSDictionary *poolAttrs = @{
        (id)kCVPixelBufferPoolMinimumBufferCountKey: @4,
    };
    NSDictionary *pbAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
        (id)kCVPixelBufferWidthKey: @(w),
        (id)kCVPixelBufferHeightKey: @(h),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    CVPixelBufferPoolCreate(kCFAllocatorDefault,
                            (__bridge CFDictionaryRef)poolAttrs,
                            (__bridge CFDictionaryRef)pbAttrs,
                            &_bufferPool);

    _stream = [CMIOExtensionStream streamWithLocalizedName:name
                                                  streamID:sid
                                                 direction:CMIOExtensionStreamDirectionSource
                                                 clockType:CMIOExtensionStreamClockTypeHostTime
                                                    source:self];
    return self;
}

- (void)dealloc
{
    if (_rawBuf) free(_rawBuf);
    if (_bufferPool) CFRelease(_bufferPool);
    if (_formatDesc) CFRelease(_formatDesc);
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:
        CMIOExtensionPropertyStreamActiveFormatIndex,
        CMIOExtensionPropertyStreamFrameDuration,
        CMIOExtensionPropertyStreamMaxFrameDuration,
        CMIOExtensionPropertyStreamLatency,
        CMIOExtensionPropertyStreamPosition,
        CMIOExtensionPropertyStreamDeviceHasWideCamera,
        nil];
}

- (nullable CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError * _Nullable *)outError
{
    (void)outError;
    CMIOExtensionStreamProperties *props = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) {
        props.activeFormatIndex = @0;
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) {
        CFDictionaryRef d = CMTimeCopyAsDictionary(self.activeFrameDuration, kCFAllocatorDefault);
        props.frameDuration = (__bridge_transfer NSDictionary *)d;
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamMaxFrameDuration]) {
        CFDictionaryRef d = CMTimeCopyAsDictionary(self.activeMaxFrameDuration, kCFAllocatorDefault);
        props.maxFrameDuration = (__bridge_transfer NSDictionary *)d;
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamLatency]) {
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(2)
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyStreamLatency];
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamPosition]) {
        // AVCaptureDevicePositionBack = 1 (Rear S5KJNS), AVCaptureDevicePositionFront = 2 (Front GC08A8).
        // Read by CMCapture _CMIOExtensionFigCaptureStreamCreate when _FigCaptureExternalCameraReplacesBuiltIn == 0.
        NSNumber *pos = [self.sensorKey isEqualToString:@"front"] ? @(2) : @(1);
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:pos
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyStreamPosition];
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamDeviceHasWideCamera]) {
        // Both Rear S5KJNS and Front GC08A8 are wide-angle sensors.
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyStreamDeviceHasWideCamera];
    }
    return props;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError * _Nullable *)outError
{
    (void)outError;
    if (streamProperties.frameDuration) {
        CMTime t = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)streamProperties.frameDuration);
        if (CMTIME_IS_VALID(t) && t.value > 0 && t.timescale > 0) {
            self.activeFrameDuration = t;
        }
    }
    if (streamProperties.maxFrameDuration) {
        CMTime t = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)streamProperties.maxFrameDuration);
        if (CMTIME_IS_VALID(t) && t.value > 0 && t.timescale > 0) {
            self.activeMaxFrameDuration = t;
        }
    }
    return YES;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client
{
    (void)client;
    return YES;
}

- (void)pumpOneFrame
{
    if (!self.streaming || gActiveStream != self || !self.rawBuf || !self.bufferPool) return;
    size_t sz = self.rawCap;
    if (sysctlbyname("kern.elden_cam_frame", self.rawBuf, &sz, NULL, 0) != 0) {
        return;
    }
    if (sz < sizeof(EldenCamFrameHdr)) return;
    const EldenCamFrameHdr *hdr = (const EldenCamFrameHdr *)self.rawBuf;
    if (hdr->magic != ELDEN_CAM_FRAME_MAGIC || hdr->version != ELDEN_CAM_FRAME_VERSION) return;
    if (hdr->width != self.width || hdr->height != self.height) return;
    if (sz < sizeof(EldenCamFrameHdr) + hdr->payload_bytes) return;
    if (hdr->seq == self.lastSeq && self.sentFrames > 0) return;

    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, self.bufferPool, &pb) != kCVReturnSuccess || !pb) {
        return;
    }
    CVBufferSetAttachments(pb, (__bridge CFDictionaryRef)self.pixelBufferAttachments, kCVAttachmentMode_ShouldPropagate);
    BOOL hasIOSurface = (CVPixelBufferGetIOSurface(pb) != NULL);

    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *yBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    uint8_t *uvBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    const uint32_t *pix = (const uint32_t *)(self.rawBuf + sizeof(EldenCamFrameHdr));
    if (yBase && uvBase) {
        eldenCamIspToNv12(hdr, pix, yBase, yStride, uvBase, uvStride);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);

    uint64_t hostNs = camNowNs();
    CMSampleTimingInfo timing;
    timing.duration = self.activeFrameDuration;
    timing.presentationTimeStamp = CMTimeMake((int64_t)hostNs, 1000000000);
    timing.decodeTimeStamp = kCMTimeInvalid;

    CMSampleBufferRef sbuf = NULL;
    OSStatus st = CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, NULL, NULL,
                                                     self.formatDesc, &timing, &sbuf);
    CVPixelBufferRelease(pb);
    if (st == noErr && sbuf) {
        CMIOExtensionStreamDiscontinuityFlags flags = (self.sentFrames == 0)
            ? CMIOExtensionStreamDiscontinuityFlagTime
            : CMIOExtensionStreamDiscontinuityFlagNone;
        [self.stream sendSampleBuffer:sbuf
                        discontinuity:flags
                hostTimeInNanoseconds:hostNs];
        CFRelease(sbuf);
        self.lastSeq = hdr->seq;
        self.sentFrames++;
        if (self.sentFrames == 1 || (self.sentFrames % 60) == 0) {
            camLog("ELDEN-CAM-EXT: [%s] sent frame #%llu (seq=%u iosurf=%d mean=%u exp=%u gain=%u)",
                   self.sensorKey.UTF8String, self.sentFrames, hdr->seq,
                   hasIOSurface ? 1 : 0, hdr->bayer_mean, hdr->exp_lines, hdr->gain_code);
        }
    }
}

- (void)stopStreamLockedOnHwQueue
{
    BOOL wasStreaming = self.streaming;
    self.streaming = NO;
    if (self.timer) {
        dispatch_source_cancel(self.timer);
        self.timer = nil;
    }
    if (gActiveStream == self) {
        gActiveStream = nil;
        (void)camSysctlCtl("close");
    }
    if (wasStreaming) {
        camLog("ELDEN-CAM-EXT: stopStream(%s) sent=%llu", self.sensorKey.UTF8String, self.sentFrames);
    }
}

- (BOOL)startStreamAndReturnError:(NSError * _Nullable *)outError
{
    __block int rc = 0;
    dispatch_sync(camHwQueue(), ^{
        EldenCamStreamSource *prev = gActiveStream;
        if (prev && prev != self) {
            camLog("ELDEN-CAM-EXT: switching active sensor %s -> %s",
                   prev.sensorKey.UTF8String, self.sensorKey.UTF8String);
            [prev stopStreamLockedOnHwQueue];
        } else if (self.streaming) {
            [self stopStreamLockedOnHwQueue];
        }

        char cmd[32];
        snprintf(cmd, sizeof(cmd), "open:%s", self.sensorKey.UTF8String);
        camLog("ELDEN-CAM-EXT: startStream(%s)", self.sensorKey.UTF8String);
        rc = camSysctlCtl(cmd);
        if (rc != 0) {
            camLog("ELDEN-CAM-EXT: open:%s failed rc=%d", self.sensorKey.UTF8String, rc);
            return;
        }
        self.lastSeq = 0;
        self.sentFrames = 0;
        self.streaming = YES;
        gActiveStream = self;

        dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, camHwQueue());
        dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC),
                                  33 * NSEC_PER_MSEC, 4 * NSEC_PER_MSEC);
        __weak typeof(self) weakSelf = self;
        dispatch_source_set_event_handler(t, ^{
            [weakSelf pumpOneFrame];
        });
        self.timer = t;
        dispatch_resume(t);
    });
    if (rc != 0) {
        if (outError) {
            *outError = [NSError errorWithDomain:NSPOSIXErrorDomain code:rc userInfo:nil];
        }
        return NO;
    }
    return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError * _Nullable *)outError
{
    (void)outError;
    dispatch_sync(camHwQueue(), ^{
        [self stopStreamLockedOnHwQueue];
    });
    return YES;
}

@end

// --- Device Source ---
@interface EldenCamDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property (nonatomic, copy) NSString *deviceName;
@property (nonatomic, copy) NSString *modelName;
@property (nonatomic, strong) CMIOExtensionDevice *device;
@property (nonatomic, strong) EldenCamStreamSource *streamSource;
- (instancetype)initWithName:(NSString *)name model:(NSString *)model sensor:(NSString *)sensor
                       width:(uint32_t)w height:(uint32_t)h deviceID:(NSUUID *)did streamID:(NSUUID *)sid;
@end

@implementation EldenCamDeviceSource

- (instancetype)initWithName:(NSString *)name model:(NSString *)model sensor:(NSString *)sensor
                       width:(uint32_t)w height:(uint32_t)h deviceID:(NSUUID *)did streamID:(NSUUID *)sid
{
    self = [super init];
    if (!self) return nil;
    _deviceName = [name copy];
    _modelName = [model copy];
    _device = [CMIOExtensionDevice deviceWithLocalizedName:name
                                                  deviceID:did
                                            legacyDeviceID:did.UUIDString
                                                    source:self];
    _streamSource = [[EldenCamStreamSource alloc] initWithSensor:sensor width:w height:h
                                                        streamID:sid name:[name stringByAppendingString:@" Video"]];
    NSError *err = nil;
    if (![_device addStream:_streamSource.stream error:&err]) {
        camLog("ELDEN-CAM-EXT: addStream failed for %s: %s", name.UTF8String, err.localizedDescription.UTF8String ?: "?");
    }
    return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:
        CMIOExtensionPropertyDeviceModel,
        CMIOExtensionPropertyDeviceIsSuspended,
        CMIOExtensionPropertyDeviceTransportType,
        CMIOExtensionPropertyDeviceCanBeDefaultInputDevice,
        CMIOExtensionPropertyDeviceManufacturer,
        CMIOExtensionPropertyDeviceNameNonLocalized,
        nil];
}

- (nullable CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError * _Nullable *)outError
{
    (void)outError;
    CMIOExtensionDeviceProperties *props = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) {
        props.model = self.modelName;
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceIsSuspended]) {
        props.suspended = @NO;
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) {
        // Default kIOAudioDeviceTransportTypeUSB ('usb ' = 0x75736220) matching stock UVCAssistant.
        // Note: 24B156 CMCapture ignores transportType; Front/Rear separation is driven by
        // CMIOExtensionPropertyStreamPosition + distinct deviceID/localizedName once
        // _FigCaptureExternalCameraReplacesBuiltIn returns 0.
        const char *env = getenv("ELDEN_CAM_TRANSPORT");
        uint32_t tt = (env && strcmp(env, "bltn") == 0) ? 0x626c746eu : 0x75736220u;
        props.transportType = @(tt);
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice]) {
        NSNumber *canDefault = [self.streamSource.sensorKey isEqualToString:@"front"] ? @NO : @YES;
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:canDefault
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice];
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceManufacturer]) {
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@"Lenovo"
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyDeviceManufacturer];
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceNameNonLocalized]) {
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:self.deviceName
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyDeviceNameNonLocalized];
    }
    return props;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError * _Nullable *)outError
{
    (void)deviceProperties; (void)outError;
    return YES;
}

@end

// --- Provider Source ---
@interface EldenCamProviderSource : NSObject <CMIOExtensionProviderSource>
@property (nonatomic, strong) CMIOExtensionProvider *provider;
@property (nonatomic, strong) EldenCamDeviceSource *rearDevice;
@property (nonatomic, strong) EldenCamDeviceSource *frontDevice;
@end

@implementation EldenCamProviderSource

- (instancetype)initWithClientQueue:(dispatch_queue_t)queue
{
    self = [super init];
    if (!self) return nil;
    _provider = [CMIOExtensionProvider providerWithSource:self clientQueue:queue];

    NSUUID *rearDevId  = [[NSUUID alloc] initWithUUIDString:@"E1DE0001-322F-4C00-9A01-55354B4A4E53"];
    NSUUID *rearStrId  = [[NSUUID alloc] initWithUUIDString:@"E1DE0001-322F-4C00-9A02-55354B4A4E53"];
    NSUUID *frontDevId = [[NSUUID alloc] initWithUUIDString:@"E1DE0002-322F-4C00-9A01-474330384138"];
    NSUUID *frontStrId = [[NSUUID alloc] initWithUUIDString:@"E1DE0002-322F-4C00-9A02-474330384138"];

    _rearDevice = [[EldenCamDeviceSource alloc] initWithName:@"TB322FC Rear Camera (S5KJNS)"
                                                       model:@"Samsung S5KJNS 13MP"
                                                      sensor:@"rear"
                                                       width:ELDEN_CAM_REAR_OUT_W
                                                      height:ELDEN_CAM_REAR_OUT_H
                                                    deviceID:rearDevId
                                                    streamID:rearStrId];
    _frontDevice = [[EldenCamDeviceSource alloc] initWithName:@"TB322FC Front Camera (GC08A8)"
                                                        model:@"GalaxyCore GC08A8 8MP"
                                                       sensor:@"front"
                                                        width:ELDEN_CAM_FRONT_OUT_W
                                                       height:ELDEN_CAM_FRONT_OUT_H
                                                     deviceID:frontDevId
                                                     streamID:frontStrId];

    NSError *err = nil;
    if (![_provider addDevice:_rearDevice.device error:&err]) {
        camLog("ELDEN-CAM-EXT: addDevice(rear) failed: %s", err.localizedDescription.UTF8String ?: "?");
    }
    if (![_provider addDevice:_frontDevice.device error:&err]) {
        camLog("ELDEN-CAM-EXT: addDevice(front) failed: %s", err.localizedDescription.UTF8String ?: "?");
    }
    return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError * _Nullable *)outError
{
    (void)outError;
    camLog("ELDEN-CAM-EXT: connectClient %s", client.clientID.UUIDString.UTF8String ?: "?");
    return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client
{
    camLog("ELDEN-CAM-EXT: disconnectClient %s", client.clientID.UUIDString.UTF8String ?: "?");
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:
        CMIOExtensionPropertyProviderName,
        CMIOExtensionPropertyProviderManufacturer,
        nil];
}

- (nullable CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError * _Nullable *)outError
{
    (void)outError;
    CMIOExtensionProviderProperties *props = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyProviderName]) {
        props.name = @"Elden Dual Camera Extension";
    }
    if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) {
        props.manufacturer = @"Lenovo Legion Y700 Gen 4 (TB322FC)";
    }
    return props;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError * _Nullable *)outError
{
    (void)providerProperties; (void)outError;
    return YES;
}

@end

int main(void)
{
    @autoreleasepool {
        camLog("ELDEN-CAM-EXT: starting CMIOExtensionProvider (Rear S5KJNS + Front GC08A8)");
        dispatch_queue_t q = dispatch_queue_create("com.apple.cmio.eldencamassistant.client", DISPATCH_QUEUE_SERIAL);
        static EldenCamProviderSource *sSource = nil;
        sSource = [[EldenCamProviderSource alloc] initWithClientQueue:q];

        signal(SIGTERM, SIG_IGN);
        static dispatch_source_t sTermSrc = nil;
        sTermSrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, q);
        dispatch_source_set_event_handler(sTermSrc, ^{
            camLog("ELDEN-CAM-EXT: SIGTERM received -> stopping active streams");
            if (sSource.rearDevice.streamSource.streaming) {
                [sSource.rearDevice.streamSource stopStreamAndReturnError:nil];
            }
            if (sSource.frontDevice.streamSource.streaming) {
                [sSource.frontDevice.streamSource stopStreamAndReturnError:nil];
            }
            _exit(0);
        });
        dispatch_resume(sTermSrc);

        [CMIOExtensionProvider startServiceWithProvider:sSource.provider];
        camLog("ELDEN-CAM-EXT: startServiceWithProvider active, entering dispatch_main");
        dispatch_main();
    }
    return 0;
}

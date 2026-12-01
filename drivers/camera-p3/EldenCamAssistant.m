// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC Dual Camera iPadOS 27.2.1 (24B156) CoreMediaIO CMIOExtension LaunchDaemon (Phase C2).
// Modeled 1:1 on Apple's stock /usr/libexec/UVCAssistant LaunchDaemon contract:
//   - Subscribes to com.apple.cmio.registerassistantservice.system-extensions.matching
//   - Publishes Rear Samsung S5KJNS (position=Back: 1920x1080, 1440x1080, 1280x720, 640x480 '420f') &
//     Front GalaxyCore GC08A8 (position=Front: 1280x720, 1440x1080, 640x480 '420f') with mutable
//     activeFormatIndex, distinct UUIDs/names, and consistent BT.709 full-range attachments.
//   - Streams live hardware DMA frames via wait-on-frame kern.elden_cam_frame through ARM64 NEON ISP
//     (radial LSC + temporal IIR AWB + per-sensor D65 CCM + IEC sRGB 1/2.4 + BT.709 NV12 + 0/180 flip)
//     and rear CDAF hill-climb autofocus (kern.elden_cam_ctl focus:<dac>) -> IOSurface CVPixelBuffer.
//   - Zero idle power draw & zero idle frame RAM: opens hardware asynchronously on startStream,
//     closes on stopStream or when last CMIOExtensionClient disconnects.
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurfaceRef.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#import "EldenCamWire.h"
#import "EldenIsp.h"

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

static BOOL camSysctlReadStatus(char *outBuf, size_t outCap)
{
    if (!outBuf || outCap < 2u) return NO;
    size_t sz = outCap - 1u;
    if (sysctlbyname("kern.elden_cam_ctl", outBuf, &sz, NULL, 0) != 0) {
        outBuf[0] = '\0';
        return NO;
    }
    if (sz >= outCap) sz = outCap - 1u;
    outBuf[sz] = '\0';
    return YES;
}

static uint64_t camNowNs(void)
{
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return (t * tb.numer) / tb.denom;
}

// Single shared HW control queue & generation counter serializing open:/close and Rear<->Front
// switches cleanly without blocking cameracaptured XPC callbacks on startStream/stopStream.
@class EldenCamStreamSource;
static __weak EldenCamStreamSource *gActiveStream = nil;
static _Atomic uint64_t gGlobalStreamGen = 0;

static dispatch_queue_t camHwQueue(void)
{
    static dispatch_queue_t q = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        q = dispatch_queue_create("com.apple.cmio.eldencamassistant.hw", DISPATCH_QUEUE_SERIAL);
    });
    return q;
}

static dispatch_queue_t camFocusQueue(void)
{
    static dispatch_queue_t q = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        q = dispatch_queue_create("com.apple.cmio.eldencamassistant.focus", DISPATCH_QUEUE_SERIAL);
    });
    return q;
}

typedef struct {
    uint32_t width;
    uint32_t height;
} EldenCamPresetDim;

static const EldenCamPresetDim kRearPresets[] = {
    { 1920u, 1080u }, // Index 0 (default): 16:9 full-horizontal-FOV center crop from 2040x1536 (64B aligned)
    { 1280u,  960u }, // Index 1: 4:3 full-FOV (64B-aligned linear stride for VTMetalTransferSession / Adreno)
    { 1280u,  720u }, // Index 2: 16:9 HD (QR / Video calls)
    {  640u,  480u }, // Index 3: 4:3 VGA (Medium / Low)
};

static const EldenCamPresetDim kFrontPresets[] = {
    { 1280u,  720u }, // Index 0 (default): 16:9 HD (FaceTime / Video calls)
    { 1280u,  960u }, // Index 1: 4:3 Photo / Selfie (64B-aligned linear stride)
    {  640u,  480u }, // Index 2: 4:3 VGA
};

// --- Stream Source ---
@interface EldenCamStreamSource : NSObject <CMIOExtensionStreamSource> {
    EldenRgb10IspState _ispState;
    EldenCdafState _cdaf;
    _Atomic uint64_t _streamGen;
    _Atomic int32_t _pendingFocusDac;
    _Atomic uint32_t _focusDispatched;
    CMFormatDescriptionRef _formatDescs[4];
    uint32_t _presetWidths[4];
    uint32_t _presetHeights[4];
    NSUInteger _presetCount;
}
@property (nonatomic, copy) NSString *sensorKey; // "rear" or "front"
@property (nonatomic, assign) uint32_t sensorId;
@property (nonatomic, assign) BOOL isRear;
@property (nonatomic, assign) BOOL flip180;
@property (nonatomic, strong) CMIOExtensionStream *stream;
@property (atomic, strong) NSArray<CMIOExtensionStreamFormat *> *formats;
@property (nonatomic, strong) NSDictionary *pixelBufferAttachments;
@property (nonatomic, strong) NSLock *formatLock;
@property (atomic, assign) NSUInteger activeFormatIndex;
@property (nonatomic, assign) uint32_t outWidth;
@property (nonatomic, assign) uint32_t outHeight;
@property (nonatomic, assign) CMFormatDescriptionRef activeFormatDesc;
@property (nonatomic, assign) CVPixelBufferPoolRef bufferPool;
@property (atomic, assign) CMTime activeFrameDuration;
@property (atomic, assign) CMTime activeMaxFrameDuration;
@property (atomic, assign) BOOL streaming;
@property (nonatomic, assign) uint32_t lastSeq;
@property (nonatomic, assign) uint64_t lastPtsNs;
@property (nonatomic, assign) uint64_t sentFrames;
@property (nonatomic, assign) uint32_t cdafSkipFrames;
- (instancetype)initWithSensor:(NSString *)sensorKey streamID:(NSUUID *)sid name:(NSString *)name;
- (void)cancelStreamImmediate;
@end

@implementation EldenCamStreamSource

- (CVPixelBufferPoolRef)createPoolForWidth:(uint32_t)w height:(uint32_t)h
{
    NSDictionary *poolAttrs = @{
        (id)kCVPixelBufferPoolMinimumBufferCountKey: @4,
    };
    NSDictionary *pbAttrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
        (id)kCVPixelBufferWidthKey: @(w),
        (id)kCVPixelBufferHeightKey: @(h),
        (id)kCVPixelBufferBytesPerRowAlignmentKey: @64,
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        (id)kCVPixelBufferIOSurfaceCoreAnimationCompatibilityKey: @YES,
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    CVPixelBufferPoolRef pool = NULL;
    CVPixelBufferPoolCreate(kCFAllocatorDefault,
                            (__bridge CFDictionaryRef)poolAttrs,
                            (__bridge CFDictionaryRef)pbAttrs,
                            &pool);
    return pool;
}

- (instancetype)initWithSensor:(NSString *)sensorKey streamID:(NSUUID *)sid name:(NSString *)name
{
    self = [super init];
    if (!self) return nil;
    _sensorKey = [sensorKey copy];
    _isRear = ![sensorKey isEqualToString:@"front"];
    _sensorId = _isRear ? ELDEN_CAM_SENSOR_REAR : ELDEN_CAM_SENSOR_FRONT;
    _formatLock = [[NSLock alloc] init];
    _activeFrameDuration = CMTimeMake(1, 30);
    _activeMaxFrameDuration = CMTimeMake(1, 15);
    atomic_store(&_streamGen, 0ULL);
    atomic_store(&_pendingFocusDac, -1);
    atomic_store(&_focusDispatched, 0u);

    elden_rgb10_isp_init(&_ispState, _sensorId);
    elden_cdaf_init(&_cdaf, ELDEN_CDAF_INIT_DAC);

    // DTS mounting orientation: Rear rotation=90 (0 deg landscape), Front rotation=270 (180 deg flip).
    _flip180 = _ispState.profile.default_flip180 ? YES : NO;
    const char *flipEnv = getenv(_isRear ? "ELDEN_CAM_REAR_FLIP" : "ELDEN_CAM_FRONT_FLIP");
    if (flipEnv && (flipEnv[0] == '0' || flipEnv[0] == '1')) {
        _flip180 = (flipEnv[0] == '1') ? YES : NO;
    }

    // Consistent BT.709 full-range ('420f') colorimetry across CMFormatDescription & CVPixelBuffer.
    _pixelBufferAttachments = @{
        (__bridge NSString *)kCVImageBufferColorPrimariesKey: (__bridge NSString *)kCVImageBufferColorPrimaries_ITU_R_709_2,
        (__bridge NSString *)kCVImageBufferTransferFunctionKey: (__bridge NSString *)kCVImageBufferTransferFunction_ITU_R_709_2,
        (__bridge NSString *)kCVImageBufferYCbCrMatrixKey: (__bridge NSString *)kCVImageBufferYCbCrMatrix_ITU_R_709_2,
    };

    const EldenCamPresetDim *presets = _isRear ? kRearPresets : kFrontPresets;
    _presetCount = _isRear ? (sizeof(kRearPresets) / sizeof(kRearPresets[0]))
                           : (sizeof(kFrontPresets) / sizeof(kFrontPresets[0]));

    CMTime dur30 = CMTimeMake(1, 30);
    CMTime dur15 = CMTimeMake(1, 15);
    NSMutableArray<CMIOExtensionStreamFormat *> *fmts = [NSMutableArray arrayWithCapacity:_presetCount];
    for (NSUInteger i = 0; i < _presetCount; ++i) {
        _presetWidths[i] = presets[i].width;
        _presetHeights[i] = presets[i].height;
        CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
                                       kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                       (int32_t)presets[i].width, (int32_t)presets[i].height,
                                       (__bridge CFDictionaryRef)_pixelBufferAttachments,
                                       &_formatDescs[i]);
        CMIOExtensionStreamFormat *fmt = [CMIOExtensionStreamFormat
            streamFormatWithFormatDescription:_formatDescs[i]
                             maxFrameDuration:dur15
                             minFrameDuration:dur30
                          validFrameDurations:nil];
        [fmts addObject:fmt];
    }
    _formats = [fmts copy];
    _activeFormatIndex = 0;
    _outWidth = _presetWidths[0];
    _outHeight = _presetHeights[0];
    _activeFormatDesc = _formatDescs[0];
    _bufferPool = [self createPoolForWidth:_outWidth height:_outHeight];

    _stream = [CMIOExtensionStream streamWithLocalizedName:name
                                                  streamID:sid
                                                 direction:CMIOExtensionStreamDirectionSource
                                                 clockType:CMIOExtensionStreamClockTypeHostTime
                                                    source:self];
    return self;
}

- (void)dealloc
{
    elden_rgb10_isp_destroy(&_ispState);
    if (_bufferPool) CFRelease(_bufferPool);
    for (NSUInteger i = 0; i < _presetCount; ++i) {
        if (_formatDescs[i]) CFRelease(_formatDescs[i]);
    }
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
        props.activeFormatIndex = @(self.activeFormatIndex);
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
        NSNumber *pos = self.isRear ? @(1) : @(2);
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:pos
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyStreamPosition];
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamDeviceHasWideCamera]) {
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyStreamDeviceHasWideCamera];
    }
    return props;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError * _Nullable *)outError
{
    if (streamProperties.activeFormatIndex != nil) {
        NSInteger reqIdx = streamProperties.activeFormatIndex.integerValue;
        if (reqIdx < 0 || (NSUInteger)reqIdx >= _presetCount) {
            if (outError) {
                *outError = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL userInfo:nil];
            }
            return NO;
        }
        NSUInteger idx = (NSUInteger)reqIdx;
        [self.formatLock lock];
        if (idx != self.activeFormatIndex) {
            uint32_t nw = _presetWidths[idx];
            uint32_t nh = _presetHeights[idx];
            CVPixelBufferPoolRef newPool = [self createPoolForWidth:nw height:nh];
            if (newPool) {
                if (self.bufferPool) CFRelease(self.bufferPool);
                self.bufferPool = newPool;
                self.activeFormatIndex = idx;
                self.outWidth = nw;
                self.outHeight = nh;
                self.activeFormatDesc = _formatDescs[idx];
                camLog("ELDEN-CAM-EXT: [%s] activeFormatIndex -> %lu (%ux%u)",
                       self.sensorKey.UTF8String, (unsigned long)idx, nw, nh);
            }
        }
        [self.formatLock unlock];
    }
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

- (void)scheduleFocusDac:(uint16_t)dac
{
    atomic_store(&_pendingFocusDac, (int32_t)dac);
    uint32_t expected = 0u;
    if (!atomic_compare_exchange_strong(&_focusDispatched, &expected, 1u)) {
        return; // Coalesced into already-queued focus dispatch
    }
    __weak typeof(self) weakSelf = self;
    dispatch_async(camFocusQueue(), ^{
        for (;;) {
            EldenCamStreamSource *strong = weakSelf;
            if (!strong || !strong.streaming || !strong.isRear) break;
            int32_t pos = atomic_exchange(&strong->_pendingFocusDac, -1);
            if (pos < 0) break;
            char cmd[32];
            snprintf(cmd, sizeof(cmd), "focus:%d", pos);
            (void)camSysctlCtl(cmd);
        }
        EldenCamStreamSource *strong = weakSelf;
        if (strong) atomic_store(&strong->_focusDispatched, 0u);
    });
}

- (void)cancelStreamImmediate
{
    self.streaming = NO;
    atomic_fetch_add(&gGlobalStreamGen, 1ULL);
    atomic_fetch_add(&_streamGen, 1ULL);
}

- (BOOL)openKernelSensorLocked
{
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "open:%s", self.sensorKey.UTF8String);
    int rc = camSysctlCtl(cmd);
    if (rc != 0) {
        camLog("ELDEN-CAM-EXT: open:%s failed rc=%d", self.sensorKey.UTF8String, rc);
        return NO;
    }
    return YES;
}

- (void)runStreamLoopOnHwQueueWithGen:(uint64_t)myGen
{
    if (!self.streaming || atomic_load(&_streamGen) != myGen || atomic_load(&gGlobalStreamGen) != myGen) {
        return;
    }

    EldenCamStreamSource *prev = gActiveStream;
    if (prev && prev != self) {
        camLog("ELDEN-CAM-EXT: switching active sensor %s -> %s",
               prev.sensorKey.UTF8String, self.sensorKey.UTF8String);
        [prev cancelStreamImmediate];
        (void)camSysctlCtl("close");
        gActiveStream = nil;
    }

    camLog("ELDEN-CAM-EXT: startStream(%s) fmt=%lu (%ux%u flip180=%d)",
           self.sensorKey.UTF8String, (unsigned long)self.activeFormatIndex,
           self.outWidth, self.outHeight, self.flip180 ? 1 : 0);

    if (![self openKernelSensorLocked]) {
        usleep(100000);
        if (!self.streaming || atomic_load(&_streamGen) != myGen || ![self openKernelSensorLocked]) {
            self.streaming = NO;
            return;
        }
    }
    gActiveStream = self;
    self.lastSeq = 0u;
    self.lastPtsNs = 0ULL;
    self.sentFrames = 0ULL;
    self.cdafSkipFrames = 0u;
    elden_rgb10_isp_reset(&_ispState);
    if (self.isRear) {
        elden_cdaf_init(&_cdaf, ELDEN_CDAF_INIT_DAC);
    }

    const size_t rawCap = sizeof(EldenCamFrameHdr) +
                          (size_t)(self.isRear ? (ELDEN_CAM_REAR_OUT_W * ELDEN_CAM_REAR_OUT_H)
                                               : (ELDEN_CAM_FRONT_OUT_W * ELDEN_CAM_FRONT_OUT_H)) * 4u;
    uint8_t *rawBuf = (uint8_t *)malloc(rawCap);
    if (!rawBuf) {
        camLog("ELDEN-CAM-EXT: [%s] OOM allocating %zu B frame buffer", self.sensorKey.UTF8String, rawCap);
        (void)camSysctlCtl("close");
        if (gActiveStream == self) gActiveStream = nil;
        self.streaming = NO;
        return;
    }

    uint32_t emptyStreak = 0u;
    uint32_t reopenCount = 0u;

    // Wait-on-frame streaming loop: kernel wakes in <0.5 ms on new frame (max 40 ms wait),
    // eliminating 33 ms polling timer beat jitter while cleanly noticing stop/switch immediately.
    while (self.streaming && atomic_load(&_streamGen) == myGen &&
           atomic_load(&gGlobalStreamGen) == myGen && gActiveStream == self) {
        @autoreleasepool {
            uint32_t waitSeq = self.lastSeq;
            size_t sz = rawCap;
            int sysRc = sysctlbyname("kern.elden_cam_frame", rawBuf, &sz, &waitSeq, sizeof(waitSeq));
            if (!self.streaming || atomic_load(&_streamGen) != myGen) break;

            if (sysRc != 0) {
                emptyStreak++;
                if (emptyStreak >= 6u) {
                    // Check if kernel stopped (e.g., external snap: or idle timeout) and recover.
                    char stBuf[256];
                    if (camSysctlReadStatus(stBuf, sizeof(stBuf))) {
                        char wantSensor[32];
                        snprintf(wantSensor, sizeof(wantSensor), "sensor=%s", self.sensorKey.UTF8String);
                        if (strstr(stBuf, "state=idle") != NULL || strstr(stBuf, wantSensor) == NULL) {
                            if (reopenCount < 4u) {
                                reopenCount++;
                                camLog("ELDEN-CAM-EXT: [%s] kernel preempted/idle -> reopening (#%u)",
                                       self.sensorKey.UTF8String, reopenCount);
                                if ([self openKernelSensorLocked]) {
                                    self.lastSeq = 0u;
                                    emptyStreak = 0u;
                                    continue;
                                }
                            }
                            usleep(100000);
                        }
                    }
                    emptyStreak = 0u;
                }
                continue;
            }

            if (sz < sizeof(EldenCamFrameHdr)) continue;
            const EldenCamFrameHdr *hdr = (const EldenCamFrameHdr *)rawBuf;
            if (hdr->magic != ELDEN_CAM_FRAME_MAGIC || hdr->version != ELDEN_CAM_FRAME_VERSION) continue;
            if (hdr->sensor_id != self.sensorId) continue;
            if (hdr->width < 8u || hdr->height < 8u || sz < sizeof(EldenCamFrameHdr) + hdr->payload_bytes) continue;
            if (hdr->seq == self.lastSeq && self.sentFrames > 0ULL) continue;

            emptyStreak = 0u;
            reopenCount = 0u;

            // Snapshot active output format & pixel buffer pool atomically across format switches.
            [self.formatLock lock];
            uint32_t dstW = self.outWidth;
            uint32_t dstH = self.outHeight;
            CMFormatDescriptionRef fmtDesc = self.activeFormatDesc;
            if (fmtDesc) CFRetain(fmtDesc);
            CVPixelBufferRef pb = NULL;
            CVReturn cvRc = self.bufferPool
                ? CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, self.bufferPool, &pb)
                : kCVReturnError;
            [self.formatLock unlock];

            if (cvRc != kCVReturnSuccess || !pb || !fmtDesc) {
                if (pb) CVPixelBufferRelease(pb);
                if (fmtDesc) CFRelease(fmtDesc);
                continue;
            }

            CVBufferSetAttachments(pb, (__bridge CFDictionaryRef)self.pixelBufferAttachments,
                                   kCVAttachmentMode_ShouldPropagate);
            BOOL hasIOSurface = (CVPixelBufferGetIOSurface(pb) != NULL);

            CVPixelBufferLockBaseAddress(pb, 0);
            uint8_t *yBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
            uint8_t *uvBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
            size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            const uint32_t *pix = (const uint32_t *)(rawBuf + sizeof(EldenCamFrameHdr));
            EldenRgb10FrameMetrics metrics;
            memset(&metrics, 0, sizeof(metrics));
            if (yBase && uvBase) {
                (void)elden_rgb10_isp_to_nv12_neon(&_ispState, pix, hdr->width, hdr->height,
                                                   (uint16_t)hdr->black_level, self.flip180 ? true : false,
                                                   yBase, yStride, uvBase, uvStride,
                                                   dstW, dstH, self.isRear ? true : false, &metrics);
            }
            CVPixelBufferUnlockBaseAddress(pb, 0);

            // Rear CDAF hill-climb step (async focus:<dac> on camFocusQueue; 1-frame settle skip).
            if (self.isRear) {
                if (self.cdafSkipFrames > 0u) {
                    self.cdafSkipFrames--;
                } else {
                    uint16_t nextDac = ELDEN_CDAF_INIT_DAC;
                    if (elden_cdaf_step(&_cdaf, metrics.cdaf_sharpness, metrics.cdaf_roi_luma, &nextDac)) {
                        self.cdafSkipFrames = 1u;
                        [self scheduleFocusDac:nextDac];
                    }
                }
            }

            // Strictly monotonic CMClockGetHostTimeClock() (CLOCK_UPTIME_RAW) presentation timestamps
            // derived directly from kernel hdr->timestamp_ns.
            uint64_t nowNs = camNowNs();
            uint64_t ptsNs = hdr->timestamp_ns;
            if (ptsNs == 0ULL || ptsNs > nowNs + 50000000ULL ||
                (nowNs > ptsNs && (nowNs - ptsNs) > 500000000ULL)) {
                ptsNs = nowNs;
            }
            if (self.lastPtsNs > 0ULL && ptsNs <= self.lastPtsNs) {
                ptsNs = self.lastPtsNs + 1000000ULL;
            }
            self.lastPtsNs = ptsNs;

            CMSampleTimingInfo timing;
            timing.duration = self.activeFrameDuration;
            timing.presentationTimeStamp = CMTimeMake((int64_t)ptsNs, 1000000000);
            timing.decodeTimeStamp = kCMTimeInvalid;

            CMSampleBufferRef sbuf = NULL;
            OSStatus st = CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, NULL, NULL,
                                                             fmtDesc, &timing, &sbuf);
            CVPixelBufferRelease(pb);
            CFRelease(fmtDesc);
            if (st == noErr && sbuf) {
                CMIOExtensionStreamDiscontinuityFlags flags = (self.sentFrames == 0ULL)
                    ? CMIOExtensionStreamDiscontinuityFlagTime
                    : CMIOExtensionStreamDiscontinuityFlagNone;
                [self.stream sendSampleBuffer:sbuf
                                discontinuity:flags
                        hostTimeInNanoseconds:ptsNs];
                CFRelease(sbuf);
                self.lastSeq = hdr->seq;
                self.sentFrames++;
                if (self.sentFrames == 1ULL || (self.sentFrames % 60ULL) == 0ULL) {
                    camLog("ELDEN-CAM-EXT: [%s] sent frame #%llu (%ux%u seq=%u iosurf=%d mean=%u exp=%u gain=%u awb=%.2f/%.2f af=%u)",
                           self.sensorKey.UTF8String, self.sentFrames, dstW, dstH, hdr->seq,
                           hasIOSurface ? 1 : 0, hdr->bayer_mean, hdr->exp_lines, hdr->gain_code,
                           metrics.awb_gain_r, metrics.awb_gain_b,
                           self.isRear ? (unsigned)_cdaf.cur_dac : 0u);
                }
            }
        }
    }

    free(rawBuf);
    if (gActiveStream == self) {
        gActiveStream = nil;
        (void)camSysctlCtl("close");
    }
    camLog("ELDEN-CAM-EXT: stopStream(%s) sent=%llu", self.sensorKey.UTF8String, self.sentFrames);
}

- (BOOL)startStreamAndReturnError:(NSError * _Nullable *)outError
{
    (void)outError;
    // Non-blocking start: return immediately to cameracaptured XPC (avoids 5.5s IPC stalls / -11819)
    // while hardware open & wait-on-frame pump execute serially on camHwQueue.
    uint64_t myGen = atomic_fetch_add(&gGlobalStreamGen, 1ULL) + 1ULL;
    atomic_store(&_streamGen, myGen);
    self.streaming = YES;

    __weak typeof(self) weakSelf = self;
    dispatch_async(camHwQueue(), ^{
        [weakSelf runStreamLoopOnHwQueueWithGen:myGen];
    });
    return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError * _Nullable *)outError
{
    (void)outError;
    [self cancelStreamImmediate];
    // Queue a clean close barrier in case the stream loop hadn't started yet.
    __weak typeof(self) weakSelf = self;
    dispatch_async(camHwQueue(), ^{
        EldenCamStreamSource *strong = weakSelf;
        if (strong && gActiveStream == strong && !strong.streaming) {
            gActiveStream = nil;
            (void)camSysctlCtl("close");
        }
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
                    deviceID:(NSUUID *)did streamID:(NSUUID *)sid;
@end

@implementation EldenCamDeviceSource

- (instancetype)initWithName:(NSString *)name model:(NSString *)model sensor:(NSString *)sensor
                    deviceID:(NSUUID *)did streamID:(NSUUID *)sid
{
    self = [super init];
    if (!self) return nil;
    _deviceName = [name copy];
    _modelName = [model copy];
    _device = [CMIOExtensionDevice deviceWithLocalizedName:name
                                                  deviceID:did
                                            legacyDeviceID:did.UUIDString
                                                    source:self];
    _streamSource = [[EldenCamStreamSource alloc] initWithSensor:sensor
                                                        streamID:sid
                                                            name:[name stringByAppendingString:@" Video"]];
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
        const char *env = getenv("ELDEN_CAM_TRANSPORT");
        uint32_t tt = (env && strcmp(env, "bltn") == 0) ? 0x626c746eu : 0x75736220u;
        props.transportType = @(tt);
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice]) {
        // Both Rear and Front are eligible input devices (Rear stays default via addDevice: order).
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES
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
@property (nonatomic, strong) NSMutableSet<NSUUID *> *connectedClients;
@end

@implementation EldenCamProviderSource

- (instancetype)initWithClientQueue:(dispatch_queue_t)queue
{
    self = [super init];
    if (!self) return nil;
    _connectedClients = [NSMutableSet set];
    _provider = [CMIOExtensionProvider providerWithSource:self clientQueue:queue];

    NSUUID *rearDevId  = [[NSUUID alloc] initWithUUIDString:@"E1DE0001-322F-4C00-9A01-55354B4A4E53"];
    NSUUID *rearStrId  = [[NSUUID alloc] initWithUUIDString:@"E1DE0001-322F-4C00-9A02-55354B4A4E53"];
    NSUUID *frontDevId = [[NSUUID alloc] initWithUUIDString:@"E1DE0002-322F-4C00-9A01-474330384138"];
    NSUUID *frontStrId = [[NSUUID alloc] initWithUUIDString:@"E1DE0002-322F-4C00-9A02-474330384138"];

    _rearDevice = [[EldenCamDeviceSource alloc] initWithName:@"TB322FC Rear Camera (S5KJNS)"
                                                       model:@"Samsung S5KJNS 13MP"
                                                      sensor:@"rear"
                                                    deviceID:rearDevId
                                                    streamID:rearStrId];
    _frontDevice = [[EldenCamDeviceSource alloc] initWithName:@"TB322FC Front Camera (GC08A8)"
                                                        model:@"GalaxyCore GC08A8 8MP"
                                                       sensor:@"front"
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
    if (client.clientID) {
        [self.connectedClients addObject:client.clientID];
    }
    camLog("ELDEN-CAM-EXT: connectClient %s (clients=%lu)",
           client.clientID.UUIDString.UTF8String ?: "?",
           (unsigned long)self.connectedClients.count);
    return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client
{
    if (client.clientID) {
        [self.connectedClients removeObject:client.clientID];
    }
    camLog("ELDEN-CAM-EXT: disconnectClient %s (clients=%lu)",
           client.clientID.UUIDString.UTF8String ?: "?",
           (unsigned long)self.connectedClients.count);
    if (self.connectedClients.count == 0) {
        if (self.rearDevice.streamSource.streaming || self.frontDevice.streamSource.streaming) {
            camLog("ELDEN-CAM-EXT: last client disconnected -> auto-stopping orphaned stream");
            if (self.rearDevice.streamSource.streaming) {
                [self.rearDevice.streamSource stopStreamAndReturnError:nil];
            }
            if (self.frontDevice.streamSource.streaming) {
                [self.frontDevice.streamSource stopStreamAndReturnError:nil];
            }
        }
    }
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
        camLog("ELDEN-CAM-EXT: starting CMIOExtensionProvider (Rear S5KJNS + Front GC08A8, Phase C2 NEON ISP + CDAF)");
        dispatch_queue_t q = dispatch_queue_create("com.apple.cmio.eldencamassistant.client", DISPATCH_QUEUE_SERIAL);
        static EldenCamProviderSource *sSource = nil;
        sSource = [[EldenCamProviderSource alloc] initWithClientQueue:q];

        signal(SIGTERM, SIG_IGN);
        static dispatch_source_t sTermSrc = nil;
        sTermSrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, q);
        dispatch_source_set_event_handler(sTermSrc, ^{
            camLog("ELDEN-CAM-EXT: SIGTERM received -> stopping active streams");
            [sSource.rearDevice.streamSource cancelStreamImmediate];
            [sSource.frontDevice.streamSource cancelStreamImmediate];
            dispatch_sync(camHwQueue(), ^{
                (void)camSysctlCtl("close");
            });
            _exit(0);
        });
        dispatch_resume(sTermSrc);

        [CMIOExtensionProvider startServiceWithProvider:sSource.provider];
        camLog("ELDEN-CAM-EXT: startServiceWithProvider active, entering dispatch_main");
        dispatch_main();
    }
    return 0;
}

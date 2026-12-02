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
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurfaceRef.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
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
#import "EldenRgb10MetalIsp.h"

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
    CMIOExtensionStreamDiscontinuityFlagNone          = 0,
    CMIOExtensionStreamDiscontinuityFlagUnknown       = (1u << 0),
    CMIOExtensionStreamDiscontinuityFlagTime          = (1u << 1),
    CMIOExtensionStreamDiscontinuityFlagSampleDropped = (1u << 6),
};

// Tap-to-Focus Point of Interest stream property keys (string-backed: 24B156 CoreMediaIO.tbd
// does not export a FocusPointOfInterest extern symbol).
static CMIOExtensionProperty const kCMIOStreamPropertyFocusPointOfInterest = @"4cc_fpoi_glob_0000";
static CMIOExtensionProperty const kEldenStreamPropertyFocusPointOfInterest = @"CMIOExtensionPropertyStreamFocusPointOfInterest";
static CMIOExtensionProperty const kEldenStreamPropertyFocusRoi = @"4cc_eldr_glob_0000";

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
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamFlashSupported;
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamZoom;
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamAsyncStillCaptureEnabled;
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamAsyncStillCaptureConfigurations;
extern NSString *const kCMIOExtensionAsyncStillImageOptionsKey_CompressedFormat;
extern NSString *const kCMIOExtensionAsyncStillImageOptionsKey_HighResolutionCapture;
extern NSString *const kCMIOExtensionAsyncStillImageOptionsKey_MaxPhotoDimensionsWidth;
extern NSString *const kCMIOExtensionAsyncStillImageOptionsKey_MaxPhotoDimensionsHeight;
extern NSString *const kCMIOExtensionAsyncStillImageConfigurationsKey_MaxPhotoQualityPrioritization;

@interface CMIOExtensionClient : NSObject
@property (atomic, readonly) NSUUID *clientID;
@end

@interface CMIOExtensionPropertyAttributes : NSObject
+ (instancetype)readOnlyPropertyAttribute;
+ (instancetype)propertyAttributesWithMinValue:(nullable id)minValue
                                      maxValue:(nullable id)maxValue
                                   validValues:(nullable NSArray *)validValues
                                      readOnly:(BOOL)readOnly;
@end

@interface CMIOExtensionPropertyState : NSObject
+ (instancetype)propertyStateWithValue:(nullable id)value
                            attributes:(nullable CMIOExtensionPropertyAttributes *)attributes;
@property (atomic, readonly, nullable) id value;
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
@property (atomic, copy) NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *propertiesDictionary;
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

static uint64_t camTimeToNs(CMTime t)
{
    if (!CMTIME_IS_VALID(t) || t.value <= 0 || t.timescale <= 0) {
        return 33333333ULL;
    }
    return ((uint64_t)t.value * 1000000000ULL) / (uint64_t)t.timescale;
}

static BOOL camIsFocusPoiKey(CMIOExtensionProperty key)
{
    if (!key) return NO;
    if ([key isEqualToString:kCMIOStreamPropertyFocusPointOfInterest] ||
        [key isEqualToString:kEldenStreamPropertyFocusPointOfInterest] ||
        [key isEqualToString:kEldenStreamPropertyFocusRoi]) {
        return YES;
    }
    NSString *lc = key.lowercaseString;
    if ([lc containsString:@"fpoi"]) return YES;
    if ([lc containsString:@"focus"] &&
        ([lc containsString:@"point"] || [lc containsString:@"roi"] || [lc containsString:@"poi"])) {
        return YES;
    }
    return NO;
}

static BOOL camParseFocusPoiValue(id val, BOOL *isResetOut, float *xOut, float *yOut)
{
    if (isResetOut) *isResetOut = NO;
    if (xOut) *xOut = 0.5f;
    if (yOut) *yOut = 0.5f;

    if (val == nil || val == [NSNull null]) {
        if (isResetOut) *isResetOut = YES;
        return YES;
    }
    double x = -1.0, y = -1.0;
    BOOL parsed = NO;

    if ([val isKindOfClass:[NSDictionary class]]) {
        NSDictionary *d = (NSDictionary *)val;
        id vx = d[@"X"] ?: d[@"x"];
        id vy = d[@"Y"] ?: d[@"y"];
        if ([vx isKindOfClass:[NSNumber class]] && [vy isKindOfClass:[NSNumber class]]) {
            x = [(NSNumber *)vx doubleValue];
            y = [(NSNumber *)vy doubleValue];
            parsed = YES;
        } else if (d.count == 0) {
            if (isResetOut) *isResetOut = YES;
            return YES;
        }
    } else if ([val isKindOfClass:[NSArray class]]) {
        NSArray *arr = (NSArray *)val;
        if (arr.count >= 2 && [arr[0] isKindOfClass:[NSNumber class]] && [arr[1] isKindOfClass:[NSNumber class]]) {
            x = [(NSNumber *)arr[0] doubleValue];
            y = [(NSNumber *)arr[1] doubleValue];
            parsed = YES;
        } else if (arr.count == 0) {
            if (isResetOut) *isResetOut = YES;
            return YES;
        }
    } else if ([val isKindOfClass:[NSValue class]]) {
        NSValue *nv = (NSValue *)val;
        if (strcmp(nv.objCType, @encode(CGPoint)) == 0) {
            CGPoint pt = CGPointZero;
            [nv getValue:&pt];
            x = (double)pt.x;
            y = (double)pt.y;
            parsed = YES;
        }
    } else if ([val isKindOfClass:[NSData class]]) {
        NSData *data = (NSData *)val;
        if (data.length == sizeof(CGPoint)) {
            CGPoint pt = CGPointZero;
            [data getBytes:&pt length:sizeof(pt)];
            x = (double)pt.x;
            y = (double)pt.y;
            parsed = YES;
        } else if (data.length == 2u * sizeof(float)) {
            float xy[2] = {0.5f, 0.5f};
            [data getBytes:xy length:sizeof(xy)];
            x = (double)xy[0];
            y = (double)xy[1];
            parsed = YES;
        }
    } else if ([val isKindOfClass:[NSString class]]) {
        NSString *s = [[(NSString *)val stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] lowercaseString];
        if (s.length == 0 || [s isEqualToString:@"reset"] || [s isEqualToString:@"center"] || [s isEqualToString:@"default"]) {
            if (isResetOut) *isResetOut = YES;
            return YES;
        }
        double sx = 0.0, sy = 0.0;
        if (sscanf(s.UTF8String, "%lf,%lf", &sx, &sy) == 2 ||
            sscanf(s.UTF8String, "%lf %lf", &sx, &sy) == 2) {
            x = sx;
            y = sy;
            parsed = YES;
        }
    }

    if (!parsed) return NO;
    if (isnan(x) || isnan(y) || x < 0.0 || y < 0.0) {
        if (isResetOut) *isResetOut = YES;
        return YES;
    }
    if (x > 1.0) x = 1.0;
    if (y > 1.0) y = 1.0;
    if (xOut) *xOut = (float)x;
    if (yOut) *yOut = (float)y;
    return YES;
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

static dispatch_queue_t camStillQueue(void)
{
    static dispatch_queue_t q = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        q = dispatch_queue_create("com.apple.cmio.eldencamassistant.still", DISPATCH_QUEUE_SERIAL);
    });
    return q;
}

typedef void (^EldenCamStillCompletion)(CMSampleBufferRef _Nullable sampleBuffer, OSStatus status);

@interface EldenCamStillRequest : NSObject {
    _Atomic uint32_t _completed;
}
@property (nonatomic, assign) int64_t uniqueID;
@property (nonatomic, copy, nullable) NSDictionary<NSString *, id> *options;
@property (nonatomic, copy, nullable) EldenCamStillCompletion completionHandler;
- (instancetype)initWithUniqueID:(int64_t)uid
                         options:(nullable NSDictionary<NSString *, id> *)options
               completionHandler:(nullable EldenCamStillCompletion)handler;
- (BOOL)completeWithSampleBuffer:(nullable CMSampleBufferRef)sbuf status:(OSStatus)status;
@end

@implementation EldenCamStillRequest

- (instancetype)initWithUniqueID:(int64_t)uid
                         options:(nullable NSDictionary<NSString *, id> *)options
               completionHandler:(nullable EldenCamStillCompletion)handler
{
    self = [super init];
    if (!self) return nil;
    _uniqueID = uid;
    _options = [options copy];
    _completionHandler = [handler copy];
    atomic_store(&_completed, 0u);
    return self;
}

- (BOOL)completeWithSampleBuffer:(nullable CMSampleBufferRef)sbuf status:(OSStatus)status
{
    uint32_t expected = 0u;
    if (!atomic_compare_exchange_strong(&_completed, &expected, 1u)) {
        return NO;
    }
    EldenCamStillCompletion cb = self.completionHandler;
    self.completionHandler = nil;
    if (cb) {
        cb(sbuf, status);
    }
    return YES;
}

@end

@interface EldenCamStream : CMIOExtensionStream
@property (nonatomic, weak) EldenCamStreamSource *eldenSource;
- (void)captureAsyncStillImage:(int64_t)uniqueID
                       options:(nullable NSDictionary<NSString *, id> *)options
             completionHandler:(EldenCamStillCompletion)completionHandler;
@end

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
    EldenCdafV2State _cdaf;
    EldenCamFramePacer _framePacer;
    _Atomic uint64_t _streamGen;
    _Atomic int32_t _pendingFocusDac;
    _Atomic uint32_t _focusDispatched;
    _Atomic uint32_t _focusInFlight;
    _Atomic uint32_t _focusAckSeq;
    _Atomic uint32_t _latestFrameSeq;
    _Atomic uint32_t _zoomMilli;
    _Atomic uint32_t _pendingStillCount;
    _Atomic uint32_t _focusRoiGen;
    BOOL _focusRoiCustom;
    float _focusRoiX;
    float _focusRoiY;
    CMFormatDescriptionRef _formatDescs[4];
    uint32_t _presetWidths[4];
    uint32_t _presetHeights[4];
    NSUInteger _presetCount;
}
@property (nonatomic, copy) NSString *sensorKey; // "rear" or "front"
@property (nonatomic, assign) uint32_t sensorId;
@property (nonatomic, assign) BOOL isRear;
@property (nonatomic, assign) BOOL flip180;
@property (nonatomic, strong) EldenCamStream *stream;
@property (atomic, strong) NSArray<CMIOExtensionStreamFormat *> *formats;
@property (nonatomic, strong) NSDictionary *pixelBufferAttachments;
@property (nonatomic, strong) NSLock *formatLock;
@property (nonatomic, strong) NSLock *focusRoiLock;
@property (nonatomic, strong) NSLock *stillLock;
@property (nonatomic, strong) NSMutableArray<EldenCamStillRequest *> *pendingStillRequests;
@property (atomic, assign) BOOL asyncStillEnabled;
@property (atomic, copy) NSDictionary<NSString *, id> *asyncStillConfigurations;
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
- (instancetype)initWithSensor:(NSString *)sensorKey streamID:(NSUUID *)sid name:(NSString *)name;
- (void)cancelStreamImmediate;
- (void)enqueueStillCaptureWithUniqueID:(int64_t)uniqueID
                                options:(nullable NSDictionary<NSString *, id> *)options
                      completionHandler:(EldenCamStillCompletion)completionHandler;
@end

@implementation EldenCamStream

- (void)captureAsyncStillImage:(int64_t)uniqueID
                       options:(nullable NSDictionary<NSString *, id> *)options
             completionHandler:(EldenCamStillCompletion)completionHandler
{
    EldenCamStreamSource *src = self.eldenSource;
    if (!src) {
        if (completionHandler) {
            completionHandler(NULL, -12782);
        }
        return;
    }
    [src enqueueStillCaptureWithUniqueID:uniqueID options:options completionHandler:completionHandler];
}

@end

@implementation EldenCamStreamSource

- (CVPixelBufferPoolRef)createPoolForWidth:(uint32_t)w height:(uint32_t)h
{
    // 10-buffer pool absorbs simultaneous Camera preview + AVCaptureMovieFileOutput /
    // Iris H.264/HEVC encoder in-flight retention without CVPixelBuffer allocation stalls.
    NSDictionary *poolAttrs = @{
        (id)kCVPixelBufferPoolMinimumBufferCountKey: @10,
        (id)kCVPixelBufferPoolMaximumBufferAgeKey: @(1.0),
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
    _focusRoiLock = [[NSLock alloc] init];
    _stillLock = [[NSLock alloc] init];
    _pendingStillRequests = [NSMutableArray array];
    _asyncStillEnabled = YES;
    _asyncStillConfigurations = @{
        kCMIOExtensionAsyncStillImageConfigurationsKey_MaxPhotoQualityPrioritization: @(2),
    };
    _activeFrameDuration = CMTimeMake(1, 30);
    _activeMaxFrameDuration = CMTimeMake(1, 15);
    atomic_store(&_streamGen, 0ULL);
    atomic_store(&_pendingFocusDac, -1);
    atomic_store(&_focusDispatched, 0u);
    atomic_store(&_focusInFlight, 0u);
    atomic_store(&_focusAckSeq, 0u);
    atomic_store(&_latestFrameSeq, 0u);
    atomic_store(&_zoomMilli, 1000u);
    atomic_store(&_pendingStillCount, 0u);
    atomic_store(&_focusRoiGen, 0u);
    _focusRoiCustom = NO;
    _focusRoiX = 0.5f;
    _focusRoiY = 0.5f;

    elden_rgb10_isp_init(&_ispState, _sensorId);
    elden_cdaf_v2_init(&_cdaf, ELDEN_CDAF_INIT_DAC);
    elden_cam_pacer_init(&_framePacer, camTimeToNs(_activeFrameDuration));

    // DTS mounting orientation: Rear rotation=90 (0 deg landscape), Front rotation=270 (180 deg flip).
    _flip180 = _ispState.profile.default_flip180 ? YES : NO;
    const char *flipEnv = getenv(_isRear ? "ELDEN_CAM_REAR_FLIP" : "ELDEN_CAM_FRONT_FLIP");
    if (flipEnv && (flipEnv[0] == '0' || flipEnv[0] == '1')) {
        _flip180 = (flipEnv[0] == '1') ? YES : NO;
    }

    // Consistent BT.601 full-range ('420f' / JFIF) colorimetry across CMFormatDescription,
    // CVPixelBuffer, and IOSurface so CMPhoto encodes JPEG zero-copy via AppleJPEG and
    // WindowServer/metal2vulkan samples matching full-range BT.601 chroma.
    _pixelBufferAttachments = @{
        (__bridge NSString *)kCVImageBufferColorPrimariesKey: (__bridge NSString *)kCVImageBufferColorPrimaries_ITU_R_709_2,
        (__bridge NSString *)kCVImageBufferTransferFunctionKey: (__bridge NSString *)kCVImageBufferTransferFunction_ITU_R_709_2,
        (__bridge NSString *)kCVImageBufferYCbCrMatrixKey: (__bridge NSString *)kCVImageBufferYCbCrMatrix_ITU_R_601_4,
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

    _stream = [EldenCamStream streamWithLocalizedName:name
                                             streamID:sid
                                            direction:CMIOExtensionStreamDirectionSource
                                            clockType:CMIOExtensionStreamClockTypeHostTime
                                               source:self];
    _stream.eldenSource = self;
    return self;
}

- (void)dealloc
{
    [self failPendingStillRequests:-12782];
    elden_rgb10_isp_destroy(&_ispState);
    if (_bufferPool) CFRelease(_bufferPool);
    for (NSUInteger i = 0; i < _presetCount; ++i) {
        if (_formatDescs[i]) CFRelease(_formatDescs[i]);
    }
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    // Match stock 24B156 UVCAssistant by default: omit AsyncStillCaptureEnabled so CMCapture
    // captures stills directly from our live Metal GPU ISP NV12 IOSurface stream (avoiding
    // cmioefcs_handleCapturedStillImage -16802 and double JPEG compression). Opt-in via ELDEN_CAM_ASYNC_STILL=1.
    NSMutableSet<CMIOExtensionProperty> *props = [NSMutableSet setWithObjects:
        CMIOExtensionPropertyStreamActiveFormatIndex,
        CMIOExtensionPropertyStreamFrameDuration,
        CMIOExtensionPropertyStreamMaxFrameDuration,
        CMIOExtensionPropertyStreamLatency,
        CMIOExtensionPropertyStreamPosition,
        CMIOExtensionPropertyStreamDeviceHasWideCamera,
        CMIOExtensionPropertyStreamFlashSupported,
        CMIOExtensionPropertyStreamZoom,
        nil];
    if (self.isRear) {
        [props addObject:kCMIOStreamPropertyFocusPointOfInterest];
        [props addObject:kEldenStreamPropertyFocusPointOfInterest];
        [props addObject:kEldenStreamPropertyFocusRoi];
    }
    const char *asEnv = getenv("ELDEN_CAM_ASYNC_STILL");
    if (asEnv && asEnv[0] == '1') {
        [props addObject:CMIOExtensionPropertyStreamAsyncStillCaptureEnabled];
        [props addObject:CMIOExtensionPropertyStreamAsyncStillCaptureConfigurations];
    }
    return [props copy];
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
    if ([properties containsObject:CMIOExtensionPropertyStreamFlashSupported]) {
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@NO
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyStreamFlashSupported];
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamZoom]) {
        float z = (float)atomic_load(&_zoomMilli) / 1000.0f;
        CMIOExtensionPropertyAttributes *zAttrs =
            [CMIOExtensionPropertyAttributes propertyAttributesWithMinValue:@(1.0f)
                                                                   maxValue:@(5.0f)
                                                                validValues:nil
                                                                   readOnly:NO];
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(z)
                                                                        attributes:zAttrs]
                    forProperty:CMIOExtensionPropertyStreamZoom];
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamAsyncStillCaptureEnabled]) {
        CMIOExtensionPropertyAttributes *rwAttrs =
            [CMIOExtensionPropertyAttributes propertyAttributesWithMinValue:nil
                                                                   maxValue:nil
                                                                validValues:nil
                                                                   readOnly:NO];
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(self.asyncStillEnabled)
                                                                        attributes:rwAttrs]
                    forProperty:CMIOExtensionPropertyStreamAsyncStillCaptureEnabled];
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamAsyncStillCaptureConfigurations]) {
        CMIOExtensionPropertyAttributes *rwAttrs =
            [CMIOExtensionPropertyAttributes propertyAttributesWithMinValue:nil
                                                                   maxValue:nil
                                                                validValues:nil
                                                                   readOnly:NO];
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:(self.asyncStillConfigurations ?: @{})
                                                                        attributes:rwAttrs]
                    forProperty:CMIOExtensionPropertyStreamAsyncStillCaptureConfigurations];
    }
    if (self.isRear) {
        BOOL wantFpoi = [properties containsObject:kCMIOStreamPropertyFocusPointOfInterest];
        BOOL wantNamed = [properties containsObject:kEldenStreamPropertyFocusPointOfInterest];
        BOOL wantRoi = [properties containsObject:kEldenStreamPropertyFocusRoi];
        if (wantFpoi || wantNamed || wantRoi) {
            [self.focusRoiLock lock];
            float rx = _focusRoiCustom ? _focusRoiX : 0.5f;
            float ry = _focusRoiCustom ? _focusRoiY : 0.5f;
            [self.focusRoiLock unlock];
            NSDictionary *poiVal = @{ @"X": @(rx), @"Y": @(ry) };
            CMIOExtensionPropertyAttributes *rwAttrs =
                [CMIOExtensionPropertyAttributes propertyAttributesWithMinValue:nil
                                                                       maxValue:nil
                                                                    validValues:nil
                                                                       readOnly:NO];
            CMIOExtensionPropertyState *poiState =
                [CMIOExtensionPropertyState propertyStateWithValue:poiVal attributes:rwAttrs];
            if (wantFpoi)  [props setPropertyState:poiState forProperty:kCMIOStreamPropertyFocusPointOfInterest];
            if (wantNamed) [props setPropertyState:poiState forProperty:kEldenStreamPropertyFocusPointOfInterest];
            if (wantRoi)   [props setPropertyState:poiState forProperty:kEldenStreamPropertyFocusRoi];
        }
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
    NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *propDict = streamProperties.propertiesDictionary;
    CMIOExtensionPropertyState *zoomState = propDict[CMIOExtensionPropertyStreamZoom];
    if (zoomState != nil && [zoomState.value isKindOfClass:[NSNumber class]]) {
        double z = [(NSNumber *)zoomState.value doubleValue];
        if (!(z >= 1.0)) z = 1.0;
        if (z > 5.0) z = 5.0;
        uint32_t zm = (uint32_t)(z * 1000.0 + 0.5);
        uint32_t prevZm = atomic_exchange(&_zoomMilli, zm);
        if (prevZm != zm) {
            camLog("ELDEN-CAM-EXT: [%s] zoom -> %.2fx", self.sensorKey.UTF8String, (double)zm / 1000.0);
        }
    }
    CMIOExtensionPropertyState *stillEnState = propDict[CMIOExtensionPropertyStreamAsyncStillCaptureEnabled];
    if (stillEnState != nil && [stillEnState.value isKindOfClass:[NSNumber class]]) {
        self.asyncStillEnabled = [(NSNumber *)stillEnState.value boolValue];
        camLog("ELDEN-CAM-EXT: [%s] asyncStillCaptureEnabled -> %d",
               self.sensorKey.UTF8String, self.asyncStillEnabled ? 1 : 0);
    }
    CMIOExtensionPropertyState *stillCfgState = propDict[CMIOExtensionPropertyStreamAsyncStillCaptureConfigurations];
    if (stillCfgState != nil && [stillCfgState.value isKindOfClass:[NSDictionary class]]) {
        self.asyncStillConfigurations = [(NSDictionary *)stillCfgState.value copy];
        camLog("ELDEN-CAM-EXT: [%s] asyncStillCaptureConfigurations -> %s",
               self.sensorKey.UTF8String, self.asyncStillConfigurations.description.UTF8String ?: "{}");
    }
    // Handle Tap-to-Focus Point of Interest properties and log any other unrecognized properties.
    for (CMIOExtensionProperty key in propDict) {
        if ([key isEqualToString:CMIOExtensionPropertyStreamActiveFormatIndex] ||
            [key isEqualToString:CMIOExtensionPropertyStreamFrameDuration] ||
            [key isEqualToString:CMIOExtensionPropertyStreamMaxFrameDuration] ||
            [key isEqualToString:CMIOExtensionPropertyStreamZoom] ||
            [key isEqualToString:CMIOExtensionPropertyStreamAsyncStillCaptureEnabled] ||
            [key isEqualToString:CMIOExtensionPropertyStreamAsyncStillCaptureConfigurations]) {
            continue;
        }
        CMIOExtensionPropertyState *st = propDict[key];
        if (self.isRear && camIsFocusPoiKey(key)) {
            BOOL isReset = NO;
            float rx = 0.5f, ry = 0.5f;
            if (camParseFocusPoiValue(st.value, &isReset, &rx, &ry)) {
                [self.focusRoiLock lock];
                if (isReset) {
                    _focusRoiCustom = NO;
                    _focusRoiX = 0.5f;
                    _focusRoiY = 0.5f;
                } else {
                    _focusRoiCustom = YES;
                    _focusRoiX = rx;
                    _focusRoiY = ry;
                }
                uint32_t newGen = atomic_fetch_add(&_focusRoiGen, 1u) + 1u;
                [self.focusRoiLock unlock];
                camLog("ELDEN-CAM-EXT: [rear] focus POI (%s) -> %s (%.3f, %.3f) gen=%u",
                       key.UTF8String ?: "?", isReset ? "center-reset" : "roi",
                       isReset ? 0.5 : (double)rx, isReset ? 0.5 : (double)ry, newGen);
                continue;
            }
        }
        camLog("ELDEN-CAM-EXT: [%s] extra stream property %s = %s",
               self.sensorKey.UTF8String, key.UTF8String ?: "?",
               [st.value description].UTF8String ?: "(nil)");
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
    atomic_store(&_focusInFlight, 1u);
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
            int rc = camSysctlCtl(cmd);
            uint32_t ackSeq = atomic_load(&strong->_latestFrameSeq);
            atomic_store(&strong->_focusAckSeq, ackSeq);
            if (rc != 0) {
                camLog("ELDEN-CAM-EXT: [rear] focus:%d failed rc=%d", pos, rc);
            }
        }
        EldenCamStreamSource *strong = weakSelf;
        if (strong) {
            atomic_store(&strong->_focusInFlight, 0u);
            atomic_store(&strong->_focusDispatched, 0u);
            // Guard against a new DAC written right before _focusDispatched cleared.
            if (strong.streaming && strong.isRear && atomic_load(&strong->_pendingFocusDac) >= 0) {
                int32_t retryPos = atomic_exchange(&strong->_pendingFocusDac, -1);
                if (retryPos >= 0) {
                    [strong scheduleFocusDac:(uint16_t)retryPos];
                }
            }
        }
    });
}

static uint32_t camParseStillCodec(id fmtVal)
{
    if ([fmtVal isKindOfClass:[NSNumber class]]) {
        return [(NSNumber *)fmtVal unsignedIntValue];
    }
    if ([fmtVal isKindOfClass:[NSString class]]) {
        NSString *s = [(NSString *)fmtVal lowercaseString];
        if ([s isEqualToString:@"hvc1"] || [s isEqualToString:@"hevc"] ||
            [s isEqualToString:@"heic"] || [s isEqualToString:@"public.heic"] ||
            [s isEqualToString:@"hev1"]) {
            return (uint32_t)kCMVideoCodecType_HEVC;
        }
        if ([s isEqualToString:@"jpeg"] || [s isEqualToString:@"jpg"] ||
            [s isEqualToString:@"public.jpeg"] || [s isEqualToString:@"jfif"]) {
            return (uint32_t)kCMVideoCodecType_JPEG;
        }
        if (s.length == 4) {
            const char *c = s.UTF8String;
            if (c) {
                return ((uint32_t)(uint8_t)c[0] << 24) |
                       ((uint32_t)(uint8_t)c[1] << 16) |
                       ((uint32_t)(uint8_t)c[2] << 8)  |
                       ((uint32_t)(uint8_t)c[3]);
            }
        }
    }
    return 0u;
}

static NSString *camFormatStillOptions(NSDictionary<NSString *, id> *opts)
{
    if (!opts || opts.count == 0) return @"{}";
    NSMutableArray<NSString *> *parts = [NSMutableArray arrayWithCapacity:opts.count];
    NSArray<NSString *> *keys = [[opts allKeys] sortedArrayUsingSelector:@selector(compare:)];
    for (NSString *k in keys) {
        id v = opts[k];
        [parts addObject:[NSString stringWithFormat:@"%@=%@(%@)",
                          k, v ?: @"nil", NSStringFromClass([v class]) ?: @"?"]];
    }
    return [NSString stringWithFormat:@"{%@}", [parts componentsJoinedByString:@", "]];
}

static NSDictionary *camBuildStillImageProperties(uint32_t stillW, uint32_t stillH,
                                                  BOOL isRear, uint32_t expLines, uint32_t gainCode)
{
    NSDateFormatter *df = [[NSDateFormatter alloc] init];
    df.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    df.dateFormat = @"yyyy:MM:dd HH:mm:ss";
    NSString *dateStr = [df stringFromDate:[NSDate date]] ?: @"2026:01:01 00:00:00";

    // Approximate exposure time (10.8 us/line S5KJNS, 14.3 us/line GC08A8) & ISO for EXIF.
    double lineUs = isRear ? 10.8 : 14.3;
    double expSec = (expLines > 0u) ? ((double)expLines * lineUs * 1e-6) : (1.0 / 30.0);
    if (expSec < 1e-5) expSec = 1e-5;
    if (expSec > 1.0) expSec = 1.0;
    double gainUnit = isRear ? 32.0 : 1024.0;
    int isoVal = (gainCode > 0u) ? (int)(100.0 * ((double)gainCode / gainUnit) + 0.5) : 100;
    if (isoVal < 50) isoVal = 50;
    if (isoVal > 6400) isoVal = 6400;

    NSDictionary *exifDict = @{
        (__bridge NSString *)kCGImagePropertyExifDateTimeOriginal: dateStr,
        (__bridge NSString *)kCGImagePropertyExifDateTimeDigitized: dateStr,
        (__bridge NSString *)kCGImagePropertyExifPixelXDimension: @(stillW),
        (__bridge NSString *)kCGImagePropertyExifPixelYDimension: @(stillH),
        (__bridge NSString *)kCGImagePropertyExifColorSpace: @(1), // sRGB
        (__bridge NSString *)kCGImagePropertyExifWhiteBalance: @(0), // Auto
        (__bridge NSString *)kCGImagePropertyExifExposureTime: @(expSec),
        (__bridge NSString *)kCGImagePropertyExifISOSpeedRatings: @[ @(isoVal) ],
        (__bridge NSString *)kCGImagePropertyExifFocalLength: isRear ? @(3.5) : @(2.2),
        (__bridge NSString *)kCGImagePropertyExifFNumber: isRear ? @(2.0) : @(2.2),
        (__bridge NSString *)kCGImagePropertyExifLensMake: @"Lenovo",
        (__bridge NSString *)kCGImagePropertyExifLensModel: isRear ? @"S5KJNS Rear Camera" : @"GC08A8 Front Camera",
    };

    NSDictionary *tiffDict = @{
        (__bridge NSString *)kCGImagePropertyTIFFMake: @"Lenovo",
        (__bridge NSString *)kCGImagePropertyTIFFModel: @"Legion Y700 Gen 4 (TB322FC)",
        (__bridge NSString *)kCGImagePropertyTIFFSoftware: @"EldenCamAssistant",
        (__bridge NSString *)kCGImagePropertyTIFFDateTime: dateStr,
        (__bridge NSString *)kCGImagePropertyTIFFOrientation: @(1),
    };

    NSDictionary *jfifDict = @{
        (__bridge NSString *)kCGImagePropertyJFIFIsProgressive: @NO,
    };

    return @{
        (__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @(0.92),
        (__bridge NSString *)kCGImagePropertyOrientation: @(1),
        (__bridge NSString *)kCGImagePropertyExifDictionary: exifDict,
        (__bridge NSString *)kCGImagePropertyTIFFDictionary: tiffDict,
        (__bridge NSString *)kCGImagePropertyJFIFDictionary: jfifDict,
    };
}

static const char *camCdafPhaseName(enum EldenCdafV2Phase phase)
{
    switch (phase) {
        case EldenCdafV2WaitAe:      return "wait_ae";
        case EldenCdafV2CoarseSweep: return "coarse";
        case EldenCdafV2FineSweep:   return "fine";
        case EldenCdafV2Locked:      return "locked";
        default:                     return "?";
    }
}

static EldenRgb10MetalIsp *gMetalIsp = NULL;
static BOOL gMetalIspChecked = NO;
static BOOL gMetalIspDisabled = NO;

static EldenRgb10MetalIsp *camAcquireMetalIsp(void)
{
    if (gMetalIspDisabled) return NULL;
    if (!gMetalIspChecked) {
        gMetalIspChecked = YES;
        const char *env = getenv("ELDEN_CAM_ISP");
        if (env && strcmp(env, "neon") == 0) {
            gMetalIspDisabled = YES;
            camLog("ELDEN-CAM-EXT: Metal ISP disabled by ELDEN_CAM_ISP=neon -> using ARM64 NEON");
            return NULL;
        }
        char errBuf[256];
        memset(errBuf, 0, sizeof(errBuf));
        gMetalIsp = elden_rgb10_metal_isp_create(NULL, errBuf, sizeof(errBuf));
        if (gMetalIsp) {
            camLog("ELDEN-CAM-EXT: Metal GPU Compute ISP ready (device=%s, embedded metallib)",
                   elden_rgb10_metal_isp_device_name(gMetalIsp));
        } else {
            gMetalIspDisabled = YES;
            camLog("ELDEN-CAM-EXT: Metal GPU ISP unavailable (%s) -> automatic ARM64 NEON fallback",
                   errBuf[0] ? errBuf : "init failed");
        }
    }
    return gMetalIsp;
}

- (void)failPendingStillRequests:(OSStatus)status
{
    NSArray<EldenCamStillRequest *> *reqs = nil;
    [self.stillLock lock];
    if (self.pendingStillRequests.count > 0) {
        reqs = [self.pendingStillRequests copy];
        [self.pendingStillRequests removeAllObjects];
        atomic_store(&_pendingStillCount, 0u);
    }
    [self.stillLock unlock];
    for (EldenCamStillRequest *req in reqs) {
        [req completeWithSampleBuffer:NULL status:status];
    }
}

- (void)enqueueStillCaptureWithUniqueID:(int64_t)uniqueID
                                options:(nullable NSDictionary<NSString *, id> *)options
                      completionHandler:(EldenCamStillCompletion)completionHandler
{
    if (!completionHandler) return;
    camLog("ELDEN-CAM-EXT: [%s] still #%lld request opts=%s",
           self.sensorKey.UTF8String, (long long)uniqueID,
           camFormatStillOptions(options).UTF8String ?: "{}");
    if (!self.streaming || !self.asyncStillEnabled) {
        camLog("ELDEN-CAM-EXT: [%s] still #%lld rejected (streaming=%d enabled=%d)",
               self.sensorKey.UTF8String, (long long)uniqueID,
               self.streaming ? 1 : 0, self.asyncStillEnabled ? 1 : 0);
        completionHandler(NULL, -12782);
        return;
    }

    EldenCamStillRequest *req = [[EldenCamStillRequest alloc] initWithUniqueID:uniqueID
                                                                       options:options
                                                             completionHandler:completionHandler];
    [self.stillLock lock];
    [self.pendingStillRequests addObject:req];
    atomic_store(&_pendingStillCount, (uint32_t)self.pendingStillRequests.count);
    [self.stillLock unlock];

    // 2.0s watchdog ensures Camera.app shutter never hangs if stream stalls/closes mid-capture.
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2000ULL * NSEC_PER_MSEC)), camStillQueue(), ^{
        EldenCamStreamSource *strong = weakSelf;
        if (strong) {
            [strong.stillLock lock];
            [strong.pendingStillRequests removeObjectIdenticalTo:req];
            atomic_store(&strong->_pendingStillCount, (uint32_t)strong.pendingStillRequests.count);
            [strong.stillLock unlock];
        }
        if ([req completeWithSampleBuffer:NULL status:-12782]) {
            camLog("ELDEN-CAM-EXT: [%s] still #%lld timed out",
                   strong ? strong.sensorKey.UTF8String : "?", (long long)uniqueID);
        }
    });
}

- (void)dispatchStillBatch:(NSArray<EldenCamStillRequest *> *)reqs
              rawRgb10Copy:(uint32_t *)rawCopy
                      srcW:(uint32_t)srcW
                      srcH:(uint32_t)srcH
                blackLevel:(uint16_t)blackLevel
                  expLines:(uint32_t)expLines
                  gainCode:(uint32_t)gainCode
                  previewW:(uint32_t)previewW
                  previewH:(uint32_t)previewH
                     ptsNs:(uint64_t)ptsNs
                      awbR:(double)awbR
                      awbB:(double)awbB
                   awbInit:(bool)awbInit
               digitalTrim:(double)digitalTrim
                      zoom:(double)zoomFactor
                   flip180:(BOOL)flip180
{
    NSString *sensorKey = self.sensorKey;
    uint32_t sensorId = self.sensorId;
    BOOL isRear = self.isRear;
    NSDictionary *colorAttachments = [self.pixelBufferAttachments copy];
    CMTime frameDur = self.activeFrameDuration;
    dispatch_async(camStillQueue(), ^{
        @autoreleasepool {
            EldenRgb10IspState stillIsp;
            elden_rgb10_isp_init(&stillIsp, sensorId);
            stillIsp.awb_r = awbR;
            stillIsp.awb_b = awbB;
            stillIsp.awb_initialized = awbInit;
            stillIsp.digital_trim = digitalTrim;
            elden_rgb10_isp_set_zoom(&stillIsp, zoomFactor);

            const char *forcePreviewEnv = getenv("ELDEN_CAM_STILL_PREVIEW_RES");
            BOOL forcePreviewRes = (forcePreviewEnv && forcePreviewEnv[0] == '1');

            for (EldenCamStillRequest *req in reqs) {
                NSDictionary<NSString *, id> *opts = req.options;
                BOOL hiResOpt = YES;
                id hiResVal = opts[kCMIOExtensionAsyncStillImageOptionsKey_HighResolutionCapture];
                if ([hiResVal isKindOfClass:[NSNumber class]]) {
                    hiResOpt = [(NSNumber *)hiResVal boolValue];
                }

                id maxWVal = opts[kCMIOExtensionAsyncStillImageOptionsKey_MaxPhotoDimensionsWidth];
                id maxHVal = opts[kCMIOExtensionAsyncStillImageOptionsKey_MaxPhotoDimensionsHeight];
                uint32_t maxW = [maxWVal isKindOfClass:[NSNumber class]] ? [(NSNumber *)maxWVal unsignedIntValue] : 0u;
                uint32_t maxH = [maxHVal isKindOfClass:[NSNumber class]] ? [(NSNumber *)maxHVal unsignedIntValue] : 0u;

                // CMCapture's BWFigVideoCaptureDevice unconditionally passes HighResolutionCapture=@NO
                // for CMIO streams unless cmioHighResolutionPhotoEnabled is set. Deliver full aspect-
                // matched sensor resolution (2040x1530 / 1632x1224) clamped to MaxPhotoDimensions
                // whenever provided, instead of downgrading stills to preview resolution.
                uint32_t stillW = previewW;
                uint32_t stillH = previewH;
                if (!forcePreviewRes) {
                    if ((uint64_t)srcW * (uint64_t)previewH > (uint64_t)srcH * (uint64_t)previewW) {
                        stillH = srcH & ~15u;
                        stillW = (uint32_t)(((uint64_t)stillH * (uint64_t)previewW) / (uint64_t)previewH) & ~15u;
                    } else {
                        stillW = srcW & ~15u;
                        stillH = (uint32_t)(((uint64_t)stillW * (uint64_t)previewH) / (uint64_t)previewW) & ~15u;
                    }
                }
                if (stillW < 64u) stillW = 64u;
                if (stillH < 64u) stillH = 64u;

                if (maxW >= 64u && maxH >= 64u && (stillW > maxW || stillH > maxH)) {
                    if ((uint64_t)stillW * (uint64_t)maxH > (uint64_t)stillH * (uint64_t)maxW) {
                        stillH = (uint32_t)(((uint64_t)stillH * (uint64_t)maxW) / (uint64_t)stillW) & ~15u;
                        stillW = maxW & ~15u;
                    } else {
                        stillW = (uint32_t)(((uint64_t)stillW * (uint64_t)maxH) / (uint64_t)stillH) & ~15u;
                        stillH = maxH & ~15u;
                    }
                    if (stillW < 64u) stillW = 64u;
                    if (stillH < 64u) stillH = 64u;
                }

                size_t rgbaStride = (size_t)stillW * 4u;
                size_t rgbaBytes = rgbaStride * (size_t)stillH;
                uint8_t *rgba = (uint8_t *)malloc(rgbaBytes);
                BOOL delivered = NO;
                if (rgba &&
                    elden_rgb10_isp_to_rgba_neon(&stillIsp, rawCopy, srcW, srcH, blackLevel,
                                                 flip180 ? true : false, rgba, rgbaStride,
                                                 stillW, stillH) == 0) {
                    CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, rgba, rgbaBytes, NULL);
                    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                    CGImageRef cgImg = (prov && cs)
                        ? CGImageCreate(stillW, stillH, 8, 32, rgbaStride, cs,
                                        kCGBitmapByteOrderDefault | kCGImageAlphaNoneSkipLast,
                                        prov, NULL, false, kCGRenderingIntentDefault)
                        : NULL;
                    if (cgImg) {
                        id fmtVal = opts[kCMIOExtensionAsyncStillImageOptionsKey_CompressedFormat];
                        uint32_t reqCodec = camParseStillCodec(fmtVal);
                        NSDictionary *imgProps = camBuildStillImageProperties(
                            stillW, stillH, isRear, expLines, gainCode);

                        NSMutableData *encData = nil;
                        CMVideoCodecType outCodec = kCMVideoCodecType_JPEG;
                        if (reqCodec == (uint32_t)kCMVideoCodecType_HEVC) {
                            NSMutableData *heicData = [NSMutableData dataWithCapacity:rgbaBytes / 10u];
                            CGImageDestinationRef heicDst = CGImageDestinationCreateWithData(
                                (__bridge CFMutableDataRef)heicData, CFSTR("public.heic"), 1, NULL);
                            if (heicDst) {
                                CGImageDestinationAddImage(heicDst, cgImg, (__bridge CFDictionaryRef)imgProps);
                                if (CGImageDestinationFinalize(heicDst) && heicData.length > 0) {
                                    encData = heicData;
                                    outCodec = kCMVideoCodecType_HEVC;
                                }
                                CFRelease(heicDst);
                            }
                        }
                        if (!encData) {
                            NSMutableData *jpgData = [NSMutableData dataWithCapacity:rgbaBytes / 8u];
                            CGImageDestinationRef jpgDst = CGImageDestinationCreateWithData(
                                (__bridge CFMutableDataRef)jpgData, CFSTR("public.jpeg"), 1, NULL);
                            if (jpgDst) {
                                CGImageDestinationAddImage(jpgDst, cgImg, (__bridge CFDictionaryRef)imgProps);
                                if (CGImageDestinationFinalize(jpgDst) && jpgData.length > 0) {
                                    encData = jpgData;
                                    outCodec = kCMVideoCodecType_JPEG;
                                }
                                CFRelease(jpgDst);
                            }
                        }

                        if (encData.length > 0) {
                            CMBlockBufferRef blockBuf = NULL;
                            OSStatus bSt = CMBlockBufferCreateWithMemoryBlock(
                                kCFAllocatorDefault, NULL, encData.length, kCFAllocatorDefault, NULL,
                                0, encData.length, kCMBlockBufferAssureMemoryNowFlag, &blockBuf);
                            if (bSt == kCMBlockBufferNoErr && blockBuf) {
                                char *dstPtr = NULL;
                                size_t avail = 0;
                                bSt = CMBlockBufferGetDataPointer(blockBuf, 0, NULL, &avail, &dstPtr);
                                if (bSt == kCMBlockBufferNoErr && dstPtr && avail >= encData.length) {
                                    memcpy(dstPtr, encData.bytes, encData.length);
                                    CMVideoFormatDescriptionRef stillFmt = NULL;
                                    OSStatus fSt = CMVideoFormatDescriptionCreate(
                                        kCFAllocatorDefault, outCodec,
                                        (int32_t)stillW, (int32_t)stillH,
                                        (__bridge CFDictionaryRef)colorAttachments, &stillFmt);
                                    if (fSt == noErr && stillFmt) {
                                        CMSampleTimingInfo stTiming;
                                        stTiming.duration = CMTIME_IS_VALID(frameDur) ? frameDur : CMTimeMake(1, 30);
                                        stTiming.presentationTimeStamp = CMTimeMake((int64_t)ptsNs, 1000000000);
                                        stTiming.decodeTimeStamp = kCMTimeInvalid;
                                        size_t sampleSize = encData.length;
                                        CMSampleBufferRef stillSbuf = NULL;
                                        OSStatus sSt = CMSampleBufferCreate(
                                            kCFAllocatorDefault, blockBuf, true, NULL, NULL,
                                            stillFmt, 1, 1, &stTiming, 1, &sampleSize, &stillSbuf);
                                        CFRelease(stillFmt);
                                        if (sSt == noErr && stillSbuf) {
                                            CFArrayRef attArr = CMSampleBufferGetSampleAttachmentsArray(stillSbuf, true);
                                            if (attArr && CFArrayGetCount(attArr) > 0) {
                                                CFMutableDictionaryRef att = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attArr, 0);
                                                if (att) {
                                                    CFDictionarySetValue(att, kCMSampleAttachmentKey_DependsOnOthers, kCFBooleanFalse);
                                                    CFDictionarySetValue(att, kCMSampleAttachmentKey_NotSync, kCFBooleanFalse);
                                                }
                                            }
                                            if ([req completeWithSampleBuffer:stillSbuf status:noErr]) {
                                                camLog("ELDEN-CAM-EXT: [%s] still #%lld captured (%ux%u hiResOpt=%d max=%ux%u zoom=%.2fx %lu B codec=%s reqCodec=0x%08x)",
                                                       sensorKey.UTF8String, (long long)req.uniqueID,
                                                       stillW, stillH, hiResOpt ? 1 : 0, maxW, maxH,
                                                       zoomFactor, (unsigned long)encData.length,
                                                       (outCodec == kCMVideoCodecType_HEVC) ? "heic" : "jpeg",
                                                       reqCodec);
                                            }
                                            CFRelease(stillSbuf);
                                            delivered = YES;
                                        }
                                    }
                                }
                                CFRelease(blockBuf);
                            }
                        }
                        CGImageRelease(cgImg);
                    }
                    if (cs) CGColorSpaceRelease(cs);
                    if (prov) CGDataProviderRelease(prov);
                }
                free(rgba);
                if (!delivered) {
                    [req completeWithSampleBuffer:NULL status:-12782];
                }
            }

            elden_rgb10_isp_destroy(&stillIsp);
            free(rawCopy);
        }
    });
}

- (void)cancelStreamImmediate
{
    self.streaming = NO;
    atomic_fetch_add(&gGlobalStreamGen, 1ULL);
    atomic_fetch_add(&_streamGen, 1ULL);
    [self failPendingStillRequests:-12782];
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
    atomic_store(&_pendingFocusDac, -1);
    atomic_store(&_focusInFlight, 0u);
    atomic_store(&_focusAckSeq, 0u);
    atomic_store(&_latestFrameSeq, 0u);
    elden_rgb10_isp_reset(&_ispState);
    elden_cam_pacer_init(&_framePacer, camTimeToNs(self.activeFrameDuration));
    uint32_t appliedFocusRoiGen = 0u;
    if (self.isRear) {
        elden_cdaf_v2_init(&_cdaf, ELDEN_CDAF_INIT_DAC);
        [self.focusRoiLock lock];
        _focusRoiCustom = NO;
        _focusRoiX = 0.5f;
        _focusRoiY = 0.5f;
        appliedFocusRoiGen = atomic_load(&_focusRoiGen);
        [self.focusRoiLock unlock];
    }

    EldenRgb10MetalIsp *metalIsp = camAcquireMetalIsp();
    BOOL streamMetalDisabled = NO;
    uint32_t streamMetalFailStreak = 0u;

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
                int err = errno;
                if (err == EINTR) continue;
                // Kernel returns ETIMEDOUT (avoiding XNU userland_sysctl 8x EAGAIN retry stall);
                // treat both ETIMEDOUT and legacy EAGAIN as clean non-fatal frame wait timeouts.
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
                if (err != ETIMEDOUT && err != EAGAIN) {
                    usleep(15000);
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
            IOSurfaceRef pbSurf = CVPixelBufferGetIOSurface(pb);
            if (pbSurf) {
                IOSurfaceSetValue(pbSurf, CFSTR("IOSurfaceYCbCrMatrix"), kCVImageBufferYCbCrMatrix_ITU_R_601_4);
            }
            BOOL hasIOSurface = (pbSurf != NULL);

            atomic_store(&_latestFrameSeq, hdr->seq);
            const uint32_t *pix = (const uint32_t *)(rawBuf + sizeof(EldenCamFrameHdr));
            double curZoom = (double)atomic_load(&_zoomMilli) / 1000.0;
            elden_rgb10_isp_set_zoom(&_ispState, curZoom);
            EldenRgb10FrameMetrics metrics;
            memset(&metrics, 0, sizeof(metrics));
            BOOL usedMetal = NO;

            if (metalIsp && !streamMetalDisabled && hasIOSurface) {
                EldenRgb10MetalTuning tuning;
                tuning.denoise_strength = -1.0f;
                tuning.sharpen_strength = -1.0f;
                tuning.sharpen_coring   = -1.0f;
                tuning.denoise_sigma    = -1.0f;
                tuning.gain_code        = hdr->gain_code;
                int mRc = elden_rgb10_metal_isp_render_cvpb(metalIsp, &_ispState,
                                                            pix, hdr->width, hdr->height,
                                                            (uint16_t)hdr->black_level,
                                                            self.flip180 ? true : false,
                                                            pb, &tuning, &metrics);
                if (mRc == 0) {
                    usedMetal = YES;
                    streamMetalFailStreak = 0u;
                } else {
                    streamMetalFailStreak++;
                    if (streamMetalFailStreak == 1u) {
                        camLog("ELDEN-CAM-EXT: [%s] Metal ISP render failed rc=%d -> falling back to ARM64 NEON",
                               self.sensorKey.UTF8String, mRc);
                    }
                    if (streamMetalFailStreak >= 3u) {
                        streamMetalDisabled = YES;
                        camLog("ELDEN-CAM-EXT: [%s] Metal ISP paused for this stream after 3 errors -> ARM64 NEON",
                               self.sensorKey.UTF8String);
                    }
                }
            }

            if (!usedMetal) {
                CVPixelBufferLockBaseAddress(pb, 0);
                uint8_t *yBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
                uint8_t *uvBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
                size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                if (yBase && uvBase) {
                    (void)elden_rgb10_isp_to_nv12_neon(&_ispState, pix, hdr->width, hdr->height,
                                                       (uint16_t)hdr->black_level, self.flip180 ? true : false,
                                                       yBase, yStride, uvBase, uvStride,
                                                       dstW, dstH, false, &metrics);
                }
                CVPixelBufferUnlockBaseAddress(pb, 0);
            }

            // Rear CDAF V2: brightness-normalized configurable Tap-to-Focus ROI (default center 40%)
            // + AE-settle gate + 3-frame post-ack pipeline lag + bounded global coarse sweep + parabolic fine lock.
            if (self.isRear) {
                uint32_t curRoiGen = atomic_load(&_focusRoiGen);
                if (curRoiGen != appliedFocusRoiGen) {
                    [self.focusRoiLock lock];
                    BOOL roiCustom = _focusRoiCustom;
                    float rx = _focusRoiX;
                    float ry = _focusRoiY;
                    appliedFocusRoiGen = atomic_load(&_focusRoiGen);
                    [self.focusRoiLock unlock];
                    if (roiCustom) {
                        elden_cdaf_v2_set_focus_poi(&_cdaf, rx, ry);
                    } else {
                        elden_cdaf_v2_reset_focus_poi(&_cdaf);
                    }
                }

                EldenCdafRoiMetrics roiMetrics;
                memset(&roiMetrics, 0, sizeof(roiMetrics));
                CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                const uint8_t *yRead = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
                size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                if (yRead) {
                    elden_isp_cdaf_roi_metrics_ex(yRead, yStride, dstW, dstH,
                                                  hdr->gain_code, &_cdaf.focus_roi, &roiMetrics);
                }
                CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

                EldenCdafV2FrameCtx fctx;
                fctx.frame_seq = hdr->seq;
                fctx.bayer_mean = hdr->bayer_mean;
                fctx.exp_lines = hdr->exp_lines;
                fctx.gain_code = hdr->gain_code;
                fctx.focus_ack_seq = atomic_load(&_focusAckSeq);
                fctx.focus_in_flight = (atomic_load(&_focusInFlight) != 0u);

                uint16_t nextDac = ELDEN_CDAF_INIT_DAC;
                const char *afEvent = NULL;
                bool shouldMove = elden_cdaf_v2_step(&_cdaf, &roiMetrics, &fctx, &nextDac, &afEvent);
                if (afEvent) {
                    camLog("ELDEN-CAM-EXT: [rear] af event=%s phase=%s dac=%u roi=%s(%.2f,%.2f) score=%llu (coarsePeak=%llu min=%llu) luma=%u mean=%u exp=%u gain=%u",
                           afEvent, camCdafPhaseName(_cdaf.phase), (unsigned)_cdaf.cur_dac,
                           _cdaf.focus_roi.custom ? "tap" : "ctr",
                           (double)_cdaf.focus_roi.norm_x, (double)_cdaf.focus_roi.norm_y,
                           (unsigned long long)roiMetrics.norm_score,
                           (unsigned long long)_cdaf.coarse_peak_score,
                           (unsigned long long)_cdaf.coarse_min_score,
                           (unsigned)roiMetrics.roi_luma,
                           hdr->bayer_mean, hdr->exp_lines, hdr->gain_code);
                }
                if (shouldMove) {
                    [self scheduleFocusDac:nextDac];
                }
            }

            // Strictly monotonic CMClockGetHostTimeClock() (CLOCK_UPTIME_RAW) presentation timestamps
            // paced via EldenCamFramePacer for zero-drop continuous 720p30/1080p30 video recording.
            CMTime curFrameDur = self.activeFrameDuration;
            elden_cam_pacer_set_nominal_dur(&_framePacer, camTimeToNs(curFrameDur));
            EldenCamPacedTiming paced;
            elden_cam_pacer_step(&_framePacer, hdr->seq, hdr->timestamp_ns, camNowNs(), false, &paced);
            uint64_t ptsNs = paced.pts_ns;
            self.lastPtsNs = ptsNs;

            // Zero-idle-RAM async still capture: snapshot raw RGB10 frame ONLY when shutter pending.
            if (atomic_load(&_pendingStillCount) > 0u) {
                NSArray<EldenCamStillRequest *> *stillBatch = nil;
                [self.stillLock lock];
                if (self.pendingStillRequests.count > 0) {
                    stillBatch = [self.pendingStillRequests copy];
                    [self.pendingStillRequests removeAllObjects];
                    atomic_store(&_pendingStillCount, 0u);
                }
                [self.stillLock unlock];
                if (stillBatch.count > 0) {
                    size_t pixBytes = (size_t)hdr->width * (size_t)hdr->height * sizeof(uint32_t);
                    uint32_t *rawCopy = (uint32_t *)malloc(pixBytes);
                    if (rawCopy) {
                        memcpy(rawCopy, pix, pixBytes);
                        [self dispatchStillBatch:stillBatch
                                    rawRgb10Copy:rawCopy
                                            srcW:hdr->width
                                            srcH:hdr->height
                                      blackLevel:(uint16_t)hdr->black_level
                                        expLines:hdr->exp_lines
                                        gainCode:hdr->gain_code
                                        previewW:dstW
                                        previewH:dstH
                                           ptsNs:ptsNs
                                            awbR:_ispState.awb_r
                                            awbB:_ispState.awb_b
                                         awbInit:_ispState.awb_initialized
                                     digitalTrim:_ispState.digital_trim
                                            zoom:curZoom
                                         flip180:self.flip180];
                    } else {
                        for (EldenCamStillRequest *req in stillBatch) {
                            [req completeWithSampleBuffer:NULL status:-12782];
                        }
                    }
                }
            }

            CMSampleTimingInfo timing;
            timing.duration = curFrameDur;
            timing.presentationTimeStamp = CMTimeMake((int64_t)ptsNs, 1000000000);
            timing.decodeTimeStamp = kCMTimeInvalid;

            CMSampleBufferRef sbuf = NULL;
            OSStatus st = CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, NULL, NULL,
                                                             fmtDesc, &timing, &sbuf);
            CVPixelBufferRelease(pb);
            CFRelease(fmtDesc);
            if (st == noErr && sbuf) {
                CMIOExtensionStreamDiscontinuityFlags flags = CMIOExtensionStreamDiscontinuityFlagNone;
                if (paced.discontinuity_time) {
                    flags |= CMIOExtensionStreamDiscontinuityFlagTime;
                }
                if (paced.discontinuity_drop) {
                    flags |= CMIOExtensionStreamDiscontinuityFlagSampleDropped;
                }
                [self.stream sendSampleBuffer:sbuf
                                discontinuity:flags
                        hostTimeInNanoseconds:ptsNs];
                CFRelease(sbuf);
                self.lastSeq = hdr->seq;
                self.sentFrames++;
                if (self.sentFrames == 1ULL || (self.sentFrames % 60ULL) == 0ULL) {
                    EldenRgb10MetalStats mStats;
                    elden_rgb10_metal_isp_get_stats(metalIsp, &mStats);
                    camLog("ELDEN-CAM-EXT: [%s] sent frame #%llu (%ux%u seq=%u iosurf=%d backend=%s texHit=%llu/%llu gpuUs=%llu gaps=%llu/%llu mean=%u exp=%u gain=%u awb=%.2f/%.2f af=%u/%s)",
                           self.sensorKey.UTF8String, self.sentFrames, dstW, dstH, hdr->seq,
                           hasIOSurface ? 1 : 0, usedMetal ? "metal" : "neon",
                           (unsigned long long)mStats.tex_cache_hits,
                           (unsigned long long)(mStats.tex_cache_hits + mStats.tex_cache_misses),
                           (unsigned long long)mStats.last_gpu_us,
                           (unsigned long long)_framePacer.seq_gaps,
                           (unsigned long long)_framePacer.pts_clamps,
                           hdr->bayer_mean, hdr->exp_lines, hdr->gain_code,
                           metrics.awb_gain_r, metrics.awb_gain_b,
                           self.isRear ? (unsigned)_cdaf.cur_dac : 0u,
                           self.isRear ? camCdafPhaseName(_cdaf.phase) : "fixed");
                }
            }
        }
    }

    // Release cached IOSurface MTLTextures on stop so zero IOSurface RAM remains pinned idle.
    elden_rgb10_metal_isp_flush_cache(metalIsp);
    free(rawBuf);
    [self failPendingStillRequests:-12782];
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
        camLog("ELDEN-CAM-EXT: starting CMIOExtensionProvider (Rear S5KJNS + Front GC08A8, Phase C3 Metal GPU ISP + NEON fallback + CDAF V2 + HiRes EXIF Still + Zoom)");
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

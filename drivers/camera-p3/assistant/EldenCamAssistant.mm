/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* /usr/libexec/EldenCamAssistant — Zero-Patch CoreMediaIO CMIOExtensionProvider LaunchDaemon
 * for Lenovo Legion Y700 Gen 4 (TB322FC / elden / SM8750P) on iPadOS 27.2.1 (24B156).
 *
 * Modeled 1:1 on stock 24B156 /usr/libexec/UVCAssistant:
 *   - Subscribes to XPC event stream com.apple.cmio.registerassistantservice.system-extensions.matching
 *     published by /usr/libexec/cameracaptured.
 *   - Publishes TWO CMIOExtensionDevice objects under one CMIOExtensionProvider:
 *       1. "TB322FC Rear Camera (S5KJNS)"  — 3072x4080 (full) & 1080x1920 (preview) @ 30 fps NV12 (420f),
 *                                             rotated 90 deg CW + GT9764 VCM autofocus.
 *       2. "TB322FC Front Camera (GC08A8)" — 2448x3264 (full) & 1224x1632 (preview) @ 30 fps NV12 (420f),
 *                                             rotated 270 deg CW.
 *   - Zero-copy RAW10 read from EldenCameraUserClient 4-slot shared DMA ring ->
 *     Metal Compute ISP (automatic ARM64 NEON CPU fallback) -> IOSurface NV12 CVPixelBuffer ->
 *     CMSampleBuffer -> -[CMIOExtensionStream sendSampleBuffer:discontinuity:hostTimeInNanoseconds:].
 *   - Closed-loop Grey-World AWB + damped exposure-first AE feeding back into EldenCameraUserClient. */

#import "EldenCmioCompat.h"
#import "EldenCameraClient.h"
#import "EldenMetalIsp.h"
#include "EldenCameraAbi.h"
#include "EldenIsp.h"

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <os/log.h>
#include <signal.h>
#include <stdlib.h>

static os_log_t gLog;

/* Custom vendor property keys (optional focus / tap-to-focus ROI / test-pattern runtime control via CMIO properties). */
static CMIOExtensionProperty const kEldenPropFocusPosition       = @"4cc_eldf_glob_0000";
static CMIOExtensionProperty const kEldenPropTestPattern         = @"4cc_eldt_glob_0000";
static CMIOExtensionProperty const kCMIOStreamPropertyFocusPOI   = @"4cc_fpoi_glob_0000";
static CMIOExtensionProperty const kEldenPropFocusPOI            = @"CMIOExtensionPropertyStreamFocusPointOfInterest";

/* kIOAudioDeviceTransportTypeBuiltIn ('bltn' = 0x626c746e) / USB ('usb ' = 0x75736220).
 * Default to BuiltIn ('bltn'); configurable via ELDEN_CAM_TRANSPORT env var for Camera.app testing. */
static constexpr uint32_t kTransportBuiltIn = 0x626c746eu; /* 'bltn' */
static constexpr uint32_t kTransportUsb     = 0x75736220u; /* 'usb ' */

struct EldenStreamFormatEntry {
    uint32_t modeId;
    uint32_t rawWidth;
    uint32_t rawHeight;
    uint16_t rotationDeg;
    uint32_t outWidth;
    uint32_t outHeight;
    uint32_t fps;
};

static const EldenStreamFormatEntry kRearFormats[2] = {
    /* Preview default (index 0) for fast FaceTime/WebRTC 1080p streaming; full 12MP at index 1. */
    { ELDEN_CAM_MODE_S5KJNS_1920x1080, 1920u, 1080u, 90u, 1080u, 1920u, 30u },
    { ELDEN_CAM_MODE_S5KJNS_4080x3072, 4080u, 3072u, 90u, 3072u, 4080u, 30u },
};

static const EldenStreamFormatEntry kFrontFormats[2] = {
    { ELDEN_CAM_MODE_GC08A8_1632x1224, 1632u, 1224u, 270u, 1224u, 1632u, 30u },
    { ELDEN_CAM_MODE_GC08A8_3264x2448, 3264u, 2448u, 270u, 2448u, 3264u, 30u },
};

static CMIOExtensionStreamFormat *makeNv12Format(uint32_t w, uint32_t h, uint32_t fps)
{
    CMVideoFormatDescriptionRef fmtDesc = nullptr;
    NSDictionary *ext = @{
        (__bridge NSString *)kCVImageBufferColorPrimariesKey: (__bridge NSString *)kCVImageBufferColorPrimaries_ITU_R_709_2,
        (__bridge NSString *)kCVImageBufferTransferFunctionKey: (__bridge NSString *)kCVImageBufferTransferFunction_ITU_R_709_2,
        (__bridge NSString *)kCVImageBufferYCbCrMatrixKey: (__bridge NSString *)kCVImageBufferYCbCrMatrix_ITU_R_709_2,
    };
    OSStatus st = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault,
        kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
        static_cast<int32_t>(w),
        static_cast<int32_t>(h),
        (__bridge CFDictionaryRef)ext,
        &fmtDesc);
    if (st != noErr || !fmtDesc) return nil;

    const CMTime dur = CMTimeMake(1, static_cast<int32_t>(fps));
    NSDictionary *durDict = CFBridgingRelease(CMTimeCopyAsDictionary(dur, kCFAllocatorDefault));
    CMIOExtensionStreamFormat *fmt = [CMIOExtensionStreamFormat
        streamFormatWithFormatDescription:fmtDesc
                         maxFrameDuration:dur
                         minFrameDuration:dur
                      validFrameDurations:durDict ? @[durDict] : nil];
    CFRelease(fmtDesc);
    return fmt;
}

/* ==================== Stream Source ==================== */

@interface EldenCamStreamSource : NSObject <CMIOExtensionStreamSource>
@property(nonatomic, strong, readonly) CMIOExtensionStream *stream;
@property(nonatomic, readonly) uint32_t sensorId;
@property(nonatomic, readonly) BOOL streaming;

- (instancetype)initWithSensorId:(uint32_t)sensorId
                   localizedName:(NSString *)name
                        streamID:(NSUUID *)streamID
                          client:(EldenCameraClient *)client
                             isp:(EldenMetalIsp *)isp
                         ioQueue:(dispatch_queue_t)ioQueue;
- (void)forceStop;
- (BOOL)setFocusPosition:(uint32_t)pos error:(NSError * _Nullable *)outError;
- (BOOL)setTestPattern:(uint32_t)pattern error:(NSError * _Nullable *)outError;
@end

@implementation EldenCamStreamSource {
    EldenCameraClient *_client;
    EldenMetalIsp *_isp;
    dispatch_queue_t _ioQueue;
    dispatch_queue_t _captureQueue;
    NSArray<CMIOExtensionStreamFormat *> *_formats;
    const EldenStreamFormatEntry *_formatTable;
    NSUInteger _formatCount;
    NSUInteger _activeFormatIndex;
    CMTime _frameDuration;
    BOOL _streaming;
    BOOL _stopFlag;
    EldenCamSensorCaps _caps;
    EldenCamStreamInfo _streamInfo;
    EldenIspAwbState _awb;
    EldenIspAeState _ae;
    EldenCdafV2State _cdaf;
    EldenCamFramePacer _framePacer;
    NSLock *_focusRoiLock;
    BOOL _focusRoiCustom;
    float _focusRoiX;
    float _focusRoiY;
    uint32_t _focusRoiGen;
    uint32_t _appliedFocusRoiGen;
    uint32_t _focusAckSeq;
    uint32_t _frameCounter;
    uint32_t _lastFocusPos;
    uint32_t _lastTestPattern;
}

- (instancetype)initWithSensorId:(uint32_t)sensorId
                   localizedName:(NSString *)name
                        streamID:(NSUUID *)streamID
                          client:(EldenCameraClient *)client
                             isp:(EldenMetalIsp *)isp
                         ioQueue:(dispatch_queue_t)ioQueue
{
    self = [super init];
    if (!self) return nil;

    _sensorId = sensorId;
    _client = client;
    _isp = isp;
    _ioQueue = ioQueue;
    _captureQueue = dispatch_queue_create(
        sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS ? "com.apple.cmio.eldencam.rear" : "com.apple.cmio.eldencam.front",
        DISPATCH_QUEUE_SERIAL);

    _formatTable = (sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) ? kRearFormats : kFrontFormats;
    _formatCount = 2u;
    _activeFormatIndex = 0u;
    _frameDuration = CMTimeMake(1, 30);
    _lastFocusPos = (sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) ? 512u : 0u;

    NSMutableArray<CMIOExtensionStreamFormat *> *fmts = [NSMutableArray arrayWithCapacity:_formatCount];
    for (NSUInteger i = 0; i < _formatCount; ++i) {
        CMIOExtensionStreamFormat *f = makeNv12Format(_formatTable[i].outWidth,
                                                      _formatTable[i].outHeight,
                                                      _formatTable[i].fps);
        if (f) [fmts addObject:f];
    }
    _formats = [fmts copy];
    _focusRoiLock = [[NSLock alloc] init];
    _focusRoiCustom = NO;
    _focusRoiX = 0.5f;
    _focusRoiY = 0.5f;
    _focusRoiGen = 0u;
    _appliedFocusRoiGen = 0u;
    _focusAckSeq = 0u;
    elden_isp_awb_init(&_awb);
    elden_cdaf_v2_init(&_cdaf, ELDEN_CDAF_INIT_DAC);
    elden_cam_pacer_init(&_framePacer, 33333333ULL);

    _stream = [CMIOExtensionStream streamWithLocalizedName:name
                                                  streamID:streamID
                                                 direction:CMIOExtensionStreamDirectionSource
                                                 clockType:CMIOExtensionStreamClockTypeHostTime
                                                    source:self];
    return self;
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats
{
    return _formats;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    NSMutableSet<CMIOExtensionProperty> *s = [NSMutableSet setWithObjects:
        CMIOExtensionPropertyStreamActiveFormatIndex,
        CMIOExtensionPropertyStreamFrameDuration,
        CMIOExtensionPropertyStreamMaxFrameDuration,
        CMIOExtensionPropertyStreamLatency,
        nil];
    if (_sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) {
        [s addObject:kCMIOStreamPropertyFocusPOI];
        [s addObject:kEldenPropFocusPOI];
    }
    return [s copy];
}

- (nullable CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                    error:(NSError * _Nullable *)outError
{
    (void)outError;
    CMIOExtensionStreamProperties *props = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) {
        props.activeFormatIndex = @(_activeFormatIndex);
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) {
        NSDictionary *d = CFBridgingRelease(CMTimeCopyAsDictionary(_frameDuration, kCFAllocatorDefault));
        props.frameDuration = d;
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamMaxFrameDuration]) {
        NSDictionary *d = CFBridgingRelease(CMTimeCopyAsDictionary(_frameDuration, kCFAllocatorDefault));
        props.maxFrameDuration = d;
    }
    if ([properties containsObject:CMIOExtensionPropertyStreamLatency]) {
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(2)
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyStreamLatency];
    }
    if (_sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS &&
        ([properties containsObject:kCMIOStreamPropertyFocusPOI] || [properties containsObject:kEldenPropFocusPOI])) {
        [_focusRoiLock lock];
        float rx = _focusRoiCustom ? _focusRoiX : 0.5f;
        float ry = _focusRoiCustom ? _focusRoiY : 0.5f;
        [_focusRoiLock unlock];
        NSDictionary *val = @{ @"X": @(rx), @"Y": @(ry) };
        CMIOExtensionPropertyAttributes *rw = [CMIOExtensionPropertyAttributes propertyAttributesWithMinValue:nil
                                                                                                     maxValue:nil
                                                                                                  validValues:nil
                                                                                                     readOnly:NO];
        CMIOExtensionPropertyState *st = [CMIOExtensionPropertyState propertyStateWithValue:val attributes:rw];
        if ([properties containsObject:kCMIOStreamPropertyFocusPOI]) {
            [props setPropertyState:st forProperty:kCMIOStreamPropertyFocusPOI];
        }
        if ([properties containsObject:kEldenPropFocusPOI]) {
            [props setPropertyState:st forProperty:kEldenPropFocusPOI];
        }
    }
    return props;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError * _Nullable *)outError
{
    if (streamProperties.activeFormatIndex != nil) {
        NSUInteger idx = streamProperties.activeFormatIndex.unsignedIntegerValue;
        if (idx >= _formatCount) {
            if (outError) {
                *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:-50 userInfo:nil];
            }
            return NO;
        }
        _activeFormatIndex = idx;
    }
    if (streamProperties.frameDuration != nil) {
        CMTime t = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)streamProperties.frameDuration);
        if (CMTIME_IS_VALID(t) && t.value > 0 && t.timescale > 0) {
            _frameDuration = t;
        }
    }
    if (_sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) {
        NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *dict =
            [streamProperties valueForKey:@"propertiesDictionary"];
        CMIOExtensionPropertyState *poiState = dict[kCMIOStreamPropertyFocusPOI] ?: dict[kEldenPropFocusPOI];
        if (poiState) {
            id v = poiState.value;
            BOOL isReset = (v == nil || v == [NSNull null]);
            float rx = 0.5f, ry = 0.5f;
            if (!isReset && [v isKindOfClass:[NSDictionary class]]) {
                NSDictionary *d = (NSDictionary *)v;
                id vx = d[@"X"] ?: d[@"x"];
                id vy = d[@"Y"] ?: d[@"y"];
                if ([vx isKindOfClass:[NSNumber class]] && [vy isKindOfClass:[NSNumber class]]) {
                    rx = ((NSNumber *)vx).floatValue;
                    ry = ((NSNumber *)vy).floatValue;
                    if (rx < 0.0f || ry < 0.0f) isReset = YES;
                } else {
                    isReset = YES;
                }
            }
            [_focusRoiLock lock];
            _focusRoiCustom = !isReset;
            _focusRoiX = isReset ? 0.5f : rx;
            _focusRoiY = isReset ? 0.5f : ry;
            _focusRoiGen++;
            [_focusRoiLock unlock];
        }
    }
    return YES;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client
{
    (void)client;
    /* TCC camera authorization is enforced by cameracaptured / AVFoundation prior to delivery. */
    return YES;
}

- (BOOL)startStreamAndReturnError:(NSError * _Nullable *)outError
{
    if (_streaming) return YES;

    NSError *err = nil;
    if (!_client.connected && ![_client connectWithError:&err]) {
        os_log_error(gLog, "Sensor %u: kernel connect failed: %{public}@", _sensorId, err);
        if (outError) *outError = err;
        return NO;
    }
    if (![_client openSensor:_sensorId capsOut:&_caps error:&err]) {
        os_log_error(gLog, "Sensor %u: OPEN_SENSOR failed: %{public}@", _sensorId, err);
        if (outError) *outError = err;
        return NO;
    }

    const EldenStreamFormatEntry &fmt = _formatTable[_activeFormatIndex];
    EldenCamStreamStartReq req = {};
    req.sensor_id        = _sensorId;
    req.mode_id          = fmt.modeId;
    req.initial_exposure = _caps.exposure_default;
    req.initial_gain     = _caps.gain_default;
    req.initial_focus    = (_sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) ? _lastFocusPos : 0xffffffffu;

    if (![_client startStream:&req infoOut:&_streamInfo error:&err]) {
        os_log_error(gLog, "Sensor %u: START_STREAM(mode=%u) failed: %{public}@", _sensorId, fmt.modeId, err);
        [_client closeSensor:_sensorId];
        if (outError) *outError = err;
        return NO;
    }

    if (![_client mapRingWithError:&err]) {
        os_log_error(gLog, "Sensor %u: mapRing failed: %{public}@", _sensorId, err);
        [_client stopStream:_sensorId];
        [_client closeSensor:_sensorId];
        if (outError) *outError = err;
        return NO;
    }

    elden_isp_awb_init(&_awb);
    elden_isp_ae_init(&_ae,
                      _caps.exposure_min, _caps.exposure_max, _streamInfo.exposure_lines,
                      _caps.gain_min, _caps.gain_max, _streamInfo.analog_gain,
                      _caps.gain_unit_1x);
    elden_cdaf_v2_init(&_cdaf, static_cast<uint16_t>(_lastFocusPos ? _lastFocusPos : ELDEN_CDAF_INIT_DAC));
    const uint64_t nomDurNs = (_frameDuration.value > 0 && _frameDuration.timescale > 0)
        ? ((static_cast<uint64_t>(_frameDuration.value) * 1000000000ULL) / static_cast<uint64_t>(_frameDuration.timescale))
        : 33333333ULL;
    elden_cam_pacer_init(&_framePacer, nomDurNs);
    [_focusRoiLock lock];
    _focusRoiCustom = NO;
    _focusRoiX = 0.5f;
    _focusRoiY = 0.5f;
    _appliedFocusRoiGen = _focusRoiGen;
    [_focusRoiLock unlock];
    _focusAckSeq = 0u;
    _frameCounter = 0u;
    _stopFlag = NO;
    _streaming = YES;

    __weak EldenCamStreamSource *weakSelf = self;
    dispatch_semaphore_t frameSem = dispatch_semaphore_create(0);
    (void)[_client registerAsyncFrameNotifyForSensor:_sensorId
                                               queue:_ioQueue
                                               block:^(uint32_t sid, uint32_t slot, uint32_t seq, uint64_t sof) {
        (void)sid; (void)slot; (void)seq; (void)sof;
        dispatch_semaphore_signal(frameSem);
    } error:nil];

    dispatch_async(_captureQueue, ^{
        [weakSelf captureLoopWithSemaphore:frameSem];
    });

    os_log_info(gLog, "Sensor %u started: raw=%ux%u rot=%u -> out=%ux%u metal=%d",
                _sensorId, _streamInfo.width, _streamInfo.height, _streamInfo.rotation_deg,
                fmt.outWidth, fmt.outHeight, _isp.usingMetal ? 1 : 0);
    return YES;
}

- (void)captureLoopWithSemaphore:(dispatch_semaphore_t)frameSem
{
    while (!_stopFlag) {
        @autoreleasepool {
            EldenCamRingSlotMeta meta = {};
            NSError *err = nil;
            if (![_client dequeueFrameForSensor:_sensorId timeoutMs:50u metaOut:&meta error:&err]) {
                /* Wait briefly on kernel async notification port if ring is currently empty. */
                dispatch_semaphore_wait(frameSem, dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_MSEC));
                continue;
            }

            size_t slotLen = 0u;
            const uint8_t *raw = [_client slotBytesAtIndex:meta.slot_index lengthOut:&slotLen];
            CVPixelBufferRef pb = nullptr;
            EldenIspStats stats = {};

            if (raw && slotLen >= meta.bytes_used && !(meta.flags & ELDEN_CAM_FRAME_FLAG_ERROR)) {
                EldenIspConfig icfg = {};
                icfg.width           = meta.width;
                icfg.height          = meta.height;
                icfg.raw_stride      = meta.stride;
                icfg.bayer           = static_cast<enum EldenIspBayer>(meta.bayer_order);
                icfg.matrix          = EldenIspMatrixBt709Full;
                icfg.black_level_10b = static_cast<uint16_t>(meta.black_level_10b);
                icfg.rotation_deg    = static_cast<uint16_t>(meta.rotation_deg);
                icfg.awb_gain_r_q8   = _awb.gain_r_q8;
                icfg.awb_gain_g_q8   = _awb.gain_g_q8;
                icfg.awb_gain_b_q8   = _awb.gain_b_q8;
                icfg.apply_gamma     = true;

                pb = [_isp processRaw10Bytes:raw byteCount:slotLen config:&icfg statsOut:&stats error:nil];
            }

            /* Immediately return DMA slot to kernel VFE ping-pong ring before delivering sample buffer. */
            [_client requeueFrameForSensor:_sensorId slotIndex:meta.slot_index error:nil];

            if (!pb) continue;

            /* Run Grey-World AWB + AE feedback every 2 frames (absorbs sensor N+1/N+2 apply latency). */
            _frameCounter++;
            if ((_frameCounter & 1u) == 0u) {
                elden_isp_awb_update(&_awb, &stats);
                uint32_t nextExp = 0u, nextGain = 0u;
                if (elden_isp_ae_step(&_ae, &stats, &nextExp, &nextGain)) {
                    EldenCamExpGainReq aeReq = {};
                    aeReq.sensor_id        = _sensorId;
                    aeReq.exposure_lines   = nextExp;
                    aeReq.analog_gain_code = nextGain;
                    [_client setExposureGain:&aeReq respOut:nil error:nil];
                }
            }

            /* Rear Tap-to-Focus ROI + CDAF V2 step on NV12 Y plane. */
            if (_sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) {
                [_focusRoiLock lock];
                if (_focusRoiGen != _appliedFocusRoiGen) {
                    if (_focusRoiCustom) {
                        elden_cdaf_v2_set_focus_poi(&_cdaf, _focusRoiX, _focusRoiY);
                    } else {
                        elden_cdaf_v2_reset_focus_poi(&_cdaf);
                    }
                    _appliedFocusRoiGen = _focusRoiGen;
                }
                [_focusRoiLock unlock];

                EldenCdafRoiMetrics roiMetrics = {};
                CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                const uint8_t *yRead = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                const size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                if (yRead) {
                    elden_isp_cdaf_roi_metrics_ex(yRead, yStride,
                                                  static_cast<uint32_t>(CVPixelBufferGetWidth(pb)),
                                                  static_cast<uint32_t>(CVPixelBufferGetHeight(pb)),
                                                  meta.analog_gain, &_cdaf.focus_roi, &roiMetrics);
                }
                CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

                EldenCdafV2FrameCtx fctx = {};
                fctx.frame_seq = meta.sequence;
                fctx.exp_lines = meta.exposure_lines;
                fctx.gain_code = meta.analog_gain;
                fctx.focus_ack_seq = _focusAckSeq;
                fctx.focus_in_flight = false;
                uint16_t nextDac = static_cast<uint16_t>(_lastFocusPos);
                if (elden_cdaf_v2_step(&_cdaf, &roiMetrics, &fctx, &nextDac, nullptr)) {
                    uint32_t applied = nextDac;
                    if ([_client setFocusForSensor:_sensorId position:nextDac appliedOut:&applied error:nil]) {
                        _lastFocusPos = applied;
                        _focusAckSeq = meta.sequence;
                    }
                }
            }

            CMVideoFormatDescriptionRef fmtDesc = nullptr;
            if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fmtDesc) == noErr && fmtDesc) {
                EldenCamPacedTiming paced = {};
                elden_cam_pacer_step(&_framePacer, meta.sequence, meta.sof_host_ns,
                                     clock_gettime_nsec_np(CLOCK_UPTIME_RAW),
                                     (meta.flags & ELDEN_CAM_FRAME_FLAG_DROPPED_PRIOR) != 0u,
                                     &paced);
                const uint64_t hostNs = paced.pts_ns;
                CMSampleTimingInfo timing = {};
                timing.duration = _frameDuration;
                timing.presentationTimeStamp = CMTimeMake(static_cast<int64_t>(hostNs), 1000000000);
                timing.decodeTimeStamp = kCMTimeInvalid;

                CMSampleBufferRef sbuf = nullptr;
                if (CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, nullptr, nullptr,
                                                       fmtDesc, &timing, &sbuf) == noErr && sbuf) {
                    CMIOExtensionStreamDiscontinuityFlags disc = CMIOExtensionStreamDiscontinuityFlagNone;
                    if (paced.discontinuity_drop) {
                        disc |= CMIOExtensionStreamDiscontinuityFlagSampleDropped;
                    }
                    if (paced.discontinuity_time || (meta.flags & ELDEN_CAM_FRAME_FLAG_DISCONTINUITY)) {
                        disc |= CMIOExtensionStreamDiscontinuityFlagTime;
                    }
                    [_stream sendSampleBuffer:sbuf discontinuity:disc hostTimeInNanoseconds:hostNs];
                    CFRelease(sbuf);
                }
                CFRelease(fmtDesc);
            }
            CVPixelBufferRelease(pb);
        }
    }
}

- (BOOL)stopStreamAndReturnError:(NSError * _Nullable *)outError
{
    (void)outError;
    [self forceStop];
    return YES;
}

- (void)forceStop
{
    if (!_streaming) return;
    _stopFlag = YES;
    [_client unregisterAsyncFrameNotifyForSensor:_sensorId];
    [_client stopStream:_sensorId];
    /* Wait for capture thread to exit cleanly before closing sensor / unmapping. */
    dispatch_sync(_captureQueue, ^{});
    [_client closeSensor:_sensorId];
    _streaming = NO;
    os_log_info(gLog, "Sensor %u stopped cleanly", _sensorId);
}

- (BOOL)setFocusPosition:(uint32_t)pos error:(NSError * _Nullable *)outError
{
    if (_sensorId != ELDEN_CAM_SENSOR_REAR_S5KJNS) {
        if (outError) *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:-50 userInfo:nil];
        return NO;
    }
    uint32_t applied = pos;
    if (_streaming && ![_client setFocusForSensor:_sensorId position:pos appliedOut:&applied error:outError]) {
        return NO;
    }
    _lastFocusPos = applied;
    return YES;
}

- (BOOL)setTestPattern:(uint32_t)pattern error:(NSError * _Nullable *)outError
{
    if (_streaming && ![_client setTestPatternForSensor:_sensorId pattern:pattern error:outError]) {
        return NO;
    }
    _lastTestPattern = pattern;
    return YES;
}

@end

/* ==================== Device Source ==================== */

@interface EldenCamDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property(nonatomic, strong, readonly) CMIOExtensionDevice *device;
@property(nonatomic, strong, readonly) EldenCamStreamSource *streamSource;

- (instancetype)initWithSensorId:(uint32_t)sensorId
                   localizedName:(NSString *)name
                           model:(NSString *)model
                        deviceID:(NSUUID *)deviceID
                        streamID:(NSUUID *)streamID
                   transportType:(uint32_t)transportType
                          client:(EldenCameraClient *)client
                             isp:(EldenMetalIsp *)isp
                         ioQueue:(dispatch_queue_t)ioQueue;
@end

@implementation EldenCamDeviceSource {
    NSString *_model;
    uint32_t _transportType;
    uint32_t _sensorId;
}

- (instancetype)initWithSensorId:(uint32_t)sensorId
                   localizedName:(NSString *)name
                           model:(NSString *)model
                        deviceID:(NSUUID *)deviceID
                        streamID:(NSUUID *)streamID
                   transportType:(uint32_t)transportType
                          client:(EldenCameraClient *)client
                             isp:(EldenMetalIsp *)isp
                         ioQueue:(dispatch_queue_t)ioQueue
{
    self = [super init];
    if (!self) return nil;

    _sensorId = sensorId;
    _model = [model copy];
    _transportType = transportType;

    _device = [CMIOExtensionDevice deviceWithLocalizedName:name
                                                  deviceID:deviceID
                                            legacyDeviceID:deviceID.UUIDString
                                                    source:self];
    _streamSource = [[EldenCamStreamSource alloc] initWithSensorId:sensorId
                                                     localizedName:@"Video"
                                                          streamID:streamID
                                                            client:client
                                                               isp:isp
                                                           ioQueue:ioQueue];
    NSError *err = nil;
    if (![_device addStream:_streamSource.stream error:&err]) {
        os_log_error(gLog, "addStream failed for %{public}@: %{public}@", name, err);
        return nil;
    }
    return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    NSMutableSet<CMIOExtensionProperty> *s = [NSMutableSet setWithObjects:
        CMIOExtensionPropertyDeviceModel,
        CMIOExtensionPropertyDeviceIsSuspended,
        CMIOExtensionPropertyDeviceTransportType,
        CMIOExtensionPropertyDeviceCanBeDefaultInputDevice,
        kEldenPropTestPattern,
        nil];
    if (_sensorId == ELDEN_CAM_SENSOR_REAR_S5KJNS) {
        [s addObject:kEldenPropFocusPosition];
    }
    return [s copy];
}

- (nullable CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                    error:(NSError * _Nullable *)outError
{
    (void)outError;
    CMIOExtensionDeviceProperties *props = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) {
        props.model = _model;
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceIsSuspended]) {
        props.suspended = @NO;
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) {
        props.transportType = @(_transportType);
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice]) {
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice];
    }
    return props;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError * _Nullable *)outError
{
    /* Allow runtime GT9764 lens focus & S5KJNS test-pattern control via custom device properties. */
    NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *dict =
        [deviceProperties valueForKey:@"propertiesDictionary"];
    CMIOExtensionPropertyState *focusState = dict[kEldenPropFocusPosition];
    if (focusState && [focusState.value isKindOfClass:[NSNumber class]]) {
        if (![_streamSource setFocusPosition:((NSNumber *)focusState.value).unsignedIntValue error:outError]) {
            return NO;
        }
    }
    CMIOExtensionPropertyState *tpState = dict[kEldenPropTestPattern];
    if (tpState && [tpState.value isKindOfClass:[NSNumber class]]) {
        if (![_streamSource setTestPattern:((NSNumber *)tpState.value).unsignedIntValue error:outError]) {
            return NO;
        }
    }
    return YES;
}

@end

/* ==================== Provider Source ==================== */

@interface EldenCamProviderSource : NSObject <CMIOExtensionProviderSource>
@property(nonatomic, strong, readonly) CMIOExtensionProvider *provider;
- (instancetype)initWithClientQueue:(dispatch_queue_t)clientQueue;
- (void)shutdownAll;
@end

@implementation EldenCamProviderSource {
    EldenCameraClient *_client;
    EldenMetalIsp *_isp;
    dispatch_queue_t _ioQueue;
    EldenCamDeviceSource *_rearDevice;
    EldenCamDeviceSource *_frontDevice;
}

- (instancetype)initWithClientQueue:(dispatch_queue_t)clientQueue
{
    self = [super init];
    if (!self) return nil;

    _ioQueue = dispatch_queue_create("com.apple.cmio.eldencam.iokit", DISPATCH_QUEUE_SERIAL);
    _client = [[EldenCameraClient alloc] init];
    _isp = [[EldenMetalIsp alloc] initWithMetalLibraryPath:@"/usr/libexec/EldenIspKernels.metallib"
                                           metalSourcePath:@"/usr/libexec/EldenIspKernels.metal"
                                               preferMetal:YES];

    uint32_t transport = kTransportBuiltIn;
    const char *envTr = getenv("ELDEN_CAM_TRANSPORT");
    if (envTr && strcmp(envTr, "usb") == 0) transport = kTransportUsb;

    _provider = [CMIOExtensionProvider providerWithSource:self clientQueue:clientQueue];

    NSUUID *rearDevId  = [[NSUUID alloc] initWithUUIDString:@"E1D34C01-55A5-4B01-8F00-000000000001"];
    NSUUID *rearStrId  = [[NSUUID alloc] initWithUUIDString:@"E1D34C01-55A5-4B01-8F00-000000000101"];
    NSUUID *frontDevId = [[NSUUID alloc] initWithUUIDString:@"E1D34C02-08A8-4B02-8F00-000000000002"];
    NSUUID *frontStrId = [[NSUUID alloc] initWithUUIDString:@"E1D34C02-08A8-4B02-8F00-000000000202"];

    _rearDevice = [[EldenCamDeviceSource alloc] initWithSensorId:ELDEN_CAM_SENSOR_REAR_S5KJNS
                                                   localizedName:@"TB322FC Rear Camera (S5KJNS)"
                                                           model:@"Samsung S5KJNS 50MP + GT9764 AF"
                                                        deviceID:rearDevId
                                                        streamID:rearStrId
                                                   transportType:transport
                                                          client:_client
                                                             isp:_isp
                                                         ioQueue:_ioQueue];

    _frontDevice = [[EldenCamDeviceSource alloc] initWithSensorId:ELDEN_CAM_SENSOR_FRONT_GC08A8
                                                    localizedName:@"TB322FC Front Camera (GC08A8)"
                                                            model:@"GalaxyCore GC08A8 8MP"
                                                         deviceID:frontDevId
                                                         streamID:frontStrId
                                                    transportType:transport
                                                           client:_client
                                                              isp:_isp
                                                          ioQueue:_ioQueue];

    NSError *err = nil;
    if (_rearDevice && ![_provider addDevice:_rearDevice.device error:&err]) {
        os_log_error(gLog, "addDevice(rear) failed: %{public}@", err);
    }
    if (_frontDevice && ![_provider addDevice:_frontDevice.device error:&err]) {
        os_log_error(gLog, "addDevice(front) failed: %{public}@", err);
    }
    return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError * _Nullable *)outError
{
    (void)outError;
    os_log_info(gLog, "CMIO client connected pid=%d id=%{public}@", client.pid, client.clientID.UUIDString);
    return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client
{
    os_log_info(gLog, "CMIO client disconnected pid=%d", client.pid);
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:
        CMIOExtensionPropertyProviderName,
        CMIOExtensionPropertyProviderManufacturer,
        nil];
}

- (nullable CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                                        error:(NSError * _Nullable *)outError
{
    (void)outError;
    CMIOExtensionProviderProperties *props = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyProviderName]) {
        props.name = @"TB322FC Dual Camera Provider";
    }
    if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) {
        props.manufacturer = @"Elden SM8750 Camera Subsystem";
    }
    return props;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError * _Nullable *)outError
{
    (void)providerProperties;
    (void)outError;
    return YES;
}

- (void)shutdownAll
{
    [_rearDevice.streamSource forceStop];
    [_frontDevice.streamSource forceStop];
    [_client disconnect];
}

@end

int main(int argc, const char *argv[])
{
    (void)argc; (void)argv;
    @autoreleasepool {
        gLog = os_log_create("com.apple.cmio.eldencamassistant", "daemon");
        [CMIOExtensionProvider ignoreSIGTERM];

        dispatch_queue_t clientQueue = dispatch_queue_create("com.apple.cmio.eldencam.client", DISPATCH_QUEUE_SERIAL);
        EldenCamProviderSource *source = [[EldenCamProviderSource alloc] initWithClientQueue:clientQueue];
        if (!source) {
            os_log_error(gLog, "Failed to initialize EldenCamProviderSource");
            return 1;
        }

        signal(SIGTERM, SIG_IGN);
        dispatch_source_t sigTerm = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, clientQueue);
        dispatch_source_set_event_handler(sigTerm, ^{
            os_log_info(gLog, "Received SIGTERM: stopping camera streams cleanly");
            [source shutdownAll];
            [CMIOExtensionProvider stopServiceWithProvider:source.provider];
            exit(0);
        });
        dispatch_resume(sigTerm);

        os_log_info(gLog, "Starting EldenCamAssistant CMIOExtensionProvider service");
        [CMIOExtensionProvider startServiceWithProvider:source.provider];
        CFRunLoopRun();
    }
    return 0;
}

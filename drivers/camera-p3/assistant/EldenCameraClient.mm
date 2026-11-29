/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Userspace IOKit client wrapping EldenCameraService / EldenCameraUserClient. */

#import "EldenCameraClient.h"
#import "EldenCmioCompat.h"
#include <string.h>

static NSError *makeIokitError(const char *op, kern_return_t kr)
{
    return [NSError errorWithDomain:@"EldenCameraClient"
                               code:kr
                           userInfo:@{
                               NSLocalizedDescriptionKey: [NSString stringWithFormat:@"%s failed (kr=0x%x)", op, kr],
                           }];
}

struct EldenNotifyBox {
    __unsafe_unretained EldenCameraClient *client;
    uint32_t sensorId;
};

@implementation EldenCameraClient {
    io_connect_t _connect;
    IONotificationPortRef _notifyPort;
    mach_vm_address_t _hdrAddr;
    mach_vm_size_t _hdrSize;
    mach_vm_address_t _slotAddr[ELDEN_CAM_RING_SLOTS];
    mach_vm_size_t _slotSize[ELDEN_CAM_RING_SLOTS];
    BOOL _ringMapped;
    EldenCameraFrameNotifyBlock _notifyBlocks[ELDEN_CAM_MAX_SENSORS];
    EldenNotifyBox _notifyBoxes[ELDEN_CAM_MAX_SENSORS];
}

- (instancetype)init
{
    self = [super init];
    if (self) {
        _connect = MACH_PORT_NULL;
        _notifyPort = nullptr;
        for (uint32_t i = 0u; i < ELDEN_CAM_MAX_SENSORS; ++i) {
            _notifyBoxes[i].client = self;
            _notifyBoxes[i].sensorId = i;
        }
    }
    return self;
}

- (void)dealloc
{
    [self disconnect];
}

- (BOOL)connected
{
    return (_connect != MACH_PORT_NULL);
}

- (BOOL)connectWithError:(NSError * _Nullable *)outError
{
    if (_connect != MACH_PORT_NULL) return YES;

    CFMutableDictionaryRef match = IOServiceMatching(ELDEN_CAM_SERVICE_CLASS_NAME);
    if (!match) {
        if (outError) *outError = makeIokitError("IOServiceMatching", KERN_FAILURE);
        return NO;
    }
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (svc == MACH_PORT_NULL) {
        if (outError) *outError = makeIokitError("IOServiceGetMatchingService", kIOReturnNotFound);
        return NO;
    }

    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0u, &_connect);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || _connect == MACH_PORT_NULL) {
        _connect = MACH_PORT_NULL;
        if (outError) *outError = makeIokitError("IOServiceOpen", kr);
        return NO;
    }
    return YES;
}

- (void)disconnect
{
    for (uint32_t i = 0u; i < ELDEN_CAM_MAX_SENSORS; ++i) {
        [self unregisterAsyncFrameNotifyForSensor:i];
    }
    [self unmapRing];
    if (_notifyPort) {
        IONotificationPortDestroy(_notifyPort);
        _notifyPort = nullptr;
    }
    if (_connect != MACH_PORT_NULL) {
        IOServiceClose(_connect);
        _connect = MACH_PORT_NULL;
    }
}

- (BOOL)openSensor:(uint32_t)sensorId
           capsOut:(EldenCamSensorCaps *)capsOut
             error:(NSError * _Nullable *)outError
{
    if (!_connect || !capsOut) {
        if (outError) *outError = makeIokitError("openSensor", kIOReturnNotOpen);
        return NO;
    }
    uint64_t inScalar[1] = { sensorId };
    size_t outSz = sizeof(*capsOut);
    kern_return_t kr = IOConnectCallMethod(_connect, ELDEN_CAM_UC_OPEN_SENSOR,
                                           inScalar, 1u, nullptr, 0u,
                                           nullptr, nullptr, capsOut, &outSz);
    if (kr != KERN_SUCCESS || outSz != sizeof(*capsOut)) {
        if (outError) *outError = makeIokitError("OPEN_SENSOR", kr);
        return NO;
    }
    return YES;
}

- (void)closeSensor:(uint32_t)sensorId
{
    if (!_connect) return;
    [self unregisterAsyncFrameNotifyForSensor:sensorId];
    uint64_t inScalar[1] = { sensorId };
    (void)IOConnectCallMethod(_connect, ELDEN_CAM_UC_CLOSE_SENSOR,
                              inScalar, 1u, nullptr, 0u,
                              nullptr, nullptr, nullptr, nullptr);
}

- (BOOL)startStream:(const EldenCamStreamStartReq *)req
            infoOut:(EldenCamStreamInfo *)infoOut
              error:(NSError * _Nullable *)outError
{
    if (!_connect || !req || !infoOut) {
        if (outError) *outError = makeIokitError("startStream", kIOReturnBadArgument);
        return NO;
    }
    size_t outSz = sizeof(*infoOut);
    kern_return_t kr = IOConnectCallMethod(_connect, ELDEN_CAM_UC_START_STREAM,
                                           nullptr, 0u, req, sizeof(*req),
                                           nullptr, nullptr, infoOut, &outSz);
    if (kr != KERN_SUCCESS || outSz != sizeof(*infoOut)) {
        if (outError) *outError = makeIokitError("START_STREAM", kr);
        return NO;
    }
    return YES;
}

- (void)stopStream:(uint32_t)sensorId
{
    if (!_connect) return;
    [self unmapRing];
    uint64_t inScalar[1] = { sensorId };
    (void)IOConnectCallMethod(_connect, ELDEN_CAM_UC_STOP_STREAM,
                              inScalar, 1u, nullptr, 0u,
                              nullptr, nullptr, nullptr, nullptr);
}

- (BOOL)mapRingWithError:(NSError * _Nullable *)outError
{
    if (!_connect) {
        if (outError) *outError = makeIokitError("mapRing", kIOReturnNotOpen);
        return NO;
    }
    [self unmapRing];

    kern_return_t kr = IOConnectMapMemory64(_connect, ELDEN_CAM_MEM_RING_HEADER,
                                            mach_task_self(), &_hdrAddr, &_hdrSize,
                                            kIOMapAnywhere | kIOMapReadOnly);
    if (kr != KERN_SUCCESS || !_hdrAddr || _hdrSize < sizeof(EldenCamSharedRingHeader)) {
        if (outError) *outError = makeIokitError("IOConnectMapMemory64(hdr)", kr);
        [self unmapRing];
        return NO;
    }

    for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
        kr = IOConnectMapMemory64(_connect, ELDEN_CAM_MEM_SLOT(i),
                                  mach_task_self(), &_slotAddr[i], &_slotSize[i],
                                  kIOMapAnywhere | kIOMapReadOnly);
        if (kr != KERN_SUCCESS || !_slotAddr[i] || _slotSize[i] == 0u) {
            if (outError) *outError = makeIokitError("IOConnectMapMemory64(slot)", kr);
            [self unmapRing];
            return NO;
        }
    }
    _ringMapped = YES;
    return YES;
}

- (void)unmapRing
{
    if (_connect != MACH_PORT_NULL) {
        for (uint32_t i = 0u; i < ELDEN_CAM_RING_SLOTS; ++i) {
            if (_slotAddr[i]) {
                (void)IOConnectUnmapMemory64(_connect, ELDEN_CAM_MEM_SLOT(i),
                                             mach_task_self(), _slotAddr[i]);
            }
        }
        if (_hdrAddr) {
            (void)IOConnectUnmapMemory64(_connect, ELDEN_CAM_MEM_RING_HEADER,
                                         mach_task_self(), _hdrAddr);
        }
    }
    _hdrAddr = 0u;
    _hdrSize = 0u;
    memset(_slotAddr, 0, sizeof(_slotAddr));
    memset(_slotSize, 0, sizeof(_slotSize));
    _ringMapped = NO;
}

- (nullable const uint8_t *)slotBytesAtIndex:(uint32_t)slotIndex lengthOut:(nullable size_t *)lengthOut
{
    if (!_ringMapped || slotIndex >= ELDEN_CAM_RING_SLOTS || !_slotAddr[slotIndex]) return nullptr;
    if (lengthOut) *lengthOut = static_cast<size_t>(_slotSize[slotIndex]);
    return reinterpret_cast<const uint8_t *>(_slotAddr[slotIndex]);
}

- (nullable const EldenCamSharedRingHeader *)ringHeader
{
    if (!_ringMapped || !_hdrAddr) return nullptr;
    return reinterpret_cast<const EldenCamSharedRingHeader *>(_hdrAddr);
}

static void eldenAsyncCallback(void *refcon, IOReturn result, void **args, uint32_t numArgs)
{
    if (result != KERN_SUCCESS || !refcon || !args || numArgs < ELDEN_CAM_ASYNC_NOTIFY_ARGS) return;
    auto *box = static_cast<EldenNotifyBox *>(refcon);
    EldenCameraClient *client = box->client;
    if (!client) return;
    const uint32_t sid  = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(args[0]));
    const uint32_t slot = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(args[1]));
    const uint32_t seq  = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(args[2]));
    const uint64_t sof  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(args[3]));
    if (sid < ELDEN_CAM_MAX_SENSORS && client->_notifyBlocks[sid]) {
        client->_notifyBlocks[sid](sid, slot, seq, sof);
    }
}

- (BOOL)registerAsyncFrameNotifyForSensor:(uint32_t)sensorId
                                    queue:(dispatch_queue_t)queue
                                    block:(EldenCameraFrameNotifyBlock)block
                                    error:(NSError * _Nullable *)outError
{
    if (!_connect || sensorId >= ELDEN_CAM_MAX_SENSORS || !queue || !block) {
        if (outError) *outError = makeIokitError("registerAsyncFrameNotify", kIOReturnBadArgument);
        return NO;
    }
    if (!_notifyPort) {
        _notifyPort = IONotificationPortCreate(kIOMainPortDefault);
        if (!_notifyPort) {
            if (outError) *outError = makeIokitError("IONotificationPortCreate", KERN_FAILURE);
            return NO;
        }
        IONotificationPortSetDispatchQueue(_notifyPort, queue);
    }

    _notifyBlocks[sensorId] = [block copy];
    uint64_t asyncRef[kOSAsyncRef64Count] = {};
    asyncRef[kIOAsyncCalloutFuncIndex] = reinterpret_cast<uint64_t>(&eldenAsyncCallback);
    asyncRef[kIOAsyncCalloutRefconIndex] = reinterpret_cast<uint64_t>(&_notifyBoxes[sensorId]);
    uint64_t inScalar[1] = { sensorId };

    kern_return_t kr = IOConnectCallAsyncMethod(
        _connect, ELDEN_CAM_UC_REGISTER_NOTIFY,
        IONotificationPortGetMachPort(_notifyPort),
        asyncRef, kOSAsyncRef64Count,
        inScalar, 1u, nullptr, 0u,
        nullptr, nullptr, nullptr, nullptr);
    if (kr != KERN_SUCCESS) {
        _notifyBlocks[sensorId] = nil;
        if (outError) *outError = makeIokitError("REGISTER_NOTIFY", kr);
        return NO;
    }
    return YES;
}

- (void)unregisterAsyncFrameNotifyForSensor:(uint32_t)sensorId
{
    if (sensorId >= ELDEN_CAM_MAX_SENSORS) return;
    _notifyBlocks[sensorId] = nil;
    if (_connect != MACH_PORT_NULL) {
        uint64_t inScalar[1] = { sensorId };
        (void)IOConnectCallMethod(_connect, ELDEN_CAM_UC_REGISTER_NOTIFY,
                                  inScalar, 1u, nullptr, 0u,
                                  nullptr, nullptr, nullptr, nullptr);
    }
}

- (BOOL)dequeueFrameForSensor:(uint32_t)sensorId
                    timeoutMs:(uint32_t)timeoutMs
                      metaOut:(EldenCamRingSlotMeta *)metaOut
                        error:(NSError * _Nullable *)outError
{
    if (!_connect || !metaOut) {
        if (outError) *outError = makeIokitError("dequeueFrame", kIOReturnBadArgument);
        return NO;
    }
    uint64_t inScalar[2] = { sensorId, timeoutMs };
    size_t outSz = sizeof(*metaOut);
    kern_return_t kr = IOConnectCallMethod(_connect, ELDEN_CAM_UC_DEQUEUE_FRAME,
                                           inScalar, 2u, nullptr, 0u,
                                           nullptr, nullptr, metaOut, &outSz);
    if (kr != KERN_SUCCESS || outSz != sizeof(*metaOut)) {
        if (outError) *outError = makeIokitError("DEQUEUE_FRAME", kr);
        return NO;
    }
    return YES;
}

- (BOOL)requeueFrameForSensor:(uint32_t)sensorId
                    slotIndex:(uint32_t)slotIndex
                        error:(NSError * _Nullable *)outError
{
    if (!_connect) {
        if (outError) *outError = makeIokitError("requeueFrame", kIOReturnNotOpen);
        return NO;
    }
    uint64_t inScalar[2] = { sensorId, slotIndex };
    kern_return_t kr = IOConnectCallMethod(_connect, ELDEN_CAM_UC_REQUEUE_FRAME,
                                           inScalar, 2u, nullptr, 0u,
                                           nullptr, nullptr, nullptr, nullptr);
    if (kr != KERN_SUCCESS) {
        if (outError) *outError = makeIokitError("REQUEUE_FRAME", kr);
        return NO;
    }
    return YES;
}

- (BOOL)setExposureGain:(const EldenCamExpGainReq *)req
                respOut:(nullable EldenCamExpGainResp *)respOut
                  error:(NSError * _Nullable *)outError
{
    if (!_connect || !req) {
        if (outError) *outError = makeIokitError("setExposureGain", kIOReturnBadArgument);
        return NO;
    }
    EldenCamExpGainResp localResp = {};
    size_t outSz = sizeof(localResp);
    kern_return_t kr = IOConnectCallMethod(_connect, ELDEN_CAM_UC_SET_EXP_GAIN,
                                           nullptr, 0u, req, sizeof(*req),
                                           nullptr, nullptr, &localResp, &outSz);
    if (kr != KERN_SUCCESS) {
        if (outError) *outError = makeIokitError("SET_EXP_GAIN", kr);
        return NO;
    }
    if (respOut) *respOut = localResp;
    return YES;
}

- (BOOL)setFocusForSensor:(uint32_t)sensorId
                 position:(uint32_t)position
               appliedOut:(nullable uint32_t *)appliedOut
                    error:(NSError * _Nullable *)outError
{
    if (!_connect) {
        if (outError) *outError = makeIokitError("setFocus", kIOReturnNotOpen);
        return NO;
    }
    uint64_t inScalar[2] = { sensorId, position };
    uint64_t outScalar[1] = { 0u };
    uint32_t outCnt = 1u;
    kern_return_t kr = IOConnectCallMethod(_connect, ELDEN_CAM_UC_SET_FOCUS,
                                           inScalar, 2u, nullptr, 0u,
                                           outScalar, &outCnt, nullptr, nullptr);
    if (kr != KERN_SUCCESS) {
        if (outError) *outError = makeIokitError("SET_FOCUS", kr);
        return NO;
    }
    if (appliedOut) *appliedOut = static_cast<uint32_t>(outScalar[0]);
    return YES;
}

- (BOOL)setTestPatternForSensor:(uint32_t)sensorId
                        pattern:(uint32_t)pattern
                          error:(NSError * _Nullable *)outError
{
    if (!_connect) {
        if (outError) *outError = makeIokitError("setTestPattern", kIOReturnNotOpen);
        return NO;
    }
    uint64_t inScalar[2] = { sensorId, pattern };
    kern_return_t kr = IOConnectCallMethod(_connect, ELDEN_CAM_UC_SET_TEST_PATTERN,
                                           inScalar, 2u, nullptr, 0u,
                                           nullptr, nullptr, nullptr, nullptr);
    if (kr != KERN_SUCCESS) {
        if (outError) *outError = makeIokitError("SET_TEST_PATTERN", kr);
        return NO;
    }
    return YES;
}

- (BOOL)getStatsForSensor:(uint32_t)sensorId
                 statsOut:(EldenCamStreamStats *)statsOut
                    error:(NSError * _Nullable *)outError
{
    if (!_connect || !statsOut) {
        if (outError) *outError = makeIokitError("getStats", kIOReturnBadArgument);
        return NO;
    }
    uint64_t inScalar[1] = { sensorId };
    size_t outSz = sizeof(*statsOut);
    kern_return_t kr = IOConnectCallMethod(_connect, ELDEN_CAM_UC_GET_STATS,
                                           inScalar, 1u, nullptr, 0u,
                                           nullptr, nullptr, statsOut, &outSz);
    if (kr != KERN_SUCCESS) {
        if (outError) *outError = makeIokitError("GET_STATS", kr);
        return NO;
    }
    return YES;
}

@end

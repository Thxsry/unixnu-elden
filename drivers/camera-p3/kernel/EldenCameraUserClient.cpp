/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual Camera Phase 3 IOUserClient implementation for iPadOS 27.2.1 (24B156).
 * Compiled with -Oz -Wall -Wextra -Werror -mgeneral-regs-only -fno-sanitize=signed-integer-overflow;
 * __DATA,__mod_init_func is stripped and __GLOBAL__sub_I_EldenCameraUserClient.cpp is globalized
 * for explicit OSMetaClass::preModLoad/postModLoad registration in elden_camera_service_publish(). */

#include "EldenCameraUserClient.h"
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <string.h>

#define super IOUserClient
OSDefineMetaClassAndStructors(EldenCameraUserClient, IOUserClient)

const IOExternalMethodDispatch EldenCameraUserClient::sMethods[ELDEN_CAM_UC_SELECTOR_COUNT] = {
    [ELDEN_CAM_UC_OPEN_SENSOR] = {
        EldenCameraUserClient::sOpenSensor,
        1u, 0u, 0u, sizeof(EldenCamSensorCaps),
    },
    [ELDEN_CAM_UC_CLOSE_SENSOR] = {
        EldenCameraUserClient::sCloseSensor,
        1u, 0u, 0u, 0u,
    },
    [ELDEN_CAM_UC_START_STREAM] = {
        EldenCameraUserClient::sStartStream,
        0u, sizeof(EldenCamStreamStartReq), 0u, sizeof(EldenCamStreamInfo),
    },
    [ELDEN_CAM_UC_STOP_STREAM] = {
        EldenCameraUserClient::sStopStream,
        1u, 0u, 0u, 0u,
    },
    [ELDEN_CAM_UC_GET_RING_INFO] = {
        EldenCameraUserClient::sGetRingInfo,
        1u, 0u, 0u, sizeof(EldenCamRingInfo),
    },
    [ELDEN_CAM_UC_DEQUEUE_FRAME] = {
        EldenCameraUserClient::sDequeueFrame,
        2u, 0u, 0u, sizeof(EldenCamRingSlotMeta),
    },
    [ELDEN_CAM_UC_REQUEUE_FRAME] = {
        EldenCameraUserClient::sRequeueFrame,
        2u, 0u, 0u, 0u,
    },
    [ELDEN_CAM_UC_SET_EXP_GAIN] = {
        EldenCameraUserClient::sSetExpGain,
        0u, sizeof(EldenCamExpGainReq), 0u, sizeof(EldenCamExpGainResp),
    },
    [ELDEN_CAM_UC_SET_FOCUS] = {
        EldenCameraUserClient::sSetFocus,
        2u, 0u, 1u, 0u,
    },
    [ELDEN_CAM_UC_REGISTER_NOTIFY] = {
        EldenCameraUserClient::sRegisterNotify,
        1u, 0u, 0u, 0u,
    },
    [ELDEN_CAM_UC_SET_TEST_PATTERN] = {
        EldenCameraUserClient::sSetTestPattern,
        2u, 0u, 0u, 0u,
    },
    [ELDEN_CAM_UC_GET_STATS] = {
        EldenCameraUserClient::sGetStats,
        1u, 0u, 0u, sizeof(EldenCamStreamStats),
    },
};

bool EldenCameraUserClient::taskAuthorized(task_t owningTask, void *securityToken)
{
    if (!owningTask) return false;
    if (securityToken &&
        IOUserClient::clientHasPrivilege(securityToken, kIOClientPrivilegeAdministrator) == kIOReturnSuccess) {
        return true;
    }

    static const char *const kAllowedEnts[2] = {
        "com.apple.private.cmio.extension.configuration",
        "com.apple.camera.iokit-user-access",
    };
    for (unsigned i = 0u; i < 2u; ++i) {
        OSObject *ent = IOUserClient::copyClientEntitlement(owningTask, kAllowedEnts[i]);
        const bool ok = (ent == kOSBooleanTrue);
        OSSafeReleaseNULL(ent);
        if (ok) return true;
    }
    return false;
}

bool EldenCameraUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                                         OSDictionary *properties)
{
    if (type != 0u) return false;
    if (!taskAuthorized(owningTask, securityToken)) {
        printf("ELDEN-CAM-UC: rejected unauthorized client task\n");
        return false;
    }
    if (!super::initWithTask(owningTask, securityToken, type, properties)) {
        return false;
    }

    mProvider = nullptr;
    mTask = owningTask;
    mClosed = false;
    memset(mAsyncRef, 0, sizeof(mAsyncRef));
    memset(mAsyncValid, 0, sizeof(mAsyncValid));

    mNotifyLock = IOLockAlloc();
    if (!mNotifyLock) return false;
    return true;
}

bool EldenCameraUserClient::start(IOService *provider)
{
    auto *svc = OSDynamicCast(EldenCameraService, provider);
    if (!svc) return false;
    if (!super::start(provider)) return false;
    svc->retain();
    mProvider = svc;
    return true;
}

void EldenCameraUserClient::clearAsyncNotifyLocked(uint32_t sensorId)
{
    if (sensorId >= ELDEN_CAM_MAX_SENSORS) return;
    if (mAsyncValid[sensorId]) {
        IOUserClient::releaseAsyncReference64(mAsyncRef[sensorId]);
        memset(mAsyncRef[sensorId], 0, sizeof(mAsyncRef[sensorId]));
        mAsyncValid[sensorId] = false;
    }
}

void EldenCameraUserClient::clearAllAsyncNotify()
{
    if (!mNotifyLock) return;
    IOLockLock(mNotifyLock);
    for (uint32_t i = 0u; i < ELDEN_CAM_MAX_SENSORS; ++i) {
        clearAsyncNotifyLocked(i);
    }
    IOLockUnlock(mNotifyLock);
}

void EldenCameraUserClient::teardownClient()
{
    if (mNotifyLock) {
        IOLockLock(mNotifyLock);
        if (mClosed) {
            IOLockUnlock(mNotifyLock);
            return;
        }
        mClosed = true;
        for (uint32_t i = 0u; i < ELDEN_CAM_MAX_SENSORS; ++i) {
            clearAsyncNotifyLocked(i);
        }
        IOLockUnlock(mNotifyLock);
    }

    if (mProvider) {
        mProvider->clientDisconnected(this);
    }
}

void EldenCameraUserClient::stop(IOService *provider)
{
    teardownClient();
    OSSafeReleaseNULL(mProvider);
    super::stop(provider);
}

void EldenCameraUserClient::free()
{
    clearAllAsyncNotify();
    OSSafeReleaseNULL(mProvider);
    if (mNotifyLock) {
        IOLockFree(mNotifyLock);
        mNotifyLock = nullptr;
    }
    super::free();
}

IOReturn EldenCameraUserClient::clientClose(void)
{
    teardownClient();
    terminate();
    return kIOReturnSuccess;
}

IOReturn EldenCameraUserClient::clientDied(void)
{
    teardownClient();
    return super::clientDied();
}

IOService *EldenCameraUserClient::getService(void)
{
    return mProvider;
}

IOReturn EldenCameraUserClient::externalMethod(uint32_t selector,
                                               IOExternalMethodArguments *arguments,
                                               IOExternalMethodDispatch *dispatch,
                                               OSObject *target,
                                               void *reference)
{
    if (!arguments || selector >= ELDEN_CAM_UC_SELECTOR_COUNT) {
        return kIOReturnBadArgument;
    }
    if (!mProvider || isInactive()) {
        return kIOReturnNotAttached;
    }
    dispatch = const_cast<IOExternalMethodDispatch *>(&sMethods[selector]);
    target = this;
    reference = nullptr;
    return super::externalMethod(selector, arguments, dispatch, target, reference);
}

IOReturn EldenCameraUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                    IOMemoryDescriptor **memory)
{
    if (!options || !memory) return kIOReturnBadArgument;
    if (!mProvider || isInactive()) return kIOReturnNotAttached;
    if (type >= ELDEN_CAM_MEM_TYPE_COUNT) return kIOReturnBadArgument;

    IOMemoryDescriptor *desc = nullptr;
    IOReturn ret = mProvider->copyRingMemory(this, type, &desc);
    if (ret != kIOReturnSuccess || !desc) {
        return (ret != kIOReturnSuccess) ? ret : kIOReturnNotReady;
    }

    /* Strictly read-only in userspace: prevents userspace from corrupting kernel ring header
     * or DMA buffers while permitting zero-copy Metal / NEON ISP reads. */
    *options = kIOMapAnywhere | kIOMapReadOnly;
    *memory = desc; /* Caller (IOUserClient::mapClientMemory64) consumes the +1 retain. */
    return kIOReturnSuccess;
}

void EldenCameraUserClient::frameReadyTrampoline(EldenCameraUserClient *client, uint32_t sensorId,
                                                 uint32_t slotIndex, uint32_t sequence,
                                                 uint64_t sofNs)
{
    if (client) {
        client->notifyFrameReady(sensorId, slotIndex, sequence, sofNs);
    }
}

void EldenCameraUserClient::notifyFrameReady(uint32_t sensorId, uint32_t slotIndex,
                                             uint32_t sequence, uint64_t sofNs)
{
    if (!mNotifyLock || sensorId >= ELDEN_CAM_MAX_SENSORS) return;

    OSAsyncReference64 localRef;
    bool haveRef = false;
    IOLockLock(mNotifyLock);
    if (!mClosed && mAsyncValid[sensorId]) {
        memcpy(localRef, mAsyncRef[sensorId], sizeof(localRef));
        haveRef = true;
    }
    IOLockUnlock(mNotifyLock);

    if (!haveRef) return;

    io_user_reference_t payload[ELDEN_CAM_ASYNC_NOTIFY_ARGS] = {
        static_cast<io_user_reference_t>(sensorId),
        static_cast<io_user_reference_t>(slotIndex),
        static_cast<io_user_reference_t>(sequence),
        static_cast<io_user_reference_t>(sofNs),
    };
    /* kIOUserNotifyOptionCanDrop avoids unbounded Mach queue growth if daemon stalls. */
    (void)IOUserClient::sendAsyncResult64WithOptions(
        localRef, kIOReturnSuccess, payload, ELDEN_CAM_ASYNC_NOTIFY_ARGS,
        kIOUserNotifyOptionCanDrop);
}

/* ==================== Static External Method Handlers ==================== */

static EldenCameraUserClient *checkedClient(OSObject *target, IOExternalMethodArguments *args)
{
    if (!args) return nullptr;
    auto *uc = OSDynamicCast(EldenCameraUserClient, target);
    if (!uc || uc->isInactive()) return nullptr;
    return uc;
}

IOReturn EldenCameraUserClient::sOpenSensor(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->scalarInput || !args->structureOutput) return kIOReturnBadArgument;
    if (args->scalarInput[0] >= ELDEN_CAM_MAX_SENSORS) return kIOReturnBadArgument;
    auto *caps = static_cast<EldenCamSensorCaps *>(args->structureOutput);
    return uc->mProvider->openSensor(uc, static_cast<uint32_t>(args->scalarInput[0]), caps);
}

IOReturn EldenCameraUserClient::sCloseSensor(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->scalarInput) return kIOReturnBadArgument;
    if (args->scalarInput[0] >= ELDEN_CAM_MAX_SENSORS) return kIOReturnBadArgument;
    const uint32_t sid = static_cast<uint32_t>(args->scalarInput[0]);
    if (uc->mNotifyLock) {
        IOLockLock(uc->mNotifyLock);
        uc->clearAsyncNotifyLocked(sid);
        IOLockUnlock(uc->mNotifyLock);
    }
    return uc->mProvider->closeSensor(uc, sid);
}

IOReturn EldenCameraUserClient::sStartStream(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->structureInput || !args->structureOutput) {
        return kIOReturnBadArgument;
    }
    const auto *req = static_cast<const EldenCamStreamStartReq *>(args->structureInput);
    auto *info = static_cast<EldenCamStreamInfo *>(args->structureOutput);
    if (req->sensor_id >= ELDEN_CAM_MAX_SENSORS || req->mode_id >= ELDEN_CAM_MODE_COUNT ||
        req->flags != 0u) {
        return kIOReturnBadArgument;
    }
    return uc->mProvider->startStream(uc, req, info);
}

IOReturn EldenCameraUserClient::sStopStream(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->scalarInput) return kIOReturnBadArgument;
    if (args->scalarInput[0] >= ELDEN_CAM_MAX_SENSORS) return kIOReturnBadArgument;
    return uc->mProvider->stopStream(uc, static_cast<uint32_t>(args->scalarInput[0]));
}

IOReturn EldenCameraUserClient::sGetRingInfo(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->scalarInput || !args->structureOutput) {
        return kIOReturnBadArgument;
    }
    if (args->scalarInput[0] >= ELDEN_CAM_MAX_SENSORS) return kIOReturnBadArgument;
    auto *info = static_cast<EldenCamRingInfo *>(args->structureOutput);
    return uc->mProvider->getRingInfo(uc, static_cast<uint32_t>(args->scalarInput[0]), info);
}

IOReturn EldenCameraUserClient::sDequeueFrame(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->scalarInput || !args->structureOutput) {
        return kIOReturnBadArgument;
    }
    if (args->scalarInput[0] >= ELDEN_CAM_MAX_SENSORS) return kIOReturnBadArgument;
    uint64_t rawTimeout = args->scalarInput[1];
    if (rawTimeout > ELDEN_CAM_MAX_DEQUEUE_TIMEOUT_MS) {
        rawTimeout = ELDEN_CAM_MAX_DEQUEUE_TIMEOUT_MS;
    }
    auto *meta = static_cast<EldenCamRingSlotMeta *>(args->structureOutput);
    return uc->mProvider->dequeueFrame(uc, static_cast<uint32_t>(args->scalarInput[0]),
                                       static_cast<uint32_t>(rawTimeout), meta);
}

IOReturn EldenCameraUserClient::sRequeueFrame(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->scalarInput) return kIOReturnBadArgument;
    if (args->scalarInput[0] >= ELDEN_CAM_MAX_SENSORS ||
        args->scalarInput[1] >= ELDEN_CAM_RING_SLOTS) {
        return kIOReturnBadArgument;
    }
    return uc->mProvider->requeueFrame(uc, static_cast<uint32_t>(args->scalarInput[0]),
                                       static_cast<uint32_t>(args->scalarInput[1]));
}

IOReturn EldenCameraUserClient::sSetExpGain(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->structureInput || !args->structureOutput) {
        return kIOReturnBadArgument;
    }
    const auto *req = static_cast<const EldenCamExpGainReq *>(args->structureInput);
    auto *resp = static_cast<EldenCamExpGainResp *>(args->structureOutput);
    if (req->sensor_id >= ELDEN_CAM_MAX_SENSORS) return kIOReturnBadArgument;
    return uc->mProvider->setExposureGain(uc, req, resp);
}

IOReturn EldenCameraUserClient::sSetFocus(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->scalarInput || !args->scalarOutput) {
        return kIOReturnBadArgument;
    }
    if (args->scalarInput[0] >= ELDEN_CAM_MAX_SENSORS || args->scalarInput[1] > 0xffffu) {
        return kIOReturnBadArgument;
    }
    uint32_t applied = 0u;
    IOReturn ret = uc->mProvider->setFocus(uc, static_cast<uint32_t>(args->scalarInput[0]),
                                           static_cast<uint32_t>(args->scalarInput[1]), &applied);
    if (ret == kIOReturnSuccess) args->scalarOutput[0] = applied;
    return ret;
}

IOReturn EldenCameraUserClient::sRegisterNotify(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !uc->mNotifyLock || !args->scalarInput) {
        return kIOReturnBadArgument;
    }
    if (args->scalarInput[0] >= ELDEN_CAM_MAX_SENSORS) return kIOReturnBadArgument;
    const uint32_t sid = static_cast<uint32_t>(args->scalarInput[0]);

    if (!args->asyncReference || args->asyncReferenceCount < kOSAsyncRef64Count ||
        args->asyncWakePort == MACH_PORT_NULL) {
        /* Calling synchronously without an async port clears existing registration. */
        IOLockLock(uc->mNotifyLock);
        uc->clearAsyncNotifyLocked(sid);
        IOLockUnlock(uc->mNotifyLock);
        return uc->mProvider->registerFrameCallback(uc, sid, nullptr);
    }

    IOLockLock(uc->mNotifyLock);
    if (uc->mClosed) {
        IOLockUnlock(uc->mNotifyLock);
        return kIOReturnNotOpen;
    }
    IOLockUnlock(uc->mNotifyLock);

    /* Register callback with service FIRST: if this returns non-success, MIG releases
     * the incoming asyncWakePort send right automatically (so we must NOT call
     * releaseAsyncReference64 on the incoming args->asyncReference on failure). */
    IOReturn ret = uc->mProvider->registerFrameCallback(uc, sid, &EldenCameraUserClient::frameReadyTrampoline);
    if (ret != kIOReturnSuccess) {
        return ret;
    }

    IOLockLock(uc->mNotifyLock);
    if (uc->mClosed) {
        IOLockUnlock(uc->mNotifyLock);
        (void)uc->mProvider->registerFrameCallback(uc, sid, nullptr);
        return kIOReturnNotOpen;
    }
    uc->clearAsyncNotifyLocked(sid);
    memcpy(uc->mAsyncRef[sid], args->asyncReference, sizeof(uc->mAsyncRef[sid]));
    /* Returning kIOReturnSuccess transfers ownership of the wake port send right to us;
     * it will be balanced via IOUserClient::releaseAsyncReference64() on replace/close/free. */
    uc->mAsyncValid[sid] = true;
    IOLockUnlock(uc->mNotifyLock);
    return kIOReturnSuccess;
}

IOReturn EldenCameraUserClient::sSetTestPattern(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->scalarInput) return kIOReturnBadArgument;
    if (args->scalarInput[0] >= ELDEN_CAM_MAX_SENSORS || args->scalarInput[1] > 4u) {
        return kIOReturnBadArgument;
    }
    return uc->mProvider->setTestPattern(uc, static_cast<uint32_t>(args->scalarInput[0]),
                                         static_cast<uint32_t>(args->scalarInput[1]));
}

IOReturn EldenCameraUserClient::sGetStats(OSObject *target, void *, IOExternalMethodArguments *args)
{
    auto *uc = checkedClient(target, args);
    if (!uc || !uc->mProvider || !args->scalarInput || !args->structureOutput) {
        return kIOReturnBadArgument;
    }
    if (args->scalarInput[0] >= ELDEN_CAM_MAX_SENSORS) return kIOReturnBadArgument;
    auto *stats = static_cast<EldenCamStreamStats *>(args->structureOutput);
    return uc->mProvider->getStats(uc, static_cast<uint32_t>(args->scalarInput[0]), stats);
}

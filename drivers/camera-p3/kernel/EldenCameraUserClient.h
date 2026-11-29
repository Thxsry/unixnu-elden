/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual Camera Phase 3 IOUserClient (EldenCameraUserClient) for iPadOS 27.2.1 (24B156).
 *
 * Security, PAC, and refcount invariants:
 *   - Rejects unauthorized clients in initWithTask() unless calling task holds
 *     com.apple.private.cmio.extension.configuration, com.apple.camera.iokit-user-access,
 *     or kIOClientPrivilegeAdministrator.
 *   - All 12 selectors validated through static const IOExternalMethodDispatch table.
 *   - Shared DMA header and 4 frame slots are mapped strictly kIOMapReadOnly in userspace.
 *   - OSAsyncReference64 wake port is strictly balanced via releaseAsyncReference64() on
 *     re-registration, clientClose(), clientDied(), stop(), and free().
 *   - Zero FP/SIMD instructions (-mgeneral-regs-only), zero runtime static buffers. */
#pragma once

#ifdef KERNEL

#include "EldenCameraAbi.h"
#include "EldenCameraService.h"
#include <IOKit/IOUserClient.h>
#include <kern/locks.h>

class EldenCameraUserClient : public IOUserClient {
    OSDeclareDefaultStructors(EldenCameraUserClient)

public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn clientClose(void) override;
    IOReturn clientDied(void) override;
    IOService *getService(void) override;

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch = nullptr,
                            OSObject *target = nullptr, void *reference = nullptr) override;

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;

    /* Invoked by EldenCameraService capture thread when a DMA slot transitions to READY_USER. */
    void notifyFrameReady(uint32_t sensorId, uint32_t slotIndex, uint32_t sequence, uint64_t sofNs);

private:
    EldenCameraService *mProvider;
    task_t              mTask;
    IOLock             *mNotifyLock;
    OSAsyncReference64  mAsyncRef[ELDEN_CAM_MAX_SENSORS];
    bool                mAsyncValid[ELDEN_CAM_MAX_SENSORS];
    bool                mClosed;

    void clearAsyncNotifyLocked(uint32_t sensorId);
    void clearAllAsyncNotify();
    void teardownClient();

    static bool taskAuthorized(task_t owningTask, void *securityToken);
    static void frameReadyTrampoline(EldenCameraUserClient *client, uint32_t sensorId,
                                     uint32_t slotIndex, uint32_t sequence, uint64_t sofNs);

    /* Static IOExternalMethodAction handlers (validated by sMethods dispatch table). */
    static const IOExternalMethodDispatch sMethods[ELDEN_CAM_UC_SELECTOR_COUNT];
    static IOReturn sOpenSensor(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sCloseSensor(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sStartStream(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sStopStream(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sGetRingInfo(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sDequeueFrame(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sRequeueFrame(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sSetExpGain(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sSetFocus(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sRegisterNotify(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sSetTestPattern(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sGetStats(OSObject *target, void *ref, IOExternalMethodArguments *args);
};

#endif /* KERNEL */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Dual Camera Phase 3 IOService (EldenCameraService) for iPadOS 27.2.1 (24B156).
 *
 * Bridges Phase 1 (WL2868C + CCI0/1 + S5KJNS/GC08A8), Phase 2 (Modes + CSIPHY3/4 + CSID-980/VFE-gen4
 * RDI0 DMA + APPS SMMU SID 0x1c00), and Phase 3 (GT9764 Rear VCM AF + 4-slot shared DMA ring)
 * to userspace LaunchDaemon /usr/libexec/EldenCamAssistant via EldenCameraUserClient.
 *
 * Safety & footprint invariants:
 *   - 100% INERT unless /chosen or boot-arg "elden-cam" >= 10 (or explicit publish call).
 *   - Zero FP/SIMD instructions (-mgeneral-regs-only).
 *   - Runtime state heap-allocated via IOMallocZeroData; minimal __DATA_rw.
 *   - Strict per-client sensor ownership: client death stops streaming, soft-lands GT9764,
 *     powers down sensor & WL2868C rails, and releases DMA memory cleanly. */
#pragma once

#include "EldenCameraAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Explicit OSMetaClass registration + IOService publication under IOResources.
 * Safe to call multiple times (idempotent). Returns 0 on success. */
int elden_camera_service_publish(void);

/* Boot-arg / DT gated entry point (activates iff elden-cam >= 10). */
void elden_camera_p3_init(void);

#ifdef __cplusplus
}

#ifdef KERNEL

#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>

class EldenCameraUserClient;
struct EldenCamHwState;

/* Notification callback delivered from capture worker to owning user client. */
typedef void (*EldenCamFrameReadyFn)(EldenCameraUserClient *client,
                                     uint32_t sensor_id,
                                     uint32_t slot_index,
                                     uint32_t sequence,
                                     uint64_t sof_host_ns);

class EldenCameraService : public IOService {
    OSDeclareDefaultStructors(EldenCameraService)

public:
    bool init(OSDictionary *dictionary = nullptr) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;

    /* Operations invoked by validated EldenCameraUserClient external methods. */
    IOReturn openSensor(EldenCameraUserClient *client, uint32_t sensorId, EldenCamSensorCaps *capsOut);
    IOReturn closeSensor(EldenCameraUserClient *client, uint32_t sensorId);
    IOReturn startStream(EldenCameraUserClient *client, const EldenCamStreamStartReq *req,
                         EldenCamStreamInfo *infoOut);
    IOReturn stopStream(EldenCameraUserClient *client, uint32_t sensorId);
    IOReturn getRingInfo(EldenCameraUserClient *client, uint32_t sensorId, EldenCamRingInfo *infoOut);
    IOReturn dequeueFrame(EldenCameraUserClient *client, uint32_t sensorId, uint32_t timeoutMs,
                          EldenCamRingSlotMeta *metaOut);
    IOReturn requeueFrame(EldenCameraUserClient *client, uint32_t sensorId, uint32_t slotIndex);
    IOReturn setExposureGain(EldenCameraUserClient *client, const EldenCamExpGainReq *req,
                             EldenCamExpGainResp *respOut);
    IOReturn setFocus(EldenCameraUserClient *client, uint32_t sensorId, uint32_t pos,
                      uint32_t *appliedPosOut);
    IOReturn setTestPattern(EldenCameraUserClient *client, uint32_t sensorId, uint32_t pattern);
    IOReturn getStats(EldenCameraUserClient *client, uint32_t sensorId, EldenCamStreamStats *statsOut);
    IOReturn registerFrameCallback(EldenCameraUserClient *client, uint32_t sensorId,
                                   EldenCamFrameReadyFn fn);

    /* Shared read-only memory mapping provider for clientMemoryForType().
     * Caller receives +1 retain on *memoryOut (consumed by IOUserClient::mapClientMemory64). */
    IOReturn copyRingMemory(EldenCameraUserClient *client, uint32_t memType,
                            IOMemoryDescriptor **memoryOut);

    /* Called when a client closes or crashes: tears down all resources owned by that client. */
    void clientDisconnected(EldenCameraUserClient *client);

private:
    EldenCamHwState *mHw;

    static void captureThreadEntry(void *arg, wait_result_t);
    void runCaptureLoop();

    int  ensureHardwareReadyLocked();
    void teardownHardwareIdleLocked();
    void stopActiveStreamLocked();
    void releaseRingBuffersLocked();
    int  allocateRingBuffersLocked(uint32_t frameBytes);
};

#endif /* KERNEL */
#endif /* __cplusplus */

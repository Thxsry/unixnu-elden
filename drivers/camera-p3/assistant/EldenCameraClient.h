/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Userspace IOKit client for EldenCameraService / EldenCameraUserClient. */
#pragma once

#import <Foundation/Foundation.h>
#include "EldenCameraAbi.h"

NS_ASSUME_NONNULL_BEGIN

typedef void (^EldenCameraFrameNotifyBlock)(uint32_t sensorId, uint32_t slotIndex,
                                            uint32_t sequence, uint64_t sofHostNs);

@interface EldenCameraClient : NSObject

@property(nonatomic, readonly) BOOL connected;

- (BOOL)connectWithError:(NSError * _Nullable *)outError;
- (void)disconnect;

- (BOOL)openSensor:(uint32_t)sensorId
           capsOut:(EldenCamSensorCaps *)capsOut
             error:(NSError * _Nullable *)outError;
- (void)closeSensor:(uint32_t)sensorId;

- (BOOL)startStream:(const EldenCamStreamStartReq *)req
            infoOut:(EldenCamStreamInfo *)infoOut
              error:(NSError * _Nullable *)outError;
- (void)stopStream:(uint32_t)sensorId;

/* Map read-only shared ring header + 4 physically-contiguous DMA slots from kernel. */
- (BOOL)mapRingWithError:(NSError * _Nullable *)outError;
- (void)unmapRing;

- (nullable const uint8_t *)slotBytesAtIndex:(uint32_t)slotIndex lengthOut:(nullable size_t *)lengthOut;
- (nullable const EldenCamSharedRingHeader *)ringHeader;

- (BOOL)registerAsyncFrameNotifyForSensor:(uint32_t)sensorId
                                    queue:(dispatch_queue_t)queue
                                    block:(EldenCameraFrameNotifyBlock)block
                                    error:(NSError * _Nullable *)outError;
- (void)unregisterAsyncFrameNotifyForSensor:(uint32_t)sensorId;

- (BOOL)dequeueFrameForSensor:(uint32_t)sensorId
                    timeoutMs:(uint32_t)timeoutMs
                      metaOut:(EldenCamRingSlotMeta *)metaOut
                        error:(NSError * _Nullable *)outError;
- (BOOL)requeueFrameForSensor:(uint32_t)sensorId
                    slotIndex:(uint32_t)slotIndex
                        error:(NSError * _Nullable *)outError;

- (BOOL)setExposureGain:(const EldenCamExpGainReq *)req
                respOut:(nullable EldenCamExpGainResp *)respOut
                  error:(NSError * _Nullable *)outError;
- (BOOL)setFocusForSensor:(uint32_t)sensorId
                 position:(uint32_t)position
               appliedOut:(nullable uint32_t *)appliedOut
                    error:(NSError * _Nullable *)outError;
- (BOOL)setTestPatternForSensor:(uint32_t)sensorId
                        pattern:(uint32_t)pattern
                          error:(NSError * _Nullable *)outError;
- (BOOL)getStatsForSensor:(uint32_t)sensorId
                 statsOut:(EldenCamStreamStats *)statsOut
                    error:(NSError * _Nullable *)outError;

@end

NS_ASSUME_NONNULL_END

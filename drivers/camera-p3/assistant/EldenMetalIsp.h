/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Metal GPU + NEON CPU Fallback ISP Engine producing IOSurface-backed NV12 (420f) CVPixelBuffers. */
#pragma once

#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#include "EldenIsp.h"

NS_ASSUME_NONNULL_BEGIN

@interface EldenMetalIsp : NSObject

@property(nonatomic, readonly) BOOL metalAvailable;
@property(nonatomic, readonly) BOOL usingMetal;

/* Initialize Metal compute ISP from a precompiled .metallib path or .metal source path.
 * Falls back cleanly to ARM64 NEON CPU ISP if Metal device/pipeline is unavailable. */
- (instancetype)initWithMetalLibraryPath:(nullable NSString *)metallibPath
                         metalSourcePath:(nullable NSString *)metalSourcePath
                             preferMetal:(BOOL)preferMetal;

/* Execute ISP pipeline on a MIPI RAW10 input frame and produce an IOSurface-backed
 * kCVPixelFormatType_420YpCbCr8BiPlanarFullRange CVPixelBuffer (caller must CVPixelBufferRelease).
 * Populates *statsOut with linear AWB & luma AE statistics if non-NULL. */
- (nullable CVPixelBufferRef)processRaw10Bytes:(const uint8_t *)raw10
                                     byteCount:(size_t)byteCount
                                        config:(const EldenIspConfig *)config
                                      statsOut:(nullable EldenIspStats *)statsOut
                                         error:(NSError * _Nullable *)outError CF_RETURNS_RETAINED;

@end

NS_ASSUME_NONNULL_END

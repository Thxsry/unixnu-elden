// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CoverProbeSampleInfo.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    // Real CoreMedia zero-sample marker: no compressed bytes is intentional.
    CMSampleBufferRef marker = NULL;
    OSStatus status = CMSampleBufferCreate(kCFAllocatorDefault, NULL, true, NULL, NULL,
                                            NULL, 0, 0, NULL, 0, NULL, &marker);
    assert(status == noErr && marker);
    CMSetAttachment(marker, kCMSampleBufferAttachmentKey_EmptyMedia,
                    kCFBooleanTrue, kCMAttachmentMode_ShouldPropagate);
    CoverProbeSampleInfo empty = CoverProbeInspectSample(marker);
    assert(empty.sampleCount == 0 && empty.sampleBytes == 0 && empty.blockBytes == 0);
    assert(empty.emptyMedia && !empty.sync && !CoverProbeIsCodedSample(empty));
    CFRelease(marker);

    // One real compressed sample and its per-sample sync attachment.
    CMFormatDescriptionRef fmt = NULL;
    status = CMFormatDescriptionCreate(kCFAllocatorDefault, kCMMediaType_Video,
                                      kCMVideoCodecType_HEVC, NULL, &fmt);
    assert(status == noErr && fmt);
    CMBlockBufferRef block = NULL;
    const size_t length = 32;
    status = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, length,
                                                kCFAllocatorDefault, NULL, 0, length,
                                                kCMBlockBufferAssureMemoryNowFlag, &block);
    assert(status == kCMBlockBufferNoErr && block);
    CMSampleTimingInfo timing = { CMTimeMake(1, 30), kCMTimeZero, kCMTimeInvalid };
    CMSampleBufferRef sample = NULL;
    status = CMSampleBufferCreateReady(kCFAllocatorDefault, block, fmt, 1,
                                       1, &timing, 1, &length, &sample);
    assert(status == noErr && sample);
    CoverProbeSampleInfo coded = CoverProbeInspectSample(sample);
    assert(coded.sampleCount == 1 && coded.sampleBytes == length && coded.blockBytes == length);
    assert(coded.dataReady && coded.sync && CoverProbeIsCodedSample(coded));
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
    CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    coded = CoverProbeInspectSample(sample);
    assert(!coded.sync && CoverProbeIsCodedSample(coded));
    CFRelease(sample);
    CFRelease(block);
    CFRelease(fmt);

    // A sample reference has no dataBuffer but can carry valid sample sizes;
    // an unexplained null dataBuffer is not automatically coded data.
    CoverProbeSampleInfo reference = { .sampleCount = 1, .sampleBytes = length,
                                      .dataReady = true, .sampleReference = true };
    assert(CoverProbeIsCodedSample(reference));
    reference.sampleReference = false;
    assert(!CoverProbeIsCodedSample(reference));
    reference.sampleReference = true;
    reference.emptyMedia = true;
    assert(!CoverProbeIsCodedSample(reference));
    puts("PASS: real CoreMedia marker, coded sample, sync attachment and reference classification");
    return 0;
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <CoreMedia/CoreMedia.h>
#include <stdbool.h>

// AVAssetReader can emit marker buffers (empty edits, end/duration, etc.) and
// sample references with NULL CMBlockBuffer. Neither is an empty coded frame.
// Keep all attachment values private; only report whether known keys are set.
typedef struct CoverProbeSampleInfo {
    CMItemCount sampleCount;
    size_t sampleBytes;
    size_t blockBytes;
    bool dataReady;
    bool emptyMedia;
    bool permanentEmptyMedia;
    bool displayEmptyImmediately;
    bool endsPreviousDuration;
    bool sampleReference;
    bool resetDecoder;
    bool drainAfter;
    bool trimAtStart;
    bool trimAtEnd;
    bool sync;
} CoverProbeSampleInfo;

static inline bool CoverProbeBoolAttachment(CMSampleBufferRef sample, CFStringRef key)
{
    return CMGetAttachment(sample, key, 0) == kCFBooleanTrue;
}

static inline CoverProbeSampleInfo CoverProbeInspectSample(CMSampleBufferRef sample)
{
    CoverProbeSampleInfo info = {0};
    if (!sample) return info;
    info.sampleCount = CMSampleBufferGetNumSamples(sample);
    info.sampleBytes = CMSampleBufferGetTotalSampleSize(sample);
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    info.blockBytes = block ? CMBlockBufferGetDataLength(block) : 0;
    info.dataReady = CMSampleBufferDataIsReady(sample);
    info.emptyMedia = CoverProbeBoolAttachment(sample, kCMSampleBufferAttachmentKey_EmptyMedia);
    info.permanentEmptyMedia = CoverProbeBoolAttachment(sample, kCMSampleBufferAttachmentKey_PermanentEmptyMedia);
    info.displayEmptyImmediately = CoverProbeBoolAttachment(sample, kCMSampleBufferAttachmentKey_DisplayEmptyMediaImmediately);
    info.endsPreviousDuration = CoverProbeBoolAttachment(sample, kCMSampleBufferAttachmentKey_EndsPreviousSampleDuration);
    info.sampleReference = CMGetAttachment(sample, kCMSampleBufferAttachmentKey_SampleReferenceURL, 0) != 0;
    info.resetDecoder = CoverProbeBoolAttachment(sample, kCMSampleBufferAttachmentKey_ResetDecoderBeforeDecoding);
    info.drainAfter = CoverProbeBoolAttachment(sample, kCMSampleBufferAttachmentKey_DrainAfterDecoding);
    info.trimAtStart = CMGetAttachment(sample, kCMSampleBufferAttachmentKey_TrimDurationAtStart, 0) != 0;
    info.trimAtEnd = CMGetAttachment(sample, kCMSampleBufferAttachmentKey_TrimDurationAtEnd, 0) != 0;
    if (info.sampleCount > 0) {
        info.sync = true; // NotSync is false by default on actual samples only.
        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
        if (attachments && CFArrayGetCount(attachments) > 0) {
            CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
            info.sync = CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue;
        }
    }
    return info;
}

static inline bool CoverProbeIsCodedSample(CoverProbeSampleInfo info)
{
    return info.sampleCount > 0 && !info.emptyMedia &&
           (info.blockBytes > 0 || (info.sampleReference && info.sampleBytes > 0));
}

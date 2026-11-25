/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal binary-compatible header for prelinked com.apple.iokit.IOAudio2Family's IOAudio2Device on iPadOS 27.2.1 (24B156, arm64e PAC).
 *
 * Verified directly against donor kernelcache.im4p.decompressed (sha256 26766ede82411644...) and io-audio2-device-24B156.json:
 *   sizeof(IOService)      == 0x88
 *   sizeof(IOAudio2Device) == 0xe8 (padding 0x60 bytes)
 *   vtable slots           == 197 (168 IOService + 29 introduced; 0 pure virtual slots)
 *
 * Every vtable slot diversity is checked at build time by build-elden-buttons-audio-24b156.py against io-audio2-device-24B156.json. */
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <stdint.h>

struct IOAudio2EngineStatus {
    uint64_t mSampleTime;           /* +0x00: monotonic frame counter (starts at 0 on startIOEngine) */
    uint64_t mHostTime;             /* +0x08: mach_absolute_time() ticks matching mSampleTime */
    uint64_t mTimeStampSeed;        /* +0x10: bumped on startIOEngine / timeline reset; constant while running */
    uint64_t mClientInputPosition;  /* +0x18: written by CoreAudio; zeroed on startIOEngine */
    uint64_t mClientOutputPosition; /* +0x20: written by CoreAudio; zeroed on startIOEngine */
};
static_assert(sizeof(IOAudio2EngineStatus) == 0x28, "IOAudio2EngineStatus 24B156 size");

struct IOAudio2Notification {
    uint32_t mMessageID;
    uint32_t mObjectID;
    uint32_t mValue1;
    uint32_t mValue2;
    uint64_t mValue3;
    uint64_t mValue4;
};
static_assert(sizeof(IOAudio2Notification) == 0x20, "IOAudio2Notification size");

struct IOAudio2Format {
    uint64_t mSampleRateQ32_32;     /* Q32.32 fixed-point Hz */
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
};
static_assert(sizeof(IOAudio2Format) == 0x28, "IOAudio2Format size");

class IOAudio2Device : public IOService {
    OSDeclareDefaultStructors(IOAudio2Device)

protected:
    /* Exact 24B156 IOAudio2Device member storage (0xe8 - 0x88 = 0x60 bytes). */
    unsigned char _ioa2_reserved[0xe8 - sizeof(IOService)];

public:
    /* All 8 non-meta/dtor IOService overrides present in 24B156 IOAudio2Device vtable. */
    void free() override;                                                                                   /* slot 14  */
    bool init(OSDictionary *dictionary = nullptr) override;                                                 /* slot 21  */
    IOReturn setProperties(OSObject *properties) override;                                                  /* slot 44  */
    IOReturn configureReport(IOReportChannelList *, IOReportConfigureAction, void *, void *) override;      /* slot 81  */
    IOReturn updateReport(IOReportChannelList *, IOReportUpdateAction, void *, void *) override;            /* slot 82  */
    bool start(IOService *provider) override;                                                               /* slot 86  */
    void stop(IOService *provider) override;                                                                /* slot 87  */
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;               /* slot 140 */

    /* All 29 introduced virtual slots (168..196), exact arm64e PAC diversities verified against 24B156 KC. */
    virtual bool isIOEngineRunning() const;                                                                 /* slot 168 (0x5a19) */
    virtual IOReturn startIOEngine();                                                                       /* slot 169 (0xccf6) */
    virtual IOReturn stopIOEngine();                                                                        /* slot 170 (0x1569) */
    virtual IOReturn startIOEngineWithFlags(uint32_t flags, uint64_t *outHostTime);                         /* slot 171 (0x40e6) */
    virtual IOReturn stopIOEngineWithFlags(uint32_t flags, uint64_t *outHostTime);                          /* slot 172 (0x8dfc) */
    virtual IOReturn doIO(bool isInput, uint32_t streamID, uint32_t firstFrame,
                          uint32_t numFrames, uint32_t options, uint32_t reserved);                         /* slot 173 (0x37d6) */
    virtual IOAudio2EngineStatus *getIOEngineStatus() const;                                                /* slot 174 (0x6100) */
    virtual IOReturn opaque175_239638(uint32_t, uint32_t, uint32_t);                                        /* slot 175 (0x10f0) */
    virtual IOReturn opaque176_5223(uint32_t, uint32_t);                                                    /* slot 176 (0xf966) */
    virtual IOReturn opaque177_153660(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);          /* slot 177 (0x3918) */
    virtual IOReturn opaque178_93097(void *);                                                               /* slot 178 (0x0782) */
    virtual IOReturn registerNotificationPort(mach_port_t port, uint32_t type, uint32_t refCon);            /* slot 179 (0xefdf) */
    virtual void sendSingleNotification(uint32_t msgID, uint32_t objID,
                                        uint32_t v1, uint32_t v2, uint64_t v3, uint64_t v4);                /* slot 180 (0x7ba8) */
    virtual void sendMultiNotification(uint32_t count, const IOAudio2Notification *items);                  /* slot 181 (0xe879) */
    virtual IOReturn clientMemoryForType(uint32_t type, IOOptionBits *options,
                                         IOMemoryDescriptor **memory);                                      /* slot 182 (0x3ebf) */
    virtual IOReturn setControlValue(uint32_t controlID, uint32_t value, uint32_t *outValue);               /* slot 183 (0x7d05) */
    virtual IOReturn opaque184_98859(void *inBuf, void *outBuf, uint64_t inSize, uint64_t *outSize);        /* slot 184 (0x095f) */
    virtual IOReturn moveBlockControlData(uint32_t controlID, uint32_t numBytes, uint32_t flags);           /* slot 185 (0x5131) */
    virtual void requestConfigChange(uint32_t objID, uint32_t changeID, uint64_t v1, uint64_t v2);          /* slot 186 (0x9864) */
    virtual IOReturn handleConfigChange(IOAudio2Notification *notif, uint64_t size);                        /* slot 187 (0xb7ce) */
    virtual IOReturn opaque188_327037(uint64_t *q32_32Rate, uint64_t size);                                 /* slot 188 (0x5373) */
    virtual IOReturn requestStreamFormatChange(uint32_t streamID, IOAudio2Format *fmt, uint64_t size);      /* slot 189 (0xa754) */
    virtual IOReturn setStreamActive(uint32_t streamID, uint32_t active);                                   /* slot 190 (0xbe48) */
    virtual IOReturn exchangeData(uint32_t blockID, uint32_t numBytes, uint32_t isOutput);                  /* slot 191 (0x3f75) */
    virtual IOReturn opaque192_30736(uint64_t kind, uint64_t rateQ32_32);                                   /* slot 192 (0x5e77) */
    virtual IOReturn getIOBufferForStream(uint32_t streamID, IOOptionBits *options,
                                          IOMemoryDescriptor **memory);                                     /* slot 193 (0xc245) */
    virtual IOReturn getDataExchangeBlock(uint32_t blockID, IOOptionBits *options,
                                          IOMemoryDescriptor **memory);                                     /* slot 194 (0xced1) */
    virtual IOReturn getBlockControlBuffer(uint32_t controlID, IOOptionBits *options,
                                           IOMemoryDescriptor **memory);                                    /* slot 195 (0xdd2a) */
    virtual IOReturn performConfigChange(IOAudio2Notification *notif);                                      /* slot 196 (0xf90c) */
};

static_assert(sizeof(IOAudio2Device) == 0xe8, "IOAudio2Device 24B156 instance_size mismatch");

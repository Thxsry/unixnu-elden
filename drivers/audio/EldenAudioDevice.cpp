/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Phase 1C IOAudio2Device subclass for TB322FC Dual AW88461 Stereo Speakers on iPadOS 27.2.1 (24B156).
 *
 * Compiled with -fno-sanitize=signed-integer-overflow; __DATA,__mod_init_func is stripped and
 * __GLOBAL__sub_I_EldenAudioDevice.cpp is globalized for explicit preModLoad/postModLoad registration
 * (identical to EldenButtonsService.cpp & EldenTouchService.cpp).
 *
 * Publishes transport type = 'usb ' (0x75736220) + stream terminal type = 'spkr' (0x73706b72) so
 * VirtualAudio.plugin routes cleanly to Device_USB_Aspen (2ch 48 kHz S16LE, avoiding J820 AID2029's
 * 8ch + 16ch closed-loop Speaker Protection failure) with hardware Output Volume & Mute controls. */

#include "IOAudio2Device.h"
#include "EldenAudioDevice.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" void __GLOBAL__sub_I_EldenAudioDevice_cpp_trampoline(void) __asm__("__GLOBAL__sub_I_EldenAudioDevice.cpp");

namespace {

static constexpr uint64_t kRate48kQ32_32 = 48000ULL << 32;
static constexpr uint64_t kStartDbNeg36Q32_32 = static_cast<uint64_t>(static_cast<int64_t>(-36) << 32);
static constexpr uint64_t kStep01875DbQ32_32  = 0x0000000030000000ULL; /* 36 dB / 192 steps = 0.1875 dB/step */

static void setU32(OSDictionary *d, const char *k, uint32_t v)
{
    if (!d) return;
    if (OSNumber *n = OSNumber::withNumber(v, 32)) {
        d->setObject(k, n);
        n->release();
    }
}

static void setU64(OSDictionary *d, const char *k, uint64_t v)
{
    if (!d) return;
    if (OSNumber *n = OSNumber::withNumber(v, 64)) {
        d->setObject(k, n);
        n->release();
    }
}

static OSDictionary *makeFormatDict(bool isRange)
{
    OSDictionary *f = OSDictionary::withCapacity(12);
    if (!f) return nullptr;
    if (isRange) {
        setU64(f, "min sample rate", kRate48kQ32_32);
        setU64(f, "max sample rate", kRate48kQ32_32);
    } else {
        setU64(f, "sample rate", kRate48kQ32_32);
    }
    setU32(f, "format ID", 0x6c70636du);         /* 'lpcm' */
    setU32(f, "format flags", 0x0cu);            /* SignedInteger | Packed */
    setU32(f, "bytes per packet", 4u);
    setU32(f, "frames per packet", 1u);
    setU32(f, "bytes per frame", 4u);
    setU32(f, "channels per frame", 2u);
    setU32(f, "bits per channel", 16u);
    return f;
}

static OSArray *makeStreams(uint32_t streamID, uint32_t terminalType)
{
    OSArray *streams = OSArray::withCapacity(1);
    OSDictionary *st = OSDictionary::withCapacity(6);
    OSDictionary *cur = makeFormatDict(false);
    OSDictionary *rng = makeFormatDict(true);
    OSArray *avail = OSArray::withCapacity(1);
    if (!streams || !st || !cur || !rng || !avail) {
        OSSafeReleaseNULL(avail); OSSafeReleaseNULL(rng); OSSafeReleaseNULL(cur);
        OSSafeReleaseNULL(st); OSSafeReleaseNULL(streams);
        return nullptr;
    }
    avail->setObject(rng);
    rng->release();

    setU32(st, "stream ID", streamID);
    setU32(st, "starting channel", 1u);
    setU32(st, "terminal type", terminalType);
    st->setObject("current format", cur);
    cur->release();
    st->setObject("available formats", avail);
    avail->release();

    streams->setObject(st);
    st->release();
    return streams;
}

static OSArray *makeStereoLayout()
{
    OSArray *chLayout = OSArray::withCapacity(2);
    if (!chLayout) return nullptr;
    if (OSNumber *l = OSNumber::withNumber(1u, 32u)) { chLayout->setObject(l); l->release(); } /* kAudioChannelLabel_Left */
    if (OSNumber *r = OSNumber::withNumber(2u, 32u)) { chLayout->setObject(r); r->release(); } /* kAudioChannelLabel_Right */
    return chLayout;
}

static OSArray *makeControls(uint32_t initVolStep, bool initMuted)
{
    OSArray *ctrls = OSArray::withCapacity(2);
    OSDictionary *vol = OSDictionary::withCapacity(10);
    OSDictionary *mute = OSDictionary::withCapacity(8);
    OSDictionary *seg = OSDictionary::withCapacity(4);
    OSArray *rmap = OSArray::withCapacity(1);
    if (!ctrls || !vol || !mute || !seg || !rmap) {
        OSSafeReleaseNULL(rmap); OSSafeReleaseNULL(seg);
        OSSafeReleaseNULL(mute); OSSafeReleaseNULL(vol); OSSafeReleaseNULL(ctrls);
        return nullptr;
    }

    setU32(seg, "start int value", 0u);
    setU64(seg, "start db value", kStartDbNeg36Q32_32);
    setU32(seg, "integer steps", ELDEN_AUD_VOL_STEPS);
    setU64(seg, "db per step", kStep01875DbQ32_32);
    rmap->setObject(seg);
    seg->release();

    setU32(vol, "control ID", ELDEN_AUD_CTRL_VOL_ID);
    setU32(vol, "base class", 0x6c65766cu);      /* 'levl' */
    setU32(vol, "class", 0x766c6d65u);           /* 'vlme' */
    setU32(vol, "scope", 0x6f757470u);           /* 'outp' */
    setU32(vol, "element", 0u);
    vol->setObject("read only", kOSBooleanFalse);
    setU32(vol, "transfer function", 3u);        /* 3/4 gentle curve (-36..0 dB) */
    setU32(vol, "value", initVolStep);
    vol->setObject("range map", rmap);
    rmap->release();

    setU32(mute, "control ID", ELDEN_AUD_CTRL_MUTE_ID);
    setU32(mute, "base class", 0x746f676cu);     /* 'togl' */
    setU32(mute, "class", 0x6d757465u);          /* 'mute' */
    setU32(mute, "scope", 0x6f757470u);          /* 'outp' */
    setU32(mute, "element", 0u);
    mute->setObject("read only", kOSBooleanFalse);
    setU32(mute, "value", initMuted ? 1u : 0u);

    ctrls->setObject(vol);
    vol->release();
    ctrls->setObject(mute);
    mute->release();
    return ctrls;
}

} // namespace

class EldenAudioDevice : public IOAudio2Device {
    OSDeclareDefaultStructors(EldenAudioDevice)

private:
    IOWorkLoop *mWorkLoop;
    IOBufferMemoryDescriptor *mOutputRing;
    IOBufferMemoryDescriptor *mInputRing;
    EldenAudioDeviceHooks mHooks;
    volatile uint32_t mVolStep;
    volatile uint32_t mMuted;
    volatile uint32_t mIoActive;
    volatile uint32_t mOutStreamActive;
    volatile uint32_t mInStreamActive;
    volatile uint32_t mStreamActiveSeen;
    uint32_t mStartCount;
    uint32_t mStopCount;
    uint32_t mVolCount;

public:
    bool init(OSDictionary *dictionary = nullptr) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOWorkLoop *getWorkLoop() const override;

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
    IOReturn startIOEngine() override;
    IOReturn stopIOEngine() override;
    IOReturn startIOEngineWithFlags(uint32_t flags, uint64_t *outHostTime) override;
    IOReturn clientMemoryForType(uint32_t type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn setControlValue(uint32_t controlID, uint32_t value, uint32_t *outValue) override;
    IOReturn handleConfigChange(IOAudio2Notification *notif, uint64_t size) override;
    IOReturn opaque188_327037(uint64_t *q32_32Rate, uint64_t size) override;
    IOReturn requestStreamFormatChange(uint32_t streamID, IOAudio2Format *fmt, uint64_t size) override;
    IOReturn setStreamActive(uint32_t streamID, uint32_t active) override;
    IOReturn getIOBufferForStream(uint32_t streamID, IOOptionBits *options, IOMemoryDescriptor **memory) override;

    void configureHooks(const EldenAudioDeviceHooks *hooks);
    int16_t *ringPcm() const;
    int16_t *inRingPcm() const;
    void updateStatus(uint64_t sampleTime, uint64_t hostTime, bool bumpSeed);
    void getVol(uint32_t *step, bool *muted) const;
    void streamActive(bool *outActive, bool *inActive) const;
    uint64_t clientOutPos() const;
    uint64_t clientInPos() const;
};

OSDefineMetaClassAndStructors(EldenAudioDevice, IOAudio2Device)

static EldenAudioDevice *gAudioDev = nullptr;

bool EldenAudioDevice::init(OSDictionary *dictionary)
{
    mWorkLoop = nullptr;
    mOutputRing = nullptr;
    mInputRing = nullptr;
    memset(&mHooks, 0, sizeof(mHooks));
    mVolStep = 128u; /* -12 dB default on -36..0 dB range map */
    mMuted = 0u;
    mIoActive = 0u;
    mOutStreamActive = 1u;
    mInStreamActive = 0u;
    mStreamActiveSeen = 0u;
    mStartCount = 0u;
    mStopCount = 0u;
    mVolCount = 0u;
    return IOAudio2Device::init(dictionary);
}

void EldenAudioDevice::configureHooks(const EldenAudioDeviceHooks *hooks)
{
    if (hooks) {
        mHooks = *hooks;
        mInStreamActive = hooks->enable_input ? 1u : 0u;
    }
}

IOWorkLoop *EldenAudioDevice::getWorkLoop() const
{
    return mWorkLoop;
}

bool EldenAudioDevice::start(IOService *provider)
{
    mWorkLoop = IOWorkLoop::workLoop();
    if (!mWorkLoop) {
        printf("ELDEN-AUDIO-DEV: workLoop alloc failed\n");
        return false;
    }

    mOutputRing = IOBufferMemoryDescriptor::withOptions(
        (IOOptionBits)kIOMemoryKernelUserShared | (IOOptionBits)kIODirectionInOut,
        ELDEN_AUD_RING_BYTES,
        page_size);
    if (!mOutputRing || !mOutputRing->getBytesNoCopy()) {
        printf("ELDEN-AUDIO-DEV: output ring alloc failed\n");
        OSSafeReleaseNULL(mOutputRing);
        OSSafeReleaseNULL(mWorkLoop);
        return false;
    }
    (void)mOutputRing->prepare(kIODirectionInOut);
    memset(mOutputRing->getBytesNoCopy(), 0, ELDEN_AUD_RING_BYTES);

    if (mHooks.enable_input) {
        mInputRing = IOBufferMemoryDescriptor::withOptions(
            (IOOptionBits)kIOMemoryKernelUserShared | (IOOptionBits)kIODirectionInOut,
            ELDEN_AUD_RING_BYTES,
            page_size);
        if (!mInputRing || !mInputRing->getBytesNoCopy()) {
            printf("ELDEN-AUDIO-DEV: input ring alloc failed\n");
            OSSafeReleaseNULL(mInputRing);
            mOutputRing->complete(kIODirectionInOut);
            OSSafeReleaseNULL(mOutputRing);
            OSSafeReleaseNULL(mWorkLoop);
            return false;
        }
        (void)mInputRing->prepare(kIODirectionInOut);
        memset(mInputRing->getBytesNoCopy(), 0, ELDEN_AUD_RING_BYTES);
    }

    /* Publish ALL IORegistry properties BEFORE IOAudio2Device::start(provider), because
     * IOAudio2Device::start() reads "device UID" for setupIOReporter() and calls registerService(0)!
     * VirtualAudio.plugin Device_USB_Aspen factory queries custom HAL property 'lcID' (0x6c634944)
     * BEFORE calling PhysicalDevice::PhysicalDevice() -> TakeHogMode('oink') -> IOServiceOpen(),
     * and parses trailing ':VID:PID' hex fields from "model UID"! */
    setProperty("device UID", "EldenAudioSpeakers");
    setProperty("model UID", "AppleUSBAudioEngine:Lenovo:EldenSpeakers:17ef:0001");
    setProperty("device name", "Legion Y700 Speakers");
    setProperty("device manufacturer", "Lenovo");
    setProperty("transport type", 0x75736220u, 32u);     /* 'usb ' -> Device_USB_Aspen */
    setProperty("locationID", 0x01000000u, 32u);         /* CFNumber for 'lcID' custom property */
    if (OSArray *customProps = OSArray::withCapacity(1)) {
        if (OSDictionary *lcProp = OSDictionary::withCapacity(4)) {
            setU32(lcProp, "property selector", 0x6c634944u); /* 'lcID' */
            setU32(lcProp, "property scope",    0x676c6f62u); /* 'glob' */
            setU32(lcProp, "property element",  0u);
            if (OSString *rk = OSString::withCStringNoCopy("locationID")) {
                lcProp->setObject("registry key", rk);
                rk->release();
            }
            customProps->setObject(lcProp);
            lcProp->release();
        }
        setProperty("custom property info", customProps);
        customProps->release();
    }
    setProperty("clock domain", 1u, 32u);
    setProperty("sample rate", kRate48kQ32_32, 64u);     /* Q32.32 fixed-point 48 kHz */
    setProperty("io buffer frame size", ELDEN_AUD_RING_FRAMES, 32u);
    setProperty("output latency", 960u, 32u);            /* 20 ms (2 x 10 ms ADSP DMA periods) */
    setProperty("output safety offset", 1440u, 32u);     /* 30 ms (10 ms cushion ahead of 20 ms DMA read cursor) */
    setProperty("allows auto route", 1u, 32u);           /* OSNumber(32), NOT OSBoolean! */
    setProperty("is private", kOSBooleanFalse);
    setProperty("wants output trap", kOSBooleanFalse);

    if (OSArray *streams = makeStreams(ELDEN_AUD_STREAM_ID, 0x73706b72u /* 'spkr' */)) {
        setProperty("output streams", streams);
        streams->release();
    } else {
        goto fail_start;
    }
    if (OSArray *chLayout = makeStereoLayout()) {
        setProperty("output channel layout", chLayout);
        chLayout->release();
    }

    if (mHooks.enable_input) {
        /* Terminal type MUST be 'mic ' (0x6d696320) — NEVER 'hmic' (which triggers IsHeadphones()!). */
        setProperty("input latency", 960u, 32u);         /* 20 ms */
        setProperty("input safety offset", 960u, 32u);   /* 20 ms */
        setProperty("wants input trap", kOSBooleanFalse);
        if (OSArray *inStreams = makeStreams(ELDEN_AUD_IN_STREAM_ID, 0x6d696320u /* 'mic ' */)) {
            setProperty("input streams", inStreams);
            inStreams->release();
        } else {
            goto fail_start;
        }
        if (OSArray *inLayout = makeStereoLayout()) {
            setProperty("input channel layout", inLayout);
            inLayout->release();
        }
    }

    if (OSArray *ctrls = makeControls(mVolStep, mMuted != 0u)) {
        setProperty("controls", ctrls);
        ctrls->release();
    } else {
        goto fail_start;
    }

    /* IOAudio2Device::start() allocates mEngineStatusDesc (40 B) and calls registerService(0). */
    if (!IOAudio2Device::start(provider)) {
        printf("ELDEN-AUDIO-DEV: IOAudio2Device::start failed\n");
        goto fail_start;
    }

    {
        IOAudio2EngineStatus *es = getIOEngineStatus();
        if (es) {
            memset(es, 0, sizeof(*es));
            es->mTimeStampSeed = 1u;
            __asm__ volatile("dmb ish" ::: "memory");
        }
        printf("ELDEN-AUDIO-DEV: started outRing=%p inRing=%p(%uB) status=%p\n",
               mOutputRing->getBytesNoCopy(),
               mInputRing ? mInputRing->getBytesNoCopy() : nullptr,
               ELDEN_AUD_RING_BYTES, es);
    }
    return true;

fail_start:
    if (mInputRing) mInputRing->complete(kIODirectionInOut);
    OSSafeReleaseNULL(mInputRing);
    mOutputRing->complete(kIODirectionInOut);
    OSSafeReleaseNULL(mOutputRing);
    OSSafeReleaseNULL(mWorkLoop);
    return false;
}

void EldenAudioDevice::stop(IOService *provider)
{
    if (__atomic_load_n(&mIoActive, __ATOMIC_ACQUIRE)) {
        (void)stopIOEngine();
    }
    IOAudio2Device::stop(provider);
}

void EldenAudioDevice::free()
{
    if (mInputRing) mInputRing->complete(kIODirectionInOut);
    OSSafeReleaseNULL(mInputRing);
    if (mOutputRing) mOutputRing->complete(kIODirectionInOut);
    OSSafeReleaseNULL(mOutputRing);
    OSSafeReleaseNULL(mWorkLoop);
    IOAudio2Device::free();
}

IOReturn EldenAudioDevice::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    IOReturn ir = IOAudio2Device::newUserClient(owningTask, securityID, type, properties, handler);
    printf("ELDEN-AUDIO-DEV: newUC type=%u ir=%#x h=%p\n",
           (unsigned)type, (unsigned)ir, handler ? *handler : nullptr);
    return ir;
}

IOReturn EldenAudioDevice::startIOEngineWithFlags(uint32_t flags, uint64_t *outHostTime)
{
    printf("ELDEN-AUDIO-DEV: startIOWithFlags flags=%#x\n", (unsigned)flags);
    return IOAudio2Device::startIOEngineWithFlags(flags, outHostTime);
}

IOReturn EldenAudioDevice::clientMemoryForType(uint32_t type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    IOReturn ir = IOAudio2Device::clientMemoryForType(type, options, memory);
    printf("ELDEN-AUDIO-DEV: clientMem type=%#x ir=%#x opt=%#x len=%llu\n",
           (unsigned)type, (unsigned)ir, options ? (unsigned)*options : 0u,
           (memory && *memory) ? (unsigned long long)(*memory)->getLength() : 0ULL);
    return ir;
}

IOReturn EldenAudioDevice::setStreamActive(uint32_t streamID, uint32_t active)
{
    if (streamID == ELDEN_AUD_STREAM_ID) {
        __atomic_store_n(&mOutStreamActive, active ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_or_fetch(&mStreamActiveSeen, 1u, __ATOMIC_ACQ_REL);
    } else if (mHooks.enable_input && streamID == ELDEN_AUD_IN_STREAM_ID) {
        __atomic_store_n(&mInStreamActive, active ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_or_fetch(&mStreamActiveSeen, 2u, __ATOMIC_ACQ_REL);
    }
    if (mHooks.on_stream_active) {
        mHooks.on_stream_active(mHooks.ctx, streamID, active != 0u);
    }
    IOReturn ir = IOAudio2Device::setStreamActive(streamID, active);
    printf("ELDEN-AUDIO-DEV: streamActive id=%u active=%u ir=%#x\n",
           (unsigned)streamID, (unsigned)active, (unsigned)ir);
    return ir;
}

IOReturn EldenAudioDevice::startIOEngine()
{
    if (__atomic_exchange_n(&mIoActive, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return kIOReturnSuccess;
    }
    ++mStartCount;
    if (mOutputRing && mOutputRing->getBytesNoCopy()) {
        int16_t *p = static_cast<int16_t *>(mOutputRing->getBytesNoCopy());
        for (uint32_t i = 0; i < ELDEN_AUD_RING_FRAMES * 2u; ++i) p[i] = 1;
    }
    if (mInputRing && mInputRing->getBytesNoCopy()) {
        memset(mInputRing->getBytesNoCopy(), 0, ELDEN_AUD_RING_BYTES);
    }
    if (IOAudio2EngineStatus *es = getIOEngineStatus()) {
        uint64_t nextSeed = es->mTimeStampSeed + 1u;
        if (!nextSeed) nextSeed = 1u;
        es->mSampleTime = 0u;
        es->mHostTime = mach_absolute_time();
        es->mClientInputPosition = 0u;
        es->mClientOutputPosition = 0u;
        __asm__ volatile("dmb ish" ::: "memory");
        es->mTimeStampSeed = nextSeed;
        __asm__ volatile("dmb ish" ::: "memory");
    }
    int rc = mHooks.on_start_io ? mHooks.on_start_io(mHooks.ctx) : 0;
    if (rc != 0) {
        __atomic_store_n(&mIoActive, 0u, __ATOMIC_RELEASE);
        printf("ELDEN-AUDIO-DEV: startIO #%u hook fail rc=%d\n", mStartCount, rc);
        return kIOReturnIOError;
    }
    IOReturn ir = IOAudio2Device::startIOEngine();
    printf("ELDEN-AUDIO-DEV: startIO #%u ir=%#x vol=%u mute=%u\n",
           mStartCount, (unsigned)ir, mVolStep, mMuted);
    return ir;
}

IOReturn EldenAudioDevice::stopIOEngine()
{
    if (__atomic_exchange_n(&mIoActive, 0u, __ATOMIC_ACQ_REL) == 0u) {
        return kIOReturnSuccess;
    }
    ++mStopCount;
    IOReturn ir = IOAudio2Device::stopIOEngine();
    if (mHooks.on_stop_io) mHooks.on_stop_io(mHooks.ctx);
    printf("ELDEN-AUDIO-DEV: stopIO #%u ir=%#x\n", mStopCount, (unsigned)ir);
    return ir;
}

IOReturn EldenAudioDevice::setControlValue(uint32_t controlID, uint32_t value, uint32_t *outValue)
{
    if (controlID == ELDEN_AUD_CTRL_VOL_ID) {
        if (value > ELDEN_AUD_VOL_STEPS) value = ELDEN_AUD_VOL_STEPS;
        __atomic_store_n(&mVolStep, value, __ATOMIC_RELEASE);
        if (outValue) *outValue = value;
        ++mVolCount;
        if (mVolCount <= 8u || (mVolCount % 16u) == 0u) {
            printf("ELDEN-AUDIO-DEV: vol=%u/%u mute=%u (#%u)\n",
                   value, ELDEN_AUD_VOL_STEPS, mMuted, mVolCount);
        }
        if (mHooks.on_volume) {
            mHooks.on_volume(mHooks.ctx, value, ELDEN_AUD_VOL_STEPS, __atomic_load_n(&mMuted, __ATOMIC_ACQUIRE) != 0u);
        }
        if (OSArray *ctrls = makeControls(value, __atomic_load_n(&mMuted, __ATOMIC_ACQUIRE) != 0u)) {
            setProperty("controls", ctrls);
            ctrls->release();
        }
        sendSingleNotification(0x6374726cu /* 'ctrl' */, controlID, value, 0u, 0u, 0u);
        return kIOReturnSuccess;
    }
    if (controlID == ELDEN_AUD_CTRL_MUTE_ID) {
        uint32_t mv = value ? 1u : 0u;
        __atomic_store_n(&mMuted, mv, __ATOMIC_RELEASE);
        if (outValue) *outValue = mv;
        printf("ELDEN-AUDIO-DEV: mute=%u vol=%u/%u\n", mv, mVolStep, ELDEN_AUD_VOL_STEPS);
        if (mHooks.on_volume) {
            mHooks.on_volume(mHooks.ctx, __atomic_load_n(&mVolStep, __ATOMIC_ACQUIRE), ELDEN_AUD_VOL_STEPS, mv != 0u);
        }
        if (OSArray *ctrls = makeControls(__atomic_load_n(&mVolStep, __ATOMIC_ACQUIRE), mv != 0u)) {
            setProperty("controls", ctrls);
            ctrls->release();
        }
        sendSingleNotification(0x6374726cu /* 'ctrl' */, controlID, mv, 0u, 0u, 0u);
        return kIOReturnSuccess;
    }
    if (outValue) *outValue = value;
    return kIOReturnUnsupported;
}

IOReturn EldenAudioDevice::handleConfigChange(IOAudio2Notification *notif, uint64_t size)
{
    IOReturn ir = IOAudio2Device::handleConfigChange(notif, size);
    printf("ELDEN-AUDIO-DEV: cfgChange msg=%#x obj=%#x sz=%llu ir=%#x\n",
           notif ? notif->mMessageID : 0u, notif ? notif->mObjectID : 0u,
           (unsigned long long)size, (unsigned)ir);
    return ir;
}

IOReturn EldenAudioDevice::opaque188_327037(uint64_t *q32_32Rate, uint64_t size)
{
    IOReturn ir = (size == 8u && q32_32Rate && *q32_32Rate == kRate48kQ32_32)
        ? kIOReturnSuccess : kIOReturnBadArgument;
    printf("ELDEN-AUDIO-DEV: setRate rate=%llu sz=%llu ir=%#x\n",
           q32_32Rate ? (unsigned long long)(*q32_32Rate >> 32) : 0ULL,
           (unsigned long long)size, (unsigned)ir);
    return ir;
}

IOReturn EldenAudioDevice::requestStreamFormatChange(uint32_t streamID, IOAudio2Format *fmt, uint64_t size)
{
    const bool idOk = (streamID == ELDEN_AUD_STREAM_ID) ||
                      (mHooks.enable_input && streamID == ELDEN_AUD_IN_STREAM_ID);
    IOReturn ir = (idOk && size == sizeof(IOAudio2Format) && fmt &&
        fmt->mSampleRateQ32_32 == kRate48kQ32_32 &&
        fmt->mFormatID == 0x6c70636du &&
        fmt->mChannelsPerFrame == 2u &&
        fmt->mBitsPerChannel == 16u) ? kIOReturnSuccess : kIOReturnBadArgument;
    printf("ELDEN-AUDIO-DEV: fmtChange id=%u sz=%llu fmt=%#x ch=%u bits=%u ir=%#x\n",
           (unsigned)streamID, (unsigned long long)size,
           fmt ? fmt->mFormatID : 0u, fmt ? fmt->mChannelsPerFrame : 0u,
           fmt ? fmt->mBitsPerChannel : 0u, (unsigned)ir);
    return ir;
}

IOReturn EldenAudioDevice::getIOBufferForStream(uint32_t streamID, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    IOBufferMemoryDescriptor *ring = nullptr;
    if (streamID == ELDEN_AUD_STREAM_ID) {
        ring = mOutputRing;
    } else if (mHooks.enable_input && streamID == ELDEN_AUD_IN_STREAM_ID) {
        ring = mInputRing;
    }
    if (!ring || !memory) {
        printf("ELDEN-AUDIO-DEV: getIOBuffer id=%u NOT_FOUND\n", (unsigned)streamID);
        return kIOReturnNotFound;
    }
    if (options) *options = kIOMapAnywhere;
    ring->retain();
    *memory = ring;
    printf("ELDEN-AUDIO-DEV: getIOBuffer id=%u OK len=%llu\n",
           (unsigned)streamID, (unsigned long long)ring->getLength());
    return kIOReturnSuccess;
}

int16_t *EldenAudioDevice::ringPcm() const
{
    return (mOutputRing && mOutputRing->getBytesNoCopy())
        ? static_cast<int16_t *>(mOutputRing->getBytesNoCopy())
        : nullptr;
}

int16_t *EldenAudioDevice::inRingPcm() const
{
    return (mInputRing && mInputRing->getBytesNoCopy())
        ? static_cast<int16_t *>(mInputRing->getBytesNoCopy())
        : nullptr;
}

void EldenAudioDevice::updateStatus(uint64_t sampleTime, uint64_t hostTime, bool bumpSeed)
{
    IOAudio2EngineStatus *es = getIOEngineStatus();
    if (!es) return;
    if (bumpSeed) {
        uint64_t nextSeed = es->mTimeStampSeed + 1u;
        if (!nextSeed) nextSeed = 1u;
        es->mTimeStampSeed = nextSeed;
        __asm__ volatile("dmb ish" ::: "memory");
    }
    es->mSampleTime = sampleTime;
    es->mHostTime = hostTime;
    __asm__ volatile("dmb ish" ::: "memory");
}

void EldenAudioDevice::getVol(uint32_t *step, bool *muted) const
{
    if (step)  *step  = __atomic_load_n(&mVolStep, __ATOMIC_ACQUIRE);
    if (muted) *muted = (__atomic_load_n(&mMuted, __ATOMIC_ACQUIRE) != 0u);
}

void EldenAudioDevice::streamActive(bool *outActive, bool *inActive) const
{
    if (!mHooks.enable_input) {
        if (outActive) *outActive = true;
        if (inActive)  *inActive  = false;
        return;
    }
    uint32_t seen = __atomic_load_n(&mStreamActiveSeen, __ATOMIC_ACQUIRE);
    bool oa = (seen & 1u) ? (__atomic_load_n(&mOutStreamActive, __ATOMIC_ACQUIRE) != 0u) : true;
    bool ia = (seen & 2u) ? (__atomic_load_n(&mInStreamActive, __ATOMIC_ACQUIRE) != 0u) : true;
    if (outActive) *outActive = oa;
    if (inActive)  *inActive  = ia;
}

uint64_t EldenAudioDevice::clientOutPos() const
{
    const IOAudio2EngineStatus *es = getIOEngineStatus();
    return es ? __atomic_load_n(&es->mClientOutputPosition, __ATOMIC_ACQUIRE) : 0u;
}

uint64_t EldenAudioDevice::clientInPos() const
{
    const IOAudio2EngineStatus *es = getIOEngineStatus();
    return es ? __atomic_load_n(&es->mClientInputPosition, __ATOMIC_ACQUIRE) : 0u;
}

/* ---------------- C Bridge for EldenAudioProbe.cpp ---------------- */

extern "C" int elden_audio_device_publish(const EldenAudioDeviceHooks *hooks, EldenAudioDeviceState *out_state)
{
    if (out_state) memset(out_state, 0, sizeof(*out_state));
    if (gAudioDev) {
        if (out_state) { out_state->registered = out_state->created = out_state->attached = out_state->started = 1; }
        return 0;
    }

    static bool gRegistered = false;
    if (!gRegistered) {
        kern_return_t krc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudio2Family");
        const OSSymbol *symDev = OSSymbol::withCStringNoCopy("IOAudio2Device");
        const OSSymbol *symUc  = OSSymbol::withCStringNoCopy("IOAudio2DeviceUserClient");
        const OSMetaClass *ioa2Mc = symDev ? OSMetaClass::getMetaClassWithName(symDev) : nullptr;
        const OSMetaClass *ucMc   = symUc  ? OSMetaClass::getMetaClassWithName(symUc)  : nullptr;
        OSSafeReleaseNULL(symUc);
        OSSafeReleaseNULL(symDev);
        printf("ELDEN-AUDIO-DEV: load IOAudio2Family krc=%#x ioa2Mc=%p(exp=%p) ucMc=%p\n",
               (unsigned)krc, ioa2Mc, (const void *)&IOAudio2Device::gMetaClass, ucMc);
        if (krc != kOSReturnSuccess || ioa2Mc != &IOAudio2Device::gMetaClass || !ucMc) {
            return -10;
        }
        void *ctx = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!ctx) return -1;
        __GLOBAL__sub_I_EldenAudioDevice_cpp_trampoline();
        IOReturn pr = OSMetaClass::postModLoad(ctx);
        if (pr != kIOReturnSuccess) return -2;
        gRegistered = true;
    }
    if (out_state) out_state->registered = 1;

    IOService *resources = IOService::getResourceService();
    if (!resources) return -3;

    EldenAudioDevice *dev = OSTypeAlloc(EldenAudioDevice);
    if (!dev) return -4;
    if (!dev->metaCast("IOAudio2Device")) {
        printf("ELDEN-AUDIO-DEV: metaCast(IOAudio2Device) FAILED\n");
        dev->release();
        return -11;
    }
    if (!dev->init(nullptr)) {
        dev->release();
        return -5;
    }
    dev->configureHooks(hooks);
    if (out_state) out_state->created = 1;

    if (!dev->attach(resources)) {
        dev->release();
        return -6;
    }
    if (out_state) out_state->attached = 1;

    if (!dev->start(resources)) {
        dev->detach(resources);
        dev->release();
        return -7;
    }
    if (out_state) out_state->started = 1;
    gAudioDev = dev;
    return 0;
}

extern "C" int16_t *elden_audio_device_ring_pcm(uint32_t *out_ring_frames)
{
    if (out_ring_frames) *out_ring_frames = ELDEN_AUD_RING_FRAMES;
    return gAudioDev ? gAudioDev->ringPcm() : nullptr;
}

extern "C" int16_t *elden_audio_device_in_ring_pcm(uint32_t *out_ring_frames)
{
    if (out_ring_frames) *out_ring_frames = ELDEN_AUD_RING_FRAMES;
    return gAudioDev ? gAudioDev->inRingPcm() : nullptr;
}

extern "C" void elden_audio_device_update_status(uint64_t sample_time, uint64_t host_time, bool bump_seed)
{
    if (gAudioDev) gAudioDev->updateStatus(sample_time, host_time, bump_seed);
}

extern "C" void elden_audio_device_get_vol(uint32_t *raw_step, bool *muted)
{
    if (gAudioDev) gAudioDev->getVol(raw_step, muted);
    else { if (raw_step) *raw_step = 128u; if (muted) *muted = false; }
}

extern "C" void elden_audio_device_stream_active(bool *out_active, bool *in_active)
{
    if (gAudioDev) gAudioDev->streamActive(out_active, in_active);
    else { if (out_active) *out_active = true; if (in_active) *in_active = false; }
}

extern "C" uint64_t elden_audio_device_client_pos(void)
{
    return gAudioDev ? gAudioDev->clientOutPos() : 0u;
}

extern "C" uint64_t elden_audio_device_client_in_pos(void)
{
    return gAudioDev ? gAudioDev->clientInPos() : 0u;
}

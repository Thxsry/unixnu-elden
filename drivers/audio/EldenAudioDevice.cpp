/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Native Built-In IOAudio2Device subclass for TB322FC Dual AW88461 Stereo Speakers +
 * WCD9395 Dual Analog Microphones on iPadOS 27.2.1 (24B156).
 *
 * Compiled with -fno-sanitize=signed-integer-overflow; __DATA,__mod_init_func is stripped and
 * __GLOBAL__sub_I_EldenAudioDevice.cpp is globalized for explicit preModLoad/postModLoad registration
 * (identical to EldenButtonsService.cpp & EldenTouchService.cpp).
 *
 * Single OSMetaClass instantiated up to twice (zero extra __DATA):
 *   1. "Speaker"    (transport 'bltn', stream 'spkr', 2ch 48k S16LE, 'vlme'+'mute' controls)
 *      -> VirtualAudio.plugin Device_Speaker_Aspen on ProductID 0xc5 (2ch, no SpeakerProtection!)
 *   2. "DigitalMic" (transport 'bltn', stream 'imic', 2ch 48k S16LE)
 *      -> VirtualAudio.plugin Device_DigitalMic_Aspen on ProductID 0xc5 -> BuiltInMic ('pmbi')! */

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

static OSDictionary *makeSelectorItem(uint32_t fourcc, const char *name)
{
    OSDictionary *it = OSDictionary::withCapacity(3);
    if (!it) return nullptr;
    setU32(it, "value", fourcc);
    if (OSString *s = OSString::withCString(name)) {
        it->setObject("name", s);
        s->release();
    }
    return it;
}

/* Native 'slct'/'dsrc' multi-selector control for DigitalMic matching IOAudio2Family
 * createMultiSelectorControl (0xfffffe000a0d6a68) and VirtualAudio.plugin
 * Device_DigitalMic_Aspen + BuiltInMicDatabase(0xc5) (2 physical mics: 'imic' + 'smic'). */
static OSArray *makeMicControls(const uint32_t *active, uint32_t activeCount)
{
    OSArray *ctrls = OSArray::withCapacity(1);
    OSDictionary *dsrc = OSDictionary::withCapacity(10);
    OSArray *sels = OSArray::withCapacity(2);
    OSArray *vals = OSArray::withCapacity(activeCount ? activeCount : 2u);
    OSDictionary *imic = makeSelectorItem(0x696d6963u /* 'imic' */, "Top Microphone");
    OSDictionary *smic = makeSelectorItem(0x736d6963u /* 'smic' */, "Back Microphone");
    if (!ctrls || !dsrc || !sels || !vals || !imic || !smic) {
        OSSafeReleaseNULL(smic); OSSafeReleaseNULL(imic);
        OSSafeReleaseNULL(vals); OSSafeReleaseNULL(sels);
        OSSafeReleaseNULL(dsrc); OSSafeReleaseNULL(ctrls);
        return nullptr;
    }

    sels->setObject(imic);
    imic->release();
    sels->setObject(smic);
    smic->release();

    for (uint32_t i = 0; i < activeCount; ++i) {
        if (OSNumber *n = OSNumber::withNumber(active[i], 32u)) {
            vals->setObject(n);
            n->release();
        }
    }

    setU32(dsrc, "control ID", ELDEN_AUD_CTRL_MIC_SRC_ID);
    setU32(dsrc, "base class", 0x736c6374u);    /* 'slct' */
    setU32(dsrc, "class", 0x64737263u);         /* 'dsrc' */
    setU32(dsrc, "scope", 0x696e7074u);         /* 'inpt' */
    setU32(dsrc, "element", 0u);
    dsrc->setObject("read only", kOSBooleanFalse);
    dsrc->setObject("multi-selector", kOSBooleanTrue);
    dsrc->setObject("selectors", sels);
    sels->release();
    dsrc->setObject("value", vals);
    vals->release();

    ctrls->setObject(dsrc);
    dsrc->release();
    return ctrls;
}

} // namespace

class EldenAudioDevice : public IOAudio2Device {
    OSDeclareDefaultStructors(EldenAudioDevice)

public:
    enum Role : uint32_t {
        kRoleSpeaker = 0u,
        kRoleMic     = 1u,
    };

private:
    IOWorkLoop *mWorkLoop;
    IOBufferMemoryDescriptor *mRing;
    EldenAudioDeviceHooks mHooks;
    Role mRole;
    volatile uint32_t mVolStep;
    volatile uint32_t mMuted;
    volatile uint32_t mIoActive;
    uint32_t mMicSrcs[2];
    uint32_t mMicSrcCount;
    uint32_t mStartCount;
    uint32_t mStopCount;
    uint32_t mVolCount;

    const char *tag() const { return mRole == kRoleMic ? "MIC" : "SPK"; }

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
    IOReturn opaque184_98859(void *inBuf, void *outBuf, uint64_t inSize, uint64_t *outSize) override;
    IOReturn handleConfigChange(IOAudio2Notification *notif, uint64_t size) override;
    IOReturn opaque188_327037(uint64_t *q32_32Rate, uint64_t size) override;
    IOReturn requestStreamFormatChange(uint32_t streamID, IOAudio2Format *fmt, uint64_t size) override;
    IOReturn setStreamActive(uint32_t streamID, uint32_t active) override;
    IOReturn getIOBufferForStream(uint32_t streamID, IOOptionBits *options, IOMemoryDescriptor **memory) override;

    void configure(Role role, const EldenAudioDeviceHooks *hooks);
    int16_t *ringPcm() const;
    void updateStatus(uint64_t sampleTime, uint64_t hostTime, bool bumpSeed);
    void getVol(uint32_t *step, bool *muted) const;
    uint64_t clientOutPos() const;
    uint64_t clientInPos() const;
    uint32_t micSource() const;
};

OSDefineMetaClassAndStructors(EldenAudioDevice, IOAudio2Device)

static EldenAudioDevice *gSpeakerDev = nullptr;
static EldenAudioDevice *gMicDev     = nullptr;

bool EldenAudioDevice::init(OSDictionary *dictionary)
{
    mWorkLoop = nullptr;
    mRing = nullptr;
    memset(&mHooks, 0, sizeof(mHooks));
    mRole = kRoleSpeaker;
    mVolStep = 128u; /* -12 dB default on -36..0 dB range map */
    mMuted = 0u;
    mIoActive = 0u;
    mMicSrcs[0] = 0x696d6963u; /* 'imic' */
    mMicSrcs[1] = 0x736d6963u; /* 'smic' */
    mMicSrcCount = 2u;
    mStartCount = 0u;
    mStopCount = 0u;
    mVolCount = 0u;
    return IOAudio2Device::init(dictionary);
}

void EldenAudioDevice::configure(Role role, const EldenAudioDeviceHooks *hooks)
{
    mRole = role;
    if (hooks) mHooks = *hooks;
}

IOWorkLoop *EldenAudioDevice::getWorkLoop() const
{
    return mWorkLoop;
}

bool EldenAudioDevice::start(IOService *provider)
{
    mWorkLoop = IOWorkLoop::workLoop();
    if (!mWorkLoop) {
        printf("ELDEN-AUDIO-DEV[%s]: workLoop alloc failed\n", tag());
        return false;
    }

    mRing = IOBufferMemoryDescriptor::withOptions(
        (IOOptionBits)kIOMemoryKernelUserShared | (IOOptionBits)kIODirectionInOut,
        ELDEN_AUD_RING_BYTES,
        page_size);
    if (!mRing || !mRing->getBytesNoCopy()) {
        printf("ELDEN-AUDIO-DEV[%s]: ring alloc failed\n", tag());
        OSSafeReleaseNULL(mRing);
        OSSafeReleaseNULL(mWorkLoop);
        return false;
    }
    (void)mRing->prepare(kIODirectionInOut);
    memset(mRing->getBytesNoCopy(), 0, ELDEN_AUD_RING_BYTES);

    /* Publish ALL IORegistry properties BEFORE IOAudio2Device::start(provider), because
     * IOAudio2Device::start() reads "device UID" for setupIOReporter() and calls registerService(0)!
     * VirtualAudio.plugin DeviceFactory matches transport='bltn' + device UID="Speaker" ->
     * Device_Speaker_Aspen (2ch stereo, no SpeakerProtection on ProductID 0xc5, hardware 'outp'
     * volume/mute) and device UID="DigitalMic" -> Device_DigitalMic_Aspen ('imic' <-> 'pmbi'
     * BuiltInMic in AVAudioSession.availableInputs). */
    setProperty("transport type", 0x626c746eu, 32u);     /* 'bltn' */
    setProperty("device manufacturer", "Lenovo");
    setProperty("clock domain", 1u, 32u);
    setProperty("sample rate", kRate48kQ32_32, 64u);     /* Q32.32 fixed-point 48 kHz */
    setProperty("io buffer frame size", ELDEN_AUD_RING_FRAMES, 32u);
    setProperty("allows auto route", 1u, 32u);           /* OSNumber(32), NOT OSBoolean! */
    setProperty("is private", kOSBooleanFalse);

    if (mRole == kRoleSpeaker) {
        setProperty("device UID", "Speaker");
        setProperty("model UID", "Speaker");
        setProperty("device name", "Speaker");
        setProperty("output latency", 960u, 32u);        /* 20 ms (2 x 10 ms ADSP DMA periods) */
        setProperty("output safety offset", 1440u, 32u); /* 30 ms */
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
        if (OSArray *ctrls = makeControls(mVolStep, mMuted != 0u)) {
            setProperty("controls", ctrls);
            ctrls->release();
        } else {
            goto fail_start;
        }
    } else {
        setProperty("device UID", "DigitalMic");
        setProperty("model UID", "DigitalMic");
        setProperty("device name", "Microphone");
        setProperty("input latency", 960u, 32u);         /* 20 ms */
        setProperty("input safety offset", 960u, 32u);   /* 20 ms */
        setProperty("wants input trap", kOSBooleanFalse);

        /* Terminal type 'imic' (0x696d6963) maps directly to 'pmbi' (BuiltInMic) in Device_DigitalMic_Aspen! */
        if (OSArray *inStreams = makeStreams(ELDEN_AUD_IN_STREAM_ID, 0x696d6963u /* 'imic' */)) {
            setProperty("input streams", inStreams);
            inStreams->release();
        } else {
            goto fail_start;
        }
        if (OSArray *inLayout = makeStereoLayout()) {
            setProperty("input channel layout", inLayout);
            inLayout->release();
        }
        if (OSArray *ctrls = makeMicControls(mMicSrcs, mMicSrcCount)) {
            setProperty("controls", ctrls);
            ctrls->release();
        } else {
            goto fail_start;
        }
    }

    /* IOAudio2Device::start() allocates mEngineStatusDesc (40 B) and calls registerService(0). */
    if (!IOAudio2Device::start(provider)) {
        printf("ELDEN-AUDIO-DEV[%s]: IOAudio2Device::start failed\n", tag());
        goto fail_start;
    }

    {
        IOAudio2EngineStatus *es = getIOEngineStatus();
        if (es) {
            memset(es, 0, sizeof(*es));
            es->mTimeStampSeed = 1u;
            __asm__ volatile("dmb ish" ::: "memory");
        }
        printf("ELDEN-AUDIO-DEV[%s]: started bltn ring=%p(%uB) status=%p\n",
               tag(), mRing->getBytesNoCopy(), ELDEN_AUD_RING_BYTES, es);
    }
    return true;

fail_start:
    mRing->complete(kIODirectionInOut);
    OSSafeReleaseNULL(mRing);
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
    if (mRing) mRing->complete(kIODirectionInOut);
    OSSafeReleaseNULL(mRing);
    OSSafeReleaseNULL(mWorkLoop);
    IOAudio2Device::free();
}

IOReturn EldenAudioDevice::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    IOReturn ir = IOAudio2Device::newUserClient(owningTask, securityID, type, properties, handler);
    printf("ELDEN-AUDIO-DEV[%s]: newUC type=%u ir=%#x h=%p\n",
           tag(), (unsigned)type, (unsigned)ir, handler ? *handler : nullptr);
    return ir;
}

IOReturn EldenAudioDevice::startIOEngineWithFlags(uint32_t flags, uint64_t *outHostTime)
{
    printf("ELDEN-AUDIO-DEV[%s]: startIOWithFlags flags=%#x\n", tag(), (unsigned)flags);
    return IOAudio2Device::startIOEngineWithFlags(flags, outHostTime);
}

IOReturn EldenAudioDevice::clientMemoryForType(uint32_t type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    IOReturn ir = IOAudio2Device::clientMemoryForType(type, options, memory);
    printf("ELDEN-AUDIO-DEV[%s]: clientMem type=%#x ir=%#x opt=%#x len=%llu\n",
           tag(), (unsigned)type, (unsigned)ir, options ? (unsigned)*options : 0u,
           (memory && *memory) ? (unsigned long long)(*memory)->getLength() : 0ULL);
    return ir;
}

IOReturn EldenAudioDevice::setStreamActive(uint32_t streamID, uint32_t active)
{
    IOReturn ir = IOAudio2Device::setStreamActive(streamID, active);
    printf("ELDEN-AUDIO-DEV[%s]: streamActive id=%u active=%u ir=%#x\n",
           tag(), (unsigned)streamID, (unsigned)active, (unsigned)ir);
    return ir;
}

IOReturn EldenAudioDevice::startIOEngine()
{
    if (__atomic_exchange_n(&mIoActive, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return kIOReturnSuccess;
    }
    ++mStartCount;
    if (mRing && mRing->getBytesNoCopy()) {
        if (mRole == kRoleSpeaker) {
            int16_t *p = static_cast<int16_t *>(mRing->getBytesNoCopy());
            for (uint32_t i = 0; i < ELDEN_AUD_RING_FRAMES * 2u; ++i) p[i] = 1;
        } else {
            memset(mRing->getBytesNoCopy(), 0, ELDEN_AUD_RING_BYTES);
        }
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
    int (*fn)(void *) = (mRole == kRoleMic) ? mHooks.on_in_start_io : mHooks.on_start_io;
    int rc = fn ? fn(mHooks.ctx) : 0;
    if (rc != 0) {
        __atomic_store_n(&mIoActive, 0u, __ATOMIC_RELEASE);
        printf("ELDEN-AUDIO-DEV[%s]: startIO #%u hook fail rc=%d\n", tag(), mStartCount, rc);
        return kIOReturnIOError;
    }
    IOReturn ir = IOAudio2Device::startIOEngine();
    printf("ELDEN-AUDIO-DEV[%s]: startIO #%u ir=%#x vol=%u mute=%u\n",
           tag(), mStartCount, (unsigned)ir, mVolStep, mMuted);
    return ir;
}

IOReturn EldenAudioDevice::stopIOEngine()
{
    if (__atomic_exchange_n(&mIoActive, 0u, __ATOMIC_ACQ_REL) == 0u) {
        return kIOReturnSuccess;
    }
    ++mStopCount;
    IOReturn ir = IOAudio2Device::stopIOEngine();
    void (*fn)(void *) = (mRole == kRoleMic) ? mHooks.on_in_stop_io : mHooks.on_stop_io;
    if (fn) fn(mHooks.ctx);
    printf("ELDEN-AUDIO-DEV[%s]: stopIO #%u ir=%#x\n", tag(), mStopCount, (unsigned)ir);
    return ir;
}

IOReturn EldenAudioDevice::setControlValue(uint32_t controlID, uint32_t value, uint32_t *outValue)
{
    if (mRole == kRoleSpeaker && controlID == ELDEN_AUD_CTRL_VOL_ID) {
        if (value > ELDEN_AUD_VOL_STEPS) value = ELDEN_AUD_VOL_STEPS;
        __atomic_store_n(&mVolStep, value, __ATOMIC_RELEASE);
        if (outValue) *outValue = value;
        ++mVolCount;
        if (mVolCount <= 8u || (mVolCount % 16u) == 0u) {
            printf("ELDEN-AUDIO-DEV[SPK]: vol=%u/%u mute=%u (#%u)\n",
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
    if (mRole == kRoleSpeaker && controlID == ELDEN_AUD_CTRL_MUTE_ID) {
        uint32_t mv = value ? 1u : 0u;
        __atomic_store_n(&mMuted, mv, __ATOMIC_RELEASE);
        if (outValue) *outValue = mv;
        printf("ELDEN-AUDIO-DEV[SPK]: mute=%u vol=%u/%u\n", mv, mVolStep, ELDEN_AUD_VOL_STEPS);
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
    if (mRole == kRoleMic && controlID == ELDEN_AUD_CTRL_MIC_SRC_ID) {
        if (value != 0x696d6963u /* 'imic' */ && value != 0x736d6963u /* 'smic' */)
            return kIOReturnBadArgument;
        mMicSrcs[0] = value;
        mMicSrcCount = 1u;
        if (outValue) *outValue = value;
        printf("ELDEN-AUDIO-DEV[MIC]: setCtrl id=%u val=%#x\n", controlID, value);
        if (OSArray *ctrls = makeMicControls(mMicSrcs, mMicSrcCount)) {
            setProperty("controls", ctrls);
            ctrls->release();
        }
        sendSingleNotification(0x6376616cu /* 'cval' */, controlID, value, 0u, 0u, 0u);
        return kIOReturnSuccess;
    }
    if (outValue) *outValue = value;
    return kIOReturnUnsupported;
}

/* Slot 184 (setMultiControlValue, kIOUCStructIStructO):
 *   inBuf  = [uint32_t controlID, uint32_t val0, uint32_t val1, ...] (inSize = (1 + count) * 4)
 *   outBuf = [uint32_t val0, uint32_t val1, ...] (*outSize = count * 4) */
IOReturn EldenAudioDevice::opaque184_98859(void *inBuf, void *outBuf, uint64_t inSize, uint64_t *outSize)
{
    if (!inBuf || inSize < 8u || (inSize & 3u) != 0u)
        return kIOReturnBadArgument;
    const uint32_t *in = static_cast<const uint32_t *>(inBuf);
    const uint32_t controlID = in[0];
    const uint32_t count = static_cast<uint32_t>((inSize >> 2) - 1u);
    if (mRole != kRoleMic || controlID != ELDEN_AUD_CTRL_MIC_SRC_ID)
        return kIOReturnUnsupported;
    if (count == 0u || count > 2u)
        return kIOReturnBadArgument;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t v = in[1u + i];
        if (v != 0x696d6963u /* 'imic' */ && v != 0x736d6963u /* 'smic' */)
            return kIOReturnBadArgument;
    }
    for (uint32_t i = 0; i < count; ++i)
        mMicSrcs[i] = in[1u + i];
    mMicSrcCount = count;
    const uint64_t outBytes = static_cast<uint64_t>(count) * 4u;
    if (outBuf && outSize && *outSize >= outBytes) {
        memcpy(outBuf, in + 1u, static_cast<size_t>(outBytes));
        *outSize = outBytes;
    }
    printf("ELDEN-AUDIO-DEV[MIC]: setMultiCtrl id=%u n=%u v0=%#x v1=%#x\n",
           controlID, count, mMicSrcs[0], (count > 1u) ? mMicSrcs[1] : 0u);
    if (OSArray *ctrls = makeMicControls(mMicSrcs, mMicSrcCount)) {
        setProperty("controls", ctrls);
        ctrls->release();
    }
    sendSingleNotification(0x6376616cu /* 'cval' */, controlID, 0u, 0u, 0u, 0u);
    return kIOReturnSuccess;
}

IOReturn EldenAudioDevice::handleConfigChange(IOAudio2Notification *notif, uint64_t size)
{
    IOReturn ir = IOAudio2Device::handleConfigChange(notif, size);
    printf("ELDEN-AUDIO-DEV[%s]: cfgChange msg=%#x obj=%#x sz=%llu ir=%#x\n",
           tag(), notif ? notif->mMessageID : 0u, notif ? notif->mObjectID : 0u,
           (unsigned long long)size, (unsigned)ir);
    return ir;
}

IOReturn EldenAudioDevice::opaque188_327037(uint64_t *q32_32Rate, uint64_t size)
{
    IOReturn ir = (size == 8u && q32_32Rate && *q32_32Rate == kRate48kQ32_32)
        ? kIOReturnSuccess : kIOReturnBadArgument;
    printf("ELDEN-AUDIO-DEV[%s]: setRate rate=%llu sz=%llu ir=%#x\n",
           tag(), q32_32Rate ? (unsigned long long)(*q32_32Rate >> 32) : 0ULL,
           (unsigned long long)size, (unsigned)ir);
    return ir;
}

IOReturn EldenAudioDevice::requestStreamFormatChange(uint32_t streamID, IOAudio2Format *fmt, uint64_t size)
{
    const uint32_t expectId = (mRole == kRoleMic) ? ELDEN_AUD_IN_STREAM_ID : ELDEN_AUD_STREAM_ID;
    IOReturn ir = (streamID == expectId && size == sizeof(IOAudio2Format) && fmt &&
        fmt->mSampleRateQ32_32 == kRate48kQ32_32 &&
        fmt->mFormatID == 0x6c70636du &&
        fmt->mFormatFlags == 0xcu &&
        fmt->mBytesPerPacket == 4u &&
        fmt->mFramesPerPacket == 1u &&
        fmt->mBytesPerFrame == 4u &&
        fmt->mChannelsPerFrame == 2u &&
        fmt->mBitsPerChannel == 16u) ? kIOReturnSuccess : kIOReturnBadArgument;
    printf("ELDEN-AUDIO-DEV[%s]: fmtChange id=%u sz=%llu fmt=%#x flg=%#x bpf=%u ch=%u bits=%u ir=%#x\n",
           tag(), (unsigned)streamID, (unsigned long long)size,
           fmt ? fmt->mFormatID : 0u, fmt ? fmt->mFormatFlags : 0u, fmt ? fmt->mBytesPerFrame : 0u,
           fmt ? fmt->mChannelsPerFrame : 0u, fmt ? fmt->mBitsPerChannel : 0u, (unsigned)ir);
    return ir;
}

IOReturn EldenAudioDevice::getIOBufferForStream(uint32_t streamID, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    const uint32_t expectId = (mRole == kRoleMic) ? ELDEN_AUD_IN_STREAM_ID : ELDEN_AUD_STREAM_ID;
    if (streamID != expectId || !mRing || !memory) {
        printf("ELDEN-AUDIO-DEV[%s]: getIOBuffer id=%u NOT_FOUND\n", tag(), (unsigned)streamID);
        return kIOReturnNotFound;
    }
    if (options) *options = kIOMapAnywhere;
    mRing->retain();
    *memory = mRing;
    printf("ELDEN-AUDIO-DEV[%s]: getIOBuffer id=%u OK len=%llu\n",
           tag(), (unsigned)streamID, (unsigned long long)mRing->getLength());
    return kIOReturnSuccess;
}

int16_t *EldenAudioDevice::ringPcm() const
{
    return (mRing && mRing->getBytesNoCopy())
        ? static_cast<int16_t *>(mRing->getBytesNoCopy())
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

static int publishOne(IOService *resources, EldenAudioDevice::Role role,
                      const EldenAudioDeviceHooks *hooks, EldenAudioDevice **slot)
{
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
    dev->configure(role, hooks);
    if (!dev->attach(resources)) {
        dev->release();
        return -6;
    }
    if (!dev->start(resources)) {
        dev->detach(resources);
        dev->release();
        return -7;
    }
    *slot = dev;
    return 0;
}

extern "C" int elden_audio_device_publish(const EldenAudioDeviceHooks *hooks, EldenAudioDeviceState *out_state)
{
    if (out_state) memset(out_state, 0, sizeof(*out_state));
    if (!hooks || (!hooks->enable_speaker && !hooks->enable_input)) return -22;
    if ((hooks->enable_speaker && gSpeakerDev) || (hooks->enable_input && gMicDev)) {
        if (out_state) {
            out_state->registered = out_state->created = out_state->attached = 1;
            out_state->started = gSpeakerDev ? 1 : 0;
            out_state->mic_started = gMicDev ? 1 : 0;
        }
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

    int rc = 0;
    if (hooks->enable_speaker && !gSpeakerDev) {
        rc = publishOne(resources, EldenAudioDevice::kRoleSpeaker, hooks, &gSpeakerDev);
        if (rc != 0) return rc;
        if (out_state) { out_state->created = out_state->attached = out_state->started = 1; }
    }
    if (hooks->enable_input && !gMicDev) {
        rc = publishOne(resources, EldenAudioDevice::kRoleMic, hooks, &gMicDev);
        if (rc != 0) return rc;
        if (out_state) { out_state->created = out_state->attached = 1; out_state->mic_started = 1; }
    }
    return 0;
}

extern "C" int16_t *elden_audio_device_ring_pcm(uint32_t *out_ring_frames)
{
    if (out_ring_frames) *out_ring_frames = ELDEN_AUD_RING_FRAMES;
    return gSpeakerDev ? gSpeakerDev->ringPcm() : nullptr;
}

extern "C" int16_t *elden_audio_device_in_ring_pcm(uint32_t *out_ring_frames)
{
    if (out_ring_frames) *out_ring_frames = ELDEN_AUD_RING_FRAMES;
    return gMicDev ? gMicDev->ringPcm() : nullptr;
}

extern "C" void elden_audio_device_update_status(uint64_t sample_time, uint64_t host_time, bool bump_seed)
{
    if (gSpeakerDev) gSpeakerDev->updateStatus(sample_time, host_time, bump_seed);
}

extern "C" void elden_audio_device_update_in_status(uint64_t sample_time, uint64_t host_time, bool bump_seed)
{
    if (gMicDev) gMicDev->updateStatus(sample_time, host_time, bump_seed);
}

extern "C" void elden_audio_device_get_vol(uint32_t *raw_step, bool *muted)
{
    if (gSpeakerDev) gSpeakerDev->getVol(raw_step, muted);
    else { if (raw_step) *raw_step = 128u; if (muted) *muted = false; }
}

extern "C" uint64_t elden_audio_device_client_pos(void)
{
    return gSpeakerDev ? gSpeakerDev->clientOutPos() : 0u;
}

extern "C" uint64_t elden_audio_device_client_in_pos(void)
{
    return gMicDev ? gMicDev->clientInPos() : 0u;
}

uint32_t EldenAudioDevice::micSource() const
{
    const uint32_t cnt = __atomic_load_n(&mMicSrcCount, __ATOMIC_ACQUIRE);
    return (cnt == 1u) ? __atomic_load_n(&mMicSrcs[0], __ATOMIC_ACQUIRE) : 0u;
}

extern "C" uint32_t elden_audio_device_mic_source(void)
{
    return gMicDev ? gMicDev->micSource() : 0u;
}

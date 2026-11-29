// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compiled as part of NativeRamBlock.cpp so source storage initializes both
// metaclasses in its existing late initializer. Data retains its own class.
#include "EldenAppOSImage.h"

#include <IOKit/storage/IOMedia.h>
#include <pexpert/arm64/boot.h>
#include <sys/errno.h>

namespace appos = elden_appos;

class EldenAppOSBlock final : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(EldenAppOSBlock)
    const uint8_t *image = nullptr;

public:
    int loadStockImage(uint64_t physical);
    void free() override;
    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    char *getVendorString() override { return const_cast<char *>("Elden"); }
    char *getProductString() override { return const_cast<char *>("24B156 AppOS"); }
    char *getRevisionString() override { return const_cast<char *>("1.0"); }
    char *getAdditionalDeviceInfoString() override { return const_cast<char *>("Read-only AppOS"); }
    IOReturn reportBlockSize(UInt64 *value) override { *value = appos::blockBytes; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *value) override { *value = appos::blockCount - 1; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override
    {
        *present = image != nullptr;
        if (changed) {
            *changed = false;
        }
        return kIOReturnSuccess;
    }
    IOReturn doSynchronizeCache() override { return kIOReturnSuccess; }
    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64,
        IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors(EldenAppOSBlock, IOBlockStorageDevice)

static int readAppOSRange(uint64_t &physical)
{
    IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!map) {
        return ENOENT;
    }
    OSObject *property = map->getProperty("AppOS");
    OSData *data = OSDynamicCast(OSData, property);
    uint64_t range[2] = {};
    int error = ENOENT;
    if (property) {
        error = EINVAL;
        if (data && data->getLength() == sizeof(range)) {
            memcpy(range, data->getBytesNoCopy(), sizeof(range));
            error = 0;
        }
    }

    if (!error) {
        const auto *args = static_cast<const boot_args *>(PE_state.bootArgs);
        if (!args || args->physBase != gPhysBase || args->topOfKernelData < gPhysBase ||
            args->topOfKernelData - gPhysBase > gPhysSize ||
            !appos::validImageRange(range[0], range[1], gPhysBase, args->topOfKernelData)) {
            error = EINVAL;
        }
    }
    const char *const reserved[] = {"RAMDisk", "PackedRAMDisk", "TrustCache", "RootPolicies", "GpuAddon"};
    for (const char *key : reserved) {
        if (error) {
            break;
        }
        OSObject *otherProperty = map->getProperty(key);
        if (!otherProperty) {
            continue;
        }
        OSData *other = OSDynamicCast(OSData, otherProperty);
        uint64_t existing[2];
        if (!other || other->getLength() != sizeof(existing)) {
            error = EINVAL;
            break;
        }
        memcpy(existing, other->getBytesNoCopy(), sizeof(existing));
        if (appos::overlaps(range[0], range[1], existing[0], existing[1])) {
            error = EINVAL;
        }
    }
    map->release();
    if (!error) {
        physical = range[0];
    }
    return error;
}

int EldenAppOSBlock::loadStockImage(uint64_t physical)
{
    const auto *source = reinterpret_cast<const uint8_t *>(ml_static_ptovirt(physical));
    if (!source) {
        return EINVAL;
    }
    auto *copy = static_cast<uint8_t *>(IOMallocData(appos::imageBytes));
    if (!copy) {
        return ENOMEM;
    }
    // Authenticate the exact bytes this device will serve. The loader's
    // mapping is never exposed to the storage stack.
    memcpy(copy, source, appos::imageBytes);
    uint8_t digest[SHA384_DIGEST_LENGTH];
    SHA384_CTX hash;
    SHA384_Init(&hash);
    SHA384_Update(&hash, copy, appos::imageBytes);
    SHA384_Final(digest, &hash);
    if (!appos::matchesImageDigest(digest)) {
        IOFreeData(copy, appos::imageBytes);
        return EAUTH;
    }
    image = copy;
    return 0;
}

void EldenAppOSBlock::free()
{
    if (image) {
        IOFreeData(const_cast<uint8_t *>(image), appos::imageBytes);
    }
    IOBlockStorageDevice::free();
}

IOReturn EldenAppOSBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
    IOStorageAttributes *, IOStorageCompletion *completion)
{
    if (!buffer || !completion || !completion->action) {
        return kIOReturnBadArgument;
    }
    if (buffer->getDirection() != kIODirectionIn) {
        return kIOReturnNotWritable;
    }
    if (!image) {
        return kIOReturnNotReady;
    }
    if (!appos::validRead(block, count, buffer->getLength())) {
        return kIOReturnBadArgument;
    }
    const uint64_t bytes = count * appos::blockBytes;
    const auto actual = buffer->writeBytes(0, image + block * appos::blockBytes, bytes);
    completion->action(completion->target, completion->parameter,
        actual == bytes ? kIOReturnSuccess : kIOReturnIOError, actual);
    return kIOReturnSuccess;
}

// Created once by PID 1's kernel bootstrap. Keep an owning reference for
// the boot so APFS and any outstanding I/O have stable backing storage.
static EldenAppOSBlock *appOSDisk;

extern "C" int elden_appos_publish(void)
{
    if (appOSDisk) {
        return 0;
    }
    uint64_t physical = 0;
    int error = readAppOSRange(physical);
    if (error) {
        return error;
    }
    auto *disk = new EldenAppOSBlock;
    if (!disk) {
        return ENOMEM;
    }
    error = ENOMEM;
    if (disk->init(nullptr)) {
        error = disk->loadStockImage(physical);
        if (!error) {
            IOService *parent = IOService::getResourceService();
            error = ENODEV;
            if (parent && disk->attach(parent)) {
                if (disk->start(parent)) {
                    appOSDisk = disk;
                    disk->registerService();
                    return 0;
                }
                disk->detach(parent);
            }
        }
    }
    disk->release();
    return error;
}

static int selectAppOSVolume(dev_t &selected, char *path, size_t size)
{
    // Require a unique UUID in the registry as well as provenance from this
    // instance. A lookalike device cannot satisfy the ancestry check.
    OSDictionary *matching = IOService::serviceMatching("IOMedia");
    OSDictionary *properties = OSDictionary::withCapacity(1);
    OSString *uuid = OSString::withCString(appos::volumeUUID);
    const bool ready = matching && properties && uuid && properties->setObject("UUID", uuid) &&
        matching->setObject("IOPropertyMatch", properties);
    OSSafeReleaseNULL(uuid);
    OSSafeReleaseNULL(properties);
    OSIterator *iterator = ready ? IOService::getMatchingServices(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    if (!ready) {
        return ENOMEM;
    }
    if (!iterator) {
        return ENOENT;
    }

    int error = ENOENT;
    dev_t candidate = NODEV;
    char candidatePath[64] = {};
    while (OSObject *object = iterator->getNextObject()) {
        if (error != ENOENT) {
            error = EEXIST;
            break;
        }
        error = EAUTH;
        IOService *media = OSDynamicCast(IOService, object);
        if (!media || media->isInactive() ||
            media->getProperty(kIOMediaWritableKey) != kOSBooleanFalse) {
            continue;
        }
        IOService *provider = media->getProvider();
        for (unsigned depth = 0; provider && provider != appOSDisk && depth < 64; ++depth) {
            provider = provider->getProvider();
        }
        if (provider != appOSDisk) {
            continue;
        }
        OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
        OSNumber *majorNumber = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
        OSNumber *minorNumber = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
        if (!name || !name->getLength() || !majorNumber || !minorNumber ||
            majorNumber->unsigned64BitValue() > 255 || minorNumber->unsigned64BitValue() > 0xffffff) {
            error = EAGAIN; // APFS may publish the UUID before BSD attaches.
            continue;
        }
        if (name->getLength() >= sizeof(candidatePath) - 5 ||
            (path && (size < 6 || name->getLength() >= size - 5))) {
            continue;
        }
        candidate = makedev(majorNumber->unsigned32BitValue(), minorNumber->unsigned32BitValue());
        if (candidate == NODEV) {
            continue;
        }
        snprintf(candidatePath, sizeof(candidatePath), "/dev/%s", name->getCStringNoCopy());
        error = 0;
    }
    iterator->release();
    if (!error) {
        selected = candidate;
        if (path) {
            strlcpy(path, candidatePath, size);
        }
    }
    return error;
}

extern "C" int elden_appos_volume_device(dev_t *selected, char *path, size_t size)
{
    if (!appOSDisk || !selected || !path || !size) {
        return EINVAL;
    }
    // Registration and APFS probing are asynchronous. Allow up to 2 s.
    for (unsigned attempt = 0; attempt <= 100; ++attempt) {
        const int error = selectAppOSVolume(*selected, path, size);
        if (error != ENOENT && error != EAGAIN) {
            return error;
        }
        if (attempt < 100) {
            IOSleep(20);
        }
    }
    return ETIMEDOUT;
}

extern "C" int elden_appos_volume_authorized(dev_t actual)
{
    dev_t selected = NODEV;
    return appOSDisk && actual != NODEV && !selectAppOSVolume(selected, nullptr, 0) && actual == selected;
}

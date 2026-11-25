/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Owned IOBlockStorageDevice subclass for TB322FC microSD (SM8750P sdhc_2) on iPadOS 27.2.1 (24B156).
 *
 * Binary-verified 24B156 auto-mount contract (diskarbitrationd / userfsd LaunchEvents):
 *   - "Protocol Characteristics" = { "Physical Interconnect" = "PCI-Express",
 *                                    "Physical Interconnect Location" = "External" }
 *   - "Device Characteristics"   = { "Medium Type" = "Solid State" }
 *   - "Removable" = true, "Ejectable" = true
 *   - Fires kIOMessageMediaStateHasChanged (kIOMediaStateOnline / kIOMediaStateOffline) on hot-plug.
 *
 * ABI: inherits directly from source-built IOBlockStorageDevice (UniXNUBlockStorageDevice,
 * sizeof == 0x90, 190-slot arm64e PAC vtable) already linked by ShengSourceStorage in 24B156. */

#include "EldenSdBlockDevice.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <kern/locks.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void elden_sd_block_device_static_init(void) __asm__("__GLOBAL__sub_I_EldenSdBlockDevice.cpp");

static_assert(sizeof(IOBlockStorageDevice) == 0x90, "24B156 IOBlockStorageDevice ABI size mismatch");
static_assert(sizeof(IOService) == 0x88, "24B156 IOService ABI size mismatch");

class EldenSdBlockDevice : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(EldenSdBlockDevice)

    static constexpr uint32_t kSectorBytes = 512u;
    static constexpr uint32_t kStageBytes  = 65536u; /* 128 sectors per transfer chunk */

    EldenSdBlockOps ops = {};
    IOLock         *lock = nullptr;
    uint8_t        *stageBuf = nullptr;
    uint64_t        sectorCount = 0u;
    bool            online = false;
    bool            readOnly = true;
    bool            stateChanged = false;
    bool            stopping = false;
    uint32_t        inFlight = 0u;
    char            productName[32] = {};
    volatile uint64_t readOps = 0u;
    volatile uint64_t writeOps = 0u;
    volatile uint64_t ioErrors = 0u;

public:
    bool configure(const EldenSdBlockOps *inOps, bool ro) {
        if (!inOps || !inOps->read_blocks) return false;
        ops = *inOps;
        readOnly = ro;
        strlcpy(productName, "Elden microSD", sizeof(productName));
        lock = IOLockAlloc();
        if (!lock) return false;
        stageBuf = static_cast<uint8_t *>(IOMallocData(kStageBytes));
        if (!stageBuf) {
            IOLockFree(lock);
            lock = nullptr;
            return false;
        }
        return true;
    }

    void updateMedia(bool isOnline, uint64_t sectors, bool ro, const char *product) {
        if (!lock) return;
        IOLockLock(lock);
        const bool wasOnline = online;
        const uint64_t oldSectors = sectorCount;
        online = isOnline && (sectors > 0u);
        sectorCount = online ? sectors : 0u;
        readOnly = ro;
        if (product && product[0] != '\0') {
            snprintf(productName, sizeof(productName), "microSD %s", product);
        } else if (!online) {
            strlcpy(productName, "Elden microSD", sizeof(productName));
        }
        const bool transitioned = (wasOnline != online) || (online && oldSectors != sectorCount);
        if (transitioned) stateChanged = true;
        IOLockUnlock(lock);

        if (transitioned) {
            void *arg = reinterpret_cast<void *>(static_cast<uintptr_t>(
                online ? kIOMediaStateOnline : kIOMediaStateOffline));
            messageClients(kIOMessageMediaStateHasChanged, arg);
        }
    }

    void getCounters(uint64_t out[3]) const {
        out[0] = __atomic_load_n(&readOps, __ATOMIC_RELAXED);
        out[1] = __atomic_load_n(&writeOps, __ATOMIC_RELAXED);
        out[2] = __atomic_load_n(&ioErrors, __ATOMIC_RELAXED);
    }

    bool start(IOService *provider) override {
        if (!lock || !stageBuf || !IOBlockStorageDevice::start(provider)) return false;

        /* Mandatory 24B156 diskarbitrationd/userfsd LaunchEvents match:
         * Physical Interconnect = "PCI-Express", Location = "External". */
        OSDictionary *protocol = OSDictionary::withCapacity(2);
        OSString *interconnect = OSString::withCString(kIOPropertyPhysicalInterconnectTypePCIExpress);
        OSString *location     = OSString::withCString(kIOPropertyExternalKey);
        const bool protoOk = protocol && interconnect && location &&
            protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, interconnect) &&
            protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, location) &&
            setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
        OSSafeReleaseNULL(location);
        OSSafeReleaseNULL(interconnect);
        OSSafeReleaseNULL(protocol);
        if (!protoOk) return false;

        OSDictionary *devChar = OSDictionary::withCapacity(1);
        OSString *medium = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
        if (devChar && medium && devChar->setObject(kIOPropertyMediumTypeKey, medium)) {
            setProperty(kIOPropertyDeviceCharacteristicsKey, devChar);
        }
        OSSafeReleaseNULL(medium);
        OSSafeReleaseNULL(devChar);

        setProperty(kIOMediaRemovableKey, kOSBooleanTrue);
        setProperty(kIOMediaEjectableKey, kOSBooleanTrue);

        registerService();
        return true;
    }

    void stop(IOService *provider) override {
        if (lock) {
            IOLockLock(lock);
            stopping = true;
            online = false;
            while (inFlight != 0u) {
                IOLockSleep(lock, &inFlight, THREAD_UNINT);
            }
            IOLockUnlock(lock);
        }
        IOBlockStorageDevice::stop(provider);
    }

    void free() override {
        if (stageBuf) {
            IOFreeData(stageBuf, kStageBytes);
            stageBuf = nullptr;
        }
        if (lock) {
            IOLockFree(lock);
            lock = nullptr;
        }
        IOBlockStorageDevice::free();
    }

    IOReturn doEjectMedia(void) override {
        if (!lock) return kIOReturnNotReady;
        IOLockLock(lock);
        const bool wasOnline = online;
        online = false;
        sectorCount = 0u;
        if (wasOnline) stateChanged = true;
        while (inFlight != 0u) {
            IOLockSleep(lock, &inFlight, THREAD_UNINT);
        }
        IOLockUnlock(lock);

        int rc = ops.eject_media ? ops.eject_media(ops.ctx) : 0;
        if (wasOnline) {
            messageClients(kIOMessageMediaStateHasChanged,
                           reinterpret_cast<void *>(static_cast<uintptr_t>(kIOMediaStateOffline)));
        }
        return (rc == 0) ? kIOReturnSuccess : kIOReturnIOError;
    }

    IOReturn doFormatMedia(UInt64) override {
        return readOnly ? kIOReturnNotWritable : kIOReturnUnsupported;
    }

    UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 capacitiesMaxCount) const override {
        if (!online || sectorCount == 0u) return 0u;
        if (capacities && capacitiesMaxCount >= 1u) {
            capacities[0] = sectorCount * static_cast<uint64_t>(kSectorBytes);
        }
        return 1u;
    }

    char *getVendorString(void) override { return const_cast<char *>("Lenovo"); }
    char *getProductString(void) override { return productName; }
    char *getRevisionString(void) override { return const_cast<char *>("1.0"); }
    char *getAdditionalDeviceInfoString(void) override {
        return const_cast<char *>("SM8750P SDHC2 microSD");
    }

    IOReturn reportBlockSize(UInt64 *blockSize) override {
        if (!blockSize) return kIOReturnBadArgument;
        *blockSize = kSectorBytes;
        return kIOReturnSuccess;
    }

    IOReturn reportEjectability(bool *isEjectable) override {
        if (!isEjectable) return kIOReturnBadArgument;
        *isEjectable = true;
        return kIOReturnSuccess;
    }

    IOReturn reportRemovability(bool *isRemovable) override {
        if (!isRemovable) return kIOReturnBadArgument;
        *isRemovable = true;
        return kIOReturnSuccess;
    }

    IOReturn reportWriteProtection(bool *isWriteProtected) override {
        if (!isWriteProtected) return kIOReturnBadArgument;
        *isWriteProtected = readOnly;
        return kIOReturnSuccess;
    }

    IOReturn reportMaxValidBlock(UInt64 *maxBlock) override {
        if (!maxBlock) return kIOReturnBadArgument;
        if (!lock) return kIOReturnNotReady;
        IOLockLock(lock);
        const bool ok = online && (sectorCount > 0u);
        const uint64_t maxB = ok ? (sectorCount - 1u) : 0u;
        IOLockUnlock(lock);
        if (!ok) return kIOReturnNoMedia;
        *maxBlock = maxB;
        return kIOReturnSuccess;
    }

    IOReturn reportMediaState(bool *mediaPresent, bool *changedState) override {
        if (!mediaPresent) return kIOReturnBadArgument;
        if (!lock) return kIOReturnNotReady;
        IOLockLock(lock);
        *mediaPresent = online;
        if (changedState) {
            *changedState = stateChanged;
            stateChanged = false;
        }
        IOLockUnlock(lock);
        return kIOReturnSuccess;
    }

    IOReturn getWriteCacheState(bool *enabled) override {
        if (!enabled) return kIOReturnBadArgument;
        *enabled = false;
        return kIOReturnSuccess;
    }

    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }

    IOReturn doSynchronizeCache(void) override {
        return doSynchronize(0u, 0u, kIOStorageSynchronizeOptionNone);
    }

    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override {
        if (!lock) return kIOReturnNotReady;
        IOLockLock(lock);
        if (!online || stopping) {
            IOLockUnlock(lock);
            return kIOReturnNoMedia;
        }
        inFlight++;
        IOLockUnlock(lock);

        int rc = ops.sync_cache ? ops.sync_cache(ops.ctx) : 0;

        IOLockLock(lock);
        if (--inFlight == 0u && (stopping || !online)) {
            IOLockWakeup(lock, &inFlight, false);
        }
        IOLockUnlock(lock);
        return (rc == 0) ? kIOReturnSuccess : kIOReturnIOError;
    }

    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                              IOStorageAttributes *, IOStorageCompletion *completion) override {
        if (!buffer || !completion || !completion->action || nblks == 0u) {
            return kIOReturnBadArgument;
        }
        const IODirection dir = buffer->getDirection();
        if (dir != kIODirectionIn && dir != kIODirectionOut) return kIOReturnBadArgument;
        if (nblks > (UINT64_MAX / kSectorBytes)) return kIOReturnBadArgument;
        const uint64_t totalBytes = nblks * kSectorBytes;
        if (buffer->getLength() < totalBytes) return kIOReturnBadArgument;
        if (!lock || !stageBuf) return kIOReturnNotReady;

        const bool isWrite = (dir == kIODirectionOut);

        IOLockLock(lock);
        if (stopping || !online) {
            IOLockUnlock(lock);
            return kIOReturnNoMedia;
        }
        if (isWrite && (readOnly || !ops.write_blocks)) {
            IOLockUnlock(lock);
            return kIOReturnNotWritable;
        }
        if (block >= sectorCount || nblks > sectorCount - block) {
            IOLockUnlock(lock);
            return kIOReturnBadArgument;
        }
        inFlight++;

        /* Serialize staging buffer and hardware transport under lock while keeping copy/xfer bounded. */
        uint64_t doneBytes = 0u;
        uint64_t doneBlocks = 0u;
        IOReturn status = kIOReturnSuccess;
        const uint32_t maxChunkBlks = kStageBytes / kSectorBytes;

        while (doneBlocks < nblks) {
            if (stopping || !online) {
                status = kIOReturnNoMedia;
                break;
            }
            uint64_t rem = nblks - doneBlocks;
            uint32_t chunkBlks = (rem > maxChunkBlks) ? maxChunkBlks : static_cast<uint32_t>(rem);
            uint32_t chunkBytes = chunkBlks * kSectorBytes;

            if (isWrite) {
                if (buffer->readBytes(doneBytes, stageBuf, chunkBytes) != chunkBytes) {
                    status = kIOReturnIOError;
                    break;
                }
                int rc = ops.write_blocks(ops.ctx, block + doneBlocks, chunkBlks, stageBuf);
                if (rc != 0) {
                    status = (rc == -19) ? kIOReturnNoMedia : kIOReturnIOError;
                    break;
                }
            } else {
                int rc = ops.read_blocks(ops.ctx, block + doneBlocks, chunkBlks, stageBuf);
                if (rc != 0) {
                    status = (rc == -19) ? kIOReturnNoMedia : kIOReturnIOError;
                    break;
                }
                if (buffer->writeBytes(doneBytes, stageBuf, chunkBytes) != chunkBytes) {
                    status = kIOReturnIOError;
                    break;
                }
            }
            doneBlocks += chunkBlks;
            doneBytes += chunkBytes;
        }

        if (status == kIOReturnSuccess) {
            __atomic_fetch_add(isWrite ? &writeOps : &readOps, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&ioErrors, 1u, __ATOMIC_RELAXED);
        }

        if (--inFlight == 0u && (stopping || !online)) {
            IOLockWakeup(lock, &inFlight, false);
        }
        IOLockUnlock(lock);

        completion->action(completion->target, completion->parameter, status, doneBytes);
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(EldenSdBlockDevice, IOBlockStorageDevice)

static volatile uint32_t gBlockClassRegistered;

extern "C" int elden_sd_block_device_register(void)
{
    if (__atomic_load_n(&gBlockClassRegistered, __ATOMIC_ACQUIRE) != 0u) return 0;

    /* Confirm SourceStorage already loaded IOStorageFamily and registered UniXNUBlockStorageDevice. */
    const OSSymbol *baseName = OSSymbol::withCStringNoCopy("UniXNUBlockStorageDevice");
    const OSMetaClass *baseMeta = baseName ? OSMetaClass::getMetaClassWithName(baseName) : nullptr;
    OSSafeReleaseNULL(baseName);
    if (!baseMeta || baseMeta != IOBlockStorageDevice::metaClass ||
        baseMeta->getClassSize() != sizeof(IOBlockStorageDevice)) {
        return -19;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return -12;
    elden_sd_block_device_static_init();
    OSReturn rc = OSMetaClass::postModLoad(handle);
    if (rc == kOSReturnSuccess) {
        __atomic_store_n(&gBlockClassRegistered, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    return static_cast<int>(rc);
}

extern "C" IOService *elden_sd_block_device_create(const EldenSdBlockOps *ops, bool read_only)
{
    if (!ops || __atomic_load_n(&gBlockClassRegistered, __ATOMIC_ACQUIRE) == 0u) return nullptr;
    auto *dev = new EldenSdBlockDevice;
    if (!dev) return nullptr;
    if (!dev->init(nullptr) || !dev->configure(ops, read_only)) {
        dev->release();
        return nullptr;
    }
    return dev;
}

extern "C" void elden_sd_block_device_set_media(IOService *svc, bool online, uint64_t sectors,
                                                bool read_only, const char *product)
{
    auto *dev = OSDynamicCast(EldenSdBlockDevice, svc);
    if (dev) dev->updateMedia(online, sectors, read_only, product);
}

extern "C" void elden_sd_block_device_counters(IOService *svc, uint64_t out[3])
{
    if (!out) return;
    out[0] = out[1] = out[2] = 0u;
    auto *dev = OSDynamicCast(EldenSdBlockDevice, svc);
    if (dev) dev->getCounters(out);
}

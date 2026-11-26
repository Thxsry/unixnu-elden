// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <pexpert/device_tree.h>
#include "EldenPmicRtc.h"
#include "EldenPonResources.h"

extern "C" {
typedef void (*EldenRtcSpmiDelay)(void *, unsigned);
__attribute__((weak)) int elden_spmi_transaction_acquire(unsigned owner, void *context, EldenRtcSpmiDelay delay);
__attribute__((weak)) int elden_spmi_transaction_release(unsigned owner, bool uncertain);
}

namespace {

static constexpr unsigned EldenRtcSpmiOwner = 3u;

static void
eldenRtcGateDelay(void *, unsigned usec)
{
    IODelay(usec);
}

struct EldenRtcSpmiGuard {
    bool held = false;
    bool acquire()
    {
        if (!elden_spmi_transaction_acquire) return true;
        if (elden_spmi_transaction_acquire(EldenRtcSpmiOwner, nullptr, eldenRtcGateDelay) != 0)
            return false;
        held = true;
        return true;
    }
    ~EldenRtcSpmiGuard()
    {
        if (held && elden_spmi_transaction_release)
            (void)elden_spmi_transaction_release(EldenRtcSpmiOwner, false);
    }
};

struct EldenRtcBus {
    uintptr_t map, config;
    uint32_t core(unsigned offset) { return *reinterpret_cast<volatile uint32_t *>(map + offset); }
    uint32_t owner(unsigned offset) { return *reinterpret_cast<volatile uint32_t *>(config + offset); }
};

struct EldenRtcObserver {
    uintptr_t base;
    uint32_t load(unsigned offset) { return *reinterpret_cast<volatile uint32_t *>(base + offset); }
    void command(unsigned offset, uint32_t value)
    {
        *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void delay() { IODelay(1); }
};

struct EldenRtcState {
    IOMemoryMap *mapping;
    IOLock *lock;
    unsigned rtc;
    int sdam;
};

EldenRtcState eldenRtc;

OSSharedPtr<IOMemoryMap>
eldenRtcMap(uint64_t address, uint64_t length)
{
#if defined(IOKIT_ENABLE_SHARED_PTR)
    OSSharedPtr<IODeviceMemory> memory = IODeviceMemory::withRange(address, length);
    return memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
#else
    OSSharedPtr<IODeviceMemory> memory(IODeviceMemory::withRange(address, length), OSNoRetain);
    return memory ? OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain) : nullptr;
#endif
}

bool
eldenRtcRead(uint32_t &seconds)
{
    if (!__atomic_load_n(&eldenRtc.mapping, __ATOMIC_ACQUIRE)) return false;
    IOLockLock(eldenRtc.lock);
    EldenRtcSpmiGuard gate;
    bool valid = false;
    if (gate.acquire()) {
        EldenRtcObserver observer = { static_cast<uintptr_t>(eldenRtc.mapping->getVirtualAddress()) };
        valid = elden_rtc::utc(observer, eldenRtc.rtc, eldenRtc.sdam, seconds);
    }
    IOLockUnlock(eldenRtc.lock);
    return valid;
}

// Raw-counter access stays available when the configured hardware UTC is unusable.
// Serialize on the shared bus0 SPMI transaction gate and require two consistent consecutive
// samples (delta <= 1 s) so transient bus contention can never surface a bogus counter.
bool
eldenRtcReadRawCounter(uint32_t &counter, uint32_t &hardwareUtc)
{
    auto *mapping = __atomic_load_n(&eldenRtc.mapping, __ATOMIC_ACQUIRE);
    if (!mapping) return false;

    IOLockLock(eldenRtc.lock);
    EldenRtcSpmiGuard gate;
    bool valid = false;
    if (gate.acquire()) {
        EldenRtcObserver observer = { static_cast<uintptr_t>(mapping->getVirtualAddress()) };
        elden_rtc::CalendarSample first{}, second{};
        valid = elden_rtc::calendarSample(observer, eldenRtc.rtc, -1, first) &&
                elden_rtc::calendarSample(observer, eldenRtc.rtc, -1, second) &&
                second.counter >= first.counter &&
                (second.counter - first.counter) <= 1u;
        if (valid) {
            counter = second.counter;
            // Preserve a usable raw UTC value if the optional SDAM transaction fails.
            if (counter < elden_rtc::EarliestUtc && eldenRtc.sdam >= 0) {
                uint32_t offset = 0;
                if (elden_rtc::read(observer, static_cast<unsigned>(eldenRtc.sdam),
                                    ELDEN_RTC_SDAM_OFFSET, 4, offset)) {
                    second.offset = offset;
                }
            }
            const uint64_t utc = uint64_t(counter) + second.offset;
            hardwareUtc = utc <= UINT32_MAX ? static_cast<uint32_t>(utc) : 0;
        }
    }
    IOLockUnlock(eldenRtc.lock);
    return valid;
}

} // namespace

extern "C" bool eldenPmicRtcInitialize();

bool
eldenPmicRtcInitialize()
{
    unsigned enabled = 0, useSdam = 0;
    DTEntry root;
    const void *compatible;
    unsigned size;
    if (!PE_parse_boot_argn("elden-pmic-rtc", &enabled, sizeof(enabled)) || enabled != 1 ||
        SecureDTLookupEntry(nullptr, "/chosen", &root) != kSuccess ||
        SecureDTGetProperty(root, "elden-rtc-board", &compatible, &size) != kSuccess ||
        size != sizeof("lenovo,elden") || memcmp(compatible, "lenovo,elden", sizeof("lenovo,elden"))) return false;

    if (__atomic_load_n(&eldenRtc.mapping, __ATOMIC_ACQUIRE)) return true;
    auto core = eldenRtcMap(ELDEN_SPMI_CORE_PHYS, ELDEN_SPMI_CORE_BYTES);
    auto config = eldenRtcMap(ELDEN_SPMI_CONFIG_PHYS, ELDEN_SPMI_CONFIG_BYTES);
    if (!core || !config) return false;
    EldenRtcBus bus = { static_cast<uintptr_t>(core->getVirtualAddress()),
        static_cast<uintptr_t>(config->getVirtualAddress()) };
    elden_rtc::ObserverRoute route{};
    const int rtc = elden_rtc::observerChannel(bus, ELDEN_RTC_PPID, &route);
    IOLog("ELDEN_RTC: bus version=%#x features=%#x rtcMatches=%u ee0=%u rtcAPID=%d\n",
          route.version, route.features, route.matches, route.applicationOwned, rtc);
    PE_parse_boot_argn("elden-rtc-sdam", &useSdam, sizeof(useSdam));
    int sdam = useSdam == 1 ? elden_rtc::observerChannel(bus, ELDEN_RTC_SDAM_PPID) : -1;
    if (rtc < 0) {
        IOLog("ELDEN_RTC: no unique observer channel for the clock source\n");
        return false;
    }

    auto mapping = eldenRtcMap(ELDEN_SPMI_OBSERVER_PHYS, ELDEN_SPMI_OBSERVER_BYTES);
    if (!mapping) return false;
    EldenRtcObserver observer = { static_cast<uintptr_t>(mapping->getVirtualAddress()) };
    elden_rtc::CalendarSample sample{};
    if (!elden_rtc::calendarSample(observer, static_cast<unsigned>(rtc), -1, sample)) {
        IOLog("ELDEN_RTC: PMIC counter read failed (APID=%d SDAM=%d)\n", rtc, sdam);
        return false;
    }
    if (sample.counter >= elden_rtc::EarliestUtc) {
        sdam = -1;
    } else if (sdam >= 0 && !elden_rtc::read(observer, static_cast<unsigned>(sdam),
                                           ELDEN_RTC_SDAM_OFFSET, 4, sample.offset)) {
        IOLog("ELDEN_RTC: optional SDAM2 offset read failed (APID=%d)\n", sdam);
        sdam = -1;
    }
    eldenRtc.lock = IOLockAlloc();
    if (!eldenRtc.lock) return false;
    eldenRtc.rtc = static_cast<unsigned>(rtc);
    eldenRtc.sdam = sdam;
    __atomic_store_n(&eldenRtc.mapping, mapping.detach(), __ATOMIC_RELEASE);
    const uint64_t utc = uint64_t(sample.counter) + sample.offset;
    IOLog("ELDEN_RTC: counter=%u offset=%u APID=%d SDAM=%d\n", sample.counter, sample.offset, rtc, sdam);
    if (utc >= elden_rtc::EarliestUtc && utc <= UINT32_MAX)
        IOLog("ELDEN_RTC: UTC=%llu\n", utc);
    return true;
}

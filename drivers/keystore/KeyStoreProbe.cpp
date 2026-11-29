// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mutually exclusive offline probes: unchanged target keystore loading, or
// ephemeral notification-only service. Neither supplies keys or unlock state.
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" IOService *native_keyevents_allocate(void);
extern "C" {
volatile uint32_t native_keyevents_stage, native_keyevents_refused_opens;
volatile int native_keyevents_status = -1;
volatile uint64_t native_keyevents_service;
void native_keyevents_open_refused(void) {
    native_keyevents_refused_opens = native_keyevents_refused_opens + 1;
}
// aks=1: the owned AppleKeyStore answers the state queries (no passcode, nothing locked); counters feed the diagnostic
// page's extension rows (slots 0-1): opens/calls, then selector:count per selector seen ('e' = the last answer was an error).
extern char boot_progress_ext[8][48];
volatile uint32_t native_aks_opens, native_aks_calls;
static constexpr unsigned kAksSelCap = 176;
static volatile uint32_t aks_count[kAksSelCap];
static volatile int32_t aks_rc[kAksSelCap];
static volatile uint32_t aks_err_logged;
bool native_aks_state_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        cached = PE_parse_boot_argn("aks", &value, sizeof(value)) && value == 1;
    }
    return cached == 1;
}
// aks-sls=<n> overrides the reported lock state (default 3 = MobileKeyBag's "unlocked, no passcode").
uint32_t native_aks_lock_state(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 3;
        if (!PE_parse_boot_argn("aks-sls", &value, sizeof(value)) || value > 7) value = 3;
        cached = (int)value;
    }
    return (uint32_t)cached;
}
static bool aks_pub_busy;
static void aks_publish(void) {
    if (__atomic_test_and_set(&aks_pub_busy, __ATOMIC_ACQUIRE)) return;
    // Slot 0: counters; slot 1: selector:count tokens ('e' = the last answer was an error). Slots 2-3 belong to the Data store.
    char row[48];
    unsigned used = 0;
    row[0] = 0;
    for (unsigned sel = 0; sel < kAksSelCap; ++sel) {
        uint32_t cnt = __atomic_load_n(&aks_count[sel], __ATOMIC_RELAXED);
        if (!cnt) continue;
        int32_t rc = __atomic_load_n(&aks_rc[sel], __ATOMIC_RELAXED);
        char token[16];
        int n = snprintf(token, sizeof token, "%u:%u%s ", sel, cnt, rc ? "e" : "");
        if (n <= 0 || used + (unsigned)n > 46) break;
        memcpy(row + used, token, (size_t)n + 1);
        used += (unsigned)n;
    }
    char head[48];
    snprintf(head, sizeof head, "AKS opens=%u calls=%u",
             __atomic_load_n(&native_aks_opens, __ATOMIC_RELAXED),
             __atomic_load_n(&native_aks_calls, __ATOMIC_RELAXED));
    for (unsigned i = 0; i < 47; ++i) boot_progress_ext[0][i] = head[i] ? head[i] : ' ';
    boot_progress_ext[0][47] = 0;
    unsigned i = 0;
    for (; i < 47 && row[i]; ++i) boot_progress_ext[1][i] = row[i];
    for (; i < 47; ++i) boot_progress_ext[1][i] = ' ';
    boot_progress_ext[1][47] = 0;
    __atomic_clear(&aks_pub_busy, __ATOMIC_RELEASE);
}
// The identity that keys software wrapping. Zero when the platform has none, which fails wrapping.
size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t n = 0;
    if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        bool nonzero = false;
        for (unsigned i = 0; i < id->getLength(); ++i) { out[i] = bytes[i]; nonzero |= bytes[i] != 0; }
        if (nonzero) n = id->getLength();
    }
    if (chosen) chosen->release();
    return n;
}
void native_aks_opened(void) {
    uint32_t n = __atomic_add_fetch(&native_aks_opens, 1u, __ATOMIC_RELAXED);
    if (n == 1u) {
        uint8_t id[32] = {};
        size_t idLen = native_aks_device_id(id, sizeof(id));
        printf("ELDEN_AKS: active aks=%d sls=%u id_len=%zu\n",
               native_aks_state_enabled() ? 1 : 0, native_aks_lock_state(), idLen);
    }
    if (n <= 64u) aks_publish();
}
static bool aks_should_log_milestone(uint32_t calls) {
    if (calls <= 4096u) {
        return calls == 256u || calls == 512u || calls == 1024u || calls == 2048u || calls == 4096u;
    }
    return (calls % 16384u) == 0u;
}
void native_aks_call(uint32_t selector, int32_t result) {
    uint32_t calls = __atomic_add_fetch(&native_aks_calls, 1u, __ATOMIC_RELAXED);
    uint32_t sc = 0;
    if (selector < kAksSelCap) {
        sc = __atomic_add_fetch(&aks_count[selector], 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&aks_rc[selector], result, __ATOMIC_RELAXED);
    }
    if (result != 0 && (sc == 1u || sc == 10u) && __atomic_add_fetch(&aks_err_logged, 1u, __ATOMIC_RELAXED) <= 24u) {
        printf("ELDEN_AKS: sel=%u rc=0x%x count=%u\n", selector, (unsigned)result, sc);
    }
    if (((selector == 10u || selector == 11u) && sc <= 2u) || aks_should_log_milestone(calls)) {
        uint32_t stateCalls = __atomic_load_n(&aks_count[17], __ATOMIC_RELAXED) +
                              __atomic_load_n(&aks_count[35], __ATOMIC_RELAXED);
        printf("ELDEN_AKS: opens=%u calls=%u wrap=%u unwrap=%u sys=%u uuid=%u lock=%u state=%u\n",
               __atomic_load_n(&native_aks_opens, __ATOMIC_RELAXED), calls,
               __atomic_load_n(&aks_count[10], __ATOMIC_RELAXED),
               __atomic_load_n(&aks_count[11], __ATOMIC_RELAXED),
               __atomic_load_n(&aks_count[14], __ATOMIC_RELAXED),
               __atomic_load_n(&aks_count[23], __ATOMIC_RELAXED),
               __atomic_load_n(&aks_count[7], __ATOMIC_RELAXED),
               stateCalls);
    }
    if (calls <= 64u || sc == 1u) aks_publish();
}
static void native_keyevents_probe(void) {
    unsigned enabled = 0, original = 0;
    if (!PE_parse_boot_argn("offline-key-events", &enabled, sizeof(enabled)) || enabled != 1 ||
        native_keyevents_stage) return;
    native_keyevents_stage = 1;
    PE_parse_boot_argn("offline-keystore", &original, sizeof(original));
    native_keyevents_status = kIOReturnNotPermitted;
    // An explicit plane requires a path without a second plane prefix.
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) { native_keyevents_status = kIOReturnNoDevice; return; }
    OSData *data = chosen ? OSDynamicCast(OSData, chosen->getProperty("ephemeral-storage")) : nullptr;
    uint32_t ephemeral = 0;
    if (data && data->getLength() == sizeof(ephemeral))
        memcpy(&ephemeral, data->getBytesNoCopy(), sizeof(ephemeral));
    OSSafeReleaseNULL(chosen);
    // A persistent Data store (no ephemeral-storage) still has no SEP: aks keeps the owned service for it.
    if ((ephemeral != 1 && !native_aks_state_enabled()) || original) return;
    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    bool absent = name && !OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!absent) return;
    IOService *provider = IOService::getResourceService();
    if (!provider) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    native_keyevents_static_init();
    native_keyevents_status = OSMetaClass::postModLoad(handle);
    if (native_keyevents_status) return;
    native_keyevents_stage = 2;
    IOService *service = native_keyevents_allocate();
    bool initialized = service && service->init();
    bool attached = initialized && service->attach(provider);
    bool started = attached && service->start(provider);
    if (!started) {
        if (attached) service->detach(provider);
        OSSafeReleaseNULL(service);
        native_keyevents_status = kIOReturnError;
        return;
    }
    native_keyevents_service = (uintptr_t)service;
    native_keyevents_status = kIOReturnSuccess;
    native_keyevents_stage = 3;
}
volatile uint32_t native_keystore_stage;
volatile int native_keystore_load_status = -1;
volatile uint64_t native_keystore_service;
volatile uint32_t native_keystore_class_size;
__attribute__((noinline)) void native_keystore_checkpoint(void) {
    __asm__ volatile("" ::: "memory");
}
void native_keystore_probe(void) {
    native_keyevents_probe();
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-keystore", &enabled, sizeof(enabled)) || enabled != 1 ||
        native_keystore_stage) return;
    native_keystore_stage = 1;
    native_keystore_load_status = OSKext::loadKextWithIdentifier(
        "com.apple.driver.AppleSEPKeyStore", true, false,
        kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    native_keystore_stage = 2;
    if (!native_keystore_load_status) {
        OSDictionary *matching = IOService::serviceMatching("AppleKeyStore");
        IOService *service = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
        native_keystore_service = (uintptr_t)service;
        if (service) native_keystore_class_size = service->getMetaClass()->getClassSize();
        OSSafeReleaseNULL(service);
        OSSafeReleaseNULL(matching);
    }
    native_keystore_stage = 3;
    native_keystore_checkpoint();
}
}

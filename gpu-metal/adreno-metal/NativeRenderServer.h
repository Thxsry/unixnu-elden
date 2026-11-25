// SPDX-License-Identifier: MIT
// Capability-based display compositor discovery (zero hardcoded process-name checks):
//   1. Checks QuartzCore's CARenderServerIsRunning() (true exclusively inside the process hosting CARenderServer).
//   2. Probes the kernel's read-only compositor capability selector (0x7102) on the accelerator handoff open (0x4148),
//      which succeeds exclusively for the live platform binary registered via NativeLegacyDisplay (IOMobileFramebuffer).
#pragma once
#include <TargetConditionals.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <stddef.h>
#include <stdint.h>

inline bool nativeIsRenderServer() {
    static const bool renderServer = []() -> bool {
        if (auto running = reinterpret_cast<bool (*)(void)>(dlsym(RTLD_DEFAULT, "CARenderServerIsRunning"))) {
            if (running()) return true;
        }
        void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_LOCAL);
        if (!iokit) return false;
        auto matching = reinterpret_cast<void *(*)(const char *)>(dlsym(iokit, "IOServiceMatching"));
        auto getService = reinterpret_cast<unsigned (*)(unsigned, void *)>(dlsym(iokit, "IOServiceGetMatchingService"));
        auto openService = reinterpret_cast<int (*)(unsigned, unsigned, uint32_t, unsigned *)>(dlsym(iokit, "IOServiceOpen"));
        auto closeService = reinterpret_cast<int (*)(unsigned)>(dlsym(iokit, "IOServiceClose"));
        auto releaseObj = reinterpret_cast<int (*)(unsigned)>(dlsym(iokit, "IOObjectRelease"));
        auto callStruct = reinterpret_cast<int (*)(unsigned, uint32_t, const void *, size_t, void *, size_t *)>(
            dlsym(iokit, "IOConnectCallStructMethod"));
        if (!matching || !getService || !openService || !closeService || !releaseObj || !callStruct) return false;
#if TARGET_OS_OSX
        const char *serviceName = "AGXAccelerator";
#else
        const char *serviceName = "IOAcceleratorES";
#endif
        unsigned service = getService(0, matching(serviceName));
        if (!service) return false;
        unsigned conn = 0;
        bool isComp = false;
        if (openService(service, mach_task_self(), 0x4148u, &conn) == 0 && conn) {
            size_t outSize = 0;
            isComp = (callStruct(conn, 0x7102u, nullptr, 0, nullptr, &outSize) == 0);
            closeService(conn);
        }
        releaseObj(service);
        return isComp;
    }();
    return renderServer;
}

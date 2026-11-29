/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "EldenAdreno830MetalPattern.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

extern "C" {
extern volatile uint32_t native_legacy_stage, native_legacy_frame_count, native_legacy_released;
extern volatile uint64_t native_legacy_object, native_legacy_gop_map;
extern bool native_legacy_prepare_scanout(void);
}

namespace {
constexpr uint32_t panelWidth = 1904;
constexpr uint32_t panelHeight = 3040;
constexpr uint32_t rowBytes = panelWidth * sizeof(uint32_t);
constexpr unsigned scale = 8;
constexpr unsigned left = (panelWidth - scale * EldenPatternWidth) / 2;
constexpr unsigned top = (panelHeight - scale * EldenPatternHeight) / 2;

IOReturn presentPattern(OSObject *owner, void *argument, void *, void *, void *)
{
    if (native_legacy_stage != 10 || native_legacy_frame_count != 0 ||
        native_legacy_released || reinterpret_cast<uintptr_t>(owner) != native_legacy_object) {
        return kIOReturnNotReady;
    }
    auto *map = reinterpret_cast<IOMemoryMap *>(native_legacy_gop_map);
    PE_Video video{};
    if (!map || !map->getVirtualAddress() || (map->getVirtualAddress() & 3) ||
        PE_current_console(&video) || video.v_width != panelWidth || video.v_height != panelHeight ||
        video.v_rowBytes != rowBytes || video.v_depth != 32 || video.v_rotate ||
        video.v_display != 1 || video.v_baseAddr != map->getPhysicalAddress() ||
        map->getLength() != uint64_t(rowBytes) * panelHeight || !native_legacy_prepare_scanout()) {
        return kIOReturnNotReady;
    }

    auto *target = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    const auto *source = static_cast<const uint32_t *>(argument);
    for (unsigned y = 0; y < panelHeight; y++) {
        volatile uint32_t *row = target + y * panelWidth;
        if (y < top || y >= top + scale * EldenPatternHeight) {
            for (unsigned x = 0; x < panelWidth; x++) row[x] = 0xff000000;
            continue;
        }
        const uint32_t *sample = source + ((y - top) / scale) * EldenPatternWidth;
        for (unsigned x = 0; x < left; x++) row[x] = 0xff000000;
        for (unsigned x = 0; x < scale * EldenPatternWidth; x++) row[left + x] = sample[x / scale];
        for (unsigned x = left + scale * EldenPatternWidth; x < panelWidth; x++) row[x] = 0xff000000;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned y = 0; y < EldenPatternHeight; y++) {
        const volatile uint32_t *row = target + (top + y * scale) * panelWidth + left;
        for (unsigned x = 0; x < EldenPatternWidth; x++) {
            if (row[x * scale] != source[y * EldenPatternWidth + x]) return kIOReturnIOError;
        }
    }
    IOLog("ELDEN-A830-METAL: GOP pixels verified width=%u height=%u x=%u y=%u scale=%u\n",
          panelWidth, panelHeight, left, top, scale);
    return kIOReturnSuccess;
}
}

extern "C" int elden_a830_metal_present_pattern(const uint32_t *pixels)
{
    unsigned phase = 0, gpu = 0, dpu = 0;
    (void)PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    (void)PE_parse_boot_argn("fb-gpu", &gpu, sizeof(gpu));
    (void)PE_parse_boot_argn("dpu-scanout", &dpu, sizeof(dpu));
    if (!pixels || phase != 4 || gpu || dpu || native_legacy_stage != 10 || native_legacy_released) {
        return ENODEV;
    }

    auto *display = reinterpret_cast<IOService *>(native_legacy_object);
    auto *loop = display ? display->getWorkLoop() : nullptr;
    if (!loop || display->isInactive()) return ENXIO;
    auto result = loop->runAction(presentPattern, display, const_cast<uint32_t *>(pixels));
    return result == kIOReturnSuccess ? 0 : EIO;
}

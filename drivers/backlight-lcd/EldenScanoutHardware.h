// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

class IOMemoryMap;

struct EldenBondedPhase { uint32_t frame, line0, line1; uint64_t sampledAt; };
enum class EldenBondedAttempt : uint8_t { Deferred, Submitted, Fault, Reverted };
enum class EldenBondedGate : uint8_t { None, StagePhase, FlushPending, AddressReadback, CommitPhase, RepeatedFrame };
struct EldenBondedRejection {
    EldenBondedGate reason;
    uint32_t line0, line1;
};

struct EldenScanoutRecord {
    uint64_t timestamp, ticket;
    uint32_t event, slot, frame, detail0, detail1, gpuSubmitted, gpuRetired, fenceKnown;
};

constexpr unsigned kEldenScanoutLines = 3400;
constexpr unsigned kEldenScanoutStageFirst = 3375;
constexpr unsigned kEldenScanoutStageLast = 3388;
constexpr unsigned kEldenScanoutCommitLast = 3393;
// elden-flip-any=1: stage from this line of the frame through kEldenScanoutStageLast.
constexpr unsigned kEldenScanoutAnyFirst = 4;

extern "C" unsigned elden_scanout_buffer_layout(uint64_t *addresses, unsigned capacity);
extern "C" unsigned elden_scanout_start(void *display);
extern "C" bool elden_scanout_phase(EldenBondedPhase *phase);
extern "C" bool elden_scanout_consumed(unsigned front);
extern "C" bool elden_scanout_preflight(unsigned front);
extern "C" EldenBondedAttempt elden_scanout_submit(unsigned from, unsigned to, EldenBondedPhase *phase,
                                                  EldenBondedRejection *rejection);
extern "C" IOMemoryMap *elden_scanout_map_slot(unsigned slot);
extern "C" uint32_t elden_scanout_active_format(void);
extern "C" bool elden_scanout_qseed_geometry(uint32_t *w, uint32_t *h, uint32_t *stride);
extern "C" void elden_scanout_active_geometry(uint32_t *w, uint32_t *h, uint32_t *stride);
extern "C" uint32_t elden_scanout_qseed_hw_version(void);
extern "C" int elden_dpu_vsync_irq_attach(void (*handler)(void *), void *ctx, uint32_t *readback, uint64_t *router);
extern "C" int elden_dpu_vsync_irq_mask(bool masked);
extern "C" unsigned elden_scanout_policy(void);
extern "C" EldenBondedAttempt elden_scanout_submit_any(unsigned from, unsigned to, EldenBondedPhase *phase,
                                                       EldenBondedRejection *rejection);
extern "C" void elden_scanout_trace(const EldenScanoutRecord *record);
extern "C" unsigned elden_scanout_trace_snapshot(EldenScanoutRecord *out, unsigned capacity, uint64_t *written);

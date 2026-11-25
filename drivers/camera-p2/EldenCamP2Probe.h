/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (elden / SM8750P) Dual Camera Subsystem Phase 2 XNU/IOKit RDI Capture Probe.
 *
 * Activation (100% INERT by default):
 *   - Reads /chosen "elden-cam" (uint32) or boot-arg "elden-cam=<N>":
 *       0..2 (default): Phase 2 is completely inert (zero MMIO, zero allocations, zero threads).
 *       3:              Bounded 4-frame RDI capture test on Rear Samsung S5KJNS (4080x3072 RAW10).
 *       4:              Bounded 4-frame RDI capture test on Front GalaxyCore GC08A8 (3264x2448 RAW10).
 *       5:              Sequential bounded 4-frame RDI capture tests on Rear then Front sensors.
 *
 * Unconditionally tears down sensor stream -> CSID/IFE -> CSIPHY -> sensor power -> WL2868C PMIC ->
 * CAM_CC clocks -> DMA descriptors -> MMIO mappings before exiting. */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ELDEN_CAM_P2_CAPTURE_FRAMES         4u

typedef struct {
    uint8_t  attempted;
    uint8_t  passed;
    uint8_t  csiphy_settle;
    uint8_t  reserved;
    int32_t  rc;
    uint16_t chip_id;
    uint16_t bayer_min;
    uint16_t bayer_max;
    uint16_t nv12_center_y;
    uint32_t csiphy_hw_ver;
    uint32_t csid_hw_ver;
    uint32_t sof_count;
    uint32_t frames_done;
    uint32_t overflows;
    uint32_t recoveries;
    uint64_t bayer_variance_q8;
} EldenCamP2SensorResult;

typedef struct {
    uint32_t mode;
    uint8_t  pmic_ok;
    uint8_t  pmic_id;
    uint8_t  reserved[2];
    int32_t  pmic_rc;
    EldenCamP2SensorResult rear;
    EldenCamP2SensorResult front;
} EldenCamP2ProbeStatus;

/* Safe non-blocking Phase 2 entry point (100% inert unless elden-cam >= 3). */
void elden_cam_p2_probe(void);

/* Snapshot latest Phase 2 probe status (returns 0 if completed, -19 if not started). */
int elden_cam_p2_probe_status(EldenCamP2ProbeStatus *out);

#ifdef __cplusplus
}
#endif

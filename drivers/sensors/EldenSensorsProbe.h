/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (SM8750P) Wave 2 #1 Auto-Rotation & IMU Sensors orchestrator (ELDEN-SNS-P2).
 * 100% inert unless /chosen elden-sns >= 2 OR boot-arg elden-sns >= 2 OR boot-arg sns >= 2. */
#ifndef ELDEN_SENSORS_PROBE_H
#define ELDEN_SENSORS_PROBE_H

#ifdef __cplusplus
extern "C" {
#endif

void elden_sensors_probe(void);
void elden_sensors_set_screen_off(int off);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_SENSORS_PROBE_H */

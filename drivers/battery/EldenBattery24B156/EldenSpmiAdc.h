/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    EldenAdcOk = 0,
    EldenAdcArgument = -22,
    EldenAdcBusy = -16,
    EldenAdcIoError = -5,
    EldenAdcTimeout = -110,
    EldenAdcRange = -34,
    EldenAdcFault = -71
};

enum EldenAdcSpmiSpace {
    EldenAdcSpmiCore = 0,
    EldenAdcSpmiOwner = 1,
    EldenAdcSpmiObserver = 2,
    EldenAdcSpmiWriter = 3
};

enum EldenBattSpmiTarget {
    EldenSpmiTargetAdcSdam = 0,  /* PPID 0x090: EE0-owned VADC SDAM0 (writable allowlist only) */
    EldenSpmiTargetDcPath = 1,   /* PPID 0x727: OBSERVER READ-ONLY */
    EldenSpmiTargetDcUsb = 2,    /* PPID 0x729: OBSERVER READ-ONLY */
    EldenSpmiTargetDcLimit = 3   /* PPID 0x72a: OBSERVER READ-ONLY */
};

enum {
    EldenAdcRegHs = 0x45,
    EldenAdcRegStatus = 0x46,
    EldenAdcRegEoc = 0x4a,
    EldenAdcRegEocClear = 0x4b,
    EldenAdcRegConfig = 0x4f,
    EldenAdcRegChannel = 0x50,
    EldenAdcRegData = 0x5c,
    EldenAdcRegRequest = 0xe5
};

enum EldenAdcCalMethod {
    EldenAdcCalNone = 0,
    EldenAdcCalRatiometric = 1,
    EldenAdcCalAbsolute = 2
};

typedef struct {
    void *context;
    uint32_t (*read32)(void *, enum EldenAdcSpmiSpace, uint32_t);
    void (*write32)(void *, enum EldenAdcSpmiSpace, uint32_t, uint32_t);
    void (*delay_us)(void *, unsigned);
} EldenBattSpmiIo;

typedef struct {
    EldenBattSpmiIo io;
    enum EldenBattSpmiTarget target;
    unsigned apid, write_owner, matches, owned_matches, commands;
    uint32_t last_status;
    bool selected, writable, uncertain;
} EldenBattSpmi;

typedef struct {
    void *context;
    int (*read)(void *, uint8_t offset, uint8_t *bytes, size_t count);
    int (*write)(void *, uint8_t offset, const uint8_t *bytes, size_t count);
    uint64_t (*now_us)(void *);
    void (*delay_us)(void *, unsigned);
} EldenBattAdcIo;

typedef struct {
    uint8_t handshake, status, eoc, request, config[7];
    uint16_t previous_code;
} EldenBattAdcView;

typedef struct {
    EldenBattAdcIo io;
    EldenBattAdcView initial;
    uint32_t samples;
    uint16_t raw;
    unsigned stage;
    int error;
    bool acquired, dirty, inflight, failed, quarantined;
} EldenBattAdc;

typedef struct {
    uint8_t sid;
    uint8_t amux;
    uint8_t cal_method;   /* EldenAdcCalRatiometric or EldenAdcCalAbsolute */
    uint8_t decimation;   /* 1 for Gen4, 2 for Gen3 */
    uint8_t settle;       /* 0 for Gen4, 2 for Gen3 */
    uint32_t full_scale;  /* 65535 for Gen4, 16384 for Gen3 */
} EldenBattAdcChannel;

/* Finds APID on bus0; refuses writable=true for any SID 7 target. */
int elden_batt_spmi_find(EldenBattSpmi *s, bool writable);
int elden_batt_spmi_read(void *p, uint8_t offset, uint8_t *bytes, size_t count);
int elden_batt_spmi_write(void *p, uint8_t offset, const uint8_t *bytes, size_t count);

int elden_batt_adc_inspect(EldenBattAdc *a, EldenBattAdcView *out);
int elden_batt_adc_acquire(EldenBattAdc *a);
int elden_batt_adc_sample_raw(EldenBattAdc *a, const EldenBattAdcChannel *ch, uint16_t *raw);
int elden_batt_adc_release(EldenBattAdc *a);

/* Scaling helpers: 100k NTC (millidegrees C), voltage (mV, pre-scaling 1/3), OCV SoC (0..100%). */
int elden_batt_therm_scale_mc(uint16_t raw, uint32_t full_scale, int *mc);
int elden_batt_volt_scale_mv(uint16_t raw, uint32_t full_scale, int *mv);
int elden_batt_ocv_percent(int vbat_mv);

#ifdef __cplusplus
}
#endif

/* SPDX-License-Identifier: GPL-2.0-only */
/* TB322FC SPMI v7.2 + PMK8550 ADC5 Gen3 SDAM0 + 100k NTC/voltage scaling.
 * Derived directly from UniXNU_elden drivers/EldenUsbThermal/{Spmi,Adc,ThermScale}.c.
 * Safety: SID 7 charger peripherals (0x727/0x729/0x72a) are strictly OBSERVER-ONLY;
 * only EE0-owned PMK8550 VADC SDAM0 (PPID 0x090) permits allowlisted writes. */
#include "EldenSpmiAdc.h"
#include "EldenAdcResources.h"
#include "TransactionGate.h"
#include <limits.h>
#include <string.h>

static uint32_t rd32(EldenBattSpmi *s, enum EldenAdcSpmiSpace w, uint32_t r)
{
    return s->io.read32(s->io.context, w, r);
}

static void wr32(EldenBattSpmi *s, enum EldenAdcSpmiSpace w, uint32_t r, uint32_t v)
{
    s->io.write32(s->io.context, w, r, v);
}

static unsigned target_ppid(enum EldenBattSpmiTarget t)
{
    switch (t) {
    case EldenSpmiTargetAdcSdam: return (ELDEN_ADC_SDAM_SID << 8) | (ELDEN_ADC_SDAM_BASE >> 8);
    case EldenSpmiTargetDcPath:  return (ELDEN_DC_PMIC_SID << 8) | (ELDEN_DC_PATH_BASE >> 8);
    case EldenSpmiTargetDcUsb:   return (ELDEN_DC_PMIC_SID << 8) | (ELDEN_DC_USB_BASE >> 8);
    case EldenSpmiTargetDcLimit: return (ELDEN_DC_PMIC_SID << 8) | (ELDEN_DC_LIMIT_BASE >> 8);
    default: return 0xffffu;
    }
}

int elden_batt_spmi_find(EldenBattSpmi *s, bool writable)
{
    if (!s || !s->io.read32 || !s->io.write32 || !s->io.delay_us || s->selected || s->uncertain)
        return EldenAdcArgument;
    if (s->target < EldenSpmiTargetAdcSdam || s->target > EldenSpmiTargetDcLimit)
        return EldenAdcArgument;
    /* Hard safety rule: NEVER permit writes to any SID 7 charger peripheral. */
    if (writable && s->target != EldenSpmiTargetAdcSdam)
        return EldenAdcArgument;
    if (rd32(s, EldenAdcSpmiCore, 0) != ELDEN_ADC_SPMI_VERSION ||
        (rd32(s, EldenAdcSpmiCore, 4) & 0x7ffu) != ELDEN_ADC_SPMI_APIDS)
        return EldenAdcFault;

    const unsigned ppid = target_ppid(s->target);
    s->matches = 0;
    s->owned_matches = 0;
    unsigned chosen = 0, owner = 0, any = 0, any_owner = 0;
    for (unsigned i = 0; i < ELDEN_ADC_SPMI_APIDS; i++) {
        uint32_t row = rd32(s, EldenAdcSpmiCore, 0x2000u + 4u * i);
        if (!row || ((row >> 8) & 0xfffu) != ppid) continue;
        unsigned ee = rd32(s, EldenAdcSpmiOwner, 4u * i) & 7u;
        ++s->matches;
        any = i;
        any_owner = ee;
        if (ee == ELDEN_ADC_SPMI_EE) {
            ++s->owned_matches;
            chosen = i;
            owner = ee;
        }
    }
    if (s->owned_matches == 1) {
        s->apid = chosen;
        s->write_owner = owner;
    } else if (!writable && s->matches == 1) {
        s->apid = any;
        s->write_owner = any_owner;
    } else {
        return EldenAdcBusy;
    }
    s->selected = true;
    s->writable = writable;
    return EldenAdcOk;
}

static bool spmi_live(EldenBattSpmi *s)
{
    return s->selected && !s->uncertain &&
           rd32(s, EldenAdcSpmiCore, 0) == ELDEN_ADC_SPMI_VERSION &&
           ((rd32(s, EldenAdcSpmiCore, 0x2000u + 4u * s->apid) >> 8) & 0xfffu) == target_ppid(s->target) &&
           (rd32(s, EldenAdcSpmiOwner, 4u * s->apid) & 7u) == s->write_owner;
}

static int spmi_wait_done(EldenBattSpmi *s, enum EldenAdcSpmiSpace space)
{
    for (unsigned i = 0; i < 10000; i++) {
        s->last_status = rd32(s, space, 8u);
        if (s->last_status & 1u) {
            if (s->last_status & 0xeu) {
                if (space == EldenAdcSpmiWriter) s->uncertain = true;
                return EldenAdcIoError;
            }
            return EldenAdcOk;
        }
        s->io.delay_us(s->io.context, 1u);
    }
    s->uncertain = true;
    return EldenAdcTimeout;
}

int elden_batt_spmi_read(void *p, uint8_t offset, uint8_t *bytes, size_t count)
{
    EldenBattSpmi *s = (EldenBattSpmi *)p;
    if (!s || !bytes || !count || count > 8 || (unsigned)offset + count > 256u)
        return EldenAdcArgument;
    if (!spmi_live(s)) return EldenAdcBusy;

    bool allowed = false;
    if (s->target == EldenSpmiTargetAdcSdam) {
        allowed = ((offset == EldenAdcRegHs || offset == EldenAdcRegStatus ||
                    offset == EldenAdcRegEoc || offset == EldenAdcRegRequest || offset == 0x6eu) && count == 1) ||
                  (offset == EldenAdcRegConfig && count == 7) ||
                  (offset == EldenAdcRegData && count == 2) ||
                  (offset == 0x48u && count == 2);
    } else if (s->target == EldenSpmiTargetDcPath) {
        allowed = (count == 1 && offset == 0x0bu);
    } else if (s->target == EldenSpmiTargetDcUsb) {
        allowed = (count == 1 && (offset == 0x52u || offset == 0x54u));
    } else if (s->target == EldenSpmiTargetDcLimit) {
        allowed = (count == 1 && offset == 0x52u);
    }
    if (!allowed) return EldenAdcArgument;

    int gate_rc = elden_spmi_transaction_acquire(EldenSpmiAdcOwner, s->io.context, s->io.delay_us);
    if (gate_rc) return gate_rc;

    wr32(s, EldenAdcSpmiObserver, 0u, (1u << 27) | ((uint32_t)offset << 4) | (uint32_t)(count - 1u));
    ++s->commands;
    int rc = spmi_wait_done(s, EldenAdcSpmiObserver);
    if (!rc) {
        uint32_t lo = rd32(s, EldenAdcSpmiObserver, 0x18u);
        uint32_t hi = count > 4 ? rd32(s, EldenAdcSpmiObserver, 0x1cu) : 0u;
        for (unsigned i = 0; i < count; i++)
            bytes[i] = (uint8_t)((i < 4 ? lo : hi) >> (8u * (i & 3u)));
    }
    (void)elden_spmi_transaction_release(EldenSpmiAdcOwner, s->uncertain);
    return rc;
}

int elden_batt_spmi_write(void *p, uint8_t offset, const uint8_t *bytes, size_t count)
{
    EldenBattSpmi *s = (EldenBattSpmi *)p;
    if (!s || !bytes || !count || count > 8 || (unsigned)offset + count > 256u)
        return EldenAdcArgument;
    if (!spmi_live(s) || !s->writable || s->target != EldenSpmiTargetAdcSdam ||
        s->write_owner != ELDEN_ADC_SPMI_EE)
        return EldenAdcBusy;

    bool allowed = (offset == EldenAdcRegConfig && count == 7) ||
                   (count == 1 && ((offset == EldenAdcRegEocClear && bytes[0] == 1u) ||
                                   (offset == EldenAdcRegRequest && bytes[0] == 1u) ||
                                   (offset == EldenAdcRegChannel && bytes[0] == 0u)));
    if (!allowed) return EldenAdcArgument;

    int gate_rc = elden_spmi_transaction_acquire(EldenSpmiAdcOwner, s->io.context, s->io.delay_us);
    if (gate_rc) return gate_rc;

    uint32_t lo = 0, hi = 0;
    for (unsigned i = 0; i < count; i++) {
        if (i < 4) lo |= (uint32_t)bytes[i] << (8u * i);
        else hi |= (uint32_t)bytes[i] << (8u * (i - 4u));
    }
    wr32(s, EldenAdcSpmiWriter, 0x10u, lo);
    if (count > 4) wr32(s, EldenAdcSpmiWriter, 0x14u, hi);
    wr32(s, EldenAdcSpmiWriter, 0u, ((uint32_t)offset << 4) | (uint32_t)(count - 1u));
    ++s->commands;
    int rc = spmi_wait_done(s, EldenAdcSpmiWriter);
    (void)elden_spmi_transaction_release(EldenSpmiAdcOwner, s->uncertain);
    return rc;
}

/* ---------------- SDAM0 immediate-slot ADC protocol ---------------- */

static int adc_fail(EldenBattAdc *a, int error, bool quarantine)
{
    a->error = error;
    a->failed = true;
    a->quarantined |= quarantine;
    return error;
}

static int adc_rd(EldenBattAdc *a, uint8_t off, uint8_t *b, size_t n)
{
    int rc = a->io.read(a->io.context, off, b, n);
    return rc ? adc_fail(a, rc, a->dirty || a->inflight) : EldenAdcOk;
}

static int adc_rd1(EldenBattAdc *a, uint8_t off, uint8_t *v) { return adc_rd(a, off, v, 1); }

static int adc_wr(EldenBattAdc *a, uint8_t off, const uint8_t *b, size_t n)
{
    if (!((off == EldenAdcRegConfig && n == 7) ||
          ((off == EldenAdcRegEocClear || off == EldenAdcRegChannel || off == EldenAdcRegRequest) && n == 1)))
        return adc_fail(a, EldenAdcArgument, true);
    int rc = a->io.write(a->io.context, off, b, n);
    return rc ? adc_fail(a, rc, true) : EldenAdcOk;
}

static int adc_wr1(EldenBattAdc *a, uint8_t off, uint8_t val) { return adc_wr(a, off, &val, 1); }

static int adc_wait_idle(EldenBattAdc *a)
{
    uint64_t start = a->io.now_us(a->io.context);
    for (unsigned count = 0; count < 150; count++) {
        uint8_t hs = 0, req = 0;
        if (adc_rd1(a, EldenAdcRegHs, &hs) || adc_rd1(a, EldenAdcRegRequest, &req))
            return a->error;
        if (hs == 1u && req == 0u) return EldenAdcOk;
        if (a->io.now_us(a->io.context) - start >= 15000u) break;
        a->io.delay_us(a->io.context, 100u);
    }
    return adc_fail(a, EldenAdcTimeout, a->dirty || a->inflight);
}

int elden_batt_adc_inspect(EldenBattAdc *a, EldenBattAdcView *out)
{
    if (!a || !out || !a->io.read) return EldenAdcArgument;
    EldenBattAdcView v;
    memset(&v, 0, sizeof(v));
    uint8_t raw[2] = {0, 0};
    if (adc_rd1(a, EldenAdcRegHs, &v.handshake) ||
        adc_rd1(a, EldenAdcRegStatus, &v.status) ||
        adc_rd1(a, EldenAdcRegEoc, &v.eoc) ||
        adc_rd1(a, EldenAdcRegRequest, &v.request) ||
        adc_rd(a, EldenAdcRegConfig, v.config, 7) ||
        adc_rd(a, EldenAdcRegData, raw, 2))
        return a->error;
    v.previous_code = (uint16_t)(raw[0] | ((uint16_t)raw[1] << 8));
    *out = v;
    return EldenAdcOk;
}

int elden_batt_adc_acquire(EldenBattAdc *a)
{
    if (!a || !a->io.read || !a->io.write || !a->io.now_us || !a->io.delay_us ||
        a->acquired || a->dirty || a->failed || a->quarantined)
        return EldenAdcArgument;
    a->stage = 1;
    if (adc_wait_idle(a) || elden_batt_adc_inspect(a, &a->initial))
        return a->error;
    if ((a->initial.status & 0x80u) || (a->initial.eoc & 1u))
        return adc_fail(a, EldenAdcBusy, false);
    a->acquired = true;
    a->stage = 2;
    return EldenAdcOk;
}

static int adc_wait_eoc(EldenBattAdc *a)
{
    uint64_t start = a->io.now_us(a->io.context);
    for (unsigned count = 0; count < 502; count++) {
        uint8_t status = 0, eoc = 0;
        if (adc_rd1(a, EldenAdcRegEoc, &eoc) || adc_rd1(a, EldenAdcRegStatus, &status))
            return a->error;
        if (status & 0x80u) return adc_fail(a, EldenAdcFault, true);
        if (eoc & 1u) return EldenAdcOk;
        if (a->io.now_us(a->io.context) - start >= 501000u) break;
        a->io.delay_us(a->io.context, 1000u);
    }
    return adc_fail(a, EldenAdcTimeout, true);
}

int elden_batt_adc_sample_raw(EldenBattAdc *a, const EldenBattAdcChannel *ch, uint16_t *raw)
{
    if (!a || !ch || !raw || !a->acquired || a->failed || a->quarantined || a->inflight)
        return EldenAdcArgument;
    if (ch->cal_method > EldenAdcCalAbsolute || ch->decimation > 3u || ch->settle > 15u)
        return EldenAdcArgument;

    a->stage = 3;
    uint8_t config[7], status = 0, eoc = 0;
    if (adc_wait_idle(a) || adc_rd1(a, EldenAdcRegStatus, &status) || adc_rd1(a, EldenAdcRegEoc, &eoc))
        return a->error;
    if ((status & 0x80u) || (eoc & 1u))
        return adc_fail(a, EldenAdcBusy, true);
    if (adc_rd(a, EldenAdcRegConfig, config, 7))
        return a->error;

    config[0] = ch->sid;
    config[1] = 0x80u;
    config[2] = 1u;
    config[3] = (uint8_t)((config[3] & ~0x3cu) | ((uint8_t)ch->cal_method << 4) | ((uint8_t)ch->decimation << 2));
    config[4] = (uint8_t)((config[4] & ~7u) | 0x80u);
    config[5] = ch->amux;
    config[6] = (uint8_t)((config[6] & ~15u) | ch->settle);

    a->dirty = true;
    if (adc_wr(a, EldenAdcRegConfig, config, 7)) return a->error;
    uint8_t seen[7];
    if (adc_rd(a, EldenAdcRegConfig, seen, 7)) return a->error;
    if (memcmp(config, seen, 7) != 0) return adc_fail(a, EldenAdcIoError, true);

    a->stage = 4;
    a->inflight = true;
    if (adc_wr1(a, EldenAdcRegRequest, 1u) || adc_wait_eoc(a))
        return a->error;

    a->stage = 5;
    uint8_t bytes[2] = {0, 0};
    if (adc_rd(a, EldenAdcRegData, bytes, 2)) return a->error;
    uint16_t result = (uint16_t)(bytes[0] | ((uint16_t)bytes[1] << 8));

    /* Clear only immediate slot0 EOC and let PBS consume the clear; never touch TM flags 0x48/0x49/0x6e. */
    a->stage = 6;
    if (adc_wr1(a, EldenAdcRegEocClear, 1u) ||
        adc_wr1(a, EldenAdcRegChannel, 0u) ||
        adc_wr1(a, EldenAdcRegRequest, 1u) ||
        adc_wait_idle(a) ||
        adc_rd1(a, EldenAdcRegEoc, &eoc))
        return a->error;
    if (eoc & 1u) return adc_fail(a, EldenAdcIoError, true);

    a->inflight = false;
    a->raw = result;
    ++a->samples;
    a->stage = 7;
    *raw = result;
    return EldenAdcOk;
}

int elden_batt_adc_release(EldenBattAdc *a)
{
    if (!a || !a->io.read || !a->io.write) return EldenAdcArgument;
    if (a->quarantined || a->inflight) return a->error ? a->error : EldenAdcBusy;
    if (a->dirty) {
        uint8_t eoc = 0;
        if (adc_wait_idle(a) || adc_rd1(a, EldenAdcRegEoc, &eoc)) return a->error;
        if (eoc & 1u) return adc_fail(a, EldenAdcBusy, true);
        if (adc_wr(a, EldenAdcRegConfig, a->initial.config, 7)) return a->error;
        uint8_t seen[7];
        if (adc_rd(a, EldenAdcRegConfig, seen, 7)) return a->error;
        if (memcmp(seen, a->initial.config, 7) != 0) return adc_fail(a, EldenAdcIoError, true);
        a->dirty = false;
    }
    a->acquired = false;
    return EldenAdcOk;
}

/* ---------------- Scaling helpers ---------------- */

struct vadc_map_pt { int32_t x, y; };
static const struct vadc_map_pt adcmap7_100k[] = {
    { 4250657, -40960 }, { 3962085, -39936 }, { 3694875, -38912 }, { 3447322, -37888 },
    { 3217867, -36864 }, { 3005082, -35840 }, { 2807660, -34816 }, { 2624405, -33792 },
    { 2454218, -32768 }, { 2296094, -31744 }, { 2149108, -30720 }, { 2012414, -29696 },
    { 1885232, -28672 }, { 1766846, -27648 }, { 1656598, -26624 }, { 1553884, -25600 },
    { 1458147, -24576 }, { 1368873, -23552 }, { 1285590, -22528 }, { 1207863, -21504 },
    { 1135290, -20480 }, { 1067501, -19456 }, { 1004155, -18432 }, { 944935, -17408 },
    { 889550, -16384 },  { 837731, -15360 },  { 789229, -14336 },  { 743813, -13312 },
    { 701271, -12288 },  { 661405, -11264 },  { 624032, -10240 },  { 588982, -9216 },
    { 556100, -8192 },   { 525239, -7168 },   { 496264, -6144 },   { 469050, -5120 },
    { 443480, -4096 },   { 419448, -3072 },   { 396851, -2048 },   { 375597, -1024 },
    { 355598, 0 },       { 336775, 1024 },    { 319052, 2048 },    { 302359, 3072 },
    { 286630, 4096 },    { 271806, 5120 },    { 257829, 6144 },    { 244646, 7168 },
    { 232209, 8192 },    { 220471, 9216 },    { 209390, 10240 },   { 198926, 11264 },
    { 189040, 12288 },   { 179698, 13312 },   { 170868, 14336 },   { 162519, 15360 },
    { 154622, 16384 },   { 147150, 17408 },   { 140079, 18432 },   { 133385, 19456 },
    { 127046, 20480 },   { 121042, 21504 },   { 115352, 22528 },   { 109960, 23552 },
    { 104848, 24576 },   { 100000, 25600 },   { 95402, 26624 },    { 91038, 27648 },
    { 86897, 28672 },    { 82965, 29696 },    { 79232, 30720 },    { 75686, 31744 },
    { 72316, 32768 },    { 69114, 33792 },    { 66070, 34816 },    { 63176, 35840 },
    { 60423, 36864 },    { 57804, 37888 },    { 55312, 38912 },    { 52940, 39936 },
    { 50681, 40960 },    { 48531, 41984 },    { 46482, 43008 },    { 44530, 44032 },
    { 42670, 45056 },    { 40897, 46080 },    { 39207, 47104 },    { 37595, 48128 },
    { 36057, 49152 },    { 34590, 50176 },    { 33190, 51200 },    { 31853, 52224 },
    { 30577, 53248 },    { 29358, 54272 },    { 28194, 55296 },    { 27082, 56320 },
    { 26020, 57344 },    { 25004, 58368 },    { 24033, 59392 },    { 23104, 60416 },
    { 22216, 61440 },    { 21367, 62464 },    { 20554, 63488 },    { 19776, 64512 },
    { 19031, 65536 },    { 18318, 66560 },    { 17636, 67584 },    { 16982, 68608 },
    { 16355, 69632 },    { 15755, 70656 },    { 15180, 71680 },    { 14628, 72704 },
    { 14099, 73728 },    { 13592, 74752 },    { 13106, 75776 },    { 12640, 76800 },
    { 12192, 77824 },    { 11762, 78848 },    { 11350, 79872 },    { 10954, 80896 },
    { 10574, 81920 },    { 10209, 82944 },    { 9858, 83968 },     { 9521, 84992 },
    { 9197, 86016 },     { 8886, 87040 },     { 8587, 88064 },     { 8299, 89088 },
    { 8023, 90112 },     { 7757, 91136 },     { 7501, 92160 },     { 7254, 93184 },
    { 7017, 94208 },     { 6789, 95232 },     { 6570, 96256 },     { 6358, 97280 },
    { 6155, 98304 },     { 5959, 99328 },     { 5770, 100352 },    { 5588, 101376 },
    { 5412, 102400 },    { 5243, 103424 },    { 5080, 104448 },    { 4923, 105472 },
    { 4771, 106496 },    { 4625, 107520 },    { 4484, 108544 },    { 4348, 109568 },
    { 4217, 110592 },    { 4090, 111616 },    { 3968, 112640 },    { 3850, 113664 },
    { 3736, 114688 },    { 3626, 115712 },    { 3519, 116736 },    { 3417, 117760 },
    { 3317, 118784 },    { 3221, 119808 },    { 3129, 120832 },    { 3039, 121856 },
    { 2952, 122880 },    { 2868, 123904 },    { 2787, 124928 },    { 2709, 125952 },
    { 2633, 126976 },    { 2560, 128000 },    { 2489, 129024 },    { 2420, 130048 }
};

int elden_batt_therm_scale_mc(uint16_t raw, uint32_t full_scale, int *mc)
{
    if (!mc || !full_scale || raw >= full_scale) return EldenAdcRange;
    int64_t resistance = (int64_t)raw * 100000 / (int64_t)(full_scale - raw);
    if (resistance > INT32_MAX) return EldenAdcRange;
    unsigned n = (unsigned)(sizeof(adcmap7_100k) / sizeof(adcmap7_100k[0])), i = 0;
    while (i < n && adcmap7_100k[i].x > resistance) ++i;
    int value;
    if (!i) value = adcmap7_100k[0].y;
    else if (i == n) value = adcmap7_100k[n - 1].y;
    else {
        const struct vadc_map_pt *a = &adcmap7_100k[i - 1], *b = &adcmap7_100k[i];
        value = a->y + (int)(((int64_t)b->y - a->y) * (resistance - a->x) / ((int64_t)b->x - a->x));
    }
    /* Table values are in 1/1024 deg C * 1000 ≈ mC (note 25600 -> 25.00 C = 25000 mC; match UniXNU_elden exact formula). */
    *mc = value;
    return EldenAdcOk;
}

int elden_batt_volt_scale_mv(uint16_t raw, uint32_t full_scale, int *mv)
{
    if (!mv || !full_scale) return EldenAdcArgument;
    /* pre-scaling = 1/3, Vref = 1875 mV => full-scale = 5625 mV. */
    uint64_t scaled = ((uint64_t)raw * (uint64_t)(ELDEN_ADC_VREF_MV * 3u) + full_scale / 2u) / full_scale;
    *mv = (int)scaled;
    return EldenAdcOk;
}

int elden_batt_ocv_percent(int vbat_mv)
{
    /* High-voltage Li-ion single-cell (4.45V/4.40V) piecewise OCV estimate for Phase A fallback. */
    static const struct { int mv, pct; } curve[] = {
        { 3300,   0 }, { 3550,   5 }, { 3660,  10 }, { 3720,  20 },
        { 3770,  30 }, { 3810,  40 }, { 3860,  50 }, { 3920,  60 },
        { 4000,  70 }, { 4100,  80 }, { 4220,  90 }, { 4350, 100 }
    };
    const unsigned n = (unsigned)(sizeof(curve) / sizeof(curve[0]));
    if (vbat_mv <= curve[0].mv) return 0;
    if (vbat_mv >= curve[n - 1].mv) return 100;
    for (unsigned i = 1; i < n; i++) {
        if (vbat_mv <= curve[i].mv) {
            int dm = curve[i].mv - curve[i - 1].mv;
            int dp = curve[i].pct - curve[i - 1].pct;
            return curve[i - 1].pct + ((vbat_mv - curve[i - 1].mv) * dp + dm / 2) / dm;
        }
    }
    return 100;
}

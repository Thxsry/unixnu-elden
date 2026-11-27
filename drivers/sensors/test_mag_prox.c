/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for Magnetometer / Compass (elden_sns_convert_mag, ReportInterval clamp/Hz)
 * and Proximity (SSC 769/1031 protobuf parsing, raw_adc clamping, and FAR/NEAR decoding). */
#include "EldenSensorService.h"
#include "SensorsPb.h"
#include "SensorsSsc.h"
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t f32_bits(float v)
{
    uint32_t b = 0u;
    memcpy(&b, &v, sizeof(b));
    return b;
}

static void test_mag_convert(void)
{
    /* 1. Default TB322FC SSC body frame matches Apple iOS body frame: ios = (+ssc_x, +ssc_y, +ssc_z) in Q16.16 uT. */
    uint32_t raw[3] = { f32_bits(25.5f), f32_bits(-40.25f), f32_bits(48.75f) };
    int32_t out[3] = { 0, 0, 0 };
    elden_sns_convert_mag(raw, 0u, out);
    assert(out[0] ==  (int32_t)(25.5 * 65536.0));    /* +1671168 */
    assert(out[1] == -(int32_t)(40.25 * 65536.0));   /* -2637824 */
    assert(out[2] ==  (int32_t)(48.75 * 65536.0));   /* +3194880 */

    /* Exact +/-1.0 uT and +/-0.0 uT. */
    uint32_t unit[3] = { 0x3f800000u, 0xbf800000u, 0x3f800000u }; /* (+1, -1, +1) */
    elden_sns_convert_mag(unit, 0u, out);
    assert(out[0] == 65536 && out[1] == -65536 && out[2] == 65536);

    uint32_t zeros[3] = { 0x00000000u, 0x80000000u, 0x00000001u }; /* +0, -0, subnormal */
    elden_sns_convert_mag(zeros, 0u, out);
    assert(out[0] == 0 && out[1] == 0 && out[2] == 0);

    /* 2. sns-mag-axis override bitmask (bit0..3: FLIP_X, FLIP_Y, FLIP_Z, SWAP_XY before flips). */
    uint32_t distinct[3] = { f32_bits(10.0f), f32_bits(20.0f), f32_bits(30.0f) };
    /* Baseline (+x, +y, +z) = (+10, +20, +30) */
    elden_sns_convert_mag(distinct, 0u, out);
    assert(out[0] ==  10 * 65536 && out[1] ==  20 * 65536 && out[2] ==  30 * 65536);

    elden_sns_convert_mag(distinct, ELDEN_SNS_AXIS_FLIP_X, out);
    assert(out[0] == -10 * 65536 && out[1] ==  20 * 65536 && out[2] ==  30 * 65536);

    elden_sns_convert_mag(distinct, ELDEN_SNS_AXIS_FLIP_Y, out);
    assert(out[0] ==  10 * 65536 && out[1] == -20 * 65536 && out[2] ==  30 * 65536);

    elden_sns_convert_mag(distinct, ELDEN_SNS_AXIS_FLIP_Z, out);
    assert(out[0] ==  10 * 65536 && out[1] ==  20 * 65536 && out[2] == -30 * 65536);

    /* SWAP_XY swaps (+10, +20) -> (+20, +10). */
    elden_sns_convert_mag(distinct, ELDEN_SNS_AXIS_SWAP_XY, out);
    assert(out[0] ==  20 * 65536 && out[1] ==  10 * 65536 && out[2] ==  30 * 65536);

    /* SWAP_XY | FLIP_X flips the post-swap X (+20 -> -20), leaving Y=+10. */
    elden_sns_convert_mag(distinct, ELDEN_SNS_AXIS_SWAP_XY | ELDEN_SNS_AXIS_FLIP_X, out);
    assert(out[0] == -20 * 65536 && out[1] ==  10 * 65536 && out[2] ==  30 * 65536);

    /* All 4 bits set: swap -> (+20, +10, +30), flip all -> (-20, -10, -30). */
    elden_sns_convert_mag(distinct,
                          ELDEN_SNS_AXIS_SWAP_XY | ELDEN_SNS_AXIS_FLIP_X |
                          ELDEN_SNS_AXIS_FLIP_Y | ELDEN_SNS_AXIS_FLIP_Z,
                          out);
    assert(out[0] == -20 * 65536 && out[1] == -10 * 65536 && out[2] == -30 * 65536);

    /* 3. NaN / +Inf / -Inf -> 0 (never garbage or crash). */
    uint32_t specials[3] = { 0x7fc00000u, 0x7f800000u, 0xff800000u }; /* qNaN, +Inf, -Inf */
    elden_sns_convert_mag(specials, 0u, out);
    assert(out[0] == 0 && out[1] == 0 && out[2] == 0);

    uint32_t snan[3] = { 0x7f800001u, 0xffc00001u, 0x7fffffffu };
    elden_sns_convert_mag(snan, ELDEN_SNS_AXIS_FLIP_X | ELDEN_SNS_AXIS_SWAP_XY, out);
    assert(out[0] == 0 && out[1] == 0 && out[2] == 0);

    /* 4. Saturation near/above +/-32768 uT (Q16.16 INT32_MAX limit). */
    uint32_t sat_pos[3] = { f32_bits(40000.0f), f32_bits(1.0e20f), f32_bits(1.0e38f) };
    elden_sns_convert_mag(sat_pos, 0u, out);
    assert(out[0] ==  INT32_MAX);
    assert(out[1] ==  INT32_MAX);
    assert(out[2] ==  INT32_MAX);

    uint32_t sat_neg[3] = { f32_bits(-40000.0f), f32_bits(-1.0e20f), f32_bits(-1.0e38f) };
    elden_sns_convert_mag(sat_neg, 0u, out);
    assert(out[0] == -INT32_MAX);
    assert(out[1] == -INT32_MAX);
    assert(out[2] == -INT32_MAX);

    /* 5. ReportInterval clamping (0=pause, nonzero -> [20000, 100000] us -> [10, 50] Hz). */
    assert(elden_mag_clamp_interval_us(0u) == 0u);
    assert(elden_mag_clamp_interval_us(1u) == 20000u);
    assert(elden_mag_clamp_interval_us(10000u) == 20000u);
    assert(elden_mag_clamp_interval_us(20000u) == 20000u);
    assert(elden_mag_clamp_interval_us(40000u) == 40000u);
    assert(elden_mag_clamp_interval_us(100000u) == 100000u);
    assert(elden_mag_clamp_interval_us(500000u) == 100000u);

    assert(elden_mag_interval_to_hz(0u) == 0u);
    assert(elden_mag_interval_to_hz(10000u) == 50u);
    assert(elden_mag_interval_to_hz(20000u) == 50u);
    assert(elden_mag_interval_to_hz(40000u) == 25u);
    assert(elden_mag_interval_to_hz(100000u) == 10u);
    assert(elden_mag_interval_to_hz(999999u) == 10u);
    assert(elden_sns_hz_to_f32bits(50u) == 0x42480000u);
    assert(elden_sns_hz_to_f32bits(25u) == 0x41c80000u);
    assert(elden_sns_hz_to_f32bits(10u) == 0x41200000u);
}

static uint32_t build_prox_event_msg(uint8_t *buf, uint32_t cap, const SscSuid *suid,
                                     uint32_t msg_id, uint64_t ts,
                                     uint64_t prox_type, uint64_t raw_adc, uint64_t status)
{
    uint8_t payload[64];
    SpbOut po;
    spb_out(&po, payload, sizeof(payload));
    spb_put_varint(&po, 1, prox_type);
    spb_put_varint(&po, 2, raw_adc);
    spb_put_varint(&po, 3, status);
    uint32_t plen = spb_done(&po);
    assert(plen > 0u);

    SpbOut mo;
    spb_out(&mo, buf, cap);
    uint32_t sm = spb_open(&mo, 1);
    spb_put_fixed64(&mo, 1, suid->low);
    spb_put_fixed64(&mo, 2, suid->high);
    spb_close(&mo, sm);

    uint32_t em = spb_open(&mo, 2);
    spb_put_fixed32(&mo, 1, msg_id);
    spb_put_fixed64(&mo, 2, ts);
    spb_put_bytes(&mo, 3, payload, plen);
    spb_close(&mo, em);
    return spb_done(&mo);
}

static void test_proximity_parse_and_clamp(void)
{
    const SscSuid prox_suid = { 0x1122334455667788ULL, 0x99aabbccddeeff00ULL };
    uint8_t frame[128];

    /* 1. SSC_MSG_PROXIMITY_EVENT (769): FAR (0), raw_adc=820, status=3 */
    uint32_t flen = build_prox_event_msg(frame, sizeof(frame), &prox_suid,
                                         SSC_MSG_PROXIMITY_EVENT, 123456789ULL,
                                         SSC_PROXIMITY_FAR, 820ULL, 3ULL);
    assert(flen > 0u);
    SscEvents evs;
    SscEvent ev;
    assert(ssc_events_open(&evs, frame, flen) == 0 && evs.has_suid && ssc_suid_equal(&evs.suid, &prox_suid));
    assert(ssc_events_next(&evs, &ev) == 1 && ev.msg_id == SSC_MSG_PROXIMITY_EVENT);

    SscProximityEvent pev;
    assert(ssc_parse_proximity_event(ev.payload, ev.length, &pev) == 0);
    assert(pev.type == SSC_PROXIMITY_FAR && pev.raw_adc == 820ULL && pev.status == 3);

    bool near = true;
    uint32_t mask = 0xdeadbeefu, level = 0u;
    assert(elden_sns_decode_proximity(pev.type, pev.raw_adc, false, &near, &mask, &level));
    assert(!near && mask == 0u && level == 820u);

    /* 2. SSC_MSG_PROXIMITY_RECURRENT (1031): NEAR (1), raw_adc=2750, status=3 */
    flen = build_prox_event_msg(frame, sizeof(frame), &prox_suid,
                                SSC_MSG_PROXIMITY_RECURRENT, 223456789ULL,
                                SSC_PROXIMITY_NEAR, 2750ULL, 3ULL);
    assert(flen > 0u);
    assert(ssc_events_open(&evs, frame, flen) == 0 && ssc_events_next(&evs, &ev) == 1);
    assert(ev.msg_id == SSC_MSG_PROXIMITY_RECURRENT);
    assert(ssc_parse_proximity_event(ev.payload, ev.length, &pev) == 0);
    assert(pev.type == SSC_PROXIMITY_NEAR && pev.raw_adc == 2750ULL && pev.status == 3);

    assert(elden_sns_decode_proximity(pev.type, pev.raw_adc, false, &near, &mask, &level));
    assert(near && mask == ELDEN_HID_PROX_MASK_NEAR && level == 2750u);

    /* Inverted mode (sns-prox=2): NEAR -> FAR (mask=0), FAR -> NEAR (mask=0x440). */
    assert(elden_sns_decode_proximity(SSC_PROXIMITY_NEAR, 2750ULL, true, &near, &mask, &level));
    assert(!near && mask == 0u && level == 2750u);
    assert(elden_sns_decode_proximity(SSC_PROXIMITY_FAR, 820ULL, true, &near, &mask, &level));
    assert(near && mask == ELDEN_HID_PROX_MASK_NEAR && level == 820u);

    /* 3. 64-bit raw_adc clamping to 32-bit IOHIDEvent level. */
    assert(elden_sns_clamp_prox_level(0ULL) == 0u);
    assert(elden_sns_clamp_prox_level(0xffffffffULL) == UINT32_MAX);
    assert(elden_sns_clamp_prox_level(0x100000000ULL) == UINT32_MAX);
    assert(elden_sns_clamp_prox_level(UINT64_MAX) == UINT32_MAX);

    flen = build_prox_event_msg(frame, sizeof(frame), &prox_suid,
                                SSC_MSG_PROXIMITY_EVENT, 333ULL,
                                SSC_PROXIMITY_NEAR, 0x0000000212345678ULL, 3ULL);
    assert(ssc_events_open(&evs, frame, flen) == 0 && ssc_events_next(&evs, &ev) == 1);
    assert(ssc_parse_proximity_event(ev.payload, ev.length, &pev) == 0);
    assert(elden_sns_decode_proximity(pev.type, pev.raw_adc, false, &near, &mask, &level));
    assert(near && mask == ELDEN_HID_PROX_MASK_NEAR && level == UINT32_MAX);

    /* 4. Reject invalid ssc_type values and malformed protobuf payloads. */
    assert(!elden_sns_decode_proximity(-1, 100ULL, false, &near, &mask, &level));
    assert(!elden_sns_decode_proximity(2, 100ULL, false, &near, &mask, &level));
    assert(!elden_sns_decode_proximity(99, 100ULL, true, &near, &mask, &level));

    /* Missing required field 1 (only field 2 raw_adc present) must fail ssc_parse_proximity_event. */
    uint8_t bad_no_type[16];
    SpbOut bo;
    spb_out(&bo, bad_no_type, sizeof(bad_no_type));
    spb_put_varint(&bo, 2, 1500ULL);
    assert(ssc_parse_proximity_event(bad_no_type, spb_done(&bo), &pev) == -1);

    /* Truncated varint must fail ssc_parse_proximity_event. */
    const uint8_t bad_trunc[2] = { 0x08u, 0x80u };
    assert(ssc_parse_proximity_event(bad_trunc, sizeof(bad_trunc), &pev) == -1);
}

static void test_screen_off_gating(void)
{
    /* Screen ON -> OFF: pause active streams, no-op already HID-paused streams */
    assert(elden_sns_screen_gate_action(false, true, false) == ELDEN_SNS_GATE_PAUSE);
    assert(elden_sns_screen_gate_action(false, true, true) == ELDEN_SNS_GATE_NOOP);
    /* Screen OFF -> ON: resume non-HID-paused streams, keep HID-paused streams off */
    assert(elden_sns_screen_gate_action(true, false, false) == ELDEN_SNS_GATE_RESUME);
    assert(elden_sns_screen_gate_action(true, false, true) == ELDEN_SNS_GATE_NOOP);
    /* No state change -> always no-op */
    assert(elden_sns_screen_gate_action(false, false, false) == ELDEN_SNS_GATE_NOOP);
    assert(elden_sns_screen_gate_action(false, false, true) == ELDEN_SNS_GATE_NOOP);
    assert(elden_sns_screen_gate_action(true, true, false) == ELDEN_SNS_GATE_NOOP);
    assert(elden_sns_screen_gate_action(true, true, true) == ELDEN_SNS_GATE_NOOP);
}

int main(void)
{
    test_mag_convert();
    test_proximity_parse_and_clamp();
    test_screen_off_gating();
    printf("PASS: test_mag_prox (elden_sns_convert_mag [-x,-y,+z/axis-mask/NaN/Inf/sat], mag interval/Hz, SSC 769/1031 prox parse & clamp, screen-off gate)\n");
    return 0;
}

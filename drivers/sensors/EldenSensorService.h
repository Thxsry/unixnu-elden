/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Owned IOHIDEventService subclasses (EldenAccelService, EldenGyroService, EldenAlsService, EldenHallService,
 * EldenMagService, EldenProximityService) & pure integer sensor math for TB322FC (iPadOS 27.2.1 / 24B156).
 * Zero floating-point instructions! */
#ifndef ELDEN_SENSOR_SERVICE_H
#define ELDEN_SENSOR_SERVICE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
class IOService;
extern "C" {
#else
struct IOService;
#endif

/* Apple HID Vendor usage constants for IMU, ALS, Proximity, Compass/Mag, and Smart Cover / Hall sensors. */
#define ELDEN_HID_PAGE_APPLE_VENDOR       0xFF00u
#define ELDEN_HID_USAGE_APPLE_ACCEL       0x0003u
#define ELDEN_HID_USAGE_APPLE_ALS         0x0004u
#define ELDEN_HID_USAGE_APPLE_PROX        0x0008u
#define ELDEN_HID_USAGE_APPLE_GYRO        0x0009u
#define ELDEN_HID_USAGE_APPLE_COMPASS     0x000Au
#define ELDEN_HID_USAGE_APPLE_COVER_ALT   0x000Bu
#define ELDEN_HID_USAGE_APPLE_HALL        0x0029u

#define ELDEN_HID_PAGE_SMART_COVER        0xFF09u
#define ELDEN_HID_USAGE_SMART_COVER_STATE 0x0001u

#define ELDEN_HID_EVENT_TYPE_KEYBOARD     3u
#define ELDEN_HID_EVENT_TYPE_ALS          12u
#define ELDEN_HID_EVENT_TYPE_PROXIMITY    14u

/* Binary-verified 24B156 proximity detectionMask bits (IOHIDEventDriver + backboardd). */
#define ELDEN_HID_PROX_MASK_LARGE_BODY    0x0040u /* kIOHIDProximityDetectionLargeBodyContact (bit 6) */
#define ELDEN_HID_PROX_MASK_OPTICAL       0x0400u /* backboardd optical object-within-range (bit 10) */
#define ELDEN_HID_PROX_MASK_NEAR          (ELDEN_HID_PROX_MASK_LARGE_BODY | ELDEN_HID_PROX_MASK_OPTICAL)

#define ELDEN_SNS_LOCATION_ACCEL          0x454C4441u /* 'ELDA' */
#define ELDEN_SNS_LOCATION_GYRO           0x454C4447u /* 'ELDG' */
#define ELDEN_SNS_LOCATION_ALS            0x454C444Cu /* 'ELDL' */
#define ELDEN_SNS_LOCATION_HALL           0x454C4448u /* 'ELDH' */
#define ELDEN_SNS_LOCATION_MAG            0x454C444Du /* 'ELDM' */
#define ELDEN_SNS_LOCATION_PROX           0x454C4450u /* 'ELDP' */

#define ELDEN_SNS_DEFAULT_INTERVAL_US     10000u  /* 100 Hz */
#define ELDEN_SNS_MIN_INTERVAL_US         5000u   /* 200 Hz */
#define ELDEN_SNS_MAX_INTERVAL_US         100000u /* 10 Hz */

#define ELDEN_ALS_DEFAULT_INTERVAL_US     250000u  /* 4 Hz */
#define ELDEN_ALS_MIN_INTERVAL_US         100000u  /* 10 Hz */
#define ELDEN_ALS_MAX_INTERVAL_US         1000000u /* 1 Hz */
#define ELDEN_ALS_MAX_LUX                 1000000u

#define ELDEN_MAG_DEFAULT_INTERVAL_US     20000u  /* 50 Hz */
#define ELDEN_MAG_MIN_INTERVAL_US         20000u  /* 50 Hz */
#define ELDEN_MAG_MAX_INTERVAL_US         100000u /* 10 Hz */

/* Integer-only IEEE-754 float32 -> IOFixed 16.16 scale constants:
 *   Accel m/s^2 -> G    : 1 / 9.80665 = 0.1019716213 -> round(val * 2^30) = 109491193
 *   Gyro  rad/s -> deg/s: 180 / pi    = 57.295779513 -> round(val * 2^24) = 961263687
 *   Gyro  rad/s -> rad/s: 1.0                        -> 1 << 30
 *   Mag   uT    -> uT   : 1.0 (CLMagnetometer direct)-> 1 << 30 */
#define ELDEN_SNS_SCALE_ACCEL_G_NUM       109491193LL
#define ELDEN_SNS_SCALE_ACCEL_G_SHIFT     30
#define ELDEN_SNS_SCALE_GYRO_DEG_NUM      961263687LL
#define ELDEN_SNS_SCALE_GYRO_DEG_SHIFT    24
#define ELDEN_SNS_SCALE_GYRO_RAD_NUM      (1LL << 30)
#define ELDEN_SNS_SCALE_GYRO_RAD_SHIFT    30
#define ELDEN_SNS_SCALE_MAG_UT_NUM        (1LL << 30)
#define ELDEN_SNS_SCALE_MAG_UT_SHIFT      30

/* sns-axis boot-arg override bitmask:
 *   bit 0 (0x01): negate X
 *   bit 1 (0x02): negate Y
 *   bit 2 (0x04): negate Z
 *   bit 3 (0x08): swap X and Y (applied before sign flips)
 *   bit 4 (0x10): negate all 3 gyro axes (gyro-only sign toggle) */
#define ELDEN_SNS_AXIS_FLIP_X             (1u << 0)
#define ELDEN_SNS_AXIS_FLIP_Y             (1u << 1)
#define ELDEN_SNS_AXIS_FLIP_Z             (1u << 2)
#define ELDEN_SNS_AXIS_SWAP_XY            (1u << 3)
#define ELDEN_SNS_AXIS_GYRO_NEG           (1u << 4)

/* Convert IEEE-754 binary32 bits -> IOFixed 16.16 multiplied by (scale_num / 2^scale_shift).
 * Pure 64-bit integer arithmetic: zero floating-point instructions! */
static inline int32_t elden_sns_f32_to_iofixed(uint32_t bits, int64_t scale_num, int scale_shift)
{
    uint32_t neg     = (bits >> 31) & 1u;
    uint32_t raw_exp = (bits >> 23) & 0xffu;
    uint32_t frac    = bits & 0x7fffffu;
    if (raw_exp == 0xffu || raw_exp == 0u) return 0; /* NaN / Inf / 0 / subnormal */

    int exp = (int)raw_exp - 127;
    uint64_t sig  = (1ULL << 23) | (uint64_t)frac;
    uint64_t prod = sig * (uint64_t)scale_num; /* < 2^55 */
    int sh = exp - 7 - scale_shift;

    uint64_t mag = 0u;
    if (sh >= 0) {
        if (sh >= 40 || (prod >> (63 - sh)) != 0u) {
            mag = (uint64_t)INT32_MAX;
        } else {
            mag = prod << sh;
        }
    } else {
        int rsh = -sh;
        if (rsh >= 63) {
            mag = 0u;
        } else {
            mag = (prod + (1ULL << (rsh - 1))) >> rsh;
        }
    }
    if (mag > (uint64_t)INT32_MAX) mag = (uint64_t)INT32_MAX;
    return neg ? -(int32_t)mag : (int32_t)mag;
}

static inline int32_t elden_sns_neg_i32(int32_t v)
{
    return (v == INT32_MIN) ? INT32_MAX : -v;
}

/* Convert raw TB322FC SSC accelerometer IEEE-754 float32 triplet (m/s^2) to Apple IOHIDEvent IOFixed (G):
 *   TB322FC SSC outputs standard Android body frame (upright Portrait = (0, +g, 0), FaceUp = (0, 0, +g)).
 *   Apple IOHIDEvent uses gravity-aligned G (upright Portrait = (0, -1, 0), FaceUp = (0, 0, -1)):
 *     ios_x = -ssc_x / 9.80665, ios_y = -ssc_y / 9.80665, ios_z = -ssc_z / 9.80665. */
static inline void elden_sns_convert_accel(const uint32_t raw_bits[3], uint32_t axis_mask, int32_t out_fixed[3])
{
    int32_t x =  elden_sns_neg_i32(
                 elden_sns_f32_to_iofixed(raw_bits[0], ELDEN_SNS_SCALE_ACCEL_G_NUM, ELDEN_SNS_SCALE_ACCEL_G_SHIFT));
    int32_t y =  elden_sns_neg_i32(
                 elden_sns_f32_to_iofixed(raw_bits[1], ELDEN_SNS_SCALE_ACCEL_G_NUM, ELDEN_SNS_SCALE_ACCEL_G_SHIFT));
    int32_t z =  elden_sns_neg_i32(
                 elden_sns_f32_to_iofixed(raw_bits[2], ELDEN_SNS_SCALE_ACCEL_G_NUM, ELDEN_SNS_SCALE_ACCEL_G_SHIFT));

    if (axis_mask & ELDEN_SNS_AXIS_SWAP_XY) { int32_t t = x; x = y; y = t; }
    if (axis_mask & ELDEN_SNS_AXIS_FLIP_X)  x = elden_sns_neg_i32(x);
    if (axis_mask & ELDEN_SNS_AXIS_FLIP_Y)  y = elden_sns_neg_i32(y);
    if (axis_mask & ELDEN_SNS_AXIS_FLIP_Z)  z = elden_sns_neg_i32(z);

    out_fixed[0] = x;
    out_fixed[1] = y;
    out_fixed[2] = z;
}

/* Convert raw TB322FC SSC gyroscope IEEE-754 float32 triplet (rad/s) to Apple IOHIDEvent IOFixed (deg/s or rad/s):
 *   TB322FC SSC body frame matches Apple iOS body frame (+X right, +Y up, +Z out of screen):
 *     ios_gx = +ssc_gx, ios_gy = +ssc_gy, ios_gz = +ssc_gz. */
static inline void elden_sns_convert_gyro(const uint32_t raw_bits[3], bool to_deg, uint32_t axis_mask, int32_t out_fixed[3])
{
    int64_t num = to_deg ? ELDEN_SNS_SCALE_GYRO_DEG_NUM   : ELDEN_SNS_SCALE_GYRO_RAD_NUM;
    int     sh  = to_deg ? ELDEN_SNS_SCALE_GYRO_DEG_SHIFT : ELDEN_SNS_SCALE_GYRO_RAD_SHIFT;

    int32_t x = elden_sns_f32_to_iofixed(raw_bits[0], num, sh);
    int32_t y = elden_sns_f32_to_iofixed(raw_bits[1], num, sh);
    int32_t z = elden_sns_f32_to_iofixed(raw_bits[2], num, sh);

    if (axis_mask & ELDEN_SNS_AXIS_SWAP_XY)  { int32_t t = x; x = y; y = t; }
    if (axis_mask & ELDEN_SNS_AXIS_FLIP_X)   x = elden_sns_neg_i32(x);
    if (axis_mask & ELDEN_SNS_AXIS_FLIP_Y)   y = elden_sns_neg_i32(y);
    if (axis_mask & ELDEN_SNS_AXIS_FLIP_Z)   z = elden_sns_neg_i32(z);
    if (axis_mask & ELDEN_SNS_AXIS_GYRO_NEG) {
        x = elden_sns_neg_i32(x);
        y = elden_sns_neg_i32(y);
        z = elden_sns_neg_i32(z);
    }

    out_fixed[0] = x;
    out_fixed[1] = y;
    out_fixed[2] = z;
}

/* Convert raw TB322FC SSC magnetometer IEEE-754 float32 triplet (uT) to Apple IOHIDEvent IOFixed (uT):
 *   locationd CLMagnetometer expects Q16.16 directly in uT (scale 1.0 = 1<<30 >> 30).
 *   TB322FC SSC body frame matches Apple iOS body frame: ios_mx = +ssc_mx, ios_my = +ssc_my, ios_mz = +ssc_mz.
 *   Optional sns-mag-axis override bitmask (bit0..3: FLIP_X/Y/Z, SWAP_XY before flips). Zero FP ops! */
static inline void elden_sns_convert_mag(const uint32_t raw_bits[3], uint32_t axis_mask, int32_t out_fixed[3])
{
    int32_t x = elden_sns_f32_to_iofixed(raw_bits[0], ELDEN_SNS_SCALE_MAG_UT_NUM, ELDEN_SNS_SCALE_MAG_UT_SHIFT);
    int32_t y = elden_sns_f32_to_iofixed(raw_bits[1], ELDEN_SNS_SCALE_MAG_UT_NUM, ELDEN_SNS_SCALE_MAG_UT_SHIFT);
    int32_t z = elden_sns_f32_to_iofixed(raw_bits[2], ELDEN_SNS_SCALE_MAG_UT_NUM, ELDEN_SNS_SCALE_MAG_UT_SHIFT);

    if (axis_mask & ELDEN_SNS_AXIS_SWAP_XY) { int32_t t = x; x = y; y = t; }
    if (axis_mask & ELDEN_SNS_AXIS_FLIP_X)  x = elden_sns_neg_i32(x);
    if (axis_mask & ELDEN_SNS_AXIS_FLIP_Y)  y = elden_sns_neg_i32(y);
    if (axis_mask & ELDEN_SNS_AXIS_FLIP_Z)  z = elden_sns_neg_i32(z);

    out_fixed[0] = x;
    out_fixed[1] = y;
    out_fixed[2] = z;
}

/* Convert unsigned integer Hz -> IEEE-754 float32 bits using pure integer ops (100 -> 0x42c80000). */
static inline uint32_t elden_sns_hz_to_f32bits(uint32_t hz)
{
    if (hz == 0u) return 0u;
    uint32_t msb = 31u;
    while (msb > 0u && ((hz & (1u << msb)) == 0u)) --msb;
    uint32_t mant = (msb <= 23u) ? ((hz << (23u - msb)) & 0x7fffffu)
                                 : ((hz >> (msb - 23u)) & 0x7fffffu);
    return ((msb + 127u) << 23) | mant;
}

/* Clamp a requested HID ReportInterval (us) to [5000, 100000] (10..200 Hz). */
static inline uint32_t elden_sns_clamp_interval_us(uint32_t us)
{
    if (us == 0u) return ELDEN_SNS_DEFAULT_INTERVAL_US;
    if (us < ELDEN_SNS_MIN_INTERVAL_US) return ELDEN_SNS_MIN_INTERVAL_US;
    if (us > ELDEN_SNS_MAX_INTERVAL_US) return ELDEN_SNS_MAX_INTERVAL_US;
    return us;
}

/* Clamp a requested ALS HID ReportInterval (us): 0 = pause, nonzero -> [100000, 1000000] (1..10 Hz). */
static inline uint32_t elden_als_clamp_interval_us(uint32_t us)
{
    if (us == 0u) return 0u;
    if (us < ELDEN_ALS_MIN_INTERVAL_US) return ELDEN_ALS_MIN_INTERVAL_US;
    if (us > ELDEN_ALS_MAX_INTERVAL_US) return ELDEN_ALS_MAX_INTERVAL_US;
    return us;
}

/* Convert ALS ReportInterval (us) to integer Hz in [1, 10], or 0 when paused. */
static inline uint32_t elden_als_interval_to_hz(uint32_t us)
{
    uint32_t clamped = elden_als_clamp_interval_us(us);
    if (clamped == 0u) return 0u;
    uint32_t hz = (1000000u + clamped / 2u) / clamped;
    if (hz < 1u) hz = 1u;
    if (hz > 10u) hz = 10u;
    return hz;
}

/* Clamp a requested Magnetometer HID ReportInterval (us): 0 = pause, nonzero -> [20000, 100000] (10..50 Hz). */
static inline uint32_t elden_mag_clamp_interval_us(uint32_t us)
{
    if (us == 0u) return 0u;
    if (us < ELDEN_MAG_MIN_INTERVAL_US) return ELDEN_MAG_MIN_INTERVAL_US;
    if (us > ELDEN_MAG_MAX_INTERVAL_US) return ELDEN_MAG_MAX_INTERVAL_US;
    return us;
}

/* Convert Magnetometer ReportInterval (us) to integer Hz in [10, 50], or 0 when paused. */
static inline uint32_t elden_mag_interval_to_hz(uint32_t us)
{
    uint32_t clamped = elden_mag_clamp_interval_us(us);
    if (clamped == 0u) return 0u;
    uint32_t hz = (1000000u + clamped / 2u) / clamped;
    if (hz < 10u) hz = 10u;
    if (hz > 50u) hz = 50u;
    return hz;
}

/* Screen-off power gating policy for continuous streaming sensors (accel/gyro/mag).
 * Hall (Smart Cover), ALS, and Proximity remain on-change so cover wake is never impacted. */
enum EldenSnsGateAction {
    ELDEN_SNS_GATE_NOOP   = 0,
    ELDEN_SNS_GATE_PAUSE  = 1,
    ELDEN_SNS_GATE_RESUME = 2,
};

static inline enum EldenSnsGateAction elden_sns_screen_gate_action(bool prev_off, bool now_off, bool hid_paused)
{
    if (prev_off == now_off || hid_paused) return ELDEN_SNS_GATE_NOOP;
    return now_off ? ELDEN_SNS_GATE_PAUSE : ELDEN_SNS_GATE_RESUME;
}

/* Clamp 64-bit SSC proximity raw_adc to 32-bit IOHIDEvent proximity level. */
static inline uint32_t elden_sns_clamp_prox_level(uint64_t raw_adc)
{
    return (raw_adc > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)raw_adc;
}

/* Validate and decode SSC proximity event (0=FAR, 1=NEAR) into IOHIDEvent proximity mask & clamped level.
 * Returns false on invalid ssc_type so unknown values never trigger touch suppression. Zero FP ops! */
static inline bool elden_sns_decode_proximity(int64_t ssc_type, uint64_t raw_adc, bool invert,
                                              bool *out_near, uint32_t *out_mask, uint32_t *out_level)
{
    if (ssc_type != 0 && ssc_type != 1) return false;
    bool near = (ssc_type == 1);
    if (invert) near = !near;
    if (out_near)  *out_near  = near;
    if (out_mask)  *out_mask  = near ? ELDEN_HID_PROX_MASK_NEAR : 0u;
    if (out_level) *out_level = elden_sns_clamp_prox_level(raw_adc);
    return true;
}

/* Convert IEEE-754 binary32 bits -> non-negative rounded uint32_t clamped to [0, max_val].
 * Negative values, -0.0, subnormals, and NaN return 0; +Inf/overflow clamp to max_val. Zero FP ops! */
static inline uint32_t elden_sns_f32_to_u32_clamped(uint32_t bits, uint32_t max_val)
{
    uint32_t sign    = (bits >> 31) & 1u;
    uint32_t raw_exp = (bits >> 23) & 0xffu;
    uint32_t frac    = bits & 0x7fffffu;
    if (sign != 0u) return 0u;
    if (raw_exp == 0xffu) return (frac != 0u) ? 0u : max_val;
    if (raw_exp < 127u) {
        /* [0.5, 1.0) rounds up to 1; strictly below 0.5 rounds to 0. */
        return (raw_exp == 126u && max_val >= 1u) ? 1u : 0u;
    }

    int exp = (int)raw_exp - 127;
    if (exp >= 32) return max_val;
    uint64_t sig = (1ULL << 23) | (uint64_t)frac;
    uint64_t val = 0u;
    if (exp >= 23) {
        val = sig << (exp - 23);
    } else {
        int rsh = 23 - exp;
        val = (sig + (1ULL << (rsh - 1))) >> rsh;
    }
    return (val > (uint64_t)max_val) ? max_val : (uint32_t)val;
}

/* Decode IEEE-754 binary32 Hall sensor state (0.0f = open, 1.0f = closed).
 * Returns true for valid binary values (~0.0 or ~1.0); returns false on NaN/Inf/negative/>1.5f
 * so unexpected boot values cannot falsely lock the device. Zero FP ops! */
static inline bool elden_sns_f32_to_hall_state(uint32_t bits, bool *out_closed)
{
    if (!out_closed) return false;
    uint32_t sign    = (bits >> 31) & 1u;
    uint32_t raw_exp = (bits >> 23) & 0xffu;
    uint32_t frac    = bits & 0x7fffffu;
    if (raw_exp == 0xffu) return false; /* NaN / Inf */
    if (raw_exp == 0u) {
        *out_closed = false; /* +/-0.0 or subnormal ~0 */
        return true;
    }
    if (sign != 0u) return false; /* negative non-zero is unexpected */
    if (raw_exp < 126u) {
        *out_closed = false; /* (0, 0.5) -> open */
        return true;
    }
    if (raw_exp == 126u || (raw_exp == 127u && frac <= 0x400000u)) {
        *out_closed = true;  /* [0.5, 1.5] -> closed */
        return true;
    }
    return false; /* > 1.5f is unexpected */
}

/* Callback invoked when setProperties("ReportInterval") updates a sensor's polling interval. */
typedef void (*EldenSensorRateCb)(void *ctx, uint32_t interval_us);

/* Register EldenAccelService, EldenGyroService, EldenAlsService, EldenHallService,
 * EldenMagService, & EldenProximityService OSMetaClasses. */
int elden_sensor_services_register(void);

#ifdef __cplusplus
IOService *elden_accel_service_create(EldenSensorRateCb rate_cb, void *rate_ctx);
IOService *elden_gyro_service_create(EldenSensorRateCb rate_cb, void *rate_ctx);
IOService *elden_als_service_create(EldenSensorRateCb rate_cb, void *rate_ctx);
IOService *elden_hall_service_create(void);
IOService *elden_mag_service_create(EldenSensorRateCb rate_cb, void *rate_ctx);
IOService *elden_prox_service_create(void);
int elden_accel_service_dispatch(IOService *service, int32_t fx, int32_t fy, int32_t fz, uint64_t timestamp);
int elden_gyro_service_dispatch(IOService *service, int32_t gx, int32_t gy, int32_t gz, uint64_t timestamp);
int elden_als_service_dispatch(IOService *service, uint32_t lux, uint32_t raw_adc, uint64_t timestamp);
int elden_hall_service_dispatch(IOService *service, bool closed, uint64_t timestamp);
int elden_mag_service_dispatch(IOService *service, int32_t mx, int32_t my, int32_t mz, uint64_t timestamp);
int elden_prox_service_dispatch(IOService *service, uint32_t mask, uint32_t level, uint64_t timestamp);
void elden_sensor_service_counters(IOService *service, bool is_gyro, uint32_t out[3]);
void elden_als_service_counters(IOService *service, uint32_t out[4]);
void elden_hall_service_counters(IOService *service, uint32_t out[3]);
void elden_mag_service_counters(IOService *service, uint32_t out[3]);
void elden_prox_service_counters(IOService *service, uint32_t out[4]);
}
#endif

#endif /* ELDEN_SENSOR_SERVICE_H */

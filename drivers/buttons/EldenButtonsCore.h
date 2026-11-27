/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Physical button hardware core for Lenovo Legion Y700 Gen 4 (TB322FC / elden / SM8750P).
 *
 * Exact TB322FC bindings (verified from sm8750-lenovo-elden.dts, pmk8550.dtsi, pm8550.dtsi):
 *   - Power       : PMK8550 PON HLOS (PPID 0x013), INT_RT_STS (0x10) bit 7 (0x80), ACTIVE HIGH -> HID 0x0C / 0x30
 *   - Volume Down : PMK8550 PON RESIN (PPID 0x013), INT_RT_STS (0x10) bit 6 (0x40), ACTIVE HIGH -> HID 0x0C / 0xEA
 *   - Volume Up   : PM8550 GPIO6      (PPID 0x18d), INT_RT_STS (0x10) bit 0 (0x01), ACTIVE LOW  -> HID 0x0C / 0xE9
 *
 * NOTE: Vol+ and Vol- are swapped vs OnePlus 13T (Pagani), where PON bit 6 was Vol+ and PM8550 GPIO6 was Vol-.
 * Safety: STRICTLY OBSERVER-ONLY SPMI reads serialized through elden_spmi_transaction_acquire(EldenSpmiButtonsOwner).
 * Never writes PMIC config, writer channel, or shared SPMI IRQ registers. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SM8750 SPMI PMIC Arbiter v7.2 (Bus 0, EE0). */
#define ELDEN_BTN_SPMI_CORE_PA     0x0c400000ULL
#define ELDEN_BTN_SPMI_CORE_BYTES  0x3000u
#define ELDEN_BTN_SPMI_CNFG_PA     0x0c42d000ULL
#define ELDEN_BTN_SPMI_CNFG_BYTES  0x4000u
#define ELDEN_BTN_SPMI_OBSRV_PA    0x0c440000ULL
#define ELDEN_BTN_SPMI_OBSRV_BYTES 0x8000u
#define ELDEN_BTN_SPMI_VERSION     0x70020000u
#define ELDEN_BTN_SPMI_APIDS       896u
#define ELDEN_BTN_SPMI_OBSRV_STRIDE 0x20u

/* Target PMIC peripheral PPIDs (sid << 8 | perph_id). */
#define ELDEN_BTN_PPID_PON         0x013u /* PMK8550 SID 0, base 0x1300 (PON HLOS) */
#define ELDEN_BTN_PPID_VOLUP       0x18du /* PM8550  SID 1, base 0x8d00 (GPIO6 = 0x8800 + 5*0x100) */

/* PMIC peripheral register offsets (read-only). */
#define ELDEN_BTN_REG_TYPE         0x04u
#define ELDEN_BTN_REG_SUBTYPE      0x05u
#define ELDEN_BTN_REG_INT_RT_STS   0x10u
#define ELDEN_BTN_REG_MODE_CTL     0x40u
#define ELDEN_BTN_REG_EN_CTL       0x46u

/* Expected read-only peripheral IDs. */
#define ELDEN_BTN_PON_SUBTYPE      0x09u /* PON HLOS */
#define ELDEN_BTN_GPIO_TYPE        0x10u
#define ELDEN_BTN_GPIO_SUBTYPE_MIN 0x10u
#define ELDEN_BTN_GPIO_SUBTYPE_MAX 0x13u

/* INT_RT_STS bits. */
#define ELDEN_BTN_PON_POWER_BIT    0x80u /* bit 7, active HIGH */
#define ELDEN_BTN_PON_VOLDOWN_BIT  0x40u /* bit 6, active HIGH */
#define ELDEN_BTN_GPIO_VOLUP_BIT   0x01u /* bit 0, active LOW  */

/* Logical key bitmask. */
enum {
    EldenKeyPower   = 1u << 0,
    EldenKeyVolUp   = 1u << 1,
    EldenKeyVolDown = 1u << 2,
    EldenKeysPon    = EldenKeyPower | EldenKeyVolDown,
    EldenKeysAll    = EldenKeyPower | EldenKeyVolUp | EldenKeyVolDown,
};

/* HID Consumer Page (0x0C) usages. */
#define ELDEN_HID_PAGE_CONSUMER    0x0cu
#define ELDEN_HID_USAGE_CONSUMER   0x01u
#define ELDEN_HID_USAGE_POWER      0x30u
#define ELDEN_HID_USAGE_VOL_UP     0xe9u
#define ELDEN_HID_USAGE_VOL_DOWN   0xeau

/* Polling & debounce timing (ms). */
#define ELDEN_BTN_POLL_MS            8u
#define ELDEN_BTN_SCREEN_OFF_POLL_MS 120u
#define ELDEN_BTN_PON_STABLE_MS      16u
#define ELDEN_BTN_PON_RELOCK_MS      32u
#define ELDEN_BTN_GPIO_STABLE_MS     24u

/* TransactionGate owner id (1=Adc, 2=Bt, 3=Rtc, 4=Buttons). */
#define ELDEN_SPMI_BUTTONS_OWNER   4u

enum EldenBtnSpmiSpace {
    EldenBtnSpaceCore = 0,
    EldenBtnSpaceCnfg = 1,
    EldenBtnSpaceObsrv = 2,
};

typedef struct {
    void *ctx;
    uint32_t (*read32)(void *ctx, enum EldenBtnSpmiSpace space, uint32_t offset);
    void (*write32)(void *ctx, enum EldenBtnSpmiSpace space, uint32_t offset, uint32_t value);
    void (*delay_us)(void *ctx, unsigned us);
    int (*gate_acquire)(void *ctx);
    int (*gate_release)(void *ctx, bool uncertain);
} EldenBtnSpmiIo;

typedef struct {
    EldenBtnSpmiIo io;
    uint16_t pon_apid;
    uint16_t volup_apid;
    uint8_t pon_owner;
    uint8_t volup_owner;
    uint8_t pon_subtype;
    uint8_t gpio_type;
    uint8_t gpio_subtype;
    uint8_t gpio_mode;
    uint8_t gpio_en;
    bool pon_valid;
    bool volup_valid;
    bool poisoned;
    uint32_t last_status;
    uint32_t reads;
    uint32_t errors;
} EldenBtnSpmi;

typedef struct {
    uint8_t candidate;
    uint8_t stable;
    uint8_t seen;
    uint8_t known;
    uint64_t since[3];
    uint64_t until[3];
} EldenBtnFilter;

typedef struct {
    uint32_t usage;
    bool pressed;
} EldenBtnEdge;

/* Discover & validate PPIDs 0x013 (PON) and 0x18d (PM8550 GPIO6). Returns 0 if at least one peripheral is valid. */
int elden_btn_spmi_init(EldenBtnSpmi *s, const EldenBtnSpmiIo *io);

/* Read one byte from a discovered peripheral via EE0 observer channel (strictly read-only). */
int elden_btn_spmi_read_byte(EldenBtnSpmi *s, uint16_t apid, uint16_t expected_ppid, uint8_t reg, uint8_t *out);

/* Poll both peripherals once. Sets *valid_mask and *raw_mask using EldenKey* bits. */
void elden_btn_spmi_poll(EldenBtnSpmi *s, uint8_t *valid_mask, uint8_t *raw_mask, uint8_t *pon_rt, uint8_t *gpio_rt);

/* Decode raw INT_RT_STS bytes into logical EldenKey* pressed mask. */
uint8_t elden_btn_decode_raw(uint8_t pon_rt, bool pon_ok, uint8_t gpio_rt, bool gpio_ok);

/* Update per-key debounce + PON relock filter. Returns current stable pressed mask. */
void elden_btn_filter_init(EldenBtnFilter *f);
uint8_t elden_btn_filter_step(EldenBtnFilter *f, uint8_t valid_mask, uint8_t raw_mask, uint64_t now_ms);
bool elden_btn_filter_pending(const EldenBtnFilter *f);

/* Adaptive poll cadence: 8 ms when screen is on or any key is active/debouncing; 40 ms when screen-off & idle. */
uint32_t elden_btn_poll_interval_ms(bool screen_off, uint8_t raw_mask, uint8_t stable_mask, bool filter_pending);

/* Convert a stable-mask transition (prev -> next) into up to 3 HID Consumer edges. Returns edge count (0..3). */
unsigned elden_btn_diff_edges(uint8_t prev_stable, uint8_t next_stable, EldenBtnEdge out[3]);

#ifdef __cplusplus
}
#endif

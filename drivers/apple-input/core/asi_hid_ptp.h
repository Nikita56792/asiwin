/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Shared HID Keyboard & Windows 11 Precision Touchpad (PTP) Report Synthesizer
 *
 * Transport-agnostic freestanding C11 core shared by both:
 *   - Transport A: Apple SPI-HID (M1/M2, ACPI\APPL0001)
 *   - Transport B: Apple DockChannel MTP (M2 Pro/Max, M3, M4 Max, ACPI\APPL0004)
 *
 * Produces:
 *   - Windows Boot/Standard HID Keyboard Input Reports (Report ID 0x01, 9 bytes)
 *     + Apple Fn/Globe virtual key mapping (Fn+Backspace->Delete, Fn+Arrows->Home/End/PgUp/PgDn)
 *   - Windows 11 Certification-Compliant Precision Touchpad (PTP) HID Descriptor
 *     (586 bytes, dynamically patched with trackpad physical dimensions)
 *   - 5-Finger Multi-Contact PTP Input Reports (35 bytes: confidence, tip switch,
 *     stable Contact ID 0..4, clamped X/Y [0..4095], 100us scan time, contact count, click)
 *   - PTP Feature Reports: Capabilities (ID 2), THQA Certification Blob (ID 3, 256B),
 *     Input Mode (ID 4, with deferred switch + neutral frame), Selective Reporting (ID 5).
 */

#ifndef ASI_HID_PTP_H_
#define ASI_HID_PTP_H_

#include "asi_input_transport.h"

/* ==========================================================================
 * Keyboard HID Constants
 * ========================================================================== */
#define ASI_KBD_REPORT_ID              0x01u
#define ASI_KBD_BOOT_REPORT_SIZE       8u    /* mod, rsv, key[6] */
#define ASI_KBD_HID_REPORT_SIZE        9u    /* report_id(1) + mod(1) + rsv(1) + key[6] */
#define ASI_KBD_MAX_KEYS               6u
#define ASI_KBD_DESCRIPTOR_SIZE        66u

/* Standard USB HID Keyboard Usages (Usage Page 0x07) */
#define ASI_HID_KEY_NONE               0x00u
#define ASI_HID_KEY_ERR_ROLLOVER       0x01u
#define ASI_HID_KEY_A                  0x04u
#define ASI_HID_KEY_S                  0x16u
#define ASI_HID_KEY_ENTER              0x28u
#define ASI_HID_KEY_ESC                0x29u
#define ASI_HID_KEY_BACKSPACE          0x2Au
#define ASI_HID_KEY_TAB                0x2Bu
#define ASI_HID_KEY_SPACE              0x2Cu
#define ASI_HID_KEY_CAPS_LOCK          0x39u
#define ASI_HID_KEY_F1                 0x3Au
#define ASI_HID_KEY_F2                 0x3Bu
#define ASI_HID_KEY_F3                 0x3Cu
#define ASI_HID_KEY_F4                 0x3Du
#define ASI_HID_KEY_F5                 0x3Eu
#define ASI_HID_KEY_F6                 0x3Fu
#define ASI_HID_KEY_F7                 0x40u
#define ASI_HID_KEY_F8                 0x41u
#define ASI_HID_KEY_F9                 0x42u
#define ASI_HID_KEY_F10                0x43u
#define ASI_HID_KEY_F11                0x44u
#define ASI_HID_KEY_F12                0x45u
#define ASI_HID_KEY_INSERT             0x49u
#define ASI_HID_KEY_HOME               0x4Au
#define ASI_HID_KEY_PAGE_UP            0x4Bu
#define ASI_HID_KEY_DELETE             0x4Cu
#define ASI_HID_KEY_END                0x4Du
#define ASI_HID_KEY_PAGE_DOWN          0x4Eu
#define ASI_HID_KEY_RIGHT              0x4Fu
#define ASI_HID_KEY_LEFT               0x50u
#define ASI_HID_KEY_DOWN               0x51u
#define ASI_HID_KEY_UP                 0x52u

/* Consumer Control (Report ID 0x52, 3 bytes: [0x52, byte1, byte2]) */
#define ASI_CONSUMER_REPORT_ID         0x52u
#define ASI_CONSUMER_HID_REPORT_SIZE   3u
#define ASI_CONSUMER_B1_PLAY_PAUSE     (1u << 0) /* 0xCD - Apple M2 hw bit 0 */
#define ASI_CONSUMER_B1_FAST_FWD       (1u << 1) /* 0xB3 - Apple M2 hw bit 1 */
#define ASI_CONSUMER_B1_REWIND         (1u << 2) /* 0xB4 - Apple M2 hw bit 2 */
#define ASI_CONSUMER_B1_NEXT_TRACK     (1u << 3) /* 0xB5 - Apple M2 hw bit 3 */
#define ASI_CONSUMER_B1_PREV_TRACK     (1u << 4) /* 0xB6 - Apple M2 hw bit 4 */
#define ASI_CONSUMER_B1_MUTE           (1u << 5) /* 0xE2 */
#define ASI_CONSUMER_B1_VOL_UP         (1u << 6) /* 0xE9 */
#define ASI_CONSUMER_B1_VOL_DOWN       (1u << 7) /* 0xEA */
#define ASI_CONSUMER_B1_HW_MASK        0x1Fu
#define ASI_CONSUMER_B2_BRIGHT_UP      (1u << 0) /* 0x6F */
#define ASI_CONSUMER_B2_BRIGHT_DOWN    (1u << 1) /* 0x70 */

/* Keyboard modifier bitmask */
#define ASI_HID_MOD_LCTRL              (1u << 0)
#define ASI_HID_MOD_LSHIFT             (1u << 1)
#define ASI_HID_MOD_LALT               (1u << 2)
#define ASI_HID_MOD_LGUI               (1u << 3)
#define ASI_HID_MOD_RCTRL              (1u << 4)
#define ASI_HID_MOD_RSHIFT             (1u << 5)
#define ASI_HID_MOD_RALT               (1u << 6)
#define ASI_HID_MOD_RGUI               (1u << 7)
#define ASI_HID_MOD_CMD_MASK           0xDDu /* Non-Shift modifiers: LCtrl/LAlt/LGui/RCtrl/RAlt/RGui */

/* Keyboard LED bitmask */
#define ASI_HID_LED_NUM_LOCK           (1u << 0)
#define ASI_HID_LED_CAPS_LOCK          (1u << 1)
#define ASI_HID_LED_SCROLL_LOCK        (1u << 2)

/* ==========================================================================
 * Apple Trackpad & Windows Precision Touchpad (PTP) Constants
 * ========================================================================== */
#define ASI_APPLE_MT_SPI_HEADER_SIZE   48u
#define ASI_APPLE_MT_MTP_HEADER_SIZE   16u
#define ASI_APPLE_MT_CONTACT_STRIDE    30u
#define ASI_APPLE_MT_MAX_CONTACTS      11u
#define ASI_APPLE_MT_SPI_COUNT_OFF     30u
#define ASI_APPLE_MT_TOUCH_MAJOR_OFF   16u

#define ASI_PTP_MAX_CONTACTS           5u
#define ASI_PTP_LOGICAL_MAX            4095u
#define ASI_PTP_DESCRIPTOR_SIZE        638u
#define ASI_PTP_INPUT_REPORT_SIZE      35u
#define ASI_PTP_CAPABILITIES_SIZE      2u
#define ASI_PTP_CERTIFICATION_SIZE     257u
#define ASI_PTP_INPUT_MODE_SIZE        2u
#define ASI_PTP_SELECTIVE_SIZE         2u

/* Max per-frame raw sensor association distance (~30 mm at ~94 counts/mm):
 * prevents a missed 0-finger frame between lift and bottom re-touch from
 * erroneously teleporting the old Contact ID backward across the trackpad. */
#define ASI_MT_MAX_ASSOC_DIST          2800LL
#define ASI_MT_MAX_ASSOC_SQ_DIST       (ASI_MT_MAX_ASSOC_DIST * ASI_MT_MAX_ASSOC_DIST)

#define ASI_PTP_INPUT_MODE_MOUSE       0u
#define ASI_PTP_INPUT_MODE_PTP         3u

#define ASI_PTP_PALM_MAJOR_THRESHOLD   2200u /* Touch major above this clears confidence */

typedef enum {
    ASI_PTP_REPORT_INPUT         = 1,
    ASI_PTP_REPORT_CAPABILITIES  = 2,
    ASI_PTP_REPORT_CERTIFICATION = 3,
    ASI_PTP_REPORT_INPUT_MODE    = 4,
    ASI_PTP_REPORT_SELECTIVE     = 5
} asi_ptp_report_id_t;

/* Keyboard backlight Fn+F5 / Fn+F6 step & hold-to-repeat constants (EL2 BLKB 0..255 PWM) */
#define ASI_KBD_BL_STEP_NONE           0
#define ASI_KBD_BL_STEP_DOWN           (-1)
#define ASI_KBD_BL_STEP_UP             (+1)
#define ASI_KBD_BL_MAX_LEVEL           255u
#define ASI_KBD_BL_STEP_PCT            10u
#define ASI_KBD_BL_REPEAT_DELAY_MS     400u
#define ASI_KBD_BL_REPEAT_INTERVAL_MS  100u

/* FnMode & Globe/Fn Layout Switch configuration constants */
#define ASI_FN_MODE_STANDARD            0u    /* F1-F12 standard; Fn+F1-F12 = Mac media/hotkeys */
#define ASI_FN_MODE_MAC_MEDIA           1u    /* F1-F12 Mac media/hotkeys; Fn+F1-F12 = standard F1-F12 */
#define ASI_FN_MODE_DEFAULT             ASI_FN_MODE_MAC_MEDIA
#define ASI_GLOBE_LAYOUT_SWITCH_DEFAULT 1u

/* ==========================================================================
 * Keyboard State & Translation Structures
 * ========================================================================== */
typedef struct {
    /* Behavior configuration (preserved across S0ix/D3 transient resets) */
    bool    fn_media_default;       /* 0 = standard F1-F12; 1 = Mac media-first (default 1) */
    bool    globe_layout_switch;    /* 1 = standalone Globe/Fn tap -> Win+Space (default 1) */

    /* Live key & per-key Fn/media latching state */
    bool    fn_held;
    bool    fn_used_as_modifier;    /* True if any key/mod/trackpad event occurred while fn_held */
    bool    fn_esc_held;            /* Rising-edge detector for Fn+Esc live Fn-Lock toggle */
    bool    fn_mode_changed;        /* Pending notification after Fn+Esc flipped fn_media_default */
    bool    pending_globe_tap;      /* Pending standalone Globe/Fn -> Win+Space press+release */
    uint8_t led_state;
    uint8_t last_modifiers;
    uint8_t last_synth_mods;
    uint8_t last_keys[ASI_KBD_MAX_KEYS];
    uint8_t prev_raw_keys[ASI_KBD_MAX_KEYS];
    bool    prev_raw_fn[ASI_KBD_MAX_KEYS];
    bool    prev_raw_media[ASI_KBD_MAX_KEYS];
    uint8_t hw_consumer_b1;
    uint8_t fn_consumer_b1;
    uint8_t fn_consumer_b2;
    uint8_t last_consumer_b1;
    uint8_t last_consumer_b2;
    bool     fn_kbd_bl_down_held;
    bool     fn_kbd_bl_up_held;
    int8_t   pending_kbd_bl_step;
    int8_t   kbd_bl_repeat_dir;     /* Active hold-to-repeat direction (-1, 0, +1) */
    bool     kbd_bl_repeat_armed;   /* True once repeat deadline is anchored to now_ms */
    uint64_t kbd_bl_repeat_next_ms; /* Next timestamp (ms) at which hold-to-repeat fires */
} asi_kbd_state_t;

/* ==========================================================================
 * Real Apple MTP_REPORT_ID=0x75 Trackpad Gesture & Ballistics Engine
 * ========================================================================== */
#define ASI_MTP75_REPORT_ID             0x75u
#define ASI_MTP75_HEADER_SIZE           38u
#define ASI_MTP75_FINGER_STRIDE         30u
#define ASI_MTP75_MAX_CONTACTS          16u
#define ASI_MTP75_MOUSE_REPORT_ID       0x02u
#define ASI_MTP75_MOUSE_REPORT_SIZE     8u
#define ASI_MTP75_MAX_OUT_REPORTS       2u

#define ASI_MTP75_BTN_LEFT              (1u << 0)
#define ASI_MTP75_BTN_RIGHT             (1u << 1)
#define ASI_MTP75_BTN_MIDDLE            (1u << 2)

#define ASI_MTP75_PALM_MAJOR_THRESHOLD  2200
#define ASI_MTP75_TAP_MAX_DURATION_MS   180u
#define ASI_MTP75_TAP_MAX_MOVE          120
#define ASI_MTP75_TAP_RELEASE_MS        24u
#define ASI_MTP75_SCROLL_V_DIV          120
#define ASI_MTP75_SCROLL_H_DIV          160
#define ASI_MTP75_MAX_RAW_JUMP          3000

typedef struct {
    /* Behavior toggles (MacBook / Windows 11 defaults) */
    bool     natural_scroll;
    bool     tap_to_click_enabled;
    bool     corner_right_click;

    /* Trackpad sensor coordinate bounds for corner right-click */
    int32_t  min_x;
    int32_t  max_x;
    int32_t  min_y;
    int32_t  max_y;

    /* Pointer & scroll tracking */
    bool     have_prev;
    uint8_t  prev_active_cnt;
    uint8_t  prev_buttons;
    uint8_t  latched_click_btn;
    bool     prev_raw_click;
    int16_t  prev_x;
    int16_t  prev_y;
    int32_t  rem_x;
    int32_t  rem_y;
    int32_t  scroll_rem_x;
    int32_t  scroll_rem_y;

    /* Debounced tap-to-click state machine */
    bool     tap_tracking;
    bool     tap_cancelled;
    uint8_t  tap_max_fingers;
    uint64_t tap_start_ms;
    int32_t  tap_travel;
    bool     tap_release_pending;
    uint64_t tap_release_deadline_ms;
} asi_mtp75_state_t;

typedef struct {
    uint8_t count;
    uint8_t reports[ASI_MTP75_MAX_OUT_REPORTS][ASI_MTP75_MOUSE_REPORT_SIZE];
} asi_mtp75_output_t;

/* ==========================================================================
 * Trackpad Dimensions, Axis Contract & Multi-Finger Tracking Structures
 * ========================================================================== */
typedef struct {
    uint32_t width_hundredths_mm;
    uint32_t height_hundredths_mm;
    int32_t  min_x;
    int32_t  min_y;
    int32_t  max_x;
    int32_t  max_y;
    bool     valid;
} asi_trackpad_dims_t;

typedef struct {
    int32_t  logical_min;
    int32_t  logical_max;
    int32_t  physical_min;
    int32_t  physical_max;
    uint32_t unit;
    int8_t   unit_exponent;
    bool     valid;
} asi_trackpad_axis_t;

typedef struct {
    asi_trackpad_axis_t x;
    asi_trackpad_axis_t y;
    bool                valid;
} asi_trackpad_axes_t;

typedef struct {
    int32_t  x;
    int32_t  y;
    uint16_t touch_major;
    bool     confident;
} asi_mt_contact_t;

typedef struct {
    bool             button;
    uint8_t          count;
    asi_mt_contact_t contacts[ASI_APPLE_MT_MAX_CONTACTS];
} asi_mt_frame_t;

typedef struct {
    bool    active;
    bool    admitted;
    bool    confident;
    uint8_t windows_id;
    int32_t x;
    int32_t y;
} asi_mt_slot_t;

typedef struct {
    asi_mt_slot_t slots[ASI_APPLE_MT_MAX_CONTACTS];
    uint8_t       next_windows_id;
    bool          last_emitted_button;
    bool          have_emitted_frame;
} asi_mt_tracker_t;

typedef struct {
    bool    tip;
    bool    confidence;
    uint8_t id;
    int32_t x;
    int32_t y;
} asi_ptp_contact_t;

typedef struct {
    bool              button;
    uint8_t           count;
    uint8_t           active_count;
    uint8_t           suppressed_count;
    asi_ptp_contact_t contacts[ASI_PTP_MAX_CONTACTS];
} asi_ptp_frame_t;

typedef struct {
    uint8_t input_mode;
    uint8_t pending_input_mode;
    bool    mode_change_pending;
    bool    neutral_pending;
    bool    surface_enabled;
    bool    button_enabled;
} asi_ptp_feature_state_t;

/* ==========================================================================
 * Native Windows 11 HID Sensor Collection Constants (TLC 4, Usage Page 0x20)
 * ========================================================================== */
#define ASI_SENSOR_ALS_REPORT_ID             0x10u
#define ASI_SENSOR_HINGE_REPORT_ID           0x11u
#define ASI_SENSOR_FEATURE_REPORT_SIZE       15u    /* ID(1) + 4xNAry(4) + Int(4) + Sens(2) + MinInt(4) */
#define ASI_SENSOR_ALS_INPUT_REPORT_SIZE     7u
#define ASI_SENSOR_HINGE_INPUT_REPORT_SIZE   5u

/* Bitmask of live sensors exposed on the standalone Sensor VHF PDO */
#define ASI_SENSOR_MASK_NONE                 0u
#define ASI_SENSOR_MASK_ALS                  (1u << 0)
#define ASI_SENSOR_MASK_HINGE                (1u << 1)
#define ASI_SENSOR_MASK_ALL                  (ASI_SENSOR_MASK_ALS | ASI_SENSOR_MASK_HINGE)

#define ASI_SENSOR_MIN_REPORT_INTERVAL_MS    100u
#define ASI_SENSOR_DEFAULT_INTERVAL_MS       500u
#define ASI_SENSOR_ALS_DEFAULT_SENS_PCT      500u   /* 5.00% (unit exp -2) */
#define ASI_SENSOR_ALS_MAX_SENS_PCT          10000u /* 100.00% */
#define ASI_SENSOR_ALS_MAX_LUX               100000u
#define ASI_SENSOR_HINGE_DEFAULT_SENS_DDEG   10u    /* 1.0 deg (unit exp -1) */
#define ASI_SENSOR_HINGE_MAX_DDEG            1800u  /* 180.0 deg */
#define ASI_SENSOR_VALUE_INVALID             0xFFFFFFFFu

/* 1-based Named Array (NAry) selectors matching Microsoft HidSensorSpec.h */
#define ASI_SENSOR_CONN_PC_INTEGRATED        1u
#define ASI_SENSOR_CONN_PC_ATTACHED          2u
#define ASI_SENSOR_CONN_PC_EXTERNAL          3u

#define ASI_SENSOR_REPORTING_NO_EVENTS       1u
#define ASI_SENSOR_REPORTING_ALL_EVENTS      2u
#define ASI_SENSOR_REPORTING_THRESHOLD       3u
#define ASI_SENSOR_REPORTING_NO_EVENTS_WAKE  4u
#define ASI_SENSOR_REPORTING_ALL_EVENTS_WAKE 5u
#define ASI_SENSOR_REPORTING_THRESHOLD_WAKE  6u

#define ASI_SENSOR_POWER_UNDEFINED           1u
#define ASI_SENSOR_POWER_D0_FULL             2u
#define ASI_SENSOR_POWER_D1_LOW              3u
#define ASI_SENSOR_POWER_D2_STANDBY          4u
#define ASI_SENSOR_POWER_D3_SLEEP            5u
#define ASI_SENSOR_POWER_D4_OFF              6u

#define ASI_SENSOR_STATE_UNKNOWN             1u
#define ASI_SENSOR_STATE_READY               2u
#define ASI_SENSOR_STATE_NOT_AVAILABLE       3u
#define ASI_SENSOR_STATE_NO_DATA             4u
#define ASI_SENSOR_STATE_INITIALIZING        5u
#define ASI_SENSOR_STATE_ACCESS_DENIED       6u
#define ASI_SENSOR_STATE_ERROR               7u

#define ASI_SENSOR_EVENT_UNKNOWN             1u
#define ASI_SENSOR_EVENT_STATE_CHANGED       2u
#define ASI_SENSOR_EVENT_PROPERTY_CHANGED    3u
#define ASI_SENSOR_EVENT_DATA_UPDATED        4u
#define ASI_SENSOR_EVENT_POLL_RESPONSE       5u
#define ASI_SENSOR_EVENT_CHANGE_SENSITIVITY  6u

typedef struct {
    /* Ambient Light Sensor (Report ID 0x10) */
    uint8_t  als_reporting_state;
    uint8_t  als_power_state;
    uint8_t  als_sensor_state;
    uint32_t als_report_interval_ms;
    uint16_t als_change_sens_rel_pct; /* unit exp -2: 500 = 5.00% */
    uint32_t als_last_lux;
    bool     als_have_sample;

    /* Hinge Angle Sensor (Report ID 0x11) */
    uint8_t  hinge_reporting_state;
    uint8_t  hinge_power_state;
    uint8_t  hinge_sensor_state;
    uint32_t hinge_report_interval_ms;
    uint16_t hinge_change_sens_ddeg;  /* unit exp -1: 10 = 1.0 deg */
    uint16_t hinge_last_ddeg;
    bool     hinge_have_sample;
} asi_sensor_state_t;

/* ==========================================================================
 * Keyboard, Consumer, Sensor & Combined Multi-TLC HID API
 * ========================================================================== */

const uint8_t *asi_hid_kbd_get_descriptor(size_t *out_len);
const uint8_t *asi_hid_spi_core_get_descriptor(size_t *out_len);
const uint8_t *asi_hid_spi_combo_get_descriptor(size_t *out_len);
const uint8_t *asi_hid_mtp_core_get_descriptor(size_t *out_len);
const uint8_t *asi_hid_mtp_combo_get_descriptor(size_t *out_len);
const uint8_t *asi_hid_sensor_get_descriptor(uint32_t sensor_mask, size_t *out_len);
size_t asi_sensor_input_report_max_size(uint32_t sensor_mask);
void asi_kbd_state_init(asi_kbd_state_t *state);
void asi_kbd_set_fn_mode(asi_kbd_state_t *state, uint32_t fn_mode);
uint32_t asi_kbd_get_fn_mode(const asi_kbd_state_t *state);
void asi_kbd_set_globe_layout_switch(asi_kbd_state_t *state, bool enabled);
void asi_hid_kbd_notify_external_activity(asi_kbd_state_t *state);
bool asi_hid_kbd_take_fn_mode_changed(asi_kbd_state_t *state,
                                      bool *out_media_default);
bool asi_hid_kbd_take_globe_tap(asi_kbd_state_t *state,
                                uint8_t out_press[ASI_KBD_HID_REPORT_SIZE],
                                uint8_t out_release[ASI_KBD_HID_REPORT_SIZE]);

/* Native Windows 11 HID Sensor Collection (ALS 0x10 + Hinge Angle 0x11) API */
void asi_sensor_init(asi_sensor_state_t *st);

asi_status_t asi_sensor_get_feature(const asi_sensor_state_t *st,
                                    uint8_t report_id,
                                    uint8_t *buf, size_t len,
                                    size_t *out_len);

asi_status_t asi_sensor_set_feature(asi_sensor_state_t *st,
                                    uint8_t report_id,
                                    const uint8_t *buf, size_t len);

asi_status_t asi_sensor_build_als_input(asi_sensor_state_t *st,
                                        uint32_t raw_lux,
                                        uint8_t event_type,
                                        uint8_t out_report[ASI_SENSOR_ALS_INPUT_REPORT_SIZE],
                                        size_t *out_len);

asi_status_t asi_sensor_build_hinge_input(asi_sensor_state_t *st,
                                          uint32_t raw_ddeg,
                                          uint8_t event_type,
                                          uint8_t out_report[ASI_SENSOR_HINGE_INPUT_REPORT_SIZE],
                                          size_t *out_len);

bool asi_sensor_should_report_als(const asi_sensor_state_t *st,
                                  uint32_t raw_lux);

bool asi_sensor_should_report_hinge(const asi_sensor_state_t *st,
                                    uint32_t raw_ddeg);

/*
 * Translate an Apple raw keyboard report (8-byte boot, 9-byte report-id+boot,
 * or 10-byte report-id+boot+fn) into a standard 9-byte Windows HID Keyboard
 * Input Report ([0]=0x01, [1]=mods, [2]=0, [3..8]=6 key usages).
 * Also updates state->fn_consumer_b1/b2 for Fn+F-key media/volume/brightness.
 */
asi_status_t asi_hid_kbd_translate(asi_kbd_state_t *state,
                                   const uint8_t *raw_in, size_t raw_len,
                                   uint8_t out_report[ASI_KBD_HID_REPORT_SIZE]);

/* Build 3-byte Consumer Control report (ID 0x52) if combined state changed */
bool asi_hid_kbd_build_consumer_report(
    asi_kbd_state_t *state,
    uint8_t out_report[ASI_CONSUMER_HID_REPORT_SIZE]);

/* Update hardware 0x52 Consumer bits (preserving M2 Air bits 0..4) and build report */
bool asi_hid_kbd_update_hw_consumer(
    asi_kbd_state_t *state,
    const uint8_t *raw_in, size_t raw_len,
    uint8_t out_report[ASI_CONSUMER_HID_REPORT_SIZE]);

/* Parse a Windows HID LED Output Report (1 or >=2 bytes) and update state->led_state */
asi_status_t asi_hid_kbd_parse_leds(asi_kbd_state_t *state,
                                    const uint8_t *out_report, size_t len,
                                    uint8_t *out_leds);

/* Parse a Windows VHF HID_XFER_PACKET LED Output Report with out-of-band report_id */
asi_status_t asi_hid_kbd_parse_leds_with_id(asi_kbd_state_t *state,
                                            uint8_t report_id,
                                            const uint8_t *out_report, size_t len,
                                            uint8_t *out_leds);

/* Consume any rising-edge Fn+F5 (-1) / Fn+F6 (+1) keyboard backlight step */
int8_t asi_hid_kbd_take_backlight_step(asi_kbd_state_t *state);

/* Query whether F5/F6 keyboard backlight hold-to-repeat is currently active */
bool asi_hid_kbd_backlight_repeat_active(const asi_kbd_state_t *state);

/*
 * Advance F5/F6 keyboard backlight hold-to-repeat timer at monotonic timestamp now_ms:
 *   - First call after rising-edge press anchors the 400 ms initial delay and returns 0.
 *   - Returns ASI_KBD_BL_STEP_DOWN / ASI_KBD_BL_STEP_UP once now_ms >= press_ms + 400 ms,
 *     and every 100 ms thereafter until F5/F6 is released or repeat is cancelled.
 */
int8_t asi_hid_kbd_backlight_repeat_tick(asi_kbd_state_t *state, uint64_t now_ms);

/* Step EL2 BLKB (0..255 PWM level) by +/-10% in [0..100%], clamped cleanly */
uint32_t asi_kbd_backlight_step_level255(uint32_t cur_raw, int8_t step_dir);

/* Real Apple MTP_REPORT_ID=0x75 gesture, ballistics, scroll & tap-to-click API */
void asi_mtp75_init(asi_mtp75_state_t *state);

void asi_mtp75_set_bounds(asi_mtp75_state_t *state,
                          int32_t min_x, int32_t max_x,
                          int32_t min_y, int32_t max_y);

asi_status_t asi_mtp75_process(asi_mtp75_state_t *state,
                               const uint8_t *report, size_t length,
                               uint64_t now_ms,
                               asi_mtp75_output_t *out);

bool asi_mtp75_tick(asi_mtp75_state_t *state,
                    uint64_t now_ms,
                    uint8_t out_report[ASI_MTP75_MOUSE_REPORT_SIZE]);

/* ==========================================================================
 * Trackpad Dimensions & PTP Descriptor API
 * ========================================================================== */

/* Populate default Mac16,5 (MacBook Pro 16" M4 Max) trackpad dimensions */
void asi_trackpad_dims_mac16_5_defaults(asi_trackpad_dims_t *out);

/* Populate default J413 / Mac14,2 (MacBook Air 13.6" M2) trackpad dimensions */
void asi_trackpad_dims_j413_defaults(asi_trackpad_dims_t *out);

/* Populate trackpad dimensions from a SoC/board profile descriptor */
void asi_trackpad_dims_from_profile(const asi_input_board_profile_t *profile,
                                    asi_trackpad_dims_t *out);

/* Parse Apple SPI-HID 0xD9 trackpad dimension feature report */
asi_status_t asi_trackpad_dims_parse_d9(const uint8_t *report, size_t length,
                                        asi_trackpad_dims_t *out);

/* Convert physical/logical trackpad dimensions into Windows PTP axis contract */
asi_status_t asi_trackpad_axes_from_dims(const asi_trackpad_dims_t *dims,
                                         asi_trackpad_axes_t *out);

/* Sane physical sensor coordinate limit for dynamic anti-wall auto-expand */
#define ASI_PTP_AUTO_EXPAND_ABS_LIMIT  16384

/*
 * Dynamic anti-wall auto-expand guard: widens axes logical bounds to cover any
 * valid confident raw finger coordinate within [-16384..+16384] when live 0xD9
 * factory sensor dimensions have not yet arrived. Returns true if any bound
 * was expanded.
 */
bool asi_ptp_axes_auto_expand(asi_trackpad_axes_t *axes,
                              int32_t raw_x,
                              int32_t raw_y);

/* Build patched 586-byte Windows 11 Precision Touchpad HID Report Descriptor */
asi_status_t asi_ptp_build_descriptor(const asi_trackpad_axes_t *axes,
                                      uint8_t *out_desc, size_t out_cap,
                                      size_t *out_len);

/* ==========================================================================
 * Multitouch Frame Decoders, 5-Finger Tracker & PTP Report Synthesizer API
 * ========================================================================== */

/* Decode Apple SPI-HID trackpad multitouch packet (46/48B header + 30B/contact) */
asi_status_t asi_mt_decode_spi_frame(const uint8_t *report, size_t length,
                                     asi_mt_frame_t *out);

/* Decode Apple DockChannel MTP multitouch packet (auto-detects 0x75 38B or legacy 16B header) */
asi_status_t asi_mt_decode_mtp_frame(const uint8_t *report, size_t length,
                                     asi_mt_frame_t *out);

/* Decode live Apple MTP_REPORT_ID=0x75 trackpad frame (38B header + 30B/finger) for 5-finger PTP */
asi_status_t asi_mt_decode_mtp75_frame(const uint8_t *report, size_t length,
                                       asi_mt_frame_t *out);

/* Update 5-finger persistent Windows Contact ID tracker */
void asi_mt_tracker_reset(asi_mt_tracker_t *tracker);
asi_status_t asi_mt_tracker_update(asi_mt_tracker_t *tracker,
                                   const asi_mt_frame_t *frame,
                                   asi_ptp_frame_t *out);

/* Return true if this PTP frame carries active/lifting contacts or a button
 * state change and must be submitted to Windows PTP (suppresses redundant
 * trailing ContactCount=0 idle/hover frames after a TipSwitch=0 release). */
bool asi_ptp_frame_should_emit(asi_mt_tracker_t *tracker,
                               const asi_ptp_frame_t *frame);

/* Compute strictly monotonic 100us PTP ScanTime across back-to-back FIFO bursts */
uint16_t asi_ptp_advance_scan_time(uint16_t raw_scan_time_100us,
                                   uint16_t *last_scan_time_100us,
                                   bool *have_last);

/* PTP Feature Report & Input Report encoding */
void asi_ptp_feature_init(asi_ptp_feature_state_t *state);

asi_status_t asi_ptp_encode_input(const asi_trackpad_axes_t *axes,
                                  const asi_ptp_frame_t *frame,
                                  uint16_t scan_time_100us,
                                  const asi_ptp_feature_state_t *features,
                                  uint8_t *report, size_t capacity,
                                  size_t *out_len);

asi_status_t asi_ptp_encode_neutral(uint16_t scan_time_100us,
                                    uint8_t *report, size_t capacity,
                                    size_t *out_len);

asi_status_t asi_ptp_get_feature(const asi_ptp_feature_state_t *state,
                                 uint8_t report_id,
                                 uint8_t *buffer, size_t capacity,
                                 size_t *out_len);

asi_status_t asi_ptp_set_feature(asi_ptp_feature_state_t *state,
                                 uint8_t report_id,
                                 const uint8_t *buffer, size_t length,
                                 bool contacts_active,
                                 bool *out_neutral_required);

bool asi_ptp_feature_take_neutral(asi_ptp_feature_state_t *state);
bool asi_ptp_feature_contacts_update(asi_ptp_feature_state_t *state,
                                     bool contacts_active);

#endif /* ASI_HID_PTP_H_ */

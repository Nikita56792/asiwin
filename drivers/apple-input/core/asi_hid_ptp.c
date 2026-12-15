/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Shared HID Keyboard & Windows 11 Precision Touchpad (PTP) Report Synthesizer
 */

#include "asi_hid_ptp.h"

/* ==========================================================================
 * Standard Windows HID Boot/6KRO Keyboard Report Descriptor (Report ID 0x01)
 * ========================================================================== */

static const uint8_t k_kbd_report_descriptor[ASI_KBD_DESCRIPTOR_SIZE] = {
    0x05u, 0x01u,       /* Usage Page (Generic Desktop) */
    0x09u, 0x06u,       /* Usage (Keyboard) */
    0xA1u, 0x01u,       /* Collection (Application) */
    0x85u, 0x01u,       /*   Report ID (1) */
    0x05u, 0x07u,       /*   Usage Page (Keyboard/Keypad) */
    0x19u, 0xE0u,       /*   Usage Minimum (224 - Left Control) */
    0x29u, 0xE7u,       /*   Usage Maximum (231 - Right GUI) */
    0x15u, 0x00u,       /*   Logical Minimum (0) */
    0x25u, 0x01u,       /*   Logical Maximum (1) */
    0x75u, 0x01u,       /*   Report Size (1) */
    0x95u, 0x08u,       /*   Report Count (8) */
    0x81u, 0x02u,       /*   Input (Data, Variable, Absolute) - Modifiers */
    0x95u, 0x01u,       /*   Report Count (1) */
    0x75u, 0x08u,       /*   Report Size (8) */
    0x81u, 0x01u,       /*   Input (Constant) - Reserved byte */
    0x95u, 0x05u,       /*   Report Count (5) */
    0x75u, 0x01u,       /*   Report Size (1) */
    0x05u, 0x08u,       /*   Usage Page (LEDs) */
    0x19u, 0x01u,       /*   Usage Minimum (Num Lock) */
    0x29u, 0x05u,       /*   Usage Maximum (Kana) */
    0x91u, 0x02u,       /*   Output (Data, Variable, Absolute) - LEDs */
    0x95u, 0x01u,       /*   Report Count (1) */
    0x75u, 0x03u,       /*   Report Size (3) */
    0x91u, 0x01u,       /*   Output (Constant) - LED padding */
    0x95u, 0x06u,       /*   Report Count (6) */
    0x75u, 0x08u,       /*   Report Size (8) */
    0x15u, 0x00u,       /*   Logical Minimum (0) */
    0x26u, 0xFFu, 0x00u,/*   Logical Maximum (255) */
    0x05u, 0x07u,       /*   Usage Page (Keyboard/Keypad) */
    0x19u, 0x00u,       /*   Usage Minimum (0) */
    0x29u, 0xFFu,       /*   Usage Maximum (255) */
    0x81u, 0x00u,       /*   Input (Data, Array) - 6 Keycodes */
    0xC0u               /* End Collection */
};

const uint8_t *asi_hid_kbd_get_descriptor(size_t *out_len)
{
    if (out_len) {
        *out_len = sizeof(k_kbd_report_descriptor);
    }
    return k_kbd_report_descriptor;
}

/*
 * Shared TLC 4: Native Windows 11 HID Sensor Collection (Usage Page 0x20, Usage 0x01)
 * Automatically binds to inbox SensorsHid.dll (HID_DEVICE_UP:0020_U:0001):
 *   - Physical Collection 1: Ambient Light Sensor (Usage 0x41, Report ID 0x10)
 *       Feature 0x10 (15B): ConnType, RepState, PwrState, SensState, RepInterval(32),
 *                           ChangeSensRelPct(16, 0xE4D1, exp -2), MinRepInterval(32, Data)
 *       Input   0x10 ( 7B): SensState, SensEvent, IlluminanceLux(32, 0..100000)
 *   - Physical Collection 2: Hinge Angle Sensor   (Usage 0xE4, Report ID 0x11)
 *       Feature 0x11 (15B): ConnType, RepState, PwrState, SensState, RepInterval(32),
 *                           ChangeSensAbs(16, 0x15E1, exp -1), MinRepInterval(32, Data)
 *       Input   0x11 ( 5B): SensState, SensEvent, HingeAngle(16, 0x05E1, 0..1800, exp -1)
 *
 * All enumerations use Microsoft-compliant 1-based Named Array (NAry) logical
 * collections with Logical Minimum (1), Logical Maximum (N), Report Size (8),
 * Report Count (1) preceding Collection (Logical), matching HidSensorSpec.h 1:1.
 */
#define ASI_HID_SENSOR_NARY_CONN_TYPE_FEAT                                  \
    0x0Au, 0x09u, 0x03u, /* Usage (Sensor Connection Type 0x0309) */        \
    0x15u, 0x01u,        /* Logical Minimum (1) */                          \
    0x25u, 0x03u,        /* Logical Maximum (3) */                          \
    0x75u, 0x08u,        /* Report Size (8) */                              \
    0x95u, 0x01u,        /* Report Count (1) */                             \
    0xA1u, 0x02u,        /* Collection (Logical) */                         \
    0x0Au, 0x30u, 0x08u, /*   Usage (PC Integrated 0x0830) -> 1 */          \
    0x0Au, 0x31u, 0x08u, /*   Usage (PC Attached   0x0831) -> 2 */          \
    0x0Au, 0x32u, 0x08u, /*   Usage (PC External   0x0832) -> 3 */          \
    0xB1u, 0x00u,        /*   Feature (Data, Array, Abs) */                 \
    0xC0u                /* End Collection */

#define ASI_HID_SENSOR_NARY_REPORTING_STATE_FEAT                            \
    0x0Au, 0x16u, 0x03u, /* Usage (Reporting State 0x0316) */               \
    0x15u, 0x01u,        /* Logical Minimum (1) */                          \
    0x25u, 0x06u,        /* Logical Maximum (6) */                          \
    0x75u, 0x08u,        /* Report Size (8) */                              \
    0x95u, 0x01u,        /* Report Count (1) */                             \
    0xA1u, 0x02u,        /* Collection (Logical) */                         \
    0x0Au, 0x40u, 0x08u, /*   Usage (No Events 0x0840)             -> 1 */  \
    0x0Au, 0x41u, 0x08u, /*   Usage (All Events 0x0841)            -> 2 */  \
    0x0Au, 0x42u, 0x08u, /*   Usage (Threshold Events 0x0842)      -> 3 */  \
    0x0Au, 0x43u, 0x08u, /*   Usage (No Events Wake 0x0843)        -> 4 */  \
    0x0Au, 0x44u, 0x08u, /*   Usage (All Events Wake 0x0844)       -> 5 */  \
    0x0Au, 0x45u, 0x08u, /*   Usage (Threshold Events Wake 0x0845) -> 6 */  \
    0xB1u, 0x00u,        /*   Feature (Data, Array, Abs) */                 \
    0xC0u                /* End Collection */

#define ASI_HID_SENSOR_NARY_POWER_STATE_FEAT                                \
    0x0Au, 0x19u, 0x03u, /* Usage (Power State 0x0319) */                   \
    0x15u, 0x01u,        /* Logical Minimum (1) */                          \
    0x25u, 0x06u,        /* Logical Maximum (6) */                          \
    0x75u, 0x08u,        /* Report Size (8) */                              \
    0x95u, 0x01u,        /* Report Count (1) */                             \
    0xA1u, 0x02u,        /* Collection (Logical) */                         \
    0x0Au, 0x50u, 0x08u, /*   Usage (Undefined 0x0850)         -> 1 */      \
    0x0Au, 0x51u, 0x08u, /*   Usage (D0 Full Power 0x0851)     -> 2 */      \
    0x0Au, 0x52u, 0x08u, /*   Usage (D1 Low Power 0x0852)      -> 3 */      \
    0x0Au, 0x53u, 0x08u, /*   Usage (D2 Standby Wake 0x0853)   -> 4 */      \
    0x0Au, 0x54u, 0x08u, /*   Usage (D3 Sleep Wake 0x0854)     -> 5 */      \
    0x0Au, 0x55u, 0x08u, /*   Usage (D4 Power Off 0x0855)      -> 6 */      \
    0xB1u, 0x00u,        /*   Feature (Data, Array, Abs) */                 \
    0xC0u                /* End Collection */

#define ASI_HID_SENSOR_NARY_SENSOR_STATE(MAIN_TAG)                          \
    0x0Au, 0x01u, 0x02u, /* Usage (Sensor State 0x0201) */                  \
    0x15u, 0x01u,        /* Logical Minimum (1) */                          \
    0x25u, 0x07u,        /* Logical Maximum (7) */                          \
    0x75u, 0x08u,        /* Report Size (8) */                              \
    0x95u, 0x01u,        /* Report Count (1) */                             \
    0xA1u, 0x02u,        /* Collection (Logical) */                         \
    0x0Au, 0x00u, 0x08u, /*   Usage (Undefined 0x0800)     -> 1 */          \
    0x0Au, 0x01u, 0x08u, /*   Usage (Ready 0x0801)         -> 2 */          \
    0x0Au, 0x02u, 0x08u, /*   Usage (Not Available 0x0802) -> 3 */          \
    0x0Au, 0x03u, 0x08u, /*   Usage (No Data 0x0803)       -> 4 */          \
    0x0Au, 0x04u, 0x08u, /*   Usage (Initializing 0x0804)  -> 5 */          \
    0x0Au, 0x05u, 0x08u, /*   Usage (Access Denied 0x0805) -> 6 */          \
    0x0Au, 0x06u, 0x08u, /*   Usage (Error 0x0806)         -> 7 */          \
    (MAIN_TAG), 0x00u,   /*   Feature/Input (Data, Array, Abs) */           \
    0xC0u                /* End Collection */

#define ASI_HID_SENSOR_NARY_SENSOR_EVENT_IN                                 \
    0x0Au, 0x02u, 0x02u, /* Usage (Sensor Event 0x0202) */                  \
    0x15u, 0x01u,        /* Logical Minimum (1) */                          \
    0x25u, 0x06u,        /* Logical Maximum (6) */                          \
    0x75u, 0x08u,        /* Report Size (8) */                              \
    0x95u, 0x01u,        /* Report Count (1) */                             \
    0xA1u, 0x02u,        /* Collection (Logical) */                         \
    0x0Au, 0x10u, 0x08u, /*   Usage (Unknown 0x0810)            -> 1 */     \
    0x0Au, 0x11u, 0x08u, /*   Usage (State Changed 0x0811)      -> 2 */     \
    0x0Au, 0x12u, 0x08u, /*   Usage (Property Changed 0x0812)   -> 3 */     \
    0x0Au, 0x13u, 0x08u, /*   Usage (Data Updated 0x0813)       -> 4 */     \
    0x0Au, 0x14u, 0x08u, /*   Usage (Poll Response 0x0814)      -> 5 */     \
    0x0Au, 0x15u, 0x08u, /*   Usage (Change Sensitivity 0x0815) -> 6 */     \
    0x81u, 0x00u,        /*   Input (Data, Array, Abs) */                   \
    0xC0u                /* End Collection */

#define ASI_HID_SENSOR_ALS_PHYS_DESC_BYTES                                  \
    /* Physical Collection: Ambient Light Sensor (Usage 0x41, ID 0x10) */   \
    0x09u, 0x41u,        /*   Usage (Light: Ambient Light) */               \
    0xA1u, 0x00u,        /*   Collection (Physical) */                      \
    0x85u, 0x10u,        /*     Report ID (0x10) */                         \
    ASI_HID_SENSOR_NARY_CONN_TYPE_FEAT,                                     \
    ASI_HID_SENSOR_NARY_REPORTING_STATE_FEAT,                               \
    ASI_HID_SENSOR_NARY_POWER_STATE_FEAT,                                   \
    ASI_HID_SENSOR_NARY_SENSOR_STATE(0xB1u),                                \
    0x0Au, 0x0Eu, 0x03u, /*     Usage (Report Interval 0x030E) */           \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x27u, 0xFFu, 0xFFu, 0xFFu, 0x7Fu, /* Logical Maximum (0x7FFFFFFF) */   \
    0x55u, 0x00u,        /*     Unit Exponent (0) */                        \
    0x75u, 0x20u,        /*     Report Size (32) */                         \
    0x95u, 0x01u,        /*     Report Count (1) */                         \
    0xB1u, 0x02u,        /*     Feature (Data, Var, Abs) */                 \
    0x0Au, 0xD1u, 0xE4u, /*     Usage (Illuminance | ChangeSensRelPct 0xE4D1) */ \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x26u, 0x10u, 0x27u, /*     Logical Maximum (10000 = 100.00%) */        \
    0x55u, 0x0Eu,        /*     Unit Exponent (-2) */                       \
    0x75u, 0x10u,        /*     Report Size (16) */                         \
    0x95u, 0x01u,        /*     Report Count (1) */                         \
    0xB1u, 0x02u,        /*     Feature (Data, Var, Abs) */                 \
    0x0Au, 0x04u, 0x03u, /*     Usage (Minimum Report Interval 0x0304) */   \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x27u, 0xFFu, 0xFFu, 0xFFu, 0x7Fu, /* Logical Maximum (0x7FFFFFFF) */   \
    0x55u, 0x00u,        /*     Unit Exponent (0) */                        \
    0x75u, 0x20u,        /*     Report Size (32) */                         \
    0x95u, 0x01u,        /*     Report Count (1) */                         \
    0xB1u, 0x02u,        /*     Feature (Data, Var, Abs) */                 \
    ASI_HID_SENSOR_NARY_SENSOR_STATE(0x81u),                                \
    ASI_HID_SENSOR_NARY_SENSOR_EVENT_IN,                                    \
    0x0Au, 0xD1u, 0x04u, /*     Usage (Data Field: Illuminance 0x04D1) */   \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x27u, 0xA0u, 0x86u, 0x01u, 0x00u, /* Logical Maximum (100000 lux) */   \
    0x55u, 0x00u,        /*     Unit Exponent (0) */                        \
    0x75u, 0x20u,        /*     Report Size (32) */                         \
    0x95u, 0x01u,        /*     Report Count (1) */                         \
    0x81u, 0x02u,        /*     Input (Data, Var, Abs) */                   \
    0xC0u                /*   End Collection (Physical: ALS) */

#define ASI_HID_SENSOR_HINGE_PHYS_DESC_BYTES                                \
    /* Physical Collection: Hinge Angle Sensor (Usage 0xE4, ID 0x11) */     \
    0x09u, 0xE4u,        /*   Usage (Mechanical: Hinge Angle 0xE4) */       \
    0xA1u, 0x00u,        /*   Collection (Physical) */                      \
    0x85u, 0x11u,        /*     Report ID (0x11) */                         \
    ASI_HID_SENSOR_NARY_CONN_TYPE_FEAT,                                     \
    ASI_HID_SENSOR_NARY_REPORTING_STATE_FEAT,                               \
    ASI_HID_SENSOR_NARY_POWER_STATE_FEAT,                                   \
    ASI_HID_SENSOR_NARY_SENSOR_STATE(0xB1u),                                \
    0x0Au, 0x0Eu, 0x03u, /*     Usage (Report Interval 0x030E) */           \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x27u, 0xFFu, 0xFFu, 0xFFu, 0x7Fu, /* Logical Maximum (0x7FFFFFFF) */   \
    0x55u, 0x00u,        /*     Unit Exponent (0) */                        \
    0x75u, 0x20u,        /*     Report Size (32) */                         \
    0x95u, 0x01u,        /*     Report Count (1) */                         \
    0xB1u, 0x02u,        /*     Feature (Data, Var, Abs) */                 \
    0x0Au, 0xE1u, 0x15u, /*     Usage (HingeAngle | ChangeSensAbs 0x15E1) */ \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x26u, 0x08u, 0x07u, /*     Logical Maximum (1800 = 180.0 deg) */       \
    0x55u, 0x0Fu,        /*     Unit Exponent (-1) */                       \
    0x75u, 0x10u,        /*     Report Size (16) */                         \
    0x95u, 0x01u,        /*     Report Count (1) */                         \
    0xB1u, 0x02u,        /*     Feature (Data, Var, Abs) */                 \
    0x0Au, 0x04u, 0x03u, /*     Usage (Minimum Report Interval 0x0304) */   \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x27u, 0xFFu, 0xFFu, 0xFFu, 0x7Fu, /* Logical Maximum (0x7FFFFFFF) */   \
    0x55u, 0x00u,        /*     Unit Exponent (0) */                        \
    0x75u, 0x20u,        /*     Report Size (32) */                         \
    0x95u, 0x01u,        /*     Report Count (1) */                         \
    0xB1u, 0x02u,        /*     Feature (Data, Var, Abs) */                 \
    ASI_HID_SENSOR_NARY_SENSOR_STATE(0x81u),                                \
    ASI_HID_SENSOR_NARY_SENSOR_EVENT_IN,                                    \
    0x0Au, 0xE1u, 0x05u, /*     Usage (Data Field: Hinge Angle 0x05E1) */   \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x26u, 0x08u, 0x07u, /*     Logical Maximum (1800 = 180.0 deg) */       \
    0x55u, 0x0Fu,        /*     Unit Exponent (-1) */                       \
    0x75u, 0x10u,        /*     Report Size (16) */                         \
    0x95u, 0x01u,        /*     Report Count (1) */                         \
    0x81u, 0x02u,        /*     Input (Data, Var, Abs) */                   \
    0x55u, 0x00u,        /*     Unit Exponent (0) - clean global state */   \
    0xC0u                /*   End Collection (Physical: Hinge Angle) */

#define ASI_HID_SENSOR_COLLECTION_DESC_BYTES                                \
    /* --- TLC 4: Native Windows 11 HID Sensor Collection (UP 0x20, U 0x01) --- */ \
    0x05u, 0x20u,        /* Usage Page (Sensors) */                         \
    0x09u, 0x01u,        /* Usage (Sensor Collection) */                    \
    0xA1u, 0x01u,        /* Collection (Application) */                     \
    ASI_HID_SENSOR_ALS_PHYS_DESC_BYTES,                                     \
    ASI_HID_SENSOR_HINGE_PHYS_DESC_BYTES,                                   \
    0xC0u                /* End Collection (Application: Sensor Collection) */

/* Standalone HID Sensor Descriptors (dedicated optional SensorVhf PDO) */
static const uint8_t k_apple_sensor_als_desc[] = {
    0x05u, 0x20u,        /* Usage Page (Sensors) */
    0x09u, 0x01u,        /* Usage (Sensor Collection) */
    0xA1u, 0x01u,        /* Collection (Application) */
    ASI_HID_SENSOR_ALS_PHYS_DESC_BYTES,
    0xC0u                /* End Collection (Application) */
};

static const uint8_t k_apple_sensor_hinge_desc[] = {
    0x05u, 0x20u,        /* Usage Page (Sensors) */
    0x09u, 0x01u,        /* Usage (Sensor Collection) */
    0xA1u, 0x01u,        /* Collection (Application) */
    ASI_HID_SENSOR_HINGE_PHYS_DESC_BYTES,
    0xC0u                /* End Collection (Application) */
};

static const uint8_t k_apple_sensor_both_desc[] = {
    ASI_HID_SENSOR_COLLECTION_DESC_BYTES
};

const uint8_t *asi_hid_sensor_get_descriptor(uint32_t sensor_mask, size_t *out_len)
{
    uint32_t m = sensor_mask & ASI_SENSOR_MASK_ALL;
    const uint8_t *desc = NULL;
    size_t len = 0u;

    if (m == ASI_SENSOR_MASK_ALL) {
        desc = k_apple_sensor_both_desc;
        len  = sizeof(k_apple_sensor_both_desc);
    } else if (m == ASI_SENSOR_MASK_ALS) {
        desc = k_apple_sensor_als_desc;
        len  = sizeof(k_apple_sensor_als_desc);
    } else if (m == ASI_SENSOR_MASK_HINGE) {
        desc = k_apple_sensor_hinge_desc;
        len  = sizeof(k_apple_sensor_hinge_desc);
    }

    if (out_len) {
        *out_len = len;
    }
    return desc;
}

/*
 * Standard Windows 11 Combined Multi-TLC HID Report Descriptor for SPI-HID:
 *   - TLC 1: Standard 6KRO Boot Keyboard (Report ID 0x01, 9 bytes in, 2 bytes LED out)
 *   - TLC 2: Native HID Sensor Collection (Usage Page 0x20, Usage 0x01, IDs 0x10 & 0x11)
 */
static const uint8_t k_apple_spi_combo_desc[] = {
    0x05u, 0x01u,       /* Usage Page (Generic Desktop) */
    0x09u, 0x06u,       /* Usage (Keyboard) */
    0xA1u, 0x01u,       /* Collection (Application) */
    0x85u, 0x01u,       /*   Report ID (1) */
    0x05u, 0x07u,       /*   Usage Page (Keyboard/Keypad) */
    0x19u, 0xE0u,       /*   Usage Minimum (224 - Left Control) */
    0x29u, 0xE7u,       /*   Usage Maximum (231 - Right GUI) */
    0x15u, 0x00u,       /*   Logical Minimum (0) */
    0x25u, 0x01u,       /*   Logical Maximum (1) */
    0x75u, 0x01u,       /*   Report Size (1) */
    0x95u, 0x08u,       /*   Report Count (8) */
    0x81u, 0x02u,       /*   Input (Data, Variable, Absolute) - Modifiers */
    0x95u, 0x01u,       /*   Report Count (1) */
    0x75u, 0x08u,       /*   Report Size (8) */
    0x81u, 0x01u,       /*   Input (Constant) - Reserved byte */
    0x95u, 0x05u,       /*   Report Count (5) */
    0x75u, 0x01u,       /*   Report Size (1) */
    0x05u, 0x08u,       /*   Usage Page (LEDs) */
    0x19u, 0x01u,       /*   Usage Minimum (Num Lock) */
    0x29u, 0x05u,       /*   Usage Maximum (Kana) */
    0x91u, 0x02u,       /*   Output (Data, Variable, Absolute) - LEDs */
    0x95u, 0x01u,       /*   Report Count (1) */
    0x75u, 0x03u,       /*   Report Size (3) */
    0x91u, 0x01u,       /*   Output (Constant) - LED padding */
    0x95u, 0x06u,       /*   Report Count (6) */
    0x75u, 0x08u,       /*   Report Size (8) */
    0x15u, 0x00u,       /*   Logical Minimum (0) */
    0x26u, 0xFFu, 0x00u,/*   Logical Maximum (255) */
    0x05u, 0x07u,       /*   Usage Page (Keyboard/Keypad) */
    0x19u, 0x00u,       /*   Usage Minimum (0) */
    0x29u, 0xFFu,       /*   Usage Maximum (255) */
    0x81u, 0x00u,       /*   Input (Data, Array) - 6 Keycodes */
    0xC0u,              /* End Collection */

    ASI_HID_SENSOR_COLLECTION_DESC_BYTES
};

const uint8_t *asi_hid_spi_core_get_descriptor(size_t *out_len)
{
    if (out_len) {
        *out_len = sizeof(k_kbd_report_descriptor);
    }
    return k_kbd_report_descriptor;
}

const uint8_t *asi_hid_spi_combo_get_descriptor(size_t *out_len)
{
    if (out_len) {
        *out_len = sizeof(k_apple_spi_combo_desc);
    }
    return k_apple_spi_combo_desc;
}

/*
 * Exact live-proven wave7 3-TLC Core HID Report Descriptor for DockChannel MTP
 * (WITHOUT TLC 4 Sensor Collection):
 *   - TLC 1: Standard 6KRO Boot Keyboard (Report ID 0x01, 9 bytes in, 2 bytes LED out)
 *   - TLC 2: Consumer Control            (Report ID 0x52, 3 bytes: M2 hw bits 0..4
 *                                         + Mute/VolUp/VolDn + BrightUp/BrightDn)
 *   - TLC 3: Relative Mouse/Trackpad     (Report ID 0x02, 8 bytes: Buttons[3], X, Y,
 *                                         Wheel 0x38, AC Pan 0x0238, 2 pad bytes)
 */
#define ASI_HID_MTP_CORE_DESC_BYTES                                         \
    /* --- TLC 1: Standard 6KRO Boot Keyboard (Report ID 0x01, 9 bytes) --- */ \
    0x05u, 0x01u,       /* Usage Page (Generic Desktop) */                  \
    0x09u, 0x06u,       /* Usage (Keyboard) */                              \
    0xA1u, 0x01u,       /* Collection (Application) */                      \
    0x85u, 0x01u,       /*   Report ID (1) */                               \
    0x05u, 0x07u,       /*   Usage Page (Keyboard/Keypad) */                \
    0x19u, 0xE0u,       /*   Usage Minimum (Left Control) */                \
    0x29u, 0xE7u,       /*   Usage Maximum (Right GUI) */                   \
    0x15u, 0x00u,       /*   Logical Minimum (0) */                         \
    0x25u, 0x01u,       /*   Logical Maximum (1) */                         \
    0x75u, 0x01u,       /*   Report Size (1) */                             \
    0x95u, 0x08u,       /*   Report Count (8) */                            \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) - Modifiers */            \
    0x95u, 0x01u,       /*   Report Count (1) */                            \
    0x75u, 0x08u,       /*   Report Size (8) */                             \
    0x81u, 0x01u,       /*   Input (Const) - Reserved */                    \
    0x95u, 0x05u,       /*   Report Count (5) */                            \
    0x75u, 0x01u,       /*   Report Size (1) */                             \
    0x05u, 0x08u,       /*   Usage Page (LEDs) */                           \
    0x19u, 0x01u,       /*   Usage Minimum (Num Lock) */                    \
    0x29u, 0x05u,       /*   Usage Maximum (Kana) */                        \
    0x91u, 0x02u,       /*   Output (Data,Var,Abs) - LEDs */                \
    0x95u, 0x01u,       /*   Report Count (1) */                            \
    0x75u, 0x03u,       /*   Report Size (3) */                             \
    0x91u, 0x01u,       /*   Output (Const) - LED padding */                \
    0x95u, 0x06u,       /*   Report Count (6) */                            \
    0x75u, 0x08u,       /*   Report Size (8) */                             \
    0x15u, 0x00u,       /*   Logical Minimum (0) */                         \
    0x26u, 0xFFu, 0x00u,/*   Logical Maximum (255) */                       \
    0x05u, 0x07u,       /*   Usage Page (Keyboard/Keypad) */                \
    0x19u, 0x00u,       /*   Usage Minimum (0) */                           \
    0x2Au, 0xFFu, 0x00u,/*   Usage Maximum (255) */                         \
    0x81u, 0x00u,       /*   Input (Data,Array) - 6 Keycodes */             \
    0xC0u,              /* End Collection */                                \
                                                                            \
    /* --- TLC 2: Consumer Control (Report ID 0x52, 3 bytes) --- */         \
    0x05u, 0x0Cu,       /* Usage Page (Consumer) */                         \
    0x09u, 0x01u,       /* Usage (Consumer Control) */                      \
    0xA1u, 0x01u,       /* Collection (Application) */                      \
    0x85u, 0x52u,       /*   Report ID (0x52) */                            \
    0x15u, 0x00u,       /*   Logical Minimum (0) */                         \
    0x25u, 0x01u,       /*   Logical Maximum (1) */                         \
    0x75u, 0x01u,       /*   Report Size (1) */                             \
    0x95u, 0x01u,       /*   Report Count (1) */                            \
    0x09u, 0xCDu,       /*   Usage (Play/Pause)          - byte1 bit 0 (M2 hw bit 0) */ \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) */                        \
    0x09u, 0xB3u,       /*   Usage (Fast Forward)        - byte1 bit 1 (M2 hw bit 1) */ \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) */                        \
    0x09u, 0xB4u,       /*   Usage (Rewind)              - byte1 bit 2 (M2 hw bit 2) */ \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) */                        \
    0x09u, 0xB5u,       /*   Usage (Scan Next Track)     - byte1 bit 3 (M2 hw bit 3) */ \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) */                        \
    0x09u, 0xB6u,       /*   Usage (Scan Previous Track) - byte1 bit 4 (M2 hw bit 4) */ \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) */                        \
    0x09u, 0xE2u,       /*   Usage (Mute)                - byte1 bit 5 */   \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) */                        \
    0x09u, 0xE9u,       /*   Usage (Volume Increment)    - byte1 bit 6 */   \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) */                        \
    0x09u, 0xEAu,       /*   Usage (Volume Decrement)    - byte1 bit 7 */   \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) */                        \
    0x09u, 0x6Fu,       /*   Usage (Display Brightness Increment) - byte2 bit 0 */ \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) */                        \
    0x09u, 0x70u,       /*   Usage (Display Brightness Decrement) - byte2 bit 1 */ \
    0x81u, 0x02u,       /*   Input (Data,Var,Abs) */                        \
    0x95u, 0x06u,       /*   Report Count (6) */                            \
    0x75u, 0x01u,       /*   Report Size (1) */                             \
    0x81u, 0x01u,       /*   Input (Const) - 6 pad bits */                  \
    0xC0u,              /* End Collection */                                \
                                                                            \
    /* --- TLC 3: Trackpad Boot/Mouse + Smooth V/H Scroll (Report ID 0x02, 8 bytes) --- */ \
    0x05u, 0x01u,       /* Usage Page (Generic Desktop) */                  \
    0x09u, 0x02u,       /* Usage (Mouse) */                                 \
    0xA1u, 0x01u,       /* Collection (Application) */                      \
    0x09u, 0x01u,       /*   Usage (Pointer) */                             \
    0xA1u, 0x00u,       /*   Collection (Physical) */                       \
    0x85u, 0x02u,       /*     Report ID (2) */                             \
    0x05u, 0x09u,       /*     Usage Page (Button) */                       \
    0x19u, 0x01u,       /*     Usage Minimum (Button 1) */                  \
    0x29u, 0x03u,       /*     Usage Maximum (Button 3) */                  \
    0x15u, 0x00u,       /*     Logical Minimum (0) */                       \
    0x25u, 0x01u,       /*     Logical Maximum (1) */                       \
    0x95u, 0x03u,       /*     Report Count (3) */                          \
    0x75u, 0x01u,       /*     Report Size (1) */                           \
    0x81u, 0x02u,       /*     Input (Data,Var,Abs) - Buttons 1..3 */       \
    0x95u, 0x01u,       /*     Report Count (1) */                          \
    0x75u, 0x05u,       /*     Report Size (5) */                           \
    0x81u, 0x01u,       /*     Input (Const) - 5 pad bits */                \
    0x05u, 0x01u,       /*     Usage Page (Generic Desktop) */              \
    0x09u, 0x30u,       /*     Usage (X) */                                 \
    0x09u, 0x31u,       /*     Usage (Y) */                                 \
    0x09u, 0x38u,       /*     Usage (Wheel) */                             \
    0x15u, 0x81u,       /*     Logical Minimum (-127) */                    \
    0x25u, 0x7Fu,       /*     Logical Maximum (+127) */                    \
    0x75u, 0x08u,       /*     Report Size (8) */                           \
    0x95u, 0x03u,       /*     Report Count (3) */                          \
    0x81u, 0x06u,       /*     Input (Data,Var,Rel) - X, Y, Vertical Wheel */ \
    0x05u, 0x0Cu,       /*     Usage Page (Consumer) */                     \
    0x0Au, 0x38u, 0x02u,/*     Usage (AC Pan) */                            \
    0x15u, 0x81u,       /*     Logical Minimum (-127) */                    \
    0x25u, 0x7Fu,       /*     Logical Maximum (+127) */                    \
    0x75u, 0x08u,       /*     Report Size (8) */                           \
    0x95u, 0x01u,       /*     Report Count (1) */                          \
    0x81u, 0x06u,       /*     Input (Data,Var,Rel) - Horizontal Wheel (AC Pan) */ \
    0x95u, 0x02u,       /*     Report Count (2) */                          \
    0x75u, 0x08u,       /*     Report Size (8) */                           \
    0x81u, 0x01u,       /*     Input (Const) - 2 pad bytes */               \
    0xC0u,              /*   End Collection */                              \
    0xC0u               /* End Collection */

static const uint8_t k_apple_mtp_core_desc[] = {
    ASI_HID_MTP_CORE_DESC_BYTES
};

const uint8_t *asi_hid_mtp_core_get_descriptor(size_t *out_len)
{
    if (out_len) {
        *out_len = sizeof(k_apple_mtp_core_desc);
    }
    return k_apple_mtp_core_desc;
}

/*
 * Standard Windows 11 Combined Multi-TLC HID Report Descriptor (Single VHFHANDLE):
 *   - TLC 1..3: Exact wave7 3-TLC core (Keyboard 0x01, Consumer 0x52, Mouse 0x02)
 *   - TLC 4:    Native HID Sensor Collection (Usage Page 0x20, Usage 0x01:
 *               ALS ID 0x10 + Hinge Angle ID 0x11)
 */
static const uint8_t k_apple_mtp_combo_desc[] = {
    ASI_HID_MTP_CORE_DESC_BYTES,

    ASI_HID_SENSOR_COLLECTION_DESC_BYTES
};

const uint8_t *asi_hid_mtp_combo_get_descriptor(size_t *out_len)
{
    if (out_len) {
        *out_len = sizeof(k_apple_mtp_combo_desc);
    }
    return k_apple_mtp_combo_desc;
}

void asi_kbd_state_init(asi_kbd_state_t *state)
{
    if (!state) {
        return;
    }
    asi_memzero(state, sizeof(*state));
    state->fn_media_default    = (ASI_FN_MODE_DEFAULT != 0u);
    state->globe_layout_switch = (ASI_GLOBE_LAYOUT_SWITCH_DEFAULT != 0u);
}

void asi_kbd_set_fn_mode(asi_kbd_state_t *state, uint32_t fn_mode)
{
    if (!state) {
        return;
    }
    state->fn_media_default = (fn_mode != ASI_FN_MODE_STANDARD);
}

uint32_t asi_kbd_get_fn_mode(const asi_kbd_state_t *state)
{
    if (!state) {
        return ASI_FN_MODE_DEFAULT;
    }
    return state->fn_media_default ? ASI_FN_MODE_MAC_MEDIA : ASI_FN_MODE_STANDARD;
}

void asi_kbd_set_globe_layout_switch(asi_kbd_state_t *state, bool enabled)
{
    if (!state) {
        return;
    }
    state->globe_layout_switch = enabled;
}

void asi_hid_kbd_notify_external_activity(asi_kbd_state_t *state)
{
    if (state && state->fn_held) {
        state->fn_used_as_modifier = true;
    }
}

bool asi_hid_kbd_take_fn_mode_changed(asi_kbd_state_t *state,
                                      bool *out_media_default)
{
    bool changed;

    if (!state) {
        return false;
    }
    changed = state->fn_mode_changed;
    state->fn_mode_changed = false;
    if (changed && out_media_default) {
        *out_media_default = state->fn_media_default;
    }
    return changed;
}

bool asi_hid_kbd_take_globe_tap(asi_kbd_state_t *state,
                                uint8_t out_press[ASI_KBD_HID_REPORT_SIZE],
                                uint8_t out_release[ASI_KBD_HID_REPORT_SIZE])
{
    if (!state || !out_press || !out_release || !state->pending_globe_tap) {
        return false;
    }

    state->pending_globe_tap = false;

    asi_memzero(out_press, ASI_KBD_HID_REPORT_SIZE);
    out_press[0] = ASI_KBD_REPORT_ID;
    out_press[1] = ASI_HID_MOD_LGUI;
    out_press[3] = ASI_HID_KEY_SPACE;

    asi_memzero(out_release, ASI_KBD_HID_REPORT_SIZE);
    out_release[0] = ASI_KBD_REPORT_ID;
    return true;
}

static bool is_apple_f_key(uint8_t usage)
{
    return (usage >= ASI_HID_KEY_F1 && usage <= ASI_HID_KEY_F12);
}

static uint8_t translate_apple_f_media_key(uint8_t usage,
                                           uint8_t *synth_mods,
                                           uint8_t *consumer_b1,
                                           uint8_t *consumer_b2,
                                           bool *kbd_bl_down,
                                           bool *kbd_bl_up)
{
    switch (usage) {
    case ASI_HID_KEY_F1:
        *consumer_b2 |= ASI_CONSUMER_B2_BRIGHT_DOWN;
        return ASI_HID_KEY_NONE;
    case ASI_HID_KEY_F2:
        *consumer_b2 |= ASI_CONSUMER_B2_BRIGHT_UP;
        return ASI_HID_KEY_NONE;
    case ASI_HID_KEY_F3:
        *synth_mods |= ASI_HID_MOD_LGUI;
        return ASI_HID_KEY_TAB;
    case ASI_HID_KEY_F4:
        *synth_mods |= ASI_HID_MOD_LGUI;
        return ASI_HID_KEY_S;
    case ASI_HID_KEY_F5:
        *kbd_bl_down = true;
        return ASI_HID_KEY_NONE;
    case ASI_HID_KEY_F6:
        *kbd_bl_up = true;
        return ASI_HID_KEY_NONE;
    case ASI_HID_KEY_F7:
        *consumer_b1 |= ASI_CONSUMER_B1_PREV_TRACK;
        return ASI_HID_KEY_NONE;
    case ASI_HID_KEY_F8:
        *consumer_b1 |= ASI_CONSUMER_B1_PLAY_PAUSE;
        return ASI_HID_KEY_NONE;
    case ASI_HID_KEY_F9:
        *consumer_b1 |= ASI_CONSUMER_B1_NEXT_TRACK;
        return ASI_HID_KEY_NONE;
    case ASI_HID_KEY_F10:
        *consumer_b1 |= ASI_CONSUMER_B1_MUTE;
        return ASI_HID_KEY_NONE;
    case ASI_HID_KEY_F11:
        *consumer_b1 |= ASI_CONSUMER_B1_VOL_DOWN;
        return ASI_HID_KEY_NONE;
    case ASI_HID_KEY_F12:
        *consumer_b1 |= ASI_CONSUMER_B1_VOL_UP;
        return ASI_HID_KEY_NONE;
    default:
        return usage;
    }
}

static uint8_t translate_apple_fn_nav_key(uint8_t usage, bool *fn_esc_down)
{
    switch (usage) {
    case ASI_HID_KEY_ESC:
        *fn_esc_down = true;
        return ASI_HID_KEY_NONE;
    case ASI_HID_KEY_BACKSPACE:
        return ASI_HID_KEY_DELETE;
    case ASI_HID_KEY_ENTER:
        return ASI_HID_KEY_INSERT;
    case ASI_HID_KEY_LEFT:
        return ASI_HID_KEY_HOME;
    case ASI_HID_KEY_RIGHT:
        return ASI_HID_KEY_END;
    case ASI_HID_KEY_UP:
        return ASI_HID_KEY_PAGE_UP;
    case ASI_HID_KEY_DOWN:
        return ASI_HID_KEY_PAGE_DOWN;
    default:
        return usage;
    }
}

asi_status_t asi_hid_kbd_translate(asi_kbd_state_t *state,
                                   const uint8_t *raw_in, size_t raw_len,
                                   uint8_t out_report[ASI_KBD_HID_REPORT_SIZE])
{
    const uint8_t *body;
    bool prev_fn_held;
    bool have_fn_byte = false;
    bool fn_held = false;
    bool rollover = false;
    bool any_key_or_mod = false;
    uint8_t fn_cb1 = 0u;
    uint8_t fn_cb2 = 0u;
    bool fn_bl_down = false;
    bool fn_bl_up = false;

    if (!state || !raw_in || !out_report) {
        return ASI_ERR_ARG;
    }

    prev_fn_held = state->fn_held;

    if (raw_len == ASI_KBD_BOOT_REPORT_SIZE) {
        /* Pure 8-byte USB Boot Keyboard report: [mod, rsv, k0..k5] */
        body = raw_in;
        fn_held = state->fn_held;
    } else if (raw_len == ASI_KBD_HID_REPORT_SIZE) {
        /* 9-byte report with leading Report ID (0x01) */
        if (raw_in[0] != ASI_KBD_REPORT_ID) {
            return ASI_ERR_PROTO;
        }
        body = raw_in + 1u;
        fn_held = state->fn_held;
    } else if (raw_len >= 10u) {
        /* Apple 10-byte keyboard report: [id=0x01, mod, rsv, k0..k5, fn_byte] */
        if (raw_in[0] != ASI_KBD_REPORT_ID) {
            return ASI_ERR_PROTO;
        }
        body = raw_in + 1u;
        have_fn_byte = true;
        fn_held = (raw_in[9] & 0x03u) != 0u;
        state->fn_held = fn_held;
    } else {
        return ASI_ERR_LENGTH;
    }

    /* Check for phantom / ErrorRollOver condition (0x01) and any active key/mod */
    if (body[0] != 0u) {
        any_key_or_mod = true;
    }
    for (size_t i = 0u; i < ASI_KBD_MAX_KEYS; ++i) {
        if (body[2u + i] == ASI_HID_KEY_ERR_ROLLOVER) {
            rollover = true;
            any_key_or_mod = true;
            break;
        }
        if (body[2u + i] != ASI_HID_KEY_NONE) {
            any_key_or_mod = true;
        }
    }

    /* Track standalone Globe/Fn tap vs chorded modifier use */
    if (fn_held) {
        if (!prev_fn_held) {
            state->fn_used_as_modifier =
                any_key_or_mod ||
                ((state->hw_consumer_b1 & ASI_CONSUMER_B1_HW_MASK) != 0u);
        } else if (any_key_or_mod) {
            state->fn_used_as_modifier = true;
        }
    } else {
        if (have_fn_byte && prev_fn_held) {
            if (state->globe_layout_switch &&
                !state->fn_used_as_modifier &&
                !any_key_or_mod &&
                !rollover &&
                (state->hw_consumer_b1 & ASI_CONSUMER_B1_HW_MASK) == 0u) {
                state->pending_globe_tap = true;
            }
        }
        state->fn_used_as_modifier = false;
    }

    asi_memzero(out_report, ASI_KBD_HID_REPORT_SIZE);
    out_report[0] = ASI_KBD_REPORT_ID;
    out_report[1] = body[0]; /* Modifiers */
    out_report[2] = 0u;      /* Reserved must be 0 */

    if (rollover) {
        /* Preserve last valid keys & Fn/synth-mod latches on phantom rollover per USB HID spec */
        out_report[1] = (uint8_t)(body[0] | state->last_synth_mods);
        state->last_modifiers = out_report[1];
        asi_memcpy(out_report + 3u, state->last_keys, ASI_KBD_MAX_KEYS);
        state->kbd_bl_repeat_dir     = ASI_KBD_BL_STEP_NONE;
        state->kbd_bl_repeat_armed   = false;
        state->kbd_bl_repeat_next_ms = 0u;
    } else {
        uint8_t next_raw[ASI_KBD_MAX_KEYS];
        bool    next_fn[ASI_KBD_MAX_KEYS];
        bool    next_media[ASI_KBD_MAX_KEYS];
        uint8_t synth_mods = 0u;
        bool    fn_esc_now = false;
        bool    cmd_mod    = (body[0] & ASI_HID_MOD_CMD_MASK) != 0u;
        bool    shift_mod  = (body[0] & (ASI_HID_MOD_LSHIFT | ASI_HID_MOD_RSHIFT)) != 0u;
        bool    live_media;
        bool    repeat_allowed;

        asi_memzero(next_raw, sizeof(next_raw));
        asi_memzero(next_fn, sizeof(next_fn));
        asi_memzero(next_media, sizeof(next_media));

        for (size_t i = 0u; i < ASI_KBD_MAX_KEYS; ++i) {
            uint8_t raw_k = body[2u + i];
            uint8_t out_k = ASI_HID_KEY_NONE;

            if (raw_k != ASI_HID_KEY_NONE) {
                /* Per-physical-key Fn & media-mode latching (matches macOS & Linux hid-apple):
                 * If this key was already held, preserve its original Fn and F-key media
                 * state so releasing Fn mid-hold (or toggling Fn+Esc mid-hold) never fires
                 * a spurious key or leaves a synthesized modifier (Win+Tab/Win+S) stuck.
                 * In Mac Media default mode (FnMode=1), exclude Ctrl/Alt/Win chords (0xDD)
                 * so Windows shortcuts like Ctrl+F5 and Alt+F4 pass through as raw F-keys,
                 * and exclude Shift+F3 / Shift+F4 from Win+Tab / Win+S media hijack. */
                bool use_fn    = fn_held;
                bool use_media = state->fn_media_default ? (!cmd_mod && !fn_held) : fn_held;
                if (use_media && shift_mod &&
                    (raw_k == ASI_HID_KEY_F3 || raw_k == ASI_HID_KEY_F4)) {
                    use_media = false;
                }
                for (size_t p = 0u; p < ASI_KBD_MAX_KEYS; ++p) {
                    if (state->prev_raw_keys[p] == raw_k) {
                        use_fn    = state->prev_raw_fn[p];
                        use_media = state->prev_raw_media[p];
                        break;
                    }
                }
                next_raw[i]   = raw_k;
                next_fn[i]    = use_fn;
                next_media[i] = use_media;

                if (is_apple_f_key(raw_k)) {
                    out_k = use_media
                                ? translate_apple_f_media_key(raw_k, &synth_mods,
                                                              &fn_cb1, &fn_cb2,
                                                              &fn_bl_down, &fn_bl_up)
                                : raw_k;
                } else {
                    out_k = use_fn
                                ? translate_apple_fn_nav_key(raw_k, &fn_esc_now)
                                : raw_k;
                }
            }
            out_report[3u + i] = out_k;
        }

        out_report[1] = (uint8_t)(body[0] | synth_mods);
        asi_memcpy(state->prev_raw_keys, next_raw, sizeof(next_raw));
        asi_memcpy(state->prev_raw_fn, next_fn, sizeof(next_fn));
        asi_memcpy(state->prev_raw_media, next_media, sizeof(next_media));
        state->fn_consumer_b1 = fn_cb1;
        state->fn_consumer_b2 = fn_cb2;

        /* Fn+Esc live Fn-Lock toggle on rising edge (Esc itself is swallowed) */
        if (fn_esc_now && !state->fn_esc_held) {
            state->fn_media_default = !state->fn_media_default;
            state->fn_mode_changed  = true;
        }
        state->fn_esc_held = fn_esc_now;

        live_media     = state->fn_media_default ? (!cmd_mod && !fn_held) : fn_held;
        repeat_allowed = !cmd_mod && live_media;

        if (fn_bl_down && !state->fn_kbd_bl_down_held) {
            state->pending_kbd_bl_step   = ASI_KBD_BL_STEP_DOWN;
            state->kbd_bl_repeat_dir     = repeat_allowed ? ASI_KBD_BL_STEP_DOWN : ASI_KBD_BL_STEP_NONE;
            state->kbd_bl_repeat_armed   = false;
            state->kbd_bl_repeat_next_ms = 0u;
        } else if (fn_bl_up && !state->fn_kbd_bl_up_held) {
            state->pending_kbd_bl_step   = ASI_KBD_BL_STEP_UP;
            state->kbd_bl_repeat_dir     = repeat_allowed ? ASI_KBD_BL_STEP_UP : ASI_KBD_BL_STEP_NONE;
            state->kbd_bl_repeat_armed   = false;
            state->kbd_bl_repeat_next_ms = 0u;
        }
        if (!repeat_allowed ||
            (state->kbd_bl_repeat_dir == ASI_KBD_BL_STEP_DOWN && !fn_bl_down) ||
            (state->kbd_bl_repeat_dir == ASI_KBD_BL_STEP_UP   && !fn_bl_up)) {
            state->kbd_bl_repeat_dir     = ASI_KBD_BL_STEP_NONE;
            state->kbd_bl_repeat_armed   = false;
            state->kbd_bl_repeat_next_ms = 0u;
        }
        state->fn_kbd_bl_down_held = fn_bl_down;
        state->fn_kbd_bl_up_held   = fn_bl_up;

        state->last_synth_mods = synth_mods;
        state->last_modifiers  = out_report[1];
        asi_memcpy(state->last_keys, out_report + 3u, ASI_KBD_MAX_KEYS);
    }

    return ASI_OK;
}

bool asi_hid_kbd_build_consumer_report(
    asi_kbd_state_t *state,
    uint8_t out_report[ASI_CONSUMER_HID_REPORT_SIZE])
{
    uint8_t b1;
    uint8_t b2;

    if (!state || !out_report) {
        return false;
    }

    b1 = (uint8_t)((state->hw_consumer_b1 & ASI_CONSUMER_B1_HW_MASK) |
                   state->fn_consumer_b1);
    b2 = state->fn_consumer_b2;

    if (b1 == state->last_consumer_b1 && b2 == state->last_consumer_b2) {
        return false;
    }

    state->last_consumer_b1 = b1;
    state->last_consumer_b2 = b2;
    out_report[0] = ASI_CONSUMER_REPORT_ID;
    out_report[1] = b1;
    out_report[2] = b2;
    return true;
}

bool asi_hid_kbd_update_hw_consumer(
    asi_kbd_state_t *state,
    const uint8_t *raw_in, size_t raw_len,
    uint8_t out_report[ASI_CONSUMER_HID_REPORT_SIZE])
{
    uint8_t hw_bits;

    if (!state || !raw_in || !out_report ||
        raw_len < 2u || raw_in[0] != ASI_CONSUMER_REPORT_ID) {
        return false;
    }

    hw_bits = (uint8_t)(raw_in[1] & ASI_CONSUMER_B1_HW_MASK);
    if (state->fn_held && hw_bits != 0u) {
        state->fn_used_as_modifier = true;
    }
    state->hw_consumer_b1 = hw_bits;
    return asi_hid_kbd_build_consumer_report(state, out_report);
}

asi_status_t asi_hid_kbd_parse_leds_with_id(asi_kbd_state_t *state,
                                            uint8_t report_id,
                                            const uint8_t *out_report, size_t len,
                                            uint8_t *out_leds)
{
    uint8_t leds;

    if (!state || !out_report || !out_leds) {
        return ASI_ERR_ARG;
    }
    if (report_id != 0u && report_id != ASI_KBD_REPORT_ID) {
        return ASI_ERR_PROTO;
    }
    if (len == 1u) {
        leds = (uint8_t)(out_report[0] & 0x1Fu);
    } else if (len >= 2u &&
               (out_report[0] == ASI_KBD_REPORT_ID ||
                (out_report[0] == 0u && report_id == ASI_KBD_REPORT_ID))) {
        leds = (uint8_t)(out_report[1] & 0x1Fu);
    } else {
        return ASI_ERR_LENGTH;
    }

    state->led_state = leds;
    *out_leds = leds;
    return ASI_OK;
}

asi_status_t asi_hid_kbd_parse_leds(asi_kbd_state_t *state,
                                    const uint8_t *out_report, size_t len,
                                    uint8_t *out_leds)
{
    return asi_hid_kbd_parse_leds_with_id(state, 0u, out_report, len, out_leds);
}

int8_t asi_hid_kbd_take_backlight_step(asi_kbd_state_t *state)
{
    int8_t step;

    if (!state) {
        return ASI_KBD_BL_STEP_NONE;
    }
    step = state->pending_kbd_bl_step;
    state->pending_kbd_bl_step = ASI_KBD_BL_STEP_NONE;
    return step;
}

bool asi_hid_kbd_backlight_repeat_active(const asi_kbd_state_t *state)
{
    return (state != NULL && state->kbd_bl_repeat_dir != ASI_KBD_BL_STEP_NONE);
}

int8_t asi_hid_kbd_backlight_repeat_tick(asi_kbd_state_t *state, uint64_t now_ms)
{
    if (!state || state->kbd_bl_repeat_dir == ASI_KBD_BL_STEP_NONE) {
        return ASI_KBD_BL_STEP_NONE;
    }

    if (!state->kbd_bl_repeat_armed) {
        state->kbd_bl_repeat_armed   = true;
        state->kbd_bl_repeat_next_ms = now_ms + (uint64_t)ASI_KBD_BL_REPEAT_DELAY_MS;
        return ASI_KBD_BL_STEP_NONE;
    }

    if (now_ms < state->kbd_bl_repeat_next_ms) {
        return ASI_KBD_BL_STEP_NONE;
    }

    state->kbd_bl_repeat_next_ms = now_ms + (uint64_t)ASI_KBD_BL_REPEAT_INTERVAL_MS;
    return state->kbd_bl_repeat_dir;
}

uint32_t asi_kbd_backlight_step_level255(uint32_t cur_raw, int8_t step_dir)
{
    uint32_t clamped = (cur_raw > ASI_KBD_BL_MAX_LEVEL) ? ASI_KBD_BL_MAX_LEVEL : cur_raw;
    uint32_t pct;
    uint32_t next_pct;

    if (step_dir == ASI_KBD_BL_STEP_NONE) {
        return clamped;
    }

    pct = (clamped * 100u + 127u) / ASI_KBD_BL_MAX_LEVEL;
    if (step_dir > 0) {
        next_pct = (pct >= 100u) ? 100u : ((pct / ASI_KBD_BL_STEP_PCT) + 1u) * ASI_KBD_BL_STEP_PCT;
        if (next_pct > 100u) {
            next_pct = 100u;
        }
    } else {
        next_pct = (pct == 0u) ? 0u : (((pct + ASI_KBD_BL_STEP_PCT - 1u) / ASI_KBD_BL_STEP_PCT) - 1u) * ASI_KBD_BL_STEP_PCT;
    }

    return (next_pct * ASI_KBD_BL_MAX_LEVEL + 50u) / 100u;
}

/* ==========================================================================
 * Windows 11 Precision Touchpad (PTP) Certification Blob & Descriptor Template
 * (Distilled from windows-on-m1 verified Windows 11 PTP certification contract)
 * ========================================================================== */

static const uint8_t k_ptp_thqa_cert_blob[256] = {
    0xfcu, 0x28u, 0xfeu, 0x84u, 0x40u, 0xcbu, 0x9au, 0x87u,
    0x0du, 0xbeu, 0x57u, 0x3cu, 0xb6u, 0x70u, 0x09u, 0x88u,
    0x07u, 0x97u, 0x2du, 0x2bu, 0xe3u, 0x38u, 0x34u, 0xb6u,
    0x6cu, 0xedu, 0xb0u, 0xf7u, 0xe5u, 0x9cu, 0xf6u, 0xc2u,
    0x2eu, 0x84u, 0x1bu, 0xe8u, 0xb4u, 0x51u, 0x78u, 0x43u,
    0x1fu, 0x28u, 0x4bu, 0x7cu, 0x2du, 0x53u, 0xafu, 0xfcu,
    0x47u, 0x70u, 0x1bu, 0x59u, 0x6fu, 0x74u, 0x43u, 0xc4u,
    0xf3u, 0x47u, 0x18u, 0x53u, 0x1au, 0xa2u, 0xa1u, 0x71u,
    0xc7u, 0x95u, 0x0eu, 0x31u, 0x55u, 0x21u, 0xd3u, 0xb5u,
    0x1eu, 0xe9u, 0x0cu, 0xbau, 0xecu, 0xb8u, 0x89u, 0x19u,
    0x3eu, 0xb3u, 0xafu, 0x75u, 0x81u, 0x9du, 0x53u, 0xb9u,
    0x41u, 0x57u, 0xf4u, 0x6du, 0x39u, 0x25u, 0x29u, 0x7cu,
    0x87u, 0xd9u, 0xb4u, 0x98u, 0x45u, 0x7du, 0xa7u, 0x26u,
    0x9cu, 0x65u, 0x3bu, 0x85u, 0x68u, 0x89u, 0xd7u, 0x3bu,
    0xbdu, 0xffu, 0x14u, 0x67u, 0xf2u, 0x2bu, 0xf0u, 0x2au,
    0x41u, 0x54u, 0xf0u, 0xfdu, 0x2cu, 0x66u, 0x7cu, 0xf8u,
    0xc0u, 0x8fu, 0x33u, 0x13u, 0x03u, 0xf1u, 0xd3u, 0xc1u,
    0x0bu, 0x89u, 0xd9u, 0x1bu, 0x62u, 0xcdu, 0x51u, 0xb7u,
    0x80u, 0xb8u, 0xafu, 0x3au, 0x10u, 0xc1u, 0x8au, 0x5bu,
    0xe8u, 0x8au, 0x56u, 0xf0u, 0x8cu, 0xaau, 0xfau, 0x35u,
    0xe9u, 0x42u, 0xc4u, 0xd8u, 0x55u, 0xc3u, 0x38u, 0xccu,
    0x2bu, 0x53u, 0x5cu, 0x69u, 0x52u, 0xd5u, 0xc8u, 0x73u,
    0x02u, 0x38u, 0x7cu, 0x73u, 0xb6u, 0x41u, 0xe7u, 0xffu,
    0x05u, 0xd8u, 0x2bu, 0x79u, 0x9au, 0xe2u, 0x34u, 0x60u,
    0x8fu, 0xa3u, 0x32u, 0x1fu, 0x09u, 0x78u, 0x62u, 0xbcu,
    0x80u, 0xe3u, 0x0fu, 0xbdu, 0x65u, 0x20u, 0x08u, 0x13u,
    0xc1u, 0xe2u, 0xeeu, 0x53u, 0x2du, 0x86u, 0x7eu, 0xa7u,
    0x5au, 0xc5u, 0xd3u, 0x7du, 0x98u, 0xbeu, 0x31u, 0x48u,
    0x1fu, 0xfbu, 0xdau, 0xafu, 0xa2u, 0xa8u, 0x6au, 0x89u,
    0xd6u, 0xbfu, 0xf2u, 0xd3u, 0x32u, 0x2au, 0x9au, 0xe4u,
    0xcfu, 0x17u, 0xb7u, 0xb8u, 0xf4u, 0xe1u, 0x33u, 0x08u,
    0x24u, 0x8bu, 0xc4u, 0x43u, 0xa5u, 0xe5u, 0x24u, 0xc2u
};

static const uint8_t k_ptp_descriptor_template[ASI_PTP_DESCRIPTOR_SIZE] = {
    0x05u, 0x0du, 0x09u, 0x05u, 0xa1u, 0x01u, 0x85u, 0x01u, 0x05u, 0x0du, 0x09u, 0x22u,
    0xa1u, 0x02u, 0x15u, 0x00u, 0x25u, 0x01u, 0x09u, 0x47u, 0x09u, 0x42u, 0x95u, 0x02u,
    0x75u, 0x01u, 0x81u, 0x02u, 0x95u, 0x06u, 0x81u, 0x03u, 0x75u, 0x08u, 0x95u, 0x01u,
    0x25u, 0x04u, 0x09u, 0x51u, 0x81u, 0x02u, 0x05u, 0x01u, 0x15u, 0x00u, 0x26u, 0xffu,
    0x0fu, 0x75u, 0x10u, 0x95u, 0x01u, 0x55u, 0x00u, 0x67u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x09u, 0x30u, 0x37u, 0x00u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x81u, 0x02u, 0x09u, 0x31u, 0x55u, 0x00u, 0x67u, 0x00u, 0x00u, 0x00u, 0x00u, 0x37u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u, 0x00u, 0x81u, 0x02u, 0x55u,
    0x00u, 0x65u, 0x00u, 0x35u, 0x00u, 0x45u, 0x00u, 0xc0u, 0x05u, 0x0du, 0x09u, 0x22u,
    0xa1u, 0x02u, 0x15u, 0x00u, 0x25u, 0x01u, 0x09u, 0x47u, 0x09u, 0x42u, 0x95u, 0x02u,
    0x75u, 0x01u, 0x81u, 0x02u, 0x95u, 0x06u, 0x81u, 0x03u, 0x75u, 0x08u, 0x95u, 0x01u,
    0x25u, 0x04u, 0x09u, 0x51u, 0x81u, 0x02u, 0x05u, 0x01u, 0x15u, 0x00u, 0x26u, 0xffu,
    0x0fu, 0x75u, 0x10u, 0x95u, 0x01u, 0x55u, 0x00u, 0x67u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x09u, 0x30u, 0x37u, 0x00u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x81u, 0x02u, 0x09u, 0x31u, 0x55u, 0x00u, 0x67u, 0x00u, 0x00u, 0x00u, 0x00u, 0x37u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u, 0x00u, 0x81u, 0x02u, 0x55u,
    0x00u, 0x65u, 0x00u, 0x35u, 0x00u, 0x45u, 0x00u, 0xc0u, 0x05u, 0x0du, 0x09u, 0x22u,
    0xa1u, 0x02u, 0x15u, 0x00u, 0x25u, 0x01u, 0x09u, 0x47u, 0x09u, 0x42u, 0x95u, 0x02u,
    0x75u, 0x01u, 0x81u, 0x02u, 0x95u, 0x06u, 0x81u, 0x03u, 0x75u, 0x08u, 0x95u, 0x01u,
    0x25u, 0x04u, 0x09u, 0x51u, 0x81u, 0x02u, 0x05u, 0x01u, 0x15u, 0x00u, 0x26u, 0xffu,
    0x0fu, 0x75u, 0x10u, 0x95u, 0x01u, 0x55u, 0x00u, 0x67u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x09u, 0x30u, 0x37u, 0x00u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x81u, 0x02u, 0x09u, 0x31u, 0x55u, 0x00u, 0x67u, 0x00u, 0x00u, 0x00u, 0x00u, 0x37u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u, 0x00u, 0x81u, 0x02u, 0x55u,
    0x00u, 0x65u, 0x00u, 0x35u, 0x00u, 0x45u, 0x00u, 0xc0u, 0x05u, 0x0du, 0x09u, 0x22u,
    0xa1u, 0x02u, 0x15u, 0x00u, 0x25u, 0x01u, 0x09u, 0x47u, 0x09u, 0x42u, 0x95u, 0x02u,
    0x75u, 0x01u, 0x81u, 0x02u, 0x95u, 0x06u, 0x81u, 0x03u, 0x75u, 0x08u, 0x95u, 0x01u,
    0x25u, 0x04u, 0x09u, 0x51u, 0x81u, 0x02u, 0x05u, 0x01u, 0x15u, 0x00u, 0x26u, 0xffu,
    0x0fu, 0x75u, 0x10u, 0x95u, 0x01u, 0x55u, 0x00u, 0x67u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x09u, 0x30u, 0x37u, 0x00u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x81u, 0x02u, 0x09u, 0x31u, 0x55u, 0x00u, 0x67u, 0x00u, 0x00u, 0x00u, 0x00u, 0x37u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u, 0x00u, 0x81u, 0x02u, 0x55u,
    0x00u, 0x65u, 0x00u, 0x35u, 0x00u, 0x45u, 0x00u, 0xc0u, 0x05u, 0x0du, 0x09u, 0x22u,
    0xa1u, 0x02u, 0x15u, 0x00u, 0x25u, 0x01u, 0x09u, 0x47u, 0x09u, 0x42u, 0x95u, 0x02u,
    0x75u, 0x01u, 0x81u, 0x02u, 0x95u, 0x06u, 0x81u, 0x03u, 0x75u, 0x08u, 0x95u, 0x01u,
    0x25u, 0x04u, 0x09u, 0x51u, 0x81u, 0x02u, 0x05u, 0x01u, 0x15u, 0x00u, 0x26u, 0xffu,
    0x0fu, 0x75u, 0x10u, 0x95u, 0x01u, 0x55u, 0x00u, 0x67u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x09u, 0x30u, 0x37u, 0x00u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u, 0x00u,
    0x81u, 0x02u, 0x09u, 0x31u, 0x55u, 0x00u, 0x67u, 0x00u, 0x00u, 0x00u, 0x00u, 0x37u,
    0x00u, 0x00u, 0x00u, 0x00u, 0x47u, 0x00u, 0x00u, 0x00u, 0x00u, 0x81u, 0x02u, 0x55u,
    0x00u, 0x65u, 0x00u, 0x35u, 0x00u, 0x45u, 0x00u, 0xc0u, 0x05u, 0x0du, 0x55u, 0x0cu,
    0x66u, 0x01u, 0x10u, 0x35u, 0x00u, 0x47u, 0xffu, 0xffu, 0x00u, 0x00u, 0x15u, 0x00u,
    0x27u, 0xffu, 0xffu, 0x00u, 0x00u, 0x75u, 0x10u, 0x95u, 0x01u, 0x09u, 0x56u, 0x81u,
    0x02u, 0x55u, 0x00u, 0x65u, 0x00u, 0x35u, 0x00u, 0x45u, 0x00u, 0x09u, 0x54u, 0x25u,
    0x05u, 0x75u, 0x08u, 0x95u, 0x01u, 0x81u, 0x02u, 0x05u, 0x09u, 0x09u, 0x01u, 0x25u,
    0x01u, 0x75u, 0x01u, 0x95u, 0x01u, 0x81u, 0x02u, 0x95u, 0x07u, 0x81u, 0x03u, 0x05u,
    0x0du, 0x85u, 0x02u, 0x09u, 0x55u, 0x09u, 0x59u, 0x75u, 0x04u, 0x95u, 0x02u, 0x25u,
    0x0fu, 0xb1u, 0x02u, 0x06u, 0x00u, 0xffu, 0x85u, 0x03u, 0x09u, 0xc5u, 0x15u, 0x00u,
    0x26u, 0xffu, 0x00u, 0x75u, 0x08u, 0x96u, 0x00u, 0x01u, 0xb1u, 0x02u, 0xc0u, 0x05u,
    0x0du, 0x09u, 0x0eu, 0xa1u, 0x01u, 0x85u, 0x04u, 0x09u, 0x22u, 0xa1u, 0x02u, 0x09u,
    0x52u, 0x15u, 0x00u, 0x25u, 0x0au, 0x75u, 0x08u, 0x95u, 0x01u, 0xb1u, 0x02u, 0xc0u,
    0x09u, 0x22u, 0xa1u, 0x00u, 0x85u, 0x05u, 0x09u, 0x57u, 0x09u, 0x58u, 0x15u, 0x00u,
    0x25u, 0x01u, 0x75u, 0x01u, 0x95u, 0x02u, 0xb1u, 0x02u, 0x95u, 0x06u, 0xb1u, 0x03u,
    0xc0u, 0xc0u
};

static const uint16_t k_ptp_x_pmin_off[5] = {  63u, 159u, 255u, 351u, 447u };
static const uint16_t k_ptp_x_pmax_off[5] = {  68u, 164u, 260u, 356u, 452u };
static const uint16_t k_ptp_x_exp_off[5]  = {  54u, 150u, 246u, 342u, 438u };
static const uint16_t k_ptp_x_unit_off[5] = {  56u, 152u, 248u, 344u, 440u };
static const uint16_t k_ptp_y_pmin_off[5] = {  84u, 180u, 276u, 372u, 468u };
static const uint16_t k_ptp_y_pmax_off[5] = {  89u, 185u, 281u, 377u, 473u };
static const uint16_t k_ptp_y_exp_off[5]  = {  77u, 173u, 269u, 365u, 461u };
static const uint16_t k_ptp_y_unit_off[5] = {  79u, 175u, 271u, 367u, 463u };

/* ==========================================================================
 * Trackpad Dimensions & Axis Contract
 * ========================================================================== */

void asi_trackpad_dims_mac16_5_defaults(asi_trackpad_dims_t *out)
{
    if (!out) {
        return;
    }
    /* MacBook Pro 16" (Mac16,5 / J616c) Force Touch glass trackpad (~160mm x 100mm).
     * Apple Silicon MTP raw X is centered near 0 while raw Y is bottom-origin
     * (~ -200 at bottom edge increasing upward at ~94 counts/mm; verified vs Asahi
     * Linux hid-magicmouse.c J314_TP_MIN_Y=-200 / J314_TP_MAX_Y=7400 for 81mm). */
    out->width_hundredths_mm  = 16000u;
    out->height_hundredths_mm = 10000u;
    out->min_x                = -7200;
    out->max_x                =  7200;
    out->min_y                =  -200;
    out->max_y                =  9200;
    out->valid                = true;
}

void asi_trackpad_dims_j413_defaults(asi_trackpad_dims_t *out)
{
    if (!out) {
        return;
    }
    /* MacBook Air 13.6" M2/M3/M4 (Mac14,2 / J413 / J613) Force Touch trackpad (115mm x 76mm).
     * Realistic full-glass fallback bounds (X: [-6400..+6400], Y: [-200..+7500]) prevent
     * artificial edge clamping before live 0xD9 factory sensor dimensions arrive. */
    out->width_hundredths_mm  = 11500u;
    out->height_hundredths_mm =  7600u;
    out->min_x                = -6400;
    out->max_x                =  6400;
    out->min_y                =  -200;
    out->max_y                =  7500;
    out->valid                = true;
}

void asi_trackpad_dims_from_profile(const asi_input_board_profile_t *profile,
                                    asi_trackpad_dims_t *out)
{
    if (!out) {
        return;
    }
    if (!profile || profile->tp_width_hmm == 0u || profile->tp_height_hmm == 0u ||
        profile->tp_min_x >= profile->tp_max_x || profile->tp_min_y >= profile->tp_max_y) {
        asi_trackpad_dims_mac16_5_defaults(out);
        return;
    }
    out->width_hundredths_mm  = profile->tp_width_hmm;
    out->height_hundredths_mm = profile->tp_height_hmm;
    out->min_x                = profile->tp_min_x;
    out->max_x                = profile->tp_max_x;
    out->min_y                = profile->tp_min_y;
    out->max_y                = profile->tp_max_y;
    out->valid                = true;
}

asi_status_t asi_trackpad_dims_parse_d9(const uint8_t *report, size_t length,
                                        asi_trackpad_dims_t *out)
{
    asi_trackpad_dims_t res;

    if (!out) {
        return ASI_ERR_ARG;
    }
    asi_memzero(out, sizeof(*out));
    if (!report) {
        return ASI_ERR_ARG;
    }
    if (length < 17u) {
        return ASI_ERR_LENGTH;
    }
    if (report[0] != 0xD9u) {
        return ASI_ERR_PROTO;
    }

    asi_memzero(&res, sizeof(res));
    res.width_hundredths_mm  = asi_get_le32(report + 1u);
    res.height_hundredths_mm = asi_get_le32(report + 5u);
    res.min_x                = asi_get_le_i16(report + 9u);
    res.min_y                = asi_get_le_i16(report + 11u);
    res.max_x                = asi_get_le_i16(report + 13u);
    res.max_y                = asi_get_le_i16(report + 15u);

    if (res.width_hundredths_mm == 0u || res.height_hundredths_mm == 0u ||
        res.min_x >= res.max_x || res.min_y >= res.max_y) {
        return ASI_ERR_PROTO;
    }
    res.valid = true;
    *out = res;
    return ASI_OK;
}

static bool hundredths_mm_to_hundredths_inch(uint32_t hmm, int32_t *out)
{
    uint64_t scaled;

    if (!out || hmm == 0u) {
        return false;
    }
    scaled = ((uint64_t)hmm * 5ULL + 63ULL) / 127ULL;
    if (scaled == 0u || scaled > 0x7FFFFFFFULL) {
        return false;
    }
    *out = (int32_t)scaled;
    return true;
}

asi_status_t asi_trackpad_axes_from_dims(const asi_trackpad_dims_t *dims,
                                         asi_trackpad_axes_t *out)
{
    asi_trackpad_axes_t res;

    if (!out) {
        return ASI_ERR_ARG;
    }
    asi_memzero(out, sizeof(*out));
    if (!dims) {
        return ASI_ERR_ARG;
    }
    if (!dims->valid || dims->min_x >= dims->max_x || dims->min_y >= dims->max_y) {
        return ASI_ERR_PROTO;
    }

    asi_memzero(&res, sizeof(res));
    res.x.logical_min = dims->min_x;
    res.x.logical_max = dims->max_x;
    res.y.logical_min = dims->min_y;
    res.y.logical_max = dims->max_y;

    if (!hundredths_mm_to_hundredths_inch(dims->width_hundredths_mm, &res.x.physical_max) ||
        !hundredths_mm_to_hundredths_inch(dims->height_hundredths_mm, &res.y.physical_max)) {
        return ASI_ERR_PROTO;
    }

    /* English Linear (Inches), exponent -2 => hundredths of an inch */
    res.x.unit          = 0x13u;
    res.y.unit          = 0x13u;
    res.x.unit_exponent = -2;
    res.y.unit_exponent = -2;
    res.x.valid         = true;
    res.y.valid         = true;
    res.valid           = true;
    *out = res;
    return ASI_OK;
}

bool asi_ptp_axes_auto_expand(asi_trackpad_axes_t *axes,
                              int32_t raw_x,
                              int32_t raw_y)
{
    bool expanded = false;

    if (!axes || !axes->valid || !axes->x.valid || !axes->y.valid ||
        axes->x.logical_min >= axes->x.logical_max ||
        axes->y.logical_min >= axes->y.logical_max) {
        return false;
    }
    if (raw_x < -ASI_PTP_AUTO_EXPAND_ABS_LIMIT ||
        raw_x >  ASI_PTP_AUTO_EXPAND_ABS_LIMIT ||
        raw_y < -ASI_PTP_AUTO_EXPAND_ABS_LIMIT ||
        raw_y >  ASI_PTP_AUTO_EXPAND_ABS_LIMIT) {
        return false;
    }

    if (raw_x < axes->x.logical_min) {
        axes->x.logical_min = raw_x;
        expanded = true;
    } else if (raw_x > axes->x.logical_max) {
        axes->x.logical_max = raw_x;
        expanded = true;
    }

    if (raw_y < axes->y.logical_min) {
        axes->y.logical_min = raw_y;
        expanded = true;
    } else if (raw_y > axes->y.logical_max) {
        axes->y.logical_max = raw_y;
        expanded = true;
    }

    return expanded;
}

static bool axes_valid(const asi_trackpad_axes_t *axes)
{
    return axes && axes->valid && axes->x.valid && axes->y.valid &&
           axes->x.logical_min < axes->x.logical_max &&
           axes->y.logical_min < axes->y.logical_max &&
           axes->x.physical_min < axes->x.physical_max &&
           axes->y.physical_min < axes->y.physical_max &&
           axes->x.unit == axes->y.unit &&
           axes->x.unit_exponent == axes->y.unit_exponent &&
           axes->x.unit_exponent >= -8 && axes->x.unit_exponent <= 7;
}

asi_status_t asi_ptp_build_descriptor(const asi_trackpad_axes_t *axes,
                                      uint8_t *out_desc, size_t out_cap,
                                      size_t *out_len)
{
    if (!axes || !out_desc || !out_len) {
        return ASI_ERR_ARG;
    }
    *out_len = 0u;
    if (!axes_valid(axes)) {
        return ASI_ERR_PROTO;
    }
    if (out_cap < ASI_PTP_DESCRIPTOR_SIZE) {
        return ASI_ERR_LENGTH;
    }

    asi_memcpy(out_desc, k_ptp_descriptor_template, ASI_PTP_DESCRIPTOR_SIZE);
    for (size_t i = 0u; i < ASI_PTP_MAX_CONTACTS; ++i) {
        out_desc[k_ptp_x_exp_off[i]] = (uint8_t)axes->x.unit_exponent & 0x0Fu;
        out_desc[k_ptp_y_exp_off[i]] = (uint8_t)axes->y.unit_exponent & 0x0Fu;
        asi_put_le32(out_desc + k_ptp_x_unit_off[i], axes->x.unit);
        asi_put_le32(out_desc + k_ptp_y_unit_off[i], axes->y.unit);
        asi_put_le32(out_desc + k_ptp_x_pmin_off[i], (uint32_t)axes->x.physical_min);
        asi_put_le32(out_desc + k_ptp_x_pmax_off[i], (uint32_t)axes->x.physical_max);
        asi_put_le32(out_desc + k_ptp_y_pmin_off[i], (uint32_t)axes->y.physical_min);
        asi_put_le32(out_desc + k_ptp_y_pmax_off[i], (uint32_t)axes->y.physical_max);
    }

    *out_len = ASI_PTP_DESCRIPTOR_SIZE;
    return ASI_OK;
}

/* ==========================================================================
 * Apple Multitouch Frame Decoders (SPI-HID & DockChannel MTP)
 * ========================================================================== */

static void decode_contact_record(const uint8_t *contact, asi_mt_frame_t *out)
{
    uint16_t touch_major = asi_get_le16(contact + ASI_APPLE_MT_TOUCH_MAJOR_OFF);
    if (touch_major == 0u) {
        return;
    }
    if (out->count >= ASI_APPLE_MT_MAX_CONTACTS) {
        return;
    }
    out->contacts[out->count].x           = asi_get_le_i16(contact + 2u);
    out->contacts[out->count].y           = asi_get_le_i16(contact + 4u);
    out->contacts[out->count].touch_major = touch_major;
    out->contacts[out->count].confident   = (touch_major < ASI_PTP_PALM_MAJOR_THRESHOLD);
    out->count++;
}

asi_status_t asi_mt_decode_spi_frame(const uint8_t *report, size_t length,
                                     asi_mt_frame_t *out)
{
    uint8_t wire_count;
    size_t min_len_compact;
    size_t full_len;

    if (!report || !out) {
        return ASI_ERR_ARG;
    }
    asi_memzero(out, sizeof(*out));
    if (length < ASI_APPLE_MT_SPI_HEADER_SIZE - 2u) {
        return ASI_ERR_LENGTH;
    }

    wire_count = report[ASI_APPLE_MT_SPI_COUNT_OFF];
    if (wire_count > ASI_APPLE_MT_MAX_CONTACTS) {
        return ASI_ERR_LENGTH;
    }

    min_len_compact = ASI_APPLE_MT_SPI_HEADER_SIZE - 2u;
    full_len        = ASI_APPLE_MT_SPI_HEADER_SIZE +
                      (size_t)wire_count * ASI_APPLE_MT_CONTACT_STRIDE;
    if (wire_count == 0u) {
        if (length != min_len_compact && length != full_len) {
            return ASI_ERR_LENGTH;
        }
    } else if (length != full_len) {
        return ASI_ERR_LENGTH;
    }
    if (report[1] != report[31] || report[1] > 1u) {
        return ASI_ERR_PROTO;
    }

    out->button = (report[1] != 0u);
    for (uint8_t i = 0u; i < wire_count; ++i) {
        size_t off = ASI_APPLE_MT_SPI_HEADER_SIZE + (size_t)i * ASI_APPLE_MT_CONTACT_STRIDE;
        if (off + ASI_APPLE_MT_CONTACT_STRIDE > length) {
            return ASI_ERR_LENGTH;
        }
        decode_contact_record(report + off, out);
    }
    return ASI_OK;
}

asi_status_t asi_mt_decode_mtp75_frame(const uint8_t *report, size_t length,
                                       asi_mt_frame_t *out)
{
    size_t num_fingers;
    size_t max_fingers;

    if (!report || !out) {
        return ASI_ERR_ARG;
    }
    asi_memzero(out, sizeof(*out));
    if (length < ASI_MTP75_HEADER_SIZE) {
        return ASI_ERR_LENGTH;
    }
    if (report[0] != ASI_MTP75_REPORT_ID) {
        return ASI_ERR_PROTO;
    }

    out->button = (report[23] & 0x01u) != 0u;
    num_fingers = (size_t)report[22];
    max_fingers = (length - ASI_MTP75_HEADER_SIZE) / ASI_MTP75_FINGER_STRIDE;
    if (num_fingers > max_fingers) {
        num_fingers = max_fingers;
    }
    if (num_fingers > ASI_MTP75_MAX_CONTACTS) {
        num_fingers = ASI_MTP75_MAX_CONTACTS;
    }

    for (size_t fi = 0u; fi < num_fingers; ++fi) {
        const uint8_t *f = report + ASI_MTP75_HEADER_SIZE +
                           fi * ASI_MTP75_FINGER_STRIDE;
        uint8_t hover  = f[1];
        uint8_t ctype  = f[2];
        int32_t tmajor = asi_get_le_i16(f + 18u);

        /* Skip lifted or hovering contacts; keep surface palms with confident=false
         * so Windows 11 Precision Touchpad palm rejection suppresses them cleanly. */
        if (tmajor <= 0 || hover < 3u || hover > 5u) {
            continue;
        }
        if (out->count >= ASI_APPLE_MT_MAX_CONTACTS) {
            break;
        }
        out->contacts[out->count].x           = asi_get_le_i16(f + 4u);
        out->contacts[out->count].y           = asi_get_le_i16(f + 6u);
        out->contacts[out->count].touch_major = (uint16_t)tmajor;
        out->contacts[out->count].confident   =
            (tmajor < ASI_MTP75_PALM_MAJOR_THRESHOLD && ctype != 7u);
        out->count++;
    }
    return ASI_OK;
}

asi_status_t asi_mt_decode_mtp_frame(const uint8_t *report, size_t length,
                                     asi_mt_frame_t *out)
{
    uint8_t wire_count;
    size_t expected;

    if (!report || !out) {
        return ASI_ERR_ARG;
    }
    if (length > 0u && report[0] == ASI_MTP75_REPORT_ID) {
        return asi_mt_decode_mtp75_frame(report, length, out);
    }

    asi_memzero(out, sizeof(*out));
    if (length < ASI_APPLE_MT_MTP_HEADER_SIZE) {
        return ASI_ERR_LENGTH;
    }

    wire_count = report[2];
    if (wire_count > ASI_APPLE_MT_MAX_CONTACTS) {
        return ASI_ERR_LENGTH;
    }
    if (report[1] > 1u) {
        return ASI_ERR_PROTO;
    }
    expected = ASI_APPLE_MT_MTP_HEADER_SIZE +
               (size_t)wire_count * ASI_APPLE_MT_CONTACT_STRIDE;
    if (length != expected) {
        return ASI_ERR_LENGTH;
    }

    out->button = (report[1] != 0u);
    for (uint8_t i = 0u; i < wire_count; ++i) {
        size_t off = ASI_APPLE_MT_MTP_HEADER_SIZE + (size_t)i * ASI_APPLE_MT_CONTACT_STRIDE;
        decode_contact_record(report + off, out);
    }
    return ASI_OK;
}

/* ==========================================================================
 * Persistent 5-Finger Contact Tracker (Bounded Hungarian Assignment)
 * ========================================================================== */

typedef int64_t asi_cost_t;
#define ASI_COST_MAX ((asi_cost_t)0x00FFFFFFFFFFFFFFLL)
#define ASI_COST_INF ((asi_cost_t)0x7FFFFFFFFFFFFFFFLL)

static asi_cost_t contact_sq_dist(const asi_mt_slot_t *slot,
                                  const asi_mt_contact_t *c)
{
    int64_t dx = (int64_t)slot->x - (int64_t)c->x;
    int64_t dy = (int64_t)slot->y - (int64_t)c->y;
    uint64_t ax = (dx < 0) ? (uint64_t)(-dx) : (uint64_t)dx;
    uint64_t ay = (dy < 0) ? (uint64_t)(-dy) : (uint64_t)dy;
    uint64_t x2 = ax * ax;
    uint64_t y2 = ay * ay;

    if (x2 > (uint64_t)ASI_COST_MAX || y2 > (uint64_t)ASI_COST_MAX - x2) {
        return ASI_COST_MAX;
    }
    return (asi_cost_t)(x2 + y2);
}

static void hungarian_assign(const asi_mt_tracker_t *tracker,
                             const asi_mt_frame_t *frame,
                             const uint8_t *old_slots, uint8_t old_count,
                             int8_t old_to_new[ASI_APPLE_MT_MAX_CONTACTS],
                             int8_t new_to_old[ASI_APPLE_MT_MAX_CONTACTS])
{
    asi_cost_t cost[ASI_APPLE_MT_MAX_CONTACTS][ASI_APPLE_MT_MAX_CONTACTS];
    asi_cost_t u[ASI_APPLE_MT_MAX_CONTACTS + 1u];
    asi_cost_t v[ASI_APPLE_MT_MAX_CONTACTS + 1u];
    asi_cost_t minv[ASI_APPLE_MT_MAX_CONTACTS + 1u];
    uint8_t p[ASI_APPLE_MT_MAX_CONTACTS + 1u];
    uint8_t way[ASI_APPLE_MT_MAX_CONTACTS + 1u];
    bool used[ASI_APPLE_MT_MAX_CONTACTS + 1u];
    bool rows_are_old = (old_count <= frame->count);
    uint8_t rows = rows_are_old ? old_count : frame->count;
    uint8_t cols = rows_are_old ? frame->count : old_count;

    if (rows == 0u || cols == 0u) {
        return;
    }

    asi_memzero(u, sizeof(u));
    asi_memzero(v, sizeof(v));
    asi_memzero(p, sizeof(p));
    asi_memzero(way, sizeof(way));

    for (uint8_t i = 0u; i < rows; ++i) {
        for (uint8_t j = 0u; j < cols; ++j) {
            uint8_t oi = rows_are_old ? i : j;
            uint8_t ni = rows_are_old ? j : i;
            asi_cost_t d2 = contact_sq_dist(&tracker->slots[old_slots[oi]],
                                            &frame->contacts[ni]);
            /* Cap out-of-gate edges at a uniform unmatched penalty so one
             * far-away re-touch never distorts optimal pairing of nearby fingers. */
            if (d2 > (asi_cost_t)ASI_MT_MAX_ASSOC_SQ_DIST) {
                d2 = (asi_cost_t)(ASI_MT_MAX_ASSOC_SQ_DIST + 1LL);
            }
            cost[i][j] = d2;
        }
    }

    for (uint8_t i = 1u; i <= rows; ++i) {
        uint8_t j0 = 0u;
        p[0] = i;
        for (uint8_t j = 0u; j <= cols; ++j) {
            minv[j] = ASI_COST_INF;
            used[j] = false;
        }
        do {
            uint8_t i0 = p[j0];
            uint8_t j1 = 0u;
            asi_cost_t delta = ASI_COST_INF;

            used[j0] = true;
            for (uint8_t j = 1u; j <= cols; ++j) {
                asi_cost_t cur;
                if (used[j]) {
                    continue;
                }
                cur = cost[i0 - 1u][j - 1u] - u[i0] - v[j];
                if (cur < minv[j]) {
                    minv[j] = cur;
                    way[j] = j0;
                }
                if (minv[j] < delta || (minv[j] == delta && j1 == 0u)) {
                    delta = minv[j];
                    j1 = j;
                }
            }
            for (uint8_t j = 0u; j <= cols; ++j) {
                if (used[j]) {
                    u[p[j]] += delta;
                    v[j] -= delta;
                } else {
                    minv[j] -= delta;
                }
            }
            j0 = j1;
        } while (p[j0] != 0u);

        do {
            uint8_t j1 = way[j0];
            p[j0] = p[j1];
            j0 = j1;
        } while (j0 != 0u);
    }

    for (uint8_t j = 1u; j <= cols; ++j) {
        uint8_t r;
        uint8_t oi;
        uint8_t ni;
        if (p[j] == 0u) {
            continue;
        }
        r  = p[j] - 1u;
        oi = rows_are_old ? r : (uint8_t)(j - 1u);
        ni = rows_are_old ? (uint8_t)(j - 1u) : r;
        if (contact_sq_dist(&tracker->slots[old_slots[oi]],
                            &frame->contacts[ni]) > (asi_cost_t)ASI_MT_MAX_ASSOC_SQ_DIST) {
            /* Distance exceeds single-frame swipe gate: treat old slot as lifted
             * (TipSwitch=0) and new contact as a fresh touch with a new Contact ID. */
            continue;
        }
        old_to_new[oi] = (int8_t)ni;
        new_to_old[ni] = (int8_t)oi;
    }
}

static void ptp_append(asi_ptp_frame_t *out, bool tip, bool confidence,
                       uint8_t id, int32_t x, int32_t y)
{
    if (out->count >= ASI_PTP_MAX_CONTACTS) {
        return;
    }
    asi_ptp_contact_t *c = &out->contacts[out->count++];
    c->tip        = tip;
    c->confidence = confidence;
    c->id         = id;
    c->x          = x;
    c->y          = y;
    if (tip) {
        out->active_count++;
    }
}

static void ptp_sort_by_id(asi_ptp_frame_t *out)
{
    for (uint8_t i = 1u; i < out->count; ++i) {
        asi_ptp_contact_t val = out->contacts[i];
        uint8_t j = i;
        while (j > 0u && out->contacts[j - 1u].id > val.id) {
            out->contacts[j] = out->contacts[j - 1u];
            --j;
        }
        out->contacts[j] = val;
    }
}

void asi_mt_tracker_reset(asi_mt_tracker_t *tracker)
{
    if (tracker) {
        asi_memzero(tracker, sizeof(*tracker));
    }
}

asi_status_t asi_mt_tracker_update(asi_mt_tracker_t *tracker,
                                   const asi_mt_frame_t *frame,
                                   asi_ptp_frame_t *out)
{
    uint8_t old_slots[ASI_APPLE_MT_MAX_CONTACTS];
    int8_t old_to_new[ASI_APPLE_MT_MAX_CONTACTS];
    int8_t new_to_old[ASI_APPLE_MT_MAX_CONTACTS];
    bool id_free[ASI_PTP_MAX_CONTACTS];
    uint8_t old_count = 0u;

    if (!tracker || !frame || !out) {
        return ASI_ERR_ARG;
    }
    asi_memzero(out, sizeof(*out));
    if (frame->count > ASI_APPLE_MT_MAX_CONTACTS) {
        return ASI_ERR_LENGTH;
    }

    out->button = frame->button;
    for (uint8_t i = 0u; i < ASI_APPLE_MT_MAX_CONTACTS; ++i) {
        old_to_new[i] = -1;
        new_to_old[i] = -1;
        if (tracker->slots[i].active) {
            old_slots[old_count++] = i;
        }
    }
    for (uint8_t i = 0u; i < ASI_PTP_MAX_CONTACTS; ++i) {
        id_free[i] = true;
    }
    for (uint8_t i = 0u; i < old_count; ++i) {
        const asi_mt_slot_t *s = &tracker->slots[old_slots[i]];
        if (s->admitted && s->windows_id < ASI_PTP_MAX_CONTACTS) {
            id_free[s->windows_id] = false;
        }
    }

    hungarian_assign(tracker, frame, old_slots, old_count, old_to_new, new_to_old);

    /* Update matched slots or emit tip-up release for departed slots */
    for (uint8_t i = 0u; i < old_count; ++i) {
        asi_mt_slot_t *s = &tracker->slots[old_slots[i]];
        if (old_to_new[i] >= 0) {
            const asi_mt_contact_t *c = &frame->contacts[(uint8_t)old_to_new[i]];
            s->x = c->x;
            s->y = c->y;
            s->confident = c->confident;
            if (s->admitted) {
                ptp_append(out, true, s->confident, s->windows_id, s->x, s->y);
            }
        } else {
            if (s->admitted) {
                ptp_append(out, false, s->confident, s->windows_id, s->x, s->y);
            }
            s->active = false;
            s->admitted = false;
        }
    }

    /* Promote previously suppressed active contacts whenever a Windows PTP Contact ID
     * is free in this frame (fixes 5-finger PTP starvation when a 6th finger waits
     * for one of the 5 admitted contacts to lift, without ever reusing a lifting ID
     * in the same HID report). */
    for (uint8_t k = 0u; k < ASI_APPLE_MT_MAX_CONTACTS; ++k) {
        asi_mt_slot_t *s = &tracker->slots[k];
        if (!s->active || s->admitted) {
            continue;
        }
        for (uint8_t step = 0u; step < ASI_PTP_MAX_CONTACTS; ++step) {
            uint8_t id = (uint8_t)((tracker->next_windows_id + step) % ASI_PTP_MAX_CONTACTS);
            if (id_free[id]) {
                id_free[id] = false;
                s->admitted = true;
                s->windows_id = id;
                tracker->next_windows_id = (uint8_t)((id + 1u) % ASI_PTP_MAX_CONTACTS);
                ptp_append(out, true, s->confident, id, s->x, s->y);
                break;
            }
        }
    }

    /* Admit new contacts up to 5 Windows PTP contact IDs */
    for (uint8_t i = 0u; i < frame->count; ++i) {
        asi_mt_slot_t *s = NULL;
        if (new_to_old[i] >= 0) {
            continue;
        }
        for (uint8_t k = 0u; k < ASI_APPLE_MT_MAX_CONTACTS; ++k) {
            if (!tracker->slots[k].active) {
                s = &tracker->slots[k];
                break;
            }
        }
        if (!s) {
            return ASI_ERR_PROTO;
        }
        s->active    = true;
        s->admitted  = false;
        s->confident = frame->contacts[i].confident;
        s->x         = frame->contacts[i].x;
        s->y         = frame->contacts[i].y;

        for (uint8_t step = 0u; step < ASI_PTP_MAX_CONTACTS; ++step) {
            uint8_t id = (uint8_t)((tracker->next_windows_id + step) % ASI_PTP_MAX_CONTACTS);
            if (id_free[id]) {
                id_free[id] = false;
                s->admitted = true;
                s->windows_id = id;
                tracker->next_windows_id = (uint8_t)((id + 1u) % ASI_PTP_MAX_CONTACTS);
                ptp_append(out, true, s->confident, id, s->x, s->y);
                break;
            }
        }
    }

    for (uint8_t i = 0u; i < ASI_APPLE_MT_MAX_CONTACTS; ++i) {
        if (tracker->slots[i].active && !tracker->slots[i].admitted) {
            out->suppressed_count++;
        }
    }
    ptp_sort_by_id(out);
    return ASI_OK;
}

bool asi_ptp_frame_should_emit(asi_mt_tracker_t *tracker,
                               const asi_ptp_frame_t *frame)
{
    if (!tracker || !frame) {
        return false;
    }
    if (frame->count > 0u) {
        tracker->last_emitted_button = frame->button;
        tracker->have_emitted_frame  = true;
        return true;
    }
    if (!tracker->have_emitted_frame) {
        if (frame->button) {
            tracker->last_emitted_button = true;
            tracker->have_emitted_frame  = true;
            return true;
        }
        return false;
    }
    if (frame->button != tracker->last_emitted_button) {
        tracker->last_emitted_button = frame->button;
        return true;
    }
    /* Suppress redundant ContactCount=0 idle/hover frames once all fingers
     * have already emitted their TipSwitch=0 release and button is unchanged. */
    return false;
}

uint16_t asi_ptp_advance_scan_time(uint16_t raw_scan_time_100us,
                                   uint16_t *last_scan_time_100us,
                                   bool *have_last)
{
    uint16_t out = raw_scan_time_100us;

    if (!last_scan_time_100us || !have_last) {
        return out;
    }
    if (!*have_last) {
        *last_scan_time_100us = out;
        *have_last = true;
        return out;
    }

    /* If two FIFO packets are drained in < 100 us (same QPC 100us bucket) or
     * if raw_scan_time trails by a tiny wrap-safe margin, step +1 tick (100 us)
     * so Windows Precision Touchpad ballistics never observes dt == 0. */
    uint16_t delta = (uint16_t)(out - *last_scan_time_100us);
    if (delta == 0u || delta > 60000u) {
        out = (uint16_t)(*last_scan_time_100us + 1u);
    }
    *last_scan_time_100us = out;
    return out;
}

/* ==========================================================================
 * Windows Precision Touchpad (PTP) Report Encoding & Feature State Machine
 * ========================================================================== */

static uint16_t normalize_and_clamp_axis(int32_t value, int32_t minimum,
                                         int32_t maximum)
{
    int64_t clamped = (int64_t)value;
    uint64_t delta;
    uint64_t range;

    if (clamped < (int64_t)minimum) {
        clamped = (int64_t)minimum;
    }
    if (clamped > (int64_t)maximum) {
        clamped = (int64_t)maximum;
    }
    delta = (uint64_t)(clamped - (int64_t)minimum);
    range = (uint64_t)((int64_t)maximum - (int64_t)minimum);
    return (uint16_t)((delta * (uint64_t)ASI_PTP_LOGICAL_MAX + range / 2ULL) / range);
}

void asi_ptp_feature_init(asi_ptp_feature_state_t *state)
{
    if (!state) {
        return;
    }
    asi_memzero(state, sizeof(*state));
    state->input_mode      = ASI_PTP_INPUT_MODE_MOUSE;
    state->surface_enabled = true;
    state->button_enabled  = true;
}

asi_status_t asi_ptp_encode_neutral(uint16_t scan_time_100us,
                                    uint8_t *report, size_t capacity,
                                    size_t *out_len)
{
    if (!report || !out_len) {
        return ASI_ERR_ARG;
    }
    *out_len = 0u;
    if (capacity < ASI_PTP_INPUT_REPORT_SIZE) {
        return ASI_ERR_LENGTH;
    }
    asi_memzero(report, ASI_PTP_INPUT_REPORT_SIZE);
    report[0] = (uint8_t)ASI_PTP_REPORT_INPUT;
    asi_put_le16(report + 31u, scan_time_100us);
    *out_len = ASI_PTP_INPUT_REPORT_SIZE;
    return ASI_OK;
}

asi_status_t asi_ptp_encode_input(const asi_trackpad_axes_t *axes,
                                  const asi_ptp_frame_t *frame,
                                  uint16_t scan_time_100us,
                                  const asi_ptp_feature_state_t *features,
                                  uint8_t *report, size_t capacity,
                                  size_t *out_len)
{
    uint8_t emitted = 0u;

    if (!axes || !frame || !features || !report || !out_len) {
        return ASI_ERR_ARG;
    }
    *out_len = 0u;
    if (frame->count > ASI_PTP_MAX_CONTACTS) {
        return ASI_ERR_LENGTH;
    }
    if (!axes_valid(axes)) {
        return ASI_ERR_PROTO;
    }
    if (features->input_mode != ASI_PTP_INPUT_MODE_PTP ||
        features->mode_change_pending) {
        return ASI_OK;
    }
    if (capacity < ASI_PTP_INPUT_REPORT_SIZE) {
        return ASI_ERR_LENGTH;
    }

    asi_memzero(report, ASI_PTP_INPUT_REPORT_SIZE);
    report[0] = (uint8_t)ASI_PTP_REPORT_INPUT;

    if (features->surface_enabled) {
        for (uint8_t i = 0u; i < frame->count; ++i) {
            const asi_ptp_contact_t *src = &frame->contacts[i];
            uint8_t *dst = report + 1u + (size_t)emitted * 6u;
            uint16_t x;
            uint16_t y;

            if (src->id >= ASI_PTP_MAX_CONTACTS) {
                return ASI_ERR_PROTO;
            }
            x = normalize_and_clamp_axis(src->x, axes->x.logical_min, axes->x.logical_max);
            y = normalize_and_clamp_axis(src->y, axes->y.logical_min, axes->y.logical_max);

            /* Bit 0: Confidence (0x47), Bit 1: Tip Switch (0x42) */
            dst[0] = (uint8_t)((src->confidence ? 1u : 0u) | (src->tip ? 2u : 0u));
            dst[1] = src->id;
            asi_put_le16(dst + 2u, x);
            /* Apple Y increases upward; Windows PTP Y increases downward */
            asi_put_le16(dst + 4u, (uint16_t)(ASI_PTP_LOGICAL_MAX - y));
            emitted++;
        }
    }

    asi_put_le16(report + 31u, scan_time_100us);
    report[33] = emitted;
    report[34] = (features->button_enabled && frame->button) ? 1u : 0u;
    *out_len = ASI_PTP_INPUT_REPORT_SIZE;
    return ASI_OK;
}

asi_status_t asi_ptp_get_feature(const asi_ptp_feature_state_t *state,
                                 uint8_t report_id,
                                 uint8_t *buffer, size_t capacity,
                                 size_t *out_len)
{
    size_t required;

    if (!state || !buffer || !out_len) {
        return ASI_ERR_ARG;
    }
    *out_len = 0u;

    switch (report_id) {
    case ASI_PTP_REPORT_CAPABILITIES:
        required = ASI_PTP_CAPABILITIES_SIZE;
        break;
    case ASI_PTP_REPORT_CERTIFICATION:
        required = ASI_PTP_CERTIFICATION_SIZE;
        break;
    case ASI_PTP_REPORT_INPUT_MODE:
        required = ASI_PTP_INPUT_MODE_SIZE;
        break;
    case ASI_PTP_REPORT_SELECTIVE:
        required = ASI_PTP_SELECTIVE_SIZE;
        break;
    default:
        return ASI_ERR_PROTO;
    }

    if (capacity < required) {
        return ASI_ERR_LENGTH;
    }

    asi_memzero(buffer, required);
    buffer[0] = report_id;
    if (report_id == ASI_PTP_REPORT_CAPABILITIES) {
        /* Low nibble: max contacts (5), High nibble: button type (0 = clickpad) */
        buffer[1] = ASI_PTP_MAX_CONTACTS;
    } else if (report_id == ASI_PTP_REPORT_CERTIFICATION) {
        asi_memcpy(buffer + 1u, k_ptp_thqa_cert_blob, sizeof(k_ptp_thqa_cert_blob));
    } else if (report_id == ASI_PTP_REPORT_INPUT_MODE) {
        buffer[1] = state->mode_change_pending ? state->pending_input_mode : state->input_mode;
    } else {
        buffer[1] = (uint8_t)((state->surface_enabled ? 1u : 0u) |
                              (state->button_enabled ? 2u : 0u));
    }

    *out_len = required;
    return ASI_OK;
}

asi_status_t asi_ptp_set_feature(asi_ptp_feature_state_t *state,
                                 uint8_t report_id,
                                 const uint8_t *buffer, size_t length,
                                 bool contacts_active,
                                 bool *out_neutral_required)
{
    if (!state || !buffer || !out_neutral_required) {
        return ASI_ERR_ARG;
    }
    *out_neutral_required = false;

    if (length != 2u) {
        return ASI_ERR_LENGTH;
    }
    if (buffer[0] != report_id) {
        return ASI_ERR_PROTO;
    }

    if (report_id == ASI_PTP_REPORT_INPUT_MODE) {
        uint8_t req = (buffer[1] == ASI_PTP_INPUT_MODE_PTP)
                          ? ASI_PTP_INPUT_MODE_PTP
                          : ASI_PTP_INPUT_MODE_MOUSE;

        if (state->mode_change_pending && state->pending_input_mode == req) {
            return ASI_OK;
        }
        if (!state->mode_change_pending && state->input_mode == req) {
            return ASI_OK;
        }
        if (contacts_active) {
            state->pending_input_mode  = req;
            state->mode_change_pending = true;
            state->neutral_pending     = true;
            *out_neutral_required      = true;
        } else {
            state->input_mode          = req;
            state->pending_input_mode  = req;
            state->mode_change_pending = false;
            state->neutral_pending     = false;
        }
        return ASI_OK;
    }

    if (report_id == ASI_PTP_REPORT_SELECTIVE) {
        if ((buffer[1] & 0xFCu) != 0u) {
            return ASI_ERR_PROTO;
        }
        state->surface_enabled = (buffer[1] & 1u) != 0u;
        state->button_enabled  = (buffer[1] & 2u) != 0u;
        return ASI_OK;
    }

    return ASI_ERR_PROTO;
}

bool asi_ptp_feature_take_neutral(asi_ptp_feature_state_t *state)
{
    bool pending;

    if (!state) {
        return false;
    }
    pending = state->neutral_pending;
    state->neutral_pending = false;
    return pending;
}

bool asi_ptp_feature_contacts_update(asi_ptp_feature_state_t *state,
                                     bool contacts_active)
{
    if (!state) {
        return false;
    }
    if (state->mode_change_pending) {
        if (contacts_active) {
            return false;
        }
        state->input_mode          = state->pending_input_mode;
        state->mode_change_pending = false;
        state->neutral_pending     = false;
    }
    return state->input_mode == ASI_PTP_INPUT_MODE_PTP;
}

/* ==========================================================================
 * Real Apple MTP_REPORT_ID=0x75 Trackpad Gesture & Ballistics Engine
 *
 * Wire layout (verified live on MacBook Air M2 J413 / T8112):
 *   - 38-byte tp_header: [0]=0x75, [22]=num_fingers, [23]=buttons (bit 0 = click)
 *   - N * 30-byte tp_finger:
 *       +1=hover_state (valid touch: 3..5), +2=contact_type (7 = palm),
 *       +4=abs_x (s16 LE), +6=abs_y (s16 LE, increases upward),
 *       +18=touch_major (s16 LE, <=0 lifted, >=2200 palm)
 * ========================================================================== */

static int32_t asi_clamp_i8(int32_t v)
{
    if (v > 127) {
        return 127;
    }
    if (v < -127) {
        return -127;
    }
    return v;
}

static int32_t asi_abs_i32(int32_t v)
{
    if (v == (-2147483647 - 1)) {
        return 2147483647;
    }
    return (v < 0) ? -v : v;
}

static bool asi_mtp75_tap_release_expired(const asi_mtp75_state_t *state,
                                          uint64_t now_ms)
{
    /* Modular elapsed check handles both UINT64_MAX wraparound and backward clock glitches */
    uint64_t start_ms = state->tap_release_deadline_ms - (uint64_t)ASI_MTP75_TAP_RELEASE_MS;
    return (uint64_t)(now_ms - start_ms) >= (uint64_t)ASI_MTP75_TAP_RELEASE_MS;
}

static void asi_mtp75_fill_report(uint8_t dst[ASI_MTP75_MOUSE_REPORT_SIZE],
                                  uint8_t buttons,
                                  int32_t dx, int32_t dy,
                                  int32_t wheel_v, int32_t wheel_h)
{
    dst[0] = ASI_MTP75_MOUSE_REPORT_ID;
    dst[1] = buttons;
    dst[2] = (uint8_t)(int8_t)asi_clamp_i8(dx);
    dst[3] = (uint8_t)(int8_t)asi_clamp_i8(dy);
    dst[4] = (uint8_t)(int8_t)asi_clamp_i8(wheel_v);
    dst[5] = (uint8_t)(int8_t)asi_clamp_i8(wheel_h);
    dst[6] = 0u;
    dst[7] = 0u;
}

/* Smooth piecewise-linear pointer gain in 1/256 px per raw sensor unit */
static int32_t asi_mtp75_pointer_gain_q8(int32_t adx, int32_t ady)
{
    int32_t mag = (adx > ady) ? (adx + (ady >> 1)) : (ady + (adx >> 1));

    if (mag <= 12) {
        return 24;
    }
    if (mag <= 60) {
        return 24 + ((mag - 12) * 24) / 48;
    }
    if (mag <= 220) {
        return 48 + ((mag - 60) * 48) / 160;
    }
    return 96;
}

void asi_mtp75_init(asi_mtp75_state_t *state)
{
    if (!state) {
        return;
    }
    asi_memzero(state, sizeof(*state));
    state->natural_scroll       = true;
    state->tap_to_click_enabled = true;
    state->corner_right_click   = false;
    state->min_x                = -6400;
    state->max_x                =  6400;
    state->min_y                =  -200;
    state->max_y                =  7500;
}

void asi_mtp75_set_bounds(asi_mtp75_state_t *state,
                          int32_t min_x, int32_t max_x,
                          int32_t min_y, int32_t max_y)
{
    if (!state || max_x <= min_x || max_y <= min_y) {
        return;
    }
    state->min_x = min_x;
    state->max_x = max_x;
    state->min_y = min_y;
    state->max_y = max_y;
}

asi_status_t asi_mtp75_process(asi_mtp75_state_t *state,
                               const uint8_t *report, size_t length,
                               uint64_t now_ms,
                               asi_mtp75_output_t *out)
{
    size_t num_fingers;
    bool raw_click;
    bool saw_palm = false;
    size_t max_fingers;
    uint32_t active_cnt = 0u;
    int32_t first_x = 0;
    int32_t first_y = 0;
    int32_t sum_x = 0;
    int32_t sum_y = 0;
    int16_t cur_x = 0;
    int16_t cur_y = 0;
    uint8_t buttons;
    int32_t dx = 0;
    int32_t dy = 0;
    int32_t wheel_v = 0;
    int32_t wheel_h = 0;
    int32_t step_travel = 0;

    if (!state || !report || !out) {
        return ASI_ERR_ARG;
    }
    asi_memzero(out, sizeof(*out));
    if (length < ASI_MTP75_HEADER_SIZE) {
        return ASI_ERR_LENGTH;
    }
    if (report[0] != ASI_MTP75_REPORT_ID) {
        return ASI_ERR_PROTO;
    }

    num_fingers = (size_t)report[22];
    raw_click   = (report[23] & 0x01u) != 0u;
    max_fingers = (length - ASI_MTP75_HEADER_SIZE) / ASI_MTP75_FINGER_STRIDE;
    if (num_fingers > max_fingers) {
        num_fingers = max_fingers;
    }
    if (num_fingers > ASI_MTP75_MAX_CONTACTS) {
        num_fingers = ASI_MTP75_MAX_CONTACTS;
    }

    /* Filter out lifted, hovering, and palm contacts */
    for (size_t fi = 0u; fi < num_fingers; ++fi) {
        const uint8_t *f = report + ASI_MTP75_HEADER_SIZE +
                           fi * ASI_MTP75_FINGER_STRIDE;
        uint8_t hover  = f[1];
        uint8_t ctype  = f[2];
        int32_t tmajor = asi_get_le_i16(f + 18u);
        int32_t fx;
        int32_t fy;

        if (tmajor > 0 && (tmajor >= ASI_MTP75_PALM_MAJOR_THRESHOLD || ctype == 7u)) {
            saw_palm = true;
            continue;
        }
        if (tmajor <= 0 || hover < 3u || hover > 5u) {
            continue;
        }
        fx = asi_get_le_i16(f + 4u);
        fy = asi_get_le_i16(f + 6u);
        if (active_cnt == 0u) {
            first_x = fx;
            first_y = fy;
        }
        sum_x += fx;
        sum_y += fy;
        active_cnt++;
    }

    if (active_cnt == 1u) {
        cur_x = (int16_t)first_x;
        cur_y = (int16_t)first_y;
    } else if (active_cnt >= 2u) {
        cur_x = (int16_t)(sum_x / (int32_t)active_cnt);
        cur_y = (int16_t)(sum_y / (int32_t)active_cnt);
    }

    /* Flush any pending tap release immediately on deadline, new touch, or click */
    if (state->tap_release_pending &&
        (asi_mtp75_tap_release_expired(state, now_ms) || active_cnt > 0u || raw_click)) {
        state->tap_release_pending = false;
        if (state->prev_buttons != 0u && out->count < ASI_MTP75_MAX_OUT_REPORTS) {
            asi_mtp75_fill_report(out->reports[out->count++], 0u, 0, 0, 0, 0);
            state->prev_buttons = 0u;
        }
    }

    /* Physical click latching: 1F -> Left, 2F -> Right, 3F+ -> Middle */
    if (raw_click && !state->prev_raw_click) {
        int32_t span_x = state->max_x - state->min_x;
        int32_t span_y = state->max_y - state->min_y;
        int32_t right_x_thresh = (span_x > 0)
                                     ? (state->min_x + (int32_t)(((int64_t)span_x * 5LL) / 8LL))
                                     : 1800;
        int32_t bottom_y_thresh = (span_y > 0)
                                      ? (state->min_y + (span_y / 4))
                                      : -1500;
        if (active_cnt >= 3u) {
            state->latched_click_btn = ASI_MTP75_BTN_MIDDLE;
        } else if (active_cnt == 2u) {
            state->latched_click_btn = ASI_MTP75_BTN_RIGHT;
        } else if (state->corner_right_click && active_cnt == 1u &&
                   (int32_t)cur_x > right_x_thresh &&
                   (int32_t)cur_y < bottom_y_thresh) {
            state->latched_click_btn = ASI_MTP75_BTN_RIGHT;
        } else {
            state->latched_click_btn = ASI_MTP75_BTN_LEFT;
        }
        state->tap_cancelled = true;
    } else if (!raw_click && state->prev_raw_click) {
        state->latched_click_btn = 0u;
        state->tap_cancelled = true;
    }
    state->prev_raw_click = raw_click;

    buttons = state->tap_release_pending ? state->prev_buttons : state->latched_click_btn;

    /* Pointer ballistics (1F or click-drag) & smooth 2-finger V/H scroll */
    if (active_cnt > 0u) {
        if (state->have_prev && (uint32_t)state->prev_active_cnt == active_cnt) {
            int32_t raw_dx    = (int32_t)cur_x - (int32_t)state->prev_x;
            int32_t raw_dy_up = (int32_t)cur_y - (int32_t)state->prev_y;
            int32_t adx       = asi_abs_i32(raw_dx);
            int32_t ady       = asi_abs_i32(raw_dy_up);

            if (adx <= ASI_MTP75_MAX_RAW_JUMP && ady <= ASI_MTP75_MAX_RAW_JUMP) {
                step_travel = adx + ady;

                if (active_cnt == 1u ||
                    (raw_click && state->latched_click_btn == ASI_MTP75_BTN_LEFT &&
                     active_cnt == 2u)) {
                    int32_t gain   = asi_mtp75_pointer_gain_q8(adx, ady);
                    int32_t acc_x  = state->rem_x + raw_dx * gain;
                    int32_t acc_y  = state->rem_y + (-raw_dy_up) * gain;
                    int32_t step_x = acc_x / 256;
                    int32_t step_y = acc_y / 256;

                    state->rem_x = acc_x - step_x * 256;
                    state->rem_y = acc_y - step_y * 256;
                    dx = asi_clamp_i8(step_x);
                    dy = asi_clamp_i8(step_y);
                } else if (active_cnt == 2u && !raw_click) {
                    int32_t sv  = state->natural_scroll ? -raw_dy_up : raw_dy_up;
                    int32_t sh  = state->natural_scroll ? -raw_dx : raw_dx;
                    int32_t asv = asi_abs_i32(sv);
                    int32_t ash = asi_abs_i32(sh);
                    int32_t acc_sv;
                    int32_t acc_sh;

                    /* Suppress tiny orthogonal drift during predominantly axial scroll */
                    if (asv > 4 * ash) {
                        sh = 0;
                    } else if (ash > 4 * asv) {
                        sv = 0;
                    }

                    acc_sv  = state->scroll_rem_y + sv;
                    acc_sh  = state->scroll_rem_x + sh;
                    wheel_v = acc_sv / ASI_MTP75_SCROLL_V_DIV;
                    wheel_h = acc_sh / ASI_MTP75_SCROLL_H_DIV;
                    state->scroll_rem_y = acc_sv - wheel_v * ASI_MTP75_SCROLL_V_DIV;
                    state->scroll_rem_x = acc_sh - wheel_h * ASI_MTP75_SCROLL_H_DIV;
                    wheel_v = asi_clamp_i8(wheel_v);
                    wheel_h = asi_clamp_i8(wheel_h);
                }
            } else {
                /* Absurd raw jump (> 3000): discard residual and cancel any tap */
                state->rem_x        = 0;
                state->rem_y        = 0;
                state->scroll_rem_x = 0;
                state->scroll_rem_y = 0;
                state->tap_cancelled = true;
            }
        } else {
            /* Finger count changed: re-anchor cleanly so cursor never jumps */
            state->rem_x        = 0;
            state->rem_y        = 0;
            state->scroll_rem_x = 0;
            state->scroll_rem_y = 0;
        }
        state->prev_x          = cur_x;
        state->prev_y          = cur_y;
        state->have_prev       = true;
        state->prev_active_cnt = (uint8_t)((active_cnt > 255u) ? 255u : active_cnt);
    } else {
        state->have_prev       = false;
        state->prev_active_cnt = 0u;
        state->rem_x           = 0;
        state->rem_y           = 0;
        state->scroll_rem_x    = 0;
        state->scroll_rem_y    = 0;
    }

    /* Debounced tap-to-click state machine (1F -> Left, 2F -> Right) */
    if (state->tap_to_click_enabled) {
        if (saw_palm) {
            /* A contact expanding into a palm MUST cancel any in-progress tap
             * so palm rejection never produces a false click. */
            state->tap_cancelled = true;
        }
        if (active_cnt > 0u) {
            if (!state->tap_tracking) {
                state->tap_tracking    = true;
                state->tap_cancelled   = raw_click || saw_palm;
                state->tap_max_fingers = (uint8_t)((active_cnt > 255u) ? 255u : active_cnt);
                state->tap_start_ms    = now_ms;
                state->tap_travel      = 0;
            } else {
                uint64_t tap_elapsed = (uint64_t)(now_ms - state->tap_start_ms);
                if (active_cnt > (uint32_t)state->tap_max_fingers) {
                    state->tap_max_fingers = (uint8_t)((active_cnt > 255u) ? 255u : active_cnt);
                }
                if (step_travel > 0 && state->tap_travel < 1000000) {
                    state->tap_travel += step_travel;
                }
                if (raw_click || saw_palm ||
                    state->tap_travel >= ASI_MTP75_TAP_MAX_MOVE ||
                    tap_elapsed >= (uint64_t)ASI_MTP75_TAP_MAX_DURATION_MS) {
                    state->tap_cancelled = true;
                }
            }
        } else if (state->tap_tracking) {
            uint64_t tap_elapsed = (uint64_t)(now_ms - state->tap_start_ms);
            bool within_time = tap_elapsed < (uint64_t)ASI_MTP75_TAP_MAX_DURATION_MS;
            if (!state->tap_cancelled && !raw_click && !saw_palm && within_time &&
                state->tap_travel < ASI_MTP75_TAP_MAX_MOVE) {
                if (state->tap_max_fingers == 1u) {
                    buttons |= ASI_MTP75_BTN_LEFT;
                    state->tap_release_pending     = true;
                    state->tap_release_deadline_ms = now_ms + (uint64_t)ASI_MTP75_TAP_RELEASE_MS;
                } else if (state->tap_max_fingers == 2u) {
                    buttons |= ASI_MTP75_BTN_RIGHT;
                    state->tap_release_pending     = true;
                    state->tap_release_deadline_ms = now_ms + (uint64_t)ASI_MTP75_TAP_RELEASE_MS;
                }
            }
            state->tap_tracking    = false;
            state->tap_cancelled   = false;
            state->tap_max_fingers = 0u;
            state->tap_travel      = 0;
        }
    }

    if ((dx != 0 || dy != 0 || wheel_v != 0 || wheel_h != 0 ||
         buttons != state->prev_buttons) &&
        out->count < ASI_MTP75_MAX_OUT_REPORTS) {
        asi_mtp75_fill_report(out->reports[out->count++],
                              buttons, dx, dy, wheel_v, wheel_h);
        state->prev_buttons = buttons;
    }

    return ASI_OK;
}

bool asi_mtp75_tick(asi_mtp75_state_t *state,
                    uint64_t now_ms,
                    uint8_t out_report[ASI_MTP75_MOUSE_REPORT_SIZE])
{
    if (!state || !out_report) {
        return false;
    }
    if (!state->tap_release_pending || !asi_mtp75_tap_release_expired(state, now_ms)) {
        return false;
    }

    state->tap_release_pending = false;
    if (state->prev_buttons == state->latched_click_btn) {
        return false;
    }

    asi_mtp75_fill_report(out_report, state->latched_click_btn, 0, 0, 0, 0);
    state->prev_buttons = state->latched_click_btn;
    return true;
}

/* ==========================================================================
 * Native Windows 11 HID Sensor Collection (ALS 0x10 + Hinge Angle 0x11)
 * Strictly freestanding integer arithmetic (0 libc, 0 FPU)
 * ========================================================================== */

static bool asi_sensor_reporting_enabled(uint8_t reporting_state)
{
    return (reporting_state == ASI_SENSOR_REPORTING_ALL_EVENTS ||
            reporting_state == ASI_SENSOR_REPORTING_THRESHOLD ||
            reporting_state == ASI_SENSOR_REPORTING_ALL_EVENTS_WAKE ||
            reporting_state == ASI_SENSOR_REPORTING_THRESHOLD_WAKE);
}

void asi_sensor_init(asi_sensor_state_t *st)
{
    if (!st) {
        return;
    }
    asi_memzero(st, sizeof(*st));

    st->als_reporting_state      = ASI_SENSOR_REPORTING_ALL_EVENTS;
    st->als_power_state          = ASI_SENSOR_POWER_D0_FULL;
    st->als_sensor_state         = ASI_SENSOR_STATE_NOT_AVAILABLE;
    st->als_report_interval_ms   = ASI_SENSOR_DEFAULT_INTERVAL_MS;
    st->als_change_sens_rel_pct  = ASI_SENSOR_ALS_DEFAULT_SENS_PCT;
    st->als_last_lux             = 0u;
    st->als_have_sample          = false;

    st->hinge_reporting_state    = ASI_SENSOR_REPORTING_ALL_EVENTS;
    st->hinge_power_state        = ASI_SENSOR_POWER_D0_FULL;
    st->hinge_sensor_state       = ASI_SENSOR_STATE_NOT_AVAILABLE;
    st->hinge_report_interval_ms = ASI_SENSOR_DEFAULT_INTERVAL_MS;
    st->hinge_change_sens_ddeg   = ASI_SENSOR_HINGE_DEFAULT_SENS_DDEG;
    st->hinge_last_ddeg          = 0u;
    st->hinge_have_sample        = false;
}

asi_status_t asi_sensor_get_feature(const asi_sensor_state_t *st,
                                    uint8_t report_id,
                                    uint8_t *buf, size_t len,
                                    size_t *out_len)
{
    if (!st || !buf || !out_len) {
        return ASI_ERR_ARG;
    }
    *out_len = 0u;

    if (report_id != ASI_SENSOR_ALS_REPORT_ID &&
        report_id != ASI_SENSOR_HINGE_REPORT_ID) {
        return ASI_ERR_PROTO;
    }
    if (len < ASI_SENSOR_FEATURE_REPORT_SIZE) {
        return ASI_ERR_LENGTH;
    }

    asi_memzero(buf, ASI_SENSOR_FEATURE_REPORT_SIZE);
    buf[0] = report_id;
    buf[1] = ASI_SENSOR_CONN_PC_INTEGRATED;

    if (report_id == ASI_SENSOR_ALS_REPORT_ID) {
        buf[2] = st->als_reporting_state;
        buf[3] = st->als_power_state;
        buf[4] = st->als_sensor_state;
        asi_put_le32(buf + 5u, st->als_report_interval_ms);
        asi_put_le16(buf + 9u, st->als_change_sens_rel_pct);
    } else {
        buf[2] = st->hinge_reporting_state;
        buf[3] = st->hinge_power_state;
        buf[4] = st->hinge_sensor_state;
        asi_put_le32(buf + 5u, st->hinge_report_interval_ms);
        asi_put_le16(buf + 9u, st->hinge_change_sens_ddeg);
    }
    asi_put_le32(buf + 11u, ASI_SENSOR_MIN_REPORT_INTERVAL_MS);

    *out_len = ASI_SENSOR_FEATURE_REPORT_SIZE;
    return ASI_OK;
}

asi_status_t asi_sensor_set_feature(asi_sensor_state_t *st,
                                    uint8_t report_id,
                                    const uint8_t *buf, size_t len)
{
    uint8_t rep_state;
    uint8_t pwr_state;
    uint32_t interval_ms;
    uint16_t sens;

    if (!st || !buf) {
        return ASI_ERR_ARG;
    }
    if (report_id != ASI_SENSOR_ALS_REPORT_ID &&
        report_id != ASI_SENSOR_HINGE_REPORT_ID) {
        return ASI_ERR_PROTO;
    }
    if (len < ASI_SENSOR_FEATURE_REPORT_SIZE) {
        return ASI_ERR_LENGTH;
    }
    if (buf[0] != report_id) {
        return ASI_ERR_PROTO;
    }

    rep_state   = buf[2];
    pwr_state   = buf[3];
    interval_ms = asi_get_le32(buf + 5u);
    sens        = asi_get_le16(buf + 9u);

    if (interval_ms == 0u) {
        interval_ms = ASI_SENSOR_DEFAULT_INTERVAL_MS;
    } else if (interval_ms < ASI_SENSOR_MIN_REPORT_INTERVAL_MS) {
        interval_ms = ASI_SENSOR_MIN_REPORT_INTERVAL_MS;
    }

    if (report_id == ASI_SENSOR_ALS_REPORT_ID) {
        if (rep_state >= ASI_SENSOR_REPORTING_NO_EVENTS &&
            rep_state <= ASI_SENSOR_REPORTING_THRESHOLD_WAKE) {
            st->als_reporting_state = rep_state;
        }
        if (pwr_state >= ASI_SENSOR_POWER_UNDEFINED &&
            pwr_state <= ASI_SENSOR_POWER_D4_OFF) {
            st->als_power_state = pwr_state;
        }
        st->als_report_interval_ms = interval_ms;
        st->als_change_sens_rel_pct = (sens > ASI_SENSOR_ALS_MAX_SENS_PCT)
                                          ? ASI_SENSOR_ALS_MAX_SENS_PCT
                                          : sens;
    } else {
        if (rep_state >= ASI_SENSOR_REPORTING_NO_EVENTS &&
            rep_state <= ASI_SENSOR_REPORTING_THRESHOLD_WAKE) {
            st->hinge_reporting_state = rep_state;
        }
        if (pwr_state >= ASI_SENSOR_POWER_UNDEFINED &&
            pwr_state <= ASI_SENSOR_POWER_D4_OFF) {
            st->hinge_power_state = pwr_state;
        }
        st->hinge_report_interval_ms = interval_ms;
        st->hinge_change_sens_ddeg = (sens > ASI_SENSOR_HINGE_MAX_DDEG)
                                         ? ASI_SENSOR_HINGE_MAX_DDEG
                                         : sens;
    }

    return ASI_OK;
}

asi_status_t asi_sensor_build_als_input(asi_sensor_state_t *st,
                                        uint32_t raw_lux,
                                        uint8_t event_type,
                                        uint8_t out_report[ASI_SENSOR_ALS_INPUT_REPORT_SIZE],
                                        size_t *out_len)
{
    uint8_t ev = (event_type >= ASI_SENSOR_EVENT_UNKNOWN &&
                  event_type <= ASI_SENSOR_EVENT_CHANGE_SENSITIVITY)
                     ? event_type
                     : ASI_SENSOR_EVENT_DATA_UPDATED;

    if (!st || !out_report) {
        return ASI_ERR_ARG;
    }

    asi_memzero(out_report, ASI_SENSOR_ALS_INPUT_REPORT_SIZE);
    out_report[0] = ASI_SENSOR_ALS_REPORT_ID;
    out_report[2] = ev;

    if (raw_lux == ASI_SENSOR_VALUE_INVALID) {
        st->als_sensor_state = ASI_SENSOR_STATE_NOT_AVAILABLE;
        out_report[1] = ASI_SENSOR_STATE_NOT_AVAILABLE;
        asi_put_le32(out_report + 3u, 0u);
    } else {
        uint32_t lux = (raw_lux > ASI_SENSOR_ALS_MAX_LUX)
                           ? ASI_SENSOR_ALS_MAX_LUX
                           : raw_lux;
        st->als_sensor_state = ASI_SENSOR_STATE_READY;
        st->als_last_lux     = lux;
        st->als_have_sample  = true;
        out_report[1] = ASI_SENSOR_STATE_READY;
        asi_put_le32(out_report + 3u, lux);
    }

    if (out_len) {
        *out_len = ASI_SENSOR_ALS_INPUT_REPORT_SIZE;
    }
    return ASI_OK;
}

asi_status_t asi_sensor_build_hinge_input(asi_sensor_state_t *st,
                                          uint32_t raw_ddeg,
                                          uint8_t event_type,
                                          uint8_t out_report[ASI_SENSOR_HINGE_INPUT_REPORT_SIZE],
                                          size_t *out_len)
{
    uint8_t ev = (event_type >= ASI_SENSOR_EVENT_UNKNOWN &&
                  event_type <= ASI_SENSOR_EVENT_CHANGE_SENSITIVITY)
                     ? event_type
                     : ASI_SENSOR_EVENT_DATA_UPDATED;

    if (!st || !out_report) {
        return ASI_ERR_ARG;
    }

    asi_memzero(out_report, ASI_SENSOR_HINGE_INPUT_REPORT_SIZE);
    out_report[0] = ASI_SENSOR_HINGE_REPORT_ID;
    out_report[2] = ev;

    if (raw_ddeg == ASI_SENSOR_VALUE_INVALID) {
        st->hinge_sensor_state = ASI_SENSOR_STATE_NOT_AVAILABLE;
        out_report[1] = ASI_SENSOR_STATE_NOT_AVAILABLE;
        asi_put_le16(out_report + 3u, 0u);
    } else {
        uint16_t ddeg = (raw_ddeg > ASI_SENSOR_HINGE_MAX_DDEG)
                            ? (uint16_t)ASI_SENSOR_HINGE_MAX_DDEG
                            : (uint16_t)raw_ddeg;
        st->hinge_sensor_state = ASI_SENSOR_STATE_READY;
        st->hinge_last_ddeg    = ddeg;
        st->hinge_have_sample  = true;
        out_report[1] = ASI_SENSOR_STATE_READY;
        asi_put_le16(out_report + 3u, ddeg);
    }

    if (out_len) {
        *out_len = ASI_SENSOR_HINGE_INPUT_REPORT_SIZE;
    }
    return ASI_OK;
}

bool asi_sensor_should_report_als(const asi_sensor_state_t *st,
                                  uint32_t raw_lux)
{
    uint32_t lux;
    uint32_t diff;

    if (!st) {
        return false;
    }
    if (!asi_sensor_reporting_enabled(st->als_reporting_state) ||
        st->als_power_state != ASI_SENSOR_POWER_D0_FULL) {
        return false;
    }

    if (raw_lux == ASI_SENSOR_VALUE_INVALID) {
        return (st->als_sensor_state == ASI_SENSOR_STATE_READY);
    }

    lux = (raw_lux > ASI_SENSOR_ALS_MAX_LUX) ? ASI_SENSOR_ALS_MAX_LUX : raw_lux;
    if (!st->als_have_sample || st->als_sensor_state != ASI_SENSOR_STATE_READY) {
        return true;
    }

    diff = (lux >= st->als_last_lux) ? (lux - st->als_last_lux) : (st->als_last_lux - lux);
    if (diff == 0u) {
        return false;
    }
    if (st->als_change_sens_rel_pct == 0u || st->als_last_lux == 0u) {
        return true;
    }

    /* diff / last_lux >= sens_rel_pct / 10000  (exact 64-bit integer math) */
    return ((uint64_t)diff * 10000ULL) >=
           ((uint64_t)st->als_last_lux * (uint64_t)st->als_change_sens_rel_pct);
}

bool asi_sensor_should_report_hinge(const asi_sensor_state_t *st,
                                    uint32_t raw_ddeg)
{
    uint16_t ddeg;
    uint32_t diff;

    if (!st) {
        return false;
    }
    if (!asi_sensor_reporting_enabled(st->hinge_reporting_state) ||
        st->hinge_power_state != ASI_SENSOR_POWER_D0_FULL) {
        return false;
    }

    if (raw_ddeg == ASI_SENSOR_VALUE_INVALID) {
        return (st->hinge_sensor_state == ASI_SENSOR_STATE_READY);
    }

    ddeg = (raw_ddeg > ASI_SENSOR_HINGE_MAX_DDEG)
               ? (uint16_t)ASI_SENSOR_HINGE_MAX_DDEG
               : (uint16_t)raw_ddeg;
    if (!st->hinge_have_sample || st->hinge_sensor_state != ASI_SENSOR_STATE_READY) {
        return true;
    }

    diff = (ddeg >= st->hinge_last_ddeg)
               ? (uint32_t)(ddeg - st->hinge_last_ddeg)
               : (uint32_t)(st->hinge_last_ddeg - ddeg);
    if (st->hinge_change_sens_ddeg == 0u) {
        return diff > 0u;
    }
    return diff >= (uint32_t)st->hinge_change_sens_ddeg;
}

size_t asi_sensor_input_report_max_size(uint32_t sensor_mask)
{
    uint32_t m = sensor_mask & ASI_SENSOR_MASK_ALL;
    if ((m & ASI_SENSOR_MASK_ALS) != 0u) {
        return ASI_SENSOR_ALS_INPUT_REPORT_SIZE;
    }
    if ((m & ASI_SENSOR_MASK_HINGE) != 0u) {
        return ASI_SENSOR_HINGE_INPUT_REPORT_SIZE;
    }
    return 0u;
}

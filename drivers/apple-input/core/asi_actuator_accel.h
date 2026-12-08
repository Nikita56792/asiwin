/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Actuator (Force Touch / Taptic Engine), Motion Sensors
 * (Accelerometer / Gyrometer), Native SPU/SMC Telemetry Arbitration, and
 * Safe IOCTL Contract.
 *
 * Strictly freestanding C11 (zero libc, zero FPU/float/double, zero bare _Static_assert).
 */

#ifndef ASI_ACTUATOR_ACCEL_H_
#define ASI_ACTUATOR_ACCEL_H_

#include "asi_input_transport.h"
#include "asi_dockchannel_mtp.h"
#include "asi_hid_ptp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ASI_STATIC_ASSERT(name, cond) \
    typedef char asi_static_assert_##name[(cond) ? 1 : -1]

/* ==========================================================================
 * DockChannel MTP Sub-Device Interface Indices (verified on Mac16,5 IODT)
 * ========================================================================== */
#define ASI_REAL_DCHID_IF_STM                 3u
#define ASI_REAL_DCHID_IF_ACTUATOR            4u
#define ASI_REAL_DCHID_IF_ACCEL               5u

/* ==========================================================================
 * Force Touch / Taptic Engine Actuator (ASI_SUBDEV_ACTUATOR / iface 4)
 * ========================================================================== */
#define ASI_ACTUATOR_REPORT_ID_INPUT          0x3Fu /* 16-byte status/force feedback */
#define ASI_ACTUATOR_REPORT_ID_OUTPUT         0x53u /* 64-byte MTP actuator command */
#define ASI_ACTUATOR_REPORT_ID_FEATURE        0x54u /* 6-byte haptic config feature */

#define ASI_ACTUATOR_MTP_OUTPUT_SIZE          64u
#define ASI_ACTUATOR_MTP_INPUT_SIZE           16u
#define ASI_ACTUATOR_HID_OUTPUT_SIZE          7u    /* ID(1)+wave(2)+intensity(1)+repeat(1)+dur(2) */
#define ASI_ACTUATOR_HID_FEATURE_SIZE         6u    /* ID(1)+gain(1)+auto(1)+thresh(2)+flags(1) */

/* 8B outer hdr + 8B sub hdr + 64B report + 4B LE32 ones'-complement checksum = 84B */
#define ASI_REAL_DCHID_ACTUATOR_PKT_SIZE      84u

#define ASI_ACTUATOR_CMD_STOP                 0x00u
#define ASI_ACTUATOR_CMD_TRIGGER              0x01u
#define ASI_ACTUATOR_CMD_SET_GAIN             0x02u

#define ASI_ACTUATOR_WAVE_NONE                0x00u
#define ASI_ACTUATOR_WAVE_CLICK               0x01u
#define ASI_ACTUATOR_WAVE_DETENT              0x02u
#define ASI_ACTUATOR_WAVE_STRONG_CLICK        0x03u
#define ASI_ACTUATOR_WAVE_DEEP_PRESS          0x04u
#define ASI_ACTUATOR_WAVE_TICK                0x05u

/* Standard HID Simple Haptics Waveform IDs (Usage Page 0x0E) */
#define ASI_HAPTIC_HID_WAVE_NONE              0x1001u
#define ASI_HAPTIC_HID_WAVE_STOP              0x1002u
#define ASI_HAPTIC_HID_WAVE_CLICK             0x1003u
#define ASI_HAPTIC_HID_WAVE_BUZZ              0x1004u
#define ASI_HAPTIC_HID_WAVE_RUMBLE            0x1005u
#define ASI_HAPTIC_HID_WAVE_PRESS             0x1006u
#define ASI_HAPTIC_HID_WAVE_RELEASE           0x1007u

#define ASI_ACTUATOR_FLAG_AUTO_FEEDBACK       (1u << 0)
#define ASI_ACTUATOR_FLAG_DEEP_DETENT         (1u << 1)
#define ASI_ACTUATOR_FLAG_RELEASE_TICK        (1u << 2)

#define ASI_ACTUATOR_DEFAULT_PRESS_THRESH     120u
#define ASI_ACTUATOR_DEFAULT_RELEASE_THRESH   80u
#define ASI_ACTUATOR_DEFAULT_DEEP_THRESH      350u
#define ASI_ACTUATOR_MAX_DURATION_MS          5000u
#define ASI_ACTUATOR_DEFAULT_COOLDOWN_MS      12u

typedef struct {
    uint8_t  cmd;
    uint8_t  waveform;
    uint8_t  intensity_pct;      /* 0..100 */
    uint8_t  repeat_count;       /* 1..16 (0 => 1 for trigger) */
    uint16_t duration_ms;        /* 0..5000 */
    uint16_t pressure_thresh;    /* 0..4095 */
    uint8_t  flags;
} asi_actuator_cmd_t;

typedef struct {
    bool     enabled;
    bool     auto_feedback;
    bool     deep_detent_enabled;
    bool     release_tick_enabled;
    uint8_t  gain_pct;               /* 0..100 (default 100) */
    uint8_t  default_waveform;       /* ASI_ACTUATOR_WAVE_CLICK */
    uint16_t press_threshold;        /* Click engage force threshold */
    uint16_t release_threshold;      /* Hysteresis release threshold */
    uint16_t deep_threshold;         /* Force Touch deep-press threshold */
    bool     click_engaged;
    bool     deep_engaged;
    bool     prev_button;
    uint16_t last_pressure;
    uint8_t  last_waveform;
    uint8_t  last_intensity_pct;
    uint64_t last_trigger_ms;
    uint32_t trigger_count;
    uint32_t ack_count;
    uint32_t rx_status_count;
    uint32_t err_count;
    uint32_t last_retcode;
    uint8_t  last_fw_state;
} asi_actuator_state_t;

/* ==========================================================================
 * Accelerometer 3D & Gyrometer 3D HID Motion Collection (ASI_SUBDEV_ACCEL)
 * ========================================================================== */
#define ASI_MOTION_ACCEL_REPORT_ID            0x12u
#define ASI_MOTION_GYRO_REPORT_ID             0x13u
#define ASI_MOTION_FEATURE_REPORT_SIZE        15u
#define ASI_MOTION_ACCEL_INPUT_REPORT_SIZE    15u   /* ID(1)+State(1)+Event(1)+X(4)+Y(4)+Z(4) */
#define ASI_MOTION_GYRO_INPUT_REPORT_SIZE     15u   /* ID(1)+State(1)+Event(1)+X(4)+Y(4)+Z(4) */

#define ASI_MOTION_MASK_NONE                  0u
#define ASI_MOTION_MASK_ACCEL                 (1u << 0)
#define ASI_MOTION_MASK_GYRO                  (1u << 1)
#define ASI_MOTION_MASK_ALL                   (ASI_MOTION_MASK_ACCEL | ASI_MOTION_MASK_GYRO)

#define ASI_MOTION_MIN_REPORT_INTERVAL_MS     10u
#define ASI_MOTION_DEFAULT_INTERVAL_MS        100u
#define ASI_MOTION_ACCEL_DEFAULT_SENS_MG      25u      /* 25 milli-G (0.025 G) */
#define ASI_MOTION_ACCEL_MAX_SENS_MG          10000u   /* 10.000 G */
#define ASI_MOTION_ACCEL_MAX_MG               32000    /* +/- 32.000 G */
#define ASI_MOTION_GYRO_DEFAULT_SENS_MDPS     500u     /* 500 milli-dps (0.500 deg/s) */
#define ASI_MOTION_GYRO_MAX_SENS_MDPS         50000u   /* 50.000 deg/s */
#define ASI_MOTION_GYRO_MAX_MDPS              2000000  /* +/- 2000.000 deg/s */

/* Apple DockChannel tp-accel wire formats */
#define ASI_ACCEL_MTP_C0_REPORT_ID            0xC0u
#define ASI_ACCEL_MTP_C0_MIN_SIZE             28u
#define ASI_ACCEL_MTP_C0_FULL_SIZE            108u
#define ASI_ACCEL_RAW12_SIZE                  12u
#define ASI_ACCEL_MILLI24_MAGIC               0x4D4F544E30303031ULL /* unused; 4-byte ID+3+24 */
#define ASI_ACCEL_MILLI24_REPORT_ID           0xC1u
#define ASI_ACCEL_MILLI24_SIZE                28u /* [0]=0xC1, [1]=flags, [2..3]=rsv, [4..27]=6xi32 */

/* Default fixed-point integer scaling factors (ZERO FPU):
 *   - Accel +/- 8G 16-bit (4096 LSB/G): 1000 / 4096 = 125 / 512 milli-G per LSB
 *   - Gyro  +/- 2000 dps 16-bit (16.384 LSB/dps): 1000 * 2000 / 32768 = 62500 / 1024 mdps/LSB */
#define ASI_ACCEL_DEFAULT_SCALE_NUM           125
#define ASI_ACCEL_DEFAULT_SCALE_DEN           512
#define ASI_GYRO_DEFAULT_SCALE_NUM            62500
#define ASI_GYRO_DEFAULT_SCALE_DEN            1024

typedef struct {
    int32_t  accel_mg[3];       /* X, Y, Z in milli-G (1000 = 1.000 G) */
    int32_t  gyro_mdps[3];      /* X, Y, Z in milli-deg/sec (1000 = 1.000 deg/s) */
    uint64_t timestamp_us;
    bool     accel_valid;
    bool     gyro_valid;
} asi_motion_sample_t;

typedef struct {
    /* Fixed-point integer scaling parameters */
    int32_t  accel_scale_num;
    int32_t  accel_scale_den;
    int32_t  gyro_scale_num;
    int32_t  gyro_scale_den;

    /* Accelerometer 3D (Report ID 0x12) */
    uint8_t  accel_reporting_state;
    uint8_t  accel_power_state;
    uint8_t  accel_sensor_state;
    uint32_t accel_report_interval_ms;
    uint16_t accel_change_sens_mg;
    int32_t  accel_last_mg[3];
    bool     accel_have_sample;

    /* Gyrometer 3D (Report ID 0x13) */
    uint8_t  gyro_reporting_state;
    uint8_t  gyro_power_state;
    uint8_t  gyro_sensor_state;
    uint32_t gyro_report_interval_ms;
    uint16_t gyro_change_sens_mdps;
    int32_t  gyro_last_mdps[3];
    bool     gyro_have_sample;

    /* Diagnostics */
    uint32_t packets_decoded;
    uint32_t decode_errors;
} asi_motion_state_t;

/* ==========================================================================
 * Native SPU / SMC ALS & Lid Telemetry Arbitration
 * ========================================================================== */
typedef enum {
    ASI_SENSOR_SRC_NONE       = 0u,
    ASI_SENSOR_SRC_EL2_SHIM   = 1u,
    ASI_SENSOR_SRC_SMC_NATIVE = 2u,
    ASI_SENSOR_SRC_SPU_NATIVE = 3u
} asi_sensor_source_t;

#define ASI_STM_SPU_REPORT_ALS_ID             0xD0u
#define ASI_STM_SPU_REPORT_LID_ID             0xD1u

typedef struct {
    bool     prefer_native;
    bool     spu_als_valid;
    uint32_t spu_als_lux;
    bool     spu_lid_valid;
    bool     spu_lid_closed;
    bool     smc_als_valid;
    uint32_t smc_als_lux;
    bool     smc_lid_valid;
    bool     smc_lid_closed;
    uint32_t el2_als_lux;
    uint32_t el2_lid_raw;
    uint32_t el2_hinge_ddeg;
} asi_sensor_arb_input_t;

typedef struct {
    uint32_t            als_lux;       /* ASI_SENSOR_VALUE_INVALID if unavailable */
    asi_sensor_source_t als_source;
    bool                lid_valid;
    bool                lid_closed;
    asi_sensor_source_t lid_source;
    uint32_t            hinge_ddeg;    /* ASI_SENSOR_VALUE_INVALID if unavailable */
} asi_sensor_arb_result_t;

/* ==========================================================================
 * Safe KMDF Device IOCTL Interface (\\.\AppleInput)
 * ========================================================================== */
#if defined(_WIN32) && !defined(CTL_CODE) && !defined(ASI_KERNEL_MODE)
#if defined(__has_include)
#if __has_include(<winioctl.h>)
#include <winioctl.h>
#endif
#endif
#endif

#ifndef FILE_DEVICE_APPLE_INPUT
#define FILE_DEVICE_APPLE_INPUT               0x8010u
#endif
#ifndef METHOD_BUFFERED
#define METHOD_BUFFERED                       0u
#endif
#ifndef FILE_READ_ACCESS
#define FILE_READ_ACCESS                      0x0001u
#endif
#ifndef FILE_WRITE_ACCESS
#define FILE_WRITE_ACCESS                     0x0002u
#endif
#ifndef FILE_ANY_ACCESS
#define FILE_ANY_ACCESS                       0u
#endif
#ifndef CTL_CODE
#define CTL_CODE(DeviceType, Function, Method, Access) \
    ((((uint32_t)(DeviceType)) << 16) | (((uint32_t)(Access)) << 14) | \
     (((uint32_t)(Function)) << 2) | ((uint32_t)(Method)))
#endif

#define APPLE_INPUT_DEVICE_PATH_W             L"\\\\.\\AppleInput"
#define APPLE_INPUT_DOS_DEVICE_NAME           L"\\DosDevices\\AppleInput"

#define IOCTL_APPLE_INPUT_TRIGGER_HAPTIC \
    CTL_CODE(FILE_DEVICE_APPLE_INPUT, 0x801u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_APPLE_INPUT_GET_ACTUATOR_STATUS \
    CTL_CODE(FILE_DEVICE_APPLE_INPUT, 0x802u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_INPUT_SET_ACTUATOR_CONFIG \
    CTL_CODE(FILE_DEVICE_APPLE_INPUT, 0x803u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_APPLE_INPUT_GET_MOTION_DATA \
    CTL_CODE(FILE_DEVICE_APPLE_INPUT, 0x804u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_INPUT_GET_SENSOR_TELEMETRY \
    CTL_CODE(FILE_DEVICE_APPLE_INPUT, 0x805u, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct {
    uint32_t version;           /* 1 */
    uint8_t  waveform;          /* ASI_ACTUATOR_WAVE_* */
    uint8_t  intensity_pct;     /* 0..100 */
    uint8_t  repeat_count;      /* 1..16 */
    uint8_t  flags;
    uint16_t duration_ms;       /* 0..5000 */
    uint16_t reserved;
} apple_input_haptic_req_t;

typedef struct {
    uint32_t version;           /* 1 */
    uint8_t  enabled;
    uint8_t  auto_feedback;
    uint8_t  deep_detent_enabled;
    uint8_t  release_tick_enabled;
    uint8_t  gain_pct;          /* 0..100 */
    uint8_t  default_waveform;
    uint16_t press_threshold;
    uint16_t release_threshold;
    uint16_t deep_threshold;
} apple_input_actuator_cfg_t;

typedef struct {
    uint32_t version;           /* 1 */
    uint8_t  enabled;
    uint8_t  auto_feedback;
    uint8_t  gain_pct;
    uint8_t  last_waveform;
    uint16_t last_pressure;
    uint16_t press_threshold;
    uint32_t trigger_count;
    uint32_t ack_count;
    uint32_t err_count;
    uint32_t last_retcode;
} apple_input_actuator_status_t;

typedef struct {
    uint32_t version;           /* 1 */
    uint8_t  accel_valid;
    uint8_t  gyro_valid;
    uint16_t reserved;
    int32_t  accel_mg[3];
    int32_t  gyro_mdps[3];
    uint32_t packets_decoded;
    uint32_t decode_errors;
} apple_input_motion_data_t;

typedef struct {
    uint32_t version;           /* 1 */
    uint32_t als_lux;           /* ASI_SENSOR_VALUE_INVALID if unavailable */
    uint32_t als_source;        /* asi_sensor_source_t */
    uint8_t  lid_valid;
    uint8_t  lid_closed;
    uint8_t  lid_source;        /* asi_sensor_source_t */
    uint8_t  prefer_native;
    uint32_t hinge_ddeg;        /* ASI_SENSOR_VALUE_INVALID if unavailable */
    uint32_t active_sensor_mask;
    uint32_t smc_poll_ok_count;
    uint32_t smc_poll_err_count;
} apple_input_sensor_telem_t;

ASI_STATIC_ASSERT(haptic_req_sz, sizeof(apple_input_haptic_req_t) == 12u);
ASI_STATIC_ASSERT(actuator_cfg_sz, sizeof(apple_input_actuator_cfg_t) == 16u);
ASI_STATIC_ASSERT(actuator_status_sz, sizeof(apple_input_actuator_status_t) == 28u);
ASI_STATIC_ASSERT(motion_data_sz, sizeof(apple_input_motion_data_t) == 40u);
ASI_STATIC_ASSERT(sensor_telem_sz, sizeof(apple_input_sensor_telem_t) == 32u);

/* ==========================================================================
 * Actuator API
 * ========================================================================== */
const uint8_t *asi_hid_actuator_get_descriptor(size_t *out_len);

void asi_actuator_init(asi_actuator_state_t *st);

asi_status_t asi_actuator_set_config(asi_actuator_state_t *st,
                                     const apple_input_actuator_cfg_t *cfg);

void asi_actuator_get_status(const asi_actuator_state_t *st,
                             apple_input_actuator_status_t *out);

asi_status_t asi_actuator_encode_mtp_report(
    const asi_actuator_cmd_t *cmd,
    uint8_t gain_pct,
    uint8_t out_report[ASI_ACTUATOR_MTP_OUTPUT_SIZE]);

asi_status_t asi_dchid_build_real_actuator_packet_ex(
    uint8_t iface_id,
    uint8_t seq,
    const uint8_t report[ASI_ACTUATOR_MTP_OUTPUT_SIZE],
    uint8_t out_pkt[ASI_REAL_DCHID_ACTUATOR_PKT_SIZE]);

bool asi_dchid_is_real_actuator_ack(const asi_real_dchid_pkt_t *pkt,
                                    uint8_t actuator_iface);

asi_status_t asi_actuator_parse_hid_output(const asi_actuator_state_t *st,
                                           uint8_t report_id,
                                           const uint8_t *buf, size_t len,
                                           asi_actuator_cmd_t *out_cmd);

asi_status_t asi_actuator_get_feature(const asi_actuator_state_t *st,
                                      uint8_t report_id,
                                      uint8_t *buf, size_t len,
                                      size_t *out_len);

asi_status_t asi_actuator_set_feature(asi_actuator_state_t *st,
                                      uint8_t report_id,
                                      const uint8_t *buf, size_t len);

asi_status_t asi_actuator_build_input_report(
    const asi_actuator_state_t *st,
    uint8_t out_report[ASI_ACTUATOR_MTP_INPUT_SIZE],
    size_t *out_len);

asi_status_t asi_actuator_parse_rx_status(asi_actuator_state_t *st,
                                          const uint8_t *payload,
                                          size_t len);

bool asi_actuator_eval_pressure(asi_actuator_state_t *st,
                                uint16_t max_pressure,
                                bool button_pressed,
                                uint64_t now_ms,
                                asi_actuator_cmd_t *out_cmd);

/* ==========================================================================
 * Accelerometer / Gyroscope HID Motion API (Zero FPU)
 * ========================================================================== */
const uint8_t *asi_hid_motion_get_descriptor(uint32_t motion_mask, size_t *out_len);
size_t asi_motion_input_report_max_size(uint32_t motion_mask);

void asi_motion_init(asi_motion_state_t *st);

asi_status_t asi_motion_get_feature(const asi_motion_state_t *st,
                                    uint8_t report_id,
                                    uint8_t *buf, size_t len,
                                    size_t *out_len);

asi_status_t asi_motion_set_feature(asi_motion_state_t *st,
                                    uint8_t report_id,
                                    const uint8_t *buf, size_t len);

int32_t asi_motion_scale_fixed(int32_t raw_val,
                               int32_t scale_num,
                               int32_t scale_den,
                               int32_t min_val,
                               int32_t max_val);

asi_status_t asi_motion_decode_accel_sample(asi_motion_state_t *st,
                                            const uint8_t *payload,
                                            size_t len,
                                            asi_motion_sample_t *out_sample);

bool asi_motion_should_report_accel(const asi_motion_state_t *st,
                                    const int32_t accel_mg[3]);

bool asi_motion_should_report_gyro(const asi_motion_state_t *st,
                                   const int32_t gyro_mdps[3]);

asi_status_t asi_motion_build_accel_input(
    asi_motion_state_t *st,
    const int32_t accel_mg[3],
    bool valid,
    uint8_t event_type,
    uint8_t out_report[ASI_MOTION_ACCEL_INPUT_REPORT_SIZE],
    size_t *out_len);

asi_status_t asi_motion_build_gyro_input(
    asi_motion_state_t *st,
    const int32_t gyro_mdps[3],
    bool valid,
    uint8_t event_type,
    uint8_t out_report[ASI_MOTION_GYRO_INPUT_REPORT_SIZE],
    size_t *out_len);

/* ==========================================================================
 * Native SPU/SMC ALS & Lid Telemetry Arbitration API
 * ========================================================================== */
asi_status_t asi_sensor_decode_stm_als_lid(const uint8_t *payload,
                                           size_t len,
                                           bool *out_is_als,
                                           uint32_t *out_als_lux,
                                           bool *out_is_lid,
                                           bool *out_lid_closed);

void asi_sensor_arbitrate_telemetry(const asi_sensor_arb_input_t *in,
                                    asi_sensor_arb_result_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ASI_ACTUATOR_ACCEL_H_ */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Actuator (Force Touch / Taptic Engine), Motion Sensors
 * (Accelerometer / Gyrometer), Native SPU/SMC Telemetry Arbitration, and
 * Safe IOCTL Contract.
 *
 * Strictly freestanding C11 (zero libc, zero FPU/float/double, zero bare _Static_assert).
 */

#include "asi_actuator_accel.h"

/* ==========================================================================
 * Freestanding Integer Helpers (Zero FPU, Zero libc)
 * ========================================================================== */

static inline int32_t asi_rd_le_i32(const uint8_t *b)
{
    uint32_t u = asi_get_le32(b);
    return (int32_t)u;
}

static inline uint64_t asi_rd_le64(const uint8_t *b)
{
    return (uint64_t)asi_get_le32(b) | ((uint64_t)asi_get_le32(b + 4u) << 32);
}

static inline int32_t asi_clamp_i32(int64_t val, int32_t min_val, int32_t max_val)
{
    if (val < (int64_t)min_val) {
        return min_val;
    }
    if (val > (int64_t)max_val) {
        return max_val;
    }
    return (int32_t)val;
}

static inline uint32_t asi_abs_diff_i32(int32_t a, int32_t b)
{
    int64_t d = (int64_t)a - (int64_t)b;
    return (uint32_t)((d < 0) ? -d : d);
}

static bool asi_motion_reporting_enabled(uint8_t reporting_state)
{
    return (reporting_state == ASI_SENSOR_REPORTING_ALL_EVENTS ||
            reporting_state == ASI_SENSOR_REPORTING_THRESHOLD ||
            reporting_state == ASI_SENSOR_REPORTING_ALL_EVENTS_WAKE ||
            reporting_state == ASI_SENSOR_REPORTING_THRESHOLD_WAKE);
}

/* ==========================================================================
 * Actuator HID Report Descriptor (Simple Haptics Controller, UP 0x0E)
 * ========================================================================== */

static const uint8_t k_apple_actuator_desc[] = {
    0x05u, 0x0Eu,        /* Usage Page (Haptics) */
    0x09u, 0x01u,        /* Usage (Simple Haptics Controller) */
    0xA1u, 0x01u,        /* Collection (Application) */

    /* Input Report 0x3F (16 bytes: ID(1) + 15 bytes status/force telemetry) */
    0x85u, ASI_ACTUATOR_REPORT_ID_INPUT,
    0x06u, 0x00u, 0xFFu, /*   Usage Page (Vendor Defined 0xFF00) */
    0x09u, 0x01u,        /*   Usage (0x01) */
    0x15u, 0x00u,        /*   Logical Minimum (0) */
    0x26u, 0xFFu, 0x00u, /*   Logical Maximum (255) */
    0x75u, 0x08u,        /*   Report Size (8) */
    0x95u, 0x0Fu,        /*   Report Count (15) */
    0x81u, 0x02u,        /*   Input (Data, Var, Abs) */

    /* Output Report 0x53 (7 bytes: ID(1) + wave(2) + intensity(1) + repeat(1) + dur(2)) */
    0x85u, ASI_ACTUATOR_REPORT_ID_OUTPUT,
    0x05u, 0x0Eu,        /*   Usage Page (Haptics) */
    0x09u, 0x21u,        /*   Usage (Manual Trigger) */
    0x15u, 0x00u,        /*   Logical Minimum (0) */
    0x27u, 0xFFu, 0xFFu, 0x00u, 0x00u, /* Logical Maximum (65535) */
    0x75u, 0x10u,        /*   Report Size (16) */
    0x95u, 0x01u,        /*   Report Count (1) */
    0x91u, 0x02u,        /*   Output (Data, Var, Abs) - Waveform ID */
    0x09u, 0x23u,        /*   Usage (Intensity) */
    0x15u, 0x00u,        /*   Logical Minimum (0) */
    0x25u, 0x64u,        /*   Logical Maximum (100) */
    0x75u, 0x08u,        /*   Report Size (8) */
    0x95u, 0x01u,        /*   Report Count (1) */
    0x91u, 0x02u,        /*   Output (Data, Var, Abs) - Intensity % */
    0x09u, 0x24u,        /*   Usage (Repeat Count) */
    0x15u, 0x00u,        /*   Logical Minimum (0) */
    0x25u, 0x10u,        /*   Logical Maximum (16) */
    0x75u, 0x08u,        /*   Report Size (8) */
    0x95u, 0x01u,        /*   Report Count (1) */
    0x91u, 0x02u,        /*   Output (Data, Var, Abs) - Repeat Count */
    0x09u, 0x25u,        /*   Usage (Retrigger Period / Duration ms) */
    0x15u, 0x00u,        /*   Logical Minimum (0) */
    0x26u, 0x88u, 0x13u, /*   Logical Maximum (5000) */
    0x75u, 0x10u,        /*   Report Size (16) */
    0x95u, 0x01u,        /*   Report Count (1) */
    0x91u, 0x02u,        /*   Output (Data, Var, Abs) - Duration ms */

    /* Feature Report 0x54 (6 bytes: ID(1) + gain(1) + auto(1) + thresh(2) + flags(1)) */
    0x85u, ASI_ACTUATOR_REPORT_ID_FEATURE,
    0x06u, 0x00u, 0xFFu, /*   Usage Page (Vendor Defined 0xFF00) */
    0x09u, 0x54u,        /*   Usage (0x54) */
    0x15u, 0x00u,        /*   Logical Minimum (0) */
    0x26u, 0xFFu, 0x00u, /*   Logical Maximum (255) */
    0x75u, 0x08u,        /*   Report Size (8) */
    0x95u, 0x05u,        /*   Report Count (5) */
    0xB1u, 0x02u,        /*   Feature (Data, Var, Abs) */

    0xC0u                /* End Collection */
};

const uint8_t *asi_hid_actuator_get_descriptor(size_t *out_len)
{
    if (out_len) {
        *out_len = sizeof(k_apple_actuator_desc);
    }
    return k_apple_actuator_desc;
}

/* ==========================================================================
 * Actuator Core State, Codec & Pressure Hysteresis
 * ========================================================================== */

void asi_actuator_init(asi_actuator_state_t *st)
{
    if (!st) {
        return;
    }
    asi_memzero(st, sizeof(*st));
    st->enabled              = true;
    st->auto_feedback        = false;
    st->deep_detent_enabled  = true;
    st->release_tick_enabled = true;
    st->gain_pct             = 100u;
    st->default_waveform     = ASI_ACTUATOR_WAVE_CLICK;
    st->press_threshold      = ASI_ACTUATOR_DEFAULT_PRESS_THRESH;
    st->release_threshold    = ASI_ACTUATOR_DEFAULT_RELEASE_THRESH;
    st->deep_threshold       = ASI_ACTUATOR_DEFAULT_DEEP_THRESH;
}

static uint8_t actuator_sanitize_waveform(uint8_t waveform)
{
    if (waveform <= ASI_ACTUATOR_WAVE_TICK) {
        return waveform;
    }
    return ASI_ACTUATOR_WAVE_CLICK;
}

asi_status_t asi_actuator_set_config(asi_actuator_state_t *st,
                                     const apple_input_actuator_cfg_t *cfg)
{
    uint16_t press_th;
    uint16_t rel_th;
    uint16_t deep_th;

    if (!st || !cfg) {
        return ASI_ERR_ARG;
    }
    if (cfg->version != 1u || cfg->gain_pct > 100u ||
        cfg->press_threshold > 4095u || cfg->release_threshold > 4095u ||
        cfg->deep_threshold > 4095u) {
        return ASI_ERR_ARG;
    }

    press_th = (cfg->press_threshold > 0u)
                   ? cfg->press_threshold
                   : ASI_ACTUATOR_DEFAULT_PRESS_THRESH;
    rel_th   = (cfg->release_threshold < press_th)
                   ? cfg->release_threshold
                   : (uint16_t)(press_th - 1u);
    deep_th  = (cfg->deep_threshold > press_th)
                   ? cfg->deep_threshold
                   : ((press_th + 100u <= 4095u) ? (uint16_t)(press_th + 100u) : 4095u);

    st->enabled              = (cfg->enabled != 0u);
    st->auto_feedback        = (cfg->auto_feedback != 0u);
    st->deep_detent_enabled  = (cfg->deep_detent_enabled != 0u);
    st->release_tick_enabled = (cfg->release_tick_enabled != 0u);
    st->gain_pct             = cfg->gain_pct;
    st->default_waveform     = (cfg->default_waveform != ASI_ACTUATOR_WAVE_NONE)
                                   ? actuator_sanitize_waveform(cfg->default_waveform)
                                   : ASI_ACTUATOR_WAVE_CLICK;
    st->press_threshold      = press_th;
    st->release_threshold    = rel_th;
    st->deep_threshold       = deep_th;

    if (!st->enabled) {
        st->click_engaged = false;
        st->deep_engaged  = false;
    }
    return ASI_OK;
}

void asi_actuator_get_status(const asi_actuator_state_t *st,
                             apple_input_actuator_status_t *out)
{
    if (!out) {
        return;
    }
    asi_memzero(out, sizeof(*out));
    out->version = 1u;
    if (!st) {
        return;
    }
    out->enabled         = st->enabled ? 1u : 0u;
    out->auto_feedback   = st->auto_feedback ? 1u : 0u;
    out->gain_pct        = st->gain_pct;
    out->last_waveform   = st->last_waveform;
    out->last_pressure   = st->last_pressure;
    out->press_threshold = st->press_threshold;
    out->trigger_count   = st->trigger_count;
    out->ack_count       = st->ack_count;
    out->err_count       = st->err_count;
    out->last_retcode    = st->last_retcode;
}

asi_status_t asi_actuator_encode_mtp_report(
    const asi_actuator_cmd_t *cmd,
    uint8_t gain_pct,
    uint8_t out_report[ASI_ACTUATOR_MTP_OUTPUT_SIZE])
{
    uint32_t intensity;
    uint8_t repeat;
    uint16_t dur;
    uint16_t thresh;

    if (!cmd || !out_report) {
        return ASI_ERR_ARG;
    }
    if (cmd->cmd > ASI_ACTUATOR_CMD_SET_GAIN) {
        return ASI_ERR_PROTO;
    }

    asi_memzero(out_report, ASI_ACTUATOR_MTP_OUTPUT_SIZE);
    out_report[0] = ASI_ACTUATOR_REPORT_ID_OUTPUT;
    out_report[1] = cmd->cmd;

    if (cmd->cmd == ASI_ACTUATOR_CMD_STOP) {
        out_report[2] = ASI_ACTUATOR_WAVE_NONE;
        out_report[3] = 0u;
        out_report[4] = 0u;
        return ASI_OK;
    }

    if (gain_pct > 100u) {
        gain_pct = 100u;
    }
    intensity = (cmd->intensity_pct > 100u) ? 100u : (uint32_t)cmd->intensity_pct;
    intensity = (intensity * (uint32_t)gain_pct) / 100u;
    if (intensity > 100u) {
        intensity = 100u;
    }

    repeat = cmd->repeat_count;
    if (cmd->cmd == ASI_ACTUATOR_CMD_TRIGGER && repeat == 0u) {
        repeat = 1u;
    } else if (repeat > 16u) {
        repeat = 16u;
    }

    dur = (cmd->duration_ms > ASI_ACTUATOR_MAX_DURATION_MS)
              ? (uint16_t)ASI_ACTUATOR_MAX_DURATION_MS
              : cmd->duration_ms;
    thresh = (cmd->pressure_thresh > 4095u) ? 4095u : cmd->pressure_thresh;

    out_report[2] = actuator_sanitize_waveform(cmd->waveform);
    out_report[3] = (uint8_t)intensity;
    out_report[4] = repeat;
    asi_put_le16(out_report + 5u, dur);
    asi_put_le16(out_report + 7u, thresh);
    out_report[9] = cmd->flags;
    return ASI_OK;
}

asi_status_t asi_dchid_build_real_actuator_packet_ex(
    uint8_t iface_id,
    uint8_t seq,
    const uint8_t report[ASI_ACTUATOR_MTP_OUTPUT_SIZE],
    uint8_t out_pkt[ASI_REAL_DCHID_ACTUATOR_PKT_SIZE])
{
    uint32_t sum = 0u;

    if (!report || !out_pkt || iface_id >= ASI_REAL_DCHID_MAX_IFACES) {
        return ASI_ERR_ARG;
    }

    asi_memzero(out_pkt, ASI_REAL_DCHID_ACTUATOR_PKT_SIZE);

    /* 8-byte outer DockChannel-HID CMD header:
     *   hdr_len=8, channel=0x11, pkt_len=72 (8B sub hdr + 64B report) */
    out_pkt[0] = 8u;
    out_pkt[1] = ASI_REAL_DCHID_CH_CMD;
    asi_put_le16(out_pkt + 2u, (uint16_t)(8u + ASI_ACTUATOR_MTP_OUTPUT_SIZE));
    out_pkt[4] = seq;
    out_pkt[5] = iface_id;

    /* 8-byte sub-header: SET_REPORT(Output), sub_len=64 */
    out_pkt[8] = ASI_REAL_DCHID_FLAGS_SET_OUTPUT;
    asi_put_le16(out_pkt + 10u, ASI_ACTUATOR_MTP_OUTPUT_SIZE);

    /* 64-byte actuator MTP output report */
    asi_memcpy(out_pkt + 16u, report, ASI_ACTUATOR_MTP_OUTPUT_SIZE);

    /* Trailing 32-bit ones'-complement checksum over 20 LE32 words (bytes 0..79) */
    for (size_t i = 0u; i < 80u; i += 4u) {
        sum += asi_get_le32(out_pkt + i);
    }
    asi_put_le32(out_pkt + 80u, 0xFFFFFFFFu - sum);
    return ASI_OK;
}

bool asi_dchid_is_real_actuator_ack(const asi_real_dchid_pkt_t *pkt,
                                    uint8_t actuator_iface)
{
    return pkt != NULL &&
           pkt->channel == ASI_REAL_DCHID_CH_CMD &&
           pkt->iface == actuator_iface &&
           pkt->sub_flags == ASI_REAL_DCHID_FLAGS_SET_OUTPUT &&
           pkt->sub_len >= 1u &&
           pkt->payload != NULL &&
           pkt->payload[0] == ASI_ACTUATOR_REPORT_ID_OUTPUT;
}

static uint8_t map_hid_haptic_wave(uint16_t hid_wave)
{
    switch (hid_wave) {
    case ASI_HAPTIC_HID_WAVE_NONE:
    case ASI_HAPTIC_HID_WAVE_STOP:
        return ASI_ACTUATOR_WAVE_NONE;
    case ASI_HAPTIC_HID_WAVE_CLICK:
        return ASI_ACTUATOR_WAVE_CLICK;
    case ASI_HAPTIC_HID_WAVE_BUZZ:
        return ASI_ACTUATOR_WAVE_DETENT;
    case ASI_HAPTIC_HID_WAVE_RUMBLE:
        return ASI_ACTUATOR_WAVE_STRONG_CLICK;
    case ASI_HAPTIC_HID_WAVE_PRESS:
        return ASI_ACTUATOR_WAVE_DEEP_PRESS;
    case ASI_HAPTIC_HID_WAVE_RELEASE:
        return ASI_ACTUATOR_WAVE_TICK;
    default:
        if (hid_wave <= ASI_ACTUATOR_WAVE_TICK) {
            return (uint8_t)hid_wave;
        }
        return ASI_ACTUATOR_WAVE_CLICK;
    }
}

asi_status_t asi_actuator_parse_hid_output(const asi_actuator_state_t *st,
                                           uint8_t report_id,
                                           const uint8_t *buf, size_t len,
                                           asi_actuator_cmd_t *out_cmd)
{
    const uint8_t *fields;
    uint16_t raw_wave;
    uint8_t intensity;
    uint8_t repeat;
    uint16_t dur_ms;
    uint8_t mapped_wave;

    if (!st || !buf || !out_cmd) {
        return ASI_ERR_ARG;
    }
    if (report_id != 0u && report_id != ASI_ACTUATOR_REPORT_ID_OUTPUT) {
        return ASI_ERR_PROTO;
    }

    if (len >= ASI_ACTUATOR_HID_OUTPUT_SIZE &&
        buf[0] == ASI_ACTUATOR_REPORT_ID_OUTPUT) {
        fields = buf + 1u;
    } else if (report_id == ASI_ACTUATOR_REPORT_ID_OUTPUT &&
               len == (ASI_ACTUATOR_HID_OUTPUT_SIZE - 1u)) {
        fields = buf;
    } else if (len < ASI_ACTUATOR_HID_OUTPUT_SIZE) {
        return ASI_ERR_LENGTH;
    } else {
        return ASI_ERR_PROTO;
    }

    raw_wave  = asi_get_le16(fields + 0u);
    intensity = fields[2];
    repeat    = fields[3];
    dur_ms    = asi_get_le16(fields + 4u);

    asi_memzero(out_cmd, sizeof(*out_cmd));
    out_cmd->pressure_thresh = st->press_threshold;
    if (st->auto_feedback) {
        out_cmd->flags |= ASI_ACTUATOR_FLAG_AUTO_FEEDBACK;
    }
    if (st->deep_detent_enabled) {
        out_cmd->flags |= ASI_ACTUATOR_FLAG_DEEP_DETENT;
    }
    if (st->release_tick_enabled) {
        out_cmd->flags |= ASI_ACTUATOR_FLAG_RELEASE_TICK;
    }

    mapped_wave = map_hid_haptic_wave(raw_wave);
    if (raw_wave == ASI_HAPTIC_HID_WAVE_STOP ||
        raw_wave == ASI_HAPTIC_HID_WAVE_NONE ||
        mapped_wave == ASI_ACTUATOR_WAVE_NONE ||
        intensity == 0u) {
        out_cmd->cmd           = ASI_ACTUATOR_CMD_STOP;
        out_cmd->waveform      = ASI_ACTUATOR_WAVE_NONE;
        out_cmd->intensity_pct = 0u;
        out_cmd->repeat_count  = 0u;
        out_cmd->duration_ms   = 0u;
        return ASI_OK;
    }

    if (intensity > 100u) {
        intensity = 100u;
    }
    if (repeat == 0u) {
        repeat = 1u;
    } else if (repeat > 16u) {
        repeat = 16u;
    }
    if (dur_ms > ASI_ACTUATOR_MAX_DURATION_MS) {
        dur_ms = ASI_ACTUATOR_MAX_DURATION_MS;
    }

    out_cmd->cmd           = ASI_ACTUATOR_CMD_TRIGGER;
    out_cmd->waveform      = mapped_wave;
    out_cmd->intensity_pct = intensity;
    out_cmd->repeat_count  = repeat;
    out_cmd->duration_ms   = dur_ms;
    return ASI_OK;
}

asi_status_t asi_actuator_get_feature(const asi_actuator_state_t *st,
                                      uint8_t report_id,
                                      uint8_t *buf, size_t len,
                                      size_t *out_len)
{
    uint8_t flags = 0u;

    if (!st || !buf || !out_len) {
        return ASI_ERR_ARG;
    }
    *out_len = 0u;
    if (report_id != ASI_ACTUATOR_REPORT_ID_FEATURE) {
        return ASI_ERR_PROTO;
    }
    if (len < ASI_ACTUATOR_HID_FEATURE_SIZE) {
        return ASI_ERR_LENGTH;
    }

    if (st->auto_feedback) {
        flags |= ASI_ACTUATOR_FLAG_AUTO_FEEDBACK;
    }
    if (st->deep_detent_enabled) {
        flags |= ASI_ACTUATOR_FLAG_DEEP_DETENT;
    }
    if (st->release_tick_enabled) {
        flags |= ASI_ACTUATOR_FLAG_RELEASE_TICK;
    }
    if (st->enabled) {
        flags |= 0x80u;
    }

    buf[0] = ASI_ACTUATOR_REPORT_ID_FEATURE;
    buf[1] = st->gain_pct;
    buf[2] = st->auto_feedback ? 1u : 0u;
    asi_put_le16(buf + 3u, st->press_threshold);
    buf[5] = flags;
    *out_len = ASI_ACTUATOR_HID_FEATURE_SIZE;
    return ASI_OK;
}

asi_status_t asi_actuator_set_feature(asi_actuator_state_t *st,
                                      uint8_t report_id,
                                      const uint8_t *buf, size_t len)
{
    uint8_t gain;
    uint16_t thresh;
    uint8_t flags;

    if (!st || !buf) {
        return ASI_ERR_ARG;
    }
    if (report_id != ASI_ACTUATOR_REPORT_ID_FEATURE) {
        return ASI_ERR_PROTO;
    }
    if (len < ASI_ACTUATOR_HID_FEATURE_SIZE) {
        return ASI_ERR_LENGTH;
    }
    if (buf[0] != ASI_ACTUATOR_REPORT_ID_FEATURE) {
        return ASI_ERR_PROTO;
    }

    gain   = (buf[1] > 100u) ? 100u : buf[1];
    thresh = asi_get_le16(buf + 3u);
    if (thresh == 0u) {
        thresh = ASI_ACTUATOR_DEFAULT_PRESS_THRESH;
    } else if (thresh > 4095u) {
        thresh = 4095u;
    }
    flags = buf[5];

    st->gain_pct             = gain;
    st->auto_feedback        = (buf[2] != 0u) || ((flags & ASI_ACTUATOR_FLAG_AUTO_FEEDBACK) != 0u);
    st->deep_detent_enabled  = (flags & ASI_ACTUATOR_FLAG_DEEP_DETENT) != 0u;
    st->release_tick_enabled = (flags & ASI_ACTUATOR_FLAG_RELEASE_TICK) != 0u;
    st->enabled              = ((flags & 0x80u) != 0u) || (gain > 0u);
    st->press_threshold      = thresh;
    if (st->release_threshold >= thresh) {
        st->release_threshold = (uint16_t)(thresh - 1u);
    }
    if (st->deep_threshold <= thresh) {
        st->deep_threshold = (thresh + 100u <= 4095u) ? (uint16_t)(thresh + 100u) : 4095u;
    }
    return ASI_OK;
}

asi_status_t asi_actuator_build_input_report(
    const asi_actuator_state_t *st,
    uint8_t out_report[ASI_ACTUATOR_MTP_INPUT_SIZE],
    size_t *out_len)
{
    uint8_t state_bits = 0u;

    if (!st || !out_report) {
        return ASI_ERR_ARG;
    }
    if (st->enabled) {
        state_bits |= (1u << 0);
    }
    if (st->auto_feedback) {
        state_bits |= (1u << 1);
    }
    if (st->deep_detent_enabled) {
        state_bits |= (1u << 2);
    }
    if (st->release_tick_enabled) {
        state_bits |= (1u << 3);
    }
    if (st->click_engaged) {
        state_bits |= (1u << 4);
    }
    if (st->deep_engaged) {
        state_bits |= (1u << 5);
    }

    asi_memzero(out_report, ASI_ACTUATOR_MTP_INPUT_SIZE);
    out_report[0]  = ASI_ACTUATOR_REPORT_ID_INPUT;
    out_report[1]  = state_bits;
    out_report[2]  = st->gain_pct;
    out_report[3]  = st->last_waveform;
    out_report[4]  = st->last_intensity_pct;
    asi_put_le16(out_report + 5u, st->last_pressure);
    asi_put_le32(out_report + 7u, st->trigger_count);
    asi_put_le32(out_report + 11u, st->ack_count);
    out_report[15] = st->last_fw_state;

    if (out_len) {
        *out_len = ASI_ACTUATOR_MTP_INPUT_SIZE;
    }
    return ASI_OK;
}

asi_status_t asi_actuator_parse_rx_status(asi_actuator_state_t *st,
                                          const uint8_t *payload,
                                          size_t len)
{
    if (!st || !payload) {
        return ASI_ERR_ARG;
    }
    if (len < 2u) {
        return ASI_ERR_LENGTH;
    }
    if (payload[0] != ASI_ACTUATOR_REPORT_ID_INPUT) {
        return ASI_ERR_PROTO;
    }

    st->rx_status_count++;
    st->last_fw_state = payload[1];
    if (len >= 4u) {
        uint16_t fw_force = asi_get_le16(payload + 2u);
        if (fw_force <= 4095u && fw_force > 0u) {
            st->last_pressure = fw_force;
        }
    }
    if (len >= 8u) {
        st->last_retcode = asi_get_le32(payload + 4u);
    }
    return ASI_OK;
}

bool asi_actuator_eval_pressure(asi_actuator_state_t *st,
                                uint16_t max_pressure,
                                bool button_pressed,
                                uint64_t now_ms,
                                asi_actuator_cmd_t *out_cmd)
{
    bool cooldown_ok;
    bool emit = false;
    uint8_t wave = ASI_ACTUATOR_WAVE_NONE;
    uint8_t intensity = 80u;

    if (!st || !out_cmd) {
        return false;
    }

    st->last_pressure = max_pressure;
    if (!st->enabled || !st->auto_feedback) {
        st->prev_button = button_pressed;
        return false;
    }

    cooldown_ok = (st->trigger_count == 0u) ||
                  (now_ms < st->last_trigger_ms) ||
                  ((now_ms - st->last_trigger_ms) >= (uint64_t)ASI_ACTUATOR_DEFAULT_COOLDOWN_MS);

    if (!st->click_engaged) {
        if (button_pressed || max_pressure >= st->press_threshold) {
            st->click_engaged = true;
            if (cooldown_ok) {
                wave      = (st->default_waveform != ASI_ACTUATOR_WAVE_NONE)
                                ? st->default_waveform
                                : ASI_ACTUATOR_WAVE_CLICK;
                intensity = 80u;
                emit      = true;
            }
        }
    } else {
        if (st->deep_detent_enabled && !st->deep_engaged &&
            max_pressure >= st->deep_threshold) {
            st->deep_engaged = true;
            if (cooldown_ok) {
                wave      = ASI_ACTUATOR_WAVE_DEEP_PRESS;
                intensity = 95u;
                emit      = true;
            }
        } else if (!button_pressed && max_pressure <= st->release_threshold) {
            st->click_engaged = false;
            st->deep_engaged  = false;
            if (st->release_tick_enabled && cooldown_ok) {
                wave      = ASI_ACTUATOR_WAVE_TICK;
                intensity = 55u;
                emit      = true;
            }
        }
    }

    st->prev_button = button_pressed;
    if (!emit) {
        return false;
    }

    asi_memzero(out_cmd, sizeof(*out_cmd));
    out_cmd->cmd             = ASI_ACTUATOR_CMD_TRIGGER;
    out_cmd->waveform        = wave;
    out_cmd->intensity_pct   = intensity;
    out_cmd->repeat_count    = 1u;
    out_cmd->duration_ms     = 15u;
    out_cmd->pressure_thresh = st->press_threshold;
    out_cmd->flags           = ASI_ACTUATOR_FLAG_AUTO_FEEDBACK;
    if (st->deep_detent_enabled) {
        out_cmd->flags |= ASI_ACTUATOR_FLAG_DEEP_DETENT;
    }
    if (st->release_tick_enabled) {
        out_cmd->flags |= ASI_ACTUATOR_FLAG_RELEASE_TICK;
    }

    st->last_trigger_ms    = now_ms;
    st->last_waveform      = wave;
    st->last_intensity_pct = intensity;
    return true;
}

/* ==========================================================================
 * Accelerometer 3D (0x12) & Gyrometer 3D (0x13) HID Motion Collection
 * ========================================================================== */

#define ASI_HID_MOTION_NARY_CONN_TYPE_FEAT                                  \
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

#define ASI_HID_MOTION_NARY_REPORTING_STATE_FEAT                            \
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

#define ASI_HID_MOTION_NARY_POWER_STATE_FEAT                                \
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

#define ASI_HID_MOTION_NARY_SENSOR_STATE(MAIN_TAG)                          \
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

#define ASI_HID_MOTION_NARY_SENSOR_EVENT_IN                                 \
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

#define ASI_HID_MOTION_ACCEL_PHYS_DESC_BYTES                                \
    /* Physical Collection: Accelerometer 3D (Usage 0x73, ID 0x12) */         \
    0x09u, 0x73u,        /*   Usage (Motion: Accelerometer 3D) */           \
    0xA1u, 0x00u,        /*   Collection (Physical) */                      \
    0x85u, 0x12u,        /*     Report ID (0x12) */                         \
    ASI_HID_MOTION_NARY_CONN_TYPE_FEAT,                                     \
    ASI_HID_MOTION_NARY_REPORTING_STATE_FEAT,                               \
    ASI_HID_MOTION_NARY_POWER_STATE_FEAT,                                   \
    ASI_HID_MOTION_NARY_SENSOR_STATE(0xB1u),                                \
    0x0Au, 0x0Eu, 0x03u, /*     Usage (Report Interval 0x030E) */           \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x27u, 0xFFu, 0xFFu, 0xFFu, 0x7Fu, /* Logical Maximum (0x7FFFFFFF) */   \
    0x55u, 0x00u,        /*     Unit Exponent (0) */                        \
    0x75u, 0x20u,        /*     Report Size (32) */                         \
    0x95u, 0x01u,        /*     Report Count (1) */                         \
    0xB1u, 0x02u,        /*     Feature (Data, Var, Abs) */                 \
    0x0Au, 0x52u, 0x14u, /*     Usage (Acceleration | ChangeSensAbs 0x1452) */ \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x26u, 0x10u, 0x27u, /*     Logical Maximum (10000 = 10.000 G) */       \
    0x55u, 0x0Du,        /*     Unit Exponent (-3: milli-G) */              \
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
    ASI_HID_MOTION_NARY_SENSOR_STATE(0x81u),                                \
    ASI_HID_MOTION_NARY_SENSOR_EVENT_IN,                                    \
    0x0Au, 0x53u, 0x04u, /*     Usage (Acceleration X Axis 0x0453) */       \
    0x0Au, 0x54u, 0x04u, /*     Usage (Acceleration Y Axis 0x0454) */       \
    0x0Au, 0x55u, 0x04u, /*     Usage (Acceleration Z Axis 0x0455) */       \
    0x17u, 0x00u, 0x83u, 0xFFu, 0xFFu, /* Logical Minimum (-32000 mg) */    \
    0x27u, 0x00u, 0x7Du, 0x00u, 0x00u, /* Logical Maximum (+32000 mg) */    \
    0x55u, 0x0Du,        /*     Unit Exponent (-3) */                       \
    0x75u, 0x20u,        /*     Report Size (32) */                         \
    0x95u, 0x03u,        /*     Report Count (3) */                         \
    0x81u, 0x02u,        /*     Input (Data, Var, Abs) */                   \
    0x55u, 0x00u,        /*     Unit Exponent (0) */                        \
    0xC0u                /*   End Collection (Physical: Accel) */

#define ASI_HID_MOTION_GYRO_PHYS_DESC_BYTES                                 \
    /* Physical Collection: Gyrometer 3D (Usage 0x76, ID 0x13) */             \
    0x09u, 0x76u,        /*   Usage (Motion: Gyrometer 3D) */               \
    0xA1u, 0x00u,        /*   Collection (Physical) */                      \
    0x85u, 0x13u,        /*     Report ID (0x13) */                         \
    ASI_HID_MOTION_NARY_CONN_TYPE_FEAT,                                     \
    ASI_HID_MOTION_NARY_REPORTING_STATE_FEAT,                               \
    ASI_HID_MOTION_NARY_POWER_STATE_FEAT,                                   \
    ASI_HID_MOTION_NARY_SENSOR_STATE(0xB1u),                                \
    0x0Au, 0x0Eu, 0x03u, /*     Usage (Report Interval 0x030E) */           \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x27u, 0xFFu, 0xFFu, 0xFFu, 0x7Fu, /* Logical Maximum (0x7FFFFFFF) */   \
    0x55u, 0x00u,        /*     Unit Exponent (0) */                        \
    0x75u, 0x20u,        /*     Report Size (32) */                         \
    0x95u, 0x01u,        /*     Report Count (1) */                         \
    0xB1u, 0x02u,        /*     Feature (Data, Var, Abs) */                 \
    0x0Au, 0x56u, 0x14u, /*     Usage (Angular Velocity | ChangeSensAbs 0x1456) */ \
    0x15u, 0x00u,        /*     Logical Minimum (0) */                      \
    0x27u, 0x50u, 0xC3u, 0x00u, 0x00u, /* Logical Maximum (50000 = 50 dps) */ \
    0x55u, 0x0Du,        /*     Unit Exponent (-3: milli-dps) */            \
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
    ASI_HID_MOTION_NARY_SENSOR_STATE(0x81u),                                \
    ASI_HID_MOTION_NARY_SENSOR_EVENT_IN,                                    \
    0x0Au, 0x57u, 0x04u, /*     Usage (Angular Velocity X Axis 0x0457) */   \
    0x0Au, 0x58u, 0x04u, /*     Usage (Angular Velocity Y Axis 0x0458) */   \
    0x0Au, 0x59u, 0x04u, /*     Usage (Angular Velocity Z Axis 0x0459) */   \
    0x17u, 0x80u, 0x7Bu, 0xE1u, 0xFFu, /* Logical Minimum (-2000000 mdps) */\
    0x27u, 0x80u, 0x84u, 0x1Eu, 0x00u, /* Logical Maximum (+2000000 mdps) */\
    0x55u, 0x0Du,        /*     Unit Exponent (-3) */                       \
    0x75u, 0x20u,        /*     Report Size (32) */                         \
    0x95u, 0x03u,        /*     Report Count (3) */                         \
    0x81u, 0x02u,        /*     Input (Data, Var, Abs) */                   \
    0x55u, 0x00u,        /*     Unit Exponent (0) */                        \
    0xC0u                /*   End Collection (Physical: Gyro) */

static const uint8_t k_apple_motion_accel_desc[] = {
    0x05u, 0x20u,        /* Usage Page (Sensors) */
    0x09u, 0x01u,        /* Usage (Sensor Collection) */
    0xA1u, 0x01u,        /* Collection (Application) */
    ASI_HID_MOTION_ACCEL_PHYS_DESC_BYTES,
    0xC0u
};

static const uint8_t k_apple_motion_gyro_desc[] = {
    0x05u, 0x20u,        /* Usage Page (Sensors) */
    0x09u, 0x01u,        /* Usage (Sensor Collection) */
    0xA1u, 0x01u,        /* Collection (Application) */
    ASI_HID_MOTION_GYRO_PHYS_DESC_BYTES,
    0xC0u
};

static const uint8_t k_apple_motion_both_desc[] = {
    0x05u, 0x20u,        /* Usage Page (Sensors) */
    0x09u, 0x01u,        /* Usage (Sensor Collection) */
    0xA1u, 0x01u,        /* Collection (Application) */
    ASI_HID_MOTION_ACCEL_PHYS_DESC_BYTES,
    ASI_HID_MOTION_GYRO_PHYS_DESC_BYTES,
    0xC0u
};

const uint8_t *asi_hid_motion_get_descriptor(uint32_t motion_mask, size_t *out_len)
{
    uint32_t m = motion_mask & ASI_MOTION_MASK_ALL;
    const uint8_t *desc = NULL;
    size_t len = 0u;

    if (m == ASI_MOTION_MASK_ALL) {
        desc = k_apple_motion_both_desc;
        len  = sizeof(k_apple_motion_both_desc);
    } else if (m == ASI_MOTION_MASK_ACCEL) {
        desc = k_apple_motion_accel_desc;
        len  = sizeof(k_apple_motion_accel_desc);
    } else if (m == ASI_MOTION_MASK_GYRO) {
        desc = k_apple_motion_gyro_desc;
        len  = sizeof(k_apple_motion_gyro_desc);
    }

    if (out_len) {
        *out_len = len;
    }
    return desc;
}

size_t asi_motion_input_report_max_size(uint32_t motion_mask)
{
    uint32_t m = motion_mask & ASI_MOTION_MASK_ALL;
    if (m == ASI_MOTION_MASK_NONE) {
        return 0u;
    }
    return ASI_MOTION_ACCEL_INPUT_REPORT_SIZE;
}

void asi_motion_init(asi_motion_state_t *st)
{
    if (!st) {
        return;
    }
    asi_memzero(st, sizeof(*st));

    st->accel_scale_num = ASI_ACCEL_DEFAULT_SCALE_NUM;
    st->accel_scale_den = ASI_ACCEL_DEFAULT_SCALE_DEN;
    st->gyro_scale_num  = ASI_GYRO_DEFAULT_SCALE_NUM;
    st->gyro_scale_den  = ASI_GYRO_DEFAULT_SCALE_DEN;

    st->accel_reporting_state    = ASI_SENSOR_REPORTING_ALL_EVENTS;
    st->accel_power_state        = ASI_SENSOR_POWER_D0_FULL;
    st->accel_sensor_state       = ASI_SENSOR_STATE_NOT_AVAILABLE;
    st->accel_report_interval_ms = ASI_MOTION_DEFAULT_INTERVAL_MS;
    st->accel_change_sens_mg     = ASI_MOTION_ACCEL_DEFAULT_SENS_MG;

    st->gyro_reporting_state     = ASI_SENSOR_REPORTING_ALL_EVENTS;
    st->gyro_power_state         = ASI_SENSOR_POWER_D0_FULL;
    st->gyro_sensor_state        = ASI_SENSOR_STATE_NOT_AVAILABLE;
    st->gyro_report_interval_ms  = ASI_MOTION_DEFAULT_INTERVAL_MS;
    st->gyro_change_sens_mdps    = ASI_MOTION_GYRO_DEFAULT_SENS_MDPS;
}

asi_status_t asi_motion_get_feature(const asi_motion_state_t *st,
                                    uint8_t report_id,
                                    uint8_t *buf, size_t len,
                                    size_t *out_len)
{
    if (!st || !buf || !out_len) {
        return ASI_ERR_ARG;
    }
    *out_len = 0u;

    if (report_id != ASI_MOTION_ACCEL_REPORT_ID &&
        report_id != ASI_MOTION_GYRO_REPORT_ID) {
        return ASI_ERR_PROTO;
    }
    if (len < ASI_MOTION_FEATURE_REPORT_SIZE) {
        return ASI_ERR_LENGTH;
    }

    asi_memzero(buf, ASI_MOTION_FEATURE_REPORT_SIZE);
    buf[0] = report_id;
    buf[1] = ASI_SENSOR_CONN_PC_INTEGRATED;

    if (report_id == ASI_MOTION_ACCEL_REPORT_ID) {
        buf[2] = st->accel_reporting_state;
        buf[3] = st->accel_power_state;
        buf[4] = st->accel_sensor_state;
        asi_put_le32(buf + 5u, st->accel_report_interval_ms);
        asi_put_le16(buf + 9u, st->accel_change_sens_mg);
    } else {
        buf[2] = st->gyro_reporting_state;
        buf[3] = st->gyro_power_state;
        buf[4] = st->gyro_sensor_state;
        asi_put_le32(buf + 5u, st->gyro_report_interval_ms);
        asi_put_le16(buf + 9u, st->gyro_change_sens_mdps);
    }
    asi_put_le32(buf + 11u, ASI_MOTION_MIN_REPORT_INTERVAL_MS);

    *out_len = ASI_MOTION_FEATURE_REPORT_SIZE;
    return ASI_OK;
}

asi_status_t asi_motion_set_feature(asi_motion_state_t *st,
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
    if (report_id != ASI_MOTION_ACCEL_REPORT_ID &&
        report_id != ASI_MOTION_GYRO_REPORT_ID) {
        return ASI_ERR_PROTO;
    }
    if (len < ASI_MOTION_FEATURE_REPORT_SIZE) {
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
        interval_ms = ASI_MOTION_DEFAULT_INTERVAL_MS;
    } else if (interval_ms < ASI_MOTION_MIN_REPORT_INTERVAL_MS) {
        interval_ms = ASI_MOTION_MIN_REPORT_INTERVAL_MS;
    }

    if (report_id == ASI_MOTION_ACCEL_REPORT_ID) {
        if (rep_state >= ASI_SENSOR_REPORTING_NO_EVENTS &&
            rep_state <= ASI_SENSOR_REPORTING_THRESHOLD_WAKE) {
            st->accel_reporting_state = rep_state;
        }
        if (pwr_state >= ASI_SENSOR_POWER_UNDEFINED &&
            pwr_state <= ASI_SENSOR_POWER_D4_OFF) {
            st->accel_power_state = pwr_state;
        }
        st->accel_report_interval_ms = interval_ms;
        st->accel_change_sens_mg = (sens > ASI_MOTION_ACCEL_MAX_SENS_MG)
                                       ? (uint16_t)ASI_MOTION_ACCEL_MAX_SENS_MG
                                       : sens;
    } else {
        if (rep_state >= ASI_SENSOR_REPORTING_NO_EVENTS &&
            rep_state <= ASI_SENSOR_REPORTING_THRESHOLD_WAKE) {
            st->gyro_reporting_state = rep_state;
        }
        if (pwr_state >= ASI_SENSOR_POWER_UNDEFINED &&
            pwr_state <= ASI_SENSOR_POWER_D4_OFF) {
            st->gyro_power_state = pwr_state;
        }
        st->gyro_report_interval_ms = interval_ms;
        st->gyro_change_sens_mdps = (sens > ASI_MOTION_GYRO_MAX_SENS_MDPS)
                                        ? (uint16_t)ASI_MOTION_GYRO_MAX_SENS_MDPS
                                        : sens;
    }
    return ASI_OK;
}

int32_t asi_motion_scale_fixed(int32_t raw_val,
                               int32_t scale_num,
                               int32_t scale_den,
                               int32_t min_val,
                               int32_t max_val)
{
    int64_t prod;
    int64_t scaled;

    if (scale_den == 0) {
        return asi_clamp_i32(0, min_val, max_val);
    }
    if (scale_den < 0) {
        scale_num = -scale_num;
        scale_den = -scale_den;
    }

    prod = (int64_t)raw_val * (int64_t)scale_num;
    if (prod >= 0) {
        scaled = (prod + ((int64_t)scale_den / 2)) / (int64_t)scale_den;
    } else {
        scaled = (prod - ((int64_t)scale_den / 2)) / (int64_t)scale_den;
    }
    return asi_clamp_i32(scaled, min_val, max_val);
}

asi_status_t asi_motion_decode_accel_sample(asi_motion_state_t *st,
                                            const uint8_t *payload,
                                            size_t len,
                                            asi_motion_sample_t *out_sample)
{
    int32_t anum;
    int32_t aden;
    int32_t gnum;
    int32_t gden;

    if (!st || !payload || !out_sample) {
        return ASI_ERR_ARG;
    }

    asi_memzero(out_sample, sizeof(*out_sample));
    anum = (st->accel_scale_den != 0) ? st->accel_scale_num : ASI_ACCEL_DEFAULT_SCALE_NUM;
    aden = (st->accel_scale_den != 0) ? st->accel_scale_den : ASI_ACCEL_DEFAULT_SCALE_DEN;
    gnum = (st->gyro_scale_den != 0)  ? st->gyro_scale_num  : ASI_GYRO_DEFAULT_SCALE_NUM;
    gden = (st->gyro_scale_den != 0)  ? st->gyro_scale_den  : ASI_GYRO_DEFAULT_SCALE_DEN;

    if (len >= ASI_ACCEL_MILLI24_SIZE && payload[0] == ASI_ACCEL_MILLI24_REPORT_ID) {
        uint8_t flags = payload[1];
        bool has_accel = ((flags & 0x03u) == 0u) || ((flags & 0x01u) != 0u);
        bool has_gyro  = ((flags & 0x03u) == 0u) || ((flags & 0x02u) != 0u);

        for (size_t ax = 0u; ax < 3u; ++ax) {
            int32_t a_val = asi_rd_le_i32(payload + 4u + ax * 4u);
            int32_t g_val = asi_rd_le_i32(payload + 16u + ax * 4u);
            out_sample->accel_mg[ax] = asi_clamp_i32(a_val, -ASI_MOTION_ACCEL_MAX_MG,
                                                     ASI_MOTION_ACCEL_MAX_MG);
            out_sample->gyro_mdps[ax] = asi_clamp_i32(g_val, -ASI_MOTION_GYRO_MAX_MDPS,
                                                      ASI_MOTION_GYRO_MAX_MDPS);
        }
        out_sample->accel_valid = has_accel;
        out_sample->gyro_valid  = has_gyro;
        st->packets_decoded++;
        return ASI_OK;
    }

    if (len >= ASI_ACCEL_MTP_C0_MIN_SIZE && payload[0] == ASI_ACCEL_MTP_C0_REPORT_ID) {
        out_sample->timestamp_us = asi_rd_le64(payload + 8u);
        for (size_t ax = 0u; ax < 3u; ++ax) {
            int32_t raw_a = asi_get_le_i16(payload + 16u + ax * 2u);
            int32_t raw_g = asi_get_le_i16(payload + 22u + ax * 2u);
            out_sample->accel_mg[ax] = asi_motion_scale_fixed(
                raw_a, anum, aden, -ASI_MOTION_ACCEL_MAX_MG, ASI_MOTION_ACCEL_MAX_MG);
            out_sample->gyro_mdps[ax] = asi_motion_scale_fixed(
                raw_g, gnum, gden, -ASI_MOTION_GYRO_MAX_MDPS, ASI_MOTION_GYRO_MAX_MDPS);
        }
        out_sample->accel_valid = true;
        out_sample->gyro_valid  = true;
        st->packets_decoded++;
        return ASI_OK;
    }

    if (len == ASI_ACCEL_RAW12_SIZE) {
        for (size_t ax = 0u; ax < 3u; ++ax) {
            int32_t raw_a = asi_get_le_i16(payload + ax * 2u);
            int32_t raw_g = asi_get_le_i16(payload + 6u + ax * 2u);
            out_sample->accel_mg[ax] = asi_motion_scale_fixed(
                raw_a, anum, aden, -ASI_MOTION_ACCEL_MAX_MG, ASI_MOTION_ACCEL_MAX_MG);
            out_sample->gyro_mdps[ax] = asi_motion_scale_fixed(
                raw_g, gnum, gden, -ASI_MOTION_GYRO_MAX_MDPS, ASI_MOTION_GYRO_MAX_MDPS);
        }
        out_sample->accel_valid = true;
        out_sample->gyro_valid  = true;
        st->packets_decoded++;
        return ASI_OK;
    }

    st->decode_errors++;
    return (len < ASI_ACCEL_RAW12_SIZE) ? ASI_ERR_LENGTH : ASI_ERR_PROTO;
}

bool asi_motion_should_report_accel(const asi_motion_state_t *st,
                                    const int32_t accel_mg[3])
{
    uint32_t max_delta = 0u;

    if (!st || !accel_mg) {
        return false;
    }
    if (!asi_motion_reporting_enabled(st->accel_reporting_state) ||
        st->accel_power_state != ASI_SENSOR_POWER_D0_FULL) {
        return false;
    }
    if (!st->accel_have_sample || st->accel_sensor_state != ASI_SENSOR_STATE_READY) {
        return true;
    }

    for (size_t ax = 0u; ax < 3u; ++ax) {
        int32_t clamped = asi_clamp_i32(accel_mg[ax], -ASI_MOTION_ACCEL_MAX_MG,
                                        ASI_MOTION_ACCEL_MAX_MG);
        uint32_t d = asi_abs_diff_i32(clamped, st->accel_last_mg[ax]);
        if (d > max_delta) {
            max_delta = d;
        }
    }
    if (st->accel_change_sens_mg == 0u) {
        return max_delta > 0u;
    }
    return max_delta >= (uint32_t)st->accel_change_sens_mg;
}

bool asi_motion_should_report_gyro(const asi_motion_state_t *st,
                                   const int32_t gyro_mdps[3])
{
    uint32_t max_delta = 0u;

    if (!st || !gyro_mdps) {
        return false;
    }
    if (!asi_motion_reporting_enabled(st->gyro_reporting_state) ||
        st->gyro_power_state != ASI_SENSOR_POWER_D0_FULL) {
        return false;
    }
    if (!st->gyro_have_sample || st->gyro_sensor_state != ASI_SENSOR_STATE_READY) {
        return true;
    }

    for (size_t ax = 0u; ax < 3u; ++ax) {
        int32_t clamped = asi_clamp_i32(gyro_mdps[ax], -ASI_MOTION_GYRO_MAX_MDPS,
                                        ASI_MOTION_GYRO_MAX_MDPS);
        uint32_t d = asi_abs_diff_i32(clamped, st->gyro_last_mdps[ax]);
        if (d > max_delta) {
            max_delta = d;
        }
    }
    if (st->gyro_change_sens_mdps == 0u) {
        return max_delta > 0u;
    }
    return max_delta >= (uint32_t)st->gyro_change_sens_mdps;
}

asi_status_t asi_motion_build_accel_input(
    asi_motion_state_t *st,
    const int32_t accel_mg[3],
    bool valid,
    uint8_t event_type,
    uint8_t out_report[ASI_MOTION_ACCEL_INPUT_REPORT_SIZE],
    size_t *out_len)
{
    uint8_t ev = (event_type >= ASI_SENSOR_EVENT_UNKNOWN &&
                  event_type <= ASI_SENSOR_EVENT_CHANGE_SENSITIVITY)
                     ? event_type
                     : ASI_SENSOR_EVENT_DATA_UPDATED;

    if (!st || !out_report || (valid && !accel_mg)) {
        return ASI_ERR_ARG;
    }

    asi_memzero(out_report, ASI_MOTION_ACCEL_INPUT_REPORT_SIZE);
    out_report[0] = ASI_MOTION_ACCEL_REPORT_ID;
    out_report[2] = ev;

    if (!valid) {
        st->accel_sensor_state = ASI_SENSOR_STATE_NOT_AVAILABLE;
        out_report[1] = ASI_SENSOR_STATE_NOT_AVAILABLE;
    } else {
        st->accel_sensor_state = ASI_SENSOR_STATE_READY;
        st->accel_have_sample  = true;
        out_report[1] = ASI_SENSOR_STATE_READY;
        for (size_t ax = 0u; ax < 3u; ++ax) {
            int32_t clamped = asi_clamp_i32(accel_mg[ax], -ASI_MOTION_ACCEL_MAX_MG,
                                            ASI_MOTION_ACCEL_MAX_MG);
            st->accel_last_mg[ax] = clamped;
            asi_put_le32(out_report + 3u + ax * 4u, (uint32_t)clamped);
        }
    }

    if (out_len) {
        *out_len = ASI_MOTION_ACCEL_INPUT_REPORT_SIZE;
    }
    return ASI_OK;
}

asi_status_t asi_motion_build_gyro_input(
    asi_motion_state_t *st,
    const int32_t gyro_mdps[3],
    bool valid,
    uint8_t event_type,
    uint8_t out_report[ASI_MOTION_GYRO_INPUT_REPORT_SIZE],
    size_t *out_len)
{
    uint8_t ev = (event_type >= ASI_SENSOR_EVENT_UNKNOWN &&
                  event_type <= ASI_SENSOR_EVENT_CHANGE_SENSITIVITY)
                     ? event_type
                     : ASI_SENSOR_EVENT_DATA_UPDATED;

    if (!st || !out_report || (valid && !gyro_mdps)) {
        return ASI_ERR_ARG;
    }

    asi_memzero(out_report, ASI_MOTION_GYRO_INPUT_REPORT_SIZE);
    out_report[0] = ASI_MOTION_GYRO_REPORT_ID;
    out_report[2] = ev;

    if (!valid) {
        st->gyro_sensor_state = ASI_SENSOR_STATE_NOT_AVAILABLE;
        out_report[1] = ASI_SENSOR_STATE_NOT_AVAILABLE;
    } else {
        st->gyro_sensor_state = ASI_SENSOR_STATE_READY;
        st->gyro_have_sample  = true;
        out_report[1] = ASI_SENSOR_STATE_READY;
        for (size_t ax = 0u; ax < 3u; ++ax) {
            int32_t clamped = asi_clamp_i32(gyro_mdps[ax], -ASI_MOTION_GYRO_MAX_MDPS,
                                            ASI_MOTION_GYRO_MAX_MDPS);
            st->gyro_last_mdps[ax] = clamped;
            asi_put_le32(out_report + 3u + ax * 4u, (uint32_t)clamped);
        }
    }

    if (out_len) {
        *out_len = ASI_MOTION_GYRO_INPUT_REPORT_SIZE;
    }
    return ASI_OK;
}

/* ==========================================================================
 * Native SPU/SMC ALS & Lid Telemetry Arbitration (with 0xF4008000 Fallback)
 * ========================================================================== */

asi_status_t asi_sensor_decode_stm_als_lid(const uint8_t *payload,
                                           size_t len,
                                           bool *out_is_als,
                                           uint32_t *out_als_lux,
                                           bool *out_is_lid,
                                           bool *out_lid_closed)
{
    if (!payload || len < 1u) {
        return ASI_ERR_ARG;
    }

    if (out_is_als) {
        *out_is_als = false;
    }
    if (out_is_lid) {
        *out_is_lid = false;
    }

    if (payload[0] == ASI_STM_SPU_REPORT_ALS_ID) {
        uint32_t lux;
        if (len < 5u) {
            return ASI_ERR_LENGTH;
        }
        lux = asi_get_le32(payload + 1u);
        if (lux != ASI_SENSOR_VALUE_INVALID && lux > ASI_SENSOR_ALS_MAX_LUX) {
            lux = ASI_SENSOR_ALS_MAX_LUX;
        }
        if (out_is_als) {
            *out_is_als = true;
        }
        if (out_als_lux) {
            *out_als_lux = lux;
        }
        return ASI_OK;
    }

    if (payload[0] == ASI_STM_SPU_REPORT_LID_ID) {
        if (len < 2u) {
            return ASI_ERR_LENGTH;
        }
        if (out_is_lid) {
            *out_is_lid = true;
        }
        if (out_lid_closed) {
            *out_lid_closed = (payload[1] != 0u);
        }
        return ASI_OK;
    }

    return ASI_ERR_PROTO;
}

void asi_sensor_arbitrate_telemetry(const asi_sensor_arb_input_t *in,
                                    asi_sensor_arb_result_t *out)
{
    bool el2_als_ok;
    bool spu_als_ok;
    bool smc_als_ok;
    bool el2_lid_ok;

    if (!out) {
        return;
    }
    asi_memzero(out, sizeof(*out));
    out->als_lux    = ASI_SENSOR_VALUE_INVALID;
    out->als_source = ASI_SENSOR_SRC_NONE;
    out->lid_source = ASI_SENSOR_SRC_NONE;
    out->hinge_ddeg = ASI_SENSOR_VALUE_INVALID;

    if (!in) {
        return;
    }

    spu_als_ok = in->spu_als_valid && (in->spu_als_lux != ASI_SENSOR_VALUE_INVALID);
    smc_als_ok = in->smc_als_valid && (in->smc_als_lux != ASI_SENSOR_VALUE_INVALID);
    el2_als_ok = (in->el2_als_lux != ASI_SENSOR_VALUE_INVALID);
    el2_lid_ok = (in->el2_lid_raw != ASI_SENSOR_VALUE_INVALID);

    if (in->prefer_native) {
        if (spu_als_ok) {
            out->als_lux    = (in->spu_als_lux > ASI_SENSOR_ALS_MAX_LUX)
                                  ? ASI_SENSOR_ALS_MAX_LUX
                                  : in->spu_als_lux;
            out->als_source = ASI_SENSOR_SRC_SPU_NATIVE;
        } else if (smc_als_ok) {
            out->als_lux    = (in->smc_als_lux > ASI_SENSOR_ALS_MAX_LUX)
                                  ? ASI_SENSOR_ALS_MAX_LUX
                                  : in->smc_als_lux;
            out->als_source = ASI_SENSOR_SRC_SMC_NATIVE;
        } else if (el2_als_ok) {
            out->als_lux    = (in->el2_als_lux > ASI_SENSOR_ALS_MAX_LUX)
                                  ? ASI_SENSOR_ALS_MAX_LUX
                                  : in->el2_als_lux;
            out->als_source = ASI_SENSOR_SRC_EL2_SHIM;
        }

        if (in->spu_lid_valid) {
            out->lid_valid  = true;
            out->lid_closed = in->spu_lid_closed;
            out->lid_source = ASI_SENSOR_SRC_SPU_NATIVE;
        } else if (in->smc_lid_valid) {
            out->lid_valid  = true;
            out->lid_closed = in->smc_lid_closed;
            out->lid_source = ASI_SENSOR_SRC_SMC_NATIVE;
        } else if (el2_lid_ok) {
            out->lid_valid  = true;
            out->lid_closed = (in->el2_lid_raw != 0u);
            out->lid_source = ASI_SENSOR_SRC_EL2_SHIM;
        }
    } else {
        if (el2_als_ok) {
            out->als_lux    = (in->el2_als_lux > ASI_SENSOR_ALS_MAX_LUX)
                                  ? ASI_SENSOR_ALS_MAX_LUX
                                  : in->el2_als_lux;
            out->als_source = ASI_SENSOR_SRC_EL2_SHIM;
        } else if (spu_als_ok) {
            out->als_lux    = (in->spu_als_lux > ASI_SENSOR_ALS_MAX_LUX)
                                  ? ASI_SENSOR_ALS_MAX_LUX
                                  : in->spu_als_lux;
            out->als_source = ASI_SENSOR_SRC_SPU_NATIVE;
        } else if (smc_als_ok) {
            out->als_lux    = (in->smc_als_lux > ASI_SENSOR_ALS_MAX_LUX)
                                  ? ASI_SENSOR_ALS_MAX_LUX
                                  : in->smc_als_lux;
            out->als_source = ASI_SENSOR_SRC_SMC_NATIVE;
        }

        if (el2_lid_ok) {
            out->lid_valid  = true;
            out->lid_closed = (in->el2_lid_raw != 0u);
            out->lid_source = ASI_SENSOR_SRC_EL2_SHIM;
        } else if (in->spu_lid_valid) {
            out->lid_valid  = true;
            out->lid_closed = in->spu_lid_closed;
            out->lid_source = ASI_SENSOR_SRC_SPU_NATIVE;
        } else if (in->smc_lid_valid) {
            out->lid_valid  = true;
            out->lid_closed = in->smc_lid_closed;
            out->lid_source = ASI_SENSOR_SRC_SMC_NATIVE;
        }
    }

    if (in->el2_hinge_ddeg != ASI_SENSOR_VALUE_INVALID) {
        out->hinge_ddeg = (in->el2_hinge_ddeg > ASI_SENSOR_HINGE_MAX_DDEG)
                              ? ASI_SENSOR_HINGE_MAX_DDEG
                              : in->el2_hinge_ddeg;
    }
}

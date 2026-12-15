/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon SMC RTKit v12 Core Protocol, Battery Telemetry, Lid Switch,
 * Thermal Sensors, and Dual-Fan PID Controller with Fail-Safe Max-RPM Override.
 *
 * Pure freestanding C11 (zero libc, zero Windows headers, zero FPU/NEON ops).
 */

#include "apple_smc_core.h"

#define SMC_MAX_RECV_POLLS 128u
#define SMC_MAX_DRAIN_MSGS 32u

/* ==========================================================================
 * Freestanding Byte & Endian Helpers
 * ========================================================================== */

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) |
           ((uint64_t)rd_le32(p + 4) << 32);
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void zero_bytes(void *ptr, size_t len)
{
    uint8_t *p = (uint8_t *)ptr;
    for (size_t i = 0u; i < len; i++) {
        p[i] = 0u;
    }
}

void apple_smc_fourcc_to_str(uint32_t key, char out[5])
{
    if (out == NULL) {
        return;
    }
    out[0] = (char)((key >> 24) & 0xFFu);
    out[1] = (char)((key >> 16) & 0xFFu);
    out[2] = (char)((key >> 8) & 0xFFu);
    out[3] = (char)(key & 0xFFu);
    out[4] = '\0';
}

/* ==========================================================================
 * Pure-Integer Fixed-Point & IEEE-754 Float32 Codecs (Kernel-Safe, No FPU)
 * ========================================================================== */

bool apple_smc_decode_sp78_dc(const uint8_t bytes[2], int32_t *out_deci_c)
{
    if (bytes == NULL || out_deci_c == NULL) {
        return false;
    }
    /* sp78: big-endian signed 8.8 fixed point */
    int16_t raw = (int16_t)(((uint16_t)bytes[0] << 8) | (uint16_t)bytes[1]);
    /* Scale by 10 / 256 with rounding toward nearest */
    int32_t scaled = (int32_t)raw * 10;
    if (scaled >= 0) {
        *out_deci_c = (scaled + 128) / 256;
    } else {
        *out_deci_c = (scaled - 128) / 256;
    }
    return true;
}

static bool decode_ieee754_f32_scaled(const uint8_t bytes[4], uint32_t scale, int32_t *out_val)
{
    if (bytes == NULL || out_val == NULL) {
        return false;
    }
    uint32_t bits = rd_le32(bytes);
    uint32_t sign = (bits >> 31) & 1u;
    uint32_t exp_raw = (bits >> 23) & 0xFFu;
    uint32_t frac = bits & 0x7FFFFFu;

    /* Reject NaN and Infinity */
    if (exp_raw == 0xFFu) {
        return false;
    }
    /* Zero or subnormal -> 0 */
    if (exp_raw == 0u) {
        *out_val = 0;
        return true;
    }

    int32_t exp = (int32_t)exp_raw - 127;
    uint64_t mant = (1ULL << 23) | (uint64_t)frac;
    uint64_t num = mant * (uint64_t)scale;
    int32_t shift = 23 - exp;

    uint64_t mag = 0ULL;
    if (shift >= 64) {
        mag = 0ULL;
    } else if (shift > 0) {
        uint64_t half = 1ULL << (uint32_t)(shift - 1);
        mag = (num + half) >> (uint32_t)shift;
    } else if (shift == 0) {
        mag = num;
    } else {
        int32_t lshift = -shift;
        if (lshift > 20) {
            return false; /* Overflow for thermal / RPM ranges */
        }
        mag = num << (uint32_t)lshift;
    }

    if (mag > 0x7FFFFFFFULL) {
        return false;
    }
    *out_val = sign ? -(int32_t)mag : (int32_t)mag;
    return true;
}

bool apple_smc_decode_flt_dc(const uint8_t bytes[4], int32_t *out_deci_c)
{
    return decode_ieee754_f32_scaled(bytes, 10u, out_deci_c);
}

bool apple_smc_decode_flt_u32(const uint8_t bytes[4], uint32_t *out_val)
{
    if (out_val == NULL) {
        return false;
    }
    int32_t v = 0;
    if (!decode_ieee754_f32_scaled(bytes, 1u, &v) || v < 0) {
        return false;
    }
    *out_val = (uint32_t)v;
    return true;
}

void apple_smc_encode_flt_u32(uint32_t val, uint8_t out_bytes[4])
{
    if (out_bytes == NULL) {
        return;
    }
    if (val == 0u) {
        wr_le32(out_bytes, 0u);
        return;
    }
    uint32_t msb = 31u;
    while (msb > 0u && ((val >> msb) & 1u) == 0u) {
        msb--;
    }
    uint32_t exp = 127u + msb;
    uint32_t mant = 0u;
    if (msb <= 23u) {
        mant = (val << (23u - msb)) & 0x7FFFFFu;
    } else {
        uint32_t rshift = msb - 23u;
        mant = (val >> rshift) & 0x7FFFFFu;
    }
    uint32_t bits = (exp << 23) | mant;
    wr_le32(out_bytes, bits);
}

uint32_t apple_smc_dc_to_deci_kelvin(int32_t deci_c)
{
    int64_t dk = (int64_t)deci_c + 2732LL;
    if (dk <= 0LL) {
        return 0u;
    }
    if (dk > (int64_t)UINT32_MAX) {
        return UINT32_MAX;
    }
    return (uint32_t)dk;
}

static int32_t smc_ema_step_dc(int32_t ema_dc, int32_t raw_dc)
{
    /*
     * 1/4-weight integer EMA with rounding strictly toward raw_dc so fixed-point
     * truncation NEVER stalls 0.1 C below a sustained target (e.g. 124.9 -> 125.0 C)
     * in either the heating or cooling direction.
     */
    if (raw_dc == ema_dc) {
        return ema_dc;
    }
    int64_t sum = (3LL * (int64_t)ema_dc) + (int64_t)raw_dc;
    if (raw_dc > ema_dc) {
        /* ceil(sum / 4) -> guaranteed >= ema_dc + 1 */
        return (int32_t)((sum >= 0LL) ? ((sum + 3LL) / 4LL) : (sum / 4LL));
    }
    /* floor(sum / 4) -> guaranteed <= ema_dc - 1 */
    return (int32_t)((sum >= 0LL) ? (sum / 4LL) : ((sum - 3LL) / 4LL));
}

void apple_thermal_acpi_filter_init(apple_thermal_acpi_filter_t *flt)
{
    if (flt == NULL) {
        return;
    }
    flt->ema_deci_c     = 0;
    flt->last_raw_dc    = 0;
    flt->last_output_dk = APPLE_THERMAL_ACPI_MIN_DK;
    flt->crit_streak    = 0u;
    flt->seeded         = false;
}

uint32_t apple_thermal_filter_acpi_dk(apple_thermal_acpi_filter_t *flt, int32_t raw_dc)
{
    if (raw_dc < APPLE_THERMAL_MIN_VALID_DC) {
        raw_dc = APPLE_THERMAL_MIN_VALID_DC;
    } else if (raw_dc > APPLE_THERMAL_MAX_VALID_DC) {
        raw_dc = APPLE_THERMAL_MAX_VALID_DC;
    }

    if (flt == NULL) {
        uint32_t dk = apple_smc_dc_to_deci_kelvin(raw_dc);
        if (dk < APPLE_THERMAL_ACPI_MIN_DK) {
            dk = APPLE_THERMAL_ACPI_MIN_DK;
        } else if (dk > APPLE_THERMAL_ACPI_SAFE_CAP_DK) {
            dk = APPLE_THERMAL_ACPI_SAFE_CAP_DK;
        }
        return dk;
    }

    if (!flt->seeded) {
        flt->ema_deci_c = raw_dc;
        flt->seeded = true;
    } else {
        flt->ema_deci_c = smc_ema_step_dc(flt->ema_deci_c, raw_dc);
    }
    flt->last_raw_dc = raw_dc;

    if (raw_dc >= APPLE_THERMAL_ACPI_CRIT_DC) {
        if (flt->crit_streak < UINT32_MAX) {
            flt->crit_streak++;
        }
    } else {
        flt->crit_streak = 0u;
    }

    /*
     * Once sustained critical runaway is confirmed (>= 5 consecutive samples
     * >= 120.0 C), emit max(ema_deci_c, raw_dc) so _HOT/_CRT trip promptly even
     * while the 1/4 EMA is still catching up from a rapid ramp.
     */
    int32_t report_dc = flt->ema_deci_c;
    if (flt->crit_streak >= APPLE_THERMAL_ACPI_CRIT_SAMPLES && raw_dc > report_dc) {
        report_dc = raw_dc;
    }

    uint32_t dk = apple_smc_dc_to_deci_kelvin(report_dc);
    if (dk < APPLE_THERMAL_ACPI_MIN_DK) {
        dk = APPLE_THERMAL_ACPI_MIN_DK;
    }
    if (flt->crit_streak >= APPLE_THERMAL_ACPI_CRIT_SAMPLES) {
        if (dk > APPLE_THERMAL_ACPI_MAX_DK) {
            dk = APPLE_THERMAL_ACPI_MAX_DK;
        }
    } else {
        if (dk > APPLE_THERMAL_ACPI_SAFE_CAP_DK) {
            dk = APPLE_THERMAL_ACPI_SAFE_CAP_DK;
        }
    }
    flt->last_output_dk = dk;
    return dk;
}

uint32_t apple_thermal_filter_get_acpi_dk(const apple_thermal_acpi_filter_t *flt)
{
    if (flt == NULL || !flt->seeded) {
        return APPLE_THERMAL_ACPI_MIN_DK;
    }
    return flt->last_output_dk;
}

/* ==========================================================================
 * RTKit System Endpoint Servicing & Async Notification Dispatch
 * (Prevents RTKit IOP firmware stalls during warm attach & runtime)
 * ========================================================================== */

bool apple_smc_decode_lid_notification(uint32_t note, bool *out_lid_closed)
{
    uint32_t prefix  = (note >> 16) & 0xFFFFu;
    uint32_t subtype = (note >> 8) & 0xFFu;

    /* Real Apple Silicon SMC emits 0x7203xxxx (SMC_EV_LID) for Hall lid switch.
     * Preserve legacy 0x720100xx (subtype 0x00) decoding for existing callers/tests
     * while never misclassifying 0x720106xx (BTN_TOUCHID) as a lid transition. */
    if (prefix == APPLE_SMC_NOTE_LID_EVENT_PREFIX ||
        (prefix == APPLE_SMC_NOTE_LID_PREFIX && subtype == 0u)) {
        if (out_lid_closed != NULL) {
            *out_lid_closed = ((note & 0xFFu) != 0u);
        }
        return true;
    }
    return false;
}

bool apple_smc_decode_btn_notification(uint32_t note, uint8_t *out_subtype, bool *out_pressed)
{
    uint32_t prefix  = (note >> 16) & 0xFFFFu;
    uint32_t subtype = (note >> 8) & 0xFFu;

    if (prefix == APPLE_SMC_NOTE_BTN_PREFIX && subtype != 0u) {
        if (out_subtype != NULL) {
            *out_subtype = (uint8_t)subtype;
        }
        if (out_pressed != NULL) {
            *out_pressed = ((note & 0xFFu) != 0u);
        }
        return true;
    }
    return false;
}

static void smc_dispatch_notification(apple_smc_dev_t *smc, uint32_t note)
{
    smc->last_notification = note;
    smc->notification_count++;

    bool lid_closed = false;
    uint8_t btn_subtype = 0u;
    bool btn_pressed = false;
    if (apple_smc_decode_lid_notification(note, &lid_closed)) {
        smc->lid_closed = lid_closed;
        smc->lid_valid = true;
    } else if (apple_smc_decode_btn_notification(note, &btn_subtype, &btn_pressed)) {
        if (btn_subtype == APPLE_SMC_BTN_TOUCHID || btn_subtype == APPLE_SMC_BTN_POWER) {
            smc->pwrbtn_pressed = btn_pressed;
            smc->pwrbtn_valid = true;
            if (btn_pressed) {
                smc->pwrbtn_press_count++;
            }
        }
    }

    if (smc->ops.on_notification != NULL) {
        smc->ops.on_notification(smc->ops.ctx, note);
    }
}

static apple_smc_status_t smc_service_rtkit_sys_msg(apple_smc_dev_t *smc,
                                                    uint8_t ep,
                                                    uint64_t rx)
{
    uint32_t msg_type = (uint32_t)((rx >> APPLE_RTKIT_MSG_TYPE_SHIFT) & APPLE_RTKIT_MSG_TYPE_MASK);

    if (ep == APPLE_RTKIT_EP_CRASHLOG && msg_type == APPLE_RTKIT_MSG_BUF_REQ) {
        smc->rtkit_crashed = true;
        return APPLE_SMC_ERR_IO;
    }

    if (ep == APPLE_RTKIT_EP_SYSLOG && msg_type == APPLE_RTKIT_MSG_SYSLOG_LOG) {
        /* RTKit IOP blocks if SYSLOG ring entries are not echoed back */
        if (smc->ops.send_msg(smc->ops.ctx, ep, rx) != 0) {
            return APPLE_SMC_ERR_IO;
        }
        smc->rtkit_sys_acks++;
        return APPLE_SMC_OK;
    }

    if (ep == APPLE_RTKIT_EP_IOREPORT &&
        (msg_type == APPLE_RTKIT_MSG_IOREPORT_ACK8 ||
         msg_type == APPLE_RTKIT_MSG_IOREPORT_ACKC)) {
        if (smc->ops.send_msg(smc->ops.ctx, ep, rx) != 0) {
            return APPLE_SMC_ERR_IO;
        }
        smc->rtkit_sys_acks++;
        return APPLE_SMC_OK;
    }

    if (ep == APPLE_RTKIT_EP_OSLOG) {
        uint32_t oslog_type = (uint32_t)((rx >> APPLE_RTKIT_OSLOG_TYPE_SHIFT) & 0xFFu);
        if (oslog_type == APPLE_RTKIT_OSLOG_INIT_V12) {
            uint64_t ack = (uint64_t)APPLE_RTKIT_OSLOG_ACK_V12 << APPLE_RTKIT_OSLOG_TYPE_SHIFT;
            if (smc->ops.send_msg(smc->ops.ctx, ep, ack) != 0) {
                return APPLE_SMC_ERR_IO;
            }
            smc->rtkit_sys_acks++;
            return APPLE_SMC_OK;
        }
        if (msg_type == APPLE_RTKIT_MSG_OSLOG_INIT) {
            uint64_t ack = (uint64_t)APPLE_RTKIT_MSG_OSLOG_ACK << APPLE_RTKIT_MSG_TYPE_SHIFT;
            if (smc->ops.send_msg(smc->ops.ctx, ep, ack) != 0) {
                return APPLE_SMC_ERR_IO;
            }
            smc->rtkit_sys_acks++;
            return APPLE_SMC_OK;
        }
    }

    return APPLE_SMC_OK;
}

/* ==========================================================================
 * Core RTKit SMC Command Transaction Engine
 * ========================================================================== */

static apple_smc_status_t smc_exec_cmd(apple_smc_dev_t *smc,
                                       uint64_t msg_base,
                                       uint64_t *out_reply)
{
    if (smc->rtkit_crashed) {
        return APPLE_SMC_ERR_IO;
    }

    uint8_t msg_id = (uint8_t)(smc->next_msg_id++ & 0x0Fu);
    uint64_t tx_msg = msg_base | (((uint64_t)msg_id << APPLE_SMC_MSG_ID_SHIFT) & APPLE_SMC_MSG_ID_MASK);

    if (smc->ops.send_msg(smc->ops.ctx, APPLE_SMC_ENDPOINT, tx_msg) != 0) {
        return APPLE_SMC_ERR_IO;
    }

    for (uint32_t poll = 0u; poll < SMC_MAX_RECV_POLLS; poll++) {
        uint8_t ep = 0u;
        uint64_t rx = 0ULL;
        int rc = smc->ops.recv_msg(smc->ops.ctx, &ep, &rx);
        if (rc < 0) {
            return APPLE_SMC_ERR_IO;
        }
        if (rc == 0) {
            if (smc->ops.udelay != NULL) {
                smc->ops.udelay(smc->ops.ctx, 10u);
            }
            continue;
        }
        if (ep != APPLE_SMC_ENDPOINT) {
            apple_smc_status_t sys_st = smc_service_rtkit_sys_msg(smc, ep, rx);
            if (sys_st != APPLE_SMC_OK) {
                return sys_st;
            }
            continue;
        }

        uint8_t res_code = (uint8_t)(rx & APPLE_SMC_RESULT_CODE_MASK);
        if (res_code == APPLE_SMC_CMD_NOTIFICATION) {
            uint32_t note = (uint32_t)(rx >> APPLE_SMC_RESULT_VALUE_SHIFT);
            smc_dispatch_notification(smc, note);
            continue;
        }

        uint8_t rx_id = (uint8_t)((rx & APPLE_SMC_RESULT_ID_MASK) >> APPLE_SMC_RESULT_ID_SHIFT);
        if (rx_id != msg_id) {
            /* Discard stale reply from an earlier timed-out command so FIFO stays in sync */
            continue;
        }

        if (out_reply != NULL) {
            *out_reply = rx;
        }

        if (res_code != 0u) {
            /* Apple SMC error 0x84 = key not found */
            if (res_code == 0x84u) {
                return APPLE_SMC_ERR_KEY_NOT_FND;
            }
            return APPLE_SMC_ERR_PROTO;
        }
        return APPLE_SMC_OK;
    }

    return APPLE_SMC_ERR_TIMEOUT;
}

static apple_smc_status_t smc_send_initialize(apple_smc_dev_t *smc)
{
    uint8_t id = (uint8_t)(smc->next_msg_id++ & 0x0Fu);
    uint64_t init_msg = (uint64_t)APPLE_SMC_CMD_INITIALIZE |
                        (((uint64_t)id << APPLE_SMC_MSG_ID_SHIFT) & APPLE_SMC_MSG_ID_MASK);

    if (smc->ops.send_msg(smc->ops.ctx, APPLE_SMC_ENDPOINT, init_msg) != 0) {
        return APPLE_SMC_ERR_IO;
    }

    for (uint32_t poll = 0u; poll < SMC_MAX_RECV_POLLS; poll++) {
        uint8_t ep = 0u;
        uint64_t rx = 0ULL;
        int rc = smc->ops.recv_msg(smc->ops.ctx, &ep, &rx);
        if (rc < 0) {
            return APPLE_SMC_ERR_IO;
        }
        if (rc == 0) {
            if (smc->ops.udelay != NULL) {
                smc->ops.udelay(smc->ops.ctx, 10u);
            }
            continue;
        }
        if (ep != APPLE_SMC_ENDPOINT) {
            apple_smc_status_t sys_st = smc_service_rtkit_sys_msg(smc, ep, rx);
            if (sys_st != APPLE_SMC_OK) {
                return sys_st;
            }
            continue;
        }
        /* Filter async SMC notifications so they are NEVER mistaken for shmem_addr */
        if ((uint8_t)(rx & APPLE_SMC_RESULT_CODE_MASK) == APPLE_SMC_CMD_NOTIFICATION) {
            uint32_t note = (uint32_t)(rx >> APPLE_SMC_RESULT_VALUE_SHIFT);
            smc_dispatch_notification(smc, note);
            continue;
        }
        if (rx < 0x100000000ULL) {
            /* Reject zero or small SMCResult error codes (e.g. 0x80..0xFF) as shmem PA */
            return APPLE_SMC_ERR_PROTO;
        }
        smc->shmem_addr = rx;
        smc->initialized = true;
        return APPLE_SMC_OK;
    }

    return APPLE_SMC_ERR_TIMEOUT;
}

apple_smc_status_t apple_smc_init(apple_smc_dev_t *smc, const apple_smc_transport_ops_t *ops)
{
    if (smc == NULL || ops == NULL ||
        ops->send_msg == NULL || ops->recv_msg == NULL ||
        ops->shmem_read == NULL || ops->shmem_write == NULL) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    zero_bytes(smc, sizeof(*smc));
    smc->ops = *ops;
    return smc_send_initialize(smc);
}

apple_smc_status_t apple_smc_attach_running(apple_smc_dev_t *smc,
                                            const apple_smc_transport_ops_t *ops,
                                            uint64_t known_shmem_addr)
{
    if (smc == NULL || ops == NULL ||
        ops->send_msg == NULL || ops->recv_msg == NULL ||
        ops->shmem_read == NULL || ops->shmem_write == NULL) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    zero_bytes(smc, sizeof(*smc));
    smc->ops = *ops;
    smc->warm_attached = true;

    /* 1. Drain any stale messages queued while bootloader (m1n1) owned SMC RTKit.
     *    Acknowledge SYSLOG/IOREPORT/OSLOG so SMC IOP firmware never blocks. */
    for (uint32_t d = 0u; d < SMC_MAX_DRAIN_MSGS; d++) {
        uint8_t ep = 0u;
        uint64_t rx = 0ULL;
        int rc = smc->ops.recv_msg(smc->ops.ctx, &ep, &rx);
        if (rc < 0) {
            return APPLE_SMC_ERR_IO;
        }
        if (rc == 0) {
            break;
        }
        if (ep != APPLE_SMC_ENDPOINT) {
            apple_smc_status_t sys_st = smc_service_rtkit_sys_msg(smc, ep, rx);
            if (sys_st != APPLE_SMC_OK) {
                return sys_st;
            }
        } else if ((uint8_t)(rx & APPLE_SMC_RESULT_CODE_MASK) == APPLE_SMC_CMD_NOTIFICATION) {
            uint32_t note = (uint32_t)(rx >> APPLE_SMC_RESULT_VALUE_SHIFT);
            smc_dispatch_notification(smc, note);
        }
    }

    /* 2. If SRAM address is already known (e.g., from EL2 sensor page / ACPI / IODT),
     *    probe SMC liveness directly without issuing CMD_INITIALIZE or disturbing m1n1 state.
     *    Start next_msg_id at 1 (m1n1 used ID=0 for SMC_INITIALIZE; see m1n1 fw/smc.py). */
    if (known_shmem_addr != 0ULL) {
        smc->next_msg_id = 1u;
        smc->shmem_addr = known_shmem_addr;
        smc->initialized = true;

        uint8_t probe_buf[4] = { 0u, 0u, 0u, 0u };
        size_t probe_len = 0u;
        apple_smc_status_t st = apple_smc_read_key(smc, APPLE_SMC_KEY_NKEY,
                                                   probe_buf, sizeof(probe_buf), &probe_len);
        if (st == APPLE_SMC_OK || st == APPLE_SMC_ERR_KEY_NOT_FND) {
            return APPLE_SMC_OK;
        }
        smc->initialized = false;
        return st;
    }

    /* 3. Otherwise issue idempotent CMD_INITIALIZE (does NOT reset SMC ASC/MTP GPIO). */
    return smc_send_initialize(smc);
}

static apple_smc_status_t smc_issue_get_key_info_only(apple_smc_dev_t *smc, uint32_t key)
{
    uint64_t msg = (uint64_t)APPLE_SMC_CMD_GET_KEY_INFO |
                   ((uint64_t)key << APPLE_SMC_MSG_KEY_SHIFT);
    uint64_t reply = 0ULL;
    return smc_exec_cmd(smc, msg, &reply);
}

static bool smc_raw_matches_sig(const uint8_t raw[6], uint8_t exp_size, uint32_t exp_type)
{
    return (raw[0] == exp_size && rd_be32(&raw[1]) == exp_type);
}

apple_smc_status_t apple_smc_resolve_shmem_in_window(apple_smc_dev_t *smc,
                                                     uint64_t sram_base,
                                                     size_t sram_size)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (sram_base == 0ULL || sram_size < 6u) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    /* Fast path: check current smc->shmem_addr (usually offset 0) with GET_KEY_INFO(#KEY) */
    apple_smc_status_t st = smc_issue_get_key_info_only(smc, APPLE_SMC_KEY_NKEY);
    if (st != APPLE_SMC_OK) {
        return st;
    }

    if (smc->shmem_addr >= sram_base &&
        (smc->shmem_addr - sram_base) <= (uint64_t)(sram_size - 6u)) {
        uint8_t cur[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
        if (smc->ops.shmem_read(smc->ops.ctx, smc->shmem_addr, cur, sizeof(cur)) == 0 &&
            smc_raw_matches_sig(cur, 4u, APPLE_SMC_TYPE_UI32)) {
            return APPLE_SMC_OK;
        }
    }

    /*
     * Current offset did not hold [0x04, 'u', 'i', '3', '2', flags].
     * Scan [sram_base, sram_base + sram_size) in 64-byte chunks (4-byte aligned offsets)
     * and confirm any candidate by issuing a second GET_KEY_INFO on a distinct non-ui32 key.
     */
    static const struct {
        uint32_t key;
        uint8_t  size;
        uint32_t type;
    } confirm_probes[3] = {
        { APPLE_SMC_KEY_MSLD, 1u, APPLE_SMC_TYPE_UI8  },
        { APPLE_SMC_KEY_FNUM, 1u, APPLE_SMC_TYPE_UI8  },
        { APPLE_SMC_KEY_B0AV, 2u, APPLE_SMC_TYPE_UI16 }
    };

    uint8_t chunk[64];
    for (size_t base_off = 0u; base_off + 6u <= sram_size; base_off += 56u) {
        size_t chunk_len = sram_size - base_off;
        if (chunk_len > sizeof(chunk)) {
            chunk_len = sizeof(chunk);
        }
        if (smc->ops.shmem_read(smc->ops.ctx, sram_base + (uint64_t)base_off,
                                chunk, chunk_len) != 0) {
            return APPLE_SMC_ERR_IO;
        }

        for (size_t i = 0u; i + 6u <= chunk_len; i += 4u) {
            if (!smc_raw_matches_sig(&chunk[i], 4u, APPLE_SMC_TYPE_UI32)) {
                continue;
            }
            uint64_t cand_pa = sram_base + (uint64_t)(base_off + i);
            bool verified = false;
            bool probe_ran = false;

            for (size_t p = 0u; p < 3u; p++) {
                apple_smc_status_t pst = smc_issue_get_key_info_only(smc, confirm_probes[p].key);
                if (pst == APPLE_SMC_ERR_KEY_NOT_FND) {
                    continue;
                }
                if (pst != APPLE_SMC_OK) {
                    return pst;
                }
                probe_ran = true;
                uint8_t verify_raw[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
                if (smc->ops.shmem_read(smc->ops.ctx, cand_pa, verify_raw, sizeof(verify_raw)) == 0 &&
                    smc_raw_matches_sig(verify_raw, confirm_probes[p].size, confirm_probes[p].type)) {
                    verified = true;
                    break;
                }
                /* Re-issue #KEY before continuing scan so remaining SRAM matches #KEY */
                (void)smc_issue_get_key_info_only(smc, APPLE_SMC_KEY_NKEY);
                break;
            }

            if (verified || !probe_ran) {
                smc->shmem_addr = cand_pa;
                return APPLE_SMC_OK;
            }
        }
    }

    return APPLE_SMC_ERR_BAD_DATA;
}

apple_smc_status_t apple_smc_get_key_info(apple_smc_dev_t *smc,
                                          uint32_t key,
                                          apple_smc_key_info_t *out_info)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (out_info == NULL) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    uint64_t msg = (uint64_t)APPLE_SMC_CMD_GET_KEY_INFO |
                   ((uint64_t)key << APPLE_SMC_MSG_KEY_SHIFT);
    uint64_t reply = 0ULL;
    apple_smc_status_t st = smc_exec_cmd(smc, msg, &reply);
    if (st != APPLE_SMC_OK) {
        return st;
    }

    /* Key info descriptor (6 bytes) is placed in SMC shared memory */
    uint8_t raw[6];
    if (smc->ops.shmem_read(smc->ops.ctx, smc->shmem_addr, raw, sizeof(raw)) != 0) {
        return APPLE_SMC_ERR_IO;
    }

    out_info->size = raw[0];
    out_info->type_fourcc = rd_be32(&raw[1]);
    out_info->flags = raw[5];
    return APPLE_SMC_OK;
}

apple_smc_status_t apple_smc_read_key(apple_smc_dev_t *smc,
                                      uint32_t key,
                                      void *buf,
                                      size_t buf_len,
                                      size_t *out_read_len)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (buf == NULL || buf_len == 0u || buf_len > APPLE_SMC_MAX_KEY_DATA_LEN) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    uint64_t msg = (uint64_t)APPLE_SMC_CMD_READ_KEY |
                   (((uint64_t)buf_len << APPLE_SMC_MSG_SIZE_SHIFT) & APPLE_SMC_MSG_SIZE_MASK) |
                   ((uint64_t)key << APPLE_SMC_MSG_KEY_SHIFT);

    uint64_t reply = 0ULL;
    apple_smc_status_t st = smc_exec_cmd(smc, msg, &reply);
    if (st != APPLE_SMC_OK) {
        return st;
    }

    uint32_t actual_size = (uint32_t)((reply & APPLE_SMC_RESULT_SIZE_MASK) >>
                                      APPLE_SMC_RESULT_SIZE_SHIFT);
    if (actual_size == 0u) {
        actual_size = (uint32_t)buf_len;
    }
    if (actual_size > buf_len) {
        actual_size = (uint32_t)buf_len;
    }

    if (buf_len <= 4u) {
        /* Apple Silicon SMC returns <= 4-byte reads inline in bits [63:32]
         * based on requested size (verified against m1n1 fw/smc.py & trace_smc.py). */
        uint32_t inline_val = (uint32_t)(reply >> APPLE_SMC_RESULT_VALUE_SHIFT);
        uint8_t tmp[4];
        wr_le32(tmp, inline_val);
        uint8_t *dst = (uint8_t *)buf;
        for (uint32_t i = 0u; i < actual_size; i++) {
            dst[i] = tmp[i];
        }
    } else {
        if (smc->ops.shmem_read(smc->ops.ctx, smc->shmem_addr, buf, actual_size) != 0) {
            return APPLE_SMC_ERR_IO;
        }
    }

    if (out_read_len != NULL) {
        *out_read_len = actual_size;
    }
    return APPLE_SMC_OK;
}

apple_smc_status_t apple_smc_write_key(apple_smc_dev_t *smc,
                                       uint32_t key,
                                       const void *buf,
                                       size_t len)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (buf == NULL || len == 0u || len > APPLE_SMC_MAX_KEY_DATA_LEN) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    if (smc->ops.shmem_write(smc->ops.ctx, smc->shmem_addr, buf, len) != 0) {
        return APPLE_SMC_ERR_IO;
    }

    uint64_t msg = (uint64_t)APPLE_SMC_CMD_WRITE_KEY |
                   (((uint64_t)len << APPLE_SMC_MSG_SIZE_SHIFT) & APPLE_SMC_MSG_SIZE_MASK) |
                   ((uint64_t)key << APPLE_SMC_MSG_KEY_SHIFT);

    return smc_exec_cmd(smc, msg, NULL);
}

/* ==========================================================================
 * Battery & Lid Telemetry (B0AV, B0AC, B0RM, B0FC, B0DC, B0CT, B0ST, CH0C, CH0I, AC-N, MSLD)
 * ========================================================================== */

static apple_smc_status_t smc_read_u8(apple_smc_dev_t *smc, uint32_t key, uint8_t *out)
{
    size_t n = 0u;
    apple_smc_status_t st = apple_smc_read_key(smc, key, out, 1u, &n);
    if (st != APPLE_SMC_OK) {
        return st;
    }
    return (n >= 1u) ? APPLE_SMC_OK : APPLE_SMC_ERR_BAD_DATA;
}

static apple_smc_status_t smc_read_u16(apple_smc_dev_t *smc, uint32_t key, uint16_t *out)
{
    uint8_t b[2];
    size_t n = 0u;
    apple_smc_status_t st = apple_smc_read_key(smc, key, b, sizeof(b), &n);
    if (st != APPLE_SMC_OK) {
        return st;
    }
    if (n < 2u) {
        return APPLE_SMC_ERR_BAD_DATA;
    }
    *out = rd_le16(b);
    return APPLE_SMC_OK;
}

static apple_smc_status_t smc_read_u32(apple_smc_dev_t *smc, uint32_t key, uint32_t *out)
{
    uint8_t b[4] = { 0u, 0u, 0u, 0u };
    size_t n = 0u;
    apple_smc_status_t st = apple_smc_read_key(smc, key, b, sizeof(b), &n);
    if (st == APPLE_SMC_OK && n >= 4u) {
        *out = rd_le32(b);
        return APPLE_SMC_OK;
    }
    if (st == APPLE_SMC_OK) {
        st = APPLE_SMC_ERR_BAD_DATA;
    }
    if (st != APPLE_SMC_ERR_PROTO && st != APPLE_SMC_ERR_BAD_DATA) {
        return st;
    }

    /* Handle narrower 1B/2B variants (e.g. 2B hex_ CH0R on M1/M2 vs 4B on M4) */
    apple_smc_key_info_t info;
    if (apple_smc_get_key_info(smc, key, &info) != APPLE_SMC_OK) {
        return st;
    }
    if (info.size == 0u || info.size > 4u) {
        return APPLE_SMC_ERR_BAD_DATA;
    }
    uint8_t raw[4] = { 0u, 0u, 0u, 0u };
    n = 0u;
    apple_smc_status_t rst = apple_smc_read_key(smc, key, raw, info.size, &n);
    if (rst != APPLE_SMC_OK) {
        return rst;
    }
    if (n < info.size) {
        return APPLE_SMC_ERR_BAD_DATA;
    }
    *out = rd_le32(raw);
    return APPLE_SMC_OK;
}

static apple_smc_status_t smc_read_u64(apple_smc_dev_t *smc, uint32_t key, uint64_t *out)
{
    uint8_t b[8] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    size_t n = 0u;
    apple_smc_status_t st = apple_smc_read_key(smc, key, b, sizeof(b), &n);
    if (st == APPLE_SMC_OK && n >= 8u) {
        *out = rd_le64(b);
        return APPLE_SMC_OK;
    }
    if (st == APPLE_SMC_OK) {
        st = APPLE_SMC_ERR_BAD_DATA;
    }
    if (st != APPLE_SMC_ERR_PROTO && st != APPLE_SMC_ERR_BAD_DATA) {
        return st;
    }

    /* Handle narrower hex_ variants (e.g. 4B CHNC) cleanly without shmem mismatch */
    apple_smc_key_info_t info;
    if (apple_smc_get_key_info(smc, key, &info) != APPLE_SMC_OK) {
        return st;
    }
    if (info.size == 0u || info.size > 8u) {
        return APPLE_SMC_ERR_BAD_DATA;
    }
    uint8_t raw[8] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    n = 0u;
    apple_smc_status_t rst = apple_smc_read_key(smc, key, raw, info.size, &n);
    if (rst != APPLE_SMC_OK) {
        return rst;
    }
    if (n < info.size) {
        return APPLE_SMC_ERR_BAD_DATA;
    }
    *out = rd_le64(raw);
    return APPLE_SMC_OK;
}

static apple_smc_status_t smc_read_flex_u32(apple_smc_dev_t *smc, uint32_t key, uint32_t *out)
{
    uint16_t v16 = 0u;
    apple_smc_status_t st = smc_read_u16(smc, key, &v16);
    if (st == APPLE_SMC_OK) {
        *out = (uint32_t)v16;
        return APPLE_SMC_OK;
    }
    if (st != APPLE_SMC_ERR_PROTO && st != APPLE_SMC_ERR_BAD_DATA) {
        return st;
    }

    /* Firmware reported a different key width (e.g. ui32 / ui8 / flt ): query info & retry */
    apple_smc_key_info_t info;
    apple_smc_status_t ist = apple_smc_get_key_info(smc, key, &info);
    if (ist != APPLE_SMC_OK) {
        return st;
    }
    if (info.size == 0u || info.size > 4u) {
        return APPLE_SMC_ERR_BAD_DATA;
    }

    uint8_t raw[4] = { 0u, 0u, 0u, 0u };
    size_t n = 0u;
    apple_smc_status_t rst = apple_smc_read_key(smc, key, raw, info.size, &n);
    if (rst != APPLE_SMC_OK) {
        return rst;
    }
    if (info.type_fourcc == APPLE_SMC_TYPE_FLT && n >= 4u) {
        return apple_smc_decode_flt_u32(raw, out) ? APPLE_SMC_OK : APPLE_SMC_ERR_BAD_DATA;
    }
    if (n >= 4u) {
        *out = rd_le32(raw);
        return APPLE_SMC_OK;
    }
    if (n >= 2u) {
        *out = (uint32_t)rd_le16(raw);
        return APPLE_SMC_OK;
    }
    if (n == 1u) {
        *out = (uint32_t)raw[0];
        return APPLE_SMC_OK;
    }
    return APPLE_SMC_ERR_BAD_DATA;
}

static apple_smc_status_t smc_read_flex_s32(apple_smc_dev_t *smc, uint32_t key, int32_t *out)
{
    uint16_t u16 = 0u;
    apple_smc_status_t st = smc_read_u16(smc, key, &u16);
    if (st == APPLE_SMC_OK) {
        *out = (int32_t)(int16_t)u16;
        return APPLE_SMC_OK;
    }
    if (st != APPLE_SMC_ERR_PROTO && st != APPLE_SMC_ERR_BAD_DATA) {
        return st;
    }

    apple_smc_key_info_t info;
    apple_smc_status_t ist = apple_smc_get_key_info(smc, key, &info);
    if (ist != APPLE_SMC_OK) {
        return st;
    }
    if (info.size == 0u || info.size > 4u) {
        return APPLE_SMC_ERR_BAD_DATA;
    }

    uint8_t raw[4] = { 0u, 0u, 0u, 0u };
    size_t n = 0u;
    apple_smc_status_t rst = apple_smc_read_key(smc, key, raw, info.size, &n);
    if (rst != APPLE_SMC_OK) {
        return rst;
    }
    if (info.type_fourcc == APPLE_SMC_TYPE_FLT && n >= 4u) {
        return decode_ieee754_f32_scaled(raw, 1u, out) ? APPLE_SMC_OK : APPLE_SMC_ERR_BAD_DATA;
    }
    if (n >= 4u) {
        *out = (int32_t)rd_le32(raw);
        return APPLE_SMC_OK;
    }
    if (n >= 2u) {
        *out = (int32_t)(int16_t)rd_le16(raw);
        return APPLE_SMC_OK;
    }
    if (n == 1u) {
        *out = (int32_t)(int8_t)raw[0];
        return APPLE_SMC_OK;
    }
    return APPLE_SMC_ERR_BAD_DATA;
}

static uint32_t abs_diff_u32(uint32_t a, uint32_t b)
{
    return (a >= b) ? (a - b) : (b - a);
}

apple_smc_status_t apple_smc_read_battery(apple_smc_dev_t *smc, apple_battery_status_t *out_batt)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (out_batt == NULL) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    zero_bytes(out_batt, sizeof(*out_batt));

    uint32_t b0av = 0u, b0rm = 0u, b0fc = 0u, b0dc = 0u, b0ct = 0u, b0st = 0u, brsc = 0u;
    int32_t b0ac = 0;
    uint8_t ch0c = 0u, ch0i = 0u, ac_n = 0u, ac_w = 0u, acin = 0u;

    apple_smc_status_t st_av = smc_read_flex_u32(smc, APPLE_SMC_KEY_B0AV, &b0av);
    if (st_av == APPLE_SMC_ERR_TIMEOUT || smc->rtkit_crashed) {
        return st_av;
    }
    apple_smc_status_t st_ac = smc_read_flex_s32(smc, APPLE_SMC_KEY_B0AC, &b0ac);
    if (st_ac == APPLE_SMC_ERR_TIMEOUT || smc->rtkit_crashed) {
        return st_ac;
    }
    apple_smc_status_t st_rm = smc_read_flex_u32(smc, APPLE_SMC_KEY_B0RM, &b0rm);
    if (st_rm == APPLE_SMC_ERR_TIMEOUT || smc->rtkit_crashed) {
        return st_rm;
    }
    apple_smc_status_t st_fc = smc_read_flex_u32(smc, APPLE_SMC_KEY_B0FC, &b0fc);
    if (st_fc == APPLE_SMC_ERR_TIMEOUT || smc->rtkit_crashed) {
        return st_fc;
    }
    apple_smc_status_t st_brsc = smc_read_flex_u32(smc, APPLE_SMC_KEY_BRSC, &brsc);
    bool have_brsc = (st_brsc == APPLE_SMC_OK && brsc <= 100u);

    /* Require at least primary voltage or capacity/SoC telemetry to succeed */
    if (st_av != APPLE_SMC_OK && st_fc != APPLE_SMC_OK && !have_brsc) {
        return st_av;
    }
    if (st_av != APPLE_SMC_OK) {
        b0av = 0u;
    }
    if (st_ac != APPLE_SMC_OK) {
        b0ac = 0;
    }
    if (st_fc != APPLE_SMC_OK) {
        b0fc = 0u;
    }

    /*
     * Apple Silicon TI gas-gauge passthrough stores B0RM big-endian (swab16) on
     * M1/M2/M3/M4 hardware (confirmed in Asahi macsmc-power & m1n1 smc_watcher.py).
     * Auto-detect byte-swapped B0RM against B0FC & BRSC without breaking LE mocks.
     */
    if (st_rm == APPLE_SMC_OK && b0fc > 0u && b0rm <= 0xFFFFu) {
        uint32_t swapped = (((b0rm & 0xFFu) << 8) | ((b0rm >> 8) & 0xFFu));
        uint32_t max_ok = b0fc + (b0fc / 10u);
        if (have_brsc) {
            uint32_t expected = (brsc * b0fc) / 100u;
            uint32_t err_raw  = abs_diff_u32(b0rm, expected);
            uint32_t err_swap = abs_diff_u32(swapped, expected);
            if (swapped <= max_ok && err_swap * 20u <= b0fc * 3u && err_raw * 5u > b0fc) {
                b0rm = swapped;
            }
        } else if (b0rm > max_ok && swapped <= max_ok) {
            b0rm = swapped;
        }
    } else if (st_rm != APPLE_SMC_OK) {
        b0rm = (have_brsc && b0fc > 0u) ? ((brsc * b0fc + 50u) / 100u) : 0u;
    }

    /* Optional design/nominal voltage (B0DV, fallback 11400 mV 3-cell nominal) for
     * stable mWh capacity reporting without +/-15% voltage-sag swings under gaming load. */
    uint32_t b0dv = 0u;
    uint32_t nom_mv = APPLE_BATT_DEFAULT_NOMINAL_MV;
    if (smc_read_flex_u32(smc, APPLE_SMC_KEY_B0DV, &b0dv) == APPLE_SMC_OK &&
        b0dv >= 3000u && b0dv <= 30000u) {
        nom_mv = b0dv;
    }

    /* Optional battery metadata & charger control keys degrade gracefully */
    if (smc_read_flex_u32(smc, APPLE_SMC_KEY_B0DC, &b0dc) != APPLE_SMC_OK || b0dc == 0u) {
        b0dc = b0fc;
    }
    if (smc_read_flex_u32(smc, APPLE_SMC_KEY_B0CT, &b0ct) != APPLE_SMC_OK) {
        b0ct = 0u;
    }
    if (smc_read_flex_u32(smc, APPLE_SMC_KEY_B0St, &b0st) != APPLE_SMC_OK &&
        smc_read_flex_u32(smc, APPLE_SMC_KEY_B0ST, &b0st) != APPLE_SMC_OK) {
        b0st = 0u;
    }
    if (smc_read_u8(smc, APPLE_SMC_KEY_CH0C, &ch0c) != APPLE_SMC_OK) {
        uint8_t chte[4] = {0u, 0u, 0u, 0u};
        size_t chte_len = 0u;
        if (apple_smc_read_key(smc, APPLE_SMC_KEY_CHTE, chte, sizeof(chte), &chte_len) == APPLE_SMC_OK &&
            chte_len >= 1u) {
            ch0c = (chte[0] != 0u || (chte_len >= 4u && chte[3] != 0u)) ? 1u : 0u;
        } else if (smc_read_u8(smc, APPLE_SMC_KEY_CH0B, &ch0c) != APPLE_SMC_OK) {
            ch0c = 0u;
        }
    }
    if (smc_read_u8(smc, APPLE_SMC_KEY_CH0I, &ch0i) != APPLE_SMC_OK) {
        ch0i = 0u;
    }

    /*
     * M4 / Apple Silicon authoritative charger & power-state keys:
     *   - CHIS (4B ui32 LE): Charger In Status (authoritative AC online)
     *   - CHCE (1B ui8):     Hardware Charger Present
     *   - CHCC (1B ui8):     Hardware Charger Capable
     *   - CHSC (1B ui8):     System Charging
     *   - CH0R (4B hex_ LE): No-power/adapter-inhibit flags (ignore bit 8 BMS_BUSY)
     *   - CHNC (8B hex_ LE): No-charge flags (bit 0 = BATTERY_FULL, bit 23 = BMS_BUSY)
     *   - BSFC (1B flag):    Battery System Fully Charged
     *   - ACSt (4B hex_ LE): AC/boot status (bit 1 = CAN_BOOT_IBOOT)
     * Note: on M4 SMC, AC-N is the STATIC hardware count of physical charging ports
     * (3 on MacBook Air M4), NEVER the count of plugged-in chargers!
     */
    uint32_t chis = 0u, ch0r = 0u, acst = 0u;
    uint64_t chnc = 0ULL;
    uint8_t  chce = 0u, chcc = 0u, chsc = 0u, bsfc = 0u;

    bool have_chis = (smc_read_u32(smc, APPLE_SMC_KEY_CHIS, &chis) == APPLE_SMC_OK);
    bool have_chce = (smc_read_u8(smc,  APPLE_SMC_KEY_CHCE, &chce) == APPLE_SMC_OK);
    bool have_chcc = (smc_read_u8(smc,  APPLE_SMC_KEY_CHCC, &chcc) == APPLE_SMC_OK);
    bool have_chsc = (smc_read_u8(smc,  APPLE_SMC_KEY_CHSC, &chsc) == APPLE_SMC_OK);
    bool have_ch0r = (smc_read_u32(smc, APPLE_SMC_KEY_CH0R, &ch0r) == APPLE_SMC_OK);
    bool have_chnc = (smc_read_u64(smc, APPLE_SMC_KEY_CHNC, &chnc) == APPLE_SMC_OK);
    bool have_bsfc = (smc_read_u8(smc,  APPLE_SMC_KEY_BSFC, &bsfc) == APPLE_SMC_OK);
    bool have_acst = (smc_read_u32(smc, APPLE_SMC_KEY_ACST, &acst) == APPLE_SMC_OK);
    bool have_ac_w = false;
    bool have_acin = false;

    if (!have_chis && !have_chce) {
        have_ac_w = (smc_read_u8(smc, APPLE_SMC_KEY_AC_W, &ac_w) == APPLE_SMC_OK);
        if (!have_ac_w) {
            have_acin = (smc_read_u8(smc, APPLE_SMC_KEY_ACIN, &acin) == APPLE_SMC_OK);
        }
    }
    if (smc_read_u8(smc, APPLE_SMC_KEY_AC_N, &ac_n) != APPLE_SMC_OK) {
        ac_n = 0u;
    }

    bool ac_present = false;
    if (have_chis) {
        ac_present = (chis != 0u);
        if (have_chce && chce == 0u) {
            ac_present = false;
        }
    } else if (have_chce) {
        ac_present = (chce != 0u);
    } else if (have_ac_w) {
        ac_present = ((int8_t)ac_w > 0);
    } else if (have_acin) {
        ac_present = (acin != 0u);
    } else {
        /* Legacy / mock fallback only (never reached when CHIS/CHCE/AC-W/ACIN exist). */
        ac_present = (ac_n > 0u);
    }

    /* Inspect full 32-bit CH0R (preserving bit 8 BMS_BUSY as the sole benign status bit). */
    bool ch0r_inhibit = have_ch0r &&
                        ((ch0r & ~APPLE_SMC_CH0R_BMS_BUSY_BIT) != 0u);
    bool ch0i_inhibit = ((ch0i & 0x01u) != 0u);

    out_batt->voltage_mv          = b0av;
    out_batt->current_ma          = b0ac;
    out_batt->remaining_mah       = b0rm;
    out_batt->full_charge_mah     = b0fc;
    out_batt->design_capacity_mah = b0dc;
    out_batt->cycle_count         = b0ct;
    out_batt->battery_status_raw  = (uint16_t)(b0st & 0xFFFFu);
    out_batt->charge_inhibit      = ch0c;
    out_batt->charger_inhibit     = (ch0i != 0u) ? ch0i : (ch0r_inhibit ? 1u : 0u);
    out_batt->ac_adapter_count    = (ac_n > 0u) ? ac_n : (ac_present ? 1u : 0u);
    out_batt->ac_online           = ac_present && !ch0r_inhibit && !ch0i_inhibit &&
                                    (!have_chcc || chcc != 0u);
    out_batt->charging_inhibited  = (ch0c != 0u) || ch0i_inhibit || ch0r_inhibit;
    out_batt->battery_present     = (b0av > 0u) && (b0fc > 0u || have_brsc);

    /* Convert mAh * nominal_mV / 1000 -> mWh (Windows BATTERY_STATUS uses mWh).
     * Using design/nominal voltage (B0DV, fallback 11400 mV) keeps DesignCapacity,
     * FullChargedCapacity, and RemainingCapacity consistent during load-induced B0AV sag. */
    out_batt->capacity_mwh        = (uint32_t)(((uint64_t)b0rm * (uint64_t)nom_mv) / 1000ULL);
    out_batt->full_charge_mwh     = (uint32_t)(((uint64_t)b0fc * (uint64_t)nom_mv) / 1000ULL);
    out_batt->design_capacity_mwh = (uint32_t)(((uint64_t)b0dc * (uint64_t)nom_mv) / 1000ULL);

    /* Signed power rate in mW = current_ma * live voltage_mv / 1000 */
    int64_t power_uw = (int64_t)b0ac * (int64_t)b0av;
    out_batt->rate_mw = (int32_t)(power_uw / 1000LL);

    if (b0fc > 0u) {
        uint32_t pct = (uint32_t)((((uint64_t)b0rm * 100ULL) + ((uint64_t)b0fc / 2ULL)) / (uint64_t)b0fc);
        out_batt->soc_pct = (pct > 100u) ? 100u : pct;
    } else if (have_brsc) {
        out_batt->soc_pct = brsc;
    } else {
        out_batt->soc_pct = 0u;
    }

    uint32_t flags = 0u;
    if (!out_batt->ac_online) {
        /* Off-AC: ALWAYS report DISCHARGING (never POWER_ON_LINE or CHARGING),
         * even if B0AC is 0 or briefly >0 during gas-gauge averaging lag. */
        flags = APPLE_BATT_DISCHARGING;
        if (b0ac > 0) {
            out_batt->rate_mw = APPLE_BATT_UNKNOWN_RATE;
        }
    } else {
        flags = APPLE_BATT_POWER_ON_LINE;
        if (b0ac < 0) {
            /* Heavy load exceeds adapter headroom (e.g. gaming on a 30 W charger):
             * report POWER_ON_LINE | DISCHARGING, NEVER CHARGING with negative rate_mw. */
            flags |= APPLE_BATT_DISCHARGING;
        } else if ((have_bsfc && bsfc != 0u) ||
                   (have_chnc && (chnc & APPLE_SMC_CHNC_BATTERY_FULL_BIT) != 0ULL)) {
            /* Battery full on AC: POWER_ON_LINE only */
        } else if (have_chnc) {
            if (chnc == 0ULL || chnc == APPLE_SMC_CHNC_BMS_BUSY_BIT) {
                /* When b0ac == 0 and chnc == 0 (float/idle), require chsc != 0
                 * before reporting CHARGING. */
                if (b0ac > 0 || (have_chsc && chsc != 0u)) {
                    flags |= APPLE_BATT_CHARGING;
                }
            }
        } else if (have_chsc) {
            if (chsc != 0u) {
                flags |= APPLE_BATT_CHARGING;
            }
        } else {
            /* Legacy / mock fallback when neither CHNC nor CHSC is present */
            if (b0ac > 0) {
                flags |= APPLE_BATT_CHARGING;
            }
        }
    }

    if ((have_acst && (acst & APPLE_SMC_ACST_CAN_BOOT_IBOOT) == 0u) ||
        (out_batt->soc_pct <= 5u && (flags & APPLE_BATT_DISCHARGING) != 0u)) {
        flags |= APPLE_BATT_CRITICAL;
    }
    out_batt->power_state = flags;

    if (b0ac < 0 && b0rm > 0u) {
        uint32_t drain_ma = (uint32_t)(-b0ac);
        out_batt->estimated_runtime_sec = (uint32_t)(((uint64_t)b0rm * 3600ULL) / drain_ma);
    } else {
        out_batt->estimated_runtime_sec = 0xFFFFFFFFu;
    }

    return APPLE_SMC_OK;
}

apple_smc_status_t apple_smc_read_lid_state(apple_smc_dev_t *smc, bool *out_lid_closed)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (out_lid_closed == NULL) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    uint8_t msld = 0u;
    apple_smc_status_t st = smc_read_u8(smc, APPLE_SMC_KEY_MSLD, &msld);
    if (st != APPLE_SMC_OK) {
        return st;
    }

    smc->lid_closed = (msld != 0u);
    smc->lid_valid = true;
    *out_lid_closed = smc->lid_closed;
    return APPLE_SMC_OK;
}

/* ==========================================================================
 * Thermal Sensor Reader (TC0P / Tp* / Te05, Tg* / TG0P, TB0T) + Presence Cache
 * ========================================================================== */

static apple_smc_status_t smc_read_temp_key_cached(apple_smc_dev_t *smc,
                                                   uint32_t key,
                                                   size_t cache_idx,
                                                   int32_t *out_deci_c)
{
    for (uint32_t attempt = 0u; attempt < 2u; attempt++) {
        apple_smc_key_info_t info;
        bool used_cache = false;

        if (cache_idx < APPLE_SMC_THERM_CACHE_COUNT &&
            smc->therm_key_cache[cache_idx].valid) {
            info.type_fourcc = smc->therm_key_cache[cache_idx].type_fourcc;
            info.size        = smc->therm_key_cache[cache_idx].size;
            info.flags       = 0u;
            used_cache       = true;
        } else {
            apple_smc_status_t st = apple_smc_get_key_info(smc, key, &info);
            if (st != APPLE_SMC_OK) {
                return st;
            }
            if (cache_idx < APPLE_SMC_THERM_CACHE_COUNT &&
                (info.type_fourcc == APPLE_SMC_TYPE_FLT ||
                 info.type_fourcc == APPLE_SMC_TYPE_SP78) &&
                info.size > 0u && info.size <= 4u) {
                smc->therm_key_cache[cache_idx].type_fourcc = info.type_fourcc;
                smc->therm_key_cache[cache_idx].size        = info.size;
                smc->therm_key_cache[cache_idx].valid       = true;
            }
        }

        uint8_t raw[4] = { 0u, 0u, 0u, 0u };
        size_t n = 0u;
        size_t req = (info.size > 0u && info.size <= 4u) ? info.size : 4u;
        apple_smc_status_t st = apple_smc_read_key(smc, key, raw, req, &n);
        if (st != APPLE_SMC_OK) {
            if (used_cache &&
                (st == APPLE_SMC_ERR_PROTO || st == APPLE_SMC_ERR_BAD_DATA ||
                 st == APPLE_SMC_ERR_KEY_NOT_FND)) {
                smc->therm_key_cache[cache_idx].valid = false;
                if (st != APPLE_SMC_ERR_KEY_NOT_FND) {
                    continue;
                }
            }
            return st;
        }

        int32_t dc = 0;
        bool ok = false;
        if (info.type_fourcc == APPLE_SMC_TYPE_FLT && n >= 4u) {
            ok = apple_smc_decode_flt_dc(raw, &dc);
        } else if (info.type_fourcc == APPLE_SMC_TYPE_SP78 && n >= 2u) {
            ok = apple_smc_decode_sp78_dc(raw, &dc);
        } else if (info.size == 0u && info.type_fourcc == 0u && n >= 4u) {
            /* Belt-and-suspenders inline flt fallback if SRAM descriptor read returned zeros */
            if (apple_smc_decode_flt_dc(raw, &dc) && dc >= 10 && dc <= 1200) {
                ok = true;
            }
        } else {
            if (used_cache) {
                smc->therm_key_cache[cache_idx].valid = false;
                continue;
            }
            return APPLE_SMC_ERR_BAD_DATA;
        }

        if (!ok || dc < APPLE_THERMAL_MIN_VALID_DC || dc > APPLE_THERMAL_MAX_VALID_DC) {
            return APPLE_SMC_ERR_BAD_DATA;
        }

        *out_deci_c = dc;
        return APPLE_SMC_OK;
    }

    return APPLE_SMC_ERR_BAD_DATA;
}

apple_smc_status_t apple_smc_read_thermals(apple_smc_dev_t *smc,
                                           apple_thermal_snapshot_t *out_therm)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (out_therm == NULL) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    zero_bytes(out_therm, sizeof(*out_therm));

    /* CPU die temperature: poll M1/M2/M3/M4 middle-of-triplet Tp* / Te* / TC0P keys.
     * Intentionally omits Tp02 (3rd-of-triplet extrapolated peak key on M1/M2/M4 that reads
     * ~10 C above middle keys). M2-only lowercase fallback keys (Tp0f..Tp1l, where Tp0f is a
     * 3rd-of-triplet extrapolated peak key on T8132!) are ONLY polled when no M4-exclusive
     * middle key (Te09..Tp1R) is present. */
    int32_t cpu_dc = 0;
    bool got_cpu = false;
    static const uint32_t cpu_keys[APPLE_SMC_CPU_TEMP_KEY_COUNT] = {
        /* 0..7: Shared M1/M2/M3/M4 middle-of-triplet + legacy TC0P */
        APPLE_SMC_KEY_TC0P, APPLE_SMC_KEY_TP01, APPLE_SMC_KEY_TP05, APPLE_SMC_KEY_TP09,
        APPLE_SMC_KEY_TP0D, APPLE_SMC_KEY_TP0H, APPLE_SMC_KEY_TP0L, APPLE_SMC_KEY_TE05,
        /* 8..17: M4-exclusive (T8132/T604x) middle-of-triplet die keys */
        APPLE_SMC_KEY_TE09, APPLE_SMC_KEY_TE0H, APPLE_SMC_KEY_TE0S, APPLE_SMC_KEY_TP0V,
        APPLE_SMC_KEY_TP0Y, APPLE_SMC_KEY_TP0b, APPLE_SMC_KEY_TP0e, APPLE_SMC_KEY_TP1B,
        APPLE_SMC_KEY_TP1F, APPLE_SMC_KEY_TP1R,
        /* 18..25: M2-only lowercase fallback keys (skipped whenever any M4 key 8..17 exists) */
        APPLE_SMC_KEY_TP0f, APPLE_SMC_KEY_TP0j, APPLE_SMC_KEY_TP0n, APPLE_SMC_KEY_TP0r,
        APPLE_SMC_KEY_TP1h, APPLE_SMC_KEY_TP1t, APPLE_SMC_KEY_TP1p, APPLE_SMC_KEY_TP1l
    };
    const size_t k_m4_first = 8u;
    const size_t k_m2_first = 18u;
    for (size_t i = 0u; i < APPLE_SMC_CPU_TEMP_KEY_COUNT; i++) {
        if (i >= k_m2_first && smc->m4_cpu_keys_present) {
            break;
        }
        uint32_t bit = (1u << i);
        if ((smc->cpu_temp_absent_mask & bit) != 0u) {
            continue;
        }
        int32_t t = 0;
        apple_smc_status_t st = smc_read_temp_key_cached(smc, cpu_keys[i], i, &t);
        if (st == APPLE_SMC_OK) {
            if (i >= k_m4_first && i < k_m2_first) {
                smc->m4_cpu_keys_present = true;
            }
            if (!got_cpu || t > cpu_dc) {
                cpu_dc = t;
            }
            got_cpu = true;
        } else if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
            smc->cpu_temp_absent_mask |= bit;
        } else if (st == APPLE_SMC_ERR_TIMEOUT || smc->rtkit_crashed) {
            return st;
        }
    }

    /* GPU die temperature: poll M1/M2/M3 (Tg05/Tg0D/Tg0L/Tg0f/Tg0j + TG0P) and
     * M4 T8132 (Tg04/Tg0C/Tg16/Tg21/Tg33) GPU thermal sensors.
     * Ignore powered-off GPU placeholder readings < 10.0 C (< 100 dC, matching upstream Linux
     * apple,no-data-below-millicelsius = <10000> and Glass AppleSmcSensors.c). */
    int32_t gpu_dc = 0;
    bool got_gpu = false;
    static const uint32_t gpu_keys[APPLE_SMC_GPU_TEMP_KEY_COUNT] = {
        /* 0..5: M1/M2/M3 + legacy GPU die sensors */
        APPLE_SMC_KEY_TG05, APPLE_SMC_KEY_TG0D, APPLE_SMC_KEY_TG0L,
        APPLE_SMC_KEY_TG0F, APPLE_SMC_KEY_TG0j, APPLE_SMC_KEY_TG0P,
        /* 6..10: Apple M4 (T8132) GPU die sensors */
        APPLE_SMC_KEY_TG04, APPLE_SMC_KEY_TG0C, APPLE_SMC_KEY_TG16,
        APPLE_SMC_KEY_TG21, APPLE_SMC_KEY_TG33
    };
    for (size_t i = 0u; i < APPLE_SMC_GPU_TEMP_KEY_COUNT; i++) {
        uint32_t bit = (1u << i);
        if ((smc->gpu_temp_absent_mask & bit) != 0u) {
            continue;
        }
        int32_t t = 0;
        apple_smc_status_t st = smc_read_temp_key_cached(
            smc, gpu_keys[i], APPLE_SMC_CPU_TEMP_KEY_COUNT + i, &t);
        if (st == APPLE_SMC_OK) {
            if (t >= APPLE_THERMAL_GPU_MIN_VALID_DC) {
                if (!got_gpu || t > gpu_dc) {
                    gpu_dc = t;
                }
                got_gpu = true;
            }
        } else if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
            smc->gpu_temp_absent_mask |= bit;
        } else if (st == APPLE_SMC_ERR_TIMEOUT || smc->rtkit_crashed) {
            break;
        }
    }

    /* Battery pack temperature (TB0T / TB1T / TB2T) */
    int32_t batt_dc = 0;
    bool got_batt = false;
    static const uint32_t batt_keys[APPLE_SMC_BATT_TEMP_KEY_COUNT] = {
        APPLE_SMC_KEY_TB0T, APPLE_SMC_KEY_TB1T, APPLE_SMC_KEY_TB2T
    };
    if (!smc->batt_temp_absent) {
        for (size_t i = 0u; i < APPLE_SMC_BATT_TEMP_KEY_COUNT; i++) {
            uint8_t bit = (uint8_t)(1u << i);
            if ((smc->batt_temp_absent_mask & bit) != 0u) {
                continue;
            }
            int32_t t = 0;
            apple_smc_status_t st = smc_read_temp_key_cached(
                smc,
                batt_keys[i],
                APPLE_SMC_CPU_TEMP_KEY_COUNT + APPLE_SMC_GPU_TEMP_KEY_COUNT + i,
                &t);
            if (st == APPLE_SMC_OK) {
                if (!got_batt || t > batt_dc) {
                    batt_dc = t;
                }
                got_batt = true;
            } else if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
                smc->batt_temp_absent_mask |= bit;
            } else if (st == APPLE_SMC_ERR_TIMEOUT || smc->rtkit_crashed) {
                break;
            }
        }
        if (smc->batt_temp_absent_mask == 0x07u) {
            smc->batt_temp_absent = true;
        }
    }

    out_therm->cpu_valid = got_cpu;
    out_therm->gpu_valid = got_gpu;
    out_therm->battery_valid = got_batt;

    if (got_cpu) {
        out_therm->cpu_deci_c = cpu_dc;
        out_therm->cpu_deci_kelvin = apple_smc_dc_to_deci_kelvin(cpu_dc);
    }
    if (got_gpu) {
        out_therm->gpu_deci_c = gpu_dc;
        out_therm->gpu_deci_kelvin = apple_smc_dc_to_deci_kelvin(gpu_dc);
    }
    if (got_batt) {
        out_therm->battery_deci_c = batt_dc;
        out_therm->battery_deci_kelvin = apple_smc_dc_to_deci_kelvin(batt_dc);
    }

    if (!got_cpu && !got_gpu) {
        return APPLE_SMC_ERR_IO;
    }

    if (got_cpu && got_gpu) {
        out_therm->peak_deci_c = (cpu_dc >= gpu_dc) ? cpu_dc : gpu_dc;
    } else if (got_cpu) {
        out_therm->peak_deci_c = cpu_dc;
    } else {
        out_therm->peak_deci_c = gpu_dc;
    }

    return APPLE_SMC_OK;
}

apple_smc_status_t apple_smc_drain_notifications(apple_smc_dev_t *smc, uint32_t *out_drained)
{
    if (out_drained != NULL) {
        *out_drained = 0u;
    }
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (smc->rtkit_crashed) {
        return APPLE_SMC_ERR_IO;
    }

    uint32_t drained = 0u;
    for (uint32_t d = 0u; d < SMC_MAX_DRAIN_MSGS; d++) {
        uint8_t ep = 0u;
        uint64_t rx = 0ULL;
        int rc = smc->ops.recv_msg(smc->ops.ctx, &ep, &rx);
        if (rc < 0) {
            if (out_drained != NULL) {
                *out_drained = drained;
            }
            return APPLE_SMC_ERR_IO;
        }
        if (rc == 0) {
            break;
        }
        drained++;
        if (ep != APPLE_SMC_ENDPOINT) {
            apple_smc_status_t sys_st = smc_service_rtkit_sys_msg(smc, ep, rx);
            if (sys_st != APPLE_SMC_OK) {
                if (out_drained != NULL) {
                    *out_drained = drained;
                }
                return sys_st;
            }
        } else if ((uint8_t)(rx & APPLE_SMC_RESULT_CODE_MASK) == APPLE_SMC_CMD_NOTIFICATION) {
            uint32_t note = (uint32_t)(rx >> APPLE_SMC_RESULT_VALUE_SHIFT);
            smc_dispatch_notification(smc, note);
        }
    }

    if (out_drained != NULL) {
        *out_drained = drained;
    }
    return APPLE_SMC_OK;
}

bool apple_smc_battery_should_notify(bool notify_enabled,
                                     uint32_t notify_power_state,
                                     uint32_t notify_low_cap_mwh,
                                     uint32_t notify_high_cap_mwh,
                                     bool prev_valid,
                                     uint32_t prev_power_state,
                                     uint32_t prev_cap_mwh,
                                     uint32_t cur_power_state,
                                     uint32_t cur_cap_mwh)
{
    if (notify_enabled) {
        if (cur_power_state != notify_power_state) {
            return true;
        }
        if (cur_cap_mwh != APPLE_BATT_UNKNOWN_CAPACITY) {
            if (cur_cap_mwh < notify_low_cap_mwh) {
                return true;
            }
            if (cur_cap_mwh > notify_high_cap_mwh) {
                return true;
            }
        }
        return false;
    }

    if (prev_valid && (cur_power_state != prev_power_state || cur_cap_mwh != prev_cap_mwh)) {
        return true;
    }
    return false;
}

/* ==========================================================================
 * Dual-Fan PID Controller + Fail-Safe Max-RPM Override + Fanless Throttling
 * ========================================================================== */

static uint32_t fan_key_for_index(uint8_t idx, char c2, char c3)
{
    return APPLE_SMC_FOURCC('F', (char)('0' + idx), c2, c3);
}

static apple_smc_status_t smc_read_fan_rpm(apple_smc_dev_t *smc, uint32_t key, uint32_t *out_rpm)
{
    apple_smc_key_info_t info;
    apple_smc_status_t st = apple_smc_get_key_info(smc, key, &info);
    if (st != APPLE_SMC_OK) {
        return st;
    }
    uint8_t raw[4] = { 0u, 0u, 0u, 0u };
    size_t n = 0u;
    size_t req = (info.size > 0u && info.size <= 4u) ? info.size : 4u;
    st = apple_smc_read_key(smc, key, raw, req, &n);
    if (st != APPLE_SMC_OK) {
        return st;
    }
    if (info.type_fourcc == APPLE_SMC_TYPE_FLT && n >= 4u) {
        return apple_smc_decode_flt_u32(raw, out_rpm) ? APPLE_SMC_OK : APPLE_SMC_ERR_BAD_DATA;
    }
    if (info.type_fourcc == APPLE_SMC_TYPE_FPE2 && n >= 2u) {
        uint16_t be = (uint16_t)(((uint16_t)raw[0] << 8) | raw[1]);
        *out_rpm = (uint32_t)(be >> 2);
        return APPLE_SMC_OK;
    }
    if (n >= 2u) {
        *out_rpm = rd_le16(raw);
        return APPLE_SMC_OK;
    }
    return APPLE_SMC_ERR_BAD_DATA;
}

static apple_smc_status_t smc_write_fan_target(apple_smc_dev_t *smc, uint8_t fan_idx, uint32_t rpm)
{
    uint32_t md_key = fan_key_for_index(fan_idx, 'M', 'd');
    uint32_t tg_key = fan_key_for_index(fan_idx, 'T', 'g');

    uint8_t forced = 1u;
    apple_smc_status_t st = apple_smc_write_key(smc, md_key, &forced, 1u);
    if (st != APPLE_SMC_OK && st != APPLE_SMC_ERR_KEY_NOT_FND) {
        return st;
    }

    /* Inspect hardware F*Tg key type (flt vs fpe2) with integer bit-packing (ZERO FPU). */
    apple_smc_key_info_t info;
    if (apple_smc_get_key_info(smc, tg_key, &info) == APPLE_SMC_OK &&
        info.type_fourcc == APPLE_SMC_TYPE_FPE2) {
        uint32_t clamped = (rpm > 16383u) ? 16383u : rpm;
        uint16_t fpe2_be = (uint16_t)(clamped << 2);
        uint8_t fpe2_bytes[2];
        fpe2_bytes[0] = (uint8_t)((fpe2_be >> 8) & 0xFFu);
        fpe2_bytes[1] = (uint8_t)(fpe2_be & 0xFFu);
        return apple_smc_write_key(smc, tg_key, fpe2_bytes, sizeof(fpe2_bytes));
    }

    uint8_t flt_bytes[4];
    apple_smc_encode_flt_u32(rpm, flt_bytes);
    return apple_smc_write_key(smc, tg_key, flt_bytes, sizeof(flt_bytes));
}

void apple_fan_ctrl_default_config(apple_fan_pid_config_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    cfg->target_temp_dc        = 600;   /* 60.0 C setpoint */
    cfg->critical_temp_dc      = APPLE_THERMAL_CRITICAL_DC;      /* 95.0 C fail-safe / M2 mid */
    cfg->hard_guard_temp_dc    = APPLE_THERMAL_HARD_GUARD_DC;    /* 105.0 C hard guard threshold */
    cfg->fanless_start_dc      = APPLE_THERMAL_FANLESS_START_DC; /* 85.0 C macOS Air M2 onset */
    cfg->fanless_mid_dc        = APPLE_THERMAL_FANLESS_MID_DC;   /* 95.0 C -> 75% */
    cfg->fanless_high_dc       = APPLE_THERMAL_FANLESS_HIGH_DC;  /* 102.0 C -> 45% */
    cfg->fanless_max_dc        = APPLE_THERMAL_FANLESS_MAX_DC;   /* 106.0 C -> 30% */
    cfg->fanless_high_pct      = 45u;
    cfg->fanless_floor_pct     = 30u;
    cfg->is_m4_fanless         = false;
    cfg->kp_q8                 = 3072;  /* 12.0 RPM per 0.1 C (= 120 RPM / C) */
    cfg->ki_q8                 = 512;   /*  2.0 RPM per 0.1 C*tick */
    cfg->kd_q8                 = 1024;  /*  4.0 RPM per delta-0.1 C */
    cfg->max_slew_rpm_per_step = 800u;  /* Smooth normal ramp */
}

static void apple_fan_ctrl_apply_m4_fanless_curve(apple_fan_pid_config_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    cfg->is_m4_fanless      = true;
    cfg->fanless_start_dc   = APPLE_THERMAL_M4_FANLESS_START_DC; /*  94.0 C -> 100% */
    cfg->fanless_mid_dc     = APPLE_THERMAL_M4_FANLESS_MID_DC;   /* 102.0 C ->  75% */
    cfg->fanless_high_dc    = APPLE_THERMAL_M4_FANLESS_HIGH_DC;  /* 108.0 C ->  50% */
    cfg->fanless_max_dc     = APPLE_THERMAL_M4_FANLESS_MAX_DC;   /* 112.0 C ->  35% */
    cfg->fanless_high_pct   = APPLE_THERMAL_M4_FANLESS_HIGH_PCT; /*  50% */
    cfg->fanless_floor_pct  = APPLE_THERMAL_M4_FANLESS_FLOOR_PCT;/*  35% */
    cfg->critical_temp_dc   = APPLE_THERMAL_M4_FANLESS_MID_DC;   /* 102.0 C */
    cfg->hard_guard_temp_dc = APPLE_THERMAL_M4_FANLESS_MAX_DC;   /* 112.0 C */
}

void apple_fan_ctrl_config_for_soc(apple_fan_pid_config_t *cfg, uint32_t soc_chip_id)
{
    if (cfg == NULL) {
        return;
    }
    apple_fan_ctrl_default_config(cfg);
    if (soc_chip_id == 0x8132u) {
        apple_fan_ctrl_apply_m4_fanless_curve(cfg);
    }
}

apple_smc_status_t apple_fan_ctrl_init(apple_fan_ctrl_t *ctrl,
                                       apple_smc_dev_t *smc,
                                       const apple_fan_pid_config_t *cfg)
{
    if (ctrl == NULL || smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    zero_bytes(ctrl, sizeof(*ctrl));
    if (cfg != NULL) {
        ctrl->cfg = *cfg;
        if (ctrl->cfg.hard_guard_temp_dc <= ctrl->cfg.critical_temp_dc) {
            ctrl->cfg.hard_guard_temp_dc = ctrl->cfg.critical_temp_dc + 100;
        }
    } else {
        apple_fan_ctrl_default_config(&ctrl->cfg);
    }

    uint8_t fnum = 0u;
    apple_smc_status_t st = smc_read_u8(smc, APPLE_SMC_KEY_FNUM, &fnum);
    if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
        /* Fanless Mac (e.g. M2 Air J413 / T8112, M4 Air Mac16,13 / T8132) */
        fnum = 0u;
    } else if (st != APPLE_SMC_OK) {
        return st;
    }

    if (fnum > APPLE_SMC_MAX_FANS) {
        fnum = APPLE_SMC_MAX_FANS;
    }
    ctrl->fan_count = fnum;
    if (ctrl->fan_count == 0u && cfg == NULL && smc->m4_cpu_keys_present) {
        apple_fan_ctrl_apply_m4_fanless_curve(&ctrl->cfg);
    }
    ctrl->recommended_dvfs_ceiling_pct = 100u;

    for (uint8_t i = 0u; i < ctrl->fan_count; i++) {
        apple_fan_channel_t *f = &ctrl->fans[i];
        uint32_t mn = 0u, mx = 0u, ac = 0u;
        if (smc_read_fan_rpm(smc, fan_key_for_index(i, 'M', 'n'), &mn) != APPLE_SMC_OK) {
            mn = 1200u;
        }
        if (smc_read_fan_rpm(smc, fan_key_for_index(i, 'M', 'x'), &mx) != APPLE_SMC_OK || mx <= mn) {
            mx = 5800u;
        }
        if (smc_read_fan_rpm(smc, fan_key_for_index(i, 'A', 'c'), &ac) != APPLE_SMC_OK) {
            ac = mn;
        }
        f->min_rpm = mn;
        f->max_rpm = mx;
        f->actual_rpm = ac;
        f->target_rpm = mn;
        f->forced_mode = false;
    }

    ctrl->initialized = true;
    return APPLE_SMC_OK;
}

apple_smc_status_t apple_fan_ctrl_restore_auto(apple_fan_ctrl_t *ctrl,
                                               apple_smc_dev_t *smc)
{
    if (ctrl == NULL || !ctrl->initialized || smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }
    if (ctrl->fan_count == 0u) {
        /* Fanless MacBook Air: never touch fan keys */
        return APPLE_SMC_OK;
    }

    apple_smc_status_t first_err = APPLE_SMC_OK;
    for (uint8_t i = 0u; i < ctrl->fan_count; i++) {
        uint8_t auto_mode = 0u;
        apple_smc_status_t st = apple_smc_write_key(smc,
                                                    fan_key_for_index(i, 'M', 'd'),
                                                    &auto_mode, 1u);
        ctrl->fans[i].forced_mode = false;
        if (st != APPLE_SMC_OK && st != APPLE_SMC_ERR_KEY_NOT_FND && first_err == APPLE_SMC_OK) {
            first_err = st;
        }
    }
    return first_err;
}

int32_t apple_fan_ctrl_update_ema_temp(apple_fan_ctrl_t *ctrl,
                                       const apple_thermal_snapshot_t *therm)
{
    if (ctrl == NULL || therm == NULL) {
        return 0;
    }

    if (therm->cpu_valid) {
        if (!ctrl->cpu_ema_seeded) {
            ctrl->cpu_ema_dc     = therm->cpu_deci_c;
            ctrl->cpu_ema_seeded = true;
        } else {
            ctrl->cpu_ema_dc = smc_ema_step_dc(ctrl->cpu_ema_dc, therm->cpu_deci_c);
        }
    }

    if (therm->gpu_valid) {
        if (!ctrl->gpu_ema_seeded) {
            ctrl->gpu_ema_dc     = therm->gpu_deci_c;
            ctrl->gpu_ema_seeded = true;
        } else {
            ctrl->gpu_ema_dc = smc_ema_step_dc(ctrl->gpu_ema_dc, therm->gpu_deci_c);
        }
    } else {
        /* GPU powered off: clear EMA seed so next GPU wakeup reseeds cleanly. */
        ctrl->gpu_ema_seeded = false;
    }

    int32_t weighted = therm->peak_deci_c;
    if (therm->cpu_valid && therm->gpu_valid) {
        /* Weight CPU die primarily while protecting chassis/SoC against sustained
         * GPU heat soak: eff_temp = max(cpu_ema, gpu_ema - 5.0 C). */
        int32_t gpu_soak_dc = ctrl->gpu_ema_dc - APPLE_THERMAL_GPU_SOAK_OFFSET_DC;
        weighted = (ctrl->cpu_ema_dc >= gpu_soak_dc) ? ctrl->cpu_ema_dc : gpu_soak_dc;
    } else if (therm->cpu_valid) {
        weighted = ctrl->cpu_ema_dc;
    } else if (therm->gpu_valid) {
        weighted = ctrl->gpu_ema_dc;
    }

    ctrl->last_weighted_temp_dc = weighted;
    return weighted;
}

static uint32_t compute_fanless_dvfs_ceiling(apple_fan_ctrl_t *ctrl,
                                             int32_t peak_dc,
                                             bool sensor_failed,
                                             int32_t *out_eff_dc)
{
    if (sensor_failed) {
        if (out_eff_dc != NULL) {
            *out_eff_dc = ctrl->fanless_effective_peak_dc;
        }
        /* Sensor loss / SMC unavailable: safe 70% balanced clock (not crippling 30%). */
        return APPLE_SMC_ATTACH_FAIL_CEILING_PCT;
    }

    int32_t t0 = (ctrl->cfg.fanless_start_dc > 0)
                     ? ctrl->cfg.fanless_start_dc
                     : APPLE_THERMAL_FANLESS_START_DC;
    int32_t t1 = (ctrl->cfg.fanless_mid_dc > t0)
                     ? ctrl->cfg.fanless_mid_dc
                     : ((ctrl->cfg.critical_temp_dc > t0) ? ctrl->cfg.critical_temp_dc : (t0 + 100));
    int32_t t2 = (ctrl->cfg.fanless_high_dc > t1)
                     ? ctrl->cfg.fanless_high_dc
                     : ((t1 == APPLE_THERMAL_FANLESS_MID_DC) ? APPLE_THERMAL_FANLESS_HIGH_DC : (t1 + 70));
    int32_t t3 = (ctrl->cfg.fanless_max_dc > t2)
                     ? ctrl->cfg.fanless_max_dc
                     : ((t2 == APPLE_THERMAL_FANLESS_HIGH_DC) ? APPLE_THERMAL_FANLESS_MAX_DC : (t2 + 40));

    uint32_t p_high = (ctrl->cfg.fanless_high_pct > 0u && ctrl->cfg.fanless_high_pct < 75u)
                          ? ctrl->cfg.fanless_high_pct
                          : 45u;
    uint32_t p_floor = (ctrl->cfg.fanless_floor_pct > 0u && ctrl->cfg.fanless_floor_pct < p_high)
                           ? ctrl->cfg.fanless_floor_pct
                           : 30u;

    /*
     * Asymmetric deadband hysteresis for fanless recovery:
     *   - Heating tracks peak_dc immediately (zero thermal lag).
     *   - Cooling holds the high-water mark across a 3.0 C deadband before
     *     smoothly ramping clocks back up, unlocking 100% at <= (t0 - 3.0 C).
     */
    int32_t eff_dc = peak_dc;
    if (!ctrl->fanless_throttling) {
        ctrl->fanless_effective_peak_dc = peak_dc;
        if (peak_dc > t0) {
            ctrl->fanless_throttling = true;
        }
    } else {
        if (peak_dc >= ctrl->fanless_effective_peak_dc) {
            ctrl->fanless_effective_peak_dc = peak_dc;
        } else if (peak_dc <= (t0 - APPLE_THERMAL_FANLESS_HYST_DC)) {
            ctrl->fanless_throttling = false;
            ctrl->fanless_effective_peak_dc = peak_dc;
        } else if (peak_dc < (ctrl->fanless_effective_peak_dc - APPLE_THERMAL_FANLESS_HYST_DC)) {
            ctrl->fanless_effective_peak_dc = peak_dc + APPLE_THERMAL_FANLESS_HYST_DC;
        }
        eff_dc = ctrl->fanless_effective_peak_dc;
    }

    if (out_eff_dc != NULL) {
        *out_eff_dc = eff_dc;
    }

    /* Smooth piecewise-linear fanless curve:
     *   M4 Air (T8132): <=94->100%, 94..102->100..75%, 102..108->75..50%, 108..112->50..35%, >=112->35%
     *   M2 Air (T8112): <=85->100%, 85.. 95->100..75%,  95..102->75..45%, 102..106->45..30%, >=106->30% */
    if (eff_dc <= t0) {
        return 100u;
    }
    if (eff_dc <= t1) {
        int32_t span = t1 - t0;
        int32_t over = eff_dc - t0;
        int32_t drop = (over * 25 + (span / 2)) / span;
        int32_t ceiling = 100 - drop;
        return (ceiling < 75) ? 75u : (uint32_t)ceiling;
    }
    if (eff_dc <= t2) {
        int32_t span = t2 - t1;
        int32_t over = eff_dc - t1;
        int32_t delta = 75 - (int32_t)p_high;
        int32_t drop = (over * delta + (span / 2)) / span;
        int32_t ceiling = 75 - drop;
        return (ceiling < (int32_t)p_high) ? p_high : (uint32_t)ceiling;
    }
    if (eff_dc < t3) {
        int32_t span = t3 - t2;
        int32_t over = eff_dc - t2;
        int32_t delta = (int32_t)p_high - (int32_t)p_floor;
        int32_t drop = (over * delta + (span / 2)) / span;
        int32_t ceiling = (int32_t)p_high - drop;
        return (ceiling < (int32_t)p_floor) ? p_floor : (uint32_t)ceiling;
    }
    return p_floor;
}

uint32_t apple_fan_ctrl_eval_fanless_temp(apple_fan_ctrl_t *ctrl,
                                          int32_t peak_deci_c,
                                          bool sensor_failed)
{
    if (ctrl == NULL) {
        return sensor_failed ? APPLE_SMC_ATTACH_FAIL_CEILING_PCT : 100u;
    }
    if (ctrl->cfg.fanless_start_dc <= 0 || ctrl->cfg.critical_temp_dc <= 0) {
        apple_fan_ctrl_default_config(&ctrl->cfg);
    }
    int32_t eff_dc = peak_deci_c;
    uint32_t ceiling = compute_fanless_dvfs_ceiling(ctrl, peak_deci_c, sensor_failed, &eff_dc);
    ctrl->recommended_dvfs_ceiling_pct = ceiling;
    ctrl->failsafe_active = (sensor_failed || eff_dc >= ctrl->cfg.critical_temp_dc);
    ctrl->hard_guard_active = (sensor_failed || eff_dc >= ctrl->cfg.hard_guard_temp_dc);
    return ceiling;
}

uint32_t apple_fan_ctrl_eval_fanless_snapshot(apple_fan_ctrl_t *ctrl,
                                              const apple_thermal_snapshot_t *therm,
                                              bool sensor_failed)
{
    if (ctrl == NULL) {
        return sensor_failed ? APPLE_SMC_ATTACH_FAIL_CEILING_PCT : 100u;
    }
    if (sensor_failed || therm == NULL) {
        return apple_fan_ctrl_eval_fanless_temp(ctrl, ctrl->last_weighted_temp_dc, true);
    }
    int32_t weighted_dc = apple_fan_ctrl_update_ema_temp(ctrl, therm);
    return apple_fan_ctrl_eval_fanless_temp(ctrl, weighted_dc, false);
}

static uint32_t compute_active_dvfs_ceiling(const apple_fan_ctrl_t *ctrl,
                                            int32_t peak_dc,
                                            bool sensor_failed)
{
    if (sensor_failed) {
        /* Active-cooled sensor loss: 50% ceiling + fail-safe max fan RPM */
        return 50u;
    }
    if (peak_dc >= ctrl->cfg.hard_guard_temp_dc) {
        /* >= 105.0 C hard thermal guard emergency floor */
        return 20u;
    }
    if (peak_dc >= ctrl->cfg.critical_temp_dc) {
        /* >= 95.0 C soft/critical thermal throttle */
        return 40u;
    }
    /* Active-cooled MacBook Pro (T6041): light soft throttle only above 88 C */
    if (peak_dc >= 880) {
        return 80u;
    }
    return 100u;
}

apple_smc_status_t apple_fan_ctrl_step(apple_fan_ctrl_t *ctrl,
                                       apple_smc_dev_t *smc,
                                       apple_thermal_snapshot_t *out_therm)
{
    if (ctrl == NULL || !ctrl->initialized || smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    apple_thermal_snapshot_t therm;
    apple_smc_status_t therm_st = apple_smc_read_thermals(smc, &therm);
    if (out_therm != NULL) {
        *out_therm = therm;
    }

    bool sensor_failed = (therm_st != APPLE_SMC_OK);
    if (sensor_failed) {
        ctrl->sensor_fail_streak++;
    } else {
        ctrl->sensor_fail_streak = 0u;
    }

    /* Fanless platform (M2 Air T8112: 85..106 C, M4 Air T8132: 94..112 C):
     * driven by EMA-smoothed, GPU-soak-weighted die temperature, zero fan writes. */
    if (ctrl->fan_count == 0u) {
        if (!sensor_failed && smc->m4_cpu_keys_present &&
            !ctrl->cfg.is_m4_fanless &&
            ctrl->cfg.fanless_start_dc == APPLE_THERMAL_FANLESS_START_DC &&
            ctrl->cfg.fanless_mid_dc == APPLE_THERMAL_FANLESS_MID_DC) {
            apple_fan_ctrl_apply_m4_fanless_curve(&ctrl->cfg);
        }
        int32_t weighted_dc = sensor_failed
                                  ? ctrl->last_weighted_temp_dc
                                  : apple_fan_ctrl_update_ema_temp(ctrl, &therm);
        int32_t eff_dc = weighted_dc;
        ctrl->recommended_dvfs_ceiling_pct =
            compute_fanless_dvfs_ceiling(ctrl, weighted_dc, sensor_failed, &eff_dc);
        bool critical_temp = (!sensor_failed) && (eff_dc >= ctrl->cfg.critical_temp_dc);
        bool hard_guard = (!sensor_failed) && (eff_dc >= ctrl->cfg.hard_guard_temp_dc);
        ctrl->failsafe_active = (sensor_failed || critical_temp);
        ctrl->hard_guard_active = (sensor_failed || hard_guard);
        return sensor_failed ? therm_st : APPLE_SMC_OK;
    }

    bool critical_temp = (!sensor_failed) && (therm.peak_deci_c >= ctrl->cfg.critical_temp_dc);
    bool hard_guard = (!sensor_failed) && (therm.peak_deci_c >= ctrl->cfg.hard_guard_temp_dc);
    ctrl->hard_guard_active = (sensor_failed || hard_guard);
    ctrl->recommended_dvfs_ceiling_pct =
        compute_active_dvfs_ceiling(ctrl, therm.peak_deci_c, sensor_failed);

    /* Refresh actual fan RPM telemetry (best-effort) */
    for (uint8_t i = 0u; i < ctrl->fan_count; i++) {
        uint32_t ac = 0u;
        if (smc_read_fan_rpm(smc, fan_key_for_index(i, 'A', 'c'), &ac) == APPLE_SMC_OK) {
            ctrl->fans[i].actual_rpm = ac;
        }
    }

    /* FAIL-SAFE MAX-RPM OVERRIDE: sensor read failure OR >= 95.0 C critical temp */
    if (sensor_failed || critical_temp) {
        ctrl->failsafe_active = true;
        apple_smc_status_t write_err = APPLE_SMC_OK;
        for (uint8_t i = 0u; i < ctrl->fan_count; i++) {
            ctrl->fans[i].target_rpm = ctrl->fans[i].max_rpm;
            ctrl->fans[i].forced_mode = true;
            apple_smc_status_t wst = smc_write_fan_target(smc, i, ctrl->fans[i].max_rpm);
            if (wst != APPLE_SMC_OK && write_err == APPLE_SMC_OK) {
                write_err = wst;
            }
        }
        return sensor_failed ? therm_st : write_err;
    }

    /* Normal closed-loop fixed-point PID control (64-bit intermediates prevent signed overflow) */
    ctrl->failsafe_active = false;
    int64_t error64 = (int64_t)therm.peak_deci_c - (int64_t)ctrl->cfg.target_temp_dc;
    if (error64 > 2000LL) {
        error64 = 2000LL;
    } else if (error64 < -2000LL) {
        error64 = -2000LL;
    }
    int32_t error = (int32_t)error64;

    /* Clamp integral accumulator to prevent windup */
    int64_t acc64 = (int64_t)ctrl->integral_acc + error64;
    if (acc64 > 1000LL) {
        acc64 = 1000LL;
    } else if (acc64 < 0LL) {
        acc64 = 0LL;
    }
    ctrl->integral_acc = (int32_t)acc64;

    int64_t deriv64 = ctrl->has_prev_error ? (error64 - (int64_t)ctrl->prev_error_dc) : 0LL;
    ctrl->prev_error_dc = error;
    ctrl->has_prev_error = true;

    int64_t pid_q8 = ((int64_t)ctrl->cfg.kp_q8 * error64) +
                     ((int64_t)ctrl->cfg.ki_q8 * (int64_t)ctrl->integral_acc) +
                     ((int64_t)ctrl->cfg.kd_q8 * deriv64);
    int64_t delta_rpm64 = pid_q8 / 256LL;
    if (delta_rpm64 < 0LL) {
        delta_rpm64 = 0LL;
    } else if (delta_rpm64 > 30000LL) {
        delta_rpm64 = 30000LL;
    }
    uint32_t delta_rpm = (uint32_t)delta_rpm64;

    apple_smc_status_t first_write_err = APPLE_SMC_OK;
    for (uint8_t i = 0u; i < ctrl->fan_count; i++) {
        apple_fan_channel_t *f = &ctrl->fans[i];
        uint64_t desired64 = (uint64_t)f->min_rpm + (uint64_t)delta_rpm;
        if (desired64 > (uint64_t)f->max_rpm) {
            desired64 = (uint64_t)f->max_rpm;
        }
        if (desired64 < (uint64_t)f->min_rpm) {
            desired64 = (uint64_t)f->min_rpm;
        }

        /* Apply slew-rate limiter during normal operation */
        if (ctrl->cfg.max_slew_rpm_per_step > 0u) {
            uint64_t max_up = (uint64_t)f->target_rpm + (uint64_t)ctrl->cfg.max_slew_rpm_per_step;
            uint64_t max_dn_cmp = desired64 + (uint64_t)ctrl->cfg.max_slew_rpm_per_step;
            if (desired64 > max_up) {
                desired64 = max_up;
            } else if ((uint64_t)f->target_rpm > max_dn_cmp) {
                desired64 = (uint64_t)f->target_rpm - (uint64_t)ctrl->cfg.max_slew_rpm_per_step;
            }
        }

        uint32_t desired = (uint32_t)desired64;
        f->target_rpm = desired;
        f->forced_mode = true;
        apple_smc_status_t wst = smc_write_fan_target(smc, i, desired);
        if (wst != APPLE_SMC_OK && first_write_err == APPLE_SMC_OK) {
            first_write_err = wst;
        }
    }

    return first_write_err;
}

/* ==========================================================================
 * Keyboard Backlight Control (LKSB 2B BE 0x0000..0x0FFF + LKSF Fade, KSB0 Fallback)
 * ========================================================================== */

uint16_t apple_smc_kbd_level_to_raw12(uint8_t level_0_255)
{
    /* Exact rounded linear scaling: 0 -> 0x0000, 255 -> 0x0FFF (4095) */
    uint32_t raw = (((uint32_t)level_0_255 * APPLE_SMC_KBD_BL_MAX_RAW) + 127u) / 255u;
    if (raw > APPLE_SMC_KBD_BL_MAX_RAW) {
        raw = APPLE_SMC_KBD_BL_MAX_RAW;
    }
    return (uint16_t)raw;
}

uint8_t apple_smc_kbd_raw12_to_level(uint16_t raw12)
{
    uint32_t clamped = (raw12 > APPLE_SMC_KBD_BL_MAX_RAW) ? APPLE_SMC_KBD_BL_MAX_RAW : (uint32_t)raw12;
    uint32_t level = ((clamped * 255u) + (APPLE_SMC_KBD_BL_MAX_RAW / 2u)) / APPLE_SMC_KBD_BL_MAX_RAW;
    if (level > 255u) {
        level = 255u;
    }
    return (uint8_t)level;
}

static apple_smc_status_t smc_probe_ksb0_size(apple_smc_dev_t *smc)
{
    if (smc->kbd_ksb0_size != 0u) {
        return APPLE_SMC_OK;
    }
    apple_smc_key_info_t info;
    apple_smc_status_t st = apple_smc_get_key_info(smc, APPLE_SMC_KEY_KSB0, &info);
    if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
        smc->kbd_ksb0_absent = true;
        return st;
    }
    if (st != APPLE_SMC_OK) {
        return st;
    }
    smc->kbd_ksb0_size = (info.size == 1u) ? 1u : 2u;
    return APPLE_SMC_OK;
}

apple_smc_status_t apple_smc_set_kbd_backlight(apple_smc_dev_t *smc,
                                               uint8_t level_0_255,
                                               uint16_t fade_ms)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (smc->kbd_lksb_absent && smc->kbd_ksb0_absent) {
        return APPLE_SMC_ERR_KEY_NOT_FND;
    }

    if (!smc->kbd_lksb_absent) {
        /* Program optional 2-byte big-endian fade duration (LKSF) before LKSB */
        if (!smc->kbd_fade_absent) {
            uint8_t fade_be[2];
            wr_be16(fade_be, fade_ms);
            apple_smc_status_t fst = apple_smc_write_key(smc, APPLE_SMC_KEY_LKSF,
                                                         fade_be, sizeof(fade_be));
            if (fst == APPLE_SMC_ERR_KEY_NOT_FND) {
                smc->kbd_fade_absent = true;
            } else if (fst != APPLE_SMC_OK) {
                return fst;
            }
        }

        uint8_t br_be[2];
        wr_be16(br_be, apple_smc_kbd_level_to_raw12(level_0_255));
        apple_smc_status_t st = apple_smc_write_key(smc, APPLE_SMC_KEY_LKSB,
                                                    br_be, sizeof(br_be));
        if (st == APPLE_SMC_OK) {
            smc->kbd_bl_level = level_0_255;
            smc->kbd_bl_level_valid = true;
            return APPLE_SMC_OK;
        }
        if (st != APPLE_SMC_ERR_KEY_NOT_FND) {
            return st;
        }
        smc->kbd_lksb_absent = true;
    }

    if (smc->kbd_ksb0_absent) {
        return APPLE_SMC_ERR_KEY_NOT_FND;
    }

    apple_smc_status_t pst = smc_probe_ksb0_size(smc);
    if (pst != APPLE_SMC_OK) {
        return pst;
    }

    apple_smc_status_t st;
    if (smc->kbd_ksb0_size == 1u) {
        st = apple_smc_write_key(smc, APPLE_SMC_KEY_KSB0, &level_0_255, 1u);
    } else {
        uint8_t br_be[2];
        wr_be16(br_be, apple_smc_kbd_level_to_raw12(level_0_255));
        st = apple_smc_write_key(smc, APPLE_SMC_KEY_KSB0, br_be, sizeof(br_be));
    }

    if (st == APPLE_SMC_OK) {
        smc->kbd_bl_level = level_0_255;
        smc->kbd_bl_level_valid = true;
    } else if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
        smc->kbd_ksb0_absent = true;
    }
    return st;
}

apple_smc_status_t apple_smc_get_kbd_backlight(apple_smc_dev_t *smc,
                                               uint8_t *out_level_0_255)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (out_level_0_255 == NULL) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }
    if (smc->kbd_lksb_absent && smc->kbd_ksb0_absent) {
        return APPLE_SMC_ERR_KEY_NOT_FND;
    }

    if (!smc->kbd_lksb_absent) {
        uint8_t raw[2] = { 0u, 0u };
        size_t n = 0u;
        apple_smc_status_t st = apple_smc_read_key(smc, APPLE_SMC_KEY_LKSB,
                                                   raw, sizeof(raw), &n);
        if (st == APPLE_SMC_OK) {
            uint8_t lvl = 0u;
            if (n >= 2u) {
                lvl = apple_smc_kbd_raw12_to_level(rd_be16(raw));
            } else if (n == 1u) {
                lvl = raw[0];
            } else {
                return APPLE_SMC_ERR_BAD_DATA;
            }
            smc->kbd_bl_level = lvl;
            smc->kbd_bl_level_valid = true;
            *out_level_0_255 = lvl;
            return APPLE_SMC_OK;
        }
        if (st != APPLE_SMC_ERR_KEY_NOT_FND) {
            return st;
        }
        smc->kbd_lksb_absent = true;
    }

    if (smc->kbd_ksb0_absent) {
        return APPLE_SMC_ERR_KEY_NOT_FND;
    }

    apple_smc_status_t pst = smc_probe_ksb0_size(smc);
    if (pst != APPLE_SMC_OK) {
        return pst;
    }

    uint8_t raw[2] = { 0u, 0u };
    size_t n = 0u;
    size_t req = (smc->kbd_ksb0_size == 1u) ? 1u : 2u;
    apple_smc_status_t st = apple_smc_read_key(smc, APPLE_SMC_KEY_KSB0, raw, req, &n);
    if (st == APPLE_SMC_OK) {
        uint8_t lvl = 0u;
        if (n >= 2u) {
            lvl = apple_smc_kbd_raw12_to_level(rd_be16(raw));
        } else if (n == 1u) {
            lvl = raw[0];
        } else {
            return APPLE_SMC_ERR_BAD_DATA;
        }
        smc->kbd_bl_level = lvl;
        smc->kbd_bl_level_valid = true;
        *out_level_0_255 = lvl;
        return APPLE_SMC_OK;
    }
    if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
        smc->kbd_ksb0_absent = true;
    }
    return st;
}

apple_smc_status_t apple_smc_kbd_backlight_suspend(apple_smc_dev_t *smc, uint16_t fade_ms)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (smc->kbd_bl_suspended) {
        /* Already suspended (e.g. lid closed before D0Exit): preserve original saved level */
        return APPLE_SMC_OK;
    }
    if (smc->kbd_lksb_absent && smc->kbd_ksb0_absent) {
        return APPLE_SMC_ERR_KEY_NOT_FND;
    }

    uint8_t cur_level = 0u;
    apple_smc_status_t st = apple_smc_get_kbd_backlight(smc, &cur_level);
    if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
        return st;
    }
    if (st != APPLE_SMC_OK) {
        if (!smc->kbd_bl_level_valid) {
            return st;
        }
        cur_level = smc->kbd_bl_level;
    }

    smc->kbd_bl_saved_level = cur_level;
    smc->kbd_bl_suspended = true;

    if (cur_level > 0u) {
        return apple_smc_set_kbd_backlight(smc, 0u, fade_ms);
    }
    return APPLE_SMC_OK;
}

apple_smc_status_t apple_smc_kbd_backlight_resume(apple_smc_dev_t *smc, uint16_t fade_ms)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (!smc->kbd_bl_suspended) {
        return APPLE_SMC_OK;
    }
    smc->kbd_bl_suspended = false;

    if (smc->kbd_lksb_absent && smc->kbd_ksb0_absent) {
        return APPLE_SMC_ERR_KEY_NOT_FND;
    }
    if (smc->kbd_bl_saved_level > 0u) {
        return apple_smc_set_kbd_backlight(smc, smc->kbd_bl_saved_level, fade_ms);
    }
    return APPLE_SMC_OK;
}

apple_smc_status_t apple_smc_sync_lid_backlight(apple_smc_dev_t *smc,
                                                bool lid_closed,
                                                uint16_t fade_ms)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (lid_closed) {
        return apple_smc_kbd_backlight_suspend(smc, fade_ms);
    }
    return apple_smc_kbd_backlight_resume(smc, fade_ms);
}

/* ==========================================================================
 * Ambient Light Sensor (ALSL / ALSC / ALI0 + Absent-Key Cache) & Auto Curve
 * ========================================================================== */

static apple_smc_status_t smc_read_als_key(apple_smc_dev_t *smc,
                                           uint32_t key,
                                           uint32_t *out_lux)
{
    apple_smc_key_info_t info;
    apple_smc_status_t st = apple_smc_get_key_info(smc, key, &info);
    if (st != APPLE_SMC_OK) {
        return st;
    }

    uint8_t raw[16];
    zero_bytes(raw, sizeof(raw));
    size_t req = (info.size > 0u && info.size <= sizeof(raw)) ? info.size : 4u;
    size_t n = 0u;
    st = apple_smc_read_key(smc, key, raw, req, &n);
    if (st != APPLE_SMC_OK) {
        return st;
    }

    if (info.type_fourcc == APPLE_SMC_TYPE_FLT && n >= 4u) {
        int32_t v = 0;
        if (!decode_ieee754_f32_scaled(raw, 1u, &v)) {
            return APPLE_SMC_ERR_BAD_DATA;
        }
        *out_lux = (v < 0) ? 0u : (uint32_t)v;
        return APPLE_SMC_OK;
    }
    if (info.type_fourcc == APPLE_SMC_TYPE_UI32 && n >= 4u) {
        *out_lux = rd_le32(raw);
        return APPLE_SMC_OK;
    }
    if (info.type_fourcc == APPLE_SMC_TYPE_UI16 && n >= 2u) {
        *out_lux = rd_le16(raw);
        return APPLE_SMC_OK;
    }
    if (info.type_fourcc == APPLE_SMC_TYPE_UI8 && n >= 1u) {
        *out_lux = raw[0];
        return APPLE_SMC_OK;
    }
    if (info.type_fourcc == APPLE_SMC_TYPE_FPE2 && n >= 2u) {
        *out_lux = (uint32_t)(rd_be16(raw) >> 2);
        return APPLE_SMC_OK;
    }
    if (n >= 4u) {
        *out_lux = rd_le32(raw);
        return APPLE_SMC_OK;
    }
    if (n >= 2u) {
        *out_lux = rd_le16(raw);
        return APPLE_SMC_OK;
    }
    if (n == 1u) {
        *out_lux = raw[0];
        return APPLE_SMC_OK;
    }
    return APPLE_SMC_ERR_BAD_DATA;
}

apple_smc_status_t apple_smc_read_als_lux(apple_smc_dev_t *smc, uint32_t *out_lux)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (out_lux == NULL) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    static const uint32_t als_keys[3] = {
        APPLE_SMC_KEY_ALSL,
        APPLE_SMC_KEY_ALSC,
        APPLE_SMC_KEY_ALI0
    };

    apple_smc_status_t last_err = APPLE_SMC_ERR_KEY_NOT_FND;
    for (size_t i = 0u; i < 3u; i++) {
        uint8_t bit = (uint8_t)(1u << i);
        if ((smc->als_absent_mask & bit) != 0u) {
            continue;
        }
        uint32_t lux = 0u;
        apple_smc_status_t st = smc_read_als_key(smc, als_keys[i], &lux);
        if (st == APPLE_SMC_OK) {
            smc->last_als_lux = lux;
            smc->als_valid = true;
            *out_lux = lux;
            return APPLE_SMC_OK;
        }
        if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
            smc->als_absent_mask |= bit;
        } else {
            last_err = st;
        }
    }

    return last_err;
}

uint8_t apple_smc_compute_auto_kbd_level(uint32_t lux)
{
    /*
     * Smooth monotonic inverse curve (pure integer piecewise-linear):
     *   0 lux (pitch dark)       -> 255 (100% keyboard backlight)
     *  10 lux (very dim room)    -> 220 (~86%)
     *  50 lux (dim indoor)       -> 150 (~59%)
     * 150 lux (moderate indoor)  ->  60 (~24%)
     * >= 300 lux (bright/day)    ->   0 (off to save battery)
     */
    static const struct {
        uint32_t lux;
        uint8_t  level;
    } curve[5] = {
        {   0u, 255u },
        {  10u, 220u },
        {  50u, 150u },
        { 150u,  60u },
        { 300u,   0u }
    };

    if (lux >= curve[4].lux) {
        return 0u;
    }

    for (size_t i = 0u; i < 4u; i++) {
        if (lux <= curve[i + 1u].lux) {
            uint32_t x0 = curve[i].lux;
            uint32_t x1 = curve[i + 1u].lux;
            uint32_t y0 = curve[i].level;
            uint32_t y1 = curve[i + 1u].level;
            uint32_t dx = x1 - x0;
            uint32_t dy = y0 - y1;
            uint32_t pos = lux - x0;
            uint32_t drop = (pos * dy + (dx / 2u)) / dx;
            return (drop >= y0) ? 0u : (uint8_t)(y0 - drop);
        }
    }
    return 0u;
}

uint8_t apple_smc_compute_auto_display_level(uint32_t lux)
{
    /*
     * Smooth monotonic auto-brightness curve for Retina display (0..100%, pure integer):
     *    0 lux (pitch dark)       ->  18%
     *   20 lux (dim bedroom)      ->  30%
     *   80 lux (indoor evening)   ->  48%
     *  250 lux (office lighting)  ->  72%
     * >= 1000 lux (bright day)    -> 100%
     */
    static const struct {
        uint32_t lux;
        uint8_t  pct;
    } curve[5] = {
        {    0u,  18u },
        {   20u,  30u },
        {   80u,  48u },
        {  250u,  72u },
        { 1000u, 100u }
    };

    if (lux >= curve[4].lux) {
        return 100u;
    }

    for (size_t i = 0u; i < 4u; i++) {
        if (lux <= curve[i + 1u].lux) {
            uint32_t x0 = curve[i].lux;
            uint32_t x1 = curve[i + 1u].lux;
            uint32_t y0 = curve[i].pct;
            uint32_t y1 = curve[i + 1u].pct;
            uint32_t dx = x1 - x0;
            uint32_t dy = y1 - y0;
            uint32_t pos = lux - x0;
            uint32_t rise = (pos * dy + (dx / 2u)) / dx;
            uint32_t out = y0 + rise;
            return (out > 100u) ? 100u : (uint8_t)out;
        }
    }
    return 100u;
}

static const apple_smc_soc_profile_t g_smc_soc_profiles[] = {
    {
        .soc_chip_id          = 0x8112u,
        .soc_name             = "Apple M2 (T8112)",
        .asc_base             = APPLE_SMC_T8112_BASE,
        .asc_size             = APPLE_SMC_T8112_SIZE,
        .mailbox_base         = APPLE_SMC_T8112_MAILBOX_BASE,
        .sram_base            = APPLE_SMC_T8112_SRAM_BASE,
        .sram_size            = APPLE_SMC_T8112_SRAM_SIZE,
        .shmem_pa_hint        = APPLE_SMC_T8112_SHMEM_PA,
        .irq_base             = APPLE_SMC_T8112_IRQ_BASE,
        .irq_recv_not_empty   = APPLE_SMC_T8112_IRQ_RECV_NOT_EMPTY,
        .irq_el2_remapped_spi = 0u
    },
    {
        .soc_chip_id          = 0x8132u,
        .soc_name             = "Apple M4 (T8132)",
        .asc_base             = APPLE_SMC_T8132_BASE,
        .asc_size             = APPLE_SMC_T8132_SIZE,
        .mailbox_base         = APPLE_SMC_T8132_MAILBOX_BASE,
        .sram_base            = APPLE_SMC_T8132_SRAM_BASE,
        .sram_size            = APPLE_SMC_T8132_SRAM_SIZE,
        .shmem_pa_hint        = 0ULL,
        .irq_base             = APPLE_SMC_T8132_IRQ_BASE,
        .irq_recv_not_empty   = APPLE_SMC_T8132_IRQ_RECV_NOT_EMPTY,
        .irq_el2_remapped_spi = APPLE_SMC_EL2_REMAPPED_SPI
    },
    {
        .soc_chip_id          = 0x6040u,
        .soc_name             = "Apple M4 Pro (T6040)",
        .asc_base             = APPLE_SMC_T6040_BASE,
        .asc_size             = APPLE_SMC_T6040_SIZE,
        .mailbox_base         = APPLE_SMC_T6040_MAILBOX_BASE,
        .sram_base            = APPLE_SMC_T6040_SRAM_BASE,
        .sram_size            = APPLE_SMC_T6040_SRAM_SIZE,
        .shmem_pa_hint        = 0ULL,
        .irq_base             = APPLE_SMC_T6040_IRQ_BASE,
        .irq_recv_not_empty   = APPLE_SMC_T6040_IRQ_RECV_NOT_EMPTY,
        .irq_el2_remapped_spi = APPLE_SMC_EL2_REMAPPED_SPI
    },
    {
        .soc_chip_id          = 0x6041u,
        .soc_name             = "Apple M4 Max (T6041)",
        .asc_base             = APPLE_SMC_T6041_BASE,
        .asc_size             = APPLE_SMC_T6041_SIZE,
        .mailbox_base         = APPLE_SMC_T6041_MAILBOX_BASE,
        .sram_base            = APPLE_SMC_T6041_SRAM_BASE,
        .sram_size            = APPLE_SMC_T6041_SRAM_SIZE,
        .shmem_pa_hint        = 0ULL,
        .irq_base             = APPLE_SMC_T6041_IRQ_BASE,
        .irq_recv_not_empty   = APPLE_SMC_T6041_IRQ_RECV_NOT_EMPTY,
        .irq_el2_remapped_spi = APPLE_SMC_EL2_REMAPPED_SPI
    }
};

const apple_smc_soc_profile_t *apple_smc_get_soc_profile(uint32_t soc_chip_id)
{
    size_t count = sizeof(g_smc_soc_profiles) / sizeof(g_smc_soc_profiles[0]);
    for (size_t i = 0u; i < count; i++) {
        if (g_smc_soc_profiles[i].soc_chip_id == soc_chip_id) {
            return &g_smc_soc_profiles[i];
        }
    }
    return NULL;
}

const apple_smc_soc_profile_t *apple_smc_lookup_profile_by_pa(uint64_t asc_or_mbox_pa)
{
    if (asc_or_mbox_pa == 0ULL) {
        return NULL;
    }
    size_t count = sizeof(g_smc_soc_profiles) / sizeof(g_smc_soc_profiles[0]);
    for (size_t i = 0u; i < count; i++) {
        if (g_smc_soc_profiles[i].asc_base == asc_or_mbox_pa ||
            g_smc_soc_profiles[i].mailbox_base == asc_or_mbox_pa) {
            return &g_smc_soc_profiles[i];
        }
    }
    return NULL;
}

bool apple_smc_is_valid_rx_irq(uint64_t asc_or_mbox_pa, uint32_t raw_irq_vector)
{
    if (raw_irq_vector == 0u || raw_irq_vector > APPLE_SMC_GICV3_MAX_SPI) {
        return false;
    }

    const apple_smc_soc_profile_t *prof = apple_smc_lookup_profile_by_pa(asc_or_mbox_pa);
    if (prof != NULL) {
        if (prof->irq_recv_not_empty != 0u && raw_irq_vector == prof->irq_recv_not_empty) {
            return true;
        }
        if (prof->irq_el2_remapped_spi != 0u && raw_irq_vector == prof->irq_el2_remapped_spi) {
            return true;
        }
        return false;
    }

    /* Even with an unknown/unmatched BAR, always accept the deterministic EL2 remapped SPI (725),
     * and never connect known send-empty/recv-empty storm lines:
     *   T8112:       [499, 500, 502] are non-RX/storm lines (only 501 is I2A recv-not-empty).
     *   T6040/T6041: [996, 997, 998] are non-RX/storm lines (only 999 is I2A recv-not-empty). */
    if (raw_irq_vector == APPLE_SMC_EL2_REMAPPED_SPI) {
        return true;
    }
    if ((raw_irq_vector >= APPLE_SMC_T8112_IRQ_BASE &&
         raw_irq_vector <= 502u &&
         raw_irq_vector != APPLE_SMC_T8112_IRQ_RECV_NOT_EMPTY) ||
        (raw_irq_vector >= APPLE_SMC_T6041_IRQ_BASE &&
         raw_irq_vector < APPLE_SMC_T6041_IRQ_RECV_NOT_EMPTY)) {
        return false;
    }

    return true;
}

bool apple_smc_is_valid_rx_irq_for_soc(uint32_t soc_chip_id,
                                       uint64_t asc_or_mbox_pa,
                                       uint32_t raw_irq_vector)
{
    if (raw_irq_vector == 0u || raw_irq_vector > APPLE_SMC_GICV3_MAX_SPI) {
        return false;
    }
    const apple_smc_soc_profile_t *prof = apple_smc_get_soc_profile(soc_chip_id);
    if (prof != NULL) {
        if (prof->irq_recv_not_empty != 0u && raw_irq_vector == prof->irq_recv_not_empty) {
            return true;
        }
        if (prof->irq_el2_remapped_spi != 0u && raw_irq_vector == prof->irq_el2_remapped_spi) {
            return true;
        }
        return false;
    }
    return apple_smc_is_valid_rx_irq(asc_or_mbox_pa, raw_irq_vector);
}

/* ==========================================================================
 * Touch ID Mechanical Power Button (NTAP, bHLD, 0x720106xx) & Debounce Engine
 * ========================================================================== */

apple_smc_status_t apple_smc_enable_notifications(apple_smc_dev_t *smc)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (smc->ntap_absent) {
        return APPLE_SMC_ERR_KEY_NOT_FND;
    }

    uint8_t en = 1u;
    apple_smc_status_t st = apple_smc_write_key(smc, APPLE_SMC_KEY_NTAP, &en, 1u);
    if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
        smc->ntap_absent = true;
    }
    return st;
}

apple_smc_status_t apple_smc_read_pwrbtn_held(apple_smc_dev_t *smc, bool *out_held)
{
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (out_held == NULL) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }
    if (smc->bhld_absent) {
        return APPLE_SMC_ERR_KEY_NOT_FND;
    }

    uint8_t raw[4] = { 0u, 0u, 0u, 0u };
    size_t n = 0u;
    apple_smc_status_t st = apple_smc_read_key(smc, APPLE_SMC_KEY_BHLD, raw, sizeof(raw), &n);
    if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
        smc->bhld_absent = true;
        return st;
    }
    if (st == APPLE_SMC_ERR_PROTO || st == APPLE_SMC_ERR_BAD_DATA) {
        /* Fallback if firmware exposes bHLD as 1-byte or 2-byte key */
        apple_smc_key_info_t info;
        if (apple_smc_get_key_info(smc, APPLE_SMC_KEY_BHLD, &info) != APPLE_SMC_OK ||
            info.size == 0u || info.size > sizeof(raw)) {
            return st;
        }
        st = apple_smc_read_key(smc, APPLE_SMC_KEY_BHLD, raw, info.size, &n);
        if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
            smc->bhld_absent = true;
            return st;
        }
    }
    if (st != APPLE_SMC_OK) {
        return st;
    }

    uint32_t val = 0u;
    if (n >= 4u) {
        val = rd_le32(raw);
    } else if (n >= 2u) {
        val = (uint32_t)rd_le16(raw);
    } else if (n == 1u) {
        val = (uint32_t)raw[0];
    } else {
        return APPLE_SMC_ERR_BAD_DATA;
    }

    bool held = ((val & 0x01u) != 0u);
    smc->pwrbtn_pressed = held;
    smc->pwrbtn_valid = true;
    *out_held = held;
    return APPLE_SMC_OK;
}

void apple_smc_pwrbtn_init(apple_smc_pwrbtn_t *pb, bool enabled, uint32_t debounce_ms)
{
    if (pb == NULL) {
        return;
    }
    zero_bytes(pb, sizeof(*pb));
    pb->enabled     = enabled;
    pb->debounce_ms = (debounce_ms == 0u) ? APPLE_SMC_PWRBTN_DEFAULT_DEBOUNCE_MS : debounce_ms;
    pb->initialized = true;
}

void apple_smc_pwrbtn_seed_baseline(apple_smc_pwrbtn_t *pb, bool initial_held)
{
    if (pb == NULL || !pb->initialized) {
        return;
    }
    pb->held         = initial_held;
    pb->has_baseline = true;
}

bool apple_smc_pwrbtn_update(apple_smc_pwrbtn_t *pb, bool is_held, uint64_t now_ms)
{
    if (pb == NULL || !pb->initialized) {
        return false;
    }

    bool prev_held = pb->held;
    pb->held         = is_held;
    pb->has_baseline = true;

    /* Only fire on rising press edge (0 -> 1); sustained hold (1 -> 1) and release (1 -> 0)
     * produce zero extra pulses so long-hold hardware force-off is never disrupted. */
    if (!prev_held && is_held) {
        if (!pb->enabled) {
            return false;
        }
        if (pb->has_triggered) {
            uint64_t elapsed = (now_ms >= pb->last_trigger_ms)
                                   ? (now_ms - pb->last_trigger_ms)
                                   : 0ULL;
            if (elapsed < (uint64_t)pb->debounce_ms) {
                pb->debounced_count++;
                return false;
            }
        }
        pb->has_triggered   = true;
        pb->last_trigger_ms = now_ms;
        pb->pulse_count++;
        return true;
    }

    return false;
}

bool apple_smc_pwrbtn_on_notification(apple_smc_pwrbtn_t *pb, uint32_t note, uint64_t now_ms)
{
    uint8_t subtype = 0u;
    bool pressed = false;
    if (!apple_smc_decode_btn_notification(note, &subtype, &pressed)) {
        return false;
    }
    if (subtype != APPLE_SMC_BTN_TOUCHID && subtype != APPLE_SMC_BTN_POWER) {
        return false;
    }
    return apple_smc_pwrbtn_update(pb, pressed, now_ms);
}

/* ==========================================================================
 * Battery Charge Limit (CH0C) & MagSafe 3 LED (ACLC) Hysteresis State Machine
 * ========================================================================== */

static uint32_t clim_normalize_hyst(uint32_t hysteresis_pct)
{
    if (hysteresis_pct == 0u) {
        return APPLE_SMC_CHARGE_LIMIT_DEFAULT_HYST_PCT;
    }
    if (hysteresis_pct < APPLE_SMC_CHARGE_LIMIT_MIN_HYST_PCT) {
        return APPLE_SMC_CHARGE_LIMIT_MIN_HYST_PCT;
    }
    if (hysteresis_pct > APPLE_SMC_CHARGE_LIMIT_MAX_HYST_PCT) {
        return APPLE_SMC_CHARGE_LIMIT_MAX_HYST_PCT;
    }
    return hysteresis_pct;
}

static bool clim_probe_key_size(apple_smc_dev_t *smc,
                                uint32_t key,
                                uint8_t min_size,
                                uint8_t exact_size,
                                uint8_t *out_size)
{
    apple_smc_key_info_t info;
    apple_smc_status_t st = apple_smc_get_key_info(smc, key, &info);
    if (st != APPLE_SMC_OK) {
        return false;
    }
    if (info.size == 0u || info.size > 4u) {
        return false;
    }
    if (exact_size != 0u && info.size != exact_size) {
        return false;
    }
    if (info.size < min_size) {
        return false;
    }
    if (out_size != NULL) {
        *out_size = info.size;
    }
    return true;
}

static void clim_probe_aclc(apple_charge_limit_t *clim, apple_smc_dev_t *smc)
{
    if (clim->aclc_probed || smc == NULL || !smc->initialized) {
        return;
    }
    apple_smc_key_info_t info;
    apple_smc_status_t ist = apple_smc_get_key_info(smc, APPLE_SMC_KEY_ACLC, &info);
    if (ist == APPLE_SMC_OK && info.size == 0u) {
        clim->aclc_probed    = true;
        clim->aclc_supported = false;
        clim->aclc_raw       = APPLE_SMC_MAGSAFE_LED_UNSUPPORTED;
        return;
    }
    uint8_t aclc = 0u;
    apple_smc_status_t st = smc_read_u8(smc, APPLE_SMC_KEY_ACLC, &aclc);
    if (st == APPLE_SMC_OK) {
        clim->aclc_probed    = true;
        clim->aclc_supported = true;
        clim->aclc_raw       = aclc;
    } else if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
        clim->aclc_probed    = true;
        clim->aclc_supported = false;
        clim->aclc_raw       = APPLE_SMC_MAGSAFE_LED_UNSUPPORTED;
    }
}

typedef struct {
    uint32_t key;
    bool     is_chte;
    bool     is_ch0b;
} clim_key_cand_t;

static apple_smc_status_t clim_try_write_candidate(apple_charge_limit_t *clim,
                                                   apple_smc_dev_t *smc,
                                                   const clim_key_cand_t *cand,
                                                   uint8_t val)
{
    apple_smc_key_info_t info;
    apple_smc_status_t ist = apple_smc_get_key_info(smc, cand->key, &info);
    if (ist != APPLE_SMC_OK) {
        return ist;
    }
    if (cand->is_chte) {
        if (info.size != 4u) {
            return APPLE_SMC_ERR_BAD_DATA;
        }
        uint8_t chte[4] = { (uint8_t)(val ? 1u : 0u), 0u, 0u, 0u };
        apple_smc_status_t wst = apple_smc_write_key(smc, cand->key, chte, sizeof(chte));
        if (wst == APPLE_SMC_OK) {
            clim->chte_mode = true;
            clim->ch0b_mode = false;
        }
        return wst;
    }

    if (info.size == 0u || info.size > 4u) {
        return APPLE_SMC_ERR_BAD_DATA;
    }
    uint8_t buf[4] = { val, 0u, 0u, 0u };
    apple_smc_status_t wst = apple_smc_write_key(smc, cand->key, buf, info.size);
    if (wst == APPLE_SMC_OK) {
        clim->chte_mode = false;
        clim->ch0b_mode = cand->is_ch0b;
    }
    return wst;
}

static apple_smc_status_t clim_write_ch0c(apple_charge_limit_t *clim,
                                          apple_smc_dev_t *smc,
                                          uint8_t val)
{
    /* System FW 27.0 (Tahoe/macOS 26-27) & M4 Apple Silicon SMC firmware may expose
     * 1-byte CH0C, 4-byte CHTE ({0x01,0,0,0} inhibit / {0,0,0,0} allow), or 1-byte CH0B,
     * and legacy keys can appear as zero-size placeholders (DataSize == 0). Try the
     * active mode first, then cascade cleanly across the remaining candidates if any
     * write fails or hits a zero-size placeholder. */
    static const clim_key_cand_t k_order_ch0c[3] = {
        { APPLE_SMC_KEY_CH0C, false, false },
        { APPLE_SMC_KEY_CHTE, true,  false },
        { APPLE_SMC_KEY_CH0B, false, true  }
    };
    static const clim_key_cand_t k_order_chte[3] = {
        { APPLE_SMC_KEY_CHTE, true,  false },
        { APPLE_SMC_KEY_CH0C, false, false },
        { APPLE_SMC_KEY_CH0B, false, true  }
    };
    static const clim_key_cand_t k_order_ch0b[3] = {
        { APPLE_SMC_KEY_CH0B, false, true  },
        { APPLE_SMC_KEY_CHTE, true,  false },
        { APPLE_SMC_KEY_CH0C, false, false }
    };

    const clim_key_cand_t *order = clim->chte_mode ? k_order_chte
                                 : (clim->ch0b_mode ? k_order_ch0b : k_order_ch0c);

    apple_smc_status_t first_err = APPLE_SMC_ERR_KEY_NOT_FND;
    for (size_t i = 0u; i < 3u; i++) {
        apple_smc_status_t st = clim_try_write_candidate(clim, smc, &order[i], val);
        if (st == APPLE_SMC_OK) {
            clim->ch0c_raw      = val;
            clim->inhibiting    = (val != 0u);
            clim->ch0c_modified = (val != 0u);
            return APPLE_SMC_OK;
        }
        if (i == 0u) {
            first_err = st;
        }
    }
    return first_err;
}

static apple_smc_status_t clim_write_aclc(apple_charge_limit_t *clim,
                                          apple_smc_dev_t *smc,
                                          uint8_t val,
                                          bool manual)
{
    apple_smc_status_t st = apple_smc_write_key(smc, APPLE_SMC_KEY_ACLC, &val, 1u);
    if (st == APPLE_SMC_OK) {
        clim->aclc_probed    = true;
        clim->aclc_supported = true;
        clim->aclc_raw       = val;
        clim->aclc_modified  = (val != APPLE_SMC_MAGSAFE_LED_AUTO);
        if (manual) {
            clim->aclc_manual = (val != APPLE_SMC_MAGSAFE_LED_AUTO);
        }
    } else if (st == APPLE_SMC_ERR_KEY_NOT_FND) {
        clim->aclc_probed    = true;
        clim->aclc_supported = false;
        clim->aclc_modified  = false;
        clim->aclc_manual    = false;
        clim->aclc_raw       = APPLE_SMC_MAGSAFE_LED_UNSUPPORTED;
    }
    return st;
}

void apple_charge_limit_init(apple_charge_limit_t *clim)
{
    if (clim == NULL) {
        return;
    }
    zero_bytes(clim, sizeof(*clim));
    clim->limit_pct      = 0u; /* Disabled by default -> standard 100% until opted in */
    clim->hysteresis_pct = APPLE_SMC_CHARGE_LIMIT_DEFAULT_HYST_PCT;
    clim->flags          = APPLE_SMC_CHARGE_LIMIT_FLAG_SYNC_LED;
    clim->ch0c_raw       = 0u;
    clim->aclc_raw       = APPLE_SMC_MAGSAFE_LED_UNSUPPORTED;
    clim->initialized    = true;
}

void apple_charge_limit_probe_hw(apple_charge_limit_t *clim, apple_smc_dev_t *smc)
{
    if (clim == NULL || !clim->initialized || smc == NULL || !smc->initialized) {
        return;
    }
    uint8_t raw[4] = { 0u, 0u, 0u, 0u };
    uint8_t key_size = 0u;
    size_t read_len = 0u;

    /* System FW 27.0 (Tahoe/macOS 26-27) & M4 SMC audit: check actual readable payload
     * size (size >= 1 for CH0C/CH0B, size == 4 for CHTE) and ignore zero-size placeholders. */
    if (clim_probe_key_size(smc, APPLE_SMC_KEY_CH0C, 1u, 0u, &key_size) &&
        apple_smc_read_key(smc, APPLE_SMC_KEY_CH0C, raw, key_size, &read_len) == APPLE_SMC_OK &&
        read_len >= 1u) {
        clim->ch0c_raw  = raw[0];
        clim->chte_mode = false;
        clim->ch0b_mode = false;
    } else if (clim_probe_key_size(smc, APPLE_SMC_KEY_CHTE, 4u, 4u, &key_size) &&
               apple_smc_read_key(smc, APPLE_SMC_KEY_CHTE, raw, 4u, &read_len) == APPLE_SMC_OK &&
               read_len == 4u) {
        clim->chte_mode = true;
        clim->ch0b_mode = false;
        clim->ch0c_raw  = (raw[0] != 0u || raw[3] != 0u) ? 1u : 0u;
    } else if (clim_probe_key_size(smc, APPLE_SMC_KEY_CH0B, 1u, 0u, &key_size) &&
               apple_smc_read_key(smc, APPLE_SMC_KEY_CH0B, raw, key_size, &read_len) == APPLE_SMC_OK &&
               read_len >= 1u) {
        clim->chte_mode = false;
        clim->ch0b_mode = true;
        clim->ch0c_raw  = raw[0];
    }
    clim_probe_aclc(clim, smc);
}

apple_smc_status_t apple_charge_limit_configure(apple_charge_limit_t *clim,
                                                apple_smc_dev_t *smc,
                                                uint32_t limit_pct,
                                                uint32_t hysteresis_pct,
                                                uint32_t flags)
{
    if (clim == NULL || !clim->initialized) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }
    if (limit_pct != 0u &&
        (limit_pct < APPLE_SMC_CHARGE_LIMIT_MIN_PCT ||
         limit_pct > APPLE_SMC_CHARGE_LIMIT_MAX_PCT)) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }

    uint32_t norm_hyst  = clim_normalize_hyst(hysteresis_pct);
    uint32_t norm_flags = flags & APPLE_SMC_CHARGE_LIMIT_FLAG_SYNC_LED;

    clim->limit_pct      = limit_pct;
    clim->hysteresis_pct = norm_hyst;
    clim->flags          = norm_flags;

    if (limit_pct == 0u) {
        /* Disabling charge limit: immediately clear CH0C=0x00 and restore ACLC=0x00 (auto) */
        if (smc != NULL && smc->initialized) {
            apple_smc_status_t first_err = APPLE_SMC_OK;
            if (clim->inhibiting || clim->ch0c_modified) {
                apple_smc_status_t cst = clim_write_ch0c(clim, smc, 0x00u);
                if (cst != APPLE_SMC_OK) {
                    clim->inhibiting = false;
                    first_err = cst;
                }
            }
            if (clim->aclc_modified) {
                apple_smc_status_t lst = clim_write_aclc(clim, smc, APPLE_SMC_MAGSAFE_LED_AUTO, false);
                clim->aclc_manual = false;
                if (lst != APPLE_SMC_OK && lst != APPLE_SMC_ERR_KEY_NOT_FND &&
                    first_err == APPLE_SMC_OK) {
                    first_err = lst;
                }
            }
            return first_err;
        }
        clim->inhibiting = false;
        return APPLE_SMC_OK;
    }

    /* If SYNC_MAGSAFE_LED was turned off while we had forced green, restore ACLC to auto */
    if ((norm_flags & APPLE_SMC_CHARGE_LIMIT_FLAG_SYNC_LED) == 0u &&
        !clim->aclc_manual && clim->aclc_modified &&
        smc != NULL && smc->initialized) {
        (void)clim_write_aclc(clim, smc, APPLE_SMC_MAGSAFE_LED_AUTO, false);
    }

    return APPLE_SMC_OK;
}

apple_smc_status_t apple_charge_limit_update(apple_charge_limit_t *clim,
                                             apple_smc_dev_t *smc,
                                             bool ac_online,
                                             uint32_t soc_pct)
{
    if (clim == NULL || !clim->initialized) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }
    clim->last_soc_pct = (soc_pct > 100u) ? 100u : soc_pct;

    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }

    if (clim->limit_pct == 0u) {
        /* Disabled: ensure any lingering inhibition/LED override is cleared */
        apple_smc_status_t first_err = APPLE_SMC_OK;
        if (clim->inhibiting || clim->ch0c_modified) {
            apple_smc_status_t cst = clim_write_ch0c(clim, smc, 0x00u);
            if (cst != APPLE_SMC_OK) {
                first_err = cst;
            }
        }
        if (!clim->aclc_manual && clim->aclc_modified) {
            apple_smc_status_t lst = clim_write_aclc(clim, smc, APPLE_SMC_MAGSAFE_LED_AUTO, false);
            if (lst != APPLE_SMC_OK && lst != APPLE_SMC_ERR_KEY_NOT_FND &&
                first_err == APPLE_SMC_OK) {
                first_err = lst;
            }
        }
        return first_err;
    }

    uint32_t resume_pct = (clim->limit_pct > clim->hysteresis_pct)
                              ? (clim->limit_pct - clim->hysteresis_pct)
                              : 0u;
    bool sync_led = ((clim->flags & APPLE_SMC_CHARGE_LIMIT_FLAG_SYNC_LED) != 0u);

    if (ac_online && clim->last_soc_pct >= clim->limit_pct) {
        /* Engage charge inhibit (CH0C = 0x01) + optional MagSafe green LED (ACLC = 0x02) */
        if (!clim->inhibiting || clim->ch0c_raw != 0x01u) {
            apple_smc_status_t cst = clim_write_ch0c(clim, smc, 0x01u);
            if (cst != APPLE_SMC_OK) {
                return cst;
            }
        }
        if (sync_led && !clim->aclc_manual) {
            clim_probe_aclc(clim, smc);
            if (clim->aclc_supported && clim->aclc_raw != APPLE_SMC_MAGSAFE_LED_GREEN) {
                (void)clim_write_aclc(clim, smc, APPLE_SMC_MAGSAFE_LED_GREEN, false);
            }
        }
        return APPLE_SMC_OK;
    }

    if (!ac_online || clim->last_soc_pct <= resume_pct) {
        /* Release charge inhibit (CH0C = 0x00) and restore MagSafe LED to auto (ACLC = 0x00) */
        apple_smc_status_t first_err = APPLE_SMC_OK;
        if (clim->inhibiting || clim->ch0c_modified) {
            apple_smc_status_t cst = clim_write_ch0c(clim, smc, 0x00u);
            if (cst != APPLE_SMC_OK) {
                first_err = cst;
            }
        }
        if (!clim->aclc_manual && clim->aclc_modified) {
            apple_smc_status_t lst = clim_write_aclc(clim, smc, APPLE_SMC_MAGSAFE_LED_AUTO, false);
            if (lst != APPLE_SMC_OK && lst != APPLE_SMC_ERR_KEY_NOT_FND &&
                first_err == APPLE_SMC_OK) {
                first_err = lst;
            }
        }
        return first_err;
    }

    /* Deadband (resume_pct < soc_pct < limit_pct while AC online): hold current state cleanly */
    return APPLE_SMC_OK;
}

apple_smc_status_t apple_charge_limit_set_magsafe_led(apple_charge_limit_t *clim,
                                                      apple_smc_dev_t *smc,
                                                      uint32_t mode)
{
    if (clim == NULL || !clim->initialized || mode > APPLE_SMC_MAGSAFE_LED_ERROR_BLINK) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }
    if (clim->aclc_probed && !clim->aclc_supported) {
        return APPLE_SMC_ERR_KEY_NOT_FND;
    }
    return clim_write_aclc(clim, smc, (uint8_t)mode, true);
}

apple_smc_status_t apple_charge_limit_failsafe_restore(apple_charge_limit_t *clim,
                                                       apple_smc_dev_t *smc)
{
    if (clim == NULL || !clim->initialized) {
        return APPLE_SMC_ERR_INVALID_ARG;
    }
    if (smc == NULL || !smc->initialized) {
        return APPLE_SMC_ERR_NOT_INIT;
    }

    /* CRITICAL SAFETY INVARIANT: on unload / D0Exit / ReleaseHardware, ALWAYS restore
     * CH0C=0x00 and ACLC=0x00 if we modified them so the MacBook can never be left unable
     * to charge! Preserve limit_pct so D0Entry cleanly re-applies policy after resume. */
    apple_smc_status_t first_err = APPLE_SMC_OK;
    if (clim->inhibiting || clim->ch0c_modified) {
        apple_smc_status_t cst = clim_write_ch0c(clim, smc, 0x00u);
        clim->inhibiting = false;
        if (cst != APPLE_SMC_OK) {
            first_err = cst;
        }
    }
    if (clim->aclc_modified) {
        apple_smc_status_t lst = clim_write_aclc(clim, smc, APPLE_SMC_MAGSAFE_LED_AUTO, false);
        clim->aclc_manual = false;
        if (lst != APPLE_SMC_OK && lst != APPLE_SMC_ERR_KEY_NOT_FND &&
            first_err == APPLE_SMC_OK) {
            first_err = lst;
        }
    }
    return first_err;
}

/* ==========================================================================
 * Keyboard Auto-Backlight Manual Override (F5/F6) Yield Tracker
 * ========================================================================== */

void apple_kbd_auto_bl_init(apple_kbd_auto_bl_t *bl, bool auto_enabled)
{
    if (bl == NULL) {
        return;
    }
    zero_bytes(bl, sizeof(*bl));
    bl->auto_enabled = auto_enabled;
}

void apple_kbd_auto_bl_set_enabled(apple_kbd_auto_bl_t *bl, bool auto_enabled)
{
    if (bl == NULL) {
        return;
    }
    bl->auto_enabled       = auto_enabled;
    bl->last_written_valid = false;
}

void apple_kbd_auto_bl_record_write(apple_kbd_auto_bl_t *bl, uint8_t written_level)
{
    if (bl == NULL) {
        return;
    }
    bl->last_written_level = written_level;
    bl->last_written_valid = true;
}

bool apple_kbd_auto_bl_check_yield(apple_kbd_auto_bl_t *bl, uint32_t current_hw_raw)
{
    if (bl == NULL || !bl->auto_enabled || !bl->last_written_valid) {
        return false;
    }
    if (current_hw_raw == 0xFFFFFFFFu) {
        return false;
    }
    uint8_t cur_lvl = (current_hw_raw > 255u) ? 255u : (uint8_t)current_hw_raw;
    if (cur_lvl != bl->last_written_level) {
        bl->auto_enabled       = false;
        bl->last_written_valid = false;
        bl->manual_yield_count++;
        return true;
    }
    return false;
}

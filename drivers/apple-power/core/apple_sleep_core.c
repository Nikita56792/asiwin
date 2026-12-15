/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Windows 11 ARM64 Modern Standby (S0ix / DRIPS) &
 * Lid-Closed Ultra-Low-Power Sleep Core Engine Implementation
 *
 * Pure freestanding C11: zero libc, zero FPU/floating-point, zero Windows headers.
 */

#include "apple_sleep_core.h"

/* ==========================================================================
 * Freestanding Memory Helpers (Zero Libc Dependencies)
 * ========================================================================== */

static void sleep_zero_mem(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < len; i++) {
        p[i] = 0u;
    }
}

static uint32_t sleep_abs_i32_to_u32(int32_t val)
{
    if (val >= 0) {
        return (uint32_t)val;
    }
    /* Avoid UB on INT32_MIN by casting to int64_t first */
    return (uint32_t)(-(int64_t)val);
}

static uint32_t sleep_sample_discharge_mw(const apple_sleep_batt_sample_t *batt)
{
    if (batt == NULL || !batt->valid || batt->ac_online) {
        return 0u;
    }
    if (batt->rate_mw < 0 && batt->rate_mw != INT32_MIN) {
        return sleep_abs_i32_to_u32(batt->rate_mw);
    }
    if (batt->current_ma < 0) {
        uint32_t ma = sleep_abs_i32_to_u32(batt->current_ma);
        uint32_t mv = (batt->voltage_mv > 0u) ? batt->voltage_mv : APPLE_SLEEP_DEFAULT_VOLTAGE_MV;
        return (uint32_t)(((uint64_t)ma * (uint64_t)mv) / 1000ULL);
    }
    return 0u;
}

static uint64_t sleep_call_hvc(const apple_sleep_engine_t *eng,
                               uint64_t op,
                               uint64_t arg1,
                               uint64_t arg2)
{
    if (eng == NULL || eng->ops.hvc_call == NULL) {
        return APPLE_SLEEP_SMCCC_NOT_SUPPORTED;
    }
    return eng->ops.hvc_call(eng->ops.ctx, HV_WIN_HVC_SLEEP_CTRL, op, arg1, arg2);
}

/* ==========================================================================
 * Public Decode & Power-Drain Math Helpers
 * ========================================================================== */

bool apple_sleep_hvc_is_error(uint64_t ret)
{
    return (ret & APPLE_SLEEP_SMCCC_ERR_BIT) != 0ULL;
}

bool apple_sleep_decode_exit_ret(uint64_t ret,
                                 uint32_t *out_wake_reason,
                                 uint64_t *out_residency_us)
{
    if (apple_sleep_hvc_is_error(ret)) {
        return false;
    }
    if (out_wake_reason != NULL) {
        *out_wake_reason = (uint32_t)(ret & APPLE_SLEEP_EXIT_WAKE_MASK);
    }
    if (out_residency_us != NULL) {
        *out_residency_us = (ret >> APPLE_SLEEP_EXIT_RES_SHIFT) & APPLE_SLEEP_EXIT_RES_MASK;
    }
    return true;
}

bool apple_sleep_decode_status_ret(uint64_t ret,
                                   apple_sleep_el2_status_t *out_status)
{
    if (out_status == NULL) {
        return false;
    }
    sleep_zero_mem(out_status, sizeof(*out_status));
    if (apple_sleep_hvc_is_error(ret)) {
        return false;
    }
    out_status->valid                  = true;
    out_status->lid_closed             = ((ret & APPLE_SLEEP_STATUS_LID_BIT) != 0ULL);
    out_status->standby_level          = (uint32_t)((ret >> APPLE_SLEEP_STATUS_LEVEL_SHIFT) &
                                                    APPLE_SLEEP_STATUS_LEVEL_MASK);
    out_status->wake_reason            = (uint32_t)((ret >> APPLE_SLEEP_STATUS_WAKE_SHIFT) &
                                                    APPLE_SLEEP_STATUS_WAKE_MASK);
    out_status->deep_idle_residency_us = (ret >> APPLE_SLEEP_STATUS_RES_SHIFT) &
                                         APPLE_SLEEP_STATUS_RES_MASK;
    return true;
}

uint32_t apple_sleep_compute_avg_mw(uint32_t entry_mah,
                                    uint32_t exit_mah,
                                    uint32_t entry_mwh,
                                    uint32_t exit_mwh,
                                    uint32_t entry_mv,
                                    uint32_t exit_mv,
                                    uint64_t duration_ms)
{
    if (duration_ms == 0ULL) {
        return 0u;
    }

    uint64_t delta_uwh = 0ULL;
    if (entry_mah > exit_mah) {
        uint64_t delta_mah = (uint64_t)(entry_mah - exit_mah);
        uint64_t avg_mv;
        if (entry_mv > 0u && exit_mv > 0u) {
            avg_mv = ((uint64_t)entry_mv + (uint64_t)exit_mv) / 2ULL;
        } else if (entry_mv > 0u) {
            avg_mv = (uint64_t)entry_mv;
        } else if (exit_mv > 0u) {
            avg_mv = (uint64_t)exit_mv;
        } else {
            avg_mv = (uint64_t)APPLE_SLEEP_DEFAULT_VOLTAGE_MV;
        }
        /* 1 mAh * 1 mV = 1 uWh; avg_mW = (delta_uWh * 3600) / duration_ms */
        delta_uwh = delta_mah * avg_mv;
    } else if (entry_mwh > exit_mwh) {
        delta_uwh = (uint64_t)(entry_mwh - exit_mwh) * 1000ULL;
    } else {
        return 0u;
    }

    /* Rounded integer division: (delta_uwh * 3600 + duration_ms / 2) / duration_ms */
    uint64_t num = delta_uwh * 3600ULL;
    uint64_t avg_mw = (num + (duration_ms / 2ULL)) / duration_ms;
    if (avg_mw > 0xFFFFFFFFULL) {
        return 0xFFFFFFFFu;
    }
    return (uint32_t)avg_mw;
}

/* ==========================================================================
 * Actuator Helpers (Idempotent, Re-Entrancy-Safe, Graceful Fallback)
 * ========================================================================== */

static void sleep_apply_display_power(apple_sleep_engine_t *eng, bool power_on)
{
    if (power_on) {
        if (!eng->display_blanked) {
            return;
        }
        uint64_t ret = APPLE_SLEEP_SMCCC_NOT_SUPPORTED;
        if (eng->el2_supported) {
            ret = sleep_call_hvc(eng, APPLE_SLEEP_OP_SET_DISPLAY_POWER, 1ULL, 0ULL);
        }
        if (apple_sleep_hvc_is_error(ret)) {
            if (eng->ops.set_display_bl != NULL) {
                uint32_t restore_pct = (eng->saved_display_bl_pct > 0u)
                                           ? eng->saved_display_bl_pct
                                           : APPLE_SLEEP_DEFAULT_DISPLAY_PCT;
                eng->ops.set_display_bl(eng->ops.ctx, restore_pct);
            }
        }
        eng->display_blanked = false;
    } else {
        if (eng->display_blanked) {
            return;
        }
        if ((eng->policy.flags & APPLE_SLEEP_POLICY_DISPLAY_BLANK_EN) == 0u) {
            return;
        }
        if (eng->ops.get_display_bl != NULL) {
            int32_t cur = eng->ops.get_display_bl(eng->ops.ctx);
            if (cur > 0 && cur <= 100) {
                eng->saved_display_bl_pct = (uint32_t)cur;
            }
        }
        uint64_t ret = APPLE_SLEEP_SMCCC_NOT_SUPPORTED;
        if (eng->el2_supported) {
            ret = sleep_call_hvc(eng, APPLE_SLEEP_OP_SET_DISPLAY_POWER, 0ULL, 0ULL);
        }
        if (apple_sleep_hvc_is_error(ret)) {
            eng->el2_fallback_active = true;
            if (eng->ops.set_display_bl != NULL) {
                eng->ops.set_display_bl(eng->ops.ctx, 0u);
            }
        }
        eng->display_blanked = true;
    }
}

static void sleep_apply_kbd_backlight(apple_sleep_engine_t *eng, bool suspend)
{
    if (suspend) {
        if (eng->kbd_bl_suspended) {
            return;
        }
        if ((eng->policy.flags & APPLE_SLEEP_POLICY_KBD_BL_OFF_EN) == 0u) {
            return;
        }
        if (eng->ops.set_kbd_backlight_suspend != NULL) {
            eng->ops.set_kbd_backlight_suspend(eng->ops.ctx, true, eng->policy.sleep_fade_ms);
        }
        eng->kbd_bl_suspended = true;
    } else {
        if (!eng->kbd_bl_suspended) {
            return;
        }
        if (eng->ops.set_kbd_backlight_suspend != NULL) {
            eng->ops.set_kbd_backlight_suspend(eng->ops.ctx, false, eng->policy.wake_fade_ms);
        }
        eng->kbd_bl_suspended = false;
    }
}

static void sleep_apply_dvfs_floor(apple_sleep_engine_t *eng, bool clamp_floor)
{
    if (clamp_floor) {
        if (eng->dvfs_clamped) {
            return;
        }
        if ((eng->policy.flags & APPLE_SLEEP_POLICY_DVFS_CLAMP_EN) == 0u) {
            return;
        }
        if (eng->ops.set_dvfs_standby_floor != NULL) {
            eng->ops.set_dvfs_standby_floor(eng->ops.ctx, true);
        }
        eng->dvfs_clamped = true;
    } else {
        if (!eng->dvfs_clamped) {
            return;
        }
        if (eng->ops.set_dvfs_standby_floor != NULL) {
            eng->ops.set_dvfs_standby_floor(eng->ops.ctx, false);
        }
        eng->dvfs_clamped = false;
    }
}

static void sleep_snapshot_entry_battery(apple_sleep_engine_t *eng,
                                         uint64_t now_ms,
                                         const apple_sleep_batt_sample_t *batt)
{
    eng->entry_time_ms         = now_ms;
    eng->standby_sample_mw_sum = 0ULL;
    eng->standby_sample_count  = 0u;
    if (batt != NULL && batt->valid) {
        eng->entry_batt_valid = true;
        eng->entry_ac_online  = batt->ac_online;
        eng->entry_batt_mah   = batt->remaining_mah;
        eng->entry_batt_mwh   = batt->remaining_mwh;
        eng->entry_voltage_mv = (batt->voltage_mv > 0u)
                                    ? batt->voltage_mv
                                    : APPLE_SLEEP_DEFAULT_VOLTAGE_MV;
        eng->ac_online        = batt->ac_online;
        eng->ac_known         = true;
    } else {
        eng->entry_batt_valid = false;
        eng->entry_ac_online  = eng->ac_online;
        eng->entry_batt_mah   = 0u;
        eng->entry_batt_mwh   = 0u;
        eng->entry_voltage_mv = APPLE_SLEEP_DEFAULT_VOLTAGE_MV;
    }
}

static void sleep_finalize_exit_battery(apple_sleep_engine_t *eng,
                                        uint64_t now_ms,
                                        const apple_sleep_batt_sample_t *batt)
{
    uint64_t dur_ms = (now_ms >= eng->entry_time_ms) ? (now_ms - eng->entry_time_ms) : 0ULL;
    eng->standby_duration_ms = dur_ms;
    eng->total_standby_ms   += dur_ms;

    bool exit_valid = (batt != NULL && batt->valid);
    bool exit_ac    = exit_valid ? batt->ac_online : eng->ac_online;
    if (exit_valid) {
        eng->exit_batt_mah = batt->remaining_mah;
        eng->exit_batt_mwh = batt->remaining_mwh;
        eng->ac_online     = batt->ac_online;
        eng->ac_known      = true;
    } else {
        eng->exit_batt_mah = eng->entry_batt_mah;
        eng->exit_batt_mwh = eng->entry_batt_mwh;
    }

    if (eng->entry_batt_valid && exit_valid && !eng->entry_ac_online && !exit_ac && dur_ms > 0ULL) {
        uint32_t avg_mw = apple_sleep_compute_avg_mw(eng->entry_batt_mah,
                                                     batt->remaining_mah,
                                                     eng->entry_batt_mwh,
                                                     batt->remaining_mwh,
                                                     eng->entry_voltage_mv,
                                                     batt->voltage_mv,
                                                     dur_ms);
        if (avg_mw == 0u && eng->standby_sample_count > 0u) {
            avg_mw = (uint32_t)(eng->standby_sample_mw_sum / (uint64_t)eng->standby_sample_count);
        }
        eng->standby_avg_mw = avg_mw;
    } else if (!eng->entry_ac_online && !exit_ac && eng->standby_sample_count > 0u) {
        eng->standby_avg_mw =
            (uint32_t)(eng->standby_sample_mw_sum / (uint64_t)eng->standby_sample_count);
    } else {
        eng->standby_avg_mw = 0u;
    }
}

/* ==========================================================================
 * Internal State Transitions (With Re-Entrancy Protection)
 * ========================================================================== */

static void sleep_transition_to_display_off(apple_sleep_engine_t *eng)
{
    if (eng->state == APPLE_SLEEP_STATE_DISPLAY_OFF ||
        eng->state == APPLE_SLEEP_STATE_STANDBY_LIGHT ||
        eng->state == APPLE_SLEEP_STATE_STANDBY_DRIPS) {
        return;
    }

    eng->in_transition = true;
    /* Blank display BEFORE suspending keyboard backlight to avoid EL2 double-save
     * zero-brightness race when EL2 display-power blanking snapshots backlight state. */
    sleep_apply_display_power(eng, false);
    sleep_apply_kbd_backlight(eng, true);
    eng->state         = APPLE_SLEEP_STATE_DISPLAY_OFF;
    eng->standby_level = APPLE_SLEEP_LEVEL_DISPLAY_OFF;
    eng->in_transition = false;
}

static void sleep_transition_enter_standby(apple_sleep_engine_t *eng,
                                           apple_sleep_state_t target_state,
                                           uint64_t now_ms,
                                           const apple_sleep_batt_sample_t *batt)
{
    uint32_t target_level = (target_state == APPLE_SLEEP_STATE_STANDBY_DRIPS)
                                ? APPLE_SLEEP_LEVEL_DEEP_DRIPS
                                : APPLE_SLEEP_LEVEL_LIGHT_STANDBY;

    /* Already at or deeper than requested standby level -> clean idempotent no-op */
    if (eng->state == target_state) {
        return;
    }
    if (eng->state == APPLE_SLEEP_STATE_STANDBY_DRIPS &&
        target_state == APPLE_SLEEP_STATE_STANDBY_LIGHT) {
        return;
    }

    bool already_in_standby = (eng->state == APPLE_SLEEP_STATE_STANDBY_LIGHT);

    eng->in_transition = true;

    if (!already_in_standby) {
        sleep_snapshot_entry_battery(eng, now_ms, batt);
    }

    /* Hardware actuators: display blank BEFORE keyboard backlight off -> DVFS P1 floor
     * (prevents EL2 double-save zero-brightness race on standby entry). */
    sleep_apply_display_power(eng, false);
    sleep_apply_kbd_backlight(eng, true);
    sleep_apply_dvfs_floor(eng, true);

    /* Gate optional USB xHCI / WoWLAN wake bits on advertised EL2 capabilities so
     * older m1n1 builds without those hooks never receive unsupported wake bits. */
    uint32_t eff_wake_mask = eng->policy.wake_mask;
    if ((eng->el2_caps & APPLE_SLEEP_CAP_USB_WAKE) == 0u) {
        eff_wake_mask &= ~APPLE_SLEEP_WAKE_USB_XHCI;
    }
    if ((eng->el2_caps & APPLE_SLEEP_CAP_WOWLAN_WAKE) == 0u) {
        eff_wake_mask &= ~APPLE_SLEEP_WAKE_WOWLAN;
    }

    /* Ask EL2 to enter standby (graceful fallback if SMCCC_NOT_SUPPORTED) */
    uint64_t ret = APPLE_SLEEP_SMCCC_NOT_SUPPORTED;
    if (eng->el2_supported) {
        ret = sleep_call_hvc(eng,
                             APPLE_SLEEP_OP_ENTER_STANDBY,
                             (uint64_t)target_level,
                             (uint64_t)eff_wake_mask);
    }
    if (apple_sleep_hvc_is_error(ret)) {
        eng->el2_fallback_active = true;
        eng->el2_standby_entered = false;
    } else {
        eng->el2_fallback_active = false;
        eng->el2_standby_entered = true;
    }

    eng->state         = target_state;
    eng->standby_level = target_level;
    if (target_state == APPLE_SLEEP_STATE_STANDBY_DRIPS) {
        eng->drips_enter_count++;
    } else {
        eng->light_standby_count++;
    }

    eng->in_transition = false;

    /* Drain any wake that arrived re-entrantly during standby entry */
    if (eng->pending_wake) {
        uint32_t reason  = eng->pending_wake_reason;
        uint64_t wake_ms = eng->pending_wake_time_ms;
        eng->pending_wake        = false;
        eng->pending_wake_reason = APPLE_SLEEP_WAKE_NONE;
        if ((reason & APPLE_SLEEP_WAKE_LID_OPEN) != 0u && eng->lid_debounced_closed) {
            eng->lid_raw_closed       = false;
            eng->lid_debounced_closed = false;
            eng->lid_pending_change   = false;
            eng->lid_open_count++;
        }
        (void)apple_sleep_trigger_wake(eng, reason, wake_ms, batt);
    }
}

static void sleep_transition_wake(apple_sleep_engine_t *eng,
                                  uint32_t wake_reason,
                                  bool keep_display_off,
                                  uint64_t now_ms,
                                  const apple_sleep_batt_sample_t *batt)
{
    if (eng->state == APPLE_SLEEP_STATE_ACTIVE) {
        return;
    }
    if (keep_display_off && eng->state == APPLE_SLEEP_STATE_DISPLAY_OFF) {
        return;
    }

    bool was_in_standby = (eng->state == APPLE_SLEEP_STATE_STANDBY_LIGHT ||
                           eng->state == APPLE_SLEEP_STATE_STANDBY_DRIPS);

    eng->in_transition = true;
    eng->state         = APPLE_SLEEP_STATE_WAKING;

    uint32_t merged_wake = wake_reason;

    if (was_in_standby && eng->el2_standby_entered) {
        uint64_t exit_flags = keep_display_off ? (uint64_t)APPLE_SLEEP_EXIT_FLAG_KEEP_DARK : 0ULL;
        uint64_t ret = sleep_call_hvc(eng, APPLE_SLEEP_OP_EXIT_STANDBY, exit_flags, 0ULL);
        uint32_t el2_wake = 0u;
        uint64_t el2_res_us = 0ULL;
        if (apple_sleep_decode_exit_ret(ret, &el2_wake, &el2_res_us)) {
            merged_wake |= el2_wake;
            eng->last_el2_residency_us   = el2_res_us;
            eng->total_el2_residency_us += el2_res_us;
        }
        eng->el2_standby_entered = false;
    }

    if (was_in_standby) {
        sleep_finalize_exit_battery(eng, now_ms, batt);
    }

    /* Restore CPU DVFS immediately so resume responsiveness is instant */
    sleep_apply_dvfs_floor(eng, false);

    if (!keep_display_off) {
        sleep_apply_display_power(eng, true);
        sleep_apply_kbd_backlight(eng, false);
        eng->state         = APPLE_SLEEP_STATE_ACTIVE;
        eng->standby_level = APPLE_SLEEP_LEVEL_NONE;
    } else {
        /* Dark-wake while lid remains physically shut: keep display & kbd BL dark */
        eng->state         = APPLE_SLEEP_STATE_DISPLAY_OFF;
        eng->standby_level = APPLE_SLEEP_LEVEL_DISPLAY_OFF;
    }

    eng->last_wake_reason = (merged_wake != APPLE_SLEEP_WAKE_NONE)
                                ? merged_wake
                                : APPLE_SLEEP_WAKE_HOST_REQUEST;
    eng->in_transition    = false;
}

static void sleep_commit_lid_edge(apple_sleep_engine_t *eng,
                                  bool closed,
                                  uint64_t now_ms,
                                  const apple_sleep_batt_sample_t *batt)
{
    if (eng->lid_initialized && eng->lid_debounced_closed == closed) {
        return;
    }

    bool first_sample = !eng->lid_initialized;
    eng->lid_initialized      = true;
    eng->lid_raw_closed       = closed;
    eng->lid_debounced_closed = closed;
    eng->lid_pending_change   = false;

    if (closed) {
        eng->lid_close_count++;
        /* Always fade keyboard backlight off under a shut lid. */
        sleep_apply_kbd_backlight(eng, true);
        /* Enter DEEP_DRIPS only when Windows has ALREADY entered Low-Power Epoch
         * (upgrading STANDBY_LIGHT -> STANDBY_DRIPS) or when explicit legacy opt-in
         * APPLE_SLEEP_POLICY_LID_STANDBY_EN is enabled. By default, let Windows'
         * LID0 -> GUID_CONSOLE_DISPLAY_STATE -> GUID_LOW_POWER_EPOCH callbacks drive
         * OP_ENTER_STANDBY(DEEP_DRIPS) cleanly (honoring "Do Nothing" lid policy). */
        bool upgrade_epoch = eng->low_power_epoch &&
                             ((eng->policy.flags & APPLE_SLEEP_POLICY_EPOCH_STANDBY_EN) != 0u);
        if (upgrade_epoch ||
            (eng->policy.flags & APPLE_SLEEP_POLICY_LID_STANDBY_EN) != 0u) {
            sleep_transition_enter_standby(eng, APPLE_SLEEP_STATE_STANDBY_DRIPS, now_ms, batt);
        }
    } else if (!first_sample) {
        eng->lid_open_count++;
        if (eng->state != APPLE_SLEEP_STATE_ACTIVE) {
            sleep_transition_wake(eng, APPLE_SLEEP_WAKE_LID_OPEN, false, now_ms, batt);
        } else {
            /* Restore keyboard backlight if lid closed/opened in ACTIVE (e.g. "Do Nothing"). */
            sleep_apply_kbd_backlight(eng, false);
        }
    }
}

/* ==========================================================================
 * Public API Implementation
 * ========================================================================== */

void apple_sleep_default_policy(apple_sleep_policy_t *out_policy)
{
    if (out_policy == NULL) {
        return;
    }
    out_policy->flags           = APPLE_SLEEP_POLICY_DEFAULT_FLAGS;
    out_policy->wake_mask       = APPLE_SLEEP_WAKE_DEFAULT_MASK;
    out_policy->lid_debounce_ms = APPLE_SLEEP_DEFAULT_LID_DEBOUNCE_MS;
    out_policy->sleep_fade_ms   = APPLE_SLEEP_DEFAULT_SLEEP_FADE_MS;
    out_policy->wake_fade_ms    = APPLE_SLEEP_DEFAULT_WAKE_FADE_MS;
}

apple_sleep_status_t apple_sleep_init(apple_sleep_engine_t *eng,
                                      const apple_sleep_platform_ops_t *ops,
                                      const apple_sleep_policy_t *policy)
{
    if (eng == NULL) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }

    sleep_zero_mem(eng, sizeof(*eng));
    if (ops != NULL) {
        eng->ops = *ops;
    }
    if (policy != NULL) {
        eng->policy = *policy;
    } else {
        apple_sleep_default_policy(&eng->policy);
    }

    eng->state                 = APPLE_SLEEP_STATE_ACTIVE;
    eng->standby_level         = APPLE_SLEEP_LEVEL_NONE;
    eng->console_display_state = APPLE_DISPLAY_STATE_ON;
    eng->saved_display_bl_pct  = APPLE_SLEEP_DEFAULT_DISPLAY_PCT;

    /* Probe EL2 HV_WIN_HVC_SLEEP_CTRL (0xC6000037) capabilities cleanly */
    uint64_t caps_ret = sleep_call_hvc(eng, APPLE_SLEEP_OP_GET_CAPS, 0ULL, 0ULL);
    if (!apple_sleep_hvc_is_error(caps_ret)) {
        eng->el2_supported = true;
        eng->el2_caps      = (uint32_t)(caps_ret & 0xFFFFFFFFULL);
    } else {
        eng->el2_supported = false;
        eng->el2_caps      = 0u;
    }

    eng->initialized = true;
    return APPLE_SLEEP_OK;
}

apple_sleep_status_t apple_sleep_set_policy(apple_sleep_engine_t *eng,
                                            const apple_sleep_policy_t *policy)
{
    if (eng == NULL || policy == NULL) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }
    if (!eng->initialized) {
        return APPLE_SLEEP_ERR_NOT_INIT;
    }
    eng->policy = *policy;
    if (eng->policy.lid_debounce_ms > 5000u) {
        eng->policy.lid_debounce_ms = 5000u;
    }
    return APPLE_SLEEP_OK;
}

bool apple_sleep_query_el2_status(apple_sleep_engine_t *eng,
                                  apple_sleep_el2_status_t *out_status)
{
    if (eng == NULL || !eng->initialized || out_status == NULL) {
        return false;
    }
    if (!eng->el2_supported) {
        sleep_zero_mem(out_status, sizeof(*out_status));
        return false;
    }
    uint64_t ret = sleep_call_hvc(eng, APPLE_SLEEP_OP_QUERY_STATUS, 0ULL, 0ULL);
    return apple_sleep_decode_status_ret(ret, out_status);
}

apple_sleep_status_t apple_sleep_on_lid_poll(apple_sleep_engine_t *eng,
                                             bool raw_lid_closed,
                                             uint64_t now_ms,
                                             const apple_sleep_batt_sample_t *batt)
{
    if (eng == NULL) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }
    if (!eng->initialized) {
        return APPLE_SLEEP_ERR_NOT_INIT;
    }
    if (eng->in_transition) {
        if (!raw_lid_closed) {
            eng->pending_wake         = true;
            eng->pending_wake_reason |= APPLE_SLEEP_WAKE_LID_OPEN;
            eng->pending_wake_time_ms = now_ms;
        }
        return APPLE_SLEEP_ERR_REENTRANT;
    }

    /* First poll establishes initial baseline without triggering spurious debounce lag */
    if (!eng->lid_initialized) {
        sleep_commit_lid_edge(eng, raw_lid_closed, now_ms, batt);
        return APPLE_SLEEP_OK;
    }

    eng->lid_raw_closed = raw_lid_closed;

    if (raw_lid_closed == eng->lid_debounced_closed) {
        /* Signal returned to committed state (debounce glitch cancelled) */
        eng->lid_pending_change = false;
        return APPLE_SLEEP_OK;
    }

    if (eng->policy.lid_debounce_ms == 0u) {
        sleep_commit_lid_edge(eng, raw_lid_closed, now_ms, batt);
        return APPLE_SLEEP_OK;
    }

    if (!eng->lid_pending_change) {
        eng->lid_pending_change   = true;
        eng->lid_pending_since_ms = now_ms;
        return APPLE_SLEEP_OK;
    }

    uint64_t elapsed = (now_ms >= eng->lid_pending_since_ms)
                           ? (now_ms - eng->lid_pending_since_ms)
                           : 0ULL;
    if (elapsed >= (uint64_t)eng->policy.lid_debounce_ms) {
        sleep_commit_lid_edge(eng, raw_lid_closed, now_ms, batt);
    }
    return APPLE_SLEEP_OK;
}

apple_sleep_status_t apple_sleep_on_smc_lid_event(apple_sleep_engine_t *eng,
                                                  uint32_t notification_code,
                                                  uint64_t now_ms,
                                                  const apple_sleep_batt_sample_t *batt)
{
    if (eng == NULL) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }
    if (!eng->initialized) {
        return APPLE_SLEEP_ERR_NOT_INIT;
    }
    uint32_t prefix  = (notification_code >> 16) & 0xFFFFu;
    uint32_t subtype = (notification_code >> 8) & 0xFFu;
    bool is_lid = (prefix == APPLE_SLEEP_SMC_NOTE_LID_EVENT_PREFIX) ||
                  (prefix == APPLE_SLEEP_SMC_NOTE_LID_PREFIX && subtype == 0u);
    if (!is_lid) {
        return APPLE_SLEEP_OK;
    }

    bool closed = ((notification_code & 0xFFu) != 0u);
    if (eng->in_transition) {
        if (!closed) {
            eng->pending_wake         = true;
            eng->pending_wake_reason |= APPLE_SLEEP_WAKE_LID_OPEN;
            eng->pending_wake_time_ms = now_ms;
        }
        return APPLE_SLEEP_ERR_REENTRANT;
    }

    /* Hardware SMC 0x7203 / legacy 0x720100xx notification is already Hall-sensor debounced.
     * Lid close records telemetry & fades kbd BL off while letting Windows' display/epoch
     * callbacks drive OP_ENTER_STANDBY(DEEP_DRIPS); lid open ALWAYS wakes immediately via
     * EXIT_STANDBY if the engine was in standby or display-off. */
    bool was_closed = eng->lid_initialized && eng->lid_debounced_closed;
    sleep_commit_lid_edge(eng, closed, now_ms, batt);
    if (!closed && !was_closed && eng->state != APPLE_SLEEP_STATE_ACTIVE) {
        sleep_transition_wake(eng, APPLE_SLEEP_WAKE_LID_OPEN, false, now_ms, batt);
    }
    return APPLE_SLEEP_OK;
}

apple_sleep_status_t apple_sleep_pulse_pwrbtn(apple_sleep_engine_t *eng)
{
    if (eng == NULL) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }
    if (!eng->initialized) {
        return APPLE_SLEEP_ERR_NOT_INIT;
    }

    uint64_t ret = APPLE_SLEEP_SMCCC_NOT_SUPPORTED;
    if (eng->el2_supported) {
        ret = sleep_call_hvc(eng, APPLE_SLEEP_HVC_OP_PULSE_PWRBTN, 0ULL, 0ULL);
    }
    if (apple_sleep_hvc_is_error(ret)) {
        /* Gracefully tolerate older m1n1 builds without OP 5 (SMCCC_NOT_SUPPORTED = -1) */
        eng->pwrbtn_hvc_unsupported = true;
        eng->el2_fallback_active    = true;
        return APPLE_SLEEP_OK;
    }

    eng->pwrbtn_hvc_unsupported = false;
    eng->pwrbtn_pulse_count++;
    return APPLE_SLEEP_OK;
}

apple_sleep_status_t apple_sleep_on_os_lid_change(apple_sleep_engine_t *eng,
                                                  bool os_lid_open,
                                                  uint64_t now_ms,
                                                  const apple_sleep_batt_sample_t *batt)
{
    if (eng == NULL) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }
    if (!eng->initialized) {
        return APPLE_SLEEP_ERR_NOT_INIT;
    }
    bool closed = !os_lid_open;
    if (eng->in_transition) {
        if (!closed) {
            eng->pending_wake         = true;
            eng->pending_wake_reason |= APPLE_SLEEP_WAKE_LID_OPEN;
            eng->pending_wake_time_ms = now_ms;
        }
        return APPLE_SLEEP_ERR_REENTRANT;
    }
    sleep_commit_lid_edge(eng, closed, now_ms, batt);
    return APPLE_SLEEP_OK;
}

apple_sleep_status_t apple_sleep_on_display_state(apple_sleep_engine_t *eng,
                                                  uint32_t display_state,
                                                  uint64_t now_ms,
                                                  const apple_sleep_batt_sample_t *batt)
{
    if (eng == NULL) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }
    if (!eng->initialized) {
        return APPLE_SLEEP_ERR_NOT_INIT;
    }
    if (display_state > APPLE_DISPLAY_STATE_DIMMED) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }
    if (eng->in_transition) {
        if (display_state != APPLE_DISPLAY_STATE_OFF) {
            eng->pending_wake         = true;
            eng->pending_wake_reason |= APPLE_SLEEP_WAKE_DISPLAY_ON;
            eng->pending_wake_time_ms = now_ms;
        }
        return APPLE_SLEEP_ERR_REENTRANT;
    }

    eng->console_display_state = display_state;

    if (display_state == APPLE_DISPLAY_STATE_OFF) {
        if (eng->state == APPLE_SLEEP_STATE_ACTIVE) {
            sleep_transition_to_display_off(eng);
        }
    } else {
        /* Display turning ON or DIMMED: wake fully if lid is open */
        if (!eng->lid_debounced_closed && eng->state != APPLE_SLEEP_STATE_ACTIVE) {
            sleep_transition_wake(eng, APPLE_SLEEP_WAKE_DISPLAY_ON, false, now_ms, batt);
        }
    }
    return APPLE_SLEEP_OK;
}

apple_sleep_status_t apple_sleep_on_low_power_epoch(apple_sleep_engine_t *eng,
                                                    bool entering_low_power,
                                                    uint64_t now_ms,
                                                    const apple_sleep_batt_sample_t *batt)
{
    if (eng == NULL) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }
    if (!eng->initialized) {
        return APPLE_SLEEP_ERR_NOT_INIT;
    }
    if (eng->in_transition) {
        if (!entering_low_power) {
            eng->pending_wake         = true;
            eng->pending_wake_reason |= APPLE_SLEEP_WAKE_OS_EPOCH_EXIT;
            eng->pending_wake_time_ms = now_ms;
        }
        return APPLE_SLEEP_ERR_REENTRANT;
    }

    eng->low_power_epoch = entering_low_power;

    if (entering_low_power) {
        if ((eng->policy.flags & APPLE_SLEEP_POLICY_EPOCH_STANDBY_EN) == 0u) {
            return APPLE_SLEEP_ERR_POLICY_OFF;
        }
        bool want_deep = eng->lid_debounced_closed ||
                         ((eng->policy.flags & APPLE_SLEEP_POLICY_DEEP_ON_EPOCH) != 0u);
        apple_sleep_state_t target = want_deep
                                         ? APPLE_SLEEP_STATE_STANDBY_DRIPS
                                         : APPLE_SLEEP_STATE_STANDBY_LIGHT;
        sleep_transition_enter_standby(eng, target, now_ms, batt);
    } else {
        if (eng->state == APPLE_SLEEP_STATE_STANDBY_LIGHT ||
            eng->state == APPLE_SLEEP_STATE_STANDBY_DRIPS) {
            /* If lid is still shut or display is still off, stay in DISPLAY_OFF dark-wake */
            bool keep_dark = eng->lid_debounced_closed ||
                             (eng->console_display_state == APPLE_DISPLAY_STATE_OFF);
            sleep_transition_wake(eng, APPLE_SLEEP_WAKE_OS_EPOCH_EXIT, keep_dark, now_ms, batt);
        }
    }
    return APPLE_SLEEP_OK;
}

apple_sleep_status_t apple_sleep_on_ac_change(apple_sleep_engine_t *eng,
                                              bool ac_online,
                                              uint64_t now_ms,
                                              const apple_sleep_batt_sample_t *batt)
{
    if (eng == NULL) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }
    if (!eng->initialized) {
        return APPLE_SLEEP_ERR_NOT_INIT;
    }

    bool prev_known  = eng->ac_known;
    bool prev_online = eng->ac_online;
    eng->ac_known    = true;
    eng->ac_online   = ac_online;

    /* Rising edge (0 -> 1): AC adapter plugged in */
    if (prev_known && !prev_online && ac_online) {
        bool policy_wake = ((eng->policy.flags & APPLE_SLEEP_POLICY_WAKE_ON_AC_PLUG) != 0u) &&
                           ((eng->policy.wake_mask & APPLE_SLEEP_WAKE_AC_PLUG) != 0u);
        if (policy_wake && apple_sleep_is_in_standby(eng)) {
            if (eng->in_transition) {
                eng->pending_wake         = true;
                eng->pending_wake_reason |= APPLE_SLEEP_WAKE_AC_PLUG;
                eng->pending_wake_time_ms = now_ms;
                return APPLE_SLEEP_ERR_REENTRANT;
            }
            /* Dark-wake if lid is physically closed; full wake if lid is open */
            sleep_transition_wake(eng,
                                  APPLE_SLEEP_WAKE_AC_PLUG,
                                  eng->lid_debounced_closed,
                                  now_ms,
                                  batt);
        }
    }
    return APPLE_SLEEP_OK;
}

apple_sleep_status_t apple_sleep_trigger_wake(apple_sleep_engine_t *eng,
                                              uint32_t wake_reason,
                                              uint64_t now_ms,
                                              const apple_sleep_batt_sample_t *batt)
{
    if (eng == NULL) {
        return APPLE_SLEEP_ERR_INVALID_ARG;
    }
    if (!eng->initialized) {
        return APPLE_SLEEP_ERR_NOT_INIT;
    }
    if (eng->in_transition) {
        eng->pending_wake         = true;
        eng->pending_wake_reason |= wake_reason;
        eng->pending_wake_time_ms = now_ms;
        return APPLE_SLEEP_ERR_REENTRANT;
    }
    if (eng->state == APPLE_SLEEP_STATE_ACTIVE) {
        return APPLE_SLEEP_OK;
    }

    bool keep_dark = eng->lid_debounced_closed &&
                     ((wake_reason & APPLE_SLEEP_WAKE_LID_OPEN) == 0u);
    sleep_transition_wake(eng, wake_reason, keep_dark, now_ms, batt);
    return APPLE_SLEEP_OK;
}

void apple_sleep_record_power_sample(apple_sleep_engine_t *eng,
                                     const apple_sleep_batt_sample_t *batt)
{
    if (eng == NULL || !eng->initialized || batt == NULL || !batt->valid) {
        return;
    }

    uint32_t mw = sleep_sample_discharge_mw(batt);
    if (mw == 0u) {
        return;
    }

    if (eng->state == APPLE_SLEEP_STATE_ACTIVE) {
        if (!eng->active_avg_valid) {
            eng->active_avg_mw    = mw;
            eng->active_avg_valid = true;
        } else {
            /* 3:1 integer EWMA smoothing (zero FP) */
            eng->active_avg_mw = (uint32_t)(((uint64_t)eng->active_avg_mw * 3ULL +
                                             (uint64_t)mw + 2ULL) / 4ULL);
        }
    } else if (apple_sleep_is_in_standby(eng)) {
        if (eng->standby_sample_count < 0xFFFFFFFFu) {
            eng->standby_sample_mw_sum += (uint64_t)mw;
            eng->standby_sample_count++;
        }
    }
}

bool apple_sleep_is_in_standby(const apple_sleep_engine_t *eng)
{
    if (eng == NULL || !eng->initialized) {
        return false;
    }
    return (eng->state == APPLE_SLEEP_STATE_STANDBY_LIGHT ||
            eng->state == APPLE_SLEEP_STATE_STANDBY_DRIPS);
}

void apple_sleep_get_telemetry(const apple_sleep_engine_t *eng,
                               apple_sleep_telemetry_t *out_telem)
{
    if (out_telem == NULL) {
        return;
    }
    sleep_zero_mem(out_telem, sizeof(*out_telem));
    if (eng == NULL || !eng->initialized) {
        return;
    }

    out_telem->state                  = (uint32_t)eng->state;
    out_telem->standby_level          = eng->standby_level;
    out_telem->el2_caps               = eng->el2_caps;
    out_telem->policy_flags           = eng->policy.flags;
    out_telem->wake_mask              = eng->policy.wake_mask;
    out_telem->last_wake_reason       = eng->last_wake_reason;
    out_telem->drips_enter_count      = eng->drips_enter_count;
    out_telem->light_standby_count    = eng->light_standby_count;
    out_telem->lid_close_count        = eng->lid_close_count;
    out_telem->lid_open_count         = eng->lid_open_count;
    out_telem->entry_batt_mah         = eng->entry_batt_mah;
    out_telem->exit_batt_mah          = eng->exit_batt_mah;
    out_telem->standby_avg_mw         = eng->standby_avg_mw;
    out_telem->active_avg_mw          = eng->active_avg_mw;
    out_telem->standby_duration_ms    = eng->standby_duration_ms;
    out_telem->total_standby_ms       = eng->total_standby_ms;
    out_telem->last_el2_residency_us  = eng->last_el2_residency_us;
    out_telem->total_el2_residency_us = eng->total_el2_residency_us;
    out_telem->lid_closed             = eng->lid_debounced_closed;
    out_telem->display_off            = eng->display_blanked;
    out_telem->low_power_epoch        = eng->low_power_epoch;
    out_telem->dvfs_clamped           = eng->dvfs_clamped;
    out_telem->kbd_bl_suspended       = eng->kbd_bl_suspended;
    out_telem->el2_supported          = eng->el2_supported;
    out_telem->el2_fallback_active    = eng->el2_fallback_active;
    out_telem->ac_online              = eng->ac_online;
}

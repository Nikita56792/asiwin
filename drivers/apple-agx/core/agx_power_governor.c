/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX GPU Power InitData Builder & Dynamic P-State Boost Governor
 *
 * Freestanding C11 (zero libc / floating-point ABI dependencies).
 */

#include "agx_power_governor.h"

#define AGX_PWR_FNV_OFFSET 0xCBF29CE484222325ULL
#define AGX_PWR_FNV_PRIME  0x100000001B3ULL

static void agx_pwr_zero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static uint64_t agx_pwr_fnv1a(const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = AGX_PWR_FNV_OFFSET;
    for (size_t i = 0u; i < n; ++i) {
        h ^= (uint64_t)p[i];
        h *= AGX_PWR_FNV_PRIME;
    }
    return h;
}

static uint64_t agx_pwr_initdata_checksum(const agx_fw_power_initdata_t *d) {
    const size_t body_bytes = offsetof(agx_fw_power_initdata_t, checksum);
    return agx_pwr_fnv1a(d, body_bytes);
}

static void agx_pwr_apply_pstate(agx_power_governor_t *gov,
                                 uint32_t new_pstate,
                                 agx_power_state_t new_state,
                                 bool *changed) {
    const agx_power_spec_t *pw = &gov->profile->power;
    if (new_pstate >= pw->opp_count) {
        new_pstate = pw->max_pstate;
    }

    const uint32_t prev = gov->current_pstate;
    gov->target_pstate    = new_pstate;
    gov->current_pstate   = new_pstate;
    gov->current_freq_mhz = pw->opp_table[new_pstate].freq_mhz;
    gov->current_volt_mv  = pw->opp_table[new_pstate].volt_mv;
    gov->state            = new_state;

    if (gov->current_freq_mhz > gov->stats.peak_freq_mhz) {
        gov->stats.peak_freq_mhz = gov->current_freq_mhz;
    }
    if (new_pstate > gov->stats.peak_pstate) {
        gov->stats.peak_pstate = new_pstate;
    }

    if (new_pstate != prev) {
        gov->stats.pstate_changes++;
        if (new_state == AGX_PWR_STATE_TURBO && new_pstate == pw->max_pstate) {
            gov->stats.turbo_boost_entries++;
        }
        if (changed != NULL) {
            *changed = true;
        }
    } else if (changed != NULL) {
        *changed = false;
    }
}

static uint32_t agx_pwr_mode_ceiling(const agx_power_governor_t *gov) {
    const agx_power_spec_t *pw = &gov->profile->power;
    uint32_t ceil_ps = gov->initdata_applied ? pw->max_pstate : pw->boot_pstate;
    if (gov->mode == AGX_PWR_MODE_POWER_SAVER && ceil_ps > pw->nominal_pstate) {
        ceil_ps = pw->nominal_pstate;
    }
    return ceil_ps;
}

static uint32_t agx_pwr_mode_floor(const agx_power_governor_t *gov) {
    const agx_power_spec_t *pw = &gov->profile->power;
    if (gov->mode == AGX_PWR_MODE_MAX_PERF && gov->initdata_applied) {
        return pw->nominal_pstate;
    }
    return pw->min_pstate;
}

/* ==========================================================================
 * Firmware Power InitData Table Construction & Validation
 * ========================================================================== */

bool agx_power_build_initdata(const agx_hw_profile_t *profile,
                              agx_fw_power_initdata_t *out_initdata) {
    if (profile == NULL || out_initdata == NULL || !agx_hw_profile_validate(profile)) {
        return false;
    }

    const agx_power_spec_t *pw = &profile->power;
    agx_pwr_zero(out_initdata, sizeof(*out_initdata));

    out_initdata->magic                    = AGX_PWR_INITDATA_MAGIC;
    out_initdata->version                  = AGX_PWR_INITDATA_VERSION;
    out_initdata->chip_id                  = profile->chip_id;
    out_initdata->fw_schema                = (uint32_t)profile->fw_schema;
    out_initdata->min_pstate               = pw->min_pstate;
    out_initdata->max_pstate               = pw->max_pstate;
    out_initdata->nominal_pstate           = pw->nominal_pstate;
    out_initdata->nominal_freq_mhz         = pw->nominal_freq_mhz;
    out_initdata->turbo_freq_mhz           = pw->turbo_freq_mhz;
    out_initdata->avg_power_target_mw      = pw->avg_power_target_mw;
    out_initdata->max_power_mw             = pw->max_power_mw;
    out_initdata->ppm_kp_q16               = pw->ppm_kp_q16;
    out_initdata->ppm_ki_q16               = pw->ppm_ki_q16;
    out_initdata->idle_to_off_ms           = pw->idle_to_off_ms;
    out_initdata->fast_die0_release_temp_c = pw->thermal_throttle_mc / 1000u;
    out_initdata->opp_count                = pw->opp_count;

    for (uint32_t i = 0u; i < pw->opp_count; ++i) {
        out_initdata->opp_table[i] = pw->opp_table[i];
    }

    out_initdata->checksum = agx_pwr_initdata_checksum(out_initdata);
    return true;
}

bool agx_power_validate_initdata(const agx_fw_power_initdata_t *d) {
    if (d == NULL) {
        return false;
    }
    if (d->magic != AGX_PWR_INITDATA_MAGIC || d->version != AGX_PWR_INITDATA_VERSION) {
        return false;
    }
    if (d->opp_count < 2u || d->opp_count > AGX_MAX_PERF_STATES) {
        return false;
    }
    if (d->min_pstate == 0u || d->max_pstate >= d->opp_count ||
        d->min_pstate > d->max_pstate || d->nominal_pstate > d->max_pstate) {
        return false;
    }
    if (d->avg_power_target_mw == 0u || d->max_power_mw < d->avg_power_target_mw) {
        return false;
    }
    if (d->turbo_freq_mhz != d->opp_table[d->max_pstate].freq_mhz) {
        return false;
    }
    if (d->checksum != agx_pwr_initdata_checksum(d)) {
        return false;
    }
    return true;
}

/* ==========================================================================
 * Dynamic GPU P-State Boost Governor
 * ========================================================================== */

bool agx_power_gov_init(agx_power_governor_t *gov,
                        const agx_hw_profile_t *profile,
                        agx_power_mode_t mode) {
    if (gov == NULL || profile == NULL || !agx_hw_profile_validate(profile)) {
        return false;
    }

    agx_pwr_zero(gov, sizeof(*gov));
    gov->profile          = profile;
    gov->mode             = mode;
    gov->initdata_applied = false;
    gov->d0_powered       = true;
    /* Before initdata is sent to ASC, GPU is capped at firmware boot P-state (~60%) */
    gov->ceiling_pstate   = profile->power.boot_pstate;
    gov->floor_pstate     = profile->power.min_pstate;

    bool ignored = false;
    agx_pwr_apply_pstate(gov, profile->power.boot_pstate, AGX_PWR_STATE_ACTIVE, &ignored);
    gov->stats.pstate_changes = 0ULL; /* Reset initial setup transition */
    gov->initialized = true;
    return true;
}

bool agx_power_gov_apply_initdata(agx_power_governor_t *gov,
                                  agx_fw_power_initdata_t *out_initdata) {
    if (gov == NULL || !gov->initialized || gov->profile == NULL) {
        return false;
    }

    if (!agx_power_build_initdata(gov->profile, &gov->initdata)) {
        return false;
    }
    gov->initdata_applied = true;
    gov->ceiling_pstate   = agx_pwr_mode_ceiling(gov);
    gov->floor_pstate     = agx_pwr_mode_floor(gov);

    if (out_initdata != NULL) {
        *out_initdata = gov->initdata;
    }

    if (gov->d0_powered && gov->mode == AGX_PWR_MODE_MAX_PERF) {
        bool changed = false;
        agx_pwr_apply_pstate(gov, gov->ceiling_pstate, AGX_PWR_STATE_TURBO, &changed);
    }
    return true;
}

bool agx_power_gov_set_mode(agx_power_governor_t *gov, agx_power_mode_t mode) {
    if (gov == NULL || !gov->initialized) {
        return false;
    }
    gov->mode           = mode;
    gov->ceiling_pstate = agx_pwr_mode_ceiling(gov);
    gov->floor_pstate   = agx_pwr_mode_floor(gov);

    if (gov->d0_powered) {
        uint32_t clamped = gov->current_pstate;
        if (clamped > gov->ceiling_pstate) {
            clamped = gov->ceiling_pstate;
        } else if (clamped < gov->floor_pstate) {
            clamped = gov->floor_pstate;
        }
        bool changed = false;
        agx_power_state_t st = (clamped == gov->profile->power.max_pstate)
                                   ? AGX_PWR_STATE_TURBO
                                   : AGX_PWR_STATE_ACTIVE;
        agx_pwr_apply_pstate(gov, clamped, st, &changed);
    }
    return true;
}

bool agx_power_gov_on_workload(agx_power_governor_t *gov,
                               uint32_t total_inflight,
                               bool heavy_3d_or_compute,
                               uint64_t now_ms,
                               uint32_t *out_new_pstate) {
    if (gov == NULL || !gov->initialized || !gov->d0_powered) {
        return false;
    }

    const agx_power_spec_t *pw = &gov->profile->power;
    const uint32_t ceil_ps = agx_pwr_mode_ceiling(gov);
    const uint32_t floor_ps = agx_pwr_mode_floor(gov);

    if (total_inflight == 0u && !heavy_3d_or_compute) {
        if (out_new_pstate != NULL) {
            *out_new_pstate = gov->current_pstate;
        }
        return false;
    }

    gov->last_active_ms = now_ms;
    gov->boost_until_ms = now_ms + (uint64_t)pw->boost_hold_ms;

    /* Respect active critical thermal cap even during burst arrivals */
    uint32_t desired = ceil_ps;
    if (!heavy_3d_or_compute && total_inflight == 1u &&
        gov->mode == AGX_PWR_MODE_BALANCED) {
        desired = (pw->nominal_pstate < ceil_ps) ? pw->nominal_pstate : ceil_ps;
    }
    if (gov->last_die_temp_mc >= pw->thermal_critical_mc && desired > pw->nominal_pstate) {
        desired = pw->nominal_pstate;
    }
    if (desired < floor_ps) {
        desired = floor_ps;
    }

    agx_power_state_t st = (desired == pw->max_pstate)
                               ? AGX_PWR_STATE_TURBO
                               : AGX_PWR_STATE_ACTIVE;
    bool changed = false;
    agx_pwr_apply_pstate(gov, desired, st, &changed);

    if (out_new_pstate != NULL) {
        *out_new_pstate = gov->current_pstate;
    }
    return changed;
}

bool agx_power_gov_tick(agx_power_governor_t *gov,
                        const agx_power_telemetry_sample_t *sample,
                        uint32_t *out_new_pstate) {
    if (gov == NULL || !gov->initialized || sample == NULL) {
        return false;
    }
    if (!gov->d0_powered) {
        if (out_new_pstate != NULL) {
            *out_new_pstate = 0u;
        }
        return false;
    }

    const agx_power_spec_t *pw = &gov->profile->power;
    const uint32_t ceil_ps = agx_pwr_mode_ceiling(gov);
    const uint32_t floor_ps = agx_pwr_mode_floor(gov);
    const uint32_t total_inflight = sample->inflight_ta + sample->inflight_3d +
                                    sample->inflight_compute + sample->inflight_blit;
    const bool has_3d_or_compute = (sample->inflight_ta > 0u) ||
                                   (sample->inflight_3d > 0u) ||
                                   (sample->inflight_compute > 0u);
    const bool frame_pressure = (sample->target_frame_us > 0u) &&
                                ((uint64_t)sample->frame_time_us * 100ULL >=
                                 (uint64_t)sample->target_frame_us * 80ULL);

    gov->last_tick_ms     = sample->now_ms;
    gov->last_die_temp_mc = sample->die_temp_mc;
    gov->last_power_mw    = sample->avg_power_mw;

    bool active = (total_inflight > 0u) || (sample->busy_pct >= 15u);
    if (active) {
        gov->last_active_ms = sample->now_ms;
    }

    /* Compute desired P-state from workload & utilization */
    uint32_t desired = gov->current_pstate;
    agx_power_state_t next_state = AGX_PWR_STATE_ACTIVE;

    if (!active) {
        if (sample->now_ms >= gov->boost_until_ms) {
            uint64_t idle_elapsed = (sample->now_ms >= gov->last_active_ms)
                                        ? (sample->now_ms - gov->last_active_ms)
                                        : 0ULL;
            if (idle_elapsed >= (uint64_t)pw->idle_to_off_ms) {
                desired    = floor_ps;
                next_state = AGX_PWR_STATE_IDLE;
                if (gov->current_pstate > floor_ps || gov->state != AGX_PWR_STATE_IDLE) {
                    gov->stats.idle_down_events++;
                }
                /* Decay integral error when idle */
                gov->power_integral_mw = 0;
            } else if (desired > pw->nominal_pstate) {
                desired--;
            }
        }
    } else if (gov->mode == AGX_PWR_MODE_MAX_PERF ||
               has_3d_or_compute ||
               sample->busy_pct >= 55u ||
               frame_pressure ||
               total_inflight >= 2u) {
        /* Ramp directly to P-max (95-100% turbo clock) under real 3D/Compute load */
        desired = ceil_ps;
        gov->boost_until_ms = sample->now_ms + (uint64_t)pw->boost_hold_ms;
    } else if (sample->busy_pct >= 30u) {
        desired = pw->nominal_pstate;
    } else {
        desired = (pw->boot_pstate > floor_ps) ? pw->boot_pstate : floor_ps;
    }

    /* Guardrail 1: Power-budget PI controller (avg_power_target_mw / max_power_mw) */
    bool throttled = false;
    if (sample->avg_power_mw > pw->max_power_mw) {
        uint32_t diff_mw = sample->avg_power_mw - pw->avg_power_target_mw;
        if (diff_mw > pw->max_power_mw) {
            diff_mw = pw->max_power_mw;
        }
        int32_t err = (int32_t)diff_mw;
        gov->power_integral_mw += err / 4;
        if (gov->power_integral_mw > (int32_t)pw->max_power_mw) {
            gov->power_integral_mw = (int32_t)pw->max_power_mw;
        }
        /* Step down smoothly until predicted OPP power fits inside max_power_mw */
        uint32_t step = (sample->avg_power_mw > pw->max_power_mw + (pw->max_power_mw / 10u))
                            ? 2u
                            : 1u;
        if (desired > floor_ps + step) {
            desired -= step;
        } else {
            desired = floor_ps;
        }
        throttled = true;
        gov->stats.power_throttle_events++;
    } else if (sample->avg_power_mw < pw->avg_power_target_mw && gov->power_integral_mw > 0) {
        gov->power_integral_mw /= 2;
    }

    /* Guardrail 2: Thermal ceiling (soft throttle & critical clamp) */
    if (sample->die_temp_mc >= pw->thermal_critical_mc) {
        uint32_t safe_ps = (pw->boot_pstate >= floor_ps) ? pw->boot_pstate : floor_ps;
        if (desired > safe_ps) {
            desired = safe_ps;
        }
        throttled = true;
        gov->stats.thermal_throttle_events++;
    } else if (sample->die_temp_mc >= pw->thermal_throttle_mc) {
        if (desired > pw->nominal_pstate) {
            desired = pw->nominal_pstate;
        }
        throttled = true;
        gov->stats.thermal_throttle_events++;
    }

    /* Clamp into [floor_ps, ceil_ps] */
    if (desired > ceil_ps) {
        desired = ceil_ps;
    }
    if (desired < floor_ps) {
        desired = floor_ps;
    }

    if (throttled) {
        next_state = AGX_PWR_STATE_THROTTLED;
    } else if (next_state != AGX_PWR_STATE_IDLE) {
        next_state = (desired == pw->max_pstate) ? AGX_PWR_STATE_TURBO : AGX_PWR_STATE_ACTIVE;
    }

    bool changed = false;
    agx_pwr_apply_pstate(gov, desired, next_state, &changed);

    if (out_new_pstate != NULL) {
        *out_new_pstate = gov->current_pstate;
    }
    return changed;
}

bool agx_power_gov_on_power_state(agx_power_governor_t *gov,
                                  bool enter_d0,
                                  uint64_t now_ms,
                                  uint32_t *out_new_pstate) {
    if (gov == NULL || !gov->initialized) {
        return false;
    }

    bool changed = false;
    if (!enter_d0) {
        /* Entering D3: clock-gate to P0 cleanly and reset integral state */
        gov->d0_powered        = false;
        gov->power_integral_mw = 0;
        gov->boost_until_ms    = 0ULL;
        gov->stats.d3_transitions++;
        agx_pwr_apply_pstate(gov, 0u, AGX_PWR_STATE_OFF_D3, &changed);
    } else {
        /* Resuming to D0: re-arm initdata ceiling and restore ready P-state */
        gov->d0_powered     = true;
        gov->last_active_ms = now_ms;
        gov->stats.d0_transitions++;
        uint32_t resume_ps = gov->initdata_applied
                                 ? ((gov->mode == AGX_PWR_MODE_MAX_PERF)
                                        ? agx_pwr_mode_ceiling(gov)
                                        : gov->profile->power.nominal_pstate)
                                 : gov->profile->power.boot_pstate;
        agx_power_state_t st = (resume_ps == gov->profile->power.max_pstate)
                                   ? AGX_PWR_STATE_TURBO
                                   : AGX_PWR_STATE_ACTIVE;
        agx_pwr_apply_pstate(gov, resume_ps, st, &changed);
    }

    if (out_new_pstate != NULL) {
        *out_new_pstate = gov->current_pstate;
    }
    return changed;
}

uint32_t agx_power_gov_clock_pct_of_turbo(const agx_power_governor_t *gov) {
    if (gov == NULL || !gov->initialized || gov->profile == NULL ||
        gov->profile->power.turbo_freq_mhz == 0u) {
        return 0u;
    }
    return (uint32_t)(((uint64_t)gov->current_freq_mhz * 100ULL) /
                      (uint64_t)gov->profile->power.turbo_freq_mhz);
}

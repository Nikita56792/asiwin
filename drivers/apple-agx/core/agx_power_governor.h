/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX GPU Power InitData Builder & Dynamic P-State Boost Governor
 *
 * Eliminates the default ~60-70% Apple Silicon ASC/AGX boot-clock cap by:
 *  1. Populating per-SoC ASC firmware power initdata tables (OPP frequency /
 *     voltage / power curves, avg_power_target_mw, max_power_mw, ppm_kp/ki,
 *     min_pstate..max_pstate, idle_to_off_ms).
 *  2. Dynamically boosting GPU clocks to P-max (95-100% turbo) under active
 *     3D/Compute/Blit workloads with boost-hold hysteresis.
 *  3. Enforcing thermal & power-budget guardrails so sustained loads stay
 *     within safe silicon limits while idling down quickly when queues drain.
 *
 * Freestanding C11 (zero libc / floating-point ABI dependencies).
 */

#ifndef APPLE_AGX_POWER_GOVERNOR_H_
#define APPLE_AGX_POWER_GOVERNOR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "agx_hw_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_PWR_INITDATA_MAGIC   0x50575247u /* "GRWP" */
#define AGX_PWR_INITDATA_VERSION 0x00010000u

typedef enum agx_power_mode {
    AGX_PWR_MODE_BALANCED    = 0u, /* Ramp on load, idle down after idle_to_off_ms */
    AGX_PWR_MODE_MAX_PERF    = 1u, /* Pin high floor (>= nominal), instant P-max boost */
    AGX_PWR_MODE_POWER_SAVER = 2u  /* Cap at nominal_pstate to save battery */
} agx_power_mode_t;

typedef enum agx_power_state {
    AGX_PWR_STATE_OFF_D3    = 0u, /* Adapter in D3 / clock-gated P0 */
    AGX_PWR_STATE_IDLE      = 1u, /* Awake in D0, parked at min_pstate */
    AGX_PWR_STATE_ACTIVE    = 2u, /* Running intermediate P-state */
    AGX_PWR_STATE_TURBO     = 3u, /* Running at P-max (95-100% turbo clock) */
    AGX_PWR_STATE_THROTTLED = 4u  /* Thermal or power-budget guardrail active */
} agx_power_state_t;

/*
 * Firmware InitData Power Table sent to gfx-asc during GPU initialization.
 * Unlocks the full OPP table up to max_pstate (P-max) and configures the
 * ASC hardware power/frequency controller (PPM).
 */
typedef struct agx_fw_power_initdata {
    uint32_t        magic;
    uint32_t        version;
    uint32_t        chip_id;
    uint32_t        fw_schema;
    uint32_t        min_pstate;
    uint32_t        max_pstate;
    uint32_t        nominal_pstate;
    uint32_t        nominal_freq_mhz;
    uint32_t        turbo_freq_mhz;
    uint32_t        avg_power_target_mw;
    uint32_t        max_power_mw;
    uint32_t        ppm_kp_q16;
    uint32_t        ppm_ki_q16;
    uint32_t        idle_to_off_ms;
    uint32_t        fast_die0_release_temp_c;
    uint32_t        opp_count;
    agx_opp_entry_t opp_table[AGX_MAX_PERF_STATES];
    uint64_t        checksum;
} agx_fw_power_initdata_t;

/* Workload & thermal telemetry snapshot fed into the governor */
typedef struct agx_power_telemetry_sample {
    uint64_t now_ms;
    uint32_t inflight_ta;
    uint32_t inflight_3d;
    uint32_t inflight_compute;
    uint32_t inflight_blit;
    uint32_t busy_pct;        /* 0..100 GPU active utilization */
    uint32_t die_temp_mc;     /* Millidegrees Celsius (e.g., 68000 = 68.0C) */
    uint32_t avg_power_mw;    /* Measured rolling average GPU power (mW) */
    uint32_t frame_time_us;   /* Recent frame time (0 if unknown) */
    uint32_t target_frame_us; /* Display frame budget (e.g., 8333 for 120 Hz) */
} agx_power_telemetry_sample_t;

typedef struct agx_power_gov_stats {
    uint64_t pstate_changes;
    uint64_t turbo_boost_entries;
    uint64_t thermal_throttle_events;
    uint64_t power_throttle_events;
    uint64_t idle_down_events;
    uint64_t d3_transitions;
    uint64_t d0_transitions;
    uint32_t peak_freq_mhz;
    uint32_t peak_pstate;
} agx_power_gov_stats_t;

typedef struct agx_power_governor {
    const agx_hw_profile_t *profile;
    agx_fw_power_initdata_t initdata;
    agx_power_mode_t        mode;
    agx_power_state_t       state;
    bool                    initdata_applied;
    bool                    d0_powered;
    uint32_t                ceiling_pstate;  /* boot_pstate until initdata applied */
    uint32_t                floor_pstate;
    uint32_t                current_pstate;
    uint32_t                target_pstate;
    uint32_t                current_freq_mhz;
    uint32_t                current_volt_mv;
    uint32_t                last_die_temp_mc;
    uint32_t                last_power_mw;
    int32_t                 power_integral_mw;
    uint64_t                last_active_ms;
    uint64_t                boost_until_ms;
    uint64_t                last_tick_ms;
    agx_power_gov_stats_t   stats;
    bool                    initialized;
} agx_power_governor_t;

/* Build & validate ASC firmware power initdata from a validated SoC profile */
bool agx_power_build_initdata(const agx_hw_profile_t *profile,
                              agx_fw_power_initdata_t *out_initdata);

bool agx_power_validate_initdata(const agx_fw_power_initdata_t *initdata);

/* Governor lifecycle */
bool agx_power_gov_init(agx_power_governor_t *gov,
                        const agx_hw_profile_t *profile,
                        agx_power_mode_t mode);

/*
 * Commit firmware power initdata to ASC, lifting the ~60% boot P-state cap
 * up to full max_pstate (100% turbo clock).
 */
bool agx_power_gov_apply_initdata(agx_power_governor_t *gov,
                                  agx_fw_power_initdata_t *out_initdata);

bool agx_power_gov_set_mode(agx_power_governor_t *gov, agx_power_mode_t mode);

/*
 * Notify governor of incoming 3D / Compute / Blit submission burst.
 * Immediately boosts target_pstate toward P-max when unlocked and refreshes
 * boost-hold hysteresis window. Returns true if P-state changed.
 */
bool agx_power_gov_on_workload(agx_power_governor_t *gov,
                               uint32_t total_inflight,
                               bool heavy_3d_or_compute,
                               uint64_t now_ms,
                               uint32_t *out_new_pstate);

/*
 * Periodic governor update with utilization, temperature, and power readings.
 * Applies thermal/power guardrails or idles down cleanly after idle_to_off_ms.
 * Returns true if P-state changed.
 */
bool agx_power_gov_tick(agx_power_governor_t *gov,
                        const agx_power_telemetry_sample_t *sample,
                        uint32_t *out_new_pstate);

/* Clean WDDM D0 / D3 power state transition handler */
bool agx_power_gov_on_power_state(agx_power_governor_t *gov,
                                  bool enter_d0,
                                  uint64_t now_ms,
                                  uint32_t *out_new_pstate);

/* Percentage [0..100] of max turbo frequency currently active */
uint32_t agx_power_gov_clock_pct_of_turbo(const agx_power_governor_t *gov);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_POWER_GOVERNOR_H_ */

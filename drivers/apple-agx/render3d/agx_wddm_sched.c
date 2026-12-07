/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX WDDM 3.1/3.2 Multi-Engine Scheduler, Hardware VSync / ScanLine
 * Pacing, MPO / DirectFlip Evaluator, Power D0/D3 & TDR Recovery Coordinator
 *
 * Freestanding C11 (zero libc/malloc dependencies).
 */

#include "agx_wddm_sched.h"

static void agx_wddm_zero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static const agx_wddm_node_meta_t k_wddm_nodes[AGX_WDDM_NODE_COUNT] = {
    {
        .node_ordinal            = AGX_WDDM_NODE_3D,
        .engine_type             = AGX_WDDM_ENGINE_3D,
        .primary_channel         = AGX_FW_CHAN_3D,
        .friendly_name           = "Apple AGX 3D Graphics (TA+3D)",
        .supports_preemption     = true,
        .supports_per_engine_tdr = true
    },
    {
        .node_ordinal            = AGX_WDDM_NODE_COMPUTE,
        .engine_type             = AGX_WDDM_ENGINE_COMPUTE,
        .primary_channel         = AGX_FW_CHAN_COMPUTE,
        .friendly_name           = "Apple AGX Async Compute (CDM)",
        .supports_preemption     = true,
        .supports_per_engine_tdr = true
    },
    {
        .node_ordinal            = AGX_WDDM_NODE_COPY,
        .engine_type             = AGX_WDDM_ENGINE_COPY,
        .primary_channel         = AGX_FW_CHAN_BLIT,
        .friendly_name           = "Apple AGX Copy/Blit DMA",
        .supports_preemption     = true,
        .supports_per_engine_tdr = true
    }
};

static uint32_t agx_wddm_clamp_refresh(const agx_hw_profile_t *profile,
                                       uint32_t hz) {
    uint32_t max_hz = agx_hw_profile_has_cap(profile, AGX_CAP_PROMOTION_120HZ)
                          ? AGX_DF_PROMOTION_MAX_HZ
                          : 60u;
    if (hz == 0u) {
        return max_hz;
    }
    if (hz < AGX_DF_PROMOTION_MIN_HZ) {
        return AGX_DF_PROMOTION_MIN_HZ;
    }
    if (hz > max_hz) {
        return max_hz;
    }
    return hz;
}

bool agx_wddm_ctrl_init(agx_wddm_adapter_ctrl_t *ctrl,
                        const agx_hw_profile_t *profile,
                        agx_power_governor_t *power_gov,
                        agx_fw_queue_mgr_t *fw_queue,
                        agx_directflip_swapchain_t *swapchain,
                        uint32_t width,
                        uint32_t height,
                        uint32_t refresh_hz,
                        uint64_t start_ns) {
    if (ctrl == NULL || profile == NULL || !agx_hw_profile_validate(profile) ||
        width == 0u || height == 0u) {
        return false;
    }

    agx_wddm_zero(ctrl, sizeof(*ctrl));
    ctrl->profile        = profile;
    ctrl->power_gov      = power_gov;
    ctrl->fw_queue       = fw_queue;
    ctrl->swapchain      = swapchain;
    ctrl->in_d0          = true;
    ctrl->source_visible = true;

    const uint32_t clamped_hz = agx_wddm_clamp_refresh(profile, refresh_hz);
    uint64_t vblank_u64 = ((uint64_t)height * (uint64_t)AGX_WDDM_VBLANK_PCT) / 100ULL;
    if (vblank_u64 < 8ULL) {
        vblank_u64 = 8ULL;
    }
    if (vblank_u64 > (uint64_t)UINT32_MAX - (uint64_t)height) {
        return false;
    }
    uint32_t vblank_lines = (uint32_t)vblank_u64;

    ctrl->vsync.enabled       = false;
    ctrl->vsync.active_width  = width;
    ctrl->vsync.active_height = height;
    ctrl->vsync.total_lines   = height + vblank_lines;
    ctrl->vsync.refresh_hz    = clamped_hz;
    ctrl->vsync.period_ns     = AGX_DF_NS_PER_SECOND / (uint64_t)clamped_hz;
    ctrl->vsync.epoch_ns      = start_ns;
    ctrl->vsync.last_vsync_ns = start_ns;

    ctrl->brightness.ac_default_level = (uint8_t)AGX_BRIGHTNESS_DEFAULT_AC;
    ctrl->brightness.dc_default_level = (uint8_t)AGX_BRIGHTNESS_DEFAULT_DC;
    ctrl->brightness.current_level    = (uint8_t)AGX_BRIGHTNESS_DEFAULT_AC;
    ctrl->brightness.current_pwm_duty =
        agx_wddm_brightness_to_pwm(ctrl->brightness.current_level);
    ctrl->brightness.set_count        = 0u;
    ctrl->brightness.initialized      = true;

    /* Target 0: Built-in Apple DCP Retina / ProMotion eDP panel (always connected) */
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].target_id       = AGX_TARGET_INTERNAL_EDP;
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].kind            = AGX_TARGET_KIND_INTERNAL_EDP;
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].connected       = true;
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].active          = true;
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].hotplug_capable = false;
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].width           = width;
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].height          = height;
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].refresh_hz      = clamped_hz;
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].max_width       = width;
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].max_height      = height;
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].max_refresh_hz  =
        agx_hw_profile_has_cap(profile, AGX_CAP_PROMOTION_120HZ)
            ? AGX_DF_PROMOTION_MAX_HZ
            : 60u;

    /* Target 1: External USB-C DisplayPort Alt-Mode via DCPext / ATC-PHY */
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].target_id       = AGX_TARGET_EXTERNAL_DP;
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].kind            = AGX_TARGET_KIND_EXTERNAL_DP;
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].connected       = false;
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].active          = false;
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].hotplug_capable = true;
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].width           = 0u;
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].height          = 0u;
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].refresh_hz      = 0u;
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].max_width       = AGX_EXT_DP_MAX_WIDTH;
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].max_height      = AGX_EXT_DP_MAX_HEIGHT;
    ctrl->targets[AGX_TARGET_EXTERNAL_DP].max_refresh_hz  = AGX_EXT_DP_MAX_HZ;

    ctrl->initialized         = true;
    return true;
}

/* ==========================================================================
 * Multi-Engine WDDM Node Topology
 * ========================================================================== */

uint32_t agx_wddm_get_node_count(void) {
    return AGX_WDDM_NODE_COUNT;
}

bool agx_wddm_get_node_metadata(uint32_t node_ordinal,
                                agx_wddm_node_meta_t *out_meta) {
    if (out_meta == NULL || node_ordinal >= AGX_WDDM_NODE_COUNT) {
        return false;
    }
    *out_meta = k_wddm_nodes[node_ordinal];
    return true;
}

agx_fw_channel_t agx_wddm_node_to_fw_channel(uint32_t node_ordinal) {
    if (node_ordinal >= AGX_WDDM_NODE_COUNT) {
        return AGX_FW_CHAN_3D;
    }
    return k_wddm_nodes[node_ordinal].primary_channel;
}

/* ==========================================================================
 * Hardware VSync Control & ScanLine Estimation
 * ========================================================================== */

bool agx_wddm_control_interrupt(agx_wddm_adapter_ctrl_t *ctrl,
                                bool enable_vsync,
                                uint64_t now_ns) {
    if (ctrl == NULL || !ctrl->initialized) {
        return false;
    }
    if (enable_vsync && !ctrl->in_d0) {
        /* Cannot arm VSync while display adapter is powered down in D3 */
        ctrl->vsync.enabled = false;
        return false;
    }
    if (enable_vsync && !ctrl->vsync.enabled) {
        ctrl->vsync.epoch_ns      = now_ns;
        ctrl->vsync.last_vsync_ns = now_ns;
    }
    ctrl->vsync.enabled = enable_vsync;
    return true;
}

bool agx_wddm_set_refresh_hz(agx_wddm_adapter_ctrl_t *ctrl,
                             uint32_t refresh_hz,
                             uint64_t now_ns) {
    if (ctrl == NULL || !ctrl->initialized) {
        return false;
    }
    const uint32_t clamped = agx_wddm_clamp_refresh(ctrl->profile, refresh_hz);
    ctrl->vsync.refresh_hz = clamped;
    ctrl->vsync.period_ns  = AGX_DF_NS_PER_SECOND / (uint64_t)clamped;
    ctrl->vsync.epoch_ns   = now_ns;

    if (ctrl->swapchain != NULL && ctrl->swapchain->initialized) {
        (void)agx_df_set_vrr_target_hz(ctrl->swapchain, clamped, NULL, NULL);
    }
    return true;
}

bool agx_wddm_get_scanline(const agx_wddm_adapter_ctrl_t *ctrl,
                           uint64_t now_ns,
                           bool *out_in_vblank,
                           uint32_t *out_scanline) {
    if (ctrl == NULL || !ctrl->initialized ||
        out_in_vblank == NULL || out_scanline == NULL) {
        return false;
    }
    if (!ctrl->in_d0 || ctrl->vsync.period_ns == 0ULL ||
        ctrl->vsync.total_lines == 0u) {
        *out_in_vblank = true;
        *out_scanline  = 0u;
        return true;
    }

    const uint64_t elapsed = (now_ns >= ctrl->vsync.epoch_ns)
                                 ? (now_ns - ctrl->vsync.epoch_ns)
                                 : 0ULL;
    const uint64_t phase_ns = elapsed % ctrl->vsync.period_ns;
    const uint32_t line = (uint32_t)((phase_ns * (uint64_t)ctrl->vsync.total_lines) /
                                     ctrl->vsync.period_ns);

    if (line >= ctrl->vsync.active_height) {
        *out_in_vblank = true;
        *out_scanline  = 0u;
    } else {
        *out_in_vblank = false;
        *out_scanline  = line;
    }
    return true;
}

bool agx_wddm_process_vsync_irq(agx_wddm_adapter_ctrl_t *ctrl,
                                uint64_t now_ns,
                                uint64_t completed_gpu_fence,
                                uint64_t *out_latched_present_id) {
    if (out_latched_present_id != NULL) {
        *out_latched_present_id = 0ULL;
    }
    if (ctrl == NULL || !ctrl->initialized || !ctrl->in_d0) {
        return false;
    }

    ctrl->vsync.vsync_seq++;
    ctrl->vsync.last_vsync_ns = now_ns;

    if (ctrl->swapchain != NULL && ctrl->swapchain->initialized) {
        (void)agx_df_on_vsync(ctrl->swapchain, now_ns, completed_gpu_fence,
                              out_latched_present_id);
    }

    if (ctrl->vsync.enabled) {
        ctrl->vsync.interrupts_delivered++;
        return true;
    }
    return false;
}

uint64_t agx_wddm_compute_next_vsync_due_100ns(
    const agx_wddm_adapter_ctrl_t *ctrl,
    uint64_t now_ns) {
    if (ctrl == NULL || !ctrl->initialized || ctrl->vsync.period_ns == 0ULL) {
        return 166667ULL; /* Default 60 Hz = 16.6667 ms */
    }

    const uint64_t period_ns = ctrl->vsync.period_ns;
    uint64_t remaining_ns = period_ns;

    if (now_ns >= ctrl->vsync.epoch_ns) {
        const uint64_t elapsed_ns = now_ns - ctrl->vsync.epoch_ns;
        const uint64_t phase_ns   = elapsed_ns % period_ns;
        remaining_ns = period_ns - phase_ns;
        /* If we're within < 1 ms of the current edge, pace to the following edge */
        if (remaining_ns < AGX_WDDM_MIN_VSYNC_DUE_100NS * 100ULL) {
            remaining_ns += period_ns;
        }
    }

    uint64_t due_100ns = (remaining_ns + 50ULL) / 100ULL;
    if (due_100ns < AGX_WDDM_MIN_VSYNC_DUE_100NS) {
        due_100ns = AGX_WDDM_MIN_VSYNC_DUE_100NS;
    }
    return due_100ns;
}

/* ==========================================================================
 * Display Brightness DDI (DXGK_BRIGHTNESS_INTERFACE v1) & DCP Backlight PWM
 * ========================================================================== */

uint16_t agx_wddm_brightness_to_pwm(uint8_t level_pct) {
    if (level_pct == 0u) {
        return 0u;
    }
    if (level_pct >= AGX_BRIGHTNESS_MAX_LEVEL) {
        return (uint16_t)AGX_BRIGHTNESS_PWM_MAX;
    }
    /* Perceptual gamma ~2.0 curve for smooth visual brightness slider response */
    const uint32_t lv = (uint32_t)level_pct;
    uint32_t pwm = (lv * lv * (uint32_t)AGX_BRIGHTNESS_PWM_MAX + 5000u) / 10000u;
    /* Keep minimum non-zero duty for 1% so Apple panel backlight stays visible */
    if (pwm < 0x0100u) {
        pwm = 0x0100u;
    }
    if (pwm > (uint32_t)AGX_BRIGHTNESS_PWM_MAX) {
        pwm = (uint32_t)AGX_BRIGHTNESS_PWM_MAX;
    }
    return (uint16_t)pwm;
}

uint32_t agx_wddm_brightness_pct_to_millinits(uint8_t level_pct) {
    /* Pure-integer gamma-2.0 perceptual curve: 0% -> 2000 mN (2 nits), 100% -> 500000 mN (500 nits) */
    const uint32_t pct  = (level_pct > AGX_BRIGHTNESS_MAX_LEVEL)
                              ? (uint32_t)AGX_BRIGHTNESS_MAX_LEVEL
                              : (uint32_t)level_pct;
    const uint64_t span = (uint64_t)(AGX_BRIGHTNESS_MAX_MILLINITS - AGX_BRIGHTNESS_MIN_MILLINITS);
    const uint64_t mn   = (uint64_t)AGX_BRIGHTNESS_MIN_MILLINITS +
                          ((span * (uint64_t)pct * (uint64_t)pct + 5000ULL) / 10000ULL);
    if (mn < AGX_BRIGHTNESS_MIN_MILLINITS) {
        return AGX_BRIGHTNESS_MIN_MILLINITS;
    }
    if (mn > AGX_BRIGHTNESS_MAX_MILLINITS) {
        return AGX_BRIGHTNESS_MAX_MILLINITS;
    }
    return (uint32_t)mn;
}

uint8_t agx_wddm_millinits_to_brightness_pct(uint32_t millinits) {
    /* Inverse of gamma-2.0 perceptual curve using exact integer square root (zero FPU) */
    if (millinits <= AGX_BRIGHTNESS_MIN_MILLINITS) {
        return 0u;
    }
    if (millinits >= AGX_BRIGHTNESS_MAX_MILLINITS) {
        return (uint8_t)AGX_BRIGHTNESS_MAX_LEVEL;
    }
    const uint64_t span   = (uint64_t)(AGX_BRIGHTNESS_MAX_MILLINITS - AGX_BRIGHTNESS_MIN_MILLINITS);
    const uint64_t num    = (uint64_t)(millinits - AGX_BRIGHTNESS_MIN_MILLINITS) * 10000ULL;
    const uint32_t scaled = (uint32_t)((num + (span / 2ULL)) / span); /* 0..10000 = pct^2 */

    /* Exact binary search for rounded integer sqrt in [0..100] */
    uint32_t lo = 0u;
    uint32_t hi = AGX_BRIGHTNESS_MAX_LEVEL;
    while (lo < hi) {
        const uint32_t mid = (lo + hi + 1u) / 2u;
        if (mid * mid <= scaled) {
            lo = mid;
        } else {
            hi = mid - 1u;
        }
    }
    /* Round to nearest integer percentage */
    if (lo < AGX_BRIGHTNESS_MAX_LEVEL) {
        const uint32_t lo_sq   = lo * lo;
        const uint32_t next_sq = (lo + 1u) * (lo + 1u);
        if ((scaled - lo_sq) >= (next_sq - scaled)) {
            lo++;
        }
    }
    return (uint8_t)lo;
}

bool agx_wddm_get_possible_brightness(const agx_wddm_adapter_ctrl_t *ctrl,
                                      uint8_t *out_levels,
                                      uint32_t buffer_size,
                                      uint8_t *out_level_count) {
    if (out_level_count != NULL) {
        *out_level_count = 0u;
    }
    if (ctrl == NULL || !ctrl->initialized || !ctrl->brightness.initialized ||
        out_levels == NULL || out_level_count == NULL) {
        return false;
    }
    if (buffer_size < AGX_BRIGHTNESS_LEVEL_COUNT) {
        return false;
    }

    /* Per WDK DXGK_BRIGHTNESS_GET_POSSIBLE contract:
     *   [0] = AC default, [1] = DC default, [2..102] = 0..100% steps */
    out_levels[0] = ctrl->brightness.ac_default_level;
    out_levels[1] = ctrl->brightness.dc_default_level;
    for (uint32_t i = 0u; i <= AGX_BRIGHTNESS_MAX_LEVEL; ++i) {
        out_levels[2u + i] = (uint8_t)i;
    }
    *out_level_count = (uint8_t)AGX_BRIGHTNESS_LEVEL_COUNT;
    return true;
}

bool agx_wddm_set_brightness(agx_wddm_adapter_ctrl_t *ctrl,
                             uint8_t level_pct,
                             const agx_dcp_backlight_ops_t *hw_ops) {
    if (ctrl == NULL || !ctrl->initialized || !ctrl->brightness.initialized) {
        return false;
    }

    const uint8_t clamped = (level_pct > AGX_BRIGHTNESS_MAX_LEVEL)
                                ? (uint8_t)AGX_BRIGHTNESS_MAX_LEVEL
                                : level_pct;
    const uint16_t pwm = agx_wddm_brightness_to_pwm(clamped);

    if (hw_ops != NULL && hw_ops->set_backlight_pwm != NULL) {
        if (!hw_ops->set_backlight_pwm(hw_ops->ctx, clamped, pwm)) {
            return false;
        }
    }

    ctrl->brightness.current_level    = clamped;
    ctrl->brightness.current_pwm_duty = pwm;
    ctrl->brightness.set_count++;
    return true;
}

bool agx_wddm_get_brightness(const agx_wddm_adapter_ctrl_t *ctrl,
                             uint8_t *out_level_pct) {
    if (ctrl == NULL || !ctrl->initialized || !ctrl->brightness.initialized ||
        out_level_pct == NULL) {
        return false;
    }
    *out_level_pct = ctrl->brightness.current_level;
    return true;
}

/* ==========================================================================
 * Multi-Plane Overlay (MPO) / DirectFlip Support Evaluator
 * ========================================================================== */

bool agx_wddm_check_mpo(const agx_wddm_adapter_ctrl_t *ctrl,
                        const agx_wddm_mpo_plane_t *planes,
                        uint32_t plane_count,
                        bool *out_supported) {
    if (out_supported != NULL) {
        *out_supported = false;
    }
    if (ctrl == NULL || !ctrl->initialized || planes == NULL ||
        plane_count == 0u || out_supported == NULL) {
        return false;
    }
    if (plane_count > AGX_WDDM_MAX_MPO_PLANES) {
        *out_supported = false;
        return true;
    }

    const uint64_t pa_limit = 1ULL << ctrl->profile->uat_pa_bits;
    uint32_t active_planes = 0u;

    for (uint32_t i = 0u; i < plane_count; ++i) {
        const agx_wddm_mpo_plane_t *pl = &planes[i];
        if (!pl->enabled) {
            continue;
        }
        ++active_planes;

        /* Apple DCP hardware requires 16 KiB UAT-aligned PA within SoC PA limit */
        if (pl->phys_addr == 0ULL ||
            (pl->phys_addr & (AGX_DF_DEFAULT_PA_ALIGN - 1ULL)) != 0ULL ||
            pl->phys_addr >= pa_limit ||
            pl->size_bytes == 0ULL ||
            pl->size_bytes > (pa_limit - pl->phys_addr)) {
            *out_supported = false;
            return true;
        }

        /* Support up to 2x upscaling or 1:1 scanout per DCP plane */
        if (pl->src_width == 0u || pl->src_height == 0u ||
            pl->dst_width == 0u || pl->dst_height == 0u ||
            pl->dst_width > ctrl->vsync.active_width ||
            pl->dst_height > ctrl->vsync.active_height ||
            (uint64_t)pl->dst_width > (uint64_t)pl->src_width * 2ULL ||
            (uint64_t)pl->dst_height > (uint64_t)pl->src_height * 2ULL) {
            *out_supported = false;
            return true;
        }

        /* Native 10-bit DCP formats and 8-bit BGRA are accepted for MPO planes */
        if (pl->format != DCP_FMT_X2R10G10B10 &&
            pl->format != DCP_FMT_X2B10G10R10 &&
            pl->format != DCP_FMT_B8G8R8X8) {
            *out_supported = false;
            return true;
        }
    }

    *out_supported = (active_planes > 0u);
    return true;
}

/* ==========================================================================
 * WDDM TDR: ResetFromTimeout & RestartFromTimeout
 * ========================================================================== */

agx_fw_status_t agx_wddm_reset_from_timeout(agx_wddm_adapter_ctrl_t *ctrl,
                                            uint64_t now_ms,
                                            bool reset_all_contexts,
                                            agx_fw_completion_record_t *out_aborted,
                                            uint32_t max_aborted,
                                            uint32_t *out_aborted_count) {
    if (out_aborted_count != NULL) {
        *out_aborted_count = 0u;
    }
    if (ctrl == NULL || !ctrl->initialized) {
        return AGX_FW_ERR_INVALID_ARG;
    }

    ctrl->tdr_reset_in_progress = true;

    if (ctrl->fw_queue == NULL || !ctrl->fw_queue->initialized) {
        return AGX_FW_OK;
    }

    /* If caller invokes ResetFromTimeout directly, force hang state if still healthy */
    if (ctrl->fw_queue->tdr.state == AGX_TDR_HEALTHY) {
        (void)agx_fw_report_fw_event(ctrl->fw_queue, AGX_FW_EVENT_TIMEOUT,
                                     AGX_FW_CHAN_3D, 0u, now_ms);
    }

    return agx_fw_tdr_recover(ctrl->fw_queue, now_ms, reset_all_contexts,
                              out_aborted, max_aborted, out_aborted_count);
}

bool agx_wddm_restart_from_timeout(agx_wddm_adapter_ctrl_t *ctrl,
                                   uint64_t now_ms,
                                   uint64_t now_ns) {
    if (ctrl == NULL || !ctrl->initialized) {
        return false;
    }

    /* Re-apply ASC power initdata so GPU does not stay capped at boot clock after TDR */
    if (ctrl->power_gov != NULL && ctrl->power_gov->initialized) {
        (void)agx_power_gov_apply_initdata(ctrl->power_gov, NULL);
        if (ctrl->in_d0) {
            uint32_t ps = 0u;
            (void)agx_power_gov_on_power_state(ctrl->power_gov, true, now_ms, &ps);
            if (ctrl->fw_queue != NULL && ctrl->fw_queue->initialized &&
                ctrl->fw_queue->channels[(uint32_t)AGX_FW_CHAN_FWCTRL].initialized) {
                (void)agx_fw_apply_perf_state(ctrl->fw_queue, ps,
                                              ctrl->power_gov->current_freq_mhz);
            }
        }
    }

    ctrl->vsync.epoch_ns        = now_ns;
    ctrl->tdr_reset_in_progress = false;
    ctrl->tdr_restarts_completed++;
    return true;
}

/* ==========================================================================
 * Clean D0 / D3 Power Transitions
 * ========================================================================== */

bool agx_wddm_set_power_state(agx_wddm_adapter_ctrl_t *ctrl,
                              bool enter_d0,
                              uint64_t now_ms,
                              uint64_t now_ns) {
    if (ctrl == NULL || !ctrl->initialized) {
        return false;
    }

    if (!enter_d0) {
        /* Entering D3 (sleep / hibernate / shutdown): quiesce cleanly */
        if (ctrl->in_d0) {
            ctrl->vsync_was_enabled_before_d3 = ctrl->vsync.enabled;
        }
        ctrl->vsync.enabled  = false;
        ctrl->source_visible = false;
        ctrl->in_d0          = false;
        ctrl->d3_suspend_count++;

        if (ctrl->power_gov != NULL && ctrl->power_gov->initialized) {
            (void)agx_power_gov_on_power_state(ctrl->power_gov, false, now_ms, NULL);
        }
        return true;
    }

    /* Resuming to D0: restore power ceiling, re-sync VSync epoch, reset visibility per WDDM */
    const bool returning_from_d3 = !ctrl->in_d0;
    ctrl->in_d0 = true;
    ctrl->d0_resume_count++;
    ctrl->vsync.epoch_ns      = now_ns;
    ctrl->vsync.last_vsync_ns = now_ns;
    if (returning_from_d3) {
        /* Per WDDM spec, visibility starts off after D3->D0 until DWM commits */
        ctrl->source_visible = false;
        ctrl->vsync.enabled  = ctrl->vsync_was_enabled_before_d3;
    }

    if (ctrl->power_gov != NULL && ctrl->power_gov->initialized) {
        uint32_t ps = 0u;
        (void)agx_power_gov_apply_initdata(ctrl->power_gov, NULL);
        (void)agx_power_gov_on_power_state(ctrl->power_gov, true, now_ms, &ps);
        if (ctrl->fw_queue != NULL && ctrl->fw_queue->initialized &&
            ctrl->fw_queue->channels[(uint32_t)AGX_FW_CHAN_FWCTRL].initialized) {
            (void)agx_fw_apply_perf_state(ctrl->fw_queue, ps,
                                          ctrl->power_gov->current_freq_mhz);
        }
    }
    return true;
}

/* ==========================================================================
 * External USB-C DisplayPort Alt-Mode Target #1 Hotplug State Machine
 * ========================================================================== */

bool agx_wddm_notify_external_display_hotplug(agx_wddm_adapter_ctrl_t *ctrl,
                                              bool connected,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t refresh_hz) {
    if (ctrl == NULL || !ctrl->initialized) {
        return false;
    }

    agx_wddm_display_target_t *ext = &ctrl->targets[AGX_TARGET_EXTERNAL_DP];

    if (connected) {
        if (width == 0u || height == 0u ||
            width > ext->max_width || height > ext->max_height ||
            refresh_hz < AGX_EXT_DP_MIN_HZ || refresh_hz > ext->max_refresh_hz) {
            return false;
        }
        ext->connected  = true;
        ext->active     = true;
        ext->width      = width;
        ext->height     = height;
        ext->refresh_hz = refresh_hz;
        ext->hotplug_epoch++;
        ext->connect_count++;
    } else {
        /* Disconnecting Target 1 leaves Target 0 internal panel 100% active & untouched */
        ext->connected  = false;
        ext->active     = false;
        ext->width      = 0u;
        ext->height     = 0u;
        ext->refresh_hz = 0u;
        ext->hotplug_epoch++;
        ext->disconnect_count++;
    }
    return true;
}

bool agx_wddm_get_target_state(const agx_wddm_adapter_ctrl_t *ctrl,
                               uint32_t target_id,
                               agx_wddm_display_target_t *out_target) {
    if (ctrl == NULL || !ctrl->initialized ||
        out_target == NULL || target_id >= AGX_MAX_TARGETS) {
        return false;
    }
    *out_target = ctrl->targets[target_id];
    return true;
}

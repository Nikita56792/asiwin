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
    const bool has_promotion = agx_hw_profile_has_cap(profile, AGX_CAP_PROMOTION_120HZ);
    const bool has_hdr10     = agx_hw_profile_has_cap(profile, AGX_CAP_HDR10_PQ);
    agx_wddm_display_target_t *t0 = &ctrl->targets[AGX_TARGET_INTERNAL_EDP];
    t0->target_id         = AGX_TARGET_INTERNAL_EDP;
    t0->kind              = AGX_TARGET_KIND_INTERNAL_EDP;
    t0->hw_pipe_available = (agx_hw_profile_get_dcp_pipe(profile, AGX_TARGET_INTERNAL_EDP) != NULL);
    t0->connected         = true;
    t0->active            = true;
    t0->hotplug_capable   = false;
    t0->vrr_supported     = has_promotion;
    t0->hdr_supported     = has_hdr10;
    t0->hdr_active        = false;
    t0->bpc               = has_hdr10 ? 10u : 8u;
    t0->width             = width;
    t0->height            = height;
    t0->refresh_hz        = clamped_hz;
    t0->min_refresh_hz    = has_promotion ? AGX_DF_PROMOTION_MIN_HZ : 60u;
    t0->max_width         = width;
    t0->max_height        = height;
    t0->max_refresh_hz    = has_promotion ? AGX_DF_PROMOTION_MAX_HZ : 60u;

    /* Targets 1..3: External USB-C DisplayPort Alt-Mode / HDMI via DCPext0..2 */
    for (uint32_t tid = 1u; tid < AGX_MAX_TARGETS; ++tid) {
        agx_wddm_display_target_t *ext = &ctrl->targets[tid];
        const bool pipe_ok = (agx_hw_profile_get_dcp_pipe(profile, tid) != NULL);
        ext->target_id          = tid;
        ext->kind               = AGX_TARGET_KIND_EXTERNAL_DP;
        ext->hw_pipe_available  = pipe_ok;
        ext->connected          = false;
        ext->active             = false;
        ext->hotplug_capable    = pipe_ok;
        ext->vrr_supported      = false;
        ext->hdr_supported      = false;
        ext->hdr_active         = false;
        ext->bpc                = 8u;
        ext->width              = 0u;
        ext->height             = 0u;
        ext->refresh_hz         = 0u;
        ext->min_refresh_hz     = AGX_EXT_DP_MIN_HZ;
        ext->max_width          = AGX_EXT_DP_MAX_WIDTH;
        ext->max_height         = AGX_EXT_DP_MAX_HEIGHT;
        ext->max_refresh_hz     = AGX_EXT_DP_MAX_HZ;
        ext->hpd.target_id      = tid;
        ext->hpd.dcpext_index   = tid - 1u;
        ext->hpd.connector      = AGX_EXT_CONN_NONE;
        ext->hpd.hpd_high       = false;
        ext->hpd.link_trained   = false;
    }

    ctrl->active_target_count = 1u;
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
    ctrl->targets[AGX_TARGET_INTERNAL_EDP].refresh_hz = clamped;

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
 * Multi-Display (Target 0 disp0 + Targets 1..3 dcpext0..2) HPD, Mode & Audio
 * ========================================================================== */

static uint32_t agx_wddm_recount_connected(const agx_wddm_adapter_ctrl_t *ctrl) {
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < AGX_MAX_TARGETS; ++i) {
        if (ctrl->targets[i].connected) {
            ++count;
        }
    }
    return count;
}

bool agx_wddm_notify_target_hotplug(agx_wddm_adapter_ctrl_t *ctrl,
                                    uint32_t target_id,
                                    bool connected,
                                    agx_wddm_target_kind_t kind,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t refresh_hz,
                                    bool vrr_supported,
                                    bool hdr_supported) {
    if (ctrl == NULL || !ctrl->initialized ||
        target_id == AGX_TARGET_INTERNAL_EDP || target_id >= AGX_MAX_TARGETS) {
        return false;
    }

    agx_wddm_display_target_t *ext = &ctrl->targets[target_id];

    if (connected) {
        if (!ext->hw_pipe_available) {
            return false;
        }
        if (kind != AGX_TARGET_KIND_EXTERNAL_DP &&
            kind != AGX_TARGET_KIND_EXTERNAL_HDMI) {
            return false;
        }
        if (width == 0u || height == 0u ||
            width > ext->max_width || height > ext->max_height ||
            refresh_hz < AGX_EXT_DP_MIN_HZ || refresh_hz > ext->max_refresh_hz) {
            return false;
        }

        const bool can_audio = agx_hw_profile_has_cap(
            ctrl->profile, AGX_CAP_DP_AUDIO_INFOFRAME);
        const bool can_hdr = hdr_supported;
        const bool can_vrr = vrr_supported && (refresh_hz > AGX_EXT_DP_MIN_HZ);

        ext->kind           = kind;
        ext->connected      = true;
        ext->active         = true;
        ext->vrr_supported  = can_vrr;
        ext->hdr_supported  = can_hdr;
        ext->hdr_active     = false;
        ext->bpc            = can_hdr ? 10u : 8u;
        ext->width          = width;
        ext->height         = height;
        ext->refresh_hz     = refresh_hz;
        ext->min_refresh_hz = can_vrr ? AGX_EXT_DP_MIN_HZ : refresh_hz;
        ext->hotplug_epoch++;
        ext->connect_count++;

        ext->hpd.target_id      = target_id;
        ext->hpd.dcpext_index   = target_id - 1u;
        ext->hpd.connector      = (kind == AGX_TARGET_KIND_EXTERNAL_HDMI)
                                      ? AGX_EXT_CONN_HDMI
                                      : AGX_EXT_CONN_DP_ALTMODE;
        ext->hpd.hpd_high       = true;
        ext->hpd.link_trained   = true;
        ext->hpd.lane_count     = 4u;
        ext->hpd.link_rate_mbps = (width >= 3840u && refresh_hz > 60u)
                                      ? (uint32_t)AGX_DP_RATE_HBR3
                                      : (uint32_t)AGX_DP_RATE_HBR2;
        ext->hpd.audio_capable  = can_audio;
        ext->hpd.hdr10_capable  = can_hdr;
        ext->hpd.vrr_capable    = can_vrr;
        ext->hpd.min_vrr_hz     = ext->min_refresh_hz;
        ext->hpd.max_vrr_hz     = refresh_hz;
        ext->hpd.edid_valid     = true;
        ext->hpd.hpd_irq_count++;
        ext->hpd.hpd_epoch      = ext->hotplug_epoch;

        ext->audio.sink_audio_capable = can_audio;
        ext->audio.jack_connected     = can_audio;
        ext->audio.stream_active      = false;
        if (can_audio) {
            if (agx_dcp_audio_build_infoframe(48000u, 2u, 16u, 0x00u,
                                              &ext->audio.last_infoframe)) {
                ext->audio.infoframe_updates++;
                if (ctrl->audio_hooks.on_audio_infoframe != NULL) {
                    (void)ctrl->audio_hooks.on_audio_infoframe(
                        ctrl->audio_hooks.ctx, target_id,
                        &ext->audio.last_infoframe, true);
                }
            }
        }
    } else {
        /* Disconnecting an external target leaves Target 0 and other connected targets untouched */
        ext->connected          = false;
        ext->active             = false;
        ext->vrr_supported      = false;
        ext->hdr_supported      = false;
        ext->hdr_active         = false;
        ext->bpc                = 8u;
        ext->width              = 0u;
        ext->height             = 0u;
        ext->refresh_hz         = 0u;
        ext->min_refresh_hz     = AGX_EXT_DP_MIN_HZ;
        ext->hotplug_epoch++;
        ext->disconnect_count++;

        ext->hpd.connector      = AGX_EXT_CONN_NONE;
        ext->hpd.hpd_high       = false;
        ext->hpd.link_trained   = false;
        ext->hpd.lane_count     = 0u;
        ext->hpd.link_rate_mbps = (uint32_t)AGX_DP_RATE_NONE;
        ext->hpd.audio_capable  = false;
        ext->hpd.hdr10_capable  = false;
        ext->hpd.vrr_capable    = false;
        ext->hpd.min_vrr_hz     = 0u;
        ext->hpd.max_vrr_hz     = 0u;
        ext->hpd.edid_valid     = false;
        ext->hpd.hpd_irq_count++;
        ext->hpd.hpd_epoch      = ext->hotplug_epoch;

        ext->audio.sink_audio_capable = false;
        ext->audio.jack_connected     = false;
        ext->audio.stream_active      = false;
        ext->audio.last_infoframe.valid = false;
        if (ctrl->audio_hooks.on_audio_infoframe != NULL) {
            (void)ctrl->audio_hooks.on_audio_infoframe(
                ctrl->audio_hooks.ctx, target_id, NULL, false);
        }
    }

    ctrl->active_target_count = agx_wddm_recount_connected(ctrl);
    return true;
}

bool agx_wddm_notify_external_display_hotplug(agx_wddm_adapter_ctrl_t *ctrl,
                                              bool connected,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t refresh_hz) {
    return agx_wddm_notify_target_hotplug(ctrl,
                                          AGX_TARGET_EXTERNAL_0,
                                          connected,
                                          AGX_TARGET_KIND_EXTERNAL_DP,
                                          width,
                                          height,
                                          refresh_hz,
                                          false,
                                          false);
}

bool agx_wddm_set_target_mode(agx_wddm_adapter_ctrl_t *ctrl,
                              uint32_t target_id,
                              uint32_t width,
                              uint32_t height,
                              uint32_t refresh_hz,
                              bool enable_hdr) {
    if (ctrl == NULL || !ctrl->initialized || target_id >= AGX_MAX_TARGETS) {
        return false;
    }
    agx_wddm_display_target_t *t = &ctrl->targets[target_id];
    if (!t->connected) {
        return false;
    }
    if (width == 0u || height == 0u ||
        width > t->max_width || height > t->max_height) {
        return false;
    }
    const uint32_t eff_max_hz =
        (target_id != AGX_TARGET_INTERNAL_EDP && t->hpd.max_vrr_hz > 0u &&
         t->hpd.max_vrr_hz < t->max_refresh_hz)
            ? t->hpd.max_vrr_hz
            : t->max_refresh_hz;
    if (refresh_hz < t->min_refresh_hz || refresh_hz > eff_max_hz) {
        return false;
    }
    if (enable_hdr && !t->hdr_supported) {
        return false;
    }

    t->width      = width;
    t->height     = height;
    t->refresh_hz = refresh_hz;
    t->hdr_active = enable_hdr;
    t->bpc        = (enable_hdr || t->hdr_supported) ? 10u : 8u;

    if (target_id == AGX_TARGET_INTERNAL_EDP) {
        ctrl->vsync.active_width  = width;
        ctrl->vsync.active_height = height;
        uint64_t vblank_u64 = ((uint64_t)height * (uint64_t)AGX_WDDM_VBLANK_PCT) / 100ULL;
        if (vblank_u64 < 8ULL) {
            vblank_u64 = 8ULL;
        }
        ctrl->vsync.total_lines = height + (uint32_t)vblank_u64;
        ctrl->vsync.refresh_hz  = refresh_hz;
        ctrl->vsync.period_ns   = AGX_DF_NS_PER_SECOND / (uint64_t)refresh_hz;
        if (ctrl->swapchain != NULL && ctrl->swapchain->initialized) {
            (void)agx_df_set_vrr_target_hz(ctrl->swapchain, refresh_hz, NULL, NULL);
        }
    }
    return true;
}

bool agx_wddm_validate_vidpn_path(const agx_wddm_adapter_ctrl_t *ctrl,
                                  uint32_t source_id,
                                  uint32_t target_id) {
    if (ctrl == NULL || !ctrl->initialized ||
        source_id >= AGX_MAX_TARGETS || target_id >= AGX_MAX_TARGETS) {
        return false;
    }
    if (!ctrl->targets[target_id].connected) {
        return false;
    }
    /* Keep single built-in panel default strictly 0 -> 0 when no external display is attached */
    if (agx_wddm_get_connected_target_count(ctrl) == 1u &&
        (source_id != AGX_TARGET_INTERNAL_EDP || target_id != AGX_TARGET_INTERNAL_EDP)) {
        return false;
    }
    return true;
}

uint32_t agx_wddm_get_connected_target_count(const agx_wddm_adapter_ctrl_t *ctrl) {
    if (ctrl == NULL || !ctrl->initialized) {
        return 0u;
    }
    return agx_wddm_recount_connected(ctrl);
}

bool agx_wddm_get_target_scanline(const agx_wddm_adapter_ctrl_t *ctrl,
                                  uint32_t target_id,
                                  uint64_t now_ns,
                                  bool *out_in_vblank,
                                  uint32_t *out_scanline) {
    if (ctrl == NULL || !ctrl->initialized ||
        target_id >= AGX_MAX_TARGETS ||
        out_in_vblank == NULL || out_scanline == NULL) {
        return false;
    }
    const agx_wddm_display_target_t *t = &ctrl->targets[target_id];
    if (!t->connected) {
        return false;
    }
    if (target_id == AGX_TARGET_INTERNAL_EDP) {
        return agx_wddm_get_scanline(ctrl, now_ns, out_in_vblank, out_scanline);
    }
    if (!ctrl->in_d0 || t->height == 0u || t->refresh_hz == 0u) {
        *out_in_vblank = true;
        *out_scanline  = 0u;
        return true;
    }
    const uint64_t period_ns = AGX_DF_NS_PER_SECOND / (uint64_t)t->refresh_hz;
    uint64_t vblank_u64 = ((uint64_t)t->height * (uint64_t)AGX_WDDM_VBLANK_PCT) / 100ULL;
    if (vblank_u64 < 8ULL) {
        vblank_u64 = 8ULL;
    }
    const uint32_t total_lines = t->height + (uint32_t)vblank_u64;
    const uint64_t elapsed = (now_ns >= ctrl->vsync.epoch_ns)
                                 ? (now_ns - ctrl->vsync.epoch_ns)
                                 : 0ULL;
    const uint64_t phase_ns = elapsed % period_ns;
    const uint32_t line = (uint32_t)((phase_ns * (uint64_t)total_lines) / period_ns);
    if (line >= t->height) {
        *out_in_vblank = true;
        *out_scanline  = 0u;
    } else {
        *out_in_vblank = false;
        *out_scanline  = line;
    }
    return true;
}

bool agx_wddm_register_audio_hooks(agx_wddm_adapter_ctrl_t *ctrl,
                                   const agx_dcp_audio_hooks_t *hooks) {
    if (ctrl == NULL || !ctrl->initialized) {
        return false;
    }
    if (hooks == NULL) {
        ctrl->audio_hooks.ctx                = NULL;
        ctrl->audio_hooks.on_audio_infoframe = NULL;
    } else {
        ctrl->audio_hooks = *hooks;
    }
    return true;
}

bool agx_wddm_update_target_audio_infoframe(agx_wddm_adapter_ctrl_t *ctrl,
                                            uint32_t target_id,
                                            uint32_t sample_rate_hz,
                                            uint8_t channels,
                                            uint8_t bits_per_sample,
                                            uint8_t channel_alloc) {
    if (ctrl == NULL || !ctrl->initialized ||
        target_id == AGX_TARGET_INTERNAL_EDP || target_id >= AGX_MAX_TARGETS) {
        return false;
    }
    agx_wddm_display_target_t *ext = &ctrl->targets[target_id];
    if (!ext->connected || !ext->audio.sink_audio_capable) {
        return false;
    }
    agx_dcp_audio_infoframe_t frame;
    if (!agx_dcp_audio_build_infoframe(sample_rate_hz, channels, bits_per_sample,
                                       channel_alloc, &frame)) {
        return false;
    }
    ext->audio.last_infoframe = frame;
    ext->audio.stream_active  = true;
    ext->audio.infoframe_updates++;
    if (ctrl->audio_hooks.on_audio_infoframe != NULL) {
        return ctrl->audio_hooks.on_audio_infoframe(
            ctrl->audio_hooks.ctx, target_id, &ext->audio.last_infoframe, true);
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

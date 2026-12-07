/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX WDDM 3.0 DirectFlip / Independent Flip DCP Scanout Swapchain Manager
 *
 * Freestanding C11 (zero libc/malloc dependencies).
 */

#include "agx_directflip.h"

static void agx_df_zero_mem(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static bool agx_df_is_power_of_two(uint64_t v) {
    return (v != 0ULL) && ((v & (v - 1ULL)) == 0ULL);
}

static bool agx_df_pa_valid(const agx_hw_profile_t *profile,
                            uint64_t pa,
                            uint64_t size,
                            uint64_t align) {
    if (profile == NULL || pa == 0ULL || size == 0ULL) {
        return false;
    }
    if (!agx_df_is_power_of_two(align) || (pa & (align - 1ULL)) != 0ULL) {
        return false;
    }
    uint64_t pa_limit = 1ULL << profile->uat_pa_bits;
    if (pa >= pa_limit || size > (pa_limit - pa)) {
        return false;
    }
    return true;
}

static bool agx_df_queue_push(agx_directflip_swapchain_t *sc, uint32_t buf_idx) {
    if (sc->queue_len >= AGX_DF_MAX_BUFFERS) {
        return false;
    }
    sc->queue[sc->queue_tail] = buf_idx;
    sc->queue_tail = (sc->queue_tail + 1u) % AGX_DF_MAX_BUFFERS;
    sc->queue_len++;
    return true;
}

static bool agx_df_queue_peek(const agx_directflip_swapchain_t *sc,
                              uint32_t *out_buf_idx) {
    if (sc->queue_len == 0u) {
        return false;
    }
    if (out_buf_idx != NULL) {
        *out_buf_idx = sc->queue[sc->queue_head];
    }
    return true;
}

static bool agx_df_queue_pop(agx_directflip_swapchain_t *sc,
                             uint32_t *out_buf_idx) {
    if (sc->queue_len == 0u) {
        return false;
    }
    if (out_buf_idx != NULL) {
        *out_buf_idx = sc->queue[sc->queue_head];
    }
    sc->queue_head = (sc->queue_head + 1u) % AGX_DF_MAX_BUFFERS;
    sc->queue_len--;
    return true;
}

static bool agx_df_commit_slot_to_dcp(agx_directflip_swapchain_t *sc,
                                      agx_df_buffer_slot_t *slot,
                                      bool immediate_tearing,
                                      uint32_t *out_swap_id) {
    uint32_t swap_id = 0u;
    if (sc->dcp_ops.commit_flip != NULL) {
        if (!sc->dcp_ops.commit_flip(sc->dcp_ops.ctx,
                                     slot->surface.phys_addr,
                                     slot->surface.gpu_va,
                                     slot->surface.width,
                                     slot->surface.height,
                                     slot->surface.stride_bytes,
                                     slot->surface.format,
                                     immediate_tearing,
                                     sc->current_frame_period_ns,
                                     &swap_id)) {
            return false;
        }
    } else {
        swap_id = (uint32_t)(slot->present_id & 0xFFFFFFFFULL);
    }

    slot->dcp_swap_id = swap_id;
    if (out_swap_id != NULL) {
        *out_swap_id = swap_id;
    }
    return true;
}

/* ==========================================================================
 * Lifecycle & Buffer Registration
 * ========================================================================== */

agx_df_status_t agx_df_swapchain_init(agx_directflip_swapchain_t *sc,
                                      const agx_hw_profile_t *profile,
                                      const agx_df_panel_config_t *panel,
                                      const agx_dcp_scanout_ops_t *dcp_ops,
                                      uint32_t buffer_count) {
    if (sc == NULL || profile == NULL || !agx_hw_profile_validate(profile) ||
        panel == NULL) {
        return AGX_DF_ERR_INVALID_ARG;
    }
    if (buffer_count < AGX_DF_MIN_BUFFERS || buffer_count > AGX_DF_MAX_BUFFERS) {
        return AGX_DF_ERR_INVALID_ARG;
    }
    if (panel->width == 0u || panel->height == 0u ||
        (uint64_t)panel->stride_bytes < (uint64_t)panel->width * 4ULL) {
        return AGX_DF_ERR_INVALID_ARG;
    }
    if (panel->min_refresh_hz == 0u ||
        panel->max_refresh_hz < panel->min_refresh_hz) {
        return AGX_DF_ERR_UNSUPPORTED_REFRESH;
    }
    if (panel->required_pa_align != 0ULL &&
        !agx_df_is_power_of_two(panel->required_pa_align)) {
        return AGX_DF_ERR_INVALID_ARG;
    }

    agx_df_zero_mem(sc, sizeof(*sc));
    sc->profile = profile;
    sc->panel = *panel;
    if (sc->panel.required_pa_align == 0ULL) {
        sc->panel.required_pa_align = AGX_DF_DEFAULT_PA_ALIGN;
    }
    if (dcp_ops != NULL) {
        sc->dcp_ops = *dcp_ops;
    }

    sc->buffer_count = buffer_count;
    sc->scanning_out_idx = -1;
    sc->scanout_pending_idx = -1;
    sc->next_present_id = 1ULL;

    for (uint32_t i = 0u; i < buffer_count; ++i) {
        sc->buffers[i].index = i;
        sc->buffers[i].state = AGX_DF_BUF_FREE;
    }

    uint32_t init_hz = panel->initial_refresh_hz;
    if (init_hz < panel->min_refresh_hz) {
        init_hz = panel->min_refresh_hz;
    } else if (init_hz > panel->max_refresh_hz) {
        init_hz = panel->max_refresh_hz;
    }
    sc->current_vrr_hz = init_hz;
    sc->current_frame_period_ns = AGX_DF_NS_PER_SECOND / (uint64_t)init_hz;
    sc->initialized = true;

    return AGX_DF_OK;
}

agx_df_status_t agx_df_register_buffer(agx_directflip_swapchain_t *sc,
                                       uint32_t buffer_index,
                                       const agx_df_surface_desc_t *surface) {
    if (sc == NULL || !sc->initialized) {
        return AGX_DF_ERR_NOT_INITIALIZED;
    }
    if (surface == NULL || buffer_index >= sc->buffer_count) {
        return AGX_DF_ERR_INVALID_BUFFER;
    }
    if (surface->width == 0u || surface->height == 0u ||
        (uint64_t)surface->stride_bytes < (uint64_t)surface->width * 4ULL) {
        return AGX_DF_ERR_INVALID_ARG;
    }
    uint64_t min_bytes = (uint64_t)surface->stride_bytes * (uint64_t)surface->height;
    if (surface->size_bytes < min_bytes) {
        return AGX_DF_ERR_INVALID_ARG;
    }
    agx_df_buffer_slot_t *slot = &sc->buffers[buffer_index];
    if (slot->state != AGX_DF_BUF_FREE) {
        return AGX_DF_ERR_BUFFER_BUSY;
    }

    slot->surface = *surface;
    slot->render_fence = 0ULL;
    slot->present_id = 0ULL;
    return AGX_DF_OK;
}

agx_df_status_t agx_df_acquire_next_buffer(agx_directflip_swapchain_t *sc,
                                           uint32_t *out_buffer_index) {
    if (sc == NULL || !sc->initialized) {
        return AGX_DF_ERR_NOT_INITIALIZED;
    }
    if (out_buffer_index == NULL) {
        return AGX_DF_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < sc->buffer_count; ++i) {
        if (sc->buffers[i].state == AGX_DF_BUF_FREE &&
            sc->buffers[i].surface.width > 0u) {
            sc->buffers[i].state = AGX_DF_BUF_RENDERING;
            *out_buffer_index = i;
            return AGX_DF_OK;
        }
    }
    return AGX_DF_ERR_NO_FREE_BUFFER;
}

/* ==========================================================================
 * DirectFlip Eligibility & ProMotion 24-120 Hz VRR Control
 * ========================================================================== */

bool agx_df_can_directflip(const agx_directflip_swapchain_t *sc,
                           const agx_df_surface_desc_t *surface,
                           agx_df_fallback_reason_t *out_reason) {
    agx_df_fallback_reason_t reason = AGX_DF_FALLBACK_NONE;

    if (sc == NULL || !sc->initialized || surface == NULL) {
        if (out_reason != NULL) {
            *out_reason = AGX_DF_FALLBACK_DIRECTFLIP_DISABLED;
        }
        return false;
    }

    if (!sc->panel.directflip_enabled) {
        reason = AGX_DF_FALLBACK_DIRECTFLIP_DISABLED;
    } else if (surface->format == DCP_FMT_B8G8R8X8 &&
               sc->panel.native_format != DCP_FMT_B8G8R8X8) {
        reason = AGX_DF_FALLBACK_FORMAT_BGRA8;
    } else if (surface->format != sc->panel.native_format) {
        reason = AGX_DF_FALLBACK_FORMAT_MISMATCH;
    } else if (surface->width != sc->panel.width ||
               surface->height != sc->panel.height) {
        reason = AGX_DF_FALLBACK_DIMENSION_MISMATCH;
    } else if (!agx_df_pa_valid(sc->profile, surface->phys_addr,
                                surface->size_bytes,
                                sc->panel.required_pa_align)) {
        reason = AGX_DF_FALLBACK_PA_MISALIGNED;
    }

    if (out_reason != NULL) {
        *out_reason = reason;
    }
    return (reason == AGX_DF_FALLBACK_NONE);
}

agx_df_status_t agx_df_set_vrr_target_hz(agx_directflip_swapchain_t *sc,
                                         uint32_t target_hz,
                                         uint32_t *out_applied_hz,
                                         uint64_t *out_period_ns) {
    if (sc == NULL || !sc->initialized) {
        return AGX_DF_ERR_NOT_INITIALIZED;
    }
    if (target_hz == 0u) {
        return AGX_DF_ERR_UNSUPPORTED_REFRESH;
    }

    uint32_t applied = target_hz;
    if (!sc->panel.vrr_enabled) {
        applied = sc->panel.max_refresh_hz;
    } else {
        if (applied < sc->panel.min_refresh_hz) {
            applied = sc->panel.min_refresh_hz;
        } else if (applied > sc->panel.max_refresh_hz) {
            applied = sc->panel.max_refresh_hz;
        }
    }

    uint64_t period_ns = AGX_DF_NS_PER_SECOND / (uint64_t)applied;
    if (sc->dcp_ops.set_vrr_period != NULL) {
        if (!sc->dcp_ops.set_vrr_period(sc->dcp_ops.ctx, applied, period_ns)) {
            return AGX_DF_ERR_DCP_COMMIT_FAILED;
        }
    }

    sc->current_vrr_hz = applied;
    sc->current_frame_period_ns = period_ns;

    if (out_applied_hz != NULL) {
        *out_applied_hz = applied;
    }
    if (out_period_ns != NULL) {
        *out_period_ns = period_ns;
    }
    return AGX_DF_OK;
}

agx_df_status_t agx_df_adapt_vrr_from_frametime(agx_directflip_swapchain_t *sc,
                                                uint64_t frame_time_ns,
                                                uint32_t *out_applied_hz) {
    if (sc == NULL || !sc->initialized) {
        return AGX_DF_ERR_NOT_INITIALIZED;
    }
    if (frame_time_ns == 0ULL) {
        return AGX_DF_ERR_INVALID_ARG;
    }

    /* Round to nearest integer Hz and clamp into ProMotion [min_hz, max_hz] */
    uint64_t hz_u64 = (AGX_DF_NS_PER_SECOND + (frame_time_ns / 2ULL)) / frame_time_ns;
    uint32_t target_hz = (hz_u64 > (uint64_t)sc->panel.max_refresh_hz)
                             ? sc->panel.max_refresh_hz
                             : (uint32_t)hz_u64;
    if (target_hz < sc->panel.min_refresh_hz) {
        target_hz = sc->panel.min_refresh_hz;
    }

    return agx_df_set_vrr_target_hz(sc, target_hz, out_applied_hz, NULL);
}

/* ==========================================================================
 * Present & VSync Latch State Machine
 * ========================================================================== */

agx_df_status_t agx_df_present(agx_directflip_swapchain_t *sc,
                               const agx_df_present_req_t *req,
                               agx_df_present_result_t *result) {
    if (sc == NULL || !sc->initialized) {
        return AGX_DF_ERR_NOT_INITIALIZED;
    }
    if (req == NULL || req->buffer_index >= sc->buffer_count) {
        return AGX_DF_ERR_INVALID_ARG;
    }

    agx_df_buffer_slot_t *slot = &sc->buffers[req->buffer_index];
    if (slot->surface.width == 0u) {
        return AGX_DF_ERR_INVALID_BUFFER;
    }
    if (slot->state != AGX_DF_BUF_RENDERING && slot->state != AGX_DF_BUF_FREE) {
        return AGX_DF_ERR_BUFFER_BUSY;
    }

    agx_df_present_result_t local_res;
    agx_df_zero_mem(&local_res, sizeof(local_res));

    agx_df_fallback_reason_t fb_reason = AGX_DF_FALLBACK_NONE;
    bool can_df = agx_df_can_directflip(sc, &slot->surface, &fb_reason);
    uint64_t pid = sc->next_present_id++;

    local_res.present_id = pid;
    local_res.fallback_reason = fb_reason;

    if (!can_df) {
        /* Automatic KMDOD NEON dcp_color_blit fallback for BGRA8 -> 10-bit panel */
        if (slot->surface.format != DCP_FMT_B8G8R8X8 ||
            slot->surface.cpu_ptr == NULL ||
            sc->panel.fallback_panel_dst.base == NULL) {
            return AGX_DF_ERR_BLIT_FALLBACK_FAILED;
        }

        dcp_surface_desc_t src_desc;
        src_desc.base = slot->surface.cpu_ptr;
        src_desc.width = slot->surface.width;
        src_desc.height = slot->surface.height;
        src_desc.stride_bytes = slot->surface.stride_bytes;
        src_desc.format = slot->surface.format;

        dcp_blit_stats_t bstats;
        agx_df_zero_mem(&bstats, sizeof(bstats));

        bool ok = false;
        if (req->dirty_rects != NULL && req->dirty_rect_count > 0u) {
            ok = dcp_blit_bgra8_to_10bit_rects(&src_desc,
                                               &sc->panel.fallback_panel_dst,
                                               req->dirty_rects,
                                               req->dirty_rect_count,
                                               &bstats);
        } else {
            dcp_rect_t full_rect = { 0u, 0u, src_desc.width, src_desc.height };
            ok = dcp_blit_bgra8_to_10bit_rect(&src_desc,
                                              &sc->panel.fallback_panel_dst,
                                              &full_rect,
                                              &bstats);
        }
        if (!ok) {
            return AGX_DF_ERR_BLIT_FALLBACK_FAILED;
        }

        slot->present_id = pid;
        slot->present_timestamp_ns = req->present_timestamp_ns;
        slot->present_path = AGX_DF_PATH_KMDOD_BLIT_FALLBACK;
        slot->state = AGX_DF_BUF_FREE;

        sc->stats.total_presents++;
        sc->stats.kmdod_blit_fallbacks++;
        sc->stats.cumulative_blit_stats.rects_processed += bstats.rects_processed;
        sc->stats.cumulative_blit_stats.rects_clipped_empty += bstats.rects_clipped_empty;
        sc->stats.cumulative_blit_stats.pixels_blitted += bstats.pixels_blitted;
        sc->stats.cumulative_blit_stats.bytes_written += bstats.bytes_written;

        local_res.path_taken = AGX_DF_PATH_KMDOD_BLIT_FALLBACK;
        local_res.committed_immediately = true;
        local_res.blit_stats = bstats;

        if (result != NULL) {
            *result = local_res;
        }
        return AGX_DF_OK;
    }

    /* Zero-copy DirectFlip / Independent Flip path */
    bool immediate_tear = (req->sync_interval == 0u) &&
                          req->allow_tearing &&
                          sc->panel.tearing_supported;
    bool fence_ready = (req->render_fence <= req->completed_gpu_fence);
    agx_df_path_t path = (immediate_tear || (sc->panel.vrr_enabled && req->sync_interval <= 1u))
                             ? AGX_DF_PATH_INDEPENDENT_FLIP
                             : AGX_DF_PATH_DIRECTFLIP;

    slot->render_fence = req->render_fence;
    slot->present_id = pid;
    slot->present_timestamp_ns = req->present_timestamp_ns;
    slot->sync_interval = req->sync_interval;
    slot->allow_tearing = immediate_tear;
    slot->present_path = path;
    slot->target_vsync_seq = sc->stats.vsync_count + (uint64_t)req->sync_interval;

    local_res.path_taken = path;

    /* Immediate tearing flip when GPU render fence is already satisfied */
    if (immediate_tear && fence_ready) {
        uint32_t swap_id = 0u;
        if (!agx_df_commit_slot_to_dcp(sc, slot, true, &swap_id)) {
            return AGX_DF_ERR_DCP_COMMIT_FAILED;
        }

        /* Retire any currently scanning or pending buffers */
        if (sc->scanning_out_idx >= 0 &&
            (uint32_t)sc->scanning_out_idx != req->buffer_index) {
            sc->buffers[sc->scanning_out_idx].state = AGX_DF_BUF_FREE;
        }
        if (sc->scanout_pending_idx >= 0 &&
            (uint32_t)sc->scanout_pending_idx != req->buffer_index) {
            sc->buffers[sc->scanout_pending_idx].state = AGX_DF_BUF_FREE;
            sc->stats.dropped_mailbox_frames++;
            sc->scanout_pending_idx = -1;
        }

        slot->state = AGX_DF_BUF_SCANNING_OUT;
        slot->latched_vsync_seq = sc->stats.vsync_count;
        slot->latched_timestamp_ns = req->present_timestamp_ns;
        sc->scanning_out_idx = (int32_t)req->buffer_index;

        sc->stats.total_presents++;
        sc->stats.independent_flip_presents++;
        sc->stats.tearing_flips++;

        local_res.committed_immediately = true;
        local_res.dcp_swap_id = swap_id;
        if (result != NULL) {
            *result = local_res;
        }
        return AGX_DF_OK;
    }

    /* Can we immediately arm this buffer as the next-VSync SCANOUT_PENDING flip? */
    if (sc->scanout_pending_idx < 0 && sc->queue_len == 0u &&
        fence_ready && req->sync_interval <= 1u) {
        uint32_t swap_id = 0u;
        if (!agx_df_commit_slot_to_dcp(sc, slot, false, &swap_id)) {
            return AGX_DF_ERR_DCP_COMMIT_FAILED;
        }
        slot->state = AGX_DF_BUF_SCANOUT_PENDING;
        sc->scanout_pending_idx = (int32_t)req->buffer_index;

        sc->stats.total_presents++;
        if (path == AGX_DF_PATH_INDEPENDENT_FLIP) {
            sc->stats.independent_flip_presents++;
        } else {
            sc->stats.directflip_presents++;
        }

        local_res.committed_immediately = true;
        local_res.dcp_swap_id = swap_id;
        if (result != NULL) {
            *result = local_res;
        }
        return AGX_DF_OK;
    }

    /* Otherwise enqueue into the FIFO (mailbox drop-oldest if sync_interval==0) */
    if (sc->queue_len >= AGX_DF_MAX_BUFFERS) {
        if (req->sync_interval == 0u) {
            uint32_t dropped_idx = 0u;
            if (agx_df_queue_pop(sc, &dropped_idx)) {
                sc->buffers[dropped_idx].state = AGX_DF_BUF_FREE;
                sc->stats.dropped_mailbox_frames++;
            }
        } else {
            return AGX_DF_ERR_QUEUE_FULL;
        }
    }

    if (!agx_df_queue_push(sc, req->buffer_index)) {
        return AGX_DF_ERR_QUEUE_FULL;
    }
    slot->state = AGX_DF_BUF_QUEUED;

    sc->stats.total_presents++;
    if (path == AGX_DF_PATH_INDEPENDENT_FLIP) {
        sc->stats.independent_flip_presents++;
    } else {
        sc->stats.directflip_presents++;
    }

    if (result != NULL) {
        *result = local_res;
    }
    return AGX_DF_OK;
}

agx_df_status_t agx_df_on_vsync(agx_directflip_swapchain_t *sc,
                                uint64_t vsync_timestamp_ns,
                                uint64_t completed_gpu_fence,
                                uint64_t *out_latched_present_id) {
    if (out_latched_present_id != NULL) {
        *out_latched_present_id = 0ULL;
    }
    if (sc == NULL || !sc->initialized) {
        return AGX_DF_ERR_NOT_INITIALIZED;
    }

    if (sc->stats.vsync_count > 0u &&
        vsync_timestamp_ns >= sc->stats.last_vsync_timestamp_ns) {
        sc->stats.last_vsync_interval_ns =
            vsync_timestamp_ns - sc->stats.last_vsync_timestamp_ns;
    }
    sc->stats.vsync_count++;
    sc->stats.last_vsync_timestamp_ns = vsync_timestamp_ns;

    /* Step 1: Latch any SCANOUT_PENDING buffer and release previous SCANNING_OUT */
    if (sc->scanout_pending_idx >= 0) {
        int32_t prev_scan = sc->scanning_out_idx;
        int32_t latched_idx = sc->scanout_pending_idx;
        agx_df_buffer_slot_t *latched = &sc->buffers[latched_idx];

        latched->state = AGX_DF_BUF_SCANNING_OUT;
        latched->latched_vsync_seq = sc->stats.vsync_count;
        latched->latched_timestamp_ns = vsync_timestamp_ns;
        if (vsync_timestamp_ns >= latched->present_timestamp_ns) {
            sc->stats.last_latch_latency_ns =
                vsync_timestamp_ns - latched->present_timestamp_ns;
        }

        sc->scanning_out_idx = latched_idx;
        sc->scanout_pending_idx = -1;

        if (prev_scan >= 0 && prev_scan != latched_idx) {
            sc->buffers[prev_scan].state = AGX_DF_BUF_FREE;
        }

        if (out_latched_present_id != NULL) {
            *out_latched_present_id = latched->present_id;
        }
    }

    /* Step 2: Arm the next fence-ready queued buffer for the upcoming VSync */
    uint32_t head_idx = 0u;
    if (sc->scanout_pending_idx < 0 && agx_df_queue_peek(sc, &head_idx)) {
        agx_df_buffer_slot_t *next_slot = &sc->buffers[head_idx];
        bool fence_ready = (next_slot->render_fence <= completed_gpu_fence);
        bool vsync_due = (sc->stats.vsync_count + 1ULL >= next_slot->target_vsync_seq);

        if (fence_ready && vsync_due) {
            uint32_t swap_id = 0u;
            if (!agx_df_commit_slot_to_dcp(sc, next_slot, false, &swap_id)) {
                return AGX_DF_ERR_DCP_COMMIT_FAILED;
            }
            (void)agx_df_queue_pop(sc, NULL);
            next_slot->state = AGX_DF_BUF_SCANOUT_PENDING;
            sc->scanout_pending_idx = (int32_t)head_idx;
        }
    }

    return AGX_DF_OK;
}

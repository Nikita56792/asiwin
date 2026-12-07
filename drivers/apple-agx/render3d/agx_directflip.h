/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX WDDM 3.0 DirectFlip / Independent Flip DCP Scanout Swapchain Manager
 *
 * Features:
 *  - Triple-buffered (up to 4-slot) GPU-VA / PA scanout surface queue
 *  - Monotonic VSync timestamping, sync-interval pacing, and GPU fence gating
 *  - Tearing (sync_interval=0) & Apple ProMotion VRR (24-120 Hz) cadence control
 *  - Zero-copy native X2R10G10B10 / X2B10G10R10 DirectFlip scanout
 *  - Automatic fallback to KMDOD NEON `dcp_color_blit` when surface format is
 *    BGRA8 (B8G8R8X8) or hardware DirectFlip constraints are not met
 *
 * Freestanding C11 (zero libc/malloc dependencies).
 */

#ifndef APPLE_AGX_RENDER3D_DIRECTFLIP_H_
#define APPLE_AGX_RENDER3D_DIRECTFLIP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "agx_hw_profile.h"
#include "dcp_color_blit.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_DF_MIN_BUFFERS           2u
#define AGX_DF_TRIPLE_BUFFERS        3u
#define AGX_DF_MAX_BUFFERS           4u
#define AGX_DF_PROMOTION_MIN_HZ      24u
#define AGX_DF_PROMOTION_MAX_HZ      120u
#define AGX_DF_DEFAULT_PA_ALIGN      0x4000ULL  /* 16 KiB UAT page alignment */
#define AGX_DF_DCP_POOL_PA_ALIGN     0x10000ULL /* 64 KiB DCP scanout alignment */
#define AGX_DF_NS_PER_SECOND         1000000000ULL

typedef enum agx_df_status {
    AGX_DF_OK = 0,
    AGX_DF_ERR_INVALID_ARG,
    AGX_DF_ERR_INVALID_BUFFER,
    AGX_DF_ERR_BUFFER_BUSY,
    AGX_DF_ERR_QUEUE_FULL,
    AGX_DF_ERR_NO_FREE_BUFFER,
    AGX_DF_ERR_UNSUPPORTED_REFRESH,
    AGX_DF_ERR_DCP_COMMIT_FAILED,
    AGX_DF_ERR_BLIT_FALLBACK_FAILED,
    AGX_DF_ERR_NOT_INITIALIZED
} agx_df_status_t;

typedef enum agx_df_buf_state {
    AGX_DF_BUF_FREE            = 0u,
    AGX_DF_BUF_RENDERING       = 1u,
    AGX_DF_BUF_QUEUED          = 2u,
    AGX_DF_BUF_SCANOUT_PENDING = 3u,
    AGX_DF_BUF_SCANNING_OUT    = 4u
} agx_df_buf_state_t;

typedef enum agx_df_path {
    AGX_DF_PATH_DIRECTFLIP          = 0u, /* VSync-locked zero-copy DCP flip */
    AGX_DF_PATH_INDEPENDENT_FLIP    = 1u, /* Immediate / VRR independent flip */
    AGX_DF_PATH_KMDOD_BLIT_FALLBACK = 2u  /* BGRA8 -> 10-bit dcp_color_blit */
} agx_df_path_t;

typedef enum agx_df_fallback_reason {
    AGX_DF_FALLBACK_NONE                = 0u,
    AGX_DF_FALLBACK_FORMAT_BGRA8        = 1u,
    AGX_DF_FALLBACK_FORMAT_MISMATCH     = 2u,
    AGX_DF_FALLBACK_DIMENSION_MISMATCH  = 3u,
    AGX_DF_FALLBACK_PA_MISALIGNED       = 4u,
    AGX_DF_FALLBACK_DIRECTFLIP_DISABLED = 5u
} agx_df_fallback_reason_t;

/* Hardware DCP scanout & VRR timing callbacks */
typedef struct agx_dcp_scanout_ops {
    void *ctx;
    bool (*commit_flip)(void *ctx,
                        uint64_t phys_addr,
                        uint64_t gpu_va,
                        uint32_t width,
                        uint32_t height,
                        uint32_t stride_bytes,
                        dcp_pixel_format_t format,
                        bool immediate_tearing,
                        uint64_t vrr_frame_period_ns,
                        uint32_t *out_swap_id);
    bool (*set_vrr_period)(void *ctx,
                           uint32_t target_hz,
                           uint64_t frame_period_ns);
} agx_dcp_scanout_ops_t;

/* Panel display & ProMotion VRR configuration */
typedef struct agx_df_panel_config {
    uint32_t           width;
    uint32_t           height;
    uint32_t           stride_bytes;
    dcp_pixel_format_t native_format;       /* DCP_FMT_X2R10G10B10 or X2B10G10R10 */
    uint32_t           min_refresh_hz;      /* e.g. 24 for ProMotion */
    uint32_t           max_refresh_hz;      /* e.g. 120 for ProMotion */
    uint32_t           initial_refresh_hz;  /* clamped to [min, max] */
    bool               vrr_enabled;
    bool               tearing_supported;
    bool               directflip_enabled;
    uint64_t           required_pa_align;   /* 0 => AGX_DF_DEFAULT_PA_ALIGN */
    dcp_surface_desc_t fallback_panel_dst;  /* Optional 10-bit shadow FB for KMDOD blit */
} agx_df_panel_config_t;

/* Individual swapchain surface descriptor (GPU-VA + PA + optional CPU VA) */
typedef struct agx_df_surface_desc {
    uint64_t           gpu_va;
    uint64_t           phys_addr;
    void              *cpu_ptr;             /* Needed only for KMDOD BGRA8 fallback */
    uint32_t           width;
    uint32_t           height;
    uint32_t           stride_bytes;
    uint64_t           size_bytes;
    dcp_pixel_format_t format;
} agx_df_surface_desc_t;

typedef struct agx_df_buffer_slot {
    uint32_t              index;
    agx_df_surface_desc_t surface;
    agx_df_buf_state_t    state;
    uint64_t              render_fence;
    uint64_t              present_id;
    uint64_t              present_timestamp_ns;
    uint64_t              target_vsync_seq;
    uint64_t              latched_vsync_seq;
    uint64_t              latched_timestamp_ns;
    uint32_t              sync_interval;
    uint32_t              dcp_swap_id;
    bool                  allow_tearing;
    agx_df_path_t         present_path;
} agx_df_buffer_slot_t;

/* Present request from DWM / DXGI flip-model swapchain */
typedef struct agx_df_present_req {
    uint32_t          buffer_index;
    uint64_t          render_fence;         /* WDDM MonitoredFence to wait for */
    uint64_t          completed_gpu_fence;  /* Current completed GPU fence */
    uint64_t          present_timestamp_ns;
    uint32_t          sync_interval;        /* 0 = tearing/immediate, 1..4 = VSync */
    bool              allow_tearing;
    const dcp_rect_t *dirty_rects;          /* Optional dirty rects for BGRA8 fallback */
    uint32_t          dirty_rect_count;
} agx_df_present_req_t;

typedef struct agx_df_present_result {
    uint64_t                 present_id;
    agx_df_path_t            path_taken;
    agx_df_fallback_reason_t fallback_reason;
    bool                     committed_immediately;
    uint32_t                 dcp_swap_id;
    dcp_blit_stats_t         blit_stats;    /* Populated on KMDOD fallback */
} agx_df_present_result_t;

typedef struct agx_df_telemetry {
    uint64_t total_presents;
    uint64_t directflip_presents;
    uint64_t independent_flip_presents;
    uint64_t tearing_flips;
    uint64_t kmdod_blit_fallbacks;
    uint64_t dropped_mailbox_frames;
    uint64_t vsync_count;
    uint64_t last_vsync_timestamp_ns;
    uint64_t last_vsync_interval_ns;
    uint64_t last_latch_latency_ns;
    dcp_blit_stats_t cumulative_blit_stats;
} agx_df_telemetry_t;

typedef struct agx_directflip_swapchain {
    const agx_hw_profile_t *profile;
    agx_df_panel_config_t   panel;
    agx_dcp_scanout_ops_t   dcp_ops;
    agx_df_buffer_slot_t    buffers[AGX_DF_MAX_BUFFERS];
    uint32_t                buffer_count;
    /* FIFO of queued buffer indices awaiting VSync/fence readiness */
    uint32_t                queue[AGX_DF_MAX_BUFFERS];
    uint32_t                queue_head;
    uint32_t                queue_tail;
    uint32_t                queue_len;
    int32_t                 scanning_out_idx;
    int32_t                 scanout_pending_idx;
    uint64_t                next_present_id;
    uint32_t                current_vrr_hz;
    uint64_t                current_frame_period_ns;
    agx_df_telemetry_t      stats;
    bool                    initialized;
} agx_directflip_swapchain_t;

/* ==========================================================================
 * Lifecycle, Buffer Registration & ProMotion VRR Control
 * ========================================================================== */

agx_df_status_t agx_df_swapchain_init(agx_directflip_swapchain_t *sc,
                                      const agx_hw_profile_t *profile,
                                      const agx_df_panel_config_t *panel,
                                      const agx_dcp_scanout_ops_t *dcp_ops,
                                      uint32_t buffer_count);

agx_df_status_t agx_df_register_buffer(agx_directflip_swapchain_t *sc,
                                       uint32_t buffer_index,
                                       const agx_df_surface_desc_t *surface);

agx_df_status_t agx_df_acquire_next_buffer(agx_directflip_swapchain_t *sc,
                                           uint32_t *out_buffer_index);

/*
 * Check whether a surface qualifies for zero-copy DirectFlip scanout or must
 * fall back to KMDOD `dcp_color_blit`.
 */
bool agx_df_can_directflip(const agx_directflip_swapchain_t *sc,
                           const agx_df_surface_desc_t *surface,
                           agx_df_fallback_reason_t *out_reason);

/* ProMotion 24-120 Hz VRR refresh-rate & adaptive cadence helpers */
agx_df_status_t agx_df_set_vrr_target_hz(agx_directflip_swapchain_t *sc,
                                         uint32_t target_hz,
                                         uint32_t *out_applied_hz,
                                         uint64_t *out_period_ns);

agx_df_status_t agx_df_adapt_vrr_from_frametime(agx_directflip_swapchain_t *sc,
                                                uint64_t frame_time_ns,
                                                uint32_t *out_applied_hz);

/* ==========================================================================
 * Present & VSync Latch Processing
 * ========================================================================== */

agx_df_status_t agx_df_present(agx_directflip_swapchain_t *sc,
                               const agx_df_present_req_t *req,
                               agx_df_present_result_t *result);

/*
 * Process a DCP VSync interrupt with monotonic timestamp `vsync_timestamp_ns`
 * and current completed GPU fence. Latches pending flips, retires previous
 * scanout buffer to FREE, and commits the next fence-ready queued buffer.
 */
agx_df_status_t agx_df_on_vsync(agx_directflip_swapchain_t *sc,
                                uint64_t vsync_timestamp_ns,
                                uint64_t completed_gpu_fence,
                                uint64_t *out_latched_present_id);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_RENDER3D_DIRECTFLIP_H_ */

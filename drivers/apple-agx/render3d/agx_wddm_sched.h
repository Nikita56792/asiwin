/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX WDDM 3.1/3.2 Multi-Engine Scheduler, Hardware VSync / ScanLine
 * Pacing, MPO / DirectFlip Evaluator, Power D0/D3 & TDR Recovery Coordinator
 *
 * Freestanding C11 (zero libc/malloc dependencies).
 */

#ifndef APPLE_AGX_RENDER3D_WDDM_SCHED_H_
#define APPLE_AGX_RENDER3D_WDDM_SCHED_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "agx_hw_profile.h"
#include "agx_power_governor.h"
#include "agx_fw_queue.h"
#include "agx_directflip.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_WDDM_NODE_3D         0u /* 3D Graphics (TA + 3D TBDR pipeline) */
#define AGX_WDDM_NODE_COMPUTE    1u /* Async Compute (CDM) */
#define AGX_WDDM_NODE_COPY       2u /* Copy / Blit DMA */
#define AGX_WDDM_NODE_COUNT      3u

#define AGX_WDDM_MAX_MPO_PLANES  4u
#define AGX_WDDM_VBLANK_PCT      4u /* ~4% vertical blanking interval */

/* Multi-Target Display Topology (Target 0 = Internal eDP/DCP disp0;
 * Targets 1..3 = External DP/HDMI outputs dcpext0..2) */
#ifndef AGX_MAX_TARGETS
#define AGX_MAX_TARGETS          4u
#endif
#define AGX_TARGET_INTERNAL_EDP  0u
#define AGX_TARGET_EXTERNAL_DP   1u /* Backward-compat alias for External Target 0 (dcpext0) */
#define AGX_TARGET_EXTERNAL_0    1u /* dcpext0 (USB-C DP Alt-Mode / HDMI) */
#define AGX_TARGET_EXTERNAL_1    2u /* dcpext1 (USB-C DP Alt-Mode / HDMI) */
#define AGX_TARGET_EXTERNAL_2    3u /* dcpext2 (USB-C DP Alt-Mode / HDMI) */
#define AGX_EXT_TARGET_COUNT     (AGX_MAX_TARGETS - 1u)
#define AGX_EXT_DP_MAX_WIDTH     3840u
#define AGX_EXT_DP_MAX_HEIGHT    2160u
#define AGX_EXT_DP_MAX_HZ        120u
#define AGX_EXT_DP_MIN_HZ        24u
#define AGX_EXT_DP_DEFAULT_HZ    60u

/* Display Brightness DDI (DXGK_BRIGHTNESS_INTERFACE v1/v2/v3) constants */
#define AGX_BRIGHTNESS_MIN_LEVEL      0u
#define AGX_BRIGHTNESS_MAX_LEVEL      100u
#define AGX_BRIGHTNESS_DEFAULT_AC     80u
#define AGX_BRIGHTNESS_DEFAULT_DC     60u
#define AGX_BRIGHTNESS_LEVEL_COUNT    103u /* [0]=AC, [1]=DC, [2..102]=0..100% */
#define AGX_BRIGHTNESS_PWM_MAX        0xFFFFu
#define AGX_BRIGHTNESS_MIN_MILLINITS  2000u   /*   2.0 nits */
#define AGX_BRIGHTNESS_MAX_MILLINITS  500000u /* 500.0 nits */
#define AGX_BRIGHTNESS_OPT_MILLINITS  300000u /* 300.0 nits optimal / preferred max */
#define AGX_BRIGHTNESS_STEP_MILLINITS 1000u   /*   1.0 nit step ((500000-2000)%1000 == 0) */

/* Minimum relative KTIMER interval (1 ms in 100-ns ticks) to prevent DPC storm */
#define AGX_WDDM_MIN_VSYNC_DUE_100NS  10000ULL

/* Mirrors WDK DXGK_ENGINE_TYPE values */
typedef enum agx_wddm_engine_type {
    AGX_WDDM_ENGINE_OTHER   = 0u,
    AGX_WDDM_ENGINE_3D      = 1u,
    AGX_WDDM_ENGINE_COPY    = 3u,
    AGX_WDDM_ENGINE_COMPUTE = 5u
} agx_wddm_engine_type_t;

typedef struct agx_wddm_node_meta {
    uint32_t               node_ordinal;
    agx_wddm_engine_type_t engine_type;
    agx_fw_channel_t       primary_channel;
    const char            *friendly_name;
    bool                   supports_preemption;
    bool                   supports_per_engine_tdr;
} agx_wddm_node_meta_t;

typedef struct agx_wddm_mpo_plane {
    bool               enabled;
    uint32_t           src_width;
    uint32_t           src_height;
    uint32_t           dst_width;
    uint32_t           dst_height;
    dcp_pixel_format_t format;
    uint64_t           phys_addr;
    uint64_t           size_bytes;
    bool               alpha_blend;
} agx_wddm_mpo_plane_t;

typedef struct agx_wddm_vsync_state {
    bool     enabled;
    uint32_t active_width;
    uint32_t active_height;
    uint32_t total_lines;     /* active_height + vblank_lines */
    uint32_t refresh_hz;      /* 60 or 120 (ProMotion) */
    uint64_t period_ns;
    uint64_t epoch_ns;
    uint64_t last_vsync_ns;
    uint64_t vsync_seq;
    uint64_t interrupts_delivered;
} agx_wddm_vsync_state_t;

typedef struct agx_dcp_backlight_ops {
    void *ctx;
    bool (*set_backlight_pwm)(void *ctx, uint8_t level_pct, uint16_t pwm_duty);
} agx_dcp_backlight_ops_t;

typedef struct agx_wddm_brightness_state {
    uint8_t  current_level;      /* 0..100% */
    uint8_t  ac_default_level;   /* Default on AC power */
    uint8_t  dc_default_level;   /* Default on DC battery power */
    uint16_t current_pwm_duty;   /* Perceptual gamma-mapped 16-bit DCP PWM duty */
    uint32_t set_count;
    bool     initialized;
} agx_wddm_brightness_state_t;

typedef enum agx_wddm_target_kind {
    AGX_TARGET_KIND_INTERNAL_EDP  = 0u, /* Built-in Apple DCP Retina / ProMotion panel */
    AGX_TARGET_KIND_EXTERNAL_DP   = 1u, /* External USB-C DisplayPort Alt-Mode (DCPext/ATC-PHY) */
    AGX_TARGET_KIND_EXTERNAL_HDMI = 2u  /* External HDMI 2.0/2.1 via DCPext */
} agx_wddm_target_kind_t;

typedef struct agx_wddm_display_target {
    uint32_t               target_id;
    agx_wddm_target_kind_t kind;
    bool                   hw_pipe_available; /* True if SoC has a disp/dcp pipe for this target */
    bool                   connected;
    bool                   active;
    bool                   hotplug_capable;
    bool                   vrr_supported;
    bool                   hdr_supported;
    bool                   hdr_active;
    uint8_t                bpc;               /* Active bits per channel (8 or 10) */
    uint32_t               width;
    uint32_t               height;
    uint32_t               refresh_hz;
    uint32_t               min_refresh_hz;
    uint32_t               max_width;
    uint32_t               max_height;
    uint32_t               max_refresh_hz;
    uint64_t               hotplug_epoch;
    uint32_t               connect_count;
    uint32_t               disconnect_count;
    agx_ext_dp_hpd_state_t hpd;
    agx_dcp_audio_state_t  audio;
} agx_wddm_display_target_t;

typedef struct agx_wddm_adapter_ctrl {
    const agx_hw_profile_t     *profile;
    agx_power_governor_t       *power_gov;
    agx_fw_queue_mgr_t         *fw_queue;
    agx_directflip_swapchain_t *swapchain;
    agx_wddm_vsync_state_t      vsync;
    agx_wddm_brightness_state_t brightness;
    agx_wddm_display_target_t   targets[AGX_MAX_TARGETS];
    agx_dcp_audio_hooks_t       audio_hooks;
    uint32_t                    active_target_count;
    bool                        in_d0;
    bool                        source_visible;
    bool                        tdr_reset_in_progress;
    bool                        vsync_was_enabled_before_d3;
    uint32_t                    tdr_restarts_completed;
    uint32_t                    d3_suspend_count;
    uint32_t                    d0_resume_count;
    bool                        initialized;
} agx_wddm_adapter_ctrl_t;

/* Lifecycle */
bool agx_wddm_ctrl_init(agx_wddm_adapter_ctrl_t *ctrl,
                        const agx_hw_profile_t *profile,
                        agx_power_governor_t *power_gov,
                        agx_fw_queue_mgr_t *fw_queue,
                        agx_directflip_swapchain_t *swapchain,
                        uint32_t width,
                        uint32_t height,
                        uint32_t refresh_hz,
                        uint64_t start_ns);

/* Multi-Engine Node Topology (3D + Compute + Copy/Blit) */
uint32_t agx_wddm_get_node_count(void);
bool agx_wddm_get_node_metadata(uint32_t node_ordinal,
                                agx_wddm_node_meta_t *out_meta);
agx_fw_channel_t agx_wddm_node_to_fw_channel(uint32_t node_ordinal);

/* Hardware VSync Control & ScanLine Estimation */
bool agx_wddm_control_interrupt(agx_wddm_adapter_ctrl_t *ctrl,
                                bool enable_vsync,
                                uint64_t now_ns);

bool agx_wddm_set_refresh_hz(agx_wddm_adapter_ctrl_t *ctrl,
                             uint32_t refresh_hz,
                             uint64_t now_ns);

bool agx_wddm_get_scanline(const agx_wddm_adapter_ctrl_t *ctrl,
                           uint64_t now_ns,
                           bool *out_in_vblank,
                           uint32_t *out_scanline);

bool agx_wddm_process_vsync_irq(agx_wddm_adapter_ctrl_t *ctrl,
                                uint64_t now_ns,
                                uint64_t completed_gpu_fence,
                                uint64_t *out_latched_present_id);

/*
 * Drift-compensated relative due time (in 100-ns NT kernel timer ticks) to
 * the next phase-locked 60 Hz (16.667 ms) or 120 Hz (8.333 ms) VSync edge.
 */
uint64_t agx_wddm_compute_next_vsync_due_100ns(
    const agx_wddm_adapter_ctrl_t *ctrl,
    uint64_t now_ns);

/* Display Brightness DDI (DXGK_BRIGHTNESS_INTERFACE v1/v2/v3) & DCP Backlight PWM */
uint16_t agx_wddm_brightness_to_pwm(uint8_t level_pct);
uint8_t  agx_wddm_millinits_to_brightness_pct(uint32_t millinits);
uint32_t agx_wddm_brightness_pct_to_millinits(uint8_t level_pct);

bool agx_wddm_get_possible_brightness(const agx_wddm_adapter_ctrl_t *ctrl,
                                      uint8_t *out_levels,
                                      uint32_t buffer_size,
                                      uint8_t *out_level_count);

bool agx_wddm_set_brightness(agx_wddm_adapter_ctrl_t *ctrl,
                             uint8_t level_pct,
                             const agx_dcp_backlight_ops_t *hw_ops);

bool agx_wddm_get_brightness(const agx_wddm_adapter_ctrl_t *ctrl,
                             uint8_t *out_level_pct);

/* Multi-Plane Overlay (MPO) / DirectFlip Support Evaluation */
bool agx_wddm_check_mpo(const agx_wddm_adapter_ctrl_t *ctrl,
                        const agx_wddm_mpo_plane_t *planes,
                        uint32_t plane_count,
                        bool *out_supported);

/* WDDM TDR: DxgkDdiResetFromTimeout & DxgkDdiRestartFromTimeout */
agx_fw_status_t agx_wddm_reset_from_timeout(agx_wddm_adapter_ctrl_t *ctrl,
                                            uint64_t now_ms,
                                            bool reset_all_contexts,
                                            agx_fw_completion_record_t *out_aborted,
                                            uint32_t max_aborted,
                                            uint32_t *out_aborted_count);

bool agx_wddm_restart_from_timeout(agx_wddm_adapter_ctrl_t *ctrl,
                                   uint64_t now_ms,
                                   uint64_t now_ns);

/* Clean D0 / D3 Power State Transitions (prevents sleep/wake black-screen/BSOD) */
bool agx_wddm_set_power_state(agx_wddm_adapter_ctrl_t *ctrl,
                              bool enter_d0,
                              uint64_t now_ms,
                              uint64_t now_ns);

/* Multi-Display (Target 0 disp0 + Targets 1..3 dcpext0..2) HPD, Mode, ProMotion/HDR & Audio */
bool agx_wddm_notify_target_hotplug(agx_wddm_adapter_ctrl_t *ctrl,
                                    uint32_t target_id,
                                    bool connected,
                                    agx_wddm_target_kind_t kind,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t refresh_hz,
                                    bool vrr_supported,
                                    bool hdr_supported);

bool agx_wddm_notify_external_display_hotplug(agx_wddm_adapter_ctrl_t *ctrl,
                                              bool connected,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t refresh_hz);

bool agx_wddm_set_target_mode(agx_wddm_adapter_ctrl_t *ctrl,
                              uint32_t target_id,
                              uint32_t width,
                              uint32_t height,
                              uint32_t refresh_hz,
                              bool enable_hdr);

bool agx_wddm_validate_vidpn_path(const agx_wddm_adapter_ctrl_t *ctrl,
                                  uint32_t source_id,
                                  uint32_t target_id);

uint32_t agx_wddm_get_connected_target_count(const agx_wddm_adapter_ctrl_t *ctrl);

bool agx_wddm_get_target_scanline(const agx_wddm_adapter_ctrl_t *ctrl,
                                  uint32_t target_id,
                                  uint64_t now_ns,
                                  bool *out_in_vblank,
                                  uint32_t *out_scanline);

bool agx_wddm_register_audio_hooks(agx_wddm_adapter_ctrl_t *ctrl,
                                   const agx_dcp_audio_hooks_t *hooks);

bool agx_wddm_update_target_audio_infoframe(agx_wddm_adapter_ctrl_t *ctrl,
                                            uint32_t target_id,
                                            uint32_t sample_rate_hz,
                                            uint8_t channels,
                                            uint8_t bits_per_sample,
                                            uint8_t channel_alloc);

bool agx_wddm_get_target_state(const agx_wddm_adapter_ctrl_t *ctrl,
                               uint32_t target_id,
                               agx_wddm_display_target_t *out_target);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_RENDER3D_WDDM_SCHED_H_ */

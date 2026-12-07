/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX WDDM 3.1/3.2 D3D12 / DXGI User-Mode Driver (UMD) Foundation
 *
 * Freestanding C11 core implementing the WDDM 3.1/3.2 D3D12 UMD object model:
 *   - agx_umd_adapter_t   (D3D12 FL 12_1 / SM 6.5-6.6 / UMA / ProMotion caps)
 *   - agx_umd_device_t    (UAT ASID context, 2 MiB/64 KiB/16 KiB VA allocator,
 *                          PSO cache, pre-compiled DWM shader library)
 *   - agx_umd_resource_t  (Buffer/Texture2D backed by zero-copy UAT mappings)
 *   - agx_umd_pso_t       (Graphics & Compute PSOs with 128-bit cache keys)
 *   - agx_umd_cmd_list_t  (Direct/Compute/Copy command recording & translation
 *                          into TA/3D/Compute/Blit firmware command packets)
 *   - agx_umd_swapchain_t (DXGI flip-model triple-buffered DirectFlip / VRR)
 *
 * Freestanding C11 (zero libc/malloc dependencies).
 */

#ifndef APPLE_AGX_UMD_D3D12_H_
#define APPLE_AGX_UMD_D3D12_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "agx_hw_profile.h"
#include "agx_power_governor.h"
#include "agx_uat_packer.h"
#include "dcp_color_blit.h"
#include "agx_fw_queue.h"
#include "agx_directflip.h"
#include "agx_shader_abi.h"
#include "agx_wddm_sched.h"
#include "agx_dwm_shaders.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_UMD_WDDM_MAJOR            3u
#define AGX_UMD_MAX_CACHED_PSOS       32u
#define AGX_UMD_MAX_CMDS_PER_LIST     64u
#define AGX_UMD_MAX_ROOT_CONST_DWORDS 16u
#define AGX_UMD_MAX_BATCH_WORK_ITEMS  64u
#define AGX_UMD_PUSH_BUF_BYTES        256u
#define AGX_UMD_CMD_VA_BASE           0x200000000ULL
#define AGX_UMD_CMD_VA_STRIDE         0x400ULL

typedef enum agx_umd_status {
    AGX_UMD_OK = 0,
    AGX_UMD_ERR_INVALID_ARG,
    AGX_UMD_ERR_NOT_INITIALIZED,
    AGX_UMD_ERR_OUT_OF_MEMORY,
    AGX_UMD_ERR_UAT_MAP_FAILED,
    AGX_UMD_ERR_SHADER_INVALID,
    AGX_UMD_ERR_CMD_LIST_STATE,
    AGX_UMD_ERR_CMD_LIST_FULL,
    AGX_UMD_ERR_UNSUPPORTED_OP,
    AGX_UMD_ERR_SUBMIT_FAILED,
    AGX_UMD_ERR_SWAPCHAIN_FAILED
} agx_umd_status_t;

typedef enum agx_umd_resource_kind {
    AGX_UMD_RES_BUFFER = 0u,
    AGX_UMD_RES_TEX2D  = 1u
} agx_umd_resource_kind_t;

typedef enum agx_umd_heap_type {
    AGX_UMD_HEAP_DEFAULT  = 0u,
    AGX_UMD_HEAP_UPLOAD   = 1u,
    AGX_UMD_HEAP_READBACK = 2u
} agx_umd_heap_type_t;

typedef enum agx_umd_resource_state {
    AGX_UMD_STATE_COMMON                = 0u,
    AGX_UMD_STATE_RENDER_TARGET         = 1u,
    AGX_UMD_STATE_PIXEL_SHADER_RESOURCE = 2u,
    AGX_UMD_STATE_UNORDERED_ACCESS      = 3u,
    AGX_UMD_STATE_COPY_SOURCE           = 4u,
    AGX_UMD_STATE_COPY_DEST             = 5u,
    AGX_UMD_STATE_PRESENT               = 6u
} agx_umd_resource_state_t;

typedef enum agx_umd_cmd_list_type {
    AGX_UMD_CMD_LIST_DIRECT  = 0u, /* Graphics (TA+3D) + Compute + Copy */
    AGX_UMD_CMD_LIST_COMPUTE = 1u, /* Async Compute (CDM) + Copy */
    AGX_UMD_CMD_LIST_COPY    = 2u  /* Async Copy / Blit DMA */
} agx_umd_cmd_list_type_t;

typedef enum agx_umd_cmd_list_state {
    AGX_UMD_CMDL_UNINITIALIZED = 0u,
    AGX_UMD_CMDL_RECORDING     = 1u,
    AGX_UMD_CMDL_CLOSED        = 2u
} agx_umd_cmd_list_state_t;

typedef enum agx_umd_cmd_op_kind {
    AGX_UMD_OP_NOP = 0u,
    AGX_UMD_OP_SET_PSO,
    AGX_UMD_OP_SET_ROOT_CONSTANTS,
    AGX_UMD_OP_SET_DESCRIPTOR_HEAPS,
    AGX_UMD_OP_RESOURCE_BARRIER,
    AGX_UMD_OP_BEGIN_RENDER_PASS,
    AGX_UMD_OP_END_RENDER_PASS,
    AGX_UMD_OP_DRAW_INSTANCED,
    AGX_UMD_OP_DISPATCH,
    AGX_UMD_OP_COPY_TEXTURE_REGION
} agx_umd_cmd_op_kind_t;

/* ==========================================================================
 * Core UMD Types: Adapter, Resource, PSO, Command List, Device, SwapChain
 * ========================================================================== */

typedef struct agx_umd_adapter {
    const agx_hw_profile_t *profile;
    agx_shader_caps_t       shader_caps;
    uint32_t                wddm_major;
    uint32_t                wddm_minor;
    uint32_t                d3d12_feature_level;
    uint32_t                max_refresh_hz;
    bool                    uma;
    bool                    cache_coherent_uma;
    bool                    supports_64kb_pages;
    bool                    supports_2mb_large_pages;
    bool                    supports_directflip;
    bool                    initialized;
} agx_umd_adapter_t;

typedef struct agx_umd_resource_desc {
    agx_umd_resource_kind_t kind;
    agx_umd_heap_type_t     heap_type;
    uint32_t                dxgi_format;
    dcp_pixel_format_t      dcp_format;
    uint32_t                width;
    uint32_t                height;
    uint32_t                mip_levels;
    uint32_t                stride_bytes;
    uint64_t                size_bytes;
    bool                    allow_render_target;
    bool                    allow_uav;
} agx_umd_resource_desc_t;

typedef struct agx_umd_resource {
    agx_umd_resource_desc_t  desc;
    uint64_t                 phys_addr;
    uint64_t                 gpu_va;
    void                    *cpu_ptr;
    uint32_t                 uat_start_group;
    uint32_t                 uat_page_count;
    uint32_t                 uat_2mb_blocks;
    uint32_t                 uat_64k_batches;
    agx_umd_resource_state_t state;
    bool                     mapped;
} agx_umd_resource_t;

typedef struct agx_umd_pso {
    agx_dwm_compiled_pipeline_t pipeline;
    bool                        is_compute;
    bool                        cache_hit;
    bool                        valid;
} agx_umd_pso_t;

typedef struct agx_umd_cmd_op {
    agx_umd_cmd_op_kind_t kind;
    union {
        struct {
            const agx_umd_pso_t *pso;
        } set_pso;
        struct {
            uint32_t root_param_index;
            uint32_t dword_count;
            uint32_t values[AGX_UMD_MAX_ROOT_CONST_DWORDS];
        } root_consts;
        struct {
            agx_bindless_heap_binding_t binding;
        } desc_heaps;
        struct {
            agx_umd_resource_t      *resource;
            agx_umd_resource_state_t before_state;
            agx_umd_resource_state_t after_state;
        } barrier;
        struct {
            agx_umd_resource_t *rtv;
            uint32_t            width;
            uint32_t            height;
            float               clear_rgba[4];
            bool                clear_enabled;
        } render_pass;
        struct {
            uint32_t vertex_count;
            uint32_t instance_count;
            uint32_t start_vertex;
            uint32_t start_instance;
        } draw;
        struct {
            uint32_t groups_x;
            uint32_t groups_y;
            uint32_t groups_z;
        } dispatch;
        struct {
            const agx_umd_resource_t *src;
            agx_umd_resource_t       *dst;
            dcp_rect_t                region;
        } copy;
    } u;
} agx_umd_cmd_op_t;

typedef struct agx_umd_cmd_list {
    agx_umd_cmd_list_type_t  type;
    agx_umd_cmd_list_state_t state;
    const agx_umd_pso_t     *bound_pso;
    bool                     in_render_pass;
    uint32_t                 op_count;
    uint32_t                 draw_count;
    uint32_t                 dispatch_count;
    uint32_t                 copy_count;
    uint32_t                 barrier_count;
    agx_umd_cmd_op_t         ops[AGX_UMD_MAX_CMDS_PER_LIST];
} agx_umd_cmd_list_t;

typedef struct agx_umd_pso_cache_entry {
    bool                occupied;
    agx_pso_cache_key_t key;
    agx_dwm_preset_id_t preset_id;
} agx_umd_pso_cache_entry_t;

typedef struct agx_umd_device_telemetry {
    uint64_t total_cmd_lists_executed;
    uint64_t total_ta_packets;
    uint64_t total_3d_packets;
    uint64_t total_compute_packets;
    uint64_t total_blit_packets;
    uint64_t total_doorbells_rung;
    uint64_t total_tvb_blocks_reserved;
    uint64_t total_uniform_packs;
    uint64_t pso_cache_hits;
    uint64_t pso_cache_misses;
} agx_umd_device_telemetry_t;

typedef struct agx_umd_device {
    const agx_umd_adapter_t   *adapter;
    agx_uat_context_mgr_t     *uat_ctx_mgr;
    agx_uat_leaf_table_t      *uat_leaf;
    agx_fw_queue_mgr_t        *fw_queue;
    agx_power_governor_t      *power_gov;
    agx_wddm_adapter_ctrl_t   *wddm_ctrl;
    uint32_t                   uat_context_id;
    uint64_t                   owner_pid;
    uint32_t                   next_uat_group;
    uint64_t                   next_fence_value;
    uint64_t                   next_cmd_va;
    agx_dwm_shader_library_t   dwm_shaders;
    agx_umd_pso_cache_entry_t  pso_cache[AGX_UMD_MAX_CACHED_PSOS];
    agx_umd_device_telemetry_t stats;
    bool                       initialized;
} agx_umd_device_t;

typedef struct agx_umd_exec_result {
    uint32_t packets_submitted;
    uint32_t ta_packets;
    uint32_t frag3d_packets;
    uint32_t compute_packets;
    uint32_t blit_packets;
    uint32_t doorbells_rung;
    uint32_t tvb_blocks_reserved;
    uint32_t usc_uniform_words_emitted;
    uint64_t last_signaled_fence;
    uint32_t applied_pstate;
} agx_umd_exec_result_t;

typedef struct agx_umd_swapchain {
    agx_umd_device_t           *device;
    agx_directflip_swapchain_t  df;
    agx_umd_resource_t          backbuffers[AGX_DF_MAX_BUFFERS];
    uint32_t                    buffer_count;
    uint32_t                    current_backbuffer_idx;
    bool                        has_acquired_backbuffer;
    bool                        initialized;
} agx_umd_swapchain_t;

/* ==========================================================================
 * Adapter & Device Lifecycle
 * ========================================================================== */

agx_umd_status_t agx_umd_adapter_init(agx_umd_adapter_t *adapter,
                                      const agx_hw_profile_t *profile);

agx_umd_status_t agx_umd_device_create(agx_umd_device_t *device,
                                       const agx_umd_adapter_t *adapter,
                                       agx_uat_context_mgr_t *uat_ctx_mgr,
                                       agx_uat_leaf_table_t *uat_leaf,
                                       agx_fw_queue_mgr_t *fw_queue,
                                       agx_power_governor_t *power_gov,
                                       agx_wddm_adapter_ctrl_t *wddm_ctrl,
                                       uint64_t owner_pid,
                                       dcp_pixel_format_t panel_format);

void agx_umd_device_destroy(agx_umd_device_t *device);

/* ==========================================================================
 * Resources (UAT 2 MiB / 64 KiB / 16 KiB Zero-Copy Mapped) & PSOs
 * ========================================================================== */

agx_umd_status_t agx_umd_resource_create(agx_umd_device_t *device,
                                         const agx_umd_resource_desc_t *desc,
                                         uint64_t backing_phys_addr,
                                         void *backing_cpu_ptr,
                                         agx_umd_resource_t *out_res);

agx_umd_status_t agx_umd_pso_create_dwm_preset(
    agx_umd_device_t *device,
    agx_dwm_preset_id_t preset_id,
    const agx_dwm_compile_options_t *options,
    agx_umd_pso_t *out_pso);

/* ==========================================================================
 * Command List Recording & Execution (D3D12 -> AGX Firmware Queues)
 * ========================================================================== */

agx_umd_status_t agx_umd_cmd_list_init(agx_umd_cmd_list_t *list,
                                       agx_umd_cmd_list_type_t type);

agx_umd_status_t agx_umd_cmd_reset(agx_umd_cmd_list_t *list);
agx_umd_status_t agx_umd_cmd_close(agx_umd_cmd_list_t *list);

agx_umd_status_t agx_umd_cmd_set_pso(agx_umd_cmd_list_t *list,
                                     const agx_umd_pso_t *pso);

agx_umd_status_t agx_umd_cmd_set_root_constants(agx_umd_cmd_list_t *list,
                                                uint32_t root_param_index,
                                                const uint32_t *dwords,
                                                uint32_t dword_count);

agx_umd_status_t agx_umd_cmd_set_descriptor_heaps(
    agx_umd_cmd_list_t *list,
    const agx_bindless_heap_binding_t *binding);

agx_umd_status_t agx_umd_cmd_resource_barrier(agx_umd_cmd_list_t *list,
                                              agx_umd_resource_t *resource,
                                              agx_umd_resource_state_t after_state);

agx_umd_status_t agx_umd_cmd_begin_render_pass(agx_umd_cmd_list_t *list,
                                               agx_umd_resource_t *rtv,
                                               bool clear_enabled,
                                               const float clear_rgba[4]);

agx_umd_status_t agx_umd_cmd_end_render_pass(agx_umd_cmd_list_t *list);

agx_umd_status_t agx_umd_cmd_draw_instanced(agx_umd_cmd_list_t *list,
                                            uint32_t vertex_count,
                                            uint32_t instance_count,
                                            uint32_t start_vertex,
                                            uint32_t start_instance);

agx_umd_status_t agx_umd_cmd_dispatch(agx_umd_cmd_list_t *list,
                                      uint32_t groups_x,
                                      uint32_t groups_y,
                                      uint32_t groups_z);

agx_umd_status_t agx_umd_cmd_copy_texture_region(agx_umd_cmd_list_t *list,
                                                 const agx_umd_resource_t *src,
                                                 agx_umd_resource_t *dst,
                                                 const dcp_rect_t *region);

/* High-level DWM acceleration recorders */
agx_umd_status_t agx_umd_cmd_dwm_composite_quad(
    agx_umd_cmd_list_t *list,
    const agx_umd_pso_t *quad_pso,
    agx_umd_resource_t *dst_rtv,
    const agx_dwm_quad_constants_t *consts,
    bool clear_rtv);

agx_umd_status_t agx_umd_cmd_dwm_acrylic_blur(
    agx_umd_cmd_list_t *list,
    const agx_umd_pso_t *blur_h_pso,
    const agx_umd_pso_t *blur_v_pso,
    agx_umd_resource_t *intermediate_rt,
    agx_umd_resource_t *dst_rtv,
    const agx_dwm_acrylic_constants_t *pass_h_consts,
    const agx_dwm_acrylic_constants_t *pass_v_consts);

agx_umd_status_t agx_umd_cmd_dwm_video_convert(
    agx_umd_cmd_list_t *list,
    const agx_umd_pso_t *yuv_pso,
    agx_umd_resource_t *dst_rtv,
    const agx_dwm_yuv_constants_t *yuv_consts);

agx_umd_status_t agx_umd_execute_command_lists(agx_umd_device_t *device,
                                               const agx_umd_cmd_list_t *const *lists,
                                               uint32_t list_count,
                                               uint64_t now_ms,
                                               agx_umd_exec_result_t *out_result);

/* ==========================================================================
 * DXGI Flip-Model SwapChain (Zero-Copy DirectFlip & ProMotion VRR)
 * ========================================================================== */

agx_umd_status_t agx_umd_swapchain_create(agx_umd_swapchain_t *sc,
                                          agx_umd_device_t *device,
                                          const agx_df_panel_config_t *panel_cfg,
                                          const agx_dcp_scanout_ops_t *dcp_ops,
                                          uint32_t buffer_count,
                                          const uint64_t *buffer_phys_addrs,
                                          void *const *buffer_cpu_ptrs);

agx_umd_status_t agx_umd_swapchain_acquire_backbuffer(
    agx_umd_swapchain_t *sc,
    agx_umd_resource_t **out_backbuffer,
    uint32_t *out_index);

agx_umd_status_t agx_umd_swapchain_present(agx_umd_swapchain_t *sc,
                                           uint32_t sync_interval,
                                           bool allow_tearing,
                                           uint64_t render_fence,
                                           uint64_t now_ns,
                                           agx_df_present_result_t *out_result);

agx_umd_status_t agx_umd_swapchain_on_vsync(agx_umd_swapchain_t *sc,
                                            uint64_t vsync_ns,
                                            uint64_t *out_latched_present_id);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_UMD_D3D12_H_ */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX WDDM 3.1/3.2 D3D12 / DXGI User-Mode Driver (UMD) Implementation
 *
 * Translates D3D12 resources, PSOs, command lists, and DXGI swapchains into:
 *   - core/agx_uat_packer.c 2 MiB / 64 KiB / 16 KiB zero-copy UAT mappings
 *   - render3d/agx_fw_queue.c TA / 3D / Compute / Blit batched work packets
 *     with proactive TVB auto-scaling and coalesced ASC doorbells
 *   - core/agx_power_governor.c P-max turbo clock boost
 *   - render3d/agx_directflip.c zero-copy DirectFlip & ProMotion 24-120 Hz VRR
 *
 * Freestanding C11 (zero libc/malloc dependencies).
 */

#include "agx_d3d12_umd.h"

static void agx_umd_zero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void agx_umd_copy_bytes(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static uint32_t agx_umd_align_up_u32(uint32_t val, uint32_t align) {
    return (val + (align - 1u)) & ~(align - 1u);
}

static uint64_t agx_umd_align_up_u64(uint64_t val, uint64_t align) {
    return (val + (align - 1ULL)) & ~(align - 1ULL);
}

/* ==========================================================================
 * Adapter & Device Lifecycle
 * ========================================================================== */

agx_umd_status_t agx_umd_adapter_init(agx_umd_adapter_t *adapter,
                                      const agx_hw_profile_t *profile) {
    if (adapter == NULL || profile == NULL || !agx_hw_profile_validate(profile)) {
        return AGX_UMD_ERR_INVALID_ARG;
    }

    agx_umd_zero(adapter, sizeof(*adapter));
    if (!agx_shader_query_caps(profile, &adapter->shader_caps)) {
        return AGX_UMD_ERR_INVALID_ARG;
    }

    adapter->profile                  = profile;
    adapter->wddm_major               = AGX_UMD_WDDM_MAJOR;
    adapter->wddm_minor               = (profile->generation >= AGX_GEN_G16) ? 2u : 1u;
    adapter->d3d12_feature_level      = adapter->shader_caps.d3d12_feature_level;
    adapter->max_refresh_hz           = agx_hw_profile_has_cap(profile, AGX_CAP_PROMOTION_120HZ)
                                            ? AGX_DF_PROMOTION_MAX_HZ
                                            : 60u;
    adapter->uma                      = true;
    adapter->cache_coherent_uma       = agx_hw_profile_has_cap(profile, AGX_CAP_COHERENT_UNIFIED_MEM);
    adapter->supports_64kb_pages      = agx_hw_profile_has_cap(profile, AGX_CAP_SUPPORTS_64KB_PAGES);
    adapter->supports_2mb_large_pages = agx_hw_profile_has_cap(profile, AGX_CAP_UAT_LARGE_PAGES);
    adapter->supports_directflip      = true;
    adapter->initialized              = true;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_device_create(agx_umd_device_t *device,
                                       const agx_umd_adapter_t *adapter,
                                       agx_uat_context_mgr_t *uat_ctx_mgr,
                                       agx_uat_leaf_table_t *uat_leaf,
                                       agx_fw_queue_mgr_t *fw_queue,
                                       agx_power_governor_t *power_gov,
                                       agx_wddm_adapter_ctrl_t *wddm_ctrl,
                                       uint64_t owner_pid,
                                       dcp_pixel_format_t panel_format) {
    if (device == NULL || adapter == NULL || !adapter->initialized ||
        uat_ctx_mgr == NULL || uat_leaf == NULL || fw_queue == NULL ||
        !fw_queue->initialized) {
        return AGX_UMD_ERR_INVALID_ARG;
    }

    agx_umd_zero(device, sizeof(*device));
    device->adapter     = adapter;
    device->uat_ctx_mgr = uat_ctx_mgr;
    device->uat_leaf    = uat_leaf;
    device->fw_queue    = fw_queue;
    device->power_gov   = power_gov;
    device->wddm_ctrl   = wddm_ctrl;
    device->owner_pid   = owner_pid;

    /* Allocate an isolated user UAT ASID (1..62) for this D3D12 device */
    uint32_t ctx_id = 0u;
    const uint64_t ttbr0_pa = (uat_leaf->native_table_pa != 0ULL)
                                  ? uat_leaf->native_table_pa
                                  : 0x100004000ULL;
    const uint64_t ttbr1_pa = ttbr0_pa + AGX_UAT_PAGE_SIZE;
    agx_uat_status_t uat_st = agx_uat_ctx_alloc(uat_ctx_mgr, owner_pid,
                                                ttbr0_pa, ttbr1_pa, &ctx_id);
    if (uat_st != AGX_UAT_OK) {
        return AGX_UMD_ERR_OUT_OF_MEMORY;
    }
    device->uat_context_id = ctx_id;

    /* Bind UAT leaf table to this allocated ASID if not yet aligned */
    if (uat_leaf->profile == NULL) {
        uat_st = agx_uat_leaf_init(uat_leaf, adapter->profile, ctx_id,
                                   0x100000000ULL, ttbr0_pa);
        if (uat_st != AGX_UAT_OK) {
            (void)agx_uat_ctx_release(uat_ctx_mgr, ctx_id);
            return AGX_UMD_ERR_UAT_MAP_FAILED;
        }
    } else {
        uat_leaf->context_id = ctx_id;
    }

    /* Pre-compile all DWM shader presets so frame 1 animations have zero hitch */
    agx_shader_abi_status_t sh_st =
        agx_dwm_shader_library_init(&device->dwm_shaders, adapter->profile, panel_format);
    if (sh_st != AGX_SABI_OK) {
        (void)agx_uat_ctx_release(uat_ctx_mgr, ctx_id);
        return AGX_UMD_ERR_SHADER_INVALID;
    }

    device->next_fence_value = fw_queue->last_submitted_wddm_fence + 1ULL;
    device->next_cmd_va      = AGX_UMD_CMD_VA_BASE;
    device->initialized      = true;
    return AGX_UMD_OK;
}

void agx_umd_device_destroy(agx_umd_device_t *device) {
    if (device == NULL || !device->initialized) {
        return;
    }
    if (device->uat_ctx_mgr != NULL && device->uat_context_id != 0u) {
        (void)agx_uat_ctx_release(device->uat_ctx_mgr, device->uat_context_id);
    }
    device->uat_context_id = 0u;
    device->initialized    = false;
}

/* ==========================================================================
 * Resources (Zero-Copy 2 MiB / 64 KiB / 16 KiB UAT Mapping) & PSO Cache
 * ========================================================================== */

agx_umd_status_t agx_umd_resource_create(agx_umd_device_t *device,
                                         const agx_umd_resource_desc_t *desc,
                                         uint64_t backing_phys_addr,
                                         void *backing_cpu_ptr,
                                         agx_umd_resource_t *out_res) {
    if (device == NULL || !device->initialized || desc == NULL ||
        out_res == NULL || backing_phys_addr == 0ULL) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    if ((backing_phys_addr & (AGX_UAT_PAGE_SIZE - 1ULL)) != 0ULL) {
        return AGX_UMD_ERR_INVALID_ARG;
    }

    uint64_t size_bytes = desc->size_bytes;
    if (size_bytes == 0ULL) {
        if (desc->kind == AGX_UMD_RES_TEX2D) {
            if (desc->width == 0u || desc->height == 0u) {
                return AGX_UMD_ERR_INVALID_ARG;
            }
            const uint32_t stride = (desc->stride_bytes >= desc->width * 4u)
                                        ? desc->stride_bytes
                                        : (desc->width * 4u);
            size_bytes = (uint64_t)stride * (uint64_t)desc->height;
        } else {
            return AGX_UMD_ERR_INVALID_ARG;
        }
    }

    const uint64_t aligned_bytes = agx_umd_align_up_u64(size_bytes, AGX_UAT_PAGE_SIZE);
    const uint32_t uat_pages     = (uint32_t)(aligned_bytes / AGX_UAT_PAGE_SIZE);
    if (uat_pages == 0u || uat_pages > AGX_UAT_LEAF_ENTRIES) {
        return AGX_UMD_ERR_OUT_OF_MEMORY;
    }

    /* Align VA start group to exploit 2 MiB contiguous or 64 KiB UAT fast-paths */
    uint32_t align_groups = 1u;
    if (uat_pages >= AGX_UAT_PAGES_PER_2MB &&
        (backing_phys_addr & (AGX_UAT_CONTIG_2MB_SIZE - 1ULL)) == 0ULL) {
        align_groups = AGX_UAT_PAGES_PER_2MB;
    } else if (uat_pages >= AGX_UAT_PAGES_PER_64KB &&
               (backing_phys_addr & (AGX_WDDM_64KB_SIZE - 1ULL)) == 0ULL) {
        align_groups = AGX_UAT_PAGES_PER_64KB;
    }

    const uint32_t start_group = agx_umd_align_up_u32(device->next_uat_group, align_groups);
    if (start_group + uat_pages > AGX_UAT_LEAF_ENTRIES) {
        return AGX_UMD_ERR_OUT_OF_MEMORY;
    }

    const bool writable = (desc->heap_type != AGX_UMD_HEAP_UPLOAD) ||
                          desc->allow_render_target || desc->allow_uav;
    const uint32_t seg_id = (desc->heap_type == AGX_UMD_HEAP_DEFAULT) ? 2u : 0u;

    /* Greedy largest-page-first zero-copy UAT mapping (2 MiB -> 64 KiB -> 16 KiB) */
    uint32_t cur_group = start_group;
    uint32_t rem_pages = uat_pages;
    uint64_t cur_pa    = backing_phys_addr;
    uint32_t total_2mb = 0u;
    uint32_t total_64k = 0u;

    while (rem_pages > 0u) {
        agx_uat_packer_diag_t diag;
        uint32_t chunk_pages = 0u;

        if (rem_pages >= AGX_UAT_PAGES_PER_2MB &&
            (cur_group % AGX_UAT_PAGES_PER_2MB) == 0u &&
            (cur_pa & (AGX_UAT_CONTIG_2MB_SIZE - 1ULL)) == 0ULL) {
            chunk_pages = (rem_pages / AGX_UAT_PAGES_PER_2MB) * AGX_UAT_PAGES_PER_2MB;
        } else if (rem_pages >= AGX_UAT_PAGES_PER_64KB &&
                   (cur_group % AGX_UAT_PAGES_PER_64KB) == 0u &&
                   (cur_pa & (AGX_WDDM_64KB_SIZE - 1ULL)) == 0ULL) {
            chunk_pages = (rem_pages / AGX_UAT_PAGES_PER_64KB) * AGX_UAT_PAGES_PER_64KB;
        } else {
            chunk_pages = rem_pages;
        }

        agx_uat_status_t uat_st = agx_uat_map_unified_zerocopy(
            device->uat_leaf, cur_group, chunk_pages, cur_pa, seg_id, writable, &diag);
        if (uat_st != AGX_UAT_OK) {
            return AGX_UMD_ERR_UAT_MAP_FAILED;
        }
        total_2mb += diag.contiguous_2mb_blocks;
        total_64k += diag.fastpath_64k_batches;
        cur_group += chunk_pages;
        rem_pages -= chunk_pages;
        cur_pa    += (uint64_t)chunk_pages * AGX_UAT_PAGE_SIZE;
    }

    agx_umd_zero(out_res, sizeof(*out_res));
    out_res->desc            = *desc;
    out_res->desc.size_bytes = aligned_bytes;
    if (out_res->desc.kind == AGX_UMD_RES_TEX2D && out_res->desc.stride_bytes == 0u) {
        out_res->desc.stride_bytes = out_res->desc.width * 4u;
    }
    if (out_res->desc.mip_levels == 0u) {
        out_res->desc.mip_levels = 1u;
    }
    out_res->phys_addr       = backing_phys_addr;
    out_res->gpu_va          = device->uat_leaf->base_gpu_va +
                               (uint64_t)start_group * AGX_UAT_PAGE_SIZE;
    out_res->cpu_ptr         = backing_cpu_ptr;
    out_res->uat_start_group = start_group;
    out_res->uat_page_count  = uat_pages;
    out_res->uat_2mb_blocks  = total_2mb;
    out_res->uat_64k_batches = total_64k;
    out_res->state           = AGX_UMD_STATE_COMMON;
    out_res->mapped          = true;

    device->next_uat_group = start_group + uat_pages;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_pso_create_dwm_preset(
    agx_umd_device_t *device,
    agx_dwm_preset_id_t preset_id,
    const agx_dwm_compile_options_t *options,
    agx_umd_pso_t *out_pso) {
    if (device == NULL || !device->initialized || out_pso == NULL) {
        return AGX_UMD_ERR_INVALID_ARG;
    }

    agx_umd_zero(out_pso, sizeof(*out_pso));

    if (options == NULL) {
        const agx_dwm_compiled_pipeline_t *cached =
            agx_dwm_shader_library_get(&device->dwm_shaders, preset_id);
        if (cached == NULL) {
            return AGX_UMD_ERR_SHADER_INVALID;
        }
        out_pso->pipeline = *cached;
    } else {
        agx_shader_abi_status_t st = agx_dwm_compile_preset(
            device->adapter->profile, preset_id, options, &out_pso->pipeline);
        if (st != AGX_SABI_OK) {
            return AGX_UMD_ERR_SHADER_INVALID;
        }
    }

    out_pso->is_compute = out_pso->pipeline.is_compute;

    /* Probe deterministic 128-bit PSO cache */
    bool hit = false;
    int32_t free_slot = -1;
    for (uint32_t i = 0u; i < AGX_UMD_MAX_CACHED_PSOS; ++i) {
        if (device->pso_cache[i].occupied) {
            if (agx_pso_cache_key_equal(&device->pso_cache[i].key,
                                        &out_pso->pipeline.pso_key)) {
                hit = true;
                break;
            }
        } else if (free_slot < 0) {
            free_slot = (int32_t)i;
        }
    }

    if (hit) {
        device->stats.pso_cache_hits++;
        out_pso->cache_hit = true;
    } else {
        device->stats.pso_cache_misses++;
        out_pso->cache_hit = false;
        if (free_slot >= 0) {
            device->pso_cache[(uint32_t)free_slot].occupied  = true;
            device->pso_cache[(uint32_t)free_slot].key       = out_pso->pipeline.pso_key;
            device->pso_cache[(uint32_t)free_slot].preset_id = preset_id;
        }
    }

    out_pso->valid = true;
    return AGX_UMD_OK;
}

/* ==========================================================================
 * Command List Recording
 * ========================================================================== */

static agx_umd_cmd_op_t *agx_umd_cmd_alloc_op(agx_umd_cmd_list_t *list,
                                              agx_umd_cmd_op_kind_t kind) {
    if (list == NULL || list->state != AGX_UMD_CMDL_RECORDING) {
        return NULL;
    }
    if (list->op_count >= AGX_UMD_MAX_CMDS_PER_LIST) {
        return NULL;
    }
    agx_umd_cmd_op_t *op = &list->ops[list->op_count++];
    agx_umd_zero(op, sizeof(*op));
    op->kind = kind;
    return op;
}

agx_umd_status_t agx_umd_cmd_list_init(agx_umd_cmd_list_t *list,
                                       agx_umd_cmd_list_type_t type) {
    if (list == NULL) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    agx_umd_zero(list, sizeof(*list));
    list->type  = type;
    list->state = AGX_UMD_CMDL_RECORDING;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_reset(agx_umd_cmd_list_t *list) {
    if (list == NULL || list->state == AGX_UMD_CMDL_UNINITIALIZED) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    const agx_umd_cmd_list_type_t saved_type = list->type;
    agx_umd_zero(list, sizeof(*list));
    list->type  = saved_type;
    list->state = AGX_UMD_CMDL_RECORDING;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_close(agx_umd_cmd_list_t *list) {
    if (list == NULL || list->state != AGX_UMD_CMDL_RECORDING) {
        return AGX_UMD_ERR_CMD_LIST_STATE;
    }
    if (list->in_render_pass) {
        return AGX_UMD_ERR_CMD_LIST_STATE;
    }
    list->state = AGX_UMD_CMDL_CLOSED;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_set_pso(agx_umd_cmd_list_t *list,
                                     const agx_umd_pso_t *pso) {
    if (list == NULL || pso == NULL || !pso->valid) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    if (list->type == AGX_UMD_CMD_LIST_COPY) {
        return AGX_UMD_ERR_UNSUPPORTED_OP;
    }
    if (list->type == AGX_UMD_CMD_LIST_COMPUTE && !pso->is_compute) {
        return AGX_UMD_ERR_UNSUPPORTED_OP;
    }
    agx_umd_cmd_op_t *op = agx_umd_cmd_alloc_op(list, AGX_UMD_OP_SET_PSO);
    if (op == NULL) {
        return (list->state != AGX_UMD_CMDL_RECORDING)
                   ? AGX_UMD_ERR_CMD_LIST_STATE
                   : AGX_UMD_ERR_CMD_LIST_FULL;
    }
    op->u.set_pso.pso = pso;
    list->bound_pso   = pso;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_set_root_constants(agx_umd_cmd_list_t *list,
                                                uint32_t root_param_index,
                                                const uint32_t *dwords,
                                                uint32_t dword_count) {
    if (list == NULL || dwords == NULL || dword_count == 0u ||
        dword_count > AGX_UMD_MAX_ROOT_CONST_DWORDS) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    agx_umd_cmd_op_t *op = agx_umd_cmd_alloc_op(list, AGX_UMD_OP_SET_ROOT_CONSTANTS);
    if (op == NULL) {
        return (list->state != AGX_UMD_CMDL_RECORDING)
                   ? AGX_UMD_ERR_CMD_LIST_STATE
                   : AGX_UMD_ERR_CMD_LIST_FULL;
    }
    op->u.root_consts.root_param_index = root_param_index;
    op->u.root_consts.dword_count      = dword_count;
    for (uint32_t i = 0u; i < dword_count; ++i) {
        op->u.root_consts.values[i] = dwords[i];
    }
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_set_descriptor_heaps(
    agx_umd_cmd_list_t *list,
    const agx_bindless_heap_binding_t *binding) {
    if (list == NULL || binding == NULL) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    agx_umd_cmd_op_t *op = agx_umd_cmd_alloc_op(list, AGX_UMD_OP_SET_DESCRIPTOR_HEAPS);
    if (op == NULL) {
        return (list->state != AGX_UMD_CMDL_RECORDING)
                   ? AGX_UMD_ERR_CMD_LIST_STATE
                   : AGX_UMD_ERR_CMD_LIST_FULL;
    }
    op->u.desc_heaps.binding = *binding;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_resource_barrier(agx_umd_cmd_list_t *list,
                                              agx_umd_resource_t *resource,
                                              agx_umd_resource_state_t after_state) {
    if (list == NULL || resource == NULL || !resource->mapped) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    if (list->in_render_pass) {
        return AGX_UMD_ERR_CMD_LIST_STATE;
    }
    agx_umd_cmd_op_t *op = agx_umd_cmd_alloc_op(list, AGX_UMD_OP_RESOURCE_BARRIER);
    if (op == NULL) {
        return (list->state != AGX_UMD_CMDL_RECORDING)
                   ? AGX_UMD_ERR_CMD_LIST_STATE
                   : AGX_UMD_ERR_CMD_LIST_FULL;
    }
    op->u.barrier.resource     = resource;
    op->u.barrier.before_state = resource->state;
    op->u.barrier.after_state  = after_state;
    resource->state            = after_state;
    list->barrier_count++;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_begin_render_pass(agx_umd_cmd_list_t *list,
                                               agx_umd_resource_t *rtv,
                                               bool clear_enabled,
                                               const float clear_rgba[4]) {
    if (list == NULL || rtv == NULL || !rtv->mapped) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    if (list->type != AGX_UMD_CMD_LIST_DIRECT || list->in_render_pass) {
        return AGX_UMD_ERR_CMD_LIST_STATE;
    }
    agx_umd_cmd_op_t *op = agx_umd_cmd_alloc_op(list, AGX_UMD_OP_BEGIN_RENDER_PASS);
    if (op == NULL) {
        return (list->state != AGX_UMD_CMDL_RECORDING)
                   ? AGX_UMD_ERR_CMD_LIST_STATE
                   : AGX_UMD_ERR_CMD_LIST_FULL;
    }
    op->u.render_pass.rtv           = rtv;
    op->u.render_pass.width         = rtv->desc.width;
    op->u.render_pass.height        = rtv->desc.height;
    op->u.render_pass.clear_enabled = clear_enabled;
    if (clear_rgba != NULL) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            op->u.render_pass.clear_rgba[i] = clear_rgba[i];
        }
    }
    list->in_render_pass = true;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_end_render_pass(agx_umd_cmd_list_t *list) {
    if (list == NULL || !list->in_render_pass) {
        return AGX_UMD_ERR_CMD_LIST_STATE;
    }
    agx_umd_cmd_op_t *op = agx_umd_cmd_alloc_op(list, AGX_UMD_OP_END_RENDER_PASS);
    if (op == NULL) {
        return (list->state != AGX_UMD_CMDL_RECORDING)
                   ? AGX_UMD_ERR_CMD_LIST_STATE
                   : AGX_UMD_ERR_CMD_LIST_FULL;
    }
    list->in_render_pass = false;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_draw_instanced(agx_umd_cmd_list_t *list,
                                            uint32_t vertex_count,
                                            uint32_t instance_count,
                                            uint32_t start_vertex,
                                            uint32_t start_instance) {
    if (list == NULL || vertex_count == 0u || instance_count == 0u) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    if (list->type != AGX_UMD_CMD_LIST_DIRECT || !list->in_render_pass ||
        list->bound_pso == NULL || list->bound_pso->is_compute) {
        return AGX_UMD_ERR_CMD_LIST_STATE;
    }
    agx_umd_cmd_op_t *op = agx_umd_cmd_alloc_op(list, AGX_UMD_OP_DRAW_INSTANCED);
    if (op == NULL) {
        return AGX_UMD_ERR_CMD_LIST_FULL;
    }
    op->u.draw.vertex_count   = vertex_count;
    op->u.draw.instance_count = instance_count;
    op->u.draw.start_vertex   = start_vertex;
    op->u.draw.start_instance = start_instance;
    list->draw_count++;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_dispatch(agx_umd_cmd_list_t *list,
                                      uint32_t groups_x,
                                      uint32_t groups_y,
                                      uint32_t groups_z) {
    if (list == NULL || groups_x == 0u || groups_y == 0u || groups_z == 0u) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    if (list->type == AGX_UMD_CMD_LIST_COPY || list->in_render_pass ||
        list->bound_pso == NULL || !list->bound_pso->is_compute) {
        return AGX_UMD_ERR_CMD_LIST_STATE;
    }
    agx_umd_cmd_op_t *op = agx_umd_cmd_alloc_op(list, AGX_UMD_OP_DISPATCH);
    if (op == NULL) {
        return AGX_UMD_ERR_CMD_LIST_FULL;
    }
    op->u.dispatch.groups_x = groups_x;
    op->u.dispatch.groups_y = groups_y;
    op->u.dispatch.groups_z = groups_z;
    list->dispatch_count++;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_cmd_copy_texture_region(agx_umd_cmd_list_t *list,
                                                 const agx_umd_resource_t *src,
                                                 agx_umd_resource_t *dst,
                                                 const dcp_rect_t *region) {
    if (list == NULL || src == NULL || dst == NULL ||
        !src->mapped || !dst->mapped || list->in_render_pass) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    agx_umd_cmd_op_t *op = agx_umd_cmd_alloc_op(list, AGX_UMD_OP_COPY_TEXTURE_REGION);
    if (op == NULL) {
        return (list->state != AGX_UMD_CMDL_RECORDING)
                   ? AGX_UMD_ERR_CMD_LIST_STATE
                   : AGX_UMD_ERR_CMD_LIST_FULL;
    }
    op->u.copy.src = src;
    op->u.copy.dst = dst;
    if (region != NULL) {
        op->u.copy.region = *region;
    } else {
        op->u.copy.region.left   = 0u;
        op->u.copy.region.top    = 0u;
        op->u.copy.region.right  = dst->desc.width;
        op->u.copy.region.bottom = dst->desc.height;
    }
    list->copy_count++;
    return AGX_UMD_OK;
}

/* ==========================================================================
 * High-Level DWM Recorders (Composite Quad, 2-Pass Acrylic/Mica Blur, Video)
 * ========================================================================== */

agx_umd_status_t agx_umd_cmd_dwm_composite_quad(
    agx_umd_cmd_list_t *list,
    const agx_umd_pso_t *quad_pso,
    agx_umd_resource_t *dst_rtv,
    const agx_dwm_quad_constants_t *consts,
    bool clear_rtv) {
    if (list == NULL || quad_pso == NULL || dst_rtv == NULL || consts == NULL) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    uint32_t dwords[12];
    agx_umd_copy_bytes(dwords, consts, sizeof(dwords));

    agx_umd_status_t st = agx_umd_cmd_set_pso(list, quad_pso);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_set_root_constants(list, 0u, dwords, 12u);
    if (st != AGX_UMD_OK) return st;
    const float clear_bg[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    st = agx_umd_cmd_begin_render_pass(list, dst_rtv, clear_rtv, clear_bg);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_draw_instanced(list, 6u, 1u, 0u, 0u);
    if (st != AGX_UMD_OK) return st;
    return agx_umd_cmd_end_render_pass(list);
}

agx_umd_status_t agx_umd_cmd_dwm_acrylic_blur(
    agx_umd_cmd_list_t *list,
    const agx_umd_pso_t *blur_h_pso,
    const agx_umd_pso_t *blur_v_pso,
    agx_umd_resource_t *intermediate_rt,
    agx_umd_resource_t *dst_rtv,
    const agx_dwm_acrylic_constants_t *pass_h_consts,
    const agx_dwm_acrylic_constants_t *pass_v_consts) {
    if (list == NULL || blur_h_pso == NULL || blur_v_pso == NULL ||
        intermediate_rt == NULL || dst_rtv == NULL ||
        pass_h_consts == NULL || pass_v_consts == NULL) {
        return AGX_UMD_ERR_INVALID_ARG;
    }

    uint32_t dwords_h[12];
    uint32_t dwords_v[12];
    agx_umd_copy_bytes(dwords_h, pass_h_consts, sizeof(dwords_h));
    agx_umd_copy_bytes(dwords_v, pass_v_consts, sizeof(dwords_v));

    /* Pass 1: Horizontal separable Gaussian blur into intermediate RT */
    agx_umd_status_t st = agx_umd_cmd_resource_barrier(
        list, intermediate_rt, AGX_UMD_STATE_RENDER_TARGET);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_set_pso(list, blur_h_pso);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_set_root_constants(list, 0u, dwords_h, 12u);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_begin_render_pass(list, intermediate_rt, false, NULL);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_draw_instanced(list, 3u, 1u, 0u, 0u);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_end_render_pass(list);
    if (st != AGX_UMD_OK) return st;

    /* Barrier: intermediate RT -> SRV for Pass 2 */
    st = agx_umd_cmd_resource_barrier(
        list, intermediate_rt, AGX_UMD_STATE_PIXEL_SHADER_RESOURCE);
    if (st != AGX_UMD_OK) return st;

    /* Pass 2: Vertical separable Gaussian blur + Acrylic/Mica tint into dst RT */
    st = agx_umd_cmd_set_pso(list, blur_v_pso);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_set_root_constants(list, 0u, dwords_v, 12u);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_begin_render_pass(list, dst_rtv, false, NULL);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_draw_instanced(list, 3u, 1u, 0u, 0u);
    if (st != AGX_UMD_OK) return st;
    return agx_umd_cmd_end_render_pass(list);
}

agx_umd_status_t agx_umd_cmd_dwm_video_convert(
    agx_umd_cmd_list_t *list,
    const agx_umd_pso_t *yuv_pso,
    agx_umd_resource_t *dst_rtv,
    const agx_dwm_yuv_constants_t *yuv_consts) {
    if (list == NULL || yuv_pso == NULL || dst_rtv == NULL || yuv_consts == NULL) {
        return AGX_UMD_ERR_INVALID_ARG;
    }

    uint32_t dwords[16];
    agx_umd_copy_bytes(dwords, yuv_consts, sizeof(dwords));

    agx_umd_status_t st = agx_umd_cmd_set_pso(list, yuv_pso);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_set_root_constants(list, 0u, dwords, 16u);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_begin_render_pass(list, dst_rtv, false, NULL);
    if (st != AGX_UMD_OK) return st;
    st = agx_umd_cmd_draw_instanced(list, 3u, 1u, 0u, 0u);
    if (st != AGX_UMD_OK) return st;
    return agx_umd_cmd_end_render_pass(list);
}

/* ==========================================================================
 * Command Queue Execution (D3D12 -> AGX TA / 3D / Compute / Blit Packets)
 * ========================================================================== */

static uint32_t agx_umd_pack_active_uniforms(
    agx_umd_device_t *device,
    const agx_umd_pso_t *pso,
    const agx_bindless_heap_binding_t *heaps,
    const uint32_t *const_dwords,
    uint32_t const_count) {
    if (pso == NULL || !pso->valid || const_count == 0u) {
        return 0u;
    }

    agx_bindless_heap_binding_t eff_heaps;
    if (heaps != NULL && heaps->root_push_buf_gpu_va != 0ULL) {
        eff_heaps = *heaps;
    } else {
        agx_umd_zero(&eff_heaps, sizeof(eff_heaps));
        eff_heaps.cbv_srv_uav_heap_gpu_va = device->uat_leaf->base_gpu_va;
        eff_heaps.cbv_srv_uav_heap_count  = 1024u;
        eff_heaps.sampler_heap_gpu_va     = device->uat_leaf->base_gpu_va + 0x10000ULL;
        eff_heaps.sampler_heap_count      = 64u;
        eff_heaps.root_push_buf_gpu_va    = device->next_cmd_va;
    }

    agx_root_param_value_t values[AGX_D3D12_MAX_ROOT_PARAMS];
    agx_umd_zero(values, sizeof(values));
    const agx_usc_uniform_layout_t *layout = &pso->pipeline.uniform_layout;
    for (uint32_t p = 0u; p < layout->param_count; ++p) {
        if (layout->slots[p].type == AGX_ROOT_PARAM_32BIT_CONSTANTS) {
            values[p].constants      = const_dwords;
            values[p].constant_count = const_count;
        } else if (layout->slots[p].type == AGX_ROOT_PARAM_CBV ||
                   layout->slots[p].type == AGX_ROOT_PARAM_SRV ||
                   layout->slots[p].type == AGX_ROOT_PARAM_UAV) {
            values[p].gpu_va = device->uat_leaf->base_gpu_va;
        } else {
            values[p].heap_descriptor_index = 0u;
        }
    }

    uint8_t push_buf[AGX_UMD_PUSH_BUF_BYTES];
    agx_usc_uniform_word_t usc_words[AGX_USC_MAX_UNIFORM_WORDS];
    uint32_t word_count = 0u;
    agx_shader_abi_status_t st = agx_usc_pack_uniform_buffer(
        layout, &eff_heaps, values, push_buf, sizeof(push_buf),
        usc_words, AGX_USC_MAX_UNIFORM_WORDS, &word_count);
    if (st == AGX_SABI_OK && word_count > 0u) {
        device->stats.total_uniform_packs++;
        return word_count;
    }
    return 0u;
}

agx_umd_status_t agx_umd_execute_command_lists(agx_umd_device_t *device,
                                               const agx_umd_cmd_list_t *const *lists,
                                               uint32_t list_count,
                                               uint64_t now_ms,
                                               agx_umd_exec_result_t *out_result) {
    if (out_result != NULL) {
        agx_umd_zero(out_result, sizeof(*out_result));
    }
    if (device == NULL || !device->initialized || lists == NULL || list_count == 0u) {
        return AGX_UMD_ERR_INVALID_ARG;
    }

    agx_fw_work_desc_t batch[AGX_UMD_MAX_BATCH_WORK_ITEMS];
    uint32_t batch_count = 0u;
    uint32_t ta_count = 0u;
    uint32_t frag3d_count = 0u;
    uint32_t compute_count = 0u;
    uint32_t blit_count = 0u;
    uint32_t tvb_blocks_total = 0u;
    uint32_t uniform_words_total = 0u;
    bool heavy_workload = false;

    agx_fw_channel_t last_channel = AGX_FW_CHAN_3D;
    bool has_prev_work = false;
    bool pending_barrier = false;

    for (uint32_t li = 0u; li < list_count; ++li) {
        const agx_umd_cmd_list_t *cl = lists[li];
        if (cl == NULL || cl->state != AGX_UMD_CMDL_CLOSED) {
            return AGX_UMD_ERR_CMD_LIST_STATE;
        }

        const agx_umd_pso_t *active_pso = NULL;
        agx_bindless_heap_binding_t active_heaps;
        agx_umd_zero(&active_heaps, sizeof(active_heaps));
        uint32_t active_consts[AGX_UMD_MAX_ROOT_CONST_DWORDS];
        uint32_t active_const_count = 0u;
        bool pass_active = false;
        uint32_t pass_w = 0u;
        uint32_t pass_h = 0u;
        uint32_t pass_prims = 0u;

        for (uint32_t oi = 0u; oi < cl->op_count; ++oi) {
            const agx_umd_cmd_op_t *op = &cl->ops[oi];
            switch (op->kind) {
                case AGX_UMD_OP_SET_PSO:
                    active_pso = op->u.set_pso.pso;
                    break;

                case AGX_UMD_OP_SET_ROOT_CONSTANTS:
                    active_const_count = op->u.root_consts.dword_count;
                    for (uint32_t k = 0u; k < active_const_count; ++k) {
                        active_consts[k] = op->u.root_consts.values[k];
                    }
                    break;

                case AGX_UMD_OP_SET_DESCRIPTOR_HEAPS:
                    active_heaps = op->u.desc_heaps.binding;
                    break;

                case AGX_UMD_OP_RESOURCE_BARRIER:
                    if (has_prev_work) {
                        pending_barrier = true;
                    }
                    break;

                case AGX_UMD_OP_BEGIN_RENDER_PASS:
                    pass_active = true;
                    pass_w      = op->u.render_pass.width;
                    pass_h      = op->u.render_pass.height;
                    pass_prims  = 0u;
                    break;

                case AGX_UMD_OP_DRAW_INSTANCED: {
                    uint32_t prims = (op->u.draw.vertex_count / 3u) * op->u.draw.instance_count;
                    if (prims == 0u) {
                        prims = 1u;
                    }
                    pass_prims += prims;
                    if (prims >= 64u) {
                        heavy_workload = true;
                    }
                    break;
                }

                case AGX_UMD_OP_END_RENDER_PASS: {
                    if (!pass_active || pass_prims == 0u) {
                        pass_active = false;
                        break;
                    }
                    if (batch_count + 2u > AGX_UMD_MAX_BATCH_WORK_ITEMS) {
                        return AGX_UMD_ERR_CMD_LIST_FULL;
                    }

                    /* Proactively reserve TVB blocks so Apple TBDR avoids partial renders */
                    uint32_t tvb_blocks = 0u;
                    (void)agx_fw_tvb_reserve_for_scene(
                        device->fw_queue, pass_w, pass_h, pass_prims, &tvb_blocks);
                    tvb_blocks_total += tvb_blocks;

                    uniform_words_total += agx_umd_pack_active_uniforms(
                        device, active_pso, &active_heaps, active_consts, active_const_count);

                    /* 1. Emit TA (Tile/Vertex Accelerator) packet */
                    const uint32_t ta_flags =
                        AGX_FW_WORK_FLAG_JOINED_TA_3D |
                        AGX_FW_WORK_FLAG_PREEMPTIBLE |
                        AGX_FW_WORK_FLAG_DEFER_DOORBELL |
                        (pending_barrier ? AGX_FW_WORK_FLAG_HAS_BARRIER : 0u);
                    agx_fw_work_desc_t *ta_desc = &batch[batch_count++];
                    agx_umd_zero(ta_desc, sizeof(*ta_desc));
                    ta_desc->channel              = AGX_FW_CHAN_TA;
                    ta_desc->context_id           = device->uat_context_id;
                    ta_desc->work_cmd_gpu_va      = device->next_cmd_va;
                    ta_desc->work_cmd_bytes       = 0x200u;
                    ta_desc->wddm_monitored_fence = device->next_fence_value++;
                    ta_desc->wait_channel         = last_channel;
                    ta_desc->wait_stamp           =
                        device->fw_queue->channels[(uint32_t)last_channel].last_allocated_stamp;
                    ta_desc->flags                = ta_flags;
                    ta_desc->submit_tick_ms       = now_ms;
                    device->next_cmd_va          += AGX_UMD_CMD_VA_STRIDE;

                    /* 2. Emit joined 3D (Fragment) packet chained on TA completion */
                    agx_fw_work_desc_t *f3d_desc = &batch[batch_count++];
                    agx_umd_zero(f3d_desc, sizeof(*f3d_desc));
                    f3d_desc->channel              = AGX_FW_CHAN_3D;
                    f3d_desc->context_id           = device->uat_context_id;
                    f3d_desc->work_cmd_gpu_va      = device->next_cmd_va;
                    f3d_desc->work_cmd_bytes       = 0x300u;
                    f3d_desc->wddm_monitored_fence = device->next_fence_value++;
                    f3d_desc->wait_channel         = AGX_FW_CHAN_TA;
                    f3d_desc->wait_stamp           =
                        device->fw_queue->channels[(uint32_t)AGX_FW_CHAN_TA].last_allocated_stamp +
                        AGX_FW_STAMP_STRIDE;
                    f3d_desc->flags                = AGX_FW_WORK_FLAG_JOINED_TA_3D |
                                                     AGX_FW_WORK_FLAG_HAS_BARRIER |
                                                     AGX_FW_WORK_FLAG_PREEMPTIBLE |
                                                     AGX_FW_WORK_FLAG_DEFER_DOORBELL;
                    f3d_desc->submit_tick_ms       = now_ms;
                    device->next_cmd_va           += AGX_UMD_CMD_VA_STRIDE;

                    ta_count++;
                    frag3d_count++;
                    last_channel    = AGX_FW_CHAN_3D;
                    has_prev_work   = true;
                    pending_barrier = false;
                    pass_active     = false;
                    break;
                }

                case AGX_UMD_OP_DISPATCH: {
                    if (batch_count + 1u > AGX_UMD_MAX_BATCH_WORK_ITEMS) {
                        return AGX_UMD_ERR_CMD_LIST_FULL;
                    }
                    uniform_words_total += agx_umd_pack_active_uniforms(
                        device, active_pso, &active_heaps, active_consts, active_const_count);

                    const uint64_t total_groups =
                        (uint64_t)op->u.dispatch.groups_x *
                        (uint64_t)op->u.dispatch.groups_y *
                        (uint64_t)op->u.dispatch.groups_z;
                    if (total_groups >= 64ULL) {
                        heavy_workload = true;
                    }

                    agx_fw_work_desc_t *cs_desc = &batch[batch_count++];
                    agx_umd_zero(cs_desc, sizeof(*cs_desc));
                    cs_desc->channel              = AGX_FW_CHAN_COMPUTE;
                    cs_desc->context_id           = device->uat_context_id;
                    cs_desc->work_cmd_gpu_va      = device->next_cmd_va;
                    cs_desc->work_cmd_bytes       = 0x200u;
                    cs_desc->wddm_monitored_fence = device->next_fence_value++;
                    cs_desc->wait_channel         = last_channel;
                    cs_desc->wait_stamp           =
                        device->fw_queue->channels[(uint32_t)last_channel].last_allocated_stamp;
                    cs_desc->flags                = AGX_FW_WORK_FLAG_PREEMPTIBLE |
                                                    AGX_FW_WORK_FLAG_DEFER_DOORBELL |
                                                    (pending_barrier ? AGX_FW_WORK_FLAG_HAS_BARRIER : 0u);
                    cs_desc->submit_tick_ms       = now_ms;
                    device->next_cmd_va          += AGX_UMD_CMD_VA_STRIDE;

                    compute_count++;
                    last_channel    = AGX_FW_CHAN_COMPUTE;
                    has_prev_work   = true;
                    pending_barrier = false;
                    break;
                }

                case AGX_UMD_OP_COPY_TEXTURE_REGION: {
                    if (batch_count + 1u > AGX_UMD_MAX_BATCH_WORK_ITEMS) {
                        return AGX_UMD_ERR_CMD_LIST_FULL;
                    }
                    agx_fw_work_desc_t *blit_desc = &batch[batch_count++];
                    agx_umd_zero(blit_desc, sizeof(*blit_desc));
                    blit_desc->channel              = AGX_FW_CHAN_BLIT;
                    blit_desc->context_id           = device->uat_context_id;
                    blit_desc->work_cmd_gpu_va      = device->next_cmd_va;
                    blit_desc->work_cmd_bytes       = 0x100u;
                    blit_desc->wddm_monitored_fence = device->next_fence_value++;
                    blit_desc->wait_channel         = last_channel;
                    blit_desc->wait_stamp           =
                        device->fw_queue->channels[(uint32_t)last_channel].last_allocated_stamp;
                    blit_desc->flags                = AGX_FW_WORK_FLAG_PREEMPTIBLE |
                                                      AGX_FW_WORK_FLAG_DEFER_DOORBELL |
                                                      (pending_barrier ? AGX_FW_WORK_FLAG_HAS_BARRIER : 0u);
                    blit_desc->submit_tick_ms       = now_ms;
                    device->next_cmd_va            += AGX_UMD_CMD_VA_STRIDE;

                    blit_count++;
                    last_channel    = AGX_FW_CHAN_BLIT;
                    has_prev_work   = true;
                    pending_barrier = false;
                    break;
                }

                case AGX_UMD_OP_NOP:
                default:
                    break;
            }
        }
    }

    uint32_t doorbells_rung = 0u;
    if (batch_count > 0u) {
        /* Ramp GPU P-state boost governor ahead of batched ASC doorbell */
        uint32_t applied_pstate = 0u;
        if (device->power_gov != NULL && device->power_gov->initialized) {
            (void)agx_power_gov_on_workload(
                device->power_gov,
                batch_count,
                heavy_workload || (batch_count >= 4u),
                now_ms,
                &applied_pstate);
            if (device->fw_queue->channels[(uint32_t)AGX_FW_CHAN_FWCTRL].initialized) {
                (void)agx_fw_apply_perf_state(
                    device->fw_queue,
                    applied_pstate,
                    device->power_gov->current_freq_mhz);
            }
        }

        agx_fw_status_t fw_st = agx_fw_submit_batch(
            device->fw_queue, batch, batch_count, NULL, &doorbells_rung);
        if (fw_st != AGX_FW_OK) {
            return AGX_UMD_ERR_SUBMIT_FAILED;
        }

        device->stats.total_cmd_lists_executed += list_count;
        device->stats.total_ta_packets         += ta_count;
        device->stats.total_3d_packets         += frag3d_count;
        device->stats.total_compute_packets    += compute_count;
        device->stats.total_blit_packets       += blit_count;
        device->stats.total_doorbells_rung     += doorbells_rung;
        device->stats.total_tvb_blocks_reserved += tvb_blocks_total;

        if (out_result != NULL) {
            out_result->packets_submitted         = batch_count;
            out_result->ta_packets                = ta_count;
            out_result->frag3d_packets            = frag3d_count;
            out_result->compute_packets           = compute_count;
            out_result->blit_packets              = blit_count;
            out_result->doorbells_rung            = doorbells_rung;
            out_result->tvb_blocks_reserved       = tvb_blocks_total;
            out_result->usc_uniform_words_emitted = uniform_words_total;
            out_result->last_signaled_fence       = batch[batch_count - 1u].wddm_monitored_fence;
            out_result->applied_pstate            = applied_pstate;
        }
    }

    return AGX_UMD_OK;
}

/* ==========================================================================
 * DXGI Flip-Model SwapChain (Zero-Copy DirectFlip & ProMotion VRR)
 * ========================================================================== */

agx_umd_status_t agx_umd_swapchain_create(agx_umd_swapchain_t *sc,
                                          agx_umd_device_t *device,
                                          const agx_df_panel_config_t *panel_cfg,
                                          const agx_dcp_scanout_ops_t *dcp_ops,
                                          uint32_t buffer_count,
                                          const uint64_t *buffer_phys_addrs,
                                          void *const *buffer_cpu_ptrs) {
    if (sc == NULL || device == NULL || !device->initialized ||
        panel_cfg == NULL || buffer_phys_addrs == NULL ||
        buffer_count < AGX_DF_MIN_BUFFERS || buffer_count > AGX_DF_MAX_BUFFERS) {
        return AGX_UMD_ERR_INVALID_ARG;
    }

    agx_umd_zero(sc, sizeof(*sc));
    sc->device       = device;
    sc->buffer_count = buffer_count;

    agx_df_status_t df_st = agx_df_swapchain_init(
        &sc->df, device->adapter->profile, panel_cfg, dcp_ops, buffer_count);
    if (df_st != AGX_DF_OK) {
        return AGX_UMD_ERR_SWAPCHAIN_FAILED;
    }

    const uint32_t dxgi_fmt = agx_dwm_dcp_fmt_to_dxgi(panel_cfg->native_format, false);
    for (uint32_t i = 0u; i < buffer_count; ++i) {
        agx_umd_resource_desc_t rdesc;
        agx_umd_zero(&rdesc, sizeof(rdesc));
        rdesc.kind                = AGX_UMD_RES_TEX2D;
        rdesc.heap_type           = AGX_UMD_HEAP_DEFAULT;
        rdesc.dxgi_format         = dxgi_fmt;
        rdesc.dcp_format          = panel_cfg->native_format;
        rdesc.width               = panel_cfg->width;
        rdesc.height              = panel_cfg->height;
        rdesc.mip_levels          = 1u;
        rdesc.stride_bytes        = panel_cfg->stride_bytes;
        rdesc.size_bytes          = (uint64_t)panel_cfg->stride_bytes * (uint64_t)panel_cfg->height;
        rdesc.allow_render_target = true;

        void *cpu_ptr = (buffer_cpu_ptrs != NULL) ? buffer_cpu_ptrs[i] : NULL;
        agx_umd_status_t res_st = agx_umd_resource_create(
            device, &rdesc, buffer_phys_addrs[i], cpu_ptr, &sc->backbuffers[i]);
        if (res_st != AGX_UMD_OK) {
            return res_st;
        }

        agx_df_surface_desc_t surf;
        agx_umd_zero(&surf, sizeof(surf));
        surf.gpu_va       = sc->backbuffers[i].gpu_va;
        surf.phys_addr    = sc->backbuffers[i].phys_addr;
        surf.cpu_ptr      = sc->backbuffers[i].cpu_ptr;
        surf.width        = panel_cfg->width;
        surf.height       = panel_cfg->height;
        surf.stride_bytes = panel_cfg->stride_bytes;
        surf.size_bytes   = sc->backbuffers[i].desc.size_bytes;
        surf.format       = panel_cfg->native_format;

        df_st = agx_df_register_buffer(&sc->df, i, &surf);
        if (df_st != AGX_DF_OK) {
            return AGX_UMD_ERR_SWAPCHAIN_FAILED;
        }
    }

    sc->initialized = true;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_swapchain_acquire_backbuffer(
    agx_umd_swapchain_t *sc,
    agx_umd_resource_t **out_backbuffer,
    uint32_t *out_index) {
    if (sc == NULL || !sc->initialized || out_backbuffer == NULL) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    uint32_t idx = 0u;
    agx_df_status_t st = agx_df_acquire_next_buffer(&sc->df, &idx);
    if (st != AGX_DF_OK || idx >= sc->buffer_count) {
        return AGX_UMD_ERR_SWAPCHAIN_FAILED;
    }
    sc->current_backbuffer_idx  = idx;
    sc->has_acquired_backbuffer = true;
    *out_backbuffer             = &sc->backbuffers[idx];
    if (out_index != NULL) {
        *out_index = idx;
    }
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_swapchain_present(agx_umd_swapchain_t *sc,
                                           uint32_t sync_interval,
                                           bool allow_tearing,
                                           uint64_t render_fence,
                                           uint64_t now_ns,
                                           agx_df_present_result_t *out_result) {
    if (sc == NULL || !sc->initialized || !sc->has_acquired_backbuffer) {
        return AGX_UMD_ERR_INVALID_ARG;
    }

    agx_df_present_req_t req;
    agx_umd_zero(&req, sizeof(req));
    req.buffer_index         = sc->current_backbuffer_idx;
    req.render_fence         = render_fence;
    req.completed_gpu_fence  = sc->device->fw_queue->completed_wddm_fence;
    req.present_timestamp_ns = now_ns;
    req.sync_interval        = sync_interval;
    req.allow_tearing        = allow_tearing;

    agx_df_status_t st = agx_df_present(&sc->df, &req, out_result);
    if (st != AGX_DF_OK) {
        return AGX_UMD_ERR_SWAPCHAIN_FAILED;
    }
    sc->has_acquired_backbuffer = false;
    return AGX_UMD_OK;
}

agx_umd_status_t agx_umd_swapchain_on_vsync(agx_umd_swapchain_t *sc,
                                            uint64_t vsync_ns,
                                            uint64_t *out_latched_present_id) {
    if (sc == NULL || !sc->initialized) {
        return AGX_UMD_ERR_INVALID_ARG;
    }
    agx_df_status_t st = agx_df_on_vsync(
        &sc->df,
        vsync_ns,
        sc->device->fw_queue->completed_wddm_fence,
        out_latched_present_id);
    return (st == AGX_DF_OK) ? AGX_UMD_OK : AGX_UMD_ERR_SWAPCHAIN_FAILED;
}

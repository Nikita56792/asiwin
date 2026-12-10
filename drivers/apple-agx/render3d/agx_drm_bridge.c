/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX Asahi-DRM Kernel Bridge
 *
 * Implements the 10 Mesa Honeykrisp / Asahi-DRM primitives in freestanding C11:
 *   GET_PARAMS, VM_CREATE/DESTROY, BO_CREATE/DESTROY/GET_INFO, VM_BIND,
 *   QUEUE_CREATE/DESTROY, SUBMIT, and SYNCOBJ_WAIT.
 *
 * Zero libc / malloc dependencies; compiles cleanly under WDK 10.0.28000
 * Release|ARM64 (/W4 /WX) and clang freestanding (-Wpedantic -Wshadow
 * -Wsign-conversion).
 */

#include "agx_drm_bridge.h"

/* ==========================================================================
 * Freestanding Memory & Alignment Helpers
 * ========================================================================== */

static void agx_drm_zero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void agx_drm_copy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static uint64_t agx_drm_align_up_u64(uint64_t val, uint64_t align) {
    const uint64_t mask = align - 1ULL;
    if (val > UINT64_MAX - mask) {
        return 0ULL;
    }
    return (val + mask) & ~mask;
}

static bool agx_drm_is_aligned_u64(uint64_t val, uint64_t align) {
    return (val & (align - 1ULL)) == 0ULL;
}

static bool agx_drm_ranges_overlap(uint64_t a_start, uint64_t a_end,
                                   uint64_t b_start, uint64_t b_end) {
    return (a_start < b_end) && (b_start < a_end);
}

static uint64_t agx_drm_pa_limit(const agx_hw_profile_t *profile) {
    return 1ULL << profile->uat_pa_bits;
}

static uint64_t agx_drm_va_limit(const agx_hw_profile_t *profile) {
    return 1ULL << profile->uat_va_bits;
}

/* ==========================================================================
 * Slot Lookup Helpers
 * ========================================================================== */

static agx_drm_vm_slot_t *agx_drm_find_vm(agx_drm_bridge_t *bridge, uint32_t vm_id) {
    if (vm_id == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < AGX_DRM_MAX_VMS; ++i) {
        if (bridge->vms[i].active && bridge->vms[i].vm_id == vm_id) {
            return &bridge->vms[i];
        }
    }
    return NULL;
}

static const agx_drm_vm_slot_t *agx_drm_find_vm_const(const agx_drm_bridge_t *bridge,
                                                      uint32_t vm_id) {
    if (vm_id == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < AGX_DRM_MAX_VMS; ++i) {
        if (bridge->vms[i].active && bridge->vms[i].vm_id == vm_id) {
            return &bridge->vms[i];
        }
    }
    return NULL;
}

static agx_drm_bo_slot_t *agx_drm_find_bo(agx_drm_bridge_t *bridge, uint32_t bo_handle) {
    if (bo_handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < AGX_DRM_MAX_BOS; ++i) {
        if (bridge->bos[i].active && bridge->bos[i].bo_handle == bo_handle) {
            return &bridge->bos[i];
        }
    }
    return NULL;
}

static agx_drm_queue_slot_t *agx_drm_find_queue(agx_drm_bridge_t *bridge, uint32_t queue_id) {
    if (queue_id == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < AGX_DRM_MAX_QUEUES; ++i) {
        if (bridge->queues[i].active && bridge->queues[i].queue_id == queue_id) {
            return &bridge->queues[i];
        }
    }
    return NULL;
}

static agx_drm_syncobj_slot_t *agx_drm_find_syncobj(agx_drm_bridge_t *bridge, uint32_t handle) {
    if (handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0u; i < AGX_DRM_MAX_SYNCOBJS; ++i) {
        if (bridge->syncobjs[i].active && bridge->syncobjs[i].handle == handle) {
            return &bridge->syncobjs[i];
        }
    }
    return NULL;
}

static uint32_t agx_drm_next_vm_id(agx_drm_bridge_t *bridge) {
    for (uint32_t attempts = 0u; attempts <= AGX_DRM_MAX_VMS + 1u; ++attempts) {
        uint32_t cand = bridge->next_vm_id++;
        if (cand == 0u) {
            cand = bridge->next_vm_id++;
        }
        if (agx_drm_find_vm(bridge, cand) == NULL) {
            return cand;
        }
    }
    return 0u;
}

static uint32_t agx_drm_next_bo_handle(agx_drm_bridge_t *bridge) {
    for (uint32_t attempts = 0u; attempts <= AGX_DRM_MAX_BOS + 1u; ++attempts) {
        uint32_t cand = bridge->next_bo_handle++;
        if (cand == 0u) {
            cand = bridge->next_bo_handle++;
        }
        if (agx_drm_find_bo(bridge, cand) == NULL) {
            return cand;
        }
    }
    return 0u;
}

static uint32_t agx_drm_next_queue_id(agx_drm_bridge_t *bridge) {
    for (uint32_t attempts = 0u; attempts <= AGX_DRM_MAX_QUEUES + 1u; ++attempts) {
        uint32_t cand = bridge->next_queue_id++;
        if (cand == 0u) {
            cand = bridge->next_queue_id++;
        }
        if (agx_drm_find_queue(bridge, cand) == NULL) {
            return cand;
        }
    }
    return 0u;
}

static uint32_t agx_drm_next_syncobj_handle(agx_drm_bridge_t *bridge) {
    for (uint32_t attempts = 0u; attempts <= AGX_DRM_MAX_SYNCOBJS + 1u; ++attempts) {
        uint32_t cand = bridge->next_syncobj_handle++;
        if (cand == 0u) {
            cand = bridge->next_syncobj_handle++;
        }
        if (agx_drm_find_syncobj(bridge, cand) == NULL) {
            return cand;
        }
    }
    return 0u;
}

static uint32_t agx_drm_count_available_syncobjs(const agx_drm_bridge_t *bridge) {
    uint32_t avail = 0u;
    for (uint32_t i = 0u; i < AGX_DRM_MAX_SYNCOBJS; ++i) {
        const agx_drm_syncobj_slot_t *s = &bridge->syncobjs[i];
        if (!s->active) {
            avail++;
        } else if (s->sync_type == ASI_AGX_SYNC_SYNCOBJ &&
                   s->fence_value <= bridge->fw_queue->completed_wddm_fence) {
            avail++;
        }
    }
    return avail;
}

static agx_drm_syncobj_slot_t *agx_drm_alloc_syncobj(agx_drm_bridge_t *bridge,
                                                     uint32_t sync_type) {
    for (uint32_t i = 0u; i < AGX_DRM_MAX_SYNCOBJS; ++i) {
        if (!bridge->syncobjs[i].active) {
            uint32_t handle = agx_drm_next_syncobj_handle(bridge);
            if (handle == 0u) {
                return NULL;
            }
            agx_drm_syncobj_slot_t *s = &bridge->syncobjs[i];
            agx_drm_zero(s, sizeof(*s));
            s->active    = true;
            s->handle    = handle;
            s->sync_type = sync_type;
            bridge->stats.active_syncobjs++;
            return s;
        }
    }
    /* Recycle oldest already-signaled binary syncobj if table is full */
    for (uint32_t i = 0u; i < AGX_DRM_MAX_SYNCOBJS; ++i) {
        agx_drm_syncobj_slot_t *s = &bridge->syncobjs[i];
        if (s->active && s->sync_type == ASI_AGX_SYNC_SYNCOBJ &&
            s->fence_value <= bridge->fw_queue->completed_wddm_fence) {
            uint32_t handle = agx_drm_next_syncobj_handle(bridge);
            if (handle == 0u) {
                return NULL;
            }
            agx_drm_zero(s, sizeof(*s));
            s->active    = true;
            s->handle    = handle;
            s->sync_type = sync_type;
            return s;
        }
    }
    return NULL;
}

/* ==========================================================================
 * UAT 32 MiB Leaf Table Pool Management
 * ========================================================================== */

static agx_uat_leaf_table_t *agx_drm_find_or_alloc_leaf(agx_drm_bridge_t *bridge,
                                                        const agx_drm_vm_slot_t *vm,
                                                        uint64_t leaf_base_va,
                                                        bool create_if_missing) {
    if (bridge->leaf_pool == NULL || bridge->leaf_pool_count == 0u) {
        return NULL;
    }

    for (uint32_t i = 0u; i < bridge->leaf_pool_count; ++i) {
        if (bridge->leaf_owner_vm[i] == vm->vm_id &&
            bridge->leaf_pool[i].base_gpu_va == leaf_base_va) {
            return &bridge->leaf_pool[i];
        }
    }

    if (!create_if_missing) {
        return NULL;
    }

    for (uint32_t i = 0u; i < bridge->leaf_pool_count; ++i) {
        if (bridge->leaf_owner_vm[i] == 0u) {
            const uint64_t leaf_pa_base =
                (bridge->profile != NULL && bridge->profile->uat_pa_bits >= 42u)
                    ? 0x10080000000ULL
                    : 0x80000000ULL;
            const uint64_t table_pa =
                leaf_pa_base + (uint64_t)(i + 1u) * AGX_UAT_PAGE_SIZE;
            if (agx_uat_leaf_init(&bridge->leaf_pool[i],
                                  bridge->profile,
                                  vm->uat_asid,
                                  leaf_base_va,
                                  table_pa) != AGX_UAT_OK) {
                return NULL;
            }
            bridge->leaf_owner_vm[i] = vm->vm_id;
            return &bridge->leaf_pool[i];
        }
    }
    return NULL;
}

static void agx_drm_release_vm_leaves(agx_drm_bridge_t *bridge, uint32_t vm_id) {
    if (bridge->leaf_pool == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < bridge->leaf_pool_count; ++i) {
        if (bridge->leaf_owner_vm[i] == vm_id) {
            agx_drm_zero(&bridge->leaf_pool[i], sizeof(bridge->leaf_pool[i]));
            bridge->leaf_owner_vm[i] = 0u;
        }
    }
}

/* ==========================================================================
 * Lifecycle
 * ========================================================================== */

bool agx_drm_bridge_init(agx_drm_bridge_t *bridge,
                         const agx_hw_profile_t *profile,
                         agx_uat_context_mgr_t *uat_ctx_mgr,
                         agx_fw_queue_mgr_t *fw_queue,
                         agx_power_governor_t *power_gov,
                         agx_uat_leaf_table_t *leaf_pool,
                         uint32_t leaf_pool_count,
                         const agx_drm_platform_ops_t *platform_ops) {
    if (bridge == NULL || profile == NULL || !agx_hw_profile_validate(profile) ||
        uat_ctx_mgr == NULL || !uat_ctx_mgr->vmid_policy_valid ||
        fw_queue == NULL || !fw_queue->initialized) {
        return false;
    }
    if (leaf_pool_count > 0u && leaf_pool == NULL) {
        return false;
    }

    agx_drm_zero(bridge, sizeof(*bridge));
    bridge->profile          = profile;
    bridge->uat_ctx_mgr      = uat_ctx_mgr;
    bridge->fw_queue         = fw_queue;
    bridge->power_gov        = power_gov;
    bridge->leaf_pool        = leaf_pool;
    bridge->leaf_pool_count  = (leaf_pool_count > AGX_DRM_MAX_VMS)
                                   ? AGX_DRM_MAX_VMS
                                   : leaf_pool_count;
    if (platform_ops != NULL) {
        bridge->platform = *platform_ops;
    }

    /* Ensure all firmware channels are bound so escapes work out-of-the-box */
    for (uint32_t c = 0u; c < (uint32_t)AGX_FW_CHAN_COUNT; ++c) {
        if (!fw_queue->channels[c].initialized) {
            const uint64_t qinfo_va =
                profile->rtkit_private_vm_base + 0x100000ULL + (uint64_t)c * 0x20000ULL;
            const uint64_t ring_va  = qinfo_va + 0x10000ULL;
            const uint32_t cap = (c == (uint32_t)AGX_FW_CHAN_FWCTRL)
                                     ? AGX_FW_CTRL_RING_DEFAULT_CAP
                                     : AGX_FW_WORK_RING_DEFAULT_CAP;
            (void)agx_fw_channel_bind(fw_queue,
                                      (agx_fw_channel_t)c,
                                      qinfo_va,
                                      ring_va,
                                      NULL,
                                      NULL,
                                      cap,
                                      c,
                                      NULL,
                                      NULL,
                                      NULL);
        }
    }

    bridge->next_vm_id          = 1u;
    bridge->next_bo_handle      = 1u;
    bridge->next_queue_id       = 1u;
    bridge->next_syncobj_handle = 1u;
    bridge->next_bo_phys_addr   = (profile->uat_pa_bits >= 42u)
                                      ? (0x10000000000ULL + AGX_DRM_DEFAULT_BO_PA_BASE)
                                      : AGX_DRM_DEFAULT_BO_PA_BASE;
    bridge->next_mmap_offset    = 0x10000000ULL;
    bridge->next_fence          = fw_queue->last_submitted_wddm_fence + 1ULL;
    bridge->initialized         = true;
    return true;
}

void agx_drm_bridge_shutdown(agx_drm_bridge_t *bridge) {
    if (bridge == NULL || !bridge->initialized) {
        return;
    }

    /* Tear down queues, VMs (releasing UAT ASIDs & leaves), and BOs */
    for (uint32_t i = 0u; i < AGX_DRM_MAX_QUEUES; ++i) {
        bridge->queues[i].active = false;
    }
    for (uint32_t i = 0u; i < AGX_DRM_MAX_VMS; ++i) {
        if (bridge->vms[i].active) {
            agx_drm_release_vm_leaves(bridge, bridge->vms[i].vm_id);
            (void)agx_uat_ctx_release(bridge->uat_ctx_mgr, bridge->vms[i].uat_asid);
            bridge->vms[i].active = false;
        }
    }
    for (uint32_t i = 0u; i < AGX_DRM_MAX_BOS; ++i) {
        if (bridge->bos[i].active) {
            if (bridge->bos[i].platform_backed &&
                bridge->platform.free_bo_pages != NULL) {
                bridge->platform.free_bo_pages(bridge->platform.ctx,
                                               bridge->bos[i].phys_addr,
                                               bridge->bos[i].size);
            }
            bridge->bos[i].active = false;
        }
    }
    for (uint32_t i = 0u; i < AGX_DRM_MAX_SYNCOBJS; ++i) {
        bridge->syncobjs[i].active = false;
    }

    if (bridge->reserved_tvb_outstanding > 0u) {
        agx_fw_tvb_release_scene(bridge->fw_queue, bridge->reserved_tvb_outstanding);
        bridge->reserved_tvb_outstanding = 0u;
    }

    bridge->stats.active_vms      = 0u;
    bridge->stats.active_bos      = 0u;
    bridge->stats.active_queues   = 0u;
    bridge->stats.active_syncobjs = 0u;
    bridge->initialized           = false;
}

/* ==========================================================================
 * 1. ASI_AGX_OP_GET_PARAMS
 * ========================================================================== */

static asi_agx_status_t agx_drm_op_get_params(agx_drm_bridge_t *bridge,
                                              void *payload,
                                              uint32_t payload_size) {
    if (payload_size < sizeof(uint64_t)) {
        return ASI_AGX_ERR_BUFFER_TOO_SMALL;
    }

    const agx_hw_profile_t *p = bridge->profile;
    asi_agx_params_global_t out;
    agx_drm_zero(&out, sizeof(out));

    uint64_t feats = ASI_AGX_FEAT_SOFT_FAULTS;
    if (agx_hw_profile_has_cap(p, AGX_CAP_SUPPORTS_64KB_PAGES)) {
        feats |= ASI_AGX_FEAT_SUPPORTS_64KB_PAGES;
    }
    if (agx_hw_profile_has_cap(p, AGX_CAP_UAT_LARGE_PAGES)) {
        feats |= ASI_AGX_FEAT_SUPPORTS_LARGE_UAT;
    }
    if (agx_hw_profile_has_cap(p, AGX_CAP_COHERENT_UNIFIED_MEM)) {
        feats |= ASI_AGX_FEAT_COHERENT_UNIFIED_MEM;
    }
    if (agx_hw_profile_has_cap(p, AGX_CAP_64BIT_ATOMICS)) {
        feats |= ASI_AGX_FEAT_64BIT_ATOMICS;
    }
    if (agx_hw_profile_has_cap(p, AGX_CAP_HW_RAYTRACING)) {
        feats |= ASI_AGX_FEAT_HW_RAYTRACING;
    }
    if (agx_hw_profile_has_cap(p, AGX_CAP_MESH_SHADERS)) {
        feats |= ASI_AGX_FEAT_MESH_SHADERS;
    }
    if (agx_hw_profile_has_cap(p, AGX_CAP_DYNAMIC_CACHING)) {
        feats |= ASI_AGX_FEAT_DYNAMIC_CACHING;
    }

    out.features                    = feats;
    out.gpu_generation              = (uint32_t)p->generation;
    out.gpu_variant                 = (uint32_t)p->variant;
    out.gpu_revision                = 0x00u; /* A0 baseline BCD */
    out.chip_id                     = p->chip_id;
    out.num_dies                    = (p->num_clusters > 4u) ? 2u : 1u;
    out.num_clusters_total          = p->num_clusters;
    out.num_cores_per_cluster       = p->cores_per_cluster;
    out.max_frequency_khz           = p->power.turbo_freq_mhz * 1000u;
    out.vm_page_size                = p->uat_page_size;
    out.max_commands_per_submission = ASI_AGX_MAX_COMMANDS_LIMIT;
    out.vm_user_start               = AGX_DRM_USER_VA_START;
    out.vm_user_end                 = agx_drm_va_limit(p);
    out.vm_kernel_min_size          = AGX_DRM_KERNEL_VA_MIN_SIZE;
    out.timestamp_frequency_hz      = ASI_AGX_TIMESTAMP_FREQ_HZ;
    out.max_attachments             = ASI_AGX_MAX_ATTACHMENTS;
    out.max_gpu_cores               = p->max_gpu_cores;
    out.uat_va_bits                 = p->uat_va_bits;
    out.uat_pa_bits                 = p->uat_pa_bits;

    /* Populate per-cluster enabled core bitmasks matching Mesa's core_masks[] */
    uint32_t remaining = p->max_gpu_cores;
    const uint32_t clusters = (p->num_clusters <= ASI_AGX_MAX_CLUSTERS)
                                  ? p->num_clusters
                                  : ASI_AGX_MAX_CLUSTERS;
    for (uint32_t c = 0u; c < clusters; ++c) {
        uint32_t active = (remaining >= p->cores_per_cluster)
                              ? p->cores_per_cluster
                              : remaining;
        if (active >= 64u) {
            out.core_masks[c] = UINT64_MAX;
        } else if (active > 0u) {
            out.core_masks[c] = (1ULL << active) - 1ULL;
        }
        remaining -= active;
    }

    const size_t copy_bytes = (payload_size < sizeof(out))
                                  ? (size_t)payload_size
                                  : sizeof(out);
    agx_drm_copy(payload, &out, copy_bytes);
    return ASI_AGX_OK;
}

/* ==========================================================================
 * 2. ASI_AGX_OP_VM_CREATE / ASI_AGX_OP_VM_DESTROY
 * ========================================================================== */

static asi_agx_status_t agx_drm_op_vm_create(agx_drm_bridge_t *bridge,
                                             asi_agx_vm_create_t *req) {
    const uint64_t user_start = AGX_DRM_USER_VA_START;
    const uint64_t user_end   = agx_drm_va_limit(bridge->profile);
    uint64_t kstart = req->kernel_start;
    uint64_t kend   = req->kernel_end;

    if (kstart == 0ULL && kend == 0ULL) {
        kstart = user_end - AGX_DRM_KERNEL_VA_MIN_SIZE;
        kend   = user_end;
    } else {
        if (!agx_drm_is_aligned_u64(kstart, AGX_UAT_PAGE_SIZE) ||
            !agx_drm_is_aligned_u64(kend, AGX_UAT_PAGE_SIZE)) {
            return ASI_AGX_ERR_MISALIGNED;
        }
        if (kstart < user_start || kend > user_end || kend <= kstart ||
            (kend - kstart) < AGX_DRM_KERNEL_VA_MIN_SIZE) {
            return ASI_AGX_ERR_OUT_OF_RANGE;
        }
    }

    agx_drm_vm_slot_t *slot = NULL;
    uint32_t slot_idx = 0u;
    for (uint32_t i = 0u; i < AGX_DRM_MAX_VMS; ++i) {
        if (!bridge->vms[i].active) {
            slot = &bridge->vms[i];
            slot_idx = i;
            break;
        }
    }
    if (slot == NULL) {
        return ASI_AGX_ERR_NO_MEMORY;
    }

    const uint64_t ttbr_pa_base =
        (bridge->profile != NULL && bridge->profile->uat_pa_bits >= 42u)
            ? 0x10070000000ULL
            : 0x70000000ULL;
    const uint64_t ttbr0_pa = ttbr_pa_base + (uint64_t)(slot_idx + 1u) * AGX_UAT_PAGE_SIZE;
    const uint64_t ttbr1_pa = ttbr_pa_base + 0x100000ULL;
    uint32_t asid = 0u;
    agx_uat_status_t uat_st = agx_uat_ctx_alloc(
        bridge->uat_ctx_mgr, req->owner_pid, ttbr0_pa, ttbr1_pa, &asid);
    if (uat_st != AGX_UAT_OK) {
        return (uat_st == AGX_UAT_ERR_CONTEXT_EXHAUSTED)
                   ? ASI_AGX_ERR_NO_MEMORY
                   : ASI_AGX_ERR_INVALID_ARG;
    }

    const uint32_t vm_id = agx_drm_next_vm_id(bridge);
    if (vm_id == 0u) {
        (void)agx_uat_ctx_release(bridge->uat_ctx_mgr, asid);
        return ASI_AGX_ERR_NO_MEMORY;
    }

    agx_drm_zero(slot, sizeof(*slot));
    slot->active       = true;
    slot->vm_id        = vm_id;
    slot->uat_asid     = asid;
    slot->owner_pid    = req->owner_pid;
    slot->user_start   = user_start;
    slot->user_end     = user_end;
    slot->kernel_start = kstart;
    slot->kernel_end   = kend;

    req->kernel_start = kstart;
    req->kernel_end   = kend;
    req->vm_id        = slot->vm_id;
    req->uat_asid     = slot->uat_asid;

    bridge->stats.vms_created++;
    bridge->stats.active_vms++;
    return ASI_AGX_OK;
}

static asi_agx_status_t agx_drm_op_vm_destroy(agx_drm_bridge_t *bridge,
                                              const asi_agx_vm_destroy_t *req) {
    if (req->pad != 0u) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    agx_drm_vm_slot_t *vm = agx_drm_find_vm(bridge, req->vm_id);
    if (vm == NULL) {
        return ASI_AGX_ERR_INVALID_HANDLE;
    }
    if (vm->queue_refcount > 0u) {
        return ASI_AGX_ERR_BUSY;
    }

    /* Release remaining bindings & decrement BO bind counts */
    for (uint32_t i = 0u; i < AGX_DRM_MAX_VM_BINDINGS; ++i) {
        if (vm->bindings[i].active) {
            agx_drm_bo_slot_t *bo = agx_drm_find_bo(bridge, vm->bindings[i].bo_handle);
            if (bo != NULL && bo->bind_count > 0u) {
                bo->bind_count--;
            }
            vm->bindings[i].active = false;
        }
    }
    vm->binding_count = 0u;

    /* Flush ASID TLBI and release leaf tables + hardware UAT context */
    uint64_t tlbi_op = 0ULL;
    (void)agx_uat_ctx_flush_asid(bridge->uat_ctx_mgr, vm->uat_asid, &tlbi_op);
    bridge->stats.tlbi_flushes_issued++;
    agx_drm_release_vm_leaves(bridge, vm->vm_id);
    (void)agx_uat_ctx_release(bridge->uat_ctx_mgr, vm->uat_asid);

    vm->active = false;
    if (bridge->stats.active_vms > 0u) {
        bridge->stats.active_vms--;
    }
    return ASI_AGX_OK;
}

/* ==========================================================================
 * 3. ASI_AGX_OP_BO_CREATE / ASI_AGX_OP_BO_DESTROY / ASI_AGX_OP_BO_GET_INFO
 * ========================================================================== */

static asi_agx_status_t agx_drm_op_bo_create(agx_drm_bridge_t *bridge,
                                             asi_agx_bo_create_t *req) {
    if (req->size == 0ULL || req->size > AGX_DRM_MAX_BO_SIZE) {
        return ASI_AGX_ERR_OUT_OF_RANGE;
    }
    if ((req->flags & ~ASI_AGX_BO_FLAGS_VALID_MASK) != 0u) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    if ((req->flags & ASI_AGX_BO_FLAG_VM_PRIVATE) != 0u) {
        if (agx_drm_find_vm(bridge, req->vm_id) == NULL) {
            return ASI_AGX_ERR_INVALID_HANDLE;
        }
    } else if (req->vm_id != 0u) {
        return ASI_AGX_ERR_INVALID_ARG;
    }

    const uint64_t aligned_size = agx_drm_align_up_u64(req->size, AGX_UAT_PAGE_SIZE);
    if (aligned_size == 0ULL || aligned_size > AGX_DRM_MAX_BO_SIZE) {
        return ASI_AGX_ERR_OUT_OF_RANGE;
    }

    uint32_t page_granule = (uint32_t)AGX_UAT_PAGE_SIZE;
    if (aligned_size >= AGX_UAT_CONTIG_2MB_SIZE) {
        page_granule = (uint32_t)AGX_UAT_CONTIG_2MB_SIZE;
    } else if (aligned_size >= AGX_WDDM_64KB_SIZE) {
        page_granule = (uint32_t)AGX_WDDM_64KB_SIZE;
    }

    agx_drm_bo_slot_t *slot = NULL;
    for (uint32_t i = 0u; i < AGX_DRM_MAX_BOS; ++i) {
        if (!bridge->bos[i].active) {
            slot = &bridge->bos[i];
            break;
        }
    }
    if (slot == NULL) {
        return ASI_AGX_ERR_NO_MEMORY;
    }

    /* Security: untrusted user-mode escapes MUST NOT select arbitrary backing PAs */
    if (req->phys_addr_hint != 0ULL) {
        return ASI_AGX_ERR_PERMISSION;
    }

    const uint64_t pa_limit = agx_drm_pa_limit(bridge->profile);
    uint64_t phys_addr = 0ULL;
    bool platform_backed = false;

    if (bridge->platform.alloc_bo_pages != NULL) {
        if (!bridge->platform.alloc_bo_pages(bridge->platform.ctx,
                                             aligned_size,
                                             page_granule,
                                             &phys_addr) ||
            phys_addr == 0ULL ||
            !agx_drm_is_aligned_u64(phys_addr, AGX_UAT_PAGE_SIZE) ||
            phys_addr >= pa_limit ||
            aligned_size > pa_limit - phys_addr) {
            return ASI_AGX_ERR_NO_MEMORY;
        }
        platform_backed = true;
    } else {
        uint64_t cand = agx_drm_align_up_u64(bridge->next_bo_phys_addr,
                                             (uint64_t)page_granule);
        if (cand == 0ULL || cand >= pa_limit || aligned_size > pa_limit - cand) {
            return ASI_AGX_ERR_NO_MEMORY;
        }
        phys_addr = cand;
        bridge->next_bo_phys_addr = cand + aligned_size;
    }

    if (bridge->next_mmap_offset > UINT64_MAX - aligned_size) {
        if (platform_backed && bridge->platform.free_bo_pages != NULL) {
            bridge->platform.free_bo_pages(bridge->platform.ctx, phys_addr, aligned_size);
        }
        return ASI_AGX_ERR_NO_MEMORY;
    }

    const uint32_t bo_handle = agx_drm_next_bo_handle(bridge);
    if (bo_handle == 0u) {
        if (platform_backed && bridge->platform.free_bo_pages != NULL) {
            bridge->platform.free_bo_pages(bridge->platform.ctx, phys_addr, aligned_size);
        }
        return ASI_AGX_ERR_NO_MEMORY;
    }

    agx_drm_zero(slot, sizeof(*slot));
    slot->active          = true;
    slot->platform_backed = platform_backed;
    slot->bo_handle       = bo_handle;
    slot->flags           = req->flags;
    slot->owner_vm_id     = ((req->flags & ASI_AGX_BO_FLAG_VM_PRIVATE) != 0u)
                                ? req->vm_id
                                : 0u;
    slot->page_size       = page_granule;
    slot->size            = aligned_size;
    slot->phys_addr       = phys_addr;
    slot->mmap_offset     = bridge->next_mmap_offset;
    bridge->next_mmap_offset += aligned_size;

    req->size      = aligned_size;
    req->bo_handle = slot->bo_handle;
    req->page_size = slot->page_size;
    req->phys_addr = slot->phys_addr;

    bridge->stats.bos_created++;
    bridge->stats.active_bos++;
    return ASI_AGX_OK;
}

static asi_agx_status_t agx_drm_op_bo_destroy(agx_drm_bridge_t *bridge,
                                              const asi_agx_bo_destroy_t *req) {
    if (req->pad != 0u) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    agx_drm_bo_slot_t *bo = agx_drm_find_bo(bridge, req->bo_handle);
    if (bo == NULL) {
        return ASI_AGX_ERR_INVALID_HANDLE;
    }
    if (bo->bind_count > 0u) {
        return ASI_AGX_ERR_BUSY;
    }

    if (bo->platform_backed && bridge->platform.free_bo_pages != NULL) {
        bridge->platform.free_bo_pages(bridge->platform.ctx, bo->phys_addr, bo->size);
    }

    bo->active = false;
    if (bridge->stats.active_bos > 0u) {
        bridge->stats.active_bos--;
    }
    return ASI_AGX_OK;
}

static asi_agx_status_t agx_drm_op_bo_get_info(agx_drm_bridge_t *bridge,
                                               asi_agx_bo_get_info_t *req) {
    const agx_drm_bo_slot_t *bo = agx_drm_find_bo(bridge, req->bo_handle);
    if (bo == NULL) {
        return ASI_AGX_ERR_INVALID_HANDLE;
    }
    req->flags       = bo->flags;
    req->size        = bo->size;
    req->phys_addr   = bo->phys_addr;
    req->mmap_offset = bo->mmap_offset;
    req->vm_id       = bo->owner_vm_id;
    req->bind_count  = bo->bind_count;
    return ASI_AGX_OK;
}

/* ==========================================================================
 * 4. ASI_AGX_OP_VM_BIND (Zero-Copy Coherent UAT Packer + Batched TLBI)
 * ========================================================================== */

static asi_agx_status_t agx_drm_validate_bind_op(agx_drm_bridge_t *bridge,
                                                 const agx_drm_vm_slot_t *vm,
                                                 const asi_agx_vm_bind_op_t *op) {
    if ((op->flags & ~ASI_AGX_BIND_FLAGS_VALID_MASK) != 0u) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    if (op->range == 0ULL) {
        return ASI_AGX_ERR_OUT_OF_RANGE;
    }
    if (!agx_drm_is_aligned_u64(op->gpu_va, AGX_UAT_PAGE_SIZE) ||
        !agx_drm_is_aligned_u64(op->range, AGX_UAT_PAGE_SIZE) ||
        !agx_drm_is_aligned_u64(op->bo_offset, AGX_UAT_PAGE_SIZE)) {
        return ASI_AGX_ERR_MISALIGNED;
    }
    if (op->gpu_va < vm->user_start || op->gpu_va >= vm->user_end ||
        op->range > vm->user_end - op->gpu_va) {
        return ASI_AGX_ERR_OUT_OF_RANGE;
    }
    if (agx_drm_ranges_overlap(op->gpu_va, op->gpu_va + op->range,
                               vm->kernel_start, vm->kernel_end)) {
        return ASI_AGX_ERR_PERMISSION;
    }

    const bool is_unbind = (op->flags & ASI_AGX_BIND_UNBIND) != 0u;
    if (is_unbind) {
        if ((op->flags & ~ASI_AGX_BIND_UNBIND) != 0u ||
            op->bo_handle != 0u || op->bo_offset != 0ULL) {
            return ASI_AGX_ERR_INVALID_ARG;
        }
        return ASI_AGX_OK;
    }

    if ((op->flags & (ASI_AGX_BIND_READ | ASI_AGX_BIND_WRITE)) == 0u) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    const agx_drm_bo_slot_t *bo = agx_drm_find_bo(bridge, op->bo_handle);
    if (bo == NULL) {
        return ASI_AGX_ERR_INVALID_HANDLE;
    }
    if ((bo->flags & ASI_AGX_BO_FLAG_VM_PRIVATE) != 0u &&
        bo->owner_vm_id != vm->vm_id) {
        return ASI_AGX_ERR_PERMISSION;
    }

    if ((op->flags & ASI_AGX_BIND_SINGLE_PAGE) != 0u) {
        if (op->range > AGX_DRM_MAX_BO_SIZE) {
            return ASI_AGX_ERR_OUT_OF_RANGE;
        }
        if (op->bo_offset >= bo->size || AGX_UAT_PAGE_SIZE > bo->size - op->bo_offset) {
            return ASI_AGX_ERR_OUT_OF_RANGE;
        }
    } else {
        if (op->bo_offset >= bo->size || op->range > bo->size - op->bo_offset) {
            return ASI_AGX_ERR_OUT_OF_RANGE;
        }
    }
    return ASI_AGX_OK;
}

typedef struct agx_drm_sim_range {
    bool     active;
    uint64_t gpu_va;
    uint64_t range;
} agx_drm_sim_range_t;

static asi_agx_status_t agx_drm_precheck_bind_batch(const agx_drm_bridge_t *bridge,
                                                    const agx_drm_vm_slot_t *vm,
                                                    const asi_agx_vm_bind_t *req) {
    /* 1. Pre-check UAT 32 MiB leaf pool capacity across all non-unbind ops */
    if (bridge->leaf_pool != NULL && bridge->leaf_pool_count > 0u) {
        uint64_t planned_leaves[AGX_DRM_MAX_VMS];
        uint32_t planned_count = 0u;
        uint32_t free_leaves   = 0u;

        for (uint32_t i = 0u; i < bridge->leaf_pool_count; ++i) {
            if (bridge->leaf_owner_vm[i] == vm->vm_id) {
                planned_leaves[planned_count++] = bridge->leaf_pool[i].base_gpu_va;
            } else if (bridge->leaf_owner_vm[i] == 0u) {
                free_leaves++;
            }
        }

        for (uint32_t i = 0u; i < req->num_binds; ++i) {
            const asi_agx_vm_bind_op_t *op = &req->ops[i];
            if ((op->flags & ASI_AGX_BIND_UNBIND) != 0u) {
                continue;
            }
            uint64_t cur_va = op->gpu_va;
            uint64_t rem    = op->range;
            while (rem > 0ULL) {
                const uint64_t leaf_base = cur_va & ~(AGX_UAT_LEAF_SPAN_BYTES - 1ULL);
                const uint64_t leaf_rem  = AGX_UAT_LEAF_SPAN_BYTES - (cur_va - leaf_base);
                const uint64_t chunk     = (rem < leaf_rem) ? rem : leaf_rem;

                bool found = false;
                for (uint32_t k = 0u; k < planned_count; ++k) {
                    if (planned_leaves[k] == leaf_base) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    if (free_leaves == 0u || planned_count >= AGX_DRM_MAX_VMS) {
                        return ASI_AGX_ERR_NO_MEMORY;
                    }
                    free_leaves--;
                    planned_leaves[planned_count++] = leaf_base;
                }

                cur_va += chunk;
                rem    -= chunk;
            }
        }
    }

    /* 2. Simulate binding-slot count (including partial-overlap splits) */
    agx_drm_sim_range_t sim[AGX_DRM_MAX_VM_BINDINGS];
    uint32_t sim_active = 0u;
    for (uint32_t i = 0u; i < AGX_DRM_MAX_VM_BINDINGS; ++i) {
        sim[i].active = vm->bindings[i].active;
        sim[i].gpu_va = vm->bindings[i].gpu_va;
        sim[i].range  = vm->bindings[i].range;
        if (sim[i].active) {
            sim_active++;
        }
    }

    for (uint32_t op_idx = 0u; op_idx < req->num_binds; ++op_idx) {
        const asi_agx_vm_bind_op_t *op = &req->ops[op_idx];
        const bool is_unbind = (op->flags & ASI_AGX_BIND_UNBIND) != 0u;
        const uint64_t va_start = op->gpu_va;
        const uint64_t va_end   = op->gpu_va + op->range;

        for (uint32_t i = 0u; i < AGX_DRM_MAX_VM_BINDINGS; ++i) {
            if (!sim[i].active) {
                continue;
            }
            const uint64_t b_start = sim[i].gpu_va;
            const uint64_t b_end   = sim[i].gpu_va + sim[i].range;
            if (!agx_drm_ranges_overlap(b_start, b_end, va_start, va_end)) {
                continue;
            }
            const bool has_left  = (b_start < va_start);
            const bool has_right = (b_end > va_end);
            if (!has_left && !has_right) {
                sim[i].active = false;
                if (sim_active > 0u) {
                    sim_active--;
                }
            } else if (has_left && !has_right) {
                sim[i].range = va_start - b_start;
            } else if (!has_left && has_right) {
                sim[i].gpu_va = va_end;
                sim[i].range  = b_end - va_end;
            } else {
                /* Splitting one live binding into left + right requires 1 extra slot */
                if (sim_active >= AGX_DRM_MAX_VM_BINDINGS) {
                    return ASI_AGX_ERR_NO_MEMORY;
                }
                sim[i].range = va_start - b_start;
                bool placed = false;
                for (uint32_t j = 0u; j < AGX_DRM_MAX_VM_BINDINGS; ++j) {
                    if (!sim[j].active) {
                        sim[j].active = true;
                        sim[j].gpu_va = va_end;
                        sim[j].range  = b_end - va_end;
                        sim_active++;
                        placed = true;
                        break;
                    }
                }
                if (!placed) {
                    return ASI_AGX_ERR_NO_MEMORY;
                }
            }
        }

        if (!is_unbind) {
            if (sim_active >= AGX_DRM_MAX_VM_BINDINGS) {
                return ASI_AGX_ERR_NO_MEMORY;
            }
            bool placed = false;
            for (uint32_t j = 0u; j < AGX_DRM_MAX_VM_BINDINGS; ++j) {
                if (!sim[j].active) {
                    sim[j].active = true;
                    sim[j].gpu_va = va_start;
                    sim[j].range  = op->range;
                    sim_active++;
                    placed = true;
                    break;
                }
            }
            if (!placed) {
                return ASI_AGX_ERR_NO_MEMORY;
            }
        }
    }

    return ASI_AGX_OK;
}

static bool agx_drm_remove_overlapping_bindings(agx_drm_bridge_t *bridge,
                                                agx_drm_vm_slot_t *vm,
                                                uint64_t va_start,
                                                uint64_t va_end) {
    /* Snapshot upper bound so newly split right-tail slots aren't re-processed */
    for (uint32_t i = 0u; i < AGX_DRM_MAX_VM_BINDINGS; ++i) {
        agx_drm_vm_binding_t *b = &vm->bindings[i];
        if (!b->active) {
            continue;
        }
        const uint64_t b_start = b->gpu_va;
        const uint64_t b_end   = b->gpu_va + b->range;
        if (!agx_drm_ranges_overlap(b_start, b_end, va_start, va_end)) {
            continue;
        }

        const bool has_left    = (b_start < va_start);
        const bool has_right   = (b_end > va_end);
        const bool single_page = (b->flags & ASI_AGX_BIND_SINGLE_PAGE) != 0u;

        if (!has_left && !has_right) {
            /* Fully covered: remove binding and release BO reference */
            agx_drm_bo_slot_t *bo = agx_drm_find_bo(bridge, b->bo_handle);
            if (bo != NULL && bo->bind_count > 0u) {
                bo->bind_count--;
            }
            b->active = false;
            if (vm->binding_count > 0u) {
                vm->binding_count--;
            }
        } else if (has_left && !has_right) {
            /* Preserve left tail [b_start, va_start); BO remains bound (count unchanged) */
            b->range = va_start - b_start;
        } else if (!has_left && has_right) {
            /* Preserve right tail [va_end, b_end); BO remains bound (count unchanged) */
            if (!single_page) {
                b->bo_offset += (va_end - b_start);
            }
            b->gpu_va = va_end;
            b->range  = b_end - va_end;
        } else {
            /* Split into left [b_start, va_start) + right [va_end, b_end) to prevent UAF */
            agx_drm_vm_binding_t right_b = *b;
            if (!single_page) {
                right_b.bo_offset += (va_end - b_start);
            }
            right_b.gpu_va = va_end;
            right_b.range  = b_end - va_end;

            uint32_t free_idx = AGX_DRM_MAX_VM_BINDINGS;
            for (uint32_t j = 0u; j < AGX_DRM_MAX_VM_BINDINGS; ++j) {
                if (!vm->bindings[j].active) {
                    free_idx = j;
                    break;
                }
            }
            if (free_idx == AGX_DRM_MAX_VM_BINDINGS) {
                return false;
            }
            b->range = va_start - b_start;
            vm->bindings[free_idx] = right_b;
            vm->binding_count++;
            agx_drm_bo_slot_t *bo = agx_drm_find_bo(bridge, b->bo_handle);
            if (bo != NULL) {
                bo->bind_count++;
            }
        }
    }
    return true;
}

static bool agx_drm_record_binding(agx_drm_vm_slot_t *vm,
                                   const asi_agx_vm_bind_op_t *op) {
    for (uint32_t i = 0u; i < AGX_DRM_MAX_VM_BINDINGS; ++i) {
        if (!vm->bindings[i].active) {
            vm->bindings[i].active    = true;
            vm->bindings[i].bo_handle = op->bo_handle;
            vm->bindings[i].bo_offset = op->bo_offset;
            vm->bindings[i].gpu_va    = op->gpu_va;
            vm->bindings[i].range     = op->range;
            vm->bindings[i].flags     = op->flags;
            vm->binding_count++;
            return true;
        }
    }
    return false;
}

static asi_agx_status_t agx_drm_op_vm_bind(agx_drm_bridge_t *bridge,
                                           asi_agx_vm_bind_t *req) {
    agx_drm_vm_slot_t *vm = agx_drm_find_vm(bridge, req->vm_id);
    if (vm == NULL) {
        return ASI_AGX_ERR_INVALID_HANDLE;
    }
    if (req->num_binds == 0u || req->num_binds > ASI_AGX_MAX_BINDS_PER_OP) {
        return ASI_AGX_ERR_INVALID_ARG;
    }

    /* Pass 1: strictly validate every bind op, leaf capacity, and slot capacity atomically */
    for (uint32_t i = 0u; i < req->num_binds; ++i) {
        asi_agx_status_t st = agx_drm_validate_bind_op(bridge, vm, &req->ops[i]);
        if (st != ASI_AGX_OK) {
            return st;
        }
    }
    asi_agx_status_t cap_st = agx_drm_precheck_bind_batch(bridge, vm, req);
    if (cap_st != ASI_AGX_OK) {
        return cap_st;
    }

    uint32_t total_written  = 0u;
    uint32_t total_2mb      = 0u;
    uint32_t total_64k      = 0u;

    agx_uat_tlbi_batch_t tlbi_batch;
    agx_uat_tlbi_batch_begin(&tlbi_batch);

    /* Pass 2: execute binds/unbinds through core/agx_uat_packer.c */
    for (uint32_t i = 0u; i < req->num_binds; ++i) {
        const asi_agx_vm_bind_op_t *op = &req->ops[i];
        const bool is_unbind    = (op->flags & ASI_AGX_BIND_UNBIND) != 0u;
        const bool is_writable  = (op->flags & ASI_AGX_BIND_WRITE) != 0u;
        const bool single_page  = (op->flags & ASI_AGX_BIND_SINGLE_PAGE) != 0u;

        if (!agx_drm_remove_overlapping_bindings(bridge, vm, op->gpu_va, op->gpu_va + op->range)) {
            return ASI_AGX_ERR_NO_MEMORY;
        }

        agx_drm_bo_slot_t *bo = is_unbind ? NULL : agx_drm_find_bo(bridge, op->bo_handle);
        if (!is_unbind) {
            if (!agx_drm_record_binding(vm, op)) {
                return ASI_AGX_ERR_NO_MEMORY;
            }
            bo->bind_count++;
        }

        if (is_unbind) {
            /* O(leaf_pool_count) unbind: only touch allocated VM leaves overlapping [va, va+range) */
            if (bridge->leaf_pool != NULL && bridge->leaf_pool_count > 0u) {
                const uint64_t op_start = op->gpu_va;
                const uint64_t op_end   = op->gpu_va + op->range;
                for (uint32_t l = 0u; l < bridge->leaf_pool_count; ++l) {
                    if (bridge->leaf_owner_vm[l] != vm->vm_id) {
                        continue;
                    }
                    agx_uat_leaf_table_t *leaf = &bridge->leaf_pool[l];
                    const uint64_t l_start = leaf->base_gpu_va;
                    const uint64_t l_end   = l_start + AGX_UAT_LEAF_SPAN_BYTES;
                    if (!agx_drm_ranges_overlap(l_start, l_end, op_start, op_end)) {
                        continue;
                    }
                    const uint64_t clip_s = (op_start > l_start) ? op_start : l_start;
                    const uint64_t clip_e = (op_end < l_end) ? op_end : l_end;
                    const uint32_t start_group =
                        (uint32_t)((clip_s - l_start) / AGX_UAT_PAGE_SIZE);
                    const uint32_t uat_pages =
                        (uint32_t)((clip_e - clip_s) / AGX_UAT_PAGE_SIZE);
                    agx_uat_packer_diag_t diag;
                    (void)agx_uat_unmap_range(leaf,
                                              start_group * AGX_SUBPAGES_PER_UAT_PAGE,
                                              uat_pages * AGX_SUBPAGES_PER_UAT_PAGE,
                                              &diag);
                    total_written += diag.uat_entries_written;
                }
            }
        } else {
            uint64_t cur_va  = op->gpu_va;
            uint64_t rem     = op->range;
            uint64_t cur_off = op->bo_offset;

            while (rem > 0ULL) {
                const uint64_t leaf_base = cur_va & ~(AGX_UAT_LEAF_SPAN_BYTES - 1ULL);
                const uint64_t leaf_off  = cur_va - leaf_base;
                const uint64_t leaf_rem  = AGX_UAT_LEAF_SPAN_BYTES - leaf_off;
                const uint64_t chunk     = (rem < leaf_rem) ? rem : leaf_rem;

                const uint32_t start_group = (uint32_t)(leaf_off / AGX_UAT_PAGE_SIZE);
                const uint32_t uat_pages   = (uint32_t)(chunk / AGX_UAT_PAGE_SIZE);

                agx_uat_leaf_table_t *leaf = agx_drm_find_or_alloc_leaf(
                    bridge, vm, leaf_base, true);

                if (leaf != NULL) {
                    if (single_page) {
                        const uint64_t single_pa = bo->phys_addr + op->bo_offset;
                        for (uint32_t p = 0u; p < uat_pages; ++p) {
                            agx_uat_packer_diag_t diag;
                            if (agx_uat_map_unified_zerocopy(leaf,
                                                             start_group + p,
                                                             1u,
                                                             single_pa,
                                                             0u,
                                                             is_writable,
                                                             &diag) != AGX_UAT_OK) {
                                return ASI_AGX_ERR_HW_FAULT;
                            }
                            total_written += diag.uat_entries_written;
                        }
                    } else {
                        agx_uat_packer_diag_t diag;
                        if (agx_uat_map_unified_zerocopy(leaf,
                                                         start_group,
                                                         uat_pages,
                                                         bo->phys_addr + cur_off,
                                                         0u,
                                                         is_writable,
                                                         &diag) != AGX_UAT_OK) {
                            return ASI_AGX_ERR_HW_FAULT;
                        }
                        total_written += diag.uat_entries_written;
                        total_2mb     += diag.contiguous_2mb_blocks;
                        total_64k     += diag.fastpath_64k_batches;
                    }
                } else if (bridge->leaf_pool != NULL) {
                    return ASI_AGX_ERR_NO_MEMORY;
                } else {
                    total_written += uat_pages;
                }

                cur_va += chunk;
                rem    -= chunk;
                if (!single_page) {
                    cur_off += chunk;
                }
            }
        }

        (void)agx_uat_tlbi_batch_mark(&tlbi_batch, vm->uat_asid);
        bridge->stats.bind_ops_processed++;
    }

    /* Commit ONE coalesced TLBI ASIDE1OS for this VM across all ops in the batch */
    uint32_t flushed_asids[1] = { 0u };
    uint64_t flushed_ops[1]   = { 0ULL };
    uint32_t flushed_count    = 0u;
    (void)agx_uat_tlbi_batch_commit(bridge->uat_ctx_mgr,
                                    &tlbi_batch,
                                    flushed_asids,
                                    flushed_ops,
                                    1u,
                                    &flushed_count);

    if (flushed_count > 0u &&
        bridge->fw_queue->channels[AGX_FW_CHAN_FWCTRL].initialized) {
        (void)agx_fw_submit_fwctrl(bridge->fw_queue,
                                   AGX_FWCTRL_OP_INVALIDATE_UAT,
                                   vm->uat_asid,
                                   1u,
                                   flushed_ops[0],
                                   NULL);
    }

    req->uat_entries_written  = total_written;
    req->tlbi_flushes_issued  = flushed_count;
    req->contig_2mb_blocks    = total_2mb;
    req->fastpath_64k_batches = total_64k;
    bridge->stats.tlbi_flushes_issued += flushed_count;
    return ASI_AGX_OK;
}

/* ==========================================================================
 * 5. ASI_AGX_OP_QUEUE_CREATE / ASI_AGX_OP_QUEUE_DESTROY
 * ========================================================================== */

static asi_agx_status_t agx_drm_op_queue_create(agx_drm_bridge_t *bridge,
                                                asi_agx_queue_create_t *req) {
    if ((req->flags & ~ASI_AGX_QUEUE_CAP_ALL) != 0u) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    if (req->priority > (uint32_t)ASI_AGX_PRIORITY_REALTIME) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    agx_drm_vm_slot_t *vm = agx_drm_find_vm(bridge, req->vm_id);
    if (vm == NULL) {
        return ASI_AGX_ERR_INVALID_HANDLE;
    }
    if (req->usc_exec_base != 0ULL) {
        if (!agx_drm_is_aligned_u64(req->usc_exec_base, AGX_UAT_PAGE_SIZE)) {
            return ASI_AGX_ERR_MISALIGNED;
        }
        if (req->usc_exec_base < vm->user_start ||
            req->usc_exec_base >= vm->user_end) {
            return ASI_AGX_ERR_OUT_OF_RANGE;
        }
        if (req->usc_exec_base >= vm->kernel_start &&
            req->usc_exec_base < vm->kernel_end) {
            return ASI_AGX_ERR_PERMISSION;
        }
    }

    agx_drm_queue_slot_t *slot = NULL;
    for (uint32_t i = 0u; i < AGX_DRM_MAX_QUEUES; ++i) {
        if (!bridge->queues[i].active) {
            slot = &bridge->queues[i];
            break;
        }
    }
    if (slot == NULL) {
        return ASI_AGX_ERR_NO_MEMORY;
    }

    const uint32_t queue_id = agx_drm_next_queue_id(bridge);
    if (queue_id == 0u) {
        return ASI_AGX_ERR_NO_MEMORY;
    }

    agx_drm_zero(slot, sizeof(*slot));
    slot->active        = true;
    slot->queue_id      = queue_id;
    slot->vm_id         = vm->vm_id;
    slot->uat_asid      = vm->uat_asid;
    slot->priority      = req->priority;
    slot->caps          = (req->flags != 0u) ? req->flags : ASI_AGX_QUEUE_CAP_ALL;
    slot->usc_exec_base = req->usc_exec_base;

    vm->queue_refcount++;
    req->queue_id = slot->queue_id;
    bridge->stats.active_queues++;
    return ASI_AGX_OK;
}

static asi_agx_status_t agx_drm_op_queue_destroy(agx_drm_bridge_t *bridge,
                                                 const asi_agx_queue_destroy_t *req) {
    if (req->pad != 0u) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    agx_drm_queue_slot_t *q = agx_drm_find_queue(bridge, req->queue_id);
    if (q == NULL) {
        return ASI_AGX_ERR_INVALID_HANDLE;
    }
    agx_drm_vm_slot_t *vm = agx_drm_find_vm(bridge, q->vm_id);
    if (vm != NULL && vm->queue_refcount > 0u) {
        vm->queue_refcount--;
    }

    q->active = false;
    if (bridge->stats.active_queues > 0u) {
        bridge->stats.active_queues--;
    }
    return ASI_AGX_OK;
}

/* ==========================================================================
 * 6. ASI_AGX_OP_SUBMIT (Batched TA/3D/Compute/Blit + TVB + P-max Turbo)
 * ========================================================================== */

static uint32_t agx_drm_cmd_required_cap(uint32_t cmd_kind) {
    switch (cmd_kind) {
        case ASI_AGX_CMD_RENDER_TA_3D:
        case ASI_AGX_CMD_TA_ONLY:
        case ASI_AGX_CMD_3D_ONLY:
            return ASI_AGX_QUEUE_CAP_RENDER;
        case ASI_AGX_CMD_COMPUTE:
            return ASI_AGX_QUEUE_CAP_COMPUTE;
        case ASI_AGX_CMD_BLIT:
            return ASI_AGX_QUEUE_CAP_BLIT;
        default:
            return 0u;
    }
}

static asi_agx_status_t agx_drm_fw_status_to_asi(agx_fw_status_t st) {
    switch (st) {
        case AGX_FW_OK:                   return ASI_AGX_OK;
        case AGX_FW_ERR_INVALID_ARG:      return ASI_AGX_ERR_INVALID_ARG;
        case AGX_FW_ERR_INVALID_CHANNEL:  return ASI_AGX_ERR_INVALID_ARG;
        case AGX_FW_ERR_INVALID_CONTEXT:  return ASI_AGX_ERR_INVALID_HANDLE;
        case AGX_FW_ERR_VA_OUT_OF_RANGE:  return ASI_AGX_ERR_OUT_OF_RANGE;
        case AGX_FW_ERR_RING_FULL:        return ASI_AGX_ERR_BUSY;
        case AGX_FW_ERR_INFLIGHT_FULL:    return ASI_AGX_ERR_BUSY;
        case AGX_FW_ERR_HUNG_OR_RESETTING:return ASI_AGX_ERR_BUSY;
        case AGX_FW_ERR_ADAPTER_REMOVED:  return ASI_AGX_ERR_HW_FAULT;
        case AGX_FW_ERR_CONTEXT_BANNED:   return ASI_AGX_ERR_PERMISSION;
        default:                          return ASI_AGX_ERR_HW_FAULT;
    }
}

static asi_agx_status_t agx_drm_op_submit(agx_drm_bridge_t *bridge,
                                          asi_agx_submit_t *req,
                                          uint64_t now_ms) {
    if (req->flags != 0u) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    if (req->cmd_count == 0u || req->cmd_count > ASI_AGX_MAX_SUBMIT_CMDS ||
        req->in_sync_count > ASI_AGX_MAX_SUBMIT_SYNCS ||
        req->out_sync_count > ASI_AGX_MAX_SUBMIT_SYNCS) {
        return ASI_AGX_ERR_INVALID_ARG;
    }

    agx_drm_queue_slot_t *q = agx_drm_find_queue(bridge, req->queue_id);
    if (q == NULL) {
        return ASI_AGX_ERR_INVALID_HANDLE;
    }
    const agx_drm_vm_slot_t *vm = agx_drm_find_vm_const(bridge, q->vm_id);
    if (vm == NULL) {
        return ASI_AGX_ERR_INVALID_HANDLE;
    }

    if (bridge->fw_queue->tdr.state == AGX_TDR_FATAL_ADAPTER_REMOVED) {
        return ASI_AGX_ERR_HW_FAULT;
    }
    if (bridge->fw_queue->tdr.state != AGX_TDR_HEALTHY) {
        return ASI_AGX_ERR_BUSY;
    }
    if (agx_fw_context_is_banned(bridge->fw_queue, q->uat_asid)) {
        return ASI_AGX_ERR_PERMISSION;
    }

    /* Poll completions upfront to reclaim finished fences/TVB/binary syncobjs */
    (void)agx_fw_poll_completions(bridge->fw_queue, NULL, 0u);
    if (bridge->fw_queue->inflight_count == 0u &&
        bridge->reserved_tvb_outstanding > 0u) {
        agx_fw_tvb_release_scene(bridge->fw_queue, bridge->reserved_tvb_outstanding);
        bridge->reserved_tvb_outstanding = 0u;
    }

    /* Validate in_syncs and out_syncs before submitting any work */
    uint32_t need_new_syncobjs = 0u;
    for (uint32_t i = 0u; i < req->in_sync_count; ++i) {
        const asi_agx_sync_item_t *s = &req->in_syncs[i];
        if (s->sync_type > (uint32_t)ASI_AGX_SYNC_TIMELINE_SYNCOBJ) {
            return ASI_AGX_ERR_INVALID_ARG;
        }
        if (s->handle != 0u && agx_drm_find_syncobj(bridge, s->handle) == NULL) {
            return ASI_AGX_ERR_INVALID_HANDLE;
        }
    }
    for (uint32_t i = 0u; i < req->out_sync_count; ++i) {
        const asi_agx_sync_item_t *s = &req->out_syncs[i];
        if (s->sync_type > (uint32_t)ASI_AGX_SYNC_TIMELINE_SYNCOBJ) {
            return ASI_AGX_ERR_INVALID_ARG;
        }
        if (s->handle != 0u) {
            if (agx_drm_find_syncobj(bridge, s->handle) == NULL) {
                return ASI_AGX_ERR_INVALID_HANDLE;
            }
        } else {
            need_new_syncobjs++;
        }
    }
    if (need_new_syncobjs > agx_drm_count_available_syncobjs(bridge)) {
        return ASI_AGX_ERR_NO_MEMORY;
    }

    /* Validate every command descriptor & count required firmware packets per channel */
    uint32_t total_packets = 0u;
    uint32_t chan_packets[AGX_FW_CHAN_COUNT];
    agx_drm_zero(chan_packets, sizeof(chan_packets));
    uint32_t vdm_seen = 0u;
    uint32_t cdm_seen = 0u;
    bool has_3d_or_compute = false;

    for (uint32_t i = 0u; i < req->cmd_count; ++i) {
        const asi_agx_submit_cmd_t *c = &req->cmds[i];
        if (c->pad != 0u) {
            return ASI_AGX_ERR_INVALID_ARG;
        }
        const uint32_t req_cap = agx_drm_cmd_required_cap(c->cmd_kind);
        if (req_cap == 0u) {
            return ASI_AGX_ERR_INVALID_ARG;
        }
        if ((q->caps & req_cap) == 0u) {
            return ASI_AGX_ERR_PERMISSION;
        }
        if (c->vdm_or_cdm_gpu_va == 0ULL || c->cmd_bytes == 0u) {
            return ASI_AGX_ERR_INVALID_ARG;
        }
        if (!agx_drm_is_aligned_u64(c->vdm_or_cdm_gpu_va, 64ULL)) {
            return ASI_AGX_ERR_MISALIGNED;
        }
        if (c->vdm_or_cdm_gpu_va < vm->user_start ||
            c->vdm_or_cdm_gpu_va >= vm->user_end ||
            (uint64_t)c->cmd_bytes > vm->user_end - c->vdm_or_cdm_gpu_va) {
            return ASI_AGX_ERR_OUT_OF_RANGE;
        }
        if (agx_drm_ranges_overlap(c->vdm_or_cdm_gpu_va,
                                   c->vdm_or_cdm_gpu_va + (uint64_t)c->cmd_bytes,
                                   vm->kernel_start, vm->kernel_end)) {
            return ASI_AGX_ERR_PERMISSION;
        }
        if (c->frag_cmd_gpu_va != 0ULL) {
            const uint32_t fbytes = (c->frag_cmd_bytes != 0u) ? c->frag_cmd_bytes : 64u;
            if (!agx_drm_is_aligned_u64(c->frag_cmd_gpu_va, 64ULL)) {
                return ASI_AGX_ERR_MISALIGNED;
            }
            if (c->frag_cmd_gpu_va < vm->user_start ||
                c->frag_cmd_gpu_va >= vm->user_end ||
                (uint64_t)fbytes > vm->user_end - c->frag_cmd_gpu_va) {
                return ASI_AGX_ERR_OUT_OF_RANGE;
            }
            if (agx_drm_ranges_overlap(c->frag_cmd_gpu_va,
                                       c->frag_cmd_gpu_va + (uint64_t)fbytes,
                                       vm->kernel_start, vm->kernel_end)) {
                return ASI_AGX_ERR_PERMISSION;
            }
        } else if (c->cmd_kind == ASI_AGX_CMD_RENDER_TA_3D && c->frag_cmd_bytes != 0u) {
            /* Joined TA+3D with frag_cmd_gpu_va==0 reuses vdm_or_cdm_gpu_va with frag_cmd_bytes */
            if ((uint64_t)c->frag_cmd_bytes > vm->user_end - c->vdm_or_cdm_gpu_va) {
                return ASI_AGX_ERR_OUT_OF_RANGE;
            }
            if (agx_drm_ranges_overlap(c->vdm_or_cdm_gpu_va,
                                       c->vdm_or_cdm_gpu_va + (uint64_t)c->frag_cmd_bytes,
                                       vm->kernel_start, vm->kernel_end)) {
                return ASI_AGX_ERR_PERMISSION;
            }
        }
        if (c->vdm_barrier != ASI_AGX_BARRIER_NONE && c->vdm_barrier > vdm_seen) {
            return ASI_AGX_ERR_OUT_OF_RANGE;
        }
        if (c->cdm_barrier != ASI_AGX_BARRIER_NONE && c->cdm_barrier > cdm_seen) {
            return ASI_AGX_ERR_OUT_OF_RANGE;
        }

        if (c->cmd_kind == ASI_AGX_CMD_RENDER_TA_3D) {
            total_packets += 2u;
            chan_packets[AGX_FW_CHAN_TA] += 1u;
            chan_packets[AGX_FW_CHAN_3D] += 1u;
            vdm_seen++;
            has_3d_or_compute = true;
        } else if (c->cmd_kind == ASI_AGX_CMD_TA_ONLY) {
            total_packets += 1u;
            chan_packets[AGX_FW_CHAN_TA] += 1u;
            vdm_seen++;
            has_3d_or_compute = true;
        } else if (c->cmd_kind == ASI_AGX_CMD_3D_ONLY) {
            total_packets += 1u;
            chan_packets[AGX_FW_CHAN_3D] += 1u;
            vdm_seen++;
            has_3d_or_compute = true;
        } else if (c->cmd_kind == ASI_AGX_CMD_COMPUTE) {
            total_packets += 1u;
            chan_packets[AGX_FW_CHAN_COMPUTE] += 1u;
            cdm_seen++;
            has_3d_or_compute = true;
        } else {
            total_packets += 1u;
            chan_packets[AGX_FW_CHAN_BLIT] += 1u;
        }
    }

    if (bridge->fw_queue->inflight_count + total_packets > AGX_FW_MAX_INFLIGHT) {
        return ASI_AGX_ERR_BUSY;
    }

    /* Pre-verify per-channel ring free capacity so mid-batch RING_FULL cannot strand packets */
    for (uint32_t ch_idx = 0u; ch_idx < (uint32_t)AGX_FW_CHAN_COUNT; ++ch_idx) {
        if (chan_packets[ch_idx] == 0u) {
            continue;
        }
        const agx_fw_channel_ring_t *ch = &bridge->fw_queue->channels[ch_idx];
        if (!ch->initialized || ch->capacity < 2u) {
            return ASI_AGX_ERR_NOT_READY;
        }
        const uint32_t used = (ch->cpu_wptr + ch->capacity - ch->gpu_done_ptr) % ch->capacity;
        const uint32_t free_slots = (ch->capacity - 1u) - used;
        if (chan_packets[ch_idx] > free_slots) {
            return ASI_AGX_ERR_BUSY;
        }
    }

    const uint64_t tick_ms = (req->submit_tick_ms != 0ULL) ? req->submit_tick_ms : now_ms;
    bridge->last_tick_ms = tick_ms;

    uint32_t vdm_stamps[ASI_AGX_MAX_SUBMIT_CMDS + 1u];
    uint32_t cdm_stamps[ASI_AGX_MAX_SUBMIT_CMDS + 1u];
    agx_drm_zero(vdm_stamps, sizeof(vdm_stamps));
    agx_drm_zero(cdm_stamps, sizeof(cdm_stamps));
    vdm_stamps[0] = q->last_vdm_stamp;
    cdm_stamps[0] = q->last_cdm_stamp;

    uint32_t vdm_idx = 0u;
    uint32_t cdm_idx = 0u;
    uint32_t submitted_pkts = 0u;
    uint32_t tvb_reserved   = 0u;
    uint64_t last_fence     = 0ULL;
    uint32_t last_stamp     = 0u;

    for (uint32_t i = 0u; i < req->cmd_count; ++i) {
        const asi_agx_submit_cmd_t *c = &req->cmds[i];

        if (c->cmd_kind == ASI_AGX_CMD_RENDER_TA_3D) {
            /* Proactive TVB parameter buffer auto-scale to prevent TBDR partial renders */
            const uint32_t w = (c->width_px != 0u) ? (uint32_t)c->width_px : 1920u;
            const uint32_t h = (c->height_px != 0u) ? (uint32_t)c->height_px : 1080u;
            const uint32_t prims = (c->estimated_primitives != 0u)
                                       ? c->estimated_primitives
                                       : 8192u;
            uint32_t blocks = 0u;
            if (agx_fw_tvb_reserve_for_scene(bridge->fw_queue, w, h, prims, &blocks) == AGX_FW_OK) {
                tvb_reserved += blocks;
                bridge->reserved_tvb_outstanding += blocks;
            }

            /* Stage TA binning packet */
            agx_fw_work_desc_t w_ta;
            agx_drm_zero(&w_ta, sizeof(w_ta));
            w_ta.channel              = AGX_FW_CHAN_TA;
            w_ta.context_id           = q->uat_asid;
            w_ta.work_cmd_gpu_va      = c->vdm_or_cdm_gpu_va;
            w_ta.work_cmd_bytes       = c->cmd_bytes;
            w_ta.wddm_monitored_fence = bridge->next_fence++;
            w_ta.flags                = AGX_FW_WORK_FLAG_DEFER_DOORBELL |
                                        AGX_FW_WORK_FLAG_PREEMPTIBLE |
                                        AGX_FW_WORK_FLAG_JOINED_TA_3D;
            if (q->submit_count == 0ULL && i == 0u) {
                w_ta.flags |= AGX_FW_WORK_FLAG_NEW_QUEUE | AGX_FW_WORK_FLAG_INIT_BM;
            }
            if (c->vdm_barrier != ASI_AGX_BARRIER_NONE && vdm_stamps[c->vdm_barrier] != 0u) {
                w_ta.flags       |= AGX_FW_WORK_FLAG_HAS_BARRIER;
                w_ta.wait_channel = AGX_FW_CHAN_3D;
                w_ta.wait_stamp   = vdm_stamps[c->vdm_barrier];
            } else if (c->cdm_barrier != ASI_AGX_BARRIER_NONE && cdm_stamps[c->cdm_barrier] != 0u) {
                w_ta.flags       |= AGX_FW_WORK_FLAG_HAS_BARRIER;
                w_ta.wait_channel = AGX_FW_CHAN_COMPUTE;
                w_ta.wait_stamp   = cdm_stamps[c->cdm_barrier];
            }
            w_ta.submit_tick_ms = tick_ms;

            agx_fw_submit_receipt_t r_ta;
            agx_fw_status_t fst = agx_fw_submit_work(bridge->fw_queue, &w_ta, &r_ta);
            if (fst != AGX_FW_OK) {
                if (blocks > 0u) {
                    agx_fw_tvb_release_scene(bridge->fw_queue, blocks);
                    bridge->reserved_tvb_outstanding -= blocks;
                }
                if (submitted_pkts > 0u) {
                    (void)agx_fw_flush_doorbells(bridge->fw_queue, NULL);
                }
                return agx_drm_fw_status_to_asi(fst);
            }
            submitted_pkts++;

            /* Stage 3D fragment packet chained directly to TA's hardware stamp */
            agx_fw_work_desc_t w_3d;
            agx_drm_zero(&w_3d, sizeof(w_3d));
            w_3d.channel              = AGX_FW_CHAN_3D;
            w_3d.context_id           = q->uat_asid;
            w_3d.work_cmd_gpu_va      = (c->frag_cmd_gpu_va != 0ULL)
                                            ? c->frag_cmd_gpu_va
                                            : c->vdm_or_cdm_gpu_va;
            w_3d.work_cmd_bytes       = (c->frag_cmd_bytes != 0u)
                                            ? c->frag_cmd_bytes
                                            : c->cmd_bytes;
            w_3d.wddm_monitored_fence = bridge->next_fence++;
            w_3d.wait_channel         = AGX_FW_CHAN_TA;
            w_3d.wait_stamp           = r_ta.hw_stamp;
            w_3d.flags                = AGX_FW_WORK_FLAG_DEFER_DOORBELL |
                                        AGX_FW_WORK_FLAG_HAS_BARRIER |
                                        AGX_FW_WORK_FLAG_PREEMPTIBLE |
                                        AGX_FW_WORK_FLAG_JOINED_TA_3D;
            w_3d.submit_tick_ms       = tick_ms;

            agx_fw_submit_receipt_t r_3d;
            fst = agx_fw_submit_work(bridge->fw_queue, &w_3d, &r_3d);
            if (fst != AGX_FW_OK) {
                (void)agx_fw_flush_doorbells(bridge->fw_queue, NULL);
                return agx_drm_fw_status_to_asi(fst);
            }
            submitted_pkts++;
            last_fence = r_3d.wddm_monitored_fence;
            last_stamp = r_3d.hw_stamp;
            vdm_stamps[++vdm_idx] = r_3d.hw_stamp;
        } else {
            agx_fw_channel_t ch = AGX_FW_CHAN_COMPUTE;
            if (c->cmd_kind == ASI_AGX_CMD_TA_ONLY) {
                ch = AGX_FW_CHAN_TA;
            } else if (c->cmd_kind == ASI_AGX_CMD_3D_ONLY) {
                ch = AGX_FW_CHAN_3D;
            } else if (c->cmd_kind == ASI_AGX_CMD_BLIT) {
                ch = AGX_FW_CHAN_BLIT;
            }

            agx_fw_work_desc_t wd;
            agx_drm_zero(&wd, sizeof(wd));
            wd.channel              = ch;
            wd.context_id           = q->uat_asid;
            wd.work_cmd_gpu_va      = c->vdm_or_cdm_gpu_va;
            wd.work_cmd_bytes       = c->cmd_bytes;
            wd.wddm_monitored_fence = bridge->next_fence++;
            wd.flags                = AGX_FW_WORK_FLAG_DEFER_DOORBELL |
                                      AGX_FW_WORK_FLAG_PREEMPTIBLE;
            if (c->vdm_barrier != ASI_AGX_BARRIER_NONE && vdm_stamps[c->vdm_barrier] != 0u) {
                wd.flags       |= AGX_FW_WORK_FLAG_HAS_BARRIER;
                wd.wait_channel = AGX_FW_CHAN_3D;
                wd.wait_stamp   = vdm_stamps[c->vdm_barrier];
            } else if (c->cdm_barrier != ASI_AGX_BARRIER_NONE && cdm_stamps[c->cdm_barrier] != 0u) {
                wd.flags       |= AGX_FW_WORK_FLAG_HAS_BARRIER;
                wd.wait_channel = AGX_FW_CHAN_COMPUTE;
                wd.wait_stamp   = cdm_stamps[c->cdm_barrier];
            }
            wd.submit_tick_ms = tick_ms;

            agx_fw_submit_receipt_t rec;
            agx_fw_status_t fst = agx_fw_submit_work(bridge->fw_queue, &wd, &rec);
            if (fst != AGX_FW_OK) {
                if (submitted_pkts > 0u) {
                    (void)agx_fw_flush_doorbells(bridge->fw_queue, NULL);
                }
                return agx_drm_fw_status_to_asi(fst);
            }
            submitted_pkts++;
            last_fence = rec.wddm_monitored_fence;
            last_stamp = rec.hw_stamp;
            if (ch == AGX_FW_CHAN_COMPUTE) {
                cdm_stamps[++cdm_idx] = rec.hw_stamp;
            } else if (ch == AGX_FW_CHAN_TA || ch == AGX_FW_CHAN_3D) {
                vdm_stamps[++vdm_idx] = rec.hw_stamp;
            }
        }
    }

    /* Flush all deferred channel doorbells with ONE coalesced barrier + MMIO write/channel */
    uint32_t doorbells_rung = 0u;
    agx_fw_status_t flush_st = agx_fw_flush_doorbells(bridge->fw_queue, &doorbells_rung);
    if (flush_st != AGX_FW_OK) {
        return agx_drm_fw_status_to_asi(flush_st);
    }

    /* Trigger P-max dynamic GPU turbo boost via core/agx_power_governor.c */
    uint32_t applied_pstate = 0u;
    uint32_t applied_freq   = 0u;
    if (bridge->power_gov != NULL && bridge->power_gov->initialized) {
        uint32_t new_pstate = bridge->power_gov->current_pstate;
        const bool changed = agx_power_gov_on_workload(bridge->power_gov,
                                                       bridge->fw_queue->inflight_count,
                                                       has_3d_or_compute,
                                                       tick_ms,
                                                       &new_pstate);
        applied_pstate = bridge->power_gov->current_pstate;
        applied_freq   = bridge->power_gov->current_freq_mhz;
        if (changed || bridge->power_gov->state == AGX_PWR_STATE_TURBO) {
            bridge->stats.turbo_boost_triggers++;
            if (bridge->fw_queue->channels[AGX_FW_CHAN_FWCTRL].initialized) {
                (void)agx_fw_apply_perf_state(bridge->fw_queue,
                                              applied_pstate,
                                              applied_freq);
            }
        }
    }

    /* Signal / bind out_syncs and allocate primary completion syncobj */
    uint32_t primary_sync_handle = 0u;
    for (uint32_t i = 0u; i < req->out_sync_count; ++i) {
        asi_agx_sync_item_t *s = &req->out_syncs[i];
        agx_drm_syncobj_slot_t *slot = (s->handle != 0u)
                                           ? agx_drm_find_syncobj(bridge, s->handle)
                                           : agx_drm_alloc_syncobj(bridge, s->sync_type);
        if (slot == NULL) {
            return ASI_AGX_ERR_NO_MEMORY;
        }
        slot->sync_type      = s->sync_type;
        slot->fence_value    = last_fence;
        slot->timeline_point = (s->sync_type == ASI_AGX_SYNC_TIMELINE_SYNCOBJ)
                                   ? s->timeline_value
                                   : 0ULL;
        slot->signaled       = false;
        s->handle            = slot->handle;
        if (primary_sync_handle == 0u) {
            primary_sync_handle = slot->handle;
        }
    }
    if (primary_sync_handle == 0u) {
        agx_drm_syncobj_slot_t *slot = agx_drm_alloc_syncobj(bridge, ASI_AGX_SYNC_SYNCOBJ);
        if (slot != NULL) {
            slot->fence_value = last_fence;
            slot->signaled    = false;
            primary_sync_handle = slot->handle;
        }
    }

    q->last_submitted_fence = last_fence;
    if (vdm_idx > 0u) {
        q->last_vdm_stamp = vdm_stamps[vdm_idx];
    }
    if (cdm_idx > 0u) {
        q->last_cdm_stamp = cdm_stamps[cdm_idx];
    }
    q->submit_count++;

    req->packets_submitted   = submitted_pkts;
    req->out_fence           = last_fence;
    req->out_hw_stamp        = last_stamp;
    req->doorbells_rung      = doorbells_rung;
    req->tvb_blocks_reserved = tvb_reserved;
    req->applied_pstate      = applied_pstate;
    req->applied_freq_mhz    = applied_freq;
    req->syncobj_handle      = primary_sync_handle;

    bridge->stats.submits_processed++;
    bridge->stats.packets_submitted   += submitted_pkts;
    bridge->stats.tvb_blocks_reserved += tvb_reserved;
    return ASI_AGX_OK;
}

/* ==========================================================================
 * 7. ASI_AGX_OP_SYNCOBJ_WAIT (Polled / Signaled Fence Wait, Bounded Timeout)
 * ========================================================================== */

static bool agx_drm_evaluate_wait(agx_drm_bridge_t *bridge,
                                  asi_agx_syncobj_wait_t *req,
                                  bool direct_fence_mode) {
    (void)agx_fw_poll_completions(bridge->fw_queue, NULL, 0u);
    if (bridge->fw_queue->inflight_count == 0u &&
        bridge->reserved_tvb_outstanding > 0u) {
        agx_fw_tvb_release_scene(bridge->fw_queue, bridge->reserved_tvb_outstanding);
        bridge->reserved_tvb_outstanding = 0u;
    }

    const uint64_t completed = bridge->fw_queue->completed_wddm_fence;
    req->completed_fence = completed;

    if (direct_fence_mode) {
        if (completed >= req->target_fence) {
            req->signaled_mask  = 1u;
            req->first_signaled = 0u;
            return true;
        }
        req->signaled_mask  = 0u;
        req->first_signaled = 0u;
        return false;
    }

    const bool wait_all = (req->flags & ASI_AGX_WAIT_FLAG_ALL) != 0u;
    uint32_t mask = 0u;
    uint32_t first = 0xFFFFFFFFu;
    uint32_t satisfied_count = 0u;

    for (uint32_t i = 0u; i < req->count; ++i) {
        agx_drm_syncobj_slot_t *s = agx_drm_find_syncobj(bridge, req->handles[i]);
        if (s == NULL) {
            continue;
        }
        uint64_t target = s->fence_value;
        if (s->sync_type == ASI_AGX_SYNC_TIMELINE_SYNCOBJ &&
            req->points[i] != 0ULL && req->points[i] > s->timeline_point) {
            /* Waiting for a future timeline point not yet submitted */
            continue;
        }
        if (completed >= target) {
            s->signaled = true;
            mask |= (1u << i);
            if (first == 0xFFFFFFFFu) {
                first = i;
            }
            satisfied_count++;
        }
    }

    req->signaled_mask  = mask;
    req->first_signaled = (first == 0xFFFFFFFFu) ? 0u : first;
    return wait_all ? (satisfied_count == req->count) : (satisfied_count > 0u);
}

static asi_agx_status_t agx_drm_op_syncobj_wait(agx_drm_bridge_t *bridge,
                                                asi_agx_syncobj_wait_t *req) {
    if (req->count == 0u || req->count > ASI_AGX_MAX_WAIT_HANDLES) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    if ((req->flags & ~ASI_AGX_WAIT_FLAGS_VALID_MASK) != 0u) {
        return ASI_AGX_ERR_INVALID_ARG;
    }

    const bool direct_fence = (req->count == 1u &&
                               req->handles[0] == 0u &&
                               req->target_fence > 0ULL);
    if (!direct_fence) {
        for (uint32_t i = 0u; i < req->count; ++i) {
            if (agx_drm_find_syncobj(bridge, req->handles[i]) == NULL) {
                return ASI_AGX_ERR_INVALID_HANDLE;
            }
        }
    }

    bridge->stats.syncobj_waits++;

    if (agx_drm_evaluate_wait(bridge, req, direct_fence)) {
        return ASI_AGX_OK;
    }
    if (bridge->fw_queue->tdr.state == AGX_TDR_FATAL_ADAPTER_REMOVED) {
        return ASI_AGX_ERR_HW_FAULT;
    }

    /* Bounded poll loop when timeout > 0 and platform yield callback is provided */
    if ((req->flags & ASI_AGX_WAIT_FLAG_POLL_ONLY) == 0u &&
        req->timeout_ns > 0ULL &&
        bridge->platform.wait_poll_yield != NULL) {
        uint64_t clamped_ns = req->timeout_ns;
        if (clamped_ns > ASI_AGX_MAX_WAIT_TIMEOUT_NS) {
            clamped_ns = ASI_AGX_MAX_WAIT_TIMEOUT_NS;
        }
        uint64_t total_us = clamped_ns / 1000ULL;
        if (total_us == 0ULL) {
            total_us = 1ULL;
        }
        const uint32_t max_iters = 64u;
        uint32_t step_us = (uint32_t)(total_us / (uint64_t)max_iters);
        if (step_us == 0u) {
            step_us = 1u;
        }
        for (uint32_t iter = 0u; iter < max_iters; ++iter) {
            bridge->platform.wait_poll_yield(bridge->platform.ctx, step_us);
            if (agx_drm_evaluate_wait(bridge, req, direct_fence)) {
                return ASI_AGX_OK;
            }
        }
    }

    bridge->stats.syncobj_timeouts++;
    return ASI_AGX_ERR_TIMEOUT;
}

/* ==========================================================================
 * Top-Level Escape Dispatcher
 * ========================================================================== */

asi_agx_status_t agx_drm_bridge_dispatch(agx_drm_bridge_t *bridge,
                                         void *escape_buf,
                                         uint32_t escape_buf_size,
                                         uint64_t now_ms) {
    if (bridge == NULL || !bridge->initialized || escape_buf == NULL) {
        return ASI_AGX_ERR_INVALID_ARG;
    }
    if ((((uintptr_t)escape_buf) & 7u) != 0u) {
        return ASI_AGX_ERR_MISALIGNED;
    }
    if (escape_buf_size < (uint32_t)sizeof(asi_agx_escape_hdr_t)) {
        return ASI_AGX_ERR_BUFFER_TOO_SMALL;
    }

    asi_agx_escape_hdr_t *hdr = (asi_agx_escape_hdr_t *)escape_buf;
    bridge->stats.total_dispatches++;

    if (hdr->magic != ASI_AGX_ESC_MAGIC) {
        hdr->status = (int32_t)ASI_AGX_ERR_BAD_MAGIC;
        bridge->stats.failed_dispatches++;
        return ASI_AGX_ERR_BAD_MAGIC;
    }
    if (hdr->version != ASI_AGX_UAPI_VERSION) {
        hdr->status = (int32_t)ASI_AGX_ERR_BAD_VERSION;
        bridge->stats.failed_dispatches++;
        return ASI_AGX_ERR_BAD_VERSION;
    }
    if (hdr->flags != 0u || hdr->reserved != 0ULL) {
        hdr->status = (int32_t)ASI_AGX_ERR_INVALID_ARG;
        bridge->stats.failed_dispatches++;
        return ASI_AGX_ERR_INVALID_ARG;
    }

    const uint32_t avail_payload = escape_buf_size - (uint32_t)sizeof(asi_agx_escape_hdr_t);
    if (hdr->payload_size > avail_payload) {
        hdr->status = (int32_t)ASI_AGX_ERR_BUFFER_TOO_SMALL;
        bridge->stats.failed_dispatches++;
        return ASI_AGX_ERR_BUFFER_TOO_SMALL;
    }

    uint8_t *payload = (uint8_t *)escape_buf + sizeof(asi_agx_escape_hdr_t);
    asi_agx_status_t status = ASI_AGX_ERR_UNSUPPORTED_OP;

    switch (hdr->op) {
        case ASI_AGX_OP_GET_PARAMS:
            status = agx_drm_op_get_params(bridge, payload, hdr->payload_size);
            break;

        case ASI_AGX_OP_VM_CREATE:
            if (hdr->payload_size < (uint32_t)sizeof(asi_agx_vm_create_t)) {
                status = ASI_AGX_ERR_BUFFER_TOO_SMALL;
            } else {
                status = agx_drm_op_vm_create(bridge, (asi_agx_vm_create_t *)(void *)payload);
            }
            break;

        case ASI_AGX_OP_VM_DESTROY:
            if (hdr->payload_size < (uint32_t)sizeof(asi_agx_vm_destroy_t)) {
                status = ASI_AGX_ERR_BUFFER_TOO_SMALL;
            } else {
                status = agx_drm_op_vm_destroy(bridge, (const asi_agx_vm_destroy_t *)(const void *)payload);
            }
            break;

        case ASI_AGX_OP_BO_CREATE:
            if (hdr->payload_size < (uint32_t)sizeof(asi_agx_bo_create_t)) {
                status = ASI_AGX_ERR_BUFFER_TOO_SMALL;
            } else {
                status = agx_drm_op_bo_create(bridge, (asi_agx_bo_create_t *)(void *)payload);
            }
            break;

        case ASI_AGX_OP_BO_DESTROY:
            if (hdr->payload_size < (uint32_t)sizeof(asi_agx_bo_destroy_t)) {
                status = ASI_AGX_ERR_BUFFER_TOO_SMALL;
            } else {
                status = agx_drm_op_bo_destroy(bridge, (const asi_agx_bo_destroy_t *)(const void *)payload);
            }
            break;

        case ASI_AGX_OP_BO_GET_INFO:
            if (hdr->payload_size < (uint32_t)sizeof(asi_agx_bo_get_info_t)) {
                status = ASI_AGX_ERR_BUFFER_TOO_SMALL;
            } else {
                status = agx_drm_op_bo_get_info(bridge, (asi_agx_bo_get_info_t *)(void *)payload);
            }
            break;

        case ASI_AGX_OP_VM_BIND:
            if (hdr->payload_size < (uint32_t)sizeof(asi_agx_vm_bind_t)) {
                status = ASI_AGX_ERR_BUFFER_TOO_SMALL;
            } else {
                status = agx_drm_op_vm_bind(bridge, (asi_agx_vm_bind_t *)(void *)payload);
            }
            break;

        case ASI_AGX_OP_QUEUE_CREATE:
            if (hdr->payload_size < (uint32_t)sizeof(asi_agx_queue_create_t)) {
                status = ASI_AGX_ERR_BUFFER_TOO_SMALL;
            } else {
                status = agx_drm_op_queue_create(bridge, (asi_agx_queue_create_t *)(void *)payload);
            }
            break;

        case ASI_AGX_OP_QUEUE_DESTROY:
            if (hdr->payload_size < (uint32_t)sizeof(asi_agx_queue_destroy_t)) {
                status = ASI_AGX_ERR_BUFFER_TOO_SMALL;
            } else {
                status = agx_drm_op_queue_destroy(bridge, (const asi_agx_queue_destroy_t *)(const void *)payload);
            }
            break;

        case ASI_AGX_OP_SUBMIT:
            if (hdr->payload_size < (uint32_t)sizeof(asi_agx_submit_t)) {
                status = ASI_AGX_ERR_BUFFER_TOO_SMALL;
            } else {
                status = agx_drm_op_submit(bridge, (asi_agx_submit_t *)(void *)payload, now_ms);
            }
            break;

        case ASI_AGX_OP_SYNCOBJ_WAIT:
            if (hdr->payload_size < (uint32_t)sizeof(asi_agx_syncobj_wait_t)) {
                status = ASI_AGX_ERR_BUFFER_TOO_SMALL;
            } else {
                status = agx_drm_op_syncobj_wait(bridge, (asi_agx_syncobj_wait_t *)(void *)payload);
            }
            break;

        default:
            status = ASI_AGX_ERR_UNSUPPORTED_OP;
            break;
    }

    hdr->status = (int32_t)status;
    if (status != ASI_AGX_OK) {
        bridge->stats.failed_dispatches++;
    }
    return status;
}

bool agx_drm_bridge_resolve_va(const agx_drm_bridge_t *bridge,
                               uint32_t vm_id,
                               uint64_t gpu_va,
                               uint64_t *out_phys_addr,
                               uint64_t *out_native_pte) {
    if (bridge == NULL || !bridge->initialized ||
        bridge->leaf_pool == NULL || bridge->leaf_pool_count == 0u) {
        return false;
    }
    if (agx_drm_find_vm_const(bridge, vm_id) == NULL) {
        return false;
    }

    const uint64_t leaf_base = gpu_va & ~(AGX_UAT_LEAF_SPAN_BYTES - 1ULL);
    for (uint32_t i = 0u; i < bridge->leaf_pool_count; ++i) {
        if (bridge->leaf_owner_vm[i] == vm_id &&
            bridge->leaf_pool[i].base_gpu_va == leaf_base) {
            return agx_uat_leaf_resolve_va(&bridge->leaf_pool[i],
                                           gpu_va,
                                           out_phys_addr,
                                           out_native_pte);
        }
    }
    return false;
}

void agx_drm_bridge_get_stats(const agx_drm_bridge_t *bridge,
                              agx_drm_bridge_stats_t *out_stats) {
    if (bridge == NULL || out_stats == NULL) {
        return;
    }
    *out_stats = bridge->stats;
}

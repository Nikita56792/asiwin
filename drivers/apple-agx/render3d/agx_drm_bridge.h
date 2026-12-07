/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX Asahi-DRM Kernel Bridge
 *
 * Exposes the 10 Mesa Honeykrisp / Asahi-DRM primitives over a single
 * freestanding dispatcher (`agx_drm_bridge_dispatch`) wired directly into
 * `AppleAgx.sys`'s `DxgkDdiEscape` handler:
 *   - GET_PARAMS (SoC profile, core masks, 16 KiB UAT, 64 KiB & large UAT caps)
 *   - VM_CREATE / VM_DESTROY (isolated UAT ASID + 32 MiB leaf table pool)
 *   - BO_CREATE / BO_DESTROY / BO_GET_INFO (16 KiB/64 KiB/2 MiB unified memory)
 *   - VM_BIND (zero-copy coherent 2 MiB/64 KiB/16 KiB UAT packing + batched TLBI)
 *   - QUEUE_CREATE / QUEUE_DESTROY (TA/3D/Compute/Blit queues over agx_fw_queue)
 *   - SUBMIT (batched TA/3D/Compute/Blit + stamp barriers + TVB auto-scale +
 *             P-max turbo governor boost)
 *   - SYNCOBJ_WAIT (polled/signaled fence wait with bounded timeout)
 *
 * Freestanding C11 (zero libc / heap dependencies).
 */

#ifndef APPLE_AGX_RENDER3D_DRM_BRIDGE_H_
#define APPLE_AGX_RENDER3D_DRM_BRIDGE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "agx_hw_profile.h"
#include "agx_power_governor.h"
#include "agx_uat_packer.h"
#include "agx_fw_queue.h"
#include "agx_drm_uapi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_DRM_MAX_VMS              16u
#define AGX_DRM_MAX_BOS              128u
#define AGX_DRM_MAX_VM_BINDINGS      64u
#define AGX_DRM_MAX_QUEUES           32u
#define AGX_DRM_MAX_SYNCOBJS         64u
#define AGX_DRM_DEFAULT_LEAF_POOL    4u

#define AGX_DRM_USER_VA_START        0x0000000100000000ULL /* 4 GiB */
#define AGX_DRM_KERNEL_VA_MIN_SIZE   0x0000000010000000ULL /* 256 MiB */
#define AGX_DRM_DEFAULT_BO_PA_BASE   0x0000000100000000ULL /* 4 GiB unified RAM window */
#define AGX_DRM_MAX_BO_SIZE          0x0000000400000000ULL /* 16 GiB per BO */

/* Optional platform hooks (kernel page allocation & wait pacing) */
typedef struct agx_drm_platform_ops {
    void *ctx;
    bool (*alloc_bo_pages)(void *ctx, uint64_t size_bytes, uint32_t align_bytes,
                           uint64_t *out_phys_addr);
    void (*free_bo_pages)(void *ctx, uint64_t phys_addr, uint64_t size_bytes);
    void (*wait_poll_yield)(void *ctx, uint32_t delay_us);
} agx_drm_platform_ops_t;

typedef struct agx_drm_vm_binding {
    bool     active;
    uint32_t bo_handle;
    uint64_t bo_offset;
    uint64_t gpu_va;
    uint64_t range;
    uint32_t flags;
} agx_drm_vm_binding_t;

typedef struct agx_drm_vm_slot {
    bool     active;
    uint32_t vm_id;
    uint32_t uat_asid;
    uint64_t owner_pid;
    uint64_t user_start;
    uint64_t user_end;
    uint64_t kernel_start;
    uint64_t kernel_end;
    uint32_t queue_refcount;
    uint32_t binding_count;
    agx_drm_vm_binding_t bindings[AGX_DRM_MAX_VM_BINDINGS];
} agx_drm_vm_slot_t;

typedef struct agx_drm_bo_slot {
    bool     active;
    bool     platform_backed;
    uint32_t bo_handle;
    uint32_t flags;
    uint32_t owner_vm_id;
    uint32_t page_size;
    uint32_t bind_count;
    uint64_t size;
    uint64_t phys_addr;
    uint64_t mmap_offset;
} agx_drm_bo_slot_t;

typedef struct agx_drm_queue_slot {
    bool     active;
    uint32_t queue_id;
    uint32_t vm_id;
    uint32_t uat_asid;
    uint32_t priority;
    uint32_t caps;
    uint64_t usc_exec_base;
    uint64_t last_submitted_fence;
    uint32_t last_vdm_stamp;
    uint32_t last_cdm_stamp;
    uint64_t submit_count;
} agx_drm_queue_slot_t;

typedef struct agx_drm_syncobj_slot {
    bool     active;
    uint32_t handle;
    uint32_t sync_type;
    uint64_t fence_value;
    uint64_t timeline_point;
    bool     signaled;
} agx_drm_syncobj_slot_t;

typedef struct agx_drm_bridge_stats {
    uint64_t total_dispatches;
    uint64_t failed_dispatches;
    uint64_t vms_created;
    uint64_t bos_created;
    uint64_t bind_ops_processed;
    uint64_t tlbi_flushes_issued;
    uint64_t submits_processed;
    uint64_t packets_submitted;
    uint64_t syncobj_waits;
    uint64_t syncobj_timeouts;
    uint64_t turbo_boost_triggers;
    uint64_t tvb_blocks_reserved;
    uint32_t active_vms;
    uint32_t active_bos;
    uint32_t active_queues;
    uint32_t active_syncobjs;
} agx_drm_bridge_stats_t;

typedef struct agx_drm_bridge {
    const agx_hw_profile_t *profile;
    agx_uat_context_mgr_t  *uat_ctx_mgr;
    agx_fw_queue_mgr_t     *fw_queue;
    agx_power_governor_t   *power_gov;
    agx_drm_platform_ops_t  platform;

    /* External caller-supplied pool of 32 MiB UAT leaf tables */
    agx_uat_leaf_table_t   *leaf_pool;
    uint32_t                leaf_pool_count;
    uint32_t                leaf_owner_vm[AGX_DRM_MAX_VMS];

    agx_drm_vm_slot_t       vms[AGX_DRM_MAX_VMS];
    agx_drm_bo_slot_t       bos[AGX_DRM_MAX_BOS];
    agx_drm_queue_slot_t    queues[AGX_DRM_MAX_QUEUES];
    agx_drm_syncobj_slot_t  syncobjs[AGX_DRM_MAX_SYNCOBJS];

    uint32_t                next_vm_id;
    uint32_t                next_bo_handle;
    uint32_t                next_queue_id;
    uint32_t                next_syncobj_handle;
    uint64_t                next_bo_phys_addr;
    uint64_t                next_mmap_offset;
    uint64_t                next_fence;
    uint64_t                last_tick_ms;
    uint32_t                reserved_tvb_outstanding;

    agx_drm_bridge_stats_t  stats;
    bool                    initialized;
} agx_drm_bridge_t;

/* Lifecycle */
bool agx_drm_bridge_init(agx_drm_bridge_t *bridge,
                         const agx_hw_profile_t *profile,
                         agx_uat_context_mgr_t *uat_ctx_mgr,
                         agx_fw_queue_mgr_t *fw_queue,
                         agx_power_governor_t *power_gov,
                         agx_uat_leaf_table_t *leaf_pool,
                         uint32_t leaf_pool_count,
                         const agx_drm_platform_ops_t *platform_ops);

void agx_drm_bridge_shutdown(agx_drm_bridge_t *bridge);

/*
 * Main entry point wired directly to `DxgkDdiEscape` (`AgxKmdodEscape`).
 * Validates the `asi_agx_escape_hdr_t` envelope and dispatches the payload
 * in-place, writing the return code to `hdr->status` and returning it.
 */
asi_agx_status_t agx_drm_bridge_dispatch(agx_drm_bridge_t *bridge,
                                         void *escape_buf,
                                         uint32_t escape_buf_size,
                                         uint64_t now_ms);

/* Inspect a bound GPU VA via the VM's live UAT leaf table (diagnostics / tests) */
bool agx_drm_bridge_resolve_va(const agx_drm_bridge_t *bridge,
                               uint32_t vm_id,
                               uint64_t gpu_va,
                               uint64_t *out_phys_addr,
                               uint64_t *out_native_pte);

void agx_drm_bridge_get_stats(const agx_drm_bridge_t *bridge,
                              agx_drm_bridge_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_RENDER3D_DRM_BRIDGE_H_ */

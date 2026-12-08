/* SPDX-License-Identifier: MIT */
/*
 * Mesa Honeykrisp & AppleAgxVkIcd Windows ARM64 Winsys Layer
 *
 * Translates Mesa Asahi/Honeykrisp DRM_IOCTL_ASAHI_* operations into the exact
 * AppleAgx.sys 1.0.0.3 DxgkDdiEscape wire protocol (32-byte asi_agx_escape_hdr_t
 * + flat zero-userptr asi_agx_* payloads from ../../apple-agx/render3d/agx_drm_uapi.h).
 */

#ifndef APPLE_AGX_DEVICE_WIN32_H_
#define APPLE_AGX_DEVICE_WIN32_H_

#include "asahi_drm_win32_uapi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_WIN32_MAX_TRACKED_BOS   512u
#define AGX_WIN32_MAX_SYNCOBJS      128u
#define AGX_WIN32_MAX_SPECIAL_OBJS  64u
#define AGX_WIN32_DEVICE_NAME_LEN   64u

/*
 * Pluggable kernel transport vtable.
 *  - On Windows 11 ARM64 (_WIN32), default backend dynamically loads gdi32.dll
 *    (D3DKMTEnumAdapters2 / D3DKMTEscape / D3DKMTCloseAdapter) with automatic
 *    fallback to \\.\AppleAgx0 DeviceIoControl(IOCTL_APPLE_AGX_ESCAPE).
 *  - On host unit tests (macOS/Linux), tests supply either a mock backend OR
 *    the real kernel bridge (`agx_drm_bridge_dispatch`).
 */
typedef struct agx_win32_transport_ops {
    int   (*open)(void *ctx, const char *device_hint);
    void  (*close)(void *ctx);
    int   (*escape)(void *ctx, void *buf, uint32_t size);
    void *(*map_bo)(void *ctx, uint32_t handle, uint64_t size, uint64_t mmap_offset);
    void  (*unmap_bo)(void *ctx, uint32_t handle, void *ptr, uint64_t size);
} agx_win32_transport_ops_t;

typedef struct agx_win32_bo_record {
    bool     in_use;
    uint32_t handle;
    uint32_t flags;
    uint32_t vm_id;
    uint64_t size;
    uint64_t phys_addr;
    uint64_t mmap_offset;
    uint64_t gpu_va;
    void    *cpu_map;
} agx_win32_bo_record_t;

typedef struct agx_win32_syncobj_record {
    bool     in_use;
    uint32_t user_handle;
    uint32_t kmd_handle;     /* 0 until bound to an ASI_AGX_OP_SUBMIT out_sync */
    uint32_t sync_type;
    bool     signaled;
    uint64_t timeline_value;
    uint64_t last_fence;
} agx_win32_syncobj_record_t;

typedef struct agx_win32_special_obj {
    bool     in_use;
    uint32_t object_handle;
    uint32_t bo_handle;
    uint32_t flags;
    uint64_t offset;
    uint64_t range;
} agx_win32_special_obj_t;

typedef struct agx_win32_stats {
    uint64_t escape_calls;
    uint64_t ioctl_calls;
    uint64_t bo_creates;
    uint64_t bo_destroys;
    uint64_t vm_binds;
    uint64_t submits;
    uint64_t syncobj_waits;
    uint64_t presents;
    uint64_t last_submit_fence;
    uint32_t last_applied_pstate;
    uint32_t last_applied_freq_mhz;
} agx_win32_stats_t;

typedef struct agx_win32_device {
    const agx_win32_transport_ops_t *transport;
    void                            *transport_ctx;
    bool                             owns_transport;
    bool                             initialized;
    bool                             lock_initialized;
    bool                             adapter_luid_valid;
    uint64_t                         adapter_luid;

    /* Opaque aligned storage for platform mutex (CRITICAL_SECTION / pthread_mutex_t) */
    uint64_t                         lock_storage[12];
    /* Per-device Win32 native D3DKMT / DeviceIoControl context (avoids global singleton races) */
    uint64_t                         native_ctx_storage[16];

    asi_agx_params_global_t          kmd_params;
    struct drm_asahi_params_global   params;
    char                             device_name[AGX_WIN32_DEVICE_NAME_LEN];

    /* GPU VA partition matching AppleAgx.sys UAT layout (16 KiB granularity) */
    uint64_t                         va_usc_base;
    uint64_t                         va_user_base;
    uint64_t                         va_user_end;
    uint64_t                         va_next_cursor;
    uint64_t                         va_kernel_start;
    uint64_t                         va_kernel_end;

    uint32_t                         next_syncobj_user_handle;
    uint32_t                         next_special_obj_handle;
    uint64_t                         host_monotonic_ticks_24mhz;
    uint64_t                         present_seqno;
    uint64_t                         last_known_completed_fence;

    agx_win32_stats_t                stats;
    agx_win32_bo_record_t            bos[AGX_WIN32_MAX_TRACKED_BOS];
    agx_win32_syncobj_record_t       syncobjs[AGX_WIN32_MAX_SYNCOBJS];
    agx_win32_special_obj_t          special_objs[AGX_WIN32_MAX_SPECIAL_OBJS];
} agx_win32_device_t;

/*
 * Device lifecycle.
 * Pass custom_ops == NULL to use the default platform transport (Win32 D3DKMT).
 */
int  agx_win32_device_open(agx_win32_device_t *dev,
                           const agx_win32_transport_ops_t *custom_ops,
                           void *custom_ctx);
void agx_win32_device_close(agx_win32_device_t *dev);

/*
 * Mesa Honeykrisp drop-in DRM ioctl translator.
 * Handles all DRM_IOCTL_ASAHI_* (11 opcodes), DRM_IOCTL_GEM_CLOSE, and
 * DRM_IOCTL_SYNCOBJ_* ioctls, returning 0 (ASI_AGX_OK) on success or negative
 * asi_agx_status_t on error.
 */
int agx_win32_drm_ioctl(agx_win32_device_t *dev, uint32_t request, void *arg);

/* Raw escape submission helper (validates 32-byte asi_agx_escape_hdr_t). */
int agx_win32_escape(agx_win32_device_t *dev, void *buf, uint32_t total_size);

/* High-level BO, VM, Syncobj, Fence & Present helpers */
int   agx_win32_vm_create(agx_win32_device_t *dev, uint32_t *out_vm_id);
int   agx_win32_vm_destroy(agx_win32_device_t *dev, uint32_t vm_id);

int   agx_win32_bo_create(agx_win32_device_t *dev,
                          uint64_t size,
                          uint32_t flags,
                          uint32_t vm_id,
                          uint32_t *out_handle,
                          uint64_t *out_mmap_offset);
int   agx_win32_bo_destroy(agx_win32_device_t *dev, uint32_t handle);
void *agx_win32_bo_map(agx_win32_device_t *dev, uint32_t handle, uint64_t size);
void  agx_win32_bo_unmap(agx_win32_device_t *dev, uint32_t handle);

int   agx_win32_va_alloc(agx_win32_device_t *dev,
                         uint64_t size,
                         uint64_t align,
                         uint64_t *out_va);
int   agx_win32_vm_bind_single(agx_win32_device_t *dev,
                               uint32_t vm_id,
                               uint32_t handle,
                               uint64_t offset,
                               uint64_t range,
                               uint64_t gpu_va,
                               uint32_t flags);

int   agx_win32_queue_create(agx_win32_device_t *dev,
                             uint32_t vm_id,
                             uint32_t priority,
                             uint64_t usc_exec_base,
                             uint32_t *out_queue_id);
int   agx_win32_queue_destroy(agx_win32_device_t *dev, uint32_t queue_id);

int   agx_win32_syncobj_create(agx_win32_device_t *dev,
                               uint32_t flags,
                               uint32_t *out_handle);
int   agx_win32_syncobj_destroy(agx_win32_device_t *dev, uint32_t handle);
int   agx_win32_syncobj_reset(agx_win32_device_t *dev, uint32_t handle);
int   agx_win32_syncobj_signal(agx_win32_device_t *dev,
                               uint32_t handle,
                               uint64_t timeline_value);
int   agx_win32_syncobj_wait(agx_win32_device_t *dev,
                             const uint32_t *handles,
                             const uint64_t *points,
                             uint32_t count,
                             uint32_t flags,
                             int64_t timeout_nsec,
                             uint32_t *out_first_signaled);

/* Direct monotone fence wait via ASI_AGX_OP_SYNCOBJ_WAIT (handles[0] == 0) */
int   agx_win32_wait_fence(agx_win32_device_t *dev,
                           uint64_t target_fence,
                           uint64_t timeout_ns);

/* Thread-safe snapshot of the most recently assigned submit fence */
uint64_t agx_win32_get_last_submit_fence(agx_win32_device_t *dev);

/*
 * Swapchain present: submits an ASI_AGX_CMD_BLIT over ASI_AGX_OP_SUBMIT and
 * paces completion via ASI_AGX_OP_SYNCOBJ_WAIT (zero unimplemented opcodes).
 */
int   agx_win32_present(agx_win32_device_t *dev,
                        uint32_t queue_id,
                        uint64_t src_gpu_va,
                        uint32_t width,
                        uint32_t height,
                        uint32_t stride_bytes,
                        uint32_t flags,
                        uint64_t *out_present_id);

/*
 * Apple Silicon AGX SoC & Windows ACPI HWID metadata (M1..M4 family).
 * Covers both full WDDM 3D ACPI HIDs (APG2*) and display-only KMDOD HIDs (APG0*),
 * along with per-generation UAT VA/PA widths (39-bit G13-G15 vs 40-bit G16).
 */
typedef struct agx_win32_soc_info {
    uint32_t    chip_id;
    uint32_t    gpu_generation;
    uint32_t    gpu_variant;
    uint32_t    uat_va_bits;
    uint32_t    uat_pa_bits;
    uint32_t    default_clusters;
    uint32_t    default_cores_per_cluster;
    const char *soc_name;
    const char *marketing_name;
    const char *wddm_hwid;      /* Full WDDM 3D ACPI HID (e.g. ACPI\APG28132) */
    const char *kmdod_hwid;     /* Display-only KMDOD ACPI HID (e.g. ACPI\APG08132) */
    const char *legacy_hwid;    /* Legacy APPL*_GPU ACPI HID */
} agx_win32_soc_info_t;

/* Helper utilities */
void     agx_win32_format_device_name(const struct drm_asahi_params_global *params,
                                      char *out_buf,
                                      size_t buf_size);
uint32_t agx_win32_count_active_cores(const struct drm_asahi_params_global *params);
uint32_t agx_win32_soc_info_count(void);
const agx_win32_soc_info_t *agx_win32_soc_info_at(uint32_t index);
const agx_win32_soc_info_t *agx_win32_soc_info_by_chip_id(uint32_t chip_id);
const agx_win32_soc_info_t *agx_win32_soc_info_by_hwid(const char *hwid);
uint32_t agx_win32_default_uat_va_bits(uint32_t chip_id, uint32_t gpu_generation);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_DEVICE_WIN32_H_ */

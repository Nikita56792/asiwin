/* SPDX-License-Identifier: MIT */
/*
 * Apple AGX Windows ARM64 Winsys & Mesa Honeykrisp UAPI Transport Contract
 *
 * Single source of truth for the AppleAgx.sys D3DKMTEscape / DeviceIoControl
 * wire protocol: directly includes `../../apple-agx/render3d/agx_drm_uapi.h`
 * (32-byte `asi_agx_escape_hdr_t` + flat zero-userptr `asi_agx_*` payloads
 * for opcodes 1..11).
 *
 * Also provides Windows/host-portable definitions of Mesa's Linux Asahi DRM
 * UAPI structs and ioctl numbers (mirroring source/mesa-main/include/drm-uapi/
 * asahi_drm.h) so `agx_win32_drm_ioctl()` translates `DRM_IOCTL_ASAHI_*` calls
 * natively on Windows 11 ARM64 without `<linux/ioctl.h>` or libdrm.
 *
 * Freestanding C11 compatible (<stdint.h>, <stddef.h>, <stdbool.h>).
 */

#ifndef APPLE_AGX_DRM_WIN32_UAPI_H_
#define APPLE_AGX_DRM_WIN32_UAPI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Canonical AppleAgx.sys 1.0.0.3 DxgkDdiEscape wire ABI (32B header + flat payloads) */
#if defined(AGX_WIN32_MESA_OVERLAY)
#include "agx_drm_uapi.h"
#else
#include "../../apple-agx/render3d/agx_drm_uapi.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Section 1: Win32 Device Fallback Constants & Flat Escape Packet Envelopes
 * ========================================================================= */

/*
 * Win32 device symbolic link & buffered IOCTL fallback when D3DKMTEscape
 * cannot reach a display-only KMDOD (AppleAgx0 / APG0*) or WDDM 3D
 * (AppleAgxWddm0 / APG2*) adapter directly:
 *   CTL_CODE(FILE_DEVICE_VIDEO [0x23], 0x800, METHOD_BUFFERED [0], FILE_ANY_ACCESS [0])
 */
#define ASI_AGX_DEVICE_PATH_W      L"\\\\.\\AppleAgx0"
#define ASI_AGX_DEVICE_PATH_A      "\\\\.\\AppleAgx0"
#define ASI_AGX_WDDM_DEVICE_PATH_W L"\\\\.\\AppleAgxWddm0"
#define ASI_AGX_WDDM_DEVICE_PATH_A "\\\\.\\AppleAgxWddm0"
#define IOCTL_APPLE_AGX_ESCAPE     0x00232000u

/* Apple AGX UAT native 16 KiB hardware page size */
#define ASI_AGX_PAGE_SIZE       ((uint64_t)ASI_AGX_VM_PAGE_SIZE)
#define ASI_AGX_PAGE_MASK       (ASI_AGX_PAGE_SIZE - 1ULL)

/* Flat zero-pointer escape envelopes: 32-byte asi_agx_escape_hdr_t + payload */
typedef struct asi_agx_esc_pkt_get_params {
    asi_agx_escape_hdr_t    hdr;
    asi_agx_params_global_t payload;
} asi_agx_esc_pkt_get_params_t;

typedef struct asi_agx_esc_pkt_vm_create {
    asi_agx_escape_hdr_t hdr;
    asi_agx_vm_create_t  payload;
} asi_agx_esc_pkt_vm_create_t;

typedef struct asi_agx_esc_pkt_vm_destroy {
    asi_agx_escape_hdr_t hdr;
    asi_agx_vm_destroy_t payload;
} asi_agx_esc_pkt_vm_destroy_t;

typedef struct asi_agx_esc_pkt_bo_create {
    asi_agx_escape_hdr_t hdr;
    asi_agx_bo_create_t  payload;
} asi_agx_esc_pkt_bo_create_t;

typedef struct asi_agx_esc_pkt_bo_destroy {
    asi_agx_escape_hdr_t hdr;
    asi_agx_bo_destroy_t payload;
} asi_agx_esc_pkt_bo_destroy_t;

typedef struct asi_agx_esc_pkt_bo_get_info {
    asi_agx_escape_hdr_t  hdr;
    asi_agx_bo_get_info_t payload;
} asi_agx_esc_pkt_bo_get_info_t;

typedef struct asi_agx_esc_pkt_vm_bind {
    asi_agx_escape_hdr_t hdr;
    asi_agx_vm_bind_t    payload;
} asi_agx_esc_pkt_vm_bind_t;

typedef struct asi_agx_esc_pkt_queue_create {
    asi_agx_escape_hdr_t   hdr;
    asi_agx_queue_create_t payload;
} asi_agx_esc_pkt_queue_create_t;

typedef struct asi_agx_esc_pkt_queue_destroy {
    asi_agx_escape_hdr_t    hdr;
    asi_agx_queue_destroy_t payload;
} asi_agx_esc_pkt_queue_destroy_t;

typedef struct asi_agx_esc_pkt_submit {
    asi_agx_escape_hdr_t hdr;
    asi_agx_submit_t     payload;
} asi_agx_esc_pkt_submit_t;

typedef struct asi_agx_esc_pkt_syncobj_wait {
    asi_agx_escape_hdr_t   hdr;
    asi_agx_syncobj_wait_t payload;
} asi_agx_esc_pkt_syncobj_wait_t;

/* Swapchain present flags (dispatched via ASI_AGX_CMD_BLIT + ASI_AGX_OP_SYNCOBJ_WAIT) */
#define ASI_AGX_PRESENT_FLAG_VSYNC      (1u << 0)
#define ASI_AGX_PRESENT_FLAG_DIRECTFLIP (1u << 1)

static inline void asi_agx_escape_init_hdr(asi_agx_escape_hdr_t *hdr,
                                           asi_agx_op_t op,
                                           uint32_t payload_bytes) {
    hdr->magic        = ASI_AGX_ESC_MAGIC;
    hdr->version      = ASI_AGX_UAPI_VERSION;
    hdr->op           = (uint32_t)op;
    hdr->flags        = 0u;
    hdr->payload_size = payload_bytes;
    hdr->status       = (int32_t)ASI_AGX_OK;
    hdr->reserved     = 0ULL;
}

static inline uint64_t asi_agx_align_up(uint64_t val, uint64_t align) {
    if (align == 0ULL) {
        return val;
    }
    uint64_t mask = align - 1ULL;
    if (val > (UINT64_MAX - mask)) {
        return 0ULL; /* Overflow sentinel */
    }
    return (val + mask) & ~mask;
}

/* =========================================================================
 * Section 2: Portable Asahi DRM UAPI Mirror (matches asahi_drm.h exactly)
 * ========================================================================= */

#ifndef _ASAHI_DRM_H_

#define DRM_ASAHI_MAX_CLUSTERS 64u

enum drm_asahi_ioctl_id {
    DRM_ASAHI_GET_PARAMS = 0,
    DRM_ASAHI_GET_TIME,
    DRM_ASAHI_VM_CREATE,
    DRM_ASAHI_VM_DESTROY,
    DRM_ASAHI_VM_BIND,
    DRM_ASAHI_GEM_CREATE,
    DRM_ASAHI_GEM_MMAP_OFFSET,
    DRM_ASAHI_GEM_BIND_OBJECT,
    DRM_ASAHI_QUEUE_CREATE,
    DRM_ASAHI_QUEUE_DESTROY,
    DRM_ASAHI_SUBMIT
};

enum drm_asahi_feature {
    DRM_ASAHI_FEATURE_SOFT_FAULTS = (1u << 0)
};

struct drm_asahi_params_global {
    uint64_t features;
    uint32_t gpu_generation;
    uint32_t gpu_variant;
    uint32_t gpu_revision;
    uint32_t chip_id;
    uint32_t num_dies;
    uint32_t num_clusters_total;
    uint32_t num_cores_per_cluster;
    uint32_t max_frequency_khz;
    uint64_t core_masks[DRM_ASAHI_MAX_CLUSTERS];
    uint64_t vm_start;
    uint64_t vm_end;
    uint64_t vm_kernel_min_size;
    uint32_t max_commands_per_submission;
    uint32_t max_attachments;
    uint64_t command_timestamp_frequency_hz;
};

struct drm_asahi_get_params {
    uint32_t param_group;
    uint32_t pad;
    uint64_t pointer;
    uint64_t size;
};

struct drm_asahi_get_time {
    uint64_t flags;
    uint64_t gpu_timestamp;
};

struct drm_asahi_vm_create {
    uint64_t kernel_start;
    uint64_t kernel_end;
    uint32_t vm_id;
    uint32_t pad;
};

struct drm_asahi_vm_destroy {
    uint32_t vm_id;
    uint32_t pad;
};

enum drm_asahi_gem_flags {
    DRM_ASAHI_GEM_WRITEBACK  = (1u << 0),
    DRM_ASAHI_GEM_VM_PRIVATE = (1u << 1)
};

struct drm_asahi_gem_create {
    uint64_t size;
    uint32_t flags;
    uint32_t vm_id;
    uint32_t handle;
    uint32_t pad;
};

struct drm_asahi_gem_mmap_offset {
    uint32_t handle;
    uint32_t flags;
    uint64_t offset;
};

enum drm_asahi_bind_flags {
    DRM_ASAHI_BIND_UNBIND      = (1u << 0),
    DRM_ASAHI_BIND_READ        = (1u << 1),
    DRM_ASAHI_BIND_WRITE       = (1u << 2),
    DRM_ASAHI_BIND_SINGLE_PAGE = (1u << 3)
};

struct drm_asahi_gem_bind_op {
    uint32_t flags;
    uint32_t handle;
    uint64_t offset;
    uint64_t range;
    uint64_t addr;
};

struct drm_asahi_vm_bind {
    uint32_t vm_id;
    uint32_t num_binds;
    uint32_t stride;
    uint32_t pad;
    uint64_t userptr;
};

enum drm_asahi_bind_object_op {
    DRM_ASAHI_BIND_OBJECT_OP_BIND   = 0,
    DRM_ASAHI_BIND_OBJECT_OP_UNBIND = 1
};

enum drm_asahi_bind_object_flags {
    DRM_ASAHI_BIND_OBJECT_USAGE_TIMESTAMPS = (1u << 0)
};

struct drm_asahi_gem_bind_object {
    uint32_t op;
    uint32_t flags;
    uint32_t handle;
    uint32_t vm_id;
    uint64_t offset;
    uint64_t range;
    uint32_t object_handle;
    uint32_t pad;
};

enum drm_asahi_cmd_type {
    DRM_ASAHI_CMD_RENDER               = 0,
    DRM_ASAHI_CMD_COMPUTE              = 1,
    DRM_ASAHI_SET_VERTEX_ATTACHMENTS   = 2,
    DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS = 3,
    DRM_ASAHI_SET_COMPUTE_ATTACHMENTS  = 4
};

enum drm_asahi_priority {
    DRM_ASAHI_PRIORITY_LOW      = 0,
    DRM_ASAHI_PRIORITY_MEDIUM   = 1,
    DRM_ASAHI_PRIORITY_HIGH     = 2,
    DRM_ASAHI_PRIORITY_REALTIME = 3
};

struct drm_asahi_queue_create {
    uint32_t flags;
    uint32_t vm_id;
    uint32_t priority;
    uint32_t queue_id;
    uint64_t usc_exec_base;
};

struct drm_asahi_queue_destroy {
    uint32_t queue_id;
    uint32_t pad;
};

enum drm_asahi_sync_type {
    DRM_ASAHI_SYNC_SYNCOBJ          = 0,
    DRM_ASAHI_SYNC_TIMELINE_SYNCOBJ = 1
};

struct drm_asahi_sync {
    uint32_t sync_type;
    uint32_t handle;
    uint64_t timeline_value;
};

#define DRM_ASAHI_BARRIER_NONE 0xFFFFu

struct drm_asahi_cmd_header {
    uint16_t cmd_type;
    uint16_t size;
    uint16_t vdm_barrier;
    uint16_t cdm_barrier;
};

struct drm_asahi_submit {
    uint64_t syncs;
    uint64_t cmdbuf;
    uint32_t flags;
    uint32_t queue_id;
    uint32_t in_sync_count;
    uint32_t out_sync_count;
    uint32_t cmdbuf_size;
    uint32_t pad;
};

struct drm_asahi_attachment {
    uint64_t pointer;
    uint64_t size;
    uint32_t pad;
    uint32_t flags;
};

struct drm_asahi_zls_buffer {
    uint64_t base;
    uint64_t comp_base;
    uint32_t stride;
    uint32_t comp_stride;
};

struct drm_asahi_helper_program {
    uint32_t binary;
    uint32_t cfg;
    uint64_t data;
};

struct drm_asahi_bg_eot {
    uint32_t usc;
    uint32_t rsrc_spec;
};

struct drm_asahi_timestamp {
    uint32_t handle;
    uint32_t offset;
};

struct drm_asahi_timestamps {
    struct drm_asahi_timestamp start;
    struct drm_asahi_timestamp end;
};

struct drm_asahi_cmd_render {
    uint32_t                        flags;
    uint32_t                        isp_zls_pixels;
    uint64_t                        vdm_ctrl_stream_base;
    struct drm_asahi_helper_program vertex_helper;
    struct drm_asahi_helper_program fragment_helper;
    uint64_t                        isp_scissor_base;
    uint64_t                        isp_dbias_base;
    uint64_t                        isp_oclqry_base;
    struct drm_asahi_zls_buffer     depth;
    struct drm_asahi_zls_buffer     stencil;
    uint64_t                        zls_ctrl;
    uint64_t                        ppp_multisamplectl;
    uint64_t                        sampler_heap;
    uint32_t                        ppp_ctrl;
    uint16_t                        width_px;
    uint16_t                        height_px;
    uint16_t                        layers;
    uint16_t                        sampler_count;
    uint8_t                         utile_width_px;
    uint8_t                         utile_height_px;
    uint8_t                         samples;
    uint8_t                         sample_size_B;
    uint32_t                        isp_merge_upper_x;
    uint32_t                        isp_merge_upper_y;
    struct drm_asahi_bg_eot         bg;
    struct drm_asahi_bg_eot         eot;
    struct drm_asahi_bg_eot         partial_bg;
    struct drm_asahi_bg_eot         partial_eot;
    uint32_t                        isp_bgobjdepth;
    uint32_t                        isp_bgobjvals;
    struct drm_asahi_timestamps     ts_vtx;
    struct drm_asahi_timestamps     ts_frag;
};

struct drm_asahi_cmd_compute {
    uint32_t                        flags;
    uint32_t                        sampler_count;
    uint64_t                        cdm_ctrl_stream_base;
    uint64_t                        cdm_ctrl_stream_end;
    uint64_t                        sampler_heap;
    struct drm_asahi_helper_program helper;
    struct drm_asahi_timestamps     ts;
};

/* Core DRM GEM / Syncobj structs mirrored for Win32 translation */
struct drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};

#define DRM_SYNCOBJ_CREATE_SIGNALED            (1u << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL        (1u << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT (1u << 1)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE  (1u << 2)

struct drm_syncobj_create {
    uint32_t handle;
    uint32_t flags;
};

struct drm_syncobj_destroy {
    uint32_t handle;
    uint32_t pad;
};

struct drm_syncobj_wait {
    uint64_t handles;
    int64_t  timeout_nsec;
    uint32_t count_handles;
    uint32_t flags;
    uint32_t first_signaled;
    uint32_t pad;
};

struct drm_syncobj_timeline_wait {
    uint64_t handles;
    uint64_t points;
    int64_t  timeout_nsec;
    uint32_t count_handles;
    uint32_t flags;
    uint32_t first_signaled;
    uint32_t pad;
};

/* Portable Linux DRM-style ioctl number builder ('d' = 0x64, DRM_COMMAND_BASE = 0x40) */
#define AGX_WIN32_IOC_NONE  0u
#define AGX_WIN32_IOC_WRITE 1u
#define AGX_WIN32_IOC_READ  2u
#define AGX_WIN32_IOC(dir, type, nr, size) \
    (((uint32_t)(dir) << 30) | (((uint32_t)(size) & 0x3FFFu) << 16) | \
     (((uint32_t)(type) & 0xFFu) << 8) | ((uint32_t)(nr) & 0xFFu))

#define AGX_WIN32_DRM_IOCTL_BASE 0x64u /* 'd' */
#define AGX_WIN32_DRM_CMD_BASE   0x40u

#define DRM_IOCTL_GEM_CLOSE \
    AGX_WIN32_IOC(AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, 0x09u, sizeof(struct drm_gem_close))
#define DRM_IOCTL_SYNCOBJ_CREATE \
    AGX_WIN32_IOC(AGX_WIN32_IOC_READ | AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, 0xBFu, sizeof(struct drm_syncobj_create))
#define DRM_IOCTL_SYNCOBJ_DESTROY \
    AGX_WIN32_IOC(AGX_WIN32_IOC_READ | AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, 0xC0u, sizeof(struct drm_syncobj_destroy))
#define DRM_IOCTL_SYNCOBJ_WAIT \
    AGX_WIN32_IOC(AGX_WIN32_IOC_READ | AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, 0xC3u, sizeof(struct drm_syncobj_wait))
#define DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT \
    AGX_WIN32_IOC(AGX_WIN32_IOC_READ | AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, 0xCAu, sizeof(struct drm_syncobj_timeline_wait))

#define DRM_IOCTL_ASAHI_GET_PARAMS \
    AGX_WIN32_IOC(AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_GET_PARAMS, sizeof(struct drm_asahi_get_params))
#define DRM_IOCTL_ASAHI_GET_TIME \
    AGX_WIN32_IOC(AGX_WIN32_IOC_READ | AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_GET_TIME, sizeof(struct drm_asahi_get_time))
#define DRM_IOCTL_ASAHI_VM_CREATE \
    AGX_WIN32_IOC(AGX_WIN32_IOC_READ | AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_VM_CREATE, sizeof(struct drm_asahi_vm_create))
#define DRM_IOCTL_ASAHI_VM_DESTROY \
    AGX_WIN32_IOC(AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_VM_DESTROY, sizeof(struct drm_asahi_vm_destroy))
#define DRM_IOCTL_ASAHI_VM_BIND \
    AGX_WIN32_IOC(AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_VM_BIND, sizeof(struct drm_asahi_vm_bind))
#define DRM_IOCTL_ASAHI_GEM_CREATE \
    AGX_WIN32_IOC(AGX_WIN32_IOC_READ | AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_GEM_CREATE, sizeof(struct drm_asahi_gem_create))
#define DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET \
    AGX_WIN32_IOC(AGX_WIN32_IOC_READ | AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_GEM_MMAP_OFFSET, sizeof(struct drm_asahi_gem_mmap_offset))
#define DRM_IOCTL_ASAHI_GEM_BIND_OBJECT \
    AGX_WIN32_IOC(AGX_WIN32_IOC_READ | AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_GEM_BIND_OBJECT, sizeof(struct drm_asahi_gem_bind_object))
#define DRM_IOCTL_ASAHI_QUEUE_CREATE \
    AGX_WIN32_IOC(AGX_WIN32_IOC_READ | AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_QUEUE_CREATE, sizeof(struct drm_asahi_queue_create))
#define DRM_IOCTL_ASAHI_QUEUE_DESTROY \
    AGX_WIN32_IOC(AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_QUEUE_DESTROY, sizeof(struct drm_asahi_queue_destroy))
#define DRM_IOCTL_ASAHI_SUBMIT \
    AGX_WIN32_IOC(AGX_WIN32_IOC_WRITE, AGX_WIN32_DRM_IOCTL_BASE, AGX_WIN32_DRM_CMD_BASE + DRM_ASAHI_SUBMIT, sizeof(struct drm_asahi_submit))

#endif /* _ASAHI_DRM_H_ */

/* Compile-time ABI layout checks for flat packet envelopes & DRM mirror */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(asi_agx_esc_pkt_get_params_t)    == 32u + 608u,  "pkt_get_params size");
_Static_assert(sizeof(asi_agx_esc_pkt_vm_create_t)     == 32u + 32u,   "pkt_vm_create size");
_Static_assert(sizeof(asi_agx_esc_pkt_vm_destroy_t)    == 32u + 8u,    "pkt_vm_destroy size");
_Static_assert(sizeof(asi_agx_esc_pkt_bo_create_t)     == 32u + 40u,   "pkt_bo_create size");
_Static_assert(sizeof(asi_agx_esc_pkt_bo_destroy_t)    == 32u + 8u,    "pkt_bo_destroy size");
_Static_assert(sizeof(asi_agx_esc_pkt_bo_get_info_t)   == 32u + 40u,   "pkt_bo_get_info size");
_Static_assert(sizeof(asi_agx_esc_pkt_vm_bind_t)       == 32u + 536u,  "pkt_vm_bind size");
_Static_assert(sizeof(asi_agx_esc_pkt_queue_create_t)  == 32u + 24u,   "pkt_queue_create size");
_Static_assert(sizeof(asi_agx_esc_pkt_queue_destroy_t) == 32u + 8u,    "pkt_queue_destroy size");
_Static_assert(sizeof(asi_agx_esc_pkt_submit_t)        == 32u + 1088u, "pkt_submit size");
_Static_assert(sizeof(asi_agx_esc_pkt_syncobj_wait_t)  == 32u + 136u,  "pkt_syncobj_wait size");
_Static_assert((sizeof(struct drm_asahi_params_global) % 8u) == 0u,    "drm_params_global 8B aligned");
_Static_assert(sizeof(struct drm_asahi_gem_bind_op)    == 32u,         "gem_bind_op 32B");
_Static_assert(sizeof(struct drm_asahi_cmd_header)     == 8u,          "cmd_header 8B");
_Static_assert(sizeof(struct drm_asahi_sync)           == 16u,         "drm_asahi_sync 16B");
_Static_assert(sizeof(struct drm_asahi_submit)         == 40u,         "drm_asahi_submit 40B");
#endif

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_DRM_WIN32_UAPI_H_ */

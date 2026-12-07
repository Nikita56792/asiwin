/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX Asahi-DRM Kernel <-> Usermode Escape & IOCTL ABI
 *
 * Mirrors Mesa Honeykrisp's upstream `include/drm-uapi/asahi_drm.h` semantics
 * over a flat, fixed-width, naturally 8-byte-aligned wire protocol suitable
 * for Windows WDDM `D3DKMTEscape` (`DxgkDdiEscape`) and IOCTL transport.
 *
 * Wire contract rules (matching Panthor / Asahi UAPI):
 *  - Every struct is naturally aligned to 8 bytes with zero implicit padding.
 *  - All `pad` / `reserved` fields MUST be zeroed by caller and are validated
 *    by the kernel bridge.
 *  - No raw CPU pointers are embedded inside escape payloads; `Dxgkrnl`
 *    probes and copies the entire flat escape buffer cleanly across privilege
 *    boundaries.
 *
 * Freestanding C11 (requires only <stdint.h>).
 */

#ifndef APPLE_AGX_RENDER3D_DRM_UAPI_H_
#define APPLE_AGX_RENDER3D_DRM_UAPI_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shared escape envelope magic ("SAGX") & ABI version */
#define ASI_AGX_ESC_MAGIC            0x58474153u /* 'S','A','G','X' little-endian */
#define ASI_AGX_UAPI_VERSION         1u

/* Architectural & batch limits */
#define ASI_AGX_MAX_CLUSTERS         64u
#define ASI_AGX_VM_PAGE_SIZE         16384u      /* Native Apple AGX UAT 16 KiB page */
#define ASI_AGX_MAX_BINDS_PER_OP     16u
#define ASI_AGX_MAX_SUBMIT_CMDS      16u
#define ASI_AGX_MAX_SUBMIT_SYNCS     8u
#define ASI_AGX_MAX_WAIT_HANDLES     8u
#define ASI_AGX_MAX_COMMANDS_LIMIT   64u
#define ASI_AGX_MAX_ATTACHMENTS      64u
#define ASI_AGX_BARRIER_NONE         0xFFFFu     /* Matches DRM_ASAHI_BARRIER_NONE */
#define ASI_AGX_TIMESTAMP_FREQ_HZ    24000000ULL /* Apple Silicon 24 MHz ARM/FW counter */
#define ASI_AGX_MAX_WAIT_TIMEOUT_NS  5000000000ULL /* 5s bounded wait ceiling */

/* Kernel bridge return status codes (written to asi_agx_escape_hdr_t::status) */
typedef enum asi_agx_status {
    ASI_AGX_OK                  =  0,
    ASI_AGX_ERR_INVALID_ARG     = -1,
    ASI_AGX_ERR_BAD_MAGIC       = -2,
    ASI_AGX_ERR_BAD_VERSION     = -3,
    ASI_AGX_ERR_BUFFER_TOO_SMALL = -4,
    ASI_AGX_ERR_UNSUPPORTED_OP  = -5,
    ASI_AGX_ERR_INVALID_HANDLE  = -6,
    ASI_AGX_ERR_NO_MEMORY       = -7,
    ASI_AGX_ERR_OUT_OF_RANGE    = -8,
    ASI_AGX_ERR_MISALIGNED      = -9,
    ASI_AGX_ERR_BUSY            = -10,
    ASI_AGX_ERR_TIMEOUT         = -11,
    ASI_AGX_ERR_NOT_READY       = -12,
    ASI_AGX_ERR_HW_FAULT        = -13,
    ASI_AGX_ERR_PERMISSION      = -14
} asi_agx_status_t;

/* Honeykrisp / Asahi-DRM operation opcodes */
typedef enum asi_agx_op {
    ASI_AGX_OP_GET_PARAMS    = 1u,
    ASI_AGX_OP_VM_CREATE     = 2u,
    ASI_AGX_OP_VM_DESTROY    = 3u,
    ASI_AGX_OP_BO_CREATE     = 4u,
    ASI_AGX_OP_BO_DESTROY    = 5u,
    ASI_AGX_OP_BO_GET_INFO   = 6u,
    ASI_AGX_OP_VM_BIND       = 7u,
    ASI_AGX_OP_QUEUE_CREATE  = 8u,
    ASI_AGX_OP_QUEUE_DESTROY = 9u,
    ASI_AGX_OP_SUBMIT        = 10u,
    ASI_AGX_OP_SYNCOBJ_WAIT  = 11u
} asi_agx_op_t;

/* Feature bitmask reported in asi_agx_params_global_t::features */
#define ASI_AGX_FEAT_SOFT_FAULTS          (1ULL << 0) /* Matches DRM_ASAHI_FEATURE_SOFT_FAULTS */
#define ASI_AGX_FEAT_SUPPORTS_64KB_PAGES  (1ULL << 1) /* WDDM 64 KiB -> 4x16 KiB UAT fast-path */
#define ASI_AGX_FEAT_SUPPORTS_LARGE_UAT   (1ULL << 2) /* 2 MiB contiguous + 32 MiB L2 blocks */
#define ASI_AGX_FEAT_COHERENT_UNIFIED_MEM (1ULL << 3) /* _CCA=1 zero-copy CPU+GPU coherency */
#define ASI_AGX_FEAT_64BIT_ATOMICS        (1ULL << 4)
#define ASI_AGX_FEAT_HW_RAYTRACING        (1ULL << 5)
#define ASI_AGX_FEAT_MESH_SHADERS         (1ULL << 6)
#define ASI_AGX_FEAT_DYNAMIC_CACHING      (1ULL << 7)

/* BO creation flags (bits 0..1 match enum drm_asahi_gem_flags) */
#define ASI_AGX_BO_FLAG_WRITEBACK         (1u << 0) /* DRM_ASAHI_GEM_WRITEBACK */
#define ASI_AGX_BO_FLAG_VM_PRIVATE        (1u << 1) /* DRM_ASAHI_GEM_VM_PRIVATE */
#define ASI_AGX_BO_FLAG_COHERENT          (1u << 2) /* _CCA=1 outer-shareable unified mem */
#define ASI_AGX_BO_FLAGS_VALID_MASK       0x00000007u

/* VM bind flags (bits 0..3 match enum drm_asahi_bind_flags) */
#define ASI_AGX_BIND_UNBIND               (1u << 0) /* DRM_ASAHI_BIND_UNBIND */
#define ASI_AGX_BIND_READ                 (1u << 1) /* DRM_ASAHI_BIND_READ */
#define ASI_AGX_BIND_WRITE                (1u << 2) /* DRM_ASAHI_BIND_WRITE */
#define ASI_AGX_BIND_SINGLE_PAGE          (1u << 3) /* DRM_ASAHI_BIND_SINGLE_PAGE */
#define ASI_AGX_BIND_FLAGS_VALID_MASK     0x0000000Fu

/* Queue scheduling priority (matches enum drm_asahi_priority) */
typedef enum asi_agx_queue_priority {
    ASI_AGX_PRIORITY_LOW      = 0u,
    ASI_AGX_PRIORITY_MEDIUM   = 1u,
    ASI_AGX_PRIORITY_HIGH     = 2u,
    ASI_AGX_PRIORITY_REALTIME = 3u
} asi_agx_queue_priority_t;

/* Queue pipe capability flags */
#define ASI_AGX_QUEUE_CAP_RENDER          (1u << 0) /* TA + 3D TBDR */
#define ASI_AGX_QUEUE_CAP_COMPUTE         (1u << 1) /* CDM Compute */
#define ASI_AGX_QUEUE_CAP_BLIT            (1u << 2) /* Async Copy/Blit DMA */
#define ASI_AGX_QUEUE_CAP_ALL             0x00000007u

/* Command types for ASI_AGX_OP_SUBMIT */
typedef enum asi_agx_cmd_kind {
    ASI_AGX_CMD_RENDER_TA_3D = 0u, /* Combined TA + 3D pass with HW TA->3D barrier */
    ASI_AGX_CMD_COMPUTE      = 1u, /* Compute CDM dispatch */
    ASI_AGX_CMD_BLIT         = 2u, /* Async Copy/Blit DMA */
    ASI_AGX_CMD_TA_ONLY      = 3u, /* Standalone TA binning */
    ASI_AGX_CMD_3D_ONLY      = 4u  /* Standalone 3D fragment */
} asi_agx_cmd_kind_t;

/* Render flags (matches enum drm_asahi_render_flags) */
#define ASI_AGX_RENDER_VERTEX_SCRATCH       (1u << 0)
#define ASI_AGX_RENDER_PROCESS_EMPTY_TILES  (1u << 1)
#define ASI_AGX_RENDER_NO_VERTEX_CLUSTERING (1u << 2)
#define ASI_AGX_RENDER_DBIAS_IS_INT         (1u << 18)

/* Sync object item type (matches enum drm_asahi_sync_type) */
typedef enum asi_agx_sync_type {
    ASI_AGX_SYNC_SYNCOBJ          = 0u,
    ASI_AGX_SYNC_TIMELINE_SYNCOBJ = 1u
} asi_agx_sync_type_t;

/* Syncobj wait flags */
#define ASI_AGX_WAIT_FLAG_ALL             (1u << 0) /* Wait for all handles (else any) */
#define ASI_AGX_WAIT_FLAG_POLL_ONLY       (1u << 1) /* Non-blocking poll */
#define ASI_AGX_WAIT_FLAGS_VALID_MASK     0x00000003u

/* ==========================================================================
 * Shared Escape Envelope Header (32 bytes, 8-byte aligned)
 * ========================================================================== */

typedef struct asi_agx_escape_hdr {
    uint32_t magic;        /* In:  ASI_AGX_ESC_MAGIC (0x58474153 "SAGX") */
    uint32_t version;      /* In:  ASI_AGX_UAPI_VERSION (1) */
    uint32_t op;           /* In:  asi_agx_op_t */
    uint32_t flags;        /* In:  Reserved request flags (MBZ) */
    uint32_t payload_size; /* In:  Byte size of payload immediately following header */
    int32_t  status;       /* Out: asi_agx_status_t (0 on success, <0 on error) */
    uint64_t reserved;     /* In:  MBZ */
} asi_agx_escape_hdr_t;

/* ==========================================================================
 * 1. ASI_AGX_OP_GET_PARAMS (matches drm_asahi_params_global)
 * ========================================================================== */

typedef struct asi_agx_params_global {
    uint64_t features;                   /* ASI_AGX_FEAT_* */
    uint32_t gpu_generation;             /* 13 (G13), 14 (G14), 16 (G16) */
    uint32_t gpu_variant;                /* ASCII char: 'G', 'S', 'C', 'X' */
    uint32_t gpu_revision;               /* BCD revision, e.g. 0x00 for A0 */
    uint32_t chip_id;                    /* e.g. 0x8103, 0x8112, 0x6041 */
    uint32_t num_dies;                   /* Number of SoC dies */
    uint32_t num_clusters_total;         /* Total GPU clusters across all dies */
    uint32_t num_cores_per_cluster;      /* Logical cores per cluster */
    uint32_t max_frequency_khz;          /* P-max turbo clock in kHz */
    uint64_t core_masks[ASI_AGX_MAX_CLUSTERS]; /* Enabled core bitmask per cluster */
    uint32_t vm_page_size;               /* 16384 (16 KiB native UAT page) */
    uint32_t max_commands_per_submission;/* Firmware command batch limit */
    uint64_t vm_user_start;              /* Valid user GPU VA range start */
    uint64_t vm_user_end;                /* Valid user GPU VA range end */
    uint64_t vm_kernel_min_size;         /* Minimum kernel VA carveout size */
    uint64_t timestamp_frequency_hz;     /* Command timestamp timebase (24 MHz) */
    uint32_t max_attachments;            /* Max attachments per command */
    uint32_t max_gpu_cores;              /* Total active GPU cores */
    uint32_t uat_va_bits;                /* 39 (M1/M2) or 40 (M4/M4 Max) */
    uint32_t uat_pa_bits;                /* 40 or 42 */
} asi_agx_params_global_t;

/* ==========================================================================
 * 2. ASI_AGX_OP_VM_CREATE / ASI_AGX_OP_VM_DESTROY
 * ========================================================================== */

typedef struct asi_agx_vm_create {
    uint64_t kernel_start; /* In:  Optional kernel VA carveout start (0 = auto) */
    uint64_t kernel_end;   /* In:  Optional kernel VA carveout end (0 = auto) */
    uint64_t owner_pid;    /* In:  Optional process identifier */
    uint32_t vm_id;        /* Out: Allocated VM handle (>0) */
    uint32_t uat_asid;     /* Out: Allocated hardware UAT ASID (1..62) */
} asi_agx_vm_create_t;

typedef struct asi_agx_vm_destroy {
    uint32_t vm_id;        /* In:  VM handle to destroy */
    uint32_t pad;          /* In:  MBZ */
} asi_agx_vm_destroy_t;

/* ==========================================================================
 * 3. ASI_AGX_OP_BO_CREATE / ASI_AGX_OP_BO_DESTROY / ASI_AGX_OP_BO_GET_INFO
 * ========================================================================== */

typedef struct asi_agx_bo_create {
    uint64_t size;           /* In/Out: Byte size (rounded up to 16 KiB) */
    uint64_t phys_addr_hint; /* In:     Optional 16 KiB-aligned PA (0 = auto) */
    uint32_t flags;          /* In:     ASI_AGX_BO_FLAG_* */
    uint32_t vm_id;          /* In:     Owner VM ID if ASI_AGX_BO_FLAG_VM_PRIVATE */
    uint32_t bo_handle;      /* Out:    Allocated BO handle (>0) */
    uint32_t page_size;      /* Out:    Backing granule (16K / 64K / 2M) */
    uint64_t phys_addr;      /* Out:    16 KiB-aligned backing physical address */
} asi_agx_bo_create_t;

typedef struct asi_agx_bo_destroy {
    uint32_t bo_handle;    /* In:  BO handle to destroy */
    uint32_t pad;          /* In:  MBZ */
} asi_agx_bo_destroy_t;

typedef struct asi_agx_bo_get_info {
    uint32_t bo_handle;    /* In:  BO handle to inspect */
    uint32_t flags;        /* Out: ASI_AGX_BO_FLAG_* */
    uint64_t size;         /* Out: 16 KiB-aligned byte size */
    uint64_t phys_addr;    /* Out: Backing physical address */
    uint64_t mmap_offset;  /* Out: CPU mapping token / offset */
    uint32_t vm_id;        /* Out: Private owner VM ID (0 if shared) */
    uint32_t bind_count;   /* Out: Active GPU VA bindings referencing this BO */
} asi_agx_bo_get_info_t;

/* ==========================================================================
 * 4. ASI_AGX_OP_VM_BIND (batched UAT bind/unbind + coalesced TLBI)
 * ========================================================================== */

typedef struct asi_agx_vm_bind_op {
    uint32_t flags;        /* In:  ASI_AGX_BIND_* */
    uint32_t bo_handle;    /* In:  BO handle (must be 0 for UNBIND) */
    uint64_t bo_offset;    /* In:  16 KiB-aligned offset inside BO (0 for UNBIND) */
    uint64_t range;        /* In:  16 KiB-aligned byte span to bind/unbind */
    uint64_t gpu_va;       /* In:  16 KiB-aligned target GPU VA */
} asi_agx_vm_bind_op_t;

typedef struct asi_agx_vm_bind {
    uint32_t vm_id;               /* In:  Target VM handle */
    uint32_t num_binds;           /* In:  Count of valid ops[] (1..ASI_AGX_MAX_BINDS_PER_OP) */
    uint32_t uat_entries_written; /* Out: Total 16 KiB UAT PTEs updated */
    uint32_t tlbi_flushes_issued; /* Out: Coalesced TLBI ASIDE1OS flushes issued */
    uint32_t contig_2mb_blocks;   /* Out: 2 MiB contiguous TLB blocks emitted */
    uint32_t fastpath_64k_batches;/* Out: 64 KiB fast-path batches emitted */
    asi_agx_vm_bind_op_t ops[ASI_AGX_MAX_BINDS_PER_OP];
} asi_agx_vm_bind_t;

/* ==========================================================================
 * 5. ASI_AGX_OP_QUEUE_CREATE / ASI_AGX_OP_QUEUE_DESTROY
 * ========================================================================== */

typedef struct asi_agx_queue_create {
    uint32_t flags;         /* In:  ASI_AGX_QUEUE_CAP_* (0 => ALL) */
    uint32_t vm_id;         /* In:  VM handle this queue executes within */
    uint32_t priority;      /* In:  asi_agx_queue_priority_t */
    uint32_t queue_id;      /* Out: Allocated queue handle (>0) */
    uint64_t usc_exec_base; /* In:  4 GiB USC shader carveout base GPU VA */
} asi_agx_queue_create_t;

typedef struct asi_agx_queue_destroy {
    uint32_t queue_id;      /* In:  Queue handle to destroy */
    uint32_t pad;           /* In:  MBZ */
} asi_agx_queue_destroy_t;

/* ==========================================================================
 * 6. ASI_AGX_OP_SUBMIT (batched TA/3D/Compute/Blit + TVB + P-max boost)
 * ========================================================================== */

typedef struct asi_agx_sync_item {
    uint32_t sync_type;      /* In:  asi_agx_sync_type_t */
    uint32_t handle;         /* In/Out: Syncobj handle (0 = auto-create for out_sync) */
    uint64_t timeline_value; /* In:  Timeline point (for TIMELINE_SYNCOBJ) */
} asi_agx_sync_item_t;

typedef struct asi_agx_submit_cmd {
    uint32_t cmd_kind;             /* In:  asi_agx_cmd_kind_t */
    uint32_t flags;                /* In:  ASI_AGX_RENDER_* / command flags */
    uint64_t vdm_or_cdm_gpu_va;    /* In:  64B-aligned TA/CDM/Blit control stream VA */
    uint64_t frag_cmd_gpu_va;      /* In:  Optional 3D fragment stream VA (0 = auto) */
    uint32_t cmd_bytes;            /* In:  Primary command stream size (bytes) */
    uint32_t frag_cmd_bytes;       /* In:  Fragment command stream size (bytes) */
    uint16_t width_px;             /* In:  Framebuffer width (for TVB auto-scale) */
    uint16_t height_px;            /* In:  Framebuffer height (for TVB auto-scale) */
    uint32_t estimated_primitives; /* In:  Optional primitive count hint for TVB */
    uint16_t vdm_barrier;          /* In:  VDM barrier index or ASI_AGX_BARRIER_NONE */
    uint16_t cdm_barrier;          /* In:  CDM barrier index or ASI_AGX_BARRIER_NONE */
    uint32_t pad;                  /* In:  MBZ */
} asi_agx_submit_cmd_t;

typedef struct asi_agx_submit {
    uint32_t queue_id;             /* In:  Target queue handle */
    uint32_t flags;                /* In:  MBZ */
    uint32_t cmd_count;            /* In:  1..ASI_AGX_MAX_SUBMIT_CMDS */
    uint32_t in_sync_count;        /* In:  0..ASI_AGX_MAX_SUBMIT_SYNCS */
    uint32_t out_sync_count;       /* In:  0..ASI_AGX_MAX_SUBMIT_SYNCS */
    uint32_t packets_submitted;    /* Out: Total FW packets queued across pipes */
    uint64_t submit_tick_ms;       /* In:  Optional host tick ms (0 = bridge clock) */
    uint64_t out_fence;            /* Out: Monotone fence assigned to this submit */
    uint32_t out_hw_stamp;         /* Out: Last hardware stamp assigned */
    uint32_t doorbells_rung;       /* Out: Coalesced ASC doorbells rung */
    uint32_t tvb_blocks_reserved;  /* Out: TVB parameter buffer blocks reserved */
    uint32_t applied_pstate;       /* Out: Power governor P-state after boost */
    uint32_t applied_freq_mhz;     /* Out: GPU frequency (MHz) after boost */
    uint32_t syncobj_handle;       /* Out: Primary completion syncobj handle */
    asi_agx_sync_item_t  in_syncs[ASI_AGX_MAX_SUBMIT_SYNCS];
    asi_agx_sync_item_t  out_syncs[ASI_AGX_MAX_SUBMIT_SYNCS];
    asi_agx_submit_cmd_t cmds[ASI_AGX_MAX_SUBMIT_CMDS];
} asi_agx_submit_t;

/* ==========================================================================
 * 7. ASI_AGX_OP_SYNCOBJ_WAIT (polled/signaled fence wait with bounded timeout)
 * ========================================================================== */

typedef struct asi_agx_syncobj_wait {
    uint32_t count;                            /* In:  1..ASI_AGX_MAX_WAIT_HANDLES */
    uint32_t flags;                            /* In:  ASI_AGX_WAIT_FLAG_* */
    uint64_t timeout_ns;                       /* In:  Bounded timeout (ns) */
    uint64_t target_fence;                     /* In:  Direct fence wait when handles[0]==0 */
    uint32_t handles[ASI_AGX_MAX_WAIT_HANDLES];/* In:  Syncobj handles */
    uint64_t points[ASI_AGX_MAX_WAIT_HANDLES]; /* In:  Timeline points (0 = handle's fence) */
    uint32_t first_signaled;                   /* Out: Index of first signaled handle */
    uint32_t signaled_mask;                    /* Out: Bitmask of signaled handles */
    uint64_t completed_fence;                  /* Out: Current GPU completed fence */
} asi_agx_syncobj_wait_t;

/* Compile-time ABI layout verification (natural 8-byte alignment, zero padding) */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(asi_agx_escape_hdr_t)    == 32u,   "asi_agx_escape_hdr_t ABI size");
_Static_assert(sizeof(asi_agx_params_global_t) == 608u,  "asi_agx_params_global_t ABI size");
_Static_assert(sizeof(asi_agx_vm_create_t)     == 32u,   "asi_agx_vm_create_t ABI size");
_Static_assert(sizeof(asi_agx_vm_destroy_t)    == 8u,    "asi_agx_vm_destroy_t ABI size");
_Static_assert(sizeof(asi_agx_bo_create_t)     == 40u,   "asi_agx_bo_create_t ABI size");
_Static_assert(sizeof(asi_agx_bo_destroy_t)    == 8u,    "asi_agx_bo_destroy_t ABI size");
_Static_assert(sizeof(asi_agx_bo_get_info_t)   == 40u,   "asi_agx_bo_get_info_t ABI size");
_Static_assert(sizeof(asi_agx_vm_bind_op_t)    == 32u,   "asi_agx_vm_bind_op_t ABI size");
_Static_assert(sizeof(asi_agx_vm_bind_t)       == 536u,  "asi_agx_vm_bind_t ABI size");
_Static_assert(sizeof(asi_agx_queue_create_t)  == 24u,   "asi_agx_queue_create_t ABI size");
_Static_assert(sizeof(asi_agx_queue_destroy_t) == 8u,    "asi_agx_queue_destroy_t ABI size");
_Static_assert(sizeof(asi_agx_sync_item_t)     == 16u,   "asi_agx_sync_item_t ABI size");
_Static_assert(sizeof(asi_agx_submit_cmd_t)    == 48u,   "asi_agx_submit_cmd_t ABI size");
_Static_assert(sizeof(asi_agx_submit_t)        == 1088u, "asi_agx_submit_t ABI size");
_Static_assert(sizeof(asi_agx_syncobj_wait_t)  == 136u,  "asi_agx_syncobj_wait_t ABI size");
#endif

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_RENDER3D_DRM_UAPI_H_ */

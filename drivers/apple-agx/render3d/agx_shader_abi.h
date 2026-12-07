/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX D3D12 UMD (dxil-spirv -> Mesa NIR->AGX2) <-> KMD Shader Pipeline ABI
 *
 * Defines:
 *  - Binary shader blob contract & integrity validation
 *  - D3D12 Feature Level & Shader Model gating:
 *      * G13 (M1):        FL 12_1 + SM 6.5 (no 64-bit atomics)
 *      * G14 (M2 family): FL 12_1 + SM 6.6 (64-bit atomics + dynamic resources)
 *      * G16/G16X (M4):   FL 12_1 + SM 6.6 + dynamic caching / RT / mesh
 *  - D3D12 Root Signature -> AGX USC uniform buffer & bindless descriptor heap layout
 *  - Deterministic 128-bit Pipeline State Object (PSO) cache key generator
 *
 * Freestanding C11 (zero libc/malloc dependencies).
 */

#ifndef APPLE_AGX_RENDER3D_SHADER_ABI_H_
#define APPLE_AGX_RENDER3D_SHADER_ABI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "agx_hw_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Binary shader ABI header constants */
#define AGX_SHADER_ABI_MAGIC             0x32584741u /* "AGX2" little-endian */
#define AGX_SHADER_ABI_VERSION           0x00010000u /* v1.0 */
#define AGX_SHADER_USC_CODE_ALIGN        16u
#define AGX_USC_MAX_HALF_GPRS            256u
#define AGX_USC_MAX_UNIFORM_HALF_REGS    512u
#define AGX_USC_MAX_THREADGROUP_BYTES    32768u
#define AGX_USC_SYSTEM_UNIFORM_HALF_REGS 16u /* 32 bytes reserved for heap/root header */

/* D3D12 constants */
#define AGX_D3D_FEATURE_LEVEL_12_1       0xC100u
#define AGX_D3D12_MAX_ROOT_PARAMS        32u
#define AGX_D3D12_MAX_ROOT_DWORDS        64u
#define AGX_D3D12_MAX_RENDER_TARGETS     8u
#define AGX_BINDLESS_TEX_DESC_STRIDE     64u /* 64B AGX texture/buffer descriptor */
#define AGX_BINDLESS_SAMPLER_DESC_STRIDE 32u /* 32B AGX sampler descriptor */
#define AGX_USC_MAX_UNIFORM_WORDS        16u

/* Shader binary capability requirement flags */
#define AGX_SHADER_FLAG_NONE                   0u
#define AGX_SHADER_FLAG_USES_64BIT_ATOMICS     (1u << 0) /* Requires SM 6.6 / G14+ */
#define AGX_SHADER_FLAG_USES_DYNAMIC_RESOURCES (1u << 1) /* SM 6.6 heap indexing */
#define AGX_SHADER_FLAG_USES_WAVE_OPS          (1u << 2) /* Wave32 intrinsics */
#define AGX_SHADER_FLAG_USES_RAYTRACING        (1u << 3) /* G16+ HW RT */
#define AGX_SHADER_FLAG_USES_MESH_SHADERS      (1u << 4) /* G16+ Mesh/Amp */
#define AGX_SHADER_FLAG_USES_G13X_COHERENCY    (1u << 5)

/* Root signature flags (mirrors D3D12_ROOT_SIGNATURE_FLAGS subset) */
#define AGX_ROOT_SIG_FLAG_NONE                       0u
#define AGX_ROOT_SIG_FLAG_ALLOW_INPUT_ASSEMBLER      (1u << 0)
#define AGX_ROOT_SIG_FLAG_CBV_SRV_UAV_HEAP_DIRECT    (1u << 1) /* SM 6.6 */
#define AGX_ROOT_SIG_FLAG_SAMPLER_HEAP_DIRECT        (1u << 2) /* SM 6.6 */

/* Shader stage visibility mask bits */
#define AGX_STAGE_VIS_VS (1u << 0)
#define AGX_STAGE_VIS_PS (1u << 1)
#define AGX_STAGE_VIS_CS (1u << 2)
#define AGX_STAGE_VIS_MS (1u << 3)
#define AGX_STAGE_VIS_AS (1u << 4)
#define AGX_STAGE_VIS_ALL 0x1Fu

typedef enum agx_shader_stage {
    AGX_STAGE_VERTEX        = 0u,
    AGX_STAGE_PIXEL         = 1u,
    AGX_STAGE_COMPUTE       = 2u,
    AGX_STAGE_MESH          = 3u,
    AGX_STAGE_AMPLIFICATION = 4u,
    AGX_STAGE_COUNT         = 5u
} agx_shader_stage_t;

typedef enum agx_isa_target {
    AGX_ISA_G13 = 13u,
    AGX_ISA_G14 = 14u,
    AGX_ISA_G15 = 15u,
    AGX_ISA_G16 = 16u
} agx_isa_target_t;

typedef enum agx_shader_abi_status {
    AGX_SABI_OK = 0,
    AGX_SABI_ERR_INVALID_ARG,
    AGX_SABI_ERR_BAD_MAGIC,
    AGX_SABI_ERR_UNSUPPORTED_VERSION,
    AGX_SABI_ERR_UNSUPPORTED_ISA,
    AGX_SABI_ERR_SM_NOT_SUPPORTED,
    AGX_SABI_ERR_FEATURE_NOT_SUPPORTED,
    AGX_SABI_ERR_RESOURCE_LIMIT,
    AGX_SABI_ERR_MISALIGNED_CODE,
    AGX_SABI_ERR_CHECKSUM_MISMATCH,
    AGX_SABI_ERR_ROOT_BUDGET_EXCEEDED,
    AGX_SABI_ERR_BUFFER_TOO_SMALL
} agx_shader_abi_status_t;

typedef enum agx_root_param_type {
    AGX_ROOT_PARAM_32BIT_CONSTANTS        = 0u,
    AGX_ROOT_PARAM_CBV                    = 1u, /* 64-bit GPU VA (2 DWORDs) */
    AGX_ROOT_PARAM_SRV                    = 2u, /* 64-bit GPU VA (2 DWORDs) */
    AGX_ROOT_PARAM_UAV                    = 3u, /* 64-bit GPU VA (2 DWORDs) */
    AGX_ROOT_PARAM_DESC_TABLE_CBV_SRV_UAV = 4u, /* 32-bit heap index (1 DWORD) */
    AGX_ROOT_PARAM_DESC_TABLE_SAMPLER     = 5u  /* 32-bit heap index (1 DWORD) */
} agx_root_param_type_t;

/* Hardware-gated D3D12 shader & pipeline capability profile */
typedef struct agx_shader_caps {
    uint32_t         d3d12_feature_level;     /* AGX_D3D_FEATURE_LEVEL_12_1 */
    uint32_t         max_sm_major;            /* 6 */
    uint32_t         max_sm_minor;            /* 5 on G13, 6 on G14/G16X */
    uint32_t         resource_binding_tier;   /* 3 (full bindless) */
    uint32_t         wave_lane_count;         /* 32 */
    agx_isa_target_t min_isa_target;
    agx_isa_target_t max_isa_target;
    uint32_t         max_usc_uniform_half_regs;
    uint32_t         max_usc_half_gprs;
    uint32_t         max_threadgroup_bytes;
    bool             supports_64bit_atomics;
    bool             supports_dynamic_resources;
    bool             supports_wave_ops;
    bool             supports_dynamic_caching;
    bool             supports_hw_raytracing;
    bool             supports_mesh_shaders;
    bool             needs_g13x_coherency;
} agx_shader_caps_t;

/* Binary shader header produced by UMD (dxil-spirv -> Mesa NIR->AGX2) for KMD */
typedef struct agx_shader_blob_header {
    uint32_t           magic;                 /* AGX_SHADER_ABI_MAGIC */
    uint32_t           abi_version;           /* AGX_SHADER_ABI_VERSION */
    agx_shader_stage_t stage;
    agx_isa_target_t   isa_target;
    uint32_t           sm_major;
    uint32_t           sm_minor;
    uint32_t           feature_flags;         /* AGX_SHADER_FLAG_* */
    uint32_t           usc_code_offset;       /* Byte offset from blob start */
    uint32_t           usc_code_size;         /* Byte size of USC binary */
    uint32_t           usc_entry_offset;      /* Entry point offset inside code */
    uint32_t           gpr_half_count;        /* Half-registers (<= 256) */
    uint32_t           uniform_half_regs;     /* Required USC uniform half-regs */
    uint32_t           threadgroup_mem_bytes; /* Shared/TGSM bytes (<= 32768) */
    uint64_t           source_digest_lo;      /* DXIL/NIR 128-bit digest lo */
    uint64_t           source_digest_hi;      /* DXIL/NIR 128-bit digest hi */
    uint64_t           payload_checksum;      /* 64-bit FNV-1a of USC bytecode */
} agx_shader_blob_header_t;

/* Root Signature input descriptor */
typedef struct agx_root_param_desc {
    agx_root_param_type_t type;
    uint32_t              shader_register;
    uint32_t              register_space;
    uint32_t              visibility_mask;    /* AGX_STAGE_VIS_* */
    uint32_t              count;              /* Num32BitValues or NumDescriptors */
} agx_root_param_desc_t;

typedef struct agx_root_sig_desc {
    uint32_t              flags;              /* AGX_ROOT_SIG_FLAG_* */
    uint32_t              param_count;
    agx_root_param_desc_t params[AGX_D3D12_MAX_ROOT_PARAMS];
    uint32_t              static_sampler_count;
} agx_root_sig_desc_t;

/* Compiled per-parameter mapping into AGX USC uniform buffer */
typedef struct agx_usc_param_slot {
    agx_root_param_type_t type;
    uint32_t              dword_cost;
    uint32_t              push_byte_offset;   /* Byte offset in uniform push buffer */
    uint32_t              push_size_bytes;
    uint16_t              usc_half_reg;       /* uN_l half-register index */
    uint16_t              usc_half_reg_count;
} agx_usc_param_slot_t;

typedef struct agx_usc_uniform_layout {
    uint32_t             flags;
    uint32_t             param_count;
    uint32_t             total_dwords_cost;   /* D3D12 spec cost (<= 64) */
    uint32_t             total_push_bytes;    /* 16-byte aligned push buffer size */
    uint32_t             total_usc_half_regs; /* Total USC uniform half-regs */
    uint64_t             root_sig_hash;       /* Canonical 64-bit hash */
    agx_usc_param_slot_t slots[AGX_D3D12_MAX_ROOT_PARAMS];
} agx_usc_uniform_layout_t;

/* Runtime bindless descriptor heap binding & root parameter values */
typedef struct agx_bindless_heap_binding {
    uint64_t cbv_srv_uav_heap_gpu_va;
    uint32_t cbv_srv_uav_heap_count;
    uint64_t sampler_heap_gpu_va;
    uint32_t sampler_heap_count;
    uint64_t root_push_buf_gpu_va;            /* GPU VA where push buffer resides */
} agx_bindless_heap_binding_t;

typedef struct agx_root_param_value {
    uint64_t        gpu_va;                   /* For CBV/SRV/UAV root descriptors */
    uint32_t        heap_descriptor_index;    /* For descriptor table parameters */
    const uint32_t *constants;                /* For 32-bit root constants */
    uint32_t        constant_count;
} agx_root_param_value_t;

/* Encoded AGX USC uniform preload command word (binds push buffer -> uN_l) */
typedef struct agx_usc_uniform_word {
    uint16_t start_half_reg;
    uint16_t size_half_regs;
    uint64_t src_gpu_va;
} agx_usc_uniform_word_t;

/* Pipeline State Object (PSO) descriptor & 128-bit cache key */
typedef struct agx_pso_desc {
    bool     is_compute;
    uint32_t stage_mask;                      /* AGX_STAGE_VIS_* */
    uint64_t stage_digest_lo[AGX_STAGE_COUNT];
    uint64_t stage_digest_hi[AGX_STAGE_COUNT];
    uint64_t root_sig_hash;
    uint64_t blend_state_hash;
    uint64_t rasterizer_state_hash;
    uint64_t depth_stencil_state_hash;
    uint64_t input_layout_hash;
    uint32_t sample_mask;
    uint32_t primitive_topology;
    uint32_t num_render_targets;              /* 0..8 */
    uint32_t rtv_formats[AGX_D3D12_MAX_RENDER_TARGETS];
    uint32_t dsv_format;
    uint32_t sample_count;                    /* 1, 2, 4, 8 */
    uint32_t sample_quality;
    uint32_t ib_strip_cut_value;
} agx_pso_desc_t;

typedef struct agx_pso_cache_key {
    uint64_t lo;
    uint64_t hi;
    uint32_t generation;
    uint32_t chip_id;
} agx_pso_cache_key_t;

/* ==========================================================================
 * Feature-Level Gating & Shader Binary Validation
 * ========================================================================== */

bool agx_shader_query_caps(const agx_hw_profile_t *profile,
                           agx_shader_caps_t *out_caps);

uint64_t agx_shader_fnv1a64(const void *data, size_t size);

agx_shader_abi_status_t agx_shader_validate_binary(
    const agx_hw_profile_t *profile,
    const agx_shader_blob_header_t *header,
    const uint8_t *usc_payload,
    size_t total_blob_bytes);

/* ==========================================================================
 * Root Signature -> USC Uniform Buffer & Bindless Descriptor Heap Layout
 * ========================================================================== */

agx_shader_abi_status_t agx_root_sig_compile(
    const agx_hw_profile_t *profile,
    const agx_root_sig_desc_t *desc,
    agx_usc_uniform_layout_t *out_layout);

agx_shader_abi_status_t agx_usc_pack_uniform_buffer(
    const agx_usc_uniform_layout_t *layout,
    const agx_bindless_heap_binding_t *heaps,
    const agx_root_param_value_t *values,
    uint8_t *out_push_buf,
    size_t push_buf_capacity,
    agx_usc_uniform_word_t *out_usc_words,
    uint32_t max_usc_words,
    uint32_t *out_usc_word_count);

/* ==========================================================================
 * Pipeline State Cache Key
 * ========================================================================== */

agx_shader_abi_status_t agx_pso_compute_cache_key(
    const agx_hw_profile_t *profile,
    const agx_pso_desc_t *desc,
    agx_pso_cache_key_t *out_key);

bool agx_pso_cache_key_equal(const agx_pso_cache_key_t *a,
                             const agx_pso_cache_key_t *b);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_RENDER3D_SHADER_ABI_H_ */

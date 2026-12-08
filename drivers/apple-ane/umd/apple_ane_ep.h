/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_ane_ep.h - AppleAne (NPU) Userspace ONNX Runtime Execution Provider &
 *                  MCDM ComputeAccelerator Bridge (`AppleAneEp.dll`)
 *
 * Lives strictly under `drivers/apple-ane/umd/` so kernel sources remain 100%
 * zero-FPU while userspace provides:
 *   1. Clean C ABI (`OrtSessionOptionsAppendExecutionProvider_AppleAne` +
 *      direct `ane_ep_open/query_caps/alloc_surface/write_tensor/submit_graph/
 *      wait_fence/read_tensor/close`) wired directly over `IOCTL_APPLE_ANE_*`.
 *   2. Mockable transport vtable (`ane_ep_transport_ops_t`) for full host
 *      ASan/UBSan testing without requiring Windows kernel handles.
 *   3. FP16 / INT8 / BF16 (M4 H16) 1x1 Conv, MatMul, and Elementwise graph
 *      lowering into 64-byte-aligned ANE Task Descriptors (`apple_ane_td_t` /
 *      `apple_ane_h16_td_ext_t`) with 64-byte ANE SRAM row padding.
 *   4. Fail-closed / graceful fallback reporting when hardware is in
 *      `STUB_ACPI` or `HW_GATED` state.
 */

#ifndef APPLE_ANE_EP_H_
#define APPLE_ANE_EP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../include/apple_ane_ioctl.h"
#include "../core/apple_ane_soc.h"
#include "../core/apple_ane_hw.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#  if defined(APPLE_ANE_EP_BUILD_DLL)
#    define ANE_EP_API __declspec(dllexport)
#  elif defined(APPLE_ANE_EP_USE_DLL)
#    define ANE_EP_API __declspec(dllimport)
#  else
#    define ANE_EP_API
#  endif
#  define ANE_EP_CALL __cdecl
#else
#  if defined(__GNUC__) || defined(__clang__)
#    define ANE_EP_API __attribute__((visibility("default")))
#  else
#    define ANE_EP_API
#  endif
#  define ANE_EP_CALL
#endif

/* ==========================================================================
 * 1. Architectural Alignment & Lowered Program Constants
 * ========================================================================== */

#define ANE_EP_ROW_ALIGN            64u          /* H13/H14/H16 ANE SRAM/DMA row stride alignment */
#define ANE_EP_PROG_ALIGN           64u          /* Task Descriptor / program blob alignment */
#define ANE_EP_MAX_GRAPH_OPS        64u          /* Max ops per lowered graph */
#define ANE_EP_MAX_TD_CHAIN         256u         /* Hardware TD chain limit */
#define ANE_EP_LOWERED_PROG_MAGIC   0x414E4550u  /* 'ANEP' little-endian */
#define ANE_EP_LOWERED_PROG_VER     1u
#define ANE_EP_BINDING_NONE         0xFFu
#define ANE_EP_EP_DLL_NAME          "AppleAneEp.dll"

/* Flags for OrtSessionOptionsAppendExecutionProvider_AppleAne() */
#define ANE_EP_ORT_FLAG_NONE                0u
#define ANE_EP_ORT_FLAG_USE_FP16            (1u << 0)
#define ANE_EP_ORT_FLAG_USE_INT8            (1u << 1)
#define ANE_EP_ORT_FLAG_USE_BF16            (1u << 2) /* M4 H16+ only */
#define ANE_EP_ORT_FLAG_REALTIME            (1u << 3)
#define ANE_EP_ORT_FLAG_POWER_LOW           (1u << 4)
#define ANE_EP_ORT_FLAG_ALLOW_CPU_FALLBACK  (1u << 8)
#define ANE_EP_ORT_FLAGS_MASK               0x0000011Fu

/* Opaque ONNX Runtime C ABI forward declarations (binary compatible with ORT) */
typedef struct OrtSessionOptions OrtSessionOptions;
typedef struct OrtStatus OrtStatus;

/* Opaque AppleAne userspace session handle */
typedef struct ane_ep_session ane_ep_session_t;

/* ==========================================================================
 * 2. Mockable KM <-> UM Transport Vtable
 * ========================================================================== */

typedef struct ane_ep_transport_ops {
    void *ctx;
    apple_ane_status_t (*open)(void *ctx, const char *device_path, void **handle_out);
    void               (*close)(void *ctx, void *handle);
    apple_ane_status_t (*ioctl)(void *ctx,
                                void *handle,
                                uint32_t ioctl_code,
                                const void *in_buf,
                                size_t in_size,
                                void *out_buf,
                                size_t out_size,
                                size_t *bytes_returned_out);
} ane_ep_transport_ops_t;

/* ==========================================================================
 * 3. Tensor Layout (64-Byte Row Padding), Surface & Graph IR Types
 * ========================================================================== */

typedef struct ane_ep_tensor_layout {
    uint32_t          n;
    uint32_t          c;
    uint32_t          h;
    uint32_t          w;
    apple_ane_dtype_t dtype;
    uint32_t          elem_bytes;
    uint32_t          row_bytes_unpadded;
    uint32_t          row_stride_bytes;    /* 64-byte aligned ANE SRAM row stride */
    uint64_t          plane_stride_bytes;  /* row_stride_bytes * h */
    uint64_t          batch_stride_bytes;  /* plane_stride_bytes * c */
    uint64_t          unpadded_total_bytes;/* n * c * h * w * elem_bytes */
    uint64_t          padded_total_bytes;  /* batch_stride_bytes * n */
    uint64_t          surface_alloc_bytes; /* 16 KiB DART page-aligned allocation size */
} ane_ep_tensor_layout_t;

typedef struct ane_ep_surface_desc {
    uint32_t          usage_flags; /* APPLE_ANE_SURF_* */
    apple_ane_dtype_t dtype;
    uint32_t          dim_n;       /* Optional tensor dims (if c/h/w > 0, padded layout computed) */
    uint32_t          dim_c;
    uint32_t          dim_h;
    uint32_t          dim_w;
    uint64_t          size_bytes;  /* Explicit byte size (used when tensor dims are 0) */
} ane_ep_surface_desc_t;

typedef struct ane_ep_surface {
    uint32_t               handle;
    uint32_t               usage_flags;
    apple_ane_dtype_t      dtype;
    uint32_t               dart_sid;
    uint64_t               actual_size;
    uint64_t               device_iova;
    ane_ep_tensor_layout_t layout;
    bool                   has_layout;
} ane_ep_surface_t;

typedef enum ane_ep_op_type {
    ANE_EP_OP_UNKNOWN       = 0u,
    ANE_EP_OP_CONV1X1       = 1u, /* Pointwise 1x1 conv: [N,Cin,H,W] * [Cout,Cin,1,1] -> [N,Cout,H,W] */
    ANE_EP_OP_MATMUL        = 2u, /* GEMM lowered to 1x1 conv tile: [N,M,K] * [K,P] -> [N,M,P] */
    ANE_EP_OP_ELEMWISE_ADD  = 3u, /* Elementwise A + B */
    ANE_EP_OP_ELEMWISE_MUL  = 4u, /* Elementwise A * B */
    ANE_EP_OP_ELEMWISE_RELU = 5u, /* Elementwise max(0, X) */
    ANE_EP_OP_ELEMWISE_SILU = 6u, /* Elementwise X * sigmoid(X) */
    ANE_EP_OP_ELEMWISE_GELU = 7u  /* Elementwise GELU */
} ane_ep_op_type_t;

typedef struct ane_ep_graph_node {
    ane_ep_op_type_t  op;
    apple_ane_dtype_t dtype;
    uint32_t          input_surface;    /* Input activation surface handle */
    uint32_t          input2_surface;   /* 2nd input handle for ADD/MUL, else 0 */
    uint32_t          weights_surface;  /* Weights handle for CONV1X1/MATMUL, else 0 */
    uint32_t          output_surface;   /* Output activation surface handle */
    uint32_t          n;                /* Batch (>= 1) */
    uint32_t          c_in;             /* Input channels (or MatMul K) */
    uint32_t          c_out;            /* Output channels (or MatMul P; == c_in for elemwise) */
    uint32_t          h;                /* Spatial H (or MatMul M) */
    uint32_t          w;                /* Spatial W (>= 1; padded to 64B rows in ANE SRAM) */
    int32_t           quant_scale_q16;  /* Q16.16 fixed-point scale for INT8/UINT8 (0 => 65536) */
    int32_t           quant_zero_point; /* Quantization zero-point for INT8/UINT8 */
} ane_ep_graph_node_t;

typedef struct ane_ep_graph_desc {
    const ane_ep_graph_node_t *nodes;
    uint32_t                   node_count;
    uint32_t                   reserved;
} ane_ep_graph_desc_t;

/*
 * Lowered binary program blob uploaded into an `APPLE_ANE_SURF_PROGRAM_HWX`
 * surface via `IOCTL_APPLE_ANE_WRITE_SURFACE`:
 *
 *   [0 .. 63]                           ane_ep_program_header_t (64 bytes)
 *   [64 .. 64 + op_count*64 - 1]        ane_ep_lowered_op_record_t[op_count]
 *   [td_offset .. total_program_bytes]  TD array (td_count * 64 bytes):
 *     - H13/H14: apple_ane_td_t (32B) + 32B zero pad
 *     - M4 H16:  apple_ane_h16_td_ext_t (64B)
 */
typedef struct ane_ep_program_header {
    uint32_t magic;               /* ANE_EP_LOWERED_PROG_MAGIC ('ANEP') */
    uint32_t version;             /* ANE_EP_LOWERED_PROG_VER (1) */
    uint32_t ane_gen;             /* apple_ane_gen_t (13/14/16) */
    uint32_t soc_id;              /* apple_ane_soc_id_t (e.g. 0x8112, 0x6041) */
    uint32_t op_count;            /* Number of lowered op records */
    uint32_t td_count;            /* Number of hardware TDs (1..256) */
    uint32_t td_offset;           /* Byte offset to TD array (64B aligned) */
    uint32_t td_stride;           /* 64 bytes per TD slot */
    uint32_t row_align_bytes;     /* 64 */
    uint32_t binding_count;       /* Active surface bindings (1..8) */
    uint32_t dtype_mask;          /* Bitmask of (1u << dtype) present in graph */
    uint32_t total_program_bytes; /* Total 64B-aligned size of blob */
    uint64_t sram_estimate_bytes; /* Peak on-die ANE SRAM tile working set */
    uint32_t reserved[2];         /* Must be 0 */
} ane_ep_program_header_t;

AANE_STATIC_ASSERT(sizeof(ane_ep_program_header_t) == 64u, ane_ep_prog_hdr_64b);

typedef struct ane_ep_lowered_op_record {
    uint32_t op_type;
    uint32_t dtype;
    uint32_t n;
    uint32_t c_in;
    uint32_t c_out;
    uint32_t h;
    uint32_t w;
    uint32_t in_row_stride;      /* 64-byte aligned input row stride */
    uint32_t out_row_stride;     /* 64-byte aligned output row stride */
    uint32_t weight_row_stride;  /* 64-byte aligned weights row stride (0 if none) */
    uint8_t  in_binding_idx;     /* Binding slot [0..7] or ANE_EP_BINDING_NONE */
    uint8_t  in2_binding_idx;    /* Binding slot [0..7] or ANE_EP_BINDING_NONE */
    uint8_t  out_binding_idx;    /* Binding slot [0..7] or ANE_EP_BINDING_NONE */
    uint8_t  weights_binding_idx;/* Binding slot [0..7] or ANE_EP_BINDING_NONE if primary */
    int32_t  quant_scale_q16;
    int32_t  quant_zero_point;
    uint32_t tile_k_chunks;      /* SRAM tiling factor (>= 1) */
    uint32_t reserved[2];        /* Must be 0 */
} ane_ep_lowered_op_record_t;

AANE_STATIC_ASSERT(sizeof(ane_ep_lowered_op_record_t) == 64u, ane_ep_op_rec_64b);

typedef struct ane_ep_lowered_program {
    uint8_t                    *program_bytes;     /* Caller frees via ane_ep_free_lowered_program */
    uint32_t                    program_size;
    uint32_t                    td_count;
    uint32_t                    weights_handle;    /* Primary weights surface handle (0 if none) */
    uint32_t                    binding_count;     /* 1..APPLE_ANE_MAX_BIND_SURFACES */
    apple_ane_surface_binding_t bindings[APPLE_ANE_MAX_BIND_SURFACES];
    uint64_t                    sram_estimate_bytes;
    bool                        is_h16_ext;        /* True when 64B apple_ane_h16_td_ext_t emitted */
} ane_ep_lowered_program_t;

/* ==========================================================================
 * 4. MCDM ComputeAccelerator Info & ONNX Runtime Provider Options
 * ========================================================================== */

typedef struct ane_ep_mcdm_adapter_info {
    uint32_t soc_id;
    uint32_t ane_gen;
    uint32_t ane_type;
    uint32_t core_count;
    uint32_t peak_tops_x10;
    uint32_t sram_size_kib;
    uint32_t hw_state;
    uint64_t cap_flags;
    bool     compute_only;
    bool     hw_ready;
    bool     rtkit_ready;
    bool     stub_mode;
    bool     el2_gated;
    char     device_path[64];
    char     ep_dll_name[32];
    char     status_reason[128];
} ane_ep_mcdm_adapter_info_t;

typedef struct ane_ep_ort_options {
    uint32_t                      struct_size;        /* Must be sizeof(ane_ep_ort_options_t) */
    uint32_t                      device_id;          /* 0 = default \\.\AppleAne */
    uint32_t                      preferred_queue_id; /* 0..7 hardware TQ */
    uint32_t                      ane_flags;          /* ANE_EP_ORT_FLAG_* */
    const char                   *device_path;        /* NULL => APPLE_ANE_WIN32_DEVICE_PATH */
    const ane_ep_transport_ops_t *transport;          /* NULL => Win32 DeviceIoControl */
} ane_ep_ort_options_t;

typedef struct ane_ep_ort_binding_info {
    bool                 attached;
    bool                 hw_ready;
    bool                 cpu_fallback_active;
    uint32_t             preferred_queue_id;
    uint32_t             ane_flags;
    apple_ane_get_caps_t caps;
    char                 fallback_reason[128];
} ane_ep_ort_binding_info_t;

/* ==========================================================================
 * 5. Direct Userspace Session C ABI (`IOCTL_APPLE_ANE_*` Bridge)
 * ========================================================================== */

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_open(
    const char *device_path,
    ane_ep_session_t **out_session);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_open_with_transport(
    const char *device_path,
    const ane_ep_transport_ops_t *transport,
    ane_ep_session_t **out_session);

ANE_EP_API void ANE_EP_CALL ane_ep_close(ane_ep_session_t *session);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_query_caps(
    ane_ep_session_t *session,
    apple_ane_get_caps_t *out_caps);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_query_stats(
    ane_ep_session_t *session,
    apple_ane_stats_t *out_stats);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_get_mcdm_adapter_info(
    ane_ep_session_t *session,
    ane_ep_mcdm_adapter_info_t *out_info);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_alloc_surface(
    ane_ep_session_t *session,
    const ane_ep_surface_desc_t *desc,
    ane_ep_surface_t *out_surface);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_free_surface(
    ane_ep_session_t *session,
    uint32_t surface_handle);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_write_tensor(
    ane_ep_session_t *session,
    uint32_t surface_handle,
    uint64_t byte_offset,
    const void *src_data,
    size_t src_bytes,
    const ane_ep_tensor_layout_t *pad_layout_opt);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_read_tensor(
    ane_ep_session_t *session,
    uint32_t surface_handle,
    uint64_t byte_offset,
    void *dst_data,
    size_t dst_bytes,
    const ane_ep_tensor_layout_t *pad_layout_opt);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_lower_graph(
    const ane_ep_session_t *session,
    const ane_ep_graph_desc_t *graph,
    uint32_t queue_id,
    uint32_t task_flags,
    uint64_t program_iova,
    ane_ep_lowered_program_t *out_program);

ANE_EP_API void ANE_EP_CALL ane_ep_free_lowered_program(
    ane_ep_lowered_program_t *program);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_submit_graph(
    ane_ep_session_t *session,
    const ane_ep_graph_desc_t *graph,
    uint32_t queue_id,
    uint32_t task_flags,
    uint64_t *out_fence_value);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_wait_fence(
    ane_ep_session_t *session,
    uint64_t fence_value,
    uint32_t timeout_ms,
    bool *out_signaled);

/* ==========================================================================
 * 6. Tensor Alignment / Packing & IEEE-754 FP16 Utilities (Userspace Only)
 * ========================================================================== */

ANE_EP_API uint32_t ANE_EP_CALL ane_ep_dtype_bytes(apple_ane_dtype_t dtype);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_calc_tensor_layout(
    uint32_t n,
    uint32_t c,
    uint32_t h,
    uint32_t w,
    apple_ane_dtype_t dtype,
    ane_ep_tensor_layout_t *out_layout);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_pack_tensor_64b(
    const ane_ep_tensor_layout_t *layout,
    const void *src_unpadded,
    size_t src_bytes,
    void *dst_padded,
    size_t dst_bytes);

ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_unpack_tensor_64b(
    const ane_ep_tensor_layout_t *layout,
    const void *src_padded,
    size_t src_bytes,
    void *dst_unpadded,
    size_t dst_bytes);

ANE_EP_API uint16_t ANE_EP_CALL ane_ep_fp32_to_fp16(float value);
ANE_EP_API float    ANE_EP_CALL ane_ep_fp16_to_fp32(uint16_t bits);

ANE_EP_API const char * ANE_EP_CALL ane_ep_status_string(apple_ane_status_t status);

/* ==========================================================================
 * 7. ONNX Runtime Execution Provider C ABI Entrypoints
 * ========================================================================== */

ANE_EP_API OrtStatus * ANE_EP_CALL OrtSessionOptionsAppendExecutionProvider_AppleAne(
    OrtSessionOptions *options,
    uint32_t ane_flags);

ANE_EP_API OrtStatus * ANE_EP_CALL OrtSessionOptionsAppendExecutionProvider_AppleAne_V2(
    OrtSessionOptions *options,
    const ane_ep_ort_options_t *ep_options);

ANE_EP_API bool ANE_EP_CALL ane_ep_ort_get_binding(
    const OrtSessionOptions *options,
    ane_ep_ort_binding_info_t *out_info);

ANE_EP_API void ANE_EP_CALL ane_ep_ort_detach(const OrtSessionOptions *options);

ANE_EP_API void ANE_EP_CALL ane_ep_ort_release_status(OrtStatus *status);
ANE_EP_API const char * ANE_EP_CALL ane_ep_ort_status_message(const OrtStatus *status);
ANE_EP_API apple_ane_status_t ANE_EP_CALL ane_ep_ort_status_code(const OrtStatus *status);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_ANE_EP_H_ */

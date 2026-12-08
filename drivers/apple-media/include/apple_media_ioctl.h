/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_media_ioctl.h - Frozen Kernel <-> User-Mode IOCTL ABI for AppleMedia
 *
 * Transport: Windows KMDF device interface `\\.\AppleMedia`
 *            (`\Device\AppleMedia` / `\DosDevices\AppleMedia`)
 *
 * ABI Invariants (High-Assurance Contract):
 *   1. Fixed-width little-endian types only (`uint32_t`, `uint64_t`, `int32_t`).
 *   2. Every wire struct is naturally 8-byte aligned with explicit padding
 *      fields that MUST be zeroed by callers and validated by AppleMedia.sys.
 *   3. ZERO raw CPU pointers inside IOCTL structs — memory is referenced
 *      strictly by opaque kernel buffer handles (`buf_handle`) allocated via
 *      `IOCTL_APPLE_MEDIA_ALLOC_BUFFER` or shared WDDM/DXGI handles.
 *   4. Universal compile-time size assertions (MSVC C/C++ + Clang/GCC C11 safe,
 *      zero bare static-assert keywords).
 */

#ifndef APPLE_MEDIA_IOCTL_H_
#define APPLE_MEDIA_IOCTL_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Universal compile-time assertion (MSVC /TC, C11, C++, Clang/GCC clean) */
#ifndef AMED_STATIC_ASSERT
#define AMED_STATIC_ASSERT(cond, name) \
    typedef char amed_static_assert_##name[(cond) ? 1 : -1]
#endif

/* Frozen ABI magic ("AMED" little-endian) & version */
#define APPLE_MEDIA_IOCTL_MAGIC          0x414D4544u /* 'A','M','E','D' */
#define APPLE_MEDIA_ABI_VERSION          1u

/* Windows device names & FILE_DEVICE_VIDEO-aligned custom device type */
#define APPLE_MEDIA_NT_DEVICE_NAME       L"\\Device\\AppleMedia"
#define APPLE_MEDIA_DOS_DEVICE_NAME      L"\\DosDevices\\AppleMedia"
#define APPLE_MEDIA_WIN32_DEVICE_PATH    "\\\\.\\AppleMedia"
#define APPLE_MEDIA_FILE_DEVICE_TYPE     0x0000804Du /* Custom AppleMedia class */

/*
 * Standard Windows CTL_CODE(DeviceType, Function, Method, Access) encoding:
 *   bits [31:16] = DeviceType
 *   bits [15:14] = Access   (FILE_READ_ACCESS=1 | FILE_WRITE_ACCESS=2 -> 3)
 *   bits [13:2]  = Function (0x800..0x8FF)
 *   bits [1:0]   = Method   (METHOD_BUFFERED = 0)
 */
#define APPLE_MEDIA_CTL_CODE(fn) \
    ((uint32_t)(((APPLE_MEDIA_FILE_DEVICE_TYPE) << 16) | (3u << 14) | ((fn) << 2) | 0u))

#define IOCTL_APPLE_MEDIA_QUERY_CAPS       APPLE_MEDIA_CTL_CODE(0x800u)
#define IOCTL_APPLE_MEDIA_CREATE_SESSION   APPLE_MEDIA_CTL_CODE(0x801u)
#define IOCTL_APPLE_MEDIA_DESTROY_SESSION  APPLE_MEDIA_CTL_CODE(0x802u)
#define IOCTL_APPLE_MEDIA_ALLOC_BUFFER     APPLE_MEDIA_CTL_CODE(0x803u)
#define IOCTL_APPLE_MEDIA_FREE_BUFFER      APPLE_MEDIA_CTL_CODE(0x804u)
#define IOCTL_APPLE_MEDIA_SUBMIT_DECODE    APPLE_MEDIA_CTL_CODE(0x805u)
#define IOCTL_APPLE_MEDIA_SUBMIT_ENCODE    APPLE_MEDIA_CTL_CODE(0x806u)
#define IOCTL_APPLE_MEDIA_WAIT_FENCE       APPLE_MEDIA_CTL_CODE(0x807u)
#define IOCTL_APPLE_MEDIA_GET_STATS        APPLE_MEDIA_CTL_CODE(0x808u)
#define IOCTL_APPLE_MEDIA_WRITE_BUFFER     APPLE_MEDIA_CTL_CODE(0x809u)
#define IOCTL_APPLE_MEDIA_READ_BUFFER      APPLE_MEDIA_CTL_CODE(0x80Au)
#define IOCTL_APPLE_MEDIA_SUBMIT_JPEG      APPLE_MEDIA_CTL_CODE(0x80Bu)
#define IOCTL_APPLE_MEDIA_SUBMIT_PRORES    APPLE_MEDIA_CTL_CODE(0x80Cu)

/* Architectural limits enforced across KM <-> UM boundary */
#define APPLE_MEDIA_MAX_SESSIONS           32u
#define APPLE_MEDIA_MAX_BUFFERS            256u
#define APPLE_MEDIA_MAX_DPB_REFS           16u
#define APPLE_MEDIA_MAX_WAIT_TIMEOUT_MS    5000u
#define APPLE_MEDIA_PAGE_SIZE              16384u /* Apple Silicon 16 KiB DART page */
#define APPLE_MEDIA_STRIDE_ALIGN           64u    /* 64-byte NV12/P010 hardware pitch align */
#define APPLE_MEDIA_MAX_XFER_BYTES         (16u * 1024u * 1024u) /* 16 MiB max buffered copy */

/* Status codes written to apple_media_ioctl_hdr_t::status */
typedef enum apple_media_status {
    APPLE_MEDIA_OK                  =  0,
    APPLE_MEDIA_ERR_INVALID_ARG     = -1,
    APPLE_MEDIA_ERR_BAD_MAGIC       = -2,
    APPLE_MEDIA_ERR_BAD_VERSION     = -3,
    APPLE_MEDIA_ERR_BUFFER_TOO_SMALL = -4,
    APPLE_MEDIA_ERR_UNSUPPORTED     = -5,
    APPLE_MEDIA_ERR_INVALID_HANDLE  = -6,
    APPLE_MEDIA_ERR_NO_MEMORY       = -7,
    APPLE_MEDIA_ERR_OUT_OF_RANGE    = -8,
    APPLE_MEDIA_ERR_MISALIGNED      = -9,
    APPLE_MEDIA_ERR_BUSY            = -10,
    APPLE_MEDIA_ERR_TIMEOUT         = -11,
    APPLE_MEDIA_ERR_STATE           = -12,
    APPLE_MEDIA_ERR_HW_FAULT        = -13,
    APPLE_MEDIA_ERR_BITSTREAM       = -14,
    APPLE_MEDIA_ERR_NO_HW           = -15
} apple_media_status_t;

/* Hardware engine selectors */
typedef enum apple_media_engine {
    APPLE_MEDIA_ENGINE_AVD  = 1u, /* Apple Video Decoder (H.264 / HEVC / VP9 / M3+ AV1) */
    APPLE_MEDIA_ENGINE_AVE  = 2u, /* Apple Video Encoder (H.264 / HEVC) */
    APPLE_MEDIA_ENGINE_AJP  = 3u, /* Apple JPEG Processor (JPEG0 / JPEG1) */
    APPLE_MEDIA_ENGINE_APR  = 4u, /* Apple ProRes Accelerator (M2+) */
    APPLE_MEDIA_ENGINE_MSR  = 5u  /* Apple Media Scaler & Rotator (scaler0) */
} apple_media_engine_t;

/* Codec identifiers */
typedef enum apple_media_codec {
    APPLE_MEDIA_CODEC_NONE   = 0u,
    APPLE_MEDIA_CODEC_H264   = 1u, /* AVC / H.264 */
    APPLE_MEDIA_CODEC_HEVC   = 2u, /* H.265 / HEVC (8-bit & 10-bit) */
    APPLE_MEDIA_CODEC_VP9    = 3u, /* VP9 (Profile 0 & Profile 2) */
    APPLE_MEDIA_CODEC_JPEG   = 4u, /* Baseline JPEG (AJP0 / AJP1) */
    APPLE_MEDIA_CODEC_PRORES = 5u, /* Apple ProRes 422 / 4444 (APR) */
    APPLE_MEDIA_CODEC_AV1    = 6u  /* AV1 (HW on M3 T8122 / M4 T8132 / T6041 ONLY; SW on M1/M2) */
} apple_media_codec_t;

/* Session direction */
typedef enum apple_media_direction {
    APPLE_MEDIA_DIR_DECODE = 1u,
    APPLE_MEDIA_DIR_ENCODE = 2u
} apple_media_direction_t;

/* Pixel formats */
typedef enum apple_media_pixfmt {
    APPLE_MEDIA_PIXFMT_NONE   = 0u,
    APPLE_MEDIA_PIXFMT_NV12   = 1u, /* 8-bit 4:2:0 semi-planar (Y + interleaved UV) */
    APPLE_MEDIA_PIXFMT_P010   = 2u, /* 10-bit 4:2:0 semi-planar (16-bit LE MSB-aligned) */
    APPLE_MEDIA_PIXFMT_YUY2   = 3u, /* 8-bit 4:2:2 packed */
    APPLE_MEDIA_PIXFMT_BGRA8  = 4u  /* 8-bit BGRA */
} apple_media_pixfmt_t;

/* Buffer usage flags (ALLOC_BUFFER) */
#define APPLE_MEDIA_BUF_BITSTREAM    (1u << 0) /* Compressed NAL / JPEG input or output */
#define APPLE_MEDIA_BUF_SURFACE      (1u << 1) /* YUV NV12 / P010 frame surface */
#define APPLE_MEDIA_BUF_DPB_REF      (1u << 2) /* Decoder/Encoder reference picture */
#define APPLE_MEDIA_BUF_CMD_INST     (1u << 3) /* AVD/AVE command buffer / ADS buffer */
#define APPLE_MEDIA_BUF_SHARED_GPU   (1u << 4) /* Phase-3 zero-copy AGX WDDM/Vulkan backing */
#define APPLE_MEDIA_BUF_FLAGS_MASK   0x0000001Fu

/* Rate control modes (AVE encode) */
typedef enum apple_media_rc_mode {
    APPLE_MEDIA_RC_CQP = 0u, /* Constant Quantization Parameter */
    APPLE_MEDIA_RC_CBR = 1u, /* Constant Bitrate */
    APPLE_MEDIA_RC_VBR = 2u  /* Variable Bitrate (target + max peak) */
} apple_media_rc_mode_t;

/* Hardware capability bitmask returned by QUERY_CAPS */
#define APPLE_MEDIA_CAP_AVD_H264_DEC   (1ULL << 0)
#define APPLE_MEDIA_CAP_AVD_HEVC_DEC   (1ULL << 1)
#define APPLE_MEDIA_CAP_AVD_HEVC10_DEC (1ULL << 2)
#define APPLE_MEDIA_CAP_AVD_VP9_DEC    (1ULL << 3)
#define APPLE_MEDIA_CAP_AVD_VP9_10_DEC (1ULL << 4)
#define APPLE_MEDIA_CAP_AVD_AV1_DEC    (1ULL << 5) /* FALSE on M1/M2; TRUE on M3/M4 */
#define APPLE_MEDIA_CAP_AVE_H264_ENC   (1ULL << 8)
#define APPLE_MEDIA_CAP_AVE_HEVC_ENC   (1ULL << 9)
#define APPLE_MEDIA_CAP_AVE_HEVC10_ENC (1ULL << 10)
#define APPLE_MEDIA_CAP_AJP_JPEG_DEC   (1ULL << 12)
#define APPLE_MEDIA_CAP_APR_PRORES     (1ULL << 14) /* TRUE on M2/M4; FALSE on M1 base */
#define APPLE_MEDIA_CAP_MSR_SCALER     (1ULL << 16)
#define APPLE_MEDIA_CAP_ZERO_COPY_AGX  (1ULL << 20) /* Phase-3 WDDM/Vulkan shared surfaces */

/* ==========================================================================
 * Common 24-byte Wire Header (Present at offset 0 of every IOCTL payload)
 * ========================================================================== */

typedef struct apple_media_ioctl_hdr {
    uint32_t magic;       /* Must be APPLE_MEDIA_IOCTL_MAGIC */
    uint32_t abi_version; /* Must be APPLE_MEDIA_ABI_VERSION */
    uint32_t struct_size; /* Total sizeof(outer_struct) in bytes */
    int32_t  status;      /* Output: apple_media_status_t (0 on success) */
    uint32_t flags;       /* Reserved request flags (must be 0 unless defined) */
    uint32_t reserved;    /* Must be 0 */
} apple_media_ioctl_hdr_t;

AMED_STATIC_ASSERT(sizeof(apple_media_ioctl_hdr_t) == 24u, ioctl_hdr_24b);

/* ==========================================================================
 * 1. IOCTL_APPLE_MEDIA_QUERY_CAPS
 * ========================================================================== */

typedef struct apple_media_query_caps {
    apple_media_ioctl_hdr_t hdr;
    uint32_t soc_id;                /* e.g. 0x8112 (T8112 M2), 0x6041 (T6041 M4 Max) */
    uint32_t avd_version;           /* Live ADT avd-version (4 on T8112) */
    uint64_t cap_flags;             /* APPLE_MEDIA_CAP_* bitmask */
    uint32_t max_decode_width;      /* e.g. 8192 */
    uint32_t max_decode_height;     /* e.g. 4320 */
    uint32_t max_encode_width;      /* e.g. 4096 (M2) / 8192 (M4 Max) */
    uint32_t max_encode_height;     /* e.g. 2160 (M2) / 4320 (M4 Max) */
    uint32_t avd_engine_count;      /* 1 on T8112 / T6041 */
    uint32_t ave_engine_count;      /* 1 on T8112, 2 on T6041 */
    uint32_t ajp_engine_count;      /* 2 (jpeg0 + jpeg1) on T8112 / T6041 */
    uint32_t apr_engine_count;      /* 1 on T8112, 2 on T6041, 0 on T8103 */
    uint32_t dart_page_size;        /* 16384 */
    uint32_t stride_alignment;      /* 64 */
    uint32_t hw_ready_mask;         /* Bitmask of powered/probed engines */
    uint32_t reserved;              /* 0 */
} apple_media_query_caps_t;

AMED_STATIC_ASSERT(sizeof(apple_media_query_caps_t) == 88u, ioctl_query_caps_88b);

/* ==========================================================================
 * 2. IOCTL_APPLE_MEDIA_CREATE_SESSION / DESTROY_SESSION
 * ========================================================================== */

typedef struct apple_media_create_session {
    apple_media_ioctl_hdr_t hdr;
    uint32_t engine;                /* Input: apple_media_engine_t */
    uint32_t codec;                 /* Input: apple_media_codec_t */
    uint32_t direction;             /* Input: apple_media_direction_t */
    uint32_t pixfmt;                /* Input: apple_media_pixfmt_t */
    uint32_t width;                 /* Input: frame width in pixels */
    uint32_t height;                /* Input: frame height in pixels */
    uint32_t fps_num;               /* Input: rational frame rate numerator (e.g. 60000) */
    uint32_t fps_den;               /* Input: rational frame rate denominator (e.g. 1001) */
    uint32_t profile_idc;           /* Input: H.264/HEVC/VP9 profile */
    uint32_t level_idc;             /* Input: H.264/HEVC level */
    uint32_t session_handle;        /* Output: non-zero opaque session ID */
    uint32_t recommended_stride;    /* Output: 64B-aligned luma stride in bytes */
    uint64_t recommended_surf_size; /* Output: minimum NV12/P010 surface size in bytes */
} apple_media_create_session_t;

AMED_STATIC_ASSERT(sizeof(apple_media_create_session_t) == 80u, ioctl_create_session_80b);

typedef struct apple_media_destroy_session {
    apple_media_ioctl_hdr_t hdr;
    uint32_t session_handle;        /* Input: session ID to close */
    uint32_t reserved;              /* Must be 0 */
} apple_media_destroy_session_t;

AMED_STATIC_ASSERT(sizeof(apple_media_destroy_session_t) == 32u, ioctl_destroy_session_32b);

/* ==========================================================================
 * 3. IOCTL_APPLE_MEDIA_ALLOC_BUFFER / FREE_BUFFER
 * ========================================================================== */

typedef struct apple_media_alloc_buffer {
    apple_media_ioctl_hdr_t hdr;
    uint32_t session_handle;        /* Input: owning session handle */
    uint32_t usage_flags;           /* Input: APPLE_MEDIA_BUF_* */
    uint64_t size_bytes;            /* Input: requested byte size (rounded up to 16 KiB) */
    uint32_t buf_handle;            /* Output: opaque buffer handle */
    uint32_t dart_sid;              /* Output: assigned DART Stream ID */
    uint64_t actual_size;           /* Output: 16 KiB aligned allocated size */
    uint64_t device_iova;           /* Output: mapped DART IOVA (diagnostic only) */
} apple_media_alloc_buffer_t;

AMED_STATIC_ASSERT(sizeof(apple_media_alloc_buffer_t) == 64u, ioctl_alloc_buffer_64b);

typedef struct apple_media_free_buffer {
    apple_media_ioctl_hdr_t hdr;
    uint32_t session_handle;        /* Input: owning session handle */
    uint32_t buf_handle;            /* Input: buffer handle to unmap & free */
} apple_media_free_buffer_t;

AMED_STATIC_ASSERT(sizeof(apple_media_free_buffer_t) == 32u, ioctl_free_buffer_32b);

/* ==========================================================================
 * 4. IOCTL_APPLE_MEDIA_SUBMIT_DECODE
 * ========================================================================== */

#define APPLE_MEDIA_DEC_FLAG_KEYFRAME      (1u << 0)
#define APPLE_MEDIA_DEC_FLAG_DISCONTINUITY (1u << 1)
#define APPLE_MEDIA_DEC_FLAG_OUTPUT_P010   (1u << 2)
#define APPLE_MEDIA_DEC_FLAGS_MASK         0x00000007u

typedef struct apple_media_submit_decode {
    apple_media_ioctl_hdr_t hdr;
    uint32_t session_handle;        /* Input: decode session handle */
    uint32_t bitstream_buf_handle;  /* Input: compressed bitstream buffer handle */
    uint32_t bitstream_offset;      /* Input: byte offset within bitstream buffer */
    uint32_t bitstream_length;      /* Input: valid compressed byte count */
    uint32_t output_buf_handle;     /* Input: output NV12/P010 surface buffer handle */
    uint32_t output_y_offset;       /* Input: Y plane byte offset */
    uint32_t output_uv_offset;      /* Input: UV plane byte offset */
    uint32_t output_stride;         /* Input: 64B-aligned plane stride */
    uint32_t decode_flags;          /* Input: APPLE_MEDIA_DEC_FLAG_* */
    uint32_t ref_count;             /* Input: number of active DPB refs (0..16) */
    uint32_t ref_buf_handles[APPLE_MEDIA_MAX_DPB_REFS]; /* Input: DPB ref handles */
    uint64_t pts_100ns;             /* Input: Media Foundation 100ns presentation timestamp */
    uint64_t out_fence_value;       /* Output: monotonic completion fence */
} apple_media_submit_decode_t;

AMED_STATIC_ASSERT(sizeof(apple_media_submit_decode_t) == 144u, ioctl_submit_decode_144b);

/* ==========================================================================
 * 5. IOCTL_APPLE_MEDIA_SUBMIT_ENCODE
 * ========================================================================== */

#define APPLE_MEDIA_ENC_FLAG_FORCE_IDR     (1u << 0)
#define APPLE_MEDIA_ENC_FLAG_CABAC         (1u << 1)
#define APPLE_MEDIA_ENC_FLAG_LOW_LATENCY   (1u << 2)
#define APPLE_MEDIA_ENC_FLAGS_MASK         0x00000007u

typedef struct apple_media_submit_encode {
    apple_media_ioctl_hdr_t hdr;
    uint32_t session_handle;        /* Input: encode session handle */
    uint32_t input_buf_handle;      /* Input: raw NV12/P010 surface buffer handle */
    uint32_t input_y_offset;        /* Input: Y plane byte offset */
    uint32_t input_uv_offset;       /* Input: UV plane byte offset */
    uint32_t input_stride;          /* Input: 64B-aligned plane stride */
    uint32_t output_buf_handle;     /* Input: compressed bitstream destination buffer */
    uint32_t output_max_bytes;      /* Input: capacity of output bitstream buffer */
    uint32_t encode_flags;          /* Input: APPLE_MEDIA_ENC_FLAG_* */
    uint32_t rc_mode;               /* Input: apple_media_rc_mode_t (CQP/CBR/VBR) */
    uint32_t target_bitrate_bps;    /* Input: target bitrate in bits/sec */
    uint32_t max_bitrate_bps;       /* Input: peak bitrate for VBR (0 => target) */
    uint32_t qp_value;              /* Input: initial/constant QP (0..51) */
    uint32_t gop_length;            /* Input: GOP frame cadence (1..600) */
    uint32_t b_frame_count;         /* Input: consecutive B-frames (0..2) */
    uint64_t pts_100ns;             /* Input: 100ns timestamp */
    uint64_t out_fence_value;       /* Output: monotonic completion fence */
    uint32_t out_encoded_bytes;     /* Output: encoded bitstream length (if sync) */
    uint32_t out_picture_type;      /* Output: 1=IDR, 2=P, 3=B */
} apple_media_submit_encode_t;

AMED_STATIC_ASSERT(sizeof(apple_media_submit_encode_t) == 104u, ioctl_submit_encode_104b);

/* ==========================================================================
 * 6. IOCTL_APPLE_MEDIA_WAIT_FENCE
 * ========================================================================== */

typedef struct apple_media_wait_fence {
    apple_media_ioctl_hdr_t hdr;
    uint32_t session_handle;        /* Input: owning session handle */
    uint32_t timeout_ms;            /* Input: clamped to APPLE_MEDIA_MAX_WAIT_TIMEOUT_MS */
    uint64_t fence_value;           /* Input: target fence to await */
    uint64_t completed_fence;       /* Output: latest hardware-completed fence */
    uint32_t signaled;              /* Output: 1 if completed >= fence_value, else 0 */
    uint32_t output_bytes;          /* Output: encoded bytes (for AVE) or decoded frame bytes */
} apple_media_wait_fence_t;

AMED_STATIC_ASSERT(sizeof(apple_media_wait_fence_t) == 56u, ioctl_wait_fence_56b);

/* ==========================================================================
 * 7. IOCTL_APPLE_MEDIA_GET_STATS
 * ========================================================================== */

typedef struct apple_media_stats {
    apple_media_ioctl_hdr_t hdr;
    uint64_t avd_frames_submitted;
    uint64_t avd_frames_completed;
    uint64_t avd_watchdog_resets;
    uint64_t ave_frames_submitted;
    uint64_t ave_frames_completed;
    uint64_t ave_watchdog_resets;
    uint64_t ajp_frames_completed;
    uint64_t dart_tlb_flushes;
    uint64_t total_irqs_serviced;
    uint32_t active_sessions;
    uint32_t active_buffers;
} apple_media_stats_t;

AMED_STATIC_ASSERT(sizeof(apple_media_stats_t) == 104u, ioctl_stats_104b);

/* ==========================================================================
 * 8. IOCTL_APPLE_MEDIA_WRITE_BUFFER / READ_BUFFER (METHOD_BUFFERED Copy)
 * ========================================================================== */

typedef struct apple_media_buffer_xfer {
    apple_media_ioctl_hdr_t hdr;
    uint32_t session_handle;        /* Input: owning session handle */
    uint32_t buf_handle;            /* Input: active kernel buffer handle (< APPLE_MEDIA_MAX_BUFFERS) */
    uint64_t offset;                /* Input: byte offset within kernel allocation */
    uint32_t length;                /* Input: byte count to write or read (1..APPLE_MEDIA_MAX_XFER_BYTES) */
    uint32_t bytes_transferred;     /* Output: actual byte count copied */
    /* Trailing payload bytes (`length` bytes) follow immediately in the METHOD_BUFFERED buffer */
} apple_media_buffer_xfer_t;

AMED_STATIC_ASSERT(sizeof(apple_media_buffer_xfer_t) == 48u, ioctl_buffer_xfer_48b);

/* ==========================================================================
 * 9. IOCTL_APPLE_MEDIA_SUBMIT_JPEG (AJP0 / AJP1 Dual Hardware JPEG)
 * ========================================================================== */

typedef struct apple_media_submit_jpeg {
    apple_media_ioctl_hdr_t hdr;
    uint32_t session_handle;        /* Input: AJP decode session handle */
    uint32_t bitstream_buf_handle;  /* Input: compressed JPEG buffer handle */
    uint32_t bitstream_offset;      /* Input: byte offset within JPEG buffer */
    uint32_t bitstream_length;      /* Input: valid compressed byte count */
    uint32_t output_buf_handle;     /* Input: output YUV surface buffer handle */
    uint32_t output_y_offset;       /* Input: Y plane byte offset */
    uint32_t output_uv_offset;      /* Input: UV plane byte offset */
    uint32_t output_stride;         /* Input: 64B-aligned plane stride */
    uint32_t out_unit_index;        /* Output: selected AJP unit (0=jpeg0, 1=jpeg1) */
    uint32_t reserved;              /* Must be 0 */
    uint64_t out_fence_value;       /* Output: monotonic completion fence */
} apple_media_submit_jpeg_t;

AMED_STATIC_ASSERT(sizeof(apple_media_submit_jpeg_t) == 72u, ioctl_submit_jpeg_72b);

/* ==========================================================================
 * 10. IOCTL_APPLE_MEDIA_SUBMIT_PRORES (APR Hardware ProRes Decode / Encode)
 * ========================================================================== */

typedef struct apple_media_submit_prores {
    apple_media_ioctl_hdr_t hdr;
    uint32_t session_handle;        /* Input: APR session handle */
    uint32_t direction;             /* Input: apple_media_direction_t (DECODE or ENCODE) */
    uint32_t src_buf_handle;        /* Input: bitstream (decode) or surface (encode) handle */
    uint32_t src_offset;            /* Input: byte offset in src buffer */
    uint32_t src_length;            /* Input: valid input byte count */
    uint32_t dst_buf_handle;        /* Input: surface (decode) or bitstream (encode) handle */
    uint32_t dst_y_offset;          /* Input: Y/packed plane offset (or dst offset for encode) */
    uint32_t dst_uv_offset;         /* Input: UV plane offset (if semi-planar) */
    uint32_t stride;                /* Input: 64B-aligned surface stride */
    uint32_t profile;               /* Input: ProRes profile (0..5) */
    uint32_t out_bytes;             /* Output: produced byte count (if sync) */
    uint32_t reserved;              /* Must be 0 */
    uint64_t out_fence_value;       /* Output: monotonic completion fence */
} apple_media_submit_prores_t;

AMED_STATIC_ASSERT(sizeof(apple_media_submit_prores_t) == 80u, ioctl_submit_prores_80b);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_MEDIA_IOCTL_H_ */

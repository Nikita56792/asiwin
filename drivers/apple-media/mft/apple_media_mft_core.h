/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_media_mft_core.h - Portable C11 Windows Media Foundation Transform Core
 *
 * Implements the platform-independent state machine behind `AppleMediaMft.dll`
 * (`IMFTransform` for `MFT_CATEGORY_VIDEO_DECODER` and `MFT_CATEGORY_VIDEO_ENCODER`):
 *   - Input/output media-type enumeration & negotiation (NV12 / P010, 64B stride)
 *   - Annex-B pass-through + MP4 AVCC/HVCC 4-byte length-prefixed -> Annex-B conversion
 *   - Parameter-set caching & mid-stream resolution `MF_E_TRANSFORM_STREAM_CHANGE`
 *   - Flush / Drain / Discontinuity / End-of-Stream / D3D Manager state machine
 *   - Hardware IOCTL dispatch callback + CPU-safe fallback hook (e.g. AV1 on M2)
 *
 * Freestanding C11: zero libc, zero FPU, compiles on host AND ARM64 MSVC freestanding.
 */

#ifndef APPLE_MEDIA_MFT_CORE_H_
#define APPLE_MEDIA_MFT_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../core/apple_avd.h"
#include "../core/apple_ave.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum amed_mft_role {
    AMED_MFT_ROLE_DECODER = 1u, /* MFT_CATEGORY_VIDEO_DECODER */
    AMED_MFT_ROLE_ENCODER = 2u  /* MFT_CATEGORY_VIDEO_ENCODER */
} amed_mft_role_t;

/* Status codes corresponding 1:1 with Windows Media Foundation HRESULTs */
typedef enum amed_mft_status {
    AMED_MFT_OK              =  0,  /* S_OK */
    AMED_MFT_NEED_MORE_INPUT =  1,  /* MF_E_TRANSFORM_NEED_MORE_INPUT */
    AMED_MFT_STREAM_CHANGE   =  2,  /* MF_E_TRANSFORM_STREAM_CHANGE */
    AMED_MFT_NOT_ACCEPTING   = -1,  /* MF_E_NOTACCEPTING */
    AMED_MFT_NO_MORE_TYPES   = -2,  /* MF_E_NO_MORE_TYPES */
    AMED_MFT_INVALID_TYPE    = -3,  /* MF_E_INVALIDMEDIATYPE */
    AMED_MFT_BAD_PARAM       = -4,  /* E_INVALIDARG */
    AMED_MFT_BAD_STATE       = -5,  /* MF_E_TRANSFORM_TYPE_NOT_SET */
    AMED_MFT_BUFFER_TOO_SMALL = -6, /* MF_E_BUFFERTOOSMALL */
    AMED_MFT_HW_ERROR        = -7   /* E_FAIL / hardware fault */
} amed_mft_status_t;

typedef enum amed_mft_message {
    AMED_MFT_MSG_NOTIFY_BEGIN_STREAMING = 1u,
    AMED_MFT_MSG_NOTIFY_END_STREAMING   = 2u,
    AMED_MFT_MSG_NOTIFY_START_OF_STREAM = 3u,
    AMED_MFT_MSG_NOTIFY_END_OF_STREAM   = 4u,
    AMED_MFT_MSG_COMMAND_FLUSH          = 5u,
    AMED_MFT_MSG_COMMAND_DRAIN          = 6u,
    AMED_MFT_MSG_SET_D3D_MANAGER        = 7u
} amed_mft_message_t;

typedef struct amed_mft_media_type {
    apple_media_codec_t  codec;          /* Compressed format (H264/HEVC/VP9/AV1) or NONE */
    apple_media_pixfmt_t pixfmt;         /* Raw format (NV12/P010) or NONE */
    uint32_t             width;
    uint32_t             height;
    uint32_t             fps_num;        /* Rational numerator (e.g. 60000) */
    uint32_t             fps_den;        /* Rational denominator (e.g. 1001) */
    uint32_t             default_stride; /* 64B-aligned byte pitch */
    uint32_t             uv_offset;      /* Y plane size / UV start offset */
    uint64_t             min_sample_size;/* Minimum buffer size in bytes */
    uint32_t             bitrate_bps;    /* Encoder target bitrate */
    uint32_t             profile_idc;
    uint32_t             level_idc;
    bool                 is_10bit;
    bool                 avcc_length_prefixed; /* true for MP4 4-byte length prefix */
} amed_mft_media_type_t;

#define AMED_MFT_QUEUE_DEPTH      8u
#define AMED_MFT_SAMPLE_MAX_BYTES 4096u /* Inline staging cap for freestanding core queue */

typedef struct amed_mft_sample_meta {
    uint64_t pts_100ns;
    uint64_t duration_100ns;
    uint32_t payload_len;
    bool     clean_point;    /* Keyframe / IDR */
    bool     discontinuity;
    bool     used_sw_fallback;
    bool     has_pts;        /* true when input sample carried a valid timestamp */
} amed_mft_sample_meta_t;

typedef struct amed_mft_queued_sample {
    bool                   occupied;
    amed_mft_sample_meta_t meta;
    uint32_t               src_width;
    uint32_t               src_height;
    uint8_t                data[AMED_MFT_SAMPLE_MAX_BYTES];
} amed_mft_queued_sample_t;

/* Backend execution callback (HW IOCTL driver or CPU-safe fallback) */
typedef apple_media_status_t (*amed_mft_process_fn)(void *ctx,
                                                    amed_mft_role_t role,
                                                    const amed_mft_media_type_t *in_type,
                                                    const amed_mft_media_type_t *out_type,
                                                    const uint8_t *in_data,
                                                    uint32_t in_len,
                                                    uint8_t *out_data,
                                                    uint32_t out_cap,
                                                    uint32_t *out_written,
                                                    bool *out_clean_point);

typedef struct amed_mft_backend_ops {
    void               *ctx;
    amed_mft_process_fn hw_process;  /* Primary HW path (\\.\AppleMedia IOCTL) */
    amed_mft_process_fn sw_fallback; /* Optional CPU-safe fallback (e.g. AV1 on M2) */
} amed_mft_backend_ops_t;

typedef struct amed_mft_ctx {
    const apple_media_soc_profile_t *soc;
    amed_mft_role_t                  role;
    amed_mft_backend_ops_t           ops;
    bool                             allow_sw_fallback;
    bool                             d3d_zero_copy_enabled;
    bool                             streaming;
    bool                             draining;
    bool                             end_of_stream;
    bool                             pending_stream_change;
    bool                             pending_discontinuity;
    bool                             input_type_set;
    bool                             output_type_set;
    amed_mft_media_type_t            input_type;
    amed_mft_media_type_t            output_type;
    avd_h264_sps_t                   cached_h264_sps;
    avd_h264_pps_t                   cached_h264_pps;
    avd_hevc_sps_t                   cached_hevc_sps;
    avd_av1_seq_hdr_t                cached_av1_seq_hdr;
    uintptr_t                        d3d_manager_token;
    uint32_t                         q_head;
    uint32_t                         q_tail;
    uint32_t                         q_count;
    amed_mft_queued_sample_t         queue[AMED_MFT_QUEUE_DEPTH];
    uint64_t                         hw_frames_processed;
    uint64_t                         sw_fallback_frames;
    uint64_t                         stream_changes;
    uint64_t                         flushes;
} amed_mft_ctx_t;

/* Core MFT lifecycle & IMFTransform-equivalent entrypoints */
amed_mft_status_t apple_mft_init(amed_mft_ctx_t *mft,
                                 const apple_media_soc_profile_t *soc,
                                 amed_mft_role_t role,
                                 const amed_mft_backend_ops_t *ops,
                                 bool allow_sw_fallback);
amed_mft_status_t apple_mft_get_input_available_type(const amed_mft_ctx_t *mft,
                                                     uint32_t type_index,
                                                     amed_mft_media_type_t *out_type);
amed_mft_status_t apple_mft_get_output_available_type(const amed_mft_ctx_t *mft,
                                                      uint32_t type_index,
                                                      amed_mft_media_type_t *out_type);
amed_mft_status_t apple_mft_set_input_type(amed_mft_ctx_t *mft,
                                           const amed_mft_media_type_t *type);
amed_mft_status_t apple_mft_set_output_type(amed_mft_ctx_t *mft,
                                            const amed_mft_media_type_t *type);
amed_mft_status_t apple_mft_process_message(amed_mft_ctx_t *mft,
                                            amed_mft_message_t msg,
                                            uintptr_t param);
amed_mft_status_t apple_mft_normalize_annexb(const uint8_t *in_buf,
                                             uint32_t in_len,
                                             bool length_prefixed_4b,
                                             uint8_t *out_buf,
                                             uint32_t out_cap,
                                             uint32_t *out_len);
amed_mft_status_t apple_mft_process_input(amed_mft_ctx_t *mft,
                                          const uint8_t *data,
                                          uint32_t len,
                                          const amed_mft_sample_meta_t *meta);
amed_mft_status_t apple_mft_process_output(amed_mft_ctx_t *mft,
                                           uint8_t *out_buf,
                                           uint32_t out_cap,
                                           amed_mft_sample_meta_t *out_meta);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_MEDIA_MFT_CORE_H_ */

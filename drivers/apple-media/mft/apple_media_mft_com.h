/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_media_mft_com.h - Windows 11 ARM64 Media Foundation COM MFT Interface
 *
 * Exposes two standards-compliant Windows Media Foundation Transforms (`IMFTransform`)
 * hosted in `AppleMediaMft.dll`:
 *   1. Apple Silicon Hardware Video Decoder MFT (`CLSID_AppleMediaVideoDecoderMFT`)
 *      - Category: MFT_CATEGORY_VIDEO_DECODER
 *      - Inputs  : H.264/AVC, H.265/HEVC, VP9 (+ AV1 on M3/M4 SoCs)
 *      - Outputs : NV12 (8-bit 4:2:0), P010 (10-bit 4:2:0)
 *      - Hardware URL: L"AppleSilicon_AVD_VideoDecoder"
 *   2. Apple Silicon Hardware Video Encoder MFT (`CLSID_AppleMediaVideoEncoderMFT`)
 *      - Category: MFT_CATEGORY_VIDEO_ENCODER
 *      - Inputs  : NV12 (8-bit 4:2:0), P010 (10-bit 4:2:0 for HEVC)
 *      - Outputs : H.264/AVC, H.265/HEVC
 *      - Hardware URL: L"AppleSilicon_AVE2_VideoEncoder"
 *
 * MFT Threading & Execution Contract (Phase 2):
 *   - Synchronous MFT (`MFT_ENUM_FLAG_SYNCMFT`, `MF_TRANSFORM_ASYNC = FALSE`) so
 *     Movies & TV, Edge/Chrome, Photos, and FFmpeg/MFT can instantiate and drive
 *     `ProcessInput` / `ProcessOutput` directly without requiring
 *     `IMFMediaEventGenerator` or `MF_TRANSFORM_ASYNC_UNLOCK`.
 *   - Dynamic format change supported (`MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE = TRUE`)
 *     via `MF_E_TRANSFORM_STREAM_CHANGE` on mid-stream SPS/VP9 resolution or bit-depth
 *     transitions.
 *   - Hardware identity advertised via `MFT_ENUM_HARDWARE_URL_Attribute` and
 *     `MFT_FRIENDLY_NAME_Attribute`; supports both system-memory MF buffers
 *     (`IOCTL_APPLE_MEDIA_WRITE_BUFFER` / `READ_BUFFER`) and D3D11 manager
 *     binding (`MF_SA_D3D11_AWARE = TRUE`, `MFT_MESSAGE_SET_D3D_MANAGER` ->
 *     `APPLE_MEDIA_BUF_SHARED_GPU`).
 *   - Communicates with `AppleMedia.sys` via `GUID_DEVINTERFACE_APPLE_MEDIA`
 *     (`CM_Get_Device_Interface_ListW`) with fallback to `\\.\AppleMedia` using
 *     the frozen `"AMED"` IOCTL ABI (`apple_media_ioctl.h`).
 *
 * Portable C11 layer (GUIDs, subtype mapping, HRESULT conversion, IOCTL marshalling,
 * and `amed_hw_client_t`) compiles on macOS/Linux host for ASan/UBSan unit tests
 * AND inside `AppleMediaMft.dll` on Windows 11 ARM64.
 */

#ifndef APPLE_MEDIA_MFT_COM_H_
#define APPLE_MEDIA_MFT_COM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../include/apple_media_ioctl.h"
#include "apple_media_mft_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. Portable 16-Byte GUID Representation (Binary-Identical to Win32 GUID)
 * ========================================================================== */

typedef struct amed_guid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t  data4[8];
} amed_guid_t;

AMED_STATIC_ASSERT(sizeof(amed_guid_t) == 16u, amed_guid_16b);

/* Device Interface GUID matching AppleMedia.inf & apple_media_kmdf.c:
 * {A4E1D210-6B47-4E91-9C2F-8112414D4544} */
#define AMED_GUID_DEVINTERFACE_INIT \
    { 0xA4E1D210u, 0x6B47u, 0x4E91u, { 0x9Cu, 0x2Fu, 0x81u, 0x12u, 0x41u, 0x4Du, 0x45u, 0x44u } }

/* Decoder MFT CLSID: {A4E1D211-6B47-4E91-9C2F-8112414D4544} */
#define AMED_CLSID_DECODER_INIT \
    { 0xA4E1D211u, 0x6B47u, 0x4E91u, { 0x9Cu, 0x2Fu, 0x81u, 0x12u, 0x41u, 0x4Du, 0x45u, 0x44u } }

/* Encoder MFT CLSID: {A4E1D212-6B47-4E91-9C2F-8112414D4544} */
#define AMED_CLSID_ENCODER_INIT \
    { 0xA4E1D212u, 0x6B47u, 0x4E91u, { 0x9Cu, 0x2Fu, 0x81u, 0x12u, 0x41u, 0x4Du, 0x45u, 0x44u } }

#define AMED_CLSID_DECODER_STR     "{A4E1D211-6B47-4E91-9C2F-8112414D4544}"
#define AMED_CLSID_ENCODER_STR     "{A4E1D212-6B47-4E91-9C2F-8112414D4544}"
#define AMED_DEVINTERFACE_GUID_STR "{A4E1D210-6B47-4E91-9C2F-8112414D4544}"

#define AMED_MFT_DECODER_NAME      "Apple Silicon Hardware Video Decoder MFT"
#define AMED_MFT_ENCODER_NAME      "Apple Silicon Hardware Video Encoder MFT"
#define AMED_MFT_DECODER_HW_URL    "AppleSilicon_AVD_VideoDecoder"
#define AMED_MFT_ENCODER_HW_URL    "AppleSilicon_AVE2_VideoEncoder"

/* Standard Windows Media Foundation GUIDs (portable copies verified against SDK on _WIN32) */
extern const amed_guid_t AMED_GUID_DEVINTERFACE_APPLE_MEDIA;
extern const amed_guid_t AMED_CLSID_VIDEO_DECODER_MFT;
extern const amed_guid_t AMED_CLSID_VIDEO_ENCODER_MFT;

extern const amed_guid_t AMED_MF_MEDIATYPE_VIDEO;
extern const amed_guid_t AMED_MFT_CATEGORY_VIDEO_DECODER;
extern const amed_guid_t AMED_MFT_CATEGORY_VIDEO_ENCODER;
extern const amed_guid_t AMED_IID_IMFDXGIDeviceManager;

extern const amed_guid_t AMED_MF_SUBTYPE_H264;
extern const amed_guid_t AMED_MF_SUBTYPE_H264_ES;
extern const amed_guid_t AMED_MF_SUBTYPE_HEVC;
extern const amed_guid_t AMED_MF_SUBTYPE_HEVC_ES;
extern const amed_guid_t AMED_MF_SUBTYPE_H265;
extern const amed_guid_t AMED_MF_SUBTYPE_VP90;
extern const amed_guid_t AMED_MF_SUBTYPE_AV1;
extern const amed_guid_t AMED_MF_SUBTYPE_NV12;
extern const amed_guid_t AMED_MF_SUBTYPE_P010;
extern const amed_guid_t AMED_MF_SUBTYPE_YUY2;

/* Portable Win32 / Media Foundation HRESULT constants */
#define AMED_HR_S_OK                          ((int32_t)0x00000000u)
#define AMED_HR_S_FALSE                       ((int32_t)0x00000001u)
#define AMED_HR_E_NOTIMPL                     ((int32_t)0x80004001u)
#define AMED_HR_E_POINTER                     ((int32_t)0x80004003u)
#define AMED_HR_E_FAIL                        ((int32_t)0x80004005u)
#define AMED_HR_E_OUTOFMEMORY                 ((int32_t)0x8007000Eu)
#define AMED_HR_E_INVALIDARG                  ((int32_t)0x80070057u)
#define AMED_HR_MF_E_BUFFERTOOSMALL           ((int32_t)0xC00D36B1u)
#define AMED_HR_MF_E_INVALIDSTREAMNUMBER      ((int32_t)0xC00D36B3u)
#define AMED_HR_MF_E_INVALIDMEDIATYPE         ((int32_t)0xC00D36B4u)
#define AMED_HR_MF_E_NOTACCEPTING             ((int32_t)0xC00D36B5u)
#define AMED_HR_MF_E_NO_MORE_TYPES            ((int32_t)0xC00D36B9u)
#define AMED_HR_MF_E_TRANSFORM_TYPE_NOT_SET   ((int32_t)0xC00D6D60u)
#define AMED_HR_MF_E_TRANSFORM_STREAM_CHANGE  ((int32_t)0xC00D6D61u)
#define AMED_HR_MF_E_TRANSFORM_NEED_MORE_INPUT ((int32_t)0xC00D6D72u)

/* MFT_ENUM_FLAG_SYNCMFT matching mfapi.h */
#define AMED_MFT_ENUM_FLAG_SYNCMFT            0x00000001u

/* Default buffer sizing caps for DART-mapped bitstream/surface allocations */
#define AMED_HW_DEFAULT_BITSTREAM_BYTES       (1024u * 1024u) /* 1 MiB (64 x 16 KiB pages) */
#define AMED_HW_DEFAULT_FENCE_TIMEOUT_MS      2000u
#define AMED_HW_XFER_INLINE_BYTES             4096u
#define AMED_HW_XFER_CHUNK_BYTES              (1024u * 1024u) /* 1 MiB chunks <= 16 MiB IOCTL cap */

/* ==========================================================================
 * 2. Portable MFT Metadata & Subtype / HRESULT Mapping Helpers
 * ========================================================================== */

typedef struct amed_mft_reg_descriptor {
    amed_mft_role_t    role;
    amed_guid_t        clsid;
    amed_guid_t        category;
    const char        *friendly_name;
    const char        *hardware_url;
    uint32_t           enum_flags;
    bool               is_async;
    bool               supports_dynamic_format_change;
    bool               d3d11_aware;
    uint32_t           input_type_count;
    const amed_guid_t *input_subtypes;
    uint32_t           output_type_count;
    const amed_guid_t *output_subtypes;
} amed_mft_reg_descriptor_t;

bool amed_guid_equal(const amed_guid_t *a, const amed_guid_t *b);
apple_media_codec_t amed_mf_subtype_to_codec(const amed_guid_t *subtype, bool *out_annexb_es);
bool amed_codec_to_mf_subtype(apple_media_codec_t codec, amed_guid_t *out_subtype);
apple_media_pixfmt_t amed_mf_subtype_to_pixfmt(const amed_guid_t *subtype);
bool amed_pixfmt_to_mf_subtype(apple_media_pixfmt_t pixfmt, amed_guid_t *out_subtype);
int32_t amed_mft_status_to_hresult(amed_mft_status_t st);
const amed_mft_reg_descriptor_t *amed_mft_get_reg_descriptor(amed_mft_role_t role);

/* ==========================================================================
 * 3. Frozen "AMED" IOCTL Packet Builders & Reply Validators
 * ========================================================================== */

void amed_ioctl_init_hdr(apple_media_ioctl_hdr_t *hdr, uint32_t struct_size, uint32_t flags);
apple_media_status_t amed_ioctl_validate_reply(const apple_media_ioctl_hdr_t *hdr,
                                               uint32_t bytes_returned,
                                               uint32_t expected_size);

void amed_ioctl_build_query_caps(apple_media_query_caps_t *req);
void amed_ioctl_build_create_session(apple_media_create_session_t *req,
                                     amed_mft_role_t role,
                                     const amed_mft_media_type_t *in_type,
                                     const amed_mft_media_type_t *out_type);
void amed_ioctl_build_destroy_session(apple_media_destroy_session_t *req,
                                      uint32_t session_handle);
void amed_ioctl_build_alloc_buffer(apple_media_alloc_buffer_t *req,
                                   uint32_t session_handle,
                                   uint32_t usage_flags,
                                   uint64_t size_bytes);
void amed_ioctl_build_free_buffer(apple_media_free_buffer_t *req,
                                  uint32_t session_handle,
                                  uint32_t buf_handle);
void amed_ioctl_build_submit_decode(apple_media_submit_decode_t *req,
                                    uint32_t session_handle,
                                    uint32_t bitstream_buf_handle,
                                    uint32_t bitstream_length,
                                    uint32_t output_buf_handle,
                                    const amed_mft_media_type_t *out_type,
                                    uint32_t decode_flags,
                                    uint64_t pts_100ns);
void amed_ioctl_build_submit_encode(apple_media_submit_encode_t *req,
                                    uint32_t session_handle,
                                    uint32_t input_buf_handle,
                                    const amed_mft_media_type_t *in_type,
                                    uint32_t output_buf_handle,
                                    uint32_t output_max_bytes,
                                    const amed_mft_media_type_t *out_type,
                                    uint32_t encode_flags,
                                    uint32_t rc_mode,
                                    uint32_t qp_value,
                                    uint32_t gop_length,
                                    uint64_t pts_100ns);
void amed_ioctl_build_wait_fence(apple_media_wait_fence_t *req,
                                 uint32_t session_handle,
                                 uint64_t fence_value,
                                 uint32_t timeout_ms);
void amed_ioctl_build_get_stats(apple_media_stats_t *req);
void amed_ioctl_build_write_buffer(apple_media_buffer_xfer_t *req,
                                   uint32_t session_handle,
                                   uint32_t buf_handle,
                                   uint64_t offset,
                                   uint32_t length);
void amed_ioctl_build_read_buffer(apple_media_buffer_xfer_t *req,
                                  uint32_t session_handle,
                                  uint32_t buf_handle,
                                  uint64_t offset,
                                  uint32_t length);
void amed_ioctl_build_submit_jpeg(apple_media_submit_jpeg_t *req,
                                  uint32_t session_handle,
                                  uint32_t bitstream_buf_handle,
                                  uint32_t bitstream_offset,
                                  uint32_t bitstream_length,
                                  uint32_t output_buf_handle,
                                  uint32_t output_y_offset,
                                  uint32_t output_uv_offset,
                                  uint32_t output_stride);
void amed_ioctl_build_submit_prores(apple_media_submit_prores_t *req,
                                    uint32_t session_handle,
                                    apple_media_direction_t direction,
                                    uint32_t src_buf_handle,
                                    uint32_t src_offset,
                                    uint32_t src_length,
                                    uint32_t dst_buf_handle,
                                    uint32_t dst_y_offset,
                                    uint32_t dst_uv_offset,
                                    uint32_t stride,
                                    uint32_t profile);

/* ==========================================================================
 * 4. Hardware Transport Client (`\\.\AppleMedia` or Host Mock IOCTL Backend)
 * ========================================================================== */

/* Low-level DeviceIoControl abstraction (Win32 DeviceIoControl or mock in tests) */
typedef bool (*amed_ioctl_transport_fn)(void *transport_ctx,
                                        uint32_t ioctl_code,
                                        void *inout_buf,
                                        uint32_t buf_size,
                                        uint32_t *out_bytes_returned);

typedef struct amed_hw_client {
    amed_ioctl_transport_fn ioctl_fn;
    void                   *transport_ctx;
    bool                    connected;
    bool                    caps_valid;
    apple_media_query_caps_t caps;
    const apple_media_soc_profile_t *soc;

    /* Active session + DART-mapped KMDF buffer handles (zero raw userptrs) */
    bool                    session_open;
    amed_mft_role_t         session_role;
    apple_media_codec_t     session_codec;
    apple_media_pixfmt_t    session_pixfmt;
    uint32_t                session_width;
    uint32_t                session_height;
    uint32_t                session_handle;
    uint32_t                recommended_stride;
    uint64_t                recommended_surf_size;

    uint32_t                in_buf_handle;
    uint64_t                in_buf_size;
    uint32_t                out_buf_handle;
    uint64_t                out_buf_size;

    /* Frame-level metadata passed from caller into hw_process */
    uint64_t                active_pts_100ns;
    bool                    active_clean_point;
    bool                    active_discontinuity;

    /* Encoder RC defaults */
    uint32_t                enc_rc_mode;
    uint32_t                enc_qp;
    uint32_t                enc_gop_length;
    bool                    enc_low_latency;

    /* D3D11 / DXGI Device Manager state (`MF_SA_D3D11_AWARE`) */
    bool                    d3d11_manager_bound;
    uintptr_t               d3d11_manager_token;
    uint32_t                last_alloc_in_flags;
    uint32_t                last_alloc_out_flags;

    /* Telemetry counters */
    uint64_t                last_fence;
    uint64_t                ioctls_issued;
    uint64_t                ioctls_failed;
    uint64_t                frames_submitted;
    uint64_t                frames_completed;
    uint64_t                bytes_uploaded;
    uint64_t                bytes_downloaded;
} amed_hw_client_t;

void amed_hw_client_init(amed_hw_client_t *client,
                         amed_ioctl_transport_fn ioctl_fn,
                         void *transport_ctx);
apple_media_status_t amed_hw_client_query_caps(amed_hw_client_t *client);
bool amed_hw_client_is_d3d11_aware(const amed_hw_client_t *client);
apple_media_status_t amed_hw_client_set_d3d_manager(amed_hw_client_t *client,
                                                    uintptr_t manager_token);
apple_media_status_t amed_hw_client_ensure_session(amed_hw_client_t *client,
                                                   amed_mft_role_t role,
                                                   const amed_mft_media_type_t *in_type,
                                                   const amed_mft_media_type_t *out_type);
void amed_hw_client_close_session(amed_hw_client_t *client);
apple_media_status_t amed_hw_client_write_buffer(amed_hw_client_t *client,
                                                 uint32_t buf_handle,
                                                 uint64_t offset,
                                                 const uint8_t *src,
                                                 uint32_t len);
apple_media_status_t amed_hw_client_read_buffer(amed_hw_client_t *client,
                                                uint32_t buf_handle,
                                                uint64_t offset,
                                                uint8_t *dst,
                                                uint32_t len);
apple_media_status_t amed_hw_client_get_stats(amed_hw_client_t *client,
                                              apple_media_stats_t *out_stats);

/* `amed_mft_process_fn`-compatible hardware callback bound to `amed_mft_backend_ops_t` */
apple_media_status_t amed_hw_client_process_frame(void *ctx,
                                                  amed_mft_role_t role,
                                                  const amed_mft_media_type_t *in_type,
                                                  const amed_mft_media_type_t *out_type,
                                                  const uint8_t *in_data,
                                                  uint32_t in_len,
                                                  uint8_t *out_data,
                                                  uint32_t out_cap,
                                                  uint32_t *out_written,
                                                  bool *out_clean_point);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_MEDIA_MFT_COM_H_ */

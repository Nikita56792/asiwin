/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_media_mft_com.c - Windows 11 ARM64 Media Foundation COM IMFTransform DLL
 *
 * Implements `AppleMediaMft.dll` in pure C11 (zero C++ runtime, zero FPU,
 * zero unsafe libc calls) wrapping the portable `apple_media_mft_core` state
 * machine and talking to `AppleMedia.sys` over `GUID_DEVINTERFACE_APPLE_MEDIA`
 * (`\\.\AppleMedia`) using the frozen `"AMED"` IOCTL ABI.
 *
 * Exported COM DLL entrypoints (`apple_media_mft.def`):
 *   - DllGetClassObject   (Decoder + Encoder CLSIDs)
 *   - DllCanUnloadNow
 *   - DllRegisterServer   (HKCR\CLSID InprocServer32 + MFTRegister)
 *   - DllUnregisterServer (MFTUnregister + HKCR\CLSID cleanup)
 *
 * Portable Section (always compiled — host ASan/UBSan tests + ARM64 Windows):
 *   - GUID tables, MF subtype <-> AppleMedia codec/pixfmt mapping
 *   - `amed_mft_status_t` -> Media Foundation `HRESULT` mapping
 *   - Frozen `"AMED"` IOCTL packet builders & reply validators
 *   - `amed_hw_client_t` session/buffer/submit/fence orchestration
 *
 * Windows COM Section (`#ifdef _WIN32`):
 *   - Win32 `CM_Get_Device_Interface_ListW` / `\\.\AppleMedia` + `DeviceIoControl`
 *   - Full `IMFTransform` (26-slot vtable), `IClassFactory`, `IMFAttributes`
 *   - Arbitrary-size MF `IMFSample` heap staging synchronized with `amed_mft_ctx_t`
 *   - `DllMain` / `DllGetClassObject` / `DllCanUnloadNow` / `DllRegisterServer` /
 *     `DllUnregisterServer`
 */

#include "apple_media_mft_com.h"

#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * PART A: Portable C11 GUIDs, Registration Descriptors, IOCTL Marshalling
 * ========================================================================== */

const amed_guid_t AMED_GUID_DEVINTERFACE_APPLE_MEDIA = AMED_GUID_DEVINTERFACE_INIT;
const amed_guid_t AMED_CLSID_VIDEO_DECODER_MFT       = AMED_CLSID_DECODER_INIT;
const amed_guid_t AMED_CLSID_VIDEO_ENCODER_MFT       = AMED_CLSID_ENCODER_INIT;

/* MFMediaType_Video: {73646976-0000-0010-8000-00AA00389B71} */
const amed_guid_t AMED_MF_MEDIATYPE_VIDEO = {
    0x73646976u, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

/* MFT_CATEGORY_VIDEO_DECODER: {D6C02D4B-6833-45B4-971A-05A4B04BAB91} */
const amed_guid_t AMED_MFT_CATEGORY_VIDEO_DECODER = {
    0xD6C02D4Bu, 0x6833u, 0x45B4u,
    { 0x97u, 0x1Au, 0x05u, 0xA4u, 0xB0u, 0x4Bu, 0xABu, 0x91u }
};

/* MFT_CATEGORY_VIDEO_ENCODER: {F79EAC7D-E545-4387-BDEE-D647D7BDE42A} */
const amed_guid_t AMED_MFT_CATEGORY_VIDEO_ENCODER = {
    0xF79EAC7Du, 0xE545u, 0x4387u,
    { 0xBDu, 0xEEu, 0xD6u, 0x47u, 0xD7u, 0xBDu, 0xE4u, 0x2Au }
};

/* IID_IMFDXGIDeviceManager: {EB533D5D-2DB6-40F8-97A9-494692014F07} */
const amed_guid_t AMED_IID_IMFDXGIDeviceManager = {
    0xEB533D5Du, 0x2DB6u, 0x40F8u,
    { 0x97u, 0xA9u, 0x49u, 0x46u, 0x92u, 0x01u, 0x4Fu, 0x07u }
};

/* Standard Windows Media Foundation Video Subtype GUIDs */
const amed_guid_t AMED_MF_SUBTYPE_H264 = {
    0x34363248u, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

/* MFVideoFormat_H264_ES: {3F40F4F0-5622-4FF8-B6D8-A17A584BEE5E} */
const amed_guid_t AMED_MF_SUBTYPE_H264_ES = {
    0x3F40F4F0u, 0x5622u, 0x4FF8u,
    { 0xB6u, 0xD8u, 0xA1u, 0x7Au, 0x58u, 0x4Bu, 0xEEu, 0x5Eu }
};

/* MFVideoFormat_HEVC ('HEVC') */
const amed_guid_t AMED_MF_SUBTYPE_HEVC = {
    0x43564548u, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

/* MFVideoFormat_HEVC_ES ('HEVS') */
const amed_guid_t AMED_MF_SUBTYPE_HEVC_ES = {
    0x53564548u, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

/* H265 FourCC alias ('H265') */
const amed_guid_t AMED_MF_SUBTYPE_H265 = {
    0x35363248u, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

/* MFVideoFormat_VP90 ('VP90') */
const amed_guid_t AMED_MF_SUBTYPE_VP90 = {
    0x30395056u, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

/* MFVideoFormat_AV1 ('AV01') */
const amed_guid_t AMED_MF_SUBTYPE_AV1 = {
    0x31305641u, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

/* MFVideoFormat_NV12 ('NV12') */
const amed_guid_t AMED_MF_SUBTYPE_NV12 = {
    0x3231564Eu, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

/* MFVideoFormat_P010 ('P010') */
const amed_guid_t AMED_MF_SUBTYPE_P010 = {
    0x30313050u, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

/* MFVideoFormat_YUY2 ('YUY2') */
const amed_guid_t AMED_MF_SUBTYPE_YUY2 = {
    0x32595559u, 0x0000u, 0x0010u,
    { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};

static const amed_guid_t g_dec_reg_inputs[] = {
    { 0x34363248u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }, /* H264 */
    { 0x3F40F4F0u, 0x5622u, 0x4FF8u, { 0xB6u, 0xD8u, 0xA1u, 0x7Au, 0x58u, 0x4Bu, 0xEEu, 0x5Eu } }, /* H264_ES */
    { 0x43564548u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }, /* HEVC */
    { 0x53564548u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }, /* HEVC_ES */
    { 0x30395056u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }, /* VP90 */
    { 0x31305641u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }  /* AV01 (M3/M4 HW AV1) */
};

static const amed_guid_t g_dec_reg_outputs[] = {
    { 0x3231564Eu, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }, /* NV12 */
    { 0x30313050u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }  /* P010 */
};

static const amed_guid_t g_enc_reg_inputs[] = {
    { 0x3231564Eu, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }, /* NV12 */
    { 0x30313050u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }  /* P010 */
};

static const amed_guid_t g_enc_reg_outputs[] = {
    { 0x34363248u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }, /* H264 */
    { 0x43564548u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }  /* HEVC */
};

static const amed_mft_reg_descriptor_t g_dec_reg_desc = {
    AMED_MFT_ROLE_DECODER,
    AMED_CLSID_DECODER_INIT,
    { 0xD6C02D4Bu, 0x6833u, 0x45B4u, { 0x97u, 0x1Au, 0x05u, 0xA4u, 0xB0u, 0x4Bu, 0xABu, 0x91u } },
    AMED_MFT_DECODER_NAME,
    AMED_MFT_DECODER_HW_URL,
    AMED_MFT_ENUM_FLAG_SYNCMFT,
    false, /* Synchronous MFT contract */
    true,  /* MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE */
    true,  /* MF_SA_D3D11_AWARE (supports IMFDXGIDeviceManager + system-memory fallback) */
    (uint32_t)(sizeof(g_dec_reg_inputs) / sizeof(g_dec_reg_inputs[0])),
    g_dec_reg_inputs,
    (uint32_t)(sizeof(g_dec_reg_outputs) / sizeof(g_dec_reg_outputs[0])),
    g_dec_reg_outputs
};

static const amed_mft_reg_descriptor_t g_enc_reg_desc = {
    AMED_MFT_ROLE_ENCODER,
    AMED_CLSID_ENCODER_INIT,
    { 0xF79EAC7Du, 0xE545u, 0x4387u, { 0xBDu, 0xEEu, 0xD6u, 0x47u, 0xD7u, 0xBDu, 0xE4u, 0x2Au } },
    AMED_MFT_ENCODER_NAME,
    AMED_MFT_ENCODER_HW_URL,
    AMED_MFT_ENUM_FLAG_SYNCMFT,
    false,
    true,
    true,
    (uint32_t)(sizeof(g_enc_reg_inputs) / sizeof(g_enc_reg_inputs[0])),
    g_enc_reg_inputs,
    (uint32_t)(sizeof(g_enc_reg_outputs) / sizeof(g_enc_reg_outputs[0])),
    g_enc_reg_outputs
};

bool amed_guid_equal(const amed_guid_t *a, const amed_guid_t *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    return memcmp(a, b, sizeof(amed_guid_t)) == 0;
}

apple_media_codec_t amed_mf_subtype_to_codec(const amed_guid_t *subtype, bool *out_annexb_es)
{
    if (out_annexb_es != NULL) {
        *out_annexb_es = false;
    }
    if (subtype == NULL) {
        return APPLE_MEDIA_CODEC_NONE;
    }
    if (amed_guid_equal(subtype, &AMED_MF_SUBTYPE_H264)) {
        return APPLE_MEDIA_CODEC_H264;
    }
    if (amed_guid_equal(subtype, &AMED_MF_SUBTYPE_H264_ES)) {
        if (out_annexb_es != NULL) {
            *out_annexb_es = true;
        }
        return APPLE_MEDIA_CODEC_H264;
    }
    if (amed_guid_equal(subtype, &AMED_MF_SUBTYPE_HEVC) ||
        amed_guid_equal(subtype, &AMED_MF_SUBTYPE_H265)) {
        return APPLE_MEDIA_CODEC_HEVC;
    }
    if (amed_guid_equal(subtype, &AMED_MF_SUBTYPE_HEVC_ES)) {
        if (out_annexb_es != NULL) {
            *out_annexb_es = true;
        }
        return APPLE_MEDIA_CODEC_HEVC;
    }
    if (amed_guid_equal(subtype, &AMED_MF_SUBTYPE_VP90)) {
        return APPLE_MEDIA_CODEC_VP9;
    }
    if (amed_guid_equal(subtype, &AMED_MF_SUBTYPE_AV1)) {
        return APPLE_MEDIA_CODEC_AV1;
    }
    return APPLE_MEDIA_CODEC_NONE;
}

bool amed_codec_to_mf_subtype(apple_media_codec_t codec, amed_guid_t *out_subtype)
{
    if (out_subtype == NULL) {
        return false;
    }
    switch (codec) {
    case APPLE_MEDIA_CODEC_H264:
        *out_subtype = AMED_MF_SUBTYPE_H264;
        return true;
    case APPLE_MEDIA_CODEC_HEVC:
        *out_subtype = AMED_MF_SUBTYPE_HEVC;
        return true;
    case APPLE_MEDIA_CODEC_VP9:
        *out_subtype = AMED_MF_SUBTYPE_VP90;
        return true;
    case APPLE_MEDIA_CODEC_AV1:
        *out_subtype = AMED_MF_SUBTYPE_AV1;
        return true;
    default:
        return false;
    }
}

apple_media_pixfmt_t amed_mf_subtype_to_pixfmt(const amed_guid_t *subtype)
{
    if (subtype == NULL) {
        return APPLE_MEDIA_PIXFMT_NONE;
    }
    if (amed_guid_equal(subtype, &AMED_MF_SUBTYPE_NV12)) {
        return APPLE_MEDIA_PIXFMT_NV12;
    }
    if (amed_guid_equal(subtype, &AMED_MF_SUBTYPE_P010)) {
        return APPLE_MEDIA_PIXFMT_P010;
    }
    if (amed_guid_equal(subtype, &AMED_MF_SUBTYPE_YUY2)) {
        return APPLE_MEDIA_PIXFMT_YUY2;
    }
    return APPLE_MEDIA_PIXFMT_NONE;
}

bool amed_pixfmt_to_mf_subtype(apple_media_pixfmt_t pixfmt, amed_guid_t *out_subtype)
{
    if (out_subtype == NULL) {
        return false;
    }
    switch (pixfmt) {
    case APPLE_MEDIA_PIXFMT_NV12:
        *out_subtype = AMED_MF_SUBTYPE_NV12;
        return true;
    case APPLE_MEDIA_PIXFMT_P010:
        *out_subtype = AMED_MF_SUBTYPE_P010;
        return true;
    case APPLE_MEDIA_PIXFMT_YUY2:
        *out_subtype = AMED_MF_SUBTYPE_YUY2;
        return true;
    default:
        return false;
    }
}

int32_t amed_mft_status_to_hresult(amed_mft_status_t st)
{
    switch (st) {
    case AMED_MFT_OK:               return AMED_HR_S_OK;
    case AMED_MFT_NEED_MORE_INPUT:  return AMED_HR_MF_E_TRANSFORM_NEED_MORE_INPUT;
    case AMED_MFT_STREAM_CHANGE:    return AMED_HR_MF_E_TRANSFORM_STREAM_CHANGE;
    case AMED_MFT_NOT_ACCEPTING:    return AMED_HR_MF_E_NOTACCEPTING;
    case AMED_MFT_NO_MORE_TYPES:    return AMED_HR_MF_E_NO_MORE_TYPES;
    case AMED_MFT_INVALID_TYPE:     return AMED_HR_MF_E_INVALIDMEDIATYPE;
    case AMED_MFT_BAD_PARAM:        return AMED_HR_E_INVALIDARG;
    case AMED_MFT_BAD_STATE:        return AMED_HR_MF_E_TRANSFORM_TYPE_NOT_SET;
    case AMED_MFT_BUFFER_TOO_SMALL: return AMED_HR_MF_E_BUFFERTOOSMALL;
    case AMED_MFT_HW_ERROR:
    default:                        return AMED_HR_E_FAIL;
    }
}

const amed_mft_reg_descriptor_t *amed_mft_get_reg_descriptor(amed_mft_role_t role)
{
    if (role == AMED_MFT_ROLE_DECODER) {
        return &g_dec_reg_desc;
    }
    if (role == AMED_MFT_ROLE_ENCODER) {
        return &g_enc_reg_desc;
    }
    return NULL;
}

/* ==========================================================================
 * Frozen "AMED" IOCTL Builders & Validators
 * ========================================================================== */

void amed_ioctl_init_hdr(apple_media_ioctl_hdr_t *hdr, uint32_t struct_size, uint32_t flags)
{
    if (hdr == NULL) {
        return;
    }
    hdr->magic       = APPLE_MEDIA_IOCTL_MAGIC;
    hdr->abi_version = APPLE_MEDIA_ABI_VERSION;
    hdr->struct_size = struct_size;
    hdr->status      = (int32_t)APPLE_MEDIA_OK;
    hdr->flags       = flags;
    hdr->reserved    = 0u;
}

apple_media_status_t amed_ioctl_validate_reply(const apple_media_ioctl_hdr_t *hdr,
                                               uint32_t bytes_returned,
                                               uint32_t expected_size)
{
    if (hdr == NULL || bytes_returned < expected_size) {
        return APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
    }
    if (hdr->magic != APPLE_MEDIA_IOCTL_MAGIC) {
        return APPLE_MEDIA_ERR_BAD_MAGIC;
    }
    if (hdr->abi_version != APPLE_MEDIA_ABI_VERSION) {
        return APPLE_MEDIA_ERR_BAD_VERSION;
    }
    if (hdr->struct_size != expected_size) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    return (apple_media_status_t)hdr->status;
}

void amed_ioctl_build_query_caps(apple_media_query_caps_t *req)
{
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
}

void amed_ioctl_build_create_session(apple_media_create_session_t *req,
                                     amed_mft_role_t role,
                                     const amed_mft_media_type_t *in_type,
                                     const amed_mft_media_type_t *out_type)
{
    if (req == NULL || in_type == NULL || out_type == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);

    if (role == AMED_MFT_ROLE_DECODER) {
        if (in_type->codec == APPLE_MEDIA_CODEC_JPEG) {
            req->engine = (uint32_t)APPLE_MEDIA_ENGINE_AJP;
        } else if (in_type->codec == APPLE_MEDIA_CODEC_PRORES) {
            req->engine = (uint32_t)APPLE_MEDIA_ENGINE_APR;
        } else {
            req->engine = (uint32_t)APPLE_MEDIA_ENGINE_AVD;
        }
        req->codec       = (uint32_t)in_type->codec;
        req->direction   = (uint32_t)APPLE_MEDIA_DIR_DECODE;
        req->pixfmt      = (uint32_t)out_type->pixfmt;
        req->width       = out_type->width;
        req->height      = out_type->height;
        req->fps_num     = (in_type->fps_num > 0u) ? in_type->fps_num : 30u;
        req->fps_den     = (in_type->fps_den > 0u) ? in_type->fps_den : 1u;
        req->profile_idc = in_type->profile_idc;
        req->level_idc   = in_type->level_idc;
    } else {
        req->engine      = (out_type->codec == APPLE_MEDIA_CODEC_PRORES)
                           ? (uint32_t)APPLE_MEDIA_ENGINE_APR
                           : (uint32_t)APPLE_MEDIA_ENGINE_AVE;
        req->codec       = (uint32_t)out_type->codec;
        req->direction   = (uint32_t)APPLE_MEDIA_DIR_ENCODE;
        req->pixfmt      = (uint32_t)in_type->pixfmt;
        req->width       = in_type->width;
        req->height      = in_type->height;
        req->fps_num     = (in_type->fps_num > 0u) ? in_type->fps_num : 30u;
        req->fps_den     = (in_type->fps_den > 0u) ? in_type->fps_den : 1u;
        req->profile_idc = out_type->profile_idc;
        req->level_idc   = out_type->level_idc;
    }
}

void amed_ioctl_build_destroy_session(apple_media_destroy_session_t *req,
                                      uint32_t session_handle)
{
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
    req->session_handle = session_handle;
    req->reserved       = 0u;
}

void amed_ioctl_build_alloc_buffer(apple_media_alloc_buffer_t *req,
                                   uint32_t session_handle,
                                   uint32_t usage_flags,
                                   uint64_t size_bytes)
{
    uint64_t aligned;
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
    aligned = (size_bytes + AMED_DART_PAGE_MASK) & ~AMED_DART_PAGE_MASK;
    if (aligned == 0ULL) {
        aligned = APPLE_MEDIA_PAGE_SIZE;
    }
    req->session_handle = session_handle;
    req->usage_flags    = usage_flags & APPLE_MEDIA_BUF_FLAGS_MASK;
    req->size_bytes     = aligned;
}

void amed_ioctl_build_free_buffer(apple_media_free_buffer_t *req,
                                  uint32_t session_handle,
                                  uint32_t buf_handle)
{
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
    req->session_handle = session_handle;
    req->buf_handle     = buf_handle;
}

void amed_ioctl_build_submit_decode(apple_media_submit_decode_t *req,
                                    uint32_t session_handle,
                                    uint32_t bitstream_buf_handle,
                                    uint32_t bitstream_length,
                                    uint32_t output_buf_handle,
                                    const amed_mft_media_type_t *out_type,
                                    uint32_t decode_flags,
                                    uint64_t pts_100ns)
{
    uint32_t flags;
    if (req == NULL || out_type == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
    flags = decode_flags & APPLE_MEDIA_DEC_FLAGS_MASK;
    if (out_type->pixfmt == APPLE_MEDIA_PIXFMT_P010) {
        flags |= APPLE_MEDIA_DEC_FLAG_OUTPUT_P010;
    }
    req->session_handle       = session_handle;
    req->bitstream_buf_handle = bitstream_buf_handle;
    req->bitstream_offset     = 0u;
    req->bitstream_length     = bitstream_length;
    req->output_buf_handle    = output_buf_handle;
    req->output_y_offset      = 0u;
    req->output_uv_offset     = out_type->uv_offset;
    req->output_stride        = out_type->default_stride;
    req->decode_flags         = flags;
    req->ref_count            = 0u;
    req->pts_100ns            = pts_100ns;
}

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
                                    uint64_t pts_100ns)
{
    uint32_t bitrate;
    if (req == NULL || in_type == NULL || out_type == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);

    bitrate = (out_type->bitrate_bps > 0u) ? out_type->bitrate_bps : 8000000u;
    req->session_handle     = session_handle;
    req->input_buf_handle   = input_buf_handle;
    req->input_y_offset     = 0u;
    req->input_uv_offset    = in_type->uv_offset;
    req->input_stride       = in_type->default_stride;
    req->output_buf_handle  = output_buf_handle;
    req->output_max_bytes   = output_max_bytes;
    req->encode_flags       = encode_flags & APPLE_MEDIA_ENC_FLAGS_MASK;
    req->rc_mode            = (rc_mode <= (uint32_t)APPLE_MEDIA_RC_VBR)
                              ? rc_mode : (uint32_t)APPLE_MEDIA_RC_CBR;
    req->target_bitrate_bps = bitrate;
    req->max_bitrate_bps    = (req->rc_mode == (uint32_t)APPLE_MEDIA_RC_VBR)
                              ? (bitrate + (bitrate / 2u)) : bitrate;
    req->qp_value           = (qp_value <= 51u) ? qp_value : 24u;
    req->gop_length         = (gop_length >= 1u && gop_length <= 600u) ? gop_length : 60u;
    req->b_frame_count      = 0u;
    req->pts_100ns          = pts_100ns;
}

void amed_ioctl_build_wait_fence(apple_media_wait_fence_t *req,
                                 uint32_t session_handle,
                                 uint64_t fence_value,
                                 uint32_t timeout_ms)
{
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
    req->session_handle = session_handle;
    req->timeout_ms     = (timeout_ms > APPLE_MEDIA_MAX_WAIT_TIMEOUT_MS)
                          ? APPLE_MEDIA_MAX_WAIT_TIMEOUT_MS : timeout_ms;
    req->fence_value    = fence_value;
}

void amed_ioctl_build_get_stats(apple_media_stats_t *req)
{
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
}

void amed_ioctl_build_write_buffer(apple_media_buffer_xfer_t *req,
                                   uint32_t session_handle,
                                   uint32_t buf_handle,
                                   uint64_t offset,
                                   uint32_t length)
{
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
    req->session_handle    = session_handle;
    req->buf_handle        = buf_handle;
    req->offset            = offset;
    req->length            = length;
    req->bytes_transferred = 0u;
}

void amed_ioctl_build_read_buffer(apple_media_buffer_xfer_t *req,
                                  uint32_t session_handle,
                                  uint32_t buf_handle,
                                  uint64_t offset,
                                  uint32_t length)
{
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
    req->session_handle    = session_handle;
    req->buf_handle        = buf_handle;
    req->offset            = offset;
    req->length            = length;
    req->bytes_transferred = 0u;
}

void amed_ioctl_build_submit_jpeg(apple_media_submit_jpeg_t *req,
                                  uint32_t session_handle,
                                  uint32_t bitstream_buf_handle,
                                  uint32_t bitstream_offset,
                                  uint32_t bitstream_length,
                                  uint32_t output_buf_handle,
                                  uint32_t output_y_offset,
                                  uint32_t output_uv_offset,
                                  uint32_t output_stride)
{
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
    req->session_handle       = session_handle;
    req->bitstream_buf_handle = bitstream_buf_handle;
    req->bitstream_offset     = bitstream_offset;
    req->bitstream_length     = bitstream_length;
    req->output_buf_handle    = output_buf_handle;
    req->output_y_offset      = output_y_offset;
    req->output_uv_offset     = output_uv_offset;
    req->output_stride        = output_stride;
}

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
                                    uint32_t profile)
{
    if (req == NULL) {
        return;
    }
    memset(req, 0, sizeof(*req));
    amed_ioctl_init_hdr(&req->hdr, (uint32_t)sizeof(*req), 0u);
    req->session_handle = session_handle;
    req->direction      = (uint32_t)direction;
    req->src_buf_handle = src_buf_handle;
    req->src_offset     = src_offset;
    req->src_length     = src_length;
    req->dst_buf_handle = dst_buf_handle;
    req->dst_y_offset   = dst_y_offset;
    req->dst_uv_offset  = dst_uv_offset;
    req->stride         = stride;
    req->profile        = profile;
}

/* ==========================================================================
 * Hardware Transport Client (`amed_hw_client_t`)
 * ========================================================================== */

static uint64_t amed_calc_active_yuv420_bytes(uint32_t stride, uint32_t height)
{
    uint64_t y_bytes  = (uint64_t)stride * (uint64_t)height;
    uint64_t uv_bytes = (uint64_t)stride * (uint64_t)(height / 2u);
    return y_bytes + uv_bytes;
}

static apple_media_status_t amed_hw_call_ioctl(amed_hw_client_t *client,
                                               uint32_t code,
                                               void *buf,
                                               uint32_t expected_size)
{
    uint32_t returned = 0u;
    apple_media_status_t st;

    if (client == NULL || !client->connected || client->ioctl_fn == NULL || buf == NULL) {
        return APPLE_MEDIA_ERR_NO_HW;
    }
    client->ioctls_issued++;
    if (!client->ioctl_fn(client->transport_ctx, code, buf, expected_size, &returned)) {
        client->ioctls_failed++;
        return APPLE_MEDIA_ERR_HW_FAULT;
    }
    st = amed_ioctl_validate_reply((const apple_media_ioctl_hdr_t *)buf, returned, expected_size);
    if (st != APPLE_MEDIA_OK) {
        client->ioctls_failed++;
    }
    return st;
}

void amed_hw_client_init(amed_hw_client_t *client,
                         amed_ioctl_transport_fn ioctl_fn,
                         void *transport_ctx)
{
    if (client == NULL) {
        return;
    }
    memset(client, 0, sizeof(*client));
    client->ioctl_fn       = ioctl_fn;
    client->transport_ctx  = transport_ctx;
    client->connected      = (ioctl_fn != NULL);
    client->soc            = apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8112);
    client->enc_rc_mode    = (uint32_t)APPLE_MEDIA_RC_CBR;
    client->enc_qp         = 24u;
    client->enc_gop_length = 60u;
    client->enc_low_latency = false;
}

apple_media_status_t amed_hw_client_query_caps(amed_hw_client_t *client)
{
    apple_media_query_caps_t req;
    apple_media_status_t st;

    if (client == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    amed_ioctl_build_query_caps(&req);
    st = amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_QUERY_CAPS, &req, (uint32_t)sizeof(req));
    if (st != APPLE_MEDIA_OK) {
        return st;
    }
    client->caps       = req;
    client->caps_valid = true;
    {
        const apple_media_soc_profile_t *prof =
            apple_media_soc_find_by_id((apple_media_soc_id_t)req.soc_id);
        if (prof != NULL) {
            client->soc = prof;
        }
    }
    return APPLE_MEDIA_OK;
}

bool amed_hw_client_is_d3d11_aware(const amed_hw_client_t *client)
{
    if (client == NULL) {
        return false;
    }
    if (client->d3d11_manager_bound) {
        return true;
    }
    if (client->caps_valid) {
        return (client->caps.cap_flags & APPLE_MEDIA_CAP_ZERO_COPY_AGX) != 0ULL ||
               client->caps.hw_ready_mask != 0u;
    }
    return true;
}

apple_media_status_t amed_hw_client_set_d3d_manager(amed_hw_client_t *client,
                                                    uintptr_t manager_token)
{
    bool next_bound;
    if (client == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    next_bound = (manager_token != 0u);
    if (client->session_open && client->d3d11_manager_bound != next_bound) {
        amed_hw_client_close_session(client);
    }
    client->d3d11_manager_bound = next_bound;
    client->d3d11_manager_token = manager_token;
    return APPLE_MEDIA_OK;
}

apple_media_status_t amed_hw_client_write_buffer(amed_hw_client_t *client,
                                                 uint32_t buf_handle,
                                                 uint64_t offset,
                                                 const uint8_t *src,
                                                 uint32_t len)
{
    uint8_t inline_pkt[sizeof(apple_media_buffer_xfer_t) + AMED_HW_XFER_INLINE_BYTES];
    uint8_t *heap_pkt = NULL;
    uint8_t *pkt_buf  = inline_pkt;
    uint32_t chunk_cap = AMED_HW_XFER_INLINE_BYTES;
    uint32_t done = 0u;
    apple_media_status_t st = APPLE_MEDIA_OK;

    if (client == NULL || src == NULL || len == 0u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (!client->connected || client->ioctl_fn == NULL) {
        return APPLE_MEDIA_ERR_NO_HW;
    }
    if (client->session_handle == 0u || buf_handle == 0u ||
        buf_handle >= APPLE_MEDIA_MAX_BUFFERS) {
        return APPLE_MEDIA_ERR_INVALID_HANDLE;
    }
    if (offset > (UINT64_MAX - (uint64_t)len)) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }

    if (len > AMED_HW_XFER_INLINE_BYTES) {
        chunk_cap = (len < AMED_HW_XFER_CHUNK_BYTES) ? len : AMED_HW_XFER_CHUNK_BYTES;
        if (chunk_cap > APPLE_MEDIA_MAX_XFER_BYTES) {
            chunk_cap = APPLE_MEDIA_MAX_XFER_BYTES;
        }
        heap_pkt = (uint8_t *)malloc(sizeof(apple_media_buffer_xfer_t) + (size_t)chunk_cap);
        if (heap_pkt == NULL) {
            return APPLE_MEDIA_ERR_NO_MEMORY;
        }
        pkt_buf = heap_pkt;
    }

    while (done < len) {
        uint32_t rem   = len - done;
        uint32_t chunk = (rem < chunk_cap) ? rem : chunk_cap;
        uint32_t pkt_sz = (uint32_t)sizeof(apple_media_buffer_xfer_t) + chunk;
        uint32_t returned = 0u;
        apple_media_buffer_xfer_t *req = (apple_media_buffer_xfer_t *)(void *)pkt_buf;

        amed_ioctl_build_write_buffer(req, client->session_handle, buf_handle,
                                      offset + (uint64_t)done, chunk);
        memcpy(pkt_buf + sizeof(apple_media_buffer_xfer_t), src + done, chunk);

        client->ioctls_issued++;
        if (!client->ioctl_fn(client->transport_ctx, IOCTL_APPLE_MEDIA_WRITE_BUFFER,
                              pkt_buf, pkt_sz, &returned)) {
            client->ioctls_failed++;
            st = APPLE_MEDIA_ERR_HW_FAULT;
            break;
        }
        st = amed_ioctl_validate_reply(&req->hdr, returned, (uint32_t)sizeof(*req));
        if (st != APPLE_MEDIA_OK) {
            client->ioctls_failed++;
            break;
        }
        if (req->bytes_transferred != chunk) {
            client->ioctls_failed++;
            st = APPLE_MEDIA_ERR_HW_FAULT;
            break;
        }
        done += chunk;
        client->bytes_uploaded += (uint64_t)chunk;
    }

    if (heap_pkt != NULL) {
        free(heap_pkt);
    }
    return st;
}

apple_media_status_t amed_hw_client_read_buffer(amed_hw_client_t *client,
                                                uint32_t buf_handle,
                                                uint64_t offset,
                                                uint8_t *dst,
                                                uint32_t len)
{
    uint8_t inline_pkt[sizeof(apple_media_buffer_xfer_t) + AMED_HW_XFER_INLINE_BYTES];
    uint8_t *heap_pkt = NULL;
    uint8_t *pkt_buf  = inline_pkt;
    uint32_t chunk_cap = AMED_HW_XFER_INLINE_BYTES;
    uint32_t done = 0u;
    apple_media_status_t st = APPLE_MEDIA_OK;

    if (client == NULL || dst == NULL || len == 0u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (!client->connected || client->ioctl_fn == NULL) {
        return APPLE_MEDIA_ERR_NO_HW;
    }
    if (client->session_handle == 0u || buf_handle == 0u ||
        buf_handle >= APPLE_MEDIA_MAX_BUFFERS) {
        return APPLE_MEDIA_ERR_INVALID_HANDLE;
    }
    if (offset > (UINT64_MAX - (uint64_t)len)) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }

    if (len > AMED_HW_XFER_INLINE_BYTES) {
        chunk_cap = (len < AMED_HW_XFER_CHUNK_BYTES) ? len : AMED_HW_XFER_CHUNK_BYTES;
        if (chunk_cap > APPLE_MEDIA_MAX_XFER_BYTES) {
            chunk_cap = APPLE_MEDIA_MAX_XFER_BYTES;
        }
        heap_pkt = (uint8_t *)malloc(sizeof(apple_media_buffer_xfer_t) + (size_t)chunk_cap);
        if (heap_pkt == NULL) {
            return APPLE_MEDIA_ERR_NO_MEMORY;
        }
        pkt_buf = heap_pkt;
    }

    while (done < len) {
        uint32_t rem   = len - done;
        uint32_t chunk = (rem < chunk_cap) ? rem : chunk_cap;
        uint32_t pkt_sz = (uint32_t)sizeof(apple_media_buffer_xfer_t) + chunk;
        uint32_t returned = 0u;
        apple_media_buffer_xfer_t *req = (apple_media_buffer_xfer_t *)(void *)pkt_buf;

        amed_ioctl_build_read_buffer(req, client->session_handle, buf_handle,
                                     offset + (uint64_t)done, chunk);

        client->ioctls_issued++;
        if (!client->ioctl_fn(client->transport_ctx, IOCTL_APPLE_MEDIA_READ_BUFFER,
                              pkt_buf, pkt_sz, &returned)) {
            client->ioctls_failed++;
            st = APPLE_MEDIA_ERR_HW_FAULT;
            break;
        }
        st = amed_ioctl_validate_reply(&req->hdr, returned, (uint32_t)sizeof(*req));
        if (st != APPLE_MEDIA_OK) {
            client->ioctls_failed++;
            break;
        }
        if (returned < pkt_sz || req->bytes_transferred != chunk) {
            client->ioctls_failed++;
            st = APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
            break;
        }
        memcpy(dst + done, pkt_buf + sizeof(apple_media_buffer_xfer_t), chunk);
        done += chunk;
        client->bytes_downloaded += (uint64_t)chunk;
    }

    if (heap_pkt != NULL) {
        free(heap_pkt);
    }
    return st;
}

void amed_hw_client_close_session(amed_hw_client_t *client)
{
    if (client == NULL) {
        return;
    }
    if (client->session_open && client->connected && client->ioctl_fn != NULL) {
        if (client->in_buf_handle != 0u) {
            apple_media_free_buffer_t f;
            amed_ioctl_build_free_buffer(&f, client->session_handle, client->in_buf_handle);
            (void)amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_FREE_BUFFER, &f, (uint32_t)sizeof(f));
        }
        if (client->out_buf_handle != 0u) {
            apple_media_free_buffer_t f;
            amed_ioctl_build_free_buffer(&f, client->session_handle, client->out_buf_handle);
            (void)amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_FREE_BUFFER, &f, (uint32_t)sizeof(f));
        }
        if (client->session_handle != 0u) {
            apple_media_destroy_session_t d;
            amed_ioctl_build_destroy_session(&d, client->session_handle);
            (void)amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_DESTROY_SESSION, &d, (uint32_t)sizeof(d));
        }
    }
    client->session_open          = false;
    client->session_handle        = 0u;
    client->in_buf_handle         = 0u;
    client->in_buf_size           = 0ULL;
    client->out_buf_handle        = 0u;
    client->out_buf_size          = 0ULL;
    client->recommended_stride    = 0u;
    client->recommended_surf_size = 0ULL;
}

apple_media_status_t amed_hw_client_ensure_session(amed_hw_client_t *client,
                                                   amed_mft_role_t role,
                                                   const amed_mft_media_type_t *in_type,
                                                   const amed_mft_media_type_t *out_type)
{
    apple_media_codec_t target_codec;
    apple_media_pixfmt_t target_pixfmt;
    uint32_t target_w, target_h;
    apple_media_create_session_t cs;
    apple_media_alloc_buffer_t ab_in, ab_out;
    apple_media_status_t st;
    uint64_t surf_size;
    uint64_t bs_size;

    if (client == NULL || in_type == NULL || out_type == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (!client->connected || client->ioctl_fn == NULL) {
        return APPLE_MEDIA_ERR_NO_HW;
    }

    target_codec  = (role == AMED_MFT_ROLE_DECODER) ? in_type->codec : out_type->codec;
    target_pixfmt = (role == AMED_MFT_ROLE_DECODER) ? out_type->pixfmt : in_type->pixfmt;
    target_w      = (role == AMED_MFT_ROLE_DECODER) ? out_type->width : in_type->width;
    target_h      = (role == AMED_MFT_ROLE_DECODER) ? out_type->height : in_type->height;

    if (client->session_open &&
        client->session_role == role &&
        client->session_codec == target_codec &&
        client->session_pixfmt == target_pixfmt &&
        client->session_width == target_w &&
        client->session_height == target_h &&
        client->in_buf_handle != 0u &&
        client->out_buf_handle != 0u) {
        return APPLE_MEDIA_OK;
    }

    amed_hw_client_close_session(client);

    amed_ioctl_build_create_session(&cs, role, in_type, out_type);
    st = amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_CREATE_SESSION, &cs, (uint32_t)sizeof(cs));
    if (st != APPLE_MEDIA_OK) {
        return st;
    }
    if (cs.session_handle == 0u) {
        return APPLE_MEDIA_ERR_INVALID_HANDLE;
    }

    client->session_open          = true;
    client->session_role          = role;
    client->session_codec         = target_codec;
    client->session_pixfmt        = target_pixfmt;
    client->session_width         = target_w;
    client->session_height        = target_h;
    client->session_handle        = cs.session_handle;
    client->recommended_stride    = cs.recommended_stride;
    client->recommended_surf_size = cs.recommended_surf_size;

    surf_size = cs.recommended_surf_size;
    if (surf_size == 0ULL) {
        surf_size = (role == AMED_MFT_ROLE_DECODER) ? out_type->min_sample_size : in_type->min_sample_size;
    }
    if (surf_size == 0ULL) {
        surf_size = APPLE_MEDIA_PAGE_SIZE;
    }
    bs_size = AMED_HW_DEFAULT_BITSTREAM_BYTES;
    if (surf_size > bs_size) {
        /* Cap bitstream buffer to 4 MiB for 4K/8K keyframes */
        bs_size = (surf_size > (4ULL * 1024ULL * 1024ULL)) ? (4ULL * 1024ULL * 1024ULL) : surf_size;
    }

    {
        uint32_t surf_flags = APPLE_MEDIA_BUF_SURFACE |
                              (client->d3d11_manager_bound ? APPLE_MEDIA_BUF_SHARED_GPU : 0u);
        if (role == AMED_MFT_ROLE_DECODER) {
            amed_ioctl_build_alloc_buffer(&ab_in, cs.session_handle, APPLE_MEDIA_BUF_BITSTREAM, bs_size);
            amed_ioctl_build_alloc_buffer(&ab_out, cs.session_handle, surf_flags, surf_size);
        } else {
            amed_ioctl_build_alloc_buffer(&ab_in, cs.session_handle, surf_flags, surf_size);
            amed_ioctl_build_alloc_buffer(&ab_out, cs.session_handle, APPLE_MEDIA_BUF_BITSTREAM, bs_size);
        }
        client->last_alloc_in_flags  = ab_in.usage_flags;
        client->last_alloc_out_flags = ab_out.usage_flags;
    }

    st = amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_ALLOC_BUFFER, &ab_in, (uint32_t)sizeof(ab_in));
    if (st != APPLE_MEDIA_OK || ab_in.buf_handle == 0u) {
        amed_hw_client_close_session(client);
        return (st != APPLE_MEDIA_OK) ? st : APPLE_MEDIA_ERR_NO_MEMORY;
    }
    client->in_buf_handle = ab_in.buf_handle;
    client->in_buf_size   = (ab_in.actual_size > 0ULL) ? ab_in.actual_size : ab_in.size_bytes;

    st = amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_ALLOC_BUFFER, &ab_out, (uint32_t)sizeof(ab_out));
    if (st != APPLE_MEDIA_OK || ab_out.buf_handle == 0u) {
        amed_hw_client_close_session(client);
        return (st != APPLE_MEDIA_OK) ? st : APPLE_MEDIA_ERR_NO_MEMORY;
    }
    client->out_buf_handle = ab_out.buf_handle;
    client->out_buf_size   = (ab_out.actual_size > 0ULL) ? ab_out.actual_size : ab_out.size_bytes;

    return APPLE_MEDIA_OK;
}

apple_media_status_t amed_hw_client_get_stats(amed_hw_client_t *client,
                                              apple_media_stats_t *out_stats)
{
    apple_media_stats_t req;
    apple_media_status_t st;

    if (client == NULL || out_stats == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    amed_ioctl_build_get_stats(&req);
    st = amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_GET_STATS, &req, (uint32_t)sizeof(req));
    if (st == APPLE_MEDIA_OK) {
        *out_stats = req;
    }
    return st;
}

apple_media_status_t amed_hw_client_process_frame(void *ctx,
                                                  amed_mft_role_t role,
                                                  const amed_mft_media_type_t *in_type,
                                                  const amed_mft_media_type_t *out_type,
                                                  const uint8_t *in_data,
                                                  uint32_t in_len,
                                                  uint8_t *out_data,
                                                  uint32_t out_cap,
                                                  uint32_t *out_written,
                                                  bool *out_clean_point)
{
    amed_hw_client_t *client = (amed_hw_client_t *)ctx;
    apple_media_status_t st;
    uint64_t fence = 0ULL;
    uint32_t sync_enc_bytes = 0u;
    uint32_t sync_pic_type = 0u;
    apple_media_wait_fence_t wf;

    if (client == NULL || in_type == NULL || out_type == NULL ||
        in_data == NULL || in_len == 0u || out_data == NULL ||
        out_written == NULL || out_clean_point == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (out_cap == 0u) {
        return APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
    }

    st = amed_hw_client_ensure_session(client, role, in_type, out_type);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }

    if ((uint64_t)in_len > client->in_buf_size) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }

    /* Upload user-mode input payload into DART-mapped KMDF kernel buffer */
    st = amed_hw_client_write_buffer(client, client->in_buf_handle, 0ULL, in_data, in_len);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }

    if (role == AMED_MFT_ROLE_DECODER) {
        apple_media_submit_decode_t dec;
        uint32_t dflags = 0u;
        uint64_t active_bytes = amed_calc_active_yuv420_bytes(out_type->default_stride, out_type->height);

        if (client->active_clean_point) {
            dflags |= APPLE_MEDIA_DEC_FLAG_KEYFRAME;
        }
        if (client->active_discontinuity) {
            dflags |= APPLE_MEDIA_DEC_FLAG_DISCONTINUITY;
        }
        amed_ioctl_build_submit_decode(&dec,
                                       client->session_handle,
                                       client->in_buf_handle,
                                       in_len,
                                       client->out_buf_handle,
                                       out_type,
                                       dflags,
                                       client->active_pts_100ns);
        st = amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_SUBMIT_DECODE, &dec, (uint32_t)sizeof(dec));
        if (st != APPLE_MEDIA_OK) {
            return st;
        }
        fence = dec.out_fence_value;
        client->frames_submitted++;
        client->last_fence = fence;

        /* Wait for AVD hardware completion fence (bounded poll for async completion) */
        for (uint32_t attempt = 0u; attempt < 16u; ++attempt) {
            amed_ioctl_build_wait_fence(&wf, client->session_handle, fence, AMED_HW_DEFAULT_FENCE_TIMEOUT_MS);
            st = amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_WAIT_FENCE, &wf, (uint32_t)sizeof(wf));
            if (st != APPLE_MEDIA_OK) {
                return st;
            }
            if (wf.signaled != 0u) {
                break;
            }
        }
        if (wf.signaled == 0u) {
            return APPLE_MEDIA_ERR_TIMEOUT;
        }

        {
            uint64_t produced = (wf.output_bytes > 0u) ? (uint64_t)wf.output_bytes : active_bytes;
            if (produced > (uint64_t)out_cap) {
                return APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
            }
            if (produced > client->out_buf_size) {
                return APPLE_MEDIA_ERR_OUT_OF_RANGE;
            }
            if (produced > 0ULL) {
                st = amed_hw_client_read_buffer(client, client->out_buf_handle, 0ULL,
                                                out_data, (uint32_t)produced);
                if (st != APPLE_MEDIA_OK) {
                    return st;
                }
            }
            *out_written     = (uint32_t)produced;
            *out_clean_point = client->active_clean_point;
        }
    } else {
        apple_media_submit_encode_t enc;
        uint32_t eflags = APPLE_MEDIA_ENC_FLAG_CABAC;
        uint32_t max_out = (client->out_buf_size < (uint64_t)out_cap)
                           ? (uint32_t)client->out_buf_size : out_cap;

        if (client->active_clean_point) {
            eflags |= APPLE_MEDIA_ENC_FLAG_FORCE_IDR;
        }
        if (client->enc_low_latency) {
            eflags |= APPLE_MEDIA_ENC_FLAG_LOW_LATENCY;
        }
        amed_ioctl_build_submit_encode(&enc,
                                       client->session_handle,
                                       client->in_buf_handle,
                                       in_type,
                                       client->out_buf_handle,
                                       max_out,
                                       out_type,
                                       eflags,
                                       client->enc_rc_mode,
                                       client->enc_qp,
                                       client->enc_gop_length,
                                       client->active_pts_100ns);
        st = amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_SUBMIT_ENCODE, &enc, (uint32_t)sizeof(enc));
        if (st != APPLE_MEDIA_OK) {
            return st;
        }
        fence          = enc.out_fence_value;
        sync_enc_bytes = enc.out_encoded_bytes;
        sync_pic_type  = enc.out_picture_type;
        client->frames_submitted++;
        client->last_fence = fence;

        /* Wait for AVE2 hardware completion fence (bounded poll for async completion) */
        for (uint32_t attempt = 0u; attempt < 16u; ++attempt) {
            amed_ioctl_build_wait_fence(&wf, client->session_handle, fence, AMED_HW_DEFAULT_FENCE_TIMEOUT_MS);
            st = amed_hw_call_ioctl(client, IOCTL_APPLE_MEDIA_WAIT_FENCE, &wf, (uint32_t)sizeof(wf));
            if (st != APPLE_MEDIA_OK) {
                return st;
            }
            if (wf.signaled != 0u) {
                break;
            }
        }
        if (wf.signaled == 0u) {
            return APPLE_MEDIA_ERR_TIMEOUT;
        }

        {
            uint32_t encoded = (wf.output_bytes > 0u) ? wf.output_bytes : sync_enc_bytes;
            if (encoded > out_cap) {
                return APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
            }
            if ((uint64_t)encoded > client->out_buf_size) {
                return APPLE_MEDIA_ERR_OUT_OF_RANGE;
            }
            if (encoded > 0u) {
                st = amed_hw_client_read_buffer(client, client->out_buf_handle, 0ULL,
                                                out_data, encoded);
                if (st != APPLE_MEDIA_OK) {
                    return st;
                }
            }
            *out_written     = encoded;
            *out_clean_point = (sync_pic_type == 1u) || client->active_clean_point;
        }
    }

    client->frames_completed++;
    return APPLE_MEDIA_OK;
}

/* ==========================================================================
 * PART B: Real Windows 11 ARM64 COM `IMFTransform` DLL Implementation
 * ========================================================================== */

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#ifndef CINTERFACE
#define CINTERFACE
#endif

#include <windows.h>
#include <objbase.h>
#include <cfgmgr32.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>

/* Verify binary equivalence between portable `amed_guid_t` / `AMED_HR_*` and Windows SDK */
AMED_STATIC_ASSERT(sizeof(GUID) == sizeof(amed_guid_t), win32_guid_matches_amed_guid);
AMED_STATIC_ASSERT((uint32_t)AMED_HR_MF_E_TRANSFORM_NEED_MORE_INPUT == (uint32_t)MF_E_TRANSFORM_NEED_MORE_INPUT, hr_need_more);
AMED_STATIC_ASSERT((uint32_t)AMED_HR_MF_E_TRANSFORM_STREAM_CHANGE == (uint32_t)MF_E_TRANSFORM_STREAM_CHANGE, hr_stream_chg);
AMED_STATIC_ASSERT((uint32_t)AMED_HR_MF_E_NOTACCEPTING == (uint32_t)MF_E_NOTACCEPTING, hr_not_accepting);
AMED_STATIC_ASSERT((uint32_t)AMED_HR_MF_E_NO_MORE_TYPES == (uint32_t)MF_E_NO_MORE_TYPES, hr_no_more_types);
AMED_STATIC_ASSERT((uint32_t)AMED_HR_MF_E_INVALIDMEDIATYPE == (uint32_t)MF_E_INVALIDMEDIATYPE, hr_invalid_mt);
AMED_STATIC_ASSERT((uint32_t)AMED_HR_MF_E_TRANSFORM_TYPE_NOT_SET == (uint32_t)MF_E_TRANSFORM_TYPE_NOT_SET, hr_type_not_set);
AMED_STATIC_ASSERT((uint32_t)AMED_HR_MF_E_BUFFERTOOSMALL == (uint32_t)MF_E_BUFFERTOOSMALL, hr_buf_too_small);
AMED_STATIC_ASSERT((uint32_t)AMED_HR_MF_E_INVALIDSTREAMNUMBER == (uint32_t)MF_E_INVALIDSTREAMNUMBER, hr_bad_stream);

static HMODULE       g_dll_module    = NULL;
static volatile LONG g_dll_ref_count = 0;

static void amed_guid_to_win(const amed_guid_t *src, GUID *dst)
{
    memcpy(dst, src, sizeof(GUID));
}

static void amed_guid_from_win(const GUID *src, amed_guid_t *dst)
{
    memcpy(dst, src, sizeof(amed_guid_t));
}

static UINT64 amed_pack_u32_pair(UINT32 hi, UINT32 lo)
{
    return (((UINT64)hi) << 32u) | (UINT64)lo;
}

static void amed_unpack_u32_pair(UINT64 packed, UINT32 *hi, UINT32 *lo)
{
    *hi = (UINT32)(packed >> 32u);
    *lo = (UINT32)(packed & 0xFFFFFFFFULL);
}

/* ==========================================================================
 * Win32 Kernel Device Transport (`GUID_DEVINTERFACE_APPLE_MEDIA` / `\\.\AppleMedia`)
 * ========================================================================== */

typedef struct amed_win32_device {
    HANDLE handle;
} amed_win32_device_t;

static HANDLE amed_win32_open_device(void)
{
    GUID ifaceGuid;
    ULONG listChars = 0u;
    CONFIGRET cr;
    HANDLE h = INVALID_HANDLE_VALUE;

    amed_guid_to_win(&AMED_GUID_DEVINTERFACE_APPLE_MEDIA, &ifaceGuid);
    cr = CM_Get_Device_Interface_List_SizeW(&listChars,
                                            &ifaceGuid,
                                            NULL,
                                            CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr == CR_SUCCESS && listChars > 1u) {
        WCHAR *buf = (WCHAR *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                        (SIZE_T)listChars * sizeof(WCHAR));
        if (buf != NULL) {
            cr = CM_Get_Device_Interface_ListW(&ifaceGuid,
                                               NULL,
                                               buf,
                                               listChars,
                                               CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
            if (cr == CR_SUCCESS && buf[0] != L'\0') {
                h = CreateFileW(buf,
                                GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL,
                                OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL,
                                NULL);
            }
            HeapFree(GetProcessHeap(), 0u, buf);
        }
    }

    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileW(L"\\\\.\\AppleMedia",
                        GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL,
                        OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL,
                        NULL);
    }
    return h;
}

static bool amed_win32_ioctl_transport(void *transport_ctx,
                                       uint32_t ioctl_code,
                                       void *inout_buf,
                                       uint32_t buf_size,
                                       uint32_t *out_bytes_returned)
{
    amed_win32_device_t *dev = (amed_win32_device_t *)transport_ctx;
    DWORD bytesRet = 0u;
    BOOL ok;

    if (dev == NULL || dev->handle == INVALID_HANDLE_VALUE || inout_buf == NULL) {
        return false;
    }
    ok = DeviceIoControl(dev->handle,
                         (DWORD)ioctl_code,
                         inout_buf,
                         (DWORD)buf_size,
                         inout_buf,
                         (DWORD)buf_size,
                         &bytesRet,
                         NULL);
    if (out_bytes_returned != NULL) {
        *out_bytes_returned = (uint32_t)bytesRet;
    }
    return ok != FALSE;
}

/* ==========================================================================
 * COM `IMFTransform` Object State & Arbitrary-Size User-Mode Staging Ring
 * ========================================================================== */

typedef struct amed_um_sample_slot {
    bool     valid;
    uint8_t *data;
    uint32_t len;
    uint32_t cap;
} amed_um_sample_slot_t;

typedef struct amed_com_mft {
    IMFTransform          iface; /* Must be first member for COM pointer casts */
    volatile LONG         ref_count;
    CRITICAL_SECTION      lock;
    amed_mft_role_t       role;
    IMFAttributes        *attributes;
    IUnknown             *d3d_manager;
    amed_win32_device_t   win_dev;
    amed_hw_client_t      hw;
    amed_mft_ctx_t        core;
    amed_um_sample_slot_t um_queue[AMED_MFT_QUEUE_DEPTH];
} amed_com_mft_t;

static void amed_um_queue_clear(amed_com_mft_t *self)
{
    for (uint32_t i = 0u; i < AMED_MFT_QUEUE_DEPTH; ++i) {
        self->um_queue[i].valid = false;
        self->um_queue[i].len   = 0u;
    }
}

static void amed_um_queue_free(amed_com_mft_t *self)
{
    for (uint32_t i = 0u; i < AMED_MFT_QUEUE_DEPTH; ++i) {
        if (self->um_queue[i].data != NULL) {
            HeapFree(GetProcessHeap(), 0u, self->um_queue[i].data);
            self->um_queue[i].data = NULL;
        }
        self->um_queue[i].valid = false;
        self->um_queue[i].len   = 0u;
        self->um_queue[i].cap   = 0u;
    }
}

static bool amed_um_slot_reserve(amed_um_sample_slot_t *slot, uint32_t needed)
{
    uint8_t *buf;
    if (slot->cap >= needed && slot->data != NULL) {
        return true;
    }
    if (slot->data != NULL) {
        HeapFree(GetProcessHeap(), 0u, slot->data);
        slot->data = NULL;
        slot->cap  = 0u;
    }
    buf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0u, (SIZE_T)needed);
    if (buf == NULL) {
        return false;
    }
    slot->data = buf;
    slot->cap  = needed;
    return true;
}

/* Backend callback bridging `amed_mft_ctx_t` -> `amed_hw_client_t` with full-size UM payload */
static apple_media_status_t amed_com_hw_process_cb(void *ctx,
                                                   amed_mft_role_t role,
                                                   const amed_mft_media_type_t *in_type,
                                                   const amed_mft_media_type_t *out_type,
                                                   const uint8_t *in_data,
                                                   uint32_t in_len,
                                                   uint8_t *out_data,
                                                   uint32_t out_cap,
                                                   uint32_t *out_written,
                                                   bool *out_clean_point)
{
    amed_com_mft_t *self = (amed_com_mft_t *)ctx;
    uint32_t tail_idx = self->core.q_tail;
    const amed_mft_queued_sample_t *qslot = &self->core.queue[tail_idx];
    const uint8_t *actual_in = in_data;
    uint32_t actual_len = in_len;
    apple_media_status_t st;

    if (self->um_queue[tail_idx].valid && self->um_queue[tail_idx].data != NULL) {
        actual_in  = self->um_queue[tail_idx].data;
        actual_len = self->um_queue[tail_idx].len;
    }

    self->hw.active_pts_100ns     = qslot->meta.pts_100ns;
    self->hw.active_clean_point   = qslot->meta.clean_point;
    self->hw.active_discontinuity = qslot->meta.discontinuity;

    st = amed_hw_client_process_frame(&self->hw,
                                      role,
                                      in_type,
                                      out_type,
                                      actual_in,
                                      actual_len,
                                      out_data,
                                      out_cap,
                                      out_written,
                                      out_clean_point);
    if (st != APPLE_MEDIA_ERR_BUFFER_TOO_SMALL) {
        /* Clear user-mode staging slot on both success and non-retryable HW error
         * so um_queue[] stays in lockstep with apple_mft_process_output() popping q_tail. */
        self->um_queue[tail_idx].valid = false;
        self->um_queue[tail_idx].len   = 0u;
    }
    return st;
}

/* ==========================================================================
 * Media Foundation IMFMediaType <-> amed_mft_media_type_t Conversion
 * ========================================================================== */

static HRESULT amed_build_mf_media_type(const amed_mft_media_type_t *src,
                                        IMFMediaType **ppOut)
{
    IMFMediaType *mt = NULL;
    GUID majorGuid, subGuid;
    amed_guid_t subAmed;
    HRESULT hr;

    if (src == NULL || ppOut == NULL) {
        return E_POINTER;
    }
    *ppOut = NULL;

    if (src->codec != APPLE_MEDIA_CODEC_NONE) {
        if (!amed_codec_to_mf_subtype(src->codec, &subAmed)) {
            return MF_E_INVALIDMEDIATYPE;
        }
    } else if (src->pixfmt != APPLE_MEDIA_PIXFMT_NONE) {
        if (!amed_pixfmt_to_mf_subtype(src->pixfmt, &subAmed)) {
            return MF_E_INVALIDMEDIATYPE;
        }
    } else {
        return MF_E_INVALIDMEDIATYPE;
    }

    hr = MFCreateMediaType(&mt);
    if (FAILED(hr)) {
        return hr;
    }

    amed_guid_to_win(&AMED_MF_MEDIATYPE_VIDEO, &majorGuid);
    amed_guid_to_win(&subAmed, &subGuid);

    hr = IMFMediaType_SetGUID(mt, &MF_MT_MAJOR_TYPE, &majorGuid);
    if (SUCCEEDED(hr)) {
        hr = IMFMediaType_SetGUID(mt, &MF_MT_SUBTYPE, &subGuid);
    }
    if (SUCCEEDED(hr)) {
        hr = IMFMediaType_SetUINT64(mt, &MF_MT_FRAME_SIZE,
                                    amed_pack_u32_pair(src->width, src->height));
    }
    if (SUCCEEDED(hr)) {
        UINT32 fnum = (src->fps_num > 0u) ? src->fps_num : 30u;
        UINT32 fden = (src->fps_den > 0u) ? src->fps_den : 1u;
        hr = IMFMediaType_SetUINT64(mt, &MF_MT_FRAME_RATE, amed_pack_u32_pair(fnum, fden));
    }
    if (SUCCEEDED(hr)) {
        hr = IMFMediaType_SetUINT64(mt, &MF_MT_PIXEL_ASPECT_RATIO, amed_pack_u32_pair(1u, 1u));
    }
    if (SUCCEEDED(hr)) {
        hr = IMFMediaType_SetUINT32(mt, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    }
    if (SUCCEEDED(hr) && src->pixfmt != APPLE_MEDIA_PIXFMT_NONE) {
        UINT64 activeBytes = amed_calc_active_yuv420_bytes(src->default_stride, src->height);
        hr = IMFMediaType_SetUINT32(mt, &MF_MT_DEFAULT_STRIDE, src->default_stride);
        if (SUCCEEDED(hr)) {
            hr = IMFMediaType_SetUINT32(mt, &MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        }
        if (SUCCEEDED(hr)) {
            hr = IMFMediaType_SetUINT32(mt, &MF_MT_FIXED_SIZE_SAMPLES, TRUE);
        }
        if (SUCCEEDED(hr) && activeBytes <= 0xFFFFFFFFULL) {
            hr = IMFMediaType_SetUINT32(mt, &MF_MT_SAMPLE_SIZE, (UINT32)activeBytes);
        }
    }
    if (SUCCEEDED(hr) && src->codec != APPLE_MEDIA_CODEC_NONE && src->bitrate_bps > 0u) {
        hr = IMFMediaType_SetUINT32(mt, &MF_MT_AVG_BITRATE, src->bitrate_bps);
    }

    if (FAILED(hr)) {
        IMFMediaType_Release(mt);
        return hr;
    }
    *ppOut = mt;
    return S_OK;
}

static HRESULT amed_parse_mf_media_type(IMFMediaType *mt,
                                        bool expect_compressed,
                                        const amed_mft_media_type_t *fallback_dims,
                                        amed_mft_media_type_t *out)
{
    GUID majorGuid, subGuid;
    amed_guid_t majorAmed, subAmed;
    UINT64 packed = 0ULL;
    UINT32 u32 = 0u;
    HRESULT hr;

    if (mt == NULL || out == NULL) {
        return E_POINTER;
    }
    memset(out, 0, sizeof(*out));

    hr = IMFMediaType_GetGUID(mt, &MF_MT_MAJOR_TYPE, &majorGuid);
    if (FAILED(hr)) {
        return MF_E_INVALIDMEDIATYPE;
    }
    amed_guid_from_win(&majorGuid, &majorAmed);
    if (!amed_guid_equal(&majorAmed, &AMED_MF_MEDIATYPE_VIDEO)) {
        return MF_E_INVALIDMEDIATYPE;
    }

    hr = IMFMediaType_GetGUID(mt, &MF_MT_SUBTYPE, &subGuid);
    if (FAILED(hr)) {
        return MF_E_INVALIDMEDIATYPE;
    }
    amed_guid_from_win(&subGuid, &subAmed);

    if (expect_compressed) {
        bool is_es = false;
        out->codec = amed_mf_subtype_to_codec(&subAmed, &is_es);
        if (out->codec == APPLE_MEDIA_CODEC_NONE) {
            return MF_E_INVALIDMEDIATYPE;
        }
        /* MP4 containers pass AVCC/HVCC sequence headers via MF_MT_MPEG_SEQUENCE_HEADER
         * without _ES subtype; Annex-B streams either omit it or use _ES. */
        if (!is_es && (out->codec == APPLE_MEDIA_CODEC_H264 || out->codec == APPLE_MEDIA_CODEC_HEVC)) {
            UINT32 seqLen = 0u;
            if (SUCCEEDED(IMFMediaType_GetBlobSize(mt, &MF_MT_MPEG_SEQUENCE_HEADER, &seqLen)) &&
                seqLen >= 4u) {
                /* Check if sequence header starts with Annex-B 00 00 [00] 01 vs AVCC/HVCC config */
                uint8_t hdrBytes[4] = { 0u, 0u, 0u, 0u };
                if (SUCCEEDED(IMFMediaType_GetBlob(mt, &MF_MT_MPEG_SEQUENCE_HEADER,
                                                   hdrBytes, 4u, NULL))) {
                    bool looks_annexb = (hdrBytes[0] == 0u && hdrBytes[1] == 0u &&
                                         (hdrBytes[2] == 1u ||
                                          (hdrBytes[2] == 0u && hdrBytes[3] == 1u)));
                    out->avcc_length_prefixed = !looks_annexb;
                }
            }
        }
    } else {
        out->pixfmt = amed_mf_subtype_to_pixfmt(&subAmed);
        if (out->pixfmt == APPLE_MEDIA_PIXFMT_NONE) {
            return MF_E_INVALIDMEDIATYPE;
        }
        out->is_10bit = (out->pixfmt == APPLE_MEDIA_PIXFMT_P010);
    }

    if (SUCCEEDED(IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_SIZE, &packed))) {
        amed_unpack_u32_pair(packed, &out->width, &out->height);
    } else if (fallback_dims != NULL && fallback_dims->width > 0u && fallback_dims->height > 0u) {
        out->width  = fallback_dims->width;
        out->height = fallback_dims->height;
    } else {
        out->width  = 1920u;
        out->height = 1080u;
    }

    if (SUCCEEDED(IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_RATE, &packed))) {
        amed_unpack_u32_pair(packed, &out->fps_num, &out->fps_den);
    }
    if (out->fps_num == 0u || out->fps_den == 0u) {
        out->fps_num = (fallback_dims != NULL && fallback_dims->fps_num > 0u) ? fallback_dims->fps_num : 30u;
        out->fps_den = (fallback_dims != NULL && fallback_dims->fps_den > 0u) ? fallback_dims->fps_den : 1u;
    }

    if (SUCCEEDED(IMFMediaType_GetUINT32(mt, &MF_MT_DEFAULT_STRIDE, &u32))) {
        /* MF_MT_DEFAULT_STRIDE is stored as signed INT32 cast to UINT32; reject negative bottom-up */
        if ((int32_t)u32 < 0) {
            return MF_E_INVALIDMEDIATYPE;
        }
        out->default_stride = u32;
    }
    if (SUCCEEDED(IMFMediaType_GetUINT32(mt, &MF_MT_AVG_BITRATE, &u32))) {
        out->bitrate_bps = u32;
    }
    if (SUCCEEDED(IMFMediaType_GetUINT32(mt, &MF_MT_MPEG2_PROFILE, &u32))) {
        out->profile_idc = u32;
        if (out->codec == APPLE_MEDIA_CODEC_HEVC && u32 == 2u) {
            out->is_10bit = true;
        }
    }
    if (SUCCEEDED(IMFMediaType_GetUINT32(mt, &MF_MT_MPEG2_LEVEL, &u32))) {
        out->level_idc = u32;
    }

    return S_OK;
}

/* ==========================================================================
 * IMFTransform COM Methods (26-Slot Vtable)
 * ========================================================================== */

static HRESULT STDMETHODCALLTYPE amed_mft_QueryInterface(IMFTransform *This,
                                                         REFIID riid,
                                                         void **ppvObject)
{
    if (ppvObject == NULL) {
        return E_POINTER;
    }
    *ppvObject = NULL;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IMFTransform)) {
        *ppvObject = This;
        IMFTransform_AddRef(This);
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE amed_mft_AddRef(IMFTransform *This)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    return (ULONG)InterlockedIncrement(&self->ref_count);
}

static ULONG STDMETHODCALLTYPE amed_mft_Release(IMFTransform *This)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    LONG count = InterlockedDecrement(&self->ref_count);
    if (count == 0) {
        amed_hw_client_close_session(&self->hw);
        if (self->win_dev.handle != INVALID_HANDLE_VALUE) {
            CloseHandle(self->win_dev.handle);
            self->win_dev.handle = INVALID_HANDLE_VALUE;
        }
        amed_um_queue_free(self);
        if (self->d3d_manager != NULL) {
            IUnknown_Release(self->d3d_manager);
            self->d3d_manager = NULL;
        }
        if (self->attributes != NULL) {
            IMFAttributes_Release(self->attributes);
            self->attributes = NULL;
        }
        DeleteCriticalSection(&self->lock);
        HeapFree(GetProcessHeap(), 0u, self);
        InterlockedDecrement(&g_dll_ref_count);
    }
    return (ULONG)count;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetStreamLimits(IMFTransform *This,
                                                          DWORD *pdwInputMinimum,
                                                          DWORD *pdwInputMaximum,
                                                          DWORD *pdwOutputMinimum,
                                                          DWORD *pdwOutputMaximum)
{
    (void)This;
    if (pdwInputMinimum == NULL || pdwInputMaximum == NULL ||
        pdwOutputMinimum == NULL || pdwOutputMaximum == NULL) {
        return E_POINTER;
    }
    *pdwInputMinimum  = 1u;
    *pdwInputMaximum  = 1u;
    *pdwOutputMinimum = 1u;
    *pdwOutputMaximum = 1u;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetStreamCount(IMFTransform *This,
                                                         DWORD *pcInputStreams,
                                                         DWORD *pcOutputStreams)
{
    (void)This;
    if (pcInputStreams == NULL || pcOutputStreams == NULL) {
        return E_POINTER;
    }
    *pcInputStreams  = 1u;
    *pcOutputStreams = 1u;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetStreamIDs(IMFTransform *This,
                                                       DWORD dwInputIDArraySize,
                                                       DWORD *pdwInputIDs,
                                                       DWORD dwOutputIDArraySize,
                                                       DWORD *pdwOutputIDs)
{
    (void)This;
    (void)dwInputIDArraySize;
    (void)pdwInputIDs;
    (void)dwOutputIDArraySize;
    (void)pdwOutputIDs;
    /* Fixed 1-input / 1-output stream IDs (0 and 0): E_NOTIMPL per MF spec */
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetInputStreamInfo(IMFTransform *This,
                                                             DWORD dwInputStreamID,
                                                             MFT_INPUT_STREAM_INFO *pStreamInfo)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    if (pStreamInfo == NULL) {
        return E_POINTER;
    }
    if (dwInputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }

    EnterCriticalSection(&self->lock);
    memset(pStreamInfo, 0, sizeof(*pStreamInfo));
    pStreamInfo->hnsMaxLatency   = 0;
    pStreamInfo->dwFlags         = MFT_INPUT_STREAM_WHOLE_SAMPLES |
                                   MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
    pStreamInfo->cbMaxLookahead  = 0u;
    pStreamInfo->cbAlignment     = 0u;
    if (self->role == AMED_MFT_ROLE_ENCODER && self->core.input_type_set) {
        UINT64 sz = amed_calc_active_yuv420_bytes(self->core.input_type.default_stride,
                                                  self->core.input_type.height);
        pStreamInfo->cbSize  = (sz <= 0xFFFFFFFFULL) ? (DWORD)sz : 0u;
        pStreamInfo->dwFlags |= MFT_INPUT_STREAM_FIXED_SAMPLE_SIZE;
    } else {
        pStreamInfo->cbSize = 0u;
    }
    LeaveCriticalSection(&self->lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetOutputStreamInfo(IMFTransform *This,
                                                              DWORD dwOutputStreamID,
                                                              MFT_OUTPUT_STREAM_INFO *pStreamInfo)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    if (pStreamInfo == NULL) {
        return E_POINTER;
    }
    if (dwOutputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }

    EnterCriticalSection(&self->lock);
    memset(pStreamInfo, 0, sizeof(*pStreamInfo));
    pStreamInfo->cbAlignment = 0u;
    if (self->role == AMED_MFT_ROLE_DECODER) {
        pStreamInfo->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES |
                               MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                               MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE;
        if (self->core.output_type_set) {
            UINT64 sz = amed_calc_active_yuv420_bytes(self->core.output_type.default_stride,
                                                      self->core.output_type.height);
            pStreamInfo->cbSize = (sz <= 0xFFFFFFFFULL) ? (DWORD)sz : 0u;
        } else {
            /* Default 1080p NV12 frame size before negotiation */
            pStreamInfo->cbSize = 1920u * 1080u * 3u / 2u;
        }
    } else {
        pStreamInfo->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES |
                               MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
        pStreamInfo->cbSize  = AMED_HW_DEFAULT_BITSTREAM_BYTES;
    }
    LeaveCriticalSection(&self->lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetAttributes(IMFTransform *This,
                                                        IMFAttributes **pAttributes)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    if (pAttributes == NULL) {
        return E_POINTER;
    }
    if (self->attributes == NULL) {
        *pAttributes = NULL;
        return E_UNEXPECTED;
    }
    IMFAttributes_AddRef(self->attributes);
    *pAttributes = self->attributes;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetInputStreamAttributes(IMFTransform *This,
                                                                   DWORD dwInputStreamID,
                                                                   IMFAttributes **pAttributes)
{
    (void)This;
    if (pAttributes == NULL) {
        return E_POINTER;
    }
    *pAttributes = NULL;
    if (dwInputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetOutputStreamAttributes(IMFTransform *This,
                                                                    DWORD dwOutputStreamID,
                                                                    IMFAttributes **pAttributes)
{
    (void)This;
    if (pAttributes == NULL) {
        return E_POINTER;
    }
    *pAttributes = NULL;
    if (dwOutputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE amed_mft_DeleteInputStream(IMFTransform *This, DWORD dwStreamID)
{
    (void)This;
    (void)dwStreamID;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE amed_mft_AddInputStreams(IMFTransform *This,
                                                          DWORD cStreams,
                                                          DWORD *adwStreamIDs)
{
    (void)This;
    (void)cStreams;
    (void)adwStreamIDs;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetInputAvailableType(IMFTransform *This,
                                                                DWORD dwInputStreamID,
                                                                DWORD dwTypeIndex,
                                                                IMFMediaType **ppType)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    amed_mft_media_type_t mt;
    amed_mft_status_t st;
    HRESULT hr;

    if (ppType == NULL) {
        return E_POINTER;
    }
    *ppType = NULL;
    if (dwInputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }

    EnterCriticalSection(&self->lock);
    st = apple_mft_get_input_available_type(&self->core, (uint32_t)dwTypeIndex, &mt);
    LeaveCriticalSection(&self->lock);

    if (st != AMED_MFT_OK) {
        return (HRESULT)amed_mft_status_to_hresult(st);
    }
    hr = amed_build_mf_media_type(&mt, ppType);
    return hr;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetOutputAvailableType(IMFTransform *This,
                                                                 DWORD dwOutputStreamID,
                                                                 DWORD dwTypeIndex,
                                                                 IMFMediaType **ppType)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    amed_mft_media_type_t mt;
    amed_mft_status_t st;
    HRESULT hr;

    if (ppType == NULL) {
        return E_POINTER;
    }
    *ppType = NULL;
    if (dwOutputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }

    EnterCriticalSection(&self->lock);
    st = apple_mft_get_output_available_type(&self->core, (uint32_t)dwTypeIndex, &mt);
    LeaveCriticalSection(&self->lock);

    if (st != AMED_MFT_OK) {
        return (HRESULT)amed_mft_status_to_hresult(st);
    }
    hr = amed_build_mf_media_type(&mt, ppType);
    return hr;
}

static HRESULT STDMETHODCALLTYPE amed_mft_SetInputType(IMFTransform *This,
                                                       DWORD dwInputStreamID,
                                                       IMFMediaType *pType,
                                                       DWORD dwFlags)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    amed_mft_media_type_t parsed;
    amed_mft_status_t st;
    HRESULT hr;

    if (dwInputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }
    if ((dwFlags & ~MFT_SET_TYPE_TEST_ONLY) != 0u) {
        return E_INVALIDARG;
    }

    EnterCriticalSection(&self->lock);
    if (pType == NULL) {
        if ((dwFlags & MFT_SET_TYPE_TEST_ONLY) == 0u) {
            self->core.input_type_set = false;
            amed_hw_client_close_session(&self->hw);
        }
        LeaveCriticalSection(&self->lock);
        return S_OK;
    }

    hr = amed_parse_mf_media_type(pType,
                                  self->role == AMED_MFT_ROLE_DECODER,
                                  NULL,
                                  &parsed);
    if (FAILED(hr)) {
        LeaveCriticalSection(&self->lock);
        return hr;
    }

    if ((dwFlags & MFT_SET_TYPE_TEST_ONLY) != 0u) {
        amed_mft_ctx_t tmp = self->core;
        st = apple_mft_set_input_type(&tmp, &parsed);
    } else {
        st = apple_mft_set_input_type(&self->core, &parsed);
        if (st == AMED_MFT_OK) {
            amed_hw_client_close_session(&self->hw);
        }
    }
    LeaveCriticalSection(&self->lock);
    return (HRESULT)amed_mft_status_to_hresult(st);
}

static HRESULT STDMETHODCALLTYPE amed_mft_SetOutputType(IMFTransform *This,
                                                        DWORD dwOutputStreamID,
                                                        IMFMediaType *pType,
                                                        DWORD dwFlags)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    amed_mft_media_type_t parsed;
    amed_mft_status_t st;
    HRESULT hr;

    if (dwOutputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }
    if ((dwFlags & ~MFT_SET_TYPE_TEST_ONLY) != 0u) {
        return E_INVALIDARG;
    }

    EnterCriticalSection(&self->lock);
    if (pType == NULL) {
        if ((dwFlags & MFT_SET_TYPE_TEST_ONLY) == 0u) {
            self->core.output_type_set = false;
            amed_hw_client_close_session(&self->hw);
        }
        LeaveCriticalSection(&self->lock);
        return S_OK;
    }

    hr = amed_parse_mf_media_type(pType,
                                  self->role == AMED_MFT_ROLE_ENCODER,
                                  self->core.input_type_set ? &self->core.input_type : NULL,
                                  &parsed);
    if (FAILED(hr)) {
        LeaveCriticalSection(&self->lock);
        return hr;
    }

    if ((dwFlags & MFT_SET_TYPE_TEST_ONLY) != 0u) {
        amed_mft_ctx_t tmp = self->core;
        st = apple_mft_set_output_type(&tmp, &parsed);
    } else {
        st = apple_mft_set_output_type(&self->core, &parsed);
        if (st == AMED_MFT_OK && self->hw.connected) {
            /* Proactively negotiate session if hardware driver is active; ignore NO_HW until streaming */
            (void)amed_hw_client_ensure_session(&self->hw,
                                                self->role,
                                                &self->core.input_type,
                                                &self->core.output_type);
        }
    }
    LeaveCriticalSection(&self->lock);
    return (HRESULT)amed_mft_status_to_hresult(st);
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetInputCurrentType(IMFTransform *This,
                                                              DWORD dwInputStreamID,
                                                              IMFMediaType **ppType)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    amed_mft_media_type_t snap;
    bool is_set;

    if (ppType == NULL) {
        return E_POINTER;
    }
    *ppType = NULL;
    if (dwInputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }

    EnterCriticalSection(&self->lock);
    is_set = self->core.input_type_set;
    snap   = self->core.input_type;
    LeaveCriticalSection(&self->lock);

    if (!is_set) {
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }
    return amed_build_mf_media_type(&snap, ppType);
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetOutputCurrentType(IMFTransform *This,
                                                               DWORD dwOutputStreamID,
                                                               IMFMediaType **ppType)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    amed_mft_media_type_t snap;
    bool is_set;

    if (ppType == NULL) {
        return E_POINTER;
    }
    *ppType = NULL;
    if (dwOutputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }

    EnterCriticalSection(&self->lock);
    is_set = self->core.output_type_set;
    snap   = self->core.output_type;
    LeaveCriticalSection(&self->lock);

    if (!is_set) {
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }
    return amed_build_mf_media_type(&snap, ppType);
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetInputStatus(IMFTransform *This,
                                                         DWORD dwInputStreamID,
                                                         DWORD *pdwFlags)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    if (pdwFlags == NULL) {
        return E_POINTER;
    }
    if (dwInputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }

    EnterCriticalSection(&self->lock);
    if (!self->core.input_type_set || !self->core.output_type_set) {
        LeaveCriticalSection(&self->lock);
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }
    *pdwFlags = (!self->core.draining && self->core.q_count < AMED_MFT_QUEUE_DEPTH)
                ? MFT_INPUT_STATUS_ACCEPT_DATA : 0u;
    LeaveCriticalSection(&self->lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE amed_mft_GetOutputStatus(IMFTransform *This, DWORD *pdwFlags)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    if (pdwFlags == NULL) {
        return E_POINTER;
    }

    EnterCriticalSection(&self->lock);
    if (!self->core.input_type_set || !self->core.output_type_set) {
        LeaveCriticalSection(&self->lock);
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }
    *pdwFlags = (self->core.q_count > 0u || self->core.pending_stream_change)
                ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0u;
    LeaveCriticalSection(&self->lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE amed_mft_SetOutputBounds(IMFTransform *This,
                                                          LONGLONG hnsLowerBound,
                                                          LONGLONG hnsUpperBound)
{
    (void)This;
    (void)hnsLowerBound;
    (void)hnsUpperBound;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE amed_mft_ProcessEvent(IMFTransform *This,
                                                       DWORD dwInputStreamID,
                                                       IMFMediaEvent *pEvent)
{
    (void)This;
    (void)dwInputStreamID;
    (void)pEvent;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE amed_mft_ProcessMessage(IMFTransform *This,
                                                         MFT_MESSAGE_TYPE eMessage,
                                                         ULONG_PTR ulParam)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    amed_mft_status_t st = AMED_MFT_OK;

    EnterCriticalSection(&self->lock);
    switch (eMessage) {
    case MFT_MESSAGE_COMMAND_FLUSH:
        st = apple_mft_process_message(&self->core, AMED_MFT_MSG_COMMAND_FLUSH, 0u);
        amed_um_queue_clear(self);
        break;
    case MFT_MESSAGE_COMMAND_DRAIN:
        st = apple_mft_process_message(&self->core, AMED_MFT_MSG_COMMAND_DRAIN, 0u);
        break;
    case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
        st = apple_mft_process_message(&self->core, AMED_MFT_MSG_NOTIFY_BEGIN_STREAMING, 0u);
        if (st == AMED_MFT_OK && self->core.input_type_set && self->core.output_type_set &&
            self->hw.connected) {
            (void)amed_hw_client_ensure_session(&self->hw,
                                                self->role,
                                                &self->core.input_type,
                                                &self->core.output_type);
        }
        break;
    case MFT_MESSAGE_NOTIFY_END_STREAMING:
        st = apple_mft_process_message(&self->core, AMED_MFT_MSG_NOTIFY_END_STREAMING, 0u);
        amed_hw_client_close_session(&self->hw);
        break;
    case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
        st = apple_mft_process_message(&self->core, AMED_MFT_MSG_NOTIFY_START_OF_STREAM, 0u);
        break;
    case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
        st = apple_mft_process_message(&self->core, AMED_MFT_MSG_NOTIFY_END_OF_STREAM, 0u);
        break;
    case MFT_MESSAGE_SET_D3D_MANAGER:
        if (ulParam == 0u) {
            if (self->d3d_manager != NULL) {
                IUnknown_Release(self->d3d_manager);
                self->d3d_manager = NULL;
            }
            st = apple_mft_process_message(&self->core, AMED_MFT_MSG_SET_D3D_MANAGER, 0u);
            (void)amed_hw_client_set_d3d_manager(&self->hw, 0u);
        } else {
            GUID dxgiMgrIid;
            IUnknown *mgrUnk = NULL;
            HRESULT qiHr;
            amed_guid_to_win(&AMED_IID_IMFDXGIDeviceManager, &dxgiMgrIid);
            qiHr = IUnknown_QueryInterface((IUnknown *)ulParam, &dxgiMgrIid, (void **)&mgrUnk);
            if (FAILED(qiHr) || mgrUnk == NULL) {
                LeaveCriticalSection(&self->lock);
                return E_NOINTERFACE;
            }
            if (self->d3d_manager != NULL) {
                IUnknown_Release(self->d3d_manager);
            }
            self->d3d_manager = mgrUnk;
            st = apple_mft_process_message(&self->core, AMED_MFT_MSG_SET_D3D_MANAGER,
                                           (uintptr_t)mgrUnk);
            (void)amed_hw_client_set_d3d_manager(&self->hw, (uintptr_t)mgrUnk);
        }
        break;
    case MFT_MESSAGE_DROP_SAMPLES:
        st = apple_mft_process_message(&self->core, AMED_MFT_MSG_COMMAND_FLUSH, 0u);
        amed_um_queue_clear(self);
        break;
    default:
        st = AMED_MFT_OK;
        break;
    }
    LeaveCriticalSection(&self->lock);
    return (HRESULT)amed_mft_status_to_hresult(st);
}

static HRESULT STDMETHODCALLTYPE amed_mft_ProcessInput(IMFTransform *This,
                                                       DWORD dwInputStreamID,
                                                       IMFSample *pSample,
                                                       DWORD dwFlags)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    IMFMediaBuffer *buf = NULL;
    BYTE *data = NULL;
    DWORD maxLen = 0u;
    DWORD curLen = 0u;
    LONGLONG sampleTime = 0;
    LONGLONG sampleDur = 0;
    UINT32 cleanPt = 0u;
    UINT32 discont = 0u;
    amed_mft_sample_meta_t meta;
    amed_mft_status_t st;
    HRESULT hr;

    if (dwInputStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }
    if (pSample == NULL || dwFlags != 0u) {
        return E_INVALIDARG;
    }

    hr = IMFSample_ConvertToContiguousBuffer(pSample, &buf);
    if (FAILED(hr) || buf == NULL) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    hr = IMFMediaBuffer_Lock(buf, &data, &maxLen, &curLen);
    if (FAILED(hr) || data == NULL || curLen == 0u) {
        if (SUCCEEDED(hr)) {
            IMFMediaBuffer_Unlock(buf);
        }
        IMFMediaBuffer_Release(buf);
        return FAILED(hr) ? hr : E_INVALIDARG;
    }

    memset(&meta, 0, sizeof(meta));
    if (SUCCEEDED(IMFSample_GetSampleTime(pSample, &sampleTime)) && sampleTime >= 0) {
        meta.pts_100ns = (uint64_t)sampleTime;
        meta.has_pts   = true;
    }
    if (SUCCEEDED(IMFSample_GetSampleDuration(pSample, &sampleDur)) && sampleDur >= 0) {
        meta.duration_100ns = (uint64_t)sampleDur;
    }
    if (SUCCEEDED(IMFSample_GetUINT32(pSample, &MFSampleExtension_CleanPoint, &cleanPt))) {
        meta.clean_point = (cleanPt != 0u);
    }
    if (SUCCEEDED(IMFSample_GetUINT32(pSample, &MFSampleExtension_Discontinuity, &discont))) {
        meta.discontinuity = (discont != 0u);
    }

    EnterCriticalSection(&self->lock);
    if (!self->core.input_type_set || !self->core.output_type_set) {
        st = AMED_MFT_BAD_STATE;
    } else if (self->core.draining || self->core.q_count >= AMED_MFT_QUEUE_DEPTH) {
        st = AMED_MFT_NOT_ACCEPTING;
    } else if (curLen <= AMED_MFT_SAMPLE_MAX_BYTES) {
        uint32_t slotIdx = self->core.q_head;
        self->um_queue[slotIdx].valid = false;
        self->um_queue[slotIdx].len   = 0u;
        st = apple_mft_process_input(&self->core, (const uint8_t *)data, (uint32_t)curLen, &meta);
    } else {
        /* Large real-world MF frame (>4 KiB): stage full buffer in heap ring,
         * normalize AVCC->Annex-B if needed, and feed header prefix into core FSM. */
        uint32_t slotIdx = self->core.q_head;
        amed_um_sample_slot_t *uslot = &self->um_queue[slotIdx];
        uslot->valid = false;
        uslot->len   = 0u;
        if (!amed_um_slot_reserve(uslot, (uint32_t)curLen)) {
            st = AMED_MFT_HW_ERROR;
            hr = E_OUTOFMEMORY;
        } else {
            uint32_t stagedLen = 0u;
            bool need_annexb = (self->role == AMED_MFT_ROLE_DECODER &&
                                (self->core.input_type.codec == APPLE_MEDIA_CODEC_H264 ||
                                 self->core.input_type.codec == APPLE_MEDIA_CODEC_HEVC));
            if (need_annexb) {
                st = apple_mft_normalize_annexb((const uint8_t *)data,
                                                (uint32_t)curLen,
                                                self->core.input_type.avcc_length_prefixed,
                                                uslot->data,
                                                uslot->cap,
                                                &stagedLen);
            } else {
                memcpy(uslot->data, data, (size_t)curLen);
                stagedLen = (uint32_t)curLen;
                st = AMED_MFT_OK;
            }
            if (st == AMED_MFT_OK) {
                bool saved_avcc = self->core.input_type.avcc_length_prefixed;
                uint32_t prefix = (stagedLen > AMED_MFT_SAMPLE_MAX_BYTES)
                                  ? AMED_MFT_SAMPLE_MAX_BYTES : stagedLen;
                self->core.input_type.avcc_length_prefixed = false;
                st = apple_mft_process_input(&self->core, uslot->data, prefix, &meta);
                self->core.input_type.avcc_length_prefixed = saved_avcc;
                if (st == AMED_MFT_OK) {
                    uslot->valid = true;
                    uslot->len   = stagedLen;
                }
            }
        }
    }
    LeaveCriticalSection(&self->lock);

    IMFMediaBuffer_Unlock(buf);
    IMFMediaBuffer_Release(buf);

    if (hr == E_OUTOFMEMORY) {
        return E_OUTOFMEMORY;
    }
    return (HRESULT)amed_mft_status_to_hresult(st);
}

static HRESULT STDMETHODCALLTYPE amed_mft_ProcessOutput(IMFTransform *This,
                                                        DWORD dwFlags,
                                                        DWORD cOutputBufferCount,
                                                        MFT_OUTPUT_DATA_BUFFER *pOutputSamples,
                                                        DWORD *pdwStatus)
{
    amed_com_mft_t *self = (amed_com_mft_t *)This;
    IMFMediaBuffer *outBuf = NULL;
    BYTE *outPtr = NULL;
    DWORD outMax = 0u;
    DWORD outCur = 0u;
    amed_mft_sample_meta_t outMeta;
    amed_mft_status_t st;
    HRESULT hr;

    if (pOutputSamples == NULL || pdwStatus == NULL) {
        return E_POINTER;
    }
    if (dwFlags != 0u || cOutputBufferCount < 1u) {
        return E_INVALIDARG;
    }
    if (pOutputSamples[0].dwStreamID != 0u) {
        return MF_E_INVALIDSTREAMNUMBER;
    }

    *pdwStatus                = 0u;
    pOutputSamples[0].dwStatus = 0u;
    pOutputSamples[0].pEvents  = NULL;

    EnterCriticalSection(&self->lock);
    if (!self->core.input_type_set || !self->core.output_type_set) {
        LeaveCriticalSection(&self->lock);
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }
    if (self->core.pending_stream_change) {
        pOutputSamples[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
        LeaveCriticalSection(&self->lock);
        return MF_E_TRANSFORM_STREAM_CHANGE;
    }
    if (self->core.q_count == 0u) {
        if (self->core.draining) {
            self->core.draining = false;
        }
        LeaveCriticalSection(&self->lock);
        return MF_E_TRANSFORM_NEED_MORE_INPUT;
    }

    if (pOutputSamples[0].pSample == NULL) {
        LeaveCriticalSection(&self->lock);
        return E_INVALIDARG;
    }

    hr = IMFSample_ConvertToContiguousBuffer(pOutputSamples[0].pSample, &outBuf);
    if (FAILED(hr) || outBuf == NULL) {
        LeaveCriticalSection(&self->lock);
        return FAILED(hr) ? hr : E_FAIL;
    }
    hr = IMFMediaBuffer_Lock(outBuf, &outPtr, &outMax, &outCur);
    if (FAILED(hr) || outPtr == NULL) {
        IMFMediaBuffer_Release(outBuf);
        LeaveCriticalSection(&self->lock);
        return FAILED(hr) ? hr : E_FAIL;
    }

    memset(&outMeta, 0, sizeof(outMeta));
    st = apple_mft_process_output(&self->core, (uint8_t *)outPtr, (uint32_t)outMax, &outMeta);
    LeaveCriticalSection(&self->lock);

    IMFMediaBuffer_Unlock(outBuf);
    if (st == AMED_MFT_OK) {
        (void)IMFMediaBuffer_SetCurrentLength(outBuf, (DWORD)outMeta.payload_len);
        if (outMeta.has_pts) {
            (void)IMFSample_SetSampleTime(pOutputSamples[0].pSample, (LONGLONG)outMeta.pts_100ns);
        }
        if (outMeta.duration_100ns > 0ULL) {
            (void)IMFSample_SetSampleDuration(pOutputSamples[0].pSample, (LONGLONG)outMeta.duration_100ns);
        }
        (void)IMFSample_SetUINT32(pOutputSamples[0].pSample, &MFSampleExtension_CleanPoint,
                                  outMeta.clean_point ? TRUE : FALSE);
        (void)IMFSample_SetUINT32(pOutputSamples[0].pSample, &MFSampleExtension_Discontinuity,
                                  outMeta.discontinuity ? TRUE : FALSE);
    }
    IMFMediaBuffer_Release(outBuf);
    return (HRESULT)amed_mft_status_to_hresult(st);
}

static IMFTransformVtbl g_amed_mft_vtbl = {
    amed_mft_QueryInterface,
    amed_mft_AddRef,
    amed_mft_Release,
    amed_mft_GetStreamLimits,
    amed_mft_GetStreamCount,
    amed_mft_GetStreamIDs,
    amed_mft_GetInputStreamInfo,
    amed_mft_GetOutputStreamInfo,
    amed_mft_GetAttributes,
    amed_mft_GetInputStreamAttributes,
    amed_mft_GetOutputStreamAttributes,
    amed_mft_DeleteInputStream,
    amed_mft_AddInputStreams,
    amed_mft_GetInputAvailableType,
    amed_mft_GetOutputAvailableType,
    amed_mft_SetInputType,
    amed_mft_SetOutputType,
    amed_mft_GetInputCurrentType,
    amed_mft_GetOutputCurrentType,
    amed_mft_GetInputStatus,
    amed_mft_GetOutputStatus,
    amed_mft_SetOutputBounds,
    amed_mft_ProcessEvent,
    amed_mft_ProcessMessage,
    amed_mft_ProcessInput,
    amed_mft_ProcessOutput
};

static HRESULT amed_create_mft_attributes(amed_mft_role_t role, IMFAttributes **ppAttrs)
{
    IMFAttributes *attrs = NULL;
    GUID catGuid;
    const WCHAR *hwUrl;
    const WCHAR *friendly;
    HRESULT hr;

    hr = MFCreateAttributes(&attrs, 8u);
    if (FAILED(hr)) {
        return hr;
    }

    if (role == AMED_MFT_ROLE_DECODER) {
        amed_guid_to_win(&AMED_MFT_CATEGORY_VIDEO_DECODER, &catGuid);
        hwUrl    = L"AppleSilicon_AVD_VideoDecoder";
        friendly = L"Apple Silicon Hardware Video Decoder MFT";
    } else {
        amed_guid_to_win(&AMED_MFT_CATEGORY_VIDEO_ENCODER, &catGuid);
        hwUrl    = L"AppleSilicon_AVE2_VideoEncoder";
        friendly = L"Apple Silicon Hardware Video Encoder MFT";
    }

    (void)IMFAttributes_SetUINT32(attrs, &MF_TRANSFORM_ASYNC, FALSE);
    (void)IMFAttributes_SetUINT32(attrs, &MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, TRUE);
    (void)IMFAttributes_SetUINT32(attrs, &MF_SA_D3D11_AWARE, TRUE);
    (void)IMFAttributes_SetUINT32(attrs, &MF_TRANSFORM_FLAGS_Attribute, MFT_ENUM_FLAG_SYNCMFT);
    (void)IMFAttributes_SetGUID(attrs, &MF_TRANSFORM_CATEGORY_Attribute, &catGuid);
    (void)IMFAttributes_SetString(attrs, &MFT_ENUM_HARDWARE_URL_Attribute, hwUrl);
    (void)IMFAttributes_SetString(attrs, &MFT_FRIENDLY_NAME_Attribute, friendly);

    *ppAttrs = attrs;
    return S_OK;
}

static HRESULT amed_com_mft_create(amed_mft_role_t role, REFIID riid, void **ppv)
{
    amed_com_mft_t *self;
    amed_mft_backend_ops_t ops;
    const apple_media_soc_profile_t *soc;
    HRESULT hr;

    if (ppv == NULL) {
        return E_POINTER;
    }
    *ppv = NULL;

    self = (amed_com_mft_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*self));
    if (self == NULL) {
        return E_OUTOFMEMORY;
    }

    self->iface.lpVtbl   = &g_amed_mft_vtbl;
    self->ref_count      = 1;
    self->role           = role;
    self->win_dev.handle = INVALID_HANDLE_VALUE;
    InitializeCriticalSection(&self->lock);
    InterlockedIncrement(&g_dll_ref_count);

    hr = amed_create_mft_attributes(role, &self->attributes);
    if (FAILED(hr)) {
        IMFTransform_Release(&self->iface);
        return hr;
    }

    /* Open live `\\.\AppleMedia` device and require verified operational HW for the
     * requested role (AVD bit 0 for decoder, AVE bit 1 for encoder). Fail closed with
     * CLASS_E_CLASSNOTAVAILABLE whenever HW is absent or uninitialized so browsers
     * (Edge/Chromium/VK Video) fall back cleanly to Windows software decoders instead
     * of selecting a non-functional MFT and stalling on black frames. */
    self->win_dev.handle = amed_win32_open_device();
    if (self->win_dev.handle == INVALID_HANDLE_VALUE) {
        IMFTransform_Release(&self->iface);
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    amed_hw_client_init(&self->hw, amed_win32_ioctl_transport, &self->win_dev);
    if (amed_hw_client_query_caps(&self->hw) != APPLE_MEDIA_OK || !self->hw.caps_valid) {
        IMFTransform_Release(&self->iface);
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    {
        uint32_t req_ready_bit = (role == AMED_MFT_ROLE_DECODER) ? 1u : 2u;
        if ((self->hw.caps.hw_ready_mask & req_ready_bit) == 0u) {
            IMFTransform_Release(&self->iface);
            return CLASS_E_CLASSNOTAVAILABLE;
        }
    }

    soc = (self->hw.soc != NULL) ? self->hw.soc : apple_media_soc_find_by_id(APPLE_MEDIA_SOC_T8112);
    memset(&ops, 0, sizeof(ops));
    ops.ctx        = self;
    ops.hw_process = amed_com_hw_process_cb;

    if (apple_mft_init(&self->core, soc, role, &ops, false) != AMED_MFT_OK) {
        IMFTransform_Release(&self->iface);
        return E_FAIL;
    }

    hr = IMFTransform_QueryInterface(&self->iface, riid, ppv);
    IMFTransform_Release(&self->iface);
    return hr;
}

/* ==========================================================================
 * COM `IClassFactory` (Decoder & Encoder Singleton Factories)
 * ========================================================================== */

typedef struct amed_class_factory {
    IClassFactory   iface;
    amed_mft_role_t role;
} amed_class_factory_t;

static HRESULT STDMETHODCALLTYPE amed_cf_QueryInterface(IClassFactory *This,
                                                        REFIID riid,
                                                        void **ppvObject)
{
    if (ppvObject == NULL) {
        return E_POINTER;
    }
    *ppvObject = NULL;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IClassFactory)) {
        *ppvObject = This;
        IClassFactory_AddRef(This);
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE amed_cf_AddRef(IClassFactory *This)
{
    (void)This;
    return (ULONG)InterlockedIncrement(&g_dll_ref_count);
}

static ULONG STDMETHODCALLTYPE amed_cf_Release(IClassFactory *This)
{
    (void)This;
    return (ULONG)InterlockedDecrement(&g_dll_ref_count);
}

static HRESULT STDMETHODCALLTYPE amed_cf_CreateInstance(IClassFactory *This,
                                                        IUnknown *pUnkOuter,
                                                        REFIID riid,
                                                        void **ppvObject)
{
    amed_class_factory_t *cf = (amed_class_factory_t *)This;
    if (ppvObject == NULL) {
        return E_POINTER;
    }
    *ppvObject = NULL;
    if (pUnkOuter != NULL) {
        return CLASS_E_NOAGGREGATION;
    }
    return amed_com_mft_create(cf->role, riid, ppvObject);
}

static HRESULT STDMETHODCALLTYPE amed_cf_LockServer(IClassFactory *This, BOOL fLock)
{
    (void)This;
    if (fLock) {
        InterlockedIncrement(&g_dll_ref_count);
    } else {
        InterlockedDecrement(&g_dll_ref_count);
    }
    return S_OK;
}

static IClassFactoryVtbl g_amed_cf_vtbl = {
    amed_cf_QueryInterface,
    amed_cf_AddRef,
    amed_cf_Release,
    amed_cf_CreateInstance,
    amed_cf_LockServer
};

static amed_class_factory_t g_decoder_factory = { { &g_amed_cf_vtbl }, AMED_MFT_ROLE_DECODER };
static amed_class_factory_t g_encoder_factory = { { &g_amed_cf_vtbl }, AMED_MFT_ROLE_ENCODER };

/* ==========================================================================
 * COM Registry & Media Foundation `MFTRegister` / `MFTUnregister` Helpers
 * ========================================================================== */

static HRESULT amed_reg_set_sz(HKEY hKey, const WCHAR *valueName, const WCHAR *str)
{
    size_t len = wcslen(str);
    LONG rc = RegSetValueExW(hKey,
                             valueName,
                             0u,
                             REG_SZ,
                             (const BYTE *)str,
                             (DWORD)((len + 1u) * sizeof(WCHAR)));
    return (rc == ERROR_SUCCESS) ? S_OK : HRESULT_FROM_WIN32((DWORD)rc);
}

static HRESULT amed_register_com_clsid(const WCHAR *clsidSubkey,
                                       const WCHAR *friendlyName,
                                       const WCHAR *modulePath)
{
    HKEY hClsid = NULL;
    HKEY hInproc = NULL;
    LONG rc;
    HRESULT hr;

    rc = RegCreateKeyExW(HKEY_CLASSES_ROOT, clsidSubkey, 0u, NULL,
                         REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hClsid, NULL);
    if (rc != ERROR_SUCCESS) {
        return HRESULT_FROM_WIN32((DWORD)rc);
    }
    hr = amed_reg_set_sz(hClsid, NULL, friendlyName);
    if (SUCCEEDED(hr)) {
        rc = RegCreateKeyExW(hClsid, L"InprocServer32", 0u, NULL,
                             REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hInproc, NULL);
        if (rc != ERROR_SUCCESS) {
            hr = HRESULT_FROM_WIN32((DWORD)rc);
        } else {
            hr = amed_reg_set_sz(hInproc, NULL, modulePath);
            if (SUCCEEDED(hr)) {
                hr = amed_reg_set_sz(hInproc, L"ThreadingModel", L"Both");
            }
            RegCloseKey(hInproc);
        }
    }
    RegCloseKey(hClsid);
    return hr;
}

static HRESULT amed_register_mft_role(amed_mft_role_t role,
                                      const WCHAR *clsidSubkey,
                                      const WCHAR *modulePath)
{
    const amed_mft_reg_descriptor_t *desc = amed_mft_get_reg_descriptor(role);
    GUID clsid, category, majorVideo;
    MFT_REGISTER_TYPE_INFO inTypes[8];
    MFT_REGISTER_TYPE_INFO outTypes[4];
    IMFAttributes *attrs = NULL;
    WCHAR decName[] = L"Apple Silicon Hardware Video Decoder MFT";
    WCHAR encName[] = L"Apple Silicon Hardware Video Encoder MFT";
    WCHAR *namePtr = (role == AMED_MFT_ROLE_DECODER) ? decName : encName;
    const WCHAR *hwUrl = (role == AMED_MFT_ROLE_DECODER)
                         ? L"AppleSilicon_AVD_VideoDecoder"
                         : L"AppleSilicon_AVE2_VideoEncoder";
    HRESULT hr;

    if (desc == NULL || desc->input_type_count > 8u || desc->output_type_count > 4u) {
        return E_UNEXPECTED;
    }

    hr = amed_register_com_clsid(clsidSubkey, namePtr, modulePath);
    if (FAILED(hr)) {
        return hr;
    }

    amed_guid_to_win(&desc->clsid, &clsid);
    amed_guid_to_win(&desc->category, &category);
    amed_guid_to_win(&AMED_MF_MEDIATYPE_VIDEO, &majorVideo);

    for (uint32_t i = 0u; i < desc->input_type_count; ++i) {
        inTypes[i].guidMajorType = majorVideo;
        amed_guid_to_win(&desc->input_subtypes[i], &inTypes[i].guidSubtype);
    }
    for (uint32_t i = 0u; i < desc->output_type_count; ++i) {
        outTypes[i].guidMajorType = majorVideo;
        amed_guid_to_win(&desc->output_subtypes[i], &outTypes[i].guidSubtype);
    }

    hr = MFCreateAttributes(&attrs, 3u);
    if (SUCCEEDED(hr)) {
        (void)IMFAttributes_SetString(attrs, &MFT_ENUM_HARDWARE_URL_Attribute, hwUrl);
        (void)IMFAttributes_SetUINT32(attrs, &MF_SA_D3D11_AWARE, desc->d3d11_aware ? TRUE : FALSE);
        hr = MFTRegister(clsid,
                         category,
                         namePtr,
                         (UINT32)desc->enum_flags,
                         (UINT32)desc->input_type_count,
                         inTypes,
                         (UINT32)desc->output_type_count,
                         outTypes,
                         attrs);
        IMFAttributes_Release(attrs);
    }
    return hr;
}

/* ==========================================================================
 * Exported Standard COM DLL Entrypoints
 * ========================================================================== */

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpReserved)
{
    (void)lpReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_dll_module = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow(void)
{
    return (g_dll_ref_count == 0) ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(_In_ REFCLSID rclsid, _In_ REFIID riid, _Outptr_ LPVOID *ppv)
{
    GUID decClsid, encClsid;
    if (ppv == NULL) {
        return E_POINTER;
    }
    *ppv = NULL;

    amed_guid_to_win(&AMED_CLSID_VIDEO_DECODER_MFT, &decClsid);
    amed_guid_to_win(&AMED_CLSID_VIDEO_ENCODER_MFT, &encClsid);

    if (IsEqualCLSID(rclsid, &decClsid)) {
        return IClassFactory_QueryInterface(&g_decoder_factory.iface, riid, ppv);
    }
    if (IsEqualCLSID(rclsid, &encClsid)) {
        return IClassFactory_QueryInterface(&g_encoder_factory.iface, riid, ppv);
    }
    return CLASS_E_CLASSNOTAVAILABLE;
}

STDAPI DllUnregisterServer(void);

STDAPI DllRegisterServer(void)
{
    WCHAR modulePath[MAX_PATH];
    DWORD len;
    HRESULT hr;

    len = GetModuleFileNameW(g_dll_module, modulePath, MAX_PATH);
    if (len == 0u || len >= MAX_PATH) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    modulePath[MAX_PATH - 1u] = L'\0';

    hr = amed_register_mft_role(AMED_MFT_ROLE_DECODER,
                                L"CLSID\\{A4E1D211-6B47-4E91-9C2F-8112414D4544}",
                                modulePath);
    if (FAILED(hr)) {
        return hr;
    }
    hr = amed_register_mft_role(AMED_MFT_ROLE_ENCODER,
                                L"CLSID\\{A4E1D212-6B47-4E91-9C2F-8112414D4544}",
                                modulePath);
    if (FAILED(hr)) {
        (void)DllUnregisterServer();
        return hr;
    }
    return S_OK;
}

STDAPI DllUnregisterServer(void)
{
    GUID decClsid, encClsid;
    HRESULT hr1, hr2;

    amed_guid_to_win(&AMED_CLSID_VIDEO_DECODER_MFT, &decClsid);
    amed_guid_to_win(&AMED_CLSID_VIDEO_ENCODER_MFT, &encClsid);

    hr1 = MFTUnregister(decClsid);
    hr2 = MFTUnregister(encClsid);

    (void)RegDeleteTreeW(HKEY_CLASSES_ROOT, L"CLSID\\{A4E1D211-6B47-4E91-9C2F-8112414D4544}");
    (void)RegDeleteTreeW(HKEY_CLASSES_ROOT, L"CLSID\\{A4E1D212-6B47-4E91-9C2F-8112414D4544}");

    if (FAILED(hr1) && hr1 != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
        return hr1;
    }
    if (FAILED(hr2) && hr2 != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
        return hr2;
    }
    return S_OK;
}

#endif /* _WIN32 */

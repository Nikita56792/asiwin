/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_media_mft_core.c - Portable C11 Windows Media Foundation Transform Core
 *
 * Zero libc dependencies, zero FPU operations, strict buffer bounds checking.
 */

#include "apple_media_mft_core.h"

static void mft_memzero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static void mft_memcpy(void *dst, const void *src, size_t len)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < len; ++i) {
        d[i] = s[i];
    }
}

static bool mft_codec_supported(const amed_mft_ctx_t *mft,
                                apple_media_codec_t codec,
                                apple_media_direction_t dir)
{
    if (apple_media_soc_supports_codec(mft->soc, codec, dir)) {
        return true;
    }
    /* Allow software fallback for AV1 decode on M1/M2 when caller opted in */
    if (mft->allow_sw_fallback && mft->ops.sw_fallback != NULL &&
        dir == APPLE_MEDIA_DIR_DECODE && codec == APPLE_MEDIA_CODEC_AV1) {
        return true;
    }
    return false;
}

amed_mft_status_t apple_mft_init(amed_mft_ctx_t *mft,
                                 const apple_media_soc_profile_t *soc,
                                 amed_mft_role_t role,
                                 const amed_mft_backend_ops_t *ops,
                                 bool allow_sw_fallback)
{
    if (mft == NULL || soc == NULL) {
        return AMED_MFT_BAD_PARAM;
    }
    if (role != AMED_MFT_ROLE_DECODER && role != AMED_MFT_ROLE_ENCODER) {
        return AMED_MFT_BAD_PARAM;
    }
    mft_memzero(mft, sizeof(*mft));
    mft->soc               = soc;
    mft->role              = role;
    mft->allow_sw_fallback = allow_sw_fallback;
    if (ops != NULL) {
        mft->ops = *ops;
    }
    return AMED_MFT_OK;
}

amed_mft_status_t apple_mft_get_input_available_type(const amed_mft_ctx_t *mft,
                                                     uint32_t type_index,
                                                     amed_mft_media_type_t *out_type)
{
    if (mft == NULL || out_type == NULL) {
        return AMED_MFT_BAD_PARAM;
    }
    mft_memzero(out_type, sizeof(*out_type));
    out_type->fps_num = 60u;
    out_type->fps_den = 1u;

    if (mft->role == AMED_MFT_ROLE_DECODER) {
        static const apple_media_codec_t dec_codecs[] = {
            APPLE_MEDIA_CODEC_H264,
            APPLE_MEDIA_CODEC_HEVC,
            APPLE_MEDIA_CODEC_VP9,
            APPLE_MEDIA_CODEC_AV1
        };
        uint32_t found = 0u;
        for (size_t i = 0u; i < (sizeof(dec_codecs) / sizeof(dec_codecs[0])); ++i) {
            if (!mft_codec_supported(mft, dec_codecs[i], APPLE_MEDIA_DIR_DECODE)) {
                continue;
            }
            if (found == type_index) {
                out_type->codec  = dec_codecs[i];
                out_type->pixfmt = APPLE_MEDIA_PIXFMT_NONE;
                out_type->width  = 1920u;
                out_type->height = 1080u;
                return AMED_MFT_OK;
            }
            found++;
        }
        return AMED_MFT_NO_MORE_TYPES;
    }

    /* Encoder accepts NV12 (index 0) and P010 (index 1, for 10-bit HEVC) */
    if (type_index == 0u) {
        out_type->codec  = APPLE_MEDIA_CODEC_NONE;
        out_type->pixfmt = APPLE_MEDIA_PIXFMT_NV12;
        out_type->width  = 1920u;
        out_type->height = 1080u;
        (void)apple_ave_calc_surface_layout(1920u, 1080u, APPLE_MEDIA_PIXFMT_NV12,
                                            &out_type->default_stride,
                                            &out_type->uv_offset,
                                            &out_type->min_sample_size);
        return AMED_MFT_OK;
    }
    if (type_index == 1u &&
        (mft->soc->cap_flags & APPLE_MEDIA_CAP_AVE_HEVC10_ENC) != 0ULL) {
        out_type->codec    = APPLE_MEDIA_CODEC_NONE;
        out_type->pixfmt   = APPLE_MEDIA_PIXFMT_P010;
        out_type->is_10bit = true;
        out_type->width    = 1920u;
        out_type->height   = 1080u;
        (void)apple_ave_calc_surface_layout(1920u, 1080u, APPLE_MEDIA_PIXFMT_P010,
                                            &out_type->default_stride,
                                            &out_type->uv_offset,
                                            &out_type->min_sample_size);
        return AMED_MFT_OK;
    }
    return AMED_MFT_NO_MORE_TYPES;
}

amed_mft_status_t apple_mft_get_output_available_type(const amed_mft_ctx_t *mft,
                                                      uint32_t type_index,
                                                      amed_mft_media_type_t *out_type)
{
    if (mft == NULL || out_type == NULL) {
        return AMED_MFT_BAD_PARAM;
    }
    mft_memzero(out_type, sizeof(*out_type));

    if (mft->role == AMED_MFT_ROLE_DECODER) {
        uint32_t w = mft->input_type_set ? mft->input_type.width : 1920u;
        uint32_t h = mft->input_type_set ? mft->input_type.height : 1080u;
        bool prefer_p010 = mft->input_type_set && mft->input_type.is_10bit;
        apple_media_pixfmt_t fmt;

        if (type_index == 0u) {
            fmt = prefer_p010 ? APPLE_MEDIA_PIXFMT_P010 : APPLE_MEDIA_PIXFMT_NV12;
        } else if (type_index == 1u) {
            fmt = prefer_p010 ? APPLE_MEDIA_PIXFMT_NV12 : APPLE_MEDIA_PIXFMT_P010;
        } else {
            return AMED_MFT_NO_MORE_TYPES;
        }

        out_type->codec    = APPLE_MEDIA_CODEC_NONE;
        out_type->pixfmt   = fmt;
        out_type->is_10bit = (fmt == APPLE_MEDIA_PIXFMT_P010);
        out_type->width    = w;
        out_type->height   = h;
        out_type->fps_num  = mft->input_type_set ? mft->input_type.fps_num : 60u;
        out_type->fps_den  = mft->input_type_set ? mft->input_type.fps_den : 1u;
        (void)apple_ave_calc_surface_layout(w, h, fmt,
                                            &out_type->default_stride,
                                            &out_type->uv_offset,
                                            &out_type->min_sample_size);
        return AMED_MFT_OK;
    }

    /* Encoder outputs H.264 (index 0) or HEVC (index 1) */
    {
        static const apple_media_codec_t enc_codecs[] = {
            APPLE_MEDIA_CODEC_H264,
            APPLE_MEDIA_CODEC_HEVC
        };
        uint32_t found = 0u;
        for (size_t i = 0u; i < (sizeof(enc_codecs) / sizeof(enc_codecs[0])); ++i) {
            if (!mft_codec_supported(mft, enc_codecs[i], APPLE_MEDIA_DIR_ENCODE)) {
                continue;
            }
            if (found == type_index) {
                out_type->codec       = enc_codecs[i];
                out_type->pixfmt      = APPLE_MEDIA_PIXFMT_NONE;
                out_type->width       = mft->input_type_set ? mft->input_type.width : 1920u;
                out_type->height      = mft->input_type_set ? mft->input_type.height : 1080u;
                out_type->fps_num     = mft->input_type_set ? mft->input_type.fps_num : 30u;
                out_type->fps_den     = mft->input_type_set ? mft->input_type.fps_den : 1u;
                out_type->bitrate_bps = 8000000u;
                return AMED_MFT_OK;
            }
            found++;
        }
    }
    return AMED_MFT_NO_MORE_TYPES;
}

amed_mft_status_t apple_mft_set_input_type(amed_mft_ctx_t *mft,
                                           const amed_mft_media_type_t *type)
{
    amed_mft_media_type_t norm;
    if (mft == NULL || type == NULL) {
        return AMED_MFT_BAD_PARAM;
    }
    if (type->width < 64u || type->height < 64u ||
        (type->width & 1u) != 0u || (type->height & 1u) != 0u) {
        return AMED_MFT_INVALID_TYPE;
    }
    if (type->fps_num == 0u || type->fps_den == 0u) {
        return AMED_MFT_INVALID_TYPE;
    }

    norm = *type;
    if (mft->role == AMED_MFT_ROLE_DECODER) {
        if (type->width > mft->soc->max_decode_width ||
            type->height > mft->soc->max_decode_height) {
            return AMED_MFT_INVALID_TYPE;
        }
        if (!mft_codec_supported(mft, type->codec, APPLE_MEDIA_DIR_DECODE)) {
            return AMED_MFT_INVALID_TYPE;
        }
        norm.pixfmt = APPLE_MEDIA_PIXFMT_NONE;
    } else {
        uint32_t stride = 0u, uv_off = 0u;
        uint64_t total = 0ULL;
        if (type->width > mft->soc->max_encode_width ||
            type->height > mft->soc->max_encode_height) {
            return AMED_MFT_INVALID_TYPE;
        }
        if (type->pixfmt != APPLE_MEDIA_PIXFMT_NV12 &&
            type->pixfmt != APPLE_MEDIA_PIXFMT_P010) {
            return AMED_MFT_INVALID_TYPE;
        }
        if (apple_ave_calc_surface_layout(type->width, type->height, type->pixfmt,
                                          &stride, &uv_off, &total) != APPLE_MEDIA_OK) {
            return AMED_MFT_INVALID_TYPE;
        }
        if (type->default_stride != 0u &&
            ((type->default_stride & (APPLE_MEDIA_STRIDE_ALIGN - 1u)) != 0u ||
             type->default_stride < stride)) {
            return AMED_MFT_INVALID_TYPE;
        }
        norm.default_stride  = (type->default_stride != 0u) ? type->default_stride : stride;
        norm.uv_offset       = norm.default_stride * norm.height;
        norm.min_sample_size = total;
        norm.is_10bit        = (type->pixfmt == APPLE_MEDIA_PIXFMT_P010);
    }

    mft->input_type     = norm;
    mft->input_type_set = true;
    mft_memzero(&mft->cached_av1_seq_hdr, sizeof(mft->cached_av1_seq_hdr));
    return AMED_MFT_OK;
}

amed_mft_status_t apple_mft_set_output_type(amed_mft_ctx_t *mft,
                                            const amed_mft_media_type_t *type)
{
    amed_mft_media_type_t norm;
    if (mft == NULL || type == NULL) {
        return AMED_MFT_BAD_PARAM;
    }
    if (!mft->input_type_set) {
        return AMED_MFT_BAD_STATE;
    }
    if (type->width != mft->input_type.width || type->height != mft->input_type.height) {
        return AMED_MFT_INVALID_TYPE;
    }

    norm = *type;
    if (mft->role == AMED_MFT_ROLE_DECODER) {
        uint32_t stride = 0u, uv_off = 0u;
        uint64_t total = 0ULL;
        if (type->pixfmt != APPLE_MEDIA_PIXFMT_NV12 &&
            type->pixfmt != APPLE_MEDIA_PIXFMT_P010) {
            return AMED_MFT_INVALID_TYPE;
        }
        if (mft->input_type.is_10bit && type->pixfmt != APPLE_MEDIA_PIXFMT_P010) {
            return AMED_MFT_INVALID_TYPE; /* 10-bit streams require P010 output */
        }
        if (apple_ave_calc_surface_layout(type->width, type->height, type->pixfmt,
                                          &stride, &uv_off, &total) != APPLE_MEDIA_OK) {
            return AMED_MFT_INVALID_TYPE;
        }
        norm.default_stride  = (type->default_stride >= stride &&
                                (type->default_stride & (APPLE_MEDIA_STRIDE_ALIGN - 1u)) == 0u)
                               ? type->default_stride : stride;
        norm.uv_offset       = norm.default_stride * norm.height;
        {
            uint64_t stride_total = (uint64_t)norm.uv_offset +
                                    ((uint64_t)norm.default_stride * (uint64_t)((norm.height + 1u) / 2u));
            norm.min_sample_size = (stride_total > total) ? stride_total : total;
        }
        norm.is_10bit        = (type->pixfmt == APPLE_MEDIA_PIXFMT_P010);
    } else {
        if (!mft_codec_supported(mft, type->codec, APPLE_MEDIA_DIR_ENCODE)) {
            return AMED_MFT_INVALID_TYPE;
        }
        if (type->codec == APPLE_MEDIA_CODEC_H264 &&
            mft->input_type.pixfmt == APPLE_MEDIA_PIXFMT_P010) {
            return AMED_MFT_INVALID_TYPE; /* H.264 HW encode requires 8-bit NV12 */
        }
        if (norm.bitrate_bps == 0u) {
            norm.bitrate_bps = 8000000u;
        }
    }

    mft->output_type           = norm;
    mft->output_type_set       = true;
    mft->pending_stream_change = false;
    return AMED_MFT_OK;
}

amed_mft_status_t apple_mft_process_message(amed_mft_ctx_t *mft,
                                            amed_mft_message_t msg,
                                            uintptr_t param)
{
    if (mft == NULL) {
        return AMED_MFT_BAD_PARAM;
    }

    switch (msg) {
    case AMED_MFT_MSG_NOTIFY_BEGIN_STREAMING:
        mft->streaming = true;
        return AMED_MFT_OK;
    case AMED_MFT_MSG_NOTIFY_END_STREAMING:
        mft->streaming = false;
        return AMED_MFT_OK;
    case AMED_MFT_MSG_NOTIFY_START_OF_STREAM:
        mft->end_of_stream = false;
        mft->draining      = false;
        return AMED_MFT_OK;
    case AMED_MFT_MSG_NOTIFY_END_OF_STREAM:
        mft->end_of_stream = true;
        return AMED_MFT_OK;
    case AMED_MFT_MSG_COMMAND_FLUSH:
        for (uint32_t i = 0u; i < AMED_MFT_QUEUE_DEPTH; ++i) {
            mft->queue[i].occupied = false;
        }
        mft->q_head                = 0u;
        mft->q_tail                = 0u;
        mft->q_count               = 0u;
        mft->draining              = false;
        mft->pending_discontinuity = true;
        mft->flushes++;
        return AMED_MFT_OK;
    case AMED_MFT_MSG_COMMAND_DRAIN:
        mft->draining = true;
        return AMED_MFT_OK;
    case AMED_MFT_MSG_SET_D3D_MANAGER:
        mft->d3d_manager_token     = param;
        mft->d3d_zero_copy_enabled = (param != 0u);
        return AMED_MFT_OK;
    default:
        return AMED_MFT_BAD_PARAM;
    }
}

amed_mft_status_t apple_mft_normalize_annexb(const uint8_t *in_buf,
                                             uint32_t in_len,
                                             bool length_prefixed_4b,
                                             uint8_t *out_buf,
                                             uint32_t out_cap,
                                             uint32_t *out_len)
{
    if (in_buf == NULL || in_len == 0u || out_buf == NULL || out_len == NULL) {
        return AMED_MFT_BAD_PARAM;
    }

    if (!length_prefixed_4b) {
        if (in_len > out_cap) {
            return AMED_MFT_BUFFER_TOO_SMALL;
        }
        mft_memcpy(out_buf, in_buf, in_len);
        *out_len = in_len;
        return AMED_MFT_OK;
    }

    /* Convert big-endian 4-byte AVCC/HVCC length-prefixed NALUs into Annex-B `00 00 00 01` */
    {
        uint32_t rd = 0u;
        uint32_t wr = 0u;
        while (rd < in_len) {
            uint32_t nal_len;
            if ((in_len - rd) < 4u) {
                return AMED_MFT_BAD_PARAM;
            }
            nal_len = ((uint32_t)in_buf[rd] << 24u) |
                      ((uint32_t)in_buf[rd + 1u] << 16u) |
                      ((uint32_t)in_buf[rd + 2u] << 8u) |
                      (uint32_t)in_buf[rd + 3u];
            rd += 4u;
            if (nal_len == 0u || nal_len > (in_len - rd)) {
                return AMED_MFT_BAD_PARAM;
            }
            if ((out_cap - wr) < (4u + nal_len)) {
                return AMED_MFT_BUFFER_TOO_SMALL;
            }
            out_buf[wr++] = 0x00u;
            out_buf[wr++] = 0x00u;
            out_buf[wr++] = 0x00u;
            out_buf[wr++] = 0x01u;
            mft_memcpy(out_buf + wr, in_buf + rd, nal_len);
            wr += nal_len;
            rd += nal_len;
        }
        *out_len = wr;
    }
    return AMED_MFT_OK;
}

static void mft_inspect_decoder_headers(amed_mft_ctx_t *mft,
                                        const uint8_t *annexb,
                                        uint32_t len,
                                        uint32_t *out_w,
                                        uint32_t *out_h,
                                        bool *out_10bit)
{
    *out_w     = mft->input_type.width;
    *out_h     = mft->input_type.height;
    *out_10bit = mft->input_type.is_10bit;

    if (mft->input_type.codec == APPLE_MEDIA_CODEC_H264) {
        avd_nal_span_t nals[16];
        uint32_t cnt = 0u;
        if (apple_avd_scan_annexb(annexb, len, false, nals, 16u, &cnt) == APPLE_MEDIA_OK) {
            for (uint32_t i = 0u; i < cnt; ++i) {
                if (nals[i].nal_type == AVD_H264_NAL_SPS) {
                    avd_h264_sps_t sps;
                    if (apple_avd_parse_h264_sps(annexb + nals[i].offset,
                                                 nals[i].length, &sps) == APPLE_MEDIA_OK) {
                        mft->cached_h264_sps = sps;
                        *out_w     = sps.width;
                        *out_h     = sps.height;
                        *out_10bit = (sps.bit_depth_luma > 8u);
                    }
                } else if (nals[i].nal_type == AVD_H264_NAL_PPS) {
                    avd_h264_pps_t pps;
                    uint8_t cf = mft->cached_h264_sps.valid ? mft->cached_h264_sps.chroma_format_idc : 1u;
                    if (apple_avd_parse_h264_pps(annexb + nals[i].offset,
                                                 nals[i].length, cf, &pps) == APPLE_MEDIA_OK) {
                        mft->cached_h264_pps = pps;
                    }
                }
            }
        }
    } else if (mft->input_type.codec == APPLE_MEDIA_CODEC_HEVC) {
        avd_nal_span_t nals[16];
        uint32_t cnt = 0u;
        if (apple_avd_scan_annexb(annexb, len, true, nals, 16u, &cnt) == APPLE_MEDIA_OK) {
            for (uint32_t i = 0u; i < cnt; ++i) {
                if (nals[i].nal_type == AVD_HEVC_NAL_SPS) {
                    avd_hevc_sps_t sps;
                    if (apple_avd_parse_hevc_sps(annexb + nals[i].offset,
                                                 nals[i].length, &sps) == APPLE_MEDIA_OK) {
                        mft->cached_hevc_sps = sps;
                        *out_w     = sps.width;
                        *out_h     = sps.height;
                        *out_10bit = (sps.bit_depth_luma > 8u);
                    }
                }
            }
        }
    } else if (mft->input_type.codec == APPLE_MEDIA_CODEC_VP9) {
        avd_vp9_frame_hdr_t hdr;
        if (apple_avd_parse_vp9_hdr(annexb, len, &hdr) == APPLE_MEDIA_OK && hdr.width > 0u) {
            *out_w     = hdr.width;
            *out_h     = hdr.height;
            *out_10bit = (hdr.bit_depth > 8u);
        }
    } else if (mft->input_type.codec == APPLE_MEDIA_CODEC_AV1) {
        avd_obu_span_t obus[16];
        uint32_t cnt = 0u;
        if (apple_avd_scan_av1_obus(annexb, len, obus, 16u, &cnt) == APPLE_MEDIA_OK) {
            for (uint32_t i = 0u; i < cnt; ++i) {
                if (obus[i].obu_type == AVD_AV1_OBU_SEQUENCE_HEADER) {
                    avd_av1_seq_hdr_t seq;
                    if (apple_avd_parse_av1_seq_hdr(annexb + obus[i].payload_offset,
                                                    obus[i].payload_length, &seq) == APPLE_MEDIA_OK) {
                        mft->cached_av1_seq_hdr = seq;
                        if (seq.max_width > 0u && seq.max_height > 0u) {
                            *out_w     = seq.max_width;
                            *out_h     = seq.max_height;
                            *out_10bit = (seq.bit_depth > 8u);
                        }
                    }
                } else if ((obus[i].obu_type == AVD_AV1_OBU_FRAME ||
                            obus[i].obu_type == AVD_AV1_OBU_FRAME_HEADER) &&
                           mft->cached_av1_seq_hdr.valid) {
                    avd_av1_frame_hdr_t fh;
                    if (apple_avd_parse_av1_frame_hdr(annexb + obus[i].payload_offset,
                                                      obus[i].payload_length,
                                                      &mft->cached_av1_seq_hdr,
                                                      &fh) == APPLE_MEDIA_OK &&
                        fh.width > 0u && fh.height > 0u) {
                        *out_w     = fh.width;
                        *out_h     = fh.height;
                        *out_10bit = (mft->cached_av1_seq_hdr.bit_depth > 8u);
                    }
                }
            }
        }
    }
}

amed_mft_status_t apple_mft_process_input(amed_mft_ctx_t *mft,
                                          const uint8_t *data,
                                          uint32_t len,
                                          const amed_mft_sample_meta_t *meta)
{
    amed_mft_queued_sample_t *slot;
    uint32_t staged_len = 0u;
    uint32_t det_w, det_h;
    bool det_10bit = false;

    if (mft == NULL || data == NULL || len == 0u || meta == NULL) {
        return AMED_MFT_BAD_PARAM;
    }
    if (!mft->input_type_set || !mft->output_type_set) {
        return AMED_MFT_BAD_STATE;
    }
    if (mft->draining || mft->q_count >= AMED_MFT_QUEUE_DEPTH) {
        return AMED_MFT_NOT_ACCEPTING;
    }

    slot = &mft->queue[mft->q_head];

    if (mft->role == AMED_MFT_ROLE_DECODER &&
        (mft->input_type.codec == APPLE_MEDIA_CODEC_H264 ||
         mft->input_type.codec == APPLE_MEDIA_CODEC_HEVC)) {
        amed_mft_status_t ns = apple_mft_normalize_annexb(data, len,
                                                          mft->input_type.avcc_length_prefixed,
                                                          slot->data,
                                                          AMED_MFT_SAMPLE_MAX_BYTES,
                                                          &staged_len);
        if (ns != AMED_MFT_OK) {
            return ns;
        }
    } else {
        if (len > AMED_MFT_SAMPLE_MAX_BYTES) {
            return AMED_MFT_BUFFER_TOO_SMALL;
        }
        mft_memcpy(slot->data, data, len);
        staged_len = len;
    }

    det_w = mft->input_type.width;
    det_h = mft->input_type.height;
    if (mft->role == AMED_MFT_ROLE_DECODER) {
        mft_inspect_decoder_headers(mft, slot->data, staged_len, &det_w, &det_h, &det_10bit);
        if (det_w != mft->input_type.width || det_h != mft->input_type.height ||
            det_10bit != mft->input_type.is_10bit) {
            mft->input_type.width    = det_w;
            mft->input_type.height   = det_h;
            mft->input_type.is_10bit = det_10bit;
            mft->pending_stream_change = true;
            mft->stream_changes++;
        }
    }

    slot->occupied           = true;
    slot->meta               = *meta;
    slot->meta.payload_len   = staged_len;
    slot->meta.discontinuity = meta->discontinuity || mft->pending_discontinuity;
    slot->src_width          = det_w;
    slot->src_height         = det_h;
    mft->pending_discontinuity = false;

    mft->q_head = (mft->q_head + 1u) % AMED_MFT_QUEUE_DEPTH;
    mft->q_count++;
    return AMED_MFT_OK;
}

amed_mft_status_t apple_mft_process_output(amed_mft_ctx_t *mft,
                                           uint8_t *out_buf,
                                           uint32_t out_cap,
                                           amed_mft_sample_meta_t *out_meta)
{
    amed_mft_queued_sample_t *slot;
    apple_media_status_t st = APPLE_MEDIA_ERR_NO_HW;
    uint32_t written = 0u;
    bool clean_pt = false;
    bool used_sw = false;
    apple_media_direction_t dir;
    apple_media_codec_t active_codec;

    if (mft == NULL || out_buf == NULL || out_cap == 0u || out_meta == NULL) {
        return AMED_MFT_BAD_PARAM;
    }
    if (!mft->input_type_set || !mft->output_type_set) {
        return AMED_MFT_BAD_STATE;
    }
    if (mft->pending_stream_change) {
        return AMED_MFT_STREAM_CHANGE;
    }
    if (mft->q_count == 0u) {
        if (mft->draining) {
            mft->draining = false;
        }
        return AMED_MFT_NEED_MORE_INPUT;
    }

    slot = &mft->queue[mft->q_tail];
    dir  = (mft->role == AMED_MFT_ROLE_DECODER) ? APPLE_MEDIA_DIR_DECODE : APPLE_MEDIA_DIR_ENCODE;
    active_codec = (mft->role == AMED_MFT_ROLE_DECODER) ? mft->input_type.codec : mft->output_type.codec;

    /* 1. Try hardware accelerator path if SoC natively supports this codec */
    if (mft->ops.hw_process != NULL &&
        apple_media_soc_supports_codec(mft->soc, active_codec, dir)) {
        st = mft->ops.hw_process(mft->ops.ctx, mft->role,
                                 &mft->input_type, &mft->output_type,
                                 slot->data, slot->meta.payload_len,
                                 out_buf, out_cap, &written, &clean_pt);
    } else {
        st = APPLE_MEDIA_ERR_UNSUPPORTED;
    }

    /* 2. CPU-safe fallback hook (e.g., AV1 decode on M2 T8112 or HW unavailable) */
    if (st != APPLE_MEDIA_OK && mft->allow_sw_fallback && mft->ops.sw_fallback != NULL) {
        st = mft->ops.sw_fallback(mft->ops.ctx, mft->role,
                                  &mft->input_type, &mft->output_type,
                                  slot->data, slot->meta.payload_len,
                                  out_buf, out_cap, &written, &clean_pt);
        if (st == APPLE_MEDIA_OK) {
            used_sw = true;
        }
    }

    if (st == APPLE_MEDIA_ERR_BUFFER_TOO_SMALL) {
        return AMED_MFT_BUFFER_TOO_SMALL;
    }
    if (st != APPLE_MEDIA_OK) {
        /* Evict the failed/poisoned sample so the MFT queue never permanently deadlocks */
        slot->occupied = false;
        mft->q_tail    = (mft->q_tail + 1u) % AMED_MFT_QUEUE_DEPTH;
        mft->q_count--;
        return AMED_MFT_HW_ERROR;
    }

    *out_meta                  = slot->meta;
    out_meta->payload_len      = written;
    out_meta->clean_point      = clean_pt || slot->meta.clean_point;
    out_meta->used_sw_fallback = used_sw;

    slot->occupied = false;
    mft->q_tail    = (mft->q_tail + 1u) % AMED_MFT_QUEUE_DEPTH;
    mft->q_count--;

    if (used_sw) {
        mft->sw_fallback_frames++;
    } else {
        mft->hw_frames_processed++;
    }
    return AMED_MFT_OK;
}

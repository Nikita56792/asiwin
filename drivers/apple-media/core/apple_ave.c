/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_ave.c - Freestanding C11 Apple Video Encoder (AVE2) & JPEG (AJP) Core
 *
 * Zero libc dependencies, zero FPU operations, integer-only rate control,
 * strict surface/stride overflow checking, bounded MMIO polling.
 */

#include "apple_ave.h"

static void ave_memzero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static uint32_t ave_mmio_r32(const apple_media_mmio_ops_t *mmio, uint32_t bank, uint32_t off)
{
    if (mmio == NULL || mmio->read32 == NULL) {
        return 0u;
    }
    return mmio->read32(mmio->ctx, bank, off);
}

static void ave_mmio_w32(const apple_media_mmio_ops_t *mmio,
                         uint32_t bank,
                         uint32_t off,
                         uint32_t val)
{
    if (mmio != NULL && mmio->write32 != NULL) {
        mmio->write32(mmio->ctx, bank, off, val);
    }
}

static void ave_udelay(const apple_media_mmio_ops_t *mmio, uint32_t us)
{
    if (mmio != NULL && mmio->udelay != NULL) {
        mmio->udelay(mmio->ctx, us);
    }
}

static uint32_t ave_fnv1a_bytes(const uint8_t *data, size_t len)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint32_t)data[i];
        h *= 16777619u;
    }
    return h;
}

/* ==========================================================================
 * 1. Surface / Stride Validation & Rate-Control Parameter Pack (Zero FPU)
 * ========================================================================== */

uint32_t apple_ave_align_stride(uint32_t width, apple_media_pixfmt_t pixfmt)
{
    uint64_t row_bytes;
    uint64_t aligned;
    if (width == 0u || width > 16384u) {
        return 0u;
    }
    if (pixfmt == APPLE_MEDIA_PIXFMT_P010 || pixfmt == APPLE_MEDIA_PIXFMT_YUY2) {
        row_bytes = (uint64_t)width * 2ULL;
    } else if (pixfmt == APPLE_MEDIA_PIXFMT_BGRA8) {
        row_bytes = (uint64_t)width * 4ULL;
    } else if (pixfmt == APPLE_MEDIA_PIXFMT_NV12) {
        row_bytes = (uint64_t)width;
    } else {
        return 0u;
    }
    aligned = (row_bytes + (APPLE_MEDIA_STRIDE_ALIGN - 1ULL)) &
              ~((uint64_t)APPLE_MEDIA_STRIDE_ALIGN - 1ULL);
    return (uint32_t)aligned;
}

apple_media_status_t apple_ave_calc_surface_layout(uint32_t width,
                                                   uint32_t height,
                                                   apple_media_pixfmt_t pixfmt,
                                                   uint32_t *out_stride,
                                                   uint32_t *out_uv_offset,
                                                   uint64_t *out_total_size)
{
    uint32_t stride;
    uint64_t y_size;
    uint64_t uv_size;
    uint64_t total;

    if (out_stride == NULL || out_uv_offset == NULL || out_total_size == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (width < 64u || height < 64u || width > 8192u || height > 4320u ||
        (width & 1u) != 0u || (height & 1u) != 0u) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    if (pixfmt != APPLE_MEDIA_PIXFMT_NV12 && pixfmt != APPLE_MEDIA_PIXFMT_P010 &&
        pixfmt != APPLE_MEDIA_PIXFMT_YUY2 && pixfmt != APPLE_MEDIA_PIXFMT_BGRA8) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }

    stride  = apple_ave_align_stride(width, pixfmt);
    y_size  = (uint64_t)stride * (uint64_t)height;
    if (pixfmt == APPLE_MEDIA_PIXFMT_NV12 || pixfmt == APPLE_MEDIA_PIXFMT_P010) {
        uv_size = (uint64_t)stride * (uint64_t)(height / 2u);
        *out_uv_offset = (uint32_t)y_size;
    } else {
        uv_size = 0ULL;
        *out_uv_offset = 0u;
    }
    total   = y_size + uv_size;
    /* Round total backing size up to 16 KiB DART page boundary */
    total   = (total + AMED_DART_PAGE_MASK) & ~AMED_DART_PAGE_MASK;

    *out_stride     = stride;
    *out_total_size = total;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ave_validate_surface(const apple_media_soc_profile_t *soc,
                                                const ave_surface_desc_t *surf)
{
    uint32_t min_stride;
    uint64_t y_bytes;
    uint64_t uv_bytes;
    uint64_t y_end;
    uint64_t uv_end;

    if (soc == NULL || surf == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (surf->pixfmt != APPLE_MEDIA_PIXFMT_NV12 && surf->pixfmt != APPLE_MEDIA_PIXFMT_P010) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }
    if (surf->width < 64u || surf->height < 64u ||
        surf->width > soc->max_encode_width || surf->height > soc->max_encode_height ||
        (surf->width & 1u) != 0u || (surf->height & 1u) != 0u) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    if ((surf->stride & (APPLE_MEDIA_STRIDE_ALIGN - 1u)) != 0u) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }
    min_stride = apple_ave_align_stride(surf->width, surf->pixfmt);
    if (surf->stride < min_stride) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }
    if (surf->iova_base == 0ULL || (surf->iova_base & AMED_DART_PAGE_MASK) != 0ULL) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }
    if ((surf->y_offset & (APPLE_MEDIA_STRIDE_ALIGN - 1u)) != 0u ||
        (surf->uv_offset & (APPLE_MEDIA_STRIDE_ALIGN - 1u)) != 0u) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }

    y_bytes  = (uint64_t)surf->stride * (uint64_t)surf->height;
    uv_bytes = (uint64_t)surf->stride * (uint64_t)(surf->height / 2u);
    y_end    = (uint64_t)surf->y_offset + y_bytes;
    uv_end   = (uint64_t)surf->uv_offset + uv_bytes;

    if ((uint64_t)surf->uv_offset < y_end) {
        return APPLE_MEDIA_ERR_MISALIGNED; /* UV overlaps Y plane */
    }
    if (uv_end > surf->buffer_size) {
        return APPLE_MEDIA_ERR_BUFFER_TOO_SMALL;
    }
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ave_pack_enc_cmd(const apple_media_soc_profile_t *soc,
                                            const ave_surface_desc_t *surf,
                                            const ave_rc_params_t *rc,
                                            uint64_t dst_bs_iova,
                                            uint32_t dst_bs_capacity,
                                            ave_enc_cmd_packet_t *out_cmd)
{
    apple_media_status_t st;
    uint32_t target_bps;
    uint32_t max_bps;
    uint32_t qp_init, qp_min, qp_max;
    uint32_t fps_int;
    uint32_t vbv_bits;
    uint32_t flags = 0u;

    if (soc == NULL || surf == NULL || rc == NULL || out_cmd == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (!apple_media_soc_supports_codec(soc, rc->codec, APPLE_MEDIA_DIR_ENCODE)) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }
    if (rc->codec == APPLE_MEDIA_CODEC_H264 && surf->pixfmt == APPLE_MEDIA_PIXFMT_P010) {
        return APPLE_MEDIA_ERR_UNSUPPORTED; /* Hardware H.264 encode is 8-bit NV12 */
    }
    st = apple_ave_validate_surface(soc, surf);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }
    if (rc->width != surf->width || rc->height != surf->height) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (dst_bs_iova == 0ULL || (dst_bs_iova & AMED_DART_PAGE_MASK) != 0ULL ||
        dst_bs_capacity < 4096u) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }
    if (rc->gop_length == 0u || rc->gop_length > 600u || rc->b_frame_count > 2u) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    if (rc->fps_num == 0u || rc->fps_den == 0u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    qp_init = (rc->qp_init <= 51u) ? rc->qp_init : 26u;
    qp_min  = (rc->qp_min <= 51u) ? rc->qp_min : 12u;
    qp_max  = (rc->qp_max <= 51u && rc->qp_max >= qp_min) ? rc->qp_max : 46u;
    if (qp_init < qp_min) {
        qp_init = qp_min;
    }
    if (qp_init > qp_max) {
        qp_init = qp_max;
    }

    if (rc->rc_mode == APPLE_MEDIA_RC_CQP) {
        target_bps = 0u;
        max_bps    = 0u;
        vbv_bits   = 0u;
    } else if (rc->rc_mode == APPLE_MEDIA_RC_CBR) {
        if (rc->target_bitrate_bps < 64000u || rc->target_bitrate_bps > 200000000u) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
        target_bps = rc->target_bitrate_bps;
        max_bps    = target_bps;
        /* Low latency uses 0.5s VBV; normal CBR uses 1.0s VBV */
        vbv_bits   = rc->low_latency ? (target_bps / 2u) : target_bps;
    } else if (rc->rc_mode == APPLE_MEDIA_RC_VBR) {
        if (rc->target_bitrate_bps < 64000u || rc->target_bitrate_bps > 200000000u) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
        target_bps = rc->target_bitrate_bps;
        max_bps    = (rc->max_bitrate_bps > 0u) ? rc->max_bitrate_bps : (target_bps + (target_bps / 2u));
        if (max_bps < target_bps || max_bps > 250000000u) {
            return APPLE_MEDIA_ERR_OUT_OF_RANGE;
        }
        vbv_bits = max_bps; /* 1.0s peak VBV */
    } else {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    /* Integer rounded FPS = (fps_num + fps_den/2) / fps_den, clamped to [1..240] */
    fps_int = (uint32_t)(((uint64_t)rc->fps_num + ((uint64_t)rc->fps_den / 2ULL)) /
                         (uint64_t)rc->fps_den);
    if (fps_int < 1u) {
        fps_int = 1u;
    }
    if (fps_int > 240u) {
        fps_int = 240u;
    }

    if (rc->cabac_enable) {
        flags |= (1u << 0u);
    }
    if (rc->low_latency) {
        flags |= (1u << 1u);
    }
    if (rc->force_idr) {
        flags |= (1u << 2u);
    }

    ave_memzero(out_cmd, sizeof(*out_cmd));
    out_cmd->magic              = AVE_CMD_MAGIC;
    out_cmd->codec_flags        = ((uint32_t)rc->codec & 0xFFu) |
                                  (((uint32_t)rc->rc_mode & 0xFFu) << 8u) |
                                  ((rc->profile_idc & 0xFFu) << 16u) |
                                  ((rc->level_idc & 0xFFu) << 24u);
    out_cmd->dims_wh            = (surf->width & 0xFFFFu) | ((surf->height & 0xFFFFu) << 16u);
    out_cmd->stride_pixfmt      = (surf->stride & 0xFFFFu) |
                                  (((uint32_t)surf->pixfmt & 0xFFu) << 16u) |
                                  ((flags & 0xFFu) << 24u);
    out_cmd->target_bitrate_bps = target_bps;
    out_cmd->max_bitrate_bps    = max_bps;
    out_cmd->vbv_buffer_bits    = vbv_bits;
    out_cmd->vbv_init_bits      = (vbv_bits / 4u) * 3u; /* 75% integer HRD fullness */
    out_cmd->qp_pack            = (qp_init & 0xFFu) |
                                  ((qp_min & 0xFFu) << 8u) |
                                  ((qp_max & 0xFFu) << 16u) |
                                  ((rc->b_frame_count & 0xFFu) << 24u);
    out_cmd->gop_fps_pack       = (rc->gop_length & 0xFFFFu) | ((fps_int & 0xFFFFu) << 16u);
    out_cmd->src_y_iova         = surf->iova_base + (uint64_t)surf->y_offset;
    out_cmd->src_uv_iova        = surf->iova_base + (uint64_t)surf->uv_offset;
    out_cmd->dst_bs_iova        = dst_bs_iova;
    out_cmd->dst_bs_capacity    = dst_bs_capacity;
    out_cmd->checksum           = ave_fnv1a_bytes((const uint8_t *)out_cmd,
                                                  sizeof(*out_cmd) - sizeof(uint32_t));
    return APPLE_MEDIA_OK;
}

/* ==========================================================================
 * 2. AVE2 Hardware Lifecycle, AKF/RTKit Mailbox & Submission Queue
 * ========================================================================== */

static apple_media_status_t ave_mbox_send(apple_ave_engine_t *ave, uint8_t ep, uint64_t msg)
{
    for (uint32_t i = 0u; i < APPLE_AVE_POLL_MAX; ++i) {
        uint32_t st = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_A2I_CTRL);
        if (st == 0xFFFFFFFFu) {
            return APPLE_MEDIA_ERR_NO_HW;
        }
        if ((st & AVE_MBOX_FIFO_FULL) == 0u) {
            ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_A2I_SEND0,
                         (uint32_t)(msg & 0xFFFFFFFFULL));
            ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_A2I_SEND1,
                         (uint32_t)((msg >> 32u) & 0x00FFFFFFULL) | ((uint32_t)ep << 24u));
            return APPLE_MEDIA_OK;
        }
        ave_udelay(&ave->mmio, 1u);
    }
    return APPLE_MEDIA_ERR_TIMEOUT;
}

static apple_media_status_t ave_mbox_recv(apple_ave_engine_t *ave, uint8_t *out_ep, uint64_t *out_msg)
{
    for (uint32_t i = 0u; i < APPLE_AVE_POLL_MAX; ++i) {
        uint32_t st = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_I2A_CTRL);
        if (st == 0xFFFFFFFFu) {
            return APPLE_MEDIA_ERR_NO_HW;
        }
        if ((st & AVE_MBOX_FIFO_EMPTY) == 0u) {
            uint32_t w0 = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_I2A_RECV0);
            uint32_t w1 = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_I2A_RECV1);
            *out_ep  = (uint8_t)((w1 >> 24u) & 0xFFu);
            *out_msg = (uint64_t)w0 | (((uint64_t)(w1 & 0x00FFFFFFu)) << 32u);
            return APPLE_MEDIA_OK;
        }
        ave_udelay(&ave->mmio, 1u);
    }
    return APPLE_MEDIA_ERR_TIMEOUT;
}

apple_media_status_t apple_ave_init(apple_ave_engine_t *ave,
                                    const apple_media_soc_profile_t *soc,
                                    const apple_media_mmio_ops_t *mmio,
                                    uint64_t *dart_pte_table,
                                    size_t dart_pte_count,
                                    uint64_t dart_l1_pa)
{
    if (ave == NULL || soc == NULL || mmio == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    ave_memzero(ave, sizeof(*ave));
    ave->soc        = soc;
    ave->mmio       = *mmio;
    ave->state      = APPLE_AVE_STATE_OFF;
    ave->next_fence = 1ULL;
    return apple_media_dart_init(&ave->dart, &soc->ave.dart, mmio,
                                 APPLE_MEDIA_BANK_DART_AVE,
                                 dart_pte_table, dart_pte_count, dart_l1_pa);
}

apple_media_status_t apple_ave_set_preloaded_fw(apple_ave_engine_t *ave,
                                                const ave_fw_segment_t *text_seg,
                                                const ave_fw_segment_t *data_seg)
{
    if (ave == NULL || text_seg == NULL || data_seg == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (text_seg->phys_addr == 0ULL || text_seg->size_bytes == 0ULL ||
        data_seg->phys_addr == 0ULL || data_seg->size_bytes == 0ULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if ((text_seg->phys_addr & AMED_DART_PAGE_MASK) != 0ULL ||
        (data_seg->phys_addr & AMED_DART_PAGE_MASK) != 0ULL) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }
    ave->fw_text     = *text_seg;
    ave->fw_data     = *data_seg;
    ave->fw_verified = true;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ave_power_on_and_boot(apple_ave_engine_t *ave)
{
    apple_media_status_t st;
    uint8_t ep = 0u;
    uint64_t rx = 0ULL;

    if (ave == NULL || ave->soc == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (ave->soc->ave.firmware_preloaded && !ave->fw_verified) {
        return APPLE_MEDIA_ERR_STATE; /* Require verified __TEXT;__DATA firmware segments */
    }

    /* 1. Power on 7-domain PMGR DAG: RMX1 -> VENC_SYS -> VENC_DMA -> PIPE4/5 -> ME0/1 */
    st = apple_media_pmgr_power_chain(&ave->mmio, ave->soc->ave.pmgr,
                                      ave->soc->ave.pmgr_count, true);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }

    /* 2. Enable DART-AVE SID 0 (SID 15 is hardware bypass-15 on T8112) */
    st = apple_media_dart_enable_sid(&ave->dart, 0u);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }
    ave->state = APPLE_AVE_STATE_FW_BOOTING;

    /* 3. Release AVE2 ASC/AKF coprocessor from reset */
    ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_CPU_CTRL, AVE_MBOX_CPU_CTRL_RUN);

    /* 4. RTKit-class HELLO + Encoder endpoint start handshake */
    st = ave_mbox_send(ave, AVE_RTKIT_EP_MGMT, ((uint64_t)AVE_RTKIT_MSG_HELLO << 48u) | 0x000Cu);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }
    st = ave_mbox_recv(ave, &ep, &rx);
    if (st != APPLE_MEDIA_OK || ep != AVE_RTKIT_EP_MGMT ||
        ((rx >> 48u) & 0xFFu) != AVE_RTKIT_MSG_HELLO_ACK) {
        return APPLE_MEDIA_ERR_HW_FAULT;
    }

    st = ave_mbox_send(ave, AVE_RTKIT_EP_MGMT,
                       ((uint64_t)AVE_RTKIT_MSG_EP_START << 48u) | (uint64_t)AVE_RTKIT_EP_ENCODER);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }
    st = ave_mbox_recv(ave, &ep, &rx);
    if (st != APPLE_MEDIA_OK || ep != AVE_RTKIT_EP_MGMT ||
        ((rx >> 48u) & 0xFFu) != AVE_RTKIT_MSG_EP_ACK) {
        return APPLE_MEDIA_ERR_HW_FAULT;
    }

    ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_IRQ_CLEAR, 0xFFFFFFFFu);
    ave->pending_irq_stat = 0u;
    ave->pending_rx_head  = 0u;
    ave->pending_rx_tail  = 0u;
    ave->pending_rx_count = 0u;
    ave->state = APPLE_AVE_STATE_READY;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ave_power_off(apple_ave_engine_t *ave)
{
    if (ave == NULL || ave->soc == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_IRQ_CLEAR, 0xFFFFFFFFu);
    ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_CPU_CTRL, 0u);
    ave->pending_irq_stat = 0u;
    ave->pending_rx_head  = 0u;
    ave->pending_rx_tail  = 0u;
    ave->pending_rx_count = 0u;
    ave->state = APPLE_AVE_STATE_OFF;
    return apple_media_pmgr_power_chain(&ave->mmio, ave->soc->ave.pmgr,
                                        ave->soc->ave.pmgr_count, false);
}

apple_media_status_t apple_ave_submit_encode(apple_ave_engine_t *ave,
                                             uint32_t session_id,
                                             const ave_enc_cmd_packet_t *cmd,
                                             uint64_t now_ms,
                                             uint64_t *out_fence)
{
    apple_media_status_t st;
    apple_ave_ring_entry_t *slot;
    uint32_t expected_crc;
    uint64_t fence;

    if (ave == NULL || cmd == NULL || out_fence == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (ave->state != APPLE_AVE_STATE_READY) {
        return (ave->state == APPLE_AVE_STATE_FAULTED) ? APPLE_MEDIA_ERR_HW_FAULT : APPLE_MEDIA_ERR_STATE;
    }
    if (cmd->magic != AVE_CMD_MAGIC) {
        return APPLE_MEDIA_ERR_BAD_MAGIC;
    }
    expected_crc = ave_fnv1a_bytes((const uint8_t *)cmd, sizeof(*cmd) - sizeof(uint32_t));
    if (cmd->checksum != expected_crc) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    if (ave->in_flight >= APPLE_AVE_RING_DEPTH) {
        return APPLE_MEDIA_ERR_BUSY;
    }

    /* Copy packed command into AVE2 SRAM ring slot */
    {
        uint32_t sram_off = ave->head * (uint32_t)sizeof(ave_enc_cmd_packet_t);
        const uint32_t *words = (const uint32_t *)(const void *)cmd;
        uint32_t nwords = (uint32_t)(sizeof(ave_enc_cmd_packet_t) / sizeof(uint32_t));
        for (uint32_t i = 0u; i < nwords; ++i) {
            ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_SRAM, sram_off + (i * 4u), words[i]);
        }
    }

    fence = ave->next_fence++;
    /* Submit slot + fence tag to AVE2 encoder RTKit endpoint */
    st = ave_mbox_send(ave, AVE_RTKIT_EP_ENCODER,
                       ((uint64_t)AVE_RTKIT_MSG_ENC_SUBMIT << 48u) |
                       ((uint64_t)ave->head << 32u) |
                       (fence & 0xFFFFFFFFULL));
    if (st != APPLE_MEDIA_OK) {
        ave->next_fence--;
        return st;
    }

    slot = &ave->ring[ave->head];
    slot->active         = true;
    slot->completed      = false;
    slot->failed         = false;
    slot->session_id     = session_id;
    slot->codec          = (apple_media_codec_t)(cmd->codec_flags & 0xFFu);
    slot->fence          = fence;
    slot->submit_time_ms = now_ms;
    slot->encoded_bytes  = 0u;
    slot->picture_type   = ((cmd->stride_pixfmt >> 24u) & (1u << 2u)) ? 1u : 2u;

    ave->head = (ave->head + 1u) % APPLE_AVE_RING_DEPTH;
    ave->in_flight++;
    ave->frames_submitted++;
    *out_fence = fence;
    return APPLE_MEDIA_OK;
}

bool apple_ave_ack_irq(apple_ave_engine_t *ave)
{
    uint32_t irq_raw;
    uint32_t irq_stat;
    uint32_t drained = 0u;

    if (ave == NULL || ave->state == APPLE_AVE_STATE_OFF) {
        return false;
    }

    irq_raw  = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_IRQ_STAT);
    irq_stat = (irq_raw != 0xFFFFFFFFu) ? irq_raw : 0u;

    /* Drain ASC/AKF I2A FIFO at DIRQL so level-triggered FIFO-not-empty IRQs deassert before EOI */
    while (drained < APPLE_AVE_RING_DEPTH && ave->pending_rx_count < APPLE_AVE_RING_DEPTH) {
        uint32_t ctrl = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_I2A_CTRL);
        uint32_t w0;
        uint32_t w1;
        if (ctrl == 0xFFFFFFFFu || (ctrl & AVE_MBOX_FIFO_EMPTY) != 0u) {
            break;
        }
        w0 = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_I2A_RECV0);
        w1 = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_I2A_RECV1);
        ave->pending_rx_w0[ave->pending_rx_head] = w0;
        ave->pending_rx_w1[ave->pending_rx_head] = w1;
        ave->pending_rx_head = (ave->pending_rx_head + 1u) % APPLE_AVE_RING_DEPTH;
        ave->pending_rx_count++;
        drained++;
    }

    if (irq_stat == 0u && drained == 0u) {
        return false;
    }

    if (irq_stat != 0u) {
        ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_IRQ_CLEAR, irq_stat);
        ave->pending_irq_stat |= irq_stat;
    }
    return true;
}

apple_media_status_t apple_ave_handle_irq(apple_ave_engine_t *ave, uint32_t *out_completed)
{
    uint32_t completed = 0u;
    uint32_t irq_raw;
    uint32_t irq_hw;
    uint32_t irq_stat;
    bool serviced_counted = false;

    if (ave == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    irq_raw = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_IRQ_STAT);
    irq_hw  = (irq_raw != 0xFFFFFFFFu) ? irq_raw : 0u;
    if (irq_hw != 0u) {
        ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_IRQ_CLEAR, irq_hw);
    }
    irq_stat = ave->pending_irq_stat | irq_hw;
    ave->pending_irq_stat = 0u;
    if (irq_stat != 0u || ave->pending_rx_count > 0u) {
        ave->irqs_serviced++;
        serviced_counted = true;
    }

    for (uint32_t drain = 0u; drain < APPLE_AVE_RING_DEPTH; ++drain) {
        uint32_t w0;
        uint32_t w1;
        uint8_t ep;
        uint8_t op;

        if (ave->pending_rx_count > 0u) {
            w0 = ave->pending_rx_w0[ave->pending_rx_tail];
            w1 = ave->pending_rx_w1[ave->pending_rx_tail];
            ave->pending_rx_tail = (ave->pending_rx_tail + 1u) % APPLE_AVE_RING_DEPTH;
            ave->pending_rx_count--;
        } else {
            uint32_t ctrl = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_I2A_CTRL);
            if (ctrl == 0xFFFFFFFFu || (ctrl & AVE_MBOX_FIFO_EMPTY) != 0u) {
                break;
            }
            if (!serviced_counted) {
                ave->irqs_serviced++;
                serviced_counted = true;
            }
            w0 = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_I2A_RECV0);
            w1 = ave_mmio_r32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_I2A_RECV1);
        }

        ep = (uint8_t)((w1 >> 24u) & 0xFFu);
        op = (uint8_t)((w1 >> 16u) & 0xFFu);

        if (ep == AVE_RTKIT_EP_CRASHLOG || op == AVE_RTKIT_MSG_ENC_ERR) {
            if (ave->in_flight > 0u) {
                apple_ave_ring_entry_t *e = &ave->ring[ave->tail];
                e->active    = false;
                e->failed    = true;
                e->completed = true;
                ave->completed_fence = e->fence;
                if (e->fence > ave->last_failed_fence) {
                    ave->last_failed_fence = e->fence;
                }
                ave->tail = (ave->tail + 1u) % APPLE_AVE_RING_DEPTH;
                ave->in_flight--;
            }
            if (out_completed != NULL) {
                *out_completed = completed;
            }
            return APPLE_MEDIA_ERR_HW_FAULT;
        }
        if (ep == AVE_RTKIT_EP_ENCODER && op == AVE_RTKIT_MSG_ENC_DONE && ave->in_flight > 0u) {
            apple_ave_ring_entry_t *e = &ave->ring[ave->tail];
            e->active        = false;
            e->completed     = true;
            e->encoded_bytes = w0;
            ave->completed_fence = e->fence;
            ave->tail = (ave->tail + 1u) % APPLE_AVE_RING_DEPTH;
            ave->in_flight--;
            ave->frames_completed++;
            ave->consec_resets = 0u;
            completed++;
        }
    }

    if (out_completed != NULL) {
        *out_completed = completed;
    }
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ave_check_fence(const apple_ave_engine_t *ave,
                                           uint64_t fence,
                                           bool *out_signaled,
                                           uint32_t *out_encoded_bytes)
{
    if (ave == NULL || out_signaled == NULL || fence == 0ULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    *out_signaled = (ave->completed_fence >= fence);
    if (out_encoded_bytes != NULL) {
        *out_encoded_bytes = 0u;
    }
    if (*out_signaled) {
        for (uint32_t i = 0u; i < APPLE_AVE_RING_DEPTH; ++i) {
            if (ave->ring[i].fence == fence && ave->ring[i].completed) {
                if (ave->ring[i].failed) {
                    return APPLE_MEDIA_ERR_HW_FAULT;
                }
                if (out_encoded_bytes != NULL) {
                    *out_encoded_bytes = ave->ring[i].encoded_bytes;
                }
                break;
            }
        }
        if (ave->last_failed_fence >= fence && ave->state == APPLE_AVE_STATE_FAULTED) {
            return APPLE_MEDIA_ERR_HW_FAULT;
        }
    }
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ave_watchdog_check(apple_ave_engine_t *ave, uint64_t now_ms)
{
    if (ave == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (ave->in_flight == 0u) {
        return APPLE_MEDIA_OK;
    }
    {
        const apple_ave_ring_entry_t *oldest = &ave->ring[ave->tail];
        if (oldest->active && now_ms >= oldest->submit_time_ms &&
            (now_ms - oldest->submit_time_ms) >= APPLE_AVE_WATCHDOG_MS) {
            return apple_ave_recover(ave);
        }
    }
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ave_recover(apple_ave_engine_t *ave)
{
    apple_media_status_t st;
    if (ave == NULL || ave->soc == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    ave->state = APPLE_AVE_STATE_RECOVERING;
    ave->watchdog_resets++;
    ave->consec_resets++;

    while (ave->in_flight > 0u) {
        apple_ave_ring_entry_t *e = &ave->ring[ave->tail];
        e->active    = false;
        e->failed    = true;
        e->completed = true;
        if (e->fence > ave->completed_fence) {
            ave->completed_fence = e->fence;
        }
        if (e->fence > ave->last_failed_fence) {
            ave->last_failed_fence = e->fence;
        }
        ave->tail = (ave->tail + 1u) % APPLE_AVE_RING_DEPTH;
        ave->in_flight--;
    }

    ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_MBOX, AVE_MBOX_CPU_CTRL, 0u);
    ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_CORE, AVE_CORE_REG_SOFT_RESET, 1u);
    ave_udelay(&ave->mmio, 10u);
    ave_mmio_w32(&ave->mmio, APPLE_MEDIA_BANK_AVE_CORE, AVE_CORE_REG_SOFT_RESET, 0u);
    ave->pending_irq_stat = 0u;
    ave->pending_rx_head  = 0u;
    ave->pending_rx_tail  = 0u;
    ave->pending_rx_count = 0u;

    st = apple_media_dart_flush_tlb(&ave->dart, 0u);
    if (st != APPLE_MEDIA_OK || ave->consec_resets >= APPLE_AVE_MAX_CONSEC_RESETS) {
        ave->state = APPLE_AVE_STATE_FAULTED;
        return APPLE_MEDIA_ERR_HW_FAULT;
    }

    ave->state = APPLE_AVE_STATE_POWERED;
    return APPLE_MEDIA_ERR_TIMEOUT;
}

/* ==========================================================================
 * 3. Apple AJP (`jpeg0` / `jpeg1`) Hardware JPEG Decoder Implementation
 * ========================================================================== */

apple_media_status_t apple_ajp_parse_jpeg_hdr(const uint8_t *buf,
                                              size_t len,
                                              ajp_jpeg_hdr_t *out_hdr)
{
    size_t pos = 2u;
    bool got_sof = false;
    bool got_sos = false;

    if (buf == NULL || len < 16u || out_hdr == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (buf[0] != 0xFFu || buf[1] != 0xD8u) {
        return APPLE_MEDIA_ERR_BITSTREAM; /* Missing SOI */
    }

    ave_memzero(out_hdr, sizeof(*out_hdr));

    while (pos + 2u <= len) {
        if (buf[pos] != 0xFFu) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        while (pos < len && buf[pos] == 0xFFu) {
            pos++;
        }
        if (pos >= len) {
            break;
        }
        uint8_t marker = buf[pos++];
        if (marker == 0xD9u) {
            break; /* EOI */
        }
        if (marker == 0x01u || (marker >= 0xD0u && marker <= 0xD7u)) {
            continue; /* Standalone markers */
        }
        if (pos + 2u > len) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }
        uint16_t seg_len = (uint16_t)(((uint16_t)buf[pos] << 8u) | (uint16_t)buf[pos + 1u]);
        if (seg_len < 2u || (pos + (size_t)seg_len) > len) {
            return APPLE_MEDIA_ERR_BITSTREAM;
        }

        if (marker == 0xC0u || marker == 0xC2u) { /* SOF0 (Baseline) or SOF2 (Progressive) */
            if (seg_len < 8u) {
                return APPLE_MEDIA_ERR_BITSTREAM;
            }
            out_hdr->progressive    = (marker == 0xC2u);
            out_hdr->precision      = buf[pos + 2u];
            out_hdr->height         = (uint16_t)(((uint16_t)buf[pos + 3u] << 8u) | (uint16_t)buf[pos + 4u]);
            out_hdr->width          = (uint16_t)(((uint16_t)buf[pos + 5u] << 8u) | (uint16_t)buf[pos + 6u]);
            out_hdr->num_components = buf[pos + 7u];
            if (out_hdr->precision != 8u || out_hdr->width == 0u || out_hdr->height == 0u ||
                (out_hdr->num_components != 1u && out_hdr->num_components != 3u)) {
                return APPLE_MEDIA_ERR_UNSUPPORTED;
            }
            if ((size_t)seg_len < (8u + (size_t)out_hdr->num_components * 3u)) {
                return APPLE_MEDIA_ERR_BITSTREAM;
            }
            if (out_hdr->num_components == 1u) {
                out_hdr->subsampling = AJP_SUBSAMPLE_400;
            } else {
                uint8_t y_sf  = buf[pos + 9u];
                uint8_t cb_sf = buf[pos + 12u];
                uint8_t cr_sf = buf[pos + 15u];
                if (cb_sf != 0x11u || cr_sf != 0x11u) {
                    return APPLE_MEDIA_ERR_UNSUPPORTED;
                }
                if (y_sf == 0x22u) {
                    out_hdr->subsampling = AJP_SUBSAMPLE_420;
                } else if (y_sf == 0x21u) {
                    out_hdr->subsampling = AJP_SUBSAMPLE_422;
                } else if (y_sf == 0x11u) {
                    out_hdr->subsampling = AJP_SUBSAMPLE_444;
                } else {
                    return APPLE_MEDIA_ERR_UNSUPPORTED;
                }
            }
            got_sof = true;
        } else if (marker == 0xDAu) { /* SOS */
            out_hdr->sos_offset = (uint32_t)(pos + (size_t)seg_len);
            got_sos = true;
            break;
        }
        pos += (size_t)seg_len;
    }

    if (!got_sof || !got_sos) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    if (out_hdr->progressive) {
        /* AJP hardware accelerates Baseline SOF0; Progressive SOF2 falls back to CPU */
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }
    out_hdr->valid = true;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ajp_init(apple_ajp_engine_t *ajp,
                                    const apple_media_soc_profile_t *soc,
                                    const apple_media_mmio_ops_t *mmio,
                                    uint64_t *pte0, size_t pte0_count, uint64_t l1_pa0,
                                    uint64_t *pte1, size_t pte1_count, uint64_t l1_pa1)
{
    apple_media_status_t st;
    if (ajp == NULL || soc == NULL || mmio == NULL || soc->ajp.unit_count == 0u ||
        soc->ajp.unit_count > 2u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }

    ave_memzero(ajp, sizeof(*ajp));
    ajp->soc        = soc;
    ajp->mmio       = *mmio;
    ajp->unit_count = soc->ajp.unit_count;
    ajp->next_fence = 1ULL;

    ajp->units[0].reg_bank  = APPLE_MEDIA_BANK_AJP0;
    ajp->units[0].dart_bank = APPLE_MEDIA_BANK_DART_AJP0;
    st = apple_media_dart_init(&ajp->units[0].dart, &soc->ajp.units[0].dart, mmio,
                               APPLE_MEDIA_BANK_DART_AJP0, pte0, pte0_count, l1_pa0);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }

    if (ajp->unit_count > 1u) {
        ajp->units[1].reg_bank  = APPLE_MEDIA_BANK_AJP1;
        ajp->units[1].dart_bank = APPLE_MEDIA_BANK_DART_AJP1;
        st = apple_media_dart_init(&ajp->units[1].dart, &soc->ajp.units[1].dart, mmio,
                                   APPLE_MEDIA_BANK_DART_AJP1, pte1, pte1_count, l1_pa1);
        if (st != APPLE_MEDIA_OK) {
            return st;
        }
    }
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ajp_power_on(apple_ajp_engine_t *ajp)
{
    apple_media_status_t st;
    if (ajp == NULL || ajp->soc == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    st = apple_media_pmgr_power_chain(&ajp->mmio, ajp->soc->ajp.pmgr,
                                      ajp->soc->ajp.pmgr_count, true);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }
    for (uint32_t i = 0u; i < ajp->unit_count; ++i) {
        st = apple_media_dart_enable_sid(&ajp->units[i].dart, 0u);
        if (st != APPLE_MEDIA_OK) {
            return st;
        }
        if (ave_mmio_r32(&ajp->mmio, ajp->units[i].reg_bank, AJP_REG_CTRL) == 0xFFFFFFFFu) {
            return APPLE_MEDIA_ERR_NO_HW;
        }
        ave_mmio_w32(&ajp->mmio, ajp->units[i].reg_bank, AJP_REG_CTRL, AJP_CTRL_RESET);
        ave_udelay(&ajp->mmio, 5u);
        ave_mmio_w32(&ajp->mmio, ajp->units[i].reg_bank, AJP_REG_CTRL, AJP_CTRL_ENABLE);
        ave_mmio_w32(&ajp->mmio, ajp->units[i].reg_bank, AJP_REG_IRQ_STAT,
                     AJP_IRQ_DONE | AJP_IRQ_ERR);
        ajp->units[i].pending_irq_stat = 0u;
        ave_mmio_w32(&ajp->mmio, ajp->units[i].reg_bank, AJP_REG_IRQ_MASK,
                     AJP_IRQ_DONE | AJP_IRQ_ERR);
    }
    ajp->powered = true;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ajp_power_off(apple_ajp_engine_t *ajp)
{
    if (ajp == NULL || ajp->soc == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < ajp->unit_count; ++i) {
        ave_mmio_w32(&ajp->mmio, ajp->units[i].reg_bank, AJP_REG_IRQ_MASK, 0u);
        ave_mmio_w32(&ajp->mmio, ajp->units[i].reg_bank, AJP_REG_IRQ_STAT,
                     AJP_IRQ_DONE | AJP_IRQ_ERR);
        ave_mmio_w32(&ajp->mmio, ajp->units[i].reg_bank, AJP_REG_CTRL, 0u);
        ajp->units[i].busy             = false;
        ajp->units[i].pending_irq_stat = 0u;
    }
    ajp->powered = false;
    return apple_media_pmgr_power_chain(&ajp->mmio, ajp->soc->ajp.pmgr,
                                        ajp->soc->ajp.pmgr_count, false);
}

apple_media_status_t apple_ajp_submit_decode(apple_ajp_engine_t *ajp,
                                             const ajp_jpeg_hdr_t *hdr,
                                             uint64_t src_iova,
                                             uint32_t src_len,
                                             uint64_t dst_y_iova,
                                             uint64_t dst_uv_iova,
                                             uint32_t dst_stride,
                                             uint32_t *out_unit_idx,
                                             uint64_t *out_fence)
{
    uint32_t chosen = ajp->unit_count;
    uint64_t fence;

    if (ajp == NULL || !ajp->powered || hdr == NULL || !hdr->valid ||
        src_iova == 0ULL || src_len < 16u || dst_y_iova == 0ULL ||
        out_unit_idx == NULL || out_fence == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if ((dst_stride & (APPLE_MEDIA_STRIDE_ALIGN - 1u)) != 0u || dst_stride < hdr->width) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }

    /* Round-robin across jpeg0 and jpeg1 */
    for (uint32_t attempt = 0u; attempt < ajp->unit_count; ++attempt) {
        uint32_t idx = (ajp->rr_cursor + attempt) % ajp->unit_count;
        if (!ajp->units[idx].busy) {
            chosen = idx;
            ajp->rr_cursor = (idx + 1u) % ajp->unit_count;
            break;
        }
    }
    if (chosen >= ajp->unit_count) {
        return APPLE_MEDIA_ERR_BUSY;
    }

    fence = ajp->next_fence++;
    {
        uint32_t bank = ajp->units[chosen].reg_bank;
        ave_mmio_w32(&ajp->mmio, bank, AJP_REG_SRC_IOVA_LO, (uint32_t)(src_iova & 0xFFFFFFFFULL));
        ave_mmio_w32(&ajp->mmio, bank, AJP_REG_SRC_IOVA_HI, (uint32_t)(src_iova >> 32u));
        ave_mmio_w32(&ajp->mmio, bank, AJP_REG_SRC_LEN, src_len);
        ave_mmio_w32(&ajp->mmio, bank, AJP_REG_DST_Y_LO, (uint32_t)(dst_y_iova & 0xFFFFFFFFULL));
        ave_mmio_w32(&ajp->mmio, bank, AJP_REG_DST_Y_HI, (uint32_t)(dst_y_iova >> 32u));
        ave_mmio_w32(&ajp->mmio, bank, AJP_REG_DST_UV_LO, (uint32_t)(dst_uv_iova & 0xFFFFFFFFULL));
        ave_mmio_w32(&ajp->mmio, bank, AJP_REG_DST_UV_HI, (uint32_t)(dst_uv_iova >> 32u));
        ave_mmio_w32(&ajp->mmio, bank, AJP_REG_DIMS_WH,
                     (uint32_t)hdr->width | ((uint32_t)hdr->height << 16u));
        ave_mmio_w32(&ajp->mmio, bank, AJP_REG_STRIDE_FMT,
                     (dst_stride & 0xFFFFu) | ((uint32_t)hdr->subsampling << 16u));
        ave_mmio_w32(&ajp->mmio, bank, AJP_REG_DOORBELL, 1u);
    }

    ajp->units[chosen].busy         = true;
    ajp->units[chosen].active_fence = fence;
    *out_unit_idx = chosen;
    *out_fence    = fence;
    return APPLE_MEDIA_OK;
}

bool apple_ajp_ack_and_mask_irq(apple_ajp_engine_t *ajp, uint32_t unit_idx)
{
    uint32_t reg_bank;
    uint32_t st;

    if (ajp == NULL || !ajp->powered || unit_idx >= ajp->unit_count) {
        return false;
    }
    reg_bank = ajp->units[unit_idx].reg_bank;
    st = ave_mmio_r32(&ajp->mmio, reg_bank, AJP_REG_IRQ_STAT);
    if (st == 0u || st == 0xFFFFFFFFu) {
        return false;
    }
    ave_mmio_w32(&ajp->mmio, reg_bank, AJP_REG_IRQ_MASK, 0u);
    ave_mmio_w32(&ajp->mmio, reg_bank, AJP_REG_IRQ_STAT, st);
    ajp->units[unit_idx].pending_irq_stat |= st;
    return true;
}

apple_media_status_t apple_ajp_handle_irq(apple_ajp_engine_t *ajp,
                                          uint32_t unit_idx,
                                          bool *out_completed)
{
    uint32_t hw_raw;
    uint32_t hw_st;
    uint32_t st;
    bool completed = false;
    apple_media_status_t ret = APPLE_MEDIA_OK;

    if (ajp == NULL || unit_idx >= ajp->unit_count) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    hw_raw = ave_mmio_r32(&ajp->mmio, ajp->units[unit_idx].reg_bank, AJP_REG_IRQ_STAT);
    hw_st  = (hw_raw != 0xFFFFFFFFu) ? hw_raw : 0u;
    if (hw_st != 0u) {
        ave_mmio_w32(&ajp->mmio, ajp->units[unit_idx].reg_bank, AJP_REG_IRQ_STAT, hw_st);
    }
    st = ajp->units[unit_idx].pending_irq_stat | hw_st;
    ajp->units[unit_idx].pending_irq_stat = 0u;
    if (st == 0u) {
        if (out_completed != NULL) {
            *out_completed = false;
        }
        return APPLE_MEDIA_OK;
    }
    ajp->irqs_serviced++;

    if ((st & AJP_IRQ_ERR) != 0u) {
        ajp->units[unit_idx].busy = false;
        ret = APPLE_MEDIA_ERR_HW_FAULT;
    } else if ((st & AJP_IRQ_DONE) != 0u && ajp->units[unit_idx].busy) {
        ajp->units[unit_idx].busy = false;
        ajp->units[unit_idx].frames_completed++;
        if (ajp->units[unit_idx].active_fence > ajp->completed_fence) {
            ajp->completed_fence = ajp->units[unit_idx].active_fence;
        }
        ajp->total_completed++;
        completed = true;
    }

    if (ajp->powered) {
        ave_mmio_w32(&ajp->mmio, ajp->units[unit_idx].reg_bank, AJP_REG_IRQ_MASK,
                     AJP_IRQ_DONE | AJP_IRQ_ERR);
    }
    if (out_completed != NULL) {
        *out_completed = completed;
    }
    return ret;
}

apple_media_status_t apple_ajp_check_fence(const apple_ajp_engine_t *ajp,
                                           uint64_t fence,
                                           bool *out_signaled)
{
    if (ajp == NULL || out_signaled == NULL || fence == 0ULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    *out_signaled = (ajp->completed_fence >= fence);
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_ajp_peek_next_unit(const apple_ajp_engine_t *ajp,
                                              uint32_t *out_unit_idx)
{
    if (ajp == NULL || out_unit_idx == NULL || !ajp->powered) {
        return APPLE_MEDIA_ERR_STATE;
    }
    for (uint32_t attempt = 0u; attempt < ajp->unit_count; ++attempt) {
        uint32_t idx = (ajp->rr_cursor + attempt) % ajp->unit_count;
        if (!ajp->units[idx].busy) {
            *out_unit_idx = idx;
            return APPLE_MEDIA_OK;
        }
    }
    return APPLE_MEDIA_ERR_BUSY;
}

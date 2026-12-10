/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_apr.c - Freestanding C11 Apple ProRes Accelerator (APR) Core
 *
 * Zero libc dependencies, zero FPU operations, strict bounds checking.
 */

#include "apple_apr.h"

static void apr_memzero(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static uint32_t apr_mmio_r32(const apple_media_mmio_ops_t *mmio, uint32_t bank, uint32_t off)
{
    if (mmio == NULL || mmio->read32 == NULL) {
        return 0u;
    }
    return mmio->read32(mmio->ctx, bank, off);
}

static void apr_mmio_w32(const apple_media_mmio_ops_t *mmio,
                         uint32_t bank,
                         uint32_t off,
                         uint32_t val)
{
    if (mmio != NULL && mmio->write32 != NULL) {
        mmio->write32(mmio->ctx, bank, off, val);
    }
}

static void apr_udelay(const apple_media_mmio_ops_t *mmio, uint32_t us)
{
    if (mmio != NULL && mmio->udelay != NULL) {
        mmio->udelay(mmio->ctx, us);
    }
}

static uint16_t apr_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8u) | (uint16_t)p[1]);
}

static uint32_t apr_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24u) |
           ((uint32_t)p[1] << 16u) |
           ((uint32_t)p[2] << 8u)  |
           (uint32_t)p[3];
}

apple_media_status_t apple_apr_parse_frame_hdr(const uint8_t *buf,
                                               size_t len,
                                               apr_prores_hdr_t *out_hdr)
{
    uint32_t frame_size;
    uint32_t magic;
    uint16_t hdr_size;
    uint16_t w;
    uint16_t h;
    uint8_t flags;
    uint8_t chroma;

    if (buf == NULL || out_hdr == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    apr_memzero(out_hdr, sizeof(*out_hdr));

    if (len < 28u) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    frame_size = apr_be32(buf);
    magic      = apr_be32(buf + 4u);
    if (magic != APR_FRAME_MAGIC) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }
    if (frame_size < 28u || (size_t)frame_size > len) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    hdr_size = apr_be16(buf + 8u);
    if (hdr_size < 20u || (uint32_t)hdr_size + 8u > frame_size) {
        return APPLE_MEDIA_ERR_BITSTREAM;
    }

    w      = apr_be16(buf + 16u);
    h      = apr_be16(buf + 18u);
    flags  = buf[20u];
    chroma = (uint8_t)((flags >> 6u) & 0x03u);

    if (w < 16u || w > 8192u || h < 16u || h > 4320u) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    if (chroma != APR_CHROMA_422 && chroma != APR_CHROMA_444) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }

    out_hdr->frame_size      = frame_size;
    out_hdr->header_size     = hdr_size;
    out_hdr->version         = apr_be16(buf + 10u);
    out_hdr->creator_id      = apr_be32(buf + 12u);
    out_hdr->width           = w;
    out_hdr->height          = h;
    out_hdr->chroma_format   = chroma;
    out_hdr->interlace_mode  = (uint8_t)((flags >> 2u) & 0x03u);
    out_hdr->alpha_type      = (uint8_t)(buf[25u] & 0x0Fu);
    out_hdr->color_primaries = buf[22u];
    out_hdr->transfer_char   = buf[23u];
    out_hdr->matrix_coeffs   = buf[24u];
    out_hdr->valid           = true;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_apr_init(apple_apr_engine_t *apr,
                                    const apple_media_soc_profile_t *soc,
                                    const apple_media_mmio_ops_t *mmio,
                                    uint64_t *pte_table,
                                    size_t pte_count,
                                    uint64_t l1_pa)
{
    if (apr == NULL || soc == NULL || mmio == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    apr_memzero(apr, sizeof(*apr));
    apr->soc        = soc;
    apr->mmio       = *mmio;
    apr->next_fence = 1ULL;

    if (!soc->apr.present || !soc->hw_prores) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }

    return apple_media_dart_init(&apr->dart, &soc->apr.dart, mmio,
                                 APPLE_MEDIA_BANK_DART_APR0,
                                 pte_table, pte_count, l1_pa);
}

apple_media_status_t apple_apr_power_on(apple_apr_engine_t *apr)
{
    apple_media_status_t st;
    if (apr == NULL || apr->soc == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (!apr->soc->apr.present || !apr->soc->hw_prores) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }

    st = apple_media_pmgr_power_chain(&apr->mmio, apr->soc->apr.pmgr,
                                      apr->soc->apr.pmgr_count, true);
    if (st != APPLE_MEDIA_OK) {
        return st;
    }

    for (uint32_t i = 0u; i < apr->soc->apr.dart.active_sid_count; ++i) {
        st = apple_media_dart_enable_sid(&apr->dart, apr->soc->apr.dart.active_sids[i]);
        if (st != APPLE_MEDIA_OK) {
            return st;
        }
    }

    if (apr_mmio_r32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_CTRL) == 0xFFFFFFFFu) {
        return APPLE_MEDIA_ERR_NO_HW;
    }
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_CTRL, APR_CTRL_RESET);
    apr_udelay(&apr->mmio, 5u);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_CTRL, APR_CTRL_ENABLE);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_IRQ_STAT, APR_IRQ_DONE | APR_IRQ_ERR);
    apr->pending_irq_stat = 0u;
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_IRQ_MASK,
                 APR_IRQ_DONE | APR_IRQ_ERR);
    apr->powered = true;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_apr_power_off(apple_apr_engine_t *apr)
{
    if (apr == NULL || apr->soc == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    apr->busy             = false;
    apr->powered          = false;
    apr->pending_irq_stat = 0u;
    if (!apr->soc->apr.present) {
        return APPLE_MEDIA_OK;
    }
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_IRQ_MASK, 0u);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_IRQ_STAT, APR_IRQ_DONE | APR_IRQ_ERR);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_CTRL, 0u);
    return apple_media_pmgr_power_chain(&apr->mmio, apr->soc->apr.pmgr,
                                        apr->soc->apr.pmgr_count, false);
}

apple_media_status_t apple_apr_submit_decode(apple_apr_engine_t *apr,
                                             const apr_prores_hdr_t *hdr,
                                             uint64_t src_iova,
                                             uint32_t src_len,
                                             uint64_t dst_y_iova,
                                             uint64_t dst_uv_iova,
                                             uint32_t dst_stride,
                                             uint64_t *out_fence)
{
    uint32_t mode = 0u;
    uint64_t fence;

    if (apr == NULL || apr->soc == NULL || hdr == NULL || !hdr->valid || out_fence == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (!apr->soc->apr.present || !apr->soc->hw_prores) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }
    if (!apr->powered) {
        return APPLE_MEDIA_ERR_STATE;
    }
    if (apr->busy) {
        return APPLE_MEDIA_ERR_BUSY;
    }
    if (src_iova == 0ULL || src_len < 28u || dst_y_iova == 0ULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if ((dst_stride & (APPLE_MEDIA_STRIDE_ALIGN - 1u)) != 0u || dst_stride < (uint32_t)hdr->width) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }

    if (hdr->chroma_format == APR_CHROMA_444) {
        mode |= APR_MODE_CHROMA_444;
    }
    if (hdr->alpha_type != 0u) {
        mode |= APR_MODE_ALPHA;
    }

    fence = apr->next_fence++;
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_MODE, mode);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DIMS_WH,
                 ((uint32_t)hdr->width & 0xFFFFu) | (((uint32_t)hdr->height & 0xFFFFu) << 16u));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_SRC_IOVA_LO,
                 (uint32_t)(src_iova & 0xFFFFFFFFULL));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_SRC_IOVA_HI,
                 (uint32_t)(src_iova >> 32u));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_SRC_LEN, src_len);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DST_Y_LO,
                 (uint32_t)(dst_y_iova & 0xFFFFFFFFULL));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DST_Y_HI,
                 (uint32_t)(dst_y_iova >> 32u));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DST_UV_LO,
                 (uint32_t)(dst_uv_iova & 0xFFFFFFFFULL));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DST_UV_HI,
                 (uint32_t)(dst_uv_iova >> 32u));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_STRIDE, dst_stride);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DOORBELL, 1u);

    apr->busy         = true;
    apr->active_fence = fence;
    apr->frames_submitted++;
    *out_fence = fence;
    return APPLE_MEDIA_OK;
}

apple_media_status_t apple_apr_submit_encode(apple_apr_engine_t *apr,
                                             uint32_t width,
                                             uint32_t height,
                                             apple_media_pixfmt_t pixfmt,
                                             uint32_t profile,
                                             uint64_t src_y_iova,
                                             uint64_t src_uv_iova,
                                             uint32_t src_stride,
                                             uint64_t dst_iova,
                                             uint32_t dst_max_bytes,
                                             uint64_t *out_fence)
{
    uint32_t min_stride;
    uint32_t mode;
    uint64_t fence;

    if (apr == NULL || apr->soc == NULL || out_fence == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (!apr->soc->apr.present || !apr->soc->hw_prores) {
        return APPLE_MEDIA_ERR_UNSUPPORTED;
    }
    if (!apr->powered) {
        return APPLE_MEDIA_ERR_STATE;
    }
    if (apr->busy) {
        return APPLE_MEDIA_ERR_BUSY;
    }
    if (width < 64u || height < 64u ||
        width > apr->soc->max_encode_width || height > apr->soc->max_encode_height) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }
    min_stride = apple_ave_align_stride(width, pixfmt);
    if (min_stride == 0u || (src_stride & (APPLE_MEDIA_STRIDE_ALIGN - 1u)) != 0u ||
        src_stride < min_stride) {
        return APPLE_MEDIA_ERR_MISALIGNED;
    }
    if (src_y_iova == 0ULL || dst_iova == 0ULL || dst_max_bytes < 1024u) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    if (profile > APR_PROFILE_4444_XQ) {
        return APPLE_MEDIA_ERR_OUT_OF_RANGE;
    }

    mode = APR_MODE_ENCODE | ((profile & 0x0Fu) << APR_MODE_PROFILE_SHIFT);
    if (pixfmt == APPLE_MEDIA_PIXFMT_BGRA8) {
        mode |= APR_MODE_CHROMA_444 | APR_MODE_ALPHA;
    }

    fence = apr->next_fence++;
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_MODE, mode);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DIMS_WH,
                 (width & 0xFFFFu) | ((height & 0xFFFFu) << 16u));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_SRC_IOVA_LO,
                 (uint32_t)(src_y_iova & 0xFFFFFFFFULL));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_SRC_IOVA_HI,
                 (uint32_t)(src_y_iova >> 32u));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DST_UV_LO,
                 (uint32_t)(src_uv_iova & 0xFFFFFFFFULL));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DST_UV_HI,
                 (uint32_t)(src_uv_iova >> 32u));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DST_Y_LO,
                 (uint32_t)(dst_iova & 0xFFFFFFFFULL));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DST_Y_HI,
                 (uint32_t)(dst_iova >> 32u));
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_SRC_LEN, dst_max_bytes);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_STRIDE, src_stride);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_DOORBELL, 1u);

    apr->busy         = true;
    apr->active_fence = fence;
    apr->frames_submitted++;
    *out_fence = fence;
    return APPLE_MEDIA_OK;
}

bool apple_apr_ack_and_mask_irq(apple_apr_engine_t *apr)
{
    uint32_t st;
    if (apr == NULL || !apr->powered) {
        return false;
    }
    st = apr_mmio_r32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_IRQ_STAT);
    if (st == 0u || st == 0xFFFFFFFFu) {
        return false;
    }
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_IRQ_MASK, 0u);
    apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_IRQ_STAT, st);
    apr->pending_irq_stat |= st;
    return true;
}

apple_media_status_t apple_apr_handle_irq(apple_apr_engine_t *apr, bool *out_completed)
{
    uint32_t hw_raw;
    uint32_t hw_st;
    uint32_t st;
    bool completed = false;
    apple_media_status_t ret = APPLE_MEDIA_OK;

    if (apr == NULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    hw_raw = apr_mmio_r32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_IRQ_STAT);
    hw_st  = (hw_raw != 0xFFFFFFFFu) ? hw_raw : 0u;
    if (hw_st != 0u) {
        apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_IRQ_STAT, hw_st);
    }
    st = apr->pending_irq_stat | hw_st;
    apr->pending_irq_stat = 0u;
    if (st == 0u) {
        if (out_completed != NULL) {
            *out_completed = false;
        }
        return APPLE_MEDIA_OK;
    }
    apr->irqs_serviced++;

    if ((st & APR_IRQ_ERR) != 0u) {
        apr->busy = false;
        ret = APPLE_MEDIA_ERR_HW_FAULT;
    } else if ((st & APR_IRQ_DONE) != 0u && apr->busy) {
        apr->busy           = false;
        apr->last_out_bytes = apr_mmio_r32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_OUT_BYTES);
        if (apr->active_fence > apr->completed_fence) {
            apr->completed_fence = apr->active_fence;
        }
        apr->frames_completed++;
        completed = true;
    }

    if (apr->powered) {
        apr_mmio_w32(&apr->mmio, APPLE_MEDIA_BANK_APR0, APR_REG_IRQ_MASK,
                     APR_IRQ_DONE | APR_IRQ_ERR);
    }
    if (out_completed != NULL) {
        *out_completed = completed;
    }
    return ret;
}

apple_media_status_t apple_apr_check_fence(const apple_apr_engine_t *apr,
                                           uint64_t fence,
                                           bool *out_signaled,
                                           uint32_t *out_bytes)
{
    if (apr == NULL || out_signaled == NULL || fence == 0ULL) {
        return APPLE_MEDIA_ERR_INVALID_ARG;
    }
    *out_signaled = (apr->completed_fence >= fence);
    if (out_bytes != NULL) {
        *out_bytes = (*out_signaled) ? apr->last_out_bytes : 0u;
    }
    return APPLE_MEDIA_OK;
}

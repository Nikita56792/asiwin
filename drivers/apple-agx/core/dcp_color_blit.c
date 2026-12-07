/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple DCP 10-bit Linear Shadow Framebuffer Blitter Implementation
 *
 * Uses ARM64 NEON SIMD (16 pixels / 64 bytes per iteration) when targeting
 * ARM64, with a clean freestanding scalar fallback.
 */

#include "dcp_color_blit.h"

#if defined(__ARM_NEON) && !defined(_MSC_VER) && !defined(_KERNEL_MODE) && !defined(AGX_NO_NEON)
#include <arm_neon.h>
#define DCP_USE_ARM_NEON 1
#elif (defined(__clang__) || defined(__GNUC__)) && !defined(_KERNEL_MODE) && !defined(AGX_NO_SIMD)
#define DCP_USE_CLANG_VEC 1
typedef uint32_t dcp_u32x4_t __attribute__((vector_size(16), aligned(4)));
#else
/* Kernel-mode & MSVC ARM64 fast path: 64-bit SWAR (8 pixels/iter, zero FP/NEON state) */
#define DCP_USE_SWAR64 1
#endif

#if defined(DCP_USE_ARM_NEON)

static inline uint32x4_t dcp_neon_x2r10g10b10_x4(uint32x4_t p,
                                                 uint32x4_t m_r8,
                                                 uint32x4_t m_r2,
                                                 uint32x4_t m_g8,
                                                 uint32x4_t m_g2,
                                                 uint32x4_t m_b8,
                                                 uint32x4_t m_b2) {
    uint32x4_t r = vorrq_u32(vshlq_n_u32(vandq_u32(p, m_r8), 6),
                             vshrq_n_u32(vandq_u32(p, m_r2), 2));
    uint32x4_t g = vorrq_u32(vshlq_n_u32(vandq_u32(p, m_g8), 4),
                             vshrq_n_u32(vandq_u32(p, m_g2), 4));
    uint32x4_t b = vorrq_u32(vshlq_n_u32(vandq_u32(p, m_b8), 2),
                             vshrq_n_u32(vandq_u32(p, m_b2), 6));
    return vorrq_u32(vorrq_u32(r, g), b);
}

static inline uint32x4_t dcp_neon_x2b10g10r10_x4(uint32x4_t p,
                                                 uint32x4_t m_r8,
                                                 uint32x4_t m_r2,
                                                 uint32x4_t m_g8,
                                                 uint32x4_t m_g2,
                                                 uint32x4_t m_b8,
                                                 uint32x4_t m_b2) {
    uint32x4_t b = vorrq_u32(vshlq_n_u32(vandq_u32(p, m_b8), 22),
                             vshlq_n_u32(vandq_u32(p, m_b2), 14));
    uint32x4_t g = vorrq_u32(vshlq_n_u32(vandq_u32(p, m_g8), 4),
                             vshrq_n_u32(vandq_u32(p, m_g2), 4));
    uint32x4_t r = vorrq_u32(vshrq_n_u32(vandq_u32(p, m_r8), 14),
                             vshrq_n_u32(vandq_u32(p, m_r2), 22));
    return vorrq_u32(vorrq_u32(b, g), r);
}

#elif defined(DCP_USE_CLANG_VEC)

static inline dcp_u32x4_t dcp_vec_x2r10g10b10_x4(dcp_u32x4_t p) {
    return ((p & 0x00FF0000u) << 6) | ((p & 0x00C00000u) >> 2) |
           ((p & 0x0000FF00u) << 4) | ((p & 0x0000C000u) >> 4) |
           ((p & 0x000000FFu) << 2) | ((p & 0x000000C0u) >> 6);
}

static inline dcp_u32x4_t dcp_vec_x2b10g10r10_x4(dcp_u32x4_t p) {
    return ((p & 0x000000FFu) << 22) | ((p & 0x000000C0u) << 14) |
           ((p & 0x0000FF00u) << 4)  | ((p & 0x0000C000u) >> 4)  |
           ((p & 0x00FF0000u) >> 14) | ((p & 0x00C00000u) >> 22);
}

#endif

void dcp_convert_row_bgra8_to_x2r10g10b10(const uint32_t *src,
                                          uint32_t *dst,
                                          uint32_t pixel_count) {
    uint32_t x = 0u;

#if defined(DCP_USE_ARM_NEON)
    const uint32x4_t m_r8 = vdupq_n_u32(0x00FF0000u);
    const uint32x4_t m_r2 = vdupq_n_u32(0x00C00000u);
    const uint32x4_t m_g8 = vdupq_n_u32(0x0000FF00u);
    const uint32x4_t m_g2 = vdupq_n_u32(0x0000C000u);
    const uint32x4_t m_b8 = vdupq_n_u32(0x000000FFu);
    const uint32x4_t m_b2 = vdupq_n_u32(0x000000C0u);

    for (; x + 16u <= pixel_count; x += 16u) {
        uint32x4_t p0 = vld1q_u32(src + x);
        uint32x4_t p1 = vld1q_u32(src + x + 4u);
        uint32x4_t p2 = vld1q_u32(src + x + 8u);
        uint32x4_t p3 = vld1q_u32(src + x + 12u);

        vst1q_u32(dst + x,       dcp_neon_x2r10g10b10_x4(p0, m_r8, m_r2, m_g8, m_g2, m_b8, m_b2));
        vst1q_u32(dst + x + 4u,  dcp_neon_x2r10g10b10_x4(p1, m_r8, m_r2, m_g8, m_g2, m_b8, m_b2));
        vst1q_u32(dst + x + 8u,  dcp_neon_x2r10g10b10_x4(p2, m_r8, m_r2, m_g8, m_g2, m_b8, m_b2));
        vst1q_u32(dst + x + 12u, dcp_neon_x2r10g10b10_x4(p3, m_r8, m_r2, m_g8, m_g2, m_b8, m_b2));
    }
    for (; x + 4u <= pixel_count; x += 4u) {
        uint32x4_t p0 = vld1q_u32(src + x);
        vst1q_u32(dst + x, dcp_neon_x2r10g10b10_x4(p0, m_r8, m_r2, m_g8, m_g2, m_b8, m_b2));
    }
#elif defined(DCP_USE_CLANG_VEC)
    for (; x + 16u <= pixel_count; x += 16u) {
        const dcp_u32x4_t *sv = (const dcp_u32x4_t *)(src + x);
        dcp_u32x4_t *dv = (dcp_u32x4_t *)(dst + x);
        dv[0] = dcp_vec_x2r10g10b10_x4(sv[0]);
        dv[1] = dcp_vec_x2r10g10b10_x4(sv[1]);
        dv[2] = dcp_vec_x2r10g10b10_x4(sv[2]);
        dv[3] = dcp_vec_x2r10g10b10_x4(sv[3]);
    }
    for (; x + 4u <= pixel_count; x += 4u) {
        const dcp_u32x4_t *sv = (const dcp_u32x4_t *)(src + x);
        dcp_u32x4_t *dv = (dcp_u32x4_t *)(dst + x);
        dv[0] = dcp_vec_x2r10g10b10_x4(sv[0]);
    }
#elif defined(DCP_USE_SWAR64)
    if (pixel_count >= 2u &&
        (((uintptr_t)src & 3u) == 0u) &&
        (((uintptr_t)dst & 3u) == 0u) &&
        (((uintptr_t)src & 7u) == ((uintptr_t)dst & 7u))) {
        if (((uintptr_t)src & 7u) != 0u) {
            dst[x] = dcp_bgra8_to_x2r10g10b10_pixel(src[x]);
            ++x;
        }
        for (; x + 8u <= pixel_count; x += 8u) {
            const uint64_t *s64 = (const uint64_t *)(const void *)(src + x);
            uint64_t *d64 = (uint64_t *)(void *)(dst + x);
            d64[0] = dcp_bgra8_to_x2r10g10b10_x2(s64[0]);
            d64[1] = dcp_bgra8_to_x2r10g10b10_x2(s64[1]);
            d64[2] = dcp_bgra8_to_x2r10g10b10_x2(s64[2]);
            d64[3] = dcp_bgra8_to_x2r10g10b10_x2(s64[3]);
        }
        for (; x + 2u <= pixel_count; x += 2u) {
            const uint64_t *s64 = (const uint64_t *)(const void *)(src + x);
            uint64_t *d64 = (uint64_t *)(void *)(dst + x);
            d64[0] = dcp_bgra8_to_x2r10g10b10_x2(s64[0]);
        }
    }
#endif

    for (; x < pixel_count; ++x) {
        dst[x] = dcp_bgra8_to_x2r10g10b10_pixel(src[x]);
    }
}

void dcp_convert_row_bgra8_to_x2b10g10r10(const uint32_t *src,
                                          uint32_t *dst,
                                          uint32_t pixel_count) {
    uint32_t x = 0u;

#if defined(DCP_USE_ARM_NEON)
    const uint32x4_t m_r8 = vdupq_n_u32(0x00FF0000u);
    const uint32x4_t m_r2 = vdupq_n_u32(0x00C00000u);
    const uint32x4_t m_g8 = vdupq_n_u32(0x0000FF00u);
    const uint32x4_t m_g2 = vdupq_n_u32(0x0000C000u);
    const uint32x4_t m_b8 = vdupq_n_u32(0x000000FFu);
    const uint32x4_t m_b2 = vdupq_n_u32(0x000000C0u);

    for (; x + 16u <= pixel_count; x += 16u) {
        uint32x4_t p0 = vld1q_u32(src + x);
        uint32x4_t p1 = vld1q_u32(src + x + 4u);
        uint32x4_t p2 = vld1q_u32(src + x + 8u);
        uint32x4_t p3 = vld1q_u32(src + x + 12u);

        vst1q_u32(dst + x,       dcp_neon_x2b10g10r10_x4(p0, m_r8, m_r2, m_g8, m_g2, m_b8, m_b2));
        vst1q_u32(dst + x + 4u,  dcp_neon_x2b10g10r10_x4(p1, m_r8, m_r2, m_g8, m_g2, m_b8, m_b2));
        vst1q_u32(dst + x + 8u,  dcp_neon_x2b10g10r10_x4(p2, m_r8, m_r2, m_g8, m_g2, m_b8, m_b2));
        vst1q_u32(dst + x + 12u, dcp_neon_x2b10g10r10_x4(p3, m_r8, m_r2, m_g8, m_g2, m_b8, m_b2));
    }
    for (; x + 4u <= pixel_count; x += 4u) {
        uint32x4_t p0 = vld1q_u32(src + x);
        vst1q_u32(dst + x, dcp_neon_x2b10g10r10_x4(p0, m_r8, m_r2, m_g8, m_g2, m_b8, m_b2));
    }
#elif defined(DCP_USE_CLANG_VEC)
    for (; x + 16u <= pixel_count; x += 16u) {
        const dcp_u32x4_t *sv = (const dcp_u32x4_t *)(src + x);
        dcp_u32x4_t *dv = (dcp_u32x4_t *)(dst + x);
        dv[0] = dcp_vec_x2b10g10r10_x4(sv[0]);
        dv[1] = dcp_vec_x2b10g10r10_x4(sv[1]);
        dv[2] = dcp_vec_x2b10g10r10_x4(sv[2]);
        dv[3] = dcp_vec_x2b10g10r10_x4(sv[3]);
    }
    for (; x + 4u <= pixel_count; x += 4u) {
        const dcp_u32x4_t *sv = (const dcp_u32x4_t *)(src + x);
        dcp_u32x4_t *dv = (dcp_u32x4_t *)(dst + x);
        dv[0] = dcp_vec_x2b10g10r10_x4(sv[0]);
    }
#elif defined(DCP_USE_SWAR64)
    if (pixel_count >= 2u &&
        (((uintptr_t)src & 3u) == 0u) &&
        (((uintptr_t)dst & 3u) == 0u) &&
        (((uintptr_t)src & 7u) == ((uintptr_t)dst & 7u))) {
        if (((uintptr_t)src & 7u) != 0u) {
            dst[x] = dcp_bgra8_to_x2b10g10r10_pixel(src[x]);
            ++x;
        }
        for (; x + 8u <= pixel_count; x += 8u) {
            const uint64_t *s64 = (const uint64_t *)(const void *)(src + x);
            uint64_t *d64 = (uint64_t *)(void *)(dst + x);
            d64[0] = dcp_bgra8_to_x2b10g10r10_x2(s64[0]);
            d64[1] = dcp_bgra8_to_x2b10g10r10_x2(s64[1]);
            d64[2] = dcp_bgra8_to_x2b10g10r10_x2(s64[2]);
            d64[3] = dcp_bgra8_to_x2b10g10r10_x2(s64[3]);
        }
        for (; x + 2u <= pixel_count; x += 2u) {
            const uint64_t *s64 = (const uint64_t *)(const void *)(src + x);
            uint64_t *d64 = (uint64_t *)(void *)(dst + x);
            d64[0] = dcp_bgra8_to_x2b10g10r10_x2(s64[0]);
        }
    }
#endif

    for (; x < pixel_count; ++x) {
        dst[x] = dcp_bgra8_to_x2b10g10r10_pixel(src[x]);
    }
}

void dcp_copy_row_bgra8(const uint32_t *src,
                        uint32_t *dst,
                        uint32_t pixel_count) {
    uint32_t x = 0u;
#if defined(DCP_USE_ARM_NEON)
    for (; x + 16u <= pixel_count; x += 16u) {
        uint32x4_t p0 = vld1q_u32(src + x);
        uint32x4_t p1 = vld1q_u32(src + x + 4u);
        uint32x4_t p2 = vld1q_u32(src + x + 8u);
        uint32x4_t p3 = vld1q_u32(src + x + 12u);
        vst1q_u32(dst + x,       p0);
        vst1q_u32(dst + x + 4u,  p1);
        vst1q_u32(dst + x + 8u,  p2);
        vst1q_u32(dst + x + 12u, p3);
    }
    for (; x + 4u <= pixel_count; x += 4u) {
        vst1q_u32(dst + x, vld1q_u32(src + x));
    }
#elif defined(DCP_USE_CLANG_VEC)
    for (; x + 16u <= pixel_count; x += 16u) {
        const dcp_u32x4_t *sv = (const dcp_u32x4_t *)(src + x);
        dcp_u32x4_t *dv = (dcp_u32x4_t *)(dst + x);
        dv[0] = sv[0];
        dv[1] = sv[1];
        dv[2] = sv[2];
        dv[3] = sv[3];
    }
    for (; x + 4u <= pixel_count; x += 4u) {
        const dcp_u32x4_t *sv = (const dcp_u32x4_t *)(src + x);
        dcp_u32x4_t *dv = (dcp_u32x4_t *)(dst + x);
        dv[0] = sv[0];
    }
#else
    if (pixel_count >= 2u &&
        (((uintptr_t)src & 3u) == 0u) &&
        (((uintptr_t)dst & 3u) == 0u) &&
        (((uintptr_t)src & 7u) == ((uintptr_t)dst & 7u))) {
        if (((uintptr_t)src & 7u) != 0u) {
            dst[x] = src[x];
            ++x;
        }
        for (; x + 8u <= pixel_count; x += 8u) {
            const uint64_t *s64 = (const uint64_t *)(const void *)(src + x);
            uint64_t *d64 = (uint64_t *)(void *)(dst + x);
            d64[0] = s64[0];
            d64[1] = s64[1];
            d64[2] = s64[2];
            d64[3] = s64[3];
        }
        for (; x + 2u <= pixel_count; x += 2u) {
            const uint64_t *s64 = (const uint64_t *)(const void *)(src + x);
            uint64_t *d64 = (uint64_t *)(void *)(dst + x);
            d64[0] = s64[0];
        }
    }
#endif
    for (; x < pixel_count; ++x) {
        dst[x] = src[x];
    }
}

static bool dcp_validate_surfaces(const dcp_surface_desc_t *src,
                                  const dcp_surface_desc_t *dst) {
    if (src == NULL || dst == NULL || src->base == NULL || dst->base == NULL) {
        return false;
    }
    if (src->format != DCP_FMT_B8G8R8X8) {
        return false;
    }
    if (dst->format != DCP_FMT_B8G8R8X8 &&
        dst->format != DCP_FMT_X2R10G10B10 &&
        dst->format != DCP_FMT_X2B10G10R10) {
        return false;
    }
    if (src->width == 0u || src->height == 0u ||
        dst->width == 0u || dst->height == 0u) {
        return false;
    }
    if (((uintptr_t)src->base & 3u) != 0u ||
        ((uintptr_t)dst->base & 3u) != 0u) {
        return false;
    }
    if ((src->stride_bytes & 3u) != 0u || (dst->stride_bytes & 3u) != 0u) {
        return false;
    }
    if ((uint64_t)src->stride_bytes < (uint64_t)src->width * 4ULL ||
        (uint64_t)dst->stride_bytes < (uint64_t)dst->width * 4ULL) {
        return false;
    }
    return true;
}

bool dcp_blit_bgra8_to_10bit_rect(const dcp_surface_desc_t *src,
                                  const dcp_surface_desc_t *dst,
                                  const dcp_rect_t *rect,
                                  dcp_blit_stats_t *stats) {
    if (!dcp_validate_surfaces(src, dst) || rect == NULL) {
        return false;
    }

    const uint32_t max_w = (src->width < dst->width) ? src->width : dst->width;
    const uint32_t max_h = (src->height < dst->height) ? src->height : dst->height;

    const uint32_t left   = (rect->left < max_w) ? rect->left : max_w;
    const uint32_t top    = (rect->top < max_h) ? rect->top : max_h;
    const uint32_t right  = (rect->right < max_w) ? rect->right : max_w;
    const uint32_t bottom = (rect->bottom < max_h) ? rect->bottom : max_h;

    if (left >= right || top >= bottom) {
        if (stats != NULL) {
            ++stats->rects_clipped_empty;
        }
        return true;
    }

    const uint32_t span_w = right - left;
    const uint32_t span_h = bottom - top;
    const uint8_t *src_bytes = (const uint8_t *)src->base +
                               (size_t)top * (size_t)src->stride_bytes +
                               (size_t)left * 4u;
    uint8_t *dst_bytes = (uint8_t *)dst->base +
                         (size_t)top * (size_t)dst->stride_bytes +
                         (size_t)left * 4u;

    if (dst->format == DCP_FMT_B8G8R8X8) {
        for (uint32_t y = 0u; y < span_h; ++y) {
            dcp_copy_row_bgra8(
                (const uint32_t *)(const void *)src_bytes,
                (uint32_t *)(void *)dst_bytes,
                span_w);
            src_bytes += src->stride_bytes;
            dst_bytes += dst->stride_bytes;
        }
    } else if (dst->format == DCP_FMT_X2R10G10B10) {
        for (uint32_t y = 0u; y < span_h; ++y) {
            dcp_convert_row_bgra8_to_x2r10g10b10(
                (const uint32_t *)(const void *)src_bytes,
                (uint32_t *)(void *)dst_bytes,
                span_w);
            src_bytes += src->stride_bytes;
            dst_bytes += dst->stride_bytes;
        }
    } else {
        for (uint32_t y = 0u; y < span_h; ++y) {
            dcp_convert_row_bgra8_to_x2b10g10r10(
                (const uint32_t *)(const void *)src_bytes,
                (uint32_t *)(void *)dst_bytes,
                span_w);
            src_bytes += src->stride_bytes;
            dst_bytes += dst->stride_bytes;
        }
    }

    if (stats != NULL) {
        const uint64_t pixels = (uint64_t)span_w * (uint64_t)span_h;
        ++stats->rects_processed;
        stats->pixels_blitted += pixels;
        stats->bytes_written  += pixels * 4ULL;
    }
    return true;
}

bool dcp_blit_bgra8_to_10bit_rects(const dcp_surface_desc_t *src,
                                   const dcp_surface_desc_t *dst,
                                   const dcp_rect_t *rects,
                                   uint32_t rect_count,
                                   dcp_blit_stats_t *stats) {
    if (!dcp_validate_surfaces(src, dst)) {
        return false;
    }
    if (rect_count == 0u) {
        return true;
    }
    if (rects == NULL) {
        return false;
    }
    for (uint32_t i = 0u; i < rect_count; ++i) {
        if (!dcp_blit_bgra8_to_10bit_rect(src, dst, &rects[i], stats)) {
            return false;
        }
    }
    return true;
}

bool dcp_move_rect_inplace(const dcp_surface_desc_t *surf,
                           const dcp_move_rect_t *move,
                           dcp_blit_stats_t *stats) {
    if (surf == NULL || surf->base == NULL || move == NULL) {
        return false;
    }
    if (surf->width == 0u || surf->height == 0u ||
        ((uintptr_t)surf->base & 3u) != 0u ||
        (surf->stride_bytes & 3u) != 0u ||
        (uint64_t)surf->stride_bytes < (uint64_t)surf->width * 4ULL) {
        return false;
    }

    if (move->dst.left >= move->dst.right || move->dst.top >= move->dst.bottom ||
        move->dst.left >= surf->width || move->dst.top >= surf->height ||
        move->src_x >= surf->width || move->src_y >= surf->height) {
        if (stats != NULL) {
            ++stats->rects_clipped_empty;
        }
        return true;
    }

    const uint32_t dst_right  = (move->dst.right < surf->width) ? move->dst.right : surf->width;
    const uint32_t dst_bottom = (move->dst.bottom < surf->height) ? move->dst.bottom : surf->height;
    uint32_t span_w = dst_right - move->dst.left;
    uint32_t span_h = dst_bottom - move->dst.top;

    if (span_w > surf->width - move->src_x) {
        span_w = surf->width - move->src_x;
    }
    if (span_h > surf->height - move->src_y) {
        span_h = surf->height - move->src_y;
    }
    if (span_w == 0u || span_h == 0u) {
        if (stats != NULL) {
            ++stats->rects_clipped_empty;
        }
        return true;
    }

    /* No-op self-move */
    if (move->src_x == move->dst.left && move->src_y == move->dst.top) {
        if (stats != NULL) {
            ++stats->moves_processed;
        }
        return true;
    }

    uint8_t *base = (uint8_t *)surf->base;
    const bool copy_bottom_up = (move->dst.top > move->src_y);
    const bool copy_right_to_left =
        (move->dst.top == move->src_y) && (move->dst.left > move->src_x);

    for (uint32_t row_idx = 0u; row_idx < span_h; ++row_idx) {
        const uint32_t y_off = copy_bottom_up ? (span_h - 1u - row_idx) : row_idx;
        const uint32_t sy = move->src_y + y_off;
        const uint32_t dy = move->dst.top + y_off;

        const uint32_t *src_row = (const uint32_t *)(const void *)(
            base + (size_t)sy * (size_t)surf->stride_bytes + (size_t)move->src_x * 4u);
        uint32_t *dst_row = (uint32_t *)(void *)(
            base + (size_t)dy * (size_t)surf->stride_bytes + (size_t)move->dst.left * 4u);

        if (copy_right_to_left) {
            for (uint32_t x = span_w; x > 0u; --x) {
                dst_row[x - 1u] = src_row[x - 1u];
            }
        } else {
            dcp_copy_row_bgra8(src_row, dst_row, span_w);
        }
    }

    if (stats != NULL) {
        const uint64_t pixels = (uint64_t)span_w * (uint64_t)span_h;
        ++stats->moves_processed;
        ++stats->rects_processed;
        stats->pixels_blitted += pixels;
        stats->bytes_written  += pixels * 4ULL;
    }
    return true;
}

static bool dcp_rect_contained_in_moves(const dcp_rect_t *r,
                                        const dcp_move_rect_t *moves,
                                        uint32_t move_count) {
    if (r == NULL || moves == NULL || move_count == 0u) {
        return false;
    }
    for (uint32_t i = 0u; i < move_count; ++i) {
        const dcp_rect_t *m = &moves[i].dst;
        if (m->left <= r->left && m->top <= r->top &&
            m->right >= r->right && m->bottom >= r->bottom) {
            return true;
        }
    }
    return false;
}

bool dcp_blit_present_moves_and_dirty(const dcp_surface_desc_t *src,
                                      const dcp_surface_desc_t *dst,
                                      const dcp_move_rect_t *moves,
                                      uint32_t move_count,
                                      const dcp_rect_t *dirty_rects,
                                      uint32_t dirty_count,
                                      dcp_blit_stats_t *stats) {
    if (move_count > 0u && moves == NULL) {
        return false;
    }
    if (dirty_count > 0u && dirty_rects == NULL) {
        return false;
    }

    const bool same_surface = (src != NULL && dst != NULL && src->base == dst->base &&
                               src->format == dst->format);
    if (!same_surface && !dcp_validate_surfaces(src, dst)) {
        return false;
    }
    if (same_surface && (src->base == NULL || src->width == 0u || src->height == 0u)) {
        return false;
    }

    /* Full-frame present only when neither moves nor dirty rects were supplied */
    if (move_count == 0u && dirty_count == 0u) {
        if (same_surface) {
            return true;
        }
        dcp_rect_t full;
        full.left   = 0u;
        full.top    = 0u;
        full.right  = (src->width < dst->width) ? src->width : dst->width;
        full.bottom = (src->height < dst->height) ? src->height : dst->height;
        return dcp_blit_bgra8_to_10bit_rect(src, dst, &full, stats);
    }

    /* 1. Execute move rects FIRST (WDDM PresentDisplayOnly ordering contract) */
    for (uint32_t i = 0u; i < move_count; ++i) {
        if (same_surface) {
            if (!dcp_move_rect_inplace(dst, &moves[i], stats)) {
                return false;
            }
        } else {
            /* Cached WB src -> WC DCP dst: blit DestRect directly (zero WC read-back) */
            if (!dcp_blit_bgra8_to_10bit_rect(src, dst, &moves[i].dst, stats)) {
                return false;
            }
            if (stats != NULL) {
                ++stats->moves_processed;
            }
        }
    }

    /* 2. Execute dirty rects SECOND (deduplicate rects already covered by moves on WB->WC) */
    for (uint32_t i = 0u; i < dirty_count; ++i) {
        if (!same_surface && move_count > 0u &&
            dcp_rect_contained_in_moves(&dirty_rects[i], moves, move_count)) {
            if (stats != NULL) {
                ++stats->rects_deduplicated;
            }
            continue;
        }
        if (!same_surface) {
            if (!dcp_blit_bgra8_to_10bit_rect(src, dst, &dirty_rects[i], stats)) {
                return false;
            }
        }
    }

    return true;
}

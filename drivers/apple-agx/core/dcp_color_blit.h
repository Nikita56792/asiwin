/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple DCP 10-bit Linear Shadow Framebuffer Blitter
 *
 * Solves WatariBoot F-44 (wrong colors when Windows/UEFI draws 8-bit B8G8R8X8
 * pixels directly into an Apple DCP 10-bit X2R10G10B10 panel framebuffer).
 *
 * Supports dirty-rect partial presentation, out-of-bounds rect clamping,
 * arbitrary row strides, X2R10G10B10 & X2B10G10R10 targets, and ARM64 NEON
 * SIMD acceleration.
 *
 * Freestanding C11.
 */

#ifndef APPLE_AGX_DCP_COLOR_BLIT_H_
#define APPLE_AGX_DCP_COLOR_BLIT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum dcp_pixel_format {
    DCP_FMT_B8G8R8X8    = 0u, /* Windows WDDM/GOP 8-bit BGRA/BGRX (0xXXRRGGBB) */
    DCP_FMT_X2R10G10B10 = 1u, /* Apple DCP native 10-bit (R[29:20] G[19:10] B[9:0]) */
    DCP_FMT_X2B10G10R10 = 2u  /* Swapped 10-bit (B[29:20] G[19:10] R[9:0]) */
} dcp_pixel_format_t;

typedef struct dcp_rect {
    uint32_t left;
    uint32_t top;
    uint32_t right;
    uint32_t bottom;
} dcp_rect_t;

typedef struct dcp_move_rect {
    uint32_t   src_x;
    uint32_t   src_y;
    dcp_rect_t dst;
} dcp_move_rect_t;

typedef struct dcp_surface_desc {
    void              *base;
    uint32_t           width;
    uint32_t           height;
    uint32_t           stride_bytes;
    dcp_pixel_format_t format;
} dcp_surface_desc_t;

typedef struct dcp_blit_stats {
    uint32_t rects_processed;
    uint32_t rects_clipped_empty;
    uint32_t moves_processed;
    uint32_t rects_deduplicated;
    uint64_t pixels_blitted;
    uint64_t bytes_written;
} dcp_blit_stats_t;

/* Exact 8-bit [0..255] -> 10-bit [0..1023] expansion via bit replication */
static inline uint32_t dcp_expand_8_to_10(uint32_t c8) {
    return ((c8 & 0xFFu) << 2) | ((c8 & 0xFFu) >> 6);
}

/* Single-pixel scalar helpers (matches WatariBoot run-fb.sh bit masks) */
static inline uint32_t dcp_bgra8_to_x2r10g10b10_pixel(uint32_t bgra) {
    return ((bgra & 0x00FF0000u) << 6) | ((bgra & 0x00C00000u) >> 2) |
           ((bgra & 0x0000FF00u) << 4) | ((bgra & 0x0000C000u) >> 4) |
           ((bgra & 0x000000FFu) << 2) | ((bgra & 0x000000C0u) >> 6);
}

static inline uint32_t dcp_bgra8_to_x2b10g10r10_pixel(uint32_t bgra) {
    return ((bgra & 0x000000FFu) << 22) | ((bgra & 0x000000C0u) << 14) |
           ((bgra & 0x0000FF00u) << 4)  | ((bgra & 0x0000C000u) >> 4)  |
           ((bgra & 0x00FF0000u) >> 14) | ((bgra & 0x00C00000u) >> 22);
}

/* Single-pixel 64-bit SWAR helpers (2 pixels in parallel, IRQL-safe on MSVC ARM64) */
static inline uint64_t dcp_bgra8_to_x2r10g10b10_x2(uint64_t p2) {
    return ((p2 & 0x00FF000000FF0000ULL) << 6) | ((p2 & 0x00C0000000C00000ULL) >> 2) |
           ((p2 & 0x0000FF000000FF00ULL) << 4) | ((p2 & 0x0000C0000000C000ULL) >> 4) |
           ((p2 & 0x000000FF000000FFULL) << 2) | ((p2 & 0x000000C0000000C0ULL) >> 6);
}

static inline uint64_t dcp_bgra8_to_x2b10g10r10_x2(uint64_t p2) {
    return ((p2 & 0x000000FF000000FFULL) << 22) | ((p2 & 0x000000C0000000C0ULL) << 14) |
           ((p2 & 0x0000FF000000FF00ULL) << 4)  | ((p2 & 0x0000C0000000C000ULL) >> 4)  |
           ((p2 & 0x00FF000000FF0000ULL) >> 14) | ((p2 & 0x00C0000000C00000ULL) >> 22);
}

/* Convert one contiguous scanline of `pixel_count` BGRA8 pixels to 10-bit or passthrough BGRA8 */
void dcp_convert_row_bgra8_to_x2r10g10b10(const uint32_t *src,
                                          uint32_t *dst,
                                          uint32_t pixel_count);

void dcp_convert_row_bgra8_to_x2b10g10r10(const uint32_t *src,
                                          uint32_t *dst,
                                          uint32_t pixel_count);

void dcp_copy_row_bgra8(const uint32_t *src,
                        uint32_t *dst,
                        uint32_t pixel_count);

/* Blit one dirty rectangle (clamped to min(src, dst) bounds) */
bool dcp_blit_bgra8_to_10bit_rect(const dcp_surface_desc_t *src,
                                  const dcp_surface_desc_t *dst,
                                  const dcp_rect_t *rect,
                                  dcp_blit_stats_t *stats);

/* Blit an array of dirty rectangles (WDDM PresentDisplayOnly path) */
bool dcp_blit_bgra8_to_10bit_rects(const dcp_surface_desc_t *src,
                                   const dcp_surface_desc_t *dst,
                                   const dcp_rect_t *rects,
                                   uint32_t rect_count,
                                   dcp_blit_stats_t *stats);

/*
 * Overlap-safe in-place surface scroll / window-drag move blit (same surface).
 * Handles overlapping vertical (top-down vs bottom-up) and horizontal
 * (left-to-right vs right-to-left) moves safely.
 */
bool dcp_move_rect_inplace(const dcp_surface_desc_t *surf,
                           const dcp_move_rect_t *move,
                           dcp_blit_stats_t *stats);

/*
 * Full WDDM PresentDisplayOnly presentation helper:
 * Processes `moves` FIRST, then `dirty_rects`, deduplicating dirty rects
 * already fully covered by a moved destination rect when `src != dst` (where
 * the cached desktop `src` already holds final pixels and `dst` is WC VRAM).
 * Falls back to full-frame blit only when both counts are zero.
 */
bool dcp_blit_present_moves_and_dirty(const dcp_surface_desc_t *src,
                                      const dcp_surface_desc_t *dst,
                                      const dcp_move_rect_t *moves,
                                      uint32_t move_count,
                                      const dcp_rect_t *dirty_rects,
                                      uint32_t dirty_count,
                                      dcp_blit_stats_t *stats);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_DCP_COLOR_BLIT_H_ */

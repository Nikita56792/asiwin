/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX Retina Display 128-Byte EDID v1.4 Generator & Validator
 *
 * Generates VESA E-EDID Release A Rev 2 (v1.4) base blocks for built-in Apple
 * Silicon Retina eDP/DCP panels so Windows 11 DMM & Display Scaling compute
 * accurate physical PPI (~224 PPI -> automatic 200% Retina DPI scaling) and
 * native preferred timings:
 *  - 13.6" MacBook Air M2 (J413): 2560x1664 @ 60 Hz, 294x191 mm (29x19 cm)
 *  - 15.3" MacBook Air M2 (J415): 2880x1864 @ 60 Hz, 330x214 mm (33x21 cm)
 *  - 16.2" MacBook Pro XDR:       3456x2234 @ 60 Hz, 345x223 mm (35x22 cm)
 *  - Dynamic fallback for any valid panel resolution (640..4095 x 480..4095)
 *
 * Freestanding C11 (zero FPU, zero libc dependencies).
 */

#ifndef APPLE_AGX_EDID_H_
#define APPLE_AGX_EDID_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_EDID_BLOCK_SIZE         128u
#define AGX_EDID_VERSION            1u
#define AGX_EDID_REVISION           4u

/* Standard CVT-RB blanking used consistently across EDID DTD & WDDM DMM modes */
#define AGX_PANEL_DEFAULT_WIDTH     2560u
#define AGX_PANEL_DEFAULT_HEIGHT    1664u
#define AGX_PANEL_DEFAULT_STRIDE    (AGX_PANEL_DEFAULT_WIDTH * 4u)
#define AGX_PANEL_DEFAULT_HZ        60u
#define AGX_PANEL_HBLANK_PX         160u
#define AGX_PANEL_HSYNC_OFFSET_PX   48u
#define AGX_PANEL_HSYNC_PULSE_PX    32u
#define AGX_PANEL_VBLANK_LINES      64u
#define AGX_PANEL_VSYNC_OFFSET      8u
#define AGX_PANEL_VSYNC_PULSE       8u

/* Apple Inc. EDID PNP Manufacturer ID ("APP" = 0x0610 big-endian) */
#define AGX_EDID_MFG_APPLE_HI       0x06u
#define AGX_EDID_MFG_APPLE_LO       0x10u

typedef struct agx_edid_parsed {
    uint8_t  version;
    uint8_t  revision;
    uint16_t mfg_id_be;
    uint16_t product_code;
    uint8_t  h_size_cm;
    uint8_t  v_size_cm;
    uint16_t h_active;
    uint16_t h_blank;
    uint16_t v_active;
    uint16_t v_blank;
    uint16_t h_size_mm;
    uint16_t v_size_mm;
    uint32_t pixel_clock_hz;
    uint32_t refresh_hz;
    uint32_t ppi_x;
    uint32_t ppi_y;
    uint8_t  extension_count;
    uint8_t  checksum;
} agx_edid_parsed_t;

/*
 * Generate a checksum-verified 128-byte EDID v1.4 base block for the active
 * Apple Silicon Retina panel geometry (width x height @ refresh_hz).
 * Returns true on success and writes exactly 128 bytes to out_edid.
 */
bool agx_edid_build_retina(uint32_t width,
                           uint32_t height,
                           uint32_t refresh_hz,
                           uint8_t out_edid[AGX_EDID_BLOCK_SIZE]);

/*
 * Generate a checksum-verified 128-byte EDID v1.4 base block for an external
 * DisplayPort or HDMI monitor attached to DCPext (ext_index 0..2).
 * Fails closed (returns false) on out-of-range dimensions or refresh rate.
 * Advertises 10-bit color depth when hdr_10bit is true and VRR range in 0xFD.
 */
bool agx_edid_build_external(uint32_t ext_index,
                             uint32_t width,
                             uint32_t height,
                             uint32_t refresh_hz,
                             uint32_t min_vrr_hz,
                             bool is_hdmi,
                             bool hdr_10bit,
                             uint8_t out_edid[AGX_EDID_BLOCK_SIZE]);

/* Verify EDID v1 header magic (00 FF FF FF FF FF FF 00) */
bool agx_edid_header_valid(const uint8_t edid[AGX_EDID_BLOCK_SIZE]);

/* Verify EDID 128-byte modular checksum (sum mod 256 == 0) */
bool agx_edid_checksum_valid(const uint8_t edid[AGX_EDID_BLOCK_SIZE]);

/* Full validation & decode of a 128-byte EDID v1.4 block */
bool agx_edid_validate(const uint8_t edid[AGX_EDID_BLOCK_SIZE],
                       agx_edid_parsed_t *out_parsed);

/* Extract Display Range Limits (tag 0xFD) vertical refresh min/max Hz */
bool agx_edid_extract_vrr_range(const uint8_t edid[AGX_EDID_BLOCK_SIZE],
                                uint32_t *out_min_hz,
                                uint32_t *out_max_hz);

/* Decode digital color bit depth from EDID 1.4 byte 20 (returns 6/8/10/12/14/16 or 0) */
uint8_t agx_edid_get_color_depth_bits(const uint8_t edid[AGX_EDID_BLOCK_SIZE]);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_AGX_EDID_H_ */

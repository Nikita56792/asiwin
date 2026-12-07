/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX Retina Display 128-Byte EDID v1.4 Generator & Validator
 *
 * Freestanding C11 (zero FPU, zero libc dependencies).
 */

#include "agx_edid.h"

typedef struct agx_std_timing_entry {
    uint16_t width;
    uint16_t height;
    uint8_t  byte0; /* (width / 8) - 31 */
    uint8_t  byte1; /* (00b = 16:10 in EDID 1.4) | (60 - 60) = 0x00 */
} agx_std_timing_entry_t;

/* Clean 16:10 scaled modes matching AgxKmdodRecommendMonitorModes */
static const agx_std_timing_entry_t k_agx_std_timings_16_10[4] = {
    { 1920u, 1200u, 0xD1u, 0x00u }, /* (1920/8)-31 = 209 = 0xD1, 16:10 @ 60 Hz */
    { 1680u, 1050u, 0xB3u, 0x00u }, /* (1680/8)-31 = 179 = 0xB3, 16:10 @ 60 Hz */
    { 1440u,  900u, 0x95u, 0x00u }, /* (1440/8)-31 = 149 = 0x95, 16:10 @ 60 Hz */
    { 1280u,  800u, 0x81u, 0x00u }  /* (1280/8)-31 = 129 = 0x81, 16:10 @ 60 Hz */
};

static void agx_edid_zero(uint8_t *dst, size_t n) {
    for (size_t i = 0u; i < n; ++i) {
        dst[i] = 0u;
    }
}

bool agx_edid_header_valid(const uint8_t edid[AGX_EDID_BLOCK_SIZE]) {
    static const uint8_t k_hdr[8] = {
        0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u
    };
    if (edid == NULL) {
        return false;
    }
    for (size_t i = 0u; i < 8u; ++i) {
        if (edid[i] != k_hdr[i]) {
            return false;
        }
    }
    return true;
}

bool agx_edid_checksum_valid(const uint8_t edid[AGX_EDID_BLOCK_SIZE]) {
    if (edid == NULL) {
        return false;
    }
    uint32_t sum = 0u;
    for (size_t i = 0u; i < AGX_EDID_BLOCK_SIZE; ++i) {
        sum += (uint32_t)edid[i];
    }
    return (sum & 0xFFu) == 0u;
}

bool agx_edid_build_retina(uint32_t width,
                           uint32_t height,
                           uint32_t refresh_hz,
                           uint8_t out_edid[AGX_EDID_BLOCK_SIZE]) {
    if (out_edid == NULL) {
        return false;
    }

    /* Fall back to 13.6" MacBook Air M2 native panel if invalid geometry passed */
    if (width < 640u || width > 4095u || height < 480u || height > 4095u) {
        width  = AGX_PANEL_DEFAULT_WIDTH;
        height = AGX_PANEL_DEFAULT_HEIGHT;
    }
    if (refresh_hz < 24u || refresh_hz > 120u) {
        refresh_hz = AGX_PANEL_DEFAULT_HZ;
    }

    /* Select exact physical dimensions & Apple product code for known Retina panels */
    uint16_t product_code = 0xA051u;
    uint16_t h_mm         = 294u;
    uint16_t v_mm         = 191u;
    uint8_t  h_cm         = 29u;
    uint8_t  v_cm         = 19u;

    if (width == 2560u && height == 1664u) {
        /* 13.6" MacBook Air M2 (J413): 294x191 mm (29x19 cm), ~224 PPI -> 200% Windows DPI */
        product_code = 0xA051u;
        h_mm = 294u;
        v_mm = 191u;
        h_cm = 29u;
        v_cm = 19u;
    } else if (width == 2880u && height == 1864u) {
        /* 15.3" MacBook Air M2 (J415): 330x214 mm (33x21 cm), ~224 PPI -> 200% Windows DPI */
        product_code = 0xA052u;
        h_mm = 330u;
        v_mm = 214u;
        h_cm = 33u;
        v_cm = 21u;
    } else if (width == 3456u && height == 2234u) {
        /* 16.2" MacBook Pro Liquid Retina XDR: 345x223 mm (35x22 cm), ~254 PPI */
        product_code = 0xA053u;
        h_mm = 345u;
        v_mm = 223u;
        h_cm = 35u;
        v_cm = 22u;
    } else if (width == 3024u && height == 1964u) {
        /* 14.2" MacBook Pro Liquid Retina XDR: 302x196 mm (30x20 cm), ~254 PPI */
        product_code = 0xA054u;
        h_mm = 302u;
        v_mm = 196u;
        h_cm = 30u;
        v_cm = 20u;
    } else {
        /* Dynamic Retina panel fallback targeting 224 PPI (pure integer math) */
        product_code = 0xA050u;
        uint32_t calc_h_mm = (width * 254u + 1120u) / 2240u;
        uint32_t calc_v_mm = (height * 254u + 1120u) / 2240u;
        if (calc_h_mm < 100u) {
            calc_h_mm = 100u;
        } else if (calc_h_mm > 4095u) {
            calc_h_mm = 4095u;
        }
        if (calc_v_mm < 60u) {
            calc_v_mm = 60u;
        } else if (calc_v_mm > 4095u) {
            calc_v_mm = 4095u;
        }
        h_mm = (uint16_t)calc_h_mm;
        v_mm = (uint16_t)calc_v_mm;
        uint32_t calc_h_cm = (calc_h_mm + 5u) / 10u;
        uint32_t calc_v_cm = (calc_v_mm + 5u) / 10u;
        h_cm = (uint8_t)((calc_h_cm > 255u) ? 255u : ((calc_h_cm == 0u) ? 1u : calc_h_cm));
        v_cm = (uint8_t)((calc_v_cm > 255u) ? 255u : ((calc_v_cm == 0u) ? 1u : calc_v_cm));
    }

    agx_edid_zero(out_edid, AGX_EDID_BLOCK_SIZE);

    /* Bytes 0..7: Fixed VESA EDID 1.x header */
    out_edid[0] = 0x00u;
    out_edid[1] = 0xFFu;
    out_edid[2] = 0xFFu;
    out_edid[3] = 0xFFu;
    out_edid[4] = 0xFFu;
    out_edid[5] = 0xFFu;
    out_edid[6] = 0xFFu;
    out_edid[7] = 0x00u;

    /* Bytes 8..17: Vendor ("APP"), Product Code, Serial, Manufacture Date */
    out_edid[8]  = AGX_EDID_MFG_APPLE_HI;
    out_edid[9]  = AGX_EDID_MFG_APPLE_LO;
    out_edid[10] = (uint8_t)(product_code & 0xFFu);
    out_edid[11] = (uint8_t)((product_code >> 8u) & 0xFFu);
    out_edid[12] = 0x01u; /* Serial #1 (LE32) */
    out_edid[13] = 0x00u;
    out_edid[14] = 0x00u;
    out_edid[15] = 0x00u;
    out_edid[16] = 24u;   /* Week 24 */
    out_edid[17] = 32u;   /* Year 2022 (1990 + 32) */

    /* Bytes 18..19: EDID Structure Version 1.4 */
    out_edid[18] = AGX_EDID_VERSION;
    out_edid[19] = AGX_EDID_REVISION;

    /* Bytes 20..24: Basic Display Parameters & Features */
    out_edid[20] = 0xA5u; /* Digital (bit 7), 8-bit color (010), DisplayPort/eDP (101) */
    out_edid[21] = h_cm;  /* Horizontal screen size (cm) */
    out_edid[22] = v_cm;  /* Vertical screen size (cm) */
    out_edid[23] = 0x78u; /* Display gamma = 2.20 ((2.20 * 100) - 100 = 120 = 0x78) */
    out_edid[24] = 0x06u; /* RGB 4:4:4, sRGB default color space, Preferred Timing in DTD #1 */

    /* Bytes 25..34: Standard sRGB Chromaticity Coordinates (VESA EDID 1.4 exact) */
    out_edid[25] = 0xEEu;
    out_edid[26] = 0x91u;
    out_edid[27] = 0xA3u;
    out_edid[28] = 0x54u;
    out_edid[29] = 0x4Cu;
    out_edid[30] = 0x99u;
    out_edid[31] = 0x26u;
    out_edid[32] = 0x0Fu;
    out_edid[33] = 0x50u;
    out_edid[34] = 0x54u;

    /* Bytes 35..37: Established Timings (0 = digital panel, no legacy CRT modes) */
    out_edid[35] = 0x00u;
    out_edid[36] = 0x00u;
    out_edid[37] = 0x00u;

    /* Bytes 38..53: Standard Timings (8 x 2 bytes; unused entries MUST be 0x01, 0x01) */
    uint32_t st_slot = 0u;
    for (uint32_t i = 0u; i < 4u && st_slot < 8u; ++i) {
        if ((uint32_t)k_agx_std_timings_16_10[i].width <= width &&
            (uint32_t)k_agx_std_timings_16_10[i].height <= height &&
            ((uint32_t)k_agx_std_timings_16_10[i].width != width ||
             (uint32_t)k_agx_std_timings_16_10[i].height != height)) {
            out_edid[38u + st_slot * 2u]       = k_agx_std_timings_16_10[i].byte0;
            out_edid[38u + st_slot * 2u + 1u]  = k_agx_std_timings_16_10[i].byte1;
            ++st_slot;
        }
    }
    for (; st_slot < 8u; ++st_slot) {
        out_edid[38u + st_slot * 2u]      = 0x01u;
        out_edid[38u + st_slot * 2u + 1u] = 0x01u;
    }

    /* Bytes 54..71: Descriptor #1 — Detailed Timing Descriptor (Preferred Native Mode) */
    const uint32_t h_blank = AGX_PANEL_HBLANK_PX;
    const uint32_t v_blank = AGX_PANEL_VBLANK_LINES;
    const uint32_t h_total = width + h_blank;
    const uint32_t v_total = height + v_blank;
    const uint64_t pclk_hz = (uint64_t)h_total * (uint64_t)v_total * (uint64_t)refresh_hz;
    uint64_t pclk_10khz    = (pclk_hz + 5000ULL) / 10000ULL;
    if (pclk_10khz == 0ULL) {
        pclk_10khz = 1ULL;
    } else if (pclk_10khz > 65535ULL) {
        pclk_10khz = 65535ULL;
    }

    uint8_t *dtd = &out_edid[54];
    dtd[0]  = (uint8_t)(pclk_10khz & 0xFFu);
    dtd[1]  = (uint8_t)((pclk_10khz >> 8u) & 0xFFu);
    dtd[2]  = (uint8_t)(width & 0xFFu);
    dtd[3]  = (uint8_t)(h_blank & 0xFFu);
    dtd[4]  = (uint8_t)((((width >> 8u) & 0x0Fu) << 4u) | ((h_blank >> 8u) & 0x0Fu));
    dtd[5]  = (uint8_t)(height & 0xFFu);
    dtd[6]  = (uint8_t)(v_blank & 0xFFu);
    dtd[7]  = (uint8_t)((((height >> 8u) & 0x0Fu) << 4u) | ((v_blank >> 8u) & 0x0Fu));
    dtd[8]  = (uint8_t)(AGX_PANEL_HSYNC_OFFSET_PX & 0xFFu);
    dtd[9]  = (uint8_t)(AGX_PANEL_HSYNC_PULSE_PX & 0xFFu);
    dtd[10] = (uint8_t)(((AGX_PANEL_VSYNC_OFFSET & 0x0Fu) << 4u) |
                        (AGX_PANEL_VSYNC_PULSE & 0x0Fu));
    dtd[11] = (uint8_t)((((AGX_PANEL_HSYNC_OFFSET_PX >> 8u) & 0x03u) << 6u) |
                        (((AGX_PANEL_HSYNC_PULSE_PX >> 8u) & 0x03u) << 4u) |
                        (((AGX_PANEL_VSYNC_OFFSET >> 4u) & 0x03u) << 2u) |
                        ((AGX_PANEL_VSYNC_PULSE >> 4u) & 0x03u));
    dtd[12] = (uint8_t)(h_mm & 0xFFu);
    dtd[13] = (uint8_t)(v_mm & 0xFFu);
    dtd[14] = (uint8_t)((((h_mm >> 8u) & 0x0Fu) << 4u) | ((v_mm >> 8u) & 0x0Fu));
    dtd[15] = 0x00u; /* Horizontal border */
    dtd[16] = 0x00u; /* Vertical border */
    dtd[17] = 0x1Au; /* Non-interlaced, normal, digital separate sync (+H, -V) */

    /* Bytes 72..89: Descriptor #2 — Display Range Limits (Tag 0xFD) */
    uint8_t *rng = &out_edid[72];
    const uint32_t max_v_hz    = (refresh_hz > 60u) ? refresh_hz : 60u;
    const uint32_t h_khz       = (uint32_t)(((uint64_t)v_total * (uint64_t)max_v_hz + 999ULL) / 1000ULL);
    const uint32_t max_h_khz   = (h_khz > 150u) ? ((h_khz > 255u) ? 255u : h_khz) : 150u;
    const uint32_t pclk_10mhz  = (uint32_t)((pclk_hz + 9999999ULL) / 10000000ULL);
    const uint32_t max_pclk10m = (pclk_10mhz > 60u) ? ((pclk_10mhz > 255u) ? 255u : pclk_10mhz) : 60u;

    rng[0]  = 0x00u;
    rng[1]  = 0x00u;
    rng[2]  = 0x00u;
    rng[3]  = 0xFDu; /* Display Range Limits */
    rng[4]  = 0x00u; /* Offset flags */
    rng[5]  = 48u;   /* Min V rate (Hz) */
    rng[6]  = (uint8_t)max_v_hz;
    rng[7]  = 30u;   /* Min H rate (kHz) */
    rng[8]  = (uint8_t)max_h_khz;
    rng[9]  = (uint8_t)max_pclk10m;
    rng[10] = 0x01u; /* Range Limits Only (EDID 1.4 digital flat panel) */
    rng[11] = 0x0Au;
    rng[12] = 0x20u;
    rng[13] = 0x20u;
    rng[14] = 0x20u;
    rng[15] = 0x20u;
    rng[16] = 0x20u;
    rng[17] = 0x20u;

    /* Bytes 90..107: Descriptor #3 — Display Product Name ("Color LCD\n   ", Tag 0xFC) */
    static const uint8_t k_prod_name[13] = {
        'C', 'o', 'l', 'o', 'r', ' ', 'L', 'C', 'D', 0x0Au, 0x20u, 0x20u, 0x20u
    };
    uint8_t *name = &out_edid[90];
    name[0] = 0x00u;
    name[1] = 0x00u;
    name[2] = 0x00u;
    name[3] = 0xFCu;
    name[4] = 0x00u;
    for (size_t i = 0u; i < 13u; ++i) {
        name[5u + i] = k_prod_name[i];
    }

    /* Bytes 108..125: Descriptor #4 — Dummy Descriptor (Tag 0x10) */
    out_edid[108] = 0x00u;
    out_edid[109] = 0x00u;
    out_edid[110] = 0x00u;
    out_edid[111] = 0x10u;

    /* Byte 126: Extension Flag = 0 (base block only) */
    out_edid[126] = 0x00u;

    /* Byte 127: Checksum so sum(out_edid[0..127]) mod 256 == 0 */
    uint32_t sum = 0u;
    for (size_t i = 0u; i < 127u; ++i) {
        sum += (uint32_t)out_edid[i];
    }
    out_edid[127] = (uint8_t)((256u - (sum & 0xFFu)) & 0xFFu);
    return true;
}

bool agx_edid_validate(const uint8_t edid[AGX_EDID_BLOCK_SIZE],
                       agx_edid_parsed_t *out_parsed) {
    if (!agx_edid_header_valid(edid) || !agx_edid_checksum_valid(edid)) {
        return false;
    }
    if (edid[18] != AGX_EDID_VERSION || edid[19] < 3u) {
        return false;
    }

    const uint8_t *dtd = &edid[54];
    const uint16_t pclk_10khz = (uint16_t)((uint16_t)dtd[0] | ((uint16_t)dtd[1] << 8u));
    if (pclk_10khz == 0u) {
        return false;
    }

    const uint16_t h_active = (uint16_t)((uint16_t)dtd[2] | (((uint16_t)(dtd[4] & 0xF0u)) << 4u));
    const uint16_t h_blank  = (uint16_t)((uint16_t)dtd[3] | (((uint16_t)(dtd[4] & 0x0Fu)) << 8u));
    const uint16_t v_active = (uint16_t)((uint16_t)dtd[5] | (((uint16_t)(dtd[7] & 0xF0u)) << 4u));
    const uint16_t v_blank  = (uint16_t)((uint16_t)dtd[6] | (((uint16_t)(dtd[7] & 0x0Fu)) << 8u));
    const uint16_t h_mm     = (uint16_t)((uint16_t)dtd[12] | (((uint16_t)(dtd[14] & 0xF0u)) << 4u));
    const uint16_t v_mm     = (uint16_t)((uint16_t)dtd[13] | (((uint16_t)(dtd[14] & 0x0Fu)) << 8u));

    if (h_active == 0u || v_active == 0u || h_mm == 0u || v_mm == 0u) {
        return false;
    }

    const uint64_t pclk_hz = (uint64_t)pclk_10khz * 10000ULL;
    const uint64_t frame_px = (uint64_t)(h_active + h_blank) * (uint64_t)(v_active + v_blank);
    if (frame_px == 0ULL) {
        return false;
    }

    if (out_parsed != NULL) {
        out_parsed->version         = edid[18];
        out_parsed->revision        = edid[19];
        out_parsed->mfg_id_be       = (uint16_t)(((uint16_t)edid[8] << 8u) | (uint16_t)edid[9]);
        out_parsed->product_code    = (uint16_t)((uint16_t)edid[10] | ((uint16_t)edid[11] << 8u));
        out_parsed->h_size_cm       = edid[21];
        out_parsed->v_size_cm       = edid[22];
        out_parsed->h_active        = h_active;
        out_parsed->h_blank         = h_blank;
        out_parsed->v_active        = v_active;
        out_parsed->v_blank         = v_blank;
        out_parsed->h_size_mm       = h_mm;
        out_parsed->v_size_mm       = v_mm;
        out_parsed->pixel_clock_hz  = (uint32_t)pclk_hz;
        out_parsed->refresh_hz      = (uint32_t)((pclk_hz + (frame_px / 2ULL)) / frame_px);
        out_parsed->ppi_x           = (uint32_t)(((uint64_t)h_active * 254ULL + ((uint64_t)h_mm * 5ULL)) /
                                                 ((uint64_t)h_mm * 10ULL));
        out_parsed->ppi_y           = (uint32_t)(((uint64_t)v_active * 254ULL + ((uint64_t)v_mm * 5ULL)) /
                                                 ((uint64_t)v_mm * 10ULL));
        out_parsed->extension_count = edid[126];
        out_parsed->checksum        = edid[127];
    }
    return true;
}

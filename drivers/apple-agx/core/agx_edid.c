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

/* Standard 16:9 timings for external DP/HDMI monitors (11b = 16:9 in EDID 1.4) */
static const agx_std_timing_entry_t k_agx_std_timings_16_9[3] = {
    { 1920u, 1080u, 0xD1u, 0xC0u }, /* (1920/8)-31 = 209 = 0xD1, 16:9 @ 60 Hz */
    { 1600u,  900u, 0xA9u, 0xC0u }, /* (1600/8)-31 = 169 = 0xA9, 16:9 @ 60 Hz */
    { 1280u,  720u, 0x81u, 0xC0u }  /* (1280/8)-31 = 129 = 0x81, 16:9 @ 60 Hz */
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

    /* Bytes 20..24: Basic Display Parameters & Features:
     * 0xB5 = Digital, 10-bit color (011), DisplayPort/eDP (101) for ProMotion/XDR (>60 Hz)
     * 0xA5 = Digital, 8-bit color (010), DisplayPort/eDP (101) for standard 60 Hz Retina */
    out_edid[20] = (refresh_hz > 60u) ? 0xB5u : 0xA5u;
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
    uint64_t dtd_pclk_hz   = pclk_hz;
    uint64_t pclk_10khz    = (dtd_pclk_hz + 5000ULL) / 10000ULL;
    if (pclk_10khz > 65535ULL && refresh_hz > AGX_PANEL_DEFAULT_HZ) {
        /* Base EDID 1.4 DTD caps at 655.35 MHz; use 60 Hz in DTD #1 while 0xFD advertises 120 Hz */
        dtd_pclk_hz = (uint64_t)h_total * (uint64_t)v_total * (uint64_t)AGX_PANEL_DEFAULT_HZ;
        pclk_10khz  = (dtd_pclk_hz + 5000ULL) / 10000ULL;
    }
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
    rng[5]  = (refresh_hz > 60u) ? 24u : 48u; /* Min V rate (Hz): 24 Hz for ProMotion VRR */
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

bool agx_edid_build_external(uint32_t ext_index,
                             uint32_t width,
                             uint32_t height,
                             uint32_t refresh_hz,
                             uint32_t min_vrr_hz,
                             bool is_hdmi,
                             bool hdr_10bit,
                             uint8_t out_edid[AGX_EDID_BLOCK_SIZE]) {
    if (out_edid == NULL || ext_index >= 16u ||
        width < 640u || width > 4095u ||
        height < 480u || height > 4095u ||
        refresh_hz < 24u || refresh_hz > 120u) {
        return false;
    }

    uint32_t clamped_min_v = (min_vrr_hz >= 24u && min_vrr_hz <= refresh_hz)
                                 ? min_vrr_hz
                                 : ((refresh_hz >= 48u) ? 48u : refresh_hz);

    uint16_t h_mm = 597u;
    uint16_t v_mm = 336u;
    if (width == 3840u && height == 2160u) {
        h_mm = 597u;
        v_mm = 336u;
    } else if (width == 2560u && height == 1440u) {
        h_mm = 597u;
        v_mm = 336u;
    } else if (width == 1920u && height == 1080u) {
        h_mm = 531u;
        v_mm = 299u;
    } else {
        /* Dynamic external desktop monitor sizing (~110 PPI integer math) */
        uint32_t calc_h = (width * 254u + 550u) / 1100u;
        uint32_t calc_v = (height * 254u + 550u) / 1100u;
        if (calc_h < 150u) {
            calc_h = 150u;
        } else if (calc_h > 4095u) {
            calc_h = 4095u;
        }
        if (calc_v < 100u) {
            calc_v = 100u;
        } else if (calc_v > 4095u) {
            calc_v = 4095u;
        }
        h_mm = (uint16_t)calc_h;
        v_mm = (uint16_t)calc_v;
    }

    uint32_t h_cm_u = (uint32_t)(h_mm + 5u) / 10u;
    uint32_t v_cm_u = (uint32_t)(v_mm + 5u) / 10u;
    const uint8_t h_cm = (uint8_t)((h_cm_u > 255u) ? 255u : ((h_cm_u == 0u) ? 1u : h_cm_u));
    const uint8_t v_cm = (uint8_t)((v_cm_u > 255u) ? 255u : ((v_cm_u == 0u) ? 1u : v_cm_u));
    const uint16_t product_code = (uint16_t)(0xE001u + ext_index);

    agx_edid_zero(out_edid, AGX_EDID_BLOCK_SIZE);

    out_edid[0] = 0x00u;
    out_edid[1] = 0xFFu;
    out_edid[2] = 0xFFu;
    out_edid[3] = 0xFFu;
    out_edid[4] = 0xFFu;
    out_edid[5] = 0xFFu;
    out_edid[6] = 0xFFu;
    out_edid[7] = 0x00u;

    out_edid[8]  = AGX_EDID_MFG_APPLE_HI;
    out_edid[9]  = AGX_EDID_MFG_APPLE_LO;
    out_edid[10] = (uint8_t)(product_code & 0xFFu);
    out_edid[11] = (uint8_t)((product_code >> 8u) & 0xFFu);
    out_edid[12] = (uint8_t)(0x10u + ext_index);
    out_edid[16] = 24u;
    out_edid[17] = 36u; /* Year 2026 */
    out_edid[18] = AGX_EDID_VERSION;
    out_edid[19] = AGX_EDID_REVISION;

    /* Digital input: bit 7=1, bits[6:4]=011 (10-bit) or 010 (8-bit), bits[3:0]=HDMIa(2)/DP(5) */
    const uint8_t bpc_bits  = hdr_10bit ? (3u << 4u) : (2u << 4u);
    const uint8_t iface_bits = is_hdmi ? 0x02u : 0x05u;
    out_edid[20] = (uint8_t)(0x80u | bpc_bits | iface_bits);
    out_edid[21] = h_cm;
    out_edid[22] = v_cm;
    out_edid[23] = 0x78u; /* Gamma 2.20 */
    out_edid[24] = 0x06u; /* RGB 4:4:4, Preferred Timing in DTD #1 */

    /* Standard sRGB Chromaticity Coordinates */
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

    /* Standard 16:9 timings <= native */
    uint32_t st_slot = 0u;
    for (uint32_t i = 0u; i < 3u && st_slot < 8u; ++i) {
        if ((uint32_t)k_agx_std_timings_16_9[i].width <= width &&
            (uint32_t)k_agx_std_timings_16_9[i].height <= height &&
            ((uint32_t)k_agx_std_timings_16_9[i].width != width ||
             (uint32_t)k_agx_std_timings_16_9[i].height != height)) {
            out_edid[38u + st_slot * 2u]      = k_agx_std_timings_16_9[i].byte0;
            out_edid[38u + st_slot * 2u + 1u] = k_agx_std_timings_16_9[i].byte1;
            ++st_slot;
        }
    }
    for (; st_slot < 8u; ++st_slot) {
        out_edid[38u + st_slot * 2u]      = 0x01u;
        out_edid[38u + st_slot * 2u + 1u] = 0x01u;
    }

    /* DTD #1: Native external timing (clamp DTD pixel clock to 60 Hz when >655.35 MHz) */
    const uint32_t h_blank = AGX_PANEL_HBLANK_PX;
    const uint32_t v_blank = AGX_PANEL_VBLANK_LINES;
    const uint32_t h_total = width + h_blank;
    const uint32_t v_total = height + v_blank;
    const uint64_t pclk_hz = (uint64_t)h_total * (uint64_t)v_total * (uint64_t)refresh_hz;
    uint64_t dtd_pclk_hz   = pclk_hz;
    uint64_t pclk_10khz    = (dtd_pclk_hz + 5000ULL) / 10000ULL;
    if (pclk_10khz > 65535ULL && refresh_hz > AGX_PANEL_DEFAULT_HZ) {
        dtd_pclk_hz = (uint64_t)h_total * (uint64_t)v_total * (uint64_t)AGX_PANEL_DEFAULT_HZ;
        pclk_10khz  = (dtd_pclk_hz + 5000ULL) / 10000ULL;
    }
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
    dtd[15] = 0x00u;
    dtd[16] = 0x00u;
    dtd[17] = 0x1Au;

    /* Descriptor #2: Display Range Limits (0xFD) with VRR min/max refresh */
    uint8_t *rng = &out_edid[72];
    const uint32_t max_v_hz    = (refresh_hz > 60u) ? refresh_hz : 60u;
    const uint32_t h_khz       = (uint32_t)(((uint64_t)v_total * (uint64_t)max_v_hz + 999ULL) / 1000ULL);
    const uint32_t max_h_khz   = (h_khz > 150u) ? ((h_khz > 255u) ? 255u : h_khz) : 150u;
    const uint32_t pclk_10mhz  = (uint32_t)((pclk_hz + 9999999ULL) / 10000000ULL);
    const uint32_t max_pclk10m = (pclk_10mhz > 60u) ? ((pclk_10mhz > 255u) ? 255u : pclk_10mhz) : 60u;
    rng[0]  = 0x00u;
    rng[1]  = 0x00u;
    rng[2]  = 0x00u;
    rng[3]  = 0xFDu;
    rng[4]  = 0x00u;
    rng[5]  = (uint8_t)clamped_min_v;
    rng[6]  = (uint8_t)max_v_hz;
    rng[7]  = 30u;
    rng[8]  = (uint8_t)max_h_khz;
    rng[9]  = (uint8_t)max_pclk10m;
    rng[10] = 0x01u;
    rng[11] = 0x0Au;
    for (size_t i = 12u; i < 18u; ++i) {
        rng[i] = 0x20u;
    }

    /* Descriptor #3: Display Product Name ("Apple ExtDP0" / "Apple ExtHD0") */
    uint8_t *name = &out_edid[90];
    name[0]  = 0x00u;
    name[1]  = 0x00u;
    name[2]  = 0x00u;
    name[3]  = 0xFCu;
    name[4]  = 0x00u;
    name[5]  = 'A';
    name[6]  = 'p';
    name[7]  = 'p';
    name[8]  = 'l';
    name[9]  = 'e';
    name[10] = ' ';
    name[11] = 'E';
    name[12] = 'x';
    name[13] = 't';
    name[14] = is_hdmi ? 'H' : 'D';
    name[15] = is_hdmi ? 'D' : 'P';
    name[16] = (uint8_t)('0' + (ext_index % 10u));
    name[17] = 0x0Au;

    /* Descriptor #4: Dummy Descriptor */
    out_edid[108] = 0x00u;
    out_edid[109] = 0x00u;
    out_edid[110] = 0x00u;
    out_edid[111] = 0x10u;

    out_edid[126] = 0x00u;
    uint32_t sum = 0u;
    for (size_t i = 0u; i < 127u; ++i) {
        sum += (uint32_t)out_edid[i];
    }
    out_edid[127] = (uint8_t)((256u - (sum & 0xFFu)) & 0xFFu);
    return true;
}

bool agx_edid_extract_vrr_range(const uint8_t edid[AGX_EDID_BLOCK_SIZE],
                                uint32_t *out_min_hz,
                                uint32_t *out_max_hz) {
    if (!agx_edid_header_valid(edid) || !agx_edid_checksum_valid(edid)) {
        return false;
    }
    for (uint32_t off = 54u; off <= 108u; off += 18u) {
        const uint8_t *d = &edid[off];
        if (d[0] == 0x00u && d[1] == 0x00u && d[2] == 0x00u && d[3] == 0xFDu) {
            const uint32_t min_v = (uint32_t)d[5];
            const uint32_t max_v = (uint32_t)d[6];
            if (min_v == 0u || max_v < min_v) {
                return false;
            }
            if (out_min_hz != NULL) {
                *out_min_hz = min_v;
            }
            if (out_max_hz != NULL) {
                *out_max_hz = max_v;
            }
            return true;
        }
    }
    return false;
}

uint8_t agx_edid_get_color_depth_bits(const uint8_t edid[AGX_EDID_BLOCK_SIZE]) {
    if (!agx_edid_header_valid(edid) || !agx_edid_checksum_valid(edid)) {
        return 0u;
    }
    if ((edid[20] & 0x80u) == 0u) {
        return 0u;
    }
    switch ((edid[20] >> 4u) & 0x07u) {
        case 1u: return 6u;
        case 2u: return 8u;
        case 3u: return 10u;
        case 4u: return 12u;
        case 5u: return 14u;
        case 6u: return 16u;
        default: return 0u;
    }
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

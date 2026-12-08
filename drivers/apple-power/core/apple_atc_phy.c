/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon ATC-PHY USB-C Crossbar & DisplayPort 1.4 Alt-Mode Core Engine
 *
 * Pure freestanding C11 implementation (zero libc / zero Windows headers).
 */

#include "apple_atc_phy.h"

/* ==========================================================================
 * Freestanding Memory Helper
 * ========================================================================== */

static void atc_zero_bytes(void *ptr, size_t len)
{
    uint8_t *dst = (uint8_t *)ptr;
    for (size_t i = 0u; i < len; i++) {
        dst[i] = 0u;
    }
}

/* ==========================================================================
 * Multi-SoC ATC-PHY Static Hardware Profiles
 * ========================================================================== */

static const apple_soc_atc_profile_t g_atc_profiles[] = {
    {
        .soc_id     = APPLE_SOC_T8103,
        .soc_name   = "Apple M1 (T8103)",
        .port_count = 2u,
        .ports      = {
            {
                .port_index       = 0u,
                .core_mmio_base   = APPLE_ATC_T8103_PHY0_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T8112_LPDPTX0_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 1u,
                .core_mmio_base   = APPLE_ATC_T8103_PHY1_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T8112_LPDPTX1_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            }
        }
    },
    {
        .soc_id     = APPLE_SOC_T8112,
        .soc_name   = "Apple M2 (T8112 / MacBook Air J413)",
        .port_count = 2u,
        .ports      = {
            {
                .port_index       = 0u,
                .core_mmio_base   = APPLE_ATC_T8112_PHY0_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T8112_LPDPTX0_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 1u,
                .core_mmio_base   = APPLE_ATC_T8112_PHY1_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T8112_LPDPTX1_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            }
        }
    },
    {
        .soc_id     = APPLE_SOC_T6020,
        .soc_name   = "Apple M2 Pro (T6020)",
        .port_count = 3u,
        .ports      = {
            {
                .port_index       = 0u,
                .core_mmio_base   = APPLE_ATC_T602X_PHY0_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T8112_LPDPTX0_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 1u,
                .core_mmio_base   = APPLE_ATC_T602X_PHY1_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T8112_LPDPTX1_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 2u,
                .core_mmio_base   = APPLE_ATC_T602X_PHY2_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T602X_LPDPTX2_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            }
        }
    },
    {
        .soc_id     = APPLE_SOC_T6021,
        .soc_name   = "Apple M2 Max (T6021)",
        .port_count = 3u,
        .ports      = {
            {
                .port_index       = 0u,
                .core_mmio_base   = APPLE_ATC_T602X_PHY0_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T8112_LPDPTX0_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 1u,
                .core_mmio_base   = APPLE_ATC_T602X_PHY1_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T8112_LPDPTX1_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 2u,
                .core_mmio_base   = APPLE_ATC_T602X_PHY2_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T602X_LPDPTX2_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            }
        }
    },
    {
        .soc_id     = APPLE_SOC_T8132,
        .soc_name   = "Apple M4 (T8132 / Mac16,13)",
        .port_count = 2u,
        .ports      = {
            {
                .port_index       = 0u,
                .core_mmio_base   = APPLE_ATC_T8132_PHY0_BASE,
                .core_mmio_size   = APPLE_ATC_T8132_CORE_MMIO_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T8132_LPDPTX0_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 1u,
                .core_mmio_base   = APPLE_ATC_T8132_PHY1_BASE,
                .core_mmio_size   = APPLE_ATC_T8132_CORE_MMIO_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T8132_LPDPTX1_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            }
        }
    },
    {
        .soc_id     = APPLE_SOC_T6040,
        .soc_name   = "Apple M4 Pro (T6040)",
        .port_count = 3u,
        .ports      = {
            {
                .port_index       = 0u,
                .core_mmio_base   = APPLE_ATC_T6041_PHY0_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T6041_LPDPTX0_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 1u,
                .core_mmio_base   = APPLE_ATC_T6041_PHY1_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T6041_LPDPTX1_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 2u,
                .core_mmio_base   = APPLE_ATC_T6041_PHY2_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T6041_LPDPTX2_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            }
        }
    },
    {
        .soc_id     = APPLE_SOC_T6041,
        .soc_name   = "Apple M4 Max (T6041 / Mac16,5)",
        .port_count = 4u,
        .ports      = {
            {
                .port_index       = 0u,
                .core_mmio_base   = APPLE_ATC_T6041_PHY0_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T6041_LPDPTX0_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 1u,
                .core_mmio_base   = APPLE_ATC_T6041_PHY1_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T6041_LPDPTX1_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 2u,
                .core_mmio_base   = APPLE_ATC_T6041_PHY2_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T6041_LPDPTX2_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            },
            {
                .port_index       = 3u,
                .core_mmio_base   = APPLE_ATC_T6041_PHY3_BASE,
                .core_mmio_size   = APPLE_ATC_MMIO_DEFAULT_SIZE,
                .lpdptx_mmio_base = APPLE_ATC_T6041_LPDPTX3_BASE,
                .max_dp_link_rate = APPLE_DP_LINK_RATE_HBR3,
                .supports_dsc     = true
            }
        }
    }
};

const apple_soc_atc_profile_t *apple_atc_phy_get_soc_profile(apple_soc_id_t soc_id)
{
    size_t count = sizeof(g_atc_profiles) / sizeof(g_atc_profiles[0]);
    for (size_t i = 0u; i < count; i++) {
        if (g_atc_profiles[i].soc_id == soc_id) {
            return &g_atc_profiles[i];
        }
    }
    return NULL;
}

bool apple_atc_phy_is_known_mmio_base(uint64_t phys_base)
{
    if (phys_base == 0ULL) {
        return false;
    }
    size_t count = sizeof(g_atc_profiles) / sizeof(g_atc_profiles[0]);
    for (size_t i = 0u; i < count; i++) {
        for (uint8_t p = 0u; p < g_atc_profiles[i].port_count; p++) {
            const apple_atc_port_desc_t *pd = &g_atc_profiles[i].ports[p];
            if (phys_base == pd->core_mmio_base || phys_base == pd->lpdptx_mmio_base) {
                return true;
            }
        }
    }
    return false;
}

bool apple_atc_phy_resolve_port_by_mmio_base(apple_soc_id_t soc_id,
                                             uint64_t phys_base,
                                             uint8_t *out_port_index,
                                             bool *out_is_core_bar)
{
    if (phys_base == 0ULL) {
        return false;
    }
    const apple_soc_atc_profile_t *prof = apple_atc_phy_get_soc_profile(soc_id);
    if (prof != NULL) {
        for (uint8_t p = 0u; p < prof->port_count; p++) {
            const apple_atc_port_desc_t *pd = &prof->ports[p];
            if (phys_base == pd->core_mmio_base) {
                if (out_port_index != NULL) {
                    *out_port_index = pd->port_index;
                }
                if (out_is_core_bar != NULL) {
                    *out_is_core_bar = true;
                }
                return true;
            }
            if (phys_base == pd->lpdptx_mmio_base) {
                if (out_port_index != NULL) {
                    *out_port_index = pd->port_index;
                }
                if (out_is_core_bar != NULL) {
                    *out_is_core_bar = false;
                }
                return true;
            }
        }
    }

    /* Fallback across all known profiles if SoC detection differed */
    size_t count = sizeof(g_atc_profiles) / sizeof(g_atc_profiles[0]);
    for (size_t i = 0u; i < count; i++) {
        for (uint8_t p = 0u; p < g_atc_profiles[i].port_count; p++) {
            const apple_atc_port_desc_t *pd = &g_atc_profiles[i].ports[p];
            if (phys_base == pd->core_mmio_base) {
                if (out_port_index != NULL) {
                    *out_port_index = pd->port_index;
                }
                if (out_is_core_bar != NULL) {
                    *out_is_core_bar = true;
                }
                return true;
            }
            if (phys_base == pd->lpdptx_mmio_base) {
                if (out_port_index != NULL) {
                    *out_port_index = pd->port_index;
                }
                if (out_is_core_bar != NULL) {
                    *out_is_core_bar = false;
                }
                return true;
            }
        }
    }
    return false;
}

/* ==========================================================================
 * Bounded MMIO Access & Polling Helpers
 * ========================================================================== */

static bool atc_hw_active(const apple_atc_phy_t *phy)
{
    return (phy != NULL && phy->mmio_available && !phy->mmio_protected && !phy->monitor_only);
}

static bool atc_hw_can_read(const apple_atc_phy_t *phy)
{
    return (phy != NULL && phy->mmio_available && !phy->mmio_protected);
}

static uint32_t atc_rd32(const apple_atc_phy_t *phy, uint32_t offset)
{
    if (!atc_hw_can_read(phy) || phy->ops.read32 == NULL) {
        return 0u;
    }
    return phy->ops.read32(phy->ops.ctx, offset);
}

static void atc_wr32(const apple_atc_phy_t *phy, uint32_t offset, uint32_t val)
{
    if (!atc_hw_active(phy) || phy->ops.write32 == NULL) {
        return;
    }
    phy->ops.write32(phy->ops.ctx, offset, val);
}

static void atc_udelay(const apple_atc_phy_t *phy, uint32_t usec)
{
    if (phy->ops.udelay != NULL) {
        phy->ops.udelay(phy->ops.ctx, usec);
    }
}

static apple_atc_status_t atc_poll_bits_set(const apple_atc_phy_t *phy,
                                            uint32_t offset,
                                            uint32_t mask)
{
    if (!atc_hw_active(phy)) {
        return APPLE_ATC_OK;
    }
    for (uint32_t iter = 0u; iter < APPLE_ATC_POLL_MAX_ITERS; iter++) {
        uint32_t v = atc_rd32(phy, offset);
        if ((v & mask) == mask) {
            return APPLE_ATC_OK;
        }
        atc_udelay(phy, APPLE_ATC_POLL_STEP_US);
    }
    return APPLE_ATC_ERR_TIMEOUT;
}

/* ==========================================================================
 * DisplayPort 1.4 Link-Rate & Bandwidth Capability Calculator
 * ========================================================================== */

static uint32_t atc_link_rate_to_code(apple_dp_link_rate_t rate)
{
    switch (rate) {
        case APPLE_DP_LINK_RATE_RBR:  return APPLE_ATC_DP_RATE_CODE_RBR;
        case APPLE_DP_LINK_RATE_HBR:  return APPLE_ATC_DP_RATE_CODE_HBR;
        case APPLE_DP_LINK_RATE_HBR2: return APPLE_ATC_DP_RATE_CODE_HBR2;
        case APPLE_DP_LINK_RATE_HBR3: return APPLE_ATC_DP_RATE_CODE_HBR3;
        case APPLE_DP_LINK_RATE_NONE:
        default:
            return 0u;
    }
}

static bool atc_is_valid_link_rate(apple_dp_link_rate_t rate)
{
    return (rate == APPLE_DP_LINK_RATE_RBR ||
            rate == APPLE_DP_LINK_RATE_HBR ||
            rate == APPLE_DP_LINK_RATE_HBR2 ||
            rate == APPLE_DP_LINK_RATE_HBR3);
}

apple_atc_status_t apple_atc_phy_calc_dp_caps(uint8_t lane_count,
                                              apple_dp_link_rate_t link_rate,
                                              bool dsc_capable,
                                              apple_dp_link_caps_t *out_caps)
{
    if (out_caps == NULL) {
        return APPLE_ATC_ERR_INVALID_ARG;
    }
    atc_zero_bytes(out_caps, sizeof(*out_caps));

    if (lane_count != 0u && lane_count != 1u && lane_count != 2u && lane_count != 4u) {
        return APPLE_ATC_ERR_INVALID_ARG;
    }
    if (link_rate != APPLE_DP_LINK_RATE_NONE && !atc_is_valid_link_rate(link_rate)) {
        return APPLE_ATC_ERR_INVALID_ARG;
    }
    if (lane_count == 0u || link_rate == APPLE_DP_LINK_RATE_NONE) {
        return APPLE_ATC_OK;
    }

    uint32_t rate_mbps = (uint32_t)link_rate;
    uint32_t raw_mbps  = (uint32_t)lane_count * rate_mbps;
    /* DisplayPort 1.4 uses 8b/10b channel coding -> 80% effective data rate */
    uint32_t eff_mbps  = (raw_mbps * 8u) / 10u;
    /* 24 bpp (8bpc RGB) maximum pixel clock in kHz: (eff_mbps * 1000) / 24 */
    uint32_t pclk_khz  = (eff_mbps * 1000u) / 24u;

    out_caps->lane_count          = lane_count;
    out_caps->link_rate_mbps      = rate_mbps;
    out_caps->raw_bw_mbps         = raw_mbps;
    out_caps->effective_bw_mbps   = eff_mbps;
    out_caps->max_pixel_clock_khz = pclk_khz;

    /* Native uncompressed 8bpc CVT-RBv2 resolution envelope */
    if (eff_mbps >= 25920u) {
        /* 4-lane HBR3 (25.92 Gbps, 1080 MHz): 4K@120Hz native, 6K@60Hz via DSC 1.2 */
        out_caps->max_width      = 3840u;
        out_caps->max_height     = 2160u;
        out_caps->max_refresh_hz = 120u;
        out_caps->supports_4k60  = true;
        out_caps->supports_4k120 = true;
    } else if (eff_mbps >= 12960u) {
        /* 4-lane HBR2 (17.28 Gbps) or 2-lane HBR3 Pin D (12.96 Gbps, 540 MHz): 4K@60Hz native */
        out_caps->max_width      = 3840u;
        out_caps->max_height     = 2160u;
        out_caps->max_refresh_hz = 60u;
        out_caps->supports_4k60  = true;
    } else if (eff_mbps >= 8640u) {
        /* 4-lane HBR or 2-lane HBR2 (8.64 Gbps, 360 MHz): 2560x1440@60Hz native */
        out_caps->max_width      = 2560u;
        out_caps->max_height     = 1440u;
        out_caps->max_refresh_hz = 60u;
    } else if (eff_mbps >= 4320u) {
        /* 4-lane RBR / 2-lane HBR / 1-lane HBR2-HBR3: 1920x1080@60Hz native */
        out_caps->max_width      = 1920u;
        out_caps->max_height     = 1080u;
        out_caps->max_refresh_hz = 60u;
    } else if (eff_mbps >= 2160u) {
        /* 2-lane RBR / 1-lane HBR: 1280x720@60Hz native */
        out_caps->max_width      = 1280u;
        out_caps->max_height     = 720u;
        out_caps->max_refresh_hz = 60u;
    } else {
        /* 1-lane RBR (1.296 Gbps): 800x600@60Hz */
        out_caps->max_width      = 800u;
        out_caps->max_height     = 600u;
        out_caps->max_refresh_hz = 60u;
    }

    /* DP 1.4 DSC 1.2 (up to 3:1 visually lossless compression) ceiling */
    if (dsc_capable) {
        if (eff_mbps >= 25920u) {
            /* 4-lane HBR3 + DSC 1.2: Apple Pro Display XDR 6K@60Hz (6016x3384@60Hz) */
            out_caps->dsc_max_width      = 6016u;
            out_caps->dsc_max_height     = 3384u;
            out_caps->dsc_max_refresh_hz = 60u;
            out_caps->supports_6k60_dsc  = true;
        } else if (eff_mbps >= 12960u) {
            /* 2-lane HBR3 (Pin D) or 4-lane HBR2 + DSC 1.2: 5K@60Hz (5120x2880@60Hz) */
            out_caps->dsc_max_width      = 5120u;
            out_caps->dsc_max_height     = 2880u;
            out_caps->dsc_max_refresh_hz = 60u;
        } else if (eff_mbps >= 8640u) {
            out_caps->dsc_max_width      = 3840u;
            out_caps->dsc_max_height     = 2160u;
            out_caps->dsc_max_refresh_hz = 60u;
        }
    }

    return APPLE_ATC_OK;
}

/* ==========================================================================
 * Crossbar Register Composition Helpers
 * ========================================================================== */

static uint32_t atc_encode_lane_mode(apple_atc_mode_t mode, bool flipped)
{
    uint32_t l0 = APPLE_ATC_LANE_MODE_OFF;
    uint32_t l1 = APPLE_ATC_LANE_MODE_OFF;
    uint32_t l2 = APPLE_ATC_LANE_MODE_OFF;
    uint32_t l3 = APPLE_ATC_LANE_MODE_OFF;

    switch (mode) {
        case APPLE_ATC_MODE_USB3_ONLY:
            l0 = APPLE_ATC_LANE_MODE_USB3;
            l1 = APPLE_ATC_LANE_MODE_USB3;
            l2 = APPLE_ATC_LANE_MODE_USB3;
            l3 = APPLE_ATC_LANE_MODE_USB3;
            break;

        case APPLE_ATC_MODE_DP_4LANE:
            l0 = APPLE_ATC_LANE_MODE_DP;
            l1 = APPLE_ATC_LANE_MODE_DP;
            l2 = APPLE_ATC_LANE_MODE_DP;
            l3 = APPLE_ATC_LANE_MODE_DP;
            break;

        case APPLE_ATC_MODE_USB3_AND_DP_2LANE:
            if (!flipped) {
                /* CC1 normal: lanes 0-1 USB3, lanes 2-3 DisplayPort */
                l0 = APPLE_ATC_LANE_MODE_USB3;
                l1 = APPLE_ATC_LANE_MODE_USB3;
                l2 = APPLE_ATC_LANE_MODE_DP;
                l3 = APPLE_ATC_LANE_MODE_DP;
            } else {
                /* CC2 flipped: lanes 0-1 DisplayPort, lanes 2-3 USB3 */
                l0 = APPLE_ATC_LANE_MODE_DP;
                l1 = APPLE_ATC_LANE_MODE_DP;
                l2 = APPLE_ATC_LANE_MODE_USB3;
                l3 = APPLE_ATC_LANE_MODE_USB3;
            }
            break;

        case APPLE_ATC_MODE_OFF:
        default:
            break;
    }

    return (l0 << APPLE_ATC_LANE_MODE_SHIFT(0u)) |
           (l1 << APPLE_ATC_LANE_MODE_SHIFT(1u)) |
           (l2 << APPLE_ATC_LANE_MODE_SHIFT(2u)) |
           (l3 << APPLE_ATC_LANE_MODE_SHIFT(3u));
}

static uint32_t atc_encode_crossbar(apple_atc_mode_t mode, bool flipped)
{
    uint32_t val = 0u;
    switch (mode) {
        case APPLE_ATC_MODE_USB3_ONLY:
            val = APPLE_ATC_CROSSBAR_PROTO_USB3;
            break;

        case APPLE_ATC_MODE_DP_4LANE:
            val = APPLE_ATC_CROSSBAR_PROTO_DP | APPLE_ATC_CROSSBAR_DP_BOTH_LANES;
            break;

        case APPLE_ATC_MODE_USB3_AND_DP_2LANE:
            val = APPLE_ATC_CROSSBAR_PROTO_USB3_DP;
            if (flipped) {
                val |= APPLE_ATC_CROSSBAR_DP_SINGLE_PINSWAP;
            }
            break;

        case APPLE_ATC_MODE_OFF:
        default:
            return APPLE_ATC_CROSSBAR_PROTO_OFF;
    }

    if (flipped) {
        val |= APPLE_ATC_CROSSBAR_ORIENT_FLIP;
    }
    return val;
}

static uint32_t atc_encode_pipehandler_mux(apple_atc_mode_t mode)
{
    switch (mode) {
        case APPLE_ATC_MODE_USB3_ONLY:
            return APPLE_ATC_PIPEHANDLER_MUX_USB3;
        case APPLE_ATC_MODE_DP_4LANE:
            return APPLE_ATC_PIPEHANDLER_MUX_DP;
        case APPLE_ATC_MODE_USB3_AND_DP_2LANE:
            return APPLE_ATC_PIPEHANDLER_MUX_USB3_DP;
        case APPLE_ATC_MODE_OFF:
        default:
            return APPLE_ATC_PIPEHANDLER_MUX_OFF;
    }
}

static uint32_t atc_encode_lane_swap(apple_atc_mode_t mode, bool flipped)
{
    if (!flipped || mode == APPLE_ATC_MODE_OFF) {
        return 0u;
    }
    uint32_t val = APPLE_ATC_LANE_SWAP_FLIP;
    if (mode == APPLE_ATC_MODE_USB3_ONLY || mode == APPLE_ATC_MODE_USB3_AND_DP_2LANE) {
        val |= APPLE_ATC_LANE_SWAP_USB3_SWAP;
    }
    if (mode == APPLE_ATC_MODE_DP_4LANE || mode == APPLE_ATC_MODE_USB3_AND_DP_2LANE) {
        val |= APPLE_ATC_LANE_SWAP_DP_SWAP;
    }
    return val;
}

static bool atc_is_dp_mode(apple_atc_mode_t mode)
{
    return (mode == APPLE_ATC_MODE_DP_4LANE || mode == APPLE_ATC_MODE_USB3_AND_DP_2LANE);
}

/* ==========================================================================
 * Public API Implementation
 * ========================================================================== */

static apple_atc_status_t atc_phy_init_internal(apple_atc_phy_t *phy,
                                                apple_soc_id_t soc_id,
                                                uint8_t port_index,
                                                const apple_atc_mmio_ops_t *ops,
                                                bool protected_port,
                                                bool monitor_only)
{
    if (phy == NULL) {
        return APPLE_ATC_ERR_INVALID_ARG;
    }

    const apple_soc_atc_profile_t *prof = apple_atc_phy_get_soc_profile(soc_id);
    if (prof == NULL) {
        return APPLE_ATC_ERR_UNSUPPORTED;
    }
    if (port_index >= prof->port_count) {
        return APPLE_ATC_ERR_INVALID_ARG;
    }

    atc_zero_bytes(phy, sizeof(*phy));
    phy->soc_id         = soc_id;
    phy->port_desc      = prof->ports[port_index];
    phy->mmio_protected = protected_port;
    phy->monitor_only   = protected_port || monitor_only;

    if (!protected_port && ops != NULL && ops->read32 != NULL && ops->write32 != NULL) {
        phy->ops = *ops;
        uint64_t mapped_len = (ops->region_size != NULL)
                                  ? ops->region_size(ops->ctx)
                                  : phy->port_desc.core_mmio_size;
        phy->mmio_available = (mapped_len >= APPLE_ATC_MMIO_MIN_SIZE);
    } else {
        phy->mmio_available = false;
    }

    phy->mode           = APPLE_ATC_MODE_OFF;
    phy->orientation    = APPLE_ATC_ORIENT_NORMAL;
    phy->pin_assignment = APPLE_DP_PIN_NONE;
    phy->link_rate      = APPLE_DP_LINK_RATE_NONE;
    phy->initialized    = true;

    return apple_atc_phy_power_down(phy);
}

apple_atc_status_t apple_atc_phy_init(apple_atc_phy_t *phy,
                                      apple_soc_id_t soc_id,
                                      uint8_t port_index,
                                      const apple_atc_mmio_ops_t *ops)
{
    return atc_phy_init_internal(phy, soc_id, port_index, ops, false, false);
}

apple_atc_status_t apple_atc_phy_init_protected(apple_atc_phy_t *phy,
                                                apple_soc_id_t soc_id,
                                                uint8_t port_index,
                                                const apple_atc_mmio_ops_t *ops)
{
    return atc_phy_init_internal(phy, soc_id, port_index, ops, true, true);
}

apple_atc_status_t apple_atc_phy_init_monitor_only(apple_atc_phy_t *phy,
                                                   apple_soc_id_t soc_id,
                                                   uint8_t port_index,
                                                   const apple_atc_mmio_ops_t *ops)
{
    return atc_phy_init_internal(phy, soc_id, port_index, ops, false, true);
}

apple_atc_status_t apple_atc_phy_set_protected(apple_atc_phy_t *phy,
                                               bool protected_port)
{
    if (phy == NULL || !phy->initialized) {
        return APPLE_ATC_ERR_NOT_INIT;
    }
    phy->mmio_protected = protected_port;
    if (protected_port) {
        phy->monitor_only = true;
    }
    return APPLE_ATC_OK;
}

apple_atc_status_t apple_atc_phy_set_monitor_only(apple_atc_phy_t *phy,
                                                  bool monitor_only)
{
    if (phy == NULL || !phy->initialized) {
        return APPLE_ATC_ERR_NOT_INIT;
    }
    phy->monitor_only = phy->mmio_protected || monitor_only;
    return APPLE_ATC_OK;
}

apple_atc_status_t apple_atc_phy_power_down(apple_atc_phy_t *phy)
{
    if (phy == NULL || !phy->initialized) {
        return APPLE_ATC_ERR_NOT_INIT;
    }

    bool had_hpd = phy->hpd_high;

    if (atc_hw_active(phy)) {
        /* Safe teardown order: deassert HPD -> disable DP link/AUX -> lanes off -> clamp PHY */
        atc_wr32(phy, APPLE_ATC_REG_DP_HPD_CTRL, APPLE_ATC_HPD_OVERRIDE_EN);
        atc_wr32(phy, APPLE_ATC_REG_DP_LINK_CFG, 0u);
        atc_wr32(phy, APPLE_ATC_REG_DP_AUX_CTRL, 0u);
        atc_wr32(phy, APPLE_ATC_REG_LANE_MODE, 0u);
        atc_wr32(phy, APPLE_ATC_REG_CROSSBAR, APPLE_ATC_CROSSBAR_PROTO_OFF);
        atc_wr32(phy, APPLE_ATC_REG_PIPEHANDLER_MUX_CTRL, APPLE_ATC_PIPEHANDLER_MUX_OFF);
        atc_wr32(phy, APPLE_ATC_REG_LANE_SWAP, 0u);
        atc_wr32(phy, APPLE_ATC_REG_POWER_CTRL, APPLE_ATC_PWR_CLAMP_EN);
    }

    phy->powered_on     = false;
    phy->mode           = APPLE_ATC_MODE_OFF;
    phy->orientation    = APPLE_ATC_ORIENT_NORMAL;
    phy->pin_assignment = APPLE_DP_PIN_NONE;
    phy->link_rate      = APPLE_DP_LINK_RATE_NONE;
    phy->aux_enabled    = false;
    phy->hpd_high       = false;
    if (had_hpd) {
        phy->hpd_transitions++;
    }
    atc_zero_bytes(&phy->dp_caps, sizeof(phy->dp_caps));
    return APPLE_ATC_OK;
}

apple_atc_status_t apple_atc_phy_configure(apple_atc_phy_t *phy,
                                           const apple_atc_config_t *cfg)
{
    if (phy == NULL || !phy->initialized) {
        return APPLE_ATC_ERR_NOT_INIT;
    }
    if (cfg == NULL) {
        return APPLE_ATC_ERR_INVALID_ARG;
    }
    if (cfg->orientation != APPLE_ATC_ORIENT_NORMAL &&
        cfg->orientation != APPLE_ATC_ORIENT_FLIPPED) {
        return APPLE_ATC_ERR_INVALID_ARG;
    }

    if (cfg->mode == APPLE_ATC_MODE_OFF) {
        phy->reconfig_count++;
        return apple_atc_phy_power_down(phy);
    }

    if (cfg->mode != APPLE_ATC_MODE_USB3_ONLY &&
        cfg->mode != APPLE_ATC_MODE_DP_4LANE &&
        cfg->mode != APPLE_ATC_MODE_USB3_AND_DP_2LANE) {
        return APPLE_ATC_ERR_INVALID_MODE;
    }

    bool flipped = (cfg->orientation == APPLE_ATC_ORIENT_FLIPPED);
    bool dp_mode = atc_is_dp_mode(cfg->mode);

    /* Resolve Pin Assignment, lane count, and DP link rate */
    apple_dp_pin_assignment_t pin = APPLE_DP_PIN_NONE;
    uint8_t dp_lanes = 0u;
    apple_dp_link_rate_t rate = APPLE_DP_LINK_RATE_NONE;
    bool aux_en = false;

    if (dp_mode) {
        if (cfg->mode == APPLE_ATC_MODE_DP_4LANE) {
            dp_lanes = 4u;
            if (cfg->pin_assignment == APPLE_DP_PIN_E) {
                pin = APPLE_DP_PIN_E;
            } else if (cfg->pin_assignment == APPLE_DP_PIN_C ||
                       cfg->pin_assignment == APPLE_DP_PIN_NONE) {
                pin = APPLE_DP_PIN_C;
            } else {
                return APPLE_ATC_ERR_INVALID_ARG;
            }
        } else {
            /* APPLE_ATC_MODE_USB3_AND_DP_2LANE -> Pin Assignment D */
            dp_lanes = 2u;
            if (cfg->pin_assignment != APPLE_DP_PIN_D &&
                cfg->pin_assignment != APPLE_DP_PIN_NONE) {
                return APPLE_ATC_ERR_INVALID_ARG;
            }
            pin = APPLE_DP_PIN_D;
        }

        rate = (cfg->link_rate == APPLE_DP_LINK_RATE_NONE)
                   ? phy->port_desc.max_dp_link_rate
                   : cfg->link_rate;
        if (!atc_is_valid_link_rate(rate)) {
            return APPLE_ATC_ERR_INVALID_ARG;
        }
        /* Clamp requested rate to port hardware ceiling */
        if ((uint32_t)rate > (uint32_t)phy->port_desc.max_dp_link_rate) {
            rate = phy->port_desc.max_dp_link_rate;
        }
        aux_en = cfg->enable_aux;
    } else {
        /* USB3_ONLY must not carry a DP pin assignment */
        if (cfg->pin_assignment != APPLE_DP_PIN_NONE) {
            return APPLE_ATC_ERR_INVALID_ARG;
        }
    }

    apple_dp_link_caps_t next_caps;
    apple_atc_status_t cap_st = apple_atc_phy_calc_dp_caps(dp_lanes,
                                                           rate,
                                                           phy->port_desc.supports_dsc,
                                                           &next_caps);
    if (cap_st != APPLE_ATC_OK) {
        return cap_st;
    }

    bool orientation_changed = phy->powered_on && (phy->orientation != cfg->orientation);
    bool mode_changed = phy->powered_on && (phy->mode != cfg->mode);

    if (atc_hw_active(phy)) {
        /* Step 1: Power up PHY & release clamp / reset if not already powered */
        if (!phy->powered_on) {
            uint32_t pwr = APPLE_ATC_PWR_PHY_EN |
                           APPLE_ATC_PWR_PLL_EN |
                           APPLE_ATC_PWR_RESET_N;
            atc_wr32(phy, APPLE_ATC_REG_POWER_CTRL, pwr);
            apple_atc_status_t poll_st = atc_poll_bits_set(
                phy,
                APPLE_ATC_REG_POWER_STATUS,
                APPLE_ATC_PWR_STAT_PLL_LOCK | APPLE_ATC_PWR_STAT_PHY_READY);
            if (poll_st != APPLE_ATC_OK) {
                /* Cable yank / PLL timeout: clamp PHY cleanly so HW & SW never diverge */
                (void)apple_atc_phy_power_down(phy);
                return poll_st;
            }
        } else if (orientation_changed || mode_changed) {
            /* Break-before-make: disable DP link & AUX before switching crossbar or CC polarity */
            if (orientation_changed && phy->hpd_high) {
                atc_wr32(phy, APPLE_ATC_REG_DP_HPD_CTRL, APPLE_ATC_HPD_OVERRIDE_EN);
            }
            atc_wr32(phy, APPLE_ATC_REG_DP_LINK_CFG, 0u);
            atc_wr32(phy, APPLE_ATC_REG_DP_AUX_CTRL, 0u);
        }

        /* Step 2: Program lane mode, ACIOPHY crossbar, pipehandler mux, and CC1/CC2 orientation swap */
        uint32_t lane_reg     = atc_encode_lane_mode(cfg->mode, flipped);
        uint32_t crossbar_reg = atc_encode_crossbar(cfg->mode, flipped);
        uint32_t mux_reg      = atc_encode_pipehandler_mux(cfg->mode);
        uint32_t swap_reg     = atc_encode_lane_swap(cfg->mode, flipped);

        atc_wr32(phy, APPLE_ATC_REG_LANE_MODE, lane_reg);
        atc_wr32(phy, APPLE_ATC_REG_CROSSBAR, crossbar_reg);
        atc_wr32(phy, APPLE_ATC_REG_PIPEHANDLER_MUX_CTRL, mux_reg);
        atc_wr32(phy, APPLE_ATC_REG_LANE_SWAP, swap_reg);

        /* Step 3: Program DisplayPort AUX / SBU polarity & DP Link Config */
        if (dp_mode) {
            uint32_t aux_reg = 0u;
            if (aux_en) {
                aux_reg = APPLE_ATC_AUX_EN | APPLE_ATC_AUX_WAKE_EN;
                if (flipped) {
                    aux_reg |= APPLE_ATC_AUX_SBU_SWAP;
                }
            }
            atc_wr32(phy, APPLE_ATC_REG_DP_AUX_CTRL, aux_reg);

            uint32_t dp_cfg = APPLE_ATC_DP_CFG_ENABLE |
                              (((uint32_t)dp_lanes << APPLE_ATC_DP_CFG_LANES_SHIFT) &
                               APPLE_ATC_DP_CFG_LANES_MASK) |
                              ((atc_link_rate_to_code(rate) << APPLE_ATC_DP_CFG_RATE_SHIFT) &
                               APPLE_ATC_DP_CFG_RATE_MASK) |
                              (((uint32_t)pin << APPLE_ATC_DP_CFG_PIN_SHIFT) &
                               APPLE_ATC_DP_CFG_PIN_MASK);
            atc_wr32(phy, APPLE_ATC_REG_DP_LINK_CFG, dp_cfg);
        } else {
            /* Non-DP mode (USB3_ONLY): ensure DP AUX, link cfg, and HPD are off */
            atc_wr32(phy, APPLE_ATC_REG_DP_HPD_CTRL, APPLE_ATC_HPD_OVERRIDE_EN);
            atc_wr32(phy, APPLE_ATC_REG_DP_LINK_CFG, 0u);
            atc_wr32(phy, APPLE_ATC_REG_DP_AUX_CTRL, 0u);
        }

        /* Step 4: Bounded poll for crossbar & pipe ready status */
        uint32_t wait_mask = APPLE_ATC_PIPE_STAT_MUX_LOCKED;
        if (cfg->mode == APPLE_ATC_MODE_USB3_ONLY ||
            cfg->mode == APPLE_ATC_MODE_USB3_AND_DP_2LANE) {
            wait_mask |= APPLE_ATC_PIPE_STAT_USB3_READY;
        }
        if (dp_mode) {
            wait_mask |= APPLE_ATC_PIPE_STAT_DP_READY;
        }
        apple_atc_status_t pipe_st = atc_poll_bits_set(phy, APPLE_ATC_REG_PIPE_STATUS, wait_mask);
        if (pipe_st != APPLE_ATC_OK) {
            /* Cable yank during link/pipe training: clamp PHY cleanly to safe OFF state */
            (void)apple_atc_phy_power_down(phy);
            return pipe_st;
        }
    }

    phy->powered_on     = true;
    phy->mode           = cfg->mode;
    phy->orientation    = cfg->orientation;
    phy->pin_assignment = pin;
    phy->link_rate      = rate;
    phy->aux_enabled    = aux_en;
    phy->dp_caps        = next_caps;
    if ((!dp_mode || orientation_changed) && phy->hpd_high) {
        phy->hpd_high = false;
        phy->hpd_transitions++;
    }
    phy->reconfig_count++;
    return APPLE_ATC_OK;
}

apple_atc_status_t apple_atc_phy_set_hpd(apple_atc_phy_t *phy,
                                         apple_dp_hpd_event_t hpd_event)
{
    if (phy == NULL || !phy->initialized) {
        return APPLE_ATC_ERR_NOT_INIT;
    }

    if (hpd_event != APPLE_DP_HPD_LOW &&
        hpd_event != APPLE_DP_HPD_HIGH &&
        hpd_event != APPLE_DP_HPD_IRQ) {
        return APPLE_ATC_ERR_INVALID_ARG;
    }

    if (hpd_event != APPLE_DP_HPD_LOW && !atc_is_dp_mode(phy->mode)) {
        return APPLE_ATC_ERR_INVALID_MODE;
    }

    if (hpd_event == APPLE_DP_HPD_LOW) {
        if (atc_hw_active(phy)) {
            atc_wr32(phy, APPLE_ATC_REG_DP_HPD_CTRL, APPLE_ATC_HPD_OVERRIDE_EN);
        }
        if (phy->hpd_high) {
            phy->hpd_high = false;
            phy->hpd_transitions++;
        }
        return APPLE_ATC_OK;
    }

    if (hpd_event == APPLE_DP_HPD_HIGH) {
        if (atc_hw_active(phy)) {
            atc_wr32(phy, APPLE_ATC_REG_DP_HPD_CTRL,
                     APPLE_ATC_HPD_OVERRIDE_EN | APPLE_ATC_HPD_HIGH);
        }
        if (!phy->hpd_high) {
            phy->hpd_high = true;
            phy->hpd_transitions++;
        }
        return APPLE_ATC_OK;
    }

    /* APPLE_DP_HPD_IRQ: short 0.5-1ms HPD IRQ pulse while link remains asserted */
    if (atc_hw_active(phy)) {
        atc_wr32(phy, APPLE_ATC_REG_DP_HPD_CTRL,
                 APPLE_ATC_HPD_OVERRIDE_EN | APPLE_ATC_HPD_HIGH | APPLE_ATC_HPD_IRQ_PULSE);
        atc_udelay(phy, 500u);
        atc_wr32(phy, APPLE_ATC_REG_DP_HPD_CTRL,
                 APPLE_ATC_HPD_OVERRIDE_EN | APPLE_ATC_HPD_HIGH);
    }
    if (!phy->hpd_high) {
        phy->hpd_high = true;
        phy->hpd_transitions++;
    }
    phy->hpd_irq_count++;
    return APPLE_ATC_OK;
}

apple_atc_status_t apple_atc_phy_get_status(const apple_atc_phy_t *phy,
                                            apple_power_dp_altmode_status_t *out_status)
{
    if (phy == NULL || !phy->initialized || out_status == NULL) {
        return APPLE_ATC_ERR_INVALID_ARG;
    }

    atc_zero_bytes(out_status, sizeof(*out_status));
    out_status->version             = APPLE_DP_ALTMODE_STATUS_VERSION;
    out_status->port_index          = phy->port_desc.port_index;
    out_status->connected           = atc_is_dp_mode(phy->mode) ? 1u : 0u;
    out_status->pin_assignment      = (uint8_t)phy->pin_assignment;
    out_status->lane_count          = phy->dp_caps.lane_count;
    out_status->link_rate_mbps      = phy->dp_caps.link_rate_mbps;
    out_status->orientation_flipped = (phy->orientation == APPLE_ATC_ORIENT_FLIPPED) ? 1u : 0u;
    out_status->hpd_high            = phy->hpd_high ? 1u : 0u;
    out_status->aux_enabled         = phy->aux_enabled ? 1u : 0u;
    out_status->usb3_concurrent     = (phy->mode == APPLE_ATC_MODE_USB3_AND_DP_2LANE) ? 1u : 0u;
    out_status->max_width           = phy->dp_caps.max_width;
    out_status->max_height          = phy->dp_caps.max_height;
    out_status->max_refresh_hz      = phy->dp_caps.max_refresh_hz;
    out_status->max_pixel_clock_khz = phy->dp_caps.max_pixel_clock_khz;
    out_status->hpd_irq_count       = phy->hpd_irq_count;
    out_status->dsc_max_width       = phy->dp_caps.dsc_max_width;
    out_status->dsc_max_height      = phy->dp_caps.dsc_max_height;
    out_status->dsc_max_refresh_hz  = phy->dp_caps.dsc_max_refresh_hz;
    return APPLE_ATC_OK;
}

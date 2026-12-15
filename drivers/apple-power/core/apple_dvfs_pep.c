/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Multi-SoC CPU Cluster DVFS & Windows PoFx PEP Core Engine
 * Pure freestanding C11 implementation (no libc, no Windows headers).
 */

#include "apple_dvfs_pep.h"

/* ==========================================================================
 * Static SoC Profiles & Exact OPP Tables
 * Verified against m1n1/src/cpufreq.c, Linux apple-soc-cpufreq, & T8112/T6041 IODT.
 * Default P-state targets 100% native turbo (clamped immediately by thermal guardrails).
 * ========================================================================== */

static const apple_soc_dvfs_profile_t g_soc_profiles[] = {
    {
        .soc_id             = APPLE_SOC_T6041,
        .soc_name           = "Apple M4 Max (T6041)",
        .cluster_count      = 3u,
        .total_cores        = 16u,
        .uses_desired2         = false,
        .uses_m2_apsc_bit      = true,
        .skip_misc_440f8       = true, /* T604x SErrors on 0x440f8 write */
        .preserve_fw_ctrl_bits = true, /* M4 family: preserve firmware BIT(23)/BIT(42) */
        .step_up_only          = true, /* PR #90: ramp up +1 P-state at a time; jump directly down */
        .boot_cpu_idx          = 0u,
        .has_active_cooling    = true,
        .default_fan_count  = 2u,
        .clusters = {
            {
                "ECPU0", APPLE_CLUSTER_E0_BASE, 4u, false, 1u, 10u, 1u, 10u, 700u, 2890u, 10u,
                { 700u, 1020u, 1320u, 1608u, 1896u, 2112u, 2328u, 2520u, 2712u, 2890u,
                  0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }
            },
            {
                "PCPU0", APPLE_CLUSTER_P0_BASE, 6u, true,  1u, 17u, 1u, 17u, 700u, 4512u, 17u,
                { 700u, 1020u, 1344u, 1668u, 1992u, 2304u, 2616u, 2904u, 3168u, 3408u,
                  3648u, 3864u, 4056u, 4224u, 4344u, 4440u, 4512u, 0u, 0u, 0u }
            },
            {
                "PCPU1", APPLE_CLUSTER_P1_BASE, 6u, true,  1u, 17u, 1u, 17u, 700u, 4512u, 17u,
                { 700u, 1020u, 1344u, 1668u, 1992u, 2304u, 2616u, 2904u, 3168u, 3408u,
                  3648u, 3864u, 4056u, 4224u, 4344u, 4440u, 4512u, 0u, 0u, 0u }
            },
            { NULL, 0ULL, 0u, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, { 0u } }
        }
    },
    {
        .soc_id             = APPLE_SOC_T6040,
        .soc_name           = "Apple M4 Pro (T6040)",
        .cluster_count      = 3u,
        .total_cores        = 14u,
        .uses_desired2         = false,
        .uses_m2_apsc_bit      = true,
        .skip_misc_440f8       = true,
        .preserve_fw_ctrl_bits = true,
        .step_up_only          = true,
        .boot_cpu_idx          = 0u,
        .has_active_cooling    = true,
        .default_fan_count     = 2u,
        .clusters = {
            {
                "ECPU0", APPLE_CLUSTER_E0_BASE, 4u, false, 1u, 10u, 1u, 10u, 700u, 2890u, 10u,
                { 700u, 1020u, 1320u, 1608u, 1896u, 2112u, 2328u, 2520u, 2712u, 2890u,
                  0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }
            },
            {
                "PCPU0", APPLE_CLUSTER_P0_BASE, 5u, true,  1u, 17u, 1u, 17u, 700u, 4512u, 17u,
                { 700u, 1020u, 1344u, 1668u, 1992u, 2304u, 2616u, 2904u, 3168u, 3408u,
                  3648u, 3864u, 4056u, 4224u, 4344u, 4440u, 4512u, 0u, 0u, 0u }
            },
            {
                "PCPU1", APPLE_CLUSTER_P1_BASE, 5u, true,  1u, 17u, 1u, 17u, 700u, 4512u, 17u,
                { 700u, 1020u, 1344u, 1668u, 1992u, 2304u, 2616u, 2904u, 3168u, 3408u,
                  3648u, 3864u, 4056u, 4224u, 4344u, 4440u, 4512u, 0u, 0u, 0u }
            },
            { NULL, 0ULL, 0u, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, { 0u } }
        }
    },
    {
        .soc_id             = APPLE_SOC_T8132,
        .soc_name           = "Apple M4 (T8132)",
        .cluster_count      = 2u,
        .total_cores        = 10u,
        .uses_desired2         = false,
        .uses_m2_apsc_bit      = true,
        .skip_misc_440f8       = true,
        .preserve_fw_ctrl_bits = true,
        .step_up_only          = true,
        .boot_cpu_idx          = 6u, /* T8132 boots on P0 (_UID=6): Win CPU 0=P0, 1..6=E0..E5, 7..9=P1..P3 */
        .has_active_cooling    = false,
        .default_fan_count     = 0u,
        .clusters = {
            {
                /* Safe fanless T8132 (Mac16,13) ECPU cap matching m1n1 hv_win_cppc.h & DsdtT8132.asl:
                 * P1..P7 (900..2808 MHz); P8 (2892 MHz) excluded to keep sustained thermals safe. */
                "ECPU0", APPLE_CLUSTER_E0_BASE, 6u, false, 1u, 7u,  1u, 7u,  900u, 2808u, 7u,
                { 900u, 1080u, 1476u, 1860u, 2172u, 2496u, 2808u, 0u,
                  0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }
            },
            {
                /* Safe fanless T8132 (Mac16,13) PCPU cap matching m1n1 hv_win_cppc.h & DsdtT8132.asl:
                 * P1..P18 (912..4104 MHz); P19/P20 (4416/4464 MHz) excluded to keep thermals safe. */
                "PCPU0", APPLE_CLUSTER_P0_BASE, 4u, true,  1u, 18u, 1u, 18u, 912u, 4104u, 18u,
                { 912u, 1260u, 1512u, 1800u, 2088u, 2352u, 2616u, 2868u, 3096u, 3300u,
                  3468u, 3624u, 3756u, 3876u, 3936u, 3984u, 4044u, 4104u, 0u, 0u }
            },
            { NULL, 0ULL, 0u, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, { 0u } },
            { NULL, 0ULL, 0u, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, { 0u } }
        }
    },
    {
        .soc_id             = APPLE_SOC_T8112,
        .soc_name           = "Apple M2 (T8112 / Air J413)",
        .cluster_count      = 2u,
        .total_cores        = 8u,
        .uses_desired2         = false,
        .uses_m2_apsc_bit      = true,
        .skip_misc_440f8       = false,
        .preserve_fw_ctrl_bits = false,
        .step_up_only          = false,
        .boot_cpu_idx          = 0u,
        .has_active_cooling    = false,
        .default_fan_count     = 0u,
        .clusters = {
            {
                /* Exact Mac14,2 T8112 live ADT voltage-states1-sram: ONLY 7 ECPU P-states (P1..P7).
                 * Writing out-of-bounds P8/P9 drops hardware E-cluster to 600 MHz APSC fallback! */
                "ECPU", APPLE_CLUSTER_E0_BASE, 4u, false, 1u, 7u,  1u, 7u,  600u, 2424u, 7u,
                { 600u, 912u, 1284u, 1752u, 2004u, 2256u, 2424u,
                  0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }
            },
            {
                /* Exact Mac14,2 T8112 live ADT voltage-states5-sram P1..P17 (P16=3408/P17=3492 boost). */
                "PCPU", APPLE_CLUSTER_P0_BASE, 4u, true,  1u, 17u, 1u, 17u, 660u, 3492u, 17u,
                { 660u, 924u, 1188u, 1452u, 1704u, 1968u, 2208u, 2400u, 2568u, 2724u,
                  2868u, 2988u, 3096u, 3204u, 3324u, 3408u, 3492u, 0u, 0u, 0u }
            },
            { NULL, 0ULL, 0u, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, { 0u } },
            { NULL, 0ULL, 0u, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, { 0u } }
        }
    },
    {
        .soc_id             = APPLE_SOC_T6020,
        .soc_name           = "Apple M2 Pro (T6020)",
        .cluster_count      = 3u,
        .total_cores        = 12u,
        .uses_desired2         = false,
        .uses_m2_apsc_bit      = true,
        .skip_misc_440f8       = false,
        .preserve_fw_ctrl_bits = false,
        .step_up_only          = false,
        .boot_cpu_idx          = 0u,
        .has_active_cooling    = true,
        .default_fan_count     = 2u,
        .clusters = {
            {
                "ECPU0", APPLE_CLUSTER_E0_BASE, 4u, false, 1u, 7u,  1u, 7u,  600u, 2424u, 7u,
                { 600u, 912u, 1284u, 1752u, 2004u, 2256u, 2424u,
                  0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }
            },
            {
                "PCPU0", APPLE_CLUSTER_P0_BASE, 4u, true,  1u, 15u, 1u, 15u, 702u, 3504u, 15u,
                { 702u, 948u, 1188u, 1452u, 1704u, 1968u, 2208u, 2400u, 2568u, 2748u,
                  2904u, 3036u, 3264u, 3408u, 3504u, 0u, 0u, 0u, 0u, 0u }
            },
            {
                "PCPU1", APPLE_CLUSTER_P1_BASE, 4u, true,  1u, 15u, 1u, 15u, 702u, 3504u, 15u,
                { 702u, 948u, 1188u, 1452u, 1704u, 1968u, 2208u, 2400u, 2568u, 2748u,
                  2904u, 3036u, 3264u, 3408u, 3504u, 0u, 0u, 0u, 0u, 0u }
            },
            { NULL, 0ULL, 0u, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, { 0u } }
        }
    },
    {
        .soc_id             = APPLE_SOC_T6021,
        .soc_name           = "Apple M2 Max (T6021)",
        .cluster_count      = 3u,
        .total_cores        = 12u,
        .uses_desired2         = false,
        .uses_m2_apsc_bit      = true,
        .skip_misc_440f8       = false,
        .preserve_fw_ctrl_bits = false,
        .step_up_only          = false,
        .boot_cpu_idx          = 0u,
        .has_active_cooling    = true,
        .default_fan_count     = 2u,
        .clusters = {
            {
                "ECPU0", APPLE_CLUSTER_E0_BASE, 4u, false, 1u, 7u,  1u, 7u,  600u, 2424u, 7u,
                { 600u, 912u, 1284u, 1752u, 2004u, 2256u, 2424u,
                  0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }
            },
            {
                "PCPU0", APPLE_CLUSTER_P0_BASE, 4u, true,  1u, 15u, 1u, 15u, 702u, 3504u, 15u,
                { 702u, 948u, 1188u, 1452u, 1704u, 1968u, 2208u, 2400u, 2568u, 2748u,
                  2904u, 3036u, 3264u, 3408u, 3504u, 0u, 0u, 0u, 0u, 0u }
            },
            {
                "PCPU1", APPLE_CLUSTER_P1_BASE, 4u, true,  1u, 15u, 1u, 15u, 702u, 3504u, 15u,
                { 702u, 948u, 1188u, 1452u, 1704u, 1968u, 2208u, 2400u, 2568u, 2748u,
                  2904u, 3036u, 3264u, 3408u, 3504u, 0u, 0u, 0u, 0u, 0u }
            },
            { NULL, 0ULL, 0u, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, { 0u } }
        }
    },
    {
        .soc_id             = APPLE_SOC_T8103,
        .soc_name           = "Apple M1 (T8103)",
        .cluster_count      = 2u,
        .total_cores        = 8u,
        .uses_desired2         = true,  /* M1 requires both DESIRED1 and DESIRED2 */
        .uses_m2_apsc_bit      = false, /* M1 uses BIT(22) */
        .skip_misc_440f8       = false,
        .preserve_fw_ctrl_bits = false,
        .step_up_only          = false,
        .boot_cpu_idx          = 0u,
        .has_active_cooling    = false,
        .default_fan_count  = 0u,
        .clusters = {
            {
                "ECPU", APPLE_CLUSTER_E0_BASE, 4u, false, 1u, 5u,  1u, 5u,  600u, 2064u, 5u,
                { 600u, 972u, 1332u, 1704u, 2064u,
                  0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }
            },
            {
                "PCPU", APPLE_CLUSTER_P0_BASE, 4u, true,  1u, 15u, 1u, 15u, 600u, 3204u, 15u,
                { 600u, 828u, 1056u, 1284u, 1500u, 1728u, 1956u, 2184u, 2388u, 2592u,
                  2772u, 2988u, 3096u, 3144u, 3204u, 0u, 0u, 0u, 0u, 0u }
            },
            { NULL, 0ULL, 0u, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, { 0u } },
            { NULL, 0ULL, 0u, false, 0u, 0u, 0u, 0u, 0u, 0u, 0u, { 0u } }
        }
    }
};

static const apple_cstate_desc_t g_cstate_table[] = {
    { APPLE_CSTATE_C1_WFI,       10u,    20u,    false }, /* 1 us latency, 2 us residency */
    { APPLE_CSTATE_C2_RETENTION, 250u,   1000u,  true  }, /* 25 us latency, 100 us residency */
    { APPLE_CSTATE_C3_POWERDOWN, 1500u,  5000u,  true  }  /* 150 us latency, 500 us residency */
};

/* ==========================================================================
 * Internal Helpers
 * ========================================================================== */

static uint32_t dvfs_extract_pstate(uint64_t reg_val)
{
    return (uint32_t)((reg_val & APPLE_CLUSTER_PSTATE_DESIRED1_MASK) >>
                      APPLE_CLUSTER_PSTATE_DESIRED1_SHIFT);
}

static bool dvfs_mmio_covers(const apple_dvfs_pep_t *pep,
                             uint32_t cluster_idx,
                             uint64_t offset,
                             uint64_t width)
{
    if (pep->ops.region_size == NULL) {
        return true;
    }
    uint64_t sz = pep->ops.region_size(pep->ops.ctx, cluster_idx);
    if (sz == 0ULL || offset > sz || (sz - offset) < width) {
        return false;
    }
    return true;
}

static void dvfs_init_ps_table_apsc(const apple_dvfs_pep_t *pep,
                                    uint32_t cluster_idx,
                                    const apple_cluster_state_t *cl,
                                    bool only_if_zero)
{
    if (pep->profile.soc_id == APPLE_SOC_T8112) {
        uint64_t ps_lo_off = APPLE_CLUSTER_T8112_PS_TABLE_OFF +
                             (uint64_t)cl->desc.apsc_pstate * APPLE_CLUSTER_T8112_PS_STRIDE;
        uint64_t ps_hi_off = ps_lo_off + sizeof(uint64_t);
        if (dvfs_mmio_covers(pep, cluster_idx, APPLE_CLUSTER_T8112_APSC_HI_OFF, sizeof(uint64_t)) &&
            dvfs_mmio_covers(pep, cluster_idx, ps_hi_off, sizeof(uint64_t))) {
            if (only_if_zero) {
                uint64_t cur_lo = pep->ops.read64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_T8112_APSC_LO_OFF);
                uint64_t cur_hi = pep->ops.read64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_T8112_APSC_HI_OFF);
                if (cur_lo != 0ULL || cur_hi != 0ULL) {
                    return;
                }
            }
            uint64_t lo = pep->ops.read64(pep->ops.ctx, cluster_idx, ps_lo_off);
            uint64_t hi = pep->ops.read64(pep->ops.ctx, cluster_idx, ps_hi_off);
            if (lo != 0ULL || hi != 0ULL) {
                pep->ops.write64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_T8112_APSC_LO_OFF, lo);
                pep->ops.write64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_T8112_APSC_HI_OFF, hi);
            }
        }
    } else if (pep->profile.soc_id == APPLE_SOC_T8103) {
        uint64_t ps_lo_off = APPLE_CLUSTER_T8103_PS_TABLE_OFF +
                             (uint64_t)cl->desc.apsc_pstate * APPLE_CLUSTER_T8103_PS_STRIDE;
        uint64_t ps_hi_off = ps_lo_off + sizeof(uint64_t);
        if (dvfs_mmio_covers(pep, cluster_idx, APPLE_CLUSTER_T8103_APSC_HI_OFF, sizeof(uint64_t)) &&
            dvfs_mmio_covers(pep, cluster_idx, ps_hi_off, sizeof(uint64_t))) {
            if (only_if_zero) {
                uint64_t cur_lo = pep->ops.read64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_T8103_APSC_LO_OFF);
                uint64_t cur_hi = pep->ops.read64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_T8103_APSC_HI_OFF);
                if (cur_lo != 0ULL || cur_hi != 0ULL) {
                    return;
                }
            }
            uint64_t lo = pep->ops.read64(pep->ops.ctx, cluster_idx, ps_lo_off);
            uint64_t hi = pep->ops.read64(pep->ops.ctx, cluster_idx, ps_hi_off);
            if (lo != 0ULL || hi != 0ULL) {
                pep->ops.write64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_T8103_APSC_LO_OFF, lo);
                pep->ops.write64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_T8103_APSC_HI_OFF, hi);
            }
        }
    }
}

static bool dvfs_has_extended_mmio(const apple_dvfs_pep_t *pep, uint32_t cluster_idx)
{
    if (pep->profile.soc_id == APPLE_SOC_T8112) {
        return dvfs_mmio_covers(pep, cluster_idx, APPLE_CLUSTER_T8112_APSC_HI_OFF, sizeof(uint64_t));
    }
    if (pep->profile.soc_id == APPLE_SOC_T8103) {
        return dvfs_mmio_covers(pep, cluster_idx, APPLE_CLUSTER_T8103_APSC_HI_OFF, sizeof(uint64_t));
    }
    return dvfs_mmio_covers(pep, cluster_idx, APPLE_CLUSTER_MISC_INIT_OFF, sizeof(uint64_t));
}

static apple_dvfs_status_t dvfs_poll_clear(const apple_dvfs_pep_t *pep,
                                           uint32_t cluster_idx,
                                           uint64_t offset,
                                           uint64_t mask,
                                           uint32_t timeout_us)
{
    uint32_t elapsed = 0u;
    for (;;) {
        uint64_t v = pep->ops.read64(pep->ops.ctx, cluster_idx, offset);
        if ((v & mask) == 0ULL) {
            return APPLE_DVFS_OK;
        }
        if (elapsed >= timeout_us) {
            return APPLE_DVFS_ERR_TIMEOUT;
        }
        if (pep->ops.udelay != NULL) {
            pep->ops.udelay(pep->ops.ctx, 1u);
        }
        elapsed++;
    }
}

static uint32_t dvfs_snap_unskipped_pstate(const apple_cluster_desc_t *desc,
                                           uint32_t skip_state_mask,
                                           uint32_t pstate,
                                           bool round_down_only)
{
    if (desc == NULL) {
        return 1u;
    }
    if (pstate < desc->min_pstate) {
        pstate = desc->min_pstate;
    }
    if (pstate > desc->max_pstate) {
        pstate = desc->max_pstate;
    }
    if (skip_state_mask == 0u || pstate >= 32u || (skip_state_mask & (1u << pstate)) == 0u) {
        return pstate;
    }

    uint32_t down = pstate;
    while (down > desc->min_pstate && down < 32u && (skip_state_mask & (1u << down)) != 0u) {
        down--;
    }
    if (down < 32u && (skip_state_mask & (1u << down)) == 0u) {
        return down;
    }
    if (!round_down_only) {
        uint32_t up = pstate;
        while (up < desc->max_pstate && up < 32u && (skip_state_mask & (1u << up)) != 0u) {
            up++;
        }
        if (up < 32u && (skip_state_mask & (1u << up)) == 0u) {
            return up;
        }
    }
    return desc->min_pstate;
}

static bool dvfs_aggregate_active_siblings_pct(const apple_cluster_state_t *cl, uint32_t *out_pct)
{
    if (cl == NULL || out_pct == NULL) {
        return false;
    }
    uint32_t active_voters = cl->active_core_mask & cl->core_desired_mask;
    if (active_voters == 0u) {
        return false;
    }

    uint32_t max_pct = 0u;
    uint32_t limit = (cl->desc.core_count < APPLE_DVFS_MAX_CORES_PER_CLUSTER)
                         ? cl->desc.core_count
                         : APPLE_DVFS_MAX_CORES_PER_CLUSTER;
    for (uint32_t c = 0u; c < limit; c++) {
        if ((active_voters & (1u << c)) != 0u && cl->core_desired_perf_pct[c] > max_pct) {
            max_pct = cl->core_desired_perf_pct[c];
        }
    }
    *out_pct = max_pct;
    return true;
}

static bool dvfs_ctrl_bits_intact(const apple_dvfs_pep_t *pep,
                                  uint64_t before_reg,
                                  uint64_t after_reg)
{
    uint64_t allowed = APPLE_CLUSTER_PSTATE_DESIRED1_MASK |
                       APPLE_CLUSTER_PSTATE_SET |
                       APPLE_CLUSTER_PSTATE_BUSY |
                       APPLE_CLUSTER_PSTATE_APSC_BUSY;
    if (pep->profile.uses_desired2) {
        allowed |= APPLE_CLUSTER_PSTATE_DESIRED2_MASK;
    }
    return (((after_reg ^ before_reg) & ~allowed) == 0ULL);
}

static apple_dvfs_status_t dvfs_program_pstate(apple_dvfs_pep_t *pep,
                                               uint32_t cluster_idx,
                                               uint32_t pstate)
{
    apple_cluster_state_t *cl = &pep->clusters[cluster_idx];
    if (pstate < cl->desc.min_pstate || pstate > cl->desc.max_pstate) {
        return APPLE_DVFS_ERR_RANGE;
    }
    if (pstate < 32u && (cl->skip_state_mask & (1u << pstate)) != 0u) {
        return APPLE_DVFS_ERR_RANGE;
    }
    if (cl->faulted) {
        return APPLE_DVFS_ERR_HW_FAULT;
    }

    if (!cl->mmio_available) {
        /* Safe degraded mode when cluster MMIO bank is absent/unmapped */
        if (cl->current_pstate != pstate) {
            cl->current_pstate = pstate;
            cl->transition_count++;
        }
        return APPLE_DVFS_OK;
    }

    /* PR #90: Always wait for any prior hardware transition BUSY to clear before encoding. */
    apple_dvfs_status_t st = dvfs_poll_clear(pep, cluster_idx,
                                             APPLE_CLUSTER_PSTATE_OFF,
                                             APPLE_CLUSTER_PSTATE_BUSY,
                                             APPLE_DVFS_SWITCH_TIMEOUT_US);
    if (st != APPLE_DVFS_OK) {
        if (!pep->el2_cppc_coexist) {
            cl->faulted = true;
        }
        return st;
    }

    uint64_t reg = pep->ops.read64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_PSTATE_OFF);
    uint32_t cur_ps = dvfs_extract_pstate(reg);
    if (cur_ps == pstate) {
        cl->current_pstate = pstate;
        return APPLE_DVFS_OK;
    }

    for (uint32_t steps = 0u; cur_ps != pstate && steps <= APPLE_DVFS_MAX_PSTATES; steps++) {
        uint32_t next_ps = 0u;
        if (!apple_dvfs_plan_next_step(pep, cluster_idx, cur_ps, pstate, &next_ps)) {
            return APPLE_DVFS_ERR_RANGE;
        }

        uint64_t before_reg = reg;
        uint64_t next_reg = before_reg;
        if (pep->profile.uses_desired2) {
            next_reg &= ~APPLE_CLUSTER_PSTATE_DESIRED2_MASK;
            next_reg |= (((uint64_t)next_ps << APPLE_CLUSTER_PSTATE_DESIRED2_SHIFT) &
                         APPLE_CLUSTER_PSTATE_DESIRED2_MASK);
        }

        next_reg &= ~APPLE_CLUSTER_PSTATE_DESIRED1_MASK;
        next_reg |= APPLE_CLUSTER_PSTATE_SET |
                    (((uint64_t)next_ps << APPLE_CLUSTER_PSTATE_DESIRED1_SHIFT) &
                     APPLE_CLUSTER_PSTATE_DESIRED1_MASK);

        pep->ops.write64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_PSTATE_OFF, next_reg);

        st = dvfs_poll_clear(pep, cluster_idx,
                             APPLE_CLUSTER_PSTATE_OFF,
                             APPLE_CLUSTER_PSTATE_BUSY,
                             APPLE_DVFS_SWITCH_TIMEOUT_US);
        if (st != APPLE_DVFS_OK) {
            if (!pep->el2_cppc_coexist) {
                cl->faulted = true;
            }
            return st;
        }

        uint64_t after_reg = pep->ops.read64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_PSTATE_OFF);
        if (!apple_dvfs_verify_pstate_readback(pep, before_reg, after_reg, next_ps)) {
            if (pep->el2_cppc_coexist &&
                (after_reg & APPLE_CLUSTER_PSTATE_BUSY) == 0ULL &&
                dvfs_ctrl_bits_intact(pep, before_reg, after_reg)) {
                /* Benign concurrent EL2 CPPC write won the race: sync cache without faulting. */
                uint32_t live_ps = dvfs_extract_pstate(after_reg);
                if (live_ps >= cl->desc.min_pstate && live_ps <= cl->desc.max_pstate) {
                    cl->current_pstate = live_ps;
                }
                return APPLE_DVFS_OK;
            }
            cl->faulted = true;
            return APPLE_DVFS_ERR_HW_FAULT;
        }

        reg = after_reg;
        cur_ps = next_ps;
        cl->current_pstate = cur_ps;
        cl->transition_count++;
    }

    if (cur_ps != pstate) {
        if (!pep->el2_cppc_coexist) {
            cl->faulted = true;
        }
        return APPLE_DVFS_ERR_HW_FAULT;
    }
    return APPLE_DVFS_OK;
}

static apple_dvfs_status_t dvfs_apply_effective_perf(apple_dvfs_pep_t *pep, uint32_t cluster_idx)
{
    apple_cluster_state_t *cl = &pep->clusters[cluster_idx];

    uint32_t eff_ceiling = cl->thermal_ceiling_pct;
    if (pep->global_thermal_ceiling_pct < eff_ceiling) {
        eff_ceiling = pep->global_thermal_ceiling_pct;
    }

    uint32_t eff_pct = cl->requested_perf_pct;
    if (eff_pct > eff_ceiling) {
        eff_pct = eff_ceiling;
    }

    cl->effective_perf_pct = eff_pct;
    uint32_t raw_target = apple_dvfs_perf_pct_to_pstate(&cl->desc, eff_pct);
    cl->target_pstate = dvfs_snap_unskipped_pstate(&cl->desc,
                                                   cl->skip_state_mask,
                                                   raw_target,
                                                   eff_ceiling < 100u);

    if (cl->in_deep_idle) {
        /* Keep cluster parked at APSC P-state until a core wakes up. */
        return APPLE_DVFS_OK;
    }

    return dvfs_program_pstate(pep, cluster_idx, cl->target_pstate);
}

/* ==========================================================================
 * Public API Implementation
 * ========================================================================== */

const apple_soc_dvfs_profile_t *apple_dvfs_get_soc_profile(apple_soc_id_t soc_id)
{
    size_t count = sizeof(g_soc_profiles) / sizeof(g_soc_profiles[0]);
    for (size_t i = 0u; i < count; i++) {
        if (g_soc_profiles[i].soc_id == soc_id) {
            return &g_soc_profiles[i];
        }
    }
    return NULL;
}

apple_soc_id_t apple_dvfs_detect_soc(uint32_t midr_part,
                                     uint32_t cluster_count,
                                     uint32_t cpu_count)
{
    /* M4 Pro (Brava Chop E=0x54, P=0x55) */
    if (midr_part == 0x54u || midr_part == 0x55u) {
        return APPLE_SOC_T6040;
    }
    /* M4 Max / M4 Pro (Brava E=0x58, P=0x59) */
    if (midr_part == 0x58u || midr_part == 0x59u) {
        if (cpu_count > 0u && cpu_count <= 14u) {
            return APPLE_SOC_T6040;
        }
        return APPLE_SOC_T6041;
    }
    /* M4 (Donan E=0x52, P=0x53) */
    if (midr_part == 0x52u || midr_part == 0x53u) {
        return APPLE_SOC_T8132;
    }
    /* M2 Pro / M2 Max (Rhodes E=0x34/0x35/0x38/0x39 or Blizzard/Avalanche with 3 clusters) */
    if (midr_part == 0x34u || midr_part == 0x35u || midr_part == 0x38u || midr_part == 0x39u) {
        return APPLE_SOC_T6021;
    }
    if (midr_part == 0x32u || midr_part == 0x33u) {
        if (cluster_count >= 3u || cpu_count >= 10u) {
            return APPLE_SOC_T6021;
        }
        return APPLE_SOC_T8112;
    }
    /* M1 (Icestorm=0x22, Firestorm=0x23) */
    if (midr_part == 0x22u || midr_part == 0x23u) {
        return APPLE_SOC_T8103;
    }

    /* Fallback when MIDR PartNum is unavailable: infer from topology */
    if (cluster_count >= 3u) {
        return (cpu_count >= 14u) ? APPLE_SOC_T6041 : APPLE_SOC_T6021;
    }
    if (cpu_count >= 10u) {
        return APPLE_SOC_T8132;
    }
    return APPLE_SOC_T8112;
}

uint32_t apple_dvfs_perf_pct_to_pstate(const apple_cluster_desc_t *desc, uint32_t perf_pct)
{
    if (desc == NULL) {
        return 1u;
    }
    if (perf_pct >= 100u) {
        return desc->max_pstate;
    }
    if (perf_pct == 0u || desc->max_pstate <= desc->min_pstate) {
        return desc->min_pstate;
    }
    /* Map percentage linearly in MHz over [min_freq_mhz, max_freq_mhz] when OPP MHz table
     * is populated so dense top-end turbo bins (e.g. M4 3.5-4.1 GHz) are never compressed. */
    if (desc->opp_count > 0u && desc->max_freq_mhz > desc->min_freq_mhz) {
        uint32_t fspan = desc->max_freq_mhz - desc->min_freq_mhz;
        uint32_t target_mhz = desc->min_freq_mhz + ((perf_pct * fspan + 50u) / 100u);
        return apple_dvfs_mhz_to_pstate(desc, 0u, target_mhz);
    }
    uint32_t span = desc->max_pstate - desc->min_pstate;
    uint32_t delta = (perf_pct * span + 50u) / 100u;
    uint32_t pstate = desc->min_pstate + delta;
    if (pstate > desc->max_pstate) {
        pstate = desc->max_pstate;
    }
    return pstate;
}

uint32_t apple_dvfs_pstate_to_perf_pct(const apple_cluster_desc_t *desc, uint32_t pstate)
{
    if (desc == NULL || desc->max_pstate <= desc->min_pstate) {
        return 100u;
    }
    if (pstate <= desc->min_pstate) {
        return 0u;
    }
    if (pstate >= desc->max_pstate) {
        return 100u;
    }
    if (desc->opp_count > 0u && desc->max_freq_mhz > desc->min_freq_mhz) {
        uint32_t mhz = apple_dvfs_pstate_to_freq_mhz(desc, pstate);
        if (mhz <= desc->min_freq_mhz) {
            return 0u;
        }
        if (mhz >= desc->max_freq_mhz) {
            return 100u;
        }
        uint32_t fspan = desc->max_freq_mhz - desc->min_freq_mhz;
        return ((mhz - desc->min_freq_mhz) * 100u + (fspan / 2u)) / fspan;
    }
    uint32_t span = desc->max_pstate - desc->min_pstate;
    return ((pstate - desc->min_pstate) * 100u + (span / 2u)) / span;
}

uint32_t apple_dvfs_pstate_to_freq_mhz(const apple_cluster_desc_t *desc, uint32_t pstate)
{
    if (desc == NULL || desc->max_pstate <= desc->min_pstate) {
        return 0u;
    }
    if (pstate <= desc->min_pstate) {
        return desc->min_freq_mhz;
    }
    if (pstate >= desc->max_pstate) {
        return desc->max_freq_mhz;
    }

    /* Use exact per-SoC OPP table when populated */
    uint32_t idx = pstate - desc->min_pstate;
    if (desc->opp_count > 0u && idx < desc->opp_count && idx < APPLE_DVFS_MAX_PSTATES &&
        desc->opp_freq_mhz[idx] > 0u) {
        return desc->opp_freq_mhz[idx];
    }

    uint32_t span = desc->max_pstate - desc->min_pstate;
    uint32_t fspan = desc->max_freq_mhz - desc->min_freq_mhz;
    return desc->min_freq_mhz + ((pstate - desc->min_pstate) * fspan) / span;
}

uint32_t apple_dvfs_mhz_to_pstate(const apple_cluster_desc_t *desc,
                                  uint32_t skip_state_mask,
                                  uint32_t freq_mhz)
{
    if (desc == NULL || desc->min_pstate == 0u || desc->max_pstate < desc->min_pstate) {
        return 1u;
    }
    uint32_t lo = dvfs_snap_unskipped_pstate(desc, skip_state_mask, desc->min_pstate, false);
    uint32_t hi = dvfs_snap_unskipped_pstate(desc, skip_state_mask, desc->max_pstate, true);
    if (freq_mhz <= apple_dvfs_pstate_to_freq_mhz(desc, lo)) {
        return lo;
    }
    if (freq_mhz >= apple_dvfs_pstate_to_freq_mhz(desc, hi)) {
        return hi;
    }

    uint32_t best_state = lo;
    uint32_t best_dist = 0xFFFFFFFFu;
    uint32_t best_mhz = 0u;
    for (uint32_t s = lo; s <= hi; s++) {
        if (s < 32u && (skip_state_mask & (1u << s)) != 0u) {
            continue;
        }
        uint32_t cur_mhz = apple_dvfs_pstate_to_freq_mhz(desc, s);
        uint32_t dist = (cur_mhz >= freq_mhz) ? (cur_mhz - freq_mhz) : (freq_mhz - cur_mhz);
        if (dist < best_dist || (dist == best_dist && cur_mhz > best_mhz)) {
            best_dist = dist;
            best_mhz = cur_mhz;
            best_state = s;
        }
    }
    return best_state;
}

bool apple_dvfs_plan_next_step(const apple_dvfs_pep_t *pep,
                               uint32_t cluster_idx,
                               uint32_t current_pstate,
                               uint32_t target_pstate,
                               uint32_t *out_next_pstate)
{
    if (pep == NULL || out_next_pstate == NULL || cluster_idx >= pep->profile.cluster_count) {
        return false;
    }
    const apple_cluster_state_t *cl = &pep->clusters[cluster_idx];
    if (cl->desc.min_pstate == 0u ||
        target_pstate < cl->desc.min_pstate ||
        target_pstate > cl->desc.max_pstate) {
        return false;
    }
    if (target_pstate < 32u && (cl->skip_state_mask & (1u << target_pstate)) != 0u) {
        return false;
    }
    if (current_pstate > APPLE_DVFS_MAX_PSTATES) {
        return false;
    }

    if (current_pstate == target_pstate) {
        *out_next_pstate = target_pstate;
        return true;
    }

    if (pep->profile.step_up_only && target_pstate > current_pstate) {
        uint32_t next = current_pstate + 1u;
        if (next < cl->desc.min_pstate) {
            next = cl->desc.min_pstate;
        }
        while (next < target_pstate && next < cl->desc.max_pstate && next < 32u &&
               (cl->skip_state_mask & (1u << next)) != 0u) {
            next++;
        }
        if (next > target_pstate) {
            next = target_pstate;
        }
        *out_next_pstate = next;
        return true;
    }

    *out_next_pstate = target_pstate;
    return true;
}

bool apple_dvfs_verify_pstate_readback(const apple_dvfs_pep_t *pep,
                                       uint64_t before_reg,
                                       uint64_t after_reg,
                                       uint32_t expected_pstate)
{
    if (pep == NULL) {
        return false;
    }
    if ((after_reg & APPLE_CLUSTER_PSTATE_BUSY) != 0ULL) {
        return false;
    }
    if (dvfs_extract_pstate(after_reg) != expected_pstate) {
        return false;
    }

    uint64_t allowed = APPLE_CLUSTER_PSTATE_DESIRED1_MASK |
                       APPLE_CLUSTER_PSTATE_SET |
                       APPLE_CLUSTER_PSTATE_BUSY |
                       APPLE_CLUSTER_PSTATE_APSC_BUSY;
    if (pep->profile.uses_desired2) {
        allowed |= APPLE_CLUSTER_PSTATE_DESIRED2_MASK;
    }
    if (((after_reg ^ before_reg) & ~allowed) != 0ULL) {
        return false;
    }
    return true;
}

apple_dvfs_status_t apple_dvfs_apply_adt_opp_pairs(apple_dvfs_pep_t *pep,
                                                   uint32_t cluster_idx,
                                                   const uint32_t *raw_pairs,
                                                   uint32_t pair_count)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (cluster_idx >= pep->profile.cluster_count) {
        return APPLE_DVFS_ERR_RANGE;
    }
    if (raw_pairs == NULL || pair_count < 2u || pair_count > APPLE_DVFS_MAX_PSTATES) {
        return APPLE_DVFS_ERR_INVALID_ARG;
    }

    apple_cluster_state_t *cl = &pep->clusters[cluster_idx];
    uint32_t state0 = cl->desc.min_pstate;
    if (state0 == 0u || state0 > APPLE_DVFS_MAX_PSTATES) {
        return APPLE_DVFS_ERR_RANGE;
    }

    uint32_t first_raw = raw_pairs[0];
    if (first_raw == 0u) {
        return APPLE_DVFS_ERR_INVALID_ARG;
    }
    /* CPU clocks sit between 100 MHz and 10 GHz: kHz <= 10^7, Hz > 10^7. */
    bool is_hz = (first_raw > 10000000u);
    uint32_t decoded[APPLE_DVFS_MAX_PSTATES];
    uint32_t peak_mhz = 0u;

    for (uint32_t i = 0u; i < pair_count; i++) {
        uint32_t raw = raw_pairs[i * 2u];
        uint32_t mhz = 0u;
        if (is_hz) {
            if (raw < 100000000u) {
                return APPLE_DVFS_ERR_RANGE;
            }
            mhz = (raw + 500000u) / 1000000u;
        } else {
            if (raw < 100000u || raw > 10000000u) {
                return APPLE_DVFS_ERR_RANGE;
            }
            mhz = (raw + 500u) / 1000u;
        }
        if (mhz < 100u || mhz > 10000u) {
            return APPLE_DVFS_ERR_RANGE;
        }
        /* Allow small real dominated dips (e.g. P19 slightly < P18), reject wildly corrupt drops. */
        if (i > 0u && mhz < (peak_mhz / 2u)) {
            return APPLE_DVFS_ERR_RANGE;
        }
        if (mhz > peak_mhz) {
            peak_mhz = mhz;
        }
        decoded[i] = mhz;
    }

    uint32_t adt_max = state0 + pair_count - 1u;
    if (adt_max > APPLE_DVFS_MAX_PSTATES) {
        adt_max = APPLE_DVFS_MAX_PSTATES;
    }
    uint32_t eff_min = cl->desc.min_pstate;
    /* Cap max_pstate to the live ADT entry count (never exceed static or live silicon bounds). */
    uint32_t eff_max = (adt_max < cl->desc.max_pstate) ? adt_max : cl->desc.max_pstate;
    if (eff_max < eff_min) {
        return APPLE_DVFS_ERR_RANGE;
    }

    uint32_t skip_mask = 0u;
    uint32_t running_peak = 0u;
    for (uint32_t ps = eff_min; ps <= eff_max; ps++) {
        uint32_t mhz = decoded[ps - state0];
        if (mhz <= running_peak) {
            skip_mask |= (1u << ps);
        } else {
            running_peak = mhz;
        }
    }
    while (eff_max > eff_min && (skip_mask & (1u << eff_max)) != 0u) {
        skip_mask &= ~(1u << eff_max);
        eff_max--;
    }

    uint32_t eff_count = eff_max - eff_min + 1u;
    for (uint32_t i = 0u; i < APPLE_DVFS_MAX_PSTATES; i++) {
        cl->desc.opp_freq_mhz[i] = (i < eff_count) ? decoded[i] : 0u;
    }
    cl->desc.max_pstate     = eff_max;
    cl->desc.default_pstate = eff_max;
    cl->desc.opp_count      = eff_count;
    cl->desc.min_freq_mhz   = cl->desc.opp_freq_mhz[0];
    cl->desc.max_freq_mhz   = cl->desc.opp_freq_mhz[eff_count - 1u];
    cl->skip_state_mask     = skip_mask;
    cl->adt_opp_applied     = true;

    if (cl->target_pstate > eff_max ||
        (cl->target_pstate < 32u && (skip_mask & (1u << cl->target_pstate)) != 0u) ||
        cl->current_pstate > eff_max ||
        (cl->current_pstate < 32u && (skip_mask & (1u << cl->current_pstate)) != 0u)) {
        return dvfs_apply_effective_perf(pep, cluster_idx);
    }
    return APPLE_DVFS_OK;
}

static apple_dvfs_status_t dvfs_init_internal(apple_dvfs_pep_t *pep,
                                              apple_soc_id_t soc_id,
                                              const apple_dvfs_mmio_ops_t *ops,
                                              bool passive_attach)
{
    if (pep == NULL || ops == NULL || ops->read64 == NULL || ops->write64 == NULL) {
        return APPLE_DVFS_ERR_INVALID_ARG;
    }

    const apple_soc_dvfs_profile_t *prof = apple_dvfs_get_soc_profile(soc_id);
    if (prof == NULL) {
        return APPLE_DVFS_ERR_UNSUPPORTED;
    }

    /* Freestanding zero-init */
    uint8_t *raw = (uint8_t *)pep;
    for (size_t i = 0u; i < sizeof(*pep); i++) {
        raw[i] = 0u;
    }

    pep->profile = *prof;
    pep->ops = *ops;
    pep->global_thermal_ceiling_pct = 100u;
    pep->thermal_zone = APPLE_DVFS_THERMAL_NORMAL;
    pep->el2_cppc_coexist = passive_attach;

    uint64_t apsc_dis_bit = pep->profile.uses_m2_apsc_bit
                                ? APPLE_CLUSTER_PSTATE_M2_APSC_DIS
                                : APPLE_CLUSTER_PSTATE_M1_APSC_DIS;

    for (uint32_t i = 0u; i < pep->profile.cluster_count; i++) {
        apple_cluster_state_t *cl = &pep->clusters[i];
        cl->desc = pep->profile.clusters[i];
        cl->thermal_ceiling_pct = 100u;
        cl->requested_perf_pct = apple_dvfs_pstate_to_perf_pct(&cl->desc, cl->desc.default_pstate);
        cl->effective_perf_pct = cl->requested_perf_pct;
        cl->target_pstate = cl->desc.default_pstate;
        cl->active_core_mask = (cl->desc.core_count >= 32u)
                                   ? 0xFFFFFFFFu
                                   : ((1u << cl->desc.core_count) - 1u);
        cl->cluster_cstate = APPLE_CSTATE_C0_ACTIVE;
        cl->in_deep_idle = false;
        cl->mmio_available = dvfs_mmio_covers(pep, i, APPLE_CLUSTER_PSTATE_OFF, sizeof(uint64_t));
        cl->extended_mmio_ready = cl->mmio_available && dvfs_has_extended_mmio(pep, i);

        if (!cl->mmio_available) {
            /* Absent/unmapped cluster MMIO: track target P-state in software without faulting */
            cl->current_pstate = cl->desc.default_pstate;
            continue;
        }

        /* Detect warm handoff (m1n1 already initialized cluster DVFS / APSC) */
        uint64_t init_val = pep->ops.read64(pep->ops.ctx, i, APPLE_CLUSTER_PSTATE_OFF);
        uint32_t cur_ps = dvfs_extract_pstate(init_val);
        bool pstate_valid = (cur_ps >= cl->desc.min_pstate && cur_ps <= cl->desc.max_pstate);
        bool apsc_running = pep->profile.preserve_fw_ctrl_bits
                                ? pstate_valid
                                : (((init_val & apsc_dis_bit) == 0ULL) &&
                                   ((init_val & APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL) != 0ULL) &&
                                   pstate_valid);

        if (passive_attach) {
            /* Passive EL2 CPPC v3 coexistence: snapshot live hardware P-state without
             * writing CLUSTER_PSTATE or any DVFS boot registers. */
            cl->warm_attached = apsc_running;
            cl->current_pstate = (cur_ps >= cl->desc.min_pstate && cur_ps <= cl->desc.max_pstate)
                                     ? cur_ps
                                     : cl->desc.default_pstate;
            cl->target_pstate = cl->current_pstate;
            cl->requested_perf_pct = apple_dvfs_pstate_to_perf_pct(&cl->desc, cl->current_pstate);
            cl->effective_perf_pct = cl->requested_perf_pct;
            continue;
        }

        if (apsc_running) {
            cl->warm_attached = true;
            /* Ensure any in-flight transition finishes before boosting to turbo */
            apple_dvfs_status_t wst = dvfs_poll_clear(pep, i, APPLE_CLUSTER_PSTATE_OFF,
                                                      APPLE_CLUSTER_PSTATE_BUSY,
                                                      APPLE_DVFS_SWITCH_TIMEOUT_US);
            if (wst != APPLE_DVFS_OK) {
                return wst;
            }
            /* If expanded 0x80000 aperture is mapped, ensure APSC P-state table entry
             * at 0x7FFE8/0x7FFF0 (T8112) or 0x70210/0x70218 (T8103) is populated if zero. */
            if (!pep->profile.skip_misc_440f8 && cl->extended_mmio_ready) {
                dvfs_init_ps_table_apsc(pep, i, cl, true);
            }
        } else {
            /* 1. Park at APSC P-state before enabling APSC features (per m1n1) */
            apple_dvfs_status_t st = dvfs_program_pstate(pep, i, cl->desc.apsc_pstate);
            if (st != APPLE_DVFS_OK) {
                return st;
            }

            /* 2. Enable APSC & fixed-frequency PLL relock in CLUSTER_PSTATE (M1/M2 only).
             * On T8132/T604x (M4 family), NEVER clear BIT(23) or set BIT(42): preserve
             * iBoot/m1n1 firmware control bits intact. */
            if (!pep->profile.preserve_fw_ctrl_bits) {
                uint64_t val = pep->ops.read64(pep->ops.ctx, i, APPLE_CLUSTER_PSTATE_OFF);
                val &= ~apsc_dis_bit;
                val |= APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL;
                pep->ops.write64(pep->ops.ctx, i, APPLE_CLUSTER_PSTATE_OFF, val);

                st = dvfs_poll_clear(pep, i, APPLE_CLUSTER_PSTATE_OFF,
                                     APPLE_CLUSTER_PSTATE_APSC_BUSY,
                                     APPLE_DVFS_SWITCH_TIMEOUT_US);
                if (st != APPLE_DVFS_OK) {
                    return st;
                }
            }

            /* 3. Chip-specific APSC snooze, misc 0x440F8, and expanded 0x78000/0x70000 table init.
             * Skipped on T604x (SErrors on 0x440F8) and guarded per-offset so 0x40000 stays safe. */
            if (!pep->profile.skip_misc_440f8) {
                if (dvfs_mmio_covers(pep, i, APPLE_CLUSTER_MISC_INIT_OFF, sizeof(uint64_t))) {
                    pep->ops.write64(pep->ops.ctx, i, APPLE_CLUSTER_MISC_INIT_OFF, 1ULL);
                }
                if (dvfs_mmio_covers(pep, i, APPLE_CLUSTER_APSC_SNOOZE_OFF, sizeof(uint64_t))) {
                    uint64_t snooze = pep->ops.read64(pep->ops.ctx, i, APPLE_CLUSTER_APSC_SNOOZE_OFF);
                    snooze |= APPLE_CLUSTER_APSC_SNOOZE_EN;
                    pep->ops.write64(pep->ops.ctx, i, APPLE_CLUSTER_APSC_SNOOZE_OFF, snooze);
                }
                dvfs_init_ps_table_apsc(pep, i, cl, false);
            }
        }

        /* 4. Ramp cluster to its default turbo P-state (100% native frequency) */
        apple_dvfs_status_t st = dvfs_program_pstate(pep, i, cl->desc.default_pstate);
        if (st != APPLE_DVFS_OK) {
            return st;
        }
    }

    pep->initialized = true;
    return APPLE_DVFS_OK;
}

apple_dvfs_status_t apple_dvfs_init(apple_dvfs_pep_t *pep,
                                    apple_soc_id_t soc_id,
                                    const apple_dvfs_mmio_ops_t *ops)
{
    return dvfs_init_internal(pep, soc_id, ops, false);
}

apple_dvfs_status_t apple_dvfs_init_passive(apple_dvfs_pep_t *pep,
                                            apple_soc_id_t soc_id,
                                            const apple_dvfs_mmio_ops_t *ops)
{
    return dvfs_init_internal(pep, soc_id, ops, true);
}

bool apple_dvfs_bind_el2_senr(apple_dvfs_pep_t *pep,
                              const apple_dvfs_senr_ops_t *senr_ops)
{
    if (pep == NULL || !pep->initialized) {
        return false;
    }
    pep->el2_owns_thermal_standby = false;
    pep->senr_ops.read32  = NULL;
    pep->senr_ops.write32 = NULL;
    pep->senr_ops.ctx     = NULL;

    if (senr_ops == NULL || senr_ops->read32 == NULL || senr_ops->write32 == NULL) {
        return false;
    }

    uint32_t scap = senr_ops->read32(senr_ops->ctx, APPLE_EL2_SENR_SCAP_OFF);
    if ((scap & APPLE_EL2_SENR_MAGIC_MASK) != APPLE_EL2_SENR_MAGIC_VAL) {
        return false;
    }

    pep->senr_ops = *senr_ops;
    if (pep->el2_cppc_coexist) {
        uint32_t senr_caps = senr_ops->read32(senr_ops->ctx, APPLE_EL2_SENR_CAPS_OFF);
        if ((senr_caps & APPLE_EL2_SENR_CAP_CPPC_OWNS_THERM_STANDBY) != 0u) {
            pep->el2_owns_thermal_standby = true;
            /* Establish clean unthrottled & awake boot state in EL2 SENR registers */
            senr_ops->write32(senr_ops->ctx, APPLE_EL2_SENR_THERM_CAP_PCT_OFF,
                              pep->global_thermal_ceiling_pct);
            senr_ops->write32(senr_ops->ctx, APPLE_EL2_SENR_STANDBY_FLOOR_OFF,
                              pep->standby_floor_active ? 1u : 0u);
        }
    }
    return pep->el2_owns_thermal_standby;
}

bool apple_dvfs_el2_owns_thermal_standby(const apple_dvfs_pep_t *pep)
{
    return (pep != NULL && pep->initialized &&
            pep->el2_cppc_coexist && pep->el2_owns_thermal_standby);
}

apple_dvfs_status_t apple_dvfs_set_standby_floor(apple_dvfs_pep_t *pep, bool clamp_floor)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }

    pep->standby_floor_active = clamp_floor;

    /* Modern EL2 CPPC v3 owns thermal ceiling & standby floor: write SENR +0x6C ONLY,
     * NEVER touch raw CLUSTER_PSTATE from EL1! */
    if (pep->el2_cppc_coexist && pep->el2_owns_thermal_standby &&
        pep->senr_ops.write32 != NULL) {
        pep->senr_ops.write32(pep->senr_ops.ctx,
                              APPLE_EL2_SENR_STANDBY_FLOOR_OFF,
                              clamp_floor ? 1u : 0u);
        return APPLE_DVFS_OK;
    }

    apple_dvfs_status_t first_err = APPLE_DVFS_OK;
    if (pep->el2_cppc_coexist) {
        /* Older m1n1 fallback (SENR_CAPS bit 0 == 0): clamp to P1 on standby entry,
         * and CLEANLY restore pre-standby hardware CLUSTER_PSTATE on wake instead of
         * leaving silicon permanently stuck at P1 until PPM changes desired freq. */
        for (uint32_t i = 0u; i < pep->profile.cluster_count; i++) {
            apple_cluster_state_t *cl = &pep->clusters[i];
            if (clamp_floor) {
                uint32_t hw_ps = cl->current_pstate;
                if (cl->mmio_available) {
                    uint64_t val = pep->ops.read64(pep->ops.ctx, i, APPLE_CLUSTER_PSTATE_OFF);
                    uint32_t live_ps = dvfs_extract_pstate(val);
                    if (live_ps >= cl->desc.min_pstate && live_ps <= cl->desc.max_pstate) {
                        hw_ps = live_ps;
                    }
                }
                if (!cl->standby_clamped) {
                    cl->pre_standby_pstate =
                        (hw_ps >= cl->desc.min_pstate && hw_ps <= cl->desc.max_pstate)
                            ? hw_ps
                            : cl->desc.default_pstate;
                    cl->standby_clamped = true;
                }
                uint32_t floor_ps = dvfs_snap_unskipped_pstate(&cl->desc,
                                                               cl->skip_state_mask,
                                                               cl->desc.min_pstate,
                                                               false);
                apple_dvfs_status_t st = dvfs_program_pstate(pep, i, floor_ps);
                if (st != APPLE_DVFS_OK && first_err == APPLE_DVFS_OK) {
                    first_err = st;
                }
            } else if (cl->standby_clamped) {
                cl->standby_clamped = false;
                uint32_t restore_ps = cl->pre_standby_pstate;
                if (restore_ps <= cl->desc.min_pstate || restore_ps > cl->desc.max_pstate) {
                    restore_ps = cl->desc.default_pstate;
                }
                uint32_t eff_ceiling = cl->thermal_ceiling_pct;
                if (pep->global_thermal_ceiling_pct < eff_ceiling) {
                    eff_ceiling = pep->global_thermal_ceiling_pct;
                }
                if (eff_ceiling < 100u) {
                    uint32_t raw_cap = apple_dvfs_perf_pct_to_pstate(&cl->desc, eff_ceiling);
                    uint32_t cap_ps = dvfs_snap_unskipped_pstate(&cl->desc,
                                                                 cl->skip_state_mask,
                                                                 raw_cap,
                                                                 true);
                    if (restore_ps > cap_ps) {
                        cl->pre_clamp_pstate = restore_ps;
                        cl->thermal_clamped = true;
                        restore_ps = cap_ps;
                    }
                }
                restore_ps = dvfs_snap_unskipped_pstate(&cl->desc,
                                                        cl->skip_state_mask,
                                                        restore_ps,
                                                        true);
                apple_dvfs_status_t st = dvfs_program_pstate(pep, i, restore_ps);
                if (st != APPLE_DVFS_OK && first_err == APPLE_DVFS_OK) {
                    first_err = st;
                }
            }
        }
        return first_err;
    }

    /* Legacy EL1-owned DVFS mode (EL2 CPPC absent) */
    for (uint32_t i = 0u; i < pep->profile.cluster_count; i++) {
        apple_cluster_state_t *cl = &pep->clusters[i];
        if (clamp_floor) {
            if (!cl->standby_clamped) {
                cl->pre_standby_perf_pct = cl->requested_perf_pct;
                cl->standby_clamped = true;
            }
            apple_dvfs_status_t st = apple_dvfs_set_cluster_perf_pct(pep, i, 0u);
            if (st != APPLE_DVFS_OK && first_err == APPLE_DVFS_OK) {
                first_err = st;
            }
        } else {
            cl->standby_clamped = false;
            uint32_t restore_pct = (cl->pre_standby_perf_pct < 100u) ? 100u : cl->pre_standby_perf_pct;
            apple_dvfs_status_t st = apple_dvfs_set_cluster_perf_pct(pep, i, restore_pct);
            if (st != APPLE_DVFS_OK && first_err == APPLE_DVFS_OK) {
                first_err = st;
            }
        }
    }
    return first_err;
}

apple_dvfs_status_t apple_dvfs_set_pstate_raw(apple_dvfs_pep_t *pep,
                                              uint32_t cluster_idx,
                                              uint32_t pstate)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (cluster_idx >= pep->profile.cluster_count) {
        return APPLE_DVFS_ERR_RANGE;
    }
    return dvfs_program_pstate(pep, cluster_idx, pstate);
}

apple_dvfs_status_t apple_dvfs_read_pstate_raw(const apple_dvfs_pep_t *pep,
                                               uint32_t cluster_idx,
                                               uint32_t *out_pstate)
{
    if (pep == NULL || !pep->initialized || out_pstate == NULL) {
        return APPLE_DVFS_ERR_INVALID_ARG;
    }
    if (cluster_idx >= pep->profile.cluster_count) {
        return APPLE_DVFS_ERR_RANGE;
    }
    if (!pep->clusters[cluster_idx].mmio_available) {
        *out_pstate = pep->clusters[cluster_idx].current_pstate;
        return APPLE_DVFS_OK;
    }
    uint64_t val = pep->ops.read64(pep->ops.ctx, cluster_idx, APPLE_CLUSTER_PSTATE_OFF);
    *out_pstate = dvfs_extract_pstate(val);
    return APPLE_DVFS_OK;
}

apple_dvfs_status_t apple_dvfs_set_cluster_perf_pct(apple_dvfs_pep_t *pep,
                                                    uint32_t cluster_idx,
                                                    uint32_t perf_pct)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (cluster_idx >= pep->profile.cluster_count) {
        return APPLE_DVFS_ERR_RANGE;
    }
    if (perf_pct > 100u) {
        perf_pct = 100u;
    }

    pep->clusters[cluster_idx].core_desired_mask = 0u;
    pep->clusters[cluster_idx].requested_perf_pct = perf_pct;
    pep->clusters[cluster_idx].low_load_ms = 0u;
    return dvfs_apply_effective_perf(pep, cluster_idx);
}

apple_dvfs_status_t apple_dvfs_set_core_perf_pct(apple_dvfs_pep_t *pep,
                                                 uint32_t cluster_idx,
                                                 uint32_t core_idx,
                                                 uint32_t perf_pct)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (cluster_idx >= pep->profile.cluster_count) {
        return APPLE_DVFS_ERR_RANGE;
    }
    apple_cluster_state_t *cl = &pep->clusters[cluster_idx];
    if (core_idx >= cl->desc.core_count || core_idx >= APPLE_DVFS_MAX_CORES_PER_CLUSTER) {
        return APPLE_DVFS_ERR_RANGE;
    }
    if (perf_pct > 100u) {
        perf_pct = 100u;
    }

    /* PR #118 SW_ANY cluster aggregation: record calling core's desired perf, mark it
     * active (C0), and program max(desired) across all active (!idle) voting siblings so
     * an idle/low-load sibling can never drag a saturated sibling's clock domain down. */
    cl->core_desired_perf_pct[core_idx] = perf_pct;
    cl->core_desired_mask |= (1u << core_idx);
    cl->core_cstates[core_idx] = APPLE_CSTATE_C0_ACTIVE;
    cl->active_core_mask |= (1u << core_idx);
    cl->cluster_cstate = APPLE_CSTATE_C0_ACTIVE;
    cl->in_deep_idle = false;

    uint32_t agg_pct = perf_pct;
    (void)dvfs_aggregate_active_siblings_pct(cl, &agg_pct);

    cl->requested_perf_pct = agg_pct;
    cl->low_load_ms = 0u;
    return dvfs_apply_effective_perf(pep, cluster_idx);
}

apple_dvfs_status_t apple_dvfs_set_cpu_perf_pct(apple_dvfs_pep_t *pep,
                                                uint32_t cpu_index,
                                                uint32_t perf_pct)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    uint32_t cluster_idx = 0u;
    uint32_t core_idx = 0u;
    if (!apple_dvfs_resolve_cpu_topology(pep, cpu_index, &cluster_idx, &core_idx)) {
        return APPLE_DVFS_ERR_RANGE;
    }
    return apple_dvfs_set_core_perf_pct(pep, cluster_idx, core_idx, perf_pct);
}

apple_dvfs_status_t apple_dvfs_set_core_perf_mhz(apple_dvfs_pep_t *pep,
                                                 uint32_t cluster_idx,
                                                 uint32_t core_idx,
                                                 uint32_t freq_mhz)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (cluster_idx >= pep->profile.cluster_count) {
        return APPLE_DVFS_ERR_RANGE;
    }
    const apple_cluster_state_t *cl = &pep->clusters[cluster_idx];
    if (core_idx >= cl->desc.core_count || core_idx >= APPLE_DVFS_MAX_CORES_PER_CLUSTER) {
        return APPLE_DVFS_ERR_RANGE;
    }
    uint32_t pstate = apple_dvfs_mhz_to_pstate(&cl->desc, cl->skip_state_mask, freq_mhz);
    uint32_t perf_pct = apple_dvfs_pstate_to_perf_pct(&cl->desc, pstate);
    return apple_dvfs_set_core_perf_pct(pep, cluster_idx, core_idx, perf_pct);
}

uint32_t apple_dvfs_get_cluster_sw_any_perf_pct(const apple_dvfs_pep_t *pep,
                                                uint32_t cluster_idx)
{
    if (pep == NULL || !pep->initialized || cluster_idx >= pep->profile.cluster_count) {
        return 0u;
    }
    const apple_cluster_state_t *cl = &pep->clusters[cluster_idx];
    uint32_t agg_pct = cl->requested_perf_pct;
    (void)dvfs_aggregate_active_siblings_pct(cl, &agg_pct);
    return agg_pct;
}

apple_dvfs_status_t apple_dvfs_boost_all_turbo(apple_dvfs_pep_t *pep)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }

    apple_dvfs_status_t first_err = APPLE_DVFS_OK;
    for (uint32_t i = 0u; i < pep->profile.cluster_count; i++) {
        pep->clusters[i].core_desired_mask = 0u;
        pep->clusters[i].requested_perf_pct = 100u;
        pep->clusters[i].low_load_ms = 0u;
        apple_dvfs_status_t st = dvfs_apply_effective_perf(pep, i);
        if (st != APPLE_DVFS_OK && first_err == APPLE_DVFS_OK) {
            first_err = st;
        }
    }
    return first_err;
}

apple_dvfs_status_t apple_dvfs_governor_tick(apple_dvfs_pep_t *pep,
                                             uint32_t cluster_idx,
                                             uint32_t load_pct,
                                             uint32_t dt_ms)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (cluster_idx >= pep->profile.cluster_count) {
        return APPLE_DVFS_ERR_RANGE;
    }
    if (load_pct > 100u) {
        load_pct = 100u;
    }
    if (dt_ms == 0u) {
        dt_ms = APPLE_DVFS_GOVERNOR_TICK_MS;
    }

    apple_cluster_state_t *cl = &pep->clusters[cluster_idx];
    cl->last_load_pct = load_pct;

    /*
     * Fast 50 ms utilization-driven DVFS governor (macOS CLPC-style):
     *   - >= 50% cluster util -> instant 100% turbo (clamped by thermal ceiling)
     *   - 15..49% util        -> smooth proportional ramp (25..95%), instant ramp-up
     *                            and gentle ramp-down (max -25% per tick)
     *   - < 15% low load      -> step down smoothly during brief lulls (< 150 ms),
     *                            then drop to 0% (P1: 600 MHz E / 660 MHz P) once
     *                            low load persists for >= 150 ms (~150-200 ms)
     */
    uint32_t desired_pct;
    if (load_pct >= APPLE_DVFS_GOV_TURBO_LOAD_PCT) {
        cl->low_load_ms = 0u;
        desired_pct = 100u;
    } else if (load_pct >= APPLE_DVFS_GOV_LOW_LOAD_PCT) {
        cl->low_load_ms = 0u;
        uint32_t target = 25u + ((load_pct - APPLE_DVFS_GOV_LOW_LOAD_PCT) * 70u) /
                                    (APPLE_DVFS_GOV_TURBO_LOAD_PCT - APPLE_DVFS_GOV_LOW_LOAD_PCT);
        if (target > 95u) {
            target = 95u;
        }
        if (target >= cl->requested_perf_pct) {
            desired_pct = target;
        } else {
            uint32_t step_down = (cl->requested_perf_pct > 25u)
                                     ? (cl->requested_perf_pct - 25u)
                                     : 0u;
            desired_pct = (step_down > target) ? step_down : target;
        }
    } else {
        uint32_t next_low = (cl->low_load_ms <= (10000u - dt_ms))
                                ? (cl->low_load_ms + dt_ms)
                                : 10000u;
        cl->low_load_ms = next_low;
        if (next_low >= APPLE_DVFS_GOV_IDLE_HOLD_MS) {
            desired_pct = 0u; /* P1 minimum idle frequency */
        } else if (cl->requested_perf_pct > 60u) {
            desired_pct = cl->requested_perf_pct - 35u;
        } else if (cl->requested_perf_pct > 25u) {
            desired_pct = 25u;
        } else {
            desired_pct = cl->requested_perf_pct;
        }
    }

    cl->core_desired_mask = 0u;
    cl->requested_perf_pct = desired_pct;
    return dvfs_apply_effective_perf(pep, cluster_idx);
}

apple_dvfs_status_t apple_dvfs_governor_step(apple_dvfs_pep_t *pep,
                                             uint32_t cluster_idx,
                                             uint32_t load_pct)
{
    return apple_dvfs_governor_tick(pep, cluster_idx, load_pct, APPLE_DVFS_GOVERNOR_TICK_MS);
}

bool apple_dvfs_resolve_cpu_topology(const apple_dvfs_pep_t *pep,
                                     uint32_t cpu_index,
                                     uint32_t *out_cluster,
                                     uint32_t *out_core)
{
    if (pep == NULL || !pep->initialized) {
        return false;
    }

    /* Windows assigns logical CPU 0 to the BSP (ACPI _UID == boot_cpu_idx) and
     * enumerates all remaining MADT GICC entries in ascending _UID order.
     * On T8132 (boot_cpu_idx = 6, 6E + 4P):
     *   Win CPU 0    -> _UID 6    -> cluster 1 (PCPU0), core 0 (P0)
     *   Win CPU 1..6 -> _UID 0..5 -> cluster 0 (ECPU0), core 0..5 (E0..E5)
     *   Win CPU 7..9 -> _UID 7..9 -> cluster 1 (PCPU0), core 1..3 (P1..P3) */
    uint32_t phys_uid = cpu_index;
    uint32_t boot_idx = pep->profile.boot_cpu_idx;
    if (boot_idx > 0u && boot_idx < pep->profile.total_cores) {
        if (cpu_index == 0u) {
            phys_uid = boot_idx;
        } else if (cpu_index <= boot_idx) {
            phys_uid = cpu_index - 1u;
        }
    }

    uint32_t cursor = 0u;
    for (uint32_t c = 0u; c < pep->profile.cluster_count; c++) {
        uint32_t count = pep->profile.clusters[c].core_count;
        if (phys_uid < cursor + count) {
            if (out_cluster != NULL) {
                *out_cluster = c;
            }
            if (out_core != NULL) {
                *out_core = phys_uid - cursor;
            }
            return true;
        }
        cursor += count;
    }
    return false;
}

void apple_dvfs_util_tracker_init(apple_dvfs_util_tracker_t *tracker)
{
    if (tracker == NULL) {
        return;
    }
    uint8_t *raw = (uint8_t *)tracker;
    for (size_t i = 0u; i < sizeof(*tracker); i++) {
        raw[i] = 0u;
    }
}

apple_dvfs_status_t apple_dvfs_util_sample_and_govern(
    apple_dvfs_pep_t *pep,
    apple_dvfs_util_tracker_t *tracker,
    const apple_cpu_time_sample_t *samples,
    uint32_t sample_count,
    uint32_t dt_ms,
    uint32_t out_cluster_load_pct[APPLE_DVFS_MAX_CLUSTERS])
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (tracker == NULL || samples == NULL || sample_count == 0u) {
        return APPLE_DVFS_ERR_INVALID_ARG;
    }

    uint32_t n = (sample_count > APPLE_DVFS_MAX_CPUS) ? APPLE_DVFS_MAX_CPUS : sample_count;
    uint32_t cluster_load[APPLE_DVFS_MAX_CLUSTERS] = { 0u, 0u, 0u, 0u };

    if (!tracker->has_prev || tracker->cpu_count != n) {
        for (uint32_t k = 0u; k < n; k++) {
            tracker->prev[k] = samples[k];
        }
        tracker->cpu_count = n;
        tracker->has_prev = true;
        if (out_cluster_load_pct != NULL) {
            for (uint32_t c = 0u; c < APPLE_DVFS_MAX_CLUSTERS; c++) {
                out_cluster_load_pct[c] = 0u;
            }
        }
        return APPLE_DVFS_OK;
    }

    for (uint32_t k = 0u; k < n; k++) {
        /* Windows SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION: KernelTime includes IdleTime. */
        uint64_t cur_total  = samples[k].kernel_100ns + samples[k].user_100ns;
        uint64_t prev_total = tracker->prev[k].kernel_100ns + tracker->prev[k].user_100ns;
        uint64_t d_total    = (cur_total >= prev_total) ? (cur_total - prev_total) : 0ULL;
        uint64_t d_idle     = (samples[k].idle_100ns >= tracker->prev[k].idle_100ns)
                                  ? (samples[k].idle_100ns - tracker->prev[k].idle_100ns)
                                  : 0ULL;
        if (d_idle > d_total) {
            d_idle = d_total;
        }
        uint64_t d_busy = d_total - d_idle;
        uint32_t util = 0u;
        if (d_total > 0ULL) {
            uint64_t scaled = (d_busy * 100ULL + (d_total / 2ULL)) / d_total;
            util = (scaled > 100ULL) ? 100u : (uint32_t)scaled;
        }
        tracker->prev[k] = samples[k];

        uint32_t cl_idx = 0u;
        uint32_t core_idx = 0u;
        if (apple_dvfs_resolve_cpu_topology(pep, k, &cl_idx, &core_idx) &&
            cl_idx < APPLE_DVFS_MAX_CLUSTERS) {
            /* Per-cluster peak utilization: one busy thread bursts its cluster to turbo */
            if (util > cluster_load[cl_idx]) {
                cluster_load[cl_idx] = util;
            }
        }
    }

    if (out_cluster_load_pct != NULL) {
        for (uint32_t c = 0u; c < APPLE_DVFS_MAX_CLUSTERS; c++) {
            out_cluster_load_pct[c] = cluster_load[c];
        }
    }

    apple_dvfs_status_t first_err = APPLE_DVFS_OK;
    for (uint32_t c = 0u; c < pep->profile.cluster_count; c++) {
        apple_dvfs_status_t st = apple_dvfs_governor_tick(pep, c, cluster_load[c], dt_ms);
        if (st != APPLE_DVFS_OK && first_err == APPLE_DVFS_OK) {
            first_err = st;
        }
    }
    return first_err;
}

void apple_pep_proc_table_init(apple_pep_proc_table_t *table, const apple_dvfs_pep_t *pep)
{
    if (table == NULL) {
        return;
    }
    uint8_t *raw = (uint8_t *)table;
    for (size_t i = 0u; i < sizeof(*table); i++) {
        raw[i] = 0u;
    }
    if (pep != NULL && pep->initialized) {
        uint32_t total = pep->profile.total_cores;
        table->total_cpus = (total > APPLE_DVFS_MAX_CPUS) ? APPLE_DVFS_MAX_CPUS : total;
    }
}

static bool pep_table_cpu_in_use(const apple_pep_proc_table_t *table, uint32_t cpu_index)
{
    for (uint32_t i = 0u; i < APPLE_DVFS_MAX_CPUS; i++) {
        if (table->entries[i].in_use && table->entries[i].cpu_index == cpu_index) {
            return true;
        }
    }
    return false;
}

bool apple_pep_proc_table_register(apple_pep_proc_table_t *table,
                                   const apple_dvfs_pep_t *pep,
                                   uint64_t handle,
                                   uint32_t cpu_index,
                                   uint32_t *out_cluster,
                                   uint32_t *out_core)
{
    if (table == NULL || pep == NULL || !pep->initialized || handle == 0ULL) {
        return false;
    }
    uint32_t cl_idx = 0u;
    uint32_t core_idx = 0u;
    if (!apple_dvfs_resolve_cpu_topology(pep, cpu_index, &cl_idx, &core_idx)) {
        return false;
    }

    uint32_t free_slot = APPLE_DVFS_MAX_CPUS;
    for (uint32_t i = 0u; i < APPLE_DVFS_MAX_CPUS; i++) {
        if (table->entries[i].in_use) {
            if (table->entries[i].handle == handle) {
                table->entries[i].cpu_index   = cpu_index;
                table->entries[i].cluster_idx = cl_idx;
                table->entries[i].core_idx    = core_idx;
                if (out_cluster != NULL) {
                    *out_cluster = cl_idx;
                }
                if (out_core != NULL) {
                    *out_core = core_idx;
                }
                return true;
            }
        } else if (free_slot == APPLE_DVFS_MAX_CPUS) {
            free_slot = i;
        }
    }

    if (free_slot >= APPLE_DVFS_MAX_CPUS) {
        return false;
    }

    table->entries[free_slot].handle      = handle;
    table->entries[free_slot].cpu_index   = cpu_index;
    table->entries[free_slot].cluster_idx = cl_idx;
    table->entries[free_slot].core_idx    = core_idx;
    table->entries[free_slot].in_use      = true;
    table->count++;

    if (out_cluster != NULL) {
        *out_cluster = cl_idx;
    }
    if (out_core != NULL) {
        *out_core = core_idx;
    }
    return true;
}

bool apple_pep_proc_table_lookup(const apple_pep_proc_table_t *table,
                                 uint64_t handle,
                                 uint32_t *out_cpu_index,
                                 uint32_t *out_cluster,
                                 uint32_t *out_core)
{
    if (table == NULL || handle == 0ULL) {
        return false;
    }
    for (uint32_t i = 0u; i < APPLE_DVFS_MAX_CPUS; i++) {
        if (table->entries[i].in_use && table->entries[i].handle == handle) {
            if (out_cpu_index != NULL) {
                *out_cpu_index = table->entries[i].cpu_index;
            }
            if (out_cluster != NULL) {
                *out_cluster = table->entries[i].cluster_idx;
            }
            if (out_core != NULL) {
                *out_core = table->entries[i].core_idx;
            }
            return true;
        }
    }
    return false;
}

bool apple_pep_proc_table_bind_hint(apple_pep_proc_table_t *table,
                                    const apple_dvfs_pep_t *pep,
                                    uint64_t handle,
                                    uint32_t cpu_hint,
                                    uint32_t *out_cpu_index,
                                    uint32_t *out_cluster,
                                    uint32_t *out_core)
{
    if (table == NULL || pep == NULL || !pep->initialized || handle == 0ULL) {
        return false;
    }
    if (apple_pep_proc_table_lookup(table, handle, out_cpu_index, out_cluster, out_core)) {
        return true;
    }

    uint32_t max_cpus = (table->total_cpus > 0u) ? table->total_cpus : pep->profile.total_cores;
    if (max_cpus > APPLE_DVFS_MAX_CPUS) {
        max_cpus = APPLE_DVFS_MAX_CPUS;
    }

    uint32_t chosen_cpu = APPLE_PEP_CPU_HINT_AUTO;
    if (cpu_hint < max_cpus && !pep_table_cpu_in_use(table, cpu_hint)) {
        chosen_cpu = cpu_hint;
    } else if (handle < (uint64_t)max_cpus && !pep_table_cpu_in_use(table, (uint32_t)handle)) {
        chosen_cpu = (uint32_t)handle;
    } else {
        for (uint32_t cpu = 0u; cpu < max_cpus; cpu++) {
            if (!pep_table_cpu_in_use(table, cpu)) {
                chosen_cpu = cpu;
                break;
            }
        }
    }

    if (chosen_cpu >= max_cpus) {
        return false;
    }

    if (!apple_pep_proc_table_register(table, pep, handle, chosen_cpu, out_cluster, out_core)) {
        return false;
    }
    if (out_cpu_index != NULL) {
        *out_cpu_index = chosen_cpu;
    }
    return true;
}

bool apple_pep_proc_table_unregister(apple_pep_proc_table_t *table, uint64_t handle)
{
    if (table == NULL || handle == 0ULL) {
        return false;
    }
    for (uint32_t i = 0u; i < APPLE_DVFS_MAX_CPUS; i++) {
        if (table->entries[i].in_use && table->entries[i].handle == handle) {
            table->entries[i].in_use      = false;
            table->entries[i].handle      = 0ULL;
            table->entries[i].cpu_index   = 0u;
            table->entries[i].cluster_idx = 0u;
            table->entries[i].core_idx    = 0u;
            if (table->count > 0u) {
                table->count--;
            }
            return true;
        }
    }
    return false;
}

apple_dvfs_status_t apple_dvfs_set_cluster_thermal_ceiling(apple_dvfs_pep_t *pep,
                                                           uint32_t cluster_idx,
                                                           uint32_t ceiling_pct)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (cluster_idx >= pep->profile.cluster_count) {
        return APPLE_DVFS_ERR_RANGE;
    }
    if (ceiling_pct > 100u) {
        ceiling_pct = 100u;
    }

    pep->clusters[cluster_idx].thermal_ceiling_pct = ceiling_pct;
    return dvfs_apply_effective_perf(pep, cluster_idx);
}

apple_dvfs_status_t apple_dvfs_set_global_thermal_ceiling(apple_dvfs_pep_t *pep,
                                                          uint32_t ceiling_pct)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (ceiling_pct > 100u) {
        ceiling_pct = 100u;
    }

    pep->global_thermal_ceiling_pct = ceiling_pct;
    apple_dvfs_status_t first_err = APPLE_DVFS_OK;
    for (uint32_t i = 0u; i < pep->profile.cluster_count; i++) {
        apple_dvfs_status_t st = dvfs_apply_effective_perf(pep, i);
        if (st != APPLE_DVFS_OK && first_err == APPLE_DVFS_OK) {
            first_err = st;
        }
    }
    return first_err;
}

apple_dvfs_status_t apple_dvfs_clamp_thermal_ceiling(apple_dvfs_pep_t *pep,
                                                     uint32_t ceiling_pct)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (ceiling_pct > 100u) {
        ceiling_pct = 100u;
    }

    pep->global_thermal_ceiling_pct = ceiling_pct;

    /* Modern EL2 CPPC v3 owns thermal ceiling & standby floor: write SENR +0x68 ONLY
     * and NEVER read or write raw CLUSTER_PSTATE from EL1! */
    if (pep->el2_cppc_coexist && pep->el2_owns_thermal_standby &&
        pep->senr_ops.write32 != NULL) {
        pep->senr_ops.write32(pep->senr_ops.ctx, APPLE_EL2_SENR_THERM_CAP_PCT_OFF, ceiling_pct);
        return APPLE_DVFS_OK;
    }

    apple_dvfs_status_t first_err = APPLE_DVFS_OK;
    if (ceiling_pct >= 100u) {
        /* Unthrottled: restore any cluster previously clamped by EL1 on older m1n1
         * (prevents silicon staying permanently stuck at a low clamped P-state),
         * then perform ZERO CLUSTER_PSTATE MMIO accesses in steady state. */
        for (uint32_t i = 0u; i < pep->profile.cluster_count; i++) {
            apple_cluster_state_t *cl = &pep->clusters[i];
            if (!cl->thermal_clamped || cl->in_deep_idle) {
                continue;
            }
            cl->thermal_clamped = false;
            uint32_t restore_ps = cl->pre_clamp_pstate;
            if (restore_ps <= cl->desc.min_pstate || restore_ps > cl->desc.max_pstate) {
                restore_ps = cl->desc.default_pstate;
            }
            restore_ps = dvfs_snap_unskipped_pstate(&cl->desc,
                                                    cl->skip_state_mask,
                                                    restore_ps,
                                                    true);
            if (!cl->mmio_available) {
                if (cl->current_pstate < restore_ps) {
                    cl->current_pstate = restore_ps;
                    cl->transition_count++;
                }
                continue;
            }
            uint64_t val = pep->ops.read64(pep->ops.ctx, i, APPLE_CLUSTER_PSTATE_OFF);
            uint32_t hw_ps = dvfs_extract_pstate(val);
            if (hw_ps < restore_ps) {
                apple_dvfs_status_t st = dvfs_program_pstate(pep, i, restore_ps);
                if (st != APPLE_DVFS_OK && first_err == APPLE_DVFS_OK) {
                    first_err = st;
                }
            } else if (hw_ps >= cl->desc.min_pstate && hw_ps <= cl->desc.max_pstate) {
                cl->current_pstate = hw_ps;
            }
        }
        return first_err;
    }

    for (uint32_t i = 0u; i < pep->profile.cluster_count; i++) {
        apple_cluster_state_t *cl = &pep->clusters[i];
        uint32_t eff_ceiling = cl->thermal_ceiling_pct;
        if (ceiling_pct < eff_ceiling) {
            eff_ceiling = ceiling_pct;
        }
        if (eff_ceiling >= 100u || cl->in_deep_idle) {
            continue;
        }

        uint32_t raw_cap = apple_dvfs_perf_pct_to_pstate(&cl->desc, eff_ceiling);
        uint32_t cap_pstate = dvfs_snap_unskipped_pstate(&cl->desc,
                                                         cl->skip_state_mask,
                                                         raw_cap,
                                                         true);
        if (!cl->mmio_available) {
            if (cl->current_pstate > cap_pstate) {
                if (!cl->thermal_clamped || cl->current_pstate > cl->pre_clamp_pstate) {
                    cl->pre_clamp_pstate = cl->current_pstate;
                    cl->thermal_clamped = true;
                }
                cl->current_pstate = cap_pstate;
                cl->transition_count++;
            }
            continue;
        }

        uint64_t val = pep->ops.read64(pep->ops.ctx, i, APPLE_CLUSTER_PSTATE_OFF);
        uint32_t hw_ps = dvfs_extract_pstate(val);
        if (hw_ps >= cl->desc.min_pstate && hw_ps <= cl->desc.max_pstate) {
            cl->current_pstate = hw_ps;
        }
        if (hw_ps > cap_pstate) {
            if (!cl->thermal_clamped || hw_ps > cl->pre_clamp_pstate) {
                cl->pre_clamp_pstate = (hw_ps <= cl->desc.max_pstate) ? hw_ps : cl->desc.default_pstate;
                cl->thermal_clamped = true;
            }
            apple_dvfs_status_t st = dvfs_program_pstate(pep, i, cap_pstate);
            if (st != APPLE_DVFS_OK && first_err == APPLE_DVFS_OK) {
                first_err = st;
            }
        }
    }
    return first_err;
}

uint32_t apple_dvfs_eval_thermal_temp(apple_dvfs_pep_t *pep,
                                      int32_t temp_deci_c,
                                      bool sensor_failed)
{
    if (pep == NULL || !pep->initialized) {
        return 100u;
    }

    pep->last_temp_dc = temp_deci_c;

    if (sensor_failed) {
        pep->thermal_zone = APPLE_DVFS_THERMAL_HARD_GUARD;
        uint32_t safe_pct = pep->profile.has_active_cooling
                                ? 50u
                                : APPLE_DVFS_FANLESS_SENSOR_LOSS_PCT;
        pep->global_thermal_ceiling_pct = safe_pct;
        return safe_pct;
    }

    /* Unified SoC thermal guardrail curves:
     *   Active-cooled (T6041/T6040/T602x, 5.0 C hysteresis):
     *     >= 105.0 C -> HARD_GUARD (emergency 20% floor)
     *     >=  95.0 C -> SOFT_THROTTLE (75% @ 95 C stepping down to 45% @ 105 C)
     *     <   90.0 C -> NORMAL (100% native turbo unlocked)
     *   Fanless M4 (T8132 / Mac16,13, 3.0 C asymmetric deadband hysteresis):
     *     <=  94.0 C -> 100% (NORMAL)
     *     94..102 C  -> 100% -> 75% (SOFT_THROTTLE)
     *    102..108 C  ->  75% -> 50% (SOFT_THROTTLE)
     *    108..112 C  ->  50% -> 35% (SOFT_THROTTLE)
     *     >= 112.0 C ->  35% (HARD_GUARD)
     *   Fanless M1/M2 (T8112/T8103, 3.0 C asymmetric deadband hysteresis):
     *     <=  85.0 C -> 100% (NORMAL)
     *     85.. 95 C  -> 100% -> 75% (SOFT_THROTTLE)
     *     95..102 C  ->  75% -> 45% (SOFT_THROTTLE)
     *    102..106 C  ->  45% -> 30% (SOFT_THROTTLE)
     *     >= 106.0 C ->  30% (HARD_GUARD) */
    uint32_t ceiling_pct = 100u;

    if (pep->profile.has_active_cooling) {
        if (temp_deci_c >= APPLE_DVFS_THERMAL_HARD_DC ||
            (pep->thermal_zone == APPLE_DVFS_THERMAL_HARD_GUARD &&
             temp_deci_c >= (APPLE_DVFS_THERMAL_HARD_DC - APPLE_DVFS_THERMAL_HYST_DC))) {
            pep->thermal_zone = APPLE_DVFS_THERMAL_HARD_GUARD;
            ceiling_pct = 20u;
        } else if (temp_deci_c >= APPLE_DVFS_THERMAL_SOFT_DC ||
                   (pep->thermal_zone >= APPLE_DVFS_THERMAL_SOFT_THROTTLE &&
                    temp_deci_c >= (APPLE_DVFS_THERMAL_SOFT_DC - APPLE_DVFS_THERMAL_HYST_DC))) {
            pep->thermal_zone = APPLE_DVFS_THERMAL_SOFT_THROTTLE;
            if (temp_deci_c <= APPLE_DVFS_THERMAL_SOFT_DC) {
                ceiling_pct = 75u;
            } else {
                int32_t span = APPLE_DVFS_THERMAL_HARD_DC - APPLE_DVFS_THERMAL_SOFT_DC;
                int32_t over = temp_deci_c - APPLE_DVFS_THERMAL_SOFT_DC;
                int32_t drop = (over * 30) / span; /* 75% down to 45% over 95..105 C */
                int32_t c = 75 - drop;
                ceiling_pct = (c < 45) ? 45u : (uint32_t)c;
            }
        } else {
            pep->thermal_zone = APPLE_DVFS_THERMAL_NORMAL;
            ceiling_pct = 100u;
        }
        pep->global_thermal_ceiling_pct = ceiling_pct;
        return ceiling_pct;
    }

    bool is_m4 = (pep->profile.soc_id == APPLE_SOC_T8132);
    int32_t t0 = is_m4 ? APPLE_DVFS_FANLESS_M4_START_DC : APPLE_DVFS_FANLESS_M2_START_DC;
    int32_t t1 = is_m4 ? APPLE_DVFS_FANLESS_M4_MID_DC   : APPLE_DVFS_FANLESS_M2_MID_DC;
    int32_t t2 = is_m4 ? APPLE_DVFS_FANLESS_M4_HIGH_DC  : APPLE_DVFS_FANLESS_M2_HIGH_DC;
    int32_t t3 = is_m4 ? APPLE_DVFS_FANLESS_M4_HARD_DC  : APPLE_DVFS_FANLESS_HARD_DC;
    int32_t high_pct  = is_m4 ? 50 : 45;
    int32_t floor_pct = is_m4 ? 35 : 30;

    int32_t eff_dc = temp_deci_c;
    if (!pep->fanless_throttling) {
        pep->fanless_effective_peak_dc = temp_deci_c;
        if (temp_deci_c > t0) {
            pep->fanless_throttling = true;
        }
    } else {
        if (temp_deci_c >= pep->fanless_effective_peak_dc) {
            pep->fanless_effective_peak_dc = temp_deci_c;
        } else if (temp_deci_c <= (t0 - APPLE_DVFS_FANLESS_HYST_DC)) {
            pep->fanless_throttling = false;
            pep->fanless_effective_peak_dc = temp_deci_c;
        } else if (temp_deci_c < (pep->fanless_effective_peak_dc - APPLE_DVFS_FANLESS_HYST_DC)) {
            pep->fanless_effective_peak_dc = temp_deci_c + APPLE_DVFS_FANLESS_HYST_DC;
        }
        eff_dc = pep->fanless_effective_peak_dc;
    }

    if (eff_dc <= t0) {
        pep->thermal_zone = APPLE_DVFS_THERMAL_NORMAL;
        ceiling_pct = 100u;
    } else if (eff_dc <= t1) {
        pep->thermal_zone = APPLE_DVFS_THERMAL_SOFT_THROTTLE;
        int32_t span = t1 - t0;
        int32_t over = eff_dc - t0;
        int32_t drop = (over * 25 + (span / 2)) / span;
        int32_t c = 100 - drop;
        ceiling_pct = (c < 75) ? 75u : (uint32_t)c;
    } else if (eff_dc <= t2) {
        pep->thermal_zone = APPLE_DVFS_THERMAL_SOFT_THROTTLE;
        int32_t span = t2 - t1;
        int32_t over = eff_dc - t1;
        int32_t delta_pct = 75 - high_pct;
        int32_t drop = (over * delta_pct + (span / 2)) / span;
        int32_t c = 75 - drop;
        ceiling_pct = (c < high_pct) ? (uint32_t)high_pct : (uint32_t)c;
    } else if (eff_dc < t3) {
        pep->thermal_zone = APPLE_DVFS_THERMAL_SOFT_THROTTLE;
        int32_t span = t3 - t2;
        int32_t over = eff_dc - t2;
        int32_t delta_pct = high_pct - floor_pct;
        int32_t drop = (over * delta_pct + (span / 2)) / span;
        int32_t c = high_pct - drop;
        ceiling_pct = (c < floor_pct) ? (uint32_t)floor_pct : (uint32_t)c;
    } else {
        pep->thermal_zone = APPLE_DVFS_THERMAL_HARD_GUARD;
        ceiling_pct = (uint32_t)floor_pct;
    }

    pep->global_thermal_ceiling_pct = ceiling_pct;
    return ceiling_pct;
}

apple_dvfs_status_t apple_dvfs_apply_thermal_temp(apple_dvfs_pep_t *pep,
                                                  int32_t temp_deci_c,
                                                  bool sensor_failed)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }

    uint32_t ceiling_pct = apple_dvfs_eval_thermal_temp(pep, temp_deci_c, sensor_failed);
    return apple_dvfs_set_global_thermal_ceiling(pep, ceiling_pct);
}

apple_cstate_t apple_dvfs_select_cstate(uint32_t latency_limit_100ns,
                                        uint32_t expected_residency_100ns)
{
    apple_cstate_t best = APPLE_CSTATE_C0_ACTIVE;
    size_t n = sizeof(g_cstate_table) / sizeof(g_cstate_table[0]);
    for (size_t i = 0u; i < n; i++) {
        if (g_cstate_table[i].latency_100ns <= latency_limit_100ns &&
            g_cstate_table[i].residency_100ns <= expected_residency_100ns) {
            best = g_cstate_table[i].state;
        }
    }
    return best;
}

apple_dvfs_status_t apple_dvfs_core_idle_enter(apple_dvfs_pep_t *pep,
                                               uint32_t cluster_idx,
                                               uint32_t core_idx,
                                               apple_cstate_t req_state,
                                               apple_cstate_t *out_granted)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (cluster_idx >= pep->profile.cluster_count) {
        return APPLE_DVFS_ERR_RANGE;
    }

    apple_cluster_state_t *cl = &pep->clusters[cluster_idx];
    if (core_idx >= cl->desc.core_count || core_idx >= APPLE_DVFS_MAX_CORES_PER_CLUSTER) {
        return APPLE_DVFS_ERR_RANGE;
    }

    if (req_state == APPLE_CSTATE_C0_ACTIVE) {
        if (out_granted != NULL) {
            *out_granted = APPLE_CSTATE_C0_ACTIVE;
        }
        return APPLE_DVFS_OK;
    }

    cl->core_cstates[core_idx] = req_state;
    cl->active_core_mask &= ~(1u << core_idx);

    /* If any core in the cluster is still active, only grant core-local C1 WFI */
    if (cl->active_core_mask != 0u) {
        cl->cluster_cstate = APPLE_CSTATE_C0_ACTIVE;
        if (out_granted != NULL) {
            *out_granted = APPLE_CSTATE_C1_WFI;
        }
        /* PR #118: Discount the newly-idle core from SW_ANY aggregation while preserving
         * the peak desired P-state of any remaining active voting siblings. */
        uint32_t agg_pct = 0u;
        if (dvfs_aggregate_active_siblings_pct(cl, &agg_pct)) {
            cl->requested_perf_pct = agg_pct;
            return dvfs_apply_effective_perf(pep, cluster_idx);
        }
        return APPLE_DVFS_OK;
    }

    /* All cores in cluster are idle: compute shallowest requested C-state across cores */
    apple_cstate_t shallowest = APPLE_CSTATE_C3_POWERDOWN;
    for (uint32_t c = 0u; c < cl->desc.core_count && c < APPLE_DVFS_MAX_CORES_PER_CLUSTER; c++) {
        if (cl->core_cstates[c] < shallowest) {
            shallowest = cl->core_cstates[c];
        }
    }

    cl->cluster_cstate = shallowest;
    if (shallowest >= APPLE_CSTATE_C2_RETENTION && !cl->in_deep_idle) {
        /* Park cluster frequency at APSC minimum P-state during deep idle */
        apple_dvfs_status_t st = dvfs_program_pstate(pep, cluster_idx, cl->desc.apsc_pstate);
        if (st != APPLE_DVFS_OK) {
            return st;
        }
        cl->in_deep_idle = true;
    }

    if (out_granted != NULL) {
        *out_granted = shallowest;
    }
    return APPLE_DVFS_OK;
}

apple_dvfs_status_t apple_dvfs_core_idle_exit(apple_dvfs_pep_t *pep,
                                              uint32_t cluster_idx,
                                              uint32_t core_idx)
{
    if (pep == NULL || !pep->initialized) {
        return APPLE_DVFS_ERR_NOT_INIT;
    }
    if (cluster_idx >= pep->profile.cluster_count) {
        return APPLE_DVFS_ERR_RANGE;
    }

    apple_cluster_state_t *cl = &pep->clusters[cluster_idx];
    if (core_idx >= cl->desc.core_count || core_idx >= APPLE_DVFS_MAX_CORES_PER_CLUSTER) {
        return APPLE_DVFS_ERR_RANGE;
    }

    cl->core_cstates[core_idx] = APPLE_CSTATE_C0_ACTIVE;
    cl->active_core_mask |= (1u << core_idx);
    cl->cluster_cstate = APPLE_CSTATE_C0_ACTIVE;

    uint32_t agg_pct = 0u;
    if (dvfs_aggregate_active_siblings_pct(cl, &agg_pct)) {
        cl->in_deep_idle = false;
        cl->requested_perf_pct = agg_pct;
        return dvfs_apply_effective_perf(pep, cluster_idx);
    }

    if (cl->in_deep_idle) {
        cl->in_deep_idle = false;
        /* Restore effective (thermally-clamped) target P-state on wake */
        return dvfs_program_pstate(pep, cluster_idx, cl->target_pstate);
    }

    return APPLE_DVFS_OK;
}

uint32_t apple_dvfs_get_cstate_table(apple_cstate_desc_t *out_table, uint32_t max_entries)
{
    uint32_t count = (uint32_t)(sizeof(g_cstate_table) / sizeof(g_cstate_table[0]));
    if (out_table == NULL || max_entries == 0u) {
        return count;
    }
    uint32_t to_copy = (count < max_entries) ? count : max_entries;
    for (uint32_t i = 0u; i < to_copy; i++) {
        out_table[i] = g_cstate_table[i];
    }
    return to_copy;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Tier 1 Host Unit Tests for ApplePower Freestanding Core
 * Compiled with: clang -std=c11 -Wall -Wextra -Werror -Wpedantic -fsanitize=address,undefined
 */

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "apple_dvfs_pep.h"
#include "apple_smc_core.h"
#include "apple_sleep_core.h"
#include "apple_atc_phy.h"
#include "apple_ucm_pd.h"
#include "apple_spmi_ace3.h"
#include "apple_power_ioctl.h"
#include "../win/asiwin_vlink_ioctl.h"

/* ==========================================================================
 * 1. Mock DVFS MMIO Harness
 * ========================================================================== */

typedef struct {
    uint64_t pstate_reg[APPLE_DVFS_MAX_CLUSTERS];
    uint64_t snooze_reg[APPLE_DVFS_MAX_CLUSTERS];
    uint64_t misc_440f8[APPLE_DVFS_MAX_CLUSTERS];
    uint64_t ps_table_lo[APPLE_DVFS_MAX_CLUSTERS];
    uint64_t ps_table_hi[APPLE_DVFS_MAX_CLUSTERS];
    uint64_t apsc_shadow_lo[APPLE_DVFS_MAX_CLUSTERS];
    uint64_t apsc_shadow_hi[APPLE_DVFS_MAX_CLUSTERS];
    uint64_t aperture_size[APPLE_DVFS_MAX_CLUSTERS];
    bool     enforce_aperture;
    bool     wrote_440f8[APPLE_DVFS_MAX_CLUSTERS];
    bool     wrote_apsc_table[APPLE_DVFS_MAX_CLUSTERS];
    uint32_t mmio_access_count[APPLE_DVFS_MAX_CLUSTERS];
    uint32_t mmio_write_count[APPLE_DVFS_MAX_CLUSTERS];
    uint32_t busy_polls_remaining[APPLE_DVFS_MAX_CLUSTERS];
    bool     stick_busy[APPLE_DVFS_MAX_CLUSTERS];
    uint32_t delay_calls;
} mock_dvfs_hw_t;

static uint64_t mock_dvfs_region_size(void *ctx, uint32_t cl)
{
    mock_dvfs_hw_t *hw = (mock_dvfs_hw_t *)ctx;
    assert(cl < APPLE_DVFS_MAX_CLUSTERS);
    if (!hw->enforce_aperture) {
        return 0x50000ULL;
    }
    return hw->aperture_size[cl];
}

static uint64_t mock_dvfs_read64(void *ctx, uint32_t cl, uint64_t off)
{
    mock_dvfs_hw_t *hw = (mock_dvfs_hw_t *)ctx;
    assert(cl < APPLE_DVFS_MAX_CLUSTERS);
    if (hw->enforce_aperture) {
        assert(hw->aperture_size[cl] >= off + sizeof(uint64_t));
    }
    hw->mmio_access_count[cl]++;
    if (off == APPLE_CLUSTER_PSTATE_OFF) {
        if (hw->stick_busy[cl]) {
            return hw->pstate_reg[cl] | APPLE_CLUSTER_PSTATE_BUSY;
        }
        if (hw->busy_polls_remaining[cl] > 0u) {
            hw->busy_polls_remaining[cl]--;
            return hw->pstate_reg[cl] | APPLE_CLUSTER_PSTATE_BUSY;
        }
        return hw->pstate_reg[cl] & ~APPLE_CLUSTER_PSTATE_BUSY;
    }
    if (off == APPLE_CLUSTER_APSC_SNOOZE_OFF) {
        return hw->snooze_reg[cl];
    }
    if (off == APPLE_CLUSTER_MISC_INIT_OFF) {
        return hw->misc_440f8[cl];
    }
    if (off == APPLE_CLUSTER_T8112_PS_TABLE_OFF + APPLE_CLUSTER_T8112_PS_STRIDE ||
        off == APPLE_CLUSTER_T8103_PS_TABLE_OFF + APPLE_CLUSTER_T8103_PS_STRIDE) {
        return hw->ps_table_lo[cl];
    }
    if (off == APPLE_CLUSTER_T8112_PS_TABLE_OFF + APPLE_CLUSTER_T8112_PS_STRIDE + 8ULL ||
        off == APPLE_CLUSTER_T8103_PS_TABLE_OFF + APPLE_CLUSTER_T8103_PS_STRIDE + 8ULL) {
        return hw->ps_table_hi[cl];
    }
    if (off == APPLE_CLUSTER_T8112_APSC_LO_OFF || off == APPLE_CLUSTER_T8103_APSC_LO_OFF) {
        return hw->apsc_shadow_lo[cl];
    }
    if (off == APPLE_CLUSTER_T8112_APSC_HI_OFF || off == APPLE_CLUSTER_T8103_APSC_HI_OFF) {
        return hw->apsc_shadow_hi[cl];
    }
    return 0ULL;
}

static void mock_dvfs_write64(void *ctx, uint32_t cl, uint64_t off, uint64_t val)
{
    mock_dvfs_hw_t *hw = (mock_dvfs_hw_t *)ctx;
    assert(cl < APPLE_DVFS_MAX_CLUSTERS);
    if (hw->enforce_aperture) {
        assert(hw->aperture_size[cl] >= off + sizeof(uint64_t));
    }
    hw->mmio_access_count[cl]++;
    hw->mmio_write_count[cl]++;
    if (off == APPLE_CLUSTER_PSTATE_OFF) {
        hw->pstate_reg[cl] = val & ~APPLE_CLUSTER_PSTATE_SET;
        if ((val & APPLE_CLUSTER_PSTATE_SET) != 0ULL) {
            hw->busy_polls_remaining[cl] = 3u; /* Simulate 3 us PLL lock transition */
        }
    } else if (off == APPLE_CLUSTER_APSC_SNOOZE_OFF) {
        hw->snooze_reg[cl] = val;
    } else if (off == APPLE_CLUSTER_MISC_INIT_OFF) {
        hw->misc_440f8[cl] = val;
        hw->wrote_440f8[cl] = true;
    } else if (off == APPLE_CLUSTER_T8112_APSC_LO_OFF || off == APPLE_CLUSTER_T8103_APSC_LO_OFF) {
        hw->apsc_shadow_lo[cl] = val;
        hw->wrote_apsc_table[cl] = true;
    } else if (off == APPLE_CLUSTER_T8112_APSC_HI_OFF || off == APPLE_CLUSTER_T8103_APSC_HI_OFF) {
        hw->apsc_shadow_hi[cl] = val;
        hw->wrote_apsc_table[cl] = true;
    }
}

static void mock_dvfs_udelay(void *ctx, uint32_t usec)
{
    mock_dvfs_hw_t *hw = (mock_dvfs_hw_t *)ctx;
    hw->delay_calls += usec;
}

static void test_dvfs_t6041_and_multisoc(void)
{
    mock_dvfs_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.pstate_reg[0] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    hw.pstate_reg[1] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    hw.pstate_reg[2] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;

    apple_dvfs_mmio_ops_t ops = {
        .read64      = mock_dvfs_read64,
        .write64     = mock_dvfs_write64,
        .udelay      = mock_dvfs_udelay,
        .ctx         = &hw,
        .region_size = mock_dvfs_region_size
    };

    apple_dvfs_pep_t pep;
    assert(apple_dvfs_init(&pep, APPLE_SOC_T6041, &ops) == APPLE_DVFS_OK);
    assert(pep.profile.cluster_count == 3u);
    assert(pep.profile.total_cores == 16u);
    assert(pep.profile.clusters[0].core_count == 4u);
    assert(pep.profile.clusters[1].core_count == 6u);
    assert(pep.profile.clusters[2].core_count == 6u);
    assert(pep.profile.clusters[0].mmio_base == APPLE_CLUSTER_E0_BASE);
    assert(pep.profile.clusters[1].mmio_base == APPLE_CLUSTER_P0_BASE);
    assert(pep.profile.clusters[2].mmio_base == APPLE_CLUSTER_P1_BASE);

    /* T6041 must NOT touch 0x440f8 (SErrors in raw boot mode per m1n1) and MUST preserve
     * firmware control bits BIT(23) & BIT(42) (never clear BIT(23) or set BIT(42) on M4/T604x). */
    assert(!hw.wrote_440f8[0] && !hw.wrote_440f8[1] && !hw.wrote_440f8[2]);
    assert((hw.pstate_reg[0] & APPLE_CLUSTER_PSTATE_M2_APSC_DIS) != 0ULL);
    assert((hw.pstate_reg[1] & APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL) == 0ULL);
    assert((hw.pstate_reg[2] & APPLE_CLUSTER_PSTATE_M2_APSC_DIS) != 0ULL);

    /* Boot-to-100% native turbo immediately programmed (E0=10 @ 2890 MHz, P0/P1=17 @ 4512 MHz) */
    uint32_t ps = 0u;
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 10u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[0].desc, ps) == 2890u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps) == 4512u);
    assert(apple_dvfs_read_pstate_raw(&pep, 2u, &ps) == APPLE_DVFS_OK && ps == 17u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[2].desc, ps) == 4512u);
    assert(hw.delay_calls > 0u);

    /* Exact mid-table OPP lookup on T6041 P-cluster (P9 = 3168 MHz) */
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, 9u) == 3168u);

    /* Apply global thermal ceiling (50%) -> hardware P-state immediately clamped (MHz-linear: ~2606 MHz -> P7=2616 MHz) */
    assert(apple_dvfs_set_global_thermal_ceiling(&pep, 50u) == APPLE_DVFS_OK);
    assert(pep.clusters[1].effective_perf_pct == 50u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 7u);
    assert(apple_dvfs_read_pstate_raw(&pep, 2u, &ps) == APPLE_DVFS_OK && ps == 7u);

    /* Request 100% while ceiling active -> remains clamped at 50% */
    assert(apple_dvfs_set_cluster_perf_pct(&pep, 1u, 100u) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 7u);

    /* Lift thermal ceiling -> automatically restores requested 100% P-state */
    assert(apple_dvfs_set_global_thermal_ceiling(&pep, 100u) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);

    /* WFI / Deep-Idle C-state coordination on ECPU0 (4 cores) */
    assert(apple_dvfs_select_cstate(5u, 10u) == APPLE_CSTATE_C0_ACTIVE);
    assert(apple_dvfs_select_cstate(15u, 50u) == APPLE_CSTATE_C1_WFI);
    assert(apple_dvfs_select_cstate(500u, 2000u) == APPLE_CSTATE_C2_RETENTION);
    assert(apple_dvfs_select_cstate(2000u, 10000u) == APPLE_CSTATE_C3_POWERDOWN);

    assert(apple_dvfs_set_cluster_perf_pct(&pep, 0u, 100u) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 10u);

    apple_cstate_t granted = APPLE_CSTATE_C0_ACTIVE;
    for (uint32_t core = 0u; core < 3u; core++) {
        assert(apple_dvfs_core_idle_enter(&pep, 0u, core, APPLE_CSTATE_C3_POWERDOWN, &granted) == APPLE_DVFS_OK);
        assert(granted == APPLE_CSTATE_C1_WFI); /* Core 3 still active -> C1 only */
        assert(!pep.clusters[0].in_deep_idle);
    }
    /* Last core enters C2 -> cluster enters C2 deep idle & parks at apsc_pstate (1) */
    assert(apple_dvfs_core_idle_enter(&pep, 0u, 3u, APPLE_CSTATE_C2_RETENTION, &granted) == APPLE_DVFS_OK);
    assert(granted == APPLE_CSTATE_C2_RETENTION);
    assert(pep.clusters[0].in_deep_idle);
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 1u);

    /* Core 1 wakes -> cluster restores target P-state (10) */
    assert(apple_dvfs_core_idle_exit(&pep, 0u, 1u) == APPLE_DVFS_OK);
    assert(!pep.clusters[0].in_deep_idle);
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 10u);

    /* Busy timeout check */
    hw.stick_busy[0] = true;
    assert(apple_dvfs_set_cluster_perf_pct(&pep, 0u, 20u) == APPLE_DVFS_ERR_TIMEOUT);
    hw.stick_busy[0] = false;

    /* T8112 (M2 Air J413, 2 clusters 4E+4P, fanless): exact ADT E=2424 MHz (P7), P=3492 MHz (P17) */
    memset(&hw, 0, sizeof(hw));
    hw.pstate_reg[0] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    hw.pstate_reg[1] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    apple_dvfs_pep_t m2_pep;
    assert(apple_dvfs_init(&m2_pep, APPLE_SOC_T8112, &ops) == APPLE_DVFS_OK);
    assert((hw.pstate_reg[0] & APPLE_CLUSTER_PSTATE_M2_APSC_DIS) == 0ULL);
    assert((hw.pstate_reg[1] & APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL) != 0ULL);
    assert(m2_pep.profile.cluster_count == 2u);
    assert(!m2_pep.profile.has_active_cooling);
    assert(m2_pep.profile.default_fan_count == 0u);
    assert(hw.wrote_440f8[0] && hw.wrote_440f8[1]);
    assert((hw.snooze_reg[0] & APPLE_CLUSTER_APSC_SNOOZE_EN) != 0ULL);
    assert(apple_dvfs_read_pstate_raw(&m2_pep, 0u, &ps) == APPLE_DVFS_OK && ps == 7u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m2_pep.clusters[0].desc, ps) == 2424u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m2_pep.clusters[0].desc, 4u) == 1752u);
    assert(apple_dvfs_set_pstate_raw(&m2_pep, 0u, 8u) == APPLE_DVFS_ERR_RANGE);
    assert(apple_dvfs_set_pstate_raw(&m2_pep, 0u, 9u) == APPLE_DVFS_ERR_RANGE);
    assert(apple_dvfs_read_pstate_raw(&m2_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m2_pep.clusters[1].desc, ps) == 3492u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m2_pep.clusters[1].desc, 13u) == 3096u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m2_pep.clusters[1].desc, 15u) == 3324u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m2_pep.clusters[1].desc, 16u) == 3408u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m2_pep.clusters[1].desc, 17u) == 3492u);
    assert(apple_dvfs_set_pstate_raw(&m2_pep, 1u, 18u) == APPLE_DVFS_ERR_RANGE);

    /* T8103 (M1: writes DESIRED1 + DESIRED2 and clears BIT 22; 2064 / 3204 MHz) */
    memset(&hw, 0, sizeof(hw));
    hw.pstate_reg[0] = APPLE_CLUSTER_PSTATE_M1_APSC_DIS;
    apple_dvfs_pep_t m1_pep;
    assert(apple_dvfs_init(&m1_pep, APPLE_SOC_T8103, &ops) == APPLE_DVFS_OK);
    assert((hw.pstate_reg[0] & APPLE_CLUSTER_PSTATE_M1_APSC_DIS) == 0ULL);
    assert(apple_dvfs_read_pstate_raw(&m1_pep, 0u, &ps) == APPLE_DVFS_OK && ps == 5u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m1_pep.clusters[0].desc, ps) == 2064u);
    assert(apple_dvfs_read_pstate_raw(&m1_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 15u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m1_pep.clusters[1].desc, ps) == 3204u);
    assert(((hw.pstate_reg[1] & APPLE_CLUSTER_PSTATE_DESIRED2_MASK) >>
            APPLE_CLUSTER_PSTATE_DESIRED2_SHIFT) == 15u);

    /* T8132 (M4 / Mac16,13, 2 clusters 6E+4P, fanless):
     * Safe fanless caps matching m1n1 hv_win_cppc.h & DsdtT8132.asl:
     * E: P1..P7 (900..2808 MHz), P: P1..P18 (912..4104 MHz). */
    memset(&hw, 0, sizeof(hw));
    hw.pstate_reg[0] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    hw.pstate_reg[1] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    apple_dvfs_pep_t m4_t8132_pep;
    assert(apple_dvfs_init(&m4_t8132_pep, APPLE_SOC_T8132, &ops) == APPLE_DVFS_OK);
    assert(m4_t8132_pep.profile.cluster_count == 2u);
    assert(m4_t8132_pep.profile.total_cores == 10u);
    assert(!m4_t8132_pep.profile.has_active_cooling && m4_t8132_pep.profile.default_fan_count == 0u);
    assert(!hw.wrote_440f8[0] && !hw.wrote_440f8[1]);
    /* T8132 MUST preserve firmware control bits BIT(23) & BIT(42) (never clear BIT(23) or set BIT(42)) */
    assert((hw.pstate_reg[0] & APPLE_CLUSTER_PSTATE_M2_APSC_DIS) != 0ULL);
    assert((hw.pstate_reg[1] & APPLE_CLUSTER_PSTATE_M2_APSC_DIS) != 0ULL);
    assert((hw.pstate_reg[0] & APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL) == 0ULL);
    assert((hw.pstate_reg[1] & APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL) == 0ULL);
    assert(m4_t8132_pep.clusters[0].desc.max_pstate == 7u &&
           m4_t8132_pep.clusters[0].desc.default_pstate == 7u &&
           m4_t8132_pep.clusters[0].desc.opp_count == 7u);
    assert(m4_t8132_pep.clusters[1].desc.max_pstate == 18u &&
           m4_t8132_pep.clusters[1].desc.default_pstate == 18u &&
           m4_t8132_pep.clusters[1].desc.opp_count == 18u);
    assert(apple_dvfs_read_pstate_raw(&m4_t8132_pep, 0u, &ps) == APPLE_DVFS_OK && ps == 7u);
    assert(apple_dvfs_read_pstate_raw(&m4_t8132_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u);
    {
        static const uint32_t k_t8132_e_opp[7] = {
            900u, 1080u, 1476u, 1860u, 2172u, 2496u, 2808u
        };
        static const uint32_t k_t8132_p_opp[18] = {
            912u, 1260u, 1512u, 1800u, 2088u, 2352u, 2616u, 2868u, 3096u, 3300u,
            3468u, 3624u, 3756u, 3876u, 3936u, 3984u, 4044u, 4104u
        };
        for (uint32_t idx = 0u; idx < 7u; idx++) {
            assert(apple_dvfs_pstate_to_freq_mhz(&m4_t8132_pep.clusters[0].desc, idx + 1u) == k_t8132_e_opp[idx]);
        }
        assert(apple_dvfs_set_pstate_raw(&m4_t8132_pep, 0u, 7u) == APPLE_DVFS_OK);
        assert(apple_dvfs_set_pstate_raw(&m4_t8132_pep, 0u, 8u) == APPLE_DVFS_ERR_RANGE);
        assert(apple_dvfs_set_pstate_raw(&m4_t8132_pep, 0u, 9u) == APPLE_DVFS_ERR_RANGE);
        assert(apple_dvfs_set_pstate_raw(&m4_t8132_pep, 0u, 10u) == APPLE_DVFS_ERR_RANGE);
        for (uint32_t idx = 0u; idx < 18u; idx++) {
            assert(apple_dvfs_pstate_to_freq_mhz(&m4_t8132_pep.clusters[1].desc, idx + 1u) == k_t8132_p_opp[idx]);
        }
        assert(apple_dvfs_set_pstate_raw(&m4_t8132_pep, 1u, 18u) == APPLE_DVFS_OK);
        assert(apple_dvfs_set_pstate_raw(&m4_t8132_pep, 1u, 19u) == APPLE_DVFS_ERR_RANGE);
        assert(apple_dvfs_set_pstate_raw(&m4_t8132_pep, 1u, 20u) == APPLE_DVFS_ERR_RANGE);
        assert(apple_dvfs_set_pstate_raw(&m4_t8132_pep, 1u, 21u) == APPLE_DVFS_ERR_RANGE);
    }

    /* Verify remaining supported SoCs + exact OPP tables */
    const apple_soc_dvfs_profile_t *p_t6040 = apple_dvfs_get_soc_profile(APPLE_SOC_T6040);
    const apple_soc_dvfs_profile_t *p_t8132 = apple_dvfs_get_soc_profile(APPLE_SOC_T8132);
    const apple_soc_dvfs_profile_t *p_t6020 = apple_dvfs_get_soc_profile(APPLE_SOC_T6020);
    const apple_soc_dvfs_profile_t *p_t6021 = apple_dvfs_get_soc_profile(APPLE_SOC_T6021);
    assert(p_t6040 != NULL && p_t6040->clusters[1].max_freq_mhz == 4512u);
    assert(p_t8132 != NULL &&
           p_t8132->clusters[0].max_pstate == 7u  && p_t8132->clusters[0].max_freq_mhz == 2808u &&
           p_t8132->clusters[1].max_pstate == 18u && p_t8132->clusters[1].max_freq_mhz == 4104u);
    assert(p_t6020 != NULL && p_t6020->clusters[0].max_pstate == 7u && p_t6020->clusters[1].max_freq_mhz == 3504u);
    assert(p_t6021 != NULL && p_t6021->clusters[0].max_pstate == 7u && p_t6021->clusters[2].max_freq_mhz == 3504u);

    /* Verify deterministic SoC detection across MIDR PartNums & topologies */
    assert(apple_dvfs_detect_soc(0x22u, 2u, 8u)  == APPLE_SOC_T8103);
    assert(apple_dvfs_detect_soc(0x32u, 2u, 8u)  == APPLE_SOC_T8112);
    assert(apple_dvfs_detect_soc(0x33u, 3u, 12u) == APPLE_SOC_T6021);
    assert(apple_dvfs_detect_soc(0x34u, 3u, 12u) == APPLE_SOC_T6021);
    assert(apple_dvfs_detect_soc(0x52u, 2u, 10u) == APPLE_SOC_T8132);
    assert(apple_dvfs_detect_soc(0x58u, 3u, 14u) == APPLE_SOC_T6040);
    assert(apple_dvfs_detect_soc(0x59u, 3u, 16u) == APPLE_SOC_T6041);
    assert(apple_dvfs_detect_soc(0u,    3u, 16u) == APPLE_SOC_T6041);
    assert(apple_dvfs_detect_soc(0u,    2u, 8u)  == APPLE_SOC_T8112);

    printf("[PASS] test_dvfs_t6041_and_multisoc (T6041/T6040/T8132/T8112/T602x/T8103 OPP tables, turbo boot, C-states)\n");
}

static void test_dvfs_turbo_governor_thermal_guard_and_mmio_safety(void)
{
    mock_dvfs_hw_t hw;
    memset(&hw, 0, sizeof(hw));

    apple_dvfs_mmio_ops_t ops = {
        .read64      = mock_dvfs_read64,
        .write64     = mock_dvfs_write64,
        .udelay      = mock_dvfs_udelay,
        .ctx         = &hw,
        .region_size = mock_dvfs_region_size
    };

    /* Case A: M2 Air T8112 with ACPI 0x40000 aperture (must NOT write 0x440F8 out-of-bounds!) */
    hw.enforce_aperture = true;
    hw.aperture_size[0] = 0x40000ULL;
    hw.aperture_size[1] = 0x40000ULL;
    hw.pstate_reg[0] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    hw.pstate_reg[1] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;

    apple_dvfs_pep_t m2_pep;
    assert(apple_dvfs_init(&m2_pep, APPLE_SOC_T8112, &ops) == APPLE_DVFS_OK);
    assert(!hw.wrote_440f8[0] && !hw.wrote_440f8[1]); /* Strictly respected 0x40000 aperture! */
    assert((hw.snooze_reg[0] & APPLE_CLUSTER_APSC_SNOOZE_EN) != 0ULL);
    uint32_t ps = 0u;
    assert(apple_dvfs_read_pstate_raw(&m2_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);

    /* Case B: Warm handoff from m1n1 (APSC + FIXED_FREQ_PLL already active at mid P6) */
    memset(&hw, 0, sizeof(hw));
    hw.enforce_aperture = true;
    hw.aperture_size[0] = 0x40000ULL;
    hw.aperture_size[1] = 0x40000ULL;
    hw.pstate_reg[0] = APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL | 5ULL;
    hw.pstate_reg[1] = APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL | 6ULL;

    apple_dvfs_pep_t warm_pep;
    assert(apple_dvfs_init(&warm_pep, APPLE_SOC_T8112, &ops) == APPLE_DVFS_OK);
    assert(warm_pep.clusters[0].warm_attached && warm_pep.clusters[1].warm_attached);
    assert(!hw.wrote_440f8[0] && !hw.wrote_440f8[1]);
    assert(apple_dvfs_read_pstate_raw(&warm_pep, 0u, &ps) == APPLE_DVFS_OK && ps == 7u);
    assert(apple_dvfs_read_pstate_raw(&warm_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);

    /* Case C: Absent/unmapped MMIO banks (0 size) -> zero MMIO faults, zero crashes */
    memset(&hw, 0, sizeof(hw));
    hw.enforce_aperture = true;
    hw.aperture_size[0] = 0ULL;
    hw.aperture_size[1] = 0ULL;
    hw.aperture_size[2] = 0ULL;

    apple_dvfs_pep_t unmapped_pep;
    assert(apple_dvfs_init(&unmapped_pep, APPLE_SOC_T6041, &ops) == APPLE_DVFS_OK);
    assert(!unmapped_pep.clusters[0].mmio_available);
    assert(!unmapped_pep.clusters[1].mmio_available);
    assert(!unmapped_pep.clusters[2].mmio_available);
    assert(apple_dvfs_boost_all_turbo(&unmapped_pep) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&unmapped_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);
    assert(hw.mmio_access_count[0] == 0u && hw.mmio_access_count[1] == 0u && hw.mmio_access_count[2] == 0u);

    /* Case D: Dynamic turbo governor + two-tier thermal guardrails (95C soft, 105C hard, hysteresis) */
    memset(&hw, 0, sizeof(hw));
    hw.enforce_aperture = true;
    hw.aperture_size[0] = 0x40000ULL;
    hw.aperture_size[1] = 0x40000ULL;
    hw.aperture_size[2] = 0x40000ULL;

    apple_dvfs_pep_t m4_pep;
    assert(apple_dvfs_init(&m4_pep, APPLE_SOC_T6041, &ops) == APPLE_DVFS_OK);

    /* Low load (< 15%) steps down smoothly to P1 after 150 ms; moderate load scales smoothly;
     * burst load (>= 50%) immediately jumps back to 100% turbo. */
    assert(apple_dvfs_governor_step(&m4_pep, 1u, 0u) == APPLE_DVFS_OK);
    assert(m4_pep.clusters[1].requested_perf_pct == 65u);
    assert(apple_dvfs_governor_step(&m4_pep, 1u, 0u) == APPLE_DVFS_OK);
    assert(m4_pep.clusters[1].requested_perf_pct == 30u);
    assert(apple_dvfs_governor_step(&m4_pep, 1u, 0u) == APPLE_DVFS_OK);
    assert(m4_pep.clusters[1].requested_perf_pct == 0u);
    assert(apple_dvfs_read_pstate_raw(&m4_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 1u);
    assert(apple_dvfs_governor_step(&m4_pep, 1u, 30u) == APPLE_DVFS_OK);
    assert(m4_pep.clusters[1].requested_perf_pct == 55u);
    assert(apple_dvfs_governor_step(&m4_pep, 1u, 55u) == APPLE_DVFS_OK);
    assert(m4_pep.clusters[1].requested_perf_pct == 100u);
    assert(apple_dvfs_read_pstate_raw(&m4_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);

    /* Normal 80 C -> 100% turbo */
    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 800, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_NORMAL);
    assert(m4_pep.global_thermal_ceiling_pct == 100u);
    assert(apple_dvfs_read_pstate_raw(&m4_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);

    /* >= 95.0 C -> SOFT_THROTTLE (75% at 95C -> MHz-linear ~3559 MHz = P11 3648 MHz, 60% at 100C) */
    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 950, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_SOFT_THROTTLE);
    assert(m4_pep.global_thermal_ceiling_pct == 75u);
    assert(apple_dvfs_read_pstate_raw(&m4_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 11u);

    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 1000, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_SOFT_THROTTLE);
    assert(m4_pep.global_thermal_ceiling_pct == 60u);

    /* >= 105.0 C -> HARD_GUARD (emergency 20% floor -> MHz-linear ~1462 MHz = P3 1344 MHz) */
    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 1050, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_HARD_GUARD);
    assert(m4_pep.global_thermal_ceiling_pct == 20u);
    assert(apple_dvfs_read_pstate_raw(&m4_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 3u);

    /* Hysteresis: 101 C stays HARD_GUARD, 99 C steps up to SOFT, 91 C stays SOFT, 89 C restores 100% turbo */
    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 1010, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_HARD_GUARD);
    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 990, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_SOFT_THROTTLE);
    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 910, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_SOFT_THROTTLE);
    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 890, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_NORMAL);
    assert(m4_pep.global_thermal_ceiling_pct == 100u);
    assert(apple_dvfs_read_pstate_raw(&m4_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);

    /* Sensor loss -> safe HARD_GUARD envelope */
    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 0, true) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_HARD_GUARD);
    assert(m4_pep.global_thermal_ceiling_pct == 50u);

    printf("[PASS] test_dvfs_turbo_governor_thermal_guard_and_mmio_safety (warm handoff, 0x40000 guard, unmapped safe, 95C/105C guardrails)\n");
}

/* ==========================================================================
 * 2. Mock SMC RTKit Mailbox + SRAM Harness
 * ========================================================================== */

#define MOCK_SMC_MAX_KEYS 64u
#define MOCK_SMC_RX_CAP   16u

typedef struct {
    uint32_t key;
    uint32_t type_fourcc;
    uint8_t  size;
    uint8_t  data[16];
    bool     present;
} mock_smc_entry_t;

typedef struct {
    mock_smc_entry_t entries[MOCK_SMC_MAX_KEYS];
    uint8_t          shmem[256];
    uint64_t         rx_queue[MOCK_SMC_RX_CAP];
    uint8_t          rx_ep[MOCK_SMC_RX_CAP];
    uint32_t         rx_head;
    uint32_t         rx_tail;
    uint32_t         rx_count;
    bool             inject_sensor_io_fail;
    bool             inject_notification_once;
    uint32_t         fail_write_key;
    uint32_t         init_cmd_count;
    uint32_t         syslog_echo_count;
    uint32_t         ioreport_echo_count;
    uint32_t         fan_write_count;
    uint32_t         get_key_info_count;
    uint32_t         total_send_count;
    uint32_t         notification_cb_count;
    uint32_t         last_notified_code;
} mock_smc_hw_t;

static void mock_smc_push_rx(mock_smc_hw_t *hw, uint8_t ep, uint64_t msg)
{
    assert(hw->rx_count < MOCK_SMC_RX_CAP);
    hw->rx_ep[hw->rx_tail] = ep;
    hw->rx_queue[hw->rx_tail] = msg;
    hw->rx_tail = (hw->rx_tail + 1u) % MOCK_SMC_RX_CAP;
    hw->rx_count++;
}

static mock_smc_entry_t *mock_smc_find(mock_smc_hw_t *hw, uint32_t key)
{
    for (uint32_t i = 0u; i < MOCK_SMC_MAX_KEYS; i++) {
        if (hw->entries[i].present && hw->entries[i].key == key) {
            return &hw->entries[i];
        }
    }
    return NULL;
}

static void mock_smc_set_key(mock_smc_hw_t *hw,
                             uint32_t key,
                             uint32_t type_fourcc,
                             const void *data,
                             uint8_t size)
{
    mock_smc_entry_t *e = mock_smc_find(hw, key);
    if (e == NULL) {
        for (uint32_t i = 0u; i < MOCK_SMC_MAX_KEYS; i++) {
            if (!hw->entries[i].present) {
                e = &hw->entries[i];
                break;
            }
        }
    }
    assert(e != NULL);
    assert(size <= sizeof(e->data));
    e->key = key;
    e->type_fourcc = type_fourcc;
    e->size = size;
    if (size > 0u && data != NULL) {
        memcpy(e->data, data, size);
    }
    e->present = true;
}

static void mock_smc_set_u8(mock_smc_hw_t *hw, uint32_t key, uint8_t v)
{
    mock_smc_set_key(hw, key, APPLE_SMC_TYPE_UI8, &v, 1u);
}

static void mock_smc_set_u16(mock_smc_hw_t *hw, uint32_t key, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)(v & 0xFFu), (uint8_t)(v >> 8) };
    mock_smc_set_key(hw, key, APPLE_SMC_TYPE_UI16, b, 2u);
}

static void mock_smc_set_u32(mock_smc_hw_t *hw, uint32_t key, uint32_t v)
{
    uint8_t b[4] = {
        (uint8_t)(v & 0xFFu),
        (uint8_t)((v >> 8) & 0xFFu),
        (uint8_t)((v >> 16) & 0xFFu),
        (uint8_t)((v >> 24) & 0xFFu)
    };
    mock_smc_set_key(hw, key, APPLE_SMC_TYPE_UI32, b, 4u);
}

static void mock_smc_set_hex32(mock_smc_hw_t *hw, uint32_t key, uint32_t v)
{
    uint8_t b[4] = {
        (uint8_t)(v & 0xFFu),
        (uint8_t)((v >> 8) & 0xFFu),
        (uint8_t)((v >> 16) & 0xFFu),
        (uint8_t)((v >> 24) & 0xFFu)
    };
    mock_smc_set_key(hw, key, APPLE_SMC_TYPE_HEX, b, 4u);
}

static void mock_smc_set_hex64(mock_smc_hw_t *hw, uint32_t key, uint64_t v)
{
    uint8_t b[8] = {
        (uint8_t)(v & 0xFFu),
        (uint8_t)((v >> 8) & 0xFFu),
        (uint8_t)((v >> 16) & 0xFFu),
        (uint8_t)((v >> 24) & 0xFFu),
        (uint8_t)((v >> 32) & 0xFFu),
        (uint8_t)((v >> 40) & 0xFFu),
        (uint8_t)((v >> 48) & 0xFFu),
        (uint8_t)((v >> 56) & 0xFFu)
    };
    mock_smc_set_key(hw, key, APPLE_SMC_TYPE_HEX, b, 8u);
}

static void mock_smc_del_key(mock_smc_hw_t *hw, uint32_t key)
{
    mock_smc_entry_t *e = mock_smc_find(hw, key);
    if (e != NULL) {
        e->present = false;
    }
}

static void mock_smc_set_s16(mock_smc_hw_t *hw, uint32_t key, int16_t v)
{
    uint16_t u = (uint16_t)v;
    uint8_t b[2] = { (uint8_t)(u & 0xFFu), (uint8_t)(u >> 8) };
    mock_smc_set_key(hw, key, APPLE_SMC_TYPE_SI16, b, 2u);
}

static void mock_smc_set_flt_f(mock_smc_hw_t *hw, uint32_t key, float val)
{
    uint8_t b[4];
    memcpy(b, &val, 4u);
    mock_smc_set_key(hw, key, APPLE_SMC_TYPE_FLT, b, 4u);
}

static bool is_temp_key(uint32_t key)
{
    return key == APPLE_SMC_KEY_TC0P || key == APPLE_SMC_KEY_TP01 ||
           key == APPLE_SMC_KEY_TP05 || key == APPLE_SMC_KEY_TP09 ||
           key == APPLE_SMC_KEY_TP0D || key == APPLE_SMC_KEY_TP0H ||
           key == APPLE_SMC_KEY_TP0L || key == APPLE_SMC_KEY_TE05 ||
           key == APPLE_SMC_KEY_TG0P || key == APPLE_SMC_KEY_TG04 ||
           key == APPLE_SMC_KEY_TG05 || key == APPLE_SMC_KEY_TG0C ||
           key == APPLE_SMC_KEY_TG0D || key == APPLE_SMC_KEY_TG0L ||
           key == APPLE_SMC_KEY_TG0F || key == APPLE_SMC_KEY_TG0j ||
           key == APPLE_SMC_KEY_TG16 || key == APPLE_SMC_KEY_TG21 ||
           key == APPLE_SMC_KEY_TG33 || key == APPLE_SMC_KEY_TB0T;
}

static int mock_smc_send(void *ctx, uint8_t ep, uint64_t msg)
{
    mock_smc_hw_t *hw = (mock_smc_hw_t *)ctx;

    /* Track RTKit system endpoint echoes (SYSLOG / IOREPORT / OSLOG) */
    if (ep == APPLE_RTKIT_EP_SYSLOG) {
        hw->syslog_echo_count++;
        return 0;
    }
    if (ep == APPLE_RTKIT_EP_IOREPORT) {
        hw->ioreport_echo_count++;
        return 0;
    }
    if (ep == APPLE_RTKIT_EP_OSLOG) {
        return 0;
    }

    assert(ep == APPLE_SMC_ENDPOINT);
    hw->total_send_count++;

    uint8_t cmd = (uint8_t)(msg & 0xFFu);
    uint8_t id  = (uint8_t)((msg >> 12) & 0xFu);
    uint8_t sz  = (uint8_t)((msg >> 16) & 0xFFu);
    uint32_t key = (uint32_t)(msg >> 32);

    if (cmd == APPLE_SMC_CMD_INITIALIZE) {
        hw->init_cmd_count++;
        mock_smc_push_rx(hw, ep, APPLE_SMC_T6041_SRAM_BASE);
        return 0;
    }

    if (hw->inject_notification_once) {
        hw->inject_notification_once = false;
        uint64_t note = (uint64_t)APPLE_SMC_CMD_NOTIFICATION | ((uint64_t)0x71010001u << 32);
        mock_smc_push_rx(hw, ep, note);
    }

    if (hw->inject_sensor_io_fail && is_temp_key(key)) {
        uint64_t err_reply = 0x85ULL | ((uint64_t)id << 12);
        mock_smc_push_rx(hw, ep, err_reply);
        return 0;
    }

    mock_smc_entry_t *e = mock_smc_find(hw, key);
    if (cmd == APPLE_SMC_CMD_GET_KEY_INFO) {
        hw->get_key_info_count++;
        if (e == NULL) {
            mock_smc_push_rx(hw, ep, 0x84ULL | ((uint64_t)id << 12));
            return 0;
        }
        hw->shmem[0] = e->size;
        hw->shmem[1] = (uint8_t)((e->type_fourcc >> 24) & 0xFFu);
        hw->shmem[2] = (uint8_t)((e->type_fourcc >> 16) & 0xFFu);
        hw->shmem[3] = (uint8_t)((e->type_fourcc >> 8) & 0xFFu);
        hw->shmem[4] = (uint8_t)(e->type_fourcc & 0xFFu);
        hw->shmem[5] = 0xC0u;
        mock_smc_push_rx(hw, ep, ((uint64_t)id << 12) | ((uint64_t)6u << 16));
        return 0;
    }

    if (cmd == APPLE_SMC_CMD_READ_KEY) {
        if (e == NULL) {
            mock_smc_push_rx(hw, ep, 0x84ULL | ((uint64_t)id << 12));
            return 0;
        }
        uint64_t reply = ((uint64_t)id << 12) | ((uint64_t)e->size << 16);
        if (e->size <= 4u) {
            uint32_t v = 0u;
            for (uint8_t i = 0u; i < e->size; i++) {
                v |= ((uint32_t)e->data[i] << (i * 8u));
            }
            reply |= ((uint64_t)v << 32);
        } else {
            memcpy(hw->shmem, e->data, e->size);
        }
        mock_smc_push_rx(hw, ep, reply);
        return 0;
    }

    if (cmd == APPLE_SMC_CMD_WRITE_KEY) {
        if (((key >> 24) & 0xFFu) == 'F') {
            hw->fan_write_count++;
        }
        if (e == NULL) {
            mock_smc_push_rx(hw, ep, 0x84ULL | ((uint64_t)id << 12));
            return 0;
        }
        if (hw->fail_write_key != 0u && key == hw->fail_write_key) {
            mock_smc_push_rx(hw, ep, 0x85ULL | ((uint64_t)id << 12));
            return 0;
        }
        assert(sz <= sizeof(e->data));
        memcpy(e->data, hw->shmem, sz);
        e->size = sz;
        mock_smc_push_rx(hw, ep, ((uint64_t)id << 12));
        return 0;
    }

    return -1;
}

static int mock_smc_recv(void *ctx, uint8_t *out_ep, uint64_t *out_msg)
{
    mock_smc_hw_t *hw = (mock_smc_hw_t *)ctx;
    if (hw->rx_count == 0u) {
        return 0;
    }
    *out_ep = hw->rx_ep[hw->rx_head];
    *out_msg = hw->rx_queue[hw->rx_head];
    hw->rx_head = (hw->rx_head + 1u) % MOCK_SMC_RX_CAP;
    hw->rx_count--;
    return 1;
}

static int mock_smc_shmem_read(void *ctx, uint64_t addr, void *dst, size_t len)
{
    (void)addr;
    mock_smc_hw_t *hw = (mock_smc_hw_t *)ctx;
    assert(len <= sizeof(hw->shmem));
    memcpy(dst, hw->shmem, len);
    return 0;
}

static int mock_smc_shmem_write(void *ctx, uint64_t addr, const void *src, size_t len)
{
    (void)addr;
    mock_smc_hw_t *hw = (mock_smc_hw_t *)ctx;
    assert(len <= sizeof(hw->shmem));
    memcpy(hw->shmem, src, len);
    return 0;
}

static void mock_smc_on_note(void *ctx, uint32_t code)
{
    mock_smc_hw_t *hw = (mock_smc_hw_t *)ctx;
    hw->notification_cb_count++;
    hw->last_notified_code = code;
}

static void test_smc_battery_dualfan_and_failsafe(void)
{
    mock_smc_hw_t hw;
    memset(&hw, 0, sizeof(hw));

    apple_smc_transport_ops_t ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = mock_smc_on_note,
        .ctx             = &hw,
        .udelay          = NULL
    };

    /* Verify FourCC helper */
    char fcc[5];
    apple_smc_fourcc_to_str(APPLE_SMC_KEY_B0AV, fcc);
    assert(strcmp(fcc, "B0AV") == 0);

    /* Populate MacBook Pro T6041 SMC keys (Battery + Thermals + Dual Fans) */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0AV, 12600u); /* 12.6 V */
    mock_smc_set_s16(&hw, APPLE_SMC_KEY_B0AC, 4200);   /* +4.2 A charging */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0RM, 4800u);  /* 4800 mAh */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0FC, 6000u);  /* 6000 mAh */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0DC, 6200u);  /* 6200 mAh design */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0CT, 42u);    /* 42 cycles */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0ST, 0x0080u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_CH0C, 0u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_CH0I, 0u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_AC_N, 1u);

    /* Large (>4B) shmem read test key */
    const uint8_t big_val[8] = { 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u };
    mock_smc_set_key(&hw, APPLE_SMC_FOURCC('B', 'M', 'A', 'N'), APPLE_SMC_TYPE_UI32, big_val, 8u);

    /* Thermals: TC0P as sp78 (45.5 C), Tp01 as flt (48.0 C), Tg05 as flt (42.0 C), TB0T as flt (31.5 C) */
    const uint8_t sp78_45_5[2] = { 0x2Du, 0x80u }; /* 45 + 128/256 = 45.5 C */
    mock_smc_set_key(&hw, APPLE_SMC_KEY_TC0P, APPLE_SMC_TYPE_SP78, sp78_45_5, 2u);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TP01, 48.0f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TG05, 42.0f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TB0T, 31.5f);

    /* Dual fans (FNum = 2) */
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_FNUM, 2u);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_F0MN, 1200.0f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_F0MX, 5800.0f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_F0AC, 1200.0f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_F0TG, 1200.0f);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_F0MD, 0u);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_F1MN, 1200.0f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_F1MX, 5800.0f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_F1AC, 1200.0f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_F1TG, 1200.0f);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_F1MD, 0u);

    apple_smc_dev_t smc;
    assert(apple_smc_init(&smc, &ops) == APPLE_SMC_OK);
    assert(smc.shmem_addr == APPLE_SMC_T6041_SRAM_BASE);

    /* Verify >4B shmem read + async notification interleaved during transaction */
    hw.inject_notification_once = true;
    uint8_t big_out[8] = { 0 };
    size_t big_len = 0u;
    assert(apple_smc_read_key(&smc, APPLE_SMC_FOURCC('B', 'M', 'A', 'N'),
                              big_out, sizeof(big_out), &big_len) == APPLE_SMC_OK);
    assert(big_len == 8u && memcmp(big_out, big_val, 8u) == 0);
    assert(hw.notification_cb_count == 1u && hw.last_notified_code == 0x71010001u);

    /* Battery Test A: Charging on AC + B0DC/B0CT/B0ST/CH0C fields
     * mWh capacities use design/nominal voltage (B0DV fallback 11400 mV) so B0AV sag never swings mWh;
     * instantaneous rate_mw still uses live B0AV (12600 mV). */
    apple_battery_status_t batt;
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online && batt.battery_present && !batt.charging_inhibited);
    assert(batt.power_state == (APPLE_BATT_POWER_ON_LINE | APPLE_BATT_CHARGING));
    assert(batt.soc_pct == 80u);
    assert(batt.capacity_mwh == 54720u);
    assert(batt.design_capacity_mah == 6200u && batt.design_capacity_mwh == 70680u);
    assert(batt.cycle_count == 42u && batt.battery_status_raw == 0x0080u);
    assert(batt.rate_mw == 52920);

    /* Battery Test B: Discharging on battery */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0AV, 11800u);
    mock_smc_set_s16(&hw, APPLE_SMC_KEY_B0AC, -1500);
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0RM, 3000u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_AC_N, 0u);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(!batt.ac_online);
    assert(batt.power_state == APPLE_BATT_DISCHARGING);
    assert(batt.soc_pct == 50u);
    assert(batt.rate_mw == -17700);
    assert(batt.estimated_runtime_sec == 7200u);

    /* Battery Test C: Critical low battery */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0RM, 200u);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert((batt.power_state & (APPLE_BATT_DISCHARGING | APPLE_BATT_CRITICAL)) ==
           (APPLE_BATT_DISCHARGING | APPLE_BATT_CRITICAL));

    /* Dual-Fan PID Controller Init & Cool Idle */
    apple_fan_ctrl_t fctrl;
    assert(apple_fan_ctrl_init(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    assert(fctrl.fan_count == 2u);
    assert(fctrl.fans[0].min_rpm == 1200u && fctrl.fans[0].max_rpm == 5800u);
    assert(fctrl.fans[1].min_rpm == 1200u && fctrl.fans[1].max_rpm == 5800u);

    apple_thermal_snapshot_t th;
    assert(apple_fan_ctrl_step(&fctrl, &smc, &th) == APPLE_SMC_OK);
    assert(th.cpu_valid && th.cpu_deci_c == 480); /* max(45.5, 48.0) */
    assert(th.gpu_valid && th.gpu_deci_c == 420); /* Tg05 */
    assert(th.cpu_deci_kelvin == 3212u);
    assert(!fctrl.failsafe_active && !fctrl.hard_guard_active);
    assert(fctrl.fans[0].target_rpm == 1200u && fctrl.fans[1].target_rpm == 1200u);
    assert(fctrl.recommended_dvfs_ceiling_pct == 100u);

    /* Sustained 82 C load -> smooth PID ramp-up on both fans */
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TP01, 82.0f);
    uint32_t prev_rpm = fctrl.fans[0].target_rpm;
    for (int step = 0; step < 5; step++) {
        assert(apple_fan_ctrl_step(&fctrl, &smc, &th) == APPLE_SMC_OK);
        assert(!fctrl.failsafe_active);
        assert(fctrl.fans[0].target_rpm >= prev_rpm);
        assert(fctrl.fans[0].target_rpm == fctrl.fans[1].target_rpm);
        prev_rpm = fctrl.fans[0].target_rpm;
    }
    assert(fctrl.fans[0].target_rpm >= 3800u);

    /* FAIL-SAFE CASE 1: Critical temperature >= 95.0 C -> immediate MAX-RPM override */
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TP01, 96.5f);
    assert(apple_fan_ctrl_step(&fctrl, &smc, &th) == APPLE_SMC_OK);
    assert(fctrl.failsafe_active && !fctrl.hard_guard_active);
    assert(fctrl.fans[0].target_rpm == 5800u && fctrl.fans[1].target_rpm == 5800u);
    assert(fctrl.recommended_dvfs_ceiling_pct == 40u);

    /* HARD THERMAL GUARD: >= 105.0 C -> MAX-RPM + emergency 20% DVFS floor */
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TP01, 106.0f);
    assert(apple_fan_ctrl_step(&fctrl, &smc, &th) == APPLE_SMC_OK);
    assert(fctrl.failsafe_active && fctrl.hard_guard_active);
    assert(fctrl.fans[0].target_rpm == 5800u && fctrl.fans[1].target_rpm == 5800u);
    assert(fctrl.recommended_dvfs_ceiling_pct == 20u);

    /* Recover to 65 C -> failsafe & hard guard clear */
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TP01, 65.0f);
    assert(apple_fan_ctrl_step(&fctrl, &smc, &th) == APPLE_SMC_OK);
    assert(!fctrl.failsafe_active && !fctrl.hard_guard_active);

    /* FAIL-SAFE CASE 2: SMC sensor read failure (sensor loss) -> immediate MAX-RPM override */
    hw.inject_sensor_io_fail = true;
    assert(apple_fan_ctrl_step(&fctrl, &smc, &th) != APPLE_SMC_OK);
    assert(fctrl.failsafe_active && fctrl.hard_guard_active);
    assert(fctrl.sensor_fail_streak == 1u);
    assert(fctrl.fans[0].target_rpm == 5800u && fctrl.fans[1].target_rpm == 5800u);
    assert(fctrl.recommended_dvfs_ceiling_pct == 50u);

    /* Verify SMC F0Tg register actually holds IEEE-754 5800.0f */
    mock_smc_entry_t *f0tg = mock_smc_find(&hw, APPLE_SMC_KEY_F0TG);
    uint32_t programmed_rpm = 0u;
    assert(f0tg != NULL && apple_smc_decode_flt_u32(f0tg->data, &programmed_rpm));
    assert(programmed_rpm == 5800u);

    /* Verify restore_auto returns F0Md & F1Md back to 0 (automatic firmware control) */
    assert(apple_fan_ctrl_restore_auto(&fctrl, &smc) == APPLE_SMC_OK);
    mock_smc_entry_t *f0md = mock_smc_find(&hw, APPLE_SMC_KEY_F0MD);
    mock_smc_entry_t *f1md = mock_smc_find(&hw, APPLE_SMC_KEY_F1MD);
    assert(f0md != NULL && f0md->data[0] == 0u);
    assert(f1md != NULL && f1md->data[0] == 0u);
    assert(!fctrl.fans[0].forced_mode && !fctrl.fans[1].forced_mode);

    printf("[PASS] test_smc_battery_dualfan_and_failsafe (RTKit mailbox, battery, PID ramp, 95C/105C & sensor-loss fail-safe, auto-restore)\n");
}

static void test_smc_warm_attach_rtkit_and_lid_switch(void)
{
    mock_smc_hw_t hw;
    memset(&hw, 0, sizeof(hw));

    apple_smc_transport_ops_t ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = mock_smc_on_note,
        .ctx             = &hw,
        .udelay          = NULL
    };

    /* Populate already-running m1n1 SMC keys (T8112 M2 Air) */
    mock_smc_set_u32(&hw, APPLE_SMC_KEY_NKEY, 512u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_MSLD, 0u); /* Lid open */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0AV, 12100u);
    mock_smc_set_s16(&hw, APPLE_SMC_KEY_B0AC, 0);
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0RM, 4000u);
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0FC, 5000u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_CH0C, 1u); /* Optimized charging hold */
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_AC_N, 1u);

    /* Pre-load stale RTKit SYSLOG, IOREPORT, and async lid-closed notification in I2A FIFO */
    uint64_t stale_syslog = ((uint64_t)APPLE_RTKIT_MSG_SYSLOG_LOG << APPLE_RTKIT_MSG_TYPE_SHIFT) | 0x42ULL;
    uint64_t stale_iorep  = ((uint64_t)APPLE_RTKIT_MSG_IOREPORT_ACK8 << APPLE_RTKIT_MSG_TYPE_SHIFT) | 0x7ULL;
    uint64_t stale_lid    = (uint64_t)APPLE_SMC_CMD_NOTIFICATION | ((uint64_t)0x72010001u << 32);
    mock_smc_push_rx(&hw, APPLE_RTKIT_EP_SYSLOG, stale_syslog);
    mock_smc_push_rx(&hw, APPLE_RTKIT_EP_IOREPORT, stale_iorep);
    mock_smc_push_rx(&hw, APPLE_SMC_ENDPOINT, stale_lid);

    /* Warm attach with known T8112 SRAM address: must NOT send CMD_INITIALIZE or reset SMC! */
    apple_smc_dev_t smc;
    assert(apple_smc_attach_running(&smc, &ops, APPLE_SMC_T8112_SRAM_BASE) == APPLE_SMC_OK);
    assert(smc.warm_attached);
    assert(smc.shmem_addr == APPLE_SMC_T8112_SRAM_BASE);
    assert(hw.init_cmd_count == 0u);         /* Zero disturbance to m1n1 SMC RTKit / MTP gP08! */
    assert(hw.syslog_echo_count == 1u);      /* Echoed SYSLOG so IOP never blocks */
    assert(hw.ioreport_echo_count == 1u);    /* Echoed IOREPORT so IOP never blocks */
    assert(smc.rtkit_sys_acks == 2u);
    assert(smc.lid_valid && smc.lid_closed); /* Async 0x72010001 notification decoded */

    /* Poll MSLD key -> reflects lid open (0), then lid closed (1) */
    bool closed = true;
    assert(apple_smc_read_lid_state(&smc, &closed) == APPLE_SMC_OK && !closed);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_MSLD, 1u);
    assert(apple_smc_read_lid_state(&smc, &closed) == APPLE_SMC_OK && closed);

    /* Verify CH0C charging inhibit flag reported cleanly */
    apple_battery_status_t batt;
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online && batt.charging_inhibited && batt.charge_inhibit == 1u);

    /* Warm attach with unknown SRAM (0ULL) while pending notification sits in FIFO:
     * must filter notification and NEVER mistake it for shmem_addr! */
    mock_smc_push_rx(&hw, APPLE_SMC_ENDPOINT, stale_lid);
    apple_smc_dev_t smc2;
    assert(apple_smc_attach_running(&smc2, &ops, 0ULL) == APPLE_SMC_OK);
    assert(smc2.warm_attached);
    assert(hw.init_cmd_count == 1u);
    assert(smc2.shmem_addr == APPLE_SMC_T6041_SRAM_BASE);
    assert(smc2.lid_valid && smc2.lid_closed);

    printf("[PASS] test_smc_warm_attach_rtkit_and_lid_switch (warm attach without reset, SYSLOG/IOREPORT acks, MSLD lid & CH0C)\n");
}

static void test_fanless_t8112_thermal_throttling(void)
{
    mock_smc_hw_t smc_hw;
    memset(&smc_hw, 0, sizeof(smc_hw));
    mock_smc_set_u8(&smc_hw, APPLE_SMC_KEY_FNUM, 0u); /* Fanless M2 Air J413 */
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TP01, 55.0f);
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TG05, 50.0f);
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TB0T, 32.0f);

    apple_smc_transport_ops_t smc_ops = {
        .send_msg    = mock_smc_send,
        .recv_msg    = mock_smc_recv,
        .shmem_read  = mock_smc_shmem_read,
        .shmem_write = mock_smc_shmem_write,
        .ctx         = &smc_hw,
        .udelay      = NULL
    };

    apple_smc_dev_t smc;
    assert(apple_smc_init(&smc, &smc_ops) == APPLE_SMC_OK);

    apple_fan_ctrl_t fctrl;
    assert(apple_fan_ctrl_init(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    assert(fctrl.fan_count == 0u);

    mock_dvfs_hw_t dvfs_hw;
    memset(&dvfs_hw, 0, sizeof(dvfs_hw));
    apple_dvfs_mmio_ops_t dvfs_ops = {
        .read64      = mock_dvfs_read64,
        .write64     = mock_dvfs_write64,
        .udelay      = mock_dvfs_udelay,
        .ctx         = &dvfs_hw,
        .region_size = NULL
    };
    apple_dvfs_pep_t pep;
    assert(apple_dvfs_init(&pep, APPLE_SOC_T8112, &dvfs_ops) == APPLE_DVFS_OK);

    /* Default fanless onset is macOS-grade 85.0 C (850 dC) */
    assert(fctrl.cfg.fanless_start_dc == 850);

    /* 55 C and 85 C -> 100% ceiling, PCPU at max P-state 17 (3492 MHz) */
    assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    assert(fctrl.recommended_dvfs_ceiling_pct == 100u);
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TP01, 85.0f);
    assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    assert(fctrl.recommended_dvfs_ceiling_pct == 100u);
    assert(apple_dvfs_set_global_thermal_ceiling(&pep, fctrl.recommended_dvfs_ceiling_pct) == APPLE_DVFS_OK);
    uint32_t ps = 0u;
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);

    /* Sustained 95.0 C -> EMA converges to 95.0 C -> 75% smooth slope (MHz-linear P10=2724 MHz), ZERO fan writes */
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TP01, 95.0f);
    for (int s = 0; s < 24; s++) {
        assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    }
    assert(fctrl.failsafe_active && !fctrl.hard_guard_active);
    assert(fctrl.recommended_dvfs_ceiling_pct == 75u);
    assert(apple_dvfs_set_global_thermal_ceiling(&pep, fctrl.recommended_dvfs_ceiling_pct) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 10u);

    /* Sustained 102.0 C -> EMA converges to 102.0 C -> 45% smooth slope (MHz-linear P6=1968 MHz) */
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TP01, 102.0f);
    for (int s = 0; s < 24; s++) {
        assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    }
    assert(fctrl.failsafe_active && !fctrl.hard_guard_active);
    assert(fctrl.recommended_dvfs_ceiling_pct == 45u);
    assert(apple_dvfs_set_global_thermal_ceiling(&pep, fctrl.recommended_dvfs_ceiling_pct) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 6u);

    /* Sustained 106.0 C -> EMA converges to 106.0 C -> 30% fanless floor, hard_guard_active set, ZERO fan writes */
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TP01, 106.0f);
    for (int s = 0; s < 24; s++) {
        assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    }
    assert(fctrl.failsafe_active && fctrl.hard_guard_active);
    assert(fctrl.recommended_dvfs_ceiling_pct == 30u);
    assert(apple_fan_ctrl_restore_auto(&fctrl, &smc) == APPLE_SMC_OK);
    assert(smc_hw.fan_write_count == 0u);

    /* Also verify fanless Mac where FNum key is completely absent (KEY_NOT_FND -> fan_count == 0) */
    mock_smc_hw_t absent_hw;
    memset(&absent_hw, 0, sizeof(absent_hw));
    mock_smc_set_flt_f(&absent_hw, APPLE_SMC_KEY_TP09, 60.0f);
    smc_ops.ctx = &absent_hw;
    apple_smc_dev_t smc_absent;
    apple_fan_ctrl_t fctrl_absent;
    assert(apple_smc_init(&smc_absent, &smc_ops) == APPLE_SMC_OK);
    assert(apple_fan_ctrl_init(&fctrl_absent, &smc_absent, NULL) == APPLE_SMC_OK);
    assert(fctrl_absent.fan_count == 0u);
    assert(apple_fan_ctrl_step(&fctrl_absent, &smc_absent, NULL) == APPLE_SMC_OK);
    assert(absent_hw.fan_write_count == 0u);

    printf("[PASS] test_fanless_t8112_thermal_throttling (M2 Air J413 FNum=0/absent, progressive & 105C guard, 0 fan writes)\n");
}

/* ==========================================================================
 * 3. Mock CD3217 / ACE I2C Type-C PD Harness
 * ========================================================================== */

typedef struct {
    uint32_t mode;
    uint64_t int_event1;
    uint64_t int_mask1;
    uint64_t status;
    uint16_t power_status;
    uint64_t data_status;
    uint32_t active_pdo;
    uint32_t active_rdo;
    uint32_t cmd1;
    uint32_t last_executed_cmd;
    uint8_t  data1[64];
    size_t   data1_len;
} mock_pd_hw_t;

static int mock_pd_read(void *ctx, uint8_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
    (void)addr;
    mock_pd_hw_t *hw = (mock_pd_hw_t *)ctx;
    memset(buf, 0, len);
    switch (reg) {
        case APPLE_PD_REG_MODE:
            memcpy(buf, &hw->mode, len <= 4u ? len : 4u);
            return 0;
        case APPLE_PD_REG_INT_EVENT1:
            memcpy(buf, &hw->int_event1, len <= 8u ? len : 8u);
            return 0;
        case APPLE_PD_REG_STATUS:
            memcpy(buf, &hw->status, len <= 8u ? len : 8u);
            return 0;
        case APPLE_PD_REG_POWER_STATUS:
            memcpy(buf, &hw->power_status, len <= 2u ? len : 2u);
            return 0;
        case APPLE_PD_REG_DATA_STATUS:
            memcpy(buf, &hw->data_status, len <= 8u ? len : 8u);
            return 0;
        case APPLE_PD_REG_ACTIVE_CONTRACT_PDO:
            memcpy(buf, &hw->active_pdo, len <= 4u ? len : 4u);
            return 0;
        case APPLE_PD_REG_ACTIVE_CONTRACT_RDO:
            memcpy(buf, &hw->active_rdo, len <= 4u ? len : 4u);
            return 0;
        case APPLE_PD_REG_CMD1:
            memcpy(buf, &hw->cmd1, len <= 4u ? len : 4u);
            return 0;
        default:
            return 0;
    }
}

static int mock_pd_write(void *ctx, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t len)
{
    (void)addr;
    mock_pd_hw_t *hw = (mock_pd_hw_t *)ctx;
    if (reg == APPLE_PD_REG_INT_MASK1 && len == 8u) {
        memcpy(&hw->int_mask1, buf, 8u);
        return 0;
    }
    if (reg == APPLE_PD_REG_INT_CLEAR1 && len == 8u) {
        uint64_t clr = 0ULL;
        memcpy(&clr, buf, 8u);
        hw->int_event1 &= ~clr;
        return 0;
    }
    if (reg == APPLE_PD_REG_DATA1 && len <= sizeof(hw->data1)) {
        memcpy(hw->data1, buf, len);
        hw->data1_len = len;
        return 0;
    }
    if (reg == APPLE_PD_REG_CMD1 && len == 4u) {
        uint32_t cmd = 0u;
        memcpy(&cmd, buf, 4u);
        hw->last_executed_cmd = cmd;
        if (cmd == APPLE_PD_CMD_DATA_ROLE_SWAP) {
            hw->status ^= APPLE_PD_STATUS_DATA_ROLE_DFP;
        } else if (cmd == APPLE_PD_CMD_POWER_ROLE_SWAP) {
            hw->status ^= APPLE_PD_STATUS_PORT_ROLE_SOURCE;
            hw->power_status ^= APPLE_PD_PWR_IS_SOURCE;
        }
        hw->cmd1 = 0u; /* Completed immediately */
        return 0;
    }
    return 0;
}

static void test_ucm_pd_epr_roleswap_and_mux(void)
{
    /* Verify safe disconnected stub mode (when UCM0 ACPI lacks SPB I2C during bring-up) */
    apple_ucm_pd_port_t stub_port;
    assert(apple_ucm_pd_init_disconnected(&stub_port, 0u, 0x38u) == APPLE_PD_OK);
    assert(stub_port.initialized && stub_port.stub_mode && !stub_port.connected);
    apple_tcpci_regs_t stub_regs;
    assert(apple_ucm_pd_get_tcpci_regs(&stub_port, &stub_regs) == APPLE_PD_OK);
    assert(stub_regs.cc_status == 0u && stub_regs.power_status == 0u && stub_regs.role_control == 0x4Au);
    assert(apple_ucm_pd_handle_irq(&stub_port) == APPLE_PD_OK);
    assert(apple_ucm_pd_hard_reset(&stub_port) == APPLE_PD_ERR_I2C);

    mock_pd_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.mode = APPLE_PD_MODE_APP;

    apple_pd_i2c_ops_t ops = {
        .read_reg  = mock_pd_read,
        .write_reg = mock_pd_write,
        .ctx       = &hw,
        .udelay    = NULL
    };

    apple_ucm_pd_port_t port;
    assert(apple_ucm_pd_init(&port, 0u, 0x38u, &ops) == APPLE_PD_OK);
    assert(port.mode_fourcc == APPLE_PD_MODE_APP);
    assert(!port.connected);
    assert(port.cc_orientation == APPLE_CC_NONE);
    assert(port.mux_mode == APPLE_MUX_DISCONNECTED);

    /* Plug in 140W Apple USB-C PD 3.1 EPR charger (28V / 5A) on flipped CC2 */
    /* Fixed PDO: Voltage = 28000/50 = 560 (0x230) << 10, Current = 5000/10 = 500 (0x1F4), Bit 23 = EPR */
    uint32_t pdo_140w = (1u << 23) | (560u << 10) | 500u;
    uint32_t rdo_140w = (8u << 28) | (500u << 10) | 500u; /* Object Pos 8 (EPR), 5.0A op */

    hw.status       = APPLE_PD_STATUS_PLUG_PRESENT | APPLE_PD_STATUS_PLUG_UPSIDE_DOWN; /* Sink, UFP, CC2 */
    hw.power_status = APPLE_PD_PWR_CONNECTION;
    hw.data_status  = APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB2;
    hw.active_pdo   = pdo_140w;
    hw.active_rdo   = rdo_140w;
    hw.int_event1   = APPLE_PD_INT_PLUG_EVENT | APPLE_PD_INT_NEW_CONTRACT_CONSUMER;

    assert(apple_ucm_pd_handle_irq(&port) == APPLE_PD_OK);
    assert(hw.int_event1 == 0ULL);
    assert(port.connected);
    assert(port.cc_orientation == APPLE_CC_CC2_FLIPPED);
    assert(port.power_role == APPLE_PD_POWER_SINK);
    assert(port.data_role == APPLE_PD_DATA_UFP_DEVICE);
    assert(port.contract.valid && port.contract.is_epr);
    assert(port.contract.voltage_mv == 28000u);
    assert(port.contract.current_ma == 5000u);
    assert(port.contract.power_mw == 140000u);
    assert(port.mux_mode == APPLE_MUX_USB_ONLY);

    /* Verify synthesized TCPCI registers for UcmTcpciCx */
    apple_tcpci_regs_t tcpci;
    assert(apple_ucm_pd_get_tcpci_regs(&port, &tcpci) == APPLE_PD_OK);
    assert((tcpci.tcpc_control & 0x01u) == 0x01u); /* CC2 flipped */
    assert((tcpci.power_status & 0x05u) == 0x05u); /* VBUS_PRESENT | SINKING_VBUS */

    /* Drain attach + contract + mux events */
    apple_ucm_event_t ev;
    assert(apple_ucm_pd_pop_event(&port, &ev) && ev.kind == APPLE_UCM_EVT_ATTACH);
    assert(apple_ucm_pd_pop_event(&port, &ev) && ev.kind == APPLE_UCM_EVT_PD_CONTRACT && ev.contract.power_mw == 140000u);
    assert(apple_ucm_pd_pop_event(&port, &ev) && ev.kind == APPLE_UCM_EVT_MUX_CHANGE && ev.mux_mode == APPLE_MUX_USB_ONLY);
    assert(!apple_ucm_pd_pop_event(&port, &ev));

    /* Test EPR AVS (15V-28V, 140W PDP, requesting 24.0V @ 5.0A = 120W) pure decode */
    apple_pd_contract_t avs;
    uint32_t pdo_avs = (3u << 30) | (1u << 28) | (280u << 17) | (150u << 8) | 140u;
    uint32_t rdo_avs = (9u << 28) | ((24000u / 25u) << 9) | (5000u / 50u);
    assert(apple_pd_decode_contract(pdo_avs, rdo_avs, &avs) == APPLE_PD_OK);
    assert(avs.valid && avs.is_epr && avs.kind == APPLE_PDO_KIND_EPR_AVS);
    assert(avs.voltage_mv == 24000u && avs.current_ma == 5000u && avs.power_mw == 120000u);

    /* Request USB Host Data Role Swap (UFP Device -> DFP Host) */
    assert(apple_ucm_pd_request_data_role_swap(&port, APPLE_PD_DATA_DFP_HOST) == APPLE_PD_OK);
    assert(hw.last_executed_cmd == APPLE_PD_CMD_DATA_ROLE_SWAP);
    assert(port.data_role == APPLE_PD_DATA_DFP_HOST);
    assert(apple_ucm_pd_pop_event(&port, &ev) && ev.kind == APPLE_UCM_EVT_DATA_ROLE_SWAP &&
           ev.data_role == APPLE_PD_DATA_DFP_HOST);

    /* Request Power Role Swap (SINK -> SOURCE) */
    assert(apple_ucm_pd_request_power_role_swap(&port, APPLE_PD_POWER_SOURCE) == APPLE_PD_OK);
    assert(hw.last_executed_cmd == APPLE_PD_CMD_POWER_ROLE_SWAP);
    assert(port.power_role == APPLE_PD_POWER_SOURCE);
    assert(apple_ucm_pd_pop_event(&port, &ev) && ev.kind == APPLE_UCM_EVT_POWER_ROLE_SWAP &&
           ev.power_role == APPLE_PD_POWER_SOURCE);

    /* Switch Alt-Mode Mux: USB3 + DP 2-lane (Pin D) -> DP 4-lane (Pin C) -> USB4/TBT */
    hw.data_status = APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB3 | APPLE_PD_DATA_DP_CONNECTION |
                     ((uint64_t)APPLE_PD_DP_PIN_D_2LANE << APPLE_PD_DATA_DP_PIN_SHIFT);
    hw.int_event1  = APPLE_PD_INT_DATA_STATUS_UPDATE;
    assert(apple_ucm_pd_handle_irq(&port) == APPLE_PD_OK);
    assert(port.mux_mode == APPLE_MUX_USB3_DP_2LANE);
    assert(apple_ucm_pd_pop_event(&port, &ev) && ev.kind == APPLE_UCM_EVT_MUX_CHANGE &&
           ev.mux_mode == APPLE_MUX_USB3_DP_2LANE);

    hw.data_status = APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_DP_CONNECTION |
                     ((uint64_t)APPLE_PD_DP_PIN_C_4LANE << APPLE_PD_DATA_DP_PIN_SHIFT);
    hw.int_event1  = APPLE_PD_INT_DATA_STATUS_UPDATE;
    assert(apple_ucm_pd_handle_irq(&port) == APPLE_PD_OK);
    assert(port.mux_mode == APPLE_MUX_DP_4LANE);
    assert(apple_ucm_pd_pop_event(&port, &ev) && ev.kind == APPLE_UCM_EVT_MUX_CHANGE &&
           ev.mux_mode == APPLE_MUX_DP_4LANE);

    hw.data_status = APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB4_CONNECTION;
    hw.int_event1  = APPLE_PD_INT_DATA_STATUS_UPDATE;
    assert(apple_ucm_pd_handle_irq(&port) == APPLE_PD_OK);
    assert(port.mux_mode == APPLE_MUX_USB4_TBT);
    assert(apple_ucm_pd_pop_event(&port, &ev) && ev.kind == APPLE_UCM_EVT_MUX_CHANGE &&
           ev.mux_mode == APPLE_MUX_USB4_TBT);

    /* Clean Unplug */
    hw.status       = 0ULL;
    hw.power_status = 0u;
    hw.data_status  = 0ULL;
    hw.active_pdo   = 0u;
    hw.active_rdo   = 0u;
    hw.int_event1   = APPLE_PD_INT_PLUG_EVENT;
    assert(apple_ucm_pd_handle_irq(&port) == APPLE_PD_OK);
    assert(!port.connected);
    assert(port.cc_orientation == APPLE_CC_NONE);
    assert(port.mux_mode == APPLE_MUX_DISCONNECTED);
    assert(apple_ucm_pd_pop_event(&port, &ev) && ev.kind == APPLE_UCM_EVT_DETACH);

    printf("[PASS] test_ucm_pd_epr_roleswap_and_mux (stub fallback, plug/unplug, 140W EPR, AVS, DR/PR swap, DP/USB4 mux)\n");
}

static void test_smc_kbd_backlight_lid_and_als(void)
{
    /* 1. Pure 0..255 <-> 12-bit 0x0000..0x0FFF codec exact bijective round-trip */
    assert(apple_smc_kbd_level_to_raw12(0u) == 0x0000u);
    assert(apple_smc_kbd_level_to_raw12(255u) == 0x0FFFu);
    assert(apple_smc_kbd_raw12_to_level(0x0000u) == 0u);
    assert(apple_smc_kbd_raw12_to_level(0x0FFFu) == 255u);
    assert(apple_smc_kbd_raw12_to_level(0xFFFFu) == 255u); /* Clamp out-of-range */
    for (uint32_t lvl = 0u; lvl <= 255u; lvl++) {
        uint16_t raw = apple_smc_kbd_level_to_raw12((uint8_t)lvl);
        assert(raw <= APPLE_SMC_KBD_BL_MAX_RAW);
        assert(apple_smc_kbd_raw12_to_level(raw) == (uint8_t)lvl);
    }

    /* 2. Apple Silicon MacBook Air M2: LKSB (2B BE 0x0000..0x0FFF) + LKSF (2B BE ms) */
    mock_smc_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    const uint8_t zero2[2] = { 0x00u, 0x00u };
    mock_smc_set_key(&hw, APPLE_SMC_KEY_LKSB, APPLE_SMC_TYPE_HEX, zero2, 2u);
    mock_smc_set_key(&hw, APPLE_SMC_KEY_LKSF, APPLE_SMC_TYPE_HEX, zero2, 2u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_MSLD, 0u); /* Lid open */

    apple_smc_transport_ops_t ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = mock_smc_on_note,
        .ctx             = &hw,
        .udelay          = NULL
    };

    apple_smc_dev_t smc;
    assert(apple_smc_init(&smc, &ops) == APPLE_SMC_OK);

    /* Full brightness (255 -> 0x0FFF BE) with 250 ms (0x00FA BE) fade */
    assert(apple_smc_set_kbd_backlight(&smc, 255u, 250u) == APPLE_SMC_OK);
    mock_smc_entry_t *lksb = mock_smc_find(&hw, APPLE_SMC_KEY_LKSB);
    mock_smc_entry_t *lksf = mock_smc_find(&hw, APPLE_SMC_KEY_LKSF);
    assert(lksb != NULL && lksb->data[0] == 0x0Fu && lksb->data[1] == 0xFFu);
    assert(lksf != NULL && lksf->data[0] == 0x00u && lksf->data[1] == 0xFAu);

    uint8_t read_lvl = 0u;
    assert(apple_smc_get_kbd_backlight(&smc, &read_lvl) == APPLE_SMC_OK && read_lvl == 255u);

    /* Mid brightness (128 -> round(128*4095/255) = 2056 = 0x0808 BE) with 1000 ms (0x03E8 BE) fade */
    assert(apple_smc_set_kbd_backlight(&smc, 128u, 1000u) == APPLE_SMC_OK);
    assert(lksb->data[0] == 0x08u && lksb->data[1] == 0x08u);
    assert(lksf->data[0] == 0x03u && lksf->data[1] == 0xE8u);
    assert(apple_smc_get_kbd_backlight(&smc, &read_lvl) == APPLE_SMC_OK && read_lvl == 128u);

    /* 3. Lid-close auto-dim + idempotent D0Exit suspend + lid-open smooth restore */
    assert(apple_smc_set_kbd_backlight(&smc, 192u, 200u) == APPLE_SMC_OK);
    bool lid_closed = false;
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_MSLD, 1u);
    assert(apple_smc_read_lid_state(&smc, &lid_closed) == APPLE_SMC_OK && lid_closed);
    assert(apple_smc_sync_lid_backlight(&smc, lid_closed, 150u) == APPLE_SMC_OK);
    assert(smc.kbd_bl_suspended && smc.kbd_bl_saved_level == 192u);
    assert(lksb->data[0] == 0x00u && lksb->data[1] == 0x00u);
    assert(lksf->data[0] == 0x00u && lksf->data[1] == 0x96u); /* 150 ms = 0x0096 */
    assert(apple_smc_get_kbd_backlight(&smc, &read_lvl) == APPLE_SMC_OK && read_lvl == 0u);

    /* Calling suspend again (e.g. D0Exit while lid already closed) MUST preserve saved level=192
     * and issue zero SMC traffic! */
    uint32_t sends_before = hw.total_send_count;
    assert(apple_smc_kbd_backlight_suspend(&smc, 150u) == APPLE_SMC_OK);
    assert(smc.kbd_bl_saved_level == 192u);
    assert(hw.total_send_count == sends_before);

    /* Lid opens (MSLD == 0) -> smoothly restores saved level 192 with 300 ms (0x012C BE) fade */
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_MSLD, 0u);
    assert(apple_smc_read_lid_state(&smc, &lid_closed) == APPLE_SMC_OK && !lid_closed);
    assert(apple_smc_sync_lid_backlight(&smc, lid_closed, 300u) == APPLE_SMC_OK);
    assert(!smc.kbd_bl_suspended);
    assert(lksf->data[0] == 0x01u && lksf->data[1] == 0x2Cu); /* 300 ms = 0x012C */
    assert(apple_smc_get_kbd_backlight(&smc, &read_lvl) == APPLE_SMC_OK && read_lvl == 192u);

    /* 4. LKSB present without LKSF: caches absent LKSF and continues cleanly */
    mock_smc_hw_t hw_nofade;
    memset(&hw_nofade, 0, sizeof(hw_nofade));
    mock_smc_set_key(&hw_nofade, APPLE_SMC_KEY_LKSB, APPLE_SMC_TYPE_HEX, zero2, 2u);
    ops.ctx = &hw_nofade;
    apple_smc_dev_t smc_nofade;
    assert(apple_smc_init(&smc_nofade, &ops) == APPLE_SMC_OK);
    assert(apple_smc_set_kbd_backlight(&smc_nofade, 160u, 250u) == APPLE_SMC_OK);
    assert(smc_nofade.kbd_fade_absent && !smc_nofade.kbd_lksb_absent);
    uint32_t nf_sends = hw_nofade.total_send_count;
    assert(apple_smc_set_kbd_backlight(&smc_nofade, 80u, 250u) == APPLE_SMC_OK);
    assert(hw_nofade.total_send_count == nf_sends + 1u); /* Only LKSB written; LKSF skipped */
    assert(apple_smc_get_kbd_backlight(&smc_nofade, &read_lvl) == APPLE_SMC_OK && read_lvl == 80u);

    /* 5. Legacy KSB0 fallback when LKSB is absent (1-byte & 2-byte) */
    mock_smc_hw_t hw_ksb0;
    memset(&hw_ksb0, 0, sizeof(hw_ksb0));
    mock_smc_set_u8(&hw_ksb0, APPLE_SMC_KEY_KSB0, 0u);
    ops.ctx = &hw_ksb0;
    apple_smc_dev_t smc_ksb0;
    assert(apple_smc_init(&smc_ksb0, &ops) == APPLE_SMC_OK);
    assert(apple_smc_set_kbd_backlight(&smc_ksb0, 144u, 200u) == APPLE_SMC_OK);
    assert(smc_ksb0.kbd_lksb_absent && !smc_ksb0.kbd_ksb0_absent && smc_ksb0.kbd_ksb0_size == 1u);
    assert(apple_smc_get_kbd_backlight(&smc_ksb0, &read_lvl) == APPLE_SMC_OK && read_lvl == 144u);

    /* 6. Desktop Mac (no LKSB, no KSB0, no ALS): graceful KEY_NOT_FND + ZERO repeat SMC traffic */
    mock_smc_hw_t hw_desktop;
    memset(&hw_desktop, 0, sizeof(hw_desktop));
    ops.ctx = &hw_desktop;
    apple_smc_dev_t smc_desk;
    assert(apple_smc_init(&smc_desk, &ops) == APPLE_SMC_OK);
    assert(apple_smc_set_kbd_backlight(&smc_desk, 100u, 200u) == APPLE_SMC_ERR_KEY_NOT_FND);
    assert(smc_desk.kbd_lksb_absent && smc_desk.kbd_ksb0_absent);
    uint32_t lux = 999u;
    assert(apple_smc_read_als_lux(&smc_desk, &lux) == APPLE_SMC_ERR_KEY_NOT_FND);
    assert(smc_desk.als_absent_mask == 0x07u);

    uint32_t desk_sends = hw_desktop.total_send_count;
    assert(apple_smc_set_kbd_backlight(&smc_desk, 120u, 200u) == APPLE_SMC_ERR_KEY_NOT_FND);
    assert(apple_smc_get_kbd_backlight(&smc_desk, &read_lvl) == APPLE_SMC_ERR_KEY_NOT_FND);
    assert(apple_smc_kbd_backlight_suspend(&smc_desk, 150u) == APPLE_SMC_ERR_KEY_NOT_FND);
    assert(apple_smc_read_als_lux(&smc_desk, &lux) == APPLE_SMC_ERR_KEY_NOT_FND);
    assert(hw_desktop.total_send_count == desk_sends); /* Zero extra SMC traffic! */

    /* 7. ALS lux reading (ALSL flt, ALSC ui16 fallback, ALI0 ui32 fallback) */
    mock_smc_hw_t hw_als;
    memset(&hw_als, 0, sizeof(hw_als));
    mock_smc_set_flt_f(&hw_als, APPLE_SMC_KEY_ALSL, 42.6f);
    ops.ctx = &hw_als;
    apple_smc_dev_t smc_als;
    assert(apple_smc_init(&smc_als, &ops) == APPLE_SMC_OK);
    assert(apple_smc_read_als_lux(&smc_als, &lux) == APPLE_SMC_OK && lux == 43u);
    assert(smc_als.als_valid && smc_als.last_als_lux == 43u);

    /* Negative sensor dark offset clamps safely to 0 lux */
    mock_smc_set_flt_f(&hw_als, APPLE_SMC_KEY_ALSL, -0.5f);
    assert(apple_smc_read_als_lux(&smc_als, &lux) == APPLE_SMC_OK && lux == 0u);

    /* Fallback to ALSC (ui16) when ALSL absent */
    mock_smc_hw_t hw_alsc;
    memset(&hw_alsc, 0, sizeof(hw_alsc));
    mock_smc_set_u16(&hw_alsc, APPLE_SMC_KEY_ALSC, 180u);
    ops.ctx = &hw_alsc;
    apple_smc_dev_t smc_alsc;
    assert(apple_smc_init(&smc_alsc, &ops) == APPLE_SMC_OK);
    assert(apple_smc_read_als_lux(&smc_alsc, &lux) == APPLE_SMC_OK && lux == 180u);
    assert((smc_alsc.als_absent_mask & 0x01u) != 0u); /* ALSL cached absent */

    /* Fallback to ALI0 (ui32) when ALSL and ALSC absent */
    mock_smc_hw_t hw_ali0;
    memset(&hw_ali0, 0, sizeof(hw_ali0));
    mock_smc_set_u32(&hw_ali0, APPLE_SMC_KEY_ALI0, 350u);
    ops.ctx = &hw_ali0;
    apple_smc_dev_t smc_ali0;
    assert(apple_smc_init(&smc_ali0, &ops) == APPLE_SMC_OK);
    assert(apple_smc_read_als_lux(&smc_ali0, &lux) == APPLE_SMC_OK && lux == 350u);
    assert((smc_ali0.als_absent_mask & 0x03u) == 0x03u); /* ALSL & ALSC cached absent */

    /* 8. Auto-backlight inverse curve: dim room -> bright, daylight -> 0, monotonic */
    assert(apple_smc_compute_auto_kbd_level(0u) == 255u);
    assert(apple_smc_compute_auto_kbd_level(10u) == 220u);
    assert(apple_smc_compute_auto_kbd_level(50u) == 150u);
    assert(apple_smc_compute_auto_kbd_level(150u) == 60u);
    assert(apple_smc_compute_auto_kbd_level(300u) == 0u);
    assert(apple_smc_compute_auto_kbd_level(10000u) == 0u);
    assert(apple_smc_compute_auto_kbd_level(UINT32_MAX) == 0u);

    uint8_t prev_auto = 255u;
    for (uint32_t l = 0u; l <= 400u; l++) {
        uint8_t cur_auto = apple_smc_compute_auto_kbd_level(l);
        assert(cur_auto <= prev_auto);
        prev_auto = cur_auto;
    }

    printf("[PASS] test_smc_kbd_backlight_lid_and_als (LKSB/LKSF BE, lid dim/restore, KSB0/absent fallback, ALSL/ALSC/ALI0 & auto curve)\n");
}

/* ==========================================================================
 * 4. Mock Apple ATC-PHY MMIO Harness & DP 1.4 Alt-Mode Tests
 * ========================================================================== */

typedef struct {
    uint32_t power_ctrl;
    uint32_t power_status;
    uint32_t lane_mode;
    uint32_t crossbar;
    uint32_t pipehandler_mux_ctrl;
    uint32_t lane_swap;
    uint32_t dp_aux_ctrl;
    uint32_t dp_hpd_ctrl;
    uint32_t dp_link_cfg;
    uint32_t pipe_status;
    uint64_t aperture_size;
    uint32_t mmio_ops_count;
    uint32_t delay_usec_total;
    uint32_t pll_lock_polls;
    uint32_t pipe_lock_polls;
    uint32_t hpd_irq_pulses_seen;
    bool     stick_pll_unlocked;
    bool     stick_pipe_unlocked;
} mock_atc_hw_t;

static uint64_t mock_atc_region_size(void *ctx)
{
    mock_atc_hw_t *hw = (mock_atc_hw_t *)ctx;
    return hw->aperture_size;
}

static uint32_t mock_atc_read32(void *ctx, uint32_t offset)
{
    mock_atc_hw_t *hw = (mock_atc_hw_t *)ctx;
    assert((uint64_t)offset + sizeof(uint32_t) <= hw->aperture_size);
    hw->mmio_ops_count++;

    switch (offset) {
        case APPLE_ATC_REG_POWER_CTRL:
            return hw->power_ctrl;
        case APPLE_ATC_REG_POWER_STATUS:
            if (hw->stick_pll_unlocked) {
                return 0u;
            }
            if (hw->pll_lock_polls > 0u) {
                hw->pll_lock_polls--;
                return 0u;
            }
            return hw->power_status;
        case APPLE_ATC_REG_LANE_MODE:
            return hw->lane_mode;
        case APPLE_ATC_REG_CROSSBAR:
            return hw->crossbar;
        case APPLE_ATC_REG_PIPEHANDLER_MUX_CTRL:
            return hw->pipehandler_mux_ctrl;
        case APPLE_ATC_REG_LANE_SWAP:
            return hw->lane_swap;
        case APPLE_ATC_REG_DP_AUX_CTRL:
            return hw->dp_aux_ctrl;
        case APPLE_ATC_REG_DP_HPD_CTRL:
            return hw->dp_hpd_ctrl;
        case APPLE_ATC_REG_DP_LINK_CFG:
            return hw->dp_link_cfg;
        case APPLE_ATC_REG_PIPE_STATUS:
            if (hw->stick_pipe_unlocked) {
                return 0u;
            }
            if (hw->pipe_lock_polls > 0u) {
                hw->pipe_lock_polls--;
                return 0u;
            }
            return hw->pipe_status;
        default:
            return 0u;
    }
}

static void mock_atc_write32(void *ctx, uint32_t offset, uint32_t val)
{
    mock_atc_hw_t *hw = (mock_atc_hw_t *)ctx;
    assert((uint64_t)offset + sizeof(uint32_t) <= hw->aperture_size);
    hw->mmio_ops_count++;

    switch (offset) {
        case APPLE_ATC_REG_POWER_CTRL:
            hw->power_ctrl = val;
            if ((val & (APPLE_ATC_PWR_PHY_EN | APPLE_ATC_PWR_PLL_EN | APPLE_ATC_PWR_RESET_N)) ==
                (APPLE_ATC_PWR_PHY_EN | APPLE_ATC_PWR_PLL_EN | APPLE_ATC_PWR_RESET_N)) {
                hw->pll_lock_polls = 2u;
                hw->power_status   = APPLE_ATC_PWR_STAT_PLL_LOCK | APPLE_ATC_PWR_STAT_PHY_READY;
            } else {
                hw->power_status = 0u;
            }
            break;
        case APPLE_ATC_REG_LANE_MODE:
            hw->lane_mode = val;
            break;
        case APPLE_ATC_REG_CROSSBAR: {
            hw->crossbar = val;
            hw->pipe_lock_polls = 2u;
            uint32_t proto = val & APPLE_ATC_CROSSBAR_PROTO_MASK;
            if (proto == APPLE_ATC_CROSSBAR_PROTO_USB3) {
                hw->pipe_status = APPLE_ATC_PIPE_STAT_MUX_LOCKED | APPLE_ATC_PIPE_STAT_USB3_READY;
            } else if (proto == APPLE_ATC_CROSSBAR_PROTO_DP) {
                hw->pipe_status = APPLE_ATC_PIPE_STAT_MUX_LOCKED | APPLE_ATC_PIPE_STAT_DP_READY;
            } else if (proto == APPLE_ATC_CROSSBAR_PROTO_USB3_DP) {
                hw->pipe_status = APPLE_ATC_PIPE_STAT_MUX_LOCKED |
                                  APPLE_ATC_PIPE_STAT_USB3_READY |
                                  APPLE_ATC_PIPE_STAT_DP_READY;
            } else {
                hw->pipe_status = 0u;
            }
            break;
        }
        case APPLE_ATC_REG_PIPEHANDLER_MUX_CTRL:
            hw->pipehandler_mux_ctrl = val;
            break;
        case APPLE_ATC_REG_LANE_SWAP:
            hw->lane_swap = val;
            break;
        case APPLE_ATC_REG_DP_AUX_CTRL:
            hw->dp_aux_ctrl = val;
            break;
        case APPLE_ATC_REG_DP_HPD_CTRL:
            hw->dp_hpd_ctrl = val;
            if ((val & APPLE_ATC_HPD_IRQ_PULSE) != 0u) {
                hw->hpd_irq_pulses_seen++;
            }
            break;
        case APPLE_ATC_REG_DP_LINK_CFG:
            hw->dp_link_cfg = val;
            break;
        default:
            break;
    }
}

static void mock_atc_udelay(void *ctx, uint32_t usec)
{
    mock_atc_hw_t *hw = (mock_atc_hw_t *)ctx;
    hw->delay_usec_total += usec;
}

static void test_atc_phy_profiles_modes_hpd_and_caps(void)
{
    /* 1. Multi-SoC ATC-PHY profiles & known MMIO base verification */
    const apple_soc_atc_profile_t *m1 = apple_atc_phy_get_soc_profile(APPLE_SOC_T8103);
    const apple_soc_atc_profile_t *m2 = apple_atc_phy_get_soc_profile(APPLE_SOC_T8112);
    const apple_soc_atc_profile_t *m2p = apple_atc_phy_get_soc_profile(APPLE_SOC_T6020);
    const apple_soc_atc_profile_t *m2m = apple_atc_phy_get_soc_profile(APPLE_SOC_T6021);
    const apple_soc_atc_profile_t *m4 = apple_atc_phy_get_soc_profile(APPLE_SOC_T8132);
    const apple_soc_atc_profile_t *m4m = apple_atc_phy_get_soc_profile(APPLE_SOC_T6041);

    assert(m1 != NULL && m1->port_count == 2u);
    assert(m2 != NULL && m2->port_count == 2u);
    assert(m2->ports[0].core_mmio_base == 0x383000000ULL);
    assert(m2->ports[1].core_mmio_base == 0x503000000ULL);
    assert(m2p != NULL && m2p->port_count == 3u);
    assert(m2m != NULL && m2m->port_count == 3u);
    assert(m4 != NULL && m4->port_count == 2u);
    assert(m4->ports[0].core_mmio_base == 0x403000000ULL &&
           m4->ports[0].lpdptx_mmio_base == 0x402A90000ULL &&
           m4->ports[0].core_mmio_size == 0x58000ULL);
    assert(m4->ports[1].core_mmio_base == 0x40B000000ULL &&
           m4->ports[1].lpdptx_mmio_base == 0x40AA90000ULL);
    assert(m4m != NULL && m4m->port_count == 4u);
    assert(m4m->ports[0].core_mmio_base == 0x383000000ULL);
    assert(m4m->ports[1].core_mmio_base == 0x38B000000ULL);
    assert(m4m->ports[2].core_mmio_base == 0x393000000ULL);
    assert(m4m->ports[3].core_mmio_base == 0x39B000000ULL);
    assert(m4m->ports[3].lpdptx_mmio_base == 0x39AA90000ULL);
    assert(m4m->ports[3].port_index == 3u && m4m->ports[3].supports_dsc);

    assert(apple_atc_phy_is_known_mmio_base(0x383000000ULL));
    assert(apple_atc_phy_is_known_mmio_base(0x503000000ULL));
    assert(apple_atc_phy_is_known_mmio_base(0x382A90000ULL));
    assert(apple_atc_phy_is_known_mmio_base(0x39B000000ULL)); /* T6041 atc-phy3 core */
    assert(apple_atc_phy_is_known_mmio_base(0x39AA90000ULL)); /* T6041 atc-phy3 LPDPTX */
    uint8_t resolved_p3 = 0xFFu;
    bool resolved_core = false;
    assert(apple_atc_phy_resolve_port_by_mmio_base(APPLE_SOC_T6041, 0x39B000000ULL, &resolved_p3, &resolved_core));
    assert(resolved_p3 == 3u && resolved_core);
    assert(apple_atc_phy_resolve_port_by_mmio_base(APPLE_SOC_T6041, 0x39AA90000ULL, &resolved_p3, &resolved_core));
    assert(resolved_p3 == 3u && !resolved_core);
    assert(!apple_atc_phy_is_known_mmio_base(0x235010000ULL)); /* T8112 i2c0 MUST NOT match! */
    assert(!apple_atc_phy_is_known_mmio_base(0ULL));

    /* 2. DisplayPort 1.4 link-rate & bandwidth capability math */
    apple_dp_link_caps_t caps;
    assert(apple_atc_phy_calc_dp_caps(4u, APPLE_DP_LINK_RATE_HBR3, true, &caps) == APPLE_ATC_OK);
    assert(caps.raw_bw_mbps == 32400u && caps.effective_bw_mbps == 25920u);
    assert(caps.max_pixel_clock_khz == 1080000u);
    assert(caps.max_width == 3840u && caps.max_height == 2160u && caps.max_refresh_hz == 120u);
    assert(caps.supports_4k120 && caps.supports_6k60_dsc);
    assert(caps.dsc_max_width == 6016u && caps.dsc_max_height == 3384u && caps.dsc_max_refresh_hz == 60u);

    assert(apple_atc_phy_calc_dp_caps(2u, APPLE_DP_LINK_RATE_HBR3, true, &caps) == APPLE_ATC_OK);
    assert(caps.raw_bw_mbps == 16200u && caps.effective_bw_mbps == 12960u);
    assert(caps.max_pixel_clock_khz == 540000u);
    assert(caps.max_width == 3840u && caps.max_height == 2160u && caps.max_refresh_hz == 60u);
    assert(caps.supports_4k60 && !caps.supports_4k120);

    assert(apple_atc_phy_calc_dp_caps(4u, APPLE_DP_LINK_RATE_HBR2, true, &caps) == APPLE_ATC_OK);
    assert(caps.raw_bw_mbps == 21600u && caps.effective_bw_mbps == 17280u);
    assert(caps.max_pixel_clock_khz == 720000u);
    assert(caps.max_width == 3840u && caps.max_height == 2160u && caps.max_refresh_hz == 60u);

    assert(apple_atc_phy_calc_dp_caps(4u, APPLE_DP_LINK_RATE_HBR, false, &caps) == APPLE_ATC_OK);
    assert(caps.effective_bw_mbps == 8640u && caps.max_width == 2560u && caps.max_height == 1440u);

    assert(apple_atc_phy_calc_dp_caps(4u, APPLE_DP_LINK_RATE_RBR, false, &caps) == APPLE_ATC_OK);
    assert(caps.effective_bw_mbps == 5184u && caps.max_width == 1920u && caps.max_height == 1080u);

    assert(apple_atc_phy_calc_dp_caps(2u, APPLE_DP_LINK_RATE_RBR, false, &caps) == APPLE_ATC_OK);
    assert(caps.effective_bw_mbps == 2592u && caps.max_width == 1280u && caps.max_height == 720u);

    /* 3. MMIO-backed ATC-PHY across all 4 crossbar modes + CC1/CC2 flip + HPD */
    mock_atc_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.aperture_size = APPLE_ATC_MMIO_DEFAULT_SIZE;

    apple_atc_mmio_ops_t ops = {
        .read32      = mock_atc_read32,
        .write32     = mock_atc_write32,
        .udelay      = mock_atc_udelay,
        .region_size = mock_atc_region_size,
        .ctx         = &hw
    };

    apple_atc_phy_t phy;
    assert(apple_atc_phy_init(&phy, APPLE_SOC_T8112, 0u, &ops) == APPLE_ATC_OK);
    assert(phy.initialized && phy.mmio_available && !phy.powered_on);
    assert(phy.mode == APPLE_ATC_MODE_OFF);
    assert(hw.power_ctrl == APPLE_ATC_PWR_CLAMP_EN);
    assert(apple_atc_phy_set_hpd(&phy, APPLE_DP_HPD_HIGH) == APPLE_ATC_ERR_INVALID_MODE);

    /* Mode 1: USB3_ONLY (4 lanes USB 3.2 Gen 2, CC1 normal) */
    apple_atc_config_t cfg = {
        .mode           = APPLE_ATC_MODE_USB3_ONLY,
        .orientation    = APPLE_ATC_ORIENT_NORMAL,
        .pin_assignment = APPLE_DP_PIN_NONE,
        .link_rate      = APPLE_DP_LINK_RATE_NONE,
        .enable_aux     = false
    };
    assert(apple_atc_phy_configure(&phy, &cfg) == APPLE_ATC_OK);
    assert(phy.powered_on && phy.mode == APPLE_ATC_MODE_USB3_ONLY);
    assert(hw.crossbar == APPLE_ATC_CROSSBAR_PROTO_USB3);
    assert(hw.lane_swap == 0u && hw.dp_aux_ctrl == 0u && hw.dp_link_cfg == 0u);
    assert(hw.delay_usec_total > 0u);

    /* Mode 2: DP_4LANE Pin Assignment C (4-lane HBR3 -> 4K@120Hz native / 6K@60Hz DSC, CC1 normal) */
    cfg.mode           = APPLE_ATC_MODE_DP_4LANE;
    cfg.orientation    = APPLE_ATC_ORIENT_NORMAL;
    cfg.pin_assignment = APPLE_DP_PIN_C;
    cfg.link_rate      = APPLE_DP_LINK_RATE_HBR3;
    cfg.enable_aux     = true;
    assert(apple_atc_phy_configure(&phy, &cfg) == APPLE_ATC_OK);
    assert(phy.mode == APPLE_ATC_MODE_DP_4LANE && phy.pin_assignment == APPLE_DP_PIN_C);
    assert(phy.aux_enabled && phy.dp_caps.lane_count == 4u && phy.dp_caps.max_refresh_hz == 120u);
    assert(hw.crossbar == (APPLE_ATC_CROSSBAR_PROTO_DP | APPLE_ATC_CROSSBAR_DP_BOTH_LANES));
    assert(hw.dp_aux_ctrl == (APPLE_ATC_AUX_EN | APPLE_ATC_AUX_WAKE_EN));
    assert((hw.dp_link_cfg & APPLE_ATC_DP_CFG_ENABLE) != 0u);

    /* HPD assert -> HPD IRQ pulse -> HPD deassert */
    assert(apple_atc_phy_set_hpd(&phy, APPLE_DP_HPD_HIGH) == APPLE_ATC_OK);
    assert(phy.hpd_high && (hw.dp_hpd_ctrl & APPLE_ATC_HPD_HIGH) != 0u);
    assert(apple_atc_phy_set_hpd(&phy, APPLE_DP_HPD_IRQ) == APPLE_ATC_OK);
    assert(phy.hpd_high && phy.hpd_irq_count == 1u && hw.hpd_irq_pulses_seen == 1u);
    assert((hw.dp_hpd_ctrl & APPLE_ATC_HPD_IRQ_PULSE) == 0u); /* Pulse cleanly cleared */

    apple_power_dp_altmode_status_t st;
    assert(apple_atc_phy_get_status(&phy, &st) == APPLE_ATC_OK);
    assert(st.version == APPLE_DP_ALTMODE_STATUS_VERSION && st.connected == 1u);
    assert(st.pin_assignment == (uint8_t)APPLE_DP_PIN_C && st.lane_count == 4u);
    assert(st.link_rate_mbps == 8100u && st.orientation_flipped == 0u && st.hpd_high == 1u);
    assert(st.max_width == 3840u && st.max_height == 2160u && st.max_refresh_hz == 120u);
    assert(st.dsc_max_width == 6016u && st.dsc_max_height == 3384u && st.dsc_max_refresh_hz == 60u);
    assert(st.usb3_concurrent == 0u && st.hpd_irq_count == 1u);

    /* Mode 3: USB3_AND_DP_2LANE Pin Assignment D (2-lane DP 4K@60Hz + USB3, CC2 FLIPPED!) */
    cfg.mode           = APPLE_ATC_MODE_USB3_AND_DP_2LANE;
    cfg.orientation    = APPLE_ATC_ORIENT_FLIPPED;
    cfg.pin_assignment = APPLE_DP_PIN_D;
    cfg.link_rate      = APPLE_DP_LINK_RATE_HBR3;
    cfg.enable_aux     = true;
    assert(apple_atc_phy_configure(&phy, &cfg) == APPLE_ATC_OK);
    assert(phy.mode == APPLE_ATC_MODE_USB3_AND_DP_2LANE && phy.pin_assignment == APPLE_DP_PIN_D);
    assert(phy.orientation == APPLE_ATC_ORIENT_FLIPPED);
    /* Verify CC2 flipped lane swap: lanes 0-1 DP, lanes 2-3 USB3, SBU AUX swapped */
    uint32_t expected_flipped_lanes =
        (APPLE_ATC_LANE_MODE_DP << APPLE_ATC_LANE_MODE_SHIFT(0u)) |
        (APPLE_ATC_LANE_MODE_DP << APPLE_ATC_LANE_MODE_SHIFT(1u)) |
        (APPLE_ATC_LANE_MODE_USB3 << APPLE_ATC_LANE_MODE_SHIFT(2u)) |
        (APPLE_ATC_LANE_MODE_USB3 << APPLE_ATC_LANE_MODE_SHIFT(3u));
    assert(hw.lane_mode == expected_flipped_lanes);
    assert((hw.crossbar & (APPLE_ATC_CROSSBAR_ORIENT_FLIP | APPLE_ATC_CROSSBAR_DP_SINGLE_PINSWAP)) ==
           (APPLE_ATC_CROSSBAR_ORIENT_FLIP | APPLE_ATC_CROSSBAR_DP_SINGLE_PINSWAP));
    assert((hw.dp_aux_ctrl & APPLE_ATC_AUX_SBU_SWAP) != 0u);
    assert((hw.lane_swap & (APPLE_ATC_LANE_SWAP_FLIP | APPLE_ATC_LANE_SWAP_USB3_SWAP | APPLE_ATC_LANE_SWAP_DP_SWAP)) ==
           (APPLE_ATC_LANE_SWAP_FLIP | APPLE_ATC_LANE_SWAP_USB3_SWAP | APPLE_ATC_LANE_SWAP_DP_SWAP));

    assert(apple_atc_phy_get_status(&phy, &st) == APPLE_ATC_OK);
    assert(st.connected == 1u && st.pin_assignment == (uint8_t)APPLE_DP_PIN_D && st.lane_count == 2u);
    assert(st.orientation_flipped == 1u && st.usb3_concurrent == 1u);
    assert(st.max_width == 3840u && st.max_height == 2160u && st.max_refresh_hz == 60u);

    /* HPD deassert */
    assert(apple_atc_phy_set_hpd(&phy, APPLE_DP_HPD_LOW) == APPLE_ATC_OK);
    assert(!phy.hpd_high && (hw.dp_hpd_ctrl & APPLE_ATC_HPD_HIGH) == 0u);

    /* Mode 4: Clean D3 power-down / OFF */
    assert(apple_atc_phy_power_down(&phy) == APPLE_ATC_OK);
    assert(!phy.powered_on && phy.mode == APPLE_ATC_MODE_OFF && !phy.aux_enabled && !phy.hpd_high);
    assert(hw.power_ctrl == APPLE_ATC_PWR_CLAMP_EN && hw.crossbar == APPLE_ATC_CROSSBAR_PROTO_OFF);
    assert(hw.lane_mode == 0u && hw.dp_aux_ctrl == 0u && hw.dp_link_cfg == 0u);

    /* Bounded MMIO poll timeout safety (must never infinite-spin!) */
    hw.stick_pll_unlocked = true;
    assert(apple_atc_phy_configure(&phy, &cfg) == APPLE_ATC_ERR_TIMEOUT);
    hw.stick_pll_unlocked = false;

    hw.stick_pipe_unlocked = true;
    assert(apple_atc_phy_configure(&phy, &cfg) == APPLE_ATC_ERR_TIMEOUT);
    hw.stick_pipe_unlocked = false;

    /* Graceful no-MMIO software-tracking fallback (ZERO MMIO faults when ATC0 unmapped!) */
    apple_atc_phy_t sw_phy;
    assert(apple_atc_phy_init(&sw_phy, APPLE_SOC_T6041, 2u, NULL) == APPLE_ATC_OK);
    assert(sw_phy.initialized && !sw_phy.mmio_available);
    assert(apple_atc_phy_configure(&sw_phy, &cfg) == APPLE_ATC_OK);
    assert(apple_atc_phy_set_hpd(&sw_phy, APPLE_DP_HPD_HIGH) == APPLE_ATC_OK);
    assert(apple_atc_phy_get_status(&sw_phy, &st) == APPLE_ATC_OK);
    assert(st.port_index == 2u && st.connected == 1u && st.hpd_high == 1u && st.max_width == 3840u);
    assert(apple_atc_phy_power_down(&sw_phy) == APPLE_ATC_OK);
    assert(apple_atc_phy_get_status(&sw_phy, &st) == APPLE_ATC_OK && st.connected == 0u);

    printf("[PASS] test_atc_phy_profiles_modes_hpd_and_caps (multi-SoC, OFF/USB3/PinC 4K@120/PinD 4K@60, flip, HPD, timeout & SW fallback)\n");
}

static void test_ucm_pd_atc_phy_integration(void)
{
    mock_pd_hw_t pd_hw;
    memset(&pd_hw, 0, sizeof(pd_hw));
    pd_hw.mode = APPLE_PD_MODE_APP;

    apple_pd_i2c_ops_t pd_ops = {
        .read_reg  = mock_pd_read,
        .write_reg = mock_pd_write,
        .ctx       = &pd_hw,
        .udelay    = NULL
    };

    mock_atc_hw_t atc_hw;
    memset(&atc_hw, 0, sizeof(atc_hw));
    atc_hw.aperture_size = APPLE_ATC_MMIO_DEFAULT_SIZE;

    apple_atc_mmio_ops_t atc_ops = {
        .read32      = mock_atc_read32,
        .write32     = mock_atc_write32,
        .udelay      = mock_atc_udelay,
        .region_size = mock_atc_region_size,
        .ctx         = &atc_hw
    };

    apple_atc_phy_t phy;
    assert(apple_atc_phy_init(&phy, APPLE_SOC_T8112, 0u, &atc_ops) == APPLE_ATC_OK);

    apple_ucm_pd_port_t port;
    assert(apple_ucm_pd_init(&port, 0u, 0x38u, &pd_ops) == APPLE_PD_OK);
    assert(apple_ucm_pd_attach_atc_phy(&port, &phy) == APPLE_PD_OK);
    assert(phy.mode == APPLE_ATC_MODE_OFF);

    /* 1. Plug in USB-C Dock with Pin Assignment D (2-lane DP 4K@60Hz + USB3) on CC2 flipped + HPD HIGH */
    pd_hw.status       = APPLE_PD_STATUS_PLUG_PRESENT | APPLE_PD_STATUS_PLUG_UPSIDE_DOWN |
                         APPLE_PD_STATUS_DATA_ROLE_DFP;
    pd_hw.power_status = APPLE_PD_PWR_CONNECTION;
    pd_hw.data_status  = APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB3 |
                         APPLE_PD_DATA_DP_CONNECTION | APPLE_PD_DATA_DP_HPD_LEVEL |
                         ((uint64_t)APPLE_PD_DP_PIN_D_2LANE << APPLE_PD_DATA_DP_PIN_SHIFT);
    pd_hw.int_event1   = APPLE_PD_INT_PLUG_EVENT | APPLE_PD_INT_DATA_STATUS_UPDATE;

    assert(apple_ucm_pd_handle_irq(&port) == APPLE_PD_OK);
    assert(phy.mode == APPLE_ATC_MODE_USB3_AND_DP_2LANE);
    assert(phy.orientation == APPLE_ATC_ORIENT_FLIPPED);
    assert(phy.pin_assignment == APPLE_DP_PIN_D);
    assert(phy.hpd_high && phy.aux_enabled);

    apple_power_dp_altmode_status_t st;
    assert(apple_ucm_pd_get_dp_altmode_status(&port, &st) == APPLE_PD_OK);
    assert(st.connected == 1u && st.pin_assignment == (uint8_t)APPLE_DP_PIN_D);
    assert(st.lane_count == 2u && st.link_rate_mbps == 8100u);
    assert(st.orientation_flipped == 1u && st.hpd_high == 1u && st.usb3_concurrent == 1u);
    assert(st.max_width == 3840u && st.max_height == 2160u && st.max_refresh_hz == 60u);

    /* 2. DP Alt-Mode VDM DP_CONFIGURE -> switch to Pin Assignment C (4-lane DP 4K@120Hz / 6K@60Hz DSC) */
    uint32_t vdm_cfg_hdr = ((uint32_t)APPLE_PD_SVID_DISPLAYPORT << APPLE_PD_VDM_SVID_SHIFT) |
                           APPLE_PD_VDM_STRUCTURED | APPLE_PD_VDM_CMD_DP_CONFIGURE;
    uint32_t vdm_cfg_pin_c = APPLE_PD_DP_CFG_SELECT_DP_UFP_D |
                             ((uint32_t)APPLE_DP_PIN_C << APPLE_PD_DP_CFG_PIN_SHIFT);
    assert(apple_ucm_pd_handle_dp_vdm(&port, vdm_cfg_hdr, vdm_cfg_pin_c) == APPLE_PD_OK);
    assert(phy.mode == APPLE_ATC_MODE_DP_4LANE && phy.pin_assignment == APPLE_DP_PIN_C);

    /* 3. DP Alt-Mode VDM ATTENTION with IRQ_HPD pulse */
    uint32_t vdm_attn_hdr = ((uint32_t)APPLE_PD_SVID_DISPLAYPORT << APPLE_PD_VDM_SVID_SHIFT) |
                            APPLE_PD_VDM_STRUCTURED | APPLE_PD_VDM_CMD_ATTENTION;
    uint32_t vdm_attn_vdo = APPLE_PD_DP_STATUS_ENABLED | APPLE_PD_DP_STATUS_HPD_STATE |
                            APPLE_PD_DP_STATUS_IRQ_HPD;
    assert(apple_ucm_pd_handle_dp_vdm(&port, vdm_attn_hdr, vdm_attn_vdo) == APPLE_PD_OK);
    assert(apple_ucm_pd_get_dp_altmode_status(&port, &st) == APPLE_PD_OK);
    assert(st.connected == 1u && st.lane_count == 4u && st.max_refresh_hz == 120u);
    assert(st.dsc_max_width == 6016u && st.hpd_high == 1u && st.hpd_irq_count == 1u);

    /* 4. VDM EXIT_MODE -> gracefully reverts to USB3_ONLY with HPD low & AUX off */
    uint32_t vdm_exit_hdr = ((uint32_t)APPLE_PD_SVID_DISPLAYPORT << APPLE_PD_VDM_SVID_SHIFT) |
                            APPLE_PD_VDM_STRUCTURED | APPLE_PD_VDM_CMD_EXIT_MODE;
    assert(apple_ucm_pd_handle_dp_vdm(&port, vdm_exit_hdr, 0u) == APPLE_PD_OK);
    assert(phy.mode == APPLE_ATC_MODE_USB3_ONLY && !phy.hpd_high && !phy.aux_enabled);

    /* 5. Unplug cable -> ATC-PHY automatically powered down & clamped */
    pd_hw.status       = 0ULL;
    pd_hw.power_status = 0u;
    pd_hw.data_status  = 0ULL;
    pd_hw.int_event1   = APPLE_PD_INT_PLUG_EVENT;
    assert(apple_ucm_pd_handle_irq(&port) == APPLE_PD_OK);
    assert(!port.connected && !phy.powered_on && phy.mode == APPLE_ATC_MODE_OFF);
    assert(apple_ucm_pd_get_dp_altmode_status(&port, &st) == APPLE_PD_OK);
    assert(st.connected == 0u && st.lane_count == 0u && st.hpd_high == 0u && st.max_width == 0u);

    printf("[PASS] test_ucm_pd_atc_phy_integration (CD3217 IRQ + DP VDM Pin D/C + HPD IRQ + EXIT_MODE + unplug teardown)\n");
}

static void test_power_safety_hardening(void)
{
    /* 1. DVFS global thermal ceiling MUST still throttle P0 & P1 if E0 cluster times out */
    {
        mock_dvfs_hw_t hw;
        memset(&hw, 0, sizeof(hw));
        apple_dvfs_mmio_ops_t ops = {
            .read64      = mock_dvfs_read64,
            .write64     = mock_dvfs_write64,
            .udelay      = mock_dvfs_udelay,
            .ctx         = &hw,
            .region_size = mock_dvfs_region_size
        };
        apple_dvfs_pep_t pep;
        assert(apple_dvfs_init(&pep, APPLE_SOC_T6041, &ops) == APPLE_DVFS_OK);

        /* Cluster 0 (E0) sticks BUSY; thermal emergency ceiling (20% -> MHz-linear P3=1344 MHz) MUST still clamp P0 & P1! */
        hw.stick_busy[0] = true;
        assert(apple_dvfs_set_global_thermal_ceiling(&pep, 20u) == APPLE_DVFS_ERR_TIMEOUT);
        uint32_t ps1 = 0u, ps2 = 0u;
        assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps1) == APPLE_DVFS_OK && ps1 == 3u);
        assert(apple_dvfs_read_pstate_raw(&pep, 2u, &ps2) == APPLE_DVFS_OK && ps2 == 3u);
    }

    /* 2. SMC deci-Kelvin overflow safety, stale rx_id discard, and thermal fast-abort */
    {
        assert(apple_smc_dc_to_deci_kelvin(-2147483647 - 1) == 0u);
        assert(apple_smc_dc_to_deci_kelvin(-5000) == 0u);
        assert(apple_smc_dc_to_deci_kelvin(1000) == 3732u);
        assert(apple_smc_dc_to_deci_kelvin(2147483647) == 2147486379u);

        mock_smc_hw_t smc_hw;
        memset(&smc_hw, 0, sizeof(smc_hw));
        uint8_t ch0c = 0u;
        mock_smc_set_key(&smc_hw, APPLE_SMC_KEY_CH0C, APPLE_SMC_FOURCC('h','e','x','_'), &ch0c, 1u);

        apple_smc_transport_ops_t ops = {
            .send_msg        = mock_smc_send,
            .recv_msg        = mock_smc_recv,
            .shmem_read      = mock_smc_shmem_read,
            .shmem_write     = mock_smc_shmem_write,
            .on_notification = NULL,
            .ctx             = &smc_hw,
            .udelay          = NULL
        };
        apple_smc_dev_t smc;
        assert(apple_smc_init(&smc, &ops) == APPLE_SMC_OK);

        /* Inject a stale SMC reply with mismatched msg_id (0xE) before reading CH0C */
        uint64_t stale_reply = (0xEULL << 12);
        mock_smc_push_rx(&smc_hw, APPLE_SMC_ENDPOINT, stale_reply);
        uint8_t val = 0xAAu;
        size_t out_len = 0u;
        assert(apple_smc_read_key(&smc, APPLE_SMC_KEY_CH0C, &val, 1u, &out_len) == APPLE_SMC_OK);
        assert(out_len == 1u && val == 0u);

        /* On sensor IO failure / RTKit crash, apple_smc_read_thermals handles errors cleanly */
        smc_hw.inject_sensor_io_fail = true;
        uint32_t sends_before = smc_hw.total_send_count;
        apple_thermal_snapshot_t th;
        assert(apple_smc_read_thermals(&smc, &th) == APPLE_SMC_ERR_IO);
        /* Verify explicit RTKit crash fast-aborts with 0 sends. */
        smc.rtkit_crashed = true;
        sends_before = smc_hw.total_send_count;
        assert(apple_smc_read_thermals(&smc, &th) == APPLE_SMC_ERR_IO);
        assert(smc_hw.total_send_count == sends_before);
    }

    /* 3. ATC-PHY invalid lane/rate/pin validation, cable yank power-down, CC flip HPD drop, Port 0 protection */
    {
        apple_dp_link_caps_t caps;
        /* Invalid lane counts MUST fail even when link_rate is NONE */
        assert(apple_atc_phy_calc_dp_caps(0u, APPLE_DP_LINK_RATE_HBR3, true, &caps) == APPLE_ATC_OK &&
               caps.lane_count == 0u);
        assert(apple_atc_phy_calc_dp_caps(3u, APPLE_DP_LINK_RATE_NONE, true, &caps) == APPLE_ATC_ERR_INVALID_ARG);
        assert(apple_atc_phy_calc_dp_caps(3u, APPLE_DP_LINK_RATE_HBR3, true, &caps) == APPLE_ATC_ERR_INVALID_ARG);
        assert(apple_atc_phy_calc_dp_caps(5u, APPLE_DP_LINK_RATE_NONE, true, &caps) == APPLE_ATC_ERR_INVALID_ARG);
        assert(apple_atc_phy_calc_dp_caps(255u, APPLE_DP_LINK_RATE_HBR3, true, &caps) == APPLE_ATC_ERR_INVALID_ARG);
        assert(apple_atc_phy_calc_dp_caps(0u, (apple_dp_link_rate_t)99, true, &caps) == APPLE_ATC_ERR_INVALID_ARG);

        /* MMIO base -> port index resolution (T8112 & T6041) */
        uint8_t resolved_port = 0xFFu;
        bool is_core = false;
        assert(apple_atc_phy_resolve_port_by_mmio_base(APPLE_SOC_T8112, 0x383000000ULL, &resolved_port, &is_core));
        assert(resolved_port == 0u && is_core);
        assert(apple_atc_phy_resolve_port_by_mmio_base(APPLE_SOC_T8112, 0x382A90000ULL, &resolved_port, &is_core));
        assert(resolved_port == 0u && !is_core);
        assert(apple_atc_phy_resolve_port_by_mmio_base(APPLE_SOC_T8112, 0x503000000ULL, &resolved_port, &is_core));
        assert(resolved_port == 1u && is_core);
        assert(apple_atc_phy_resolve_port_by_mmio_base(APPLE_SOC_T6041, 0x393000000ULL, &resolved_port, &is_core));
        assert(resolved_port == 2u && is_core);
        assert(!apple_atc_phy_resolve_port_by_mmio_base(APPLE_SOC_T8112, 0x235010000ULL, &resolved_port, &is_core));

        mock_atc_hw_t hw;
        memset(&hw, 0, sizeof(hw));
        hw.aperture_size = APPLE_ATC_MMIO_DEFAULT_SIZE;
        apple_atc_mmio_ops_t ops = {
            .read32      = mock_atc_read32,
            .write32     = mock_atc_write32,
            .udelay      = mock_atc_udelay,
            .region_size = mock_atc_region_size,
            .ctx         = &hw
        };

        /* Port 0 Tether Protection: ZERO MMIO reads or writes permitted! */
        apple_atc_phy_t prot_phy;
        assert(apple_atc_phy_init_protected(&prot_phy, APPLE_SOC_T8112, 0u, &ops) == APPLE_ATC_OK);
        assert(prot_phy.mmio_protected && !prot_phy.mmio_available);
        assert(hw.mmio_ops_count == 0u);

        apple_atc_config_t dp_cfg = {
            .mode           = APPLE_ATC_MODE_DP_4LANE,
            .orientation    = APPLE_ATC_ORIENT_NORMAL,
            .pin_assignment = APPLE_DP_PIN_C,
            .link_rate      = APPLE_DP_LINK_RATE_HBR3,
            .enable_aux     = true
        };
        assert(apple_atc_phy_configure(&prot_phy, &dp_cfg) == APPLE_ATC_OK);
        assert(apple_atc_phy_set_hpd(&prot_phy, APPLE_DP_HPD_HIGH) == APPLE_ATC_OK);
        assert(apple_atc_phy_power_down(&prot_phy) == APPLE_ATC_OK);
        assert(hw.mmio_ops_count == 0u); /* Strictly ZERO Port 0 MMIO touches! */

        /* Normal Port 1: reject invalid pins, test mid-session CC flip HPD drop & cable yank cleanup */
        apple_atc_phy_t phy;
        assert(apple_atc_phy_init(&phy, APPLE_SOC_T8112, 1u, &ops) == APPLE_ATC_OK);

        apple_atc_config_t bad_cfg = dp_cfg;
        bad_cfg.mode = APPLE_ATC_MODE_USB3_ONLY;
        bad_cfg.pin_assignment = APPLE_DP_PIN_C; /* Invalid pin in USB3_ONLY */
        assert(apple_atc_phy_configure(&phy, &bad_cfg) == APPLE_ATC_ERR_INVALID_ARG);

        bad_cfg = dp_cfg;
        bad_cfg.pin_assignment = (apple_dp_pin_assignment_t)0xFFu;
        assert(apple_atc_phy_configure(&phy, &bad_cfg) == APPLE_ATC_ERR_INVALID_ARG);

        /* Enter DP 4-lane with HPD HIGH, then flip CC1->CC2 mid-session: HPD MUST drop! */
        assert(apple_atc_phy_configure(&phy, &dp_cfg) == APPLE_ATC_OK);
        assert(apple_atc_phy_set_hpd(&phy, APPLE_DP_HPD_HIGH) == APPLE_ATC_OK);
        assert(phy.hpd_high);

        dp_cfg.orientation = APPLE_ATC_ORIENT_FLIPPED;
        assert(apple_atc_phy_configure(&phy, &dp_cfg) == APPLE_ATC_OK);
        assert(!phy.hpd_high && (hw.dp_hpd_ctrl & APPLE_ATC_HPD_HIGH) == 0u);

        /* Cable yank during pipe lock -> MUST power down & clamp cleanly */
        hw.stick_pipe_unlocked = true;
        dp_cfg.mode = APPLE_ATC_MODE_USB3_AND_DP_2LANE;
        dp_cfg.pin_assignment = APPLE_DP_PIN_D;
        assert(apple_atc_phy_configure(&phy, &dp_cfg) == APPLE_ATC_ERR_TIMEOUT);
        assert(!phy.powered_on && phy.mode == APPLE_ATC_MODE_OFF);
        assert(hw.power_ctrl == APPLE_ATC_PWR_CLAMP_EN && hw.dp_link_cfg == 0u);
        hw.stick_pipe_unlocked = false;

        /* UCM-PD reserved sel==3 & invalid pin VDM MUST NOT corrupt dp_config_vdo */
        apple_ucm_pd_port_t port;
        assert(apple_ucm_pd_init_disconnected(&port, 1u, 0x38u) == APPLE_PD_OK);
        assert(port.initialized && port.stub_mode);
        port.connected = true;
        uint32_t vdm_hdr = ((uint32_t)APPLE_PD_SVID_DISPLAYPORT << APPLE_PD_VDM_SVID_SHIFT) |
                           APPLE_PD_VDM_STRUCTURED | APPLE_PD_VDM_CMD_DP_CONFIGURE;
        uint32_t good_vdo = APPLE_PD_DP_CFG_SELECT_DP_UFP_D |
                            ((uint32_t)APPLE_DP_PIN_C << APPLE_PD_DP_CFG_PIN_SHIFT);
        assert(apple_ucm_pd_handle_dp_vdm(&port, vdm_hdr, good_vdo) == APPLE_PD_OK);
        assert(port.dp_config_vdo == good_vdo);
        uint32_t reserved_sel_vdo = 3u | ((uint32_t)APPLE_DP_PIN_C << APPLE_PD_DP_CFG_PIN_SHIFT);
        assert(apple_ucm_pd_handle_dp_vdm(&port, vdm_hdr, reserved_sel_vdo) == APPLE_PD_ERR_INVALID_ARG);
        assert(port.dp_config_vdo == good_vdo);
        uint32_t bad_pin_vdo = APPLE_PD_DP_CFG_SELECT_DP_UFP_D | (0xAAu << APPLE_PD_DP_CFG_PIN_SHIFT);
        assert(apple_ucm_pd_handle_dp_vdm(&port, vdm_hdr, bad_pin_vdo) == APPLE_PD_ERR_INVALID_ARG);
        assert(port.dp_config_vdo == good_vdo);
    }

    printf("[PASS] test_power_safety_hardening (DVFS multi-cluster fail-safe, SMC stale-ID, ATC Port0 protect, yank/flip/VDM)\n");
}

/* ==========================================================================
 * 7. Direct Apple PASemi I2C MMIO Fallback -> 3 Real TI CD3217 Controllers
 * ========================================================================== */

typedef struct {
    uint8_t  addr;
    bool     present;
    uint8_t  regs[256][64];
    uint8_t  reg_lens[256];
} mock_cd3217_chip_t;

typedef struct {
    mock_cd3217_chip_t chips[3];
    uint32_t           ctl;
    uint32_t           smsta;
    uint8_t            rx_fifo[128];
    uint32_t           rx_head;
    uint32_t           rx_tail;
    uint32_t           rx_count;
    /* Current I2C transaction parser state */
    bool               in_tx;
    bool               expect_addr;
    uint8_t            cur_addr;
    bool               cur_is_read;
    bool               cur_nack;
    uint8_t            tx_buf[80];
    uint32_t           tx_len;
    uint32_t           tx_ops;
    uint32_t           ujm_write_count;
    bool               force_hang;
    bool               force_mto;
} mock_pasemi_i2c_t;

static mock_cd3217_chip_t *mock_pasemi_find_chip(mock_pasemi_i2c_t *bus, uint8_t addr)
{
    for (size_t i = 0u; i < 3u; i++) {
        if (bus->chips[i].present && bus->chips[i].addr == addr) {
            return &bus->chips[i];
        }
    }
    return NULL;
}

static uint32_t mock_pasemi_read32(void *ctx, uint32_t off)
{
    mock_pasemi_i2c_t *bus = (mock_pasemi_i2c_t *)ctx;
    if (off == APPLE_PASEMI_I2C_CTL) {
        return bus->ctl;
    }
    if (off == APPLE_PASEMI_I2C_SMSTA) {
        return bus->smsta;
    }
    if (off == APPLE_PASEMI_I2C_MRXFIFO) {
        if (bus->rx_count == 0u) {
            return APPLE_PASEMI_I2C_RX_EMPTY;
        }
        uint8_t b = bus->rx_fifo[bus->rx_head];
        bus->rx_head = (bus->rx_head + 1u) % 128u;
        bus->rx_count--;
        return (uint32_t)b;
    }
    return 0u;
}

static void mock_pasemi_write32(void *ctx, uint32_t off, uint32_t val)
{
    mock_pasemi_i2c_t *bus = (mock_pasemi_i2c_t *)ctx;
    if (off == APPLE_PASEMI_I2C_CTL) {
        if ((val & APPLE_PASEMI_I2C_CTL_UJM) != 0u) {
            bus->ujm_write_count++;
        }
        if ((val & APPLE_PASEMI_I2C_CTL_MRR) != 0u) {
            bus->rx_head = bus->rx_tail = bus->rx_count = 0u;
        }
        if ((val & APPLE_PASEMI_I2C_CTL_MTR) != 0u) {
            bus->tx_len = 0u;
            bus->in_tx = false;
            bus->cur_nack = false;
        }
        bus->ctl = val & ~(APPLE_PASEMI_I2C_CTL_MTR | APPLE_PASEMI_I2C_CTL_MRR);
        return;
    }
    if (off == APPLE_PASEMI_I2C_SMSTA) {
        bus->smsta &= ~val;
        return;
    }
    if (off == APPLE_PASEMI_I2C_MTXFIFO) {
        bus->tx_ops++;
        if (bus->force_mto) {
            bus->smsta |= APPLE_PASEMI_I2C_STA_MTO;
            return;
        }
        if (bus->force_hang) {
            return;
        }
        if ((val & APPLE_PASEMI_I2C_TX_START) != 0u) {
            bus->cur_addr    = (uint8_t)((val >> 1) & 0x7Fu);
            bus->cur_is_read = ((val & 1u) != 0u);
            bus->in_tx       = true;
            mock_cd3217_chip_t *chip = mock_pasemi_find_chip(bus, bus->cur_addr);
            if (chip == NULL) {
                bus->cur_nack = true;
                bus->smsta |= APPLE_PASEMI_I2C_STA_MTN;
            } else {
                bus->cur_nack = false;
            }
            if (!bus->cur_is_read) {
                bus->tx_len = 0u;
            }
            return;
        }
        if ((val & APPLE_PASEMI_I2C_TX_READ) != 0u) {
            uint32_t n = val & 0xFFu;
            mock_cd3217_chip_t *chip = mock_pasemi_find_chip(bus, bus->cur_addr);
            if (chip != NULL && !bus->cur_nack && bus->tx_len >= 1u) {
                uint8_t reg = bus->tx_buf[0];
                uint8_t rlen = chip->reg_lens[reg];
                for (uint32_t i = 0u; i < n; i++) {
                    uint8_t b = (i == 0u) ? rlen
                                          : ((i - 1u < 64u) ? chip->regs[reg][i - 1u] : 0u);
                    bus->rx_fifo[bus->rx_tail] = b;
                    bus->rx_tail = (bus->rx_tail + 1u) % 128u;
                    bus->rx_count++;
                }
            }
            if ((val & APPLE_PASEMI_I2C_TX_STOP) != 0u) {
                bus->smsta |= APPLE_PASEMI_I2C_STA_XEN;
                bus->in_tx = false;
            }
            return;
        }
        if (bus->in_tx && !bus->cur_is_read) {
            if (bus->tx_len < sizeof(bus->tx_buf)) {
                bus->tx_buf[bus->tx_len++] = (uint8_t)(val & 0xFFu);
            }
            if ((val & APPLE_PASEMI_I2C_TX_STOP) != 0u) {
                mock_cd3217_chip_t *chip = mock_pasemi_find_chip(bus, bus->cur_addr);
                if (chip != NULL && !bus->cur_nack && bus->tx_len >= 2u) {
                    uint8_t reg = bus->tx_buf[0];
                    uint8_t wlen = bus->tx_buf[1];
                    if (wlen <= 64u && (uint32_t)wlen + 2u <= bus->tx_len) {
                        chip->reg_lens[reg] = wlen;
                        memcpy(chip->regs[reg], &bus->tx_buf[2], wlen);
                    }
                }
                bus->smsta |= APPLE_PASEMI_I2C_STA_XEN;
                bus->in_tx = false;
            }
        }
    }
}

static void mock_pasemi_udelay(void *ctx, uint32_t usec)
{
    (void)ctx;
    (void)usec;
}

static int mock_pasemi_pd_read(void *ctx, uint8_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
    return apple_pasemi_i2c_cd3217_read_reg((const apple_pasemi_i2c_mmio_ops_t *)ctx, addr, reg, buf, len);
}

static int mock_pasemi_pd_write(void *ctx, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t len)
{
    return apple_pasemi_i2c_cd3217_write_reg((const apple_pasemi_i2c_mmio_ops_t *)ctx, addr, reg, buf, len);
}

static void test_ucm_pasemi_i2c_mmio_fallback(void)
{
    mock_pasemi_i2c_t bus;
    memset(&bus, 0, sizeof(bus));

    static const uint8_t addrs[3] = {
        APPLE_CD3217_ADDR_PORT0, /* 0x38 */
        APPLE_CD3217_ADDR_PORT1, /* 0x3F */
        APPLE_CD3217_ADDR_PORT2  /* 0x3A */
    };
    for (size_t i = 0u; i < 3u; i++) {
        bus.chips[i].addr = addrs[i];
        bus.chips[i].present = true;
        /* MODE = "APP " */
        bus.chips[i].reg_lens[APPLE_PD_REG_MODE] = 4u;
        bus.chips[i].regs[APPLE_PD_REG_MODE][0] = 'A';
        bus.chips[i].regs[APPLE_PD_REG_MODE][1] = 'P';
        bus.chips[i].regs[APPLE_PD_REG_MODE][2] = 'P';
        bus.chips[i].regs[APPLE_PD_REG_MODE][3] = ' ';
        /* STATUS: plugged in on Port 1 (0x3F), disconnected on 0x38 & 0x3A */
        bus.chips[i].reg_lens[APPLE_PD_REG_STATUS] = 8u;
        if (i == 1u) {
            bus.chips[i].regs[APPLE_PD_REG_STATUS][0] =
                (uint8_t)(APPLE_PD_STATUS_PLUG_PRESENT | APPLE_PD_STATUS_DATA_ROLE_DFP);
        }
        bus.chips[i].reg_lens[APPLE_PD_REG_POWER_STATUS] = 2u;
        bus.chips[i].reg_lens[APPLE_PD_REG_DATA_STATUS] = 5u;
        bus.chips[i].reg_lens[APPLE_PD_REG_ACTIVE_CONTRACT_PDO] = 4u;
        bus.chips[i].reg_lens[APPLE_PD_REG_ACTIVE_CONTRACT_RDO] = 4u;
    }

    apple_pasemi_i2c_mmio_ops_t mmio_ops = {
        .read32  = mock_pasemi_read32,
        .write32 = mock_pasemi_write32,
        .udelay  = mock_pasemi_udelay,
        .ctx     = &bus
    };
    apple_pd_i2c_ops_t pd_ops = {
        .read_reg  = mock_pasemi_pd_read,
        .write_reg = mock_pasemi_pd_write,
        .ctx       = &mmio_ops,
        .udelay    = mock_pasemi_udelay
    };

    /* Initialize all 3 real TI CD3217 controllers over direct PASemi I2C MMIO (non-stub!) */
    apple_ucm_pd_port_t ports[3];
    for (uint8_t i = 0u; i < 3u; i++) {
        assert(apple_ucm_pd_init(&ports[i], i, addrs[i], &pd_ops) == APPLE_PD_OK);
        assert(ports[i].initialized && !ports[i].stub_mode);
        assert(ports[i].mode_fourcc == APPLE_PD_MODE_APP);
        assert(bus.chips[i].reg_lens[APPLE_PD_REG_INT_MASK1] == 8u);
    }
    assert(!ports[0].connected);
    assert(ports[1].connected && ports[1].data_role == APPLE_PD_DATA_DFP_HOST);
    assert(!ports[2].connected);

    /* Non-existent I2C slave address MUST fail cleanly via SMSTA_MTN NACK */
    uint8_t dummy[4] = { 0 };
    assert(apple_pasemi_i2c_cd3217_read_reg(&mmio_ops, 0x77u, APPLE_PD_REG_MODE, dummy, 4u) == -1);
    assert(apple_pasemi_i2c_cd3217_write_reg(&mmio_ops, 0x77u, APPLE_PD_REG_CMD1, dummy, 4u) == -1);

    /* Short SMBus length byte rejected cleanly */
    bus.chips[0].reg_lens[APPLE_PD_REG_STATUS] = 2u;
    assert(apple_pasemi_i2c_cd3217_read_reg(&mmio_ops, 0x38u, APPLE_PD_REG_STATUS, dummy, 4u) == -1);

    /* Invalid arguments rejected cleanly */
    assert(apple_pasemi_i2c_cd3217_read_reg(NULL, 0x38u, 0x03u, dummy, 4u) == -1);
    assert(apple_pasemi_i2c_cd3217_read_reg(&mmio_ops, 0x38u, 0x03u, dummy, 0u) == -1);
    assert(apple_pasemi_i2c_cd3217_write_reg(&mmio_ops, 0x38u, 0x08u, dummy, 65u) == -1);

    printf("[PASS] test_ucm_pasemi_i2c_mmio_fallback (PASemi MMIO i2c0 -> 0x38/0x3F/0x3A CD3217s, NACK, SMBus framing)\n");
}

/* ==========================================================================
 * 8. Real M2 Air (T8112 / J413) SMC Non-Zero SRAM Offset, M2 Battery/Thermal
 *    Keys, and Real CD3217 4B STATUS / 9B INT_MASK1 / DBMa Tether Tests
 * ========================================================================== */

typedef struct {
    mock_smc_hw_t base;
    uint8_t       sram_window[0x4000];
    uint64_t      sram_base_pa;
    uint32_t      real_shmem_off;
    bool          strict_key_size;
    bool          zero_sram_reads;
} mock_m2_smc_hw_t;

static int mock_m2_smc_send(void *ctx, uint8_t ep, uint64_t msg)
{
    mock_m2_smc_hw_t *m2 = (mock_m2_smc_hw_t *)ctx;
    mock_smc_hw_t *hw = &m2->base;
    assert(ep == APPLE_SMC_ENDPOINT);

    uint8_t cmd = (uint8_t)(msg & 0xFFu);
    uint8_t id  = (uint8_t)((msg >> 12) & 0xFu);
    uint8_t sz  = (uint8_t)((msg >> 16) & 0xFFu);
    uint32_t key = (uint32_t)(msg >> 32);

    if (cmd == APPLE_SMC_CMD_INITIALIZE) {
        hw->init_cmd_count++;
        mock_smc_push_rx(hw, ep, m2->sram_base_pa + m2->real_shmem_off);
        return 0;
    }

    mock_smc_entry_t *e = mock_smc_find(hw, key);
    if (cmd == APPLE_SMC_CMD_GET_KEY_INFO) {
        hw->get_key_info_count++;
        if (e == NULL) {
            mock_smc_push_rx(hw, ep, 0x84ULL | ((uint64_t)id << 12));
            return 0;
        }
        uint8_t *slot = &m2->sram_window[m2->real_shmem_off];
        slot[0] = e->size;
        slot[1] = (uint8_t)((e->type_fourcc >> 24) & 0xFFu);
        slot[2] = (uint8_t)((e->type_fourcc >> 16) & 0xFFu);
        slot[3] = (uint8_t)((e->type_fourcc >> 8) & 0xFFu);
        slot[4] = (uint8_t)(e->type_fourcc & 0xFFu);
        slot[5] = 0xC0u;
        mock_smc_push_rx(hw, ep, ((uint64_t)id << 12) | ((uint64_t)6u << 16));
        return 0;
    }

    if (cmd == APPLE_SMC_CMD_READ_KEY) {
        if (e == NULL) {
            mock_smc_push_rx(hw, ep, 0x84ULL | ((uint64_t)id << 12));
            return 0;
        }
        if (m2->strict_key_size && sz != e->size) {
            /* Real Apple SMC returns 0x87 (kSMCKeySizeMismatch) when SIZE != key.size */
            mock_smc_push_rx(hw, ep, 0x87ULL | ((uint64_t)id << 12));
            return 0;
        }
        uint64_t reply = ((uint64_t)id << 12) | ((uint64_t)e->size << 16);
        if (e->size <= 4u) {
            uint32_t v = 0u;
            for (uint8_t i = 0u; i < e->size; i++) {
                v |= ((uint32_t)e->data[i] << (i * 8u));
            }
            reply |= ((uint64_t)v << 32);
        } else {
            memcpy(&m2->sram_window[m2->real_shmem_off], e->data, e->size);
        }
        mock_smc_push_rx(hw, ep, reply);
        return 0;
    }

    return -1;
}

static int mock_m2_smc_recv(void *ctx, uint8_t *out_ep, uint64_t *out_msg)
{
    mock_m2_smc_hw_t *m2 = (mock_m2_smc_hw_t *)ctx;
    return mock_smc_recv(&m2->base, out_ep, out_msg);
}

static int mock_m2_smc_shmem_read(void *ctx, uint64_t addr, void *dst, size_t len)
{
    mock_m2_smc_hw_t *m2 = (mock_m2_smc_hw_t *)ctx;
    if (m2->zero_sram_reads) {
        memset(dst, 0, len);
        return 0;
    }
    if (addr < m2->sram_base_pa) {
        return -1;
    }
    uint64_t off = addr - m2->sram_base_pa;
    if (off + len > sizeof(m2->sram_window)) {
        return -1;
    }
    memcpy(dst, &m2->sram_window[off], len);
    return 0;
}

static int mock_m2_smc_shmem_write(void *ctx, uint64_t addr, const void *src, size_t len)
{
    mock_m2_smc_hw_t *m2 = (mock_m2_smc_hw_t *)ctx;
    if (addr < m2->sram_base_pa) {
        return -1;
    }
    uint64_t off = addr - m2->sram_base_pa;
    if (off + len > sizeof(m2->sram_window)) {
        return -1;
    }
    memcpy(&m2->sram_window[off], src, len);
    return 0;
}

static void test_smc_m2_sram_offset_battery_and_thermals(void)
{
    /* Verify RTKit system endpoints match m1n1/src/rtkit.c */
    assert(APPLE_RTKIT_EP_SYSLOG == 0x02u);
    assert(APPLE_RTKIT_EP_DEBUG == 0x03u);
    assert(APPLE_RTKIT_EP_IOREPORT == 0x04u);

    mock_m2_smc_hw_t m2;
    memset(&m2, 0, sizeof(m2));
    m2.sram_base_pa    = APPLE_SMC_T8112_SRAM_BASE;
    m2.real_shmem_off  = 0x3F00u; /* Sub-page non-zero SRAM offset! */
    m2.strict_key_size = true;

    /* Plant a decoy [0x04, 'u', 'i', '3', '2'] earlier in SRAM to test 2-key confirmation */
    m2.sram_window[0x0100u] = 4u;
    m2.sram_window[0x0101u] = 'u';
    m2.sram_window[0x0102u] = 'i';
    m2.sram_window[0x0103u] = '3';
    m2.sram_window[0x0104u] = '2';
    m2.sram_window[0x0105u] = 0xC0u;

    /* Populate realistic M2 MacBook Air (J413 / T8112) SMC keys */
    mock_smc_set_u32(&m2.base, APPLE_SMC_KEY_NKEY, 612u);
    mock_smc_set_u8(&m2.base, APPLE_SMC_KEY_MSLD, 0u);
    mock_smc_set_u32(&m2.base, APPLE_SMC_KEY_B0AV, 11950u); /* 4-byte ui32 to test 0x87 retry! */
    mock_smc_set_s16(&m2.base, APPLE_SMC_KEY_B0AC, 2100);
    /* B0RM stored big-endian (TI gas-gauge swab16 of 3800 mAh = 0x0ED8 -> 0xD80E) */
    mock_smc_set_u16(&m2.base, APPLE_SMC_KEY_B0RM, 0xD80Eu);
    mock_smc_set_u16(&m2.base, APPLE_SMC_KEY_B0FC, 4750u);
    mock_smc_set_u16(&m2.base, APPLE_SMC_KEY_BRSC, 80u);
    mock_smc_set_u16(&m2.base, APPLE_SMC_KEY_B0St, 0x00E0u); /* Lowercase 't' Apple Silicon key */
    mock_smc_set_u8(&m2.base, APPLE_SMC_KEY_AC_W, 1u);       /* AC-W=1 while AC-N is absent! */

    /* Real M2 Air lowercase thermal sensor keys (Tp1h, Tp0f, Tg0j, TB1T) */
    mock_smc_set_flt_f(&m2.base, APPLE_SMC_KEY_TP1h, 41.5f);
    mock_smc_set_flt_f(&m2.base, APPLE_SMC_KEY_TP0f, 46.2f);
    mock_smc_set_flt_f(&m2.base, APPLE_SMC_KEY_TG0j, 39.8f);
    mock_smc_set_flt_f(&m2.base, APPLE_SMC_KEY_TB1T, 29.5f);

    apple_smc_transport_ops_t ops = {
        .send_msg        = mock_m2_smc_send,
        .recv_msg        = mock_m2_smc_recv,
        .shmem_read      = mock_m2_smc_shmem_read,
        .shmem_write     = mock_m2_smc_shmem_write,
        .on_notification = NULL,
        .ctx             = &m2,
        .udelay          = NULL
    };

    apple_smc_dev_t smc;
    assert(apple_smc_attach_running(&smc, &ops, APPLE_SMC_T8112_SRAM_BASE) == APPLE_SMC_OK);
    assert(m2.base.init_cmd_count == 0u);
    assert(apple_smc_resolve_shmem_in_window(&smc, APPLE_SMC_T8112_SRAM_BASE, 0x4000u) == APPLE_SMC_OK);
    assert(smc.shmem_addr == APPLE_SMC_T8112_SRAM_BASE + 0x3F00ULL);
    assert(m2.base.init_cmd_count == 0u); /* Located real shmem without sending CMD_INITIALIZE! */

    /* Verify M2 battery telemetry: 4B B0AV retry, swab16 B0RM, B0St, AC-W */
    apple_battery_status_t batt;
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.voltage_mv == 11950u);
    assert(batt.current_ma == 2100);
    assert(batt.remaining_mah == 3800u);
    assert(batt.full_charge_mah == 4750u);
    assert(batt.soc_pct == 80u);
    assert(batt.battery_status_raw == 0x00E0u);
    assert(batt.ac_online && batt.ac_adapter_count == 1u);
    assert(batt.power_state == (APPLE_BATT_POWER_ON_LINE | APPLE_BATT_CHARGING));

    /* Verify M2 Air lowercase thermal sensors */
    apple_thermal_snapshot_t th;
    assert(apple_smc_read_thermals(&smc, &th) == APPLE_SMC_OK);
    assert(th.cpu_valid && th.cpu_deci_c == 462);
    assert(th.gpu_valid && th.gpu_deci_c == 398);
    assert(th.battery_valid && th.battery_deci_c == 295);
    assert(th.peak_deci_c == 462);

    /* Verify belt-and-suspenders inline flt thermal fallback if SRAM ever reads zeros */
    m2.zero_sram_reads = true;
    apple_thermal_snapshot_t th_fallback;
    assert(apple_smc_read_thermals(&smc, &th_fallback) == APPLE_SMC_OK);
    assert(th_fallback.cpu_valid && th_fallback.cpu_deci_c == 462);
    assert(th_fallback.gpu_valid && th_fallback.gpu_deci_c == 398);

    printf("[PASS] test_smc_m2_sram_offset_battery_and_thermals (M2 0x3F00 SRAM resolve, decoy reject, swab16 B0RM, AC-W, Tp0f/Tg0j/TB1T)\n");
}

static void test_ucm_m2_cd3217_real_frame_sizes_and_dbma(void)
{
    mock_pasemi_i2c_t bus;
    memset(&bus, 0, sizeof(bus));

    /* Port 0 (0x38): m1n1 "DBMa" debug tether — 4B STATUS, 4B DATA_STATUS, must NOT touch INT_MASK1 */
    bus.chips[0].addr = APPLE_CD3217_ADDR_PORT0;
    bus.chips[0].present = true;
    bus.chips[0].reg_lens[APPLE_PD_REG_MODE] = 4u;
    memcpy(bus.chips[0].regs[APPLE_PD_REG_MODE], "DBMa", 4u);
    bus.chips[0].reg_lens[APPLE_PD_REG_STATUS] = 4u;
    bus.chips[0].regs[APPLE_PD_REG_STATUS][0] = (uint8_t)APPLE_PD_STATUS_PLUG_PRESENT;
    bus.chips[0].reg_lens[APPLE_PD_REG_POWER_STATUS] = 2u;
    bus.chips[0].reg_lens[APPLE_PD_REG_DATA_STATUS] = 4u;
    bus.chips[0].regs[APPLE_PD_REG_DATA_STATUS][0] = (uint8_t)(APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB2);
    bus.chips[0].reg_lens[APPLE_PD_REG_INT_MASK1] = 0u; /* Must stay untouched (0)! */

    /* Port 1 (0x3F): live "APP " USB-C DP 4-lane Pin C monitor — real CD3217 4B STATUS & 4B DATA_STATUS */
    bus.chips[1].addr = APPLE_CD3217_ADDR_PORT1;
    bus.chips[1].present = true;
    bus.chips[1].reg_lens[APPLE_PD_REG_MODE] = 4u;
    memcpy(bus.chips[1].regs[APPLE_PD_REG_MODE], "APP ", 4u);
    bus.chips[1].reg_lens[APPLE_PD_REG_STATUS] = 4u;
    bus.chips[1].regs[APPLE_PD_REG_STATUS][0] =
        (uint8_t)(APPLE_PD_STATUS_PLUG_PRESENT | APPLE_PD_STATUS_DATA_ROLE_DFP);
    bus.chips[1].reg_lens[APPLE_PD_REG_POWER_STATUS] = 2u;
    bus.chips[1].reg_lens[APPLE_PD_REG_DATA_STATUS] = 4u;
    uint32_t dp4_data = (uint32_t)(APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_DP_CONNECTION |
                                   APPLE_PD_DATA_DP_HPD_LEVEL |
                                   ((uint64_t)APPLE_PD_DP_PIN_C_4LANE << APPLE_PD_DATA_DP_PIN_SHIFT));
    memcpy(bus.chips[1].regs[APPLE_PD_REG_DATA_STATUS], &dp4_data, 4u);
    bus.chips[1].reg_lens[APPLE_PD_REG_ACTIVE_CONTRACT_PDO] = 4u;
    bus.chips[1].reg_lens[APPLE_PD_REG_ACTIVE_CONTRACT_RDO] = 4u;

    apple_pasemi_i2c_mmio_ops_t mmio_ops = {
        .read32  = mock_pasemi_read32,
        .write32 = mock_pasemi_write32,
        .udelay  = mock_pasemi_udelay,
        .ctx     = &bus
    };
    apple_pd_i2c_ops_t pd_ops = {
        .read_reg  = mock_pasemi_pd_read,
        .write_reg = mock_pasemi_pd_write,
        .ctx       = &mmio_ops,
        .udelay    = mock_pasemi_udelay
    };

    apple_ucm_pd_port_t p0, p1;
    assert(apple_ucm_pd_init(&p0, 0u, APPLE_CD3217_ADDR_PORT0, &pd_ops) == APPLE_PD_OK);
    assert(p0.initialized && !p0.stub_mode && p0.connected && p0.mode_fourcc == APPLE_PD_MODE_DBMA);
    assert(bus.chips[0].reg_lens[APPLE_PD_REG_INT_MASK1] == 0u); /* DBMa tether IRQs preserved! */

    /* Verify PASemi CTL was auto-configured (ENABLE | CLK_400K, NO UJM!) from reset 0 */
    assert((bus.ctl & APPLE_PASEMI_I2C_CTL_ENABLE) != 0u);
    assert((bus.ctl & APPLE_PASEMI_I2C_CTL_UJM) == 0u);
    assert(bus.ujm_write_count == 0u);
    assert((bus.ctl & 0xFFu) == APPLE_PASEMI_I2C_CTL_CLK_400K);

    assert(apple_ucm_pd_init(&p1, 1u, APPLE_CD3217_ADDR_PORT1, &pd_ops) == APPLE_PD_OK);
    assert(p1.initialized && !p1.stub_mode && p1.connected);
    assert(p1.mux_mode == APPLE_MUX_DP_4LANE && p1.dp_hpd_high);

    apple_power_dp_altmode_status_t dp_st;
    assert(apple_ucm_pd_get_dp_altmode_status(&p1, &dp_st) == APPLE_PD_OK);
    assert(dp_st.connected == 1u && dp_st.lane_count == 4u && dp_st.hpd_high == 1u);

    /* Unplug monitor and verify apple_ucm_pd_poll updates state without GPIO IRQ */
    bus.chips[1].regs[APPLE_PD_REG_STATUS][0] = 0u;
    memset(bus.chips[1].regs[APPLE_PD_REG_DATA_STATUS], 0, 4u);
    assert(apple_ucm_pd_poll(&p1) == APPLE_PD_OK);
    assert(!p1.connected && p1.mux_mode == APPLE_MUX_DISCONNECTED);

    printf("[PASS] test_ucm_m2_cd3217_real_frame_sizes_and_dbma (4B STATUS/DATA_STATUS, DBMa tether safe, PASemi CTL init, live poll)\n");
}

static int mock_m2_smc_send_reqsize_shmem(void *ctx, uint8_t ep, uint64_t msg)
{
    mock_m2_smc_hw_t *m2 = (mock_m2_smc_hw_t *)ctx;
    mock_smc_hw_t *hw = &m2->base;
    uint8_t cmd = (uint8_t)(msg & 0xFFu);
    uint8_t id  = (uint8_t)((msg >> 12) & 0x0Fu);
    uint8_t sz  = (uint8_t)((msg >> 16) & 0xFFu);
    uint32_t key = (uint32_t)(msg >> 32);

    if (ep == APPLE_SMC_ENDPOINT && cmd == APPLE_SMC_CMD_READ_KEY && sz > 4u) {
        mock_smc_entry_t *e = mock_smc_find(hw, key);
        if (e == NULL) {
            mock_smc_push_rx(hw, ep, 0x84ULL | ((uint64_t)id << 12));
            return 0;
        }
        /* Real Apple SMC RTKit puts data in SRAM whenever requested SIZE > 4,
         * even if actual key length <= 4 (m1n1 fw/smc.py & trace_smc.py). */
        memcpy(&m2->sram_window[m2->real_shmem_off], e->data, e->size);
        uint64_t reply = ((uint64_t)id << 12) | ((uint64_t)e->size << 16);
        mock_smc_push_rx(hw, ep, reply);
        return 0;
    }
    return mock_m2_smc_send(ctx, ep, msg);
}

static void test_smc_t8112_real_shmem_and_protocol(void)
{
    /* Live wave17 T8112 MacBook Air M2 SMC shmem PA is 0x23FE6E000 (+0x2000 inside 16 KiB 0x23FE6C000) */
    assert(APPLE_SMC_T8112_SHMEM_PA == 0x23FE6E000ULL);

    mock_m2_smc_hw_t m2;
    memset(&m2, 0, sizeof(m2));
    m2.sram_base_pa    = APPLE_SMC_T8112_SHMEM_PA & ~0x3FFFULL; /* 0x23FE6C000 */
    m2.real_shmem_off  = (size_t)(APPLE_SMC_T8112_SHMEM_PA & 0x3FFFULL); /* 0x2000 */
    m2.strict_key_size = false;

    mock_smc_set_u32(&m2.base, APPLE_SMC_KEY_NKEY, 612u);
    mock_smc_set_u8(&m2.base, APPLE_SMC_KEY_MSLD, 0u);
    mock_smc_set_u16(&m2.base, APPLE_SMC_KEY_B0AV, 12100u);

    apple_smc_transport_ops_t ops = {
        .send_msg        = mock_m2_smc_send_reqsize_shmem,
        .recv_msg        = mock_m2_smc_recv,
        .shmem_read      = mock_m2_smc_shmem_read,
        .shmem_write     = mock_m2_smc_shmem_write,
        .on_notification = NULL,
        .ctx             = &m2,
        .udelay          = NULL
    };

    apple_smc_dev_t smc;
    assert(apple_smc_attach_running(&smc, &ops, APPLE_SMC_T8112_SHMEM_PA) == APPLE_SMC_OK);
    assert(m2.base.init_cmd_count == 0u);
    /* Warm-attach starts next_msg_id at 1 (post-#KEY probe -> 2), never reusing m1n1's ID=0 */
    assert(smc.next_msg_id == 2u);
    assert(apple_smc_resolve_shmem_in_window(&smc, m2.sram_base_pa, 0x4000u) == APPLE_SMC_OK);
    assert(smc.shmem_addr == APPLE_SMC_T8112_SHMEM_PA);

    /* Verify requested size > 4 reads from SRAM even when actual_size <= 4 */
    uint8_t big_buf[8] = { 0u };
    size_t got = 0u;
    assert(apple_smc_read_key(&smc, APPLE_SMC_KEY_B0AV, big_buf, sizeof(big_buf), &got) == APPLE_SMC_OK);
    assert(got == 2u);
    assert(((uint16_t)big_buf[0] | ((uint16_t)big_buf[1] << 8)) == 12100u);

    printf("[PASS] test_smc_t8112_real_shmem_and_protocol (0x23FE6E000 16KiB window, msgid=1 warm-attach, req-size >4B shmem)\n");
}

static void test_dvfs_utilization_governor_pephandle_and_80k_mmio(void)
{
    mock_dvfs_hw_t hw;
    memset(&hw, 0, sizeof(hw));

    apple_dvfs_mmio_ops_t ops = {
        .read64      = mock_dvfs_read64,
        .write64     = mock_dvfs_write64,
        .udelay      = mock_dvfs_udelay,
        .ctx         = &hw,
        .region_size = mock_dvfs_region_size
    };

    /* 1. Expanded 0x80000 MMIO span on T8112: 0x440F8 + 0x78040/0x78048 -> 0x7FFE8/0x7FFF0 */
    hw.enforce_aperture = true;
    hw.aperture_size[0] = 0x80000ULL;
    hw.aperture_size[1] = 0x80000ULL;
    hw.pstate_reg[0]    = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    hw.pstate_reg[1]    = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    hw.ps_table_lo[0]   = 0x1122334455667788ULL;
    hw.ps_table_hi[0]   = 0x99AABBCCDDEEFF00ULL;
    hw.ps_table_lo[1]   = 0xAABBCCDDEEFF0011ULL;
    hw.ps_table_hi[1]   = 0x1020304050607080ULL;

    apple_dvfs_pep_t pep;
    assert(apple_dvfs_init(&pep, APPLE_SOC_T8112, &ops) == APPLE_DVFS_OK);
    assert(pep.clusters[0].extended_mmio_ready && pep.clusters[1].extended_mmio_ready);
    assert(hw.wrote_440f8[0] && hw.wrote_440f8[1]);
    assert(hw.wrote_apsc_table[0] && hw.wrote_apsc_table[1]);
    assert(hw.apsc_shadow_lo[0] == 0x1122334455667788ULL);
    assert(hw.apsc_shadow_hi[0] == 0x99AABBCCDDEEFF00ULL);
    assert(hw.apsc_shadow_lo[1] == 0xAABBCCDDEEFF0011ULL);
    assert(hw.apsc_shadow_hi[1] == 0x1020304050607080ULL);

    /* Verify 0x40000 span stays strictly in-bounds (zero writes past 0x40000) */
    mock_dvfs_hw_t hw40k;
    memset(&hw40k, 0, sizeof(hw40k));
    hw40k.enforce_aperture = true;
    hw40k.aperture_size[0] = 0x40000ULL;
    hw40k.aperture_size[1] = 0x40000ULL;
    hw40k.pstate_reg[0]    = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    hw40k.pstate_reg[1]    = APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
    ops.ctx = &hw40k;
    apple_dvfs_pep_t pep40k;
    assert(apple_dvfs_init(&pep40k, APPLE_SOC_T8112, &ops) == APPLE_DVFS_OK);
    assert(!pep40k.clusters[0].extended_mmio_ready && !pep40k.clusters[1].extended_mmio_ready);
    assert(!hw40k.wrote_440f8[0] && !hw40k.wrote_apsc_table[0]);
    ops.ctx = &hw;

    /* 2. 64-bit PEPHANDLE -> CPU index table (ZERO 64->32 pointer truncation!) */
    apple_pep_proc_table_t ptab;
    apple_pep_proc_table_init(&ptab, &pep);
    assert(ptab.total_cpus == 8u);

    /* Two 64-bit kernel pointers with IDENTICAL lower 32 bits must map to distinct CPUs */
    uint64_t h0 = 0xFFFFA20141176E40ULL;
    uint64_t h1 = 0xFFFFA20241176E40ULL;
    uint32_t cpu = 99u, cl = 99u, core = 99u;
    assert(apple_pep_proc_table_bind_hint(&ptab, &pep, h0, APPLE_PEP_CPU_HINT_AUTO, &cpu, &cl, &core));
    assert(cpu == 0u && cl == 0u && core == 0u);
    assert(apple_pep_proc_table_bind_hint(&ptab, &pep, h1, APPLE_PEP_CPU_HINT_AUTO, &cpu, &cl, &core));
    assert(cpu == 1u && cl == 0u && core == 1u);

    /* Fill remaining 6 CPUs (2..3 E-cluster, 4..7 P-cluster) */
    for (uint32_t k = 2u; k < 8u; k++) {
        uint64_t hk = 0xFFFFC00000001000ULL + ((uint64_t)k << 32);
        assert(apple_pep_proc_table_bind_hint(&ptab, &pep, hk, APPLE_PEP_CPU_HINT_AUTO, &cpu, &cl, &core));
        assert(cpu == k);
        assert(cl == (k < 4u ? 0u : 1u));
        assert(core == (k < 4u ? k : (k - 4u)));
    }
    /* Lookup returns exact mapping; 9th distinct handle rejected cleanly */
    assert(apple_pep_proc_table_lookup(&ptab, h0, &cpu, &cl, &core) && cpu == 0u && cl == 0u);
    assert(apple_pep_proc_table_lookup(&ptab, h1, &cpu, &cl, &core) && cpu == 1u && cl == 0u);
    assert(!apple_pep_proc_table_bind_hint(&ptab, &pep, 0xFFFFDEAD00000009ULL, APPLE_PEP_CPU_HINT_AUTO, &cpu, &cl, &core));
    /* Unregister h1 and re-bind a new handle into freed slot 1 */
    assert(apple_pep_proc_table_unregister(&ptab, h1));
    assert(!apple_pep_proc_table_lookup(&ptab, h1, &cpu, &cl, &core));
    assert(apple_pep_proc_table_bind_hint(&ptab, &pep, 0xFFFFBEEF41176E40ULL, APPLE_PEP_CPU_HINT_AUTO, &cpu, &cl, &core));
    assert(cpu == 1u && cl == 0u && core == 1u);

    /* 3. Fast 50 ms utilization-driven governor with Windows NT cumulative 100ns samples */
    apple_dvfs_util_tracker_t tracker;
    apple_dvfs_util_tracker_init(&tracker);
    apple_cpu_time_sample_t samp[8];
    memset(samp, 0, sizeof(samp));

    /* Priming sample: records baseline, does not change P-states */
    uint32_t loads[APPLE_DVFS_MAX_CLUSTERS] = { 0u };
    assert(apple_dvfs_util_sample_and_govern(&pep, &tracker, samp, 8u, 50u, loads) == APPLE_DVFS_OK);
    uint32_t ps_e = 0u, ps_p = 0u;
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps_e) == APPLE_DVFS_OK && ps_e == 7u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps_p) == APPLE_DVFS_OK && ps_p == 17u);

    /* Scenario A: E-cluster idle (< 5% load), 1 P-core busy (60% load) for 3 x 50 ms ticks (150 ms) */
    for (int tick = 0; tick < 3; tick++) {
        for (uint32_t k = 0u; k < 4u; k++) {
            /* E-cores: 500,000 ticks total (50 ms), 480,000 idle -> 4% busy */
            samp[k].idle_100ns   += 480000ULL;
            samp[k].kernel_100ns += 500000ULL; /* KernelTime includes IdleTime */
            samp[k].user_100ns   += 0ULL;
        }
        /* P-core 0 (CPU 4): 60% busy (200k idle, 200k kernel, 300k user -> total 500k, busy 300k) */
        samp[4].idle_100ns   += 200000ULL;
        samp[4].kernel_100ns += 200000ULL;
        samp[4].user_100ns   += 300000ULL;
        for (uint32_t k = 5u; k < 8u; k++) {
            samp[k].idle_100ns   += 500000ULL;
            samp[k].kernel_100ns += 500000ULL;
        }
        assert(apple_dvfs_util_sample_and_govern(&pep, &tracker, samp, 8u, 50u, loads) == APPLE_DVFS_OK);
        assert(loads[0] == 4u && loads[1] == 60u);
    }
    /* After 150 ms low load on E-cluster: E dropped to P1 (600 MHz); P stayed at P17 (3492 MHz)! */
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps_e) == APPLE_DVFS_OK && ps_e == 1u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[0].desc, ps_e) == 600u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps_p) == APPLE_DVFS_OK && ps_p == 17u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps_p) == 3492u);

    /* Scenario B: P-cluster also goes idle (< 15%) for 150 ms -> P steps down to P1 (660 MHz)! */
    for (int tick = 0; tick < 3; tick++) {
        for (uint32_t k = 0u; k < 8u; k++) {
            samp[k].idle_100ns   += 475000ULL; /* 5% busy */
            samp[k].kernel_100ns += 500000ULL;
        }
        assert(apple_dvfs_util_sample_and_govern(&pep, &tracker, samp, 8u, 50u, loads) == APPLE_DVFS_OK);
        assert(loads[0] == 5u && loads[1] == 5u);
    }
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps_e) == APPLE_DVFS_OK && ps_e == 1u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps_p) == APPLE_DVFS_OK && ps_p == 1u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps_p) == 660u);

    /* Scenario C: Thermal ceiling 75% active + burst load >= 50% on both clusters ->
     * instant jump capped at 75% ceiling, then 100% turbo when ceiling lifts! */
    assert(apple_dvfs_set_global_thermal_ceiling(&pep, 75u) == APPLE_DVFS_OK);
    samp[0].idle_100ns   += 250000ULL;
    samp[0].kernel_100ns += 250000ULL;
    samp[0].user_100ns   += 250000ULL; /* 50% busy on E0 */
    samp[4].idle_100ns   += 100000ULL;
    samp[4].kernel_100ns += 100000ULL;
    samp[4].user_100ns   += 400000ULL; /* 80% busy on P0 */
    for (uint32_t k = 1u; k < 8u; k++) {
        if (k == 4u) {
            continue;
        }
        samp[k].idle_100ns   += 500000ULL;
        samp[k].kernel_100ns += 500000ULL;
    }
    assert(apple_dvfs_util_sample_and_govern(&pep, &tracker, samp, 8u, 50u, loads) == APPLE_DVFS_OK);
    assert(loads[0] == 50u && loads[1] == 80u);
    assert(pep.clusters[0].requested_perf_pct == 100u && pep.clusters[0].effective_perf_pct == 75u);
    assert(pep.clusters[1].requested_perf_pct == 100u && pep.clusters[1].effective_perf_pct == 75u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps_p) == APPLE_DVFS_OK && ps_p == 10u);

    assert(apple_dvfs_set_global_thermal_ceiling(&pep, 100u) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps_e) == APPLE_DVFS_OK && ps_e == 7u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[0].desc, ps_e) == 2424u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps_p) == APPLE_DVFS_OK && ps_p == 17u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps_p) == 3492u);

    printf("[PASS] test_dvfs_utilization_governor_pephandle_and_80k_mmio (50ms governor, 64-bit PEPHANDLE table, 0x80000 span)\n");
}

static void test_smc_irq_drain_battery_notify_and_fanless_hysteresis(void)
{
    /* 1. Fanless macOS-grade 85 C curve, exact breakpoints, 3 C hysteresis & 70% sensor-loss fallback */
    apple_fan_ctrl_t fctrl;
    memset(&fctrl, 0, sizeof(fctrl));
    apple_fan_ctrl_default_config(&fctrl.cfg);
    assert(fctrl.cfg.fanless_start_dc == 850);

    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 700, false)  == 100u);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 850, false)  == 100u);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 900, false)  == 87u);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 950, false)  == 75u);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 1020, false) == 45u);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 1060, false) == 30u);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 1090, false) == 30u);

    /* Recovery hysteresis: 109 -> 104 stays at 30% (within 3 C of 106+), 99 -> 45%, 92 -> 75%,
     * 83 stays slightly throttled (no flapping at 85 C), 82 fully restores 100%! */
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 1040, false) == 30u);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 990, false)  == 45u);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 920, false)  == 75u);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 830, false)  < 100u);
    assert(fctrl.fanless_throttling);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 820, false)  == 100u);
    assert(!fctrl.fanless_throttling);

    /* Sensor failure / SMC attach failure on fanless degrades to safe 70% balanced clock */
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 0, true) == 70u);

    mock_dvfs_hw_t dvfs_hw;
    memset(&dvfs_hw, 0, sizeof(dvfs_hw));
    apple_dvfs_mmio_ops_t dvfs_ops = {
        .read64      = mock_dvfs_read64,
        .write64     = mock_dvfs_write64,
        .udelay      = mock_dvfs_udelay,
        .ctx         = &dvfs_hw,
        .region_size = NULL
    };
    apple_dvfs_pep_t m2_pep;
    assert(apple_dvfs_init(&m2_pep, APPLE_SOC_T8112, &dvfs_ops) == APPLE_DVFS_OK);
    assert(apple_dvfs_apply_thermal_temp(&m2_pep, 0, true) == APPLE_DVFS_OK);
    assert(m2_pep.global_thermal_ceiling_pct == 70u);

    /* 2. SMC async IRQ notification drain (lid + power + RTKit SYSLOG/IOREPORT acks) */
    mock_smc_hw_t smc_hw;
    memset(&smc_hw, 0, sizeof(smc_hw));
    apple_smc_transport_ops_t smc_ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = mock_smc_on_note,
        .ctx             = &smc_hw,
        .udelay          = NULL
    };
    apple_smc_dev_t smc;
    assert(apple_smc_init(&smc, &smc_ops) == APPLE_SMC_OK);

    mock_smc_push_rx(&smc_hw, APPLE_RTKIT_EP_SYSLOG,
                     ((uint64_t)APPLE_RTKIT_MSG_SYSLOG_LOG << APPLE_RTKIT_MSG_TYPE_SHIFT) | 0x11ULL);
    mock_smc_push_rx(&smc_hw, APPLE_SMC_ENDPOINT,
                     (uint64_t)APPLE_SMC_CMD_NOTIFICATION | ((uint64_t)0x71010002u << 32));
    mock_smc_push_rx(&smc_hw, APPLE_SMC_ENDPOINT,
                     (uint64_t)APPLE_SMC_CMD_NOTIFICATION | ((uint64_t)0x72010001u << 32));
    uint32_t drained = 0u;
    assert(apple_smc_drain_notifications(&smc, &drained) == APPLE_SMC_OK);
    assert(drained == 3u);
    assert(smc_hw.syslog_echo_count == 1u);
    assert(smc_hw.notification_cb_count == 2u);
    assert(smc.lid_valid && smc.lid_closed);
    assert(smc.last_notification == 0x72010001u);

    /* 3. Polled BATTERY_NOTIFY threshold comparison */
    assert(!apple_smc_battery_should_notify(true, APPLE_BATT_DISCHARGING, 40000u, 45000u,
                                            true, APPLE_BATT_DISCHARGING, 42000u,
                                            APPLE_BATT_DISCHARGING, 42000u));
    /* PowerState changed (AC plugged in) -> notify immediately */
    assert(apple_smc_battery_should_notify(true, APPLE_BATT_DISCHARGING, 40000u, 45000u,
                                           true, APPLE_BATT_DISCHARGING, 42000u,
                                           APPLE_BATT_POWER_ON_LINE | APPLE_BATT_CHARGING, 42000u));
    /* Capacity dropped below LowCapacity -> notify immediately */
    assert(apple_smc_battery_should_notify(true, APPLE_BATT_DISCHARGING, 40000u, 45000u,
                                           true, APPLE_BATT_DISCHARGING, 40100u,
                                           APPLE_BATT_DISCHARGING, 39900u));
    /* Capacity rose above HighCapacity -> notify immediately */
    assert(apple_smc_battery_should_notify(true, APPLE_BATT_CHARGING, 40000u, 45000u,
                                           true, APPLE_BATT_CHARGING, 44900u,
                                           APPLE_BATT_CHARGING, 45100u));
    /* Unknown capacity does not falsely trip LowCapacity/HighCapacity */
    assert(!apple_smc_battery_should_notify(true, APPLE_BATT_DISCHARGING, 40000u, 45000u,
                                            true, APPLE_BATT_DISCHARGING, 42000u,
                                            APPLE_BATT_DISCHARGING, APPLE_BATT_UNKNOWN_CAPACITY));

    /* 4. SMC ASC mailbox IRQ validation: reject send-empty/recv-empty storm lines
     *    T8112 live ADT irqs=[500,499,502,501] -> only 501 is I2A recv-not-empty!
     *    T6041 live ADT irqs=[996..999] -> only 999 is I2A recv-not-empty! */
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_BASE, 0u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_BASE, 499u)); /* A2I send-not-full */
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_BASE, 500u)); /* A2I send-empty -> STORM! */
    assert(apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_BASE, 501u));  /* I2A recv-not-empty -> VALID! */
    assert(apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_MAILBOX_BASE, 501u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_BASE, 502u)); /* I2A recv-empty -> STORM! */
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T6041_BASE, 996u)); /* A2I send-empty -> STORM! */
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T6041_BASE, 997u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T6041_BASE, 998u)); /* I2A recv-empty -> STORM! */
    assert(apple_smc_is_valid_rx_irq(APPLE_SMC_T6041_BASE, 999u));  /* I2A recv-not-empty -> VALID! */
    assert(!apple_smc_is_valid_rx_irq(0ULL, 499u));                 /* Unknown BAR still blocks 499 */
    assert(!apple_smc_is_valid_rx_irq(0ULL, 502u));                 /* Unknown BAR blocks 502 storm! */
    assert(!apple_smc_is_valid_rx_irq(0ULL, 996u));                 /* Unknown BAR still blocks 996 */
    assert(apple_smc_is_valid_rx_irq(0ULL, 501u));

    printf("[PASS] test_smc_irq_drain_battery_notify_and_fanless_hysteresis (85C curve, 3C hyst, 70%% fallback, IRQ drain/storm-guard, BattNotify)\n");
}

static void test_ucm_dbma_readonly_irq_and_vlink_ioctl_contract(void)
{
    /* 1. Port 0 in "DBMa" tether mode MUST perform ZERO I2C writes on handle_irq or role swap */
    mock_pd_hw_t dbma_hw;
    memset(&dbma_hw, 0, sizeof(dbma_hw));
    dbma_hw.mode       = APPLE_PD_MODE_DBMA;
    dbma_hw.status     = APPLE_PD_STATUS_PLUG_PRESENT;
    dbma_hw.int_event1 = APPLE_PD_INT_PLUG_EVENT | APPLE_PD_INT_NEW_CONTRACT_CONSUMER;

    apple_pd_i2c_ops_t pd_ops = {
        .read_reg  = mock_pd_read,
        .write_reg = mock_pd_write,
        .ctx       = &dbma_hw,
        .udelay    = NULL
    };

    apple_ucm_pd_port_t p0;
    assert(apple_ucm_pd_init(&p0, 0u, APPLE_CD3217_ADDR_PORT0, &pd_ops) == APPLE_PD_OK);
    assert(p0.mode_fourcc == APPLE_PD_MODE_DBMA);
    assert(dbma_hw.int_mask1 == 0ULL);

    /* Polling handle_irq while INT_EVENT1 != 0 MUST NOT write INT_CLEAR1! */
    assert(apple_ucm_pd_handle_irq(&p0) == APPLE_PD_OK);
    assert(dbma_hw.int_event1 == (APPLE_PD_INT_PLUG_EVENT | APPLE_PD_INT_NEW_CONTRACT_CONSUMER));
    /* Role swaps & hard reset refused on DBMa tether port */
    assert(apple_ucm_pd_request_data_role_swap(&p0, APPLE_PD_DATA_DFP_HOST) == APPLE_PD_ERR_CMD_FAIL);
    assert(apple_ucm_pd_request_power_role_swap(&p0, APPLE_PD_POWER_SOURCE) == APPLE_PD_ERR_CMD_FAIL);
    assert(apple_ucm_pd_hard_reset(&p0) == APPLE_PD_ERR_CMD_FAIL);

    /* 2. Port 1 in "APP " mode: dynamic hotplug + PD contract detected via INT_EVENT1 poll */
    mock_pd_hw_t p1_hw;
    memset(&p1_hw, 0, sizeof(p1_hw));
    p1_hw.mode = APPLE_PD_MODE_APP;
    pd_ops.ctx = &p1_hw;

    apple_ucm_pd_port_t p1;
    assert(apple_ucm_pd_init(&p1, 1u, APPLE_CD3217_ADDR_PORT1, &pd_ops) == APPLE_PD_OK);
    assert(!p1.connected && p1_hw.int_mask1 != 0ULL);

    /* Simulate post-boot plug-in with 20V/3A (60W) PD contract */
    p1_hw.status       = APPLE_PD_STATUS_PLUG_PRESENT | APPLE_PD_STATUS_DATA_ROLE_DFP;
    p1_hw.power_status = APPLE_PD_PWR_CONNECTION;
    p1_hw.data_status  = APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB3;
    p1_hw.active_pdo   = (400u << 10) | 300u; /* 20000 mV (400*50mV), 3000 mA (300*10mA) */
    p1_hw.active_rdo   = (1u << 28) | (300u << 10) | 300u;
    p1_hw.int_event1   = APPLE_PD_INT_PLUG_EVENT | APPLE_PD_INT_NEW_CONTRACT_CONSUMER;

    assert(apple_ucm_pd_handle_irq(&p1) == APPLE_PD_OK);
    assert(p1_hw.int_event1 == 0ULL); /* Cleared on non-DBMa port */
    assert(p1.connected && p1.contract.valid);
    assert(p1.contract.voltage_mv == 20000u && p1.contract.current_ma == 3000u && p1.contract.power_mw == 60000u);

    apple_ucm_event_t evt;
    bool saw_attach = false, saw_contract = false;
    while (apple_ucm_pd_pop_event(&p1, &evt)) {
        if (evt.kind == APPLE_UCM_EVT_ATTACH) saw_attach = true;
        if (evt.kind == APPLE_UCM_EVT_PD_CONTRACT) saw_contract = true;
    }
    assert(saw_attach && saw_contract);

    /* 3. Verify Wave 1 \\.\AsiWinLink IOCTL contract constants & bit macros */
    assert(IOCTL_ASIWIN_VLINK_WRITE  == 0x00222200u);
    assert(IOCTL_ASIWIN_VLINK_READ   == 0x00222204u);
    assert(IOCTL_ASIWIN_VLINK_STATUS == 0x00222208u);
    assert(ASIWIN_VLINK_MAX_TRANSFER == 16384u);
    assert(WEL2_VLINK_WRITE_ID       == 0xC600000CULL);
    assert(WEL2_VLINK_READ_ID        == 0xC600000DULL);
    assert(WEL2_VLINK_STATUS_ID      == 0xC600000EULL);
    uint64_t sample_st = (4096ULL << 32) | ASIWIN_VLINK_STATUS_CAN_WRITE | ASIWIN_VLINK_STATUS_ACTIVE;
    assert(ASIWIN_VLINK_STATUS_RX_AVAIL(sample_st) == 4096u);
    assert((sample_st & ASIWIN_VLINK_STATUS_CAN_WRITE) != 0ULL);
    assert((sample_st & ASIWIN_VLINK_STATUS_ACTIVE) != 0ULL);

    printf("[PASS] test_ucm_dbma_readonly_irq_and_vlink_ioctl_contract (DBMa zero-write, Port1 hotplug, AsiWinLink IOCTLs)\n");
}

static void test_ucm_hotplug_debounce_ujm_and_usb_ioctl_abi(void)
{
    /* 1. PASemi I2C: healthy transfers and simple NACKs MUST NOT write CTL_UJM;
     *    actual bus hang (timeout) or STA_MTO MUST trigger recovery unjam and clear UJM. */
    mock_pasemi_i2c_t bus;
    memset(&bus, 0, sizeof(bus));

    /* Port 0 (0x38): DBMa tether */
    bus.chips[0].addr = APPLE_CD3217_ADDR_PORT0;
    bus.chips[0].present = true;
    bus.chips[0].reg_lens[APPLE_PD_REG_MODE] = 4u;
    memcpy(bus.chips[0].regs[APPLE_PD_REG_MODE], "DBMa", 4u);
    bus.chips[0].reg_lens[APPLE_PD_REG_STATUS] = 4u;
    bus.chips[0].regs[APPLE_PD_REG_STATUS][0] = (uint8_t)APPLE_PD_STATUS_PLUG_PRESENT;
    bus.chips[0].reg_lens[APPLE_PD_REG_POWER_STATUS] = 2u;
    bus.chips[0].reg_lens[APPLE_PD_REG_DATA_STATUS] = 4u;
    bus.chips[0].regs[APPLE_PD_REG_DATA_STATUS][0] = (uint8_t)(APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB2);

    /* Port 1 (0x3F): APP mode with USB3 host device attached at boot */
    bus.chips[1].addr = APPLE_CD3217_ADDR_PORT1;
    bus.chips[1].present = true;
    bus.chips[1].reg_lens[APPLE_PD_REG_MODE] = 4u;
    memcpy(bus.chips[1].regs[APPLE_PD_REG_MODE], "APP ", 4u);
    bus.chips[1].reg_lens[APPLE_PD_REG_STATUS] = 4u;
    bus.chips[1].regs[APPLE_PD_REG_STATUS][0] =
        (uint8_t)(APPLE_PD_STATUS_PLUG_PRESENT |
                  APPLE_PD_STATUS_PORT_ROLE_SOURCE |
                  APPLE_PD_STATUS_DATA_ROLE_DFP);
    bus.chips[1].reg_lens[APPLE_PD_REG_POWER_STATUS] = 2u;
    bus.chips[1].reg_lens[APPLE_PD_REG_DATA_STATUS] = 4u;
    bus.chips[1].regs[APPLE_PD_REG_DATA_STATUS][0] =
        (uint8_t)(APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB3);
    bus.chips[1].reg_lens[APPLE_PD_REG_ACTIVE_CONTRACT_PDO] = 4u;
    bus.chips[1].reg_lens[APPLE_PD_REG_ACTIVE_CONTRACT_RDO] = 4u;

    apple_pasemi_i2c_mmio_ops_t mmio_ops = {
        .read32  = mock_pasemi_read32,
        .write32 = mock_pasemi_write32,
        .udelay  = mock_pasemi_udelay,
        .ctx     = &bus
    };
    apple_pd_i2c_ops_t pd_ops = {
        .read_reg  = mock_pasemi_pd_read,
        .write_reg = mock_pasemi_pd_write,
        .ctx       = &mmio_ops,
        .udelay    = mock_pasemi_udelay
    };

    /* Pre-seed UJM bit in CTL to verify prepare_xfer actively clears it on healthy transfers */
    bus.ctl = APPLE_PASEMI_I2C_CTL_ENABLE | APPLE_PASEMI_I2C_CTL_UJM | APPLE_PASEMI_I2C_CTL_CLK_400K;

    apple_ucm_pd_port_t p0, p1;
    assert(apple_ucm_pd_init(&p0, 0u, APPLE_CD3217_ADDR_PORT0, &pd_ops) == APPLE_PD_OK);
    assert(apple_ucm_pd_init(&p1, 1u, APPLE_CD3217_ADDR_PORT1, &pd_ops) == APPLE_PD_OK);
    assert(bus.ujm_write_count == 0u);
    assert((bus.ctl & APPLE_PASEMI_I2C_CTL_UJM) == 0u);

    /* Simple NACK (absent slave 0x77) must NOT trigger CTL_UJM bus unjam */
    uint8_t tmp[4] = { 0u };
    assert(apple_pasemi_i2c_cd3217_read_reg(&mmio_ops, 0x77u, APPLE_PD_REG_MODE, tmp, 4u) == -1);
    assert(bus.ujm_write_count == 0u);

    /* Simulated bus hang (no RX bytes -> poll timeout) MUST trigger single recovery UJM, then clear it */
    bus.force_hang = true;
    assert(apple_pasemi_i2c_cd3217_read_reg(&mmio_ops, APPLE_CD3217_ADDR_PORT1, APPLE_PD_REG_STATUS, tmp, 4u) == -1);
    assert(bus.ujm_write_count == 1u);
    assert((bus.ctl & APPLE_PASEMI_I2C_CTL_UJM) == 0u);
    bus.force_hang = false;

    /* Simulated hardware timeout (STA_MTO) on write MUST also trigger recovery UJM, then clear it */
    bus.force_mto = true;
    assert(apple_pasemi_i2c_cd3217_write_reg(&mmio_ops, APPLE_CD3217_ADDR_PORT1, APPLE_PD_REG_CMD1, tmp, 4u) == -1);
    assert(bus.ujm_write_count == 2u);
    assert((bus.ctl & APPLE_PASEMI_I2C_CTL_UJM) == 0u);
    bus.force_mto = false;

    /* Next healthy read succeeds with ZERO additional UJM writes */
    assert(apple_pasemi_i2c_cd3217_read_reg(&mmio_ops, APPLE_CD3217_ADDR_PORT1, APPLE_PD_REG_STATUS, tmp, 4u) == 0);
    assert(bus.ujm_write_count == 2u);

    /* 2. Host-attach classifier truth table (ignores pure power-only chargers & device-role) */
    uint32_t st_host_src = (uint32_t)(APPLE_PD_STATUS_PLUG_PRESENT | APPLE_PD_STATUS_PORT_ROLE_SOURCE);
    uint32_t st_host_dfp = (uint32_t)(APPLE_PD_STATUS_PLUG_PRESENT | APPLE_PD_STATUS_DATA_ROLE_DFP);
    uint32_t st_plug_only = (uint32_t)APPLE_PD_STATUS_PLUG_PRESENT;
    uint32_t ds_usb3_host = (uint32_t)(APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB3);
    uint32_t ds_usb2_dev  = (uint32_t)(APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB2 |
                                       APPLE_PD_DATA_USB_DATA_ROLE_DEV);

    assert(!apple_ucm_is_host_attach(0u, 0u));
    assert(!apple_ucm_is_host_attach(0u, ds_usb3_host));            /* PLUG_PRESENT == 0 */
    assert(!apple_ucm_is_host_attach(st_plug_only, 0u));            /* Pure PD charger */
    assert(!apple_ucm_is_host_attach(st_plug_only, ds_usb2_dev));   /* USB Device (UFP) */
    assert(apple_ucm_is_host_attach(st_host_src, 0u));              /* Port role Source */
    assert(apple_ucm_is_host_attach(st_host_dfp, 0u));              /* Data role DFP */
    assert(apple_ucm_is_host_attach(st_plug_only, ds_usb3_host));   /* USB3 Host via DATA_STATUS */

    /* 3. Hot-plug debounce state machine (M2 500 ms + redundant HOST->HOST guard) */
    apple_ucm_hotplug_state_t hp;
    apple_ucm_hotplug_init(&hp);

    /* 3a. Initial plug at boot does NOT trigger recycle_pending */
    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 1000ULL);
    assert(hp.initial_snapshot_done);
    assert(hp.prev_plug_present && hp.prev_host_connected);
    assert(!hp.recycle_pending && hp.connect_gen == 0u && hp.disconnect_count == 0u);

    /* Redundant HOST->HOST polls without unplug MUST NOT arm debounce or set recycle_pending */
    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 1500ULL);
    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 2500ULL);
    assert(!hp.debounce_active && !hp.recycle_pending && hp.connect_gen == 0u);

    /* 3b. 1 -> 0 -> 1 triggers recycle_pending ONLY after >= 500 ms */
    apple_ucm_hotplug_update(&hp, 0u, 0u, 3000ULL);
    assert(hp.disconnect_count == 1u && hp.awaiting_reconnect && !hp.recycle_pending);

    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 4000ULL);
    assert(hp.debounce_active && !hp.recycle_pending && hp.connect_gen == 0u);

    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 4499ULL);
    assert(hp.debounce_active && !hp.recycle_pending && hp.connect_gen == 0u);

    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 4500ULL);
    assert(!hp.debounce_active && !hp.awaiting_reconnect);
    assert(hp.recycle_pending && hp.connect_gen == 1u);

    /* 3c. AckUsbRecycle clears recycle_pending and increments recycle_ok_count */
    apple_ucm_hotplug_ack_recycle(&hp);
    assert(!hp.recycle_pending && hp.recycle_ok_count == 1u);

    /* Post-ack redundant HOST->HOST events without unplug MUST NOT re-trigger */
    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 5000ULL);
    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 6000ULL);
    assert(!hp.debounce_active && !hp.recycle_pending && hp.connect_gen == 1u);

    /* 3d. Glitch < 500 ms MUST NOT trigger */
    apple_ucm_hotplug_update(&hp, 0u, 0u, 7000ULL);
    assert(hp.disconnect_count == 2u && hp.awaiting_reconnect);
    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 7500ULL);
    assert(hp.debounce_active && !hp.recycle_pending);
    apple_ucm_hotplug_update(&hp, 0u, 0u, 7850ULL); /* Dropped after 350 ms < 500 ms */
    assert(hp.disconnect_count == 3u && !hp.debounce_active && !hp.recycle_pending && hp.connect_gen == 1u);

    /* Replug after glitch requires fresh 500 ms debounce */
    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 8000ULL);
    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 8499ULL);
    assert(!hp.recycle_pending && hp.connect_gen == 1u);
    apple_ucm_hotplug_update(&hp, st_host_src | st_host_dfp, ds_usb3_host, 8500ULL);
    assert(hp.recycle_pending && hp.connect_gen == 2u);
    apple_ucm_hotplug_ack_recycle(&hp);
    assert(!hp.recycle_pending && hp.recycle_ok_count == 2u);

    /* 3e. Pure PD charger (PORT_ROLE=0, DATA_ROLE=0, DATA_STATUS=0) MUST NOT trigger */
    apple_ucm_hotplug_update(&hp, 0u, 0u, 9000ULL);
    assert(hp.disconnect_count == 4u && hp.awaiting_reconnect);
    apple_ucm_hotplug_update(&hp, st_plug_only, 0u, 9500ULL);
    apple_ucm_hotplug_update(&hp, st_plug_only, 0u, 10500ULL);
    apple_ucm_hotplug_update(&hp, st_plug_only, 0u, 12000ULL);
    assert(!hp.debounce_active && !hp.recycle_pending && hp.connect_gen == 2u);

    /* 3f. Boot with port empty (0 -> 1 with delayed role negotiation) triggers after 500 ms */
    apple_ucm_hotplug_state_t hp_empty;
    apple_ucm_hotplug_init(&hp_empty);
    apple_ucm_hotplug_update(&hp_empty, 0u, 0u, 100ULL);
    assert(hp_empty.initial_snapshot_done && hp_empty.awaiting_reconnect && !hp_empty.recycle_pending);
    apple_ucm_hotplug_update(&hp_empty, st_plug_only, 0u, 1000ULL); /* Cable touch before role negotiation */
    assert(!hp_empty.recycle_pending);
    apple_ucm_hotplug_update(&hp_empty, st_host_dfp, ds_usb3_host, 1100ULL);
    assert(hp_empty.debounce_active && !hp_empty.recycle_pending);
    apple_ucm_hotplug_update(&hp_empty, st_host_dfp, ds_usb3_host, 1599ULL);
    assert(!hp_empty.recycle_pending);
    apple_ucm_hotplug_update(&hp_empty, st_host_dfp, ds_usb3_host, 1600ULL);
    assert(hp_empty.recycle_pending && hp_empty.connect_gen == 1u);

    /* 4. End-to-end apple_ucm_pd_poll_with_time() over PASemi I2C (Port 0 DBMa + Port 1 0x3F) */
    uint32_t ujm_before_polls = bus.ujm_write_count;
    assert(apple_ucm_pd_poll_with_time(&p0, 1000ULL) == APPLE_PD_OK);
    assert(apple_ucm_pd_poll_with_time(&p1, 1000ULL) == APPLE_PD_OK);
    assert(bus.chips[0].reg_lens[APPLE_PD_REG_INT_CLEAR1] == 0u);
    assert(bus.chips[1].reg_lens[APPLE_PD_REG_INT_CLEAR1] == 0u);
    assert(!p0.hotplug.recycle_pending && !p1.hotplug.recycle_pending);
    assert(p1.status_raw == (st_host_src | st_host_dfp));
    assert(p1.data_status_raw == ds_usb3_host);

    /* Unplug Port 1 -> replug Port 1 -> 500 ms debounce fires recycle_pending with ZERO INT_CLEAR1/UJM writes */
    bus.chips[1].regs[APPLE_PD_REG_STATUS][0] = 0u;
    bus.chips[1].regs[APPLE_PD_REG_DATA_STATUS][0] = 0u;
    assert(apple_ucm_pd_poll_with_time(&p1, 1200ULL) == APPLE_PD_OK);
    assert(p1.hotplug.disconnect_count == 1u && !p1.hotplug.recycle_pending);

    bus.chips[1].regs[APPLE_PD_REG_STATUS][0] = (uint8_t)(st_host_src | st_host_dfp);
    bus.chips[1].regs[APPLE_PD_REG_DATA_STATUS][0] = (uint8_t)ds_usb3_host;
    assert(apple_ucm_pd_poll_with_time(&p1, 1400ULL) == APPLE_PD_OK);
    assert(!p1.hotplug.recycle_pending);
    assert(apple_ucm_pd_poll_with_time(&p1, 1900ULL) == APPLE_PD_OK);
    assert(p1.hotplug.recycle_pending && p1.hotplug.connect_gen == 1u);
    apple_ucm_hotplug_ack_recycle(&p1.hotplug);
    assert(!p1.hotplug.recycle_pending && p1.hotplug.recycle_ok_count == 1u);
    assert(bus.chips[1].reg_lens[APPLE_PD_REG_INT_CLEAR1] == 0u);
    assert(bus.ujm_write_count == ujm_before_polls);

    /* I2C read error increments per-port i2c_error_count cleanly */
    bus.chips[1].present = false;
    assert(apple_ucm_pd_poll_with_time(&p1, 2100ULL) == APPLE_PD_ERR_I2C);
    assert(p1.i2c_error_count == 1u);
    bus.chips[1].present = true;

    /* 5. Frozen \\.\AsiWinLink USB Hot-Plug ABI struct sizes, offsets & IOCTL/HVC constants */
    assert(ASIWIN_USB_MAX_PORTS == 2u);
    assert(sizeof(ASIWIN_USB_PORT_STATE)   == 64u);
    assert(sizeof(ASIWIN_USB_HOTPLUG_INFO) == 144u);
    assert(sizeof(ASIWIN_USB_RECYCLE_REQ)  == 8u);
    assert(sizeof(ASIWIN_USB_RECYCLE_RESP) == 24u);

    assert(offsetof(ASIWIN_USB_PORT_STATE, port_idx)            == 0u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, i2c_addr)            == 4u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, recycle_pending)     == 10u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, mode_fourcc)         == 12u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, status_raw)          == 16u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, data_status_raw)     == 20u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, connect_gen)         == 24u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, disconnect_count)    == 28u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, recycle_ok_count)    == 32u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, i2c_error_count)     == 36u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, el2_status)          == 40u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, last_change_tick_ms) == 48u);
    assert(offsetof(ASIWIN_USB_PORT_STATE, reserved1)           == 56u);

    assert(offsetof(ASIWIN_USB_HOTPLUG_INFO, ports) == 16u);
    assert(offsetof(ASIWIN_USB_RECYCLE_RESP, recycle_ok_count) == 16u);

    assert(WEL2_USB_RECYCLE_ID == 0xC6000030ULL);
    assert(WEL2_USB_STATUS_ID  == 0xC6000031ULL);
    assert(IOCTL_ASIWIN_USB_HOTPLUG_STATE == 0x0022220Cu);
    assert(IOCTL_ASIWIN_USB_RECYCLE       == 0x00222210u);

    printf("[PASS] test_ucm_hotplug_debounce_ujm_and_usb_ioctl_abi (zero-UJM healthy I2C, M2 500ms debounce, 64/144/8/24 ABI)\n");
}

/* ==========================================================================
 * 7. Modern Standby (S0ix / DRIPS) & Lid-Closed Sleep Engine Tests
 * ========================================================================== */

typedef struct {
    /* EL2 HVC mock state */
    bool     el2_supported;
    bool     fail_enter_standby;
    bool     fail_pulse_pwrbtn;
    uint32_t el2_caps;
    uint32_t el2_standby_level;
    uint32_t el2_wake_mask;
    uint32_t el2_next_wake_reason;
    uint64_t el2_next_residency_us;
    bool     el2_display_on;
    bool     el2_lid_closed;
    uint32_t hvc_get_caps_calls;
    uint32_t hvc_enter_calls;
    uint32_t hvc_exit_calls;
    uint32_t hvc_query_calls;
    uint32_t hvc_disp_calls;
    uint32_t hvc_pulse_pwrbtn_calls;
    uint64_t last_pwrbtn_arg1;
    uint64_t last_pwrbtn_arg2;

    /* Optional re-entrant wake injection inside ENTER_STANDBY HVC */
    apple_sleep_engine_t *reentrant_eng;
    uint32_t              reentrant_smc_note;
    uint64_t              reentrant_time_ms;
    bool                  reentrant_fired;

    /* Real SMC + DVFS + BlMmio backends */
    apple_smc_dev_t  *smc;
    apple_dvfs_pep_t *pep;
    uint32_t          saved_dvfs_pct[APPLE_DVFS_MAX_CLUSTERS];
    uint32_t          bl_mmio_display_pct;
    uint32_t          bl_mmio_write_count;
    uint32_t          kbd_suspend_calls;
    uint32_t          kbd_resume_calls;
    uint16_t          last_kbd_fade_ms;
    uint32_t          dvfs_clamp_calls;
    uint32_t          dvfs_restore_calls;
} mock_sleep_platform_t;

static uint64_t mock_sleep_hvc_call(void *ctx,
                                    uint64_t fid,
                                    uint64_t op,
                                    uint64_t arg1,
                                    uint64_t arg2)
{
    mock_sleep_platform_t *p = (mock_sleep_platform_t *)ctx;
    assert(fid == HV_WIN_HVC_SLEEP_CTRL);
    assert(fid == 0xC6000037ULL);

    if (!p->el2_supported) {
        return APPLE_SLEEP_SMCCC_NOT_SUPPORTED;
    }

    switch ((uint32_t)op) {
        case APPLE_SLEEP_OP_GET_CAPS:
            p->hvc_get_caps_calls++;
            return (uint64_t)p->el2_caps;

        case APPLE_SLEEP_OP_ENTER_STANDBY:
            p->hvc_enter_calls++;
            if (p->fail_enter_standby) {
                return APPLE_SLEEP_SMCCC_NOT_SUPPORTED;
            }
            p->el2_standby_level = (uint32_t)arg1;
            p->el2_wake_mask     = (uint32_t)arg2;
            if (p->reentrant_eng != NULL && !p->reentrant_fired) {
                p->reentrant_fired = true;
                /* Inject a re-entrant hardware SMC lid-open notification mid-transition! */
                apple_sleep_status_t rst = apple_sleep_on_smc_lid_event(
                    p->reentrant_eng,
                    p->reentrant_smc_note,
                    p->reentrant_time_ms,
                    NULL);
                assert(rst == APPLE_SLEEP_ERR_REENTRANT);
            }
            return 0ULL;

        case APPLE_SLEEP_OP_EXIT_STANDBY:
            p->hvc_exit_calls++;
            p->el2_standby_level = APPLE_SLEEP_LEVEL_NONE;
            if ((arg1 & APPLE_SLEEP_EXIT_FLAG_KEEP_DARK) == 0ULL) {
                p->el2_display_on = true;
            }
            return APPLE_SLEEP_EXIT_PACK(p->el2_next_wake_reason, p->el2_next_residency_us);

        case APPLE_SLEEP_OP_QUERY_STATUS:
            p->hvc_query_calls++;
            return APPLE_SLEEP_STATUS_PACK(p->el2_lid_closed,
                                           p->el2_standby_level,
                                           p->el2_next_wake_reason,
                                           p->el2_next_residency_us);

        case APPLE_SLEEP_OP_SET_DISPLAY_POWER:
            p->hvc_disp_calls++;
            p->el2_display_on = (arg1 != 0ULL);
            return 0ULL;

        case APPLE_SLEEP_HVC_OP_PULSE_PWRBTN:
            p->hvc_pulse_pwrbtn_calls++;
            p->last_pwrbtn_arg1 = arg1;
            p->last_pwrbtn_arg2 = arg2;
            if (p->fail_pulse_pwrbtn) {
                return APPLE_SLEEP_SMCCC_NOT_SUPPORTED;
            }
            return 0ULL;

        default:
            return APPLE_SLEEP_SMCCC_NOT_SUPPORTED;
    }
}

static void mock_sleep_set_kbd_bl(void *ctx, bool suspend, uint16_t fade_ms)
{
    mock_sleep_platform_t *p = (mock_sleep_platform_t *)ctx;
    p->last_kbd_fade_ms = fade_ms;
    if (suspend) {
        p->kbd_suspend_calls++;
        if (p->smc != NULL) {
            assert(apple_smc_kbd_backlight_suspend(p->smc, fade_ms) == APPLE_SMC_OK);
        }
    } else {
        p->kbd_resume_calls++;
        if (p->smc != NULL) {
            assert(apple_smc_kbd_backlight_resume(p->smc, fade_ms) == APPLE_SMC_OK);
        }
    }
}

static void mock_sleep_set_dvfs_floor(void *ctx, bool clamp_floor)
{
    mock_sleep_platform_t *p = (mock_sleep_platform_t *)ctx;
    if (clamp_floor) {
        p->dvfs_clamp_calls++;
        if (p->pep != NULL) {
            for (uint32_t c = 0u; c < p->pep->profile.cluster_count; c++) {
                p->saved_dvfs_pct[c] = p->pep->clusters[c].requested_perf_pct;
                assert(apple_dvfs_set_cluster_perf_pct(p->pep, c, 0u) == APPLE_DVFS_OK);
            }
        }
    } else {
        p->dvfs_restore_calls++;
        if (p->pep != NULL) {
            for (uint32_t c = 0u; c < p->pep->profile.cluster_count; c++) {
                uint32_t pct = (p->saved_dvfs_pct[c] > 0u) ? p->saved_dvfs_pct[c] : 100u;
                assert(apple_dvfs_set_cluster_perf_pct(p->pep, c, pct) == APPLE_DVFS_OK);
            }
        }
    }
}

static int32_t mock_sleep_get_display_bl(void *ctx)
{
    mock_sleep_platform_t *p = (mock_sleep_platform_t *)ctx;
    return (int32_t)p->bl_mmio_display_pct;
}

static void mock_sleep_set_display_bl(void *ctx, uint32_t pct)
{
    mock_sleep_platform_t *p = (mock_sleep_platform_t *)ctx;
    p->bl_mmio_display_pct = pct;
    p->bl_mmio_write_count++;
}

static void test_sleep_lid_close_drips_and_el2_hvc(void)
{
    /* Wire real freestanding T8112 DVFS PEP + real SMC LKSB/LKSF keyboard backlight */
    mock_dvfs_hw_t dvfs_hw;
    memset(&dvfs_hw, 0, sizeof(dvfs_hw));
    apple_dvfs_mmio_ops_t dvfs_ops = {
        .read64      = mock_dvfs_read64,
        .write64     = mock_dvfs_write64,
        .udelay      = NULL,
        .ctx         = &dvfs_hw,
        .region_size = NULL
    };
    apple_dvfs_pep_t pep;
    assert(apple_dvfs_init(&pep, APPLE_SOC_T8112, &dvfs_ops) == APPLE_DVFS_OK);
    assert(apple_dvfs_boost_all_turbo(&pep) == APPLE_DVFS_OK);

    mock_smc_hw_t smc_hw;
    memset(&smc_hw, 0, sizeof(smc_hw));
    const uint8_t zero2[2] = { 0u, 0u };
    mock_smc_set_key(&smc_hw, APPLE_SMC_KEY_LKSB, APPLE_SMC_TYPE_HEX, zero2, 2u);
    mock_smc_set_key(&smc_hw, APPLE_SMC_KEY_LKSF, APPLE_SMC_TYPE_HEX, zero2, 2u);
    apple_smc_transport_ops_t smc_ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = mock_smc_on_note,
        .ctx             = &smc_hw,
        .udelay          = NULL
    };
    apple_smc_dev_t smc;
    assert(apple_smc_init(&smc, &smc_ops) == APPLE_SMC_OK);
    assert(apple_smc_set_kbd_backlight(&smc, 180u, 100u) == APPLE_SMC_OK);

    mock_sleep_platform_t plat;
    memset(&plat, 0, sizeof(plat));
    plat.el2_supported         = true;
    plat.el2_caps              = APPLE_SLEEP_CAP_DEEP_WFI_RETENTION |
                                 APPLE_SLEEP_CAP_DISPLAY_BLANK |
                                 APPLE_SLEEP_CAP_FB_BLIT_PAUSE |
                                 APPLE_SLEEP_CAP_SMC_LID_WAKE |
                                 APPLE_SLEEP_CAP_PWRBTN_WAKE |
                                 APPLE_SLEEP_CAP_KB_WAKE |
                                 APPLE_SLEEP_CAP_PMGR_IDLE_GATING |
                                 APPLE_SLEEP_CAP_GED_IRQ_716 |
                                 APPLE_SLEEP_CAP_TETHERED_USB0_SAFE |
                                 APPLE_SLEEP_CAP_USB_WAKE |
                                 APPLE_SLEEP_CAP_WOWLAN_WAKE |
                                 APPLE_SLEEP_CAP_M4_DCP_SLEEP;
    plat.el2_display_on        = true;
    plat.el2_next_wake_reason  = APPLE_SLEEP_WAKE_LID_OPEN;
    plat.el2_next_residency_us = 3595000000ULL; /* ~59.9 min deep-WFI residency */
    plat.smc                   = &smc;
    plat.pep                   = &pep;
    plat.bl_mmio_display_pct   = 75u;

    apple_sleep_platform_ops_t ops = {
        .hvc_call                  = mock_sleep_hvc_call,
        .set_kbd_backlight_suspend = mock_sleep_set_kbd_bl,
        .set_dvfs_standby_floor    = mock_sleep_set_dvfs_floor,
        .get_display_bl            = mock_sleep_get_display_bl,
        .set_display_bl            = mock_sleep_set_display_bl,
        .ctx                       = &plat
    };

    apple_sleep_engine_t eng;
    assert(apple_sleep_init(&eng, &ops, NULL) == APPLE_SLEEP_OK);
    assert(eng.el2_supported && eng.el2_caps == plat.el2_caps);
    assert(plat.hvc_get_caps_calls == 1u);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE);
    /* Default policy omits legacy LID_STANDBY_EN and includes USB_XHCI | WOWLAN wakes */
    assert((eng.policy.flags & APPLE_SLEEP_POLICY_LID_STANDBY_EN) == 0u);
    assert((eng.policy.wake_mask & (APPLE_SLEEP_WAKE_USB_XHCI | APPLE_SLEEP_WAKE_WOWLAN)) ==
           (APPLE_SLEEP_WAKE_USB_XHCI | APPLE_SLEEP_WAKE_WOWLAN));

    /* Record active-mode discharge samples (~6200 mW active desktop on M2 Air) */
    apple_sleep_batt_sample_t batt_active = {
        .remaining_mah = 4500u,
        .remaining_mwh = 54000u,
        .voltage_mv    = 12000u,
        .current_ma    = -500,
        .rate_mw       = -6000,
        .ac_online     = false,
        .valid         = true
    };
    apple_sleep_record_power_sample(&eng, &batt_active);
    batt_active.rate_mw = -6800;
    apple_sleep_record_power_sample(&eng, &batt_active); /* (6000*3 + 6800 + 2)/4 = 6200 */

    /* Initial lid-open poll baseline */
    assert(apple_sleep_on_lid_poll(&eng, false, 1000ULL, &batt_active) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && !eng.lid_debounced_closed);

    /* Sub-debounce lid-close glitch (< 150 ms) MUST NOT enter standby */
    assert(apple_sleep_on_lid_poll(&eng, true, 2000ULL, &batt_active) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_lid_poll(&eng, true, 2100ULL, &batt_active) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE);
    assert(apple_sleep_on_lid_poll(&eng, false, 2120ULL, &batt_active) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && !eng.lid_pending_change);
    assert(plat.hvc_enter_calls == 0u);

    /* Sustained lid close (>= 150 ms debounce): records lid telemetry & fades kbd BL off,
     * WITHOUT prematurely entering EL2 DEEP_DRIPS before Windows LID0 -> MonitorOff -> Epoch! */
    assert(apple_sleep_on_lid_poll(&eng, true, 3000ULL, &batt_active) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE);
    assert(apple_sleep_on_lid_poll(&eng, true, 3150ULL, &batt_active) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE);
    assert(eng.lid_debounced_closed && eng.lid_close_count == 1u);
    assert(!apple_sleep_is_in_standby(&eng));
    assert(plat.hvc_enter_calls == 0u);
    assert(plat.el2_display_on && !eng.dvfs_clamped);

    /* Verify keyboard backlight already faded to 0 (saved=180) on lid close */
    uint8_t kbd_lvl = 0xFFu;
    assert(apple_smc_get_kbd_backlight(&smc, &kbd_lvl) == APPLE_SMC_OK && kbd_lvl == 0u);
    assert(smc.kbd_bl_suspended && smc.kbd_bl_saved_level == 180u);
    assert(plat.last_kbd_fade_ms == APPLE_SLEEP_DEFAULT_SLEEP_FADE_MS);

    /* Windows processes LID0 -> MonitorOff (DISPLAY_OFF) -> GUID_LOW_POWER_EPOCH (DEEP_DRIPS) */
    assert(apple_sleep_on_display_state(&eng, APPLE_DISPLAY_STATE_OFF, 3160ULL, &batt_active) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_DISPLAY_OFF);
    assert(!plat.el2_display_on && plat.hvc_disp_calls == 1u);
    assert(plat.hvc_enter_calls == 0u && !eng.dvfs_clamped);

    assert(apple_sleep_on_low_power_epoch(&eng, true, 3200ULL, &batt_active) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS);
    assert(apple_sleep_is_in_standby(&eng));
    assert(plat.hvc_enter_calls == 1u);
    assert(plat.el2_standby_level == APPLE_SLEEP_LEVEL_DEEP_DRIPS);
    assert(plat.el2_wake_mask == APPLE_SLEEP_WAKE_DEFAULT_MASK);
    assert(plat.bl_mmio_write_count == 0u); /* EL2 handled display blanking cleanly */

    uint32_t e_ps = 0u, p_ps = 0u;
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &e_ps) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &p_ps) == APPLE_DVFS_OK);
    assert(e_ps == pep.clusters[0].desc.min_pstate);
    assert(p_ps == pep.clusters[1].desc.min_pstate);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[0].desc, e_ps) == 600u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, p_ps) == 660u);

    /* Query EL2 status while in standby */
    plat.el2_lid_closed = true;
    apple_sleep_el2_status_t el2_st;
    assert(apple_sleep_query_el2_status(&eng, &el2_st));
    assert(el2_st.valid && el2_st.lid_closed &&
           el2_st.standby_level == APPLE_SLEEP_LEVEL_DEEP_DRIPS &&
           el2_st.deep_idle_residency_us == 3595000000ULL);
    assert(plat.hvc_query_calls == 1u);

    /* 1 hour later (3,600,000 ms), 50 mAh consumed @ 12.0V = 600 mWh -> exact 600 mW standby drain!
     * Wake via instant hardware SMC 0x72030000 lid-open notification */
    apple_sleep_batt_sample_t batt_wake = {
        .remaining_mah = 4450u,
        .remaining_mwh = 53400u,
        .voltage_mv    = 12000u,
        .current_ma    = -50,
        .rate_mw       = -600,
        .ac_online     = false,
        .valid         = true
    };
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030000u, 3603200ULL, &batt_wake) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE);
    assert(!apple_sleep_is_in_standby(&eng));
    assert(plat.hvc_exit_calls == 1u);
    assert(plat.el2_display_on && plat.hvc_disp_calls == 2u);

    /* Verify kbd backlight restored to 180 and T8112 E/P clusters boosted back to max turbo */
    assert(apple_smc_get_kbd_backlight(&smc, &kbd_lvl) == APPLE_SMC_OK && kbd_lvl == 180u);
    assert(!smc.kbd_bl_suspended);
    assert(plat.last_kbd_fade_ms == APPLE_SLEEP_DEFAULT_WAKE_FADE_MS);
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &e_ps) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &p_ps) == APPLE_DVFS_OK);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[0].desc, e_ps) == 2424u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, p_ps) == 3492u);

    /* Verify full telemetry counters & exact integer power math */
    apple_sleep_telemetry_t telem;
    apple_sleep_get_telemetry(&eng, &telem);
    assert(telem.state == APPLE_SLEEP_STATE_ACTIVE);
    assert(telem.drips_enter_count == 1u);
    assert(telem.lid_close_count == 1u);
    assert(telem.lid_open_count == 1u);
    assert(telem.entry_batt_mah == 4500u && telem.exit_batt_mah == 4450u);
    assert(telem.standby_duration_ms == 3600000ULL && telem.total_standby_ms == 3600000ULL);
    assert(telem.standby_avg_mw == 600u);
    assert(telem.active_avg_mw == 6200u);
    assert(telem.last_wake_reason == APPLE_SLEEP_WAKE_LID_OPEN);
    assert(telem.last_el2_residency_us == 3595000000ULL);
    assert(telem.total_el2_residency_us == 3595000000ULL);
    assert(telem.el2_supported && !telem.el2_fallback_active);
    assert(!telem.lid_closed && !telem.display_off && !telem.dvfs_clamped && !telem.kbd_bl_suspended);

    printf("[PASS] test_sleep_lid_close_drips_and_el2_hvc (0xC6000037 HVC, debounce, SMC 0x7201, kbd BL, T8112 P1/turbo, 600mW calc)\n");
}

static void test_sleep_modern_standby_epochs_and_display_states(void)
{
    mock_sleep_platform_t plat;
    memset(&plat, 0, sizeof(plat));
    plat.el2_supported         = true;
    plat.el2_caps              = APPLE_SLEEP_CAP_DEEP_WFI_RETENTION | APPLE_SLEEP_CAP_DISPLAY_BLANK;
    plat.el2_display_on        = true;
    plat.el2_next_wake_reason  = APPLE_SLEEP_WAKE_OS_EPOCH_EXIT;
    plat.el2_next_residency_us = 120000000ULL;

    apple_sleep_platform_ops_t ops = {
        .hvc_call                  = mock_sleep_hvc_call,
        .set_kbd_backlight_suspend = mock_sleep_set_kbd_bl,
        .set_dvfs_standby_floor    = mock_sleep_set_dvfs_floor,
        .get_display_bl            = mock_sleep_get_display_bl,
        .set_display_bl            = mock_sleep_set_display_bl,
        .ctx                       = &plat
    };

    apple_sleep_engine_t eng;
    assert(apple_sleep_init(&eng, &ops, NULL) == APPLE_SLEEP_OK);

    apple_sleep_batt_sample_t b0 = {
        .remaining_mah = 4000u, .remaining_mwh = 48000u, .voltage_mv = 12000u,
        .current_ma = -200, .rate_mw = -2400, .ac_online = false, .valid = true
    };
    apple_sleep_batt_sample_t b1 = {
        .remaining_mah = 3990u, .remaining_mwh = 47880u, .voltage_mv = 12000u,
        .current_ma = -50, .rate_mw = -600, .ac_online = false, .valid = true
    };

    /* 1. GUID_CONSOLE_DISPLAY_STATE = OFF -> DISPLAY_OFF (no DVFS clamp yet) */
    assert(apple_sleep_on_display_state(&eng, APPLE_DISPLAY_STATE_OFF, 1000ULL, &b0) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_DISPLAY_OFF);
    assert(!plat.el2_display_on && eng.kbd_bl_suspended && !eng.dvfs_clamped);
    assert(plat.hvc_enter_calls == 0u);

    /* 2. GUID_LOW_POWER_EPOCH = true (lid open) -> STANDBY_LIGHT
     *    Older EL2 without CAP_USB_WAKE / CAP_WOWLAN_WAKE safely strips USB/WoWLAN wake bits. */
    assert(apple_sleep_on_low_power_epoch(&eng, true, 2000ULL, &b0) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_LIGHT);
    assert(plat.el2_standby_level == APPLE_SLEEP_LEVEL_LIGHT_STANDBY);
    assert(plat.el2_wake_mask == (APPLE_SLEEP_WAKE_LID_OPEN | APPLE_SLEEP_WAKE_PWRBTN |
                                  APPLE_SLEEP_WAKE_KEYBOARD | APPLE_SLEEP_WAKE_AC_PLUG));
    assert(eng.dvfs_clamped && plat.dvfs_clamp_calls == 1u);
    assert(eng.light_standby_count == 1u && eng.drips_enter_count == 0u);

    /* 3. GUID_LOW_POWER_EPOCH = false while display still OFF -> dark-wake to DISPLAY_OFF */
    assert(apple_sleep_on_low_power_epoch(&eng, false, 122000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_DISPLAY_OFF);
    assert(!eng.dvfs_clamped && plat.dvfs_restore_calls == 1u);
    assert(!plat.el2_display_on); /* Display stays dark until OS turns display ON */
    assert(eng.standby_duration_ms == 120000ULL);
    /* 10 mAh * 12000 mV = 120000 uWh over 120 s (1/30 hr) -> 3600 mW */
    assert(eng.standby_avg_mw == 3600u);

    /* 4. GUID_CONSOLE_DISPLAY_STATE = ON -> ACTIVE */
    assert(apple_sleep_on_display_state(&eng, APPLE_DISPLAY_STATE_ON, 123000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE);
    assert(plat.el2_display_on && !eng.kbd_bl_suspended);

    /* 5a. Windows "Do Nothing on lid close" / clamshell mode:
     *     LIDSWITCH=0 records lid_close_count & suspends kbd BL, does NOT enter DEEP_DRIPS;
     *     LIDSWITCH=1 restores kbd BL cleanly while remaining ACTIVE. */
    uint32_t enter_before_lid = plat.hvc_enter_calls;
    assert(apple_sleep_on_os_lid_change(&eng, false, 150000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && eng.lid_debounced_closed);
    assert(eng.kbd_bl_suspended && !eng.dvfs_clamped && plat.hvc_enter_calls == enter_before_lid);
    assert(eng.lid_close_count == 1u && eng.drips_enter_count == 0u);

    assert(apple_sleep_on_os_lid_change(&eng, true, 160000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && !eng.lid_debounced_closed);
    assert(!eng.kbd_bl_suspended && eng.lid_open_count == 1u);

    /* 5b. Windows lid close -> MonitorOff -> GUID_LOW_POWER_EPOCH -> STANDBY_DRIPS */
    assert(apple_sleep_on_os_lid_change(&eng, false, 200000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && eng.lid_debounced_closed);
    assert(eng.lid_close_count == 2u && eng.drips_enter_count == 0u);
    assert(apple_sleep_on_display_state(&eng, APPLE_DISPLAY_STATE_OFF, 200100ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_DISPLAY_OFF);
    assert(apple_sleep_on_low_power_epoch(&eng, true, 200200ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS && eng.lid_debounced_closed);
    assert(eng.drips_enter_count == 1u);

    /* Display ON event while lid is physically closed MUST NOT wake internal screen */
    assert(apple_sleep_on_display_state(&eng, APPLE_DISPLAY_STATE_ON, 201000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS);

    /* OS lid switch open (true) wakes to ACTIVE */
    plat.el2_next_wake_reason = APPLE_SLEEP_WAKE_LID_OPEN;
    assert(apple_sleep_on_os_lid_change(&eng, true, 260000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && !eng.lid_debounced_closed);
    assert(eng.lid_open_count == 2u);

    /* 5c. Closing lid while ALREADY in STANDBY_LIGHT (low_power_epoch=true) upgrades to STANDBY_DRIPS */
    assert(apple_sleep_on_low_power_epoch(&eng, true, 270000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_LIGHT);
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030001u, 271000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS && eng.drips_enter_count == 2u);
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030000u, 275000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && !eng.lid_debounced_closed);
    assert(apple_sleep_on_low_power_epoch(&eng, false, 275100ULL, &b1) == APPLE_SLEEP_OK);

    /* 6. Policy toggle: disable EPOCH_STANDBY_EN -> low_power_epoch returns POLICY_OFF */
    apple_sleep_policy_t pol;
    apple_sleep_default_policy(&pol);
    pol.flags &= ~APPLE_SLEEP_POLICY_EPOCH_STANDBY_EN;
    assert(apple_sleep_set_policy(&eng, &pol) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_low_power_epoch(&eng, true, 300000ULL, &b1) == APPLE_SLEEP_ERR_POLICY_OFF);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE);

    /* Policy toggle: DEEP_ON_EPOCH enters STANDBY_DRIPS even with lid open */
    pol.flags |= APPLE_SLEEP_POLICY_EPOCH_STANDBY_EN | APPLE_SLEEP_POLICY_DEEP_ON_EPOCH;
    assert(apple_sleep_set_policy(&eng, &pol) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_low_power_epoch(&eng, true, 301000ULL, &b1) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS);
    assert(eng.drips_enter_count == 3u);

    printf("[PASS] test_sleep_modern_standby_epochs_and_display_states (DISPLAY_OFF, STANDBY_LIGHT, DRIPS, ACPI _LID polarity, policy)\n");
}

static void test_sleep_smccc_not_supported_fallback_and_races(void)
{
    /* 1. Older EL2 returning SMCCC_NOT_SUPPORTED (~0ULL) on EVERY HVC call */
    mock_sleep_platform_t plat;
    memset(&plat, 0, sizeof(plat));
    plat.el2_supported       = false; /* All HVCs return 0xFFFFFFFFFFFFFFFFULL */
    plat.bl_mmio_display_pct = 85u;

    apple_sleep_platform_ops_t ops = {
        .hvc_call                  = mock_sleep_hvc_call,
        .set_kbd_backlight_suspend = mock_sleep_set_kbd_bl,
        .set_dvfs_standby_floor    = mock_sleep_set_dvfs_floor,
        .get_display_bl            = mock_sleep_get_display_bl,
        .set_display_bl            = mock_sleep_set_display_bl,
        .ctx                       = &plat
    };

    apple_sleep_engine_t eng;
    assert(apple_sleep_init(&eng, &ops, NULL) == APPLE_SLEEP_OK);
    assert(!eng.el2_supported && eng.el2_caps == 0u);
    assert(apple_sleep_hvc_is_error(APPLE_SLEEP_SMCCC_NOT_SUPPORTED));
    assert(!apple_sleep_hvc_is_error(0ULL));

    apple_sleep_el2_status_t el2_st;
    assert(!apple_sleep_query_el2_status(&eng, &el2_st) && !el2_st.valid);

    apple_sleep_batt_sample_t b_in = {
        .remaining_mah = 3500u, .remaining_mwh = 0u, .voltage_mv = 11400u,
        .current_ma = -40, .rate_mw = -456, .ac_online = false, .valid = true
    };

    /* Lid close via SMC 0x72030001 + Windows GUID_LOW_POWER_EPOCH STILL clamps DVFS,
     * suspends kbd BL, and zeros BlMmio display cleanly on legacy SMCCC=-1 EL2! */
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030001u, 10000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && eng.lid_debounced_closed);
    assert(eng.kbd_bl_suspended && plat.kbd_suspend_calls == 1u && !eng.dvfs_clamped);
    assert(apple_sleep_on_low_power_epoch(&eng, true, 10100ULL, &b_in) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS);
    assert(eng.el2_fallback_active && !eng.el2_standby_entered);
    assert(eng.dvfs_clamped && plat.dvfs_clamp_calls == 1u);
    assert(eng.kbd_bl_suspended && plat.kbd_suspend_calls == 1u);
    assert(eng.display_blanked && plat.bl_mmio_display_pct == 0u && plat.bl_mmio_write_count == 1u);
    assert(eng.drips_enter_count == 1u && eng.lid_close_count == 1u);

    /* Record instantaneous standby power sample (short standby with 0 mAh delta fallback) */
    apple_sleep_record_power_sample(&eng, &b_in);

    /* 2. Double lid-close race (poll + SMC 0x7203/0x7201 + OS lid=0) MUST be strictly idempotent! */
    assert(apple_sleep_on_lid_poll(&eng, true, 10500ULL, &b_in) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72010001u, 10600ULL, &b_in) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_os_lid_change(&eng, false, 10700ULL, &b_in) == APPLE_SLEEP_OK);
    assert(eng.drips_enter_count == 1u && eng.lid_close_count == 1u);
    assert(plat.dvfs_clamp_calls == 1u && plat.kbd_suspend_calls == 1u && plat.bl_mmio_write_count == 1u);

    /* Wake on lid open -> restores BlMmio display brightness to exact 85%, releases DVFS & kbd BL */
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030000u, 25000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE);
    assert(plat.bl_mmio_display_pct == 85u && plat.bl_mmio_write_count == 2u);
    assert(!eng.dvfs_clamped && plat.dvfs_restore_calls == 1u);
    assert(!eng.kbd_bl_suspended && plat.kbd_resume_calls == 1u);
    assert(eng.standby_avg_mw == 456u); /* Instantaneous sample fallback on 0 mAh delta */
    assert(apple_sleep_on_low_power_epoch(&eng, false, 25050ULL, &b_in) == APPLE_SLEEP_OK);

    /* Double wake while already ACTIVE is a clean no-op */
    assert(apple_sleep_trigger_wake(&eng, APPLE_SLEEP_WAKE_PWRBTN, 25100ULL, &b_in) == APPLE_SLEEP_OK);
    assert(plat.dvfs_restore_calls == 1u && plat.kbd_resume_calls == 1u);

    /* 3. AC plug wake tests:
     * 3a. Lid open in STANDBY_LIGHT -> AC plug (0 -> 1) triggers full wake to ACTIVE */
    assert(apple_sleep_on_ac_change(&eng, false, 30000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_low_power_epoch(&eng, true, 31000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_LIGHT);
    apple_sleep_batt_sample_t b_ac = b_in;
    b_ac.ac_online = true;
    assert(apple_sleep_on_ac_change(&eng, true, 35000ULL, &b_ac) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE);
    assert(eng.last_wake_reason == APPLE_SLEEP_WAKE_AC_PLUG);
    assert(apple_sleep_on_low_power_epoch(&eng, false, 35100ULL, &b_ac) == APPLE_SLEEP_OK);

    /* 3b. Lid closed in STANDBY_DRIPS -> AC plug (0 -> 1) dark-wakes to DISPLAY_OFF (panel stays off) */
    assert(apple_sleep_on_ac_change(&eng, false, 40000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030001u, 41000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_low_power_epoch(&eng, true, 41100ULL, &b_in) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS);
    assert(apple_sleep_on_ac_change(&eng, true, 45000ULL, &b_ac) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_DISPLAY_OFF);
    assert(eng.last_wake_reason == APPLE_SLEEP_WAKE_AC_PLUG);
    assert(!eng.dvfs_clamped && eng.display_blanked);

    /* 3c. With WAKE_AC_PLUG cleared, AC plug leaves STANDBY_DRIPS undisturbed */
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030000u, 46000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_low_power_epoch(&eng, false, 46100ULL, &b_in) == APPLE_SLEEP_OK);
    apple_sleep_policy_t no_ac_pol;
    apple_sleep_default_policy(&no_ac_pol);
    no_ac_pol.wake_mask &= ~APPLE_SLEEP_WAKE_AC_PLUG;
    assert(apple_sleep_set_policy(&eng, &no_ac_pol) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_ac_change(&eng, false, 47000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030001u, 48000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_low_power_epoch(&eng, true, 48100ULL, &b_in) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS);
    assert(apple_sleep_on_ac_change(&eng, true, 49000ULL, &b_ac) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS);

    /* 4. Re-entrant wake DURING ENTER_STANDBY transition (driven by GUID_LOW_POWER_EPOCH)! */
    mock_sleep_platform_t rplat;
    memset(&rplat, 0, sizeof(rplat));
    rplat.el2_supported         = true;
    rplat.el2_caps              = APPLE_SLEEP_CAP_DEEP_WFI_RETENTION | APPLE_SLEEP_CAP_DISPLAY_BLANK;
    rplat.el2_display_on        = true;
    rplat.el2_next_wake_reason  = APPLE_SLEEP_WAKE_LID_OPEN;
    rplat.el2_next_residency_us = 1000ULL;

    apple_sleep_platform_ops_t rops = ops;
    rops.ctx = &rplat;

    apple_sleep_engine_t reng;
    assert(apple_sleep_init(&reng, &rops, NULL) == APPLE_SLEEP_OK);
    rplat.reentrant_eng      = &reng;
    rplat.reentrant_smc_note = 0x72030000u; /* Lid opens mid-ENTER_STANDBY! */
    rplat.reentrant_time_ms  = 50005ULL;

    assert(apple_sleep_on_smc_lid_event(&reng, 0x72030001u, 50000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(reng.state == APPLE_SLEEP_STATE_ACTIVE && !rplat.reentrant_fired);
    assert(apple_sleep_on_low_power_epoch(&reng, true, 50002ULL, &b_in) == APPLE_SLEEP_OK);
    assert(rplat.reentrant_fired);
    /* Engine MUST have finished entry, drained pending wake, and cleanly reached ACTIVE */
    assert(reng.state == APPLE_SLEEP_STATE_ACTIVE);
    assert(!reng.lid_debounced_closed && !reng.dvfs_clamped &&
           !reng.display_blanked && !reng.kbd_bl_suspended && !reng.in_transition);
    assert(reng.last_wake_reason == APPLE_SLEEP_WAKE_LID_OPEN);
    assert(rplat.hvc_enter_calls == 1u && rplat.hvc_exit_calls == 1u);

    /* 5. Explicit legacy opt-in APPLE_SLEEP_POLICY_LID_STANDBY_EN still enters immediately */
    apple_sleep_policy_t leg_pol;
    apple_sleep_default_policy(&leg_pol);
    leg_pol.flags |= APPLE_SLEEP_POLICY_LID_STANDBY_EN;
    assert(apple_sleep_set_policy(&reng, &leg_pol) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_smc_lid_event(&reng, 0x72030001u, 60000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(reng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS && reng.lid_debounced_closed);
    assert(apple_sleep_on_smc_lid_event(&reng, 0x72030000u, 61000ULL, &b_in) == APPLE_SLEEP_OK);
    assert(reng.state == APPLE_SLEEP_STATE_ACTIVE && !reng.lid_debounced_closed);

    printf("[PASS] test_sleep_smccc_not_supported_fallback_and_races (SMCCC=-1 fallback, BlMmio restore, double-close, AC wake, re-entrant wake)\n");
}

static void test_touchid_pwrbtn_0x7201_bhld_and_0x7203_lid(void)
{
    /* Verify frozen EL2 HVC OP 5 contract */
    assert(HV_WIN_HVC_SLEEP_CTRL == 0xC6000037ULL);
    assert(APPLE_SLEEP_HVC_OP_PULSE_PWRBTN == 5u);
    assert(APPLE_SLEEP_OP_PULSE_PWRBTN == 5u);

    mock_smc_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    mock_smc_set_u32(&hw, APPLE_SMC_KEY_NKEY, 320u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_NTAP, 0u);
    mock_smc_set_u32(&hw, APPLE_SMC_KEY_BHLD, 0u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_MSLD, 0u);

    apple_smc_transport_ops_t smc_ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = mock_smc_on_note,
        .ctx             = &hw
    };

    apple_smc_dev_t smc;
    assert(apple_smc_init(&smc, &smc_ops) == APPLE_SMC_OK);

    /* Enable SMC async notifications (NTAP = 1) */
    assert(apple_smc_enable_notifications(&smc) == APPLE_SMC_OK);
    mock_smc_entry_t *ntap_e = mock_smc_find(&hw, APPLE_SMC_KEY_NTAP);
    assert(ntap_e != NULL && ntap_e->data[0] == 1u);

    /* Verify notification decoders distinguish 0x720106xx (BTN_TOUCHID), 0x7203xxxx (LID),
     * and legacy 0x720100xx (LID) without cross-contamination. */
    bool lid_closed = false;
    uint8_t btn_sub = 0u;
    bool btn_pressed = false;

    assert(!apple_smc_decode_lid_notification(0x72010601u, &lid_closed));
    assert(apple_smc_decode_btn_notification(0x72010601u, &btn_sub, &btn_pressed));
    assert(btn_sub == APPLE_SMC_BTN_TOUCHID && btn_pressed);

    assert(!apple_smc_decode_lid_notification(0x72010600u, &lid_closed));
    assert(apple_smc_decode_btn_notification(0x72010600u, &btn_sub, &btn_pressed));
    assert(btn_sub == APPLE_SMC_BTN_TOUCHID && !btn_pressed);

    assert(apple_smc_decode_lid_notification(0x72030001u, &lid_closed) && lid_closed);
    assert(!apple_smc_decode_btn_notification(0x72030001u, &btn_sub, &btn_pressed));

    assert(apple_smc_decode_lid_notification(0x72030000u, &lid_closed) && !lid_closed);
    assert(apple_smc_decode_lid_notification(0x72010001u, &lid_closed) && lid_closed);
    assert(apple_smc_decode_lid_notification(0x72010000u, &lid_closed) && !lid_closed);

    /* Initialize SleepEngine with EL2 OP 5 mock */
    mock_sleep_platform_t plat;
    memset(&plat, 0, sizeof(plat));
    plat.el2_supported  = true;
    plat.el2_caps       = APPLE_SLEEP_CAP_PWRBTN_WAKE | APPLE_SLEEP_CAP_GED_IRQ_716 |
                          APPLE_SLEEP_CAP_DISPLAY_BLANK;
    plat.el2_display_on = true;

    apple_sleep_platform_ops_t sleep_ops = {
        .hvc_call                  = mock_sleep_hvc_call,
        .set_kbd_backlight_suspend = mock_sleep_set_kbd_bl,
        .set_dvfs_standby_floor    = mock_sleep_set_dvfs_floor,
        .get_display_bl            = mock_sleep_get_display_bl,
        .set_display_bl            = mock_sleep_set_display_bl,
        .ctx                       = &plat
    };
    apple_sleep_engine_t eng;
    assert(apple_sleep_init(&eng, &sleep_ops, NULL) == APPLE_SLEEP_OK);

    /* 1. Async 0x72010601 press drained via SMC mailbox MUST NOT corrupt lid state */
    mock_smc_push_rx(&hw, APPLE_SMC_ENDPOINT,
                     (uint64_t)APPLE_SMC_CMD_NOTIFICATION | ((uint64_t)0x72010601u << 32));
    uint32_t drained = 0u;
    assert(apple_smc_drain_notifications(&smc, &drained) == APPLE_SMC_OK && drained == 1u);
    assert(!smc.lid_valid && !smc.lid_closed);
    assert(smc.pwrbtn_valid && smc.pwrbtn_pressed && smc.pwrbtn_press_count == 1u);

    /* Touch ID edge tracker: 0x72010601 triggers ONE OP 5 pulse (X0=0xC6000037, X1=5, X2=0, X3=0) */
    apple_smc_pwrbtn_t pb;
    apple_smc_pwrbtn_init(&pb, true, APPLE_SMC_PWRBTN_DEFAULT_DEBOUNCE_MS);
    assert(apple_smc_pwrbtn_on_notification(&pb, 0x72010601u, 1000ULL));
    assert(apple_sleep_pulse_pwrbtn(&eng) == APPLE_SLEEP_OK);
    assert(plat.hvc_pulse_pwrbtn_calls == 1u);
    assert(plat.last_pwrbtn_arg1 == 0ULL && plat.last_pwrbtn_arg2 == 0ULL);
    assert(eng.pwrbtn_pulse_count == 1u && !eng.pwrbtn_hvc_unsupported);

    /* Sustained hold (0x72010601 repeated or bHLD=1 polls) MUST produce ZERO extra pulses */
    assert(!apple_smc_pwrbtn_on_notification(&pb, 0x72010601u, 1250ULL));
    mock_smc_set_u32(&hw, APPLE_SMC_KEY_BHLD, 1u);
    for (uint32_t t = 0u; t < 10u; t++) {
        bool held = false;
        assert(apple_smc_read_pwrbtn_held(&smc, &held) == APPLE_SMC_OK && held);
        assert(!apple_smc_pwrbtn_update(&pb, held, 1500ULL + (uint64_t)t * 250ULL));
    }
    assert(pb.pulse_count == 1u && plat.hvc_pulse_pwrbtn_calls == 1u);

    /* Release (0x72010600) + rapid contact bounce within 300 ms -> debounced */
    assert(!apple_smc_pwrbtn_on_notification(&pb, 0x72010600u, 1100ULL));
    assert(!apple_smc_pwrbtn_on_notification(&pb, 0x72010601u, 1150ULL));
    assert(pb.debounced_count == 1u && pb.pulse_count == 1u);

    /* Release via bHLD=0 (bit 0 clear even if upper bits set), then fresh press after debounce -> 2nd pulse */
    mock_smc_set_u32(&hw, APPLE_SMC_KEY_BHLD, 0x00000002u); /* bit 0 == 0 */
    bool held_now = true;
    assert(apple_smc_read_pwrbtn_held(&smc, &held_now) == APPLE_SMC_OK && !held_now);
    assert(!apple_smc_pwrbtn_update(&pb, held_now, 5000ULL));

    mock_smc_set_u32(&hw, APPLE_SMC_KEY_BHLD, 0x00000001u); /* bit 0 == 1 -> 0->1 edge! */
    assert(apple_smc_read_pwrbtn_held(&smc, &held_now) == APPLE_SMC_OK && held_now);
    assert(apple_smc_pwrbtn_update(&pb, held_now, 5250ULL));
    assert(apple_sleep_pulse_pwrbtn(&eng) == APPLE_SLEEP_OK);
    assert(pb.pulse_count == 2u && eng.pwrbtn_pulse_count == 2u && plat.hvc_pulse_pwrbtn_calls == 2u);

    /* Boot/resume held baseline seed MUST NOT emit a spurious press pulse */
    apple_smc_pwrbtn_t pb_boot;
    apple_smc_pwrbtn_init(&pb_boot, true, 300u);
    apple_smc_pwrbtn_seed_baseline(&pb_boot, true);
    assert(!apple_smc_pwrbtn_update(&pb_boot, true, 1000ULL));
    assert(pb_boot.pulse_count == 0u);

    /* Registry disable switch (TouchIdPowerButton = 0) suppresses all pulses */
    apple_smc_pwrbtn_t pb_off;
    apple_smc_pwrbtn_init(&pb_off, false, 300u);
    assert(!apple_smc_pwrbtn_on_notification(&pb_off, 0x72010601u, 1000ULL));
    assert(!apple_smc_pwrbtn_update(&pb_off, false, 1500ULL));
    assert(!apple_smc_pwrbtn_update(&pb_off, true, 2000ULL));
    assert(pb_off.pulse_count == 0u);

    /* 2. Real Apple Silicon SMC_EV_LID (0x72030001 / 0x72030000) + non-lid 0x72010601 guard */
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72010601u, 6000ULL, NULL) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && !eng.lid_debounced_closed);

    mock_smc_push_rx(&hw, APPLE_SMC_ENDPOINT,
                     (uint64_t)APPLE_SMC_CMD_NOTIFICATION | ((uint64_t)0x72030001u << 32));
    assert(apple_smc_drain_notifications(&smc, &drained) == APPLE_SMC_OK && drained == 1u);
    assert(smc.lid_valid && smc.lid_closed);

    /* 0x72030001 lid close records telemetry & fades kbd BL off WITHOUT premature DEEP_DRIPS;
     * Windows GUID_LOW_POWER_EPOCH enters DEEP_DRIPS; 0x72030000 lid open immediately calls EXIT_STANDBY! */
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030001u, 7000ULL, NULL) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && eng.lid_debounced_closed);
    assert(eng.lid_close_count == 1u && eng.kbd_bl_suspended && plat.hvc_enter_calls == 0u);

    assert(apple_sleep_on_low_power_epoch(&eng, true, 7100ULL, NULL) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_DRIPS && plat.hvc_enter_calls == 1u);

    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030000u, 8000ULL, NULL) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && !eng.lid_debounced_closed);
    assert(!eng.kbd_bl_suspended && plat.hvc_exit_calls == 1u);

    /* Even if already in STANDBY_LIGHT with lid marked open, 0x72030000 lid open wakes immediately */
    assert(apple_sleep_on_low_power_epoch(&eng, false, 8050ULL, NULL) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_low_power_epoch(&eng, true, 8100ULL, NULL) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_STANDBY_LIGHT && plat.hvc_enter_calls == 2u);
    assert(apple_sleep_on_smc_lid_event(&eng, 0x72030000u, 8200ULL, NULL) == APPLE_SLEEP_OK);
    assert(eng.state == APPLE_SLEEP_STATE_ACTIVE && plat.hvc_exit_calls == 2u);

    /* 3. Graceful tolerance when older m1n1 lacks OP 5 (SMCCC_NOT_SUPPORTED = -1) */
    plat.fail_pulse_pwrbtn = true;
    assert(apple_sleep_pulse_pwrbtn(&eng) == APPLE_SLEEP_OK);
    assert(eng.pwrbtn_hvc_unsupported && eng.el2_fallback_active);
    assert(eng.pwrbtn_pulse_count == 2u); /* Unchanged on SMCCC_NOT_SUPPORTED */

    /* Absent bHLD/NTAP keys cache absent flags cleanly */
    mock_smc_hw_t hw_no_btn;
    memset(&hw_no_btn, 0, sizeof(hw_no_btn));
    mock_smc_set_u32(&hw_no_btn, APPLE_SMC_KEY_NKEY, 100u);
    apple_smc_transport_ops_t no_btn_ops = smc_ops;
    no_btn_ops.ctx = &hw_no_btn;
    apple_smc_dev_t smc_no_btn;
    assert(apple_smc_init(&smc_no_btn, &no_btn_ops) == APPLE_SMC_OK);
    assert(apple_smc_enable_notifications(&smc_no_btn) == APPLE_SMC_ERR_KEY_NOT_FND);
    assert(smc_no_btn.ntap_absent);
    assert(apple_smc_read_pwrbtn_held(&smc_no_btn, &held_now) == APPLE_SMC_ERR_KEY_NOT_FND);
    assert(smc_no_btn.bhld_absent);

    printf("[PASS] test_touchid_pwrbtn_0x7201_bhld_and_0x7203_lid (0x72010601/bHLD -> OP5, 0x7203 lid, debounce, SMCCC=-1)\n");
}

static void test_charge_limit_80_hysteresis_magsafe_aclc_and_failsafe(void)
{
    /* Verify frozen IOCTL codes & struct layouts byte-for-byte */
    assert(IOCTL_APPLE_POWER_SET_CHARGE_LIMIT == 0x0022201Cu);
    assert(IOCTL_APPLE_POWER_GET_CHARGE_LIMIT == 0x00222020u);
    assert(IOCTL_APPLE_POWER_SET_MAGSAFE_LED  == 0x00222024u);
    assert(sizeof(APPLE_POWER_CHARGE_LIMIT_REQ)    == 16u);
    assert(sizeof(APPLE_POWER_CHARGE_LIMIT_STATUS) == 32u);
    assert(sizeof(APPLE_POWER_MAGSAFE_LED_REQ)     == 8u);

    mock_smc_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    mock_smc_set_u32(&hw, APPLE_SMC_KEY_NKEY, 350u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_CH0C, 0x00u);
    mock_smc_set_u8(&hw, APPLE_SMC_KEY_ACLC, 0x00u);

    apple_smc_transport_ops_t ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = mock_smc_on_note,
        .ctx             = &hw
    };

    apple_smc_dev_t smc;
    assert(apple_smc_init(&smc, &ops) == APPLE_SMC_OK);

    apple_charge_limit_t clim;
    apple_charge_limit_init(&clim);
    assert(clim.limit_pct == 0u && clim.hysteresis_pct == 5u &&
           clim.flags == APPLE_POWER_CLIM_FLAG_SYNC_MAGSAFE_LED);

    /* Probe hardware CH0C/ACLC -> MagSafe 3 LED supported */
    apple_charge_limit_probe_hw(&clim, &smc);
    assert(clim.aclc_probed && clim.aclc_supported && clim.aclc_raw == 0x00u);

    /* Invalid limits (1..49, > 100) MUST be rejected */
    assert(apple_charge_limit_configure(&clim, &smc, 1u, 5u, 1u) == APPLE_SMC_ERR_INVALID_ARG);
    assert(apple_charge_limit_configure(&clim, &smc, 49u, 5u, 1u) == APPLE_SMC_ERR_INVALID_ARG);
    assert(apple_charge_limit_configure(&clim, &smc, 101u, 5u, 1u) == APPLE_SMC_ERR_INVALID_ARG);
    assert(clim.limit_pct == 0u);

    /* Hysteresis clamping: 0 -> default 5, 50 -> clamped 20 */
    assert(apple_charge_limit_configure(&clim, &smc, 80u, 50u, 1u) == APPLE_SMC_OK);
    assert(clim.hysteresis_pct == 20u);
    assert(apple_charge_limit_configure(&clim, &smc, 80u, 0u, APPLE_POWER_CLIM_FLAG_SYNC_MAGSAFE_LED) == APPLE_SMC_OK);
    assert(clim.limit_pct == 80u && clim.hysteresis_pct == 5u);

    mock_smc_entry_t *ch0c_e = mock_smc_find(&hw, APPLE_SMC_KEY_CH0C);
    mock_smc_entry_t *aclc_e = mock_smc_find(&hw, APPLE_SMC_KEY_ACLC);
    assert(ch0c_e != NULL && aclc_e != NULL);

    /* 1. Charging up below 80% on AC: CH0C stays 0x00, ACLC stays 0x00 (auto) */
    assert(apple_charge_limit_update(&clim, &smc, true, 70u) == APPLE_SMC_OK);
    assert(!clim.inhibiting && ch0c_e->data[0] == 0x00u && aclc_e->data[0] == 0x00u);
    assert(apple_charge_limit_update(&clim, &smc, true, 79u) == APPLE_SMC_OK);
    assert(!clim.inhibiting && ch0c_e->data[0] == 0x00u && aclc_e->data[0] == 0x00u);

    /* 2. Reaches 80% on AC: CH0C=0x01 (inhibit) + ACLC=0x02 (green MagSafe 3 LED!) */
    assert(apple_charge_limit_update(&clim, &smc, true, 80u) == APPLE_SMC_OK);
    assert(clim.inhibiting && clim.ch0c_modified && clim.aclc_modified);
    assert(ch0c_e->data[0] == 0x01u && clim.ch0c_raw == 0x01u);
    assert(aclc_e->data[0] == APPLE_POWER_MAGSAFE_LED_GREEN && clim.aclc_raw == 0x02u);

    /* 3. Deadband hysteresis (78%, 76% > 75%): MUST stay inhibited & green (no oscillation) */
    assert(apple_charge_limit_update(&clim, &smc, true, 78u) == APPLE_SMC_OK);
    assert(clim.inhibiting && ch0c_e->data[0] == 0x01u && aclc_e->data[0] == 0x02u);
    assert(apple_charge_limit_update(&clim, &smc, true, 76u) == APPLE_SMC_OK);
    assert(clim.inhibiting && ch0c_e->data[0] == 0x01u && aclc_e->data[0] == 0x02u);

    /* 4. Drops to 75% (limit - hysteresis): clears CH0C=0x00 and restores ACLC=0x00 (auto) */
    assert(apple_charge_limit_update(&clim, &smc, true, 75u) == APPLE_SMC_OK);
    assert(!clim.inhibiting && !clim.ch0c_modified && !clim.aclc_modified);
    assert(ch0c_e->data[0] == 0x00u && aclc_e->data[0] == 0x00u);

    /* 5. Climbs to 77% in deadband: stays charging until reaching >= 80% */
    assert(apple_charge_limit_update(&clim, &smc, true, 77u) == APPLE_SMC_OK);
    assert(!clim.inhibiting && ch0c_e->data[0] == 0x00u && aclc_e->data[0] == 0x00u);

    /* 6. Reaches 82% on AC -> inhibits; unplugging AC immediately clears CH0C=0x00 & ACLC=0x00 */
    assert(apple_charge_limit_update(&clim, &smc, true, 82u) == APPLE_SMC_OK);
    assert(clim.inhibiting && ch0c_e->data[0] == 0x01u && aclc_e->data[0] == 0x02u);
    assert(apple_charge_limit_update(&clim, &smc, false, 82u) == APPLE_SMC_OK);
    assert(!clim.inhibiting && ch0c_e->data[0] == 0x00u && aclc_e->data[0] == 0x00u);

    /* 7. CRITICAL SAFETY INVARIANT: fail-safe restore on unload / D0Exit / ReleaseHardware! */
    assert(apple_charge_limit_update(&clim, &smc, true, 85u) == APPLE_SMC_OK);
    assert(clim.inhibiting && ch0c_e->data[0] == 0x01u && aclc_e->data[0] == 0x02u);
    assert(apple_charge_limit_failsafe_restore(&clim, &smc) == APPLE_SMC_OK);
    assert(!clim.inhibiting && !clim.ch0c_modified && !clim.aclc_modified);
    assert(ch0c_e->data[0] == 0x00u && aclc_e->data[0] == 0x00u);
    assert(clim.limit_pct == 80u); /* Policy preserved across D0Exit -> D0Entry resume! */

    /* 8. Disabling limit (limit_pct = 0) IMMEDIATELY clears CH0C=0x00 & ACLC=0x00 */
    assert(apple_charge_limit_update(&clim, &smc, true, 85u) == APPLE_SMC_OK);
    assert(ch0c_e->data[0] == 0x01u && aclc_e->data[0] == 0x02u);
    assert(apple_charge_limit_configure(&clim, &smc, 0u, 0u, 1u) == APPLE_SMC_OK);
    assert(!clim.inhibiting && ch0c_e->data[0] == 0x00u && aclc_e->data[0] == 0x00u);

    /* 9. Manual MagSafe 3 LED modes (amber/error_blink/invalid) + fail-safe restore to auto */
    assert(apple_charge_limit_set_magsafe_led(&clim, &smc, APPLE_POWER_MAGSAFE_LED_AMBER) == APPLE_SMC_OK);
    assert(aclc_e->data[0] == 0x03u && clim.aclc_manual && clim.aclc_modified);
    /* Periodic update while limit=0 preserves manual LED */
    assert(apple_charge_limit_update(&clim, &smc, true, 50u) == APPLE_SMC_OK);
    assert(aclc_e->data[0] == 0x03u);
    assert(apple_charge_limit_set_magsafe_led(&clim, &smc, APPLE_POWER_MAGSAFE_LED_ERROR_BLINK) == APPLE_SMC_OK);
    assert(aclc_e->data[0] == 0x04u);
    assert(apple_charge_limit_set_magsafe_led(&clim, &smc, 5u) == APPLE_SMC_ERR_INVALID_ARG);
    assert(apple_charge_limit_failsafe_restore(&clim, &smc) == APPLE_SMC_OK);
    assert(aclc_e->data[0] == 0x00u && !clim.aclc_manual && !clim.aclc_modified);

    /* 10. Graceful degradation on Macs without MagSafe 3 (ACLC absent -> 0xFF, CH0C still works!) */
    mock_smc_hw_t hw_no_aclc;
    memset(&hw_no_aclc, 0, sizeof(hw_no_aclc));
    mock_smc_set_u32(&hw_no_aclc, APPLE_SMC_KEY_NKEY, 200u);
    mock_smc_set_u8(&hw_no_aclc, APPLE_SMC_KEY_CH0C, 0x00u);
    apple_smc_transport_ops_t no_aclc_ops = ops;
    no_aclc_ops.ctx = &hw_no_aclc;
    apple_smc_dev_t smc_no_aclc;
    assert(apple_smc_init(&smc_no_aclc, &no_aclc_ops) == APPLE_SMC_OK);

    apple_charge_limit_t clim2;
    apple_charge_limit_init(&clim2);
    apple_charge_limit_probe_hw(&clim2, &smc_no_aclc);
    assert(clim2.aclc_probed && !clim2.aclc_supported && clim2.aclc_raw == 0xFFu);
    assert(apple_charge_limit_configure(&clim2, &smc_no_aclc, 80u, 5u, 1u) == APPLE_SMC_OK);
    assert(apple_charge_limit_update(&clim2, &smc_no_aclc, true, 85u) == APPLE_SMC_OK);
    assert(clim2.inhibiting && clim2.ch0c_raw == 0x01u && clim2.aclc_raw == 0xFFu);
    assert(apple_charge_limit_set_magsafe_led(&clim2, &smc_no_aclc, 2u) == APPLE_SMC_ERR_KEY_NOT_FND);
    assert(apple_charge_limit_failsafe_restore(&clim2, &smc_no_aclc) == APPLE_SMC_OK);
    assert(!clim2.inhibiting && clim2.ch0c_raw == 0x00u && clim2.aclc_raw == 0xFFu);

    /* 11. Tahoe/Sequoia Apple Silicon SMC 4-byte CHTE fallback when CH0C is absent */
    mock_smc_hw_t hw_chte;
    memset(&hw_chte, 0, sizeof(hw_chte));
    mock_smc_set_u32(&hw_chte, APPLE_SMC_KEY_NKEY, 200u);
    mock_smc_set_u32(&hw_chte, APPLE_SMC_KEY_CHTE, 0u);
    apple_smc_transport_ops_t chte_ops = ops;
    chte_ops.ctx = &hw_chte;
    apple_smc_dev_t smc_chte;
    assert(apple_smc_init(&smc_chte, &chte_ops) == APPLE_SMC_OK);

    apple_charge_limit_t clim3;
    apple_charge_limit_init(&clim3);
    apple_charge_limit_probe_hw(&clim3, &smc_chte);
    assert(clim3.chte_mode && clim3.ch0c_raw == 0x00u);
    assert(apple_charge_limit_configure(&clim3, &smc_chte, 80u, 5u, 1u) == APPLE_SMC_OK);
    assert(apple_charge_limit_update(&clim3, &smc_chte, true, 85u) == APPLE_SMC_OK);
    mock_smc_entry_t *chte_e = mock_smc_find(&hw_chte, APPLE_SMC_KEY_CHTE);
    assert(chte_e != NULL && chte_e->data[0] == 0x01u && clim3.inhibiting && clim3.ch0c_raw == 0x01u);
    assert(apple_charge_limit_failsafe_restore(&clim3, &smc_chte) == APPLE_SMC_OK);
    assert(chte_e->data[0] == 0x00u && !clim3.inhibiting && clim3.ch0c_raw == 0x00u);

    printf("[PASS] test_charge_limit_80_hysteresis_magsafe_aclc_and_failsafe (CH0C/CHTE 80/75%% hyst, ACLC green/auto/0xFF, fail-safe unload, IOCTL ABI)\n");
}

static void test_kbd_auto_backlight_manual_f5_f6_yield(void)
{
    apple_kbd_auto_bl_t bl;
    apple_kbd_auto_bl_init(&bl, true);
    assert(bl.auto_enabled && !bl.last_written_valid && bl.manual_yield_count == 0u);

    /* Simulated EL2 0xF4008004 (BLKB) register */
    uint32_t el2_kbd_reg = 128u;

    /* Before first auto write, check_yield MUST NOT spuriously disable auto-backlight */
    assert(!apple_kbd_auto_bl_check_yield(&bl, el2_kbd_reg));
    assert(bl.auto_enabled);

    /* Auto-backlight computes level from ALS (50 lux -> 150) and writes EL2 0xF4008004 */
    uint8_t auto_lvl = apple_smc_compute_auto_kbd_level(50u);
    assert(auto_lvl == 150u);
    el2_kbd_reg = auto_lvl;
    apple_kbd_auto_bl_record_write(&bl, auto_lvl);
    assert(bl.last_written_valid && bl.last_written_level == 150u);

    /* Unchanged EL2 register + invalid 0xFFFFFFFF read MUST NOT yield */
    assert(!apple_kbd_auto_bl_check_yield(&bl, el2_kbd_reg));
    assert(!apple_kbd_auto_bl_check_yield(&bl, 0xFFFFFFFFu));
    assert(bl.auto_enabled && bl.manual_yield_count == 0u);

    /* User manually presses F6 via AppleInput -> 0xF4008004 jumps 150 -> 176 */
    el2_kbd_reg = 176u;
    assert(apple_kbd_auto_bl_check_yield(&bl, el2_kbd_reg));
    assert(!bl.auto_enabled && !bl.last_written_valid && bl.manual_yield_count == 1u);

    /* While yielded, ALS changes MUST NOT overwrite user's manual F6 level */
    assert(!apple_kbd_auto_bl_check_yield(&bl, el2_kbd_reg));
    assert(!bl.auto_enabled && el2_kbd_reg == 176u);

    /* Re-enabling via IOCTL_APPLE_POWER_SET_BACKLIGHT (ENABLE_AUTO) resumes cleanly */
    apple_kbd_auto_bl_set_enabled(&bl, true);
    assert(bl.auto_enabled && !bl.last_written_valid);
    assert(!apple_kbd_auto_bl_check_yield(&bl, el2_kbd_reg)); /* No false yield before first write */

    uint8_t dark_lvl = apple_smc_compute_auto_kbd_level(0u);
    assert(dark_lvl == 255u);
    el2_kbd_reg = dark_lvl;
    apple_kbd_auto_bl_record_write(&bl, dark_lvl);
    assert(!apple_kbd_auto_bl_check_yield(&bl, el2_kbd_reg));

    /* User manually presses F5 via AppleInput -> 0xF4008004 drops 255 -> 230 -> yields again */
    el2_kbd_reg = 230u;
    assert(apple_kbd_auto_bl_check_yield(&bl, el2_kbd_reg));
    assert(!bl.auto_enabled && bl.manual_yield_count == 2u);

    printf("[PASS] test_kbd_auto_backlight_manual_f5_f6_yield (EL2 0xF4008004 F5/F6 detect, auto-yield, IOCTL re-enable)\n");
}

static void test_dvfs_t8112_3492_and_el2_cppc_coexistence(void)
{
    /* 1. Verify T8112 PCPU exact OPP table P1..P17 (including P15=3324, P16=3408, P17=3492 MHz) */
    const apple_soc_dvfs_profile_t *prof = apple_dvfs_get_soc_profile(APPLE_SOC_T8112);
    assert(prof != NULL);
    assert(prof->clusters[1].min_pstate == 1u);
    assert(prof->clusters[1].max_pstate == 17u);
    assert(prof->clusters[1].default_pstate == 17u);
    assert(prof->clusters[1].min_freq_mhz == 660u);
    assert(prof->clusters[1].max_freq_mhz == 3492u);
    assert(prof->clusters[1].opp_count == 17u);
    assert(apple_dvfs_pstate_to_freq_mhz(&prof->clusters[1], 1u)  == 660u);
    assert(apple_dvfs_pstate_to_freq_mhz(&prof->clusters[1], 15u) == 3324u);
    assert(apple_dvfs_pstate_to_freq_mhz(&prof->clusters[1], 16u) == 3408u);
    assert(apple_dvfs_pstate_to_freq_mhz(&prof->clusters[1], 17u) == 3492u);

    /* 2. Verify passive attach (EL2 ACPI _CPC v3 active): ZERO writes to CLUSTER_PSTATE at boot */
    mock_dvfs_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.enforce_aperture = true;
    hw.aperture_size[0] = 0x80000ULL;
    hw.aperture_size[1] = 0x80000ULL;
    /* Simulate EL2 CPPC v3 already running ECPU @ P3 (1284 MHz) and PCPU @ P17 (3492 MHz) */
    hw.pstate_reg[0] = APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL | 3ULL;
    hw.pstate_reg[1] = APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL | 17ULL;

    apple_dvfs_mmio_ops_t ops = {
        .read64      = mock_dvfs_read64,
        .write64     = mock_dvfs_write64,
        .udelay      = mock_dvfs_udelay,
        .ctx         = &hw,
        .region_size = mock_dvfs_region_size
    };

    apple_dvfs_pep_t pep;
    assert(apple_dvfs_init_passive(&pep, APPLE_SOC_T8112, &ops) == APPLE_DVFS_OK);
    assert(pep.initialized);
    assert(pep.clusters[0].warm_attached && pep.clusters[1].warm_attached);
    assert(pep.clusters[0].current_pstate == 3u && pep.clusters[1].current_pstate == 17u);
    assert(hw.mmio_write_count[0] == 0u && hw.mmio_write_count[1] == 0u);
    assert(!hw.wrote_440f8[0] && !hw.wrote_440f8[1]);
    assert(!hw.wrote_apsc_table[0] && !hw.wrote_apsc_table[1]);

    /* 3. Under normal thermals (< 85 C -> ceiling 100%), zero MMIO reads/writes to CLUSTER_PSTATE */
    uint32_t acc0 = hw.mmio_access_count[0];
    uint32_t acc1 = hw.mmio_access_count[1];
    uint32_t ceiling = apple_dvfs_eval_thermal_temp(&pep, 750, false);
    assert(ceiling == 100u && pep.thermal_zone == APPLE_DVFS_THERMAL_NORMAL);
    assert(apple_dvfs_clamp_thermal_ceiling(&pep, ceiling) == APPLE_DVFS_OK);
    assert(hw.mmio_access_count[0] == acc0 && hw.mmio_access_count[1] == acc1);
    assert(hw.mmio_write_count[0] == 0u && hw.mmio_write_count[1] == 0u);

    uint32_t ps = 0u;
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 3u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);

    /* 4. Thermal throttling active (95.0 C -> 75% ceiling):
     *    - Busy PCPU at P17 (3492 MHz) is clamped downward to MHz-linear P10 (2724 MHz).
     *    - Idle ECPU at P3 (1284 MHz <= P5 cap) is NOT boosted upward (zero writes!). */
    ceiling = apple_dvfs_eval_thermal_temp(&pep, 950, false);
    assert(ceiling == 75u && pep.thermal_zone == APPLE_DVFS_THERMAL_SOFT_THROTTLE);
    assert(apple_dvfs_clamp_thermal_ceiling(&pep, ceiling) == APPLE_DVFS_OK);
    assert(hw.mmio_write_count[0] == 0u);
    assert(hw.mmio_write_count[1] == 1u);
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 3u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 10u);

    /* If EL2 CPPC attempts to boost PCPU to P16 (3408 MHz) while hot, next clamp pulls back to P10 */
    hw.pstate_reg[1] = APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL | 16ULL;
    assert(apple_dvfs_clamp_thermal_ceiling(&pep, ceiling) == APPLE_DVFS_OK);
    assert(hw.mmio_write_count[1] == 2u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 10u);

    /* 5. Cool down below hysteresis (<= 82.0 C -> 100%): on older m1n1 without SENR_CAPS bit 0,
     *    cleanly restores clamped PCPU back to pre-clamp P17 (never stuck at P10!), leaves ECPU untouched,
     *    and returns to zero MMIO writes on subsequent 100% calls! */
    ceiling = apple_dvfs_eval_thermal_temp(&pep, 800, false);
    assert(ceiling == 100u && pep.thermal_zone == APPLE_DVFS_THERMAL_NORMAL);
    uint32_t w0 = hw.mmio_write_count[0];
    uint32_t w1 = hw.mmio_write_count[1];
    assert(apple_dvfs_clamp_thermal_ceiling(&pep, ceiling) == APPLE_DVFS_OK);
    assert(hw.mmio_write_count[0] == w0);
    assert(hw.mmio_write_count[1] == w1 + 1u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 17u);
    /* Subsequent 100% steady-state call performs zero MMIO writes */
    w1 = hw.mmio_write_count[1];
    assert(apple_dvfs_clamp_thermal_ceiling(&pep, 100u) == APPLE_DVFS_OK);
    assert(hw.mmio_write_count[0] == w0 && hw.mmio_write_count[1] == w1);

    printf("[PASS] test_dvfs_t8112_3492_and_el2_cppc_coexistence (T8112 P16=3408/P17=3492, passive init, downward-only thermal clamp)\n");
}

/* ==========================================================================
 * 7. Mock Apple SPMI Controller (Gen1 & M4 Gen4) + ACE3 (usbc,sn201202x,spmi)
 * ========================================================================== */

#define MOCK_SPMI_MAX_SLAVES 16u
#define MOCK_SPMI_RX_CAP     32u

typedef struct {
    bool     present;
    uint8_t  raw_mem[128];              /* Direct SPMI register space (0x0000..0x007F) */
    uint8_t  ace3_regs[128][64];        /* Logical HPM/ACE3 registers (0x00..0x7F) */
    uint8_t  ace3_selected;             /* Active logical ACE3 register */
    uint8_t  ace3_select_busy_polls;    /* Polls before bit7 trigger clears */
    bool     ace3_stick_select_busy;    /* Inject stuck select trigger timeout */
    bool     ace3_corrupt_select;       /* Inject corrupt select readback */
    uint32_t ace3_write_count;
} mock_spmi_slave_t;

typedef struct {
    apple_spmi_gen_t  gen;
    uint64_t          aperture_size;
    mock_spmi_slave_t slaves[MOCK_SPMI_MAX_SLAVES];

    /* Pending multi-word TX command assembly */
    bool              tx_in_progress;
    uint8_t           tx_opc;
    uint8_t           tx_sid;
    uint16_t          tx_addr;
    uint8_t           tx_buf[16];
    size_t            tx_expected_bytes;
    size_t            tx_received_bytes;

    /* RX response FIFO */
    uint32_t          rx_fifo[MOCK_SPMI_RX_CAP];
    uint32_t          rx_head;
    uint32_t          rx_tail;
    uint32_t          rx_count;

    /* Fault injection switches (fail-closed verification) */
    bool              inject_dead_bus;
    bool              inject_tx_busy;
    bool              inject_rx_timeout;
    bool              inject_nack;
    bool              inject_bad_parity;
    bool              inject_short_rsp;
    bool              inject_wrong_rsp_hdr;
    bool              inject_dead_rsp_word;

    uint32_t          cmd_words_written;
    uint32_t          delay_usec_total;
} mock_spmi_hw_t;

static void mock_spmi_rx_push(mock_spmi_hw_t *hw, uint32_t w)
{
    assert(hw->rx_count < MOCK_SPMI_RX_CAP);
    hw->rx_fifo[hw->rx_tail] = w;
    hw->rx_tail = (hw->rx_tail + 1u) % MOCK_SPMI_RX_CAP;
    hw->rx_count++;
}

static uint32_t mock_spmi_rx_pop(mock_spmi_hw_t *hw)
{
    if (hw->rx_count == 0u) {
        return 0u;
    }
    uint32_t w = hw->rx_fifo[hw->rx_head];
    hw->rx_head = (hw->rx_head + 1u) % MOCK_SPMI_RX_CAP;
    hw->rx_count--;
    return w;
}

static uint64_t mock_spmi_region_size(void *ctx)
{
    mock_spmi_hw_t *hw = (mock_spmi_hw_t *)ctx;
    return hw->aperture_size;
}

static void mock_spmi_udelay(void *ctx, uint32_t usec)
{
    mock_spmi_hw_t *hw = (mock_spmi_hw_t *)ctx;
    hw->delay_usec_total += usec;
}

static void mock_spmi_complete_tx(mock_spmi_hw_t *hw)
{
    uint8_t opc = hw->tx_opc;
    uint8_t sid = hw->tx_sid;
    uint16_t addr = hw->tx_addr;
    hw->tx_in_progress = false;

    if (hw->inject_rx_timeout) {
        return;
    }
    if (hw->inject_dead_rsp_word) {
        mock_spmi_rx_push(hw, 0xFFFFFFFFu);
        return;
    }

    uint32_t hdr_opc = hw->inject_wrong_rsp_hdr ? (uint32_t)(opc ^ 0x01u) : (uint32_t)opc;
    uint32_t hdr = hdr_opc | ((uint32_t)sid << APPLE_SPMI_RSP_SID_SHIFT);
    mock_spmi_slave_t *sl = (sid < MOCK_SPMI_MAX_SLAVES && hw->slaves[sid].present)
                                ? &hw->slaves[sid]
                                : NULL;

    /* Determine whether command is read or write */
    bool is_ext_readl  = ((opc & 0xF8u) == APPLE_SPMI_OPC_EXT_READL);
    bool is_ext_writel = ((opc & 0xF8u) == APPLE_SPMI_OPC_EXT_WRITEL);
    bool is_ext_read   = ((opc & 0xF0u) == APPLE_SPMI_OPC_EXT_READ);
    bool is_ext_write  = ((opc & 0xF0u) == APPLE_SPMI_OPC_EXT_WRITE);

    if (is_ext_readl || is_ext_read) {
        size_t rlen = is_ext_readl ? (size_t)((opc & 0x07u) + 1u) : (size_t)((opc & 0x0Fu) + 1u);
        uint32_t parity = (rlen >= 16u) ? 0xFFFFu : ((1u << (uint32_t)rlen) - 1u);
        if (sl == NULL || hw->inject_bad_parity) {
            parity &= ~1u; /* Clear parity bit 0 -> fail-closed PARITY error */
        }
        hdr |= (parity << APPLE_SPMI_RSP_PARITY_SHIFT);
        mock_spmi_rx_push(hw, hdr);

        uint8_t rbuf[16];
        memset(rbuf, 0, sizeof(rbuf));
        if (sl != NULL) {
            for (size_t i = 0u; i < rlen; i++) {
                uint16_t a = (uint16_t)(addr + (uint16_t)i);
                if (a == APPLE_ACE3_SPMI_REG_SELECT) {
                    if (sl->ace3_corrupt_select) {
                        rbuf[i] = 0x5Au;
                    } else if (sl->ace3_stick_select_busy) {
                        rbuf[i] = (uint8_t)(sl->ace3_selected | APPLE_ACE3_SELECT_TRIGGER);
                    } else if (sl->ace3_select_busy_polls > 0u) {
                        sl->ace3_select_busy_polls--;
                        rbuf[i] = (uint8_t)(sl->ace3_selected | APPLE_ACE3_SELECT_TRIGGER);
                    } else {
                        rbuf[i] = sl->ace3_selected;
                    }
                } else if (a >= APPLE_ACE3_SPMI_REG_DATA &&
                           a < (APPLE_ACE3_SPMI_REG_DATA + APPLE_ACE3_MAX_REG_LEN)) {
                    uint8_t reg_idx = sl->ace3_selected & 0x7Fu;
                    size_t off = (size_t)(a - APPLE_ACE3_SPMI_REG_DATA);
                    rbuf[i] = sl->ace3_regs[reg_idx][off];
                } else if (a < sizeof(sl->raw_mem)) {
                    rbuf[i] = sl->raw_mem[a];
                }
            }
        }

        size_t push_bytes = hw->inject_short_rsp ? 0u : rlen;
        for (size_t i = 0u; i < push_bytes;) {
            uint32_t word = 0u;
            for (uint32_t b = 0u; b < 4u && i < push_bytes; b++, i++) {
                word |= ((uint32_t)rbuf[i]) << (b * 8u);
            }
            mock_spmi_rx_push(hw, word);
        }
        return;
    }

    /* Write or slave management command */
    if (sl != NULL && !hw->inject_nack) {
        hdr |= APPLE_SPMI_RSP_ACK;
        if (is_ext_writel || is_ext_write) {
            for (size_t i = 0u; i < hw->tx_expected_bytes; i++) {
                uint16_t a = (uint16_t)(addr + (uint16_t)i);
                uint8_t byte_val = hw->tx_buf[i];
                if (a == APPLE_ACE3_SPMI_REG_SELECT && (byte_val & APPLE_ACE3_SELECT_TRIGGER) != 0u) {
                    sl->ace3_selected = (uint8_t)(byte_val & 0x7Fu);
                    sl->ace3_select_busy_polls = 2u; /* Clear trigger after 2 polls */
                } else if (a >= APPLE_ACE3_SPMI_REG_DATA &&
                           a < (APPLE_ACE3_SPMI_REG_DATA + APPLE_ACE3_MAX_REG_LEN)) {
                    uint8_t reg_idx = sl->ace3_selected & 0x7Fu;
                    size_t off = (size_t)(a - APPLE_ACE3_SPMI_REG_DATA);
                    if (reg_idx == APPLE_PD_REG_INT_CLEAR1) {
                        /* Clear matching bits in INT_EVENT1 */
                        sl->ace3_regs[APPLE_PD_REG_INT_EVENT1][off] &= (uint8_t)~byte_val;
                    }
                    sl->ace3_regs[reg_idx][off] = byte_val;
                    sl->ace3_write_count++;
                } else if (a < sizeof(sl->raw_mem)) {
                    sl->raw_mem[a] = byte_val;
                }
            }
        } else if ((opc & 0x80u) == APPLE_SPMI_OPC_REG0_WRITE) {
            uint8_t val7 = (uint8_t)(opc & 0x7Fu);
            sl->raw_mem[0] = val7;
            sl->ace3_selected = val7;
            sl->ace3_select_busy_polls = 2u; /* Clear trigger after 2 polls */
        }
    }
    mock_spmi_rx_push(hw, hdr);
}

static uint32_t mock_spmi_read32(void *ctx, uint32_t offset)
{
    mock_spmi_hw_t *hw = (mock_spmi_hw_t *)ctx;
    if (hw->inject_dead_bus) {
        return 0xFFFFFFFFu;
    }

    uint32_t st_off  = (hw->gen == APPLE_SPMI_GEN4) ? APPLE_SPMI_GEN4_STATUS_REG : APPLE_SPMI_GEN1_STATUS_REG;
    uint32_t rsp_off = (hw->gen == APPLE_SPMI_GEN4) ? APPLE_SPMI_GEN4_RSP_REG    : APPLE_SPMI_GEN1_RSP_REG;
    uint32_t rx_emp  = (hw->gen == APPLE_SPMI_GEN4) ? APPLE_SPMI_GEN4_STAT_RX_EMPTY : APPLE_SPMI_GEN1_STAT_RX_EMPTY;
    uint32_t tx_emp  = (hw->gen == APPLE_SPMI_GEN4) ? APPLE_SPMI_GEN4_STAT_TX_EMPTY : APPLE_SPMI_GEN1_STAT_TX_EMPTY;

    if (offset == st_off) {
        uint32_t st = 0u;
        if (!hw->inject_tx_busy) {
            st |= tx_emp;
        }
        if (hw->rx_count == 0u) {
            st |= rx_emp;
        } else {
            st |= ((hw->rx_count & 0xFFu) << 16);
        }
        return st;
    }
    if (offset == rsp_off) {
        return mock_spmi_rx_pop(hw);
    }
    return 0u;
}

static void mock_spmi_write32(void *ctx, uint32_t offset, uint32_t val)
{
    mock_spmi_hw_t *hw = (mock_spmi_hw_t *)ctx;
    uint32_t cmd_off = (hw->gen == APPLE_SPMI_GEN4) ? APPLE_SPMI_GEN4_CMD_REG : APPLE_SPMI_GEN1_CMD_REG;
    assert(offset == cmd_off);
    hw->cmd_words_written++;

    if (!hw->tx_in_progress) {
        hw->tx_opc  = (uint8_t)(val & APPLE_SPMI_CMD_OPCODE_MASK);
        hw->tx_sid  = (uint8_t)((val & APPLE_SPMI_CMD_SID_MASK) >> APPLE_SPMI_CMD_SID_SHIFT);
        hw->tx_addr = (uint16_t)((val & APPLE_SPMI_CMD_ADDR_MASK) >> APPLE_SPMI_CMD_ADDR_SHIFT);
        hw->tx_received_bytes = 0u;
        memset(hw->tx_buf, 0, sizeof(hw->tx_buf));

        if ((hw->tx_opc & 0xF8u) == APPLE_SPMI_OPC_EXT_WRITEL) {
            hw->tx_expected_bytes = (size_t)((hw->tx_opc & 0x07u) + 1u);
            hw->tx_in_progress = true;
        } else if ((hw->tx_opc & 0xF0u) == APPLE_SPMI_OPC_EXT_WRITE) {
            hw->tx_expected_bytes = (size_t)((hw->tx_opc & 0x0Fu) + 1u);
            hw->tx_in_progress = true;
        } else {
            hw->tx_expected_bytes = 0u;
            mock_spmi_complete_tx(hw);
        }
        return;
    }

    for (uint32_t b = 0u; b < 4u && hw->tx_received_bytes < hw->tx_expected_bytes; b++) {
        hw->tx_buf[hw->tx_received_bytes++] = (uint8_t)((val >> (b * 8u)) & 0xFFu);
    }
    if (hw->tx_received_bytes >= hw->tx_expected_bytes) {
        mock_spmi_complete_tx(hw);
    }
}

static void mock_ace3_set_reg_u32(mock_spmi_slave_t *sl, uint8_t reg, uint32_t val)
{
    sl->ace3_regs[reg][0] = (uint8_t)(val & 0xFFu);
    sl->ace3_regs[reg][1] = (uint8_t)((val >> 8) & 0xFFu);
    sl->ace3_regs[reg][2] = (uint8_t)((val >> 16) & 0xFFu);
    sl->ace3_regs[reg][3] = (uint8_t)((val >> 24) & 0xFFu);
}

static void mock_ace3_set_reg_u64(mock_spmi_slave_t *sl, uint8_t reg, uint64_t val)
{
    for (uint32_t i = 0u; i < 8u; i++) {
        sl->ace3_regs[reg][i] = (uint8_t)((val >> (i * 8u)) & 0xFFu);
    }
}

static void test_spmi_ace3_usbc_pd_and_fail_closed(void)
{
    /* 1. Verify upstream spmi-apple-controller.c command packing, M4 Gen3 bases & HPM table */
    assert(apple_spmi_pack_cmd(APPLE_SPMI_OPC_EXT_READL,  0x0Cu, 0x0020u, 4u)  == 0x00208C3Bu);
    assert(apple_spmi_pack_cmd(APPLE_SPMI_OPC_EXT_WRITEL, 0x0Au, 0x0020u, 8u)  == 0x00208A37u);
    assert(apple_spmi_pack_cmd(APPLE_SPMI_OPC_EXT_READ,   0x08u, 0x0000u, 1u)  == 0x00008820u);
    assert(apple_spmi_pack_cmd(APPLE_SPMI_OPC_EXT_WRITE,  0x0Cu, 0x0020u, 16u) == 0x00208C0Fu);

    apple_spmi_gen_t detected_gen = APPLE_SPMI_GEN1;
    assert(apple_spmi_is_known_mmio_base(APPLE_SPMI_T6041_NUB_A0_BASE, &detected_gen) &&
           detected_gen == APPLE_SPMI_GEN3);
    assert(apple_spmi_is_known_mmio_base(APPLE_SPMI_T6041_NUB_A1_BASE, &detected_gen) &&
           detected_gen == APPLE_SPMI_GEN3);
    assert(apple_spmi_is_known_mmio_base(APPLE_SPMI_T8132_NUB_A0_BASE, &detected_gen) &&
           detected_gen == APPLE_SPMI_GEN3);
    assert(apple_spmi_is_known_mmio_base(APPLE_SPMI_T8132_NUB_A1_BASE, &detected_gen) &&
           detected_gen == APPLE_SPMI_GEN3);
    assert(!apple_spmi_is_known_mmio_base(0x235010000ULL, &detected_gen)); /* T8112 i2c0 */
    assert(!apple_spmi_is_known_mmio_base(0ULL, NULL));

    size_t hpm_cnt = 0u;
    const apple_ace3_hpm_desc_t *hpms = apple_ace3_get_t604x_hpm_table(&hpm_cnt);
    assert(hpms != NULL && hpm_cnt == 4u);
    assert(hpms[0].bus_index == 0u && hpms[0].spmi_sid == 0x0Cu && hpms[0].rid == 0u && !hpms[0].is_magsafe);
    assert(hpms[1].bus_index == 0u && hpms[1].spmi_sid == 0x0Au && hpms[1].rid == 1u && !hpms[1].is_magsafe);
    assert(hpms[2].bus_index == 0u && hpms[2].spmi_sid == 0x08u && hpms[2].rid == 5u && hpms[2].is_magsafe);
    assert(hpms[3].bus_index == 1u && hpms[3].spmi_sid == 0x0Cu && hpms[3].rid == 2u && !hpms[3].is_magsafe);

    /* T8132 (Mac16,13) HPM table: hpm0@0x0C, hpm1@0x0A, hpm5@0x08 on nub-spmi-a0 only
     * (2 USB-C connectors + MagSafe 3; NO absent hpm2@0x0C on empty nub-spmi-a1!) */
    size_t t8132_hpm_cnt = 0u;
    const apple_ace3_hpm_desc_t *t8132_hpms = apple_ace3_get_t8132_hpm_table(&t8132_hpm_cnt);
    assert(t8132_hpms != NULL && t8132_hpm_cnt == 3u);
    assert(t8132_hpms[0].bus_index == 0u && t8132_hpms[0].spmi_sid == 0x0Cu &&
           t8132_hpms[0].logical_port == 0u && t8132_hpms[0].rid == 0u && !t8132_hpms[0].is_magsafe);
    assert(t8132_hpms[1].bus_index == 0u && t8132_hpms[1].spmi_sid == 0x0Au &&
           t8132_hpms[1].logical_port == 1u && t8132_hpms[1].rid == 1u && !t8132_hpms[1].is_magsafe);
    assert(t8132_hpms[2].bus_index == 0u && t8132_hpms[2].spmi_sid == 0x08u &&
           t8132_hpms[2].logical_port == 2u && t8132_hpms[2].rid == 5u && t8132_hpms[2].is_magsafe);
    {
        size_t usbc_cnt = 0u;
        size_t bus1_cnt = 0u;
        for (size_t i = 0u; i < t8132_hpm_cnt; i++) {
            if (!t8132_hpms[i].is_magsafe) {
                usbc_cnt++;
            }
            if (t8132_hpms[i].bus_index != 0u) {
                bus1_cnt++;
            }
        }
        assert(usbc_cnt == 2u && bus1_cnt == 0u);
    }
    /* SoC dispatcher selects T8132 table for T8132 and keeps T6040/T6041 intact */
    size_t disp_cnt = 0u;
    assert(apple_ace3_get_hpm_table(APPLE_SOC_T8132, &disp_cnt) == t8132_hpms && disp_cnt == 3u);
    assert(apple_ace3_get_hpm_table(APPLE_SOC_T6040, &disp_cnt) == hpms && disp_cnt == 4u);
    assert(apple_ace3_get_hpm_table(APPLE_SOC_T6041, &disp_cnt) == hpms && disp_cnt == 4u);

    assert(apple_ucm_select_transport(APPLE_SOC_T6041, true,  true,  true)  == APPLE_UCM_TRANSPORT_SPMI_ACE3);
    assert(apple_ucm_select_transport(APPLE_SOC_T8112, false, true,  true)  == APPLE_UCM_TRANSPORT_SPB_I2C);
    assert(apple_ucm_select_transport(APPLE_SOC_T8112, false, false, true)  == APPLE_UCM_TRANSPORT_PASEMI_I2C);
    assert(apple_ucm_select_transport(APPLE_SOC_T8112, false, false, false) == APPLE_UCM_TRANSPORT_NONE);

    /* 2. Test Gen1, live M4 Gen3 (0x000/0x004/0x008, BIT(24)), and optional Gen4 (0x200/0x210/0x220) */
    static const apple_spmi_gen_t k_gens[3] = { APPLE_SPMI_GEN1, APPLE_SPMI_GEN3, APPLE_SPMI_GEN4 };
    for (size_t g = 0u; g < 3u; g++) {
        mock_spmi_hw_t hw;
        memset(&hw, 0, sizeof(hw));
        hw.gen = k_gens[g];
        hw.aperture_size = APPLE_SPMI_MMIO_DEFAULT_SIZE;
        hw.slaves[APPLE_ACE3_SID_HPM0].present = true;

        apple_spmi_mmio_ops_t mmio_ops = {
            .read32      = mock_spmi_read32,
            .write32     = mock_spmi_write32,
            .udelay      = mock_spmi_udelay,
            .region_size = mock_spmi_region_size,
            .ctx         = &hw
        };

        apple_spmi_ctrl_t ctrl;
        assert(apple_spmi_init(&ctrl, k_gens[g], &mmio_ops) == APPLE_SPMI_OK);
        assert(ctrl.initialized);

        /* Extended Write Long (0x30) + Extended Read Long (0x38) 8-byte round-trip */
        const uint8_t tx8[8] = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u };
        uint8_t rx8[8] = { 0u };
        assert(apple_spmi_ext_write_long(&ctrl, APPLE_ACE3_SID_HPM0, 0x0060u, tx8, 8u) == APPLE_SPMI_OK);
        assert(apple_spmi_ext_read_long(&ctrl, APPLE_ACE3_SID_HPM0, 0x0060u, rx8, 8u) == APPLE_SPMI_OK);
        assert(memcmp(tx8, rx8, 8u) == 0);

        /* Extended Write (0x00) + Extended Read (0x20) 16-byte round-trip */
        const uint8_t tx16[16] = { 0u,1u,2u,3u,4u,5u,6u,7u,8u,9u,10u,11u,12u,13u,14u,15u };
        uint8_t rx16[16] = { 0u };
        assert(apple_spmi_ext_write(&ctrl, APPLE_ACE3_SID_HPM0, 0x70u, tx16, 16u) == APPLE_SPMI_OK);
        assert(apple_spmi_ext_read(&ctrl, APPLE_ACE3_SID_HPM0, 0x70u, rx16, 16u) == APPLE_SPMI_OK);
        assert(memcmp(tx16, rx16, 16u) == 0);

        /* Reg0 Write (0x80) and Wakeup management command */
        assert(apple_spmi_reg0_write(&ctrl, APPLE_ACE3_SID_HPM0, 0x3Au) == APPLE_SPMI_OK);
        assert(hw.slaves[APPLE_ACE3_SID_HPM0].raw_mem[0] == 0x3Au);
        assert(apple_spmi_send_cmd(&ctrl, APPLE_ACE3_SID_HPM0, APPLE_SPMI_OPC_WAKEUP) == APPLE_SPMI_OK);
        assert(ctrl.tx_count == 6u && ctrl.rx_count == 6u && ctrl.error_count == 0u);
    }

    /* 3. Full M4 Max (T6041) ACE3 USB-C PD + 4th ATC-PHY Port Integration over live Gen3 SPMI */
    mock_spmi_hw_t m4_spmi;
    memset(&m4_spmi, 0, sizeof(m4_spmi));
    m4_spmi.gen = APPLE_SPMI_GEN3;
    m4_spmi.aperture_size = APPLE_SPMI_MMIO_DEFAULT_SIZE;

    /* hpm0@0xC: DBMa debug tether (MUST stay read-only, zero ACE3 writes on IRQ!) */
    mock_spmi_slave_t *hpm0 = &m4_spmi.slaves[APPLE_ACE3_SID_HPM0];
    hpm0->present = true;
    memcpy(hpm0->ace3_regs[APPLE_PD_REG_MODE], "DBMa", 4u);
    mock_ace3_set_reg_u64(hpm0, APPLE_PD_REG_INT_EVENT1, APPLE_PD_INT_PLUG_EVENT);
    mock_ace3_set_reg_u32(hpm0, APPLE_PD_REG_STATUS, APPLE_PD_STATUS_PLUG_PRESENT);
    mock_ace3_set_reg_u32(hpm0, APPLE_PD_REG_DATA_STATUS, APPLE_PD_DATA_CONNECTION | APPLE_PD_DATA_USB2);

    /* hpm5@0x8 (Port 3 / atc-phy3): APP mode with 140W EPR (28V/5A) + DP Alt-Mode 4K/6K */
    mock_spmi_slave_t *hpm5 = &m4_spmi.slaves[APPLE_ACE3_SID_HPM5];
    hpm5->present = true;
    memcpy(hpm5->ace3_regs[APPLE_PD_REG_MODE], "APP ", 4u);
    mock_ace3_set_reg_u64(hpm5, APPLE_PD_REG_INT_EVENT1,
                          APPLE_PD_INT_PLUG_EVENT |
                          APPLE_PD_INT_NEW_CONTRACT_CONSUMER |
                          APPLE_PD_INT_DATA_STATUS_UPDATE);
    mock_ace3_set_reg_u32(hpm5, APPLE_PD_REG_STATUS,
                          APPLE_PD_STATUS_PLUG_PRESENT |
                          APPLE_PD_STATUS_PLUG_UPSIDE_DOWN |
                          APPLE_PD_STATUS_DATA_ROLE_DFP);
    hpm5->ace3_regs[APPLE_PD_REG_POWER_STATUS][0] = (uint8_t)APPLE_PD_PWR_CONNECTION;
    mock_ace3_set_reg_u32(hpm5, APPLE_PD_REG_DATA_STATUS,
                          (uint32_t)(APPLE_PD_DATA_CONNECTION |
                                     APPLE_PD_DATA_USB3 |
                                     APPLE_PD_DATA_DP_CONNECTION |
                                     ((uint64_t)APPLE_PD_DP_PIN_D_2LANE << APPLE_PD_DATA_DP_PIN_SHIFT) |
                                     APPLE_PD_DATA_DP_HPD_IRQ));
    mock_ace3_set_reg_u32(hpm5, APPLE_ACE3_REG_DP_STATUS, 0x0000018Au);
    /* Active PDO: 28000 mV (560 * 50mV), 5000 mA (500 * 10mA) -> 140W EPR! */
    mock_ace3_set_reg_u32(hpm5, APPLE_PD_REG_ACTIVE_CONTRACT_PDO, (560u << 10) | 500u);
    mock_ace3_set_reg_u32(hpm5, APPLE_PD_REG_ACTIVE_CONTRACT_RDO, (1u << 28) | (500u << 10) | 500u);

    apple_spmi_mmio_ops_t m4_mmio = {
        .read32      = mock_spmi_read32,
        .write32     = mock_spmi_write32,
        .udelay      = mock_spmi_udelay,
        .region_size = mock_spmi_region_size,
        .ctx         = &m4_spmi
    };
    apple_spmi_ctrl_t spmi_a0;
    assert(apple_spmi_init(&spmi_a0, APPLE_SPMI_GEN3, &m4_mmio) == APPLE_SPMI_OK);
    assert(spmi_a0.status_off == 0x000u && spmi_a0.cmd_off == 0x004u && spmi_a0.rsp_off == 0x008u);

    /* Direct ACE3 snapshot polling (INT_EVENT1, STATUS, POWER_STATUS, DATA_STATUS, DP_STATUS) */
    apple_ace3_snapshot_t snap;
    assert(apple_ace3_poll_snapshot(&spmi_a0, APPLE_ACE3_SID_HPM5, &snap) == APPLE_SPMI_OK);
    assert(snap.sid == APPLE_ACE3_SID_HPM5);
    assert((snap.int_event1 & APPLE_PD_INT_NEW_CONTRACT_CONSUMER) != 0ULL);
    assert((snap.status & APPLE_PD_STATUS_PLUG_PRESENT) != 0ULL);
    assert((snap.power_status & APPLE_PD_PWR_CONNECTION) != 0u);
    assert((snap.data_status & APPLE_PD_DATA_DP_CONNECTION) != 0ULL);
    assert(snap.dp_status_valid && snap.dp_status == 0x0000018Au);

    /* Build drop-in apple_pd_i2c_ops_t over SPMI ACE3 and drive full UCM-PD + ATC-PHY3 stack */
    apple_pd_i2c_ops_t ace3_pd_ops;
    assert(apple_ace3_build_pd_ops(&spmi_a0, &ace3_pd_ops) == APPLE_SPMI_OK);

    /* Port 0 (DBMa): zero writes on init & handle_irq */
    apple_ucm_pd_port_t ucm_p0;
    assert(apple_ucm_pd_init(&ucm_p0, 0u, APPLE_ACE3_SID_HPM0, &ace3_pd_ops) == APPLE_PD_OK);
    assert(ucm_p0.mode_fourcc == APPLE_PD_MODE_DBMA);
    assert(hpm0->ace3_write_count == 0u);
    assert(apple_ucm_pd_handle_irq(&ucm_p0) == APPLE_PD_OK);
    assert(hpm0->ace3_write_count == 0u);

    /* Port 3 (hpm5@8 -> T6041 atc-phy3 @ 0x39B000000): 140W EPR + DP Pin D + CC2 flipped */
    mock_atc_hw_t atc3_hw;
    memset(&atc3_hw, 0, sizeof(atc3_hw));
    atc3_hw.aperture_size = APPLE_ATC_MMIO_DEFAULT_SIZE;
    apple_atc_mmio_ops_t atc3_ops = {
        .read32      = mock_atc_read32,
        .write32     = mock_atc_write32,
        .udelay      = mock_atc_udelay,
        .region_size = mock_atc_region_size,
        .ctx         = &atc3_hw
    };
    apple_atc_phy_t phy3;
    assert(apple_atc_phy_init(&phy3, APPLE_SOC_T6041, 3u, &atc3_ops) == APPLE_ATC_OK);
    assert(phy3.port_desc.core_mmio_base == APPLE_ATC_T6041_PHY3_BASE);
    assert(phy3.port_desc.lpdptx_mmio_base == APPLE_ATC_T6041_LPDPTX3_BASE);

    apple_ucm_pd_port_t ucm_p3;
    assert(apple_ucm_pd_init(&ucm_p3, 3u, APPLE_ACE3_SID_HPM5, &ace3_pd_ops) == APPLE_PD_OK);
    assert(apple_ucm_pd_attach_atc_phy(&ucm_p3, &phy3) == APPLE_PD_OK);
    assert(apple_ucm_pd_handle_irq(&ucm_p3) == APPLE_PD_OK);
    assert(ucm_p3.connected && ucm_p3.cc_orientation == APPLE_CC_CC2_FLIPPED);
    assert(ucm_p3.contract.valid && ucm_p3.contract.is_epr);
    assert(ucm_p3.contract.voltage_mv == 28000u && ucm_p3.contract.current_ma == 5000u &&
           ucm_p3.contract.power_mw == 140000u);
    assert(phy3.powered_on && phy3.mode == APPLE_ATC_MODE_USB3_AND_DP_2LANE &&
           phy3.orientation == APPLE_ATC_ORIENT_FLIPPED &&
           phy3.pin_assignment == APPLE_DP_PIN_D);

    /* 4. Fail-closed bus error / NACK / parity / timeout / short-rsp / dead-bus tests */
    uint8_t sentinel[8] = { 0xA5u, 0xA5u, 0xA5u, 0xA5u, 0xA5u, 0xA5u, 0xA5u, 0xA5u };
    uint8_t probe_buf[8];
    const uint8_t wr1[1] = { 0x42u };

    /* 4a. NACK on write (absent SID 0x0E and explicit NACK on present SID) */
    assert(apple_spmi_ext_write_long(&spmi_a0, 0x0Eu, 0x0060u, wr1, 1u) == APPLE_SPMI_ERR_NACK);
    m4_spmi.inject_nack = true;
    assert(apple_spmi_ext_write_long(&spmi_a0, APPLE_ACE3_SID_HPM5, 0x0060u, wr1, 1u) == APPLE_SPMI_ERR_NACK);
    m4_spmi.inject_nack = false;

    /* 4b. Read parity error -> APPLE_SPMI_ERR_PARITY and rx_buf untouched! */
    memcpy(probe_buf, sentinel, sizeof(probe_buf));
    m4_spmi.inject_bad_parity = true;
    assert(apple_spmi_ext_read_long(&spmi_a0, APPLE_ACE3_SID_HPM5, 0x0060u, probe_buf, 4u) == APPLE_SPMI_ERR_PARITY);
    assert(memcmp(probe_buf, sentinel, sizeof(probe_buf)) == 0);
    m4_spmi.inject_bad_parity = false;

    /* 4c. Short response -> APPLE_SPMI_ERR_SHORT_RSP and rx_buf untouched! */
    memcpy(probe_buf, sentinel, sizeof(probe_buf));
    m4_spmi.inject_short_rsp = true;
    assert(apple_spmi_ext_read_long(&spmi_a0, APPLE_ACE3_SID_HPM5, 0x0060u, probe_buf, 4u) == APPLE_SPMI_ERR_SHORT_RSP);
    assert(memcmp(probe_buf, sentinel, sizeof(probe_buf)) == 0);
    m4_spmi.inject_short_rsp = false;

    /* 4d. RX timeout -> APPLE_SPMI_ERR_TIMEOUT */
    m4_spmi.inject_rx_timeout = true;
    assert(apple_spmi_ext_read_long(&spmi_a0, APPLE_ACE3_SID_HPM5, 0x0060u, probe_buf, 1u) == APPLE_SPMI_ERR_TIMEOUT);
    m4_spmi.inject_rx_timeout = false;

    /* 4e. TX FIFO stuck busy -> APPLE_SPMI_ERR_TX_BUSY */
    m4_spmi.inject_tx_busy = true;
    assert(apple_spmi_ext_write_long(&spmi_a0, APPLE_ACE3_SID_HPM5, 0x0060u, wr1, 1u) == APPLE_SPMI_ERR_TX_BUSY);
    m4_spmi.inject_tx_busy = false;

    /* 4f. Protocol mismatch (wrong echoed opcode) -> APPLE_SPMI_ERR_PROTO */
    m4_spmi.inject_wrong_rsp_hdr = true;
    assert(apple_spmi_ext_write_long(&spmi_a0, APPLE_ACE3_SID_HPM5, 0x0060u, wr1, 1u) == APPLE_SPMI_ERR_PROTO);
    m4_spmi.inject_wrong_rsp_hdr = false;

    /* 4g. Dead bus 0xFFFFFFFF -> APPLE_SPMI_ERR_BUS_FAULT on both init & xfer */
    m4_spmi.inject_dead_rsp_word = true;
    assert(apple_spmi_ext_write_long(&spmi_a0, APPLE_ACE3_SID_HPM5, 0x0060u, wr1, 1u) == APPLE_SPMI_ERR_BUS_FAULT);
    m4_spmi.inject_dead_rsp_word = false;

    m4_spmi.inject_dead_bus = true;
    apple_spmi_ctrl_t dead_ctrl;
    assert(apple_spmi_init(&dead_ctrl, APPLE_SPMI_GEN3, &m4_mmio) == APPLE_SPMI_ERR_BUS_FAULT);
    assert(!dead_ctrl.initialized);
    assert(apple_spmi_ext_write_long(&spmi_a0, APPLE_ACE3_SID_HPM5, 0x0060u, wr1, 1u) == APPLE_SPMI_ERR_BUS_FAULT);
    m4_spmi.inject_dead_bus = false;

    /* 4h. ACE3 select trigger timeout & corrupt select readback */
    hpm5->ace3_stick_select_busy = true;
    assert(apple_ace3_read_reg(&spmi_a0, APPLE_ACE3_SID_HPM5, APPLE_PD_REG_STATUS, probe_buf, 4u) == APPLE_SPMI_ERR_TIMEOUT);
    hpm5->ace3_stick_select_busy = false;
    hpm5->ace3_corrupt_select = true;
    assert(apple_ace3_read_reg(&spmi_a0, APPLE_ACE3_SID_HPM5, APPLE_PD_REG_STATUS, probe_buf, 4u) == APPLE_SPMI_ERR_PROTO);
    hpm5->ace3_corrupt_select = false;

    /* 4i. Invalid args & undersized MMIO aperture */
    assert(apple_spmi_ext_read_long(&spmi_a0, 16u, 0x0000u, probe_buf, 1u) == APPLE_SPMI_ERR_INVALID_ARG);
    assert(apple_spmi_ext_read_long(&spmi_a0, APPLE_ACE3_SID_HPM5, 0x0000u, probe_buf, 0u) == APPLE_SPMI_ERR_INVALID_ARG);
    assert(apple_spmi_ext_read_long(&spmi_a0, APPLE_ACE3_SID_HPM5, 0x0000u, probe_buf, 9u) == APPLE_SPMI_ERR_INVALID_ARG);
    m4_spmi.aperture_size = 0x100u; /* Too small for Gen4 0x224 */
    assert(apple_spmi_init(&dead_ctrl, APPLE_SPMI_GEN4, &m4_mmio) == APPLE_SPMI_ERR_INVALID_ARG);

    printf("[PASS] test_spmi_ace3_usbc_pd_and_fail_closed (Gen1/Gen3/Gen4 SPMI 0x38/0x30 + pack_cmd, ACE3 140W EPR + ATC-PHY3, fail-closed NACK/parity/timeout/bus-fault)\n");
}

static void test_m4_smc_profiles_irq_filter_and_fw27_charge_limit(void)
{
    /* 1. Explicit T8112, T8132 (M4), T6040 (M4 Pro), T6041 (M4 Max) SMC Profiles */
    const apple_smc_soc_profile_t *p_m2  = apple_smc_get_soc_profile(0x8112u);
    const apple_smc_soc_profile_t *p_m4  = apple_smc_get_soc_profile(0x8132u);
    const apple_smc_soc_profile_t *p_m4p = apple_smc_get_soc_profile(0x6040u);
    const apple_smc_soc_profile_t *p_m4m = apple_smc_get_soc_profile(0x6041u);
    assert(p_m2 != NULL && p_m2->asc_base == APPLE_SMC_T8112_BASE && p_m2->irq_recv_not_empty == 501u);
    assert(p_m4 != NULL && p_m4->asc_base == APPLE_SMC_T8132_BASE &&
           p_m4->sram_base == APPLE_SMC_T8132_SRAM_BASE &&
           p_m4->irq_el2_remapped_spi == APPLE_SMC_EL2_REMAPPED_SPI);
    assert(p_m4p != NULL && p_m4p->asc_base == APPLE_SMC_T6040_BASE &&
           p_m4p->sram_base == APPLE_SMC_T6040_SRAM_BASE &&
           p_m4p->irq_recv_not_empty == 999u &&
           p_m4p->irq_el2_remapped_spi == 725u);
    assert(p_m4m != NULL && p_m4m->asc_base == APPLE_SMC_T6041_BASE &&
           p_m4m->irq_recv_not_empty == 999u && p_m4m->irq_el2_remapped_spi == 725u);
    assert(apple_smc_get_soc_profile(0x9999u) == NULL);

    /* PA lookup for T8132 & T6040/T6041 ASC and Mailbox BARs */
    assert(apple_smc_lookup_profile_by_pa(APPLE_SMC_T8132_BASE) == p_m4);
    assert(apple_smc_lookup_profile_by_pa(APPLE_SMC_T8132_MAILBOX_BASE) == p_m4);
    assert(apple_smc_lookup_profile_by_pa(APPLE_SMC_T6040_BASE) != NULL);
    assert(apple_smc_lookup_profile_by_pa(APPLE_SMC_T6040_MAILBOX_BASE) != NULL);
    assert(apple_smc_lookup_profile_by_pa(0ULL) == NULL);

    /* 2. IRQ filter: T8132 / T6040 / T6041 accept native 999 + EL2 remapped SPI 725, reject storm lines */
    assert(apple_smc_is_valid_rx_irq(APPLE_SMC_T8132_BASE, 725u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8132_BASE, 501u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8132_BASE, 996u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8132_BASE, 1020u)); /* Out-of-range GICv3 SPI */

    assert(apple_smc_is_valid_rx_irq(APPLE_SMC_T6040_BASE, 999u));
    assert(apple_smc_is_valid_rx_irq(APPLE_SMC_T6040_BASE, 725u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T6040_BASE, 996u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T6040_BASE, 997u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T6040_BASE, 998u));

    assert(apple_smc_is_valid_rx_irq_for_soc(0x8132u, 0ULL, 725u));
    assert(!apple_smc_is_valid_rx_irq_for_soc(0x8132u, 0ULL, 999u));
    assert(apple_smc_is_valid_rx_irq_for_soc(0x6040u, 0ULL, 999u));
    assert(apple_smc_is_valid_rx_irq_for_soc(0x6040u, 0ULL, 725u));
    assert(!apple_smc_is_valid_rx_irq_for_soc(0x6040u, 0ULL, 996u));
    assert(apple_smc_is_valid_rx_irq_for_soc(0x6041u, 0ULL, 725u));
    assert(!apple_smc_is_valid_rx_irq_for_soc(0x8112u, 0ULL, 725u));
    assert(apple_smc_is_valid_rx_irq_for_soc(0x8112u, 0ULL, 501u));
    assert(apple_smc_is_valid_rx_irq(0ULL, 725u)); /* Unknown PA accepts EL2 remapped SPI 725 */

    /* 3. System FW 27.0 (Tahoe/macOS 26-27) & M4 SMC zero-size placeholder & write-cascade audit */
    mock_smc_hw_t fw27_hw;
    memset(&fw27_hw, 0, sizeof(fw27_hw));
    mock_smc_set_u32(&fw27_hw, APPLE_SMC_KEY_NKEY, 400u);
    /* CH0C & CH0B exist as zero-size placeholders (DataSize == 0); CHTE is 4-byte {0,0,0,1} */
    mock_smc_set_key(&fw27_hw, APPLE_SMC_KEY_CH0C, APPLE_SMC_TYPE_UI8, NULL, 0u);
    mock_smc_set_key(&fw27_hw, APPLE_SMC_KEY_CH0B, APPLE_SMC_TYPE_UI8, NULL, 0u);
    const uint8_t chte_be_on[4] = { 0x00u, 0x00u, 0x00u, 0x01u };
    mock_smc_set_key(&fw27_hw, APPLE_SMC_KEY_CHTE, APPLE_SMC_TYPE_UI32, chte_be_on, 4u);

    apple_smc_transport_ops_t smc_ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = mock_smc_on_note,
        .ctx             = &fw27_hw
    };
    apple_smc_dev_t smc;
    assert(apple_smc_init(&smc, &smc_ops) == APPLE_SMC_OK);

    apple_charge_limit_t clim;
    apple_charge_limit_init(&clim);
    apple_charge_limit_probe_hw(&clim, &smc);
    /* MUST ignore zero-size CH0C/CH0B placeholders and detect 4-byte CHTE ({0,0,0,1} -> raw 1) */
    assert(clim.chte_mode && !clim.ch0b_mode && clim.ch0c_raw == 1u);

    assert(apple_charge_limit_configure(&clim, &smc, 80u, 5u, 0u) == APPLE_SMC_OK);
    assert(apple_charge_limit_update(&clim, &smc, true, 85u) == APPLE_SMC_OK);
    mock_smc_entry_t *chte_e = mock_smc_find(&fw27_hw, APPLE_SMC_KEY_CHTE);
    assert(chte_e != NULL && chte_e->size == 4u && chte_e->data[0] == 0x01u);
    assert(apple_charge_limit_failsafe_restore(&clim, &smc) == APPLE_SMC_OK);
    assert(chte_e->data[0] == 0x00u && !clim.inhibiting);

    /* 3b. Write-failure cascade: CH0C size 1 exists but write fails -> cascades cleanly to CHTE,
     *     then when CHTE write also fails -> cascades cleanly to CH0B! */
    mock_smc_hw_t casc_hw;
    memset(&casc_hw, 0, sizeof(casc_hw));
    mock_smc_set_u32(&casc_hw, APPLE_SMC_KEY_NKEY, 400u);
    mock_smc_set_u8(&casc_hw, APPLE_SMC_KEY_CH0C, 0x00u);
    mock_smc_set_u32(&casc_hw, APPLE_SMC_KEY_CHTE, 0u);
    mock_smc_set_u8(&casc_hw, APPLE_SMC_KEY_CH0B, 0x00u);
    casc_hw.fail_write_key = APPLE_SMC_KEY_CH0C;

    smc_ops.ctx = &casc_hw;
    apple_smc_dev_t casc_smc;
    assert(apple_smc_init(&casc_smc, &smc_ops) == APPLE_SMC_OK);

    apple_charge_limit_t clim_c;
    apple_charge_limit_init(&clim_c);
    apple_charge_limit_probe_hw(&clim_c, &casc_smc);
    assert(!clim_c.chte_mode && !clim_c.ch0b_mode);
    assert(apple_charge_limit_configure(&clim_c, &casc_smc, 80u, 5u, 0u) == APPLE_SMC_OK);
    assert(apple_charge_limit_update(&clim_c, &casc_smc, true, 85u) == APPLE_SMC_OK);
    /* CH0C write failed -> cascaded cleanly to 4-byte CHTE */
    assert(clim_c.chte_mode && !clim_c.ch0b_mode && clim_c.inhibiting);
    assert(mock_smc_find(&casc_hw, APPLE_SMC_KEY_CHTE)->data[0] == 0x01u);

    /* Now inject CHTE write failure and remove CH0C (zero-size) -> cascades cleanly to CH0B! */
    mock_smc_set_key(&casc_hw, APPLE_SMC_KEY_CH0C, APPLE_SMC_TYPE_UI8, NULL, 0u);
    casc_hw.fail_write_key = APPLE_SMC_KEY_CHTE;
    assert(apple_charge_limit_failsafe_restore(&clim_c, &casc_smc) == APPLE_SMC_OK);
    assert(!clim_c.chte_mode && clim_c.ch0b_mode && !clim_c.inhibiting);
    assert(mock_smc_find(&casc_hw, APPLE_SMC_KEY_CH0B)->data[0] == 0x00u);

    printf("[PASS] test_m4_smc_profiles_irq_filter_and_fw27_charge_limit (T8132/T6040 profiles, SPI 725/999 filter, FW 27.0 zero-size CH0C/CH0B + CHTE cascade)\n");
}

static void test_m8c_atc_monitor_vdm_tx_and_fpe2_fan(void)
{
    /* 1. Real +0x20000/+0x20008/+0x2000C AtcPhy offsets + monitor_only write gating + Mac16,13 T8132 bases */
    assert(APPLE_ATC_REG_POWER_CTRL == 0x20000u);
    assert(APPLE_ATC_REG_ACIOPHY_CROSSBAR == 0x20008u && APPLE_ATC_REG_CROSSBAR == 0x20008u);
    assert(APPLE_ATC_REG_PIPEHANDLER_MUX_CTRL == 0x2000Cu);
    assert(APPLE_ATC_MMIO_MIN_SIZE == 0x20200ULL);
    assert(APPLE_SPMI_T8132_NUB_A0_BASE == 0x388908000ULL);
    assert(APPLE_SPMI_T8132_NUB_A1_BASE == 0x388A08000ULL);
    assert(apple_spmi_is_aux_mmio_base(0x509184000ULL));
    assert(apple_spmi_is_aux_mmio_base(0x509180000ULL));
    assert(apple_spmi_is_aux_mmio_base(0x509194000ULL));
    assert(apple_spmi_is_aux_mmio_base(0x509190000ULL));
    assert(apple_spmi_is_aux_mmio_base(0x388904000ULL));
    assert(apple_spmi_is_aux_mmio_base(0x388900000ULL));
    assert(apple_spmi_is_aux_mmio_base(0x388A04000ULL));
    assert(apple_spmi_is_aux_mmio_base(0x388A00000ULL));
    assert(!apple_spmi_is_aux_mmio_base(0x388908000ULL));
    assert(!apple_spmi_is_aux_mmio_base(0x235010000ULL));

    mock_atc_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.aperture_size = APPLE_ATC_T8132_CORE_MMIO_SIZE;
    apple_atc_mmio_ops_t atc_ops = {
        .read32      = mock_atc_read32,
        .write32     = mock_atc_write32,
        .udelay      = mock_atc_udelay,
        .region_size = mock_atc_region_size,
        .ctx         = &hw
    };

    /* Monitor-only Port 1: zero MMIO writes while monitor_only == true */
    apple_atc_phy_t phy1;
    assert(apple_atc_phy_init_monitor_only(&phy1, APPLE_SOC_T8132, 1u, &atc_ops) == APPLE_ATC_OK);
    assert(phy1.mmio_available && !phy1.mmio_protected && phy1.monitor_only);
    assert(hw.mmio_ops_count == 0u);

    apple_atc_config_t cfg = {
        .mode           = APPLE_ATC_MODE_DP_4LANE,
        .orientation    = APPLE_ATC_ORIENT_NORMAL,
        .pin_assignment = APPLE_DP_PIN_C,
        .link_rate      = APPLE_DP_LINK_RATE_HBR3,
        .enable_aux     = true
    };
    assert(apple_atc_phy_configure(&phy1, &cfg) == APPLE_ATC_OK);
    assert(apple_atc_phy_set_hpd(&phy1, APPLE_DP_HPD_HIGH) == APPLE_ATC_OK);
    assert(hw.mmio_ops_count == 0u); /* Software-only tracking while monitor_only == true */

    /* Unlock !monitor_only on non-Port-0 -> real +0x20008 ACIOPHY_CROSSBAR & +0x2000C PIPEHANDLER_MUX_CTRL writes */
    assert(apple_atc_phy_set_monitor_only(&phy1, false) == APPLE_ATC_OK);
    assert(!phy1.monitor_only);
    assert(apple_atc_phy_configure(&phy1, &cfg) == APPLE_ATC_OK);
    assert(hw.mmio_ops_count > 0u);
    assert(hw.crossbar == (APPLE_ATC_CROSSBAR_PROTO_DP | APPLE_ATC_CROSSBAR_DP_BOTH_LANES));
    assert(hw.pipehandler_mux_ctrl == APPLE_ATC_PIPEHANDLER_MUX_DP);

    cfg.mode = APPLE_ATC_MODE_USB3_AND_DP_2LANE;
    cfg.pin_assignment = APPLE_DP_PIN_D;
    assert(apple_atc_phy_configure(&phy1, &cfg) == APPLE_ATC_OK);
    assert(hw.pipehandler_mux_ctrl == APPLE_ATC_PIPEHANDLER_MUX_USB3_DP);
    assert(apple_atc_phy_power_down(&phy1) == APPLE_ATC_OK);
    assert(hw.pipehandler_mux_ctrl == APPLE_ATC_PIPEHANDLER_MUX_OFF);

    /* Port 0 tether protection MUST remain immune to set_monitor_only(false)! */
    apple_atc_phy_t phy0;
    uint32_t ops_before = hw.mmio_ops_count;
    assert(apple_atc_phy_init_protected(&phy0, APPLE_SOC_T8132, 0u, &atc_ops) == APPLE_ATC_OK);
    assert(apple_atc_phy_set_monitor_only(&phy0, false) == APPLE_ATC_OK);
    assert(phy0.mmio_protected && phy0.monitor_only);
    assert(apple_atc_phy_configure(&phy0, &cfg) == APPLE_ATC_OK);
    assert(hw.mmio_ops_count == ops_before);

    /* 2. PD VDM Transmit + DBMa tether guard */
    mock_pd_hw_t pd_hw;
    memset(&pd_hw, 0, sizeof(pd_hw));
    pd_hw.mode   = APPLE_PD_MODE_APP;
    pd_hw.status = APPLE_PD_STATUS_PLUG_PRESENT | APPLE_PD_STATUS_DATA_ROLE_DFP;
    apple_pd_i2c_ops_t pd_ops = {
        .read_reg  = mock_pd_read,
        .write_reg = mock_pd_write,
        .ctx       = &pd_hw,
        .udelay    = NULL
    };

    apple_ucm_pd_port_t port1;
    assert(apple_ucm_pd_init(&port1, 1u, APPLE_CD3217_ADDR_PORT1, &pd_ops) == APPLE_PD_OK);
    assert(apple_ucm_pd_attach_atc_phy(&port1, &phy1) == APPLE_PD_OK);

    uint32_t vdm_hdr = ((uint32_t)APPLE_PD_SVID_DISPLAYPORT << APPLE_PD_VDM_SVID_SHIFT) |
                       APPLE_PD_VDM_STRUCTURED |
                       APPLE_PD_VDM_CMD_DP_CONFIGURE;
    uint32_t vdo0 = APPLE_PD_DP_CFG_SELECT_DP_UFP_D | ((uint32_t)APPLE_DP_PIN_C << APPLE_PD_DP_CFG_PIN_SHIFT);
    assert(apple_ucm_pd_tx_vdm(&port1, vdm_hdr, &vdo0, 1u) == APPLE_PD_OK);
    assert(pd_hw.last_executed_cmd == APPLE_PD_CMD_SEND_VDM);
    assert(pd_hw.data1_len == 9u && pd_hw.data1[0] == 0x10u);
    assert(port1.mux_mode == APPLE_MUX_DP_4LANE && port1.dp_pin_assignment == APPLE_DP_PIN_C);

    /* Reject VDM TX on DBMa tether port */
    pd_hw.mode = APPLE_PD_MODE_DBMA;
    apple_ucm_pd_port_t port0;
    assert(apple_ucm_pd_init(&port0, 0u, APPLE_CD3217_ADDR_PORT0, &pd_ops) == APPLE_PD_OK);
    assert(apple_ucm_pd_tx_vdm(&port0, vdm_hdr, &vdo0, 1u) == APPLE_PD_ERR_CMD_FAIL);

    /* 3. SMC smc_write_fan_target() type-aware fpe2 vs flt encoding (ZERO FPU) */
    mock_smc_hw_t fan_hw;
    memset(&fan_hw, 0, sizeof(fan_hw));
    mock_smc_set_u8(&fan_hw, APPLE_SMC_FOURCC('F', 'N', 'u', 'm'), 2u);
    /* Fan 0 uses fpe2 (14.2 BE), Fan 1 uses flt (IEEE-754 LE) */
    mock_smc_set_key(&fan_hw, APPLE_SMC_FOURCC('F', '0', 'M', 'n'), APPLE_SMC_TYPE_FPE2, NULL, 2u);
    {
        mock_smc_entry_t *e = mock_smc_find(&fan_hw, APPLE_SMC_FOURCC('F', '0', 'M', 'n'));
        e->data[0] = (uint8_t)(((1200u << 2) >> 8) & 0xFFu);
        e->data[1] = (uint8_t)((1200u << 2) & 0xFFu);
    }
    mock_smc_set_key(&fan_hw, APPLE_SMC_FOURCC('F', '0', 'M', 'x'), APPLE_SMC_TYPE_FPE2, NULL, 2u);
    {
        mock_smc_entry_t *e = mock_smc_find(&fan_hw, APPLE_SMC_FOURCC('F', '0', 'M', 'x'));
        e->data[0] = (uint8_t)(((5800u << 2) >> 8) & 0xFFu);
        e->data[1] = (uint8_t)((5800u << 2) & 0xFFu);
    }
    mock_smc_set_key(&fan_hw, APPLE_SMC_FOURCC('F', '0', 'T', 'g'), APPLE_SMC_TYPE_FPE2, NULL, 2u);
    mock_smc_set_u8(&fan_hw, APPLE_SMC_FOURCC('F', '0', 'M', 'd'), 0u);

    mock_smc_set_flt_f(&fan_hw, APPLE_SMC_FOURCC('F', '1', 'M', 'n'), 1200.0f);
    mock_smc_set_flt_f(&fan_hw, APPLE_SMC_FOURCC('F', '1', 'M', 'x'), 5800.0f);
    mock_smc_set_flt_f(&fan_hw, APPLE_SMC_FOURCC('F', '1', 'T', 'g'), 1200.0f);
    mock_smc_set_u8(&fan_hw, APPLE_SMC_FOURCC('F', '1', 'M', 'd'), 0u);

    /* Critical temperature 96.5 C triggers fail-safe max RPM (5800) write */
    mock_smc_set_flt_f(&fan_hw, APPLE_SMC_KEY_TP01, 96.5f);

    apple_smc_transport_ops_t smc_ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = mock_smc_on_note,
        .ctx             = &fan_hw
    };
    apple_smc_dev_t smc;
    assert(apple_smc_init(&smc, &smc_ops) == APPLE_SMC_OK);

    apple_fan_ctrl_t fctrl;
    assert(apple_fan_ctrl_init(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    assert(fctrl.fan_count == 2u);
    assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);

    /* Verify F0Tg written as 2-byte fpe2 (5800 << 2 = 23200 = 0x5AA0) */
    mock_smc_entry_t *f0tg = mock_smc_find(&fan_hw, APPLE_SMC_FOURCC('F', '0', 'T', 'g'));
    assert(f0tg != NULL && f0tg->size == 2u);
    assert((((uint16_t)f0tg->data[0] << 8) | f0tg->data[1]) == (uint16_t)(5800u << 2));

    /* Verify F1Tg written as 4-byte IEEE-754 flt (5800) */
    mock_smc_entry_t *f1tg = mock_smc_find(&fan_hw, APPLE_SMC_FOURCC('F', '1', 'T', 'g'));
    uint32_t decoded_f1 = 0u;
    assert(f1tg != NULL && f1tg->size == 4u);
    assert(apple_smc_decode_flt_u32(f1tg->data, &decoded_f1) && decoded_f1 == 5800u);

    printf("[PASS] test_m8c_atc_monitor_vdm_tx_and_fpe2_fan (AtcPhy +0x20000/+0x20008/+0x2000C, monitor_only, VDM TX, fpe2/flt F*Tg, Mac16,13 T8132 + SPMI aux guard)\n");
}

static void test_m4_live_battery_ac_unplug_and_power_state(void)
{
    /* Verify M4 SMC FourCCs & bitmask constants */
    char fcc[5];
    apple_smc_fourcc_to_str(APPLE_SMC_KEY_CHIS, fcc); assert(strcmp(fcc, "CHIS") == 0);
    apple_smc_fourcc_to_str(APPLE_SMC_KEY_CHCE, fcc); assert(strcmp(fcc, "CHCE") == 0);
    apple_smc_fourcc_to_str(APPLE_SMC_KEY_CHCC, fcc); assert(strcmp(fcc, "CHCC") == 0);
    apple_smc_fourcc_to_str(APPLE_SMC_KEY_CHSC, fcc); assert(strcmp(fcc, "CHSC") == 0);
    apple_smc_fourcc_to_str(APPLE_SMC_KEY_CH0R, fcc); assert(strcmp(fcc, "CH0R") == 0);
    apple_smc_fourcc_to_str(APPLE_SMC_KEY_CHNC, fcc); assert(strcmp(fcc, "CHNC") == 0);
    apple_smc_fourcc_to_str(APPLE_SMC_KEY_BSFC, fcc); assert(strcmp(fcc, "BSFC") == 0);
    apple_smc_fourcc_to_str(APPLE_SMC_KEY_ACST, fcc); assert(strcmp(fcc, "ACSt") == 0);

    /* Use strict key-size M2/M4 SMC mock (returns 0x87 on width mismatch, shmem for >4B CHNC) */
    mock_m2_smc_hw_t m4;
    memset(&m4, 0, sizeof(m4));
    m4.sram_base_pa    = APPLE_SMC_T8132_SRAM_BASE;
    m4.real_shmem_off  = 0x0200u;
    m4.strict_key_size = true;

    /* Live Mac16,13 (MacBook Air M4 / T8132): AC-N is static port count = 3; CH0I/ACIN absent (0x84)! */
    mock_smc_set_u32(&m4.base, APPLE_SMC_KEY_NKEY, 900u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_MSLD, 0u);
    mock_smc_set_u16(&m4.base, APPLE_SMC_KEY_B0AV, 12450u);
    mock_smc_set_s16(&m4.base, APPLE_SMC_KEY_B0AC, 2400);    /* +2.4 A charging */
    mock_smc_set_u16(&m4.base, APPLE_SMC_KEY_B0RM, 3500u);
    mock_smc_set_u16(&m4.base, APPLE_SMC_KEY_B0FC, 5000u);
    mock_smc_set_u16(&m4.base, APPLE_SMC_KEY_B0DC, 5100u);
    mock_smc_set_u16(&m4.base, APPLE_SMC_KEY_B0CT, 18u);
    mock_smc_set_u16(&m4.base, APPLE_SMC_KEY_BRSC, 70u);
    mock_smc_set_u32(&m4.base, APPLE_SMC_KEY_CHTE, 0u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_AC_N, 3u);      /* Static hardware charging ports = 3! */
    mock_smc_set_u32(&m4.base, APPLE_SMC_KEY_CHIS, 1u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHCE, 1u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHCC, 1u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHSC, 1u);
    mock_smc_set_hex32(&m4.base, APPLE_SMC_KEY_CH0R, 0u);
    mock_smc_set_hex64(&m4.base, APPLE_SMC_KEY_CHNC, 0ULL);
    {
        uint8_t z = 0u;
        mock_smc_set_key(&m4.base, APPLE_SMC_KEY_BSFC, APPLE_SMC_TYPE_FLAG, &z, 1u);
    }
    mock_smc_set_hex32(&m4.base, APPLE_SMC_KEY_ACST, APPLE_SMC_ACST_CAN_BOOT_IBOOT);

    apple_smc_transport_ops_t ops = {
        .send_msg        = mock_m2_smc_send,
        .recv_msg        = mock_m2_smc_recv,
        .shmem_read      = mock_m2_smc_shmem_read,
        .shmem_write     = mock_m2_smc_shmem_write,
        .on_notification = NULL,
        .ctx             = &m4,
        .udelay          = NULL
    };

    apple_smc_dev_t smc;
    assert(apple_smc_attach_running(&smc, &ops, APPLE_SMC_T8132_SRAM_BASE + m4.real_shmem_off) == APPLE_SMC_OK);

    /* Case 1: Plugged in & charging on M4 */
    apple_battery_status_t batt;
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online && batt.battery_present && !batt.charging_inhibited);
    assert(batt.power_state == (APPLE_BATT_POWER_ON_LINE | APPLE_BATT_CHARGING));
    assert(batt.rate_mw == 29880);
    assert(batt.estimated_runtime_sec == 0xFFFFFFFFu);

    /* Case 1b: BMS_BUSY bits in CH0R (bit 8) and CHNC (bit 23) MUST NOT inhibit AC or charging */
    mock_smc_set_hex32(&m4.base, APPLE_SMC_KEY_CH0R, APPLE_SMC_CH0R_BMS_BUSY_BIT);
    mock_smc_set_hex64(&m4.base, APPLE_SMC_KEY_CHNC, APPLE_SMC_CHNC_BMS_BUSY_BIT);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online && !batt.charging_inhibited);
    assert(batt.power_state == (APPLE_BATT_POWER_ON_LINE | APPLE_BATT_CHARGING));
    mock_smc_set_hex32(&m4.base, APPLE_SMC_KEY_CH0R, 0u);
    mock_smc_set_hex64(&m4.base, APPLE_SMC_KEY_CHNC, 0ULL);

    /* Case 2: Unplugged & discharging on M4 while AC-N STILL reports static 3! */
    mock_smc_set_u32(&m4.base, APPLE_SMC_KEY_CHIS, 0u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHCE, 0u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHCC, 0u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHSC, 0u);
    mock_smc_set_s16(&m4.base, APPLE_SMC_KEY_B0AC, -1400);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(!batt.ac_online);
    assert(batt.ac_adapter_count == 3u); /* Static port count preserved, NEVER forces AC online! */
    assert(batt.power_state == APPLE_BATT_DISCHARGING);
    assert((batt.power_state & (APPLE_BATT_POWER_ON_LINE | APPLE_BATT_CHARGING)) == 0u);
    assert(batt.rate_mw == -17430);
    assert(batt.estimated_runtime_sec == 9000u);

    /* Case 3a: Unplugged gas-gauge averaging lag (B0AC briefly > 0 right after unplug!) */
    mock_smc_set_s16(&m4.base, APPLE_SMC_KEY_B0AC, 1200);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(!batt.ac_online);
    assert(batt.power_state == APPLE_BATT_DISCHARGING);
    assert(batt.rate_mw == APPLE_BATT_UNKNOWN_RATE);
    assert((uint32_t)batt.rate_mw == 0x80000000u);
    assert(batt.estimated_runtime_sec == 0xFFFFFFFFu);

    /* Guard: APPLE_BATT_UNKNOWN_RATE must never poison sleep engine active_avg_mw */
    {
        apple_sleep_engine_t eng;
        assert(apple_sleep_init(&eng, NULL, NULL) == APPLE_SLEEP_OK);
        apple_sleep_batt_sample_t s = {
            .remaining_mah = batt.remaining_mah,
            .remaining_mwh = batt.capacity_mwh,
            .voltage_mv    = batt.voltage_mv,
            .current_ma    = batt.current_ma,
            .rate_mw       = batt.rate_mw,
            .ac_online     = batt.ac_online,
            .valid         = true
        };
        apple_sleep_record_power_sample(&eng, &s);
        assert(eng.active_avg_mw == 0u);
    }

    /* Case 3b: Unplugged gas-gauge averaging lag (B0AC == 0 right after unplug!) */
    mock_smc_set_s16(&m4.base, APPLE_SMC_KEY_B0AC, 0);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(!batt.ac_online);
    assert(batt.power_state == APPLE_BATT_DISCHARGING);
    assert(batt.rate_mw == 0);

    /* Case 4a: Full battery on AC via BSFC = 1 -> POWER_ON_LINE only */
    mock_smc_set_u32(&m4.base, APPLE_SMC_KEY_CHIS, 1u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHCE, 1u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHCC, 1u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHSC, 0u);
    mock_smc_set_s16(&m4.base, APPLE_SMC_KEY_B0AC, 0);
    mock_smc_set_u16(&m4.base, APPLE_SMC_KEY_B0RM, 5000u);
    mock_smc_set_u16(&m4.base, APPLE_SMC_KEY_BRSC, 100u);
    {
        uint8_t one = 1u;
        mock_smc_set_key(&m4.base, APPLE_SMC_KEY_BSFC, APPLE_SMC_TYPE_FLAG, &one, 1u);
    }
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online);
    assert(batt.power_state == APPLE_BATT_POWER_ON_LINE);

    /* Case 4b: Full battery on AC via CHNC bit 0 (BATTERY_FULL) with BSFC = 0 */
    {
        uint8_t z = 0u;
        mock_smc_set_key(&m4.base, APPLE_SMC_KEY_BSFC, APPLE_SMC_TYPE_FLAG, &z, 1u);
    }
    mock_smc_set_hex64(&m4.base, APPLE_SMC_KEY_CHNC, APPLE_SMC_CHNC_BATTERY_FULL_BIT);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online);
    assert(batt.power_state == APPLE_BATT_POWER_ON_LINE);

    /* Case 5: 80% charge-limit hold on AC (CHNC non-zero non-full, CHTE=1) */
    mock_smc_set_u16(&m4.base, APPLE_SMC_KEY_B0RM, 4000u);
    mock_smc_set_u16(&m4.base, APPLE_SMC_KEY_BRSC, 80u);
    mock_smc_set_u32(&m4.base, APPLE_SMC_KEY_CHTE, 1u);
    mock_smc_set_hex64(&m4.base, APPLE_SMC_KEY_CHNC, 0x0000000000000004ULL);
    mock_smc_set_s16(&m4.base, APPLE_SMC_KEY_B0AC, 0);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online && batt.charging_inhibited);
    assert(batt.power_state == APPLE_BATT_POWER_ON_LINE);

    /* Case 5b: 80% hold on AC while heavy load draws from battery (b0ac < 0) */
    mock_smc_set_s16(&m4.base, APPLE_SMC_KEY_B0AC, -300);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online);
    assert(batt.power_state == (APPLE_BATT_POWER_ON_LINE | APPLE_BATT_DISCHARGING));

    /* Case 6: CHIS!=0 overridden by CHCE==0, CHCC==0, and non-BMS_BUSY CH0R inhibit */
    mock_smc_set_u32(&m4.base, APPLE_SMC_KEY_CHTE, 0u);
    mock_smc_set_hex64(&m4.base, APPLE_SMC_KEY_CHNC, 0ULL);
    mock_smc_set_s16(&m4.base, APPLE_SMC_KEY_B0AC, -500);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHCE, 0u);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(!batt.ac_online && batt.power_state == APPLE_BATT_DISCHARGING);

    mock_smc_set_u8(&m4.base, APPLE_SMC_KEY_CHCE, 1u);
    mock_smc_set_u8(&m4.base, APPLE_SMC_KEY_CHCC, 0u);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(!batt.ac_online && batt.power_state == APPLE_BATT_DISCHARGING);

    mock_smc_set_u8(&m4.base, APPLE_SMC_KEY_CHCC, 1u);
    mock_smc_set_hex32(&m4.base, APPLE_SMC_KEY_CH0R, 0x00000001u); /* Adapter inhibit bit 0 */
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(!batt.ac_online && batt.charging_inhibited);
    assert(batt.power_state == APPLE_BATT_DISCHARGING);

    /* Case 6b: 2-byte M1/M2 CH0R width mismatch retry (0x87 -> GET_KEY_INFO -> 2B read) */
    {
        uint8_t ch0r_2b[2] = { 0x02u, 0x00u };
        mock_smc_set_key(&m4.base, APPLE_SMC_KEY_CH0R, APPLE_SMC_TYPE_HEX, ch0r_2b, 2u);
        assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
        assert(!batt.ac_online && batt.charging_inhibited);
        assert(batt.power_state == APPLE_BATT_DISCHARGING);
        mock_smc_set_hex32(&m4.base, APPLE_SMC_KEY_CH0R, 0u);
    }

    /* Case 7: ACSt bit 1 (CAN_BOOT_IBOOT == 0) triggers APPLE_BATT_CRITICAL even when SoC > 5% */
    mock_smc_set_u32(&m4.base, APPLE_SMC_KEY_CHIS, 0u);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHCE, 0u);
    mock_smc_set_hex32(&m4.base, APPLE_SMC_KEY_ACST, 0u);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(!batt.ac_online);
    assert(batt.power_state == (APPLE_BATT_DISCHARGING | APPLE_BATT_CRITICAL));
    mock_smc_set_hex32(&m4.base, APPLE_SMC_KEY_ACST, APPLE_SMC_ACST_CAN_BOOT_IBOOT);

    /* Case 8: Precedence fallback when CHIS/CHCE absent -> AC-W signed -1 beats AC-N=3, CHSC drives charging */
    mock_smc_del_key(&m4.base, APPLE_SMC_KEY_CHIS);
    mock_smc_del_key(&m4.base, APPLE_SMC_KEY_CHCE);
    mock_smc_del_key(&m4.base, APPLE_SMC_KEY_CHNC);
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_AC_W, 0xFFu); /* -1 = no active AC port */
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(!batt.ac_online && batt.power_state == APPLE_BATT_DISCHARGING);

    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_AC_W, 2u);    /* Port 2 active */
    mock_smc_set_u8(&m4.base,  APPLE_SMC_KEY_CHSC, 1u);
    mock_smc_set_s16(&m4.base, APPLE_SMC_KEY_B0AC, 0);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online && batt.power_state == (APPLE_BATT_POWER_ON_LINE | APPLE_BATT_CHARGING));

    printf("[PASS] test_m4_live_battery_ac_unplug_and_power_state (CHIS/CHCE/CHCC/CHSC/CH0R/CHNC/BSFC/ACSt, AC-N=3 unplug, B0AC lag, 80%% hold)\n");
}

typedef struct {
    mock_dvfs_hw_t base;
    uint32_t       written_pstates[APPLE_DVFS_MAX_CLUSTERS][32];
    uint32_t       written_count[APPLE_DVFS_MAX_CLUSTERS];
    bool           corrupt_readback_ctrl[APPLE_DVFS_MAX_CLUSTERS];
    bool           corrupt_readback_ps[APPLE_DVFS_MAX_CLUSTERS];
} mock_dvfs_trace_hw_t;

static uint64_t mock_dvfs_trace_region_size(void *ctx, uint32_t cl)
{
    mock_dvfs_trace_hw_t *t = (mock_dvfs_trace_hw_t *)ctx;
    return mock_dvfs_region_size(&t->base, cl);
}

static uint64_t mock_dvfs_trace_read64(void *ctx, uint32_t cl, uint64_t off)
{
    mock_dvfs_trace_hw_t *t = (mock_dvfs_trace_hw_t *)ctx;
    uint64_t v = mock_dvfs_read64(&t->base, cl, off);
    if (off == APPLE_CLUSTER_PSTATE_OFF && (v & APPLE_CLUSTER_PSTATE_BUSY) == 0ULL) {
        if (t->corrupt_readback_ctrl[cl]) {
            v ^= (1ULL << 40); /* Flip unrelated control bit */
        }
        if (t->corrupt_readback_ps[cl]) {
            v = (v & ~APPLE_CLUSTER_PSTATE_DESIRED1_MASK) | 1ULL;
        }
    }
    return v;
}

static void mock_dvfs_trace_write64(void *ctx, uint32_t cl, uint64_t off, uint64_t val)
{
    mock_dvfs_trace_hw_t *t = (mock_dvfs_trace_hw_t *)ctx;
    if (off == APPLE_CLUSTER_PSTATE_OFF && (val & APPLE_CLUSTER_PSTATE_SET) != 0ULL) {
        if (t->written_count[cl] < 32u) {
            t->written_pstates[cl][t->written_count[cl]++] =
                (uint32_t)(val & APPLE_CLUSTER_PSTATE_DESIRED1_MASK);
        }
    }
    mock_dvfs_write64(&t->base, cl, off, val);
}

static void mock_dvfs_trace_udelay(void *ctx, uint32_t usec)
{
    mock_dvfs_trace_hw_t *t = (mock_dvfs_trace_hw_t *)ctx;
    mock_dvfs_udelay(&t->base, usec);
}

static void test_dvfs_t8132_sw_any_adt_opp_and_readback_safety(void)
{
    /* 1. M4 Pro Brava Chop MIDR 0x54/0x55 & M4 Donan 0x52/0x53 detection */
    assert(apple_dvfs_detect_soc(0x52u, 2u, 10u) == APPLE_SOC_T8132);
    assert(apple_dvfs_detect_soc(0x53u, 2u, 10u) == APPLE_SOC_T8132);
    assert(apple_dvfs_detect_soc(0x54u, 3u, 14u) == APPLE_SOC_T6040);
    assert(apple_dvfs_detect_soc(0x55u, 3u, 14u) == APPLE_SOC_T6040);

    mock_dvfs_trace_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.base.enforce_aperture = true;
    hw.base.aperture_size[0] = 0x40000ULL;
    hw.base.aperture_size[1] = 0x40000ULL;
    /* Match live M4 hardware CLUSTER_PSTATE where firmware leaves BIT(23) & BIT(42) set */
    hw.base.pstate_reg[0]    = APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL | APPLE_CLUSTER_PSTATE_M2_APSC_DIS | 5ULL;
    hw.base.pstate_reg[1]    = APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL | APPLE_CLUSTER_PSTATE_M2_APSC_DIS | 6ULL;

    apple_dvfs_mmio_ops_t ops = {
        .read64      = mock_dvfs_trace_read64,
        .write64     = mock_dvfs_trace_write64,
        .udelay      = mock_dvfs_trace_udelay,
        .ctx         = &hw,
        .region_size = mock_dvfs_trace_region_size
    };

    apple_dvfs_pep_t pep;
    assert(apple_dvfs_init(&pep, APPLE_SOC_T8132, &ops) == APPLE_DVFS_OK);
    assert(pep.profile.step_up_only);
    assert(pep.profile.preserve_fw_ctrl_bits);
    assert(pep.profile.boot_cpu_idx == 6u);
    assert(APPLE_DVFS_SWITCH_TIMEOUT_US == 2000u);
    assert(pep.clusters[0].warm_attached && pep.clusters[1].warm_attached);
    assert((hw.base.pstate_reg[0] & APPLE_CLUSTER_PSTATE_M2_APSC_DIS) != 0ULL);
    assert((hw.base.pstate_reg[1] & APPLE_CLUSTER_PSTATE_M2_APSC_DIS) != 0ULL);
    assert((hw.base.pstate_reg[0] & APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL) != 0ULL);
    assert((hw.base.pstate_reg[1] & APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL) != 0ULL);

    /* Verify raised 2000 us switch timeout handles a 1000 us M4 PLL/rail transition without failing */
    hw.base.busy_polls_remaining[1] = 1000u;
    assert(apple_dvfs_set_pstate_raw(&pep, 1u, 18u) == APPLE_DVFS_OK);
    assert(!pep.clusters[1].faulted);

    /* Verify exact T8132 Windows logical CPU -> (cluster, core) mapping with boot_cpu_idx = 6:
     *   Win CPU 0    -> _UID 6    -> P0 (cluster 1, core 0)
     *   Win CPU 1..6 -> _UID 0..5 -> E0..E5 (cluster 0, core 0..5)
     *   Win CPU 7..9 -> _UID 7..9 -> P1..P3 (cluster 1, core 1..3) */
    {
        static const uint32_t exp_cl[10]   = { 1u, 0u, 0u, 0u, 0u, 0u, 0u, 1u, 1u, 1u };
        static const uint32_t exp_core[10] = { 0u, 0u, 1u, 2u, 3u, 4u, 5u, 1u, 2u, 3u };
        for (uint32_t wcpu = 0u; wcpu < 10u; wcpu++) {
            uint32_t r_cl = 99u, r_core = 99u;
            assert(apple_dvfs_resolve_cpu_topology(&pep, wcpu, &r_cl, &r_core));
            assert(r_cl == exp_cl[wcpu] && r_core == exp_core[wcpu]);
        }
        uint32_t r_cl = 0u, r_core = 0u;
        assert(!apple_dvfs_resolve_cpu_topology(&pep, 10u, &r_cl, &r_core));
    }

    /* Boot stepped up +1 at a time: E0 5->6->7, P0 6->7->...->18 */
    assert(hw.written_count[0] == 2u);
    assert(hw.written_pstates[0][0] == 6u && hw.written_pstates[0][1] == 7u);
    assert(hw.written_count[1] == 12u);
    for (uint32_t i = 0u; i < 12u; i++) {
        assert(hw.written_pstates[1][i] == 7u + i);
    }

    uint32_t ps = 0u;
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 7u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u);

    /* 2. PR #90 direct-down jump (P18 -> P1 in 1 single write) + pre-write BUSY wait */
    hw.written_count[1] = 0u;
    hw.base.busy_polls_remaining[1] = 3u; /* Pre-write BUSY active before transition */
    assert(apple_dvfs_set_cluster_perf_pct(&pep, 1u, 0u) == APPLE_DVFS_OK);
    assert(hw.written_count[1] == 1u && hw.written_pstates[1][0] == 1u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 1u);

    /* Ramp back up P1 -> P18 strictly +1 at a time (17 steps) */
    hw.written_count[1] = 0u;
    assert(apple_dvfs_set_cluster_perf_pct(&pep, 1u, 100u) == APPLE_DVFS_OK);
    assert(hw.written_count[1] == 17u);
    for (uint32_t i = 0u; i < 17u; i++) {
        assert(hw.written_pstates[1][i] == 2u + i);
    }
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u);

    /* 3. PR #118 Active-Sibling SW_ANY Aggregation on T8132 (6E + 4P, boot_cpu_idx = 6):
     *    - P-core 0 (Win CPU 0, _UID=6) runs DWM/game thread at 100% (4104 MHz, P18).
     *    - Idle siblings P-cores 1, 2, 3 (Win CPUs 7, 8, 9, _UID=7..9) request 0% (912 MHz, P1).
     *    - P-cluster MUST remain locked at P18 (4104 MHz), never dragged down! */
    assert(apple_dvfs_set_cpu_perf_pct(&pep, 0u, 100u) == APPLE_DVFS_OK);
    assert(apple_dvfs_set_cpu_perf_pct(&pep, 7u, 0u)   == APPLE_DVFS_OK);
    assert(apple_dvfs_set_cpu_perf_pct(&pep, 8u, 0u)   == APPLE_DVFS_OK);
    assert(apple_dvfs_set_cpu_perf_pct(&pep, 9u, 0u)   == APPLE_DVFS_OK);
    assert(apple_dvfs_get_cluster_sw_any_perf_pct(&pep, 1u) == 100u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps) == 4104u);

    /* Idle sibling P-cores 2 & 3 enter C1 WFI: P-cluster still holds P18 (4104 MHz) */
    apple_cstate_t granted = APPLE_CSTATE_C0_ACTIVE;
    assert(apple_dvfs_core_idle_enter(&pep, 1u, 2u, APPLE_CSTATE_C1_WFI, &granted) == APPLE_DVFS_OK);
    assert(granted == APPLE_CSTATE_C1_WFI);
    assert(apple_dvfs_core_idle_enter(&pep, 1u, 3u, APPLE_CSTATE_C1_WFI, &granted) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u);

    /* Busy P-core 0 enters C1 WFI while P-core 1 requests 2616 MHz (P7):
     * idle P-core 0 is discounted -> cluster smoothly drops to P7 (2616 MHz)! */
    assert(apple_dvfs_set_core_perf_mhz(&pep, 1u, 1u, 2616u) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u); /* Core 0 still active! */
    assert(apple_dvfs_core_idle_enter(&pep, 1u, 0u, APPLE_CSTATE_C1_WFI, &granted) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 7u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps) == 2616u);

    /* P-core 0 wakes from idle -> SW_ANY immediately restores P18 (4104 MHz)! */
    assert(apple_dvfs_core_idle_exit(&pep, 1u, 0u) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps) == 4104u);

    /* Same SW_ANY check on E-cluster (6 cores, CPUs 0..5, 900..2808 MHz) */
    assert(apple_dvfs_set_core_perf_mhz(&pep, 0u, 0u, 2808u) == APPLE_DVFS_OK);
    for (uint32_t e = 1u; e < 6u; e++) {
        assert(apple_dvfs_set_core_perf_mhz(&pep, 0u, e, 900u) == APPLE_DVFS_OK);
    }
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 7u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[0].desc, ps) == 2808u);

    /* Single-thread utilization burst on T8132 BSP (Win CPU 0 = P0 _UID=6 @ 80%, all other 9 cores idle):
     * P-cluster bursts to safe cap 4.10 GHz (P18), E-cluster decays cleanly to 900 MHz (P1). */
    apple_dvfs_util_tracker_t tracker;
    apple_dvfs_util_tracker_init(&tracker);
    apple_cpu_time_sample_t samp[10];
    memset(samp, 0, sizeof(samp));
    uint32_t loads[APPLE_DVFS_MAX_CLUSTERS] = { 0u };
    assert(apple_dvfs_util_sample_and_govern(&pep, &tracker, samp, 10u, 50u, loads) == APPLE_DVFS_OK);
    for (int tick = 0; tick < 3; tick++) {
        for (uint32_t k = 0u; k < 10u; k++) {
            if (k == 0u) {
                samp[k].idle_100ns   += 100000ULL;
                samp[k].kernel_100ns += 100000ULL;
                samp[k].user_100ns   += 400000ULL; /* 80% busy on Win CPU 0 (P-core 0, _UID=6) */
            } else {
                samp[k].idle_100ns   += 500000ULL;
                samp[k].kernel_100ns += 500000ULL;
            }
        }
        assert(apple_dvfs_util_sample_and_govern(&pep, &tracker, samp, 10u, 50u, loads) == APPLE_DVFS_OK);
        assert(loads[0] == 0u && loads[1] == 80u);
    }
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 1u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps) == 4104u);

    /* Now burst Win CPU 6 (= E5, _UID=5) @ 80% while P-cores are idle:
     * E-cluster bursts to safe cap 2808 MHz (P7), P-cluster decays cleanly to 912 MHz (P1). */
    for (int tick = 0; tick < 3; tick++) {
        for (uint32_t k = 0u; k < 10u; k++) {
            if (k == 6u) {
                samp[k].idle_100ns   += 100000ULL;
                samp[k].kernel_100ns += 100000ULL;
                samp[k].user_100ns   += 400000ULL; /* 80% busy on Win CPU 6 (E-core 5, _UID=5) */
            } else {
                samp[k].idle_100ns   += 500000ULL;
                samp[k].kernel_100ns += 500000ULL;
            }
        }
        assert(apple_dvfs_util_sample_and_govern(&pep, &tracker, samp, 10u, 50u, loads) == APPLE_DVFS_OK);
        assert(loads[0] == 80u && loads[1] == 0u);
    }
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 7u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[0].desc, ps) == 2808u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 1u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps) == 912u);

    /* 4. PR #90 Live ADT OPP Parsing (Mac16,13 kHz pairs capped to safe E<=P7 2808 / P<=P18 4104) */
    static const uint32_t k_mac16_13_e_adt[16] = {
        900000u, 790u, 1080000u, 790u, 1476000u, 795u, 1860000u, 840u,
        2172000u, 885u, 2496000u, 930u, 2808000u, 1005u, 2892000u, 1005u
    };
    static const uint32_t k_mac16_13_p_adt[40] = {
        912000u, 790u,  1260000u, 790u,  1512000u, 790u,  1800000u, 820u,
        2088000u, 845u, 2352000u, 865u,  2616000u, 890u,  2868000u, 910u,
        3096000u, 940u, 3300000u, 975u,  3468000u, 980u,  3624000u, 1000u,
        3756000u, 1030u, 3876000u, 1060u, 3936000u, 1060u, 3984000u, 1060u,
        4044000u, 1060u, 4104000u, 1060u, 4416000u, 1125u, 4464000u, 1125u
    };
    assert(apple_dvfs_apply_adt_opp_pairs(&pep, 0u, k_mac16_13_e_adt, 8u) == APPLE_DVFS_OK);
    assert(apple_dvfs_apply_adt_opp_pairs(&pep, 1u, k_mac16_13_p_adt, 20u) == APPLE_DVFS_OK);
    assert(pep.clusters[0].adt_opp_applied && pep.clusters[0].skip_state_mask == 0u &&
           pep.clusters[0].desc.max_pstate == 7u && pep.clusters[0].desc.max_freq_mhz == 2808u);
    assert(pep.clusters[1].adt_opp_applied && pep.clusters[1].skip_state_mask == 0u &&
           pep.clusters[1].desc.max_pstate == 18u && pep.clusters[1].desc.max_freq_mhz == 4104u);

    /* Reject corrupt ADT OPP drop (< peak / 2) without mutating live OPP table */
    static const uint32_t k_corrupt_adt[6] = {
        900000u, 790u, 2800000u, 1005u, 1000000u, 900u
    };
    assert(apple_dvfs_apply_adt_opp_pairs(&pep, 0u, k_corrupt_adt, 3u) == APPLE_DVFS_ERR_RANGE);
    assert(pep.clusters[0].desc.max_pstate == 7u);

    /* Binned/dominated Hz ADT table: P4 (2400 MHz <= P3 2500 MHz) skipped, tail P6 (2800 <= P5 2850) trimmed */
    static const uint32_t k_dom_hz_adt[12] = {
        900000000u, 790u,
        1500000000u, 810u,
        2500000000u, 920u,
        2400000000u, 950u, /* P4 dominated by P3 */
        2850000000u, 1005u,
        2800000000u, 1020u /* P6 dominated tail -> trimmed */
    };
    assert(apple_dvfs_apply_adt_opp_pairs(&pep, 0u, k_dom_hz_adt, 6u) == APPLE_DVFS_OK);
    assert(pep.clusters[0].desc.max_pstate == 5u);
    assert(pep.clusters[0].skip_state_mask == (1u << 4));
    assert(apple_dvfs_set_pstate_raw(&pep, 0u, 4u) == APPLE_DVFS_ERR_RANGE);
    assert(apple_dvfs_mhz_to_pstate(&pep.clusters[0].desc, pep.clusters[0].skip_state_mask, 2420u) == 3u);

    uint32_t next_ps = 0u;
    assert(apple_dvfs_plan_next_step(&pep, 0u, 3u, 5u, &next_ps) && next_ps == 5u); /* Skips dominated P4! */

    hw.written_count[0] = 0u;
    assert(apple_dvfs_set_pstate_raw(&pep, 0u, 1u) == APPLE_DVFS_OK);
    hw.written_count[0] = 0u;
    assert(apple_dvfs_set_pstate_raw(&pep, 0u, 5u) == APPLE_DVFS_OK);
    /* Stepped 2 -> 3 -> 5 (skipped dominated P4!) */
    assert(hw.written_count[0] == 3u &&
           hw.written_pstates[0][0] == 2u &&
           hw.written_pstates[0][1] == 3u &&
           hw.written_pstates[0][2] == 5u);

    /* 5. PR #90 Readback Verification & Per-Cluster Fail-Stop Latch */
    hw.corrupt_readback_ctrl[0] = true;
    assert(apple_dvfs_set_pstate_raw(&pep, 0u, 1u) == APPLE_DVFS_ERR_HW_FAULT);
    assert(pep.clusters[0].faulted);
    hw.corrupt_readback_ctrl[0] = false;

    /* Once faulted, cluster 0 stays fail-stop with zero further MMIO writes; cluster 1 remains healthy! */
    uint32_t w0_before = hw.base.mmio_write_count[0];
    assert(apple_dvfs_set_pstate_raw(&pep, 0u, 2u) == APPLE_DVFS_ERR_HW_FAULT);
    assert(hw.base.mmio_write_count[0] == w0_before);
    assert(!pep.clusters[1].faulted);
    assert(apple_dvfs_set_pstate_raw(&pep, 1u, 10u) == APPLE_DVFS_OK);
    assert(apple_dvfs_set_pstate_raw(&pep, 1u, 18u) == APPLE_DVFS_OK);
    assert(apple_dvfs_set_pstate_raw(&pep, 1u, 19u) == APPLE_DVFS_ERR_RANGE);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u);

    printf("[PASS] test_dvfs_t8132_sw_any_adt_opp_and_readback_safety (T8132 6E+4P E<=P7/P<=P18 SW_ANY, +1 step-up, live ADT SkipStateMask, readback fail-stop)\n");
}

static void test_m4_t8132_thermal_sensors_gpu_filter_and_acpi_ema_guard(void)
{
    /* 1. Verify FourCC macros for all added M4 T8132 middle-of-triplet + virtual/board keys */
    assert(APPLE_SMC_KEY_TE09 == APPLE_SMC_FOURCC('T', 'e', '0', '9'));
    assert(APPLE_SMC_KEY_TE0H == APPLE_SMC_FOURCC('T', 'e', '0', 'H'));
    assert(APPLE_SMC_KEY_TE0S == APPLE_SMC_FOURCC('T', 'e', '0', 'S'));
    assert(APPLE_SMC_KEY_TP0V == APPLE_SMC_FOURCC('T', 'p', '0', 'V'));
    assert(APPLE_SMC_KEY_TP0Y == APPLE_SMC_FOURCC('T', 'p', '0', 'Y'));
    assert(APPLE_SMC_KEY_TP0b == APPLE_SMC_FOURCC('T', 'p', '0', 'b'));
    assert(APPLE_SMC_KEY_TP0e == APPLE_SMC_FOURCC('T', 'p', '0', 'e'));
    assert(APPLE_SMC_KEY_TP1B == APPLE_SMC_FOURCC('T', 'p', '1', 'B'));
    assert(APPLE_SMC_KEY_TP1F == APPLE_SMC_FOURCC('T', 'p', '1', 'F'));
    assert(APPLE_SMC_KEY_TP1R == APPLE_SMC_FOURCC('T', 'p', '1', 'R'));
    assert(APPLE_SMC_KEY_TVD0 == APPLE_SMC_FOURCC('T', 'V', 'D', '0'));
    assert(APPLE_SMC_KEY_TCMb == APPLE_SMC_FOURCC('T', 'C', 'M', 'b'));

    /* 2. M4 T8132 SMC thermal polling: reads middle-of-triplet keys, MUST ignore Tp02 & Tp0f
     *    (3rd-of-triplet extrapolated peak keys) AND reject powered-off GPU < 10.0 C placeholders! */
    mock_smc_hw_t m4_hw;
    memset(&m4_hw, 0, sizeof(m4_hw));
    mock_smc_set_u32(&m4_hw, APPLE_SMC_KEY_NKEY, 940u);
    mock_smc_set_u8(&m4_hw, APPLE_SMC_KEY_FNUM, 0u); /* Fanless MacBook Air M4 */

    /* Populate M4 T8132 middle-of-triplet CPU keys */
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TE05, 58.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TE09, 61.5f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TE0H, 60.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TE0S, 59.2f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP01, 67.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP05, 68.5f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP09, 71.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP0D, 69.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP0H, 70.5f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP0L, 66.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP0V, 74.2f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP0Y, 72.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP0b, 75.8f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP0e, 73.4f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP1B, 76.5f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP1F, 77.3f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP1R, 78.4f);
    /* Plant 3rd-of-triplet extrapolated peak spikes on Tp02 and Tp0f: MUST NEVER be picked! */
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP02, 118.5f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP0f, 122.0f);
    /* Powered-off GPU placeholder readings (< 10.0 C): MUST NOT set gpu_valid! */
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG05, 0.1f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG0D, 0.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG0L, 9.9f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TB0T, 32.5f);

    apple_smc_transport_ops_t m4_ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = NULL,
        .ctx             = &m4_hw,
        .udelay          = NULL
    };

    apple_smc_dev_t m4_smc;
    assert(apple_smc_init(&m4_smc, &m4_ops) == APPLE_SMC_OK);

    apple_thermal_snapshot_t th;
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(m4_smc.m4_cpu_keys_present);
    assert(th.cpu_valid && th.cpu_deci_c == 784); /* Tp1R=78.4 C, NOT Tp02=118.5 or Tp0f=122.0! */
    assert(!th.gpu_valid && th.gpu_deci_c == 0);  /* All Tg* < 10.0 C rejected as powered-off! */
    assert(th.battery_valid && th.battery_deci_c == 325);
    assert(th.peak_deci_c == 784);

    /* Second poll (cached absent mask): Tp0e rises to 84.6 C, GPU wakes to >= 10.0 C (not cached absent!) */
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP0e, 84.6f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG05, 10.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG0D, 43.6f);
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(th.cpu_valid && th.cpu_deci_c == 846);
    assert(th.gpu_valid && th.gpu_deci_c == 436);
    assert(th.peak_deci_c == 846);

    /* Exact GPU boundary check: 10.0 C (100 dC) accepted; 9.9 C (99 dC) rejected */
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG0D, 0.1f);
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(th.gpu_valid && th.gpu_deci_c == 100);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG05, 9.9f);
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(!th.gpu_valid);

    /* 3. M2 fallback preserving Tp0f when NO M4-exclusive key exists (still rejecting Tp02!) */
    mock_smc_hw_t m2_hw;
    memset(&m2_hw, 0, sizeof(m2_hw));
    mock_smc_set_u32(&m2_hw, APPLE_SMC_KEY_NKEY, 612u);
    mock_smc_set_flt_f(&m2_hw, APPLE_SMC_KEY_TP1h, 41.5f);
    mock_smc_set_flt_f(&m2_hw, APPLE_SMC_KEY_TP0f, 48.7f);
    mock_smc_set_flt_f(&m2_hw, APPLE_SMC_KEY_TP02, 115.0f); /* Must STILL be ignored on M2! */
    mock_smc_set_flt_f(&m2_hw, APPLE_SMC_KEY_TG0j, 39.2f);
    apple_smc_transport_ops_t m2_ops = m4_ops;
    m2_ops.ctx = &m2_hw;
    apple_smc_dev_t m2_smc;
    assert(apple_smc_init(&m2_smc, &m2_ops) == APPLE_SMC_OK);
    assert(apple_smc_read_thermals(&m2_smc, &th) == APPLE_SMC_OK);
    assert(!m2_smc.m4_cpu_keys_present);
    assert(th.cpu_valid && th.cpu_deci_c == 487); /* Tp0f preserved on M2, Tp02 ignored! */
    assert(th.gpu_valid && th.gpu_deci_c == 392);

    /* 4. Fanless M4 DVFS controller auto-selects M4 94/102/108/112 C curve (106 C -> 58%, 112 C -> 35%)! */
    apple_fan_ctrl_t fctrl;
    assert(apple_fan_ctrl_init(&fctrl, &m4_smc, NULL) == APPLE_SMC_OK);
    assert(fctrl.fan_count == 0u && fctrl.cfg.is_m4_fanless);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP1R, 106.0f);
    assert(apple_fan_ctrl_step(&fctrl, &m4_smc, &th) == APPLE_SMC_OK);
    assert(th.cpu_deci_c == 1060 && fctrl.recommended_dvfs_ceiling_pct == 58u);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP1R, 112.0f);
    for (int s = 0; s < 24; s++) {
        assert(apple_fan_ctrl_step(&fctrl, &m4_smc, &th) == APPLE_SMC_OK);
    }
    assert(th.cpu_deci_c == 1120 && fctrl.recommended_dvfs_ceiling_pct == 35u);

    /* 5. EMA Smoothing + 5-Sample Sustained >= 120.0 C Critical Guard for EL2 TMPC (0xF4008018) */
    assert(apple_thermal_filter_acpi_dk(NULL, 1250) == APPLE_THERMAL_ACPI_SAFE_CAP_DK);

    apple_thermal_acpi_filter_t flt;
    apple_thermal_acpi_filter_init(&flt);
    assert(!flt.seeded && flt.crit_streak == 0u);

    /* First valid sample seeds EMA directly: 60.0 C -> 3332 dK */
    assert(apple_thermal_filter_acpi_dk(&flt, 600) == 3332u);
    assert(flt.seeded && flt.ema_deci_c == 600 && flt.crit_streak == 0u);

    /* Second sample 80.0 C -> EMA = (3*600 + 800 + 2)/4 = 650 (65.0 C -> 3382 dK) */
    assert(apple_thermal_filter_acpi_dk(&flt, 800) == 3382u);
    assert(flt.ema_deci_c == 650 && flt.crit_streak == 0u);

    /* Sustained normal M4 fast-die-ctrl-loop load at 114.0 C (20 samples): NEVER exceeds 3812 dK (108.0 C)! */
    for (int s = 0; s < 20; s++) {
        uint32_t dk = apple_thermal_filter_acpi_dk(&flt, 1140);
        assert(dk <= APPLE_THERMAL_ACPI_SAFE_CAP_DK);
    }
    assert(flt.crit_streak == 0u);
    assert(apple_thermal_filter_acpi_dk(&flt, 1140) == APPLE_THERMAL_ACPI_SAFE_CAP_DK);

    /* 4-sample transient spike at 126.0 C (below 5-sample sustained threshold): stays clamped at 3812 dK! */
    for (uint32_t s = 1u; s <= 4u; s++) {
        uint32_t dk = apple_thermal_filter_acpi_dk(&flt, 1260);
        assert(flt.crit_streak == s);
        assert(dk == APPLE_THERMAL_ACPI_SAFE_CAP_DK);
    }
    /* One sample below 120.0 C resets crit_streak back to 0 and keeps clamp active */
    assert(apple_thermal_filter_acpi_dk(&flt, 1150) == APPLE_THERMAL_ACPI_SAFE_CAP_DK);
    assert(flt.crit_streak == 0u);

    /* True sustained runaway overheat: 5 consecutive 1 s samples >= 120.0 C unlock unclamped pass-through */
    apple_thermal_acpi_filter_init(&flt);
    assert(apple_thermal_filter_acpi_dk(&flt, 1260) == APPLE_THERMAL_ACPI_SAFE_CAP_DK);
    assert(apple_thermal_filter_acpi_dk(&flt, 1260) == APPLE_THERMAL_ACPI_SAFE_CAP_DK);
    assert(apple_thermal_filter_acpi_dk(&flt, 1260) == APPLE_THERMAL_ACPI_SAFE_CAP_DK);
    assert(apple_thermal_filter_acpi_dk(&flt, 1260) == APPLE_THERMAL_ACPI_SAFE_CAP_DK);
    assert(flt.crit_streak == 4u);
    /* Sample 5: crit_streak == 5 -> unclamped 126.0 C = 3992 dK (> M4 _CRT 3982 dK)! */
    uint32_t runaway_dk = apple_thermal_filter_acpi_dk(&flt, 1260);
    assert(flt.crit_streak == 5u && runaway_dk == 3992u);
    /* Upper bound clamp at 130.0 C = 4032 dK */
    assert(apple_thermal_filter_acpi_dk(&flt, 1300) <= APPLE_THERMAL_ACPI_MAX_DK);
    /* Drop below 120.0 C immediately resets streak and re-clamps to <= 3812 dK */
    assert(apple_thermal_filter_acpi_dk(&flt, 1180) == APPLE_THERMAL_ACPI_SAFE_CAP_DK);
    assert(flt.crit_streak == 0u);

    printf("[PASS] test_m4_t8132_thermal_sensors_gpu_filter_and_acpi_ema_guard (T8132 middle keys excl Tp02/Tp0f, M2 Tp0f fallback, GPU <10C reject, EMA+5-sample >=120C TMPC guard)\n");
}

/* ==========================================================================
 * 9. P0/P1 EL2 SENR Handoff, M4 Fanless Curve, EMA 125C, Battery Accuracy,
 *    Thermal Key-Info Caching & Sleep Display-Before-Kbd-BL Order Tests
 * ========================================================================== */

typedef struct {
    uint32_t scap;
    uint32_t therm_cap_pct;
    uint32_t standby_floor;
    uint32_t senr_caps;
    uint32_t read_count;
    uint32_t write_count;
    uint32_t therm_writes;
    uint32_t standby_writes;
} mock_el2_senr_t;

static uint32_t mock_senr_read32(void *ctx, uint32_t offset)
{
    mock_el2_senr_t *s = (mock_el2_senr_t *)ctx;
    s->read_count++;
    if (offset == APPLE_EL2_SENR_SCAP_OFF) {
        return s->scap;
    }
    if (offset == APPLE_EL2_SENR_THERM_CAP_PCT_OFF) {
        return s->therm_cap_pct;
    }
    if (offset == APPLE_EL2_SENR_STANDBY_FLOOR_OFF) {
        return s->standby_floor;
    }
    if (offset == APPLE_EL2_SENR_CAPS_OFF) {
        return s->senr_caps;
    }
    return 0u;
}

static void mock_senr_write32(void *ctx, uint32_t offset, uint32_t val)
{
    mock_el2_senr_t *s = (mock_el2_senr_t *)ctx;
    s->write_count++;
    if (offset == APPLE_EL2_SENR_THERM_CAP_PCT_OFF) {
        s->therm_cap_pct = val;
        s->therm_writes++;
    } else if (offset == APPLE_EL2_SENR_STANDBY_FLOOR_OFF) {
        s->standby_floor = val;
        s->standby_writes++;
    }
}

typedef struct {
    mock_dvfs_hw_t base;
    bool           wrote_since_arm[APPLE_DVFS_MAX_CLUSTERS];
    bool           simulate_el2_race_once[APPLE_DVFS_MAX_CLUSTERS];
    uint32_t       el2_race_pstate[APPLE_DVFS_MAX_CLUSTERS];
    bool           corrupt_ctrl_bits_once[APPLE_DVFS_MAX_CLUSTERS];
} mock_dvfs_coexist_hw_t;

static uint64_t mock_dvfs_coexist_read64(void *ctx, uint32_t cluster_idx, uint64_t offset)
{
    mock_dvfs_coexist_hw_t *c = (mock_dvfs_coexist_hw_t *)ctx;
    uint64_t val = mock_dvfs_read64(&c->base, cluster_idx, offset);
    if (offset == APPLE_CLUSTER_PSTATE_OFF &&
        c->wrote_since_arm[cluster_idx] &&
        (val & APPLE_CLUSTER_PSTATE_BUSY) == 0ULL) {
        c->wrote_since_arm[cluster_idx] = false;
        if (c->simulate_el2_race_once[cluster_idx]) {
            c->simulate_el2_race_once[cluster_idx] = false;
            /* Simulate EL2 CPPC writing a new P-state right after our write completed */
            c->base.pstate_reg[cluster_idx] =
                (c->base.pstate_reg[cluster_idx] & ~APPLE_CLUSTER_PSTATE_DESIRED1_MASK) |
                ((uint64_t)c->el2_race_pstate[cluster_idx] & APPLE_CLUSTER_PSTATE_DESIRED1_MASK);
            val = c->base.pstate_reg[cluster_idx];
        } else if (c->corrupt_ctrl_bits_once[cluster_idx]) {
            c->corrupt_ctrl_bits_once[cluster_idx] = false;
            c->base.pstate_reg[cluster_idx] ^= APPLE_CLUSTER_PSTATE_M2_APSC_DIS;
            val = c->base.pstate_reg[cluster_idx];
        }
    }
    return val;
}

static void mock_dvfs_coexist_write64(void *ctx, uint32_t cluster_idx, uint64_t offset, uint64_t val)
{
    mock_dvfs_coexist_hw_t *c = (mock_dvfs_coexist_hw_t *)ctx;
    mock_dvfs_write64(&c->base, cluster_idx, offset, val);
    if (offset == APPLE_CLUSTER_PSTATE_OFF) {
        c->wrote_since_arm[cluster_idx] = true;
    }
}

static uint64_t mock_dvfs_coexist_size(void *ctx, uint32_t cluster_idx)
{
    mock_dvfs_coexist_hw_t *c = (mock_dvfs_coexist_hw_t *)ctx;
    return mock_dvfs_region_size(&c->base, cluster_idx);
}

static void test_p0_p1_el2_senr_handoff_mhz_linear_and_recovery(void)
{
    /* 1. MHz-linear P-state mapping on M4 T8132 (PCPU 912..4104 MHz, 18 bins) */
    const apple_soc_dvfs_profile_t *m4_prof = apple_dvfs_get_soc_profile(APPLE_SOC_T8132);
    assert(m4_prof != NULL);
    const apple_cluster_desc_t *pdesc = &m4_prof->clusters[1];
    assert(apple_dvfs_perf_pct_to_pstate(pdesc, 100u) == 18u); /* 4104 MHz */
    assert(apple_dvfs_perf_pct_to_pstate(pdesc,  95u) == 15u); /* ~3944 -> P15 3936 MHz */
    assert(apple_dvfs_perf_pct_to_pstate(pdesc,  90u) == 13u); /* ~3785 -> P13 3756 MHz */
    assert(apple_dvfs_perf_pct_to_pstate(pdesc,  85u) == 12u); /* ~3625 -> P12 3624 MHz */
    assert(apple_dvfs_perf_pct_to_pstate(pdesc,  75u) == 10u); /* ~3306 -> P10 3300 MHz */
    assert(apple_dvfs_perf_pct_to_pstate(pdesc,  50u) ==  7u); /* ~2508 -> P7  2616 MHz */
    assert(apple_dvfs_perf_pct_to_pstate(pdesc,  35u) ==  5u); /* ~2029 -> P5  2088 MHz */
    assert(apple_dvfs_perf_pct_to_pstate(pdesc,   0u) ==  1u); /*  912 MHz */
    /* Reverse mapping is also MHz-linear */
    assert(apple_dvfs_pstate_to_perf_pct(pdesc, 10u) == 75u);  /* (3300-912)/3192 = 74.8% -> 75% */
    assert(apple_dvfs_pstate_to_perf_pct(pdesc, 18u) == 100u);
    assert(apple_dvfs_pstate_to_perf_pct(pdesc,  1u) == 0u);

    /* 2. New m1n1 advertising SENR_CAPS (+0x70) bit 0: EL2 owns thermal cap (+0x68) & standby floor (+0x6C) ->
     *    ZERO CLUSTER_PSTATE MMIO writes/reads on thermal clamp, recovery, or standby floor! */
    mock_dvfs_coexist_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    hw.base.enforce_aperture = true;
    hw.base.aperture_size[0] = 0x80000ULL;
    hw.base.aperture_size[1] = 0x80000ULL;
    hw.base.pstate_reg[0] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS | 4ULL;
    hw.base.pstate_reg[1] = APPLE_CLUSTER_PSTATE_M2_APSC_DIS | 18ULL;

    apple_dvfs_mmio_ops_t ops = {
        .read64      = mock_dvfs_coexist_read64,
        .write64     = mock_dvfs_coexist_write64,
        .udelay      = NULL,
        .ctx         = &hw,
        .region_size = mock_dvfs_coexist_size
    };

    apple_dvfs_pep_t pep;
    assert(apple_dvfs_init_passive(&pep, APPLE_SOC_T8132, &ops) == APPLE_DVFS_OK);
    assert(pep.el2_cppc_coexist);

    mock_el2_senr_t senr = {
        .scap          = 0u,
        .therm_cap_pct = 100u,
        .standby_floor = 0u,
        .senr_caps     = APPLE_EL2_SENR_CAP_CPPC_OWNS_THERM_STANDBY
    };
    apple_dvfs_senr_ops_t sops = {
        .read32  = mock_senr_read32,
        .write32 = mock_senr_write32,
        .ctx     = &senr
    };
    /* Without valid SCAP magic (0x424Cxxxx), SENR handoff stays safely disabled */
    apple_dvfs_bind_el2_senr(&pep, &sops);
    assert(!apple_dvfs_el2_owns_thermal_standby(&pep));

    /* With valid SCAP magic + SENR_CAPS bit 0, EL2 owns thermal ceiling & standby floor
     * and bind seeds clean boot state (100% ceiling, standby=0). */
    senr.scap = APPLE_EL2_SENR_MAGIC_VAL;
    apple_dvfs_bind_el2_senr(&pep, &sops);
    assert(apple_dvfs_el2_owns_thermal_standby(&pep));
    assert(senr.therm_cap_pct == 100u && senr.therm_writes == 1u);
    assert(senr.standby_floor == 0u && senr.standby_writes == 1u);

    uint32_t acc0 = hw.base.mmio_access_count[0];
    uint32_t acc1 = hw.base.mmio_access_count[1];

    /* Thermal ceiling 75% -> writes 75 to SENR +0x68 ONLY, zero CLUSTER_PSTATE access */
    assert(apple_dvfs_clamp_thermal_ceiling(&pep, 75u) == APPLE_DVFS_OK);
    assert(senr.therm_cap_pct == 75u && senr.therm_writes == 2u);
    assert(hw.base.mmio_access_count[0] == acc0 && hw.base.mmio_access_count[1] == acc1);
    assert(hw.base.mmio_write_count[0] == 0u && hw.base.mmio_write_count[1] == 0u);

    /* Standby floor engage & release -> writes 1 then 0 to SENR +0x6C ONLY, zero CLUSTER_PSTATE access */
    assert(apple_dvfs_set_standby_floor(&pep, true) == APPLE_DVFS_OK);
    assert(senr.standby_floor == 1u && senr.standby_writes == 2u);
    assert(pep.standby_floor_active);
    assert(apple_dvfs_set_standby_floor(&pep, false) == APPLE_DVFS_OK);
    assert(senr.standby_floor == 0u && senr.standby_writes == 3u);
    assert(!pep.standby_floor_active);

    /* Thermal ceiling lift to 100% -> writes 100 to SENR +0x68 ONLY, zero CLUSTER_PSTATE access */
    assert(apple_dvfs_clamp_thermal_ceiling(&pep, 100u) == APPLE_DVFS_OK);
    assert(senr.therm_cap_pct == 100u && senr.therm_writes == 3u);
    assert(hw.base.mmio_access_count[0] == acc0 && hw.base.mmio_access_count[1] == acc1);
    assert(hw.base.mmio_write_count[0] == 0u && hw.base.mmio_write_count[1] == 0u);

    /* 3. Older m1n1 (SENR_CAPS == 0) with EL2 CPPC coexist:
     *    - Standby floor engage -> clamps to P1; release -> cleanly restores P18 (NOT stuck at P1!)
     *    - Benign EL2 concurrent P-state readback mismatch NEVER latches cl->faulted = true!
     *    - Real control-bit corruption DOES latch cl->faulted = true! */
    senr.senr_caps = 0u;
    apple_dvfs_bind_el2_senr(&pep, &sops);
    assert(!apple_dvfs_el2_owns_thermal_standby(&pep));

    uint32_t ps = 0u;
    assert(apple_dvfs_set_standby_floor(&pep, true) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 1u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 1u);

    assert(apple_dvfs_set_standby_floor(&pep, false) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps) == APPLE_DVFS_OK && ps == 4u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u);

    /* Benign concurrent EL2 CPPC readback race (EL2 changed P-state to P12 while control bits intact) */
    hw.simulate_el2_race_once[1] = true;
    hw.el2_race_pstate[1] = 12u;
    assert(apple_dvfs_clamp_thermal_ceiling(&pep, 75u) == APPLE_DVFS_OK);
    assert(!pep.clusters[1].faulted);

    /* Lift back to 100% cleanly restores pre-clamp P18 */
    assert(apple_dvfs_clamp_thermal_ceiling(&pep, 100u) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 18u);
    assert(!pep.clusters[1].faulted);

    /* Genuine hardware control-bit corruption STILL latches faulted = true */
    hw.corrupt_ctrl_bits_once[1] = true;
    assert(apple_dvfs_clamp_thermal_ceiling(&pep, 75u) == APPLE_DVFS_ERR_HW_FAULT);
    assert(pep.clusters[1].faulted);

    printf("[PASS] test_p0_p1_el2_senr_handoff_mhz_linear_and_recovery (SENR +0x68/+0x6C/+0x70, MHz-linear T8132, older-m1n1 restore, benign race non-fault)\n");
}

static void test_p0_p1_m4_fanless_curve_ema_gpu_soak_and_125c_convergence(void)
{
    /* 1. Unified M4 fanless curve: 94 C->100%, 102 C->75%, 108 C->50%, 112 C->35%, 3 C hyst */
    apple_fan_ctrl_t fctrl;
    memset(&fctrl, 0, sizeof(fctrl));
    apple_fan_ctrl_config_for_soc(&fctrl.cfg, 0x8132u);
    assert(fctrl.cfg.is_m4_fanless);
    assert(fctrl.cfg.fanless_start_dc == 940);
    assert(fctrl.cfg.fanless_mid_dc   == 1020);
    assert(fctrl.cfg.fanless_high_dc  == 1080);
    assert(fctrl.cfg.fanless_max_dc   == 1120);

    apple_dvfs_pep_t m4_pep;
    memset(&m4_pep, 0, sizeof(m4_pep));
    m4_pep.profile     = *apple_dvfs_get_soc_profile(APPLE_SOC_T8132);
    m4_pep.initialized = true;

    /* Both apple_fan_ctrl_eval_fanless_temp and apple_dvfs_eval_thermal_temp MUST agree identically! */
    const int32_t temps[]     = { 850, 940, 980, 1020, 1050, 1080, 1100, 1120, 1150 };
    const uint32_t expected[] = { 100u, 100u, 87u, 75u, 62u, 50u, 42u, 35u, 35u };
    for (size_t i = 0u; i < sizeof(temps) / sizeof(temps[0]); i++) {
        uint32_t c_fan = apple_fan_ctrl_eval_fanless_temp(&fctrl, temps[i], false);
        uint32_t c_pep = apple_dvfs_eval_thermal_temp(&m4_pep, temps[i], false);
        assert(c_fan == expected[i]);
        assert(c_pep == expected[i]);
    }

    /* Cooling hysteresis: 93 C stays slightly throttled; <= 91.0 C (94.0 - 3.0 C) unlocks 100% */
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 930, false) < 100u);
    assert(apple_dvfs_eval_thermal_temp(&m4_pep, 930, false) < 100u);
    assert(apple_fan_ctrl_eval_fanless_temp(&fctrl, 910, false) == 100u);
    assert(apple_dvfs_eval_thermal_temp(&m4_pep, 910, false) == 100u);

    /* 2. EMA spike rejection + GPU soak weighting: eff_temp = max(cpu_ema, gpu_ema - 5.0 C) */
    memset(&fctrl, 0, sizeof(fctrl));
    apple_fan_ctrl_config_for_soc(&fctrl.cfg, 0x8132u);

    apple_thermal_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.cpu_valid = true;
    snap.gpu_valid = true;
    snap.cpu_deci_c = 820;  /* 82.0 C */
    snap.gpu_deci_c = 950;  /* 95.0 C GPU gaming soak -> weighted = 90.0 C <= 94.0 C! */
    snap.peak_deci_c = 950;
    assert(apple_fan_ctrl_eval_fanless_snapshot(&fctrl, &snap, false) == 100u);
    assert(fctrl.last_weighted_temp_dc == 900);

    /* Single-sample CPU spike to 105.0 C: EMA moves 82.0 -> 87.8 C <= 94.0 C -> stays 100%! */
    snap.cpu_deci_c = 1050;
    snap.peak_deci_c = 1050;
    assert(apple_fan_ctrl_eval_fanless_snapshot(&fctrl, &snap, false) == 100u);
    assert(fctrl.cpu_ema_dc == 878);

    /* Sustained GPU soak to 107.0 C with CPU at 88.0 C -> gpu_ema - 5.0 C reaches 102.0 C -> 75% */
    snap.cpu_deci_c = 880;
    snap.gpu_deci_c = 1070;
    snap.peak_deci_c = 1070;
    for (int s = 0; s < 30; s++) {
        (void)apple_fan_ctrl_eval_fanless_snapshot(&fctrl, &snap, false);
    }
    assert(fctrl.gpu_ema_dc == 1070 && fctrl.last_weighted_temp_dc == 1020);
    assert(fctrl.recommended_dvfs_ceiling_pct == 75u);

    /* GPU powers off -> gpu_ema_seeded clears so CPU EMA alone drives recovery */
    snap.gpu_valid = false;
    snap.cpu_deci_c = 880;
    snap.peak_deci_c = 880;
    assert(apple_fan_ctrl_eval_fanless_snapshot(&fctrl, &snap, false) == 100u);
    assert(!fctrl.gpu_ema_seeded && fctrl.last_weighted_temp_dc == 880);

    /* 3. EMA 125.0 C convergence (zero fixed-point stall at 124.9 C) + crit_streak >= 5 max(ema, raw_dc) */
    apple_thermal_acpi_filter_t flt;
    apple_thermal_acpi_filter_init(&flt);
    (void)apple_thermal_filter_acpi_dk(&flt, 1249);
    assert(flt.ema_deci_c == 1249);
    /* Next sample at 125.0 C MUST step strictly to 1250 (NEVER stall at 1249!) */
    (void)apple_thermal_filter_acpi_dk(&flt, 1250);
    assert(flt.ema_deci_c == 1250);
    /* Downward step 125.0 -> 124.9 C MUST also step strictly to 1249 (zero downward stall!) */
    (void)apple_thermal_filter_acpi_dk(&flt, 1249);
    assert(flt.ema_deci_c == 1249);

    /* Rapid runaway from 90.0 C -> 5 consecutive samples at 125.0 C:
     * EMA is still ~116.7 C at sample 5, yet max(ema, raw_dc) emits 125.0 C (3982 dK) to trip _CRT promptly! */
    apple_thermal_acpi_filter_init(&flt);
    assert(apple_thermal_filter_acpi_dk(&flt, 900) == 3632u);
    for (uint32_t s = 1u; s <= 4u; s++) {
        uint32_t dk = apple_thermal_filter_acpi_dk(&flt, 1250);
        assert(flt.crit_streak == s);
        assert(dk <= APPLE_THERMAL_ACPI_SAFE_CAP_DK);
    }
    uint32_t trip_dk = apple_thermal_filter_acpi_dk(&flt, 1250);
    assert(flt.crit_streak == 5u);
    assert(flt.ema_deci_c < 1250);
    assert(trip_dk == 3982u); /* 125.0 C == M4 TZ00._CRT! */
    /* Read-only getter returns cached filtered output without mutating crit_streak */
    assert(apple_thermal_filter_get_acpi_dk(&flt) == 3982u);
    assert(flt.crit_streak == 5u);

    printf("[PASS] test_p0_p1_m4_fanless_curve_ema_gpu_soak_and_125c_convergence (M4 94/102/108/112 C, EMA+GPU soak, zero 124.9 C stall, 5-sample _CRT trip)\n");
}

static void test_p1_battery_gaming_discharge_ch0r_32bit_b0dv_and_key_cache(void)
{
    mock_smc_hw_t hw;
    memset(&hw, 0, sizeof(hw));

    mock_smc_set_u32(&hw, APPLE_SMC_KEY_NKEY, 900u);
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0AV, 12600u);
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0DV, 11400u); /* Nominal design voltage */
    mock_smc_set_s16(&hw, APPLE_SMC_KEY_B0AC, -1800);  /* Heavy gaming draw exceeding 30 W charger! */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0RM, 4000u);
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0FC, 5000u);
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0DC, 5100u);
    mock_smc_set_u32(&hw, APPLE_SMC_KEY_CHIS, 1u);
    mock_smc_set_u8(&hw,  APPLE_SMC_KEY_CHCE, 1u);
    mock_smc_set_u8(&hw,  APPLE_SMC_KEY_CHCC, 1u);
    mock_smc_set_u8(&hw,  APPLE_SMC_KEY_CHSC, 1u);
    mock_smc_set_hex32(&hw, APPLE_SMC_KEY_CH0R, 0u);
    mock_smc_set_hex64(&hw, APPLE_SMC_KEY_CHNC, 0ULL);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TE09, 64.0f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TP0V, 71.5f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TG05, 68.0f);
    {
        uint8_t sp78_34c[2] = { 34u, 0u };
        mock_smc_set_key(&hw, APPLE_SMC_KEY_TB0T, APPLE_SMC_TYPE_SP78, sp78_34c, 2u);
    }

    apple_smc_transport_ops_t ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = NULL,
        .ctx             = &hw,
        .udelay          = NULL
    };

    apple_smc_dev_t smc;
    assert(apple_smc_init(&smc, &ops) == APPLE_SMC_OK);

    /* 1. AC online + b0ac < 0 with chnc==0 & chsc==1 -> POWER_ON_LINE | DISCHARGING (NEVER CHARGING!) */
    apple_battery_status_t batt;
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online);
    assert(batt.power_state == (APPLE_BATT_POWER_ON_LINE | APPLE_BATT_DISCHARGING));
    assert((batt.power_state & APPLE_BATT_CHARGING) == 0u);
    assert(batt.rate_mw == -22680);
    assert(batt.capacity_mwh == 45600u);       /* 4000 * 11400 / 1000 */
    assert(batt.full_charge_mwh == 57000u);    /* 5000 * 11400 / 1000 */
    assert(batt.design_capacity_mwh == 58140u);/* 5100 * 11400 / 1000 */

    /* 2. Heavy gaming voltage sag (12600 -> 10500 mV): mWh capacity stays rock-solid (zero +/-15% swing!),
     *    while live voltage_mv & rate_mw accurately reflect 10500 mV. */
    mock_smc_set_u16(&hw, APPLE_SMC_KEY_B0AV, 10500u);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.voltage_mv == 10500u);
    assert(batt.rate_mw == -18900);
    assert(batt.capacity_mwh == 45600u);
    assert(batt.full_charge_mwh == 57000u);
    assert(batt.design_capacity_mwh == 58140u);

    /* 3. b0ac == 0 && chnc == 0: requires chsc != 0 before setting CHARGING! */
    mock_smc_set_s16(&hw, APPLE_SMC_KEY_B0AC, 0);
    mock_smc_set_u8(&hw,  APPLE_SMC_KEY_CHSC, 0u);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online && batt.power_state == APPLE_BATT_POWER_ON_LINE);

    mock_smc_set_u8(&hw,  APPLE_SMC_KEY_CHSC, 1u);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online && batt.power_state == (APPLE_BATT_POWER_ON_LINE | APPLE_BATT_CHARGING));

    /* 4. Full 32-bit CH0R inspection: upper-16 bit (1u << 16) inhibits AC, bit 8 BMS_BUSY alone does not */
    mock_smc_set_hex32(&hw, APPLE_SMC_KEY_CH0R, 0x00010000u);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(!batt.ac_online && batt.charging_inhibited);
    assert(batt.power_state == APPLE_BATT_DISCHARGING);

    mock_smc_set_hex32(&hw, APPLE_SMC_KEY_CH0R, APPLE_SMC_CH0R_BMS_BUSY_BIT);
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online && !batt.charging_inhibited);

    /* 5. Thermal SMC key-info caching: poll #1 probes GET_KEY_INFO, poll #2+ issues ZERO GET_KEY_INFO! */
    hw.get_key_info_count = 0u;
    apple_thermal_snapshot_t th;
    assert(apple_smc_read_thermals(&smc, &th) == APPLE_SMC_OK);
    assert(th.cpu_valid && th.cpu_deci_c == 715);
    assert(th.gpu_valid && th.gpu_deci_c == 680);
    assert(th.battery_valid && th.battery_deci_c == 340);
    uint32_t poll1_info = hw.get_key_info_count;
    assert(poll1_info > 0u);

    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TP0V, 79.2f);
    mock_smc_set_flt_f(&hw, APPLE_SMC_KEY_TG05, 73.4f);
    hw.get_key_info_count = 0u;
    assert(apple_smc_read_thermals(&smc, &th) == APPLE_SMC_OK);
    assert(hw.get_key_info_count == 0u); /* ZERO GET_KEY_INFO on poll #2 (halved mailbox round-trips!) */
    assert(th.cpu_valid && th.cpu_deci_c == 792);
    assert(th.gpu_valid && th.gpu_deci_c == 734);
    assert(th.battery_valid && th.battery_deci_c == 340);

    printf("[PASS] test_p1_battery_gaming_discharge_ch0r_32bit_b0dv_and_key_cache (AC+neg-current, b0ac=0+chsc, 32b CH0R, B0DV sag-free, 0 GET_KEY_INFO on poll 2)\n");
}

typedef struct {
    uint32_t events[16];
    uint32_t count;
    uint32_t disp_bl;
} mock_sleep_order_t;

static void mock_order_kbd_bl(void *ctx, bool suspend, uint16_t fade_ms)
{
    (void)fade_ms;
    mock_sleep_order_t *m = (mock_sleep_order_t *)ctx;
    if (m->count < 16u) {
        m->events[m->count++] = suspend ? 1u : 2u; /* 1=kbd_off, 2=kbd_on */
    }
}

static void mock_order_dvfs_floor(void *ctx, bool enable)
{
    mock_sleep_order_t *m = (mock_sleep_order_t *)ctx;
    if (m->count < 16u) {
        m->events[m->count++] = enable ? 3u : 4u; /* 3=dvfs_floor_on, 4=dvfs_floor_off */
    }
}

static int32_t mock_order_get_disp_bl(void *ctx)
{
    mock_sleep_order_t *m = (mock_sleep_order_t *)ctx;
    return (int32_t)m->disp_bl;
}

static void mock_order_set_disp_bl(void *ctx, uint32_t bl)
{
    mock_sleep_order_t *m = (mock_sleep_order_t *)ctx;
    m->disp_bl = bl;
    if (m->count < 16u) {
        m->events[m->count++] = (bl == 0u) ? 5u : 6u; /* 5=disp_off, 6=disp_on */
    }
}

static void test_p2_sleep_display_power_before_kbd_backlight_order(void)
{
    mock_sleep_order_t tr;
    memset(&tr, 0, sizeof(tr));
    tr.disp_bl = 200u;

    apple_sleep_platform_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.set_kbd_backlight_suspend = mock_order_kbd_bl;
    ops.set_dvfs_standby_floor    = mock_order_dvfs_floor;
    ops.get_display_bl            = mock_order_get_disp_bl;
    ops.set_display_bl            = mock_order_set_disp_bl;
    ops.ctx                       = &tr;

    /* 1. sleep_transition_to_display_off: display_power(false) BEFORE kbd_backlight(true) */
    apple_sleep_engine_t eng;
    assert(apple_sleep_init(&eng, &ops, NULL) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_display_state(&eng, APPLE_DISPLAY_STATE_OFF, 1000ULL, NULL) == APPLE_SLEEP_OK);
    assert(tr.count == 2u);
    assert(tr.events[0] == 5u); /* disp_off FIRST */
    assert(tr.events[1] == 1u); /* kbd_off SECOND */

    /* 2. sleep_transition_enter_standby: display_power(false) BEFORE kbd_backlight(true) -> dvfs_floor(true) */
    tr.count = 0u;
    tr.disp_bl = 180u;
    assert(apple_sleep_init(&eng, &ops, NULL) == APPLE_SLEEP_OK);
    assert(apple_sleep_on_low_power_epoch(&eng, true, 2000ULL, NULL) == APPLE_SLEEP_OK);
    assert(tr.count == 3u);
    assert(tr.events[0] == 5u); /* disp_off FIRST */
    assert(tr.events[1] == 1u); /* kbd_off SECOND */
    assert(tr.events[2] == 3u); /* dvfs_floor THIRD */

    printf("[PASS] test_p2_sleep_display_power_before_kbd_backlight_order (display blank strictly precedes kbd BL suspend)\n");
}

static void test_m4_t8132_gpu_thermal_keys_and_el2_publish(void)
{
    /* 1. Verify M4 T8132 GPU thermal FourCCs & expanded cache slot sizing */
    assert(APPLE_SMC_KEY_TG04 == APPLE_SMC_FOURCC('T', 'g', '0', '4'));
    assert(APPLE_SMC_KEY_TG0C == APPLE_SMC_FOURCC('T', 'g', '0', 'C'));
    assert(APPLE_SMC_KEY_TG16 == APPLE_SMC_FOURCC('T', 'g', '1', '6'));
    assert(APPLE_SMC_KEY_TG21 == APPLE_SMC_FOURCC('T', 'g', '2', '1'));
    assert(APPLE_SMC_KEY_TG33 == APPLE_SMC_FOURCC('T', 'g', '3', '3'));
    assert(APPLE_SMC_GPU_TEMP_KEY_COUNT == 11u);
    assert(APPLE_SMC_THERM_CACHE_COUNT == (APPLE_SMC_CPU_TEMP_KEY_COUNT + 11u +
                                           APPLE_SMC_BATT_TEMP_KEY_COUNT));

    /* 2. Pure M4 T8132 SMC mock: ONLY Tg04/Tg0C/Tg16/Tg21/Tg33 exist (no M1/M2 Tg05/Tg0D/Tg0j) */
    mock_smc_hw_t m4_hw;
    memset(&m4_hw, 0, sizeof(m4_hw));
    mock_smc_set_u32(&m4_hw, APPLE_SMC_KEY_NKEY, 940u);
    mock_smc_set_u8(&m4_hw, APPLE_SMC_KEY_FNUM, 0u);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TP0V, 62.5f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TB0T, 31.2f);
    /* Start with powered-off GPU (< 10.0 C placeholders) across all 5 M4 GPU keys */
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG04, 0.1f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG0C, 0.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG16, 9.9f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG21, 5.4f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG33, 8.8f);

    apple_smc_transport_ops_t m4_ops = {
        .send_msg        = mock_smc_send,
        .recv_msg        = mock_smc_recv,
        .shmem_read      = mock_smc_shmem_read,
        .shmem_write     = mock_smc_shmem_write,
        .on_notification = NULL,
        .ctx             = &m4_hw,
        .udelay          = NULL
    };

    apple_smc_dev_t m4_smc;
    assert(apple_smc_init(&m4_smc, &m4_ops) == APPLE_SMC_OK);

    /* Simulated EL2 0xF4008000 shared register page (offset 0x1C = APPLE_EL2_BL_OFF_GPU_TEMP) */
    uint32_t el2_bl_mmio[16];
    memset(el2_bl_mmio, 0, sizeof(el2_bl_mmio));
    const size_t el2_gpu_temp_idx = 0x1Cu / sizeof(uint32_t);

    /* Poll #1: powered-off placeholders (< 10.0 C) rejected; M1/M2 GPU keys (bits 0..5) cached absent */
    apple_thermal_snapshot_t th;
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(th.cpu_valid && th.cpu_deci_c == 625);
    assert(!th.gpu_valid && th.gpu_deci_c == 0 && th.gpu_deci_kelvin == 0u);
    assert((m4_smc.gpu_temp_absent_mask & 0x003Fu) == 0x003Fu);
    assert((m4_smc.gpu_temp_absent_mask & 0x07C0u) == 0u); /* Tg04..Tg33 present & cached! */
    if (th.gpu_valid) {
        el2_bl_mmio[el2_gpu_temp_idx] = th.gpu_deci_kelvin;
    }
    assert(el2_bl_mmio[el2_gpu_temp_idx] == 0u);

    /* Poll #2: GPU wakes up on M4 keys -> ZERO GET_KEY_INFO calls, non-zero GpuDc -> EL2 0xF400801C */
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG04, 51.2f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG0C, 54.8f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG16, 61.4f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG21, 58.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG33, 59.7f);
    m4_hw.get_key_info_count = 0u;
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(m4_hw.get_key_info_count == 0u); /* 0 GET_KEY_INFO on poll #2! */
    assert(th.gpu_valid && th.gpu_deci_c == 614);
    assert(th.gpu_deci_kelvin == 3346u); /* 61.4 C + 273.2 = 334.6 K */
    assert(th.peak_deci_c == 625);
    el2_bl_mmio[el2_gpu_temp_idx] = th.gpu_deci_kelvin;
    assert(el2_bl_mmio[el2_gpu_temp_idx] == 3346u);

    /* Verify each remaining M4 GPU sensor independently drives peak GpuDc & EL2 0xF400801C */
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG04, 63.5f);
    m4_hw.get_key_info_count = 0u;
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(m4_hw.get_key_info_count == 0u);
    assert(th.gpu_valid && th.gpu_deci_c == 635 && th.gpu_deci_kelvin == 3367u);
    assert(th.peak_deci_c == 635);

    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG0C, 66.1f);
    m4_hw.get_key_info_count = 0u;
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(m4_hw.get_key_info_count == 0u);
    assert(th.gpu_valid && th.gpu_deci_c == 661 && th.gpu_deci_kelvin == 3393u);

    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG21, 69.3f);
    m4_hw.get_key_info_count = 0u;
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(m4_hw.get_key_info_count == 0u);
    assert(th.gpu_valid && th.gpu_deci_c == 693 && th.gpu_deci_kelvin == 3425u);

    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG33, 74.8f);
    m4_hw.get_key_info_count = 0u;
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(m4_hw.get_key_info_count == 0u);
    assert(th.gpu_valid && th.gpu_deci_c == 748 && th.gpu_deci_kelvin == 3480u);
    el2_bl_mmio[el2_gpu_temp_idx] = th.gpu_deci_kelvin;
    assert(el2_bl_mmio[el2_gpu_temp_idx] == 3480u);

    /* Bogus/corrupt out-of-range reading on one sensor (200 C / -25 C) is rejected cleanly */
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG33, 200.0f);
    mock_smc_set_flt_f(&m4_hw, APPLE_SMC_KEY_TG21, -25.0f);
    m4_hw.get_key_info_count = 0u;
    assert(apple_smc_read_thermals(&m4_smc, &th) == APPLE_SMC_OK);
    assert(m4_hw.get_key_info_count == 0u);
    assert(th.gpu_valid && th.gpu_deci_c == 661); /* Falls back to highest valid Tg0C=66.1 C */

    /* Verify apple_fan_ctrl_step consumes M4 GPU sensors cleanly */
    apple_fan_ctrl_t fctrl;
    assert(apple_fan_ctrl_init(&fctrl, &m4_smc, NULL) == APPLE_SMC_OK);
    assert(apple_fan_ctrl_step(&fctrl, &m4_smc, &th) == APPLE_SMC_OK);
    assert(th.gpu_valid && th.gpu_deci_c == 661 && fctrl.gpu_ema_seeded && fctrl.gpu_ema_dc == 661);

    /* 3. M1 (Tg05) & M2 (Tg0j) GPU sensors remain 100% functional with 0 GET_KEY_INFO on poll #2 */
    mock_smc_hw_t m1_hw;
    memset(&m1_hw, 0, sizeof(m1_hw));
    mock_smc_set_u32(&m1_hw, APPLE_SMC_KEY_NKEY, 512u);
    mock_smc_set_flt_f(&m1_hw, APPLE_SMC_KEY_TP01, 52.0f);
    mock_smc_set_flt_f(&m1_hw, APPLE_SMC_KEY_TG05, 47.5f);
    apple_smc_transport_ops_t m1_ops = m4_ops;
    m1_ops.ctx = &m1_hw;
    apple_smc_dev_t m1_smc;
    assert(apple_smc_init(&m1_smc, &m1_ops) == APPLE_SMC_OK);
    assert(apple_smc_read_thermals(&m1_smc, &th) == APPLE_SMC_OK);
    assert(th.gpu_valid && th.gpu_deci_c == 475 && th.gpu_deci_kelvin == 3207u);
    assert((m1_smc.gpu_temp_absent_mask & 0x07C0u) == 0x07C0u); /* M4 GPU keys cached absent */
    mock_smc_set_flt_f(&m1_hw, APPLE_SMC_KEY_TG05, 52.3f);
    m1_hw.get_key_info_count = 0u;
    assert(apple_smc_read_thermals(&m1_smc, &th) == APPLE_SMC_OK);
    assert(m1_hw.get_key_info_count == 0u);
    assert(th.gpu_valid && th.gpu_deci_c == 523 && th.gpu_deci_kelvin == 3255u);

    mock_smc_hw_t m2_hw;
    memset(&m2_hw, 0, sizeof(m2_hw));
    mock_smc_set_u32(&m2_hw, APPLE_SMC_KEY_NKEY, 612u);
    mock_smc_set_flt_f(&m2_hw, APPLE_SMC_KEY_TP1h, 48.0f);
    mock_smc_set_flt_f(&m2_hw, APPLE_SMC_KEY_TG0j, 44.2f);
    apple_smc_transport_ops_t m2_ops = m4_ops;
    m2_ops.ctx = &m2_hw;
    apple_smc_dev_t m2_smc;
    assert(apple_smc_init(&m2_smc, &m2_ops) == APPLE_SMC_OK);
    assert(apple_smc_read_thermals(&m2_smc, &th) == APPLE_SMC_OK);
    assert(th.gpu_valid && th.gpu_deci_c == 442 && th.gpu_deci_kelvin == 3174u);
    mock_smc_set_flt_f(&m2_hw, APPLE_SMC_KEY_TG0j, 49.6f);
    m2_hw.get_key_info_count = 0u;
    assert(apple_smc_read_thermals(&m2_smc, &th) == APPLE_SMC_OK);
    assert(m2_hw.get_key_info_count == 0u);
    assert(th.gpu_valid && th.gpu_deci_c == 496 && th.gpu_deci_kelvin == 3228u);

    printf("[PASS] test_m4_t8132_gpu_thermal_keys_and_el2_publish (Tg04/Tg0C/Tg16/Tg21/Tg33 -> GpuDc -> EL2 0xF400801C, <10C/bogus reject, 0 GET_KEY_INFO on poll 2, M1 Tg05 & M2 Tg0j intact)\n");
}

int main(void)
{
    test_dvfs_t6041_and_multisoc();
    test_dvfs_turbo_governor_thermal_guard_and_mmio_safety();
    test_smc_battery_dualfan_and_failsafe();
    test_smc_warm_attach_rtkit_and_lid_switch();
    test_fanless_t8112_thermal_throttling();
    test_ucm_pd_epr_roleswap_and_mux();
    test_smc_kbd_backlight_lid_and_als();
    test_atc_phy_profiles_modes_hpd_and_caps();
    test_ucm_pd_atc_phy_integration();
    test_power_safety_hardening();
    test_ucm_pasemi_i2c_mmio_fallback();
    test_smc_m2_sram_offset_battery_and_thermals();
    test_ucm_m2_cd3217_real_frame_sizes_and_dbma();
    test_smc_t8112_real_shmem_and_protocol();
    test_dvfs_utilization_governor_pephandle_and_80k_mmio();
    test_smc_irq_drain_battery_notify_and_fanless_hysteresis();
    test_ucm_dbma_readonly_irq_and_vlink_ioctl_contract();
    test_ucm_hotplug_debounce_ujm_and_usb_ioctl_abi();
    test_sleep_lid_close_drips_and_el2_hvc();
    test_sleep_modern_standby_epochs_and_display_states();
    test_sleep_smccc_not_supported_fallback_and_races();
    test_touchid_pwrbtn_0x7201_bhld_and_0x7203_lid();
    test_charge_limit_80_hysteresis_magsafe_aclc_and_failsafe();
    test_kbd_auto_backlight_manual_f5_f6_yield();
    test_dvfs_t8112_3492_and_el2_cppc_coexistence();
    test_spmi_ace3_usbc_pd_and_fail_closed();
    test_m4_smc_profiles_irq_filter_and_fw27_charge_limit();
    test_m8c_atc_monitor_vdm_tx_and_fpe2_fan();
    test_m4_live_battery_ac_unplug_and_power_state();
    test_dvfs_t8132_sw_any_adt_opp_and_readback_safety();
    test_m4_t8132_thermal_sensors_gpu_filter_and_acpi_ema_guard();
    test_p0_p1_el2_senr_handoff_mhz_linear_and_recovery();
    test_p0_p1_m4_fanless_curve_ema_gpu_soak_and_125c_convergence();
    test_p1_battery_gaming_discharge_ch0r_32bit_b0dv_and_key_cache();
    test_p2_sleep_display_power_before_kbd_backlight_order();
    test_m4_t8132_gpu_thermal_keys_and_el2_publish();
    printf("ALL APPLE-POWER TIER 1 TESTS PASSED.\n");
    return 0;
}

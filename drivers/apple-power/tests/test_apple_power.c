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
#include "apple_atc_phy.h"
#include "apple_ucm_pd.h"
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

    /* T6041 must NOT touch 0x440f8 (SErrors in raw boot mode per m1n1) */
    assert(!hw.wrote_440f8[0] && !hw.wrote_440f8[1] && !hw.wrote_440f8[2]);
    assert((hw.pstate_reg[0] & APPLE_CLUSTER_PSTATE_M2_APSC_DIS) == 0ULL);
    assert((hw.pstate_reg[1] & APPLE_CLUSTER_PSTATE_FIXED_FREQ_PLL) != 0ULL);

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

    /* Apply global thermal ceiling (50%) -> hardware P-state immediately clamped */
    assert(apple_dvfs_set_global_thermal_ceiling(&pep, 50u) == APPLE_DVFS_OK);
    assert(pep.clusters[1].effective_perf_pct == 50u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 9u);
    assert(apple_dvfs_read_pstate_raw(&pep, 2u, &ps) == APPLE_DVFS_OK && ps == 9u);

    /* Request 100% while ceiling active -> remains clamped at 50% */
    assert(apple_dvfs_set_cluster_perf_pct(&pep, 1u, 100u) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 9u);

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

    /* T8112 (M2 Air J413, 2 clusters 4E+4P, fanless): exact ADT E=2424 MHz (P7), P=3324 MHz (P15) */
    memset(&hw, 0, sizeof(hw));
    apple_dvfs_pep_t m2_pep;
    assert(apple_dvfs_init(&m2_pep, APPLE_SOC_T8112, &ops) == APPLE_DVFS_OK);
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
    assert(apple_dvfs_read_pstate_raw(&m2_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 15u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m2_pep.clusters[1].desc, ps) == 3324u);
    assert(apple_dvfs_pstate_to_freq_mhz(&m2_pep.clusters[1].desc, 13u) == 3096u);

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

    /* Verify remaining supported SoCs + exact OPP tables */
    const apple_soc_dvfs_profile_t *p_t6040 = apple_dvfs_get_soc_profile(APPLE_SOC_T6040);
    const apple_soc_dvfs_profile_t *p_t8132 = apple_dvfs_get_soc_profile(APPLE_SOC_T8132);
    const apple_soc_dvfs_profile_t *p_t6020 = apple_dvfs_get_soc_profile(APPLE_SOC_T6020);
    const apple_soc_dvfs_profile_t *p_t6021 = apple_dvfs_get_soc_profile(APPLE_SOC_T6021);
    assert(p_t6040 != NULL && p_t6040->clusters[1].max_freq_mhz == 4512u);
    assert(p_t8132 != NULL && p_t8132->clusters[1].max_freq_mhz == 4408u);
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
    assert(apple_dvfs_read_pstate_raw(&m2_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 15u);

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
    assert(apple_dvfs_read_pstate_raw(&warm_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 15u);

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

    /* >= 95.0 C -> SOFT_THROTTLE (75% at 95C, 60% at 100C) */
    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 950, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_SOFT_THROTTLE);
    assert(m4_pep.global_thermal_ceiling_pct == 75u);
    assert(apple_dvfs_read_pstate_raw(&m4_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 13u);

    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 1000, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_SOFT_THROTTLE);
    assert(m4_pep.global_thermal_ceiling_pct == 60u);

    /* >= 105.0 C -> HARD_GUARD (emergency 20% floor) */
    assert(apple_dvfs_apply_thermal_temp(&m4_pep, 1050, false) == APPLE_DVFS_OK);
    assert(m4_pep.thermal_zone == APPLE_DVFS_THERMAL_HARD_GUARD);
    assert(m4_pep.global_thermal_ceiling_pct == 20u);
    assert(apple_dvfs_read_pstate_raw(&m4_pep, 1u, &ps) == APPLE_DVFS_OK && ps == 4u);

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
    uint32_t         init_cmd_count;
    uint32_t         syslog_echo_count;
    uint32_t         ioreport_echo_count;
    uint32_t         fan_write_count;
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
    memcpy(e->data, data, size);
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
           key == APPLE_SMC_KEY_TG0P || key == APPLE_SMC_KEY_TG05 ||
           key == APPLE_SMC_KEY_TG0D || key == APPLE_SMC_KEY_TG0L ||
           key == APPLE_SMC_KEY_TG0F || key == APPLE_SMC_KEY_TB0T;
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

    /* Battery Test A: Charging on AC + B0DC/B0CT/B0ST/CH0C fields */
    apple_battery_status_t batt;
    assert(apple_smc_read_battery(&smc, &batt) == APPLE_SMC_OK);
    assert(batt.ac_online && batt.battery_present && !batt.charging_inhibited);
    assert(batt.power_state == (APPLE_BATT_POWER_ON_LINE | APPLE_BATT_CHARGING));
    assert(batt.soc_pct == 80u);
    assert(batt.capacity_mwh == 60480u);
    assert(batt.design_capacity_mah == 6200u && batt.design_capacity_mwh == 78120u);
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

    /* 55 C and 85 C -> 100% ceiling, PCPU at max P-state 15 (3492 MHz) */
    assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    assert(fctrl.recommended_dvfs_ceiling_pct == 100u);
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TP01, 85.0f);
    assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    assert(fctrl.recommended_dvfs_ceiling_pct == 100u);
    assert(apple_dvfs_set_global_thermal_ceiling(&pep, fctrl.recommended_dvfs_ceiling_pct) == APPLE_DVFS_OK);
    uint32_t ps = 0u;
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 15u);

    /* 95.0 C -> 75% smooth slope, failsafe flag set, ZERO fan writes */
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TP01, 95.0f);
    assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    assert(fctrl.failsafe_active && !fctrl.hard_guard_active);
    assert(fctrl.recommended_dvfs_ceiling_pct == 75u);
    assert(apple_dvfs_set_global_thermal_ceiling(&pep, fctrl.recommended_dvfs_ceiling_pct) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 12u);

    /* 102.0 C -> 45% smooth slope */
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TP01, 102.0f);
    assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);
    assert(fctrl.failsafe_active && !fctrl.hard_guard_active);
    assert(fctrl.recommended_dvfs_ceiling_pct == 45u);
    assert(apple_dvfs_set_global_thermal_ceiling(&pep, fctrl.recommended_dvfs_ceiling_pct) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps) == APPLE_DVFS_OK && ps == 7u);

    /* 106.0 C -> 30% fanless floor, hard_guard_active set, ZERO fan writes */
    mock_smc_set_flt_f(&smc_hw, APPLE_SMC_KEY_TP01, 106.0f);
    assert(apple_fan_ctrl_step(&fctrl, &smc, NULL) == APPLE_SMC_OK);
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
    assert(m4m != NULL && m4m->port_count == 3u);
    assert(m4m->ports[0].core_mmio_base == 0x383000000ULL);
    assert(m4m->ports[1].core_mmio_base == 0x38B000000ULL);
    assert(m4m->ports[2].core_mmio_base == 0x393000000ULL);

    assert(apple_atc_phy_is_known_mmio_base(0x383000000ULL));
    assert(apple_atc_phy_is_known_mmio_base(0x503000000ULL));
    assert(apple_atc_phy_is_known_mmio_base(0x382A90000ULL));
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

        /* Cluster 0 (E0) sticks BUSY; thermal emergency ceiling (20%) MUST still clamp P0 & P1! */
        hw.stick_busy[0] = true;
        assert(apple_dvfs_set_global_thermal_ceiling(&pep, 20u) == APPLE_DVFS_ERR_TIMEOUT);
        uint32_t ps1 = 0u, ps2 = 0u;
        assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps1) == APPLE_DVFS_OK && ps1 == 4u);
        assert(apple_dvfs_read_pstate_raw(&pep, 2u, &ps2) == APPLE_DVFS_OK && ps2 == 4u);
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
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps_p) == APPLE_DVFS_OK && ps_p == 15u);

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
    /* After 150 ms low load on E-cluster: E dropped to P1 (600 MHz); P stayed at P15 (3324 MHz)! */
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps_e) == APPLE_DVFS_OK && ps_e == 1u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[0].desc, ps_e) == 600u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps_p) == APPLE_DVFS_OK && ps_p == 15u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps_p) == 3324u);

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
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps_p) == APPLE_DVFS_OK && ps_p == 12u);

    assert(apple_dvfs_set_global_thermal_ceiling(&pep, 100u) == APPLE_DVFS_OK);
    assert(apple_dvfs_read_pstate_raw(&pep, 0u, &ps_e) == APPLE_DVFS_OK && ps_e == 7u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[0].desc, ps_e) == 2424u);
    assert(apple_dvfs_read_pstate_raw(&pep, 1u, &ps_p) == APPLE_DVFS_OK && ps_p == 15u);
    assert(apple_dvfs_pstate_to_freq_mhz(&pep.clusters[1].desc, ps_p) == 3324u);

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

    /* 4. SMC ASC mailbox IRQ validation: reject send-empty/recv-empty storm lines (499..501, 996..998) */
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_BASE, 0u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_BASE, 499u)); /* A2I send-empty -> STORM! */
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_BASE, 500u)); /* A2I send-not-empty */
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_BASE, 501u)); /* I2A recv-empty -> STORM! */
    assert(apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_BASE, 502u));  /* I2A recv-not-empty -> VALID! */
    assert(apple_smc_is_valid_rx_irq(APPLE_SMC_T8112_MAILBOX_BASE, 502u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T6041_BASE, 996u)); /* A2I send-empty -> STORM! */
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T6041_BASE, 997u));
    assert(!apple_smc_is_valid_rx_irq(APPLE_SMC_T6041_BASE, 998u)); /* I2A recv-empty -> STORM! */
    assert(apple_smc_is_valid_rx_irq(APPLE_SMC_T6041_BASE, 999u));  /* I2A recv-not-empty -> VALID! */
    assert(!apple_smc_is_valid_rx_irq(0ULL, 499u));                 /* Unknown BAR still blocks 499 */
    assert(!apple_smc_is_valid_rx_irq(0ULL, 996u));                 /* Unknown BAR still blocks 996 */
    assert(apple_smc_is_valid_rx_irq(0ULL, 502u));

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
    printf("ALL APPLE-POWER TIER 1 TESTS PASSED.\n");
    return 0;
}

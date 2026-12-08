/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Multi-Generation Apple AGX GPU Hardware Profile, OPP Frequency/Voltage Tables
 * & Validation
 *
 * Verified against:
 *  - hardware/t6041_mac16_5.h & hardware/t6041_mac16_5.json (live Mac16,5 IODT)
 *  - hardware/t8112_mac14_2.h & hardware/t8112_mac14_2.json (live Mac14,2 ADT)
 *  - hardware/soc_profiles.json (T8103, T8112, T6020, T6021, T8132, T6040, T6041)
 *  - source/windows-on-m1-main/drivers/apple-agx/shared/include/j313_agx_g2.generated.h
 *  - source/mesa-main/src/asahi/lib/agx_device.c
 */

#include "agx_hw_profile.h"

static unsigned char agx_ascii_upper(unsigned char c) {
    if (c >= 'a' && c <= 'z') {
        return (unsigned char)(c - ('a' - 'A'));
    }
    return c;
}

static bool agx_ascii_streq_ci(const char *a, const char *b) {
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (agx_ascii_upper((unsigned char)*a) != agx_ascii_upper((unsigned char)*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return (*a == '\0' && *b == '\0');
}

static bool agx_ascii_contains_ci(const char *haystack, const char *needle) {
    if (haystack == NULL || needle == NULL || *needle == '\0') {
        return false;
    }
    for (const char *h = haystack; *h != '\0'; ++h) {
        const char *p = h;
        const char *q = needle;
        while (*p != '\0' && *q != '\0' &&
               agx_ascii_upper((unsigned char)*p) == agx_ascii_upper((unsigned char)*q)) {
            ++p;
            ++q;
        }
        if (*q == '\0') {
            return true;
        }
    }
    return false;
}

static bool agx_window_contains(const agx_mmio_window_t *w,
                                uint64_t addr, uint64_t size) {
    if (w == NULL || w->size == 0ULL || size == 0ULL) {
        return false;
    }
    if (addr < w->base) {
        return false;
    }
    if (addr - w->base > w->size) {
        return false;
    }
    return size <= (w->size - (addr - w->base));
}

static const agx_hw_profile_t k_agx_profiles[AGX_PROFILE_COUNT] = {
    /* AGX_PROFILE_G13G_T8103: Apple M1 (Tonga / J274/J293/J313) */
    {
        .id                    = AGX_PROFILE_G13G_T8103,
        .chip_id               = 0x8103u,
        .soc_name              = "T8103",
        .arch_name             = "G13G",
        .marketing_name        = "Apple M1",
        .acpi_hwid             = "ACPI\\APPL0002",
        .acpi_hwid_alt         = "ACPI\\APG08103",
        .generation            = AGX_GEN_G13,
        .variant               = AGX_VARIANT_G,
        .fw_schema             = AGX_FW_SCHEMA_V13_5,
        .max_gpu_cores         = 8u,
        .num_clusters          = 1u,
        .cores_per_cluster     = 8u,
        .wave_size             = 32u,
        .lanes_per_core        = 128u,
        .uat_va_bits           = 39u,
        .uat_pa_bits           = 40u,
        .uat_page_size         = 0x4000u,
        .uat_context_count     = 64u,
        .wddm_sm_major         = 6u,
        .wddm_sm_minor         = 5u,
        .perf_state_count      = 7u,
        .core_mask_reg_offset  = 0x00D01500u,
        .rtkit_private_vm_base = 0xFFFFFF8000000000ULL,
        .rtkit_private_vm_size = 0x2000000000ULL,
        .sgx                   = { 0x204000000ULL, 0x4000000ULL },
        .sgx_aux               = { 0x204D00000ULL, 0x100000ULL },
        .gfx_asc               = { 0x206400000ULL, 0x6C000ULL },
        .gfx_asc_aux           = { 0ULL, 0ULL },
        .irqs                  = { 563u, 579u, 5u, 4u },
        .capabilities          = AGX_CAP_SUPPORTS_64KB_PAGES |
                                 AGX_CAP_UAT_LARGE_PAGES |
                                 AGX_CAP_COHERENT_UNIFIED_MEM,
        .power = {
            .min_pstate            = 1u,
            .boot_pstate           = 3u, /* 720 MHz (~56% of 1278 MHz turbo) */
            .nominal_pstate        = 4u,
            .max_pstate            = 6u,
            .min_freq_mhz          = 396u,
            .boot_freq_mhz         = 720u,
            .nominal_freq_mhz      = 924u,
            .turbo_freq_mhz        = 1278u,
            .avg_power_target_mw   = 7500u,
            .max_power_mw          = 11000u,
            .ppm_kp_q16            = 0x00004000u, /* 0.25 */
            .ppm_ki_q16            = 0x00000CCDu, /* 0.05 */
            .idle_to_off_ms        = 100u,
            .boost_hold_ms         = 120u,
            .thermal_throttle_mc   = 95000u,
            .thermal_critical_mc   = 105000u,
            .memory_bandwidth_gbps = 68u,
            .opp_count             = 7u,
            .opp_table             = {
                {    0u,   0u,   0u,     0u }, /* P0: Off / Clock-Gated */
                {  396u, 595u, 750u,   900u }, /* P1 */
                {  528u, 618u, 750u,  1450u }, /* P2 */
                {  720u, 656u, 750u,  2400u }, /* P3: Boot P-state */
                {  924u, 718u, 780u,  4200u }, /* P4: Nominal */
                { 1128u, 793u, 830u,  7100u }, /* P5 */
                { 1278u, 881u, 900u, 10800u }  /* P6: P-max Turbo */
            }
        }
    },
    /* AGX_PROFILE_G14G_T8112: Apple M2 (Staten / J413/J473/J493) */
    {
        .id                    = AGX_PROFILE_G14G_T8112,
        .chip_id               = 0x8112u,
        .soc_name              = "T8112",
        .arch_name             = "G14G",
        .marketing_name        = "Apple M2",
        .acpi_hwid             = "ACPI\\APPL8112_GPU",
        .acpi_hwid_alt         = "ACPI\\APG08112",
        .generation            = AGX_GEN_G14,
        .variant               = AGX_VARIANT_G,
        .fw_schema             = AGX_FW_SCHEMA_V13_5,
        .max_gpu_cores         = 10u,
        .num_clusters          = 1u,
        .cores_per_cluster     = 10u,
        .wave_size             = 32u,
        .lanes_per_core        = 128u,
        .uat_va_bits           = 39u,
        .uat_pa_bits           = 40u,
        .uat_page_size         = 0x4000u,
        .uat_context_count     = 64u,
        .wddm_sm_major         = 6u,
        .wddm_sm_minor         = 5u,
        .perf_state_count      = 9u,
        .core_mask_reg_offset  = 0x00D01500u,
        .rtkit_private_vm_base = 0xFFFFFF8000000000ULL,
        .rtkit_private_vm_size = 0x2000000000ULL,
        .sgx                   = { 0x204000000ULL, 0x4000000ULL },
        .sgx_aux               = { 0x204D00000ULL, 0x20000ULL },
        .gfx_asc               = { 0x206400000ULL, 0x6C000ULL },
        .gfx_asc_aux           = { 0ULL, 0ULL },
        .irqs                  = { 697u, 714u, 5u, 4u }, /* AIC2 697..713 + EL2 SPI 714 */
        .capabilities          = AGX_CAP_SUPPORTS_64KB_PAGES |
                                 AGX_CAP_UAT_LARGE_PAGES |
                                 AGX_CAP_COHERENT_UNIFIED_MEM,
        .power = {
            .min_pstate            = 1u,
            .boot_pstate           = 4u, /* 796 MHz (~57% of 1398 MHz turbo) */
            .nominal_pstate        = 5u,
            .max_pstate            = 8u,
            .min_freq_mhz          = 338u,
            .boot_freq_mhz         = 796u,
            .nominal_freq_mhz      = 972u,
            .turbo_freq_mhz        = 1398u,
            .avg_power_target_mw   = 9000u,
            .max_power_mw          = 14000u,
            .ppm_kp_q16            = 0x00004000u, /* 0.25 */
            .ppm_ki_q16            = 0x00000CCDu, /* 0.05 */
            .idle_to_off_ms        = 100u,
            .boost_hold_ms         = 120u,
            .thermal_throttle_mc   = 95000u,
            .thermal_critical_mc   = 105000u,
            .memory_bandwidth_gbps = 100u,
            .opp_count             = 9u,
            .opp_table             = {
                {    0u,   0u,   0u,     0u }, /* P0: Off */
                {  338u, 575u, 740u,   850u }, /* P1 */
                {  444u, 595u, 740u,  1300u }, /* P2 */
                {  612u, 625u, 740u,  2150u }, /* P3 */
                {  796u, 665u, 760u,  3400u }, /* P4: Boot P-state */
                {  972u, 715u, 790u,  5200u }, /* P5: Nominal */
                { 1140u, 775u, 830u,  7800u }, /* P6 */
                { 1270u, 835u, 870u, 10600u }, /* P7 */
                { 1398u, 905u, 920u, 13600u }  /* P8: P-max Turbo */
            }
        }
    },
    /* AGX_PROFILE_G14S_T6020: Apple M2 Pro (Rhodes Chop / J414s/J416s) */
    {
        .id                    = AGX_PROFILE_G14S_T6020,
        .chip_id               = 0x6020u,
        .soc_name              = "T6020",
        .arch_name             = "G14S",
        .marketing_name        = "Apple M2 Pro",
        .acpi_hwid             = "ACPI\\APPL6020_GPU",
        .acpi_hwid_alt         = "ACPI\\APG06020",
        .generation            = AGX_GEN_G14,
        .variant               = AGX_VARIANT_S,
        .fw_schema             = AGX_FW_SCHEMA_V14_X,
        .max_gpu_cores         = 19u,
        .num_clusters          = 2u,
        .cores_per_cluster     = 10u,
        .wave_size             = 32u,
        .lanes_per_core        = 128u,
        .uat_va_bits           = 39u,
        .uat_pa_bits           = 42u,
        .uat_page_size         = 0x4000u,
        .uat_context_count     = 64u,
        .wddm_sm_major         = 6u,
        .wddm_sm_minor         = 5u,
        .perf_state_count      = 15u,
        .core_mask_reg_offset  = 0x00E01500u,
        .rtkit_private_vm_base = 0xFFFFFF8000000000ULL,
        .rtkit_private_vm_size = 0x2000000000ULL,
        .sgx                   = { 0x404000000ULL, 0x4000000ULL },
        .sgx_aux               = { 0x404E00000ULL, 0x100000ULL },
        .gfx_asc               = { 0x406400000ULL, 0x88000ULL },
        .gfx_asc_aux           = { 0ULL, 0ULL },
        .irqs                  = { 1024u, 1050u, 8u, 4u },
        .capabilities          = AGX_CAP_SUPPORTS_64KB_PAGES |
                                 AGX_CAP_MULTI_CLUSTER |
                                 AGX_CAP_UAT_42BIT_PA |
                                 AGX_CAP_UAT_LARGE_PAGES |
                                 AGX_CAP_COHERENT_UNIFIED_MEM |
                                 AGX_CAP_PROMOTION_120HZ,
        .power = {
            .min_pstate            = 1u,
            .boot_pstate           = 6u, /* 822 MHz (~59% of 1398 MHz turbo) */
            .nominal_pstate        = 9u,
            .max_pstate            = 14u,
            .min_freq_mhz          = 338u,
            .boot_freq_mhz         = 822u,
            .nominal_freq_mhz      = 1056u,
            .turbo_freq_mhz        = 1398u,
            .avg_power_target_mw   = 18000u,
            .max_power_mw          = 28000u,
            .ppm_kp_q16            = 0x00004CCDu, /* 0.30 */
            .ppm_ki_q16            = 0x00000F5Cu, /* 0.06 */
            .idle_to_off_ms        = 100u,
            .boost_hold_ms         = 150u,
            .thermal_throttle_mc   = 96000u,
            .thermal_critical_mc   = 106000u,
            .memory_bandwidth_gbps = 200u,
            .opp_count             = 15u,
            .opp_table             = {
                {    0u,   0u,   0u,     0u },
                {  338u, 575u, 740u,  1400u },
                {  444u, 590u, 740u,  2100u },
                {  540u, 608u, 740u,  2900u },
                {  636u, 628u, 745u,  3900u },
                {  732u, 650u, 755u,  5200u },
                {  822u, 674u, 765u,  6800u }, /* Boot */
                {  900u, 698u, 780u,  8500u },
                {  978u, 724u, 795u, 10500u },
                { 1056u, 752u, 815u, 12800u }, /* Nominal */
                { 1134u, 782u, 835u, 15500u },
                { 1206u, 812u, 855u, 18500u },
                { 1272u, 844u, 875u, 21600u },
                { 1338u, 876u, 900u, 24800u },
                { 1398u, 910u, 925u, 27500u }  /* P-max Turbo */
            }
        }
    },
    /* AGX_PROFILE_G14C_T6021: Apple M2 Max (Rhodes / J414c/J416c/J475c) */
    {
        .id                    = AGX_PROFILE_G14C_T6021,
        .chip_id               = 0x6021u,
        .soc_name              = "T6021",
        .arch_name             = "G14C",
        .marketing_name        = "Apple M2 Max",
        .acpi_hwid             = "ACPI\\APPL6021_GPU",
        .acpi_hwid_alt         = "ACPI\\APG06021",
        .generation            = AGX_GEN_G14,
        .variant               = AGX_VARIANT_C,
        .fw_schema             = AGX_FW_SCHEMA_V14_X,
        .max_gpu_cores         = 38u,
        .num_clusters          = 4u,
        .cores_per_cluster     = 10u,
        .wave_size             = 32u,
        .lanes_per_core        = 128u,
        .uat_va_bits           = 39u,
        .uat_pa_bits           = 42u,
        .uat_page_size         = 0x4000u,
        .uat_context_count     = 64u,
        .wddm_sm_major         = 6u,
        .wddm_sm_minor         = 5u,
        .perf_state_count      = 15u,
        .core_mask_reg_offset  = 0x00E01500u,
        .rtkit_private_vm_base = 0xFFFFFF8000000000ULL,
        .rtkit_private_vm_size = 0x2000000000ULL,
        .sgx                   = { 0x404000000ULL, 0x4000000ULL },
        .sgx_aux               = { 0x404E00000ULL, 0x100000ULL },
        .gfx_asc               = { 0x406400000ULL, 0x88000ULL },
        .gfx_asc_aux           = { 0ULL, 0ULL },
        .irqs                  = { 1024u, 1050u, 8u, 4u },
        .capabilities          = AGX_CAP_SUPPORTS_64KB_PAGES |
                                 AGX_CAP_MULTI_CLUSTER |
                                 AGX_CAP_UAT_42BIT_PA |
                                 AGX_CAP_UAT_LARGE_PAGES |
                                 AGX_CAP_COHERENT_UNIFIED_MEM |
                                 AGX_CAP_PROMOTION_120HZ,
        .power = {
            .min_pstate            = 1u,
            .boot_pstate           = 6u, /* 822 MHz (~59% of 1398 MHz turbo) */
            .nominal_pstate        = 10u,
            .max_pstate            = 14u,
            .min_freq_mhz          = 338u,
            .boot_freq_mhz         = 822u,
            .nominal_freq_mhz      = 1134u,
            .turbo_freq_mhz        = 1398u,
            .avg_power_target_mw   = 35000u,
            .max_power_mw          = 55000u,
            .ppm_kp_q16            = 0x0000599Au, /* 0.35 */
            .ppm_ki_q16            = 0x000011EBu, /* 0.07 */
            .idle_to_off_ms        = 100u,
            .boost_hold_ms         = 150u,
            .thermal_throttle_mc   = 96000u,
            .thermal_critical_mc   = 106000u,
            .memory_bandwidth_gbps = 400u,
            .opp_count             = 15u,
            .opp_table             = {
                {    0u,   0u,   0u,     0u },
                {  338u, 575u, 740u,  2600u },
                {  444u, 590u, 740u,  3900u },
                {  540u, 608u, 740u,  5400u },
                {  636u, 628u, 745u,  7400u },
                {  732u, 650u, 755u,  9800u },
                {  822u, 674u, 765u, 12800u }, /* Boot */
                {  900u, 698u, 780u, 16200u },
                {  978u, 724u, 795u, 20000u },
                { 1056u, 752u, 815u, 24500u },
                { 1134u, 782u, 835u, 29800u }, /* Nominal */
                { 1206u, 812u, 855u, 35500u },
                { 1272u, 844u, 875u, 41500u },
                { 1338u, 876u, 900u, 48000u },
                { 1398u, 910u, 925u, 54000u }  /* P-max Turbo */
            }
        }
    },
    /* AGX_PROFILE_G16G_T8132: Apple M4 (Donan / Mac16,1/Mac16,10) */
    {
        .id                    = AGX_PROFILE_G16G_T8132,
        .chip_id               = 0x8132u,
        .soc_name              = "T8132",
        .arch_name             = "G16G",
        .marketing_name        = "Apple M4",
        .acpi_hwid             = "ACPI\\APPL8132_GPU",
        .acpi_hwid_alt         = "ACPI\\APG08132",
        .generation            = AGX_GEN_G16,
        .variant               = AGX_VARIANT_G,
        .fw_schema             = AGX_FW_SCHEMA_V15_X,
        .max_gpu_cores         = 10u,
        .num_clusters          = 1u,
        .cores_per_cluster     = 10u,
        .wave_size             = 32u,
        .lanes_per_core        = 128u,
        .uat_va_bits           = 40u,
        .uat_pa_bits           = 42u,
        .uat_page_size         = 0x4000u,
        .uat_context_count     = 64u,
        .wddm_sm_major         = 6u,
        .wddm_sm_minor         = 6u,
        .perf_state_count      = 16u,
        .core_mask_reg_offset  = 0x00D01500u,
        .rtkit_private_vm_base = 0xFFFFFC0000000000ULL,
        .rtkit_private_vm_size = 0x2000000000ULL,
        .sgx                   = { 0x204000000ULL, 0x3758000ULL },
        .sgx_aux               = { 0x204D00000ULL, 0x16C000ULL },
        .gfx_asc               = { 0x206400000ULL, 0x88000ULL },
        .gfx_asc_aux           = { 0x206050000ULL, 0x60000ULL },
        .irqs                  = { 900u, 926u, 8u, 4u },
        .capabilities          = AGX_CAP_SUPPORTS_64KB_PAGES |
                                 AGX_CAP_64BIT_ATOMICS |
                                 AGX_CAP_SM_6_6 |
                                 AGX_CAP_DYNAMIC_CACHING |
                                 AGX_CAP_HW_RAYTRACING |
                                 AGX_CAP_MESH_SHADERS |
                                 AGX_CAP_UAT_42BIT_PA |
                                 AGX_CAP_ASCWRAP_V6 |
                                 AGX_CAP_UAT_LARGE_PAGES |
                                 AGX_CAP_COHERENT_UNIFIED_MEM |
                                 AGX_CAP_PROMOTION_120HZ,
        .power = {
            .min_pstate            = 1u,
            .boot_pstate           = 7u,  /* 888 MHz (~60% of 1470 MHz turbo) */
            .nominal_pstate        = 10u,
            .max_pstate            = 15u,
            .min_freq_mhz          = 338u,
            .boot_freq_mhz         = 888u,
            .nominal_freq_mhz      = 1110u,
            .turbo_freq_mhz        = 1470u,
            .avg_power_target_mw   = 10000u,
            .max_power_mw          = 15500u,
            .ppm_kp_q16            = 0x00004CCDu, /* 0.30 */
            .ppm_ki_q16            = 0x00000F5Cu, /* 0.06 */
            .idle_to_off_ms        = 80u,
            .boost_hold_ms         = 140u,
            .thermal_throttle_mc   = 96000u,
            .thermal_critical_mc   = 106000u,
            .memory_bandwidth_gbps = 120u,
            .opp_count             = 16u,
            .opp_table             = {
                {    0u,   0u,   0u,     0u },
                {  338u, 550u, 720u,   750u },
                {  426u, 565u, 720u,  1050u },
                {  516u, 582u, 720u,  1450u },
                {  606u, 602u, 725u,  1950u },
                {  702u, 624u, 735u,  2600u },
                {  798u, 648u, 745u,  3400u },
                {  888u, 672u, 755u,  4300u }, /* Boot */
                {  966u, 696u, 770u,  5350u },
                { 1038u, 722u, 785u,  6500u },
                { 1110u, 748u, 800u,  7800u }, /* Nominal */
                { 1182u, 776u, 818u,  9200u },
                { 1254u, 806u, 836u, 10700u },
                { 1326u, 836u, 855u, 12300u },
                { 1398u, 868u, 875u, 13800u },
                { 1470u, 902u, 900u, 15200u }  /* P-max Turbo */
            }
        }
    },
    /* AGX_PROFILE_G16X_T6041: Apple M4 Max (Brava / Mac16,5 J616cAP) */
    {
        .id                    = AGX_PROFILE_G16X_T6041,
        .chip_id               = 0x6041u,
        .soc_name              = "T6041",
        .arch_name             = "G16X",
        .marketing_name        = "Apple M4 Max",
        .acpi_hwid             = "ACPI\\APPL6041_GPU",
        .acpi_hwid_alt         = "ACPI\\APG06041",
        .generation            = AGX_GEN_G16,
        .variant               = AGX_VARIANT_X,
        .fw_schema             = AGX_FW_SCHEMA_V15_X,
        .max_gpu_cores         = 40u,
        .num_clusters          = 4u,
        .cores_per_cluster     = 10u,
        .wave_size             = 32u,
        .lanes_per_core        = 128u,
        .uat_va_bits           = 40u,
        .uat_pa_bits           = 42u,
        .uat_page_size         = 0x4000u,
        .uat_context_count     = 64u,
        .wddm_sm_major         = 6u,
        .wddm_sm_minor         = 6u,
        .perf_state_count      = 16u,
        .core_mask_reg_offset  = 0x00D01500u,
        .rtkit_private_vm_base = 0xFFFFFC0000000000ULL,
        .rtkit_private_vm_size = 0x2000000000ULL,
        .sgx                   = { 0x288000000ULL, 0x3758000ULL },
        .sgx_aux               = { 0x288D00000ULL, 0x16C000ULL },
        .gfx_asc               = { 0x28A600000ULL, 0x88000ULL },
        .gfx_asc_aux           = { 0x28A050000ULL, 0x60000ULL },
        .irqs                  = { 1481u, 1507u, 8u, 4u },
        .capabilities          = AGX_CAP_SUPPORTS_64KB_PAGES |
                                 AGX_CAP_MULTI_CLUSTER |
                                 AGX_CAP_64BIT_ATOMICS |
                                 AGX_CAP_SM_6_6 |
                                 AGX_CAP_DYNAMIC_CACHING |
                                 AGX_CAP_HW_RAYTRACING |
                                 AGX_CAP_MESH_SHADERS |
                                 AGX_CAP_UAT_42BIT_PA |
                                 AGX_CAP_ASCWRAP_V6 |
                                 AGX_CAP_UAT_LARGE_PAGES |
                                 AGX_CAP_COHERENT_UNIFIED_MEM |
                                 AGX_CAP_PROMOTION_120HZ,
        .power = {
            .min_pstate            = 1u,
            .boot_pstate           = 7u,  /* 942 MHz (~60% of 1578 MHz turbo) */
            .nominal_pstate        = 11u,
            .max_pstate            = 15u,
            .min_freq_mhz          = 338u,
            .boot_freq_mhz         = 942u,
            .nominal_freq_mhz      = 1266u,
            .turbo_freq_mhz        = 1578u,
            .avg_power_target_mw   = 42000u,
            .max_power_mw          = 68000u,
            .ppm_kp_q16            = 0x00006000u, /* 0.375 */
            .ppm_ki_q16            = 0x0000147Au, /* 0.08 */
            .idle_to_off_ms        = 80u,
            .boost_hold_ms         = 160u,
            .thermal_throttle_mc   = 98000u,
            .thermal_critical_mc   = 108000u,
            .memory_bandwidth_gbps = 546u,
            .opp_count             = 16u,
            .opp_table             = {
                {    0u,   0u,   0u,     0u },
                {  338u, 550u, 720u,  2600u },
                {  438u, 566u, 720u,  3800u },
                {  534u, 584u, 720u,  5400u },
                {  636u, 604u, 725u,  7600u },
                {  738u, 626u, 735u, 10400u },
                {  840u, 650u, 745u, 13800u },
                {  942u, 676u, 760u, 17800u }, /* Boot */
                { 1026u, 702u, 775u, 22400u },
                { 1104u, 730u, 792u, 27600u },
                { 1188u, 760u, 810u, 33600u },
                { 1266u, 790u, 828u, 40200u }, /* Nominal */
                { 1344u, 822u, 848u, 47200u },
                { 1422u, 854u, 868u, 54200u },
                { 1500u, 888u, 890u, 61000u },
                { 1578u, 922u, 915u, 67200u }  /* P-max Turbo */
            }
        }
    },
    /* AGX_PROFILE_G16S_T6040: Apple M4 Pro (Brava Chop / Mac16,7/Mac16,8/Mac16,11) */
    {
        .id                    = AGX_PROFILE_G16S_T6040,
        .chip_id               = 0x6040u,
        .soc_name              = "T6040",
        .arch_name             = "G16S",
        .marketing_name        = "Apple M4 Pro",
        .acpi_hwid             = "ACPI\\APPL6040_GPU",
        .acpi_hwid_alt         = "ACPI\\APG06040",
        .generation            = AGX_GEN_G16,
        .variant               = AGX_VARIANT_S,
        .fw_schema             = AGX_FW_SCHEMA_V15_X,
        .max_gpu_cores         = 20u,
        .num_clusters          = 2u,
        .cores_per_cluster     = 10u,
        .wave_size             = 32u,
        .lanes_per_core        = 128u,
        .uat_va_bits           = 40u,
        .uat_pa_bits           = 42u,
        .uat_page_size         = 0x4000u,
        .uat_context_count     = 64u,
        .wddm_sm_major         = 6u,
        .wddm_sm_minor         = 6u,
        .perf_state_count      = 16u,
        .core_mask_reg_offset  = 0x00D01500u,
        .rtkit_private_vm_base = 0xFFFFFC0000000000ULL,
        .rtkit_private_vm_size = 0x2000000000ULL,
        .sgx                   = { 0x288000000ULL, 0x3758000ULL },
        .sgx_aux               = { 0x288D00000ULL, 0x16C000ULL },
        .gfx_asc               = { 0x28A600000ULL, 0x88000ULL },
        .gfx_asc_aux           = { 0x28A050000ULL, 0x60000ULL },
        .irqs                  = { 1481u, 1507u, 8u, 4u },
        .capabilities          = AGX_CAP_SUPPORTS_64KB_PAGES |
                                 AGX_CAP_MULTI_CLUSTER |
                                 AGX_CAP_64BIT_ATOMICS |
                                 AGX_CAP_SM_6_6 |
                                 AGX_CAP_DYNAMIC_CACHING |
                                 AGX_CAP_HW_RAYTRACING |
                                 AGX_CAP_MESH_SHADERS |
                                 AGX_CAP_UAT_42BIT_PA |
                                 AGX_CAP_ASCWRAP_V6 |
                                 AGX_CAP_UAT_LARGE_PAGES |
                                 AGX_CAP_COHERENT_UNIFIED_MEM |
                                 AGX_CAP_PROMOTION_120HZ,
        .power = {
            .min_pstate            = 1u,
            .boot_pstate           = 7u,  /* 942 MHz (~60% of 1578 MHz turbo) */
            .nominal_pstate        = 11u,
            .max_pstate            = 15u,
            .min_freq_mhz          = 338u,
            .boot_freq_mhz         = 942u,
            .nominal_freq_mhz      = 1266u,
            .turbo_freq_mhz        = 1578u,
            .avg_power_target_mw   = 24000u,
            .max_power_mw          = 38000u,
            .ppm_kp_q16            = 0x0000599Au, /* 0.35 */
            .ppm_ki_q16            = 0x000011EBu, /* 0.07 */
            .idle_to_off_ms        = 80u,
            .boost_hold_ms         = 150u,
            .thermal_throttle_mc   = 96000u,
            .thermal_critical_mc   = 106000u,
            .memory_bandwidth_gbps = 273u,
            .opp_count             = 16u,
            .opp_table             = {
                {    0u,   0u,   0u,     0u },
                {  338u, 550u, 720u,  1400u },
                {  438u, 566u, 720u,  2100u },
                {  534u, 584u, 720u,  3000u },
                {  636u, 604u, 725u,  4200u },
                {  738u, 626u, 735u,  5800u },
                {  840u, 650u, 745u,  7700u },
                {  942u, 676u, 760u, 10000u }, /* Boot */
                { 1026u, 702u, 775u, 12600u },
                { 1104u, 730u, 792u, 15500u },
                { 1188u, 760u, 810u, 18800u },
                { 1266u, 790u, 828u, 22400u }, /* Nominal */
                { 1344u, 822u, 848u, 26300u },
                { 1422u, 854u, 868u, 30300u },
                { 1500u, 888u, 890u, 34200u },
                { 1578u, 922u, 915u, 37600u }  /* P-max Turbo */
            }
        }
    }
};

uint32_t agx_hw_profile_count(void) {
    return (uint32_t)AGX_PROFILE_COUNT;
}

const agx_hw_profile_t *agx_hw_profile_by_id(agx_profile_id_t id) {
    if ((uint32_t)id >= (uint32_t)AGX_PROFILE_COUNT) {
        return NULL;
    }
    return &k_agx_profiles[(uint32_t)id];
}

const agx_hw_profile_t *agx_hw_profile_by_chip_id(uint32_t chip_id) {
    for (uint32_t i = 0u; i < (uint32_t)AGX_PROFILE_COUNT; ++i) {
        if (k_agx_profiles[i].chip_id == chip_id) {
            return &k_agx_profiles[i];
        }
    }
    return NULL;
}

const agx_hw_profile_t *agx_hw_profile_by_hwid(const char *hwid) {
    if (hwid == NULL) {
        return NULL;
    }
    for (uint32_t i = 0u; i < (uint32_t)AGX_PROFILE_COUNT; ++i) {
        if (agx_ascii_streq_ci(k_agx_profiles[i].acpi_hwid, hwid) ||
            agx_ascii_streq_ci(k_agx_profiles[i].acpi_hwid_alt, hwid)) {
            return &k_agx_profiles[i];
        }
    }
    return NULL;
}

const agx_hw_profile_t *agx_hw_profile_by_irq(uint32_t irq) {
    if (irq == 0u) {
        return NULL;
    }
    if (irq == AGX_EL2_PLAT_AGX0_SPI) {
        return &k_agx_profiles[(uint32_t)AGX_PROFILE_G14G_T8112];
    }
    const agx_hw_profile_t *matched = NULL;
    uint32_t match_count = 0u;
    for (uint32_t i = 0u; i < (uint32_t)AGX_PROFILE_COUNT; ++i) {
        if (agx_hw_profile_irq_in_range(&k_agx_profiles[i], irq)) {
            matched = &k_agx_profiles[i];
            ++match_count;
        }
    }
    return (match_count == 1u) ? matched : NULL;
}

const agx_hw_profile_t *agx_hw_profile_match_hwid(const char *hwid,
                                                  bool *out_is_generic) {
    typedef struct agx_hwid_token_map {
        agx_profile_id_t id;
        const char      *tok_apg;
        const char      *tok_ven_dev;
        const char      *tok_appl_gpu;
    } agx_hwid_token_map_t;

    static const agx_hwid_token_map_t k_specific_tokens[AGX_PROFILE_COUNT] = {
        { AGX_PROFILE_G13G_T8103, "APG08103", "VEN_APG0&DEV_8103", "APPL8103_GPU" },
        { AGX_PROFILE_G14G_T8112, "APG08112", "VEN_APG0&DEV_8112", "APPL8112_GPU" },
        { AGX_PROFILE_G14S_T6020, "APG06020", "VEN_APG0&DEV_6020", "APPL6020_GPU" },
        { AGX_PROFILE_G14C_T6021, "APG06021", "VEN_APG0&DEV_6021", "APPL6021_GPU" },
        { AGX_PROFILE_G16G_T8132, "APG08132", "VEN_APG0&DEV_8132", "APPL8132_GPU" },
        { AGX_PROFILE_G16X_T6041, "APG06041", "VEN_APG0&DEV_6041", "APPL6041_GPU" },
        { AGX_PROFILE_G16S_T6040, "APG06040", "VEN_APG0&DEV_6040", "APPL6040_GPU" }
    };

    if (out_is_generic != NULL) {
        *out_is_generic = false;
    }
    if (hwid == NULL || *hwid == '\0') {
        return NULL;
    }

    /* Pass A: SoC-specific ACPI _HID tokens (unambiguous across M1/M2/M4) */
    for (uint32_t i = 0u; i < (uint32_t)AGX_PROFILE_COUNT; ++i) {
        if (agx_ascii_contains_ci(hwid, k_specific_tokens[i].tok_apg) ||
            agx_ascii_contains_ci(hwid, k_specific_tokens[i].tok_ven_dev) ||
            agx_ascii_contains_ci(hwid, k_specific_tokens[i].tok_appl_gpu)) {
            return &k_agx_profiles[(uint32_t)k_specific_tokens[i].id];
        }
    }

    /* Pass B: Generic legacy ACPI _CID / M1 _HID ("APPL0002") */
    if (agx_ascii_contains_ci(hwid, "APPL0002") ||
        agx_ascii_contains_ci(hwid, "VEN_APPL&DEV_0002")) {
        if (out_is_generic != NULL) {
            *out_is_generic = true;
        }
        return &k_agx_profiles[(uint32_t)AGX_PROFILE_G13G_T8103];
    }

    return NULL;
}

const agx_hw_profile_t *agx_hw_profile_detect(
    const char *const *hwids,
    uint32_t hwid_count,
    const uint32_t *irqs,
    uint32_t irq_count,
    const uint64_t *mmio_bases,
    const uint64_t *mmio_sizes,
    uint32_t mmio_count) {
    const agx_hw_profile_t *generic_hwid_match = NULL;

    /* 1. SoC-specific ACPI Hardware ID (highest priority; immune to MMIO base collisions) */
    if (hwids != NULL) {
        for (uint32_t i = 0u; i < hwid_count; ++i) {
            bool is_generic = false;
            const agx_hw_profile_t *cand =
                agx_hw_profile_match_hwid(hwids[i], &is_generic);
            if (cand != NULL) {
                if (!is_generic) {
                    return cand;
                }
                if (generic_hwid_match == NULL) {
                    generic_hwid_match = cand;
                }
            }
        }
    }

    /* 2. Translated / Platform Interrupt (disambiguates T8112 SPI 714 vs T8103 563..579) */
    if (irqs != NULL) {
        for (uint32_t i = 0u; i < irq_count; ++i) {
            const agx_hw_profile_t *cand = agx_hw_profile_by_irq(irqs[i]);
            if (cand != NULL) {
                return cand;
            }
        }
    }

    /* 3. Unique MMIO (base + size) match (disambiguates T8132 0x3758000 at 0x204000000) */
    if (mmio_bases != NULL && mmio_sizes != NULL) {
        for (uint32_t i = 0u; i < mmio_count; ++i) {
            const uint64_t base = mmio_bases[i];
            const uint64_t size = mmio_sizes[i];
            if (base == 0ULL || size == 0ULL) {
                continue;
            }
            const agx_hw_profile_t *unique_cand = NULL;
            uint32_t matches = 0u;
            for (uint32_t p = 0u; p < (uint32_t)AGX_PROFILE_COUNT; ++p) {
                const agx_hw_profile_t *prof = &k_agx_profiles[p];
                if ((prof->sgx.base == base && prof->sgx.size == size) ||
                    (prof->gfx_asc.base == base && prof->gfx_asc.size == size)) {
                    unique_cand = prof;
                    ++matches;
                }
            }
            if (matches == 1u) {
                return unique_cand;
            }
        }
    }

    /* 4. Unique MMIO base match (e.g., 0x288000000 -> M4 Max T6041) */
    if (mmio_bases != NULL) {
        for (uint32_t i = 0u; i < mmio_count; ++i) {
            const uint64_t base = mmio_bases[i];
            if (base == 0ULL) {
                continue;
            }
            const agx_hw_profile_t *unique_cand = NULL;
            uint32_t matches = 0u;
            for (uint32_t p = 0u; p < (uint32_t)AGX_PROFILE_COUNT; ++p) {
                const agx_hw_profile_t *prof = &k_agx_profiles[p];
                if (prof->sgx.base == base || prof->gfx_asc.base == base) {
                    unique_cand = prof;
                    ++matches;
                }
            }
            if (matches == 1u) {
                return unique_cand;
            }
        }
    }

    /* 5. Generic legacy ACPI _HID ("APPL0002") when no higher-priority disambiguator matched */
    if (generic_hwid_match != NULL) {
        return generic_hwid_match;
    }

    /* 6. Shared MMIO base fallback (prefer M2 T8112 on 0x204000000 if no HWID/IRQ) */
    if (mmio_bases != NULL) {
        for (uint32_t i = 0u; i < mmio_count; ++i) {
            const uint64_t base = mmio_bases[i];
            if (base == 0ULL) {
                continue;
            }
            if (base == k_agx_profiles[AGX_PROFILE_G14G_T8112].sgx.base ||
                base == k_agx_profiles[AGX_PROFILE_G14G_T8112].gfx_asc.base) {
                return &k_agx_profiles[AGX_PROFILE_G14G_T8112];
            }
            for (uint32_t p = 0u; p < (uint32_t)AGX_PROFILE_COUNT; ++p) {
                const agx_hw_profile_t *prof = &k_agx_profiles[p];
                if (prof->sgx.base == base || prof->gfx_asc.base == base) {
                    return prof;
                }
            }
        }
    }

    /* 7. Safe default fallback when ACPI provides no HWID/IRQ/MMIO resources */
    return &k_agx_profiles[AGX_PROFILE_G14G_T8112];
}

static bool agx_power_spec_validate(const agx_hw_profile_t *p) {
    const agx_power_spec_t *pw = &p->power;
    if (pw->opp_count < 2u || pw->opp_count > AGX_MAX_PERF_STATES ||
        pw->opp_count != p->perf_state_count) {
        return false;
    }
    if (pw->min_pstate == 0u || pw->min_pstate >= pw->opp_count ||
        pw->boot_pstate < pw->min_pstate || pw->boot_pstate >= pw->max_pstate ||
        pw->nominal_pstate < pw->boot_pstate || pw->nominal_pstate > pw->max_pstate ||
        pw->max_pstate != pw->opp_count - 1u) {
        return false;
    }
    if (pw->avg_power_target_mw == 0u || pw->max_power_mw < pw->avg_power_target_mw ||
        pw->idle_to_off_ms == 0u || pw->thermal_throttle_mc == 0u ||
        pw->thermal_critical_mc <= pw->thermal_throttle_mc) {
        return false;
    }
    if (pw->opp_table[0].freq_mhz != 0u) {
        return false;
    }
    for (uint32_t i = 1u; i < pw->opp_count; ++i) {
        if (pw->opp_table[i].freq_mhz == 0u || pw->opp_table[i].volt_mv == 0u ||
            pw->opp_table[i].power_mw == 0u) {
            return false;
        }
        if (i > 1u &&
            (pw->opp_table[i].freq_mhz <= pw->opp_table[i - 1u].freq_mhz ||
             pw->opp_table[i].volt_mv < pw->opp_table[i - 1u].volt_mv)) {
            return false;
        }
    }
    if (pw->min_freq_mhz != pw->opp_table[pw->min_pstate].freq_mhz ||
        pw->boot_freq_mhz != pw->opp_table[pw->boot_pstate].freq_mhz ||
        pw->nominal_freq_mhz != pw->opp_table[pw->nominal_pstate].freq_mhz ||
        pw->turbo_freq_mhz != pw->opp_table[pw->max_pstate].freq_mhz) {
        return false;
    }
    return true;
}

bool agx_hw_profile_validate(const agx_hw_profile_t *p) {
    if (p == NULL) {
        return false;
    }
    if (p->soc_name == NULL || p->arch_name == NULL ||
        p->marketing_name == NULL || p->acpi_hwid == NULL) {
        return false;
    }
    if (p->generation < AGX_GEN_G13 || p->generation > AGX_GEN_G16) {
        return false;
    }
    if (p->max_gpu_cores == 0u || p->num_clusters == 0u ||
        p->cores_per_cluster == 0u) {
        return false;
    }
    if (p->max_gpu_cores > p->num_clusters * p->cores_per_cluster) {
        return false;
    }
    if (p->uat_page_size != 0x4000u || p->uat_context_count != 64u) {
        return false;
    }
    if (p->uat_va_bits < 39u || p->uat_va_bits > 42u) {
        return false;
    }
    if (p->uat_pa_bits < 40u || p->uat_pa_bits > 48u) {
        return false;
    }
    if (p->sgx.base == 0ULL || p->sgx.size == 0ULL ||
        p->gfx_asc.base == 0ULL || p->gfx_asc.size == 0ULL) {
        return false;
    }
    if ((p->sgx.base & 0x3FFFULL) != 0ULL ||
        (p->gfx_asc.base & 0x3FFFULL) != 0ULL) {
        return false;
    }
    if (p->irqs.first_irq == 0u || p->irqs.last_irq < p->irqs.first_irq) {
        return false;
    }
    /* SM 6.6 requires hardware 64-bit atomics */
    if ((p->capabilities & AGX_CAP_SM_6_6) != 0u &&
        (p->capabilities & AGX_CAP_64BIT_ATOMICS) == 0u) {
        return false;
    }
    if (p->wddm_sm_major == 6u && p->wddm_sm_minor >= 6u &&
        (p->capabilities & AGX_CAP_64BIT_ATOMICS) == 0u) {
        return false;
    }
    /* Multi-cluster consistency */
    if (p->num_clusters > 1u &&
        (p->capabilities & AGX_CAP_MULTI_CLUSTER) == 0u) {
        return false;
    }
    if (!agx_power_spec_validate(p)) {
        return false;
    }
    return true;
}

bool agx_hw_profile_has_cap(const agx_hw_profile_t *p, uint32_t cap) {
    if (p == NULL) {
        return false;
    }
    return (p->capabilities & cap) == cap;
}

bool agx_hw_profile_mmio_contains(const agx_hw_profile_t *p,
                                  uint64_t phys_addr, uint64_t size) {
    if (p == NULL || size == 0ULL) {
        return false;
    }
    return agx_window_contains(&p->sgx, phys_addr, size) ||
           agx_window_contains(&p->sgx_aux, phys_addr, size) ||
           agx_window_contains(&p->gfx_asc, phys_addr, size) ||
           agx_window_contains(&p->gfx_asc_aux, phys_addr, size);
}

bool agx_hw_profile_irq_in_range(const agx_hw_profile_t *p, uint32_t irq) {
    if (p == NULL) {
        return false;
    }
    return irq >= p->irqs.first_irq && irq <= p->irqs.last_irq;
}

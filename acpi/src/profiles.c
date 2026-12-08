/* SPDX-License-Identifier: MIT
 *
 * profiles.c — Built-in Apple Silicon SoC topology profiles:
 *   - t6041-16c  : Apple M4 Max 16-core (4E + 6P + 6P), 42-bit vGIC, ECAM 0x1CB0000000
 *   - t6041-14c  : Apple M4 Max 14-core (4E + 5P + 5P), 42-bit vGIC, ECAM 0x1CB0000000
 *   - t6040-14c  : Apple M4 Pro 14-core (4E + 5P + 5P), 42-bit vGIC, ECAM 0x1CB0000000
 *   - t6040-12c  : Apple M4 Pro 12-core (4E + 4P + 4P), 42-bit vGIC, ECAM 0x1CB0000000
 *   - t8132-10c  : Apple M4     10-core (6E + 4P),      42-bit vGIC, ECAM 0x1CB0000000
 *   - t8112-8c   : Apple M2      8-core (4E + 4P),      36-bit vGIC, ECAM 0x690000000
 *   - t6021-12c  : Apple M2 Max 12-core (4E + 4P + 4P), 42-bit vGIC, ECAM 0x580000000
 *   - t8103-8c   : Apple M1      8-core (4E + 4P),      36-bit vGIC, MSI 928+32
 *   - qemu-m4max : QEMU ARM64 virt bench emulating M4 Max 16-core (4E + 6P + 6P)
 */
#include "internal.h"

/* Per-SoC ACPI 6.5 CPPC v3 cluster OPP tables (aligned with m1n1 hv_win_cppc.c & SMBIOS Type 4).
 * NominalPerformance == NominalFrequency == ReferencePerformance across E & P clusters so
 * Windows ppm.sys computes exact live MHz from EL2 Reference/Delivered counters (0xF4009000). */
#define CPPC_T8103_E { .highest_perf = 2064u, .nominal_perf = 2064u, .lowest_nonlinear_perf = 972u,  .lowest_perf = 600u, .nominal_freq_mhz = 2064u, .lowest_freq_mhz = 600u }
#define CPPC_T8103_P { .highest_perf = 3204u, .nominal_perf = 2064u, .lowest_nonlinear_perf = 1284u, .lowest_perf = 600u, .nominal_freq_mhz = 2064u, .lowest_freq_mhz = 600u }
#define CPPC_T8112_E { .highest_perf = 2424u, .nominal_perf = 2424u, .lowest_nonlinear_perf = 1284u, .lowest_perf = 600u, .nominal_freq_mhz = 2424u, .lowest_freq_mhz = 600u }
#define CPPC_T8112_P { .highest_perf = 3492u, .nominal_perf = 2424u, .lowest_nonlinear_perf = 1452u, .lowest_perf = 660u, .nominal_freq_mhz = 2424u, .lowest_freq_mhz = 660u }
#define CPPC_T6021_E { .highest_perf = 2424u, .nominal_perf = 2424u, .lowest_nonlinear_perf = 1284u, .lowest_perf = 600u, .nominal_freq_mhz = 2424u, .lowest_freq_mhz = 600u }
#define CPPC_T6021_P { .highest_perf = 3504u, .nominal_perf = 2424u, .lowest_nonlinear_perf = 1452u, .lowest_perf = 702u, .nominal_freq_mhz = 2424u, .lowest_freq_mhz = 702u }
#define CPPC_T8132_E { .highest_perf = 2890u, .nominal_perf = 2890u, .lowest_nonlinear_perf = 1320u, .lowest_perf = 700u, .nominal_freq_mhz = 2890u, .lowest_freq_mhz = 700u }
#define CPPC_T8132_P { .highest_perf = 4408u, .nominal_perf = 2890u, .lowest_nonlinear_perf = 1668u, .lowest_perf = 700u, .nominal_freq_mhz = 2890u, .lowest_freq_mhz = 700u }
#define CPPC_T6040_E { .highest_perf = 2890u, .nominal_perf = 2890u, .lowest_nonlinear_perf = 1320u, .lowest_perf = 700u, .nominal_freq_mhz = 2890u, .lowest_freq_mhz = 700u }
#define CPPC_T6040_P { .highest_perf = 4512u, .nominal_perf = 2890u, .lowest_nonlinear_perf = 1668u, .lowest_perf = 700u, .nominal_freq_mhz = 2890u, .lowest_freq_mhz = 700u }
#define CPPC_T6041_E { .highest_perf = 2890u, .nominal_perf = 2890u, .lowest_nonlinear_perf = 1320u, .lowest_perf = 700u, .nominal_freq_mhz = 2890u, .lowest_freq_mhz = 700u }
#define CPPC_T6041_P { .highest_perf = 4512u, .nominal_perf = 2890u, .lowest_nonlinear_perf = 1668u, .lowest_perf = 700u, .nominal_freq_mhz = 2890u, .lowest_freq_mhz = 700u }

/* Standard Apple Silicon cache geometries */
#define CACHE_E_L1I  { .size = 128u * 1024u, .associativity = 8u,  .line_size = 64u  }
#define CACHE_E_L1D  { .size = 64u  * 1024u, .associativity = 8u,  .line_size = 64u  }
#define CACHE_E_L2   { .size = 4u * 1024u * 1024u, .associativity = 16u, .line_size = 128u }

#define CACHE_P_L1I  { .size = 192u * 1024u, .associativity = 6u,  .line_size = 64u  }
#define CACHE_P_L1D  { .size = 128u * 1024u, .associativity = 8u,  .line_size = 64u  }
#define CACHE_P_L2_M1 { .size = 12u * 1024u * 1024u, .associativity = 12u, .line_size = 128u }
#define CACHE_P_L2_16 { .size = 16u * 1024u * 1024u, .associativity = 16u, .line_size = 128u }

/* Standard ARM / Watari EL2 timer PPIs (Sec 29, NS EL1 30 ALWAYS_ON, Virt 27, NS EL2 26) */
#define GTDT_ARM_STANDARD                                                           \
    {                                                                               \
        .cnt_control_base    = 0xFFFFFFFFFFFFFFFFULL,                               \
        .cnt_read_base       = 0xFFFFFFFFFFFFFFFFULL,                               \
        .secure_pl1_gsiv     = 29u,                                                 \
        .secure_pl1_flags    = 0u,                                                  \
        .nonsecure_pl1_gsiv  = 30u,                                                 \
        .nonsecure_pl1_flags = ASI_GTDT_TIMER_ALWAYS_ON,                            \
        .virtual_gsiv        = 27u,                                                 \
        .virtual_flags       = 0u,                                                  \
        .nonsecure_pl2_gsiv  = 26u,                                                 \
        .nonsecure_pl2_flags = 0u,                                                  \
        .virtual_pl2_gsiv    = 0u,                                                  \
        .virtual_pl2_flags   = 0u,                                                  \
    }

#define FADT_PSCI_SMC                                                               \
    {                                                                               \
        .preferred_pm_profile = ASI_FADT_PM_DESKTOP,                                \
        .flags                = ASI_FADT_HW_REDUCED_ACPI,                           \
        .arm_boot_arch        = ASI_FADT_ARM_PSCI_COMPLIANT |                       \
                                ASI_FADT_ARM_PSCI_USE_SMC,                          \
        .x_dsdt               = 0ULL,                                               \
    }

#define FADT_PSCI_SMC_MOBILE                                                        \
    {                                                                               \
        .preferred_pm_profile = ASI_FADT_PM_MOBILE,                                 \
        .flags                = ASI_FADT_HW_REDUCED_ACPI,                           \
        .arm_boot_arch        = ASI_FADT_ARM_PSCI_COMPLIANT |                       \
                                ASI_FADT_ARM_PSCI_USE_SMC,                          \
        .x_dsdt               = 0ULL,                                               \
    }

#define FADT_PSCI_HVC                                                               \
    {                                                                               \
        .preferred_pm_profile = ASI_FADT_PM_DESKTOP,                                \
        .flags                = ASI_FADT_HW_REDUCED_ACPI,                           \
        .arm_boot_arch        = ASI_FADT_ARM_PSCI_COMPLIANT |                       \
                                ASI_FADT_ARM_PSCI_USE_HVC,                          \
        .x_dsdt               = 0ULL,                                               \
    }

#define FADT_PSCI_HVC_MOBILE                                                        \
    {                                                                               \
        .preferred_pm_profile = ASI_FADT_PM_MOBILE,                                 \
        .flags                = ASI_FADT_HW_REDUCED_ACPI,                           \
        .arm_boot_arch        = ASI_FADT_ARM_PSCI_COMPLIANT |                       \
                                ASI_FADT_ARM_PSCI_USE_HVC,                          \
        .x_dsdt               = 0ULL,                                               \
    }

#define OEM_APPLE(t0, t1, t2, t3, t4, t5, t6, t7, rev)                              \
    {                                                                               \
        .oem_id           = {'A', 'P', 'P', 'L', 'E', ' '},                         \
        .oem_table_id     = {t0, t1, t2, t3, t4, t5, t6, t7},                       \
        .oem_revision     = (rev),                                                  \
        .creator_id       = ASI_ID4('A', 'S', 'I', 'A'),                            \
        .creator_revision = 1u,                                                     \
    }

/* T6041 PCIe0 + UART + Apple stubs from live Mac16,5 IODT manifest.
 * High-AIC3 (>1019) and MSI-colliding IRQs use deterministic hypervisor SPIs in [704..767]:
 *   XHC1 (1651..1654) -> 704, XHC2 (1683..1686) -> 708,
 *   ANS0 (2583)       -> 712, COM0 (1559)       -> 713,
 *   CAM0 (646)        -> 715.
 */
#define T6041_PCIE0                                                                 \
    {                                                                               \
        .ecam_base   = 0x1CB0000000ULL,                                             \
        .ecam_size   = 0x10000000ULL, /* 256 MB, buses 0-8 */                       \
        .segment     = 0u,                                                          \
        .bus_min     = 0u,                                                          \
        .bus_max     = 8u,                                                          \
        .mmio32_bus  = 0x80000000ULL,                                               \
        .mmio32_host = 0xB80000000ULL, /* _TRA = 0xB00000000 */                     \
        .mmio32_size = 0x40000000ULL,  /* 1 GB */                                   \
        .mmio64_base = 0xBC0000000ULL,                                              \
        .mmio64_size = 0x20000000ULL,  /* 512 MB */                                 \
    }

#define T6041_UART                                                                  \
    {                                                                               \
        .base           = 0x429200000ULL,                                           \
        .size           = 0x4000u,                                                  \
        .irq            = ASI_GIC_PLAT_COM0_SPI, /* 713 (remapped from AIC3 1559) */ \
        .dbg2_subtype   = ASI_DBG2_SUBTYPE_APPLE_S5L,                               \
        .access_size    = 3u,                                                       \
        .bit_width      = 32u,                                                      \
        .hid            = "APPL8900",                                               \
        .namespace_path = "\\_SB.COM0",                                             \
    }

#define TPM_CRB_DEFAULT                                                             \
    {                                                                               \
        .present              = 1u,                                                 \
        .enabled              = 0u,                                                 \
        .base                 = ASI_TPM2_DEFAULT_BASE,                              \
        .size                 = ASI_TPM2_DEFAULT_SIZE,                              \
        .control_area_address = ASI_TPM2_DEFAULT_BASE + ASI_TPM2_CTRL_AREA_OFFSET,  \
        .start_method         = ASI_TPM2_START_METHOD_CRB,                          \
    }

#define EL2_SENSOR_DEFAULT                                                          \
    {                                                                               \
        .present              = 1u,                                                 \
        .base                 = ASI_EL2_SENSOR_MMIO_BASE,                           \
        .size                 = ASI_EL2_SENSOR_MMIO_SIZE,                           \
        .ged_irq              = ASI_GIC_PLAT_GED0_SPI,                              \
    }

#define T6041_STUBS_COUNT 12u

#define T6041_STUBS                                                                 \
    {                                                                               \
        /* USB-C Port 1 DWC3 xHCI (Port 0 reserved for m1n1 debug tether) */        \
        { .name = "XHC1", .hid = "PNP0D10", .cid = NULL, .uid = 1,                  \
          .mmio_base = 0x38A280000ULL, .mmio_size = 0x10000ULL,                     \
          .irq = ASI_GIC_PLAT_XHCI1_SPI, .cca = 1u, .enabled = 1u },                \
        /* USB-C Port 2 DWC3 xHCI (AWFL bit 1 / HV_WIN_FLAG_XHCI) */                \
        { .name = "XHC2", .hid = "PNP0D10", .cid = NULL, .uid = 2,                  \
          .mmio_base = 0x392280000ULL, .mmio_size = 0x10000ULL,                     \
          .irq = ASI_GIC_PLAT_XHCI2_SPI, .awfl_mask = ASI_ACPI_AWFL_XHC2,           \
          .cca = 1u, .enabled = 0u },                                               \
        /* DockChannel MTP Keyboard/Trackpad (APPL0004: irq=reg[1], cfg=reg[2], data=reg[3], mtp asc; AWFL bit 3) */ \
        { .name = "AINP", .hid = "APPL0004", .cid = NULL, .uid = 0,                 \
          .mmio_base  = 0x514B14000ULL, .mmio_size  = 0x4000ULL,                    \
          .mmio2_base = 0x514B30000ULL, .mmio2_size = 0x4000ULL,                    \
          .mmio3_base = 0x514B34000ULL, .mmio3_size = 0x4000ULL,                    \
          .mmio4_base = 0x514600000ULL, .mmio4_size = 0x88000ULL,                   \
          .irq = 776u, .awfl_mask = ASI_ACPI_AWFL_INPUT, .cca = 1u, .enabled = 0u }, \
        /* ANS2 NVMe Split-BAR 4-range: [0]=NVMe, [1]=NVMMU, [2]=ASC+Mbox, [3]=SART (AWFL bit 2) */ \
        { .name = "ANS0", .hid = "APPL6041", .cid = "APPL0003", .uid = 0,           \
          .mmio_base  = 0x44DCC0000ULL, .mmio_size  = 0x10000ULL,                   \
          .mmio2_base = 0x40DCC0000ULL, .mmio2_size = 0x60010ULL,                   \
          .mmio3_base = 0x409600000ULL, .mmio3_size = 0x88000ULL,                   \
          .mmio4_base = 0x40DC50000ULL, .mmio4_size = 0xC000ULL,                    \
          .irq = ASI_GIC_PLAT_ANS0_SPI, .awfl_mask = ASI_ACPI_AWFL_ANS,             \
          .cca = 1u, .enabled = 0u },                                               \
        /* AGX G16X GPU: unified sgx aperture (encloses sgx_aux +0xD00000 & gfx-asc +0x2600000), SPI 714 */ \
        { .name = "AGX0", .hid = "APG06041", .cid = "APPL0002", .uid = 0,           \
          .mmio_base  = 0x288000000ULL, .mmio_size  = 0x3758000ULL,                 \
          .irq = ASI_GIC_PLAT_AGX0_SPI, .awfl_mask = ASI_ACPI_AWFL_AGX,             \
          .cca = 1u, .enabled = 0u },                                               \
        /* Audio: admac-base-ns (IRQ 754) + admac-leap-ns (IRQ 757) */              \
        { .name = "AUD0", .hid = "APA06041", .cid = "APPL0005", .uid = 0,           \
          .mmio_base  = 0x513800000ULL, .mmio_size  = 0x34000ULL,                   \
          .mmio2_base = 0x513300000ULL, .mmio2_size = 0x34000ULL,                   \
          .irq = 754u, .irq2 = 757u, .awfl_mask = ASI_ACPI_AWFL_AUDIO,              \
          .cca = 1u, .enabled = 0u },                                               \
        /* Power PEP DVFS clusters: E + P0 + P1 */                                  \
        { .name = "PEP0", .hid = "APPL0006", .cid = NULL, .uid = 0,                 \
          .mmio_base  = 0x210E00000ULL, .mmio_size  = 0x40000ULL,                   \
          .mmio2_base = 0x211E00000ULL, .mmio2_size = 0x40000ULL,                   \
          .mmio3_base = 0x212E00000ULL, .mmio3_size = 0x40000ULL,                   \
          .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },  \
        /* SMC Battery / Thermal / Fan (I2A recv-not-empty = irqs[3] = SPI 999, NOT 996 send-empty!) */ \
        { .name = "SMC0", .hid = "APPL0007", .cid = NULL, .uid = 0,                 \
          .mmio_base = 0x50C600000ULL, .mmio_size = 0x88000ULL,                     \
          .irq = 999u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u }, \
        /* USB-C PD (UCM0): Mac16,5 live ioreg SPMI ACE3 nub-spmi-a0 + nub-spmi-a1 (AWFL Power) */ \
        { .name = "UCM0", .hid = "APPL0008", .cid = NULL, .uid = 0,                 \
          .mmio_base  = 0x509188000ULL, .mmio_size  = 0x4000ULL,                    \
          .mmio2_base = 0x509184000ULL, .mmio2_size = 0x4000ULL,                    \
          .mmio3_base = 0x509180000ULL, .mmio3_size = 0x4000ULL,                    \
          .mmio4_base = 0x509198000ULL, .mmio4_size = 0x4000ULL,                    \
          .mmio5_base = 0x509194000ULL, .mmio5_size = 0x4000ULL,                    \
          .mmio6_base = 0x509190000ULL, .mmio6_size = 0x4000ULL,                    \
          .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },  \
        /* Apple ISP Camera (isp0@80000000 from hardware/t6041_mac16_5.json; AIC3 646 -> SPI 715) */ \
        { .name = "CAM0", .hid = "APC06041", .cid = "APPL000B", .uid = 0,           \
          .mmio_base  = 0x580000000ULL, .mmio_size  = 0x3FF0000ULL,                 \
          .mmio2_base = 0x502280000ULL, .mmio2_size = 0x402CULL,                    \
          .mmio3_base = 0x5022A0000ULL, .mmio3_size = 0x4000ULL,                    \
          .irq = ASI_GIC_PLAT_CAM0_SPI, .awfl_mask = ASI_ACPI_AWFL_CAMERA,          \
          .cca = 1u, .enabled = 0u },                                               \
        /* USB-C Port 0 ATC-PHY + LPDPTX + DP Crossbar (Port 0 tether: NEVER gated on AWFL) */ \
        { .name = "ATC0", .hid = "APPL000C", .cid = NULL, .uid = 0,                 \
          .mmio_base  = 0x382A90000ULL, .mmio_size  = 0x4000ULL,                    \
          .mmio2_base = 0x382800000ULL, .mmio2_size = 0x4000ULL,                    \
          .mmio3_base = 0x38324C000ULL, .mmio3_size = 0x4000ULL,                    \
          .irq = 0u, .cca = 1u, .enabled = 0u },                                    \
        /* USB-C Port 1 ATC-PHY + LPDPTX + DP Crossbar (hardware/t6041_mac16_5.json) */ \
        { .name = "ATC1", .hid = "APPL000C", .cid = NULL, .uid = 1,                 \
          .mmio_base  = 0x38AA90000ULL, .mmio_size  = 0x4000ULL,                    \
          .mmio2_base = 0x38A800000ULL, .mmio2_size = 0x4000ULL,                    \
          .mmio3_base = 0x38B24C000ULL, .mmio3_size = 0x4000ULL,                    \
          .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_EXT_DP, .cca = 1u, .enabled = 0u }, \
    }

static const asi_soc_topology profiles[] = {
    /* 1. M4 Max (T6041) 16-core full die: 4E + 6P + 6P */
    {
        .name            = "t6041-16c",
        .soc_name        = "Apple M4 Max (T6041, 16-core 4E+6P+6P)",
        .oem             = OEM_APPLE('T', '6', '0', '4', '1', '1', '6', 'C', 0x6041u),
        .vaddr_bits      = 42u,
        .gicd_override   = 0ULL,
        .gicr_override   = 0ULL,
        .gicr_stride     = ASI_GICR_STRIDE_DEFAULT,
        .vgic_maint_gsiv = 25u,
        .gicd_first      = 1u,
        .msi_doorbell    = 0xFFFFF000ULL,
        .msi_flags       = ASI_GIC_MSI_FLAG_OVERRIDE,
        .msi_spi_base    = ASI_GIC_MSI_SPI_BASE,
        .msi_spi_count   = ASI_GIC_MSI_SPI_COUNT,
        .nclusters       = 3u,
        .clusters        = {
            { .cluster_id = 0, .efficiency = 0, .ncores = 4, .mpidr_base = 0x00000ULL,
              .l1i = CACHE_E_L1I, .l1d = CACHE_E_L1D, .l2 = CACHE_E_L2, .cppc = CPPC_T6041_E },
            { .cluster_id = 1, .efficiency = 1, .ncores = 6, .mpidr_base = 0x10100ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6041_P },
            { .cluster_id = 2, .efficiency = 1, .ncores = 6, .mpidr_base = 0x10200ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6041_P },
        },
        .boot_cpu_index  = 0u,
        .gtdt            = GTDT_ARM_STANDARD,
        .fadt            = FADT_PSCI_SMC_MOBILE,
        .npcie           = 1u,
        .pcie            = { T6041_PCIE0 },
        .has_uart        = 1u,
        .uart            = T6041_UART,
        .nstubs          = T6041_STUBS_COUNT,
        .stubs           = T6041_STUBS,
        .tpm             = TPM_CRB_DEFAULT,
        .el2_sensor      = EL2_SENSOR_DEFAULT,
        /* Opt-in Hardware Media Engine (MED0: AVD0 + DART-AVD0 + AVE0 + DART-AVE0 + AJP0/1 + DARTs).
         * Live Mac16,5 IODT verified (avd0@80000000, ave0@83100000, jpeg0/1@87000000/87060000).
         * AVD0 split around dart-avd0 (0x281020000+0xC000) and AJP0/1 trimmed before dart-jpeg0/1
         * for zero MMIO overlap. SPIs 719..721 avoid MSI [512..703] and reserved GFX-ASC SPI 718. */
        .media           = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "MED0",
            .hid       = "APM06041",
            .cid       = "APPL000E",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_MEDIA,
            .nbars     = 12u,
            .bars      = {
                { 0x280000000ULL, 0x01020000ULL }, /* [0]  AVD0 low aperture [0x280000000..0x28101FFFF] */
                { 0x281020000ULL, 0x0000C000ULL }, /* [1]  DART-AVD0 (dart,t8110, dart-id 0x24) */
                { 0x28102C000ULL, 0x003D8000ULL }, /* [2]  AVD0 high aperture (PIODMA/CM3/SRAM/MBOX/CTRL) */
                { 0x283100000ULL, 0x0045C000ULL }, /* [3]  AVE0 core registers (ave0 reg[0]) */
                { 0x283800000ULL, 0x00800000ULL }, /* [4]  AVE0 SRAM / FW window (ave0 reg[1]) */
                { 0x283050000ULL, 0x00004000ULL }, /* [5]  AVE0 ASC/AKF mailbox (ave0 reg[2]) */
                { 0x2830A0000ULL, 0x0000C000ULL }, /* [6]  DART-AVE0 (dart-ave0 reg[0], dart-id 19) */
                { 0x283080000ULL, 0x0000C000ULL }, /* [7]  DART-AVE0 CPUDART (dart-ave0 reg[1]) */
                { 0x487000000ULL, 0x00020000ULL }, /* [8]  AJP0 (jpeg0 reg[0] trimmed before dart-jpeg0) */
                { 0x487020000ULL, 0x0000C000ULL }, /* [9]  DART-AJP0 (dart-jpeg0 reg[0], dart-id 0x21) */
                { 0x487060000ULL, 0x00020000ULL }, /* [10] AJP1 (jpeg1 reg[0] trimmed before dart-jpeg1) */
                { 0x487080000ULL, 0x0000C000ULL }, /* [11] DART-AJP1 (dart-jpeg1 reg[0], dart-id 0x22) */
            },
            .nirqs     = 3u,
            .irqs      = {
                ASI_GIC_PLAT_AVD0_SPI, /* 719 */
                ASI_GIC_PLAT_AVE0_SPI, /* 720 */
                ASI_GIC_PLAT_AJP0_SPI, /* 721 */
            },
        },
        /* Opt-in Apple Neural Engine (ANE0: ane0@84000000 + dart-ane0@85800000, live Mac16,5 IODT).
         * ane0 reg[0] trimmed to 0x1800000 before dart-ane0; omits shared PMGR0 perf 0x5022A0000
         * owned by CAM0 BAR2 so zero cross-device MMIO overlap occurs. AIC3 1054 -> SPI 722. */
        .ane             = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "ANE0",
            .hid       = "APN06041",
            .cid       = "APPL8900",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_ANE,
            .nbars     = 5u,
            .bars      = {
                { 0x484000000ULL, 0x01800000ULL }, /* [0] ane0 reg[0] trimmed before dart-ane0 */
                { 0x485800000ULL, 0x0000C000ULL }, /* [1] dart-ane0 reg[0] (DARTLLT) */
                { 0x485820000ULL, 0x0000C000ULL }, /* [2] dart-ane0 reg[1] (DARTBRD) */
                { 0x485840000ULL, 0x0000C000ULL }, /* [3] dart-ane0 reg[2] (DARTBWR) */
                { 0x485810000ULL, 0x00004000ULL }, /* [4] dart-ane0 reg[3] (DAPFLLT) */
            },
            .nirqs     = 1u,
            .irqs      = {
                ASI_GIC_PLAT_ANE0_SPI, /* 722 (remapped from AIC3 1054) */
            },
        },
    },

    /* 2. M4 Max (T6041) 14-core binned SKU: 4E + 5P + 5P */
    {
        .name            = "t6041-14c",
        .soc_name        = "Apple M4 Max (T6041, 14-core 4E+5P+5P)",
        .oem             = OEM_APPLE('T', '6', '0', '4', '1', '1', '4', 'C', 0x6041u),
        .vaddr_bits      = 42u,
        .gicd_override   = 0ULL,
        .gicr_override   = 0ULL,
        .gicr_stride     = ASI_GICR_STRIDE_DEFAULT,
        .vgic_maint_gsiv = 25u,
        .gicd_first      = 1u,
        .msi_doorbell    = 0xFFFFF000ULL,
        .msi_flags       = ASI_GIC_MSI_FLAG_OVERRIDE,
        .msi_spi_base    = ASI_GIC_MSI_SPI_BASE,
        .msi_spi_count   = ASI_GIC_MSI_SPI_COUNT,
        .nclusters       = 3u,
        .clusters        = {
            { .cluster_id = 0, .efficiency = 0, .ncores = 4, .mpidr_base = 0x00000ULL,
              .l1i = CACHE_E_L1I, .l1d = CACHE_E_L1D, .l2 = CACHE_E_L2, .cppc = CPPC_T6041_E },
            { .cluster_id = 1, .efficiency = 1, .ncores = 5, .mpidr_base = 0x10100ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6041_P },
            { .cluster_id = 2, .efficiency = 1, .ncores = 5, .mpidr_base = 0x10200ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6041_P },
        },
        .boot_cpu_index  = 0u,
        .gtdt            = GTDT_ARM_STANDARD,
        .fadt            = FADT_PSCI_SMC_MOBILE,
        .npcie           = 1u,
        .pcie            = { T6041_PCIE0 },
        .has_uart        = 1u,
        .uart            = T6041_UART,
        .nstubs          = T6041_STUBS_COUNT,
        .stubs           = T6041_STUBS,
        .tpm             = TPM_CRB_DEFAULT,
        .el2_sensor      = EL2_SENSOR_DEFAULT,
        .media           = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "MED0",
            .hid       = "APM06041",
            .cid       = "APPL000E",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_MEDIA,
            .nbars     = 12u,
            .bars      = {
                { 0x280000000ULL, 0x01020000ULL },
                { 0x281020000ULL, 0x0000C000ULL },
                { 0x28102C000ULL, 0x003D8000ULL },
                { 0x283100000ULL, 0x0045C000ULL },
                { 0x283800000ULL, 0x00800000ULL },
                { 0x283050000ULL, 0x00004000ULL },
                { 0x2830A0000ULL, 0x0000C000ULL },
                { 0x283080000ULL, 0x0000C000ULL },
                { 0x487000000ULL, 0x00020000ULL },
                { 0x487020000ULL, 0x0000C000ULL },
                { 0x487060000ULL, 0x00020000ULL },
                { 0x487080000ULL, 0x0000C000ULL },
            },
            .nirqs     = 3u,
            .irqs      = {
                ASI_GIC_PLAT_AVD0_SPI,
                ASI_GIC_PLAT_AVE0_SPI,
                ASI_GIC_PLAT_AJP0_SPI,
            },
        },
        .ane             = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "ANE0",
            .hid       = "APN06041",
            .cid       = "APPL8900",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_ANE,
            .nbars     = 5u,
            .bars      = {
                { 0x484000000ULL, 0x01800000ULL },
                { 0x485800000ULL, 0x0000C000ULL },
                { 0x485820000ULL, 0x0000C000ULL },
                { 0x485840000ULL, 0x0000C000ULL },
                { 0x485810000ULL, 0x00004000ULL },
            },
            .nirqs     = 1u,
            .irqs      = {
                ASI_GIC_PLAT_ANE0_SPI,
            },
        },
    },

    /* 3. M4 Pro (T6040 / Brava Chop) 14-core full die: 4E + 5P + 5P */
    {
        .name            = "t6040-14c",
        .soc_name        = "Apple M4 Pro (T6040, 14-core 4E+5P+5P)",
        .oem             = OEM_APPLE('T', '6', '0', '4', '0', '1', '4', 'C', 0x6040u),
        .vaddr_bits      = 42u,
        .gicd_override   = 0ULL,
        .gicr_override   = 0ULL,
        .gicr_stride     = ASI_GICR_STRIDE_DEFAULT,
        .vgic_maint_gsiv = 25u,
        .gicd_first      = 1u,
        .msi_doorbell    = 0xFFFFF000ULL,
        .msi_flags       = ASI_GIC_MSI_FLAG_OVERRIDE,
        .msi_spi_base    = ASI_GIC_MSI_SPI_BASE,
        .msi_spi_count   = ASI_GIC_MSI_SPI_COUNT,
        .nclusters       = 3u,
        .clusters        = {
            { .cluster_id = 0, .efficiency = 0, .ncores = 4, .mpidr_base = 0x00000ULL,
              .l1i = CACHE_E_L1I, .l1d = CACHE_E_L1D, .l2 = CACHE_E_L2, .cppc = CPPC_T6040_E },
            { .cluster_id = 1, .efficiency = 1, .ncores = 5, .mpidr_base = 0x10100ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6040_P },
            { .cluster_id = 2, .efficiency = 1, .ncores = 5, .mpidr_base = 0x10200ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6040_P },
        },
        .boot_cpu_index  = 0u,
        .gtdt            = GTDT_ARM_STANDARD,
        .fadt            = FADT_PSCI_SMC_MOBILE,
        .npcie           = 1u,
        .pcie            = { T6041_PCIE0 },
        .has_uart        = 1u,
        .uart            = T6041_UART,
        .nstubs          = 12u,
        .stubs           = {
            { .name = "XHC1", .hid = "PNP0D10", .cid = NULL, .uid = 1,
              .mmio_base = 0x38A280000ULL, .mmio_size = 0x10000ULL,
              .irq = ASI_GIC_PLAT_XHCI1_SPI, .cca = 1u, .enabled = 1u },
            { .name = "XHC2", .hid = "PNP0D10", .cid = NULL, .uid = 2,
              .mmio_base = 0x392280000ULL, .mmio_size = 0x10000ULL,
              .irq = ASI_GIC_PLAT_XHCI2_SPI, .awfl_mask = ASI_ACPI_AWFL_XHC2,
              .cca = 1u, .enabled = 0u },
            { .name = "AINP", .hid = "APPL0004", .cid = NULL, .uid = 0,
              .mmio_base  = 0x514B14000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x514B30000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x514B34000ULL, .mmio3_size = 0x4000ULL,
              .mmio4_base = 0x514600000ULL, .mmio4_size = 0x88000ULL,
              .irq = 776u, .awfl_mask = ASI_ACPI_AWFL_INPUT, .cca = 1u, .enabled = 0u },
            { .name = "ANS0", .hid = "APPL6040", .cid = "APPL0003", .uid = 0,
              .mmio_base  = 0x44DCC0000ULL, .mmio_size  = 0x10000ULL,
              .mmio2_base = 0x40DCC0000ULL, .mmio2_size = 0x60010ULL,
              .mmio3_base = 0x409600000ULL, .mmio3_size = 0x88000ULL,
              .mmio4_base = 0x40DC50000ULL, .mmio4_size = 0xC000ULL,
              .irq = ASI_GIC_PLAT_ANS0_SPI, .awfl_mask = ASI_ACPI_AWFL_ANS,
              .cca = 1u, .enabled = 0u },
            { .name = "AGX0", .hid = "APG06040", .cid = "APPL0002", .uid = 0,
              .mmio_base  = 0x288000000ULL, .mmio_size  = 0x3758000ULL,
              .irq = ASI_GIC_PLAT_AGX0_SPI, .awfl_mask = ASI_ACPI_AWFL_AGX,
              .cca = 1u, .enabled = 0u },
            { .name = "AUD0", .hid = "APA06040", .cid = "APPL0005", .uid = 0,
              .mmio_base  = 0x513800000ULL, .mmio_size  = 0x34000ULL,
              .mmio2_base = 0x513300000ULL, .mmio2_size = 0x34000ULL,
              .irq = 754u, .irq2 = 757u, .awfl_mask = ASI_ACPI_AWFL_AUDIO,
              .cca = 1u, .enabled = 0u },
            { .name = "PEP0", .hid = "APPL0006", .cid = NULL, .uid = 0,
              .mmio_base  = 0x210E00000ULL, .mmio_size  = 0x40000ULL,
              .mmio2_base = 0x211E00000ULL, .mmio2_size = 0x40000ULL,
              .mmio3_base = 0x212E00000ULL, .mmio3_size = 0x40000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            { .name = "SMC0", .hid = "APPL0007", .cid = NULL, .uid = 0,
              .mmio_base = 0x50C600000ULL, .mmio_size = 0x88000ULL,
              .irq = 999u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            { .name = "UCM0", .hid = "APPL0008", .cid = NULL, .uid = 0,
              .mmio_base  = 0x509188000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x509184000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x509180000ULL, .mmio3_size = 0x4000ULL,
              .mmio4_base = 0x509198000ULL, .mmio4_size = 0x4000ULL,
              .mmio5_base = 0x509194000ULL, .mmio5_size = 0x4000ULL,
              .mmio6_base = 0x509190000ULL, .mmio6_size = 0x4000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            { .name = "CAM0", .hid = "APC06040", .cid = "APPL000B", .uid = 0,
              .mmio_base  = 0x580000000ULL, .mmio_size  = 0x3FF0000ULL,
              .mmio2_base = 0x502280000ULL, .mmio2_size = 0x402CULL,
              .mmio3_base = 0x5022A0000ULL, .mmio3_size = 0x4000ULL,
              .irq = ASI_GIC_PLAT_CAM0_SPI, .awfl_mask = ASI_ACPI_AWFL_CAMERA,
              .cca = 1u, .enabled = 0u },
            { .name = "ATC0", .hid = "APPL000C", .cid = NULL, .uid = 0,
              .mmio_base  = 0x382A90000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x382800000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x38324C000ULL, .mmio3_size = 0x4000ULL,
              .irq = 0u, .cca = 1u, .enabled = 0u },
            { .name = "ATC1", .hid = "APPL000C", .cid = NULL, .uid = 1,
              .mmio_base  = 0x38AA90000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x38A800000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x38B24C000ULL, .mmio3_size = 0x4000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_EXT_DP, .cca = 1u, .enabled = 0u },
        },
        .tpm             = TPM_CRB_DEFAULT,
        .el2_sensor      = EL2_SENSOR_DEFAULT,
        .media           = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "MED0",
            .hid       = "APM06040",
            .cid       = "APPL000E",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_MEDIA,
            .nbars     = 12u,
            .bars      = {
                { 0x280000000ULL, 0x01020000ULL },
                { 0x281020000ULL, 0x0000C000ULL },
                { 0x28102C000ULL, 0x003D8000ULL },
                { 0x283100000ULL, 0x0045C000ULL },
                { 0x283800000ULL, 0x00800000ULL },
                { 0x283050000ULL, 0x00004000ULL },
                { 0x2830A0000ULL, 0x0000C000ULL },
                { 0x283080000ULL, 0x0000C000ULL },
                { 0x487000000ULL, 0x00020000ULL },
                { 0x487020000ULL, 0x0000C000ULL },
                { 0x487060000ULL, 0x00020000ULL },
                { 0x487080000ULL, 0x0000C000ULL },
            },
            .nirqs     = 3u,
            .irqs      = {
                ASI_GIC_PLAT_AVD0_SPI,
                ASI_GIC_PLAT_AVE0_SPI,
                ASI_GIC_PLAT_AJP0_SPI,
            },
        },
        .ane             = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "ANE0",
            .hid       = "APN06040",
            .cid       = "APPL8900",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_ANE,
            .nbars     = 5u,
            .bars      = {
                { 0x484000000ULL, 0x01800000ULL },
                { 0x485800000ULL, 0x0000C000ULL },
                { 0x485820000ULL, 0x0000C000ULL },
                { 0x485840000ULL, 0x0000C000ULL },
                { 0x485810000ULL, 0x00004000ULL },
            },
            .nirqs     = 1u,
            .irqs      = {
                ASI_GIC_PLAT_ANE0_SPI,
            },
        },
    },

    /* 4. M4 Pro (T6040 / Brava Chop) 12-core binned SKU: 4E + 4P + 4P */
    {
        .name            = "t6040-12c",
        .soc_name        = "Apple M4 Pro (T6040, 12-core 4E+4P+4P)",
        .oem             = OEM_APPLE('T', '6', '0', '4', '0', '1', '2', 'C', 0x6040u),
        .vaddr_bits      = 42u,
        .gicd_override   = 0ULL,
        .gicr_override   = 0ULL,
        .gicr_stride     = ASI_GICR_STRIDE_DEFAULT,
        .vgic_maint_gsiv = 25u,
        .gicd_first      = 1u,
        .msi_doorbell    = 0xFFFFF000ULL,
        .msi_flags       = ASI_GIC_MSI_FLAG_OVERRIDE,
        .msi_spi_base    = ASI_GIC_MSI_SPI_BASE,
        .msi_spi_count   = ASI_GIC_MSI_SPI_COUNT,
        .nclusters       = 3u,
        .clusters        = {
            { .cluster_id = 0, .efficiency = 0, .ncores = 4, .mpidr_base = 0x00000ULL,
              .l1i = CACHE_E_L1I, .l1d = CACHE_E_L1D, .l2 = CACHE_E_L2, .cppc = CPPC_T6040_E },
            { .cluster_id = 1, .efficiency = 1, .ncores = 4, .mpidr_base = 0x10100ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6040_P },
            { .cluster_id = 2, .efficiency = 1, .ncores = 4, .mpidr_base = 0x10200ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6040_P },
        },
        .boot_cpu_index  = 0u,
        .gtdt            = GTDT_ARM_STANDARD,
        .fadt            = FADT_PSCI_SMC_MOBILE,
        .npcie           = 1u,
        .pcie            = { T6041_PCIE0 },
        .has_uart        = 1u,
        .uart            = T6041_UART,
        .nstubs          = 12u,
        .stubs           = {
            { .name = "XHC1", .hid = "PNP0D10", .cid = NULL, .uid = 1,
              .mmio_base = 0x38A280000ULL, .mmio_size = 0x10000ULL,
              .irq = ASI_GIC_PLAT_XHCI1_SPI, .cca = 1u, .enabled = 1u },
            { .name = "XHC2", .hid = "PNP0D10", .cid = NULL, .uid = 2,
              .mmio_base = 0x392280000ULL, .mmio_size = 0x10000ULL,
              .irq = ASI_GIC_PLAT_XHCI2_SPI, .awfl_mask = ASI_ACPI_AWFL_XHC2,
              .cca = 1u, .enabled = 0u },
            { .name = "AINP", .hid = "APPL0004", .cid = NULL, .uid = 0,
              .mmio_base  = 0x514B14000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x514B30000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x514B34000ULL, .mmio3_size = 0x4000ULL,
              .mmio4_base = 0x514600000ULL, .mmio4_size = 0x88000ULL,
              .irq = 776u, .awfl_mask = ASI_ACPI_AWFL_INPUT, .cca = 1u, .enabled = 0u },
            { .name = "ANS0", .hid = "APPL6040", .cid = "APPL0003", .uid = 0,
              .mmio_base  = 0x44DCC0000ULL, .mmio_size  = 0x10000ULL,
              .mmio2_base = 0x40DCC0000ULL, .mmio2_size = 0x60010ULL,
              .mmio3_base = 0x409600000ULL, .mmio3_size = 0x88000ULL,
              .mmio4_base = 0x40DC50000ULL, .mmio4_size = 0xC000ULL,
              .irq = ASI_GIC_PLAT_ANS0_SPI, .awfl_mask = ASI_ACPI_AWFL_ANS,
              .cca = 1u, .enabled = 0u },
            { .name = "AGX0", .hid = "APG06040", .cid = "APPL0002", .uid = 0,
              .mmio_base  = 0x288000000ULL, .mmio_size  = 0x3758000ULL,
              .irq = ASI_GIC_PLAT_AGX0_SPI, .awfl_mask = ASI_ACPI_AWFL_AGX,
              .cca = 1u, .enabled = 0u },
            { .name = "AUD0", .hid = "APA06040", .cid = "APPL0005", .uid = 0,
              .mmio_base  = 0x513800000ULL, .mmio_size  = 0x34000ULL,
              .mmio2_base = 0x513300000ULL, .mmio2_size = 0x34000ULL,
              .irq = 754u, .irq2 = 757u, .awfl_mask = ASI_ACPI_AWFL_AUDIO,
              .cca = 1u, .enabled = 0u },
            { .name = "PEP0", .hid = "APPL0006", .cid = NULL, .uid = 0,
              .mmio_base  = 0x210E00000ULL, .mmio_size  = 0x40000ULL,
              .mmio2_base = 0x211E00000ULL, .mmio2_size = 0x40000ULL,
              .mmio3_base = 0x212E00000ULL, .mmio3_size = 0x40000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            { .name = "SMC0", .hid = "APPL0007", .cid = NULL, .uid = 0,
              .mmio_base = 0x50C600000ULL, .mmio_size = 0x88000ULL,
              .irq = 999u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            { .name = "UCM0", .hid = "APPL0008", .cid = NULL, .uid = 0,
              .mmio_base  = 0x509188000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x509184000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x509180000ULL, .mmio3_size = 0x4000ULL,
              .mmio4_base = 0x509198000ULL, .mmio4_size = 0x4000ULL,
              .mmio5_base = 0x509194000ULL, .mmio5_size = 0x4000ULL,
              .mmio6_base = 0x509190000ULL, .mmio6_size = 0x4000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            { .name = "CAM0", .hid = "APC06040", .cid = "APPL000B", .uid = 0,
              .mmio_base  = 0x580000000ULL, .mmio_size  = 0x3FF0000ULL,
              .mmio2_base = 0x502280000ULL, .mmio2_size = 0x402CULL,
              .mmio3_base = 0x5022A0000ULL, .mmio3_size = 0x4000ULL,
              .irq = ASI_GIC_PLAT_CAM0_SPI, .awfl_mask = ASI_ACPI_AWFL_CAMERA,
              .cca = 1u, .enabled = 0u },
            { .name = "ATC0", .hid = "APPL000C", .cid = NULL, .uid = 0,
              .mmio_base  = 0x382A90000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x382800000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x38324C000ULL, .mmio3_size = 0x4000ULL,
              .irq = 0u, .cca = 1u, .enabled = 0u },
            { .name = "ATC1", .hid = "APPL000C", .cid = NULL, .uid = 1,
              .mmio_base  = 0x38AA90000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x38A800000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x38B24C000ULL, .mmio3_size = 0x4000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_EXT_DP, .cca = 1u, .enabled = 0u },
        },
        .tpm             = TPM_CRB_DEFAULT,
        .el2_sensor      = EL2_SENSOR_DEFAULT,
        .media           = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "MED0",
            .hid       = "APM06040",
            .cid       = "APPL000E",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_MEDIA,
            .nbars     = 12u,
            .bars      = {
                { 0x280000000ULL, 0x01020000ULL },
                { 0x281020000ULL, 0x0000C000ULL },
                { 0x28102C000ULL, 0x003D8000ULL },
                { 0x283100000ULL, 0x0045C000ULL },
                { 0x283800000ULL, 0x00800000ULL },
                { 0x283050000ULL, 0x00004000ULL },
                { 0x2830A0000ULL, 0x0000C000ULL },
                { 0x283080000ULL, 0x0000C000ULL },
                { 0x487000000ULL, 0x00020000ULL },
                { 0x487020000ULL, 0x0000C000ULL },
                { 0x487060000ULL, 0x00020000ULL },
                { 0x487080000ULL, 0x0000C000ULL },
            },
            .nirqs     = 3u,
            .irqs      = {
                ASI_GIC_PLAT_AVD0_SPI,
                ASI_GIC_PLAT_AVE0_SPI,
                ASI_GIC_PLAT_AJP0_SPI,
            },
        },
        .ane             = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "ANE0",
            .hid       = "APN06040",
            .cid       = "APPL8900",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_ANE,
            .nbars     = 5u,
            .bars      = {
                { 0x484000000ULL, 0x01800000ULL },
                { 0x485800000ULL, 0x0000C000ULL },
                { 0x485820000ULL, 0x0000C000ULL },
                { 0x485840000ULL, 0x0000C000ULL },
                { 0x485810000ULL, 0x00004000ULL },
            },
            .nirqs     = 1u,
            .irqs      = {
                ASI_GIC_PLAT_ANE0_SPI,
            },
        },
    },

    /* 5. M4 (T8132 / Donan) 10-core: 6E + 4P — full device parity with T8112 & T604x */
    {
        .name            = "t8132-10c",
        .soc_name        = "Apple M4 (T8132, 10-core 6E+4P)",
        .oem             = OEM_APPLE('T', '8', '1', '3', '2', '1', '0', 'C', 0x8132u),
        .vaddr_bits      = 42u,
        .gicd_override   = 0ULL,
        .gicr_override   = 0ULL,
        .gicr_stride     = ASI_GICR_STRIDE_DEFAULT,
        .vgic_maint_gsiv = 25u,
        .gicd_first      = 1u,
        .msi_doorbell    = 0xFFFFF000ULL,
        .msi_flags       = ASI_GIC_MSI_FLAG_OVERRIDE,
        .msi_spi_base    = ASI_GIC_MSI_SPI_BASE,
        .msi_spi_count   = ASI_GIC_MSI_SPI_COUNT,
        .nclusters       = 2u,
        .clusters        = {
            { .cluster_id = 0, .efficiency = 0, .ncores = 6, .mpidr_base = 0x00000ULL,
              .l1i = CACHE_E_L1I, .l1d = CACHE_E_L1D, .l2 = CACHE_E_L2, .cppc = CPPC_T8132_E },
            { .cluster_id = 1, .efficiency = 1, .ncores = 4, .mpidr_base = 0x10100ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T8132_P },
        },
        .boot_cpu_index  = 0u,
        .gtdt            = GTDT_ARM_STANDARD,
        .fadt            = FADT_PSCI_SMC_MOBILE,
        .npcie           = 1u,
        .pcie            = {
            {
                .ecam_base   = 0x1CB0000000ULL,
                .ecam_size   = 0x10000000ULL, /* 256 MB, buses 0-8 */
                .segment     = 0u,
                .bus_min     = 0u,
                .bus_max     = 8u,
                .mmio32_bus  = 0x80000000ULL,
                .mmio32_host = 0xB80000000ULL,
                .mmio32_size = 0x40000000ULL,
                .mmio64_base = 0xBC0000000ULL,
                .mmio64_size = 0x20000000ULL,
            },
        },
        .has_uart        = 1u,
        .uart            = {
            .base           = 0x3AD200000ULL,
            .size           = 0x4000u,
            .irq            = ASI_GIC_PLAT_COM0_SPI, /* 713 (remapped from AIC3 1046) */
            .dbg2_subtype   = ASI_DBG2_SUBTYPE_APPLE_S5L,
            .access_size    = 3u,
            .bit_width      = 32u,
            .hid            = "APPL8900",
            .namespace_path = "\\_SB.COM0",
        },
        .nstubs          = 12u,
        .stubs           = {
            /* USB-C Port 1 DWC3 xHCI (live Mac16,13 usb-drd1@A280000; Port 0 0x402280000 reserved for tether) */
            { .name = "XHC1", .hid = "PNP0D10", .cid = NULL, .uid = 1,
              .mmio_base = 0x40A280000ULL, .mmio_size = 0x10000ULL,
              .irq = ASI_GIC_PLAT_XHCI1_SPI, .cca = 1u, .enabled = 1u },
            /* USB-C Port 2 DWC3 xHCI (0x410000000 port-2 window + 0x2280000; AWFL bit 1 / HV_WIN_FLAG_XHCI) */
            { .name = "XHC2", .hid = "PNP0D10", .cid = NULL, .uid = 2,
              .mmio_base = 0x412280000ULL, .mmio_size = 0x10000ULL,
              .irq = ASI_GIC_PLAT_XHCI2_SPI, .awfl_mask = ASI_ACPI_AWFL_XHC2,
              .cca = 1u, .enabled = 0u },
            /* DockChannel MTP Keyboard/Trackpad (live Mac16,13 dockchannel-mtp reg[1..3] + mtp asc; AIC3 1093 -> SPI 723; AWFL bit 3) */
            { .name = "AINP", .hid = "APPL0004", .cid = NULL, .uid = 0,
              .mmio_base  = 0x394B14000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x394B30000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x394B34000ULL, .mmio3_size = 0x4000ULL,
              .mmio4_base = 0x394600000ULL, .mmio4_size = 0x88000ULL,
              .irq = ASI_GIC_PLAT_AINP_SPI, .awfl_mask = ASI_ACPI_AWFL_INPUT,
              .cca = 1u, .enabled = 0u },
            /* ANS2 NVMe Split-BAR 4-range (live Mac16,13 ans reg[9]/reg[3]/reg[0] + sart-ans reg[0]; AIC3 1004/1018 -> SPI 712; AWFL bit 2) */
            { .name = "ANS0", .hid = "APPL8132", .cid = "APPL0003", .uid = 0,
              .mmio_base  = 0x4C5CC0000ULL, .mmio_size  = 0x10000ULL,
              .mmio2_base = 0x485CC0000ULL, .mmio2_size = 0x60010ULL,
              .mmio3_base = 0x481600000ULL, .mmio3_size = 0x88000ULL,
              .mmio4_base = 0x485C50000ULL, .mmio4_size = 0xC000ULL,
              .irq = ASI_GIC_PLAT_ANS0_SPI, .awfl_mask = ASI_ACPI_AWFL_ANS,
              .cca = 1u, .enabled = 0u },
            /* AGX G16G GPU: live Mac16,13 unified sgx@0 aperture (0x300000000 + 0x4000000, encloses sgx_aux +0xD00000 & gfx-asc), SPI 714 */
            { .name = "AGX0", .hid = "APG08132", .cid = "APPL0002", .uid = 0,
              .mmio_base  = 0x300000000ULL, .mmio_size  = 0x4000000ULL,
              .irq = ASI_GIC_PLAT_AGX0_SPI, .awfl_mask = ASI_ACPI_AWFL_AGX,
              .cca = 1u, .enabled = 0u },
            /* Audio: M4 T8132 uses iop-audio-controller (MMIO/IRQ supplied by EL2 ADT when AUDIO enabled) */
            { .name = "AUD0", .hid = "APA08132", .cid = "APPL0005", .uid = 0,
              .mmio_base = 0ULL, .mmio_size = 0ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_AUDIO, .cca = 1u, .enabled = 0u },
            /* Power PEP DVFS clusters: E + P (apple_dvfs_pep.c) */
            { .name = "PEP0", .hid = "APPL0006", .cid = NULL, .uid = 0,
              .mmio_base  = 0x210E00000ULL, .mmio_size  = 0x40000ULL,
              .mmio2_base = 0x211E00000ULL, .mmio2_size = 0x40000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            /* SMC Battery / Thermal / Fan (live Mac16,13 smc@8C600000; AIC3 563 remapped to SPI 725 avoiding MSI [512..703]) */
            { .name = "SMC0", .hid = "APPL0007", .cid = NULL, .uid = 0,
              .mmio_base = 0x38C600000ULL, .mmio_size = 0x88000ULL,
              .irq = ASI_GIC_PLAT_SMC0_SPI, .awfl_mask = ASI_ACPI_AWFL_POWER,
              .cca = 1u, .enabled = 0u },
            /* USB-C PD (UCM0): live Mac16,13 SPMI ACE3 nub-spmi-a0 + nub-spmi-a1 (AWFL Power) */
            { .name = "UCM0", .hid = "APPL0008", .cid = NULL, .uid = 0,
              .mmio_base  = 0x388908000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x388904000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x388900000ULL, .mmio3_size = 0x4000ULL,
              .mmio4_base = 0x388A08000ULL, .mmio4_size = 0x4000ULL,
              .mmio5_base = 0x388A04000ULL, .mmio5_size = 0x4000ULL,
              .mmio6_base = 0x388A00000ULL, .mmio6_size = 0x4000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            /* Apple ISP Camera (live Mac16,13 isp@8C000000 trimmed before dart-isp@8E8C0000 + PMGR + dart-isp; SPI 715) */
            { .name = "CAM0", .hid = "APC08132", .cid = "APPL000B", .uid = 0,
              .mmio_base  = 0x48C000000ULL, .mmio_size  = 0x28C0000ULL,
              .mmio2_base = 0x380700000ULL, .mmio2_size = 0x18000ULL,
              .mmio3_base = 0x48E8C0000ULL, .mmio3_size = 0xC000ULL,
              .irq = ASI_GIC_PLAT_CAM0_SPI, .awfl_mask = ASI_ACPI_AWFL_CAMERA,
              .cca = 1u, .enabled = 0u },
            /* USB-C Port 0 ATC-PHY + LPDPTX + DP Crossbar (live Mac16,13 atc-phy0 + atc0-dpxbar; Port 0 tether: NEVER gated on AWFL) */
            { .name = "ATC0", .hid = "APPL000C", .cid = NULL, .uid = 0,
              .mmio_base  = 0x402A90000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x402800000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x40304C000ULL, .mmio3_size = 0x4000ULL,
              .irq = 0u, .cca = 1u, .enabled = 0u },
            /* USB-C Port 1 ATC-PHY + LPDPTX + DP Crossbar (live Mac16,13 atc-phy1 + atc1-dpxbar) */
            { .name = "ATC1", .hid = "APPL000C", .cid = NULL, .uid = 1,
              .mmio_base  = 0x40AA90000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x40A800000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x40B04C000ULL, .mmio3_size = 0x4000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_EXT_DP, .cca = 1u, .enabled = 0u },
        },
        .tpm             = TPM_CRB_DEFAULT,
        .el2_sensor      = EL2_SENSOR_DEFAULT,
        /* Opt-in Hardware Media Engine (MED0: AVD0 + DART-AVD + AVE0 + DART-AVE + AJP0/1 + DARTs).
         * Live Mac16,13 verified (dart-avd@A1020000, ave@21100000, dart-ave@21080000, jpeg0/1@A5000000/A5060000). */
        .media           = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "MED0",
            .hid       = "APM08132",
            .cid       = "APPL000E",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_MEDIA,
            .nbars     = 12u,
            .bars      = {
                { 0x3A0000000ULL, 0x01020000ULL }, /* [0]  AVD0 low aperture [0x3A0000000..0x3A101FFFF] */
                { 0x3A1020000ULL, 0x00020000ULL }, /* [1]  DART-AVD0 (dart,t8110, dart-id 0x16) */
                { 0x3A1040000ULL, 0x003C4000ULL }, /* [2]  AVD0 high aperture (PIODMA/CM3/SRAM/MBOX/CTRL) */
                { 0x421100000ULL, 0x0045C000ULL }, /* [3]  AVE0 core registers (ave reg[0]) */
                { 0x421800000ULL, 0x00800000ULL }, /* [4]  AVE0 SRAM / FW window (ave reg[1]) */
                { 0x421050000ULL, 0x00004000ULL }, /* [5]  AVE0 ASC/AKF mailbox (ave reg[2]) */
                { 0x421080000ULL, 0x0000C000ULL }, /* [6]  DART-AVE0 (dart-ave reg[0], dart-id 0x15) */
                { 0x4210A0000ULL, 0x0000C000ULL }, /* [7]  DART-AVE0 CPUDART (dart-ave reg[1]) */
                { 0x3A5000000ULL, 0x00004000ULL }, /* [8]  AJP0 (jpeg0 reg[0]) */
                { 0x3A5020000ULL, 0x0000C000ULL }, /* [9]  DART-AJP0 (dart-jpeg0 reg[0]) */
                { 0x3A5060000ULL, 0x00004000ULL }, /* [10] AJP1 (jpeg1 reg[0]) */
                { 0x3A5080000ULL, 0x0000C000ULL }, /* [11] DART-AJP1 (dart-jpeg1 reg[0]) */
            },
            .nirqs     = 3u,
            .irqs      = {
                ASI_GIC_PLAT_AVD0_SPI, /* 719 */
                ASI_GIC_PLAT_AVE0_SPI, /* 720 */
                ASI_GIC_PLAT_AJP0_SPI, /* 721 */
            },
        },
        /* Opt-in Apple Neural Engine (ANE0: live Mac16,13 ane@0 + dart-ane@1800000, SPI 722).
         * PMGR perf 0x380724000 is disjoint from CAM0 PMGR 0x380700000+0x18000. */
        .ane             = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "ANE0",
            .hid       = "APN08132",
            .cid       = "APPL8900",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_ANE,
            .nbars     = 6u,
            .bars      = {
                { 0x500000000ULL, 0x01800000ULL }, /* [0] ane reg[0] trimmed before dart-ane */
                { 0x501800000ULL, 0x0000C000ULL }, /* [1] dart-ane reg[0] (DARTLLT) */
                { 0x501820000ULL, 0x0000C000ULL }, /* [2] dart-ane reg[1] (DARTBRD) */
                { 0x501840000ULL, 0x0000C000ULL }, /* [3] dart-ane reg[2] (DARTBWR) */
                { 0x501810000ULL, 0x00004000ULL }, /* [4] dart-ane reg[3] (DAPFLLT) */
                { 0x380724000ULL, 0x00004000ULL }, /* [5] ane reg[2] PMGR perf (disjoint from 0x380700000+0x18000) */
            },
            .nirqs     = 1u,
            .irqs      = {
                ASI_GIC_PLAT_ANE0_SPI, /* 722 */
            },
        },
    },

    /* 4. M2 (T8112) 8-core: 4E + 4P, 36-bit PA vGIC window */
    {
        .name            = "t8112-8c",
        .soc_name        = "Apple M2 (T8112, 8-core 4E+4P)",
        .oem             = OEM_APPLE('T', '8', '1', '1', '2', '8', 'C', ' ', 0x8112u),
        .vaddr_bits      = 36u,
        .gicd_override   = 0ULL,
        .gicr_override   = 0ULL,
        .gicr_stride     = ASI_GICR_STRIDE_DEFAULT,
        .vgic_maint_gsiv = 25u,
        .gicd_first      = 1u,
        .msi_doorbell    = 0xFFFFF000ULL,
        .msi_flags       = ASI_GIC_MSI_FLAG_OVERRIDE,
        .msi_spi_base    = ASI_GIC_MSI_SPI_BASE,
        .msi_spi_count   = ASI_GIC_MSI_SPI_COUNT,
        .nclusters       = 2u,
        .clusters        = {
            { .cluster_id = 0, .efficiency = 0, .ncores = 4, .mpidr_base = 0x00000ULL,
              .l1i = CACHE_E_L1I, .l1d = CACHE_E_L1D, .l2 = CACHE_E_L2, .cppc = CPPC_T8112_E },
            { .cluster_id = 1, .efficiency = 1, .ncores = 4, .mpidr_base = 0x10100ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T8112_P },
        },
        .boot_cpu_index  = 0u,
        .gtdt            = GTDT_ARM_STANDARD,
        .fadt            = FADT_PSCI_SMC_MOBILE,
        .npcie           = 1u,
        .pcie            = {
            {
                .ecam_base   = 0x690000000ULL,
                .ecam_size   = 0x10000000ULL,
                .segment     = 0u,
                .bus_min     = 0u,
                .bus_max     = 8u,
                .mmio32_bus  = 0xC0000000ULL,
                .mmio32_host = 0x6C0000000ULL, /* _TRA = 0x600000000 */
                .mmio32_size = 0x40000000ULL,
                .mmio64_base = 0x6A0000000ULL,
                .mmio64_size = 0x20000000ULL,
            },
        },
        .has_uart        = 1u,
        .uart            = {
            .base           = 0x235200000ULL,
            .size           = 0x4000u,
            .irq            = 739u,
            .dbg2_subtype   = ASI_DBG2_SUBTYPE_APPLE_S5L,
            .access_size    = 3u,
            .bit_width      = 32u,
            .hid            = "APPL8900",
            .namespace_path = "\\_SB.COM0",
        },
        .nstubs          = 12u,
        .stubs           = {
            /* USB-C Port 0 DWC3 xHCI (standalone cable-free ONLY; tethered boots stay _STA=0x00; AIC2 1031..1034 -> SPI 740..743) */
            { .name = "XHC0", .hid = "PNP0D10", .cid = NULL, .uid = 0,
              .mmio_base = 0x382280000ULL, .mmio_size = 0x10000ULL,
              .irq = ASI_GIC_PLAT_XHCI0_SPI, .awfl_mask = ASI_ACPI_AWFL_XHC0,
              .cca = 1u, .enabled = 0u },
            /* USB-C Port 1 DWC3 xHCI (AIC2 1112..1115 -> SPI 704..707) */
            { .name = "XHC1", .hid = "PNP0D10", .cid = NULL, .uid = 1,
              .mmio_base = 0x502280000ULL, .mmio_size = 0x10000ULL,
              .irq = ASI_GIC_PLAT_XHCI1_SPI, .cca = 1u, .enabled = 1u },
            /* DockChannel MTP Keyboard/Trackpad (APPL0004: irq=0x24EB14000, cfg=0x24EB30000, data=0x24EB34000) */
            { .name = "AINP", .hid = "APPL0004", .cid = NULL, .uid = 0,
              .mmio_base  = 0x24EB14000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x24EB30000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x24EB34000ULL, .mmio3_size = 0x4000ULL,
              .irq = 850u, .cca = 1u, .enabled = 1u },
            /* ANS2 NVMe Unified-BAR 2-range: [0]=NVMe+NVMMU, [1]=Mailbox (matches appleans_storport.c) */
            { .name = "ANS0", .hid = "APPL8112", .cid = "APPL0003", .uid = 0,
              .mmio_base  = 0x27BCC0000ULL, .mmio_size  = 0x60000ULL,
              .mmio2_base = 0x277408000ULL, .mmio2_size = 0x4000ULL,
              .irq = 724u, .cca = 1u, .enabled = 1u },
            /* AGX G14G GPU: [0]=sgx (trimmed to 0x2400000 so gfx-asc BAR1 is non-overlapping; encloses sgx_aux +0xD00000),
             * [1]=gfx-asc (0x206400000, size 0x40000); AIC2 697 -> SPI 714 */
            { .name = "AGX0", .hid = "APG08112", .cid = "APPL0002", .uid = 0,
              .mmio_base  = 0x204000000ULL, .mmio_size  = 0x2400000ULL,
              .mmio2_base = 0x206400000ULL, .mmio2_size = 0x40000ULL,
              .irq = ASI_GIC_PLAT_AGX0_SPI, .awfl_mask = ASI_ACPI_AWFL_AGX,
              .cca = 1u, .enabled = 0u },
            /* Audio: [0]=admac-sio, [1]=mca-switch, [2]=i2c1 (L-Spk), [3]=i2c3 (R-Spk + CS42L84),
             *        [4]=admac-aop-audio (DMIC), [5]=mca-switch-dma; IRQs: 760 (sio), 359 (aop) */
            { .name = "AUD0", .hid = "APA08112", .cid = "APPL0005", .uid = 0,
              .mmio_base  = 0x238200000ULL, .mmio_size  = 0x34000ULL,
              .mmio2_base = 0x238400000ULL, .mmio2_size = 0x18000ULL,
              .mmio3_base = 0x235014000ULL, .mmio3_size = 0x4000ULL,
              .mmio4_base = 0x23501C000ULL, .mmio4_size = 0x4000ULL,
              .mmio5_base = 0x24A980000ULL, .mmio5_size = 0x34000ULL,
              .mmio6_base = 0x238300000ULL, .mmio6_size = 0x30000ULL,
              .irq = 760u, .irq2 = 359u, .awfl_mask = ASI_ACPI_AWFL_AUDIO,
              .cca = 1u, .enabled = 0u },
            /* Power PEP DVFS clusters: E + P (0x80000 exposes M2 +0x440F8 and +0x78000 P-state tables) */
            { .name = "PEP0", .hid = "APPL0006", .cid = NULL, .uid = 0,
              .mmio_base  = 0x210E00000ULL, .mmio_size  = 0x80000ULL,
              .mmio2_base = 0x211E00000ULL, .mmio2_size = 0x80000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            /* SMC Battery / Thermal / Fan (live T8112 ADT irqs=[500,499,502,501]: irqs[3] = SPI 501 I2A recv-not-empty!) */
            { .name = "SMC0", .hid = "APPL0007", .cid = NULL, .uid = 0,
              .mmio_base = 0x23E400000ULL, .mmio_size = 0x6C000ULL,
              .irq = 501u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            /* USB-C PD (CD3217 on i2c0) */
            { .name = "UCM0", .hid = "APPL0008", .cid = NULL, .uid = 0,
              .mmio_base = 0x235010000ULL, .mmio_size = 0x4000ULL,
              .irq = 761u, .awfl_mask = ASI_ACPI_AWFL_POWER, .cca = 1u, .enabled = 0u },
            /* Apple ISP Camera (live ADT hardware/t8112_mac14_2.json + apple_isp_cisp.h):
             *   BAR0: isp coprocessor (trimmed to 0x24A8000 [0x22A000000..0x22C4A7FFF], non-overlapping)
             *   BAR1: pmgr (0x23B700000+0x18000)
             *   BAR2: isp ADT reg[2] aux/gpio (0x23C260000+0x4000)
             *   BAR3: CISP mbox/gpio/mbox2 (0x22C4C4000+0x4000, ISP_CISP_MBOX_PHYS_T8112)
             *   BAR4..6: 3x DART-ISP T8110 (0x22C4A8000, 0x22C4B4000, 0x22C4BC000, 16 KiB each)
             * Cleanly gated behind AWFL camera bit (0x00080000): invisible when camera is off or AGX_WDDM owns PMGR. */
            { .name = "CAM0", .hid = "APC08112", .cid = "APPL000B", .uid = 0,
              .mmio_base  = 0x22A000000ULL, .mmio_size  = 0x24A8000ULL,
              .mmio2_base = 0x23B700000ULL, .mmio2_size = 0x18000ULL,
              .mmio3_base = 0x23C260000ULL, .mmio3_size = 0x4000ULL,
              .mmio4_base = 0x22C4C4000ULL, .mmio4_size = 0x4000ULL,
              .mmio5_base = 0x22C4A8000ULL, .mmio5_size = 0x4000ULL,
              .mmio6_base = 0x22C4B4000ULL, .mmio6_size = 0x4000ULL,
              .mmio7_base = 0x22C4BC000ULL, .mmio7_size = 0x4000ULL,
              .irq = 269u, .awfl_mask = ASI_ACPI_AWFL_CAMERA, .cca = 1u, .enabled = 0u },
            /* USB-C Port 0 ATC-PHY + LPDPTX + DP Crossbar (Port 0 tether: NEVER gated on AWFL) */
            { .name = "ATC0", .hid = "APPL000C", .cid = NULL, .uid = 0,
              .mmio_base  = 0x382A90000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x382800000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x38304C000ULL, .mmio3_size = 0x4000ULL,
              .irq = 0u, .cca = 1u, .enabled = 0u },
            /* USB-C Port 1 ATC-PHY + LPDPTX + DP Crossbar + atc-phy1 core (hardware/t8112_mac14_2.json) */
            { .name = "ATC1", .hid = "APPL000C", .cid = NULL, .uid = 1,
              .mmio_base  = 0x502A90000ULL, .mmio_size  = 0x4000ULL,
              .mmio2_base = 0x502800000ULL, .mmio2_size = 0x4000ULL,
              .mmio3_base = 0x50304C000ULL, .mmio3_size = 0x4000ULL,
              .mmio4_base = 0x503000000ULL, .mmio4_size = 0x40000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_EXT_DP, .cca = 1u, .enabled = 0u },
        },
        .tpm             = TPM_CRB_DEFAULT,
        .el2_sensor      = EL2_SENSOR_DEFAULT,
        /* Opt-in Hardware Media Engine (MED0: AVD0 + DART-AVD + AVE0 + DART-AVE + AJP0/1).
         * Live ADT verified against hardware/t8112_mac14_2.json & apple_media_soc.c.
         * AVD0 is split cleanly around DART-AVD (0x269010000+0x4000) so zero MMIO overlap occurs.
         * SPIs 719 (AVD0), 720 (AVE0), 721 (AJP0/1) avoid MSI [512..703] and reserved GFX-ASC SPI 718.
         * Gated behind opt-in AWFL bit 22 (ASI_ACPI_AWFL_MEDIA, default 0 -> _STA = 0x00). */
        .media           = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "MED0",
            .hid       = "APM08112",
            .cid       = "APPL000E",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_MEDIA,
            .nbars     = 12u,
            .bars      = {
                { 0x268000000ULL, 0x01010000ULL }, /* [0]  AVD0 low aperture [0x268000000..0x26900FFFF] */
                { 0x269010000ULL, 0x00004000ULL }, /* [1]  DART-AVD (dart,t8110, dart-id 20) */
                { 0x269014000ULL, 0x003F0000ULL }, /* [2]  AVD0 high aperture (PIODMA/CM3 code/SRAM/MBOX/CTRL) */
                { 0x267100000ULL, 0x0045C000ULL }, /* [3]  AVE0 core registers (ave2 reg[0]) */
                { 0x267800000ULL, 0x00800000ULL }, /* [4]  AVE0 SRAM / FW window (ave2 reg[1]) */
                { 0x267050000ULL, 0x00008000ULL }, /* [5]  AVE0 ASC/AKF mailbox (ave2 reg[2]) */
                { 0x267030000ULL, 0x00004000ULL }, /* [6]  DART-AVE (dart-ave reg[0], dart-id 19) */
                { 0x267040000ULL, 0x00004000ULL }, /* [7]  DART-AVE CPUDART (dart-ave reg[1]) */
                { 0x265000000ULL, 0x00004000ULL }, /* [8]  AJP0 (jpeg0 reg[0]) */
                { 0x265004000ULL, 0x00004000ULL }, /* [9]  DART-AJP0 (dart-jpeg0 reg[0], dart-id 17) */
                { 0x265008000ULL, 0x00004000ULL }, /* [10] AJP1 (jpeg1 reg[0]) */
                { 0x26500C000ULL, 0x00004000ULL }, /* [11] DART-AJP1 (dart-jpeg1 reg[0], dart-id 18) */
            },
            .nirqs     = 3u,
            .irqs      = {
                ASI_GIC_PLAT_AVD0_SPI, /* 719 */
                ASI_GIC_PLAT_AVE0_SPI, /* 720 */
                ASI_GIC_PLAT_AJP0_SPI, /* 721 */
            },
        },
        /* Opt-in Apple Neural Engine (ANE0: /arm-io/ane + /arm-io/dart-ane from hardware/t8112_mac14_2.json).
         * ANE reg[0] trimmed to 0x1800000 [0x26A000000..0x26B7FFFFF] so dart-ane reg[0..3] are non-overlapping.
         * SPI 722 remaps MSI-colliding AIC2 IRQ 520 outside [512..703].
         * Gated behind opt-in AWFL bit 23 (ASI_ACPI_AWFL_ANE, default 0 -> _STA = 0x00). */
        .ane             = {
            .present   = 1u,
            .enabled   = 0u,
            .cca       = 1u,
            .name      = "ANE0",
            .hid       = "APN08112",
            .cid       = "APPL8900",
            .uid       = 0u,
            .awfl_mask = ASI_ACPI_AWFL_ANE,
            .nbars     = 6u,
            .bars      = {
                { 0x26A000000ULL, 0x01800000ULL }, /* [0] /arm-io/ane reg[0] trimmed before dart-ane */
                { 0x26B800000ULL, 0x00004000ULL }, /* [1] /arm-io/dart-ane reg[0] */
                { 0x26B810000ULL, 0x00004000ULL }, /* [2] /arm-io/dart-ane reg[1] */
                { 0x26B820000ULL, 0x00004000ULL }, /* [3] /arm-io/dart-ane reg[2] */
                { 0x26B804000ULL, 0x00004000ULL }, /* [4] /arm-io/dart-ane reg[3] */
                { 0x23B724000ULL, 0x00004000ULL }, /* [5] /arm-io/ane reg[2] (aux, disjoint from PMGR 0x23B700000) */
            },
            .nirqs     = 1u,
            .irqs      = {
                ASI_GIC_PLAT_ANE0_SPI, /* 722 (remapped from AIC2 520) */
            },
        },
    },

    /* 7. M2 Max (T6021) 12-core: 4E + 4P + 4P (4E+8P across 3 clusters), 42-bit PA */
    {
        .name            = "t6021-12c",
        .soc_name        = "Apple M2 Max (T6021, 12-core 4E+4P+4P)",
        .oem             = OEM_APPLE('T', '6', '0', '2', '1', '1', '2', 'C', 0x6021u),
        .vaddr_bits      = 42u,
        .gicd_override   = 0ULL,
        .gicr_override   = 0ULL,
        .gicr_stride     = ASI_GICR_STRIDE_DEFAULT,
        .vgic_maint_gsiv = 25u,
        .gicd_first      = 1u,
        .msi_doorbell    = 0xFFFFF000ULL,
        .msi_flags       = ASI_GIC_MSI_FLAG_OVERRIDE,
        .msi_spi_base    = ASI_GIC_MSI_SPI_BASE,
        .msi_spi_count   = ASI_GIC_MSI_SPI_COUNT,
        .nclusters       = 3u,
        .clusters        = {
            { .cluster_id = 0, .efficiency = 0, .ncores = 4, .mpidr_base = 0x00000ULL,
              .l1i = CACHE_E_L1I, .l1d = CACHE_E_L1D, .l2 = CACHE_E_L2, .cppc = CPPC_T6021_E },
            { .cluster_id = 1, .efficiency = 1, .ncores = 4, .mpidr_base = 0x10100ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6021_P },
            { .cluster_id = 2, .efficiency = 1, .ncores = 4, .mpidr_base = 0x10200ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6021_P },
        },
        .boot_cpu_index  = 0u,
        .gtdt            = GTDT_ARM_STANDARD,
        .fadt            = FADT_PSCI_SMC_MOBILE,
        .npcie           = 1u,
        .pcie            = {
            {
                .ecam_base   = 0x580000000ULL,
                .ecam_size   = 0x10000000ULL,
                .segment     = 0u,
                .bus_min     = 0u,
                .bus_max     = 4u,
                .mmio32_bus  = 0xC0000000ULL,
                .mmio32_host = 0x5C0000000ULL, /* _TRA = 0x500000000 */
                .mmio32_size = 0x40000000ULL,
                .mmio64_base = 0x600000000ULL,
                .mmio64_size = 0x20000000ULL,
            },
        },
        .has_uart        = 1u,
        .uart            = {
            .base           = 0x39B200000ULL,
            .size           = 0x1000u,
            .irq            = ASI_GIC_PLAT_COM0_SPI, /* 713 (remapped from AIC2 1262) */
            .dbg2_subtype   = ASI_DBG2_SUBTYPE_APPLE_S5L,
            .access_size    = 3u,
            .bit_width      = 32u,
            .hid            = "APPL8900",
            .namespace_path = "\\_SB.COM0",
        },
        .nstubs          = 3u,
        .stubs           = {
            { .name = "AINP", .hid = "APPL0001", .uid = 0,
              .mmio_base = 0x39B10C000ULL, .mmio_size = 0x4000ULL,
              .irq = ASI_GIC_PLAT_AINP_SPI, .cca = 1u, .enabled = 1u },
            { .name = "AGX0", .hid = "APPL0002", .uid = 0,
              .mmio_base = 0x204000000ULL, .mmio_size = 0x40000ULL,
              .irq = 0u, .cca = 1u, .enabled = 0u },
            { .name = "ANS0", .hid = "APPL0003", .uid = 0,
              .mmio_base = 0x38BCC0000ULL, .mmio_size = 0x40000ULL,
              .mmio2_base = 0x387400000ULL, .mmio2_size = 0x10000ULL,
              .irq = ASI_GIC_PLAT_ANS0_SPI, .cca = 1u, .enabled = 1u },
        },
        .tpm             = TPM_CRB_DEFAULT,
    },

    /* 6. M1 (T8103, J293) 8-core: 4E + 4P, 36-bit PA, MSI 928+32, PSCI HVC */
    {
        .name            = "t8103-8c",
        .soc_name        = "Apple M1 (T8103, 8-core 4E+4P)",
        .oem             = OEM_APPLE('T', '8', '1', '0', '3', '8', 'C', ' ', 0x8103u),
        .vaddr_bits      = 36u,
        .gicd_override   = 0ULL,
        .gicr_override   = 0ULL,
        .gicr_stride     = ASI_GICR_STRIDE_DEFAULT,
        .vgic_maint_gsiv = 25u,
        .gicd_first      = 1u,
        .msi_doorbell    = 0xFFFFF000ULL,
        .msi_flags       = ASI_GIC_MSI_FLAG_OVERRIDE,
        .msi_spi_base    = 928u,
        .msi_spi_count   = 32u,
        .nclusters       = 2u,
        .clusters        = {
            { .cluster_id = 0, .efficiency = 0, .ncores = 4, .mpidr_base = 0x00000ULL,
              .l1i = CACHE_E_L1I, .l1d = CACHE_E_L1D, .l2 = CACHE_E_L2, .cppc = CPPC_T8103_E },
            { .cluster_id = 1, .efficiency = 1, .ncores = 4, .mpidr_base = 0x10100ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_M1, .cppc = CPPC_T8103_P },
        },
        .boot_cpu_index  = 0u,
        .gtdt            = GTDT_ARM_STANDARD,
        .fadt            = FADT_PSCI_HVC_MOBILE,
        .npcie           = 1u,
        .pcie            = {
            {
                .ecam_base   = 0x690000000ULL,
                .ecam_size   = 0x10000000ULL,
                .segment     = 0u,
                .bus_min     = 0u,
                .bus_max     = 3u,
                .mmio32_bus  = 0xC0000000ULL,
                .mmio32_host = 0x6C0000000ULL,
                .mmio32_size = 0x40000000ULL,
                .mmio64_base = 0x700000000ULL,
                .mmio64_size = 0x20000000ULL,
            },
        },
        .has_uart        = 1u,
        .uart            = {
            .base           = 0x235200000ULL,
            .size           = 0x1000u,
            .irq            = 605u,
            .dbg2_subtype   = ASI_DBG2_SUBTYPE_APPLE_S5L,
            .access_size    = 3u,
            .bit_width      = 32u,
            .hid            = "APPL8900",
            .namespace_path = "\\_SB.COM0",
        },
        .nstubs          = 3u,
        .stubs           = {
            { .name = "AINP", .hid = "APPL0001", .uid = 0,
              .mmio_base = 0x23510C000ULL, .mmio_size = 0x4000ULL,
              .irq = 616u, .cca = 1u, .enabled = 1u },
            { .name = "AGX0", .hid = "APPL0002", .uid = 0,
              .mmio_base = 0x204000000ULL, .mmio_size = 0x40000ULL,
              .irq = 0u, .awfl_mask = ASI_ACPI_AWFL_AGX, .cca = 1u, .enabled = 0u },
            { .name = "ANS0", .hid = "APPL0003", .uid = 0,
              .mmio_base = 0x27BCC0000ULL, .mmio_size = 0x40000ULL,
              .mmio2_base = 0x277400000ULL, .mmio2_size = 0x10000ULL,
              .irq = 590u, .cca = 1u, .enabled = 1u },
        },
        .tpm             = TPM_CRB_DEFAULT,
        .el2_sensor      = EL2_SENSOR_DEFAULT,
    },

    /* 7. QEMU ARM64 virt bench profile emulating M4 Max 16c (4E + 6P + 6P) */
    {
        .name            = "qemu-m4max",
        .soc_name        = "QEMU virt bench (M4 Max 16c 4E+6P+6P topology)",
        .oem             = OEM_APPLE('Q', 'E', 'M', 'U', 'M', '4', 'M', 'X', 0x6041u),
        .vaddr_bits      = 42u,
        .gicd_override   = 0x08000000ULL,
        .gicr_override   = 0x080A0000ULL,
        .gicr_stride     = ASI_GICR_STRIDE_DEFAULT,
        .vgic_maint_gsiv = 25u,
        .gicd_first      = 1u,
        .msi_doorbell    = 0x08020000ULL, /* QEMU virt GICv2m frame */
        .msi_flags       = ASI_GIC_MSI_FLAG_OVERRIDE,
        .msi_spi_base    = 512u,
        .msi_spi_count   = 256u,
        .nclusters       = 3u,
        .clusters        = {
            { .cluster_id = 0, .efficiency = 0, .ncores = 4, .mpidr_base = 0x00000ULL,
              .l1i = CACHE_E_L1I, .l1d = CACHE_E_L1D, .l2 = CACHE_E_L2, .cppc = CPPC_T6041_E },
            { .cluster_id = 1, .efficiency = 1, .ncores = 6, .mpidr_base = 0x10100ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6041_P },
            { .cluster_id = 2, .efficiency = 1, .ncores = 6, .mpidr_base = 0x10200ULL,
              .l1i = CACHE_P_L1I, .l1d = CACHE_P_L1D, .l2 = CACHE_P_L2_16, .cppc = CPPC_T6041_P },
        },
        .boot_cpu_index  = 0u,
        .gtdt            = GTDT_ARM_STANDARD,
        .fadt            = FADT_PSCI_HVC,
        .npcie           = 1u,
        .pcie            = {
            {
                .ecam_base   = 0x4010000000ULL,
                .ecam_size   = 0x10000000ULL,
                .segment     = 0u,
                .bus_min     = 0u,
                .bus_max     = 255u,
                .mmio32_bus  = 0x10000000ULL,
                .mmio32_host = 0x10000000ULL, /* identity mapped */
                .mmio32_size = 0x2EFF0000ULL,
                .mmio64_base = 0x8000000000ULL,
                .mmio64_size = 0x8000000000ULL,
            },
        },
        .has_uart        = 1u,
        .uart            = {
            .base           = 0x09000000ULL,
            .size           = 0x1000u,
            .irq            = 33u,
            .dbg2_subtype   = ASI_DBG2_SUBTYPE_PL011,
            .access_size    = 3u,
            .bit_width      = 32u,
            .hid            = "ARMH0011",
            .namespace_path = "\\_SB.COM0",
        },
        .nstubs          = 3u,
        .stubs           = {
            { .name = "AINP", .hid = "APPL0001", .uid = 0,
              .mmio_base = 0ULL, .mmio_size = 0ULL, .irq = 0u, .cca = 1u, .enabled = 0u },
            { .name = "AGX0", .hid = "APPL0002", .uid = 0,
              .mmio_base = 0ULL, .mmio_size = 0ULL, .irq = 0u, .cca = 1u, .enabled = 0u },
            { .name = "ANS0", .hid = "APPL0003", .uid = 0,
              .mmio_base = 0ULL, .mmio_size = 0ULL, .irq = 0u, .cca = 1u, .enabled = 0u },
        },
        .tpm             = TPM_CRB_DEFAULT,
    },
};

size_t asi_profile_count(void)
{
    return sizeof(profiles) / sizeof(profiles[0]);
}

const asi_soc_topology *asi_profile_at(size_t index)
{
    if (index >= asi_profile_count())
        return NULL;
    return &profiles[index];
}

const asi_soc_topology *asi_profile_find(const char *name)
{
    if (!name)
        return NULL;
    for (size_t i = 0; i < asi_profile_count(); i++) {
        if (asi_strcmp(profiles[i].name, name) == 0)
            return &profiles[i];
    }
    return NULL;
}

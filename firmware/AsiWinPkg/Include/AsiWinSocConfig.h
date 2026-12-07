/** @file
  Multi-SoC hardware configuration for AsiWinPkg (QEMU virt EL2, M4 Max T6041,
  M4 Pro T6040, M2 T8112, M4 T8132).

  Memory attribute note for Apple Silicon PCIe MMIO:
    Apple Silicon PCIe root complexes require Device-nGnRE (non-Gathering,
    non-Reordering, Early Write Acknowledgement) mappings for PCIe ECAM/BAR
    apertures. Mapping PCIe MMIO as Device-nGnRnE (UEFI EFI_MEMORY_UC without
    posted-write attribute) causes synchronous external aborts or fabric hangs
    on Apple Silicon bridges. Core SoC MMIO (AIC, PMGR, SART, ASC, DWC3) uses
    strict Device-nGnRnE.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef ASI_WIN_SOC_CONFIG_H_
#define ASI_WIN_SOC_CONFIG_H_

#include <Base.h>

#define ASI_SOC_QEMU_VIRT  0U
#define ASI_SOC_T6041      1U  // Apple M4 Max (12P + 4E = 16 cores)
#define ASI_SOC_T8112      2U  // Apple M2     (4P  + 4E = 8 cores)
#define ASI_SOC_T8132      3U  // Apple M4     (4P  + 6E = 10 cores)
#define ASI_SOC_T6040      4U  // Apple M4 Pro (10P + 4E = 14 cores; binned 8P + 4E = 12 cores)

//
// Virtual GICv3 default guest-physical windows used by Apple Silicon EL2 hypervisors
// (overridden at runtime whenever FDT arm,gic-v3 reg property is present).
//
#define ASI_VGIC_DEFAULT_DIST_BASE    0x5000000000ULL
#define ASI_VGIC_DEFAULT_DIST_SIZE    SIZE_64KB
#define ASI_VGIC_DEFAULT_REDIST_BASE  0x5100000000ULL
#define ASI_VGIC_DEFAULT_REDIST_SIZE  SIZE_2MB

//
// Architected EL1 Virtual Timer PPI (GTDT & FDT arm,armv8-timer).
//
#define ASI_VIRT_TIMER_PPI  27U

//
// Maximum CPU/redistributor frames supported dynamically by AsiWinPkg.
//
#define ASI_MAX_CORES  64U

//
// Apple Silicon PCIe MMIO memory attribute reminder:
//   MAIR index for Device-nGnRE (0x04) vs Device-nGnRnE (0x00).
//   In EDK2 ArmMmuLib, EFI_MEMORY_UC maps to Device-nGnRnE while
//   ARM_MEMORY_REGION_ATTRIBUTE_DEVICE maps to Device-nGnRE on AArch64.
//
#define ASI_MAIR_ATTR_DEVICE_NGNRNE  0x00ULL
#define ASI_MAIR_ATTR_DEVICE_NGNRE   0x04ULL

//
// T6041 (M4 Max), T6040 (M4 Pro), T8132 (M4) & T8112 (M2) ANS2 / SART FDT compatible strings.
//
#define ASI_COMPAT_ANS2_GENERIC  "apple,nvme-ans2"
#define ASI_COMPAT_ANS2_T8112    "apple,t8112-ans2"
#define ASI_COMPAT_ANS2_T8132    "apple,t8132-ans2"
#define ASI_COMPAT_ANS2_T6040    "apple,t6040-ans2"
#define ASI_COMPAT_ANS2_T6041    "apple,t6041-ans2"
#define ASI_COMPAT_SART_V2       "apple,t8103-sart"
#define ASI_COMPAT_SART_V3       "apple,t6000-sart"
#define ASI_COMPAT_SART_V4       "apple,t6041-sart"

#endif // ASI_WIN_SOC_CONFIG_H_

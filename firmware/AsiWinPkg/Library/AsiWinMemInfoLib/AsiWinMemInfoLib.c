/** @file
  ArmVirtMemInfoLib implementation for AsiWinPkg.

  Maps System RAM (discovered by PrePi from FDT), the Firmware Volume, and
  optionally the bench PL011 UART page. All other MMIO ranges (GICv3, ANS2,
  PCIe) are mapped dynamically during DXE.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Pi/PiMultiPhase.h>
#include <Library/ArmLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <AsiWinSocConfig.h>

#define MAX_VIRTUAL_MEMORY_MAP_DESCRIPTORS  5
#define QEMU_VIRT_PERIPH_BASE               0x08000000ULL
#define QEMU_VIRT_PERIPH_SIZE               SIZE_128MB

RETURN_STATUS
EFIAPI
AsiWinMemInfoLibConstructor (
  VOID
  )
{
  UINT64  Size;
  VOID    *Hob;

  Size = PcdGet64 (PcdSystemMemorySize);
  Hob  = BuildGuidDataHob (&gArmVirtSystemMemorySizeGuid, &Size, sizeof Size);
  ASSERT (Hob != NULL);

  return RETURN_SUCCESS;
}

VOID
EFIAPI
ArmVirtGetMemoryMap (
  OUT ARM_MEMORY_REGION_DESCRIPTOR  **VirtualMemoryMap
  )
{
  ARM_MEMORY_REGION_DESCRIPTOR  *VirtualMemoryTable;
  VOID                          *MemorySizeHob;
  UINTN                         Index;

  ASSERT (VirtualMemoryMap != NULL);

  MemorySizeHob = GetFirstGuidHob (&gArmVirtSystemMemorySizeGuid);
  ASSERT (MemorySizeHob != NULL);
  if (MemorySizeHob == NULL) {
    return;
  }

  VirtualMemoryTable = AllocatePool (
                         sizeof (ARM_MEMORY_REGION_DESCRIPTOR) *
                         MAX_VIRTUAL_MEMORY_MAP_DESCRIPTORS
                         );
  if (VirtualMemoryTable == NULL) {
    DEBUG ((DEBUG_ERROR, "%a: Failed AllocatePool()\n", __func__));
    return;
  }

  //
  // System RAM from FDT /memory.
  //
  VirtualMemoryTable[0].PhysicalBase = PcdGet64 (PcdSystemMemoryBase);
  VirtualMemoryTable[0].VirtualBase  = VirtualMemoryTable[0].PhysicalBase;
  VirtualMemoryTable[0].Length       = *(UINT64 *)GET_GUID_HOB_DATA (MemorySizeHob);
  VirtualMemoryTable[0].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK;

  DEBUG ((
    DEBUG_INFO,
    "%a: System RAM: Base=0x%lX Size=0x%lX\n",
    __func__,
    VirtualMemoryTable[0].PhysicalBase,
    VirtualMemoryTable[0].Length
    ));

  //
  // Firmware Volume (executable read-only normal memory).
  //
  VirtualMemoryTable[1].PhysicalBase = PcdGet64 (PcdFvBaseAddress);
  VirtualMemoryTable[1].VirtualBase  = VirtualMemoryTable[1].PhysicalBase;
  VirtualMemoryTable[1].Length       = FixedPcdGet32 (PcdFvSize);
  VirtualMemoryTable[1].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK_RO;

  Index = 2;

  //
  // On QEMU virt, map the standard 128 MB peripheral aperture (GIC, PL011, fw_cfg,
  // RTC, virtio-mmio) as Device-nGnRE; on bare-metal Apple Silicon, only map the
  // optional bench UART page if enabled.
  //
  if (FixedPcdGet32 (PcdAsiWinSocTarget) == ASI_SOC_QEMU_VIRT) {
    VirtualMemoryTable[Index].PhysicalBase = QEMU_VIRT_PERIPH_BASE;
    VirtualMemoryTable[Index].VirtualBase  = QEMU_VIRT_PERIPH_BASE;
    VirtualMemoryTable[Index].Length       = QEMU_VIRT_PERIPH_SIZE;
    VirtualMemoryTable[Index].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
    Index++;
  } else if (FixedPcdGet64 (PcdAsiWinBenchUartBase) != 0) {
    VirtualMemoryTable[Index].PhysicalBase = FixedPcdGet64 (PcdAsiWinBenchUartBase);
    VirtualMemoryTable[Index].VirtualBase  = VirtualMemoryTable[Index].PhysicalBase;
    VirtualMemoryTable[Index].Length       = SIZE_4KB;
    VirtualMemoryTable[Index].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
    Index++;
  }

  ZeroMem (&VirtualMemoryTable[Index], sizeof (ARM_MEMORY_REGION_DESCRIPTOR));
  *VirtualMemoryMap = VirtualMemoryTable;
}

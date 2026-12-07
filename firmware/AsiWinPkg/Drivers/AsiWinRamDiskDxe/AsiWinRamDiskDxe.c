/** @file
  AsiWinRamDiskDxe: Discovers a RAM-backed Windows disk image described in FDT
  (/reserved-memory node compatible with "asi,ramdisk" or "watari,ramdisk"),
  reserves it as EfiReservedMemoryType so RamDiskDxe publishes NFIT/NVDIMM ACPI
  metadata, and registers it via EFI_RAM_DISK_PROTOCOL for PartitionDxe/FatDxe.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Protocol/Cpu.h>
#include <Protocol/DevicePath.h>
#include <Protocol/FdtClient.h>
#include <Protocol/RamDisk.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>

#define ASI_RAMDISK_TRAILER_SIZE  0x1000U

STATIC
UINT64
ReadBe64Cells (
  IN CONST UINT32  *Cells
  )
{
  return LShiftU64 (SwapBytes32 (Cells[0]), 32) | SwapBytes32 (Cells[1]);
}

EFI_STATUS
EFIAPI
AsiWinRamDiskEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                       Status;
  FDT_CLIENT_PROTOCOL              *FdtClient;
  EFI_CPU_ARCH_PROTOCOL            *Cpu;
  EFI_RAM_DISK_PROTOCOL            *RamDisk;
  EFI_DEVICE_PATH_PROTOCOL         *DevicePath;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Gcd;
  INT32                            Node;
  CONST VOID                       *Prop;
  UINT32                           PropSize;
  UINT64                           Base;
  UINT64                           Size;
  UINT64                           Attributes;
  EFI_PHYSICAL_ADDRESS             Addr;
  CONST UINT8                      *Trailer;
  UINT64                           ImageBytes;
  UINT32                           Crc;
  UINT32                           CrcWant;
  EFI_MEMORY_TYPE                  Type;
  BOOLEAN                          Added;

  Status = gBS->LocateProtocol (&gFdtClientProtocolGuid, NULL, (VOID **)&FdtClient);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  Status = FdtClient->FindCompatibleNode (FdtClient, "asi,ramdisk", &Node);
  if (EFI_ERROR (Status)) {
    Status = FdtClient->FindCompatibleNode (FdtClient, "watari,ramdisk", &Node);
    if (EFI_ERROR (Status)) {
      return EFI_SUCCESS;
    }
  }

  Status = FdtClient->GetNodeProperty (FdtClient, Node, "reg", &Prop, &PropSize);
  if (EFI_ERROR (Status) || (PropSize != 4 * sizeof (UINT32))) {
    DEBUG ((DEBUG_ERROR, "[ASIWIN-RAMDISK] Missing/invalid reg property (%r, %uB)\n", Status, PropSize));
    return EFI_SUCCESS;
  }

  Base = ReadBe64Cells ((CONST UINT32 *)Prop);
  Size = ReadBe64Cells ((CONST UINT32 *)Prop + 2);
  DEBUG ((DEBUG_INFO, "[ASIWIN-RAMDISK] Found FDT node: base=0x%lx size=0x%lx\n", Base, Size));
  if ((Base == 0) || (Size <= ASI_RAMDISK_TRAILER_SIZE) ||
      (((Base | Size) & (EFI_PAGE_SIZE - 1)) != 0) || (Base + Size < Base))
  {
    DEBUG ((DEBUG_ERROR, "[ASIWIN-RAMDISK] Invalid range 0x%lx + 0x%lx\n", Base, Size));
    return EFI_SUCCESS;
  }

  Status = gDS->GetMemorySpaceDescriptor (Base, &Gcd);
  if (EFI_ERROR (Status) || (Gcd.BaseAddress + Gcd.Length < Base + Size)) {
    return EFI_SUCCESS;
  }

  Cpu   = NULL;
  Added = FALSE;
  if (Gcd.GcdMemoryType == EfiGcdMemoryTypeNonExistent) {
    Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);
    if (EFI_ERROR (Status)) {
      return EFI_SUCCESS;
    }

    Status = gDS->AddMemorySpace (EfiGcdMemoryTypeSystemMemory, Base, Size, EFI_MEMORY_WB);
    if (EFI_ERROR (Status)) {
      return EFI_SUCCESS;
    }

    Added = TRUE;
  } else if (Gcd.GcdMemoryType != EfiGcdMemoryTypeSystemMemory) {
    return EFI_SUCCESS;
  }

  Type   = (EFI_MEMORY_TYPE)FixedPcdGet32 (PcdAsiWinRamDiskType);
  Addr   = Base;
  Status = gBS->AllocatePages (AllocateAddress, Type, EFI_SIZE_TO_PAGES (Size), &Addr);
  if (EFI_ERROR (Status)) {
    if (Added) {
      gDS->RemoveMemorySpace (Base, Size);
    }

    return EFI_SUCCESS;
  }

  if (Added) {
    gDS->SetMemorySpaceAttributes (Base, Size, EFI_MEMORY_WB);
    Attributes = EFI_MEMORY_WB;
    if ((PcdGet64 (PcdDxeNxMemoryProtectionPolicy) & (1ULL << (UINT32)EfiConventionalMemory)) != 0) {
      Attributes |= EFI_MEMORY_XP;
    }

    DEBUG ((DEBUG_INFO, "[ASIWIN-RAMDISK] Mapping GCD range 0x%lx + 0x%lx attr=0x%lx\n", Base, Size, Attributes));
    Status = Cpu->SetMemoryAttributes (Cpu, Base, Size, Attributes);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "[ASIWIN-RAMDISK] SetMemoryAttributes failed: %r\n", Status));
      return EFI_SUCCESS;
    }
  }

  DEBUG ((DEBUG_INFO, "[ASIWIN-RAMDISK] Reading trailer @ 0x%lx\n", Base + Size - ASI_RAMDISK_TRAILER_SIZE));
  Trailer = (CONST UINT8 *)(UINTN)(Base + Size - ASI_RAMDISK_TRAILER_SIZE);
  if (CompareMem (Trailer, "WRAMDSK1", 8) == 0) {
    ImageBytes = ReadUnaligned64 ((CONST UINT64 *)(Trailer + 8));
    CrcWant    = ReadUnaligned32 ((CONST UINT32 *)(Trailer + 16));
    if ((ImageBytes < 512) || (ImageBytes > Size - ASI_RAMDISK_TRAILER_SIZE) || ((ImageBytes & 511) != 0)) {
      return EFI_SUCCESS;
    }

    if (FixedPcdGetBool (PcdAsiWinRamDiskVerify)) {
      Crc    = 0;
      Status = gBS->CalculateCrc32 ((VOID *)(UINTN)Base, (UINTN)ImageBytes, &Crc);
      if (EFI_ERROR (Status) || (Crc != CrcWant)) {
        DEBUG ((DEBUG_ERROR, "[ASIWIN-RAMDISK] CRC-32 mismatch (got %08x, want %08x)\n", Crc, CrcWant));
        return EFI_SUCCESS;
      }
    }
  } else if (CompareMem ((CONST VOID *)(UINTN)(Base + 512), "EFI PART", 8) == 0) {
    //
    // Raw GPT disk image placed directly in reserved RAM without a WRAMDSK1 trailer.
    //
    ImageBytes = Size;
  } else {
    DEBUG ((DEBUG_ERROR, "[ASIWIN-RAMDISK] No WRAMDSK1 trailer or GPT header at 0x%lx\n", Base));
    return EFI_SUCCESS;
  }

  Status = gBS->LocateProtocol (&gEfiRamDiskProtocolGuid, NULL, (VOID **)&RamDisk);
  if (!EFI_ERROR (Status)) {
    Status = RamDisk->Register ((UINT64)Base, ImageBytes, &gEfiVirtualDiskGuid, NULL, &DevicePath);
  }

  DEBUG ((DEBUG_INFO, "[ASIWIN-RAMDISK] Registered RAM disk @ 0x%lx (%lu bytes): %r\n", Base, ImageBytes, Status));
  return EFI_SUCCESS;
}

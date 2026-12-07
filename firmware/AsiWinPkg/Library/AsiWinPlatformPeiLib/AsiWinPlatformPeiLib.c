/** @file
  PlatformPeiLib for AsiWinPkg: installs the FDT HOB, FV HOB, and (on PL011
  bench builds) the EarlyPL011BaseAddress HOB from the guest Device Tree.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiPei.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/PcdLib.h>

#include <Guid/FdtHob.h>

#ifdef ASI_CONSOLE_PL011
#include <Library/FdtSerialPortAddressLib.h>
#include <Guid/EarlyPL011BaseAddress.h>
#endif

EFI_STATUS
EFIAPI
PlatformPeim (
  VOID
  )
{
  VOID    *Base;
  VOID    *NewBase;
  UINTN   FdtSize;
  UINTN   FdtPages;
  UINT64  *FdtHobData;

  Base = (VOID *)(UINTN)PcdGet64 (PcdDeviceTreeInitialBaseAddress);
  ASSERT (Base != NULL);
  ASSERT (FdtCheckHeader (Base) == 0);

  FdtSize  = FdtTotalSize (Base) + PcdGet32 (PcdDeviceTreeAllocationPadding);
  FdtPages = EFI_SIZE_TO_PAGES (FdtSize);
  NewBase  = AllocatePages (FdtPages);
  ASSERT (NewBase != NULL);
  FdtOpenInto (Base, NewBase, EFI_PAGES_TO_SIZE (FdtPages));

  FdtHobData = BuildGuidHob (&gFdtHobGuid, sizeof *FdtHobData);
  ASSERT (FdtHobData != NULL);
  *FdtHobData = (UINTN)NewBase;

#ifdef ASI_CONSOLE_PL011
  {
    EARLY_PL011_BASE_ADDRESS  *UartHobData;
    FDT_SERIAL_PORTS          Ports;
    EFI_STATUS                Status;

    UartHobData = BuildGuidHob (&gEarlyPL011BaseAddressGuid, sizeof *UartHobData);
    ASSERT (UartHobData != NULL);
    SetMem (UartHobData, sizeof *UartHobData, 0);

    Status = FdtSerialGetPorts (Base, "arm,pl011", &Ports);
    if (!EFI_ERROR (Status) && (Ports.NumberOfPorts >= 1)) {
      UartHobData->ConsoleAddress = Ports.BaseAddress[0];
      UartHobData->DebugAddress   = Ports.BaseAddress[0];
      DEBUG ((DEBUG_INFO, "%a: PL011 UART @ 0x%lx\n", __func__, UartHobData->ConsoleAddress));
    }
  }
#endif

  BuildFvHob (PcdGet64 (PcdFvBaseAddress), PcdGet32 (PcdFvSize));

  return EFI_SUCCESS;
}

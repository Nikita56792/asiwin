/** @file
  SerialPortLib over EL2 vendor hypercall (WEL2_CONSOLE_WRITE 0xC6000004).
  Probes CurrentEL == EL1, ID_AA64PFR0_EL1.EL2 != 0, PSCI_VERSION, and
  WEL2_VERSION before issuing console writes, remaining silent otherwise.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>
#include <Library/SerialPortLib.h>

#define WEL2_VERSION_ID        0xC6000000ULL
#define WEL2_CONSOLE_WRITE_ID  0xC6000004ULL
#define WEL2_CONSOLE_MAX       160U
#define WEL2_VERSION_TAG       0x57454C32ULL
#define PSCI_VERSION_ID        0x84000000ULL

STATIC
UINT64
AsiHvcCall (
  IN UINT64  Id,
  IN UINT64  A1,
  IN UINT64  A2
  )
{
  register UINT64  X0 __asm__ ("x0") = Id;
  register UINT64  X1 __asm__ ("x1") = A1;
  register UINT64  X2 __asm__ ("x2") = A2;
  register UINT64  X3 __asm__ ("x3") = 0;

  __asm__ volatile (
    "hvc #0"
    : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3)
    :
    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
      "x12", "x13", "x14", "x15", "x16", "x17", "memory"
    );
  return X0;
}

STATIC
BOOLEAN
AsiHvcProbe (
  VOID
  )
{
  UINT64  CurrentEl;
  UINT64  Pfr0;
  UINT64  Ret;

  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (CurrentEl));
  if (((CurrentEl >> 2) & 3) != 1) {
    return FALSE;
  }

  __asm__ volatile ("mrs %0, ID_AA64PFR0_EL1" : "=r" (Pfr0));
  if (((Pfr0 >> 8) & 0xF) == 0) {
    return FALSE;
  }

  Ret = AsiHvcCall (PSCI_VERSION_ID, 0, 0) & 0xFFFFFFFFULL;
  if ((Ret == 0) || (Ret >= 0x80000000ULL)) {
    return FALSE;
  }

  Ret = AsiHvcCall (WEL2_VERSION_ID, 0, 0);
  return (BOOLEAN)((Ret >> 32) == WEL2_VERSION_TAG);
}

RETURN_STATUS
EFIAPI
SerialPortInitialize (
  VOID
  )
{
  return RETURN_SUCCESS;
}

UINTN
EFIAPI
SerialPortWrite (
  IN UINT8  *Buffer,
  IN UINTN  NumberOfBytes
  )
{
  UINTN   Done;
  UINTN   Chunk;
  UINT64  Ret;

  //
  // Stay strictly stateless (zero writes to static/global .data/.bss):
  // ArmVirtPrePiUniCoreRelocatable executes XIP from the read-only FV once
  // ArmConfigureMmu() enables the EL1 MMU (AP[2]=1), so in RELEASE builds
  // (where DebugLib is BaseDebugLibNull and SerialPortWrite is first called
  // after ArmEnableMmu), writing a cached probe global triggers a fatal Data
  // Abort with VBAR_EL1 == 0.
  //
  if ((Buffer == NULL) || (NumberOfBytes == 0) || !AsiHvcProbe ()) {
    return NumberOfBytes;
  }

  for (Done = 0; Done < NumberOfBytes; Done += Chunk) {
    Chunk = NumberOfBytes - Done;
    if (Chunk > WEL2_CONSOLE_MAX) {
      Chunk = WEL2_CONSOLE_MAX;
    }

    Ret = AsiHvcCall (WEL2_CONSOLE_WRITE_ID, (UINT64)(UINTN)(Buffer + Done), Chunk);
    if ((Ret & 0xFFFFFFFFULL) == 0xFFFFFFFFULL) {
      break;
    }
  }

  return NumberOfBytes;
}

UINTN
EFIAPI
SerialPortRead (
  OUT UINT8  *Buffer,
  IN  UINTN  NumberOfBytes
  )
{
  return 0;
}

BOOLEAN
EFIAPI
SerialPortPoll (
  VOID
  )
{
  return FALSE;
}

RETURN_STATUS
EFIAPI
SerialPortSetControl (
  IN UINT32  Control
  )
{
  return RETURN_SUCCESS;
}

RETURN_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32  *Control
  )
{
  *Control = 0x2100;
  return RETURN_SUCCESS;
}

RETURN_STATUS
EFIAPI
SerialPortSetAttributes (
  IN OUT UINT64              *BaudRate,
  IN OUT UINT32              *ReceiveFifoDepth,
  IN OUT UINT32              *Timeout,
  IN OUT EFI_PARITY_TYPE     *Parity,
  IN OUT UINT8               *DataBits,
  IN OUT EFI_STOP_BITS_TYPE  *StopBits
  )
{
  return RETURN_SUCCESS;
}

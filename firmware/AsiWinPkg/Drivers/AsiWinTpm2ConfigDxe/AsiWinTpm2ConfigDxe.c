/** @file
  AsiWinTpm2ConfigDxe: Early APRIORI DXE CRB fTPM 2.0 discovery & PCD
  configuration driver for AsiWinPkg.

  Dispatched strictly BEFORE Tcg2Dxe.inf in APRIORI DXE (immediately after
  Pcd.inf and CpuDxe.inf):
    1. Inspects the FDT HOB (gFdtHobGuid) for /tpm@f4000000, /soc/tpm,
       /asiwin/tpm, or compatible "asi,vtpm-crb" / "tcg,tpm-crb" /
       "microsoft,tpm-crb" / "apple,crb-tpm" / "asiwin,crb-tpm".
       Honors status = "disabled" with zero MMIO probes.
    2. If FDT has no TPM node on Apple Silicon under WEL2 EL2, safely probes
       EL2 HVC 0xC6000038 OP_INFO before touching canonical 0x0F4000000.
       On QEMU virt without FDT TPM (or --no-tpm2), performs ZERO MMIO probes.
    3. Maps [Base, Base + Size) via MapMmioMemory(EFI_MEMORY_UC | EFI_MEMORY_XP)
       and validates CRB TPM_INTF_ID (bits [3:0] == 1 CRB active, valid VID /
       Apple 0x0001106B), TPM_LOC_STATE (RegValid), and CRB data buffer sizes.
    4. Activates EDK2 SecurityPkg dynamic PCDs so Tcg2Dxe publishes
       EFI_TCG2_PROTOCOL and enables Measured Boot across PCR 0/2/4/7:
         - PcdTpmBaseAddress  = Base (0x0F4000000ULL)
         - PcdTpmInstanceGuid = gEfiTpmDeviceInstanceTpm20DtpmGuid
         - PcdTpm2HashMask    = HASH_ALG_SHA256
    5. When no CRB TPM2 is active, leaves PcdTpmInstanceGuid as None gracefully
       with zero crash.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/FdtHob.h>
#include <Guid/TpmInstance.h>

#include <Library/ArmHvcLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/HashLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/MapMmioLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>

#include <AsiWinSocConfig.h>
#include "AsiWinTpm2ConfigCore.h"

#ifndef HASH_ALG_SHA256
#define HASH_ALG_SHA256  ASI_TPM2_HASH_ALG_SHA256
#endif

/* Standard EL2 SMCCC64 probe constants (matching AsiWinHvcSerialPortLib). */
#define ASI_PSCI_VERSION_ID   0x84000000ULL
#define ASI_WEL2_VERSION_ID   0xC6000000ULL
#define ASI_WEL2_VERSION_TAG  0x57454C32ULL

STATIC
UINT64
ReadBe64 (
  IN CONST VOID  *Ptr
  )
{
  CONST UINT8  *B;
  UINT32       Hi;
  UINT32       Lo;

  B  = (CONST UINT8 *)Ptr;
  Hi = ((UINT32)B[0] << 24) | ((UINT32)B[1] << 16) | ((UINT32)B[2] << 8) | (UINT32)B[3];
  Lo = ((UINT32)B[4] << 24) | ((UINT32)B[5] << 16) | ((UINT32)B[6] << 8) | (UINT32)B[7];
  return LShiftU64 ((UINT64)Hi, 32) | (UINT64)Lo;
}

STATIC
VOID *
GetFdtBase (
  VOID
  )
{
  VOID  *Hob;
  VOID  *Fdt;

  Hob = GetFirstGuidHob (&gFdtHobGuid);
  if (Hob == NULL) {
    return NULL;
  }

  Fdt = (VOID *)(UINTN)(*(UINT64 *)GET_GUID_HOB_DATA (Hob));
  if ((Fdt == NULL) || (FdtCheckHeader (Fdt) != 0)) {
    return NULL;
  }

  return Fdt;
}

STATIC
BOOLEAN
FdtNodeIsDisabled (
  IN CONST VOID  *FdtBase,
  IN INT32       NodeOffset
  )
{
  CONST CHAR8  *StatusStr;
  INT32        PropLen;

  StatusStr = (CONST CHAR8 *)FdtGetProp (FdtBase, NodeOffset, "status", &PropLen);
  if ((StatusStr == NULL) || (PropLen < 8)) {
    return FALSE;
  }

  return (BOOLEAN)(AsciiStrCmp (StatusStr, "disabled") == 0);
}

/**
  Inspect FDT HOB for an advertised CRB TPM2 node (/tpm@f4000000, /soc/tpm,
  /asiwin/tpm, or standard CRB compatible strings).
**/
STATIC
VOID
DiscoverFdtTpmHint (
  OUT asi_tpm2_platform_hint_t  *Hint
  )
{
  VOID        *FdtBase;
  INT32       NodeOffset;
  INT32       ParentOffset;
  CONST VOID  *Prop;
  INT32       PropLen;

  ZeroMem (Hint, sizeof (*Hint));

  FdtBase = GetFdtBase ();
  if (FdtBase == NULL) {
    return;
  }

  NodeOffset = FdtSubnodeOffset (FdtBase, 0, "tpm@f4000000");
  if (NodeOffset < 0) {
    ParentOffset = FdtSubnodeOffset (FdtBase, 0, "soc");
    if (ParentOffset >= 0) {
      NodeOffset = FdtSubnodeOffset (FdtBase, ParentOffset, "tpm@f4000000");
      if (NodeOffset < 0) {
        NodeOffset = FdtSubnodeOffset (FdtBase, ParentOffset, "tpm");
      }
    }
  }

  if (NodeOffset < 0) {
    ParentOffset = FdtSubnodeOffset (FdtBase, 0, "asiwin");
    if (ParentOffset >= 0) {
      NodeOffset = FdtSubnodeOffset (FdtBase, ParentOffset, "tpm");
    }
  }

  if (NodeOffset < 0) {
    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "asi,vtpm-crb");
  }

  if (NodeOffset < 0) {
    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "tcg,tpm-crb");
  }

  if (NodeOffset < 0) {
    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "microsoft,tpm-crb");
  }

  if (NodeOffset < 0) {
    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "apple,crb-tpm");
  }

  if (NodeOffset < 0) {
    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "asiwin,crb-tpm");
  }

  if (NodeOffset < 0) {
    return;
  }

  if (FdtNodeIsDisabled (FdtBase, NodeOffset)) {
    Hint->fdt_disabled = true;
    return;
  }

  Hint->fdt_present = true;
  Hint->fdt_base    = ASI_TPM2_CRB_BASE_DEFAULT;
  Hint->fdt_size    = ASI_TPM2_CRB_SIZE;

  Prop = FdtGetProp (FdtBase, NodeOffset, "reg", &PropLen);
  if ((Prop != NULL) && (PropLen >= 16)) {
    UINT64  RegBase;
    UINT64  RegSize;

    RegBase = ReadBe64 (Prop);
    RegSize = ReadBe64 ((CONST UINT8 *)Prop + 8);
    if (RegBase != 0) {
      Hint->fdt_base = RegBase;
    }

    if (RegSize >= ASI_TPM2_CRB_MIN_WINDOW_SIZE) {
      Hint->fdt_size = RegSize;
    }
  } else if ((Prop != NULL) && (PropLen >= 8)) {
    UINT64  RegBase;

    RegBase = ReadBe64 (Prop);
    if (RegBase != 0) {
      Hint->fdt_base = RegBase;
    }
  } else if ((Prop != NULL) && (PropLen >= 4)) {
    UINT32  RegBase32;

    RegBase32 = SwapBytes32 (*(CONST UINT32 *)Prop);
    if (RegBase32 != 0) {
      Hint->fdt_base = (UINT64)RegBase32;
    }
  }
}

/**
  Safely check whether EL1 is executing under a WEL2 hypervisor with active
  EL2 fTPM 2.0 support (HVC 0xC6000038 OP_INFO == 0).
**/
STATIC
BOOLEAN
IsEl2FtpmPresentViaHvc (
  VOID
  )
{
  UINT64        CurrentEl;
  UINT64        Pfr0;
  ARM_HVC_ARGS  Args;

  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (CurrentEl));
  if (((CurrentEl >> 2) & 3u) != 1u) {
    return FALSE;
  }

  __asm__ volatile ("mrs %0, ID_AA64PFR0_EL1" : "=r" (Pfr0));
  if (((Pfr0 >> 8) & 0xFu) == 0u) {
    return FALSE;
  }

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = (UINTN)ASI_PSCI_VERSION_ID;
  ArmCallHvc (&Args);
  if (((Args.Arg0 & 0xFFFFFFFFULL) == 0u) || ((Args.Arg0 & 0xFFFFFFFFULL) >= 0x80000000ULL)) {
    return FALSE;
  }

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = (UINTN)ASI_WEL2_VERSION_ID;
  ArmCallHvc (&Args);
  if ((((UINT64)Args.Arg0) >> 32) != ASI_WEL2_VERSION_TAG) {
    return FALSE;
  }

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = (UINTN)HV_WIN_HVC_TPM_NV;
  Args.Arg1 = (UINTN)ASI_TPM2_EL2_NV_OP_INFO;
  ArmCallHvc (&Args);
  return (BOOLEAN)(Args.Arg0 == 0);
}

STATIC
uint32_t
TpmMmioRead32Callback (
  uint64_t  Addr,
  void      *Ctx
  )
{
  (void)Ctx;
  return MmioRead32 ((UINTN)Addr);
}

STATIC
VOID
ResetTpmInstanceToNone (
  VOID
  )
{
  UINTN  Size;

  Size = sizeof (gEfiTpmDeviceInstanceNoneGuid);
  (VOID)PcdSetPtrS (PcdTpmInstanceGuid, &Size, &gEfiTpmDeviceInstanceNoneGuid);
  (VOID)PcdSet64S (PcdTpmBaseAddress, 0ULL);
  (VOID)PcdSet32S (PcdTpm2HashMask, 0u);
}

/**
  DXE driver entry point for AsiWinTpm2ConfigDxe.
**/
EFI_STATUS
EFIAPI
AsiWinTpm2ConfigEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  asi_tpm2_platform_hint_t  Hint;
  asi_tpm2_probe_result_t   Result;
  asi_tpm2_probe_status_t   ProbeStatus;
  uint64_t                  CandidateBase;
  uint64_t                  CandidateSize;
  EFI_STATUS                Status;
  UINTN                     GuidSize;
  UINT32                    SocTarget;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  DiscoverFdtTpmHint (&Hint);

  /*
   * If FDT did not explicitly list or disable a TPM node, allow canonical
   * 0x0F4000000 probing ONLY on Apple Silicon targets where EL2 WEL2 confirms
   * fTPM availability (zero unmapped MMIO traps on QEMU virt or --no-tpm2).
   */
  SocTarget = FixedPcdGet32 (PcdAsiWinSocTarget);
  if (!Hint.fdt_present && !Hint.fdt_disabled && (SocTarget != ASI_SOC_QEMU_VIRT)) {
    if (IsEl2FtpmPresentViaHvc ()) {
      Hint.allow_canonical_probe = true;
    }
  }

  CandidateBase = 0u;
  CandidateSize = 0u;
  ProbeStatus   = ASI_TPM2_PROBE_ABSENT;
  if (!asi_tpm2_resolve_candidate_base (&Hint, &CandidateBase, &CandidateSize, &ProbeStatus)) {
    DEBUG ((
      DEBUG_INFO,
      "[ASIWIN-TPM2] No CRB TPM2 candidate (status=%u, fdt=%u, disabled=%u); leaving PcdTpmInstanceGuid=None\n",
      (UINT32)ProbeStatus,
      Hint.fdt_present ? 1u : 0u,
      Hint.fdt_disabled ? 1u : 0u
      ));
    return EFI_SUCCESS;
  }

  /* Map CRB MMIO window as Device-nGnRnE non-executable before any MMIO read. */
  Status = MapMmioMemory (CandidateBase, CandidateSize, EFI_MEMORY_UC | EFI_MEMORY_XP);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_WARN,
      "[ASIWIN-TPM2] MapMmioMemory(0x%lx, 0x%lx) failed: %r; leaving PcdTpmInstanceGuid=None\n",
      (UINT64)CandidateBase,
      (UINT64)CandidateSize,
      Status
      ));
    return EFI_SUCCESS;
  }

  ZeroMem (&Result, sizeof (Result));
  ProbeStatus = asi_tpm2_probe_crb (&Hint, TpmMmioRead32Callback, NULL, &Result);
  if (!Result.active) {
    DEBUG ((
      DEBUG_INFO,
      "[ASIWIN-TPM2] CRB probe @ 0x%lx inactive (status=%u, INTF_ID=0x%08x:%08x, LOC_STATE=0x%08x); leaving PcdTpmInstanceGuid=None\n",
      (UINT64)CandidateBase,
      (UINT32)ProbeStatus,
      Result.intf_id_hi,
      Result.intf_id_lo,
      Result.loc_state
      ));
    return EFI_SUCCESS;
  }

  /* Activate EDK2 SecurityPkg dynamic PCDs for Tcg2Dxe / DxeTpm2MeasureBootLib. */
  Status = PcdSet64S (PcdTpmBaseAddress, Result.base_addr);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[ASIWIN-TPM2] PcdSet64S(PcdTpmBaseAddress) failed: %r\n", Status));
    ResetTpmInstanceToNone ();
    return EFI_SUCCESS;
  }

  GuidSize = sizeof (gEfiTpmDeviceInstanceTpm20DtpmGuid);
  Status   = PcdSetPtrS (PcdTpmInstanceGuid, &GuidSize, &gEfiTpmDeviceInstanceTpm20DtpmGuid);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[ASIWIN-TPM2] PcdSetPtrS(PcdTpmInstanceGuid) failed: %r\n", Status));
    ResetTpmInstanceToNone ();
    return EFI_SUCCESS;
  }

  Status = PcdSet32S (PcdTpm2HashMask, HASH_ALG_SHA256);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[ASIWIN-TPM2] PcdSet32S(PcdTpm2HashMask) failed: %r\n", Status));
    ResetTpmInstanceToNone ();
    return EFI_SUCCESS;
  }

  DEBUG ((
    DEBUG_INFO,
    "[ASIWIN-TPM2] Activated CRB TPM2 (%a) @ 0x%lx (+0x%lx, INTF_ID=0x%08x:%08x, VID=0x%04x, DID=0x%04x, Buf=0x%x, HashMask=0x%x)\n",
    Result.is_apple_ftpm ? "Apple EL2 fTPM" : "Generic CRB TPM2",
    (UINT64)Result.base_addr,
    (UINT64)Result.mmio_size,
    Result.intf_id_hi,
    Result.intf_id_lo,
    Result.vendor_id,
    Result.device_id,
    Result.cmd_buf_size,
    (UINT32)HASH_ALG_SHA256
    ));

  return EFI_SUCCESS;
}

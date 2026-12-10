/** @file
  AsiWinAcpiDxe: Dynamic Multi-SoC ACPI 6.5 Table Publisher for AsiWinPkg.

  Inspects the guest FDT at DXE time (/cpus MPIDRs, arm,gic-v3 distributor and
  redistributor windows, /psci conduit) and builds dynamic MADT, PPTT (with
  per-core L1I/L1D and shared cluster L2 cache topology), GTDT, FADT, MCFG, and
  DBG2 tables via the freestanding asi_acpi C11 library, plus installs the
  compiled SoC DSDT AML from the firmware volume via EFI_ACPI_TABLE_PROTOCOL.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/FdtHob.h>
#include <IndustryStandard/Acpi.h>
#include <Protocol/AcpiTable.h>
#include <Protocol/Cpu.h>
#include <Protocol/GraphicsOutput.h>

#include <Library/ArmHvcLib.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <AsiWinSocConfig.h>
#include "asi_acpi/asi_acpi.h"
#include "AsiWinAgxWddmCore.h"

#define ASI_ACPI_BUF_SIZE       16384U
#define ASI_AGX_WDDM_SSDT_CAP   2048U

STATIC
VOID
AcpiPrintLine (
  IN CONST CHAR8  *Format,
  ...
  )
{
  CHAR8    Line[320];
  VA_LIST  Marker;
  UINTN    Len;

  VA_START (Marker, Format);
  Len = AsciiVSPrint (Line, sizeof (Line), Format, Marker);
  VA_END (Marker);

  SerialPortWrite ((UINT8 *)Line, Len);
}

STATIC
UINT64
ReadBe64 (
  IN CONST VOID  *Ptr
  )
{
  CONST UINT8  *Bytes;
  UINT32       Hi;
  UINT32       Lo;

  Bytes = (CONST UINT8 *)Ptr;
  Hi    = SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)(Bytes + 0)));
  Lo    = SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)(Bytes + 4)));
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
UINT32
DiscoverFdtCpus (
  IN  VOID    *FdtBase,
  OUT UINT64  *Mpidrs,
  IN  UINT32  MaxCpus
  )
{
  INT32       CpusOffset;
  INT32       NodeOffset;
  CONST VOID  *Prop;
  INT32       PropLen;
  UINT32      Count;
  UINT64      Mpidr;

  if (FdtBase == NULL) {
    return 0;
  }

  CpusOffset = FdtSubnodeOffset (FdtBase, 0, "cpus");
  if (CpusOffset < 0) {
    return 0;
  }

  Count = 0;
  for (NodeOffset = FdtFirstSubnode (FdtBase, CpusOffset);
       NodeOffset >= 0 && Count < MaxCpus;
       NodeOffset = FdtNextSubnode (FdtBase, NodeOffset))
  {
    Prop = FdtGetProp (FdtBase, NodeOffset, "device_type", &PropLen);
    if ((Prop == NULL) || (PropLen < 4) || (CompareMem (Prop, "cpu", 4) != 0)) {
      continue;
    }

    Prop = FdtGetProp (FdtBase, NodeOffset, "reg", &PropLen);
    if ((Prop != NULL) && (PropLen == 8)) {
      Mpidr = ReadBe64 (Prop);
    } else if ((Prop != NULL) && (PropLen == 4)) {
      Mpidr = SwapBytes32 (*(CONST UINT32 *)Prop);
    } else {
      Mpidr = Count;
    }

    Mpidrs[Count++] = Mpidr;
  }

  return Count;
}

STATIC
BOOLEAN
FdtHasCompatible (
  IN VOID         *FdtBase,
  IN CONST CHAR8  *Compat
  )
{
  INT32  Offset;

  if (FdtBase == NULL) {
    return FALSE;
  }

  Offset = FdtNodeOffsetByCompatible (FdtBase, -1, Compat);
  return (Offset >= 0);
}

STATIC
BOOLEAN
FdtNodeIsDisabled (
  IN VOID   *FdtBase,
  IN INT32  NodeOffset
  )
{
  CONST VOID  *Prop;
  INT32       PropLen;

  Prop = FdtGetProp (FdtBase, NodeOffset, "status", &PropLen);
  if ((Prop != NULL) && (PropLen >= 9) && (CompareMem (Prop, "disabled", 9) == 0)) {
    return TRUE;
  }

  return FALSE;
}

STATIC
BOOLEAN
DetectFdtTpm (
  IN  VOID    *FdtBase,
  OUT UINT64  *TpmBaseOut
  )
{
  INT32       NodeOffset;
  INT32       ParentOffset;
  CONST VOID  *Prop;
  INT32       PropLen;
  UINT64      Base;

  if (FdtBase == NULL) {
    return FALSE;
  }

  NodeOffset = FdtSubnodeOffset (FdtBase, 0, "tpm@f4000000");
  if (NodeOffset < 0) {
    ParentOffset = FdtSubnodeOffset (FdtBase, 0, "soc");
    if (ParentOffset >= 0) {
      NodeOffset = FdtSubnodeOffset (FdtBase, ParentOffset, "tpm@f4000000");
    }
  }

  if (NodeOffset < 0) {
    ParentOffset = FdtSubnodeOffset (FdtBase, 0, "asiwin");
    if (ParentOffset >= 0) {
      NodeOffset = FdtSubnodeOffset (FdtBase, ParentOffset, "tpm");
    }
  }

  if (NodeOffset < 0) {
    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "microsoft,tpm-crb");
  }

  if (NodeOffset < 0) {
    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "tcg,tpm-crb");
  }

  if (NodeOffset < 0) {
    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "apple,crb-tpm");
  }

  if (NodeOffset < 0) {
    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "asiwin,crb-tpm");
  }

  if ((NodeOffset < 0) || FdtNodeIsDisabled (FdtBase, NodeOffset)) {
    return FALSE;
  }

  Base = ASI_TPM2_DEFAULT_BASE;
  Prop = FdtGetProp (FdtBase, NodeOffset, "reg", &PropLen);
  if ((Prop != NULL) && (PropLen >= 8)) {
    UINT64  RegBase;

    RegBase = ReadBe64 (Prop);
    if (RegBase != 0) {
      Base = RegBase;
    }
  } else if ((Prop != NULL) && (PropLen >= 4)) {
    UINT32  RegBase32;

    RegBase32 = SwapBytes32 (*(CONST UINT32 *)Prop);
    if (RegBase32 != 0) {
      Base = (UINT64)RegBase32;
    }
  }

  if (TpmBaseOut != NULL) {
    *TpmBaseOut = Base;
  }

  return TRUE;
}

STATIC
BOOLEAN
PatchDsdtTpmEnable (
  IN OUT VOID   *Dsdt,
  IN     UINTN  DsdtSize
  )
{
  STATIC CONST UINT8  TpmfPattern[10] = {
    0x08, 'T', 'P', 'M', 'F', 0x0C, 0x30, 0x4D, 0x50, 0x54
  };
  UINT8               *Bytes;
  UINT32              TableLen;
  UINTN               Idx;
  UINT8               Sum;

  if ((Dsdt == NULL) || (DsdtSize < 36 + sizeof (TpmfPattern))) {
    return FALSE;
  }

  Bytes    = (UINT8 *)Dsdt;
  TableLen = ReadUnaligned32 ((CONST UINT32 *)(Bytes + 4));
  if ((TableLen < 36 + sizeof (TpmfPattern)) || (TableLen > DsdtSize)) {
    return FALSE;
  }

  for (Idx = 36; Idx + sizeof (TpmfPattern) <= TableLen; Idx++) {
    if (CompareMem (&Bytes[Idx], TpmfPattern, sizeof (TpmfPattern)) == 0) {
      Bytes[Idx + 6] = 0x31; // 0x54504D30 -> 0x54504D31 (TPM0._STA returns 0x0F)
      Bytes[9]       = 0;
      Sum            = asi_acpi_checksum (Bytes, TableLen);
      Bytes[9]       = (UINT8)(0U - Sum);
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
PatchDsdtCppcDisable (
  IN OUT VOID   *Dsdt,
  IN     UINTN  DsdtSize
  )
{
  STATIC CONST UINT8  CppfPattern[10] = {
    0x08, 'C', 'P', 'P', 'F', 0x0C, 0x31, 0x50, 0x50, 0x43
  };
  UINT8               *Bytes;
  UINT32              TableLen;
  UINTN               Idx;
  UINT8               Sum;

  if ((Dsdt == NULL) || (DsdtSize < 36 + sizeof (CppfPattern))) {
    return FALSE;
  }

  Bytes    = (UINT8 *)Dsdt;
  TableLen = ReadUnaligned32 ((CONST UINT32 *)(Bytes + 4));
  if ((TableLen < 36 + sizeof (CppfPattern)) || (TableLen > DsdtSize)) {
    return FALSE;
  }

  for (Idx = 36; Idx + sizeof (CppfPattern) <= TableLen; Idx++) {
    if (CompareMem (&Bytes[Idx], CppfPattern, sizeof (CppfPattern)) == 0) {
      Bytes[Idx + 6] = 0x30; // 0x43505031 ("CPP1") -> 0x43505030 ("CPP0": \_SB._OSC masks CPPC)
      Bytes[9]       = 0;
      Sum            = asi_acpi_checksum (Bytes, TableLen);
      Bytes[9]       = (UINT8)(0U - Sum);
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
UINT32
ReadEl2AwflFlags (
  IN  CONST asi_soc_topology  *Topo,
  IN  UINT32                  SocTarget,
  IN  EFI_SYSTEM_TABLE        *SystemTable,
  OUT BOOLEAN                 *El2PresentOut,
  OUT UINT32                  *El2ScapOut,
  OUT UINT32                  *RawEl2FlagsOut,
  OUT BOOLEAN                 *El2CppcActiveOut
  )
{
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  GcdDesc;
  EFI_STATUS                       Status;
  UINT64                           Base;
  UINT64                           Size;
  UINT32                           Scap;
  UINT32                           Flgl;
  UINT32                           CppcMagic;
  UINT32                           Requested;
  UINT32                           Allowed;
  UINT32                           NvMask;
  UINTN                            NvSize;

  if (El2PresentOut != NULL) {
    *El2PresentOut = FALSE;
  }

  if (El2ScapOut != NULL) {
    *El2ScapOut = 0;
  }

  if (RawEl2FlagsOut != NULL) {
    *RawEl2FlagsOut = 0;
  }

  if (El2CppcActiveOut != NULL) {
    *El2CppcActiveOut = FALSE;
  }

  //
  // Never probe 0xF4008000 on QEMU virt (falls inside Guest RAM) or profiles without EL2 sensors
  // (allow T8132 M4 so live EL2 CPPC v3 0xF4009000 and VUART0 capability bits are detected).
  //
  if ((Topo == NULL) ||
      ((Topo->el2_sensor.present == 0) && (SocTarget != ASI_SOC_T8132)) ||
      (SocTarget == ASI_SOC_QEMU_VIRT))
  {
    return 0;
  }

  Base = (Topo->el2_sensor.base != 0) ? Topo->el2_sensor.base : ASI_EL2_SENSOR_MMIO_BASE;
  Size = (Topo->el2_sensor.size != 0) ? Topo->el2_sensor.size : ASI_EL2_SENSOR_MMIO_SIZE;

  //
  // Ensure the 16 KiB EL2 sensor/control page is mapped UC in EDK2 Stage-1 MMU before MMIO reads.
  //
  Status = gDS->GetMemorySpaceDescriptor (Base, &GcdDesc);
  if (EFI_ERROR (Status) || (GcdDesc.GcdMemoryType == EfiGcdMemoryTypeNonExistent)) {
    Status = gDS->AddMemorySpace (
                    EfiGcdMemoryTypeMemoryMappedIo,
                    Base,
                    Size,
                    EFI_MEMORY_UC
                    );
    if (EFI_ERROR (Status) && (Status != EFI_ACCESS_DENIED)) {
      AcpiPrintLine ("[ASIWIN-ACPI] WARNING: Failed to add EL2 sensor MMIO 0x%lx: %r\r\n", Base, Status);
      return 0;
    }

    Status = gDS->SetMemorySpaceAttributes (Base, Size, EFI_MEMORY_UC);
    if (EFI_ERROR (Status)) {
      AcpiPrintLine ("[ASIWIN-ACPI] WARNING: Failed to map EL2 sensor MMIO 0x%lx UC: %r\r\n", Base, Status);
      return 0;
    }
  } else if (GcdDesc.GcdMemoryType == EfiGcdMemoryTypeMemoryMappedIo) {
    Status = gDS->SetMemorySpaceAttributes (Base, Size, EFI_MEMORY_UC);
    if (EFI_ERROR (Status)) {
      AcpiPrintLine ("[ASIWIN-ACPI] WARNING: Failed to set EL2 sensor MMIO 0x%lx UC: %r\r\n", Base, Status);
      return 0;
    }
  } else {
    //
    // Refuse to probe if GCD reports SystemMemory or another conflicting type.
    //
    return 0;
  }

  Scap = MmioRead32 ((UINTN)(Base + ASI_EL2_SENSOR_OFF_SCAP));
  if ((Scap & ASI_EL2_SENSOR_MAGIC_MASK) != ASI_EL2_SENSOR_MAGIC_VAL) {
    return 0;
  }

  Flgl = MmioRead32 ((UINTN)(Base + ASI_EL2_SENSOR_OFF_FLGL));
  if (El2PresentOut != NULL) {
    *El2PresentOut = TRUE;
  }

  if (El2ScapOut != NULL) {
    *El2ScapOut = Scap;
  }

  if (RawEl2FlagsOut != NULL) {
    *RawEl2FlagsOut = Flgl;
  }

  //
  // Probe EL2 Wave 32 CPPC v3 feedback page (0xF4009000, inside the same 16 KiB UC GCD window).
  // Wave 32 m1n1 returns "CPPC" (0x43505043) at +0x38; older Wave 31 m1n1 returns 0 cleanly.
  //
  if ((El2CppcActiveOut != NULL) &&
      (ASI_EL2_CPPC_MMIO_BASE >= Base) &&
      ((ASI_EL2_CPPC_MMIO_BASE + ASI_EL2_CPPC_REG_MAGIC + sizeof (UINT32)) <= (Base + Size)))
  {
    CppcMagic         = MmioRead32 ((UINTN)(ASI_EL2_CPPC_MMIO_BASE + ASI_EL2_CPPC_REG_MAGIC));
    *El2CppcActiveOut = (CppcMagic == ASI_EL2_CPPC_MAGIC_VAL);
  }

  //
  // Dynamic optional-device ACPI bits live in [23:16] so existing --flags 0x7FF WinPE
  // boots remain 100% safe (Requested == 0) by default.
  //
  Requested = Flgl & ASI_ACPI_AWFL_ALL_OPTIN;

  //
  // Optional UEFI NVRAM override (AsiWinDeviceMask, UINT32 under gAsiWinTokenSpaceGuid).
  // Never allow NVRAM alone to bypass the standalone USB-C Port 0 (XHC0) tether lockout.
  //
  if ((SystemTable != NULL) && (SystemTable->RuntimeServices != NULL) &&
      (SystemTable->RuntimeServices->GetVariable != NULL))
  {
    NvMask = 0;
    NvSize = sizeof (NvMask);
    Status = SystemTable->RuntimeServices->GetVariable (
                                             L"AsiWinDeviceMask",
                                             &gAsiWinTokenSpaceGuid,
                                             NULL,
                                             &NvSize,
                                             &NvMask
                                             );
    if (!EFI_ERROR (Status) && (NvSize == sizeof (NvMask))) {
      Requested |= (NvMask & (ASI_ACPI_AWFL_ALL_OPTIN & ~ASI_ACPI_AWFL_XHC0));
    }
  }

  //
  // Stage-2 safety interlock: only expose an optional ACPI device when EL2 also mapped
  // its backing Stage-2 MMIO region (bits 4, 7, 8, 9, 10 in HV_WIN_FLAGS).
  //
  Allowed = 0;
  if (((Requested & ASI_ACPI_AWFL_AGX) != 0) && ((Flgl & (1U << 4)) != 0)) {
    Allowed |= ASI_ACPI_AWFL_AGX;
  }

  if (((Requested & ASI_ACPI_AWFL_POWER) != 0) && ((Flgl & (1U << 7)) != 0)) {
    Allowed |= ASI_ACPI_AWFL_POWER;
  }

  if (((Requested & ASI_ACPI_AWFL_AUDIO) != 0) && ((Flgl & (1U << 8)) != 0)) {
    Allowed |= ASI_ACPI_AWFL_AUDIO;
  }

  if (((Requested & ASI_ACPI_AWFL_CAMERA) != 0) && ((Flgl & (1U << 9)) != 0)) {
    Allowed |= ASI_ACPI_AWFL_CAMERA;
  }

  if (((Requested & ASI_ACPI_AWFL_EXT_DP) != 0) && ((Flgl & (1U << 10)) != 0)) {
    Allowed |= ASI_ACPI_AWFL_EXT_DP;
  }

  //
  // Wave 32 MED0 (bit 22 = HV_WIN_FLAG_MEDIA) & ANE0 (bit 23 = HV_WIN_FLAG_ANE):
  // EL2 Stage-2 MMIO flag and ACPI AWFL opt-in share bits 22/23 directly, so requiring
  // Flgl to carry the bit blocks NVRAM-only enablement unless EL2 also mapped Stage-2 MMIO.
  //
  if (((Requested & ASI_ACPI_AWFL_MEDIA) != 0) && ((Flgl & ASI_ACPI_AWFL_MEDIA) != 0)) {
    Allowed |= ASI_ACPI_AWFL_MEDIA;
  }

  if (((Requested & ASI_ACPI_AWFL_ANE) != 0) && ((Flgl & ASI_ACPI_AWFL_ANE) != 0)) {
    Allowed |= ASI_ACPI_AWFL_ANE;
  }

  //
  // USB-C Port 0 (XHC0) safety interlock:
  //   - Require HV_WIN_FLAG_XHCI (FLGL bit 1) AND explicit EL2 confirmation:
  //       * SENR_CAP_XHC0_LIVE (SCAP bit 10): EL2 verified Port 0 is NOT the active
  //         uartproxy USB-C tether (e.g. Mac16,13 M4 Air where tether is on usb-drd1)
  //         and mapped usb-drd0 + bypassed dart-usb0 + mapped SPI 740, OR
  //       * Standalone cable-free mode (VUART inactive) with SENR_CAP_STANDALONE_XHC0
  //         or explicit AWFL_XHC0 + FLGL standalone.
  //
  if (((Flgl & ASI_EL2_FLGL_XHCI) != 0) &&
      (((Scap & SENR_CAP_XHC0_LIVE) != 0) ||
       (((Scap & SENR_CAP_VUART_PL011) == 0) &&
        (((Scap & SENR_CAP_STANDALONE_XHC0) != 0) ||
         (((Requested & ASI_ACPI_AWFL_XHC0) != 0) && ((Flgl & ASI_EL2_FLGL_STANDALONE) != 0))))))
  {
    Allowed |= ASI_ACPI_AWFL_XHC0;
  }

  if ((Requested & ~Allowed) != 0) {
    AcpiPrintLine (
      "[ASIWIN-ACPI] WARNING: Stage-2 interlock masked AWFL 0x%08x -> 0x%08x (EL2 FLGL=0x%08x SCAP=0x%08x)\r\n",
      Requested,
      Allowed,
      Flgl,
      Scap
      );
  }

  return Allowed;
}

STATIC
BOOLEAN
PatchDsdtAwflFlags (
  IN OUT VOID    *Dsdt,
  IN     UINTN   DsdtSize,
  IN     UINT32  AwflMask
  )
{
  STATIC CONST UINT8  AwflPattern[10] = {
    0x08, 'A', 'W', 'F', 'L', 0x0C, 0x00, 0x00, 0x00, 0xA5
  };
  UINT8               *Bytes;
  UINT32              TableLen;
  UINTN               Idx;
  UINT32              NewVal;
  UINT8               Sum;

  if ((Dsdt == NULL) || (DsdtSize < 36 + sizeof (AwflPattern))) {
    return FALSE;
  }

  Bytes    = (UINT8 *)Dsdt;
  TableLen = ReadUnaligned32 ((CONST UINT32 *)(Bytes + 4));
  if ((TableLen < 36 + sizeof (AwflPattern)) || (TableLen > DsdtSize)) {
    return FALSE;
  }

  NewVal = ASI_ACPI_AWFL_MARKER | (AwflMask & ASI_ACPI_AWFL_ALL_OPTIN);
  for (Idx = 36; Idx + sizeof (AwflPattern) <= TableLen; Idx++) {
    if (CompareMem (&Bytes[Idx], AwflPattern, sizeof (AwflPattern)) == 0) {
      WriteUnaligned32 ((UINT32 *)(Bytes + Idx + 6), NewVal);
      Bytes[9] = 0;
      Sum      = asi_acpi_checksum (Bytes, TableLen);
      Bytes[9] = (UINT8)(0U - Sum);
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
VOID
ApplyDynamicFdtTopology (
  IN     VOID                    *FdtBase,
  IN     CONST asi_soc_topology  *BaseProfile,
  IN OUT asi_soc_topology        *Topo,
  IN     UINT32                  SocTarget
  )
{
  UINT64            Mpidrs[ASI_ACPI_MAX_CPUS];
  UINT32            CpuCount;
  UINT32            Idx;
  BOOLEAN           HasDistinctAff1;
  BOOLEAN           FlatContiguous;
  asi_cluster_desc  ETmpl;
  asi_cluster_desc  PTmpl;
  UINT64            BootMpidr;
  INT32             NodeOffset;
  CONST VOID        *Prop;
  INT32             PropLen;
  UINT64            GicdBase;
  UINT64            GicrBase;

  ETmpl = BaseProfile->clusters[0];
  PTmpl = (BaseProfile->nclusters > 1) ? BaseProfile->clusters[1] : BaseProfile->clusters[0];

  //
  // 1. Dynamic CPU / Cluster discovery from FDT /cpus.
  //
  CpuCount = DiscoverFdtCpus (FdtBase, Mpidrs, ASI_ACPI_MAX_CPUS);
  if (CpuCount > 0) {
    HasDistinctAff1 = FALSE;
    FlatContiguous  = TRUE;
    for (Idx = 1; Idx < CpuCount; Idx++) {
      if ((Mpidrs[Idx] >> 8) != (Mpidrs[0] >> 8)) {
        HasDistinctAff1 = TRUE;
      }

      if (Mpidrs[Idx] != (Mpidrs[Idx - 1] + 1ULL)) {
        FlatContiguous = FALSE;
      }
    }

    if (HasDistinctAff1 || !FlatContiguous) {
      //
      // Real Apple Silicon, multi-cluster, or binned non-contiguous FDT:
      // preserve exact MPIDR cluster/run boundaries.
      //
      UINT32  ClusterIdx;
      UINT32  RunStart;

      ClusterIdx = 0;
      RunStart   = 0;
      while ((RunStart < CpuCount) && (ClusterIdx < ASI_ACPI_MAX_CLUSTERS)) {
        UINT32            RunEnd;
        asi_cluster_desc  *Dst;

        RunEnd = RunStart + 1;
        while ((RunEnd < CpuCount) &&
               ((Mpidrs[RunEnd] >> 8) == (Mpidrs[RunStart] >> 8)) &&
               (Mpidrs[RunEnd] == (Mpidrs[RunEnd - 1] + 1ULL)))
        {
          RunEnd++;
        }

        Dst = &Topo->clusters[ClusterIdx];
        if (ClusterIdx < BaseProfile->nclusters) {
          *Dst = BaseProfile->clusters[ClusterIdx];
        } else {
          *Dst = (ClusterIdx == 0) ? ETmpl : PTmpl;
        }

        Dst->cluster_id = ClusterIdx;
        Dst->ncores     = RunEnd - RunStart;
        Dst->mpidr_base = Mpidrs[RunStart];
        ClusterIdx++;
        RunStart = RunEnd;
      }

      Topo->nclusters = ClusterIdx;
    } else if (FlatContiguous) {
      //
      // Flat contiguous MPIDRs (e.g. QEMU virt -smp 4 / -smp 8 / -smp 14 / -smp 16):
      // map onto heterogeneous E+P clusters with real L1I/L1D/L2 cache descriptors while
      // keeping every GICC MPIDR identical to QEMU's hardware MPIDR.
      //
      UINT64  BaseMpidr;

      BaseMpidr = Mpidrs[0];
      if (CpuCount == 16U) {
        Topo->nclusters              = 3U;
        Topo->clusters[0]            = ETmpl;
        Topo->clusters[0].cluster_id = 0U;
        Topo->clusters[0].ncores     = 4U;
        Topo->clusters[0].mpidr_base = BaseMpidr + 0ULL;

        Topo->clusters[1]            = PTmpl;
        Topo->clusters[1].cluster_id = 1U;
        Topo->clusters[1].ncores     = 6U;
        Topo->clusters[1].mpidr_base = BaseMpidr + 4ULL;

        Topo->clusters[2]            = PTmpl;
        Topo->clusters[2].cluster_id = 2U;
        Topo->clusters[2].ncores     = 6U;
        Topo->clusters[2].mpidr_base = BaseMpidr + 10ULL;
      } else if (CpuCount == 14U) {
        Topo->nclusters              = 3U;
        Topo->clusters[0]            = ETmpl;
        Topo->clusters[0].cluster_id = 0U;
        Topo->clusters[0].ncores     = 4U;
        Topo->clusters[0].mpidr_base = BaseMpidr + 0ULL;

        Topo->clusters[1]            = PTmpl;
        Topo->clusters[1].cluster_id = 1U;
        Topo->clusters[1].ncores     = 5U;
        Topo->clusters[1].mpidr_base = BaseMpidr + 4ULL;

        Topo->clusters[2]            = PTmpl;
        Topo->clusters[2].cluster_id = 2U;
        Topo->clusters[2].ncores     = 5U;
        Topo->clusters[2].mpidr_base = BaseMpidr + 9ULL;
      } else if (CpuCount == 12U) {
        Topo->nclusters              = 3U;
        Topo->clusters[0]            = ETmpl;
        Topo->clusters[0].cluster_id = 0U;
        Topo->clusters[0].ncores     = 4U;
        Topo->clusters[0].mpidr_base = BaseMpidr + 0ULL;

        Topo->clusters[1]            = PTmpl;
        Topo->clusters[1].cluster_id = 1U;
        Topo->clusters[1].ncores     = 4U;
        Topo->clusters[1].mpidr_base = BaseMpidr + 4ULL;

        Topo->clusters[2]            = PTmpl;
        Topo->clusters[2].cluster_id = 2U;
        Topo->clusters[2].ncores     = 4U;
        Topo->clusters[2].mpidr_base = BaseMpidr + 8ULL;
      } else if (CpuCount == 10U) {
        UINT32  ECores10;

        ECores10                     = (SocTarget == ASI_SOC_T8132) ? 6U : 4U;
        Topo->nclusters              = 2U;
        Topo->clusters[0]            = ETmpl;
        Topo->clusters[0].cluster_id = 0U;
        Topo->clusters[0].ncores     = ECores10;
        Topo->clusters[0].mpidr_base = BaseMpidr + 0ULL;

        Topo->clusters[1]            = PTmpl;
        Topo->clusters[1].cluster_id = 1U;
        Topo->clusters[1].ncores     = 10U - ECores10;
        Topo->clusters[1].mpidr_base = BaseMpidr + (UINT64)ECores10;
      } else if (CpuCount == 8U) {
        Topo->nclusters              = 2U;
        Topo->clusters[0]            = ETmpl;
        Topo->clusters[0].cluster_id = 0U;
        Topo->clusters[0].ncores     = 4U;
        Topo->clusters[0].mpidr_base = BaseMpidr + 0ULL;

        Topo->clusters[1]            = PTmpl;
        Topo->clusters[1].cluster_id = 1U;
        Topo->clusters[1].ncores     = 4U;
        Topo->clusters[1].mpidr_base = BaseMpidr + 4ULL;
      } else if (CpuCount >= 2U) {
        UINT32  ECores;

        ECores                       = CpuCount / 2U;
        Topo->nclusters              = 2U;
        Topo->clusters[0]            = ETmpl;
        Topo->clusters[0].cluster_id = 0U;
        Topo->clusters[0].ncores     = ECores;
        Topo->clusters[0].mpidr_base = BaseMpidr;

        Topo->clusters[1]            = PTmpl;
        Topo->clusters[1].cluster_id = 1U;
        Topo->clusters[1].ncores     = CpuCount - ECores;
        Topo->clusters[1].mpidr_base = BaseMpidr + ECores;
      } else {
        Topo->nclusters              = 1U;
        Topo->clusters[0]            = ETmpl;
        Topo->clusters[0].cluster_id = 0U;
        Topo->clusters[0].ncores     = 1U;
        Topo->clusters[0].mpidr_base = BaseMpidr;
      }
    }

    //
    // Match boot PE MPIDR_EL1 against expanded topology (clamped to actual Topo CPUs).
    //
    {
      asi_cpu_desc  Expanded[ASI_ACPI_MAX_CPUS];
      INT64         ExpandedCount;

      BootMpidr            = ArmReadMpidr () & 0xFF00FFFFFFULL;
      Topo->boot_cpu_index = 0U;
      ExpandedCount        = asi_topology_expand_cpus (Topo, Expanded, ASI_ACPI_MAX_CPUS);
      if (ExpandedCount > 0) {
        for (Idx = 0; Idx < (UINT32)ExpandedCount; Idx++) {
          if (Expanded[Idx].mpidr == BootMpidr) {
            Topo->boot_cpu_index = Idx;
            break;
          }
        }
      }
    }
  }

  //
  // 2. Dynamic GICv3 distributor / redistributor bases from FDT arm,gic-v3 or PCDs.
  //
  GicdBase = 0;
  GicrBase = 0;
  if (FdtBase != NULL) {
    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "arm,gic-v3");
    if (NodeOffset >= 0) {
      Prop = FdtGetProp (FdtBase, NodeOffset, "reg", &PropLen);
      if ((Prop != NULL) && (PropLen >= 32)) {
        GicdBase = ReadBe64 ((CONST UINT8 *)Prop + 0);
        GicrBase = ReadBe64 ((CONST UINT8 *)Prop + 16);
      }
    }
  }

  if (GicdBase == 0) {
    GicdBase = PcdGet64 (PcdGicDistributorBase);
  }

  if (GicrBase == 0) {
    GicrBase = PcdGet64 (PcdGicRedistributorsBase);
  }

  if (GicdBase != 0) {
    Topo->gicd_override = GicdBase;
  }

  if (GicrBase != 0) {
    Topo->gicr_override = GicrBase;
  }

  //
  // On QEMU virt with GICv3-ITS, omit GICv2m MSI frame unless FDT exposes arm,gic-v2m-frame.
  //
  if ((SocTarget == ASI_SOC_QEMU_VIRT) && (FdtBase != NULL) &&
      !FdtHasCompatible (FdtBase, "arm,gic-v2m-frame"))
  {
    Topo->msi_doorbell = 0ULL;
  }

  //
  // 3. Dynamic PSCI conduit from FDT /psci method ("smc" vs "hvc").
  //
  if (FdtBase != NULL) {
    NodeOffset = FdtSubnodeOffset (FdtBase, 0, "psci");
    if (NodeOffset >= 0) {
      Prop = FdtGetProp (FdtBase, NodeOffset, "method", &PropLen);
      if ((Prop != NULL) && (PropLen >= 4)) {
        if (CompareMem (Prop, "smc", 4) == 0) {
          asi_topology_set_psci_conduit (Topo, ASI_PSCI_SMC);
        } else if (CompareMem (Prop, "hvc", 4) == 0) {
          asi_topology_set_psci_conduit (Topo, ASI_PSCI_HVC);
        }
      }
    }
  }

  //
  // 4. Dynamic CRB fTPM 2.0 discovery from FDT (tpm@f4000000 or /asiwin/tpm).
  //
  {
    UINT64  TpmBase;

    TpmBase = 0;
    if (DetectFdtTpm (FdtBase, &TpmBase)) {
      Topo->tpm.present              = 1u;
      Topo->tpm.enabled              = 1u;
      Topo->tpm.base                 = TpmBase;
      Topo->tpm.size                 = ASI_TPM2_DEFAULT_SIZE;
      Topo->tpm.control_area_address = TpmBase + ASI_TPM2_CTRL_AREA_OFFSET;
      Topo->tpm.start_method         = ASI_TPM2_START_METHOD_CRB;
    } else {
      Topo->tpm.enabled = 0u;
    }
  }
}

STATIC
BOOLEAN
AsiAgxEl2HvcAvailable (
  VOID
  )
{
  UINT64  CurrentEl;
  UINT64  Pfr0;

  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (CurrentEl));
  if (((CurrentEl >> 2) & 3ULL) != 1ULL) {
    return FALSE;
  }

  __asm__ volatile ("mrs %0, ID_AA64PFR0_EL1" : "=r" (Pfr0));
  return (BOOLEAN)(((Pfr0 >> 8) & 0xFULL) != 0ULL);
}

STATIC
BOOLEAN
DiscoverFdtGuestMemory (
  IN  VOID    *FdtBase,
  OUT UINT64  *MemBaseOut,
  OUT UINT64  *MemSizeOut
  )
{
  INT32       NodeOffset;
  CONST VOID  *Prop;
  INT32       PropLen;
  UINT32      AddrCells;
  UINT32      SizeCells;
  UINT64      Base;
  UINT64      Size;

  if ((FdtBase == NULL) || (MemBaseOut == NULL) || (MemSizeOut == NULL)) {
    return FALSE;
  }

  AddrCells = 2U;
  SizeCells = 2U;
  Prop      = FdtGetProp (FdtBase, 0, "#address-cells", &PropLen);
  if ((Prop != NULL) && (PropLen == 4)) {
    AddrCells = SwapBytes32 (*(CONST UINT32 *)Prop);
  }

  Prop = FdtGetProp (FdtBase, 0, "#size-cells", &PropLen);
  if ((Prop != NULL) && (PropLen == 4)) {
    SizeCells = SwapBytes32 (*(CONST UINT32 *)Prop);
  }

  if ((AddrCells == 0U) || (AddrCells > 2U) || (SizeCells == 0U) || (SizeCells > 2U)) {
    return FALSE;
  }

  for (NodeOffset = FdtFirstSubnode (FdtBase, 0);
       NodeOffset >= 0;
       NodeOffset = FdtNextSubnode (FdtBase, NodeOffset))
  {
    CONST UINT32  *Cells;
    UINT32        NeedBytes;

    Prop = FdtGetProp (FdtBase, NodeOffset, "device_type", &PropLen);
    if ((Prop == NULL) || (PropLen < 7) || (CompareMem (Prop, "memory", 7) != 0)) {
      continue;
    }

    Prop      = FdtGetProp (FdtBase, NodeOffset, "reg", &PropLen);
    NeedBytes = (AddrCells + SizeCells) * (UINT32)sizeof (UINT32);
    if ((Prop == NULL) || ((UINT32)PropLen < NeedBytes)) {
      continue;
    }

    Cells = (CONST UINT32 *)Prop;
    if (AddrCells == 2U) {
      Base   = LShiftU64 ((UINT64)SwapBytes32 (Cells[0]), 32) | SwapBytes32 (Cells[1]);
      Cells += 2;
    } else {
      Base   = SwapBytes32 (Cells[0]);
      Cells += 1;
    }

    if (SizeCells == 2U) {
      Size = LShiftU64 ((UINT64)SwapBytes32 (Cells[0]), 32) | SwapBytes32 (Cells[1]);
    } else {
      Size = SwapBytes32 (Cells[0]);
    }

    if ((Base != 0ULL) && (Size != 0ULL) &&
        ((Base & (ASI_AGX_PAGE_SIZE - 1ULL)) == 0ULL) &&
        (Base <= MAX_UINT64 - Size))
    {
      *MemBaseOut = Base;
      *MemSizeOut = Size;
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
DiscoverAgxBootFramebuffer (
  IN  VOID    *FdtBase,
  OUT UINT64  *FbBaseOut,
  OUT UINT64  *FbSizeOut
  )
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  EFI_STATUS                    Status;
  UINT64                        Base;
  UINT64                        Size;

  if ((FbBaseOut == NULL) || (FbSizeOut == NULL)) {
    return FALSE;
  }

  *FbBaseOut = 0ULL;
  *FbSizeOut = 0ULL;

  Base = 0ULL;
  Size = 0ULL;

  //
  // Prefer live UEFI GOP protocol if already installed (AsiWinSimpleFbDxe).
  //
  Gop    = NULL;
  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  if (!EFI_ERROR (Status) && (Gop != NULL) && (Gop->Mode != NULL) &&
      (Gop->Mode->FrameBufferBase != 0ULL) && (Gop->Mode->FrameBufferSize != 0U))
  {
    Base = (UINT64)Gop->Mode->FrameBufferBase;
    Size = (UINT64)Gop->Mode->FrameBufferSize;
  } else if (FdtBase != NULL) {
    //
    // Fallback to FDT simple-framebuffer node when GOP has not dispatched yet.
    //
    INT32       NodeOffset;
    CONST VOID  *Prop;
    INT32       PropLen;
    UINT64      RegBase;
    UINT64      RegSize;
    UINT32      Height;
    UINT32      Stride;

    NodeOffset = FdtNodeOffsetByCompatible (FdtBase, -1, "simple-framebuffer");
    if (NodeOffset >= 0) {
      Prop    = FdtGetProp (FdtBase, NodeOffset, "reg", &PropLen);
      RegBase = 0ULL;
      RegSize = 0ULL;
      if ((Prop != NULL) && (PropLen == 16)) {
        RegBase = ReadBe64 ((CONST UINT8 *)Prop + 0);
        RegSize = ReadBe64 ((CONST UINT8 *)Prop + 8);
      } else if ((Prop != NULL) && (PropLen == 12)) {
        RegBase = ReadBe64 ((CONST UINT8 *)Prop + 0);
        RegSize = SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)((CONST UINT8 *)Prop + 8)));
      } else if ((Prop != NULL) && (PropLen == 8)) {
        RegBase = SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)((CONST UINT8 *)Prop + 0)));
        RegSize = SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)((CONST UINT8 *)Prop + 4)));
      }

      Height = 0U;
      Stride = 0U;
      Prop   = FdtGetProp (FdtBase, NodeOffset, "height", &PropLen);
      if ((Prop != NULL) && (PropLen == 4)) {
        Height = SwapBytes32 (*(CONST UINT32 *)Prop);
      }

      Prop = FdtGetProp (FdtBase, NodeOffset, "stride", &PropLen);
      if ((Prop != NULL) && (PropLen == 4)) {
        Stride = SwapBytes32 (*(CONST UINT32 *)Prop);
      }

      if ((RegBase != 0ULL) && (Height != 0U) && (Stride != 0U)) {
        UINT64  NeedBytes;

        NeedBytes = (UINT64)Stride * (UINT64)Height;
        if ((RegSize >= NeedBytes) && (NeedBytes != 0ULL)) {
          Base = RegBase;
          Size = NeedBytes;
        }
      }
    }
  }

  if ((Base == 0ULL) || (Size == 0ULL) ||
      ((Base & (ASI_AGX_PAGE_SIZE - 1ULL)) != 0ULL) ||
      (Size > MAX_UINT64 - (ASI_AGX_PAGE_SIZE - 1ULL)))
  {
    return FALSE;
  }

  Size = ALIGN_VALUE (Size, ASI_AGX_PAGE_SIZE);
  if (Base > MAX_UINT64 - Size) {
    return FALSE;
  }

  *FbBaseOut = Base;
  *FbSizeOut = Size;
  return TRUE;
}

STATIC
BOOLEAN
IsRangeCoveredByReservedMemory (
  IN UINT64  Base,
  IN UINT64  Size
  )
{
  EFI_STATUS             Status;
  UINTN                  MapSize;
  UINTN                  MapKey;
  UINTN                  DescSize;
  UINT32                 DescVer;
  EFI_MEMORY_DESCRIPTOR  *MemMap;
  UINT64                 Cursor;
  UINT64                 End;
  BOOLEAN                Progressed;

  if ((Size == 0ULL) || (Base > MAX_UINT64 - Size)) {
    return FALSE;
  }

  MapSize = 0;
  Status  = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVer);
  if ((Status != EFI_BUFFER_TOO_SMALL) || (DescSize == 0)) {
    return FALSE;
  }

  MapSize += 4U * DescSize;
  MemMap   = AllocatePool (MapSize);
  if (MemMap == NULL) {
    return FALSE;
  }

  Status = gBS->GetMemoryMap (&MapSize, MemMap, &MapKey, &DescSize, &DescVer);
  if (EFI_ERROR (Status)) {
    FreePool (MemMap);
    return FALSE;
  }

  Cursor = Base;
  End    = Base + Size;
  while (Cursor < End) {
    UINTN  Off;

    Progressed = FALSE;
    for (Off = 0; Off + DescSize <= MapSize; Off += DescSize) {
      EFI_MEMORY_DESCRIPTOR  *Desc;
      UINT64                 DStart;
      UINT64                 DSize;
      UINT64                 DEnd;

      Desc = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)MemMap + Off);
      if (Desc->Type != EfiReservedMemoryType) {
        continue;
      }

      DStart = Desc->PhysicalStart;
      DSize  = Desc->NumberOfPages * EFI_PAGE_SIZE;
      if ((DSize == 0ULL) || (DStart > MAX_UINT64 - DSize)) {
        continue;
      }

      DEnd = DStart + DSize;
      if ((DStart <= Cursor) && (DEnd > Cursor)) {
        Cursor     = (DEnd < End) ? DEnd : End;
        Progressed = TRUE;
        break;
      }
    }

    if (!Progressed) {
      FreePool (MemMap);
      return FALSE;
    }
  }

  FreePool (MemMap);
  return TRUE;
}

STATIC
EFI_STATUS
ReserveAgxDramRangeAsWb (
  IN UINT64                 Base,
  IN UINT64                 Size,
  IN EFI_CPU_ARCH_PROTOCOL  *Cpu
  )
{
  EFI_STATUS                       Status;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Gcd;
  UINT64                           Cursor;
  UINT64                           End;

  if ((Base == 0ULL) || (Size == 0ULL) ||
      (((Base | Size) & (ASI_AGX_PAGE_SIZE - 1ULL)) != 0ULL) ||
      (Base > MAX_UINT64 - Size))
  {
    return EFI_INVALID_PARAMETER;
  }

  Cursor = Base;
  End    = Base + Size;
  while (Cursor < End) {
    UINT64                GcdEnd;
    UINT64                ChunkEnd;
    UINT64                ChunkSize;
    EFI_PHYSICAL_ADDRESS  Addr;

    Status = gDS->GetMemorySpaceDescriptor (Cursor, &Gcd);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    if ((Gcd.Length == 0ULL) || (Gcd.BaseAddress > MAX_UINT64 - Gcd.Length)) {
      GcdEnd = End;
    } else {
      GcdEnd = Gcd.BaseAddress + Gcd.Length;
    }

    ChunkEnd  = (GcdEnd < End) ? GcdEnd : End;
    ChunkSize = ChunkEnd - Cursor;
    if ((ChunkSize == 0ULL) || ((ChunkSize & EFI_PAGE_MASK) != 0ULL)) {
      return EFI_DEVICE_ERROR;
    }

    if (Gcd.GcdMemoryType == EfiGcdMemoryTypeNonExistent) {
      //
      // Use EfiGcdMemoryTypeReserved directly so 16 KiB-aligned Apple GPU
      // carveouts above guest RAM (e.g. 0xBDE544000, 0xBFFF78000) are exported
      // as EfiReservedMemoryType (WB) in GetMemoryMap() without hitting AArch64
      // AllocatePages(EfiReservedMemoryType) 64 KiB runtime alignment checks.
      //
      Status = gDS->AddMemorySpace (
                      EfiGcdMemoryTypeReserved,
                      Cursor,
                      ChunkSize,
                      EFI_MEMORY_WB
                      );
      if (EFI_ERROR (Status)) {
        return Status;
      }

      Status = gDS->SetMemorySpaceAttributes (Cursor, ChunkSize, EFI_MEMORY_WB);
      if (EFI_ERROR (Status)) {
        gDS->RemoveMemorySpace (Cursor, ChunkSize);
        return Status;
      }

      if (Cpu != NULL) {
        (VOID)Cpu->SetMemoryAttributes (Cpu, Cursor, ChunkSize, EFI_MEMORY_WB | EFI_MEMORY_XP);
      }
    } else if (Gcd.GcdMemoryType == EfiGcdMemoryTypeSystemMemory) {
      UINT64  EnvStart;
      UINT64  EnvEnd;

      EnvStart = Cursor & ~((UINT64)SIZE_64KB - 1ULL);
      EnvEnd   = ALIGN_VALUE (ChunkEnd, (UINT64)SIZE_64KB);
      Addr     = EnvStart;
      Status   = gBS->AllocatePages (
                        AllocateAddress,
                        EfiReservedMemoryType,
                        EFI_SIZE_TO_PAGES (EnvEnd - EnvStart),
                        &Addr
                        );
      if (EFI_ERROR (Status)) {
        if (!IsRangeCoveredByReservedMemory (Cursor, ChunkSize)) {
          return Status;
        }
      }
    } else if (Gcd.GcdMemoryType == EfiGcdMemoryTypeReserved) {
      if (Cpu != NULL) {
        (VOID)Cpu->SetMemoryAttributes (Cpu, Cursor, ChunkSize, EFI_MEMORY_WB | EFI_MEMORY_XP);
      }
    } else {
      return EFI_ACCESS_DENIED;
    }

    Cursor = ChunkEnd;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
AllocateAgbpBackingPool (
  IN  UINT64                      GuestMemBase,
  IN  UINT64                      GuestMemEnd,
  IN  CONST asi_agx_phys_range_t  *ForbiddenRanges,
  IN  UINTN                       ForbiddenCount,
  OUT UINT64                      *AgbpBaseOut
  )
{
  EFI_STATUS             Status;
  UINTN                  MapSize;
  UINTN                  MapKey;
  UINTN                  DescSize;
  UINT32                 DescVer;
  EFI_MEMORY_DESCRIPTOR  *MemMap;
  asi_agx_phys_range_t   *ConvRanges;
  UINTN                  MaxDescs;
  UINTN                  ConvCount;
  UINTN                  Off;
  uint64_t               SelectedBase;
  EFI_PHYSICAL_ADDRESS   Addr;
  int                    Rc;

  if ((AgbpBaseOut == NULL) || (GuestMemEnd <= GuestMemBase)) {
    return EFI_INVALID_PARAMETER;
  }

  MapSize = 0;
  Status  = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVer);
  if ((Status != EFI_BUFFER_TOO_SMALL) || (DescSize == 0)) {
    return EFI_OUT_OF_RESOURCES;
  }

  MapSize += 4U * DescSize;
  MemMap   = AllocatePool (MapSize);
  if (MemMap == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBS->GetMemoryMap (&MapSize, MemMap, &MapKey, &DescSize, &DescVer);
  if (EFI_ERROR (Status)) {
    FreePool (MemMap);
    return Status;
  }

  MaxDescs   = MapSize / DescSize;
  ConvRanges = AllocatePool (MaxDescs * sizeof (asi_agx_phys_range_t));
  if (ConvRanges == NULL) {
    FreePool (MemMap);
    return EFI_OUT_OF_RESOURCES;
  }

  ConvCount = 0;
  for (Off = 0; Off + DescSize <= MapSize; Off += DescSize) {
    EFI_MEMORY_DESCRIPTOR  *Desc;
    UINT64                 DStart;
    UINT64                 DSize;
    UINT64                 DEnd;
    UINT64                 ClampedStart;
    UINT64                 ClampedEnd;

    Desc = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)MemMap + Off);
    if (Desc->Type != EfiConventionalMemory) {
      continue;
    }

    DStart = Desc->PhysicalStart;
    DSize  = Desc->NumberOfPages * EFI_PAGE_SIZE;
    if ((DSize == 0ULL) || (DStart > MAX_UINT64 - DSize)) {
      continue;
    }

    DEnd         = DStart + DSize;
    ClampedStart = (DStart > GuestMemBase) ? DStart : GuestMemBase;
    ClampedEnd   = (DEnd < GuestMemEnd) ? DEnd : GuestMemEnd;
    //
    // Clamp inward to 64 KiB boundaries so the 64 KiB-aligned AArch64
    // EfiReservedMemoryType envelope around SelectedBase (+0xC000 -> data_base
    // 64 KiB-aligned) always fits strictly inside EfiConventionalMemory.
    //
    ClampedStart = ALIGN_VALUE (ClampedStart, (UINT64)SIZE_64KB);
    ClampedEnd   = ClampedEnd & ~((UINT64)SIZE_64KB - 1ULL);
    if (ClampedEnd > ClampedStart) {
      ConvRanges[ConvCount].base   = ClampedStart;
      ConvRanges[ConvCount].length = ClampedEnd - ClampedStart;
      ConvCount++;
    }
  }

  SelectedBase = 0ULL;
  Rc           = asi_agx_select_agbp_base (
                   ConvRanges,
                   ConvCount,
                   ForbiddenRanges,
                   ForbiddenCount,
                   GuestMemBase,
                   &SelectedBase
                   );

  FreePool (ConvRanges);
  FreePool (MemMap);

  if (Rc != ASI_AGX_WDDM_OK) {
    return EFI_OUT_OF_RESOURCES;
  }

  {
    UINT64  EnvBase;
    UINT64  EnvEnd;

    EnvBase = SelectedBase & ~((UINT64)SIZE_64KB - 1ULL);
    EnvEnd  = ALIGN_VALUE (SelectedBase + ASI_AGBP_V1_RESERVATION_SIZE, (UINT64)SIZE_64KB);
    Addr    = EnvBase;
    Status  = gBS->AllocatePages (
                     AllocateAddress,
                     EfiReservedMemoryType,
                     EFI_SIZE_TO_PAGES (EnvEnd - EnvBase),
                     &Addr
                     );
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  *AgbpBaseOut = SelectedBase;
  return EFI_SUCCESS;
}

typedef struct {
  BOOLEAN               Active;
  BOOLEAN               IsG16;
  UINT32                ChipId;
  UINT32                DsdtChipId;
  UINT8                 *SsdtBuf;
  UINTN                 SsdtLen;
  UINT64                AgbpBase;
  UINT32                AgbpCrc32;
  UINT32                GfxAscGsiv;
  BOOLEAN               HasBootFb;
  UINT64                BootFbBase;
  UINT64                BootFbSize;
  UINT32                G16MemCount;
  BOOLEAN               HasSharedRo;
  UINT64                SharedL2Base;
  UINT64                SharedL2Size;
  UINT32                HwCoreMask;
  UINT32                ActiveCores;
} ASI_AGX_WDDM_RESULT;

STATIC
BOOLEAN
PrepareT8112AgxWddm (
  IN  VOID                 *FdtBase,
  OUT ASI_AGX_WDDM_RESULT  *Result
  )
{
  ARM_HVC_ARGS               Hvc;
  UINT64                     InfoPa;
  UINT64                     InfoSize;
  UINT32                     InfoChipId;
  UINT32                     InfoFlags;
  asi_agx_carveout_desc_t    HvcCarveouts[ASI_AGX_CARVEOUT_COUNT];
  asi_agx_handoff_info_v1_t  InfoCopy;
  EFI_CPU_ARCH_PROTOCOL      *Cpu;
  EFI_STATUS                 Status;
  UINT32                     Idx;
  UINT64                     GuestMemBase;
  UINT64                     GuestMemSize;
  UINT64                     GuestMemEnd;
  UINT64                     PhysMemTop;
  UINT64                     FbBase;
  UINT64                     FbSize;
  BOOLEAN                    HaveFb;
  asi_agx_phys_range_t       Forbidden[ASI_AGX_CARVEOUT_COUNT + 2];
  UINTN                      ForbiddenCount;
  UINT64                     AgbpBase;
  asi_agbp_v1_header_t       AgbpHdr;
  asi_agx_wddm_ssdt_cfg_t    SsdtCfg;
  UINT8                      *SsdtBuf;
  INT64                      SsdtLen;
  int                        Rc;

  ZeroMem (Result, sizeof (*Result));

  if (!AsiAgxEl2HvcAvailable ()) {
    return FALSE;
  }

  //
  // Query EL2 HV_WIN_HVC_AGX_INFO (0xC6000034) subfunction 0 (HEADER).
  // Default boots without HV_WIN_FLAG_AGX_WDDM return NOT_READY (-1), so
  // AppleAgx 1.0.0.10 KMDOD boots remain 100% untouched.
  //
  ZeroMem (&Hvc, sizeof (Hvc));
  Hvc.Arg0 = ASI_HV_WIN_HVC_AGX_INFO;
  Hvc.Arg1 = ASI_HV_WIN_AGX_INFO_SUB_HEADER;
  ArmCallHvc (&Hvc);
  if (Hvc.Arg0 != ASI_HV_WIN_AGX_STATUS_OK) {
    return FALSE;
  }

  InfoPa     = (UINT64)Hvc.Arg1;
  InfoSize   = (UINT64)Hvc.Arg2;
  InfoChipId = (UINT32)(RShiftU64 ((UINT64)Hvc.Arg3, 32));
  InfoFlags  = (UINT32)((UINT64)Hvc.Arg3 & 0xFFFFFFFFULL);

  if ((InfoPa == 0ULL) ||
      ((InfoPa & (ASI_AGX_PAGE_SIZE - 1ULL)) != 0ULL) ||
      (InfoSize != ASI_AGX_INFO_SIZE) ||
      (InfoChipId != ASI_AGX_T8112_CHIP_ID) ||
      ((InfoFlags & (ASI_AGX_INFO_FLAG_INITDATA_READY | ASI_AGX_INFO_FLAG_CARVEOUTS_WB)) !=
       (ASI_AGX_INFO_FLAG_INITDATA_READY | ASI_AGX_INFO_FLAG_CARVEOUTS_WB)))
  {
    AcpiPrintLine (
      "[ASIWIN-ACPI] ERROR: AGX_WDDM HVC header invalid (pa=0x%lx sz=%lu chip=0x%x flags=0x%x)\r\n",
      InfoPa,
      InfoSize,
      InfoChipId,
      InfoFlags
      );
    return FALSE;
  }

  //
  // Query all 6 live EL2 GPU DRAM carveouts via subfunction 1 (CARVEOUT).
  //
  ZeroMem (HvcCarveouts, sizeof (HvcCarveouts));
  for (Idx = 0U; Idx < ASI_AGX_CARVEOUT_COUNT; Idx++) {
    ZeroMem (&Hvc, sizeof (Hvc));
    Hvc.Arg0 = ASI_HV_WIN_HVC_AGX_INFO;
    Hvc.Arg1 = ASI_HV_WIN_AGX_INFO_SUB_CARVEOUT;
    Hvc.Arg2 = Idx;
    ArmCallHvc (&Hvc);
    if (Hvc.Arg0 != ASI_HV_WIN_AGX_STATUS_OK) {
      AcpiPrintLine ("[ASIWIN-ACPI] ERROR: AGX_WDDM HVC carveout[%u] failed (rc=0x%lx)\r\n", Idx, (UINT64)Hvc.Arg0);
      return FALSE;
    }

    HvcCarveouts[Idx].phys_base    = (UINT64)Hvc.Arg1;
    HvcCarveouts[Idx].map_size     = (UINT64)Hvc.Arg2;
    HvcCarveouts[Idx].payload_size = (UINT32)(RShiftU64 ((UINT64)Hvc.Arg3, 32));
    HvcCarveouts[Idx].flags        = (UINT32)((UINT64)Hvc.Arg3 & 0xFFFFFFFFULL);
  }

  Rc = asi_agx_validate_carveouts (HvcCarveouts);
  if (Rc != ASI_AGX_WDDM_OK) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: AGX_WDDM carveouts validation failed (rc=%d)\r\n", Rc);
    return FALSE;
  }

  Cpu = NULL;
  (VOID)gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);

  //
  // Reserve the "AGG1" EL2 metadata info page and all 6 GPU DRAM carveouts as
  // EfiReservedMemoryType (Normal-WB) so Stage-1 can safely read InfoPa and
  // Windows MmGetPhysicalMemoryRanges() excludes every GPU DRAM region.
  //
  Status = ReserveAgxDramRangeAsWb (InfoPa, ASI_AGX_PAGE_SIZE, Cpu);
  if (EFI_ERROR (Status)) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: Failed to reserve AGX info page 0x%lx: %r\r\n", InfoPa, Status);
    return FALSE;
  }

  for (Idx = 0U; Idx < ASI_AGX_CARVEOUT_COUNT; Idx++) {
    Status = ReserveAgxDramRangeAsWb (
               HvcCarveouts[Idx].phys_base,
               HvcCarveouts[Idx].map_size,
               Cpu
               );
    if (EFI_ERROR (Status)) {
      AcpiPrintLine (
        "[ASIWIN-ACPI] ERROR: Failed to reserve AGX carveout[%u] 0x%lx+0x%lx: %r\r\n",
        Idx,
        HvcCarveouts[Idx].phys_base,
        HvcCarveouts[Idx].map_size,
        Status
        );
      return FALSE;
    }
  }

  //
  // Read & validate the 400-byte "AGG1" metadata page and cross-check carveouts.
  //
  InvalidateDataCacheRange ((VOID *)(UINTN)InfoPa, ASI_AGX_INFO_SIZE);
  CopyMem (&InfoCopy, (CONST VOID *)(UINTN)InfoPa, sizeof (InfoCopy));
  Rc = asi_agx_validate_handoff_info (&InfoCopy);
  if (Rc != ASI_AGX_WDDM_OK) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: AGG1 info page @ 0x%lx failed validation (rc=%d)\r\n", InfoPa, Rc);
    return FALSE;
  }

  if (CompareMem (InfoCopy.carveouts, HvcCarveouts, sizeof (HvcCarveouts)) != 0) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: AGG1 info page carveouts diverge from HVC replies\r\n");
    return FALSE;
  }

  if ((InfoCopy.ps_gfx_pa != 0ULL) &&
      ((InfoCopy.ps_gfx_pa & ~(ASI_AGX_PAGE_SIZE - 1ULL)) != ASI_AGX_T8112_PMGR_BASE))
  {
    AcpiPrintLine (
      "[ASIWIN-ACPI] ERROR: Unexpected T8112 ps_gfx_pa 0x%lx (expected page 0x%lx)\r\n",
      InfoCopy.ps_gfx_pa,
      ASI_AGX_T8112_PMGR_BASE
      );
    return FALSE;
  }

  GuestMemBase = 0ULL;
  GuestMemSize = 0ULL;
  if (!DiscoverFdtGuestMemory (FdtBase, &GuestMemBase, &GuestMemSize)) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: Could not discover FDT /memory for AGBP pool\r\n");
    return FALSE;
  }

  GuestMemEnd = GuestMemBase + GuestMemSize;

  //
  // Discover optional UEFI GOP BootFB ownership window ([10]) and reject it
  // gracefully if it overlaps any fixed/dynamic resource [0..8].
  //
  FbBase = 0ULL;
  FbSize = 0ULL;
  HaveFb = DiscoverAgxBootFramebuffer (FdtBase, &FbBase, &FbSize);
  if (HaveFb) {
    if (asi_agx_ranges_overlap (FbBase, FbSize, ASI_AGX_T8112_ASC_BASE, ASI_AGX_T8112_ASC_SIZE) ||
        asi_agx_ranges_overlap (FbBase, FbSize, ASI_AGX_T8112_SGX_BASE, ASI_AGX_T8112_SGX_SIZE) ||
        asi_agx_ranges_overlap (FbBase, FbSize, ASI_AGX_T8112_PMGR_BASE, ASI_AGX_T8112_PMGR_SIZE))
    {
      HaveFb = FALSE;
    }

    for (Idx = 0U; HaveFb && (Idx < ASI_AGX_CARVEOUT_COUNT); Idx++) {
      if (asi_agx_ranges_overlap (
            FbBase,
            FbSize,
            InfoCopy.carveouts[Idx].phys_base,
            InfoCopy.carveouts[Idx].map_size
            ))
      {
        HaveFb = FALSE;
      }
    }
  }

  //
  // Build forbidden list so AGBP never overlaps any EL2 carveout, info page, or BootFB.
  //
  ForbiddenCount = 0;
  for (Idx = 0U; Idx < ASI_AGX_CARVEOUT_COUNT; Idx++) {
    Forbidden[ForbiddenCount].base   = InfoCopy.carveouts[Idx].phys_base;
    Forbidden[ForbiddenCount].length = InfoCopy.carveouts[Idx].map_size;
    ForbiddenCount++;
  }

  Forbidden[ForbiddenCount].base   = InfoPa;
  Forbidden[ForbiddenCount].length = ASI_AGX_PAGE_SIZE;
  ForbiddenCount++;
  if (HaveFb) {
    Forbidden[ForbiddenCount].base   = FbBase;
    Forbidden[ForbiddenCount].length = FbSize;
    ForbiddenCount++;
  }

  //
  // Reserve the 0x40004000-byte (16 KiB header + 1 GiB data) AGBP backing pool
  // at the highest available 16 KiB-aligned region of guest DRAM.
  //
  AgbpBase = 0ULL;
  Status   = AllocateAgbpBackingPool (
               GuestMemBase,
               GuestMemEnd,
               Forbidden,
               ForbiddenCount,
               &AgbpBase
               );
  if (EFI_ERROR (Status)) {
    AcpiPrintLine (
      "[ASIWIN-ACPI] ERROR: Failed to reserve 0x%lx-byte AGBP pool in guest RAM [0x%lx..0x%lx): %r\r\n",
      ASI_AGBP_V1_RESERVATION_SIZE,
      GuestMemBase,
      GuestMemEnd,
      Status
      );
    return FALSE;
  }

  //
  // Compute physical_memory_top >= original_guest_top (AgbpBase + 0x40004000).
  //
  PhysMemTop = GuestMemEnd;
  for (Idx = 0U; Idx < ASI_AGX_CARVEOUT_COUNT; Idx++) {
    UINT64  CEnd = InfoCopy.carveouts[Idx].phys_base + InfoCopy.carveouts[Idx].map_size;
    if (CEnd > PhysMemTop) {
      PhysMemTop = CEnd;
    }
  }

  if (InfoPa + ASI_AGX_PAGE_SIZE > PhysMemTop) {
    PhysMemTop = InfoPa + ASI_AGX_PAGE_SIZE;
  }

  if (HaveFb && (FbBase + FbSize > PhysMemTop)) {
    PhysMemTop = FbBase + FbSize;
  }

  //
  // Zero [0..16383], seal the 128-byte AGBP v1 header with IEEE 802.3 CRC32,
  // and flush DC CVAC to Point of Coherency.
  //
  ZeroMem (&AgbpHdr, sizeof (AgbpHdr));
  Rc = asi_agx_build_agbp_header_page (
         (VOID *)(UINTN)AgbpBase,
         (size_t)ASI_AGBP_V1_HEADER_SIZE,
         AgbpBase,
         GuestMemBase,
         PhysMemTop,
         &AgbpHdr
         );
  if (Rc != ASI_AGX_WDDM_OK) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: Failed to seal AGBP v1 header (rc=%d)\r\n", Rc);
    gBS->FreePages (AgbpBase, EFI_SIZE_TO_PAGES (ASI_AGBP_V1_RESERVATION_SIZE));
    return FALSE;
  }

  WriteBackDataCacheRange ((VOID *)(UINTN)AgbpBase, (UINTN)ASI_AGBP_V1_HEADER_SIZE);
  ArmDataSynchronizationBarrier ();

  //
  // Build dynamic ACPI 6.5 SSDT ("T8112AGX") defining \_SB.AGX0 (_HID = "APG28112").
  //
  ZeroMem (&SsdtCfg, sizeof (SsdtCfg));
  CopyMem (SsdtCfg.carveouts, InfoCopy.carveouts, sizeof (SsdtCfg.carveouts));
  SsdtCfg.agbp_base    = AgbpBase;
  SsdtCfg.agbp_size    = ASI_AGBP_V1_RESERVATION_SIZE;
  SsdtCfg.boot_fb_base = HaveFb ? FbBase : 0ULL;
  SsdtCfg.boot_fb_size = HaveFb ? FbSize : 0ULL;
  SsdtCfg.gfx_asc_gsiv = InfoCopy.gfx_asc_spi;

  SsdtBuf = AllocateZeroPool (ASI_AGX_WDDM_SSDT_CAP);
  if (SsdtBuf == NULL) {
    gBS->FreePages (AgbpBase, EFI_SIZE_TO_PAGES (ASI_AGBP_V1_RESERVATION_SIZE));
    return FALSE;
  }

  SsdtLen = asi_agx_build_wddm_ssdt (SsdtBuf, ASI_AGX_WDDM_SSDT_CAP, &SsdtCfg);
  if (SsdtLen <= 0) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: Failed to build T8112AGX SSDT AML (rc=%ld)\r\n", SsdtLen);
    FreePool (SsdtBuf);
    gBS->FreePages (AgbpBase, EFI_SIZE_TO_PAGES (ASI_AGBP_V1_RESERVATION_SIZE));
    return FALSE;
  }

  Result->Active      = TRUE;
  Result->IsG16       = FALSE;
  Result->ChipId      = ASI_AGX_T8112_CHIP_ID;
  Result->DsdtChipId  = ASI_AGX_T8112_CHIP_ID;
  Result->SsdtBuf     = SsdtBuf;
  Result->SsdtLen     = (UINTN)SsdtLen;
  Result->AgbpBase    = AgbpBase;
  Result->AgbpCrc32   = AgbpHdr.header_crc32;
  Result->GfxAscGsiv  = SsdtCfg.gfx_asc_gsiv;
  Result->HasBootFb   = HaveFb;
  Result->BootFbBase  = FbBase;
  Result->BootFbSize  = FbSize;
  Result->HwCoreMask  = InfoCopy.hw_core_mask;
  Result->ActiveCores = InfoCopy.active_cores;
  return TRUE;
}

STATIC
BOOLEAN
PrepareG16AgxWddm (
  IN  UINT32               SocTarget,
  OUT ASI_AGX_WDDM_RESULT  *Result
  )
{
  STATIC CONST UINT32          kRequiredFlags = ASI_AGX_INFO_FLAG_INITDATA_READY |
                                                ASI_AGX_INFO_FLAG_CARVEOUTS_WB |
                                                ASI_AGX_INFO_FLAG_G16_UAT42 |
                                                ASI_AGX_INFO_FLAG_G16_ASC_V6;
  ARM_HVC_ARGS                 Hvc;
  UINT64                       InfoPa;
  UINT64                       InfoSize;
  UINT32                       InfoChipId;
  UINT32                       InfoFlags;
  UINT32                       DsdtChipId;
  asi_agx_carveout_desc_t      HvcCarveouts[ASI_AGX_CARVEOUT_COUNT];
  UINT64                       SharedL2Base;
  UINT64                       SharedL2Size;
  UINT64                       ExtPa;
  UINT64                       ExtSize;
  UINT32                       ExtGpuGen;
  UINT32                       ExtCrc32;
  asi_agx_handoff_info_v1_t    InfoCopy;
  asi_agx_g16_ext_v1_t         ExtCopy;
  EFI_CPU_ARCH_PROTOCOL        *Cpu;
  EFI_STATUS                   Status;
  UINT32                       Idx;
  asi_agx_g16_wddm_ssdt_cfg_t  SsdtCfg;
  UINT8                        *SsdtBuf;
  INT64                        SsdtLen;
  BOOLEAN                      HasSharedRo;
  int                          Rc;

  ZeroMem (Result, sizeof (*Result));

  if (!AsiAgxEl2HvcAvailable ()) {
    return FALSE;
  }

  //
  // Query EL2 HV_WIN_HVC_AGX_INFO (0xC6000034) subfunction 0 (HEADER).
  // Default boots without HV_WIN_FLAG_AGX_WDDM return NOT_READY (-1), so
  // non-WDDM M4 boots remain 100% untouched.
  //
  ZeroMem (&Hvc, sizeof (Hvc));
  Hvc.Arg0 = ASI_HV_WIN_HVC_AGX_INFO;
  Hvc.Arg1 = ASI_HV_WIN_AGX_INFO_SUB_HEADER;
  ArmCallHvc (&Hvc);
  if (Hvc.Arg0 != ASI_HV_WIN_AGX_STATUS_OK) {
    return FALSE;
  }

  InfoPa     = (UINT64)Hvc.Arg1;
  InfoSize   = (UINT64)Hvc.Arg2;
  InfoChipId = (UINT32)(RShiftU64 ((UINT64)Hvc.Arg3, 32));
  InfoFlags  = (UINT32)((UINT64)Hvc.Arg3 & 0xFFFFFFFFULL);

  if (SocTarget == ASI_SOC_T8132) {
    DsdtChipId = ASI_AGX_T8132_CHIP_ID;
    if (InfoChipId != ASI_AGX_T8132_CHIP_ID) {
      AcpiPrintLine ("[ASIWIN-ACPI] ERROR: G16 AGX_WDDM chip_id=0x%x mismatch for T8132 UEFI\r\n", InfoChipId);
      return FALSE;
    }
  } else if (SocTarget == ASI_SOC_T6041) {
    DsdtChipId = ASI_AGX_T6041_CHIP_ID;
    if ((InfoChipId != ASI_AGX_T6041_CHIP_ID) && (InfoChipId != ASI_AGX_T6040_CHIP_ID)) {
      AcpiPrintLine ("[ASIWIN-ACPI] ERROR: G16 AGX_WDDM chip_id=0x%x mismatch for T604x UEFI\r\n", InfoChipId);
      return FALSE;
    }
  } else {
    return FALSE;
  }

  if ((InfoPa == 0ULL) ||
      ((InfoPa & (ASI_AGX_PAGE_SIZE - 1ULL)) != 0ULL) ||
      (InfoPa < ASI_AGX_M4_MIN_DRAM_PA) ||
      (InfoPa > ASI_AGX_M4_PA_LIMIT - ASI_AGX_PAGE_SIZE) ||
      (InfoSize != ASI_AGX_INFO_SIZE) ||
      ((InfoFlags & kRequiredFlags) != kRequiredFlags))
  {
    AcpiPrintLine (
      "[ASIWIN-ACPI] ERROR: G16 AGX_WDDM HVC header invalid (pa=0x%lx sz=%lu chip=0x%x flags=0x%x)\r\n",
      InfoPa,
      InfoSize,
      InfoChipId,
      InfoFlags
      );
    return FALSE;
  }

  //
  // Query all 6 carveout descriptors via subfunction 1 (CARVEOUT):
  //   [0]=ttbs, [1]=pagetables, [2]=handoff, [3]=__TEXT, [4]=__DATA, [5]=__DATA_SHARED_RO (opt).
  //
  ZeroMem (HvcCarveouts, sizeof (HvcCarveouts));
  for (Idx = 0U; Idx < ASI_AGX_CARVEOUT_COUNT; Idx++) {
    ZeroMem (&Hvc, sizeof (Hvc));
    Hvc.Arg0 = ASI_HV_WIN_HVC_AGX_INFO;
    Hvc.Arg1 = ASI_HV_WIN_AGX_INFO_SUB_CARVEOUT;
    Hvc.Arg2 = Idx;
    ArmCallHvc (&Hvc);
    if (Hvc.Arg0 != ASI_HV_WIN_AGX_STATUS_OK) {
      AcpiPrintLine ("[ASIWIN-ACPI] ERROR: G16 AGX_WDDM HVC carveout[%u] failed (rc=0x%lx)\r\n", Idx, (UINT64)Hvc.Arg0);
      return FALSE;
    }

    HvcCarveouts[Idx].phys_base    = (UINT64)Hvc.Arg1;
    HvcCarveouts[Idx].map_size     = (UINT64)Hvc.Arg2;
    HvcCarveouts[Idx].payload_size = (UINT32)(RShiftU64 ((UINT64)Hvc.Arg3, 32));
    HvcCarveouts[Idx].flags        = (UINT32)((UINT64)Hvc.Arg3 & 0xFFFFFFFFULL);
  }

  //
  // Query M4 G16 extension via subfunction 2:
  //   arg=0 -> shared_l2 (4th UAT carveout) PA/size
  //   arg=2 -> "AG16" 128-byte extension descriptor PA/size/CRC32
  //
  ZeroMem (&Hvc, sizeof (Hvc));
  Hvc.Arg0 = ASI_HV_WIN_HVC_AGX_INFO;
  Hvc.Arg1 = ASI_HV_WIN_AGX_INFO_SUB_G16_EXT;
  Hvc.Arg2 = ASI_HV_WIN_AGX_G16_EXT_ARG_L2;
  ArmCallHvc (&Hvc);
  if (Hvc.Arg0 != ASI_HV_WIN_AGX_STATUS_OK) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: G16 AGX_WDDM HVC sub=2 arg=0 (shared_l2) failed (rc=0x%lx)\r\n", (UINT64)Hvc.Arg0);
    return FALSE;
  }

  SharedL2Base = (UINT64)Hvc.Arg1;
  SharedL2Size = (UINT64)Hvc.Arg2;

  ZeroMem (&Hvc, sizeof (Hvc));
  Hvc.Arg0 = ASI_HV_WIN_HVC_AGX_INFO;
  Hvc.Arg1 = ASI_HV_WIN_AGX_INFO_SUB_G16_EXT;
  Hvc.Arg2 = ASI_HV_WIN_AGX_G16_EXT_ARG_DESC;
  ArmCallHvc (&Hvc);
  if (Hvc.Arg0 != ASI_HV_WIN_AGX_STATUS_OK) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: G16 AGX_WDDM HVC sub=2 arg=2 (AG16 ext) failed (rc=0x%lx)\r\n", (UINT64)Hvc.Arg0);
    return FALSE;
  }

  ExtPa     = (UINT64)Hvc.Arg1;
  ExtSize   = (UINT64)Hvc.Arg2;
  ExtGpuGen = (UINT32)(RShiftU64 ((UINT64)Hvc.Arg3, 32));
  ExtCrc32  = (UINT32)((UINT64)Hvc.Arg3 & 0xFFFFFFFFULL);

  if ((ExtPa != InfoPa + ASI_AGX_G16_EXT_OFFSET) ||
      (ExtSize != ASI_AGX_G16_EXT_SIZE) ||
      (ExtGpuGen != ASI_AGX_M4_GPU_GEN))
  {
    AcpiPrintLine (
      "[ASIWIN-ACPI] ERROR: G16 AGX_WDDM ext descriptor invalid (pa=0x%lx sz=%lu gen=%u)\r\n",
      ExtPa,
      ExtSize,
      ExtGpuGen
      );
    return FALSE;
  }

  Rc = asi_agx_validate_g16_carveouts (HvcCarveouts, SharedL2Base, SharedL2Size);
  if (Rc != ASI_AGX_WDDM_OK) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: G16 AGX_WDDM carveouts validation failed (rc=%d)\r\n", Rc);
    return FALSE;
  }

  Cpu = NULL;
  (VOID)gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);

  //
  // Reserve the EL2 info page, all 4 UAT carveouts (ttbs, pagetables, handoff,
  // shared_l2), and all present FW segments (__TEXT, __DATA, optional __DATA_SHARED_RO)
  // as EfiReservedMemoryType (Normal-WB) so Stage-1 can safely read InfoPa/ExtPa and
  // Windows MmGetPhysicalMemoryRanges() excludes every GPU DRAM region.
  // (No 1 GiB AGBP reservation is used for M4 G16.)
  //
  Status = ReserveAgxDramRangeAsWb (InfoPa, ASI_AGX_PAGE_SIZE, Cpu);
  if (EFI_ERROR (Status)) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: Failed to reserve G16 AGX info page 0x%lx: %r\r\n", InfoPa, Status);
    return FALSE;
  }

  for (Idx = 0U; Idx < ASI_AGX_CARVEOUT_COUNT; Idx++) {
    if ((Idx == ASI_AGX_CARVEOUT_G16_FW_SHARED_RO) && (HvcCarveouts[Idx].map_size == 0ULL)) {
      continue;
    }

    Status = ReserveAgxDramRangeAsWb (
               HvcCarveouts[Idx].phys_base,
               HvcCarveouts[Idx].map_size,
               Cpu
               );
    if (EFI_ERROR (Status)) {
      AcpiPrintLine (
        "[ASIWIN-ACPI] ERROR: Failed to reserve G16 AGX carveout[%u] 0x%lx+0x%lx: %r\r\n",
        Idx,
        HvcCarveouts[Idx].phys_base,
        HvcCarveouts[Idx].map_size,
        Status
        );
      return FALSE;
    }
  }

  Status = ReserveAgxDramRangeAsWb (SharedL2Base, SharedL2Size, Cpu);
  if (EFI_ERROR (Status)) {
    AcpiPrintLine (
      "[ASIWIN-ACPI] ERROR: Failed to reserve G16 AGX shared_l2 0x%lx+0x%lx: %r\r\n",
      SharedL2Base,
      SharedL2Size,
      Status
      );
    return FALSE;
  }

  //
  // Read & validate the 400-byte "AGG1" header and 128-byte "AG16" extension block
  // from the EL2 info page and cross-check against HVC replies.
  //
  InvalidateDataCacheRange ((VOID *)(UINTN)InfoPa, ASI_AGX_PAGE_SIZE);
  CopyMem (&InfoCopy, (CONST VOID *)(UINTN)InfoPa, sizeof (InfoCopy));
  CopyMem (&ExtCopy, (CONST VOID *)(UINTN)ExtPa, sizeof (ExtCopy));

  Rc = asi_agx_validate_g16_handoff_info (&InfoCopy, InfoChipId);
  if (Rc != ASI_AGX_WDDM_OK) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: G16 AGG1 info page @ 0x%lx failed validation (rc=%d)\r\n", InfoPa, Rc);
    return FALSE;
  }

  if (CompareMem (InfoCopy.carveouts, HvcCarveouts, sizeof (HvcCarveouts)) != 0) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: G16 AGG1 info page carveouts diverge from HVC replies\r\n");
    return FALSE;
  }

  Rc = asi_agx_validate_g16_ext (&ExtCopy, InfoChipId);
  if (Rc != ASI_AGX_WDDM_OK) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: G16 AG16 ext block @ 0x%lx failed validation (rc=%d)\r\n", ExtPa, Rc);
    return FALSE;
  }

  if ((ExtCopy.shared_l2_base != SharedL2Base) ||
      (ExtCopy.shared_l2_size != SharedL2Size) ||
      (ExtCopy.ext_crc32 != ExtCrc32) ||
      (ExtCopy.fw_text_pa != InfoCopy.carveouts[ASI_AGX_CARVEOUT_G16_FW_TEXT].phys_base) ||
      (ExtCopy.fw_data_pa != InfoCopy.carveouts[ASI_AGX_CARVEOUT_G16_FW_DATA].phys_base) ||
      (ExtCopy.fw_shared_ro_pa != InfoCopy.carveouts[ASI_AGX_CARVEOUT_G16_FW_SHARED_RO].phys_base))
  {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: G16 AG16 ext block diverges from AGG1/HVC metadata\r\n");
    return FALSE;
  }

  //
  // Build dynamic ACPI 6.5 SSDT ("T8132AGX" / "T6040AGX" / "T6041AGX") defining
  // \_SB.AGX0 (_HID = "APG28132" / "APG26040" / "APG26041").
  // Clamp SGX MMIO window length to 0x2000000 (disjoint from GFX-ASC at +0x2600000,
  // exact Glass-m4 AGXW_G16*_SGX_SIZE contract; raw ADT reg[0] length is 0x4000000/0x3758000).
  //
  ZeroMem (&SsdtCfg, sizeof (SsdtCfg));
  SsdtCfg.chip_id           = InfoCopy.chip_id;
  SsdtCfg.sgx_mmio_base     = InfoCopy.sgx_mmio_base;
  SsdtCfg.sgx_mmio_size     = ((InfoCopy.sgx_mmio_size != 0ULL) &&
                               (InfoCopy.sgx_mmio_size < ASI_AGX_G16G_SGX_SIZE))
                              ? InfoCopy.sgx_mmio_size
                              : ASI_AGX_G16G_SGX_SIZE;
  SsdtCfg.gfx_asc_mmio_base = InfoCopy.gfx_asc_mmio_base;
  SsdtCfg.gfx_asc_mmio_size = (InfoCopy.gfx_asc_mmio_size != 0ULL)
                              ? InfoCopy.gfx_asc_mmio_size
                              : ASI_AGX_G16G_ASC_SIZE;
  CopyMem (SsdtCfg.carveouts, InfoCopy.carveouts, sizeof (SsdtCfg.carveouts));
  SsdtCfg.shared_l2_base = ExtCopy.shared_l2_base;
  SsdtCfg.shared_l2_size = ExtCopy.shared_l2_size;
  SsdtCfg.gfx_asc_gsiv   = InfoCopy.gfx_asc_spi;

  SsdtBuf = AllocateZeroPool (ASI_AGX_WDDM_SSDT_CAP);
  if (SsdtBuf == NULL) {
    return FALSE;
  }

  SsdtLen = asi_agx_build_g16_wddm_ssdt (SsdtBuf, ASI_AGX_WDDM_SSDT_CAP, &SsdtCfg);
  if (SsdtLen <= 0) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: Failed to build G16 AGX SSDT AML (rc=%ld)\r\n", SsdtLen);
    FreePool (SsdtBuf);
    return FALSE;
  }

  HasSharedRo = (InfoCopy.carveouts[ASI_AGX_CARVEOUT_G16_FW_SHARED_RO].map_size > 0ULL);

  Result->Active       = TRUE;
  Result->IsG16        = TRUE;
  Result->ChipId       = InfoCopy.chip_id;
  Result->DsdtChipId   = DsdtChipId;
  Result->SsdtBuf      = SsdtBuf;
  Result->SsdtLen      = (UINTN)SsdtLen;
  Result->GfxAscGsiv   = SsdtCfg.gfx_asc_gsiv;
  Result->G16MemCount  = HasSharedRo ? 9U : 8U;
  Result->HasSharedRo  = HasSharedRo;
  Result->SharedL2Base = ExtCopy.shared_l2_base;
  Result->SharedL2Size = ExtCopy.shared_l2_size;
  Result->HwCoreMask   = InfoCopy.hw_core_mask;
  Result->ActiveCores  = InfoCopy.active_cores;
  return TRUE;
}

STATIC
EFI_STATUS
InstallBlob (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable,
  IN CONST CHAR8              *Name,
  IN VOID                     *Table,
  IN UINTN                    Size
  )
{
  UINTN       Key;
  EFI_STATUS  Status;

  Status = AcpiTable->InstallAcpiTable (AcpiTable, Table, Size, &Key);
  if (EFI_ERROR (Status)) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: InstallAcpiTable(%a, %luB) failed: %r\r\n", Name, (UINT64)Size, Status);
  } else {
    DEBUG ((DEBUG_INFO, "[ASIWIN-ACPI] %a installed (%lu bytes, key %lu)\n", Name, (UINT64)Size, (UINT64)Key));
  }

  return Status;
}

STATIC
VOID
LogInstalledXsdt (
  VOID
  )
{
  EFI_ACPI_6_5_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp;
  EFI_ACPI_DESCRIPTION_HEADER                   *Xsdt;
  EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE     *Fadt;
  UINT64                                        *Entry;
  UINTN                                         Count;
  UINTN                                         Idx;
  EFI_STATUS                                    Status;
  EFI_ACPI_DESCRIPTION_HEADER                   *Hdr;
  CHAR8                                         Sig[5];

  Status = EfiGetSystemConfigurationTable (&gEfiAcpiTableGuid, (VOID **)&Rsdp);
  if (EFI_ERROR (Status) || (Rsdp == NULL)) {
    AcpiPrintLine ("[ASIWIN-ACPI] WARNING: RSDP not found in EFI configuration table\r\n");
    return;
  }

  Xsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Rsdp->XsdtAddress;
  AcpiPrintLine (
    "[ASIWIN-ACPI] RSDP @ 0x%lx, XSDT @ 0x%lx (%u bytes)\r\n",
    (UINT64)(UINTN)Rsdp,
    (UINT64)(UINTN)Xsdt,
    Xsdt->Length
    );

  Count = (Xsdt->Length - sizeof (EFI_ACPI_DESCRIPTION_HEADER)) / sizeof (UINT64);
  Entry = (UINT64 *)(Xsdt + 1);
  Fadt  = NULL;
  for (Idx = 0; Idx < Count; Idx++) {
    Hdr = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)ReadUnaligned64 (&Entry[Idx]);
    CopyMem (Sig, &Hdr->Signature, 4);
    Sig[4] = '\0';
    AcpiPrintLine (
      "[ASIWIN-ACPI]   table %a @ 0x%lx len=%u rev=%u\r\n",
      Sig,
      (UINT64)(UINTN)Hdr,
      Hdr->Length,
      Hdr->Revision
      );
    if (Hdr->Signature == EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE) {
      Fadt = (EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE *)Hdr;
    }
  }

  if ((Fadt != NULL) && (Fadt->XDsdt != 0)) {
    Hdr = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Fadt->XDsdt;
    CopyMem (Sig, &Hdr->Signature, 4);
    Sig[4] = '\0';
    AcpiPrintLine (
      "[ASIWIN-ACPI]   table %a @ 0x%lx len=%u rev=%u (via FADT.X_DSDT)\r\n",
      Sig,
      (UINT64)(UINTN)Hdr,
      Hdr->Length,
      Hdr->Revision
      );
  }
}

EFI_STATUS
EFIAPI
AsiWinAcpiDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_ACPI_TABLE_PROTOCOL  *AcpiTable;
  CONST asi_soc_topology   *BaseProfile;
  asi_soc_topology         Topo;
  CONST CHAR8              *ProfileName;
  UINT32                   SocTarget;
  VOID                     *FdtBase;
  UINT8                    *Buf;
  VOID                     *Dsdt;
  UINTN                    DsdtSize;
  INT64                    MadtLen;
  INT64                    PpttLen;
  INT64                    GtdtLen;
  INT64                    FadtLen;
  INT64                    McfgLen;
  INT64                    Dbg2Len;
  INT64                    SpcrLen;
  INT64                    Tpm2Len;
  BOOLEAN                  TpmPatched;
  BOOLEAN                  El2SensorPresent;
  BOOLEAN                  El2CppcActive;
  BOOLEAN                  CppcMasked;
  BOOLEAN                  VuartPl011Active;
  UINT32                   El2Scap;
  UINT32                   El2RawFlags;
  UINT32                   AwflMask;
  BOOLEAN                  AwflPatched;
  ASI_AGX_WDDM_RESULT      AgxWddm;
  BOOLEAN                  AgxDsdtSuppressed;
  uint64_t                 GicdResolved;
  uint64_t                 GicrResolved;
  UINT32                   TotalCpus;
  BOOLEAN                  Failed;
  EFI_STATUS               Status;

  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiTable);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  SocTarget = FixedPcdGet32 (PcdAsiWinSocTarget);
  switch (SocTarget) {
    case ASI_SOC_T6041:
      ProfileName = "t6041-16c";
      break;
    case ASI_SOC_T8112:
      ProfileName = "t8112-8c";
      break;
    case ASI_SOC_T8132:
      ProfileName = "t8132-10c";
      break;
    default:
      ProfileName = "qemu-m4max";
      break;
  }

  BaseProfile = asi_profile_find (ProfileName);
  if (BaseProfile == NULL) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: profile '%a' not found\r\n", ProfileName);
    return EFI_NOT_FOUND;
  }

  CopyMem (&Topo, BaseProfile, sizeof (Topo));
  FdtBase = GetFdtBase ();
  ApplyDynamicFdtTopology (FdtBase, BaseProfile, &Topo, SocTarget);

  //
  // Probe EL2 Unified Sensor/Control page (0xF4008000) and CPPC v3 page (0xF4009000) before
  // emitting FADT/DBG2/SPCR/DSDT so live VUART0 tether state (SCAP bit 8 = SENR_CAP_VUART_PL011)
  // controls PL011 DBG2 + SPCR, FLGL/SCAP control dynamic DSDT AWFL optional-device _STA gates
  // (including XHC0, MED0, ANE0), and CPPC magic (0x43505043) gates \_SB._OSC CPPC capability.
  //
  El2SensorPresent = FALSE;
  El2CppcActive    = FALSE;
  El2Scap          = 0;
  El2RawFlags      = 0;
  AwflMask         = ReadEl2AwflFlags (
                       &Topo,
                       SocTarget,
                       SystemTable,
                       &El2SensorPresent,
                       &El2Scap,
                       &El2RawFlags,
                       &El2CppcActive
                       );
  VuartPl011Active = El2SensorPresent && ((El2Scap & SENR_CAP_VUART_PL011) != 0);
  if (VuartPl011Active) {
    asi_topology_set_vuart_pl011 (&Topo);
  }

  //
  // Enable Modern Standby S0ix (FADT bit 21 LOW_POWER_S0_IDLE_CAPABLE) on real Apple Silicon SoCs
  // and record live EL2 CPPC v3 status on Topo.
  //
  if (SocTarget != ASI_SOC_QEMU_VIRT) {
    asi_topology_set_s0ix_enabled (&Topo, true);
    asi_topology_set_cppc_enabled (&Topo, El2CppcActive ? true : false);
  }

  Buf = AllocateZeroPool (ASI_ACPI_BUF_SIZE);
  if (Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Failed = FALSE;

  //
  // Install FADT first so AcpiTableDxe can wire X_DSDT when DSDT is installed.
  //
  ZeroMem (Buf, ASI_ACPI_BUF_SIZE);
  FadtLen = asi_build_fadt (Buf, ASI_ACPI_BUF_SIZE, &Topo);
  if ((FadtLen <= 0) || EFI_ERROR (InstallBlob (AcpiTable, "FADT", Buf, (UINTN)FadtLen))) {
    Failed = TRUE;
  }

  ZeroMem (Buf, ASI_ACPI_BUF_SIZE);
  MadtLen = asi_build_madt (Buf, ASI_ACPI_BUF_SIZE, &Topo);
  if ((MadtLen <= 0) || EFI_ERROR (InstallBlob (AcpiTable, "MADT", Buf, (UINTN)MadtLen))) {
    Failed = TRUE;
  }

  ZeroMem (Buf, ASI_ACPI_BUF_SIZE);
  PpttLen = asi_build_pptt (Buf, ASI_ACPI_BUF_SIZE, &Topo);
  if ((PpttLen <= 0) || EFI_ERROR (InstallBlob (AcpiTable, "PPTT", Buf, (UINTN)PpttLen))) {
    Failed = TRUE;
  }

  ZeroMem (Buf, ASI_ACPI_BUF_SIZE);
  GtdtLen = asi_build_gtdt (Buf, ASI_ACPI_BUF_SIZE, &Topo);
  if ((GtdtLen <= 0) || EFI_ERROR (InstallBlob (AcpiTable, "GTDT", Buf, (UINTN)GtdtLen))) {
    Failed = TRUE;
  }

  McfgLen = 0;
  if (Topo.npcie > 0) {
    ZeroMem (Buf, ASI_ACPI_BUF_SIZE);
    McfgLen = asi_build_mcfg (Buf, ASI_ACPI_BUF_SIZE, &Topo);
    if ((McfgLen <= 0) || EFI_ERROR (InstallBlob (AcpiTable, "MCFG", Buf, (UINTN)McfgLen))) {
      Failed = TRUE;
    }
  }

  //
  // Install DBG2 ONLY on QEMU_VIRT (real PL011) or when EL2 reports live virtual PL011
  // VUART0 (SENR_CAP_VUART_PL011). In standalone cable-free Apple Silicon boots, omitting
  // DBG2 alongside SPCR prevents falling back to non-standard Apple S5L subtype 0x0013
  // (\_SB.COM0), which hangs ntoskrnl/hal at the Windows boot logo.
  //
  Dbg2Len = 0;
  if ((Topo.has_uart != 0) &&
      (VuartPl011Active || (SocTarget == ASI_SOC_QEMU_VIRT)))
  {
    ZeroMem (Buf, ASI_ACPI_BUF_SIZE);
    Dbg2Len = asi_build_dbg2 (Buf, ASI_ACPI_BUF_SIZE, &Topo);
    if ((Dbg2Len <= 0) || EFI_ERROR (InstallBlob (AcpiTable, "DBG2", Buf, (UINTN)Dbg2Len))) {
      Failed = TRUE;
    }
  }

  //
  // Install SPCR ONLY when EL2 reports live virtual PL011 VUART0 (SENR_CAP_VUART_PL011),
  // so standalone cable-free boots never expose a disconnected serial console.
  //
  SpcrLen = 0;
  if (VuartPl011Active) {
    ZeroMem (Buf, ASI_ACPI_BUF_SIZE);
    SpcrLen = asi_build_spcr (Buf, ASI_ACPI_BUF_SIZE, &Topo);
    if ((SpcrLen <= 0) || EFI_ERROR (InstallBlob (AcpiTable, "SPCR", Buf, (UINTN)SpcrLen))) {
      Failed = TRUE;
    }
  }

  Tpm2Len = 0;
  if ((Topo.tpm.present != 0) && (Topo.tpm.enabled != 0)) {
    ZeroMem (Buf, ASI_ACPI_BUF_SIZE);
    Tpm2Len = asi_build_tpm2 (Buf, ASI_ACPI_BUF_SIZE, &Topo);
    if ((Tpm2Len <= 0) || EFI_ERROR (InstallBlob (AcpiTable, "TPM2", Buf, (UINTN)Tpm2Len))) {
      Failed = TRUE;
    }
  }

  FreePool (Buf);

  //
  // Opt-in Borealis AppleAgxWddm handoff:
  //   - M2 (T8112 / G14G): _HID=APG28112 + 1 GiB AGBP backing pool
  //   - M4 (T8132 / G16G, T6040 / G16S, T6041 / G16C): _HID=APG28132/APG26040/APG26041
  //     with 42-bit UAT + iBoot FW segments (no AGBP)
  // Active ONLY when EL2 HV_WIN_HVC_AGX_INFO (0xC6000034) reports WDDM ready
  // (HV_WIN_FLAG_AGX_WDDM = 1 << 12). Default boots stay 100% untouched.
  //
  ZeroMem (&AgxWddm, sizeof (AgxWddm));
  AgxDsdtSuppressed = FALSE;
  if (SocTarget == ASI_SOC_T8112) {
    (VOID)PrepareT8112AgxWddm (FdtBase, &AgxWddm);
    if (AgxWddm.Active) {
      //
      // Ensure legacy DSDT KMDOD AGX stays _STA=0x00 and never conflicts with
      // SSDT AGX0. Also suppress CAM0 if simultaneously requested because CAM0
      // BAR1 (0x23B700000..0x23B717FFF) overlaps AGX0 [8] external PMGR page.
      //
      AwflMask &= ~ASI_ACPI_AWFL_AGX;
      if ((AwflMask & ASI_ACPI_AWFL_CAMERA) != 0) {
        AcpiPrintLine ("[ASIWIN-ACPI] WARNING: Masking CAM0 AWFL bit while AGX_WDDM owns PMGR 0x23B700000\r\n");
        AwflMask &= ~ASI_ACPI_AWFL_CAMERA;
      }
    }
  } else if ((SocTarget == ASI_SOC_T8132) || (SocTarget == ASI_SOC_T6041)) {
    (VOID)PrepareG16AgxWddm (SocTarget, &AgxWddm);
    if (AgxWddm.Active) {
      //
      // Ensure legacy DSDT KMDOD AGX stays _STA=0x00 and never conflicts with
      // dynamic G16 WDDM SSDT AGX0.
      //
      AwflMask &= ~ASI_ACPI_AWFL_AGX;
    }
  }

  //
  // Install compiled DSDT AML stored in FV as a raw section under gAsiWinDsdtFileGuid.
  //
  Dsdt        = NULL;
  DsdtSize    = 0;
  TpmPatched  = FALSE;
  AwflPatched = FALSE;
  CppcMasked  = FALSE;
  Status      = GetSectionFromFv (&gAsiWinDsdtFileGuid, EFI_SECTION_RAW, 0, &Dsdt, &DsdtSize);
  if (EFI_ERROR (Status)) {
    AcpiPrintLine ("[ASIWIN-ACPI] ERROR: DSDT AML section not found in FV: %r\r\n", Status);
    Failed = TRUE;
  } else {
    if ((Topo.tpm.present != 0) && (Topo.tpm.enabled != 0)) {
      TpmPatched = PatchDsdtTpmEnable (Dsdt, DsdtSize);
      if (!TpmPatched) {
        AcpiPrintLine ("[ASIWIN-ACPI] WARNING: TPMF marker not found in DSDT AML\r\n");
      }
    }

    if ((SocTarget != ASI_SOC_QEMU_VIRT) && !El2CppcActive) {
      CppcMasked = PatchDsdtCppcDisable (Dsdt, DsdtSize);
      if (!CppcMasked) {
        AcpiPrintLine ("[ASIWIN-ACPI] WARNING: CPPF marker not found in DSDT AML\r\n");
      }
    }

    if (AwflMask != 0) {
      AwflPatched = PatchDsdtAwflFlags (Dsdt, DsdtSize, AwflMask);
      if (!AwflPatched && (Topo.el2_sensor.present != 0)) {
        AcpiPrintLine ("[ASIWIN-ACPI] WARNING: AWFL marker not found in DSDT AML\r\n");
      }
    }

    if (AgxWddm.Active) {
      AgxDsdtSuppressed = asi_agx_patch_dsdt_rename_legacy_agx0_for_chip (
                            (uint8_t *)Dsdt,
                            (size_t)DsdtSize,
                            AgxWddm.DsdtChipId
                            );
      if (!AgxDsdtSuppressed) {
        AcpiPrintLine ("[ASIWIN-ACPI] ERROR: Legacy DSDT AGX0 marker not found; aborting WDDM SSDT to avoid AE_ALREADY_EXISTS\r\n");
        FreePool (AgxWddm.SsdtBuf);
        if (!AgxWddm.IsG16 && (AgxWddm.AgbpBase != 0ULL)) {
          gBS->FreePages (AgxWddm.AgbpBase, EFI_SIZE_TO_PAGES (ASI_AGBP_V1_RESERVATION_SIZE));
        }

        ZeroMem (&AgxWddm, sizeof (AgxWddm));
      }
    }

    if (EFI_ERROR (InstallBlob (AcpiTable, "DSDT", Dsdt, DsdtSize))) {
      Failed = TRUE;
    }

    FreePool (Dsdt);
  }

  if (AgxWddm.Active) {
    if (!AgxDsdtSuppressed) {
      if (!AgxWddm.IsG16 && (AgxWddm.AgbpBase != 0ULL)) {
        gBS->FreePages (AgxWddm.AgbpBase, EFI_SIZE_TO_PAGES (ASI_AGBP_V1_RESERVATION_SIZE));
      }
    } else if (EFI_ERROR (InstallBlob (AcpiTable, "SSDT", AgxWddm.SsdtBuf, AgxWddm.SsdtLen))) {
      if (!AgxWddm.IsG16 && (AgxWddm.AgbpBase != 0ULL)) {
        gBS->FreePages (AgxWddm.AgbpBase, EFI_SIZE_TO_PAGES (ASI_AGBP_V1_RESERVATION_SIZE));
      }

      Failed = TRUE;
    } else if (AgxWddm.IsG16) {
      AcpiPrintLine (
        "[ASIWIN-ACPI] AGX_WDDM (G16 chip=0x%x cores=%u mask=0x%x): installed SSDT T%04xAGX (%uB, _HID=APG2%04x, mem=%u, shared_ro=%a, l2=0x%lx+0x%lx, GSIV=%u)\r\n",
        AgxWddm.ChipId,
        AgxWddm.ActiveCores,
        AgxWddm.HwCoreMask,
        AgxWddm.ChipId,
        (UINT32)AgxWddm.SsdtLen,
        AgxWddm.ChipId,
        AgxWddm.G16MemCount,
        AgxWddm.HasSharedRo ? "yes" : "no",
        AgxWddm.SharedL2Base,
        AgxWddm.SharedL2Size,
        AgxWddm.GfxAscGsiv
        );
    } else {
      AcpiPrintLine (
        "[ASIWIN-ACPI] AGX_WDDM (T8112/G14G cores=%u mask=0x%x): installed SSDT T8112AGX (%uB, _HID=APG28112, GSIV=%u, BootFB=%a 0x%lx+0x%lx), AGBP @ 0x%lx+0x%lx (crc=0x%08x)\r\n",
        AgxWddm.ActiveCores,
        AgxWddm.HwCoreMask,
        (UINT32)AgxWddm.SsdtLen,
        AgxWddm.GfxAscGsiv,
        AgxWddm.HasBootFb ? "yes" : "no",
        AgxWddm.BootFbBase,
        AgxWddm.BootFbSize,
        AgxWddm.AgbpBase,
        ASI_AGBP_V1_RESERVATION_SIZE,
        AgxWddm.AgbpCrc32
        );
    }

    FreePool (AgxWddm.SsdtBuf);
  }

  GicdResolved = 0;
  GicrResolved = 0;
  asi_acpi_resolve_gicv3_window (Topo.vaddr_bits, &GicdResolved, &GicrResolved);
  if (Topo.gicd_override != 0) {
    GicdResolved = Topo.gicd_override;
  }

  if (Topo.gicr_override != 0) {
    GicrResolved = Topo.gicr_override;
  }

  TotalCpus = asi_topology_cpu_count (&Topo);

  if (!Failed) {
    AcpiPrintLine (
      "[ASIWIN-ACPI] Installed MADT, PPTT, GTDT, FADT, DSDT (MCFG=%ldB, DBG2=%ldB, SPCR=%ldB, TPM2=%ldB%a, AWFL=0x%08x%a el2=%u scap=0x%08x flgl=0x%08x s0ix=%u cppc=%a) "
      "profile=%a cpus=%u clusters=%u L1/L2-PPTT=%ldB psci=%a gicd=0x%lx gicr=0x%lx\r\n",
      McfgLen,
      Dbg2Len,
      SpcrLen,
      Tpm2Len,
      TpmPatched ? " TPM0=_STA:0x0F" : "",
      AwflMask,
      AwflPatched ? " patched" : "",
      El2SensorPresent ? 1U : 0U,
      El2Scap,
      El2RawFlags,
      (Topo.enable_s0ix != 0) ? 1U : 0U,
      El2CppcActive ? "el2" : (CppcMasked ? "masked" : "off"),
      ProfileName,
      TotalCpus,
      Topo.nclusters,
      PpttLen,
      ((Topo.fadt.arm_boot_arch & ASI_FADT_ARM_PSCI_USE_HVC) != 0) ? "hvc" : "smc",
      (UINT64)GicdResolved,
      (UINT64)GicrResolved
      );
  }

  LogInstalledXsdt ();

  return Failed ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

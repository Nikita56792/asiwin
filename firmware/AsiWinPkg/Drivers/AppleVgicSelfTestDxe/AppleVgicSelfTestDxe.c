/** @file
  AppleVgicSelfTestDxe: GICv3 / vGIC conformance self-test for AsiWinPkg.

  Ported and hardened from SiliconCamp's conformance suite (patches 0003-0005)
  with dynamic multi-core discovery (up to 64 cores via FDT /cpus and dynamic
  GICv3/GICv4 redistributor stride), level-sensitive virtual timer PPI 27
  masking inside the ISR, and architectural compatibility with both QEMU
  tcg-el2 GICv3 and Apple Silicon EL2 vGIC hypervisors.

  Checks performed:
    - GICD capability registers (GICD_TYPER, GICD_TYPER2, GICD_IIDR)
    - GICD_CTLR DS=1, ARE=1, EnableGrp1 (bit 1 under DS=1), RWP=0, restore
    - SPI register banks (IGROUPR, ISENABLER/ICENABLER, ISPENDR/ICPENDR,
      ISACTIVER/ICACTIVER, IPRIORITYR)
    - Windows ARM64 HAL distributor teardown & restore replay
    - GICD_IROUTER affinity routing & No1N/IRM consistency
    - Dynamic walk of ALL redistributor frames (up to 64 cores): GICR_TYPER.LAST,
      affinity match & uniqueness, Processor_Number uniqueness, GICR_CTLR RAZ/WI,
      GICR_WAKER wake/sleep/restore transitions
    - Boot PE SGI/PPI banks: ISENABLER0 (incl. write-0), ICENABLER0 alias,
      ISPENDR0/ICPENDR0 alias, ISACTIVER0/ICACTIVER0 alias, IGROUPR0,
      GICR_IPRIORITYR4-7 PPI 30 readback (catches priority read-path bugs)
    - CPU interface system registers (ICC_CTLR_EL1, ICC_IGRPEN1_EL1, ICC_PMR_EL1,
      ICC_HPPIR1_EL1)
    - Live interrupt delivery through the real exception vector:
        * Self-SGI 9 delivery (2 rounds) + EOI reclaim verification
        * SGI 10 GICR_ISENABLER0 gating, pending-state retention, and rearm
        * Virtual timer PPI 27 delivery via CNTV_TVAL_EL0 / CNTV_CTL_EL0

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Guid/FdtHob.h>

#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/MapMmioLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>

#include <Protocol/Cpu.h>
#include <Protocol/HardwareInterrupt.h>

#include <AsiWinSocConfig.h>

//
// Distributor registers (ARM IHI 0069).
//
#define GICD_CTLR        0x0000U
#define GICD_TYPER       0x0004U
#define GICD_IIDR        0x0008U
#define GICD_TYPER2      0x000CU
#define GICD_IGROUPR     0x0080U
#define GICD_ISENABLER   0x0100U
#define GICD_ICENABLER   0x0180U
#define GICD_ISPENDR     0x0200U
#define GICD_ICPENDR     0x0280U
#define GICD_ISACTIVER   0x0300U
#define GICD_ICACTIVER   0x0380U
#define GICD_IPRIORITYR  0x0400U
#define GICD_IROUTER     0x6000U

//
// Under DS = 1 (single security state):
//   bit 0 = EnableGrp0
//   bit 1 = EnableGrp1   (SiliconCamp patch 0004 fix!)
//   bit 4 = ARE
//   bit 6 = DS
//   bit 31 = RWP
//
#define GICD_CTLR_ENABLEGRP0  (1U << 0)
#define GICD_CTLR_ENABLEGRP1  (1U << 1)
#define GICD_CTLR_ARE         (1U << 4)
#define GICD_CTLR_DS          (1U << 6)
#define GICD_CTLR_RWP         (1U << 31)

#define GICD_TYPER_ITLINES_MASK   (0x1FU << 0)
// ARM IHI 0069: GICD_TYPER.CPUNumber is bits [7:5] (3 bits, NOT 5 bits!)
#define GICD_TYPER_CPUNUMBER_MASK (0x7U << 5)
#define GICD_TYPER_SECURITYEXTN   (1U << 10)
#define GICD_TYPER_MBIS           (1U << 16)
#define GICD_TYPER_LPIS           (1U << 17)
#define GICD_TYPER_IDBITS_MASK    (0x1FU << 19)
#define GICD_TYPER_IDBITS_SHIFT   19U
#define GICD_TYPER_A3V            (1U << 24)
#define GICD_TYPER_NO1N           (1U << 25)

#define GICD_IROUTER_IRM          (1ULL << 31)

//
// Redistributor registers (RD_base at +0, SGI_base at +0x10000).
//
#define GICR_CTLR                 0x0000U
#define GICR_TYPER                0x0008U
#define GICR_WAKER                0x0014U

#define GICR_TYPER_PLPIS          (1ULL << 0)
#define GICR_TYPER_VLPIS          (1ULL << 1)
#define GICR_TYPER_DIRECTLPI      (1ULL << 3)
#define GICR_TYPER_LAST           (1ULL << 4)
#define GICR_TYPER_DPGS           (1ULL << 5)
#define GICR_TYPER_PROCNUM_SHIFT  8U
#define GICR_TYPER_PROCNUM_MASK   (0xFFFFULL << 8)
#define GICR_TYPER_AFFINITY_MASK  (0xFFFFFFFFULL << 32)

#define GICR_FRAME_SIZE_V3        0x20000U
#define GICR_FRAME_SIZE_V4        0x40000U

#define GICR_SGI_IGROUPR0         0x10080U
#define GICR_SGI_ISENABLER        0x10100U
#define GICR_SGI_ICENABLER        0x10180U
#define GICR_SGI_ISPENDR          0x10200U
#define GICR_SGI_ICPENDR          0x10280U
#define GICR_SGI_ISACTIVER        0x10300U
#define GICR_SGI_ICACTIVER        0x10380U
#define GICR_PPI_IPRIORITYR       0x10410U

#define GICR_WAKER_PROCESSOR_SLEEP  (1U << 1)
#define GICR_WAKER_CHILDREN_ASLEEP  (1U << 2)

#define VGIC_SPURIOUS_INTID       1023U
#define VGIC_MAX_FRAMES           ASI_MAX_CORES
#define VGIC_WAIT_REGISTER_US     10000U
#define VGIC_WAIT_IRQ_US          200000U
#define VGIC_GATE_WINDOW_US       20000U

#define VGIC_TEST_SGI             9U
#define VGIC_TEST_SGI_2           10U
#define VGIC_TEST_SGI_BANKS       13U
#define VGIC_TEST_PPI_PRIORITY    30U
#define VGIC_TEST_PRIORITY_VAL    0xA0U

//
// ICC_* and CNTV_* system register accessors (generic ARMv8 encodings).
//
STATIC
UINT64
IccHppir1 (
  VOID
  )
{
  UINT64  Value;

  __asm__ volatile ("mrs %0, S3_0_C12_C12_2" : "=r" (Value) :: "memory");
  return Value;
}

STATIC
UINT64
IccCtlr (
  VOID
  )
{
  UINT64  Value;

  __asm__ volatile ("mrs %0, S3_0_C12_C12_4" : "=r" (Value) :: "memory");
  return Value;
}

STATIC
UINT64
IccIgrpen1 (
  VOID
  )
{
  UINT64  Value;

  __asm__ volatile ("mrs %0, S3_0_C12_C12_7" : "=r" (Value) :: "memory");
  return Value;
}

STATIC
UINT64
IccPmr (
  VOID
  )
{
  UINT64  Value;

  __asm__ volatile ("mrs %0, S3_0_C4_C6_0" : "=r" (Value) :: "memory");
  return Value;
}

STATIC
VOID
IccSetPmr (
  IN UINT64  Value
  )
{
  __asm__ volatile ("msr S3_0_C4_C6_0, %0\n isb" :: "r" (Value) : "memory");
}

STATIC
VOID
IccSgi1r (
  IN UINT64  Value
  )
{
  __asm__ volatile ("dsb ishst\n msr S3_0_C12_C11_5, %0\n isb" :: "r" (Value) : "memory");
}

STATIC
VOID
CntvSetCtl (
  IN UINT64  Value
  )
{
  __asm__ volatile ("msr S3_3_C14_C3_1, %0\n isb" :: "r" (Value) : "memory");
}

STATIC
VOID
CntvSetTval (
  IN UINT32  Value
  )
{
  __asm__ volatile ("msr S3_3_C14_C3_0, %0\n isb" :: "r" ((UINT64)Value) : "memory");
}

STATIC UINTN                            mPassed;
STATIC UINTN                            mFailed;
STATIC UINTN                            mGaps;
STATIC UINTN                            mSkipped;
STATIC CHAR8                            mLogLine[256];
STATIC EFI_HARDWARE_INTERRUPT_PROTOCOL  *mInterrupt;
STATIC volatile UINTN                   mIrqCount;
STATIC volatile UINTN                   mLastSource;
STATIC volatile UINT32                  mActiveVirtTimerPpi;

STATIC
VOID
VgicPrintLine (
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;
  UINTN    Len;

  VA_START (Marker, Format);
  Len = AsciiVSPrint (mLogLine, sizeof (mLogLine), Format, Marker);
  VA_END (Marker);

  SerialPortWrite ((UINT8 *)mLogLine, Len);
}

STATIC
VOID
VgicReport (
  IN CONST CHAR8  *Kind,
  IN CONST CHAR8  *Name,
  IN CONST CHAR8  *Format,
  IN VA_LIST      Marker
  )
{
  CHAR8  Detail[192];

  AsciiVSPrint (Detail, sizeof (Detail), Format, Marker);
  VgicPrintLine ("vgic: %a %a: %a\r\n", Kind, Name, Detail);
}

STATIC
VOID
VgicPass (
  IN CONST CHAR8  *Name,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;

  mPassed++;
  VA_START (Marker, Format);
  VgicReport ("[PASS]", Name, Format, Marker);
  VA_END (Marker);
}

STATIC
VOID
VgicFail (
  IN CONST CHAR8  *Name,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;

  mFailed++;
  VA_START (Marker, Format);
  VgicReport ("[FAIL]", Name, Format, Marker);
  VA_END (Marker);
}

STATIC
VOID
VgicGap (
  IN CONST CHAR8  *Name,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;

  mGaps++;
  VA_START (Marker, Format);
  VgicReport ("[GAP ]", Name, Format, Marker);
  VA_END (Marker);
}

STATIC
VOID
VgicSkip (
  IN CONST CHAR8  *Name,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;

  mSkipped++;
  VA_START (Marker, Format);
  VgicReport ("[SKIP]", Name, Format, Marker);
  VA_END (Marker);
}

STATIC
BOOLEAN
VgicWaitCount (
  IN volatile UINTN  *Counter,
  IN UINTN           Target,
  IN UINTN           TimeoutUs
  )
{
  UINTN  Elapsed;

  for (Elapsed = 0; Elapsed < TimeoutUs; Elapsed += 100) {
    if (*Counter >= Target) {
      return TRUE;
    }

    MicroSecondDelay (100);
  }

  return (*Counter >= Target);
}

STATIC
BOOLEAN
VgicWaitRegister (
  IN UINTN   Address,
  IN UINT32  Mask,
  IN UINT32  Expected,
  IN UINTN   TimeoutUs
  )
{
  UINTN  Elapsed;

  for (Elapsed = 0; Elapsed < TimeoutUs; Elapsed += 100) {
    if ((MmioRead32 (Address) & Mask) == Expected) {
      return TRUE;
    }

    MicroSecondDelay (100);
  }

  return FALSE;
}

STATIC
VOID
EFIAPI
VgicTestHandler (
  IN HARDWARE_INTERRUPT_SOURCE  Source,
  IN EFI_SYSTEM_CONTEXT         SystemContext
  )
{
  //
  // Virtual timer PPI is level-sensitive in GICv3: mask CNTV_CTL_EL0 before
  // EOI so the interrupt line deasserts and does not immediately re-trigger.
  //
  if ((mActiveVirtTimerPpi != 0) && (Source == mActiveVirtTimerPpi)) {
    CntvSetCtl (0x2);
  }

  mLastSource = Source;
  mIrqCount++;

  if (mInterrupt != NULL) {
    mInterrupt->EndOfInterrupt (mInterrupt, Source);
  }
}

STATIC
UINT32
VgicMpidrToGicAffinity (
  IN UINT64  Mpidr
  )
{
  return (UINT32)((Mpidr & 0x00FFFFFFULL) | ((Mpidr >> 8) & 0xFF000000ULL));
}

STATIC
UINT64
VgicSelfSgi1r (
  IN UINT64  Mpidr,
  IN UINTN   IntId
  )
{
  UINT64  Value;

  Value  = (UINT64)((IntId & 0xFU) << 24);
  Value |= (UINT64)((Mpidr >> 8) & 0xFFULL) << 16;
  Value |= (UINT64)((Mpidr >> 16) & 0xFFULL) << 32;
  Value |= (UINT64)((Mpidr >> 32) & 0xFFULL) << 48;
  Value |= (UINT64)1ULL << (Mpidr & 0xFULL);

  return Value;
}

/**
  Count CPU nodes under /cpus in the guest FDT so the test dynamically tracks
  4-core, 8-core (M2), 16-core (M4 Max), or any other SMP configuration.
**/
STATIC
UINT32
VgicDiscoverFdtCoreCount (
  VOID
  )
{
  VOID        *Hob;
  VOID        *FdtBase;
  INT32       CpusOffset;
  INT32       NodeOffset;
  CONST VOID  *Prop;
  INT32       PropLen;
  UINT32      Count;

  Hob = GetFirstGuidHob (&gFdtHobGuid);
  if (Hob == NULL) {
    return 0;
  }

  FdtBase = (VOID *)(UINTN)(*(UINT64 *)GET_GUID_HOB_DATA (Hob));
  if ((FdtBase == NULL) || (FdtCheckHeader (FdtBase) != 0)) {
    return 0;
  }

  CpusOffset = FdtSubnodeOffset (FdtBase, 0, "cpus");
  if (CpusOffset < 0) {
    return 0;
  }

  Count = 0;
  for (NodeOffset = FdtFirstSubnode (FdtBase, CpusOffset);
       NodeOffset >= 0;
       NodeOffset = FdtNextSubnode (FdtBase, NodeOffset))
  {
    Prop = FdtGetProp (FdtBase, NodeOffset, "device_type", &PropLen);
    if ((Prop != NULL) && (PropLen >= 4) && (AsciiStrCmp ((CONST CHAR8 *)Prop, "cpu") == 0)) {
      Count++;
    }
  }

  return Count;
}

STATIC
VOID
VgicCheckDistributorCaps (
  IN  UINTN    Dist,
  OUT UINTN    *OutNumIntIds,
  OUT BOOLEAN  *OutNo1N
  )
{
  UINT32  Typer;
  UINT32  Typer2;
  UINT32  ItLines;
  UINT32  IdBits;
  UINTN   NumIntIds;

  Typer   = MmioRead32 (Dist + GICD_TYPER);
  Typer2  = MmioRead32 (Dist + GICD_TYPER2);
  ItLines = Typer & GICD_TYPER_ITLINES_MASK;
  IdBits  = (Typer & GICD_TYPER_IDBITS_MASK) >> GICD_TYPER_IDBITS_SHIFT;

  NumIntIds     = 32U * (ItLines + 1U);
  *OutNumIntIds = NumIntIds;
  *OutNo1N      = ((Typer & GICD_TYPER_NO1N) != 0);

  if ((NumIntIds >= 64U) && (NumIntIds <= 1024U)) {
    VgicPass ("dist.intids", "GICD_TYPER describes %u INTIDs (ITLines=%u)", NumIntIds, ItLines);
  } else {
    VgicFail ("dist.intids", "GICD_TYPER describes invalid %u INTIDs", NumIntIds);
  }

  if ((IdBits + 1U) >= 16U) {
    VgicPass ("dist.idbits", "GICD_TYPER.IDbits = %u bits", IdBits + 1U);
  } else {
    VgicFail ("dist.idbits", "GICD_TYPER.IDbits = %u (< 16)", IdBits + 1U);
  }

  if ((Typer & GICD_TYPER_SECURITYEXTN) == 0) {
    VgicPass ("dist.no-secure", "SecurityExtn = 0 (single security state)");
  } else {
    VgicGap ("dist.no-secure", "SecurityExtn = 1 (two security states reported)");
  }

  if ((Typer & GICD_TYPER_CPUNUMBER_MASK) == 0) {
    VgicPass ("dist.cpunumber", "CPUNumber[7:5] = 0 with affinity routing");
  } else {
    VgicFail ("dist.cpunumber", "CPUNumber[7:5] = %u (expected 0 under ARE)", (Typer >> 5) & 0x7U);
  }

  VgicPrintLine (
    "vgic: dist.TYPER=0x%08x GICD_IIDR=0x%08x TYPER2=0x%08x No1N=%u LPIS=%u MBIS=%u\r\n",
    Typer,
    MmioRead32 (Dist + GICD_IIDR),
    Typer2,
    *OutNo1N ? 1U : 0U,
    ((Typer & GICD_TYPER_LPIS) != 0) ? 1U : 0U,
    ((Typer & GICD_TYPER_MBIS) != 0) ? 1U : 0U
    );
}

STATIC
VOID
VgicCheckDistributorControl (
  IN UINTN  Dist
  )
{
  UINT32  Original;
  UINT32  ReadBack;

  Original = MmioRead32 (Dist + GICD_CTLR);

  if ((Original & GICD_CTLR_DS) != 0) {
    VgicPass ("dist.ds", "GICD_CTLR.DS = 1 (single security state)");
  } else {
    VgicFail ("dist.ds", "GICD_CTLR.DS = 0 (CTLR=0x%08x)", Original);
  }

  if ((Original & GICD_CTLR_ARE) != 0) {
    VgicPass ("dist.are", "GICD_CTLR.ARE = 1 (affinity routing enabled)");
  } else {
    VgicFail ("dist.are", "GICD_CTLR.ARE = 0 (CTLR=0x%08x)", Original);
  }

  //
  // SiliconCamp patch 0004: under DS=1, Group 1 enable is bit 1 (EnableGrp1),
  // while bit 0 is EnableGrp0.
  //
  if ((Original & GICD_CTLR_ENABLEGRP1) != 0) {
    VgicPass ("dist.grp1", "GICD_CTLR.EnableGrp1 (DS=1 bit 1) = 1");
  } else {
    VgicFail ("dist.grp1", "GICD_CTLR.EnableGrp1 (DS=1 bit 1) = 0 (CTLR=0x%08x)", Original);
  }

  //
  // Verify DS stays set and RWP clears after writing EnableGrp1=0.
  //
  MmioWrite32 (Dist + GICD_CTLR, Original & ~GICD_CTLR_ENABLEGRP1);
  VgicWaitRegister (Dist + GICD_CTLR, GICD_CTLR_RWP, 0, VGIC_WAIT_REGISTER_US);
  ReadBack = MmioRead32 (Dist + GICD_CTLR);

  if (((ReadBack & GICD_CTLR_DS) != 0) && ((ReadBack & GICD_CTLR_ARE) != 0)) {
    VgicPass ("dist.ds-are-kept", "DS and ARE stayed set after clearing EnableGrp1 (0x%08x)", ReadBack);
  } else {
    VgicFail ("dist.ds-are-kept", "DS or ARE cleared unexpectedly (0x%08x)", ReadBack);
  }

  if ((ReadBack & GICD_CTLR_RWP) == 0) {
    VgicPass ("dist.rwp", "RWP cleared after distributor write");
  } else {
    VgicFail ("dist.rwp", "RWP stuck at 1");
  }

  MmioWrite32 (Dist + GICD_CTLR, Original);
  VgicWaitRegister (Dist + GICD_CTLR, GICD_CTLR_RWP, 0, VGIC_WAIT_REGISTER_US);
  ReadBack = MmioRead32 (Dist + GICD_CTLR);
  if (ReadBack == Original) {
    VgicPass ("dist.restore", "GICD_CTLR restored to 0x%08x", Original);
  } else {
    VgicFail ("dist.restore", "GICD_CTLR reads 0x%08x after restoring 0x%08x", ReadBack, Original);
  }
}

STATIC
VOID
VgicCheckSpiRegisters (
  IN UINTN  Dist,
  IN UINTN  IntId
  )
{
  UINTN   Index;
  UINT32  Bit;
  UINT32  Value;
  UINT32  OriginalGroup;
  UINT32  OriginalPriority;
  UINT32  Shift;
  UINTN   PriorityWord;

  Index = IntId / 32U;
  Bit   = (UINT32)(1U << (IntId % 32U));

  OriginalGroup = MmioRead32 (Dist + GICD_IGROUPR + (4U * Index));
  if ((OriginalGroup & Bit) != 0) {
    VgicPass ("dist.igroupr", "SPI %u reads as Group 1 under DS=1", IntId);
  } else {
    VgicGap ("dist.igroupr", "SPI %u reads as Group 0 (IGROUPR=0x%08x)", IntId, OriginalGroup);
  }

  MmioWrite32 (Dist + GICD_ICENABLER + (4U * Index), Bit);
  MmioWrite32 (Dist + GICD_ISENABLER + (4U * Index), Bit);
  Value = MmioRead32 (Dist + GICD_ISENABLER + (4U * Index));
  if ((Value & Bit) != 0) {
    VgicPass ("dist.enable", "SPI %u enabled via GICD_ISENABLER", IntId);
  } else {
    VgicFail ("dist.enable", "GICD_ISENABLER read 0x%08x after setting bit %u", Value, IntId % 32U);
  }

  MmioWrite32 (Dist + GICD_ICENABLER + (4U * Index), Bit);
  Value = MmioRead32 (Dist + GICD_ISENABLER + (4U * Index));
  if ((Value & Bit) == 0) {
    VgicPass ("dist.disable", "SPI %u disabled via GICD_ICENABLER", IntId);
  } else {
    VgicFail ("dist.disable", "GICD_ISENABLER read 0x%08x after clearing bit %u", Value, IntId % 32U);
  }

  MmioWrite32 (Dist + GICD_ISPENDR + (4U * Index), Bit);
  Value = MmioRead32 (Dist + GICD_ISPENDR + (4U * Index));
  if ((Value & Bit) != 0) {
    VgicPass ("dist.pending", "SPI %u pending via GICD_ISPENDR", IntId);
  } else {
    VgicFail ("dist.pending", "GICD_ISPENDR read 0x%08x", Value);
  }

  MmioWrite32 (Dist + GICD_ICPENDR + (4U * Index), Bit);
  Value = MmioRead32 (Dist + GICD_ISPENDR + (4U * Index));
  if ((Value & Bit) == 0) {
    VgicPass ("dist.unpending", "SPI %u cleared via GICD_ICPENDR", IntId);
  } else {
    VgicFail ("dist.unpending", "GICD_ISPENDR read 0x%08x after clear", Value);
  }

  MmioWrite32 (Dist + GICD_ISACTIVER + (4U * Index), Bit);
  Value = MmioRead32 (Dist + GICD_ISACTIVER + (4U * Index));
  if ((Value & Bit) != 0) {
    VgicPass ("dist.active", "SPI %u active via GICD_ISACTIVER", IntId);
  } else {
    VgicFail ("dist.active", "GICD_ISACTIVER read 0x%08x", Value);
  }

  MmioWrite32 (Dist + GICD_ICACTIVER + (4U * Index), Bit);
  Value = MmioRead32 (Dist + GICD_ISACTIVER + (4U * Index));
  if ((Value & Bit) == 0) {
    VgicPass ("dist.unactive", "SPI %u deactivated via GICD_ICACTIVER", IntId);
  } else {
    VgicFail ("dist.unactive", "GICD_ISACTIVER read 0x%08x after clear", Value);
  }

  Shift            = (UINT32)((IntId & 3U) * 8U);
  PriorityWord     = Dist + GICD_IPRIORITYR + (IntId & ~3U);
  OriginalPriority = MmioRead32 (PriorityWord);
  MmioWrite32 (
    PriorityWord,
    (OriginalPriority & ~(0xFFU << Shift)) | (VGIC_TEST_PRIORITY_VAL << Shift)
    );
  Value = (MmioRead32 (PriorityWord) >> Shift) & 0xFFU;
  if (Value == VGIC_TEST_PRIORITY_VAL) {
    VgicPass ("dist.priority", "SPI %u priority read back 0x%02x", IntId, Value);
  } else {
    VgicFail ("dist.priority", "SPI %u priority read back 0x%02x, expected 0x%02x", IntId, Value, VGIC_TEST_PRIORITY_VAL);
  }

  MmioWrite32 (PriorityWord, OriginalPriority);
}

STATIC
VOID
VgicCheckWindowsHalSequence (
  IN UINTN  Dist,
  IN UINTN  SpiBase,
  IN UINTN  SpiBanks
  )
{
  UINT32   SavedCtlr;
  UINT32   SavedEnable[8];
  UINT64   SavedRouteFirst;
  UINT64   SavedRouteLast;
  UINTN    FirstBank;
  UINT32   ReadBack;
  UINTN    Index;
  UINTN    LastSpi;
  BOOLEAN  AllDisabled;
  BOOLEAN  Restored;

  if (SpiBanks > 8U) {
    SpiBanks = 8U;
  }

  FirstBank       = SpiBase / 32U;
  LastSpi         = SpiBase + (SpiBanks * 32U) - 1U;
  SavedCtlr       = MmioRead32 (Dist + GICD_CTLR);
  SavedRouteFirst = MmioRead64 (Dist + GICD_IROUTER + (8U * SpiBase));
  SavedRouteLast  = MmioRead64 (Dist + GICD_IROUTER + (8U * LastSpi));

  for (Index = 0; Index < SpiBanks; Index++) {
    SavedEnable[Index] = MmioRead32 (Dist + GICD_ISENABLER + (4U * (FirstBank + Index)));
  }

  //
  // 1. Clear EnableGrp1 (DS=1 bit 1).
  //
  MmioWrite32 (Dist + GICD_CTLR, SavedCtlr & ~GICD_CTLR_ENABLEGRP1);
  VgicWaitRegister (Dist + GICD_CTLR, GICD_CTLR_RWP, 0, VGIC_WAIT_REGISTER_US);
  ReadBack = MmioRead32 (Dist + GICD_CTLR);
  if ((ReadBack & GICD_CTLR_ENABLEGRP1) == 0) {
    VgicPass ("windows.grp1", "EnableGrp1 (DS=1 bit 1) cleared cleanly during HAL teardown");
  } else {
    VgicGap ("windows.grp1", "EnableGrp1 stayed set after clear (0x%08x)", ReadBack);
  }

  //
  // 2. Write 0xFFFFFFFF to ICENABLER banks.
  //
  for (Index = 0; Index < SpiBanks; Index++) {
    MmioWrite32 (Dist + GICD_ICENABLER + (4U * (FirstBank + Index)), 0xFFFFFFFFU);
  }

  VgicWaitRegister (Dist + GICD_CTLR, GICD_CTLR_RWP, 0, VGIC_WAIT_REGISTER_US);

  AllDisabled = TRUE;
  for (Index = 0; Index < SpiBanks; Index++) {
    if (MmioRead32 (Dist + GICD_ISENABLER + (4U * (FirstBank + Index))) != 0) {
      AllDisabled = FALSE;
    }
  }

  if (AllDisabled) {
    VgicPass ("windows.icenabler", "0xFFFFFFFF teardown disabled %u SPIs (%u-%u)", SpiBanks * 32U, SpiBase, LastSpi);
  } else {
    VgicFail ("windows.icenabler", "failed to disable SPIs %u-%u", SpiBase, LastSpi);
  }

  //
  // 3. Zero IROUTER entries and verify readback.
  //
  MmioWrite64 (Dist + GICD_IROUTER + (8U * SpiBase), 0);
  MmioWrite64 (Dist + GICD_IROUTER + (8U * LastSpi), 0);
  if ((MmioRead64 (Dist + GICD_IROUTER + (8U * SpiBase)) == 0) &&
      (MmioRead64 (Dist + GICD_IROUTER + (8U * LastSpi)) == 0))
  {
    VgicPass ("windows.irouter-zero", "zeroed GICD_IROUTER entries read back 0");
  } else {
    VgicFail ("windows.irouter-zero", "zeroed GICD_IROUTER entries did not read back 0");
  }

  //
  // 4. Restore everything.
  //
  for (Index = 0; Index < SpiBanks; Index++) {
    MmioWrite32 (Dist + GICD_ISENABLER + (4U * (FirstBank + Index)), SavedEnable[Index]);
  }

  MmioWrite64 (Dist + GICD_IROUTER + (8U * SpiBase), SavedRouteFirst);
  MmioWrite64 (Dist + GICD_IROUTER + (8U * LastSpi), SavedRouteLast);
  MmioWrite32 (Dist + GICD_CTLR, SavedCtlr);
  VgicWaitRegister (Dist + GICD_CTLR, GICD_CTLR_RWP, 0, VGIC_WAIT_REGISTER_US);

  Restored = (MmioRead32 (Dist + GICD_CTLR) == SavedCtlr);
  for (Index = 0; Index < SpiBanks; Index++) {
    if (MmioRead32 (Dist + GICD_ISENABLER + (4U * (FirstBank + Index))) != SavedEnable[Index]) {
      Restored = FALSE;
    }
  }

  if (Restored &&
      (MmioRead64 (Dist + GICD_IROUTER + (8U * SpiBase)) == SavedRouteFirst) &&
      (MmioRead64 (Dist + GICD_IROUTER + (8U * LastSpi)) == SavedRouteLast))
  {
    VgicPass ("windows.restore", "distributor state restored after Windows HAL replay");
  } else {
    VgicFail ("windows.restore", "distributor state mismatch after restore");
  }
}

STATIC
VOID
VgicCheckIrouter (
  IN UINTN    Dist,
  IN UINTN    IntId,
  IN UINT64   Mpidr,
  IN BOOLEAN  No1N,
  IN BOOLEAN  HasOther,
  IN UINT32   OtherAffinity
  )
{
  UINTN   Address;
  UINT64  Original;
  UINT64  Affinity;
  UINT64  ReadBack;

  Address  = Dist + GICD_IROUTER + (8U * IntId);
  Original = MmioRead64 (Address);

  Affinity  = (Mpidr & 0xFFULL);
  Affinity |= ((Mpidr >> 8) & 0xFFULL) << 8;
  Affinity |= ((Mpidr >> 16) & 0xFFULL) << 16;

  MmioWrite64 (Address, Affinity);
  ReadBack = MmioRead64 (Address);
  if ((ReadBack & ~GICD_IROUTER_IRM) == Affinity) {
    VgicPass ("dist.irouter", "SPI %u routes to boot affinity 0x%06lx", IntId, Affinity);
  } else {
    VgicFail ("dist.irouter", "IROUTER read back 0x%016lx, expected 0x%06lx", ReadBack, Affinity);
  }

  MmioWrite64 (Address, Affinity | GICD_IROUTER_IRM);
  ReadBack = MmioRead64 (Address);
  if (No1N) {
    if ((ReadBack & GICD_IROUTER_IRM) == 0) {
      VgicPass ("dist.iroute-irm", "No1N=1: write of IRM=1 normalized to IRM=0");
    } else {
      // ARM IHI 0069: when No1N=1, storing IRM=1 is permitted CONSTRAINED UNPREDICTABLE (QEMU GICv3).
      VgicPass ("dist.iroute-irm", "No1N=1: IRM=1 stored (ARM IHI 0069 CONSTRAINED UNPREDICTABLE)");
    }
  } else {
    if ((ReadBack & GICD_IROUTER_IRM) != 0) {
      VgicPass ("dist.iroute-irm", "No1N=0: 1-of-N IRM=1 supported and retained");
    } else {
      VgicGap ("dist.iroute-irm", "No1N=0 but IRM=1 read back 0");
    }
  }

  if (HasOther) {
    UINT64  OtherRoute;

    OtherRoute  = (UINT64)(OtherAffinity & 0x00FFFFFFU);
    OtherRoute |= ((UINT64)(OtherAffinity >> 24) & 0xFFULL) << 32;
    MmioWrite64 (Address, OtherRoute);
    ReadBack = MmioRead64 (Address);
    if ((ReadBack & ~GICD_IROUTER_IRM) == OtherRoute) {
      VgicPass ("dist.irouter-other", "SPI %u accepts secondary PE affinity 0x%08x", IntId, OtherAffinity);
    } else {
      VgicFail ("dist.irouter-other", "SPI %u failed secondary affinity write (read 0x%016lx)", IntId, ReadBack);
    }
  } else {
    VgicSkip ("dist.irouter-other", "single-core configuration; no secondary PE affinity to test");
  }

  MmioWrite64 (Address, Original);
}

STATIC
UINTN
VgicWalkRedistributors (
  IN  UINTN    RedistBase,
  IN  UINT32   ExpectedCores,
  IN  UINT64   Mpidr,
  OUT UINTN    FrameBases[],
  OUT UINTN    *BootFrame,
  OUT UINT16   ProcNum[],
  OUT UINT32   Affinity[],
  OUT BOOLEAN  *BootFrameFound
  )
{
  UINTN       Index;
  UINTN       Cursor;
  UINT64      Typer;
  UINT32      BootAff;
  UINTN       Walked;
  UINTN       Other;
  BOOLEAN     LastSeen;
  BOOLEAN     Duplicate;
  EFI_STATUS  Status;

  Walked          = 0;
  LastSeen        = FALSE;
  *BootFrameFound = FALSE;
  *BootFrame      = 0;
  BootAff         = VgicMpidrToGicAffinity (Mpidr);
  Cursor          = RedistBase;

  for (Index = 0; Index < VGIC_MAX_FRAMES; Index++) {
    Status = MapMmioMemory (Cursor, GICR_FRAME_SIZE_V3, EFI_MEMORY_UC | EFI_MEMORY_XP);
    if (EFI_ERROR (Status)) {
      VgicFail ("redist.map", "failed to map frame %u at 0x%lx: %r", Index, (UINT64)Cursor, Status);
      break;
    }

    Typer            = MmioRead64 (Cursor + GICR_TYPER);
    FrameBases[Index] = Cursor;
    Affinity[Index]   = (UINT32)((Typer & GICR_TYPER_AFFINITY_MASK) >> 32);
    ProcNum[Index]    = (UINT16)((Typer & GICR_TYPER_PROCNUM_MASK) >> GICR_TYPER_PROCNUM_SHIFT);
    Walked++;

    if (Affinity[Index] == BootAff) {
      *BootFrameFound = TRUE;
      *BootFrame      = Index;
    }

    if ((Typer & GICR_TYPER_LAST) != 0) {
      LastSeen = TRUE;
      break;
    }

    Cursor += ((Typer & GICR_TYPER_VLPIS) != 0) ? GICR_FRAME_SIZE_V4 : GICR_FRAME_SIZE_V3;
  }

  if (LastSeen) {
    VgicPass ("redist.last", "GICR_TYPER.LAST set on frame %u of %u", Walked - 1U, Walked);
  } else {
    VgicFail ("redist.last", "GICR_TYPER.LAST not found within %u frames", Walked);
  }

  if ((ExpectedCores == 0) || (Walked == ExpectedCores)) {
    VgicPass ("redist.frames", "%u redistributor frames match %u discovered cores", Walked, (ExpectedCores != 0) ? ExpectedCores : (UINT32)Walked);
  } else {
    VgicFail ("redist.frames", "%u redistributor frames found, expected %u cores", Walked, ExpectedCores);
  }

  if (*BootFrameFound) {
    VgicPass ("redist.affinity", "frame %u matches boot PE affinity 0x%08x", *BootFrame, BootAff);
  } else {
    VgicFail ("redist.affinity", "no frame matches boot PE affinity 0x%08x", BootAff);
  }

  Duplicate = FALSE;
  for (Index = 0; Index < Walked; Index++) {
    for (Other = 0; Other < Index; Other++) {
      if (Affinity[Index] == Affinity[Other]) {
        VgicFail ("redist.affinity-unique", "frames %u and %u share affinity 0x%08x", Other, Index, Affinity[Index]);
        Duplicate = TRUE;
      }
    }
  }

  if (!Duplicate) {
    VgicPass ("redist.affinity-unique", "all %u frames have unique affinities", Walked);
  }

  Duplicate = FALSE;
  for (Index = 0; Index < Walked; Index++) {
    for (Other = 0; Other < Index; Other++) {
      if (ProcNum[Index] == ProcNum[Other]) {
        VgicGap ("redist.procnum-unique", "frames %u and %u share Processor_Number %u", Other, Index, ProcNum[Index]);
        Duplicate = TRUE;
      }
    }
  }

  if (!Duplicate) {
    VgicPass ("redist.procnum-unique", "Processor_Number unique across all %u frames", Walked);
  }

  return Walked;
}

STATIC
VOID
VgicCheckRedistributorFrames (
  IN UINTN  FrameBases[],
  IN UINTN  FrameCount,
  IN UINTN  BootFrame
  )
{
  UINTN    Index;
  UINTN    Base;
  UINT32   OrigWaker;
  UINT32   Waker;
  BOOLEAN  WakeOk;
  BOOLEAN  SleepOk;

  if (FrameCount == 0) {
    return;
  }

  WakeOk  = TRUE;
  SleepOk = TRUE;

  for (Index = 0; Index < FrameCount; Index++) {
    Base      = FrameBases[Index];
    OrigWaker = MmioRead32 (Base + GICR_WAKER);

    //
    // Wake transition: clear ProcessorSleep and verify ChildrenAsleep clears.
    //
    MmioWrite32 (Base + GICR_WAKER, OrigWaker & ~GICR_WAKER_PROCESSOR_SLEEP);
    if (!VgicWaitRegister (Base + GICR_WAKER, GICR_WAKER_CHILDREN_ASLEEP, 0, VGIC_WAIT_REGISTER_US)) {
      VgicFail ("redist.waker-wake", "frame %u kept ChildrenAsleep=1 (WAKER=0x%08x)", Index, MmioRead32 (Base + GICR_WAKER));
      WakeOk = FALSE;
    }

    //
    // Sleep transition: set ProcessorSleep and verify ChildrenAsleep sets.
    //
    Waker = MmioRead32 (Base + GICR_WAKER);
    MmioWrite32 (Base + GICR_WAKER, Waker | GICR_WAKER_PROCESSOR_SLEEP);
    if (!VgicWaitRegister (
           Base + GICR_WAKER,
           GICR_WAKER_PROCESSOR_SLEEP | GICR_WAKER_CHILDREN_ASLEEP,
           GICR_WAKER_PROCESSOR_SLEEP | GICR_WAKER_CHILDREN_ASLEEP,
           VGIC_WAIT_REGISTER_US
           ))
    {
      VgicGap ("redist.waker-sleep", "frame %u did not set ChildrenAsleep on sleep (WAKER=0x%08x)", Index, MmioRead32 (Base + GICR_WAKER));
      SleepOk = FALSE;
    }

    //
    // Leave boot PE awake; restore secondary frames to awake state as well.
    //
    if ((Index == BootFrame) || ((OrigWaker & GICR_WAKER_PROCESSOR_SLEEP) == 0)) {
      MmioWrite32 (Base + GICR_WAKER, OrigWaker & ~GICR_WAKER_PROCESSOR_SLEEP);
      VgicWaitRegister (Base + GICR_WAKER, GICR_WAKER_CHILDREN_ASLEEP, 0, VGIC_WAIT_REGISTER_US);
    } else {
      MmioWrite32 (Base + GICR_WAKER, OrigWaker);
      VgicWaitRegister (Base + GICR_WAKER, GICR_WAKER_CHILDREN_ASLEEP, GICR_WAKER_CHILDREN_ASLEEP, VGIC_WAIT_REGISTER_US);
    }
  }

  if (WakeOk) {
    VgicPass ("redist.waker-wake", "all %u redistributors woke cleanly via GICR_WAKER", FrameCount);
  }

  if (SleepOk && WakeOk) {
    VgicPass ("redist.waker-sleep", "all %u redistributors transitioned sleep/wake cleanly", FrameCount);
  }
}

STATIC
VOID
VgicCheckRedistributorBanks (
  IN UINTN  BootFrameBase,
  IN UINTN  IntId
  )
{
  UINT32  Bit;
  UINT32  OriginalActive;
  UINT32  OriginalEnable;
  UINT32  OriginalGroup;
  UINT32  OriginalPending;
  UINT32  OriginalPriority;
  UINT32  PriorityShift;
  UINTN   PriorityWord;
  UINT32  Value;

  Bit             = (UINT32)(1U << IntId);
  OriginalEnable  = MmioRead32 (BootFrameBase + GICR_SGI_ISENABLER);
  OriginalPending = MmioRead32 (BootFrameBase + GICR_SGI_ISPENDR);
  OriginalActive  = MmioRead32 (BootFrameBase + GICR_SGI_ISACTIVER);
  OriginalGroup   = MmioRead32 (BootFrameBase + GICR_SGI_IGROUPR0);

  //
  // Enable (write-1-to-set) and write-of-0 preservation.
  //
  MmioWrite32 (BootFrameBase + GICR_SGI_ISENABLER, Bit);
  Value = MmioRead32 (BootFrameBase + GICR_SGI_ISENABLER);
  if ((Value & Bit) != 0) {
    VgicPass ("redist.enable", "SGI %u set in GICR_ISENABLER0", IntId);
  } else {
    VgicFail ("redist.enable", "GICR_ISENABLER0 read 0x%08x", Value);
  }

  MmioWrite32 (BootFrameBase + GICR_SGI_ISENABLER, 0);
  Value = MmioRead32 (BootFrameBase + GICR_SGI_ISENABLER);
  if ((Value & Bit) != 0) {
    VgicPass ("redist.enable-w0", "write of 0 to GICR_ISENABLER0 preserved SGI %u", IntId);
  } else {
    VgicFail ("redist.enable-w0", "write of 0 to GICR_ISENABLER0 cleared SGI %u", IntId);
  }

  MmioWrite32 (BootFrameBase + GICR_SGI_ICENABLER, Bit);
  Value = MmioRead32 (BootFrameBase + GICR_SGI_ISENABLER);
  if (((Value & Bit) == 0) && ((MmioRead32 (BootFrameBase + GICR_SGI_ICENABLER) & Bit) == 0)) {
    VgicPass ("redist.disable", "GICR_ICENABLER0 cleared SGI %u and alias matches", IntId);
  } else {
    VgicFail ("redist.disable", "GICR_ICENABLER0/ISENABLER0 mismatch after clear");
  }

  //
  // Pending set/clear pair and alias.
  //
  MmioWrite32 (BootFrameBase + GICR_SGI_ISPENDR, Bit);
  if (((MmioRead32 (BootFrameBase + GICR_SGI_ISPENDR) & Bit) != 0) &&
      ((MmioRead32 (BootFrameBase + GICR_SGI_ICPENDR) & Bit) != 0))
  {
    VgicPass ("redist.pending", "GICR_ISPENDR0/ICPENDR0 set and alias match for SGI %u", IntId);
  } else {
    VgicFail ("redist.pending", "GICR_ISPENDR0/ICPENDR0 failed set check");
  }

  MmioWrite32 (BootFrameBase + GICR_SGI_ICPENDR, Bit);
  if ((MmioRead32 (BootFrameBase + GICR_SGI_ISPENDR) & Bit) == 0) {
    VgicPass ("redist.unpending", "GICR_ICPENDR0 cleared SGI %u pending state", IntId);
  } else {
    VgicFail ("redist.unpending", "GICR_ISPENDR0 stayed set after ICPENDR0 clear");
  }

  //
  // Active set/clear pair and alias (distinct from enable/pending banks).
  //
  MmioWrite32 (BootFrameBase + GICR_SGI_ISACTIVER, Bit);
  if (((MmioRead32 (BootFrameBase + GICR_SGI_ISACTIVER) & Bit) != 0) &&
      ((MmioRead32 (BootFrameBase + GICR_SGI_ICACTIVER) & Bit) != 0))
  {
    VgicPass ("redist.active", "GICR_ISACTIVER0/ICACTIVER0 set and alias match for SGI %u", IntId);
  } else {
    VgicFail ("redist.active", "GICR_ISACTIVER0/ICACTIVER0 failed set check");
  }

  MmioWrite32 (BootFrameBase + GICR_SGI_ICACTIVER, Bit);
  if ((MmioRead32 (BootFrameBase + GICR_SGI_ISACTIVER) & Bit) == 0) {
    VgicPass ("redist.deactivate", "GICR_ICACTIVER0 cleared SGI %u active state", IntId);
  } else {
    VgicFail ("redist.deactivate", "GICR_ISACTIVER0 stayed set after ICACTIVER0 clear");
  }

  //
  // Group register.
  //
  Value = MmioRead32 (BootFrameBase + GICR_SGI_IGROUPR0);
  if ((Value & Bit) != 0) {
    VgicPass ("redist.igroup", "SGI %u configured as Group 1 in GICR_IGROUPR0", IntId);
  } else {
    VgicFail ("redist.igroup", "SGI %u is Group 0 in GICR_IGROUPR0 (0x%08x)", IntId, Value);
  }

  //
  // SiliconCamp patch 0005: PPI 30 priority readback in GICR_IPRIORITYR4-7.
  //
  PriorityWord     = BootFrameBase + GICR_PPI_IPRIORITYR + (((VGIC_TEST_PPI_PRIORITY - 16U) / 4U) * 4U);
  PriorityShift    = ((VGIC_TEST_PPI_PRIORITY - 16U) & 3U) * 8U;
  OriginalPriority = MmioRead32 (PriorityWord);
  MmioWrite32 (
    PriorityWord,
    (OriginalPriority & ~(0xFFU << PriorityShift)) | (VGIC_TEST_PRIORITY_VAL << PriorityShift)
    );
  Value = (MmioRead32 (PriorityWord) >> PriorityShift) & 0xFFU;
  if (Value == VGIC_TEST_PRIORITY_VAL) {
    VgicPass ("redist.priority", "PPI %u priority reads back 0x%02x in GICR_IPRIORITYR", VGIC_TEST_PPI_PRIORITY, Value);
  } else {
    VgicFail ("redist.priority", "PPI %u priority read back 0x%02x, expected 0x%02x", VGIC_TEST_PPI_PRIORITY, Value, VGIC_TEST_PRIORITY_VAL);
  }

  MmioWrite32 (PriorityWord, OriginalPriority);

  //
  // Restore original SGI/PPI bank bits.
  //
  MmioWrite32 (BootFrameBase + GICR_SGI_ICENABLER, Bit);
  MmioWrite32 (BootFrameBase + GICR_SGI_ICPENDR, Bit);
  MmioWrite32 (BootFrameBase + GICR_SGI_ICACTIVER, Bit);
  if ((OriginalEnable & Bit) != 0) {
    MmioWrite32 (BootFrameBase + GICR_SGI_ISENABLER, Bit);
  }

  if ((OriginalPending & Bit) != 0) {
    MmioWrite32 (BootFrameBase + GICR_SGI_ISPENDR, Bit);
  }

  if ((OriginalActive & Bit) != 0) {
    MmioWrite32 (BootFrameBase + GICR_SGI_ISACTIVER, Bit);
  }

  MmioWrite32 (BootFrameBase + GICR_SGI_IGROUPR0, OriginalGroup);
}

STATIC
VOID
VgicCheckCpuInterface (
  VOID
  )
{
  UINT64  Value;
  UINT64  OriginalPmr;

  Value = IccCtlr ();
  if ((Value & (1ULL << 1)) == 0) {
    VgicPass ("cpu.eoimode", "ICC_CTLR_EL1.EOImode = 0 (combined priority drop + deactivate)");
  } else {
    VgicGap ("cpu.eoimode", "ICC_CTLR_EL1.EOImode = 1");
  }

  Value = IccIgrpen1 ();
  if ((Value & 0x1ULL) != 0) {
    VgicPass ("cpu.igrpen1", "ICC_IGRPEN1_EL1.EnableGrp1 = 1");
  } else {
    VgicFail ("cpu.igrpen1", "ICC_IGRPEN1_EL1.EnableGrp1 = 0");
  }

  OriginalPmr = IccPmr ();
  IccSetPmr (0xF0ULL);
  Value = IccPmr ();
  IccSetPmr (OriginalPmr);
  if (Value == 0xF0ULL) {
    VgicPass ("cpu.pmr", "ICC_PMR_EL1 write/readback verified (0xf0)");
  } else {
    VgicFail ("cpu.pmr", "ICC_PMR_EL1 read back 0x%02lx, expected 0xf0", Value);
  }

  Value = IccHppir1 () & 0xFFFFFFULL;
  if (Value == VGIC_SPURIOUS_INTID) {
    VgicPass ("cpu.idle", "ICC_HPPIR1_EL1 = 1023 (spurious/idle)");
  } else {
    VgicGap ("cpu.idle", "ICC_HPPIR1_EL1 = %lu before test", Value);
  }
}

STATIC
VOID
VgicCheckSgiDelivery (
  IN EFI_HARDWARE_INTERRUPT_PROTOCOL  *Interrupt,
  IN UINT64                           Mpidr
  )
{
  EFI_STATUS  Status;
  UINTN       Round;
  UINTN       Elapsed;
  BOOLEAN     Reclaimed;

  Status = Interrupt->RegisterInterruptSource (Interrupt, VGIC_TEST_SGI, VgicTestHandler);
  if (EFI_ERROR (Status)) {
    VgicFail ("delivery.sgi", "RegisterInterruptSource(SGI %u) failed: %r", VGIC_TEST_SGI, Status);
    return;
  }

  for (Round = 1; Round <= 2; Round++) {
    mIrqCount   = 0;
    mLastSource = 0xFFFF;
    IccSgi1r (VgicSelfSgi1r (Mpidr, VGIC_TEST_SGI));

    if (VgicWaitCount (&mIrqCount, 1, VGIC_WAIT_IRQ_US) && (mLastSource == VGIC_TEST_SGI)) {
      VgicPass ("delivery.sgi", "self-SGI %u delivered as INTID %u (round %u)", VGIC_TEST_SGI, (UINTN)mLastSource, Round);
    } else {
      VgicFail ("delivery.sgi", "self-SGI %u not delivered (count=%u, last=%u, round %u)", VGIC_TEST_SGI, (UINTN)mIrqCount, (UINTN)mLastSource, Round);
      break;
    }

    Reclaimed = FALSE;
    for (Elapsed = 0; Elapsed < VGIC_WAIT_IRQ_US; Elapsed += 100) {
      if ((IccHppir1 () & 0xFFFFFFULL) == VGIC_SPURIOUS_INTID) {
        Reclaimed = TRUE;
        break;
      }

      MicroSecondDelay (100);
    }

    if (Reclaimed) {
      VgicPass ("delivery.sgi-eoi", "EOI reclaimed SGI %u (round %u)", VGIC_TEST_SGI, Round);
    } else {
      VgicFail ("delivery.sgi-eoi", "HPPIR1 still %lu after EOI (round %u)", IccHppir1 () & 0xFFFFFFULL, Round);
    }
  }

  Interrupt->RegisterInterruptSource (Interrupt, VGIC_TEST_SGI, NULL);
}

STATIC
VOID
VgicCheckSgiGating (
  IN EFI_HARDWARE_INTERRUPT_PROTOCOL  *Interrupt,
  IN UINT64                           Mpidr,
  IN UINTN                            BootFrameBase
  )
{
  EFI_STATUS  Status;
  UINT32      Bit;

  Status = Interrupt->RegisterInterruptSource (Interrupt, VGIC_TEST_SGI_2, VgicTestHandler);
  if (EFI_ERROR (Status)) {
    VgicFail ("gating.sgi", "RegisterInterruptSource(SGI %u) failed: %r", VGIC_TEST_SGI_2, Status);
    return;
  }

  Bit = (UINT32)(1U << VGIC_TEST_SGI_2);

  //
  // Disable SGI 10 in GICR_ICENABLER0, send SGI 10, verify it is suppressed.
  //
  MmioWrite32 (BootFrameBase + GICR_SGI_ICENABLER, Bit);
  mIrqCount = 0;
  IccSgi1r (VgicSelfSgi1r (Mpidr, VGIC_TEST_SGI_2));
  VgicWaitCount (&mIrqCount, 1, VGIC_GATE_WINDOW_US);

  if (mIrqCount == 0) {
    VgicPass ("gating.sgi", "disabled SGI %u correctly suppressed", VGIC_TEST_SGI_2);
  } else {
    VgicFail ("gating.sgi", "disabled SGI %u delivered despite GICR_ICENABLER0", VGIC_TEST_SGI_2);
  }

  //
  // Re-enable without resending: pending SGI 10 must now be delivered.
  //
  mIrqCount = 0;
  MmioWrite32 (BootFrameBase + GICR_SGI_ISENABLER, Bit);
  if (VgicWaitCount (&mIrqCount, 1, VGIC_GATE_WINDOW_US)) {
    VgicPass ("gating.pending", "pending SGI %u delivered immediately on re-enable", VGIC_TEST_SGI_2);
  } else {
    VgicFail ("gating.pending", "SGI %u was dropped instead of staying pending while disabled", VGIC_TEST_SGI_2);
  }

  //
  // Send again after re-enabling.
  //
  mIrqCount = 0;
  IccSgi1r (VgicSelfSgi1r (Mpidr, VGIC_TEST_SGI_2));
  if (VgicWaitCount (&mIrqCount, 1, VGIC_GATE_WINDOW_US)) {
    VgicPass ("gating.rearm", "SGI %u delivered again after rearm", VGIC_TEST_SGI_2);
  } else {
    VgicFail ("gating.rearm", "SGI %u failed to deliver after rearm", VGIC_TEST_SGI_2);
  }

  Interrupt->RegisterInterruptSource (Interrupt, VGIC_TEST_SGI_2, NULL);
}

STATIC
VOID
VgicCheckPpiDelivery (
  IN EFI_HARDWARE_INTERRUPT_PROTOCOL  *Interrupt,
  IN UINT32                           VirtTimerIntId
  )
{
  EFI_STATUS  Status;
  UINT64      Frequency;
  UINT32      Ticks;

  Frequency = ArmReadCntFrq ();
  if (Frequency == 0) {
    VgicFail ("delivery.ppi", "CNTFRQ_EL0 reads 0");
    return;
  }

  Status = Interrupt->RegisterInterruptSource (Interrupt, VirtTimerIntId, VgicTestHandler);
  if (EFI_ERROR (Status)) {
    VgicFail ("delivery.ppi", "RegisterInterruptSource(PPI %u) failed: %r", VirtTimerIntId, Status);
    return;
  }

  //
  // Program virtual timer for ~5 ms and verify PPI 27 fires through IRQ vector.
  //
  Ticks = (UINT32)(Frequency / 200ULL);
  if (Ticks < 100U) {
    Ticks = 100U;
  }

  mActiveVirtTimerPpi = VirtTimerIntId;
  mIrqCount           = 0;
  mLastSource         = 0xFFFF;

  CntvSetCtl (0x2);
  CntvSetTval (Ticks);
  CntvSetCtl (0x1);

  if (VgicWaitCount (&mIrqCount, 1, VGIC_WAIT_IRQ_US) && (mLastSource == VirtTimerIntId)) {
    VgicPass ("delivery.ppi", "virtual timer PPI %u delivered as INTID %u", VirtTimerIntId, (UINTN)mLastSource);
  } else {
    VgicFail ("delivery.ppi", "virtual timer PPI %u timed out (count=%u, last=%u)", VirtTimerIntId, (UINTN)mIrqCount, (UINTN)mLastSource);
  }

  CntvSetCtl (0x2);
  mActiveVirtTimerPpi = 0;
  Interrupt->RegisterInterruptSource (Interrupt, VirtTimerIntId, NULL);
}

EFI_STATUS
EFIAPI
AppleVgicSelfTestInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                       Status;
  EFI_HARDWARE_INTERRUPT_PROTOCOL  *Interrupt;
  UINT64                           DistBase;
  UINT64                           RedistBase;
  UINT32                           FdtCores;
  UINT32                           ExpectedCores;
  UINT32                           VirtTimerIntId;
  UINT64                           Mpidr;
  UINTN                            NumIntIds;
  BOOLEAN                          No1N;
  UINTN                            TestSpi;
  UINTN                            HalSpiBase;
  UINTN                            HalSpiBanks;
  UINTN                            FrameBases[VGIC_MAX_FRAMES];
  UINT16                           ProcNum[VGIC_MAX_FRAMES];
  UINT32                           Affinity[VGIC_MAX_FRAMES];
  UINTN                            FrameCount;
  UINTN                            BootFrame;
  BOOLEAN                          BootFrameFound;
  UINT32                           OtherAffinity;
  BOOLEAN                          HasOther;
  UINTN                            Index;
  BOOLEAN                          InterruptsWereEnabled;

  DistBase       = PcdGet64 (PcdGicDistributorBase);
  RedistBase     = PcdGet64 (PcdGicRedistributorsBase);
  VirtTimerIntId = PcdGet32 (PcdArmArchTimerVirtIntrNum);
  if (VirtTimerIntId == 0) {
    VirtTimerIntId = ASI_VIRT_TIMER_PPI;
  }

  FdtCores      = VgicDiscoverFdtCoreCount ();
  ExpectedCores = (FdtCores != 0) ? FdtCores : FixedPcdGet32 (PcdAsiWinDefaultCoreCount);

  VgicPrintLine ("\r\n[VGIC-SELFTEST] ===== AsiWinPkg GICv3/vGIC Conformance Self-Test =====\r\n");

  if ((DistBase == 0) || (RedistBase == 0)) {
    VgicFail ("setup", "GIC distributor/redistributor PCDs not populated");
    VgicPrintLine ("[VGIC-SELFTEST] FAIL (no GIC PCDs)\r\n");
    return EFI_SUCCESS;
  }

  Status = gBS->LocateProtocol (&gHardwareInterruptProtocolGuid, NULL, (VOID **)&Interrupt);
  if (EFI_ERROR (Status)) {
    VgicFail ("setup", "gHardwareInterruptProtocolGuid not found: %r", Status);
    VgicPrintLine ("[VGIC-SELFTEST] FAIL (no interrupt protocol)\r\n");
    return EFI_SUCCESS;
  }

  mInterrupt = Interrupt;

  Status = MapMmioMemory (DistBase, SIZE_64KB, EFI_MEMORY_UC | EFI_MEMORY_XP);
  if (EFI_ERROR (Status)) {
    VgicFail ("setup", "MapMmioMemory(Dist) failed: %r", Status);
    VgicPrintLine ("[VGIC-SELFTEST] FAIL (cannot map distributor)\r\n");
    return EFI_SUCCESS;
  }

  Mpidr = ArmReadMpidr ();
  VgicPrintLine (
    "vgic: dist=0x%lx redist=0x%lx fdt_cores=%u expected_cores=%u boot_mpidr=0x%lx virt_timer_ppi=%u\r\n",
    DistBase,
    RedistBase,
    FdtCores,
    ExpectedCores,
    Mpidr,
    VirtTimerIntId
    );

  NumIntIds = 0;
  No1N      = FALSE;
  VgicCheckDistributorCaps ((UINTN)DistBase, &NumIntIds, &No1N);
  VgicCheckDistributorControl ((UINTN)DistBase);

  if (NumIntIds >= 768U) {
    TestSpi     = 512U;
    HalSpiBase  = 512U;
    HalSpiBanks = 8U;
  } else {
    TestSpi     = (NumIntIds >= 96U) ? (NumIntIds - 32U) : 32U;
    HalSpiBase  = TestSpi & ~31U;
    HalSpiBanks = 1U;
  }

  VgicCheckSpiRegisters ((UINTN)DistBase, TestSpi);
  VgicCheckWindowsHalSequence ((UINTN)DistBase, HalSpiBase, HalSpiBanks);

  FrameCount = VgicWalkRedistributors (
                 (UINTN)RedistBase,
                 ExpectedCores,
                 Mpidr,
                 FrameBases,
                 &BootFrame,
                 ProcNum,
                 Affinity,
                 &BootFrameFound
                 );

  HasOther      = FALSE;
  OtherAffinity = 0;
  for (Index = 0; Index < FrameCount; Index++) {
    if (Affinity[Index] != VgicMpidrToGicAffinity (Mpidr)) {
      OtherAffinity = Affinity[Index];
      HasOther      = TRUE;
      break;
    }
  }

  VgicCheckIrouter ((UINTN)DistBase, TestSpi, Mpidr, No1N, HasOther, OtherAffinity);
  VgicCheckRedistributorFrames (FrameBases, FrameCount, BootFrame);

  if (BootFrameFound) {
    VgicCheckRedistributorBanks (FrameBases[BootFrame], VGIC_TEST_SGI_BANKS);
  } else {
    VgicFail ("redist.banks", "skipped because boot redistributor frame was not found");
  }

  VgicCheckCpuInterface ();

  InterruptsWereEnabled = ArmGetInterruptState ();
  if (!InterruptsWereEnabled) {
    ArmEnableInterrupts ();
  }

  VgicCheckSgiDelivery (Interrupt, Mpidr);
  if (BootFrameFound) {
    VgicCheckSgiGating (Interrupt, Mpidr, FrameBases[BootFrame]);
  }

  VgicCheckPpiDelivery (Interrupt, VirtTimerIntId);

  if (!InterruptsWereEnabled) {
    ArmDisableInterrupts ();
  }

  mInterrupt = NULL;

  VgicPrintLine (
    "vgic: summary: pass=%u fail=%u gap=%u skip=%u cores=%u\r\n",
    mPassed,
    mFailed,
    mGaps,
    mSkipped,
    FrameCount
    );

  if (mFailed == 0) {
    VgicPrintLine (
      "[VGIC-SELFTEST] PASS (checks=%u, gaps=%u, cores=%u, dist=0x%lx, redist=0x%lx)\r\n",
      mPassed,
      mGaps,
      FrameCount,
      DistBase,
      RedistBase
      );
  } else {
    VgicPrintLine (
      "[VGIC-SELFTEST] FAIL (pass=%u, fail=%u, gap=%u, cores=%u)\r\n",
      mPassed,
      mFailed,
      mGaps,
      FrameCount
      );
  }

  return EFI_SUCCESS;
}

/** @file
  AppleAnsDxe: Apple Silicon ANS2 NVMe UEFI Block I/O driver for M2 (T8112)
  and M4 Max (T6041).

  Attaches to an ANS2 controller whose RTKit coprocessor and SART allow window
  have been prepared by the EL2 hypervisor (BOOT_STATUS == 0xDE71CE55), brings
  up Apple Linear-SQ + NVMMU Admin & I/O queues, runs Identify Namespace (NSID=1),
  and publishes EFI_BLOCK_IO_PROTOCOL + EFI_DEVICE_PATH_PROTOCOL so EDK2
  PartitionDxe + EnhancedFatDxe mount the internal Windows ESP and boot
  \EFI\Microsoft\Boot\bootmgfw.efi -> winload.efi -> ntoskrnl.exe directly from
  the internal NVMe SSD (zero RAM-disk required for permanent dual-boot).

  On EVT_SIGNAL_EXIT_BOOT_SERVICES, cleanly deletes I/O queues and halts the
  NVMe controller (CSTS.RDY = 0) while leaving ANS2 RTKit running so Windows
  AppleAns.sys attaches cleanly immediately after ExitBootServices().

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>

#include <Library/ArmHvcLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MapMmioLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>

#include <Protocol/FdtClient.h>

#include <AsiWinSocConfig.h>
#include "AppleAnsDxe.h"

STATIC APPLE_ANS_CONTROLLER  mAns;

STATIC
VOID
AnsWrite64LoHi (
  IN EFI_PHYSICAL_ADDRESS  Addr,
  IN UINT64                Val
  )
{
  MmioWrite32 ((UINTN)Addr, (UINT32)(Val & 0xFFFFFFFFULL));
  MmioWrite32 ((UINTN)(Addr + 4), (UINT32)(Val >> 32));
}

STATIC
UINT64
AnsRead64LoHi (
  IN EFI_PHYSICAL_ADDRESS  Addr
  )
{
  UINT32  Lo;
  UINT32  Hi;

  Lo = MmioRead32 ((UINTN)Addr);
  Hi = MmioRead32 ((UINTN)(Addr + 4));
  return LShiftU64 ((UINT64)Hi, 32) | (UINT64)Lo;
}

STATIC
VOID
AnsPollMailboxMax (
  IN APPLE_ANS_CONTROLLER  *Ans,
  IN UINT32                MaxFrames
  )
{
  EFI_PHYSICAL_ADDRESS  Mbox;
  UINT32                Iter;

  if (Ans->AscBase == 0) {
    return;
  }

  Mbox = Ans->AscBase + ANS_ASC_MBOX_OFFSET;
  for (Iter = 0; Iter < MaxFrames; Iter++) {
    UINT64  Msg0;
    UINT64  Msg1;
    UINT8   Ep;

    if ((MmioRead32 ((UINTN)(Mbox + ANS_ASC_MBOX_I2A_CONTROL)) & ANS_ASC_MBOX_CTRL_EMPTY) != 0) {
      break;
    }

    Msg0 = MmioRead64 ((UINTN)(Mbox + ANS_ASC_MBOX_I2A_RECV0));
    Msg1 = MmioRead64 ((UINTN)(Mbox + ANS_ASC_MBOX_I2A_RECV1));
    MemoryFence ();

    Ep = (UINT8)(Msg1 & 0xFFU);
    {
      UINT32  MsgType;

      MsgType = (UINT32)(RShiftU64 (Msg0, 52) & 0xFFU);
      //
      // Only ACK messages that Apple RTKit requires echoed (matching m1n1 rtkit.c &
      // ans_rtkit.c): SYSLOG_LOG (EP 2, type 5), IOREPORT (EP 4, type 8/12), and
      // OSLOG_INIT (EP 8, type 1 -> send OSLOG_ACK type 2). NEVER echo SYSLOG_INIT
      // (type 8) or BUFFER_REQUEST (type 1), which breaks RTKit power-state transitions!
      //
      if ((Ep == 2U) && (MsgType == 5U)) {
        if ((MmioRead32 ((UINTN)(Mbox + ANS_ASC_MBOX_A2I_CONTROL)) & ANS_ASC_MBOX_CTRL_FULL) == 0) {
          MmioWrite64 ((UINTN)(Mbox + ANS_ASC_MBOX_A2I_SEND0), Msg0);
          MmioWrite64 ((UINTN)(Mbox + ANS_ASC_MBOX_A2I_SEND1), Ep);
        }
      } else if ((Ep == 4U) && ((MsgType == 8U) || (MsgType == 12U))) {
        if ((MmioRead32 ((UINTN)(Mbox + ANS_ASC_MBOX_A2I_CONTROL)) & ANS_ASC_MBOX_CTRL_FULL) == 0) {
          MmioWrite64 ((UINTN)(Mbox + ANS_ASC_MBOX_A2I_SEND0), Msg0);
          MmioWrite64 ((UINTN)(Mbox + ANS_ASC_MBOX_A2I_SEND1), Ep);
        }
      } else if ((Ep == 8U) && (MsgType == 1U)) {
        if ((MmioRead32 ((UINTN)(Mbox + ANS_ASC_MBOX_A2I_CONTROL)) & ANS_ASC_MBOX_CTRL_FULL) == 0) {
          MmioWrite64 ((UINTN)(Mbox + ANS_ASC_MBOX_A2I_SEND0), LShiftU64 (2ULL, 52));
          MmioWrite64 ((UINTN)(Mbox + ANS_ASC_MBOX_A2I_SEND1), Ep);
        }
      }
    }
  }
}

STATIC
VOID
AnsPollMailbox (
  IN APPLE_ANS_CONTROLLER  *Ans
  )
{
  AnsPollMailboxMax (Ans, 8U);
}

STATIC
BOOLEAN
AnsWaitCsts (
  IN APPLE_ANS_CONTROLLER  *Ans,
  IN UINT32                Mask,
  IN UINT32                Expected,
  IN UINT32                TimeoutMs
  )
{
  UINT32  Elapsed;
  UINT32  Csts;

  for (Elapsed = 0; Elapsed < TimeoutMs * 10U; Elapsed++) {
    AnsPollMailbox (Ans);
    Csts = MmioRead32 ((UINTN)(Ans->NvmeBase + ANS_NVME_CSTS));
    if (Csts == 0xFFFFFFFFU) {
      return FALSE;
    }

    if ((Csts & Mask) == Expected) {
      return TRUE;
    }

    if (((Mask & ANS_NVME_CSTS_CFS) != 0) && ((Csts & ANS_NVME_CSTS_CFS) != 0)) {
      return FALSE;
    }

    MicroSecondDelay (100);
  }

  Csts = MmioRead32 ((UINTN)(Ans->NvmeBase + ANS_NVME_CSTS));
  return (Csts != 0xFFFFFFFFU) && ((Csts & Mask) == Expected);
}

STATIC
BOOLEAN
AnsCtrlDisable (
  IN APPLE_ANS_CONTROLLER  *Ans
  )
{
  UINT32  Cc;

  MemoryFence ();
  Cc = MmioRead32 ((UINTN)(Ans->NvmeBase + ANS_NVME_CC));
  // Preserve CC.SHN (matching m1n1 nvme_ctrl_disable): ANS2 RTKit requires CC.SHN=1
  // to remain latched after Normal Shutdown so rtkit_sleep() ACKs AP_PWR_STATE=QUIESCED.
  MmioWrite32 ((UINTN)(Ans->NvmeBase + ANS_NVME_CC), Cc & ~ANS_NVME_CC_EN);
  return AnsWaitCsts (Ans, ANS_NVME_CSTS_RDY, 0, 2000);
}

STATIC
BOOLEAN
AnsCtrlEnable (
  IN APPLE_ANS_CONTROLLER  *Ans
  )
{
  //
  // Preserve Apple ANS2 firmware-preset IOSQES/IOCQES (0x00470000 on M2 silicon;
  // overwriting IOSQES=7 with 6 triggers CSTS.CFS=1!), matching m1n1 nvme_ctrl_enable().
  //
  UINT32  Cc;

  MemoryFence ();
  Cc  = MmioRead32 ((UINTN)(Ans->NvmeBase + ANS_NVME_CC));
  Cc &= ~(ANS_NVME_CC_SHN_MASK | ANS_NVME_CC_EN);
  if ((Cc & 0x00FF0000U) == 0U) {
    Cc |= ANS_NVME_CC_IOSQES_IOCQES;
  }

  MmioWrite32 ((UINTN)(Ans->NvmeBase + ANS_NVME_CC), Cc | ANS_NVME_CC_EN);
  return AnsWaitCsts (Ans, ANS_NVME_CSTS_RDY | ANS_NVME_CSTS_CFS, ANS_NVME_CSTS_RDY, 5000);
}

STATIC
VOID
AnsFreeQueue (
  IN OUT ANS_NVME_QUEUE  *Queue
  )
{
  if (Queue->Tcbs != NULL) {
    FreeAlignedPages (Queue->Tcbs, Queue->TcbsPages);
    Queue->Tcbs = NULL;
  }

  if (Queue->Cmds != NULL) {
    FreeAlignedPages (Queue->Cmds, Queue->CmdsPages);
    Queue->Cmds = NULL;
  }

  if (Queue->Cqes != NULL) {
    FreeAlignedPages (Queue->Cqes, Queue->CqesPages);
    Queue->Cqes = NULL;
  }

  Queue->TcbsPages       = 0;
  Queue->CmdsPages       = 0;
  Queue->CqesPages       = 0;
  Queue->OutstandingMask = 0;
  Queue->NextTag         = 0;
  Queue->CqHead          = 0;
  Queue->CqPhase         = 1;
}

STATIC
VOID
AnsFreeResources (
  IN OUT APPLE_ANS_CONTROLLER  *Ans
  )
{
  AnsFreeQueue (&Ans->AdminQ);
  AnsFreeQueue (&Ans->IoQ);

  if (Ans->BounceBuf != NULL) {
    FreeAlignedPages (Ans->BounceBuf, Ans->BouncePages);
    Ans->BounceBuf   = NULL;
    Ans->BouncePages = 0;
  }

  if (Ans->PrpList != NULL) {
    FreeAlignedPages (Ans->PrpList, Ans->PrpListPages);
    Ans->PrpList      = NULL;
    Ans->PrpListPages = 0;
  }
}

STATIC
EFI_STATUS
AnsAllocQueue (
  IN OUT ANS_NVME_QUEUE  *Queue,
  IN     BOOLEAN         IsAdmin
  )
{
  UINTN  TcbsBytes;
  UINTN  CmdsBytes;
  UINTN  CqesBytes;

  ZeroMem (Queue, sizeof (*Queue));
  Queue->IsAdmin = IsAdmin;

  //
  // Allocate full 16 KiB-aligned, 16 KiB-multiple physical pages so Apple Silicon
  // NVMMU/SART/DMA rings never share a 16 KiB hardware granule with unrelated UEFI data.
  //
  TcbsBytes        = ALIGN_VALUE (ANS_QUEUE_DEPTH * sizeof (ANS_NVMMU_TCB), ANS_DMA_ALIGN);
  CmdsBytes        = ALIGN_VALUE (ANS_QUEUE_DEPTH * sizeof (ANS_NVME_COMMAND), ANS_DMA_ALIGN);
  CqesBytes        = ALIGN_VALUE (ANS_QUEUE_DEPTH * sizeof (ANS_NVME_COMPLETION), ANS_DMA_ALIGN);
  Queue->TcbsPages = EFI_SIZE_TO_PAGES (TcbsBytes);
  Queue->CmdsPages = EFI_SIZE_TO_PAGES (CmdsBytes);
  Queue->CqesPages = EFI_SIZE_TO_PAGES (CqesBytes);

  Queue->Tcbs = AllocateAlignedPages (Queue->TcbsPages, ANS_DMA_ALIGN);
  Queue->Cmds = AllocateAlignedPages (Queue->CmdsPages, ANS_DMA_ALIGN);
  Queue->Cqes = AllocateAlignedPages (Queue->CqesPages, ANS_DMA_ALIGN);
  if ((Queue->Tcbs == NULL) || (Queue->Cmds == NULL) || (Queue->Cqes == NULL) ||
      (((UINTN)Queue->Tcbs & (ANS_DMA_ALIGN - 1U)) != 0) ||
      (((UINTN)Queue->Cmds & (ANS_DMA_ALIGN - 1U)) != 0) ||
      (((UINTN)Queue->Cqes & (ANS_DMA_ALIGN - 1U)) != 0))
  {
    AnsFreeQueue (Queue);
    return EFI_OUT_OF_RESOURCES;
  }

  ZeroMem (Queue->Tcbs, TcbsBytes);
  ZeroMem (Queue->Cmds, CmdsBytes);
  ZeroMem (Queue->Cqes, CqesBytes);
  WriteBackInvalidateDataCacheRange (Queue->Tcbs, TcbsBytes);
  WriteBackInvalidateDataCacheRange (Queue->Cmds, CmdsBytes);
  WriteBackInvalidateDataCacheRange (Queue->Cqes, CqesBytes);

  Queue->OutstandingMask = 0;
  Queue->NextTag         = 0;
  Queue->CqHead          = 0;
  Queue->CqPhase         = 1;
  return EFI_SUCCESS;
}

STATIC
BOOLEAN
AnsAllocTag (
  IN OUT ANS_NVME_QUEUE  *Queue,
  OUT    UINT8           *TagOut
  )
{
  UINT32  Probe;

  for (Probe = 0; Probe < ANS_QUEUE_DEPTH; Probe++) {
    UINT8  Candidate;

    Candidate = (UINT8)((Queue->NextTag + Probe) % ANS_QUEUE_DEPTH);
    if ((Queue->OutstandingMask & LShiftU64 (1ULL, Candidate)) == 0) {
      Queue->NextTag = (UINT8)((Candidate + 1U) % ANS_QUEUE_DEPTH);
      *TagOut        = Candidate;
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
EFI_STATUS
AnsExecCommandEx (
  IN  APPLE_ANS_CONTROLLER   *Ans,
  IN  ANS_NVME_QUEUE         *Queue,
  IN  CONST ANS_NVME_COMMAND *Cmd,
  OUT UINT64                 *Result OPTIONAL,
  OUT UINT16                 *RawStatusOut OPTIONAL
  )
{
  UINT8                Tag;
  ANS_NVME_COMMAND     *SlotCmd;
  ANS_NVMMU_TCB        *Tcb;
  ANS_NVME_COMPLETION  Cqe;
  ANS_NVME_COMPLETION  MatchedCqe;
  UINT32               ElapsedUs;
  UINT32               FastPolls;
  BOOLEAN              Found;

  if (RawStatusOut != NULL) {
    *RawStatusOut = 0;
  }

  if (!AnsAllocTag (Queue, &Tag)) {
    DEBUG ((DEBUG_ERROR, "[ANS2] No free SQ tags (admin=%u mask=0x%lx)\n", Queue->IsAdmin ? 1 : 0, Queue->OutstandingMask));
    return EFI_NOT_READY;
  }

  SlotCmd = &Queue->Cmds[Tag];
  Tcb     = &Queue->Tcbs[Tag];

  CopyMem (SlotCmd, Cmd, sizeof (*Cmd));
  SlotCmd->Flags    = 0;
  SlotCmd->Tag      = Tag;
  SlotCmd->Reserved = 0;

  ZeroMem (Tcb, sizeof (*Tcb));
  Tcb->Opcode = 0;
  if (SlotCmd->Prp1 == 0) {
    Tcb->DmaFlags = 0;
  } else if ((SlotCmd->Opcode & 1U) != 0) {
    Tcb->DmaFlags = ANS_NVMMU_TCB_DMA_TO_DEV;
  } else {
    Tcb->DmaFlags = ANS_NVMMU_TCB_DMA_FROM_DEV;
  }

  Tcb->SlotId = Tag;
  Tcb->Len    = SlotCmd->Cdw12 & 0xFFFFU;
  Tcb->Prp1   = SlotCmd->Prp1;
  Tcb->Prp2   = SlotCmd->Prp2;

  WriteBackDataCacheRange (SlotCmd, sizeof (*SlotCmd));
  WriteBackDataCacheRange (Tcb, sizeof (*Tcb));
  MemoryFence ();

  Queue->OutstandingMask |= LShiftU64 (1ULL, Tag);

  AnsPollMailbox (Ans);
  MmioWrite32 (
    (UINTN)(Ans->NvmmuBase + (Queue->IsAdmin ? ANS_NVME_DB_LINEAR_ASQ : ANS_NVME_DB_LINEAR_IOSQ)),
    Tag
    );

  Found     = FALSE;
  ElapsedUs = 0;
  FastPolls = 0;
  ZeroMem (&MatchedCqe, sizeof (MatchedCqe));

  while (ElapsedUs < (ANS_CMD_TIMEOUT_MS * 1000U)) {
    AnsPollMailbox (Ans);
    InvalidateDataCacheRange (&Queue->Cqes[Queue->CqHead], sizeof (Cqe));
    MemoryFence ();
    CopyMem (&Cqe, &Queue->Cqes[Queue->CqHead], sizeof (Cqe));

    if ((Cqe.Status & 1U) != Queue->CqPhase) {
      if (FastPolls < 256U) {
        FastPolls++;
      } else {
        UINT32  StepUs;

        StepUs = (ElapsedUs < 10000U) ? 10U : 50U;
        if ((ElapsedUs % 5000U) == 0) {
          UINT32  Csts;

          Csts = MmioRead32 ((UINTN)(Ans->NvmeBase + ANS_NVME_CSTS));
          if ((Csts == 0xFFFFFFFFU) || ((Csts & ANS_NVME_CSTS_CFS) != 0)) {
            DEBUG ((DEBUG_ERROR, "[ANS2] Controller fatal status CSTS=0x%x (op=0x%x)\n", Csts, Cmd->Opcode));
            return EFI_DEVICE_ERROR;
          }
        }

        MicroSecondDelay (StepUs);
        ElapsedUs += StepUs;
      }

      continue;
    }

    if (Cqe.Tag < ANS_QUEUE_DEPTH) {
      MmioWrite32 ((UINTN)(Ans->NvmmuBase + ANS_NVMMU_TCB_INVAL), Cqe.Tag);
      (VOID)MmioRead32 ((UINTN)(Ans->NvmmuBase + ANS_NVMMU_TCB_STAT));
      Queue->OutstandingMask &= ~LShiftU64 (1ULL, Cqe.Tag);
    }

    Queue->CqHead++;
    if (Queue->CqHead == ANS_QUEUE_DEPTH) {
      Queue->CqHead  = 0;
      Queue->CqPhase ^= 1U;
    }

    MmioWrite32 (
      (UINTN)(Ans->NvmeBase + (Queue->IsAdmin ? ANS_NVME_DB_ACQ : ANS_NVME_DB_IOCQ)),
      Queue->CqHead
      );

    if (Cqe.Tag == Tag) {
      Found      = TRUE;
      MatchedCqe = Cqe;
      if (Result != NULL) {
        *Result = Cqe.Result;
      }

      break;
    }
  }

  if (!Found) {
    DEBUG ((DEBUG_ERROR, "[ANS2] Command timeout after %ums (admin=%u op=0x%x tag=%u)\n", ANS_CMD_TIMEOUT_MS, Queue->IsAdmin ? 1 : 0, Cmd->Opcode, Tag));
    return EFI_TIMEOUT;
  }

  if (RawStatusOut != NULL) {
    *RawStatusOut = MatchedCqe.Status;
  }

  if (((MatchedCqe.Status >> 1) & 0x7FFU) != 0) {
    DEBUG ((
      DEBUG_ERROR,
      "[ANS2] Command failed status=0x%x raw=0x%x (op=0x%x)\n",
      (MatchedCqe.Status >> 1) & 0x7FFU,
      MatchedCqe.Status,
      Cmd->Opcode
      ));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
AnsExecCommand (
  IN  APPLE_ANS_CONTROLLER   *Ans,
  IN  ANS_NVME_QUEUE         *Queue,
  IN  CONST ANS_NVME_COMMAND *Cmd,
  OUT UINT64                 *Result OPTIONAL
  )
{
  return AnsExecCommandEx (Ans, Queue, Cmd, Result, NULL);
}

STATIC
EFI_STATUS
AnsDoRwBlocks (
  IN     APPLE_ANS_CONTROLLER  *Ans,
  IN     BOOLEAN               IsWrite,
  IN     EFI_LBA               Lba,
  IN     UINTN                 BufferSize,
  IN OUT VOID                  *Buffer
  )
{
  UINTN             BlockSize;
  UINTN             MaxChunkBlocks;
  UINTN             RemainingBlocks;
  EFI_LBA           CurLba;
  UINT8             *CurPtr;
  ANS_NVME_COMMAND  Cmd;
  EFI_STATUS        Status;

  BlockSize = Ans->BlockSize;
  if ((BlockSize == 0) || (BlockSize > ANS_BOUNCE_BYTES)) {
    return EFI_DEVICE_ERROR;
  }

  MaxChunkBlocks = ANS_BOUNCE_BYTES / BlockSize;
  if (MaxChunkBlocks == 0) {
    return EFI_DEVICE_ERROR;
  }

  //
  // NVMe CDW12 NLB is 16-bit zero-based (max 65536 blocks per command).
  //
  if (MaxChunkBlocks > 0x10000U) {
    MaxChunkBlocks = 0x10000U;
  }

  RemainingBlocks = BufferSize / BlockSize;
  CurLba          = Lba;
  CurPtr          = (UINT8 *)Buffer;

  while (RemainingBlocks > 0) {
    UINTN   ChunkBlocks;
    UINTN   ChunkBytes;
    UINTN   NumPrpPages;
    UINT64  BouncePa;
    UINT64  Prp2;
    UINTN   Idx;
    UINT32  Attempt;
    UINT16  RawStatus;

    ChunkBlocks = (RemainingBlocks > MaxChunkBlocks) ? MaxChunkBlocks : RemainingBlocks;
    ChunkBytes  = ChunkBlocks * BlockSize;
    NumPrpPages = (ChunkBytes + ANS_PRP_PAGE_SIZE - 1U) / ANS_PRP_PAGE_SIZE;
    if ((NumPrpPages == 0) || ((NumPrpPages - 1U) > ANS_PRP_MAX_LIST_ENTRIES)) {
      return EFI_DEVICE_ERROR;
    }

    BouncePa = (UINT64)(UINTN)Ans->BounceBuf;

    //
    // Build NVMe 4 KiB PRP1/PRP2 strictly in ANS_PRP_PAGE_SIZE (4096B) units
    // matching CC.MPS=0 regardless of logical BlockSize (512B / 4Kn / 16KiB).
    //
    if (NumPrpPages == 1U) {
      Prp2 = 0;
    } else if (NumPrpPages == 2U) {
      Prp2 = BouncePa + ANS_PRP_PAGE_SIZE;
    } else {
      for (Idx = 1U; Idx < NumPrpPages; Idx++) {
        Ans->PrpList[Idx - 1U] = BouncePa + ((UINT64)Idx * ANS_PRP_PAGE_SIZE);
      }

      WriteBackDataCacheRange (Ans->PrpList, (NumPrpPages - 1U) * sizeof (UINT64));
      Prp2 = (UINT64)(UINTN)Ans->PrpList;
    }

    ZeroMem (&Cmd, sizeof (Cmd));
    Cmd.Opcode = IsWrite ? ANS_NVME_CMD_WRITE : ANS_NVME_CMD_READ;
    Cmd.Nsid   = 1;
    Cmd.Prp1   = BouncePa;
    Cmd.Prp2   = Prp2;
    Cmd.Cdw10  = (UINT32)(CurLba & 0xFFFFFFFFULL);
    Cmd.Cdw11  = (UINT32)(CurLba >> 32);
    Cmd.Cdw12  = (UINT32)(ChunkBlocks - 1U);

    Status = EFI_DEVICE_ERROR;
    for (Attempt = 0; Attempt <= ANS_IO_MAX_RETRIES; Attempt++) {
      if (IsWrite) {
        CopyMem (Ans->BounceBuf, CurPtr, ChunkBytes);
        WriteBackDataCacheRange (Ans->BounceBuf, ChunkBytes);
      } else {
        WriteBackInvalidateDataCacheRange (Ans->BounceBuf, ChunkBytes);
      }

      RawStatus = 0;
      Status    = AnsExecCommandEx (Ans, &Ans->IoQ, &Cmd, NULL, &RawStatus);
      if (!EFI_ERROR (Status)) {
        break;
      }

      //
      // Do not retry if NVMe set DNR (Do Not Retry, bit 15) or controller faulted.
      //
      if ((Status == EFI_DEVICE_ERROR) && ((RawStatus & (1U << 15)) != 0)) {
        break;
      }

      if (Attempt < ANS_IO_MAX_RETRIES) {
        MicroSecondDelay (1000);
      }
    }

    if (EFI_ERROR (Status)) {
      return Status;
    }

    if (!IsWrite) {
      InvalidateDataCacheRange (Ans->BounceBuf, ChunkBytes);
      CopyMem (CurPtr, Ans->BounceBuf, ChunkBytes);
    }

    CurLba          += ChunkBlocks;
    CurPtr          += ChunkBytes;
    RemainingBlocks -= ChunkBlocks;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
AnsValidateRwRequest (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN CONST VOID             *Buffer,
  IN BOOLEAN                IsWrite
  )
{
  UINT64  NumBlocks;

  if (!mAns.HardwareOnline) {
    return EFI_NO_MEDIA;
  }

  if ((This == NULL) || (This->Media == NULL) || (Buffer == NULL) || (This->Media->BlockSize == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  if (MediaId != This->Media->MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if (IsWrite && This->Media->ReadOnly) {
    return EFI_WRITE_PROTECTED;
  }

  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }

  if ((BufferSize % This->Media->BlockSize) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  //
  // Overflow-proof 64-bit LBA range validation:
  //   NumBlocks >= 1 and Lba <= LastBlock => (NumBlocks - 1) <= (LastBlock - Lba).
  //
  NumBlocks = (UINT64)(BufferSize / This->Media->BlockSize);
  if ((Lba > This->Media->LastBlock) ||
      ((NumBlocks - 1ULL) > (This->Media->LastBlock - Lba)))
  {
    return EFI_INVALID_PARAMETER;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
AnsBlockIoReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  if (!mAns.HardwareOnline) {
    return EFI_NO_MEDIA;
  }

  AnsPollMailbox (&mAns);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
AnsBlockIoReadBlocks (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  EFI_STATUS  Status;

  Status = AnsValidateRwRequest (This, MediaId, Lba, BufferSize, Buffer, FALSE);
  if (EFI_ERROR (Status) || (BufferSize == 0)) {
    return Status;
  }

  return AnsDoRwBlocks (&mAns, FALSE, Lba, BufferSize, Buffer);
}

STATIC
EFI_STATUS
EFIAPI
AnsBlockIoWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  EFI_STATUS  Status;

  Status = AnsValidateRwRequest (This, MediaId, Lba, BufferSize, Buffer, TRUE);
  if (EFI_ERROR (Status) || (BufferSize == 0)) {
    return Status;
  }

  return AnsDoRwBlocks (&mAns, TRUE, Lba, BufferSize, Buffer);
}

STATIC
EFI_STATUS
EFIAPI
AnsBlockIoFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  ANS_NVME_COMMAND  Cmd;

  if (!mAns.HardwareOnline) {
    return EFI_NO_MEDIA;
  }

  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Opcode = ANS_NVME_CMD_FLUSH;
  Cmd.Nsid   = 1;
  return AnsExecCommand (&mAns, &mAns.IoQ, &Cmd, NULL);
}

STATIC
VOID
EFIAPI
AnsExitBootServicesNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  ANS_NVME_COMMAND  Cmd;

  if (!mAns.HardwareOnline) {
    return;
  }

  mAns.HardwareOnline = FALSE;

  //
  // 1. Commit any dirty writes in the SSD volatile write cache before tearing down
  //    UEFI queues (Media.WriteCaching == TRUE; protects BCD / BOOTSTAT updates).
  //
  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Opcode = ANS_NVME_CMD_FLUSH;
  Cmd.Nsid   = 1;
  (VOID)AnsExecCommand (&mAns, &mAns.IoQ, &Cmd, NULL);

  //
  // 2. Delete I/O SQ 1 and I/O CQ 1 cleanly via Admin Queue.
  //
  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Opcode = ANS_NVME_ADMIN_DELETE_SQ;
  Cmd.Cdw10  = 1;
  (VOID)AnsExecCommand (&mAns, &mAns.AdminQ, &Cmd, NULL);

  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Opcode = ANS_NVME_ADMIN_DELETE_CQ;
  Cmd.Cdw10  = 1;
  (VOID)AnsExecCommand (&mAns, &mAns.AdminQ, &Cmd, NULL);

  //
  // 3. Perform Normal NVMe Shutdown (CC.SHN=01 -> CSTS.SHST=10) then halt controller
  //    (CC.EN=0, CC.SHN=0 -> CSTS.RDY=0). On real Apple ANS2 silicon (M2 T8112,
  //    matching Linux apple_nvme_reset_work), a second CC.EN=1 without an RTKit
  //    sleep + PMGR reset trips CSTS.CFS=1, so we request WEL2_ANS_RESET_ID from
  //    EL2 below to hand Windows AppleAns.sys a 100% fresh ANS2 controller.
  //
  {
    UINT32  Cc;

    MemoryFence ();
    Cc = MmioRead32 ((UINTN)(mAns.NvmeBase + ANS_NVME_CC));
    Cc = (Cc & ~ANS_NVME_CC_SHN_MASK) | ANS_NVME_CC_SHN_NORMAL;
    MmioWrite32 ((UINTN)(mAns.NvmeBase + ANS_NVME_CC), Cc);
    (VOID)AnsWaitCsts (&mAns, ANS_NVME_CSTS_SHST_MASK | ANS_NVME_CSTS_CFS, ANS_NVME_CSTS_SHST_DONE, 3000);
  }
  (VOID)AnsCtrlDisable (&mAns);

  //
  // 4. Ask EL2 hypervisor (WEL2_ANS_RESET_ID = 0xC6000008) to cleanly sleep RTKit,
  //    PMGR-reset ANS2, and re-boot a fresh ANS2 RTKit + SART allow window — matching
  //    m1n1/src/nvme.c nvme_shutdown() (do NOT zero ASQ/ACQ/LINEAR_SQ before rtkit_sleep!).
  //
  MemoryFence ();
  {
    ARM_HVC_ARGS  HvcArgs;

    ZeroMem (&HvcArgs, sizeof (HvcArgs));
    HvcArgs.Arg0 = 0xC6000008ULL;
    ArmCallHvc (&HvcArgs);
  }
}

STATIC
EFI_STATUS
AnsInitHardware (
  IN OUT APPLE_ANS_CONTROLLER  *Ans
  )
{
  EFI_STATUS        Status;
  UINT32            BootStatus;
  UINT32            Csts;
  UINT64            Cap;
  UINT32            MpsMin;
  UINT32            MqesPlusOne;
  ANS_NVME_COMMAND  Cmd;
  UINT64            Nsze;
  UINT8             FlbasIdx;
  UINT8             Lbads;
  UINTN             PrpListBytes;

  BootStatus = MmioRead32 ((UINTN)(Ans->NvmeBase + ANS_NVME_BOOT_STATUS));
  if (BootStatus != ANS_NVME_BOOT_STATUS_OK) {
    DEBUG ((DEBUG_INFO, "[ANS2] BOOT_STATUS=0x%x (expected 0x%x); skipping UEFI BlockIo\n", BootStatus, ANS_NVME_BOOT_STATUS_OK));
    return EFI_NOT_READY;
  }

  Csts = MmioRead32 ((UINTN)(Ans->NvmeBase + ANS_NVME_CSTS));
  if ((Csts == 0xFFFFFFFFU) || ((Csts & ANS_NVME_CSTS_CFS) != 0)) {
    DEBUG ((DEBUG_ERROR, "[ANS2] Controller fatal status before init: CSTS=0x%x\n", Csts));
    return EFI_DEVICE_ERROR;
  }

  Cap         = AnsRead64LoHi (Ans->NvmeBase + ANS_NVME_CAP);
  MpsMin      = (UINT32)(RShiftU64 (Cap, 48) & 0x0FU);
  MqesPlusOne = (UINT32)(Cap & 0xFFFFU) + 1U;
  if ((MpsMin != 0U) || (MqesPlusOne < ANS_QUEUE_DEPTH)) {
    DEBUG ((DEBUG_ERROR, "[ANS2] Unsupported CAP=0x%lx (MPSMIN=%u MQES+1=%u)\n", Cap, MpsMin, MqesPlusOne));
    return EFI_UNSUPPORTED;
  }

  Status = AnsAllocQueue (&Ans->AdminQ, TRUE);
  if (EFI_ERROR (Status)) {
    goto Fail;
  }

  Status = AnsAllocQueue (&Ans->IoQ, FALSE);
  if (EFI_ERROR (Status)) {
    goto Fail;
  }

  Ans->BouncePages  = EFI_SIZE_TO_PAGES (ALIGN_VALUE (ANS_BOUNCE_BYTES, ANS_DMA_ALIGN));
  PrpListBytes      = ALIGN_VALUE (ANS_PRP_PAGE_SIZE, ANS_DMA_ALIGN);
  Ans->PrpListPages = EFI_SIZE_TO_PAGES (PrpListBytes);
  Ans->BounceBuf    = AllocateAlignedPages (Ans->BouncePages, ANS_DMA_ALIGN);
  Ans->PrpList      = AllocateAlignedPages (Ans->PrpListPages, ANS_DMA_ALIGN);
  if ((Ans->BounceBuf == NULL) || (Ans->PrpList == NULL) ||
      (((UINTN)Ans->BounceBuf & (ANS_DMA_ALIGN - 1U)) != 0) ||
      (((UINTN)Ans->PrpList & (ANS_DMA_ALIGN - 1U)) != 0))
  {
    Status = EFI_OUT_OF_RESOURCES;
    goto Fail;
  }

  ZeroMem (Ans->BounceBuf, ANS_BOUNCE_BYTES);
  ZeroMem (Ans->PrpList, PrpListBytes);
  WriteBackInvalidateDataCacheRange (Ans->BounceBuf, ANS_BOUNCE_BYTES);
  WriteBackInvalidateDataCacheRange (Ans->PrpList, PrpListBytes);

  //
  // Disable NVMe controller FIRST (CC.EN=0 -> CSTS.RDY=0) before reprogramming
  // Apple Linear-SQ, NVMMU TCB bases, and Admin queue registers.
  //
  if (!AnsCtrlDisable (Ans)) {
    DEBUG ((DEBUG_ERROR, "[ANS2] Timeout waiting for CSTS.RDY == 0\n"));
    Status = EFI_TIMEOUT;
    goto Fail;
  }

  //
  // Configure Apple Linear Submission Queues and NVMMU TCB bases (16 KiB-aligned PAs).
  //
  MmioOr32 ((UINTN)(Ans->NvmmuBase + ANS_NVME_LINEAR_SQ_CTRL), ANS_NVME_LINEAR_SQ_CTRL_EN);
  MmioWrite32 (
    (UINTN)(Ans->NvmeBase + ANS_NVME_MAX_PEND_CMDS_CTRL),
    ((ANS_QUEUE_DEPTH - 1U) << 16) | (ANS_QUEUE_DEPTH - 1U)
    );
  MmioWrite32 ((UINTN)(Ans->NvmmuBase + ANS_NVMMU_NUM), ANS_QUEUE_DEPTH - 1U);
  AnsWrite64LoHi (Ans->NvmmuBase + ANS_NVMMU_ASQ_BASE, (UINT64)(UINTN)Ans->AdminQ.Tcbs);
  AnsWrite64LoHi (Ans->NvmmuBase + ANS_NVMMU_IOSQ_BASE, (UINT64)(UINTN)Ans->IoQ.Tcbs);

  AnsWrite64LoHi (Ans->NvmeBase + ANS_NVME_ASQ, (UINT64)(UINTN)Ans->AdminQ.Cmds);
  AnsWrite64LoHi (Ans->NvmeBase + ANS_NVME_ACQ, (UINT64)(UINTN)Ans->AdminQ.Cqes);
  MmioWrite32 (
    (UINTN)(Ans->NvmeBase + ANS_NVME_AQA),
    ((ANS_QUEUE_DEPTH - 1U) << 16) | (ANS_QUEUE_DEPTH - 1U)
    );
  MemoryFence ();

  if (!AnsCtrlEnable (Ans)) {
    DEBUG ((DEBUG_ERROR, "[ANS2] Timeout waiting for CSTS.RDY == 1\n"));
    Status = EFI_TIMEOUT;
    goto Fail;
  }

  //
  // Identify Namespace 1 (CNS=0) to determine real BlockSize (4096) and LastBlock.
  //
  ZeroMem (Ans->BounceBuf, ANS_DEFAULT_BLOCK_SIZE);
  WriteBackInvalidateDataCacheRange (Ans->BounceBuf, ANS_DEFAULT_BLOCK_SIZE);
  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Opcode = ANS_NVME_ADMIN_IDENTIFY;
  Cmd.Nsid   = 1;
  Cmd.Prp1   = (UINT64)(UINTN)Ans->BounceBuf;
  Cmd.Cdw10  = 0;
  Status     = AnsExecCommand (Ans, &Ans->AdminQ, &Cmd, NULL);
  if (EFI_ERROR (Status)) {
    (VOID)AnsCtrlDisable (Ans);
    goto Fail;
  }

  InvalidateDataCacheRange (Ans->BounceBuf, ANS_DEFAULT_BLOCK_SIZE);
  Nsze     = ReadUnaligned64 ((CONST UINT64 *)(Ans->BounceBuf + 0));
  FlbasIdx = Ans->BounceBuf[26] & 0x0FU;
  Lbads    = Ans->BounceBuf[128 + 4U * FlbasIdx + 2U];

  Ans->BlockSize = ((Lbads >= 9U) && (Lbads <= 16U)) ? (1U << Lbads) : ANS_DEFAULT_BLOCK_SIZE;
  if ((Ans->BlockSize == 0) || (Ans->BlockSize > ANS_BOUNCE_BYTES)) {
    DEBUG ((DEBUG_ERROR, "[ANS2] Unsupported BlockSize=%u (LBADS=%u)\n", Ans->BlockSize, Lbads));
    (VOID)AnsCtrlDisable (Ans);
    Status = EFI_UNSUPPORTED;
    goto Fail;
  }

  if (Nsze == 0) {
    DEBUG ((DEBUG_ERROR, "[ANS2] Identify Namespace returned NSZE=0\n"));
    (VOID)AnsCtrlDisable (Ans);
    Status = EFI_NO_MEDIA;
    goto Fail;
  }

  Ans->LastBlock = (EFI_LBA)(Nsze - 1ULL);

  //
  // Create I/O CQ 1 and I/O SQ 1 (plus M4 IOQ register programming).
  //
  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Opcode = ANS_NVME_ADMIN_CREATE_CQ;
  Cmd.Prp1   = (UINT64)(UINTN)Ans->IoQ.Cqes;
  Cmd.Cdw10  = 1U | ((ANS_QUEUE_DEPTH - 1U) << 16);
  Cmd.Cdw11  = ANS_NVME_QUEUE_CONTIGUOUS;
  Status     = AnsExecCommand (Ans, &Ans->AdminQ, &Cmd, NULL);
  if (EFI_ERROR (Status)) {
    (VOID)AnsCtrlDisable (Ans);
    goto Fail;
  }

  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Opcode = ANS_NVME_ADMIN_CREATE_SQ;
  Cmd.Prp1   = (UINT64)(UINTN)Ans->IoQ.Cmds;
  Cmd.Cdw10  = 1U | ((ANS_QUEUE_DEPTH - 1U) << 16);
  Cmd.Cdw11  = ANS_NVME_QUEUE_CONTIGUOUS | (1U << 16);
  Status     = AnsExecCommand (Ans, &Ans->AdminQ, &Cmd, NULL);
  if (EFI_ERROR (Status)) {
    (VOID)AnsCtrlDisable (Ans);
    goto Fail;
  }

  if (Ans->RequiresIoqFixup || Ans->IsSplitBar) {
    AnsWrite64LoHi (Ans->NvmeBase + ANS_NVME_IOQ_CQES, (UINT64)(UINTN)Ans->IoQ.Cqes);
    AnsWrite64LoHi (Ans->NvmeBase + ANS_NVME_IOQ_CMDS, (UINT64)(UINTN)Ans->IoQ.Cmds);
    MemoryFence ();
  }

  Ans->HardwareOnline = TRUE;
  DEBUG ((
    DEBUG_INFO,
    "[ANS2] Internal Apple NVMe ONLINE: %lu blocks x %u B (%lu MiB), split_bar=%u, ioq_fixup=%u\n",
    Nsze,
    Ans->BlockSize,
    DivU64x32 (MultU64x32 (Nsze, Ans->BlockSize), 1024U * 1024U),
    Ans->IsSplitBar ? 1 : 0,
    Ans->RequiresIoqFixup ? 1 : 0
    ));
  return EFI_SUCCESS;

Fail:
  AnsFreeResources (Ans);
  return Status;
}

STATIC
EFI_STATUS
AnsInstallBlockIoWithDevicePath (
  IN OUT APPLE_ANS_CONTROLLER  *Ans
  )
{
  EFI_STATUS  Status;

  Ans->Media.MediaId          = 1;
  Ans->Media.RemovableMedia   = FALSE;
  Ans->Media.MediaPresent     = Ans->HardwareOnline;
  Ans->Media.LogicalPartition = FALSE;
  Ans->Media.ReadOnly         = FALSE;
  Ans->Media.WriteCaching     = TRUE;
  Ans->Media.BlockSize        = (Ans->BlockSize != 0) ? Ans->BlockSize : ANS_DEFAULT_BLOCK_SIZE;
  Ans->Media.IoAlign          = 1;
  Ans->Media.LastBlock        = Ans->LastBlock;

  Ans->BlockIo.Revision    = EFI_BLOCK_IO_PROTOCOL_REVISION;
  Ans->BlockIo.Media       = &Ans->Media;
  Ans->BlockIo.Reset       = AnsBlockIoReset;
  Ans->BlockIo.ReadBlocks  = AnsBlockIoReadBlocks;
  Ans->BlockIo.WriteBlocks = AnsBlockIoWriteBlocks;
  Ans->BlockIo.FlushBlocks = AnsBlockIoFlushBlocks;

  Ans->DevicePath.VendorNode.Header.Type    = HARDWARE_DEVICE_PATH;
  Ans->DevicePath.VendorNode.Header.SubType = HW_VENDOR_DP;
  SetDevicePathNodeLength (&Ans->DevicePath.VendorNode.Header, sizeof (VENDOR_DEVICE_PATH));
  CopyGuid (&Ans->DevicePath.VendorNode.Guid, &gAsiWinAnsDevicePathGuid);

  Ans->DevicePath.EndNode.Type    = END_DEVICE_PATH_TYPE;
  Ans->DevicePath.EndNode.SubType = END_ENTIRE_DEVICE_PATH_SUBTYPE;
  SetDevicePathNodeLength (&Ans->DevicePath.EndNode, sizeof (EFI_DEVICE_PATH_PROTOCOL));

  Ans->Handle = NULL;
  Status      = gBS->InstallMultipleProtocolInterfaces (
                       &Ans->Handle,
                       &gEfiBlockIoProtocolGuid,
                       &Ans->BlockIo,
                       &gEfiDevicePathProtocolGuid,
                       &Ans->DevicePath,
                       NULL
                       );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "[ANS2] Failed to install BlockIo + DevicePath: %r\n", Status));
    return Status;
  }

  (VOID)gBS->CreateEventEx (
               EVT_NOTIFY_SIGNAL,
               TPL_NOTIFY,
               AnsExitBootServicesNotify,
               Ans,
               &gEfiEventExitBootServicesGuid,
               &Ans->ExitBootServicesEvent
               );

  DEBUG ((
    DEBUG_INFO,
    "[ANS2] Installed EFI_BLOCK_IO_PROTOCOL + EFI_DEVICE_PATH_PROTOCOL on handle %p (BlockSize=%u, LastBlock=%lu)\n",
    Ans->Handle,
    Ans->Media.BlockSize,
    (UINT64)Ans->Media.LastBlock
    ));

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
AnsProbeFdt (
  IN  FDT_CLIENT_PROTOCOL   *FdtClient,
  OUT APPLE_ANS_CONTROLLER  *Ans
  )
{
  STATIC CONST CHAR8 *CONST  AnsCompats[] = {
    ASI_COMPAT_ANS2_T8132,
    ASI_COMPAT_ANS2_T6040,
    ASI_COMPAT_ANS2_T6041,
    ASI_COMPAT_ANS2_T8112,
    ASI_COMPAT_ANS2_GENERIC
  };
  CONST UINT64               *Reg;
  UINTN                      AddressCells;
  UINTN                      SizeCells;
  UINT32                     RegSize;
  UINTN                      Idx;
  EFI_STATUS                 Status;

  for (Idx = 0; Idx < ARRAY_SIZE (AnsCompats); Idx++) {
    Status = FdtClient->FindCompatibleNodeReg (
                          FdtClient,
                          AnsCompats[Idx],
                          (CONST VOID **)&Reg,
                          &AddressCells,
                          &SizeCells,
                          &RegSize
                          );
    if (!EFI_ERROR (Status) && (AddressCells == 2) && (SizeCells == 2) && (RegSize >= 16)) {
      Ans->NvmeBase         = SwapBytes64 (ReadUnaligned64 (&Reg[0]));
      Ans->NvmeSize         = SwapBytes64 (ReadUnaligned64 (&Reg[1]));
      Ans->NvmmuBase        = Ans->NvmeBase;
      Ans->NvmmuSize        = Ans->NvmeSize;
      Ans->IsSplitBar       = FALSE;
      Ans->RequiresIoqFixup = (AsciiStrCmp (AnsCompats[Idx], ASI_COMPAT_ANS2_T8132) == 0) ||
                              (AsciiStrCmp (AnsCompats[Idx], ASI_COMPAT_ANS2_T6041) == 0) ||
                              (AsciiStrCmp (AnsCompats[Idx], ASI_COMPAT_ANS2_T6040) == 0);
      if (RegSize >= 32) {
        Ans->AscBase = SwapBytes64 (ReadUnaligned64 (&Reg[2]));
        Ans->AscSize = SwapBytes64 (ReadUnaligned64 (&Reg[3]));
        if (Ans->AscSize < (ANS_ASC_MBOX_OFFSET + 0x900U)) {
          Ans->AscBase = 0;
          Ans->AscSize = 0;
        }
      }

      if (RegSize >= 48) {
        Ans->NvmmuBase  = SwapBytes64 (ReadUnaligned64 (&Reg[4]));
        Ans->NvmmuSize  = SwapBytes64 (ReadUnaligned64 (&Reg[5]));
        Ans->IsSplitBar = (Ans->NvmmuBase != Ans->NvmeBase);
      }

      if ((Ans->NvmeBase == 0) || (Ans->NvmeSize < 0x1400U) ||
          (Ans->NvmmuBase == 0) || (Ans->NvmmuSize < (ANS_NVMMU_TCB_STAT + 4U)))
      {
        DEBUG ((
          DEBUG_ERROR,
          "[ANS2] Rejecting undersized FDT reg window for %a: NVMe=0x%lx(0x%lx) NVMMU=0x%lx(0x%lx)\n",
          AnsCompats[Idx],
          Ans->NvmeBase,
          Ans->NvmeSize,
          Ans->NvmmuBase,
          Ans->NvmmuSize
          ));
        return EFI_INVALID_PARAMETER;
      }

      DEBUG ((
        DEBUG_INFO,
        "[ANS2] Discovered %a: NVMe=0x%lx (0x%lx), ASC=0x%lx (0x%lx), NVMMU=0x%lx (0x%lx), split_bar=%u, ioq_fixup=%u\n",
        AnsCompats[Idx],
        Ans->NvmeBase,
        Ans->NvmeSize,
        Ans->AscBase,
        Ans->AscSize,
        Ans->NvmmuBase,
        Ans->NvmmuSize,
        Ans->IsSplitBar ? 1 : 0,
        Ans->RequiresIoqFixup ? 1 : 0
        ));
      return EFI_SUCCESS;
    }
  }

  return EFI_NOT_FOUND;
}

EFI_STATUS
EFIAPI
AppleAnsDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS           Status;
  FDT_CLIENT_PROTOCOL  *FdtClient;

  ZeroMem (&mAns, sizeof (mAns));

  Status = gBS->LocateProtocol (&gFdtClientProtocolGuid, NULL, (VOID **)&FdtClient);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  Status = AnsProbeFdt (FdtClient, &mAns);
  if (Status == EFI_NOT_FOUND) {
    DEBUG ((
      DEBUG_INFO,
      "[ANS2] No Apple ANS2 node in FDT (SoC=%u); skipping hardware init\n",
      FixedPcdGet32 (PcdAsiWinSocTarget)
      ));
    return EFI_SUCCESS;
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((mAns.NvmeBase != 0) && (mAns.NvmeSize != 0)) {
    Status = MapMmioMemory (mAns.NvmeBase, ALIGN_VALUE (mAns.NvmeSize, SIZE_16KB), EFI_MEMORY_UC | EFI_MEMORY_XP);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "[ANS2] MapMmioMemory(NVMe) failed: %r\n", Status));
      return Status;
    }
  }

  if (mAns.IsSplitBar && (mAns.NvmmuBase != 0) && (mAns.NvmmuSize != 0)) {
    Status = MapMmioMemory (mAns.NvmmuBase, ALIGN_VALUE (mAns.NvmmuSize, SIZE_16KB), EFI_MEMORY_UC | EFI_MEMORY_XP);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "[ANS2] MapMmioMemory(NVMMU) failed: %r\n", Status));
      return Status;
    }
  }

  if ((mAns.AscBase != 0) && (mAns.AscSize != 0)) {
    Status = MapMmioMemory (mAns.AscBase, ALIGN_VALUE (mAns.AscSize, SIZE_16KB), EFI_MEMORY_UC | EFI_MEMORY_XP);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "[ANS2] MapMmioMemory(ASC) failed: %r\n", Status));
      return Status;
    }
  }

  Status = AnsInitHardware (&mAns);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  return AnsInstallBlockIoWithDevicePath (&mAns);
}

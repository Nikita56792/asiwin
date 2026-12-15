/** @file
  AsiWinBlackboxDxe: Outbound RAMOOPS Crash-Only Flight Recorder & boot.cfg
  Reader DXE Driver for AsiWinPkg.

  Lifecycle:
    1. Entry (DXE_DRIVER):
         - Safely checks for WEL2 EL2 hypervisor (CurrentEL==1, PSCI valid,
           ASI_WEL2_VERSION_ID == "WEL2").
         - Queries HV_WIN_HVC_BLACKBOX (0xC6000041) OP_QUERY (0).
         - If a previous crash record exists (64 B .. 4 MiB), allocates a
           page-aligned buffer, invokes OP_READ_AND_WIPE (1) so EL2 copies the
           record and atomically wipes RAMOOPS, validates ASIBB01\0 magic +
           dual CRC-32 via asi_blackbox_validate(), and immediately publishes
           volatile UEFI variable "AsiWinLastCrashInfo" (BS|RT, under
           gAsiWinTokenSpaceGuid) for Windows asiwin_diag_bundle.ps1.
         - Optionally queries HV_WIN_HVC_BOOT_HEALTH (0xC6000042) OP_QUERY (0)
           to log active A/B slot telemetry.
    2. ESP Mount / ReadyToBoot:
         - Persists any captured crash record atomically to
           \EFI\ASIWIN\last_crash.bin (tmp -> flush -> rename) and updates
           "AsiWinLastCrashInfo" with persisted=1.
         - Reads and strictly validates \EFI\ASIWIN\boot.cfg (profile=gaming_wx|
           security_nv2, active_slot=A|B, win_flags) and publishes volatile
           UEFI variable "AsiWinBootConfig" for Windows diagnostics.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Guid/FileInfo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleFileSystem.h>

#include <Library/ArmHvcLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

#include "AsiWinBlackboxCore.h"

#define ASI_BB_PATH_EFI_DIR      L"EFI"
#define ASI_BB_PATH_ASIWIN_DIR   L"ASIWIN"
#define ASI_BB_FILE_CRASH_BIN    L"last_crash.bin"
#define ASI_BB_FILE_CRASH_TMP    L"last_crash.tmp"
#define ASI_BB_FULL_PATH_DIR     L"\\EFI\\ASIWIN"
#define ASI_BB_FULL_PATH_CFG     L"\\EFI\\ASIWIN\\boot.cfg"
#define ASI_BB_WIN_BOOTMGR       L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi"
#define ASI_BB_FALLBACK_BOOTAA64 L"\\EFI\\BOOT\\BOOTAA64.EFI"

#define ASI_BB_VAR_LAST_CRASH    L"AsiWinLastCrashInfo"
#define ASI_BB_VAR_BOOT_CONFIG   L"AsiWinBootConfig"

/* Standard EL2 SMCCC64 probe constants (registered in specs/platform_abi.json). */
#define ASI_PSCI_VERSION_ID      0x84000000ULL
#ifndef ASI_WEL2_VERSION_ID
#define ASI_WEL2_VERSION_ID      0xC6000000ULL
#endif
#define ASI_WEL2_VERSION_TAG     0x57454C32ULL

STATIC UINT8                  *mCrashBuf       = NULL;
STATIC UINTN                  mCrashLen        = 0;
STATIC UINTN                  mCrashPages      = 0;
STATIC BOOLEAN                mCrashValid      = FALSE;
STATIC BOOLEAN                mCrashPersisted  = FALSE;
STATIC asi_blackbox_header_t  mCrashHdr;

STATIC BOOLEAN                mBootCfgLoaded   = FALSE;
STATIC asi_boot_cfg_t         mBootCfg;

STATIC EFI_EVENT              mFsNotifyEvent   = NULL;
STATIC VOID                   *mFsRegistration = NULL;
STATIC EFI_EVENT              mReadyToBootEvt  = NULL;

STATIC
BOOLEAN
CanProbeWel2Hvc (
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
  return (BOOLEAN)((((UINT64)Args.Arg0) >> 32) == ASI_WEL2_VERSION_TAG);
}

/**
  Publish volatile UEFI variable AsiWinLastCrashInfo (BS|RT, never NV).
**/
STATIC
VOID
PublishCrashInfoVariable (
  IN BOOLEAN  PersistedToEsp
  )
{
  CHAR8       Summary[512];
  size_t      Len;
  EFI_STATUS  Status;

  if (!mCrashValid) {
    return;
  }

  Len = asi_blackbox_format_crash_info (&mCrashHdr, PersistedToEsp ? true : false, Summary, sizeof (Summary));
  if (Len == 0u) {
    return;
  }

  Status = gRT->SetVariable (
                  ASI_BB_VAR_LAST_CRASH,
                  &gAsiWinTokenSpaceGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  Len + 1u,
                  Summary
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-BLACKBOX] SetVariable(AsiWinLastCrashInfo) failed: %r\n", Status));
  }
}

/**
  Publish volatile UEFI variable AsiWinBootConfig (BS|RT, never NV).
**/
STATIC
VOID
PublishBootConfigVariable (
  VOID
  )
{
  CHAR8       Summary[512];
  size_t      Len;
  EFI_STATUS  Status;

  if (!mBootCfgLoaded) {
    return;
  }

  Len = asi_boot_cfg_format_summary (&mBootCfg, Summary, sizeof (Summary));
  if (Len == 0u) {
    return;
  }

  Status = gRT->SetVariable (
                  ASI_BB_VAR_BOOT_CONFIG,
                  &gAsiWinTokenSpaceGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  Len + 1u,
                  Summary
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-BLACKBOX] SetVariable(AsiWinBootConfig) failed: %r\n", Status));
  }
}

/**
  Query EL2 HVC 0xC6000041 (HV_WIN_HVC_BLACKBOX) for a crash-only RAMOOPS
  record from the previous boot, and read+wipe atomically if present.
**/
STATIC
VOID
QueryAndCaptureEl2Blackbox (
  VOID
  )
{
  ARM_HVC_ARGS          Args;
  UINTN                 QueryBytes;
  UINTN                 Pages;
  EFI_PHYSICAL_ADDRESS  BufPhys;
  EFI_STATUS            Status;
  UINTN                 CopiedBytes;
  asi_bb_status_t       ValStatus;

  if (!CanProbeWel2Hvc ()) {
    DEBUG ((DEBUG_INFO, "[ASIWIN-BLACKBOX] EL2 WEL2 absent; skipping RAMOOPS HVC query\n"));
    return;
  }

  /* Optional read-only A/B boot health telemetry query (HVC 0xC6000042 OP_QUERY). */
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = (UINTN)HV_WIN_HVC_BOOT_HEALTH;
  Args.Arg1 = (UINTN)ASI_BOOT_HEALTH_HVC_OP_QUERY;
  ArmCallHvc (&Args);
  if (Args.Arg0 == 0) {
    DEBUG ((
      DEBUG_INFO,
      "[ASIWIN-BLACKBOX] EL2 A/B boot health: slot=%a attempts=%lu flags=0x%lx\n",
      (Args.Arg1 == 1) ? "B" : "A",
      (UINT64)Args.Arg2,
      (UINT64)Args.Arg3
      ));
  }

  /* 1. Probe outbound RAMOOPS blackbox (HVC 0xC6000041 OP_QUERY). */
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = (UINTN)HV_WIN_HVC_BLACKBOX;
  Args.Arg1 = (UINTN)ASI_BLACKBOX_HVC_OP_QUERY;
  ArmCallHvc (&Args);
  if (Args.Arg0 != 0) {
    DEBUG ((DEBUG_INFO, "[ASIWIN-BLACKBOX] No prior crash record (HVC 0x%lx OP_QUERY=0x%lx)\n", (UINT64)HV_WIN_HVC_BLACKBOX, (UINT64)Args.Arg0));
    return;
  }

  QueryBytes = (UINTN)Args.Arg1;
  if ((QueryBytes < ASI_BLACKBOX_HEADER_SIZE) || (QueryBytes > ASI_BLACKBOX_MAX_RECORD_SIZE)) {
    if (QueryBytes != 0) {
      DEBUG ((DEBUG_WARN, "[ASIWIN-BLACKBOX] Ignoring out-of-range RAMOOPS size %uB\n", (UINT32)QueryBytes));
    }

    return;
  }

  Pages   = EFI_SIZE_TO_PAGES (QueryBytes);
  BufPhys = 0;
  Status  = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, Pages, &BufPhys);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-BLACKBOX] AllocatePages(%u pages) for RAMOOPS failed: %r\n", (UINT32)Pages, Status));
    return;
  }

  ZeroMem ((VOID *)(UINTN)BufPhys, Pages * EFI_PAGE_SIZE);
  MemoryFence ();
  WriteBackDataCacheRange ((VOID *)(UINTN)BufPhys, Pages * EFI_PAGE_SIZE);

  /* 2. Outbound read-and-wipe via HVC 0xC6000041 OP_READ_AND_WIPE. */
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = (UINTN)HV_WIN_HVC_BLACKBOX;
  Args.Arg1 = (UINTN)ASI_BLACKBOX_HVC_OP_READ_AND_WIPE;
  Args.Arg2 = (UINTN)BufPhys;
  Args.Arg3 = (UINTN)(Pages * EFI_PAGE_SIZE);
  ArmCallHvc (&Args);

  if (Args.Arg0 != 0) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-BLACKBOX] OP_READ_AND_WIPE returned 0x%lx\n", (UINT64)Args.Arg0));
    gBS->FreePages (BufPhys, Pages);
    return;
  }

  CopiedBytes = (UINTN)Args.Arg1;
  if (CopiedBytes == 0) {
    CopiedBytes = QueryBytes;
  }

  if (CopiedBytes > (Pages * EFI_PAGE_SIZE)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-BLACKBOX] OP_READ_AND_WIPE length overflow (%uB)\n", (UINT32)CopiedBytes));
    gBS->FreePages (BufPhys, Pages);
    return;
  }

  InvalidateDataCacheRange ((VOID *)(UINTN)BufPhys, CopiedBytes);

  ZeroMem (&mCrashHdr, sizeof (mCrashHdr));
  ValStatus = asi_blackbox_validate ((CONST UINT8 *)(UINTN)BufPhys, CopiedBytes, &mCrashHdr);
  if (ValStatus != ASI_BB_OK) {
    DEBUG ((
      DEBUG_WARN,
      "[ASIWIN-BLACKBOX] Rejecting invalid ASIBB01 record (%uB, err=%u)\n",
      (UINT32)CopiedBytes,
      (UINT32)ValStatus
      ));
    gBS->FreePages (BufPhys, Pages);
    return;
  }

  mCrashBuf   = (UINT8 *)(UINTN)BufPhys;
  mCrashLen   = CopiedBytes;
  mCrashPages = Pages;
  mCrashValid = TRUE;

  PublishCrashInfoVariable (FALSE);

  DEBUG ((
    DEBUG_INFO,
    "[ASIWIN-BLACKBOX] Captured valid ASIBB01 crash record (seq=%lu, reason=0x%08x, slot=%a, %uB, CRC32=0x%08x)\n",
    (UINT64)mCrashHdr.boot_seq,
    mCrashHdr.crash_reason,
    (mCrashHdr.active_slot == (uint32_t)ASI_BOOT_SLOT_B) ? "B" : "A",
    (UINT32)mCrashLen,
    mCrashHdr.payload_crc32
    ));
}

STATIC
BOOLEAN
IsFirmwareVolumeHandle (
  IN EFI_HANDLE  Handle
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Path;

  Path = DevicePathFromHandle (Handle);
  if (Path == NULL) {
    return FALSE;
  }

  while (!IsDevicePathEnd (Path)) {
    if ((DevicePathType (Path) == MEDIA_DEVICE_PATH) &&
        ((DevicePathSubType (Path) == MEDIA_PIWG_FW_FILE_DP) ||
         (DevicePathSubType (Path) == MEDIA_PIWG_FW_VOL_DP)))
    {
      return TRUE;
    }

    Path = NextDevicePathNode (Path);
  }

  return FALSE;
}

STATIC
BOOLEAN
RootPathExists (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path,
  IN BOOLEAN            ExpectDirectory
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Node;
  UINTN              InfoSize;
  EFI_FILE_INFO      *Info;
  BOOLEAN            Match;

  Status = Root->Open (Root, &Node, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + 128;
  Info     = AllocatePool (InfoSize);
  if (Info == NULL) {
    Node->Close (Node);
    return FALSE;
  }

  Status = Node->GetInfo (Node, &gEfiFileInfoGuid, &InfoSize, Info);
  if (Status == EFI_BUFFER_TOO_SMALL) {
    FreePool (Info);
    Info = AllocatePool (InfoSize);
    if (Info != NULL) {
      Status = Node->GetInfo (Node, &gEfiFileInfoGuid, &InfoSize, Info);
    }
  }

  Match = FALSE;
  if (!EFI_ERROR (Status) && (Info != NULL)) {
    BOOLEAN  IsDir = (BOOLEAN)((Info->Attribute & EFI_FILE_DIRECTORY) != 0);
    Match = (IsDir == ExpectDirectory);
  }

  if (Info != NULL) {
    FreePool (Info);
  }

  Node->Close (Node);
  return Match;
}

STATIC
EFI_HANDLE
FindBestEspHandle (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       HandleCount;
  UINTN       Idx;
  EFI_HANDLE  BestHandle;
  UINT8       BestPrio;

  BestHandle  = NULL;
  BestPrio    = 0;
  Handles     = NULL;
  HandleCount = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return NULL;
  }

  for (Idx = 0; Idx < HandleCount; Idx++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
    EFI_FILE_PROTOCOL                *Root;
    UINT8                            Prio;

    if (IsFirmwareVolumeHandle (Handles[Idx])) {
      continue;
    }

    Status = gBS->HandleProtocol (Handles[Idx], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (EFI_ERROR (Status) || (Fs == NULL)) {
      continue;
    }

    Status = Fs->OpenVolume (Fs, &Root);
    if (EFI_ERROR (Status) || (Root == NULL)) {
      continue;
    }

    Prio = 0;
    if (RootPathExists (Root, ASI_BB_FULL_PATH_CFG, FALSE)) {
      Prio = 4;
    } else if (RootPathExists (Root, ASI_BB_FULL_PATH_DIR, TRUE)) {
      Prio = 3;
    } else if (RootPathExists (Root, ASI_BB_WIN_BOOTMGR, FALSE)) {
      Prio = 2;
    } else if (RootPathExists (Root, ASI_BB_FALLBACK_BOOTAA64, FALSE)) {
      Prio = 1;
    }

    Root->Close (Root);
    if (Prio > BestPrio) {
      BestPrio   = Prio;
      BestHandle = Handles[Idx];
      if (BestPrio == 4) {
        break;
      }
    }
  }

  FreePool (Handles);
  return BestHandle;
}

STATIC
EFI_STATUS
WriteAllToFile (
  IN EFI_FILE_PROTOCOL  *File,
  IN CONST UINT8        *Data,
  IN UINTN              DataLen
  )
{
  EFI_STATUS  Status;
  UINTN       Written;

  Written = 0;
  while (Written < DataLen) {
    UINTN  Chunk = DataLen - Written;

    Status = File->Write (File, &Chunk, (VOID *)(Data + Written));
    if (EFI_ERROR (Status) || (Chunk == 0)) {
      return EFI_ERROR (Status) ? Status : EFI_VOLUME_FULL;
    }

    Written += Chunk;
  }

  return EFI_SUCCESS;
}

STATIC
VOID
DeleteFileIfPresent (
  IN EFI_FILE_PROTOCOL  *Dir,
  IN CONST CHAR16       *FileName
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;

  Status = Dir->Open (Dir, &File, (CHAR16 *)FileName, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
  if (!EFI_ERROR (Status) && (File != NULL)) {
    File->Delete (File);
  }
}

STATIC
EFI_STATUS
RenameOpenFile (
  IN EFI_FILE_PROTOCOL  *File,
  IN CONST CHAR16       *NewName,
  IN UINTN              FileSize
  )
{
  EFI_STATUS     Status;
  UINTN          NameBytes;
  UINTN          InfoSize;
  EFI_FILE_INFO  *Info;

  NameBytes = StrSize (NewName);
  InfoSize  = SIZE_OF_EFI_FILE_INFO + NameBytes;
  Info      = AllocateZeroPool (InfoSize);
  if (Info == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Info->Size         = InfoSize;
  Info->FileSize     = FileSize;
  Info->PhysicalSize = FileSize;
  Info->Attribute    = EFI_FILE_ARCHIVE;
  CopyMem (Info->FileName, NewName, NameBytes);

  Status = File->SetInfo (File, &gEfiFileInfoGuid, InfoSize, Info);
  FreePool (Info);
  return Status;
}

/**
  Atomically persist mCrashBuf to \EFI\ASIWIN\last_crash.bin on Root.
**/
STATIC
EFI_STATUS
PersistCrashRecordToEsp (
  IN EFI_FILE_PROTOCOL  *Root
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *EfiDir;
  EFI_FILE_PROTOCOL  *AsiWinDir;
  EFI_FILE_PROTOCOL  *TmpFile;
  EFI_FILE_PROTOCOL  *BinFile;

  EfiDir    = NULL;
  AsiWinDir = NULL;
  TmpFile   = NULL;
  BinFile   = NULL;

  Status = Root->Open (
                   Root,
                   &EfiDir,
                   ASI_BB_PATH_EFI_DIR,
                   EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                   EFI_FILE_DIRECTORY
                   );
  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  Status = EfiDir->Open (
                     EfiDir,
                     &AsiWinDir,
                     ASI_BB_PATH_ASIWIN_DIR,
                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                     EFI_FILE_DIRECTORY
                     );
  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  DeleteFileIfPresent (AsiWinDir, ASI_BB_FILE_CRASH_TMP);

  Status = AsiWinDir->Open (
                        AsiWinDir,
                        &TmpFile,
                        ASI_BB_FILE_CRASH_TMP,
                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                        0
                        );
  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  Status = WriteAllToFile (TmpFile, mCrashBuf, mCrashLen);
  if (EFI_ERROR (Status)) {
    TmpFile->Delete (TmpFile);
    TmpFile = NULL;
    goto Cleanup;
  }

  Status = TmpFile->Flush (TmpFile);
  if (EFI_ERROR (Status)) {
    TmpFile->Delete (TmpFile);
    TmpFile = NULL;
    goto Cleanup;
  }

  DeleteFileIfPresent (AsiWinDir, ASI_BB_FILE_CRASH_BIN);
  Status = RenameOpenFile (TmpFile, ASI_BB_FILE_CRASH_BIN, mCrashLen);
  if (!EFI_ERROR (Status)) {
    TmpFile->Flush (TmpFile);
    TmpFile->Close (TmpFile);
    TmpFile = NULL;
    AsiWinDir->Flush (AsiWinDir);
    goto Cleanup;
  }

  /* Direct write fallback if SetInfo rename is unsupported. */
  TmpFile->Close (TmpFile);
  TmpFile = NULL;

  Status = AsiWinDir->Open (
                        AsiWinDir,
                        &BinFile,
                        ASI_BB_FILE_CRASH_BIN,
                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                        0
                        );
  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  Status = WriteAllToFile (BinFile, mCrashBuf, mCrashLen);
  if (!EFI_ERROR (Status)) {
    Status = BinFile->Flush (BinFile);
  }

  BinFile->Close (BinFile);
  BinFile = NULL;

  if (!EFI_ERROR (Status)) {
    DeleteFileIfPresent (AsiWinDir, ASI_BB_FILE_CRASH_TMP);
    AsiWinDir->Flush (AsiWinDir);
  }

Cleanup:
  if (TmpFile != NULL) {
    TmpFile->Close (TmpFile);
  }

  if (BinFile != NULL) {
    BinFile->Close (BinFile);
  }

  if (AsiWinDir != NULL) {
    AsiWinDir->Close (AsiWinDir);
  }

  if (EfiDir != NULL) {
    EfiDir->Close (EfiDir);
  }

  return Status;
}

/**
  Read and strictly validate \EFI\ASIWIN\boot.cfg from Root.
**/
STATIC
VOID
TryReadBootCfgFromEsp (
  IN EFI_FILE_PROTOCOL  *Root
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  UINTN              InfoSize;
  EFI_FILE_INFO      *Info;
  UINT64             FileSize;
  CHAR8              *Buf;
  UINTN              TotalRead;
  asi_bb_status_t    ParseStatus;

  Status = Root->Open (Root, &File, ASI_BB_FULL_PATH_CFG, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    return;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + 128;
  Info     = AllocatePool (InfoSize);
  if (Info == NULL) {
    File->Close (File);
    return;
  }

  Status = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info);
  if (Status == EFI_BUFFER_TOO_SMALL) {
    FreePool (Info);
    Info = AllocatePool (InfoSize);
    if (Info != NULL) {
      Status = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info);
    }
  }

  if (EFI_ERROR (Status) || (Info == NULL) || ((Info->Attribute & EFI_FILE_DIRECTORY) != 0)) {
    if (Info != NULL) {
      FreePool (Info);
    }

    File->Close (File);
    return;
  }

  FileSize = Info->FileSize;
  FreePool (Info);

  if ((FileSize == 0) || (FileSize > ASI_BOOT_CFG_MAX_FILE_SIZE)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-BLACKBOX] Ignoring boot.cfg with invalid size %luB\n", FileSize));
    File->Close (File);
    return;
  }

  Buf = AllocatePool ((UINTN)FileSize);
  if (Buf == NULL) {
    File->Close (File);
    return;
  }

  TotalRead = 0;
  while (TotalRead < (UINTN)FileSize) {
    UINTN  Chunk = (UINTN)FileSize - TotalRead;

    Status = File->Read (File, &Chunk, Buf + TotalRead);
    if (EFI_ERROR (Status) || (Chunk == 0)) {
      FreePool (Buf);
      File->Close (File);
      return;
    }

    TotalRead += Chunk;
  }

  File->Close (File);

  ZeroMem (&mBootCfg, sizeof (mBootCfg));
  ParseStatus = asi_boot_cfg_parse (Buf, TotalRead, &mBootCfg);
  FreePool (Buf);

  if (ParseStatus != ASI_BB_OK) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-BLACKBOX] Rejected invalid \\EFI\\ASIWIN\\boot.cfg (err=%u)\n", (UINT32)ParseStatus));
    return;
  }

  mBootCfgLoaded = TRUE;
  PublishBootConfigVariable ();

  DEBUG ((
    DEBUG_INFO,
    "[ASIWIN-BLACKBOX] Parsed \\EFI\\ASIWIN\\boot.cfg: profile=%a slot=%a win_flags=0x%016lx el2_wx=%u feat_nv2=%u\n",
    (mBootCfg.profile == ASI_BOOT_PROFILE_SECURITY_NV2) ? "security_nv2" : "gaming_wx",
    (mBootCfg.active_slot == ASI_BOOT_SLOT_B) ? "B" : "A",
    (UINT64)mBootCfg.win_flags,
    mBootCfg.el2_wx ? 1u : 0u,
    mBootCfg.feat_nv2 ? 1u : 0u
    ));
}

/**
  Process ESP tasks (persist pending crash record & read boot.cfg) when an ESP
  volume becomes available.
**/
STATIC
VOID
SyncWithEsp (
  VOID
  )
{
  EFI_HANDLE                       EspHandle;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_STATUS                       Status;

  if ((!mCrashValid || mCrashPersisted) && mBootCfgLoaded) {
    return;
  }

  EspHandle = FindBestEspHandle ();
  if (EspHandle == NULL) {
    return;
  }

  Status = gBS->HandleProtocol (EspHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR (Status) || (Fs == NULL)) {
    return;
  }

  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return;
  }

  if (mCrashValid && !mCrashPersisted && (mCrashBuf != NULL)) {
    Status = PersistCrashRecordToEsp (Root);
    if (!EFI_ERROR (Status)) {
      mCrashPersisted = TRUE;
      PublishCrashInfoVariable (TRUE);
      DEBUG ((
        DEBUG_INFO,
        "[ASIWIN-BLACKBOX] Persisted %uB crash record to \\EFI\\ASIWIN\\last_crash.bin\n",
        (UINT32)mCrashLen
        ));
      gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)mCrashBuf, mCrashPages);
      mCrashBuf   = NULL;
      mCrashPages = 0;
    } else {
      DEBUG ((DEBUG_WARN, "[ASIWIN-BLACKBOX] Failed to persist last_crash.bin: %r\n", Status));
    }
  }

  if (!mBootCfgLoaded) {
    TryReadBootCfgFromEsp (Root);
  }

  Root->Close (Root);
}

STATIC
VOID
EFIAPI
OnSimpleFileSystem (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Event;
  (VOID)Context;
  SyncWithEsp ();
}

STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Event;
  (VOID)Context;
  SyncWithEsp ();
}

/**
  DXE driver entry point for AsiWinBlackboxDxe.
**/
EFI_STATUS
EFIAPI
AsiWinBlackboxEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  /* 1. Capture outbound crash-only RAMOOPS record from EL2 (HVC 0xC6000041). */
  QueryAndCaptureEl2Blackbox ();

  /* 2. Watch for FAT32 ESP mount to write last_crash.bin & parse boot.cfg. */
  mFsNotifyEvent = EfiCreateProtocolNotifyEvent (
                     &gEfiSimpleFileSystemProtocolGuid,
                     TPL_CALLBACK,
                     OnSimpleFileSystem,
                     NULL,
                     &mFsRegistration
                     );

  /* 3. Final pass on ReadyToBoot before handing off to Windows Boot Manager. */
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  OnReadyToBoot,
                  NULL,
                  &gEfiEventReadyToBootGuid,
                  &mReadyToBootEvt
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-BLACKBOX] CreateEventEx(ReadyToBoot) failed: %r\n", Status));
  }

  /* Attempt immediate ESP sync if a filesystem is already mounted. */
  SyncWithEsp ();

  return EFI_SUCCESS;
}

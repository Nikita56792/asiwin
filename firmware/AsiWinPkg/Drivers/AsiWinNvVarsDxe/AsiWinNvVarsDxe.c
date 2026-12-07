/** @file
  AsiWinNvVarsDxe: ESP File-Backed UEFI NVRAM Persistence Driver for AsiWinPkg.

  Provides persistent non-volatile UEFI variable storage (\EFI\ASIWIN\NvVars.bin)
  on the FAT32 EFI System Partition while VariableRuntimeDxe runs cleanly in
  RAM-backed emulated mode (PcdEmuVariableNvModeEnable=TRUE) — never touching
  Apple Silicon SPI NOR flash.

  Lifecycle:
    1. Load phase (once, when the first FAT32 ESP containing \EFI\ASIWIN\ or
       \EFI\Microsoft\Boot\bootmgfw.efi mounts via EFI_SIMPLE_FILE_SYSTEM_PROTOCOL,
       or on explicit ASIWIN_NVVARS_PROTOCOL.Load()):
         - Opens \EFI\ASIWIN\NvVars.bin (falling back to \EFI\ASIWIN\NvVars.tmp
           for power-cut recovery).
         - Strictly validates magic ("ASINV01\0"), version (1), record count,
           framing, and IEEE 802.3 CRC-32 before mutating NVRAM.
         - Replays persistable non-volatile variables into gRT->SetVariable().
         - Missing or corrupt files silently fall back to defaults (never blocks boot).
    2. Save phase (on EFI_EVENT_GROUP_READY_TO_BOOT, EFI_RESET_NOTIFICATION_PROTOCOL,
       and explicit ASIWIN_NVVARS_PROTOCOL.Save()):
         - Enumerates all UEFI variables via gRT->GetNextVariableName().
         - Filters for persistable EFI_VARIABLE_NON_VOLATILE variables (excluding
           ephemeral consoles, read-only firmware globals, and oversize >64 KiB
           entries; safely capped at 256 KiB total).
         - Canonically sorts and serializes with header + IEEE 802.3 CRC-32.
         - Compares against last loaded/saved snapshot: skips ESP write entirely
           when unchanged (zero unnecessary disk I/O).
         - When changed, ensures \EFI\ASIWIN\ exists and writes atomically via
           NvVars.tmp -> Flush -> delete old NvVars.bin -> rename -> Flush.
    3. ExitBootServices guard:
         - Sets mAtRuntime = TRUE at TPL_NOTIFY on EFI_EVENT_GROUP_EXIT_BOOT_SERVICES.
         - Never attempts any Boot Services or SimpleFileSystem I/O at runtime.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Guid/FileInfo.h>
#include <Protocol/AsiWinNvVars.h>
#include <Protocol/DevicePath.h>
#include <Protocol/ResetNotification.h>
#include <Protocol/SimpleFileSystem.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

#include "AsiWinNvVarsFormat.h"

#define ASI_NVVARS_PATH_EFI_DIR      L"EFI"
#define ASI_NVVARS_PATH_ASIWIN_DIR   L"ASIWIN"
#define ASI_NVVARS_FILE_BIN          L"NvVars.bin"
#define ASI_NVVARS_FILE_TMP          L"NvVars.tmp"
#define ASI_NVVARS_FULL_PATH_BIN     L"\\EFI\\ASIWIN\\NvVars.bin"
#define ASI_NVVARS_FULL_PATH_TMP     L"\\EFI\\ASIWIN\\NvVars.tmp"
#define ASI_NVVARS_FULL_PATH_DIR     L"\\EFI\\ASIWIN"
#define ASI_NVVARS_WIN_BOOTMGR       L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi"
#define ASI_NVVARS_FALLBACK_BOOTAA64 L"\\EFI\\BOOT\\BOOTAA64.EFI"

/* ESP candidate priority levels (higher wins). */
#define ASI_ESP_PRIO_NONE          0u
#define ASI_ESP_PRIO_EFI_FALLBACK  1u
#define ASI_ESP_PRIO_WINDOWS_BOOT  2u
#define ASI_ESP_PRIO_ASIWIN_DIR    3u
#define ASI_ESP_PRIO_NVVARS_FILE   4u

/* Initial name/data scratch sizes for GetNextVariableName / GetVariable. */
#define ASI_NVVARS_INIT_NAME_BYTES  512u
#define ASI_NVVARS_INIT_DATA_BYTES  4096u

typedef struct {
  UINT32  SetCount;
  UINT32  UnchangedCount;
  UINT32  ErrorCount;
} ASI_NVVARS_REPLAY_CTX;

STATIC BOOLEAN     mAtRuntime            = FALSE;
STATIC BOOLEAN     mVarsLoaded           = FALSE;
STATIC BOOLEAN     mInSave               = FALSE;
STATIC BOOLEAN     mResetRegistered      = FALSE;
STATIC EFI_HANDLE  mEspHandle            = NULL;
STATIC UINT8       mEspPriority          = ASI_ESP_PRIO_NONE;

STATIC UINT8       *mLastSyncedBuf       = NULL;
STATIC UINTN       mLastSyncedLen        = 0;
STATIC UINT32      mLastSyncedCrc        = 0;
STATIC BOOLEAN     mHaveSyncedSnapshot   = FALSE;

STATIC EFI_EVENT   mFsNotifyEvent        = NULL;
STATIC VOID        *mFsRegistration      = NULL;
STATIC EFI_EVENT   mResetNotifyEvent     = NULL;
STATIC VOID        *mResetRegistration   = NULL;
STATIC EFI_EVENT   mReadyToBootEvent     = NULL;
STATIC EFI_EVENT   mExitBootServicesEvt  = NULL;

STATIC
EFI_STATUS
EFIAPI
ProtocolLoadNvVars (
  IN ASIWIN_NVVARS_PROTOCOL  *This
  );

STATIC
EFI_STATUS
EFIAPI
ProtocolSaveNvVars (
  IN ASIWIN_NVVARS_PROTOCOL  *This,
  IN CONST CHAR16            *Reason OPTIONAL
  );

STATIC ASIWIN_NVVARS_PROTOCOL  mNvVarsProtocol = {
  ProtocolLoadNvVars,
  ProtocolSaveNvVars
};

/**
  Return TRUE if the handle's device path belongs to an internal Firmware Volume.
**/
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

/**
  Check whether a file or directory exists on an already-opened volume root.
**/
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
    BOOLEAN  IsDir;

    IsDir = (BOOLEAN)((Info->Attribute & EFI_FILE_DIRECTORY) != 0);
    Match = (IsDir == ExpectDirectory);
  }

  if (Info != NULL) {
    FreePool (Info);
  }

  Node->Close (Node);
  return Match;
}

/**
  Score a SimpleFileSystem handle as an ESP candidate for \EFI\ASIWIN\NvVars.bin.
**/
STATIC
UINT8
ClassifyEspHandle (
  IN EFI_HANDLE  Handle
  )
{
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  UINT8                            Prio;

  if ((Handle == NULL) || IsFirmwareVolumeHandle (Handle)) {
    return ASI_ESP_PRIO_NONE;
  }

  Status = gBS->HandleProtocol (Handle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR (Status) || (Fs == NULL)) {
    return ASI_ESP_PRIO_NONE;
  }

  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return ASI_ESP_PRIO_NONE;
  }

  Prio = ASI_ESP_PRIO_NONE;
  if (RootPathExists (Root, ASI_NVVARS_FULL_PATH_BIN, FALSE) ||
      RootPathExists (Root, ASI_NVVARS_FULL_PATH_TMP, FALSE))
  {
    Prio = ASI_ESP_PRIO_NVVARS_FILE;
  } else if (RootPathExists (Root, ASI_NVVARS_FULL_PATH_DIR, TRUE)) {
    Prio = ASI_ESP_PRIO_ASIWIN_DIR;
  } else if (RootPathExists (Root, ASI_NVVARS_WIN_BOOTMGR, FALSE)) {
    Prio = ASI_ESP_PRIO_WINDOWS_BOOT;
  } else if (RootPathExists (Root, ASI_NVVARS_FALLBACK_BOOTAA64, FALSE)) {
    Prio = ASI_ESP_PRIO_EFI_FALLBACK;
  }

  Root->Close (Root);
  return Prio;
}

/**
  Locate the best mounted ESP handle meeting MinPriority.
**/
STATIC
EFI_HANDLE
FindBestEspHandle (
  IN  UINT8  MinPriority,
  OUT UINT8  *OutPriority OPTIONAL
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       HandleCount;
  UINTN       Idx;
  EFI_HANDLE  BestHandle;
  UINT8       BestPrio;

  BestHandle = NULL;
  BestPrio   = ASI_ESP_PRIO_NONE;

  Handles     = NULL;
  HandleCount = 0;
  Status      = gBS->LocateHandleBuffer (
                       ByProtocol,
                       &gEfiSimpleFileSystemProtocolGuid,
                       NULL,
                       &HandleCount,
                       &Handles
                       );
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    if (OutPriority != NULL) {
      *OutPriority = ASI_ESP_PRIO_NONE;
    }

    return NULL;
  }

  for (Idx = 0; Idx < HandleCount; Idx++) {
    UINT8  Prio;

    Prio = ClassifyEspHandle (Handles[Idx]);
    if ((Prio >= MinPriority) && (Prio > BestPrio)) {
      BestPrio   = Prio;
      BestHandle = Handles[Idx];
      if (BestPrio == ASI_ESP_PRIO_NVVARS_FILE) {
        break;
      }
    }
  }

  FreePool (Handles);

  if (OutPriority != NULL) {
    *OutPriority = BestPrio;
  }

  return BestHandle;
}

/**
  Update the cached canonical snapshot used to skip unnecessary ESP writes.
**/
STATIC
VOID
UpdateSyncedSnapshot (
  IN CONST UINT8  *Buf,
  IN UINTN        Len,
  IN UINT32       Crc
  )
{
  UINT8  *Copy;

  if ((Buf == NULL) || (Len == 0) || (Len > ASI_NVVARS_MAX_STORE_SIZE)) {
    return;
  }

  Copy = AllocateCopyPool (Len, Buf);
  if (Copy == NULL) {
    return;
  }

  if (mLastSyncedBuf != NULL) {
    FreePool (mLastSyncedBuf);
  }

  mLastSyncedBuf      = Copy;
  mLastSyncedLen      = Len;
  mLastSyncedCrc      = Crc;
  mHaveSyncedSnapshot = TRUE;
}

/**
  Read a regular file from Root into a newly allocated pool buffer (bounded by
  ASI_NVVARS_MAX_STORE_SIZE).
**/
STATIC
EFI_STATUS
ReadRegularFileBounded (
  IN  EFI_FILE_PROTOCOL  *Root,
  IN  CONST CHAR16       *Path,
  OUT UINT8              **OutBuf,
  OUT UINTN              *OutLen
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  UINTN              InfoSize;
  EFI_FILE_INFO      *Info;
  UINT64             FileSize;
  UINT8              *Buf;
  UINTN              TotalRead;

  *OutBuf = NULL;
  *OutLen = 0;

  Status = Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  InfoSize = SIZE_OF_EFI_FILE_INFO + 128;
  Info     = AllocatePool (InfoSize);
  if (Info == NULL) {
    File->Close (File);
    return EFI_OUT_OF_RESOURCES;
  }

  Status = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info);
  if (Status == EFI_BUFFER_TOO_SMALL) {
    FreePool (Info);
    Info = AllocatePool (InfoSize);
    if (Info == NULL) {
      File->Close (File);
      return EFI_OUT_OF_RESOURCES;
    }

    Status = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info);
  }

  if (EFI_ERROR (Status)) {
    FreePool (Info);
    File->Close (File);
    return Status;
  }

  if ((Info->Attribute & EFI_FILE_DIRECTORY) != 0) {
    FreePool (Info);
    File->Close (File);
    return EFI_UNSUPPORTED;
  }

  FileSize = Info->FileSize;
  FreePool (Info);

  if ((FileSize < ASI_NVVARS_HEADER_SIZE) || (FileSize > ASI_NVVARS_MAX_STORE_SIZE)) {
    File->Close (File);
    return EFI_BAD_BUFFER_SIZE;
  }

  Buf = AllocatePool ((UINTN)FileSize);
  if (Buf == NULL) {
    File->Close (File);
    return EFI_OUT_OF_RESOURCES;
  }

  TotalRead = 0;
  while (TotalRead < (UINTN)FileSize) {
    UINTN  Chunk;

    Chunk  = (UINTN)FileSize - TotalRead;
    Status = File->Read (File, &Chunk, Buf + TotalRead);
    if (EFI_ERROR (Status) || (Chunk == 0)) {
      FreePool (Buf);
      File->Close (File);
      return EFI_ERROR (Status) ? Status : EFI_END_OF_FILE;
    }

    TotalRead += Chunk;
  }

  File->Close (File);
  *OutBuf = Buf;
  *OutLen = TotalRead;
  return EFI_SUCCESS;
}

/**
  Visitor callback invoked by asi_nvvars_deserialize() for each validated record.
**/
STATIC
bool
ReplayVariableCallback (
  const asi_nvvars_record_t  *Rec,
  void                       *Ctx
  )
{
  ASI_NVVARS_REPLAY_CTX  *ReplayCtx;
  EFI_GUID               VendorGuid;
  EFI_STATUS             Status;
  UINT32                 ExistingAttrs;
  UINTN                  ExistingSize;
  UINT8                  *ExistingBuf;
  BOOLEAN                Identical;

  ReplayCtx = (ASI_NVVARS_REPLAY_CTX *)Ctx;
  CopyMem (&VendorGuid, Rec->vendor_guid.bytes, sizeof (EFI_GUID));

  /* Skip SetVariable if the exact same value & attributes are already present. */
  Identical    = FALSE;
  ExistingSize = Rec->data_size;
  ExistingBuf  = AllocatePool (Rec->data_size);
  if (ExistingBuf != NULL) {
    ExistingAttrs = 0;
    Status        = gRT->GetVariable (
                           (CHAR16 *)Rec->name,
                           &VendorGuid,
                           &ExistingAttrs,
                           &ExistingSize,
                           ExistingBuf
                           );
    if (!EFI_ERROR (Status) &&
        (ExistingAttrs == Rec->attributes) &&
        (ExistingSize == Rec->data_size) &&
        (CompareMem (ExistingBuf, Rec->data, Rec->data_size) == 0))
    {
      Identical = TRUE;
    }

    FreePool (ExistingBuf);
  }

  if (Identical) {
    ReplayCtx->UnchangedCount++;
    return true;
  }

  Status = gRT->SetVariable (
                  (CHAR16 *)Rec->name,
                  &VendorGuid,
                  Rec->attributes,
                  Rec->data_size,
                  (VOID *)Rec->data
                  );
  if (EFI_ERROR (Status)) {
    ReplayCtx->ErrorCount++;
    DEBUG ((
      DEBUG_WARN,
      "[ASIWIN-NVVARS] Skipping replay of '%s' (%g, attr=0x%x, %uB): %r\n",
      (CONST CHAR16 *)Rec->name,
      &VendorGuid,
      Rec->attributes,
      Rec->data_size,
      Status
      ));
  } else {
    ReplayCtx->SetCount++;
  }

  /* Never abort replay on a single protected/locked variable. */
  return true;
}

/**
  Try loading and replaying a single candidate file (\EFI\ASIWIN\NvVars.bin or .tmp).
**/
STATIC
EFI_STATUS
TryLoadSingleFile (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path,
  IN BOOLEAN            RecordSnapshot
  )
{
  EFI_STATUS                Status;
  UINT8                     *Buf;
  UINTN                     Len;
  asi_nvvars_header_info_t  Hdr;
  asi_nvvars_status_t       FmtStatus;
  ASI_NVVARS_REPLAY_CTX     ReplayCtx;
  UINT32                    Replayed;

  Buf    = NULL;
  Len    = 0;
  Status = ReadRegularFileBounded (Root, Path, &Buf, &Len);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&Hdr, sizeof (Hdr));
  FmtStatus = asi_nvvars_validate (Buf, Len, &Hdr);
  if (FmtStatus != ASI_NVVARS_OK) {
    DEBUG ((
      DEBUG_WARN,
      "[ASIWIN-NVVARS] Rejecting invalid %s (%u bytes, err=%u); proceeding with defaults\n",
      Path,
      (UINT32)Len,
      (UINT32)FmtStatus
      ));
    FreePool (Buf);
    return EFI_VOLUME_CORRUPTED;
  }

  ZeroMem (&ReplayCtx, sizeof (ReplayCtx));
  Replayed  = 0;
  FmtStatus = asi_nvvars_deserialize (Buf, Len, ReplayVariableCallback, &ReplayCtx, &Replayed);
  if (FmtStatus != ASI_NVVARS_OK) {
    DEBUG ((
      DEBUG_WARN,
      "[ASIWIN-NVVARS] Failed to deserialize %s (err=%u); proceeding with defaults\n",
      Path,
      (UINT32)FmtStatus
      ));
    FreePool (Buf);
    return EFI_VOLUME_CORRUPTED;
  }

  if (RecordSnapshot) {
    UpdateSyncedSnapshot (Buf, Len, Hdr.payload_crc32);
  }

  DEBUG ((
    DEBUG_INFO,
    "[ASIWIN-NVVARS] Loaded %u UEFI NV vars from %s (%u set, %u identical, %u skipped, %uB, CRC32=0x%08x)\n",
    Replayed,
    Path,
    ReplayCtx.SetCount,
    ReplayCtx.UnchangedCount,
    ReplayCtx.ErrorCount,
    (UINT32)Len,
    Hdr.payload_crc32
    ));

  FreePool (Buf);
  return EFI_SUCCESS;
}

/**
  Scan mounted ESP volumes and load \EFI\ASIWIN\NvVars.bin once.
**/
STATIC
EFI_STATUS
ScanAndLoadEsp (
  VOID
  )
{
  EFI_HANDLE                       BestHandle;
  UINT8                            BestPrio;
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;

  if (mAtRuntime) {
    return EFI_UNSUPPORTED;
  }

  if (mVarsLoaded) {
    return EFI_SUCCESS;
  }

  /* Only auto-bind during load to volumes with \EFI\ASIWIN\ or bootmgfw.efi. */
  BestHandle = FindBestEspHandle (ASI_ESP_PRIO_WINDOWS_BOOT, &BestPrio);
  if (BestHandle == NULL) {
    return EFI_NOT_FOUND;
  }

  if (BestPrio > mEspPriority) {
    mEspHandle   = BestHandle;
    mEspPriority = BestPrio;
  }

  if (BestPrio < ASI_ESP_PRIO_NVVARS_FILE) {
    /* ESP found (e.g. first boot with bootmgfw.efi), but no NvVars.bin yet. */
    return EFI_NOT_FOUND;
  }

  Status = gBS->HandleProtocol (BestHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR (Status) || (Fs == NULL)) {
    return Status;
  }

  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return Status;
  }

  Status = TryLoadSingleFile (Root, ASI_NVVARS_FULL_PATH_BIN, TRUE);
  if (EFI_ERROR (Status)) {
    /* Power-cut recovery fallback: try NvVars.tmp without snapshotting so next Save promotes it. */
    Status = TryLoadSingleFile (Root, ASI_NVVARS_FULL_PATH_TMP, FALSE);
  }

  Root->Close (Root);

  if (!EFI_ERROR (Status)) {
    mVarsLoaded  = TRUE;
    mEspHandle   = BestHandle;
    mEspPriority = ASI_ESP_PRIO_NVVARS_FILE;
  }

  return Status;
}

/**
  Write full buffer to an open EFI_FILE_PROTOCOL handle.
**/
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
    UINTN  Chunk;

    Chunk  = DataLen - Written;
    Status = File->Write (File, &Chunk, (VOID *)(Data + Written));
    if (EFI_ERROR (Status) || (Chunk == 0)) {
      return EFI_ERROR (Status) ? Status : EFI_VOLUME_FULL;
    }

    Written += Chunk;
  }

  return EFI_SUCCESS;
}

/**
  Delete a file inside Dir if it exists. (Delete() always closes its handle.)
**/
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
    /* UEFI Spec: EFI_FILE_PROTOCOL.Delete() always closes the handle. */
    File->Delete (File);
  }
}

/**
  Rename an open file inside its parent directory via EFI_FILE_INFO SetInfo.
**/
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

  /* Zeroed EFI_TIME fields instruct EnhancedFatDxe to preserve existing timestamps. */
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
  Atomically write OutBuf to \EFI\ASIWIN\NvVars.bin on FsHandle:
    1. Ensure \EFI\ASIWIN\ exists.
    2. Write complete image to NvVars.tmp + Flush.
    3. Delete previous NvVars.bin.
    4. Rename NvVars.tmp -> NvVars.bin via SetInfo + Flush.
    (Fallback: direct write of NvVars.bin if SetInfo rename is unsupported.)
**/
STATIC
EFI_STATUS
WriteNvVarsAtomically (
  IN EFI_HANDLE   FsHandle,
  IN CONST UINT8  *Data,
  IN UINTN        DataLen
  )
{
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *EfiDir;
  EFI_FILE_PROTOCOL                *AsiWinDir;
  EFI_FILE_PROTOCOL                *TmpFile;
  EFI_FILE_PROTOCOL                *BinFile;

  Root      = NULL;
  EfiDir    = NULL;
  AsiWinDir = NULL;
  TmpFile   = NULL;
  BinFile   = NULL;

  Status = gBS->HandleProtocol (FsHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR (Status) || (Fs == NULL)) {
    return Status;
  }

  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return Status;
  }

  Status = Root->Open (
                   Root,
                   &EfiDir,
                   ASI_NVVARS_PATH_EFI_DIR,
                   EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                   EFI_FILE_DIRECTORY
                   );
  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  Status = EfiDir->Open (
                     EfiDir,
                     &AsiWinDir,
                     ASI_NVVARS_PATH_ASIWIN_DIR,
                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                     EFI_FILE_DIRECTORY
                     );
  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  /* Step 1: Remove any stale temporary file and write complete NvVars.tmp. */
  DeleteFileIfPresent (AsiWinDir, ASI_NVVARS_FILE_TMP);

  Status = AsiWinDir->Open (
                        AsiWinDir,
                        &TmpFile,
                        ASI_NVVARS_FILE_TMP,
                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                        0
                        );
  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  Status = WriteAllToFile (TmpFile, Data, DataLen);
  if (EFI_ERROR (Status)) {
    /* Delete partial temp file (Delete closes TmpFile). */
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

  AsiWinDir->Flush (AsiWinDir);

  /* Step 2: Delete old NvVars.bin and atomically rename NvVars.tmp -> NvVars.bin. */
  DeleteFileIfPresent (AsiWinDir, ASI_NVVARS_FILE_BIN);

  Status = RenameOpenFile (TmpFile, ASI_NVVARS_FILE_BIN, DataLen);
  if (!EFI_ERROR (Status)) {
    TmpFile->Flush (TmpFile);
    TmpFile->Close (TmpFile);
    TmpFile = NULL;
    AsiWinDir->Flush (AsiWinDir);
    goto Cleanup;
  }

  /* Fallback if filesystem driver does not support SetInfo rename. */
  DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] Rename NvVars.tmp -> NvVars.bin returned %r; using direct write fallback\n", Status));
  TmpFile->Close (TmpFile);
  TmpFile = NULL;

  Status = AsiWinDir->Open (
                        AsiWinDir,
                        &BinFile,
                        ASI_NVVARS_FILE_BIN,
                        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                        0
                        );
  if (EFI_ERROR (Status)) {
    goto Cleanup;
  }

  Status = WriteAllToFile (BinFile, Data, DataLen);
  if (!EFI_ERROR (Status)) {
    Status = BinFile->Flush (BinFile);
  }

  BinFile->Close (BinFile);
  BinFile = NULL;

  if (!EFI_ERROR (Status)) {
    DeleteFileIfPresent (AsiWinDir, ASI_NVVARS_FILE_TMP);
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

  if (Root != NULL) {
    Root->Close (Root);
  }

  return Status;
}

/**
  Enumerate all live UEFI variables, filter & serialize them, and write
  \EFI\ASIWIN\NvVars.bin atomically ONLY if changed since last load/save.
**/
STATIC
EFI_STATUS
SaveNvVarsToEsp (
  IN CONST CHAR16  *Reason
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       TargetHandle;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *FsCheck;
  UINT8                            TargetPrio;

  CHAR16                           *NameBuf;
  UINTN                            NameCap;
  UINT8                            *DataBuf;
  UINTN                            DataCap;
  EFI_GUID                         VendorGuid;

  asi_nvvars_record_t              *Records;
  UINT8                            *Arena;
  UINTN                            ArenaUsed;
  UINTN                            RecordCount;
  UINTN                            EstimatedStoreBytes;
  UINTN                            Iter;

  UINT8                            *OutBuf;
  size_t                           OutLen;
  uint32_t                         OutCrc;
  asi_nvvars_status_t              FmtStatus;

  if (mAtRuntime || mInSave) {
    return EFI_UNSUPPORTED;
  }

  mInSave = TRUE;

  NameBuf = NULL;
  DataBuf = NULL;
  Records = NULL;
  Arena   = NULL;
  OutBuf  = NULL;

  /* Verify cached ESP handle is still live, otherwise scan mounted filesystems. */
  TargetHandle = NULL;
  if (mEspHandle != NULL) {
    Status = gBS->HandleProtocol (mEspHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&FsCheck);
    if (!EFI_ERROR (Status) && (FsCheck != NULL)) {
      TargetHandle = mEspHandle;
    } else {
      mEspHandle   = NULL;
      mEspPriority = ASI_ESP_PRIO_NONE;
    }
  }

  if (TargetHandle == NULL) {
    TargetPrio   = ASI_ESP_PRIO_NONE;
    TargetHandle = FindBestEspHandle (ASI_ESP_PRIO_WINDOWS_BOOT, &TargetPrio);
    if (TargetHandle == NULL) {
      TargetHandle = FindBestEspHandle (ASI_ESP_PRIO_EFI_FALLBACK, &TargetPrio);
    }

    if (TargetHandle == NULL) {
      DEBUG ((DEBUG_INFO, "[ASIWIN-NVVARS] Save(%s): no writable ESP mounted yet; skipping\n", Reason));
      Status = EFI_NOT_FOUND;
      goto Done;
    }

    mEspHandle   = TargetHandle;
    mEspPriority = TargetPrio;
  }

  /* Allocate bounded scratch buffers (freed cleanly before returning). */
  NameCap = ASI_NVVARS_INIT_NAME_BYTES;
  NameBuf = AllocateZeroPool (NameCap);
  DataCap = ASI_NVVARS_INIT_DATA_BYTES;
  DataBuf = AllocatePool (DataCap);
  Records = AllocatePool (ASI_NVVARS_MAX_RECORDS * sizeof (asi_nvvars_record_t));
  Arena   = AllocatePool (ASI_NVVARS_MAX_STORE_SIZE);
  OutBuf  = AllocatePool (ASI_NVVARS_MAX_STORE_SIZE);
  if ((NameBuf == NULL) || (DataBuf == NULL) || (Records == NULL) || (Arena == NULL) || (OutBuf == NULL)) {
    Status = EFI_OUT_OF_RESOURCES;
    goto Done;
  }

  ZeroMem (&VendorGuid, sizeof (VendorGuid));
  NameBuf[0]          = L'\0';
  ArenaUsed           = 0;
  RecordCount         = 0;
  EstimatedStoreBytes = ASI_NVVARS_HEADER_SIZE;

  for (Iter = 0; Iter < (ASI_NVVARS_MAX_RECORDS * 4u); Iter++) {
    UINTN   NameSize;
    UINT32  Attrs;
    UINTN   DataSize;
    UINTN   ActualNameBytes;

    NameSize = NameCap;
    Status   = gRT->GetNextVariableName (&NameSize, NameBuf, &VendorGuid);
    if (Status == EFI_BUFFER_TOO_SMALL) {
      CHAR16  *NewNameBuf;
      UINTN   NewCap;

      NewCap     = (NameSize > (NameCap * 2u)) ? NameSize : (NameCap * 2u);
      NewNameBuf = AllocateZeroPool (NewCap);
      if (NewNameBuf == NULL) {
        Status = EFI_OUT_OF_RESOURCES;
        goto Done;
      }

      CopyMem (NewNameBuf, NameBuf, NameCap);
      FreePool (NameBuf);
      NameBuf  = NewNameBuf;
      NameCap  = NewCap;
      NameSize = NameCap;
      Status   = gRT->GetNextVariableName (&NameSize, NameBuf, &VendorGuid);
    }

    if (Status == EFI_NOT_FOUND) {
      Status = EFI_SUCCESS;
      break;
    }

    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] GetNextVariableName stopped with %r\n", Status));
      break;
    }

    ActualNameBytes = StrSize (NameBuf);
    if ((ActualNameBytes < 4u) || (ActualNameBytes > ASI_NVVARS_MAX_NAME_BYTES)) {
      continue;
    }

    Attrs    = 0;
    DataSize = DataCap;
    Status   = gRT->GetVariable (NameBuf, &VendorGuid, &Attrs, &DataSize, DataBuf);
    if (Status == EFI_BUFFER_TOO_SMALL) {
      if (DataSize > ASI_NVVARS_MAX_VAR_DATA_SIZE) {
        /* Oversize >64 KiB variable: skip without allocating. */
        continue;
      }

      FreePool (DataBuf);
      DataCap = DataSize;
      DataBuf = AllocatePool (DataCap);
      if (DataBuf == NULL) {
        Status = EFI_OUT_OF_RESOURCES;
        goto Done;
      }

      Attrs  = 0;
      Status = gRT->GetVariable (NameBuf, &VendorGuid, &Attrs, &DataSize, DataBuf);
    }

    if (EFI_ERROR (Status)) {
      continue;
    }

    {
      asi_nvvars_guid_t  GuidBytes;

      CopyMem (GuidBytes.bytes, &VendorGuid, sizeof (GuidBytes.bytes));
      if (!asi_nvvars_should_persist (
             (const uint16_t *)NameBuf,
             (uint32_t)ActualNameBytes,
             &GuidBytes,
             Attrs,
             (uint32_t)DataSize
             ))
      {
        continue;
      }

      /* Enforce total 256 KiB store cap and max record count safely. */
      {
        UINTN  RecSerializedSize;
        UINTN  AlignedNameOff;
        UINTN  DataOff;
        UINTN  NextArenaUsed;

        RecSerializedSize = ASI_NVVARS_RECORD_HEADER_SIZE + ActualNameBytes + DataSize;
        if ((RecordCount >= ASI_NVVARS_MAX_RECORDS) ||
            (EstimatedStoreBytes + RecSerializedSize > ASI_NVVARS_MAX_STORE_SIZE))
        {
          DEBUG ((
            DEBUG_WARN,
            "[ASIWIN-NVVARS] 256 KiB store cap reached; skipping '%s' (%uB)\n",
            NameBuf,
            (UINT32)DataSize
            ));
          continue;
        }

        /* Keep each UTF-16LE name copy 2-byte aligned inside Arena. */
        AlignedNameOff = (ArenaUsed + 1u) & ~(UINTN)1u;
        DataOff        = AlignedNameOff + ActualNameBytes;
        NextArenaUsed  = DataOff + DataSize;
        if (NextArenaUsed > ASI_NVVARS_MAX_STORE_SIZE) {
          continue;
        }

        CopyMem (Arena + AlignedNameOff, NameBuf, ActualNameBytes);
        CopyMem (Arena + DataOff, DataBuf, DataSize);
        ArenaUsed = NextArenaUsed;

        Records[RecordCount].vendor_guid = GuidBytes;
        Records[RecordCount].attributes  = Attrs;
        Records[RecordCount].name        = (const uint16_t *)(Arena + AlignedNameOff);
        Records[RecordCount].name_bytes  = (uint32_t)ActualNameBytes;
        Records[RecordCount].data        = Arena + DataOff;
        Records[RecordCount].data_size   = (uint32_t)DataSize;
        RecordCount++;
        EstimatedStoreBytes += RecSerializedSize;
      }
    }
  }

  OutLen    = 0;
  OutCrc    = 0;
  FmtStatus = asi_nvvars_serialize (
                Records,
                RecordCount,
                OutBuf,
                ASI_NVVARS_MAX_STORE_SIZE,
                &OutLen,
                &OutCrc
                );
  if (FmtStatus != ASI_NVVARS_OK) {
    DEBUG ((DEBUG_ERROR, "[ASIWIN-NVVARS] Serialize failed (err=%u)\n", (UINT32)FmtStatus));
    Status = EFI_DEVICE_ERROR;
    goto Done;
  }

  /* Unchanged-skip: zero unnecessary ESP writes when payload + CRC-32 match. */
  if (mHaveSyncedSnapshot &&
      asi_nvvars_buffers_equal (
        OutBuf,
        OutLen,
        OutCrc,
        mLastSyncedBuf,
        mLastSyncedLen,
        mLastSyncedCrc
        ))
  {
    DEBUG ((
      DEBUG_INFO,
      "[ASIWIN-NVVARS] Save(%s): unchanged (%u vars, %uB, CRC32=0x%08x) — skipping ESP write\n",
      Reason,
      (UINT32)RecordCount,
      (UINT32)OutLen,
      OutCrc
      ));
    Status = EFI_SUCCESS;
    goto Done;
  }

  Status = WriteNvVarsAtomically (TargetHandle, OutBuf, OutLen);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_WARN,
      "[ASIWIN-NVVARS] Save(%s): atomic ESP write failed (%r)\n",
      Reason,
      Status
      ));
    goto Done;
  }

  UpdateSyncedSnapshot (OutBuf, OutLen, OutCrc);
  mVarsLoaded  = TRUE;
  mEspPriority = ASI_ESP_PRIO_NVVARS_FILE;

  DEBUG ((
    DEBUG_INFO,
    "[ASIWIN-NVVARS] Save(%s): persisted %u UEFI NV vars (%uB, CRC32=0x%08x) to %s\n",
    Reason,
    (UINT32)RecordCount,
    (UINT32)OutLen,
    OutCrc,
    ASI_NVVARS_FULL_PATH_BIN
    ));

Done:
  if (OutBuf != NULL) {
    FreePool (OutBuf);
  }

  if (Arena != NULL) {
    FreePool (Arena);
  }

  if (Records != NULL) {
    FreePool (Records);
  }

  if (DataBuf != NULL) {
    FreePool (DataBuf);
  }

  if (NameBuf != NULL) {
    FreePool (NameBuf);
  }

  mInSave = FALSE;
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
ProtocolLoadNvVars (
  IN ASIWIN_NVVARS_PROTOCOL  *This
  )
{
  return ScanAndLoadEsp ();
}

STATIC
EFI_STATUS
EFIAPI
ProtocolSaveNvVars (
  IN ASIWIN_NVVARS_PROTOCOL  *This,
  IN CONST CHAR16            *Reason OPTIONAL
  )
{
  return SaveNvVarsToEsp ((Reason != NULL) ? Reason : L"BDS");
}

/**
  Protocol notification callback: fires as each FAT32 filesystem mounts.
**/
STATIC
VOID
EFIAPI
OnSimpleFileSystemProtocol (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mAtRuntime || mVarsLoaded) {
    return;
  }

  ScanAndLoadEsp ();
}

/**
  ReadyToBoot callback: ensures load was attempted, then persists any changed
  non-volatile UEFI variables before launching bootmgfw.efi / UEFI Shell.
**/
STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mAtRuntime) {
    return;
  }

  if (!mVarsLoaded) {
    ScanAndLoadEsp ();
  }

  SaveNvVarsToEsp (L"ReadyToBoot");
}

/**
  ResetNotification callback: flushes changed UEFI variables to ESP prior to
  warm/cold reboot or shutdown (invoked ONLY while Boot Services are active).
**/
STATIC
VOID
EFIAPI
OnResetSystem (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  if (mAtRuntime) {
    return;
  }

  SaveNvVarsToEsp (L"ResetSystem");
}

/**
  Attach OnResetSystem to EFI_RESET_NOTIFICATION_PROTOCOL if available.
**/
STATIC
VOID
TryRegisterResetNotify (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_RESET_NOTIFICATION_PROTOCOL  *ResetNotify;

  if (mResetRegistered || mAtRuntime) {
    return;
  }

  Status = gBS->LocateProtocol (&gEfiResetNotificationProtocolGuid, NULL, (VOID **)&ResetNotify);
  if (EFI_ERROR (Status) || (ResetNotify == NULL)) {
    return;
  }

  Status = ResetNotify->RegisterResetNotify (ResetNotify, OnResetSystem);
  if (!EFI_ERROR (Status) || (Status == EFI_ALREADY_STARTED)) {
    mResetRegistered = TRUE;
    DEBUG ((DEBUG_INFO, "[ASIWIN-NVVARS] Registered EFI_RESET_NOTIFICATION_PROTOCOL save hook\n"));
  }
}

STATIC
VOID
EFIAPI
OnResetNotificationProtocol (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  TryRegisterResetNotify ();
}

/**
  ExitBootServices callback: permanently disables all Boot Services / ESP I/O.
**/
STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mAtRuntime = TRUE;
}

/**
  DXE driver entry point.
**/
EFI_STATUS
EFIAPI
AsiWinNvVarsEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  /* Install ASIWIN_NVVARS_PROTOCOL for explicit BDS Load/Save hooks. */
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gAsiWinNvVarsProtocolGuid,
                  &mNvVarsProtocol,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] InstallProtocol failed: %r\n", Status));
  }

  /* Watch for FAT32 ESP mounts (AppleAnsDxe / NvmExpressDxe / RamDiskDxe -> FatDxe). */
  mFsNotifyEvent = EfiCreateProtocolNotifyEvent (
                     &gEfiSimpleFileSystemProtocolGuid,
                     TPL_CALLBACK,
                     OnSimpleFileSystemProtocol,
                     NULL,
                     &mFsRegistration
                     );

  /* Persist modified variables right before OS / Boot Manager / Shell launch. */
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  OnReadyToBoot,
                  NULL,
                  &gEfiEventReadyToBootGuid,
                  &mReadyToBootEvent
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] CreateEventEx(ReadyToBoot) failed: %r\n", Status));
  }

  /* Persist modified variables on ResetSystem() during boot services. */
  TryRegisterResetNotify ();
  if (!mResetRegistered) {
    mResetNotifyEvent = EfiCreateProtocolNotifyEvent (
                          &gEfiResetNotificationProtocolGuid,
                          TPL_CALLBACK,
                          OnResetNotificationProtocol,
                          NULL,
                          &mResetRegistration
                          );
  }

  /* Guarantee zero file/BS access after ExitBootServices(). */
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  OnExitBootServices,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &mExitBootServicesEvt
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] CreateEventEx(ExitBootServices) failed: %r\n", Status));
  }

  DEBUG ((DEBUG_INFO, "[ASIWIN-NVVARS] Initialized ESP file-backed UEFI NVRAM driver (\\EFI\\ASIWIN\\NvVars.bin)\n"));
  return EFI_SUCCESS;
}

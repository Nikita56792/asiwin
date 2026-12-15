/** @file
  AsiWinNvVarsDxe: ESP File-Backed & Post-ExitBootServices Runtime UEFI NVRAM
  Persistence Driver for AsiWinPkg.

  Provides persistent non-volatile UEFI variable storage (\EFI\ASIWIN\NvVars.bin)
  on the FAT32 EFI System Partition while VariableRuntimeDxe runs cleanly in
  RAM-backed emulated mode (PcdEmuVariableNvModeEnable=TRUE) — never touching
  Apple Silicon SPI NOR flash.

  Lifecycle:
    1. Boot Init (DXE_RUNTIME_DRIVER):
         - Allocates physically contiguous EfiRuntimeServicesData buffers:
             * mRuntimeMailbox (ASIMBX1\0 64-byte header + 512 KiB ASINV02\0 payload)
             * mRuntimeStore   (offset-addressed shadow NV store with tombstone ring)
             * mRuntimeWorkBuf (512 KiB zero-alloc runtime serialization scratch)
         - Probes EL2 SMCCC64 HVC ASI_NVVARS_RUNTIME_HVC_ID (0xC6000040):
             * OP_QUERY           (0): probe availability (safe fallback on ENOSYS / -1)
             * OP_LOAD            (3): read back any runtime-flushed mailbox from prior boot
             * OP_REGISTER        (1): register mRuntimeMailboxPhys GPA with EL2
             * OP_COMMIT_SEAL     (4): seal authenticated NVRAM to EL2 vault at EndOfDxe
             * OP_LOCK_END_OF_DXE (5): latch irreversible EndOfDxe auth lock in EL2
         - Hooks gRT->SetVariable and gRT->ResetSystem (updating gRT->Hdr.CRC32)
           and registers EVT_SIGNAL_VIRTUAL_ADDRESS_CHANGE to convert all runtime
           pointers cleanly (keeping mRuntimeMailboxPhys as physical GPA for EL2).
    2. Boot Load phase (once on ESP mount or ASIWIN_NVVARS_PROTOCOL.Load()):
         - If EL2 OP_LOAD already restored a newer runtime-modified mailbox,
           preserves it and schedules ESP writeback on next Save.
         - Otherwise opens \EFI\ASIWIN\NvVars.bin (falling back to NvVars.tmp),
           validates magic/version (ASINV02 or legacy ASINV01)/framing/CRC-32,
           and replays into NVRAM.
    3. EndOfDxe & Boot Save phase (EndOfDxe, ReadyToBoot, ResetNotification, Protocol.Save()):
         - Enumerates live NV variables, canonically serializes into ASINV02\0
           (preserving TimeStamp, MonotonicCount, PubKeyIndex up to 512 KiB total
           and 64 KiB per variable for Microsoft UEFI dbx), updates mRuntimeStore
           + baseline mRuntimeMailbox, and atomically writes \EFI\ASIWIN\NvVars.bin
           on ESP only when changed.
         - On gEfiEndOfDxeEventGroupGuid: invokes EL2 HVC 0xC6000040 OP_COMMIT_SEAL
           followed by OP_LOCK_END_OF_DXE and latches local mEndOfDxeLocked.
    4. Post-ExitBootServices Runtime phase (mAtRuntime == TRUE):
         - Zero Boot Services, zero heap allocations, zero FAT32 I/O.
         - gRT->SetVariable delegates to VariableRuntimeDxe first, then mirrors
           validated NV mutations (creates, updates, appends, delete tombstones,
           and authenticated TimeStamp updates) into mRuntimeStore, commits a
           canonical ASINV02\0 snapshot with monotonic Sequence + dual CRC-32
           into mRuntimeMailbox, cleans data cachelines, and invokes EL2 HVC
           OP_FLUSH (0xC6000040, OP=2).
         - If EL2 returns ENOSYS / SMCCC_NOT_SUPPORTED, gracefully disables
           further HVCs while retaining the intact dirty mailbox in RAM.
         - gRT->ResetSystem issues a final dirty-mailbox flush before resetting.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Guid/FileInfo.h>
#include <Protocol/AsiWinNvVars.h>
#include <Protocol/DevicePath.h>
#include <Protocol/ResetNotification.h>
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
#include <Library/UefiRuntimeLib.h>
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

/* Initial name/data scratch sizes for Boot Services enumeration. */
#define ASI_NVVARS_INIT_NAME_BYTES  512u
#define ASI_NVVARS_INIT_DATA_BYTES  4096u

/* Standard EL2 SMCCC64 probe constants (matching AsiWinHvcSerialPortLib). */
#define ASI_PSCI_VERSION_ID         0x84000000ULL
#define ASI_WEL2_VERSION_ID         0xC6000000ULL
#define ASI_WEL2_VERSION_TAG        0x57454C32ULL

typedef struct {
  UINT32  SetCount;
  UINT32  UnchangedCount;
  UINT32  ErrorCount;
} ASI_NVVARS_REPLAY_CTX;

/* Boot Services state (never dereferenced when mAtRuntime == TRUE). */
STATIC BOOLEAN     mVarsLoaded           = FALSE;
STATIC BOOLEAN     mInSave               = FALSE;
STATIC BOOLEAN     mResetRegistered      = FALSE;
STATIC BOOLEAN     mHaveEl2LoadedMailbox = FALSE;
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
STATIC EFI_EVENT   mEndOfDxeEvent        = NULL;
STATIC EFI_EVENT   mReadyToBootEvent     = NULL;
STATIC EFI_EVENT   mExitBootServicesEvt  = NULL;
STATIC EFI_EVENT   mVirtualAddrChangeEvt = NULL;

/* Runtime Services state (resides in EfiRuntimeServicesData; pointers converted
 * in OnVirtualAddressChange except mRuntimeMailboxPhys which stays a GPA). */
STATIC BOOLEAN                mAtRuntime            = FALSE;
STATIC BOOLEAN                mRuntimeReady         = FALSE;
STATIC BOOLEAN                mRuntimeStoreSynced   = FALSE;
STATIC BOOLEAN                mEndOfDxeLocked       = FALSE;
STATIC BOOLEAN                mInRuntimeHook        = FALSE;
STATIC BOOLEAN                mEl2NvramHvcAvailable = FALSE;

STATIC EFI_SET_VARIABLE       mOrigSetVariable      = NULL;
STATIC EFI_RESET_SYSTEM       mOrigResetSystem      = NULL;
STATIC UINT8                  *mRuntimeMailbox      = NULL;
STATIC EFI_PHYSICAL_ADDRESS   mRuntimeMailboxPhys   = 0;
STATIC asi_nvvars_rt_store_t  *mRuntimeStore        = NULL;
STATIC UINT8                  *mRuntimeWorkBuf      = NULL;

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
  Return TRUE if an SMCCC64 HVC return code indicates unsupported / ENOSYS.
**/
STATIC
BOOLEAN
IsEl2HvcNotSupported (
  IN UINTN  Ret
  )
{
  INT64  SignedRet;

  SignedRet = (INT64)Ret;
  return (BOOLEAN)((SignedRet == -1) ||
                   ((Ret & 0xFFFFFFFFULL) == 0xFFFFFFFFULL) ||
                   (SignedRet == -38));
}

/**
  Safely compute the UTF-16LE byte length (including terminating NUL) of a
  UEFI variable name, bounded by MaxBytes (zero Boot Services calls).
**/
STATIC
UINT32
BoundedUtf16ByteLen (
  IN CONST CHAR16  *Str,
  IN UINT32        MaxBytes
  )
{
  UINT32  MaxChars;
  UINT32  Idx;

  if ((Str == NULL) || (MaxBytes < 4u)) {
    return 0u;
  }

  MaxChars = MaxBytes / 2u;
  for (Idx = 0u; Idx < MaxChars; Idx++) {
    if (Str[Idx] == L'\0') {
      if (Idx == 0u) {
        return 0u;
      }

      return (Idx + 1u) * 2u;
    }
  }

  return 0u;
}

/**
  Clean data cachelines covering mRuntimeMailbox and issue EL2 HVC OP_FLUSH.
  100% runtime-safe: zero Boot Services calls, zero heap allocations.
**/
STATIC
VOID
FlushRuntimeMailboxToEl2 (
  IN UINT64  Sequence
  )
{
  UINT32        PayloadLen;
  UINTN         FlushBytes;
  ARM_HVC_ARGS  Args;

  if ((mRuntimeMailbox == NULL) || (mRuntimeMailboxPhys == 0)) {
    return;
  }

  PayloadLen = ((UINT32)mRuntimeMailbox[0x1C]) |
               ((UINT32)mRuntimeMailbox[0x1D] << 8) |
               ((UINT32)mRuntimeMailbox[0x1E] << 16) |
               ((UINT32)mRuntimeMailbox[0x1F] << 24);
  FlushBytes = ASI_NVVARS_MBOX_HEADER_SIZE;
  if (PayloadLen <= ASI_NVVARS_MAX_STORE_SIZE) {
    FlushBytes += PayloadLen;
  }

  MemoryFence ();
  WriteBackDataCacheRange (mRuntimeMailbox, FlushBytes);

  if (!mEl2NvramHvcAvailable) {
    return;
  }

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = (UINTN)ASI_NVVARS_RUNTIME_HVC_ID;
  Args.Arg1 = (UINTN)ASI_NVVARS_HVC_OP_FLUSH;
  Args.Arg2 = (UINTN)mRuntimeMailboxPhys;
  Args.Arg3 = (UINTN)Sequence;
  ArmCallHvc (&Args);

  if (Args.Arg0 == 0) {
    if (asi_nvvars_mbox_mark_flushed (
          mRuntimeMailbox,
          ASI_NVVARS_MBOX_TOTAL_SIZE,
          Sequence
          ) == ASI_NVVARS_OK)
    {
      MemoryFence ();
      WriteBackDataCacheRange (mRuntimeMailbox, ASI_NVVARS_MBOX_HEADER_SIZE);
    }
  } else if (IsEl2HvcNotSupported (Args.Arg0)) {
    /* Graceful fallback: stop issuing EL2 HVCs while preserving dirty RAM mailbox. */
    mEl2NvramHvcAvailable = FALSE;
  }
}

/**
  UEFI Runtime Service hook for gRT->SetVariable().
  Validates and updates VariableRuntimeDxe first, then mirrors persistable NV
  mutations into mRuntimeStore and atomically commits + flushes mRuntimeMailbox
  after ExitBootServices (enabling bcdedit /bootsequence & Windows Update NVRAM
  persistence across cold boots).
**/
STATIC
EFI_STATUS
EFIAPI
AsiWinRuntimeSetVariable (
  IN CHAR16    *VariableName,
  IN EFI_GUID  *VendorGuid,
  IN UINT32    Attributes,
  IN UINTN     DataSize,
  IN VOID      *Data
  )
{
  EFI_STATUS           Status;
  BOOLEAN              AtRuntime;
  UINT32               NameBytes;
  asi_nvvars_guid_t    GuidBytes;
  asi_nvvars_status_t  FmtStatus;
  bool                 Changed;
  uint64_t             NewSeq;

  if (mOrigSetVariable == NULL) {
    return EFI_UNSUPPORTED;
  }

  /* Delegate first to VariableRuntimeDxe (AuthVariableLib + VariablePolicyLib + live RAM store). */
  Status = mOrigSetVariable (VariableName, VendorGuid, Attributes, DataSize, Data);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (mInRuntimeHook || !mRuntimeReady ||
      (mRuntimeStore == NULL) || (mRuntimeMailbox == NULL) || (mRuntimeWorkBuf == NULL))
  {
    return Status;
  }

  AtRuntime = (BOOLEAN)(mAtRuntime || EfiAtRuntime ());

  /* During early boot before baseline sync, ReadyToBoot will capture the full table. */
  if (!AtRuntime && !mRuntimeStoreSynced) {
    return Status;
  }

  if ((VariableName == NULL) || (VendorGuid == NULL)) {
    return Status;
  }

  NameBytes = BoundedUtf16ByteLen (VariableName, ASI_NVVARS_MAX_NAME_BYTES);
  if (NameBytes == 0u) {
    return Status;
  }

  mInRuntimeHook = TRUE;
  CopyMem (GuidBytes.bytes, VendorGuid, sizeof (GuidBytes.bytes));

  {
    const uint8_t           *PayloadPtr;
    UINTN                   PayloadSize;
    asi_nvvars_auth_meta_t  AuthMeta;
    const asi_nvvars_auth_meta_t *AuthMetaPtr;

    PayloadPtr  = (const uint8_t *)Data;
    PayloadSize = DataSize;
    ZeroMem (&AuthMeta, sizeof (AuthMeta));
    AuthMetaPtr = NULL;

    /*
     * Unwrap EFI_VARIABLE_AUTHENTICATION_2 (TimeStamp[16] + WIN_CERTIFICATE_UEFI_GUID)
     * or EFI_VARIABLE_AUTHENTICATION (MonotonicCount[8] + WIN_CERTIFICATE_UEFI_GUID)
     * so mRuntimeStore preserves canonical ASINV02 auth metadata and raw payload
     * (supporting up to 64 KiB dbx payloads even when wrapped in PKCS#7 headers).
     */
    if (((Attributes & ASI_EFI_VAR_TIME_BASED_AUTH_WRITE) != 0u) &&
        (PayloadPtr != NULL) &&
        (PayloadSize >= (ASI_NVVARS_EFI_TIME_SIZE + 24u)))
    {
      UINT32  CertLen;
      UINTN   HdrLen;

      asi_nvvars_decode_efi_time (PayloadPtr, &AuthMeta.time_stamp);
      CertLen = ((UINT32)PayloadPtr[16]) |
                ((UINT32)PayloadPtr[17] << 8) |
                ((UINT32)PayloadPtr[18] << 16) |
                ((UINT32)PayloadPtr[19] << 24);
      HdrLen = (UINTN)ASI_NVVARS_EFI_TIME_SIZE + (UINTN)CertLen;
      if ((CertLen >= 24u) && (HdrLen <= PayloadSize)) {
        PayloadPtr  += HdrLen;
        PayloadSize -= HdrLen;
        AuthMeta.flags = ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH;
        AuthMetaPtr    = &AuthMeta;
      }
    } else if (((Attributes & ASI_EFI_VAR_AUTHENTICATED_WRITE_ACCESS) != 0u) &&
               (PayloadPtr != NULL) &&
               (PayloadSize >= (8u + 24u)))
    {
      UINT32  CertLen;
      UINTN   HdrLen;
      UINT64  MonoLo;
      UINT64  MonoHi;

      MonoLo = ((UINT64)PayloadPtr[0]) |
               ((UINT64)PayloadPtr[1] << 8) |
               ((UINT64)PayloadPtr[2] << 16) |
               ((UINT64)PayloadPtr[3] << 24);
      MonoHi = ((UINT64)PayloadPtr[4]) |
               ((UINT64)PayloadPtr[5] << 8) |
               ((UINT64)PayloadPtr[6] << 16) |
               ((UINT64)PayloadPtr[7] << 24);
      AuthMeta.monotonic_count = MonoLo | (MonoHi << 32);
      CertLen = ((UINT32)PayloadPtr[8]) |
                ((UINT32)PayloadPtr[9] << 8) |
                ((UINT32)PayloadPtr[10] << 16) |
                ((UINT32)PayloadPtr[11] << 24);
      HdrLen = 8u + (UINTN)CertLen;
      if ((CertLen >= 24u) && (HdrLen <= PayloadSize)) {
        PayloadPtr  += HdrLen;
        PayloadSize -= HdrLen;
        AuthMeta.flags = ASI_NVVARS_REC_FLAG_HAS_AUTH_META | ASI_NVVARS_REC_FLAG_MONOTONIC_AUTH;
        AuthMetaPtr    = &AuthMeta;
      }
    }

    if (PayloadSize > ASI_NVVARS_MAX_VAR_DATA_SIZE) {
      mInRuntimeHook = FALSE;
      return Status;
    }

    Changed   = false;
    FmtStatus = asi_nvvars_rt_store_set_auth (
                  mRuntimeStore,
                  (const uint16_t *)VariableName,
                  NameBytes,
                  &GuidBytes,
                  Attributes,
                  (PayloadSize > 0u) ? PayloadPtr : NULL,
                  (uint32_t)PayloadSize,
                  AuthMetaPtr,
                  AtRuntime ? true : false,
                  mRuntimeWorkBuf,
                  ASI_NVVARS_MAX_STORE_SIZE,
                  &Changed
                  );
  }

  if ((FmtStatus == ASI_NVVARS_OK) && Changed && AtRuntime) {
    NewSeq    = 0u;
    FmtStatus = asi_nvvars_rt_store_commit_mailbox (
                  mRuntimeStore,
                  mRuntimeMailbox,
                  ASI_NVVARS_MBOX_TOTAL_SIZE,
                  mRuntimeWorkBuf,
                  ASI_NVVARS_MAX_STORE_SIZE,
                  true,
                  &NewSeq
                  );
    if (FmtStatus == ASI_NVVARS_OK) {
      FlushRuntimeMailboxToEl2 (NewSeq);
    }
  }

  mInRuntimeHook = FALSE;
  return Status;
}

/**
  UEFI Runtime Service hook for gRT->ResetSystem().
  Flushes any pending dirty runtime NVRAM mailbox to EL2 before invoking the
  underlying platform PSCI/EL2 ResetSystem implementation.
**/
STATIC
VOID
EFIAPI
AsiWinRuntimeResetSystem (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  uint64_t  DirtySeq;

  if ((mAtRuntime || EfiAtRuntime ()) &&
      mRuntimeReady &&
      (mRuntimeMailbox != NULL))
  {
    DirtySeq = 0u;
    if (asi_nvvars_mbox_is_dirty (
          mRuntimeMailbox,
          ASI_NVVARS_MBOX_TOTAL_SIZE,
          &DirtySeq
          ))
    {
      FlushRuntimeMailboxToEl2 (DirtySeq);
    }
  }

  if (mOrigResetSystem != NULL) {
    mOrigResetSystem (ResetType, ResetStatus, DataSize, ResetData);
  }
}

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
  Synchronize the pre-allocated EfiRuntimeServicesData shadow store and baseline
  mailbox from a validated canonical ASINV02\0 (or legacy ASINV01\0) image
  during Boot Services.
**/
STATIC
VOID
SyncRuntimeShadowFromBlob (
  IN CONST UINT8  *Blob,
  IN UINTN        BlobLen,
  IN BOOLEAN      CommitBaselineMailbox
  )
{
  asi_nvvars_status_t  FmtStatus;

  if (!mRuntimeReady || (mRuntimeStore == NULL) || (mRuntimeMailbox == NULL) ||
      (mRuntimeWorkBuf == NULL) || (Blob == NULL) || (BlobLen < ASI_NVVARS_HEADER_SIZE))
  {
    return;
  }

  if (!asi_nvvars_rt_store_is_end_of_dxe_locked (mRuntimeStore)) {
    FmtStatus = asi_nvvars_rt_store_load_blob (mRuntimeStore, Blob, BlobLen);
    if (FmtStatus != ASI_NVVARS_OK) {
      DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] Runtime shadow load_blob failed (err=%u)\n", (UINT32)FmtStatus));
      return;
    }

    mRuntimeStoreSynced = TRUE;
  }

  if (CommitBaselineMailbox) {
    uint64_t  Seq = 0u;

    FmtStatus = asi_nvvars_rt_store_commit_mailbox (
                  mRuntimeStore,
                  mRuntimeMailbox,
                  ASI_NVVARS_MBOX_TOTAL_SIZE,
                  mRuntimeWorkBuf,
                  ASI_NVVARS_MAX_STORE_SIZE,
                  false,
                  &Seq
                  );
    if (FmtStatus == ASI_NVVARS_OK) {
      /* Baseline boot snapshot is already synchronized with ESP/RAM; mark clean. */
      (void)asi_nvvars_mbox_mark_flushed (
              mRuntimeMailbox,
              ASI_NVVARS_MBOX_TOTAL_SIZE,
              Seq
              );
      MemoryFence ();
      WriteBackDataCacheRange (mRuntimeMailbox, ASI_NVVARS_MBOX_HEADER_SIZE + BlobLen);
    }
  }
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
  EFI_SET_VARIABLE       SetVarFn;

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

  SetVarFn = (mOrigSetVariable != NULL) ? mOrigSetVariable : gRT->SetVariable;
  Status   = SetVarFn (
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

  SyncRuntimeShadowFromBlob (Buf, Len, FALSE);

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

  /* If EL2 already supplied a fresher runtime-modified NVRAM mailbox on boot,
   * bind the ESP handle for writeback without clobbering runtime updates. */
  if (mHaveEl2LoadedMailbox) {
    mVarsLoaded = TRUE;
    DEBUG ((
      DEBUG_INFO,
      "[ASIWIN-NVVARS] Preserving EL2 runtime-persisted NVRAM over ESP snapshot; will sync to ESP on Save\n"
      ));
    return EFI_SUCCESS;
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
  Atomically write Data to \EFI\ASIWIN\NvVars.bin on FsHandle:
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
  Enumerate all live UEFI NV variables during Boot Services into a canonical
  ASINV02\0 buffer, and synchronize mRuntimeStore + baseline mRuntimeMailbox.
**/
STATIC
EFI_STATUS
CaptureLiveNvVars (
  OUT UINT8   **OutBufPtr,
  OUT size_t  *OutLenPtr,
  OUT UINT32  *OutCrcPtr,
  OUT UINTN   *OutRecordCountPtr
  )
{
  EFI_STATUS           Status;
  CHAR16               *NameBuf;
  UINTN                NameCap;
  UINT8                *DataBuf;
  UINTN                DataCap;
  EFI_GUID             VendorGuid;

  asi_nvvars_record_t  *Records;
  UINT8                *Arena;
  UINTN                ArenaUsed;
  UINTN                RecordCount;
  UINTN                EstimatedStoreBytes;
  UINTN                Iter;

  UINT8                *OutBuf;
  size_t               OutLen;
  uint32_t             OutCrc;
  asi_nvvars_status_t  FmtStatus;

  *OutBufPtr         = NULL;
  *OutLenPtr         = 0;
  *OutCrcPtr         = 0;
  *OutRecordCountPtr = 0;

  NameBuf = NULL;
  DataBuf = NULL;
  Records = NULL;
  Arena   = NULL;
  OutBuf  = NULL;

  NameCap = ASI_NVVARS_INIT_NAME_BYTES;
  NameBuf = AllocateZeroPool (NameCap);
  DataCap = ASI_NVVARS_INIT_DATA_BYTES;
  DataBuf = AllocatePool (DataCap);
  Records = AllocatePool (ASI_NVVARS_MAX_RECORDS * sizeof (asi_nvvars_record_t));
  Arena   = AllocatePool (ASI_NVVARS_MAX_STORE_SIZE);
  OutBuf  = AllocatePool (ASI_NVVARS_MAX_STORE_SIZE);
  if ((NameBuf == NULL) || (DataBuf == NULL) || (Records == NULL) || (Arena == NULL) || (OutBuf == NULL)) {
    Status = EFI_OUT_OF_RESOURCES;
    goto Cleanup;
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
        goto Cleanup;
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
        continue;
      }

      FreePool (DataBuf);
      DataCap = DataSize;
      DataBuf = AllocatePool (DataCap);
      if (DataBuf == NULL) {
        Status = EFI_OUT_OF_RESOURCES;
        goto Cleanup;
      }

      Attrs  = 0;
      Status = gRT->GetVariable (NameBuf, &VendorGuid, &Attrs, &DataSize, DataBuf);
    }

    if (EFI_ERROR (Status)) {
      continue;
    }

    {
      asi_nvvars_guid_t  GuidBytes;
      UINTN              RecSerializedSize;
      UINTN              AlignedNameOff;
      UINTN              DataOff;
      UINTN              NextArenaUsed;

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

      RecSerializedSize = ASI_NVVARS_RECORD_HEADER_SIZE + ActualNameBytes + DataSize;
      if ((RecordCount >= ASI_NVVARS_MAX_RECORDS) ||
          (EstimatedStoreBytes + RecSerializedSize > ASI_NVVARS_MAX_STORE_SIZE))
      {
        DEBUG ((
          DEBUG_WARN,
          "[ASIWIN-NVVARS] 512 KiB store cap reached; skipping '%s' (%uB)\n",
          NameBuf,
          (UINT32)DataSize
          ));
        continue;
      }

      AlignedNameOff = (ArenaUsed + 1u) & ~(UINTN)1u;
      DataOff        = AlignedNameOff + ActualNameBytes;
      NextArenaUsed  = DataOff + DataSize;
      if (NextArenaUsed > ASI_NVVARS_MAX_STORE_SIZE) {
        continue;
      }

      CopyMem (Arena + AlignedNameOff, NameBuf, ActualNameBytes);
      CopyMem (Arena + DataOff, DataBuf, DataSize);
      ArenaUsed = NextArenaUsed;

      ZeroMem (&Records[RecordCount], sizeof (Records[RecordCount]));
      Records[RecordCount].vendor_guid = GuidBytes;
      Records[RecordCount].attributes  = Attrs;
      Records[RecordCount].name        = (const uint16_t *)(Arena + AlignedNameOff);
      Records[RecordCount].name_bytes  = (uint32_t)ActualNameBytes;
      Records[RecordCount].data        = Arena + DataOff;
      Records[RecordCount].data_size   = (uint32_t)DataSize;

      if (mRuntimeReady && (mRuntimeStore != NULL)) {
        asi_nvvars_auth_meta_t  SavedMeta;

        ZeroMem (&SavedMeta, sizeof (SavedMeta));
        if (asi_nvvars_rt_store_get_auth (
              mRuntimeStore,
              (const uint16_t *)NameBuf,
              (uint32_t)ActualNameBytes,
              &GuidBytes,
              NULL,
              NULL,
              NULL,
              &SavedMeta
              ) == ASI_NVVARS_OK)
        {
          Records[RecordCount].auth_meta = SavedMeta;
        }
      }

      if (((Attrs & ASI_EFI_VAR_AUTH_WRITE_MASK) != 0u) &&
          ((Records[RecordCount].auth_meta.flags & ASI_NVVARS_REC_FLAG_HAS_AUTH_META) == 0u))
      {
        Records[RecordCount].auth_meta.flags |= ASI_NVVARS_REC_FLAG_HAS_AUTH_META;
        if ((Attrs & ASI_EFI_VAR_TIME_BASED_AUTH_WRITE) != 0u) {
          Records[RecordCount].auth_meta.flags |= ASI_NVVARS_REC_FLAG_TIME_BASED_AUTH;
        }

        if ((Attrs & ASI_EFI_VAR_AUTHENTICATED_WRITE_ACCESS) != 0u) {
          Records[RecordCount].auth_meta.flags |= ASI_NVVARS_REC_FLAG_MONOTONIC_AUTH;
        }
      }

      RecordCount++;
      EstimatedStoreBytes += RecSerializedSize;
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
    goto Cleanup;
  }

  /* Always synchronize the runtime shadow store & baseline mailbox before OS handoff. */
  SyncRuntimeShadowFromBlob (OutBuf, OutLen, TRUE);

  *OutBufPtr         = OutBuf;
  *OutLenPtr         = OutLen;
  *OutCrcPtr         = OutCrc;
  *OutRecordCountPtr = RecordCount;
  OutBuf             = NULL;
  Status             = EFI_SUCCESS;

Cleanup:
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

  return Status;
}

/**
  Enumerate all live UEFI variables, sync runtime shadow store + mailbox, and
  write \EFI\ASIWIN\NvVars.bin atomically ONLY if changed since last load/save.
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
  UINT8                            *OutBuf;
  size_t                           OutLen;
  UINT32                           OutCrc;
  UINTN                            RecordCount;

  if (mAtRuntime) {
    /* Runtime path: flush any pending dirty runtime mailbox via EL2 HVC. */
    uint64_t  DirtySeq = 0u;

    if (mRuntimeReady && (mRuntimeMailbox != NULL) &&
        asi_nvvars_mbox_is_dirty (mRuntimeMailbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &DirtySeq))
    {
      FlushRuntimeMailboxToEl2 (DirtySeq);
      return EFI_SUCCESS;
    }

    return mRuntimeReady ? EFI_SUCCESS : EFI_UNSUPPORTED;
  }

  if (mInSave) {
    return EFI_ALREADY_STARTED;
  }

  mInSave = TRUE;
  OutBuf  = NULL;

  /* Capture live NV variables and populate runtime shadow store even if no ESP is mounted. */
  Status = CaptureLiveNvVars (&OutBuf, &OutLen, &OutCrc, &RecordCount);
  if (EFI_ERROR (Status)) {
    goto Done;
  }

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
      DEBUG ((DEBUG_INFO, "[ASIWIN-NVVARS] Save(%s): no writable ESP mounted yet; runtime shadow synced (%u vars)\n", Reason, (UINT32)RecordCount));
      Status = EFI_NOT_FOUND;
      goto Done;
    }

    mEspHandle   = TargetHandle;
    mEspPriority = TargetPrio;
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
  mVarsLoaded           = TRUE;
  mHaveEl2LoadedMailbox = FALSE;
  mEspPriority          = ASI_ESP_PRIO_NVVARS_FILE;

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
  EndOfDxe callback: captures and persists authenticated NVRAM state, seals it
  into the EL2 vault via HVC 0xC6000040 OP_COMMIT_SEAL, latches the local
  EndOfDxe lock, and signals EL2 HVC 0xC6000040 OP_LOCK_END_OF_DXE.
**/
STATIC
VOID
EFIAPI
OnEndOfDxe (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT64        SealSeq;
  UINT32        PayloadLen;
  UINTN         FlushBytes;
  BOOLEAN       Sealed;
  ARM_HVC_ARGS  Args;

  if (mAtRuntime || mEndOfDxeLocked) {
    return;
  }

  if (!mVarsLoaded) {
    ScanAndLoadEsp ();
  }

  /* Capture and persist any Secure Boot / authenticated variables enrolled before EndOfDxe. */
  SaveNvVarsToEsp (L"EndOfDxe");

  /* Latch local EndOfDxe authenticated-variable lock permanently for this boot. */
  mEndOfDxeLocked = TRUE;
  if (mRuntimeReady && (mRuntimeStore != NULL)) {
    asi_nvvars_rt_store_lock_end_of_dxe (mRuntimeStore);
  }

  SealSeq = (mRuntimeStore != NULL) ? mRuntimeStore->sequence : 0u;
  Sealed  = FALSE;

  if (mRuntimeReady && (mRuntimeMailbox != NULL) && (mRuntimeMailboxPhys != 0)) {
    (void)asi_nvvars_mbox_mark_sealed (
            mRuntimeMailbox,
            ASI_NVVARS_MBOX_TOTAL_SIZE,
            false,
            true
            );

    PayloadLen = ((UINT32)mRuntimeMailbox[0x1C]) |
                 ((UINT32)mRuntimeMailbox[0x1D] << 8) |
                 ((UINT32)mRuntimeMailbox[0x1E] << 16) |
                 ((UINT32)mRuntimeMailbox[0x1F] << 24);
    FlushBytes = ASI_NVVARS_MBOX_HEADER_SIZE;
    if (PayloadLen <= ASI_NVVARS_MAX_STORE_SIZE) {
      FlushBytes += PayloadLen;
    }

    MemoryFence ();
    WriteBackDataCacheRange (mRuntimeMailbox, FlushBytes);

    if (mEl2NvramHvcAvailable) {
      /* 1. Seal authenticated NVRAM snapshot to EL2 vault (OP_COMMIT_SEAL). */
      ZeroMem (&Args, sizeof (Args));
      Args.Arg0 = (UINTN)ASI_NVVARS_RUNTIME_HVC_ID;
      Args.Arg1 = (UINTN)ASI_NVVARS_HVC_OP_COMMIT_SEAL;
      Args.Arg2 = (UINTN)mRuntimeMailboxPhys;
      Args.Arg3 = (UINTN)SealSeq;
      ArmCallHvc (&Args);

      if (Args.Arg0 == 0) {
        Sealed = TRUE;
        (void)asi_nvvars_mbox_mark_sealed (
                mRuntimeMailbox,
                ASI_NVVARS_MBOX_TOTAL_SIZE,
                true,
                true
                );
        MemoryFence ();
        WriteBackDataCacheRange (mRuntimeMailbox, ASI_NVVARS_MBOX_HEADER_SIZE);
      } else if (!IsEl2HvcNotSupported (Args.Arg0)) {
        DEBUG ((
          DEBUG_WARN,
          "[ASIWIN-NVVARS] EL2 HVC 0x%lx OP_COMMIT_SEAL returned 0x%lx\n",
          (UINT64)ASI_NVVARS_RUNTIME_HVC_ID,
          (UINT64)Args.Arg0
          ));
      }

      /* 2. Signal irreversible EndOfDxe lock to EL2 (OP_LOCK_END_OF_DXE). */
      ZeroMem (&Args, sizeof (Args));
      Args.Arg0 = (UINTN)ASI_NVVARS_RUNTIME_HVC_ID;
      Args.Arg1 = (UINTN)ASI_NVVARS_HVC_OP_LOCK_END_OF_DXE;
      Args.Arg2 = (UINTN)mRuntimeMailboxPhys;
      Args.Arg3 = 0;
      ArmCallHvc (&Args);

      if ((Args.Arg0 != 0) && !IsEl2HvcNotSupported (Args.Arg0)) {
        DEBUG ((
          DEBUG_WARN,
          "[ASIWIN-NVVARS] EL2 HVC 0x%lx OP_LOCK_END_OF_DXE returned 0x%lx\n",
          (UINT64)ASI_NVVARS_RUNTIME_HVC_ID,
          (UINT64)Args.Arg0
          ));
      }
    }
  }

  DEBUG ((
    DEBUG_INFO,
    "[ASIWIN-NVVARS] EndOfDxe lock latched (EL2=%u, sealed=%u, seq=%lu)\n",
    mEl2NvramHvcAvailable ? 1u : 0u,
    Sealed ? 1u : 0u,
    SealSeq
    ));
}

/**
  ReadyToBoot callback: ensures load was attempted, then persists any changed
  non-volatile UEFI variables and updates the runtime shadow store + mailbox
  before launching bootmgfw.efi / UEFI Shell.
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
  ExitBootServices callback: transitions driver cleanly to runtime-only mode.
  All Boot Services / SimpleFileSystem access ceases permanently; subsequent
  gRT->SetVariable() calls persist through mRuntimeStore + mRuntimeMailbox + EL2 HVC.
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
  SetVirtualAddressMap callback: converts every runtime pointer used after OS
  virtual addressing takes effect. mRuntimeMailboxPhys intentionally stays a
  Guest Physical Address (IPA) for EL2 HVC calls.
**/
STATIC
VOID
EFIAPI
OnVirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mOrigSetVariable != NULL) {
    EfiConvertPointer (0x0, (VOID **)&mOrigSetVariable);
  }

  if (mOrigResetSystem != NULL) {
    EfiConvertPointer (0x0, (VOID **)&mOrigResetSystem);
  }

  if (mRuntimeMailbox != NULL) {
    EfiConvertPointer (0x0, (VOID **)&mRuntimeMailbox);
  }

  if (mRuntimeStore != NULL) {
    EfiConvertPointer (0x0, (VOID **)&mRuntimeStore);
  }

  if (mRuntimeWorkBuf != NULL) {
    EfiConvertPointer (0x0, (VOID **)&mRuntimeWorkBuf);
  }
}

/**
  Check whether EL1 is executing under an EL2 hypervisor supporting WEL2 HVCs.
**/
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
  Allocate physically contiguous EfiRuntimeServicesData buffers for the runtime
  NVRAM shadow store + EL2 shared mailbox, probe/register with EL2 HVC 0xC6000040,
  and replay any runtime-persisted mailbox retained by EL2 from the previous boot.
**/
STATIC
VOID
InitRuntimeNvramBridge (
  VOID
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  StorePhys;
  EFI_PHYSICAL_ADDRESS  WorkPhys;
  UINTN                 MboxPages;
  UINTN                 StorePages;
  UINTN                 WorkPages;
  ARM_HVC_ARGS          Args;

  MboxPages  = EFI_SIZE_TO_PAGES (ASI_NVVARS_MBOX_TOTAL_SIZE);
  StorePages = EFI_SIZE_TO_PAGES (sizeof (asi_nvvars_rt_store_t));
  WorkPages  = EFI_SIZE_TO_PAGES (ASI_NVVARS_MAX_STORE_SIZE);

  mRuntimeMailboxPhys = 0;
  Status              = gBS->AllocatePages (
                               AllocateAnyPages,
                               EfiRuntimeServicesData,
                               MboxPages,
                               &mRuntimeMailboxPhys
                               );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] AllocatePages(RuntimeMailbox, %u pages) failed: %r\n", (UINT32)MboxPages, Status));
    return;
  }

  StorePhys = 0;
  Status    = gBS->AllocatePages (
                     AllocateAnyPages,
                     EfiRuntimeServicesData,
                     StorePages,
                     &StorePhys
                     );
  if (EFI_ERROR (Status)) {
    gBS->FreePages (mRuntimeMailboxPhys, MboxPages);
    mRuntimeMailboxPhys = 0;
    DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] AllocatePages(RuntimeStore, %u pages) failed: %r\n", (UINT32)StorePages, Status));
    return;
  }

  WorkPhys = 0;
  Status   = gBS->AllocatePages (
                    AllocateAnyPages,
                    EfiRuntimeServicesData,
                    WorkPages,
                    &WorkPhys
                    );
  if (EFI_ERROR (Status)) {
    gBS->FreePages (StorePhys, StorePages);
    gBS->FreePages (mRuntimeMailboxPhys, MboxPages);
    mRuntimeMailboxPhys = 0;
    DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] AllocatePages(RuntimeWorkBuf, %u pages) failed: %r\n", (UINT32)WorkPages, Status));
    return;
  }

  mRuntimeMailbox = (UINT8 *)(UINTN)mRuntimeMailboxPhys;
  mRuntimeStore   = (asi_nvvars_rt_store_t *)(UINTN)StorePhys;
  mRuntimeWorkBuf = (UINT8 *)(UINTN)WorkPhys;

  ZeroMem (mRuntimeMailbox, MboxPages * EFI_PAGE_SIZE);
  ZeroMem (mRuntimeWorkBuf, WorkPages * EFI_PAGE_SIZE);
  asi_nvvars_rt_store_init (mRuntimeStore);
  (void)asi_nvvars_mbox_init (mRuntimeMailbox, ASI_NVVARS_MBOX_TOTAL_SIZE);
  mRuntimeReady = TRUE;

  /* Probe EL2 NVRAM runtime persistence HVC (0xC6000040) safely. */
  if (!CanProbeWel2Hvc ()) {
    DEBUG ((
      DEBUG_INFO,
      "[ASIWIN-NVVARS] Runtime shadow mailbox ready @ PA 0x%lx (EL2 WEL2 absent; RAM-backed fallback)\n",
      (UINT64)mRuntimeMailboxPhys
      ));
    return;
  }

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = (UINTN)ASI_NVVARS_RUNTIME_HVC_ID;
  Args.Arg1 = (UINTN)ASI_NVVARS_HVC_OP_QUERY;
  ArmCallHvc (&Args);
  if (Args.Arg0 != 0) {
    DEBUG ((
      DEBUG_INFO,
      "[ASIWIN-NVVARS] EL2 HVC 0x%lx OP_QUERY returned 0x%lx; using safe RAM-backed fallback\n",
      (UINT64)ASI_NVVARS_RUNTIME_HVC_ID,
      (UINT64)Args.Arg0
      ));
    return;
  }

  /* Check if EL2 retained a newer runtime-flushed mailbox from the previous boot. */
  MemoryFence ();
  WriteBackDataCacheRange (mRuntimeMailbox, ASI_NVVARS_MBOX_TOTAL_SIZE);

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = (UINTN)ASI_NVVARS_RUNTIME_HVC_ID;
  Args.Arg1 = (UINTN)ASI_NVVARS_HVC_OP_LOAD;
  Args.Arg2 = (UINTN)mRuntimeMailboxPhys;
  Args.Arg3 = (UINTN)ASI_NVVARS_MBOX_TOTAL_SIZE;
  ArmCallHvc (&Args);

  if (Args.Arg0 == 0) {
    asi_nvvars_mbox_info_t  MboxInfo;

    InvalidateDataCacheRange (mRuntimeMailbox, ASI_NVVARS_MBOX_TOTAL_SIZE);
    ZeroMem (&MboxInfo, sizeof (MboxInfo));
    if ((asi_nvvars_mbox_validate (mRuntimeMailbox, ASI_NVVARS_MBOX_TOTAL_SIZE, &MboxInfo) == ASI_NVVARS_OK) &&
        (MboxInfo.sequence > 0u) &&
        ((MboxInfo.flags & ASI_NVVARS_MBOX_FLAG_RUNTIME_WRITE) != 0u))
    {
      ASI_NVVARS_REPLAY_CTX  ReplayCtx;
      UINT32                 Replayed;

      ZeroMem (&ReplayCtx, sizeof (ReplayCtx));
      Replayed = 0u;
      if (asi_nvvars_deserialize (
            mRuntimeMailbox + ASI_NVVARS_MBOX_HEADER_SIZE,
            MboxInfo.payload_len,
            ReplayVariableCallback,
            &ReplayCtx,
            &Replayed
            ) == ASI_NVVARS_OK)
      {
        if (asi_nvvars_rt_store_load_blob (
              mRuntimeStore,
              mRuntimeMailbox + ASI_NVVARS_MBOX_HEADER_SIZE,
              MboxInfo.payload_len
              ) == ASI_NVVARS_OK)
        {
          mRuntimeStore->sequence     = MboxInfo.sequence;
          mRuntimeStore->commit_count = MboxInfo.commit_count;
          mRuntimeStoreSynced         = TRUE;
        }

        mHaveEl2LoadedMailbox = TRUE;
        DEBUG ((
          DEBUG_INFO,
          "[ASIWIN-NVVARS] Restored %u runtime-persisted NV vars from EL2 mailbox (seq=%lu, %u set, %uB)\n",
          Replayed,
          (UINT64)MboxInfo.sequence,
          ReplayCtx.SetCount,
          MboxInfo.payload_len
          ));
      }
    } else {
      /* No retained runtime mailbox: re-init clean empty mailbox header. */
      (void)asi_nvvars_mbox_init (mRuntimeMailbox, ASI_NVVARS_MBOX_TOTAL_SIZE);
    }
  }

  /* Register physically contiguous mailbox GPA with EL2 for post-EBS flushes. */
  MemoryFence ();
  WriteBackDataCacheRange (mRuntimeMailbox, ASI_NVVARS_MBOX_HEADER_SIZE);

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = (UINTN)ASI_NVVARS_RUNTIME_HVC_ID;
  Args.Arg1 = (UINTN)ASI_NVVARS_HVC_OP_REGISTER;
  Args.Arg2 = (UINTN)mRuntimeMailboxPhys;
  Args.Arg3 = (UINTN)ASI_NVVARS_MBOX_TOTAL_SIZE;
  ArmCallHvc (&Args);

  if (Args.Arg0 == 0) {
    mEl2NvramHvcAvailable = TRUE;
    DEBUG ((
      DEBUG_INFO,
      "[ASIWIN-NVVARS] Registered runtime NVRAM mailbox @ PA 0x%lx (%uB) with EL2 HVC 0x%lx\n",
      (UINT64)mRuntimeMailboxPhys,
      (UINT32)ASI_NVVARS_MBOX_TOTAL_SIZE,
      (UINT64)ASI_NVVARS_RUNTIME_HVC_ID
      ));
  } else {
    DEBUG ((
      DEBUG_WARN,
      "[ASIWIN-NVVARS] EL2 HVC OP_REGISTER failed (0x%lx); using RAM-backed fallback\n",
      (UINT64)Args.Arg0
      ));
  }
}

/**
  Hook gRT->SetVariable and gRT->ResetSystem and recompute gRT->Hdr.CRC32.
**/
STATIC
VOID
InstallRuntimeServiceHooks (
  VOID
  )
{
  EFI_TPL  OldTpl;

  if (!mRuntimeReady || (gRT == NULL)) {
    return;
  }

  OldTpl = gBS->RaiseTPL (TPL_HIGH_LEVEL);

  if (mOrigSetVariable == NULL) {
    mOrigSetVariable = gRT->SetVariable;
    gRT->SetVariable = AsiWinRuntimeSetVariable;
  }

  if (mOrigResetSystem == NULL) {
    mOrigResetSystem = gRT->ResetSystem;
    gRT->ResetSystem = AsiWinRuntimeResetSystem;
  }

  gRT->Hdr.CRC32 = 0;
  gBS->CalculateCrc32 (gRT, gRT->Hdr.HeaderSize, &gRT->Hdr.CRC32);

  gBS->RestoreTPL (OldTpl);
}

/**
  DXE_RUNTIME_DRIVER entry point.
**/
EFI_STATUS
EFIAPI
AsiWinNvVarsEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  /* 1. Initialize physically contiguous runtime NVRAM shadow store + EL2 mailbox. */
  InitRuntimeNvramBridge ();

  /* 2. Hook gRT->SetVariable & gRT->ResetSystem for post-ExitBootServices persistence. */
  InstallRuntimeServiceHooks ();

  /* 3. Install ASIWIN_NVVARS_PROTOCOL for explicit BDS Load/Save hooks. */
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gAsiWinNvVarsProtocolGuid,
                  &mNvVarsProtocol,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] InstallProtocol failed: %r\n", Status));
  }

  /* 4. Watch for FAT32 ESP mounts (AppleAnsDxe / NvmExpressDxe / RamDiskDxe -> FatDxe). */
  mFsNotifyEvent = EfiCreateProtocolNotifyEvent (
                     &gEfiSimpleFileSystemProtocolGuid,
                     TPL_CALLBACK,
                     OnSimpleFileSystemProtocol,
                     NULL,
                     &mFsRegistration
                     );

  /* 5. Seal authenticated NVRAM & latch EndOfDxe lock via EL2 HVC 0xC6000040. */
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  OnEndOfDxe,
                  NULL,
                  &gEfiEndOfDxeEventGroupGuid,
                  &mEndOfDxeEvent
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] CreateEventEx(EndOfDxe) failed: %r\n", Status));
  }

  /* 6. Persist modified variables & sync runtime baseline before OS / Shell launch. */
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

  /* 6. Persist modified variables on ResetSystem() during boot services. */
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

  /* 7. Transition cleanly to runtime-only HVC/mailbox mode on ExitBootServices(). */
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

  /* 8. Convert all runtime pointers cleanly on SetVirtualAddressMap(). */
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  OnVirtualAddressChange,
                  NULL,
                  &gEfiEventVirtualAddressChangeGuid,
                  &mVirtualAddrChangeEvt
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-NVVARS] CreateEventEx(VirtualAddressChange) failed: %r\n", Status));
  }

  DEBUG ((
    DEBUG_INFO,
    "[ASIWIN-NVVARS] Initialized ESP + runtime HVC UEFI NVRAM driver (\\EFI\\ASIWIN\\NvVars.bin, EL2=%u)\n",
    mEl2NvramHvcAvailable ? 1u : 0u
    ));
  return EFI_SUCCESS;
}

/** @file
  PlatformBootManagerLib for AsiWinPkg (QEMU virt EL2, M4 Max T6041, M2 T8112).

  Attaches serial + GOP consoles, connects all drivers (PCI/NVMe, AppleAnsDxe,
  RamDiskDxe, PartitionDxe, FatDxe), automatically discovers and launches
  Windows 11 ARM64 Boot Manager (\EFI\Microsoft\Boot\bootmgfw.efi,
  \EFI\BOOT\BOOTAA64.EFI, or \bootmgfw.efi), and falls back to the UEFI Shell.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Guid/GlobalVariable.h>
#include <Guid/SerialPortLibVendor.h>
#include <Guid/TtyTerm.h>
#include <Protocol/AsiWinNvVars.h>
#include <Protocol/DevicePath.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PlatformBootManagerLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

#include <AsiWinSocConfig.h>

STATIC CONST CHAR16  *mWindowsBootPaths[] = {
  L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi",
  L"\\EFI\\BOOT\\BOOTAA64.EFI",
  L"\\bootmgfw.efi"
};

#define DP_NODE_LEN(Type)  { (UINT8)sizeof (Type), (UINT8)(sizeof (Type) >> 8) }

#pragma pack (1)
typedef struct {
  VENDOR_DEVICE_PATH          SerialDxe;
  UART_DEVICE_PATH            Uart;
  VENDOR_DEFINED_DEVICE_PATH  TermType;
  EFI_DEVICE_PATH_PROTOCOL    End;
} PLATFORM_SERIAL_CONSOLE;
#pragma pack ()

STATIC PLATFORM_SERIAL_CONSOLE  mSerialConsole = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, DP_NODE_LEN (VENDOR_DEVICE_PATH) },
    EDKII_SERIAL_PORT_LIB_VENDOR_GUID
  },
  {
    { MESSAGING_DEVICE_PATH, MSG_UART_DP, DP_NODE_LEN (UART_DEVICE_PATH) },
    0,
    FixedPcdGet64 (PcdUartDefaultBaudRate),
    FixedPcdGet8 (PcdUartDefaultDataBits),
    FixedPcdGet8 (PcdUartDefaultParity),
    FixedPcdGet8 (PcdUartDefaultStopBits)
  },
  {
    { MESSAGING_DEVICE_PATH, MSG_VENDOR_DP, DP_NODE_LEN (VENDOR_DEFINED_DEVICE_PATH) }
  },
  {
    END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE,
    DP_NODE_LEN (EFI_DEVICE_PATH_PROTOCOL)
  }
};

STATIC
CONST CHAR16 *
AsiSocName (
  IN UINT32  Soc
  )
{
  switch (Soc) {
    case ASI_SOC_T6041:
      return L"Apple M4 Max (T6041)";
    case ASI_SOC_T8112:
      return L"Apple M2 (T8112)";
    case ASI_SOC_T8132:
      return L"Apple M4 (T8132)";
    default:
      return L"QEMU virt EL2";
  }
}

STATIC
VOID
AddGraphicsOutputs (
  VOID
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                *Handles;
  UINTN                     NoHandles;
  UINTN                     Idx;
  EFI_DEVICE_PATH_PROTOCOL  *DevicePath;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &NoHandles, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (Idx = 0; Idx < NoHandles; Idx++) {
    DevicePath = DevicePathFromHandle (Handles[Idx]);
    if (DevicePath == NULL) {
      continue;
    }

    EfiBootManagerUpdateConsoleVariable (ConOut, DevicePath, NULL);
    EfiBootManagerUpdateConsoleVariable (ErrOut, DevicePath, NULL);
  }

  FreePool (Handles);
}

STATIC
VOID
RemoveGraphicsOutputs (
  VOID
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                *Handles;
  UINTN                     NoHandles;
  UINTN                     Idx;
  EFI_DEVICE_PATH_PROTOCOL  *DevicePath;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &NoHandles, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (Idx = 0; Idx < NoHandles; Idx++) {
    DevicePath = DevicePathFromHandle (Handles[Idx]);
    if (DevicePath == NULL) {
      continue;
    }

    EfiBootManagerUpdateConsoleVariable (ConOut, NULL, DevicePath);
    EfiBootManagerUpdateConsoleVariable (ErrOut, NULL, DevicePath);
  }

  FreePool (Handles);
}

STATIC
EFI_DEVICE_PATH_PROTOCOL *
FvFileDevicePath (
  IN CONST EFI_GUID  *FileGuid
  )
{
  EFI_STATUS                         Status;
  EFI_LOADED_IMAGE_PROTOCOL          *LoadedImage;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH  FileNode;
  EFI_DEVICE_PATH_PROTOCOL           *DevicePath;

  Status = gBS->HandleProtocol (gImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
  ASSERT_EFI_ERROR (Status);

  EfiInitializeFwVolDevicepathNode (&FileNode, FileGuid);
  DevicePath = DevicePathFromHandle (LoadedImage->DeviceHandle);
  ASSERT (DevicePath != NULL);
  return AppendDevicePathNode (DevicePath, (EFI_DEVICE_PATH_PROTOCOL *)&FileNode);
}

STATIC
VOID
BootFvFile (
  IN CONST EFI_GUID  *FileGuid,
  IN CHAR16          *Description
  )
{
  EFI_STATUS                    Status;
  EFI_BOOT_MANAGER_LOAD_OPTION  NewOption;
  EFI_DEVICE_PATH_PROTOCOL      *DevicePath;

  DevicePath = FvFileDevicePath (FileGuid);
  if (DevicePath == NULL) {
    return;
  }

  Status = EfiBootManagerInitializeLoadOption (
             &NewOption,
             LoadOptionNumberUnassigned,
             LoadOptionTypeBoot,
             LOAD_OPTION_ACTIVE,
             Description,
             DevicePath,
             NULL,
             0
             );
  FreePool (DevicePath);
  if (EFI_ERROR (Status)) {
    return;
  }

  EfiBootManagerBoot (&NewOption);
  EfiBootManagerFreeLoadOption (&NewOption);
}

STATIC
BOOLEAN
IsFirmwareVolumePath (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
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
VolumeHasFile (
  IN EFI_HANDLE    Handle,
  IN CONST CHAR16  *FileName
  )
{
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;

  Status = gBS->HandleProtocol (Handle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  Status = Root->Open (Root, &File, (CHAR16 *)FileName, EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (Status)) {
    File->Close (File);
  }

  Root->Close (Root);
  return !EFI_ERROR (Status);
}

STATIC
VOID
SyncNvVars (
  IN BOOLEAN       LoadOnly,
  IN CONST CHAR16  *Reason OPTIONAL
  )
{
  EFI_STATUS              Status;
  ASIWIN_NVVARS_PROTOCOL  *NvVars;

  Status = gBS->LocateProtocol (&gAsiWinNvVarsProtocolGuid, NULL, (VOID **)&NvVars);
  if (EFI_ERROR (Status) || (NvVars == NULL)) {
    return;
  }

  if (LoadOnly) {
    NvVars->Load (NvVars);
  } else {
    NvVars->Save (NvVars, Reason);
  }
}

STATIC
CHAR16
AsciiToLower16 (
  IN CHAR16  Ch
  )
{
  if ((Ch >= L'A') && (Ch <= L'Z')) {
    return (CHAR16)(Ch + (L'a' - L'A'));
  }

  return Ch;
}

STATIC
BOOLEAN
StrContainsCaseInsensitive (
  IN CONST CHAR16  *Haystack,
  IN CONST CHAR16  *Needle
  )
{
  UINTN  HIdx;
  UINTN  NIdx;

  if ((Haystack == NULL) || (Needle == NULL) || (*Needle == L'\0')) {
    return FALSE;
  }

  for (HIdx = 0; Haystack[HIdx] != L'\0'; HIdx++) {
    for (NIdx = 0; Needle[NIdx] != L'\0'; NIdx++) {
      if (Haystack[HIdx + NIdx] == L'\0') {
        return FALSE;
      }

      if (AsciiToLower16 (Haystack[HIdx + NIdx]) != AsciiToLower16 (Needle[NIdx])) {
        break;
      }
    }

    if (Needle[NIdx] == L'\0') {
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
DevicePathTargetsWindowsBootMgr (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
  while ((Path != NULL) && !IsDevicePathEnd (Path)) {
    if ((DevicePathType (Path) == MEDIA_DEVICE_PATH) &&
        (DevicePathSubType (Path) == MEDIA_FILEPATH_DP))
    {
      CONST CHAR16  *FilePathName;

      FilePathName = ((CONST FILEPATH_DEVICE_PATH *)Path)->PathName;
      if (StrContainsCaseInsensitive (FilePathName, L"bootmgfw.efi") ||
          StrContainsCaseInsensitive (FilePathName, L"bootaa64.efi"))
      {
        return TRUE;
      }
    }

    Path = NextDevicePathNode (Path);
  }

  return FALSE;
}

STATIC
BOOLEAN
HasExistingWindowsBootOption (
  IN CONST EFI_BOOT_MANAGER_LOAD_OPTION  *Candidate
  )
{
  EFI_BOOT_MANAGER_LOAD_OPTION  *BootOptions;
  UINTN                         BootOptionCount;
  UINTN                         Index;
  BOOLEAN                       Found;

  BootOptions = EfiBootManagerGetLoadOptions (&BootOptionCount, LoadOptionTypeBoot);
  if ((BootOptions == NULL) || (BootOptionCount == 0)) {
    return FALSE;
  }

  Found = FALSE;
  if (EfiBootManagerFindLoadOption (Candidate, BootOptions, BootOptionCount) != -1) {
    Found = TRUE;
  } else {
    for (Index = 0; Index < BootOptionCount; Index++) {
      if (((BootOptions[Index].Attributes & LOAD_OPTION_ACTIVE) == 0) ||
          IsFirmwareVolumePath (BootOptions[Index].FilePath))
      {
        continue;
      }

      if (DevicePathTargetsWindowsBootMgr (BootOptions[Index].FilePath)) {
        Found = TRUE;
        break;
      }
    }
  }

  EfiBootManagerFreeLoadOptions (BootOptions, BootOptionCount);
  return Found;
}

STATIC
VOID
TryBootRestoredBootNext (
  VOID
  )
{
  EFI_STATUS                    Status;
  UINT16                        BootNextVal;
  UINTN                         DataSize;
  CHAR16                        OptionName[sizeof ("Boot####")];
  EFI_BOOT_MANAGER_LOAD_OPTION  BootNextOption;

  DataSize = sizeof (BootNextVal);
  Status   = gRT->GetVariable (
                    EFI_BOOT_NEXT_VARIABLE_NAME,
                    &gEfiGlobalVariableGuid,
                    NULL,
                    &DataSize,
                    &BootNextVal
                    );
  if (EFI_ERROR (Status) || (DataSize != sizeof (BootNextVal))) {
    return;
  }

  /* Consume BootNext once before launching to prevent reboot loops (UEFI 3.1.2). */
  gRT->SetVariable (EFI_BOOT_NEXT_VARIABLE_NAME, &gEfiGlobalVariableGuid, 0, 0, NULL);
  SyncNvVars (FALSE, L"BootNextConsumed");

  UnicodeSPrint (OptionName, sizeof (OptionName), L"Boot%04x", BootNextVal);
  Status = EfiBootManagerVariableToLoadOption (OptionName, &BootNextOption);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "[ASIWIN-BDS] Restored BootNext=%s not found (%r)\n", OptionName, Status));
    return;
  }

  DEBUG ((DEBUG_INFO, "[ASIWIN-BDS] Launching restored BootNext -> %s (%s)\n", OptionName, BootNextOption.Description));
  EfiBootManagerBoot (&BootNextOption);
  EfiBootManagerFreeLoadOption (&BootNextOption);
}

STATIC
VOID
RegisterOrBootWindows (
  IN BOOLEAN  BootNow
  )
{
  EFI_STATUS                    Status;
  EFI_HANDLE                    *Handles;
  UINTN                         NoHandles;
  UINTN                         Idx;
  UINTN                         PathIdx;
  EFI_DEVICE_PATH_PROTOCOL      *FilePath;
  EFI_BOOT_MANAGER_LOAD_OPTION  NewOption;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &NoHandles, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (PathIdx = 0; PathIdx < ARRAY_SIZE (mWindowsBootPaths); PathIdx++) {
    for (Idx = 0; Idx < NoHandles; Idx++) {
      if (!VolumeHasFile (Handles[Idx], mWindowsBootPaths[PathIdx])) {
        continue;
      }

      FilePath = FileDevicePath (Handles[Idx], mWindowsBootPaths[PathIdx]);
      if ((FilePath == NULL) || IsFirmwareVolumePath (FilePath)) {
        if (FilePath != NULL) {
          FreePool (FilePath);
        }

        continue;
      }

      Status = EfiBootManagerInitializeLoadOption (
                 &NewOption,
                 LoadOptionNumberUnassigned,
                 LoadOptionTypeBoot,
                 LOAD_OPTION_ACTIVE,
                 L"Windows 11 ARM64 Boot Manager",
                 FilePath,
                 NULL,
                 0
                 );
      FreePool (FilePath);
      if (EFI_ERROR (Status)) {
        continue;
      }

      if (BootNow) {
        if (!FixedPcdGetBool (PcdAsiWinQuietBoot)) {
          Print (L"[ASIWIN-BDS] Launching %s\n", mWindowsBootPaths[PathIdx]);
        }

        DEBUG ((DEBUG_INFO, "[ASIWIN-BDS] Launching %s\n", mWindowsBootPaths[PathIdx]));
        EfiBootManagerBoot (&NewOption);
        EfiBootManagerFreeLoadOption (&NewOption);
      } else {
        if (HasExistingWindowsBootOption (&NewOption)) {
          DEBUG ((DEBUG_INFO, "[ASIWIN-BDS] Persisted Windows Boot Manager entry already in BootOrder\n"));
        } else {
          if (!FixedPcdGetBool (PcdAsiWinQuietBoot)) {
            Print (L"[ASIWIN-BDS] Found %s -> registering Windows 11 ARM64 Boot Manager\n", mWindowsBootPaths[PathIdx]);
          }

          DEBUG ((DEBUG_INFO, "[ASIWIN-BDS] Found %s -> registering Boot0000\n", mWindowsBootPaths[PathIdx]));
          EfiBootManagerAddLoadOptionVariable (&NewOption, 0);
        }

        EfiBootManagerFreeLoadOption (&NewOption);
        FreePool (Handles);
        return;
      }
    }
  }

  FreePool (Handles);
}

VOID
EFIAPI
PlatformBootManagerBeforeConsole (
  VOID
  )
{
  EfiEventGroupSignal (&gEfiEndOfDxeEventGroupGuid);
  EfiBootManagerDispatchDeferredImages ();

  if (FixedPcdGetBool (PcdAsiWinQuietBoot)) {
    //
    // Minimalist silent boot: keep AsiWinSimpleFbDxe GOP installed for Windows
    // bootmgfw/winload, but never attach GraphicsConsoleDxe to ConOut/ErrOut.
    //
    RemoveGraphicsOutputs ();
    return;
  }

  AddGraphicsOutputs ();

  CopyGuid (&mSerialConsole.TermType.Guid, &gEfiTtyTermGuid);
  EfiBootManagerUpdateConsoleVariable (ConIn, (EFI_DEVICE_PATH_PROTOCOL *)&mSerialConsole, NULL);
  EfiBootManagerUpdateConsoleVariable (ConOut, (EFI_DEVICE_PATH_PROTOCOL *)&mSerialConsole, NULL);
  EfiBootManagerUpdateConsoleVariable (ErrOut, (EFI_DEVICE_PATH_PROTOCOL *)&mSerialConsole, NULL);
}

VOID
EFIAPI
PlatformBootManagerAfterConsole (
  VOID
  )
{
  if (!FixedPcdGetBool (PcdAsiWinQuietBoot)) {
    Print (L"[ASIWIN-UEFI] AsiWinPkg firmware ready (%s)\n", AsiSocName (FixedPcdGet32 (PcdAsiWinSocTarget)));
  }

  DEBUG ((DEBUG_INFO, "[ASIWIN-UEFI] Console online; connecting storage & graphics controllers\n"));

  EfiBootManagerConnectAll ();
  SyncNvVars (TRUE, L"AfterConnectAll");
  if (FixedPcdGetBool (PcdAsiWinQuietBoot)) {
    RemoveGraphicsOutputs ();
  } else {
    AddGraphicsOutputs ();
  }

  EfiBootManagerRefreshAllBootOption ();
  RegisterOrBootWindows (FALSE);
  TryBootRestoredBootNext ();
}

VOID
EFIAPI
PlatformBootManagerWaitCallback (
  UINT16  TimeoutRemain
  )
{
}

VOID
EFIAPI
PlatformBootManagerUnableToBoot (
  VOID
  )
{
  EFI_BOOT_MANAGER_LOAD_OPTION  *BootOptions;
  UINTN                         BootOptionCount;
  UINTN                         Index;

  EfiBootManagerConnectAll ();
  SyncNvVars (TRUE, L"UnableToBoot");
  EfiBootManagerRefreshAllBootOption ();
  SyncNvVars (FALSE, L"BeforeFallbackBoot");

  RegisterOrBootWindows (TRUE);

  BootOptions = EfiBootManagerGetLoadOptions (&BootOptionCount, LoadOptionTypeBoot);
  for (Index = 0; Index < BootOptionCount; Index++) {
    if (((BootOptions[Index].Attributes & LOAD_OPTION_ACTIVE) == 0) ||
        IsFirmwareVolumePath (BootOptions[Index].FilePath))
    {
      continue;
    }

    EfiBootManagerBoot (&BootOptions[Index]);
  }

  EfiBootManagerFreeLoadOptions (BootOptions, BootOptionCount);

  if (FixedPcdGetBool (PcdAsiWinQuietBoot)) {
    //
    // Emergency recovery fallback ONLY: attach GOP & serial consoles right before
    // entering UEFI Shell so diagnostics/manual recovery remain visible.
    //
    AddGraphicsOutputs ();
    CopyGuid (&mSerialConsole.TermType.Guid, &gEfiTtyTermGuid);
    EfiBootManagerUpdateConsoleVariable (ConIn, (EFI_DEVICE_PATH_PROTOCOL *)&mSerialConsole, NULL);
    EfiBootManagerUpdateConsoleVariable (ConOut, (EFI_DEVICE_PATH_PROTOCOL *)&mSerialConsole, NULL);
    EfiBootManagerUpdateConsoleVariable (ErrOut, (EFI_DEVICE_PATH_PROTOCOL *)&mSerialConsole, NULL);
    EfiBootManagerConnectAllDefaultConsoles ();
  }

  BootFvFile (&gUefiShellFileGuid, L"UEFI Shell");
}

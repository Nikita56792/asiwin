/** @file
  ASIWIN_NVVARS_PROTOCOL: Interface exposed by AsiWinNvVarsDxe so platform BDS
  code can trigger on-demand load/save synchronization of ESP file-backed UEFI
  NVRAM (\EFI\ASIWIN\NvVars.bin) before launching an OS or consuming BootNext.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

#include <Uefi.h>

#define ASIWIN_NVVARS_PROTOCOL_GUID \
  { 0x7d3b9a41, 0x2e6c, 0x4f85, { 0x9b, 0x14, 0x62, 0xc8, 0x3a, 0x51, 0xe9, 0x07 } }

typedef struct _ASIWIN_NVVARS_PROTOCOL ASIWIN_NVVARS_PROTOCOL;

/**
  Scan mounted ESP filesystems and load \EFI\ASIWIN\NvVars.bin into UEFI NVRAM
  if it has not already been loaded during this boot.

  @param[in]  This         Protocol instance.
  @retval     EFI_SUCCESS  Variables were loaded (or were already loaded).
  @retval     EFI_NOT_FOUND No valid NvVars.bin found on any mounted ESP.
  @retval     EFI_UNSUPPORTED Called after ExitBootServices.
**/
typedef
EFI_STATUS
(EFIAPI *ASIWIN_NVVARS_LOAD)(
  IN ASIWIN_NVVARS_PROTOCOL  *This
  );

/**
  Serialize current non-volatile UEFI variables and atomically persist them to
  \EFI\ASIWIN\NvVars.bin if the canonical payload differs from the last
  loaded/saved snapshot.

  @param[in]  This         Protocol instance.
  @param[in]  Reason       Optional short diagnostic tag (for DEBUG logging).
  @retval     EFI_SUCCESS  Variables are synchronized (saved or unchanged).
  @retval     EFI_NOT_FOUND No writable ESP found.
  @retval     EFI_UNSUPPORTED Called after ExitBootServices.
**/
typedef
EFI_STATUS
(EFIAPI *ASIWIN_NVVARS_SAVE)(
  IN ASIWIN_NVVARS_PROTOCOL  *This,
  IN CONST CHAR16            *Reason OPTIONAL
  );

struct _ASIWIN_NVVARS_PROTOCOL {
  ASIWIN_NVVARS_LOAD    Load;
  ASIWIN_NVVARS_SAVE    Save;
};

extern EFI_GUID  gAsiWinNvVarsProtocolGuid;

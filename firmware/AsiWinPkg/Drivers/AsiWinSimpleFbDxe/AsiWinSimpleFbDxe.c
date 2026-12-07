/** @file
  AsiWinSimpleFbDxe: UEFI Graphics Output Protocol (GOP) driver backed by an
  FDT "simple-framebuffer" node (Apple Silicon display handoff or hypervisor FB).

  Supports "x8r8g8b8" (32-bit BGRX) and "x2r10g10b10" (Apple Silicon 10-bit
  panel, optionally reported as BGR8 when PcdAsiWinFbReportBgr8 is TRUE).
  Returns EFI_SUCCESS cleanly when no simple-framebuffer node is present.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/Acpi.h>
#include <Protocol/DevicePath.h>
#include <Protocol/FdtClient.h>
#include <Protocol/GraphicsOutput.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/FrameBufferBltLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>

#define FB_BYTES_PER_PIXEL  4U

STATIC EFI_HANDLE                            mGopHandle;
STATIC FRAME_BUFFER_CONFIGURE                *mBltConfigure;
STATIC UINTN                                 mBltConfigureSize;
STATIC EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  mModeInfo;

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE  mMode = {
  1,
  0,
  &mModeInfo,
  sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION),
};

STATIC
EFI_STATUS
EFIAPI
GopQueryMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL          *This,
  IN  UINT32                                ModeNumber,
  OUT UINTN                                 *SizeOfInfo,
  OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  **Info
  )
{
  if ((Info == NULL) || (SizeOfInfo == NULL) || (ModeNumber != 0)) {
    return EFI_INVALID_PARAMETER;
  }

  *Info = AllocateCopyPool (sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION), &mModeInfo);
  if (*Info == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  *SizeOfInfo = sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
GopBlt (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL       *This,
  IN  EFI_GRAPHICS_OUTPUT_BLT_PIXEL      *BltBuffer  OPTIONAL,
  IN  EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation,
  IN  UINTN                              SourceX,
  IN  UINTN                              SourceY,
  IN  UINTN                              DestinationX,
  IN  UINTN                              DestinationY,
  IN  UINTN                              Width,
  IN  UINTN                              Height,
  IN  UINTN                              Delta
  )
{
  return FrameBufferBlt (
           mBltConfigure,
           BltBuffer,
           BltOperation,
           SourceX,
           SourceY,
           DestinationX,
           DestinationY,
           Width,
           Height,
           Delta
           );
}

STATIC
EFI_STATUS
EFIAPI
GopSetMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL  *This,
  IN  UINT32                        ModeNumber
  )
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Black;

  if (ModeNumber != 0) {
    return EFI_UNSUPPORTED;
  }

  ZeroMem (&Black, sizeof (Black));
  return FrameBufferBlt (
           mBltConfigure,
           &Black,
           EfiBltVideoFill,
           0,
           0,
           0,
           0,
           mModeInfo.HorizontalResolution,
           mModeInfo.VerticalResolution,
           0
           );
}

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL  mGop = {
  GopQueryMode,
  GopSetMode,
  GopBlt,
  &mMode,
};

#pragma pack (1)
typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  ACPI_ADR_DEVICE_PATH        Adr;
  EFI_DEVICE_PATH_PROTOCOL    End;
} ASIWIN_FB_DEVICE_PATH;
#pragma pack ()

STATIC
EFI_STATUS
ParseReg (
  IN  CONST VOID  *Reg,
  IN  UINT32      RegSize,
  OUT UINT64      *Base,
  OUT UINT64      *Size
  )
{
  CONST UINT32  *Cells;

  Cells = (CONST UINT32 *)Reg;
  switch (RegSize) {
    case 16:
      *Base = LShiftU64 (SwapBytes32 (Cells[0]), 32) | SwapBytes32 (Cells[1]);
      *Size = LShiftU64 (SwapBytes32 (Cells[2]), 32) | SwapBytes32 (Cells[3]);
      return EFI_SUCCESS;
    case 12:
      *Base = LShiftU64 (SwapBytes32 (Cells[0]), 32) | SwapBytes32 (Cells[1]);
      *Size = SwapBytes32 (Cells[2]);
      return EFI_SUCCESS;
    case 8:
      *Base = SwapBytes32 (Cells[0]);
      *Size = SwapBytes32 (Cells[1]);
      return EFI_SUCCESS;
    default:
      return EFI_UNSUPPORTED;
  }
}

STATIC
EFI_STATUS
GetU32Prop (
  IN  FDT_CLIENT_PROTOCOL  *FdtClient,
  IN  INT32                Node,
  IN  CONST CHAR8          *Name,
  OUT UINT32               *Value
  )
{
  EFI_STATUS  Status;
  CONST VOID  *Prop;
  UINT32      Size;

  Status = FdtClient->GetNodeProperty (FdtClient, Node, Name, &Prop, &Size);
  if (EFI_ERROR (Status) || (Size != sizeof (UINT32))) {
    return EFI_NOT_FOUND;
  }

  *Value = SwapBytes32 (*(CONST UINT32 *)Prop);
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
AsiWinSimpleFbEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS             Status;
  FDT_CLIENT_PROTOCOL    *FdtClient;
  INT32                  Node;
  CONST VOID             *Prop;
  UINT32                 PropSize;
  UINT64                 Base;
  UINT64                 RegSize;
  UINT32                 Width;
  UINT32                 Height;
  UINT32                 Stride;
  CONST CHAR8            *Format;
  BOOLEAN                Is10Bit;
  UINT64                 NeedBytes;
  ASIWIN_FB_DEVICE_PATH  *DevicePath;
  EFI_PHYSICAL_ADDRESS   MapBase;
  UINT64                 MapLen;

  Status = gBS->LocateProtocol (&gFdtClientProtocolGuid, NULL, (VOID **)&FdtClient);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  Status = FdtClient->FindCompatibleNode (FdtClient, "simple-framebuffer", &Node);
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  Status = FdtClient->GetNodeProperty (FdtClient, Node, "reg", &Prop, &PropSize);
  if (EFI_ERROR (Status) || EFI_ERROR (ParseReg (Prop, PropSize, &Base, &RegSize))) {
    return EFI_SUCCESS;
  }

  if (EFI_ERROR (GetU32Prop (FdtClient, Node, "width", &Width)) ||
      EFI_ERROR (GetU32Prop (FdtClient, Node, "height", &Height)) ||
      EFI_ERROR (GetU32Prop (FdtClient, Node, "stride", &Stride)))
  {
    return EFI_SUCCESS;
  }

  Status = FdtClient->GetNodeProperty (FdtClient, Node, "format", &Prop, &PropSize);
  if (EFI_ERROR (Status) || (PropSize == 0) || (((CONST CHAR8 *)Prop)[PropSize - 1] != '\0')) {
    return EFI_SUCCESS;
  }

  Format = (CONST CHAR8 *)Prop;
  if (AsciiStrCmp (Format, "x8r8g8b8") == 0) {
    Is10Bit = FALSE;
  } else if (AsciiStrCmp (Format, "x2r10g10b10") == 0) {
    Is10Bit = TRUE;
  } else {
    DEBUG ((DEBUG_WARN, "[ASIWIN-FB] Unsupported simple-framebuffer format '%a'\n", Format));
    return EFI_SUCCESS;
  }

  NeedBytes = (UINT64)Stride * Height;
  if ((Width == 0) || (Height == 0) || (Width > 16384) || (Height > 16384) ||
      ((Stride % FB_BYTES_PER_PIXEL) != 0) || (Stride < (UINT64)Width * FB_BYTES_PER_PIXEL) ||
      (Base == 0) || ((Base & EFI_PAGE_MASK) != 0) || (RegSize < NeedBytes) ||
      (Base + RegSize < Base) || (Base + RegSize > MAX_UINTN))
  {
    return EFI_SUCCESS;
  }

  MapBase = Base;
  MapLen  = ALIGN_VALUE (NeedBytes, EFI_PAGE_SIZE);
  Status  = gDS->AddMemorySpace (
                   EfiGcdMemoryTypeMemoryMappedIo,
                   MapBase,
                   MapLen,
                   EFI_MEMORY_UC | EFI_MEMORY_WC
                   );
  if (EFI_ERROR (Status) && (Status != EFI_ACCESS_DENIED)) {
    return Status;
  }

  Status = gDS->SetMemorySpaceAttributes (MapBase, MapLen, EFI_MEMORY_WC);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mModeInfo.Version              = 0;
  mModeInfo.HorizontalResolution = Width;
  mModeInfo.VerticalResolution   = Height;
  mModeInfo.PixelsPerScanLine    = Stride / FB_BYTES_PER_PIXEL;
  if (!Is10Bit || FixedPcdGetBool (PcdAsiWinFbReportBgr8)) {
    mModeInfo.PixelFormat = PixelBlueGreenRedReserved8BitPerColor;
  } else {
    mModeInfo.PixelFormat                   = PixelBitMask;
    mModeInfo.PixelInformation.RedMask      = 0x3FF00000;
    mModeInfo.PixelInformation.GreenMask    = 0x000FFC00;
    mModeInfo.PixelInformation.BlueMask     = 0x000003FF;
    mModeInfo.PixelInformation.ReservedMask = 0xC0000000;
  }

  mMode.FrameBufferBase = Base;
  mMode.FrameBufferSize = NeedBytes;

  Status = FrameBufferBltConfigure ((VOID *)(UINTN)Base, &mModeInfo, mBltConfigure, &mBltConfigureSize);
  if (Status == RETURN_BUFFER_TOO_SMALL) {
    mBltConfigure = AllocatePool (mBltConfigureSize);
    if (mBltConfigure == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }

    Status = FrameBufferBltConfigure ((VOID *)(UINTN)Base, &mModeInfo, mBltConfigure, &mBltConfigureSize);
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  DevicePath = AllocateZeroPool (sizeof (*DevicePath));
  if (DevicePath == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  DevicePath->Vendor.Header.Type    = HARDWARE_DEVICE_PATH;
  DevicePath->Vendor.Header.SubType = HW_VENDOR_DP;
  SetDevicePathNodeLength (&DevicePath->Vendor.Header, sizeof (VENDOR_DEVICE_PATH));
  CopyGuid (&DevicePath->Vendor.Guid, &gAsiWinSimpleFbDevicePathGuid);
  DevicePath->Adr.Header.Type    = ACPI_DEVICE_PATH;
  DevicePath->Adr.Header.SubType = ACPI_ADR_DP;
  DevicePath->Adr.ADR            = ACPI_DISPLAY_ADR (1, 0, 0, 1, 0, ACPI_ADR_DISPLAY_TYPE_EXTERNAL_DIGITAL, 0, 0);
  SetDevicePathNodeLength (&DevicePath->Adr.Header, sizeof (ACPI_ADR_DEVICE_PATH));
  SetDevicePathEndNode (&DevicePath->End);

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mGopHandle,
                  &gEfiDevicePathProtocolGuid,
                  DevicePath,
                  &gEfiGraphicsOutputProtocolGuid,
                  &mGop,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    FreePool (DevicePath);
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    "[ASIWIN-FB] SimpleFb GOP %ux%u stride=%u base=0x%lx size=0x%lx fmt=%a\n",
    Width,
    Height,
    Stride,
    Base,
    NeedBytes,
    Format
    ));
  return EFI_SUCCESS;
}

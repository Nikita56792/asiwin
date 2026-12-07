/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_camera_kmdf.h - Apple Silicon Camera ISP Windows 11 ARM64 KMDF Driver (1.0.0.1)
 *
 * Matches:
 *   - ACPI\APPL000B : Generic Apple Silicon Camera ISP
 *   - ACPI\APC08103 : Apple M1 720p FaceTime HD ISP
 *   - ACPI\APC08112 : Apple M2 1080p FaceTime HD ISP (live ADT)
 *   - ACPI\APC06020 : Apple M2 Pro 1080p FaceTime HD ISP
 *   - ACPI\APC06021 : Apple M2 Max 1080p FaceTime HD ISP
 *   - ACPI\APC08132 : Apple M4 12MP Center Stage ISP
 *   - ACPI\APC06041 : Apple M4 Max 12MP Center Stage ISP (live IODT)
 */

#ifndef APPLE_CAMERA_KMDF_H_
#define APPLE_CAMERA_KMDF_H_

#include <ntddk.h>
#include <wdf.h>

#include "apple_isp_core.h"
#include "apple_isp_fw.h"

#define APPCAM_POOL_TAG               'mCpA'
#define APPCAM_MAX_MMIO_REGIONS       8u
#define APPCAM_FRAME_RING_SLOTS       4u
#define APPCAM_DART_PTE_COUNT         2048u /* 2048 * 16 KiB = 32 MiB IOVA backing */
#define APPCAM_MAX_DMA_TRANSFER       (16u * 1024u * 1024u)
#define APPCAM_MAX_RTKIT_DMA_BUFS     8u
#define APPCAM_ISR_MBOX_RING_SIZE     32u

/* Optional Win32 fallback symbolic link (\\.\AppleCamera) */
#define APPCAM_DOS_DEVICE_NAME        L"\\DosDevices\\AppleCamera"

/* Firmware & per-sensor calibration search directory */
#define APPCAM_FW_DIR_PATH            L"\\SystemRoot\\System32\\drivers\\AppleFirmware\\isp\\"

/* KSCATEGORY_VIDEO_CAMERA {E5323777-F976-4F5B-9B55-B94699C46E44} */
#define APPCAM_GUID_KSCATEGORY_VIDEO_CAMERA_INIT \
    { 0xE5323777u, 0xF976u, 0x4F5Bu, { 0x9Bu, 0x55u, 0xB9u, 0x46u, 0x99u, 0xC4u, 0x6Eu, 0x44u } }

/* KSCATEGORY_CAPTURE {65E8773D-8F56-11D0-A3B9-00A0C9223196} */
#define APPCAM_GUID_KSCATEGORY_CAPTURE_INIT \
    { 0x65E8773Du, 0x8F56u, 0x11D0u, { 0xA3u, 0xB9u, 0x00u, 0xA0u, 0xC9u, 0x22u, 0x31u, 0x96u } }

/* GUID_DEVINTERFACE_VIDEO_CAPTURE / KSCATEGORY_VIDEO {6994AD05-93EF-11D0-A3CC-00A0C9223196} */
#define APPCAM_GUID_DEVINTERFACE_VIDEO_CAPTURE_INIT \
    { 0x6994AD05u, 0x93EFu, 0x11D0u, { 0xA3u, 0xCCu, 0x00u, 0xA0u, 0xC9u, 0x22u, 0x31u, 0x96u } }

/* Legacy alias preserved for compatibility */
#define APPCAM_GUID_VIDEO_CAPTURE_INIT APPCAM_GUID_KSCATEGORY_CAPTURE_INIT

/* Dedicated AppleCamera Control Interface GUID for KS/DMFT user-mode bridge
 * {A991C4A0-8112-4041-B604-12032026C4A0} */
#define APPCAM_GUID_APPLE_CAMERA_INIT \
    { 0xA991C4A0u, 0x8112u, 0x4041u, { 0xB6u, 0x04u, 0x12u, 0x03u, 0x20u, 0x26u, 0xC4u, 0xA0u } }

/* ==========================================================================
 * KS-Compatible User/Kernel IOCTL Interface (METHOD_BUFFERED, Fixed-Width ABI)
 * ========================================================================== */

#define FILE_DEVICE_APPCAM            FILE_DEVICE_VIDEO

#define IOCTL_APPCAM_GET_CAPS \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x900u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPCAM_START_STREAM \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x901u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_APPCAM_STOP_STREAM \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x902u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_APPCAM_READ_FRAME \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x903u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPCAM_SET_CONTROL \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x904u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_APPCAM_ENUM_FORMATS \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x905u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPCAM_SET_FORMAT \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x906u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_APPCAM_GET_FW_DIAG \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x907u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define APPCAM_CAPS_FLAG_CENTER_STAGE     (1u << 0)
#define APPCAM_CAPS_FLAG_NV12             (1u << 1)
#define APPCAM_CAPS_FLAG_YUY2             (1u << 2)
#define APPCAM_CAPS_FLAG_BGRA32           (1u << 3)
#define APPCAM_CAPS_FLAG_STREAMING        (1u << 4)
#define APPCAM_CAPS_FLAG_PRIVACY_LED      (1u << 5)
#define APPCAM_CAPS_FLAG_FW_READY         (1u << 6)
#define APPCAM_CAPS_FLAG_FW_LOADED_NO_CAL (1u << 7)

typedef struct _APPCAM_CAPS {
    UINT32 StructSize;
    UINT32 ChipId;
    UINT32 FwGen;
    UINT32 MaxWidth;
    UINT32 MaxHeight;
    UINT32 MaxFps;
    UINT32 SensorMegapixels;
    UINT32 Flags;
    UINT32 ActiveWidth;
    UINT32 ActiveHeight;
    UINT32 ActiveFps;
    UINT32 ActiveOutputFormat;
    UINT64 FramesCompleted;
    UINT64 FramesDropped;
    CHAR   SocName[16];
    CHAR   SensorDesc[48];
} APPCAM_CAPS, *PAPPCAM_CAPS;

typedef struct _APPCAM_START_STREAM_REQ {
    UINT32 StructSize;
    UINT32 Width;
    UINT32 Height;
    UINT32 Fps;
    UINT32 OutputFormat; /* APPLE_ISP_FMT_NV12 / YUY2 / BGRA32 (0 = use negotiated) */
} APPCAM_START_STREAM_REQ, *PAPPCAM_START_STREAM_REQ;

typedef struct _APPCAM_CONTROL_REQ {
    UINT32 StructSize;
    UINT32 AeEnable;
    UINT32 ExposureUs;
    UINT32 IsoGain;
    UINT32 AwbEnable;
    UINT32 WbTempKelvin;
    INT32  WbTint;
    INT32  Brightness;
    UINT32 Contrast;
    UINT32 Saturation;
    UINT32 CenterStageEnable;
} APPCAM_CONTROL_REQ, *PAPPCAM_CONTROL_REQ;

typedef struct _APPCAM_FRAME_HEADER {
    UINT32 StructSize;
    UINT32 Width;
    UINT32 Height;
    UINT32 OutputFormat;
    UINT32 StrideBytes;
    UINT32 PayloadBytes;
    UINT32 Flags;
    UINT32 ExposureUs;
    UINT32 IsoGain;
    UINT32 WbTempKelvin;
    UINT64 Sequence;
    UINT64 TimestampNs;
    UINT64 Timestamp100Ns;
} APPCAM_FRAME_HEADER, *PAPPCAM_FRAME_HEADER;

typedef struct _APPCAM_VIDEO_FORMAT {
    UINT32 ModeIndex;
    UINT32 Width;
    UINT32 Height;
    UINT32 Fps;
    UINT32 PixelFormat;
    UINT32 FourCC;
    UINT32 BitsPerPixel;
    UINT32 StrideBytes;
    UINT32 FrameBytes;
    UINT32 RequiresSwConvert;
    UINT64 AvgTimePerFrame100Ns;
} APPCAM_VIDEO_FORMAT, *PAPPCAM_VIDEO_FORMAT;

typedef struct _APPCAM_FORMAT_LIST {
    UINT32              StructSize;
    UINT32              FormatCount;
    UINT32              ActiveModeIndex;
    UINT32              Reserved;
    APPCAM_VIDEO_FORMAT Formats[APPLE_ISP_MAX_VIDEO_MODES];
} APPCAM_FORMAT_LIST, *PAPPCAM_FORMAT_LIST;

typedef struct _APPCAM_SET_FORMAT_REQ {
    UINT32 StructSize;
    UINT32 Width;
    UINT32 Height;
    UINT32 Fps;
    UINT32 PixelFormat; /* APPLE_ISP_FMT_NV12 / APPLE_ISP_FMT_YUY2 */
} APPCAM_SET_FORMAT_REQ, *PAPPCAM_SET_FORMAT_REQ;

typedef struct _APPCAM_FW_DIAG {
    UINT32 StructSize;
    UINT32 FwState;          /* apple_isp_fw_state_t */
    UINT32 FwFormat;         /* apple_isp_fw_format_t */
    UINT32 FwPresent;
    UINT32 FwValid;
    UINT32 FwSizeBytes;
    UINT32 FwPayloadOffset;
    UINT32 FwPayloadSize;
    UINT32 FwCrc32;
    INT32  FwErrorCode;
    UINT32 CalPresent;
    UINT32 CalValid;
    UINT32 CalSizeBytes;
    UINT32 CalCrc32;
    INT32  CalErrorCode;
    UINT32 SensorNativeWidth;
    UINT32 SensorNativeHeight;
    UINT32 SensorMaxFps;
    UINT32 TlvCount;
    UINT32 HasLensShading;
    UINT32 HasAwbCal;
    UINT32 HasBlackLevel;
    UINT16 AwbGainR_Q12;
    UINT16 AwbGainGr_Q12;
    UINT16 AwbGainGb_Q12;
    UINT16 AwbGainB_Q12;
    UINT32 BlackLevelR;
    UINT32 BlackLevelGr;
    UINT32 BlackLevelGb;
    UINT32 BlackLevelB;
    UINT64 QueuePushed;
    UINT64 QueuePopped;
    UINT64 QueueOverrunDrops;
    UINT64 QueueErrorDrops;
    UINT64 LastPts100Ns;
    UINT8  FwSha256[APPLE_ISP_SHA256_BYTES];
    UINT8  CalSha256[APPLE_ISP_SHA256_BYTES];
    CHAR   StateName[32];
    CHAR   BoardId[16];
} APPCAM_FW_DIAG, *PAPPCAM_FW_DIAG;

/* ==========================================================================
 * KMDF Device Context
 * ========================================================================== */

typedef struct _APPCAM_MMIO_REGION {
    PHYSICAL_ADDRESS PhysBase;
    SIZE_T           Length;
    PVOID            VirtBase;
} APPCAM_MMIO_REGION, *PAPPCAM_MMIO_REGION;

typedef struct _APPCAM_DMA_ALLOC {
    WDFCOMMONBUFFER  CommonBuffer;
    PVOID            VirtAddr;
    PHYSICAL_ADDRESS PhysAddr;
    SIZE_T           Length;
} APPCAM_DMA_ALLOC, *PAPPCAM_DMA_ALLOC;

typedef struct _APPCAM_ISR_MBOX_MSG {
    UINT64 Msg0;
    UINT32 Msg1;
    UINT32 Reserved;
} APPCAM_ISR_MBOX_MSG, *PAPPCAM_ISR_MBOX_MSG;

typedef struct _APPCAM_DEVICE_CONTEXT {
    WDFDEVICE                      Device;
    WDFINTERRUPT                   Interrupt;
    WDFWAITLOCK                    IspLock;
    WDFDMAENABLER                  DmaEnabler;
    WDFQUEUE                       IoQueue;

    const apple_isp_soc_profile_t *Profile;
    BOOLEAN                        ProfileFromGenericHid;

    /* Mapped ACPI _CRS MMIO regions */
    ULONG                          MmioCount;
    APPCAM_MMIO_REGION             Mmio[APPCAM_MAX_MMIO_REGIONS];
    ULONG                          IspRegionIdx;
    ULONG                          AscRegionIdx;
    ULONG                          DartRegionIdx;
    ULONG                          AuxRegionIdx;
    ULONG                          CispMboxRegionIdx;
    SIZE_T                         CispMboxOffset;
    BOOLEAN                        HasAscRegion;
    BOOLEAN                        HasDartRegion;
    BOOLEAN                        HasAuxRegion;
    BOOLEAN                        HasCispMboxRegion;
    BOOLEAN                        DartHwOnline;
    BOOLEAN                        RtkitMboxVerified;

    /* Live EL2/iBoot hardware probe snapshot (PMGR + ISP_ASC_VERSION + COPROC_CONTROL) */
    apple_isp_hw_probe_t           HwProbe;

    /* 64-bit DMA common buffers */
    APPCAM_DMA_ALLOC               DartPteBuf;
    APPCAM_DMA_ALLOC               IpcRingBuf;
    APPCAM_DMA_ALLOC               FrameBufs[APPCAM_FRAME_RING_SLOTS];
    APPCAM_DMA_ALLOC               RtkitBufs[APPCAM_MAX_RTKIT_DMA_BUFS];
    ULONG                          RtkitBufCount;
    APPCAM_DMA_ALLOC               SetfileDmaBuf;
    UINT32                         SetfilePayloadBytes;

    /* Bounded DIRQL-to-PASSIVE I2A mailbox ring (deasserts level-triggered IRQ at DIRQL) */
    APPCAM_ISR_MBOX_MSG            IsrMboxRing[APPCAM_ISR_MBOX_RING_SIZE];
    ULONG                          IsrMboxHead;
    ULONG                          IsrMboxTail;
    ULONG                          IsrMboxCount;

    /* Freestanding Apple ISP controller & firmware/calibration diagnostic state */
    apple_isp_dev_t                Isp;
    apple_isp_fw_diag_t            FwDiag;
    apple_isp_pixel_format_t       RequestedOutputFormat;
    BOOLEAN                        HardwareReady;
    ULONG                          IrqCount;
} APPCAM_DEVICE_CONTEXT, *PAPPCAM_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPCAM_DEVICE_CONTEXT, AppCamGetDeviceContext)

/* WDF Entry Points & Callbacks */
DRIVER_INITIALIZE                     DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD             AppCamEvtDriverDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE       AppCamEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE       AppCamEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY               AppCamEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT                AppCamEvtDeviceD0Exit;
EVT_WDF_INTERRUPT_ISR                 AppCamEvtInterruptIsr;
EVT_WDF_INTERRUPT_WORKITEM            AppCamEvtInterruptWorkItem;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL    AppCamEvtIoDeviceControl;

#endif /* APPLE_CAMERA_KMDF_H_ */

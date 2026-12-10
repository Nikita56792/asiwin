/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * apple_camera_kmdf.h - Windows 11 ARM64 AVStream + KMDF 1.33 Camera Driver
 *
 * Registers AppleCamera.sys as a native Windows 11 FrameServer AVStream video
 * capture minidriver (KSCATEGORY_VIDEO_CAMERA / KSCATEGORY_CAPTURE /
 * KSCATEGORY_VIDEO) hosting a KMDF 1.33 miniport driver object, wired to the
 * freestanding T8112 ASC7 CISP + Multi-DART-T8110 hardware core.
 */

#ifndef APPLE_CAMERA_KMDF_H_
#define APPLE_CAMERA_KMDF_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APPCAM_DRIVER_VERSION_STR  L"1.0.0.17-avstream-cisp"
#define APPCAM_POOL_TAG            0x6D614341u /* 'ACam' */

/* Supported capture FOURCCs */
#define APPCAM_FOURCC_NV12         0x3231564Eu /* 'NV12' */
#define APPCAM_FOURCC_YUY2         0x32595559u /* 'YUY2' */

/* 30 fps frame interval in 100 ns units (10,000,000 / 30 = 333,333) */
#define APPCAM_FRAME_INTERVAL_30   333333LL
#define APPCAM_FRAME_INTERVAL_MAX  640000000LL

/* Capture resolution constants */
#define APPCAM_FHD_WIDTH           1920u
#define APPCAM_FHD_HEIGHT          1080u
#define APPCAM_FHD_NV12_BYTES      (APPCAM_FHD_WIDTH * APPCAM_FHD_HEIGHT * 3u / 2u) /* 3110400 */

#define APPCAM_HD_WIDTH            1280u
#define APPCAM_HD_HEIGHT           720u
#define APPCAM_HD_NV12_BYTES       (APPCAM_HD_WIDTH * APPCAM_HD_HEIGHT * 3u / 2u)   /* 1382400 */
#define APPCAM_HD_YUY2_BYTES       (APPCAM_HD_WIDTH * APPCAM_HD_HEIGHT * 2u)        /* 1843200 */

#define APPCAM_QHD_WIDTH           2560u
#define APPCAM_QHD_HEIGHT          1440u
#define APPCAM_QHD_NV12_BYTES      (APPCAM_QHD_WIDTH * APPCAM_QHD_HEIGHT * 3u / 2u) /* 5529600 */

#define APPCAM_MP12_WIDTH          4032u
#define APPCAM_MP12_HEIGHT         3024u
#define APPCAM_MP12_NV12_BYTES     (APPCAM_MP12_WIDTH * APPCAM_MP12_HEIGHT * 3u / 2u) /* 18289152 */

#define APPCAM_MAX_BARS            8u
#define APPCAM_MAX_IRQS            8u
#define APPCAM_MAX_DMA_ALLOCS      160u
#define APPCAM_CAPTURE_SLOT_COUNT  4u

/*
 * Live diagnostic registry value names published under:
 *   HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\APC08112\0\Device Parameters
 */
#define APPCAM_REG_DRIVER_VERSION  L"CamDriverVersion"
#define APPCAM_REG_INIT_STAGE      L"CamInitStage"
#define APPCAM_REG_INIT_STAGE_CODE L"CamInitStageCode"
#define APPCAM_REG_ISP_HW_READY    L"CamIspHwReady"
#define APPCAM_REG_ISP_FW_VERSION  L"CamIspFwVersion"
#define APPCAM_REG_BAR_COUNT       L"CamBarCount"
#define APPCAM_REG_HAS_MBOX_BAR    L"CamHasMboxBar"
#define APPCAM_REG_DART_MASK       L"CamDartMask"
#define APPCAM_REG_EL2_INFO_VALID  L"CamEl2FwInfoValid"
#define APPCAM_REG_IRQ_CONNECTED   L"CamIrqConnected"
#define APPCAM_REG_IRQ_COUNT       L"CamIrqCount"
#define APPCAM_REG_IPC_CMD_SENT    L"CamIpcCmdSent"
#define APPCAM_REG_IPC_CMD_ACK     L"CamIpcCmdAck"
#define APPCAM_REG_FRAMES_CAPTURED L"CamFramesCaptured"
#define APPCAM_REG_FRAMES_DROPPED  L"CamFramesDropped"
#define APPCAM_REG_LAST_ERROR      L"CamLastError"
#define APPCAM_REG_SENSOR_MODEL    L"CamSensorModel"
#define APPCAM_REG_SENSOR_VERSION  L"CamSensorVersion"
#define APPCAM_REG_SETFILE_LOADED  L"CamSetfileLoaded"
#define APPCAM_REG_SOC_NAME        L"CamSocName"
#define APPCAM_REG_CONTROL_UPDATES L"CamControlUpdates"
#define APPCAM_REG_STILL_FRAMES    L"CamStillFramesCaptured"

/* ==========================================================================
 * Diagnostic Control IOCTLs (ABI-compatible with asiwin_diag_abi.h)
 * ========================================================================== */
#ifndef FILE_DEVICE_APPCAM
#define FILE_DEVICE_APPCAM                0x00000023u /* FILE_DEVICE_VIDEO */
#endif
#define IOCTL_APPCAM_GET_CAPS \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x900u, METHOD_BUFFERED, FILE_READ_ACCESS)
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
    uint32_t StructSize;
    uint32_t ChipId;
    uint32_t FwGen;
    uint32_t MaxWidth;
    uint32_t MaxHeight;
    uint32_t MaxFps;
    uint32_t SensorMegapixels;
    uint32_t Flags;
    uint32_t ActiveWidth;
    uint32_t ActiveHeight;
    uint32_t ActiveFps;
    uint32_t ActiveOutputFormat;
    uint64_t FramesCompleted;
    uint64_t FramesDropped;
    char     SocName[16];
    char     SensorDesc[48];
} APPCAM_CAPS, *PAPPCAM_CAPS;

typedef struct _APPCAM_FW_DIAG {
    uint32_t StructSize;
    uint32_t FwState;
    uint32_t FwFormat;
    uint32_t FwPresent;
    uint32_t FwValid;
    uint32_t FwSizeBytes;
    uint32_t FwPayloadOffset;
    uint32_t FwPayloadSize;
    uint32_t FwCrc32;
    int32_t  FwErrorCode;
    uint32_t CalPresent;
    uint32_t CalValid;
    uint32_t CalSizeBytes;
    uint32_t CalCrc32;
    int32_t  CalErrorCode;
    uint32_t SensorNativeWidth;
    uint32_t SensorNativeHeight;
    uint32_t SensorMaxFps;
    uint32_t TlvCount;
    uint32_t HasLensShading;
    uint32_t HasAwbCal;
    uint32_t HasBlackLevel;
    uint16_t AwbGainR_Q12;
    uint16_t AwbGainGr_Q12;
    uint16_t AwbGainGb_Q12;
    uint16_t AwbGainB_Q12;
    uint32_t BlackLevelR;
    uint32_t BlackLevelGr;
    uint32_t BlackLevelGb;
    uint32_t BlackLevelB;
    uint64_t QueuePushed;
    uint64_t QueuePopped;
    uint64_t QueueOverrunDrops;
    uint64_t QueueErrorDrops;
    uint64_t LastPts100Ns;
    uint8_t  FwSha256[32];
    uint8_t  CalSha256[32];
    char     StateName[32];
    char     BoardId[16];
} APPCAM_FW_DIAG, *PAPPCAM_FW_DIAG;

#ifdef __cplusplus
}
#endif

#endif /* APPLE_CAMERA_KMDF_H_ */

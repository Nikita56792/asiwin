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

#define APPCAM_DRIVER_VERSION_STR  L"1.0.0.12-avstream-cisp"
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

#ifdef __cplusplus
}
#endif

#endif /* APPLE_CAMERA_KMDF_H_ */

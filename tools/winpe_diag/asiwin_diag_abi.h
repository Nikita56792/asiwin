/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * asiwin_diag_abi.h - Shared User/Kernel Diagnostic IOCTL ABI for AsiWin WinPE
 *                     Automated Hardware Verification Suite (ARM64)
 *
 * Exact ABI matches:
 *   - drivers/apple-power/win/apple_power_win.h & core/apple_atc_phy.h
 *   - drivers/apple-camera/win/apple_camera_kmdf.h & core/apple_isp_core.h
 *   - drivers/apple-input/core/asi_hid_ptp.h
 *   - AppleAudioDiag (\\.\AppleAudioDiag, IOCTLs 0xA01 / 0xA02 / 0xA03)
 *   - AppleWlanDiag  (\\.\AppleWlanDiag,  IOCTLs 0xB01 / 0xB02)
 *   - AppleBtDiag    (\\.\AppleBtDiag,    IOCTL  0xB03)
 */

#ifndef ASIWIN_DIAG_ABI_H_
#define ASIWIN_DIAG_ABI_H_

#include <windows.h>
#include <winioctl.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. ApplePower SMC / ATC-PHY IOCTL Contract
 *    Device Interface GUID: {7A4E9C21-B804-4F62-9D1A-5E3C2026A007}
 *    Symbolic Links:        \\.\ApplePowerSMC, \\.\ApplePowerATC
 * ========================================================================== */

static const GUID ASIWIN_GUID_DEVINTERFACE_APPLE_POWER_SMC = {
    0x7a4e9c21u, 0xb804u, 0x4f62u,
    { 0x9du, 0x1au, 0x5eu, 0x3cu, 0x20u, 0x26u, 0xa0u, 0x07u }
};

#define FILE_DEVICE_APPLE_POWER               0x8000u

#define IOCTL_APPLE_POWER_GET_BACKLIGHT \
    CTL_CODE(FILE_DEVICE_APPLE_POWER, 0x801u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_POWER_SET_BACKLIGHT \
    CTL_CODE(FILE_DEVICE_APPLE_POWER, 0x802u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_APPLE_POWER_GET_TELEMETRY \
    CTL_CODE(FILE_DEVICE_APPLE_POWER, 0x803u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_POWER_GET_DP_ALTMODE \
    CTL_CODE(FILE_DEVICE_APPLE_POWER, 0x804u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_POWER_GET_SLEEP_STATE \
    CTL_CODE(FILE_DEVICE_APPLE_POWER, 0x805u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_POWER_SET_SLEEP_POLICY \
    CTL_CODE(FILE_DEVICE_APPLE_POWER, 0x806u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define APPLE_POWER_BL_FLAG_AUTO_ENABLED      0x00000001u
#define APPLE_POWER_BL_FLAG_LID_SUSPENDED     0x00000002u
#define APPLE_POWER_BL_FLAG_HW_SUPPORTED      0x00000004u

typedef struct _APPLE_POWER_BACKLIGHT_STATE {
    uint32_t Level;
    uint32_t SavedLevel;
    uint32_t RecommendedAutoLvl;
    uint32_t Flags;
} APPLE_POWER_BACKLIGHT_STATE;

#define APPLE_POWER_BL_SET_FLAG_AUTO_FROM_ALS 0x00000001u
#define APPLE_POWER_BL_SET_FLAG_ENABLE_AUTO   0x00000002u
#define APPLE_POWER_BL_SET_FLAG_DISABLE_AUTO  0x00000004u

typedef struct _APPLE_POWER_BACKLIGHT_SET_REQUEST {
    uint32_t Level;
    uint32_t FadeMs;
    uint32_t Flags;
} APPLE_POWER_BACKLIGHT_SET_REQUEST;

#define APPLE_POWER_TELEM_VERSION             1u
#define APPLE_POWER_TELEM_FLAG_BATT_VALID     0x00000001u
#define APPLE_POWER_TELEM_FLAG_THERM_VALID    0x00000002u
#define APPLE_POWER_TELEM_FLAG_LID_VALID      0x00000004u
#define APPLE_POWER_TELEM_FLAG_LID_CLOSED     0x00000008u
#define APPLE_POWER_TELEM_FLAG_ALS_VALID      0x00000010u
#define APPLE_POWER_TELEM_FLAG_KBD_BL_VALID   0x00000020u
#define APPLE_POWER_TELEM_FLAG_AC_ONLINE      0x00000040u
#define APPLE_POWER_TELEM_FLAG_FAN_FAILSAFE   0x00000080u

typedef struct _APPLE_POWER_TELEMETRY {
    uint32_t Version;
    uint32_t Flags;
    uint32_t BatteryPowerState;
    uint32_t BatterySocPct;
    uint32_t BatteryVoltageMv;
    int32_t  BatteryCurrentMa;
    int32_t  BatteryRateMw;
    uint32_t BatteryCycleCount;
    int32_t  CpuTempDeciC;
    int32_t  GpuTempDeciC;
    int32_t  BatteryTempDeciC;
    int32_t  PeakTempDeciC;
    uint32_t FanCount;
    uint32_t Fan0ActualRpm;
    uint32_t Fan1ActualRpm;
    uint32_t DvfsCeilingPct;
    uint32_t KbdBacklightLevel;
    uint32_t AlsLux;
    uint32_t AutoKbdLevel;
} APPLE_POWER_TELEMETRY;

typedef struct _APPLE_POWER_DP_ALTMODE_STATUS {
    uint32_t version;
    uint8_t  port_index;
    uint8_t  connected;
    uint8_t  pin_assignment;
    uint8_t  lane_count;
    uint32_t link_rate_mbps;
    uint8_t  orientation_flipped;
    uint8_t  hpd_high;
    uint8_t  aux_enabled;
    uint8_t  usb3_concurrent;
    uint32_t max_width;
    uint32_t max_height;
    uint32_t max_refresh_hz;
    uint32_t max_pixel_clock_khz;
    uint32_t hpd_irq_count;
    uint32_t dsc_max_width;
    uint32_t dsc_max_height;
    uint32_t dsc_max_refresh_hz;
} APPLE_POWER_DP_ALTMODE_STATUS;

#define APPLE_POWER_SLEEP_STATE_VERSION         1u
#define APPLE_POWER_SLEEP_FLAG_LID_CLOSED       0x00000001u
#define APPLE_POWER_SLEEP_FLAG_DISPLAY_OFF      0x00000002u
#define APPLE_POWER_SLEEP_FLAG_LOW_POWER_EPOCH  0x00000004u
#define APPLE_POWER_SLEEP_FLAG_DVFS_CLAMPED     0x00000008u
#define APPLE_POWER_SLEEP_FLAG_KBD_BL_SUSPENDED 0x00000010u
#define APPLE_POWER_SLEEP_FLAG_EL2_SUPPORTED    0x00000020u
#define APPLE_POWER_SLEEP_FLAG_EL2_FALLBACK     0x00000040u
#define APPLE_POWER_SLEEP_FLAG_AC_ONLINE        0x00000080u

typedef struct _APPLE_POWER_SLEEP_STATE {
    uint32_t Version;
    uint32_t State;
    uint32_t StandbyLevel;
    uint32_t Flags;
    uint32_t El2Caps;
    uint32_t PolicyFlags;
    uint32_t WakeMask;
    uint32_t LastWakeReason;
    uint32_t DripsEnterCount;
    uint32_t LightStandbyCount;
    uint32_t LidCloseCount;
    uint32_t LidOpenCount;
    uint32_t EntryBattMah;
    uint32_t ExitBattMah;
    uint32_t StandbyAvgMw;
    uint32_t ActiveAvgMw;
    uint64_t StandbyDurationMs;
    uint64_t TotalStandbyMs;
    uint64_t LastEl2ResidencyUs;
    uint64_t TotalEl2ResidencyUs;
} APPLE_POWER_SLEEP_STATE;

/* ==========================================================================
 * 2. AppleInput HID Sensor Collection (Usage Page 0x20) Constants
 * ========================================================================== */

#define ASI_HID_SENSOR_USAGE_PAGE             0x0020u
#define ASI_HID_SENSOR_USAGE_COLLECTION       0x0001u
#define ASI_HID_SENSOR_USAGE_ALS              0x0041u
#define ASI_HID_SENSOR_USAGE_HINGE            0x00E4u

#define ASI_SENSOR_ALS_REPORT_ID              0x10u
#define ASI_SENSOR_HINGE_REPORT_ID            0x11u
#define ASI_SENSOR_FEATURE_REPORT_SIZE        13u
#define ASI_SENSOR_ALS_INPUT_REPORT_SIZE      7u
#define ASI_SENSOR_HINGE_INPUT_REPORT_SIZE    5u

/* ==========================================================================
 * 3. AppleCamera ISP IOCTL Contract
 *    Control GUID:  {A991C4A0-8112-4041-B604-12032026C4A0}
 *    Camera GUID:   {E5323777-F976-4F5B-9B55-B94699C46E44}
 *    Capture GUID:  {65E8773D-8F56-11D0-A3B9-00A0C9223196}
 * ========================================================================== */

static const GUID ASIWIN_GUID_APPCAM_CONTROL = {
    0xA991C4A0u, 0x8112u, 0x4041u,
    { 0xB6u, 0x04u, 0x12u, 0x03u, 0x20u, 0x26u, 0xC4u, 0xA0u }
};

static const GUID ASIWIN_GUID_KSCATEGORY_VIDEO_CAMERA = {
    0xE5323777u, 0xF976u, 0x4F5Bu,
    { 0x9Bu, 0x55u, 0xB9u, 0x46u, 0x99u, 0xC4u, 0x6Eu, 0x44u }
};

static const GUID ASIWIN_GUID_KSCATEGORY_CAPTURE = {
    0x65E8773Du, 0x8F56u, 0x11D0u,
    { 0xA3u, 0xB9u, 0x00u, 0xA0u, 0xC9u, 0x22u, 0x31u, 0x96u }
};

#define FILE_DEVICE_APPCAM                    FILE_DEVICE_VIDEO

#define IOCTL_APPCAM_GET_CAPS \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x900u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPCAM_START_STREAM \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x901u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_APPCAM_STOP_STREAM \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x902u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_APPCAM_READ_FRAME \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x903u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPCAM_GET_FW_DIAG \
    CTL_CODE(FILE_DEVICE_APPCAM, 0x907u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define APPLE_ISP_FMT_NV12                    1u
#define APPLE_ISP_FMT_YUY2                    2u
#define APPLE_ISP_FMT_BGRA32                  3u
#define APPLE_ISP_SHA256_BYTES                32u

#define APPCAM_CAPS_FLAG_CENTER_STAGE         (1u << 0)
#define APPCAM_CAPS_FLAG_NV12                 (1u << 1)
#define APPCAM_CAPS_FLAG_YUY2                 (1u << 2)
#define APPCAM_CAPS_FLAG_BGRA32               (1u << 3)
#define APPCAM_CAPS_FLAG_STREAMING            (1u << 4)
#define APPCAM_CAPS_FLAG_PRIVACY_LED          (1u << 5)
#define APPCAM_CAPS_FLAG_FW_READY             (1u << 6)
#define APPCAM_CAPS_FLAG_FW_LOADED_NO_CAL     (1u << 7)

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
} APPCAM_CAPS;

typedef struct _APPCAM_START_STREAM_REQ {
    UINT32 StructSize;
    UINT32 Width;
    UINT32 Height;
    UINT32 Fps;
    UINT32 OutputFormat;
} APPCAM_START_STREAM_REQ;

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
} APPCAM_FRAME_HEADER;

typedef struct _APPCAM_FW_DIAG {
    UINT32 StructSize;
    UINT32 FwState;
    UINT32 FwFormat;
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
} APPCAM_FW_DIAG;

/* ==========================================================================
 * 4. AppleAudio Diagnostic IOCTL Contract (\\.\AppleAudioDiag)
 *    Exact field-for-field match with drivers/apple-audio/win/apple_audio_acx.h
 * ========================================================================== */

#define APPLE_AUDIO_DIAG_ABI_VERSION          1u

#define IOCTL_APPLE_AUDIO_DIAG_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA01u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_AUDIO_DIAG_TEST_TONE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA02u, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_APPLE_AUDIO_DIAG_CAPTURE_MIC \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA03u, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_APPLE_AUDIO_DIAG_DUPLEX_START \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA04u, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_APPLE_AUDIO_DIAG_DUPLEX_STEP \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA05u, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_APPLE_AUDIO_DIAG_DUPLEX_STOP \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA06u, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES    4800u
#define APPLE_AUDIO_DIAG_DUPLEX_MAX_WAIT_MS   120u

#pragma pack(push, 1)

typedef struct _APPLE_AUDIO_DIAG_STATUS_OUT {
    uint32_t version;              /* +0x00 (4B): ABI version (= 1) */
    uint8_t  admac_sio_ready;      /* +0x04 (1B): 1 if BAR0 admac-sio mapped & ready */
    uint8_t  admac_aop_ready;      /* +0x05 (1B): 1 if BAR4 admac-aop-audio mapped & ready */
    uint8_t  el2_ctrl_valid;       /* +0x06 (1B): 1 if EL2 page 0xF4008000 magic verified */
    uint32_t aop_status;           /* +0x07 (4B): EL2 AOP_STATUS (+0x34) */
    uint32_t aop_mic_ctrl;         /* +0x0B (4B): EL2 AOP_MIC_CTRL (+0x30) */
    uint8_t  speaker_count;        /* +0x0F (1B): SoC speaker amp count (4 on T8112, 6 on T6041) */
    uint8_t  sn012776_rev[4];      /* +0x10 (4B): SN012776 REV_ID [0..3] */
    uint8_t  sn012776_pwr[4];      /* +0x14 (4B): SN012776 PWR_CTRL [0..3] (0xFF if uninit) */
    uint8_t  cs42l84_devid[6];     /* +0x18 (6B): CS42L84 DEVID[0x0000..0x0005] */
    uint8_t  cs42l84_jack_state;   /* +0x1E (1B): apple_cs42l84_jack_state_t (0..3) */
    uint8_t  dsp_q31_active;       /* +0x1F (1B): 1 if Q31 Speaker Protection DSP active */
    uint32_t dsp_fault_flags;      /* +0x20 (4B): SPEAKER_TRIP_* bitmask (0 = healthy) */
    uint8_t  active_out_route;     /* +0x24 (1B): 0 = speakers, 1 = headphone */
    uint8_t  active_cap_route;     /* +0x25 (1B): 0 = AOP DMIC, 1 = TRRS headset mic */
} APPLE_AUDIO_DIAG_STATUS_OUT;

typedef struct _APPLE_AUDIO_DIAG_TONE_IN {
    uint32_t duration_ms;          /* +0x00 (4B): Duration in ms (clamped 50..500) */
    uint32_t freq_hz;              /* +0x04 (4B): Sine frequency in Hz (clamped 220..1000) */
    uint32_t route;                /* +0x08 (4B): 0 = speakers, 1 = headphone */
} APPLE_AUDIO_DIAG_TONE_IN;

typedef struct _APPLE_AUDIO_DIAG_TONE_OUT {
    int32_t  status;               /* +0x00 (4B): apple_aud_status_t (0 = APPLE_AUD_OK) */
    uint32_t frames_generated;     /* +0x04 (4B): 48 kHz frames generated & DSP-processed */
    int32_t  peak_q31_woofer;      /* +0x08 (4B): Peak |Q31| amplitude on woofer channel(s) */
    int32_t  peak_q31_tweeter;     /* +0x0C (4B): Peak |Q31| amplitude on tweeter channel(s) */
    uint32_t dsp_fault_flags;      /* +0x10 (4B): SPEAKER_TRIP_* bitmask after tone */
    uint8_t  dma_submitted;        /* +0x14 (1B): 1 if bounded DMA playback burst executed */
    uint8_t  hw_muted_after;       /* +0x15 (1B): 1 if speakers verified muted after tone */
} APPLE_AUDIO_DIAG_TONE_OUT;

typedef struct _APPLE_AUDIO_DIAG_MIC_IN {
    uint32_t duration_ms;          /* +0x00 (4B): Capture duration in ms (clamped 50..500) */
    uint32_t source;               /* +0x04 (4B): 0 = AOP 3-mic DMIC, 1 = CS42L84 TRRS */
} APPLE_AUDIO_DIAG_MIC_IN;

typedef struct _APPLE_AUDIO_DIAG_MIC_OUT {
    int32_t  status;               /* +0x00 (4B): apple_aud_status_t (0 = APPLE_AUD_OK) */
    uint8_t  aop_mic_ready;        /* +0x04 (1B): 1 if AOP/TRRS mic reported ready */
    uint32_t dma_frames_captured;  /* +0x05 (4B): Frames captured from ADMAC RX ring */
    int32_t  peak_pcm16;           /* +0x09 (4B): Peak |PCM16| magnitude */
    int32_t  rms_pcm16;            /* +0x0D (4B): Integer RMS PCM16 level */
    int32_t  dc_offset_pcm16;      /* +0x11 (4B): Mean DC offset in PCM16 units */
    uint32_t nonzero_samples;      /* +0x15 (4B): Count of non-zero PCM16 samples */
    int16_t  samples_preview[16];  /* +0x19 (32B): First 16 captured mono PCM16 samples */
} APPLE_AUDIO_DIAG_MIC_OUT;

typedef struct _APPLE_AUDIO_DIAG_DUPLEX_START_IN {
    uint32_t sample_rate_hz;       /* +0x00 (4B): 48000 */
    uint32_t volume_pct;           /* +0x04 (4B): 0..100 */
    uint32_t route;                /* +0x08 (4B): 0 = speakers, 1 = headphone */
    uint32_t reserved;             /* +0x0C (4B): 0 */
} APPLE_AUDIO_DIAG_DUPLEX_START_IN;

typedef struct _APPLE_AUDIO_DIAG_DUPLEX_START_OUT {
    int32_t  status;               /* +0x00 (4B): apple_aud_status_t (0 = OK) */
    uint32_t aop_mic_ready;        /* +0x04 (4B): 1 if AOP 3-mic RX started */
    uint32_t tx_channels;          /* +0x08 (4B): 4 on T8112, 6 on T6041 */
    uint32_t rx_channels;          /* +0x0C (4B): 3 on AOP DMIC */
    uint32_t dsp_fault_flags;      /* +0x10 (4B): SPEAKER_TRIP_* bitmask */
    uint32_t amp_pwr_packed;       /* +0x14 (4B): Live SN012776 PWR_CTRL[0..3] */
} APPLE_AUDIO_DIAG_DUPLEX_START_OUT;

typedef struct _APPLE_AUDIO_DIAG_DUPLEX_STEP_IN {
    uint32_t tx_frames;            /* +0x00 (4B): 0..4800 stereo PCM16 frames */
    uint32_t wait_ms;              /* +0x04 (4B): <= 120 ms */
    int16_t  tx_pcm_stereo[APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES * 2u];
} APPLE_AUDIO_DIAG_DUPLEX_STEP_IN;

typedef struct _APPLE_AUDIO_DIAG_DUPLEX_STEP_OUT {
    int32_t  status;               /* +0x00 (4B): apple_aud_status_t (0 = OK) */
    uint32_t tx_frames_written;    /* +0x04 (4B) */
    uint32_t rx_frames_read;       /* +0x08 (4B) */
    uint32_t dsp_fault_flags;      /* +0x0C (4B) */
    int32_t  peak_q31_woofer;      /* +0x10 (4B) */
    int32_t  peak_q31_tweeter;     /* +0x14 (4B) */
    int32_t  rx_peak_pcm16;        /* +0x18 (4B) */
    uint32_t rx_nonzero;           /* +0x1C (4B) */
    int16_t  rx_pcm_mono[APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES];
} APPLE_AUDIO_DIAG_DUPLEX_STEP_OUT;

typedef struct _APPLE_AUDIO_DIAG_DUPLEX_STOP_OUT {
    int32_t  status;               /* +0x00 (4B) */
    uint32_t hw_muted_after;       /* +0x04 (4B) */
    uint32_t dsp_fault_flags;      /* +0x08 (4B) */
    uint32_t total_tx_frames;      /* +0x0C (4B) */
    uint32_t total_rx_frames;      /* +0x10 (4B) */
} APPLE_AUDIO_DIAG_DUPLEX_STOP_OUT;

#pragma pack(pop)

/* ==========================================================================
 * 5. AppleWlan & AppleBt Diagnostic IOCTL Contract
 *    Exact field-for-field match with:
 *      - drivers/apple-wlan-bt/win/apple_wlan_wificx.h (\\.\AppleWlanDiag)
 *      - drivers/apple-wlan-bt/win/apple_bt_pcie.h     (\\.\AppleBtDiag)
 * ========================================================================== */

#define APPLE_WLAN_DIAG_VERSION               1u
#define APPLE_WLAN_DIAG_MAX_BSSS              32u

#define APPLE_WLAN_DIAG_SEC_PRIVACY           0x00000001u
#define APPLE_WLAN_DIAG_SEC_WPA               0x00000002u
#define APPLE_WLAN_DIAG_SEC_WPA2              0x00000004u
#define APPLE_WLAN_DIAG_SEC_WPA3_SAE          0x00000008u

#define IOCTL_APPLE_WLAN_DIAG_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB01u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_WLAN_DIAG_SCAN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB02u, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_APPLE_WLAN_DIAG_CONNECT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x903u, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define APPLE_BT_DIAG_VERSION                 1u
#define APPLE_BT_DIAG_MAX_DEVICES             32u

#define IOCTL_APPLE_BT_DIAG_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB03u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_APPLE_BT_DIAG_SCAN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x912u, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#pragma pack(push, 1)

typedef struct _APPLE_WLAN_DIAG_STATUS_OUT {
    uint32_t version;          /* Always APPLE_WLAN_DIAG_VERSION (1) */
    uint16_t vendor_id;        /* PCI Vendor ID (0x14E4) */
    uint16_t device_id;        /* PCI Device ID (0x4425 / 0x4433 / 0x4434) */
    uint16_t chip_id;          /* ChipCommon ID (0x4378 / 0x4387 / 0x4388) */
    uint8_t  fw_loaded;        /* 1 if firmware booted successfully */
    uint8_t  nvram_loaded;     /* 1 if NVRAM calibration loaded */
    uint8_t  clm_loaded;       /* 1 if CLM (.clmb) uploaded */
    uint8_t  txcap_loaded;     /* 1 if TxCap (.txcb) uploaded */
    uint8_t  msgbuf_ready;     /* 1 if MsgBuf common rings initialized */
    uint8_t  radio_up;         /* 1 if radio is enabled */
    uint8_t  mac_addr[6];      /* Permanent / active IEEE 802.11 MAC address */
    uint32_t cached_bss_count; /* Number of BSS entries in escan cache */
    int32_t  last_error;       /* NTSTATUS (0 = STATUS_SUCCESS) */
} APPLE_WLAN_DIAG_STATUS_OUT;

typedef struct _APPLE_WLAN_DIAG_BSS_ENTRY {
    uint8_t  bssid[6];
    uint8_t  ssid_len;         /* 0..32 */
    uint8_t  ssid[32];
    int16_t  rssi;             /* Signal strength in dBm */
    uint16_t channel;          /* IEEE 802.11 channel number */
    uint32_t security_flags;   /* APPLE_WLAN_DIAG_SEC_* bitmask */
} APPLE_WLAN_DIAG_BSS_ENTRY;

typedef struct _APPLE_WLAN_DIAG_SCAN_OUT {
    int32_t                   status;    /* NTSTATUS (0 = STATUS_SUCCESS) */
    uint32_t                  bss_count; /* Valid entries in bss[] (0..32) */
    APPLE_WLAN_DIAG_BSS_ENTRY bss[APPLE_WLAN_DIAG_MAX_BSSS];
} APPLE_WLAN_DIAG_SCAN_OUT;

typedef struct _APPLE_BT_DIAG_STATUS_OUT {
    uint32_t version;          /* Always APPLE_BT_DIAG_VERSION (1) */
    uint16_t vendor_id;        /* PCI Vendor ID (0x14E4) */
    uint16_t device_id;        /* PCI Device ID (0x5F69 / 0x5F71 / 0x5F72) */
    uint8_t  fw_staged;        /* 1 if PatchRAM (.bin/.hcd) blob staged from disk */
    uint8_t  patchram_done;    /* 1 if PatchRAM download completed (READY) */
    uint8_t  hci_reset_ok;     /* 1 if HCI_Reset (0x0C03) returned status 0x00 */
    uint8_t  hci_version;      /* HCI_Version from Read_Local_Version_Information */
    uint16_t lmp_subversion;   /* LMP_Subversion from Read_Local_Version_Information */
    uint8_t  bd_addr[6];       /* 6-byte BD_ADDR from HCI_Read_BD_ADDR (wire order) */
    int32_t  last_error;       /* NTSTATUS (0 = STATUS_SUCCESS) */
} APPLE_BT_DIAG_STATUS_OUT;

typedef struct _APPLE_WLAN_DIAG_CONNECT_IN {
    uint32_t ssid_len;         /* 1..32 */
    uint8_t  ssid[32];         /* ASCII SSID bytes */
    uint32_t auth_open;        /* 1 = open network (no WPA/WEP) */
    uint32_t timeout_ms;       /* connect wait timeout in ms */
} APPLE_WLAN_DIAG_CONNECT_IN;

typedef struct _APPLE_WLAN_DIAG_CONNECT_OUT {
    int32_t  status;           /* NTSTATUS (0 = STATUS_SUCCESS) */
    uint8_t  connected;        /* 1 if associated / link up */
    uint8_t  bssid[6];         /* Associated AP BSSID */
    uint8_t  channel;          /* Associated channel */
    int16_t  rssi_dbm;         /* Associated RSSI in dBm */
    uint16_t reserved;
    uint32_t assoc_status;     /* WLC_E_STATUS_* */
    uint32_t events_seen;      /* Number of WL_EVENTs observed */
} APPLE_WLAN_DIAG_CONNECT_OUT;

typedef struct _APPLE_BT_DIAG_SCAN_IN {
    uint32_t timeout_ms;       /* scan duration in ms (default 4000) */
    uint32_t scan_mode;        /* 0=BLE+Classic, 1=BLE, 2=Classic */
} APPLE_BT_DIAG_SCAN_IN;

typedef struct _APPLE_BT_DIAG_DEVICE {
    uint8_t  bd_addr[6];
    int8_t   rssi;
    uint8_t  is_le;
    uint8_t  addr_type;
    uint8_t  name_len;
    uint8_t  name[32];
} APPLE_BT_DIAG_DEVICE;

typedef struct _APPLE_BT_DIAG_SCAN_OUT {
    int32_t              status;
    uint32_t             device_count;
    APPLE_BT_DIAG_DEVICE devices[APPLE_BT_DIAG_MAX_DEVICES];
} APPLE_BT_DIAG_SCAN_OUT;

#pragma pack(pop)

/* ==========================================================================
 * 6. AppleMedia Hardware Video Engine IOCTL Contract (\\.\AppleMedia)
 *    Exact match with drivers/apple-media/include/apple_media_ioctl.h
 * ========================================================================== */

#define DIAG_APPLE_MEDIA_IOCTL_MAGIC          0x414D4544u /* 'A','M','E','D' */
#define DIAG_APPLE_MEDIA_ABI_VERSION          1u
#define DIAG_APPLE_MEDIA_FILE_DEVICE_TYPE     0x0000804Du

#define IOCTL_APPLE_MEDIA_QUERY_CAPS \
    CTL_CODE(DIAG_APPLE_MEDIA_FILE_DEVICE_TYPE, 0x800u, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define DIAG_APPLE_MEDIA_CAP_AVD_H264_DEC     (1ULL << 0)
#define DIAG_APPLE_MEDIA_CAP_AVD_HEVC_DEC     (1ULL << 1)
#define DIAG_APPLE_MEDIA_CAP_AVD_HEVC10_DEC   (1ULL << 2)
#define DIAG_APPLE_MEDIA_CAP_AVD_VP9_DEC      (1ULL << 3)
#define DIAG_APPLE_MEDIA_CAP_AVD_AV1_DEC      (1ULL << 5)
#define DIAG_APPLE_MEDIA_CAP_AVE_H264_ENC     (1ULL << 8)
#define DIAG_APPLE_MEDIA_CAP_AVE_HEVC_ENC     (1ULL << 9)
#define DIAG_APPLE_MEDIA_CAP_AJP_JPEG_DEC     (1ULL << 12)
#define DIAG_APPLE_MEDIA_CAP_APR_PRORES       (1ULL << 14)

typedef struct _DIAG_APPLE_MEDIA_IOCTL_HDR {
    uint32_t magic;
    uint32_t abi_version;
    uint32_t struct_size;
    int32_t  status;
    uint32_t flags;
    uint32_t reserved;
} DIAG_APPLE_MEDIA_IOCTL_HDR;

typedef struct _DIAG_APPLE_MEDIA_QUERY_CAPS {
    DIAG_APPLE_MEDIA_IOCTL_HDR hdr;
    uint32_t soc_id;
    uint32_t avd_version;
    uint64_t cap_flags;
    uint32_t max_decode_width;
    uint32_t max_decode_height;
    uint32_t max_encode_width;
    uint32_t max_encode_height;
    uint32_t avd_engine_count;
    uint32_t ave_engine_count;
    uint32_t ajp_engine_count;
    uint32_t apr_engine_count;
    uint32_t dart_page_size;
    uint32_t stride_alignment;
    uint32_t hw_ready_mask;
    uint32_t reserved;
} DIAG_APPLE_MEDIA_QUERY_CAPS;

/* ==========================================================================
 * 9. AppleAne NPU IOCTL Contract (\\.\AppleAne)
 *    Exact match with drivers/apple-ane/include/apple_ane_ioctl.h
 * ========================================================================== */

#define DIAG_APPLE_ANE_IOCTL_MAGIC            0x41414E45u /* "AANE" */
#define DIAG_APPLE_ANE_ABI_VERSION            1u
#define DIAG_APPLE_ANE_FILE_DEVICE_TYPE       0x0000804Eu

#define IOCTL_APPLE_ANE_GET_CAPS \
    CTL_CODE(DIAG_APPLE_ANE_FILE_DEVICE_TYPE, 0x800u, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

typedef struct _DIAG_APPLE_ANE_IOCTL_HDR {
    uint32_t magic;
    uint32_t abi_version;
    uint32_t struct_size;
    int32_t  status;
    uint32_t flags;
    uint32_t reserved;
} DIAG_APPLE_ANE_IOCTL_HDR;

typedef struct _DIAG_APPLE_ANE_GET_CAPS {
    DIAG_APPLE_ANE_IOCTL_HDR hdr;
    uint32_t soc_id;
    uint32_t ane_gen;
    uint32_t ane_type;
    uint32_t core_count;
    uint32_t peak_tops_x10;
    uint32_t hw_state;
    uint64_t cap_flags;
    uint32_t dart_page_size;
    uint32_t max_queues;
    uint32_t max_surfaces;
    uint32_t sram_size_kib;
    uint32_t remapped_spi;
    uint32_t bars_mapped_mask;
} DIAG_APPLE_ANE_GET_CAPS;

/* Compile-time ABI size assertions matching driver kernel headers */
C_ASSERT(sizeof(APPLE_POWER_SLEEP_STATE) == 96);
C_ASSERT(sizeof(DIAG_APPLE_MEDIA_IOCTL_HDR) == 24);
C_ASSERT(sizeof(DIAG_APPLE_MEDIA_QUERY_CAPS) == 88);
C_ASSERT(sizeof(DIAG_APPLE_ANE_IOCTL_HDR) == 24);
C_ASSERT(sizeof(DIAG_APPLE_ANE_GET_CAPS) == 80);
C_ASSERT(sizeof(APPLE_AUDIO_DIAG_STATUS_OUT) == 38);
C_ASSERT(sizeof(APPLE_AUDIO_DIAG_TONE_IN) == 12);
C_ASSERT(sizeof(APPLE_AUDIO_DIAG_TONE_OUT) == 22);
C_ASSERT(sizeof(APPLE_AUDIO_DIAG_MIC_IN) == 8);
C_ASSERT(sizeof(APPLE_AUDIO_DIAG_MIC_OUT) == 57);
C_ASSERT(sizeof(APPLE_AUDIO_DIAG_DUPLEX_START_IN) == 16);
C_ASSERT(sizeof(APPLE_AUDIO_DIAG_DUPLEX_START_OUT) == 24);
C_ASSERT(sizeof(APPLE_AUDIO_DIAG_DUPLEX_STEP_IN) == 19208);
C_ASSERT(sizeof(APPLE_AUDIO_DIAG_DUPLEX_STEP_OUT) == 9632);
C_ASSERT(sizeof(APPLE_AUDIO_DIAG_DUPLEX_STOP_OUT) == 20);
C_ASSERT(sizeof(APPLE_WLAN_DIAG_STATUS_OUT) == 30);
C_ASSERT(sizeof(APPLE_WLAN_DIAG_BSS_ENTRY) == 47);
C_ASSERT(sizeof(APPLE_WLAN_DIAG_SCAN_OUT) == 1512);
C_ASSERT(sizeof(APPLE_WLAN_DIAG_CONNECT_IN) == 44);
C_ASSERT(sizeof(APPLE_WLAN_DIAG_CONNECT_OUT) == 24);
C_ASSERT(sizeof(APPLE_BT_DIAG_STATUS_OUT) == 24);
C_ASSERT(sizeof(APPLE_BT_DIAG_SCAN_IN) == 8);
C_ASSERT(sizeof(APPLE_BT_DIAG_DEVICE) == 42);
C_ASSERT(sizeof(APPLE_BT_DIAG_SCAN_OUT) == 1352);

#ifdef __cplusplus
}
#endif

#endif /* ASIWIN_DIAG_ABI_H_ */

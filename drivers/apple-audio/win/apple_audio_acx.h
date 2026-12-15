/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Windows 11 ARM64 ACX Audio Driver Header
 *
 * Targets:
 *   - ACPI\APPL0005      : Generic Apple Silicon Audio Subsystem
 *   - ACPI\APPL6041_AUD  : M4 Max Mac16,5 (T6041, 6x SN012776 + CS42L84)
 *   - ACPI\APA06040      : M4 Pro (T6040, 6x SN012776/TAS5770L + CS42L84)
 *   - ACPI\APA08132      : M4 (T8132, 4x SN012776/TAS5770L + CS42L84)
 *   - ACPI\APPL8112_AUD  : M2 Air J413    (T8112, 4x SN012776 + CS42L84)
 */

#ifndef APPLE_AUDIO_ACX_H_
#define APPLE_AUDIO_ACX_H_

#include <ntddk.h>
#include <wdf.h>
#include <windef.h>
#ifndef NOBITMAP
#define NOBITMAP
#endif
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <acx.h>
#include <spb.h>
#ifndef RESHUB_USE_HELPER_ROUTINES
#define RESHUB_USE_HELPER_ROUTINES
#endif
#include <reshub.h>

#include "apple_audio_hal.h"
#include "apple_audio_iop.h"
#include "apple_admac.h"
#include "apple_mca.h"
#include "apple_codecs.h"
#include "apple_speaker_dsp.h"

#define APPLE_AUDIO_POOL_TAG              'duAA'
#define APPLE_AUDIO_RT_PACKET_COUNT       4U
#define APPLE_AUDIO_DEFAULT_RATE          48000U
#define APPLE_AUDIO_SAFETY_POLL_ACTIVE_MS 200U /*  5 Hz active speaker thermal/fault supervision */
#define APPLE_AUDIO_SAFETY_POLL_IDLE_MS   250U /*  4 Hz idle jack-sense; avoids 1000+ I2C spins/s */
#define APPLE_AUDIO_SAFETY_POLL_MS        APPLE_AUDIO_SAFETY_POLL_ACTIVE_MS

/* ACX Volume element bounds (Q16.16 dB: 1/65536 dB units) */
#define APPLE_AUDIO_RENDER_VOL_MIN  APPLE_AUDIO_RENDER_VOL_MIN_DB_Q16  /* -96 dB -> exact 0 gain */
#define APPLE_AUDIO_RENDER_VOL_MAX  APPLE_AUDIO_RENDER_VOL_MAX_DB_Q16  /*   0 dB -> unity Q30 */
#define APPLE_AUDIO_RENDER_VOL_DEF  APPLE_AUDIO_RENDER_VOL_DEFAULT_Q16 /* -12 dB safe audible default */
#define APPLE_AUDIO_HP_VOL_DEF      CS42L84_HP_VOL_DEFAULT_Q16         /* -24 dB (-1572864) comfortable AUX first-plug default */
#define APPLE_AUDIO_CAPTURE_VOL_MIN APPLE_AUDIO_CAP_VOL_MIN_DB_Q16     /* -48 dB */
#define APPLE_AUDIO_CAPTURE_VOL_MAX APPLE_AUDIO_CAP_VOL_MAX_DB_Q16     /* +18 dB */
#define APPLE_AUDIO_VOL_STEP        APPLE_AUDIO_VOL_STEP_Q16           /* 0.5 dB */
#define APPLE_AUDIO_ALL_CHANNELS_ID APPLE_AUDIO_ALL_CHANNELS           /* 0xFFFFFFFF (-1) */

/* Jack identity kinds stored in APPLE_JACK_CONTEXT */
#define APPLE_JACK_KIND_SPEAKER     0U
#define APPLE_JACK_KIND_HEADPHONE   1U
#define APPLE_JACK_KIND_MIC         2U
#define APPLE_JACK_KIND_HDMI_DP     3U

/* Active output route selected by CS42L84/CS42L83 jack detection */
typedef enum {
    APPLE_ROUTE_SPEAKERS  = 0, /* 6ch/4ch SN012776 smart amps via mandatory Speaker DSP */
    APPLE_ROUTE_HEADPHONE = 1  /* Stereo CS42L84/CS42L83 headphone/headset jack */
} apple_audio_route_t;

/* Active capture route: built-in 3-mic AOP DMIC array vs 3.5mm TRRS headset mic */
typedef enum {
    APPLE_CAPTURE_DMIC        = 0, /* Built-in MacBook 3-mic AOP array (admac-aop-audio RX ch 1) */
    APPLE_CAPTURE_HEADSET_MIC = 1  /* CS42L84/CS42L83 4-pole TRRS headset mic (admac-sio MCA2 RX) */
} apple_audio_capture_route_t;

#define APPLE_AUD_CAP_DMIC        APPLE_CAPTURE_DMIC
#define APPLE_AUD_CAP_HEADSET_MIC APPLE_CAPTURE_HEADSET_MIC

/* ==========================================================================
 * WinPE / Console Diagnostic Control Device & Buffered IOCTL ABI
 *
 * Exposed via WDF Control Device \Device\AppleAudioDiag -> \DosDevices\AppleAudioDiag
 * (user-mode path: \\.\AppleAudioDiag). Operates independently of Windows AudioSrv.
 * ========================================================================== */
#define APPLE_AUDIO_DIAG_DEVICE_NAME L"\\Device\\AppleAudioDiag"
#define APPLE_AUDIO_DIAG_SYMLINK     L"\\DosDevices\\AppleAudioDiag"
#define APPLE_AUDIO_DIAG_ABI_VERSION 1U

#define IOCTL_APPLE_AUDIO_DIAG_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA01, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_AUDIO_DIAG_TEST_TONE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA02, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_APPLE_AUDIO_DIAG_CAPTURE_MIC \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA03, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_APPLE_AUDIO_DIAG_DUPLEX_START \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA04, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_APPLE_AUDIO_DIAG_DUPLEX_STEP \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA05, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_APPLE_AUDIO_DIAG_DUPLEX_STOP \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA06, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_APPLE_AUDIO_DIAG_HDMI_HPD \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA07, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES  4800U /* 100 ms @ 48 kHz */
#define APPLE_AUDIO_DIAG_DUPLEX_MAX_WAIT_MS 120U
#define APPLE_AUDIO_DIAG_DUPLEX_RING_BYTES  (15U * APPLE_AUDIO_PAGE_SIZE) /* 240 KiB: exact multiple of 16 KiB & 8/12/16/24-byte frames */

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
} APPLE_AUDIO_DIAG_STATUS_OUT, *PAPPLE_AUDIO_DIAG_STATUS_OUT;

typedef struct _APPLE_AUDIO_DIAG_TONE_IN {
    uint32_t duration_ms;          /* +0x00 (4B): Duration in ms (clamped 50..500) */
    uint32_t freq_hz;              /* +0x04 (4B): Sine frequency in Hz (clamped 220..1000) */
    uint32_t route;                /* +0x08 (4B): 0 = speakers, 1 = headphone */
} APPLE_AUDIO_DIAG_TONE_IN, *PAPPLE_AUDIO_DIAG_TONE_IN;

typedef struct _APPLE_AUDIO_DIAG_TONE_OUT {
    int32_t  status;               /* +0x00 (4B): apple_aud_status_t (0 = APPLE_AUD_OK) */
    uint32_t frames_generated;     /* +0x04 (4B): 48 kHz frames generated & DSP-processed */
    int32_t  peak_q31_woofer;      /* +0x08 (4B): Peak |Q31| amplitude on woofer channel(s) */
    int32_t  peak_q31_tweeter;     /* +0x0C (4B): Peak |Q31| amplitude on tweeter channel(s) */
    uint32_t dsp_fault_flags;      /* +0x10 (4B): SPEAKER_TRIP_* bitmask after tone */
    uint8_t  dma_submitted;        /* +0x14 (1B): 1 if bounded DMA playback burst executed */
    uint8_t  hw_muted_after;       /* +0x15 (1B): 1 if speakers verified muted after tone */
} APPLE_AUDIO_DIAG_TONE_OUT, *PAPPLE_AUDIO_DIAG_TONE_OUT;

typedef struct _APPLE_AUDIO_DIAG_MIC_IN {
    uint32_t duration_ms;          /* +0x00 (4B): Capture duration in ms (clamped 50..500) */
    uint32_t source;               /* +0x04 (4B): 0 = AOP 3-mic DMIC, 1 = CS42L84 TRRS */
} APPLE_AUDIO_DIAG_MIC_IN, *PAPPLE_AUDIO_DIAG_MIC_IN;

typedef struct _APPLE_AUDIO_DIAG_MIC_OUT {
    int32_t  status;               /* +0x00 (4B): apple_aud_status_t (0 = APPLE_AUD_OK) */
    uint8_t  aop_mic_ready;        /* +0x04 (1B): 1 if AOP/TRRS mic reported ready */
    uint32_t dma_frames_captured;  /* +0x05 (4B): Frames captured from ADMAC RX ring */
    int32_t  peak_pcm16;           /* +0x09 (4B): Peak |PCM16| magnitude */
    int32_t  rms_pcm16;            /* +0x0D (4B): Integer RMS PCM16 level */
    int32_t  dc_offset_pcm16;      /* +0x11 (4B): Mean DC offset in PCM16 units */
    uint32_t nonzero_samples;      /* +0x15 (4B): Count of non-zero PCM16 samples */
    int16_t  samples_preview[16];  /* +0x19 (32B): First 16 captured mono PCM16 samples */
} APPLE_AUDIO_DIAG_MIC_OUT, *PAPPLE_AUDIO_DIAG_MIC_OUT;

typedef struct _APPLE_AUDIO_DIAG_DUPLEX_START_IN {
    uint32_t sample_rate_hz;       /* +0x00 (4B): Sample rate (48000) */
    uint32_t volume_pct;           /* +0x04 (4B): Master volume 0..100 (clamped; 60% = safe audible) */
    uint32_t route;                /* +0x08 (4B): 0 = speakers, 1 = headphone */
    uint32_t reserved;             /* +0x0C (4B): Reserved (0) */
} APPLE_AUDIO_DIAG_DUPLEX_START_IN, *PAPPLE_AUDIO_DIAG_DUPLEX_START_IN;

typedef struct _APPLE_AUDIO_DIAG_DUPLEX_START_OUT {
    int32_t  status;               /* +0x00 (4B): apple_aud_status_t (0 = APPLE_AUD_OK) */
    uint32_t aop_mic_ready;        /* +0x04 (4B): 1 if AOP 3-mic RX started & active */
    uint32_t tx_channels;          /* +0x08 (4B): Active TX DMA channels (4 on T8112, 6 on T6041, 2 HP) */
    uint32_t rx_channels;          /* +0x0C (4B): Active RX DMA channels (3 on AOP DMIC, 0 if unavailable) */
    uint32_t dsp_fault_flags;      /* +0x10 (4B): SPEAKER_TRIP_* bitmask */
    uint32_t amp_pwr_packed;       /* +0x14 (4B): Live SN012776 PWR_CTRL[0..3] packed LE bytes */
} APPLE_AUDIO_DIAG_DUPLEX_START_OUT, *PAPPLE_AUDIO_DIAG_DUPLEX_START_OUT;

typedef struct _APPLE_AUDIO_DIAG_DUPLEX_STEP_IN {
    uint32_t tx_frames;                                         /* +0x00 (4B): Stereo PCM16 frames (0..4800) */
    uint32_t wait_ms;                                           /* +0x04 (4B): Step pacing delay (clamped <= 120 ms) */
    int16_t  tx_pcm_stereo[APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES * 2U]; /* +0x08 (19200B): Interleaved L/R PCM16 */
} APPLE_AUDIO_DIAG_DUPLEX_STEP_IN, *PAPPLE_AUDIO_DIAG_DUPLEX_STEP_IN;

typedef struct _APPLE_AUDIO_DIAG_DUPLEX_STEP_OUT {
    int32_t  status;                                            /* +0x00 (4B): apple_aud_status_t (0 = APPLE_AUD_OK) */
    uint32_t tx_frames_written;                                 /* +0x04 (4B): Frames DSP-processed & written to TX ring */
    uint32_t rx_frames_read;                                    /* +0x08 (4B): Frames read from AOP RX ring (0..4800) */
    uint32_t dsp_fault_flags;                                   /* +0x0C (4B): SPEAKER_TRIP_* bitmask */
    int32_t  peak_q31_woofer;                                   /* +0x10 (4B): Peak |Q31| on woofer channel(s) */
    int32_t  peak_q31_tweeter;                                  /* +0x14 (4B): Peak |Q31| on tweeter channel(s) */
    int32_t  rx_peak_pcm16;                                     /* +0x18 (4B): Peak |PCM16| on captured mono RX */
    uint32_t rx_nonzero;                                        /* +0x1C (4B): Count of non-zero mono RX samples */
    int16_t  rx_pcm_mono[APPLE_AUDIO_DIAG_DUPLEX_MAX_FRAMES];   /* +0x20 (9600B): Captured mono PCM16 frames */
} APPLE_AUDIO_DIAG_DUPLEX_STEP_OUT, *PAPPLE_AUDIO_DIAG_DUPLEX_STEP_OUT;

typedef struct _APPLE_AUDIO_DIAG_DUPLEX_STOP_OUT {
    int32_t  status;               /* +0x00 (4B): apple_aud_status_t (0 = APPLE_AUD_OK) */
    uint32_t hw_muted_after;       /* +0x04 (4B): 1 if speakers verified muted after stop */
    uint32_t dsp_fault_flags;      /* +0x08 (4B): SPEAKER_TRIP_* bitmask */
    uint32_t total_tx_frames;      /* +0x0C (4B): Total TX frames written in session */
    uint32_t total_rx_frames;      /* +0x10 (4B): Total RX frames captured in session */
} APPLE_AUDIO_DIAG_DUPLEX_STOP_OUT, *PAPPLE_AUDIO_DIAG_DUPLEX_STOP_OUT;

#pragma pack(pop)

/* Compile-time ABI size assertions matching tools/winpe_diag/asiwin_diag_abi.h */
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

typedef struct _APPLE_AUDIO_DIAG_HDMI_HPD_IN {
    uint32_t port_index;
    uint8_t  connected;
    uint8_t  eld_len;
    uint8_t  reserved[2];
    uint8_t  eld_bytes[APPLE_HDMI_MAX_ELD_BYTES];
} APPLE_AUDIO_DIAG_HDMI_HPD_IN, *PAPPLE_AUDIO_DIAG_HDMI_HPD_IN;

typedef struct _APPLE_AUDIO_DIAG_HDMI_HPD_OUT {
    int32_t  status;
    uint8_t  connected;
    uint8_t  max_channels;
    uint16_t sample_rate_mask;
    uint32_t jack_change_count;
    uint8_t  audio_infoframe[APPLE_HDMI_AUDIO_INFOFRAME_SZ];
} APPLE_AUDIO_DIAG_HDMI_HPD_OUT, *PAPPLE_AUDIO_DIAG_HDMI_HPD_OUT;

typedef struct _APPLE_STREAM_CONTEXT APPLE_STREAM_CONTEXT, *PAPPLE_STREAM_CONTEXT;

/* MMIO region mapping helper */
typedef struct _APPLE_MMIO_BAR {
    PVOID            Va;
    PHYSICAL_ADDRESS Pa;
    ULONG            Length;
} APPLE_MMIO_BAR, *PAPPLE_MMIO_BAR;

/* Persistent WinPE full-duplex diagnostic streaming session state (guarded by DiagMutex) */
typedef struct _APPLE_DIAG_DUPLEX_STATE {
    BOOLEAN          Active;
    ULONG            SampleRateHz;
    ULONG            Route;              /* 0 = speakers, 1 = headphone */
    ULONG            TxCluster;
    ULONG            TxAdmacCh;          /* Logical ADMAC TX ch (0=spk, 4=T8112 HP / 2=T6041 HP) */
    ULONG            TxChannels;         /* 4 on T8112, 6 on T6041, 2 on headphone */
    ULONG            RxChannels;         /* 3 on AOP DMIC, 0 if unavailable */
    int32_t          PrevDspMasterGain;

    /* 16 KiB-aligned uncached cyclic TX ring */
    PVOID               TxRawAlloc;
    SIZE_T              TxRawSize;
    MEMORY_CACHING_TYPE TxCacheType;
    PVOID               TxVa;
    PHYSICAL_ADDRESS    TxPa;
    ULONG               TxBufBytes;
    ULONG               TxPeriodBytes;
    ULONG               TxWriteOffset;
    ULONGLONG           TxWrittenTotalBytes;
    ULONGLONG           TotalTxFrames;

    /* 16 KiB-aligned uncached cyclic RX ring (admac-aop-audio 3-ch FLOAT_LE) */
    PVOID               RxRawAlloc;
    SIZE_T              RxRawSize;
    MEMORY_CACHING_TYPE RxCacheType;
    PVOID               RxVa;
    PHYSICAL_ADDRESS RxPa;
    ULONG            RxBufBytes;
    ULONG            RxPeriodBytes;
    BOOLEAN          RxActive;
    ULONGLONG        RxLastTotalBytes;
    ULONGLONG        TotalRxFrames;
} APPLE_DIAG_DUPLEX_STATE, *PAPPLE_DIAG_DUPLEX_STATE;

/* Device-level WDF context */
typedef struct _APPLE_AUDIO_DEVICE_CONTEXT {
    WDFDEVICE               Device;
    apple_audio_soc_t       SocProfile;

    /* Mapped hardware resources */
    APPLE_MMIO_BAR          AdmacBar;           /* BAR0: admac-sio (0x238200000, 0x34000) */
    APPLE_MMIO_BAR          McaBar;             /* BAR1: mca-switch clusters (0x238400000, 0x18000) */
    APPLE_MMIO_BAR          I2c1Bar;            /* BAR2: Optional direct Apple PASemi i2c1 MMIO (L-Speakers) */
    APPLE_MMIO_BAR          I2c2Bar;            /* Optional direct Apple PASemi i2c2 MMIO (CS42L84 AUX on T8132/T604x) */
    APPLE_MMIO_BAR          I2c3Bar;            /* BAR3: Optional direct Apple PASemi i2c3 MMIO (R-Speakers + CS42L84 AUX) */
    APPLE_MMIO_BAR          AopAdmacBar;        /* BAR4: admac-aop-audio (0x24A980000, 0x34000) */
    APPLE_MMIO_BAR          McaSwitchBar;       /* BAR5: mca-switch DMA/port switch (0x238300000, 0x30000) */
    APPLE_MMIO_BAR          IopAscBar;          /* Optional M4 iop-audio-controller ASC mailbox MMIO */
    PVOID                   El2CtrlVa;          /* EL2 sensor/AOP control page (0xF4008000, 0x1000) */
    BOOLEAN                 El2CtrlValid;       /* TRUE when EL2 magic 0x424C0000 verified */
    BOOLEAN                 El2AopAudioMode;    /* TRUE on M4 when EL2 +0x5C AOPAudioService owns clocks/PMGR */
    ULONG                   El2AopAudioMask;    /* Requested EL2 +0x5C bitmask [3:0] (spkr/cout/cin/hpai) */
    BOOLEAN                 iop_audio_mode;     /* TRUE on M4 iop-audio-controller (no McaBar MMIO) */
    BOOLEAN                 IopAudioReady;      /* TRUE when M4 RTKit IPC + shared ring initialized */
    BOOLEAN                 AopAdmacReady;      /* TRUE when BAR4 admac-aop-audio / leap-ns is mapped & initialized */
    BOOLEAN                 AopBasePowered;     /* TRUE while M4 admac-base-ns (0x393800000) is ungated via AOP */
    BOOLEAN                 AopMicPowered;      /* TRUE while EL2 AOP_MIC_CTRL (+0x30) / 'hpai' is active */
    BOOLEAN                 DirectI2cActive;    /* TRUE when falling back to direct PASemi I2C MMIO */
    WDFINTERRUPT            AdmacInterrupt;     /* IRQ0: admac-sio (IRQ 760) */
    WDFINTERRUPT            AopInterrupt;       /* IRQ1: admac-aop-audio (IRQ 359) */
    WDFDMAENABLER           DmaEnabler;
    ULARGE_INTEGER          I2cConnectionIds[APPLE_AUDIO_MAX_I2C_TARGETS];
    WDFIOTARGET             I2cTargets[APPLE_AUDIO_MAX_I2C_TARGETS]; /* [0]=CS42L84, [1..N]=SN012776 amps */
    BOOLEAN                 I2cTargetOpen[APPLE_AUDIO_MAX_I2C_TARGETS];
    ULONG                   I2cConnectionCount; /* Enumerated ACPI SPB I2C connections */
    ULONG                   I2cTargetCount;     /* Opened SPB I2C targets */

    /* Freestanding core driver instances */
    apple_admac_t           Admac;              /* admac-sio (speakers TX, headphone TX, headset mic RX) */
    apple_admac_t           AdmacAop;           /* admac-aop-audio (built-in 3-mic array RX0 -> hw_ch 1, irq_idx=2) */
    apple_mca_t             Mca;
    apple_iop_asc_mmio_ctx_t IopAscCtx;
    apple_audio_iop_t       IopAudio;           /* M4 iop-audio-controller RTKit/IPC client */
    PVOID                   IopRingRawAlloc;
    SIZE_T                  IopRingRawSize;
    MEMORY_CACHING_TYPE     IopRingCacheType;
    PVOID                   IopRingVa;
    PHYSICAL_ADDRESS        IopRingPa;
    apple_sn012776_array_t  SpeakerAmps;
    apple_tas5770l_array_t  Tas5770lAmps;
    apple_amp_model_t       SpeakerAmpModel;
    apple_cs42l84_t         HeadphoneCodec;
    apple_speaker_dsp_t     SpeakerDsp;
    apple_aop_beamformer_t  AopBeamformer;      /* Fixed-point Q31 3-mic delay-and-sum + NLMS */
    apple_hdmi_audio_state_t HdmiAudio;         /* HDMI/DP audio ELD & CEA-861 InfoFrame state */

    /* Active audio routing & synchronization */
    KSPIN_LOCK              HardwareLock;
    KSPIN_LOCK              SpeakerDspLock;        /* Leaf spinlock serializing SpeakerDsp + SpeakerVolMute */
    KSPIN_LOCK              HeadphoneVolLock;      /* Leaf spinlock serializing HeadphoneVolMute */
    KSPIN_LOCK              CaptureDspLock;        /* Leaf spinlock serializing AopBeamformer, CaptureVolMute & capture ring materialization */
    KMUTEX                  DiagMutex;             /* Serializes passive-level diag IOCTLs vs PnP/Power */
    KMUTEX                  CodecStateMutex;       /* Serializes PASSIVE_LEVEL CS42L84/SN012776/route sequences */
    KMUTEX                  I2cMutex;              /* Serializes direct PASemi I2C MMIO transfers */
    FAST_MUTEX              El2AopPowerLock;       /* Serializes full-duplex EL2 +0x5C El2AopAudioMask RMW */
    ULONGLONG               QpcFreq;               /* Cached KeQueryPerformanceCounter frequency (Hz) */
    ULONG                   AmpPollConsecErrors;   /* Consecutive I2C amp poll errors (>=3 trips bus loss) */
    volatile LONG           DiagActive;            /* Non-zero while diag tone/mic burst owns HW */
    volatile LONG           WatchdogEnabled;       /* 1 while one-shot safety watchdog may re-arm */
    WDFTIMER                SafetyWatchdogTimer;
    WDFWORKITEM             EmergencyMuteWorkItem;
    apple_audio_route_t     ActiveRoute;
    apple_audio_capture_route_t ActiveCaptureRoute;
    ULONG                   SampleRateHz;
    BOOLEAN                 HardwareReady;
    BOOLEAN                 SpeakerDspReady;
    BOOLEAN                 SpeakerAmpsReady;
    BOOLEAN                 HeadphoneCodecReady;
    BOOLEAN                 MutedByUser;
    LONG                    VolumeDbScaled;          /* Render ch0 volume: 1/65536 dB ACX fixed format */
    BOOLEAN                 HeadphoneMutedByUser;
    LONG                    HeadphoneVolumeDbScaled; /* 3.5mm CS42L84 headphone volume: 1/65536 dB */
    BOOLEAN                 CaptureMutedByUser;
    LONG                    CaptureVolumeDbScaled;   /* Capture volume: 1/65536 dB ACX fixed format */
    BOOLEAN                 HdmiMutedByUser;
    LONG                    HdmiVolumeDbScaled;
    apple_audio_vol_mute_state_t SpeakerVolMute;     /* Per-channel + master speaker topology state */
    apple_audio_vol_mute_state_t HeadphoneVolMute;   /* Per-channel + master headphone topology state */
    apple_audio_vol_mute_state_t CaptureVolMute;     /* Per-channel + master capture topology state */
    apple_audio_vol_mute_state_t HdmiVolMute;        /* Per-channel + master HDMI/DP audio state */
    ULONG                   SafetyIdleTickCount;     /* Throttles idle muted SN012776 I2C polling */
    volatile LONG           PendingTxIrqMask;
    volatile LONG           PendingRxIrqMask;
    volatile LONG           PendingAopRxIrqMask;
    volatile LONG64         LastTxIrqQpc;
    volatile LONG64         LastRxIrqQpc;
    volatile LONG64         LastAopRxIrqQpc;
    PAPPLE_STREAM_CONTEXT   ActiveRenderStream;
    PAPPLE_STREAM_CONTEXT   ActiveHeadphoneStream;
    PAPPLE_STREAM_CONTEXT   ActiveCaptureStream;
    APPLE_DIAG_DUPLEX_STATE Duplex;

    /* ACX circuits */
    ACXCIRCUIT              RenderCircuit;
    ACXCIRCUIT              HeadphoneCircuit;
    ACXCIRCUIT              CaptureCircuit;
    ACXCIRCUIT              HdmiCircuit;
    BOOLEAN                 RenderCircuitAdded;
    BOOLEAN                 HeadphoneCircuitAdded;
    BOOLEAN                 CaptureCircuitAdded;
    BOOLEAN                 HdmiCircuitAdded;
    ACXJACK                 SpeakerJack;
    ACXJACK                 HeadphoneJack;
    ACXJACK                 MicJack;
    ACXJACK                 HdmiJack;

    /* Live Device Parameters diagnostic telemetry counters */
    volatile LONG           TotalStreamsCreated;
    volatile LONG           TotalRtPacketsAllocated;
    volatile LONG           TotalRenderPacketsSubmitted;
    volatile LONG           TotalAdmacTx0Irqs;
    volatile LONG           TotalDpcPacketsNotified;
    volatile LONG           TotalAopRxIrqs;
    volatile LONG           TotalCaptureDpcNotified;
    volatile LONG           TotalCapturePacketsRead;
    volatile LONG           TotalCapturePacketsMaterialized;
    volatile LONG           LastCapturePeakPcm16;
    ULONG                   LastPacketSize;
    ULONG                   LastPacketCount;
    ULONG                   LastPeriodBytes;
    ULONG                   LastDmaBufBytes;
    ULONG                   LastExactMatch;
    volatile LONG           Cs42DiagDirty;      /* Non-zero when CS42L84 vol/mute changed since last telemetry publish */
} APPLE_AUDIO_DEVICE_CONTEXT, *PAPPLE_AUDIO_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_AUDIO_DEVICE_CONTEXT, AppleAudioGetDeviceContext)

/* Circuit context */
typedef struct _APPLE_CIRCUIT_CONTEXT {
    WDFDEVICE Device;
    BOOLEAN   IsRender;
    BOOLEAN   IsHeadphone;
    BOOLEAN   IsHdmi;
    ACXVOLUME VolumeElement;
    ACXMUTE   MuteElement;
} APPLE_CIRCUIT_CONTEXT, *PAPPLE_CIRCUIT_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_CIRCUIT_CONTEXT, AppleAudioGetCircuitContext)

/* Volume / Mute ACX element context */
typedef struct _APPLE_ELEMENT_CONTEXT {
    WDFDEVICE Device;
    BOOLEAN   IsRender;
    BOOLEAN   IsHeadphone;
    BOOLEAN   IsHdmi;
} APPLE_ELEMENT_CONTEXT, *PAPPLE_ELEMENT_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_ELEMENT_CONTEXT, AppleAudioGetElementContext)

/* Jack ACX element context */
typedef struct _APPLE_JACK_CONTEXT {
    WDFDEVICE Device;
    ULONG     JackKind;
} APPLE_JACK_CONTEXT, *PAPPLE_JACK_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_JACK_CONTEXT, AppleAudioGetJackContext)

/* Real-time ACX Stream context */
struct _APPLE_STREAM_CONTEXT {
    WDFDEVICE        Device;
    ACXSTREAM        Stream;
    BOOLEAN          IsRender;
    BOOLEAN          IsHeadphone;
    BOOLEAN          IsHdmi;
    BOOLEAN          IsFloat32;
    BOOLEAN          UseAopAdmac;
    BOOLEAN          UseIopAudio;
    ULONG            IopStreamId;
    ULONGLONG        IopFramesAtRunStart;
    BOOLEAN          Running;
    ULONG            SampleRateHz;
    ULONG            BitsPerSample;
    ULONG            ValidBitsPerSample;
    ULONG            HostChannels;
    ULONG            HostBlockAlign;
    ULONG            DmaChannels;
    ULONG            AdmacChannel;

    /* 16 KiB-aligned uncached cyclic DMA buffer backing ADMAC */
    WDFCOMMONBUFFER     DmaCommonBuffer;
    PVOID               DmaRawAlloc;
    SIZE_T              DmaRawSize;
    MEMORY_CACHING_TYPE DmaCacheType;
    PVOID               DmaVa;
    PHYSICAL_ADDRESS DmaPa;
    ULONG            DmaBufferBytes;
    ULONG            PeriodBytes;
    ULONG            DmaPeriodCount;
    ULONG            PacketDmaBytes;
    BOOLEAN          ExactPeriodMatch;

    /* ACX RT host-visible MDL-backed packet ring (page-aligned, ACX 1.1 compliant) */
    PMDL             HostRingMdl;
    SIZE_T           HostRingMdlBytes;
    PVOID            HostRingVa;
    ULONG            HostPacketBytes;
    ULONG            PacketCount;
    ULONGLONG        CurrentPacketIndex;
    ULONGLONG        CompletedPacketCount;
    ULONGLONG        NextCaptureReadPacket;
    ULONGLONG        LastMaterializedCapturePacket;
    BOOLEAN          HasMaterializedCapture;
    ULONGLONG        RunStartPacket;
    ULONGLONG        RunStartBytes;
    ULONGLONG        AdmacBytesAtRunStart;
    ULONGLONG        LastReportedTotalBytes;
    ULONGLONG        LastSubmittedRenderPacket;
    BOOLEAN          HasSubmittedRenderPacket;
    ULONGLONG        LastNotifiedQpc;
    ULONGLONG        CapturePacketStartQpc[64];
    BOOLEAN          HasCapturePacketStartQpc[64];
    ULONGLONG        FramesPresented;
    volatile LONG    IrqCompletions;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_STREAM_CONTEXT, AppleAudioGetStreamContext)

/* Driver & Device callbacks */
DRIVER_INITIALIZE                     DriverEntry;
EVT_WDF_DRIVER_UNLOAD                 AppleAudio_EvtDriverUnload;
EVT_WDF_DRIVER_DEVICE_ADD             AppleAudio_EvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP        AppleAudio_EvtDeviceCleanup;
EVT_WDF_DEVICE_PREPARE_HARDWARE       AppleAudio_EvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE       AppleAudio_EvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY               AppleAudio_EvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT                AppleAudio_EvtDeviceD0Exit;
EVT_WDF_INTERRUPT_ISR                 AppleAudio_EvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC                 AppleAudio_EvtInterruptDpc;
EVT_WDF_INTERRUPT_ISR                 AppleAudio_EvtAopInterruptIsr;
EVT_WDF_INTERRUPT_DPC                 AppleAudio_EvtAopInterruptDpc;
EVT_WDF_TIMER                         AppleAudio_EvtSafetyTimer;
EVT_WDF_WORKITEM                      AppleAudio_EvtEmergencyMuteWorkItem;

/* ACX Circuit & Stream builders */
NTSTATUS AppleAudio_CreateRenderCircuit(_In_ WDFDEVICE Device, _Out_ ACXCIRCUIT *CircuitOut);
NTSTATUS AppleAudio_CreateHeadphoneCircuit(_In_ WDFDEVICE Device, _Out_ ACXCIRCUIT *CircuitOut);
NTSTATUS AppleAudio_CreateCaptureCircuit(_In_ WDFDEVICE Device, _Out_ ACXCIRCUIT *CircuitOut);
NTSTATUS AppleAudio_CreateHdmiCircuit(_In_ WDFDEVICE Device, _Out_ ACXCIRCUIT *CircuitOut);

/* HDMI / DisplayPort ELD & HPD jack-state notification bridge (paired with M8d DCP) */
VOID AppleAudio_UpdateHdmiAudioPresence(_In_ PAPPLE_AUDIO_DEVICE_CONTEXT DevCtx,
                                        _In_ ULONG PortIndex,
                                        _In_ BOOLEAN Connected,
                                        _In_reads_opt_(EldLen) const UCHAR *Eld,
                                        _In_ ULONG EldLen);

#endif /* APPLE_AUDIO_ACX_H_ */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple Silicon Multi-Transport Input Driver — Windows 11 ARM64 KMDF + VHF Shell
 *
 * Matches:
 *   - ACPI\APPL0001 : Apple SPI-HID (M1/M2 MacBooks via spi3)
 *   - ACPI\APPL0004 : Apple DockChannel MTP + RTKit (M2 Pro/Max, M3, M4 Max T6041)
 */

#ifndef APPLE_INPUT_KMDF_H_
#define APPLE_INPUT_KMDF_H_

#include <ntddk.h>
#include <wdf.h>
#include <hidport.h>
#include <vhf.h>

#include "asi_input_transport.h"
#include "asi_spi_hid.h"
#include "asi_dockchannel_mtp.h"
#include "asi_hid_ptp.h"
#include "asi_actuator_accel.h"

#define ASI_KMDF_POOL_TAG            'pIsA'
#define ASI_KMDF_MAX_MMIO_REGIONS    6u

#define ASI_PTP_VENDOR_ID            0x05ACu
#define ASI_PTP_PRODUCT_ID_SPI       0x0340u
#define ASI_PTP_PRODUCT_ID_MTP       0x0342u
#define ASI_PTP_VERSION_NUMBER       0x0100u

/* EL2 Hypervisor Sensor & Backlight MMIO Page (0xF4008000: BLKB + ALS + Hinge) */
#define APPLE_EL2_SENSOR_MMIO_PA          0xF4008000ULL
#define APPLE_EL2_SENSOR_MMIO_SIZE        0x1000u
#define APPLE_EL2_SENSOR_OFF_KBD_BL       0x04u /* R/W: 0..255 keyboard backlight PWM */
#define APPLE_EL2_SENSOR_OFF_ALS_LUX      0x08u
#define APPLE_EL2_SENSOR_OFF_MAGIC_CAPS   0x0Cu
#define APPLE_EL2_SENSOR_OFF_HINGE_DDEG   0x14u
#define APPLE_EL2_SENSOR_MAGIC_MASK       0xFFFF0000u
#define APPLE_EL2_SENSOR_MAGIC_VAL        0x424C0000u

typedef struct _ASI_MMIO_REGION {
    PHYSICAL_ADDRESS PhysBase;
    ULONG            Length;
    PVOID            VirtBase;
} ASI_MMIO_REGION, *PASI_MMIO_REGION;

typedef struct _ASI_DEVICE_CONTEXT {
    WDFDEVICE               Device;
    WDFINTERRUPT            Interrupt;
    WDFWAITLOCK             TransportLock;
    WDFWORKITEM             SpiIrqWorkItem;
    WDFWORKITEM             DiagRegWorkItem;
    WDFTIMER                PollTimer;
    KSPIN_LOCK              DcLock;
    KSPIN_LOCK              DcTxLock;
    KSPIN_LOCK              PtpFeatureLock;
    KSPIN_LOCK              KbdLedLock;
    KSPIN_LOCK              SensorLock;
    KSPIN_LOCK              ActuatorLock;
    KSPIN_LOCK              MotionLock;

    /* Detected hardware transport */
    asi_transport_kind_t    TransportKind;
    asi_transport_t         Transport;
    asi_spi_hid_t           SpiImpl;
    asi_dockchannel_mtp_t   DcMtpImpl;

    /* Mapped MMIO apertures from ACPI _CRS */
    ULONG                   MmioCount;
    ASI_MMIO_REGION         Mmio[ASI_KMDF_MAX_MMIO_REGIONS];

    /* Virtual HID Framework (VHF) child handles (each gets an isolated PDO) */
    VHFHANDLE               KeyboardVhf;
    VHFHANDLE               TrackpadVhf;
    VHFHANDLE               MouseVhf;
    VHFHANDLE               SensorVhf;
    VHFHANDLE               ActuatorVhf;
    VHFHANDLE               MotionVhf;
    BOOLEAN                 KeyboardRunning;
    BOOLEAN                 TrackpadRunning;
    BOOLEAN                 MouseRunning;
    BOOLEAN                 SensorRunning;
    BOOLEAN                 ActuatorRunning;
    BOOLEAN                 MotionRunning;
    BOOLEAN                 ActuatorTxEnabled;
    UCHAR                   DcActuatorIface;
    UCHAR                   DcActuatorTxSeq;
    UCHAR                   ActuatorPad;
    BOOLEAN                 IoActive;
    BOOLEAN                 DcPollActive;
    BOOLEAN                 IrqEnabled;
    BOOLEAN                 HasHwInterrupt;
    BOOLEAN                 TransportInitialized;
    BOOLEAN                 PostWakeRxSeen;
    BOOLEAN                 KbdResyncPending;
    BOOLEAN                 GlobeTapReleasePending;
    UCHAR                   KbdPendingReport[ASI_KBD_HID_REPORT_SIZE];
    UCHAR                   GlobeTapReleaseReport[ASI_KBD_HID_REPORT_SIZE];
    ULONGLONG               GlobeTapReleaseDeadlineMs;
    LONG                    PendingKbdBlDelta;
    ULONG                   SpiConsecErrors;
    ULONG                   SavedKbdBacklight;
    BOOLEAN                 SavedKbdBacklightValid;

    /* Real Apple DockChannel-HID streaming RX reassembler (M2/M3/M4 MTP) */
    asi_real_dchid_rx_t     DcRxStream;
    BOOLEAN                 TrackpadDimsFromD9;
    BOOLEAN                 D9DeferredSent;
    BOOLEAN                 TpObsValid;
    BOOLEAN                 TpDiagDirty;
    asi_d9_calib_state_t    D9Calib;
    char                    TrackpadBoardId[32];
    int32_t                 TpObsMinX;
    int32_t                 TpObsMaxX;
    int32_t                 TpObsMinY;
    int32_t                 TpObsMaxY;
    ULONGLONG               TpDiagLastPublishMs;
    ULONG                   DcPacketsRx;
    ULONG                   DcKbdReports;
    ULONG                   DcMouseReports;
    ULONG                   DcPtpReports;
    ULONG                   DcKbd01Count;
    ULONG                   DcKbd52Count;
    ULONG                   DcKbdOtherCount;
    NTSTATUS                LastKbdVhfStatus;
    ULONG                   KbdWriteReportCount;
    ULONG                   DcLedTxCount;
    ULONG                   LastKbdWriteLen;
    ULONG                   LastKbdSubLen;
    UCHAR                   LastKbdRaw[16];
    BOOLEAN                 LedTxEnabled;
    BOOLEAN                 HwLedKnown;
    UCHAR                   HwLedState;
    UCHAR                   DcKbdIface;
    UCHAR                   DcKbdTxSeq;
    BOOLEAN                 DcLedAckPending;
    UCHAR                   DcLedAckSeq;
    UCHAR                   DcLedPendingMask;
    BOOLEAN                 DcLedStubActive;
    BOOLEAN                 AllowD9Query;
    BOOLEAN                 DisableLedTx;
    UCHAR                   DcTxFlagsPad[2];
    ULONGLONG               DcLedAckDeadlineMs;
    ULONGLONG               DcLedRetryAfterMs;
    ULONG                   DcLedConsecErrors;
    ULONG                   DcLedAckTimeouts;
    ULONG                   InputCapsLedWrites;
    ULONG                   InputCapsLedState;
    ULONG                   InputCapsLedErrors;
    ULONG                   DcLedAckCount;
    ULONG                   DcLedLastRetcode;
    ULONG                   InputFnMode;
    ULONG                   InputGlobeLayoutSwitch;
    ULONG                   InputFnToggleCount;
    ULONG                   InputGlobeTapCount;
    BOOLEAN                 PendingPersistFnMode;
    UCHAR                   FnDiagPad[3];
    BOOLEAN                 Mtp75Seen;
    uint16_t                LastPtpScanTime;
    bool                    HavePtpScanTime;

    /* Live Apple MTP (0x75) trackpad telemetry & gesture/ballistics state */
    BOOLEAN                 TpHavePrev;
    SHORT                   TpPrevX;
    SHORT                   TpPrevY;
    UCHAR                   TpPrevButtons;
    UCHAR                   TpPad[3];
    asi_mtp75_state_t       Mtp75State;
    ULONGLONG               LastActivityMs;

    /* Shared HID / PTP state */
    asi_kbd_state_t         KbdState;
    asi_trackpad_dims_t     TrackpadDims;
    asi_trackpad_axes_t     TrackpadAxes;
    asi_mt_tracker_t        MtTracker;
    asi_ptp_feature_state_t PtpFeatures;
    BOOLEAN                 ContactsActive;
    BOOLEAN                 NeutralRequired;
    uint8_t                 PtpDescriptor[ASI_PTP_DESCRIPTOR_SIZE];
    LARGE_INTEGER           StartQpc;
    LARGE_INTEGER           QpcFreq;

    /* EL2 Sensor/BL MMIO (0xF4008000) & Standalone HID Sensor VHF state */
    PVOID                   SensorMmioVa;
    BOOLEAN                 SensorMmioValid;
    BOOLEAN                 SensorsEnabled;
    uint32_t                ActiveSensorMask;
    asi_sensor_state_t      SensorState;
    ULONGLONG               AlsLastPollMs;
    ULONGLONG               HingeLastPollMs;
    ULONG                   SensorAlsReports;
    ULONG                   SensorHingeReports;
    ULONG                   DcActuatorReports;
    ULONG                   DcAccelReports;

    /* Force Touch / Taptic Engine Actuator & Accel/Gyro Motion State */
    asi_actuator_state_t    ActuatorState;
    asi_motion_state_t      MotionState;
    uint32_t                ActiveMotionMask;
    BOOLEAN                 SpuAlsValid;
    BOOLEAN                 SpuLidValid;
    BOOLEAN                 SpuLidClosed;
    BOOLEAN                 PreferNativeSensors;
    uint32_t                SpuAlsLux;

    /* Scratch RX buffer (guarded by TransportLock at PASSIVE_LEVEL) */
    asi_rx_event_t          RxScratch;
} ASI_DEVICE_CONTEXT, *PASI_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ASI_DEVICE_CONTEXT, AsiGetDeviceContext)

/* WDF entry points & callbacks */
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD                 AsiEvtDriverDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE           AsiEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE           AsiEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY                   AsiEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED AsiEvtDeviceD0EntryPostIrq;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED  AsiEvtDeviceD0ExitPreIrq;
EVT_WDF_DEVICE_D0_EXIT                    AsiEvtDeviceD0Exit;
EVT_WDF_INTERRUPT_ISR                     AsiEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC                     AsiEvtInterruptDpc;
EVT_WDF_WORKITEM                          AsiEvtSpiIrqWorkItem;
EVT_WDF_WORKITEM                          AsiEvtDiagRegWorkItem;
EVT_WDF_TIMER                             AsiEvtPollTimer;

/* VHF async feature & report callbacks */
EVT_VHF_ASYNC_OPERATION                   AsiPtpVhfGetFeature;
EVT_VHF_ASYNC_OPERATION                   AsiPtpVhfSetFeature;
EVT_VHF_ASYNC_OPERATION                   AsiKbdVhfWriteReport;
EVT_VHF_ASYNC_OPERATION                   AsiSensorVhfGetFeature;
EVT_VHF_ASYNC_OPERATION                   AsiSensorVhfSetFeature;
EVT_VHF_ASYNC_OPERATION                   AsiSensorVhfGetInputReport;
EVT_VHF_ASYNC_OPERATION                   AsiActuatorVhfWriteReport;
EVT_VHF_ASYNC_OPERATION                   AsiActuatorVhfGetFeature;
EVT_VHF_ASYNC_OPERATION                   AsiActuatorVhfSetFeature;
EVT_VHF_ASYNC_OPERATION                   AsiActuatorVhfGetInputReport;
EVT_VHF_ASYNC_OPERATION                   AsiMotionVhfGetFeature;
EVT_VHF_ASYNC_OPERATION                   AsiMotionVhfSetFeature;
EVT_VHF_ASYNC_OPERATION                   AsiMotionVhfGetInputReport;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL        AsiEvtIoDeviceControl;

#endif /* APPLE_INPUT_KMDF_H_ */

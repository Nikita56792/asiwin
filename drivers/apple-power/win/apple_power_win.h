/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * ApplePower — Windows 11 ARM64 Power, DVFS PEP, SMC Battery/Thermal/Fans,
 * and CD3217/ACE USB-C PD (UcmTcpciCx) Driver Suite
 *
 * ACPI Device Matches:
 *   - ACPI\APPL0006 : Apple Silicon PoFx PEP & Cluster DVFS Controller
 *   - ACPI\APPL0007 : Apple Silicon SMC Battery, Thermal Zone, Lid & Dual-Fan Controller
 *   - ACPI\APPL0008 : Apple Silicon CD3217/ACE USB-C PD Controller (UcmTcpciCx)
 *   - ACPI\APPL000C : Apple Silicon ATC-PHY USB-C Crossbar & DP 1.4 Alt-Mode Controller
 */

#ifndef APPLE_POWER_WIN_H_
#define APPLE_POWER_WIN_H_

#include <ntddk.h>
#include <wdf.h>
#include <pepfx.h>
#include <batclass.h>
#include <spb.h>
#include <ucmtcpcicx.h>

#include "apple_dvfs_pep.h"
#include "apple_smc_core.h"
#include "apple_sleep_core.h"
#include "apple_atc_phy.h"
#include "apple_ucm_pd.h"
#include "apple_spmi_ace3.h"
#include "apple_power_ioctl.h"
#include "asiwin_vlink_ioctl.h"

#define APPLE_POWER_POOL_TAG            'rwPA'
#define APPLE_POWER_MAX_MMIO_REGIONS    8u

#define APPLE_HID_PEP                   L"ACPI\\APPL0006"
#define APPLE_HID_SMC                   L"ACPI\\APPL0007"
#define APPLE_HID_UCM_PD                L"ACPI\\APPL0008"
#define APPLE_HID_ATC_PHY               L"ACPI\\APPL000C"

/* ==========================================================================
 * User-Mode IOCTL Contract for SMC0 (ACPI\APPL0007)
 * Device Interface GUID: {7A4E9C21-B804-4F62-9D1A-5E3C2026A007}
 * Symbolic Link:         \\.\ApplePowerSMC
 * ========================================================================== */
#define FILE_DEVICE_APPLE_POWER             0x8000u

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

#define APPLE_POWER_BL_FLAG_AUTO_ENABLED    0x00000001u
#define APPLE_POWER_BL_FLAG_LID_SUSPENDED   0x00000002u
#define APPLE_POWER_BL_FLAG_HW_SUPPORTED    0x00000004u

typedef struct _APPLE_POWER_BACKLIGHT_STATE {
    uint32_t Level;              /* Current keyboard backlight level (0..255) */
    uint32_t SavedLevel;         /* Saved brightness while lid closed / suspended (0..255) */
    uint32_t RecommendedAutoLvl; /* Auto-backlight level from current ALS lux (0..255) */
    uint32_t Flags;              /* Bitmask of APPLE_POWER_BL_FLAG_* */
} APPLE_POWER_BACKLIGHT_STATE, *PAPPLE_POWER_BACKLIGHT_STATE;

#define APPLE_POWER_BL_SET_FLAG_AUTO_FROM_ALS 0x00000001u
#define APPLE_POWER_BL_SET_FLAG_ENABLE_AUTO   0x00000002u
#define APPLE_POWER_BL_SET_FLAG_DISABLE_AUTO  0x00000004u

typedef struct _APPLE_POWER_BACKLIGHT_SET_REQUEST {
    uint32_t Level;              /* Requested keyboard backlight level (0..255) */
    uint32_t FadeMs;             /* Smooth fade duration in ms (0..65535) */
    uint32_t Flags;              /* Bitmask of APPLE_POWER_BL_SET_FLAG_* */
} APPLE_POWER_BACKLIGHT_SET_REQUEST, *PAPPLE_POWER_BACKLIGHT_SET_REQUEST;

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
    uint32_t Version;            /* APPLE_POWER_TELEM_VERSION (1) */
    uint32_t Flags;              /* Bitmask of APPLE_POWER_TELEM_FLAG_* */

    /* Battery telemetry */
    uint32_t BatteryPowerState;  /* APPLE_BATT_* bitmask */
    uint32_t BatterySocPct;      /* 0..100 */
    uint32_t BatteryVoltageMv;
    int32_t  BatteryCurrentMa;
    int32_t  BatteryRateMw;
    uint32_t BatteryCycleCount;

    /* Thermal & fan telemetry */
    int32_t  CpuTempDeciC;       /* Tenths of C */
    int32_t  GpuTempDeciC;       /* Tenths of C */
    int32_t  BatteryTempDeciC;   /* Tenths of C */
    int32_t  PeakTempDeciC;      /* Tenths of C */
    uint32_t FanCount;
    uint32_t Fan0ActualRpm;
    uint32_t Fan1ActualRpm;
    uint32_t DvfsCeilingPct;

    /* Laptop ergonomics: Keyboard Backlight & Ambient Light Sensor */
    uint32_t KbdBacklightLevel;  /* 0..255 */
    uint32_t AlsLux;             /* Ambient light in lux */
    uint32_t AutoKbdLevel;       /* Recommended keyboard backlight from ALS curve (0..255) */
} APPLE_POWER_TELEMETRY, *PAPPLE_POWER_TELEMETRY;

/* ==========================================================================
 * Modern Standby (S0ix / DRIPS) & Lid-Closed Sleep IOCTL Contract
 * ========================================================================== */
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
    uint32_t Version;                /* APPLE_POWER_SLEEP_STATE_VERSION (1) */
    uint32_t State;                  /* apple_sleep_state_t (0..4) */
    uint32_t StandbyLevel;           /* APPLE_SLEEP_LEVEL_* (0..3) */
    uint32_t Flags;                  /* Bitmask of APPLE_POWER_SLEEP_FLAG_* */
    uint32_t El2Caps;                /* APPLE_SLEEP_CAP_* bitmask from EL2 GET_CAPS */
    uint32_t PolicyFlags;            /* Active APPLE_SLEEP_POLICY_* */
    uint32_t WakeMask;               /* Active APPLE_SLEEP_WAKE_* */
    uint32_t LastWakeReason;         /* APPLE_SLEEP_WAKE_* of most recent wake */
    uint32_t DripsEnterCount;        /* Count of STANDBY_DRIPS entries */
    uint32_t LightStandbyCount;      /* Count of STANDBY_LIGHT entries */
    uint32_t LidCloseCount;          /* Count of debounced lid-close edges */
    uint32_t LidOpenCount;           /* Count of debounced lid-open edges */
    uint32_t EntryBattMah;           /* Battery mAh at start of current/last standby */
    uint32_t ExitBattMah;            /* Battery mAh at end of last standby */
    uint32_t StandbyAvgMw;           /* Average discharge power during last standby (mW) */
    uint32_t ActiveAvgMw;            /* Smoothed active discharge power (mW) */
    uint64_t StandbyDurationMs;      /* Duration of last standby (ms) */
    uint64_t TotalStandbyMs;         /* Cumulative standby duration (ms) */
    uint64_t LastEl2ResidencyUs;     /* EL2 deep-idle residency of last standby (us) */
    uint64_t TotalEl2ResidencyUs;    /* Cumulative EL2 deep-idle residency (us) */
} APPLE_POWER_SLEEP_STATE, *PAPPLE_POWER_SLEEP_STATE;

C_ASSERT(sizeof(APPLE_POWER_SLEEP_STATE) == 96u);

#define APPLE_POWER_SLEEP_POLICY_OP_UPDATE      0u
#define APPLE_POWER_SLEEP_POLICY_OP_RESET       1u
#define APPLE_POWER_SLEEP_POLICY_OP_FORCE_WAKE  2u

typedef struct _APPLE_POWER_SLEEP_POLICY_REQUEST {
    uint32_t Operation;              /* APPLE_POWER_SLEEP_POLICY_OP_* */
    uint32_t PolicyFlags;            /* Bitmask of APPLE_SLEEP_POLICY_* */
    uint32_t WakeMask;               /* Bitmask of APPLE_SLEEP_WAKE_* */
    uint32_t LidDebounceMs;          /* Polled MSLD debounce window (0..5000 ms) */
    uint16_t SleepFadeMs;            /* Keyboard backlight fade-off duration (ms) */
    uint16_t WakeFadeMs;             /* Keyboard backlight fade-on duration (ms) */
    uint32_t Reserved;               /* Reserved, must be 0 */
} APPLE_POWER_SLEEP_POLICY_REQUEST, *PAPPLE_POWER_SLEEP_POLICY_REQUEST;

C_ASSERT(sizeof(APPLE_POWER_SLEEP_POLICY_REQUEST) == 24u);

typedef enum _APPLE_POWER_DEV_ROLE {
    ApplePowerRoleUnknown = 0,
    ApplePowerRolePep,
    ApplePowerRoleSmcBatt,
    ApplePowerRoleUcmPd,
    ApplePowerRoleAtcPhy
} APPLE_POWER_DEV_ROLE;

typedef struct _APPLE_MMIO_REGION {
    PHYSICAL_ADDRESS PhysBase;
    ULONG            Length;
    PVOID            VirtBase;
} APPLE_MMIO_REGION, *PAPPLE_MMIO_REGION;

/* Cross-module device add entry points dispatched from DriverEntry/EvtDeviceAdd */
NTSTATUS ApplePepDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit);
NTSTATUS AppleSmcBattDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit);
NTSTATUS AppleUcmPdDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit);
NTSTATUS AppleAtcPhyDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit);

/*
 * Cross-module DisplayPort 1.4 Alt-Mode status query (UCM0 / ATC0 -> SMC0 / AppleAgx).
 */
NTSTATUS AppleUcmQueryDpAltModeStatus(_In_  uint32_t                         PortIndex,
                                      _Out_ apple_power_dp_altmode_status_t *OutStatus);

/*
 * Cross-module USB-C hot-plug control-plane hooks (UCM0 -> \\.\AsiWinLink).
 */
VOID     AppleUcmDriverInit(_In_ WDFDRIVER Driver);
VOID     AppleUcmGetUsbHotplugInfo(_Out_ ASIWIN_USB_HOTPLUG_INFO *OutInfo);
uint32_t AppleUcmAckUsbRecycle(_In_ uint32_t PortIdx);
uint32_t AppleUcmGetUsbRecycleCount(_In_ uint32_t PortIdx);

/*
 * Thermal & Modern Standby -> PEP coordination hooks:
 * Called by apple_smc_batt.c for thermal guardrails and Modern Standby P1 floor clamp.
 */
VOID ApplePepApplyGlobalThermalCeiling(_In_ uint32_t CeilingPct);
VOID ApplePepApplyThermalTemp(_In_ int32_t PeakDeciC,
                              _In_ BOOLEAN SensorFailed,
                              _In_ uint32_t FanCtrlCeilingPct);
VOID ApplePepSetStandbyFloor(_In_ BOOLEAN ClampFloor);

/*
 * PEP -> SMC Modern Standby low-power epoch bridge (asynchronous work item).
 */
VOID AppleSmcNotifyLowPowerEpoch(_In_ BOOLEAN EnteringLowPower);

/*
 * ARM64 SMCCC64 4-argument EL2 HVC leaf helper (asiwin_vlink_hvc.asm).
 */
uint64_t ApplePowerHvcCall4(_In_ uint64_t Fid,
                            _In_ uint64_t Arg1,
                            _In_ uint64_t Arg2,
                            _In_ uint64_t Arg3);

/*
 * Wave 1 \\.\AsiWinLink EL2 VLink Kernel Conduit lifecycle hooks (asiwin_vlink.c).
 */
NTSTATUS AsiWinVlinkDriverInit(_In_ WDFDRIVER Driver);
VOID     AsiWinVlinkOnPnpDeviceCreated(_In_ WDFDRIVER Driver);
VOID     AsiWinVlinkOnPnpDeviceCleanup(_In_ WDFOBJECT DeviceObject);
VOID     AsiWinVlinkDestroyControlDevice(void);

#endif /* APPLE_POWER_WIN_H_ */

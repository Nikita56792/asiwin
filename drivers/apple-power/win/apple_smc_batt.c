/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * ApplePower — Windows 11 ARM64 SMC Battery Miniclass, Thermal Zone, Lid Switch,
 * & Dual-Fan PID KMDF Driver Shell
 *
 * Matches: ACPI\APPL0007
 * Hardware:
 *   - T8112 (M2 Air): SMC ASC 0x23E400000 (0x6C000), Mbox +0x8000, SRAM 0x23E050000 (0x4000)
 *   - T6041 (M4 Max): SMC ASC 0x50C600000 (0x88000), Mbox +0x8000, SRAM 0x50C050000 (0x4000)
 *   - RTKit Endpoint: 0x20 (warm-attaches to already-running m1n1 SMC RTKit; NEVER resets ASC!)
 *
 * Supports both active-cooled dual-fan MacBook Pro (FNum > 0, fail-safe max-RPM override
 * on sensor loss or >= 95 C, auto-fan restore on unload/D0Exit) and fanless M2 Air
 * (FNum == 0, zero fan writes, thermal throttling via ApplePepApplyGlobalThermalCeiling).
 */

#include "apple_power_win.h"
#include <initguid.h>
#include <poclass.h>

/* {7A4E9C21-B804-4F62-9D1A-5E3C2026A007} */
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_POWER_SMC,
            0x7a4e9c21, 0xb804, 0x4f62,
            0x9d, 0x1a, 0x5e, 0x3c, 0x20, 0x26, 0xa0, 0x07);

/*
 * Explicit local GUID definitions for PoRegisterPowerSettingCallback so we
 * never depend on wdmguid.lib or SDK-version-gated ntpoapi.h declarations:
 *   - GUID_LOW_POWER_EPOCH:          {E1233993-E566-4F43-9EF8-FCC730DFF69B}
 *   - GUID_CONSOLE_DISPLAY_STATE:    {6FE69556-704A-47A0-8F24-C28D936FDA47}
 *   - GUID_LIDSWITCH_STATE_CHANGE:   {BA3E0F4D-B817-4094-A2D1-D56379E6A0F3}
 */
static const GUID APPLE_GUID_LOW_POWER_EPOCH = {
    0xe1233993u, 0xe566u, 0x4f43u,
    { 0x9eu, 0xf8u, 0xfcu, 0xc7u, 0x30u, 0xdfu, 0xf6u, 0x9bu }
};

static const GUID APPLE_GUID_CONSOLE_DISPLAY_STATE = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static const GUID APPLE_GUID_LIDSWITCH_STATE_CHANGE = {
    0xba3e0f4du, 0xb817u, 0x4094u,
    { 0xa2u, 0xd1u, 0xd5u, 0x63u, 0x79u, 0xe6u, 0xa0u, 0xf3u }
};

/* Apple ASC v4/v6 Mailbox register offsets relative to MailboxBase */
#define APPLE_ASC_MBOX_A2I_CTRL     0x110u
#define APPLE_ASC_MBOX_I2A_CTRL     0x114u
#define APPLE_ASC_MBOX_A2I_SEND0    0x800u
#define APPLE_ASC_MBOX_A2I_SEND1    0x808u
#define APPLE_ASC_MBOX_I2A_RECV0    0x830u
#define APPLE_ASC_MBOX_I2A_RECV1    0x838u
#define APPLE_ASC_MBOX_MIN_LENGTH   0x840u
#define APPLE_ASC_MBOX_EMPTY        (1u << 17)
#define APPLE_ASC_MBOX_FULL         (1u << 16)

/* Bounded mailbox polling limits (never infinite spin in kernel mode) */
#define APPLE_SMC_SEND_FAST_POLLS   10u   /*   10 * 10 us = 100 us fast spin, then yield */
#define APPLE_SMC_SEND_MAX_YIELDS   25u   /*   25 *  1 ms =  25 ms max total */
#define APPLE_SMC_RECV_FAST_POLLS   8u    /*    8 * 10 us =  80 us fast spin, then event wait */
#define APPLE_SMC_RECV_WAIT_100NS           (-10000LL) /* 1 ms relative event/sleep timeout */
#define APPLE_SMC_PWRBTN_POLL_PERIOD_MS     250u       /* 250 ms live bHLD edge poll cadence */
#define APPLE_SMC_POWER_REFRESH_FOLLOWUP_MS 250u       /* 250 ms USB-C PD AC-settle follow-up */
#define APPLE_SMC_THERM_IOCTL_FRESH_MS      900u       /* Reuse recent 1 s EMA filter on IOCTL bursts */
#define APPLE_SMC_SUBTICKS_PER_SEC          4u         /* 4 * 250 ms = 1000 ms thermal/battery tick */
#define APPLE_SMC_THERMAL_PERIOD_MS         1000u
#define APPLE_SMC_STANDBY_THERMAL_PERIOD_MS 10000u     /* 10 s low-wakeup cadence during DRIPS */
#define APPLE_SMC_DEFAULT_SRAM_SIZE        0x4000u
#define APPLE_EL2_BL_MMIO_PA        0xF4008000ULL
#define APPLE_EL2_BL_MMIO_SIZE      0x1000u
#define APPLE_EL2_BL_OFF_DISPLAY    0x00u
#define APPLE_EL2_BL_OFF_KBD        0x04u
#define APPLE_EL2_BL_OFF_ALS_LUX    0x08u
#define APPLE_EL2_BL_OFF_CAPS       0x0Cu
#define APPLE_EL2_BL_OFF_LID_CLOSED 0x10u
#define APPLE_EL2_BL_OFF_CPU_TEMP     0x18u
#define APPLE_EL2_BL_OFF_GPU_TEMP     0x1Cu
#define APPLE_EL2_BL_OFF_BATT_TEMP    0x20u
#define APPLE_EL2_BL_OFF_AC_ONLINE    0x24u
#define APPLE_EL2_BL_OFF_SMC_SHMEM_LO 0x38u
#define APPLE_EL2_BL_OFF_SMC_SHMEM_HI 0x3Cu
#define APPLE_EL2_BL_MAGIC_MASK       0xFFFF0000u
#define APPLE_EL2_BL_MAGIC_VAL        0x424C0000u
#define APPLE_EL2_BL_CAP_KBD_FPWM1    (1u << 1)
#define APPLE_EL2_BL_CAP_ALS_LIVE     (1u << 2)
#define APPLE_EL2_BL_CAP_THERM_LIVE   (1u << 5)
#define APPLE_EL2_BL_CAP_LID_LIVE     (1u << 6)
#define APPLE_EL2_TEMP_DK_MIN         2732u
#define APPLE_EL2_TEMP_DK_MAX         4032u
#define APPLE_SMC_RX_RING_CAP         32u

typedef struct _APPLE_SMC_RX_ENTRY {
    uint8_t  Endpoint;
    uint64_t Msg;
} APPLE_SMC_RX_ENTRY;

typedef struct _APPLE_SMC_BATT_CONTEXT {
    WDFDEVICE                Device;
    WDFWAITLOCK              SmcLock;
    EX_RUNDOWN_REF           BattClassRundown;
    WDFTIMER                 ThermalTimer;
    WDFTIMER                 PowerRefreshTimer;
    WDFINTERRUPT             Interrupt;
    WDFWORKITEM              IrqWorkItem;
    KEVENT                   RxEvent;
    uint32_t                 LastIrqNotification;
    volatile LONG            IrqNotificationCount;
    BOOLEAN                  InterruptEnabled;
    BOOLEAN                  PendingSysMsg;
    APPLE_SMC_RX_ENTRY       RxRing[APPLE_SMC_RX_RING_CAP];
    ULONG                    RxRingHead;
    ULONG                    RxRingTail;
    ULONG                    RxRingCount;
    uint32_t                 AsyncNoteRing[APPLE_SMC_RX_RING_CAP];
    ULONG                    AsyncNoteHead;
    ULONG                    AsyncNoteTail;
    ULONG                    AsyncNoteCount;

    /* Mapped MMIO: [0]=ASC or Mailbox, [1]=optional SMC SRAM shmem window */
    ULONG                    MmioCount;
    APPLE_MMIO_REGION        Mmio[APPLE_POWER_MAX_MMIO_REGIONS];
    PVOID                    MailboxBase;
    ULONG                    MailboxLength;
    PVOID                    SramBase;
    uint64_t                 SramPhysBase;
    ULONG                    SramLength;
    BOOLEAN                  DynamicSramMapped;
    PVOID                    BlMmioBase;        /* EL2 virtual Backlight/FPWM1/ALS/Telemetry page @ 0xF4008000 */
    BOOLEAN                  BlMmioValid;
    BOOLEAN                  BlHasFpwm1;        /* EL2 SCAP bit 1 (APPLE_EL2_BL_CAP_KBD_FPWM1): prefer 0xF4008004 */
    BOOLEAN                  El2AcSynced;       /* TRUE after first EL2 0xF4008024 AC_ONLINE sync */
    BOOLEAN                  SmcReady;          /* SMC RTKit mailbox + SRAM shmem verified live */
    BOOLEAN                  FanCtrlReady;      /* apple_fan_ctrl_init succeeded on live SMC */
    BOOLEAN                  HardwareReady;     /* SmcReady || BlMmioValid */
    volatile LONG            InD0;

    /* Portable freestanding SMC + Fan PID state */
    apple_smc_dev_t             Smc;
    apple_fan_ctrl_t            FanCtrl;
    apple_thermal_acpi_filter_t AcpiThermFilter;
    uint64_t                    LastAcpiThermUpdateMs;
    apple_battery_status_t      LastBatt;
    apple_thermal_snapshot_t    LastTherm;
    BOOLEAN                  LidClosed;
    uint32_t                 LastAlsLux;
    BOOLEAN                  AlsValid;
    BOOLEAN                  AutoBacklightEnabled;
    apple_kbd_auto_bl_t      KbdAutoBl;
    uint32_t                 LastWrittenKbdBl;

    /* Touch ID mechanical power button (0x720106xx + bHLD -> EL2 OP 5 PWRB) */
    apple_smc_pwrbtn_t       PwrBtn;
    volatile LONG            PendingTouchIdPress;
    volatile LONG            PendingTouchIdRelease;
    volatile LONG            LastAsyncTouchIdState;
    ULONG                    PollSubtick;

    /* Battery 80% Charge Limit (CH0C) & MagSafe 3 LED (ACLC) */
    apple_charge_limit_t     ChargeLimit;

    /* Windows Battery Miniclass state */
    PVOID                    BattClassHandle;
    ULONG                    BatteryTag;
    BATTERY_NOTIFY           NotifySettings;
    BOOLEAN                  NotifyEnabled;
    BOOLEAN                  BattCacheValid;
    BOOLEAN                  ThermCacheValid;
    volatile LONG            PendingBattNotify;
    volatile LONG            PendingPowerRefresh;
    volatile LONG            PowerRefreshAllowFollowup;

    /* Modern Standby (S0ix / DRIPS) & Lid-Closed Sleep Engine */
    apple_sleep_engine_t     SleepEngine;
    PVOID                    PowerCbLowPowerEpoch;
    PVOID                    PowerCbDisplayState;
    PVOID                    PowerCbLidSwitch;
    WDFWORKITEM              SleepEpochWorkItem;
    volatile LONG            PendingLowPowerEpoch; /* -1=none, 0=exit, 1=enter */
    volatile LONG            PendingLidNoteCode;   /* 0=none, else 0x7203xxxx / 0x720100xx */
    BOOLEAN                  SleepRegPublished;
    uint32_t                 LastRegSleepState;
    uint32_t                 LastRegDripsCount;
    uint32_t                 LastRegLidCloseCount;
    uint32_t                 LastRegWakeReason;
    uint32_t                 LastRegAvgMw;
    uint32_t                 LastRegEl2Caps;
} APPLE_SMC_BATT_CONTEXT, *PAPPLE_SMC_BATT_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SMC_BATT_CONTEXT, AppleSmcGetContext)

static PAPPLE_SMC_BATT_CONTEXT g_ActiveSmcCtx = NULL;

static uint64_t
AppleSmcNowMs(void)
{
    return (uint64_t)(KeQueryInterruptTime() / 10000ULL);
}

static VOID
AppleSmcBuildBattSampleLocked(
    _In_  const APPLE_SMC_BATT_CONTEXT *Dev,
    _Out_ apple_sleep_batt_sample_t    *OutSample
)
{
    RtlZeroMemory(OutSample, sizeof(*OutSample));
    if (Dev == NULL || !Dev->BattCacheValid) {
        return;
    }
    OutSample->remaining_mah = Dev->LastBatt.remaining_mah;
    OutSample->remaining_mwh = Dev->LastBatt.capacity_mwh;
    OutSample->voltage_mv    = Dev->LastBatt.voltage_mv;
    OutSample->current_ma    = Dev->LastBatt.current_ma;
    OutSample->rate_mw       = (Dev->LastBatt.rate_mw == APPLE_BATT_UNKNOWN_RATE)
                                   ? 0
                                   : Dev->LastBatt.rate_mw;
    OutSample->ac_online     = Dev->LastBatt.ac_online;
    OutSample->valid         = true;
}

static VOID
AppleSmcPublishSleepRegistry(
    _Inout_ PAPPLE_SMC_BATT_CONTEXT        Dev,
    _In_    const apple_sleep_telemetry_t *Telem
)
{
    if (Dev == NULL || Telem == NULL || Dev->Device == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    if (Dev->SleepRegPublished &&
        Dev->LastRegSleepState    == Telem->state &&
        Dev->LastRegDripsCount    == Telem->drips_enter_count &&
        Dev->LastRegLidCloseCount == Telem->lid_close_count &&
        Dev->LastRegWakeReason    == Telem->last_wake_reason &&
        Dev->LastRegAvgMw         == Telem->standby_avg_mw &&
        Dev->LastRegEl2Caps       == Telem->el2_caps) {
        return;
    }

    WDFKEY hKey = NULL;
    NTSTATUS st = WdfDeviceOpenRegistryKey(Dev->Device,
                                           PLUGPLAY_REGKEY_DEVICE,
                                           KEY_SET_VALUE,
                                           WDF_NO_OBJECT_ATTRIBUTES,
                                           &hKey);
    if (!NT_SUCCESS(st) || hKey == NULL) {
        return;
    }

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"SleepState");
    (void)WdfRegistryAssignULong(hKey, &name, (ULONG)Telem->state);

    RtlInitUnicodeString(&name, L"SleepDripsCount");
    (void)WdfRegistryAssignULong(hKey, &name, (ULONG)Telem->drips_enter_count);

    RtlInitUnicodeString(&name, L"SleepLidCloseCount");
    (void)WdfRegistryAssignULong(hKey, &name, (ULONG)Telem->lid_close_count);

    RtlInitUnicodeString(&name, L"SleepLastWakeReason");
    (void)WdfRegistryAssignULong(hKey, &name, (ULONG)Telem->last_wake_reason);

    RtlInitUnicodeString(&name, L"SleepLastAvgMw");
    (void)WdfRegistryAssignULong(hKey, &name, (ULONG)Telem->standby_avg_mw);

    RtlInitUnicodeString(&name, L"SleepEl2Caps");
    (void)WdfRegistryAssignULong(hKey, &name, (ULONG)Telem->el2_caps);

    WdfRegistryClose(hKey);

    Dev->SleepRegPublished    = TRUE;
    Dev->LastRegSleepState    = Telem->state;
    Dev->LastRegDripsCount    = Telem->drips_enter_count;
    Dev->LastRegLidCloseCount = Telem->lid_close_count;
    Dev->LastRegWakeReason    = Telem->last_wake_reason;
    Dev->LastRegAvgMw         = Telem->standby_avg_mw;
    Dev->LastRegEl2Caps       = Telem->el2_caps;
}

static BOOLEAN
AppleSmcQueryRegDword(
    _In_  PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_  PCWSTR                  ValueName,
    _Out_ PULONG                  OutValue
)
{
    if (OutValue != NULL) {
        *OutValue = 0u;
    }
    if (Dev == NULL || Dev->Device == NULL || ValueName == NULL || OutValue == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, ValueName);

    WDFKEY hKey = NULL;
    NTSTATUS st = WdfDeviceOpenRegistryKey(Dev->Device,
                                           PLUGPLAY_REGKEY_DEVICE,
                                           KEY_READ,
                                           WDF_NO_OBJECT_ATTRIBUTES,
                                           &hKey);
    if (NT_SUCCESS(st) && hKey != NULL) {
        ULONG val = 0u;
        st = WdfRegistryQueryULong(hKey, &name, &val);
        WdfRegistryClose(hKey);
        if (NT_SUCCESS(st)) {
            *OutValue = val;
            return TRUE;
        }
    }

    WDFDRIVER driver = WdfDeviceGetDriver(Dev->Device);
    if (driver != NULL) {
        hKey = NULL;
        st = WdfDriverOpenParametersRegistryKey(driver,
                                                KEY_READ,
                                                WDF_NO_OBJECT_ATTRIBUTES,
                                                &hKey);
        if (NT_SUCCESS(st) && hKey != NULL) {
            ULONG val = 0u;
            st = WdfRegistryQueryULong(hKey, &name, &val);
            WdfRegistryClose(hKey);
            if (NT_SUCCESS(st)) {
                *OutValue = val;
                return TRUE;
            }
        }
    }

    return FALSE;
}

static VOID
AppleSmcPersistChargeLimitRegistry(
    _In_ PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_ uint32_t                LimitPct
)
{
    if (Dev == NULL || Dev->Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    WDFKEY hKey = NULL;
    NTSTATUS st = WdfDeviceOpenRegistryKey(Dev->Device,
                                           PLUGPLAY_REGKEY_DEVICE,
                                           KEY_SET_VALUE,
                                           WDF_NO_OBJECT_ATTRIBUTES,
                                           &hKey);
    if (!NT_SUCCESS(st) || hKey == NULL) {
        return;
    }

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"ChargeLimitPct");
    (void)WdfRegistryAssignULong(hKey, &name, (ULONG)LimitPct);
    WdfRegistryClose(hKey);
}

static VOID
AppleSmcPersistKbdBacklightRegistry(
    _In_ PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_ uint8_t                 Level
)
{
    if (Dev == NULL || Dev->Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    WDFKEY hKey = NULL;
    NTSTATUS st = WdfDeviceOpenRegistryKey(Dev->Device,
                                           PLUGPLAY_REGKEY_DEVICE,
                                           KEY_SET_VALUE,
                                           WDF_NO_OBJECT_ATTRIBUTES,
                                           &hKey);
    if (!NT_SUCCESS(st) || hKey == NULL) {
        return;
    }

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"KbdBacklightLevel");
    (void)WdfRegistryAssignULong(hKey, &name, (ULONG)Level);
    WdfRegistryClose(hKey);
}

static VOID
AppleSmcArmPollTimer(
    _In_ PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_ BOOLEAN                 InStandby
)
{
    if (Dev == NULL || !Dev->HardwareReady ||
        InterlockedCompareExchange(&Dev->InD0, 0, 0) == 0 ||
        Dev->ThermalTimer == NULL) {
        return;
    }

    ULONG periodMs;
    if (InStandby) {
        periodMs = APPLE_SMC_STANDBY_THERMAL_PERIOD_MS;
    } else if (Dev->SmcReady && Dev->PwrBtn.enabled && !Dev->Smc.bhld_absent) {
        periodMs = APPLE_SMC_PWRBTN_POLL_PERIOD_MS;
    } else {
        periodMs = APPLE_SMC_THERMAL_PERIOD_MS;
    }
    WdfTimerStart(Dev->ThermalTimer, WDF_REL_TIMEOUT_IN_MS(periodMs));
}

static VOID
AppleSmcProcessPendingTouchIdLocked(
    _Inout_ PAPPLE_SMC_BATT_CONTEXT Dev
)
{
    LONG sawPress   = InterlockedExchange(&Dev->PendingTouchIdPress, 0);
    LONG sawRelease = InterlockedExchange(&Dev->PendingTouchIdRelease, 0);
    LONG lastState  = InterlockedCompareExchange(&Dev->LastAsyncTouchIdState, 0, 0);

    if (sawPress == 0 && sawRelease == 0) {
        return;
    }

    uint64_t nowMs = AppleSmcNowMs();
    if (sawPress != 0 && sawRelease != 0) {
        if (lastState != 0) {
            /* Sequence was release -> press */
            (void)apple_smc_pwrbtn_update(&Dev->PwrBtn, false, nowMs);
            if (apple_smc_pwrbtn_update(&Dev->PwrBtn, true, nowMs) &&
                Dev->SleepEngine.initialized) {
                (void)apple_sleep_pulse_pwrbtn(&Dev->SleepEngine);
            }
        } else {
            /* Sequence was press -> release (quick tap) */
            if (apple_smc_pwrbtn_update(&Dev->PwrBtn, true, nowMs) &&
                Dev->SleepEngine.initialized) {
                (void)apple_sleep_pulse_pwrbtn(&Dev->SleepEngine);
            }
            (void)apple_smc_pwrbtn_update(&Dev->PwrBtn, false, nowMs);
        }
    } else if (sawPress != 0) {
        if (apple_smc_pwrbtn_update(&Dev->PwrBtn, true, nowMs) &&
            Dev->SleepEngine.initialized) {
            (void)apple_sleep_pulse_pwrbtn(&Dev->SleepEngine);
        }
    } else {
        (void)apple_smc_pwrbtn_update(&Dev->PwrBtn, false, nowMs);
    }
}

/* ==========================================================================
 * ASC Mailbox + SRAM Transport Ops for core/apple_smc_core.c (Bounds-Checked)
 * ========================================================================== */

static int
AppleSmcSendMsg(
    _In_ void    *Ctx,
    _In_ uint8_t  Endpoint,
    _In_ uint64_t Msg
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Ctx;
    if (dev == NULL || dev->MailboxBase == NULL || dev->MailboxLength < APPLE_ASC_MBOX_MIN_LENGTH) {
        return -1;
    }
    uint8_t *mb = (uint8_t *)dev->MailboxBase;

    /* Fast path: short <= 100 us spin catches ready A2I mailbox without scheduler overhead. */
    for (ULONG spin = 0; spin < APPLE_SMC_SEND_FAST_POLLS; spin++) {
        ULONG ctrl = READ_REGISTER_ULONG((PULONG)(mb + APPLE_ASC_MBOX_A2I_CTRL));
        if ((ctrl & APPLE_ASC_MBOX_FULL) == 0u) {
            KeMemoryBarrier();
            WRITE_REGISTER_ULONG64((PULONG64)(mb + APPLE_ASC_MBOX_A2I_SEND0), Msg);
            WRITE_REGISTER_ULONG64((PULONG64)(mb + APPLE_ASC_MBOX_A2I_SEND1), (uint64_t)Endpoint);
            return 0;
        }
        KeStallExecutionProcessor(10);
    }

    /* Slow path: yield CPU at PASSIVE_LEVEL instead of burning 25 ms in KeStallExecutionProcessor. */
    for (ULONG y = 0; y < APPLE_SMC_SEND_MAX_YIELDS; y++) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            LARGE_INTEGER delay;
            delay.QuadPart = APPLE_SMC_RECV_WAIT_100NS;
            (void)KeDelayExecutionThread(KernelMode, FALSE, &delay);
        } else {
            KeStallExecutionProcessor(50);
        }
        ULONG ctrl = READ_REGISTER_ULONG((PULONG)(mb + APPLE_ASC_MBOX_A2I_CTRL));
        if ((ctrl & APPLE_ASC_MBOX_FULL) == 0u) {
            KeMemoryBarrier();
            WRITE_REGISTER_ULONG64((PULONG64)(mb + APPLE_ASC_MBOX_A2I_SEND0), Msg);
            WRITE_REGISTER_ULONG64((PULONG64)(mb + APPLE_ASC_MBOX_A2I_SEND1), (uint64_t)Endpoint);
            return 0;
        }
    }
    return -1;
}

static BOOLEAN
AppleSmcTryPopMsg(
    _In_  PAPPLE_SMC_BATT_CONTEXT Dev,
    _Out_ uint8_t                *OutEndpoint,
    _Out_ uint64_t               *OutMsg
)
{
    uint8_t *mb = (uint8_t *)Dev->MailboxBase;

    if (Dev->Interrupt != NULL && Dev->InterruptEnabled) {
        BOOLEAN got = FALSE;
        uint8_t ep = 0u;
        uint64_t msg0 = 0ULL;

        WdfInterruptAcquireLock(Dev->Interrupt);
        if (Dev->RxRingCount > 0u) {
            ep = Dev->RxRing[Dev->RxRingHead].Endpoint;
            msg0 = Dev->RxRing[Dev->RxRingHead].Msg;
            Dev->RxRingHead = (Dev->RxRingHead + 1u) % APPLE_SMC_RX_RING_CAP;
            Dev->RxRingCount--;
            got = TRUE;
        } else {
            ULONG ctrl = READ_REGISTER_ULONG((PULONG)(mb + APPLE_ASC_MBOX_I2A_CTRL));
            if ((ctrl & APPLE_ASC_MBOX_EMPTY) == 0u) {
                msg0 = READ_REGISTER_ULONG64((PULONG64)(mb + APPLE_ASC_MBOX_I2A_RECV0));
                uint64_t msg1 = READ_REGISTER_ULONG64((PULONG64)(mb + APPLE_ASC_MBOX_I2A_RECV1));
                KeMemoryBarrier();
                ep = (uint8_t)(msg1 & 0xFFu);
                got = TRUE;
            }
        }
        WdfInterruptReleaseLock(Dev->Interrupt);

        if (got) {
            *OutMsg = msg0;
            *OutEndpoint = ep;
            return TRUE;
        }
        return FALSE;
    }

    ULONG ctrl = READ_REGISTER_ULONG((PULONG)(mb + APPLE_ASC_MBOX_I2A_CTRL));
    if ((ctrl & APPLE_ASC_MBOX_EMPTY) == 0u) {
        uint64_t msg0 = READ_REGISTER_ULONG64((PULONG64)(mb + APPLE_ASC_MBOX_I2A_RECV0));
        uint64_t msg1 = READ_REGISTER_ULONG64((PULONG64)(mb + APPLE_ASC_MBOX_I2A_RECV1));
        KeMemoryBarrier();
        *OutMsg = msg0;
        *OutEndpoint = (uint8_t)(msg1 & 0xFFu);
        return TRUE;
    }
    return FALSE;
}

static int
AppleSmcRecvMsg(
    _In_  void     *Ctx,
    _Out_ uint8_t  *OutEndpoint,
    _Out_ uint64_t *OutMsg
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Ctx;
    if (dev == NULL || dev->MailboxBase == NULL || dev->MailboxLength < APPLE_ASC_MBOX_MIN_LENGTH ||
        OutEndpoint == NULL || OutMsg == NULL) {
        return -1;
    }

    /* Fast path: bounded <= 80 us spin catches fast SRAM SMC replies immediately. */
    for (ULONG spin = 0; spin < APPLE_SMC_RECV_FAST_POLLS; spin++) {
        if (AppleSmcTryPopMsg(dev, OutEndpoint, OutMsg)) {
            return 1;
        }
        KeStallExecutionProcessor(10);
    }

    /* Slow path (I2C gas-gauge / missing key): sleep cleanly on RxEvent (woken by
     * SMC ISR/DPC in microseconds) instead of busy-spinning CPU & DIRQL locks. */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER timeout;
        timeout.QuadPart = APPLE_SMC_RECV_WAIT_100NS;
        if (dev->Interrupt != NULL && dev->InterruptEnabled) {
            (void)KeWaitForSingleObject(&dev->RxEvent, Executive, KernelMode, FALSE, &timeout);
        } else {
            (void)KeDelayExecutionThread(KernelMode, FALSE, &timeout);
        }
        if (AppleSmcTryPopMsg(dev, OutEndpoint, OutMsg)) {
            return 1;
        }
    }
    return 0;
}

static int
AppleSmcShmemRead(
    _In_  void    *Ctx,
    _In_  uint64_t ShmemAddr,
    _Out_ void    *Dst,
    _In_  size_t   Len
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Ctx;
    if (dev == NULL || dev->SramBase == NULL || Dst == NULL || Len == 0u) {
        return -1;
    }
    uint64_t off = 0ULL;
    if (ShmemAddr != 0ULL && dev->SramPhysBase != 0ULL) {
        if (ShmemAddr < dev->SramPhysBase) {
            return -1;
        }
        off = ShmemAddr - dev->SramPhysBase;
    }
    if (off > (uint64_t)dev->SramLength || ((uint64_t)dev->SramLength - off) < (uint64_t)Len) {
        return -1;
    }
    KeMemoryBarrier();
    READ_REGISTER_BUFFER_UCHAR((PUCHAR)dev->SramBase + (size_t)off, (PUCHAR)Dst, (ULONG)Len);
    return 0;
}

static int
AppleSmcShmemWrite(
    _In_ void       *Ctx,
    _In_ uint64_t    ShmemAddr,
    _In_ const void *Src,
    _In_ size_t      Len
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Ctx;
    if (dev == NULL || dev->SramBase == NULL || Src == NULL || Len == 0u) {
        return -1;
    }
    uint64_t off = 0ULL;
    if (ShmemAddr != 0ULL && dev->SramPhysBase != 0ULL) {
        if (ShmemAddr < dev->SramPhysBase) {
            return -1;
        }
        off = ShmemAddr - dev->SramPhysBase;
    }
    if (off > (uint64_t)dev->SramLength || ((uint64_t)dev->SramLength - off) < (uint64_t)Len) {
        return -1;
    }
    WRITE_REGISTER_BUFFER_UCHAR((PUCHAR)dev->SramBase + (size_t)off, (PUCHAR)Src, (ULONG)Len);
    KeMemoryBarrier();
    return 0;
}

static void
AppleSmcUdelay(
    _In_ void    *Ctx,
    _In_ uint32_t Usec
)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (Usec >= 500u && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER delay;
        delay.QuadPart = -((LONGLONG)Usec * 10LL);
        (void)KeDelayExecutionThread(KernelMode, FALSE, &delay);
        return;
    }
    KeStallExecutionProcessor(Usec);
}

static VOID
AppleSmcSyncEl2AcOnline(
    _Inout_ PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_    BOOLEAN                 AcOnline
)
{
    if (Dev == NULL || !Dev->BlMmioValid || Dev->BlMmioBase == NULL) {
        return;
    }
    PULONG acReg = (PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_AC_ONLINE);
    ULONG val = AcOnline ? 1u : 0u;
    if (!Dev->El2AcSynced) {
        if (!AcOnline) {
            ULONG cur = READ_REGISTER_ULONG(acReg);
            if (cur != 0u) {
                /* First sync is off-AC while EL2 still holds default/AC=1:
                 * pulse 1 -> 0 so even an unpatched m1n1 sets st->ac_seen = true
                 * and fires GED0 SPI 716 (Notify(\_SB.ADP0, 0x80)) immediately. */
                WRITE_REGISTER_ULONG(acReg, 1u);
                KeMemoryBarrier();
            }
        }
        Dev->El2AcSynced = TRUE;
    }
    WRITE_REGISTER_ULONG(acReg, val);
}

static void
AppleSmcFlushBattNotify(
    _In_ PAPPLE_SMC_BATT_CONTEXT Dev
)
{
    if (Dev == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    if (InterlockedExchange(&Dev->PendingBattNotify, 0) != 0) {
        if (ExAcquireRundownProtection(&Dev->BattClassRundown)) {
            PVOID classHandle = InterlockedCompareExchangePointer(
                (volatile PVOID *)&Dev->BattClassHandle, NULL, NULL);
            if (classHandle != NULL) {
                BatteryClassStatusNotify(classHandle);
            }
            ExReleaseRundownProtection(&Dev->BattClassRundown);
        }
    }
}

static void
AppleSmcOnNotification(
    _In_ void    *Ctx,
    _In_ uint32_t NotificationCode
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Ctx;
    if (dev == NULL) {
        return;
    }

    bool lidClosed = false;
    uint8_t btnSubtype = 0u;
    bool btnPressed = false;

    if (apple_smc_decode_lid_notification(NotificationCode, &lidClosed)) {
        dev->LidClosed = lidClosed ? TRUE : FALSE;
        if (dev->BlMmioValid && dev->BlMmioBase != NULL) {
            WRITE_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_LID_CLOSED),
                                 dev->LidClosed ? 1u : 0u);
        }
        /* Defer sleep-engine telemetry/kbd-BL/wake handling to PASSIVE_LEVEL
         * (AppleSmcEvtIrqWorkItem) because AppleSmcOnNotification may run at
         * DISPATCH_LEVEL in the DPC. Lid close updates LIDC=1 (GED0 -> LID0),
         * records SleepLidCloseCount, and fades kbd BL off while letting Windows'
         * GUID_CONSOLE_DISPLAY_STATE / GUID_LOW_POWER_EPOCH drive DEEP_DRIPS;
         * lid open still immediately triggers EXIT_STANDBY if EL2 was in standby. */
        (void)InterlockedExchange(&dev->PendingLidNoteCode, (LONG)NotificationCode);
        (void)InterlockedExchange(&dev->PendingBattNotify, 1);
        if (dev->IrqWorkItem != NULL &&
            InterlockedCompareExchange(&dev->InD0, 0, 0) != 0) {
            WdfWorkItemEnqueue(dev->IrqWorkItem);
        }
    } else if (apple_smc_decode_btn_notification(NotificationCode, &btnSubtype, &btnPressed)) {
        if (btnSubtype == APPLE_SMC_BTN_TOUCHID || btnSubtype == APPLE_SMC_BTN_POWER) {
            (void)InterlockedExchange(&dev->LastAsyncTouchIdState, btnPressed ? 1 : 0);
            if (btnPressed) {
                (void)InterlockedExchange(&dev->PendingTouchIdPress, 1);
            } else {
                (void)InterlockedExchange(&dev->PendingTouchIdRelease, 1);
            }
            if (dev->IrqWorkItem != NULL &&
                InterlockedCompareExchange(&dev->InD0, 0, 0) != 0) {
                WdfWorkItemEnqueue(dev->IrqWorkItem);
            }
        }
    } else {
        /* Non-lid / non-button SMC async event (e.g. 0x7101xxxx AC plug/unplug):
         * request an immediate battery/AC refresh & EL2 0xF4008024 sync in IrqWorkItem
         * (plus one 250 ms follow-up if USB-C PD hasn't updated CHIS/CHCE yet)
         * before flushing BatteryClassStatusNotify (synchronized via BattClassRundown). */
        (void)InterlockedExchange(&dev->PowerRefreshAllowFollowup, 1);
        (void)InterlockedExchange(&dev->PendingPowerRefresh, 1);
        (void)InterlockedExchange(&dev->PendingBattNotify, 1);
        if (dev->IrqWorkItem != NULL &&
            InterlockedCompareExchange(&dev->InD0, 0, 0) != 0) {
            WdfWorkItemEnqueue(dev->IrqWorkItem);
        }
    }
}

/* ==========================================================================
 * SMC0 Interrupt (I2A recv-not-empty: T8112 SPI 502 / T6041 SPI 999) ISR / DPC / WorkItem
 * ========================================================================== */

static NTSTATUS
AppleSmcEvtInterruptEnable(
    _In_ WDFINTERRUPT Interrupt,
    _In_ WDFDEVICE    AssociatedDevice
)
{
    UNREFERENCED_PARAMETER(Interrupt);
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(AssociatedDevice);
    dev->InterruptEnabled = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleSmcEvtInterruptDisable(
    _In_ WDFINTERRUPT Interrupt,
    _In_ WDFDEVICE    AssociatedDevice
)
{
    UNREFERENCED_PARAMETER(Interrupt);
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(AssociatedDevice);
    dev->InterruptEnabled = FALSE;
    return STATUS_SUCCESS;
}

static BOOLEAN
AppleSmcEvtInterruptIsr(
    _In_ WDFINTERRUPT Interrupt,
    _In_ ULONG        MessageID
)
{
    UNREFERENCED_PARAMETER(MessageID);
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(device);

    if (!dev->SmcReady || !dev->InterruptEnabled ||
        dev->MailboxBase == NULL || dev->MailboxLength < APPLE_ASC_MBOX_MIN_LENGTH) {
        return FALSE;
    }

    uint8_t *mb = (uint8_t *)dev->MailboxBase;
    ULONG drained = 0u;
    BOOLEAN needDpc = FALSE;

    /*
     * ASC I2A recv-not-empty (T8112 SPI 502 / T6041 SPI 999) is level-triggered active-high while the
     * I2A FIFO is non-empty. Drain hardware entries into our ring buffers at DIRQL
     * so the level line deasserts cleanly (zero storm), routing async SMC
     * notifications to DPC/WorkItem and preserving sync replies in RxRing.
     */
    while (drained < APPLE_SMC_RX_RING_CAP) {
        ULONG ctrl = READ_REGISTER_ULONG((PULONG)(mb + APPLE_ASC_MBOX_I2A_CTRL));
        if ((ctrl & APPLE_ASC_MBOX_EMPTY) != 0u) {
            break;
        }
        uint64_t msg0 = READ_REGISTER_ULONG64((PULONG64)(mb + APPLE_ASC_MBOX_I2A_RECV0));
        uint64_t msg1 = READ_REGISTER_ULONG64((PULONG64)(mb + APPLE_ASC_MBOX_I2A_RECV1));
        KeMemoryBarrier();
        uint8_t ep = (uint8_t)(msg1 & 0xFFu);
        drained++;

        if (ep == APPLE_SMC_ENDPOINT &&
            (uint8_t)(msg0 & APPLE_SMC_RESULT_CODE_MASK) == APPLE_SMC_CMD_NOTIFICATION) {
            uint32_t note = (uint32_t)(msg0 >> APPLE_SMC_RESULT_VALUE_SHIFT);
            if (dev->AsyncNoteCount >= APPLE_SMC_RX_RING_CAP) {
                dev->AsyncNoteHead = (dev->AsyncNoteHead + 1u) % APPLE_SMC_RX_RING_CAP;
                dev->AsyncNoteCount--;
            }
            dev->AsyncNoteRing[dev->AsyncNoteTail] = note;
            dev->AsyncNoteTail = (dev->AsyncNoteTail + 1u) % APPLE_SMC_RX_RING_CAP;
            dev->AsyncNoteCount++;
            needDpc = TRUE;
        } else {
            if (dev->RxRingCount >= APPLE_SMC_RX_RING_CAP) {
                dev->RxRingHead = (dev->RxRingHead + 1u) % APPLE_SMC_RX_RING_CAP;
                dev->RxRingCount--;
            }
            dev->RxRing[dev->RxRingTail].Endpoint = ep;
            dev->RxRing[dev->RxRingTail].Msg      = msg0;
            dev->RxRingTail = (dev->RxRingTail + 1u) % APPLE_SMC_RX_RING_CAP;
            dev->RxRingCount++;
            if (ep != APPLE_SMC_ENDPOINT) {
                dev->PendingSysMsg = TRUE;
            }
            needDpc = TRUE;
        }
    }

    if (drained == 0u) {
        return FALSE;
    }
    if (needDpc) {
        WdfInterruptQueueDpcForIsr(Interrupt);
    }
    return TRUE;
}

static VOID
AppleSmcEvtInterruptDpc(
    _In_ WDFINTERRUPT Interrupt,
    _In_ WDFOBJECT    AssociatedObject
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext((WDFDEVICE)AssociatedObject);
    uint32_t notes[APPLE_SMC_RX_RING_CAP];
    ULONG noteCount = 0u;
    BOOLEAN hasQueuedRx = FALSE;
    BOOLEAN hasSysMsg = FALSE;

    WdfInterruptAcquireLock(Interrupt);
    while (dev->AsyncNoteCount > 0u && noteCount < APPLE_SMC_RX_RING_CAP) {
        notes[noteCount++] = dev->AsyncNoteRing[dev->AsyncNoteHead];
        dev->AsyncNoteHead = (dev->AsyncNoteHead + 1u) % APPLE_SMC_RX_RING_CAP;
        dev->AsyncNoteCount--;
    }
    hasQueuedRx = (dev->RxRingCount > 0u) ? TRUE : FALSE;
    hasSysMsg   = dev->PendingSysMsg;
    dev->PendingSysMsg = FALSE;
    WdfInterruptReleaseLock(Interrupt);

    if (hasQueuedRx) {
        KeSetEvent(&dev->RxEvent, IO_NO_INCREMENT, FALSE);
    }

    for (ULONG i = 0u; i < noteCount; i++) {
        dev->LastIrqNotification = notes[i];
        (void)InterlockedIncrement(&dev->IrqNotificationCount);
        AppleSmcOnNotification(dev, notes[i]);
    }

    if ((noteCount > 0u || hasSysMsg) &&
        dev->IrqWorkItem != NULL &&
        InterlockedCompareExchange(&dev->InD0, 0, 0) != 0) {
        WdfWorkItemEnqueue(dev->IrqWorkItem);
    }
}

static VOID
AppleSmcPowerRefreshTimerFunc(
    _In_ WDFTIMER Timer
)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(device);
    if (!dev->SmcReady || InterlockedCompareExchange(&dev->InD0, 0, 0) == 0) {
        return;
    }
    (void)InterlockedExchange(&dev->PendingPowerRefresh, 1);
    (void)InterlockedExchange(&dev->PendingBattNotify, 1);
    if (dev->IrqWorkItem != NULL) {
        WdfWorkItemEnqueue(dev->IrqWorkItem);
    }
}

static VOID
AppleSmcEvtIrqWorkItem(
    _In_ WDFWORKITEM WorkItem
)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(device);
    if (!dev->SmcReady || InterlockedCompareExchange(&dev->InD0, 0, 0) == 0) {
        return;
    }

    apple_sleep_telemetry_t sleepTelem;
    BOOLEAN publishSleep = FALSE;
    BOOLEAN wokeFromStandby = FALSE;
    BOOLEAN enteredStandby = FALSE;
    BOOLEAN schedulePowerFollowup = FALSE;

    WdfWaitLockAcquire(dev->SmcLock, NULL);
    BOOLEAN wasStandby = (dev->SleepEngine.initialized &&
                          apple_sleep_is_in_standby(&dev->SleepEngine))
                             ? TRUE
                             : FALSE;
    if (dev->SmcReady) {
        (void)apple_smc_drain_notifications(&dev->Smc, NULL);
    }
    AppleSmcProcessPendingTouchIdLocked(dev);
    if (InterlockedExchange(&dev->PendingPowerRefresh, 0) != 0 && dev->SmcReady) {
        BOOLEAN prevBattValid = dev->BattCacheValid;
        bool prevAcOnline     = dev->LastBatt.ac_online;
        apple_battery_status_t tmpBatt;
        if (apple_smc_read_battery(&dev->Smc, &tmpBatt) == APPLE_SMC_OK) {
            dev->LastBatt = tmpBatt;
            dev->BattCacheValid = TRUE;
            AppleSmcSyncEl2AcOnline(dev, tmpBatt.ac_online ? TRUE : FALSE);
            /* Enforce battery charge limit (CH0C/CHTE) & MagSafe 3 LED immediately on AC transition. */
            (void)apple_charge_limit_update(&dev->ChargeLimit,
                                            &dev->Smc,
                                            tmpBatt.ac_online,
                                            tmpBatt.soc_pct);
            if (dev->SleepEngine.initialized) {
                apple_sleep_batt_sample_t battSample;
                AppleSmcBuildBattSampleLocked(dev, &battSample);
                (void)apple_sleep_on_ac_change(&dev->SleepEngine,
                                               tmpBatt.ac_online,
                                               AppleSmcNowMs(),
                                               &battSample);
                publishSleep = TRUE;
            }
            /* USB-C PD plug/unplug notifications can fire before SMC settles CHIS/CHCE:
             * if ac_online still matches the pre-event cached state, schedule one 250 ms
             * follow-up refresh so Windows sees the settled AC/battery state promptly. */
            if (prevBattValid && tmpBatt.ac_online == prevAcOnline &&
                InterlockedExchange(&dev->PowerRefreshAllowFollowup, 0) != 0) {
                schedulePowerFollowup = TRUE;
            } else {
                (void)InterlockedExchange(&dev->PowerRefreshAllowFollowup, 0);
            }
        } else if (InterlockedExchange(&dev->PowerRefreshAllowFollowup, 0) != 0) {
            schedulePowerFollowup = TRUE;
        }
    }
    LONG lidNote = InterlockedExchange(&dev->PendingLidNoteCode, 0);
    if (lidNote != 0 && dev->SleepEngine.initialized) {
        apple_sleep_batt_sample_t battSample;
        AppleSmcBuildBattSampleLocked(dev, &battSample);
        (void)apple_sleep_on_smc_lid_event(&dev->SleepEngine,
                                           (uint32_t)lidNote,
                                           AppleSmcNowMs(),
                                           &battSample);
        publishSleep = TRUE;
    }
    if (publishSleep && dev->SleepEngine.initialized) {
        BOOLEAN nowStandby = apple_sleep_is_in_standby(&dev->SleepEngine) ? TRUE : FALSE;
        apple_sleep_get_telemetry(&dev->SleepEngine, &sleepTelem);
        if (wasStandby && !nowStandby) {
            wokeFromStandby = TRUE;
        } else if (!wasStandby && nowStandby) {
            enteredStandby = TRUE;
        }
    }
    WdfWaitLockRelease(dev->SmcLock);

    if (schedulePowerFollowup && dev->PowerRefreshTimer != NULL &&
        InterlockedCompareExchange(&dev->InD0, 0, 0) != 0) {
        (void)WdfTimerStart(dev->PowerRefreshTimer,
                            WDF_REL_TIMEOUT_IN_MS(APPLE_SMC_POWER_REFRESH_FOLLOWUP_MS));
    }

    if (publishSleep) {
        AppleSmcPublishSleepRegistry(dev, &sleepTelem);
    }
    if (wokeFromStandby) {
        dev->PollSubtick = 0u;
        AppleSmcArmPollTimer(dev, FALSE);
    } else if (enteredStandby) {
        dev->PollSubtick = 0u;
        AppleSmcArmPollTimer(dev, TRUE);
    }

    AppleSmcFlushBattNotify(dev);
}

/* ==========================================================================
 * Windows Battery Miniclass Callbacks
 * ========================================================================== */

static NTSTATUS
AppleBattQueryTag(
    _In_  PVOID  Context,
    _Out_ PULONG BatteryTag
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Context;
    if (!dev->SmcReady || dev->BatteryTag == BATTERY_TAG_INVALID) {
        *BatteryTag = BATTERY_TAG_INVALID;
        return STATUS_NO_SUCH_DEVICE;
    }
    *BatteryTag = dev->BatteryTag;
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBattQueryInformation(
    _In_  PVOID                        Context,
    _In_  ULONG                        BatteryTag,
    _In_  BATTERY_QUERY_INFORMATION_LEVEL Level,
    _In_  LONG                         AtRate,
    _Out_ PVOID                        Buffer,
    _In_  ULONG                        BufferLength,
    _Out_ PULONG                       ReturnedLength
)
{
    UNREFERENCED_PARAMETER(AtRate);

    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Context;
    if (!dev->SmcReady || BatteryTag != dev->BatteryTag) {
        return STATUS_NO_SUCH_DEVICE;
    }

    if (ReturnedLength == NULL || (Buffer == NULL && BufferLength > 0u)) {
        return STATUS_INVALID_PARAMETER;
    }
    *ReturnedLength = 0;

    /* NOTE: Invoked synchronously inside BatteryClassIoctl under BattClassRundown.
     * Defer BatteryClassStatusNotify until after BatteryClassIoctl returns in
     * AppleSmcWdmIoctlPreprocess (avoids nested notifications during IOCTL dispatch). */
    if (Level == BatteryInformation || Level == BatteryEstimatedTime) {
        apple_battery_status_t tmpBatt;
        WdfWaitLockAcquire(dev->SmcLock, NULL);
        if (apple_smc_read_battery(&dev->Smc, &tmpBatt) == APPLE_SMC_OK) {
            dev->LastBatt = tmpBatt;
            dev->BattCacheValid = TRUE;
            AppleSmcSyncEl2AcOnline(dev, tmpBatt.ac_online ? TRUE : FALSE);
        }
        WdfWaitLockRelease(dev->SmcLock);
    } else if (Level == BatteryTemperature) {
        apple_thermal_snapshot_t tmpTherm;
        WdfWaitLockAcquire(dev->SmcLock, NULL);
        if (apple_smc_read_thermals(&dev->Smc, &tmpTherm) == APPLE_SMC_OK) {
            dev->LastTherm = tmpTherm;
            dev->ThermCacheValid = TRUE;
        }
        WdfWaitLockRelease(dev->SmcLock);
    }

    switch (Level) {
        case BatteryInformation: {
            if (BufferLength < sizeof(BATTERY_INFORMATION)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            PBATTERY_INFORMATION info = (PBATTERY_INFORMATION)Buffer;
            RtlZeroMemory(info, sizeof(*info));
            info->Capabilities = BATTERY_SYSTEM_BATTERY;
            info->Technology   = 1; /* Secondary rechargeable Li-Ion */
            info->Chemistry[0] = 'L';
            info->Chemistry[1] = 'I';
            info->Chemistry[2] = 'O';
            info->Chemistry[3] = 'N';
            info->DesignedCapacity    = dev->LastBatt.design_capacity_mwh;
            info->FullChargedCapacity = dev->LastBatt.full_charge_mwh;
            info->DefaultAlert1       = dev->LastBatt.full_charge_mwh / 20u; /* 5% critical */
            info->DefaultAlert2       = dev->LastBatt.full_charge_mwh / 10u; /* 10% low */
            info->CycleCount          = dev->LastBatt.cycle_count;
            *ReturnedLength = sizeof(*info);
            return STATUS_SUCCESS;
        }

        case BatteryTemperature: {
            if (BufferLength < sizeof(ULONG)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            *(PULONG)Buffer = dev->LastTherm.battery_valid
                                  ? dev->LastTherm.battery_deci_kelvin
                                  : 3000u;
            *ReturnedLength = sizeof(ULONG);
            return STATUS_SUCCESS;
        }

        case BatteryEstimatedTime: {
            if (BufferLength < sizeof(ULONG)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            *(PULONG)Buffer = dev->LastBatt.estimated_runtime_sec;
            *ReturnedLength = sizeof(ULONG);
            return STATUS_SUCCESS;
        }

        case BatteryDeviceName: {
            static const WCHAR name[] = L"Apple Silicon SMC Battery";
            if (BufferLength < sizeof(name)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            RtlCopyMemory(Buffer, name, sizeof(name));
            *ReturnedLength = sizeof(name);
            return STATUS_SUCCESS;
        }

        default:
            return STATUS_INVALID_DEVICE_REQUEST;
    }
}

static NTSTATUS
AppleBattQueryStatus(
    _In_  PVOID           Context,
    _In_  ULONG           BatteryTag,
    _Out_ PBATTERY_STATUS BatteryStatus
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Context;
    if (!dev->SmcReady || BatteryTag != dev->BatteryTag) {
        return STATUS_NO_SUCH_DEVICE;
    }

    apple_battery_status_t tmpBatt;
    WdfWaitLockAcquire(dev->SmcLock, NULL);
    apple_smc_status_t st = apple_smc_read_battery(&dev->Smc, &tmpBatt);
    if (st == APPLE_SMC_OK) {
        dev->LastBatt = tmpBatt;
        dev->BattCacheValid = TRUE;
        AppleSmcSyncEl2AcOnline(dev, tmpBatt.ac_online ? TRUE : FALSE);
    }
    BOOLEAN cacheValid = dev->BattCacheValid;
    apple_battery_status_t snap = dev->LastBatt;
    WdfWaitLockRelease(dev->SmcLock);

    if (st != APPLE_SMC_OK && !cacheValid) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    BatteryStatus->PowerState = snap.power_state;
    BatteryStatus->Capacity   = snap.capacity_mwh;
    BatteryStatus->Voltage    = snap.voltage_mv;
    BatteryStatus->Rate       = snap.rate_mw;
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBattSetStatusNotify(
    _In_ PVOID          Context,
    _In_ ULONG          BatteryTag,
    _In_ PBATTERY_NOTIFY BatteryNotify
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Context;
    if (!dev->SmcReady || BatteryTag != dev->BatteryTag) {
        return STATUS_NO_SUCH_DEVICE;
    }
    WdfWaitLockAcquire(dev->SmcLock, NULL);
    dev->NotifySettings = *BatteryNotify;
    dev->NotifyEnabled  = TRUE;
    WdfWaitLockRelease(dev->SmcLock);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBattDisableStatusNotify(
    _In_ PVOID Context
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Context;
    WdfWaitLockAcquire(dev->SmcLock, NULL);
    dev->NotifyEnabled = FALSE;
    WdfWaitLockRelease(dev->SmcLock);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleBattSetInformation(
    _In_     PVOID                          Context,
    _In_     ULONG                          BatteryTag,
    _In_     BATTERY_SET_INFORMATION_LEVEL  Level,
    _In_opt_ PVOID                          Buffer
)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(BatteryTag);
    UNREFERENCED_PARAMETER(Level);
    UNREFERENCED_PARAMETER(Buffer);
    return STATUS_NOT_SUPPORTED;
}

/* ==========================================================================
 * Periodic Thermal, Lid & Dual-Fan PID Timer (Fail-Safe + PEP Throttling)
 * ========================================================================== */

static ULONG
AppleSmcClampEl2DeciKelvin(
    _In_ uint32_t DeciK
)
{
    if (DeciK < APPLE_EL2_TEMP_DK_MIN) {
        return APPLE_EL2_TEMP_DK_MIN;
    }
    if (DeciK > APPLE_EL2_TEMP_DK_MAX) {
        return APPLE_EL2_TEMP_DK_MAX;
    }
    return (ULONG)DeciK;
}

static apple_smc_status_t
AppleSmcGetKbdBacklightWithEl2Fallback(
    _In_  PAPPLE_SMC_BATT_CONTEXT Dev,
    _Out_ uint8_t                *OutLevel
)
{
    /* On Apple Silicon with EL2 FPWM1 (e.g. M4 T8132 SCAP bit 1), route directly
     * to EL2 0xF4008004 without probing legacy Intel SMC keys LKSF/LKSB/KSB0. */
    if (Dev->BlMmioValid && Dev->BlMmioBase != NULL && Dev->BlHasFpwm1) {
        ULONG raw = READ_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD));
        if (raw != 0xFFFFFFFFu) {
            uint8_t lvl = (raw > 255u) ? (uint8_t)255u : (uint8_t)raw;
            *OutLevel                   = lvl;
            Dev->Smc.kbd_bl_level       = lvl;
            Dev->Smc.kbd_bl_level_valid = true;
            return APPLE_SMC_OK;
        }
    }

    apple_smc_status_t st = APPLE_SMC_ERR_NOT_INIT;
    if (Dev->SmcReady) {
        st = apple_smc_get_kbd_backlight(&Dev->Smc, OutLevel);
    }
    if (st != APPLE_SMC_OK && Dev->BlMmioValid && Dev->BlMmioBase != NULL) {
        ULONG raw = READ_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD));
        if (raw != 0xFFFFFFFFu) {
            uint8_t lvl = (raw > 255u) ? (uint8_t)255u : (uint8_t)raw;
            *OutLevel                   = lvl;
            Dev->Smc.kbd_bl_level       = lvl;
            Dev->Smc.kbd_bl_level_valid = true;
            return APPLE_SMC_OK;
        }
    }
    return st;
}

static apple_smc_status_t
AppleSmcSetKbdBacklightWithEl2Fallback(
    _In_ PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_ uint8_t                 Level,
    _In_ uint16_t                FadeMs
)
{
    if (Dev->BlMmioValid && Dev->BlMmioBase != NULL && Dev->BlHasFpwm1) {
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD), (ULONG)Level);
        Dev->Smc.kbd_bl_level       = Level;
        Dev->Smc.kbd_bl_level_valid = true;
        Dev->LastWrittenKbdBl       = (uint32_t)Level;
        if (Dev->AutoBacklightEnabled) {
            apple_kbd_auto_bl_record_write(&Dev->KbdAutoBl, Level);
        }
        return APPLE_SMC_OK;
    }

    apple_smc_status_t st = APPLE_SMC_ERR_NOT_INIT;
    if (Dev->SmcReady) {
        st = apple_smc_set_kbd_backlight(&Dev->Smc, Level, FadeMs);
    }
    if (st != APPLE_SMC_OK && Dev->BlMmioValid && Dev->BlMmioBase != NULL) {
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD), (ULONG)Level);
        Dev->Smc.kbd_bl_level       = Level;
        Dev->Smc.kbd_bl_level_valid = true;
        Dev->LastWrittenKbdBl       = (uint32_t)Level;
        if (Dev->AutoBacklightEnabled) {
            apple_kbd_auto_bl_record_write(&Dev->KbdAutoBl, Level);
        }
        return APPLE_SMC_OK;
    }
    if (st == APPLE_SMC_OK && Dev->AutoBacklightEnabled &&
        Dev->BlMmioValid && Dev->BlMmioBase != NULL) {
        ULONG raw = READ_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD));
        if (raw != 0xFFFFFFFFu) {
            uint8_t snap = (raw > 255u) ? (uint8_t)255u : (uint8_t)raw;
            Dev->LastWrittenKbdBl = (uint32_t)snap;
            apple_kbd_auto_bl_record_write(&Dev->KbdAutoBl, snap);
        }
    }
    return st;
}

static apple_smc_status_t
AppleSmcSuspendKbdBacklightWithEl2Fallback(
    _In_ PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_ uint16_t                FadeMs
)
{
    if (Dev->BlMmioValid && Dev->BlMmioBase != NULL && Dev->BlHasFpwm1) {
        if (!Dev->Smc.kbd_bl_suspended) {
            uint8_t curLvl = Dev->Smc.kbd_bl_level_valid ? Dev->Smc.kbd_bl_level : 0u;
            ULONG raw = READ_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD));
            if (raw != 0xFFFFFFFFu) {
                curLvl = (raw > 255u) ? (uint8_t)255u : (uint8_t)raw;
            }
            Dev->Smc.kbd_bl_saved_level = curLvl;
            Dev->Smc.kbd_bl_suspended   = true;
        }
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD), 0u);
        Dev->Smc.kbd_bl_level       = 0u;
        Dev->Smc.kbd_bl_level_valid = true;
        return APPLE_SMC_OK;
    }

    apple_smc_status_t st = APPLE_SMC_ERR_NOT_INIT;
    if (Dev->SmcReady) {
        st = apple_smc_kbd_backlight_suspend(&Dev->Smc, FadeMs);
    }
    if (st != APPLE_SMC_OK && Dev->BlMmioValid && Dev->BlMmioBase != NULL) {
        if (!Dev->Smc.kbd_bl_suspended) {
            uint8_t curLvl = Dev->Smc.kbd_bl_level_valid ? Dev->Smc.kbd_bl_level : 0u;
            ULONG raw = READ_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD));
            if (raw != 0xFFFFFFFFu) {
                curLvl = (raw > 255u) ? (uint8_t)255u : (uint8_t)raw;
            }
            Dev->Smc.kbd_bl_saved_level = curLvl;
            Dev->Smc.kbd_bl_suspended   = true;
        }
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD), 0u);
        Dev->Smc.kbd_bl_level       = 0u;
        Dev->Smc.kbd_bl_level_valid = true;
        return APPLE_SMC_OK;
    }
    return st;
}

static apple_smc_status_t
AppleSmcResumeKbdBacklightWithEl2Fallback(
    _In_ PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_ uint16_t                FadeMs
)
{
    if (Dev->BlMmioValid && Dev->BlMmioBase != NULL && Dev->BlHasFpwm1) {
        if (!Dev->Smc.kbd_bl_suspended) {
            return APPLE_SMC_OK;
        }
        uint8_t restoreLvl = Dev->Smc.kbd_bl_saved_level;
        Dev->Smc.kbd_bl_suspended = false;
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD),
                             (ULONG)restoreLvl);
        Dev->Smc.kbd_bl_level       = restoreLvl;
        Dev->Smc.kbd_bl_level_valid = true;
        Dev->LastWrittenKbdBl       = (uint32_t)restoreLvl;
        if (Dev->AutoBacklightEnabled) {
            apple_kbd_auto_bl_record_write(&Dev->KbdAutoBl, restoreLvl);
        }
        return APPLE_SMC_OK;
    }

    apple_smc_status_t st = APPLE_SMC_ERR_NOT_INIT;
    if (Dev->SmcReady) {
        st = apple_smc_kbd_backlight_resume(&Dev->Smc, FadeMs);
    }
    if (st != APPLE_SMC_OK && Dev->BlMmioValid && Dev->BlMmioBase != NULL) {
        if (!Dev->Smc.kbd_bl_suspended) {
            return APPLE_SMC_OK;
        }
        uint8_t restoreLvl = Dev->Smc.kbd_bl_saved_level;
        Dev->Smc.kbd_bl_suspended = false;
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD),
                             (ULONG)restoreLvl);
        Dev->Smc.kbd_bl_level       = restoreLvl;
        Dev->Smc.kbd_bl_level_valid = true;
        Dev->LastWrittenKbdBl       = (uint32_t)restoreLvl;
        if (Dev->AutoBacklightEnabled) {
            apple_kbd_auto_bl_record_write(&Dev->KbdAutoBl, restoreLvl);
        }
        return APPLE_SMC_OK;
    }
    return st;
}

static apple_smc_status_t
AppleSmcSyncLidBacklightWithEl2Fallback(
    _In_ PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_ BOOLEAN                 LidClosed,
    _In_ uint16_t                FadeMs
)
{
    if (LidClosed) {
        return AppleSmcSuspendKbdBacklightWithEl2Fallback(Dev, FadeMs);
    }
    return AppleSmcResumeKbdBacklightWithEl2Fallback(Dev, FadeMs);
}

/* ==========================================================================
 * Modern Standby (S0ix / DRIPS) Platform Ops & Power Setting Callbacks
 * ========================================================================== */

static uint64_t
AppleSleepOpHvcCall(
    _In_ void    *Ctx,
    _In_ uint64_t Fid,
    _In_ uint64_t Op,
    _In_ uint64_t Arg1,
    _In_ uint64_t Arg2
)
{
    UNREFERENCED_PARAMETER(Ctx);
#if defined(_M_ARM64)
    return ApplePowerHvcCall4(Fid, Op, Arg1, Arg2);
#else
    UNREFERENCED_PARAMETER(Fid);
    UNREFERENCED_PARAMETER(Op);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);
    return APPLE_SLEEP_SMCCC_NOT_SUPPORTED;
#endif
}

static void
AppleSleepOpSetKbdBacklight(
    _In_ void    *Ctx,
    _In_ bool     Suspend,
    _In_ uint16_t FadeMs
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Ctx;
    if (dev == NULL) {
        return;
    }
    (void)AppleSmcSyncLidBacklightWithEl2Fallback(dev, Suspend ? TRUE : FALSE, FadeMs);
}

static void
AppleSleepOpSetDvfsFloor(
    _In_ void *Ctx,
    _In_ bool  ClampFloor
)
{
    UNREFERENCED_PARAMETER(Ctx);
    ApplePepSetStandbyFloor(ClampFloor ? TRUE : FALSE);
}

static int32_t
AppleSleepOpGetDisplayBl(
    _In_ void *Ctx
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Ctx;
    if (dev == NULL || !dev->BlMmioValid || dev->BlMmioBase == NULL) {
        return -1;
    }
    ULONG raw = READ_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_DISPLAY));
    if (raw == 0xFFFFFFFFu || raw > 100u) {
        return -1;
    }
    return (int32_t)raw;
}

static void
AppleSleepOpSetDisplayBl(
    _In_ void    *Ctx,
    _In_ uint32_t Pct
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Ctx;
    if (dev == NULL || !dev->BlMmioValid || dev->BlMmioBase == NULL) {
        return;
    }
    ULONG val = (Pct > 100u) ? 100u : (ULONG)Pct;
    WRITE_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_DISPLAY), val);
}

static VOID
AppleSmcFillSleepStateIoctl(
    _In_  const apple_sleep_telemetry_t *Telem,
    _Out_ PAPPLE_POWER_SLEEP_STATE       OutState
)
{
    RtlZeroMemory(OutState, sizeof(*OutState));
    OutState->Version             = APPLE_POWER_SLEEP_STATE_VERSION;
    OutState->State               = Telem->state;
    OutState->StandbyLevel        = Telem->standby_level;
    OutState->El2Caps             = Telem->el2_caps;
    OutState->PolicyFlags         = Telem->policy_flags;
    OutState->WakeMask            = Telem->wake_mask;
    OutState->LastWakeReason      = Telem->last_wake_reason;
    OutState->DripsEnterCount     = Telem->drips_enter_count;
    OutState->LightStandbyCount   = Telem->light_standby_count;
    OutState->LidCloseCount       = Telem->lid_close_count;
    OutState->LidOpenCount        = Telem->lid_open_count;
    OutState->EntryBattMah        = Telem->entry_batt_mah;
    OutState->ExitBattMah         = Telem->exit_batt_mah;
    OutState->StandbyAvgMw        = Telem->standby_avg_mw;
    OutState->ActiveAvgMw         = Telem->active_avg_mw;
    OutState->StandbyDurationMs   = Telem->standby_duration_ms;
    OutState->TotalStandbyMs      = Telem->total_standby_ms;
    OutState->LastEl2ResidencyUs  = Telem->last_el2_residency_us;
    OutState->TotalEl2ResidencyUs = Telem->total_el2_residency_us;

    if (Telem->lid_closed) {
        OutState->Flags |= APPLE_POWER_SLEEP_FLAG_LID_CLOSED;
    }
    if (Telem->display_off) {
        OutState->Flags |= APPLE_POWER_SLEEP_FLAG_DISPLAY_OFF;
    }
    if (Telem->low_power_epoch) {
        OutState->Flags |= APPLE_POWER_SLEEP_FLAG_LOW_POWER_EPOCH;
    }
    if (Telem->dvfs_clamped) {
        OutState->Flags |= APPLE_POWER_SLEEP_FLAG_DVFS_CLAMPED;
    }
    if (Telem->kbd_bl_suspended) {
        OutState->Flags |= APPLE_POWER_SLEEP_FLAG_KBD_BL_SUSPENDED;
    }
    if (Telem->el2_supported) {
        OutState->Flags |= APPLE_POWER_SLEEP_FLAG_EL2_SUPPORTED;
    }
    if (Telem->el2_fallback_active) {
        OutState->Flags |= APPLE_POWER_SLEEP_FLAG_EL2_FALLBACK;
    }
    if (Telem->ac_online) {
        OutState->Flags |= APPLE_POWER_SLEEP_FLAG_AC_ONLINE;
    }
}

static NTSTATUS
AppleSmcPowerSettingCallback(
    _In_ LPCGUID                      SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG                        ValueLength,
    _Inout_opt_ PVOID                 Context
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)Context;
    if (dev == NULL || SettingGuid == NULL || Value == NULL ||
        ValueLength < sizeof(ULONG) || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_SUCCESS;
    }

    ULONG settingVal = *(PULONG)Value;
    apple_sleep_telemetry_t sleepTelem;
    BOOLEAN publishSleep = FALSE;
    BOOLEAN wokeFromStandby = FALSE;
    BOOLEAN enteredStandby = FALSE;

    WdfWaitLockAcquire(dev->SmcLock, NULL);
    if (dev->SleepEngine.initialized) {
        BOOLEAN wasStandby = apple_sleep_is_in_standby(&dev->SleepEngine) ? TRUE : FALSE;
        apple_sleep_batt_sample_t battSample;
        AppleSmcBuildBattSampleLocked(dev, &battSample);
        uint64_t nowMs = AppleSmcNowMs();

        if (RtlEqualMemory(SettingGuid, &APPLE_GUID_LOW_POWER_EPOCH, sizeof(GUID))) {
            (void)apple_sleep_on_low_power_epoch(&dev->SleepEngine,
                                                 (settingVal != 0u),
                                                 nowMs,
                                                 &battSample);
            publishSleep = TRUE;
        } else if (RtlEqualMemory(SettingGuid, &APPLE_GUID_CONSOLE_DISPLAY_STATE, sizeof(GUID))) {
            (void)apple_sleep_on_display_state(&dev->SleepEngine,
                                               (uint32_t)settingVal,
                                               nowMs,
                                               &battSample);
            publishSleep = TRUE;
        } else if (RtlEqualMemory(SettingGuid, &APPLE_GUID_LIDSWITCH_STATE_CHANGE, sizeof(GUID))) {
            /* Windows LIDSWITCH uses ACPI _LID polarity: 1 = open, 0 = closed */
            (void)apple_sleep_on_os_lid_change(&dev->SleepEngine,
                                               (settingVal != 0u),
                                               nowMs,
                                               &battSample);
            publishSleep = TRUE;
        }

        if (publishSleep) {
            BOOLEAN nowStandby = apple_sleep_is_in_standby(&dev->SleepEngine) ? TRUE : FALSE;
            apple_sleep_get_telemetry(&dev->SleepEngine, &sleepTelem);
            if (wasStandby && !nowStandby) {
                wokeFromStandby = TRUE;
            } else if (!wasStandby && nowStandby) {
                enteredStandby = TRUE;
            }
        }
    }
    WdfWaitLockRelease(dev->SmcLock);

    if (publishSleep) {
        AppleSmcPublishSleepRegistry(dev, &sleepTelem);
    }
    if (wokeFromStandby) {
        dev->PollSubtick = 0u;
        AppleSmcArmPollTimer(dev, FALSE);
    } else if (enteredStandby) {
        dev->PollSubtick = 0u;
        AppleSmcArmPollTimer(dev, TRUE);
    }
    return STATUS_SUCCESS;
}

static VOID
AppleSmcEvtSleepEpochWorkItem(
    _In_ WDFWORKITEM WorkItem
)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(device);
    LONG pending = InterlockedExchange(&dev->PendingLowPowerEpoch, -1);
    if (pending < 0) {
        return;
    }

    apple_sleep_telemetry_t sleepTelem;
    BOOLEAN publishSleep = FALSE;
    BOOLEAN wokeFromStandby = FALSE;
    BOOLEAN enteredStandby = FALSE;

    WdfWaitLockAcquire(dev->SmcLock, NULL);
    if (dev->SleepEngine.initialized) {
        BOOLEAN wasStandby = apple_sleep_is_in_standby(&dev->SleepEngine) ? TRUE : FALSE;
        apple_sleep_batt_sample_t battSample;
        AppleSmcBuildBattSampleLocked(dev, &battSample);
        (void)apple_sleep_on_low_power_epoch(&dev->SleepEngine,
                                             (pending != 0),
                                             AppleSmcNowMs(),
                                             &battSample);
        BOOLEAN nowStandby = apple_sleep_is_in_standby(&dev->SleepEngine) ? TRUE : FALSE;
        apple_sleep_get_telemetry(&dev->SleepEngine, &sleepTelem);
        publishSleep = TRUE;
        if (wasStandby && !nowStandby) {
            wokeFromStandby = TRUE;
        } else if (!wasStandby && nowStandby) {
            enteredStandby = TRUE;
        }
    }
    WdfWaitLockRelease(dev->SmcLock);

    if (publishSleep) {
        AppleSmcPublishSleepRegistry(dev, &sleepTelem);
    }
    if (wokeFromStandby) {
        dev->PollSubtick = 0u;
        AppleSmcArmPollTimer(dev, FALSE);
    } else if (enteredStandby) {
        dev->PollSubtick = 0u;
        AppleSmcArmPollTimer(dev, TRUE);
    }
}

VOID
AppleSmcNotifyLowPowerEpoch(
    _In_ BOOLEAN EnteringLowPower
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = (PAPPLE_SMC_BATT_CONTEXT)InterlockedCompareExchangePointer(
        (volatile PVOID *)&g_ActiveSmcCtx, NULL, NULL);
    if (dev == NULL || dev->SleepEpochWorkItem == NULL) {
        return;
    }
    (void)InterlockedExchange(&dev->PendingLowPowerEpoch, EnteringLowPower ? 1 : 0);
    WdfWorkItemEnqueue(dev->SleepEpochWorkItem);
}

static apple_smc_status_t
AppleSmcReadAlsWithEl2Fallback(
    _In_      PAPPLE_SMC_BATT_CONTEXT Dev,
    _Out_     uint32_t               *OutLux,
    _Out_opt_ PBOOLEAN                OutFromSmc
)
{
    if (OutFromSmc != NULL) {
        *OutFromSmc = FALSE;
    }
    apple_smc_status_t st = APPLE_SMC_ERR_NOT_INIT;
    if (Dev->SmcReady) {
        st = apple_smc_read_als_lux(&Dev->Smc, OutLux);
        if (st == APPLE_SMC_OK) {
            if (OutFromSmc != NULL) {
                *OutFromSmc = TRUE;
            }
            return APPLE_SMC_OK;
        }
    }
    if (Dev->BlMmioValid && Dev->BlMmioBase != NULL) {
        ULONG lux = READ_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_ALS_LUX));
        if (lux != 0xFFFFFFFFu) {
            *OutLux = (uint32_t)lux;
            return APPLE_SMC_OK;
        }
    }
    return st;
}

static BOOLEAN
AppleSmcReadEl2ThermalSnapshot(
    _In_  PAPPLE_SMC_BATT_CONTEXT   Dev,
    _Out_ apple_thermal_snapshot_t *OutTherm
)
{
    RtlZeroMemory(OutTherm, sizeof(*OutTherm));
    if (Dev == NULL || !Dev->BlMmioValid || Dev->BlMmioBase == NULL) {
        return FALSE;
    }
    PUCHAR bl = (PUCHAR)Dev->BlMmioBase;
    ULONG cpuDk  = READ_REGISTER_ULONG((PULONG)(bl + APPLE_EL2_BL_OFF_CPU_TEMP));
    ULONG gpuDk  = READ_REGISTER_ULONG((PULONG)(bl + APPLE_EL2_BL_OFF_GPU_TEMP));
    ULONG battDk = READ_REGISTER_ULONG((PULONG)(bl + APPLE_EL2_BL_OFF_BATT_TEMP));

    if (cpuDk >= APPLE_EL2_TEMP_DK_MIN && cpuDk <= APPLE_EL2_TEMP_DK_MAX) {
        OutTherm->cpu_valid       = true;
        OutTherm->cpu_deci_kelvin = (uint32_t)cpuDk;
        OutTherm->cpu_deci_c      = (int32_t)cpuDk - 2732;
    }
    if (gpuDk >= APPLE_EL2_TEMP_DK_MIN && gpuDk <= APPLE_EL2_TEMP_DK_MAX) {
        OutTherm->gpu_valid       = true;
        OutTherm->gpu_deci_kelvin = (uint32_t)gpuDk;
        OutTherm->gpu_deci_c      = (int32_t)gpuDk - 2732;
    }
    if (battDk >= APPLE_EL2_TEMP_DK_MIN && battDk <= APPLE_EL2_TEMP_DK_MAX) {
        OutTherm->battery_valid       = true;
        OutTherm->battery_deci_kelvin = (uint32_t)battDk;
        OutTherm->battery_deci_c      = (int32_t)battDk - 2732;
    }
    if (!OutTherm->cpu_valid && !OutTherm->gpu_valid) {
        return FALSE;
    }
    if (OutTherm->cpu_valid && OutTherm->gpu_valid) {
        OutTherm->peak_deci_c = (OutTherm->cpu_deci_c >= OutTherm->gpu_deci_c)
                                    ? OutTherm->cpu_deci_c
                                    : OutTherm->gpu_deci_c;
    } else if (OutTherm->cpu_valid) {
        OutTherm->peak_deci_c = OutTherm->cpu_deci_c;
    } else {
        OutTherm->peak_deci_c = OutTherm->gpu_deci_c;
    }
    return TRUE;
}

static BOOLEAN
AppleSmcReadEl2LidState(
    _In_  PAPPLE_SMC_BATT_CONTEXT Dev,
    _Out_ PBOOLEAN                OutLidClosed
)
{
    if (Dev == NULL || !Dev->BlMmioValid || Dev->BlMmioBase == NULL || OutLidClosed == NULL) {
        return FALSE;
    }
    PUCHAR bl = (PUCHAR)Dev->BlMmioBase;
    ULONG caps = READ_REGISTER_ULONG((PULONG)(bl + APPLE_EL2_BL_OFF_CAPS));
    ULONG lid  = READ_REGISTER_ULONG((PULONG)(bl + APPLE_EL2_BL_OFF_LID_CLOSED));
    if (lid != 0xFFFFFFFFu && ((caps & APPLE_EL2_BL_CAP_LID_LIVE) != 0u || lid <= 1u)) {
        *OutLidClosed = (lid != 0u) ? TRUE : FALSE;
        return TRUE;
    }
    return FALSE;
}

static VOID
AppleSmcThermalTimerFunc(
    _In_ WDFTIMER Timer
)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(device);
    if (!dev->HardwareReady || InterlockedCompareExchange(&dev->InD0, 0, 0) == 0) {
        return;
    }

    apple_thermal_snapshot_t tmpTherm;
    apple_battery_status_t tmpBatt;
    BOOLEAN haveThermAction = FALSE;
    uint32_t dvfsCeiling = 100u;
    int32_t peakDeciC = 0;
    BOOLEAN sensorFailed = FALSE;

    WdfWaitLockAcquire(dev->SmcLock, NULL);
    /* Fast-cadence (250 ms) Touch ID mechanical power button poll (bHLD bit 0) + async flush.
     * Rising edge 0 -> 1 triggers ONE EL2 HV_WIN_HVC_SLEEP_CTRL OP 5 -> ACPI PWRB 0x80 pulse;
     * sustained holds are ignored so hardware long-hold force-off is never disturbed. */
    BOOLEAN inStandbyPre = (dev->SleepEngine.initialized &&
                            apple_sleep_is_in_standby(&dev->SleepEngine))
                               ? TRUE
                               : FALSE;
    if (dev->SmcReady) {
        AppleSmcProcessPendingTouchIdLocked(dev);
        if (!inStandbyPre && dev->PwrBtn.enabled && !dev->Smc.bhld_absent) {
            bool btnHeld = false;
            if (apple_smc_read_pwrbtn_held(&dev->Smc, &btnHeld) == APPLE_SMC_OK) {
                if (apple_smc_pwrbtn_update(&dev->PwrBtn, btnHeld, AppleSmcNowMs()) &&
                    dev->SleepEngine.initialized) {
                    (void)apple_sleep_pulse_pwrbtn(&dev->SleepEngine);
                }
            }
        }
    }

    BOOLEAN fastPollMode = (dev->SmcReady && dev->PwrBtn.enabled && !dev->Smc.bhld_absent)
                               ? TRUE
                               : FALSE;
    BOOLEAN runFullTick = (!fastPollMode || inStandbyPre || (dev->PollSubtick == 0u))
                              ? TRUE
                              : FALSE;
    dev->PollSubtick = (fastPollMode && !inStandbyPre)
                           ? ((dev->PollSubtick + 1u) % APPLE_SMC_SUBTICKS_PER_SEC)
                           : 0u;
    if (!runFullTick) {
        WdfWaitLockRelease(dev->SmcLock);
        AppleSmcFlushBattNotify(dev);
        AppleSmcArmPollTimer(dev, FALSE);
        return;
    }

    if (dev->SmcReady && dev->FanCtrlReady) {
        apple_smc_status_t st = apple_fan_ctrl_step(&dev->FanCtrl, &dev->Smc, &tmpTherm);
        if (st == APPLE_SMC_OK) {
            dev->LastTherm = tmpTherm;
            dev->ThermCacheValid = TRUE;
            uint32_t acpiCpuDk = 0u;
            if (tmpTherm.cpu_valid) {
                /* Smooth & guard CPU temperature so normal M4 100..114 C operation or
                 * single-sample spikes never trip ACPI TZ00._CRT -> PSCI SYSTEM_OFF, while
                 * sustained >= 120.0 C (5 consecutive 1 s samples) passes through unclamped. */
                acpiCpuDk = apple_thermal_filter_acpi_dk(&dev->AcpiThermFilter,
                                                         tmpTherm.cpu_deci_c);
                dev->LastAcpiThermUpdateMs = AppleSmcNowMs();
            }
            if (dev->BlMmioValid && dev->BlMmioBase != NULL) {
                PUCHAR bl = (PUCHAR)dev->BlMmioBase;
                if (tmpTherm.cpu_valid) {
                    WRITE_REGISTER_ULONG((PULONG)(bl + APPLE_EL2_BL_OFF_CPU_TEMP),
                                         AppleSmcClampEl2DeciKelvin(acpiCpuDk));
                }
                if (tmpTherm.gpu_valid) {
                    WRITE_REGISTER_ULONG((PULONG)(bl + APPLE_EL2_BL_OFF_GPU_TEMP),
                                         AppleSmcClampEl2DeciKelvin(tmpTherm.gpu_deci_kelvin));
                }
                if (tmpTherm.battery_valid) {
                    WRITE_REGISTER_ULONG((PULONG)(bl + APPLE_EL2_BL_OFF_BATT_TEMP),
                                         AppleSmcClampEl2DeciKelvin(tmpTherm.battery_deci_kelvin));
                }
            }
        }
        dvfsCeiling     = dev->FanCtrl.recommended_dvfs_ceiling_pct;
        if (dev->FanCtrl.fan_count == 0u) {
            peakDeciC = dev->FanCtrl.last_weighted_temp_dc;
        } else {
            peakDeciC = (st == APPLE_SMC_OK) ? tmpTherm.peak_deci_c : dev->LastTherm.peak_deci_c;
        }
        sensorFailed    = (st != APPLE_SMC_OK) ? TRUE : FALSE;
        haveThermAction = TRUE;
    } else if (AppleSmcReadEl2ThermalSnapshot(dev, &tmpTherm)) {
        dev->LastTherm       = tmpTherm;
        dev->ThermCacheValid = TRUE;
        if (tmpTherm.cpu_valid) {
            (void)apple_thermal_filter_acpi_dk(&dev->AcpiThermFilter, tmpTherm.cpu_deci_c);
            dev->LastAcpiThermUpdateMs = AppleSmcNowMs();
        }
        dvfsCeiling = apple_fan_ctrl_eval_fanless_snapshot(&dev->FanCtrl, &tmpTherm, false);
        /* Degraded (!FanCtrlReady) fallback: never allow clocks above the safe
         * attach-fail ceiling (70%), while still honoring deeper thermal throttling. */
        if (dvfsCeiling > APPLE_SMC_ATTACH_FAIL_CEILING_PCT) {
            dvfsCeiling = APPLE_SMC_ATTACH_FAIL_CEILING_PCT;
        }
        peakDeciC       = dev->FanCtrl.last_weighted_temp_dc;
        sensorFailed    = FALSE;
        haveThermAction = TRUE;
    }

    /* Best-effort battery/AC poll -> push AC_ONLINE (+0x24) & trigger BatteryClassStatusNotify
     * immediately when PowerState or remaining capacity crosses BATTERY_NOTIFY thresholds. */
    if (dev->SmcReady) {
        BOOLEAN prevValid = dev->BattCacheValid;
        uint32_t prevPowerState = dev->LastBatt.power_state;
        uint32_t prevCapMwh = dev->LastBatt.capacity_mwh;
        if (apple_smc_read_battery(&dev->Smc, &tmpBatt) == APPLE_SMC_OK) {
            dev->LastBatt = tmpBatt;
            dev->BattCacheValid = TRUE;
            if (apple_smc_battery_should_notify(dev->NotifyEnabled != FALSE,
                                                dev->NotifySettings.PowerState,
                                                dev->NotifySettings.LowCapacity,
                                                dev->NotifySettings.HighCapacity,
                                                prevValid != FALSE,
                                                prevPowerState,
                                                prevCapMwh,
                                                tmpBatt.power_state,
                                                tmpBatt.capacity_mwh)) {
                (void)InterlockedExchange(&dev->PendingBattNotify, 1);
            }
        }
        if (dev->BattCacheValid) {
            AppleSmcSyncEl2AcOnline(dev, dev->LastBatt.ac_online ? TRUE : FALSE);
        }
        /* Evaluate Battery 80% Charge Limit (CH0C) & MagSafe 3 LED (ACLC) hysteresis */
        if (dev->BattCacheValid) {
            (void)apple_charge_limit_update(&dev->ChargeLimit,
                                            &dev->Smc,
                                            dev->LastBatt.ac_online,
                                            dev->LastBatt.soc_pct);
        }
    }

    /* Best-effort lid switch poll (SMC MSLD or EL2 LID_CLOSED) -> sleep engine & kbd backlight */
    BOOLEAN lidValid = FALSE;
    if (dev->SmcReady) {
        bool lidClosed = (dev->LidClosed != FALSE);
        if (apple_smc_read_lid_state(&dev->Smc, &lidClosed) == APPLE_SMC_OK) {
            dev->LidClosed = lidClosed ? TRUE : FALSE;
        }
        if (dev->Smc.lid_valid) {
            lidValid = TRUE;
            if (dev->BlMmioValid && dev->BlMmioBase != NULL) {
                WRITE_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_LID_CLOSED),
                                     dev->LidClosed ? 1u : 0u);
            }
        }
    } else {
        BOOLEAN el2Lid = FALSE;
        if (AppleSmcReadEl2LidState(dev, &el2Lid)) {
            dev->LidClosed = el2Lid;
            lidValid       = TRUE;
        }
    }

    /* Feed live battery power, AC adapter edges, and debounced lid state into SleepEngine */
    apple_sleep_telemetry_t sleepTelem;
    BOOLEAN publishSleep = FALSE;
    BOOLEAN inStandby = FALSE;
    if (dev->SleepEngine.initialized) {
        apple_sleep_batt_sample_t battSample;
        AppleSmcBuildBattSampleLocked(dev, &battSample);
        uint64_t nowMs = AppleSmcNowMs();
        if (battSample.valid) {
            apple_sleep_record_power_sample(&dev->SleepEngine, &battSample);
            (void)apple_sleep_on_ac_change(&dev->SleepEngine, battSample.ac_online, nowMs, &battSample);
        }
        if (lidValid) {
            (void)apple_sleep_on_lid_poll(&dev->SleepEngine,
                                          (dev->LidClosed != FALSE),
                                          nowMs,
                                          &battSample);
        }
        apple_sleep_get_telemetry(&dev->SleepEngine, &sleepTelem);
        inStandby    = apple_sleep_is_in_standby(&dev->SleepEngine) ? TRUE : FALSE;
        publishSleep = TRUE;
    } else if (lidValid) {
        uint16_t lidFadeMs = dev->LidClosed
                                 ? (uint16_t)APPLE_SMC_KBD_BL_SLEEP_FADE_MS
                                 : (uint16_t)APPLE_SMC_KBD_BL_WAKE_FADE_MS;
        (void)AppleSmcSyncLidBacklightWithEl2Fallback(dev, dev->LidClosed, lidFadeMs);
    }

    /* Best-effort ALS lux poll (SMC ALSL/ALSC/ALI0 or EL2 AOP ALS page):
     * - Drive real hardware FPWM1 keyboard backlight (+0x04) from ALS.
     * - Do NOT write display brightness (+0x00): Windows 11 DispEnhSvc + AppleInput VHF ALS +
     *   AppleAgx Brightness v2/v3 own display auto-brightness cleanly without fighting!
     * - Push SMC ALS lux to +0x08 ONLY if SMC returned valid lux AND EL2 ALS_LIVE (bit 2) is 0. */
    uint32_t alsLux = 0u;
    BOOLEAN alsFromSmc = FALSE;
    if (!inStandby && AppleSmcReadAlsWithEl2Fallback(dev, &alsLux, &alsFromSmc) == APPLE_SMC_OK) {
        dev->LastAlsLux = alsLux;
        dev->AlsValid   = TRUE;
        if (alsFromSmc && dev->BlMmioValid && dev->BlMmioBase != NULL) {
            ULONG caps = READ_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_CAPS));
            if ((caps & APPLE_EL2_BL_CAP_ALS_LIVE) == 0u) {
                WRITE_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_ALS_LUX),
                                     (ULONG)alsLux);
            }
        }
        if (dev->AutoBacklightEnabled && !dev->LidClosed && !dev->Smc.kbd_bl_suspended) {
            /* Yield auto-backlight automatically if user manually pressed F5/F6 via AppleInput
             * (detected when EL2 0xF4008004 differs from LastWrittenKbdBl). */
            BOOLEAN manualYielded = FALSE;
            if (dev->BlMmioValid && dev->BlMmioBase != NULL &&
                dev->KbdAutoBl.last_written_valid) {
                ULONG curHwKbdBl = READ_REGISTER_ULONG(
                    (PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD));
                if (apple_kbd_auto_bl_check_yield(&dev->KbdAutoBl, (uint32_t)curHwKbdBl)) {
                    dev->AutoBacklightEnabled = FALSE;
                    manualYielded = TRUE;
                }
            }
            if (!manualYielded) {
                uint8_t autoKbd = apple_smc_compute_auto_kbd_level(alsLux);
                if (!dev->KbdAutoBl.last_written_valid ||
                    !dev->Smc.kbd_bl_level_valid ||
                    dev->Smc.kbd_bl_level != autoKbd) {
                    (void)AppleSmcSetKbdBacklightWithEl2Fallback(
                        dev,
                        autoKbd,
                        (uint16_t)APPLE_SMC_KBD_BL_DEFAULT_FADE_MS);
                }
            }
        }
    }
    WdfWaitLockRelease(dev->SmcLock);
    AppleSmcFlushBattNotify(dev);

    if (publishSleep) {
        AppleSmcPublishSleepRegistry(dev, &sleepTelem);
    }

    /* Coordinate thermal guardrails (95C/105C hysteresis + fanless/active curve) */
    if (haveThermAction) {
        ApplePepApplyThermalTemp(peakDeciC, sensorFailed, dvfsCeiling);
    }

    if (inStandby) {
        dev->PollSubtick = 0u;
    }
    AppleSmcArmPollTimer(dev, inStandby);
}

/* ==========================================================================
 * WDM IRP Preprocess (BatteryClassIoctl) + KMDF Thermal Zone IOCTL Dispatch
 * ========================================================================== */

static NTSTATUS
AppleSmcWdmIoctlPreprocess(
    _In_    WDFDEVICE Device,
    _Inout_ PIRP      Irp
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(Device);
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG ioctl = irpSp->Parameters.DeviceIoControl.IoControlCode;

    /* Route Battery Class IOCTLs (FILE_DEVICE_BATTERY) to BatteryClassIoctl BEFORE KMDF
     * assumes ownership of the IRP (prevents MULTIPLE_IRP_COMPLETE_REQUESTS BSOD).
     * Thermal Zone and custom FILE_DEVICE_APPLE_POWER IOCTLs go straight to KMDF. */
    if (DEVICE_TYPE_FROM_CTL_CODE(ioctl) == FILE_DEVICE_BATTERY &&
        KeGetCurrentIrql() == PASSIVE_LEVEL) {
        if (ExAcquireRundownProtection(&dev->BattClassRundown)) {
            PVOID classHandle = InterlockedCompareExchangePointer(
                (volatile PVOID *)&dev->BattClassHandle, NULL, NULL);
            if (classHandle != NULL) {
                status = BatteryClassIoctl(classHandle, Irp);
            }
            ExReleaseRundownProtection(&dev->BattClassRundown);
        }
        AppleSmcFlushBattNotify(dev);
    }

    if (status == STATUS_NOT_SUPPORTED) {
        IoSkipCurrentIrpStackLocation(Irp);
        status = WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
    }
    return status;
}

static VOID
AppleSmcEvtIoDeviceControl(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     OutputBufferLength,
    _In_ size_t     InputBufferLength,
    _In_ ULONG      IoControlCode
)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(device);

    switch (IoControlCode) {
        case IOCTL_THERMAL_READ_TEMPERATURE: {
            if (!dev->SmcReady && !dev->BlMmioValid) {
                WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
                return;
            }
            if (OutputBufferLength < sizeof(ULONG)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            PULONG outTemp = NULL;
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID *)&outTemp, NULL);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }
            apple_thermal_snapshot_t tmpTherm;
            ULONG filteredDk = 0u;
            BOOLEAN haveTemp = FALSE;
            WdfWaitLockAcquire(dev->SmcLock, NULL);
            uint64_t nowMs = AppleSmcNowMs();
            BOOLEAN needSample = (!dev->AcpiThermFilter.seeded ||
                                  (nowMs >= dev->LastAcpiThermUpdateMs &&
                                   (nowMs - dev->LastAcpiThermUpdateMs) >= APPLE_SMC_THERM_IOCTL_FRESH_MS))
                                     ? TRUE
                                     : FALSE;
            if (!needSample) {
                /* Return EMA-filtered & critical-guarded AcpiThermFilter value directly
                 * without double-advancing crit_streak on rapid Windows thermal queries. */
                filteredDk = (ULONG)apple_thermal_filter_get_acpi_dk(&dev->AcpiThermFilter);
                haveTemp   = TRUE;
            } else if (dev->SmcReady && apple_smc_read_thermals(&dev->Smc, &tmpTherm) == APPLE_SMC_OK) {
                dev->LastTherm = tmpTherm;
                dev->ThermCacheValid = TRUE;
                int32_t sampleDc = tmpTherm.cpu_valid ? tmpTherm.cpu_deci_c : tmpTherm.gpu_deci_c;
                filteredDk = (ULONG)apple_thermal_filter_acpi_dk(&dev->AcpiThermFilter, sampleDc);
                dev->LastAcpiThermUpdateMs = nowMs;
                haveTemp = TRUE;
            } else if (AppleSmcReadEl2ThermalSnapshot(dev, &tmpTherm)) {
                dev->LastTherm = tmpTherm;
                dev->ThermCacheValid = TRUE;
                int32_t sampleDc = tmpTherm.cpu_valid ? tmpTherm.cpu_deci_c : tmpTherm.gpu_deci_c;
                filteredDk = (ULONG)apple_thermal_filter_acpi_dk(&dev->AcpiThermFilter, sampleDc);
                dev->LastAcpiThermUpdateMs = nowMs;
                haveTemp = TRUE;
            } else if (dev->AcpiThermFilter.seeded) {
                filteredDk = (ULONG)apple_thermal_filter_get_acpi_dk(&dev->AcpiThermFilter);
                haveTemp   = TRUE;
            }
            WdfWaitLockRelease(dev->SmcLock);
            AppleSmcFlushBattNotify(dev);
            if (haveTemp) {
                *outTemp = filteredDk;
                WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(ULONG));
            } else {
                WdfRequestComplete(Request, STATUS_DEVICE_DATA_ERROR);
            }
            return;
        }

        case IOCTL_APPLE_POWER_GET_BACKLIGHT: {
            if (!dev->SmcReady && !dev->BlMmioValid) {
                WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
                return;
            }
            if (OutputBufferLength < sizeof(APPLE_POWER_BACKLIGHT_STATE)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            PAPPLE_POWER_BACKLIGHT_STATE outState = NULL;
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(APPLE_POWER_BACKLIGHT_STATE),
                                                         (PVOID *)&outState,
                                                         NULL);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }
            RtlZeroMemory(outState, sizeof(*outState));

            WdfWaitLockAcquire(dev->SmcLock, NULL);
            uint8_t curLvl = 0u;
            apple_smc_status_t blSt = AppleSmcGetKbdBacklightWithEl2Fallback(dev, &curLvl);
            if (blSt == APPLE_SMC_OK) {
                outState->Level = (uint32_t)curLvl;
                outState->Flags |= APPLE_POWER_BL_FLAG_HW_SUPPORTED;
            } else if (dev->Smc.kbd_bl_level_valid) {
                outState->Level = (uint32_t)dev->Smc.kbd_bl_level;
            }
            outState->SavedLevel = (uint32_t)dev->Smc.kbd_bl_saved_level;

            uint32_t lux = 0u;
            if (AppleSmcReadAlsWithEl2Fallback(dev, &lux, NULL) == APPLE_SMC_OK) {
                dev->LastAlsLux = lux;
                dev->AlsValid   = TRUE;
                outState->RecommendedAutoLvl = (uint32_t)apple_smc_compute_auto_kbd_level(lux);
            } else if (dev->AlsValid) {
                outState->RecommendedAutoLvl = (uint32_t)apple_smc_compute_auto_kbd_level(dev->LastAlsLux);
            }

            if (dev->AutoBacklightEnabled) {
                outState->Flags |= APPLE_POWER_BL_FLAG_AUTO_ENABLED;
            }
            if (dev->Smc.kbd_bl_suspended) {
                outState->Flags |= APPLE_POWER_BL_FLAG_LID_SUSPENDED;
            }
            WdfWaitLockRelease(dev->SmcLock);
            AppleSmcFlushBattNotify(dev);

            WdfRequestCompleteWithInformation(Request,
                                              STATUS_SUCCESS,
                                              sizeof(APPLE_POWER_BACKLIGHT_STATE));
            return;
        }

        case IOCTL_APPLE_POWER_SET_BACKLIGHT: {
            if (!dev->SmcReady && !dev->BlMmioValid) {
                WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
                return;
            }
            if (InputBufferLength < sizeof(APPLE_POWER_BACKLIGHT_SET_REQUEST)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            PAPPLE_POWER_BACKLIGHT_SET_REQUEST inReq = NULL;
            NTSTATUS st = WdfRequestRetrieveInputBuffer(Request,
                                                        sizeof(APPLE_POWER_BACKLIGHT_SET_REQUEST),
                                                        (PVOID *)&inReq,
                                                        NULL);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }

            uint8_t targetLevel = (inReq->Level > 255u) ? (uint8_t)255u : (uint8_t)inReq->Level;
            uint16_t fadeMs = (inReq->FadeMs > 0xFFFFu) ? (uint16_t)0xFFFFu : (uint16_t)inReq->FadeMs;
            uint32_t flags = inReq->Flags;

            WdfWaitLockAcquire(dev->SmcLock, NULL);
            if ((flags & APPLE_POWER_BL_SET_FLAG_ENABLE_AUTO) != 0u) {
                dev->AutoBacklightEnabled = TRUE;
                apple_kbd_auto_bl_set_enabled(&dev->KbdAutoBl, true);
            }
            if ((flags & APPLE_POWER_BL_SET_FLAG_DISABLE_AUTO) != 0u) {
                dev->AutoBacklightEnabled = FALSE;
                apple_kbd_auto_bl_set_enabled(&dev->KbdAutoBl, false);
            }
            if ((flags & APPLE_POWER_BL_SET_FLAG_AUTO_FROM_ALS) != 0u) {
                uint32_t lux = 0u;
                if (AppleSmcReadAlsWithEl2Fallback(dev, &lux, NULL) == APPLE_SMC_OK) {
                    dev->LastAlsLux = lux;
                    dev->AlsValid   = TRUE;
                    targetLevel     = apple_smc_compute_auto_kbd_level(lux);
                } else if (dev->AlsValid) {
                    targetLevel = apple_smc_compute_auto_kbd_level(dev->LastAlsLux);
                }
            }

            apple_smc_status_t blSt;
            if (dev->Smc.kbd_bl_suspended) {
                /* Lid is closed: remember desired brightness for lid-open restore */
                dev->Smc.kbd_bl_saved_level = targetLevel;
                blSt = ((!dev->SmcReady || (dev->Smc.kbd_lksb_absent && dev->Smc.kbd_ksb0_absent)) &&
                        !dev->BlMmioValid)
                           ? APPLE_SMC_ERR_KEY_NOT_FND
                           : APPLE_SMC_OK;
            } else {
                blSt = AppleSmcSetKbdBacklightWithEl2Fallback(dev, targetLevel, fadeMs);
            }
            WdfWaitLockRelease(dev->SmcLock);
            AppleSmcFlushBattNotify(dev);

            if (blSt == APPLE_SMC_OK) {
                if ((flags & APPLE_POWER_BL_SET_FLAG_AUTO_FROM_ALS) == 0u) {
                    AppleSmcPersistKbdBacklightRegistry(dev, targetLevel);
                }
                WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
            } else if (blSt == APPLE_SMC_ERR_KEY_NOT_FND) {
                WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
            } else {
                WdfRequestComplete(Request, STATUS_DEVICE_DATA_ERROR);
            }
            return;
        }

        case IOCTL_APPLE_POWER_GET_TELEMETRY: {
            if (!dev->SmcReady && !dev->BlMmioValid) {
                WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
                return;
            }
            if (OutputBufferLength < sizeof(APPLE_POWER_TELEMETRY)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            PAPPLE_POWER_TELEMETRY outTelem = NULL;
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(APPLE_POWER_TELEMETRY),
                                                         (PVOID *)&outTelem,
                                                         NULL);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }
            RtlZeroMemory(outTelem, sizeof(*outTelem));
            outTelem->Version = APPLE_POWER_TELEM_VERSION;

            apple_battery_status_t tmpBatt;
            apple_thermal_snapshot_t tmpTherm;
            WdfWaitLockAcquire(dev->SmcLock, NULL);
            if (dev->SmcReady && apple_smc_read_battery(&dev->Smc, &tmpBatt) == APPLE_SMC_OK) {
                dev->LastBatt = tmpBatt;
                dev->BattCacheValid = TRUE;
                AppleSmcSyncEl2AcOnline(dev, tmpBatt.ac_online ? TRUE : FALSE);
                outTelem->Flags            |= APPLE_POWER_TELEM_FLAG_BATT_VALID;
                outTelem->BatteryPowerState = tmpBatt.power_state;
                outTelem->BatterySocPct     = tmpBatt.soc_pct;
                outTelem->BatteryVoltageMv  = tmpBatt.voltage_mv;
                outTelem->BatteryCurrentMa  = tmpBatt.current_ma;
                outTelem->BatteryRateMw     = tmpBatt.rate_mw;
                outTelem->BatteryCycleCount = tmpBatt.cycle_count;
                if (tmpBatt.ac_online) {
                    outTelem->Flags |= APPLE_POWER_TELEM_FLAG_AC_ONLINE;
                }
            } else if (dev->BlMmioValid && dev->BlMmioBase != NULL) {
                ULONG ac = READ_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_AC_ONLINE));
                if (ac != 0u && ac != 0xFFFFFFFFu) {
                    outTelem->Flags |= APPLE_POWER_TELEM_FLAG_AC_ONLINE;
                }
            }

            if (dev->SmcReady && apple_smc_read_thermals(&dev->Smc, &tmpTherm) == APPLE_SMC_OK) {
                dev->LastTherm = tmpTherm;
                dev->ThermCacheValid = TRUE;
                outTelem->Flags           |= APPLE_POWER_TELEM_FLAG_THERM_VALID;
                outTelem->CpuTempDeciC     = tmpTherm.cpu_deci_c;
                outTelem->GpuTempDeciC     = tmpTherm.gpu_deci_c;
                outTelem->BatteryTempDeciC = tmpTherm.battery_deci_c;
                outTelem->PeakTempDeciC    = tmpTherm.peak_deci_c;
            } else if (AppleSmcReadEl2ThermalSnapshot(dev, &tmpTherm)) {
                dev->LastTherm = tmpTherm;
                dev->ThermCacheValid = TRUE;
                outTelem->Flags           |= APPLE_POWER_TELEM_FLAG_THERM_VALID;
                outTelem->CpuTempDeciC     = tmpTherm.cpu_deci_c;
                outTelem->GpuTempDeciC     = tmpTherm.gpu_deci_c;
                outTelem->BatteryTempDeciC = tmpTherm.battery_deci_c;
                outTelem->PeakTempDeciC    = tmpTherm.peak_deci_c;
            }

            if (dev->FanCtrlReady) {
                outTelem->FanCount       = (uint32_t)dev->FanCtrl.fan_count;
                outTelem->Fan0ActualRpm  = (dev->FanCtrl.fan_count >= 1u) ? dev->FanCtrl.fans[0].actual_rpm : 0u;
                outTelem->Fan1ActualRpm  = (dev->FanCtrl.fan_count >= 2u) ? dev->FanCtrl.fans[1].actual_rpm : 0u;
                outTelem->DvfsCeilingPct = dev->FanCtrl.recommended_dvfs_ceiling_pct;
                if (dev->FanCtrl.failsafe_active) {
                    outTelem->Flags |= APPLE_POWER_TELEM_FLAG_FAN_FAILSAFE;
                }
            }

            BOOLEAN lidValid = FALSE;
            if (dev->SmcReady) {
                bool lidClosed = (dev->LidClosed != FALSE);
                if (apple_smc_read_lid_state(&dev->Smc, &lidClosed) == APPLE_SMC_OK) {
                    dev->LidClosed = lidClosed ? TRUE : FALSE;
                }
                lidValid = dev->Smc.lid_valid ? TRUE : FALSE;
            }
            if (!lidValid) {
                BOOLEAN el2Lid = FALSE;
                if (AppleSmcReadEl2LidState(dev, &el2Lid)) {
                    dev->LidClosed = el2Lid;
                    lidValid       = TRUE;
                }
            }
            if (lidValid) {
                outTelem->Flags |= APPLE_POWER_TELEM_FLAG_LID_VALID;
                if (dev->LidClosed) {
                    outTelem->Flags |= APPLE_POWER_TELEM_FLAG_LID_CLOSED;
                }
            }

            uint32_t lux = 0u;
            if (AppleSmcReadAlsWithEl2Fallback(dev, &lux, NULL) == APPLE_SMC_OK) {
                dev->LastAlsLux        = lux;
                dev->AlsValid          = TRUE;
                outTelem->AlsLux       = lux;
                outTelem->AutoKbdLevel = (uint32_t)apple_smc_compute_auto_kbd_level(lux);
                outTelem->Flags       |= APPLE_POWER_TELEM_FLAG_ALS_VALID;
            }

            uint8_t kbdLvl = 0u;
            if (AppleSmcGetKbdBacklightWithEl2Fallback(dev, &kbdLvl) == APPLE_SMC_OK) {
                outTelem->KbdBacklightLevel = (uint32_t)kbdLvl;
                outTelem->Flags            |= APPLE_POWER_TELEM_FLAG_KBD_BL_VALID;
            }
            WdfWaitLockRelease(dev->SmcLock);
            AppleSmcFlushBattNotify(dev);

            WdfRequestCompleteWithInformation(Request,
                                              STATUS_SUCCESS,
                                              sizeof(APPLE_POWER_TELEMETRY));
            return;
        }

        case IOCTL_APPLE_POWER_GET_DP_ALTMODE: {
            if (OutputBufferLength < sizeof(apple_power_dp_altmode_status_t)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            apple_power_dp_altmode_status_t *outDp = NULL;
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(apple_power_dp_altmode_status_t),
                                                         (PVOID *)&outDp,
                                                         NULL);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }

            uint32_t portIdx = 0u;
            if (InputBufferLength > 0u) {
                if (InputBufferLength < sizeof(uint32_t)) {
                    WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                    return;
                }
                uint32_t *inPort = NULL;
                NTSTATUS inSt = WdfRequestRetrieveInputBuffer(Request,
                                                              sizeof(uint32_t),
                                                              (PVOID *)&inPort,
                                                              NULL);
                if (!NT_SUCCESS(inSt) || inPort == NULL) {
                    WdfRequestComplete(Request, NT_SUCCESS(inSt) ? STATUS_INVALID_PARAMETER : inSt);
                    return;
                }
                portIdx = *inPort;
            }

            NTSTATUS qSt = AppleUcmQueryDpAltModeStatus(portIdx, outDp);
            if (NT_SUCCESS(qSt)) {
                WdfRequestCompleteWithInformation(Request,
                                                  STATUS_SUCCESS,
                                                  sizeof(apple_power_dp_altmode_status_t));
            } else {
                WdfRequestComplete(Request, qSt);
            }
            return;
        }

        case IOCTL_APPLE_POWER_GET_SLEEP_STATE: {
            if (OutputBufferLength < sizeof(APPLE_POWER_SLEEP_STATE)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            PAPPLE_POWER_SLEEP_STATE outSleep = NULL;
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(APPLE_POWER_SLEEP_STATE),
                                                         (PVOID *)&outSleep,
                                                         NULL);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }
            apple_sleep_telemetry_t telem;
            WdfWaitLockAcquire(dev->SmcLock, NULL);
            if (dev->SleepEngine.initialized) {
                apple_sleep_get_telemetry(&dev->SleepEngine, &telem);
            } else {
                RtlZeroMemory(&telem, sizeof(telem));
            }
            WdfWaitLockRelease(dev->SmcLock);

            AppleSmcFillSleepStateIoctl(&telem, outSleep);
            WdfRequestCompleteWithInformation(Request,
                                              STATUS_SUCCESS,
                                              sizeof(APPLE_POWER_SLEEP_STATE));
            return;
        }

        case IOCTL_APPLE_POWER_SET_SLEEP_POLICY: {
            if (InputBufferLength < sizeof(APPLE_POWER_SLEEP_POLICY_REQUEST)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            PAPPLE_POWER_SLEEP_POLICY_REQUEST inPol = NULL;
            NTSTATUS st = WdfRequestRetrieveInputBuffer(Request,
                                                        sizeof(APPLE_POWER_SLEEP_POLICY_REQUEST),
                                                        (PVOID *)&inPol,
                                                        NULL);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }

            apple_sleep_telemetry_t telem;
            BOOLEAN publish = FALSE;
            BOOLEAN wokeFromStandby = FALSE;
            BOOLEAN enteredStandby = FALSE;
            NTSTATUS opStatus = STATUS_SUCCESS;

            WdfWaitLockAcquire(dev->SmcLock, NULL);
            BOOLEAN wasStandby = (dev->SleepEngine.initialized &&
                                  apple_sleep_is_in_standby(&dev->SleepEngine))
                                     ? TRUE
                                     : FALSE;
            if (!dev->SleepEngine.initialized) {
                opStatus = STATUS_DEVICE_NOT_READY;
            } else if (inPol->Operation == APPLE_POWER_SLEEP_POLICY_OP_UPDATE) {
                apple_sleep_policy_t pol;
                pol.flags           = inPol->PolicyFlags;
                pol.wake_mask       = inPol->WakeMask;
                pol.lid_debounce_ms = inPol->LidDebounceMs;
                pol.sleep_fade_ms   = inPol->SleepFadeMs;
                pol.wake_fade_ms    = inPol->WakeFadeMs;
                if (apple_sleep_set_policy(&dev->SleepEngine, &pol) != APPLE_SLEEP_OK) {
                    opStatus = STATUS_INVALID_PARAMETER;
                }
            } else if (inPol->Operation == APPLE_POWER_SLEEP_POLICY_OP_RESET) {
                apple_sleep_policy_t defPol;
                apple_sleep_default_policy(&defPol);
                (void)apple_sleep_set_policy(&dev->SleepEngine, &defPol);
            } else if (inPol->Operation == APPLE_POWER_SLEEP_POLICY_OP_FORCE_WAKE) {
                apple_sleep_batt_sample_t battSample;
                AppleSmcBuildBattSampleLocked(dev, &battSample);
                (void)apple_sleep_trigger_wake(&dev->SleepEngine,
                                               APPLE_SLEEP_WAKE_HOST_REQUEST,
                                               AppleSmcNowMs(),
                                               &battSample);
            } else {
                opStatus = STATUS_INVALID_PARAMETER;
            }

            if (NT_SUCCESS(opStatus) && dev->SleepEngine.initialized) {
                BOOLEAN nowStandby = apple_sleep_is_in_standby(&dev->SleepEngine) ? TRUE : FALSE;
                apple_sleep_get_telemetry(&dev->SleepEngine, &telem);
                publish = TRUE;
                if (wasStandby && !nowStandby) {
                    wokeFromStandby = TRUE;
                } else if (!wasStandby && nowStandby) {
                    enteredStandby = TRUE;
                }
            }
            WdfWaitLockRelease(dev->SmcLock);

            if (publish) {
                AppleSmcPublishSleepRegistry(dev, &telem);
            }
            if (wokeFromStandby) {
                dev->PollSubtick = 0u;
                AppleSmcArmPollTimer(dev, FALSE);
            } else if (enteredStandby) {
                dev->PollSubtick = 0u;
                AppleSmcArmPollTimer(dev, TRUE);
            }
            WdfRequestCompleteWithInformation(Request, opStatus, 0);
            return;
        }

        case IOCTL_APPLE_POWER_SET_CHARGE_LIMIT: {
            if (!dev->SmcReady) {
                WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
                return;
            }
            if (InputBufferLength < sizeof(APPLE_POWER_CHARGE_LIMIT_REQ)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            PAPPLE_POWER_CHARGE_LIMIT_REQ inReq = NULL;
            NTSTATUS st = WdfRequestRetrieveInputBuffer(Request,
                                                        sizeof(APPLE_POWER_CHARGE_LIMIT_REQ),
                                                        (PVOID *)&inReq,
                                                        NULL);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }
            if (inReq->Version != APPLE_POWER_CHARGE_LIMIT_VERSION) {
                WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
                return;
            }
            if (inReq->LimitPct != 0u &&
                (inReq->LimitPct < APPLE_SMC_CHARGE_LIMIT_MIN_PCT ||
                 inReq->LimitPct > APPLE_SMC_CHARGE_LIMIT_MAX_PCT)) {
                WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
                return;
            }

            apple_smc_status_t cfgSt;
            uint32_t persistLimit = 0u;
            WdfWaitLockAcquire(dev->SmcLock, NULL);
            cfgSt = apple_charge_limit_configure(&dev->ChargeLimit,
                                                 &dev->Smc,
                                                 inReq->LimitPct,
                                                 inReq->HysteresisPct,
                                                 inReq->Flags);
            if (cfgSt == APPLE_SMC_OK && dev->ChargeLimit.limit_pct > 0u) {
                if (!dev->BattCacheValid) {
                    apple_battery_status_t tmpBatt;
                    if (apple_smc_read_battery(&dev->Smc, &tmpBatt) == APPLE_SMC_OK) {
                        dev->LastBatt = tmpBatt;
                        dev->BattCacheValid = TRUE;
                        AppleSmcSyncEl2AcOnline(dev, tmpBatt.ac_online ? TRUE : FALSE);
                    }
                }
                if (dev->BattCacheValid) {
                    cfgSt = apple_charge_limit_update(&dev->ChargeLimit,
                                                      &dev->Smc,
                                                      dev->LastBatt.ac_online,
                                                      dev->LastBatt.soc_pct);
                }
            }
            persistLimit = dev->ChargeLimit.limit_pct;
            WdfWaitLockRelease(dev->SmcLock);
            AppleSmcFlushBattNotify(dev);

            if (cfgSt == APPLE_SMC_OK) {
                AppleSmcPersistChargeLimitRegistry(dev, persistLimit);
                WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
            } else if (cfgSt == APPLE_SMC_ERR_INVALID_ARG) {
                WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            } else {
                WdfRequestComplete(Request, STATUS_DEVICE_DATA_ERROR);
            }
            return;
        }

        case IOCTL_APPLE_POWER_GET_CHARGE_LIMIT: {
            if (OutputBufferLength < sizeof(APPLE_POWER_CHARGE_LIMIT_STATUS)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            PAPPLE_POWER_CHARGE_LIMIT_STATUS outSt = NULL;
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(APPLE_POWER_CHARGE_LIMIT_STATUS),
                                                         (PVOID *)&outSt,
                                                         NULL);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }
            RtlZeroMemory(outSt, sizeof(*outSt));

            WdfWaitLockAcquire(dev->SmcLock, NULL);
            if (dev->SmcReady) {
                if (!dev->ChargeLimit.aclc_probed) {
                    apple_charge_limit_probe_hw(&dev->ChargeLimit, &dev->Smc);
                }
                if (!dev->BattCacheValid) {
                    apple_battery_status_t tmpBatt;
                    if (apple_smc_read_battery(&dev->Smc, &tmpBatt) == APPLE_SMC_OK) {
                        dev->LastBatt = tmpBatt;
                        dev->BattCacheValid = TRUE;
                        AppleSmcSyncEl2AcOnline(dev, tmpBatt.ac_online ? TRUE : FALSE);
                        dev->ChargeLimit.last_soc_pct = tmpBatt.soc_pct;
                        if (!dev->ChargeLimit.ch0c_modified) {
                            dev->ChargeLimit.ch0c_raw = tmpBatt.charge_inhibit;
                        }
                    }
                }
            }
            outSt->Version       = APPLE_POWER_CHARGE_LIMIT_VERSION;
            outSt->LimitPct      = dev->ChargeLimit.limit_pct;
            outSt->HysteresisPct = dev->ChargeLimit.hysteresis_pct;
            outSt->Flags         = dev->ChargeLimit.flags;
            outSt->Inhibiting    = dev->ChargeLimit.inhibiting ? 1u : 0u;
            outSt->Ch0cRaw       = (uint32_t)dev->ChargeLimit.ch0c_raw;
            outSt->AclcRaw       = (uint32_t)dev->ChargeLimit.aclc_raw;
            outSt->SocPct        = dev->BattCacheValid
                                       ? dev->LastBatt.soc_pct
                                       : dev->ChargeLimit.last_soc_pct;
            WdfWaitLockRelease(dev->SmcLock);
            AppleSmcFlushBattNotify(dev);

            WdfRequestCompleteWithInformation(Request,
                                              STATUS_SUCCESS,
                                              sizeof(APPLE_POWER_CHARGE_LIMIT_STATUS));
            return;
        }

        case IOCTL_APPLE_POWER_SET_MAGSAFE_LED: {
            if (!dev->SmcReady) {
                WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
                return;
            }
            if (InputBufferLength < sizeof(APPLE_POWER_MAGSAFE_LED_REQ)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            PAPPLE_POWER_MAGSAFE_LED_REQ inReq = NULL;
            NTSTATUS st = WdfRequestRetrieveInputBuffer(Request,
                                                        sizeof(APPLE_POWER_MAGSAFE_LED_REQ),
                                                        (PVOID *)&inReq,
                                                        NULL);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }
            if (inReq->Version != APPLE_POWER_MAGSAFE_LED_VERSION ||
                inReq->Mode > APPLE_POWER_MAGSAFE_LED_ERROR_BLINK) {
                WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
                return;
            }

            apple_smc_status_t ledSt;
            WdfWaitLockAcquire(dev->SmcLock, NULL);
            ledSt = apple_charge_limit_set_magsafe_led(&dev->ChargeLimit, &dev->Smc, inReq->Mode);
            WdfWaitLockRelease(dev->SmcLock);
            AppleSmcFlushBattNotify(dev);

            if (ledSt == APPLE_SMC_OK) {
                WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
            } else if (ledSt == APPLE_SMC_ERR_KEY_NOT_FND) {
                WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
            } else if (ledSt == APPLE_SMC_ERR_INVALID_ARG) {
                WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            } else {
                WdfRequestComplete(Request, STATUS_DEVICE_DATA_ERROR);
            }
            return;
        }

        default:
            WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
            return;
    }
}

/* ==========================================================================
 * KMDF PrepareHardware / ReleaseHardware / D0Entry / D0Exit for ACPI\APPL0007
 * ========================================================================== */

static BOOLEAN
AppleSmcMapSramCandidate(
    _Inout_ PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_    uint64_t                TargetPa
)
{
    if (TargetPa < 0x100000000ULL || TargetPa >= 0x1000000000ULL) {
        return FALSE;
    }

    /* Reuse ACPI Mmio[1] if it already covers TargetPa..TargetPa + MAX_KEY_DATA_LEN */
    if (Dev->MmioCount >= 2u && Dev->Mmio[1].VirtBase != NULL && Dev->Mmio[1].Length > 0u) {
        uint64_t rBase = (uint64_t)Dev->Mmio[1].PhysBase.QuadPart;
        uint64_t rLen  = (uint64_t)Dev->Mmio[1].Length;
        if (TargetPa >= rBase && (TargetPa - rBase) + APPLE_SMC_MAX_KEY_DATA_LEN <= rLen) {
            if (Dev->DynamicSramMapped && Dev->SramBase != NULL) {
                MmUnmapIoSpace(Dev->SramBase, Dev->SramLength);
                Dev->DynamicSramMapped = FALSE;
            }
            Dev->SramBase     = Dev->Mmio[1].VirtBase;
            Dev->SramPhysBase = rBase;
            Dev->SramLength   = Dev->Mmio[1].Length;
            return TRUE;
        }
    }

    /* Reuse existing dynamic SRAM mapping if it already covers TargetPa */
    if (Dev->DynamicSramMapped && Dev->SramBase != NULL && Dev->SramPhysBase != 0ULL &&
        TargetPa >= Dev->SramPhysBase &&
        (TargetPa - Dev->SramPhysBase) + APPLE_SMC_MAX_KEY_DATA_LEN <= (uint64_t)Dev->SramLength) {
        return TRUE;
    }

    /* Align to 16 KiB Apple Silicon Stage-2 page granularity (map 32 KiB if near boundary) */
    uint64_t pageBase = TargetPa & ~0x3FFFULL;
    uint64_t pageOff  = TargetPa & 0x3FFFULL;
    ULONG    mapSize  = ((pageOff + 0x1000ULL) > 0x4000ULL) ? 0x8000u : 0x4000u;

    PHYSICAL_ADDRESS sramPhys;
    sramPhys.QuadPart = (LONGLONG)pageBase;
    PVOID sramVa = MmMapIoSpaceEx(sramPhys, mapSize, PAGE_READWRITE | PAGE_NOCACHE);
    if (sramVa == NULL) {
        return FALSE;
    }
    if (Dev->DynamicSramMapped && Dev->SramBase != NULL) {
        MmUnmapIoSpace(Dev->SramBase, Dev->SramLength);
    }
    Dev->SramBase          = sramVa;
    Dev->SramPhysBase      = pageBase;
    Dev->SramLength        = mapSize;
    Dev->DynamicSramMapped = TRUE;
    return TRUE;
}

static VOID
AppleSmcAddSramCandidate(
    _Inout_updates_(4) uint64_t *Candidates,
    _Inout_            PULONG    CandCount,
    _In_               uint64_t  Pa
)
{
    if (Pa < 0x100000000ULL || Pa >= 0x1000000000ULL || *CandCount >= 4u) {
        return;
    }
    for (ULONG i = 0u; i < *CandCount; i++) {
        if (Candidates[i] == Pa) {
            return;
        }
    }
    Candidates[*CandCount] = Pa;
    (*CandCount)++;
}

static NTSTATUS
AppleSmcEvtPrepareHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(Device);
    if (dev->DynamicSramMapped && dev->SramBase != NULL) {
        MmUnmapIoSpace(dev->SramBase, dev->SramLength);
        dev->DynamicSramMapped = FALSE;
    }
    for (ULONG i = 0; i < dev->MmioCount; i++) {
        if (dev->Mmio[i].VirtBase != NULL) {
            MmUnmapIoSpace(dev->Mmio[i].VirtBase, dev->Mmio[i].Length);
            dev->Mmio[i].VirtBase = NULL;
            dev->Mmio[i].Length   = 0u;
        }
    }
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    dev->MmioCount         = 0u;
    dev->MailboxBase       = NULL;
    dev->MailboxLength     = 0u;
    dev->SramBase          = NULL;
    dev->SramPhysBase      = 0ULL;
    dev->SramLength        = 0u;
    dev->DynamicSramMapped = FALSE;
    if (dev->BlMmioBase != NULL) {
        MmUnmapIoSpace(dev->BlMmioBase, APPLE_EL2_BL_MMIO_SIZE);
        dev->BlMmioBase = NULL;
    }
    dev->BlMmioValid       = FALSE;
    dev->BlHasFpwm1        = FALSE;
    dev->El2AcSynced       = FALSE;
    dev->SmcReady          = FALSE;
    dev->FanCtrlReady      = FALSE;
    dev->HardwareReady     = FALSE;
    dev->InterruptEnabled  = FALSE;
    ExReInitializeRundownProtection(&dev->BattClassRundown);
    dev->RxRingHead        = 0u;
    dev->RxRingTail        = 0u;
    dev->RxRingCount       = 0u;
    dev->AsyncNoteHead     = 0u;
    dev->AsyncNoteTail     = 0u;
    dev->AsyncNoteCount    = 0u;
    dev->BatteryTag        = BATTERY_TAG_INVALID;
    dev->LastAlsLux        = 0u;
    dev->AlsValid          = FALSE;
    dev->LastWrittenKbdBl  = 0u;
    dev->PollSubtick       = 0u;
    (void)InterlockedExchange(&dev->PendingTouchIdPress, 0);
    (void)InterlockedExchange(&dev->PendingTouchIdRelease, 0);
    (void)InterlockedExchange(&dev->LastAsyncTouchIdState, 0);
    (void)InterlockedExchange(&dev->PendingPowerRefresh, 0);
    (void)InterlockedExchange(&dev->PowerRefreshAllowFollowup, 0);
    dev->LastAcpiThermUpdateMs = 0ULL;
    RtlZeroMemory(&dev->Smc, sizeof(dev->Smc));
    RtlZeroMemory(&dev->FanCtrl, sizeof(dev->FanCtrl));
    apple_fan_ctrl_default_config(&dev->FanCtrl.cfg);
    apple_thermal_acpi_filter_init(&dev->AcpiThermFilter);
    apple_kbd_auto_bl_init(&dev->KbdAutoBl, dev->AutoBacklightEnabled != FALSE);

    /* Load optional registry settings:
     *   - TouchIdPowerButton DWORD (default 1 = enabled)
     *   - ChargeLimitPct     DWORD (default 0 = disabled / standard 100%) */
    ULONG touchIdReg = 1u;
    ULONG regTmp = 0u;
    if (AppleSmcQueryRegDword(dev, L"TouchIdPowerButton", &regTmp)) {
        touchIdReg = regTmp;
    }
    apple_smc_pwrbtn_init(&dev->PwrBtn,
                          (touchIdReg != 0u),
                          APPLE_SMC_PWRBTN_DEFAULT_DEBOUNCE_MS);

    apple_charge_limit_init(&dev->ChargeLimit);
    ULONG regChargeLimit = 0u;
    if (AppleSmcQueryRegDword(dev, L"ChargeLimitPct", &regChargeLimit) &&
        (regChargeLimit == 0u ||
         (regChargeLimit >= APPLE_SMC_CHARGE_LIMIT_MIN_PCT &&
          regChargeLimit <= APPLE_SMC_CHARGE_LIMIT_MAX_PCT))) {
        (void)apple_charge_limit_configure(&dev->ChargeLimit,
                                           NULL,
                                           (uint32_t)regChargeLimit,
                                           APPLE_SMC_CHARGE_LIMIT_DEFAULT_HYST_PCT,
                                           APPLE_SMC_CHARGE_LIMIT_FLAG_SYNC_LED);
    }

    /* 1. Map Unified EL2 Sensor & Control Page @ 0xF4008000 FIRST (BEFORE SMC attach!).
     *    Provides live SMC shmem PA (+0x38/+0x3C) AND ensures EL2 FPWM1 keyboard backlight,
     *    ALS lux, Lid state, and temp/AC telemetry work even if SMC RTKit attach fails. */
    uint64_t el2ShmemPa = 0ULL;
    {
        PHYSICAL_ADDRESS blPhys;
        blPhys.QuadPart = (LONGLONG)APPLE_EL2_BL_MMIO_PA;
        PVOID blVa = MmMapIoSpaceEx(blPhys, APPLE_EL2_BL_MMIO_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (blVa != NULL) {
            ULONG caps = READ_REGISTER_ULONG((PULONG)((PUCHAR)blVa + APPLE_EL2_BL_OFF_CAPS));
            if ((caps & APPLE_EL2_BL_MAGIC_MASK) == APPLE_EL2_BL_MAGIC_VAL) {
                dev->BlMmioBase  = blVa;
                dev->BlMmioValid = TRUE;
                dev->BlHasFpwm1  = ((caps & APPLE_EL2_BL_CAP_KBD_FPWM1) != 0u) ? TRUE : FALSE;
                ULONG shLo = READ_REGISTER_ULONG((PULONG)((PUCHAR)blVa + APPLE_EL2_BL_OFF_SMC_SHMEM_LO));
                ULONG shHi = READ_REGISTER_ULONG((PULONG)((PUCHAR)blVa + APPLE_EL2_BL_OFF_SMC_SHMEM_HI));
                uint64_t cand = ((uint64_t)shHi << 32) | (uint64_t)shLo;
                if (cand >= 0x100000000ULL && cand < 0x1000000000ULL) {
                    el2ShmemPa = cand;
                }
            } else {
                MmUnmapIoSpace(blVa, APPLE_EL2_BL_MMIO_SIZE);
            }
        }
    }

    /* 2. Map ACPI MMIO resources for SMC0 (ASC / Mailbox + optional SRAM window)
     *    and capture optional I2A recv-not-empty interrupt resource (SPI 502/999; rejecting legacy 499/996). */
    PCM_PARTIAL_RESOURCE_DESCRIPTOR rawIrqDesc = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR transIrqDesc = NULL;
    for (ULONG i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc->Type == CmResourceTypeMemory && desc->u.Memory.Length > 0u &&
            dev->MmioCount < APPLE_POWER_MAX_MMIO_REGIONS) {
            PVOID va = MmMapIoSpaceEx(desc->u.Memory.Start,
                                      desc->u.Memory.Length,
                                      PAGE_READWRITE | PAGE_NOCACHE);
            if (va == NULL) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            dev->Mmio[dev->MmioCount].PhysBase = desc->u.Memory.Start;
            dev->Mmio[dev->MmioCount].Length   = desc->u.Memory.Length;
            dev->Mmio[dev->MmioCount].VirtBase = va;
            dev->MmioCount++;
        } else if (desc->Type == CmResourceTypeInterrupt && transIrqDesc == NULL) {
            transIrqDesc = desc;
            rawIrqDesc   = WdfCmResourceListGetDescriptor(ResourcesRaw, i);
        }
    }

    /* Region 0: either full SMC ASC wrapper (Length >= 0x10000, mailbox at +0x8000)
     * or direct mailbox BAR (Length < 0x10000, mailbox at +0x0000). */
    if (dev->MmioCount > 0u) {
        if (dev->Mmio[0].Length >= 0x10000u) {
            dev->MailboxBase   = (uint8_t *)dev->Mmio[0].VirtBase + 0x8000u;
            dev->MailboxLength = dev->Mmio[0].Length - 0x8000u;
        } else if (dev->Mmio[0].Length >= APPLE_ASC_MBOX_MIN_LENGTH) {
            dev->MailboxBase   = dev->Mmio[0].VirtBase;
            dev->MailboxLength = dev->Mmio[0].Length;
        }
    }

    /* Select SoC-specific thermal curve (M4 T8132 uses 94/102/108/112 C fanless curve)
     * before SMC attach so both live FanCtrl and degraded EL2 fallback use the right curve. */
    const apple_smc_soc_profile_t *smcProf = NULL;
    if (dev->MmioCount > 0u) {
        smcProf = apple_smc_lookup_profile_by_pa((uint64_t)dev->Mmio[0].PhysBase.QuadPart);
    }
    apple_fan_pid_config_t socFanCfg;
    apple_fan_ctrl_config_for_soc(&socFanCfg, (smcProf != NULL) ? smcProf->soc_chip_id : 0u);
    dev->FanCtrl.cfg = socFanCfg;

    /* 3. Warm-attach to already-running SMC RTKit (NEVER resets ASC / m1n1 MTP GPIO gP08).
     *    Try SRAM shmem candidates in strict priority order before SMC_CMD_INITIALIZE:
     *      (a) EL2 published shmem PA (+0x38/+0x3C)
     *      (b) ACPI Mmio[1] if present
     *      (c) Known SoC SRAM PAs (T8112 real 0x23FE6E000 first, then 0x23E050000; T6041 0x50C050000)
     *      (d) Idempotent SMC_CMD_INITIALIZE into a scratch struct (never wipes working state). */
    if (dev->MailboxBase != NULL && dev->MailboxLength >= APPLE_ASC_MBOX_MIN_LENGTH) {
        uint64_t candidates[4] = { 0ULL, 0ULL, 0ULL, 0ULL };
        ULONG    candCount = 0u;

        AppleSmcAddSramCandidate(candidates, &candCount, el2ShmemPa);
        if (dev->MmioCount >= 2u && dev->Mmio[1].VirtBase != NULL && dev->Mmio[1].Length > 0u) {
            AppleSmcAddSramCandidate(candidates, &candCount, (uint64_t)dev->Mmio[1].PhysBase.QuadPart);
        }

        if (smcProf != NULL) {
            if (smcProf->shmem_pa_hint != 0ULL) {
                AppleSmcAddSramCandidate(candidates, &candCount, smcProf->shmem_pa_hint);
            }
            AppleSmcAddSramCandidate(candidates, &candCount, smcProf->sram_base);
        } else if (candCount == 0u) {
            AppleSmcAddSramCandidate(candidates, &candCount, APPLE_SMC_T8112_SHMEM_PA);
            AppleSmcAddSramCandidate(candidates, &candCount, APPLE_SMC_T8112_SRAM_BASE);
        }

        apple_smc_transport_ops_t ops;
        RtlZeroMemory(&ops, sizeof(ops));
        ops.send_msg        = AppleSmcSendMsg;
        ops.recv_msg        = AppleSmcRecvMsg;
        ops.shmem_read      = AppleSmcShmemRead;
        ops.shmem_write     = AppleSmcShmemWrite;
        ops.on_notification = AppleSmcOnNotification;
        ops.ctx             = dev;
        ops.udelay          = AppleSmcUdelay;

        BOOLEAN mboxAlive = FALSE;
        BOOLEAN shmemVerified = FALSE;

        for (ULONG c = 0u; c < candCount; c++) {
            uint64_t candPa = candidates[c];
            if (!AppleSmcMapSramCandidate(dev, candPa)) {
                continue;
            }
            if (!mboxAlive) {
                if (apple_smc_attach_running(&dev->Smc, &ops, candPa) != APPLE_SMC_OK) {
                    /* Mailbox did not respond to #KEY probe; skip remaining SRAM candidates. */
                    break;
                }
                mboxAlive = TRUE;
            } else {
                dev->Smc.shmem_addr = candPa;
            }

            if (apple_smc_resolve_shmem_in_window(&dev->Smc,
                                                  dev->SramPhysBase,
                                                  (size_t)dev->SramLength) == APPLE_SMC_OK) {
                shmemVerified = TRUE;
                break;
            }
        }

        if (!shmemVerified) {
            /* Last-resort idempotent SMC_CMD_INITIALIZE on a scratch context so a rejected
             * duplicate init on an already-booted SMC never corrupts dev->Smc. */
            apple_smc_dev_t initDev;
            if (apple_smc_attach_running(&initDev, &ops, 0ULL) == APPLE_SMC_OK &&
                initDev.shmem_addr >= 0x100000000ULL &&
                AppleSmcMapSramCandidate(dev, initDev.shmem_addr)) {
                dev->Smc      = initDev;
                shmemVerified = TRUE;
            }
        }

        if (shmemVerified && dev->Smc.initialized) {
            dev->SmcReady = TRUE;
        }
    }

    if (dev->SmcReady) {
        if (apple_fan_ctrl_init(&dev->FanCtrl, &dev->Smc, &socFanCfg) == APPLE_SMC_OK) {
            dev->FanCtrlReady = TRUE;
        } else {
            /* Fan controller init degraded: hold safe 70% balanced clock (not 30%). */
            ApplePepApplyGlobalThermalCeiling(APPLE_SMC_ATTACH_FAIL_CEILING_PCT);
        }

        /* Enable SMC async HID/button/lid notifications (NTAP = 1), probe CH0C/ACLC,
         * and seed initial Touch ID bHLD baseline so boot-hold never fires a spurious PWRB. */
        (void)apple_smc_enable_notifications(&dev->Smc);
        apple_charge_limit_probe_hw(&dev->ChargeLimit, &dev->Smc);
        bool initBtnHeld = false;
        if (apple_smc_read_pwrbtn_held(&dev->Smc, &initBtnHeld) == APPLE_SMC_OK) {
            apple_smc_pwrbtn_seed_baseline(&dev->PwrBtn, initBtnHeld);
        }

        /* 4. Connect optional WDFINTERRUPT ONLY when ACPI provides a valid I2A recv-not-empty
         *    IRQ (e.g. T8112 SPI 502 / T6041 SPI 999). Legacy DSDTs that pass IRQ_BASE (499/996,
         *    which is A2I send-empty — permanently level-high when idle!) MUST NOT be connected,
         *    otherwise CPU0 suffers a 25k-99k IRQs/sec unclaimed level-triggered storm! */
        uint64_t smcBarPa = (dev->MmioCount > 0u) ? (uint64_t)dev->Mmio[0].PhysBase.QuadPart : 0ULL;
        if (rawIrqDesc != NULL && transIrqDesc != NULL && dev->Interrupt == NULL &&
            apple_smc_is_valid_rx_irq(smcBarPa, rawIrqDesc->u.Interrupt.Vector)) {
            WDF_INTERRUPT_CONFIG irqCfg;
            WDF_INTERRUPT_CONFIG_INIT(&irqCfg, AppleSmcEvtInterruptIsr, AppleSmcEvtInterruptDpc);
            irqCfg.EvtInterruptEnable  = AppleSmcEvtInterruptEnable;
            irqCfg.EvtInterruptDisable = AppleSmcEvtInterruptDisable;
            irqCfg.InterruptRaw        = rawIrqDesc;
            irqCfg.InterruptTranslated = transIrqDesc;
            (void)WdfInterruptCreate(Device, &irqCfg, WDF_NO_OBJECT_ATTRIBUTES, &dev->Interrupt);
        }
    } else {
        /* Graceful degraded mode if SMC RTKit is unavailable: hold safe 70% balanced clock
         * (NOT crippling 30%) while EL2 thermal/backlight/ALS/lid telemetry remains live. */
        ApplePepApplyGlobalThermalCeiling(APPLE_SMC_ATTACH_FAIL_CEILING_PCT);
    }

    dev->HardwareReady = (dev->SmcReady || dev->BlMmioValid) ? TRUE : FALSE;

    /* Preserve boot FPWM1 keyboard backlight level (e.g. 128 from EL2 m1n1) or persisted
     * KbdBacklightLevel registry DWORD AFTER apple_smc_init() so D0Entry never zeroes it. */
    if (dev->HardwareReady) {
        ULONG regKbdLvl = 0u;
        BOOLEAN haveRegKbd = (AppleSmcQueryRegDword(dev, L"KbdBacklightLevel", &regKbdLvl) &&
                              regKbdLvl <= 255u)
                                 ? TRUE
                                 : FALSE;
        uint8_t bootLvl = 0u;
        BOOLEAN haveBootLvl = FALSE;

        if (haveRegKbd) {
            bootLvl     = (uint8_t)regKbdLvl;
            haveBootLvl = TRUE;
        } else if (dev->BlMmioValid && dev->BlMmioBase != NULL && dev->BlHasFpwm1) {
            ULONG raw = READ_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD));
            if (raw != 0xFFFFFFFFu) {
                bootLvl     = (raw > 255u) ? (uint8_t)255u : (uint8_t)raw;
                haveBootLvl = TRUE;
            }
        } else if (dev->SmcReady) {
            uint8_t smcLvl = 0u;
            if (apple_smc_get_kbd_backlight(&dev->Smc, &smcLvl) == APPLE_SMC_OK) {
                bootLvl     = smcLvl;
                haveBootLvl = TRUE;
            }
        }
        if (!haveBootLvl && dev->BlMmioValid && dev->BlMmioBase != NULL) {
            ULONG raw = READ_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD));
            if (raw != 0xFFFFFFFFu) {
                bootLvl     = (raw > 255u) ? (uint8_t)255u : (uint8_t)raw;
                haveBootLvl = TRUE;
            }
        }

        if (haveBootLvl) {
            dev->Smc.kbd_bl_level       = bootLvl;
            dev->Smc.kbd_bl_saved_level = bootLvl;
            dev->Smc.kbd_bl_level_valid = true;
            dev->LastWrittenKbdBl       = (uint32_t)bootLvl;
            if (haveRegKbd) {
                (void)AppleSmcSetKbdBacklightWithEl2Fallback(
                    dev, bootLvl, (uint16_t)APPLE_SMC_KBD_BL_DEFAULT_FADE_MS);
            }
        }
    }

    /* 5. Initialize Modern Standby (S0ix / DRIPS) & Lid-Closed Sleep Engine
     *    BEFORE PoRegisterPowerSettingCallback (which delivers an initial sync callback). */
    {
        apple_sleep_platform_ops_t sleepOps;
        RtlZeroMemory(&sleepOps, sizeof(sleepOps));
        sleepOps.hvc_call                  = AppleSleepOpHvcCall;
        sleepOps.set_kbd_backlight_suspend = AppleSleepOpSetKbdBacklight;
        sleepOps.set_dvfs_standby_floor    = AppleSleepOpSetDvfsFloor;
        sleepOps.get_display_bl            = AppleSleepOpGetDisplayBl;
        sleepOps.set_display_bl            = AppleSleepOpSetDisplayBl;
        sleepOps.ctx                       = dev;

        apple_sleep_telemetry_t initTelem;
        WdfWaitLockAcquire(dev->SmcLock, NULL);
        (void)apple_sleep_init(&dev->SleepEngine, &sleepOps, NULL);
        apple_sleep_get_telemetry(&dev->SleepEngine, &initTelem);
        WdfWaitLockRelease(dev->SmcLock);

        (void)InterlockedExchangePointer((volatile PVOID *)&g_ActiveSmcCtx, dev);
        AppleSmcPublishSleepRegistry(dev, &initTelem);

        PDEVICE_OBJECT wdmDev = WdfDeviceWdmGetDeviceObject(Device);
        if (wdmDev != NULL) {
            if (dev->PowerCbLowPowerEpoch == NULL) {
                (void)PoRegisterPowerSettingCallback(wdmDev,
                                                     &APPLE_GUID_LOW_POWER_EPOCH,
                                                     AppleSmcPowerSettingCallback,
                                                     dev,
                                                     &dev->PowerCbLowPowerEpoch);
            }
            if (dev->PowerCbDisplayState == NULL) {
                (void)PoRegisterPowerSettingCallback(wdmDev,
                                                     &APPLE_GUID_CONSOLE_DISPLAY_STATE,
                                                     AppleSmcPowerSettingCallback,
                                                     dev,
                                                     &dev->PowerCbDisplayState);
            }
            if (dev->PowerCbLidSwitch == NULL) {
                (void)PoRegisterPowerSettingCallback(wdmDev,
                                                     &APPLE_GUID_LIDSWITCH_STATE_CHANGE,
                                                     AppleSmcPowerSettingCallback,
                                                     dev,
                                                     &dev->PowerCbLidSwitch);
            }
        }
    }

    if (dev->SmcReady) {
        dev->BatteryTag = 1u;

        BATTERY_MINIPORT_INFO_V1_1 battInfo;
        RtlZeroMemory(&battInfo, sizeof(battInfo));
        battInfo.MajorVersion        = BATTERY_CLASS_MAJOR_VERSION;
        battInfo.MinorVersion        = BATTERY_CLASS_MINOR_VERSION_1;
        battInfo.Context             = dev;
        battInfo.QueryTag            = AppleBattQueryTag;
        battInfo.QueryInformation    = AppleBattQueryInformation;
        battInfo.SetInformation      = AppleBattSetInformation;
        battInfo.QueryStatus         = AppleBattQueryStatus;
        battInfo.SetStatusNotify     = AppleBattSetStatusNotify;
        battInfo.DisableStatusNotify = AppleBattDisableStatusNotify;
        battInfo.Pdo                 = WdfDeviceWdmGetPhysicalDevice(Device);
        battInfo.Fdo                 = WdfDeviceWdmGetDeviceObject(Device);

        PVOID classHandle = NULL;
        NTSTATUS status = BatteryClassInitializeDevice((PBATTERY_MINIPORT_INFO)&battInfo,
                                                       &classHandle);
        if (NT_SUCCESS(status) && classHandle != NULL) {
            (void)InterlockedExchangePointer((volatile PVOID *)&dev->BattClassHandle, classHandle);
        } else {
            (void)InterlockedExchangePointer((volatile PVOID *)&dev->BattClassHandle, NULL);
            /* Keep thermal & fan control alive even if battery class reg fails (e.g. desktop Mac) */
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS
AppleSmcEvtD0Entry(
    _In_ WDFDEVICE              Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
)
{
    UNREFERENCED_PARAMETER(PreviousState);

    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(Device);
    (void)InterlockedExchange(&dev->InD0, 1);

    if (dev->HardwareReady) {
        /* Refresh lid state and smoothly restore saved keyboard backlight if lid is open */
        WdfWaitLockAcquire(dev->SmcLock, NULL);
        if (dev->SmcReady) {
            (void)apple_smc_enable_notifications(&dev->Smc);
            bool resumeBtnHeld = false;
            if (apple_smc_read_pwrbtn_held(&dev->Smc, &resumeBtnHeld) == APPLE_SMC_OK) {
                apple_smc_pwrbtn_seed_baseline(&dev->PwrBtn, resumeBtnHeld);
            }
            bool lidClosed = (dev->LidClosed != FALSE);
            if (apple_smc_read_lid_state(&dev->Smc, &lidClosed) == APPLE_SMC_OK) {
                dev->LidClosed = lidClosed ? TRUE : FALSE;
            }
            if (dev->Smc.lid_valid && dev->BlMmioValid && dev->BlMmioBase != NULL) {
                WRITE_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_LID_CLOSED),
                                     dev->LidClosed ? 1u : 0u);
            }
            /* Refresh live battery/AC state immediately on boot/resume and sync EL2 0xF4008024
             * (fires GED0 SPI 716 even on unpatched m1n1 when booting/waking on battery). */
            apple_battery_status_t initBatt;
            if (apple_smc_read_battery(&dev->Smc, &initBatt) == APPLE_SMC_OK) {
                BOOLEAN prevValid = dev->BattCacheValid;
                uint32_t prevPowerState = dev->LastBatt.power_state;
                uint32_t prevCapMwh = dev->LastBatt.capacity_mwh;
                dev->LastBatt = initBatt;
                dev->BattCacheValid = TRUE;
                AppleSmcSyncEl2AcOnline(dev, initBatt.ac_online ? TRUE : FALSE);
                if (apple_smc_battery_should_notify(dev->NotifyEnabled != FALSE,
                                                    dev->NotifySettings.PowerState,
                                                    dev->NotifySettings.LowCapacity,
                                                    dev->NotifySettings.HighCapacity,
                                                    prevValid != FALSE,
                                                    prevPowerState,
                                                    prevCapMwh,
                                                    initBatt.power_state,
                                                    initBatt.capacity_mwh)) {
                    (void)InterlockedExchange(&dev->PendingBattNotify, 1);
                }
            } else if (dev->BattCacheValid) {
                AppleSmcSyncEl2AcOnline(dev, dev->LastBatt.ac_online ? TRUE : FALSE);
            }
        } else {
            BOOLEAN el2Lid = FALSE;
            if (AppleSmcReadEl2LidState(dev, &el2Lid)) {
                dev->LidClosed = el2Lid;
            }
        }
        if (!dev->LidClosed) {
            if (dev->SleepEngine.initialized && apple_sleep_is_in_standby(&dev->SleepEngine)) {
                apple_sleep_batt_sample_t battSample;
                AppleSmcBuildBattSampleLocked(dev, &battSample);
                (void)apple_sleep_trigger_wake(&dev->SleepEngine,
                                               APPLE_SLEEP_WAKE_LID_OPEN,
                                               AppleSmcNowMs(),
                                               &battSample);
            } else if (dev->Smc.kbd_bl_suspended) {
                (void)AppleSmcResumeKbdBacklightWithEl2Fallback(
                    dev, (uint16_t)APPLE_SMC_KBD_BL_WAKE_FADE_MS);
            }
        }
        apple_sleep_telemetry_t sleepTelem;
        BOOLEAN publishSleep = FALSE;
        BOOLEAN inStandby = FALSE;
        apple_thermal_acpi_filter_init(&dev->AcpiThermFilter);
        dev->LastAcpiThermUpdateMs = 0ULL;
        if (dev->SleepEngine.initialized) {
            apple_sleep_get_telemetry(&dev->SleepEngine, &sleepTelem);
            inStandby = apple_sleep_is_in_standby(&dev->SleepEngine) ? TRUE : FALSE;
            publishSleep = TRUE;
        }
        WdfWaitLockRelease(dev->SmcLock);
        AppleSmcFlushBattNotify(dev);
        if (publishSleep) {
            AppleSmcPublishSleepRegistry(dev, &sleepTelem);
        }

        dev->PollSubtick = 0u;
        AppleSmcArmPollTimer(dev, inStandby);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleSmcEvtD0Exit(
    _In_ WDFDEVICE              Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
)
{
    UNREFERENCED_PARAMETER(TargetState);

    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(Device);
    (void)InterlockedExchange(&dev->InD0, 0);

    if (dev->ThermalTimer != NULL) {
        /* Double-stop after clearing InD0 eliminates one-shot re-arm race cleanly. */
        WdfTimerStop(dev->ThermalTimer, TRUE);
        WdfTimerStop(dev->ThermalTimer, TRUE);
    }
    if (dev->PowerRefreshTimer != NULL) {
        WdfTimerStop(dev->PowerRefreshTimer, TRUE);
        WdfTimerStop(dev->PowerRefreshTimer, TRUE);
    }
    if (dev->IrqWorkItem != NULL) {
        WdfWorkItemFlush(dev->IrqWorkItem);
    }
    if (dev->SleepEpochWorkItem != NULL) {
        WdfWorkItemFlush(dev->SleepEpochWorkItem);
    }

    /* Save & smoothly fade keyboard backlight to 0, fail-safe restore CH0C=0 & ACLC=0
     * (so MacBook can NEVER be left unable to charge!), and return active fans to SMC
     * firmware automatic control before D3 sleep/shutdown (NEVER resets SMC ASC CPU). */
    if (dev->HardwareReady) {
        WdfWaitLockAcquire(dev->SmcLock, NULL);
        (void)AppleSmcSuspendKbdBacklightWithEl2Fallback(
            dev, (uint16_t)APPLE_SMC_KBD_BL_SLEEP_FADE_MS);
        if (dev->SmcReady) {
            (void)apple_charge_limit_failsafe_restore(&dev->ChargeLimit, &dev->Smc);
        }
        if (dev->SmcReady && dev->FanCtrlReady) {
            (void)apple_fan_ctrl_restore_auto(&dev->FanCtrl, &dev->Smc);
        }
        WdfWaitLockRelease(dev->SmcLock);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleSmcEvtReleaseHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(Device);
    (void)InterlockedExchange(&dev->InD0, 0);
    (void)InterlockedCompareExchangePointer((volatile PVOID *)&g_ActiveSmcCtx, NULL, dev);

    if (dev->PowerCbLowPowerEpoch != NULL) {
        (void)PoUnregisterPowerSettingCallback(dev->PowerCbLowPowerEpoch);
        dev->PowerCbLowPowerEpoch = NULL;
    }
    if (dev->PowerCbDisplayState != NULL) {
        (void)PoUnregisterPowerSettingCallback(dev->PowerCbDisplayState);
        dev->PowerCbDisplayState = NULL;
    }
    if (dev->PowerCbLidSwitch != NULL) {
        (void)PoUnregisterPowerSettingCallback(dev->PowerCbLidSwitch);
        dev->PowerCbLidSwitch = NULL;
    }

    if (dev->ThermalTimer != NULL) {
        /* Double-stop after clearing InD0 eliminates one-shot re-arm race cleanly. */
        WdfTimerStop(dev->ThermalTimer, TRUE);
        WdfTimerStop(dev->ThermalTimer, TRUE);
    }
    if (dev->PowerRefreshTimer != NULL) {
        WdfTimerStop(dev->PowerRefreshTimer, TRUE);
        WdfTimerStop(dev->PowerRefreshTimer, TRUE);
    }
    if (dev->IrqWorkItem != NULL) {
        WdfWorkItemFlush(dev->IrqWorkItem);
    }
    if (dev->SleepEpochWorkItem != NULL) {
        WdfWorkItemFlush(dev->SleepEpochWorkItem);
    }

    /* Delete dynamically-created WDFINTERRUPT after quiescing so PnP rebalance/restart
     * never leaks stale translated interrupt bindings across Release -> Prepare cycles. */
    if (dev->Interrupt != NULL) {
        WdfObjectDelete(dev->Interrupt);
        dev->Interrupt = NULL;
    }
    dev->InterruptEnabled = FALSE;

    /* Release any active PEP DVFS standby floor clamp before unloading */
    ApplePepSetStandbyFloor(FALSE);

    if (dev->HardwareReady) {
        WdfWaitLockAcquire(dev->SmcLock, NULL);
        (void)AppleSmcSuspendKbdBacklightWithEl2Fallback(
            dev, (uint16_t)APPLE_SMC_KBD_BL_SLEEP_FADE_MS);
        if (dev->SmcReady) {
            (void)apple_charge_limit_failsafe_restore(&dev->ChargeLimit, &dev->Smc);
        }
        if (dev->SmcReady && dev->FanCtrlReady) {
            (void)apple_fan_ctrl_restore_auto(&dev->FanCtrl, &dev->Smc);
        }
        dev->SmcReady      = FALSE;
        dev->FanCtrlReady  = FALSE;
        dev->HardwareReady = FALSE;
        WdfWaitLockRelease(dev->SmcLock);
    }

    ExWaitForRundownProtectionRelease(&dev->BattClassRundown);
    ExRundownCompleted(&dev->BattClassRundown);
    PVOID classHandle = InterlockedExchangePointer(
        (volatile PVOID *)&dev->BattClassHandle, NULL);
    if (classHandle != NULL) {
        BatteryClassUnload(classHandle);
    }

    if (dev->BlMmioBase != NULL) {
        MmUnmapIoSpace(dev->BlMmioBase, APPLE_EL2_BL_MMIO_SIZE);
        dev->BlMmioBase  = NULL;
        dev->BlMmioValid = FALSE;
        dev->BlHasFpwm1  = FALSE;
    }

    if (dev->DynamicSramMapped && dev->SramBase != NULL) {
        MmUnmapIoSpace(dev->SramBase, dev->SramLength);
        dev->DynamicSramMapped = FALSE;
    }
    dev->SramBase      = NULL;
    dev->SramPhysBase  = 0ULL;
    dev->SramLength    = 0u;
    dev->MailboxBase   = NULL;
    dev->MailboxLength = 0u;

    for (ULONG i = 0; i < dev->MmioCount; i++) {
        if (dev->Mmio[i].VirtBase != NULL) {
            MmUnmapIoSpace(dev->Mmio[i].VirtBase, dev->Mmio[i].Length);
            dev->Mmio[i].VirtBase = NULL;
            dev->Mmio[i].Length   = 0u;
        }
    }
    dev->MmioCount = 0u;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcBattDeviceAdd(
    _In_    WDFDRIVER       Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleSmcEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleSmcEvtReleaseHardware;
    pnp.EvtDeviceD0Entry         = AppleSmcEvtD0Entry;
    pnp.EvtDeviceD0Exit          = AppleSmcEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    /* Device security for \\.\ApplePowerSMC (SYSTEM/Admins GA + Authenticated Users GRGW
     * so non-admin tray keyboard-backlight sliders work cleanly) is applied declaratively
     * on the ACPI\APPL0007 PDO via ApplePower.inf [ApplePower_Smc_Install.NT.HW] HKR,,Security
     * so this PnP FDO stays unnamed (no restart collision, no wdmsec.lib dependency). */

    /* Register WDM preprocess callback for IRP_MJ_DEVICE_CONTROL so BatteryClassIoctl
     * handles battery IOCTLs safely prior to KMDF request ownership. */
    NTSTATUS status = WdfDeviceInitAssignWdmIrpPreprocessCallback(DeviceInit,
                                                                  AppleSmcWdmIoctlPreprocess,
                                                                  IRP_MJ_DEVICE_CONTROL,
                                                                  NULL,
                                                                  0);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_SMC_BATT_CONTEXT);
    attrs.EvtCleanupCallback = AsiWinVlinkOnPnpDeviceCleanup;

    WDFDEVICE device = NULL;
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    AsiWinVlinkOnPnpDeviceCreated(Driver);

    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(device);
    dev->Device               = device;
    dev->BatteryTag           = BATTERY_TAG_INVALID;
    dev->PendingLowPowerEpoch = -1;
    apple_smc_pwrbtn_init(&dev->PwrBtn, true, APPLE_SMC_PWRBTN_DEFAULT_DEBOUNCE_MS);
    apple_charge_limit_init(&dev->ChargeLimit);
    apple_kbd_auto_bl_init(&dev->KbdAutoBl, false);
    KeInitializeEvent(&dev->RxEvent, SynchronizationEvent, FALSE);

    WDF_WORKITEM_CONFIG wiCfg;
    WDF_WORKITEM_CONFIG_INIT(&wiCfg, AppleSmcEvtIrqWorkItem);
    WDF_OBJECT_ATTRIBUTES wiAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
    wiAttrs.ParentObject = device;
    status = WdfWorkItemCreate(&wiCfg, &wiAttrs, &dev->IrqWorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_WORKITEM_CONFIG sleepWiCfg;
    WDF_WORKITEM_CONFIG_INIT(&sleepWiCfg, AppleSmcEvtSleepEpochWorkItem);
    WDF_OBJECT_ATTRIBUTES sleepWiAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&sleepWiAttrs);
    sleepWiAttrs.ParentObject = device;
    status = WdfWorkItemCreate(&sleepWiCfg, &sleepWiAttrs, &dev->SleepEpochWorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = device;
    status = WdfWaitLockCreate(&lockAttrs, &dev->SmcLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Start rundown ref in completed state until PrepareHardware activates it. */
    ExInitializeRundownProtection(&dev->BattClassRundown);
    ExWaitForRundownProtectionRelease(&dev->BattClassRundown);
    ExRundownCompleted(&dev->BattClassRundown);

    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.EvtIoDeviceControl = AppleSmcEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES qAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&qAttrs);
    qAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &qCfg, &qAttrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* KMDF requires one-shot (Period == 0) for WdfExecutionLevelPassive timers;
     * periodic + passive returns STATUS_NOT_SUPPORTED (0xC00000BB). Re-armed in callback. */
    WDF_TIMER_CONFIG tCfg;
    WDF_TIMER_CONFIG_INIT(&tCfg, AppleSmcThermalTimerFunc);
    WDF_OBJECT_ATTRIBUTES tAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&tAttrs);
    tAttrs.ParentObject = device;
    tAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&tCfg, &tAttrs, &dev->ThermalTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG prCfg;
    WDF_TIMER_CONFIG_INIT(&prCfg, AppleSmcPowerRefreshTimerFunc);
    WDF_OBJECT_ATTRIBUTES prAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&prAttrs);
    prAttrs.ParentObject = device;
    prAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&prCfg, &prAttrs, &dev->PowerRefreshTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Publish Windows Thermal Zone + ApplePower SMC user-mode interfaces */
    (void)WdfDeviceCreateDeviceInterface(device, &GUID_DEVICE_THERMAL_ZONE, NULL);
    (void)WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_POWER_SMC, NULL);

    UNICODE_STRING symLink;
    RtlInitUnicodeString(&symLink, L"\\DosDevices\\ApplePowerSMC");
    (void)WdfDeviceCreateSymbolicLink(device, &symLink);
    return STATUS_SUCCESS;
}

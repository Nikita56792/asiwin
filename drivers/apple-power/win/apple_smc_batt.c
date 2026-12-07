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
#define APPLE_SMC_RECV_WAIT_100NS   (-10000LL) /* 1 ms relative event/sleep timeout */
#define APPLE_SMC_THERMAL_PERIOD_MS 1000u
#define APPLE_SMC_DEFAULT_SRAM_SIZE 0x4000u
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
    WDFWAITLOCK              ClassInitLock;
    WDFTIMER                 ThermalTimer;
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
    BOOLEAN                  SmcReady;          /* SMC RTKit mailbox + SRAM shmem verified live */
    BOOLEAN                  FanCtrlReady;      /* apple_fan_ctrl_init succeeded on live SMC */
    BOOLEAN                  HardwareReady;     /* SmcReady || BlMmioValid */
    volatile LONG            InD0;

    /* Portable freestanding SMC + Fan PID state */
    apple_smc_dev_t          Smc;
    apple_fan_ctrl_t         FanCtrl;
    apple_battery_status_t   LastBatt;
    apple_thermal_snapshot_t LastTherm;
    BOOLEAN                  LidClosed;
    uint32_t                 LastAlsLux;
    BOOLEAN                  AlsValid;
    BOOLEAN                  AutoBacklightEnabled;

    /* Windows Battery Miniclass state */
    PVOID                    BattClassHandle;
    ULONG                    BatteryTag;
    BATTERY_NOTIFY           NotifySettings;
    BOOLEAN                  NotifyEnabled;
    BOOLEAN                  BattCacheValid;
    BOOLEAN                  ThermCacheValid;
    volatile LONG            PendingBattNotify;
} APPLE_SMC_BATT_CONTEXT, *PAPPLE_SMC_BATT_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SMC_BATT_CONTEXT, AppleSmcGetContext)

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

static void
AppleSmcFlushBattNotify(
    _In_ PAPPLE_SMC_BATT_CONTEXT Dev
)
{
    if (Dev == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    if (InterlockedExchange(&Dev->PendingBattNotify, 0) != 0) {
        WdfWaitLockAcquire(Dev->ClassInitLock, NULL);
        if (Dev->BattClassHandle != NULL) {
            BatteryClassStatusNotify(Dev->BattClassHandle);
        }
        WdfWaitLockRelease(Dev->ClassInitLock);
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
    if (((NotificationCode >> 16) & 0xFFFFu) == APPLE_SMC_NOTE_LID_PREFIX) {
        dev->LidClosed = ((NotificationCode & 0xFFu) != 0u) ? TRUE : FALSE;
        if (dev->BlMmioValid && dev->BlMmioBase != NULL) {
            WRITE_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_LID_CLOSED),
                                 dev->LidClosed ? 1u : 0u);
        }
    }
    /* Defer BatteryClassStatusNotify until SmcLock is released (prevents re-entrant deadlock
     * and synchronizes against BatteryClassUnload under ClassInitLock). */
    (void)InterlockedExchange(&dev->PendingBattNotify, 1);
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
AppleSmcEvtIrqWorkItem(
    _In_ WDFWORKITEM WorkItem
)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_SMC_BATT_CONTEXT dev = AppleSmcGetContext(device);
    if (!dev->SmcReady || InterlockedCompareExchange(&dev->InD0, 0, 0) == 0) {
        return;
    }

    WdfWaitLockAcquire(dev->SmcLock, NULL);
    if (dev->SmcReady) {
        (void)apple_smc_drain_notifications(&dev->Smc, NULL);
    }
    WdfWaitLockRelease(dev->SmcLock);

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

    /* NOTE: Invoked synchronously inside BatteryClassIoctl with ClassInitLock held.
     * NEVER call AppleSmcFlushBattNotify here (would recursively re-acquire ClassInitLock);
     * AppleSmcWdmIoctlPreprocess flushes PendingBattNotify right after releasing ClassInitLock. */
    if (Level == BatteryInformation || Level == BatteryEstimatedTime) {
        apple_battery_status_t tmpBatt;
        WdfWaitLockAcquire(dev->SmcLock, NULL);
        if (apple_smc_read_battery(&dev->Smc, &tmpBatt) == APPLE_SMC_OK) {
            dev->LastBatt = tmpBatt;
            dev->BattCacheValid = TRUE;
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
    apple_smc_status_t st = APPLE_SMC_ERR_NOT_INIT;
    if (Dev->SmcReady) {
        st = apple_smc_set_kbd_backlight(&Dev->Smc, Level, FadeMs);
    }
    if (st != APPLE_SMC_OK && Dev->BlMmioValid && Dev->BlMmioBase != NULL) {
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD), (ULONG)Level);
        Dev->Smc.kbd_bl_level       = Level;
        Dev->Smc.kbd_bl_level_valid = true;
        return APPLE_SMC_OK;
    }
    return st;
}

static apple_smc_status_t
AppleSmcSuspendKbdBacklightWithEl2Fallback(
    _In_ PAPPLE_SMC_BATT_CONTEXT Dev,
    _In_ uint16_t                FadeMs
)
{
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
    apple_smc_status_t st = APPLE_SMC_ERR_NOT_INIT;
    if (Dev->SmcReady) {
        st = apple_smc_kbd_backlight_resume(&Dev->Smc, FadeMs);
    }
    if (st != APPLE_SMC_OK && Dev->BlMmioValid && Dev->BlMmioBase != NULL) {
        uint8_t restoreLvl = Dev->Smc.kbd_bl_saved_level;
        Dev->Smc.kbd_bl_suspended = false;
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)Dev->BlMmioBase + APPLE_EL2_BL_OFF_KBD),
                             (ULONG)restoreLvl);
        Dev->Smc.kbd_bl_level       = restoreLvl;
        Dev->Smc.kbd_bl_level_valid = true;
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
    if (dev->SmcReady && dev->FanCtrlReady) {
        apple_smc_status_t st = apple_fan_ctrl_step(&dev->FanCtrl, &dev->Smc, &tmpTherm);
        if (st == APPLE_SMC_OK) {
            dev->LastTherm = tmpTherm;
            dev->ThermCacheValid = TRUE;
            if (dev->BlMmioValid && dev->BlMmioBase != NULL) {
                PUCHAR bl = (PUCHAR)dev->BlMmioBase;
                if (tmpTherm.cpu_valid) {
                    WRITE_REGISTER_ULONG((PULONG)(bl + APPLE_EL2_BL_OFF_CPU_TEMP),
                                         AppleSmcClampEl2DeciKelvin(tmpTherm.cpu_deci_kelvin));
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
        peakDeciC       = (st == APPLE_SMC_OK) ? tmpTherm.peak_deci_c : dev->LastTherm.peak_deci_c;
        sensorFailed    = (st != APPLE_SMC_OK) ? TRUE : FALSE;
        haveThermAction = TRUE;
    } else if (AppleSmcReadEl2ThermalSnapshot(dev, &tmpTherm)) {
        dev->LastTherm       = tmpTherm;
        dev->ThermCacheValid = TRUE;
        peakDeciC            = tmpTherm.peak_deci_c;
        dvfsCeiling          = apple_fan_ctrl_eval_fanless_temp(&dev->FanCtrl,
                                                                tmpTherm.peak_deci_c,
                                                                false);
        sensorFailed         = FALSE;
        haveThermAction      = TRUE;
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
        if (dev->BattCacheValid && dev->BlMmioValid && dev->BlMmioBase != NULL) {
            WRITE_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_AC_ONLINE),
                                 dev->LastBatt.ac_online ? 1u : 0u);
        }
    }

    /* Best-effort lid switch poll (SMC MSLD or EL2 LID_CLOSED) -> dim/restore kbd backlight */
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
    if (lidValid) {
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
    if (AppleSmcReadAlsWithEl2Fallback(dev, &alsLux, &alsFromSmc) == APPLE_SMC_OK) {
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
            uint8_t autoKbd = apple_smc_compute_auto_kbd_level(alsLux);
            if (!dev->Smc.kbd_bl_level_valid || dev->Smc.kbd_bl_level != autoKbd) {
                (void)AppleSmcSetKbdBacklightWithEl2Fallback(dev,
                                                             autoKbd,
                                                             (uint16_t)APPLE_SMC_KBD_BL_DEFAULT_FADE_MS);
            }
        }
    }
    WdfWaitLockRelease(dev->SmcLock);
    AppleSmcFlushBattNotify(dev);

    /* Coordinate thermal guardrails (95C/105C hysteresis + fanless/active curve) */
    if (haveThermAction) {
        ApplePepApplyThermalTemp(peakDeciC, sensorFailed, dvfsCeiling);
    }

    if (dev->HardwareReady && InterlockedCompareExchange(&dev->InD0, 0, 0) != 0 &&
        dev->ThermalTimer != NULL) {
        WdfTimerStart(dev->ThermalTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_SMC_THERMAL_PERIOD_MS));
    }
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
        WdfWaitLockAcquire(dev->ClassInitLock, NULL);
        if (dev->BattClassHandle != NULL) {
            status = BatteryClassIoctl(dev->BattClassHandle, Irp);
        }
        WdfWaitLockRelease(dev->ClassInitLock);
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
            BOOLEAN haveTemp = FALSE;
            WdfWaitLockAcquire(dev->SmcLock, NULL);
            if (dev->SmcReady && apple_smc_read_thermals(&dev->Smc, &tmpTherm) == APPLE_SMC_OK) {
                dev->LastTherm = tmpTherm;
                dev->ThermCacheValid = TRUE;
                haveTemp = TRUE;
            } else if (AppleSmcReadEl2ThermalSnapshot(dev, &tmpTherm)) {
                dev->LastTherm = tmpTherm;
                dev->ThermCacheValid = TRUE;
                haveTemp = TRUE;
            }
            WdfWaitLockRelease(dev->SmcLock);
            AppleSmcFlushBattNotify(dev);
            if (haveTemp) {
                *outTemp = tmpTherm.cpu_valid
                               ? tmpTherm.cpu_deci_kelvin
                               : tmpTherm.gpu_deci_kelvin;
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
            }
            if ((flags & APPLE_POWER_BL_SET_FLAG_DISABLE_AUTO) != 0u) {
                dev->AutoBacklightEnabled = FALSE;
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
    dev->SmcReady          = FALSE;
    dev->FanCtrlReady      = FALSE;
    dev->HardwareReady     = FALSE;
    dev->InterruptEnabled  = FALSE;
    dev->RxRingHead        = 0u;
    dev->RxRingTail        = 0u;
    dev->RxRingCount       = 0u;
    dev->AsyncNoteHead     = 0u;
    dev->AsyncNoteTail     = 0u;
    dev->AsyncNoteCount    = 0u;
    dev->BatteryTag        = BATTERY_TAG_INVALID;
    dev->LastAlsLux        = 0u;
    dev->AlsValid          = FALSE;
    RtlZeroMemory(&dev->Smc, sizeof(dev->Smc));
    RtlZeroMemory(&dev->FanCtrl, sizeof(dev->FanCtrl));
    apple_fan_ctrl_default_config(&dev->FanCtrl.cfg);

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

        uint64_t ascPa = (uint64_t)dev->Mmio[0].PhysBase.QuadPart;
        if (ascPa == APPLE_SMC_T8112_BASE || ascPa == APPLE_SMC_T8112_MAILBOX_BASE) {
            AppleSmcAddSramCandidate(candidates, &candCount, APPLE_SMC_T8112_SHMEM_PA);
            AppleSmcAddSramCandidate(candidates, &candCount, APPLE_SMC_T8112_SRAM_BASE);
        } else if (ascPa == APPLE_SMC_T6041_BASE || ascPa == APPLE_SMC_T6041_MAILBOX_BASE) {
            AppleSmcAddSramCandidate(candidates, &candCount, APPLE_SMC_T6041_SRAM_BASE);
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
        if (apple_fan_ctrl_init(&dev->FanCtrl, &dev->Smc, NULL) == APPLE_SMC_OK) {
            dev->FanCtrlReady = TRUE;
        } else {
            /* Fan controller init degraded: hold safe 70% balanced clock (not 30%). */
            ApplePepApplyGlobalThermalCeiling(APPLE_SMC_ATTACH_FAIL_CEILING_PCT);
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

        WdfWaitLockAcquire(dev->ClassInitLock, NULL);
        NTSTATUS status = BatteryClassInitializeDevice((PBATTERY_MINIPORT_INFO)&battInfo,
                                                       &dev->BattClassHandle);
        WdfWaitLockRelease(dev->ClassInitLock);
        if (!NT_SUCCESS(status)) {
            dev->BattClassHandle = NULL;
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
            bool lidClosed = (dev->LidClosed != FALSE);
            if (apple_smc_read_lid_state(&dev->Smc, &lidClosed) == APPLE_SMC_OK) {
                dev->LidClosed = lidClosed ? TRUE : FALSE;
            }
            if (dev->Smc.lid_valid && dev->BlMmioValid && dev->BlMmioBase != NULL) {
                WRITE_REGISTER_ULONG((PULONG)((PUCHAR)dev->BlMmioBase + APPLE_EL2_BL_OFF_LID_CLOSED),
                                     dev->LidClosed ? 1u : 0u);
            }
        } else {
            BOOLEAN el2Lid = FALSE;
            if (AppleSmcReadEl2LidState(dev, &el2Lid)) {
                dev->LidClosed = el2Lid;
            }
        }
        if (!dev->LidClosed) {
            (void)AppleSmcResumeKbdBacklightWithEl2Fallback(
                dev, (uint16_t)APPLE_SMC_KBD_BL_WAKE_FADE_MS);
        }
        WdfWaitLockRelease(dev->SmcLock);

        if (dev->ThermalTimer != NULL) {
            WdfTimerStart(dev->ThermalTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_SMC_THERMAL_PERIOD_MS));
        }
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
    if (dev->IrqWorkItem != NULL) {
        WdfWorkItemFlush(dev->IrqWorkItem);
    }

    /* Save & smoothly fade keyboard backlight to 0 and return active fans to SMC
     * firmware automatic control before D3 sleep/shutdown (NEVER resets SMC ASC CPU). */
    if (dev->HardwareReady) {
        WdfWaitLockAcquire(dev->SmcLock, NULL);
        (void)AppleSmcSuspendKbdBacklightWithEl2Fallback(
            dev, (uint16_t)APPLE_SMC_KBD_BL_SLEEP_FADE_MS);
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

    if (dev->ThermalTimer != NULL) {
        /* Double-stop after clearing InD0 eliminates one-shot re-arm race cleanly. */
        WdfTimerStop(dev->ThermalTimer, TRUE);
        WdfTimerStop(dev->ThermalTimer, TRUE);
    }
    if (dev->IrqWorkItem != NULL) {
        WdfWorkItemFlush(dev->IrqWorkItem);
    }

    if (dev->HardwareReady) {
        WdfWaitLockAcquire(dev->SmcLock, NULL);
        (void)AppleSmcSuspendKbdBacklightWithEl2Fallback(
            dev, (uint16_t)APPLE_SMC_KBD_BL_SLEEP_FADE_MS);
        if (dev->SmcReady && dev->FanCtrlReady) {
            (void)apple_fan_ctrl_restore_auto(&dev->FanCtrl, &dev->Smc);
        }
        dev->SmcReady      = FALSE;
        dev->FanCtrlReady  = FALSE;
        dev->HardwareReady = FALSE;
        WdfWaitLockRelease(dev->SmcLock);
    }

    WdfWaitLockAcquire(dev->ClassInitLock, NULL);
    if (dev->BattClassHandle != NULL) {
        BatteryClassUnload(dev->BattClassHandle);
        dev->BattClassHandle = NULL;
    }
    WdfWaitLockRelease(dev->ClassInitLock);

    if (dev->BlMmioBase != NULL) {
        MmUnmapIoSpace(dev->BlMmioBase, APPLE_EL2_BL_MMIO_SIZE);
        dev->BlMmioBase  = NULL;
        dev->BlMmioValid = FALSE;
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
    dev->Device     = device;
    dev->BatteryTag = BATTERY_TAG_INVALID;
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

    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = device;
    status = WdfWaitLockCreate(&lockAttrs, &dev->SmcLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = device;
    status = WdfWaitLockCreate(&lockAttrs, &dev->ClassInitLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.EvtIoDeviceControl = AppleSmcEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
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

    /* Publish Windows Thermal Zone + ApplePower SMC user-mode interfaces */
    (void)WdfDeviceCreateDeviceInterface(device, &GUID_DEVICE_THERMAL_ZONE, NULL);
    (void)WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_POWER_SMC, NULL);

    UNICODE_STRING symLink;
    RtlInitUnicodeString(&symLink, L"\\DosDevices\\ApplePowerSMC");
    (void)WdfDeviceCreateSymbolicLink(device, &symLink);
    return STATUS_SUCCESS;
}

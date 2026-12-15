/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * ApplePower — Windows 11 ARM64 UcmTcpciCx & Apple ATC-PHY DP 1.4 Alt-Mode Driver Shell
 *
 * Matches:
 *   - ACPI\APPL0008 : Apple CD3217 / ACE (TPS6598x-derived) USB-C PD Controller (UcmTcpciCx)
 *   - ACPI\APPL000C : Apple ATC-PHY USB-C Crossbar & DisplayPort 1.4 Alt-Mode Controller
 *
 * Bridges Apple CD3217 / ACE HPM state (CC orientation, 5V-28V EPR contracts,
 * USB Host/Device DR_Swap & PR_Swap, DP 1.4 Pin C/D/E & USB4 muxing) from
 * core/apple_ucm_pd.c directly into core/apple_atc_phy.c and Windows UcmTcpciCx
 * with bounded SPB/MMIO timeouts and graceful software-tracking fallback when
 * SPB I2C or ATC-PHY MMIO resources are absent during early bring-up.
 */

#include "apple_power_win.h"
#include <acpiioct.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <intrin.h>

#define APPLE_UCM_SPB_TIMEOUT_MS    500u
#define APPLE_UCM_POLL_PERIOD_MS    200u

typedef struct _APPLE_UCM_PORT_TX_STATE {
    UCMTCPCI_PORT_CONTROLLER_MESSAGE_HEADER_INFO MsgHeaderInfo;
    UCMTCPCI_PORT_CONTROLLER_TRANSMIT_BUFFER     TxBuf;
    BOOLEAN                                      HasTxBuf;
} APPLE_UCM_PORT_TX_STATE, *PAPPLE_UCM_PORT_TX_STATE;

typedef struct _APPLE_UCM_PD_CONTEXT {
    WDFDEVICE              Device;
    UCMTCPCIPORTCONTROLLER PortController;
    UCMTCPCIPORTCONTROLLER PeerPortControllers[APPLE_UCM_MAX_CONTROLLERS - 1u];
    WDFQUEUE               HwQueue;
    WDFIOTARGET            I2cTarget;
    WDFINTERRUPT           Interrupt;
    WDFTIMER               PollTimer;
    WDFWORKITEM            PollWorkItem;
    WDFWAITLOCK            PortLock;
    LARGE_INTEGER          I2cConnectionId;
    BOOLEAN                HasI2cConnection;
    BOOLEAN                I2cTargetOpened;
    BOOLEAN                UcmCxReady;
    BOOLEAN                PortControllerStarted;
    BOOLEAN                PeerPortControllerStarted[APPLE_UCM_MAX_CONTROLLERS - 1u];
    BOOLEAN                PrimaryPortIsMagsafe;
    BOOLEAN                PeerPortIsMagsafe[APPLE_UCM_MAX_CONTROLLERS - 1u];
    BOOLEAN                HardwareReady;
    volatile LONG          InD0;
    APPLE_MMIO_REGION      AtcMmio;
    BOOLEAN                HasAtcMmio;
    APPLE_MMIO_REGION      I2cMmio;
    BOOLEAN                HasI2cMmio;
    APPLE_MMIO_REGION      SpmiMmio[2];
    BOOLEAN                HasSpmiMmio[2];
    apple_spmi_gen_t       SpmiGen[2];
    apple_spmi_ctrl_t      SpmiCtrl[2];
    ULONG                  SpmiBusCount;
    apple_ucm_transport_t  Transport;
    apple_soc_id_t         SocId;
    apple_atc_phy_t        AtcPhy;
    apple_ucm_pd_port_t    Port;
    apple_ucm_pd_port_t    PeerPorts[APPLE_UCM_MAX_CONTROLLERS - 1u];
    APPLE_UCM_PORT_TX_STATE PrimaryTxState;
    APPLE_UCM_PORT_TX_STATE PeerTxStates[APPLE_UCM_MAX_CONTROLLERS - 1u];
    ULONG                  PeerPortCount;
    uint32_t               PollCount;
} APPLE_UCM_PD_CONTEXT, *PAPPLE_UCM_PD_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_UCM_PD_CONTEXT, AppleUcmGetContext)

typedef struct _APPLE_ATC_PHY_CONTEXT {
    WDFDEVICE         Device;
    WDFWAITLOCK       PhyLock;
    APPLE_MMIO_REGION Mmio;
    BOOLEAN           HasMmio;
    BOOLEAN           HardwareReady;
    BOOLEAN           InD0;
    apple_soc_id_t    SocId;
    apple_atc_phy_t   Phy;
} APPLE_ATC_PHY_CONTEXT, *PAPPLE_ATC_PHY_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_ATC_PHY_CONTEXT, AppleAtcGetContext)

static WDFWAITLOCK            g_ActiveUcmLock = WDF_NO_HANDLE;
static PAPPLE_UCM_PD_CONTEXT  g_ActiveUcmCtx = NULL;
static PAPPLE_ATC_PHY_CONTEXT g_ActiveAtcCtx[APPLE_ATC_MAX_PORTS] = { NULL, NULL, NULL, NULL };

static uint64_t
AppleUcmNowMs(void)
{
    return (uint64_t)(KeQueryInterruptTime() / 10000ULL);
}

VOID
AppleUcmDriverInit(
    _In_ WDFDRIVER Driver
)
{
    if (g_ActiveUcmLock != WDF_NO_HANDLE) {
        return;
    }
    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = Driver;
    (void)WdfWaitLockCreate(&lockAttrs, &g_ActiveUcmLock);
}

static VOID
AppleUcmRegisterActive(
    _In_ PAPPLE_UCM_PD_CONTEXT Dev
)
{
    if (g_ActiveUcmLock != WDF_NO_HANDLE && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        WdfWaitLockAcquire(g_ActiveUcmLock, NULL);
        g_ActiveUcmCtx = Dev;
        WdfWaitLockRelease(g_ActiveUcmLock);
    } else {
        (void)InterlockedExchangePointer((volatile PVOID *)&g_ActiveUcmCtx, Dev);
    }
}

static VOID
AppleUcmUnregisterActive(
    _In_ PAPPLE_UCM_PD_CONTEXT Dev
)
{
    if (g_ActiveUcmLock != WDF_NO_HANDLE && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        WdfWaitLockAcquire(g_ActiveUcmLock, NULL);
        if (g_ActiveUcmCtx == Dev) {
            g_ActiveUcmCtx = NULL;
        }
        Dev->HardwareReady = FALSE;
        WdfWaitLockRelease(g_ActiveUcmLock);
    } else {
        (void)InterlockedCompareExchangePointer((volatile PVOID *)&g_ActiveUcmCtx, NULL, Dev);
        Dev->HardwareReady = FALSE;
    }
}

static apple_ucm_pd_port_t *
AppleUcmFindPortByIndexLocked(
    _Inout_ PAPPLE_UCM_PD_CONTEXT Dev,
    _In_    uint32_t              PortIdx
)
{
    if (Dev == NULL) {
        return NULL;
    }

    if (Dev->Transport != APPLE_UCM_TRANSPORT_SPMI_ACE3) {
        uint8_t targetAddr = 0u;
        if (PortIdx == 0u) {
            targetAddr = APPLE_CD3217_ADDR_PORT0;
        } else if (PortIdx == 1u) {
            targetAddr = APPLE_CD3217_ADDR_PORT1;
        } else if (PortIdx == 2u) {
            targetAddr = APPLE_CD3217_ADDR_PORT2;
        }

        /* Pass 1 (I2C/CD3217): exact I2C address match (0x38 -> Port 0, 0x3F -> Port 1). */
        if (targetAddr != 0u) {
            if (Dev->Port.initialized && Dev->Port.i2c_addr == targetAddr) {
                return &Dev->Port;
            }
            for (ULONG i = 0u; i < Dev->PeerPortCount && i < (APPLE_UCM_MAX_CONTROLLERS - 1u); i++) {
                if (Dev->PeerPorts[i].initialized && Dev->PeerPorts[i].i2c_addr == targetAddr) {
                    return &Dev->PeerPorts[i];
                }
            }
        }
    }

    /* Pass 2 (SPMI ACE3 primary & I2C fallback): exact port_index match. */
    if (Dev->Port.initialized && (uint32_t)Dev->Port.port_index == PortIdx) {
        return &Dev->Port;
    }
    for (ULONG i = 0u; i < Dev->PeerPortCount && i < (APPLE_UCM_MAX_CONTROLLERS - 1u); i++) {
        if (Dev->PeerPorts[i].initialized && (uint32_t)Dev->PeerPorts[i].port_index == PortIdx) {
            return &Dev->PeerPorts[i];
        }
    }
    return NULL;
}

/* ==========================================================================
 * SoC Auto-Detection & Shared Bounds-Checked ATC-PHY MMIO Callbacks
 * ========================================================================== */

static apple_soc_id_t
AppleUcmDetectSoc(void)
{
    uint32_t midrPart = 0u;
#if defined(_M_ARM64) && defined(ARM64_SYSREG)
    uint64_t midr = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 0, 0));
    midrPart = (uint32_t)((midr >> 4) & 0xFFFu);
#endif
    ULONG activeCpus = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    apple_soc_id_t soc = apple_dvfs_detect_soc(midrPart, 0u, (uint32_t)activeCpus);
    if (soc == APPLE_SOC_UNKNOWN || apple_atc_phy_get_soc_profile(soc) == NULL) {
        return APPLE_SOC_T8112;
    }
    return soc;
}

static uint64_t
AppleAtcMmioRegionSize(
    _In_ void *Ctx
)
{
    PAPPLE_MMIO_REGION reg = (PAPPLE_MMIO_REGION)Ctx;
    if (reg == NULL || reg->VirtBase == NULL) {
        return 0ULL;
    }
    return (uint64_t)reg->Length;
}

static uint32_t
AppleAtcMmioRead32(
    _In_ void    *Ctx,
    _In_ uint32_t Offset
)
{
    PAPPLE_MMIO_REGION reg = (PAPPLE_MMIO_REGION)Ctx;
    if (reg == NULL || reg->VirtBase == NULL) {
        return 0u;
    }
    uint64_t len = (uint64_t)reg->Length;
    if ((uint64_t)Offset > len || (len - (uint64_t)Offset) < sizeof(uint32_t)) {
        return 0u;
    }
    volatile ULONG *ptr = (volatile ULONG *)((uint8_t *)reg->VirtBase + Offset);
    return (uint32_t)READ_REGISTER_ULONG(ptr);
}

static void
AppleAtcMmioWrite32(
    _In_ void    *Ctx,
    _In_ uint32_t Offset,
    _In_ uint32_t Val
)
{
    PAPPLE_MMIO_REGION reg = (PAPPLE_MMIO_REGION)Ctx;
    if (reg == NULL || reg->VirtBase == NULL) {
        return;
    }
    uint64_t len = (uint64_t)reg->Length;
    if ((uint64_t)Offset > len || (len - (uint64_t)Offset) < sizeof(uint32_t)) {
        return;
    }
    volatile ULONG *ptr = (volatile ULONG *)((uint8_t *)reg->VirtBase + Offset);
    WRITE_REGISTER_ULONG(ptr, (ULONG)Val);
}

static void
AppleAtcUdelay(
    _In_ void    *Ctx,
    _In_ uint32_t Usec
)
{
    UNREFERENCED_PARAMETER(Ctx);
    KeStallExecutionProcessor(Usec);
}

/* ==========================================================================
 * Cross-Module DisplayPort 1.4 Alt-Mode Status Query (for SMC0 / AppleAgx)
 * ========================================================================== */

NTSTATUS
AppleUcmQueryDpAltModeStatus(
    _In_  uint32_t                         PortIndex,
    _Out_ apple_power_dp_altmode_status_t *OutStatus
)
{
    if (OutStatus == NULL || PortIndex >= APPLE_ATC_MAX_PORTS) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(OutStatus, sizeof(*OutStatus));
    OutStatus->version    = APPLE_DP_ALTMODE_STATUS_VERSION;
    OutStatus->port_index = (uint8_t)PortIndex;

    if (g_ActiveUcmLock != WDF_NO_HANDLE && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        BOOLEAN matched = FALSE;
        WdfWaitLockAcquire(g_ActiveUcmLock, NULL);
        PAPPLE_UCM_PD_CONTEXT ucm = g_ActiveUcmCtx;
        if (ucm != NULL && ucm->HardwareReady && ucm->PortLock != NULL) {
            uint64_t nowMs = AppleUcmNowMs();
            WdfWaitLockAcquire(ucm->PortLock, NULL);
            if (ucm->HardwareReady) {
                apple_ucm_pd_port_t *port = AppleUcmFindPortByIndexLocked(ucm, PortIndex);
                if (port != NULL && port->initialized) {
                    if (InterlockedCompareExchange(&ucm->InD0, 0, 0) != 0 && !port->stub_mode) {
                        (void)apple_ucm_pd_poll_with_time(port, nowMs);
                    }
                    (void)apple_ucm_pd_get_dp_altmode_status(port, OutStatus);
                    matched = TRUE;
                }
            }
            WdfWaitLockRelease(ucm->PortLock);
        }
        WdfWaitLockRelease(g_ActiveUcmLock);
        if (matched) {
            return STATUS_SUCCESS;
        }
    }

    PAPPLE_ATC_PHY_CONTEXT atc = (PAPPLE_ATC_PHY_CONTEXT)InterlockedCompareExchangePointer(
        (volatile PVOID *)&g_ActiveAtcCtx[PortIndex], NULL, NULL);
    if (atc != NULL && atc->HardwareReady && atc->PhyLock != NULL &&
        KeGetCurrentIrql() == PASSIVE_LEVEL) {
        WdfWaitLockAcquire(atc->PhyLock, NULL);
        if (atc->HardwareReady && atc->Phy.initialized &&
            (uint32_t)atc->Phy.port_desc.port_index == PortIndex) {
            (void)apple_atc_phy_get_status(&atc->Phy, OutStatus);
        }
        WdfWaitLockRelease(atc->PhyLock);
    }

    return STATUS_SUCCESS;
}

VOID
AppleUcmGetUsbHotplugInfo(
    _Out_ ASIWIN_USB_HOTPLUG_INFO *OutInfo
)
{
    if (OutInfo == NULL) {
        return;
    }

    RtlZeroMemory(OutInfo, sizeof(*OutInfo));
    OutInfo->version    = ASIWIN_USB_HOTPLUG_VERSION;
    OutInfo->port_count = ASIWIN_USB_MAX_PORTS;
    for (uint32_t p = 0u; p < ASIWIN_USB_MAX_PORTS; p++) {
        OutInfo->ports[p].port_idx = p;
    }

    if (g_ActiveUcmLock == WDF_NO_HANDLE || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    WdfWaitLockAcquire(g_ActiveUcmLock, NULL);
    PAPPLE_UCM_PD_CONTEXT dev = g_ActiveUcmCtx;
    if (dev != NULL && dev->HardwareReady && dev->PortLock != NULL) {
        WdfWaitLockAcquire(dev->PortLock, NULL);
        if (dev->HardwareReady) {
            OutInfo->poll_count = dev->PollCount;
            for (uint32_t p = 0u; p < ASIWIN_USB_MAX_PORTS; p++) {
                apple_ucm_pd_port_t *port = AppleUcmFindPortByIndexLocked(dev, p);
                ASIWIN_USB_PORT_STATE *dst = &OutInfo->ports[p];
                dst->port_idx = p;
                if (port != NULL && port->initialized) {
                    uint32_t stRaw = port->status_raw;
                    dst->i2c_addr            = port->i2c_addr;
                    dst->i2c_live            = port->stub_mode ? 0u : 1u;
                    dst->plug_present        = ((stRaw & (uint32_t)APPLE_PD_STATUS_PLUG_PRESENT) != 0u) ? 1u : 0u;
                    dst->orientation_flipped = ((stRaw & (uint32_t)APPLE_PD_STATUS_PLUG_UPSIDE_DOWN) != 0u) ? 1u : 0u;
                    dst->port_role_src       = ((stRaw & (uint32_t)APPLE_PD_STATUS_PORT_ROLE_SOURCE) != 0u) ? 1u : 0u;
                    dst->data_role_dfp       = ((stRaw & (uint32_t)APPLE_PD_STATUS_DATA_ROLE_DFP) != 0u) ? 1u : 0u;
                    dst->recycle_pending     = port->hotplug.recycle_pending ? 1u : 0u;
                    dst->reserved0           = 0u;
                    dst->mode_fourcc         = port->mode_fourcc;
                    dst->status_raw          = stRaw;
                    dst->data_status_raw     = port->data_status_raw;
                    dst->connect_gen         = port->hotplug.connect_gen;
                    dst->disconnect_count    = port->hotplug.disconnect_count;
                    dst->recycle_ok_count    = port->hotplug.recycle_ok_count;
                    dst->i2c_error_count     = port->i2c_error_count;
                    dst->last_change_tick_ms = port->hotplug.last_change_tick_ms;
                }
            }
        }
        WdfWaitLockRelease(dev->PortLock);
    }
    WdfWaitLockRelease(g_ActiveUcmLock);
}

uint32_t
AppleUcmAckUsbRecycle(
    _In_ uint32_t PortIdx
)
{
    if (PortIdx >= ASIWIN_USB_MAX_PORTS ||
        g_ActiveUcmLock == WDF_NO_HANDLE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return 0u;
    }

    uint32_t okCount = 0u;
    WdfWaitLockAcquire(g_ActiveUcmLock, NULL);
    PAPPLE_UCM_PD_CONTEXT dev = g_ActiveUcmCtx;
    if (dev != NULL && dev->HardwareReady && dev->PortLock != NULL) {
        WdfWaitLockAcquire(dev->PortLock, NULL);
        if (dev->HardwareReady) {
            apple_ucm_pd_port_t *port = AppleUcmFindPortByIndexLocked(dev, PortIdx);
            if (port != NULL && port->initialized) {
                apple_ucm_hotplug_ack_recycle(&port->hotplug);
                okCount = port->hotplug.recycle_ok_count;
            }
        }
        WdfWaitLockRelease(dev->PortLock);
    }
    WdfWaitLockRelease(g_ActiveUcmLock);
    return okCount;
}

uint32_t
AppleUcmGetUsbRecycleCount(
    _In_ uint32_t PortIdx
)
{
    if (PortIdx >= ASIWIN_USB_MAX_PORTS ||
        g_ActiveUcmLock == WDF_NO_HANDLE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return 0u;
    }

    uint32_t okCount = 0u;
    WdfWaitLockAcquire(g_ActiveUcmLock, NULL);
    PAPPLE_UCM_PD_CONTEXT dev = g_ActiveUcmCtx;
    if (dev != NULL && dev->HardwareReady && dev->PortLock != NULL) {
        WdfWaitLockAcquire(dev->PortLock, NULL);
        if (dev->HardwareReady) {
            apple_ucm_pd_port_t *port = AppleUcmFindPortByIndexLocked(dev, PortIdx);
            if (port != NULL && port->initialized) {
                okCount = port->hotplug.recycle_ok_count;
            }
        }
        WdfWaitLockRelease(dev->PortLock);
    }
    WdfWaitLockRelease(g_ActiveUcmLock);
    return okCount;
}

/* ==========================================================================
 * SPB I2C Transport Callbacks for core/apple_ucm_pd.c (Bounded Timeouts)
 * ========================================================================== */

static int
AppleUcmSpbReadReg(
    _In_  void    *Ctx,
    _In_  uint8_t  I2cAddr,
    _In_  uint8_t  Reg,
    _Out_ uint8_t *Buf,
    _In_  size_t   Len
)
{
    UNREFERENCED_PARAMETER(I2cAddr);
    PAPPLE_UCM_PD_CONTEXT dev = (PAPPLE_UCM_PD_CONTEXT)Ctx;
    if (dev == NULL || dev->I2cTarget == NULL || !dev->I2cTargetOpened ||
        Buf == NULL || Len == 0u || Len > 64u) {
        return -1;
    }

    SPB_TRANSFER_LIST_AND_ENTRIES(2) seq;
    SPB_TRANSFER_LIST_INIT(&seq.List, 2);
    seq.List.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionToDevice, 0, &Reg, sizeof(Reg));
    seq.List.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionFromDevice, 0, Buf, (ULONG)Len);

    WDF_MEMORY_DESCRIPTOR inDesc;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &seq, sizeof(seq));

    WDF_REQUEST_SEND_OPTIONS sendOpts;
    WDF_REQUEST_SEND_OPTIONS_INIT(&sendOpts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&sendOpts,
                                         WDF_REL_TIMEOUT_IN_MS(APPLE_UCM_SPB_TIMEOUT_MS));

    NTSTATUS status = WdfIoTargetSendIoctlSynchronously(dev->I2cTarget,
                                                        NULL,
                                                        IOCTL_SPB_EXECUTE_SEQUENCE,
                                                        &inDesc,
                                                        NULL,
                                                        &sendOpts,
                                                        NULL);
    return NT_SUCCESS(status) ? 0 : -1;
}

static int
AppleUcmSpbWriteReg(
    _In_ void          *Ctx,
    _In_ uint8_t        I2cAddr,
    _In_ uint8_t        Reg,
    _In_ const uint8_t *Buf,
    _In_ size_t         Len
)
{
    UNREFERENCED_PARAMETER(I2cAddr);
    PAPPLE_UCM_PD_CONTEXT dev = (PAPPLE_UCM_PD_CONTEXT)Ctx;
    if (dev == NULL || dev->I2cTarget == NULL || !dev->I2cTargetOpened ||
        Buf == NULL || Len == 0u || Len > 64u) {
        return -1;
    }

    uint8_t frame[65];
    frame[0] = Reg;
    RtlCopyMemory(&frame[1], Buf, Len);

    WDF_MEMORY_DESCRIPTOR memDesc;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&memDesc, frame, (ULONG)(Len + 1u));

    WDF_REQUEST_SEND_OPTIONS sendOpts;
    WDF_REQUEST_SEND_OPTIONS_INIT(&sendOpts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&sendOpts,
                                         WDF_REL_TIMEOUT_IN_MS(APPLE_UCM_SPB_TIMEOUT_MS));

    NTSTATUS status = WdfIoTargetSendWriteSynchronously(dev->I2cTarget,
                                                        NULL,
                                                        &memDesc,
                                                        NULL,
                                                        &sendOpts,
                                                        NULL);
    return NT_SUCCESS(status) ? 0 : -1;
}

static void
AppleUcmUdelay(
    _In_ void    *Ctx,
    _In_ uint32_t Usec
)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (Usec >= 1000u && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER interval;
        interval.QuadPart = -((LONGLONG)Usec * 10LL);
        (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
    } else {
        KeStallExecutionProcessor(Usec);
    }
}

/* ==========================================================================
 * Direct Apple PASemi I2C MMIO Fallback (i2c0 @ 0x235010000 -> TI CD3217s)
 * ========================================================================== */

static uint32_t
AppleUcmPasemiMmioRead32(
    _In_ void    *Ctx,
    _In_ uint32_t Offset
)
{
    PAPPLE_MMIO_REGION reg = (PAPPLE_MMIO_REGION)Ctx;
    if (reg == NULL || reg->VirtBase == NULL ||
        (uint64_t)Offset + sizeof(uint32_t) > (uint64_t)reg->Length) {
        return 0u;
    }
    return (uint32_t)READ_REGISTER_ULONG((volatile ULONG *)((uint8_t *)reg->VirtBase + Offset));
}

static void
AppleUcmPasemiMmioWrite32(
    _In_ void    *Ctx,
    _In_ uint32_t Offset,
    _In_ uint32_t Val
)
{
    PAPPLE_MMIO_REGION reg = (PAPPLE_MMIO_REGION)Ctx;
    if (reg == NULL || reg->VirtBase == NULL ||
        (uint64_t)Offset + sizeof(uint32_t) > (uint64_t)reg->Length) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((uint8_t *)reg->VirtBase + Offset), (ULONG)Val);
}

static void
AppleUcmPasemiUdelay(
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

static int
AppleUcmPasemiReadReg(
    _In_  void    *Ctx,
    _In_  uint8_t  I2cAddr,
    _In_  uint8_t  Reg,
    _Out_ uint8_t *Buf,
    _In_  size_t   Len
)
{
    PAPPLE_UCM_PD_CONTEXT dev = (PAPPLE_UCM_PD_CONTEXT)Ctx;
    if (dev == NULL || !dev->HasI2cMmio || dev->I2cMmio.VirtBase == NULL) {
        return -1;
    }
    apple_pasemi_i2c_mmio_ops_t mmio;
    mmio.read32  = AppleUcmPasemiMmioRead32;
    mmio.write32 = AppleUcmPasemiMmioWrite32;
    mmio.udelay  = AppleUcmPasemiUdelay;
    mmio.ctx     = &dev->I2cMmio;
    return apple_pasemi_i2c_cd3217_read_reg(&mmio, I2cAddr, Reg, Buf, Len);
}

static int
AppleUcmPasemiWriteReg(
    _In_ void          *Ctx,
    _In_ uint8_t        I2cAddr,
    _In_ uint8_t        Reg,
    _In_ const uint8_t *Buf,
    _In_ size_t         Len
)
{
    PAPPLE_UCM_PD_CONTEXT dev = (PAPPLE_UCM_PD_CONTEXT)Ctx;
    if (dev == NULL || !dev->HasI2cMmio || dev->I2cMmio.VirtBase == NULL) {
        return -1;
    }
    apple_pasemi_i2c_mmio_ops_t mmio;
    mmio.read32  = AppleUcmPasemiMmioRead32;
    mmio.write32 = AppleUcmPasemiMmioWrite32;
    mmio.udelay  = AppleUcmPasemiUdelay;
    mmio.ctx     = &dev->I2cMmio;
    return apple_pasemi_i2c_cd3217_write_reg(&mmio, I2cAddr, Reg, Buf, Len);
}

/* ==========================================================================
 * Direct Apple SPMI Controller MMIO Transport (M4 nub-spmi-a0/a1 -> ACE3)
 * ========================================================================== */

static uint64_t
AppleUcmSpmiMmioRegionSize(
    _In_ void *Ctx
)
{
    PAPPLE_MMIO_REGION reg = (PAPPLE_MMIO_REGION)Ctx;
    if (reg == NULL || reg->VirtBase == NULL) {
        return 0ULL;
    }
    return (uint64_t)reg->Length;
}

static uint32_t
AppleUcmSpmiMmioRead32(
    _In_ void    *Ctx,
    _In_ uint32_t Offset
)
{
    PAPPLE_MMIO_REGION reg = (PAPPLE_MMIO_REGION)Ctx;
    if (reg == NULL || reg->VirtBase == NULL ||
        (uint64_t)Offset + sizeof(uint32_t) > (uint64_t)reg->Length) {
        return 0xFFFFFFFFu;
    }
    return (uint32_t)READ_REGISTER_ULONG((volatile ULONG *)((uint8_t *)reg->VirtBase + Offset));
}

static void
AppleUcmSpmiMmioWrite32(
    _In_ void    *Ctx,
    _In_ uint32_t Offset,
    _In_ uint32_t Val
)
{
    PAPPLE_MMIO_REGION reg = (PAPPLE_MMIO_REGION)Ctx;
    if (reg == NULL || reg->VirtBase == NULL ||
        (uint64_t)Offset + sizeof(uint32_t) > (uint64_t)reg->Length) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((uint8_t *)reg->VirtBase + Offset), (ULONG)Val);
}

static void
AppleUcmSpmiUdelay(
    _In_ void    *Ctx,
    _In_ uint32_t Usec
)
{
    AppleUcmPasemiUdelay(Ctx, Usec);
}

/* ==========================================================================
 * Interrupt Handling -> core/apple_ucm_pd.c -> ATC-PHY & UcmTcpciCx Alert
 * ========================================================================== */

static BOOLEAN
AppleUcmEvtIsr(
    _In_ WDFINTERRUPT Interrupt,
    _In_ ULONG        MessageID
)
{
    UNREFERENCED_PARAMETER(MessageID);
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext(device);
    if (!dev->HardwareReady || (dev->Port.stub_mode && dev->PeerPortCount == 0u)) {
        return FALSE;
    }
    /* In polled M4 Apple SPMI MMIO mode, never touch PASemi I2C offsets; passive poll timer
     * services ACE3 HPM registers cleanly without risking level-IRQ storms. */
    if (dev->Transport == APPLE_UCM_TRANSPORT_SPMI_ACE3) {
        return FALSE;
    }
    /* In direct PASemi I2C MMIO mode (ACPI IRQ 761 = level-triggered i2c0 controller IRQ),
     * transfers are polled: silence any unexpected controller IRQ so it can NEVER storm. */
    if (dev->HasI2cMmio && dev->I2cMmio.VirtBase != NULL) {
        uint32_t imask = AppleUcmPasemiMmioRead32(&dev->I2cMmio, APPLE_PASEMI_I2C_IMASK);
        if (imask != 0u) {
            AppleUcmPasemiMmioWrite32(&dev->I2cMmio, APPLE_PASEMI_I2C_IMASK, 0u);
            AppleUcmPasemiMmioWrite32(&dev->I2cMmio, APPLE_PASEMI_I2C_SMSTA, 0xFFFFFFFFu);
            return TRUE;
        }
        return FALSE;
    }
    WdfInterruptQueueWorkItemForIsr(Interrupt);
    return TRUE;
}

static BOOLEAN
AppleUcmHasLiveI2c(
    _In_ const APPLE_UCM_PD_CONTEXT *Dev
)
{
    if (Dev == NULL || !Dev->HardwareReady) {
        return FALSE;
    }
    if (Dev->Port.initialized && !Dev->Port.stub_mode) {
        return TRUE;
    }
    for (ULONG i = 0u; i < Dev->PeerPortCount && i < (APPLE_UCM_MAX_CONTROLLERS - 1u); i++) {
        if (Dev->PeerPorts[i].initialized && !Dev->PeerPorts[i].stub_mode) {
            return TRUE;
        }
    }
    return FALSE;
}

static apple_pd_status_t
AppleUcmPollOrHandlePortLocked(
    _Inout_ apple_ucm_pd_port_t *Port,
    _In_    uint64_t             NowMs
)
{
    if (Port == NULL || !Port->initialized || Port->stub_mode) {
        return APPLE_PD_OK;
    }
    /*
     * Poll STATUS (0x1A) + DATA_STATUS (0x5F) directly on every tick with ZERO
     * INT_CLEAR1 writes: Apple CD3217 INT_EVENT1 is 9-11 bytes (so lower-64-bit
     * checks miss events), Port 0 DBMa stays 100% read-only, and Port 1 (0x3F)
     * hot-plug state + M2 500 ms debounce advances accurately on every tick.
     */
    return apple_ucm_pd_poll_with_time(Port, NowMs);
}

static BOOLEAN
AppleUcmReadAllowAtcMmioWrites(
    _In_ WDFDEVICE Device
)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"AtcPhyAllowMmioWrites");

    WDFKEY hKey = NULL;
    NTSTATUS st = WdfDeviceOpenRegistryKey(Device,
                                           PLUGPLAY_REGKEY_DEVICE,
                                           KEY_READ,
                                           WDF_NO_OBJECT_ATTRIBUTES,
                                           &hKey);
    if (NT_SUCCESS(st) && hKey != NULL) {
        ULONG val = 0u;
        st = WdfRegistryQueryULong(hKey, &name, &val);
        WdfRegistryClose(hKey);
        if (NT_SUCCESS(st)) {
            return (val != 0u) ? TRUE : FALSE;
        }
    }

    WDFDRIVER driver = WdfDeviceGetDriver(Device);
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
                return (val != 0u) ? TRUE : FALSE;
            }
        }
    }
    return FALSE;
}

static BOOLEAN
AppleUcmIsProtectedPort(
    _In_opt_ const apple_ucm_pd_port_t *Port
)
{
    /* Preserve Port 0 (DBMa debug tether) protection against role swaps / VDM / resets */
    return (Port == NULL || !Port->initialized ||
            Port->port_index == 0u ||
            Port->mode_fourcc == APPLE_PD_MODE_DBMA) ? TRUE : FALSE;
}

static VOID
AppleUcmResolveRequestPortLocked(
    _Inout_ PAPPLE_UCM_PD_CONTEXT    Dev,
    _In_opt_ UCMTCPCIPORTCONTROLLER  PortControllerObj,
    _Out_   apple_ucm_pd_port_t    **OutPort,
    _Out_   UCMTCPCIPORTCONTROLLER  *OutPortCtrl,
    _Out_   BOOLEAN                 *OutStarted,
    _Out_   PAPPLE_UCM_PORT_TX_STATE *OutTxState
)
{
    *OutPort     = &Dev->Port;
    *OutPortCtrl = Dev->PortController;
    *OutStarted  = Dev->PortControllerStarted;
    *OutTxState  = &Dev->PrimaryTxState;

    if (PortControllerObj == NULL || PortControllerObj == Dev->PortController) {
        return;
    }

    for (ULONG i = 0u; i < Dev->PeerPortCount && i < (APPLE_UCM_MAX_CONTROLLERS - 1u); i++) {
        if (Dev->PeerPortControllers[i] == PortControllerObj && Dev->PeerPorts[i].initialized) {
            *OutPort     = &Dev->PeerPorts[i];
            *OutPortCtrl = Dev->PeerPortControllers[i];
            *OutStarted  = Dev->PeerPortControllerStarted[i];
            *OutTxState  = &Dev->PeerTxStates[i];
            return;
        }
    }
}

static VOID
AppleUcmEmitPortAlertsLocked(
    _In_opt_ UCMTCPCIPORTCONTROLLER PortCtrl,
    _In_     BOOLEAN                Started,
    _Inout_  apple_ucm_pd_port_t   *Port
)
{
    if (Port == NULL || !Port->initialized) {
        return;
    }

    apple_tcpci_regs_t regs;
    RtlZeroMemory(&regs, sizeof(regs));
    apple_pd_status_t regSt = apple_ucm_pd_get_tcpci_regs(Port, &regs);

    apple_ucm_event_t evt;
    while (apple_ucm_pd_pop_event(Port, &evt)) {
        if (regSt != APPLE_PD_OK || PortCtrl == NULL || !Started) {
            continue;
        }

        UCMTCPCI_PORT_CONTROLLER_ALERT_DATA alertData[2];
        ULONG alertCount = 0u;

        if ((evt.tcpci_alert_bits & APPLE_TCPCI_ALERT_CC_STATUS) != 0u) {
            UCMTCPCI_PORT_CONTROLLER_ALERT_DATA_INIT(&alertData[alertCount]);
            alertData[alertCount].AlertType = UcmTcpciPortControllerAlertCCStatus;
            alertData[alertCount].CCStatus.AsUInt8 = regs.cc_status;
            alertCount++;
        }
        if ((evt.tcpci_alert_bits & APPLE_TCPCI_ALERT_POWER_STATUS) != 0u && alertCount < 2u) {
            UCMTCPCI_PORT_CONTROLLER_ALERT_DATA_INIT(&alertData[alertCount]);
            alertData[alertCount].AlertType = UcmTcpciPortControllerAlertPowerStatus;
            alertData[alertCount].PowerStatus.AsUInt8 = regs.power_status;
            alertCount++;
        }
        if (alertCount > 0u) {
            UcmTcpciPortControllerAlert(PortCtrl, alertData, alertCount);
        }
    }
}

static VOID
AppleUcmServicePortsPassive(
    _In_ PAPPLE_UCM_PD_CONTEXT Dev
)
{
    if (Dev == NULL || !Dev->HardwareReady || InterlockedCompareExchange(&Dev->InD0, 0, 0) == 0) {
        return;
    }

    uint64_t nowMs = AppleUcmNowMs();

    WdfWaitLockAcquire(Dev->PortLock, NULL);
    if (!Dev->HardwareReady || InterlockedCompareExchange(&Dev->InD0, 0, 0) == 0) {
        WdfWaitLockRelease(Dev->PortLock);
        return;
    }

    Dev->PollCount++;
    if (AppleUcmPollOrHandlePortLocked(&Dev->Port, nowMs) == APPLE_PD_OK) {
        AppleUcmEmitPortAlertsLocked(Dev->PortController,
                                     Dev->PortControllerStarted,
                                     &Dev->Port);
    }

    /* Service all peer PD controllers sharing the bus & forward alerts to registered UcmCx ports */
    for (ULONG i = 0u; i < Dev->PeerPortCount && i < (APPLE_UCM_MAX_CONTROLLERS - 1u); i++) {
        if (Dev->PeerPorts[i].initialized && !Dev->PeerPorts[i].stub_mode) {
            if (AppleUcmPollOrHandlePortLocked(&Dev->PeerPorts[i], nowMs) == APPLE_PD_OK) {
                AppleUcmEmitPortAlertsLocked(Dev->PeerPortControllers[i],
                                             Dev->PeerPortControllerStarted[i],
                                             &Dev->PeerPorts[i]);
            }
        }
    }
    WdfWaitLockRelease(Dev->PortLock);
}

static VOID
AppleUcmEvtInterruptWorkItem(
    _In_ WDFINTERRUPT Interrupt,
    _In_ WDFOBJECT    AssociatedObject
)
{
    UNREFERENCED_PARAMETER(Interrupt);
    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext((WDFDEVICE)AssociatedObject);
    AppleUcmServicePortsPassive(dev);
}

static VOID
AppleUcmEvtPollWorkItem(
    _In_ WDFWORKITEM WorkItem
)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext(device);
    AppleUcmServicePortsPassive(dev);
}

static VOID
AppleUcmPollTimerFunc(
    _In_ WDFTIMER Timer
)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext(device);
    if (!AppleUcmHasLiveI2c(dev) || InterlockedCompareExchange(&dev->InD0, 0, 0) == 0) {
        return;
    }

    if (dev->PollWorkItem != NULL) {
        WdfWorkItemEnqueue(dev->PollWorkItem);
    }

    if (AppleUcmHasLiveI2c(dev) && InterlockedCompareExchange(&dev->InD0, 0, 0) != 0 &&
        dev->PollTimer != NULL) {
        WdfTimerStart(dev->PollTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_UCM_POLL_PERIOD_MS));
    }
}

/* ==========================================================================
 * UcmTcpciCx Hardware Request Queue & DP Alt-Mode Status IOCTLs
 * ========================================================================== */

static apple_dp_pin_assignment_t
AppleUcmMapWdkDpPin(
    _In_ UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_PIN_ASSIGNMENT Pin
)
{
    switch (Pin) {
        case UcmTcpciPortControllerDFPDPinAssignmentC:
        case UcmTcpciPortControllerUFPDPinAssignmentC:
            return APPLE_DP_PIN_C;
        case UcmTcpciPortControllerDFPDPinAssignmentD:
        case UcmTcpciPortControllerUFPDPinAssignmentD:
            return APPLE_DP_PIN_D;
        case UcmTcpciPortControllerDFPDPinAssignmentE:
        case UcmTcpciPortControllerUFPDPinAssignmentE:
            return APPLE_DP_PIN_E;
        default:
            return APPLE_DP_PIN_NONE;
    }
}

static VOID
AppleUcmEvtIoDeviceControl(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     OutputBufferLength,
    _In_ size_t     InputBufferLength,
    _In_ ULONG      IoControlCode
)
{
    UNREFERENCED_PARAMETER(InputBufferLength);

    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext(device);
    NTSTATUS status = STATUS_SUCCESS;
    size_t info = 0;

    WdfWaitLockAcquire(dev->PortLock, NULL);

    switch (IoControlCode) {
        case IOCTL_UCMTCPCI_PORT_CONTROLLER_GET_STATUS: {
            if (OutputBufferLength < sizeof(UCMTCPCI_PORT_CONTROLLER_GET_STATUS_OUT_PARAMS)) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            PUCMTCPCI_PORT_CONTROLLER_GET_STATUS_IN_PARAMS inParams = NULL;
            UCMTCPCIPORTCONTROLLER pcObj = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(*inParams),
                                                         (PVOID *)&inParams, NULL))) {
                pcObj = inParams->PortControllerObject;
            }
            apple_ucm_pd_port_t *port = NULL;
            UCMTCPCIPORTCONTROLLER targetCtrl = NULL;
            BOOLEAN targetStarted = FALSE;
            PAPPLE_UCM_PORT_TX_STATE txState = NULL;
            AppleUcmResolveRequestPortLocked(dev, pcObj, &port, &targetCtrl,
                                             &targetStarted, &txState);
            UNREFERENCED_PARAMETER(targetCtrl);
            UNREFERENCED_PARAMETER(targetStarted);
            UNREFERENCED_PARAMETER(txState);

            PUCMTCPCI_PORT_CONTROLLER_GET_STATUS_OUT_PARAMS outParams = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*outParams), (PVOID *)&outParams, NULL);
            if (NT_SUCCESS(status)) {
                RtlZeroMemory(outParams, sizeof(*outParams));
                apple_tcpci_regs_t regs;
                RtlZeroMemory(&regs, sizeof(regs));
                if (port != NULL && port->initialized) {
                    (void)apple_ucm_pd_get_tcpci_regs(port, &regs);
                }
                outParams->CCStatus.AsUInt8    = regs.cc_status;
                outParams->PowerStatus.AsUInt8 = regs.power_status;
                outParams->FaultStatus.AsUInt8 = regs.fault_status;
                info = sizeof(*outParams);
            }
            break;
        }

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_GET_CONTROL: {
            if (OutputBufferLength < sizeof(UCMTCPCI_PORT_CONTROLLER_GET_CONTROL_OUT_PARAMS)) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            PUCMTCPCI_PORT_CONTROLLER_GET_CONTROL_IN_PARAMS inParams = NULL;
            UCMTCPCIPORTCONTROLLER pcObj = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(*inParams),
                                                         (PVOID *)&inParams, NULL))) {
                pcObj = inParams->PortControllerObject;
            }
            apple_ucm_pd_port_t *port = NULL;
            UCMTCPCIPORTCONTROLLER targetCtrl = NULL;
            BOOLEAN targetStarted = FALSE;
            PAPPLE_UCM_PORT_TX_STATE txState = NULL;
            AppleUcmResolveRequestPortLocked(dev, pcObj, &port, &targetCtrl,
                                             &targetStarted, &txState);
            UNREFERENCED_PARAMETER(targetCtrl);
            UNREFERENCED_PARAMETER(targetStarted);
            UNREFERENCED_PARAMETER(txState);

            PUCMTCPCI_PORT_CONTROLLER_GET_CONTROL_OUT_PARAMS outParams = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*outParams), (PVOID *)&outParams, NULL);
            if (NT_SUCCESS(status)) {
                RtlZeroMemory(outParams, sizeof(*outParams));
                apple_tcpci_regs_t regs;
                RtlZeroMemory(&regs, sizeof(regs));
                if (port != NULL && port->initialized) {
                    (void)apple_ucm_pd_get_tcpci_regs(port, &regs);
                }
                outParams->TCPCControl.AsUInt8  = regs.tcpc_control;
                outParams->RoleControl.AsUInt8  = regs.role_control;
                outParams->PowerControl.AsUInt8 = regs.power_control;
                info = sizeof(*outParams);
            }
            break;
        }

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_SET_CONTROL: {
            PUCMTCPCI_PORT_CONTROLLER_SET_CONTROL_IN_PARAMS inParams = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*inParams), (PVOID *)&inParams, NULL);
            if (NT_SUCCESS(status)) {
                apple_ucm_pd_port_t *port = NULL;
                UCMTCPCIPORTCONTROLLER targetCtrl = NULL;
                BOOLEAN targetStarted = FALSE;
                PAPPLE_UCM_PORT_TX_STATE txState = NULL;
                AppleUcmResolveRequestPortLocked(dev, inParams->PortControllerObject,
                                                 &port, &targetCtrl, &targetStarted, &txState);
                UNREFERENCED_PARAMETER(targetCtrl);
                UNREFERENCED_PARAMETER(targetStarted);
                UNREFERENCED_PARAMETER(txState);
                if (port != NULL && port->initialized) {
                    if (inParams->ControlType == UcmTcpciPortControllerTcpcControl) {
                        port->tcpci.tcpc_control = inParams->TCPCControl.AsUInt8;
                    } else if (inParams->ControlType == UcmTcpciPortControllerRoleControl) {
                        port->tcpci.role_control = inParams->RoleControl.AsUInt8;
                    } else if (inParams->ControlType == UcmTcpciPortControllerPowerControl) {
                        port->tcpci.power_control = inParams->PowerControl.AsUInt8;
                    }
                }
            }
            break;
        }

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_SET_COMMAND: {
            PUCMTCPCI_PORT_CONTROLLER_SET_COMMAND_IN_PARAMS inParams = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*inParams), (PVOID *)&inParams, NULL);
            if (NT_SUCCESS(status)) {
                apple_ucm_pd_port_t *port = NULL;
                UCMTCPCIPORTCONTROLLER targetCtrl = NULL;
                BOOLEAN targetStarted = FALSE;
                PAPPLE_UCM_PORT_TX_STATE txState = NULL;
                AppleUcmResolveRequestPortLocked(dev, inParams->PortControllerObject,
                                                 &port, &targetCtrl, &targetStarted, &txState);
                UNREFERENCED_PARAMETER(txState);
                if (port != NULL && port->initialized && !port->stub_mode &&
                    !AppleUcmIsProtectedPort(port)) {
                    if (inParams->Command == UcmTcpciPortControllerCommandEnableSinkVbus) {
                        (void)apple_ucm_pd_request_power_role_swap(port, APPLE_PD_POWER_SINK);
                    } else if (inParams->Command == UcmTcpciPortControllerCommandSourceVbusDefaultVoltage ||
                               inParams->Command == UcmTcpciPortControllerCommandSourceVbusHighVoltage) {
                        (void)apple_ucm_pd_request_power_role_swap(port, APPLE_PD_POWER_SOURCE);
                    }
                    AppleUcmEmitPortAlertsLocked(targetCtrl, targetStarted, port);
                }
            }
            break;
        }

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_SET_MESSAGE_HEADER_INFO: {
            PUCMTCPCI_PORT_CONTROLLER_SET_MESSAGE_HEADER_INFO_IN_PARAMS inParams = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*inParams), (PVOID *)&inParams, NULL);
            if (NT_SUCCESS(status)) {
                apple_ucm_pd_port_t *port = NULL;
                UCMTCPCIPORTCONTROLLER targetCtrl = NULL;
                BOOLEAN targetStarted = FALSE;
                PAPPLE_UCM_PORT_TX_STATE txState = NULL;
                AppleUcmResolveRequestPortLocked(dev, inParams->PortControllerObject,
                                                 &port, &targetCtrl, &targetStarted, &txState);
                txState->MsgHeaderInfo = inParams->MessageHeaderInfo;
                if (port != NULL && port->initialized && port->connected && !port->stub_mode &&
                    !AppleUcmIsProtectedPort(port)) {
                    apple_pd_data_role_t targetDataRole =
                        (inParams->MessageHeaderInfo.DataRole != 0u)
                            ? APPLE_PD_DATA_DFP_HOST
                            : APPLE_PD_DATA_UFP_DEVICE;
                    if (port->data_role != targetDataRole) {
                        (void)apple_ucm_pd_request_data_role_swap(port, targetDataRole);
                        AppleUcmEmitPortAlertsLocked(targetCtrl, targetStarted, port);
                    }
                }
            }
            break;
        }

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_SET_TRANSMIT_BUFFER: {
            PUCMTCPCI_PORT_CONTROLLER_SET_TRANSMIT_BUFFER_IN_PARAMS inParams = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*inParams), (PVOID *)&inParams, NULL);
            if (NT_SUCCESS(status)) {
                apple_ucm_pd_port_t *port = NULL;
                UCMTCPCIPORTCONTROLLER targetCtrl = NULL;
                BOOLEAN targetStarted = FALSE;
                PAPPLE_UCM_PORT_TX_STATE txState = NULL;
                AppleUcmResolveRequestPortLocked(dev, inParams->PortControllerObject,
                                                 &port, &targetCtrl, &targetStarted, &txState);
                UNREFERENCED_PARAMETER(port);
                UNREFERENCED_PARAMETER(targetCtrl);
                UNREFERENCED_PARAMETER(targetStarted);
                txState->TxBuf    = inParams->TransmitBuffer;
                txState->HasTxBuf = TRUE;
            }
            break;
        }

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_SET_TRANSMIT: {
            PUCMTCPCI_PORT_CONTROLLER_SET_TRANSMIT_IN_PARAMS inParams = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*inParams), (PVOID *)&inParams, NULL);
            if (NT_SUCCESS(status)) {
                apple_ucm_pd_port_t *port = NULL;
                UCMTCPCIPORTCONTROLLER targetCtrl = NULL;
                BOOLEAN targetStarted = FALSE;
                PAPPLE_UCM_PORT_TX_STATE txState = NULL;
                AppleUcmResolveRequestPortLocked(dev, inParams->PortControllerObject,
                                                 &port, &targetCtrl, &targetStarted, &txState);

                apple_pd_status_t txSt = APPLE_PD_OK;
                BOOLEAN txOk = TRUE;
                if (port != NULL && port->initialized && !port->stub_mode &&
                    !AppleUcmIsProtectedPort(port)) {
                    if (inParams->Transmit.TransmitSOPMessage == UcmTcpciPortControllerTransmitHardReset) {
                        txSt = apple_ucm_pd_hard_reset(port);
                        txOk = (txSt == APPLE_PD_OK) ? TRUE : FALSE;
                    } else if (inParams->Transmit.TransmitSOPMessage == UcmTcpciPortControllerTransmitSOP &&
                               txState->HasTxBuf) {
                        uint16_t pdHdr = (uint16_t)txState->TxBuf.Header[0] |
                                         ((uint16_t)txState->TxBuf.Header[1] << 8);
                        uint8_t msgType = (uint8_t)(pdHdr & 0x1Fu);
                        uint8_t numObjs = (uint8_t)((pdHdr >> 12) & 0x07u);

                        if (numObjs == 0u) {
                            if (msgType == 0x09u) { /* USB PD Control Message: DR_Swap */
                                apple_pd_data_role_t nextDr =
                                    (port->data_role == APPLE_PD_DATA_DFP_HOST)
                                        ? APPLE_PD_DATA_UFP_DEVICE
                                        : APPLE_PD_DATA_DFP_HOST;
                                txSt = apple_ucm_pd_request_data_role_swap(port, nextDr);
                                txOk = (txSt == APPLE_PD_OK) ? TRUE : FALSE;
                            } else if (msgType == 0x0Au) { /* USB PD Control Message: PR_Swap */
                                apple_pd_power_role_t nextPr =
                                    (port->power_role == APPLE_PD_POWER_SOURCE)
                                        ? APPLE_PD_POWER_SINK
                                        : APPLE_PD_POWER_SOURCE;
                                txSt = apple_ucm_pd_request_power_role_swap(port, nextPr);
                                txOk = (txSt == APPLE_PD_OK) ? TRUE : FALSE;
                            }
                        } else if (msgType == 0x0Fu && /* USB PD Data Message: Vendor Defined (VDM) */
                                   numObjs >= 1u &&
                                   numObjs <= (APPLE_PD_VDM_MAX_VDOS + 1u) &&
                                   (uint32_t)numObjs * 4u <= sizeof(txState->TxBuf.DataObjects)) {
                            uint32_t vdmHdr = (uint32_t)txState->TxBuf.DataObjects[0] |
                                              ((uint32_t)txState->TxBuf.DataObjects[1] << 8) |
                                              ((uint32_t)txState->TxBuf.DataObjects[2] << 16) |
                                              ((uint32_t)txState->TxBuf.DataObjects[3] << 24);
                            uint32_t vdos[APPLE_PD_VDM_MAX_VDOS];
                            RtlZeroMemory(vdos, sizeof(vdos));
                            uint8_t vdoCnt = (uint8_t)(numObjs - 1u);
                            for (uint8_t v = 0u; v < vdoCnt; v++) {
                                size_t off = 4u + ((size_t)v * 4u);
                                vdos[v] = (uint32_t)txState->TxBuf.DataObjects[off + 0u] |
                                          ((uint32_t)txState->TxBuf.DataObjects[off + 1u] << 8) |
                                          ((uint32_t)txState->TxBuf.DataObjects[off + 2u] << 16) |
                                          ((uint32_t)txState->TxBuf.DataObjects[off + 3u] << 24);
                            }
                            txSt = apple_ucm_pd_tx_vdm(port, vdmHdr, vdos, vdoCnt);
                            txOk = (txSt == APPLE_PD_OK) ? TRUE : FALSE;
                        }
                    }
                    AppleUcmEmitPortAlertsLocked(targetCtrl, targetStarted, port);
                }

                txState->HasTxBuf = FALSE;
                if (targetCtrl != NULL && targetStarted) {
                    UCMTCPCI_PORT_CONTROLLER_ALERT_DATA txAlert;
                    UCMTCPCI_PORT_CONTROLLER_ALERT_DATA_INIT(&txAlert);
                    txAlert.AlertType = txOk ? UcmTcpciPortControllerAlertTransmitSOPMessageSuccessful
                                             : UcmTcpciPortControllerAlertTransmitSOPMessageFailed;
                    UcmTcpciPortControllerAlert(targetCtrl, &txAlert, 1u);
                }
            }
            break;
        }

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_SET_RECEIVE_DETECT:
        case IOCTL_UCMTCPCI_PORT_CONTROLLER_SET_CONFIG_STANDARD_OUTPUT:
            break;

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_ENTERED:
        case IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_EXITED: {
            PUCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_ENTERED_IN_PARAMS inParams = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*inParams), (PVOID *)&inParams, NULL);
            if (NT_SUCCESS(status)) {
                apple_ucm_pd_port_t *port = NULL;
                UCMTCPCIPORTCONTROLLER targetCtrl = NULL;
                BOOLEAN targetStarted = FALSE;
                PAPPLE_UCM_PORT_TX_STATE txState = NULL;
                AppleUcmResolveRequestPortLocked(dev, inParams->PortControllerObject,
                                                 &port, &targetCtrl, &targetStarted, &txState);
                UNREFERENCED_PARAMETER(txState);
                if (port != NULL && port->initialized && port->connected &&
                    !AppleUcmIsProtectedPort(port) &&
                    inParams->SVID == APPLE_PD_SVID_DISPLAYPORT) {
                    uint32_t cmd = (IoControlCode == IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_ENTERED)
                                       ? APPLE_PD_VDM_CMD_ENTER_MODE
                                       : APPLE_PD_VDM_CMD_EXIT_MODE;
                    uint32_t vdmHdr = ((uint32_t)inParams->SVID << APPLE_PD_VDM_SVID_SHIFT) |
                                      APPLE_PD_VDM_STRUCTURED |
                                      cmd;
                    (void)apple_ucm_pd_handle_dp_vdm(port, vdmHdr, inParams->Mode);
                    AppleUcmEmitPortAlertsLocked(targetCtrl, targetStarted, port);
                }
            }
            break;
        }

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_CONFIGURED: {
            PUCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_CONFIGURED_IN_PARAMS inParams = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*inParams), (PVOID *)&inParams, NULL);
            if (NT_SUCCESS(status)) {
                apple_ucm_pd_port_t *port = NULL;
                UCMTCPCIPORTCONTROLLER targetCtrl = NULL;
                BOOLEAN targetStarted = FALSE;
                PAPPLE_UCM_PORT_TX_STATE txState = NULL;
                AppleUcmResolveRequestPortLocked(dev, inParams->PortControllerObject,
                                                 &port, &targetCtrl, &targetStarted, &txState);
                UNREFERENCED_PARAMETER(txState);
                if (port != NULL && port->initialized && port->connected &&
                    !AppleUcmIsProtectedPort(port)) {
                    apple_dp_pin_assignment_t pin = AppleUcmMapWdkDpPin(inParams->PinAssignment);
                    uint32_t vdo = (pin == APPLE_DP_PIN_NONE)
                                       ? APPLE_PD_DP_CFG_SELECT_USB
                                       : (APPLE_PD_DP_CFG_SELECT_DP_UFP_D |
                                          (((uint32_t)pin << APPLE_PD_DP_CFG_PIN_SHIFT) &
                                           APPLE_PD_DP_CFG_PIN_MASK));
                    uint32_t vdmHdr = ((uint32_t)APPLE_PD_SVID_DISPLAYPORT << APPLE_PD_VDM_SVID_SHIFT) |
                                      APPLE_PD_VDM_STRUCTURED |
                                      APPLE_PD_VDM_CMD_DP_CONFIGURE;
                    if (!port->stub_mode) {
                        (void)apple_ucm_pd_tx_vdm(port, vdmHdr, &vdo, 1u);
                    } else {
                        (void)apple_ucm_pd_handle_dp_vdm(port, vdmHdr, vdo);
                    }
                    AppleUcmEmitPortAlertsLocked(targetCtrl, targetStarted, port);
                }
            }
            break;
        }

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_HPD_STATUS_CHANGED: {
            PUCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_HPD_STATUS_CHANGED_IN_PARAMS inParams = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*inParams), (PVOID *)&inParams, NULL);
            if (NT_SUCCESS(status)) {
                apple_ucm_pd_port_t *port = NULL;
                UCMTCPCIPORTCONTROLLER targetCtrl = NULL;
                BOOLEAN targetStarted = FALSE;
                PAPPLE_UCM_PORT_TX_STATE txState = NULL;
                AppleUcmResolveRequestPortLocked(dev, inParams->PortControllerObject,
                                                 &port, &targetCtrl, &targetStarted, &txState);
                UNREFERENCED_PARAMETER(targetCtrl);
                UNREFERENCED_PARAMETER(targetStarted);
                UNREFERENCED_PARAMETER(txState);
                if (port != NULL && port->initialized && port->connected &&
                    !AppleUcmIsProtectedPort(port)) {
                    uint32_t vdo = APPLE_PD_DP_STATUS_ENABLED;
                    if (inParams->HPDStatus == UcmTcpciPortControllerHPDStatusHigh) {
                        vdo |= APPLE_PD_DP_STATUS_HPD_STATE;
                    }
                    uint32_t vdmHdr = ((uint32_t)APPLE_PD_SVID_DISPLAYPORT << APPLE_PD_VDM_SVID_SHIFT) |
                                      APPLE_PD_VDM_STRUCTURED |
                                      APPLE_PD_VDM_CMD_DP_STATUS;
                    (void)apple_ucm_pd_handle_dp_vdm(port, vdmHdr, vdo);
                }
            }
            break;
        }

        case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_DISPLAY_OUT_STATUS_CHANGED:
            break;

        case IOCTL_APPLE_POWER_GET_DP_ALTMODE: {
            if (OutputBufferLength < sizeof(apple_power_dp_altmode_status_t)) {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            apple_power_dp_altmode_status_t *outDp = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request,
                                                    sizeof(apple_power_dp_altmode_status_t),
                                                    (PVOID *)&outDp,
                                                    NULL);
            if (NT_SUCCESS(status)) {
                RtlZeroMemory(outDp, sizeof(*outDp));
                outDp->version = APPLE_DP_ALTMODE_STATUS_VERSION;
                if (dev->Port.initialized) {
                    (void)apple_ucm_pd_get_dp_altmode_status(&dev->Port, outDp);
                }
                info = sizeof(apple_power_dp_altmode_status_t);
            }
            break;
        }

        default:
            status = (DEVICE_TYPE_FROM_CTL_CODE(IoControlCode) == FILE_DEVICE_APPLE_POWER)
                         ? STATUS_INVALID_DEVICE_REQUEST
                         : STATUS_SUCCESS;
            break;
    }

    WdfWaitLockRelease(dev->PortLock);
    WdfRequestCompleteWithInformation(Request, status, info);
}

/* ==========================================================================
 * KMDF PrepareHardware / ReleaseHardware / D0Entry / D0Exit for ACPI\APPL0008
 * ========================================================================== */

static NTSTATUS
AppleUcmEvtPrepareHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);
    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext(Device);

    dev->HasI2cConnection      = FALSE;
    dev->I2cTargetOpened       = FALSE;
    dev->PortControllerStarted = FALSE;
    dev->PrimaryPortIsMagsafe  = FALSE;
    dev->HardwareReady         = FALSE;
    dev->PeerPortCount         = 0u;
    dev->PollCount             = 0u;
    RtlZeroMemory(dev->PeerPorts, sizeof(dev->PeerPorts));
    RtlZeroMemory(&dev->PrimaryTxState, sizeof(dev->PrimaryTxState));
    RtlZeroMemory(dev->PeerTxStates, sizeof(dev->PeerTxStates));
    RtlZeroMemory(dev->PeerPortControllerStarted, sizeof(dev->PeerPortControllerStarted));
    RtlZeroMemory(dev->PeerPortIsMagsafe, sizeof(dev->PeerPortIsMagsafe));
    if (dev->HasAtcMmio && dev->AtcMmio.VirtBase != NULL) {
        MmUnmapIoSpace(dev->AtcMmio.VirtBase, dev->AtcMmio.Length);
    }
    dev->HasAtcMmio            = FALSE;
    RtlZeroMemory(&dev->AtcMmio, sizeof(dev->AtcMmio));
    if (dev->HasI2cMmio && dev->I2cMmio.VirtBase != NULL) {
        MmUnmapIoSpace(dev->I2cMmio.VirtBase, dev->I2cMmio.Length);
    }
    dev->HasI2cMmio            = FALSE;
    RtlZeroMemory(&dev->I2cMmio, sizeof(dev->I2cMmio));
    for (ULONG b = 0u; b < 2u; b++) {
        if (dev->HasSpmiMmio[b] && dev->SpmiMmio[b].VirtBase != NULL) {
            MmUnmapIoSpace(dev->SpmiMmio[b].VirtBase, dev->SpmiMmio[b].Length);
        }
        dev->HasSpmiMmio[b] = FALSE;
        dev->SpmiGen[b]     = APPLE_SPMI_GEN3;
    }
    RtlZeroMemory(dev->SpmiMmio, sizeof(dev->SpmiMmio));
    RtlZeroMemory(dev->SpmiCtrl, sizeof(dev->SpmiCtrl));
    dev->SpmiBusCount          = 0u;
    dev->Transport             = APPLE_UCM_TRANSPORT_NONE;

    dev->SocId = AppleUcmDetectSoc();
    uint8_t resolvedPortIdx = 0u;
    bool resolvedCoreBar = false;

    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (ULONG i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (!dev->HasI2cConnection &&
            desc->Type == CmResourceTypeConnection &&
            desc->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            desc->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) {
            dev->I2cConnectionId.LowPart  = desc->u.Connection.IdLowPart;
            dev->I2cConnectionId.HighPart = desc->u.Connection.IdHighPart;
            dev->HasI2cConnection = TRUE;
        } else if (desc->Type == CmResourceTypeMemory && desc->u.Memory.Length > 0u) {
            uint64_t memPa = (uint64_t)desc->u.Memory.Start.QuadPart;
            uint8_t candPort = 0u;
            bool candCore = false;
            apple_spmi_gen_t spmiGen = APPLE_SPMI_GEN3;
            if (apple_spmi_is_known_mmio_base(memPa, &spmiGen)) {
                /* M4 Apple SPMI controller BAR (nub-spmi-a0 / nub-spmi-a1 -> ACE3 HPMs) */
                if (memPa == APPLE_SPMI_T8132_NUB_A0_BASE ||
                    memPa == APPLE_SPMI_T8132_NUB_A1_BASE) {
                    dev->SocId = APPLE_SOC_T8132;
                }
                ULONG minSpmiLen = (spmiGen == APPLE_SPMI_GEN4)
                                       ? APPLE_SPMI_GEN4_MIN_MMIO_SIZE
                                       : APPLE_SPMI_GEN1_MIN_MMIO_SIZE;
                if (dev->SpmiBusCount < 2u && desc->u.Memory.Length >= minSpmiLen) {
                    PVOID va = MmMapIoSpaceEx(desc->u.Memory.Start,
                                              desc->u.Memory.Length,
                                              PAGE_READWRITE | PAGE_NOCACHE);
                    if (va != NULL) {
                        ULONG slot = dev->SpmiBusCount++;
                        dev->SpmiMmio[slot].PhysBase = desc->u.Memory.Start;
                        dev->SpmiMmio[slot].Length   = desc->u.Memory.Length;
                        dev->SpmiMmio[slot].VirtBase = va;
                        dev->SpmiGen[slot]           = spmiGen;
                        dev->HasSpmiMmio[slot]       = TRUE;
                    }
                }
            } else if ((uint64_t)desc->u.Memory.Length >= APPLE_ATC_MMIO_MIN_SIZE &&
                       apple_atc_phy_resolve_port_by_mmio_base(dev->SocId,
                                                               memPa,
                                                               &candPort,
                                                               &candCore)) {
                /* Map optional ATC-PHY core MMIO ONLY when physical base matches a non-Port-0
                 * core ATC-PHY BAR (never touches Port 0 tether PHY!). */
                if (!dev->HasAtcMmio && candCore && candPort != 0u) {
                    PVOID va = MmMapIoSpaceEx(desc->u.Memory.Start,
                                              desc->u.Memory.Length,
                                              PAGE_READWRITE | PAGE_NOCACHE);
                    if (va != NULL) {
                        dev->AtcMmio.PhysBase = desc->u.Memory.Start;
                        dev->AtcMmio.Length   = desc->u.Memory.Length;
                        dev->AtcMmio.VirtBase = va;
                        dev->HasAtcMmio       = TRUE;
                        resolvedPortIdx       = candPort;
                        resolvedCoreBar       = true;
                    }
                }
            } else if (apple_spmi_is_aux_mmio_base(memPa)) {
                /* Companion nub-spmi-a0/a1 reg[1]/reg[2] aux BARs (16 KiB): never misroute to PASemi I2C! */
            } else if (!dev->HasI2cMmio &&
                       dev->SpmiBusCount == 0u &&
                       dev->SocId != APPLE_SOC_T8132 &&
                       dev->SocId != APPLE_SOC_T6040 &&
                       dev->SocId != APPLE_SOC_T6041 &&
                       desc->u.Memory.Length >= APPLE_PASEMI_I2C_MIN_SIZE &&
                       desc->u.Memory.Length <= 0x10000u) {
                /* Direct Apple PASemi I2C MMIO BAR fallback (e.g. i2c0 @ 0x235010000, size 0x4000) */
                PVOID va = MmMapIoSpaceEx(desc->u.Memory.Start,
                                          desc->u.Memory.Length,
                                          PAGE_READWRITE | PAGE_NOCACHE);
                if (va != NULL) {
                    dev->I2cMmio.PhysBase = desc->u.Memory.Start;
                    dev->I2cMmio.Length   = desc->u.Memory.Length;
                    dev->I2cMmio.VirtBase = va;
                    dev->HasI2cMmio       = TRUE;
                    /* Mask i2c0 controller interrupts immediately for polled MMIO mode */
                    AppleUcmPasemiMmioWrite32(&dev->I2cMmio, APPLE_PASEMI_I2C_IMASK, 0u);
                    AppleUcmPasemiMmioWrite32(&dev->I2cMmio, APPLE_PASEMI_I2C_SMSTA, 0xFFFFFFFFu);
                }
            }
        }
    }

    /*
     * Port 0 is ALWAYS protected (DBMa / KIS tether). Non-Port-0 starts in
     * monitor-only mode unless AtcPhyAllowMmioWrites=1 explicitly enables
     * real +0x20000/+0x20008/+0x2000C ACIOPHY crossbar / pipehandler writes.
     */
    apple_atc_mmio_ops_t atcOps;
    RtlZeroMemory(&atcOps, sizeof(atcOps));
    atcOps.read32      = AppleAtcMmioRead32;
    atcOps.write32     = AppleAtcMmioWrite32;
    atcOps.udelay      = AppleAtcUdelay;
    atcOps.region_size = AppleAtcMmioRegionSize;
    atcOps.ctx         = &dev->AtcMmio;

    if (resolvedPortIdx != 0u && resolvedCoreBar && dev->HasAtcMmio) {
        (void)apple_atc_phy_init_monitor_only(&dev->AtcPhy, dev->SocId, resolvedPortIdx, &atcOps);
        if (AppleUcmReadAllowAtcMmioWrites(Device)) {
            (void)apple_atc_phy_set_monitor_only(&dev->AtcPhy, false);
        }
    } else {
        (void)apple_atc_phy_init_protected(&dev->AtcPhy, dev->SocId, resolvedPortIdx, NULL);
    }

    apple_pd_i2c_ops_t ops;
    RtlZeroMemory(&ops, sizeof(ops));
    ops.read_reg  = AppleUcmSpbReadReg;
    ops.write_reg = AppleUcmSpbWriteReg;
    ops.ctx       = dev;
    ops.udelay    = AppleUcmUdelay;

    BOOLEAN i2cReady = FALSE;

    /* Automatic transport preference: SPMI when M4 nub-spmi BAR is present, else I2C */
    apple_ucm_transport_t prefTransport = apple_ucm_select_transport(
        dev->SocId,
        dev->SpmiBusCount > 0u,
        dev->HasI2cConnection != FALSE,
        dev->HasI2cMmio != FALSE);

    /* Transport 1 (M4 Family): Apple SPMI controller + ACE3 (usbc,sn201202x,spmi) */
    if (prefTransport == APPLE_UCM_TRANSPORT_SPMI_ACE3 && dev->SpmiBusCount > 0u) {
        size_t hpmTableCount = 0u;
        const apple_ace3_hpm_desc_t *hpmTable = apple_ace3_get_hpm_table(dev->SocId, &hpmTableCount);

        for (ULONG b = 0u; b < dev->SpmiBusCount && b < 2u; b++) {
            if (!dev->HasSpmiMmio[b] || dev->SpmiMmio[b].VirtBase == NULL) {
                continue;
            }
            uint64_t busPa = (uint64_t)dev->SpmiMmio[b].PhysBase.QuadPart;
            uint8_t busIdx = (busPa == APPLE_SPMI_T6041_NUB_A1_BASE ||
                              busPa == APPLE_SPMI_T8132_NUB_A1_BASE) ? 1u : 0u;

            /* Skip unpopulated SPMI buses (e.g. empty nub-spmi-a1 on T8132 Mac16,13) */
            BOOLEAN busHasHpm = FALSE;
            for (size_t h = 0u; h < hpmTableCount; h++) {
                if (hpmTable[h].bus_index == busIdx) {
                    busHasHpm = TRUE;
                    break;
                }
            }
            if (!busHasHpm) {
                continue;
            }

            apple_spmi_mmio_ops_t spmiMmioOps;
            RtlZeroMemory(&spmiMmioOps, sizeof(spmiMmioOps));
            spmiMmioOps.read32      = AppleUcmSpmiMmioRead32;
            spmiMmioOps.write32     = AppleUcmSpmiMmioWrite32;
            spmiMmioOps.udelay      = AppleUcmSpmiUdelay;
            spmiMmioOps.region_size = AppleUcmSpmiMmioRegionSize;
            spmiMmioOps.ctx         = &dev->SpmiMmio[b];

            if (apple_spmi_init(&dev->SpmiCtrl[b], dev->SpmiGen[b], &spmiMmioOps) != APPLE_SPMI_OK) {
                continue;
            }
            apple_pd_i2c_ops_t spmiPdOps;
            if (apple_ace3_build_pd_ops(&dev->SpmiCtrl[b], &spmiPdOps) != APPLE_SPMI_OK) {
                continue;
            }

            for (size_t h = 0u; h < hpmTableCount; h++) {
                if (hpmTable[h].bus_index != busIdx) {
                    continue;
                }
                uint8_t pIdx = hpmTable[h].logical_port;
                uint8_t sid  = hpmTable[h].spmi_sid;
                apple_ucm_pd_port_t *slot = NULL;
                BOOLEAN isPeerSlot = FALSE;
                if (!i2cReady) {
                    slot = &dev->Port;
                } else if (dev->PeerPortCount < (APPLE_UCM_MAX_CONTROLLERS - 1u)) {
                    slot = &dev->PeerPorts[dev->PeerPortCount];
                    isPeerSlot = TRUE;
                }
                if (slot == NULL) {
                    break;
                }
                if (apple_ucm_pd_init(slot, pIdx, sid, &spmiPdOps) == APPLE_PD_OK) {
                    dev->Transport = APPLE_UCM_TRANSPORT_SPMI_ACE3;
                    if (!isPeerSlot) {
                        dev->PrimaryPortIsMagsafe = hpmTable[h].is_magsafe ? TRUE : FALSE;
                        i2cReady = TRUE;
                    } else {
                        dev->PeerPortIsMagsafe[dev->PeerPortCount] = hpmTable[h].is_magsafe ? TRUE : FALSE;
                        dev->PeerPortCount++;
                    }
                }
            }
        }
    }

    /* Transport 2 (M1/M2 CD3217): Windows SPB I2C Connection */
    if (!i2cReady && dev->HasI2cConnection) {
        if (dev->I2cTarget == NULL) {
            WDF_OBJECT_ATTRIBUTES tgtAttrs;
            WDF_OBJECT_ATTRIBUTES_INIT(&tgtAttrs);
            tgtAttrs.ParentObject = Device;
            NTSTATUS tgtSt = WdfIoTargetCreate(Device, &tgtAttrs, &dev->I2cTarget);
            if (!NT_SUCCESS(tgtSt)) {
                return tgtSt;
            }
        }

        DECLARE_UNICODE_STRING_SIZE(devicePath, RESOURCE_HUB_PATH_SIZE);
        NTSTATUS pathSt = RESOURCE_HUB_CREATE_PATH_FROM_ID(&devicePath,
                                                           dev->I2cConnectionId.LowPart,
                                                           dev->I2cConnectionId.HighPart);
        if (NT_SUCCESS(pathSt)) {
            WDF_IO_TARGET_OPEN_PARAMS openParams;
            WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&openParams,
                                                        &devicePath,
                                                        GENERIC_READ | GENERIC_WRITE);
            openParams.ShareAccess       = 0;
            openParams.CreateDisposition = FILE_OPEN;
            openParams.FileAttributes    = FILE_ATTRIBUTE_NORMAL;

            NTSTATUS openSt = WdfIoTargetOpen(dev->I2cTarget, &openParams);
            if (NT_SUCCESS(openSt)) {
                dev->I2cTargetOpened = TRUE;
                if (apple_ucm_pd_init(&dev->Port, 0u, 0x38u, &ops) == APPLE_PD_OK) {
                    dev->Transport = APPLE_UCM_TRANSPORT_SPB_I2C;
                    i2cReady = TRUE;
                }
            }
        }
    }

    /* Transport 3 (M1/M2 CD3217): Direct Apple PASemi I2C MMIO fallback */
    if (!i2cReady && dev->HasI2cMmio) {
        /* Direct Apple PASemi I2C MMIO fallback when SPB is absent:
         * probe all 3 real TI CD3217 PD controllers on i2c0 (0x38, 0x3F, 0x3A). */
        static const uint8_t kCd3217Addrs[APPLE_CD3217_MAX_CONTROLLERS] = {
            APPLE_CD3217_ADDR_PORT0,
            APPLE_CD3217_ADDR_PORT1,
            APPLE_CD3217_ADDR_PORT2
        };
        apple_pd_i2c_ops_t mmioOps;
        RtlZeroMemory(&mmioOps, sizeof(mmioOps));
        mmioOps.read_reg  = AppleUcmPasemiReadReg;
        mmioOps.write_reg = AppleUcmPasemiWriteReg;
        mmioOps.ctx       = dev;
        mmioOps.udelay    = AppleUcmUdelay;

        for (ULONG idx = 0u; idx < APPLE_CD3217_MAX_CONTROLLERS; idx++) {
            apple_ucm_pd_port_t *slot = NULL;
            BOOLEAN isPeerSlot = FALSE;
            if (!i2cReady) {
                slot = &dev->Port;
            } else if (dev->PeerPortCount < (APPLE_UCM_MAX_CONTROLLERS - 1u)) {
                slot = &dev->PeerPorts[dev->PeerPortCount];
                isPeerSlot = TRUE;
            }
            if (slot == NULL) {
                break;
            }
            for (ULONG attempt = 0u; attempt < 2u; attempt++) {
                if (apple_ucm_pd_init(slot, (uint8_t)idx, kCd3217Addrs[idx], &mmioOps) == APPLE_PD_OK) {
                    dev->Transport = APPLE_UCM_TRANSPORT_PASEMI_I2C;
                    if (!isPeerSlot) {
                        i2cReady = TRUE;
                    } else {
                        dev->PeerPortCount++;
                    }
                    break;
                }
            }
        }
    }

    if (!i2cReady) {
        /* Safe disconnected TCPCI state when neither SPMI, SPB, nor PASemi I2C responds */
        dev->Transport = APPLE_UCM_TRANSPORT_NONE;
        (void)apple_ucm_pd_init_disconnected(&dev->Port, 0u, APPLE_CD3217_ADDR_PORT0);
    }

    /* Bind ATC-PHY crossbar to the matching logical port (default primary Port if Port 0) */
    apple_ucm_pd_port_t *atcBoundPort = AppleUcmFindPortByIndexLocked(dev, (uint32_t)resolvedPortIdx);
    if (atcBoundPort == NULL) {
        atcBoundPort = &dev->Port;
    }
    (void)apple_ucm_pd_attach_atc_phy(atcBoundPort, &dev->AtcPhy);

    /* Register UcmTcpciCx Port Controllers for primary AND active peer ports when _PLD is present */
    if (dev->UcmCxReady) {
        if (dev->HwQueue == NULL) {
            WDF_IO_QUEUE_CONFIG qCfg;
            WDF_IO_QUEUE_CONFIG_INIT(&qCfg, WdfIoQueueDispatchSequential);
            qCfg.EvtIoDeviceControl = AppleUcmEvtIoDeviceControl;
            WDF_OBJECT_ATTRIBUTES qAttrs;
            WDF_OBJECT_ATTRIBUTES_INIT(&qAttrs);
            qAttrs.ExecutionLevel = WdfExecutionLevelPassive;
            NTSTATUS qSt = WdfIoQueueCreate(Device, &qCfg, &qAttrs, &dev->HwQueue);
            if (!NT_SUCCESS(qSt)) {
                dev->UcmCxReady = FALSE;
            }
        }

        if (dev->UcmCxReady && dev->HwQueue != NULL) {
            UCMTCPCI_PORT_CONTROLLER_IDENTIFICATION ident;
            UCMTCPCI_PORT_CONTROLLER_IDENTIFICATION_INIT(&ident);
            ident.VendorId  = 0x05ACu; /* Apple Inc. */
            ident.ProductId = (dev->Transport == APPLE_UCM_TRANSPORT_SPMI_ACE3) ? 0x2012u : 0x3217u;
            ident.DeviceId  = 0x0001u;
            ident.TypeCRevisionInBcd                 = 0x0200u; /* USB Type-C 2.1 */
            ident.PDRevisionAndVersionInBcd          = 0x0310u; /* USB PD 3.1 EPR */
            ident.PDInterfaceRevisionAndVersionInBcd = 0x0200u;

            UCMTCPCI_PORT_CONTROLLER_CAPABILITIES caps;
            UCMTCPCI_PORT_CONTROLLER_CAPABILITIES_INIT(&caps);
            caps.IsPowerDeliveryCapable = TRUE;
            caps.DeviceCapabilities1.SourceVbus = 1u;
            caps.DeviceCapabilities1.SourceHighVoltageVbus = 1u;
            caps.DeviceCapabilities1.SinkVbus = 1u;
            caps.DeviceCapabilities1.RolesSupported = UcmTcpciPortControllerRoleSourceSinkDRP;
            caps.DeviceCapabilities1.SourceResistorSupported = UcmTcpciPortControllerRpDefault1500mA3000mA;

            UCMTCPCI_PORT_CONTROLLER_CONFIG pcCfg;
            UCMTCPCI_PORT_CONTROLLER_CONFIG_INIT(&pcCfg, &ident, &caps);

            if (!dev->PrimaryPortIsMagsafe) {
                if (dev->PortController == NULL) {
                    NTSTATUS pcSt = UcmTcpciPortControllerCreate(Device, &pcCfg, WDF_NO_OBJECT_ATTRIBUTES,
                                                                 &dev->PortController);
                    if (!NT_SUCCESS(pcSt)) {
                        dev->UcmCxReady = FALSE;
                    } else {
                        UcmTcpciPortControllerSetHardwareRequestQueue(dev->PortController, dev->HwQueue);
                    }
                }
                if (dev->UcmCxReady && dev->PortController != NULL && !dev->PortControllerStarted) {
                    if (NT_SUCCESS(UcmTcpciPortControllerStart(dev->PortController))) {
                        dev->PortControllerStarted = TRUE;
                    }
                }
            }

            /* Also register & start UcmTcpciCx PortControllers for USB-C PeerPorts[]
             * (skip MagSafe 3 HPMs so T8132 registers 2 USB-C connectors, T604x registers 3). */
            for (ULONG i = 0u; i < dev->PeerPortCount && i < (APPLE_UCM_MAX_CONTROLLERS - 1u); i++) {
                if (!dev->PeerPorts[i].initialized || dev->PeerPortIsMagsafe[i]) {
                    continue;
                }
                if (dev->PeerPortControllers[i] == NULL) {
                    UCMTCPCI_PORT_CONTROLLER_IDENTIFICATION peerIdent = ident;
                    peerIdent.DeviceId = (UINT16)(0x0002u + i);
                    UCMTCPCI_PORT_CONTROLLER_CONFIG peerCfg;
                    UCMTCPCI_PORT_CONTROLLER_CONFIG_INIT(&peerCfg, &peerIdent, &caps);
                    if (NT_SUCCESS(UcmTcpciPortControllerCreate(Device, &peerCfg,
                                                                WDF_NO_OBJECT_ATTRIBUTES,
                                                                &dev->PeerPortControllers[i]))) {
                        UcmTcpciPortControllerSetHardwareRequestQueue(dev->PeerPortControllers[i],
                                                                      dev->HwQueue);
                    }
                }
                if (dev->PeerPortControllers[i] != NULL && !dev->PeerPortControllerStarted[i]) {
                    if (NT_SUCCESS(UcmTcpciPortControllerStart(dev->PeerPortControllers[i]))) {
                        dev->PeerPortControllerStarted[i] = TRUE;
                    }
                }
            }
        }
    }

    dev->HardwareReady = TRUE;
    AppleUcmRegisterActive(dev);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleUcmEvtD0Entry(
    _In_ WDFDEVICE              Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
)
{
    UNREFERENCED_PARAMETER(PreviousState);
    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext(Device);
    (void)InterlockedExchange(&dev->InD0, 1);

    if (dev->HardwareReady) {
        uint64_t nowMs = AppleUcmNowMs();
        WdfWaitLockAcquire(dev->PortLock, NULL);
        dev->PollCount++;
        (void)AppleUcmPollOrHandlePortLocked(&dev->Port, nowMs);
        for (ULONG i = 0u; i < dev->PeerPortCount && i < (APPLE_UCM_MAX_CONTROLLERS - 1u); i++) {
            (void)AppleUcmPollOrHandlePortLocked(&dev->PeerPorts[i], nowMs);
        }
        (void)apple_ucm_pd_sync_atc_phy(&dev->Port);
        WdfWaitLockRelease(dev->PortLock);

        /* Start 200 ms hotplug & PD contract poll timer when live non-stub I2C HW is present. */
        if (AppleUcmHasLiveI2c(dev) && dev->PollTimer != NULL) {
            WdfTimerStart(dev->PollTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_UCM_POLL_PERIOD_MS));
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleUcmEvtD0Exit(
    _In_ WDFDEVICE              Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
)
{
    UNREFERENCED_PARAMETER(TargetState);
    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext(Device);
    (void)InterlockedExchange(&dev->InD0, 0);

    if (dev->PollTimer != NULL) {
        WdfTimerStop(dev->PollTimer, TRUE);
        WdfTimerStop(dev->PollTimer, TRUE);
    }
    if (dev->PollWorkItem != NULL) {
        WdfWorkItemFlush(dev->PollWorkItem);
    }

    if (dev->PortLock != NULL) {
        WdfWaitLockAcquire(dev->PortLock, NULL);
        if (dev->AtcPhy.initialized) {
            (void)apple_atc_phy_power_down(&dev->AtcPhy);
        }
        WdfWaitLockRelease(dev->PortLock);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleUcmEvtReleaseHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext(Device);

    AppleUcmUnregisterActive(dev);
    (void)InterlockedExchange(&dev->InD0, 0);

    if (dev->PollTimer != NULL) {
        WdfTimerStop(dev->PollTimer, TRUE);
        WdfTimerStop(dev->PollTimer, TRUE);
    }
    if (dev->PollWorkItem != NULL) {
        WdfWorkItemFlush(dev->PollWorkItem);
    }

    if (dev->PortLock != NULL) {
        WdfWaitLockAcquire(dev->PortLock, NULL);
        if (dev->AtcPhy.initialized) {
            (void)apple_atc_phy_power_down(&dev->AtcPhy);
        }
        WdfWaitLockRelease(dev->PortLock);
    }

    if (dev->PortController != NULL && dev->PortControllerStarted) {
        UcmTcpciPortControllerStop(dev->PortController);
        dev->PortControllerStarted = FALSE;
    }
    for (ULONG i = 0u; i < (APPLE_UCM_MAX_CONTROLLERS - 1u); i++) {
        if (dev->PeerPortControllers[i] != NULL && dev->PeerPortControllerStarted[i]) {
            UcmTcpciPortControllerStop(dev->PeerPortControllers[i]);
            dev->PeerPortControllerStarted[i] = FALSE;
        }
    }
    if (dev->I2cTarget != NULL && dev->I2cTargetOpened) {
        WdfIoTargetClose(dev->I2cTarget);
        dev->I2cTargetOpened = FALSE;
    }
    if (dev->HasAtcMmio && dev->AtcMmio.VirtBase != NULL) {
        MmUnmapIoSpace(dev->AtcMmio.VirtBase, dev->AtcMmio.Length);
        dev->AtcMmio.VirtBase = NULL;
        dev->AtcMmio.Length   = 0u;
        dev->HasAtcMmio       = FALSE;
    }
    if (dev->HasI2cMmio && dev->I2cMmio.VirtBase != NULL) {
        MmUnmapIoSpace(dev->I2cMmio.VirtBase, dev->I2cMmio.Length);
        dev->I2cMmio.VirtBase = NULL;
        dev->I2cMmio.Length   = 0u;
        dev->HasI2cMmio       = FALSE;
    }
    for (ULONG b = 0u; b < 2u; b++) {
        if (dev->HasSpmiMmio[b] && dev->SpmiMmio[b].VirtBase != NULL) {
            MmUnmapIoSpace(dev->SpmiMmio[b].VirtBase, dev->SpmiMmio[b].Length);
            dev->SpmiMmio[b].VirtBase = NULL;
            dev->SpmiMmio[b].Length   = 0u;
            dev->HasSpmiMmio[b]       = FALSE;
        }
    }
    RtlZeroMemory(dev->SpmiCtrl, sizeof(dev->SpmiCtrl));
    dev->SpmiBusCount         = 0u;
    dev->Transport            = APPLE_UCM_TRANSPORT_NONE;
    dev->PeerPortCount        = 0u;
    dev->PrimaryPortIsMagsafe = FALSE;
    RtlZeroMemory(dev->PeerPortIsMagsafe, sizeof(dev->PeerPortIsMagsafe));
    return STATUS_SUCCESS;
}

static BOOLEAN
AppleUcmPdoHasAcpiPld(
    _In_ PWDFDEVICE_INIT DeviceInit
)
{
    PDEVICE_OBJECT pdo = WdfFdoInitWdmGetPhysicalDevice(DeviceInit);
    if (pdo == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    ACPI_EVAL_INPUT_BUFFER inBuf;
    RtlZeroMemory(&inBuf, sizeof(inBuf));
    inBuf.Signature         = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    inBuf.MethodNameAsUlong = (ULONG)'DLP_'; /* "_PLD" little-endian */

    UCHAR outRaw[sizeof(ACPI_EVAL_OUTPUT_BUFFER) + 64u];
    RtlZeroMemory(outRaw, sizeof(outRaw));

    KEVENT evt;
    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    IO_STATUS_BLOCK iosb;
    RtlZeroMemory(&iosb, sizeof(iosb));

    PIRP irp = IoBuildDeviceIoControlRequest(IOCTL_ACPI_EVAL_METHOD,
                                             pdo,
                                             &inBuf,
                                             sizeof(inBuf),
                                             outRaw,
                                             sizeof(outRaw),
                                             FALSE,
                                             &evt,
                                             &iosb);
    if (irp == NULL) {
        return FALSE;
    }

    NTSTATUS st = IoCallDriver(pdo, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    return NT_SUCCESS(st) ? TRUE : FALSE;
}

static VOID
AppleUcmEvtDeviceCleanup(
    _In_ WDFOBJECT DeviceObject
)
{
    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext((WDFDEVICE)DeviceObject);
    if (dev != NULL) {
        AppleUcmUnregisterActive(dev);
    }
    AsiWinVlinkOnPnpDeviceCleanup(DeviceObject);
}

NTSTATUS
AppleUcmPdDeviceAdd(
    _In_    WDFDRIVER       Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleUcmEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleUcmEvtReleaseHardware;
    pnp.EvtDeviceD0Entry         = AppleUcmEvtD0Entry;
    pnp.EvtDeviceD0Exit          = AppleUcmEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    /* UcmTcpciCx requires ACPI _PLD connector descriptors and returns
     * STATUS_ACPI_INVALID_DATA (0xC014000F) when absent. Only attach UcmTcpciCx
     * when _PLD is present; otherwise run cleanly in direct CD3217 I2C + ATC-PHY mode. */
    BOOLEAN ucmInitOk = FALSE;
    if (AppleUcmPdoHasAcpiPld(DeviceInit)) {
        ucmInitOk = NT_SUCCESS(UcmTcpciDeviceInitInitialize(DeviceInit)) ? TRUE : FALSE;
    }

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_UCM_PD_CONTEXT);
    attrs.EvtCleanupCallback = AppleUcmEvtDeviceCleanup;

    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    AsiWinVlinkOnPnpDeviceCreated(Driver);

    PAPPLE_UCM_PD_CONTEXT dev = AppleUcmGetContext(device);
    dev->Device     = device;
    dev->UcmCxReady = FALSE;

    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = device;
    status = WdfWaitLockCreate(&lockAttrs, &dev->PortLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_WORKITEM_CONFIG wiCfg;
    WDF_WORKITEM_CONFIG_INIT(&wiCfg, AppleUcmEvtPollWorkItem);
    WDF_OBJECT_ATTRIBUTES wiAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
    wiAttrs.ParentObject = device;
    status = WdfWorkItemCreate(&wiCfg, &wiAttrs, &dev->PollWorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* One-shot passive timer (KMDF forbids Period != 0 with WdfExecutionLevelPassive);
     * re-armed inside AppleUcmPollTimerFunc every 200 ms when live I2C hardware is ready. */
    WDF_TIMER_CONFIG tCfg;
    WDF_TIMER_CONFIG_INIT(&tCfg, AppleUcmPollTimerFunc);
    WDF_OBJECT_ATTRIBUTES tAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&tAttrs);
    tAttrs.ParentObject = device;
    tAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&tCfg, &tAttrs, &dev->PollTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (ucmInitOk) {
        UCMTCPCI_DEVICE_CONFIG ucmCfg;
        UCMTCPCI_DEVICE_CONFIG_INIT(&ucmCfg);
        if (NT_SUCCESS(UcmTcpciDeviceInitialize(device, &ucmCfg))) {
            dev->UcmCxReady = TRUE;
        }
    }

    WDF_INTERRUPT_CONFIG irqCfg;
    WDF_INTERRUPT_CONFIG_INIT(&irqCfg, AppleUcmEvtIsr, NULL);
    irqCfg.EvtInterruptWorkItem = AppleUcmEvtInterruptWorkItem;
    return WdfInterruptCreate(device, &irqCfg, WDF_NO_OBJECT_ATTRIBUTES, &dev->Interrupt);
}

/* ==========================================================================
 * Standalone Apple ATC-PHY Device (ACPI\APPL000C / ATC0)
 * ========================================================================== */

static VOID
AppleAtcEvtIoDeviceControl(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     OutputBufferLength,
    _In_ size_t     InputBufferLength,
    _In_ ULONG      IoControlCode
)
{
    UNREFERENCED_PARAMETER(InputBufferLength);

    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_ATC_PHY_CONTEXT dev = AppleAtcGetContext(device);

    if (IoControlCode == IOCTL_APPLE_POWER_GET_DP_ALTMODE) {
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
        WdfWaitLockAcquire(dev->PhyLock, NULL);
        if (dev->Phy.initialized) {
            (void)apple_atc_phy_get_status(&dev->Phy, outDp);
        } else {
            RtlZeroMemory(outDp, sizeof(*outDp));
            outDp->version = APPLE_DP_ALTMODE_STATUS_VERSION;
        }
        WdfWaitLockRelease(dev->PhyLock);

        WdfRequestCompleteWithInformation(Request,
                                          STATUS_SUCCESS,
                                          sizeof(apple_power_dp_altmode_status_t));
        return;
    }

    WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
}

static NTSTATUS
AppleAtcEvtPrepareHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);
    PAPPLE_ATC_PHY_CONTEXT dev = AppleAtcGetContext(Device);

    dev->SocId         = AppleUcmDetectSoc();
    if (dev->HasMmio && dev->Mmio.VirtBase != NULL) {
        MmUnmapIoSpace(dev->Mmio.VirtBase, dev->Mmio.Length);
    }
    dev->HasMmio       = FALSE;
    dev->HardwareReady = FALSE;
    RtlZeroMemory(&dev->Mmio, sizeof(dev->Mmio));

    uint8_t resolvedPortIdx = 0u;
    bool havePort = false;
    bool isCoreBar = false;

    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (ULONG i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc->Type == CmResourceTypeMemory &&
            (uint64_t)desc->u.Memory.Length >= APPLE_ATC_MMIO_MIN_SIZE) {
            uint8_t candPort = 0u;
            bool candCore = false;
            if (apple_atc_phy_resolve_port_by_mmio_base(dev->SocId,
                                                        (uint64_t)desc->u.Memory.Start.QuadPart,
                                                        &candPort,
                                                        &candCore)) {
                if (!havePort) {
                    resolvedPortIdx = candPort;
                    havePort = true;
                }
                /* NEVER map or write Port 0 tether PHY MMIO or non-core LPDPTX BARs! */
                if (!dev->HasMmio && candCore && candPort != 0u) {
                    PVOID va = MmMapIoSpaceEx(desc->u.Memory.Start,
                                              desc->u.Memory.Length,
                                              PAGE_READWRITE | PAGE_NOCACHE);
                    if (va != NULL) {
                        dev->Mmio.PhysBase = desc->u.Memory.Start;
                        dev->Mmio.Length   = desc->u.Memory.Length;
                        dev->Mmio.VirtBase = va;
                        dev->HasMmio       = TRUE;
                        resolvedPortIdx    = candPort;
                        isCoreBar          = true;
                    }
                }
            }
        }
    }

    apple_atc_mmio_ops_t atcOps;
    RtlZeroMemory(&atcOps, sizeof(atcOps));
    atcOps.read32      = AppleAtcMmioRead32;
    atcOps.write32     = AppleAtcMmioWrite32;
    atcOps.udelay      = AppleAtcUdelay;
    atcOps.region_size = AppleAtcMmioRegionSize;
    atcOps.ctx         = &dev->Mmio;

    /*
     * Port 0 is ALWAYS tether-protected (ZERO MMIO reads/writes). Non-Port-0
     * core BARs start safely in monitor-only mode unless AtcPhyAllowMmioWrites=1
     * opts into real +0x20000/+0x20008/+0x2000C ACIOPHY / PIPEHANDLER writes.
     */
    if (resolvedPortIdx != 0u && isCoreBar && dev->HasMmio) {
        (void)apple_atc_phy_init_monitor_only(&dev->Phy, dev->SocId, resolvedPortIdx, &atcOps);
        if (AppleUcmReadAllowAtcMmioWrites(Device)) {
            (void)apple_atc_phy_set_monitor_only(&dev->Phy, false);
        }
    } else {
        (void)apple_atc_phy_init_protected(&dev->Phy, dev->SocId, resolvedPortIdx, NULL);
    }
    dev->HardwareReady = TRUE;
    if (resolvedPortIdx < APPLE_ATC_MAX_PORTS) {
        (void)InterlockedExchangePointer((volatile PVOID *)&g_ActiveAtcCtx[resolvedPortIdx], dev);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleAtcEvtD0Entry(
    _In_ WDFDEVICE              Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
)
{
    UNREFERENCED_PARAMETER(PreviousState);
    PAPPLE_ATC_PHY_CONTEXT dev = AppleAtcGetContext(Device);
    dev->InD0 = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleAtcEvtD0Exit(
    _In_ WDFDEVICE              Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
)
{
    UNREFERENCED_PARAMETER(TargetState);
    PAPPLE_ATC_PHY_CONTEXT dev = AppleAtcGetContext(Device);
    dev->InD0 = FALSE;

    if (dev->PhyLock != NULL) {
        WdfWaitLockAcquire(dev->PhyLock, NULL);
        if (dev->Phy.initialized) {
            (void)apple_atc_phy_power_down(&dev->Phy);
        }
        WdfWaitLockRelease(dev->PhyLock);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleAtcEvtReleaseHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAPPLE_ATC_PHY_CONTEXT dev = AppleAtcGetContext(Device);

    for (uint32_t p = 0u; p < APPLE_ATC_MAX_PORTS; p++) {
        (void)InterlockedCompareExchangePointer((volatile PVOID *)&g_ActiveAtcCtx[p], NULL, dev);
    }

    dev->HardwareReady = FALSE;
    dev->InD0          = FALSE;

    if (dev->PhyLock != NULL) {
        WdfWaitLockAcquire(dev->PhyLock, NULL);
        if (dev->Phy.initialized) {
            (void)apple_atc_phy_power_down(&dev->Phy);
        }
        WdfWaitLockRelease(dev->PhyLock);
    }

    if (dev->HasMmio && dev->Mmio.VirtBase != NULL) {
        MmUnmapIoSpace(dev->Mmio.VirtBase, dev->Mmio.Length);
        dev->Mmio.VirtBase = NULL;
        dev->Mmio.Length   = 0u;
        dev->HasMmio       = FALSE;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AppleAtcPhyDeviceAdd(
    _In_    WDFDRIVER       Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleAtcEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleAtcEvtReleaseHardware;
    pnp.EvtDeviceD0Entry         = AppleAtcEvtD0Entry;
    pnp.EvtDeviceD0Exit          = AppleAtcEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_ATC_PHY_CONTEXT);
    attrs.EvtCleanupCallback = AsiWinVlinkOnPnpDeviceCleanup;

    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    AsiWinVlinkOnPnpDeviceCreated(Driver);

    PAPPLE_ATC_PHY_CONTEXT dev = AppleAtcGetContext(device);
    dev->Device = device;

    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = device;
    status = WdfWaitLockCreate(&lockAttrs, &dev->PhyLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.EvtIoDeviceControl = AppleAtcEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES qAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&qAttrs);
    qAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &qCfg, &qAttrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    UNICODE_STRING symLink;
    RtlInitUnicodeString(&symLink, L"\\DosDevices\\ApplePowerATC");
    (void)WdfDeviceCreateSymbolicLink(device, &symLink);
    return STATUS_SUCCESS;
}

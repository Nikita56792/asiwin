/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * AsiWinLink — Wave 1 High-Speed EL2 VLink Kernel Conduit (\\.\AsiWinLink)
 *
 * Exposes a hardened Admin/SYSTEM-only KMDF Control Device (\Device\AsiWinLink,
 * symlink \DosDevices\AsiWinLink -> \\.\AsiWinLink) inside ApplePower.sys that
 * bridges buffered user-mode IOCTLs (<= 16 KiB) directly to m1n1 EL2
 * hv_win_vuart.c via SMCCC64 HVC #0 (0xC600000C..0xC600000E).
 */

#include "apple_power_win.h"
#include "asiwin_vlink_ioctl.h"

#define ASIWIN_VLINK_WRITE_MAX_RETRIES  16u
#define ASIWIN_VLINK_WRITE_RETRY_US     250u

#if defined(_MSC_VER) && defined(_M_ARM64)
extern uint64_t AsiWinVlinkHvcCall(_In_ uint64_t Fid, _In_ uint64_t Arg1, _In_ uint64_t Arg2);
#elif defined(__aarch64__)
static uint64_t
AsiWinVlinkHvcCall(
    _In_ uint64_t Fid,
    _In_ uint64_t Arg1,
    _In_ uint64_t Arg2
)
{
    register uint64_t x0 __asm__("x0") = Fid;
    register uint64_t x1 __asm__("x1") = Arg1;
    register uint64_t x2 __asm__("x2") = Arg2;
    __asm__ volatile("dmb sy\n\t"
                     "hvc #0\n\t"
                     "dmb sy"
                     : "+r"(x0), "+r"(x1), "+r"(x2)
                     :
                     : "x3", "memory");
    return x0;
}
#else
static uint64_t
AsiWinVlinkHvcCall(
    _In_ uint64_t Fid,
    _In_ uint64_t Arg1,
    _In_ uint64_t Arg2
)
{
    UNREFERENCED_PARAMETER(Fid);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);
    return ~0ULL;
}
#endif

static WDFWAITLOCK   g_VlinkCtrlLock = WDF_NO_HANDLE;
static WDFDEVICE     g_VlinkCtrlDev  = WDF_NO_HANDLE;
static volatile LONG g_VlinkPnpRefs  = 0;

/* ==========================================================================
 * IOCTL Dispatch for \\.\AsiWinLink (Strictly Bounds-Checked <= 16384 Bytes)
 * ========================================================================== */

static VOID
AsiWinVlinkEvtIoDeviceControl(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     OutputBufferLength,
    _In_ size_t     InputBufferLength,
    _In_ ULONG      IoControlCode
)
{
    UNREFERENCED_PARAMETER(Queue);

    switch (IoControlCode) {
        case IOCTL_ASIWIN_VLINK_WRITE: {
            if (InputBufferLength > ASIWIN_VLINK_MAX_TRANSFER) {
                WdfRequestComplete(Request, STATUS_INVALID_BUFFER_SIZE);
                return;
            }
            if (OutputBufferLength > 0u && OutputBufferLength < sizeof(uint32_t)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }
            if (OutputBufferLength > ASIWIN_VLINK_MAX_TRANSFER) {
                WdfRequestComplete(Request, STATUS_INVALID_BUFFER_SIZE);
                return;
            }

            if (InputBufferLength == 0u) {
                if (OutputBufferLength >= sizeof(uint64_t)) {
                    uint64_t *out64 = NULL;
                    NTSTATUS outSt = WdfRequestRetrieveOutputBuffer(Request,
                                                                    sizeof(uint64_t),
                                                                    (PVOID *)&out64,
                                                                    NULL);
                    if (!NT_SUCCESS(outSt)) {
                        WdfRequestComplete(Request, outSt);
                        return;
                    }
                    *out64 = 0ULL;
                    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(uint64_t));
                } else if (OutputBufferLength >= sizeof(uint32_t)) {
                    uint32_t *out32 = NULL;
                    NTSTATUS outSt = WdfRequestRetrieveOutputBuffer(Request,
                                                                    sizeof(uint32_t),
                                                                    (PVOID *)&out32,
                                                                    NULL);
                    if (!NT_SUCCESS(outSt)) {
                        WdfRequestComplete(Request, outSt);
                        return;
                    }
                    *out32 = 0u;
                    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(uint32_t));
                } else {
                    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0u);
                }
                return;
            }

            PVOID inBuf = NULL;
            NTSTATUS st = WdfRequestRetrieveInputBuffer(Request,
                                                        InputBufferLength,
                                                        &inBuf,
                                                        NULL);
            if (!NT_SUCCESS(st) || inBuf == NULL) {
                WdfRequestComplete(Request, NT_SUCCESS(st) ? STATUS_INVALID_PARAMETER : st);
                return;
            }

            /*
             * METHOD_BUFFERED SystemBuffer is NonPagedPool (permanently mapped in
             * EL1 page tables), so EL2 hv_translate(gva) succeeds across all pages.
             */
            if (OutputBufferLength >= sizeof(uint32_t)) {
                /* Caller supplied an output buffer: single HVC write, return exact bytes written. */
                uint64_t wrote = AsiWinVlinkHvcCall(WEL2_VLINK_WRITE_ID,
                                                    (uint64_t)(ULONG_PTR)inBuf,
                                                    (uint64_t)InputBufferLength);
                if (wrote == ~0ULL) {
                    WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
                    return;
                }
                if (wrote > (uint64_t)InputBufferLength) {
                    WdfRequestComplete(Request, STATUS_IO_DEVICE_ERROR);
                    return;
                }
                if (OutputBufferLength >= sizeof(uint64_t)) {
                    uint64_t *out64 = NULL;
                    NTSTATUS outSt = WdfRequestRetrieveOutputBuffer(Request,
                                                                    sizeof(uint64_t),
                                                                    (PVOID *)&out64,
                                                                    NULL);
                    if (!NT_SUCCESS(outSt)) {
                        WdfRequestComplete(Request, outSt);
                        return;
                    }
                    *out64 = wrote;
                    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(uint64_t));
                } else {
                    uint32_t *out32 = NULL;
                    NTSTATUS outSt = WdfRequestRetrieveOutputBuffer(Request,
                                                                    sizeof(uint32_t),
                                                                    (PVOID *)&out32,
                                                                    NULL);
                    if (!NT_SUCCESS(outSt)) {
                        WdfRequestComplete(Request, outSt);
                        return;
                    }
                    *out32 = (uint32_t)wrote;
                    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(uint32_t));
                }
                return;
            }

            /* OutputBufferLength == 0: write all bytes (bounded retry on transient short write). */
            const uint8_t *cursor = (const uint8_t *)inBuf;
            size_t remaining = InputBufferLength;
            ULONG retries = 0u;
            while (remaining > 0u) {
                uint64_t wrote = AsiWinVlinkHvcCall(WEL2_VLINK_WRITE_ID,
                                                    (uint64_t)(ULONG_PTR)cursor,
                                                    (uint64_t)remaining);
                if (wrote == ~0ULL) {
                    WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
                    return;
                }
                if (wrote > (uint64_t)remaining) {
                    WdfRequestComplete(Request, STATUS_IO_DEVICE_ERROR);
                    return;
                }
                if (wrote == 0ULL) {
                    if (++retries >= ASIWIN_VLINK_WRITE_MAX_RETRIES) {
                        WdfRequestComplete(Request, STATUS_IO_TIMEOUT);
                        return;
                    }
                    KeStallExecutionProcessor(ASIWIN_VLINK_WRITE_RETRY_US);
                    continue;
                }
                cursor += (size_t)wrote;
                remaining -= (size_t)wrote;
                retries = 0u;
            }

            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0u);
            return;
        }

        case IOCTL_ASIWIN_VLINK_READ: {
            if (InputBufferLength > ASIWIN_VLINK_MAX_TRANSFER ||
                OutputBufferLength > ASIWIN_VLINK_MAX_TRANSFER) {
                WdfRequestComplete(Request, STATUS_INVALID_BUFFER_SIZE);
                return;
            }
            if (OutputBufferLength == 0u) {
                WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0u);
                return;
            }

            PVOID outBuf = NULL;
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request,
                                                         OutputBufferLength,
                                                         &outBuf,
                                                         NULL);
            if (!NT_SUCCESS(st) || outBuf == NULL) {
                WdfRequestComplete(Request, NT_SUCCESS(st) ? STATUS_INVALID_PARAMETER : st);
                return;
            }

            uint64_t bytesRead = AsiWinVlinkHvcCall(WEL2_VLINK_READ_ID,
                                                    (uint64_t)(ULONG_PTR)outBuf,
                                                    (uint64_t)OutputBufferLength);
            if (bytesRead == ~0ULL) {
                WdfRequestComplete(Request, STATUS_IO_DEVICE_ERROR);
                return;
            }
            if (bytesRead > (uint64_t)OutputBufferLength) {
                WdfRequestComplete(Request, STATUS_IO_DEVICE_ERROR);
                return;
            }

            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, (size_t)bytesRead);
            return;
        }

        case IOCTL_ASIWIN_VLINK_STATUS: {
            if (InputBufferLength > ASIWIN_VLINK_MAX_TRANSFER ||
                OutputBufferLength > ASIWIN_VLINK_MAX_TRANSFER) {
                WdfRequestComplete(Request, STATUS_INVALID_BUFFER_SIZE);
                return;
            }
            if (OutputBufferLength < sizeof(uint64_t)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }

            uint64_t *outStatus = NULL;
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(uint64_t),
                                                         (PVOID *)&outStatus,
                                                         NULL);
            if (!NT_SUCCESS(st) || outStatus == NULL) {
                WdfRequestComplete(Request, NT_SUCCESS(st) ? STATUS_INVALID_PARAMETER : st);
                return;
            }

            uint64_t vlinkSt = AsiWinVlinkHvcCall(WEL2_VLINK_STATUS_ID, 0ULL, 0ULL);
            if (vlinkSt == ~0ULL) {
                WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
                return;
            }

            *outStatus = vlinkSt;
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(uint64_t));
            return;
        }

        case IOCTL_ASIWIN_USB_HOTPLUG_STATE: {
            if (InputBufferLength > ASIWIN_VLINK_MAX_TRANSFER ||
                OutputBufferLength > ASIWIN_VLINK_MAX_TRANSFER) {
                WdfRequestComplete(Request, STATUS_INVALID_BUFFER_SIZE);
                return;
            }
            if (OutputBufferLength < sizeof(ASIWIN_USB_HOTPLUG_INFO)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }

            ASIWIN_USB_HOTPLUG_INFO *outInfo = NULL;
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request,
                                                         sizeof(ASIWIN_USB_HOTPLUG_INFO),
                                                         (PVOID *)&outInfo,
                                                         NULL);
            if (!NT_SUCCESS(st) || outInfo == NULL) {
                WdfRequestComplete(Request, NT_SUCCESS(st) ? STATUS_INVALID_PARAMETER : st);
                return;
            }

            AppleUcmGetUsbHotplugInfo(outInfo);
            outInfo->version    = ASIWIN_USB_HOTPLUG_VERSION;
            outInfo->port_count = ASIWIN_USB_MAX_PORTS;
            for (uint32_t p = 0u; p < ASIWIN_USB_MAX_PORTS; p++) {
                outInfo->ports[p].port_idx   = p;
                outInfo->ports[p].el2_status = AsiWinVlinkHvcCall(WEL2_USB_STATUS_ID,
                                                                  (uint64_t)p,
                                                                  0ULL);
            }

            WdfRequestCompleteWithInformation(Request,
                                              STATUS_SUCCESS,
                                              sizeof(ASIWIN_USB_HOTPLUG_INFO));
            return;
        }

        case IOCTL_ASIWIN_USB_RECYCLE: {
            if (InputBufferLength > ASIWIN_VLINK_MAX_TRANSFER ||
                OutputBufferLength > ASIWIN_VLINK_MAX_TRANSFER) {
                WdfRequestComplete(Request, STATUS_INVALID_BUFFER_SIZE);
                return;
            }
            if (InputBufferLength < sizeof(ASIWIN_USB_RECYCLE_REQ) ||
                OutputBufferLength < sizeof(ASIWIN_USB_RECYCLE_RESP)) {
                WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
                return;
            }

            ASIWIN_USB_RECYCLE_REQ *inReq = NULL;
            NTSTATUS st = WdfRequestRetrieveInputBuffer(Request,
                                                        sizeof(ASIWIN_USB_RECYCLE_REQ),
                                                        (PVOID *)&inReq,
                                                        NULL);
            if (!NT_SUCCESS(st) || inReq == NULL) {
                WdfRequestComplete(Request, NT_SUCCESS(st) ? STATUS_INVALID_PARAMETER : st);
                return;
            }

            /* Copy METHOD_BUFFERED input before modifying the aliased output buffer. */
            uint32_t portIdx = inReq->port_idx;
            uint32_t flags   = inReq->flags;
            if (portIdx >= ASIWIN_USB_MAX_PORTS) {
                WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
                return;
            }

            ASIWIN_USB_RECYCLE_RESP *outResp = NULL;
            st = WdfRequestRetrieveOutputBuffer(Request,
                                                sizeof(ASIWIN_USB_RECYCLE_RESP),
                                                (PVOID *)&outResp,
                                                NULL);
            if (!NT_SUCCESS(st) || outResp == NULL) {
                WdfRequestComplete(Request, NT_SUCCESS(st) ? STATUS_INVALID_PARAMETER : st);
                return;
            }

            uint64_t hvcRc    = AsiWinVlinkHvcCall(WEL2_USB_RECYCLE_ID,
                                                   (uint64_t)portIdx,
                                                   (uint64_t)flags);
            uint64_t el2After = AsiWinVlinkHvcCall(WEL2_USB_STATUS_ID,
                                                   (uint64_t)portIdx,
                                                   0ULL);
            uint32_t okCount  = (hvcRc == 0ULL)
                                    ? AppleUcmAckUsbRecycle(portIdx)
                                    : AppleUcmGetUsbRecycleCount(portIdx);

            RtlZeroMemory(outResp, sizeof(*outResp));
            outResp->hvc_rc           = hvcRc;
            outResp->el2_status_after = el2After;
            outResp->recycle_ok_count = okCount;
            outResp->reserved         = 0u;

            WdfRequestCompleteWithInformation(Request,
                                              STATUS_SUCCESS,
                                              sizeof(ASIWIN_USB_RECYCLE_RESP));
            return;
        }

        default:
            WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
            return;
    }
}

/* ==========================================================================
 * Control Device Lifecycle (Created on First PnP Device, Deleted on Last)
 * ========================================================================== */

NTSTATUS
AsiWinVlinkDriverInit(
    _In_ WDFDRIVER Driver
)
{
    AppleUcmDriverInit(Driver);

    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = Driver;
    return WdfWaitLockCreate(&lockAttrs, &g_VlinkCtrlLock);
}

static NTSTATUS
AsiWinVlinkEnsureControlDevice(
    _In_ WDFDRIVER Driver
)
{
    if (g_VlinkCtrlLock == WDF_NO_HANDLE) {
        return STATUS_DEVICE_NOT_READY;
    }

    WdfWaitLockAcquire(g_VlinkCtrlLock, NULL);
    if (g_VlinkCtrlDev != WDF_NO_HANDLE) {
        WdfWaitLockRelease(g_VlinkCtrlLock);
        return STATUS_SUCCESS;
    }

    /* SDDL_DEVOBJ_SYS_ALL_ADM_ALL (SYSTEM + Administrators full access; no wdmsec.lib) */
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    DECLARE_CONST_UNICODE_STRING(ntName, ASIWIN_VLINK_NT_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(dosName, ASIWIN_VLINK_DOS_DEVICE_NAME);

    PWDFDEVICE_INIT ctrlInit = WdfControlDeviceInitAllocate(Driver, &sddl);
    if (ctrlInit == NULL) {
        WdfWaitLockRelease(g_VlinkCtrlLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(ctrlInit, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetIoType(ctrlInit, WdfDeviceIoBuffered);
    WdfDeviceInitSetCharacteristics(ctrlInit, FILE_DEVICE_SECURE_OPEN, FALSE);

    NTSTATUS status = WdfDeviceInitAssignName(ctrlInit, &ntName);
    if (!NT_SUCCESS(status)) {
        WdfDeviceInitFree(ctrlInit);
        WdfWaitLockRelease(g_VlinkCtrlLock);
        return status;
    }

    WDFDEVICE ctrlDev = WDF_NO_HANDLE;
    status = WdfDeviceCreate(&ctrlInit, WDF_NO_OBJECT_ATTRIBUTES, &ctrlDev);
    if (!NT_SUCCESS(status)) {
        if (ctrlInit != NULL) {
            WdfDeviceInitFree(ctrlInit);
        }
        WdfWaitLockRelease(g_VlinkCtrlLock);
        return status;
    }

    status = WdfDeviceCreateSymbolicLink(ctrlDev, &dosName);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctrlDev);
        WdfWaitLockRelease(g_VlinkCtrlLock);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES qAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&qAttrs);
    qAttrs.ExecutionLevel = WdfExecutionLevelPassive;

    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.EvtIoDeviceControl = AsiWinVlinkEvtIoDeviceControl;

    status = WdfIoQueueCreate(ctrlDev, &qCfg, &qAttrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctrlDev);
        WdfWaitLockRelease(g_VlinkCtrlLock);
        return status;
    }

    WdfControlFinishInitializing(ctrlDev);
    g_VlinkCtrlDev = ctrlDev;
    WdfWaitLockRelease(g_VlinkCtrlLock);
    return STATUS_SUCCESS;
}

VOID
AsiWinVlinkDestroyControlDevice(void)
{
    if (g_VlinkCtrlLock == WDF_NO_HANDLE || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    WDFDEVICE toDelete = WDF_NO_HANDLE;
    WdfWaitLockAcquire(g_VlinkCtrlLock, NULL);
    toDelete = g_VlinkCtrlDev;
    g_VlinkCtrlDev = WDF_NO_HANDLE;
    WdfWaitLockRelease(g_VlinkCtrlLock);

    if (toDelete != WDF_NO_HANDLE) {
        WdfObjectDelete(toDelete);
    }
}

VOID
AsiWinVlinkOnPnpDeviceCreated(
    _In_ WDFDRIVER Driver
)
{
    (void)InterlockedIncrement(&g_VlinkPnpRefs);
    /* Best-effort: never fail a PnP power device if control symlink already exists */
    (void)AsiWinVlinkEnsureControlDevice(Driver);
}

VOID
AsiWinVlinkOnPnpDeviceCleanup(
    _In_ WDFOBJECT DeviceObject
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    if (InterlockedDecrement(&g_VlinkPnpRefs) <= 0) {
        (void)InterlockedExchange(&g_VlinkPnpRefs, 0);
        AsiWinVlinkDestroyControlDevice();
    }
}
